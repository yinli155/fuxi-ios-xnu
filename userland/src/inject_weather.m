/*
 * inject_weather.m: 原生 Weather.app 气象服务客户端绕过与小米天气桥接模块
 *
 * 解决策略：
 * 1. 因缺少 Apple FairPlay 硬件驱动与签名服务，WeatherDaemon 默认开启的
 *    weatherdaemon.enableJWTTokenAuth 会卡死在 AMSMescalFairPlay(-42184)；
 *    而苹果气象后端对无有效 JWT 的请求亦返回 HTTP 401。
 * 2. 本模块在目标天气进程内仅做两层精确拦截：
 *    (a) 仅对 TeaSettings 镜像内的调用放行 +[TFCapabilities isInternalBuild]，
 *        同时在 NSUserDefaults 中对 "weatherdaemon.enableJWTTokenAuth" 返回 NO/@NO，
 *        从而跳过 WDSJWTAuthenticator / Mescal 本地硬件签名阻断。
 *    (b) 通过 NSURLSessionConfiguration.protocolClasses 注入 HakiosWeatherURLProtocol，
 *        拦截发往 weather-data.apple.com / weatherkit.apple.com 的天气数据请求，
 *        提取经纬度与语言后按 ZhishengWeather/XiaomiApi.kt 规范调用小米天气 API
 *        (location/city/geo -> weather/all)，并将响应实时转换为 WeatherDaemon 所需的
 *        WeatherDataResponse JSON（含 currentWeather / forecastHourly / forecastDaily）。
 */

#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <math.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "inject_weather.h"

static void hw_save_last_loc(double lat, double lon);

static NSString *const kJwtAuthSettingKey = @"weatherdaemon.enableJWTTokenAuth";
static NSString *const kBypassPropertyKey = @"HakiosWeatherBypass";

static void
hw_logf(const char *fmt, ...)
{
	char buf[1024];
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	if (n > 0) {
		size_t len = (size_t)n;
		if (len >= sizeof(buf)) {
			len = sizeof(buf) - 1;
		}
		write(STDERR_FILENO, buf, len);
	}
}

static BOOL
hw_is_weather_process(const char *name)
{
	if (!name) {
		return NO;
	}
	return strcmp(name, "Weather") == 0 ||
	       strcmp(name, "WeatherWidget") == 0 ||
	       strcmp(name, "WeatherPoster") == 0 ||
	       strcmp(name, "weatherd") == 0;
}

/* ---------------- 1. TeaSettings / NSUserDefaults 绕过实现 ---------------- */

typedef BOOL (*fn_is_internal_build)(id, SEL);
static fn_is_internal_build g_orig_is_internal_build = NULL;

static BOOL
hw_hook_is_internal_build(id self, SEL _cmd)
{
	static int logged = 0;
	void *ret_addr = __builtin_return_address(0);
	Dl_info info;

	memset(&info, 0, sizeof(info));
	if (dladdr(ret_addr, &info) && info.dli_fname != NULL &&
	    strstr(info.dli_fname, "TeaSettings") != NULL) {
		if (!logged) {
			logged = 1;
			hw_logf("hakios: weather: TFCapabilities.isInternalBuild(caller=%s) -> YES\n",
			    info.dli_fname);
		}
		return YES;
	}
	if (g_orig_is_internal_build) {
		return g_orig_is_internal_build(self, _cmd);
	}
	return NO;
}

typedef BOOL (*fn_bool_for_key)(id, SEL, NSString *);
typedef id (*fn_obj_for_key)(id, SEL, NSString *);
static fn_bool_for_key g_orig_bool_for_key = NULL;
static fn_obj_for_key g_orig_obj_for_key = NULL;

static BOOL
hw_hook_bool_for_key(id self, SEL _cmd, NSString *key)
{
	static int logged = 0;
	if (key && [key isEqualToString:kJwtAuthSettingKey]) {
		if (!logged) {
			logged = 1;
			hw_logf("hakios: weather: NSUserDefaults.boolForKey(%s) -> NO\n",
			    key.UTF8String);
		}
		return NO;
	}
	return g_orig_bool_for_key ? g_orig_bool_for_key(self, _cmd, key) : NO;
}

static id
hw_hook_obj_for_key(id self, SEL _cmd, NSString *key)
{
	static int logged = 0;
	if (key && [key isEqualToString:kJwtAuthSettingKey]) {
		if (!logged) {
			logged = 1;
			hw_logf("hakios: weather: NSUserDefaults.objectForKey(%s) -> @NO\n",
			    key.UTF8String);
		}
		return @NO;
	}
	return g_orig_obj_for_key ? g_orig_obj_for_key(self, _cmd, key) : nil;
}

static void
hw_hook_method(Class cls, SEL sel, IMP replacement, IMP *orig_out, BOOL is_class_method)
{
	Method m;
	IMP cur;

	if (!cls || !sel || !replacement || !orig_out) {
		return;
	}
	m = is_class_method ? class_getClassMethod(cls, sel) : class_getInstanceMethod(cls, sel);
	if (!m) {
		return;
	}
	cur = method_getImplementation(m);
	if (cur == replacement) {
		return;
	}
	*orig_out = method_setImplementation(m, replacement);
}

/* ---------------- 2. 小米天气 (XiaomiApi.kt) -> WeatherDaemon JSON 转换 ---------------- */

static NSString *const kXiaomiBaseURL = @"https://weatherapi.market.xiaomi.com/wtr-v3/";
static NSString *const kXiaomiAppKey  = @"weather20151024";
static NSString *const kXiaomiSign    = @"zUFJoAR2ZVrDy1vF3D07";

static double
hw_safe_double(double v, double fallback)
{
	return isfinite(v) ? v : fallback;
}

static BOOL
hw_parse_any_double(id obj, double *out_val)
{
	if ([obj isKindOfClass:[NSNumber class]]) {
		double v = [(NSNumber *)obj doubleValue];
		if (isfinite(v)) {
			if (out_val) *out_val = v;
			return YES;
		}
		return NO;
	}
	if ([obj isKindOfClass:[NSString class]]) {
		NSString *trimmed = [(NSString *)obj stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
		if (trimmed.length == 0 || [trimmed isEqualToString:@"--"] || [trimmed isEqualToString:@"null"]) {
			return NO;
		}
		const char *cstr = trimmed.UTF8String;
		if (!cstr) {
			return NO;
		}
		char *endp = NULL;
		double v = strtod(cstr, &endp);
		if (endp != cstr && *endp == '\0' && isfinite(v)) {
			if (out_val) *out_val = v;
			return YES;
		}
	}
	return NO;
}

static double
hw_num_d(id obj, double fallback)
{
	double v = fallback;
	return hw_parse_any_double(obj, &v) ? v : fallback;
}

static long
hw_num_l(id obj, long fallback)
{
	double v = 0.0;
	if (hw_parse_any_double(obj, &v)) {
		return (long)llround(v);
	}
	return fallback;
}

static NSDictionary *
hw_dict(id obj)
{
	return [obj isKindOfClass:[NSDictionary class]] ? (NSDictionary *)obj : nil;
}

static NSArray *
hw_arr(id obj)
{
	return [obj isKindOfClass:[NSArray class]] ? (NSArray *)obj : nil;
}

static NSString *
hw_str(id obj)
{
	return [obj isKindOfClass:[NSString class]] ? (NSString *)obj : nil;
}

static double
hw_clamp01(double v)
{
	if (!isfinite(v)) return 0.0;
	if (v < 0.0) return 0.0;
	if (v > 1.0) return 1.0;
	return v;
}

static double
hw_unit_val_d(NSDictionary *container, NSString *key, double fallback)
{
	NSDictionary *sub = hw_dict(container[key]);
	if (sub) {
		return hw_num_d(sub[@"value"], fallback);
	}
	return hw_num_d(container[key], fallback);
}

static double
hw_xiaomi_wind_kmh(NSDictionary *windSpeedDict, double fallback)
{
	if (!windSpeedDict) return fallback;
	double n = 0.0;
	if (!hw_parse_any_double(windSpeedDict[@"value"], &n)) return fallback;
	NSString *unit = [hw_str(windSpeedDict[@"unit"]).lowercaseString stringByReplacingOccurrencesOfString:@" " withString:@""];
	if ([unit isEqualToString:@"m/s"] || [unit isEqualToString:@"mps"]) return n * 3.6;
	if ([unit isEqualToString:@"mph"] || [unit isEqualToString:@"mi/h"]) return n * 1.609344;
	if ([unit isEqualToString:@"kn"] || [unit isEqualToString:@"kt"] || [unit isEqualToString:@"knot"] || [unit isEqualToString:@"knots"]) return n * 1.852;
	return n;
}

static double
hw_xiaomi_pressure_hpa(NSDictionary *presDict, double fallback)
{
	if (!presDict) return fallback;
	double n = 0.0;
	if (!hw_parse_any_double(presDict[@"value"], &n)) return fallback;
	NSString *unit = [hw_str(presDict[@"unit"]).lowercaseString stringByReplacingOccurrencesOfString:@" " withString:@""];
	if ([unit isEqualToString:@"pa"]) return n / 100.0;
	if ([unit isEqualToString:@"kpa"]) return n * 10.0;
	if ([unit isEqualToString:@"inhg"]) return n * 33.8638866667;
	return n;
}

static double
hw_xiaomi_vis_meters(NSDictionary *visDict, double fallbackMeters)
{
	if (!visDict) return fallbackMeters;
	double n = 0.0;
	if (!hw_parse_any_double(visDict[@"value"], &n)) return fallbackMeters;
	NSString *unit = [hw_str(visDict[@"unit"]).lowercaseString stringByReplacingOccurrencesOfString:@" " withString:@""];
	if ([unit isEqualToString:@"m"] || [unit isEqualToString:@"meter"] || [unit isEqualToString:@"metre"]) return n;
	if ([unit isEqualToString:@"mi"] || [unit isEqualToString:@"mile"] || [unit isEqualToString:@"miles"]) return n * 1609.344;
	return n * 1000.0; /* 默认 km -> m */
}

static NSString *
hw_format_utc_time(time_t t)
{
	struct tm tm_utc;
	char buf[32];

	if (gmtime_r(&t, &tm_utc) == NULL) {
		return @"2026-01-01T00:00:00Z";
	}
	snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02dZ",
	    tm_utc.tm_year + 1900, tm_utc.tm_mon + 1, tm_utc.tm_mday,
	    tm_utc.tm_hour, tm_utc.tm_min, tm_utc.tm_sec);
	return [NSString stringWithUTF8String:buf];
}

/* 解析小米 ISO8601 时间串 (含 +08:00 或 .000+08:00) 为 time_t，支持回落 */
static BOOL
hw_parse_xiaomi_timestamp(NSString *raw, time_t *out_t)
{
	if (![raw isKindOfClass:[NSString class]] || raw.length < 10) {
		return NO;
	}
	static NSISO8601DateFormatter *s_fmtPlain = nil;
	static NSISO8601DateFormatter *s_fmtFrac = nil;
	static dispatch_once_t once;
	dispatch_once(&once, ^{
		s_fmtPlain = [[NSISO8601DateFormatter alloc] init];
		s_fmtPlain.formatOptions = NSISO8601DateFormatWithInternetDateTime;
		s_fmtFrac = [[NSISO8601DateFormatter alloc] init];
		s_fmtFrac.formatOptions = NSISO8601DateFormatWithInternetDateTime | NSISO8601DateFormatWithFractionalSeconds;
	});
	NSDate *d = [s_fmtPlain dateFromString:raw] ?: [s_fmtFrac dateFromString:raw];
	if (!d) {
		return NO;
	}
	if (out_t) {
		*out_t = (time_t)llround([d timeIntervalSince1970]);
	}
	return YES;
}

static NSString *
hw_xiaomi_iso_utc(NSString *raw, NSString *fallback)
{
	time_t t = 0;
	if (hw_parse_xiaomi_timestamp(raw, &t)) {
		return hw_format_utc_time(t);
	}
	return fallback;
}

/* 依据 ZhishengWeather XiaomiModels.kt::weatherCodeKey 判定 block 对应 weathercn 或 accu 码表 */
static BOOL
hw_xiaomi_block_is_accu(NSDictionary *xm, NSString *block, NSString *fallbackKey)
{
	NSDictionary *sm = hw_dict(xm[@"sourceMaps"]);
	NSDictionary *blk = sm ? hw_dict(sm[block]) : nil;
	NSString *prov = blk ? hw_str(blk[@"weather"]).lowercaseString : nil;
	if (prov.length > 0) {
		if ([prov hasPrefix:@"accu"]) return YES;
		if ([prov hasPrefix:@"weatherbj"] || [prov hasPrefix:@"weathercn"]) return NO;
	}
	return [fallbackKey.lowercaseString hasPrefix:@"accu:"];
}

/* 严格对齐 ZhishengWeather CHINA_LABELS / chinaProfile 与 Apple WeatherKit ConditionCode 白名单 */
static NSString *
hw_condition_for_xiaomi_china(long code, BOOL daylight)
{
	switch (code) {
	case 0:  return daylight ? @"Clear" : @"Clear";
	case 1:  return @"PartlyCloudy";
	case 2:  return @"Cloudy";
	case 3:  return daylight ? @"SunShowers" : @"Rain";
	case 4:  return @"Thunderstorms";
	case 5:  return @"Hail";
	case 6:  return @"Sleet";
	case 7:
	case 21: return @"Drizzle";
	case 8:
	case 22:
	case 301: return @"Rain";
	case 9:
	case 10:
	case 11:
	case 12:
	case 23:
	case 24:
	case 25: return @"HeavyRain";
	case 13:
	case 14:
	case 15:
	case 26:
	case 27:
	case 34:
	case 302: return @"Snow";
	case 16:
	case 17:
	case 28: return @"HeavySnow";
	case 18:
	case 32:
	case 35:
	case 49:
	case 57:
	case 58: return @"Foggy";
	case 19: return @"FreezingRain";
	case 20:
	case 29:
	case 30:
	case 31: return @"BlowingDust";
	case 33: return @"Windy";
	case 53:
	case 54:
	case 55:
	case 56: return @"Haze";
	default: return @"MostlyCloudy";
	}
}

/* 严格对齐 ZhishengWeather accuProfile 码表 */
static NSString *
hw_condition_for_xiaomi_accu(long code, BOOL daylight)
{
	(void)daylight;
	switch (code) {
	case 1:
	case 2:
	case 33:
	case 34: return @"Clear";
	case 3:
	case 4:
	case 6:
	case 35:
	case 36:
	case 38: return @"PartlyCloudy";
	case 5:
	case 37: return @"Haze";
	case 7:
	case 8:  return @"Cloudy";
	case 11: return @"Foggy";
	case 12: return @"Drizzle";
	case 13:
	case 14:
	case 39:
	case 40: return @"Rain";
	case 18: return @"HeavyRain";
	case 15:
	case 16:
	case 17:
	case 41:
	case 42: return @"Thunderstorms";
	case 19:
	case 20:
	case 21:
	case 22:
	case 23:
	case 43:
	case 44: return @"Snow";
	case 24:
	case 26: return @"FreezingRain";
	case 25:
	case 29: return @"Sleet";
	case 30: return @"Hot";
	case 31: return @"Frigid";
	case 32: return @"Windy";
	default: return @"MostlyCloudy";
	}
}

static NSString *
hw_condition_for_xiaomi(long code, BOOL isAccu, BOOL daylight)
{
	return isAccu ? hw_condition_for_xiaomi_accu(code, daylight) : hw_condition_for_xiaomi_china(code, daylight);
}

static NSString *
hw_precip_type_for_cond(NSString *cond)
{
	if ([cond isEqualToString:@"Snow"] || [cond isEqualToString:@"HeavySnow"]) return @"snow";
	if ([cond isEqualToString:@"Sleet"] || [cond isEqualToString:@"WintryMix"]) return @"mixed";
	if ([cond isEqualToString:@"Hail"]) return @"hail";
	if ([cond isEqualToString:@"Drizzle"] || [cond isEqualToString:@"Rain"] ||
	    [cond isEqualToString:@"HeavyRain"] || [cond isEqualToString:@"Thunderstorms"] ||
	    [cond isEqualToString:@"SunShowers"] || [cond isEqualToString:@"FreezingRain"]) return @"rain";
	return @"clear";
}

static double
hw_cloud_for_cond(NSString *cond)
{
	if ([cond isEqualToString:@"Clear"] || [cond isEqualToString:@"MostlyClear"]) return 0.1;
	if ([cond isEqualToString:@"PartlyCloudy"]) return 0.35;
	if ([cond isEqualToString:@"MostlyCloudy"]) return 0.65;
	if ([cond isEqualToString:@"Cloudy"] || [cond isEqualToString:@"Foggy"] || [cond isEqualToString:@"Haze"]) return 0.85;
	return 0.9;
}

static NSDictionary *
hw_make_metadata(NSString *readTime, NSString *expireTime, double lat, double lon, NSString *lang)
{
	return @{
		@"readTime": readTime,
		@"expireTime": expireTime,
		@"reportedTime": readTime,
		@"version": @1,
		@"latitude": @(hw_safe_double(lat, 0.0)),
		@"longitude": @(hw_safe_double(lon, 0.0)),
		@"language": lang.length ? lang : @"zh-Hans-CN",
		@"providerName": @"Xiaomi Weather",
		@"temporarilyUnavailable": @NO,
		@"units": @"m",
		@"attributionURL": @"https://weatherapi.market.xiaomi.com/"
	};
}

static NSDictionary *
hw_build_xiaomi_air_quality(NSDictionary *xm, NSDictionary *meta)
{
	NSDictionary *aqi = hw_dict(xm[@"aqi"]);
	if (!aqi) {
		return nil;
	}
	long aqiVal = hw_num_l(aqi[@"aqi"], -1);
	if (aqiVal < 0) {
		return nil;
	}
	/* 中国 HJ633-2012 六级划分: 0-50=1, 51-100=2, 101-150=3, 151-200=4, 201-300=5, >300=6 */
	long cat = 1;
	if (aqiVal > 300) cat = 6;
	else if (aqiVal > 200) cat = 5;
	else if (aqiVal > 150) cat = 4;
	else if (aqiVal > 100) cat = 3;
	else if (aqiVal > 50) cat = 2;

	NSMutableDictionary *pollutants = [NSMutableDictionary dictionary];
	struct { NSString *xmKey; NSString *appleKey; } map[] = {
		{ @"pm25", @"PM2.5" },
		{ @"pm10", @"PM10" },
		{ @"no2",  @"NO2" },
		{ @"o3",   @"O3" },
		{ @"so2",  @"SO2" },
		{ @"co",   @"CO" },
	};
	for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); i++) {
		double v = 0.0;
		if (hw_parse_any_double(aqi[map[i].xmKey], &v)) {
			pollutants[map[i].appleKey] = @{
				@"name": map[i].appleKey,
				@"amount": @(v),
				@"unit": @"microgramsPerM3"
			};
		}
	}

	NSString *primaryRaw = [hw_str(aqi[@"primary"]).uppercaseString stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
	NSString *primary = @"PM2.5";
	if ([primaryRaw isEqualToString:@"PM10"]) primary = @"PM10";
	else if ([primaryRaw isEqualToString:@"O3"]) primary = @"O3";
	else if ([primaryRaw isEqualToString:@"NO2"]) primary = @"NO2";
	else if ([primaryRaw isEqualToString:@"SO2"]) primary = @"SO2";
	else if ([primaryRaw isEqualToString:@"CO"]) primary = @"CO";

	NSString *src = hw_str(aqi[@"src"]);
	NSMutableDictionary *aq = [NSMutableDictionary dictionaryWithDictionary:@{
		@"metadata": meta,
		@"source": src.length ? src : @"China Environmental Monitoring",
		@"sourceType": @"station",
		@"index": @(aqiVal),
		@"categoryIndex": @(cat),
		@"isSignificant": @(aqiVal > 50),
		@"scale": @"HJ6332012.1",
		@"primaryPollutant": primary,
		@"pollutants": pollutants
	}];
	return aq;
}

static NSDictionary *
hw_build_xiaomi_day_part(NSString *period, NSString *cond, double hum, double precProb, double windSpd, long windDir)
{
	NSMutableDictionary *d = [NSMutableDictionary dictionaryWithDictionary:@{
		@"cloudCover": @(hw_cloud_for_cond(cond)),
		@"conditionCode": cond,
		@"humidity": @(hw_clamp01(hum)),
		@"precipitationAmount": @0.0,
		@"precipitationChance": @(hw_clamp01(precProb)),
		@"precipitationType": hw_precip_type_for_cond(cond),
		@"snowfallAmount": @0.0,
		@"windDirection": @(windDir),
		@"windSpeed": @(hw_safe_double(windSpd, 5.0))
	}];
	if (period.length > 0) {
		d[@"period"] = period;
	}
	return d;
}

static time_t
hw_local_midnight_for_tz(time_t now, NSString *tzName)
{
	NSTimeZone *tz = (tzName.length > 0) ? [NSTimeZone timeZoneWithName:tzName] : nil;
	if (!tz) {
		tz = [NSTimeZone timeZoneForSecondsFromGMT:8 * 3600];
	}
	NSCalendar *cal = [[NSCalendar alloc] initWithCalendarIdentifier:NSCalendarIdentifierGregorian];
	cal.timeZone = tz;
	NSDate *dt = [NSDate dateWithTimeIntervalSince1970:(double)now];
	NSDate *startOfDay = nil;
	if ([cal rangeOfUnit:NSCalendarUnitDay startDate:&startOfDay interval:NULL forDate:dt] && startOfDay) {
		return (time_t)llround([startOfDay timeIntervalSince1970]);
	}
	/* 保底按 +08:00 零点对齐 */
	time_t local = now + 8 * 3600;
	return (local / 86400) * 86400 - 8 * 3600;
}

static NSData *
hw_build_apple_weather_json_from_xiaomi(NSDictionary *xm, NSString *locationKey,
                                        double lat, double lon, NSString *lang, NSString *tzName,
                                        double *out_temp, long *out_code)
{
	NSDictionary *cur = hw_dict(xm[@"current"]);
	NSDictionary *fd  = hw_dict(xm[@"forecastDaily"]);
	NSDictionary *fh  = hw_dict(xm[@"forecastHourly"]);
	if (!cur && !fd && !fh) {
		return nil;
	}

	time_t now = time(NULL);
	time_t floorHour = (now / 3600) * 3600;
	time_t todayMidnight = hw_local_midnight_for_tz(now, tzName);
	NSString *readTime = hw_format_utc_time(now);
	NSString *expireTime = hw_format_utc_time(now + 1800);
	NSDictionary *meta = hw_make_metadata(readTime, expireTime, lat, lon, lang);

	BOOL curAccu = hw_xiaomi_block_is_accu(xm, @"current", locationKey);
	BOOL hourlyAccu = hw_xiaomi_block_is_accu(xm, @"hourly", locationKey);
	BOOL dailyAccu = hw_xiaomi_block_is_accu(xm, @"daily", locationKey);

	/* 辅助 indices 值补充（feelsLike / humidity / pressure / uvIndex） */
	NSMutableDictionary *idxMap = [NSMutableDictionary dictionary];
	NSArray *idxItems = hw_arr(hw_dict(xm[@"indices"])[@"indices"]);
	for (id item in idxItems) {
		NSDictionary *it = hw_dict(item);
		NSString *tp = hw_str(it[@"type"]).lowercaseString;
		double val = 0.0;
		if (tp.length > 0 && hw_parse_any_double(it[@"value"], &val)) {
			idxMap[tp] = @(val);
		}
	}

	/* 解析今日日出日落，用于判定实时与逐小时 daylight */
	NSArray *sunArr = hw_arr(hw_dict(fd[@"sunRiseSet"])[@"value"]);
	time_t srToday = 0, ssToday = 0;
	BOOL hasSunToday = NO;
	if (sunArr.count > 0) {
		NSDictionary *s0 = hw_dict(sunArr[0]);
		if (hw_parse_xiaomi_timestamp(hw_str(s0[@"from"]), &srToday) &&
		    hw_parse_xiaomi_timestamp(hw_str(s0[@"to"]), &ssToday)) {
			hasSunToday = YES;
		}
	}
	time_t curTs = now;
	hw_parse_xiaomi_timestamp(hw_str(cur[@"pubTime"]), &curTs);
	BOOL curDay = hasSunToday ? (curTs >= srToday && curTs <= ssToday) : YES;

	/* 1. CurrentWeather */
	double curTemp = hw_unit_val_d(cur, @"temperature", 20.0);
	double curFeels = hw_unit_val_d(cur, @"feelsLike",
	    idxMap[@"feelslike"] ? [idxMap[@"feelslike"] doubleValue] : curTemp);
	double curHumPct = hw_unit_val_d(cur, @"humidity",
	    idxMap[@"humidity"] ? [idxMap[@"humidity"] doubleValue] : 50.0);
	double curHum = (curHumPct > 1.0) ? (curHumPct / 100.0) : curHumPct;
	double curPres = hw_xiaomi_pressure_hpa(hw_dict(cur[@"pressure"]),
	    idxMap[@"pressure"] ? [idxMap[@"pressure"] doubleValue] : 1013.2);
	double curVis = hw_xiaomi_vis_meters(hw_dict(cur[@"visibility"]), 16000.0);
	long curUv = hw_num_l(cur[@"uvIndex"], idxMap[@"uvindex"] ? (long)llround([idxMap[@"uvindex"] doubleValue]) : 0);
	long curCode = hw_num_l(cur[@"weather"], curAccu ? 1 : 0);
	NSDictionary *curWind = hw_dict(cur[@"wind"]);
	double curWindSpd = hw_xiaomi_wind_kmh(hw_dict(curWind[@"speed"]), 5.0);
	long curWindDir = hw_num_l(hw_dict(curWind[@"direction"])[@"value"], 0);
	NSString *curCond = hw_condition_for_xiaomi(curCode, curAccu, curDay);

	if (out_temp) *out_temp = curTemp;
	if (out_code) *out_code = curCode;

	NSMutableDictionary *currentDict = [NSMutableDictionary dictionaryWithDictionary:@{
		@"metadata": meta,
		@"asOf": hw_xiaomi_iso_utc(hw_str(cur[@"pubTime"]), readTime),
		@"cloudCover": @(hw_cloud_for_cond(curCond)),
		@"conditionCode": curCond,
		@"daylight": @(curDay),
		@"humidity": @(hw_clamp01(curHum)),
		@"precipitationAmount1h": @0.0,
		@"precipitationAmount6h": @0.0,
		@"precipitationAmount24h": @0.0,
		@"precipitationIntensity": @0.0,
		@"snowfallAmount1h": @0.0,
		@"snowfallAmount6h": @0.0,
		@"snowfallAmount24h": @0.0,
		@"temperature": @(curTemp),
		@"temperatureApparent": @(curFeels),
		@"temperatureDewPoint": @(curTemp - (100.0 - hw_clamp01(curHum) * 100.0) / 5.0),
		@"uvIndex": @(curUv < 0 ? 0 : curUv),
		@"visibility": @(curVis),
		@"windDirection": @(curWindDir),
		@"windGust": @(curWindSpd),
		@"windSpeed": @(curWindSpd),
		@"pressure": @(curPres),
		@"pressureTrend": @"steady"
	}];

	/* 从 forecastDaily[0] 补今日高低温与日出日落 */
	NSArray *dTempArr = hw_arr(hw_dict(fd[@"temperature"])[@"value"]);
	if (dTempArr.count > 0) {
		NSDictionary *t0 = hw_dict(dTempArr[0]);
		double ta = curTemp, tb = curTemp;
		BOOL ha = hw_parse_any_double(t0[@"from"], &ta);
		BOOL hb = hw_parse_any_double(t0[@"to"], &tb);
		if (ha || hb) {
			double hi = (ha && hb) ? fmax(ta, tb) : (ha ? ta : tb);
			double lo = (ha && hb) ? fmin(ta, tb) : (ha ? ta : tb);
			currentDict[@"temperatureTodayMax"] = @(hi);
			currentDict[@"temperatureTodayMin"] = @(lo);
		}
	}
	if (hasSunToday) {
		currentDict[@"sunrise"] = hw_format_utc_time(srToday);
		currentDict[@"sunset"]  = hw_format_utc_time(ssToday);
	}

	/* 2. ForecastDaily 先构建，便于为长时逐小时缺口提供准确的日高低温回落 */
	NSArray *dCodes = hw_arr(hw_dict(fd[@"weather"])[@"value"]);
	NSArray *dProbs = hw_arr(hw_dict(fd[@"precipitationProbability"])[@"value"]);
	NSDictionary *dWindDict = hw_dict(fd[@"wind"]);
	NSArray *dWindSpd = hw_arr(hw_dict(dWindDict[@"speed"])[@"value"]);
	NSArray *dWindDir = hw_arr(hw_dict(dWindDict[@"direction"])[@"value"]);

	NSUInteger dcount = dTempArr.count;
	if (dCodes.count < dcount) dcount = dCodes.count;
	if (dcount > 15) dcount = 15;
	if (dcount == 0) dcount = 1;

	NSMutableArray *daysArr = [NSMutableArray arrayWithCapacity:dcount];
	for (NSUInteger d = 0; d < dcount; d++) {
		NSDictionary *dt = (d < dTempArr.count) ? hw_dict(dTempArr[d]) : nil;
		NSDictionary *dw = (d < dCodes.count) ? hw_dict(dCodes[d]) : nil;
		double a = curTemp + 2.0, b = curTemp - 2.0;
		BOOL ha = dt ? hw_parse_any_double(dt[@"from"], &a) : NO;
		BOOL hb = dt ? hw_parse_any_double(dt[@"to"], &b) : NO;
		double tMax = (ha && hb) ? fmax(a, b) : (ha ? a : (hb ? b : curTemp + 2.0));
		double tMin = (ha && hb) ? fmin(a, b) : (ha ? a : (hb ? b : curTemp - 2.0));

		long codeFrom = dw ? hw_num_l(dw[@"from"], curCode) : curCode;
		long codeTo   = dw ? hw_num_l(dw[@"to"], codeFrom) : codeFrom;
		NSString *condDay   = hw_condition_for_xiaomi(codeFrom, dailyAccu, YES);
		NSString *condNight = hw_condition_for_xiaomi(codeTo, dailyAccu, NO);

		double pProb = 0.0;
		if (d < dProbs.count) {
			double pv = hw_num_d(dProbs[d], 0.0);
			pProb = (pv > 1.0) ? (pv / 100.0) : pv;
		}
		double dSpd = curWindSpd;
		if (d < dWindSpd.count) {
			NSDictionary *ws = hw_dict(dWindSpd[d]);
			double s1 = hw_num_d(ws[@"from"], -1.0);
			double s2 = hw_num_d(ws[@"to"], -1.0);
			if (s1 >= 0 || s2 >= 0) dSpd = fmax(s1, s2);
		}
		long dDir = curWindDir;
		if (d < dWindDir.count) {
			NSDictionary *wd = hw_dict(dWindDir[d]);
			dDir = hw_num_l(wd[@"from"], curWindDir);
		}

		/* days[0].forecastStart 对齐目标时区当天 00:00:00，保证 days[0] <= now < days[1] */
		time_t dayTs = todayMidnight + (time_t)(d * 86400);
		NSString *dayIso = hw_format_utc_time(dayTs);

		NSMutableDictionary *dayDict = [NSMutableDictionary dictionaryWithDictionary:@{
			@"forecastStart": dayIso,
			@"conditionCode": condDay,
			@"maxUvIndex": @(curUv > 0 ? curUv : 3),
			@"moonPhase": @"waxingCrescent",
			@"precipitationAmount": @0.0,
			@"precipitationChance": @(hw_clamp01(pProb)),
			@"precipitationType": hw_precip_type_for_cond(condDay),
			@"snowfallAmount": @0.0,
			@"solarMidnight": dayIso,
			@"solarNoon": hw_format_utc_time(dayTs + 12 * 3600),
			@"temperatureMax": @(tMax),
			@"temperatureMaxTime": hw_format_utc_time(dayTs + 14 * 3600),
			@"temperatureMin": @(tMin),
			@"temperatureMinTime": hw_format_utc_time(dayTs + 5 * 3600),
			@"daytimeForecast": hw_build_xiaomi_day_part(@"daytime", condDay, curHum, pProb, dSpd, dDir),
			@"overnightForecast": hw_build_xiaomi_day_part(@"overnight", condNight, curHum, pProb, dSpd, dDir)
		}];
		if (d == 0) {
			dayDict[@"restOfDayForecast"] = hw_build_xiaomi_day_part(nil, condDay, curHum, pProb, dSpd, dDir);
		}

		if (d < sunArr.count) {
			NSDictionary *ds = hw_dict(sunArr[d]);
			NSString *sr = hw_xiaomi_iso_utc(hw_str(ds[@"from"]), nil);
			NSString *ss = hw_xiaomi_iso_utc(hw_str(ds[@"to"]), nil);
			if (sr) dayDict[@"sunrise"] = sr;
			if (ss) dayDict[@"sunset"]  = ss;
		}
		[daysArr addObject:dayDict];
	}

	/* 3. ForecastHourly：构建整点表并强制覆盖 [floorHour - 2h .. floorHour + 48h] 共 51 小时 */
	NSDictionary *fhTemp = hw_dict(fh[@"temperature"]);
	NSDictionary *fhWeath = hw_dict(fh[@"weather"]);
	NSArray *hTemps = hw_arr(fhTemp[@"value"]);
	NSArray *hCodes = hw_arr(fhWeath[@"value"]);
	NSArray *hWinds = hw_arr(hw_dict(fh[@"wind"])[@"value"]);
	time_t hBaseRaw = floorHour;
	hw_parse_xiaomi_timestamp(hw_str(fhTemp[@"pubTime"]) ?: hw_str(fhWeath[@"pubTime"]) ?: hw_str(fh[@"pubTime"]), &hBaseRaw);
	time_t hBaseTs = (hBaseRaw / 3600) * 3600;

	NSUInteger rawHCount = hTemps.count;
	if (hCodes.count < rawHCount) rawHCount = hCodes.count;
	NSMutableDictionary<NSNumber *, NSDictionary *> *realHours = [NSMutableDictionary dictionaryWithCapacity:rawHCount];
	for (NSUInteger i = 0; i < rawHCount; i++) {
		NSDictionary *hw = (i < hWinds.count) ? hw_dict(hWinds[i]) : nil;
		time_t hTs = hBaseTs + (time_t)(i * 3600);
		if (hw) {
			(void)hw_parse_xiaomi_timestamp(hw_str(hw[@"datetime"]), &hTs);
			hTs = (hTs / 3600) * 3600;
		}
		realHours[@(hTs)] = @{
			@"temp": @(hw_num_d(hTemps[i], curTemp)),
			@"code": @(hw_num_l(hCodes[i], curCode)),
			@"speed": @(hw ? hw_num_d(hw[@"speed"], curWindSpd) : curWindSpd),
			@"dir": @(hw ? hw_num_l(hw[@"direction"], curWindDir) : curWindDir)
		};
	}

	NSMutableArray *hoursArr = [NSMutableArray arrayWithCapacity:171];
	for (int off = -2; off <= 168; off++) {
		time_t hTs = floorHour + (time_t)off * 3600;
		BOOL hDay = curDay;
		if (hasSunToday) {
			time_t modH = hTs % 86400;
			time_t modSr = srToday % 86400;
			time_t modSs = ssToday % 86400;
			hDay = (modSr < modSs) ? (modH >= modSr && modH <= modSs) : (modH >= modSr || modH <= modSs);
		}
		double hT = curTemp;
		NSString *hCond = curCond;
		double hSpd = curWindSpd;
		long hDir = curWindDir;

		NSDictionary *realH = realHours[@(hTs)];
		if (realH) {
			hT = [realH[@"temp"] doubleValue];
			hCond = hw_condition_for_xiaomi([realH[@"code"] longValue], hourlyAccu, hDay);
			hSpd = [realH[@"speed"] doubleValue];
			hDir = [realH[@"dir"] longValue];
		} else if (off > 0) {
			/* 超过小米 23h 序列部分：按目标日期的日高低温正弦平滑推算，保持 48h 连续曲线 */
			long dIdx = (long)((hTs - todayMidnight) / 86400);
			if (dIdx < 0) dIdx = 0;
			if ((NSUInteger)dIdx >= daysArr.count) dIdx = (long)daysArr.count - 1;
			NSDictionary *dayRef = daysArr[(NSUInteger)dIdx];
			double dHi = [dayRef[@"temperatureMax"] doubleValue];
			double dLo = [dayRef[@"temperatureMin"] doubleValue];
			long secOfDay = (long)((hTs - todayMidnight) % 86400);
			if (secOfDay < 0) secOfDay += 86400;
			double localHr = (double)secOfDay / 3600.0;
			double phase = sin((localHr - 8.5) * M_PI / 12.0);
			hT = round((0.5 * (dHi + dLo) + 0.5 * (dHi - dLo) * phase) * 10.0) / 10.0;
			hCond = hDay ? (dayRef[@"conditionCode"] ?: curCond)
			             : (hw_dict(dayRef[@"overnightForecast"])[@"conditionCode"] ?: curCond);
		}

		BOOL isWet = ([hCond isEqualToString:@"Rain"] || [hCond isEqualToString:@"HeavyRain"] ||
		              [hCond isEqualToString:@"Drizzle"] || [hCond isEqualToString:@"Thunderstorms"] ||
		              [hCond isEqualToString:@"Snow"] || [hCond isEqualToString:@"HeavySnow"] ||
		              [hCond isEqualToString:@"Sleet"]);

		[hoursArr addObject:@{
			@"forecastStart": hw_format_utc_time(hTs),
			@"cloudCover": @(hw_cloud_for_cond(hCond)),
			@"conditionCode": hCond,
			@"daylight": @(hDay),
			@"humidity": @(hw_clamp01(curHum)),
			@"precipitationAmount": @(isWet ? 0.5 : 0.0),
			@"precipitationChance": @(isWet ? 0.7 : 0.0),
			@"precipitationType": hw_precip_type_for_cond(hCond),
			@"pressure": @(curPres),
			@"airPressure": @(curPres),
			@"pressureTrend": @"steady",
			@"snowfallIntensity": @0.0,
			@"temperature": @(hT),
			@"temperatureApparent": @(hT),
			@"temperatureDewPoint": @(hT - 4.0),
			@"uvIndex": @(hDay ? 2 : 0),
			@"visibility": @(curVis),
			@"windDirection": @(hDir),
			@"windGust": @(hSpd),
			@"windSpeed": @(hSpd)
		}];
	}

	NSMutableDictionary *root = [NSMutableDictionary dictionaryWithDictionary:@{
		@"currentWeather": currentDict,
		@"forecastHourly": @{
			@"metadata": meta,
			@"hours": hoursArr
		},
		@"forecastDaily": @{
			@"metadata": meta,
			@"days": daysArr
		},
		@"forecastNextHour": @{
			@"metadata": meta,
			@"condition": @[],
			@"summary": @[],
			@"forecastStart": hw_format_utc_time(floorHour),
			@"minutes": @[]
		},
		@"weatherAlerts": @{
			@"metadata": meta,
			@"alerts": @[]
		},
		@"appLocationConfig": @{
			@"reportAnIssue": @{
				@"position": @"bottom",
				@"minDaysSinceInteraction": @1
			},
			@"expireTime": expireTime
		},
		@"news": @{
			@"metadata": meta,
			@"placements": @[]
		}
	}];
	NSDictionary *aqDict = hw_build_xiaomi_air_quality(xm, meta);
	if (aqDict) {
		root[@"airQuality"] = aqDict;
	}

	NSError *jsonErr = nil;
	NSData *outData = [NSJSONSerialization dataWithJSONObject:root options:0 error:&jsonErr];
	if (!outData) {
		hw_logf("hakios: weather: serialize Apple JSON failed: %s\n",
		    jsonErr.localizedDescription.UTF8String);
	} else {
		NSString *h0 = hoursArr.count ? hw_str(hw_dict(hoursArr[0])[@"forecastStart"]) : @"none";
		NSString *d0 = daysArr.count ? hw_str(hw_dict(daysArr[0])[@"forecastStart"]) : @"none";
		hw_logf("hakios: weather: built Apple payload hours=%lu days=%lu sets=%lu h0=%s d0=%s aq=%d\n",
		    (unsigned long)hoursArr.count, (unsigned long)daysArr.count,
		    (unsigned long)root.count, h0.UTF8String, d0.UTF8String, aqDict != nil);
	}
	return outData;
}

/* ---------------- 3. URL 参数提取与小米 API 联动拉取 ---------------- */

static BOOL
hw_parse_double_str(NSString *s, double *out_val)
{
	const char *cstr;
	char *endp = NULL;
	double v;

	if (![s isKindOfClass:[NSString class]] || s.length == 0) {
		return NO;
	}
	cstr = s.UTF8String;
	if (!cstr) {
		return NO;
	}
	v = strtod(cstr, &endp);
	if (endp == cstr || *endp != '\0' || !isfinite(v)) {
		return NO;
	}
	*out_val = v;
	return YES;
}

static BOOL
hw_extract_coords(NSURL *url, double *out_lat, double *out_lon, NSString **out_lang, NSString **out_tz)
{
	if (!url) {
		return NO;
	}
	NSURLComponents *comp = [NSURLComponents componentsWithURL:url resolvingAgainstBaseURL:NO];
	double lat = NAN, lon = NAN;
	NSString *lang = nil;
	NSString *tz = nil;

	for (NSURLQueryItem *q in comp.queryItems) {
		if (!q.value) {
			continue;
		}
		if ([q.name isEqualToString:@"lat"] || [q.name isEqualToString:@"latitude"]) {
			hw_parse_double_str(q.value, &lat);
		} else if ([q.name isEqualToString:@"lon"] || [q.name isEqualToString:@"lng"] ||
		           [q.name isEqualToString:@"longitude"]) {
			hw_parse_double_str(q.value, &lon);
		} else if ([q.name isEqualToString:@"lang"] || [q.name isEqualToString:@"language"]) {
			lang = q.value;
		} else if ([q.name isEqualToString:@"timezone"]) {
			tz = q.value;
		}
	}

	/* 兼容 /v3/weather/{lang}/{latitude}/{longitude}、/v3/availability/{lat}/{lon} 与 /v1/weather/{lat}/{lon} */
	if (!isfinite(lat) || !isfinite(lon)) {
		NSArray<NSString *> *parts = url.pathComponents;
		NSMutableArray<NSNumber *> *nums = [NSMutableArray array];
		for (NSUInteger i = 0; i < parts.count; i++) {
			NSString *seg = parts[i];
			double val = 0.0;
			if ([seg isEqualToString:@"/"] || seg.length == 0) {
				continue;
			}
			if (hw_parse_double_str(seg, &val)) {
				[nums addObject:@(val)];
			} else if (nums.count == 0 && ![seg isEqualToString:@"weather"] &&
			           ![seg isEqualToString:@"availability"] &&
			           ![seg hasPrefix:@"v1"] && ![seg hasPrefix:@"v2"] &&
			           ![seg hasPrefix:@"v3"]) {
				lang = seg;
			}
		}
		if (nums.count >= 2) {
			lat = [nums[nums.count - 2] doubleValue];
			lon = [nums[nums.count - 1] doubleValue];
		}
	}

	if (!isfinite(lat) || !isfinite(lon) || fabs(lat) > 90.0 || fabs(lon) > 180.0) {
		return NO;
	}
	*out_lat = lat;
	*out_lon = lon;
	if (out_lang) {
		*out_lang = lang ?: @"zh-Hans-CN";
	}
	if (out_tz) {
		*out_tz = tz ?: @"Asia/Shanghai";
	}
	return YES;
}

static NSString *
hw_extract_lang_from_url(NSURL *url)
{
	if (!url) return @"zh-Hans-CN";
	NSURLComponents *comp = [NSURLComponents componentsWithURL:url resolvingAgainstBaseURL:NO];
	for (NSURLQueryItem *q in comp.queryItems) {
		if (q.value.length && ([q.name isEqualToString:@"lang"] || [q.name isEqualToString:@"language"])) {
			return q.value;
		}
	}
	NSArray<NSString *> *parts = url.pathComponents;
	for (NSString *seg in parts) {
		if ([seg isEqualToString:@"/"] || seg.length == 0 ||
		    [seg isEqualToString:@"airQualityScale"] || [seg isEqualToString:@"availability"] ||
		    [seg hasPrefix:@"v1"] || [seg hasPrefix:@"v2"] || [seg hasPrefix:@"v3"] ||
		    [seg containsString:@"."]) {
			continue;
		}
		if ([seg containsString:@"-"] || [seg containsString:@"_"]) {
			return seg;
		}
	}
	return @"zh-Hans-CN";
}

static __thread int g_in_upstream_session = 0;

static BOOL
hw_is_weather_host(NSString *host)
{
	return [host isEqualToString:@"weatherkit.apple.com"] ||
	       [host hasSuffix:@".weatherkit.apple.com"] ||
	       [host isEqualToString:@"weather-data.apple.com"] ||
	       [host hasSuffix:@".weather-data.apple.com"];
}

static NSURLSession *
hw_upstream_session(void)
{
	static NSURLSession *s_session = nil;
	static dispatch_once_t once;
	dispatch_once(&once, ^{
		g_in_upstream_session = 1;
		NSURLSessionConfiguration *cfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];
		cfg.URLCache = nil;
		cfg.requestCachePolicy = NSURLRequestReloadIgnoringLocalCacheData;
		cfg.timeoutIntervalForRequest = 8.0;
		cfg.timeoutIntervalForResource = 12.0;
		NSMutableArray *protos = [NSMutableArray array];
		Class selfCls = NSClassFromString(@"HakiosWeatherURLProtocol");
		for (Class c in cfg.protocolClasses) {
			if (c != selfCls) {
				[protos addObject:c];
			}
		}
		cfg.protocolClasses = protos;
		s_session = [NSURLSession sessionWithConfiguration:cfg];
		g_in_upstream_session = 0;
	});
	return s_session;
}

static NSMutableDictionary<NSString *, NSString *> *
hw_loc_key_cache(void)
{
	static NSMutableDictionary<NSString *, NSString *> *s_cache = nil;
	static dispatch_once_t once;
	dispatch_once(&once, ^{
		s_cache = [NSMutableDictionary dictionary];
	});
	return s_cache;
}

static NSString *
hw_cached_location_key(double lat, double lon)
{
	NSString *ck = [NSString stringWithFormat:@"%.2f,%.2f", lat, lon];
	NSMutableDictionary *cache = hw_loc_key_cache();
	@synchronized(cache) {
		return cache[ck];
	}
}

static void
hw_save_location_key(double lat, double lon, NSString *key)
{
	if (!key.length) return;
	NSString *ck = [NSString stringWithFormat:@"%.2f,%.2f", lat, lon];
	NSMutableDictionary *cache = hw_loc_key_cache();
	@synchronized(cache) {
		if (cache.count > 128) [cache removeAllObjects];
		cache[ck] = key;
	}
}

static NSString *
hw_pick_nearest_location_key(NSArray *arr, double lat, double lon)
{
	NSString *bestKey = nil;
	double bestDist = 1e18;
	for (id item in arr) {
		NSDictionary *d = hw_dict(item);
		if (!d) continue;
		NSString *k = hw_str(d[@"locationKey"]) ?: hw_str(d[@"key"]);
		if (!k.length) continue;
		double dlat = hw_num_d(d[@"latitude"], lat);
		double dlon = hw_num_d(d[@"longitude"], lon);
		double dist = (dlat - lat) * (dlat - lat) + (dlon - lon) * (dlon - lon);
		if (!bestKey || dist < bestDist) {
			bestDist = dist;
			bestKey = k;
		}
	}
	return bestKey;
}

/* ---------------- 4. NSURLProtocol 子类实现 ---------------- */

@interface HakiosWeatherURLProtocol : NSURLProtocol
@property (atomic, strong) NSURLSessionDataTask *hwTask;
@property (atomic, assign) BOOL hwCancelled;
@end

@implementation HakiosWeatherURLProtocol

+ (BOOL)canInitWithRequest:(NSURLRequest *)request
{
	NSString *host;
	NSString *path;

	if (!request || !request.URL) {
		return NO;
	}
	if ([NSURLProtocol propertyForKey:kBypassPropertyKey inRequest:request] != nil) {
		return NO;
	}
	host = request.URL.host.lowercaseString ?: @"";
	path = request.URL.path ?: @"";
	if (hw_is_weather_host(host)) {
		if ([path containsString:@"/weather/"] ||
		    [path containsString:@"/availability/"] ||
		    [path containsString:@"/airQualityScale/"]) {
			return YES;
		}
	}
	return NO;
}

+ (NSURLRequest *)canonicalRequestForRequest:(NSURLRequest *)request
{
	return request;
}

- (void)hwRespondJSONData:(NSData *)jsonData origURL:(NSURL *)origURL maxAge:(int)maxAge
{
	NSString *lenStr = [NSString stringWithFormat:@"%lu", (unsigned long)jsonData.length];
	NSHTTPURLResponse *outResp = [[NSHTTPURLResponse alloc]
	    initWithURL:origURL
	     statusCode:200
	    HTTPVersion:@"HTTP/1.1"
	   headerFields:@{
		   @"Content-Type": @"application/json; charset=utf-8",
		   @"Content-Length": lenStr,
		   @"Cache-Control": [NSString stringWithFormat:@"public, max-age=%d", maxAge],
		   @"ETag": @"\"hakios-xiaomi-1\""
	   }];
	[self.client URLProtocol:self
	      didReceiveResponse:outResp
	      cacheStoragePolicy:NSURLCacheStorageNotAllowed];
	[self.client URLProtocol:self didLoadData:jsonData];
	[self.client URLProtocolDidFinishLoading:self];
}

- (void)hwHandleAvailabilityForURL:(NSURL *)origURL
{
	NSArray *sets = @[
		@"currentWeather",
		@"forecastHourly",
		@"forecastDaily",
		@"airQuality",
		@"weatherAlerts",
		@"forecastNextHour"
	];
	NSData *data = [NSJSONSerialization dataWithJSONObject:sets options:0 error:nil];
	if (!data) {
		[self.client URLProtocol:self
		        didFailWithError:[NSError errorWithDomain:NSURLErrorDomain
		                                             code:NSURLErrorCannotParseResponse
		                                         userInfo:nil]];
		return;
	}
	hw_logf("hakios: weather: availability bridged (%s) -> 200 (%lu bytes)\n",
	    origURL.path.UTF8String ?: "?", (unsigned long)data.length);
	[self hwRespondJSONData:data origURL:origURL maxAge:3600];
}

- (void)hwHandleAirQualityScaleForURL:(NSURL *)origURL
{
	NSString *lang = hw_extract_lang_from_url(origURL);
	NSString *scaleName = origURL.lastPathComponent.length ? origURL.lastPathComponent : @"HJ6332012.1";
	NSArray *cats = @[
		@{ @"categoryNumber": @1, @"range": @[@0, @50],   @"color": @"#00E400", @"categoryName": @"优",       @"recommendation": @"空气质量令人满意，基本无空气污染",       @"glyph": @"1" },
		@{ @"categoryNumber": @2, @"range": @[@51, @100], @"color": @"#FFFF00", @"categoryName": @"良",       @"recommendation": @"空气质量可接受，极少数异常敏感人群应减少户外活动", @"glyph": @"2" },
		@{ @"categoryNumber": @3, @"range": @[@101, @150],@"color": @"#FF7E00", @"categoryName": @"轻度污染", @"recommendation": @"儿童、老年人及心脏病、呼吸系统疾病患者应减少长时间、高强度的户外锻炼", @"glyph": @"3" },
		@{ @"categoryNumber": @4, @"range": @[@151, @200],@"color": @"#FF0000", @"categoryName": @"中度污染", @"recommendation": @"疾病患者避免长时间、高强度的户外锻炼，一般人群适量减少户外运动", @"glyph": @"4" },
		@{ @"categoryNumber": @5, @"range": @[@201, @300],@"color": @"#99004C", @"categoryName": @"重度污染", @"recommendation": @"儿童、老年人和心脏病、肺病患者应停留在室内，停止户外运动，一般人群减少户外运动", @"glyph": @"5" },
		@{ @"categoryNumber": @6, @"range": @[@301, @500],@"color": @"#7E0023", @"categoryName": @"严重污染", @"recommendation": @"儿童、老年人和病人应当留在室内，避免体力消耗，一般人群应避免户外活动", @"glyph": @"6" },
	];
	NSArray *stops = @[
		@{ @"location": @0.0,  @"color": @"#00E400" },
		@{ @"location": @0.1,  @"color": @"#FFFF00" },
		@{ @"location": @0.25, @"color": @"#FF7E00" },
		@{ @"location": @0.4,  @"color": @"#FF0000" },
		@{ @"location": @0.6,  @"color": @"#99004C" },
		@{ @"location": @1.0,  @"color": @"#7E0023" },
	];
	NSDictionary *scaleObj = @{
		@"name": scaleName,
		@"displayName": @"AQI",
		@"longDisplayName": @"空气质量指数 (中国标准)",
		@"displayLabel": @"AQI",
		@"language": lang,
		@"version": @1,
		@"aqi": @{
			@"numerical": @YES,
			@"ascending": @YES,
			@"maxPrefix": @{ @"maxAqi": @500, @"_prefix": @">" },
			@"range": @[@0, @500],
			@"categories": cats,
			@"gradient": @{ @"stops": stops }
		}
	};
	NSData *data = [NSJSONSerialization dataWithJSONObject:scaleObj options:0 error:nil];
	if (!data) {
		[self.client URLProtocol:self
		        didFailWithError:[NSError errorWithDomain:NSURLErrorDomain
		                                             code:NSURLErrorCannotParseResponse
		                                         userInfo:nil]];
		return;
	}
	hw_logf("hakios: weather: airQualityScale bridged (%s lang=%s) -> 200 (%lu bytes)\n",
	    scaleName.UTF8String, lang.UTF8String, (unsigned long)data.length);
	[self hwRespondJSONData:data origURL:origURL maxAge:86400];
}

- (void)hwFetchWeatherAllWithKey:(NSString *)locKey
                             lat:(double)lat
                             lon:(double)lon
                            lang:(NSString *)lang
                          tzName:(NSString *)tzName
                         origURL:(NSURL *)origURL
{
	if (self.hwCancelled) return;
	NSString *encKey = [locKey stringByAddingPercentEncodingWithAllowedCharacters:[NSCharacterSet URLQueryAllowedCharacterSet]] ?: locKey;
	NSString *allURLStr = [NSString stringWithFormat:
	    @"%@weather/all?latitude=%.4f&longitude=%.4f&isLocated=false&locationKey=%@&days=15"
	    @"&appKey=%@&sign=%@&isGlobal=false&locale=zh_CN",
	    kXiaomiBaseURL, lat, lon, encKey, kXiaomiAppKey, kXiaomiSign];

	NSMutableURLRequest *req = [NSMutableURLRequest requestWithURL:[NSURL URLWithString:allURLStr]];
	req.timeoutInterval = 8.0;
	[NSURLProtocol setProperty:@YES forKey:kBypassPropertyKey inRequest:req];

	__weak HakiosWeatherURLProtocol *weakSelf = self;
	NSURLSessionDataTask *task = [hw_upstream_session() dataTaskWithRequest:req
	    completionHandler:^(NSData *data, NSURLResponse *resp, NSError *err) {
		HakiosWeatherURLProtocol *strongSelf = weakSelf;
		if (!strongSelf || strongSelf.hwCancelled) {
			return;
		}
		NSHTTPURLResponse *httpResp = [resp isKindOfClass:[NSHTTPURLResponse class]] ?
		    (NSHTTPURLResponse *)resp : nil;
		if (err || !data || !httpResp || httpResp.statusCode != 200) {
			hw_logf("hakios: weather: xiaomi weather/all failed status=%ld err=%s\n",
			    httpResp ? (long)httpResp.statusCode : -1L,
			    err ? err.localizedDescription.UTF8String : "none");
			[strongSelf.client URLProtocol:strongSelf
			              didFailWithError:err ?: [NSError errorWithDomain:NSURLErrorDomain
			                                                        code:NSURLErrorBadServerResponse
			                                                    userInfo:nil]];
			return;
		}

		NSError *parseErr = nil;
		id obj = [NSJSONSerialization JSONObjectWithData:data options:0 error:&parseErr];
		if (![obj isKindOfClass:[NSDictionary class]]) {
			hw_logf("hakios: weather: invalid xiaomi JSON: %s\n",
			    parseErr ? parseErr.localizedDescription.UTF8String : "not dict");
			[strongSelf.client URLProtocol:strongSelf
			              didFailWithError:parseErr ?: [NSError errorWithDomain:NSURLErrorDomain
			                                                             code:NSURLErrorCannotParseResponse
			                                                         userInfo:nil]];
			return;
		}

		double outTemp = 0.0;
		long outCode = -1;
		NSData *appleJson = hw_build_apple_weather_json_from_xiaomi((NSDictionary *)obj, locKey, lat, lon, lang, tzName,
		                                                            &outTemp, &outCode);
		if (!appleJson) {
			[strongSelf.client URLProtocol:strongSelf
			              didFailWithError:[NSError errorWithDomain:NSURLErrorDomain
			                                                   code:NSURLErrorCannotParseResponse
			                                               userInfo:nil]];
			return;
		}

		hw_save_last_loc(lat, lon);
		hw_logf("hakios: weather: xiaomi bridged (%.3f, %.3f) key=%s temp=%.1fC code=%ld -> %lu bytes\n",
		    lat, lon, locKey.UTF8String, outTemp, outCode, (unsigned long)appleJson.length);
		[strongSelf hwRespondJSONData:appleJson origURL:origURL maxAge:300];
	}];

	self.hwTask = task;
	[task resume];
}

- (void)startLoading
{
	double lat = 0.0, lon = 0.0;
	NSString *lang = nil;
	NSString *tzName = nil;
	NSURL *origURL = self.request.URL;
	NSString *path = origURL.path ?: @"";

	if ([path containsString:@"/availability/"]) {
		[self hwHandleAvailabilityForURL:origURL];
		return;
	}
	if ([path containsString:@"/airQualityScale/"]) {
		[self hwHandleAirQualityScaleForURL:origURL];
		return;
	}

	if (!hw_extract_coords(origURL, &lat, &lon, &lang, &tzName)) {
		hw_logf("hakios: weather: cannot parse coords from %s\n",
		    origURL.absoluteString.UTF8String ?: "(null)");
		NSError *err = [NSError errorWithDomain:NSURLErrorDomain
		                                   code:NSURLErrorBadURL
		                               userInfo:nil];
		[self.client URLProtocol:self didFailWithError:err];
		return;
	}

	NSString *cachedKey = hw_cached_location_key(lat, lon);
	if (cachedKey.length > 0) {
		[self hwFetchWeatherAllWithKey:cachedKey lat:lat lon:lon lang:lang tzName:tzName origURL:origURL];
		return;
	}

	NSString *geoURLStr = [NSString stringWithFormat:
	    @"%@location/city/geo?latitude=%.4f&longitude=%.4f&locale=zh_CN&appKey=%@&sign=%@",
	    kXiaomiBaseURL, lat, lon, kXiaomiAppKey, kXiaomiSign];
	NSMutableURLRequest *geoReq = [NSMutableURLRequest requestWithURL:[NSURL URLWithString:geoURLStr]];
	geoReq.timeoutInterval = 8.0;
	[NSURLProtocol setProperty:@YES forKey:kBypassPropertyKey inRequest:geoReq];

	__weak HakiosWeatherURLProtocol *weakSelf = self;
	NSURLSessionDataTask *geoTask = [hw_upstream_session() dataTaskWithRequest:geoReq
	    completionHandler:^(NSData *data, NSURLResponse *resp, NSError *err) {
		HakiosWeatherURLProtocol *strongSelf = weakSelf;
		if (!strongSelf || strongSelf.hwCancelled) {
			return;
		}
		NSHTTPURLResponse *httpResp = [resp isKindOfClass:[NSHTTPURLResponse class]] ?
		    (NSHTTPURLResponse *)resp : nil;
		if (err || !data || !httpResp || httpResp.statusCode != 200) {
			hw_logf("hakios: weather: xiaomi geoCity failed status=%ld err=%s\n",
			    httpResp ? (long)httpResp.statusCode : -1L,
			    err ? err.localizedDescription.UTF8String : "none");
			[strongSelf.client URLProtocol:strongSelf
			              didFailWithError:err ?: [NSError errorWithDomain:NSURLErrorDomain
			                                                        code:NSURLErrorBadServerResponse
			                                                    userInfo:nil]];
			return;
		}
		id geoObj = [NSJSONSerialization JSONObjectWithData:data options:0 error:nil];
		NSString *locKey = [geoObj isKindOfClass:[NSArray class]] ?
		    hw_pick_nearest_location_key((NSArray *)geoObj, lat, lon) : nil;
		if (!locKey.length) {
			hw_logf("hakios: weather: xiaomi geoCity empty for (%.4f, %.4f)\n", lat, lon);
			[strongSelf.client URLProtocol:strongSelf
			              didFailWithError:[NSError errorWithDomain:NSURLErrorDomain
			                                                   code:NSURLErrorResourceUnavailable
			                                               userInfo:nil]];
			return;
		}
		hw_save_location_key(lat, lon, locKey);
		[strongSelf hwFetchWeatherAllWithKey:locKey lat:lat lon:lon lang:lang tzName:tzName origURL:origURL];
	}];

	self.hwTask = geoTask;
	[geoTask resume];
}

- (void)stopLoading
{
	self.hwCancelled = YES;
	[self.hwTask cancel];
	self.hwTask = nil;
}

@end

/* ---------------- 5. NSURLSessionConfiguration 协议注入 ---------------- */

typedef NSArray<Class> *(*fn_protocol_classes)(id, SEL);
static fn_protocol_classes g_orig_nsurl_protocol_classes = NULL;
static fn_protocol_classes g_orig_nscf_protocol_classes = NULL;

typedef id (*fn_session_cfg)(id, SEL, NSURLSessionConfiguration *);
typedef id (*fn_session_cfg_del)(id, SEL, NSURLSessionConfiguration *, id, id);
static fn_session_cfg g_orig_session_with_cfg = NULL;
static fn_session_cfg_del g_orig_session_with_cfg_del = NULL;

static NSArray<Class> *
hw_prepend_protocol(NSArray<Class> *orig)
{
	Class proto = [HakiosWeatherURLProtocol class];
	if (orig && [orig containsObject:proto]) {
		return orig;
	}
	NSMutableArray<Class> *arr = orig ? [orig mutableCopy] : [NSMutableArray array];
	[arr insertObject:proto atIndex:0];
	return [arr copy];
}

static void
hw_inject_cfg_protocols(NSURLSessionConfiguration *cfg)
{
	if (!cfg || g_in_upstream_session) {
		return;
	}
	g_in_upstream_session = 1;
	NSArray<Class> *orig = cfg.protocolClasses;
	g_in_upstream_session = 0;
	NSArray<Class> *updated = hw_prepend_protocol(orig);
	if (updated != orig) {
		cfg.protocolClasses = updated;
	}
}

static id
hw_hook_session_with_cfg(id self, SEL _cmd, NSURLSessionConfiguration *cfg)
{
	hw_inject_cfg_protocols(cfg);
	return g_orig_session_with_cfg ? g_orig_session_with_cfg(self, _cmd, cfg) : nil;
}

static id
hw_hook_session_with_cfg_del(id self, SEL _cmd, NSURLSessionConfiguration *cfg,
                             id delegate, id queue)
{
	hw_inject_cfg_protocols(cfg);
	return g_orig_session_with_cfg_del ?
	    g_orig_session_with_cfg_del(self, _cmd, cfg, delegate, queue) : nil;
}

static NSArray<Class> *
hw_hook_nsurl_protocol_classes(id self, SEL _cmd)
{
	NSArray<Class> *orig = g_orig_nsurl_protocol_classes ?
	    g_orig_nsurl_protocol_classes(self, _cmd) : nil;
	return g_in_upstream_session ? orig : hw_prepend_protocol(orig);
}

static NSArray<Class> *
hw_hook_nscf_protocol_classes(id self, SEL _cmd)
{
	NSArray<Class> *orig = g_orig_nscf_protocol_classes ?
	    g_orig_nscf_protocol_classes(self, _cmd) : nil;
	return g_in_upstream_session ? orig : hw_prepend_protocol(orig);
}

/* ---- 4. WeatherMaps CIContext 防 GLContext SIGSEGV 代理 + CLLocationManager 授权兜底 ---- */

@interface _HakiosSafeCIContext : NSObject
+ (instancetype)shared;
@end

@implementation _HakiosSafeCIContext

+ (instancetype)shared
{
	static _HakiosSafeCIContext *inst = nil;
	static dispatch_once_t onceToken;
	dispatch_once(&onceToken, ^{
		inst = [[self alloc] init];
	});
	return inst;
}

- (BOOL)isKindOfClass:(Class)aClass
{
	Class ciCls = objc_getClass("CIContext");
	if (ciCls && aClass == ciCls) {
		return YES;
	}
	return [super isKindOfClass:aClass];
}

- (BOOL)isMemberOfClass:(Class)aClass
{
	Class ciCls = objc_getClass("CIContext");
	if (ciCls && aClass == ciCls) {
		return YES;
	}
	return [super isMemberOfClass:aClass];
}

- (void *)createCGImage:(id)image fromRect:(struct { double x, y, w, h; })fromRect
{
	(void)image;
	(void)fromRect;
	return NULL;
}

- (void *)createCGImage:(id)image fromRect:(struct { double x, y, w, h; })fromRect format:(int)format colorSpace:(void *)colorSpace
{
	(void)image;
	(void)fromRect;
	(void)format;
	(void)colorSpace;
	return NULL;
}

- (void *)createCGImage:(id)image fromRect:(struct { double x, y, w, h; })fromRect format:(int)format colorSpace:(void *)colorSpace deferred:(BOOL)deferred
{
	(void)image;
	(void)fromRect;
	(void)format;
	(void)colorSpace;
	(void)deferred;
	return NULL;
}

- (void)render:(id)image toBitmap:(void *)data rowBytes:(long)rowBytes bounds:(struct { double x, y, w, h; })bounds format:(int)format colorSpace:(void *)colorSpace
{
	(void)image;
	(void)data;
	(void)rowBytes;
	(void)bounds;
	(void)format;
	(void)colorSpace;
}

- (void)render:(id)image toCVPixelBuffer:(void *)buffer
{
	(void)image;
	(void)buffer;
}

- (void)render:(id)image toCVPixelBuffer:(void *)buffer bounds:(struct { double x, y, w, h; })bounds colorSpace:(void *)colorSpace
{
	(void)image;
	(void)buffer;
	(void)bounds;
	(void)colorSpace;
}

- (void)clearCaches {}
- (void)reclaimResources {}

- (NSMethodSignature *)methodSignatureForSelector:(SEL)aSelector
{
	NSMethodSignature *sig = [super methodSignatureForSelector:aSelector];
	if (sig) {
		return sig;
	}
	Class ciCls = objc_getClass("CIContext");
	if (ciCls && [ciCls instancesRespondToSelector:aSelector]) {
		sig = [ciCls instanceMethodSignatureForSelector:aSelector];
		if (sig) {
			return sig;
		}
	}
	return [NSMethodSignature signatureWithObjCTypes:"v@:"];
}

- (void)forwardInvocation:(NSInvocation *)anInvocation
{
	NSMethodSignature *sig = [anInvocation methodSignature];
	NSUInteger retLen = sig ? [sig methodReturnLength] : 0;
	if (retLen > 0 && retLen <= 128) {
		uint8_t zeros[128];
		memset(zeros, 0, sizeof(zeros));
		[anInvocation setReturnValue:zeros];
	}
}

@end

static id (*g_orig_ci_init_with_opts)(id, SEL, id) = NULL;
static id (*g_orig_ci_init)(id, SEL) = NULL;
static id (*g_orig_ci_ctx_with_opts)(id, SEL, id) = NULL;
static id (*g_orig_ci_ctx)(id, SEL) = NULL;
static volatile int g_ci_intercept_logs = 0;

static BOOL
hw_has_metal_device(void)
{
	static int cached = -1;
	if (cached >= 0) {
		return cached != 0;
	}
	typedef id (*mtl_create_fn)(void);
	mtl_create_fn fn = (mtl_create_fn)dlsym(RTLD_DEFAULT, "MTLCreateSystemDefaultDevice");
	if (!fn) {
		cached = 0;
		return NO;
	}
	id dev = fn();
	cached = (dev != nil) ? 1 : 0;
	return cached != 0;
}

static id
hw_hook_ci_init_with_opts(id self, SEL _cmd, id options)
{
	if (!hw_has_metal_device()) {
		if (__atomic_fetch_add(&g_ci_intercept_logs, 1, __ATOMIC_RELAXED) < 6) {
			hw_logf("hakios: weather: CIContext -initWithOptions: intercepted -> SafeCIContext (no Metal, avoid GLContext SIGSEGV)\n");
		}
		return [_HakiosSafeCIContext shared];
	}
	return g_orig_ci_init_with_opts ? g_orig_ci_init_with_opts(self, _cmd, options) : nil;
}

static id
hw_hook_ci_init(id self, SEL _cmd)
{
	if (!hw_has_metal_device()) {
		if (__atomic_fetch_add(&g_ci_intercept_logs, 1, __ATOMIC_RELAXED) < 6) {
			hw_logf("hakios: weather: CIContext -init intercepted -> SafeCIContext (no Metal)\n");
		}
		return [_HakiosSafeCIContext shared];
	}
	return g_orig_ci_init ? g_orig_ci_init(self, _cmd) : nil;
}

static id
hw_hook_ci_ctx_with_opts(id self, SEL _cmd, id options)
{
	if (!hw_has_metal_device()) {
		if (__atomic_fetch_add(&g_ci_intercept_logs, 1, __ATOMIC_RELAXED) < 6) {
			hw_logf("hakios: weather: CIContext +contextWithOptions: intercepted -> SafeCIContext (no Metal)\n");
		}
		return [_HakiosSafeCIContext shared];
	}
	return g_orig_ci_ctx_with_opts ? g_orig_ci_ctx_with_opts(self, _cmd, options) : nil;
}

static id
hw_hook_ci_ctx(id self, SEL _cmd)
{
	if (!hw_has_metal_device()) {
		if (__atomic_fetch_add(&g_ci_intercept_logs, 1, __ATOMIC_RELAXED) < 6) {
			hw_logf("hakios: weather: CIContext +context intercepted -> SafeCIContext (no Metal)\n");
		}
		return [_HakiosSafeCIContext shared];
	}
	return g_orig_ci_ctx ? g_orig_ci_ctx(self, _cmd) : nil;
}

static int (*g_orig_cl_inst_auth)(id, SEL) = NULL;
static int (*g_orig_cl_priv_auth)(id, SEL) = NULL;
static int (*g_orig_cl_cls_auth)(id, SEL) = NULL;
static int (*g_orig_cl_cls_auth_bid)(id, SEL, id) = NULL;
static int (*g_orig_cl_cls_auth_bundle)(id, SEL, id) = NULL;
static BOOL (*g_orig_cl_widget_auth)(id, SEL) = NULL;
static id (*g_orig_cl_location)(id, SEL) = NULL;
static void (*g_orig_cl_start_updating)(id, SEL) = NULL;
static void (*g_orig_cl_stop_updating)(id, SEL) = NULL;
static void (*g_orig_cl_request_location)(id, SEL) = NULL;
static id (*g_orig_cl_init_ebid)(id, SEL, id, id, dispatch_queue_t) = NULL;
static id (*g_orig_cl_init_ebundle)(id, SEL, id, id, dispatch_queue_t) = NULL;
static id (*g_orig_cl_init_epath)(id, SEL, id, id, dispatch_queue_t) = NULL;
static volatile int g_cl_auth_logs = 0;
static volatile int g_chrono_reload_cnt = 0;
static char g_cl_queue_assoc_key;
static char g_cl_stopped_assoc_key;

static void
hw_trigger_weather_widget_reload(const char *reason)
{
	int cnt = __atomic_fetch_add(&g_chrono_reload_cnt, 1, __ATOMIC_RELAXED);
	if (cnt >= 4) {
		return;
	}
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
		@autoreleasepool {
			void *h = dlopen("/System/Library/PrivateFrameworks/ChronoServices.framework/ChronoServices", RTLD_NOW);
			if (!h) {
				return;
			}
			Class ctrlCls = objc_getClass("CHSTimelineController");
			if (!ctrlCls) {
				return;
			}
			SEL initSel = sel_registerName("initWithExtensionBundleIdentifier:kind:");
			SEL reloadSel = sel_registerName("reloadTimelineWithReason:");
			if ([ctrlCls instancesRespondToSelector:initSel] && [ctrlCls instancesRespondToSelector:reloadSel]) {
				id obj = ((id (*)(id, SEL))objc_msgSend)((id)ctrlCls, sel_registerName("alloc"));
				obj = ((id (*)(id, SEL, id, id))objc_msgSend)(obj, initSel,
				    @"com.apple.weather.widget", @"com.apple.weather");
				if (obj) {
					id err = ((id (*)(id, SEL, id))objc_msgSend)(obj, reloadSel,
					    [NSString stringWithUTF8String:reason ?: "hakios-weather-update"]);
					hw_logf("hakios: weather: CHSTimelineController reload(com.apple.weather) reason=%s err=%s\n",
					    reason ?: "?", err ? [[err description] UTF8String] : "none");
				}
			}
		}
	});
}

static void
hw_save_last_loc(double lat, double lon)
{
	if (!isfinite(lat) || !isfinite(lon) || (fabs(lat) < 0.01 && fabs(lon) < 0.01)) {
		return;
	}
	/* 避免默认静态测试坐标覆盖真实定位：仅当不是北京/上海固定预设点，或文件尚不存在时写入 */
	const char *path = "/private/var/mobile/Library/Caches/hakios_weather_last_loc.txt";
	BOOL isPreset = (fabs(lat - 39.917) < 0.02 && fabs(lon - 116.417) < 0.02) ||
	                (fabs(lat - 31.233) < 0.02 && fabs(lon - 121.500) < 0.02);
	if (isPreset && access(path, F_OK) == 0) {
		return;
	}
	FILE *fp = fopen(path, "w");
	if (fp) {
		fprintf(fp, "%.6f %.6f\n", lat, lon);
		fclose(fp);
		chmod(path, 0644);
	}
	/* 若当前在 Weather 主 App 拿到了真实坐标，顺手通知 chronod 刷新主屏天气小组件 */
	const char *pname = getprogname();
	if (!isPreset && pname && strcmp(pname, "Weather") == 0) {
		hw_trigger_weather_widget_reload("hakios-weather-app-loc");
	}
}

static BOOL
hw_load_last_loc(double *outLat, double *outLon)
{
	const char *path = "/private/var/mobile/Library/Caches/hakios_weather_last_loc.txt";
	FILE *fp = fopen(path, "r");
	if (fp) {
		double la = 0, lo = 0;
		int n = fscanf(fp, "%lf %lf", &la, &lo);
		fclose(fp);
		if (n == 2 && isfinite(la) && isfinite(lo) && (fabs(la) > 0.01 || fabs(lo) > 0.01)) {
			*outLat = la;
			*outLon = lo;
			return YES;
		}
	}
	*outLat = 39.917;
	*outLon = 116.417;
	return YES;
}

static int
hw_hook_cl_inst_auth(id self, SEL _cmd)
{
	int st = g_orig_cl_inst_auth ? g_orig_cl_inst_auth(self, _cmd) : 0;
	if (st == 0 || st == 2) {
		if (__atomic_fetch_add(&g_cl_auth_logs, 1, __ATOMIC_RELAXED) < 12) {
			hw_logf("hakios: weather: CLLocationManager -authorizationStatus %d -> 3\n", st);
		}
		return 3;
	}
	return st;
}

static int
hw_hook_cl_priv_auth(id self, SEL _cmd)
{
	int st = g_orig_cl_priv_auth ? g_orig_cl_priv_auth(self, _cmd) : 0;
	if (st == 0 || st == 2) {
		if (__atomic_fetch_add(&g_cl_auth_logs, 1, __ATOMIC_RELAXED) < 12) {
			hw_logf("hakios: weather: CLLocationManager -_authorizationStatus %d -> 3\n", st);
		}
		return 3;
	}
	return st;
}

static int
hw_hook_cl_cls_auth(id self, SEL _cmd)
{
	int st = g_orig_cl_cls_auth ? g_orig_cl_cls_auth(self, _cmd) : 0;
	if (st == 0 || st == 2) {
		if (__atomic_fetch_add(&g_cl_auth_logs, 1, __ATOMIC_RELAXED) < 12) {
			hw_logf("hakios: weather: CLLocationManager +authorizationStatus %d -> 3\n", st);
		}
		return 3;
	}
	return st;
}

static int
hw_hook_cl_cls_auth_bid(id self, SEL _cmd, id bid)
{
	int st = g_orig_cl_cls_auth_bid ? g_orig_cl_cls_auth_bid(self, _cmd, bid) : 0;
	if (st == 0 || st == 2) {
		if (__atomic_fetch_add(&g_cl_auth_logs, 1, __ATOMIC_RELAXED) < 12) {
			hw_logf("hakios: weather: CLLocationManager +authorizationStatusForBundleIdentifier(%s) %d -> 3\n",
			    [bid isKindOfClass:[NSString class]] ? [(NSString *)bid UTF8String] : "?", st);
		}
		return 3;
	}
	return st;
}

static int
hw_hook_cl_cls_auth_bundle(id self, SEL _cmd, id bundle)
{
	int st = g_orig_cl_cls_auth_bundle ? g_orig_cl_cls_auth_bundle(self, _cmd, bundle) : 0;
	if (st == 0 || st == 2) {
		if (__atomic_fetch_add(&g_cl_auth_logs, 1, __ATOMIC_RELAXED) < 12) {
			hw_logf("hakios: weather: CLLocationManager +authorizationStatusForBundle %d -> 3\n", st);
		}
		return 3;
	}
	return st;
}

static BOOL
hw_hook_cl_widget_auth(id self, SEL _cmd)
{
	BOOL ok = g_orig_cl_widget_auth ? g_orig_cl_widget_auth(self, _cmd) : NO;
	if (!ok) {
		if (__atomic_fetch_add(&g_cl_auth_logs, 1, __ATOMIC_RELAXED) < 12) {
			hw_logf("hakios: weather: CLLocationManager -isAuthorizedForWidgetUpdates 0 -> YES\n");
		}
		return YES;
	}
	return ok;
}

static id
hw_make_fallback_cllocation(double *outLat, double *outLon)
{
	Class clLoc = objc_getClass("CLLocation");
	double la = 39.917, lo = 116.417;
	if (!clLoc || !hw_load_last_loc(&la, &lo)) {
		return nil;
	}
	if (outLat) *outLat = la;
	if (outLon) *outLon = lo;
	typedef struct { double lat, lon; } hw_coord2d_t;
	SEL initFull = sel_registerName("initWithCoordinate:altitude:horizontalAccuracy:verticalAccuracy:timestamp:");
	id obj = ((id (*)(id, SEL))objc_msgSend)((id)clLoc, sel_registerName("alloc"));
	if ([clLoc instancesRespondToSelector:initFull]) {
		hw_coord2d_t c = { la, lo };
		obj = ((id (*)(id, SEL, hw_coord2d_t, double, double, double, id))objc_msgSend)(
		    obj, initFull, c, 20.0, 50.0, 10.0, [NSDate date]);
	} else {
		obj = ((id (*)(id, SEL, double, double))objc_msgSend)(
		    obj, sel_registerName("initWithLatitude:longitude:"), la, lo);
	}
	return obj;
}

static id
hw_hook_cl_init_ebid(id self, SEL _cmd, id bid, id del, dispatch_queue_t q)
{
	id obj = g_orig_cl_init_ebid ? g_orig_cl_init_ebid(self, _cmd, bid, del, q) : nil;
	if (obj && q) {
		objc_setAssociatedObject(obj, &g_cl_queue_assoc_key, q, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
	}
	return obj;
}

static id
hw_hook_cl_init_ebundle(id self, SEL _cmd, id bundle, id del, dispatch_queue_t q)
{
	id obj = g_orig_cl_init_ebundle ? g_orig_cl_init_ebundle(self, _cmd, bundle, del, q) : nil;
	if (obj && q) {
		objc_setAssociatedObject(obj, &g_cl_queue_assoc_key, q, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
	}
	return obj;
}

static id
hw_hook_cl_init_epath(id self, SEL _cmd, id path, id del, dispatch_queue_t q)
{
	id obj = g_orig_cl_init_epath ? g_orig_cl_init_epath(self, _cmd, path, del, q) : nil;
	if (obj && q) {
		objc_setAssociatedObject(obj, &g_cl_queue_assoc_key, q, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
	}
	return obj;
}

static void
hw_hook_cl_stop_updating(id self, SEL _cmd)
{
	if (self) {
		objc_setAssociatedObject(self, &g_cl_stopped_assoc_key, @YES, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
	}
	if (g_orig_cl_stop_updating) {
		g_orig_cl_stop_updating(self, _cmd);
	}
}

static void
hw_dispatch_widget_location(id clMgr, const char *fromMethod)
{
	const char *pname = getprogname();
	if (!pname || strcmp(pname, "WeatherWidget") != 0 || !clMgr) {
		return;
	}
	objc_setAssociatedObject(clMgr, &g_cl_stopped_assoc_key, @NO, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
	dispatch_queue_t targetQ = objc_getAssociatedObject(clMgr, &g_cl_queue_assoc_key);
	if (!targetQ) {
		/* 未记录到专用队列时，不贸然跨队列调用 delegate，避免触发 dispatch_assert_queue 断言崩溃 */
		return;
	}
	/* 给原生 locationd 留出 1200ms；若原生已收到定位并调用 stopUpdatingLocation，则绝不重复回调 */
	__weak id weakMgr = clMgr;
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(1200 * NSEC_PER_MSEC)),
	    targetQ, ^{
		@autoreleasepool {
			id mgr = weakMgr;
			if (!mgr) {
				return;
			}
			NSNumber *stopped = objc_getAssociatedObject(mgr, &g_cl_stopped_assoc_key);
			if (stopped && [stopped boolValue]) {
				return;
			}
			SEL delSel = sel_registerName("delegate");
			if (![mgr respondsToSelector:delSel]) {
				return;
			}
			id del = ((id (*)(id, SEL))objc_msgSend)(mgr, delSel);
			if (!del) {
				return;
			}
			double la = 0, lo = 0;
			id loc = hw_make_fallback_cllocation(&la, &lo);
			if (!loc) {
				return;
			}
			SEL didUpd = sel_registerName("locationManager:didUpdateLocations:");
			if ([del respondsToSelector:didUpd]) {
				if (__atomic_fetch_add(&g_cl_auth_logs, 1, __ATOMIC_RELAXED) < 20) {
					hw_logf("hakios: weather: WeatherWidget %s timeout -> injected didUpdateLocations(%.3f, %.3f) on native queue to %s\n",
					    fromMethod, la, lo, class_getName(object_getClass(del)));
				}
				((void (*)(id, SEL, id, id))objc_msgSend)(del, didUpd, mgr, @[loc]);
			}
		}
	});
}

static void
hw_hook_cl_start_updating(id self, SEL _cmd)
{
	if (g_orig_cl_start_updating) {
		g_orig_cl_start_updating(self, _cmd);
	}
	hw_dispatch_widget_location(self, "startUpdatingLocation");
}

static void
hw_hook_cl_request_location(id self, SEL _cmd)
{
	if (g_orig_cl_request_location) {
		g_orig_cl_request_location(self, _cmd);
	}
	hw_dispatch_widget_location(self, "requestLocation");
}

static id
hw_hook_cl_location(id self, SEL _cmd)
{
	id loc = g_orig_cl_location ? g_orig_cl_location(self, _cmd) : nil;
	if (loc != nil) {
		return loc;
	}
	const char *pname = getprogname();
	if (pname && strcmp(pname, "WeatherWidget") == 0) {
		double la = 39.917, lo = 116.417;
		id obj = hw_make_fallback_cllocation(&la, &lo);
		if (obj) {
			if (__atomic_fetch_add(&g_cl_auth_logs, 1, __ATOMIC_RELAXED) < 20) {
				hw_logf("hakios: weather: WeatherWidget CLLocationManager.location nil -> fallback (%.3f, %.3f)\n",
				    la, lo);
			}
			return obj;
		}
	}
	return nil;
}

void
hakios_weather_bridge_init(const char *progname)
{
	if (!hw_is_weather_process(progname)) {
		return;
	}

	@autoreleasepool {
		/* 1. 绕过 TeaSettings 权限检查与读取 enableJWTTokenAuth */
		Class tfCaps = objc_getClass("TFCapabilities");
		if (tfCaps) {
			hw_hook_method(tfCaps, @selector(isInternalBuild),
			    (IMP)hw_hook_is_internal_build, (IMP *)&g_orig_is_internal_build, YES);
		} else {
			hw_logf("hakios: weather: note TFCapabilities class not loaded at init\n");
		}

		Class defaultsCls = [NSUserDefaults class];
		hw_hook_method(defaultsCls, @selector(boolForKey:),
		    (IMP)hw_hook_bool_for_key, (IMP *)&g_orig_bool_for_key, NO);
		hw_hook_method(defaultsCls, @selector(objectForKey:),
		    (IMP)hw_hook_obj_for_key, (IMP *)&g_orig_obj_for_key, NO);
		[[NSUserDefaults standardUserDefaults] setBool:NO forKey:kJwtAuthSettingKey];

		/* 2. 注册并双重注入 NSURLSessionConfiguration 与 NSURLSession 构造入口 */
		[NSURLProtocol registerClass:[HakiosWeatherURLProtocol class]];
		hw_hook_method([NSURLSessionConfiguration class], @selector(protocolClasses),
		    (IMP)hw_hook_nsurl_protocol_classes,
		    (IMP *)&g_orig_nsurl_protocol_classes, NO);
		Class nscfCfg = objc_getClass("__NSCFURLSessionConfiguration");
		if (nscfCfg && nscfCfg != [NSURLSessionConfiguration class]) {
			hw_hook_method(nscfCfg, @selector(protocolClasses),
			    (IMP)hw_hook_nscf_protocol_classes,
			    (IMP *)&g_orig_nscf_protocol_classes, NO);
		}
		hw_hook_method([NSURLSession class], @selector(sessionWithConfiguration:),
		    (IMP)hw_hook_session_with_cfg, (IMP *)&g_orig_session_with_cfg, YES);
		hw_hook_method([NSURLSession class],
		    @selector(sessionWithConfiguration:delegate:delegateQueue:),
		    (IMP)hw_hook_session_with_cfg_del, (IMP *)&g_orig_session_with_cfg_del, YES);

		/* 3. 拦截无 Metal 设备时的 CIContext 创建，防止 WeatherMaps 走 CI::GLContext::init() SIGSEGV */
		Class ciCls = objc_getClass("CIContext");
		if (!ciCls) {
			dlopen("/System/Library/Frameworks/CoreImage.framework/CoreImage", RTLD_LAZY);
			ciCls = objc_getClass("CIContext");
		}
		if (ciCls) {
			hw_hook_method(ciCls, sel_registerName("initWithOptions:"),
			    (IMP)hw_hook_ci_init_with_opts, (IMP *)&g_orig_ci_init_with_opts, NO);
			hw_hook_method(ciCls, sel_registerName("init"),
			    (IMP)hw_hook_ci_init, (IMP *)&g_orig_ci_init, NO);
			hw_hook_method(ciCls, sel_registerName("contextWithOptions:"),
			    (IMP)hw_hook_ci_ctx_with_opts, (IMP *)&g_orig_ci_ctx_with_opts, YES);
			hw_hook_method(ciCls, sel_registerName("context"),
			    (IMP)hw_hook_ci_ctx, (IMP *)&g_orig_ci_ctx, YES);
		}

		/* 4. 为 Weather/WeatherWidget 兜底 CLLocationManager 授权状态，避免小卡片卡在灰蓝占位骨架 */
		Class clCls = objc_getClass("CLLocationManager");
		if (!clCls) {
			dlopen("/System/Library/Frameworks/CoreLocation.framework/CoreLocation", RTLD_LAZY);
			clCls = objc_getClass("CLLocationManager");
		}
		if (clCls) {
			hw_hook_method(clCls, sel_registerName("authorizationStatus"),
			    (IMP)hw_hook_cl_inst_auth, (IMP *)&g_orig_cl_inst_auth, NO);
			hw_hook_method(clCls, sel_registerName("_authorizationStatus"),
			    (IMP)hw_hook_cl_priv_auth, (IMP *)&g_orig_cl_priv_auth, NO);
			hw_hook_method(clCls, sel_registerName("authorizationStatus"),
			    (IMP)hw_hook_cl_cls_auth, (IMP *)&g_orig_cl_cls_auth, YES);
			hw_hook_method(clCls, sel_registerName("authorizationStatusForBundleIdentifier:"),
			    (IMP)hw_hook_cl_cls_auth_bid, (IMP *)&g_orig_cl_cls_auth_bid, YES);
			hw_hook_method(clCls, sel_registerName("authorizationStatusForBundle:"),
			    (IMP)hw_hook_cl_cls_auth_bundle, (IMP *)&g_orig_cl_cls_auth_bundle, YES);
			hw_hook_method(clCls, sel_registerName("isAuthorizedForWidgetUpdates"),
			    (IMP)hw_hook_cl_widget_auth, (IMP *)&g_orig_cl_widget_auth, NO);
			hw_hook_method(clCls, sel_registerName("location"),
			    (IMP)hw_hook_cl_location, (IMP *)&g_orig_cl_location, NO);
			hw_hook_method(clCls, sel_registerName("startUpdatingLocation"),
			    (IMP)hw_hook_cl_start_updating, (IMP *)&g_orig_cl_start_updating, NO);
			hw_hook_method(clCls, sel_registerName("stopUpdatingLocation"),
			    (IMP)hw_hook_cl_stop_updating, (IMP *)&g_orig_cl_stop_updating, NO);
			hw_hook_method(clCls, sel_registerName("requestLocation"),
			    (IMP)hw_hook_cl_request_location, (IMP *)&g_orig_cl_request_location, NO);
			hw_hook_method(clCls, sel_registerName("initWithEffectiveBundleIdentifier:delegate:onQueue:"),
			    (IMP)hw_hook_cl_init_ebid, (IMP *)&g_orig_cl_init_ebid, NO);
			hw_hook_method(clCls, sel_registerName("initWithEffectiveBundle:delegate:onQueue:"),
			    (IMP)hw_hook_cl_init_ebundle, (IMP *)&g_orig_cl_init_ebundle, NO);
			hw_hook_method(clCls, sel_registerName("initWithEffectiveBundlePath:delegate:onQueue:"),
			    (IMP)hw_hook_cl_init_epath, (IMP *)&g_orig_cl_init_epath, NO);
		}

		hw_logf("hakios: weather: bridge active for %s (JWT disabled + Xiaomi URLProtocol + SafeCIContext + CLAuthQueueSafe)\n",
		    progname);
	}
}

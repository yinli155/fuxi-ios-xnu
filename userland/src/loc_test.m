/*
 * loc_test: CoreLocation / locationd / gpsd 诊断与授权验证工具。
 *
 * 用法:
 *   loc_test dump_methods                  输出 CLLocationManager 公开/私有类方法
 *   loc_test enable                        启用定位服务并尝试为关键客户端授权
 *   loc_test status                        带超时探测 Mach 服务、定位开关、授权与缓存文件
 *   loc_test watch SECONDS                 通过 CLLocationManager & CLGeocoder 监听定位更新
 */
#import <CoreLocation/CoreLocation.h>
#import <Foundation/Foundation.h>
#include <dirent.h>
#include <dlfcn.h>
#include <mach/mach.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

extern CFTypeRef CLCopyTechnologiesInUse(void);
extern CFTypeRef CLCopyAppsUsingLocation(void);
extern CFTypeRef CLCopyActiveClientsUsingLocation(void);
extern BOOL CLPingDaemon(void);
extern mach_port_t bootstrap_port;
extern kern_return_t bootstrap_look_up(mach_port_t bp, const char *service_name, mach_port_t *sp);

/* 统一带超时的异步执行包装器，防止单个同步 XPC 调用卡死整个 rc.jobs 启动队列 */
static BOOL
run_timed_step(const char *label, double timeout_sec, void (^block)(void))
{
	printf("loc_test: [step] %s...\n", label);
	fflush(stdout);
	dispatch_semaphore_t sem = dispatch_semaphore_create(0);
	dispatch_async(dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0), ^{
		@autoreleasepool {
			block();
		}
		dispatch_semaphore_signal(sem);
	});
	dispatch_time_t dl = dispatch_time(DISPATCH_TIME_NOW, (int64_t)(timeout_sec * (double)NSEC_PER_SEC));
	if (dispatch_semaphore_wait(sem, dl) != 0) {
		printf("loc_test: TIMEOUT (%.1fs) in %s\n", timeout_sec, label);
		fflush(stdout);
		return NO;
	}
	return YES;
}

static void
probe_mach_services(void)
{
	const char *services[] = {
		"com.apple.locationd.synchronous",
		"com.apple.locationd.registration",
		"com.apple.locationd.spi",
		"com.apple.locationd.simulation",
		"com.apple.gpsd",
		"com.apple.wifi.manager",
	};
	for (size_t i = 0; i < sizeof(services) / sizeof(services[0]); i++) {
		mach_port_t port = MACH_PORT_NULL;
		kern_return_t kr = bootstrap_look_up(bootstrap_port, services[i], &port);
		printf("  mach[%s] kr=0x%x port=0x%x\n", services[i], (unsigned int)kr, (unsigned int)port);
		if (kr == KERN_SUCCESS && port != MACH_PORT_NULL) {
			mach_port_deallocate(mach_task_self(), port);
		}
	}
	fflush(stdout);
}

static void
dump_dir_and_plist(const char *dir_path)
{
	DIR *d = opendir(dir_path);
	if (!d) {
		printf("  dir[%s]: missing (%d)\n", dir_path, errno);
		fflush(stdout);
		return;
	}
	printf("  dir[%s]:\n", dir_path);
	struct dirent *de = NULL;
	while ((de = readdir(d)) != NULL) {
		if (de->d_name[0] == '.') {
			continue;
		}
		char full[512];
		snprintf(full, sizeof(full), "%s/%s", dir_path, de->d_name);
		struct stat st;
		if (stat(full, &st) == 0) {
			printf("    %s size=%lld mode=%o\n", de->d_name, (long long)st.st_size, st.st_mode & 07777);
		} else {
			printf("    %s (stat failed)\n", de->d_name);
		}
		if (strstr(de->d_name, ".plist") && st.st_size > 0 && st.st_size < 131072) {
			NSData *data = [NSData dataWithContentsOfFile:[NSString stringWithUTF8String:full]];
			if (data) {
				NSError *err = nil;
				id obj = [NSPropertyListSerialization propertyListWithData:data
										     options:NSPropertyListImmutable
										      format:NULL
										       error:&err];
				if (obj) {
					NSString *desc = [[obj description] stringByReplacingOccurrencesOfString:@"\n" withString:@" "];
					if (desc.length > 1000) {
						desc = [[desc substringToIndex:1000] stringByAppendingString:@"..."];
					}
					printf("      plist: %s\n", desc.UTF8String);
				} else if (err) {
					printf("      plist parse err: %s\n", err.localizedDescription.UTF8String);
				}
			}
		}
	}
	closedir(d);
	fflush(stdout);
}

@interface LocDelegate : NSObject <CLLocationManagerDelegate>
@property (nonatomic, assign) BOOL gotFix;
@property (nonatomic, assign) BOOL geocodeDone;
@property (nonatomic, strong) CLLocation *lastLocation;
@property (nonatomic, strong) CLGeocoder *geocoder;
@end

@implementation LocDelegate

- (void)locationManagerDidChangeAuthorization:(CLLocationManager *)manager {
	CLAuthorizationStatus st = manager.authorizationStatus;
	CLAccuracyAuthorization acc = manager.accuracyAuthorization;
	printf("loc_test: delegate didChangeAuthorization: status=%d accuracyAuth=%ld\n", (int)st, (long)acc);
	fflush(stdout);
	if (st == kCLAuthorizationStatusAuthorizedAlways || st == kCLAuthorizationStatusAuthorizedWhenInUse) {
		[manager startUpdatingLocation];
		[manager requestLocation];
	}
}

- (void)locationManager:(CLLocationManager *)manager didUpdateLocations:(NSArray<CLLocation *> *)locations {
	for (CLLocation *loc in locations) {
		self.gotFix = YES;
		self.lastLocation = loc;
		BOOL sim = NO, acc = NO;
		if (@available(iOS 15.0, *)) {
			if (loc.sourceInformation) {
				sim = loc.sourceInformation.isSimulatedBySoftware;
				acc = loc.sourceInformation.isProducedByAccessory;
			}
		}
		printf("loc_test: LOCATION_FIX lat=%.6f lon=%.6f alt=%.2f hAcc=%.1f vAcc=%.1f speed=%.2f course=%.1f sim=%d ext=%d ts=%.0f\n",
		    loc.coordinate.latitude, loc.coordinate.longitude, loc.altitude,
		    loc.horizontalAccuracy, loc.verticalAccuracy, loc.speed, loc.course,
		    sim ? 1 : 0, acc ? 1 : 0, [loc.timestamp timeIntervalSince1970]);
		fflush(stdout);
	}
	if (self.lastLocation && !self.geocodeDone && !self.geocoder.geocoding) {
		if (!self.geocoder) {
			self.geocoder = [[CLGeocoder alloc] init];
		}
		CLLocation *target = self.lastLocation;
		__weak LocDelegate *weakSelf = self;
		[self.geocoder reverseGeocodeLocation:target completionHandler:^(NSArray<CLPlacemark *> *placemarks, NSError *error) {
			LocDelegate *strongSelf = weakSelf;
			if (strongSelf) {
				strongSelf.geocodeDone = YES;
			}
			if (error) {
				printf("loc_test: reverseGeocode error: %s (%ld)\n",
				    error.domain.UTF8String, (long)error.code);
			} else if (placemarks.count > 0) {
				CLPlacemark *pm = placemarks.firstObject;
				printf("loc_test: GEOCODE country=%s admin=%s locality=%s subLocality=%s name=%s\n",
				    pm.country ? pm.country.UTF8String : "-",
				    pm.administrativeArea ? pm.administrativeArea.UTF8String : "-",
				    pm.locality ? pm.locality.UTF8String : "-",
				    pm.subLocality ? pm.subLocality.UTF8String : "-",
				    pm.name ? pm.name.UTF8String : "-");
			} else {
				printf("loc_test: reverseGeocode returned 0 placemarks\n");
			}
			fflush(stdout);
		}];
	}
}

- (void)locationManager:(CLLocationManager *)manager didFailWithError:(NSError *)error {
	printf("loc_test: delegate didFailWithError: domain=%s code=%ld desc=%s\n",
	    error.domain.UTF8String, (long)error.code, error.localizedDescription.UTF8String);
	fflush(stdout);
}

@end

static void
cmd_dump_methods(void)
{
	Class meta = object_getClass([CLLocationManager class]);
	unsigned int cnt = 0;
	Method *methods = class_copyMethodList(meta, &cnt);
	printf("loc_test: CLLocationManager class methods (%u total):\n", cnt);
	for (unsigned int i = 0; i < cnt; i++) {
		const char *name = sel_getName(method_getName(methods[i]));
		if (strstr(name, "Authoriz") || strstr(name, "authoriz") || strstr(name, "Location") ||
		    strstr(name, "location") || strstr(name, "Daemon") || strstr(name, "Status")) {
			printf("  + %s  [%s]\n", name, method_getTypeEncoding(methods[i]));
		}
	}
	free(methods);
	fflush(stdout);
}

static void
cmd_status(void)
{
	printf("loc_test: === STATUS DIAGNOSTICS ===\n");
	fflush(stdout);

	run_timed_step("bootstrap_look_up", 3.0, ^{
		probe_mach_services();
	});

	__block BOOL enabled = NO;
	run_timed_step("CLLocationManager locationServicesEnabled", 3.5, ^{
		enabled = [CLLocationManager locationServicesEnabled];
		printf("  locationServicesEnabled=%d\n", enabled ? 1 : 0);
		fflush(stdout);
	});

	__block BOOL ping = NO;
	run_timed_step("CLPingDaemon", 3.5, ^{
		void *pPing = dlsym(RTLD_DEFAULT, "CLPingDaemon");
		if (pPing) {
			ping = ((BOOL (*)(void))pPing)();
			printf("  CLPingDaemon=%d\n", ping ? 1 : 0);
		} else {
			printf("  CLPingDaemon=(missing symbol)\n");
		}
		fflush(stdout);
	});

	run_timed_step("authorizationStatusForBundleIdentifier", 3.5, ^{
		SEL sAuth = NSSelectorFromString(@"authorizationStatusForBundleIdentifier:");
		Class cls = [CLLocationManager class];
		if ([cls respondsToSelector:sAuth]) {
			NSArray *ids = @[
				@"com.apple.Maps",
				@"com.apple.weather",
				@"com.hakios.loc-test",
				@"com.apple.locationd.bundle-/System/Library/LocationBundles/WiFi.bundle",
			];
			for (NSString *bid in ids) {
				int st = ((int (*)(id, SEL, id))objc_msgSend)(cls, sAuth, bid);
				printf("  auth[%s] = %d\n", bid.UTF8String, st);
			}
		} else {
			printf("  authorizationStatusForBundleIdentifier: unavailable\n");
		}
		fflush(stdout);
	});

	run_timed_step("CLCopyTechnologiesInUse", 3.5, ^{
		void *pTech = dlsym(RTLD_DEFAULT, "CLCopyTechnologiesInUse");
		if (pTech) {
			CFTypeRef t = ((CFTypeRef (*)(void))pTech)();
			if (t) {
				NSString *desc = [(__bridge id)t description];
				NSString *flat = [desc stringByReplacingOccurrencesOfString:@"\n" withString:@" "];
				printf("  CLCopyTechnologiesInUse: %s\n", flat.UTF8String);
				CFRelease(t);
			} else {
				printf("  CLCopyTechnologiesInUse: (null)\n");
			}
		}
		fflush(stdout);
	});

	run_timed_step("CLCopyAppsUsingLocation", 3.5, ^{
		void *pApps = dlsym(RTLD_DEFAULT, "CLCopyAppsUsingLocation");
		if (pApps) {
			CFTypeRef a = ((CFTypeRef (*)(void))pApps)();
			if (a) {
				NSDictionary *dict = (__bridge NSDictionary *)a;
				printf("  CLCopyAppsUsingLocation count=%lu\n", (unsigned long)dict.count);
				for (id k in dict) {
					printf("    app: %s\n", [[k description] UTF8String]);
				}
				CFRelease(a);
			} else {
				printf("  CLCopyAppsUsingLocation: (null)\n");
			}
		}
		fflush(stdout);
	});

	printf("loc_test: === CACHE & PREF INSPECTION ===\n");
	dump_dir_and_plist("/var/root/Library/Caches/locationd");
	dump_dir_and_plist("/var/mobile/Library/locationd");
	fflush(stdout);
}

/* 通过 LaunchServices 注册 LocTest.app，避免 locationd 因 -10814 拒绝授权 */
static void
register_app_in_ls(void)
{
	dlopen("/System/Library/Frameworks/CoreServices.framework/CoreServices", RTLD_LAZY);
	Class wsCls = objc_getClass("LSApplicationWorkspace");
	Class proxyCls = objc_getClass("LSApplicationProxy");
	if (wsCls == Nil) {
		printf("  LSApplicationWorkspace class not available\n");
		fflush(stdout);
		return;
	}
	SEL sDefault = sel_registerName("defaultWorkspace");
	SEL sReg = sel_registerName("registerApplicationDictionary:");
	SEL sProxyForId = sel_registerName("applicationProxyForIdentifier:");
	SEL sIsInstalled = sel_registerName("isInstalled");
	SEL sBundleURL = sel_registerName("bundleURL");

	id ws = [wsCls respondsToSelector:sDefault] ? ((id (*)(id, SEL))objc_msgSend)(wsCls, sDefault) : nil;
	if (ws == nil || ![ws respondsToSelector:sReg]) {
		printf("  LSApplicationWorkspace registerApplicationDictionary: unavailable (ws=%p)\n", ws);
		fflush(stdout);
		return;
	}

	NSString *bundlePath = [[NSBundle mainBundle] bundlePath];
	if (bundlePath.length == 0 || ![bundlePath hasSuffix:@".app"]) {
		bundlePath = @"/redwood/Applications/LocTest.app";
	}
	bundlePath = [bundlePath stringByStandardizingPath];

	if (proxyCls != Nil && [proxyCls respondsToSelector:sProxyForId]) {
		id proxy = ((id (*)(id, SEL, id))objc_msgSend)(proxyCls, sProxyForId, @"com.hakios.loc-test");
		BOOL installed = proxy && [proxy respondsToSelector:sIsInstalled] &&
		    ((BOOL (*)(id, SEL))objc_msgSend)(proxy, sIsInstalled);
		if (installed) {
			id bUrl = [proxy respondsToSelector:sBundleURL] ?
			    ((id (*)(id, SEL))objc_msgSend)(proxy, sBundleURL) : nil;
			printf("  LS already knows com.hakios.loc-test (url=%s)\n",
			    bUrl ? [[bUrl description] UTF8String] : "(null)");
			fflush(stdout);
			return;
		}
	}

	NSDictionary *entDict = @{
		@"application-identifier": @"com.hakios.loc-test",
		@"com.apple.CoreLocation.PrivateMode": @YES,
		@"com.apple.locationd.activity": @YES,
		@"com.apple.locationd.authorizeapplications": @YES,
		@"com.apple.locationd.configure": @YES,
		@"com.apple.locationd.effective_bundle": @YES,
		@"com.apple.locationd.prompt_behavior": @YES,
		@"com.apple.locationd.simulation": @YES,
		@"com.apple.locationd.status": @YES,
		@"com.apple.lsapplicationworkspace.rebuildappdatabases": @YES,
		@"com.apple.private.coreservices.canmaplsdatabase": @YES,
		@"com.apple.private.security.no-container": @YES,
		@"com.apple.private.security.no-sandbox": @YES,
		@"com.apple.private.security.storage.Location": @YES,
		@"platform-application": @YES,
	};

	BOOL ok = NO;
	for (NSString *appType in @[ @"System", @"User" ]) {
		NSMutableDictionary *regDict = [NSMutableDictionary dictionary];
		regDict[@"Entitlements"] = entDict;
		regDict[@"ApplicationType"] = appType;
		regDict[@"CFBundleIdentifier"] = @"com.hakios.loc-test";
		regDict[@"CodeInfoIdentifier"] = @"com.hakios.loc-test";
		regDict[@"CompatibilityState"] = @0;
		regDict[@"IsContainerized"] = @NO;
		regDict[@"IsDeletable"] = @NO;
		regDict[@"Path"] = bundlePath;
		regDict[@"SignerOrganization"] = @"Apple Inc.";
		regDict[@"SignatureVersion"] = @132352;
		regDict[@"SignerIdentity"] = @"Apple iPhone OS Application Signing";
		regDict[@"IsAdHocSigned"] = @YES;
		regDict[@"LSInstallType"] = @1;
		regDict[@"HasMIDBasedSINF"] = @NO;
		regDict[@"MissingSINF"] = @NO;
		regDict[@"FamilyID"] = @0;
		regDict[@"IsOnDemandInstallCapable"] = @NO;
		regDict[@"HasAppGroupContainers"] = @NO;
		regDict[@"HasSystemGroupContainers"] = @NO;
		regDict[@"_LSBundlePlugins"] = @{};

		ok = ((BOOL (*)(id, SEL, id))objc_msgSend)(ws, sReg, regDict);
		printf("  LS registerApplicationDictionary(%s, type=%s) -> %d\n",
		    bundlePath.UTF8String, appType.UTF8String, ok ? 1 : 0);
		fflush(stdout);
		if (ok) {
			break;
		}
	}

	if (proxyCls != Nil && [proxyCls respondsToSelector:sProxyForId]) {
		id proxy = ((id (*)(id, SEL, id))objc_msgSend)(proxyCls, sProxyForId, @"com.hakios.loc-test");
		BOOL installed = proxy && [proxy respondsToSelector:sIsInstalled] &&
		    ((BOOL (*)(id, SEL))objc_msgSend)(proxy, sIsInstalled);
		id bUrl = (proxy && [proxy respondsToSelector:sBundleURL]) ?
		    ((id (*)(id, SEL))objc_msgSend)(proxy, sBundleURL) : nil;
		printf("  LS verify after register: proxy=%p installed=%d url=%s\n",
		    proxy, installed ? 1 : 0,
		    bUrl ? [[bUrl description] UTF8String] : "(null)");
		fflush(stdout);
	}
}

static void
cmd_enable(void)
{
	run_timed_step("registerApplicationDictionary", 5.0, ^{
		register_app_in_ls();
	});

	Class cls = [CLLocationManager class];
	run_timed_step("setLocationServicesEnabled:YES", 4.0, ^{
		SEL sEn = NSSelectorFromString(@"setLocationServicesEnabled:");
		if ([cls respondsToSelector:sEn]) {
			((void (*)(id, SEL, BOOL))objc_msgSend)(cls, sEn, YES);
			printf("  called +[CLLocationManager setLocationServicesEnabled:YES]\n");
		} else {
			printf("  setLocationServicesEnabled: not available\n");
		}
		fflush(stdout);
	});

	run_timed_step("setAuthorizationStatusByType", 4.0, ^{
		SEL sByTypeId = NSSelectorFromString(@"setAuthorizationStatusByType:forBundleIdentifier:");
		SEL sById = NSSelectorFromString(@"setAuthorizationStatus:forBundleIdentifier:");
		SEL sByTypePath = NSSelectorFromString(@"setAuthorizationStatusByType:forBundlePath:");
		SEL sByPath = NSSelectorFromString(@"setAuthorizationStatus:forBundlePath:");

		NSArray *bids = @[
			@"com.apple.Maps",
			@"com.apple.weather",
			@"com.apple.weather.widget",
			@"com.apple.mobilesafari",
			@"com.hakios.loc-test",
			@"com.apple.locationd.bundle-/System/Library/LocationBundles/WiFi.bundle",
		];
		for (NSString *bid in bids) {
			if ([cls respondsToSelector:sByTypeId]) {
				((void (*)(id, SEL, int, id))objc_msgSend)(cls, sByTypeId, 3, bid);
			} else if ([cls respondsToSelector:sById]) {
				((void (*)(id, SEL, int, id))objc_msgSend)(cls, sById, 3, bid);
			}
		}
		NSArray *paths = @[
			@"/System/Library/LocationBundles/WiFi.bundle",
			@"/Applications/Maps.app",
			@"/Applications/Weather.app",
			@"/redwood/Applications/LocTest.app",
			@"/redwood/bin/loc_test",
		];
		for (NSString *bp in paths) {
			if ([cls respondsToSelector:sByTypePath]) {
				((void (*)(id, SEL, int, id))objc_msgSend)(cls, sByTypePath, 3, bp);
			} else if ([cls respondsToSelector:sByPath]) {
				((void (*)(id, SEL, int, id))objc_msgSend)(cls, sByPath, 3, bp);
			}
		}
		printf("  authorization applied for %lu ids, %lu paths\n",
		    (unsigned long)bids.count, (unsigned long)paths.count);
		fflush(stdout);
	});

	/* 等待 LaunchServices 与 locationd 同步应用记录与授权状态 */
	usleep(500000);
	run_timed_step("verify LocTest authStatus after register+enable", 3.0, ^{
		CLLocationManager *chk = [[CLLocationManager alloc] init];
		int st = (int)chk.authorizationStatus;
		printf("  LocTest authorizationStatus=%d accAuth=%ld\n", st, (long)chk.accuracyAuthorization);
		if (st == 0) {
			SEL sByTypeId = NSSelectorFromString(@"setAuthorizationStatusByType:forBundleIdentifier:");
			SEL sByTypePath = NSSelectorFromString(@"setAuthorizationStatusByType:forBundlePath:");
			if ([cls respondsToSelector:sByTypeId]) {
				((void (*)(id, SEL, int, id))objc_msgSend)(cls, sByTypeId, 4, @"com.hakios.loc-test");
			}
			if ([cls respondsToSelector:sByTypePath]) {
				((void (*)(id, SEL, int, id))objc_msgSend)(cls, sByTypePath, 4, @"/redwood/Applications/LocTest.app");
			}
			usleep(300000);
			printf("  after WhenInUse(4) fallback: authStatus=%d\n", (int)chk.authorizationStatus);
		}
		fflush(stdout);
	});
	cmd_status();
}

static void
cmd_watch(int seconds)
{
	@autoreleasepool {
		__block BOOL lsEnabled = NO;
		run_timed_step("watch precheck locationServicesEnabled", 3.0, ^{
			lsEnabled = [CLLocationManager locationServicesEnabled];
		});

		CLLocationManager *mgr = [[CLLocationManager alloc] init];
		LocDelegate *del = [[LocDelegate alloc] init];
		mgr.delegate = del;
		mgr.desiredAccuracy = kCLLocationAccuracyBest;
		mgr.distanceFilter = kCLDistanceFilterNone;

		printf("loc_test: watch(%ds) initial enabled=%d authStatus=%d accAuth=%ld\n",
		    seconds,
		    lsEnabled ? 1 : 0,
		    (int)mgr.authorizationStatus,
		    (long)mgr.accuracyAuthorization);
		fflush(stdout);

		[mgr requestWhenInUseAuthorization];
		[mgr requestAlwaysAuthorization];
		[mgr startUpdatingLocation];
		[mgr requestLocation];

		NSDate *deadline = [NSDate dateWithTimeIntervalSinceNow:seconds];
		int ticks = 0;
		while ([[NSDate date] compare:deadline] == NSOrderedAscending) {
			@autoreleasepool {
				CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.5, false);
			}
			ticks++;
			if (ticks % 10 == 0) {
				CLLocation *cur = mgr.location;
				printf("loc_test: watch heartbeat t=%.1fs gotFix=%d auth=%d curLoc=%s\n",
				    ticks * 0.5, del.gotFix ? 1 : 0, (int)mgr.authorizationStatus,
				    cur ? [[cur description] UTF8String] : "(null)");
				fflush(stdout);
			}
			if (del.gotFix && del.geocodeDone) {
				break;
			}
		}
		if (!del.gotFix) {
			printf("loc_test: TIMEOUT after %d s with no location fix\n", seconds);
		}
		[mgr stopUpdatingLocation];
		fflush(stdout);
	}
}

int
main(int argc, char **argv)
{
	/* 强制行缓冲输出，防止子进程尚未退出时 stdout 滞留缓冲丢日志 */
	setvbuf(stdout, NULL, _IOLBF, 0);
	setvbuf(stderr, NULL, _IOLBF, 0);

	@autoreleasepool {
		/* 若被 SpringBoard/RunningBoard 附带 UIKit `-...` 参数唤醒，直接静默返回避免反复拉起 */
		if (argc >= 2 && argv[1][0] == '-') {
			return 0;
		}
		for (int i = 1; i < argc; i++) {
			if (strcmp(argv[i], "dump_methods") == 0) {
				cmd_dump_methods();
			} else if (strcmp(argv[i], "status") == 0) {
				cmd_status();
			} else if (strcmp(argv[i], "enable") == 0) {
				cmd_enable();
			} else if (strcmp(argv[i], "watch") == 0 && i + 1 < argc) {
				cmd_watch(atoi(argv[++i]));
			} else {
				fprintf(stderr, "loc_test: unknown arg %s\n", argv[i]);
				return 1;
			}
		}
		if (argc < 2) {
			cmd_dump_methods();
			cmd_status();
		}
	}
	return 0;
}

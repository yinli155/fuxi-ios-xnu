#import <Foundation/Foundation.h>
#import <CommonCrypto/CommonDigest.h>
#include <errno.h>
#include <fcntl.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

static void say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void say(const char *fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    printf("[sapd-stage] %s\n", buf);
    fflush(stdout);
}

typedef struct {
    const char *name;
    const char *dst_dir;
    size_t expected_size;
    const char *expected_sha256;
} asset_spec_t;

static const asset_spec_t kAssets[] = {
    { "CommerceCore",      "/private/var/sapd-home/Library/Caches/ipatool/sap/apple-assets-v2",      207744,   "c5401e57402230f3c876409d295319ddf1e61287bc882683c5d61277be7bc1f2" },
    { "CommerceKit",       "/private/var/sapd-home/Library/Caches/ipatool/sap/apple-assets-v2",      3271840,  "b84ff12c21987856c0a17b78f1ad82b73195a6dec5f3b208a17d245555a2c8a2" },
    { "CoreFP",            "/private/var/sapd-home/Library/Caches/ipatool/sap/apple-assets-v2",      29014912, "f19141336be4198d0f8991bb00017c915efc7aeaece36c345f7faa1237ea6074" },
    { "CoreFP.icxs",       "/private/var/sapd-home/Library/Caches/ipatool/sap/apple-assets-v2",      5288352,  "473e78af86979f5bd4f6269561caf770b3d16c098d918846eeac8cdd2fe6566a" },
    { "storeagent",        "/private/var/sapd-home/Library/Caches/ipatool/sap/apple-storeagent-v1",  2580176,  "70ce036f9dbcbc04db9511ebd08de0dd3cbc35ccc9d44b089c90170cb5453c59" },
};

static void secure_zero(void *ptr, size_t len) {
    if (!ptr || len == 0) return;
    volatile unsigned char *p = (volatile unsigned char *)ptr;
    while (len--) *p++ = 0;
}

static NSString *read_harness_token_header(const char *path) {
    if (!path || !path[0]) return nil;
    FILE *f = fopen(path, "r");
    if (!f) return nil;
    char raw[128] = {0};
    char hex[65] = {0};
    size_t nr = fread(raw, 1, sizeof(raw) - 1, f);
    fclose(f);
    size_t len = 0;
    for (size_t i = 0; i < nr && len < 64; i++) {
        char c = raw[i];
        if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F')) {
            hex[len++] = c;
        }
    }
    hex[len] = '\0';
    secure_zero(raw, sizeof(raw));
    NSString *res = (len == 64) ? [NSString stringWithUTF8String:hex] : nil;
    secure_zero(hex, sizeof(hex));
    return res;
}

static bool verify_file_sha256(const char *path, size_t expected_size, const char *expected_hex) {
    struct stat st;
    if (stat(path, &st) != 0 || (size_t)st.st_size != expected_size) return false;
    int fd = open(path, O_RDONLY);
    if (fd < 0) return false;
    CC_SHA256_CTX ctx;
    CC_SHA256_Init(&ctx);
    unsigned char buf[65536];
    ssize_t n;
    while ((n = read(fd, buf, sizeof(buf))) > 0) {
        CC_SHA256_Update(&ctx, buf, (CC_LONG)n);
    }
    close(fd);
    if (n < 0) return false;
    unsigned char digest[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256_Final(digest, &ctx);
    char hex[65];
    for (int i = 0; i < CC_SHA256_DIGEST_LENGTH; i++) {
        snprintf(hex + i * 2, 3, "%02x", digest[i]);
    }
    hex[64] = '\0';
    return strcasecmp(hex, expected_hex) == 0;
}

static bool download_file(const char *url_str, const char *dst_path, NSDictionary<NSString *, NSString *> *headers, double timeout_s) {
    NSURL *url = [NSURL URLWithString:[NSString stringWithUTF8String:url_str]];
    if (!url) return false;
    NSURLSessionConfiguration *cfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];
    cfg.timeoutIntervalForRequest = timeout_s;
    cfg.timeoutIntervalForResource = timeout_s * 2.0;
    cfg.requestCachePolicy = NSURLRequestReloadIgnoringLocalCacheData;
    NSURLSession *sess = [NSURLSession sessionWithConfiguration:cfg];

    NSMutableURLRequest *req = [NSMutableURLRequest requestWithURL:url];
    req.HTTPMethod = @"GET";
    for (NSString *k in headers) {
        [req setValue:headers[k] forHTTPHeaderField:k];
    }

    __block bool ok = false;
    __block int code = 0;
    dispatch_semaphore_t sem = dispatch_semaphore_create(0);
    NSURLSessionDownloadTask *task = [sess downloadTaskWithRequest:req completionHandler:^(NSURL *loc, NSURLResponse *resp, NSError *err) {
        if ([resp isKindOfClass:[NSHTTPURLResponse class]]) {
            code = (int)((NSHTTPURLResponse *)resp).statusCode;
        }
        if (!err && code == 200 && loc) {
            NSFileManager *fm = [NSFileManager defaultManager];
            NSURL *dst = [NSURL fileURLWithPath:[NSString stringWithUTF8String:dst_path]];
            [fm removeItemAtURL:dst error:nil];
            NSError *mvErr = nil;
            ok = [fm moveItemAtURL:loc toURL:dst error:&mvErr];
            if (!ok) {
                say("move %s failed: %s", dst_path, mvErr ? mvErr.description.UTF8String : "?");
            }
        } else {
            say("download %s failed: http=%d err=%s", url_str, code, err ? err.localizedDescription.UTF8String : "none");
        }
        dispatch_semaphore_signal(sem);
    }];
    [task resume];
    if (dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, (int64_t)((timeout_s * 2.0 + 3.0) * NSEC_PER_SEC))) != 0) {
        [task cancel];
        ok = false;
    }
    [sess invalidateAndCancel];
    return ok;
}

typedef struct {
    int http_status;     /* HTTP status code (e.g. 200, 503); 0 if no HTTP response received */
    int transport_err;   /* Raw NSError.code (e.g. -1004, -1001); 0 on HTTP response */
    char err_domain[64]; /* NSError.domain or "timeout" when transport_err != 0 */
} http_req_result_t;

static http_req_result_t http_req(const char *method, const char *url_str, const char *content_type, NSDictionary *extra_headers,
                                  NSData *body, double timeout_s, NSData **resp_out) {
    http_req_result_t out;
    memset(&out, 0, sizeof(out));
    if (resp_out) *resp_out = nil;

    NSURL *url = [NSURL URLWithString:[NSString stringWithUTF8String:url_str]];
    if (!url) {
        out.transport_err = -1000;
        snprintf(out.err_domain, sizeof(out.err_domain), "invalid_url");
        return out;
    }
    NSURLSessionConfiguration *cfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];
    cfg.timeoutIntervalForRequest = timeout_s;
    cfg.timeoutIntervalForResource = timeout_s;
    cfg.requestCachePolicy = NSURLRequestReloadIgnoringLocalCacheData;
    NSURLSession *sess = [NSURLSession sessionWithConfiguration:cfg];
    NSMutableURLRequest *req = [NSMutableURLRequest requestWithURL:url];
    req.HTTPMethod = [NSString stringWithUTF8String:method];
    if (body) req.HTTPBody = body;
    if (content_type) [req setValue:[NSString stringWithUTF8String:content_type] forHTTPHeaderField:@"Content-Type"];
    for (NSString *k in extra_headers) {
        [req setValue:extra_headers[k] forHTTPHeaderField:k];
    }

    NSLock *lock = [[NSLock alloc] init];
    __block bool timed_out = false;
    __block int status_code = 0;
    __block int terr = 0;
    __block NSString *edom = nil;
    __block NSData *res = nil;
    dispatch_semaphore_t sem = dispatch_semaphore_create(0);
    NSURLSessionDataTask *task = [sess dataTaskWithRequest:req completionHandler:^(NSData *data, NSURLResponse *resp, NSError *err) {
        [lock lock];
        if (!timed_out) {
            if ([resp isKindOfClass:[NSHTTPURLResponse class]]) {
                status_code = (int)((NSHTTPURLResponse *)resp).statusCode;
                terr = 0;
                res = data;
            } else if (err) {
                status_code = 0;
                terr = (int)err.code;
                edom = [err.domain copy];
            }
        }
        [lock unlock];
        dispatch_semaphore_signal(sem);
    }];
    [task resume];
    bool got_sem = (dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, (int64_t)((timeout_s + 2.0) * NSEC_PER_SEC))) == 0);
    [lock lock];
    if (!got_sem) {
        timed_out = true;
        out.http_status = 0;
        out.transport_err = -1001;
        snprintf(out.err_domain, sizeof(out.err_domain), "timeout");
    } else {
        out.http_status = status_code;
        out.transport_err = terr;
        if (edom.length > 0) {
            snprintf(out.err_domain, sizeof(out.err_domain), "%s", edom.UTF8String);
        }
        if (resp_out) *resp_out = res;
    }
    [lock unlock];
    if (!got_sem) {
        [task cancel];
    }
    [sess invalidateAndCancel];
    return out;
}

static bool http_get_text(const char *url_str, char *out_buf, size_t out_sz) {
    NSData *d = nil;
    http_req_result_t r = http_req("GET", url_str, NULL, nil, nil, 3.0, &d);
    if (r.http_status == 200 && r.transport_err == 0 && d) {
        NSString *s = [[[NSString alloc] initWithData:d encoding:NSUTF8StringEncoding]
                       stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]] ?: @"";
        if (out_buf && out_sz > 0) snprintf(out_buf, out_sz, "%s", s.UTF8String);
        return true;
    }
    return false;
}

static bool is_anisetted_lock_held(const char *lock_path) {
    int fd = open(lock_path, O_RDWR | O_CLOEXEC);
    if (fd < 0) return false;
    bool held = false;
    if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
        if (errno == EWOULDBLOCK || errno == EAGAIN) {
            held = true;
        }
    } else {
        (void)flock(fd, LOCK_UN);
    }
    close(fd);
    return held;
}

/* Locale-independent strict RFC 1123 UTC parser: "Tue, 08 Dec 2026 00:55:14 GMT" */
static bool parse_rfc1123_utc(const char *s, time_t *out_sec) {
    if (!s || !out_sec) return false;
    while (*s == ' ' || *s == '\t') s++;
    char wday[8] = {0}, mon_str[8] = {0}, tz[8] = {0}, trailing[4] = {0};
    int day = 0, year = 0, hh = 0, mm = 0, ss = 0;
    int matched = sscanf(s, "%3[A-Za-z], %d %3[A-Za-z] %d %d:%d:%d %3[A-Za-z]%1s",
                         wday, &day, mon_str, &year, &hh, &mm, &ss, tz, trailing);
    if (matched != 8) return false;
    if (strcmp(tz, "GMT") != 0 && strcmp(tz, "UTC") != 0) return false;
    static const char *const kMonths[12] = {
        "Jan", "Feb", "Mar", "Apr", "May", "Jun",
        "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"
    };
    int mon = -1;
    for (int i = 0; i < 12; i++) {
        if (strcmp(mon_str, kMonths[i]) == 0) {
            mon = i;
            break;
        }
    }
    if (mon < 0 || year < 2024 || year > 2036) return false;
    if (day < 1 || day > 31 || hh < 0 || hh > 23 || mm < 0 || mm > 59 || ss < 0 || ss > 60) return false;
    if (ss == 60) ss = 59; /* clamp leap second safely */

    struct tm tm_in;
    memset(&tm_in, 0, sizeof(tm_in));
    tm_in.tm_year = year - 1900;
    tm_in.tm_mon = mon;
    tm_in.tm_mday = day;
    tm_in.tm_hour = hh;
    tm_in.tm_min = mm;
    tm_in.tm_sec = ss;
    struct tm tm_check = tm_in;
    time_t epoch = timegm(&tm_check);
    if (epoch == (time_t)-1) return false;
    /* Reject calendar rollovers such as Feb 30 or Apr 31. */
    if (tm_check.tm_year != tm_in.tm_year || tm_check.tm_mon != tm_in.tm_mon ||
        tm_check.tm_mday != tm_in.tm_mday || tm_check.tm_hour != tm_in.tm_hour ||
        tm_check.tm_min != tm_in.tm_min || tm_check.tm_sec != tm_in.tm_sec) {
        return false;
    }
    /* Reasonable UTC window: [2024-01-01T00:00:00Z, 2036-01-01T00:00:00Z] */
    if ((long long)epoch < 1704067200LL || (long long)epoch > 2082758400LL) return false;
    *out_sec = epoch;
    return true;
}

static bool http_fetch_date_header(const char *method, const char *url_str, double timeout_s,
                                   char *date_buf, size_t date_sz, int *http_status_out) {
    if (!method || !url_str || !date_buf || date_sz < 16) return false;
    date_buf[0] = '\0';
    if (http_status_out) *http_status_out = 0;

    NSURL *url = [NSURL URLWithString:[NSString stringWithUTF8String:url_str]];
    if (!url) return false;
    NSURLSessionConfiguration *cfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];
    cfg.timeoutIntervalForRequest = timeout_s;
    cfg.timeoutIntervalForResource = timeout_s;
    cfg.requestCachePolicy = NSURLRequestReloadIgnoringLocalCacheData;
    NSURLSession *sess = [NSURLSession sessionWithConfiguration:cfg];

    NSMutableURLRequest *req = [NSMutableURLRequest requestWithURL:url];
    req.HTTPMethod = [NSString stringWithUTF8String:method];

    NSLock *lock = [[NSLock alloc] init];
    __block bool timed_out = false;
    __block int status_code = 0;
    __block NSString *date_hdr = nil;
    dispatch_semaphore_t sem = dispatch_semaphore_create(0);

    NSURLSessionDataTask *task = [sess dataTaskWithRequest:req completionHandler:^(NSData *data, NSURLResponse *resp, NSError *err) {
        (void)data;
        (void)err;
        [lock lock];
        if (!timed_out && [resp isKindOfClass:[NSHTTPURLResponse class]]) {
            NSHTTPURLResponse *hr = (NSHTTPURLResponse *)resp;
            status_code = (int)hr.statusCode;
            NSString *dv = [hr valueForHTTPHeaderField:@"Date"];
            if ([dv isKindOfClass:[NSString class]] && dv.length > 0 && dv.length < 128) {
                date_hdr = [dv copy];
            }
        }
        [lock unlock];
        dispatch_semaphore_signal(sem);
    }];
    [task resume];

    bool got_sem = (dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, (int64_t)((timeout_s + 1.5) * NSEC_PER_SEC))) == 0);
    [lock lock];
    if (!got_sem) {
        timed_out = true;
    }
    int final_status = status_code;
    NSString *final_date = date_hdr;
    [lock unlock];

    if (!got_sem) {
        [task cancel];
    }
    [sess invalidateAndCancel];

    if (http_status_out) *http_status_out = final_status;
    if (final_date.length > 0) {
        snprintf(date_buf, date_sz, "%s", final_date.UTF8String);
        return true;
    }
    return false;
}

/* Synchronize XNU wall clock before spawning sapd so Apple GSA/Anisette/MZAuth stay well within +-15m. */
static void sync_system_clock_utc(const char *host_base) {
    char date_buf[128] = {0};
    int http_code = 0;
    time_t target_sec = 0;
    const char *source = NULL;

    /* Tier 1: Direct plain-HTTP Apple edge endpoint (zero TLS clock dependency, works offline from host). */
    if (http_fetch_date_header("HEAD", "http://captive.apple.com/hotspot-detect.html", 3.0,
                               date_buf, sizeof(date_buf), &http_code) &&
        parse_rfc1123_utc(date_buf, &target_sec)) {
        source = "captive.apple.com";
    } else if (host_base && strncmp(host_base, "http://", 7) == 0) {
        /* Tier 2 fallback: LAN host origin /health Date header (works even without WAN). */
        NSURL *baseURL = [NSURL URLWithString:[NSString stringWithUTF8String:host_base]];
        if (baseURL && baseURL.host.length > 0) {
            NSString *originHealth = baseURL.port
                ? [NSString stringWithFormat:@"http://%@:%@/health", baseURL.host, baseURL.port]
                : [NSString stringWithFormat:@"http://%@/health", baseURL.host];
            if (http_fetch_date_header("GET", originHealth.UTF8String, 3.0,
                                       date_buf, sizeof(date_buf), &http_code) &&
                parse_rfc1123_utc(date_buf, &target_sec)) {
                source = "lan-host";
            }
        }
    }

    if (!source) {
        say("clock sync: unavailable (captive + host fallback failed, last_http=%d)", http_code);
        return;
    }

    struct timeval now_tv;
    memset(&now_tv, 0, sizeof(now_tv));
    gettimeofday(&now_tv, NULL);
    long long before = (long long)now_tv.tv_sec;
    long long target = (long long)target_sec;
    long long delta = target - before;
    if (llabs(delta) <= 30) {
        say("clock sync (%s): in-sync delta=%+llds (utc=%lld http=%d)", source, delta, before, http_code);
        return;
    }

    struct timeval set_tv;
    set_tv.tv_sec = target_sec;
    set_tv.tv_usec = 0;
    errno = 0;
    int rc = settimeofday(&set_tv, NULL);
    int saved_errno = errno;
    struct timeval after_tv;
    memset(&after_tv, 0, sizeof(after_tv));
    gettimeofday(&after_tv, NULL);
    say("clock sync (%s): adjusted delta=%+llds before=%lld target=%lld after=%lld http=%d rc=%d errno=%d",
        source, delta, before, target, (long long)after_tv.tv_sec, http_code, rc, saved_errno);
}

static void dump_sapd_log(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) {
        say("sapd.log missing at %s (%s)", path, strerror(errno));
        return;
    }
    char line[512];
    int n = 0;
    while (fgets(line, sizeof(line), f) && n < 60) {
        size_t l = strlen(line);
        while (l > 0 && (line[l - 1] == '\n' || line[l - 1] == '\r')) line[--l] = '\0';
        say("sapd.log: %s", line);
        n++;
    }
    fclose(f);
}

/* Verify on-device macOS CoreADI-26 Anisette headers directly against Apple's live GSA GsService2 o=init
 * using a non-existent probe address (ec=-20970 proves Apple accepted Anisette, zero -80045/-22410). */
static void probe_live_gsa_with_on_device_anisette(NSDictionary *adict) {
    NSString *mid = adict[@"X-Apple-I-MD-M"];
    NSString *otp = adict[@"X-Apple-I-MD"];
    NSString *rinfo = adict[@"X-Apple-I-MD-RINFO"];
    NSString *lu = adict[@"X-Apple-I-MD-LU"];
    NSString *ctime = adict[@"X-Apple-I-Client-Time"];
    NSString *devid = adict[@"X-Mme-Device-Id"];
    if (!mid.length || !otp.length || !rinfo.length) return;

    uint8_t rnd[32];
    arc4random_buf(rnd, sizeof(rnd));
    NSString *a2k = [[NSData dataWithBytes:rnd length:sizeof(rnd)] base64EncodedStringWithOptions:0];
    NSString *xml = [NSString stringWithFormat:
        @"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        @"<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
        @"<plist version=\"1.0\"><dict>"
        @"<key>Header</key><dict><key>Version</key><string>1.0.1</string></dict>"
        @"<key>Request</key><dict>"
        @"<key>A2k</key><data>%@</data>"
        @"<key>cpd</key><dict>"
        @"<key>X-Apple-I-Client-Time</key><string>%@</string>"
        @"<key>X-Apple-I-MD</key><string>%@</string>"
        @"<key>X-Apple-I-MD-LU</key><string>%@</string>"
        @"<key>X-Apple-I-MD-M</key><string>%@</string>"
        @"<key>X-Apple-I-MD-RINFO</key><string>%@</string>"
        @"<key>X-Apple-I-SRL-NO</key><string>0</string>"
        @"<key>X-Mme-Device-Id</key><string>%@</string>"
        @"<key>bootstrap</key><true/><key>capp</key><string>Setup</string>"
        @"<key>ckgen</key><true/><key>loc</key><string>en_US</string>"
        @"<key>pbe</key><false/><key>prkgen</key><true/><key>svct</key><string>iCloud</string>"
        @"</dict>"
        @"<key>o</key><string>init</string>"
        @"<key>ps</key><array><string>s2k</string><string>s2k_fo</string></array>"
        @"<key>u</key><string>hakios_ondevice_probe_20261208@icloud.com</string>"
        @"</dict></dict></plist>",
        a2k, ctime ?: @"2026-12-07T18:00:00Z", otp, lu ?: @"0", mid, rinfo, devid ?: @"0"];

    NSDictionary *hdrs = @{
        @"Accept": @"*/*",
        @"User-Agent": @"akd/1.0 CFNetwork/1408.0.4 Darwin/22.5.0",
        @"X-MMe-Client-Info": @"<iPhone10,3> <iPhone OS;16.5;20F66> <com.apple.AuthKit/1 (com.apple.akd/1.0)>",
        @"X-Mme-Device-Id": devid ?: @"",
        @"X-Apple-I-MD": otp,
        @"X-Apple-I-MD-M": mid,
        @"X-Apple-I-MD-RINFO": rinfo,
        @"X-Apple-I-MD-LU": lu ?: @"",
        @"X-Apple-I-Client-Time": ctime ?: @""
    };
    NSData *resp = nil;
    http_req_result_t gsa_r = http_req("POST", "https://gsa.apple.com/grandslam/GsService2", "text/x-xml-plist", hdrs,
                                       [xml dataUsingEncoding:NSUTF8StringEncoding], 15.0, &resp);
    long ec = 0;
    NSString *em = @"?";
    if (resp.length > 0) {
        id plist = [NSPropertyListSerialization propertyListWithData:resp options:0 format:NULL error:nil];
        if ([plist isKindOfClass:[NSDictionary class]]) {
            NSDictionary *st = plist[@"Response"][@"Status"];
            if ([st isKindOfClass:[NSDictionary class]]) {
                ec = [st[@"ec"] longValue];
                if ([st[@"em"] isKindOfClass:[NSString class]]) em = st[@"em"];
            }
        }
    }
    say("ON_DEVICE_GSA_INIT_PROBE: http=%d transport_err=%d app_ec=%ld em=\"%s\" (%s)",
        gsa_r.http_status, gsa_r.transport_err, ec, em.UTF8String,
        (gsa_r.http_status == 200 && gsa_r.transport_err == 0 && ec == -20970) ? "ANISETTE_ACCEPTED_BY_APPLE_GSA" : "CHECK");
}

int main(int argc, char **argv) {
    @autoreleasepool {
        const char *host_base = (argc > 1 && argv[1][0]) ? argv[1] : "http://192.168.5.5:18099";
        const char *home_dir = "/private/var/sapd-home";
        const char *anisette_home = "/private/var/anisette-home";
        const char *sapd_bin = "/redwood/bin/sapd";
        const char *sapd_log = "/private/var/sapd.log";

        say("=== SAPD_STAGE_BEGIN bin=%s sap_home=%s anisette_home=%s host_seed=%s ===",
            sapd_bin, home_dir, anisette_home, host_base);

        sync_system_clock_utc(host_base);

        NSFileManager *fm = [NSFileManager defaultManager];
        [fm createDirectoryAtPath:@"/private/var/sapd-home/Library/Caches/ipatool/sap/apple-assets-v2"
      withIntermediateDirectories:YES attributes:nil error:nil];
        [fm createDirectoryAtPath:@"/private/var/sapd-home/Library/Caches/ipatool/sap/apple-storeagent-v1"
      withIntermediateDirectories:YES attributes:nil error:nil];
        [fm createDirectoryAtPath:@"/private/var/hakios_sapd"
      withIntermediateDirectories:YES attributes:nil error:nil];
        [fm createDirectoryAtPath:@"/private/var/hakios/fairplay"
      withIntermediateDirectories:YES attributes:@{ NSFilePosixPermissions: @(0700) } error:nil];

        /* Enable native loopback redwood_anisetted (127.0.0.1:6969) via launchd PathState unless explicitly disabled. */
        if (access("/private/var/hakios_sapd/anisette_disabled", F_OK) != 0 &&
            access("/private/var/hakios_sapd/anisette_url.txt", F_OK) != 0) {
            int afd = open("/private/var/hakios_sapd/anisette_url.txt", O_WRONLY | O_CREAT | O_TRUNC, 0644);
            if (afd >= 0) {
                const char *u = "http://127.0.0.1:6969\n";
                (void)write(afd, u, strlen(u));
                (void)fchmod(afd, 0644);
                close(afd);
                say("enabled native redwood_anisetted via /private/var/hakios_sapd/anisette_url.txt");
            }
        }

        bool allow_http_seed = (strncmp(host_base, "http://", 7) == 0 || strncmp(host_base, "https://", 8) == 0);
        NSDictionary<NSString *, NSString *> *seedHeaders = nil;

        int verified = 0;
        int total = (int)(sizeof(kAssets) / sizeof(kAssets[0]));
        for (int i = 0; i < total; i++) {
            char dst[512];
            snprintf(dst, sizeof(dst), "%s/%s", kAssets[i].dst_dir, kAssets[i].name);
            if (verify_file_sha256(dst, kAssets[i].expected_size, kAssets[i].expected_sha256)) {
                say("asset[%s]: persisted & sha256 OK (%zu B)", kAssets[i].name, kAssets[i].expected_size);
                verified++;
                continue;
            }
            if (!allow_http_seed) {
                say("asset[%s]: offline mode, skipping LAN fetch", kAssets[i].name);
                continue;
            }
            if (!seedHeaders) {
                NSString *tok = read_harness_token_header("/redwood/etc/harness.key");
                seedHeaders = tok ? @{ @"X-Harness-Token": tok } : @{};
            }
            char url[512], tmp[528];
            snprintf(url, sizeof(url), "%s/%s", host_base, kAssets[i].name);
            snprintf(tmp, sizeof(tmp), "%s.tmp", dst);
            say("asset[%s]: fetching from %s ...", kAssets[i].name, url);
            if (download_file(url, tmp, seedHeaders, 12.0) && verify_file_sha256(tmp, kAssets[i].expected_size, kAssets[i].expected_sha256)) {
                rename(tmp, dst);
                chmod(dst, 0644);
                say("asset[%s]: downloaded & sha256 OK (%zu B)", kAssets[i].name, kAssets[i].expected_size);
                verified++;
            } else {
                unlink(tmp);
                say("asset[%s]: LAN seed unavailable", kAssets[i].name);
            }
        }
        seedHeaders = nil;
        say("assets ready locally: %d/%d", verified, total);

        /* Spawn dual-engine /redwood/bin/sapd (8099 SAP CoreFP + 6969 Anisette macOS CoreADI-26) */
        int logfd = open(sapd_log, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        posix_spawn_file_actions_t fa;
        posix_spawn_file_actions_init(&fa);
        if (logfd >= 0) {
            posix_spawn_file_actions_adddup2(&fa, logfd, STDOUT_FILENO);
            posix_spawn_file_actions_adddup2(&fa, logfd, STDERR_FILENO);
            posix_spawn_file_actions_addclose(&fa, logfd);
        }
        setenv("HOME", home_dir, 1);
        setenv("ANISETTE_HOME", anisette_home, 1);
        /*
         * A1 low-power Go runtime tuning for sapd (XNU/Darwin arm64 EXC_RESOURCE mitigation):
         *   - GOMAXPROCS=1: sapd serves serialized Unicorn mutexes (CoreFP + CoreADI) for
         *     low-QPS localhost clients (:8099/:6969); confining to 1 P eliminates multi-P
         *     idle-spin, netpoll wakeups, and cross-core migrations on SM8550 8-core.
         *   - GODEBUG=asyncpreemptoff=1: suppresses Go 1.14+ 10 ms SIGURG asynchronous
         *     preemption interrupts during Unicorn CGo emulation, directly resolving the
         *     r632/r633 XNU EXC_RESOURCE 7,270~17,278 wakes/s storm.
         *   - GOGC=200: halves GC sweep frequency during transient Unicorn allocations.
         *   Use overwrite=0 so explicit environment overrides remain honored for A/B debugging.
         */
        setenv("GOMAXPROCS", "1", 0);
        setenv("GODEBUG", "asyncpreemptoff=1", 0);
        setenv("GOGC", "200", 0);
        say("sapd Go runtime env: GOMAXPROCS=%s GODEBUG=%s GOGC=%s",
            getenv("GOMAXPROCS") ?: "", getenv("GODEBUG") ?: "", getenv("GOGC") ?: "");
        char *sargv[] = { (char *)sapd_bin, NULL };
        pid_t pid = 0;
        int sp = posix_spawn(&pid, sapd_bin, &fa, NULL, sargv, environ);
        posix_spawn_file_actions_destroy(&fa);
        if (logfd >= 0) close(logfd);
        if (sp != 0) {
            say("FATAL: posix_spawn(%s) failed: %d (%s)", sapd_bin, sp, strerror(sp));
            return 2;
        }
        say("spawned sapd pid=%d (CoreFP Mescal :8099; :6969 served by launchd redwood_anisetted)", (int)pid);

        char shbuf[64] = "", ahbuf[128] = "";
        bool sap_ready = false, ani_ready = false, ani_fallback_spawned = false;
        const char *anisetted_bin = "/redwood/bin/redwood_anisetted";
        const char *anisetted_log = "/private/var/anisetted.log";
        for (int i = 1; i <= 40; i++) {
            sleep(1);
            if (!sap_ready && http_get_text("http://127.0.0.1:8099/health", shbuf, sizeof(shbuf)) && strcmp(shbuf, "ready") == 0) {
                say("sapd :8099/health -> ready after %ds", i);
                sap_ready = true;
            }
            if (!ani_ready && http_get_text("http://127.0.0.1:6969/health", ahbuf, sizeof(ahbuf)) && ahbuf[0] != '\0') {
                say("redwood_anisetted :6969/health -> %s after %ds", ahbuf, i);
                ani_ready = true;
            }
            if (!ani_ready && !ani_fallback_spawned && i == 6 &&
                access("/private/var/hakios_sapd/anisette_disabled", F_OK) != 0 &&
                access(anisetted_bin, X_OK) == 0) {
                ani_fallback_spawned = true;
                const char *anisetted_lock = "/private/var/hakios_sapd/anisetted.lock";
                if (is_anisetted_lock_held(anisetted_lock)) {
                    say("redwood_anisetted lock held at t=%ds (%s), waiting for launchd instance", i, anisetted_lock);
                } else {
                    int afd_log = open(anisetted_log, O_WRONLY | O_CREAT | O_APPEND, 0644);
                    posix_spawn_file_actions_t afa;
                    posix_spawn_file_actions_init(&afa);
                    if (afd_log >= 0) {
                        posix_spawn_file_actions_adddup2(&afa, afd_log, STDOUT_FILENO);
                        posix_spawn_file_actions_adddup2(&afa, afd_log, STDERR_FILENO);
                        posix_spawn_file_actions_addclose(&afa, afd_log);
                    }
                    char *aargv[] = { (char *)anisetted_bin, NULL };
                    pid_t apid = 0;
                    int asp = posix_spawn(&apid, anisetted_bin, &afa, NULL, aargv, environ);
                    posix_spawn_file_actions_destroy(&afa);
                    if (afd_log >= 0) close(afd_log);
                    if (asp == 0) {
                        say("fallback-spawned redwood_anisetted pid=%d (:6969 not ready & lock unheld at t=%ds)", (int)apid, i);
                    } else {
                        say("fallback posix_spawn(%s) failed: %d (%s)", anisetted_bin, asp, strerror(asp));
                    }
                }
            }
            if (sap_ready && ani_ready) break;
            if (i == 1 || (i % 5) == 0) {
                say("waiting t=%ds sap=[%s] anisette=[%s]", i, shbuf, ahbuf);
            }
        }

        /* 1. Verify on-device SAP signing (127.0.0.1:8099/sign) */
        const char *req1 = "GET /v1/catalog/cn/storefronts HTTP/1.1\r\nHost:x";
        NSData *sig1 = nil;
        http_req_result_t r1 = http_req("POST", "http://127.0.0.1:8099/sign", "application/octet-stream", nil,
                                        [NSData dataWithBytes:req1 length:strlen(req1)], 25.0, &sig1);
        say("ON_DEVICE_SIGN_1: http=%d transport_err=%d sig_bytes=%lu",
            r1.http_status, r1.transport_err, (unsigned long)sig1.length);

        const char *req2 = "{\"guid\":\"02484B494F53\",\"adamId\":\"640199958\"}";
        NSData *sig2 = nil;
        http_req_result_t r2 = http_req("POST", "http://127.0.0.1:8099/sign", "application/octet-stream", nil,
                                        [NSData dataWithBytes:req2 length:strlen(req2)], 20.0, &sig2);
        say("ON_DEVICE_SIGN_2: http=%d transport_err=%d sig_bytes=%lu",
            r2.http_status, r2.transport_err, (unsigned long)sig2.length);

        /* 2. Verify on-device Anisette v3 (127.0.0.1:6969/) */
        NSData *ani1 = nil;
        http_req_result_t ar1 = http_req("GET", "http://127.0.0.1:6969/", NULL, nil, nil, 25.0, &ani1);
        NSDictionary *adict = nil;
        if (ar1.http_status == 200 && ar1.transport_err == 0 && ani1.length > 0) {
            id obj = [NSJSONSerialization JSONObjectWithData:ani1 options:0 error:nil];
            if ([obj isKindOfClass:[NSDictionary class]]) adict = (NSDictionary *)obj;
        }
        say("ON_DEVICE_ANISETTE_1: http=%d transport_err=%d backend=%s mid_len=%lu otp_len=%lu rinfo=%s",
            ar1.http_status, ar1.transport_err,
            [adict[@"X-Hakios-ADI-Backend"] isKindOfClass:[NSString class]] ? ((NSString *)adict[@"X-Hakios-ADI-Backend"]).UTF8String : "?",
            (unsigned long)([adict[@"X-Apple-I-MD-M"] isKindOfClass:[NSString class]] ? ((NSString *)adict[@"X-Apple-I-MD-M"]).length : 0),
            (unsigned long)([adict[@"X-Apple-I-MD"] isKindOfClass:[NSString class]] ? ((NSString *)adict[@"X-Apple-I-MD"]).length : 0),
            [adict[@"X-Apple-I-MD-RINFO"] isKindOfClass:[NSString class]] ? ((NSString *)adict[@"X-Apple-I-MD-RINFO"]).UTF8String : "?");

        if (adict) {
            probe_live_gsa_with_on_device_anisette(adict);
        }

        dump_sapd_log(sapd_log);
        say("=== SAPD_STAGE_END sign1_http=%d(err=%d,%luB) sign2_http=%d(err=%d,%luB) anisette_http=%d(err=%d) ===",
            r1.http_status, r1.transport_err, (unsigned long)sig1.length,
            r2.http_status, r2.transport_err, (unsigned long)sig2.length,
            ar1.http_status, ar1.transport_err);
        return (r1.http_status == 200 && r1.transport_err == 0 && sig1.length > 100 &&
                ar1.http_status == 200 && ar1.transport_err == 0 && adict != nil) ? 0 : 1;
    }
}

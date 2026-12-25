#import <Foundation/Foundation.h>
#import <CoreFoundation/CoreFoundation.h>
#import <objc/runtime.h>
#import <objc/message.h>
#include <dlfcn.h>
#include <dirent.h>
#include <errno.h>
#include <mach/mach.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/utsname.h>
#include <unistd.h>

extern mach_port_t bootstrap_port;
extern kern_return_t bootstrap_look_up(mach_port_t bootstrap, const char *name, mach_port_t *service);

typedef uint32_t io_object_t;
typedef io_object_t io_registry_entry_t;
typedef io_object_t io_service_t;
typedef io_object_t io_iterator_t;
extern const mach_port_t kIOMasterPortDefault;
extern CFMutableDictionaryRef IOServiceMatching(const char *name);
extern io_service_t IOServiceGetMatchingService(mach_port_t mainPort, CFDictionaryRef matching);
extern kern_return_t IOServiceGetMatchingServices(mach_port_t mainPort, CFDictionaryRef matching, io_iterator_t *existing);
extern io_object_t IOIteratorNext(io_iterator_t iterator);
extern CFTypeRef IORegistryEntryCreateCFProperty(io_registry_entry_t entry, CFStringRef key, CFAllocatorRef allocator, uint32_t options);
extern kern_return_t IOObjectRelease(io_object_t object);

typedef struct sqlite3 sqlite3;
typedef struct sqlite3_stmt sqlite3_stmt;
#define SQLITE_OK 0
#define SQLITE_ROW 100
#define SQLITE_OPEN_READONLY 0x00000001

static FILE *g_report = NULL;
static int g_line_count = 0;

static void say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void say(const char *fmt, ...) {
    char buf[2048];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    printf("[appstore-probe] %s\n", buf);
    fflush(stdout);
    if (g_report) {
        fprintf(g_report, "%s\n", buf);
        fflush(g_report);
    }
    g_line_count++;
    if ((g_line_count % 6) == 0) {
        usleep(12000);
    }
}

static void sec(const char *title) {
    say("");
    say("== %s ==", title);
}

static bool path_exists(const char *p) {
    struct stat st;
    return stat(p, &st) == 0;
}

static bool mach_service_reachable(const char *name) {
    mach_port_t port = MACH_PORT_NULL;
    kern_return_t kr = bootstrap_look_up(bootstrap_port, name, &port);
    if (kr == KERN_SUCCESS && port != MACH_PORT_NULL) {
        mach_port_deallocate(mach_task_self(), port);
        return true;
    }
    return false;
}

static int find_procs_by_name(const char *target, pid_t *pids, int max_pids, int *total_procs) {
    int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_ALL, 0 };
    size_t size = 0;
    if (sysctl(mib, 4, NULL, &size, NULL, 0) != 0 || size == 0) return -1;
    struct kinfo_proc *list = (struct kinfo_proc *)malloc(size + 4096);
    if (!list) return -1;
    size += 4096;
    if (sysctl(mib, 4, list, &size, NULL, 0) != 0) {
        free(list);
        return -1;
    }
    int count = (int)(size / sizeof(struct kinfo_proc));
    if (total_procs) *total_procs = count;
    int found = 0;
    for (int i = 0; i < count; i++) {
        const char *comm = list[i].kp_proc.p_comm;
        if (target && strncmp(comm, target, 15) == 0) {
            if (pids && found < max_pids) pids[found] = list[i].kp_proc.p_pid;
            found++;
        }
    }
    free(list);
    return found;
}

static NSString *cf_to_str(CFTypeRef val) {
    if (!val) return @"(nil)";
    CFTypeID tid = CFGetTypeID(val);
    if (tid == CFStringGetTypeID()) {
        return (__bridge NSString *)val;
    } else if (tid == CFDataGetTypeID()) {
        NSData *d = (__bridge NSData *)val;
        const uint8_t *b = (const uint8_t *)d.bytes;
        NSUInteger n = d.length;
        bool printable = (n > 0 && n <= 128);
        NSUInteger text_len = n;
        while (text_len > 0 && b[text_len - 1] == 0) text_len--;
        for (NSUInteger i = 0; i < text_len && printable; i++) {
            if (b[i] < 0x20 || b[i] > 0x7e) printable = false;
        }
        if (printable && text_len > 0) {
            NSString *s = [[NSString alloc] initWithBytes:b length:text_len encoding:NSUTF8StringEncoding];
            if (s) return [NSString stringWithFormat:@"\"%@\" (%luB)", s, (unsigned long)n];
        }
        NSMutableString *hex = [NSMutableString stringWithCapacity:n * 2 + 16];
        NSUInteger lim = n > 32 ? 32 : n;
        for (NSUInteger i = 0; i < lim; i++) [hex appendFormat:@"%02x", b[i]];
        if (n > lim) [hex appendString:@"..."];
        return [NSString stringWithFormat:@"<%s> (%luB)", hex.UTF8String, (unsigned long)n];
    } else if (tid == CFNumberGetTypeID()) {
        return [(__bridge NSNumber *)val stringValue];
    } else if (tid == CFBooleanGetTypeID()) {
        return CFBooleanGetValue((CFBooleanRef)val) ? @"true" : @"false";
    }
    NSString *desc = [(__bridge id)val description];
    if (desc.length > 160) desc = [[desc substringToIndex:160] stringByAppendingString:@"..."];
    return [desc stringByReplacingOccurrencesOfString:@"\n" withString:@" "];
}

static void dump_dir_entries(const char *path) {
    DIR *d = opendir(path);
    if (!d) {
        say("  ls %s: cannot open (%s)", path, strerror(errno));
        return;
    }
    struct dirent *de;
    int shown = 0;
    while ((de = readdir(d)) != NULL && shown < 25) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
        say("  entry: %s/%s", path, de->d_name);
        shown++;
    }
    if (shown == 0) say("  ls %s: (empty)", path);
    closedir(d);
}

static void dump_class_methods(const char *cls_name, int max_methods) {
    Class cls = objc_getClass(cls_name);
    if (!cls) {
        say("  class %s: NOT FOUND", cls_name);
        return;
    }
    unsigned int n = 0;
    Method *list = class_copyMethodList(cls, &n);
    say("  class %s: FOUND (%u instance methods)", cls_name, n);
    int limit = (int)n < max_methods ? (int)n : max_methods;
    for (int i = 0; i < limit; i++) {
        SEL sel = method_getName(list[i]);
        const char *types = method_getTypeEncoding(list[i]);
        say("    -[%s %s] (%s)", cls_name, sel_getName(sel), types ? types : "?");
    }
    if (list) free(list);
}

static int probe_http_url(const char *url_str, double timeout_s, char *extra_out, size_t extra_sz) {
    if (extra_out && extra_sz > 0) extra_out[0] = '\0';
    NSURL *url = [NSURL URLWithString:[NSString stringWithUTF8String:url_str]];
    if (!url) return -1;
    NSURLSessionConfiguration *cfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];
    cfg.timeoutIntervalForRequest = timeout_s;
    cfg.timeoutIntervalForResource = timeout_s;
    NSURLSession *sess = [NSURLSession sessionWithConfiguration:cfg];
    NSMutableURLRequest *req = [NSMutableURLRequest requestWithURL:url];
    req.HTTPMethod = @"GET";
    req.timeoutInterval = timeout_s;

    __block int status_code = 0;
    __block NSString *detail = @"";
    dispatch_semaphore_t sem = dispatch_semaphore_create(0);
    NSURLSessionDataTask *task = [sess dataTaskWithRequest:req completionHandler:^(NSData *data, NSURLResponse *resp, NSError *err) {
        if ([resp isKindOfClass:[NSHTTPURLResponse class]]) {
            NSHTTPURLResponse *hr = (NSHTTPURLResponse *)resp;
            status_code = (int)hr.statusCode;
            NSString *sf = hr.allHeaderFields[@"x-set-apple-store-front"] ?: hr.allHeaderFields[@"X-Set-Apple-Store-Front"];
            if (sf) {
                detail = [NSString stringWithFormat:@"len=%lu x-set-apple-store-front=%@", (unsigned long)data.length, sf];
            } else {
                detail = [NSString stringWithFormat:@"len=%lu", (unsigned long)data.length];
            }
        } else if (err) {
            status_code = -((int)err.code);
            detail = [NSString stringWithFormat:@"err=%@:%ld(%@)", err.domain, (long)err.code, err.localizedDescription];
        } else {
            status_code = -999;
            detail = @"no response";
        }
        dispatch_semaphore_signal(sem);
    }];
    [task resume];
    dispatch_time_t deadline = dispatch_time(DISPATCH_TIME_NOW, (int64_t)((timeout_s + 2.0) * NSEC_PER_SEC));
    if (dispatch_semaphore_wait(sem, deadline) != 0) {
        [task cancel];
        status_code = -1001;
        detail = @"semaphore-timeout";
    }
    [sess invalidateAndCancel];
    if (extra_out && extra_sz > 0) {
        snprintf(extra_out, extra_sz, "%s", detail.UTF8String);
    }
    return status_code;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        const char *outdir = (argc > 1 && argv[1][0] != '\0') ? argv[1] : "/tmp/probe";
        if (mkdir(outdir, 0755) != 0 && errno != EEXIST) {
            fprintf(stderr, "cannot create %s: %s\n", outdir, strerror(errno));
            return 1;
        }
        char report_path[512];
        snprintf(report_path, sizeof(report_path), "%s/report.txt", outdir);
        g_report = fopen(report_path, "w");

        say("=== APPSTORE_PROBE_BEGIN outdir=%s uid=%u euid=%u ===", outdir, (unsigned)getuid(), (unsigned)geteuid());

        /* ---------- L0 identity ---------- */
        sec("L0 identity");
        struct utsname uts;
        if (uname(&uts) == 0) {
            say("uname: %s %s %s %s %s", uts.sysname, uts.nodename, uts.release, uts.version, uts.machine);
        }
        say("os_version: %s", NSProcessInfo.processInfo.operatingSystemVersionString.UTF8String);

        io_service_t pe = IOServiceGetMatchingService(0, IOServiceMatching("IOPlatformExpertDevice"));
        if (pe) {
            const char *io_keys[] = {
                "IOPlatformSerialNumber", "IOPlatformUUID", "board-id", "model",
                "compatible", "serial-number", "MLB", "mlb-serial-number",
                "unique-chip-id", "ECID", "region-info"
            };
            for (size_t i = 0; i < sizeof(io_keys) / sizeof(io_keys[0]); i++) {
                CFStringRef k = CFStringCreateWithCString(NULL, io_keys[i], kCFStringEncodingUTF8);
                CFTypeRef v = IORegistryEntryCreateCFProperty(pe, k, kCFAllocatorDefault, 0);
                if (v) {
                    say("ioreg[%s]: %s", io_keys[i], cf_to_str(v).UTF8String);
                    CFRelease(v);
                }
                CFRelease(k);
            }
            IOObjectRelease(pe);
        } else {
            say("ioreg: IOPlatformExpertDevice NOT FOUND");
        }

        io_iterator_t eth_it = 0;
        if (IOServiceGetMatchingServices(0, IOServiceMatching("IOEthernetInterface"), &eth_it) == KERN_SUCCESS && eth_it) {
            io_object_t obj;
            int idx = 0;
            while ((obj = IOIteratorNext(eth_it)) != 0 && idx < 4) {
                CFTypeRef bsd = IORegistryEntryCreateCFProperty(obj, CFSTR("BSD Name"), kCFAllocatorDefault, 0);
                CFTypeRef mac = IORegistryEntryCreateCFProperty(obj, CFSTR("IOMACAddress"), kCFAllocatorDefault, 0);
                say("ioreg[eth%d]: bsd=%s IOMACAddress=%s", idx, cf_to_str(bsd).UTF8String, cf_to_str(mac).UTF8String);
                if (bsd) CFRelease(bsd);
                if (mac) CFRelease(mac);
                IOObjectRelease(obj);
                idx++;
            }
            IOObjectRelease(eth_it);
        }

        bool mg_disk = path_exists("/usr/lib/libMobileGestalt.dylib") || path_exists("/usr/lib/libmobilegestalt.dylib");
        void *mg_h = dlopen("/usr/lib/libMobileGestalt.dylib", RTLD_LAZY);
        bool mg_dsc = (mg_h != NULL);
        say("gestalt: disk=%s dsc_dlopen=%s", mg_disk ? "present" : "MISSING(in-DSC)", mg_dsc ? "OK" : "FAIL");
        NSString *mg_serial = @"(nil)";
        if (mg_h) {
            typedef CFTypeRef (*MGCopyAnswer_t)(CFStringRef);
            MGCopyAnswer_t fn = (MGCopyAnswer_t)dlsym(mg_h, "MGCopyAnswer");
            if (fn) {
                const char *mg_keys[] = {
                    "SerialNumber", "UniqueDeviceID", "ProductType", "HWModelStr",
                    "RegionInfo", "MLBSerialNumber", "UniqueChipID", "HasSEP",
                    "DeviceClass", "BuildVersion", "ProductVersion"
                };
                for (size_t i = 0; i < sizeof(mg_keys) / sizeof(mg_keys[0]); i++) {
                    CFStringRef k = CFStringCreateWithCString(NULL, mg_keys[i], kCFStringEncodingUTF8);
                    CFTypeRef ans = fn(k);
                    NSString *s = cf_to_str(ans);
                    say("MG[%s]: %s", mg_keys[i], s.UTF8String);
                    if (strcmp(mg_keys[i], "SerialNumber") == 0 && ans) mg_serial = s;
                    if (ans) CFRelease(ans);
                    CFRelease(k);
                }
            }
        }

        /* ---------- L1 activation ---------- */
        sec("L1 activation");
        bool mad_bin = path_exists("/usr/libexec/mobileactivationd");
        say("mobileactivationd: %s", mad_bin ? "present" : "MISSING");
        pid_t pids[8];
        int total_procs = 0;
        int mad_procs = find_procs_by_name("mobileactivatio", pids, 8, &total_procs);
        say("processes(mobileactivationd): %d (total_procs=%d, first_pid=%d)", mad_procs, total_procs, mad_procs > 0 ? (int)pids[0] : 0);
        say("mach(com.apple.mobileactivationd): %s", mach_service_reachable("com.apple.mobileactivationd") ? "reachable" : "UNREACHABLE");
        bool mad_dir = path_exists("/private/var/mobile/Library/mad");
        say("mad state dir: %s", mad_dir ? "present" : "MISSING");
        if (mad_dir) dump_dir_entries("/private/var/mobile/Library/mad");
        say("FairPlay dir (/private/var/mobile/Library/FairPlay): %s", path_exists("/private/var/mobile/Library/FairPlay") ? "present" : "MISSING");

        void *lma = dlopen("/usr/lib/libMobileActivation.dylib", RTLD_LAZY);
        void *maf = dlopen("/System/Library/PrivateFrameworks/MobileActivation.framework/MobileActivation", RTLD_LAZY);
        say("libMobileActivation.dylib dlopen=%s, MobileActivation.framework dlopen=%s", lma ? "OK" : "FAIL", maf ? "OK" : "FAIL");
        NSString *act_state_str = @"UNKNOWN";
        bool l1_activated = false;
        void *ma_sym_handle = lma ? lma : maf;
        if (ma_sym_handle) {
            typedef CFTypeRef (*MAEGetActivationStateWithError_t)(CFErrorRef *);
            typedef CFDictionaryRef (*MAECopyActivationRecordWithError_t)(CFErrorRef *);
            MAEGetActivationStateWithError_t get_state = (MAEGetActivationStateWithError_t)dlsym(ma_sym_handle, "MAEGetActivationStateWithError");
            MAECopyActivationRecordWithError_t copy_rec = (MAECopyActivationRecordWithError_t)dlsym(ma_sym_handle, "MAECopyActivationRecordWithError");
            say("MAE symbols: GetActivationState=%s CopyActivationRecord=%s", get_state ? "YES" : "NO", copy_rec ? "YES" : "NO");
            if (get_state) {
                CFErrorRef err = NULL;
                CFTypeRef st = get_state(&err);
                if (st) {
                    act_state_str = cf_to_str(st);
                    if ([act_state_str isEqualToString:@"Activated"] || [act_state_str isEqualToString:@"FactoryActivated"]) {
                        l1_activated = true;
                    }
                    say("MAEGetActivationStateWithError -> %s", act_state_str.UTF8String);
                    CFRelease(st);
                } else {
                    act_state_str = err ? [NSString stringWithFormat:@"ERR(%@)", cf_to_str(err)] : @"NULL";
                    say("MAEGetActivationStateWithError -> NULL err=%s", err ? cf_to_str(err).UTF8String : "(nil)");
                }
                if (err) CFRelease(err);
            }
            if (copy_rec) {
                CFErrorRef err = NULL;
                CFDictionaryRef rec = copy_rec(&err);
                if (rec) {
                    say("MAECopyActivationRecordWithError -> dict count=%ld keys=%s",
                        (long)CFDictionaryGetCount(rec), cf_to_str((__bridge CFTypeRef)[(__bridge NSDictionary *)rec allKeys]).UTF8String);
                    CFRelease(rec);
                } else {
                    say("MAECopyActivationRecordWithError -> NULL err=%s", err ? cf_to_str(err).UTF8String : "(nil)");
                }
                if (err) CFRelease(err);
            }
        }
        if (mad_procs <= 0) {
            mad_procs = find_procs_by_name("mobileactivatio", pids, 8, NULL);
            say("processes(mobileactivationd after MAE call): %d (first_pid=%d)", mad_procs, mad_procs > 0 ? (int)pids[0] : 0);
        }

        /* ---------- L2 anisette ---------- */
        sec("L2 anisette");
        const char *fws[] = { "AOSKit", "AuthKit", "AKAuthHandler", "AppleAccount" };
        bool aoskit_ok = false, authkit_ok = false;
        for (size_t i = 0; i < sizeof(fws) / sizeof(fws[0]); i++) {
            char fp[256], binp[256];
            snprintf(fp, sizeof(fp), "/System/Library/PrivateFrameworks/%s.framework", fws[i]);
            snprintf(binp, sizeof(binp), "/System/Library/PrivateFrameworks/%s.framework/%s", fws[i], fws[i]);
            bool ex = path_exists(fp);
            void *h = dlopen(binp, RTLD_LAZY);
            say("%s: dir=%s dlopen=%s", fws[i], ex ? fp : "MISSING", h ? "OK" : "FAIL");
            if (strcmp(fws[i], "AOSKit") == 0) aoskit_ok = ex;
            if (strcmp(fws[i], "AuthKit") == 0) authkit_ok = (ex || h != NULL);
        }
        say("mach(com.apple.ak.anisette.xpc): %s", mach_service_reachable("com.apple.ak.anisette.xpc") ? "reachable" : "UNREACHABLE");
        say("mach(com.apple.ak.auth.xpc): %s", mach_service_reachable("com.apple.ak.auth.xpc") ? "reachable" : "UNREACHABLE");
        say("mach(com.apple.apsd): %s", mach_service_reachable("com.apple.apsd") ? "reachable" : "UNREACHABLE");

        dump_class_methods("AKAnisetteProvisioningController", 40);
        dump_class_methods("AKAnisetteData", 30);

        __block bool anisette_fetch_ok = false;
        __block NSString *anisette_status = @"UNRUN";
        Class akCtrlCls = objc_getClass("AKAnisetteProvisioningController");
        if (akCtrlCls) {
            id ctrl = [[akCtrlCls alloc] init];
            SEL syncSel = NSSelectorFromString(@"anisetteDataWithError:");
            SEL asyncSel = NSSelectorFromString(@"anisetteDataWithCompletion:");
            if (ctrl && [ctrl respondsToSelector:syncSel]) {
                NSError *aerr = nil;
                id adata = ((id (*)(id, SEL, NSError **))objc_msgSend)(ctrl, syncSel, &aerr);
                if (adata) {
                    anisette_fetch_ok = true;
                    NSString *mid = [adata respondsToSelector:NSSelectorFromString(@"machineID")] ?
                        ((id (*)(id, SEL))objc_msgSend)(adata, NSSelectorFromString(@"machineID")) : @"?";
                    NSString *otp = [adata respondsToSelector:NSSelectorFromString(@"oneTimePassword")] ?
                        ((id (*)(id, SEL))objc_msgSend)(adata, NSSelectorFromString(@"oneTimePassword")) : @"?";
                    unsigned long long ri = [adata respondsToSelector:NSSelectorFromString(@"routingInfo")] ?
                        ((unsigned long long (*)(id, SEL))objc_msgSend)(adata, NSSelectorFromString(@"routingInfo")) : 0;
                    anisette_status = @"OK";
                    say("AKAnisette anisetteDataWithError: OK mid_len=%lu otp_len=%lu routingInfo=%llu",
                        (unsigned long)[mid length], (unsigned long)[otp length], ri);
                } else {
                    anisette_status = [NSString stringWithFormat:@"ERR(%@:%ld)", aerr.domain, (long)aerr.code];
                    say("AKAnisette anisetteDataWithError: NIL err=%s", aerr ? aerr.description.UTF8String : "(nil)");
                }
            } else if (ctrl && [ctrl respondsToSelector:asyncSel]) {
                dispatch_semaphore_t sem = dispatch_semaphore_create(0);
                void (^cb)(id, NSError *) = ^(id adata, NSError *aerr) {
                    if (adata) {
                        anisette_fetch_ok = true;
                        anisette_status = @"OK-async";
                        say("AKAnisette async: OK %s", [[adata description] UTF8String]);
                    } else {
                        anisette_status = [NSString stringWithFormat:@"ERR-async(%@:%ld)", aerr.domain, (long)aerr.code];
                        say("AKAnisette async: NIL err=%s", [[aerr description] UTF8String]);
                    }
                    dispatch_semaphore_signal(sem);
                };
                ((void (*)(id, SEL, id))objc_msgSend)(ctrl, asyncSel, cb);
                if (dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 10LL * NSEC_PER_SEC)) != 0) {
                    anisette_status = @"TIMEOUT-10s";
                    say("AKAnisette async: TIMEOUT 10s");
                }
            } else {
                anisette_status = @"NO-SELECTOR";
                say("AKAnisette: neither anisetteDataWithError: nor anisetteDataWithCompletion: present");
            }
        }

        int akd_procs = find_procs_by_name("akd", pids, 8, NULL);
        say("processes(akd): %d (first_pid=%d)", akd_procs, akd_procs > 0 ? (int)pids[0] : 0);

        say("signin account rows (/var/mobile/Library/Accounts/Accounts3.sqlite):");
        const char *acct_db = "/var/mobile/Library/Accounts/Accounts3.sqlite";
        if (path_exists(acct_db)) {
            void *sq = dlopen("/usr/lib/libsqlite3.dylib", RTLD_LAZY);
            if (sq) {
                typedef int (*open_v2_t)(const char *, sqlite3 **, int, const char *);
                typedef int (*prep_v2_t)(sqlite3 *, const char *, int, sqlite3_stmt **, const char **);
                typedef int (*step_t)(sqlite3_stmt *);
                typedef const unsigned char *(*col_txt_t)(sqlite3_stmt *, int);
                typedef int (*fin_t)(sqlite3_stmt *);
                typedef int (*close_t)(sqlite3 *);
                open_v2_t s_open = (open_v2_t)dlsym(sq, "sqlite3_open_v2");
                prep_v2_t s_prep = (prep_v2_t)dlsym(sq, "sqlite3_prepare_v2");
                step_t s_step = (step_t)dlsym(sq, "sqlite3_step");
                col_txt_t s_txt = (col_txt_t)dlsym(sq, "sqlite3_column_text");
                fin_t s_fin = (fin_t)dlsym(sq, "sqlite3_finalize");
                close_t s_close = (close_t)dlsym(sq, "sqlite3_close");
                sqlite3 *db = NULL;
                if (s_open && s_open(acct_db, &db, SQLITE_OPEN_READONLY, NULL) == SQLITE_OK && db) {
                    sqlite3_stmt *st = NULL;
                    const char *sql = "SELECT a.Z_PK, COALESCE(a.ZUSERNAME,'(null)'), COALESCE(t.ZIDENTIFIER, CAST(a.ZACCOUNTTYPE AS TEXT)), COALESCE(a.ZIDENTIFIER,'') FROM ZACCOUNT a LEFT JOIN ZACCOUNTTYPE t ON a.ZACCOUNTTYPE = t.Z_PK LIMIT 20;";
                    if (s_prep(db, sql, -1, &st, NULL) == SQLITE_OK && st) {
                        int rows = 0;
                        while (s_step(st) == SQLITE_ROW) {
                            const char *pk = (const char *)s_txt(st, 0);
                            const char *u = (const char *)s_txt(st, 1);
                            const char *ty = (const char *)s_txt(st, 2);
                            const char *aid = (const char *)s_txt(st, 3);
                            say("  acct[%s]: user=%s type=%s id=%s", pk ? pk : "?", u ? u : "", ty ? ty : "", aid ? aid : "");
                            rows++;
                        }
                        if (rows == 0) say("  (0 rows in ZACCOUNT)");
                        s_fin(st);
                    } else {
                        say("  sqlite3_prepare_v2 failed");
                    }
                    s_close(db);
                } else {
                    say("  sqlite3_open_v2 failed on %s", acct_db);
                }
            }
        } else {
            say("  Accounts3.sqlite MISSING");
        }

        /* ---------- L3 store ---------- */
        sec("L3 store");
        const char *l3_libexec[] = { "itunesstored", "storeaccountd", "appstored", "appstored_amfi" };
        bool libexec_itunes = false;
        for (size_t i = 0; i < sizeof(l3_libexec) / sizeof(l3_libexec[0]); i++) {
            char p[128];
            snprintf(p, sizeof(p), "/usr/libexec/%s", l3_libexec[i]);
            bool ex = path_exists(p);
            say("%s (/usr/libexec): %s", l3_libexec[i], ex ? p : "MISSING");
            if (i == 0) libexec_itunes = ex;
        }
        const char *l3_ios16[] = {
            "/System/Library/PrivateFrameworks/iTunesStore.framework/Support/itunesstored",
            "/System/Library/PrivateFrameworks/AppStoreDaemon.framework/Support/appstored",
            "/System/Library/PrivateFrameworks/AppleMediaServices.framework/amsaccountsd",
            "/System/Library/Frameworks/StoreKit.framework/Support/storekitd",
            "/System/Library/PrivateFrameworks/Pallas.framework"
        };
        bool ios16_itunes = path_exists(l3_ios16[0]);
        bool ios16_appstored = path_exists(l3_ios16[1]);
        for (size_t i = 0; i < sizeof(l3_ios16) / sizeof(l3_ios16[0]); i++) {
            say("ios16_path: %s -> %s", l3_ios16[i], path_exists(l3_ios16[i]) ? "PRESENT" : "MISSING");
        }
        const char *l3_procs[] = { "itunesstored", "appstored", "amsaccountsd", "storekitd", "AppStore" };
        for (size_t i = 0; i < sizeof(l3_procs) / sizeof(l3_procs[0]); i++) {
            int n = find_procs_by_name(l3_procs[i], pids, 8, NULL);
            say("proc(%s): count=%d first_pid=%d", l3_procs[i], n, n > 0 ? (int)pids[0] : 0);
        }

        NSString *sf_val = @"(nil)";
        NSArray *domains = @[ @"com.apple.AppStore", @"com.apple.itunesstored" ];
        for (NSString *dom in domains) {
            NSDictionary *dict = [[NSUserDefaults standardUserDefaults] persistentDomainForName:dom];
            say("defaults[%s]: keys=%lu", dom.UTF8String, (unsigned long)dict.count);
            if ([dom isEqualToString:@"com.apple.itunesstored"] && dict[@"StoreFront"]) {
                sf_val = [dict[@"StoreFront"] description];
            }
            int kshown = 0;
            for (NSString *k in [[dict allKeys] sortedArrayUsingSelector:@selector(compare:)]) {
                if (kshown++ >= 12) break;
                NSString *v = [[dict[k] description] stringByReplacingOccurrencesOfString:@"\n" withString:@" "];
                if (v.length > 100) v = [[v substringToIndex:100] stringByAppendingString:@"..."];
                say("  %s.%s = %s", dom.UTF8String, k.UTF8String, v.UTF8String);
            }
        }
        say("itunesstored.StoreFront: %s", sf_val.UTF8String);

        say("endpoints:");
        const char *urls[] = {
            "https://gsa.apple.com/grandslam/GsService2",
            "https://buy.itunes.apple.com/WebObjects/MZFinance.woa/wa/authenticate",
            "https://iosapps.itunes.apple.com/",
            "https://apps.apple.com/",
            "https://bag.itunes.apple.com/bag.xml"
        };
        int ep_codes[5] = {0};
        for (size_t i = 0; i < 5; i++) {
            char extra[256];
            ep_codes[i] = probe_http_url(urls[i], 8.0, extra, sizeof(extra));
            say("  %d  %s  (%s)", ep_codes[i], urls[i], extra);
        }
        {
            char extra[256];
            int lan_rc = probe_http_url("http://192.168.5.5:6969/", 3.0, extra, sizeof(extra));
            say("  %d  http://192.168.5.5:6969/  [host-anisette-lan-check] (%s)", lan_rc, extra);
        }

        /* ---------- L4 fairplay ---------- */
        sec("L4 fairplay");
        const char *l4_bins[] = {
            "/usr/libexec/fairplayd",
            "/usr/libexec/fairplayd_ios",
            "/usr/libexec/fairplay",
            "/usr/sbin/fairplayd.H2",
            "/usr/libexec/installd"
        };
        bool libexec_fp = path_exists(l4_bins[0]);
        bool sbin_fp_h2 = path_exists(l4_bins[3]);
        for (size_t i = 0; i < sizeof(l4_bins) / sizeof(l4_bins[0]); i++) {
            say("bin(%s): %s", l4_bins[i], path_exists(l4_bins[i]) ? "PRESENT" : "MISSING");
        }
        say("fpsd state dir (/private/var/db/fpsd): %s", path_exists("/private/var/db/fpsd") ? "present" : "absent (expected on iOS)");
        say("adi state (/private/var/db/adi): %s", path_exists("/private/var/db/adi") ? "present" : "absent");
        int fp_procs = find_procs_by_name("fairplayd.H2", pids, 8, NULL);
        int inst_procs = find_procs_by_name("installd", pids, 8, NULL);
        say("proc(fairplayd.H2): count=%d, proc(installd): count=%d", fp_procs, inst_procs);
        say("mach(com.apple.fairplayd): %s, mach(com.apple.mobile.installd): %s",
            mach_service_reachable("com.apple.fairplayd") ? "reachable" : "UNREACHABLE",
            mach_service_reachable("com.apple.mobile.installd") ? "reachable" : "UNREACHABLE");
        io_service_t fp_drv1 = IOServiceGetMatchingService(0, IOServiceMatching("com_apple_driver_FairPlayIOKitUserClient"));
        io_service_t fp_drv2 = IOServiceGetMatchingService(0, IOServiceMatching("AppleFairplayTextCrypter"));
        bool has_fp_iokit = (fp_drv1 != 0 || fp_drv2 != 0);
        say("iokit(FairPlayIOKitUserClient/AppleFairplayTextCrypter): %s", has_fp_iokit ? "PRESENT" : "ABSENT");
        if (fp_drv1) IOObjectRelease(fp_drv1);
        if (fp_drv2) IOObjectRelease(fp_drv2);

        /* ---------- summary ---------- */
        sec("summary");
        say("  [appstore_probe.sh strict disk checks]");
        say("  L0_identity: %s", mg_disk ? "OK" : "GAP");
        say("  L1_activation: %s", mad_bin ? "OK" : "GAP");
        say("  L2_anisette: %s", aoskit_ok ? "OK" : "GAP");
        say("  L3_store: %s", libexec_itunes ? "OK" : "GAP");
        say("  L4_fairplay: %s", libexec_fp ? "OK" : "GAP");

        say("  [iOS 16.5 runtime effective checks]");
        say("  L0_identity_runtime: %s (dsc_mg=%s serial=%s)", (mg_dsc && ![mg_serial isEqualToString:@"(nil)"]) ? "OK" : "GAP", mg_dsc ? "OK" : "FAIL", mg_serial.UTF8String);
        say("  L1_activation_runtime: %s (bin=%d procs=%d state=%s)", l1_activated ? "OK" : "GAP", mad_bin ? 1 : 0, mad_procs, act_state_str.UTF8String);
        say("  L2_anisette_runtime: %s (AuthKit=%d akd=%d fetch=%s)", anisette_fetch_ok ? "OK" : "GAP", authkit_ok ? 1 : 0, akd_procs, anisette_status.UTF8String);
        say("  L3_store_runtime: %s (ios16_itunes=%d appstored=%d storefront=%s gsa=%d buy=%d bag=%d)",
            (ios16_itunes && ios16_appstored && ![sf_val isEqualToString:@"(nil)"] && ep_codes[0] > 0) ? "OK" : "GAP",
            ios16_itunes ? 1 : 0, ios16_appstored ? 1 : 0, sf_val.UTF8String, ep_codes[0], ep_codes[1], ep_codes[4]);
        say("  L4_fairplay_runtime: %s (sbin_fp_h2=%d procs=%d iokit=%d)",
            (sbin_fp_h2 && fp_procs > 0 && has_fp_iokit) ? "OK" : "GAP",
            sbin_fp_h2 ? 1 : 0, fp_procs, has_fp_iokit ? 1 : 0);

        say("");
        say("report: %s", report_path);
        say("=== APPSTORE_PROBE_END ===");

        if (g_report) fclose(g_report);
        return 0;
    }
}

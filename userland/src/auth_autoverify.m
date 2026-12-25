/*
 * auth_autoverify.m: Unattended on-device iOS 16.5 end-to-end Apple ID (App Store + iCloud)
 * verification harness for Xiaomi 13 (fuxi).
 *
 * Security & authenticity invariants:
 * 1. Runs as uid=501 (mobile) with HOME=/var/mobile so ACAccountStore, Keychain, akd, accountsd
 *    match real Preferences/AppStore runtime context.
 * 2. Preloads system auth frameworks (Accounts, AuthKit, AppleMediaServices, AppleAccount,
 *    StoreServices, SpringBoardServices) BEFORE dlopen("/redwood/m", RTLD_NOW) so compat hooks
 *    attach synchronously with zero dyld race.
 * 3. Fetches one-shot test credentials over LAN from host auth_harness_server.py encrypted with
 *    Encrypt-then-MAC (HMAC-SHA256 CTR + HMAC-SHA256 tag) derived from the shared 256-bit
 *    HARNESS_TOKEN. Zero credentials stored in image, filesystem, plist, or logs.
 * 4. Scrubs --token from argv immediately and zeroizes all C buffers/keys with memset_s; keeps
 *    Step 1 credential construction inside an isolated @autoreleasepool.
 * 5. Captures Pre-snapshot vs Post-snapshot across ACAccountStore, SSAccountStore,
 *    Accounts3.sqlite (read-only), and Keychain item counts (no kSecReturnData) to prevent false
 *    positives from persisted /var state.
 * 6. Executes genuine Apple AuthKit -> AMSAuthenticateTask -> AASignInFlowController calls
 *    against live Apple servers with strict per-step timeouts (total budget <= 120s), zero
 *    retries on 2FA/lockout/errors, and foreground smoke verification of Preferences & AppStore.
 */
#define __STDC_WANT_LIB_EXT1__ 1
#import <Foundation/Foundation.h>
#import <CoreFoundation/CoreFoundation.h>
#import <Security/Security.h>
#import <CommonCrypto/CommonHMAC.h>
#import <objc/runtime.h>
#import <objc/message.h>
#include <arpa/inet.h>
#include <ctype.h>
#include <dlfcn.h>
#include <mach-o/fat.h>
#include <mach-o/loader.h>
#include <errno.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <netinet/in.h>
#include <notify.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

extern mach_port_t bootstrap_port;
extern kern_return_t bootstrap_look_up(mach_port_t bootstrap, const char *name, mach_port_t *service);

typedef struct sqlite3 sqlite3;
typedef struct sqlite3_stmt sqlite3_stmt;
#define SQLITE_OK 0
#define SQLITE_ROW 100
#define SQLITE_OPEN_READONLY 0x00000001

#define AUTH_UDP_HOST "192.168.5.5"
#define AUTH_UDP_PORT 8100

static int g_udp_fd = -1;
static struct sockaddr_in g_udp_addr;
static double g_start_mono = 0.0;

static double mono_sec(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static double elapsed_sec(void) {
    return mono_sec() - g_start_mono;
}

static void init_udp_sink(void) {
    g_udp_fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (g_udp_fd >= 0) {
        memset(&g_udp_addr, 0, sizeof(g_udp_addr));
        g_udp_addr.sin_family = AF_INET;
        g_udp_addr.sin_port = htons(AUTH_UDP_PORT);
        inet_pton(AF_INET, AUTH_UDP_HOST, &g_udp_addr.sin_addr);
    }
}

static void say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void say(const char *fmt, ...) {
    char buf[1536];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    printf("[auth-autoverify] %s\n", buf);
    fflush(stdout);
    if (g_udp_fd >= 0) {
        char pkt[1600];
        int n = snprintf(pkt, sizeof(pkt), "[%d:auth_autoverify] hakios: autoverify: %s\n", (int)getpid(), buf);
        if (n > 0) {
            size_t len = (size_t)n < sizeof(pkt) ? (size_t)n : sizeof(pkt) - 1;
            (void)sendto(g_udp_fd, pkt, len, MSG_DONTWAIT, (struct sockaddr *)&g_udp_addr, sizeof(g_udp_addr));
        }
    }
}

static void secure_zero(void *ptr, size_t len) {
    if (!ptr || len == 0) return;
    (void)memset_s(ptr, (rsize_t)len, 0, (rsize_t)len);
}

static bool ct_equal(const uint8_t *a, const uint8_t *b, size_t n) {
    uint8_t diff = 0;
    for (size_t i = 0; i < n; i++) {
        diff |= (uint8_t)(a[i] ^ b[i]);
    }
    return diff == 0;
}

static int hex_nibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool hex_decode(const char *hex, uint8_t *out, size_t out_len) {
    if (!hex || strlen(hex) != out_len * 2) return false;
    for (size_t i = 0; i < out_len; i++) {
        int hi = hex_nibble(hex[i * 2]);
        int lo = hex_nibble(hex[i * 2 + 1]);
        if (hi < 0 || lo < 0) return false;
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    return true;
}

static NSString *mask_email(NSString *email) {
    if (![email isKindOfClass:[NSString class]] || email.length == 0) return @"(empty)";
    NSRange at = [email rangeOfString:@"@"];
    if (at.location == NSNotFound || at.location == 0) {
        return [NSString stringWithFormat:@"%@***(len=%lu)",
                [email substringToIndex:1], (unsigned long)email.length];
    }
    NSString *local = [email substringToIndex:at.location];
    NSString *dom = [email substringFromIndex:at.location + 1];
    NSString *lp = [local substringToIndex:1];
    NSString *dp = dom.length > 0 ? [dom substringToIndex:1] : @"*";
    NSRange dot = [dom rangeOfString:@"." options:NSBackwardsSearch];
    NSString *tld = (dot.location != NSNotFound) ? [dom substringFromIndex:dot.location] : @"";
    return [NSString stringWithFormat:@"%@***@%@***%@", lp, dp, tld];
}

static NSString *mask_id(id val) {
    if (!val) return @"(nil)";
    NSString *s = [val isKindOfClass:[NSString class]] ? (NSString *)val : [val description];
    if (s.length == 0) return @"(empty)";
    if (s.length <= 4) return [NSString stringWithFormat:@"***(len=%lu)", (unsigned long)s.length];
    return [NSString stringWithFormat:@"%@***%@(len=%lu)",
            [s substringToIndex:2],
            [s substringFromIndex:s.length - 2],
            (unsigned long)s.length];
}

/* Mutex-protected async completion box: safe under ARM64 weak memory ordering and
 * ignores late callbacks after timeout so ARC objects are never concurrently mutated. */
@interface HKAsyncResultBox : NSObject {
    NSLock *_lock;
    BOOL _done;
    BOOL _cancelled;
    BOOL _boolResult;
    id _objectResult;
    NSError *_errorResult;
}
- (void)finishWithObject:(id)obj error:(NSError *)err;
- (void)finishWithBool:(BOOL)ok error:(NSError *)err;
- (BOOL)waitWithRunLoopSeconds:(double)timeoutSec;
- (id)objectResult;
- (BOOL)boolResult;
- (NSError *)errorResult;
@end

@implementation HKAsyncResultBox
- (instancetype)init {
    self = [super init];
    if (self) _lock = [[NSLock alloc] init];
    return self;
}
- (void)finishWithObject:(id)obj error:(NSError *)err {
    [_lock lock];
    if (!_cancelled && !_done) {
        _objectResult = [obj isKindOfClass:[NSDictionary class]] ? [obj copy] : obj;
        _errorResult = err;
        _done = YES;
    }
    [_lock unlock];
}
- (void)finishWithBool:(BOOL)ok error:(NSError *)err {
    [_lock lock];
    if (!_cancelled && !_done) {
        _boolResult = ok;
        _errorResult = err;
        _done = YES;
    }
    [_lock unlock];
}
- (BOOL)waitWithRunLoopSeconds:(double)timeoutSec {
    double deadline = mono_sec() + timeoutSec;
    for (;;) {
        [_lock lock];
        BOOL finished = _done;
        if (!finished && mono_sec() >= deadline) {
            _cancelled = YES;
            [_lock unlock];
            return NO;
        }
        [_lock unlock];
        if (finished) return YES;
        @autoreleasepool {
            [[NSRunLoop currentRunLoop] runMode:NSDefaultRunLoopMode
                                     beforeDate:[NSDate dateWithTimeIntervalSinceNow:0.05]];
        }
    }
}
- (id)objectResult {
    [_lock lock];
    id r = _objectResult;
    [_lock unlock];
    return r;
}
- (BOOL)boolResult {
    [_lock lock];
    BOOL b = _boolResult;
    [_lock unlock];
    return b;
}
- (NSError *)errorResult {
    [_lock lock];
    NSError *e = _errorResult;
    [_lock unlock];
    return e;
}
@end

static NSString *resolve_nsstring_sym(void *handle, const char *symName, NSString *fallback) {
    if (handle && symName) {
        void *p = dlsym(handle, symName);
        if (p) {
            NSString *val = *(__unsafe_unretained NSString * const *)p;
            if ([val isKindOfClass:[NSString class]] && val.length > 0) {
                return val;
            }
        }
    }
    return fallback;
}

static bool read_token_file(const char *path, char *outBuf, size_t outSz) {
    if (!path || !path[0] || !outBuf || outSz < 65) return false;
    FILE *f = fopen(path, "r");
    if (!f) return false;
    char raw[128] = {0};
    size_t nr = fread(raw, 1, sizeof(raw) - 1, f);
    fclose(f);
    size_t len = 0;
    for (size_t i = 0; i < nr && len < outSz - 1; i++) {
        char c = raw[i];
        if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F')) {
            outBuf[len++] = c;
        }
    }
    outBuf[len] = '\0';
    secure_zero(raw, sizeof(raw));
    return len == 64;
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

static pid_t find_pid_by_comm(const char *target) {
    int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_ALL, 0 };
    size_t size = 0;
    if (sysctl(mib, 4, NULL, &size, NULL, 0) != 0 || size == 0) return -1;
    struct kinfo_proc *list = (struct kinfo_proc *)calloc(1, size + 4096);
    if (!list) return -1;
    size += 4096;
    if (sysctl(mib, 4, list, &size, NULL, 0) != 0) {
        free(list);
        return -1;
    }
    int count = (int)(size / sizeof(struct kinfo_proc));
    pid_t found = -1;
    for (int i = 0; i < count; i++) {
        if (strncmp(list[i].kp_proc.p_comm, target, 15) == 0 && list[i].kp_proc.p_pid > 0) {
            found = list[i].kp_proc.p_pid;
            break;
        }
    }
    free(list);
    return found;
}

static int http_req(const char *method, NSString *urlStr, NSString *contentType,
                    NSDictionary<NSString *, NSString *> *headers, NSData *body,
                    double timeoutSec, NSData **respOut) {
    NSURL *url = [NSURL URLWithString:urlStr];
    if (!url) return -1;
    NSURLSessionConfiguration *cfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];
    cfg.timeoutIntervalForRequest = timeoutSec;
    cfg.timeoutIntervalForResource = timeoutSec;
    cfg.requestCachePolicy = NSURLRequestReloadIgnoringLocalCacheData;
    cfg.URLCache = nil;
    cfg.HTTPCookieStorage = nil;
    NSURLSession *sess = [NSURLSession sessionWithConfiguration:cfg];
    NSMutableURLRequest *req = [NSMutableURLRequest requestWithURL:url];
    req.HTTPMethod = [NSString stringWithUTF8String:method];
    if (body) req.HTTPBody = body;
    if (contentType) [req setValue:contentType forHTTPHeaderField:@"Content-Type"];
    for (NSString *k in headers) {
        [req setValue:headers[k] forHTTPHeaderField:k];
    }
    __block int code = 0;
    __block NSData *outData = nil;
    dispatch_semaphore_t sem = dispatch_semaphore_create(0);
    NSURLSessionDataTask *task = [sess dataTaskWithRequest:req completionHandler:^(NSData *data, NSURLResponse *resp, NSError *err) {
        if ([resp isKindOfClass:[NSHTTPURLResponse class]]) {
            code = (int)((NSHTTPURLResponse *)resp).statusCode;
            outData = data;
        } else if (err) {
            code = -((int)err.code);
        } else {
            code = -999;
        }
        dispatch_semaphore_signal(sem);
    }];
    [task resume];
    if (dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, (int64_t)((timeoutSec + 2.0) * NSEC_PER_SEC))) != 0) {
        [task cancel];
        code = -1001;
    }
    [sess invalidateAndCancel];
    if (respOut) *respOut = outData;
    return code;
}

static bool decrypt_claim_envelope(const uint8_t masterKey[32], NSDictionary *env,
                                   uint8_t **plainOut, size_t *plainLenOut) {
    if (![env isKindOfClass:[NSDictionary class]]) return false;
    if ([env[@"v"] intValue] != 1) return false;
    NSString *nonceHex = env[@"nonce"];
    NSString *ctB64 = env[@"ct"];
    NSString *tagHex = env[@"tag"];
    if (![nonceHex isKindOfClass:[NSString class]] ||
        ![ctB64 isKindOfClass:[NSString class]] ||
        ![tagHex isKindOfClass:[NSString class]]) {
        return false;
    }
    uint8_t nonce[16];
    uint8_t expectedTag[32];
    if (!hex_decode(nonceHex.UTF8String, nonce, sizeof(nonce)) ||
        !hex_decode(tagHex.UTF8String, expectedTag, sizeof(expectedTag))) {
        return false;
    }
    NSData *ctData = [[NSData alloc] initWithBase64EncodedString:ctB64 options:0];
    if (!ctData || ctData.length == 0 || ctData.length > 32768) return false;

    uint8_t kEnc[32], kMac[32];
    const char *encCtx = "hakios-harness-enc-v1";
    const char *macCtx = "hakios-harness-mac-v1";
    CCHmac(kCCHmacAlgSHA256, masterKey, 32, encCtx, strlen(encCtx), kEnc);
    CCHmac(kCCHmacAlgSHA256, masterKey, 32, macCtx, strlen(macCtx), kMac);

    /* Encrypt-then-MAC verification before decrypting */
    CCHmacContext hctx;
    uint8_t calcTag[32];
    const char *claimCtx = "hakios-claim-v1";
    CCHmacInit(&hctx, kCCHmacAlgSHA256, kMac, sizeof(kMac));
    CCHmacUpdate(&hctx, claimCtx, strlen(claimCtx));
    CCHmacUpdate(&hctx, nonce, sizeof(nonce));
    CCHmacUpdate(&hctx, ctData.bytes, ctData.length);
    CCHmacFinal(&hctx, calcTag);

    bool macOk = ct_equal(calcTag, expectedTag, sizeof(calcTag));
    secure_zero(kMac, sizeof(kMac));
    secure_zero(calcTag, sizeof(calcTag));
    secure_zero(expectedTag, sizeof(expectedTag));
    if (!macOk) {
        secure_zero(kEnc, sizeof(kEnc));
        secure_zero(nonce, sizeof(nonce));
        return false;
    }

    size_t n = ctData.length;
    uint8_t *pt = (uint8_t *)calloc(1, n + 1);
    if (!pt) {
        secure_zero(kEnc, sizeof(kEnc));
        secure_zero(nonce, sizeof(nonce));
        return false;
    }
    const uint8_t *ct = (const uint8_t *)ctData.bytes;
    uint8_t ctrInput[20];
    memcpy(ctrInput, nonce, 16);
    uint8_t block[32];
    size_t off = 0;
    uint32_t ctr = 0;
    while (off < n) {
        ctrInput[16] = (uint8_t)((ctr >> 24) & 0xff);
        ctrInput[17] = (uint8_t)((ctr >> 16) & 0xff);
        ctrInput[18] = (uint8_t)((ctr >> 8) & 0xff);
        ctrInput[19] = (uint8_t)(ctr & 0xff);
        CCHmac(kCCHmacAlgSHA256, kEnc, sizeof(kEnc), ctrInput, sizeof(ctrInput), block);
        size_t take = (n - off) < sizeof(block) ? (n - off) : sizeof(block);
        for (size_t i = 0; i < take; i++) {
            pt[off + i] = (uint8_t)(ct[off + i] ^ block[i]);
        }
        off += take;
        ctr++;
    }
    pt[n] = '\0';
    secure_zero(block, sizeof(block));
    secure_zero(ctrInput, sizeof(ctrInput));
    secure_zero(kEnc, sizeof(kEnc));
    secure_zero(nonce, sizeof(nonce));
    *plainOut = pt;
    *plainLenOut = n;
    return true;
}

static NSArray *snapshot_sqlite_accounts(void) {
    NSMutableArray *rows = [NSMutableArray array];
    const char *dbPath = "/var/mobile/Library/Accounts/Accounts3.sqlite";
    void *sq = dlopen("/usr/lib/libsqlite3.dylib", RTLD_LAZY);
    if (!sq) return rows;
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
    if (!s_open || !s_prep || !s_step || !s_txt || !s_fin || !s_close) return rows;

    sqlite3 *db = NULL;
    if (s_open(dbPath, &db, SQLITE_OPEN_READONLY, NULL) == SQLITE_OK && db) {
        sqlite3_stmt *st = NULL;
        const char *sql =
            "SELECT a.Z_PK, COALESCE(a.ZUSERNAME,''), COALESCE(t.ZIDENTIFIER, CAST(a.ZACCOUNTTYPE AS TEXT)), "
            "COALESCE(a.ZIDENTIFIER,''), COALESCE(a.ZACTIVE,0) "
            "FROM ZACCOUNT a LEFT JOIN ZACCOUNTTYPE t ON a.ZACCOUNTTYPE = t.Z_PK ORDER BY a.Z_PK LIMIT 32;";
        if (s_prep(db, sql, -1, &st, NULL) == SQLITE_OK && st) {
            while (s_step(st) == SQLITE_ROW) {
                const char *pk = (const char *)s_txt(st, 0);
                const char *u = (const char *)s_txt(st, 1);
                const char *ty = (const char *)s_txt(st, 2);
                const char *aid = (const char *)s_txt(st, 3);
                const char *act = (const char *)s_txt(st, 4);
                NSString *us = u ? [NSString stringWithUTF8String:u] : @"";
                NSString *maskedU = ([us isEqualToString:@"local"] || us.length == 0) ? us : mask_email(us);
                [rows addObject:@{
                    @"pk": pk ? [NSString stringWithUTF8String:pk] : @"",
                    @"user_masked": maskedU,
                    @"type": ty ? [NSString stringWithUTF8String:ty] : @"",
                    @"identifier": aid ? mask_id([NSString stringWithUTF8String:aid]) : @"",
                    @"active": @(act ? atoi(act) : 0),
                }];
            }
            s_fin(st);
        }
        s_close(db);
    }
    return rows;
}

static NSDictionary *snapshot_keychain_counts(void) {
    /* Metadata count ONLY — never request kSecReturnData! */
    NSMutableDictionary *res = [NSMutableDictionary dictionary];
    NSDictionary *classes = @{
        @"generic_item_count": (__bridge id)kSecClassGenericPassword,
        @"internet_item_count": (__bridge id)kSecClassInternetPassword,
    };
    for (NSString *label in classes) {
        NSDictionary *q = @{
            (__bridge id)kSecClass: classes[label],
            (__bridge id)kSecMatchLimit: (__bridge id)kSecMatchLimitAll,
            (__bridge id)kSecReturnAttributes: @YES,
        };
        CFTypeRef out = NULL;
        OSStatus st = SecItemCopyMatching((__bridge CFDictionaryRef)q, &out);
        NSInteger cnt = 0;
        if (st == errSecSuccess && out) {
            if (CFGetTypeID(out) == CFArrayGetTypeID()) {
                cnt = (NSInteger)CFArrayGetCount((CFArrayRef)out);
            } else {
                cnt = 1;
            }
            CFRelease(out);
        }
        res[label] = @{ @"status": @((int)st), @"count": @(cnt) };
    }
    return res;
}

static NSDictionary *describe_acaccount(id acct) {
    if (!acct) return @{};
    NSString *u = [acct respondsToSelector:sel_registerName("username")] ?
        ((id (*)(id, SEL))objc_msgSend)(acct, sel_registerName("username")) : nil;
    NSString *ident = [acct respondsToSelector:sel_registerName("identifier")] ?
        ((id (*)(id, SEL))objc_msgSend)(acct, sel_registerName("identifier")) : nil;
    id atype = [acct respondsToSelector:sel_registerName("accountType")] ?
        ((id (*)(id, SEL))objc_msgSend)(acct, sel_registerName("accountType")) : nil;
    NSString *tid = (atype && [atype respondsToSelector:sel_registerName("identifier")]) ?
        ((id (*)(id, SEL))objc_msgSend)(atype, sel_registerName("identifier")) : @"(nil)";
    BOOL active = [acct respondsToSelector:sel_registerName("isActive")] ?
        ((BOOL (*)(id, SEL))objc_msgSend)(acct, sel_registerName("isActive")) : NO;
    id dsid = nil;
    if ([acct respondsToSelector:sel_registerName("ams_DSID")]) {
        dsid = ((id (*)(id, SEL))objc_msgSend)(acct, sel_registerName("ams_DSID"));
    }
    if (!dsid && [acct respondsToSelector:sel_registerName("aa_personID")]) {
        dsid = ((id (*)(id, SEL))objc_msgSend)(acct, sel_registerName("aa_personID"));
    }
    id altdsid = nil;
    if ([acct respondsToSelector:sel_registerName("ams_altDSID")]) {
        altdsid = ((id (*)(id, SEL))objc_msgSend)(acct, sel_registerName("ams_altDSID"));
    }
    if (!altdsid && [acct respondsToSelector:sel_registerName("aa_altDSID")]) {
        altdsid = ((id (*)(id, SEL))objc_msgSend)(acct, sel_registerName("aa_altDSID"));
    }
    NSString *sf = [acct respondsToSelector:sel_registerName("ams_storefront")] ?
        ((id (*)(id, SEL))objc_msgSend)(acct, sel_registerName("ams_storefront")) : nil;
    NSUInteger enabledDcCount = 0;
    NSArray *enabledDcSample = @[];
    if ([acct respondsToSelector:sel_registerName("enabledDataclasses")]) {
        id dc = ((id (*)(id, SEL))objc_msgSend)(acct, sel_registerName("enabledDataclasses"));
        if ([dc isKindOfClass:[NSSet class]]) {
            NSSet *set = (NSSet *)dc;
            enabledDcCount = set.count;
            NSArray *sorted = [[set allObjects] sortedArrayUsingSelector:@selector(compare:)];
            enabledDcSample = sorted.count > 10 ? [sorted subarrayWithRange:NSMakeRange(0, 10)] : sorted;
        }
    }
    return @{
        @"type": tid ?: @"(nil)",
        @"user_masked": ([u isEqualToString:@"local"] ? @"local" : mask_email(u)),
        @"identifier": mask_id(ident),
        @"active": @(active),
        @"dsid_present": @(dsid != nil && [[dsid description] length] > 0),
        @"dsid_masked": mask_id(dsid),
        @"altdsid_present": @(altdsid != nil && [[altdsid description] length] > 0),
        @"storefront": sf ?: @"",
        @"enabled_dataclasses_count": @(enabledDcCount),
        @"enabled_dataclasses_sample": enabledDcSample,
    };
}

static NSDictionary *capture_state_snapshot(const char *tag) {
    NSMutableDictionary *snap = [NSMutableDictionary dictionary];
    snap[@"tag"] = [NSString stringWithUTF8String:tag];
    snap[@"elapsed_sec"] = @(elapsed_sec());

    /* 1. Fresh ACAccountStore query */
    Class storeCls = objc_getClass("ACAccountStore");
    id store = storeCls ? [[storeCls alloc] init] : nil;
    if (store) {
        if ([store respondsToSelector:sel_registerName("ams_activeiTunesAccount")]) {
            id itActive = ((id (*)(id, SEL))objc_msgSend)(store, sel_registerName("ams_activeiTunesAccount"));
            snap[@"ams_active_itunes_present"] = @(itActive != nil);
            if (itActive) snap[@"ams_active_itunes"] = describe_acaccount(itActive);
        }
        if ([store respondsToSelector:sel_registerName("ams_iTunesAccounts")]) {
            NSArray *arr = ((id (*)(id, SEL))objc_msgSend)(store, sel_registerName("ams_iTunesAccounts"));
            NSMutableArray *list = [NSMutableArray array];
            for (id a in arr) [list addObject:describe_acaccount(a)];
            snap[@"ams_itunes_accounts"] = list;
        }
        if ([store respondsToSelector:sel_registerName("aa_primaryAppleAccount")]) {
            id aaPrimary = ((id (*)(id, SEL))objc_msgSend)(store, sel_registerName("aa_primaryAppleAccount"));
            snap[@"aa_primary_apple_present"] = @(aaPrimary != nil);
            if (aaPrimary) snap[@"aa_primary_apple"] = describe_acaccount(aaPrimary);
        }
        if ([store respondsToSelector:sel_registerName("aa_appleAccounts")]) {
            NSArray *arr = ((id (*)(id, SEL))objc_msgSend)(store, sel_registerName("aa_appleAccounts"));
            NSMutableArray *list = [NSMutableArray array];
            for (id a in arr) [list addObject:describe_acaccount(a)];
            snap[@"aa_apple_accounts"] = list;
        }
    }

    /* 2. StoreServices SSAccountStore.defaultStore.activeAccount */
    Class ssStoreCls = objc_getClass("SSAccountStore");
    if (ssStoreCls && [ssStoreCls respondsToSelector:sel_registerName("defaultStore")]) {
        id ssStore = ((id (*)(id, SEL))objc_msgSend)((id)ssStoreCls, sel_registerName("defaultStore"));
        id ssActive = (ssStore && [ssStore respondsToSelector:sel_registerName("activeAccount")]) ?
            ((id (*)(id, SEL))objc_msgSend)(ssStore, sel_registerName("activeAccount")) : nil;
        snap[@"ss_active_account_present"] = @(ssActive != nil);
        if (ssActive) {
            NSString *name = [ssActive respondsToSelector:sel_registerName("accountName")] ?
                ((id (*)(id, SEL))objc_msgSend)(ssActive, sel_registerName("accountName")) : nil;
            id uid = [ssActive respondsToSelector:sel_registerName("uniqueIdentifier")] ?
                ((id (*)(id, SEL))objc_msgSend)(ssActive, sel_registerName("uniqueIdentifier")) : nil;
            snap[@"ss_active_account"] = @{
                @"name_masked": mask_email(name),
                @"uid_present": @(uid != nil),
                @"uid_masked": mask_id(uid),
            };
        }
    } else {
        snap[@"ss_active_account_present"] = @NO;
    }

    /* 3. Read-only Accounts3.sqlite */
    snap[@"sqlite_accounts"] = snapshot_sqlite_accounts();

    /* 4. Keychain item counts */
    snap[@"keychain"] = snapshot_keychain_counts();
    return snap;
}

/* Non-interactive delegate for AASignInFlowController: answers modal UI prompts without hanging
 * and records every prompt honestly — never overrides or fakes account save/auth results. */
@interface HKAutoSignInDelegate : NSObject {
    NSLock *_eventsLock;
    NSMutableArray<NSString *> *_events;
}
- (void)recordEvent:(NSString *)ev;
- (NSArray<NSString *> *)copyEvents;
@end

@implementation HKAutoSignInDelegate
- (instancetype)init {
    self = [super init];
    if (self) {
        _eventsLock = [[NSLock alloc] init];
        _events = [NSMutableArray array];
    }
    return self;
}
- (void)recordEvent:(NSString *)ev {
    if (!ev) return;
    [_eventsLock lock];
    [_events addObject:ev];
    [_eventsLock unlock];
}
- (NSArray<NSString *> *)copyEvents {
    [_eventsLock lock];
    NSArray<NSString *> *snap = [_events copy];
    [_eventsLock unlock];
    return snap;
}
- (BOOL)skipCDPEnablement {
    [self recordEvent:@"skipCDPEnablement=YES"];
    return YES;
}
- (BOOL)skipDataclassEnablement {
    [self recordEvent:@"skipDataclassEnablement=NO"];
    return NO;
}
- (BOOL)backgroundDataclassEnablement {
    [self recordEvent:@"backgroundDataclassEnablement=YES"];
    return YES;
}
- (NSUInteger)findMyActivationAction {
    [self recordEvent:@"findMyActivationAction=0"];
    return 0;
}
- (void)signInFlowController:(id)ctrl enableFindMyWithAction:(NSUInteger)action completion:(void (^)(BOOL, NSError *))completion {
    (void)ctrl;
    NSString *ev = [NSString stringWithFormat:@"enableFindMy(action=%lu)->auto-skip", (unsigned long)action];
    [self recordEvent:ev];
    say("AA delegate: %s", ev.UTF8String);
    if (completion) completion(YES, nil);
}
- (void)signInFlowController:(id)ctrl presentGenericTermsUIForAccount:(id)acct completion:(void (^)(BOOL, id, NSError *))completion {
    (void)ctrl; (void)acct;
    [self recordEvent:@"presentGenericTermsUI->declined-noninteractive"];
    say("AA delegate: generic terms UI requested (non-interactive decline)");
    if (completion) completion(NO, nil, nil);
}
- (void)signInFlowController:(id)ctrl showAlertWithTitle:(NSString *)title message:(NSString *)msg completion:(void (^)(void))completion {
    (void)ctrl;
    NSString *ev = [NSString stringWithFormat:@"alert(title=%@ msg=%@)", title ?: @"", msg ?: @""];
    [self recordEvent:ev];
    say("AA delegate: %s", ev.UTF8String);
    if (completion) completion();
}
@end

static void wake_and_unlock_screen(void) {
    /* /dev/hakios-touch is 0666, so uid=501 can press Home via rwtouch to wake a dimmed/off display
     * before com.hakios.unlock unlocks SpringBoard. Without waking the backlight, SBSLaunch returns 3. */
    char *argv_home[] = { (char *)"/redwood/bin/rwtouch", (char *)"button", (char *)"home", NULL };
    pid_t child = -1;
    if (posix_spawn(&child, "/redwood/bin/rwtouch", NULL, NULL, argv_home, environ) == 0 && child > 0) {
        int st = 0;
        bool reaped = false;
        for (int i = 0; i < 40; i++) {
            pid_t w = waitpid(child, &st, WNOHANG);
            if (w == child || w < 0) { reaped = true; break; }
            usleep(50000);
        }
        if (!reaped) {
            kill(child, SIGKILL);
            (void)waitpid(child, &st, 0);
        }
    }
    usleep(350000);
    notify_post("com.hakios.unlock");
    usleep(450000);
}

static NSDictionary *smoke_launch_app(NSString *bundleID, const char *commName, int waitSec) {
    wake_and_unlock_screen();
    void *sbs = dlopen("/System/Library/PrivateFrameworks/SpringBoardServices.framework/SpringBoardServices", RTLD_NOW);
    typedef int (*sbs_launch_t)(CFStringRef, Boolean);
    sbs_launch_t fn = sbs ? (sbs_launch_t)dlsym(sbs, "SBSLaunchApplicationWithIdentifier") : NULL;
    int rc = -999;
    if (fn) {
        rc = fn((__bridge CFStringRef)bundleID, false);
        if (rc == 3) {
            /* Display was still waking from auto-lock; pulse Home + unlock once more and retry launch. */
            wake_and_unlock_screen();
            rc = fn((__bridge CFStringRef)bundleID, false);
        }
    }
    pid_t pidStart = -1, pidEnd = -1;
    for (int i = 0; i < waitSec; i++) {
        sleep(1);
        pid_t p = find_pid_by_comm(commName);
        if (pidStart <= 0 && p > 0) pidStart = p;
        pidEnd = p;
    }
    bool survived = (pidStart > 0 && pidEnd == pidStart);
    say("smoke(%s): launch_rc=%d pid_start=%d pid_end=%d survived=%d",
        bundleID.UTF8String, rc, (int)pidStart, (int)pidEnd, survived ? 1 : 0);
    return @{
        @"bundle_id": bundleID,
        @"launch_rc": @(rc),
        @"pid_start": @((int)pidStart),
        @"pid_end": @((int)pidEnd),
        @"survived": @(survived),
    };
}

static void post_report(NSString *hostBase, NSString *tokenHeader, NSDictionary *report) {
    if (!hostBase.length || !tokenHeader.length) return;
    NSError *jerr = nil;
    NSData *body = [NSJSONSerialization dataWithJSONObject:report options:0 error:&jerr];
    if (!body) {
        say("report JSON serialize failed: %s", jerr ? jerr.description.UTF8String : "?");
        return;
    }
    NSString *url = [NSString stringWithFormat:@"%@/report", hostBase];
    int code = http_req("POST", url, @"application/json", @{ @"X-Harness-Token": tokenHeader }, body, 10.0, NULL);
    say("report POST %s -> http=%d (%lu B)", url.UTF8String, code, (unsigned long)body.length);
}

static NSDictionary *probe_sapd_kbsync(NSString *fallbackDsidStr) {
    NSMutableDictionary *rep = [NSMutableDictionary dictionary];
    double t0 = mono_sec();

    /* Extract numeric DSID in memory only from active ACAccount or GSA fallback; never print plaintext. */
    NSString *rawDsid = nil;
    const char *src = "none";
    Class storeCls = objc_getClass("ACAccountStore");
    id store = storeCls ? [[storeCls alloc] init] : nil;
    if (store) {
        if ([store respondsToSelector:sel_registerName("ams_activeiTunesAccount")]) {
            id it = ((id (*)(id, SEL))objc_msgSend)(store, sel_registerName("ams_activeiTunesAccount"));
            if (it && [it respondsToSelector:sel_registerName("ams_DSID")]) {
                id v = ((id (*)(id, SEL))objc_msgSend)(it, sel_registerName("ams_DSID"));
                if (v) {
                    NSString *s = [v isKindOfClass:[NSString class]] ? (NSString *)v : [v description];
                    if (s.length > 0) { rawDsid = s; src = "ams_active_itunes"; }
                }
            }
        }
        if (!rawDsid && [store respondsToSelector:sel_registerName("aa_primaryAppleAccount")]) {
            id aa = ((id (*)(id, SEL))objc_msgSend)(store, sel_registerName("aa_primaryAppleAccount"));
            if (aa && [aa respondsToSelector:sel_registerName("aa_personID")]) {
                id v = ((id (*)(id, SEL))objc_msgSend)(aa, sel_registerName("aa_personID"));
                if (v) {
                    NSString *s = [v isKindOfClass:[NSString class]] ? (NSString *)v : [v description];
                    if (s.length > 0) { rawDsid = s; src = "aa_primary_apple"; }
                }
            }
        }
    }
    if (!rawDsid && fallbackDsidStr.length > 0) {
        rawDsid = fallbackDsidStr;
        src = "gsa_results";
    }

    char dsidBuf[32] = {0};
    bool validDigits = false;
    if (rawDsid.length >= 6 && rawDsid.length <= 20) {
        const char *cs = rawDsid.UTF8String;
        if (cs) {
            size_t n = strlen(cs);
            validDigits = (n >= 6 && n <= 20);
            for (size_t i = 0; i < n && validDigits; i++) {
                if (cs[i] < '0' || cs[i] > '9') validDigits = false;
            }
            if (validDigits) snprintf(dsidBuf, sizeof(dsidBuf), "%s", cs);
        }
    }

    rep[@"dsid_source"] = [NSString stringWithUTF8String:src];
    rep[@"dsid_masked"] = rawDsid ? mask_id(rawDsid) : @"(nil)";
    if (!validDigits) {
        rep[@"attempted"] = @NO;
        rep[@"ok"] = @NO;
        rep[@"elapsed_sec"] = @(mono_sec() - t0);
        say("Step 6 (sapd /kbsync): skipped (no numeric DSID available)");
        return rep;
    }

    int kbHttp = 0;
    NSUInteger kbLen = 0;
    NSString *magic4Hex = @"";
    @autoreleasepool {
        char urlBuf[128] = {0};
        snprintf(urlBuf, sizeof(urlBuf), "http://127.0.0.1:8099/kbsync?dsid=%s", dsidBuf);
        secure_zero(dsidBuf, sizeof(dsidBuf));
        NSString *urlStr = [NSString stringWithUTF8String:urlBuf];
        secure_zero(urlBuf, sizeof(urlBuf));

        NSData *kbData = nil;
        kbHttp = http_req("GET", urlStr, nil, nil, nil, 35.0, &kbData);
        if (kbData.length > 0) {
            kbLen = kbData.length;
            if (kbData.length >= 4) {
                const uint8_t *b = (const uint8_t *)kbData.bytes;
                magic4Hex = [NSString stringWithFormat:@"%02x%02x%02x%02x", b[0], b[1], b[2], b[3]];
            }
        }
    }
    secure_zero(dsidBuf, sizeof(dsidBuf));

    bool kbOk = (kbHttp == 200 && kbLen == 196 && [magic4Hex isEqualToString:@"00040003"]);
    double dt = mono_sec() - t0;
    rep[@"attempted"] = @YES;
    rep[@"http_status"] = @(kbHttp);
    rep[@"bytes_len"] = @((unsigned long)kbLen);
    rep[@"magic4_hex"] = magic4Hex;
    rep[@"ok"] = @(kbOk);
    rep[@"elapsed_sec"] = @(dt);
    say("Step 6 (sapd /kbsync): src=%s dsid=%s http=%d len=%lu magic4=%s ok=%d (t=%.1fs)",
        src, [rep[@"dsid_masked"] UTF8String], kbHttp, (unsigned long)kbLen,
        magic4Hex.UTF8String, kbOk ? 1 : 0, dt);
    return rep;
}

/* ============================================================================
 * Step 7 (--test-free-buy <adamId>): Free App Store purchase probe (r636 B10)
 * Integrated verbatim from @store-compat's #1162-approved free_buy_probe_snippet.m:
 * exercises buyProduct hop-1 -> PaymentSheet code=10 fallback -> buyProduct hop-2
 * -> AMSKeybag import -> sapd SC Info.sidb persistence. Strictly price=0 & redacted.
 * ============================================================================ */
typedef id (*hakios_init1_id_t)(__attribute__((ns_consumed)) id, SEL, id) __attribute__((ns_returns_retained));
typedef id (*hakios_init2_id_id_t)(__attribute__((ns_consumed)) id, SEL, id, id) __attribute__((ns_returns_retained));
typedef id (*hakios_init2_int_id_t)(__attribute__((ns_consumed)) id, SEL, NSInteger, id) __attribute__((ns_returns_retained));

typedef struct {
    int ok;
    int timed_out;
    int http_reached;
    int saw_song_list;
    int saw_download_url;
    int saw_sinf;
    int saw_keybag;
    int ipa_downloaded;
    unsigned long ipa_bytes;
    int sinf_written;
    int manifest_written;
    int auth_callbacks;
    int dialog_callbacks;
    long err_code;
    char err_domain[64];
    char bundle_id[128];
    double elapsed_sec;
} hakios_free_buy_result_t;

static double hakios_free_buy_mono_sec(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0) {
        return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
    }
    return (double)time(NULL);
}

@interface HakiosFreeBuyWaitBox : NSObject
- (void)finishWithObject:(id)obj error:(NSError *)err;
- (BOOL)waitSeconds:(double)timeoutSec;
- (id)objectResult;
- (NSError *)errorResult;
@end

@implementation HakiosFreeBuyWaitBox {
    NSCondition *_cond;
    BOOL _done;
    BOOL _cancelled;
    id _objectResult;
    NSError *_errorResult;
}

- (instancetype)init {
    self = [super init];
    if (self != nil) {
        _cond = [[NSCondition alloc] init];
    }
    return self;
}

- (void)finishWithObject:(id)obj error:(NSError *)err {
    [_cond lock];
    if (!_done && !_cancelled) {
        _objectResult = obj;
        _errorResult = err;
        _done = YES;
        [_cond broadcast];
    }
    [_cond unlock];
}

- (BOOL)waitSeconds:(double)timeoutSec {
    double deadline = hakios_free_buy_mono_sec() + timeoutSec;
    if ([NSThread isMainThread]) {
        for (;;) {
            [_cond lock];
            BOOL finished = _done;
            if (!finished && hakios_free_buy_mono_sec() >= deadline) {
                _cancelled = YES;
                [_cond unlock];
                return NO;
            }
            [_cond unlock];
            if (finished) {
                return YES;
            }
            double sliceStart = hakios_free_buy_mono_sec();
            double remain = deadline - sliceStart;
            double slice = remain < 0.05 ? remain : 0.05;
            if (slice < 0.005) {
                slice = 0.005;
            }
            @autoreleasepool {
                [[NSRunLoop currentRunLoop] runMode:NSDefaultRunLoopMode
                                         beforeDate:[NSDate dateWithTimeIntervalSinceNow:slice]];
            }
            if ((hakios_free_buy_mono_sec() - sliceStart) < 0.005) {
                usleep(10000);
            }
        }
    }

    [_cond lock];
    while (!_done) {
        double remain = deadline - hakios_free_buy_mono_sec();
        if (remain <= 0.0) {
            _cancelled = YES;
            [_cond unlock];
            return NO;
        }
        [_cond waitUntilDate:[NSDate dateWithTimeIntervalSinceNow:remain]];
    }
    [_cond unlock];
    return YES;
}

- (id)objectResult {
    [_cond lock];
    id r = _objectResult;
    [_cond unlock];
    return r;
}

- (NSError *)errorResult {
    [_cond lock];
    NSError *e = _errorResult;
    [_cond unlock];
    return e;
}

@end

@interface HakiosFreeBuyDelegate : NSObject
@property (nonatomic, strong) id bag;
- (int)authCallbackCount;
- (int)dialogCallbackCount;
@end

@implementation HakiosFreeBuyDelegate {
    _Atomic int _authCallbackCount;
    _Atomic int _dialogCallbackCount;
}

- (int)authCallbackCount {
    return atomic_load_explicit(&_authCallbackCount, memory_order_acquire);
}

- (int)dialogCallbackCount {
    return atomic_load_explicit(&_dialogCallbackCount, memory_order_acquire);
}

- (void)purchase:(__unused id)purchase
handleAuthenticateRequest:(id)request
      completion:(void (^)(id result, NSError *error))completion {
    atomic_fetch_add_explicit(&_authCallbackCount, 1, memory_order_relaxed);
    Class taskCls = objc_getClass("AMSAuthenticateTask");
    SEL initSel = sel_registerName("initWithRequest:bag:");
    SEL perfSel = sel_registerName("performAuthentication");
    SEL finSel = sel_registerName("addFinishBlock:");

    if (taskCls == Nil || request == nil || ![taskCls instancesRespondToSelector:initSel]) {
        NSError *err = [NSError errorWithDomain:@"HakiosFreeBuy" code:-1 userInfo:nil];
        if (completion) completion(nil, err);
        return;
    }

    SEL optsSel = sel_registerName("options");
    SEL setTypeSel = sel_registerName("setAuthenticationType:");
    if ([request respondsToSelector:optsSel]) {
        id opts = ((id (*)(id, SEL))objc_msgSend)(request, optsSel);
        if (opts != nil && [opts respondsToSelector:setTypeSel]) {
            ((void (*)(id, SEL, NSUInteger))objc_msgSend)(opts, setTypeSel, (NSUInteger)0);
        }
    }

    id allocObj = [taskCls alloc];
    id authTask = allocObj != nil
        ? ((hakios_init2_id_id_t)objc_msgSend)(allocObj, initSel, request, self.bag)
        : nil;
    if (authTask == nil || ![authTask respondsToSelector:perfSel]) {
        NSError *err = [NSError errorWithDomain:@"HakiosFreeBuy" code:-2 userInfo:nil];
        if (completion) completion(nil, err);
        return;
    }
    id promise = ((id (*)(id, SEL))objc_msgSend)(authTask, perfSel);
    if (promise != nil && [promise respondsToSelector:finSel]) {
        void (^finish)(id, NSError *) = ^(id res, NSError *err) {
            (void)authTask;
            if (completion) completion(res, err);
        };
        ((void (*)(id, SEL, id))objc_msgSend)(promise, finSel, finish);
        return;
    }
    NSError *err = [NSError errorWithDomain:@"HakiosFreeBuy" code:-2 userInfo:nil];
    if (completion) completion(nil, err);
}

- (void)purchase:(__unused id)purchase
handleDialogRequest:(id)request
      completion:(void (^)(id result, NSError *error))completion {
    atomic_fetch_add_explicit(&_dialogCallbackCount, 1, memory_order_relaxed);
    Class resCls = objc_getClass("AMSDialogResult");
    SEL defSel = sel_registerName("defaultAction");
    SEL actsSel = sel_registerName("buttonActions");
    SEL idSel = sel_registerName("identifier");
    SEL initSel = sel_registerName("initWithOriginalRequest:selectedActionIdentifier:");

    NSString *selectedId = nil;
    if (request != nil && [request respondsToSelector:defSel]) {
        id defAct = ((id (*)(id, SEL))objc_msgSend)(request, defSel);
        if (defAct != nil && [defAct respondsToSelector:idSel]) {
            selectedId = ((NSString *(*)(id, SEL))objc_msgSend)(defAct, idSel);
        }
    }
    if (selectedId == nil && request != nil && [request respondsToSelector:actsSel]) {
        NSArray *acts = ((NSArray *(*)(id, SEL))objc_msgSend)(request, actsSel);
        if ([acts isKindOfClass:[NSArray class]] && acts.count > 0) {
            id firstAct = acts[0];
            if ([firstAct respondsToSelector:idSel]) {
                selectedId = ((NSString *(*)(id, SEL))objc_msgSend)(firstAct, idSel);
            }
        }
    }
    if (resCls != Nil && request != nil && selectedId != nil && [resCls instancesRespondToSelector:initSel]) {
        id allocRes = [resCls alloc];
        id dlgRes = allocRes != nil
            ? ((hakios_init2_id_id_t)objc_msgSend)(allocRes, initSel, request, selectedId)
            : nil;
        if (dlgRes != nil) {
            if (completion) completion(dlgRes, nil);
            return;
        }
    }
    NSError *err = [NSError errorWithDomain:@"HakiosFreeBuy" code:-3 userInfo:nil];
    if (completion) completion(nil, err);
}

@end

static int hakios_is_digits_only(const char *s) {
    if (s == NULL || s[0] == '\0') {
        return 0;
    }
    size_t n = 0;
    for (const char *p = s; *p != '\0'; p++, n++) {
        if (!isdigit((unsigned char)*p) || n > 16) {
            return 0;
        }
    }
    return 1;
}

#define HAKIOS_MAX_FREE_BUY_IDS 4

static int hakios_parse_free_buy_list(const char *arg, char outIds[][20], int maxIds) {
    if (arg == NULL || outIds == NULL || maxIds <= 0) {
        return 0;
    }
    int count = 0;
    const char *p = arg;
    while (*p != '\0' && count < maxIds) {
        const char *comma = strchr(p, ',');
        size_t len = comma ? (size_t)(comma - p) : strlen(p);
        if (len > 0 && len <= 16) {
            char tmp[20];
            memcpy(tmp, p, len);
            tmp[len] = '\0';
            if (hakios_is_digits_only(tmp)) {
                int dup = 0;
                for (int j = 0; j < count; j++) {
                    if (strcmp(outIds[j], tmp) == 0) {
                        dup = 1;
                        break;
                    }
                }
                if (!dup) {
                    snprintf(outIds[count], sizeof(outIds[count]), "%s", tmp);
                    count++;
                }
            }
        }
        if (!comma) break;
        p = comma + 1;
    }
    return count;
}

static bool hakios_download_ipa_to_file(NSString *urlStr, const char *dstPath, unsigned long *outBytes) {
    if (outBytes) *outBytes = 0;
    if (![urlStr isKindOfClass:[NSString class]] || urlStr.length == 0 || !dstPath || !dstPath[0]) return false;
    NSURL *url = [NSURL URLWithString:urlStr];
    if (!url) return false;
    NSURLSessionConfiguration *cfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];
    cfg.timeoutIntervalForRequest = 30.0;
    cfg.timeoutIntervalForResource = 90.0;
    cfg.requestCachePolicy = NSURLRequestReloadIgnoringLocalCacheData;
    NSURLSession *sess = [NSURLSession sessionWithConfiguration:cfg];
    NSMutableURLRequest *req = [NSMutableURLRequest requestWithURL:url];
    req.HTTPMethod = @"GET";
    [req setValue:@"Configurator/2.17 (Macintosh; OS X 15.2; 24C5089c) AppleWebKit/0620.1.16.11.6" forHTTPHeaderField:@"User-Agent"];

    __block bool ok = false;
    __block unsigned long savedBytes = 0;
    dispatch_semaphore_t sem = dispatch_semaphore_create(0);
    NSURLSessionDownloadTask *dlTask = [sess downloadTaskWithRequest:req
                                                   completionHandler:^(NSURL *loc, NSURLResponse *resp, NSError *err) {
        int code = [resp isKindOfClass:[NSHTTPURLResponse class]] ? (int)((NSHTTPURLResponse *)resp).statusCode : 0;
        if (!err && code == 200 && loc != nil) {
            NSString *dst = [NSString stringWithUTF8String:dstPath];
            NSFileManager *fm = [NSFileManager defaultManager];
            [fm removeItemAtPath:dst error:nil];
            if ([fm moveItemAtURL:loc toURL:[NSURL fileURLWithPath:dst] error:nil]) {
                chmod(dstPath, 0644);
                struct stat st;
                if (stat(dstPath, &st) == 0 && st.st_size > 4096) {
                    savedBytes = (unsigned long)st.st_size;
                    ok = true;
                }
            }
        }
        dispatch_semaphore_signal(sem);
    }];
    [dlTask resume];
    dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, (int64_t)(95.0 * NSEC_PER_SEC)));
    [sess invalidateAndCancel];
    if (outBytes) *outBytes = savedBytes;
    return ok;
}

static void hakios_stage_downloaded_buy_artifacts(const char *adamIdCStr, NSDictionary *dict, hakios_free_buy_result_t *out) {
    if (![dict isKindOfClass:[NSDictionary class]] || out == NULL || !adamIdCStr || !adamIdCStr[0]) return;
    /* Proactively import keybag into AMSKeybag -> sapd /import-keybag */
    NSData *kbData = [dict[@"keybag"] isKindOfClass:[NSData class]] ? (NSData *)dict[@"keybag"] : nil;
    if (kbData.length > 0) {
        Class kbCls = objc_getClass("AMSKeybag");
        SEL sharedSel = sel_registerName("sharedInstance");
        SEL impSel = sel_registerName("importKeybagWithData:error:");
        if (kbCls != Nil && [kbCls respondsToSelector:sharedSel]) {
            id kbInst = ((id (*)(id, SEL))objc_msgSend)((id)kbCls, sharedSel);
            if (kbInst != nil && [kbInst respondsToSelector:impSel]) {
                NSError *kbErr = nil;
                ((BOOL (*)(id, SEL, id, NSError * __autoreleasing *))objc_msgSend)(kbInst, impSel, kbData, &kbErr);
            }
        }
    }
    id songsObj = dict[@"songList"];
    if (![songsObj isKindOfClass:[NSArray class]] || [(NSArray *)songsObj count] == 0) return;
    id first = [(NSArray *)songsObj objectAtIndex:0];
    if (![first isKindOfClass:[NSDictionary class]]) return;
    NSDictionary *song = (NSDictionary *)first;
    NSString *dlUrl = [song[@"URL"] isKindOfClass:[NSString class]] ? (NSString *)song[@"URL"] : nil;
    if (dlUrl.length == 0) return;

    NSDictionary *meta = [song[@"metadata"] isKindOfClass:[NSDictionary class]] ? (NSDictionary *)song[@"metadata"] : nil;
    NSString *bid = [meta[@"softwareVersionBundleId"] isKindOfClass:[NSString class]] ? meta[@"softwareVersionBundleId"] : nil;
    if (bid.length == 0 && [meta[@"bundleId"] isKindOfClass:[NSString class]]) {
        bid = meta[@"bundleId"];
    }
    if (bid.length > 0) {
        strlcpy(out->bundle_id, bid.UTF8String ?: "", sizeof(out->bundle_id));
    }

    (void)mkdir("/var/mobile/tmp", 0755);
    char ipaPath[256];
    char sinfPath[256];
    snprintf(ipaPath, sizeof(ipaPath), "/var/mobile/tmp/hakios_buy_%s.ipa", adamIdCStr);
    snprintf(sinfPath, sizeof(sinfPath), "/var/mobile/tmp/hakios_buy_%s.sinf", adamIdCStr);

    unsigned long dlBytes = 0;
    if (hakios_download_ipa_to_file(dlUrl, ipaPath, &dlBytes)) {
        out->ipa_downloaded = 1;
        out->ipa_bytes = dlBytes;
        NSArray *sinfs = [song[@"sinfs"] isKindOfClass:[NSArray class]] ? (NSArray *)song[@"sinfs"] : nil;
        NSData *sinfData = nil;
        for (id sObj in sinfs) {
            if ([sObj isKindOfClass:[NSDictionary class]] && [((NSDictionary *)sObj)[@"sinf"] isKindOfClass:[NSData class]]) {
                sinfData = (NSData *)((NSDictionary *)sObj)[@"sinf"];
                break;
            }
        }
        if (sinfData.length > 0 && [sinfData writeToFile:[NSString stringWithUTF8String:sinfPath] atomically:YES]) {
            chmod(sinfPath, 0644);
            out->sinf_written = 1;
        }
        NSDictionary *manifest = @{
            @"adam_id": [NSString stringWithUTF8String:adamIdCStr],
            @"bundle_id": bid.length > 0 ? bid : @"",
            @"ipa_path": [NSString stringWithUTF8String:ipaPath],
            @"sinf_path": out->sinf_written ? [NSString stringWithUTF8String:sinfPath] : @"",
        };
        NSData *mData = [NSJSONSerialization dataWithJSONObject:manifest options:0 error:nil];
        if (mData.length > 0 && [mData writeToFile:@"/var/mobile/tmp/hakios_buy_ready.json" atomically:YES]) {
            chmod("/var/mobile/tmp/hakios_buy_ready.json", 0644);
            out->manifest_written = 1;
        }
        say("Step 7 artifact staged: adamId=%s bundle=%s ipa=%luB sinf=%d manifest=%d",
            adamIdCStr, out->bundle_id[0] ? out->bundle_id : "none", dlBytes, out->sinf_written, out->manifest_written);
    }
}

static void hakios_inspect_purchase_dict(NSDictionary *dict, hakios_free_buy_result_t *out) {
    if (![dict isKindOfClass:[NSDictionary class]] || out == NULL) {
        return;
    }
    out->http_reached = 1;
    if (dict[@"keybag"] != nil) {
        out->saw_keybag = 1;
    }
    id songsObj = dict[@"songList"];
    if ([songsObj isKindOfClass:[NSArray class]] && [(NSArray *)songsObj count] > 0) {
        out->saw_song_list = 1;
        id first = [(NSArray *)songsObj objectAtIndex:0];
        if ([first isKindOfClass:[NSDictionary class]]) {
            NSDictionary *song = (NSDictionary *)first;
            if ([song[@"URL"] isKindOfClass:[NSString class]] && [(NSString *)song[@"URL"] length] > 0) {
                out->saw_download_url = 1;
            }
            if ([song[@"sinfs"] isKindOfClass:[NSArray class]] && [(NSArray *)song[@"sinfs"] count] > 0) {
                out->saw_sinf = 1;
            }
        }
    }
}

static int hakios_run_free_buy_probe(const char *adamIdCStr, id activeAccount, double timeoutSec,
                                     hakios_free_buy_result_t *out) {
    if (out == NULL) {
        return -1;
    }
    memset(out, 0, sizeof(*out));
    if (!hakios_is_digits_only(adamIdCStr) || activeAccount == nil) {
        strlcpy(out->err_domain, "HakiosInvalidArg", sizeof(out->err_domain));
        out->err_code = -1;
        return -1;
    }
    if (timeoutSec < 10.0) timeoutSec = 10.0;
    if (timeoutSec > 90.0) timeoutSec = 90.0;

    double t0 = hakios_free_buy_mono_sec();
    Class buyParamsCls = objc_getClass("AMSBuyParams");
    Class purchaseCls = objc_getClass("AMSPurchase");
    Class taskCls = objc_getClass("AMSPurchaseTask");
    SEL bpInitSel = sel_registerName("initWithString:");
    SEL pInitSel = sel_registerName("initWithPurchaseType:buyParams:");
    SEL bagSel = sel_registerName("createBagForSubProfile");
    SEL tInitSel = sel_registerName("initWithPurchase:bag:");
    SEL perfSel = sel_registerName("performPurchase");
    SEL finSel = sel_registerName("addFinishBlock:");

    if (buyParamsCls == Nil || purchaseCls == Nil || taskCls == Nil ||
        ![buyParamsCls instancesRespondToSelector:bpInitSel] ||
        ![purchaseCls instancesRespondToSelector:pInitSel] ||
        ![taskCls respondsToSelector:bagSel] ||
        ![taskCls instancesRespondToSelector:tInitSel]) {
        strlcpy(out->err_domain, "HakiosMissingAMS", sizeof(out->err_domain));
        out->err_code = -2;
        return -1;
    }

    NSString *bpStr = [NSString stringWithFormat:
        @"productType=C&price=0&salableAdamId=%s&pricingParameters=STDQ&pg=default&isInApp=false&os=iOS&osVersion=16.5",
        adamIdCStr];
    id bpAlloc = [buyParamsCls alloc];
    id buyParams = bpAlloc != nil
        ? ((hakios_init1_id_t)objc_msgSend)(bpAlloc, bpInitSel, bpStr)
        : nil;
    if (buyParams == nil) {
        strlcpy(out->err_domain, "HakiosBuyParamsNil", sizeof(out->err_domain));
        out->err_code = -4;
        return -1;
    }

    id pAlloc = [purchaseCls alloc];
    id purchase = pAlloc != nil
        ? ((hakios_init2_int_id_t)objc_msgSend)(pAlloc, pInitSel, (NSInteger)0, buyParams)
        : nil;
    if (purchase == nil) {
        strlcpy(out->err_domain, "HakiosPurchaseNil", sizeof(out->err_domain));
        out->err_code = -5;
        return -1;
    }
    ((void (*)(id, SEL, id))objc_msgSend)(purchase, sel_registerName("setAccount:"), activeAccount);
    ((void (*)(id, SEL, BOOL))objc_msgSend)(purchase, sel_registerName("setUserInitiated:"), YES);
    ((void (*)(id, SEL, BOOL))objc_msgSend)(purchase, sel_registerName("setRequiresAccount:"), YES);

    id bag = ((id (*)(id, SEL))objc_msgSend)(taskCls, bagSel);
    id tAlloc = [taskCls alloc];
    __attribute__((objc_precise_lifetime)) id task = (bag != nil && tAlloc != nil)
        ? ((hakios_init2_id_id_t)objc_msgSend)(tAlloc, tInitSel, purchase, bag)
        : nil;
    if (task == nil || ![task respondsToSelector:perfSel]) {
        strlcpy(out->err_domain, "HakiosTaskNil", sizeof(out->err_domain));
        out->err_code = -6;
        return -1;
    }

    __attribute__((objc_precise_lifetime)) HakiosFreeBuyDelegate *delegate = [[HakiosFreeBuyDelegate alloc] init];
    delegate.bag = bag;
    ((void (*)(id, SEL, id))objc_msgSend)(task, sel_registerName("setDelegate:"), delegate);

    __attribute__((objc_precise_lifetime)) id promise = ((id (*)(id, SEL))objc_msgSend)(task, perfSel);
    if (promise == nil || ![promise respondsToSelector:finSel]) {
        strlcpy(out->err_domain, "HakiosNilPromise", sizeof(out->err_domain));
        out->err_code = -3;
        return -1;
    }

    HakiosFreeBuyWaitBox *waitBox = [[HakiosFreeBuyWaitBox alloc] init];
    void (^finish)(id, NSError *) = ^(id res, NSError *err) {
        [waitBox finishWithObject:res error:err];
    };
    ((void (*)(id, SEL, id))objc_msgSend)(promise, finSel, finish);

    BOOL completed = [waitBox waitSeconds:timeoutSec];
    out->elapsed_sec = hakios_free_buy_mono_sec() - t0;
    out->auth_callbacks = [delegate authCallbackCount];
    out->dialog_callbacks = [delegate dialogCallbackCount];

    if (!completed) {
        out->timed_out = 1;
        strlcpy(out->err_domain, "HakiosTimeout", sizeof(out->err_domain));
        out->err_code = -1001;
        return -1;
    }

    id purchaseRes = [waitBox objectResult];
    NSError *purchaseErr = [waitBox errorResult];
    if (purchaseRes != nil) {
        SEL dictSel = sel_registerName("responseDictionary");
        if ([purchaseRes respondsToSelector:dictSel]) {
            NSDictionary *rd = ((NSDictionary *(*)(id, SEL))objc_msgSend)(purchaseRes, dictSel);
            hakios_inspect_purchase_dict(rd, out);
            if (out->saw_song_list && out->saw_download_url) {
                hakios_stage_downloaded_buy_artifacts(adamIdCStr, rd, out);
            }
        }
    }
    if (purchaseErr != nil) {
        strlcpy(out->err_domain, purchaseErr.domain.UTF8String ?: "?", sizeof(out->err_domain));
        out->err_code = (long)purchaseErr.code;
        id payload = purchaseErr.userInfo[@"AMSServerPayload"];
        if ([payload isKindOfClass:[NSDictionary class]]) {
            hakios_inspect_purchase_dict((NSDictionary *)payload, out);
        }
        return -1;
    }
    out->ok = (out->saw_song_list && out->saw_download_url) ? 1 : 0;
    return out->ok ? 0 : -1;
}

static id get_active_ams_itunes_account(void) {
    Class acCls = objc_getClass("ACAccountStore");
    if (!acCls) return nil;
    id store = nil;
    if ([acCls respondsToSelector:sel_registerName("ams_sharedAccountStore")]) {
        store = ((id (*)(id, SEL))objc_msgSend)((id)acCls, sel_registerName("ams_sharedAccountStore"));
    }
    if (!store) store = [[acCls alloc] init];
    if (store && [store respondsToSelector:sel_registerName("ams_activeiTunesAccount")]) {
        return ((id (*)(id, SEL))objc_msgSend)(store, sel_registerName("ams_activeiTunesAccount"));
    }
    return nil;
}

/* ============================================================================
 * Step 7 Phase B (r647): Strict 1-shot ipatool-wire MZFinance.woa/wa/authenticate
 * Triggered ONLY when Phase A (zero-2FA) fails to yield songList for the first
 * free-buy adamId. Uses in-memory session credentials strictly inside an isolated
 * @autoreleasepool, never logs/persists plaintext credentials, never retries on
 * -5000 / 2FA / rejection, and persists trade-grade passwordToken + cookies +
 * /private/var/tmp/hakios_trade_tok.lock strictly upon HTTP 200 success.
 * ============================================================================ */
#define HAKIOS_PHASE_B_GUID "D011E5EBA78F"
#define HAKIOS_PHASE_B_UA "Configurator/2.17 (Macintosh; OS X 15.2; 24C5089c) AppleWebKit/0620.1.16.11.6"
#define HAKIOS_PHASE_B_BAG_URL "https://init.itunes.apple.com/bag.xml?guid=D011E5EBA78F"
#define HAKIOS_PHASE_B_DEFAULT_URL "https://buy.itunes.apple.com/WebObjects/MZFinance.woa/wa/authenticate/?guid=D011E5EBA78F"
#define HAKIOS_TRADE_TOK_PERSIST_DIR "/var/mobile/Library/Caches"
#define HAKIOS_TRADE_TOK_PERSIST_LOCK_PATH "/var/mobile/Library/Caches/hakios_trade_tok.lock"
#define HAKIOS_TRADE_TOK_LOCK_PATH "/private/var/tmp/hakios_trade_tok.lock"
#define HAKIOS_PHASE_B_MAX_REDIRECTS 4

static const uint8_t *hakios_find_bytes(const uint8_t *hay, size_t hayLen,
                                        const uint8_t *needle, size_t needleLen) {
    if (!hay || !needle || needleLen == 0 || hayLen < needleLen) return NULL;
    size_t limit = hayLen - needleLen;
    for (size_t i = 0; i <= limit; i++) {
        if (hay[i] == needle[0] && memcmp(hay + i, needle, needleLen) == 0) {
            return hay + i;
        }
    }
    return NULL;
}

static bool hakios_is_valid_mzfinance_auth_url(NSURL *url) {
    if (![url isKindOfClass:[NSURL class]]) return false;
    NSString *scheme = url.scheme.lowercaseString;
    if (![scheme isEqualToString:@"https"]) return false;
    if (url.user.length > 0 || url.password.length > 0 || url.fragment.length > 0) return false;
    if (url.port != nil && [url.port intValue] != 443) return false;

    NSString *host = url.host.lowercaseString;
    if (host.length == 0) return false;
    bool hostOk = [host isEqualToString:@"buy.itunes.apple.com"];
    if (!hostOk) {
        NSString *suffix = @"-buy.itunes.apple.com";
        if ([host hasSuffix:suffix] && host.length > suffix.length) {
            NSUInteger prefixLen = host.length - suffix.length;
            if (prefixLen >= 1 && prefixLen <= 12) {
                hostOk = true;
                for (NSUInteger i = 0; i < prefixLen; i++) {
                    unichar ch = [host characterAtIndex:i];
                    if (!((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9'))) {
                        hostOk = false;
                        break;
                    }
                }
            }
        }
    }
    if (!hostOk) return false;

    NSString *path = url.path;
    return [path isEqualToString:@"/WebObjects/MZFinance.woa/wa/authenticate"] ||
           [path isEqualToString:@"/WebObjects/MZFinance.woa/wa/authenticate/"];
}

static NSString *hakios_sanitize_failure_type(id rawVal) {
    if (rawVal == nil) return @"";
    NSString *s = [rawVal isKindOfClass:[NSString class]] ? (NSString *)rawVal : [rawVal description];
    if (s.length == 0 || s.length > 16) return @"";
    for (NSUInteger i = 0; i < s.length; i++) {
        unichar ch = [s characterAtIndex:i];
        bool ok = (ch >= '0' && ch <= '9') || (i == 0 && ch == '-');
        if (!ok) return @"";
    }
    return s;
}

static NSString *hakios_sanitize_header_token(NSString *rawVal, NSUInteger maxLen) {
    if (![rawVal isKindOfClass:[NSString class]] || rawVal.length == 0) return @"";
    NSRange sp = [rawVal rangeOfString:@" "];
    NSString *base = (sp.location != NSNotFound && sp.location > 0) ? [rawVal substringToIndex:sp.location] : rawVal;
    if (base.length > maxLen) base = [base substringToIndex:maxLen];
    NSMutableString *out = [NSMutableString stringWithCapacity:base.length];
    for (NSUInteger i = 0; i < base.length; i++) {
        unichar ch = [base characterAtIndex:i];
        if ((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
            ch == '-' || ch == '_' || ch == ',' || ch == '.') {
            [out appendFormat:@"%C", ch];
        }
    }
    return out;
}

static NSString *hakios_classify_customer_msg(NSString *msg, NSString *failType, bool *outHas2faHint) {
    bool hint2fa = ([failType isEqualToString:@"-5000"]);
    NSString *kind = @"none";
    if ([msg isKindOfClass:[NSString class]] && msg.length > 0) {
        NSString *lower = msg.lowercaseString;
        if ([msg isEqualToString:@"MZFinance.BadLogin.Configurator_message"]) {
            hint2fa = true;
            kind = @"bad_login_configurator";
        } else if ([lower containsString:@"account is disabled"]) {
            kind = @"account_disabled";
        } else if ([lower containsString:@"password has changed"]) {
            kind = @"password_changed";
        } else if ([lower containsString:@"verification code"] ||
                   [lower containsString:@"two-factor"] ||
                   [lower containsString:@"2fa"] ||
                   [lower containsString:@"security code"] ||
                   [lower containsString:@"apple id verification"] ||
                   [msg containsString:@"验证码"] ||
                   [msg containsString:@"双重"]) {
            hint2fa = true;
            kind = @"2fa_hint";
        } else {
            kind = @"other_nonempty";
        }
    }
    if (outHas2faHint) *outHas2faHint = hint2fa;
    return kind;
}

static NSDictionary *hakios_parse_xml_plist_dict(NSData *rawData) {
    if (![rawData isKindOfClass:[NSData class]] || rawData.length == 0 || rawData.length > (1024u * 1024u)) {
        return nil;
    }
    id obj = [NSPropertyListSerialization propertyListWithData:rawData
                                                       options:NSPropertyListImmutable
                                                        format:NULL
                                                         error:NULL];
    if ([obj isKindOfClass:[NSDictionary class]]) {
        return (NSDictionary *)obj;
    }
    const uint8_t *bytes = (const uint8_t *)rawData.bytes;
    size_t len = (size_t)rawData.length;
    const uint8_t *start = hakios_find_bytes(bytes, len, (const uint8_t *)"<plist", 6);
    if (!start) return nil;
    size_t rem = len - (size_t)(start - bytes);
    const uint8_t *end = hakios_find_bytes(start, rem, (const uint8_t *)"</plist>", 8);
    if (!end) return nil;
    size_t sliceLen = (size_t)((end + 8) - start);
    NSData *slice = [NSData dataWithBytes:start length:sliceLen];
    obj = [NSPropertyListSerialization propertyListWithData:slice
                                                    options:NSPropertyListImmutable
                                                     format:NULL
                                                      error:NULL];
    return [obj isKindOfClass:[NSDictionary class]] ? (NSDictionary *)obj : nil;
}

static NSString *hakios_http_header_ci(NSDictionary *headers, NSString *targetLower) {
    if (![headers isKindOfClass:[NSDictionary class]] || targetLower.length == 0) return nil;
    for (id kObj in headers) {
        if ([kObj isKindOfClass:[NSString class]] &&
            [[((NSString *)kObj) lowercaseString] isEqualToString:targetLower]) {
            id v = headers[kObj];
            if ([v isKindOfClass:[NSString class]]) return (NSString *)v;
            if (v != nil) return [v description];
        }
    }
    return nil;
}

static bool hakios_write_trade_tok_lock(const char *path) {
    if (!path || !path[0]) return false;
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0644);
    if (fd < 0) return false;
    char meta[64];
    int n = snprintf(meta, sizeof(meta), "v1 %lld\n", (long long)time(NULL));
    bool ok = false;
    if (n > 0 && (size_t)n < sizeof(meta)) {
        ssize_t wr = write(fd, meta, (size_t)n);
        ok = (wr == (ssize_t)n);
    }
    (void)close(fd);
    return ok;
}

static void hakios_unlink_trade_tok_locks(void) {
    (void)unlink(HAKIOS_TRADE_TOK_PERSIST_LOCK_PATH);
    (void)unlink(HAKIOS_TRADE_TOK_LOCK_PATH);
}

static void hakios_write_trade_tok_locks(bool *outPersistOk, bool *outTmpOk) {
    (void)mkdir(HAKIOS_TRADE_TOK_PERSIST_DIR, 0755);
    bool pOk = hakios_write_trade_tok_lock(HAKIOS_TRADE_TOK_PERSIST_LOCK_PATH);
    bool tOk = hakios_write_trade_tok_lock(HAKIOS_TRADE_TOK_LOCK_PATH);
    if (outPersistOk) *outPersistOk = pOk;
    if (outTmpOk) *outTmpOk = tOk;
}

static bool hakios_is_apple_cookie_domain(NSString *dom) {
    if (![dom isKindOfClass:[NSString class]] || dom.length == 0 || dom.length > 128) return false;
    NSString *ld = dom.lowercaseString;
    if ([ld isEqualToString:@"apple.com"]) return true;
    return [ld hasSuffix:@".apple.com"];
}

typedef struct {
    bool token_persisted_ok;
    bool token_readback_match_ok;
    unsigned long jar_cookies_stored_count;
    bool acct_cookies_added_ok;
    bool acct_save_ok;
    bool acct_save_timed_out;
    bool persist_lock_ok;
    bool tmp_lock_ok;
} hakios_trade_persist_result_t;

/* Shared persistence helper aligned with @store-compat (#1306) and r231 DSC ABIs:
 * - ACAccountStore -ams_setSecureToken:forAccount:error: [B40@0:8@16@24^@32]
 * - ACAccountStore -ams_secureTokenForAccount: [@24@0:8@16]
 * - ACAccount -ams_addCookies:error: [B32@0:8@16^@24] (fallback -ams_addCookies: [B24@0:8@16])
 * - ACAccount -ams_setStorefront: [v24@0:8@16]
 * - ACAccountStore -ams_saveAccount:verifyCredentials: [@28@0:8@16B24] -> AMSBinaryPromise (BOOL, NSError *)
 */
static NSDictionary *hakios_clean_switch_account_if_needed(NSString *targetAppleID) {
    NSMutableDictionary *rep = [NSMutableDictionary dictionary];
    rep[@"checked"] = @YES;
    rep[@"switched"] = @NO;
    if (![targetAppleID isKindOfClass:[NSString class]] || targetAppleID.length == 0) {
        return rep;
    }
    Class acCls = objc_getClass("ACAccountStore");
    id store = nil;
    if (acCls && [acCls respondsToSelector:sel_registerName("ams_sharedAccountStore")]) {
        store = ((id (*)(id, SEL))objc_msgSend)((id)acCls, sel_registerName("ams_sharedAccountStore"));
    }
    if (!store && acCls) store = [[acCls alloc] init];
    if (!store) {
        return rep;
    }

    NSArray<NSString *> *checkTypes = @[
        @"com.apple.account.iTunesStore",
        @"com.apple.account.AppleAccount",
        @"com.apple.account.idms",
        @"com.apple.account.AppleIDAuthentication",
        @"com.apple.account.IdentityServices",
    ];
    NSMutableArray *toRemove = [NSMutableArray array];
    bool hasMismatch = false;
    SEL typeSel = sel_registerName("accountTypeWithAccountTypeIdentifier:");
    SEL acctsSel = sel_registerName("accountsWithAccountType:");
    if ([store respondsToSelector:typeSel] && [store respondsToSelector:acctsSel]) {
        for (NSString *tid in checkTypes) {
            id at = ((id (*)(id, SEL, id))objc_msgSend)(store, typeSel, tid);
            if (!at) continue;
            id arr = ((id (*)(id, SEL, id))objc_msgSend)(store, acctsSel, at);
            if (![arr isKindOfClass:[NSArray class]]) continue;
            for (id acct in (NSArray *)arr) {
                NSString *u = [acct respondsToSelector:sel_registerName("username")]
                    ? ((id (*)(id, SEL))objc_msgSend)(acct, sel_registerName("username"))
                    : nil;
                if (![u isKindOfClass:[NSString class]] || u.length == 0) continue;
                if ([u caseInsensitiveCompare:@"local"] == NSOrderedSame) continue;
                if ([u caseInsensitiveCompare:targetAppleID] != NSOrderedSame) {
                    hasMismatch = true;
                    [toRemove addObject:acct];
                }
            }
        }
    }
    if (!hasMismatch) {
        return rep;
    }

    /* a. Drop old 7-day trade-token shield locks BEFORE removing accounts or starting Step 1/2. */
    hakios_unlink_trade_tok_locks();

    /* b. Remove every old mismatched Store/iCloud/AuthKit ACAccount synchronously. */
    unsigned long removedAccts = 0;
    SEL remSel = sel_registerName("removeAccount:withCompletionHandler:");
    if ([store respondsToSelector:remSel]) {
        for (id acct in toRemove) {
            HKAsyncResultBox *box = [[HKAsyncResultBox alloc] init];
            void (^cb)(BOOL, NSError *) = ^(BOOL ok, NSError *err) {
                [box finishWithBool:ok error:err];
            };
            ((void (*)(id, SEL, id, id))objc_msgSend)(store, remSel, acct, cb);
            if ([box waitWithRunLoopSeconds:8.0] && [box boolResult]) {
                removedAccts++;
            }
        }
    }

    /* c. Purge all stale .apple.com cookies from sharedHTTPCookieStorage. */
    unsigned long removedCookies = 0;
    NSHTTPCookieStorage *jar = [NSHTTPCookieStorage sharedHTTPCookieStorage];
    NSArray<NSHTTPCookie *> *allCks = [[jar cookies] copy];
    for (NSHTTPCookie *ck in allCks) {
        if (hakios_is_apple_cookie_domain(ck.domain)) {
            [jar deleteCookie:ck];
            removedCookies++;
        }
    }

    /* d. Clear stale in-device SMS 2FA password entries from Keychain (service hakios.trade.sms2fa). */
    NSDictionary *kcDelQ = @{
        (__bridge id)kSecClass: (__bridge id)kSecClassGenericPassword,
        (__bridge id)kSecAttrService: @"hakios.trade.sms2fa",
    };
    OSStatus kcSt = SecItemDelete((__bridge CFDictionaryRef)kcDelQ);

    rep[@"switched"] = @YES;
    rep[@"target_masked"] = mask_email(targetAppleID);
    rep[@"stale_found"] = @((unsigned long)toRemove.count);
    rep[@"removed_accounts"] = @(removedAccts);
    rep[@"removed_cookies"] = @(removedCookies);
    rep[@"sms2fa_kc_delete_status"] = @((long)kcSt);
    say("account_switch: target=%s stale=%lu removed_accts=%lu removed_cookies=%lu sms2fa_kc_rc=%ld locks_unlinked=1",
        mask_email(targetAppleID).UTF8String ?: "?",
        (unsigned long)toRemove.count, removedAccts, removedCookies, (long)kcSt);
    return rep;
}

static bool hakios_persist_trade_credentials(NSString *pwToken,
                                             NSArray<NSHTTPCookie *> *cookies,
                                             NSString *storefrontOpt,
                                             id activeItunesAccount,
                                             hakios_trade_persist_result_t *out) {
    if (out) memset(out, 0, sizeof(*out));
    if (![pwToken isKindOfClass:[NSString class]] || pwToken.length == 0 || activeItunesAccount == nil) {
        return false;
    }

    /* 1. Clear both old locks BEFORE writing new credentials (#1306 contract). */
    hakios_unlink_trade_tok_locks();

    Class acCls = objc_getClass("ACAccountStore");
    id store = nil;
    if (acCls && [acCls respondsToSelector:sel_registerName("ams_sharedAccountStore")]) {
        store = ((id (*)(id, SEL))objc_msgSend)((id)acCls, sel_registerName("ams_sharedAccountStore"));
    }
    if (!store && acCls) store = [[acCls alloc] init];

    /* 2. Persist trade-grade passwordToken to Keychain & verify readback match. */
    bool tokenPersisted = false;
    bool readbackMatch = false;
    SEL setTokSel = sel_registerName("ams_setSecureToken:forAccount:error:");
    SEL getTokSel = sel_registerName("ams_secureTokenForAccount:");
    if (store && [store respondsToSelector:setTokSel]) {
        NSError *setErr = nil;
        tokenPersisted = ((BOOL (*)(id, SEL, id, id, NSError * __autoreleasing *))objc_msgSend)(
            store, setTokSel, pwToken, activeItunesAccount, &setErr);
        if (tokenPersisted && [store respondsToSelector:getTokSel]) {
            id rb = ((id (*)(id, SEL, id))objc_msgSend)(store, getTokSel, activeItunesAccount);
            if ([rb isKindOfClass:[NSString class]] && [(NSString *)rb isEqualToString:pwToken]) {
                readbackMatch = true;
            }
        }
    }

    /* 3. Store commercial cookies into process CookieJar AND cross-process ACAccount properties. */
    unsigned long jarStored = 0;
    NSHTTPCookieStorage *jar = [NSHTTPCookieStorage sharedHTTPCookieStorage];
    for (NSHTTPCookie *ck in cookies) {
        [jar setCookie:ck];
        jarStored++;
    }

    bool acctCookiesOk = false;
    if (cookies.count > 0) {
        SEL addCkErrSel = sel_registerName("ams_addCookies:error:");
        SEL addCkSel = sel_registerName("ams_addCookies:");
        if ([activeItunesAccount respondsToSelector:addCkErrSel]) {
            NSError *ckErr = nil;
            acctCookiesOk = ((BOOL (*)(id, SEL, id, NSError * __autoreleasing *))objc_msgSend)(
                activeItunesAccount, addCkErrSel, cookies, &ckErr);
        } else if ([activeItunesAccount respondsToSelector:addCkSel]) {
            acctCookiesOk = ((BOOL (*)(id, SEL, id))objc_msgSend)(activeItunesAccount, addCkSel, cookies);
        }
    }

    NSString *cleanSf = hakios_sanitize_header_token(storefrontOpt, 24);
    if (cleanSf.length > 0 && [activeItunesAccount respondsToSelector:sel_registerName("ams_setStorefront:")]) {
        ((void (*)(id, SEL, id))objc_msgSend)(activeItunesAccount, sel_registerName("ams_setStorefront:"), cleanSf);
    }

    /* 4. Persist ACAccount via AMSBinaryPromise (verifyCredentials=NO so zero extra /auth/v1/native). */
    bool acctSaveOk = false;
    bool acctSaveTimedOut = false;
    if (store && (acctCookiesOk || cleanSf.length > 0)) {
        SEL saveNoVerifySel = sel_registerName("ams_saveAccount:verifyCredentials:");
        SEL savePlainSel = sel_registerName("ams_saveAccount:");
        id binPromise = nil;
        if ([store respondsToSelector:saveNoVerifySel]) {
            binPromise = ((id (*)(id, SEL, id, BOOL))objc_msgSend)(
                store, saveNoVerifySel, activeItunesAccount, NO);
        } else if ([store respondsToSelector:savePlainSel]) {
            binPromise = ((id (*)(id, SEL, id))objc_msgSend)(store, savePlainSel, activeItunesAccount);
        }
        if (binPromise && [binPromise respondsToSelector:sel_registerName("addFinishBlock:")]) {
            HKAsyncResultBox *saveBox = [[HKAsyncResultBox alloc] init];
            /* Verified r231 DSC class AMSBinaryPromise: finish block signature is (BOOL, NSError *). */
            void (^fin)(BOOL, NSError *) = ^(BOOL ok, NSError *err) {
                [saveBox finishWithBool:ok error:err];
            };
            ((void (*)(id, SEL, id))objc_msgSend)(binPromise, sel_registerName("addFinishBlock:"), fin);
            if (![saveBox waitWithRunLoopSeconds:10.0]) {
                acctSaveTimedOut = true;
            } else {
                acctSaveOk = ([saveBox boolResult] && [saveBox errorResult] == nil);
            }
        }
    }

    /* 5. Write dual anti-downgrade shield lock files (7d persistent + 30m tmp compat) AFTER token persist. */
    bool persistLockOk = false;
    bool tmpLockOk = false;
    if (tokenPersisted) {
        hakios_write_trade_tok_locks(&persistLockOk, &tmpLockOk);
    }

    if (out) {
        out->token_persisted_ok = tokenPersisted;
        out->token_readback_match_ok = readbackMatch;
        out->jar_cookies_stored_count = jarStored;
        out->acct_cookies_added_ok = acctCookiesOk;
        out->acct_save_ok = acctSaveOk;
        out->acct_save_timed_out = acctSaveTimedOut;
        out->persist_lock_ok = persistLockOk;
        out->tmp_lock_ok = tmpLockOk;
    }
    return tokenPersisted && (persistLockOk || tmpLockOk);
}

static NSDictionary *hakios_apply_trade_session_json(const uint8_t *jsonBytes,
                                                     size_t jsonLen,
                                                     id activeItunesAccount,
                                                     bool *outSucceeded) {
    if (outSucceeded) *outSucceeded = false;
    NSMutableDictionary *rep = [NSMutableDictionary dictionary];
    double t0 = mono_sec();
    if (!jsonBytes || jsonLen == 0 || activeItunesAccount == nil) {
        rep[@"attempted"] = @NO;
        rep[@"ok"] = @NO;
        rep[@"skip_reason"] = (activeItunesAccount == nil) ? @"no_active_itunes_account" : @"empty_trade_session";
        rep[@"elapsed_sec"] = @(mono_sec() - t0);
        return rep;
    }

    bool pwTokenPresent = false;
    unsigned long pwTokenLen = 0;
    unsigned long cookiesInputCount = 0;
    unsigned long cookiesBuiltCount = 0;
    bool hasMz0 = false, hasMzs = false, hasItspod = false;
    NSString *storefrontHdr = @"";
    NSString *podHdr = @"";
    hakios_trade_persist_result_t pr;
    memset(&pr, 0, sizeof(pr));
    bool ok = false;

    @autoreleasepool {
        NSData *jData = [NSData dataWithBytesNoCopy:(void *)jsonBytes length:jsonLen freeWhenDone:NO];
        id parsed = [NSJSONSerialization JSONObjectWithData:jData options:0 error:NULL];
        if ([parsed isKindOfClass:[NSDictionary class]]) {
            NSDictionary *ts = (NSDictionary *)parsed;
            NSString *pwToken = [ts[@"password_token"] isKindOfClass:[NSString class]]
                ? (NSString *)ts[@"password_token"] : nil;
            pwTokenPresent = (pwToken.length > 0);
            pwTokenLen = (unsigned long)pwToken.length;
            storefrontHdr = hakios_sanitize_header_token(
                [ts[@"storefront"] isKindOfClass:[NSString class]] ? ts[@"storefront"] : @"", 24);
            podHdr = hakios_sanitize_header_token(
                [ts[@"pod"] isKindOfClass:[NSString class]] ? ts[@"pod"] : @"", 12);

            NSMutableArray<NSHTTPCookie *> *builtCookies = [NSMutableArray array];
            id ckArrObj = ts[@"cookies"];
            if ([ckArrObj isKindOfClass:[NSArray class]]) {
                NSArray *ckArr = (NSArray *)ckArrObj;
                cookiesInputCount = (unsigned long)ckArr.count;
                for (id item in ckArr) {
                    if (![item isKindOfClass:[NSDictionary class]]) continue;
                    NSDictionary *c = (NSDictionary *)item;
                    NSString *name = [c[@"name"] isKindOfClass:[NSString class]] ? c[@"name"] : nil;
                    NSString *val = [c[@"value"] isKindOfClass:[NSString class]] ? c[@"value"] : @"";
                    NSString *dom = [c[@"domain"] isKindOfClass:[NSString class]] ? c[@"domain"] : nil;
                    NSString *path = ([c[@"path"] isKindOfClass:[NSString class]] && [(NSString *)c[@"path"] length] > 0)
                        ? c[@"path"] : @"/";
                    if (name.length == 0 || !hakios_is_apple_cookie_domain(dom)) continue;

                    NSMutableDictionary *props = [NSMutableDictionary dictionary];
                    props[NSHTTPCookieName] = name;
                    props[NSHTTPCookieValue] = val;
                    props[NSHTTPCookieDomain] = dom;
                    props[NSHTTPCookiePath] = path;
                    props[NSHTTPCookieVersion] = @"0";
                    if ([c[@"secure"] respondsToSelector:@selector(boolValue)] && [c[@"secure"] boolValue]) {
                        props[NSHTTPCookieSecure] = @"TRUE";
                    }
                    if ([c[@"expires_unix"] respondsToSelector:@selector(doubleValue)]) {
                        double exp = [c[@"expires_unix"] doubleValue];
                        if (exp > 1700000000.0) {
                            props[NSHTTPCookieExpires] = [NSDate dateWithTimeIntervalSince1970:exp];
                        }
                    }
                    NSHTTPCookie *ck = [NSHTTPCookie cookieWithProperties:props];
                    if (ck != nil) {
                        [builtCookies addObject:ck];
                        if ([name isEqualToString:@"mz_at0"] || [name hasPrefix:@"mz_at0-"]) hasMz0 = true;
                        if ([name isEqualToString:@"mz_at_ssl"] || [name hasPrefix:@"mz_at_ssl-"]) hasMzs = true;
                        if ([name isEqualToString:@"itspod"]) hasItspod = true;
                    }
                }
            }
            cookiesBuiltCount = (unsigned long)builtCookies.count;
            if (pwTokenPresent) {
                ok = hakios_persist_trade_credentials(pwToken, builtCookies, storefrontHdr, activeItunesAccount, &pr);
            }
        }
    }

    if (outSucceeded) *outSucceeded = ok;
    double dt = mono_sec() - t0;
    rep[@"attempted"] = @YES;
    rep[@"ok"] = @(ok);
    rep[@"pw_token_present"] = @(pwTokenPresent);
    rep[@"pw_token_len"] = @(pwTokenLen);
    rep[@"token_persisted_ok"] = @(pr.token_persisted_ok);
    rep[@"token_readback_match_ok"] = @(pr.token_readback_match_ok);
    rep[@"cookies_input_count"] = @(cookiesInputCount);
    rep[@"cookies_built_count"] = @(cookiesBuiltCount);
    rep[@"jar_cookies_stored_count"] = @(pr.jar_cookies_stored_count);
    rep[@"acct_cookies_added_ok"] = @(pr.acct_cookies_added_ok);
    rep[@"acct_save_ok"] = @(pr.acct_save_ok);
    rep[@"acct_save_timed_out"] = @(pr.acct_save_timed_out);
    rep[@"has_mz_at0"] = @(hasMz0);
    rep[@"has_mz_at_ssl"] = @(hasMzs);
    rep[@"has_itspod"] = @(hasItspod);
    rep[@"persist_lock_ok"] = @(pr.persist_lock_ok);
    rep[@"tmp_lock_ok"] = @(pr.tmp_lock_ok);
    rep[@"storefront_hdr"] = storefrontHdr;
    rep[@"pod_hdr"] = podHdr;
    rep[@"elapsed_sec"] = @(dt);

    say("Step 4b (encrypted trade_session inject): ok=%d tok_len=%lu persisted=%d rb_match=%d ck_in=%lu ck_built=%lu jar=%lu acct_ck=%d acct_save=%d(to=%d) mz0=%d mzs=%d pod=%d lock_p=%d lock_t=%d sf=%s (t=%.1fs)",
        ok ? 1 : 0, pwTokenLen, pr.token_persisted_ok ? 1 : 0, pr.token_readback_match_ok ? 1 : 0,
        cookiesInputCount, cookiesBuiltCount, pr.jar_cookies_stored_count,
        pr.acct_cookies_added_ok ? 1 : 0, pr.acct_save_ok ? 1 : 0, pr.acct_save_timed_out ? 1 : 0,
        hasMz0 ? 1 : 0, hasMzs ? 1 : 0, hasItspod ? 1 : 0,
        pr.persist_lock_ok ? 1 : 0, pr.tmp_lock_ok ? 1 : 0,
        storefrontHdr.length ? storefrontHdr.UTF8String : "none", dt);
    return rep;
}

@interface HKNoRedirectDelegate : NSObject <NSURLSessionTaskDelegate>
@end

@implementation HKNoRedirectDelegate
- (void)URLSession:(NSURLSession *)session
              task:(NSURLSessionTask *)task
willPerformHTTPRedirection:(NSHTTPURLResponse *)response
        newRequest:(NSURLRequest *)request
 completionHandler:(void (^)(NSURLRequest *))completionHandler {
    (void)session;
    (void)task;
    (void)response;
    (void)request;
    if (completionHandler) completionHandler(nil);
}
@end

static int hakios_http_post_no_redirect(NSURL *url,
                                        NSDictionary<NSString *, NSString *> *headers,
                                        NSData *body,
                                        double timeoutSec,
                                        NSHTTPURLResponse **httpRespOut,
                                        NSData **bodyOut) {
    if (!url) return -1;
    NSURLSessionConfiguration *cfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];
    cfg.timeoutIntervalForRequest = timeoutSec;
    cfg.timeoutIntervalForResource = timeoutSec;
    cfg.requestCachePolicy = NSURLRequestReloadIgnoringLocalCacheData;
    cfg.URLCache = nil;
    cfg.HTTPCookieStorage = nil;
    HKNoRedirectDelegate *del = [[HKNoRedirectDelegate alloc] init];
    NSURLSession *sess = [NSURLSession sessionWithConfiguration:cfg delegate:del delegateQueue:nil];
    NSMutableURLRequest *req = [NSMutableURLRequest requestWithURL:url];
    req.HTTPMethod = @"POST";
    req.HTTPShouldHandleCookies = NO;
    if (body) req.HTTPBody = body;
    for (NSString *k in headers) {
        [req setValue:headers[k] forHTTPHeaderField:k];
    }

    __block int code = 0;
    __block NSHTTPURLResponse *capturedResp = nil;
    __block NSData *capturedData = nil;
    dispatch_semaphore_t sem = dispatch_semaphore_create(0);
    NSURLSessionDataTask *task = [sess dataTaskWithRequest:req completionHandler:^(NSData *data, NSURLResponse *resp, NSError *err) {
        if ([resp isKindOfClass:[NSHTTPURLResponse class]]) {
            capturedResp = (NSHTTPURLResponse *)resp;
            code = (int)capturedResp.statusCode;
            capturedData = data;
        } else if (err) {
            code = -((int)err.code);
        } else {
            code = -999;
        }
        dispatch_semaphore_signal(sem);
    }];
    [task resume];
    if (dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, (int64_t)((timeoutSec + 2.0) * NSEC_PER_SEC))) != 0) {
        [task cancel];
        code = -1001;
    }
    [sess invalidateAndCancel];
    if (httpRespOut) *httpRespOut = capturedResp;
    if (bodyOut) *bodyOut = capturedData;
    return code;
}

static NSURL *hakios_resolve_phase_b_auth_url(bool *outBagResolved) {
    if (outBagResolved) *outBagResolved = false;
    NSData *bagData = nil;
    int bagCode = http_req("GET",
                           @HAKIOS_PHASE_B_BAG_URL,
                           nil,
                           @{ @"Accept": @"application/xml", @"User-Agent": @HAKIOS_PHASE_B_UA },
                           nil,
                           6.0,
                           &bagData);
    if (bagCode == 200 && bagData.length > 0) {
        NSDictionary *bagDict = hakios_parse_xml_plist_dict(bagData);
        id urlBagObj = bagDict[@"urlBag"];
        if ([urlBagObj isKindOfClass:[NSDictionary class]]) {
            NSString *rawAuth = ((NSDictionary *)urlBagObj)[@"authenticateAccount"];
            if ([rawAuth isKindOfClass:[NSString class]] && rawAuth.length > 0) {
                NSURL *u = [NSURL URLWithString:rawAuth];
                if (hakios_is_valid_mzfinance_auth_url(u)) {
                    NSURLComponents *comps = [NSURLComponents componentsWithURL:u resolvingAgainstBaseURL:NO];
                    if (comps != nil) {
                        /* Preserve bag's validated authenticate path (without forcing an extra trailing slash that can trigger edge 403). */
                        if (comps.path.length == 0) {
                            comps.path = @"/WebObjects/MZFinance.woa/wa/authenticate";
                        }
                        if (comps.query.length == 0) {
                            comps.query = @"guid=" HAKIOS_PHASE_B_GUID;
                        }
                        NSURL *norm = comps.URL;
                        if (hakios_is_valid_mzfinance_auth_url(norm)) {
                            if (outBagResolved) *outBagResolved = true;
                            return norm;
                        }
                    }
                }
            }
        }
    }
    return [NSURL URLWithString:@HAKIOS_PHASE_B_DEFAULT_URL];
}

static NSDictionary *hakios_run_phase_b_mzfinance_auth(const char *appleIdCStr,
                                                       const char *passwordCStr,
                                                       const char *authCodeCStr,
                                                       id activeItunesAccount,
                                                       bool *outSucceeded) {
    if (outSucceeded) *outSucceeded = false;
    NSMutableDictionary *rep = [NSMutableDictionary dictionary];
    double t0 = mono_sec();

    static bool s_phase_b_already_ran = false;
    if (s_phase_b_already_ran) {
        rep[@"attempted"] = @NO;
        rep[@"ok"] = @NO;
        rep[@"skip_reason"] = @"already_ran_oneshot";
        rep[@"elapsed_sec"] = @(mono_sec() - t0);
        return rep;
    }
    if (!appleIdCStr || !appleIdCStr[0] || !passwordCStr || !passwordCStr[0] || activeItunesAccount == nil) {
        rep[@"attempted"] = @NO;
        rep[@"ok"] = @NO;
        rep[@"skip_reason"] = @"missing_creds_or_account";
        rep[@"elapsed_sec"] = @(mono_sec() - t0);
        return rep;
    }
    s_phase_b_already_ran = true;
    rep[@"attempted"] = @YES;

    bool bagResolved = false;
    int lastStatus = 0;
    int redirects = 0;
    unsigned long sigBytes = 0;
    unsigned long respBytes = 0;
    bool plistParsed = false;
    bool has2faHint = false;
    bool hasPwToken = false;
    unsigned long pwTokenLen = 0;
    bool hasDsid = false;
    unsigned long setCookieCount = 0;
    bool hasMz0 = false, hasMzs = false, hasItspod = false;
    bool tokenPersisted = false;
    bool tokenReadbackMatch = false;
    unsigned long cookiesStored = 0;
    bool lockWritten = false;
    NSString *finalHost = @"";
    NSString *appleTk = @"(absent)";
    NSString *storefrontHdr = @"";
    NSString *podHdr = @"";
    NSString *failureType = @"";
    NSString *customerMsgKind = @"none";
    NSString *abortReason = @"";

    @autoreleasepool {
        NSURL *currentURL = hakios_resolve_phase_b_auth_url(&bagResolved);
        NSString *emailStr = [NSString stringWithUTF8String:appleIdCStr];
        NSString *passStr = [NSString stringWithUTF8String:passwordCStr];
        NSString *codeStr = (authCodeCStr && authCodeCStr[0]) ? [NSString stringWithUTF8String:authCodeCStr] : @"";
        NSString *acctSfReq = @"";
        if ([activeItunesAccount respondsToSelector:sel_registerName("ams_storefront")]) {
            id rawSf = ((id (*)(id, SEL))objc_msgSend)(activeItunesAccount, sel_registerName("ams_storefront"));
            if ([rawSf isKindOfClass:[NSString class]]) {
                NSString *cleanSf = hakios_sanitize_header_token((NSString *)rawSf, 24);
                if ([cleanSf hasSuffix:@",29"]) {
                    cleanSf = [[cleanSf substringToIndex:cleanSf.length - 3] stringByAppendingString:@",42"];
                }
                acctSfReq = cleanSf;
            }
        }
        NSString *knownPod = @"";
        NSMutableDictionary<NSString *, NSHTTPCookie *> *cookieMap = [NSMutableDictionary dictionary];
        if (currentURL != nil) {
            NSArray<NSHTTPCookie *> *seedCookies = [[NSHTTPCookieStorage sharedHTTPCookieStorage] cookiesForURL:currentURL];
            for (NSHTTPCookie *ck in seedCookies) {
                if ([ck.name isEqualToString:@"itspod"] && ck.value.length > 0 && ck.value.length <= 6) {
                    knownPod = hakios_sanitize_header_token(ck.value, 6);
                }
            }
            if (knownPod.length == 0 && [activeItunesAccount respondsToSelector:sel_registerName("ams_cookiesForURL:")]) {
                id acctCks = ((id (*)(id, SEL, id))objc_msgSend)(activeItunesAccount, sel_registerName("ams_cookiesForURL:"), currentURL);
                if ([acctCks isKindOfClass:[NSArray class]]) {
                    for (NSHTTPCookie *ck in (NSArray *)acctCks) {
                        if ([ck isKindOfClass:[NSHTTPCookie class]] && [ck.name isEqualToString:@"itspod"] && ck.value.length > 0 && ck.value.length <= 6) {
                            knownPod = hakios_sanitize_header_token(ck.value, 6);
                        }
                    }
                }
            }
        }

        if (!currentURL || !emailStr.length || !passStr.length) {
            abortReason = @"invalid_start_params";
        } else {
            NSMutableData *mutBody = nil;
            @autoreleasepool {
                NSString *combinedPass = codeStr.length > 0 ? [passStr stringByAppendingString:codeStr] : passStr;
                NSDictionary *payload = @{
                    @"appleId": emailStr,
                    @"attempt": @"1",
                    @"guid": @HAKIOS_PHASE_B_GUID,
                    @"password": combinedPass,
                    @"rmp": @"0",
                    @"why": @"signIn",
                };
                NSData *plistData = [NSPropertyListSerialization dataWithPropertyList:payload
                                                                               format:NSPropertyListXMLFormat_v1_0
                                                                              options:0
                                                                                error:NULL];
                if (plistData.length > 0) {
                    mutBody = [plistData mutableCopy];
                }
            }
            NSData *finalRespData = nil;

            if (!mutBody || mutBody.length == 0) {
                abortReason = @"plist_serialize_failed";
            } else {
                bool edge403Retried = false;
                for (int hop = 0; hop <= HAKIOS_PHASE_B_MAX_REDIRECTS; hop++) {
                    finalHost = hakios_sanitize_header_token(currentURL.host ?: @"", 64);

                    /* Obtain fresh single-use SAP v200 action signature from local sapd /sign. */
                    NSData *sigData = nil;
                    int sigHttp = http_req("POST",
                                           @"http://127.0.0.1:8099/sign",
                                           @"application/octet-stream",
                                           nil,
                                           mutBody,
                                           10.0,
                                           &sigData);
                    if (sigHttp != 200 || sigData.length == 0) {
                        abortReason = [NSString stringWithFormat:@"sapd_sign_http_%d", sigHttp];
                        break;
                    }
                    sigBytes = (unsigned long)sigData.length;
                    NSString *sigB64 = [sigData base64EncodedStringWithOptions:0];

                    NSMutableDictionary<NSString *, NSString *> *hdrs = [NSMutableDictionary dictionary];
                    hdrs[@"User-Agent"] = @HAKIOS_PHASE_B_UA;
                    hdrs[@"Content-Type"] = @"application/x-www-form-urlencoded";
                    hdrs[@"Accept"] = @"*/*";
                    hdrs[@"Accept-Language"] = @"en-US,en;q=0.9";
                    if (acctSfReq.length > 0) {
                        hdrs[@"X-Apple-Store-Front"] = acctSfReq;
                    }
                    if (sigB64.length > 0) {
                        hdrs[@"X-Apple-ActionSignature"] = sigB64;
                    }
                    if (cookieMap.count > 0) {
                        NSDictionary<NSString *, NSString *> *ckHdrs =
                            [NSHTTPCookie requestHeaderFieldsWithCookies:[cookieMap allValues]];
                        if ([ckHdrs[@"Cookie"] length] > 0) {
                            hdrs[@"Cookie"] = ckHdrs[@"Cookie"];
                        }
                    }

                    NSHTTPURLResponse *httpResp = nil;
                    NSData *respData = nil;
                    lastStatus = hakios_http_post_no_redirect(currentURL, hdrs, mutBody, 20.0, &httpResp, &respData);
                    finalRespData = respData;
                    respBytes = (unsigned long)respData.length;

                    if (httpResp != nil) {
                        NSDictionary *rh = httpResp.allHeaderFields;
                        NSArray<NSHTTPCookie *> *hopCookies =
                            [NSHTTPCookie cookiesWithResponseHeaderFields:rh forURL:currentURL];
                        for (NSHTTPCookie *ck in hopCookies) {
                            NSString *ckKey = [NSString stringWithFormat:@"%@|%@|%@",
                                               ck.name ?: @"", ck.domain ?: @"", ck.path ?: @"/"];
                            cookieMap[ckKey] = ck;
                        }
                        NSString *tkH = hakios_http_header_ci(rh, @"apple-tk");
                        if (tkH.length > 0) appleTk = hakios_sanitize_header_token(tkH, 16);
                        NSString *sfH = hakios_http_header_ci(rh, @"x-set-apple-store-front");
                        if (sfH.length > 0) storefrontHdr = hakios_sanitize_header_token(sfH, 24);
                        NSString *podH = hakios_http_header_ci(rh, @"pod");
                        if (podH.length > 0) podHdr = hakios_sanitize_header_token(podH, 12);
                    }

                    if (lastStatus == 301 || lastStatus == 302 || lastStatus == 307 || lastStatus == 308) {
                        if (hop >= HAKIOS_PHASE_B_MAX_REDIRECTS) {
                            abortReason = @"too_many_redirects";
                            break;
                        }
                        NSString *loc = httpResp ? hakios_http_header_ci(httpResp.allHeaderFields, @"location") : nil;
                        NSURL *nextURL = (loc.length > 0) ? [NSURL URLWithString:loc relativeToURL:currentURL].absoluteURL : nil;
                        if (!hakios_is_valid_mzfinance_auth_url(nextURL)) {
                            abortReason = @"invalid_redirect_target";
                            break;
                        }
                        redirects++;
                        currentURL = nextURL;
                        continue;
                    }
                    /* Mirror ipatool retryableAuthenticationError: ONLY retry once on transient non-plist
                     * edge HTML 403/5xx (using pod-prefixed host or alternate slash); NEVER retry -5000 / 2FA / plist errors. */
                    if (!edge403Retried && (lastStatus == 403 || (lastStatus >= 500 && lastStatus < 600)) &&
                        hakios_parse_xml_plist_dict(respData) == nil &&
                        hop < HAKIOS_PHASE_B_MAX_REDIRECTS) {
                        NSURLComponents *alt = [NSURLComponents componentsWithURL:currentURL resolvingAgainstBaseURL:NO];
                        if (alt != nil) {
                            if (knownPod.length > 0 && [alt.host.lowercaseString isEqualToString:@"buy.itunes.apple.com"]) {
                                alt.host = [NSString stringWithFormat:@"p%@-buy.itunes.apple.com", knownPod];
                            } else if ([alt.path hasSuffix:@"/"]) {
                                alt.path = @"/WebObjects/MZFinance.woa/wa/authenticate";
                            } else {
                                alt.path = @"/WebObjects/MZFinance.woa/wa/authenticate/";
                            }
                            NSURL *altURL = alt.URL;
                            if (hakios_is_valid_mzfinance_auth_url(altURL)) {
                                edge403Retried = true;
                                sleep(3);
                                currentURL = altURL;
                                continue;
                            }
                        }
                    }
                    /* Strict 1-shot: never retry any credential error (-5000 / 2FA / 4xx). */
                    break;
                }
                /* Scrub serialized XML body containing plaintext password immediately after HTTP completes. */
                secure_zero(mutBody.mutableBytes, mutBody.length);
            }

            setCookieCount = (unsigned long)cookieMap.count;
            for (NSHTTPCookie *ck in [cookieMap allValues]) {
                NSString *nm = ck.name ?: @"";
                if ([nm isEqualToString:@"mz_at0"] || [nm hasPrefix:@"mz_at0-"]) hasMz0 = true;
                if ([nm isEqualToString:@"mz_at_ssl"] || [nm hasPrefix:@"mz_at_ssl-"]) hasMzs = true;
                if ([nm isEqualToString:@"itspod"]) hasItspod = true;
            }

            NSDictionary *respDict = hakios_parse_xml_plist_dict(finalRespData);
            if (respDict != nil) {
                plistParsed = true;
                failureType = hakios_sanitize_failure_type(respDict[@"failureType"]);
                NSString *rawMsg = [respDict[@"customerMessage"] isKindOfClass:[NSString class]]
                    ? (NSString *)respDict[@"customerMessage"] : nil;
                customerMsgKind = hakios_classify_customer_msg(rawMsg, failureType, &has2faHint);
                NSString *pwToken = [respDict[@"passwordToken"] isKindOfClass:[NSString class]]
                    ? (NSString *)respDict[@"passwordToken"] : nil;
                id dsidObj = respDict[@"dsPersonId"];
                hasDsid = (dsidObj != nil && [[dsidObj description] length] > 0);
                hasPwToken = (pwToken.length > 0);
                pwTokenLen = (unsigned long)pwToken.length;

                bool gotTradeToken = (lastStatus == 200 && hasPwToken && failureType.length == 0 && !has2faHint);
                if (gotTradeToken) {
                    hakios_trade_persist_result_t pr;
                    bool persistedAll = hakios_persist_trade_credentials(
                        pwToken, [cookieMap allValues], storefrontHdr, activeItunesAccount, &pr);
                    tokenPersisted = pr.token_persisted_ok;
                    tokenReadbackMatch = pr.token_readback_match_ok;
                    cookiesStored = pr.jar_cookies_stored_count;
                    lockWritten = (pr.persist_lock_ok || pr.tmp_lock_ok);
                    if (persistedAll) {
                        if (outSucceeded) *outSucceeded = true;
                    } else if (abortReason.length == 0) {
                        abortReason = tokenPersisted ? @"lock_write_failed" : @"keychain_persist_failed";
                    }
                }
            }
        }
    }

    double dt = mono_sec() - t0;
    bool ok = (outSucceeded != NULL && *outSucceeded);
    rep[@"ok"] = @(ok);
    rep[@"bag_resolved"] = @(bagResolved);
    rep[@"http_status"] = @(lastStatus);
    rep[@"redirects"] = @(redirects);
    rep[@"final_host"] = finalHost;
    rep[@"sig_bytes"] = @(sigBytes);
    rep[@"resp_bytes"] = @(respBytes);
    rep[@"plist_parsed"] = @(plistParsed);
    rep[@"apple_tk"] = appleTk;
    rep[@"storefront_hdr"] = storefrontHdr;
    rep[@"pod_hdr"] = podHdr;
    rep[@"failure_type"] = failureType;
    rep[@"customer_msg_kind"] = customerMsgKind;
    rep[@"has_2fa_hint"] = @(has2faHint);
    rep[@"pw_token_present"] = @(hasPwToken);
    rep[@"pw_token_len"] = @(pwTokenLen);
    rep[@"has_dsid"] = @(hasDsid);
    rep[@"set_cookie_count"] = @(setCookieCount);
    rep[@"has_mz_at0"] = @(hasMz0);
    rep[@"has_mz_at_ssl"] = @(hasMzs);
    rep[@"has_itspod"] = @(hasItspod);
    rep[@"token_persisted_ok"] = @(tokenPersisted);
    rep[@"token_readback_match_ok"] = @(tokenReadbackMatch);
    rep[@"cookies_stored_count"] = @(cookiesStored);
    rep[@"lock_written"] = @(lockWritten);
    if (abortReason.length > 0) rep[@"abort_reason"] = abortReason;
    rep[@"elapsed_sec"] = @(dt);

    say("Step 7 Phase B (MZFinance authenticate 1-shot): ok=%d bag=%d http=%d redir=%d host=%s sig=%luB resp=%luB plist=%d apple_tk=%s fail=%s msg_kind=%s 2fa=%d has_tok=%d tok_len=%lu has_dsid=%d ck=%lu(mz0=%d,mzs=%d,pod=%d) persisted=%d rb_match=%d lock=%d abort=%s (t=%.1fs)",
        ok ? 1 : 0, bagResolved ? 1 : 0, lastStatus, redirects, finalHost.UTF8String,
        sigBytes, respBytes, plistParsed ? 1 : 0, appleTk.UTF8String,
        failureType.length ? failureType.UTF8String : "none",
        customerMsgKind.UTF8String, has2faHint ? 1 : 0, hasPwToken ? 1 : 0, pwTokenLen,
        hasDsid ? 1 : 0, setCookieCount, hasMz0 ? 1 : 0, hasMzs ? 1 : 0, hasItspod ? 1 : 0,
        tokenPersisted ? 1 : 0, tokenReadbackMatch ? 1 : 0, lockWritten ? 1 : 0,
        abortReason.length ? abortReason.UTF8String : "none", dt);
    return rep;
}

static NSMutableDictionary *hakios_make_free_buy_rep(const char *adam,
                                                     const char *phaseTag,
                                                     const hakios_free_buy_result_t *fbRes) {
    NSMutableDictionary *fbRep = [NSMutableDictionary dictionary];
    fbRep[@"adam_id"] = [NSString stringWithUTF8String:adam];
    fbRep[@"phase"] = [NSString stringWithUTF8String:phaseTag];
    fbRep[@"attempted"] = @YES;
    fbRep[@"ok"] = @(fbRes->ok != 0);
    fbRep[@"timed_out"] = @(fbRes->timed_out != 0);
    fbRep[@"http_reached"] = @(fbRes->http_reached != 0);
    fbRep[@"saw_song_list"] = @(fbRes->saw_song_list != 0);
    fbRep[@"saw_download_url"] = @(fbRes->saw_download_url != 0);
    fbRep[@"saw_sinf"] = @(fbRes->saw_sinf != 0);
    fbRep[@"saw_keybag"] = @(fbRes->saw_keybag != 0);
    fbRep[@"ipa_downloaded"] = @(fbRes->ipa_downloaded != 0);
    fbRep[@"ipa_bytes"] = @(fbRes->ipa_bytes);
    fbRep[@"sinf_written"] = @(fbRes->sinf_written != 0);
    fbRep[@"manifest_written"] = @(fbRes->manifest_written != 0);
    if (fbRes->bundle_id[0] != '\0') {
        fbRep[@"bundle_id"] = [NSString stringWithUTF8String:fbRes->bundle_id];
    }
    fbRep[@"auth_callbacks"] = @(fbRes->auth_callbacks);
    fbRep[@"dialog_callbacks"] = @(fbRes->dialog_callbacks);
    fbRep[@"err_domain"] = [NSString stringWithUTF8String:fbRes->err_domain];
    fbRep[@"err_code"] = @(fbRes->err_code);
    fbRep[@"elapsed_sec"] = @(fbRes->elapsed_sec);
    return fbRep;
}

/* ---------- r658: Step 6b (AMSSyncPasswordSettingsTask) & Step 8 (Native appstored -> installd E2E) ---------- */

static int hakios_read_macho_cryptid(const char *path) {
    if (!path || !path[0]) return -1;
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    uint8_t hdr[32];
    if (read(fd, hdr, sizeof(hdr)) != (ssize_t)sizeof(hdr)) {
        close(fd);
        return -1;
    }
    uint32_t magic = 0;
    memcpy(&magic, hdr, 4);
    off_t sliceOff = 0;
    if (magic == FAT_CIGAM || magic == FAT_MAGIC) {
        uint32_t nfat = 0;
        memcpy(&nfat, hdr + 4, 4);
        if (magic == FAT_CIGAM) nfat = __builtin_bswap32(nfat);
        if (nfat > 16) nfat = 16;
        for (uint32_t i = 0; i < nfat; i++) {
            struct fat_arch fa;
            if (pread(fd, &fa, sizeof(fa), (off_t)(8 + i * sizeof(fa))) != (ssize_t)sizeof(fa)) break;
            uint32_t ct = (magic == FAT_CIGAM) ? __builtin_bswap32((uint32_t)fa.cputype) : (uint32_t)fa.cputype;
            uint32_t off = (magic == FAT_CIGAM) ? __builtin_bswap32(fa.offset) : fa.offset;
            if (ct == CPU_TYPE_ARM64) {
                sliceOff = (off_t)off;
                break;
            }
        }
    }
    struct mach_header_64 mh;
    if (pread(fd, &mh, sizeof(mh), sliceOff) != (ssize_t)sizeof(mh) || mh.magic != MH_MAGIC_64) {
        close(fd);
        return -1;
    }
    off_t lcOff = sliceOff + (off_t)sizeof(mh);
    int foundCryptId = 0;
    for (uint32_t i = 0; i < mh.ncmds && i < 256; i++) {
        struct load_command lc;
        if (pread(fd, &lc, sizeof(lc), lcOff) != (ssize_t)sizeof(lc) || lc.cmdsize < sizeof(lc)) break;
        if (lc.cmd == LC_ENCRYPTION_INFO_64 && lc.cmdsize >= sizeof(struct encryption_info_command_64)) {
            struct encryption_info_command_64 ei;
            if (pread(fd, &ei, sizeof(ei), lcOff) == (ssize_t)sizeof(ei)) {
                foundCryptId = (int)ei.cryptid;
                break;
            }
        }
        lcOff += (off_t)lc.cmdsize;
    }
    close(fd);
    return foundCryptId;
}

static NSDictionary *hakios_run_sync_pw_settings(id activeItunes) {
    NSMutableDictionary *rep = [NSMutableDictionary dictionary];
    rep[@"attempted"] = @NO;
    rep[@"ok"] = @NO;
    rep[@"free_setting"] = @(2); /* 2 = Never (disable free-download password prompt) */
    rep[@"paid_setting"] = @(1); /* 1 = Always */
    if (!activeItunes) {
        rep[@"skip_reason"] = @"no_active_itunes_account";
        return rep;
    }
    Class taskCls = objc_getClass("AMSSyncPasswordSettingsTask");
    Class bagCls = objc_getClass("AMSBag");
    if (!taskCls || !bagCls) {
        rep[@"skip_reason"] = @"class_missing";
        return rep;
    }
    id bag = nil;
    if ([bagCls respondsToSelector:sel_registerName("bagForProfile:profileVersion:")]) {
        bag = ((id (*)(id, SEL, id, id))objc_msgSend)((id)bagCls,
            sel_registerName("bagForProfile:profileVersion:"), @"Accounts", @"1");
    }
    if (!bag) {
        rep[@"skip_reason"] = @"bag_missing";
        return rep;
    }
    SEL initSel = sel_registerName("initWithAccount:freeSetting:paidSetting:delegate:bag:");
    if (![taskCls instancesRespondToSelector:initSel]) {
        rep[@"skip_reason"] = @"selector_missing";
        return rep;
    }
    rep[@"attempted"] = @YES;
    typedef id (*pw_init_t)(__attribute__((ns_consumed)) id, SEL, id, NSUInteger, NSUInteger, id, id)
        __attribute__((ns_returns_retained));
    id task = ((pw_init_t)objc_msgSend)([taskCls alloc], initSel, activeItunes, (NSUInteger)2, (NSUInteger)1, nil, bag);
    if (!task || ![task respondsToSelector:sel_registerName("performSync")]) {
        rep[@"skip_reason"] = @"performSync_missing";
        return rep;
    }
    id promise = ((id (*)(id, SEL))objc_msgSend)(task, sel_registerName("performSync"));
    if (!promise || ![promise respondsToSelector:sel_registerName("addFinishBlock:")]) {
        rep[@"skip_reason"] = @"no_promise";
        return rep;
    }
    dispatch_semaphore_t sem = dispatch_semaphore_create(0);
    __block id resObj = nil;
    __block NSError *resErr = nil;
    void (^finBlk)(id, NSError *) = ^(id obj, NSError *err) {
        resObj = obj;
        resErr = err;
        dispatch_semaphore_signal(sem);
    };
    ((void (*)(id, SEL, id))objc_msgSend)(promise, sel_registerName("addFinishBlock:"), finBlk);
    bool timedOut = (dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 15LL * NSEC_PER_SEC)) != 0);
    bool ok = (!timedOut && resObj != nil && resErr == nil);
    rep[@"ok"] = @(ok);
    rep[@"timed_out"] = @(timedOut);
    if (resObj) rep[@"result_class"] = NSStringFromClass([resObj class]) ?: @"?";
    if (resErr) {
        rep[@"err_domain"] = resErr.domain ?: @"?";
        rep[@"err_code"] = @((long)resErr.code);
        rep[@"err_desc"] = resErr.localizedDescription ?: @"";
    }
    say("Step 6b (AMSSyncPasswordSettingsTask free=never): ok=%d timed_out=%d res=%s err=%s:%ld",
        ok ? 1 : 0, timedOut ? 1 : 0,
        resObj ? (NSStringFromClass([resObj class]).UTF8String ?: "?") : "nil",
        resErr ? (resErr.domain.UTF8String ?: "?") : "none",
        resErr ? (long)resErr.code : 0L);
    return rep;
}

static bool hakios_cancel_ix_coordinator(NSString *bundleID) {
    (void)dlopen("/System/Library/PrivateFrameworks/InstallCoordination.framework/InstallCoordination", RTLD_LAZY);
    Class ixCls = objc_getClass("IXAppInstallCoordinator");
    if (!ixCls || !bundleID.length) return false;
    NSError *reasonErr = [NSError errorWithDomain:@"com.hakios.e2e" code:1 userInfo:@{
        NSLocalizedDescriptionKey: @"prioritize native E2E download"
    }];
    SEL c1 = sel_registerName("cancelCoordinatorForAppWithBundleID:withReason:client:error:");
    if ([ixCls respondsToSelector:c1]) {
        NSError *outErr = nil;
        BOOL ok = ((BOOL (*)(id, SEL, id, id, NSUInteger, NSError * __autoreleasing *))objc_msgSend)(
            (id)ixCls, c1, bundleID, reasonErr, (NSUInteger)1, &outErr);
        say("Step 8 pre: cancelCoordinator(%s) ok=%d err=%s:%ld",
            bundleID.UTF8String, ok ? 1 : 0,
            outErr ? (outErr.domain.UTF8String ?: "?") : "none",
            outErr ? (long)outErr.code : 0L);
        return ok ? true : false;
    }
    SEL c2 = sel_registerName("cancelCoordinatorsForAppWithBundleID:completion:");
    if ([ixCls respondsToSelector:c2]) {
        dispatch_semaphore_t sem = dispatch_semaphore_create(0);
        __block NSError *outErr = nil;
        void (^cb)(NSError *) = ^(NSError *err) {
            outErr = err;
            dispatch_semaphore_signal(sem);
        };
        ((void (*)(id, SEL, id, id))objc_msgSend)((id)ixCls, c2, bundleID, cb);
        (void)dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 5LL * NSEC_PER_SEC));
        say("Step 8 pre: cancelCoordinators(%s) err=%s:%ld",
            bundleID.UTF8String,
            outErr ? (outErr.domain.UTF8String ?: "?") : "none",
            outErr ? (long)outErr.code : 0L);
        return outErr == nil;
    }
    return false;
}

static NSDictionary *hakios_run_native_installd_e2e(const char *adamCStr, const char *bidCStr, id activeItunes) {
    double t0 = mono_sec();
    NSMutableDictionary *rep = [NSMutableDictionary dictionary];
    NSString *adamStr = [NSString stringWithUTF8String:adamCStr ?: ""];
    NSString *targetBid = [NSString stringWithUTF8String:bidCStr ?: ""];
    rep[@"adam_id"] = adamStr;
    rep[@"bundle_id"] = targetBid;
    rep[@"attempted"] = @YES;
    rep[@"ok"] = @NO;

    Class wsCls = objc_getClass("LSApplicationWorkspace");
    Class proxyCls = objc_getClass("LSApplicationProxy");
    id ws = (wsCls && [wsCls respondsToSelector:sel_registerName("defaultWorkspace")])
        ? ((id (*)(id, SEL))objc_msgSend)((id)wsCls, sel_registerName("defaultWorkspace"))
        : nil;
    bool preInstalled = false;
    if (ws && [ws respondsToSelector:sel_registerName("applicationIsInstalled:")]) {
        preInstalled = ((BOOL (*)(id, SEL, id))objc_msgSend)(ws, sel_registerName("applicationIsInstalled:"), targetBid) ? true : false;
    }
    rep[@"pre_installed"] = @(preInstalled);
    say("Step 8 (Native appstored -> installd E2E): adam=%s bid=%s pre_installed=%d",
        adamCStr, bidCStr, preInstalled ? 1 : 0);

    /* Clear any stalled 989MB TikTok download so 13.6MB TestFlight gets full Wi-Fi bandwidth. */
    rep[@"tiktok_cancel_ok"] = @(hakios_cancel_ix_coordinator(@"com.zhiliaoapp.musically"));

    /* Load AppStoreDaemon.framework and construct native ASDPurchase (identical to App Store cloud tap). */
    (void)dlopen("/System/Library/PrivateFrameworks/AppStoreDaemon.framework/AppStoreDaemon", RTLD_LAZY);
    Class pmCls = objc_getClass("ASDPurchaseManager");
    Class pCls = objc_getClass("ASDPurchase");
    if (!pmCls || !pCls) {
        rep[@"fail_reason"] = @"AppStoreDaemon_classes_missing";
        say("Step 8: FAIL AppStoreDaemon classes missing (pm=%d p=%d)", pmCls != Nil, pCls != Nil);
        return rep;
    }
    id pm = nil;
    if ([pmCls respondsToSelector:sel_registerName("sharedManager")]) {
        pm = ((id (*)(id, SEL))objc_msgSend)((id)pmCls, sel_registerName("sharedManager"));
    } else if ([pmCls respondsToSelector:sel_registerName("sharedInstance")]) {
        pm = ((id (*)(id, SEL))objc_msgSend)((id)pmCls, sel_registerName("sharedInstance"));
    }
    id purchase = [[pCls alloc] init];
    if (!pm || !purchase) {
        rep[@"fail_reason"] = @"ASDPurchaseManager_or_ASDPurchase_nil";
        return rep;
    }

    long long adamLL = strtoll(adamCStr, NULL, 10);
    if ([purchase respondsToSelector:sel_registerName("setItemID:")]) {
        ((void (*)(id, SEL, id))objc_msgSend)(purchase, sel_registerName("setItemID:"), @(adamLL));
    }
    if ([purchase respondsToSelector:sel_registerName("setBundleID:")]) {
        ((void (*)(id, SEL, id))objc_msgSend)(purchase, sel_registerName("setBundleID:"), targetBid);
    }
    if ([purchase respondsToSelector:sel_registerName("setItemName:")]) {
        ((void (*)(id, SEL, id))objc_msgSend)(purchase, sel_registerName("setItemName:"), @"TestFlight");
    }
    if ([purchase respondsToSelector:sel_registerName("setIsRedownload:")]) {
        ((void (*)(id, SEL, BOOL))objc_msgSend)(purchase, sel_registerName("setIsRedownload:"), YES);
    }
    if ([purchase respondsToSelector:sel_registerName("setCreatesJobs:")]) {
        ((void (*)(id, SEL, BOOL))objc_msgSend)(purchase, sel_registerName("setCreatesJobs:"), YES);
    }
    if ([purchase respondsToSelector:sel_registerName("setShouldCancelForInstalledBundleItems:")]) {
        ((void (*)(id, SEL, BOOL))objc_msgSend)(purchase, sel_registerName("setShouldCancelForInstalledBundleItems:"), NO);
    }
    if ([purchase respondsToSelector:sel_registerName("setDisplaysOnLockScreen:")]) {
        ((void (*)(id, SEL, BOOL))objc_msgSend)(purchase, sel_registerName("setDisplaysOnLockScreen:"), NO);
    }
    if ([purchase respondsToSelector:sel_registerName("setBuyParameters:")]) {
        NSString *bp = [NSString stringWithFormat:@"productType=C&price=0&salableAdamId=%lld&pricingParameters=STDQ&pg=default", adamLL];
        ((void (*)(id, SEL, id))objc_msgSend)(purchase, sel_registerName("setBuyParameters:"), bp);
    }
    if (activeItunes && [activeItunes respondsToSelector:sel_registerName("ams_DSID")] &&
        [purchase respondsToSelector:sel_registerName("setAccountIdentifier:")]) {
        id dsidObj = ((id (*)(id, SEL))objc_msgSend)(activeItunes, sel_registerName("ams_DSID"));
        if ([dsidObj isKindOfClass:[NSNumber class]]) {
            ((void (*)(id, SEL, id))objc_msgSend)(purchase, sel_registerName("setAccountIdentifier:"), dsidObj);
        }
    }

    dispatch_semaphore_t pSem = dispatch_semaphore_create(0);
    __block id pResp = nil;
    __block NSError *pErr = nil;
    bool dispatched = false;
    const char *usedSel = "none";
    void (^respHandler)(id, NSError *) = ^(id resp, NSError *err) {
        pResp = resp;
        pErr = err;
        dispatch_semaphore_signal(pSem);
    };
    if ([pm respondsToSelector:sel_registerName("processPurchase:withResponseHandler:")]) {
        usedSel = "processPurchase:withResponseHandler:";
        ((void (*)(id, SEL, id, id))objc_msgSend)(pm, sel_registerName("processPurchase:withResponseHandler:"), purchase, respHandler);
        dispatched = true;
    } else if ([pm respondsToSelector:sel_registerName("processPurchases:withResponseHandler:")]) {
        usedSel = "processPurchases:withResponseHandler:";
        ((void (*)(id, SEL, id, id))objc_msgSend)(pm, sel_registerName("processPurchases:withResponseHandler:"), @[purchase], respHandler);
        dispatched = true;
    } else if ([pm respondsToSelector:sel_registerName("processPurchase:completionBlock:")]) {
        usedSel = "processPurchase:completionBlock:";
        ((void (*)(id, SEL, id, id))objc_msgSend)(pm, sel_registerName("processPurchase:completionBlock:"), purchase, respHandler);
        dispatched = true;
    }
    rep[@"asd_selector"] = [NSString stringWithUTF8String:usedSel];
    if (!dispatched) {
        rep[@"fail_reason"] = @"no_processPurchase_selector";
        say("Step 8: FAIL no processPurchase selector on ASDPurchaseManager");
        return rep;
    }

    bool pTimedOut = (dispatch_semaphore_wait(pSem, dispatch_time(DISPATCH_TIME_NOW, 35LL * NSEC_PER_SEC)) != 0);
    bool pOk = (!pTimedOut && pErr == nil && pResp != nil);
    rep[@"purchase_dispatched"] = @YES;
    rep[@"purchase_timed_out"] = @(pTimedOut);
    rep[@"purchase_ok"] = @(pOk);
    if (pResp) rep[@"purchase_resp_class"] = NSStringFromClass([pResp class]) ?: @"?";
    if (pErr) {
        rep[@"purchase_err_domain"] = pErr.domain ?: @"?";
        rep[@"purchase_err_code"] = @((long)pErr.code);
        rep[@"purchase_err_desc"] = pErr.localizedDescription ?: @"";
    }
    say("Step 8: ASDPurchaseManager(%s) ok=%d timed_out=%d resp=%s err=%s:%ld",
        usedSel, pOk ? 1 : 0, pTimedOut ? 1 : 0,
        pResp ? (NSStringFromClass([pResp class]).UTF8String ?: "?") : "nil",
        pErr ? (pErr.domain.UTF8String ?: "?") : "none",
        pErr ? (long)pErr.code : 0L);

    /* Poll up to 90s for real non-placeholder installation via native installd H0-H3 -> performInstallation. */
    bool installed = false;
    NSString *bundlePath = @"";
    NSString *appType = @"";
    NSString *execName = @"TestFlight";
    bool trollMarker = false;
    bool itunesMeta = false;
    int nativeCryptId = -1;
    NSFileManager *fm = [NSFileManager defaultManager];

    for (int waitIdx = 0; waitIdx < 45 && elapsed_sec() < 220.0; waitIdx++) {
        sleep(2);
        if (!ws || !proxyCls) continue;
        BOOL isInst = [ws respondsToSelector:sel_registerName("applicationIsInstalled:")]
            ? ((BOOL (*)(id, SEL, id))objc_msgSend)(ws, sel_registerName("applicationIsInstalled:"), targetBid)
            : NO;
        if (!isInst) continue;
        id proxy = [proxyCls respondsToSelector:sel_registerName("applicationProxyForIdentifier:")]
            ? ((id (*)(id, SEL, id))objc_msgSend)((id)proxyCls, sel_registerName("applicationProxyForIdentifier:"), targetBid)
            : nil;
        if (!proxy) continue;
        BOOL isPh = [proxy respondsToSelector:sel_registerName("isPlaceholder")]
            ? ((BOOL (*)(id, SEL))objc_msgSend)(proxy, sel_registerName("isPlaceholder"))
            : NO;
        NSURL *bURL = [proxy respondsToSelector:sel_registerName("bundleURL")]
            ? ((NSURL *(*)(id, SEL))objc_msgSend)(proxy, sel_registerName("bundleURL"))
            : nil;
        NSString *bPath = bURL.path ?: @"";
        if (isPh || bPath.length == 0) {
            if ((waitIdx % 5) == 0) {
                say("Step 8: polling (%ds) bid=%s installed=%d placeholder=%d path=%.80s",
                    (waitIdx + 1) * 2, bidCStr, isInst ? 1 : 0, isPh ? 1 : 0, bPath.UTF8String ?: "");
            }
            continue;
        }
        NSDictionary *infoPlist = [NSDictionary dictionaryWithContentsOfFile:
            [bPath stringByAppendingPathComponent:@"Info.plist"]];
        NSString *cfExec = [infoPlist[@"CFBundleExecutable"] isKindOfClass:[NSString class]]
            ? infoPlist[@"CFBundleExecutable"] : @"TestFlight";
        NSString *execPath = [bPath stringByAppendingPathComponent:cfExec];
        if (![fm fileExistsAtPath:execPath]) {
            continue;
        }
        installed = true;
        bundlePath = bPath;
        execName = cfExec;
        if ([proxy respondsToSelector:sel_registerName("applicationType")]) {
            id tObj = ((id (*)(id, SEL))objc_msgSend)(proxy, sel_registerName("applicationType"));
            if ([tObj isKindOfClass:[NSString class]]) appType = (NSString *)tObj;
        }
        NSString *parentDir = [bPath stringByDeletingLastPathComponent];
        trollMarker = [fm fileExistsAtPath:[parentDir stringByAppendingPathComponent:@"_TrollStore"]] ? true : false;
        itunesMeta = [fm fileExistsAtPath:[parentDir stringByAppendingPathComponent:@"iTunesMetadata.plist"]] ? true : false;
        nativeCryptId = hakios_read_macho_cryptid(execPath.UTF8String);
        break;
    }

    rep[@"installed"] = @(installed);
    rep[@"bundle_path"] = bundlePath;
    rep[@"app_type"] = appType;
    rep[@"exec_name"] = execName;
    rep[@"has_trollstore_marker"] = @(trollMarker);
    rep[@"has_itunes_metadata"] = @(itunesMeta);
    rep[@"native_cryptid"] = @(nativeCryptId);

    int launchRc = -999, pidStart = -1, pidEnd = -1;
    bool survived = false;
    if (installed) {
        NSDictionary *lrep = smoke_launch_app(targetBid, execName.UTF8String ?: "TestFlight", 5);
        rep[@"launch"] = lrep;
        launchRc = [lrep[@"launch_rc"] intValue];
        pidStart = [lrep[@"pid_start"] intValue];
        pidEnd = [lrep[@"pid_end"] intValue];
        survived = [lrep[@"survived"] boolValue];
    }
    bool e2eOk = (installed && !trollMarker && nativeCryptId == 0 && survived);
    rep[@"ok"] = @(e2eOk);
    rep[@"elapsed_sec"] = @(mono_sec() - t0);
    say("STEP8_NATIVE_E2E: bid=%s pre_inst=%d purchase_ok=%d installed=%d app_type=%s troll_marker=%d itunes_meta=%d cryptid=%d launch_rc=%d pid=%d->%d survived=%d ok=%d elapsed=%.1fs",
        bidCStr, preInstalled ? 1 : 0, pOk ? 1 : 0, installed ? 1 : 0,
        appType.UTF8String ?: "?", trollMarker ? 1 : 0, itunesMeta ? 1 : 0, nativeCryptId,
        launchRc, pidStart, pidEnd, survived ? 1 : 0, e2eOk ? 1 : 0, mono_sec() - t0);
    return rep;
}

int main(int argc, char **argv) {
    g_start_mono = mono_sec();

    /* Lightweight standalone PID survival check for rc.jobs Phase A IPA launch verification. */
    if (argc >= 3 && strcmp(argv[1], "--verify-pid") == 0) {
        const char *comm = argv[2];
        int waitSec = (argc >= 4) ? atoi(argv[3]) : 4;
        if (waitSec < 1) waitSec = 1;
        if (waitSec > 15) waitSec = 15;
        init_udp_sink();
        pid_t pidStart = -1, pidEnd = -1;
        for (int i = 0; i < waitSec; i++) {
            sleep(1);
            pid_t p = find_pid_by_comm(comm);
            if (pidStart <= 0 && p > 0) pidStart = p;
            pidEnd = p;
        }
        bool survived = (pidStart > 0 && pidEnd == pidStart);
        say("pid_verify(comm=%s wait=%ds): pid_start=%d pid_end=%d survived=%d",
            comm, waitSec, (int)pidStart, (int)pidEnd, survived ? 1 : 0);
        if (g_udp_fd >= 0) close(g_udp_fd);
        return survived ? 0 : 1;
    }

    /* Root-level redacted verification of B10 persistent SC Info.sidb (exists/perms/size/magic4 only). */
    if (argc >= 2 && strcmp(argv[1], "--verify-scinfo") == 0) {
        init_udp_sink();
        const char *dirPath = "/private/var/sapd-home/sc-info";
        const char *sidbPath = "/private/var/sapd-home/sc-info/SC Info.sidb";
        struct stat dst, fst;
        unsigned int dirMode = 0, fileMode = 0;
        int dirExists = (lstat(dirPath, &dst) == 0 && S_ISDIR(dst.st_mode)) ? 1 : 0;
        if (dirExists) dirMode = (unsigned int)(dst.st_mode & 0777);
        int sidbExists = (lstat(sidbPath, &fst) == 0 && S_ISREG(fst.st_mode)) ? 1 : 0;
        long long sidbSize = sidbExists ? (long long)fst.st_size : 0;
        char magic4[16] = "none";
        if (sidbExists) {
            fileMode = (unsigned int)(fst.st_mode & 0777);
            int fd = open(sidbPath, O_RDONLY | O_NOFOLLOW);
            if (fd >= 0) {
                uint8_t hdr[4] = {0};
                ssize_t nr = read(fd, hdr, sizeof(hdr));
                close(fd);
                if (nr == 4) {
                    snprintf(magic4, sizeof(magic4), "%02x%02x%02x%02x", hdr[0], hdr[1], hdr[2], hdr[3]);
                }
            }
        }
        say("scinfo_verify: dir_exists=%d dir_mode=%04o sidb_exists=%d sidb_mode=%04o size=%lld magic4=%s",
            dirExists, dirMode, sidbExists, fileMode, sidbSize, magic4);
        if (g_udp_fd >= 0) close(g_udp_fd);
        return 0;
    }

    /* Parse args: prefer --token-file (0400 root) so init.c never echoes HARNESS_TOKEN to console. */
    char hostBuf[256] = "http://192.168.5.5:18120";
    char tokenFileBuf[256] = "/redwood/etc/harness.key";
    char tokenHexBuf[128] = {0};
    char freeBuyAdams[HAKIOS_MAX_FREE_BUY_IDS][20];
    memset(freeBuyAdams, 0, sizeof(freeBuyAdams));
    int freeBuyCount = 0;
    char nativeE2EAdam[24] = {0};
    char nativeE2EBid[128] = {0};
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--host") == 0 && i + 1 < argc) {
            snprintf(hostBuf, sizeof(hostBuf), "%s", argv[++i]);
        } else if (strcmp(argv[i], "--token-file") == 0 && i + 1 < argc) {
            snprintf(tokenFileBuf, sizeof(tokenFileBuf), "%s", argv[++i]);
        } else if (strcmp(argv[i], "--token") == 0 && i + 1 < argc) {
            char *argp = argv[++i];
            snprintf(tokenHexBuf, sizeof(tokenHexBuf), "%s", argp);
            secure_zero(argp, strlen(argp));
        } else if (strcmp(argv[i], "--native-install-e2e") == 0 && i + 1 < argc) {
            const char *spec = argv[++i];
            const char *comma = strchr(spec, ',');
            if (comma && comma > spec && comma[1] != '\0') {
                size_t alen = (size_t)(comma - spec);
                if (alen < sizeof(nativeE2EAdam)) {
                    memcpy(nativeE2EAdam, spec, alen);
                    nativeE2EAdam[alen] = '\0';
                    snprintf(nativeE2EBid, sizeof(nativeE2EBid), "%s", comma + 1);
                }
            }
        } else if (strcmp(argv[i], "--test-free-buy") == 0 && i + 1 < argc) {
            const char *cand = argv[++i];
            freeBuyCount = hakios_parse_free_buy_list(cand, freeBuyAdams, HAKIOS_MAX_FREE_BUY_IDS);
            /* r655: prioritize lightweight TestFlight (899247664, 13.6 MB) first so boot self-check finishes fast. */
            for (int k = 1; k < freeBuyCount; k++) {
                if (strcmp(freeBuyAdams[k], "899247664") == 0) {
                    char tmpId[20];
                    memcpy(tmpId, freeBuyAdams[0], sizeof(tmpId));
                    memcpy(freeBuyAdams[0], freeBuyAdams[k], sizeof(tmpId));
                    memcpy(freeBuyAdams[k], tmpId, sizeof(tmpId));
                    break;
                }
            }
        }
    }
    if (tokenHexBuf[0] == '\0' && tokenFileBuf[0] != '\0') {
        (void)read_token_file(tokenFileBuf, tokenHexBuf, sizeof(tokenHexBuf));
    }

    /* 1. Drop to uid=501 / gid=501 (mobile) AFTER reading root-only harness.key and BEFORE touching
     *    Foundation/ObjC/Accounts/Keychain so all XPC, Accounts3.sqlite, and Keychain contexts match
     *    Preferences & AppStore. */
    int setgid_rc = 0, setuid_rc = 0;
    if (getuid() == 0) {
        setgid_rc = setgid(501);
        setuid_rc = setuid(501);
    }
    setenv("HOME", "/var/mobile", 1);
    setenv("CFFIXED_USER_HOME", "/var/mobile", 1);
    setenv("USER", "mobile", 1);
    setenv("TMPDIR", "/var/mobile/tmp", 1);

    @autoreleasepool {
        init_udp_sink();
        say("=== AUTH_AUTOVERIFY_BEGIN uid=%u euid=%u gid=%u setuid_rc=%d setgid_rc=%d home=%s host=%s ===",
            (unsigned)getuid(), (unsigned)geteuid(), (unsigned)getgid(),
            setuid_rc, setgid_rc, getenv("HOME") ?: "?", hostBuf);

        uint8_t masterKey[32];
        bool hasToken = hex_decode(tokenHexBuf, masterKey, sizeof(masterKey));
        NSString *tokenHeader = hasToken ? [NSString stringWithUTF8String:tokenHexBuf] : @"";
        secure_zero(tokenHexBuf, sizeof(tokenHexBuf));

        NSString *hostBase = [NSString stringWithUTF8String:hostBuf];
        if (!hasToken) {
            say("SKIP: missing or invalid 256-bit harness key; leaving desktop untouched");
            return 0;
        }

        /* 2. Preload all iOS 16.5 auth frameworks BEFORE dlopen("/redwood/m", RTLD_NOW)
         *    so /redwood/m constructors attach every hook synchronously with zero dyld race. */
        const char *fws[] = {
            "/System/Library/Frameworks/Accounts.framework/Accounts",
            "/System/Library/PrivateFrameworks/AuthKit.framework/AuthKit",
            "/System/Library/PrivateFrameworks/AppleMediaServices.framework/AppleMediaServices",
            "/System/Library/PrivateFrameworks/AppleAccount.framework/AppleAccount",
            "/System/Library/PrivateFrameworks/StoreServices.framework/StoreServices",
            "/System/Library/PrivateFrameworks/SpringBoardServices.framework/SpringBoardServices",
        };
        NSMutableDictionary *fwStatus = [NSMutableDictionary dictionary];
        void *akHandle = NULL;
        for (size_t i = 0; i < sizeof(fws) / sizeof(fws[0]); i++) {
            void *h = dlopen(fws[i], RTLD_NOW | RTLD_GLOBAL);
            fwStatus[[NSString stringWithUTF8String:fws[i]]] = @(h != NULL);
            if (strstr(fws[i], "AuthKit.framework") != NULL) akHandle = h;
        }
        void *mHandle = dlopen("/redwood/m", RTLD_NOW);
        say("preload: frameworks loaded, dlopen(/redwood/m)=%s", mHandle ? "OK" : "FAIL");

        /* 3. Wait for on-device sapd (:8099 & :6969) and Mach services (max 25s). */
        bool sapReady = false, aniReady = false;
        for (int i = 0; i < 25; i++) {
            NSData *d1 = nil, *d2 = nil;
            if (!sapReady) {
                int c1 = http_req("GET", @"http://127.0.0.1:8099/health", nil, nil, nil, 2.0, &d1);
                if (c1 == 200 && d1) {
                    NSString *s = [[NSString alloc] initWithData:d1 encoding:NSUTF8StringEncoding];
                    if ([s containsString:@"ready"]) sapReady = true;
                }
            }
            if (!aniReady) {
                int c2 = http_req("GET", @"http://127.0.0.1:6969/health", nil, nil, nil, 2.0, &d2);
                if (c2 == 200 && d2) {
                    NSString *s = [[NSString alloc] initWithData:d2 encoding:NSUTF8StringEncoding];
                    if ([s hasPrefix:@"ready:"]) aniReady = true;
                }
            }
            if (sapReady && aniReady) break;
            sleep(1);
        }
        bool akdMach = mach_service_reachable("com.apple.ak.auth.xpc");
        bool acctMach = mach_service_reachable("com.apple.accountsd.accountmanager");
        say("precheck: sap=%d anisette=%d akd_mach=%d accountsd_mach=%d (t=%.1fs)",
            sapReady, aniReady, akdMach, acctMach, elapsed_sec());

        /* 4. Claim encrypted one-shot task from host LAN harness server.
         *    When host runs --assets-only (/task/claim -> 410) AND --test-free-buy is active AND UFS already
         *    holds a persisted active iTunes account, run persisted-account verification without plaintext creds. */
        NSData *claimResp = nil;
        int claimCode = http_req("POST", [NSString stringWithFormat:@"%@/task/claim", hostBase],
                                 @"application/json", @{ @"X-Harness-Token": tokenHeader },
                                 [NSData data], 8.0, &claimResp);
        bool persistedOnlyMode = false;
        uint8_t *plainJson = NULL;
        size_t plainLen = 0;
        if (claimCode == 200 && claimResp.length > 0) {
            NSDictionary *env = [NSJSONSerialization JSONObjectWithData:claimResp options:0 error:nil];
            bool decOk = decrypt_claim_envelope(masterKey, env, &plainJson, &plainLen);
            secure_zero(masterKey, sizeof(masterKey));
            if (!decOk || !plainJson) {
                say("FATAL: claim envelope decrypt/MAC failed");
                post_report(hostBase, tokenHeader, @{
                    @"final": @YES,
                    @"overall": @"FAIL",
                    @"reason": @"claim_decrypt_failed",
                    @"uid": @((int)getuid()),
                });
                return 2;
            }
        } else if (claimCode == 410 && freeBuyCount > 0 && get_active_ams_itunes_account() != nil) {
            secure_zero(masterKey, sizeof(masterKey));
            persistedOnlyMode = true;
            say("INFO: host harness returned 410 (--assets-only) with persisted active iTunes account; running persisted-account free-buy + kbsync verification");
        } else {
            secure_zero(masterKey, sizeof(masterKey));
            say("SKIP: host harness claim http=%d (no active unattended session; exit 0)", claimCode);
            return 0;
        }

        NSMutableDictionary *report = [NSMutableDictionary dictionary];
        report[@"final"] = @YES;
        report[@"uid"] = @((int)getuid());
        report[@"gid"] = @((int)getgid());
        report[@"home"] = [NSString stringWithUTF8String:getenv("HOME") ?: ""];
        report[@"redwood_m_loaded"] = @(mHandle != NULL);
        report[@"frameworks"] = fwStatus;
        report[@"precheck"] = @{
            @"sap_ready": @(sapReady),
            @"anisette_ready": @(aniReady),
            @"akd_mach": @(akdMach),
            @"accountsd_mach": @(acctMach),
        };

        /* 5. Capture Pre-snapshot BEFORE authentication to prove state delta on persistent /var. */
        report[@"pre_snapshot"] = capture_state_snapshot("pre_login");
        say("pre_snapshot: ams_active=%d aa_primary=%d ss_active=%d sqlite_rows=%lu",
            [report[@"pre_snapshot"][@"ams_active_itunes_present"] intValue],
            [report[@"pre_snapshot"][@"aa_primary_apple_present"] intValue],
            [report[@"pre_snapshot"][@"ss_active_account_present"] intValue],
            (unsigned long)[report[@"pre_snapshot"][@"sqlite_accounts"] count]);

        /* 6. Step 1: Boot-settle 8s so early daemon auth bursts finish before GSA SRP,
         *    then genuine AuthKit GSA SRP inside isolated autoreleasepool.
         *    Strict retry whitelist: ONLY transient AKAuthenticationError -7005 (edge HTML/429),
         *    max 1 backoff retry after 8s; NEVER retry wrong password (-7006) or 2FA/interactive. */
        say("Step 1 settle wait 8s (letting boot-time daemon auth burst finish)...");
        sleep(8);

        NSDictionary *authResults = nil;
        NSError *akErr = nil;
        bool akTimedOut = false;
        int akAttempts = 0;
        bool akRetried7005 = false;
        NSString *maskedUser = @"(unknown)";
        /* In-memory session credential buffers retained ONLY if --test-free-buy is active for
         * conditional 1-shot Phase B; strictly zeroized with memset_s immediately after use or skip.
         * Optional encrypted trade_session JSON buffer (r648) is also strictly zeroized with memset_s
         * immediately after single-shot injection or skip. */
        char phaseBAppleId[256] = {0};
        char phaseBPassword[256] = {0};
        char phaseBAuthCode[32] = {0};
        uint8_t *tradeSessionBuf = NULL;
        size_t tradeSessionLen = 0;
        bool hasCreds = false;
        NSString *claimTargetAppleID = nil;
        if (!persistedOnlyMode && plainJson != NULL && plainLen > 0) {
        @autoreleasepool {
            NSData *ptData = [NSData dataWithBytesNoCopy:plainJson length:plainLen freeWhenDone:NO];
            NSDictionary *credDict = [NSJSONSerialization JSONObjectWithData:ptData options:0 error:nil];
            NSString *appleID = [credDict[@"apple_id"] isKindOfClass:[NSString class]] ? credDict[@"apple_id"] : nil;
            NSString *password = [credDict[@"password"] isKindOfClass:[NSString class]] ? credDict[@"password"] : nil;
            NSString *authCode = [credDict[@"auth_code"] isKindOfClass:[NSString class]] ? credDict[@"auth_code"] : nil;
            if (appleID.length > 0) {
                claimTargetAppleID = [appleID copy];
                report[@"account_switch"] = hakios_clean_switch_account_if_needed(appleID);
            }
            hasCreds = (appleID.length > 0 && password.length > 0);
            if (freeBuyCount > 0 && hasCreds) {
                const char *uCStr = appleID.UTF8String;
                const char *pCStr = password.UTF8String;
                if (uCStr && pCStr && strlen(uCStr) < sizeof(phaseBAppleId) && strlen(pCStr) < sizeof(phaseBPassword)) {
                    snprintf(phaseBAppleId, sizeof(phaseBAppleId), "%s", uCStr);
                    snprintf(phaseBPassword, sizeof(phaseBPassword), "%s", pCStr);
                }
                if (authCode.length > 0 && authCode.length < sizeof(phaseBAuthCode)) {
                    snprintf(phaseBAuthCode, sizeof(phaseBAuthCode), "%s", authCode.UTF8String ?: "");
                }
            }
            id tsObj = credDict[@"trade_session"];
            if ([tsObj isKindOfClass:[NSDictionary class]]) {
                NSData *tsData = [NSJSONSerialization dataWithJSONObject:tsObj options:0 error:NULL];
                if (tsData.length > 0 && tsData.length <= 32768) {
                    tradeSessionBuf = (uint8_t *)calloc(1, tsData.length + 1);
                    if (tradeSessionBuf) {
                        memcpy(tradeSessionBuf, tsData.bytes, tsData.length);
                        tradeSessionLen = tsData.length;
                    }
                }
            }
            /* Wipe raw plaintext C JSON immediately after extracting ObjC strings */
            secure_zero(plainJson, plainLen);
            free(plainJson);
            plainJson = NULL;

            maskedUser = appleID.length > 0 ? mask_email(appleID) : @"(persisted)";
            report[@"account_masked"] = maskedUser;

            Class akCtrlCls = objc_getClass("AKAppleIDAuthenticationController");
            Class akCtxCls = objc_getClass("AKAppleIDAuthenticationContext");
            if (akCtrlCls && akCtxCls && hasCreds) {
                for (int attempt = 1; attempt <= 2; attempt++) {
                    akAttempts = attempt;
                    authResults = nil;
                    akErr = nil;
                    akTimedOut = false;

                    id ctrl = [[akCtrlCls alloc] init];
                    id ctx = [[akCtxCls alloc] init];
                    if ([ctx respondsToSelector:sel_registerName("setUsername:")]) {
                        ((void (*)(id, SEL, id))objc_msgSend)(ctx, sel_registerName("setUsername:"), appleID);
                    }
                    if ([ctx respondsToSelector:sel_registerName("_setPassword:")]) {
                        ((void (*)(id, SEL, id))objc_msgSend)(ctx, sel_registerName("_setPassword:"), password);
                    } else if ([ctx respondsToSelector:sel_registerName("setPassword:")]) {
                        ((void (*)(id, SEL, id))objc_msgSend)(ctx, sel_registerName("setPassword:"), password);
                    }
                    if ([ctx respondsToSelector:sel_registerName("setIsUsernameEditable:")]) {
                        ((void (*)(id, SEL, BOOL))objc_msgSend)(ctx, sel_registerName("setIsUsernameEditable:"), NO);
                    }
                    if ([ctx respondsToSelector:sel_registerName("setShouldPreventInteractiveAuth:")]) {
                        ((void (*)(id, SEL, BOOL))objc_msgSend)(ctx, sel_registerName("setShouldPreventInteractiveAuth:"), YES);
                    }
                    if ([ctx respondsToSelector:sel_registerName("setShouldAllowAppleIDCreation:")]) {
                        ((void (*)(id, SEL, BOOL))objc_msgSend)(ctx, sel_registerName("setShouldAllowAppleIDCreation:"), NO);
                    }
                    if ([ctx respondsToSelector:sel_registerName("setShouldSkipSettingsLaunchAlert:")]) {
                        ((void (*)(id, SEL, BOOL))objc_msgSend)(ctx, sel_registerName("setShouldSkipSettingsLaunchAlert:"), YES);
                    }
                    if ([ctx respondsToSelector:sel_registerName("setShouldOfferSecurityUpgrade:")]) {
                        ((void (*)(id, SEL, BOOL))objc_msgSend)(ctx, sel_registerName("setShouldOfferSecurityUpgrade:"), NO);
                    }
                    if ([ctx respondsToSelector:sel_registerName("setIsEphemeral:")]) {
                        ((void (*)(id, SEL, BOOL))objc_msgSend)(ctx, sel_registerName("setIsEphemeral:"), NO);
                    }
                    /* AKAuthenticationTypeSilent (1) matches shouldPreventInteractiveAuth=YES:
                     * akd AKAuthenticationTrafficController::_shouldClearRequest clears authType==1
                     * immediately even if an unattended daemon prompt holds _authenticatingDaemons,
                     * while _isInteractiveAuthRequiredForContext still runs full one-shot SRP when
                     * _password is supplied and fails cleanly without hanging UI if 2FA is required. */
                    if ([ctx respondsToSelector:sel_registerName("setAuthenticationType:")]) {
                        ((void (*)(id, SEL, NSUInteger))objc_msgSend)(ctx, sel_registerName("setAuthenticationType:"), 1);
                    }
                    if ([ctx respondsToSelector:sel_registerName("setServiceType:")]) {
                        ((void (*)(id, SEL, NSInteger))objc_msgSend)(ctx, sel_registerName("setServiceType:"), 0);
                    }

                    say("Step 1 (AuthKit GSA SRP attempt %d): authenticating %s (non-interactive one-shot)...",
                        attempt, maskedUser.UTF8String);
                    HKAsyncResultBox *akBox = [[HKAsyncResultBox alloc] init];
                    void (^cb)(NSDictionary *, NSError *) = ^(NSDictionary *res, NSError *err) {
                        [akBox finishWithObject:res error:err];
                    };
                    ((void (*)(id, SEL, id, id))objc_msgSend)(ctrl, sel_registerName("authenticateWithContext:completion:"), ctx, cb);
                    if (![akBox waitWithRunLoopSeconds:45.0]) {
                        akTimedOut = true;
                    } else {
                        id obj = [akBox objectResult];
                        if ([obj isKindOfClass:[NSDictionary class]]) authResults = (NSDictionary *)obj;
                        akErr = [akBox errorResult];
                    }

                    bool okNow = (!akTimedOut && akErr == nil && authResults.count > 0);
                    if (okNow) break;

                    /* Strict whitelist: ONLY retry once on transient AKAuthenticationError -7005. */
                    bool isTransient7005 = (!akTimedOut && akErr != nil &&
                                            [akErr.domain isEqualToString:@"AKAuthenticationError"] &&
                                            akErr.code == -7005);
                    if (attempt == 1 && isTransient7005) {
                        akRetried7005 = true;
                        say("Step 1 attempt 1 hit transient AKAuthenticationError:-7005; backing off 8s for single retry (2/2)...");
                        sleep(8);
                        continue;
                    }
                    break;
                }
            } else if (!hasCreds) {
                say("Step 1 skipped (trade_session-only claim, reusing persisted UFS account)");
            } else {
                akErr = [NSError errorWithDomain:@"HKAutoVerify" code:-10 userInfo:@{ NSLocalizedDescriptionKey: @"missing AuthKit classes or credentials" }];
            }
        }
        } else {
            report[@"account_masked"] = @"(persisted)";
        }
        if (plainJson) {
            secure_zero(plainJson, plainLen);
            free(plainJson);
            plainJson = NULL;
        }

        bool gsaOk = (!akTimedOut && akErr == nil && authResults.count > 0);
        NSMutableDictionary *gsaRep = [NSMutableDictionary dictionary];
        gsaRep[@"ok"] = @(gsaOk);
        gsaRep[@"skipped_no_creds"] = @(!hasCreds);
        gsaRep[@"timed_out"] = @(akTimedOut);
        gsaRep[@"attempts"] = @(akAttempts);
        gsaRep[@"retried_transient_7005"] = @(akRetried7005);
        gsaRep[@"elapsed_sec"] = @(elapsed_sec());
        if (akErr) {
            gsaRep[@"error_domain"] = akErr.domain ?: @"";
            gsaRep[@"error_code"] = @((long)akErr.code);
            gsaRep[@"error_desc"] = akErr.localizedDescription ?: @"";
        }
        NSString *gsaDsidFallback = nil;
        if (authResults) {
            NSString *kDsid = resolve_nsstring_sym(akHandle, "AKAuthenticationDSIDKey", @"AKDSID");
            NSString *kAltDsid = resolve_nsstring_sym(akHandle, "AKAuthenticationAlternateDSIDKey", @"AKAltDSID");
            NSString *kIdms = resolve_nsstring_sym(akHandle, "AKAuthenticationIDMSTokenKey", @"AKIDMSToken");
            NSString *kHsa2 = resolve_nsstring_sym(akHandle, "AKAuthenticationIsHSA2Key", @"AKIsHSA2");
            NSString *kSecLvl = resolve_nsstring_sym(akHandle, "AKAuthenticationSecurityLevelKey", @"AKSecurityLevel");
            gsaRep[@"result_keys"] = [[authResults allKeys] sortedArrayUsingSelector:@selector(compare:)];
            id dsid = authResults[kDsid];
            if (dsid) {
                gsaDsidFallback = [dsid isKindOfClass:[NSString class]] ? (NSString *)dsid : [dsid description];
            }
            id altDsid = authResults[kAltDsid];
            id idmsTokens = authResults[kIdms];
            gsaRep[@"dsid_present"] = @(dsid != nil);
            gsaRep[@"dsid_masked"] = mask_id(dsid);
            gsaRep[@"altdsid_present"] = @(altDsid != nil);
            gsaRep[@"is_hsa2"] = authResults[kHsa2] ?: @NO;
            gsaRep[@"security_level"] = authResults[kSecLvl] ?: @(-1);
            if ([idmsTokens isKindOfClass:[NSDictionary class]]) {
                gsaRep[@"idms_token_count"] = @([((NSDictionary *)idmsTokens) count]);
                gsaRep[@"idms_token_keys"] = [[((NSDictionary *)idmsTokens) allKeys] sortedArrayUsingSelector:@selector(compare:)];
            }
        }
        report[@"step1_gsa"] = gsaRep;
        say("Step 1 result: ok=%d timed_out=%d err=%s:%ld keys=%lu (t=%.1fs)",
            gsaOk, akTimedOut, akErr ? akErr.domain.UTF8String : "none",
            akErr ? (long)akErr.code : 0L, (unsigned long)authResults.count, elapsed_sec());

        bool appstoreOk = false;
        bool icloudOk = false;

        /* Circuit breaker: NEVER retry or run Phase B if Step 1 ran with creds and failed / hit 2FA / lockout.
         * When claim was trade_session-only (hasCreds==false), preserve tradeSessionBuf for Step 4b against UFS account! */
        if (!gsaOk) {
            secure_zero(phaseBPassword, sizeof(phaseBPassword));
            secure_zero(phaseBAppleId, sizeof(phaseBAppleId));
            secure_zero(phaseBAuthCode, sizeof(phaseBAuthCode));
            if (hasCreds && tradeSessionBuf) {
                secure_zero(tradeSessionBuf, tradeSessionLen);
                free(tradeSessionBuf);
                tradeSessionBuf = NULL;
                tradeSessionLen = 0;
            }
        }
        if (gsaOk) {
            /* 7. Step 2: Genuine App Store sign-in via AMSAuthenticateTask(initialAuthenticationResults). */
            NSMutableDictionary *amsRep = [NSMutableDictionary dictionary];
            Class optsCls = objc_getClass("AMSAuthenticateOptions");
            Class taskCls = objc_getClass("AMSAuthenticateTask");
            if (optsCls && taskCls) {
                id opts = [[optsCls alloc] init];
                /* AMSAuthenticationTypeSilentPreferred (0) avoids SilentOnly rejection while initialAuthenticationResults prevents UI prompts. */
                if ([opts respondsToSelector:sel_registerName("setAuthenticationType:")]) {
                    ((void (*)(id, SEL, NSUInteger))objc_msgSend)(opts, sel_registerName("setAuthenticationType:"), 0);
                }
                if ([opts respondsToSelector:sel_registerName("setCanMakeAccountActive:")]) {
                    ((void (*)(id, SEL, BOOL))objc_msgSend)(opts, sel_registerName("setCanMakeAccountActive:"), YES);
                }
                if ([opts respondsToSelector:sel_registerName("setAllowServerDialogs:")]) {
                    ((void (*)(id, SEL, BOOL))objc_msgSend)(opts, sel_registerName("setAllowServerDialogs:"), NO);
                }
                if ([opts respondsToSelector:sel_registerName("setEphemeral:")]) {
                    ((void (*)(id, SEL, BOOL))objc_msgSend)(opts, sel_registerName("setEphemeral:"), NO);
                }
                if ([opts respondsToSelector:sel_registerName("setEnableAccountCreation:")]) {
                    ((void (*)(id, SEL, BOOL))objc_msgSend)(opts, sel_registerName("setEnableAccountCreation:"), NO);
                }
                if ([opts respondsToSelector:sel_registerName("setAllowSecondaryCredentialSource:")]) {
                    ((void (*)(id, SEL, BOOL))objc_msgSend)(opts, sel_registerName("setAllowSecondaryCredentialSource:"), NO);
                }
                typedef id (*ams_init_auth_t)(__attribute__((ns_consumed)) id, SEL, id, id) __attribute__((ns_returns_retained));
                id task = ((ams_init_auth_t)objc_msgSend)(
                    [taskCls alloc], sel_registerName("initWithAuthenticationResults:options:"), authResults, opts);
                say("Step 2 (AMSAuthenticateTask App Store): starting performAuthentication...");
                id promise = task ? ((id (*)(id, SEL))objc_msgSend)(task, sel_registerName("performAuthentication")) : nil;

                id amsRes = nil;
                NSError *amsErr = nil;
                bool amsTimedOut = false;
                if (promise && [promise respondsToSelector:sel_registerName("addFinishBlock:")]) {
                    HKAsyncResultBox *amsBox = [[HKAsyncResultBox alloc] init];
                    void (^fin)(id, NSError *) = ^(id r, NSError *e) {
                        [amsBox finishWithObject:r error:e];
                    };
                    ((void (*)(id, SEL, id))objc_msgSend)(promise, sel_registerName("addFinishBlock:"), fin);
                    if (![amsBox waitWithRunLoopSeconds:30.0]) {
                        amsTimedOut = true;
                    } else {
                        amsRes = [amsBox objectResult];
                        amsErr = [amsBox errorResult];
                    }
                } else {
                    amsErr = [NSError errorWithDomain:@"HKAutoVerify" code:-20 userInfo:@{ NSLocalizedDescriptionKey: @"AMS promise missing" }];
                }

                id amsAcct = (amsRes && [amsRes respondsToSelector:sel_registerName("account")]) ?
                    ((id (*)(id, SEL))objc_msgSend)(amsRes, sel_registerName("account")) : nil;
                id srvResp = (amsRes && [amsRes respondsToSelector:sel_registerName("serverResponse")]) ?
                    ((id (*)(id, SEL))objc_msgSend)(amsRes, sel_registerName("serverResponse")) : nil;
                appstoreOk = (!amsTimedOut && amsErr == nil && amsAcct != nil);

                amsRep[@"ok"] = @(appstoreOk);
                amsRep[@"timed_out"] = @(amsTimedOut);
                amsRep[@"elapsed_sec"] = @(elapsed_sec());
                if (amsErr) {
                    amsRep[@"error_domain"] = amsErr.domain ?: @"";
                    amsRep[@"error_code"] = @((long)amsErr.code);
                    amsRep[@"error_desc"] = amsErr.localizedDescription ?: @"";
                }
                if (amsAcct) amsRep[@"account"] = describe_acaccount(amsAcct);
                if ([srvResp isKindOfClass:[NSDictionary class]]) {
                    amsRep[@"server_response_keys"] = [[((NSDictionary *)srvResp) allKeys] sortedArrayUsingSelector:@selector(compare:)];
                    amsRep[@"server_response_key_count"] = @([((NSDictionary *)srvResp) count]);
                }
                say("Step 2 result: ok=%d timed_out=%d err=%s:%ld acct=%d srv_keys=%d (t=%.1fs)",
                    appstoreOk, amsTimedOut, amsErr ? amsErr.domain.UTF8String : "none",
                    amsErr ? (long)amsErr.code : 0L, amsAcct != nil,
                    [amsRep[@"server_response_key_count"] intValue], elapsed_sec());
            } else {
                amsRep[@"ok"] = @NO;
                amsRep[@"error_desc"] = @"AMSAuthenticateTask class missing";
            }
            report[@"step2_appstore"] = amsRep;

            /* 8. Step 3: Genuine iCloud sign-in via AASignInFlowController. */
            NSMutableDictionary *aaRep = [NSMutableDictionary dictionary];
            Class flowCls = objc_getClass("AASignInFlowController");
            if (flowCls) {
                id flow = [[flowCls alloc] init];
                HKAutoSignInDelegate *del = [[HKAutoSignInDelegate alloc] init];
                if ([flow respondsToSelector:sel_registerName("setDelegate:")]) {
                    ((void (*)(id, SEL, id))objc_msgSend)(flow, sel_registerName("setDelegate:"), del);
                }
                if ([flow respondsToSelector:sel_registerName("setShouldAutomaticallySaveSignInResults:")]) {
                    ((void (*)(id, SEL, BOOL))objc_msgSend)(flow, sel_registerName("setShouldAutomaticallySaveSignInResults:"), YES);
                }
                if ([flow respondsToSelector:sel_registerName("setIgnoreLockAssertErrors:")]) {
                    ((void (*)(id, SEL, BOOL))objc_msgSend)(flow, sel_registerName("setIgnoreLockAssertErrors:"), YES);
                }
                say("Step 3 (AASignInFlowController iCloud): starting signInWithIDMSAuthenticationResults...");
                BOOL flowSuccess = NO;
                NSError *flowErr = nil;
                bool flowTimedOut = false;
                HKAsyncResultBox *aaBox = [[HKAsyncResultBox alloc] init];
                void (^cb)(BOOL, NSError *) = ^(BOOL ok, NSError *err) {
                    [aaBox finishWithBool:ok error:err];
                };
                ((void (*)(id, SEL, id, id))objc_msgSend)(
                    flow, sel_registerName("signInWithIDMSAuthenticationResults:completion:"), authResults, cb);
                if (![aaBox waitWithRunLoopSeconds:35.0]) {
                    flowTimedOut = true;
                } else {
                    flowSuccess = [aaBox boolResult];
                    flowErr = [aaBox errorResult];
                }
                icloudOk = (!flowTimedOut && flowSuccess && flowErr == nil);
                aaRep[@"ok"] = @(icloudOk);
                aaRep[@"flow_success"] = @(flowSuccess);
                aaRep[@"timed_out"] = @(flowTimedOut);
                aaRep[@"elapsed_sec"] = @(elapsed_sec());
                aaRep[@"delegate_events"] = [del copyEvents];
                if (flowErr) {
                    aaRep[@"error_domain"] = flowErr.domain ?: @"";
                    aaRep[@"error_code"] = @((long)flowErr.code);
                    aaRep[@"error_desc"] = flowErr.localizedDescription ?: @"";
                }
                say("Step 3 result: ok=%d flow_success=%d timed_out=%d err=%s:%ld (t=%.1fs)",
                    icloudOk, (int)flowSuccess, flowTimedOut,
                    flowErr ? flowErr.domain.UTF8String : "none",
                    flowErr ? (long)flowErr.code : 0L, elapsed_sec());
            } else {
                aaRep[@"ok"] = @NO;
                aaRep[@"error_desc"] = @"AASignInFlowController class missing";
            }
            report[@"step3_icloud"] = aaRep;
        }

        /* Release authResults before post-snapshot & foreground smoke */
        authResults = nil;

        /* 9. Step 4: Independent Post-snapshot & persistence verification */
        sleep(2);
        NSDictionary *postSnap = capture_state_snapshot("post_login");
        report[@"post_snapshot"] = postSnap;
        bool postAms = [postSnap[@"ams_active_itunes_present"] boolValue];
        bool postAa = [postSnap[@"aa_primary_apple_present"] boolValue];
        bool postSs = [postSnap[@"ss_active_account_present"] boolValue];
        say("post_snapshot: ams_active=%d aa_primary=%d ss_active=%d sqlite_rows=%lu (t=%.1fs)",
            postAms, postAa, postSs, (unsigned long)[postSnap[@"sqlite_accounts"] count], elapsed_sec());

        /* 9b. Step 4b (r648 Option 1): If the encrypted one-shot claim included a trade_session
         *     (password_token + commercial cookies), inject it BEFORE Step 5 AppStore launch & Step 7
         *     so Keychain + ACAccount cookies + 7-day anti-downgrade lock protect both AppStore/appstored
         *     and Step 7 free-buy probes. Immediately memset_s & free tradeSessionBuf right after! */
        bool tradeSessionAppliedOk = false;
        if (tradeSessionBuf != NULL && tradeSessionLen > 0) {
            id activeItunesForTs = postAms ? get_active_ams_itunes_account() : nil;
            NSString *activeUser = (activeItunesForTs != nil && [activeItunesForTs respondsToSelector:sel_registerName("username")])
                ? ((id (*)(id, SEL))objc_msgSend)(activeItunesForTs, sel_registerName("username"))
                : nil;
            bool acctMismatch = (claimTargetAppleID.length > 0 &&
                                 (![activeUser isKindOfClass:[NSString class]] ||
                                  [activeUser caseInsensitiveCompare:claimTargetAppleID] != NSOrderedSame));
            if (acctMismatch) {
                say("Step 4b SKIP: account_mismatch (active=%s target=%s) -> refusing cross-account trade_session write",
                    activeUser.length > 0 ? mask_email(activeUser).UTF8String : "(nil)",
                    mask_email(claimTargetAppleID).UTF8String ?: "?");
                report[@"step4b_trade_session"] = @{
                    @"attempted": @NO,
                    @"ok": @NO,
                    @"skip_reason": @"account_mismatch",
                };
            } else {
                report[@"step4b_trade_session"] = hakios_apply_trade_session_json(
                    tradeSessionBuf, tradeSessionLen, activeItunesForTs, &tradeSessionAppliedOk);
            }
            secure_zero(tradeSessionBuf, tradeSessionLen);
            free(tradeSessionBuf);
            tradeSessionBuf = NULL;
            tradeSessionLen = 0;
            if (tradeSessionAppliedOk) {
                /* Trade session already active: erase Phase B credentials immediately so zero redundant 2FA prompt. */
                secure_zero(phaseBPassword, sizeof(phaseBPassword));
                secure_zero(phaseBAppleId, sizeof(phaseBAppleId));
                sleep(1);
            }
        }

        /* 10. Step 5: Foreground App smoke verification (Preferences 5s, AppStore 8s) BEFORE Step 6's
         * ~19s /kbsync Unicorn run so the display stays freshly active and awake. */
        NSMutableDictionary *smokeRep = [NSMutableDictionary dictionary];
        if (elapsed_sec() < 165.0) {
            smokeRep[@"preferences"] = smoke_launch_app(@"com.apple.Preferences", "Preferences", 5);
        }
        if (elapsed_sec() < 175.0) {
            smokeRep[@"appstore"] = smoke_launch_app(@"com.apple.AppStore", "AppStore", 8);
        }
        report[@"step5_foreground_smoke"] = smokeRep;

        /* 11. Step 6 (Phase B Route 1 L3): Verify on-device Unicorn StoreAgent /kbsync (196B, magic 00040003). */
        NSDictionary *kbsyncRep = probe_sapd_kbsync(gsaDsidFallback);
        gsaDsidFallback = nil;
        report[@"step6_kbsync"] = kbsyncRep;
        bool kbsyncOk = [kbsyncRep[@"ok"] boolValue];

        /* 11b. Step 6b (r658 Target 2): Try AMSSyncPasswordSettingsTask(free=never) via persisted account. */
        if (postAms && elapsed_sec() < 150.0) {
            report[@"step6b_sync_pw_settings"] = hakios_run_sync_pw_settings(get_active_ams_itunes_account());
        }

        /* 12. Step 7 (optional --test-free-buy <id1[,id2,...]>): Two-phase zero-waste verification (r647).
         *     Phase A: zero-2FA probe on first adamId; if it yields songList+URL, skip Phase B and erase
         *     in-memory password immediately.
         *     Phase B: ONLY if Phase A did not yield songList+URL, execute strict 1-shot ipatool-wire
         *     MZFinance.woa/wa/authenticate, immediately memset_s password buffers, and on success re-run
         *     all adamIds with the trade-grade Keychain token + cookies + trade-tok lock. */
        int freeBuyOkCount = 0;
        if (freeBuyCount > 0) {
            NSMutableArray *allFbReps = [NSMutableArray array];
            double perProbeTimeout = (freeBuyCount > 1) ? 40.0 : 45.0;

            if (!postAms) {
                secure_zero(phaseBPassword, sizeof(phaseBPassword));
                secure_zero(phaseBAppleId, sizeof(phaseBAppleId));
                for (int idx = 0; idx < freeBuyCount; idx++) {
                    const char *adam = freeBuyAdams[idx];
                    [allFbReps addObject:@{
                        @"adam_id": [NSString stringWithUTF8String:adam],
                        @"phase": @"A",
                        @"attempted": @NO,
                        @"skip_reason": @"no_active_itunes_account",
                    }];
                    say("Step 7[%d/%d] (free-buy adamId=%s): SKIP (no active iTunes account)",
                        idx + 1, freeBuyCount, adam);
                }
                report[@"step7_phase_b"] = @{ @"attempted": @NO, @"skip_reason": @"no_active_itunes_account" };
            } else if (elapsed_sec() >= 185.0) {
                secure_zero(phaseBPassword, sizeof(phaseBPassword));
                secure_zero(phaseBAppleId, sizeof(phaseBAppleId));
                for (int idx = 0; idx < freeBuyCount; idx++) {
                    const char *adam = freeBuyAdams[idx];
                    [allFbReps addObject:@{
                        @"adam_id": [NSString stringWithUTF8String:adam],
                        @"phase": @"A",
                        @"attempted": @NO,
                        @"skip_reason": @"time_budget_exceeded",
                    }];
                    say("Step 7[%d/%d] (free-buy adamId=%s): SKIP (elapsed=%.1fs >= 185s)",
                        idx + 1, freeBuyCount, adam, elapsed_sec());
                }
                report[@"step7_phase_b"] = @{ @"attempted": @NO, @"skip_reason": @"time_budget_exceeded" };
            } else if (tradeSessionAppliedOk) {
                /* Trade-grade session already injected in Step 4b: run all free-buy adamIds directly! */
                report[@"step7_phase_b"] = @{ @"attempted": @NO, @"skip_reason": @"trade_session_injected" };
                for (int idx = 0; idx < freeBuyCount; idx++) {
                    const char *adam = freeBuyAdams[idx];
                    if (idx > 0) sleep(1);
                    if (elapsed_sec() >= 195.0) {
                        [allFbReps addObject:@{
                            @"adam_id": [NSString stringWithUTF8String:adam],
                            @"phase": @"trade_injected",
                            @"attempted": @NO,
                            @"skip_reason": @"time_budget_exceeded",
                        }];
                        continue;
                    }
                    hakios_free_buy_result_t fbRes;
                    say("Step 7[TradeInjected %d/%d] (free-buy adamId=%s): starting AMSPurchaseTask (price=0, timeout=%.0fs)...",
                        idx + 1, freeBuyCount, adam, perProbeTimeout);
                    (void)hakios_run_free_buy_probe(adam, get_active_ams_itunes_account(), perProbeTimeout, &fbRes);
                    if (fbRes.ok != 0) freeBuyOkCount++;
                    [allFbReps addObject:hakios_make_free_buy_rep(adam, "trade_injected", &fbRes)];
                    say("Step 7[TradeInjected %d/%d] (free-buy adamId=%s): ok=%d timed_out=%d http=%d song=%d dl=%d sinf=%d kb=%d auth_cb=%d dlg_cb=%d err=%s:%ld (t=%.1fs)",
                        idx + 1, freeBuyCount, adam, fbRes.ok, fbRes.timed_out, fbRes.http_reached,
                        fbRes.saw_song_list, fbRes.saw_download_url, fbRes.saw_sinf, fbRes.saw_keybag,
                        fbRes.auth_callbacks, fbRes.dialog_callbacks,
                        fbRes.err_domain[0] ? fbRes.err_domain : "none", fbRes.err_code, fbRes.elapsed_sec);
                    if (freeBuyOkCount > 0) {
                        say("Step 7[TradeInjected]: first free-buy succeeded; stopping early to keep App Store responsive");
                        break;
                    }
                }
            } else {
                /* Phase A: run first adamId (owned baseline) with zero-2FA path. */
                const char *firstAdam = freeBuyAdams[0];
                id activeItunes = get_active_ams_itunes_account();
                hakios_free_buy_result_t phaseA0;
                say("Step 7[PhaseA 1/%d] (free-buy adamId=%s): starting AMSPurchaseTask (price=0, timeout=%.0fs)...",
                    freeBuyCount, firstAdam, perProbeTimeout);
                (void)hakios_run_free_buy_probe(firstAdam, activeItunes, perProbeTimeout, &phaseA0);
                NSMutableDictionary *phaseA0Rep = hakios_make_free_buy_rep(firstAdam, "A", &phaseA0);
                say("Step 7[PhaseA 1/%d] (free-buy adamId=%s): ok=%d timed_out=%d http=%d song=%d dl=%d sinf=%d kb=%d auth_cb=%d dlg_cb=%d err=%s:%ld (t=%.1fs)",
                    freeBuyCount, firstAdam, phaseA0.ok, phaseA0.timed_out, phaseA0.http_reached,
                    phaseA0.saw_song_list, phaseA0.saw_download_url, phaseA0.saw_sinf, phaseA0.saw_keybag,
                    phaseA0.auth_callbacks, phaseA0.dialog_callbacks,
                    phaseA0.err_domain[0] ? phaseA0.err_domain : "none", phaseA0.err_code, phaseA0.elapsed_sec);

                if (phaseA0.saw_song_list && phaseA0.saw_download_url) {
                    /* Phase A succeeded with zero 2FA! Immediately erase in-memory credentials & skip Phase B. */
                    secure_zero(phaseBPassword, sizeof(phaseBPassword));
                    secure_zero(phaseBAppleId, sizeof(phaseBAppleId));
                    report[@"step7_phase_b"] = @{ @"attempted": @NO, @"skip_reason": @"phase_a_already_succeeded" };
                    say("Step 7 Phase B: SKIP (Phase A already returned songList+URL with zero 2FA)");

                    freeBuyOkCount++;
                    [allFbReps addObject:phaseA0Rep];
                    say("Step 7[PhaseA]: first free-buy succeeded; stopping early to keep App Store responsive");
                } else {
                    /* Phase A did not yield songList+URL: archive Phase A first result and run 1-shot Phase B. */
                    report[@"step7_phase_a_first"] = phaseA0Rep;
                    bool phaseBOk = false;
                    if (phaseBAppleId[0] != '\0' && phaseBPassword[0] != '\0' && elapsed_sec() < 165.0) {
                        say("Step 7 Phase B: triggering strict 1-shot MZFinance.woa/wa/authenticate (guid=%s has_2fa_code=%d)...",
                            HAKIOS_PHASE_B_GUID, phaseBAuthCode[0] != '\0' ? 1 : 0);
                        report[@"step7_phase_b"] = hakios_run_phase_b_mzfinance_auth(
                            phaseBAppleId, phaseBPassword, phaseBAuthCode, activeItunes, &phaseBOk);
                    } else {
                        report[@"step7_phase_b"] = @{
                            @"attempted": @NO,
                            @"ok": @NO,
                            @"skip_reason": (phaseBPassword[0] == '\0') ? @"no_credentials" : @"time_budget_exceeded",
                        };
                    }
                    /* Unconditionally erase plaintext credentials from memory immediately after Phase B. */
                    secure_zero(phaseBPassword, sizeof(phaseBPassword));
                    secure_zero(phaseBAppleId, sizeof(phaseBAppleId));
                    secure_zero(phaseBAuthCode, sizeof(phaseBAuthCode));

                    if (phaseBOk) {
                        sleep(1);
                        for (int idx = 0; idx < freeBuyCount; idx++) {
                            const char *adam = freeBuyAdams[idx];
                            if (idx > 0) sleep(1);
                            if (elapsed_sec() >= 195.0) {
                                [allFbReps addObject:@{
                                    @"adam_id": [NSString stringWithUTF8String:adam],
                                    @"phase": @"B",
                                    @"attempted": @NO,
                                    @"skip_reason": @"time_budget_exceeded",
                                }];
                                continue;
                            }
                            hakios_free_buy_result_t fbRes;
                            say("Step 7[PhaseB %d/%d] (free-buy adamId=%s): starting AMSPurchaseTask (price=0, timeout=%.0fs)...",
                                idx + 1, freeBuyCount, adam, perProbeTimeout);
                            (void)hakios_run_free_buy_probe(adam, get_active_ams_itunes_account(), perProbeTimeout, &fbRes);
                            if (fbRes.ok != 0) freeBuyOkCount++;
                            [allFbReps addObject:hakios_make_free_buy_rep(adam, "B", &fbRes)];
                            say("Step 7[PhaseB %d/%d] (free-buy adamId=%s): ok=%d timed_out=%d http=%d song=%d dl=%d sinf=%d kb=%d auth_cb=%d dlg_cb=%d err=%s:%ld (t=%.1fs)",
                                idx + 1, freeBuyCount, adam, fbRes.ok, fbRes.timed_out, fbRes.http_reached,
                                fbRes.saw_song_list, fbRes.saw_download_url, fbRes.saw_sinf, fbRes.saw_keybag,
                                fbRes.auth_callbacks, fbRes.dialog_callbacks,
                                fbRes.err_domain[0] ? fbRes.err_domain : "none", fbRes.err_code, fbRes.elapsed_sec);
                            if (freeBuyOkCount > 0) {
                                say("Step 7[PhaseB]: first free-buy succeeded; stopping early to keep App Store responsive");
                                break;
                            }
                        }
                    } else {
                        /* Phase B failed / hit 2FA / rejected: never retry Phase B; keep Phase A result(s). */
                        [allFbReps addObject:phaseA0Rep];
                        for (int idx = 1; idx < freeBuyCount; idx++) {
                            const char *adam = freeBuyAdams[idx];
                            sleep(1);
                            if (elapsed_sec() >= 185.0) {
                                [allFbReps addObject:@{
                                    @"adam_id": [NSString stringWithUTF8String:adam],
                                    @"phase": @"A",
                                    @"attempted": @NO,
                                    @"skip_reason": @"time_budget_exceeded",
                                }];
                                continue;
                            }
                            hakios_free_buy_result_t fbRes;
                            say("Step 7[PhaseA %d/%d] (free-buy adamId=%s): starting AMSPurchaseTask (price=0, timeout=%.0fs)...",
                                idx + 1, freeBuyCount, adam, perProbeTimeout);
                            (void)hakios_run_free_buy_probe(adam, get_active_ams_itunes_account(), perProbeTimeout, &fbRes);
                            if (fbRes.ok != 0) freeBuyOkCount++;
                            [allFbReps addObject:hakios_make_free_buy_rep(adam, "A", &fbRes)];
                            say("Step 7[PhaseA %d/%d] (free-buy adamId=%s): ok=%d timed_out=%d http=%d song=%d dl=%d sinf=%d kb=%d auth_cb=%d dlg_cb=%d err=%s:%ld (t=%.1fs)",
                                idx + 1, freeBuyCount, adam, fbRes.ok, fbRes.timed_out, fbRes.http_reached,
                                fbRes.saw_song_list, fbRes.saw_download_url, fbRes.saw_sinf, fbRes.saw_keybag,
                                fbRes.auth_callbacks, fbRes.dialog_callbacks,
                                fbRes.err_domain[0] ? fbRes.err_domain : "none", fbRes.err_code, fbRes.elapsed_sec);
                        }
                    }
                }
            }
            if (allFbReps.count > 0) {
                report[@"step7_free_buy"] = allFbReps[0];
                report[@"step7_free_buy_all"] = allFbReps;
            }
        }

        /* 13. Step 8 (r658 Target 1): Fully unattended native AppStoreDaemon -> appstored ->
         *     IXPromisedStreamingZipTransfer -> MobileInstallationHelperService H0a ->
         *     installd H1-H3 (unfairplay + ldid) -> User App install -> 5s launch survival E2E. */
        if (nativeE2EAdam[0] != '\0' && nativeE2EBid[0] != '\0' && postAms && elapsed_sec() < 190.0) {
            report[@"step8_native_installd_e2e"] = hakios_run_native_installd_e2e(
                nativeE2EAdam, nativeE2EBid, get_active_ams_itunes_account());
        }

        /* Final defensive zeroization on every exit path. */
        secure_zero(phaseBPassword, sizeof(phaseBPassword));
        secure_zero(phaseBAppleId, sizeof(phaseBAppleId));
        secure_zero(phaseBAuthCode, sizeof(phaseBAuthCode));
        if (tradeSessionBuf) {
            secure_zero(tradeSessionBuf, tradeSessionLen);
            free(tradeSessionBuf);
            tradeSessionBuf = NULL;
            tradeSessionLen = 0;
        }

        bool prefSurvived = [smokeRep[@"preferences"][@"survived"] boolValue];
        bool storeSurvived = [smokeRep[@"appstore"][@"survived"] boolValue];
        bool fullLoginOk = (gsaOk && appstoreOk && icloudOk);
        bool persistedOrTradeOk = (!hasCreds && (tradeSessionAppliedOk || postAms) && kbsyncOk &&
                                   (freeBuyCount == 0 || freeBuyOkCount > 0));
        bool overallPass = ((fullLoginOk && postAms && postAa && postSs) ||
                            (persistedOrTradeOk && postAms && postSs)) &&
                           prefSurvived && storeSurvived;
        report[@"overall"] = overallPass ? @"PASS" : @"FAIL";
        report[@"total_elapsed_sec"] = @(elapsed_sec());

        post_report(hostBase, tokenHeader, report);
        say("SUMMARY: overall=%s gsa=%d appstore=%d icloud=%d post_ams=%d post_aa=%d post_ss=%d kbsync=%d pref_ok=%d store_ok=%d freebuy=%d elapsed=%.1fs",
            overallPass ? "PASS" : "FAIL", gsaOk, appstoreOk, icloudOk,
            postAms, postAa, postSs, kbsyncOk, prefSurvived, storeSurvived, freeBuyOkCount, elapsed_sec());
        say("=== AUTH_AUTOVERIFY_END ===");

        if (g_udp_fd >= 0) close(g_udp_fd);
        return overallPass ? 0 : 1;
    }
}

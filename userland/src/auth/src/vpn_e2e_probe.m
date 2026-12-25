// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * vpn_e2e_probe.m — r953 真机 VPN .mobileconfig 端到端安装、Purgatory 入队、
 *                   隧道保活与路由/DNS 生效验收探针
 *
 * 功能（0 PrivateFrameworks 链接，纯 Foundation + Security + dlopen 动态调用）：
 *   1. 环境诊断（--diag 或常规模式前置）：
 *      - 校验 14 个关键目录（含 ConfigurationProfiles/phone、any 与
 *        /private/var/mobile/Library/CoreFollowUp，与 followupd 真实路径一致）
 *      - 校验 3 个 keybag notifyd 状态值
 *      - 探测 MobileKeyBag / coreauthd LAContext canEvaluatePolicy(2) 错误码(-5) / Keychain
 *      - 持久化写/读回环：
 *        * Keychain SecItemAdd -> SecItemCopyMatching -> SecItemUpdate -> 回读 -> 删除
 *          （R953_PERSIST_KC_OK / _MISS）
 *        * AppGroup(group.com.liguangming.Shadowrocket) 文件 + NSUserDefaults(suiteName:)
 *          写/读/删回环（R953_PERSIST_APGROUP_OK / _MISS）
 *   2. Safari/Purgatory 通道验证（queueFileDataForAcceptance -> MCHoldingTankManifest / peek / pop）
 *      - 正确按 NSString* 返回值解析 queueFileDataForAcceptance: 队列 ID
 *      - 验证 Purgatory 入队与读取，并按清单实际 key 清空全部残留（R953_VPN_PURGATORY_CLEAN_OK）
 *   3. 真实 VPN .mobileconfig 安装（含 com.apple.vpn.managed IKEv2 payload）：
 *      - 通过 MCProfileConnection installProfileData:options:outError: 发给真机 profiled
 *   4. 真实落盘与双源持久化回读：
 *      - MCProfileConnection installedProfileIdentifiers 包含 com.hakios.r953.vpntest
 *      - NEConfigurationManager loadConfigurationsWithCompletionQueue:handler: 读出 HakiosR953TestVPN
 *      - 校验磁盘 ConfigurationProfiles 落盘 profile-*.stub
 *   5. 自动卸载清理（默认执行；--keep 保留供设置截图；--cleanup 仅卸载校验）
 *   6. 隧道保活与数据面验收（--keepalive [secs]，默认 25s）：
 *      - 轮询 getifaddrs 检查 utun* UP 接口与地址，优先 AF_INET 隧道并输出 ipv4=1/0
 *        （R953_VPN_UTUN_OK / R953_VPN_TUNNEL_OK / R953_VPN_TUNNEL_UPGRADE）
 *      - 动态加载 SystemConfiguration SCDynamicStore 检查 IPv4/DNS 状态
 *        （R953_VPN_ROUTE_DNS_OK）
 *      - 结束后输出 R953_VPN_KEEPALIVE_OK alive_s=<秒>
 *
 * 输出门禁标志（同步写 stdout 与 /dev/console）：
 *   - R953_VPN_E2E_INSTALL_OK / PERSIST_OK / CLEANUP_OK / FAIL
 *   - R953_VPN_LA_OK / LA_BAD
 *   - R953_VPN_QUEUE_OK / PURGATORY_OK / PURGATORY_CLEAN_OK
 *   - R953_VPN_UTUN_OK / TUNNEL_OK / TUNNEL_UPGRADE / ROUTE_DNS_OK / KEEPALIVE_OK
 *   - R953_PERSIST_KC_OK / R953_PERSIST_APGROUP_OK
 */

#import <Foundation/Foundation.h>
#import <Security/Security.h>
#include <arpa/inet.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <limits.h>
#include <net/if.h>
#include <netinet/in.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "hakios_vpn_policy.h"

#define PROBE_PROFILE_ID   "com.hakios.r953.vpntest"
#define PROBE_VPN_NAME     "HakiosR953TestVPN"
#define PROBE_CONSOLE_PATH "/dev/console"

#define MC_FRAMEWORK_PATH \
    "/System/Library/PrivateFrameworks/ManagedConfiguration.framework/ManagedConfiguration"
#define MKB_FRAMEWORK_PATH \
    "/System/Library/PrivateFrameworks/MobileKeyBag.framework/MobileKeyBag"
#define NE_FRAMEWORK_PATH \
    "/System/Library/Frameworks/NetworkExtension.framework/NetworkExtension"
#define LA_FRAMEWORK_PATH \
    "/System/Library/Frameworks/LocalAuthentication.framework/LocalAuthentication"
#define SC_FRAMEWORK_PATH \
    "/System/Library/Frameworks/SystemConfiguration.framework/SystemConfiguration"

static int g_console_fd = -1;

static void __attribute__((format(printf, 1, 2)))
probe_log(const char *fmt, ...)
{
    char msg[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    if (n <= 0) {
        return;
    }
    if ((size_t)n >= sizeof(msg)) {
        n = (int)sizeof(msg) - 1;
    }
    char line[1100];
    int len = snprintf(line, sizeof(line), "vpn_e2e_probe: %.*s\n", n, msg);
    if (len <= 0) {
        return;
    }
    if ((size_t)len > sizeof(line)) {
        len = (int)sizeof(line);
    }
    (void)fwrite(line, 1, (size_t)len, stdout);
    fflush(stdout);
    if (g_console_fd >= 0) {
        (void)write(g_console_fd, line, (size_t)len);
    }
}

static void
log_nserror_chain(const char *tag, NSError *err)
{
    int depth = 0;
    NSError *cur = err;
    while (cur != nil && depth < 6) {
        NSString *desc = [cur localizedDescription];
        NSString *reason = [cur localizedFailureReason];
        NSString *mc_eng = [[cur userInfo] objectForKey:@"MCUSEnglishDescription"];
        probe_log("%s err[%d]: domain=%s code=%ld desc=%s reason=%s mc_eng=%s",
                  tag, depth,
                  cur.domain ? cur.domain.UTF8String : "(nil)",
                  (long)cur.code,
                  desc ? desc.UTF8String : "(nil)",
                  reason ? reason.UTF8String : "(nil)",
                  mc_eng ? mc_eng.UTF8String : "(nil)");
        cur = [[cur userInfo] objectForKey:NSUnderlyingErrorKey];
        ++depth;
    }
}

static NSData *
build_test_vpn_mobileconfig(void)
{
    NSDictionary *ikev2 = @{
        @"RemoteAddress": @"198.51.100.10",
        @"RemoteIdentifier": @"vpn.hakios-test.invalid",
        @"LocalIdentifier": @"fuxi-r953-probe",
        @"AuthenticationMethod": @"SharedSecret",
        @"SharedSecret": @"HakiosR953TestSecretKey",
        @"ExtendedAuthEnabled": @0,
        @"EnablePFS": @1,
        @"IKESecurityAssociationParameters": @{
            @"EncryptionAlgorithm": @"AES-256",
            @"IntegrityAlgorithm": @"SHA2-256",
            @"DiffieHellmanGroup": @14,
            @"LifeTimeInMinutes": @1440,
        },
        @"ChildSecurityAssociationParameters": @{
            @"EncryptionAlgorithm": @"AES-256",
            @"IntegrityAlgorithm": @"SHA2-256",
            @"DiffieHellmanGroup": @14,
            @"LifeTimeInMinutes": @1440,
        },
    };
    NSDictionary *vpn_payload = @{
        @"PayloadType": @"com.apple.vpn.managed",
        @"PayloadVersion": @1,
        @"PayloadIdentifier": @"com.hakios.r953.vpntest.ikev2",
        @"PayloadUUID": @"95300001-5256-4E50-8001-000000000002",
        @"PayloadDisplayName": @PROBE_VPN_NAME,
        @"PayloadDescription": @"r953 E2E VPN Profile Verification Payload",
        @"UserDefinedName": @PROBE_VPN_NAME,
        @"VPNType": @"IKEv2",
        @"OverridePrimary": @0,
        @"OnDemandEnabled": @0,
        @"IKEv2": ikev2,
    };
    NSDictionary *top = @{
        @"PayloadType": @"Configuration",
        @"PayloadVersion": @1,
        @"PayloadIdentifier": @PROBE_PROFILE_ID,
        @"PayloadUUID": @"95300001-5256-4E50-8001-000000000001",
        @"PayloadDisplayName": @"Hakios r953 VPN E2E Test",
        @"PayloadOrganization": @"Hakios Fuxi Bringup",
        @"PayloadDescription": @"Temporary E2E verification profile (auto-removed)",
        @"PayloadRemovalDisallowed": @NO,
        @"PayloadContent": @[ vpn_payload ],
    };
    NSError *ser_err = nil;
    NSData *data = [NSPropertyListSerialization
        dataWithPropertyList:top
                      format:NSPropertyListXMLFormat_v1_0
                     options:0
                       error:&ser_err];
    if (data == nil) {
        log_nserror_chain("plist_serialize", ser_err);
    }
    return data;
}

static void run_persistence_check(void);

static void
run_diagnostics(void)
{
    probe_log("diag start uid=%u euid=%u pid=%d",
              (unsigned)getuid(), (unsigned)geteuid(), (int)getpid());

    /* 1. 校验 14 个关键目录 */
    size_t dir_ok = 0;
    for (size_t i = 0; i < hakios_vpn_policy_dir_count(); ++i) {
        struct stat st;
        if (stat(kHakiosVpnDirs[i].path, &st) == 0 && S_ISDIR(st.st_mode)) {
            ++dir_ok;
        } else {
            probe_log("diag dir MISSING: %s (errno=%d)", kHakiosVpnDirs[i].path, errno);
        }
    }
    char rp[PATH_MAX];
    const char *pref_rp = realpath("/Library/Preferences", rp);
    probe_log("diag dirs=%zu/%zu /Library/Preferences->%s",
              dir_ok, hakios_vpn_policy_dir_count(),
              pref_rp ? pref_rp : "(err)");

    /* 2. 校验 3 个 keybag notify 状态 */
    int (*n_reg)(const char *, int *) = dlsym(RTLD_DEFAULT, "notify_register_check");
    int (*n_get)(int, uint64_t *) = dlsym(RTLD_DEFAULT, "notify_get_state");
    void (*n_can)(int) = dlsym(RTLD_DEFAULT, "notify_cancel");
    if (n_reg && n_get && n_can) {
        for (size_t i = 0; i < hakios_vpn_policy_notify_count(); ++i) {
            int tok = -1;
            uint64_t st_val = 9999;
            int rc = n_reg(kHakiosVpnNotifies[i], &tok);
            if (rc == 0 && tok >= 0) {
                (void)n_get(tok, &st_val);
                n_can(tok);
            }
            probe_log("diag notify[%s] rc=%d state=%llu",
                      kHakiosVpnNotifies[i], rc, (unsigned long long)st_val);
        }
    }

    /* 3. MobileKeyBag 状态（注意：探针本身不注入 vpnfix，用于观测原生 MKB 状态） */
    void *mkb_h = dlopen(MKB_FRAMEWORK_PATH, RTLD_LAZY | RTLD_GLOBAL);
    if (mkb_h != NULL) {
        int32_t (*fn_lock)(const void *) = dlsym(mkb_h, "MKBGetDeviceLockState");
        int32_t (*fn_boot)(void) = dlsym(mkb_h, "MKBDeviceUnlockedSinceBoot");
        int32_t (*fn_fmt)(void) = dlsym(mkb_h, "MKBDeviceFormattedForContentProtection");
        probe_log("diag raw_mkb lock=%d unlocked_since_boot=%d formatted=%d",
                  fn_lock ? fn_lock(NULL) : -999,
                  fn_boot ? fn_boot() : -999,
                  fn_fmt ? fn_fmt() : -999);
    }

    /* 4. LAContext canEvaluatePolicy:2 (测试 coreauthd XPC 返回码，必须为 -5) */
    void *la_h = dlopen(LA_FRAMEWORK_PATH, RTLD_LAZY | RTLD_GLOBAL);
    Class la_cls = objc_getClass("LAContext");
    if (la_h != NULL && la_cls != Nil) {
        id ctx = ((id (*)(id, SEL))objc_msgSend)((id)la_cls, sel_registerName("new"));
        NSError *la_err = nil;
        BOOL can_eval = ((BOOL (*)(id, SEL, NSInteger, NSError **))objc_msgSend)(
            ctx, sel_registerName("canEvaluatePolicy:error:"), (NSInteger)2, &la_err);
        long la_code = la_err ? (long)la_err.code : 0L;
        probe_log("diag coreauthd LAContext canEvaluatePolicy(2)=%d err_domain=%s err_code=%ld",
                  (int)can_eval,
                  la_err && la_err.domain ? la_err.domain.UTF8String : "(nil)",
                  la_code);
        if (!can_eval && la_code == (long)HAKIOS_VPN_LA_ERR_PASSCODE_NOT_SET) {
            probe_log("R953_VPN_LA_OK code=%ld", la_code);
        } else {
            probe_log("R953_VPN_LA_BAD code=%ld", la_code);
        }
        if (ctx != nil) {
            ((void (*)(id, SEL))objc_msgSend)(ctx, sel_registerName("invalidate"));
        }
    }

    /* 5. Keychain 探活（测试 securityd SecItemAdd / SecItemDelete） */
    NSDictionary *kc_add = @{
        (__bridge id)kSecClass: (__bridge id)kSecClassGenericPassword,
        (__bridge id)kSecAttrService: @"com.hakios.r953.vpntest.kc",
        (__bridge id)kSecAttrAccount: @"probe",
        (__bridge id)kSecValueData: [@"ok" dataUsingEncoding:NSUTF8StringEncoding],
        (__bridge id)kSecAttrAccessible: (__bridge id)kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly,
    };
    NSDictionary *kc_del = @{
        (__bridge id)kSecClass: (__bridge id)kSecClassGenericPassword,
        (__bridge id)kSecAttrService: @"com.hakios.r953.vpntest.kc",
        (__bridge id)kSecAttrAccount: @"probe",
    };
    (void)SecItemDelete((__bridge CFDictionaryRef)kc_del);
    OSStatus st_add = SecItemAdd((__bridge CFDictionaryRef)kc_add, NULL);
    OSStatus st_rm = SecItemDelete((__bridge CFDictionaryRef)kc_del);
    probe_log("diag keychain SecItemAdd=%d SecItemDelete=%d", (int)st_add, (int)st_rm);

    /* 6-7. Keychain 与 AppGroup 持久化写/读/删回环 */
    run_persistence_check();
}

/*
 * 持久化写/读验证：
 *   A. Keychain: SecItemAdd -> SecItemCopyMatching -> SecItemUpdate -> 回读 -> 删除
 *   B. AppGroup: 容器文件写/读/删 + NSUserDefaults initWithSuiteName: 写/读/删
 *      root 运行时预建容器父目录与子目录并修正 0755/501:501，确保 mobile App 可复用。
 */
static void
probe_prepare_persist_dir(const char *path)
{
    if (path == NULL || path[0] == '\0') {
        return;
    }
    if (geteuid() != 0) {
        return;
    }
    (void)mkdir(path, 0755);
    (void)chmod(path, 0755);
    (void)chown(path, (uid_t)501, (gid_t)501);
}

static void
run_persistence_check(void)
{
    /* B 前置：root 启动时确保 HakiosPersist 父目录与容器目录就绪 */
    if (geteuid() == 0) {
        probe_prepare_persist_dir(HAKIOS_PERSIST_APPGROUP_PARENT);
        probe_prepare_persist_dir(HAKIOS_PERSIST_APPGROUP_PATH);
    }
    /* A. Keychain 回环 */
    NSDictionary *kc_del = @{
        (__bridge id)kSecClass: (__bridge id)kSecClassGenericPassword,
        (__bridge id)kSecAttrService: @HAKIOS_PERSIST_KC_SERVICE,
        (__bridge id)kSecAttrAccount: @HAKIOS_PERSIST_KC_ACCOUNT,
    };
    (void)SecItemDelete((__bridge CFDictionaryRef)kc_del);
    NSData *val_v1 = [@"v1" dataUsingEncoding:NSUTF8StringEncoding];
    NSData *val_v2 = [@"v2" dataUsingEncoding:NSUTF8StringEncoding];
    NSDictionary *kc_add = @{
        (__bridge id)kSecClass: (__bridge id)kSecClassGenericPassword,
        (__bridge id)kSecAttrService: @HAKIOS_PERSIST_KC_SERVICE,
        (__bridge id)kSecAttrAccount: @HAKIOS_PERSIST_KC_ACCOUNT,
        (__bridge id)kSecValueData: val_v1,
        (__bridge id)kSecAttrAccessible: (__bridge id)kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly,
    };
    OSStatus st_add = SecItemAdd((__bridge CFDictionaryRef)kc_add, NULL);
    NSDictionary *kc_query = @{
        (__bridge id)kSecClass: (__bridge id)kSecClassGenericPassword,
        (__bridge id)kSecAttrService: @HAKIOS_PERSIST_KC_SERVICE,
        (__bridge id)kSecAttrAccount: @HAKIOS_PERSIST_KC_ACCOUNT,
        (__bridge id)kSecReturnData: @YES,
        (__bridge id)kSecMatchLimit: (__bridge id)kSecMatchLimitOne,
    };
    CFTypeRef out1 = NULL;
    OSStatus st_copy1 = SecItemCopyMatching((__bridge CFDictionaryRef)kc_query, &out1);
    bool match1 = false;
    if (st_copy1 == errSecSuccess && out1 != NULL) {
        NSData *d1 = (__bridge_transfer NSData *)out1;
        match1 = [d1 isEqualToData:val_v1];
    } else if (out1 != NULL) {
        CFRelease(out1);
    }
    NSDictionary *kc_upd_attrs = @{ (__bridge id)kSecValueData: val_v2 };
    OSStatus st_upd = SecItemUpdate((__bridge CFDictionaryRef)kc_del,
                                    (__bridge CFDictionaryRef)kc_upd_attrs);
    CFTypeRef out2 = NULL;
    OSStatus st_copy2 = SecItemCopyMatching((__bridge CFDictionaryRef)kc_query, &out2);
    bool match2 = false;
    if (st_copy2 == errSecSuccess && out2 != NULL) {
        NSData *d2 = (__bridge_transfer NSData *)out2;
        match2 = [d2 isEqualToData:val_v2];
    } else if (out2 != NULL) {
        CFRelease(out2);
    }
    OSStatus st_del2 = SecItemDelete((__bridge CFDictionaryRef)kc_del);
    bool kc_ok = (st_add == errSecSuccess && st_copy1 == errSecSuccess && match1 &&
                  st_upd == errSecSuccess && st_copy2 == errSecSuccess && match2 &&
                  st_del2 == errSecSuccess);
    probe_log("%s add=%d copy=%d match=%d update=%d copy2=%d match2=%d del=%d",
              kc_ok ? "R953_PERSIST_KC_OK" : "R953_PERSIST_KC_MISS",
              (int)st_add, (int)st_copy1, (int)match1, (int)st_upd,
              (int)st_copy2, (int)match2, (int)st_del2);

    /* B. AppGroup 文件与 NSUserDefaults(suiteName:) 回环 */
    NSFileManager *fm = [NSFileManager defaultManager];
    NSURL *gu = [fm containerURLForSecurityApplicationGroupIdentifier:@HAKIOS_PERSIST_APPGROUP_ID];
    bool has_container = (gu != nil && gu.path != nil && gu.path.length > 0);
    NSString *base = has_container ? gu.path
                                   : [NSString stringWithUTF8String:HAKIOS_PERSIST_APPGROUP_PATH];
    NSString *support = [base stringByAppendingPathComponent:@"Library/Application Support"];
    NSString *prefs = [base stringByAppendingPathComponent:@"Library/Preferences"];
    NSString *docs = [base stringByAppendingPathComponent:@"Documents"];
    NSString *caches = [base stringByAppendingPathComponent:@"Library/Caches"];
    NSError *dir_err = nil;
    bool dir_ok = true;
    if (![fm createDirectoryAtPath:support withIntermediateDirectories:YES attributes:nil error:&dir_err]) {
        dir_ok = false;
    }
    if (dir_ok && ![fm createDirectoryAtPath:prefs withIntermediateDirectories:YES attributes:nil error:&dir_err]) {
        dir_ok = false;
    }
    if (dir_ok && ![fm createDirectoryAtPath:docs withIntermediateDirectories:YES attributes:nil error:&dir_err]) {
        dir_ok = false;
    }
    if (dir_ok && ![fm createDirectoryAtPath:caches withIntermediateDirectories:YES attributes:nil error:&dir_err]) {
        dir_ok = false;
    }
    if (dir_ok) {
        probe_prepare_persist_dir(base.UTF8String);
        probe_prepare_persist_dir([base stringByAppendingPathComponent:@"Library"].UTF8String);
        probe_prepare_persist_dir(support.UTF8String);
        probe_prepare_persist_dir(prefs.UTF8String);
        probe_prepare_persist_dir(docs.UTF8String);
        probe_prepare_persist_dir(caches.UTF8String);
    }
    NSString *probe_file = [support stringByAppendingPathComponent:@"hakios_r953_probe.txt"];
    NSData *payload = [@"hakios-r953-persist-v1" dataUsingEncoding:NSUTF8StringEncoding];
    NSError *io_err = nil;
    bool file_ok = false;
    if (dir_ok && [payload writeToFile:probe_file options:NSDataWritingAtomic error:&io_err]) {
        NSData *rd = [NSData dataWithContentsOfFile:probe_file options:0 error:&io_err];
        file_ok = (rd != nil && [rd isEqualToData:payload]);
        (void)[fm removeItemAtPath:probe_file error:NULL];
    }
    NSUserDefaults *ud = [[NSUserDefaults alloc] initWithSuiteName:@HAKIOS_PERSIST_APPGROUP_ID];
    bool ud_ok = false;
    if (ud != nil) {
        NSString *ud_key = @"hakios_r953_probe";
        NSString *ud_val = @"hakios-r953-persist-ud-v1";
        [ud setObject:ud_val forKey:ud_key];
        bool sync_ok = [ud synchronize];
        NSString *got = [ud stringForKey:ud_key];
        ud_ok = sync_ok && [got isEqualToString:ud_val];
        [ud removeObjectForKey:ud_key];
        (void)[ud synchronize];
    }
    const char *base_s = (base.UTF8String != NULL) ? base.UTF8String : "(nil)";
    probe_log("persist appgroup: container=%d path=%s", (int)has_container, base_s);
    if (file_ok && ud_ok) {
        probe_log("R953_PERSIST_APGROUP_OK container=%d file=%d ud=%d path=%s",
                  (int)has_container, (int)file_ok, (int)ud_ok, base_s);
    } else {
        probe_log("R953_PERSIST_APGROUP_MISS container=%d file=%d ud=%d path=%s err=%s",
                  (int)has_container, (int)file_ok, (int)ud_ok, base_s,
                  (dir_err != nil && dir_err.localizedDescription.UTF8String != NULL)
                      ? dir_err.localizedDescription.UTF8String
                      : ((io_err != nil && io_err.localizedDescription.UTF8String != NULL)
                             ? io_err.localizedDescription.UTF8String : "(none)"));
    }
}

static id
get_mc_connection(void)
{
    (void)dlopen(MC_FRAMEWORK_PATH, RTLD_LAZY | RTLD_GLOBAL);
    Class mc_cls = objc_getClass("MCProfileConnection");
    if (mc_cls == Nil) {
        probe_log("ERROR: MCProfileConnection class unavailable");
        return nil;
    }
    return ((id (*)(id, SEL))objc_msgSend)((id)mc_cls, sel_registerName("sharedConnection"));
}

static bool
mc_has_profile(id mc_conn, NSString *target_id)
{
    NSArray *ids = ((id (*)(id, SEL))objc_msgSend)(
        mc_conn, sel_registerName("installedProfileIdentifiers"));
    if (![ids isKindOfClass:[NSArray class]]) {
        probe_log("mc installedProfileIdentifiers returned non-array");
        return false;
    }
    probe_log("mc installedProfileIdentifiers count=%lu", (unsigned long)ids.count);
    for (id item in ids) {
        if ([item isKindOfClass:[NSString class]] && [item isEqualToString:target_id]) {
            return true;
        }
    }
    return false;
}

static bool
ne_query_has_vpn(NSString *target_name, int *out_total_count)
{
    (void)dlopen(NE_FRAMEWORK_PATH, RTLD_LAZY | RTLD_GLOBAL);
    Class ne_cls = objc_getClass("NEConfigurationManager");
    if (ne_cls == Nil) {
        probe_log("ERROR: NEConfigurationManager class unavailable");
        return false;
    }
    SEL sel_all = sel_registerName("sharedManagerForAllUsers");
    SEL sel_std = sel_registerName("sharedManager");
    id mgr = nil;
    if ([ne_cls respondsToSelector:sel_all]) {
        mgr = ((id (*)(id, SEL))objc_msgSend)((id)ne_cls, sel_all);
    }
    if (mgr == nil && [ne_cls respondsToSelector:sel_std]) {
        mgr = ((id (*)(id, SEL))objc_msgSend)((id)ne_cls, sel_std);
    }
    if (mgr == nil) {
        probe_log("ERROR: NEConfigurationManager sharedManager nil");
        return false;
    }

    __block bool found = false;
    __block int total = 0;
    __block NSError *load_err = nil;
    dispatch_semaphore_t sem = dispatch_semaphore_create(0);
    dispatch_queue_t q = dispatch_queue_create("com.hakios.r953.neprobe", DISPATCH_QUEUE_SERIAL);

    void (^handler)(NSArray *, NSError *) = ^(NSArray *configs, NSError *err) {
        load_err = err;
        if ([configs isKindOfClass:[NSArray class]]) {
            total = (int)configs.count;
            SEL sel_name = sel_registerName("name");
            for (id cfg in configs) {
                NSString *cname = nil;
                if ([cfg respondsToSelector:sel_name]) {
                    cname = ((id (*)(id, SEL))objc_msgSend)(cfg, sel_name);
                }
                if ([cname isKindOfClass:[NSString class]]) {
                    probe_log("ne config: name=%s", cname.UTF8String);
                    if ([cname isEqualToString:target_name]) {
                        found = true;
                    }
                }
            }
        }
        dispatch_semaphore_signal(sem);
    };

    ((void (*)(id, SEL, dispatch_queue_t, id))objc_msgSend)(
        mgr, sel_registerName("loadConfigurationsWithCompletionQueue:handler:"), q, handler);

    long timed_out = dispatch_semaphore_wait(
        sem, dispatch_time(DISPATCH_TIME_NOW, (int64_t)15 * NSEC_PER_SEC));
    if (timed_out != 0) {
        probe_log("ERROR: NEConfigurationManager loadConfigurations timed out (15s)");
        return false;
    }
    if (load_err != nil) {
        log_nserror_chain("ne_load", load_err);
    }
    if (out_total_count != NULL) {
        *out_total_count = total;
    }
    probe_log("ne loadConfigurations total=%d found_%s=%d",
              total, target_name.UTF8String, (int)found);
    return found;
}

/*
 * r953 修复：ConfigurationProfiles 落盘文件名形如 profile-<hash>.stub（不含 profile id），
 * 因此同时接受包含 PROBE_PROFILE_ID 或 profile-*.stub 的产物。
 */
static bool
disk_has_profile_stub(void)
{
    const char *dirs[] = {
        "/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.configurationprofiles/Library/ConfigurationProfiles",
        "/private/var/mobile/Library/ConfigurationProfiles",
    };
    NSFileManager *fm = [NSFileManager defaultManager];
    for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); ++i) {
        NSString *dir = [NSString stringWithUTF8String:dirs[i]];
        NSArray *entries = [fm contentsOfDirectoryAtPath:dir error:nil];
        for (NSString *e in entries) {
            if ([e containsString:@PROBE_PROFILE_ID] ||
                ([e hasPrefix:@"profile-"] && [e hasSuffix:@".stub"])) {
                probe_log("disk profile artifact: %s/%s", dirs[i], e.UTF8String);
                return true;
            }
        }
    }
    return false;
}

/* ------------------------------------------------------------------ */
/* r953 Purgatory 入队探测与清理                                        */
/* ------------------------------------------------------------------ */

static Class
get_holding_tank_class(void)
{
    Class ht = objc_getClass("MCHoldingTankManifest");
    if (ht == Nil) {
        (void)dlopen(MC_FRAMEWORK_PATH, RTLD_LAZY | RTLD_GLOBAL);
        ht = objc_getClass("MCHoldingTankManifest");
    }
    return ht;
}

static id
get_shared_manifest(void)
{
    Class ht = get_holding_tank_class();
    if (ht == Nil) {
        return nil;
    }
    SEL sel = sel_registerName("sharedManifest");
    if (![ht respondsToSelector:sel]) {
        return nil;
    }
    return ((id (*)(id, SEL))objc_msgSend)((id)ht, sel);
}

static NSArray *
holding_tank_ids_for_device(id manifest, NSInteger dev)
{
    if (manifest == nil) {
        return nil;
    }
    SEL sel_ids = sel_registerName("uninstalledProfileIdentifiersForDevice:");
    if (![manifest respondsToSelector:sel_ids]) {
        return nil;
    }
    id ids = ((id (*)(id, SEL, NSInteger))objc_msgSend)(manifest, sel_ids, dev);
    if (![ids isKindOfClass:[NSArray class]]) {
        return nil;
    }
    return (NSArray *)ids;
}

static unsigned long
holding_tank_count_for_device(id manifest, NSInteger dev, NSString *target_id, bool *found_target)
{
    NSArray *arr = holding_tank_ids_for_device(manifest, dev);
    if (arr == nil) {
        return 0UL;
    }
    if (found_target != NULL && target_id != nil) {
        for (id item in arr) {
            if ([item isKindOfClass:[NSString class]] && [item isEqualToString:target_id]) {
                *found_target = true;
            }
        }
    }
    return (unsigned long)arr.count;
}

static unsigned long
holding_tank_bytes_for_device(id manifest, NSInteger dev, NSString *target_id)
{
    if (manifest == nil || target_id == nil) {
        return 0UL;
    }
    SEL sel_data = sel_registerName("uninstalledProfileDataWithIdentifier:targetDevice:");
    if (![manifest respondsToSelector:sel_data]) {
        return 0UL;
    }
    id data = ((id (*)(id, SEL, id, NSInteger))objc_msgSend)(manifest, sel_data, target_id, dev);
    if ([data isKindOfClass:[NSData class]]) {
        return (unsigned long)((NSData *)data).length;
    }
    return 0UL;
}

static void
purge_purgatory_one_id(id mc_conn, id manifest, NSString *pid)
{
    if (pid == nil || pid.length == 0) {
        return;
    }
    if (mc_conn != nil) {
        SEL sel_purge_one = sel_registerName("purgeProfileWithIdentifier:FromPurgatoryForTargetDeviceType:");
        if ([mc_conn respondsToSelector:sel_purge_one]) {
            ((void (*)(id, SEL, id, NSInteger))objc_msgSend)(mc_conn, sel_purge_one, pid, (NSInteger)1);
            ((void (*)(id, SEL, id, NSInteger))objc_msgSend)(mc_conn, sel_purge_one, pid, (NSInteger)0);
        }
    }
    if (manifest != nil) {
        SEL sel_rm = sel_registerName("removeProfileDataWithIdentifier:fromHoldingTankForDevice:");
        if ([manifest respondsToSelector:sel_rm]) {
            ((void (*)(id, SEL, id, NSInteger))objc_msgSend)(manifest, sel_rm, pid, (NSInteger)1);
            ((void (*)(id, SEL, id, NSInteger))objc_msgSend)(manifest, sel_rm, pid, (NSInteger)0);
        }
    }
}

static void
purge_purgatory_for_target(id mc_conn, id manifest, NSString *q_id)
{
    if (q_id == nil || q_id.length == 0) {
        return;
    }
    purge_purgatory_one_id(mc_conn, manifest, q_id);
    /* 最多清空 8 个头部队列项，避免残留 */
    SEL sel_pop = sel_registerName("popProfileDataFromHeadOfInstallationQueue");
    if ([mc_conn respondsToSelector:sel_pop]) {
        for (int i = 0; i < 8; ++i) {
            id popped = ((id (*)(id, SEL))objc_msgSend)(mc_conn, sel_pop);
            if (![popped isKindOfClass:[NSData class]] || ((NSData *)popped).length == 0) {
                break;
            }
            probe_log("purgatory drain popped bytes=%lu",
                      (unsigned long)((NSData *)popped).length);
        }
    }
}

static bool
nsarray_has_string(NSArray *arr, NSString *needle)
{
    if (arr == nil || needle == nil) {
        return false;
    }
    for (id item in arr) {
        if ([item isKindOfClass:[NSString class]] && [item isEqualToString:needle]) {
            return true;
        }
    }
    return false;
}

static void
safari_queue_and_purgatory_test(id mc_conn, NSData *profile_data)
{
    SEL sel_queue = sel_registerName("queueFileDataForAcceptance:originalFileName:outError:");
    if (![mc_conn respondsToSelector:sel_queue]) {
        probe_log("R953_VPN_QUEUE_MISS reason=no_queue_selector");
        return;
    }
    /*
     * 入队前快照 holding tank 既有 ID：队列写入的 manifest key 可能不是返回的
     * q_id（r953pass1 实测清单残留 rem1=1），清理时必须按「前后差集 + q_id +
     * 95300001- 前缀」全部清除，确保零残留。
     */
    id manifest_pre = get_shared_manifest();
    NSArray *pre1_arr = holding_tank_ids_for_device(manifest_pre, 1);
    NSArray *pre0_arr = holding_tank_ids_for_device(manifest_pre, 0);
    NSMutableArray *pre_all = [NSMutableArray array];
    if (pre1_arr != nil) {
        [pre_all addObjectsFromArray:pre1_arr];
    }
    if (pre0_arr != nil) {
        [pre_all addObjectsFromArray:pre0_arr];
    }

    NSError *q_err = nil;
    id q_ret = ((id (*)(id, SEL, id, id, NSError **))objc_msgSend)(
        mc_conn, sel_queue, profile_data, @"hakios_r953_test.mobileconfig", &q_err);
    NSString *q_id = [q_ret isKindOfClass:[NSString class]] ? (NSString *)q_ret : nil;
    if (q_id == nil || q_id.length == 0 || q_err != nil) {
        if (q_err != nil) {
            log_nserror_chain("safari_queue", q_err);
        }
        probe_log("R953_VPN_QUEUE_MISS ret_class=%s err=%d",
                  q_ret ? object_getClassName(q_ret) : "(nil)", q_err != nil);
        return;
    }
    probe_log("R953_VPN_QUEUE_OK id=%s bytes=%lu",
              q_id.UTF8String, (unsigned long)profile_data.length);

    id manifest = get_shared_manifest();
    NSArray *post1_arr = holding_tank_ids_for_device(manifest, 1);
    NSArray *post0_arr = holding_tank_ids_for_device(manifest, 0);
    bool found1 = nsarray_has_string(post1_arr, q_id);
    bool found0 = nsarray_has_string(post0_arr, q_id);
    unsigned long ids1 = post1_arr ? (unsigned long)post1_arr.count : 0UL;
    unsigned long ids0 = post0_arr ? (unsigned long)post0_arr.count : 0UL;
    if (post1_arr != nil) {
        for (id item in post1_arr) {
            if ([item isKindOfClass:[NSString class]]) {
                probe_log("purgatory id_dev1: %s", ((NSString *)item).UTF8String);
            }
        }
    }
    if (post0_arr != nil) {
        for (id item in post0_arr) {
            if ([item isKindOfClass:[NSString class]]) {
                probe_log("purgatory id_dev0: %s", ((NSString *)item).UTF8String);
            }
        }
    }
    unsigned long bytes1 = holding_tank_bytes_for_device(manifest, 1, q_id);
    unsigned long bytes0 = holding_tank_bytes_for_device(manifest, 0, q_id);

    unsigned long peek1 = 0UL, peek0 = 0UL;
    SEL sel_peek = sel_registerName("peekProfileDataFromPurgatoryForDeviceType:");
    if ([mc_conn respondsToSelector:sel_peek]) {
        id p1 = ((id (*)(id, SEL, NSInteger))objc_msgSend)(mc_conn, sel_peek, (NSInteger)1);
        if ([p1 isKindOfClass:[NSData class]]) {
            peek1 = (unsigned long)((NSData *)p1).length;
        }
        id p0 = ((id (*)(id, SEL, NSInteger))objc_msgSend)(mc_conn, sel_peek, (NSInteger)0);
        if ([p0 isKindOfClass:[NSData class]]) {
            peek0 = (unsigned long)((NSData *)p0).length;
        }
    }
    unsigned long pop_bytes = 0UL;
    SEL sel_pop = sel_registerName("popProfileDataFromHeadOfInstallationQueue");
    if ([mc_conn respondsToSelector:sel_pop]) {
        id popped = ((id (*)(id, SEL))objc_msgSend)(mc_conn, sel_pop);
        if ([popped isKindOfClass:[NSData class]]) {
            pop_bytes = (unsigned long)((NSData *)popped).length;
        }
    }
    probe_log("purgatory probe: manifest=%s ids_dev1=%lu(found=%d) ids_dev0=%lu(found=%d) "
              "bytes_dev1=%lu bytes_dev0=%lu peek1=%lu peek0=%lu pop=%lu",
              manifest ? object_getClassName(manifest) : "(nil)",
              ids1, (int)found1, ids0, (int)found0,
              bytes1, bytes0, peek1, peek0, pop_bytes);
    if (found1 || found0 || bytes1 > 0UL || bytes0 > 0UL || peek1 > 0UL || peek0 > 0UL ||
        pop_bytes > 0UL) {
        probe_log("R953_VPN_PURGATORY_OK dev=1 ids=%lu bytes=%lu peek=%lu pop=%lu",
                  ids1, bytes1, peek1, pop_bytes);
    } else {
        probe_log("R953_VPN_PURGATORY_MISS dev=1 ids=%lu bytes=%lu peek=%lu pop=%lu",
                  ids1, bytes1, peek1, pop_bytes);
    }

    /*
     * 清理 Purgatory 队列残留：
     * 收集入队后清单中所有新出现的 key（dev1/dev0）、q_id、以及 95300001- 前缀项，
     * 同步通过 MCProfileConnection purge + MCHoldingTankManifest remove 双通道删除，
     * 再排空安装队列并二次核验。
     */
    NSMutableArray *candidates = [NSMutableArray array];
    NSMutableSet *seen = [NSMutableSet set];
    NSMutableArray *post_all = [NSMutableArray array];
    if (post1_arr != nil) {
        [post_all addObjectsFromArray:post1_arr];
    }
    if (post0_arr != nil) {
        [post_all addObjectsFromArray:post0_arr];
    }
    if (q_id != nil) {
        [candidates addObject:q_id];
        [seen addObject:q_id];
    }
    for (id item in post_all) {
        if (![item isKindOfClass:[NSString class]]) {
            continue;
        }
        NSString *sid = (NSString *)item;
        bool is_new = !nsarray_has_string(pre_all, sid);
        bool is_probe_prefix = [sid hasPrefix:@"95300001-"];
        if ((is_new || is_probe_prefix) && ![seen containsObject:sid]) {
            [candidates addObject:sid];
            [seen addObject:sid];
        }
    }
    id manifest_clean = get_shared_manifest();
    for (NSString *cid in candidates) {
        purge_purgatory_one_id(mc_conn, manifest_clean, cid);
    }
    purge_purgatory_for_target(mc_conn, manifest_clean, q_id);

    id manifest2 = get_shared_manifest();
    NSArray *rem1_arr = holding_tank_ids_for_device(manifest2, 1);
    NSArray *rem0_arr = holding_tank_ids_for_device(manifest2, 0);
    bool left1 = false, left0 = false;
    unsigned long rem1 = holding_tank_count_for_device(manifest2, 1, q_id, &left1);
    unsigned long rem0 = holding_tank_count_for_device(manifest2, 0, q_id, &left0);
    probe_log("purgatory clean: pre1=%lu pre0=%lu post1=%lu post0=%lu purged=%lu "
              "rem1=%lu rem0=%lu",
              (unsigned long)pre1_arr.count, (unsigned long)pre0_arr.count,
              ids1, ids0, (unsigned long)candidates.count, rem1, rem0);
    if (rem1_arr != nil) {
        for (id item in rem1_arr) {
            if ([item isKindOfClass:[NSString class]]) {
                probe_log("purgatory leftover_dev1: %s", ((NSString *)item).UTF8String);
            }
        }
    }
    if (rem0_arr != nil) {
        for (id item in rem0_arr) {
            if ([item isKindOfClass:[NSString class]]) {
                probe_log("purgatory leftover_dev0: %s", ((NSString *)item).UTF8String);
            }
        }
    }
    if (rem1 == 0UL && rem0 == 0UL && !left1 && !left0) {
        probe_log("R953_VPN_PURGATORY_CLEAN_OK id=%s rem1=0 rem0=0 purged=%lu",
                  q_id.UTF8String, (unsigned long)candidates.count);
    } else {
        probe_log("R953_VPN_PURGATORY_CLEAN_MISS id=%s rem1=%lu rem0=%lu",
                  q_id.UTF8String, rem1, rem0);
    }
}

/* ------------------------------------------------------------------ */
/* r953 隧道保活 / utun / SCDynamicStore 路由与 DNS 探测                */
/* ------------------------------------------------------------------ */

typedef void (*hakios_sc_callout_t)(void *store, CFArrayRef changed_keys, void *info);
typedef void *(*hakios_sc_create_t)(CFAllocatorRef allocator, CFStringRef name,
                                    hakios_sc_callout_t callout, void *context);
typedef CFPropertyListRef (*hakios_sc_copy_t)(void *store, CFStringRef key);

static void
hakios_sc_dummy_callout(void *store, CFArrayRef changed_keys, void *info)
{
    (void)store;
    (void)changed_keys;
    (void)info;
}

typedef struct {
    void *store;
    hakios_sc_copy_t copy_value;
    bool sc_ready;
} hakios_sc_ctx_t;

static void
hakios_sc_open(hakios_sc_ctx_t *ctx)
{
    memset(ctx, 0, sizeof(*ctx));
    void *h = dlopen(SC_FRAMEWORK_PATH, RTLD_LAZY | RTLD_GLOBAL);
    if (h == NULL) {
        return;
    }
    void *sym_create = dlsym(h, "SCDynamicStoreCreate");
    void *sym_copy = dlsym(h, "SCDynamicStoreCopyValue");
    if (sym_create == NULL || sym_copy == NULL) {
        return;
    }
    hakios_sc_create_t sc_create = NULL;
    hakios_sc_copy_t sc_copy = NULL;
    memcpy(&sc_create, &sym_create, sizeof(sc_create));
    memcpy(&sc_copy, &sym_copy, sizeof(sc_copy));
    ctx->store = sc_create(kCFAllocatorDefault,
                           (__bridge CFStringRef)@"com.hakios.r953.vpnprobe",
                           hakios_sc_dummy_callout, NULL);
    ctx->copy_value = sc_copy;
    ctx->sc_ready = (ctx->store != NULL);
}

static void
hakios_sc_close(hakios_sc_ctx_t *ctx)
{
    if (ctx->store != NULL) {
        CFRelease(ctx->store);
        ctx->store = NULL;
    }
    ctx->copy_value = NULL;
    ctx->sc_ready = false;
}

static NSDictionary *
hakios_sc_copy_dict(hakios_sc_ctx_t *ctx, NSString *key)
{
    if (!ctx->sc_ready || ctx->copy_value == NULL || key == nil) {
        return nil;
    }
    CFPropertyListRef val = ctx->copy_value(ctx->store, (__bridge CFStringRef)key);
    if (val == NULL) {
        return nil;
    }
    if (CFGetTypeID(val) != CFDictionaryGetTypeID()) {
        CFRelease(val);
        return nil;
    }
    return (__bridge_transfer NSDictionary *)val;
}

static int
hakios_sc_sample_dns(hakios_sc_ctx_t *ctx, NSString **out_service)
{
    int dns_count = 0;
    NSString *svc_str = nil;

    NSDictionary *g4 = hakios_sc_copy_dict(ctx, @"State:/Network/Global/IPv4");
    if (g4 != nil) {
        id svc = g4[@"PrimaryService"];
        if (![svc isKindOfClass:[NSString class]] || ((NSString *)svc).length == 0) {
            svc = g4[@"Service"];
        }
        if ([svc isKindOfClass:[NSString class]] && ((NSString *)svc).length > 0) {
            svc_str = (NSString *)svc;
            NSDictionary *dns = hakios_sc_copy_dict(
                ctx, [NSString stringWithFormat:@"State:/Network/Service/%@/DNS", svc_str]);
            if (dns != nil) {
                id addrs = dns[@"ServerAddresses"];
                if ([addrs isKindOfClass:[NSArray class]]) {
                    dns_count = (int)((NSArray *)addrs).count;
                }
            }
        }
    }
    if (dns_count == 0) {
        NSDictionary *gdns = hakios_sc_copy_dict(ctx, @"State:/Network/Global/DNS");
        if (gdns != nil) {
            id addrs = gdns[@"ServerAddresses"];
            if ([addrs isKindOfClass:[NSArray class]]) {
                dns_count = (int)((NSArray *)addrs).count;
            }
        }
    }
    if (out_service != NULL) {
        *out_service = svc_str;
    }
    return dns_count;
}

/*
 * 检查 utun* 接口：优先选择带 AF_INET 地址的真实 VPN 隧道（如 utun5），
 * 其次非 link-local IPv6，再次 link-local IPv6（fe80::，系统默认 utun0），
 * 最后无地址候选。同时输出 ipv4=1/0。
 */
static bool
hakios_find_utun(char *out_name, size_t out_sz, bool *out_has_addr, int *out_ipv4,
                 char *out_addr, size_t addr_sz)
{
    struct ifaddrs *ifap = NULL;
    if (getifaddrs(&ifap) != 0 || ifap == NULL) {
        return false;
    }
    bool found = false;
    int best_score = -1;
    int best_ipv4 = 0;
    char best_name[IFNAMSIZ];
    char best_addr[INET6_ADDRSTRLEN];
    memset(best_name, 0, sizeof(best_name));
    memset(best_addr, 0, sizeof(best_addr));

    for (struct ifaddrs *ifa = ifap; ifa != NULL; ifa = ifa->ifa_next) {
        if (ifa->ifa_name == NULL || strncmp(ifa->ifa_name, "utun", 4) != 0) {
            continue;
        }
        if ((ifa->ifa_flags & IFF_UP) == 0) {
            continue;
        }
        found = true;
        bool has_addr = false;
        bool is_ipv4 = false;
        bool is_linklocal = false;
        char cand_addr[INET6_ADDRSTRLEN];
        memset(cand_addr, 0, sizeof(cand_addr));
        if (ifa->ifa_addr != NULL) {
            int fam = ifa->ifa_addr->sa_family;
            if (fam == AF_INET) {
                struct sockaddr_in *sin = (struct sockaddr_in *)ifa->ifa_addr;
                if (inet_ntop(AF_INET, &sin->sin_addr, cand_addr,
                              (socklen_t)sizeof(cand_addr)) != NULL) {
                    has_addr = true;
                    is_ipv4 = true;
                }
            } else if (fam == AF_INET6) {
                struct sockaddr_in6 *sin6 = (struct sockaddr_in6 *)ifa->ifa_addr;
                if (inet_ntop(AF_INET6, &sin6->sin6_addr, cand_addr,
                              (socklen_t)sizeof(cand_addr)) != NULL) {
                    has_addr = true;
                    is_linklocal = IN6_IS_ADDR_LINKLOCAL(&sin6->sin6_addr);
                }
            }
        }
        int score = hakios_vpn_policy_utun_rank(has_addr, is_ipv4, is_linklocal);
        if (score > best_score) {
            best_score = score;
            best_ipv4 = is_ipv4 ? 1 : 0;
            snprintf(best_name, sizeof(best_name), "%s", ifa->ifa_name);
            if (has_addr) {
                snprintf(best_addr, sizeof(best_addr), "%s", cand_addr);
            } else {
                best_addr[0] = '\0';
            }
        }
    }
    freeifaddrs(ifap);
    if (found) {
        if (out_name != NULL && out_sz > 0) {
            snprintf(out_name, out_sz, "%s", best_name);
        }
        if (out_has_addr != NULL) {
            *out_has_addr = (best_score > 0);
        }
        if (out_ipv4 != NULL) {
            *out_ipv4 = best_ipv4;
        }
        if (out_addr != NULL && addr_sz > 0) {
            snprintf(out_addr, addr_sz, "%s", best_addr);
        }
    }
    return found;
}

static double
hakios_monotonic_seconds(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return (double)time(NULL);
    }
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static int
run_keepalive(int secs)
{
    int dur = hakios_vpn_policy_clamp_keepalive(secs);
    hakios_sc_ctx_t sc;
    hakios_sc_open(&sc);

    double t0 = hakios_monotonic_seconds();
    bool utun_reported = false;
    bool tunnel_reported = false;
    bool route_dns_reported = false;
    int tunnel_ipv4 = 0;
    int last_ipv4 = -1;
    int last_dns = -1;
    bool last_has_utun = false;
    char last_utun[IFNAMSIZ];
    memset(last_utun, 0, sizeof(last_utun));

    probe_log("R953_VPN_KEEPALIVE_START secs=%d sc=%d", dur, (int)sc.sc_ready);
    for (int s = 0; s <= dur; ++s) {
        char utun[IFNAMSIZ];
        memset(utun, 0, sizeof(utun));
        char addr[INET6_ADDRSTRLEN];
        memset(addr, 0, sizeof(addr));
        bool has_addr = false;
        int ipv4 = 0;
        bool has_utun = hakios_find_utun(utun, sizeof(utun), &has_addr, &ipv4, addr, sizeof(addr));
        NSString *svc = nil;
        int dns = hakios_sc_sample_dns(&sc, &svc);
        double elapsed = hakios_monotonic_seconds() - t0;

        if (has_utun && !utun_reported) {
            probe_log("R953_VPN_UTUN_OK utun=%s ipv4=%d", utun, ipv4);
            utun_reported = true;
        }
        if (has_utun && has_addr && !tunnel_reported) {
            probe_log("R953_VPN_TUNNEL_OK utun=%s addr=%s ipv4=%d", utun, addr, ipv4);
            tunnel_reported = true;
            tunnel_ipv4 = ipv4;
        } else if (has_utun && has_addr && ipv4 == 1 && tunnel_ipv4 == 0) {
            probe_log("R953_VPN_TUNNEL_UPGRADE utun=%s addr=%s ipv4=1", utun, addr);
            tunnel_ipv4 = 1;
        }
        if (has_utun && dns > 0 && !route_dns_reported) {
            probe_log("R953_VPN_ROUTE_DNS_OK utun=%s dns=%d ipv4=%d svc=%s",
                      utun, dns, ipv4, svc ? svc.UTF8String : "(nil)");
            route_dns_reported = true;
        }
        if (s == 0 || has_utun != last_has_utun || strcmp(utun, last_utun) != 0 ||
            dns != last_dns || ipv4 != last_ipv4 || (s % 5 == 0) || s == dur) {
            probe_log("ka tick t=%.1f sec=%d utun=%s addr=%s dns=%d ipv4=%d",
                      elapsed, s, has_utun ? utun : "(none)",
                      has_addr ? addr : "(none)", dns, ipv4);
            last_has_utun = has_utun;
            if (has_utun) {
                snprintf(last_utun, sizeof(last_utun), "%s", utun);
            } else {
                last_utun[0] = '\0';
            }
            last_dns = dns;
            last_ipv4 = ipv4;
        }
        if (s < dur) {
            [NSThread sleepForTimeInterval:1.0];
        }
    }
    double total = hakios_monotonic_seconds() - t0;
    int alive_s = (int)(total + 0.5);
    if (alive_s < 0) {
        alive_s = 0;
    }
    if (!utun_reported) {
        probe_log("R953_VPN_UTUN_MISSING secs=%d", dur);
    }
    hakios_sc_close(&sc);
    int final_ipv4 = tunnel_reported ? tunnel_ipv4 : ((last_ipv4 > 0) ? last_ipv4 : 0);
    probe_log("R953_VPN_KEEPALIVE_OK alive_s=%d utun=%s tunnel=%d route_dns=%d ipv4=%d",
              alive_s, utun_reported ? last_utun : "(none)",
              (int)tunnel_reported, (int)route_dns_reported, final_ipv4);
    return 0;
}

static bool
remove_test_profile(id mc_conn, NSString *target_id)
{
    SEL sel_rm = sel_registerName("removeProfileWithIdentifier:installationType:");
    if (![mc_conn respondsToSelector:sel_rm]) {
        probe_log("ERROR: MCProfileConnection missing removeProfileWithIdentifier:installationType:");
        return false;
    }
    ((void (*)(id, SEL, id, NSInteger))objc_msgSend)(mc_conn, sel_rm, target_id, (NSInteger)1);
    if (mc_has_profile(mc_conn, target_id)) {
        ((void (*)(id, SEL, id, NSInteger))objc_msgSend)(mc_conn, sel_rm, target_id, (NSInteger)2);
    }
    bool mc_gone = !mc_has_profile(mc_conn, target_id);
    int ne_total = 0;
    bool ne_gone = !ne_query_has_vpn(@PROBE_VPN_NAME, &ne_total);
    probe_log("cleanup verify: mc_gone=%d ne_gone=%d ne_remaining=%d",
              (int)mc_gone, (int)ne_gone, ne_total);
    return mc_gone && ne_gone;
}

static bool
probe_write_file_fullsync(const char *path, const char *text)
{
    if (path == NULL || text == NULL) {
        return false;
    }
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) {
        return false;
    }
    size_t len = strlen(text);
    size_t off = 0u;
    while (off < len) {
        ssize_t w = write(fd, text + off, len - off);
        if (w <= 0) {
            if (w < 0 && errno == EINTR) {
                continue;
            }
            (void)close(fd);
            return false;
        }
        off += (size_t)w;
    }
#ifdef F_FULLFSYNC
    if (fcntl(fd, F_FULLFSYNC) != 0) {
        (void)fsync(fd);
    }
#else
    (void)fsync(fd);
#endif
    (void)close(fd);
    if (geteuid() == 0) {
        (void)chmod(path, 0644);
        (void)chown(path, (uid_t)501, (gid_t)501);
    }
    const char *sl = strrchr(path, '/');
    if (sl != NULL && sl > path) {
        char dpath[PATH_MAX];
        size_t dlen = (size_t)(sl - path);
        if (dlen < sizeof(dpath)) {
            memcpy(dpath, path, dlen);
            dpath[dlen] = '\0';
            int dfd = open(dpath, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
            if (dfd >= 0) {
                (void)fsync(dfd);
                (void)close(dfd);
            }
        }
    }
    return true;
}

static int
run_sr_reboot_write(const char *token)
{
    if (token == NULL || token[0] == '\0') {
        probe_log("R956_SR_REBOOT_WRITE_FAIL reason=empty_token");
        return 2;
    }
    NSFileManager *fm = [NSFileManager defaultManager];
    NSString *p_base = [NSString stringWithUTF8String:HAKIOS_PERSIST_APPGROUP_PATH];
    NSString *p_sup = [p_base stringByAppendingPathComponent:@"Library/Application Support"];
    NSString *p_kc = [p_base stringByAppendingPathComponent:@"Library/Keychains"];
    NSString *p_prefs = [p_base stringByAppendingPathComponent:@"Library/Preferences"];
    (void)[fm createDirectoryAtPath:p_sup withIntermediateDirectories:YES attributes:nil error:NULL];
    (void)[fm createDirectoryAtPath:p_kc withIntermediateDirectories:YES attributes:nil error:NULL];
    (void)[fm createDirectoryAtPath:p_prefs withIntermediateDirectories:YES attributes:nil error:NULL];
    if (geteuid() == 0) {
        probe_prepare_persist_dir(HAKIOS_PERSIST_APPGROUP_PARENT);
        probe_prepare_persist_dir(HAKIOS_PERSIST_APPGROUP_PATH);
        probe_prepare_persist_dir([p_base stringByAppendingPathComponent:@"Library"].UTF8String);
        probe_prepare_persist_dir(p_sup.UTF8String);
        probe_prepare_persist_dir(p_kc.UTF8String);
        probe_prepare_persist_dir(p_prefs.UTF8String);
    }
    NSString *p_file = [p_sup stringByAppendingPathComponent:@"hakios_r956_reboot_probe.txt"];
    bool ok_p = probe_write_file_fullsync(p_file.UTF8String, token);

    /* 同时向旧 r953 AppGroup 路径写对照金丝雀，以在 Boot #2 实证 containermanagerd 是否清零旧目录 */
    NSString *l_sup = [[NSString stringWithUTF8String:HAKIOS_PERSIST_LEGACY_PATH]
                       stringByAppendingPathComponent:@"Library/Application Support"];
    (void)[fm createDirectoryAtPath:l_sup withIntermediateDirectories:YES attributes:nil error:NULL];
    NSString *l_file = [l_sup stringByAppendingPathComponent:@"hakios_r956_legacy_canary.txt"];
    bool ok_l = probe_write_file_fullsync(l_file.UTF8String, token);

    if (ok_p) {
        probe_log("R956_SR_REBOOT_WRITE_OK token=%s persist_ok=%d legacy_canary_written=%d path=%s",
                  token, (int)ok_p, (int)ok_l, p_file.UTF8String);
        return 0;
    }
    probe_log("R956_SR_REBOOT_WRITE_FAIL token=%s persist_ok=%d legacy_canary_written=%d",
              token, (int)ok_p, (int)ok_l);
    return 3;
}

static int
run_sr_reboot_verify(const char *token, bool do_cleanup)
{
    if (token == NULL || token[0] == '\0') {
        probe_log("R956_SR_REBOOT_VERIFY_FAIL reason=empty_token");
        return 2;
    }
    NSFileManager *fm = [NSFileManager defaultManager];
    NSString *p_base = [NSString stringWithUTF8String:HAKIOS_PERSIST_APPGROUP_PATH];
    NSString *p_file = [p_base stringByAppendingPathComponent:@"Library/Application Support/hakios_r956_reboot_probe.txt"];
    NSString *got_p = [NSString stringWithContentsOfFile:p_file encoding:NSUTF8StringEncoding error:NULL];
    bool persist_ok = (got_p != nil && [got_p isEqualToString:[NSString stringWithUTF8String:token]]);

    NSString *l_file = [[NSString stringWithUTF8String:HAKIOS_PERSIST_LEGACY_PATH]
                        stringByAppendingPathComponent:@"Library/Application Support/hakios_r956_legacy_canary.txt"];
    bool legacy_alive = [fm fileExistsAtPath:l_file];

    NSString *sr_prefs = [p_base stringByAppendingPathComponent:@"Library/Preferences/group.com.liguangming.Shadowrocket.plist"];
    NSString *sr_kc = [p_base stringByAppendingPathComponent:@"Library/Keychains/sr_kc_v1.plist"];
    struct stat st_pr, st_kc;
    long long pr_sz = (stat(sr_prefs.UTF8String, &st_pr) == 0) ? (long long)st_pr.st_size : -1LL;
    long long kc_sz = (stat(sr_kc.UTF8String, &st_kc) == 0) ? (long long)st_kc.st_size : -1LL;
    NSArray *top_entries = [fm contentsOfDirectoryAtPath:p_base error:NULL];

    if (do_cleanup) {
        (void)[fm removeItemAtPath:p_file error:NULL];
        (void)[fm removeItemAtPath:l_file error:NULL];
    }

    if (persist_ok) {
        probe_log("R956_SR_REBOOT_VERIFY_OK token=%s persist_file=1 legacy_canary=%d sr_prefs_bytes=%lld sr_kc_bytes=%lld entries=%lu",
                  token, (int)legacy_alive, pr_sz, kc_sz, (unsigned long)(top_entries ? top_entries.count : 0));
        return 0;
    }
    probe_log("R956_SR_REBOOT_VERIFY_FAIL token=%s persist_file=0 legacy_canary=%d sr_prefs_bytes=%lld sr_kc_bytes=%lld got=%s",
              token, (int)legacy_alive, pr_sz, kc_sz, got_p ? got_p.UTF8String : "(nil)");
    return 4;
}

static uint64_t
probe_fnv1a64(const char *s)
{
    uint64_t h = 14695981039346656037ULL;
    if (s == NULL) {
        return h;
    }
    for (const unsigned char *p = (const unsigned char *)s; *p != 0u; ++p) {
        h ^= (uint64_t)(*p);
        h *= 1099511628211ULL;
    }
    return h;
}

static int
run_myrtle_diag(void)
{
    /* 1. 只读校验 MGCopyAnswer("UniqueDeviceID") 跨重启稳定性（0 PrivateFrameworks 链接） */
    size_t udid_len = 0u;
    uint64_t udid_hash = 0ULL;
    void *mg_h = dlopen("/usr/lib/libMobileGestalt.dylib", RTLD_LAZY);
    if (mg_h != NULL) {
        CFTypeRef (*fn_mg)(CFStringRef) = dlsym(mg_h, "MGCopyAnswer");
        if (fn_mg != NULL) {
            CFTypeRef ans = fn_mg(CFSTR("UniqueDeviceID"));
            if (ans != NULL) {
                if (CFGetTypeID(ans) == CFStringGetTypeID()) {
                    NSString *u = (__bridge NSString *)ans;
                    if (u.UTF8String != NULL) {
                        udid_len = strlen(u.UTF8String);
                        udid_hash = probe_fnv1a64(u.UTF8String);
                    }
                }
                CFRelease(ans);
            }
        }
    }

    /* 2. 只读检查 Myrtle 偏好文件与 TweakInject 目录 */
    NSString *mp = @"/var/mobile/Library/Preferences/com.m4fn3.myrtle.prefs.plist";
    struct stat mst;
    bool prefs_exists = (stat(mp.UTF8String, &mst) == 0 && S_ISREG(mst.st_mode));
    long long prefs_bytes = prefs_exists ? (long long)mst.st_size : 0LL;
    unsigned long prefs_keys = 0UL;
    if (prefs_exists) {
        NSDictionary *d = [NSDictionary dictionaryWithContentsOfFile:mp];
        if ([d isKindOfClass:[NSDictionary class]]) {
            prefs_keys = (unsigned long)d.count;
            for (id k in d) {
                if ([k isKindOfClass:[NSString class]]) {
                    probe_log("myrtle_pref key=%s class=%s",
                              ((NSString *)k).UTF8String, object_getClassName(d[k]));
                }
            }
        }
    }
    NSFileManager *fm = [NSFileManager defaultManager];
    NSArray *tj = [fm contentsOfDirectoryAtPath:@"/var/jb/usr/lib/TweakInject" error:NULL];
    unsigned long plist_cnt = 0UL;
    for (id item in tj) {
        if ([item isKindOfClass:[NSString class]] && [(NSString *)item hasSuffix:@".plist"]) {
            plist_cnt++;
        }
    }
    probe_log("R956_MYRTLE_DIAG_OK udid_len=%zu udid_fnv64=%016llx prefs_exists=%d prefs_bytes=%lld prefs_keys=%lu tweak_plists=%lu",
              udid_len, (unsigned long long)udid_hash, (int)prefs_exists, prefs_bytes, prefs_keys, plist_cnt);
    return 0;
}

static void
probe_scan_bin_battery_strings(const char *tag, const char *path)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        probe_log("hud_scan[%s] open_failed errno=%d", tag, errno);
        return;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0) {
        close(fd);
        return;
    }
    size_t cap = (st.st_size > (off_t)(1024 * 1024)) ? (size_t)(1024 * 1024) : (size_t)st.st_size;
    unsigned char *buf = (unsigned char *)malloc(cap + 1u);
    if (buf == NULL) {
        close(fd);
        return;
    }
    ssize_t rd = read(fd, buf, cap);
    close(fd);
    if (rd <= 0) {
        free(buf);
        return;
    }
    size_t n = (size_t)rd;
    buf[n] = 0u;

    static const char *const kNeedles[] = {
        "Amperage", "InstantAmperage", "BatteryData", "PowerTelemetry",
        "AppleSmartBattery", "AppleARMPMU", "IOPMPowerSource", "gas-gauge",
        "IOService", "CurrentCapacity", "AverageCurrent", "AdapterPower",
        "ExternalConnected", "IsCharging", "RawCurrent", "BatteryPower",
        "SystemCurrent", "SystemLoad", "VirtualTemperature", "Watt", "mA",
    };
    NSMutableSet<NSString *> *seen = [NSMutableSet set];
    size_t emitted = 0u;
    size_t i = 0u;
    while (i < n && emitted < 28u) {
        while (i < n && (buf[i] < 0x20u || buf[i] > 0x7Eu)) {
            ++i;
        }
        size_t start = i;
        while (i < n && buf[i] >= 0x20u && buf[i] <= 0x7Eu) {
            ++i;
        }
        size_t slen = i - start;
        if (slen < 5u || slen > 96u) {
            continue;
        }
        char tmp[100];
        memcpy(tmp, buf + start, slen);
        tmp[slen] = '\0';
        bool hit = false;
        for (size_t k = 0u; k < sizeof(kNeedles) / sizeof(kNeedles[0]); ++k) {
            if (strstr(tmp, kNeedles[k]) != NULL) {
                hit = true;
                break;
            }
        }
        if (!hit) {
            continue;
        }
        NSString *ns = [NSString stringWithUTF8String:tmp];
        if (ns != nil && ![seen containsObject:ns]) {
            [seen addObject:ns];
            probe_log("hud_str[%s]: %s", tag, tmp);
            emitted++;
        }
    }
    free(buf);
}

static int
run_hud_diag(void)
{
    int smart_ok = 0, pmu_ok = 0;
    long long amp_v = 0LL, inst_v = 0LL;
    unsigned long bd_cnt = 0UL, pt_cnt = 0UL;
    void *io_h = dlopen("/System/Library/Frameworks/IOKit.framework/IOKit", RTLD_LAZY);
    if (io_h != NULL) {
        typedef uint32_t io_obj_t;
        CFMutableDictionaryRef (*fn_match)(const char *) = dlsym(io_h, "IOServiceMatching");
        io_obj_t (*fn_get)(uint32_t, CFDictionaryRef) = dlsym(io_h, "IOServiceGetMatchingService");
        int (*fn_props)(io_obj_t, CFMutableDictionaryRef *, CFAllocatorRef, uint32_t) =
            dlsym(io_h, "IORegistryEntryCreateCFProperties");
        int (*fn_rel)(io_obj_t) = dlsym(io_h, "IOObjectRelease");
        if (fn_match && fn_get && fn_props && fn_rel) {
            io_obj_t s_pmu = fn_get(0u, fn_match("AppleARMPMUCharger"));
            if (s_pmu != 0u) {
                pmu_ok = 1;
                fn_rel(s_pmu);
            }
            io_obj_t s_bat = fn_get(0u, fn_match("AppleSmartBattery"));
            if (s_bat != 0u) {
                smart_ok = 1;
                CFMutableDictionaryRef cf_props = NULL;
                if (fn_props(s_bat, &cf_props, kCFAllocatorDefault, 0u) == 0 && cf_props != NULL) {
                    NSDictionary *d = (__bridge_transfer NSDictionary *)cf_props;
                    id a = d[@"Amperage"];
                    id ia = d[@"InstantAmperage"];
                    id bd = d[@"BatteryData"];
                    id pt = d[@"PowerTelemetryData"];
                    if ([a isKindOfClass:[NSNumber class]]) amp_v = [(NSNumber *)a longLongValue];
                    if ([ia isKindOfClass:[NSNumber class]]) inst_v = [(NSNumber *)ia longLongValue];
                    if ([bd isKindOfClass:[NSDictionary class]]) bd_cnt = (unsigned long)[(NSDictionary *)bd count];
                    if ([pt isKindOfClass:[NSDictionary class]]) pt_cnt = (unsigned long)[(NSDictionary *)pt count];
                    int ext_v = [d[@"ExternalConnected"] isKindOfClass:[NSNumber class]] ? [d[@"ExternalConnected"] intValue] : -1;
                    int ext_cap_v = [d[@"ExternalChargeCapable"] isKindOfClass:[NSNumber class]] ? [d[@"ExternalChargeCapable"] intValue] : -1;
                    int chg_v = [d[@"IsCharging"] isKindOfClass:[NSNumber class]] ? [d[@"IsCharging"] intValue] : -1;
                    int inh_v = [d[@"PredictiveChargingInhibit"] isKindOfClass:[NSNumber class]] ? [d[@"PredictiveChargingInhibit"] intValue] : -1;
                    unsigned long ad_cnt = [d[@"AdapterDetails"] isKindOfClass:[NSDictionary class]] ? (unsigned long)[(NSDictionary *)d[@"AdapterDetails"] count] : 0UL;
                    long long volt_v = [d[@"Voltage"] isKindOfClass:[NSNumber class]] ? [d[@"Voltage"] longLongValue] : -1LL;
                    probe_log("hud_ioreg smart=1 pmu=%d amp=%lld inst_amp=%lld ext=%d ext_cap=%d chg=%d inh=%d volt=%lld bd_keys=%lu pt_keys=%lu ad_keys=%lu",
                              pmu_ok, amp_v, inst_v, ext_v, ext_cap_v, chg_v, inh_v, volt_v, bd_cnt, pt_cnt, ad_cnt);
                }
                fn_rel(s_bat);
            }
        }
    }
    /* Read-only inspection of /tmp/CTHermes/run entries and tail of CTHermesDiag.log (redacted) */
    NSFileManager *fm = [NSFileManager defaultManager];
    NSString *runDir = @"/tmp/CTHermes/run";
    NSArray *runItems = [fm contentsOfDirectoryAtPath:runDir error:NULL];
    probe_log("hud_ctrun count=%lu", runItems ? (unsigned long)runItems.count : 0UL);
    for (id it in runItems) {
        if (![it isKindOfClass:[NSString class]]) continue;
        NSString *nm = (NSString *)it;
        const char *cs = nm.UTF8String;
        if (cs == NULL) continue;
        NSString *fp = [runDir stringByAppendingPathComponent:nm];
        struct stat st;
        if (lstat(fp.UTF8String, &st) != 0) continue;
        probe_log("hud_ctrun_entry name=%s size=%lld mode=0%o", cs, (long long)st.st_size, (unsigned)(st.st_mode & 07777));
        if (S_ISREG(st.st_mode) && st.st_size > 0 && st.st_size <= 8192 &&
            strcasestr(cs, "auth") == NULL && strcasestr(cs, "token") == NULL &&
            strcasestr(cs, "key") == NULL && strcasestr(cs, "secret") == NULL) {
            int fd = open(fp.UTF8String, O_RDONLY | O_CLOEXEC);
            if (fd >= 0) {
                unsigned char raw[256];
                ssize_t rd = read(fd, raw, 240);
                close(fd);
                if (rd > 0) {
                    char txt[256];
                    for (ssize_t j = 0; j < rd; ++j) {
                        txt[j] = (raw[j] >= 0x20 && raw[j] <= 0x7e) ? (char)raw[j] : ' ';
                    }
                    txt[rd] = '\0';
                    probe_log("hud_ctrun_val[%s] %s", cs, txt);
                }
            }
        }
    }
    int dfd = open("/var/mobile/Library/Logs/CTHermesDiag.log", O_RDONLY | O_CLOEXEC);
    if (dfd >= 0) {
        struct stat dst;
        if (fstat(dfd, &dst) == 0 && S_ISREG(dst.st_mode) && dst.st_size > 0) {
            off_t start = dst.st_size > 4096 ? (dst.st_size - 4096) : 0;
            (void)lseek(dfd, start, SEEK_SET);
            char tail[4097];
            ssize_t rd = read(dfd, tail, 4096);
            if (rd > 0) {
                tail[rd] = '\0';
                NSString *s = [NSString stringWithUTF8String:tail];
                if (s != nil) {
                    NSArray<NSString *> *ls = [s componentsSeparatedByCharactersInSet:[NSCharacterSet newlineCharacterSet]];
                    NSMutableArray<NSString *> *nonEmpty = [NSMutableArray array];
                    for (NSString *ln in ls) {
                        if (ln.length > 0) [nonEmpty addObject:ln];
                    }
                    NSUInteger n = nonEmpty.count;
                    NSUInteger lo = n > 15 ? (n - 15) : 0;
                    for (NSUInteger i = lo; i < n; ++i) {
                        const char *ls_c = nonEmpty[i].UTF8String;
                        if (ls_c == NULL) continue;
                        if (strcasestr(ls_c, "activation") != NULL || strcasestr(ls_c, "token") != NULL ||
                            strcasestr(ls_c, "secret") != NULL || strcasestr(ls_c, "pass") != NULL) {
                            probe_log("hud_diaglog[%lu] <redacted>", (unsigned long)i);
                        } else {
                            probe_log("hud_diaglog[%lu] %.180s", (unsigned long)i, ls_c);
                        }
                    }
                }
            }
        }
        close(dfd);
    }
    probe_scan_bin_battery_strings("CTHermesChargeTool", "/private/var/jb/usr/bin/CTHermesChargeTool");
    probe_scan_bin_battery_strings("CTHermesBatteryUI", "/var/jb/usr/lib/TweakInject/CTHermesBatteryUI.dylib");
    probe_log("R956_HUD_DIAG_OK smart_match=%d pmu_match=%d amp=%lld inst_amp=%lld bd_keys=%lu pt_keys=%lu",
              smart_ok, pmu_ok, amp_v, inst_v, bd_cnt, pt_cnt);
    return 0;
}

int
main(int argc, char **argv)
{
    @autoreleasepool {
        bool mode_diag_only = false;
        bool mode_keep = false;
        bool mode_cleanup_only = false;
        bool mode_keepalive = false;
        bool mode_myrtle_diag = false;
        bool mode_hud_diag = false;
        const char *sr_write_tok = NULL;
        const char *sr_verify_tok = NULL;
        int keepalive_secs = HAKIOS_VPN_KEEPALIVE_DEFAULT;
        for (int i = 1; i < argc; ++i) {
            if (strcmp(argv[i], "--diag") == 0) {
                mode_diag_only = true;
            } else if (strcmp(argv[i], "--keep") == 0) {
                mode_keep = true;
            } else if (strcmp(argv[i], "--cleanup") == 0) {
                mode_cleanup_only = true;
            } else if (strcmp(argv[i], "--myrtle-diag") == 0) {
                mode_myrtle_diag = true;
            } else if (strcmp(argv[i], "--hud-diag") == 0) {
                mode_hud_diag = true;
            } else if (strcmp(argv[i], "--sr-reboot-write") == 0 && i + 1 < argc) {
                sr_write_tok = argv[++i];
            } else if (strcmp(argv[i], "--sr-reboot-verify") == 0 && i + 1 < argc) {
                sr_verify_tok = argv[++i];
            } else if (strcmp(argv[i], "--keepalive") == 0) {
                mode_keepalive = true;
                if (i + 1 < argc && argv[i + 1][0] != '-') {
                    int v = atoi(argv[i + 1]);
                    if (v > 0) {
                        keepalive_secs = hakios_vpn_policy_clamp_keepalive(v);
                        ++i;
                    }
                }
            }
        }

        g_console_fd = open(PROBE_CONSOLE_PATH, O_WRONLY | O_NOCTTY);
        probe_log("start r956 vpn_e2e_probe diag=%d keep=%d cleanup=%d keepalive=%d secs=%d",
                  (int)mode_diag_only, (int)mode_keep, (int)mode_cleanup_only,
                  (int)mode_keepalive, keepalive_secs);

        if (sr_write_tok != NULL) {
            int rc = run_sr_reboot_write(sr_write_tok);
            if (g_console_fd >= 0) close(g_console_fd);
            return rc;
        }
        if (sr_verify_tok != NULL) {
            int rc = run_sr_reboot_verify(sr_verify_tok, mode_cleanup_only);
            if (g_console_fd >= 0) close(g_console_fd);
            return rc;
        }
        if (mode_myrtle_diag) {
            int rc = run_myrtle_diag();
            if (g_console_fd >= 0) close(g_console_fd);
            return rc;
        }
        if (mode_hud_diag) {
            int rc = run_hud_diag();
            if (g_console_fd >= 0) close(g_console_fd);
            return rc;
        }

        if (mode_keepalive) {
            int rc = run_keepalive(keepalive_secs);
            if (g_console_fd >= 0) close(g_console_fd);
            return rc;
        }

        run_diagnostics();
        if (mode_diag_only) {
            probe_log("diag complete");
            if (g_console_fd >= 0) close(g_console_fd);
            return 0;
        }

        id mc_conn = get_mc_connection();
        if (mc_conn == nil) {
            probe_log("R953_VPN_E2E_FAIL reason=mc_connection_nil");
            if (g_console_fd >= 0) close(g_console_fd);
            return 2;
        }

        NSString *target_id = @PROBE_PROFILE_ID;
        if (mode_cleanup_only) {
            bool ok = remove_test_profile(mc_conn, target_id);
            if (ok) {
                probe_log("R953_VPN_E2E_CLEANUP_OK id=%s", PROBE_PROFILE_ID);
            } else {
                probe_log("R953_VPN_E2E_FAIL reason=cleanup_leftover");
            }
            if (g_console_fd >= 0) close(g_console_fd);
            return ok ? 0 : 5;
        }

        /* 清理历史残留 */
        if (mc_has_profile(mc_conn, target_id)) {
            probe_log("pre-clean existing test profile %s", PROBE_PROFILE_ID);
            (void)remove_test_profile(mc_conn, target_id);
        }

        NSData *profile_data = build_test_vpn_mobileconfig();
        if (profile_data == nil || profile_data.length == 0) {
            probe_log("R953_VPN_E2E_FAIL reason=profile_data_empty");
            if (g_console_fd >= 0) close(g_console_fd);
            return 3;
        }
        probe_log("built test .mobileconfig bytes=%lu", (unsigned long)profile_data.length);

        /* Step A: 验证 Safari/Purgatory 入队 + 出队 + 清理（非致命，记录日志） */
        safari_queue_and_purgatory_test(mc_conn, profile_data);

        /* Step B: 真实提交 profiled 安装含 VPN payload 的 .mobileconfig */
        SEL sel_install = sel_registerName("installProfileData:options:outError:");
        if (![mc_conn respondsToSelector:sel_install]) {
            probe_log("R953_VPN_E2E_FAIL reason=no_install_selector");
            if (g_console_fd >= 0) close(g_console_fd);
            return 4;
        }
        NSError *inst_err = nil;
        NSString *installed_id = ((id (*)(id, SEL, id, id, NSError **))objc_msgSend)(
            mc_conn, sel_install, profile_data, nil, &inst_err);
        if (installed_id == nil || inst_err != nil) {
            log_nserror_chain("installProfileData", inst_err);
            probe_log("R953_VPN_E2E_FAIL reason=install_failed id=%s",
                      installed_id ? installed_id.UTF8String : "(nil)");
            if (g_console_fd >= 0) close(g_console_fd);
            return 10;
        }
        probe_log("R953_VPN_E2E_INSTALL_OK id=%s", installed_id.UTF8String);

        /* Step C: 双源持久化回读（MCProfileConnection + NEConfigurationManager + 磁盘） */
        bool in_mc = mc_has_profile(mc_conn, installed_id);
        int ne_total = 0;
        bool in_ne = ne_query_has_vpn(@PROBE_VPN_NAME, &ne_total);
        bool on_disk = disk_has_profile_stub();
        probe_log("persist check: in_mc=%d in_ne=%d on_disk=%d ne_total=%d",
                  (int)in_mc, (int)in_ne, (int)on_disk, ne_total);
        if (!in_mc || !in_ne) {
            probe_log("R953_VPN_E2E_FAIL reason=persist_mismatch in_mc=%d in_ne=%d on_disk=%d",
                      (int)in_mc, (int)in_ne, (int)on_disk);
            if (!mode_keep) {
                (void)remove_test_profile(mc_conn, installed_id);
            }
            if (g_console_fd >= 0) close(g_console_fd);
            return 11;
        }
        probe_log("R953_VPN_E2E_PERSIST_OK id=%s vpn=%s disk=%d",
                  installed_id.UTF8String, PROBE_VPN_NAME, (int)on_disk);

        /* Step D: 自动卸载清理（--keep 时保留供 UI 截图，稍后用 --cleanup 清理） */
        if (!mode_keep) {
            bool cleaned = remove_test_profile(mc_conn, installed_id);
            if (!cleaned) {
                probe_log("R953_VPN_E2E_FAIL reason=cleanup_failed");
                if (g_console_fd >= 0) close(g_console_fd);
                return 12;
            }
            probe_log("R953_VPN_E2E_CLEANUP_OK id=%s", installed_id.UTF8String);
        } else {
            probe_log("keep=1: leaving test profile installed for UI inspection; run --cleanup after");
        }

        if (g_console_fd >= 0) {
            close(g_console_fd);
        }
        return 0;
    }
}

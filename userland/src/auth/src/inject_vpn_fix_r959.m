// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * inject_vpn_fix_r959.m — r959 libhakios.vpnfix.dylib (/redwood/o)
 *
 * Preserves 100% of r953/r956 VPN + .mobileconfig + Shadowrocket persistence
 * across profiled / nehelper / coreauthd / Preferences / followupd, while
 * replacing the hardcoded "isPasscodeSet=NO / MKB=3" stubs with the real r959
 * PBKDF2-HMAC-SHA256 passcode vault bridge (hakios_auth_mkb_mc.m).
 *
 * When no passcode is set -> 100% identical behavior to r956/r958.
 * When a passcode IS set  -> real passcode verification/change/screen-type
 *   works across Preferences, profiled, coreauthd, while VPN/profile save in
 *   nehelper continues to work seamlessly without regression.
 *
 * Linked libraries: ONLY CoreFoundation + libobjc + libSystem (0 PrivateFrameworks,
 * 0 dyld interposition, 0 private retain-count APIs).
 */
#include <Block.h>
#include <CoreFoundation/CoreFoundation.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <libkern/OSCacheControl.h>
#include <limits.h>
#include <mach-o/dyld.h>
#include <mach/mach.h>
#include <mach/vm_map.h>
#include <mach/vm_page_size.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include "hakios_vpn_ops.h"
#include "hakios_vpn_policy.h"
#include "hakios_auth_core.h"
#include "hakios_auth_mkb_mc.h"

#ifndef O_CLOEXEC
#define O_CLOEXEC 0x1000000
#endif

#define HAKIOS_VPN_CONSOLE_PATH "/dev/console"
#define HAKIOS_VPN_MC_PATH \
    "/System/Library/PrivateFrameworks/ManagedConfiguration.framework/ManagedConfiguration"
#define HAKIOS_VPN_NE_PATH \
    "/System/Library/Frameworks/NetworkExtension.framework/NetworkExtension"
#define HAKIOS_VPN_SHAREDUTILS_PATH \
    "/System/Library/Frameworks/LocalAuthentication.framework/Support/SharedUtils.framework/SharedUtils"

#define HAKIOS_VPN_NOTIFY_NEHELPER_INIT "com.apple.networkextension.nehelper-init"
#define HAKIOS_VPN_NOTIFY_NE_APPS_CHANGED "com.apple.networkextension.apps-changed"
#define HAKIOS_VPN_NOTIFY_FIRST_UNLOCK "com.apple.mobile.keybagd.first_unlock"

/* Preserve r953/r956 marker + add r959 auth-aware marker for build/audit gates */
const char kHakiosVpnFixMarker[] =
    "hakios-vpn: r953 armed (profiled+nehelper+coreauthd+Preferences+followupd)";
const char kHakiosVpnR959AuthMarker[] =
    "hakios-vpn: r959 passcode-aware bridge armed";

static int g_vpn_console_fd = -1;
static unsigned g_vpn_log_used = 0u;
static const char *g_vpn_prog = "unknown";
static struct hakios_vpn_notify_ops g_vpn_notify_ops;
static int g_vpn_notify_ops_ready = 0;

static void __attribute__((format(printf, 1, 2)))
hakios_vpn_log(const char *fmt, ...)
{
    if (!hakios_vpn_policy_log_quota_ok(&g_vpn_log_used, HAKIOS_VPN_LOG_QUOTA)) {
        return;
    }
    int fd = __atomic_load_n(&g_vpn_console_fd, __ATOMIC_ACQUIRE);
    if (fd < 0) {
        return;
    }
    char msg[256];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    if (n <= 0) {
        return;
    }
    char line[320];
    int len = snprintf(line, sizeof(line), "hakios-vpn[%s]: %.*s\n",
                       g_vpn_prog, n < (int)sizeof(msg) ? n : (int)sizeof(msg) - 1, msg);
    if (len <= 0) {
        return;
    }
    if ((size_t)len > sizeof(line)) {
        len = (int)sizeof(line);
    }
    (void)write(fd, line, (size_t)len);
}

static int
hakios_vpn_notify_post_dyn(const char *name)
{
    if (name == NULL || !g_vpn_notify_ops_ready || g_vpn_notify_ops.post == NULL) {
        return -1;
    }
    return g_vpn_notify_ops.post(name);
}

static bool
hakios_vpn_path_contains(const char *path, const char *needle)
{
    return path != NULL && needle != NULL && strstr(path, needle) != NULL;
}

static bool
hakios_vpn_imp_from_image(IMP imp, const char *needle)
{
    if (imp == NULL || needle == NULL) {
        return false;
    }
    Dl_info info;
    memset(&info, 0, sizeof(info));
    if (dladdr((void *)imp, &info) == 0) {
        return false;
    }
    return hakios_vpn_path_contains(info.dli_fname, needle);
}

static void
hakios_vpn_noop_method(id self, SEL _cmd)
{
    (void)self;
    (void)_cmd;
}

static BOOL
hakios_vpn_return_no(id self, SEL _cmd)
{
    (void)self;
    (void)_cmd;
    return NO;
}

static int
hakios_vpn_replace_class_method(Class cls, const char *selector_name,
                                IMP replacement, const char *image_needle)
{
    if (cls == Nil || selector_name == NULL || replacement == NULL) {
        return 0;
    }
    Method m = class_getClassMethod(cls, sel_registerName(selector_name));
    if (m == NULL) {
        return 0;
    }
    IMP old = method_getImplementation(m);
    if (old == NULL || old == replacement) {
        return 0;
    }
    if (!hakios_vpn_imp_from_image(old, image_needle)) {
        return 0;
    }
    (void)method_setImplementation(m, replacement);
    return 1;
}

static int
hakios_vpn_arm_keybag_assertion(void)
{
    Class kb = objc_getClass("MCKeybagUnlockAssertion");
    if (kb == Nil) {
        return 0;
    }
    int ok = 0;
    ok += hakios_vpn_replace_class_method(kb, "holdAssertion",
                                          (IMP)hakios_vpn_noop_method, "profiled");
    ok += hakios_vpn_replace_class_method(kb, "releaseAssertion",
                                          (IMP)hakios_vpn_noop_method, "profiled");
    return ok;
}

/* ModuleACM error remapping when no SEP is present */
static IMP g_la_orig_internal_error_msg = NULL;
static IMP g_la_orig_internal_error_msg_sub = NULL;

static bool
hakios_vpn_objc_is_nsstring(id obj)
{
    if (obj == nil) {
        return false;
    }
    Class nsstr = objc_getClass("NSString");
    if (nsstr == Nil) {
        return false;
    }
    return ((BOOL (*)(id, SEL, Class))objc_msgSend)(
        obj, sel_registerName("isKindOfClass:"), nsstr) ? true : false;
}

static id
hakios_vpn_la_build_passcode_not_set_err(void)
{
    Class err_cls = objc_getClass("LAErrorHelper");
    if (err_cls == Nil) {
        (void)dlopen(HAKIOS_VPN_SHAREDUTILS_PATH, RTLD_LAZY | RTLD_GLOBAL);
        err_cls = objc_getClass("LAErrorHelper");
    }
    if (err_cls == Nil) {
        return nil;
    }
    return ((id (*)(id, SEL, long, id))objc_msgSend)(
        (id)err_cls, sel_registerName("errorWithCode:message:"),
        (long)HAKIOS_VPN_LA_ERR_PASSCODE_NOT_SET,
        (id)CFSTR("Passcode not set."));
}

static bool
hakios_vpn_la_message_is_acm(id message)
{
    if (!hakios_vpn_objc_is_nsstring(message)) {
        return false;
    }
    const char *utf8 = ((const char *(*)(id, SEL))objc_msgSend)(
        message, sel_registerName("UTF8String"));
    return hakios_vpn_policy_la_message_is_acm_failure(utf8);
}

static id
hakios_vpn_la_internal_error_compat(id self_cls, SEL _cmd, id message)
{
    if (hakios_vpn_la_message_is_acm(message) &&
        !hakios_passcode_is_set(hakios_auth_default_paths())) {
        id err = hakios_vpn_la_build_passcode_not_set_err();
        if (err != nil) {
            return err;
        }
    }
    if (g_la_orig_internal_error_msg != NULL) {
        return ((id (*)(id, SEL, id))g_la_orig_internal_error_msg)(self_cls, _cmd, message);
    }
    return nil;
}

static id
hakios_vpn_la_internal_error_sub_compat(id self_cls, SEL _cmd, id message, id suberror)
{
    if (hakios_vpn_la_message_is_acm(message) &&
        !hakios_passcode_is_set(hakios_auth_default_paths())) {
        id err = hakios_vpn_la_build_passcode_not_set_err();
        if (err != nil) {
            return err;
        }
    }
    if (g_la_orig_internal_error_msg_sub != NULL) {
        return ((id (*)(id, SEL, id, id))g_la_orig_internal_error_msg_sub)(
            self_cls, _cmd, message, suberror);
    }
    return nil;
}

static int
hakios_vpn_arm_la_error_remap(void)
{
    Class cls = objc_getClass("LAErrorHelper");
    if (cls == Nil) {
        (void)dlopen(HAKIOS_VPN_SHAREDUTILS_PATH, RTLD_LAZY | RTLD_GLOBAL);
        cls = objc_getClass("LAErrorHelper");
    }
    if (cls == Nil) {
        return 0;
    }
    int ok = 0;
    Method m1 = class_getClassMethod(cls, sel_registerName("internalErrorWithMessage:"));
    if (m1 != NULL) {
        IMP old = method_getImplementation(m1);
        if (old != NULL && old != (IMP)hakios_vpn_la_internal_error_compat &&
            hakios_vpn_imp_from_image(old, "SharedUtils")) {
            g_la_orig_internal_error_msg = old;
            (void)method_setImplementation(m1, (IMP)hakios_vpn_la_internal_error_compat);
            ++ok;
        }
    }
    Method m2 = class_getClassMethod(cls, sel_registerName("internalErrorWithMessage:suberror:"));
    if (m2 != NULL) {
        IMP old = method_getImplementation(m2);
        if (old != NULL && old != (IMP)hakios_vpn_la_internal_error_sub_compat &&
            hakios_vpn_imp_from_image(old, "SharedUtils")) {
            g_la_orig_internal_error_msg_sub = old;
            (void)method_setImplementation(m2, (IMP)hakios_vpn_la_internal_error_sub_compat);
            ++ok;
        }
    }
    return ok;
}

static void
hakios_vpn_run_bool_block(void *ctx)
{
    void (^blk)(BOOL) = (void (^)(BOOL))ctx;
    if (blk != NULL) {
        blk(YES);
        Block_release(blk);
    }
}

static void
hakios_vpn_ne_prompt_la_compat(id self, SEL _cmd, id reason,
                               dispatch_queue_t queue,
                               void (^completion_handler)(BOOL))
{
    (void)self; (void)_cmd; (void)reason;
    if (completion_handler == NULL) {
        return;
    }
    void (^copied)(BOOL) = Block_copy(completion_handler);
    if (copied == NULL) {
        return;
    }
    if (queue != NULL) {
        dispatch_async_f(queue, (void *)copied, hakios_vpn_run_bool_block);
    } else {
        hakios_vpn_run_bool_block((void *)copied);
    }
}

static int
hakios_vpn_arm_ne_user_notification(void)
{
    Class ne = objc_getClass("NEUserNotification");
    if (ne == Nil) {
        (void)dlopen(HAKIOS_VPN_NE_PATH, RTLD_LAZY | RTLD_GLOBAL);
        ne = objc_getClass("NEUserNotification");
    }
    if (ne == Nil) {
        return 0;
    }
    int ok = 0;
    ok += hakios_vpn_replace_class_method(
        ne, "shouldPromptForLocalAuthentication",
        (IMP)hakios_vpn_return_no, "NetworkExtension");
    ok += hakios_vpn_replace_class_method(
        ne, "promptForLocalAuthenticationWithReason:completionQueue:completionHandler:",
        (IMP)hakios_vpn_ne_prompt_la_compat, "NetworkExtension");
    return ok;
}

static int32_t
hakios_vpn_screen_lock_compat(mach_port_t port, uint8_t *out1, uint8_t *out2)
{
    const struct hakios_auth_paths *p = hakios_auth_default_paths();
    int st = hakios_auth_get_mkb_lock_state(p, hakios_auth_monotonic_ms(), NULL);
    bool locked = (st == HAKIOS_MKB_STATE_LOCKED);
    bool has_pc = (st != HAKIOS_MKB_STATE_DISABLED);
    (void)port;
    if (out1 != NULL) {
        *out1 = locked ? 1u : 0u;
    }
    if (out2 != NULL) {
        *out2 = has_pc ? 1u : 0u;
    }
    return 0;
}

static int
hakios_vpn_arm_screen_lock_status(void)
{
    return hakios_auth_redirect_c_symbol(
        "MCSBGetScreenLockStatus", HAKIOS_VPN_MC_PATH,
        "ManagedConfiguration", "profiled",
        (const void *)&hakios_vpn_screen_lock_compat, true);
}

static IMP g_nehelper_orig_init_with_first_message = NULL;
static volatile int g_nehelper_first_unlock_posted = 0;

static id
hakios_vpn_nehelper_init_compat(id self, SEL _cmd, id first_message)
{
    id ret = nil;
    if (g_nehelper_orig_init_with_first_message != NULL) {
        ret = ((id (*)(id, SEL, id))g_nehelper_orig_init_with_first_message)(
            self, _cmd, first_message);
    }
    if (__atomic_exchange_n(&g_nehelper_first_unlock_posted, 1, __ATOMIC_SEQ_CST) == 0) {
        (void)hakios_vpn_notify_post_dyn(HAKIOS_VPN_NOTIFY_FIRST_UNLOCK);
    }
    return ret;
}

static int
hakios_vpn_arm_nehelper_xpc(void)
{
    Class cls = objc_getClass("NEHelperSourceAppInfo");
    if (cls == Nil) {
        return 0;
    }
    Method m = class_getInstanceMethod(cls, sel_registerName("initWithFirstMessage:"));
    if (m == NULL) {
        return 0;
    }
    IMP old = method_getImplementation(m);
    if (old == NULL || old == (IMP)hakios_vpn_nehelper_init_compat) {
        return 0;
    }
    if (!hakios_vpn_imp_from_image(old, "nehelper")) {
        return 0;
    }
    g_nehelper_orig_init_with_first_message = old;
    (void)method_setImplementation(m, (IMP)hakios_vpn_nehelper_init_compat);
    return 1;
}

static void
hakios_vpn_resolve_notify_ops(void)
{
    g_vpn_notify_ops.register_check = dlsym(RTLD_DEFAULT, "notify_register_check");
    g_vpn_notify_ops.set_state = dlsym(RTLD_DEFAULT, "notify_set_state");
    g_vpn_notify_ops.post = dlsym(RTLD_DEFAULT, "notify_post");
    g_vpn_notify_ops.cancel = dlsym(RTLD_DEFAULT, "notify_cancel");
    g_vpn_notify_ops_ready = 1;
}

__attribute__((constructor))
static void
hakios_vpn_fix_init(void)
{
    if (hakios_vpn_policy_disabled(getenv(HAKIOS_VPN_KILL_ENV)) ||
        hakios_vpn_policy_disabled(getenv(HAKIOS_VPN_KILL_ENV_R952)) ||
        hakios_vpn_policy_disabled(getenv(HAKIOS_VPN_KILL_ENV_LEGACY))) {
        return;
    }
    const char *prog = getprogname();
    if (!hakios_vpn_policy_process_allowed(prog)) {
        return;
    }
    g_vpn_prog = hakios_vpn_policy_basename(prog);
    int fd = open(HAKIOS_VPN_CONSOLE_PATH, O_WRONLY | O_NOCTTY | O_CLOEXEC);
    if (fd >= 0) {
        __atomic_store_n(&g_vpn_console_fd, fd, __ATOMIC_RELEASE);
    }

    if (hakios_vpn_policy_needs_boot_setup(prog)) {
        bool is_root = (geteuid() == 0);
        size_t dirs = hakios_vpn_ensure_all_dirs(NULL, is_root);
        size_t persist = hakios_vpn_ensure_persist_dirs(NULL, is_root);
        (void)hakios_auth_ensure_dirs(hakios_auth_default_paths(), is_root);
        hakios_vpn_resolve_notify_ops();
        size_t notifies = hakios_vpn_post_all_notifies(&g_vpn_notify_ops);
        /* Refresh passcode/lock notify state to reflect real persistent vault */
        const struct hakios_auth_paths *ap = hakios_auth_default_paths();
        bool pc_set = hakios_passcode_is_set(ap);
        int mkb_st = hakios_auth_get_mkb_lock_state(ap, hakios_auth_monotonic_ms(), NULL);
        if (pc_set) {
            hakios_auth_broadcast_state(true, (mkb_st == HAKIOS_MKB_STATE_LOCKED), false);
        }
        hakios_vpn_log("init pid=%d euid=%d dirs=%zu persist=%zu notify=%zu pc=%d",
                       (int)getpid(), (int)geteuid(), dirs, persist, notifies, pc_set ? 1 : 0);
    }

    if (strcmp(g_vpn_prog, "profiled") == 0) {
        int kb = hakios_vpn_arm_keybag_assertion();
        struct hakios_auth_mkb_mc_stats s = hakios_auth_arm_mkb_and_mc(true, true, false, true);
        int sb = hakios_vpn_arm_screen_lock_status();
        hakios_vpn_log("r959 armed profiled kb=%d mkb=%d mc=%d/%d sb=%d",
                       kb, s.mkb_hooks, s.mc_conn_hooks, s.mc_mgr_hooks, sb);
    } else if (strcmp(g_vpn_prog, "nehelper") == 0) {
        int hooked = hakios_vpn_arm_nehelper_xpc();
        int neauth = hakios_vpn_arm_ne_user_notification();
        struct hakios_auth_mkb_mc_stats s = hakios_auth_arm_mkb_and_mc(true, true, false, true);
        (void)hakios_vpn_notify_post_dyn(HAKIOS_VPN_NOTIFY_NEHELPER_INIT);
        (void)hakios_vpn_notify_post_dyn(HAKIOS_VPN_NOTIFY_NE_APPS_CHANGED);
        hakios_vpn_log("r959 armed nehelper ne=%d/%d mkb=%d mc=%d/%d",
                       hooked, neauth, s.mkb_hooks, s.mc_conn_hooks, s.mc_mgr_hooks);
    } else if (strcmp(g_vpn_prog, "coreauthd") == 0) {
        struct hakios_auth_mkb_mc_stats s = hakios_auth_arm_mkb_and_mc(true, true, true, true);
        int lerr = hakios_vpn_arm_la_error_remap();
        hakios_vpn_log("r959 armed coreauthd mkb=%d mc=%d/%d la=%d lerr=%d",
                       s.mkb_hooks, s.mc_conn_hooks, s.mc_mgr_hooks, s.la_hooks, lerr);
    } else if (strcmp(g_vpn_prog, "Preferences") == 0) {
        /* Keep Preferences launch fast: defer heavy dlopen, only arm loaded symbols + NE bypass */
        struct hakios_auth_mkb_mc_stats s = hakios_auth_arm_mkb_and_mc(true, true, false, true);
        int neauth = hakios_vpn_arm_ne_user_notification();
        hakios_vpn_log("r959 armed Preferences mkb=%d mc=%d/%d ne=%d",
                       s.mkb_hooks, s.mc_conn_hooks, s.mc_mgr_hooks, neauth);
    } else if (strcmp(g_vpn_prog, "followupd") == 0) {
        struct hakios_auth_mkb_mc_stats s = hakios_auth_arm_mkb_and_mc(true, true, false, true);
        hakios_vpn_log("r959 armed followupd mkb=%d mc=%d/%d",
                       s.mkb_hooks, s.mc_conn_hooks, s.mc_mgr_hooks);
    }
}

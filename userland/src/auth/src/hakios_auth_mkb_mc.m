// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * hakios_auth_mkb_mc.m — Shared r959 MobileKeyBag + ManagedConfiguration +
 * LocalAuthentication Passcode Hook Bridge.
 *
 * Strictly links ONLY CoreFoundation + libobjc + libSystem (0 PrivateFrameworks,
 * 0 dyld interposition, 0 private retain-count APIs).
 */
#include "hakios_auth_core.h"
#include "hakios_auth_mkb_mc.h"

#include <CoreFoundation/CoreFoundation.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <libkern/OSCacheControl.h>
#include <mach/mach.h>
#include <mach/vm_map.h>
#include <mach/vm_page_size.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int g_mc_console_fd = -2;
static unsigned g_mc_log_cnt = 0u;

static void __attribute__((format(printf, 1, 2)))
mkb_mc_log(const char *fmt, ...)
{
    unsigned idx = __atomic_fetch_add(&g_mc_log_cnt, 1u, __ATOMIC_RELAXED);
    if (idx >= 80u) {
        return;
    }
    int fd = __atomic_load_n(&g_mc_console_fd, __ATOMIC_ACQUIRE);
    if (fd == -2) {
        fd = open("/dev/console", O_WRONLY | O_NOCTTY | O_CLOEXEC);
        int expected = -2;
        if (!__atomic_compare_exchange_n(&g_mc_console_fd, &expected, fd, false,
                                         __ATOMIC_RELEASE, __ATOMIC_ACQUIRE)) {
            if (fd >= 0) {
                close(fd);
            }
            fd = expected;
        }
    }
    if (fd < 0) {
        return;
    }
    const char *prog = getprogname();
    if (prog == NULL) prog = "auth";
    const char *base = strrchr(prog, '/');
    base = (base != NULL) ? (base + 1) : prog;
    char msg[200];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    if (n <= 0) {
        return;
    }
    char line[256];
    int len = snprintf(line, sizeof(line), "hakios-auth-mc[%s]: %.*s\n",
                       base, n < (int)sizeof(msg) ? n : (int)sizeof(msg) - 1, msg);
    if (len > 0) {
        if ((size_t)len > sizeof(line)) len = (int)sizeof(line);
        (void)write(fd, line, (size_t)len);
    }
}

#define HAKIOS_MKB_PATH \
    "/System/Library/PrivateFrameworks/MobileKeyBag.framework/MobileKeyBag"
#define HAKIOS_MC_PATH \
    "/System/Library/PrivateFrameworks/ManagedConfiguration.framework/ManagedConfiguration"
#define HAKIOS_LA_SHAREDUTILS_PATH \
    "/System/Library/Frameworks/LocalAuthentication.framework/Support/SharedUtils.framework/SharedUtils"

typedef uint32_t (*fn_notify_register_check_t)(const char *, int *);
typedef uint32_t (*fn_notify_set_state_t)(int, uint64_t);
typedef uint32_t (*fn_notify_post_t)(const char *);
typedef uint32_t (*fn_notify_cancel_t)(int);

static pthread_once_t g_paths_once = PTHREAD_ONCE_INIT;
static struct hakios_auth_paths g_auth_paths;

static void
init_default_paths_once(void)
{
    hakios_auth_paths_init(&g_auth_paths, NULL);
}

const struct hakios_auth_paths *
hakios_auth_default_paths(void)
{
    pthread_once(&g_paths_once, init_default_paths_once);
    return &g_auth_paths;
}

static void
post_notify_with_state(const char *name, bool set_state, uint64_t val)
{
    if (name == NULL) {
        return;
    }
    fn_notify_register_check_t fn_reg = (fn_notify_register_check_t)dlsym(RTLD_DEFAULT, "notify_register_check");
    fn_notify_set_state_t fn_set = (fn_notify_set_state_t)dlsym(RTLD_DEFAULT, "notify_set_state");
    fn_notify_post_t fn_post = (fn_notify_post_t)dlsym(RTLD_DEFAULT, "notify_post");
    fn_notify_cancel_t fn_cancel = (fn_notify_cancel_t)dlsym(RTLD_DEFAULT, "notify_cancel");
    int tok = -1;
    if (set_state && fn_reg != NULL && fn_reg(name, &tok) == 0 && tok >= 0) {
        if (fn_set != NULL) {
            (void)fn_set(tok, val);
        }
    }
    if (fn_post != NULL) {
        (void)fn_post(name);
    }
    if (tok >= 0 && fn_cancel != NULL) {
        (void)fn_cancel(tok);
    }
}

void
hakios_auth_broadcast_state(bool passcode_set, bool locked, bool passcode_changed)
{
    post_notify_with_state(HAKIOS_AUTH_NOTIFY_FIRST_UL, true, 1ULL);
    post_notify_with_state(HAKIOS_AUTH_NOTIFY_PASSCODE, true, passcode_set ? 1ULL : 0ULL);
    post_notify_with_state(HAKIOS_AUTH_NOTIFY_LOCK, true, locked ? 1ULL : 0ULL);
    if (passcode_changed) {
        post_notify_with_state(HAKIOS_AUTH_NOTIFY_MC_PC, false, 0ULL);
    }
    post_notify_with_state(HAKIOS_AUTH_NOTIFY_CHANGED, false, 0ULL);
}

/* ========================================================================= */
/* Low-level arm64 Trampoline & ObjC Swizzle Helpers                         */
/* ========================================================================= */

static bool
path_contains(const char *path, const char *needle)
{
    return path != NULL && needle != NULL && strstr(path, needle) != NULL;
}

static bool
imp_from_image(IMP imp, const char *needle)
{
    if (imp == NULL || needle == NULL) {
        return false;
    }
    Dl_info info;
    memset(&info, 0, sizeof(info));
    if (dladdr((void *)imp, &info) == 0) {
        return false;
    }
    return path_contains(info.dli_fname, needle);
}

static void
build_abs_tramp(uint32_t out[4], uint64_t hook_addr)
{
    out[0] = 0x58000050u; /* ldr x16, #8 */
    out[1] = 0xd61f0200u; /* br x16 */
    out[2] = (uint32_t)(hook_addr & 0xffffffffu);
    out[3] = (uint32_t)((hook_addr >> 32) & 0xffffffffu);
}

static int
install_tramp_at(const void *target_addr, const uint32_t insns[4])
{
    if (target_addr == NULL || insns == NULL) {
        return 0;
    }
    /* Avoid double-patching identical trampoline */
    if (memcmp(target_addr, insns, 16u) == 0) {
        return 1;
    }
    uintptr_t target = (uintptr_t)target_addr;
    size_t page_sz = (size_t)vm_page_size;
    if (page_sz == 0u) {
        page_sz = 16384u;
    }
    uintptr_t page_base = target & ~(uintptr_t)(page_sz - 1u);
    size_t page_off = (size_t)(target - page_base);
    if (page_off + 16u > page_sz) {
        return 0;
    }

    vm_address_t copy_va = 0;
    if (vm_allocate(mach_task_self(), &copy_va, page_sz, VM_FLAGS_ANYWHERE) == KERN_SUCCESS) {
        memcpy((void *)copy_va, (const void *)page_base, page_sz);
        memcpy((void *)(copy_va + page_off), insns, 16u);
        sys_icache_invalidate((void *)(copy_va + page_off), 16u);
        if (vm_protect(mach_task_self(), copy_va, page_sz, FALSE,
                       VM_PROT_READ | VM_PROT_EXECUTE) == KERN_SUCCESS) {
            vm_address_t dst_page = (vm_address_t)page_base;
            vm_prot_t cur_prot = 0, max_prot = 0;
            kern_return_t kr = vm_remap(mach_task_self(), &dst_page, page_sz, 0,
                VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE, mach_task_self(), copy_va, FALSE,
                &cur_prot, &max_prot, VM_INHERIT_COPY);
            vm_deallocate(mach_task_self(), copy_va, page_sz);
            if (kr == KERN_SUCCESS) {
                sys_icache_invalidate((void *)target, 16u);
                return 1;
            }
        } else {
            vm_deallocate(mach_task_self(), copy_va, page_sz);
        }
    }

    if (vm_protect(mach_task_self(), (vm_address_t)page_base, page_sz, FALSE,
                   VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY) != KERN_SUCCESS) {
        return 0;
    }
    memcpy((void *)target, insns, 16u);
    sys_icache_invalidate((void *)target, 16u);
    (void)vm_protect(mach_task_self(), (vm_address_t)page_base, page_sz, FALSE,
                     VM_PROT_READ | VM_PROT_EXECUTE);
    return 1;
}

int
hakios_auth_redirect_c_symbol(const char *sym_name, const char *dl_path,
                              const char *needle1, const char *needle2,
                              const void *replacement_fn, bool allow_dlopen)
{
    if (sym_name == NULL || replacement_fn == NULL) {
        return 0;
    }
    void *sym = dlsym(RTLD_DEFAULT, sym_name);
    if (sym == NULL && allow_dlopen && dl_path != NULL) {
        void *h = dlopen(dl_path, RTLD_LAZY | RTLD_GLOBAL);
        if (h != NULL) {
            sym = dlsym(h, sym_name);
        }
    }
    if (sym == NULL) {
        return 0;
    }
    Dl_info info;
    memset(&info, 0, sizeof(info));
    if (dladdr(sym, &info) == 0 || info.dli_fname == NULL) {
        return 0;
    }
    bool match = path_contains(info.dli_fname, needle1) ||
                 (needle2 != NULL && path_contains(info.dli_fname, needle2));
    if (!match) {
        return 0;
    }
    uint32_t tramp[4];
    build_abs_tramp(tramp, (uint64_t)(uintptr_t)replacement_fn);
    return install_tramp_at(sym, tramp);
}

static int
replace_instance_method(Class cls, const char *sel_name, IMP repl, const char *img_needle)
{
    if (cls == Nil || sel_name == NULL || repl == NULL) {
        return 0;
    }
    Method m = class_getInstanceMethod(cls, sel_registerName(sel_name));
    if (m == NULL) {
        return 0;
    }
    IMP old = method_getImplementation(m);
    if (old == NULL) {
        return 0;
    }
    /* Idempotent: count already-armed hook as 1 (matching install_tramp_at) */
    if (old == repl) {
        return 1;
    }
    if (img_needle != NULL && !imp_from_image(old, img_needle)) {
        return 0;
    }
    (void)method_setImplementation(m, repl);
    return 1;
}

static int
replace_class_method(Class cls, const char *sel_name, IMP repl, const char *img_needle)
{
    if (cls == Nil || sel_name == NULL || repl == NULL) {
        return 0;
    }
    Method m = class_getClassMethod(cls, sel_registerName(sel_name));
    if (m == NULL) {
        return 0;
    }
    IMP old = method_getImplementation(m);
    if (old == NULL) {
        return 0;
    }
    /* Idempotent: count already-armed hook as 1 (matching install_tramp_at) */
    if (old == repl) {
        return 1;
    }
    if (img_needle != NULL && !imp_from_image(old, img_needle)) {
        return 0;
    }
    (void)method_setImplementation(m, repl);
    return 1;
}

/* ========================================================================= */
/* MobileKeyBag Hook Implementations                                         */
/* ========================================================================= */

static CFStringRef
resolve_mkb_key(const char *sym_name, CFStringRef fallback)
{
    CFStringRef *ptr = (CFStringRef *)dlsym(RTLD_DEFAULT, sym_name);
    if (ptr != NULL && *ptr != NULL) {
        return *ptr;
    }
    return fallback;
}

static int32_t
hook_MKBGetDeviceLockState(CFDictionaryRef options)
{
    (void)options;
    const struct hakios_auth_paths *p = hakios_auth_default_paths();
    return (int32_t)hakios_auth_get_mkb_lock_state(p, hakios_auth_monotonic_ms(), NULL);
}

static CFDictionaryRef
hook_MKBGetDeviceLockStateInfo(CFDictionaryRef options)
{
    (void)options;
    const struct hakios_auth_paths *p = hakios_auth_default_paths();
    uint32_t failed = 0u;
    int32_t lock_state = (int32_t)hakios_auth_get_mkb_lock_state(
        p, hakios_auth_monotonic_ms(), &failed);
    int32_t bag_state = (lock_state == HAKIOS_MKB_STATE_DISABLED) ? 6 : 4;
    int32_t zero = 0;

    CFMutableDictionaryRef dict = CFDictionaryCreateMutable(
        kCFAllocatorDefault, 8, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    if (dict == NULL) {
        return NULL;
    }

    CFNumberRef n_lock = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &lock_state);
    CFNumberRef n_bag = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &bag_state);
    CFNumberRef n_fail = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &failed);
    CFNumberRef n_zero = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &zero);

    CFStringRef kLock = resolve_mkb_key("kMKBInfoLockState", CFSTR("LockState"));
    CFStringRef kBag  = resolve_mkb_key("kMKBInfoBagState", CFSTR("BagState"));
    CFStringRef kFail = resolve_mkb_key("kMKBInfoFailedAttempts", CFSTR("FailedAttempts"));
    CFStringRef kBack = resolve_mkb_key("kMKBInfoBackOff", CFSTR("BackOff"));
    CFStringRef kPerm = resolve_mkb_key("kMKBInfoPermanentlyBlocked", CFSTR("PermanentlyBlocked"));
    CFStringRef kWipe = resolve_mkb_key("kMKBInfoShouldWipe", CFSTR("ShouldWipe"));
    CFStringRef kRec  = resolve_mkb_key("kMKBInfoRecoveryCountdown", CFSTR("RecoveryCountdown"));

    if (n_lock != NULL) { CFDictionarySetValue(dict, kLock, n_lock); CFRelease(n_lock); }
    if (n_bag  != NULL) { CFDictionarySetValue(dict, kBag,  n_bag);  CFRelease(n_bag);  }
    if (n_fail != NULL) { CFDictionarySetValue(dict, kFail, n_fail); CFRelease(n_fail); }
    if (n_zero != NULL) {
        CFDictionarySetValue(dict, kBack, n_zero);
        CFDictionarySetValue(dict, kRec,  n_zero);
        CFRelease(n_zero);
    }
    /* Absolute Safety Iron Law: NEVER permanently block, NEVER wipe! */
    CFDictionarySetValue(dict, kPerm, kCFBooleanFalse);
    CFDictionarySetValue(dict, kWipe, kCFBooleanFalse);
    return dict;
}

static int32_t
hook_MKBUnlockDevice(CFDataRef passcode, CFDictionaryRef options)
{
    (void)options;
    const struct hakios_auth_paths *p = hakios_auth_default_paths();
    if (!hakios_passcode_is_set(p)) {
        return HAKIOS_MKB_SUCCESS;
    }
    const char *bytes = NULL;
    size_t len = 0u;
    if (passcode != NULL && CFGetTypeID(passcode) == CFDataGetTypeID()) {
        CFIndex cflen = CFDataGetLength(passcode);
        if (cflen > 0) {
            bytes = (const char *)CFDataGetBytePtr(passcode);
            len = (size_t)cflen;
        }
    }
    /* Nil/empty passcode check (used by SBFUserAuthenticationController _performNilPasscodeCheck
     * after biometric unlock or grace period): succeed ONLY if already unlocked! */
    if (bytes == NULL || len == 0u) {
        int cur = hakios_auth_get_mkb_lock_state(p, hakios_auth_monotonic_ms(), NULL);
        return (cur == HAKIOS_MKB_STATE_UNLOCKED) ? HAKIOS_MKB_SUCCESS : HAKIOS_MKB_ERR_BAD_PASSCODE;
    }
    int rc = hakios_auth_unlock_with_passcode(p, bytes, len);
    if (rc == HAKIOS_MKB_SUCCESS) {
        hakios_auth_broadcast_state(true, false, false);
    }
    return (int32_t)rc;
}

static int32_t
hook_MKBLockDevice(CFDictionaryRef options)
{
    const struct hakios_auth_paths *p = hakios_auth_default_paths();
    if (!hakios_passcode_is_set(p)) {
        return HAKIOS_MKB_SUCCESS;
    }
    bool skip_grace = false;
    if (options != NULL && CFGetTypeID(options) == CFDictionaryGetTypeID()) {
        CFTypeRef v = CFDictionaryGetValue(options, CFSTR("SkipGracePeriod"));
        if (v != NULL && CFGetTypeID(v) == CFBooleanGetTypeID()) {
            skip_grace = (CFBooleanGetValue((CFBooleanRef)v) != false);
        }
    }
    uint64_t now = hakios_auth_monotonic_ms();
    (void)hakios_auth_request_lock(p, skip_grace, now);
    int cur = hakios_auth_get_mkb_lock_state(p, now, NULL);
    hakios_auth_broadcast_state(true, (cur == HAKIOS_MKB_STATE_LOCKED), false);
    return HAKIOS_MKB_SUCCESS;
}

static int32_t
hook_MKBLockDeviceNow(CFDictionaryRef options)
{
    (void)options;
    const struct hakios_auth_paths *p = hakios_auth_default_paths();
    if (!hakios_passcode_is_set(p)) {
        return HAKIOS_MKB_SUCCESS;
    }
    uint64_t now = hakios_auth_monotonic_ms();
    (void)hakios_auth_request_lock(p, true, now);
    hakios_auth_broadcast_state(true, true, false);
    return HAKIOS_MKB_SUCCESS;
}

static int32_t
hook_MKBVerifyPasswordWithContext(CFDictionaryRef options, CFDataRef passcode, CFDataRef context)
{
    (void)options;
    (void)context;
    const struct hakios_auth_paths *p = hakios_auth_default_paths();
    if (!hakios_passcode_is_set(p)) {
        return HAKIOS_MKB_SUCCESS;
    }
    if (passcode == NULL || CFGetTypeID(passcode) != CFDataGetTypeID()) {
        return HAKIOS_MKB_ERR_BAD_PASSCODE;
    }
    CFIndex len = CFDataGetLength(passcode);
    if (len <= 0) {
        return HAKIOS_MKB_ERR_BAD_PASSCODE;
    }
    return (int32_t)hakios_passcode_verify(p, (const char *)CFDataGetBytePtr(passcode), (size_t)len);
}

static CFDictionaryRef
hook_MKBDeviceGetGracePeriod(CFDictionaryRef options)
{
    (void)options;
    const struct hakios_auth_paths *p = hakios_auth_default_paths();
    int32_t grace = (int32_t)hakios_passcode_get_grace_period(p);
    CFMutableDictionaryRef dict = CFDictionaryCreateMutable(
        kCFAllocatorDefault, 2, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    if (dict == NULL) {
        return NULL;
    }
    CFNumberRef n_grace = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &grace);
    CFStringRef kGrace = resolve_mkb_key("kMKBConfigGracePeriod", CFSTR("GracePeriod"));
    if (n_grace != NULL) {
        CFDictionarySetValue(dict, kGrace, n_grace);
        CFRelease(n_grace);
    }
    return dict;
}

static int32_t
hook_MKBDeviceSetGracePeriod(CFDictionaryRef options)
{
    const struct hakios_auth_paths *p = hakios_auth_default_paths();
    if (options == NULL || CFGetTypeID(options) != CFDictionaryGetTypeID()) {
        return HAKIOS_MKB_SUCCESS;
    }
    CFStringRef kGrace = resolve_mkb_key("kMKBConfigGracePeriod", CFSTR("GracePeriod"));
    CFTypeRef v = CFDictionaryGetValue(options, kGrace);
    if (v == NULL) {
        v = CFDictionaryGetValue(options, CFSTR("GracePeriod"));
    }
    if (v != NULL && CFGetTypeID(v) == CFNumberGetTypeID()) {
        int32_t grace = 0;
        if (CFNumberGetValue((CFNumberRef)v, kCFNumberSInt32Type, &grace) && grace >= 0) {
            (void)hakios_passcode_set_grace_period(p, (uint32_t)grace);
        }
    }
    return HAKIOS_MKB_SUCCESS;
}

static int32_t
hook_MKBDeviceUnlockedSinceBoot(void)
{
    /* Safety Iron Law: filesystem/keychain always sees unlocked-since-boot */
    return 1;
}

static int32_t
hook_MKBUserUnlockedSinceBoot(int32_t user)
{
    (void)user;
    return 1;
}

/* ========================================================================= */
/* ManagedConfiguration (MCProfileConnection & MCPasscodeManager) Hooks      */
/* ========================================================================= */

static const char *
nsstring_to_utf8(id obj)
{
    if (obj == nil) {
        return NULL;
    }
    Class nsstr = objc_getClass("NSString");
    if (nsstr == Nil) {
        return NULL;
    }
    if (!((BOOL (*)(id, SEL, Class))objc_msgSend)(obj, sel_registerName("isKindOfClass:"), nsstr)) {
        return NULL;
    }
    return ((const char *(*)(id, SEL))objc_msgSend)(obj, sel_registerName("UTF8String"));
}

static void
set_mc_error(id *out_err, long code, CFStringRef desc)
{
    if (out_err == NULL) {
        return;
    }
    Class errCls = objc_getClass("NSError");
    if (errCls == Nil) {
        *out_err = nil;
        return;
    }
    CFMutableDictionaryRef info = CFDictionaryCreateMutable(
        kCFAllocatorDefault, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    if (info != NULL && desc != NULL) {
        CFDictionarySetValue(info, CFSTR("NSLocalizedDescription"), desc);
    }
    id err = ((id (*)(Class, SEL, id, long, id))objc_msgSend)(
        errCls, sel_registerName("errorWithDomain:code:userInfo:"),
        (id)CFSTR("MCPasscodeErrorDomain"), code, (id)info);
    if (info != NULL) {
        CFRelease(info);
    }
    *out_err = err;
}

static BOOL
hook_mc_is_passcode_set(id self, SEL _cmd)
{
    (void)self; (void)_cmd;
    return hakios_passcode_is_set(hakios_auth_default_paths()) ? YES : NO;
}

static BOOL
hook_mc_is_device_locked(id self, SEL _cmd)
{
    (void)self; (void)_cmd;
    int st = hakios_auth_get_mkb_lock_state(
        hakios_auth_default_paths(), hakios_auth_monotonic_ms(), NULL);
    return (st == HAKIOS_MKB_STATE_LOCKED) ? YES : NO;
}

static BOOL
hook_mc_is_device_unlocked(id self, SEL _cmd)
{
    (void)self; (void)_cmd;
    int st = hakios_auth_get_mkb_lock_state(
        hakios_auth_default_paths(), hakios_auth_monotonic_ms(), NULL);
    return (st != HAKIOS_MKB_STATE_LOCKED) ? YES : NO;
}

static BOOL
hook_mc_is_passcode_mod_allowed(id self, SEL _cmd)
{
    (void)self; (void)_cmd;
    return hakios_auth_passcode_escaped(hakios_auth_default_paths()) ? NO : YES;
}

static BOOL
hook_mc_passcode_meets_constraints(id self, SEL _cmd, id passcode, id *out_err)
{
    (void)self; (void)_cmd;
    const char *utf8 = nsstring_to_utf8(passcode);
    if (utf8 == NULL || !hakios_passcode_classify(utf8, strlen(utf8), NULL, NULL)) {
        set_mc_error(out_err, 5013L, CFSTR("Passcode must be 4 to 64 characters."));
        return NO;
    }
    if (out_err != NULL) {
        *out_err = nil;
    }
    return YES;
}

static BOOL
hook_mc_is_passcode_required_no(id self, SEL _cmd)
{
    (void)self; (void)_cmd;
    return NO;
}

static BOOL
hook_mc_is_passcode_compliant_yes(id self, SEL _cmd, id policy, id *out_err)
{
    (void)self; (void)_cmd; (void)policy;
    if (out_err != NULL) *out_err = nil;
    return YES;
}

static int
hook_mc_new_screen_type_simple(id self, SEL _cmd)
{
    (void)self; (void)_cmd;
    return HAKIOS_MC_SCREEN_SIMPLE;
}

static int
hook_mc_min_new_screen_type(id self, SEL _cmd, int *out_simple)
{
    (void)self; (void)_cmd;
    /* Minimum allowed simple type = 4-digit (0) so 4-digit, 6-digit, custom numeric
     * and alphanumeric options are all available in Passcode Options. */
    if (out_simple != NULL) {
        *out_simple = HAKIOS_MC_SIMPLE_4DIGIT;
    }
    return HAKIOS_MC_SCREEN_SIMPLE;
}

static int
hook_mc_default_new_screen_type(id self, SEL _cmd, int *out_simple)
{
    (void)self; (void)_cmd;
    /* Default simple type on Face ID devices = 6-digit (1). */
    if (out_simple != NULL) {
        *out_simple = HAKIOS_MC_SIMPLE_6DIGIT;
    }
    return HAKIOS_MC_SCREEN_SIMPLE;
}

static id
hook_mc_localized_constraints_nil(id self, SEL _cmd)
{
    (void)self; (void)_cmd;
    return nil;
}

static BOOL
hook_mc_unlock_with_passcode(id self, SEL _cmd, id passcode, id *out_err)
{
    (void)self; (void)_cmd;
    const struct hakios_auth_paths *p = hakios_auth_default_paths();
    if (!hakios_passcode_is_set(p)) {
        if (out_err != NULL) *out_err = nil;
        return YES;
    }
    const char *utf8 = nsstring_to_utf8(passcode);
    if (utf8 == NULL || utf8[0] == '\0') {
        mkb_mc_log("unlockWithPasscode empty -> bad");
        set_mc_error(out_err, 5011L, CFSTR("Incorrect passcode."));
        return NO;
    }
    int cur = hakios_auth_get_mkb_lock_state(p, hakios_auth_monotonic_ms(), NULL);
    int rc;
    if (cur == HAKIOS_MKB_STATE_LOCKED) {
        rc = hakios_auth_unlock_with_passcode(p, utf8, strlen(utf8));
        if (rc == HAKIOS_MKB_SUCCESS) {
            hakios_auth_broadcast_state(true, false, false);
        }
    } else {
        /* Already unlocked (e.g. DevicePINController validatePIN: inside Settings):
         * verify without spuriously locking the device on wrong entry! */
        rc = hakios_passcode_verify(p, utf8, strlen(utf8));
    }
    mkb_mc_log("unlockWithPasscode cur=%d rc=%d", cur, rc);
    if (rc == HAKIOS_MKB_SUCCESS) {
        if (out_err != NULL) *out_err = nil;
        return YES;
    }
    set_mc_error(out_err, 5011L, CFSTR("Incorrect passcode."));
    return NO;
}

static BOOL
hook_mc_change_passcode(id self, SEL _cmd, id old_pc, id new_pc, id *out_err)
{
    (void)self; (void)_cmd;
    const struct hakios_auth_paths *p = hakios_auth_default_paths();
    const char *old_s = nsstring_to_utf8(old_pc);
    const char *new_s = nsstring_to_utf8(new_pc);
    int has_old = (old_s != NULL && old_s[0] != '\0') ? 1 : 0;
    int has_new = (new_s != NULL && new_s[0] != '\0') ? 1 : 0;
    errno = 0;
    int rc = hakios_passcode_set_or_change(p, old_s, new_s, HAKIOS_PBKDF2_DEFAULT_ITER, NULL);
    int saved_err = errno;
    bool now_set = hakios_passcode_is_set(p);
    mkb_mc_log("changePasscode has_old=%d has_new=%d rc=%d errno=%d pc_set=%d",
               has_old, has_new, rc, saved_err, now_set ? 1 : 0);
    if (rc == HAKIOS_MKB_SUCCESS) {
        hakios_auth_broadcast_state(now_set, false, true);
        if (out_err != NULL) *out_err = nil;
        return YES;
    }
    if (rc == HAKIOS_MKB_ERR_BAD_PASSCODE) {
        set_mc_error(out_err, 5011L, CFSTR("Current passcode is incorrect."));
    } else {
        set_mc_error(out_err, 5000L, CFSTR("Unable to update passcode."));
    }
    return NO;
}

static int
hook_mc_unlock_screen_type(id self, SEL _cmd)
{
    (void)self; (void)_cmd;
    int32_t st = HAKIOS_MC_SCREEN_SIMPLE;
    (void)hakios_passcode_get_screen_type(hakios_auth_default_paths(), &st, NULL);
    return (int)st;
}

static int
hook_mc_unlock_screen_type_out_simple(id self, SEL _cmd, int *out_simple)
{
    (void)self; (void)_cmd;
    int32_t st = HAKIOS_MC_SCREEN_SIMPLE;
    int32_t sm = HAKIOS_MC_SIMPLE_6DIGIT;
    (void)hakios_passcode_get_screen_type(hakios_auth_default_paths(), &st, &sm);
    if (out_simple != NULL) {
        *out_simple = (int)sm;
    }
    return (int)st;
}

static int
hook_mc_current_simple_type(id self, SEL _cmd)
{
    (void)self; (void)_cmd;
    int32_t sm = HAKIOS_MC_SIMPLE_6DIGIT;
    (void)hakios_passcode_get_screen_type(hakios_auth_default_paths(), NULL, &sm);
    return (int)sm;
}

static void
hook_mc_lock_device(id self, SEL _cmd)
{
    (void)self; (void)_cmd;
    (void)hook_MKBLockDevice(NULL);
}

static void
hook_mc_lock_device_immediately(id self, SEL _cmd, BOOL immediately)
{
    (void)self; (void)_cmd;
    if (immediately) {
        (void)hook_MKBLockDeviceNow(NULL);
    } else {
        (void)hook_MKBLockDevice(NULL);
    }
}

/* ========================================================================= */
/* LocalAuthentication LAPasscodeHelper Dynamic Hooks                        */
/* ========================================================================= */

static void
set_la_passcode_not_set_err(id *out_err)
{
    if (out_err == NULL) {
        return;
    }
    Class err_cls = objc_getClass("LAErrorHelper");
    if (err_cls != Nil) {
        id err = ((id (*)(id, SEL, long, id))objc_msgSend)(
            (id)err_cls, sel_registerName("errorWithCode:message:"),
            -5L, (id)CFSTR("Passcode not set."));
        *out_err = err;
        return;
    }
    *out_err = nil;
}

static BOOL
hook_la_passcode_set_for_user(id self, SEL _cmd, id user, id *out_err)
{
    (void)self; (void)_cmd; (void)user;
    if (hakios_passcode_is_set(hakios_auth_default_paths())) {
        if (out_err != NULL) *out_err = nil;
        return YES;
    }
    set_la_passcode_not_set_err(out_err);
    return NO;
}

static BOOL
hook_la_passcode_set_with_error(id self, SEL _cmd, id *out_err)
{
    (void)self; (void)_cmd;
    if (hakios_passcode_is_set(hakios_auth_default_paths())) {
        if (out_err != NULL) *out_err = nil;
        return YES;
    }
    set_la_passcode_not_set_err(out_err);
    return NO;
}

/* ========================================================================= */
/* Public Arm Entrypoint                                                     */
/* ========================================================================= */

struct hakios_auth_mkb_mc_stats
hakios_auth_arm_mkb_and_mc(bool hook_mkb, bool hook_mc, bool hook_la, bool allow_dlopen)
{
    struct hakios_auth_mkb_mc_stats st;
    memset(&st, 0, sizeof(st));
    (void)hakios_auth_default_paths();

    if (hook_mkb) {
        st.mkb_hooks += hakios_auth_redirect_c_symbol(
            "MKBGetDeviceLockState", HAKIOS_MKB_PATH, "MobileKeyBag", NULL,
            (const void *)&hook_MKBGetDeviceLockState, allow_dlopen);
        st.mkb_hooks += hakios_auth_redirect_c_symbol(
            "MKBGetDeviceLockStateInfo", HAKIOS_MKB_PATH, "MobileKeyBag", NULL,
            (const void *)&hook_MKBGetDeviceLockStateInfo, allow_dlopen);
        st.mkb_hooks += hakios_auth_redirect_c_symbol(
            "MKBUnlockDevice", HAKIOS_MKB_PATH, "MobileKeyBag", NULL,
            (const void *)&hook_MKBUnlockDevice, allow_dlopen);
        st.mkb_hooks += hakios_auth_redirect_c_symbol(
            "MKBLockDevice", HAKIOS_MKB_PATH, "MobileKeyBag", NULL,
            (const void *)&hook_MKBLockDevice, allow_dlopen);
        st.mkb_hooks += hakios_auth_redirect_c_symbol(
            "MKBLockDeviceNow", HAKIOS_MKB_PATH, "MobileKeyBag", NULL,
            (const void *)&hook_MKBLockDeviceNow, allow_dlopen);
        st.mkb_hooks += hakios_auth_redirect_c_symbol(
            "MKBVerifyPasswordWithContext", HAKIOS_MKB_PATH, "MobileKeyBag", NULL,
            (const void *)&hook_MKBVerifyPasswordWithContext, allow_dlopen);
        st.mkb_hooks += hakios_auth_redirect_c_symbol(
            "MKBDeviceGetGracePeriod", HAKIOS_MKB_PATH, "MobileKeyBag", NULL,
            (const void *)&hook_MKBDeviceGetGracePeriod, allow_dlopen);
        st.mkb_hooks += hakios_auth_redirect_c_symbol(
            "MKBDeviceSetGracePeriod", HAKIOS_MKB_PATH, "MobileKeyBag", NULL,
            (const void *)&hook_MKBDeviceSetGracePeriod, allow_dlopen);
        st.mkb_hooks += hakios_auth_redirect_c_symbol(
            "MKBDeviceUnlockedSinceBoot", HAKIOS_MKB_PATH, "MobileKeyBag", NULL,
            (const void *)&hook_MKBDeviceUnlockedSinceBoot, allow_dlopen);
        st.mkb_hooks += hakios_auth_redirect_c_symbol(
            "MKBUserUnlockedSinceBoot", HAKIOS_MKB_PATH, "MobileKeyBag", NULL,
            (const void *)&hook_MKBUserUnlockedSinceBoot, allow_dlopen);
    }

    if (hook_mc) {
        Class pc = objc_getClass("MCProfileConnection");
        if (pc == Nil && allow_dlopen) {
            (void)dlopen(HAKIOS_MC_PATH, RTLD_LAZY | RTLD_GLOBAL);
            pc = objc_getClass("MCProfileConnection");
        }
        if (pc != Nil) {
            st.mc_conn_hooks += replace_instance_method(pc, "isPasscodeSet",
                (IMP)hook_mc_is_passcode_set, "ManagedConfiguration");
            st.mc_conn_hooks += replace_instance_method(pc, "isPasscodeModificationAllowed",
                (IMP)hook_mc_is_passcode_mod_allowed, "ManagedConfiguration");
            st.mc_conn_hooks += replace_instance_method(pc, "isPasscodeRequired",
                (IMP)hook_mc_is_passcode_required_no, "ManagedConfiguration");
            st.mc_conn_hooks += replace_instance_method(pc, "isPasscodeRequiredByProfiles",
                (IMP)hook_mc_is_passcode_required_no, "ManagedConfiguration");
            st.mc_conn_hooks += replace_instance_method(pc, "passcode:meetsCurrentConstraintsOutError:",
                (IMP)hook_mc_passcode_meets_constraints, "ManagedConfiguration");
            st.mc_conn_hooks += replace_instance_method(pc, "isPasscodeCompliantWithNamedPolicy:outError:",
                (IMP)hook_mc_is_passcode_compliant_yes, "ManagedConfiguration");
            st.mc_conn_hooks += replace_instance_method(pc, "unlockDeviceWithPasscode:outError:",
                (IMP)hook_mc_unlock_with_passcode, "ManagedConfiguration");
            st.mc_conn_hooks += replace_instance_method(pc, "changePasscodeFrom:to:outError:",
                (IMP)hook_mc_change_passcode, "ManagedConfiguration");
            st.mc_conn_hooks += replace_instance_method(pc, "unlockScreenType",
                (IMP)hook_mc_unlock_screen_type, "ManagedConfiguration");
            st.mc_conn_hooks += replace_instance_method(pc, "unlockScreenTypeWithOutSimplePasscodeType:",
                (IMP)hook_mc_unlock_screen_type_out_simple, "ManagedConfiguration");
            st.mc_conn_hooks += replace_instance_method(pc, "newPasscodeEntryScreenType",
                (IMP)hook_mc_new_screen_type_simple, "ManagedConfiguration");
            st.mc_conn_hooks += replace_instance_method(pc, "minimumNewPasscodeEntryScreenTypeWithOutSimplePasscodeType:",
                (IMP)hook_mc_min_new_screen_type, "ManagedConfiguration");
            st.mc_conn_hooks += replace_instance_method(pc, "defaultNewPasscodeEntryScreenTypeWithOutSimplePasscodeType:",
                (IMP)hook_mc_default_new_screen_type, "ManagedConfiguration");
            st.mc_conn_hooks += replace_instance_method(pc, "newPasscodeEntryScreenTypeWithOutSimplePasscodeType:",
                (IMP)hook_mc_default_new_screen_type, "ManagedConfiguration");
            st.mc_conn_hooks += replace_instance_method(pc, "localizedDescriptionOfCurrentPasscodeConstraints",
                (IMP)hook_mc_localized_constraints_nil, "ManagedConfiguration");
            st.mc_conn_hooks += replace_instance_method(pc, "localizedDescriptionOfDefaultNewPasscodeConstraints",
                (IMP)hook_mc_localized_constraints_nil, "ManagedConfiguration");
            st.mc_conn_hooks += replace_instance_method(pc, "lockDevice",
                (IMP)hook_mc_lock_device, "ManagedConfiguration");
            st.mc_conn_hooks += replace_instance_method(pc, "lockDeviceImmediately:",
                (IMP)hook_mc_lock_device_immediately, "ManagedConfiguration");
        }

        Class pm = objc_getClass("MCPasscodeManager");
        if (pm != Nil) {
            st.mc_mgr_hooks += replace_class_method(pm, "isDeviceUnlocked",
                (IMP)hook_mc_is_device_unlocked, "ManagedConfiguration");
            st.mc_mgr_hooks += replace_instance_method(pm, "isDeviceLocked",
                (IMP)hook_mc_is_device_locked, "ManagedConfiguration");
            st.mc_mgr_hooks += replace_instance_method(pm, "isPasscodeSet",
                (IMP)hook_mc_is_passcode_set, "ManagedConfiguration");
            st.mc_mgr_hooks += replace_instance_method(pm, "unlockDeviceWithPasscode:outError:",
                (IMP)hook_mc_unlock_with_passcode, "ManagedConfiguration");
            st.mc_mgr_hooks += replace_instance_method(pm, "currentUnlockScreenType",
                (IMP)hook_mc_unlock_screen_type, "ManagedConfiguration");
            st.mc_mgr_hooks += replace_instance_method(pm, "currentUnlockSimplePasscodeType",
                (IMP)hook_mc_current_simple_type, "ManagedConfiguration");
            st.mc_mgr_hooks += replace_instance_method(pm, "newPasscodeEntryScreenType",
                (IMP)hook_mc_new_screen_type_simple, "ManagedConfiguration");
            st.mc_mgr_hooks += replace_instance_method(pm, "minimumNewPasscodeEntryScreenTypeWithOutSimplePasscodeType:",
                (IMP)hook_mc_min_new_screen_type, "ManagedConfiguration");
            st.mc_mgr_hooks += replace_instance_method(pm, "defaultNewPasscodeEntryScreenTypeWithOutSimplePasscodeType:",
                (IMP)hook_mc_default_new_screen_type, "ManagedConfiguration");
            st.mc_mgr_hooks += replace_instance_method(pm, "newPasscodeEntryScreenTypeWithOutSimplePasscodeType:",
                (IMP)hook_mc_default_new_screen_type, "ManagedConfiguration");
            st.mc_mgr_hooks += replace_instance_method(pm, "lockDevice",
                (IMP)hook_mc_lock_device, "ManagedConfiguration");
            st.mc_mgr_hooks += replace_instance_method(pm, "lockDeviceImmediately:",
                (IMP)hook_mc_lock_device_immediately, "ManagedConfiguration");
        }
    }

    if (hook_la) {
        Class la = objc_getClass("LAPasscodeHelper");
        if (la == Nil && allow_dlopen) {
            (void)dlopen(HAKIOS_LA_SHAREDUTILS_PATH, RTLD_LAZY | RTLD_GLOBAL);
            la = objc_getClass("LAPasscodeHelper");
        }
        if (la != Nil) {
            st.la_hooks += replace_instance_method(la, "isPasscodeSetForUser:error:",
                (IMP)hook_la_passcode_set_for_user, "SharedUtils");
            st.la_hooks += replace_instance_method(la, "isPasscodeSetWithError:",
                (IMP)hook_la_passcode_set_with_error, "SharedUtils");
        }
    }

    return st;
}

// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * libhakios_tweaks.c — Fuxi iOS 16.5 (20F66) Rootless TweakInject 加载器 (r954-filter-v4)
 *
 * 产物路径：/redwood/lib/libhakios.tweaks.dylib
 * 零 PrivateFrameworks、零 UIKit、零 Foundation、无 interpose 段、无 retain-count 检查。
 * 仅链接 libSystem.B.dylib + libobjc.A.dylib + CoreFoundation.framework。
 *
 * r954-filter-v4 关键升级（根治跨进程误载，完整保留框架 4 级匹配与延迟补载）：
 *   1. App 级 Bundle ID 严格隔离：SpringBoard/Preferences/Safari 等系统 App 及所有非 com.apple.*
 *      第三方 App ID 仅比对进程主 main_identifier（ASCII 大小写无关），绝不走 CFBundleGetBundleWithIdentifier、
 *      fallback_cls 或 dyld 已加载镜像跨框架匹配，也不加入 deferred-watch；
 *   2. 真实系统框架/Bundle（UIKit/WebKit/StoreKit/BatteryUsageUI/ControlCenterUI 等）完整保留 4 级匹配与
 *      _dyld_register_func_for_add_image 安全异步延迟补载；
 *   3. 导出 swh_is_debugged = 1，使 ElleKit 1.2 isDebugged() (dlsym "swh_is_debugged") 正确识别就绪态；
 *   4. Filter.Executables 兼容大小写无关及 CFBundleExecutable 回退，保留 SpringBoard-only Mach-O 纵深防线。
 */
#include <Block.h>
#include <CoreFoundation/CoreFoundation.h>
#include <dirent.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "hakios_tweaks_policy.h"

/* 供 ElleKit 1.2 _$s7ellekit10isDebuggedSbyF (dlsym(RTLD_DEFAULT, "swh_is_debugged")) 探测 */
__attribute__((visibility("default")))
int swh_is_debugged = 1;

static const char *const g_tweak_dirs[] = {
    "/var/jb/usr/lib/TweakInject",
    "/var/jb/Library/MobileSubstrate/DynamicLibraries",
};

struct PendingTweak {
    char plist[1024];
    char dylib[1024];
    bool loaded;
};

static volatile int g_tweaks_ran = 0;
static struct PendingTweak g_pending[128];
static int g_pending_cnt = 0;
static volatile int g_pending_remaining = 0;
static volatile int g_dyld_reg_done = 0;
static volatile int g_rescan_scheduled = 0;
static dispatch_queue_t g_deferred_queue = NULL;
static pthread_mutex_t g_rescan_mutex = PTHREAD_MUTEX_INITIALIZER;
static char g_proc_name[256] = "";
static char g_bundle_exec[256] = "";
static char g_bundle_id[256] = "";
static bool g_has_bundle_id = false;
static bool g_has_bundle_exec = false;
static volatile int g_ek_ts_disabled = 0;
static char g_matched_dylibs[128][1024];

static void say(const char *format, ...) __attribute__((format(printf, 1, 2)));

typedef void (*hakios_ek_enable_ts_fn)(long);

static volatile int g_in_pass2_dlopen = 0;
static pthread_t g_pass2_thread;
static uintptr_t g_real_dispatch_async = 0u;
static uintptr_t g_real_dispatch_async_f = 0u;
static int g_ctor_rebound_slots = 0;
static int g_ctor_deferred_total = 0;

struct DeferredCtorAsyncItem {
    dispatch_queue_t queue;
    dispatch_block_t block;
    void *ctx;
    dispatch_function_t fn;
    bool is_fn;
};

static struct DeferredCtorAsyncItem g_ctor_defer_buf[HAKIOS_TWEAKS_CTOR_DEFER_CAP];
static size_t g_ctor_defer_cnt = 0u;

static void
hakios_r958_dispatch_async_guard(dispatch_queue_t queue, dispatch_block_t block)
{
    if (__builtin_expect(__atomic_load_n(&g_in_pass2_dlopen, __ATOMIC_ACQUIRE) == 0, 1) ||
        !pthread_equal(pthread_self(), g_pass2_thread) ||
        queue == NULL || block == NULL || queue == dispatch_get_main_queue() ||
        g_ctor_defer_cnt >= HAKIOS_TWEAKS_CTOR_DEFER_CAP) {
        dispatch_async(queue, block);
        return;
    }
    dispatch_block_t copied = Block_copy(block);
    if (copied == NULL) {
        dispatch_async(queue, block);
        return;
    }
    dispatch_retain(queue);
    g_ctor_defer_buf[g_ctor_defer_cnt].queue = queue;
    g_ctor_defer_buf[g_ctor_defer_cnt].block = copied;
    g_ctor_defer_buf[g_ctor_defer_cnt].ctx = NULL;
    g_ctor_defer_buf[g_ctor_defer_cnt].fn = NULL;
    g_ctor_defer_buf[g_ctor_defer_cnt].is_fn = false;
    ++g_ctor_defer_cnt;
    ++g_ctor_deferred_total;
}

static void
hakios_r958_dispatch_async_f_guard(dispatch_queue_t queue, void *ctx, dispatch_function_t work)
{
    if (__builtin_expect(__atomic_load_n(&g_in_pass2_dlopen, __ATOMIC_ACQUIRE) == 0, 1) ||
        !pthread_equal(pthread_self(), g_pass2_thread) ||
        queue == NULL || work == NULL || queue == dispatch_get_main_queue() ||
        g_ctor_defer_cnt >= HAKIOS_TWEAKS_CTOR_DEFER_CAP) {
        dispatch_async_f(queue, ctx, work);
        return;
    }
    dispatch_retain(queue);
    g_ctor_defer_buf[g_ctor_defer_cnt].queue = queue;
    g_ctor_defer_buf[g_ctor_defer_cnt].block = NULL;
    g_ctor_defer_buf[g_ctor_defer_cnt].ctx = ctx;
    g_ctor_defer_buf[g_ctor_defer_cnt].fn = work;
    g_ctor_defer_buf[g_ctor_defer_cnt].is_fn = true;
    ++g_ctor_defer_cnt;
    ++g_ctor_deferred_total;
}

static void
flush_deferred_ctor_async(void)
{
    size_t n = g_ctor_defer_cnt;
    g_ctor_defer_cnt = 0u;
    for (size_t i = 0u; i < n; ++i) {
        struct DeferredCtorAsyncItem item = g_ctor_defer_buf[i];
        if (item.is_fn) {
            dispatch_async_f(item.queue, item.ctx, item.fn);
        } else {
            dispatch_async(item.queue, item.block);
            Block_release(item.block);
        }
        dispatch_release(item.queue);
    }
}

static void
on_dyld_pass2_add_image(const struct mach_header *mh, intptr_t vmaddr_slide)
{
    if (__builtin_expect(__atomic_load_n(&g_in_pass2_dlopen, __ATOMIC_ACQUIRE) == 0, 1) ||
        mh == NULL || mh->magic != MH_MAGIC_64 ||
        !pthread_equal(pthread_self(), g_pass2_thread)) {
        return;
    }
    const struct mach_header_64 *mh64 = (const struct mach_header_64 *)mh;
    if ((mh64->flags & HAKIOS_TWEAKS_MH_DYLIB_IN_CACHE) != 0u) {
        return;
    }
    size_t hdr_bytes = sizeof(struct mach_header_64) + (size_t)mh64->sizeofcmds;
    struct HakiosTweaksPtrSectionDesc secs[8];
    size_t nsecs = hakios_tweaks_macho64_collect_ptr_sections(
        (const uint8_t *)mh64, hdr_bytes, secs, 8u);
    for (size_t i = 0u; i < nsecs; ++i) {
        uintptr_t base = (uintptr_t)((int64_t)secs[i].vmaddr + (int64_t)vmaddr_slide);
        size_t count = (size_t)(secs[i].size / sizeof(uintptr_t));
        uintptr_t *slots = (uintptr_t *)base;
        bool need_write = false;
        for (size_t k = 0u; k < count; ++k) {
            if ((g_real_dispatch_async != 0u && slots[k] == g_real_dispatch_async) ||
                (g_real_dispatch_async_f != 0u && slots[k] == g_real_dispatch_async_f)) {
                need_write = true;
                break;
            }
        }
        if (!need_write) {
            continue;
        }
        vm_address_t pstart = (vm_address_t)(base & ~(uintptr_t)0x3FFFU);
        vm_size_t plen = (vm_size_t)(((base + (uintptr_t)secs[i].size) - (uintptr_t)pstart + 0x3FFFU) & ~(uintptr_t)0x3FFFU);
        bool unlocked_const = false;
        if (secs[i].is_const) {
            if (vm_protect(mach_task_self(), pstart, plen, FALSE, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY) != KERN_SUCCESS) {
                continue;
            }
            unlocked_const = true;
        }
        size_t r1 = hakios_tweaks_rebind_ptr_slots(
            slots, count, g_real_dispatch_async, (uintptr_t)&hakios_r958_dispatch_async_guard);
        size_t r2 = hakios_tweaks_rebind_ptr_slots(
            slots, count, g_real_dispatch_async_f, (uintptr_t)&hakios_r958_dispatch_async_f_guard);
        g_ctor_rebound_slots += (int)(r1 + r2);
        if (unlocked_const) {
            (void)vm_protect(mach_task_self(), pstart, plen, FALSE, VM_PROT_READ);
        }
    }
}

static void
apply_ellekit_thread_safety_guard(const char *proc_name, bool preload_if_present)
{
    if (!hakios_tweaks_should_disable_ek_thread_safety(getenv("HAKIOS_R958_KEEP_EK_THREAD_SAFETY"))) {
        return;
    }
    if (__atomic_load_n(&g_ek_ts_disabled, __ATOMIC_ACQUIRE) != 0) {
        return;
    }

    hakios_ek_enable_ts_fn fn = (hakios_ek_enable_ts_fn)dlsym(RTLD_DEFAULT, "EKEnableThreadSafety");
    if (fn == NULL && preload_if_present) {
        static const char *const kEkPaths[] = {
            "/var/jb/usr/lib/libellekit.dylib",
            "/private/var/jb/usr/lib/libellekit.dylib",
        };
        for (size_t i = 0u; i < sizeof(kEkPaths) / sizeof(kEkPaths[0]); ++i) {
            struct stat st;
            if (stat(kEkPaths[i], &st) == 0 && S_ISREG(st.st_mode)) {
                void *h = dlopen(kEkPaths[i], RTLD_NOW | RTLD_GLOBAL);
                if (h != NULL) {
                    fn = (hakios_ek_enable_ts_fn)dlsym(h, "EKEnableThreadSafety");
                    if (fn != NULL) {
                        break;
                    }
                }
            }
        }
    }

    if (fn != NULL && __atomic_exchange_n(&g_ek_ts_disabled, 1, __ATOMIC_ACQ_REL) == 0) {
        fn(0);
        say("[hakios-tweaks] %s: EKEnableThreadSafety(0) applied (r958-respring-v7)\n",
            proc_name != NULL ? proc_name : "?");
    }
}

struct SbWatchdogCtx {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    int count;
    int cur_idx;
    uint64_t seq;
    bool done;
    uint32_t timeout_sec;
};

static void
sb_raw_write_cstr(int fd, const char *s)
{
    if (fd < 0 || s == NULL) {
        return;
    }
    size_t len = strlen(s);
    if (len > 0u) {
        (void)write(fd, s, len);
    }
}

static void *
sb_watchdog_thread(void *arg)
{
    struct SbWatchdogCtx *ctx = (struct SbWatchdogCtx *)arg;
    pthread_mutex_lock(&ctx->mu);
    while (!ctx->done) {
        uint64_t observed_seq = ctx->seq;
        int observed_idx = ctx->cur_idx;
        struct timespec start_ts;
        (void)clock_gettime(CLOCK_MONOTONIC, &start_ts);
        int timed_out = 0;
        while (!ctx->done && ctx->seq == observed_seq) {
            struct timespec now_ts;
            (void)clock_gettime(CLOCK_MONOTONIC, &now_ts);
            int64_t elapsed = (int64_t)(now_ts.tv_sec - start_ts.tv_sec);
            if (elapsed >= (int64_t)ctx->timeout_sec) {
                timed_out = 1;
                break;
            }
            struct timespec rel;
            rel.tv_sec = (time_t)((int64_t)ctx->timeout_sec - elapsed);
            rel.tv_nsec = 0L;
            int rc = pthread_cond_timedwait_relative_np(&ctx->cv, &ctx->mu, &rel);
            if (rc == ETIMEDOUT && !ctx->done && ctx->seq == observed_seq) {
                timed_out = 1;
                break;
            }
        }
        if (ctx->done) {
            break;
        }
        if (timed_out && ctx->seq == observed_seq && observed_idx >= 0 && observed_idx < ctx->count) {
            const char *hung_dylib = g_matched_dylibs[observed_idx];
            char bc[320];
            size_t bc_len = hakios_tweaks_format_skip_breadcrumb(
                (uint64_t)time(NULL), hung_dylib, bc, sizeof(bc));
            if (bc_len > 0u) {
                int bfd = open(HAKIOS_TWEAKS_SKIP_BREADCRUMB_PATH,
                               O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
                if (bfd >= 0) {
                    (void)write(bfd, bc, bc_len);
                    close(bfd);
                }
            }
            int cfd = open("/dev/console", O_WRONLY | O_NOCTTY | O_CLOEXEC);
            if (cfd >= 0) {
                sb_raw_write_cstr(cfd, "[hakios-tweaks] r958 WATCHDOG: SpringBoard hung loading ");
                sb_raw_write_cstr(cfd, hung_dylib);
                sb_raw_write_cstr(cfd, " -> wrote one-shot skip & exiting(78) for launchd respawn\n");
                close(cfd);
            }
            _exit(78);
        }
    }
    pthread_mutex_unlock(&ctx->mu);
    return NULL;
}

static void
consume_sb_skip_breadcrumb(char *out_base, size_t out_cap)
{
    if (out_base != NULL && out_cap > 0u) {
        out_base[0] = '\0';
    }
    int fd = open(HAKIOS_TWEAKS_SKIP_BREADCRUMB_PATH, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return;
    }
    char buf[320];
    ssize_t n = read(fd, buf, sizeof(buf) - 1u);
    close(fd);
    /* 严格一次性：立即删除，绝不永久禁用任何插件 */
    (void)unlink(HAKIOS_TWEAKS_SKIP_BREADCRUMB_PATH);
    if (n <= 0) {
        return;
    }
    buf[n] = '\0';
    (void)hakios_tweaks_parse_skip_breadcrumb(buf, (size_t)n, (uint64_t)time(NULL), out_base, out_cap);
}

static void
say(const char *format, ...)
{
    char line[512];
    va_list args;
    int n, fd;

    va_start(args, format);
    n = vsnprintf(line, sizeof(line), format, args);
    va_end(args);
    if (n <= 0) {
        return;
    }
    if (n >= (int)sizeof(line)) {
        n = (int)sizeof(line) - 1;
    }
    fd = open("/dev/console", O_WRONLY | O_NOCTTY | O_CLOEXEC);
    if (fd >= 0) {
        (void)write(fd, line, (size_t)n);
        close(fd);
    }
}

static const char *
executable_name(void)
{
    static char path[1024];
    uint32_t size = (uint32_t)sizeof(path);
    char *slash;

    if (_NSGetExecutablePath(path, &size) != 0) {
        return getprogname();
    }
    slash = strrchr(path, '/');
    return slash != NULL ? slash + 1 : path;
}

static bool
bundle_identifier(char *out, size_t size)
{
    CFBundleRef bundle = CFBundleGetMainBundle();
    CFStringRef identifier;

    if (bundle == NULL) {
        return false;
    }
    identifier = CFBundleGetIdentifier(bundle);
    return identifier != NULL &&
           CFStringGetCString(identifier, out, (CFIndex)size, kCFStringEncodingUTF8);
}

static bool
bundle_executable_name(char *out, size_t size)
{
    CFBundleRef bundle = CFBundleGetMainBundle();
    if (bundle == NULL) {
        return false;
    }
    CFTypeRef val = CFBundleGetValueForInfoDictionaryKey(bundle, CFSTR("CFBundleExecutable"));
    if (val == NULL || CFGetTypeID(val) != CFStringGetTypeID()) {
        return false;
    }
    return CFStringGetCString((CFStringRef)val, out, (CFIndex)size, kCFStringEncodingUTF8);
}

static bool
array_has_executable(CFArrayRef array, const char *want_exec, const char *want_bundle_exec)
{
    CFIndex count = array != NULL ? CFArrayGetCount(array) : 0;

    if (want_exec == NULL && want_bundle_exec == NULL) {
        return false;
    }
    for (CFIndex i = 0; i < count; ++i) {
        CFStringRef str = (CFStringRef)CFArrayGetValueAtIndex(array, i);
        char text[256];

        if (str != NULL && CFGetTypeID(str) == CFStringGetTypeID() &&
            CFStringGetCString(str, text, (CFIndex)sizeof(text), kCFStringEncodingUTF8)) {
            if (want_exec != NULL && hakios_tweaks_streq_ci(text, want_exec)) {
                return true;
            }
            if (want_bundle_exec != NULL && hakios_tweaks_streq_ci(text, want_bundle_exec)) {
                return true;
            }
        }
    }
    return false;
}

static bool
dyld_loaded_images_match_bundle(const char *bundle_id)
{
    uint32_t img_count = _dyld_image_count();
    for (uint32_t i = 0u; i < img_count; ++i) {
        const char *img_name = _dyld_get_image_name(i);
        if (img_name != NULL && hakios_tweaks_bundle_matches_image_path(bundle_id, img_name)) {
            return true;
        }
    }
    return false;
}

static bool
array_has_bundle(
    CFArrayRef array,
    const char *main_identifier,
    bool *out_has_framework_bundles)
{
    CFIndex count = array != NULL ? CFArrayGetCount(array) : 0;

    if (out_has_framework_bundles != NULL) {
        *out_has_framework_bundles = false;
    }

    for (CFIndex i = 0; i < count; ++i) {
        CFStringRef str = (CFStringRef)CFArrayGetValueAtIndex(array, i);
        char text[256];

        if (str == NULL || CFGetTypeID(str) != CFStringGetTypeID()) {
            continue;
        }
        if (!CFStringGetCString(str, text, (CFIndex)sizeof(text), kCFStringEncodingUTF8) ||
            text[0] == '\0') {
            continue;
        }
        /* App 级 ID 仅比对进程主 main_identifier（大小写无关），绝不跨框架误匹配 */
        if (hakios_tweaks_is_app_only_bundle_id(text)) {
            if (main_identifier != NULL && hakios_tweaks_streq_ci(text, main_identifier)) {
                return true;
            }
            continue;
        }
        if (out_has_framework_bundles != NULL) {
            *out_has_framework_bundles = true;
        }
        /* 1. ElleKit/Substrate 原生语义：匹配进程内任意已加载 CFBundle（仅真实框架/Bundle ID） */
        if (CFBundleGetBundleWithIdentifier(str) != NULL) {
            return true;
        }
        CFMutableStringRef lower = CFStringCreateMutableCopy(kCFAllocatorDefault, 0, str);
        if (lower != NULL) {
            CFStringLowercase(lower, NULL);
            bool hit_lower = (CFBundleGetBundleWithIdentifier(lower) != NULL);
            CFRelease(lower);
            if (hit_lower) {
                return true;
            }
        }
        /* 2. 主进程 Bundle ID 大小写无关比对 */
        if (main_identifier != NULL && hakios_tweaks_streq_ci(text, main_identifier)) {
            return true;
        }
        /* 3. 早构造期框架类回退 */
        const char *fallback_cls = hakios_tweaks_bundle_fallback_class(text);
        if (fallback_cls != NULL && objc_getClass(fallback_cls) != Nil) {
            return true;
        }
        /* 4. 零 I/O dyld 已加载镜像框架/Bundle 名称匹配（含纯 C 框架与私有框架） */
        if (dyld_loaded_images_match_bundle(text)) {
            return true;
        }
    }
    return false;
}

static bool
array_has_class(CFArrayRef array)
{
    CFIndex count = array != NULL ? CFArrayGetCount(array) : 0;

    for (CFIndex i = 0; i < count; ++i) {
        CFStringRef str = (CFStringRef)CFArrayGetValueAtIndex(array, i);
        char text[256];

        if (str != NULL && CFGetTypeID(str) == CFStringGetTypeID() &&
            CFStringGetCString(str, text, (CFIndex)sizeof(text), kCFStringEncodingUTF8) &&
            objc_getClass(text) != Nil) {
            return true;
        }
    }
    return false;
}

static bool
array_matches_cfversion(CFArrayRef array)
{
    CFIndex count = array != NULL ? CFArrayGetCount(array) : 0;
    double vals[2] = { 0.0, 0.0 };
    size_t got = 0u;

    for (CFIndex i = 0; i < count && got < 2u; ++i) {
        CFTypeRef item = CFArrayGetValueAtIndex(array, i);
        if (item == NULL) {
            continue;
        }
        if (CFGetTypeID(item) == CFNumberGetTypeID()) {
            double v = 0.0;
            if (CFNumberGetValue((CFNumberRef)item, kCFNumberDoubleType, &v)) {
                vals[got++] = v;
            }
        } else if (CFGetTypeID(item) == CFStringGetTypeID()) {
            char buf[64];
            if (CFStringGetCString((CFStringRef)item, buf, (CFIndex)sizeof(buf), kCFStringEncodingUTF8)) {
                vals[got++] = strtod(buf, NULL);
            }
        }
    }
    return hakios_tweaks_eval_cfversion(kCFCoreFoundationVersionNumber, got, vals[0], vals[1]);
}

static CFArrayRef
filter_array(CFDictionaryRef filter, const char *key)
{
    CFStringRef name = CFStringCreateWithCString(NULL, key, kCFStringEncodingUTF8);
    CFArrayRef array = NULL;

    if (name != NULL) {
        CFTypeRef value = CFDictionaryGetValue(filter, name);
        if (value != NULL && CFGetTypeID(value) == CFArrayGetTypeID()) {
            array = (CFArrayRef)value;
        }
        CFRelease(name);
    }
    return array;
}

static bool
wanted_here_ex(
    const char *path,
    const char *name,
    const char *bundle_exec,
    const char *identifier,
    bool *out_may_match_later)
{
    if (out_may_match_later != NULL) {
        *out_may_match_later = false;
    }

    uint8_t buffer[65536];
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return false;
    }
    ssize_t n = read(fd, buffer, sizeof(buffer));
    close(fd);
    if (n <= 0) {
        return false;
    }

    CFDataRef data = CFDataCreate(NULL, buffer, (CFIndex)n);
    if (data == NULL) {
        return false;
    }
    CFPropertyListRef raw = CFPropertyListCreateWithData(NULL, data, kCFPropertyListImmutable, NULL, NULL);
    CFRelease(data);
    if (raw == NULL || CFGetTypeID(raw) != CFDictionaryGetTypeID()) {
        if (raw != NULL) {
            CFRelease(raw);
        }
        say("[hakios-tweaks] %s is not a valid plist\n", path);
        return false;
    }

    CFDictionaryRef plist = (CFDictionaryRef)raw;
    CFTypeRef filter_raw = CFDictionaryGetValue(plist, CFSTR("Filter"));
    if (filter_raw == NULL || CFGetTypeID(filter_raw) != CFDictionaryGetTypeID()) {
        CFRelease(plist);
        return true;
    }

    CFDictionaryRef filter = (CFDictionaryRef)filter_raw;
    CFArrayRef bundles = filter_array(filter, "Bundles");
    CFArrayRef executables = filter_array(filter, "Executables");
    CFArrayRef classes = filter_array(filter, "Classes");
    CFArrayRef cfver = filter_array(filter, "CoreFoundationVersion");

    bool has_fw_b = false;
    bool hit_b = bundles != NULL && array_has_bundle(bundles, identifier, &has_fw_b);
    bool hit_e = executables != NULL && array_has_executable(executables, name, bundle_exec);
    bool hit_c = classes != NULL && array_has_class(classes);
    bool hit_v = cfver != NULL && array_matches_cfversion(cfver);

    char mode_buf[32] = "";
    CFTypeRef mode = CFDictionaryGetValue(filter, CFSTR("Mode"));
    if (mode != NULL && CFGetTypeID(mode) == CFStringGetTypeID()) {
        (void)CFStringGetCString((CFStringRef)mode, mode_buf, (CFIndex)sizeof(mode_buf), kCFStringEncodingUTF8);
    }
    bool mode_all = hakios_tweaks_mode_is_all(mode_buf);

    bool wanted = hakios_tweaks_eval_filter(
        bundles != NULL, hit_b,
        executables != NULL, hit_e,
        classes != NULL, hit_c,
        cfver != NULL, hit_v,
        mode_all);
    if (!wanted && out_may_match_later != NULL) {
        *out_may_match_later = hakios_tweaks_filter_may_match_later(
            bundles != NULL, hit_b, has_fw_b,
            executables != NULL, hit_e,
            classes != NULL,
            cfver != NULL, hit_v,
            mode_all);
    }
    CFRelease(plist);
    return wanted;
}

static bool
safe_mode_active(void)
{
    struct stat st;

    if (hakios_tweaks_is_safe_mode_env(getenv("RW_NO_TWEAKS")) ||
        hakios_tweaks_is_safe_mode_env(getenv("HAKIOS_NO_TWEAKS")) ||
        hakios_tweaks_is_safe_mode_env(getenv("DISABLE_TWEAKS"))) {
        return true;
    }
    if (stat(HAKIOS_TWEAKS_SAFE_MODE_PATH_1, &st) == 0 ||
        stat(HAKIOS_TWEAKS_SAFE_MODE_PATH_2, &st) == 0) {
        return true;
    }
    return false;
}

static int
cmp_cstr(const void *a, const void *b)
{
    const char *sa = *(const char *const *)a;
    const char *sb = *(const char *const *)b;
    return hakios_tweaks_cmp_plist_name(sa, sb);
}

static int
cmp_cstr_legacy(const void *a, const void *b)
{
    const char *sa = *(const char *const *)a;
    const char *sb = *(const char *const *)b;
    return strcmp(sa, sb);
}

static bool
dylib_links_sb_only_framework(const char *dylib_path)
{
    uint8_t hdr[32768];
    int fd;
    ssize_t n;

    if (dylib_path == NULL || dylib_path[0] == '\0') {
        return false;
    }
    fd = open(dylib_path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return false;
    }
    n = pread(fd, hdr, sizeof(hdr), 0);
    if (n <= 0) {
        close(fd);
        return false;
    }
    if (hakios_tweaks_macho_links_sb_only_framework(hdr, (size_t)n)) {
        close(fd);
        return true;
    }

    uint64_t slice_offs[4];
    uint64_t slice_sizes[4];
    size_t nslices = hakios_tweaks_macho_collect_arm64_fat_slices(
        hdr, (size_t)n, slice_offs, slice_sizes, 4u);
    for (size_t i = 0u; i < nslices; ++i) {
        if (slice_offs[i] < 8u || slice_sizes[i] == 0u || slice_offs[i] > (uint64_t)INT64_MAX) {
            continue;
        }
        uint64_t want = slice_sizes[i] < (uint64_t)sizeof(hdr) ? slice_sizes[i] : (uint64_t)sizeof(hdr);
        if (slice_offs[i] >= (uint64_t)n || want > (uint64_t)n - slice_offs[i]) {
            ssize_t sn = pread(fd, hdr, (size_t)want, (off_t)slice_offs[i]);
            if (sn > 0 && hakios_tweaks_macho_links_sb_only_framework(hdr, (size_t)sn)) {
                close(fd);
                return true;
            }
        }
    }
    close(fd);
    return false;
}

static void
deferred_rescan_work(void *ctx)
{
    (void)ctx;
    pthread_mutex_lock(&g_rescan_mutex);
    __atomic_store_n(&g_rescan_scheduled, 0, __ATOMIC_RELEASE);

    if (__atomic_load_n(&g_pending_remaining, __ATOMIC_ACQUIRE) <= 0) {
        pthread_mutex_unlock(&g_rescan_mutex);
        return;
    }

    const char *who = g_has_bundle_id ? g_bundle_id : NULL;
    const char *bexec = g_has_bundle_exec ? g_bundle_exec : NULL;
    bool is_sb = hakios_tweaks_is_springboard_process(g_proc_name, who);

    for (int i = 0; i < g_pending_cnt; ++i) {
        if (g_pending[i].loaded) {
            continue;
        }
        bool still_watch = false;
        if (wanted_here_ex(g_pending[i].plist, g_proc_name, bexec, who, &still_watch)) {
            g_pending[i].loaded = true;
            __atomic_sub_fetch(&g_pending_remaining, 1, __ATOMIC_ACQ_REL);
            if (!is_sb && dylib_links_sb_only_framework(g_pending[i].dylib)) {
                say("[hakios-tweaks] %s skipped %s (SpringBoard-only framework dep)\n",
                    g_proc_name, g_pending[i].dylib);
                continue;
            }
            apply_ellekit_thread_safety_guard(g_proc_name, true);
            if (dlopen(g_pending[i].dylib, RTLD_NOW | RTLD_GLOBAL) != NULL) {
                apply_ellekit_thread_safety_guard(g_proc_name, false);
                say("[hakios-tweaks] %s deferred-loaded %s\n", g_proc_name, g_pending[i].dylib);
            } else {
                const char *err = dlerror();
                say("[hakios-tweaks] %s deferred FAILED %s: %s\n",
                    g_proc_name, g_pending[i].dylib, err != NULL ? err : "?");
            }
        }
    }
    pthread_mutex_unlock(&g_rescan_mutex);
}

static void
on_dyld_image_added(const struct mach_header *mh, intptr_t vmaddr_slide)
{
    (void)mh;
    (void)vmaddr_slide;
    /* 跳过注册瞬间已有镜像的回放，仅在后续真正懒加载新镜像时异步重扫；绝不在 dyld 锁内调 dlopen/ObjC */
    if (!__atomic_load_n(&g_dyld_reg_done, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&g_pending_remaining, __ATOMIC_ACQUIRE) <= 0 ||
        g_deferred_queue == NULL) {
        return;
    }
    if (__atomic_exchange_n(&g_rescan_scheduled, 1, __ATOMIC_ACQ_REL) == 0) {
        dispatch_async_f(g_deferred_queue, NULL, deferred_rescan_work);
    }
}

static void
load_tweaks_for_process(const char *name)
{
    struct stat probe_st;
    /* 极速快路径：无 /var/jb/usr/lib/TweakInject 时 1~2 次 stat 立即返回，零开销 */
    if (stat(g_tweak_dirs[0], &probe_st) != 0 && stat(g_tweak_dirs[1], &probe_st) != 0) {
        return;
    }

    if (safe_mode_active()) {
        say("[hakios-tweaks] %s: safe mode active, skipping TweakInject\n", name);
        return;
    }

    snprintf(g_proc_name, sizeof(g_proc_name), "%s", name != NULL ? name : "");
    g_has_bundle_id = bundle_identifier(g_bundle_id, sizeof(g_bundle_id));
    g_has_bundle_exec = bundle_executable_name(g_bundle_exec, sizeof(g_bundle_exec));
    const char *who = g_has_bundle_id ? g_bundle_id : NULL;
    const char *bexec = g_has_bundle_exec ? g_bundle_exec : NULL;
    bool is_sb = hakios_tweaks_is_springboard_process(name, who);

    char seen_names[128][128];
    int seen_cnt = 0;
    int match_cnt = 0;
    int opened = 0;
    int tried = 0;

    /* Pass 1: 严格单线程完成全部 plist 过滤与 SB-only 检查（零插件后台线程竞争 CFPropertyList/dyld） */
    for (unsigned d = 0; d < sizeof(g_tweak_dirs) / sizeof(g_tweak_dirs[0]); ++d) {
        const char *where = g_tweak_dirs[d];
        struct stat st;
        if (d > 0u && lstat(where, &st) == 0 && S_ISLNK(st.st_mode)) {
            continue;
        }
        DIR *dir = opendir(where);
        if (dir == NULL) {
            continue;
        }

        char *names[128];
        int nnames = 0;
        struct dirent *entry;
        while ((entry = readdir(dir)) != NULL && nnames < 128) {
            if (!hakios_tweaks_is_valid_plist_name(entry->d_name)) {
                continue;
            }
            names[nnames] = strdup(entry->d_name);
            if (names[nnames] != NULL) {
                ++nnames;
            }
        }
        closedir(dir);

        if (nnames > 1) {
            if (hakios_tweaks_is_safe_mode_env(getenv("HAKIOS_R956_LEGACY_SORT"))) {
                qsort(names, (size_t)nnames, sizeof(names[0]), cmp_cstr_legacy);
            } else {
                qsort(names, (size_t)nnames, sizeof(names[0]), cmp_cstr);
            }
        }
        for (int i = 0; i < nnames; ++i) {
            char plist[1024];
            char dylib[1024];
            bool dup = false;

            for (int k = 0; k < seen_cnt; ++k) {
                if (strcmp(seen_names[k], names[i]) == 0) {
                    dup = true;
                    break;
                }
            }
            if (!dup &&
                hakios_tweaks_build_pair_paths(where, names[i], plist, sizeof(plist), dylib, sizeof(dylib))) {
                struct stat dst;
                if (stat(dylib, &dst) == 0 && S_ISREG(dst.st_mode)) {
                    if (seen_cnt < 128) {
                        snprintf(seen_names[seen_cnt++], sizeof(seen_names[0]), "%s", names[i]);
                    }
                    bool may_later = false;
                    if (wanted_here_ex(plist, name, bexec, who, &may_later)) {
                        if (!is_sb && dylib_links_sb_only_framework(dylib)) {
                            say("[hakios-tweaks] %s skipped %s (SpringBoard-only framework dep)\n",
                                name, dylib);
                        } else if (match_cnt < 128) {
                            snprintf(g_matched_dylibs[match_cnt++], sizeof(g_matched_dylibs[0]), "%s", dylib);
                        }
                    } else if (may_later && g_pending_cnt < 128) {
                        snprintf(g_pending[g_pending_cnt].plist, sizeof(g_pending[0].plist), "%s", plist);
                        snprintf(g_pending[g_pending_cnt].dylib, sizeof(g_pending[0].dylib), "%s", dylib);
                        g_pending[g_pending_cnt].loaded = false;
                        ++g_pending_cnt;
                    }
                }
            }
            free(names[i]);
        }
    }

    /* Pass 2: 仅当本进程确有命中插件时，先关停 ElleKit thread_suspend 死锁路径再按序 dlopen */
    if (match_cnt > 0) {
        apply_ellekit_thread_safety_guard(name, true);

        bool ctor_defer = hakios_tweaks_should_defer_ctor_async(
            is_sb, getenv("HAKIOS_R958_NO_CTOR_ASYNC_DEFER"));
        if (ctor_defer) {
            g_real_dispatch_async = (uintptr_t)dlsym(RTLD_DEFAULT, "dispatch_async");
            g_real_dispatch_async_f = (uintptr_t)dlsym(RTLD_DEFAULT, "dispatch_async_f");
            if (g_real_dispatch_async != 0u || g_real_dispatch_async_f != 0u) {
                g_pass2_thread = pthread_self();
                _dyld_register_func_for_add_image(on_dyld_pass2_add_image);
            } else {
                ctor_defer = false;
            }
        }

        bool wd_armed = hakios_tweaks_should_arm_sb_watchdog(is_sb, getenv("HAKIOS_R958_NO_TWEAK_WATCHDOG"));
        char skip_base[256] = "";
        struct SbWatchdogCtx wd_ctx;
        pthread_t wd_tid;
        bool wd_started = false;

        if (wd_armed) {
            consume_sb_skip_breadcrumb(skip_base, sizeof(skip_base));
            memset(&wd_ctx, 0, sizeof(wd_ctx));
            pthread_mutex_init(&wd_ctx.mu, NULL);
            pthread_cond_init(&wd_ctx.cv, NULL);
            wd_ctx.count = match_cnt;
            wd_ctx.cur_idx = -1;
            wd_ctx.seq = 0u;
            wd_ctx.done = false;
            wd_ctx.timeout_sec = hakios_tweaks_watchdog_timeout_sec(getenv("HAKIOS_R958_TWEAK_TIMEOUT_SEC"));
            if (pthread_create(&wd_tid, NULL, sb_watchdog_thread, &wd_ctx) == 0) {
                wd_started = true;
            } else {
                pthread_cond_destroy(&wd_ctx.cv);
                pthread_mutex_destroy(&wd_ctx.mu);
            }
        }

        for (int i = 0; i < match_cnt; ++i) {
            const char *dylib = g_matched_dylibs[i];
            if (hakios_tweaks_should_skip_one_shot(dylib, skip_base)) {
                say("[hakios-tweaks] %s: r958 one-shot skipped hung tweak %s\n", name, dylib);
                continue;
            }
            if (wd_started) {
                pthread_mutex_lock(&wd_ctx.mu);
                wd_ctx.cur_idx = i;
                wd_ctx.seq++;
                pthread_cond_signal(&wd_ctx.cv);
                pthread_mutex_unlock(&wd_ctx.mu);
            }
            ++tried;
            if (ctor_defer) {
                __atomic_store_n(&g_in_pass2_dlopen, 1, __ATOMIC_RELEASE);
            }
            void *handle = dlopen(dylib, RTLD_NOW | RTLD_GLOBAL);
            if (ctor_defer) {
                __atomic_store_n(&g_in_pass2_dlopen, 0, __ATOMIC_RELEASE);
                flush_deferred_ctor_async();
            }
            if (handle != NULL) {
                apply_ellekit_thread_safety_guard(name, false);
                ++opened;
                say("[hakios-tweaks] %s loaded %s\n", name, dylib);
            } else {
                const char *err = dlerror();
                say("[hakios-tweaks] %s FAILED %s: %s\n", name, dylib, err != NULL ? err : "?");
            }
        }

        if (ctor_defer) {
            say("[hakios-tweaks] %s: r958-respring-v7 ctor-async-defer done (rebound=%d deferred=%d)\n",
                name, g_ctor_rebound_slots, g_ctor_deferred_total);
        }

        if (wd_started) {
            pthread_mutex_lock(&wd_ctx.mu);
            wd_ctx.done = true;
            pthread_cond_signal(&wd_ctx.cv);
            pthread_mutex_unlock(&wd_ctx.mu);
            (void)pthread_join(wd_tid, NULL);
            pthread_cond_destroy(&wd_ctx.cv);
            pthread_mutex_destroy(&wd_ctx.mu);
        }
    }

    if (g_pending_cnt > 0) {
        __atomic_store_n(&g_pending_remaining, g_pending_cnt, __ATOMIC_RELEASE);
        if (objc_getClass("UIApplication") != Nil) {
            g_deferred_queue = dispatch_get_main_queue();
        } else {
            g_deferred_queue = dispatch_queue_create("com.hakios.tweaks.deferred", DISPATCH_QUEUE_SERIAL);
        }
        if (g_deferred_queue != NULL) {
            _dyld_register_func_for_add_image(on_dyld_image_added);
            __atomic_store_n(&g_dyld_reg_done, 1, __ATOMIC_RELEASE);
        }
    }

    if (tried > 0) {
        say("[hakios-tweaks] %s (%s): %d/%d tweaks opened, %d deferred-watch (r956-filter-v5 r958-respring-v7)\n",
            name, who != NULL ? who : "no-bundle", opened, tried, g_pending_cnt);
    }
}

__attribute__((constructor))
static void
hakios_tweaks_init(void)
{
    if (__atomic_exchange_n(&g_tweaks_ran, 1, __ATOMIC_ACQ_REL) != 0) {
        return;
    }
    const char *name = executable_name();
    if (hakios_tweaks_should_skip_process(name)) {
        return;
    }
    load_tweaks_for_process(name);
}

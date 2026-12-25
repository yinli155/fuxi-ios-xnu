/*
 * libhakios.obs.dylib: Boot-window observation-only dylib for profiled and powerd (20F66).
 *
 * Strictly zero behavioral changes:
 * - Only activates when /redwood/etc/az_boot_profile exists and process is profiled or powerd.
 * - Uses the exact same monotonic clock (mach_absolute_time + mach_timebase_info -> us) as
 *   SpringBoard az_boot_us() and backboardd fx_time_us().
 * - Emits bounded single-line records to /dev/console within the first 45s (<= 64 lines/proc).
 * - Never prints profile contents, credentials, or free-form reason strings.
 * - Strictly validates Mach-O path, relative offset (or DSC address), argument count, and
 *   ObjC type encoding before swizzling; silently skips on any mismatch.
 * - Links only CoreFoundation, libobjc, and libSystem (zero PrivateFrameworks, zero Foundation).
 */

#include <Block.h>
#include <CoreFoundation/CoreFoundation.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <mach/mach_time.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/resource.h>
#include <unistd.h>

extern const void *_dyld_get_shared_cache_range(size_t *length);
extern int proc_pid_rusage(int pid, int flavor, rusage_info_t *buffer);

#define OBS_CACHE_BASE         0x180000000UL
#define OBS_WINDOW_US          45000000ULL
#define OBS_MAX_LOGS           64u
#define OBS_MAX_PA_FAST_LOGS   12u
#define OBS_MAX_PA_TOTAL_LOGS  20u
#define OBS_MAX_ACCEPT_LOGS    12u
#define OBS_PA_SLOW_US         50000ULL
#define OBS_GATE_PATH          "/redwood/etc/az_boot_profile"
#define OBS_PROFILED_PATH      "/usr/libexec/profiled"
#define OBS_POWERD_PATH        "/System/Library/CoreServices/powerd.bundle/powerd"
#define OBS_MC_FRAMEWORK_PATH  "/System/Library/PrivateFrameworks/ManagedConfiguration.framework/ManagedConfiguration"
#define OBS_DMC_FRAMEWORK_PATH "/System/Library/PrivateFrameworks/DMCUtilities.framework/DMCUtilities"
#define OBS_FOUNDATION_PATH    "/System/Library/Frameworks/Foundation.framework/Foundation"

static mach_timebase_info_data_t g_tb;
static uint64_t g_ctor_us;
static pid_t g_pid;
static int g_console_fd = -1;
static unsigned g_log_count;
static uintptr_t g_dsc_slide;
static bool g_has_dsc;

static inline uint64_t
az_abstime_to_us(uint64_t t)
{
    if (!g_tb.denom) return 0;
    return (t / g_tb.denom * g_tb.numer +
            (t % g_tb.denom) * g_tb.numer / g_tb.denom) / 1000ULL;
}

static inline uint64_t
az_mono_us(void)
{
    return az_abstime_to_us(mach_absolute_time());
}

static inline bool
obs_window_active(uint64_t now_us)
{
    if (!g_ctor_us) return false;
    if (now_us >= g_ctor_us && (now_us - g_ctor_us) > OBS_WINDOW_US) return false;
    return __atomic_load_n(&g_log_count, __ATOMIC_RELAXED) < OBS_MAX_LOGS;
}

static void
obs_console_init(void)
{
    int fd = open("/dev/console", O_WRONLY | O_NOCTTY | O_CLOEXEC);
    if (fd >= 0) {
        g_console_fd = fd;
    }
}

static void __attribute__((format(printf, 1, 2)))
obs_log(const char *fmt, ...)
{
    int fd = g_console_fd;
    if (fd < 0) return;

    uint64_t now = az_mono_us();
    if (now >= g_ctor_us && (now - g_ctor_us) > OBS_WINDOW_US) return;

    unsigned n = __atomic_fetch_add(&g_log_count, 1u, __ATOMIC_RELAXED);
    if (n >= OBS_MAX_LOGS) return;

    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    int len = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (len <= 0) return;
    if ((size_t)len >= sizeof(buf)) {
        len = (int)(sizeof(buf) - 1);
        buf[len - 1] = '\n';
    }
    (void)write(fd, buf, (size_t)len);
}

static Method
obs_find_exec_method(Class cls, const char *sel_name, const char *expected_path,
                     uintptr_t expected_off, unsigned expected_args, const char *expected_types)
{
    if (!cls || !sel_name || !expected_path || !expected_types) return NULL;
    Method m = class_getInstanceMethod(cls, sel_registerName(sel_name));
    if (!m) return NULL;
    IMP imp = method_getImplementation(m);
    if (!imp) return NULL;
    if (method_getNumberOfArguments(m) != expected_args) return NULL;
    const char *enc = method_getTypeEncoding(m);
    if (!enc || strcmp(enc, expected_types) != 0) return NULL;

    Dl_info info;
    memset(&info, 0, sizeof(info));
    if (!dladdr((void *)imp, &info) || !info.dli_fbase || !info.dli_fname) return NULL;
    if (strcmp(info.dli_fname, expected_path) != 0) return NULL;
    if ((uintptr_t)imp - (uintptr_t)info.dli_fbase != expected_off) return NULL;
    return m;
}

static Method
obs_find_dsc_method(Class cls, const char *sel_name, const char *expected_fname,
                    uintptr_t expected_va, unsigned expected_args, const char *expected_types)
{
    if (!g_has_dsc || !cls || !sel_name || !expected_fname || !expected_types) return NULL;
    Method m = class_getInstanceMethod(cls, sel_registerName(sel_name));
    if (!m) return NULL;
    IMP imp = method_getImplementation(m);
    if (!imp) return NULL;
    if (method_getNumberOfArguments(m) != expected_args) return NULL;
    const char *enc = method_getTypeEncoding(m);
    if (!enc || strcmp(enc, expected_types) != 0) return NULL;
    if ((uintptr_t)imp != g_dsc_slide + expected_va) return NULL;

    Dl_info info;
    memset(&info, 0, sizeof(info));
    if (!dladdr((void *)imp, &info) || !info.dli_fname) return NULL;
    if (strcmp(info.dli_fname, expected_fname) != 0) return NULL;
    return m;
}

static uint64_t
obs_proc_spawn_us(void)
{
    struct rusage_info_v4 ri;
    memset(&ri, 0, sizeof(ri));
    if (proc_pid_rusage(g_pid, RUSAGE_INFO_V4, (rusage_info_t *)&ri) != 0) return 0;
    return az_abstime_to_us(ri.ri_proc_start_abstime);
}

/* Safely hash an ObjC NSString/CFString without ever emitting its contents. */
static void
obs_hash_cfstring(id obj, unsigned *out_len, uint32_t *out_hash)
{
    *out_len = 0;
    *out_hash = 0;
    if (!obj) return;
    CFTypeRef ref = (CFTypeRef)obj;
    if (CFGetTypeID(ref) != CFStringGetTypeID()) return;
    char tmp[128];
    if (!CFStringGetCString((CFStringRef)ref, tmp, (CFIndex)sizeof(tmp), kCFStringEncodingUTF8)) {
        CFIndex n = CFStringGetLength((CFStringRef)ref);
        *out_len = n > 0 ? (unsigned)n : 0u;
        return;
    }
    uint32_t h = 2166136261u;
    unsigned i = 0;
    for (; tmp[i] != '\0'; ++i) {
        h ^= (uint8_t)tmp[i];
        h *= 16777619u;
    }
    *out_len = i;
    *out_hash = h;
}

/* Extract only a sanitized public com.apple.* Mach service name from NSXPCListener. */
static void
obs_safe_service_name(id listener, char *out, size_t out_sz)
{
    static const char kOther[] = "other";
    if (!out || out_sz < sizeof(kOther)) return;
    memcpy(out, kOther, sizeof(kOther));
    if (!listener) return;
    SEL sel = sel_registerName("serviceName");
    if (!class_respondsToSelector(object_getClass(listener), sel)) return;
    id s = ((id (*)(id, SEL))objc_msgSend)(listener, sel);
    if (!s || CFGetTypeID((CFTypeRef)s) != CFStringGetTypeID()) return;
    char raw[96];
    if (!CFStringGetCString((CFStringRef)s, raw, (CFIndex)sizeof(raw), kCFStringEncodingUTF8)) return;
    if (strncmp(raw, "com.apple.", 10) != 0) return;
    size_t j = 0;
    for (size_t i = 0; raw[i] != '\0' && j + 1 < out_sz; ++i) {
        char c = raw[i];
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
        if (!ok) return;
        out[j++] = c;
    }
    if (j > 0) out[j] = '\0';
}

static int
obs_xpc_conn_pid(id conn)
{
    if (!conn) return -1;
    SEL sel = sel_registerName("processIdentifier");
    if (!class_respondsToSelector(object_getClass(conn), sel)) return -1;
    return ((int (*)(id, SEL))objc_msgSend)(conn, sel);
}

static long
obs_nserror_code(id err)
{
    if (!err) return 0;
    SEL sel = sel_registerName("code");
    if (!class_respondsToSelector(object_getClass(err), sel)) return -1;
    return ((long (*)(id, SEL))objc_msgSend)(err, sel);
}

/* =========================================================================
 * profiled observation hooks (20F66 /usr/libexec/profiled)
 * ========================================================================= */

enum profiled_stage {
    PSTAGE_OTHER = 0,
    PSTAGE_SERVER_START = 1,
    PSTAGE_PREPARE = 2,
    PSTAGE_WAIT_MIG = 3,
    PSTAGE_MIGRATE = 4,
    PSTAGE_BG_MGR = 5
};

static const char *
pstage_name(enum profiled_stage s)
{
    switch (s) {
    case PSTAGE_SERVER_START: return "server_start";
    case PSTAGE_PREPARE:      return "prepare";
    case PSTAGE_WAIT_MIG:     return "wait_mig";
    case PSTAGE_MIGRATE:      return "migrate";
    case PSTAGE_BG_MGR:       return "bg_mgr";
    default:                  return "other";
    }
}

static _Thread_local enum profiled_stage t_pstage = PSTAGE_OTHER;
static _Thread_local unsigned t_srv_seq = 0;
static _Thread_local int t_caller_pid = -1;

static unsigned g_pa_seq;
static unsigned g_pa_logged;
static unsigned g_listener_resume_seq;
static unsigned g_conn_seq;
static unsigned g_srv_seq;
static unsigned g_migrate_ran;

static void (*orig_mc_server_start)(id, SEL);
static id   (*orig_mc_power_assert_init)(id, SEL, id);
static id   (*orig_dmc_power_assert_init)(id, SEL, id);
static void (*orig_xpc_listener_resume)(id, SEL);
static BOOL (*orig_mc_delegate_accept)(id, SEL, id, id);
static id   (*orig_mc_servicer_xpc_conn)(id, SEL);
static void (*orig_mc_servicer_wait)(id, SEL, BOOL, id);
static void (*orig_mc_server_wait)(id, SEL, BOOL, id);
static void (*orig_mc_prepare)(id, SEL);
static void (*orig_mc_migrate)(id, SEL, id);
static void (*orig_mc_set_migrated)(id, SEL, BOOL);
static void (*orig_mc_bg_start)(id, SEL);

typedef void (^obs_err_block_t)(id);

static void
hook_mc_server_start(id self, SEL cmd)
{
    uint64_t begin = az_mono_us();
    enum profiled_stage prev = t_pstage;
    t_pstage = PSTAGE_SERVER_START;
    orig_mc_server_start(self, cmd);
    t_pstage = prev;
    uint64_t end = az_mono_us();
    obs_log("az-obs-profiled: op=server_start pid=%d begin=%llu end=%llu dur=%llu\n",
            (int)g_pid, begin, end, end >= begin ? (end - begin) : 0ULL);
}

static id
hook_mc_power_assert_init(id self, SEL cmd, id reason)
{
    uint64_t begin = az_mono_us();
    id ret = orig_mc_power_assert_init(self, cmd, reason);
    uint64_t end = az_mono_us();
    if (obs_window_active(end)) {
        unsigned seq = __atomic_add_fetch(&g_pa_seq, 1u, __ATOMIC_RELAXED);
        uint64_t dur = end >= begin ? (end - begin) : 0ULL;
        unsigned logged = __atomic_load_n(&g_pa_logged, __ATOMIC_RELAXED);
        if (logged < OBS_MAX_PA_FAST_LOGS || (dur >= OBS_PA_SLOW_US && logged < OBS_MAX_PA_TOTAL_LOGS)) {
            if (__atomic_add_fetch(&g_pa_logged, 1u, __ATOMIC_RELAXED) <= OBS_MAX_PA_TOTAL_LOGS) {
                unsigned rlen = 0;
                uint32_t rhash = 0;
                obs_hash_cfstring(reason, &rlen, &rhash);
                obs_log("az-obs-profiled: op=power_assert cls=MC seq=%u pid=%d stage=%s rlen=%u rhash=%08x begin=%llu end=%llu dur=%llu\n",
                        seq, (int)g_pid, pstage_name(t_pstage), rlen, rhash, begin, end, dur);
            }
        }
    }
    return ret;
}

static id
hook_dmc_power_assert_init(id self, SEL cmd, id reason)
{
    uint64_t begin = az_mono_us();
    id ret = orig_dmc_power_assert_init(self, cmd, reason);
    uint64_t end = az_mono_us();
    if (obs_window_active(end)) {
        unsigned seq = __atomic_add_fetch(&g_pa_seq, 1u, __ATOMIC_RELAXED);
        uint64_t dur = end >= begin ? (end - begin) : 0ULL;
        unsigned logged = __atomic_load_n(&g_pa_logged, __ATOMIC_RELAXED);
        if (logged < OBS_MAX_PA_FAST_LOGS || (dur >= OBS_PA_SLOW_US && logged < OBS_MAX_PA_TOTAL_LOGS)) {
            if (__atomic_add_fetch(&g_pa_logged, 1u, __ATOMIC_RELAXED) <= OBS_MAX_PA_TOTAL_LOGS) {
                unsigned rlen = 0;
                uint32_t rhash = 0;
                obs_hash_cfstring(reason, &rlen, &rhash);
                obs_log("az-obs-profiled: op=power_assert cls=DMC seq=%u pid=%d stage=%s rlen=%u rhash=%08x begin=%llu end=%llu dur=%llu\n",
                        seq, (int)g_pid, pstage_name(t_pstage), rlen, rhash, begin, end, dur);
            }
        }
    }
    return ret;
}

static void
hook_xpc_listener_resume(id self, SEL cmd)
{
    unsigned idx = __atomic_add_fetch(&g_listener_resume_seq, 1u, __ATOMIC_RELAXED);
    if (idx > 2u) {
        orig_xpc_listener_resume(self, cmd);
        return;
    }
    uint64_t begin = az_mono_us();
    char svc[64];
    obs_safe_service_name(self, svc, sizeof(svc));
    orig_xpc_listener_resume(self, cmd);
    uint64_t end = az_mono_us();
    obs_log("az-obs-profiled: op=service_ready idx=%u pid=%d svc=%s begin=%llu end=%llu dur=%llu\n",
            idx, (int)g_pid, svc, begin, end, end >= begin ? (end - begin) : 0ULL);
}

static BOOL
hook_mc_delegate_accept(id self, SEL cmd, id listener, id new_conn)
{
    uint64_t begin = az_mono_us();
    BOOL ok = orig_mc_delegate_accept(self, cmd, listener, new_conn);
    uint64_t end = az_mono_us();
    if (obs_window_active(end)) {
        unsigned cseq = __atomic_add_fetch(&g_conn_seq, 1u, __ATOMIC_RELAXED);
        if (cseq <= OBS_MAX_ACCEPT_LOGS) {
            int caller_pid = obs_xpc_conn_pid(new_conn);
            obs_log("az-obs-profiled: op=accept pid=%d conn_seq=%u caller_pid=%d ok=%d accept_us=%llu dur=%llu\n",
                    (int)g_pid, cseq, caller_pid, ok ? 1 : 0, end, end >= begin ? (end - begin) : 0ULL);
        }
    }
    return ok;
}

static void
hook_mc_servicer_wait(id self, SEL cmd, BOOL post_restore, id completion)
{
    uint64_t recv_us = az_mono_us();
    if (!obs_window_active(recv_us)) {
        orig_mc_servicer_wait(self, cmd, post_restore, completion);
        return;
    }
    unsigned seq = __atomic_add_fetch(&g_srv_seq, 1u, __ATOMIC_RELAXED);
    int caller_pid = -1;
    if (orig_mc_servicer_xpc_conn) {
        id conn = orig_mc_servicer_xpc_conn(self, sel_registerName("xpcConnection"));
        caller_pid = obs_xpc_conn_pid(conn);
    }
    obs_log("az-obs-profiled: op=servicer_wait pid=%d srv_seq=%u caller_pid=%d post=%d recv_us=%llu\n",
            (int)g_pid, seq, caller_pid, post_restore ? 1 : 0, recv_us);

    unsigned prev_seq = t_srv_seq;
    int prev_caller = t_caller_pid;
    t_srv_seq = seq;
    t_caller_pid = caller_pid;
    orig_mc_servicer_wait(self, cmd, post_restore, completion);
    t_srv_seq = prev_seq;
    t_caller_pid = prev_caller;
}

static void
hook_mc_server_wait(id self, SEL cmd, BOOL post_restore, id completion)
{
    uint64_t recv_us = az_mono_us();
    if (!obs_window_active(recv_us)) {
        orig_mc_server_wait(self, cmd, post_restore, completion);
        return;
    }
    unsigned seq = t_srv_seq;
    int caller_pid = t_caller_pid;
    if (seq == 0u) {
        seq = __atomic_add_fetch(&g_srv_seq, 1u, __ATOMIC_RELAXED);
        caller_pid = 0;
    }
    obs_log("az-obs-profiled: op=server_wait pid=%d srv_seq=%u caller_pid=%d post=%d recv_us=%llu has_cb=%d\n",
            (int)g_pid, seq, caller_pid, post_restore ? 1 : 0, recv_us, completion != nil ? 1 : 0);

    enum profiled_stage prev = t_pstage;
    t_pstage = PSTAGE_WAIT_MIG;
    if (completion != nil) {
        obs_err_block_t orig_comp = (obs_err_block_t)completion;
        int post_flag = post_restore ? 1 : 0;
        /*
         * 20F66 profiled waitForMigration... (0x5b6c) is ARC-compiled with compact strong-object
         * block layout (0x200) and calls objc_retain (NOT Block_copy) on completion.
         * Promote wrapper to an NSMallocBlock before handing off, then release our reference.
         */
        obs_err_block_t stack_wrapped = ^(id err) {
            uint64_t reply_us = az_mono_us();
            long err_code = obs_nserror_code(err);
            obs_log("az-obs-profiled: op=wait_reply pid=%d srv_seq=%u caller_pid=%d post=%d recv_us=%llu reply_us=%llu dur=%llu err=%ld\n",
                    (int)g_pid, seq, caller_pid, post_flag, recv_us, reply_us,
                    reply_us >= recv_us ? (reply_us - recv_us) : 0ULL, err_code);
            orig_comp(err);
        };
        obs_err_block_t heap_wrapped = Block_copy(stack_wrapped);
        if (heap_wrapped != NULL) {
            orig_mc_server_wait(self, cmd, post_restore, (id)heap_wrapped);
            Block_release(heap_wrapped);
        } else {
            orig_mc_server_wait(self, cmd, post_restore, completion);
        }
    } else {
        orig_mc_server_wait(self, cmd, post_restore, nil);
    }
    t_pstage = prev;
}

static void
hook_mc_prepare(id self, SEL cmd)
{
    uint64_t begin = az_mono_us();
    enum profiled_stage prev = t_pstage;
    t_pstage = PSTAGE_PREPARE;
    orig_mc_prepare(self, cmd);
    t_pstage = prev;
    uint64_t end = az_mono_us();
    obs_log("az-obs-profiled: op=prepare pid=%d begin=%llu end=%llu dur=%llu\n",
            (int)g_pid, begin, end, end >= begin ? (end - begin) : 0ULL);
}

static void
hook_mc_migrate(id self, SEL cmd, id task_queue)
{
    __atomic_store_n(&g_migrate_ran, 1u, __ATOMIC_RELEASE);
    uint64_t begin = az_mono_us();
    enum profiled_stage prev = t_pstage;
    t_pstage = PSTAGE_MIGRATE;
    orig_mc_migrate(self, cmd, task_queue);
    t_pstage = prev;
    uint64_t end = az_mono_us();
    obs_log("az-obs-profiled: op=migrate pid=%d ran=1 begin=%llu end=%llu dur=%llu\n",
            (int)g_pid, begin, end, end >= begin ? (end - begin) : 0ULL);
}

static void
hook_mc_set_migrated(id self, SEL cmd, BOOL migrated)
{
    orig_mc_set_migrated(self, cmd, migrated);
    uint64_t at = az_mono_us();
    unsigned ran = __atomic_load_n(&g_migrate_ran, __ATOMIC_ACQUIRE);
    obs_log("az-obs-profiled: op=migrated_set pid=%d val=%d migrate_ran=%u at=%llu\n",
            (int)g_pid, migrated ? 1 : 0, ran, at);
}

static void
hook_mc_bg_start(id self, SEL cmd)
{
    uint64_t begin = az_mono_us();
    enum profiled_stage prev = t_pstage;
    t_pstage = PSTAGE_BG_MGR;
    orig_mc_bg_start(self, cmd);
    t_pstage = prev;
    uint64_t end = az_mono_us();
    obs_log("az-obs-profiled: op=bg_mgr_start pid=%d begin=%llu end=%llu dur=%llu\n",
            (int)g_pid, begin, end, end >= begin ? (end - begin) : 0ULL);
}

static void
arm_profiled_obs(void)
{
    unsigned mask = 0;
    Method m;

    Class srv_cls = objc_getClass("MCProfileServiceServer");
    Class del_cls = objc_getClass("MCProfileServiceDelegate");
    Class svc_cls = objc_getClass("MCProfileServicer");
    Class mig_cls = objc_getClass("MCMigrator");
    Class bg_cls  = objc_getClass("MCBackgroundActivityManager");
    Class mc_pa   = objc_getClass("MCPowerAssertion");
    Class dmc_pa  = objc_getClass("DMCPowerAssertion");
    Class xpc_cls = objc_getClass("NSXPCListener");

    if ((m = obs_find_exec_method(srv_cls, "start", OBS_PROFILED_PATH, 0x27e0UL, 2u, "v16@0:8")) != NULL) {
        orig_mc_server_start = (void (*)(id, SEL))method_setImplementation(m, (IMP)hook_mc_server_start);
        mask |= (1u << 0);
    }
    if ((m = obs_find_dsc_method(mc_pa, "initWithReason:", OBS_MC_FRAMEWORK_PATH, 0x19ef30c38UL, 3u, "@24@0:8@16")) != NULL) {
        orig_mc_power_assert_init = (id (*)(id, SEL, id))method_setImplementation(m, (IMP)hook_mc_power_assert_init);
        mask |= (1u << 1);
    }
    if ((m = obs_find_dsc_method(dmc_pa, "initWithReason:", OBS_DMC_FRAMEWORK_PATH, 0x1a3642ce0UL, 3u, "@24@0:8@16")) != NULL) {
        orig_dmc_power_assert_init = (id (*)(id, SEL, id))method_setImplementation(m, (IMP)hook_dmc_power_assert_init);
        mask |= (1u << 2);
    }
    if ((m = obs_find_dsc_method(xpc_cls, "resume", OBS_FOUNDATION_PATH, 0x1811f2660UL, 2u, "v16@0:8")) != NULL) {
        orig_xpc_listener_resume = (void (*)(id, SEL))method_setImplementation(m, (IMP)hook_xpc_listener_resume);
        mask |= (1u << 3);
    }
    if ((m = obs_find_exec_method(del_cls, "listener:shouldAcceptNewConnection:", OBS_PROFILED_PATH, 0x46d00UL, 4u, "B32@0:8@16@24")) != NULL) {
        orig_mc_delegate_accept = (BOOL (*)(id, SEL, id, id))method_setImplementation(m, (IMP)hook_mc_delegate_accept);
        mask |= (1u << 4);
    }
    if ((m = obs_find_exec_method(svc_cls, "xpcConnection", OBS_PROFILED_PATH, 0x4c8c0UL, 2u, "@16@0:8")) != NULL) {
        orig_mc_servicer_xpc_conn = (id (*)(id, SEL))method_getImplementation(m);
        mask |= (1u << 5);
    }
    if ((m = obs_find_exec_method(svc_cls, "waitForMigrationIncludingPostRestoreMigration:completion:", OBS_PROFILED_PATH, 0x46ee4UL, 4u, "v28@0:8B16@?20")) != NULL) {
        orig_mc_servicer_wait = (void (*)(id, SEL, BOOL, id))method_setImplementation(m, (IMP)hook_mc_servicer_wait);
        mask |= (1u << 6);
    }
    if ((m = obs_find_exec_method(srv_cls, "waitForMigrationIncludingPostRestoreMigration:completion:", OBS_PROFILED_PATH, 0x5b6cUL, 4u, "v28@0:8B16@?20")) != NULL) {
        orig_mc_server_wait = (void (*)(id, SEL, BOOL, id))method_setImplementation(m, (IMP)hook_mc_server_wait);
        mask |= (1u << 7);
    }
    if ((m = obs_find_exec_method(srv_cls, "_workerQueuePrepareForService", OBS_PROFILED_PATH, 0x340cUL, 2u, "v16@0:8")) != NULL) {
        orig_mc_prepare = (void (*)(id, SEL))method_setImplementation(m, (IMP)hook_mc_prepare);
        mask |= (1u << 8);
    }
    if ((m = obs_find_exec_method(mig_cls, "migrateWithPostMigrationTaskQueue:", OBS_PROFILED_PATH, 0x2a020UL, 3u, "v24@0:8@16")) != NULL) {
        orig_mc_migrate = (void (*)(id, SEL, id))method_setImplementation(m, (IMP)hook_mc_migrate);
        mask |= (1u << 9);
    }
    if ((m = obs_find_exec_method(srv_cls, "setMemberQueueHasMigrated:", OBS_PROFILED_PATH, 0xf0d8UL, 3u, "v20@0:8B16")) != NULL) {
        orig_mc_set_migrated = (void (*)(id, SEL, BOOL))method_setImplementation(m, (IMP)hook_mc_set_migrated);
        mask |= (1u << 10);
    }
    if ((m = obs_find_exec_method(bg_cls, "start", OBS_PROFILED_PATH, 0x1600cUL, 2u, "v16@0:8")) != NULL) {
        orig_mc_bg_start = (void (*)(id, SEL))method_setImplementation(m, (IMP)hook_mc_bg_start);
        mask |= (1u << 11);
    }

    uint64_t spawn_us = obs_proc_spawn_us();
    obs_log("az-obs-profiled: op=ctor pid=%d spawn_us=%llu ctor_us=%llu delta_us=%llu armed=0x%x\n",
            (int)g_pid, spawn_us, g_ctor_us,
            (spawn_us && g_ctor_us >= spawn_us) ? (g_ctor_us - spawn_us) : 0ULL, mask);
}

/* =========================================================================
 * powerd observation hooks (20F66 /System/Library/CoreServices/powerd.bundle/powerd)
 * Verified IMP offsets against 20F66 powerd __objc_classlist:
 *   -[PMSmartPowerNapService init]                             = 0x4f3c  (@16@0:8)
 *   -[PMSmartPowerNapLocationMonitor registerForLocalLOISignals]  = 0x24850 (v16@0:8)
 *   -[PMSmartPowerNapLocationMonitor registerForRemoteLOISignals] = 0x24b90 (v16@0:8)
 *   -[PMSmartPowerNapPredictor initializeTrialClient]          = 0xd288  (v16@0:8)
 *   -[PMSmartPowerNapPredictor initMobileTimerMonitor]         = 0xa2fc  (v16@0:8)
 *   -[PMCoreSmartPowerNapService init]                         = 0x32058 (@16@0:8)
 * ========================================================================= */

static id   (*orig_pm_spn_init)(id, SEL);
static void (*orig_pm_local_loi)(id, SEL);
static void (*orig_pm_remote_loi)(id, SEL);
static void (*orig_pm_trial_client)(id, SEL);
static void (*orig_pm_timer_mon)(id, SEL);
static id   (*orig_pm_core_spn_init)(id, SEL);

static id
hook_pm_spn_init(id self, SEL cmd)
{
    uint64_t begin = az_mono_us();
    id ret = orig_pm_spn_init(self, cmd);
    uint64_t end = az_mono_us();
    obs_log("az-obs-powerd: op=spn_service_init pid=%d begin=%llu end=%llu dur=%llu\n",
            (int)g_pid, begin, end, end >= begin ? (end - begin) : 0ULL);
    return ret;
}

static void
hook_pm_local_loi(id self, SEL cmd)
{
    uint64_t begin = az_mono_us();
    orig_pm_local_loi(self, cmd);
    uint64_t end = az_mono_us();
    obs_log("az-obs-powerd: op=spn_local_loi pid=%d begin=%llu end=%llu dur=%llu\n",
            (int)g_pid, begin, end, end >= begin ? (end - begin) : 0ULL);
}

static void
hook_pm_remote_loi(id self, SEL cmd)
{
    uint64_t begin = az_mono_us();
    orig_pm_remote_loi(self, cmd);
    uint64_t end = az_mono_us();
    obs_log("az-obs-powerd: op=spn_remote_loi pid=%d begin=%llu end=%llu dur=%llu\n",
            (int)g_pid, begin, end, end >= begin ? (end - begin) : 0ULL);
}

static void
hook_pm_trial_client(id self, SEL cmd)
{
    uint64_t begin = az_mono_us();
    orig_pm_trial_client(self, cmd);
    uint64_t end = az_mono_us();
    obs_log("az-obs-powerd: op=spn_trial_client pid=%d begin=%llu end=%llu dur=%llu\n",
            (int)g_pid, begin, end, end >= begin ? (end - begin) : 0ULL);
}

static void
hook_pm_timer_mon(id self, SEL cmd)
{
    uint64_t begin = az_mono_us();
    orig_pm_timer_mon(self, cmd);
    uint64_t end = az_mono_us();
    obs_log("az-obs-powerd: op=spn_timer_mon pid=%d begin=%llu end=%llu dur=%llu\n",
            (int)g_pid, begin, end, end >= begin ? (end - begin) : 0ULL);
}

static id
hook_pm_core_spn_init(id self, SEL cmd)
{
    uint64_t begin = az_mono_us();
    id ret = orig_pm_core_spn_init(self, cmd);
    uint64_t end = az_mono_us();
    obs_log("az-obs-powerd: op=core_spn_init pid=%d begin=%llu end=%llu dur=%llu\n",
            (int)g_pid, begin, end, end >= begin ? (end - begin) : 0ULL);
    return ret;
}

static void
arm_powerd_obs(void)
{
    unsigned mask = 0;
    Method m;

    Class spn_cls  = objc_getClass("PMSmartPowerNapService");
    Class loc_cls  = objc_getClass("PMSmartPowerNapLocationMonitor");
    Class pred_cls = objc_getClass("PMSmartPowerNapPredictor");
    Class core_cls = objc_getClass("PMCoreSmartPowerNapService");

    if ((m = obs_find_exec_method(spn_cls, "init", OBS_POWERD_PATH, 0x4f3cUL, 2u, "@16@0:8")) != NULL) {
        orig_pm_spn_init = (id (*)(id, SEL))method_setImplementation(m, (IMP)hook_pm_spn_init);
        mask |= (1u << 0);
    }
    if ((m = obs_find_exec_method(loc_cls, "registerForLocalLOISignals", OBS_POWERD_PATH, 0x24850UL, 2u, "v16@0:8")) != NULL) {
        orig_pm_local_loi = (void (*)(id, SEL))method_setImplementation(m, (IMP)hook_pm_local_loi);
        mask |= (1u << 1);
    }
    if ((m = obs_find_exec_method(loc_cls, "registerForRemoteLOISignals", OBS_POWERD_PATH, 0x24b90UL, 2u, "v16@0:8")) != NULL) {
        orig_pm_remote_loi = (void (*)(id, SEL))method_setImplementation(m, (IMP)hook_pm_remote_loi);
        mask |= (1u << 2);
    }
    if ((m = obs_find_exec_method(pred_cls, "initializeTrialClient", OBS_POWERD_PATH, 0xd288UL, 2u, "v16@0:8")) != NULL) {
        orig_pm_trial_client = (void (*)(id, SEL))method_setImplementation(m, (IMP)hook_pm_trial_client);
        mask |= (1u << 3);
    }
    if ((m = obs_find_exec_method(pred_cls, "initMobileTimerMonitor", OBS_POWERD_PATH, 0xa2fcUL, 2u, "v16@0:8")) != NULL) {
        orig_pm_timer_mon = (void (*)(id, SEL))method_setImplementation(m, (IMP)hook_pm_timer_mon);
        mask |= (1u << 4);
    }
    if ((m = obs_find_exec_method(core_cls, "init", OBS_POWERD_PATH, 0x32058UL, 2u, "@16@0:8")) != NULL) {
        orig_pm_core_spn_init = (id (*)(id, SEL))method_setImplementation(m, (IMP)hook_pm_core_spn_init);
        mask |= (1u << 5);
    }

    uint64_t spawn_us = obs_proc_spawn_us();
    obs_log("az-obs-powerd: op=ctor pid=%d spawn_us=%llu ctor_us=%llu delta_us=%llu armed=0x%x\n",
            (int)g_pid, spawn_us, g_ctor_us,
            (spawn_us && g_ctor_us >= spawn_us) ? (g_ctor_us - spawn_us) : 0ULL, mask);
}

__attribute__((constructor))
static void
hakios_boot_obs_init(void)
{
    if (access(OBS_GATE_PATH, F_OK) != 0) return;

    const char *prog = getprogname();
    if (!prog) return;
    bool is_profiled = (strcmp(prog, "profiled") == 0);
    bool is_powerd   = (strcmp(prog, "powerd") == 0);
    if (!is_profiled && !is_powerd) return;

    if (mach_timebase_info(&g_tb) != KERN_SUCCESS || !g_tb.denom) return;
    g_ctor_us = az_mono_us();
    g_pid = getpid();

    size_t dsc_len = 0;
    const void *cache = _dyld_get_shared_cache_range(&dsc_len);
    if (cache != NULL) {
        g_dsc_slide = (uintptr_t)cache - OBS_CACHE_BASE;
        g_has_dsc = true;
    }

    obs_console_init();
    if (is_profiled) {
        arm_profiled_obs();
    } else {
        arm_powerd_obs();
    }
}

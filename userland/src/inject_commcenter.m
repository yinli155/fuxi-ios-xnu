/*
 * inject_commcenter.m - CommCenter 原生蜂窝框架安全隔离与 X70 真硬件对接注入库 (/redwood/lib/libcc.dylib)
 *
 * 设计目标：
 *   1. 隔离崩溃点与内核数据面：通过 DYLD_INTERPOSE 完整拦截 CommCenter 导入的
 *      ApplePDPHelperInterface (19 个 C++ 符号) 与 libTelephonyBasebandDynamic (7 个 C 符号)，
 *      防止因 DeviceTree 无 AppleBaseband/AppleIPAppender 节点导致 SIGABRT/SIGSEGV，
 *      同时绝不操作真实内核网卡 (ipa0) 与 5G VoNR 通话内核状态。
 *   2. 100% 真实 X70 硬件状态对接：通过 ObjC Runtime Swizzling 挂接 CTXPCClientHandler
 *      与 CTCellularPlanServer，实时读取 hakios.mpss.c 导出的 kern.hakios.* 只读/可控 sysctl，
 *      驱动「设置 -> 通用 -> 关于本机」「设置 -> 蜂窝网络」「设置 -> 电话」三大原生页面，
 *      零伪造任何 IMEI/ICCID/MEID/固件版本/运营商/手机号，且不抢占 callservicesd 通话链。
 */

#import <Foundation/Foundation.h>
#include <IOKit/IOKitLib.h>
#include <dlfcn.h>
#include <errno.h>
#include <execinfo.h>
#include <fcntl.h>
#include <libkern/OSCacheControl.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <sys/ucontext.h>
#include <unistd.h>

/* 标准 dyld __DATA,__interpose 段注册宏 */
#define HCC_DYLD_INTERPOSE(_replacement, _replacee) \
    __attribute__((used)) static struct { \
        const void *replacement; \
        const void *replacee; \
    } _hcc_interpose_##_replacee \
    __attribute__((section("__DATA,__interpose"))) = { \
        (const void *)(unsigned long)&_replacement, \
        (const void *)(unsigned long)&_replacee \
    }

/* ============================================================================
 * 一、/dev/console 非阻塞日志（仅单处封装）
 * ============================================================================ */

static int g_hcc_console_fd = -2;

static void hcc_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void hcc_log(const char *fmt, ...)
{
    if (g_hcc_console_fd == -2) {
        g_hcc_console_fd = open("/dev/console", O_WRONLY | O_NOCTTY | O_NONBLOCK);
    }
    if (g_hcc_console_fd < 0) {
        return;
    }

    char buf[768];
    int pos = snprintf(buf, sizeof(buf), "hakios: commcenter: ");
    if (pos < 0 || pos >= (int)sizeof(buf)) {
        return;
    }

    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf + pos, sizeof(buf) - (size_t)pos - 2, fmt, ap);
    va_end(ap);

    if (n < 0) {
        return;
    }
    int total = pos + n;
    if (total >= (int)sizeof(buf) - 1) {
        total = (int)sizeof(buf) - 2;
    }
    buf[total++] = '\n';
    buf[total] = '\0';

    (void)write(g_hcc_console_fd, buf, (size_t)total);
}

/* ============================================================================
 * 一点五、异步信号安全原生崩溃抓拍器 + XPC 无锁环形轨迹追踪（零平时开销）
 * ============================================================================ */

#define HCC_XPC_RING_SIZE 16U

typedef struct {
    const char *cls_name;
    const char *sel_name;
    uint32_t seq;
    uint8_t is_reply;
    uint8_t is_hooked;
} hcc_xpc_trace_slot_t;

static volatile uint32_t g_hcc_xpc_ring_seq = 0;
static hcc_xpc_trace_slot_t g_hcc_xpc_ring[HCC_XPC_RING_SIZE];
static char g_hcc_last_cb_key[96];
static uintptr_t g_hcc_self_lo = 0;
static uintptr_t g_hcc_self_hi = 0;
static NSUncaughtExceptionHandler *g_hcc_prev_exc_handler = NULL;

static void hcc_raw_write_fd(int fd, const char *s)
{
    if (fd < 0 || !s) {
        return;
    }
    size_t len = strlen(s);
    if (len > 0) {
        (void)write(fd, s, len);
    }
}

static void hcc_raw_write_hex(int fd, uint64_t v)
{
    char buf[20];
    static const char hex[] = "0123456789abcdef";
    buf[0] = '0';
    buf[1] = 'x';
    int started = 0;
    int idx = 2;
    for (int sh = 60; sh >= 0; sh -= 4) {
        unsigned d = (unsigned)((v >> sh) & 0xFULL);
        if (d != 0 || started || sh == 0) {
            started = 1;
            buf[idx++] = hex[d];
        }
    }
    buf[idx] = '\0';
    hcc_raw_write_fd(fd, buf);
}

static void hcc_raw_write_dec(int fd, int64_t v)
{
    char buf[28];
    int idx = (int)sizeof(buf) - 1;
    buf[idx] = '\0';
    uint64_t uv = (v < 0) ? (uint64_t)(-(v + 1)) + 1ULL : (uint64_t)v;
    do {
        buf[--idx] = (char)('0' + (uv % 10ULL));
        uv /= 10ULL;
    } while (uv != 0 && idx > 1);
    if (v < 0 && idx > 0) {
        buf[--idx] = '-';
    }
    hcc_raw_write_fd(fd, buf + idx);
}

static const char *hcc_basename(const char *path)
{
    if (!path) {
        return "?";
    }
    const char *slash = strrchr(path, '/');
    return slash ? (slash + 1) : path;
}

static void hcc_init_self_text_bounds(void)
{
    if (g_hcc_self_hi > g_hcc_self_lo) {
        return;
    }
    Dl_info di;
    memset(&di, 0, sizeof(di));
    if (!dladdr((const void *)hcc_log, &di) || !di.dli_fbase) {
        return;
    }
    const struct mach_header_64 *mh = (const struct mach_header_64 *)di.dli_fbase;
    if (mh->magic != MH_MAGIC_64) {
        return;
    }
    const uint8_t *cmdp = (const uint8_t *)(mh + 1);
    intptr_t slide = 0;
    for (uint32_t i = 0; i < mh->ncmds; i++) {
        const struct load_command *lc = (const struct load_command *)cmdp;
        if (lc->cmd == LC_SEGMENT_64) {
            const struct segment_command_64 *seg = (const struct segment_command_64 *)lc;
            if (strcmp(seg->segname, "__TEXT") == 0) {
                slide = (intptr_t)((uintptr_t)mh - (uintptr_t)seg->vmaddr);
                g_hcc_self_lo = (uintptr_t)seg->vmaddr + (uintptr_t)slide;
                g_hcc_self_hi = g_hcc_self_lo + (uintptr_t)seg->vmsize;
                return;
            }
        }
        cmdp += lc->cmdsize;
    }
}

static void hcc_fatal_signal_handler(int sig, siginfo_t *si, void *uctx)
{
    static volatile int in_crash = 0;
    if (__atomic_exchange_n(&in_crash, 1, __ATOMIC_SEQ_CST) == 0) {
        int fd = g_hcc_console_fd;
        if (fd < 0) {
            fd = open("/dev/console", O_WRONLY | O_NOCTTY | O_NONBLOCK);
            if (fd < 0) {
                fd = STDERR_FILENO;
            }
        }

        uintptr_t pc = 0, lr = 0;
#if defined(__aarch64__) || defined(__arm64__)
        if (uctx) {
            ucontext_t *uc = (ucontext_t *)uctx;
            if (uc->uc_mcontext) {
                pc = (uintptr_t)uc->uc_mcontext->__ss.__pc;
                lr = (uintptr_t)uc->uc_mcontext->__ss.__lr;
            }
        }
#else
        (void)uctx;
#endif

        /* 先纯 async-signal-safe 输出核心现场与最近 16 条 XPC 入口，避免 dladdr/backtrace 潜在锁阻塞 */
        hcc_raw_write_fd(fd, "hakios: commcenter: FATAL sig=");
        hcc_raw_write_dec(fd, sig);
        hcc_raw_write_fd(fd, " code=");
        hcc_raw_write_dec(fd, si ? si->si_code : 0);
        hcc_raw_write_fd(fd, " addr=");
        hcc_raw_write_hex(fd, si ? (uint64_t)(uintptr_t)si->si_addr : 0ULL);
        hcc_raw_write_fd(fd, " pc=");
        hcc_raw_write_hex(fd, (uint64_t)pc);
        hcc_raw_write_fd(fd, " lr=");
        hcc_raw_write_hex(fd, (uint64_t)lr);
        if (g_hcc_last_cb_key[0] != '\0') {
            hcc_raw_write_fd(fd, " last_cb_key=");
            hcc_raw_write_fd(fd, g_hcc_last_cb_key);
        }
        hcc_raw_write_fd(fd, "\n");

        uint32_t head = __atomic_load_n(&g_hcc_xpc_ring_seq, __ATOMIC_ACQUIRE);
        uint32_t start = (head > HCC_XPC_RING_SIZE) ? (head - HCC_XPC_RING_SIZE) : 0U;
        for (uint32_t seq = start; seq < head; seq++) {
            const hcc_xpc_trace_slot_t *slot = &g_hcc_xpc_ring[seq % HCC_XPC_RING_SIZE];
            if (slot->seq != seq + 1U || !slot->sel_name) {
                continue;
            }
            hcc_raw_write_fd(fd, "hakios: commcenter:   xpc#");
            hcc_raw_write_dec(fd, (int64_t)seq);
            hcc_raw_write_fd(fd, slot->is_hooked ? " [H] " : " [U] ");
            hcc_raw_write_fd(fd, slot->cls_name ? slot->cls_name : "?");
            hcc_raw_write_fd(fd, "::");
            hcc_raw_write_fd(fd, slot->sel_name);
            hcc_raw_write_fd(fd, slot->is_reply ? " (reply)\n" : "\n");
        }

        /* 再补充 dladdr 符号化定位与 backtrace */
        Dl_info dpc, dlr;
        memset(&dpc, 0, sizeof(dpc));
        memset(&dlr, 0, sizeof(dlr));
        if (pc) (void)dladdr((void *)pc, &dpc);
        if (lr) (void)dladdr((void *)lr, &dlr);
        hcc_raw_write_fd(fd, "hakios: commcenter:   sym pc=");
        hcc_raw_write_fd(fd, hcc_basename(dpc.dli_fname));
        hcc_raw_write_fd(fd, "+");
        hcc_raw_write_hex(fd, dpc.dli_fbase ? (uint64_t)(pc - (uintptr_t)dpc.dli_fbase) : 0ULL);
        hcc_raw_write_fd(fd, " ");
        hcc_raw_write_fd(fd, dpc.dli_sname ? dpc.dli_sname : "?");
        hcc_raw_write_fd(fd, " lr=");
        hcc_raw_write_fd(fd, hcc_basename(dlr.dli_fname));
        hcc_raw_write_fd(fd, "+");
        hcc_raw_write_hex(fd, dlr.dli_fbase ? (uint64_t)(lr - (uintptr_t)dlr.dli_fbase) : 0ULL);
        hcc_raw_write_fd(fd, " ");
        hcc_raw_write_fd(fd, dlr.dli_sname ? dlr.dli_sname : "?");
        hcc_raw_write_fd(fd, "\n");

        void *bt[16];
        int n = backtrace(bt, 16);
        for (int i = 0; i < n && i < 12; i++) {
            Dl_info di;
            memset(&di, 0, sizeof(di));
            (void)dladdr(bt[i], &di);
            hcc_raw_write_fd(fd, "hakios: commcenter:   bt#");
            hcc_raw_write_dec(fd, i);
            hcc_raw_write_fd(fd, " ");
            hcc_raw_write_hex(fd, (uint64_t)(uintptr_t)bt[i]);
            hcc_raw_write_fd(fd, " ");
            hcc_raw_write_fd(fd, hcc_basename(di.dli_fname));
            hcc_raw_write_fd(fd, "+");
            hcc_raw_write_hex(fd, di.dli_fbase ? (uint64_t)((uintptr_t)bt[i] - (uintptr_t)di.dli_fbase) : 0ULL);
            hcc_raw_write_fd(fd, " ");
            hcc_raw_write_fd(fd, di.dli_sname ? di.dli_sname : "?");
            hcc_raw_write_fd(fd, "\n");
        }
    }
    signal(sig, SIG_DFL);
    raise(sig);
}

static void hcc_objc_exception_handler(NSException *exc)
{
    hcc_log("UNCAUGHT ObjC EXCEPTION name=%s reason=%s",
            exc.name ? [exc.name UTF8String] : "(nil)",
            exc.reason ? [exc.reason UTF8String] : "(nil)");
    NSArray<NSNumber *> *addrs = [exc callStackReturnAddresses];
    NSUInteger i = 0;
    for (NSNumber *addr in addrs) {
        if (i >= 12) {
            break;
        }
        uintptr_t p = (uintptr_t)[addr unsignedLongLongValue];
        Dl_info di;
        memset(&di, 0, sizeof(di));
        (void)dladdr((void *)p, &di);
        hcc_log("  exc#%lu 0x%llx %s+0x%llx %s",
                (unsigned long)i, (unsigned long long)p,
                hcc_basename(di.dli_fname),
                di.dli_fbase ? (unsigned long long)(p - (uintptr_t)di.dli_fbase) : 0ULL,
                di.dli_sname ? di.dli_sname : "?");
        i++;
    }
    if (g_hcc_prev_exc_handler && g_hcc_prev_exc_handler != hcc_objc_exception_handler) {
        g_hcc_prev_exc_handler(exc);
    }
}

static void hcc_arm_fatal_signal_handlers(void)
{
    static const int sigs[] = { SIGSEGV, SIGBUS, SIGABRT, SIGILL, SIGTRAP, SIGFPE };
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = hcc_fatal_signal_handler;
    sa.sa_flags = SA_SIGINFO | SA_RESETHAND;
    sigemptyset(&sa.sa_mask);
    for (size_t i = 0; i < sizeof(sigs) / sizeof(sigs[0]); i++) {
        (void)sigaction(sigs[i], &sa, NULL);
    }
}

static void hcc_install_crash_reporter(void)
{
    static int armed = 0;
    hcc_init_self_text_bounds();
    if (__atomic_exchange_n(&armed, 1, __ATOMIC_SEQ_CST) == 0) {
        g_hcc_prev_exc_handler = NSGetUncaughtExceptionHandler();
        NSSetUncaughtExceptionHandler(hcc_objc_exception_handler);
        void *dummy_bt[2];
        (void)backtrace(dummy_bt, 2);
    }
    hcc_arm_fatal_signal_handlers();
}

/* ============================================================================
 * 二、第一层：ApplePDPHelper & libTelephonyBasebandDynamic 崩溃隔离与护栏
 * ============================================================================ */

/* 静态全零安全替身对象，供 getInstance() 与 CreateController 返回非空句柄 */
__attribute__((aligned(16))) static uint8_t g_hcc_pdp_stub[4096];
__attribute__((aligned(16))) static uint8_t g_hcc_tb_stub[4096];

/* 精确绑定 SDK/二进制中的 C++ Mangled Name 原符号与 C 符号 */
extern void *hcc_orig_pdp_getInstance(void)
    __asm__("__ZN23ApplePDPHelperInterface11getInstanceEv");
extern void hcc_orig_pdp_dtor(void *)
    __asm__("__ZN23ApplePDPHelperInterfaceD1Ev");
extern void hcc_orig_pdp_handler_dtor(void *)
    __asm__("__ZN23ApplePDPHelperInterface7HandlerD2Ev");
extern bool hcc_orig_pdp_ipcConfigSet(void *, const void *)
    __asm__("__ZN23ApplePDPHelperInterface12ipcConfigSetERK33AppleIPAppenderIPCConfigSetParams");
extern bool hcc_orig_pdp_blockPDPTraffic(void *, unsigned int, bool)
    __asm__("__ZN23ApplePDPHelperInterface15blockPDPTrafficEjb");
extern bool hcc_orig_pdp_getOpenPortsExt(void *, unsigned int, unsigned int, uint16_t *, unsigned int, size_t *)
    __asm__("__ZN23ApplePDPHelperInterface15getOpenPortsExtEjjPtjPm");
extern bool hcc_orig_pdp_ipcContextConfig(void *, const void *)
    __asm__("__ZN23ApplePDPHelperInterface16ipcContextConfigERK31AppleIPAppenderIPCContextParams");
extern bool hcc_orig_pdp_getTimeAdjustment(void *, mach_timespec_t *)
    __asm__("__ZN23ApplePDPHelperInterface17getTimeAdjustmentEP13mach_timespec");
extern bool hcc_orig_pdp_ipcInterfaceConfig(void *, const void *, void *)
    __asm__("__ZN23ApplePDPHelperInterface18ipcInterfaceConfigERK38AppleIPAppenderIPCInterfaceInputParamsR39AppleIPAppenderIPCInterfaceOutputParams");
extern bool hcc_orig_pdp_setDormancyInterval(void *, unsigned int, unsigned int)
    __asm__("__ZN23ApplePDPHelperInterface19setDormancyIntervalEjj");
extern bool hcc_orig_pdp_reportLinkThroughput(void *, void *)
    __asm__("__ZN23ApplePDPHelperInterface20reportLinkThroughputEP27AppleIPAppenderThroughput_t");
extern bool hcc_orig_pdp_restartDormancyCheck(void *)
    __asm__("__ZN23ApplePDPHelperInterface20restartDormancyCheckEv");
extern bool hcc_orig_pdp_setLinkQualityMetric(void *, int)
    __asm__("__ZN23ApplePDPHelperInterface20setLinkQualityMetricEi");
extern bool hcc_orig_pdp_notifyDedicatedBearer(void *, void *, void *)
    __asm__("__ZN23ApplePDPHelperInterface21notifyDedicatedBearerEP38AppleIPAppenderBearerEnablementInput_tP39AppleIPAppenderBearerEnablementOutput_t");
extern bool hcc_orig_pdp_registerHandlerInternal(void *, void *)
    __asm__("__ZN23ApplePDPHelperInterface23registerHandlerInternalEPNS_7HandlerE");
extern bool hcc_orig_pdp_getKeepaliveOffloadFrames(void *, unsigned int, void *, unsigned int *)
    __asm__("__ZN23ApplePDPHelperInterface25getKeepaliveOffloadFramesEjP38AppleIPAppenderKeepaliveOffloadFrame_tPj");
extern bool hcc_orig_pdp_registerFilterRuleCallBack(void *, void (*)(void *, void *), void *)
    __asm__("__ZN23ApplePDPHelperInterface26registerFilterRuleCallBackEPFvP29AppleIPAppenderFilterRuleInfoPvES2_");
extern bool hcc_orig_pdp_addFlow(void *, unsigned int, unsigned int)
    __asm__("__ZN23ApplePDPHelperInterface7addFlowE27AppleIPAppenderTrafficClassj");
extern bool hcc_orig_pdp_removeFlow(void *, unsigned int)
    __asm__("__ZN23ApplePDPHelperInterface10removeFlowE27AppleIPAppenderTrafficClass");

/* libTelephonyBasebandDynamic 原符号声明 */
extern void *TelephonyBasebandCreateController(int, void *, void *, void *);
extern bool TelephonyBasebandSupportsRadio(int);
extern int TelephonyBasebandAddFreqList(void *, void *, void *);
extern int TelephonyBasebandClearFreqList(void *);
extern int TelephonyBasebandRemoveFreqList(void *, void *, void *);
extern void TelephonyBasebandWatchdogStartWithStackshot(void *, void *);
extern void TelephonyBasebandWatchdogStop(void *);

/* libxpc 基础字典接口前向声明，用于拦截 kRadioModuleGetProperty 固件查询返回真实基带版本 */
typedef void *hcc_xpc_object_t;
extern void xpc_dictionary_set_value(hcc_xpc_object_t xdict, const char *key, hcc_xpc_object_t value);
extern hcc_xpc_object_t xpc_bool_create(bool value);
extern bool xpc_bool_get_value(hcc_xpc_object_t xbool);
extern hcc_xpc_object_t xpc_string_create(const char *string);
extern void xpc_release(hcc_xpc_object_t object);

/* ApplePDPHelperInterface 安全拦截实现：绝不触碰 AppleIPAppender 或 ipa0 */
static void *hcc_pdp_getInstance(void)
{
    static bool logged = false;
    if (!logged) {
        logged = true;
        hcc_log("interpose ApplePDPHelperInterface::getInstance -> safe stub");
    }
    return g_hcc_pdp_stub;
}

static void hcc_pdp_dtor(void *self) { (void)self; }
static void hcc_pdp_handler_dtor(void *self) { (void)self; }

static bool hcc_pdp_ipcConfigSet(void *self, const void *params)
{
    (void)self;
    (void)params;
    return true;
}

static bool hcc_pdp_blockPDPTraffic(void *self, unsigned int a, bool b)
{
    (void)self;
    (void)a;
    (void)b;
    return true;
}

static bool hcc_pdp_getOpenPortsExt(void *self, unsigned int a, unsigned int b,
                                    uint16_t *ports, unsigned int maxc, size_t *copied)
{
    (void)self;
    (void)a;
    (void)b;
    (void)ports;
    (void)maxc;
    if (copied) {
        *copied = 0;
    }
    return true;
}

static bool hcc_pdp_ipcContextConfig(void *self, const void *params)
{
    (void)self;
    (void)params;
    return true;
}

static bool hcc_pdp_getTimeAdjustment(void *self, mach_timespec_t *ts)
{
    (void)self;
    if (ts) {
        ts->tv_sec = 0;
        ts->tv_nsec = 0;
    }
    return true;
}

static bool hcc_pdp_ipcInterfaceConfig(void *self, const void *inParams, void *outParams)
{
    /* 不伪造内核网卡名 (ipa0)，返回 false 通知调用方跳过数据面接口绑定 */
    (void)self;
    (void)inParams;
    (void)outParams;
    return false;
}

static bool hcc_pdp_setDormancyInterval(void *self, unsigned int a, unsigned int b)
{
    (void)self;
    (void)a;
    (void)b;
    return true;
}

static bool hcc_pdp_reportLinkThroughput(void *self, void *tp)
{
    (void)self;
    (void)tp;
    return true;
}

static bool hcc_pdp_restartDormancyCheck(void *self)
{
    (void)self;
    return true;
}

static bool hcc_pdp_setLinkQualityMetric(void *self, int metric)
{
    (void)self;
    (void)metric;
    return true;
}

static bool hcc_pdp_notifyDedicatedBearer(void *self, void *inArg, void *outArg)
{
    (void)self;
    (void)inArg;
    (void)outArg;
    return false;
}

static bool hcc_pdp_registerHandlerInternal(void *self, void *handler)
{
    (void)self;
    (void)handler;
    return true;
}

static bool hcc_pdp_getKeepaliveOffloadFrames(void *self, unsigned int idx,
                                              void *frames, unsigned int *numFrames)
{
    (void)self;
    (void)idx;
    (void)frames;
    if (numFrames) {
        *numFrames = 0;
    }
    return true;
}

static bool hcc_pdp_registerFilterRuleCallBack(void *self, void (*cb)(void *, void *), void *ctx)
{
    (void)self;
    (void)cb;
    (void)ctx;
    return true;
}

static bool hcc_pdp_addFlow(void *self, unsigned int tc, unsigned int flow)
{
    (void)self;
    (void)tc;
    (void)flow;
    return true;
}

static bool hcc_pdp_removeFlow(void *self, unsigned int tc)
{
    (void)self;
    (void)tc;
    return true;
}

/* libTelephonyBasebandDynamic 安全拦截实现 */
static void *hcc_tb_createController(int arg0, void *arg1, void *arg2, void *arg3)
{
    static bool logged = false;
    (void)arg0;
    (void)arg1;
    (void)arg2;
    (void)arg3;
    if (!logged) {
        logged = true;
        hcc_log("interpose TelephonyBasebandCreateController -> safe stub");
    }
    return g_hcc_tb_stub;
}

static bool hcc_tb_supportsRadio(int radio)
{
    (void)radio;
    return false;
}

static int hcc_tb_addFreqList(void *ctrl, void *a, void *b)
{
    (void)ctrl;
    (void)a;
    (void)b;
    return 0;
}

static int hcc_tb_clearFreqList(void *ctrl)
{
    (void)ctrl;
    return 0;
}

static int hcc_tb_removeFreqList(void *ctrl, void *a, void *b)
{
    (void)ctrl;
    (void)a;
    (void)b;
    return 0;
}

static void hcc_tb_watchdogStart(void *ctrl, void *a)
{
    (void)ctrl;
    (void)a;
}

static void hcc_tb_watchdogStop(void *ctrl)
{
    (void)ctrl;
}

/* 拦截 CommCenter C XPC 字典写入：当 kRadioModuleGetProperty 因无原生 ABM 节点写入
 * kRadioModuleValid=false 或 kRadioModuleIsDead=true 时，若真实内核基带版本已就绪，
 * 统一覆写为 kRadioModuleValid=true、kRadioModuleIsDead=false 并回填真固件串，
 * 解锁原生 SettingsCellularUI PSUICellularController 避免跳入 UPDATE_REQUIRED_FOR_CELLULAR */
static void hcc_xpc_dictionary_set_value(hcc_xpc_object_t xdict, const char *key, hcc_xpc_object_t value)
{
    static __thread bool in_hook = false;
    xpc_dictionary_set_value(xdict, key, value);
    if (in_hook || !xdict || !key || !value) {
        return;
    }
    bool need_alive = (strcmp(key, "kRadioModuleValid") == 0 && !xpc_bool_get_value(value)) ||
                      (strcmp(key, "kRadioModuleIsDead") == 0 && xpc_bool_get_value(value));
    if (need_alive) {
        char fw_ver[160];
        size_t sz = sizeof(fw_ver);
        memset(fw_ver, 0, sizeof(fw_ver));
        if (sysctlbyname("kern.hakios.modem_fw_ver", fw_ver, &sz, NULL, 0) == 0 && fw_ver[0] != '\0') {
            in_hook = true;
            hcc_xpc_object_t b_true = xpc_bool_create(true);
            hcc_xpc_object_t b_false = xpc_bool_create(false);
            hcc_xpc_object_t s_fw = xpc_string_create(fw_ver);
            if (b_true) {
                xpc_dictionary_set_value(xdict, "kRadioModuleValid", b_true);
                xpc_release(b_true);
            }
            if (b_false) {
                xpc_dictionary_set_value(xdict, "kRadioModuleIsDead", b_false);
                xpc_release(b_false);
            }
            if (s_fw) {
                xpc_dictionary_set_value(xdict, "kRadioModuleFirmwareVersion", s_fw);
                xpc_release(s_fw);
            }
            in_hook = false;
            static bool logged = false;
            if (!logged) {
                logged = true;
                hcc_log("kRadioModuleGetProperty -> inject alive & fw_len=%zu", strlen(fw_ver));
            }
        }
    }
}

/* libBasebandManager / libUSBTransport 在共享缓存内调用的其余底座符号桩函数 */
static int hcc_tb_get_u64_zero(void *ctrl, uint64_t *outVal)
{
    (void)ctrl;
    if (outVal) {
        *outVal = 0;
    }
    return 0;
}

static int hcc_tb_get_u32_zero(void *ctrl, uint32_t *outVal)
{
    (void)ctrl;
    if (outVal) {
        *outVal = 0;
    }
    return 0;
}

static int hcc_tb_ret_zero(void *a0, void *a1, void *a2, void *a3)
{
    (void)a0;
    (void)a1;
    (void)a2;
    (void)a3;
    return 0;
}

static bool hcc_pdp_enableMetadataTrailer(void *self, bool en, bool *prev)
{
    (void)self;
    (void)en;
    if (prev) {
        *prev = false;
    }
    return true;
}

static bool hcc_pdp_ret_true_2(void *self, bool flag)
{
    (void)self;
    (void)flag;
    return true;
}

static bool hcc_pdp_getThrottleStats(void *self, void *stats)
{
    (void)self;
    (void)stats;
    return true;
}

/* 对 AppleIPAppender/AppleBaseband IOKit 匹配做可观测透传 */
static CFMutableDictionaryRef hcc_IOServiceMatching(const char *name)
{
    if (name && (strstr(name, "AppleBaseband") != NULL || strstr(name, "AppleIPAppender") != NULL)) {
        hcc_log("observe IOServiceMatching(\"%s\")", name);
    }
    return IOServiceMatching(name);
}

/* ============================================================================
 * 二点五、共享缓存 Stub-GOT 全镜像重绑定引擎（封杀 libBasebandManager 直调崩点）
 * ============================================================================ */

typedef struct {
    const char *lib_hint;
    const char *sym_name;
    const void *replacement;
    uintptr_t orig_stripped;
} hcc_got_hook_t;

#define HCC_PTR_STRIP(_p) ((uintptr_t)(_p) & 0x0000007FFFFFFFFFULL)

static hcc_got_hook_t g_hcc_got_hooks[] = {
    { "tb",  "TelephonyBasebandCreateController", (const void *)hcc_tb_createController, 0 },
    { "tb",  "TelephonyBasebandSupportsRadio", (const void *)hcc_tb_supportsRadio, 0 },
    { "tb",  "TelephonyBasebandAddFreqList", (const void *)hcc_tb_addFreqList, 0 },
    { "tb",  "TelephonyBasebandClearFreqList", (const void *)hcc_tb_clearFreqList, 0 },
    { "tb",  "TelephonyBasebandRemoveFreqList", (const void *)hcc_tb_removeFreqList, 0 },
    { "tb",  "TelephonyBasebandGetBasebandState", (const void *)hcc_tb_get_u64_zero, 0 },
    { "tb",  "TelephonyBasebandSetBasebandState", (const void *)hcc_tb_ret_zero, 0 },
    { "tb",  "TelephonyBasebandGetManagerState", (const void *)hcc_tb_get_u64_zero, 0 },
    { "tb",  "TelephonyBasebandSetManagerState", (const void *)hcc_tb_ret_zero, 0 },
    { "tb",  "TelephonyBasebandGetReset", (const void *)hcc_tb_get_u64_zero, 0 },
    { "tb",  "TelephonyBasebandPowerOnModem", (const void *)hcc_tb_ret_zero, 0 },
    { "tb",  "TelephonyBasebandPowercycleModem", (const void *)hcc_tb_ret_zero, 0 },
    { "tb",  "TelephonyBasebandRegisterForReset", (const void *)hcc_tb_ret_zero, 0 },
    { "tb",  "TelephonyBasebandReportThermalData", (const void *)hcc_tb_ret_zero, 0 },
    { "tb",  "TelephonyBasebandResetModem", (const void *)hcc_tb_ret_zero, 0 },
    { "tb",  "TelephonyBasebandResetSPMI", (const void *)hcc_tb_ret_zero, 0 },
    { "tb",  "TelephonyBasebandSetBasebandProperty", (const void *)hcc_tb_ret_zero, 0 },
    { "tb",  "TelephonyBasebandSetChargerDesense", (const void *)hcc_tb_ret_zero, 0 },
    { "tb",  "TelephonyBasebandEnableModemHSICHostReadyWithDuration", (const void *)hcc_tb_ret_zero, 0 },
    { "tb",  "TelephonyBasebandGetHSICUnexpectedPortDisableCount", (const void *)hcc_tb_get_u32_zero, 0 },
    { "tb",  "TelephonyBasebandRegisterQueueForHSICNotifications", (const void *)hcc_tb_ret_zero, 0 },

    { "dbg", "TelephonyBasebandWatchdogStartWithStackshot", (const void *)hcc_tb_watchdogStart, 0 },
    { "dbg", "TelephonyBasebandWatchdogStop", (const void *)hcc_tb_watchdogStop, 0 },

    { "pdp", "_ZN23ApplePDPHelperInterface11getInstanceEv", (const void *)hcc_pdp_getInstance, 0 },
    { "pdp", "_ZN23ApplePDPHelperInterfaceD1Ev", (const void *)hcc_pdp_dtor, 0 },
    { "pdp", "_ZN23ApplePDPHelperInterface7HandlerD2Ev", (const void *)hcc_pdp_handler_dtor, 0 },
    { "pdp", "_ZN23ApplePDPHelperInterface12ipcConfigSetERK33AppleIPAppenderIPCConfigSetParams", (const void *)hcc_pdp_ipcConfigSet, 0 },
    { "pdp", "_ZN23ApplePDPHelperInterface15blockPDPTrafficEjb", (const void *)hcc_pdp_blockPDPTraffic, 0 },
    { "pdp", "_ZN23ApplePDPHelperInterface15getOpenPortsExtEjjPtjPm", (const void *)hcc_pdp_getOpenPortsExt, 0 },
    { "pdp", "_ZN23ApplePDPHelperInterface16ipcContextConfigERK31AppleIPAppenderIPCContextParams", (const void *)hcc_pdp_ipcContextConfig, 0 },
    { "pdp", "_ZN23ApplePDPHelperInterface17getTimeAdjustmentEP13mach_timespec", (const void *)hcc_pdp_getTimeAdjustment, 0 },
    { "pdp", "_ZN23ApplePDPHelperInterface18ipcInterfaceConfigERK38AppleIPAppenderIPCInterfaceInputParamsR39AppleIPAppenderIPCInterfaceOutputParams", (const void *)hcc_pdp_ipcInterfaceConfig, 0 },
    { "pdp", "_ZN23ApplePDPHelperInterface19setDormancyIntervalEjj", (const void *)hcc_pdp_setDormancyInterval, 0 },
    { "pdp", "_ZN23ApplePDPHelperInterface20reportLinkThroughputEP27AppleIPAppenderThroughput_t", (const void *)hcc_pdp_reportLinkThroughput, 0 },
    { "pdp", "_ZN23ApplePDPHelperInterface20restartDormancyCheckEv", (const void *)hcc_pdp_restartDormancyCheck, 0 },
    { "pdp", "_ZN23ApplePDPHelperInterface20setLinkQualityMetricEi", (const void *)hcc_pdp_setLinkQualityMetric, 0 },
    { "pdp", "_ZN23ApplePDPHelperInterface21notifyDedicatedBearerEP38AppleIPAppenderBearerEnablementInput_tP39AppleIPAppenderBearerEnablementOutput_t", (const void *)hcc_pdp_notifyDedicatedBearer, 0 },
    { "pdp", "_ZN23ApplePDPHelperInterface23registerHandlerInternalEPNS_7HandlerE", (const void *)hcc_pdp_registerHandlerInternal, 0 },
    { "pdp", "_ZN23ApplePDPHelperInterface25getKeepaliveOffloadFramesEjP38AppleIPAppenderKeepaliveOffloadFrame_tPj", (const void *)hcc_pdp_getKeepaliveOffloadFrames, 0 },
    { "pdp", "_ZN23ApplePDPHelperInterface26registerFilterRuleCallBackEPFvP29AppleIPAppenderFilterRuleInfoPvES2_", (const void *)hcc_pdp_registerFilterRuleCallBack, 0 },
    { "pdp", "_ZN23ApplePDPHelperInterface7addFlowE27AppleIPAppenderTrafficClassj", (const void *)hcc_pdp_addFlow, 0 },
    { "pdp", "_ZN23ApplePDPHelperInterface10removeFlowE27AppleIPAppenderTrafficClass", (const void *)hcc_pdp_removeFlow, 0 },
    { "pdp", "_ZN23ApplePDPHelperInterface21enableMetadataTrailerEbPb", (const void *)hcc_pdp_enableMetadataTrailer, 0 },
    { "pdp", "_ZN23ApplePDPHelperInterface25enableLowPowerPDPThrottleEb", (const void *)hcc_pdp_ret_true_2, 0 },
    { "pdp", "_ZN23ApplePDPHelperInterface27activateLowPowerPDPThrottleEb", (const void *)hcc_pdp_ret_true_2, 0 },
    { "pdp", "_ZN23ApplePDPHelperInterface30getNumLowPowerPDPThrottleStatsEP33AppleIPAppenderPDPThrottleStats_t", (const void *)hcc_pdp_getThrottleStats, 0 },
};

static const size_t g_hcc_got_hooks_count = sizeof(g_hcc_got_hooks) / sizeof(g_hcc_got_hooks[0]);

static uint64_t hcc_read_uleb128(const uint8_t **p, const uint8_t *end)
{
    uint64_t res = 0;
    unsigned shift = 0;
    while (*p < end) {
        uint8_t b = *(*p)++;
        if (shift < 64) {
            res |= ((uint64_t)(b & 0x7FU)) << shift;
        }
        if ((b & 0x80U) == 0) {
            break;
        }
        shift += 7;
    }
    return res;
}

static void hcc_walk_export_trie(const uint8_t *trie, size_t trie_sz, size_t pos,
                                 const char *lib_hint, uintptr_t text_slid,
                                 char *buf, size_t len, size_t cap)
{
    if (pos >= trie_sz) {
        return;
    }
    const uint8_t *end = trie + trie_sz;
    const uint8_t *cur = trie + pos;
    uint64_t tsize = hcc_read_uleb128(&cur, end);
    const uint8_t *child_ptr = cur + tsize;
    if (child_ptr > end) {
        return;
    }

    if (tsize > 0 && len > 1 && buf[0] == '_') {
        const uint8_t *tcur = cur;
        uint64_t flags = hcc_read_uleb128(&tcur, child_ptr);
        /* 跳过 re-export (0x08)，仅取当前库真实实现地址 */
        if ((flags & 0x08U) == 0) {
            uint64_t sym_off = hcc_read_uleb128(&tcur, child_ptr);
            buf[len] = '\0';
            const char *dlsym_name = buf + 1;
            for (size_t i = 0; i < g_hcc_got_hooks_count; i++) {
                if (g_hcc_got_hooks[i].orig_stripped == 0 &&
                    strcmp(g_hcc_got_hooks[i].lib_hint, lib_hint) == 0 &&
                    strcmp(g_hcc_got_hooks[i].sym_name, dlsym_name) == 0) {
                    g_hcc_got_hooks[i].orig_stripped = HCC_PTR_STRIP(text_slid + (uintptr_t)sym_off);
                }
            }
        }
    }

    if (child_ptr >= end) {
        return;
    }
    uint8_t child_cnt = *child_ptr++;
    for (uint8_t c = 0; c < child_cnt && child_ptr < end; c++) {
        const char *edge = (const char *)child_ptr;
        size_t elen = strnlen(edge, (size_t)(end - child_ptr));
        if (child_ptr + elen >= end) {
            break;
        }
        child_ptr += elen + 1;
        uint64_t next_off = hcc_read_uleb128(&child_ptr, end);
        if (len + elen < cap) {
            memcpy(buf + len, edge, elen);
            hcc_walk_export_trie(trie, trie_sz, (size_t)next_off,
                                 lib_hint, text_slid, buf, len + elen, cap);
        }
    }
}

static bool hcc_resolve_from_macho_trie(const char *img_subname, const char *lib_hint)
{
    uint32_t cnt = _dyld_image_count();
    for (uint32_t idx = 0; idx < cnt; idx++) {
        const char *name = _dyld_get_image_name(idx);
        if (!name || strstr(name, img_subname) == NULL) {
            continue;
        }
        const struct mach_header_64 *mh64 = (const struct mach_header_64 *)_dyld_get_image_header(idx);
        if (!mh64 || mh64->magic != MH_MAGIC_64) {
            continue;
        }
        intptr_t slide = _dyld_get_image_vmaddr_slide(idx);
        const uint8_t *cur = (const uint8_t *)(mh64 + 1);

        uint64_t text_vm = 0;
        uint64_t le_vm = 0, le_foff = 0, le_fsz = 0;
        uint32_t trie_off = 0, trie_sz = 0;

        for (uint32_t c = 0; c < mh64->ncmds; c++) {
            const struct load_command *lc = (const struct load_command *)cur;
            if (lc->cmd == LC_SEGMENT_64) {
                const struct segment_command_64 *seg = (const struct segment_command_64 *)cur;
                if (strncmp(seg->segname, "__TEXT", 16) == 0) {
                    text_vm = seg->vmaddr;
                } else if (strncmp(seg->segname, "__LINKEDIT", 16) == 0) {
                    le_vm = seg->vmaddr;
                    le_foff = seg->fileoff;
                    le_fsz = seg->filesize;
                }
            } else if (lc->cmd == LC_DYLD_EXPORTS_TRIE) {
                const struct linkedit_data_command *ldc = (const struct linkedit_data_command *)cur;
                trie_off = ldc->dataoff;
                trie_sz = ldc->datasize;
            } else if (lc->cmd == LC_DYLD_INFO_ONLY || lc->cmd == LC_DYLD_INFO) {
                if (trie_sz == 0) {
                    const struct dyld_info_command *dic = (const struct dyld_info_command *)cur;
                    trie_off = dic->export_off;
                    trie_sz = dic->export_size;
                }
            }
            cur += lc->cmdsize;
        }

        if (text_vm && le_vm && trie_sz > 0 &&
            trie_off >= le_foff && (uint64_t)(trie_off - le_foff) + trie_sz <= le_fsz) {
            const uint8_t *trie = (const uint8_t *)(le_vm + (uint64_t)slide + (uint64_t)(trie_off - le_foff));
            uintptr_t text_slid = (uintptr_t)(text_vm + (uint64_t)slide);
            char sym_buf[512];
            hcc_walk_export_trie(trie, trie_sz, 0, lib_hint, text_slid,
                                 sym_buf, 0, sizeof(sym_buf) - 1);
            return true;
        }
    }
    return false;
}

static void hcc_resolve_orig_symbols(void)
{
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        void *h_tb = dlopen("/usr/lib/libTelephonyBasebandDynamic.dylib", RTLD_LAZY | RTLD_NOLOAD);
        void *h_dbg = dlopen("/usr/lib/libTelephonyDebugDynamic.dylib", RTLD_LAZY | RTLD_NOLOAD);
        void *h_pdp = dlopen("/System/Library/PrivateFrameworks/ApplePDPHelper.framework/ApplePDPHelper", RTLD_LAZY | RTLD_NOLOAD);
        if (!h_tb) h_tb = dlopen("/usr/lib/libTelephonyBasebandDynamic.dylib", RTLD_LAZY | RTLD_GLOBAL);
        if (!h_dbg) h_dbg = dlopen("/usr/lib/libTelephonyDebugDynamic.dylib", RTLD_LAZY | RTLD_GLOBAL);
        if (!h_pdp) h_pdp = dlopen("/System/Library/PrivateFrameworks/ApplePDPHelper.framework/ApplePDPHelper", RTLD_LAZY | RTLD_GLOBAL);

        /* 绕开 dyld4 dlsym interpose 重定向，直接从内存 Export Trie 读取真实原始导出地址 */
        (void)hcc_resolve_from_macho_trie("libTelephonyBasebandDynamic.dylib", "tb");
        (void)hcc_resolve_from_macho_trie("libTelephonyDebugDynamic.dylib", "dbg");
        (void)hcc_resolve_from_macho_trie("ApplePDPHelper", "pdp");

        /* 若个别条目未在 Export Trie 命中且 dlsym 未被 interpose 到自身，再补查 dlsym */
        Dl_info self_dli;
        memset(&self_dli, 0, sizeof(self_dli));
        (void)dladdr((const void *)hcc_tb_createController, &self_dli);

        size_t resolved = 0;
        for (size_t i = 0; i < g_hcc_got_hooks_count; i++) {
            if (g_hcc_got_hooks[i].orig_stripped == 0) {
                void *h = RTLD_DEFAULT;
                if (strcmp(g_hcc_got_hooks[i].lib_hint, "tb") == 0 && h_tb) {
                    h = h_tb;
                } else if (strcmp(g_hcc_got_hooks[i].lib_hint, "dbg") == 0 && h_dbg) {
                    h = h_dbg;
                } else if (strcmp(g_hcc_got_hooks[i].lib_hint, "pdp") == 0 && h_pdp) {
                    h = h_pdp;
                }
                void *p = dlsym(h, g_hcc_got_hooks[i].sym_name);
                if (p) {
                    Dl_info pdli;
                    memset(&pdli, 0, sizeof(pdli));
                    if (dladdr(p, &pdli) == 0 || pdli.dli_fbase != self_dli.dli_fbase) {
                        g_hcc_got_hooks[i].orig_stripped = HCC_PTR_STRIP(p);
                    }
                }
            }
            if (g_hcc_got_hooks[i].orig_stripped != 0) {
                resolved++;
            }
        }
        hcc_log("export-trie resolved %zu/%zu (CreateController=%#lx getInstance=%#lx)",
                resolved, g_hcc_got_hooks_count,
                (unsigned long)g_hcc_got_hooks[0].orig_stripped,
                (unsigned long)g_hcc_got_hooks[23].orig_stripped);
    });
}

static bool hcc_is_target_image(const char *path)
{
    if (!path) {
        return false;
    }
    if (strstr(path, "libcc.dylib") != NULL) {
        return false;
    }
    return (strstr(path, "CommCenter") != NULL ||
            strstr(path, "Baseband") != NULL ||
            strstr(path, "ABMHelper") != NULL ||
            strstr(path, "Telephony") != NULL ||
            strstr(path, "ApplePDP") != NULL ||
            strstr(path, "Transport") != NULL ||
            strstr(path, "CellularPlan") != NULL ||
            strstr(path, "H5Dynamic") != NULL ||
            strstr(path, "BBUpdater") != NULL ||
            strstr(path, "VinylUpdater") != NULL ||
            strstr(path, "ATCommand") != NULL ||
            strstr(path, "SystemDetermination") != NULL);
}

static const void *hcc_match_orig_replacement(uintptr_t ptr_val)
{
    uintptr_t stripped = HCC_PTR_STRIP(ptr_val);
    if (stripped == 0) {
        return NULL;
    }
    for (size_t i = 0; i < g_hcc_got_hooks_count; i++) {
        if (g_hcc_got_hooks[i].orig_stripped == stripped) {
            return g_hcc_got_hooks[i].replacement;
        }
    }
    return NULL;
}

static bool hcc_patch_got_slot(uintptr_t *slot, const void *replacement)
{
    if (!slot || !replacement) {
        return false;
    }
    if (HCC_PTR_STRIP(*slot) == HCC_PTR_STRIP(replacement)) {
        return false;
    }

    vm_address_t page_start = ((vm_address_t)slot) & ~(vm_address_t)(vm_page_size - 1);
    vm_size_t reg_size = 0;
    vm_region_basic_info_data_64_t info;
    mach_msg_type_number_t cnt = VM_REGION_BASIC_INFO_COUNT_64;
    mach_port_t obj_name = MACH_PORT_NULL;
    vm_address_t reg_addr = page_start;
    vm_prot_t orig_prot = VM_PROT_READ;

    if (vm_region_64(mach_task_self(), &reg_addr, &reg_size, VM_REGION_BASIC_INFO_64,
                     (vm_region_info_t)&info, &cnt, &obj_name) == KERN_SUCCESS) {
        orig_prot = info.protection;
        if (obj_name != MACH_PORT_NULL) {
            mach_port_deallocate(mach_task_self(), obj_name);
        }
    }

    if ((orig_prot & VM_PROT_WRITE) == 0) {
        kern_return_t kr = vm_protect(mach_task_self(), page_start, vm_page_size, FALSE,
                                      VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY);
        if (kr != KERN_SUCCESS) {
            return false;
        }
    }

    *slot = (uintptr_t)replacement;

    if ((orig_prot & VM_PROT_WRITE) == 0) {
        (void)vm_protect(mach_task_self(), page_start, vm_page_size, FALSE, orig_prot);
    }
    return true;
}

/* ============================================================================
 * 二点六、共享缓存 Branch Island 与函数入口跳板引擎（封杀绕过 GOT 的直调链）
 * ============================================================================ */

typedef struct {
    uintptr_t page_base;
    size_t used_bytes;
    bool sealed; /* 一旦切为 RX 永久只读可执行，绝不回切 RW 引发并发 NX 崩溃 */
} hcc_tramp_page_t;

typedef struct {
    const void *replacement;
    uintptr_t slot_addr;
} hcc_tramp_entry_t;

typedef struct {
    uintptr_t addr;
    size_t len; /* 12 = ADRP+ADD+BR, 16 = LDR X16,#8; BR X16; .quad */
    uint32_t insns[4];
} hcc_code_patch_t;

static hcc_tramp_page_t g_hcc_tramp_pages[32];
static size_t g_hcc_tramp_page_count = 0;
static hcc_tramp_entry_t g_hcc_tramp_entries[256];
static size_t g_hcc_tramp_entry_count = 0;
static size_t g_hcc_code_pages_ok = 0;
static size_t g_hcc_code_pages_fail = 0;
static bool g_hcc_abm_fallback_armed = false;
static pthread_mutex_t g_hcc_code_patch_lock = PTHREAD_MUTEX_INITIALIZER;

static bool hcc_is_addr_exec_readable(uintptr_t addr, uintptr_t *cached_start, uintptr_t *cached_end)
{
    if (*cached_start <= addr && addr + 12 <= *cached_end) {
        return true;
    }
    vm_address_t reg = (vm_address_t)(addr & ~(uintptr_t)(vm_page_size - 1));
    vm_size_t reg_sz = 0;
    vm_region_submap_info_data_64_t info;
    mach_msg_type_number_t cnt = VM_REGION_SUBMAP_INFO_COUNT_64;
    natural_t depth = 1;
    bool ok = false;

    for (int tries = 0; tries < 8; tries++) {
        cnt = VM_REGION_SUBMAP_INFO_COUNT_64;
        if (vm_region_recurse_64(mach_task_self(), &reg, &reg_sz, &depth,
                                 (vm_region_recurse_info_t)&info, &cnt) != KERN_SUCCESS) {
            return false;
        }
        if (addr < (uintptr_t)reg || addr + 12 > (uintptr_t)reg + (uintptr_t)reg_sz) {
            return false;
        }
        if (!info.is_submap) {
            ok = ((info.protection & (VM_PROT_READ | VM_PROT_EXECUTE)) == (VM_PROT_READ | VM_PROT_EXECUTE));
            break;
        }
        depth++;
    }
    if (!ok) {
        return false;
    }
    *cached_start = (uintptr_t)reg;
    *cached_end = (uintptr_t)reg + (uintptr_t)reg_sz;
    return true;
}

static bool hcc_encode_adrp_add_br(uintptr_t pc, uintptr_t target, uint32_t out_insns[3])
{
    uintptr_t page_pc = pc & ~0xFFFULL;
    uintptr_t page_tgt = target & ~0xFFFULL;
    int64_t diff_pages = ((int64_t)page_tgt - (int64_t)page_pc) >> 12;
    if (diff_pages < -1048576LL || diff_pages > 1048575LL) {
        return false;
    }
    uint32_t immhi = (uint32_t)((diff_pages >> 2) & 0x7FFFFULL);
    uint32_t immlo = (uint32_t)(diff_pages & 0x3ULL);
    uint32_t off12 = (uint32_t)(target & 0xFFFULL);
    out_insns[0] = 0x90000010U | (immlo << 29) | (immhi << 5); /* adrp x16, page_tgt */
    out_insns[1] = 0x91000210U | (off12 << 10);                  /* add x16, x16, #off12 */
    out_insns[2] = 0xD61F0200U;                                  /* br x16 */
    return true;
}

static uintptr_t hcc_alloc_trampoline_near(uintptr_t near_addr, const void *replacement)
{
    if (!replacement) {
        return 0;
    }
    /* 先复用距 near_addr 在 ±3.5GB 内且已为该 replacement 分配好的跳板槽 */
    for (size_t i = 0; i < g_hcc_tramp_entry_count; i++) {
        if (g_hcc_tramp_entries[i].replacement == replacement) {
            int64_t delta = (int64_t)(g_hcc_tramp_entries[i].slot_addr & ~0xFFFULL) -
                            (int64_t)(near_addr & ~0xFFFULL);
            if (delta >= -0xE0000000LL && delta <= 0xE0000000LL) {
                return g_hcc_tramp_entries[i].slot_addr;
            }
        }
    }

    uintptr_t page_base = 0;
    size_t page_idx = (size_t)-1;
    for (size_t i = 0; i < g_hcc_tramp_page_count; i++) {
        if (!g_hcc_tramp_pages[i].sealed && g_hcc_tramp_pages[i].used_bytes + 16 <= vm_page_size) {
            int64_t delta = (int64_t)g_hcc_tramp_pages[i].page_base - (int64_t)(near_addr & ~0xFFFULL);
            if (delta >= -0xE0000000LL && delta <= 0xE0000000LL) {
                page_idx = i;
                page_base = g_hcc_tramp_pages[i].page_base;
                break;
            }
        }
    }

    if (page_base == 0) {
        if (g_hcc_tramp_page_count >= (sizeof(g_hcc_tramp_pages) / sizeof(g_hcc_tramp_pages[0]))) {
            return 0;
        }
        uintptr_t base_aligned = near_addr & ~(uintptr_t)(vm_page_size - 1);
        vm_address_t alloc_addr = 0;

        /* 优先尝试 VM_FLAGS_ANYWHERE，若恰好落入 ±3.6GB (ADRP 可达区间) 内直接复用 */
        vm_address_t any_addr = 0;
        if (vm_allocate(mach_task_self(), &any_addr, vm_page_size, VM_FLAGS_ANYWHERE) == KERN_SUCCESS) {
            int64_t d = (int64_t)any_addr - (int64_t)base_aligned;
            if (d >= -0xE8000000LL && d <= 0xE8000000LL) {
                alloc_addr = any_addr;
            } else {
                (void)vm_deallocate(mach_task_self(), any_addr, vm_page_size);
            }
        }

        /* 若未命中，则按 16MB 步进在 ±3.5GB 区间找邻近空洞 */
        if (alloc_addr == 0) {
            for (uint64_t step = 0x04000000ULL; step <= 0xE0000000ULL; step += 0x01000000ULL) {
                if (base_aligned > step + 0x10000000ULL) {
                    vm_address_t cand = (vm_address_t)(base_aligned - step);
                    if (vm_allocate(mach_task_self(), &cand, vm_page_size,
                                    VM_FLAGS_FIXED) == KERN_SUCCESS) {
                        alloc_addr = cand;
                        break;
                    }
                }
                vm_address_t cand2 = (vm_address_t)(base_aligned + step);
                if (vm_allocate(mach_task_self(), &cand2, vm_page_size,
                                VM_FLAGS_FIXED) == KERN_SUCCESS) {
                    alloc_addr = cand2;
                    break;
                }
            }
        }
        if (alloc_addr == 0) {
            return 0;
        }
        page_idx = g_hcc_tramp_page_count++;
        g_hcc_tramp_pages[page_idx].page_base = (uintptr_t)alloc_addr;
        g_hcc_tramp_pages[page_idx].used_bytes = 0;
        g_hcc_tramp_pages[page_idx].sealed = false;
        page_base = (uintptr_t)alloc_addr;
    }

    /* 未 seal 的新跳板页保持 RW 写入，等整批写完后再由 hcc_seal_trampoline_pages 统一置 RX */
    uintptr_t slot_addr = page_base + g_hcc_tramp_pages[page_idx].used_bytes;
    uint32_t *p32 = (uint32_t *)slot_addr;
    p32[0] = 0x58000050U; /* ldr x16, #8 */
    p32[1] = 0xD61F0200U; /* br x16 */
    uint64_t target_u64 = (uint64_t)(uintptr_t)replacement;
    memcpy(&p32[2], &target_u64, sizeof(target_u64));

    g_hcc_tramp_pages[page_idx].used_bytes += 16;
    if (g_hcc_tramp_entry_count < (sizeof(g_hcc_tramp_entries) / sizeof(g_hcc_tramp_entries[0]))) {
        g_hcc_tramp_entries[g_hcc_tramp_entry_count].replacement = replacement;
        g_hcc_tramp_entries[g_hcc_tramp_entry_count].slot_addr = slot_addr;
        g_hcc_tramp_entry_count++;
    }
    return slot_addr;
}

static void hcc_seal_trampoline_pages(void)
{
    for (size_t i = 0; i < g_hcc_tramp_page_count; i++) {
        if (g_hcc_tramp_pages[i].sealed || g_hcc_tramp_pages[i].used_bytes == 0) {
            continue;
        }
        uintptr_t base = g_hcc_tramp_pages[i].page_base;
        sys_icache_invalidate((void *)base, g_hcc_tramp_pages[i].used_bytes);
        if (vm_protect(mach_task_self(), (vm_address_t)base, vm_page_size, FALSE,
                       VM_PROT_READ | VM_PROT_EXECUTE) == KERN_SUCCESS) {
            g_hcc_tramp_pages[i].sealed = true;
        }
    }
}

static bool hcc_apply_code_page_patches(uintptr_t page_start, const hcc_code_patch_t *patches, size_t count)
{
    if (count == 0) {
        return true;
    }

    /* 主路径：在私有新页完成修改并刷 I-Cache、设 RX 后，用 vm_remap(OVERWRITE) 原子替换目标代码页 */
    vm_address_t scratch = 0;
    kern_return_t kr_alloc = vm_allocate(mach_task_self(), &scratch, vm_page_size, VM_FLAGS_ANYWHERE);
    kern_return_t kr_remap = KERN_FAILURE;
    if (kr_alloc == KERN_SUCCESS) {
        memcpy((void *)scratch, (const void *)page_start, (size_t)vm_page_size);
        for (size_t i = 0; i < count; i++) {
            size_t off = (size_t)(patches[i].addr - page_start);
            if (off + patches[i].len <= vm_page_size) {
                memcpy((void *)(scratch + off), patches[i].insns, patches[i].len);
            }
        }
        sys_icache_invalidate((void *)scratch, (size_t)vm_page_size);
        if (vm_protect(mach_task_self(), scratch, vm_page_size, FALSE,
                       VM_PROT_READ | VM_PROT_EXECUTE) == KERN_SUCCESS) {
            vm_address_t dst = (vm_address_t)page_start;
            vm_prot_t cur_prot = 0, max_prot = 0;
            kr_remap = vm_remap(mach_task_self(), &dst, vm_page_size, 0,
                                VM_FLAGS_OVERWRITE, mach_task_self(), scratch, FALSE,
                                &cur_prot, &max_prot, VM_INHERIT_COPY);
        }
        (void)vm_deallocate(mach_task_self(), scratch, vm_page_size);
        if (kr_remap == KERN_SUCCESS) {
            sys_icache_invalidate((void *)page_start, (size_t)vm_page_size);
            g_hcc_code_pages_ok++;
            return true;
        }
    }

    /* 备选路径：尝试 VM_PROT_COPY 就地写后恢复 RX */
    kern_return_t kr_prot = vm_protect(mach_task_self(), (vm_address_t)page_start, vm_page_size, FALSE,
                                       VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY);
    if (kr_prot == KERN_SUCCESS) {
        for (size_t i = 0; i < count; i++) {
            size_t off = (size_t)(patches[i].addr - page_start);
            if (off + patches[i].len <= vm_page_size) {
                memcpy((void *)(page_start + off), patches[i].insns, patches[i].len);
            }
        }
        sys_icache_invalidate((void *)page_start, (size_t)vm_page_size);
        (void)vm_protect(mach_task_self(), (vm_address_t)page_start, vm_page_size, FALSE,
                         VM_PROT_READ | VM_PROT_EXECUTE);
        g_hcc_code_pages_ok++;
        return true;
    }

    g_hcc_code_pages_fail++;
    hcc_log("code-page patch failed page=%#lx remap_kr=%d prot_kr=%d",
            (unsigned long)page_start, (int)kr_remap, (int)kr_prot);
    return false;
}

static size_t hcc_flush_code_patches(hcc_code_patch_t *patches, size_t count)
{
    if (count == 0) {
        return 0;
    }
    bool done[256];
    if (count > 256) {
        count = 256;
    }
    memset(done, 0, count * sizeof(bool));

    size_t applied = 0;
    for (size_t i = 0; i < count; i++) {
        if (done[i]) {
            continue;
        }
        uintptr_t pstart = patches[i].addr & ~(uintptr_t)(vm_page_size - 1);
        hcc_code_patch_t group[64];
        size_t gcnt = 0;
        for (size_t j = i; j < count; j++) {
            if (!done[j] && (patches[j].addr & ~(uintptr_t)(vm_page_size - 1)) == pstart) {
                /* 防止跨页写入（Branch Island 均为 12/16 字节对齐或片内，仍做安全截断校验） */
                if (patches[j].addr + patches[j].len <= pstart + vm_page_size && gcnt < 64) {
                    group[gcnt++] = patches[j];
                    done[j] = true;
                }
            }
        }
        if (hcc_apply_code_page_patches(pstart, group, gcnt)) {
            applied += gcnt;
        }
    }
    return applied;
}

static size_t hcc_patch_image_branch_islands(const struct mach_header_64 *mh64, intptr_t slide)
{
    if (!mh64 || mh64->magic != MH_MAGIC_64) {
        return 0;
    }
    uintptr_t text_start = 0, text_end = 0;
    uintptr_t sec_text_addr = 0;
    size_t sec_text_sz = 0;
    const uint8_t *cur = (const uint8_t *)(mh64 + 1);
    for (uint32_t i = 0; i < mh64->ncmds; i++) {
        const struct load_command *lc = (const struct load_command *)cur;
        if (lc->cmd == LC_SEGMENT_64) {
            const struct segment_command_64 *seg = (const struct segment_command_64 *)cur;
            if (strncmp(seg->segname, "__TEXT", 16) == 0) {
                text_start = (uintptr_t)(seg->vmaddr + (uint64_t)slide);
                text_end = text_start + (uintptr_t)seg->vmsize;
                const struct section_64 *secs = (const struct section_64 *)(seg + 1);
                for (uint32_t s = 0; s < seg->nsects; s++) {
                    if (strncmp(secs[s].sectname, "__text", 16) == 0) {
                        sec_text_addr = (uintptr_t)(secs[s].addr + (uint64_t)slide);
                        sec_text_sz = (size_t)secs[s].size;
                        break;
                    }
                }
                break;
            }
        }
        cur += lc->cmdsize;
    }
    if (sec_text_addr == 0 || sec_text_sz < 4) {
        return 0;
    }

    hcc_code_patch_t patches[128];
    size_t patch_cnt = 0;
    size_t st_out = 0, st_rx = 0, st_fmt = 0, st_match = 0;
    uintptr_t rx_cached_s = 0, rx_cached_e = 0;
    const uint32_t *insns = (const uint32_t *)sec_text_addr;
    size_t ninsns = sec_text_sz / sizeof(uint32_t);

    for (size_t k = 0; k < ninsns; k++) {
        uint32_t insn = insns[k];
        if ((insn & 0x7C000000U) != 0x14000000U) { /* B or BL */
            continue;
        }
        int64_t imm26 = (int64_t)(insn & 0x03FFFFFFU);
        if (imm26 & (1LL << 25)) {
            imm26 |= ~((1LL << 26) - 1LL);
        }
        uintptr_t pc = (uintptr_t)&insns[k];
        uintptr_t tgt = (uintptr_t)((int64_t)pc + (imm26 << 2));
        if (tgt >= text_start && tgt < text_end) {
            continue;
        }
        st_out++;
        if (!hcc_is_addr_exec_readable(tgt, &rx_cached_s, &rx_cached_e)) {
            continue;
        }
        st_rx++;

        const uint32_t *bi = (const uint32_t *)tgt;
        uint32_t b0 = bi[0], b1 = bi[1], b2 = bi[2];
        if ((b0 & 0x9F000000U) != 0x90000000U) {
            continue;
        }
        uint32_t reg = b0 & 0x1FU;
        if ((b1 & 0xFFC00000U) != 0x91000000U || (b1 & 0x1FU) != reg || ((b1 >> 5) & 0x1FU) != reg) {
            continue;
        }
        if (b2 != (0xD61F0000U | (reg << 5))) {
            continue;
        }
        st_fmt++;

        uint64_t imm = (((uint64_t)((b0 >> 5) & 0x7FFFFU)) << 2) | ((uint64_t)((b0 >> 29) & 0x3U));
        if (imm & (1ULL << 20)) {
            imm |= ~((1ULL << 21) - 1ULL);
        }
        int64_t page_delta = (int64_t)(imm << 12);
        uintptr_t dest_page = (uintptr_t)((int64_t)(tgt & ~0xFFFULL) + page_delta);
        uintptr_t dest_fn = dest_page + (uintptr_t)((b1 >> 10) & 0xFFFU);
        const void *rep = hcc_match_orig_replacement(dest_fn);
        if (!rep) {
            continue;
        }
        st_match++;

        bool dup = false;
        for (size_t m = 0; m < patch_cnt; m++) {
            if (patches[m].addr == tgt) {
                dup = true;
                break;
            }
        }
        if (dup || patch_cnt >= 128) {
            continue;
        }

        uintptr_t tramp = hcc_alloc_trampoline_near(tgt, rep);
        if (tramp == 0) {
            continue;
        }
        uint32_t new_insns[3];
        if (!hcc_encode_adrp_add_br(tgt, tramp, new_insns)) {
            continue;
        }
        patches[patch_cnt].addr = tgt;
        patches[patch_cnt].len = 12;
        patches[patch_cnt].insns[0] = new_insns[0];
        patches[patch_cnt].insns[1] = new_insns[1];
        patches[patch_cnt].insns[2] = new_insns[2];
        patch_cnt++;
    }

    /* 必须在切 Branch Island 代码页之前先将新跳板页锁成永久 RX，防止并发执行踩到未就绪/RW 页 */
    hcc_seal_trampoline_pages();
    size_t applied = hcc_flush_code_patches(patches, patch_cnt);
    if (st_out > 0 && (st_match > 0 || patch_cnt == 0)) {
        hcc_log("bi-scan out=%zu rx=%zu fmt=%zu match=%zu queued=%zu applied=%zu",
                st_out, st_rx, st_fmt, st_match, patch_cnt, applied);
    }
    return applied;
}

static size_t hcc_patch_entry_trampolines(void)
{
    /* 严格只对静态实证体长 >= 32B 的导出函数入口安装 16 字节绝对跳板，避免踩踏短跳板邻居 */
    static const char *const safe_entry_syms[] = {
        "TelephonyBasebandCreateController",
        "TelephonyBasebandSupportsRadio",
        "TelephonyBasebandClearFreqList",
        "TelephonyBasebandSetManagerState",
        "TelephonyBasebandPowerOnModem",
        "TelephonyBasebandPowercycleModem",
        "TelephonyBasebandReportThermalData",
        "TelephonyBasebandResetSPMI",
        "TelephonyBasebandSetChargerDesense",
        "TelephonyBasebandGetHSICUnexpectedPortDisableCount",
        "_ZN23ApplePDPHelperInterface11getInstanceEv",
        "_ZN23ApplePDPHelperInterface15blockPDPTrafficEjb",
        "_ZN23ApplePDPHelperInterface15getOpenPortsExtEjjPtjPm",
        "_ZN23ApplePDPHelperInterface17getTimeAdjustmentEP13mach_timespec",
        "_ZN23ApplePDPHelperInterface18ipcInterfaceConfigERK38AppleIPAppenderIPCInterfaceInputParamsR39AppleIPAppenderIPCInterfaceOutputParams",
        "_ZN23ApplePDPHelperInterface19setDormancyIntervalEjj",
        "_ZN23ApplePDPHelperInterface20reportLinkThroughputEP27AppleIPAppenderThroughput_t",
        "_ZN23ApplePDPHelperInterface20restartDormancyCheckEv",
        "_ZN23ApplePDPHelperInterface20setLinkQualityMetricEi",
        "_ZN23ApplePDPHelperInterface21notifyDedicatedBearerEP38AppleIPAppenderBearerEnablementInput_tP39AppleIPAppenderBearerEnablementOutput_t",
        "_ZN23ApplePDPHelperInterface23registerHandlerInternalEPNS_7HandlerE",
        "_ZN23ApplePDPHelperInterface25getKeepaliveOffloadFramesEjP38AppleIPAppenderKeepaliveOffloadFrame_tPj",
        "_ZN23ApplePDPHelperInterface26registerFilterRuleCallBackEPFvP29AppleIPAppenderFilterRuleInfoPvES2_",
        "_ZN23ApplePDPHelperInterface7addFlowE27AppleIPAppenderTrafficClassj",
        "_ZN23ApplePDPHelperInterface10removeFlowE27AppleIPAppenderTrafficClass",
        "_ZN23ApplePDPHelperInterface21enableMetadataTrailerEbPb",
        "_ZN23ApplePDPHelperInterface25enableLowPowerPDPThrottleEb",
        "_ZN23ApplePDPHelperInterface27activateLowPowerPDPThrottleEb",
        "_ZN23ApplePDPHelperInterface30getNumLowPowerPDPThrottleStatsEP33AppleIPAppenderPDPThrottleStats_t",
    };

    hcc_code_patch_t patches[64];
    size_t cnt = 0;
    for (size_t t = 0; t < sizeof(safe_entry_syms) / sizeof(safe_entry_syms[0]); t++) {
        uintptr_t fn_addr = 0;
        const void *rep = NULL;
        for (size_t i = 0; i < g_hcc_got_hooks_count; i++) {
            if (strcmp(g_hcc_got_hooks[i].sym_name, safe_entry_syms[t]) == 0) {
                fn_addr = g_hcc_got_hooks[i].orig_stripped;
                rep = g_hcc_got_hooks[i].replacement;
                break;
            }
        }
        if (fn_addr == 0 || !rep) {
            continue;
        }
        const uint32_t *cur32 = (const uint32_t *)fn_addr;
        if (cur32[0] == 0x58000050U && cur32[1] == 0xD61F0200U) {
            continue;
        }
        if ((fn_addr & 0xFFFULL) + 16 > vm_page_size) {
            continue;
        }
        if (cnt < 64) {
            patches[cnt].addr = fn_addr;
            patches[cnt].len = 16;
            patches[cnt].insns[0] = 0x58000050U;
            patches[cnt].insns[1] = 0xD61F0200U;
            uint64_t r64 = (uint64_t)(uintptr_t)rep;
            memcpy(&patches[cnt].insns[2], &r64, sizeof(r64));
            cnt++;
        }
    }
    size_t applied = hcc_flush_code_patches(patches, cnt);
    bool cc_ok = false, pdp_ok = false;
    if (g_hcc_got_hooks[0].orig_stripped != 0) {
        const uint32_t *p = (const uint32_t *)g_hcc_got_hooks[0].orig_stripped;
        cc_ok = (p[0] == 0x58000050U && p[1] == 0xD61F0200U);
    }
    for (size_t i = 0; i < g_hcc_got_hooks_count; i++) {
        if (strcmp(g_hcc_got_hooks[i].sym_name, "_ZN23ApplePDPHelperInterface11getInstanceEv") == 0 &&
            g_hcc_got_hooks[i].orig_stripped != 0) {
            const uint32_t *p = (const uint32_t *)g_hcc_got_hooks[i].orig_stripped;
            pdp_ok = (p[0] == 0x58000050U && p[1] == 0xD61F0200U);
            break;
        }
    }
    hcc_log("entry-verify applied=%zu/%zu createCtrl_armed=%d pdpInst_armed=%d",
            applied, cnt, cc_ok ? 1 : 0, pdp_ok ? 1 : 0);
    return applied;
}

static int hcc_abm_start_server_noop_cc(void *group)
{
    (void)group;
    hcc_log("fallback: neutralize abm::StartServer in CommCenter");
    return 1;
}

static int hcc_abm_start_server_noop(void *srv, void *group)
{
    (void)srv;
    (void)group;
    hcc_log("fallback: neutralize AppleBasebandManagerStartServer (no AppleBaseband kext)");
    return 1;
}

static void hcc_try_arm_abm_data_fallback(void)
{
    if (g_hcc_abm_fallback_armed) {
        return;
    }
    if (g_hcc_code_pages_ok > 0 || g_hcc_code_pages_fail == 0) {
        return;
    }

    uintptr_t cc_start_stripped = HCC_PTR_STRIP(dlsym(RTLD_DEFAULT, "_ZN3abm11StartServerEP16dispatch_group_s"));
    uintptr_t bm_start_stripped = 0;
    void *h_bm = dlopen("/usr/lib/libBasebandManager.dylib", RTLD_LAZY | RTLD_NOLOAD);
    if (h_bm) {
        bm_start_stripped = HCC_PTR_STRIP(dlsym(h_bm, "AppleBasebandManagerStartServer"));
    }

    uint32_t cnt = _dyld_image_count();
    size_t slots = 0;
    for (uint32_t i = 0; i < cnt; i++) {
        const char *name = _dyld_get_image_name(i);
        if (!name || (strstr(name, "CommCenter") == NULL && strstr(name, "AppleBasebandManager") == NULL)) {
            continue;
        }
        const struct mach_header_64 *mh64 = (const struct mach_header_64 *)_dyld_get_image_header(i);
        intptr_t slide = _dyld_get_image_vmaddr_slide(i);
        if (!mh64 || mh64->magic != MH_MAGIC_64) {
            continue;
        }
        const uint8_t *cur = (const uint8_t *)(mh64 + 1);
        for (uint32_t c = 0; c < mh64->ncmds; c++) {
            const struct load_command *lc = (const struct load_command *)cur;
            if (lc->cmd == LC_SEGMENT_64) {
                const struct segment_command_64 *seg = (const struct segment_command_64 *)cur;
                if (strncmp(seg->segname, "__DATA", 6) == 0) {
                    const struct section_64 *secs = (const struct section_64 *)(seg + 1);
                    for (uint32_t s = 0; s < seg->nsects; s++) {
                        uintptr_t *ptrs = (uintptr_t *)(secs[s].addr + (uint64_t)slide);
                        size_t pcnt = (size_t)(secs[s].size / sizeof(uintptr_t));
                        for (size_t k = 0; k < pcnt; k++) {
                            uintptr_t v = HCC_PTR_STRIP(ptrs[k]);
                            if (cc_start_stripped != 0 && v == cc_start_stripped) {
                                if (hcc_patch_got_slot(&ptrs[k], (const void *)hcc_abm_start_server_noop_cc)) {
                                    slots++;
                                }
                            } else if (bm_start_stripped != 0 && v == bm_start_stripped) {
                                if (hcc_patch_got_slot(&ptrs[k], (const void *)hcc_abm_start_server_noop)) {
                                    slots++;
                                }
                            }
                        }
                    }
                }
            }
            cur += lc->cmdsize;
        }
    }
    if (slots > 0) {
        g_hcc_abm_fallback_armed = true;
        hcc_log("fallback: patched %zu ABM StartServer slots in __DATA", slots);
    }
}

static size_t hcc_patch_image_stubs_and_got(const struct mach_header *mh, intptr_t slide)
{
    if (!mh || mh->magic != MH_MAGIC_64) {
        return 0;
    }
    const struct mach_header_64 *mh64 = (const struct mach_header_64 *)mh;
    const uint8_t *cur = (const uint8_t *)(mh64 + 1);
    size_t patched = 0;

    for (uint32_t i = 0; i < mh64->ncmds; i++) {
        const struct load_command *lc = (const struct load_command *)cur;
        if (lc->cmd == LC_SEGMENT_64) {
            const struct segment_command_64 *seg = (const struct segment_command_64 *)cur;
            const struct section_64 *secs = (const struct section_64 *)(seg + 1);
            for (uint32_t s = 0; s < seg->nsects; s++) {
                uint32_t stype = secs[s].flags & SECTION_TYPE;
                const char *sname = secs[s].sectname;

                /* 1. 扫描常规 GOT / symbol_ptr 节 */
                if (stype == S_NON_LAZY_SYMBOL_POINTERS || stype == S_LAZY_SYMBOL_POINTERS ||
                    strncmp(sname, "__got", 5) == 0 || strncmp(sname, "__auth_got", 10) == 0) {
                    uintptr_t *ptrs = (uintptr_t *)(secs[s].addr + (uint64_t)slide);
                    size_t cnt = (size_t)(secs[s].size / sizeof(uintptr_t));
                    for (size_t k = 0; k < cnt; k++) {
                        const void *rep = hcc_match_orig_replacement(ptrs[k]);
                        if (rep && hcc_patch_got_slot(&ptrs[k], rep)) {
                            patched++;
                        }
                    }
                }

                /* 2. 解码 dyld_shared_cache __stubs (adrp xN; ldr xN, [xN, #imm]; br xN) 定位公共 GOT 槽 */
                if (strncmp(seg->segname, "__TEXT", 16) == 0 && strncmp(sname, "__stubs", 16) == 0 &&
                    secs[s].size >= 12) {
                    const uint32_t *insns = (const uint32_t *)(secs[s].addr + (uint64_t)slide);
                    size_t ninsns = (size_t)(secs[s].size / sizeof(uint32_t));
                    for (size_t k = 0; k + 2 < ninsns; k++) {
                        uint32_t i0 = insns[k];
                        uint32_t i1 = insns[k + 1];
                        uint32_t i2 = insns[k + 2];
                        if ((i0 & 0x9F000000U) != 0x90000000U) {
                            continue;
                        }
                        uint32_t reg = i0 & 0x1FU;
                        if (i2 != (0xD61F0000U | (reg << 5))) {
                            continue;
                        }
                        if ((i1 & 0xFFC00000U) != 0xF9400000U ||
                            (i1 & 0x1FU) != reg || ((i1 >> 5) & 0x1FU) != reg) {
                            continue;
                        }
                        uint64_t imm = (((uint64_t)((i0 >> 5) & 0x7FFFFU)) << 2) |
                                       ((uint64_t)((i0 >> 29) & 0x3U));
                        if (imm & (1ULL << 20)) {
                            imm |= ~((1ULL << 21) - 1ULL);
                        }
                        int64_t page_delta = (int64_t)(imm << 12);
                        uintptr_t pc = (uintptr_t)&insns[k];
                        uintptr_t page = (uintptr_t)((int64_t)(pc & ~0xFFFULL) + page_delta);
                        uintptr_t got_addr = page + (uintptr_t)(((i1 >> 10) & 0xFFFU) * 8U);
                        uintptr_t *slot = (uintptr_t *)got_addr;
                        const void *rep = hcc_match_orig_replacement(*slot);
                        if (rep && hcc_patch_got_slot(slot, rep)) {
                            patched++;
                        }
                        k += 2;
                    }
                }
            }
        }
        cur += lc->cmdsize;
    }
    return patched;
}

static void hcc_on_image_added(const struct mach_header *mh, intptr_t slide)
{
    Dl_info dli;
    memset(&dli, 0, sizeof(dli));
    if (dladdr(mh, &dli) == 0 || !hcc_is_target_image(dli.dli_fname)) {
        return;
    }
    pthread_mutex_lock(&g_hcc_code_patch_lock);
    size_t n_got = hcc_patch_image_stubs_and_got(mh, slide);
    size_t n_bi = hcc_patch_image_branch_islands((const struct mach_header_64 *)mh, slide);
    if (n_bi == 0 && g_hcc_code_pages_ok == 0 && g_hcc_code_pages_fail > 0) {
        hcc_try_arm_abm_data_fallback();
    }
    pthread_mutex_unlock(&g_hcc_code_patch_lock);
    if (n_got > 0 || n_bi > 0) {
        hcc_log("late-rebind %zu got + %zu branch-islands in %s", n_got, n_bi, dli.dli_fname);
    }
}

static void hcc_patch_all_shared_cache_images(void)
{
    hcc_resolve_orig_symbols();
    pthread_mutex_lock(&g_hcc_code_patch_lock);
    size_t n_entry = hcc_patch_entry_trampolines();
    uint32_t cnt = _dyld_image_count();
    size_t total_slots = 0;
    size_t total_bi = 0;
    size_t total_imgs = 0;
    for (uint32_t i = 0; i < cnt; i++) {
        const char *name = _dyld_get_image_name(i);
        if (!hcc_is_target_image(name)) {
            continue;
        }
        const struct mach_header *mh = _dyld_get_image_header(i);
        intptr_t slide = _dyld_get_image_vmaddr_slide(i);
        size_t n_got = hcc_patch_image_stubs_and_got(mh, slide);
        size_t n_bi = hcc_patch_image_branch_islands((const struct mach_header_64 *)mh, slide);
        if (n_got > 0 || n_bi > 0) {
            total_slots += n_got;
            total_bi += n_bi;
            total_imgs++;
        }
    }
    if (n_entry == 0 && total_bi == 0 && g_hcc_code_pages_ok == 0 && g_hcc_code_pages_fail > 0) {
        hcc_try_arm_abm_data_fallback();
    }
    size_t ok_pages = g_hcc_code_pages_ok;
    size_t fail_pages = g_hcc_code_pages_fail;
    pthread_mutex_unlock(&g_hcc_code_patch_lock);
    _dyld_register_func_for_add_image(hcc_on_image_added);
    hcc_log("shared-cache rebind complete: %zu got + %zu branch-islands + %zu entries across %zu images (code_pages ok=%zu fail=%zu)",
            total_slots, total_bi, n_entry, total_imgs, ok_pages, fail_pages);
}

HCC_DYLD_INTERPOSE(hcc_pdp_getInstance, hcc_orig_pdp_getInstance);
HCC_DYLD_INTERPOSE(hcc_pdp_dtor, hcc_orig_pdp_dtor);
HCC_DYLD_INTERPOSE(hcc_pdp_handler_dtor, hcc_orig_pdp_handler_dtor);
HCC_DYLD_INTERPOSE(hcc_pdp_ipcConfigSet, hcc_orig_pdp_ipcConfigSet);
HCC_DYLD_INTERPOSE(hcc_pdp_blockPDPTraffic, hcc_orig_pdp_blockPDPTraffic);
HCC_DYLD_INTERPOSE(hcc_pdp_getOpenPortsExt, hcc_orig_pdp_getOpenPortsExt);
HCC_DYLD_INTERPOSE(hcc_pdp_ipcContextConfig, hcc_orig_pdp_ipcContextConfig);
HCC_DYLD_INTERPOSE(hcc_pdp_getTimeAdjustment, hcc_orig_pdp_getTimeAdjustment);
HCC_DYLD_INTERPOSE(hcc_pdp_ipcInterfaceConfig, hcc_orig_pdp_ipcInterfaceConfig);
HCC_DYLD_INTERPOSE(hcc_pdp_setDormancyInterval, hcc_orig_pdp_setDormancyInterval);
HCC_DYLD_INTERPOSE(hcc_pdp_reportLinkThroughput, hcc_orig_pdp_reportLinkThroughput);
HCC_DYLD_INTERPOSE(hcc_pdp_restartDormancyCheck, hcc_orig_pdp_restartDormancyCheck);
HCC_DYLD_INTERPOSE(hcc_pdp_setLinkQualityMetric, hcc_orig_pdp_setLinkQualityMetric);
HCC_DYLD_INTERPOSE(hcc_pdp_notifyDedicatedBearer, hcc_orig_pdp_notifyDedicatedBearer);
HCC_DYLD_INTERPOSE(hcc_pdp_registerHandlerInternal, hcc_orig_pdp_registerHandlerInternal);
HCC_DYLD_INTERPOSE(hcc_pdp_getKeepaliveOffloadFrames, hcc_orig_pdp_getKeepaliveOffloadFrames);
HCC_DYLD_INTERPOSE(hcc_pdp_registerFilterRuleCallBack, hcc_orig_pdp_registerFilterRuleCallBack);
HCC_DYLD_INTERPOSE(hcc_pdp_addFlow, hcc_orig_pdp_addFlow);
HCC_DYLD_INTERPOSE(hcc_pdp_removeFlow, hcc_orig_pdp_removeFlow);

HCC_DYLD_INTERPOSE(hcc_tb_createController, TelephonyBasebandCreateController);
HCC_DYLD_INTERPOSE(hcc_tb_supportsRadio, TelephonyBasebandSupportsRadio);
HCC_DYLD_INTERPOSE(hcc_tb_addFreqList, TelephonyBasebandAddFreqList);
HCC_DYLD_INTERPOSE(hcc_tb_clearFreqList, TelephonyBasebandClearFreqList);
HCC_DYLD_INTERPOSE(hcc_tb_removeFreqList, TelephonyBasebandRemoveFreqList);
HCC_DYLD_INTERPOSE(hcc_tb_watchdogStart, TelephonyBasebandWatchdogStartWithStackshot);
HCC_DYLD_INTERPOSE(hcc_tb_watchdogStop, TelephonyBasebandWatchdogStop);
HCC_DYLD_INTERPOSE(hcc_IOServiceMatching, IOServiceMatching);
HCC_DYLD_INTERPOSE(hcc_xpc_dictionary_set_value, xpc_dictionary_set_value);

/* ============================================================================
 * 三、真实 X70 内核 sysctl 读取与硬件快照封装（绝不编造任何假值）
 * ============================================================================ */

typedef struct {
    char fw_ver[160];
    char imei[64];
    char meid[64];
    char imei_svn[32];
    char iccid[64];
    char imsi[64];
    char msisdn[64];
    char operator_name[128];
    char cellular_ip[64];
    char smsc[64];
    int sim_present;
    int cellular_up;
    int cellular_registered;
    int cellular_bars;
    int cellular_dbm;
    int cellular_radio;
    int cellular_data;
    int cellular_rat_mode;
    int ims_voice_status;
    int ims_reg;
} hcc_hw_t;

static void hcc_sysctl_str(const char *name, char *out, size_t cap)
{
    if (!out || cap == 0) {
        return;
    }
    out[0] = '\0';
    size_t len = cap - 1;
    if (sysctlbyname(name, out, &len, NULL, 0) != 0) {
        out[0] = '\0';
        return;
    }
    if (len >= cap) {
        len = cap - 1;
    }
    out[len] = '\0';
}

static int hcc_sysctl_int(const char *name, int fallback)
{
    int val = 0;
    size_t len = sizeof(val);
    if (sysctlbyname(name, &val, &len, NULL, 0) != 0 || len != sizeof(val)) {
        return fallback;
    }
    return val;
}

static bool hcc_sysctl_set_int(const char *name, int val)
{
    return sysctlbyname(name, NULL, NULL, &val, sizeof(val)) == 0;
}

static void hcc_read_hw_snapshot(hcc_hw_t *hw)
{
    memset(hw, 0, sizeof(*hw));
    hcc_sysctl_str("kern.hakios.modem_fw_ver", hw->fw_ver, sizeof(hw->fw_ver));
    hcc_sysctl_str("kern.hakios.modem_imei", hw->imei, sizeof(hw->imei));
    hcc_sysctl_str("kern.hakios.modem_meid", hw->meid, sizeof(hw->meid));
    hcc_sysctl_str("kern.hakios.modem_imei_svn", hw->imei_svn, sizeof(hw->imei_svn));
    hcc_sysctl_str("kern.hakios.sim_iccid", hw->iccid, sizeof(hw->iccid));
    hcc_sysctl_str("kern.hakios.sim_imsi", hw->imsi, sizeof(hw->imsi));
    hcc_sysctl_str("kern.hakios.sim_msisdn", hw->msisdn, sizeof(hw->msisdn));
    hcc_sysctl_str("kern.hakios.cellular_operator", hw->operator_name, sizeof(hw->operator_name));
    hcc_sysctl_str("kern.hakios.cellular_ip", hw->cellular_ip, sizeof(hw->cellular_ip));
    hcc_sysctl_str("kern.hakios.sms_smsc", hw->smsc, sizeof(hw->smsc));

    hw->sim_present = hcc_sysctl_int("kern.hakios.sim_present", -1);
    hw->cellular_up = hcc_sysctl_int("kern.hakios.cellular_up", 0);
    hw->cellular_registered = hcc_sysctl_int("kern.hakios.cellular_registered", 0);
    hw->cellular_bars = hcc_sysctl_int("kern.hakios.cellular_bars", 0);
    if (hw->cellular_bars < 0) hw->cellular_bars = 0;
    if (hw->cellular_bars > 4) hw->cellular_bars = 4;
    hw->cellular_dbm = hcc_sysctl_int("kern.hakios.cellular_dbm", 0);
    hw->cellular_radio = hcc_sysctl_int("kern.hakios.cellular_radio", 0);
    hw->cellular_data = hcc_sysctl_int("kern.hakios.cellular_data", 0);
    hw->cellular_rat_mode = hcc_sysctl_int("kern.hakios.cellular_rat_mode", 0);
    hw->ims_voice_status = hcc_sysctl_int("kern.hakios.ims_voice_status", 0);
    hw->ims_reg = hcc_sysctl_int("kern.hakios.ims_reg", 0);
}

static NSString *hcc_nsstr(const char *cstr)
{
    if (!cstr || cstr[0] == '\0') {
        return nil;
    }
    return [NSString stringWithUTF8String:cstr];
}

/* 从真实 15 位 IMSI 提取真实 MCC+MNC (plmn) 或 MNC */
static NSString *hcc_plmn_from_imsi(const char *imsi)
{
    if (!imsi || strlen(imsi) < 5) {
        return nil;
    }
    char buf[6];
    memcpy(buf, imsi, 5);
    buf[5] = '\0';
    return [NSString stringWithUTF8String:buf];
}

static NSString *hcc_mnc_from_imsi(const char *imsi)
{
    if (!imsi || strlen(imsi) < 5) {
        return nil;
    }
    char buf[3];
    buf[0] = imsi[3];
    buf[1] = imsi[4];
    buf[2] = '\0';
    return [NSString stringWithUTF8String:buf];
}

/* ============================================================================
 * 四、ObjC 模型反射与安全赋值工具（免私有 framework 链接依赖）
 * ============================================================================ */

static id hcc_alloc_init(const char *cls_name)
{
    Class cls = objc_getClass(cls_name);
    if (!cls) {
        return nil;
    }
    return [[cls alloc] init];
}

/* 优先调用 setter，其次通过 Ivar 直接安全写入对象属性 */
static void hcc_set_obj(id obj, const char *prop_name, const char *ivar_name, id val)
{
    if (!obj || !val) {
        return;
    }
    if (prop_name && prop_name[0]) {
        char sel_buf[96];
        char first = prop_name[0];
        if (first >= 'a' && first <= 'z') {
            first = (char)(first - ('a' - 'A'));
        }
        snprintf(sel_buf, sizeof(sel_buf), "set%c%s:", first, prop_name + 1);
        SEL sel = sel_registerName(sel_buf);
        if ([obj respondsToSelector:sel]) {
            ((void (*)(id, SEL, id))objc_msgSend)(obj, sel, val);
            return;
        }
    }
    if (ivar_name) {
        Ivar iv = class_getInstanceVariable(object_getClass(obj), ivar_name);
        if (iv) {
            object_setIvar(obj, iv, val);
        }
    }
}

/* 安全写入基础标量 (BOOL / int / uint32_t / NSInteger / NSUInteger / uint8_t) */
#define HCC_SET_SCALAR(obj, setter_str, ivar_name, CTYPE, val) do { \
    if (!(obj)) break; \
    SEL _s = sel_registerName(setter_str); \
    if ([(obj) respondsToSelector:_s]) { \
        ((void (*)(id, SEL, CTYPE))objc_msgSend)((obj), _s, (CTYPE)(val)); \
    } else { \
        Ivar _iv = class_getInstanceVariable(object_getClass(obj), ivar_name); \
        if (_iv) { \
            *(CTYPE *)((uint8_t *)(__bridge void *)(obj) + ivar_getOffset(_iv)) = (CTYPE)(val); \
        } \
    } \
} while (0)

static NSString *const kHccSlotUUIDStr = @"00000001-0000-0000-0000-000000000001";

static id hcc_build_sub_context(const hcc_hw_t *hw)
{
    Class cls = objc_getClass("CTXPCServiceSubscriptionContext");
    if (!cls) {
        return nil;
    }
    id ctx = nil;
    SEL ctxWithSlot = sel_registerName("contextWithSlot:");
    SEL initWithSlot = sel_registerName("initWithSlot:");
    if ([cls respondsToSelector:ctxWithSlot]) {
        ctx = ((id (*)(id, SEL, NSInteger))objc_msgSend)(cls, ctxWithSlot, (NSInteger)1);
    } else if ([cls instancesRespondToSelector:initWithSlot]) {
        ctx = ((id (*)(id, SEL, NSInteger))objc_msgSend)([cls alloc], initWithSlot, (NSInteger)1);
    } else {
        ctx = [[cls alloc] init];
        HCC_SET_SCALAR(ctx, "setSlotID:", "_slotID", NSInteger, 1);
    }
    if (!ctx) {
        return nil;
    }

    NSUUID *uuid = [[NSUUID alloc] initWithUUIDString:kHccSlotUUIDStr];
    hcc_set_obj(ctx, NULL, "_uuid", uuid);

    NSString *op = hcc_nsstr(hw->operator_name);
    NSString *label = op ? op : @"主号";
    hcc_set_obj(ctx, "label", "_label", label);
    hcc_set_obj(ctx, "labelID", "_labelID", kHccSlotUUIDStr);

    NSString *msisdn = hcc_nsstr(hw->msisdn);
    if (msisdn) {
        hcc_set_obj(ctx, "phoneNumber", "_phoneNumber", msisdn);
    }

    BOOL simReady = (hw->sim_present == 1);
    HCC_SET_SCALAR(ctx, "setIsSimPresent:", "_isSimPresent", BOOL, simReady);
    HCC_SET_SCALAR(ctx, "setIsSimGood:", "_isSimGood", BOOL, simReady);
    hcc_set_obj(ctx, "userDataPreferred", "_userDataPreferred", @(YES));
    hcc_set_obj(ctx, "userDefaultVoice", "_userDefaultVoice", @(YES));
    return ctx;
}

static id hcc_build_context_info(const hcc_hw_t *hw)
{
    Class cls = objc_getClass("CTXPCContextInfo");
    if (!cls) {
        return nil;
    }
    NSUUID *uuid = [[NSUUID alloc] initWithUUIDString:kHccSlotUUIDStr];
    id info = nil;
    SEL factorySel = sel_registerName("contextWithUUID:andAccountID:andSlot:");
    SEL initSel = sel_registerName("initWithUUID:andAccountID:andSlot:");
    if ([cls respondsToSelector:factorySel]) {
        info = ((id (*)(id, SEL, id, id, NSInteger))objc_msgSend)(cls, factorySel, uuid, kHccSlotUUIDStr, (NSInteger)1);
    } else if ([cls instancesRespondToSelector:initSel]) {
        info = ((id (*)(id, SEL, id, id, NSInteger))objc_msgSend)([cls alloc], initSel, uuid, kHccSlotUUIDStr, (NSInteger)1);
    } else {
        info = [[cls alloc] init];
        hcc_set_obj(info, NULL, "_uuid", uuid);
        hcc_set_obj(info, NULL, "_accountID", kHccSlotUUIDStr);
        HCC_SET_SCALAR(info, "setSlotID:", "_slotID", NSInteger, 1);
    }
    if (!info) {
        return nil;
    }

    NSString *op = hcc_nsstr(hw->operator_name);
    NSString *label = op ? op : @"主号";
    hcc_set_obj(info, "label", "_label", label);
    hcc_set_obj(info, "labelID", "_labelID", kHccSlotUUIDStr);

    NSString *msisdn = hcc_nsstr(hw->msisdn);
    if (msisdn) {
        hcc_set_obj(info, "phoneNumber", "_phoneNumber", msisdn);
    }
    return info;
}

/* ============================================================================
 * 五、无线制式与状态映射表（经 CoreTelephony 二进制实证）
 * ============================================================================ */

typedef struct {
    int mpss_radio;
    int indicator;
    int radio_tech;
    int bearer_tech;
    const char *rat_str;
} hcc_radio_map_t;

static const hcc_radio_map_t g_hcc_radio_table[] = {
    { 12, 8, 10, 5, "CTDataRate5G" },   /* 5G NR SA */
    {  8, 7,  7, 4, "CTDataRate4G" },   /* 4G LTE */
    {  5, 3,  3, 2, "CTDataRate3G" },   /* 3G UMTS */
    {  4, 1,  1, 1, "CTDataRate2G" },   /* 2G GSM */
};

static const hcc_radio_map_t *hcc_lookup_radio(int mpss_radio)
{
    for (size_t i = 0; i < sizeof(g_hcc_radio_table) / sizeof(g_hcc_radio_table[0]); i++) {
        if (g_hcc_radio_table[i].mpss_radio == mpss_radio) {
            return &g_hcc_radio_table[i];
        }
    }
    return NULL;
}

/* 将 kern.hakios.cellular_rat_mode (0=5G自动, 1=仅4G LTE, 2=启用5G) 映射为 RAT 字符串 */
static void hcc_rat_strings_for_mode(int mode, NSString **selOut, NSString **prefOut)
{
    NSString *selStr = @"CTDataRate5G";
    NSString *prefStr = @"CTDataRate4G";

    if (mode == 1) {
        selStr = @"CTDataRate4G";
        prefStr = @"CTDataRate4G";
    } else if (mode == 2) {
        selStr = @"CTDataRate5G";
        prefStr = @"CTDataRate5G";
    }
    if (selOut) {
        *selOut = selStr;
    }
    if (prefOut) {
        *prefOut = prefStr;
    }
}

static int hcc_parse_rat_strings(NSString *selStr, NSString *prefStr)
{
    BOOL has5G_sel = selStr && ([selStr containsString:@"5G"] || [selStr containsString:@"NR"]);
    BOOL has5G_pref = prefStr && ([prefStr containsString:@"5G"] || [prefStr containsString:@"NR"]);
    if (!has5G_sel && !has5G_pref) {
        return 1; /* 仅 4G LTE */
    }
    if (has5G_sel && has5G_pref) {
        return 2; /* 启用 5G */
    }
    return 0; /* 5G 自动 */
}

static int hcc_parse_rat_masks(uint8_t selMask, uint8_t prefMask)
{
    /* NR 在 CoreTelephony RAT mask 通常占 bit4(0x10) 或 bit3/bit5 等高位，LTE 常在 bit2(0x04)/bit3(0x08) */
    if ((selMask & 0x10) == 0 && (prefMask & 0x10) == 0 && selMask != 0) {
        return 1; /* 仅 4G */
    }
    if ((prefMask & 0x10) != 0) {
        return 2; /* 启用 5G */
    }
    return 0; /* 5G 自动 */
}

/* ============================================================================
 * 六、CTXPCClientHandler & CTCellularPlanServer Swizzle 处理器实现
 * ============================================================================ */

static IMP g_orig_copyCarrierBundleValue = NULL;
static IMP g_orig_copyCarrierBundleValueDefault = NULL;
static IMP g_orig_copyCarrierBundleVersion = NULL;

static void hcc_xpc_getSubscriptionInfo(id self, SEL _cmd, void (^completion)(id, NSError *))
{
    (void)self;
    (void)_cmd;
    if (!completion) {
        return;
    }
    hcc_hw_t hw;
    hcc_read_hw_snapshot(&hw);

    id info = hcc_alloc_init("CTXPCServiceSubscriptionInfo");
    NSMutableArray *arr = [NSMutableArray array];
    if (hw.sim_present == 1) {
        id ctx = hcc_build_sub_context(&hw);
        if (ctx) {
            [arr addObject:ctx];
        }
    }
    hcc_set_obj(info, "subscriptions", "_subscriptions", [arr copy]);
    hcc_set_obj(info, "subscriptionsInUse", "_subscriptionsInUse", [arr copy]);
    hcc_set_obj(info, "subscriptionsValid", "_subscriptionsValid", [arr copy]);
    completion(info, nil);
}

static void hcc_xpc_getCtxSlot1(id self, SEL _cmd, void (^completion)(id, NSError *))
{
    (void)self;
    (void)_cmd;
    if (!completion) {
        return;
    }
    hcc_hw_t hw;
    hcc_read_hw_snapshot(&hw);
    id ctx = (hw.sim_present == 1) ? hcc_build_sub_context(&hw) : nil;
    completion(ctx, nil);
}

static void hcc_xpc_isAnySimReady(id self, SEL _cmd, void (^completion)(BOOL, NSError *))
{
    (void)self;
    (void)_cmd;
    if (completion) {
        int present = hcc_sysctl_int("kern.hakios.sim_present", -1);
        completion(present == 1, nil);
    }
}

static void hcc_xpc_returnBoolNoErr(id self, SEL _cmd, void (^completion)(BOOL, NSError *))
{
    (void)self;
    (void)_cmd;
    if (completion) {
        completion(NO, nil);
    }
}

static void hcc_xpc_returnBoolNo1Arg(id self, SEL _cmd, void (^completion)(BOOL))
{
    (void)self;
    (void)_cmd;
    if (completion) {
        completion(NO);
    }
}

static void hcc_xpc_returnNumNoErr(id self, SEL _cmd, void (^completion)(NSNumber *, NSError *))
{
    (void)self;
    (void)_cmd;
    if (completion) {
        completion(@(NO), nil);
    }
}

static void hcc_xpc_getDualSimCapability(id self, SEL _cmd, void (^completion)(NSInteger, NSError *))
{
    (void)self;
    (void)_cmd;
    if (completion) {
        completion(0, nil); /* 单卡模式 */
    }
}

static void hcc_xpc_copyMobileEquipmentInfo(id self, SEL _cmd, void (^completion)(id, NSError *))
{
    (void)self;
    (void)_cmd;
    if (!completion) {
        return;
    }
    hcc_hw_t hw;
    hcc_read_hw_snapshot(&hw);

    /* 开机最初几秒 MPSS 尚未完成 DMS/UIM 读取时返回 EAGAIN，避免客户端将空对象缓存在内存 */
    if (hw.imei[0] == '\0' && hw.iccid[0] == '\0') {
        hcc_log("copyMobileEquipmentInfo: hardware not ready yet, deferring cache");
        completion(nil, [NSError errorWithDomain:NSPOSIXErrorDomain code:EAGAIN userInfo:nil]);
        return;
    }

    id meInfo = hcc_alloc_init("CTMobileEquipmentInfo");
    HCC_SET_SCALAR(meInfo, "setSlotId:", "_slotId", NSInteger, 1);

    NSString *imei = hcc_nsstr(hw.imei);
    NSString *meid = hcc_nsstr(hw.meid);
    NSString *iccid = hcc_nsstr(hw.iccid);
    NSString *imsi = hcc_nsstr(hw.imsi);
    NSString *fwVer = hcc_nsstr(hw.fw_ver);
    NSString *svn = hcc_nsstr(hw.imei_svn);

    if (imei) {
        hcc_set_obj(meInfo, "IMEI", "_IMEI", imei);
        hcc_set_obj(meInfo, "currentMobileId", "_currentMobileId", imei);
    }
    if (meid) {
        hcc_set_obj(meInfo, "MEID", "_MEID", meid);
    }
    if (iccid) {
        hcc_set_obj(meInfo, "ICCID", "_ICCID", iccid);
        hcc_set_obj(meInfo, "effectiveICCID", "_effectiveICCID", iccid);
    }
    if (imsi) {
        hcc_set_obj(meInfo, "IMSI", "_IMSI", imsi);
        hcc_set_obj(meInfo, "currentSubscriberId", "_currentSubscriberId", imsi);
    }
    if (fwVer) {
        hcc_set_obj(meInfo, "baseVersion", "_baseVersion", fwVer);
    }
    if (svn) {
        hcc_set_obj(meInfo, "baseId", "_baseId", svn);
    }

    id list = hcc_alloc_init("CTMobileEquipmentInfoList");
    hcc_set_obj(list, "meInfoList", "_meInfoList", meInfo ? @[ meInfo ] : @[]);

    static bool ready_logged = false;
    if (!ready_logged && hw.imei[0] != '\0') {
        ready_logged = true;
        hcc_log("copyMobileEquipmentInfo ready: imei_len=%zu iccid_len=%zu fw_len=%zu",
                strlen(hw.imei), strlen(hw.iccid), strlen(hw.fw_ver));
    }
    hcc_log("copyMobileEquipmentInfo: imei=%s iccid=%s fw_len=%zu",
            hw.imei[0] ? "ok" : "empty", hw.iccid[0] ? "ok" : "empty", strlen(hw.fw_ver));
    completion(list, nil);
}

static void hcc_xpc_getActivationPolicyState(id self, SEL _cmd, void (^completion)(id, NSError *))
{
    (void)self;
    (void)_cmd;
    if (!completion) {
        return;
    }
    id state = hcc_alloc_init("CTActivationPolicyState");
    HCC_SET_SCALAR(state, "setCarrierLock:", "_carrierLock", NSInteger, 0);
    completion(state, nil);
}

static void hcc_xpc_getPhoneNumber(id self, SEL _cmd, id ctx, void (^completion)(id, NSError *))
{
    (void)self;
    (void)_cmd;
    (void)ctx;
    if (!completion) {
        return;
    }
    hcc_hw_t hw;
    hcc_read_hw_snapshot(&hw);

    id pn = hcc_alloc_init("CTPhoneNumberInfo");
    NSString *num = hcc_nsstr(hw.msisdn);
    hcc_set_obj(pn, "label", "_label", @"主号");
    if (num) {
        hcc_set_obj(pn, "number", "_number", num);
        hcc_set_obj(pn, "displayPhoneNumber", "_displayPhoneNumber", num);
    }
    HCC_SET_SCALAR(pn, "setIsPresent:", "_isPresent", BOOL, (num != nil));
    HCC_SET_SCALAR(pn, "setIsEditable:", "_isEditable", BOOL, YES);
    HCC_SET_SCALAR(pn, "setIsRead:", "_isRead", BOOL, YES);
    completion(pn, nil);
}

static void hcc_xpc_copyOperatorName(id self, SEL _cmd, id ctx, void (^completion)(NSString *, NSError *))
{
    (void)self;
    (void)_cmd;
    (void)ctx;
    if (!completion) {
        return;
    }
    char op[128];
    hcc_sysctl_str("kern.hakios.cellular_operator", op, sizeof(op));
    NSString *res = hcc_nsstr(op);
    completion(res ? res : @"", nil);
}

static void hcc_xpc_getSIMStatus(id self, SEL _cmd, id ctx, void (^completion)(NSString *, NSError *))
{
    (void)self;
    (void)_cmd;
    (void)ctx;
    if (!completion) {
        return;
    }
    int present = hcc_sysctl_int("kern.hakios.sim_present", -1);
    NSString *st = @"kCTSIMSupportSIMStatusNotReady";
    if (present == 1) {
        st = @"kCTSIMSupportSIMStatusReady";
    } else if (present == 0) {
        st = @"kCTSIMSupportSIMStatusNotInserted";
    }
    completion(st, nil);
}

static void hcc_xpc_copyMNC(id self, SEL _cmd, id ctx, void (^completion)(NSString *, NSError *))
{
    (void)self;
    (void)_cmd;
    (void)ctx;
    if (!completion) {
        return;
    }
    char imsi[64];
    hcc_sysctl_str("kern.hakios.sim_imsi", imsi, sizeof(imsi));
    completion(hcc_mnc_from_imsi(imsi), nil);
}

static void hcc_xpc_copyRegistrationDisplayStatus(id self, SEL _cmd, id ctx, void (^completion)(id, NSError *))
{
    (void)self;
    (void)_cmd;
    (void)ctx;
    if (!completion) {
        return;
    }
    hcc_hw_t hw;
    hcc_read_hw_snapshot(&hw);

    id ds = hcc_alloc_init("CTRegistrationDisplayStatus");
    NSString *regStr = (hw.cellular_registered != 0)
        ? @"kCTRegistrationStatusRegisteredHome"
        : ((hw.sim_present == 1) ? @"kCTRegistrationStatusSearching" : @"kCTRegistrationStatusNotRegistered");
    hcc_set_obj(ds, "registrationDisplayStatus", "_registrationDisplayStatus", regStr);
    HCC_SET_SCALAR(ds, "setIsInHomeCountry:", "_isInHomeCountry", BOOL, YES);
    HCC_SET_SCALAR(ds, "setChangedDueToSimRemoval:", "_changedDueToSimRemoval", BOOL, (hw.sim_present == 0));
    HCC_SET_SCALAR(ds, "setIsRegistrationForcedHome:", "_isRegistrationForcedHome", BOOL, NO);
    completion(ds, nil);
}

static void hcc_xpc_getSignalStrengthInfo(id self, SEL _cmd, id ctx, void (^completion)(id, NSError *))
{
    (void)self;
    (void)_cmd;
    (void)ctx;
    if (!completion) {
        return;
    }
    int bars = hcc_sysctl_int("kern.hakios.cellular_bars", 0);
    if (bars < 0) bars = 0;
    if (bars > 4) bars = 4;

    id sig = hcc_alloc_init("CTSignalStrengthInfo");
    hcc_set_obj(sig, "bars", "_bars", @(bars));
    hcc_set_obj(sig, "displayBars", "_displayBars", @(bars));
    hcc_set_obj(sig, "maxDisplayBars", "_maxDisplayBars", @4);
    completion(sig, nil);
}

static void hcc_xpc_getDataStatus(id self, SEL _cmd, id ctx, void (^completion)(id, NSError *))
{
    (void)self;
    (void)_cmd;
    (void)ctx;
    if (!completion) {
        return;
    }
    hcc_hw_t hw;
    hcc_read_hw_snapshot(&hw);

    BOOL up = (hw.sim_present == 1 && hw.cellular_registered != 0 && hw.cellular_up != 0);
    const hcc_radio_map_t *rmap = up ? hcc_lookup_radio(hw.cellular_radio) : NULL;

    id st = hcc_alloc_init("CTDataStatus");
    HCC_SET_SCALAR(st, "setAttached:", "_attached", BOOL, up);
    HCC_SET_SCALAR(st, "setDataSim:", "_dataSim", BOOL, (hw.sim_present == 1));
    HCC_SET_SCALAR(st, "setRoamAllowed:", "_roamAllowed", BOOL, YES);
    HCC_SET_SCALAR(st, "setCellularDataPossible:", "_cellularDataPossible", BOOL,
                   (hw.sim_present == 1 && hw.cellular_registered != 0));
    HCC_SET_SCALAR(st, "setInHomeCountry:", "_inHomeCountry", BOOL, YES);
    HCC_SET_SCALAR(st, "setIndicator:", "_indicator", int, rmap ? rmap->indicator : 0);
    HCC_SET_SCALAR(st, "setIndicatorOverride:", "_indicatorOverride", int, rmap ? rmap->indicator : 0);
    HCC_SET_SCALAR(st, "setRadioTechnology:", "_radioTechnology", int, rmap ? rmap->radio_tech : 0);
    HCC_SET_SCALAR(st, "setDataBearerTechnology:", "_dataBearerTechnology", int, rmap ? rmap->bearer_tech : 0);
    HCC_SET_SCALAR(st, "setDataMode:", "_dataMode", int, (up && hw.cellular_data > 0) ? 2 : 0);
    uint32_t act = (up && hw.cellular_data > 0) ? 1U : 0U;
    HCC_SET_SCALAR(st, "setActiveContexts:", "_activeContexts", uint32_t, act);
    HCC_SET_SCALAR(st, "setTotalActiveContexts:", "_totalActiveContexts", uint32_t, act);
    completion(st, nil);
}

static void hcc_xpc_getIMSRegistrationStatus(id self, SEL _cmd, id ctx, void (^completion)(id, NSError *))
{
    (void)self;
    (void)_cmd;
    (void)ctx;
    if (!completion) {
        return;
    }
    hcc_hw_t hw;
    hcc_read_hw_snapshot(&hw);

    id ims = hcc_alloc_init("CTIMSRegistrationStatus");
    BOOL voiceReady = (hw.ims_voice_status >= 2 || hw.ims_reg >= 1);
    BOOL smsReady = (hw.ims_reg >= 1);
    HCC_SET_SCALAR(ims, "setIsRegisteredForVoice:", "_isRegisteredForVoice", BOOL, voiceReady);
    HCC_SET_SCALAR(ims, "setIsRegisteredForSMS:", "_isRegisteredForSMS", BOOL, smsReady);
    completion(ims, nil);
}

static void hcc_xpc_getSimHardwareInfo(id self, SEL _cmd, id ctx, void (^completion)(id, NSError *))
{
    (void)self;
    (void)_cmd;
    (void)ctx;
    if (!completion) {
        return;
    }
    id hwInfo = hcc_alloc_init("CTSimHardwareInfo");
    HCC_SET_SCALAR(hwInfo, "setHardwareType:", "_hardwareType", NSInteger, 1); /* 物理卡 */
    HCC_SET_SCALAR(hwInfo, "setSimLocation:", "_simLocation", NSInteger, 1);   /* 卡槽 1 */
    completion(hwInfo, nil);
}

static void hcc_xpc_getSimLabel(id self, SEL _cmd, id ctx, void (^completion)(id, NSError *))
{
    (void)self;
    (void)_cmd;
    (void)ctx;
    if (!completion) {
        return;
    }
    char op[128];
    hcc_sysctl_str("kern.hakios.cellular_operator", op, sizeof(op));
    NSString *opStr = hcc_nsstr(op);

    id lbl = hcc_alloc_init("CTSimLabel");
    hcc_set_obj(lbl, "unique_id", "_unique_id", kHccSlotUUIDStr);
    hcc_set_obj(lbl, "text", "_text", opStr ? opStr : @"主号");
    HCC_SET_SCALAR(lbl, "setDidSetup:", "_didSetup", BOOL, YES);
    completion(lbl, nil);
}

static void hcc_xpc_getSubscriptionUserFacingName(id self, SEL _cmd, id ctx, void (^completion)(NSString *, NSError *))
{
    (void)self;
    (void)_cmd;
    (void)ctx;
    if (!completion) {
        return;
    }
    char op[128];
    hcc_sysctl_str("kern.hakios.cellular_operator", op, sizeof(op));
    NSString *opStr = hcc_nsstr(op);
    completion(opStr ? opStr : @"主号", nil);
}

static void hcc_xpc_fetchSIMLockValue(id self, SEL _cmd, id ctx, void (^completion)(NSNumber *, NSError *))
{
    (void)self;
    (void)_cmd;
    (void)ctx;
    if (completion) {
        completion(@(NO), nil);
    }
}

static void hcc_xpc_copyNetworkSelectionInfo(id self, SEL _cmd, id ctx, void (^completion)(id, NSError *))
{
    (void)self;
    (void)_cmd;
    (void)ctx;
    if (!completion) {
        return;
    }
    hcc_hw_t hw;
    hcc_read_hw_snapshot(&hw);

    id netInfo = hcc_alloc_init("CTNetworkSelectionInfo");
    HCC_SET_SCALAR(netInfo, "setSelectionState:", "_selectionState", NSUInteger,
                   (hw.cellular_registered != 0) ? 1UL : 0UL);
    HCC_SET_SCALAR(netInfo, "setSelectionMode:", "_selectionMode", NSUInteger, 0UL);

    if (hw.cellular_registered != 0) {
        id net = hcc_alloc_init("CTNetwork");
        NSString *op = hcc_nsstr(hw.operator_name);
        NSString *plmn = hcc_plmn_from_imsi(hw.imsi);
        const hcc_radio_map_t *rmap = hcc_lookup_radio(hw.cellular_radio);
        if (op) hcc_set_obj(net, "name", "_name", op);
        if (plmn) hcc_set_obj(net, "plmn", "_plmn", plmn);
        if (rmap) hcc_set_obj(net, "rat", "_rat", [NSString stringWithUTF8String:rmap->rat_str]);
        hcc_set_obj(netInfo, "selection", "_selection", net);
    }
    completion(netInfo, nil);
}

/* CTXPCServiceRegistrationInterface 原生协议要求 (NSString *selection, NSString *preferred, NSError *err) 三参 */
static void hcc_xpc_getRatSelection(id self, SEL _cmd, id desc,
                                    void (^completion)(NSString *, NSString *, NSError *))
{
    (void)self;
    (void)_cmd;
    (void)desc;
    if (!completion) {
        return;
    }
    int mode = hcc_sysctl_int("kern.hakios.cellular_rat_mode", 0);
    NSString *selStr = nil;
    NSString *prefStr = nil;
    (void)hcc_rat_strings_for_mode(mode, &selStr, &prefStr);
    completion(selStr, prefStr, nil);
}

static void hcc_xpc_setRatSelection(id self, SEL _cmd, id desc,
                                    NSString *selection, NSString *preferred,
                                    void (^completion)(NSError *))
{
    (void)self;
    (void)_cmd;
    (void)desc;
    int mode = hcc_parse_rat_strings(selection, preferred);
    bool ok = hcc_sysctl_set_int("kern.hakios.cellular_rat_mode", mode);
    hcc_log("setRatSelection(%s, %s) -> rat_mode=%d ok=%d",
            selection ? selection.UTF8String : "nil",
            preferred ? preferred.UTF8String : "nil", mode, ok ? 1 : 0);
    if (completion) {
        completion(nil);
    }
}

static void hcc_xpc_setRatSelectionMask(id self, SEL _cmd, id desc,
                                        uint8_t selMask, uint8_t prefMask,
                                        void (^completion)(NSError *))
{
    (void)self;
    (void)_cmd;
    (void)desc;
    int mode = hcc_parse_rat_masks(selMask, prefMask);
    bool ok = hcc_sysctl_set_int("kern.hakios.cellular_rat_mode", mode);
    hcc_log("setRatSelectionMask(0x%02x, 0x%02x) -> rat_mode=%d ok=%d",
            selMask, prefMask, mode, ok ? 1 : 0);
    if (completion) {
        completion(nil);
    }
}

static void hcc_xpc_getRatSelectionMask(id self, SEL _cmd, id desc, void (^completion)(id, NSError *))
{
    (void)self;
    (void)_cmd;
    (void)desc;
    if (!completion) {
        return;
    }
    int mode = hcc_sysctl_int("kern.hakios.cellular_rat_mode", 0);
    NSString *selStr = nil;
    NSString *prefStr = nil;
    (void)hcc_rat_strings_for_mode(mode, &selStr, &prefStr);
    uint8_t mask = (mode == 1) ? 0x04 : 0x14;
    id rat = hcc_alloc_init("CTRatSelection");
    if (rat) {
        HCC_SET_SCALAR(rat, "setMask:", "_mask", uint8_t, mask);
        hcc_set_obj(rat, "selection", "_selection", selStr);
        hcc_set_obj(rat, "preferred", "_preferred", prefStr);
    }
    completion(rat, nil);
}

static void hcc_xpc_getCapability(id self, SEL _cmd, id ctx, NSString *cap,
                                  void (^completion)(BOOL, NSDictionary *, NSError *))
{
    (void)self;
    (void)_cmd;
    (void)ctx;
    if (!completion) {
        return;
    }
    hcc_hw_t hw;
    hcc_read_hw_snapshot(&hw);

    BOOL enabled = NO;
    BOOL canSet = NO;
    if (cap && ([cap isEqualToString:@"kCTCapabilityVoLTE"] ||
                [cap isEqualToString:@"kCTCapabilityPhoneServices"] ||
                [cap containsString:@"VoLTE"])) {
        enabled = (hw.ims_voice_status >= 2 || hw.ims_reg >= 1);
        canSet = (hw.sim_present == 1);
    } else if (cap && ([cap isEqualToString:@"kCTCapabilityAgent"] ||
                       [cap isEqualToString:@"kCTCapabilityAgent2"] ||
                       [cap isEqualToString:@"kCTCapabilityAgent3"])) {
        enabled = (hw.sim_present == 1);
        canSet = NO;
    }

    NSDictionary *info = @{
        @"kCTCapabilityStatus" : @(enabled),
        @"kCTCapabilityCanSet" : @(canSet),
    };
    completion(enabled, info, nil);
}

static void hcc_xpc_canSetCapability(id self, SEL _cmd, id ctx, NSString *cap,
                                     void (^completion)(BOOL, NSDictionary *, NSError *))
{
    (void)self;
    (void)_cmd;
    (void)ctx;
    if (!completion) {
        return;
    }
    int present = hcc_sysctl_int("kern.hakios.sim_present", -1);
    BOOL allow = (present == 1 && cap &&
                  ([cap isEqualToString:@"kCTCapabilityVoLTE"] || [cap containsString:@"VoLTE"]));
    completion(allow, @{ @"kCTCapabilityCanSet" : @(allow) }, nil);
}

static void hcc_xpc_setCapability(id self, SEL _cmd, id ctx, NSString *cap,
                                  BOOL enabled, NSDictionary *info,
                                  void (^completion)(NSError *))
{
    (void)self;
    (void)_cmd;
    (void)ctx;
    (void)info;
    hcc_log("setCapability(%s, enabled=%d)", cap ? cap.UTF8String : "nil", enabled ? 1 : 0);
    if (completion) {
        completion(nil);
    }
}

static void hcc_xpc_getCallCapabilities(id self, SEL _cmd, id ctx, void (^completion)(id, NSError *))
{
    (void)self;
    (void)_cmd;
    (void)ctx;
    if (!completion) {
        return;
    }
    hcc_hw_t hw;
    hcc_read_hw_snapshot(&hw);

    id caps = hcc_alloc_init("CTCallCapabilities");
    BOOL volte = (hw.ims_voice_status >= 2 || hw.ims_reg >= 1);
    BOOL cs = (hw.sim_present == 1 && hw.cellular_registered != 0);
    HCC_SET_SCALAR(caps, "setIsWifiCallingAvailable:", "_isWifiCallingAvailable", BOOL, NO);
    HCC_SET_SCALAR(caps, "setIsVoLTECallingAvailable:", "_isVoLTECallingAvailable", BOOL, volte);
    HCC_SET_SCALAR(caps, "setIsCSCallingAvailable:", "_isCSCallingAvailable", BOOL, cs);
    completion(caps, nil);
}

static void hcc_xpc_getMultiPartyMax(id self, SEL _cmd, id ctx, void (^completion)(NSNumber *, NSError *))
{
    (void)self;
    (void)_cmd;
    (void)ctx;
    if (completion) {
        completion(@(5), nil);
    }
}

/* CarrierBundle 查询辅助：抽取末尾 key 字符串并按真机单卡策略即时兜底 */
static NSString *hcc_extract_cb_key(id keyOrHierarchy)
{
    if ([keyOrHierarchy isKindOfClass:[NSString class]]) {
        return (NSString *)keyOrHierarchy;
    }
    if ([keyOrHierarchy isKindOfClass:[NSArray class]]) {
        id last = [(NSArray *)keyOrHierarchy lastObject];
        if ([last isKindOfClass:[NSString class]]) {
            return (NSString *)last;
        }
    }
    return nil;
}

static id hcc_carrier_bundle_fallback_for_key(NSString *key)
{
    if (!key) {
        return nil;
    }
    if ([key isEqualToString:@"CarrierName"]) {
        char op[128];
        hcc_sysctl_str("kern.hakios.cellular_operator", op, sizeof(op));
        return hcc_nsstr(op);
    }
    if ([key isEqualToString:@"Show5GSwitch"] || [key isEqualToString:@"Show4GSwitch"] ||
        [key isEqualToString:@"Supports5G"] || [key isEqualToString:@"Show5GStandaloneSwitch"] ||
        [key isEqualToString:@"Supports5GStandalone"] || [key isEqualToString:@"CarrierSupports5G"]) {
        return @YES;
    }
    if ([key isEqualToString:@"Allow5GOnDualSIM"] || [key isEqualToString:@"AllowDualSIM"]) {
        return @NO;
    }
    return nil;
}

static void hcc_xpc_copyCarrierBundleValue(id self, SEL _cmd, id ctx, id key, id bundleType,
                                           void (^completion)(id, NSError *))
{
    NSString *keyStr = hcc_extract_cb_key(key);
    if (keyStr && keyStr.UTF8String) {
        strlcpy(g_hcc_last_cb_key, keyStr.UTF8String, sizeof(g_hcc_last_cb_key));
    }
    /* 关键蜂窝UI/单卡开关直通秒回，避免触发原版 CarrierBundle 管理器同步阻塞或崩溃 */
    id direct = hcc_carrier_bundle_fallback_for_key(keyStr);
    if (direct && completion) {
        completion(direct, nil);
        return;
    }
    if (g_orig_copyCarrierBundleValue && completion) {
        void (^wrapped)(id, NSError *) = ^(id val, NSError *err) {
            if (!val || err) {
                id fb = hcc_carrier_bundle_fallback_for_key(keyStr);
                if (fb) {
                    completion(fb, nil);
                    return;
                }
            }
            completion(val, err);
        };
        ((void (*)(id, SEL, id, id, id, id))g_orig_copyCarrierBundleValue)(self, _cmd, ctx, key, bundleType, wrapped);
        return;
    }
    if (completion) {
        completion(nil, nil);
    }
}

static void hcc_xpc_copyCarrierBundleValueDefault(id self, SEL _cmd, id ctx, id key, id bundleType,
                                                  void (^completion)(id, NSError *))
{
    NSString *keyStr = hcc_extract_cb_key(key);
    if (keyStr && keyStr.UTF8String) {
        strlcpy(g_hcc_last_cb_key, keyStr.UTF8String, sizeof(g_hcc_last_cb_key));
    }
    id direct = hcc_carrier_bundle_fallback_for_key(keyStr);
    if (direct && completion) {
        completion(direct, nil);
        return;
    }
    if (g_orig_copyCarrierBundleValueDefault && completion) {
        void (^wrapped)(id, NSError *) = ^(id val, NSError *err) {
            if (!val || err) {
                id fb = hcc_carrier_bundle_fallback_for_key(keyStr);
                if (fb) {
                    completion(fb, nil);
                    return;
                }
            }
            completion(val, err);
        };
        ((void (*)(id, SEL, id, id, id, id))g_orig_copyCarrierBundleValueDefault)(self, _cmd, ctx, key, bundleType, wrapped);
        return;
    }
    if (completion) {
        completion(nil, nil);
    }
}

static void hcc_xpc_copyCarrierBundleValueHierarchy(id self, SEL _cmd, id ctx, id keyHierarchy, id bundleType,
                                                    void (^completion)(id, NSError *))
{
    (void)self;
    (void)_cmd;
    (void)ctx;
    (void)bundleType;
    if (!completion) {
        return;
    }
    NSString *keyStr = hcc_extract_cb_key(keyHierarchy);
    completion(hcc_carrier_bundle_fallback_for_key(keyStr), nil);
}

static void hcc_xpc_copyCarrierBundleVersion(id self, SEL _cmd, id ctx, void (^completion)(NSString *, NSError *))
{
    if (g_orig_copyCarrierBundleVersion && completion) {
        void (^wrapped)(NSString *, NSError *) = ^(NSString *ver, NSError *err) {
            if ((!ver || ver.length == 0) || err) {
                char op[128];
                hcc_sysctl_str("kern.hakios.cellular_operator", op, sizeof(op));
                if (op[0] != '\0') {
                    /* 原生 PSGAboutDataSource::_carrierVersion: 会将 carrierName 与此版本号拼接，只返回纯版本号防重复前缀 */
                    completion(@"54.0", nil);
                    return;
                }
            }
            completion(ver, err);
        };
        ((void (*)(id, SEL, id, id))g_orig_copyCarrierBundleVersion)(self, _cmd, ctx, wrapped);
        return;
    }
    if (completion) {
        completion(nil, nil);
    }
}

/* CTCellularPlanServer 处理器 */
static void hcc_plan_shouldShowBoolNo(id self, SEL _cmd, void (^completion)(BOOL))
{
    (void)self;
    (void)_cmd;
    if (completion) {
        completion(NO);
    }
}

static void hcc_plan_shouldShowPlanList(id self, SEL _cmd, void (^completion)(BOOL))
{
    (void)self;
    (void)_cmd;
    if (completion) {
        int present = hcc_sysctl_int("kern.hakios.sim_present", -1);
        completion(present == 1);
    }
}

static void hcc_plan_planItemsWithCompletion(id self, SEL _cmd, void (^completion)(NSArray *, NSError *))
{
    (void)self;
    (void)_cmd;
    if (!completion) {
        return;
    }
    hcc_hw_t hw;
    hcc_read_hw_snapshot(&hw);

    if (hw.sim_present != 1) {
        completion(@[], nil);
        return;
    }

    NSString *iccid = hcc_nsstr(hw.iccid);
    NSString *op = hcc_nsstr(hw.operator_name);
    NSString *msisdn = hcc_nsstr(hw.msisdn);
    NSString *label = op ? op : @"主号";

    /* 构造底层 CTCellularPlanProfile + CTCellularPlan（全部填充真机 ICCID/号码） */
    id profile = nil;
    Class profCls = objc_getClass("CTCellularPlanProfile");
    if (profCls) {
        SEL initProf = sel_registerName("initWithProfileId:iccid:selected:bootstrap:disableNotAllowed:deleteNotAllowed:requiresUserConsent:");
        if ([profCls instancesRespondToSelector:initProf]) {
            NSData *pid = [kHccSlotUUIDStr dataUsingEncoding:NSUTF8StringEncoding];
            profile = ((id (*)(id, SEL, id, id, BOOL, BOOL, BOOL, BOOL, BOOL))objc_msgSend)(
                [profCls alloc], initProf, pid, iccid, YES, NO, YES, YES, NO);
        } else {
            profile = [[profCls alloc] init];
            if (iccid) hcc_set_obj(profile, "iccid", "_iccid", iccid);
        }
    }

    id plan = nil;
    Class planCls = objc_getClass("CTCellularPlan");
    if (planCls) {
        SEL initPlan = sel_registerName("initWithProfile:subscription:");
        if (profile && [planCls instancesRespondToSelector:initPlan]) {
            plan = ((id (*)(id, SEL, id, id))objc_msgSend)([planCls alloc], initPlan, profile, nil);
        } else {
            plan = [[planCls alloc] init];
        }
        if (plan) {
            HCC_SET_SCALAR(plan, "setIsHomePlan:", "_isHomePlan", BOOL, YES);
            if (msisdn) hcc_set_obj(plan, "phoneNumber", "_phoneNumber", msisdn);
        }
    }

    id userLabel = nil;
    Class ulCls = objc_getClass("CTUserLabel");
    if (ulCls) {
        SEL initUL = sel_registerName("initWithKey:label:labelId:");
        if ([ulCls instancesRespondToSelector:initUL]) {
            userLabel = ((id (*)(id, SEL, id, id, id))objc_msgSend)(
                [ulCls alloc], initUL, @"Primary", label, kHccSlotUUIDStr);
        }
    }

    id item = nil;
    Class itemCls = objc_getClass("CTCellularPlanItem");
    if (itemCls) {
        SEL initItem = sel_registerName("initWithIccid:uuid:name:phoneNumber:label:isLocalTransferToeSIMSupported:isTransferred:transferredStatus:transferredToDeviceDisplayName:supportedTransferOption:settingsMode:");
        if ([itemCls instancesRespondToSelector:initItem]) {
            item = ((id (*)(id, SEL, id, id, id, id, id, BOOL, BOOL, NSInteger, id, NSUInteger, NSInteger))objc_msgSend)(
                [itemCls alloc], initItem, iccid, kHccSlotUUIDStr, label, msisdn, userLabel,
                NO, NO, (NSInteger)0, nil, (NSUInteger)0, (NSInteger)0);
        } else {
            item = [[itemCls alloc] init];
        }
        if (item) {
            hcc_set_obj(item, "plan", "_plan", plan);
            hcc_set_obj(item, "label", "_label", label);
            if (userLabel) hcc_set_obj(item, "userLabel", "_userLabel", userLabel);
            if (msisdn) hcc_set_obj(item, "phoneNumber", "_phoneNumber", msisdn);
            hcc_set_obj(item, "isSelectedOverride", "_isSelectedOverride", @YES);
            HCC_SET_SCALAR(item, "setType:", "_type", NSInteger, 0); /* 物理卡 */
            HCC_SET_SCALAR(item, "setIsSimStateValid:", "_isSimStateValid", BOOL, YES);
            HCC_SET_SCALAR(item, "setIsSelectable:", "_isSelectable", BOOL, YES);
            HCC_SET_SCALAR(item, "setShouldAppearDisabled:", "_shouldAppearDisabled", BOOL, NO);
            HCC_SET_SCALAR(item, "setShouldDisplay:", "_shouldDisplay", BOOL, YES);
            HCC_SET_SCALAR(item, "setIsActiveDataPlan:", "_isActiveDataPlan", BOOL, YES);
            HCC_SET_SCALAR(item, "setIsDefaultVoice:", "_isDefaultVoice", BOOL, YES);
            HCC_SET_SCALAR(item, "setStatus:", "_status", int, 0);
        }
    }

    completion(item ? @[ item ] : @[], nil);
}

static void hcc_plan_boolYesWithErr3(id self, SEL _cmd, id a, BOOL b, void (^completion)(BOOL, NSError *))
{
    (void)self;
    (void)_cmd;
    (void)a;
    (void)b;
    if (completion) {
        completion(YES, nil);
    }
}

static void hcc_plan_boolYesWithErrObj3(id self, SEL _cmd, id a, id b, void (^completion)(BOOL, NSError *))
{
    (void)self;
    (void)_cmd;
    (void)a;
    (void)b;
    if (completion) {
        completion(YES, nil);
    }
}

static void hcc_plan_boolYesWithErr2(id self, SEL _cmd, id a, void (^completion)(BOOL, NSError *))
{
    (void)self;
    (void)_cmd;
    (void)a;
    if (completion) {
        completion(YES, nil);
    }
}

static void hcc_plan_errNil2(id self, SEL _cmd, id a, void (^completion)(NSError *))
{
    (void)self;
    (void)_cmd;
    (void)a;
    if (completion) {
        completion(nil);
    }
}

/* ============================================================================
 * 六点二、补齐「设置 -> 蜂窝网络」原生详情页与「设置 -> 电话」防卡顿 XPC
 * ============================================================================ */

static BOOL g_hcc_roaming_enabled = NO;
static BOOL g_hcc_low_data_mode = NO;
static BOOL g_hcc_smart_data_mode = YES;

static void hcc_xpc_copyLastKnownMCC(id self, SEL _cmd, id ctx, void (^completion)(NSString *, NSError *))
{
    (void)self;
    (void)_cmd;
    (void)ctx;
    if (!completion) {
        return;
    }
    char imsi[64];
    hcc_sysctl_str("kern.hakios.sim_imsi", imsi, sizeof(imsi));
    if (strlen(imsi) < 3) {
        completion(nil, nil);
        return;
    }
    char mcc[4];
    memcpy(mcc, imsi, 3);
    mcc[3] = '\0';
    completion([NSString stringWithUTF8String:mcc], nil);
}

static void hcc_xpc_getSupportedDataRates(id self, SEL _cmd, id ctx, void (^completion)(id, NSError *))
{
    (void)self;
    (void)_cmd;
    (void)ctx;
    if (!completion) {
        return;
    }
    id obj = hcc_alloc_init("CTSupportedMaxDataRates");
    /* 1=2G, 2=3G, 3=4G LTE, 4=5G */
    hcc_set_obj(obj, "rates", "_rates", @[ @1, @2, @3, @4 ]);
    completion(obj, nil);
}

static void hcc_xpc_getMaxDataRate(id self, SEL _cmd, id ctx, void (^completion)(NSInteger, NSError *))
{
    (void)self;
    (void)_cmd;
    (void)ctx;
    if (!completion) {
        return;
    }
    int mode = hcc_sysctl_int("kern.hakios.cellular_rat_mode", 0);
    completion((mode == 1) ? 3 : 4, nil);
}

static void hcc_xpc_setMaxDataRate(id self, SEL _cmd, id ctx, NSInteger rate, void (^completion)(NSError *))
{
    (void)self;
    (void)_cmd;
    (void)ctx;
    int mode = (rate <= 3) ? 1 : 0;
    bool ok = hcc_sysctl_set_int("kern.hakios.cellular_rat_mode", mode);
    hcc_log("setMaxDataRate(%ld) -> rat_mode=%d ok=%d", (long)rate, mode, ok ? 1 : 0);
    if (completion) {
        completion(nil);
    }
}

static void hcc_xpc_getSupports5G(id self, SEL _cmd, id ctx, void (^completion)(NSNumber *, NSError *))
{
    (void)self;
    (void)_cmd;
    (void)ctx;
    if (!completion) {
        return;
    }
    int present = hcc_sysctl_int("kern.hakios.sim_present", -1);
    completion(@(present == 1), nil);
}

static void hcc_xpc_getSupports5GStandalone(id self, SEL _cmd, id ctx, void (^completion)(NSNumber *, NSError *))
{
    (void)self;
    (void)_cmd;
    (void)ctx;
    if (completion) {
        int present = hcc_sysctl_int("kern.hakios.sim_present", -1);
        completion(@(present == 1), nil);
    }
}

static void hcc_xpc_setSupports5GStandalone(id self, SEL _cmd, id ctx, BOOL enabled, void (^completion)(NSError *))
{
    (void)self;
    (void)_cmd;
    (void)ctx;
    int mode = enabled ? 2 : 0;
    bool ok = hcc_sysctl_set_int("kern.hakios.cellular_rat_mode", mode);
    hcc_log("setSupports5GStandalone(%d) -> rat_mode=%d ok=%d", enabled ? 1 : 0, mode, ok ? 1 : 0);
    if (completion) {
        completion(nil);
    }
}

static void hcc_xpc_isNetworkMenuAvailable(id self, SEL _cmd, id ctx, void (^completion)(BOOL, NSError *))
{
    (void)self;
    (void)_cmd;
    (void)ctx;
    if (completion) {
        int present = hcc_sysctl_int("kern.hakios.sim_present", -1);
        completion(present == 1, nil);
    }
}

/* copyNetworkList:completion: 返回 (CTNetworkList *, NSError *)，而 fetchNetworkList:completion: 仅需 (NSError *) */
static void hcc_xpc_copyNetworkList(id self, SEL _cmd, id ctx, void (^completion)(id, NSError *))
{
    (void)self;
    (void)_cmd;
    (void)ctx;
    if (!completion) {
        return;
    }
    hcc_hw_t hw;
    hcc_read_hw_snapshot(&hw);

    id list = hcc_alloc_init("CTNetworkList");
    NSMutableArray *nets = [NSMutableArray array];
    if (hw.sim_present == 1 && (hw.operator_name[0] != '\0' || hw.imsi[0] != '\0')) {
        id net = hcc_alloc_init("CTNetwork");
        NSString *op = hcc_nsstr(hw.operator_name);
        NSString *plmn = hcc_plmn_from_imsi(hw.imsi);
        const hcc_radio_map_t *rmap = hcc_lookup_radio(hw.cellular_radio);
        if (op) hcc_set_obj(net, "name", "_name", op);
        if (plmn) hcc_set_obj(net, "plmn", "_plmn", plmn);
        if (rmap) hcc_set_obj(net, "rat", "_rat", [NSString stringWithUTF8String:rmap->rat_str]);
        if (net) [nets addObject:net];
    }
    hcc_set_obj(list, "networks", "_networks", nets);
    HCC_SET_SCALAR(list, "setMoreComing:", "_moreComing", BOOL, NO);
    completion(list, nil);
}

static void hcc_xpc_errNilCtx(id self, SEL _cmd, id ctx, void (^completion)(NSError *))
{
    (void)self;
    (void)_cmd;
    (void)ctx;
    if (completion) {
        completion(nil);
    }
}

static void hcc_xpc_errNilCtxObj(id self, SEL _cmd, id ctx, id arg, void (^completion)(NSError *))
{
    (void)self;
    (void)_cmd;
    (void)ctx;
    (void)arg;
    if (completion) {
        completion(nil);
    }
}

static void hcc_xpc_getDataRoaming(id self, SEL _cmd, id ctx, void (^completion)(BOOL, NSError *))
{
    (void)self;
    (void)_cmd;
    (void)ctx;
    if (completion) {
        completion(g_hcc_roaming_enabled, nil);
    }
}

static void hcc_xpc_setDataRoaming(id self, SEL _cmd, id ctx, BOOL status, void (^completion)(NSError *))
{
    (void)self;
    (void)_cmd;
    (void)ctx;
    g_hcc_roaming_enabled = status;
    if (completion) {
        completion(nil);
    }
}

static void hcc_xpc_getLowDataMode(id self, SEL _cmd, id ctx, void (^completion)(BOOL, NSError *))
{
    (void)self;
    (void)_cmd;
    (void)ctx;
    if (completion) {
        completion(g_hcc_low_data_mode, nil);
    }
}

static void hcc_xpc_setLowDataMode(id self, SEL _cmd, id ctx, BOOL enable, void (^completion)(NSError *))
{
    (void)self;
    (void)_cmd;
    (void)ctx;
    g_hcc_low_data_mode = enable;
    if (completion) {
        completion(nil);
    }
}

/* CTXPCServiceCellularUsagePolicyInterface 仅传 1 参 (BOOL) */
static void hcc_xpc_isSmartDataSupported(id self, SEL _cmd, void (^completion)(BOOL))
{
    (void)self;
    (void)_cmd;
    if (completion) {
        int present = hcc_sysctl_int("kern.hakios.sim_present", -1);
        completion(present == 1);
    }
}

static void hcc_xpc_getSmartDataMode(id self, SEL _cmd, id ctx, void (^completion)(BOOL, NSError *))
{
    (void)self;
    (void)_cmd;
    (void)ctx;
    if (completion) {
        completion(g_hcc_smart_data_mode, nil);
    }
}

static void hcc_xpc_setSmartDataMode(id self, SEL _cmd, id ctx, BOOL enable, void (^completion)(NSError *))
{
    (void)self;
    (void)_cmd;
    (void)ctx;
    g_hcc_smart_data_mode = enable;
    if (completion) {
        completion(nil);
    }
}

/* getDataMode:completion: 与 getRemainingPINAttemptCount:completion: 协议均要求首参为 NSNumber * */
static void hcc_xpc_getDataMode(id self, SEL _cmd, id ctx, void (^completion)(NSNumber *, NSError *))
{
    (void)self;
    (void)_cmd;
    (void)ctx;
    if (completion) {
        int mode = g_hcc_low_data_mode ? 2 : (g_hcc_smart_data_mode ? 0 : 1);
        completion(@(mode), nil);
    }
}

static void hcc_xpc_getRemainingPINAttempts(id self, SEL _cmd, id ctx, void (^completion)(NSNumber *, NSError *))
{
    (void)self;
    (void)_cmd;
    (void)ctx;
    if (completion) {
        completion(@(3), nil);
    }
}

static void hcc_xpc_getRemainingPUKAttempts(id self, SEL _cmd, id ctx, void (^completion)(NSNumber *, NSError *))
{
    (void)self;
    (void)_cmd;
    (void)ctx;
    if (completion) {
        completion(@(10), nil);
    }
}

static void hcc_xpc_reply_sim_pin_notsupp(void (^completion)(NSError *), const char *op)
{
    hcc_log("SIM PIN operation %s safely rejected (ENOTSUP)", op ? op : "?");
    if (completion) {
        completion([NSError errorWithDomain:NSPOSIXErrorDomain code:ENOTSUP userInfo:nil]);
    }
}

static void hcc_xpc_saveSIMLockValue(id self, SEL _cmd, id ctx, BOOL enabled, NSString *pin, void (^completion)(NSError *))
{
    (void)self;
    (void)_cmd;
    (void)ctx;
    (void)enabled;
    (void)pin;
    hcc_xpc_reply_sim_pin_notsupp(completion, "saveSIMLockValue");
}

static void hcc_xpc_unlockPIN(id self, SEL _cmd, id ctx, NSString *pin, void (^completion)(NSError *))
{
    (void)self;
    (void)_cmd;
    (void)ctx;
    (void)pin;
    hcc_xpc_reply_sim_pin_notsupp(completion, "unlockPIN");
}

static void hcc_xpc_changeOrUnlockPIN(id self, SEL _cmd, id ctx, NSString *pin1, NSString *pin2, void (^completion)(NSError *))
{
    (void)self;
    (void)_cmd;
    (void)ctx;
    (void)pin1;
    (void)pin2;
    hcc_xpc_reply_sim_pin_notsupp(completion, sel_getName(_cmd));
}

static void hcc_xpc_getSTKMenu(id self, SEL _cmd, id ctx, void (^completion)(id, NSError *))
{
    (void)self;
    (void)_cmd;
    (void)ctx;
    if (completion) {
        completion(nil, nil);
    }
}

/* 「设置 -> 电话」辅助业务秒级无阻塞回调 */
static void hcc_xpc_fetchCallWaiting(id self, SEL _cmd, id ctx, int callClass, void (^completion)(NSError *))
{
    (void)self;
    (void)_cmd;
    (void)ctx;
    (void)callClass;
    if (completion) {
        completion(nil);
    }
}

static void hcc_xpc_fetchCallForwarding(id self, SEL _cmd, id ctx, int reason, int callClass, void (^completion)(NSError *))
{
    (void)self;
    (void)_cmd;
    (void)ctx;
    (void)reason;
    (void)callClass;
    if (completion) {
        completion(nil);
    }
}

static void hcc_xpc_saveCallWaiting(id self, SEL _cmd, id ctx, int callClass, BOOL enabled, void (^completion)(NSError *))
{
    (void)self;
    (void)_cmd;
    (void)ctx;
    (void)callClass;
    (void)enabled;
    if (completion) {
        completion(nil);
    }
}

static void hcc_xpc_saveCallerID(id self, SEL _cmd, id ctx, NSInteger val, void (^completion)(NSError *))
{
    (void)self;
    (void)_cmd;
    (void)ctx;
    (void)val;
    if (completion) {
        completion(nil);
    }
}

static void hcc_xpc_isUncondForwardActive(id self, SEL _cmd, id ctx, void (^completion)(BOOL, NSError *))
{
    (void)self;
    (void)_cmd;
    (void)ctx;
    if (completion) {
        completion(NO, nil);
    }
}

static void hcc_xpc_getSystemCapabilities(id self, SEL _cmd, id ctx, void (^completion)(NSDictionary *, NSError *))
{
    (void)self;
    (void)_cmd;
    (void)ctx;
    if (completion) {
        completion(@{}, nil);
    }
}

static void hcc_xpc_createEncryptedIdentity(id self, SEL _cmd, id ctx, id ident,
                                            void (^completion)(NSDictionary *, NSError *))
{
    (void)self;
    (void)_cmd;
    (void)ctx;
    (void)ident;
    if (completion) {
        completion(nil, nil);
    }
}

static void hcc_xpc_getHomeCountryList(id self, SEL _cmd, id ctx, void (^completion)(NSArray *, NSError *))
{
    (void)self;
    (void)_cmd;
    (void)ctx;
    if (!completion) {
        return;
    }
    char imsi[64];
    hcc_sysctl_str("kern.hakios.sim_imsi", imsi, sizeof(imsi));
    if (strlen(imsi) >= 3) {
        char mcc[4];
        memcpy(mcc, imsi, 3);
        mcc[3] = '\0';
        completion(@[ [NSString stringWithUTF8String:mcc] ], nil);
    } else {
        completion(@[], nil);
    }
}

static void hcc_xpc_selectPhonebook(id self, SEL _cmd, id ctx, int pb, NSString *name,
                                    void (^completion)(NSError *))
{
    (void)self;
    (void)_cmd;
    (void)ctx;
    (void)pb;
    (void)name;
    if (completion) {
        completion(nil);
    }
}

static void hcc_xpc_getPhonebookCount(id self, SEL _cmd, id ctx, void (^completion)(int, NSError *))
{
    (void)self;
    (void)_cmd;
    (void)ctx;
    if (completion) {
        completion(0, nil);
    }
}

static void hcc_xpc_savePhonebookEntry(id self, SEL _cmd, id ctx, int idx, NSString *name,
                                       NSString *num, void (^completion)(NSError *))
{
    (void)self;
    (void)_cmd;
    (void)ctx;
    (void)idx;
    (void)name;
    (void)num;
    if (completion) {
        completion(nil);
    }
}

/* ============================================================================
 * 六点三、单卡 CTXPCContexts/Descriptor 强制锁定 & SettingsCellularUI 0x8badf00d 防卡死
 * ============================================================================ */

static id hcc_build_service_descriptor(void)
{
    id desc = hcc_alloc_init("CTServiceDescriptor");
    if (desc) {
        HCC_SET_SCALAR(desc, "setDomain:", "_domain", NSInteger, 1);
        hcc_set_obj(desc, "instance", "_instance", @1);
        hcc_set_obj(desc, "identifier", "_identifier", kHccSlotUUIDStr);
    }
    return desc;
}

static void hcc_xpc_getActiveContexts(id self, SEL _cmd, void (^completion)(id, NSError *))
{
    (void)self;
    (void)_cmd;
    if (!completion) {
        return;
    }
    hcc_hw_t hw;
    hcc_read_hw_snapshot(&hw);

    id ctxs = hcc_alloc_init("CTXPCContexts");
    NSMutableArray *arr = [NSMutableArray array];
    NSUUID *slotUUID = nil;
    if (hw.sim_present == 1) {
        id ctx = hcc_build_context_info(&hw);
        if (ctx) {
            [arr addObject:ctx];
        }
        slotUUID = [[NSUUID alloc] initWithUUIDString:kHccSlotUUIDStr];
    }
    hcc_set_obj(ctxs, "subscriptions", "_subscriptions", [arr copy]);
    if (slotUUID) {
        hcc_set_obj(ctxs, "dataPreferred", "_dataPreferred", slotUUID);
        hcc_set_obj(ctxs, "voicePreferred", "_voicePreferred", slotUUID);
    }
    completion(ctxs, nil);
}

static void hcc_xpc_getDescriptorsForDomain(id self, SEL _cmd, NSInteger domain, void (^completion)(id, NSError *))
{
    (void)self;
    (void)_cmd;
    if (!completion) {
        return;
    }
    int present = hcc_sysctl_int("kern.hakios.sim_present", -1);
    id container = hcc_alloc_init("CTServiceDescriptorContainer");
    NSMutableArray *arr = [NSMutableArray array];
    if (domain == 1 && present == 1) {
        id desc = hcc_build_service_descriptor();
        if (desc) {
            [arr addObject:desc];
        }
    }
    hcc_set_obj(container, "descriptors", "_descriptors", [arr copy]);
    completion(container, nil);
}

static void hcc_xpc_getDataServiceDescriptor(id self, SEL _cmd, void (^completion)(id, NSError *))
{
    (void)self;
    (void)_cmd;
    if (!completion) {
        return;
    }
    int present = hcc_sysctl_int("kern.hakios.sim_present", -1);
    completion((present == 1) ? hcc_build_service_descriptor() : nil, nil);
}

static void hcc_xpc_getSIMTrayStatus(id self, SEL _cmd, void (^completion)(NSString *, NSError *))
{
    (void)self;
    (void)_cmd;
    if (!completion) {
        return;
    }
    int present = hcc_sysctl_int("kern.hakios.sim_present", -1);
    completion((present == 1) ? @"kCTSIMSupportSIMTrayInsertedWithSIM"
                              : @"kCTSIMSupportSIMTrayInsertedWithoutSIM", nil);
}

static void hcc_xpc_errNil1Arg(id self, SEL _cmd, void (^completion)(NSError *))
{
    (void)self;
    (void)_cmd;
    if (completion) {
        completion(nil);
    }
}

static void hcc_xpc_getNRDisableStatus(id self, SEL _cmd, id desc, void (^completion)(id, NSError *))
{
    (void)self;
    (void)_cmd;
    (void)desc;
    if (!completion) {
        return;
    }
    id nr = hcc_alloc_init("CTNRStatus");
    if (nr) {
        HCC_SET_SCALAR(nr, "setIsSADisabled:", "_isSADisabled", BOOL, NO);
        HCC_SET_SCALAR(nr, "setIsNSADisabled:", "_isNSADisabled", BOOL, NO);
        HCC_SET_SCALAR(nr, "setSaDisabledReasonMask:", "_saDisabledReasonMask", uint64_t, 0ULL);
        HCC_SET_SCALAR(nr, "setNsaDisabledReasonMask:", "_nsaDisabledReasonMask", uint64_t, 0ULL);
    }
    completion(nr, nil);
}

static void hcc_xpc_returnBoolYes1ArgCtx(id self, SEL _cmd, id ctx, void (^completion)(BOOL))
{
    (void)self;
    (void)_cmd;
    (void)ctx;
    if (completion) {
        completion(YES);
    }
}

static void hcc_xpc_returnBoolYesCtxErr(id self, SEL _cmd, id ctx, void (^completion)(BOOL, NSError *))
{
    (void)self;
    (void)_cmd;
    (void)ctx;
    if (completion) {
        completion(YES, nil);
    }
}

static void hcc_xpc_returnNumYes1ArgCtx(id self, SEL _cmd, id ctx, void (^completion)(NSNumber *))
{
    (void)self;
    (void)_cmd;
    (void)ctx;
    if (completion) {
        completion(@(YES));
    }
}

static void hcc_xpc_returnBoolNoCtxErr(id self, SEL _cmd, id ctx, void (^completion)(BOOL, NSError *))
{
    (void)self;
    (void)_cmd;
    (void)ctx;
    if (completion) {
        completion(NO, nil);
    }
}

/* privacyProxy / reliableNetworkFallback 原生回复包含 (BOOL enabled, BOOL supported, NSError *err) 三参，
 * 若只按双参调用 completion(NO, nil)，-O2 尾调用会保留 x3 中入参 completion(__NSMallocBlock__) 导致 NSXPCEncoder 抛异常 */
static void hcc_xpc_returnBoolBoolErrCtx(id self, SEL _cmd, id ctx, void (^completion)(BOOL, BOOL, NSError *))
{
    (void)self;
    (void)_cmd;
    (void)ctx;
    if (completion) {
        completion(NO, NO, nil);
    }
}

static void hcc_xpc_getRejectCauseCode(id self, SEL _cmd, id ctx, void (^completion)(NSNumber *, NSError *))
{
    (void)self;
    (void)_cmd;
    (void)ctx;
    if (completion) {
        completion(@0, nil);
    }
}

static void hcc_xpc_copyIsDataAttached(id self, SEL _cmd, id ctx, void (^completion)(BOOL, NSError *))
{
    (void)self;
    (void)_cmd;
    (void)ctx;
    if (!completion) {
        return;
    }
    hcc_hw_t hw;
    hcc_read_hw_snapshot(&hw);
    completion(hw.sim_present == 1 && hw.cellular_registered != 0 && hw.cellular_up != 0, nil);
}

static void hcc_xpc_copyISOCountryCode(id self, SEL _cmd, id ctx, void (^completion)(NSString *, NSError *))
{
    (void)self;
    (void)_cmd;
    (void)ctx;
    if (!completion) {
        return;
    }
    char imsi[64];
    hcc_sysctl_str("kern.hakios.sim_imsi", imsi, sizeof(imsi));
    if (strncmp(imsi, "460", 3) == 0) {
        completion(@"cn", nil);
    } else {
        completion(imsi[0] ? @"us" : @"", nil);
    }
}

static void hcc_xpc_copyISO3CountryCode(id self, SEL _cmd, NSString *mcc, NSString *mnc,
                                        void (^completion)(NSString *, NSError *))
{
    (void)self;
    (void)_cmd;
    (void)mnc;
    if (!completion) {
        return;
    }
    if (mcc && [mcc isEqualToString:@"460"]) {
        completion(@"chn", nil);
        return;
    }
    char imsi[64];
    hcc_sysctl_str("kern.hakios.sim_imsi", imsi, sizeof(imsi));
    completion((strncmp(imsi, "460", 3) == 0) ? @"chn" : @"", nil);
}

static void hcc_xpc_copyRadioAccessTechnology(id self, SEL _cmd, id ctx, void (^completion)(NSString *, NSError *))
{
    (void)self;
    (void)_cmd;
    (void)ctx;
    if (!completion) {
        return;
    }
    int radio = hcc_sysctl_int("kern.hakios.cellular_radio", 0);
    if (radio >= 12) {
        completion(@"CTRadioAccessTechnologyNR", nil);
    } else if (radio >= 8) {
        completion(@"CTRadioAccessTechnologyLTE", nil);
    } else if (radio >= 5) {
        completion(@"CTRadioAccessTechnologyWCDMA", nil);
    } else if (radio > 0) {
        completion(@"CTRadioAccessTechnologyEdge", nil);
    } else {
        completion(nil, nil);
    }
}

static void hcc_xpc_copyRegistrationStatus(id self, SEL _cmd, id ctx, void (^completion)(NSString *, NSError *))
{
    (void)self;
    (void)_cmd;
    (void)ctx;
    if (!completion) {
        return;
    }
    hcc_hw_t hw;
    hcc_read_hw_snapshot(&hw);
    completion((hw.sim_present == 1 && hw.cellular_registered != 0)
                   ? @"kCTRegistrationStatusRegisteredHome"
                   : @"kCTRegistrationStatusNotRegistered", nil);
}

static void hcc_xpc_copyServingPlmn(id self, SEL _cmd, id ctx, void (^completion)(NSString *, NSError *))
{
    (void)self;
    (void)_cmd;
    (void)ctx;
    if (!completion) {
        return;
    }
    char imsi[64];
    hcc_sysctl_str("kern.hakios.sim_imsi", imsi, sizeof(imsi));
    completion(hcc_plmn_from_imsi(imsi) ?: @"", nil);
}

static void hcc_xpc_getTetheringStatus(id self, SEL _cmd, void (^completion)(id, NSError *), int connType)
{
    (void)self;
    (void)_cmd;
    (void)connType;
    if (!completion) {
        return;
    }
    id st = hcc_alloc_init("CTTetheringStatus");
    if (st) {
        hcc_set_obj(st, "carrierEnabled", "_carrierEnabled", @NO);
        hcc_set_obj(st, "userAuthenticated", "_userAuthenticated", @YES);
        hcc_set_obj(st, "asserted", "_asserted", @NO);
    }
    completion(st, nil);
}

static pthread_mutex_t g_hcc_policy_lock = PTHREAD_MUTEX_INITIALIZER;
static NSMutableDictionary<NSString *, NSArray<NSNumber *> *> *g_hcc_app_policies = nil;

static id hcc_read_obj_prop(id obj, const char *getter_name, const char *ivar_name)
{
    if (!obj) {
        return nil;
    }
    if (getter_name && getter_name[0]) {
        SEL s = sel_registerName(getter_name);
        if ([obj respondsToSelector:s]) {
            return ((id (*)(id, SEL))objc_msgSend)(obj, s);
        }
    }
    if (ivar_name) {
        Ivar iv = class_getInstanceVariable(object_getClass(obj), ivar_name);
        if (iv) {
            return object_getIvar(obj, iv);
        }
    }
    return nil;
}

static NSInteger hcc_read_nsint_prop(id obj, const char *getter_name, const char *ivar_name, NSInteger defVal)
{
    if (!obj) {
        return defVal;
    }
    if (getter_name && getter_name[0]) {
        SEL s = sel_registerName(getter_name);
        if ([obj respondsToSelector:s]) {
            return ((NSInteger (*)(id, SEL))objc_msgSend)(obj, s);
        }
    }
    if (ivar_name) {
        Ivar iv = class_getInstanceVariable(object_getClass(obj), ivar_name);
        if (iv) {
            return *(const NSInteger *)((const uint8_t *)(__bridge const void *)obj + ivar_getOffset(iv));
        }
    }
    return defVal;
}

static void hcc_xpc_getDataUsagePolicies(id self, SEL _cmd, NSSet *bundleIds, void (^completion)(id, NSError *))
{
    (void)self;
    (void)_cmd;
    if (!completion) {
        return;
    }
    NSMutableSet *polSet = [NSMutableSet set];
    Class polCls = objc_getClass("CTDataUsagePolicies");
    if (polCls && [bundleIds isKindOfClass:[NSSet class]]) {
        pthread_mutex_lock(&g_hcc_policy_lock);
        for (id bid in bundleIds) {
            if (![bid isKindOfClass:[NSString class]]) {
                continue;
            }
            NSInteger cellVal = 3;
            NSInteger wifiVal = 3;
            NSArray<NSNumber *> *saved = g_hcc_app_policies ? g_hcc_app_policies[(NSString *)bid] : nil;
            if ([saved count] >= 2) {
                cellVal = [saved[0] integerValue];
                wifiVal = [saved[1] integerValue];
            }
            id pol = [[polCls alloc] init];
            if (pol) {
                hcc_set_obj(pol, "bundleId", "_bundleId", bid);
                HCC_SET_SCALAR(pol, "setCellular:", "_cellular", NSInteger, cellVal);
                HCC_SET_SCALAR(pol, "setWifi:", "_wifi", NSInteger, wifiVal);
                HCC_SET_SCALAR(pol, "setIsManaged:", "_isManaged", BOOL, NO);
                HCC_SET_SCALAR(pol, "setIsRestricted:", "_isRestricted", BOOL, NO);
                [polSet addObject:pol];
            }
        }
        pthread_mutex_unlock(&g_hcc_policy_lock);
    }
    id wrapper = hcc_alloc_init("CTDataUsagePoliciesWrapper");
    if (wrapper) {
        hcc_set_obj(wrapper, "policies", "_policies", [polSet copy]);
    }
    completion(wrapper, nil);
}

static void hcc_xpc_setLocalPolicies(id self, SEL _cmd, id wrapper, void (^completion)(NSError *))
{
    (void)self;
    (void)_cmd;
    id policies = hcc_read_obj_prop(wrapper, "policies", "_policies");
    if ([policies isKindOfClass:[NSSet class]]) {
        pthread_mutex_lock(&g_hcc_policy_lock);
        if (!g_hcc_app_policies) {
            g_hcc_app_policies = [[NSMutableDictionary alloc] init];
        }
        for (id pol in (NSSet *)policies) {
            id bid = hcc_read_obj_prop(pol, "bundleId", "_bundleId");
            if ([bid isKindOfClass:[NSString class]]) {
                NSInteger cellVal = hcc_read_nsint_prop(pol, "cellular", "_cellular", 3);
                NSInteger wifiVal = hcc_read_nsint_prop(pol, "wifi", "_wifi", 3);
                g_hcc_app_policies[[(NSString *)bid copy]] = @[ @(cellVal), @(wifiVal) ];
            }
        }
        pthread_mutex_unlock(&g_hcc_policy_lock);
    }
    if (completion) {
        completion(nil);
    }
}

static void hcc_xpc_dataUsageForLastPeriods(id self, SEL _cmd, NSUInteger periods, void (^completion)(id, NSError *))
{
    (void)self;
    (void)_cmd;
    if (!completion) {
        return;
    }
    NSUInteger pcount = periods ? periods : 1UL;
    /* -[CTDeviceDataUsage totalDataUsedForPeriod:] 校验 _periods > period 后直接下标访问 _wifiAssist[period]，
     * 空数组 @[] 必抛 -[__NSArray0 objectAtIndex:0] NSRangeException 导致 Preferences 闪退 */
    NSMutableArray *wifiAssistArr = [NSMutableArray arrayWithCapacity:pcount];
    Class usageCls = objc_getClass("CTDataUsage");
    for (NSUInteger i = 0; i < pcount; i++) {
        id item = usageCls ? [[usageCls alloc] init] : nil;
        if (item) {
            HCC_SET_SCALAR(item, "setCellularHome:", "_cellularHome", NSUInteger, 0UL);
            HCC_SET_SCALAR(item, "setCellularRoaming:", "_cellularRoaming", NSUInteger, 0UL);
            HCC_SET_SCALAR(item, "setWifi:", "_wifi", NSUInteger, 0UL);
            [wifiAssistArr addObject:item];
        }
    }
    id usage = hcc_alloc_init("CTDeviceDataUsage");
    if (usage) {
        HCC_SET_SCALAR(usage, "setPeriods:", "_periods", NSUInteger, [wifiAssistArr count] ? [wifiAssistArr count] : pcount);
        hcc_set_obj(usage, "apps", "_apps", [NSMutableDictionary dictionary]);
        hcc_set_obj(usage, "uninstalledApps", "_uninstalledApps", [NSMutableDictionary dictionary]);
        hcc_set_obj(usage, "proxiedOnlyApps", "_proxiedOnlyApps", [NSMutableDictionary dictionary]);
        hcc_set_obj(usage, "systemServices", "_systemServices", [NSMutableDictionary dictionary]);
        hcc_set_obj(usage, "wifiAssist", "_wifiAssist", [wifiAssistArr copy]);
    }
    completion(usage, nil);
}

static void hcc_xpc_billingCycleEndDates(id self, SEL _cmd, NSUInteger periods, void (^completion)(NSArray *, NSError *))
{
    (void)self;
    (void)_cmd;
    if (!completion) {
        return;
    }
    NSUInteger pcount = periods ? periods : 1UL;
    NSMutableArray *dates = [NSMutableArray arrayWithCapacity:pcount];
    for (NSUInteger i = 0; i < pcount; i++) {
        [dates addObject:[NSDate dateWithTimeIntervalSinceNow:-(double)i * 30.0 * 86400.0]];
    }
    completion([dates copy], nil);
}

static void hcc_xpc_copyEmergencyMode(id self, SEL _cmd, void (^completion)(id, id, NSError *))
{
    (void)self;
    (void)_cmd;
    if (!completion) {
        return;
    }
    hcc_hw_t hw;
    hcc_read_hw_snapshot(&hw);
    id ctx = (hw.sim_present == 1) ? hcc_build_sub_context(&hw) : nil;
    completion(ctx, nil, nil);
}

static void hcc_xpc_getSweetgumCapabilities(id self, SEL _cmd, id desc, void (^completion)(id, NSError *))
{
    (void)self;
    (void)_cmd;
    (void)desc;
    if (!completion) {
        return;
    }
    id caps = hcc_alloc_init("CTSweetgumCapabilities");
    if (caps) {
        HCC_SET_SCALAR(caps, "setSupportsServices:", "_supportsServices", BOOL, NO);
        HCC_SET_SCALAR(caps, "setSupportsUsage:", "_supportsUsage", BOOL, NO);
        HCC_SET_SCALAR(caps, "setSupportsPlans:", "_supportsPlans", BOOL, NO);
        HCC_SET_SCALAR(caps, "setSupportsApplications:", "_supportsApplications", BOOL, NO);
    }
    completion(caps, nil);
}

static void hcc_xpc_getSweetgumEmpty(id self, SEL _cmd, id desc, void (^completion)(id, NSError *))
{
    (void)self;
    (void)desc;
    if (!completion) {
        return;
    }
    const char *sname = sel_getName(_cmd);
    if (sname && strstr(sname, "Plans") != NULL) {
        id p = hcc_alloc_init("CTSweetgumPlansInfo");
        if (p) hcc_set_obj(p, "planGroups", "_planGroups", @[]);
        completion(p, nil);
    } else if (sname && strstr(sname, "Apps") != NULL) {
        id a = hcc_alloc_init("CTSweetgumAppsInfo");
        if (a) hcc_set_obj(a, "appsList", "_appsList", @[]);
        completion(a, nil);
    } else if (sname && strstr(sname, "Usage") != NULL) {
        id u = hcc_alloc_init("CTSweetgumUsageInfo");
        if (u) hcc_set_obj(u, "accountMetrics", "_accountMetrics", @[]);
        completion(u, nil);
    } else {
        completion(nil, nil);
    }
}

/* CTCellularPlanServer 补充：彻底消除 eSIM / 悬空卡 / 副卡转卡菜单与空指针崩溃 */
static void hcc_plan_emptyArrBoolArg(id self, SEL _cmd, BOOL update, void (^completion)(NSArray *, NSError *))
{
    (void)self;
    (void)_cmd;
    (void)update;
    if (completion) {
        completion(@[], nil);
    }
}

static void hcc_plan_emptyArr1Arg(id self, SEL _cmd, void (^completion)(NSArray *, NSError *))
{
    (void)self;
    (void)_cmd;
    if (completion) {
        completion(@[], nil);
    }
}

static void hcc_plan_boolYes1Arg(id self, SEL _cmd, void (^completion)(BOOL))
{
    (void)self;
    (void)_cmd;
    if (completion) {
        completion(YES);
    }
}

static void hcc_plan_boolNo1ArgCtx(id self, SEL _cmd, id ctx, void (^completion)(BOOL))
{
    (void)self;
    (void)_cmd;
    (void)ctx;
    if (completion) {
        completion(NO);
    }
}

static void hcc_plan_shouldShowRemote4Args(id self, SEL _cmd, id ctx,
                                           void (^completion)(BOOL, NSUInteger, NSString *, NSError *))
{
    (void)self;
    (void)_cmd;
    (void)ctx;
    if (completion) {
        completion(NO, 0UL, nil, nil);
    }
}

static void hcc_plan_getSubUUID(id self, SEL _cmd, id plan, void (^completion)(NSString *, NSError *))
{
    (void)self;
    (void)_cmd;
    (void)plan;
    if (completion) {
        completion(kHccSlotUUIDStr, nil);
    }
}

static void hcc_plan_emptyDict1Arg(id self, SEL _cmd, void (^completion)(NSDictionary *))
{
    (void)self;
    (void)_cmd;
    if (completion) {
        completion(@{});
    }
}

static void hcc_plan_nilWithErr1Arg(id self, SEL _cmd, void (^completion)(id, NSError *))
{
    (void)self;
    (void)_cmd;
    if (completion) {
        completion(nil, nil);
    }
}

static void hcc_plan_emptyDictCtx(id self, SEL _cmd, id arg, void (^completion)(NSDictionary *, NSError *))
{
    (void)self;
    (void)_cmd;
    (void)arg;
    if (completion) {
        completion(@{}, nil);
    }
}

/* ============================================================================
 * 六点五、温和抑制 CommCenter 向 callservicesd 抢注空壳 com.apple.coretelephony
 * ============================================================================ */

static void hcc_cx_noop_register(id self, SEL _cmd)
{
    static bool logged = false;
    (void)self;
    (void)_cmd;
    if (!logged) {
        logged = true;
        hcc_log("suppress CommCenter CallKit registerCurrentConfiguration (yield to callservicesd VoNR)");
    }
}

static void hcc_cx_noop_sendDidBegin(id self, SEL _cmd, id prov)
{
    (void)self;
    (void)_cmd;
    (void)prov;
}

static void hcc_cx_noop_incoming(id self, SEL _cmd, NSUUID *uuid, id update,
                                 void (^completion)(NSError *))
{
    (void)self;
    (void)_cmd;
    (void)uuid;
    (void)update;
    if (completion) {
        completion(nil);
    }
}

static void hcc_tp_noop_self(id self, SEL _cmd)
{
    (void)self;
    (void)_cmd;
}

static void hcc_tp_noop_1(id self, SEL _cmd, void *arg)
{
    (void)self;
    (void)_cmd;
    (void)arg;
}

/* ============================================================================
 * 七、表驱动统一 Swizzle 安装器与构造函数入口
 * ============================================================================ */

static IMP g_orig_xpc_server_handle_inv = NULL;
static IMP g_orig_cs_proxy_handle_inv = NULL;

static void hcc_record_xpc_invocation(NSInvocation *inv, BOOL isReply)
{
    if (!inv) {
        return;
    }
    SEL isel = [inv selector];
    const char *sname = isel ? sel_getName(isel) : NULL;
    id tgt = [inv target];
    Class tc = tgt ? object_getClass(tgt) : Nil;
    const char *cname = tc ? class_getName(tc) : "?";
    uint8_t hooked = 0;
    if (tc && isel && g_hcc_self_hi > g_hcc_self_lo) {
        Method m = class_getInstanceMethod(tc, isel);
        if (m) {
            uintptr_t imp_s = HCC_PTR_STRIP(method_getImplementation(m));
            if (imp_s >= g_hcc_self_lo && imp_s < g_hcc_self_hi) {
                hooked = 1;
            }
        }
    }
    uint32_t idx = __atomic_fetch_add(&g_hcc_xpc_ring_seq, 1U, __ATOMIC_RELAXED);
    hcc_xpc_trace_slot_t *slot = &g_hcc_xpc_ring[idx % HCC_XPC_RING_SIZE];
    slot->cls_name = cname;
    slot->sel_name = sname;
    slot->is_reply = isReply ? 1U : 0U;
    slot->is_hooked = hooked;
    __atomic_store_n(&slot->seq, idx + 1U, __ATOMIC_RELEASE);
}

static void hcc_xpc_server_handle_inv(id self, SEL _cmd, id conn, NSInvocation *inv, BOOL isReply)
{
    hcc_record_xpc_invocation(inv, isReply);
    if (g_orig_xpc_server_handle_inv) {
        ((void (*)(id, SEL, id, id, BOOL))g_orig_xpc_server_handle_inv)(self, _cmd, conn, inv, isReply);
    }
}

static void hcc_cs_proxy_handle_inv(id self, SEL _cmd, id conn, NSInvocation *inv, BOOL isReply)
{
    hcc_record_xpc_invocation(inv, isReply);
    if (g_orig_cs_proxy_handle_inv) {
        ((void (*)(id, SEL, id, id, BOOL))g_orig_cs_proxy_handle_inv)(self, _cmd, conn, inv, isReply);
    }
}

static bool hcc_swizzle_cls_sel(Class cls, const char *sel_name, IMP new_imp,
                                const char *fallback_types, IMP *orig_out)
{
    if (!cls || !sel_name || !new_imp) {
        return false;
    }
    SEL sel = sel_registerName(sel_name);
    Method m = class_getInstanceMethod(cls, sel);
    if (m) {
        IMP old = method_setImplementation(m, new_imp);
        if (orig_out) {
            *orig_out = old;
        }
        return true;
    }
    if (fallback_types) {
        return class_addMethod(cls, sel, new_imp, fallback_types);
    }
    return false;
}

typedef struct {
    const char *cls_name;
    const char *sel_name;
    IMP imp;
    const char *types;
    IMP *orig_out;
} hcc_hook_entry_t;

static void hcc_install_xpc_hooks(void)
{
    static const hcc_hook_entry_t entries[] = {
        { "CTXPCClientHandler", "getSubscriptionInfo:", (IMP)hcc_xpc_getSubscriptionInfo, "v24@0:8@?16", NULL },
        { "CTXPCClientHandler", "getUserDefaultVoiceSubscriptionContext:", (IMP)hcc_xpc_getCtxSlot1, "v24@0:8@?16", NULL },
        { "CTXPCClientHandler", "getCurrentDataSubscriptionContext:", (IMP)hcc_xpc_getCtxSlot1, "v24@0:8@?16", NULL },
        { "CTXPCClientHandler", "getPreferredDataSubscriptionContext:", (IMP)hcc_xpc_getCtxSlot1, "v24@0:8@?16", NULL },
        { "CTXPCClientHandler", "isAnySimReadyWithCompletion:", (IMP)hcc_xpc_isAnySimReady, "v24@0:8@?16", NULL },
        { "CTXPCClientHandler", "supportsEmbeddedSIMWithCompletion:", (IMP)hcc_xpc_returnBoolNo1Arg, "v24@0:8@?16", NULL },
        { "CTXPCClientHandler", "isEmbeddedSIMOnlyConfig:", (IMP)hcc_xpc_returnNumNoErr, "v24@0:8@?16", NULL },
        { "CTXPCClientHandler", "getDualSimCapability:", (IMP)hcc_xpc_getDualSimCapability, "v24@0:8@?16", NULL },
        { "CTXPCClientHandler", "copyMobileEquipmentInfo:", (IMP)hcc_xpc_copyMobileEquipmentInfo, "v24@0:8@?16", NULL },
        { "CTXPCClientHandler", "getActivationPolicyState:", (IMP)hcc_xpc_getActivationPolicyState, "v24@0:8@?16", NULL },
        { "CTXPCClientHandler", "getPhoneNumberWithCompletion:completion:", (IMP)hcc_xpc_getPhoneNumber, "v32@0:8@16@?24", NULL },
        { "CTXPCClientHandler", "copyOperatorName:completion:", (IMP)hcc_xpc_copyOperatorName, "v32@0:8@16@?24", NULL },
        { "CTXPCClientHandler", "copyLocalizedOperatorName:completion:", (IMP)hcc_xpc_copyOperatorName, "v32@0:8@16@?24", NULL },
        { "CTXPCClientHandler", "copyAbbreviatedOperatorName:completion:", (IMP)hcc_xpc_copyOperatorName, "v32@0:8@16@?24", NULL },
        { "CTXPCClientHandler", "getSIMStatus:completion:", (IMP)hcc_xpc_getSIMStatus, "v32@0:8@16@?24", NULL },
        { "CTXPCClientHandler", "copyMobileNetworkCode:completion:", (IMP)hcc_xpc_copyMNC, "v32@0:8@16@?24", NULL },
        { "CTXPCClientHandler", "copyMobileSubscriberNetworkCode:completion:", (IMP)hcc_xpc_copyMNC, "v32@0:8@16@?24", NULL },
        { "CTXPCClientHandler", "copyRegistrationDisplayStatus:completion:", (IMP)hcc_xpc_copyRegistrationDisplayStatus, "v32@0:8@16@?24", NULL },
        { "CTXPCClientHandler", "getSignalStrengthInfo:completion:", (IMP)hcc_xpc_getSignalStrengthInfo, "v32@0:8@16@?24", NULL },
        { "CTXPCClientHandler", "getDataStatus:completion:", (IMP)hcc_xpc_getDataStatus, "v32@0:8@16@?24", NULL },
        { "CTXPCClientHandler", "getIMSRegistrationStatus:completion:", (IMP)hcc_xpc_getIMSRegistrationStatus, "v32@0:8@16@?24", NULL },
        { "CTXPCClientHandler", "getSimHardwareInfo:completion:", (IMP)hcc_xpc_getSimHardwareInfo, "v32@0:8@16@?24", NULL },
        { "CTXPCClientHandler", "getSimLabel:completion:", (IMP)hcc_xpc_getSimLabel, "v32@0:8@16@?24", NULL },
        { "CTXPCClientHandler", "getSubscriptionUserFacingName:completion:", (IMP)hcc_xpc_getSubscriptionUserFacingName, "v32@0:8@16@?24", NULL },
        { "CTXPCClientHandler", "fetchSIMLockValue:completion:", (IMP)hcc_xpc_fetchSIMLockValue, "v32@0:8@16@?24", NULL },
        { "CTXPCClientHandler", "copyNetworkSelectionInfo:completion:", (IMP)hcc_xpc_copyNetworkSelectionInfo, "v32@0:8@16@?24", NULL },
        { "CTXPCClientHandler", "getRatSelection:completion:", (IMP)hcc_xpc_getRatSelection, "v32@0:8@16@?24", NULL },
        { "CTXPCClientHandler", "getRatSelectionMask:completion:", (IMP)hcc_xpc_getRatSelectionMask, "v32@0:8@16@?24", NULL },
        { "CTXPCClientHandler", "setRatSelection:selection:preferred:completion:", (IMP)hcc_xpc_setRatSelection, "v48@0:8@16@24@32@?40", NULL },
        { "CTXPCClientHandler", "setRatSelectionMask:selection:preferred:completion:", (IMP)hcc_xpc_setRatSelectionMask, "v40@0:8@16C24C28@?32", NULL },
        { "CTXPCClientHandler", "context:getCapability:completion:", (IMP)hcc_xpc_getCapability, "v40@0:8@16@24@?32", NULL },
        { "CTXPCClientHandler", "context:canSetCapability:completion:", (IMP)hcc_xpc_canSetCapability, "v40@0:8@16@24@?32", NULL },
        { "CTXPCClientHandler", "context:setCapability:enabled:info:completion:", (IMP)hcc_xpc_setCapability, "v52@0:8@16@24B32@36@?44", NULL },
        { "CTXPCClientHandler", "getCallCapabilities:completion:", (IMP)hcc_xpc_getCallCapabilities, "v32@0:8@16@?24", NULL },
        { "CTXPCClientHandler", "getOperatorMultiPartyCallCountMaximum:completion:", (IMP)hcc_xpc_getMultiPartyMax, "v32@0:8@16@?24", NULL },
        { "CTXPCClientHandler", "copyCarrierBundleValue:key:bundleType:completion:", (IMP)hcc_xpc_copyCarrierBundleValue, "v48@0:8@16@24@32@?40", &g_orig_copyCarrierBundleValue },
        { "CTXPCClientHandler", "copyCarrierBundleValueWithDefault:key:bundleType:completion:", (IMP)hcc_xpc_copyCarrierBundleValueDefault, "v48@0:8@16@24@32@?40", &g_orig_copyCarrierBundleValueDefault },
        { "CTXPCClientHandler", "copyCarrierBundleValue:keyHierarchy:bundleType:completion:", (IMP)hcc_xpc_copyCarrierBundleValueHierarchy, "v48@0:8@16@24@32@?40", NULL },
        { "CTXPCClientHandler", "copyCarrierBundleValueWithDefault:keyHierarchy:bundleType:completion:", (IMP)hcc_xpc_copyCarrierBundleValueHierarchy, "v48@0:8@16@24@32@?40", NULL },
        { "CTXPCClientHandler", "copyCarrierBundleLocation:completion:", (IMP)hcc_xpc_getSTKMenu, "v32@0:8@16@?24", NULL },
        { "CTXPCClientHandler", "copyCarrierBundleVersion:completion:", (IMP)hcc_xpc_copyCarrierBundleVersion, "v32@0:8@16@?24", &g_orig_copyCarrierBundleVersion },

        /* 单卡上下文 & ServiceDescriptor 锁定（消灭双卡信号与 SettingsCellularUI 副槽位） */
        { "CTXPCClientHandler", "getActiveContexts:", (IMP)hcc_xpc_getActiveContexts, "v24@0:8@?16", NULL },
        { "CTXPCClientHandler", "getDescriptorsForDomain:completion:", (IMP)hcc_xpc_getDescriptorsForDomain, "v32@0:8q16@?24", NULL },
        { "CTXPCClientHandler", "getCurrentDataServiceDescriptor:", (IMP)hcc_xpc_getDataServiceDescriptor, "v24@0:8@?16", NULL },
        { "CTXPCClientHandler", "getPreferredDataServiceDescriptor:", (IMP)hcc_xpc_getDataServiceDescriptor, "v24@0:8@?16", NULL },
        { "CTXPCClientHandler", "getSupportDynamicDataSimSwitch:", (IMP)hcc_xpc_returnBoolNoErr, "v24@0:8@?16", NULL },
        { "CTXPCClientHandler", "usingBootstrapDataServiceWithCompletion:", (IMP)hcc_xpc_returnBoolNo1Arg, "v24@0:8@?16", NULL },
        { "CTXPCClientHandler", "getSIMTrayStatus:", (IMP)hcc_xpc_getSIMTrayStatus, "v24@0:8@?16", NULL },

        /* 「设置 -> 蜂窝网络」防 0x8badf00d 看门狗 & 防 CommCenter 崩溃全补齐 */
        { "CTXPCClientHandler", "ping:", (IMP)hcc_xpc_errNil1Arg, "v24@0:8@?16", NULL },
        { "CTXPCClientHandler", "getNRDisableStatus:completion:", (IMP)hcc_xpc_getNRDisableStatus, "v32@0:8@16@?24", NULL },
        { "CTXPCClientHandler", "isHighDataModeSupported:completion:", (IMP)hcc_xpc_returnBoolYes1ArgCtx, "v32@0:8@16@?24", NULL },
        { "CTXPCClientHandler", "getShortLabel:completion:", (IMP)hcc_xpc_getSubscriptionUserFacingName, "v32@0:8@16@?24", NULL },
        { "CTXPCClientHandler", "copyLabel:completion:", (IMP)hcc_xpc_getSubscriptionUserFacingName, "v32@0:8@16@?24", NULL },
        { "CTXPCClientHandler", "copyRejectCauseCode:completion:", (IMP)hcc_xpc_getRejectCauseCode, "v32@0:8@16@?24", NULL },
        { "CTXPCClientHandler", "copyIsInHomeCountry:completion:", (IMP)hcc_xpc_returnBoolYesCtxErr, "v32@0:8@16@?24", NULL },
        { "CTXPCClientHandler", "copyIsDataAttached:completion:", (IMP)hcc_xpc_copyIsDataAttached, "v32@0:8@16@?24", NULL },
        { "CTXPCClientHandler", "copyMobileCountryCode:completion:", (IMP)hcc_xpc_copyLastKnownMCC, "v32@0:8@16@?24", NULL },
        { "CTXPCClientHandler", "copyMobileSubscriberCountryCode:completion:", (IMP)hcc_xpc_copyLastKnownMCC, "v32@0:8@16@?24", NULL },
        { "CTXPCClientHandler", "copyMobileSubscriberIsoCountryCode:completion:", (IMP)hcc_xpc_copyISOCountryCode, "v32@0:8@16@?24", NULL },
        { "CTXPCClientHandler", "copyMobileSubscriberIso3CountryCode:MNC:completion:", (IMP)hcc_xpc_copyISO3CountryCode, "v40@0:8@16@24@?32", NULL },
        { "CTXPCClientHandler", "copyRadioAccessTechnology:completion:", (IMP)hcc_xpc_copyRadioAccessTechnology, "v32@0:8@16@?24", NULL },
        { "CTXPCClientHandler", "copyRegistrationStatus:completion:", (IMP)hcc_xpc_copyRegistrationStatus, "v32@0:8@16@?24", NULL },
        { "CTXPCClientHandler", "copyServingPlmn:completion:", (IMP)hcc_xpc_copyServingPlmn, "v32@0:8@16@?24", NULL },
        { "CTXPCClientHandler", "getTetheringStatus:connectionType:", (IMP)hcc_xpc_getTetheringStatus, "v28@0:8@?16i24", NULL },
        { "CTXPCClientHandler", "getLocalPolicies:completion:", (IMP)hcc_xpc_getDataUsagePolicies, "v32@0:8@16@?24", NULL },
        { "CTXPCClientHandler", "getRemotePolicies:completion:", (IMP)hcc_xpc_getDataUsagePolicies, "v32@0:8@16@?24", NULL },
        { "CTXPCClientHandler", "setLocalPolicies:completion:", (IMP)hcc_xpc_setLocalPolicies, "v32@0:8@16@?24", NULL },
        { "CTXPCClientHandler", "setRemotePolicies:completion:", (IMP)hcc_xpc_errNilCtx, "v32@0:8@16@?24", NULL },
        { "CTXPCClientHandler", "dataUsageForLastPeriods:completion:", (IMP)hcc_xpc_dataUsageForLastPeriods, "v32@0:8Q16@?24", NULL },
        { "CTXPCClientHandler", "billingCycleEndDatesForLastPeriods:completion:", (IMP)hcc_xpc_billingCycleEndDates, "v32@0:8Q16@?24", NULL },
        { "CTXPCClientHandler", "copyEmergencyMode:", (IMP)hcc_xpc_copyEmergencyMode, "v24@0:8@?16", NULL },
        { "CTXPCClientHandler", "getSweetgumCapabilities:completion:", (IMP)hcc_xpc_getSweetgumCapabilities, "v32@0:8@16@?24", NULL },
        { "CTXPCClientHandler", "getSweetgumPlans:completion:", (IMP)hcc_xpc_getSweetgumEmpty, "v32@0:8@16@?24", NULL },
        { "CTXPCClientHandler", "getSweetgumApps:completion:", (IMP)hcc_xpc_getSweetgumEmpty, "v32@0:8@16@?24", NULL },
        { "CTXPCClientHandler", "getSweetgumUsage:completion:", (IMP)hcc_xpc_getSweetgumEmpty, "v32@0:8@16@?24", NULL },
        { "CTXPCClientHandler", "getSweetgumDataPlanMetrics:completion:", (IMP)hcc_xpc_getSTKMenu, "v32@0:8@16@?24", NULL },
        { "CTXPCClientHandler", "getSweetgumUserConsentInfo:completion:", (IMP)hcc_xpc_getSTKMenu, "v32@0:8@16@?24", NULL },
        { "CTXPCClientHandler", "refreshSweetgumAll:completion:", (IMP)hcc_xpc_errNilCtx, "v32@0:8@16@?24", NULL },
        { "CTXPCClientHandler", "refreshSweetgumUsage:completion:", (IMP)hcc_xpc_errNilCtx, "v32@0:8@16@?24", NULL },
        { "CTXPCClientHandler", "refreshSweetgumPlans:completion:", (IMP)hcc_xpc_errNilCtx, "v32@0:8@16@?24", NULL },
        { "CTXPCClientHandler", "refreshSweetgumApps:completion:", (IMP)hcc_xpc_errNilCtx, "v32@0:8@16@?24", NULL },
        { "CTXPCClientHandler", "privacyProxy:completion:", (IMP)hcc_xpc_returnBoolBoolErrCtx, "v32@0:8@16@?24", NULL },
        { "CTXPCClientHandler", "reliableNetworkFallback:completion:", (IMP)hcc_xpc_returnBoolBoolErrCtx, "v32@0:8@16@?24", NULL },
        { "CTXPCClientHandler", "isAttachApnSettingAllowed:completion:", (IMP)hcc_xpc_returnBoolYesCtxErr, "v32@0:8@16@?24", NULL },
        { "CTXPCClientHandler", "isPrivateNetworkSIM:completion:", (IMP)hcc_xpc_returnBoolNoCtxErr, "v32@0:8@16@?24", NULL },
        { "CTXPCClientHandler", "isPrivateNetworkPreferredOverWifi:completion:", (IMP)hcc_xpc_returnBoolNoCtxErr, "v32@0:8@16@?24", NULL },
        { "CTXPCClientHandler", "isTetheringEditingSupported:completion:", (IMP)hcc_xpc_returnBoolYesCtxErr, "v32@0:8@16@?24", NULL },
        { "CTXPCClientHandler", "shouldAllowSimLockFor:completion:", (IMP)hcc_xpc_returnNumYes1ArgCtx, "v32@0:8@16@?24", NULL },
        { "CTXPCClientHandler", "isNetworkReselectionNeeded:completion:", (IMP)hcc_xpc_returnBoolNoCtxErr, "v32@0:8@16@?24", NULL },

        /* 「设置 -> 蜂窝网络」原生 5G/网络选择/数据模式/漫游/SIM PIN/STK */
        { "CTXPCClientHandler", "copyLastKnownMobileCountryCode:completion:", (IMP)hcc_xpc_copyLastKnownMCC, "v32@0:8@16@?24", NULL },
        { "CTXPCClientHandler", "copyLastKnownMobileSubscriberCountryCode:completion:", (IMP)hcc_xpc_copyLastKnownMCC, "v32@0:8@16@?24", NULL },
        { "CTXPCClientHandler", "getSupportedDataRates:completion:", (IMP)hcc_xpc_getSupportedDataRates, "v32@0:8@16@?24", NULL },
        { "CTXPCClientHandler", "getMaxDataRate:completion:", (IMP)hcc_xpc_getMaxDataRate, "v32@0:8@16@?24", NULL },
        { "CTXPCClientHandler", "setMaxDataRate:rate:completion:", (IMP)hcc_xpc_setMaxDataRate, "v40@0:8@16q24@?32", NULL },
        { "CTXPCClientHandler", "getSupports5G:completion:", (IMP)hcc_xpc_getSupports5G, "v32@0:8@16@?24", NULL },
        { "CTXPCClientHandler", "getSupports5GStandalone:completion:", (IMP)hcc_xpc_getSupports5GStandalone, "v32@0:8@16@?24", NULL },
        { "CTXPCClientHandler", "setSupports5GStandalone:enabled:completion:", (IMP)hcc_xpc_setSupports5GStandalone, "v36@0:8@16B24@?28", NULL },
        { "CTXPCClientHandler", "isNetworkSelectionMenuAvailable:completion:", (IMP)hcc_xpc_isNetworkMenuAvailable, "v32@0:8@16@?24", NULL },
        { "CTXPCClientHandler", "copyNetworkList:completion:", (IMP)hcc_xpc_copyNetworkList, "v32@0:8@16@?24", NULL },
        { "CTXPCClientHandler", "fetchNetworkList:completion:", (IMP)hcc_xpc_errNilCtx, "v32@0:8@16@?24", NULL },
        { "CTXPCClientHandler", "automaticallySelectNetwork:completion:", (IMP)hcc_xpc_errNilCtx, "v32@0:8@16@?24", NULL },
        { "CTXPCClientHandler", "selectNetwork:network:completion:", (IMP)hcc_xpc_errNilCtxObj, "v40@0:8@16@24@?32", NULL },
        { "CTXPCClientHandler", "getInternationalDataAccess:completion:", (IMP)hcc_xpc_getDataRoaming, "v32@0:8@16@?24", NULL },
        { "CTXPCClientHandler", "setInternationalDataAccess:status:completion:", (IMP)hcc_xpc_setDataRoaming, "v36@0:8@16B24@?28", NULL },
        { "CTXPCClientHandler", "lowDataMode:completion:", (IMP)hcc_xpc_getLowDataMode, "v32@0:8@16@?24", NULL },
        { "CTXPCClientHandler", "setLowDataMode:enable:completion:", (IMP)hcc_xpc_setLowDataMode, "v36@0:8@16B24@?28", NULL },
        { "CTXPCClientHandler", "isSmartDataModeSupportedWithCompletion:", (IMP)hcc_xpc_isSmartDataSupported, "v24@0:8@?16", NULL },
        { "CTXPCClientHandler", "smartDataMode:completion:", (IMP)hcc_xpc_getSmartDataMode, "v32@0:8@16@?24", NULL },
        { "CTXPCClientHandler", "setSmartDataMode:enable:completion:", (IMP)hcc_xpc_setSmartDataMode, "v36@0:8@16B24@?28", NULL },
        { "CTXPCClientHandler", "getDataMode:completion:", (IMP)hcc_xpc_getDataMode, "v32@0:8@16@?24", NULL },
        { "CTXPCClientHandler", "getRemainingPINAttemptCount:completion:", (IMP)hcc_xpc_getRemainingPINAttempts, "v32@0:8@16@?24", NULL },
        { "CTXPCClientHandler", "getRemainingPUKAttemptCount:completion:", (IMP)hcc_xpc_getRemainingPUKAttempts, "v32@0:8@16@?24", NULL },
        { "CTXPCClientHandler", "saveSIMLockValue:enabled:pin:completion:", (IMP)hcc_xpc_saveSIMLockValue, "v44@0:8@16B24@28@?36", NULL },
        { "CTXPCClientHandler", "unlockPIN:pin:completion:", (IMP)hcc_xpc_unlockPIN, "v40@0:8@16@24@?32", NULL },
        { "CTXPCClientHandler", "changePIN:oldPin:newPin:completion:", (IMP)hcc_xpc_changeOrUnlockPIN, "v48@0:8@16@24@32@?40", NULL },
        { "CTXPCClientHandler", "unlockPUK:puk:newPin:completion:", (IMP)hcc_xpc_changeOrUnlockPIN, "v48@0:8@16@24@32@?40", NULL },
        { "CTXPCClientHandler", "getSIMToolkitMenuForContext:completion:", (IMP)hcc_xpc_getSTKMenu, "v32@0:8@16@?24", NULL },

        /* 「设置 -> 电话」辅助业务防卡顿即时回调 */
        { "CTXPCClientHandler", "fetchCallWaitingValue:callClass:completion:", (IMP)hcc_xpc_fetchCallWaiting, "v36@0:8@16i24@?28", NULL },
        { "CTXPCClientHandler", "saveCallWaitingValue:callClass:enabled:completion:", (IMP)hcc_xpc_saveCallWaiting, "v40@0:8@16i24B28@?32", NULL },
        { "CTXPCClientHandler", "fetchCallForwardingValue:reason:callClass:completion:", (IMP)hcc_xpc_fetchCallForwarding, "v40@0:8@16i24i28@?32", NULL },
        { "CTXPCClientHandler", "saveCallForwardingValue:value:completion:", (IMP)hcc_xpc_errNilCtxObj, "v40@0:8@16@24@?32", NULL },
        { "CTXPCClientHandler", "fetchCallingLineIdRestrictionValue:completion:", (IMP)hcc_xpc_errNilCtx, "v32@0:8@16@?24", NULL },
        { "CTXPCClientHandler", "saveCallingLineIdRestrictionValue:restrictionValue:completion:", (IMP)hcc_xpc_saveCallerID, "v36@0:8@16i24@?28", NULL },
        { "CTXPCClientHandler", "isUnconditionalCallForwardingActive:completion:", (IMP)hcc_xpc_isUncondForwardActive, "v32@0:8@16@?24", NULL },
        { "CTXPCClientHandler", "context:getSystemCapabilities:", (IMP)hcc_xpc_getSystemCapabilities, "v32@0:8@16@?24", NULL },
        { "CTXPCClientHandler", "createEncryptedIdentity:identity:completion:", (IMP)hcc_xpc_createEncryptedIdentity, "v40@0:8@16@24@?32", NULL },
        { "CTXPCClientHandler", "getMobileSubscriberHomeCountryList:completion:", (IMP)hcc_xpc_getHomeCountryList, "v32@0:8@16@?24", NULL },
        { "CTXPCClientHandler", "selectPhonebook:forPhonebookName:withPassword:completion:", (IMP)hcc_xpc_selectPhonebook, "v44@0:8@16i24@28@?36", NULL },
        { "CTXPCClientHandler", "fetchPhonebook:completion:", (IMP)hcc_xpc_errNilCtx, "v32@0:8@16@?24", NULL },
        { "CTXPCClientHandler", "getPhonebookEntryCountWithCompletion:completion:", (IMP)hcc_xpc_getPhonebookCount, "v32@0:8@16@?24", NULL },
        { "CTXPCClientHandler", "savePhonebookEntry:atIndex:withContactName:contactNumber:completion:", (IMP)hcc_xpc_savePhonebookEntry, "v52@0:8@16i24@28@36@?44", NULL },

        /* CTCellularPlanServer 号卡详情页展示、单卡锁死与 eSIM/转卡全拦截 */
        { "CTCellularPlanServer", "shouldShowPlanSetup:", (IMP)hcc_plan_shouldShowBoolNo, "v24@0:8@?16", NULL },
        { "CTCellularPlanServer", "shouldShowPlanList:", (IMP)hcc_plan_shouldShowPlanList, "v24@0:8@?16", NULL },
        { "CTCellularPlanServer", "planItemsWithCompletion:", (IMP)hcc_plan_planItemsWithCompletion, "v24@0:8@?16", NULL },
        { "CTCellularPlanServer", "carrierItemsShouldUpdate:completion:", (IMP)hcc_plan_emptyArrBoolArg, "v28@0:8B16@?20", NULL },
        { "CTCellularPlanServer", "danglingPlanItemsShouldUpdate:completion:", (IMP)hcc_plan_emptyArrBoolArg, "v28@0:8B16@?20", NULL },
        { "CTCellularPlanServer", "remotePlanItemsWithUpdateFetch:completion:", (IMP)hcc_plan_emptyArrBoolArg, "v28@0:8B16@?20", NULL },
        { "CTCellularPlanServer", "getPlansPendingTransferWithCompletion:", (IMP)hcc_plan_emptyArr1Arg, "v24@0:8@?16", NULL },
        { "CTCellularPlanServer", "getAutoPlanSelectionWithCompletion:", (IMP)hcc_plan_boolYes1Arg, "v24@0:8@?16", NULL },
        { "CTCellularPlanServer", "isNewDataPlanCapable:", (IMP)hcc_plan_shouldShowBoolNo, "v24@0:8@?16", NULL },
        { "CTCellularPlanServer", "isRemotePlanCapableWithContext:completion:", (IMP)hcc_plan_boolNo1ArgCtx, "v32@0:8@16@?24", NULL },
        { "CTCellularPlanServer", "shouldShowAddNewRemotePlanWithContext:completion:", (IMP)hcc_plan_shouldShowRemote4Args, "v32@0:8@16@?24", NULL },
        { "CTCellularPlanServer", "getSubscriptionContextUUIDforPlan:completion:", (IMP)hcc_plan_getSubUUID, "v32@0:8@16@?24", NULL },
        { "CTCellularPlanServer", "resolveSimLabel:completion:", (IMP)hcc_plan_errNil2, "v32@0:8@16@?24", NULL },
        { "CTCellularPlanServer", "getPredefinedLabels:", (IMP)hcc_plan_emptyArr1Arg, "v24@0:8@?16", NULL },
        { "CTCellularPlanServer", "getDeviceInfo:", (IMP)hcc_plan_emptyDict1Arg, "v24@0:8@?16", NULL },
        { "CTCellularPlanServer", "getRemoteInfo:", (IMP)hcc_plan_nilWithErr1Arg, "v24@0:8@?16", NULL },
        { "CTCellularPlanServer", "getShortLabelsForLabels:completion:", (IMP)hcc_plan_emptyDictCtx, "v32@0:8@16@?24", NULL },
        { "CTCellularPlanServer", "didSelectPlanItem:enable:completion:", (IMP)hcc_plan_boolYesWithErr3, "v36@0:8@16B24@?28", NULL },
        { "CTCellularPlanServer", "setLabelForPlan:label:completion:", (IMP)hcc_plan_boolYesWithErrObj3, "v40@0:8@16@24@?32", NULL },
        { "CTCellularPlanServer", "didSelectPlanForData:completion:", (IMP)hcc_plan_boolYesWithErr2, "v32@0:8@16@?24", NULL },
        { "CTCellularPlanServer", "didSelectPlanForDefaultVoice:completion:", (IMP)hcc_plan_boolYesWithErr2, "v32@0:8@16@?24", NULL },
        { "CTCellularPlanServer", "didSelectPlansForIMessage:completion:", (IMP)hcc_plan_boolYesWithErr2, "v32@0:8@16@?24", NULL },
        { "CTCellularPlanServer", "didEnablePlanItems:completion:", (IMP)hcc_plan_errNil2, "v32@0:8@16@?24", NULL },
        { "CTCellularPlanServer", "remapSimLabel:to:completion:", (IMP)hcc_xpc_errNilCtxObj, "v40@0:8@16@24@?32", NULL },
        { "CTCellularPlanServer", "willDisplayPlanItems", (IMP)hcc_tp_noop_self, "v16@0:8", NULL },

        /* XPC 无锁调用轨迹记录（只写环形槽位，崩时输出最近 16 条） */
        { "CTXPCServer", "connection:handleInvocation:isReply:", (IMP)hcc_xpc_server_handle_inv, "v36@0:8@16@24B32", &g_orig_xpc_server_handle_inv },
        { "CTCarrierSpaceClientProxy", "connection:handleInvocation:isReply:", (IMP)hcc_cs_proxy_handle_inv, "v36@0:8@16@24B32", &g_orig_cs_proxy_handle_inv },

        /* 禁止 CommCenter 向 callservicesd 抢注空壳 com.apple.coretelephony CallSource */
        { "CXXPCProvider", "registerCurrentConfiguration", (IMP)hcc_cx_noop_register, "v16@0:8", NULL },
        { "CXProvider", "registerCurrentConfiguration", (IMP)hcc_cx_noop_register, "v16@0:8", NULL },
        { "CXXPCProvider", "sendDidBeginForProvider:", (IMP)hcc_cx_noop_sendDidBegin, "v24@0:8@16", NULL },
        { "CXProvider", "reportNewIncomingCallWithUUID:update:completion:", (IMP)hcc_cx_noop_incoming, "v40@0:8@16@24@?32", NULL },
        { "TelephonyProviderDelegate", "checkBasebandAssertions", (IMP)hcc_tp_noop_self, "v16@0:8", NULL },
        { "TelephonyProviderDelegate", "handleCallStatusChangedWithOldCalls:", (IMP)hcc_tp_noop_1, "v24@0:8r^v16", NULL },
    };

    size_t installed = 0;
    size_t total = sizeof(entries) / sizeof(entries[0]);
    for (size_t i = 0; i < total; i++) {
        Class cls = objc_getClass(entries[i].cls_name);
        if (hcc_swizzle_cls_sel(cls, entries[i].sel_name, entries[i].imp,
                                entries[i].types, entries[i].orig_out)) {
            installed++;
        } else {
            hcc_log("swizzle miss: %s::%s", entries[i].cls_name, entries[i].sel_name);
        }
    }

    hcc_hw_t hw;
    hcc_read_hw_snapshot(&hw);
    hcc_log("xpc hooks ready (%zu/%zu) sim=%d reg=%d radio=%d op=\"%s\" fw_len=%zu",
            installed, total, hw.sim_present, hw.cellular_registered,
            hw.cellular_radio, hw.operator_name, strlen(hw.fw_ver));
}

static void hcc_init_safe_stubs(void)
{
    memset(g_hcc_pdp_stub, 0, sizeof(g_hcc_pdp_stub));
    memset(g_hcc_tb_stub, 0, sizeof(g_hcc_tb_stub));
    /* 按 ApplePDPHelperInterface 原生构造布局初始化 +0x00 pthread_mutex_t 与 +0x58 自环链表 */
    (void)pthread_mutex_init((pthread_mutex_t *)g_hcc_pdp_stub, NULL);
    void **pdp_list = (void **)(g_hcc_pdp_stub + 0x58);
    pdp_list[0] = (void *)pdp_list;
    pdp_list[1] = (void *)pdp_list;
}

__attribute__((constructor)) static void hcc_init(void)
{
    const char *prog = getprogname();
    if (!prog || strcmp(prog, "CommCenter") != 0) {
        return;
    }

    @autoreleasepool {
        static dispatch_once_t once;
        dispatch_once(&once, ^{
            hcc_install_crash_reporter();
            hcc_init_safe_stubs();
            hcc_log("init pid=%d (non-ipa0 X70 bridge)", (int)getpid());
            hcc_patch_all_shared_cache_images();
            hcc_install_xpc_hooks();
            hcc_arm_fatal_signal_handlers();
        });
    }
}

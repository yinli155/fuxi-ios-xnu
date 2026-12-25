/*
 * MiniIOMobileFramebuffer: a stand-in for Apple's display driver family, as seen by
 * IOMobileFramebuffer.framework (and through it by CoreAnimation's window server).
 *
 * The display is the framebuffer the boot loader left us (the one the kernel's text console
 * draws on). There is no hardware behind it that we drive: a "swap" copies the pixels of the
 * surfaces of its layers into that memory, and "vsync" is a timer.
 *
 * The protocol (selectors and the layout of the swap request) was worked out from the
 * user-space side of Darwin userland 16.5. Everything not implemented is logged once.
 */

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSBoolean.h>
#include <kern/thread_call.h>
#include <sys/sysctl.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/kauth.h>

extern "C" {
#include <console/video_console.h>
extern struct vc_info vinfo;            /* the boot framebuffer, as the text console knows it */
extern boolean_t ml_get_interrupts_enabled(void);
}

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>

#include "MiniIOSurface.h"
#include "MiniHdrScanout.h"
#include "fuxi_dpu_phase4.h"
#include "hakios_r925_island_k40_k44b.h"
#include "hakios_r929_island_douyin_dpu.h"
#include "hakios_r930_dpu_dual_rec.h"
#include "hakios_r940_k51_douyin_zeroflash.h"
#include "hakios_r943_k52_douyin_ui_ss.h"
#include "hakios_r954_k58_douyin_ui.h"
#include "hakios_r955_k59_douyin_ui_v2.h"
#include "hakios_r945_k53_smooth_power.h"
#include "FuxiPanelTiming.h"
#include "hakios_r916_k45_bopool.h"

static inline bool
isNativeBGRA(const MiniIOSurface * s)
{
	return s != nullptr &&
	       miniHdrIsNativeBGRA(s->info.pixelFormat, s->info.bytesPerElement, s->info.planeCount);
}

static inline bool
isHdrCompatSurface(const MiniIOSurface * s)
{
	return s != nullptr &&
	       miniHdrIsCompatFormat(s->info.pixelFormat, s->info.bytesPerElement, s->info.planeCount);
}

extern "C" void hakios_tl(const char * format, ...) __printflike(1, 2);

/* IOConnectCallMethod selectors of the framebuffer user client (Darwin userland 16.5) */
enum {
	kFBMethodGetLayerDefaultSurface = 3,
	kFBMethodSwapBegin              = 4,
	kFBMethodSwapEnd                = 5,
	kFBMethodSwapWait               = 6,
	kFBMethodGetID                  = 7,
	kFBMethodGetDisplaySize         = 8,
	kFBMethodRequestPowerChange     = 12,
	kFBMethodSwapSignal             = 20,
	kFBMethodGetDigitalOutState     = 25,
	kFBMethodGetDotPitch            = 28,
	kFBMethodGetDisplayArea         = 29,
	kFBMethodSwapCancel             = 52,
	kFBMethodGetColorRemapMode      = 57,
	kFBMethodNotifications          = 72,
	kFBMethodChangeFrameInfo        = 73,
	kFBMethodSupportedFrameInfo     = 74,
	kFBMethodGetCurrentAbsoluteTime = 77,
	kFBMethodGetBlock               = 79,
	kFBMethodSwapCancelAll          = 81,
	kFBMethodGetProtectionOptions   = 82,
};

/* The swap request (IOMobileFramebufferSwapEnd): 0x46c bytes, of which we read these. */
#define SWAP_SIZE               0x46c
#define SWAP_ID                 0x50
#define SWAP_SURFACE(layer)     (0x54 + 4 * (layer))    /* surface number, 0 = none */
#define SWAP_SOURCE(layer)      (0x64 + 16 * (layer))   /* x, y, width, height in the surface */
#define SWAP_ENABLED(layer)     (0xa4 + 4 * (layer))
#define SWAP_DEST(layer)        (0xc4 + 16 * (layer))   /* x, y, width, height on the display */
#define SWAP_LAYERS_SET         0x104                   /* bit per layer given in this swap */
#define SWAP_LAYERS_CLEARED     0x108
#define SWAP_LAYERS             4

#define kFBNotifyVSync          5
#define kFBNotifyTypes          8
#define kFBRefreshHz            60                      /* unless boot-arg fb_hz says otherwise */

#define FRAME_TIMES             64                      /* milliseconds told apart between two frames */
#define FRAME_PAUSE             90                      /* from so many on, nothing was moving: not a slow frame */
#define SWAP_GPU_MS             500                     /* a frame the GPU has not drawn by then is shown as it is */
#define SWAP_HELD_MS            700                     /* a swap that cannot be taken by then is not shown at all */

#define FOURCC(a, b, c, d) ((uint32_t)(a) << 24 | (uint32_t)(b) << 16 | (uint32_t)(c) << 8 | (uint32_t)(d))

static uint64_t gFBLogged[2];           /* selectors already reported */
static uint8_t  gFBCalls[128];          /* how many calls of each selector were traced */

/*
 * The display user space is told about. The system carries the identity of the iPhone X
 * (see the loader), and Darwin knows what screen that phone has: with any other size
 * MobileGestalt reports an unknown screen class and the user interface has no layout for it.
 * So the display is always the iPhone's, and a swap scales the picture to the panel that is
 * really there (in QEMU the loader makes the panel exactly this size and nothing is scaled).
 * Boot-args fbwidth= and fbheight= change the size reported.
 */
#define kFBDefaultWidth         1125
#define kFBDefaultHeight        2436
#define kFBDotsPerInch          458

static TUNABLE(uint32_t, gFBWidth, "fbwidth", kFBDefaultWidth);
static TUNABLE(uint32_t, gFBHeight, "fbheight", kFBDefaultHeight);
/*
 * Boot-arg fbscale=2: the same 375 x 812 points drawn at two pixels a point instead of three.
 * Everything that is drawn is drawn by the processor, and this is 2.25 times fewer pixels to
 * draw; the picture is then enlarged to the panel and is that much less sharp.
 */
#define kFBPointsWide           375
#define kFBPointsHigh           812
#define kFBDefaultScale         3
static TUNABLE(uint32_t, gFBScale, "fbscale", 0);
/*
 * Boot-arg fbsubtype=N with fbscale and fbwidth/fbheight: a screen of another iPhone's class -- its pixels (fbwidth x
 * fbheight, as given, not 375 x 812 points at fbscale), its scale and its artwork-device-subtype (the device tree's
 * /product, what MobileGestalt's screen class, corner radius and artwork come from). UIKit picks the status bar's look
 * by width, scale and corner radius together and has none for the iPhone X's 375 points at 2 ("No status bar visual
 * provider ... rdar://45025538", a red bar), and PosterBoard drew no wallpaper there (2 November). fbwidth=828
 * fbheight=1792 fbscale=2 fbsubtype=1792 is the iPhone XR's: 1.85 times fewer pixels than this one's to draw.
 */
static TUNABLE(uint32_t, gFBSubtype, "fbsubtype", 0);
/* Boot-arg fbtrace=N: log the first N calls of every selector (default 3). */
static TUNABLE(uint32_t, gFBTrace, "fbtrace", 3);
/* Wave B1 总控 5B 短别名 wb1=0|1 (适配 607B boot-args 预算，0=一键全关全部 8 文件 Wave B1 省电路径回退 r452) */
static TUNABLE(uint32_t, gFuxiWb1Enable, "wb1", 1);
/* Wave B1 boot-arg fuxi_fb_dark=0|1: 暗屏广播与 0.5Hz VSync 降频分项开关 */
static TUNABLE(uint32_t, gFuxiFbDarkEnable, "fuxi_fb_dark", 1);
/* r954-k57 v5: 0=off, 1=DCS 0x28+AutoRefresh pause, 2=DCS 0x28+0x10 Sleep In / HS(LP) 0x11+120ms+0x29 (default) */
static TUNABLE(uint32_t, gFuxiPanelSleepMode, "fuxi_panel_sleep", 2);
/* r954-k57 v6: SM8550 DISPCC + GCC_DISP_HF_AXI + DSI0 func clock gate after SLPIN (kill-switch =0) */
static TUNABLE(uint32_t, gFuxiDispClkGateEnable, "fuxi_disp_clk_gate", 1);
/* r959-k64c: default 0 keeps 4nm DSI0 PHY in clean LP-11 stop state (DISPCC+HF_AXI+OLED SLPIN still gated; opt-in =1 uses 3-try PLL lock) */
static TUNABLE(uint32_t, gFuxiDsiPhySleepEnable, "fuxi_dsi_phy_sleep", 0);
static TUNABLE(uint32_t, gFuxiK64PhyRetryEnable, "fuxi_k64_phy_retry", 1);
static TUNABLE(uint32_t, gFuxiK64PanelGuardEnable, "fuxi_k64_panel_guard", 1);
static TUNABLE(uint32_t, gFuxiK64WakeResyncEnable, "fuxi_k64_wake_resync", 1);
/* r954-k57 v8: Opt-in lit-screen CMD-mode static AutoRefresh gating (default 0 for 100% zero-jank 120Hz; opt-in =1 uses 1500ms debounce) */
static TUNABLE(uint32_t, gFuxiLitAutoGateEnable, "fuxi_lit_autorefresh_gate", 0);
#include "hakios_r954_k57_io_display.h"
#include "hakios_r959_k64_snowscreen.h"
extern "C" void hakios_rpmh_standby_ensure_awake(void) __attribute__((weak));
extern "C" void hakios_fuxi_touch_on_panel_wake(void) __attribute__((weak));
extern "C" void hakios_fuxi_pcie_wake_now(void) __attribute__((weak));
/* Experiment: only halve software notification cadence on a quiet 120 Hz display. */
static TUNABLE(uint32_t, gQuiet60, "fq60", 0);
#include "FuxiFrameMeter.h"
static TUNABLE(uint32_t, gFrameMeter, "fmtr", 1);
static uint64_t gMeterFrames, gMeterContacts, gMeterVSync, gMeterQuiet;
static uint64_t gMeterDone[FUXI_METER_SLOTS];
static uint32_t gMeterSeq;
static thread_call_t gQuietKick;
static uint64_t gQuietLast, gQuietGrace;
static uint32_t gQuietHeld;
static inline void
fuxiQuietActivity(void)
{
    if (gQuiet60 != 1u || !__atomic_load_n(&gQuietKick, __ATOMIC_ACQUIRE)) return;
    uint64_t now = mach_absolute_time();
    uint64_t last = __atomic_load_n(&gQuietLast, __ATOMIC_RELAXED);
    while (now > last) {
        if (__atomic_compare_exchange_n(&gQuietLast, &last, now, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
            if (now - last >= gQuietGrace) thread_call_enter(gQuietKick);
            break;
        }
    }
}
extern "C" void hakios_fb_quiet_contact_soft(unsigned held);
extern "C" void
hakios_fb_quiet_contact_soft(unsigned held)
{
    if (gQuiet60 != 1u) return;
    /* r870 K1 (#1370): 软件注入路径仅更新 gQuietHeld/fuxiQuietActivity，绝不自增硬件 gMeterContacts（保留纯物理触屏礼让语义） */
    if (held) __atomic_store_n(&gQuietHeld, 1u, __ATOMIC_RELEASE);
    fuxiQuietActivity();
    if (!held) __atomic_store_n(&gQuietHeld, 0u, __ATOMIC_RELEASE);
}
extern "C" void hakios_fb_quiet_contact(unsigned held);
extern "C" void
hakios_fb_quiet_contact(unsigned held)
{
    if (gFrameMeter == 1u) __atomic_fetch_add(&gMeterContacts, 1ull, __ATOMIC_RELAXED);
    hakios_fb_quiet_contact_soft(held);
}
static inline bool
fuxiQuietDue(uint64_t now)
{
    if (gQuiet60 != 1u || !__atomic_load_n(&gQuietKick, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&gQuietHeld, __ATOMIC_ACQUIRE)) return false;
    uint64_t last = __atomic_load_n(&gQuietLast, __ATOMIC_ACQUIRE);
    return now >= last && now - last >= gQuietGrace;
}
static uint32_t gFuxiPanelDark = 0u;
static uint64_t gFuxiPanelDarkTransitions = 0ull;
static uint64_t gFuxiPanelWakeCount = 0ull;
extern "C" int hakios_wb1_enabled(void);
extern "C" int hakios_fb_panel_is_dark(void);
extern "C" void hakios_fb_panel_wake(const char *reason);

/*
 * A recording of the screen, for a machine one cannot look at while it runs (the phone is
 * reached only through the boot loader, before and after the kernel).
 * Boot-args rec_secs=N [rec_start=S] [rec_mb=M]: from S seconds after the first frame, for N
 * seconds, every frame that is shown is also kept -- one pixel of every REC_STEP in each
 * direction, three bytes a pixel -- in a piece of memory of M megabytes (default 480, which
 * is 520 frames) that is left in place when the kernel returns to the loader. The loader
 * hands it to the host ("xl recording"), where tools/recording.py makes a video of it.
 *
 *   struct rec_header, then per frame: struct rec_frame, width * height pixels (R, G, B)
 *
 * Boot-arg rec_ring=1: when the memory is full the recording does not stop but goes on over its
 * oldest frames, so that what it holds at the end is the last of the run: for something that
 * happens once in a long session, the run is ended right after it (five fingers) and the frames
 * before it are there. The header ("RWREC003") says where the oldest frame is (frames are all
 * the same size, one after the other) and when the recording began, in the kernel's time, for the
 * frames to be matched with what the window server's per-frame lines (glframes=1,
 * userland/src/eagl.c) say. rec_step=N (2 to 8, default 3) keeps one pixel of every N instead of 3:
 * N = 4 holds 1.8 times as many frames, 6 four times. The memory is taken from the system's for the
 * whole run: 640 MB of it under a long session of applications had Darwin killing processes for
 * memory, SpringBoard and the window server among them (two respring in one run); 256 did not.
 */
static TUNABLE(uint32_t, gRecSeconds, "rec_secs", 0);
static TUNABLE(uint32_t, gRecStart, "rec_start", 0);
static TUNABLE(uint32_t, gRecMegabytes, "rec_mb", 480);
static TUNABLE(uint32_t, gRecRing, "rec_ring", 0);
static TUNABLE(uint32_t, gRecStep, "rec_step", 3);
static TUNABLE(uint32_t, gDiff, "fb_diff", 0);
static TUNABLE(uint32_t, gFuxiFBSample, "fuxi_fb_sample", 0);
/*
 * Boot-arg fb_filter=0: the picture is scaled to the panel nearest neighbour, as it once was. The
 * iPhone's 1125 x 2436 on this panel's 1080 x 2400 is 45 columns and 36 rows fewer: nearest
 * neighbour leaves out every 25th column and every 67th row, and where one of them goes through a
 * letter or a slanting line, that is a step in it or a stroke a pixel thinner -- text and lines a
 * little crooked, here and there and never in the same places twice. By default every pixel of the
 * panel is worked out from the four of the picture around where it falls (bilinear).
 */
/*
 * 默认设为 fb_filter=1（全程高精度双线性滤波）：
 * SM8550 8 核 + 28.3 GB/s 带宽下，配合 6 线程预缩放至 Cached fNativeFrame，单帧双线性耗时 <0.5 ms，
 * 彻底根治 fb_filter=2 在 120Hz 动态出帧时退化为最近邻抽列抽行导致的文字齿轮感/锯齿断笔。
 */
static TUNABLE(uint32_t, gFilter, "fb_filter", 1);
/*
 * fb_filter=2 (the default): nearest neighbour while frames come, bilinear once they stop. Bilinear costs: a frame
 * took 3.6 ms to scale onto the panel as a rule and 11 ms for one in ten, at any priority (fb_pri), against 1.7 and
 * 4.3 by nearest neighbour (touch_lat=1, 30 October) -- and at 120 Hz a refresh is 8.3 ms. What nearest neighbour
 * gets wrong (a column in 25 and a row in 67 left out) does not show while the picture moves; so a frame drawn so is
 * drawn again, filtered, when no other has come for SETTLE_MS: what stands still on the screen is the bilinear one.
 *
 * Frames that come slowly are filtered at once. The home screen's clock asks for 10 frames a second, and each was drawn
 * by nearest neighbour and 40 ms later by bilinear: 51 frames and 51 drawn again in 5 seconds, every edge of a still screen
 * moving back and forth (4 November, "the screen jerks all the time"). Nearest neighbour is for FAST_FRAMES in a row and on.
 */
#define SETTLE_MS       40
#define FAST_FRAMES     2
static TUNABLE(uint32_t, gRefreshHz, "fb_hz", kFBRefreshHz);
/*
 * Boot-arg fb_ca_hz=N: the refresh rate told to CoreAnimation (IOMFBDisplayRefresh) when it is not to be fb_hz's. On
 * this system CoreAnimation draws at half the rate it is told unless something asks it for more: told 120 it gave 60
 * (tools/frames.py: frames every 16.7 ms, with or without CADisableMinimumFrameDurationOnPhone, CA_FORCE_120HZ and
 * CA_ENABLE_HIGH_FRAME_RATE_RESTRICTION=0, 30 October). The refreshes themselves still come at fb_hz.
 */
static TUNABLE(uint32_t, gCARefreshHz, "fb_ca_hz", 0);
static TUNABLE(uint32_t, gOnTheBeat, "fb_beat", 1);
/*
 * Boot-arg fb_threads=N (1 to 8): so many processors scale a frame onto the panel together (see
 * drawRows()). Three by default: a frame is in the panel's memory 3 ms after its turn instead of 9
 * to 10 (the phone, 15 October; fb_threads=1 is how it was).
 */
/* SM8550 仅 5 颗大/超大核 (4xA715+1xX3)：默认 4 线程 (1 presenter + 3 helpers) 既打满 LPDDR5X 带宽、100% 避免掉入慢速小核拖出 10.3ms 木桶，
 * 又永久留出大核/X3 与小核给 fuxi-touch(47)、backboardd(46) 与前台 VIP UI 主线程，彻底消除抖音滑动触控断流 */
static TUNABLE(uint32_t, gThreads, "fb_threads", 4);
/*
 * Boot-arg fb_pri=N: the scheduling priority of the threads that put frames on the panel (the presenter and its
 * helpers); 0 is the kernel's default for its threads. By default 92 (BASEPRI_PREEMPT): at the kernel's they lost the
 * processors to the window server's own real-time threads under load, and a frame took 3.6 ms to put on the panel
 * as a rule but 10.9 for one in ten (touch_lat=1, 30 October), more than the whole of a refresh at 120 Hz.
 */
static TUNABLE(uint32_t, gThreadPriority, "fb_pri", 92);
extern "C" kern_return_t kernel_thread_start_priority(thread_continue_t continuation, void * parameter, integer_t priority,
    thread_t * new_thread);
/* a thread of the panel's, at fb_pri */
static kern_return_t
panel_thread_start(thread_continue_t continuation, void * parameter, thread_t * thread)
{
	if (gThreadPriority >= 1 && gThreadPriority <= 95) {
		return kernel_thread_start_priority(continuation, parameter, (integer_t) gThreadPriority, thread);
	}
	return kernel_thread_start(continuation, parameter, thread);
}
/* kern.hakios.fb_surface: the IOSurface on the panel, for a picture of what is there (SpringBoard's wallpaper_freeze=1) */
extern "C" bool hakios_is_quiescing(void) __attribute__((weak));
SYSCTL_DECL(_kern_hakios);
static uint32_t gShownSurface;
static int
hakiosFbSurfaceRead(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	if (hakios_is_quiescing != NULL && hakios_is_quiescing()) {
		return ESHUTDOWN;
	}
	uint32_t val = __atomic_load_n(&gShownSurface, __ATOMIC_RELAXED);
	return SYSCTL_OUT(req, &val, sizeof(val));
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, fb_surface, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, hakiosFbSurfaceRead, "IU", "the IOSurface last put on the panel");

/* r943 K52-E: 只读无锁 seqlock 导出当前帧双管道/多图层前景叠加层状态，供 SpringBoard 无损截屏 */
static hakios_fb_fg_seqlock_t gFuxiFbFgSeqlock;
static uint64_t gFuxiFbFgFrameSeq;
static int __attribute__((noinline)) HAKIOS_R943_K52_NOFP
hakiosFbFgSurfaceRead(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	if (hakios_is_quiescing != NULL && hakios_is_quiescing()) {
		return ESHUTDOWN;
	}
	hakios_fb_fg_surface_v1_t snap;
	bzero(&snap, sizeof(snap));
	if (!hakios_r943_fb_fg_seqlock_read(&gFuxiFbFgSeqlock, &snap)) {
		return EAGAIN;
	}
	return SYSCTL_OUT(req, &snap, sizeof(snap));
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, fb_fg_surface, CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, hakiosFbFgSurfaceRead, "S,hakios_fb_fg_surface_v1",
    "current dual-pipe/multi-layer foreground overlay surface state");

/* One presenter writes a ring of completion timestamps. A reader never blocks
 * presentation, copies pixels, arms recording, or wakes a background timer. */
static int
fuxiFrameMeterRead(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	if (gFrameMeter != 1u) return ENOENT;
	struct fuxi_frame_meter_v1 snap = {};
	for (unsigned retry = 0; retry < 4u; ++retry) {
		uint32_t before = __atomic_load_n(&gMeterSeq, __ATOMIC_ACQUIRE);
		if (before & 1u) continue;
		snap.version = 1;
		snap.dark = hakios_fb_panel_is_dark() != 0;
		snap.frames = __atomic_load_n(&gMeterFrames, __ATOMIC_RELAXED);
		snap.contacts = __atomic_load_n(&gMeterContacts, __ATOMIC_RELAXED);
		snap.dark_entries = __atomic_load_n(&gFuxiPanelDarkTransitions, __ATOMIC_RELAXED);
		snap.vsync_completed = __atomic_load_n(&gMeterVSync, __ATOMIC_RELAXED);
		snap.quiet_completed = __atomic_load_n(&gMeterQuiet, __ATOMIC_RELAXED);
		for (unsigned i = 0; i < FUXI_METER_SLOTS; ++i)
			snap.done[i] = __atomic_load_n(&gMeterDone[i], __ATOMIC_RELAXED);
		__atomic_thread_fence(__ATOMIC_ACQUIRE);
		if (before == __atomic_load_n(&gMeterSeq, __ATOMIC_RELAXED))
			return SYSCTL_OUT(req, &snap, sizeof(snap));
	}
	return EAGAIN;
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, fb_meter, CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, fuxiFrameMeterRead, "S,fuxi_frame_meter_v1", "diagnostic presenter timestamps and counters");

/*
 * 录屏完整帧镜像通道：不录屏时 zero-overhead (0 us)；当 replayd 写入一对 1080x2400 BGRA IOSurface ID 后，
 * 内核在录屏期暂时回退全图层 6 核合成 (含 DPU 双管道 L0 视频 + L1 头像/评论区) 并镜像进闲置乒乓槽，
 * 原子翻转 front 与递增值 seq；若超过 5s 无读取/心跳则看门狗自动清零恢复原速 Direct/DualPipe。
 */
static uint32_t gRecWantSid[2];
static uint64_t gRecLastPingAbs;
static uint64_t gRecLastPubAbs;
static uint64_t gRecMinIntervalTicks;
static uint32_t gRecFrontIdx;
static uint32_t gRecSeq;
static uint32_t gRecBoundSid[2];
static MiniIOSurface * gRecSurf[2];
/* r862: GPU 零拷贝直写 gRecSurf[back] + 60Hz 弹性相位累加器 + 12ms fb_rec_seq 零误杀延后翻页状态机（全由叶子锁 gRecFlipLock 保护） */
static IOLock * gRecFlipLock;
static uint64_t gRecPhaseLastAbs;
static uint64_t gRecPhaseAcc;
static uint32_t gRecGpuPendingSlot = 0xffffffffu;
static uint64_t gRecGpuPendingAt;
static bool     gRecPendingFlipReady;
static uint32_t gRecPendingBack;
static uint32_t gRecReadSeq;
static uint32_t gRecReadCount;
static uint64_t gRecReadStartAbs;
static uint64_t gRec12msTicks;
static uint64_t gRec16_0msTicks;
static uint64_t gRec16_67msTicks;
static uint64_t gRec33_33msTicks;
static uint64_t gRec100msTicks;

static inline void
fbRecEnsureTicksLocked(void)
{
	if (gRec12msTicks == 0u) {
		nanoseconds_to_absolutetime(12000000ULL, &gRec12msTicks);
		nanoseconds_to_absolutetime(16000000ULL, &gRec16_0msTicks);
		nanoseconds_to_absolutetime(16666667ULL, &gRec16_67msTicks);
		nanoseconds_to_absolutetime(33333334ULL, &gRec33_33msTicks);
		nanoseconds_to_absolutetime(100000000ULL, &gRec100msTicks);
	}
}

static inline void
fbRecResetZeroCopy(void)
{
	if (gRecFlipLock == nullptr) {
		return;
	}
	IOLockLock(gRecFlipLock);
	gRecPhaseLastAbs = 0u;
	gRecPhaseAcc = 0u;
	gRecGpuPendingSlot = 0xffffffffu;
	gRecGpuPendingAt = 0u;
	gRecPendingFlipReady = false;
	gRecPendingBack = 0u;
	gRecReadSeq = 0u;
	gRecReadCount = 0u;
	gRecReadStartAbs = 0u;
	IOLockUnlock(gRecFlipLock);
}

static inline void
fbRecCommitPendingLocked(uint64_t now)
{
	const uint32_t rs = gRecPendingBack & 1u;
	__asm__ volatile("dsb sy" ::: "memory");
	__atomic_store_n(&gRecFrontIdx, rs, __ATOMIC_RELEASE);
	__atomic_add_fetch(&gRecSeq, 1u, __ATOMIC_RELEASE);
	const uint32_t bsid = __atomic_load_n(&gRecBoundSid[rs], __ATOMIC_RELAXED);
	if (bsid != 0u) {
		gShownSurface = bsid;
	}
	__atomic_store_n(&gRecLastPubAbs, now, __ATOMIC_RELEASE);
	gRecPendingFlipReady = false;
	gRecGpuPendingSlot = 0xffffffffu;
	gRecGpuPendingAt = 0u;
}

static inline void
fbRecFlipZeroCopy(uint32_t recBack)
{
	if (gRecFlipLock == nullptr) {
		return;
	}
	const uint64_t now = mach_absolute_time();
	const uint32_t rs = recBack & 1u;
	IOLockLock(gRecFlipLock);
	fbRecEnsureTicksLocked();
	const uint32_t curSeq = __atomic_load_n(&gRecSeq, __ATOMIC_ACQUIRE);
	const bool inConvert = (curSeq != 0u && gRecReadSeq == curSeq &&
	    gRecReadCount < 3u && (now - gRecReadStartAbs) < gRec12msTicks);
	if (inConvert) {
		/* replayd 正在对旧 front 跑 hmk_bgra_to_nv12_gpu：挂起翻槽直至第 3 次读取 (hr_stable) 或 12ms 超时，0 误杀 0 覆写 */
		gRecPendingBack = rs;
		gRecPendingFlipReady = true;
	} else {
		gRecPendingBack = rs;
		fbRecCommitPendingLocked(now);
	}
	IOLockUnlock(gRecFlipLock);
}

static inline void
fbRecPollPendingTimeout(void)
{
	if (gRecFlipLock == nullptr) {
		return;
	}
	IOLockLock(gRecFlipLock);
	if (gRecPendingFlipReady) {
		fbRecEnsureTicksLocked();
		const uint64_t now = mach_absolute_time();
		if ((now - gRecReadStartAbs) >= gRec12msTicks) {
			fbRecCommitPendingLocked(now);
		}
	}
	IOLockUnlock(gRecFlipLock);
}
class IOMobileFramebuffer;
static IOMobileFramebuffer * gPrimaryFB;
static uint32_t gRecSnapReqSeq;
static uint32_t gRecSnapDoneSeq;
static int gRecSnapLastErr;
static uint32_t gDirectSnapTargetSid;
static uint32_t gDirectSnapReqSeq;
static uint32_t gDirectSnapDoneSeq;
static int gDirectSnapLastErr;
/* === R916-REC-K1: Non-Blocking Steady-State Recording Init-Snap === */
static TUNABLE(uint32_t, gRecInitSnap, "rec_init_snap", 1);
static uint32_t gRecInitArmedSid[2];
static uint64_t gRecInitSnapTriggers;

static void fbRecTriggerInitSnapBridge(uint32_t w0, uint32_t w1);

static int
fbRecSidSysctl(__unused struct sysctl_oid *oidp, __unused void *arg1, int arg2, struct sysctl_req *req)
{
	const uint32_t idx = (arg2 != 0) ? 1u : 0u;
	int value = (int)__atomic_load_n(&gRecWantSid[idx], __ATOMIC_ACQUIRE);
	int error = sysctl_io_number(req, value, sizeof(value), &value, NULL);

	if (error != 0 || req->newptr == 0) {
		return error;
	}
	uint32_t sid = value > 0 ? (uint32_t)value : 0u;
	__atomic_store_n(&gRecWantSid[idx], sid, __ATOMIC_RELEASE);
	__atomic_store_n(&gRecLastPingAbs, mach_absolute_time(), __ATOMIC_RELEASE);
	const uint32_t w0 = __atomic_load_n(&gRecWantSid[0], __ATOMIC_ACQUIRE);
	const uint32_t w1 = __atomic_load_n(&gRecWantSid[1], __ATOMIC_ACQUIRE);
	fbRecTriggerInitSnapBridge(w0, w1);
	return 0;
}

static int
fbRecSeqSysctl(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	int value = 0;
	const bool recWant = (__atomic_load_n(&gRecWantSid[0], __ATOMIC_RELAXED) != 0u &&
	    __atomic_load_n(&gRecWantSid[1], __ATOMIC_RELAXED) != 0u);
	if (recWant && gRecFlipLock != nullptr) {
		const uint64_t now = mach_absolute_time();
		__atomic_store_n(&gRecLastPingAbs, now, __ATOMIC_RELEASE);
		IOLockLock(gRecFlipLock);
		fbRecEnsureTicksLocked();
		uint32_t seq = __atomic_load_n(&gRecSeq, __ATOMIC_ACQUIRE);
		if (seq != 0u && gRecReadSeq == seq && gRecReadCount < 3u &&
		    (now - gRecReadStartAbs) >= gRec12msTicks) {
			/* r862 修复 B: 上一拍提前退出未到 L537（已超 12ms 必为新一拍 L571）：有挂起新帧立即先翻再返回新 seq，零延迟零错相 */
			if (gRecPendingFlipReady) {
				fbRecCommitPendingLocked(now);
				seq = __atomic_load_n(&gRecSeq, __ATOMIC_ACQUIRE);
			} else {
				gRecReadStartAbs = now;
				gRecReadCount = 0u;
			}
		}
		value = (int)seq;
		if (seq != 0u) {
			if (gRecReadSeq != seq || gRecReadCount == 0u) {
				gRecReadSeq = seq;
				gRecReadStartAbs = now;
				gRecReadCount = 1u;
			} else {
				gRecReadCount++;
			}
			/* r862: 当 replayd 完成第 3 次读 (L537 hr_stable) 时，本次返回旧值 seq 让 hr_stable 100% 通过，同微秒立刻翻槽 */
			if (gRecPendingFlipReady && gRecReadCount >= 3u) {
				fbRecCommitPendingLocked(now);
			}
		}
		IOLockUnlock(gRecFlipLock);
	} else {
		value = (int)__atomic_load_n(&gRecSeq, __ATOMIC_ACQUIRE);
		if (__atomic_load_n(&gRecWantSid[0], __ATOMIC_RELAXED) != 0u ||
		    __atomic_load_n(&gRecWantSid[1], __ATOMIC_RELAXED) != 0u) {
			__atomic_store_n(&gRecLastPingAbs, mach_absolute_time(), __ATOMIC_RELEASE);
		}
	}
	return sysctl_io_number(req, value, sizeof(value), &value, NULL);
}

SYSCTL_PROC(_kern_hakios, OID_AUTO, fb_rec_sid0, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
    NULL, 0, fbRecSidSysctl, "I", "replayd double-buffer recording IOSurface ID slot 0");
SYSCTL_PROC(_kern_hakios, OID_AUTO, fb_rec_sid1, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
    NULL, 1, fbRecSidSysctl, "I", "replayd double-buffer recording IOSurface ID slot 1");
SYSCTL_UINT(_kern_hakios, OID_AUTO, fb_rec_front, CTLFLAG_RD | CTLFLAG_LOCKED, &gRecFrontIdx, 0,
    "active front index (0 or 1) of kernel-composed recording buffer");
SYSCTL_PROC(_kern_hakios, OID_AUTO, fb_rec_seq, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, fbRecSeqSysctl, "I", "monotonic frame counter for composed recording surface");

#define SWAP_QUEUE              3                       /* r814-tripleq: 3-deep non-blocking triple-buffer ring (fb_queue=2 rollback) */
static TUNABLE(uint32_t, gQueue, "fb_queue", 3);
static inline unsigned
swapQueue(void)
{
	return gQueue >= 1 && gQueue <= SWAP_QUEUE ? gQueue : 2;
}
/*
 * Boot-arg touch_lat=1: a line for every swap handed over ("tl: s ID at US") and for every frame
 * put on the panel ("tl: v ID ready US shown US done US": the GPU done with it, its beat come, the
 * pixels in the panel's memory), in microseconds of mach_absolute_time, for measuring how long a
 * touch takes to show (tools/latency.py; the touch's own lines: drivers/input/hakios.input.c).
 */
static TUNABLE(uint32_t, gTouchLat, "touch_lat", 0);

static inline uint64_t
micros(uint64_t absolute)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(absolute, &ns);
	return ns / 1000;
}

/*
 * Boot-arg fb_measure=1: how often the panel is really refreshed. The boot loader leaves the display controller running
 * and this driver only writes into the memory it scans, so fb_hz says how often frames are made, not how often the
 * panel shows one. The frame counter of the controller's DSI interface (SM7325's DPU: INTF_1 at 0x0ae36000,
 * INTF_FRAME_COUNT at 0xac, as Linux's catalogue for sc7280 has them) is read twice, a second apart, and the
 * difference printed. Reads only, once, a minute after the driver starts (what the kernel says in its first minute
 * does not come back with the phone's log), in a thread of its own; off by default.
 */
static TUNABLE(uint32_t, gMeasure, "fb_measure", 0);
#define DPU_SC7280_INTF1        0x0ae36000UL            /* SM7325 (sc7280): INTF_1, what the panel of redwood is on */
#define INTF_TIMING_ENGINE_EN   0x000
#define INTF_FRAME_COUNT        0x0ac
#define INTF_LINE_COUNT         0x0b0                   /* the line the interface is scanning (Linux's dpu_hw_intf.c) */
/*
 * Boot-arg fb_beam=0: frames written to the panel's memory whenever their beat comes, as before. The panel reads the
 * very memory this driver writes (one buffer, and it takes the scan 8.3 ms to read it, this driver 3 to write it): a
 * frame written across the line being read came out torn, a piece of the last frame and a piece of this one, moving
 * bands with doubled icons and text wherever something moved (3 November, seen on the phone and in screenshots).
 * Now each thread's share of the rows waits for the scan to have passed it and is written behind the line being read,
 * in time for the next scan to read all of the new frame: that scan shows the whole frame, nothing is ever read half
 * written. The line comes from the interface's own counter; reads only. It is looked at a minute after the driver
 * starts, with fb_measure's reads, and if it does not count as a line counter should, frames stay on their beat.
 */
static TUNABLE(uint32_t, gBeam, "fb_beam", 1);
extern "C" vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
static inline uint32_t refreshHz(void);

/*
 * Boot-arg fb_intf=PHYSICAL: the registers of the display interface the panel is on, for a port. Without it the SoC the kernel
 * was configured for says (hakios_kver, CONFIG_SOC): SM7325's address read on another SoC is somebody else's registers, or an
 * abort a minute after boot, so on a SoC not known here nothing is read and frames stay on their beat.
 */
static TUNABLE(uint64_t, gIntfPhysical, "fb_intf", 0);
static TUNABLE(uint32_t, gFuxiPanelProbe, "fuxi_panel_probe", 0);
static TUNABLE(uint32_t, gFuxiPanelBeam, "fuxi_panel_beam", 0);
static TUNABLE(uint32_t, gFuxiPanelHz, "fuxi_panel_hz", 0);
static TUNABLE(uint32_t, gFuxiScrollTrace, "fuxi_scroll_trace", 0);
static TUNABLE(uint32_t, gFuxiUpstreamTrace, "fuxi_upstream_trace", 0);
static TUNABLE(uint32_t, gFuxiMisrReference, "fuxi_misr_ref", 0);
static TUNABLE(uint32_t, gFuxiLinkStatus, "fuxi_link_status", 0);
static TUNABLE(uint32_t, gFuxiDpuFlip, "fuxi_dpu_flip", 1);
static TUNABLE(uint32_t, gFuxiDpuDual, "fuxi_dpu_dual", 1);
static TUNABLE(uint32_t, gFuxiDpuDirect, "fuxi_dpu_direct", 1);
static TUNABLE(uint32_t, gFuxiDpuSameFrameReuse, "dpu_same_frame_reuse", 1);
static TUNABLE(uint32_t, gFuxiDpuR929Slot4, "dpu_r929_slot4", 1);
static TUNABLE(uint32_t, gFuxiK46NoScaleGuard, "fuxi_k46_noscale_guard", 1);
static TUNABLE(uint32_t, gFuxiDpuRecDual, "fuxi_dpu_rec_dual", 1);
static TUNABLE(uint32_t, gFuxiDpuR940K51, "fuxi_dpu_r940_k51", 1);
static uint64_t gK51FgKeepScreen;
static TUNABLE(uint32_t, gFuxiDpuR943K52, "fuxi_dpu_r943_k52", 1);
static hakios_r930_sid16_t gFuxiHkdpSids;
static uint64_t gK52RetainedL1Hits;
static uint64_t gK52SidFgRecov;
static uint64_t gK52ShellAbort;
static TUNABLE(uint32_t, gFuxiDpuR954K58, "fuxi_dpu_r954_k58", 1);
static uint64_t gK58StaleHk10Upgrade;
static uint64_t gK58K46HkdpReject;
static uint64_t gK58MidDrawAbort;
static uint64_t gK58L2UiRetainHits;
static TUNABLE(uint32_t, gFuxiDpuR955K59, "fuxi_dpu_r955_k59", 1);
static uint64_t gK59EmptyShellBlocked;
static uint64_t gK59ZeroTagHkdpHold;
static uint64_t gK59ReuseBySidHits;
static uint64_t gK59SettleRetainGuard;
static TUNABLE(uint32_t, gFuxiDpuOneShot, "fuxi_dpu_oneshot", 1);
static TUNABLE(uint32_t, gFuxiDpuK32, "fuxi_dpu_k32", 1);
static TUNABLE(uint32_t, gFuxiDpuK36, "fuxi_dpu_k36", 1);
static uint32_t fuxiDpuK36CrossOverUs = FUXI_DPU_TE_K36_CROSS_MIN_US;
static TUNABLE(uint32_t, gFuxiDpuK38, "fuxi_dpu_k38", 1);
static TUNABLE(uint32_t, gFuxiDpuK53, "fuxi_dpu_k53", 1);
static uint64_t fuxiDpuK38PorchHits;
static uint32_t fuxiDpuK53CleanStreak;
static TUNABLE(uint32_t, gFuxiFbCoh, "fuxi_fb_coh", 1);
extern "C" bool hakios_gpu_is_coherent(void) __attribute__((weak));
static constexpr uint64_t kFuxiIntf1 = 0x0ae36000;
static constexpr uint64_t kFuxiMdp = 0x0ae01000;
static constexpr uint64_t kFuxiDpuVig0Phys = kFuxiMdp + 0x4000u;
static constexpr uint64_t kFuxiDpuCtl0Phys = kFuxiMdp + 0x15000u;
static constexpr uint64_t kFuxiDpuDma0Phys = kFuxiMdp + 0x24000u;
static constexpr uint64_t kFuxiDpuLm0Phys  = kFuxiMdp + 0x44000u;
static constexpr uint32_t kFuxiDpuFlushVig0 = (1u << 0);
static constexpr uint32_t kFuxiDpuFlushLm0  = (1u << 6);
static constexpr uint32_t kFuxiDpuFlushDma0 = (1u << 11);
static constexpr uint32_t kFuxiDpuFlushCtl  = (1u << 17);
static constexpr uint32_t kFuxiDpuFlushBusyMask =
    kFuxiDpuFlushVig0 | kFuxiDpuFlushLm0 | kFuxiDpuFlushDma0 | kFuxiDpuFlushCtl;
/* SM8550 cont_splash_region@0xB8000000 大小 43 MiB (0x2B00000)：4 槽 10 MiB 步长，单槽映射 0x9F8000 (9.97 MiB 覆盖 4352×2400 64B 对齐直扫)，Slot 3 尾址 0xBA7F8000 距上界 0xBAB00000 仍余 3.03 MiB 安全垫 */
static constexpr uint32_t kFuxiDpuBufPhys[4] = { 0xB8000000u, 0xB8A00000u, 0xB9400000u, 0xB9E00000u };
static constexpr uint32_t kFuxiDpuStdStride = 0x10e0u;      /* 4320 B (1080×4) 传统/UEFI 步长 */
static constexpr uint32_t kFuxiDpuDirectStride = 0x1100u;   /* 4352 B (64B 对齐) r863 全 4 槽 + DPU 永恒唯一运行步长 */
static constexpr uint32_t kFuxiDpuFrameBytes = 1080u * 2400u * 4u;
static constexpr uint32_t kFuxiDpuDirectFrameBytes = kFuxiDpuDirectStride * 2400u; /* 10,444,800 B (0x9F6000 <= kFuxiDpuMapBytes) */
static constexpr uint32_t kFuxiDpuMapBytes = 0x009F8000u;   /* 16KB 对齐向上取整 >= 4352×2400 (10,444,800) 且 < 10 MiB */
static constexpr unsigned kDpuTop0Status = 0x014, kDpuTop0Enable = 0x010;
static constexpr unsigned kFuxiDsiFifo = 0x00c;
static constexpr uint64_t kFuxiDsi0 = 0x0ae94000;
static constexpr unsigned kFuxiDsiStatus = 0x008;
static constexpr unsigned kIntfTearEnable = 0x284, kIntfAutoRefresh = 0x2b4;
static constexpr unsigned kIntfTearReadLine = 0x2b0;
/* INTF MISR offsets and single-frame free-run config from Linux v6.12 DPU. */
static constexpr unsigned kIntfMisrControl = 0x180, kIntfMisrSignature = 0x184;
static constexpr uint32_t kMisrEnable = 1u << 8, kMisrValid = 1u << 9, kMisrClear = 1u << 10;
static constexpr uint32_t kIntfMisrConfig = (1u << 31) | (1u << 24) | kMisrEnable | 1u;
static IOMemoryMap *fuxiPanelIntfMap, *fuxiPanelDsiMap, *fuxiPanelMdpMap;
static IOMemoryMap *fuxiDpuVig0Map, *fuxiDpuCtl0Map, *fuxiDpuDma0Map, *fuxiDpuLm0Map;
static IOMemoryMap *fuxiDpuBuf0Map, *fuxiDpuBuf1Map, *fuxiDpuBuf2Map, *fuxiDpuBuf3Map;
static uint8_t *fuxiDpuBuf[4];
static uint32_t fuxiDpuSlotStride[4] = {
	kFuxiDpuStdStride, kFuxiDpuStdStride, kFuxiDpuStdStride, kFuxiDpuStdStride
};
static uint32_t fuxiDpuGpuLeaseMask;   /* AdrenoZero-Direct GPU 租用中物理槽位图 (bit 0..3)，纳入统一 0 撞槽 */
static uint32_t fuxiDpuCpuWriteMask;   /* r863: CPU 在途占槽位图 (bit 0..3)，归 fuxiPanelLock 保护，根治 CPU/GPU 同槽并发撞写 */

/* r864 M3: 8 槽无锁真实显示表面白名单（由 present() 登记 layer 0/1 sid，彻底杜绝 Metal screen_shadow 劫持多任务黑卡片） */
static uint32_t gFuxiDisplaySids[8];
static uint32_t gFuxiDisplaySidNext;
static hakios_r930_sid16_t gFuxiPrescaledSids;
static uint64_t gK46PrescaleRescueCount;
static uint64_t gK46RecDualHits;
static uint64_t gK46RecDualSkip;
static uint64_t gK46RecDualLastUs;
static bool gK46RecDualActiveNow;
static bool __attribute__((noinline)) HAKIOS_R930_DPU_NOFP
fuxiK46ShouldRescuePrescaled(MiniIOSurface * s, uint32_t panelW, uint32_t panelH,
    uint32_t dispW, uint32_t dispH);

static inline void
fuxiFbNoteDisplaySid(uint32_t sid)
{
	if (sid == 0u) {
		return;
	}
	for (uint32_t i = 0u; i < 8u; i++) {
		if (__atomic_load_n(&gFuxiDisplaySids[i], __ATOMIC_RELAXED) == sid) {
			return;
		}
	}
	const uint32_t idx = __atomic_fetch_add(&gFuxiDisplaySidNext, 1u, __ATOMIC_RELAXED) & 7u;
	__atomic_store_n(&gFuxiDisplaySids[idx], sid, __ATOMIC_RELEASE);
}

extern "C" void hakios_launch_wf_note_frame(void) __attribute__((weak));

extern "C" bool
hakios_fuxi_fb_is_display_sid(uint32_t sid)
{
	if (sid == 0u) {
		return false;
	}
	for (uint32_t i = 0u; i < 8u; i++) {
		if (__atomic_load_n(&gFuxiDisplaySids[i], __ATOMIC_ACQUIRE) == sid) {
			return true;
		}
	}
	return false;
}
static uint64_t fuxiDpuGpuLeaseAt[4];  /* 各槽租出时间戳，用于 100ms 防泄漏自动回收 */
static uint32_t fuxiDpuGpuLeaseGen[4]; /* 各槽当前有效租约令牌，严防陈旧/过期标签误翻页 */
static uint32_t fuxiDpuGpuLeaseNextGen;
static uint32_t fuxiDpuGpuLeaseCursor;
static bool fuxiDpuDirectAllow = true; /* 录屏/滚动跟踪开启时自动置 false，无缝回退 HK10 */
static uint32_t fuxiDpuBufCount;       /* 0=单缓冲回退, 2=硬件双缓冲降级, 3=硬件三缓冲 Mailbox (Slot 0..2; Slot 3 解耦独立映射供双管道与 Direct v2 4槽) */
static uint32_t fuxiDpuFlipMode;       /* 0=单缓冲回退, 1=纯 CTL_FLUSH(BIT0), 2=CTL_FLUSH(BIT0|BIT17)+CTL_START */
static uint32_t fuxiDpuFrontIdx;       /* 最新提交至 VIG0_SRC0 的物理槽索引 (0..3) */
static uint32_t fuxiDpuScanIdx;        /* 当前确认正由 DPU VIG0 扫描的物理槽索引 */
static uint32_t fuxiDpuHoldIdx;        /* Mailbox 替换瞬间被换下的旧待翻页（防 TE 边沿竞态覆写，0xffffffff 表示无） */
static uint32_t fuxiDpuPendingIdx;     /* 异步 1 槽 FIFO 待翻页 VIG0 槽索引（0xffffffff 表示无） */
static bool fuxiDpuDualReady;          /* AdrenoZero-DPU 双管道 (VIG0+DMA0->LM0) 开机握手验证通过标志 */
static bool fuxiDpuDualOn;             /* 硬件当前是否已挂载 DMA0 双管道（仅 fuxiPanelLock 下读写） */
static uint32_t fuxiDpuOrigCtlLayer0;  /* 开机 CTL0_LAYER0 原值（用于切回单管道与关机复原） */
static uint32_t fuxiDpuOrigFetchAct;   /* 开机 CTL0_FETCH_PIPE_ACTIVE 原值（真机 0x10000） */
static uint32_t fuxiDpuOrigLmBlendOp;  /* 开机 LM0 目标 stage BLEND_OP 原值（真机 0x400） */
static uint32_t fuxiDpuOrigLmConstAlpha; /* 开机 LM0 目标 stage CONST_ALPHA 原值（真机 0xff0000） */
static uint32_t fuxiDpuDmaMix;         /* DMA0 挂载级（动态推导 vigMix + 1，真机 6 = STAGE_4） */
static uint32_t fuxiDpuLmBlendOff;     /* LM0 对应 DMA0 级混合寄存器偏移（真机 0x80 = BLEND4） */
static uint32_t fuxiDpuDmaFrontIdx;    /* 最新提交至 DMA0_SRC0 的物理槽索引（0xffffffff 表示单管道未用） */
static uint32_t fuxiDpuDmaScanIdx;     /* 当前确认正由 DPU DMA0 扫描的物理槽索引 */
static uint32_t fuxiDpuDmaHoldIdx;     /* 替换瞬间被换下的旧 DMA0 槽索引 */
static uint32_t fuxiDpuDmaPendingIdx;  /* 异步 FIFO 待翻页 DMA0 槽索引（0xffffffff 表示该帧切回/保持单管道） */
static uint32_t fuxiDpuDualBgSlot;     /* 当前有效的双管道底图槽（0..3；0xffffffff 表示需重立底图） */
static uint32_t fuxiDpuDualFgSlot;     /* r880: 当前有效的双管道 HKDP 前景槽（0..3；0xffffffff 表示无，仅 fuxiPanelLock 下读写） */
static uint32_t fuxiDpuDualFgSid;      /* r880: 对应 surfaces[1] IOSurface ID */
static uint32_t fuxiDpuDualFgGen;      /* r880: 对应已消费 HKDP 租约代号 */
static bool fuxiDpuFlipThreadRunning;  /* 异步翻页线程活跃标志 */
static bool fuxiDpuFlipThreadStop;     /* 异步翻页线程安全退出标志 */
static uint32_t fuxiDpuInFlight;       /* 正在无锁写入后台缓冲的帧计数，用于关机安全释放零 UAF */
static bool fuxiDpuStopping;
static uint64_t fuxiDpuFlips, fuxiDpuWaits, fuxiDpuReplaced, fuxiDpuTimeouts, fuxiDpuFifoSaved;
static uint64_t fuxiDpuDualHits, fuxiDpuDualBgReuse, fuxiDpuDualFgReuse, fuxiDpuDualFallbacks, fuxiDpuDualUsSum, fuxiDpuDualHdrBg;
static uint64_t fuxiDpuDualTagRefresh, fuxiDpuNativeFgHits, fuxiDpuNativeFgSkip;

static hakios_r925_dpu_last_fg_t fuxiDpuLastHkdpFg = { HAKIOS_R925_DPU_SLOT_NONE, 0u, 0u };
static hakios_r929_dpu_slot_table_t fuxiDpuSlotHkdpMeta;
static uint32_t fuxiDpuSwapQueuedGen[4];
static uint64_t fuxiDpuLastFgHits;
static uint64_t fuxiDpuDirectReused;
static uint8_t * gFuxiNativeLayer1Alt;
static bool gFuxiNativeLayer1AltTried;
static hakios_r929_fg_cache_t gFuxiFgCache;

static inline void
fuxiDpuClearDualFgLocked(void)
{
	fuxiDpuDualFgSlot = 0xffffffffu;
	fuxiDpuDualFgSid = 0u;
	fuxiDpuDualFgGen = 0u;
}

static inline void
fuxiDpuClearLastHkdpFgLocked(void)
{
	hakios_r925_dpu_last_fg_clear(&fuxiDpuLastHkdpFg);
	hakios_r929_dpu_slot_table_clear(&fuxiDpuSlotHkdpMeta);
}

static inline void
fuxiDpuInvalidateLastHkdpFgSlotLocked(uint32_t slot)
{
	hakios_r925_dpu_last_fg_invalidate_slot(&fuxiDpuLastHkdpFg, slot);
	hakios_r929_dpu_slot_table_invalidate(&fuxiDpuSlotHkdpMeta, slot);
}

static inline uint32_t HAKIOS_R940_K51_NOFP
fuxiDpuFgPreserveMaskLocked(void)
{
	const uint32_t baseMask = (gFuxiDpuR929Slot4 != 0u)
	    ? hakios_r929_dpu_slot_table_preserve_mask(&fuxiDpuSlotHkdpMeta)
	    : ((fuxiDpuLastHkdpFg.slot < 4u && fuxiDpuLastHkdpFg.sid != 0u) ? (1u << fuxiDpuLastHkdpFg.slot) : 0u);
	return hakios_r940_k51_augment_preserve_mask(
	    gFuxiDpuR940K51 != 0u, baseMask,
	    fuxiDpuDualFgSlot, fuxiDpuDualFgSid, fuxiDpuDualFgGen,
	    fuxiDpuLastHkdpFg.slot, fuxiDpuLastHkdpFg.sid, fuxiDpuLastHkdpFg.gen);
}
static uint64_t fuxiDpuFlipPredSleeps, fuxiDpuFlipFinePolls;
static vm_offset_t gFuxiFlipBeamIntf;
static uint32_t gFuxiFlipBeamLines;
static uint32_t gFuxiFlipBeamPeriodUs;
static uint64_t fuxiDpuDirectHits, fuxiDpuDirectDualFgHits, fuxiDpuDirectFallbacks;
static uint64_t fuxiDpuDirectLeases, fuxiDpuDirectExpired, fuxiDpuDirectSkipped, fuxiDpuDirectUsSum;
static uint64_t fuxiDpuRepLineSum;
static uint32_t fuxiDpuRepLineCount, fuxiDpuRepLineMin, fuxiDpuRepLineMax;
static IOLock *fuxiPanelLock;
extern "C" bool hakios_gpu_wait_direct_slot(uint32_t slot, uint64_t milliseconds) __attribute__((weak));
extern "C" bool hakios_gpu_direct_slot_done(uint32_t slot) __attribute__((weak));
/* TUNABLE values are read-only after kernel startup. Keep the confirmed link mode separately. */
static bool fuxiPanel120Active;
static constexpr uint32_t kFuxiBrightnessMin = 4;
static constexpr uint32_t kFuxiBrightnessMax = 4095;
static constexpr uint32_t kFuxiBrightnessInit = 2050;
static uint32_t fuxiPanelBrightness = kFuxiBrightnessInit;
static uint32_t fuxiPanelDbv;
static uint64_t fuxiPanelBlLastTime;            /* 上次硬件 DSI 下发背光绝对时间（16ms 渐变节流防停屏风暴） */
static uint32_t fuxiPanelBlPendingDbv;          /* 待尾拍补发的目标 DBV（0 表示无），确保松手最后一拍 100% 必达 */
static thread_call_t fuxiPanelBlCall;           /* 20ms 单发尾拍兜底回调 */
static hakios_k57_panel_sm_t gFuxiPanelSleepSm;
static thread_call_t fuxiPanelSleepCall;
static thread_call_t fuxiLitIdleCall;
static bool fuxiPanelHwSleeping;
static bool fuxiPanelSlpinActive;
static bool fuxiLitAutoPaused;
static bool fuxiLitIdleTimerArmed;
static uint32_t gFuxiLitIdleGen;
static uint32_t gFuxiLitTouchSeq;
static uint32_t gFuxiLitExpectedTouchSeq;
static uint32_t fuxiLitSavedAuto = HAKIOS_K57_INTF_AUTO_REFRESH_DFLT;
static uint64_t gFuxiLitAutoPauses, gFuxiLitAutoResumes;
static void fuxiLitAutoResumeLocked(const char *reason);
static void fuxiLitIdleArmLocked(void);
extern "C" int hakios_fuxi_panel_is_lit_idle(void);
extern "C" int HAKIOS_K57_IO_NOFP __attribute__((noinline))
hakios_fuxi_panel_is_lit_idle(void)
{
	return (__atomic_load_n(&fuxiLitAutoPaused, __ATOMIC_ACQUIRE) &&
	    !__atomic_load_n(&fuxiPanelHwSleeping, __ATOMIC_ACQUIRE) &&
	    hakios_fb_panel_is_dark() == 0) ? 1 : 0;
}
static IOMemoryMap *fuxiPanelDispccMap;
static IOMemoryMap *fuxiPanelGccDispMap;
static bool fuxiDispClkGated;
static uint32_t fuxiPanelSleepBusy;
static uint32_t fuxiDispClkGatedAtomic;
static uint64_t fuxiPanelSlpinDoneAbs;
static uint64_t gFuxiK64TslpinWaits, gFuxiK64MidSleepAborts, gFuxiK64BlRaces, gFuxiK64DcsRetries, gFuxiK64PhyRetries;
static bool fuxiDispClkGateDisarmed;
static bool fuxiDispHfAxiGated;
static uint32_t fuxiDispSavedHfAxi;
static bool fuxiDsiPhyAsleep;
static bool fuxiDsiPhySleepDisarmed;
static uint32_t fuxiPhySavedClkCfg1, fuxiPhySavedRbuf, fuxiPhySavedCtrl0;
static uint32_t fuxiPhySavedPllCntrl, fuxiPhySavedLaneCtrl1, fuxiPhySavedSpare10, fuxiPhySavedSysMuxes;
static uint32_t fuxiDispSavedLaneCtrl;
static uint32_t fuxiDispSavedClkCtrl;
static uint32_t fuxiDispSavedCbcr[HAKIOS_K57_DISPCC_CBCR_COUNT];
static uint32_t fuxiDispGatedCbcrMask;
static constexpr uint32_t kFuxiDispCbcrOffs[HAKIOS_K57_DISPCC_CBCR_COUNT] = {
	HAKIOS_K57_DISPCC_PCLK0_OFF,
	HAKIOS_K57_DISPCC_BYTE0_OFF,
	HAKIOS_K57_DISPCC_BYTE0_INTF_OFF,
	HAKIOS_K57_DISPCC_ESC0_OFF,
	HAKIOS_K57_DISPCC_VSYNC_OFF,
	HAKIOS_K57_DISPCC_MDP_LUT_OFF,
	HAKIOS_K57_DISPCC_MDP_OFF,
};
extern "C" int hakios_fuxi_panel_is_sleeping(void);
extern "C" int HAKIOS_K57_IO_NOFP __attribute__((noinline))
hakios_fuxi_panel_is_sleeping(void)
{
	return (__atomic_load_n(&fuxiPanelHwSleeping, __ATOMIC_ACQUIRE) &&
	    __atomic_load_n(&fuxiPanelSlpinActive, __ATOMIC_ACQUIRE)) ? 1 : 0;
}

/*
 * 小米 13 三星 E6 OLED (xiaomi m3 38 0c 0a sec) 原厂 DTS 感知伽马映射表：
 * 对齐 bl-min=4 / init=307(37.5%) / dc-threshold=450(43.75%) / fac-max=2047(81.25%) / HBM=4095(100%)，
 * 根治 iOS 线性亮度值直写 0x51 导致低滑块刺眼且白烧 OLED 发光电流的问题（0 浮点、严格单调、绝不黑屏）。
 */
static constexpr uint16_t kFuxiBlCurve[17] = {
	4, 10, 28, 60, 115, 195, 307, 450, 640, 870, 1140, 1450, 1800, 2047, 2650, 3350, 4095
};

static inline uint32_t
fuxiMapBrightnessToDbv(uint32_t logical)
{
	if (logical <= kFuxiBrightnessMin) {
		return kFuxiBrightnessMin;
	}
	if (logical >= kFuxiBrightnessMax) {
		return kFuxiBrightnessMax;
	}
	const uint32_t span = kFuxiBrightnessMax - kFuxiBrightnessMin;
	const uint32_t scaled = (uint32_t)(((uint64_t)(logical - kFuxiBrightnessMin) * 16u * 256u) / span);
	const uint32_t idx = scaled >> 8;
	const uint32_t frac = scaled & 255u;
	if (idx >= 16u) {
		return kFuxiBlCurve[16];
	}
	const uint32_t lo = kFuxiBlCurve[idx];
	const uint32_t hi = kFuxiBlCurve[idx + 1u];
	return lo + (((hi - lo) * frac + 128u) >> 8);
}
/* INTF MISR runs only while the Fuxi replay is being recorded. */
static IOLock *fuxiMisrLock;
static uint32_t fuxiMisrSaved;
static bool fuxiMisrArmed;

struct FuxiMisrSample {
	FuxiScanPosition position;
	uint32_t checksum;
	bool valid;
};

static IOMemoryMap *
mapPanelRegisters(uint64_t phys)
{
	IODeviceMemory *memory = IODeviceMemory::withRange(phys & ~0x3fffULL, 0x4000);
	IOMemoryMap *map = memory ? memory->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
	if (memory) {
		memory->release();
	}
	return map;
}

static inline void
panelRegisterBarrier()
{
	__asm__ volatile("dsb osh" ::: "memory");
}

static bool
startFuxiMisr(vm_offset_t intf)
{
	if (fuxiMisrLock == nullptr) {
		return false;
	}
	IOLockLock(fuxiMisrLock);
	if (!__atomic_load_n(&fuxiPanel120Active, __ATOMIC_ACQUIRE)) {
		IOLockUnlock(fuxiMisrLock);
		return false;
	}
	auto regs = reinterpret_cast<volatile uint32_t *>(intf);
	const uint32_t original = regs[kIntfMisrControl / 4];

	/* The preboot display pipeline may already own this diagnostic register. */
	if (original & kMisrEnable) {
		IOLockUnlock(fuxiMisrLock);
		IOLog("[DEBUG-fuxi-intf-crc] existing producer, control=%#x\n", original);
		return false;
	}
	fuxiMisrSaved = original & ~(kMisrValid | kMisrClear);
	regs[kIntfMisrControl / 4] = kMisrClear;
	panelRegisterBarrier();
	regs[kIntfMisrControl / 4] = kIntfMisrConfig;
	panelRegisterBarrier();
	const auto control = regs[kIntfMisrControl / 4];
	__atomic_store_n(&fuxiMisrArmed, true, __ATOMIC_RELEASE);
	IOLockUnlock(fuxiMisrLock);
	IOLog("[DEBUG-fuxi-intf-crc] start control=%#x\n", control);
	return true;
}

static void
stopFuxiMisr(volatile uint32_t * regs)
{
	if (fuxiMisrLock == nullptr) {
		return;
	}
	IOLockLock(fuxiMisrLock);
	if (!__atomic_exchange_n(&fuxiMisrArmed, false, __ATOMIC_ACQ_REL)) {
		IOLockUnlock(fuxiMisrLock);
		return;
	}
	regs[kIntfMisrControl / 4] = fuxiMisrSaved;
	panelRegisterBarrier();
	const auto control = regs[kIntfMisrControl / 4];
	IOLockUnlock(fuxiMisrLock);
	IOLog("[DEBUG-fuxi-intf-crc] restore control=%#x\n", control);
}

/* Read TE line resets independently of the interface's frame count. */
static bool
verifyFuxiCadence(volatile const uint32_t *intf, uint32_t hz, const char *phase)
{
	uint32_t frame = intf[INTF_FRAME_COUNT / 4];
	uint32_t line = intf[kIntfTearReadLine / 4] & 0xffff;
	uint32_t wraps = 0;
	const auto start = mach_absolute_time();
	uint64_t elapsed = 0;
	uint32_t delta = 0;
	uint64_t panel = 0, fetch = 0;
	bool matches = false;
	const uint32_t minWraps = hz >= 100u ? 8u : 4u;
	do {
		IOSleep(1);
		const uint32_t next = intf[kIntfTearReadLine / 4] & 0xffff;
		wraps += next < line;
		line = next;
		elapsed = micros(mach_absolute_time() - start);
		/* 满足 >=70ms 且达最小帧数且已精确命中目标刷新率即早出（开机两次合计立省 ~350ms），极端相位自动续采至 250ms 兜底防误判回滚 */
		if (elapsed >= 70000ULL && wraps >= minWraps) {
			delta = intf[INTF_FRAME_COUNT / 4] - frame;
			panel = wraps * 1000000ULL / elapsed;
			fetch = delta * 1000000ULL / elapsed;
			matches = panel + 9 >= hz && panel <= hz + 9 &&
			    fetch + 9 >= hz && fetch <= hz + 9;
			if (matches) {
				break;
			}
		}
	} while (elapsed < 250000ULL);
	if (!matches) {
		delta = intf[INTF_FRAME_COUNT / 4] - frame;
		panel = elapsed != 0 ? (wraps * 1000000ULL / elapsed) : 0;
		fetch = elapsed != 0 ? (delta * 1000000ULL / elapsed) : 0;
		matches = panel + 9 >= hz && panel <= hz + 9 &&
		    fetch + 9 >= hz && fetch <= hz + 9;
	}
	IOLog("[DEBUG-fuxi-panel] %s want=%u sample_us=%llu te=%u frames=%u te_hz=%llu intf_hz=%llu verified=%u\n",
	    phase, hz, elapsed, wraps, delta, panel, fetch, matches);
	return matches;
}

/* SM8550 DSI0 v2.x command FIFO. The ABL link, DSC and clocks stay configured. */
static bool
sendFuxiPanelCommandsEx(volatile uint32_t *intf, volatile uint32_t *dsi,
    const uint32_t *words, unsigned count, const char *what, uint32_t value,
    bool lpMode, bool keepAutoPaused, uint32_t restoreAutoVal)
{
	constexpr unsigned ctrl = 0x004 / 4, status = kFuxiDsiStatus / 4;
	constexpr unsigned dmaCtrl = 0x03c / 4, dmaLen = 0x04c / 4;
	constexpr unsigned trigger = 0x084 / 4, swTrigger = 0x090 / 4, irq = 0x110 / 4;
	constexpr unsigned tpg = 0x15c / 4, fifo = 0x17c / 4, fifoReset = 0x1ec / 4;
	constexpr uint32_t statusBits = 0x51115501, dmaDone = 1, dmaError = 1u << 24;
	const auto autoRefresh = intf[kIntfAutoRefresh / 4];
	const auto version = dsi[0];
	const auto configuration = dsi[ctrl];
	const bool autoWasPaused = (autoRefresh & HAKIOS_K57_INTF_AUTO_REFRESH_EN) == 0u;
	// The panel uses four lanes in command mode with one transfer per TE (bit 31 may be paused while sleeping).
	if ((version >> 28) != 2 || (configuration & 0xf7) != 0xf5 ||
	    (autoRefresh & 0x7fffffffu) != 1u || !(intf[kIntfTearEnable / 4] & 1) || dsi[tpg] != 0) {
		IOLog("[DEBUG-fuxi-panel] command refused ver=%#x ctrl=%#x auto=%#x tear=%#x tpg=%#x\n",
		    version, configuration, autoRefresh, intf[kIntfTearEnable / 4], dsi[tpg]);
		return false;
	}
	if (!autoWasPaused) {
		intf[kIntfAutoRefresh / 4] = autoRefresh & 0x7fffffffu;
		panelRegisterBarrier();
	}
	/* 用 100us 精细睡眠取代粗粒度 IOSleep(1) (1ms+)，将单次背光/刷率命令暂停 AutoRefresh 阻断时长从 2~5ms 压至 ~0.2ms */
	for (unsigned i = 0; i < 200 && (dsi[status] & 0x1f); ++i) {
		delay_for_interval(100, NSEC_PER_USEC);
	}
	if ((intf[kIntfAutoRefresh / 4] >> 31) || (dsi[status] & 0x1f)) {
		IOLog("[DEBUG-fuxi-panel] pause failed auto=%#x status=%#x\n",
		    intf[kIntfAutoRefresh / 4], dsi[status]);
		if (!keepAutoPaused && !autoWasPaused) {
			intf[kIntfAutoRefresh / 4] = autoRefresh;
			panelRegisterBarrier();
		}
		return false;
	}

	const auto oldDma = dsi[dmaCtrl], oldLen = dsi[dmaLen], oldTrigger = dsi[trigger];
	const uint32_t irqMasks = dsi[irq] & ~statusBits;
	const auto resetFifo = [&] {
		dsi[fifoReset] = 1;
		panelRegisterBarrier();
		IODelay(1);
		dsi[fifoReset] = 0;
	};
	resetFifo();
	dsi[tpg] = 0x30006;   // custom command DMA pattern, FIFO source
	for (unsigned i = 0; i < count; ++i) {
		dsi[fifo] = words[i];
	}
	if ((count & 1u) != 0u) {
		dsi[fifo] = 0;        // odd number of command words, pad the hardware write to 64 bits
	}
	dsi[dmaCtrl] = (oldDma & ~0xe5000000U) | 0x10000000u | (lpMode ? HAKIOS_K57_DSI_DMA_LP_BIT : 0u);
	dsi[dmaLen] = count * (unsigned)sizeof(words[0]);
	dsi[trigger] = (oldTrigger & ~0x1000fU) | 4;
	dsi[irq] = irqMasks | dmaDone;
	panelRegisterBarrier();
	const bool doneCleared = (dsi[irq] & dmaDone) == 0;
	if (doneCleared) {
		dsi[swTrigger] = 1;
		panelRegisterBarrier();
	}
	uint32_t result = dsi[irq];
	for (unsigned i = 0; doneCleared && i < 500 && !(result & dmaDone); ++i) {
		IODelay(10);
		result = dsi[irq];
	}
	const auto dmaStatus = dsi[status];

	dsi[tpg] = 0;
	resetFifo();
	dsi[dmaLen] = oldLen;
	dsi[dmaCtrl] = oldDma;
	dsi[trigger] = oldTrigger;
	dsi[irq] = irqMasks | dmaDone;
	panelRegisterBarrier();
	if (keepAutoPaused) {
		intf[kIntfAutoRefresh / 4] = autoRefresh & 0x7fffffffu;
	} else {
		const uint32_t targetAuto = (restoreAutoVal & HAKIOS_K57_INTF_AUTO_REFRESH_EN)
		    ? restoreAutoVal : HAKIOS_K57_INTF_AUTO_REFRESH_DFLT;
		intf[kIntfAutoRefresh / 4] = targetAuto;
		__atomic_store_n(&fuxiLitAutoPaused, false, __ATOMIC_RELEASE);
	}
	panelRegisterBarrier();
	const bool accepted = doneCleared && (result & dmaDone) && !(result & dmaError) &&
	    !(dmaStatus & 0x2);
	IOLog("[DEBUG-fuxi-panel] %s=%u done=%u ver=%#x ctrl=%#x status=%#x intr=%#x trigger=%#x auto=%#x\n",
	    what, value, accepted, version, configuration, dmaStatus, result, oldTrigger, intf[kIntfAutoRefresh / 4]);
	return accepted;
}

static bool
sendFuxiPanelCommands(volatile uint32_t *intf, volatile uint32_t *dsi,
    const uint32_t *words, unsigned count, const char *what, uint32_t value)
{
	return sendFuxiPanelCommandsEx(intf, dsi, words, count, what, value, false, false, HAKIOS_K57_INTF_AUTO_REFRESH_DFLT);
}

static bool HAKIOS_K64_NOFP __attribute__((noinline))
sendFuxiPanelRateEx(volatile uint32_t *intf, volatile uint32_t *dsi,
    uint32_t hz, bool keepAutoPaused, uint32_t restoreAutoVal)
{
	uint32_t words[13];
	fuxiPanelRatePacket(hz, words);
	return sendFuxiPanelCommandsEx(intf, dsi, words, 13u, "fifo hz", hz, false, keepAutoPaused, restoreAutoVal);
}

static bool HAKIOS_K64_NOFP __attribute__((noinline))
sendFuxiPanelBrightnessEx(volatile uint32_t *intf, volatile uint32_t *dsi,
    uint32_t level, bool keepAutoPaused, uint32_t restoreAutoVal)
{
	const uint32_t clamped = level < kFuxiBrightnessMin ? kFuxiBrightnessMin :
	    (level > kFuxiBrightnessMax ? kFuxiBrightnessMax : level);
	uint32_t words[7];
	fuxiPanelBrightnessPacket(clamped, words);
	return sendFuxiPanelCommandsEx(intf, dsi, words, 7u, "bl lvl", clamped, false, keepAutoPaused, restoreAutoVal);
}

static bool HAKIOS_K64_NOFP __attribute__((noinline))
fuxiK64SendDcsRetryLocked(volatile uint32_t *intf, volatile uint32_t *dsi,
    uint32_t word, const char *whatHs, const char *whatLp, uint32_t value,
    bool keepAutoPaused, uint32_t restoreAutoVal)
{
	const uint32_t maxAtt = hakios_k64_dcs_max_attempts(gFuxiK64WakeResyncEnable != 0u);
	for (uint32_t a = 0u; a < maxAtt; ++a) {
		const bool useLp = hakios_k64_dcs_retry_use_lp(a);
		if (a > 0u) {
			gFuxiK64DcsRetries++;
			dsi[HAKIOS_K64_DSI_FIFO_RESET_OFF / 4u] = 1u;
			panelRegisterBarrier();
			IODelay(2);
			dsi[HAKIOS_K64_DSI_FIFO_RESET_OFF / 4u] = 0u;
			panelRegisterBarrier();
			IODelay(200);
		}
		if (sendFuxiPanelCommandsEx(intf, dsi, &word, 1u, useLp ? whatLp : whatHs, value,
		    useLp, keepAutoPaused, restoreAutoVal)) {
			return true;
		}
	}
	return false;
}

static bool
sendFuxiPanelRate(volatile uint32_t *intf, volatile uint32_t *dsi, uint32_t hz)
{
	uint32_t words[13];
	fuxiPanelRatePacket(hz, words);
	return sendFuxiPanelCommands(intf, dsi, words, 13, "fifo hz", hz);
}

static bool
sendFuxiPanelBrightness(volatile uint32_t *intf, volatile uint32_t *dsi, uint32_t level)
{
	const uint32_t clamped = level < kFuxiBrightnessMin ? kFuxiBrightnessMin :
	    (level > kFuxiBrightnessMax ? kFuxiBrightnessMax : level);
	uint32_t words[7];
	fuxiPanelBrightnessPacket(clamped, words);
	return sendFuxiPanelCommands(intf, dsi, words, 7, "bl lvl", clamped);
}

class AppleARMBacklight : public IOService {
	OSDeclareDefaultStructors(AppleARMBacklight);
	IOLock *fLock { nullptr };
	uint32_t fSetLogCount { 0 };
public:
	bool start(IOService *provider) override;
	void updateBrightnessProperty(uint32_t level);
	IOReturn setProperties(OSObject *properties) override;
};

OSDefineMetaClassAndStructors(AppleARMBacklight, IOService);

static AppleARMBacklight *gAppleARMBacklight;

void
AppleARMBacklight::updateBrightnessProperty(uint32_t level)
{
	const uint32_t clamped = level < kFuxiBrightnessMin ? kFuxiBrightnessMin :
	    (level > kFuxiBrightnessMax ? kFuxiBrightnessMax : level);
	if (fLock != nullptr) {
		IOLockLock(fLock);
	}
	OSDictionary *params = OSDictionary::withCapacity(2);
	OSDictionary *brightDict = OSDictionary::withCapacity(3);
	if (params && brightDict) {
		OSNumber *minNum = OSNumber::withNumber(kFuxiBrightnessMin, 32);
		OSNumber *maxNum = OSNumber::withNumber(kFuxiBrightnessMax, 32);
		OSNumber *valNum = OSNumber::withNumber(clamped, 32);
		if (minNum && maxNum && valNum) {
			brightDict->setObject("min", minNum);
			brightDict->setObject("max", maxNum);
			brightDict->setObject("value", valNum);
			params->setObject("brightness", brightDict);
			setProperty("IODisplayParameters", params);
		}
		OSSafeReleaseNULL(minNum);
		OSSafeReleaseNULL(maxNum);
		OSSafeReleaseNULL(valNum);
	}
	OSSafeReleaseNULL(brightDict);
	OSSafeReleaseNULL(params);
	if (fLock != nullptr) {
		IOLockUnlock(fLock);
	}
}

bool
AppleARMBacklight::start(IOService *provider)
{
	if (!IOService::start(provider)) {
		return false;
	}
	fLock = IOLockAlloc();
	setName("backlight");
	setProperty("backlight-control", kOSBooleanTrue);
	setProperty("NativeSandboxGrantProcess", "backboardd");
	updateBrightnessProperty(__atomic_load_n(&fuxiPanelBrightness, __ATOMIC_ACQUIRE));
	registerService();
	IOLog("AppleARMBacklight: registered (init brightness=%u)\n",
	    __atomic_load_n(&fuxiPanelBrightness, __ATOMIC_ACQUIRE));
	return true;
}

static void
fuxiPanelBlFlushCallback(thread_call_param_t param0 __unused, thread_call_param_t param1 __unused)
{
	if (!__atomic_load_n(&fuxiPanel120Active, __ATOMIC_ACQUIRE) || fuxiPanelLock == nullptr) {
		return;
	}
	IOLockLock(fuxiPanelLock);
	const uint32_t pending = fuxiPanelBlPendingDbv;
	fuxiPanelBlPendingDbv = 0;
	if (__atomic_load_n(&fuxiPanel120Active, __ATOMIC_ACQUIRE) &&
	    !__atomic_load_n(&fuxiPanelHwSleeping, __ATOMIC_ACQUIRE) &&
	    !hakios_k64_bl_mmio_blocked(gFuxiK64PanelGuardEnable != 0u, gFuxiPanelSleepSm.state,
	        __atomic_load_n(&fuxiPanelHwSleeping, __ATOMIC_ACQUIRE), fuxiDispClkGated) &&
	    fuxiPanelIntfMap != nullptr && fuxiPanelDsiMap != nullptr &&
	    pending >= kFuxiBrightnessMin && pending <= kFuxiBrightnessMax &&
	    __atomic_load_n(&fuxiPanelDbv, __ATOMIC_ACQUIRE) != pending) {
		fuxiLitAutoResumeLocked("bl_cb");
		auto intf = reinterpret_cast<volatile uint32_t *>(fuxiPanelIntfMap->getVirtualAddress() + 0x2000);
		auto dsi = reinterpret_cast<volatile uint32_t *>(fuxiPanelDsiMap->getVirtualAddress());
		if (sendFuxiPanelBrightness(intf, dsi, pending)) {
			__atomic_store_n(&fuxiPanelDbv, pending, __ATOMIC_RELEASE);
			fuxiPanelBlLastTime = mach_absolute_time();
		}
	}
	IOLockUnlock(fuxiPanelLock);
}

static int
fuxiApplyPanelBrightness(uint32_t level, bool syncBacklightProp)
{
	const uint32_t want = level < kFuxiBrightnessMin ? kFuxiBrightnessMin :
	    (level > kFuxiBrightnessMax ? kFuxiBrightnessMax : level);
	const uint32_t dbv = fuxiMapBrightnessToDbv(want);
	const bool active = __atomic_load_n(&fuxiPanel120Active, __ATOMIC_ACQUIRE);
	if (want > kFuxiBrightnessMin &&
	    (hakios_fb_panel_is_dark() != 0 || __atomic_load_n(&fuxiPanelHwSleeping, __ATOMIC_ACQUIRE))) {
		hakios_fb_panel_wake("brightness");
	}

	if (active && fuxiPanelLock != nullptr) {
		IOLockLock(fuxiPanelLock);
		if (!__atomic_load_n(&fuxiPanel120Active, __ATOMIC_ACQUIRE) ||
		    fuxiPanelIntfMap == nullptr || fuxiPanelDsiMap == nullptr) {
			IOLockUnlock(fuxiPanelLock);
			return ENODEV;
		}
		if (hakios_k57_panel_should_defer_bl(&gFuxiPanelSleepSm, want, kFuxiBrightnessMin) ||
		    (want <= kFuxiBrightnessMin && hakios_k64_bl_mmio_blocked(gFuxiK64PanelGuardEnable != 0u,
		        gFuxiPanelSleepSm.state, __atomic_load_n(&fuxiPanelHwSleeping, __ATOMIC_ACQUIRE), fuxiDispClkGated))) {
			fuxiPanelBlPendingDbv = 0;
			__atomic_store_n(&fuxiPanelBrightness, want, __ATOMIC_RELEASE);
			IOLockUnlock(fuxiPanelLock);
			if (syncBacklightProp && gAppleARMBacklight != nullptr) {
				gAppleARMBacklight->updateBrightnessProperty(want);
			}
			return 0;
		}
		if (hakios_k64_bl_mmio_blocked(gFuxiK64PanelGuardEnable != 0u, gFuxiPanelSleepSm.state,
		    __atomic_load_n(&fuxiPanelHwSleeping, __ATOMIC_ACQUIRE), fuxiDispClkGated)) {
			/* R959-K64D: NEVER write DSI0/INTF MMIO while panel is sleeping or clock-gated! Unlock -> wake -> re-lock. */
			gFuxiK64BlRaces++;
			IOLockUnlock(fuxiPanelLock);
			hakios_fb_panel_wake("brightness_race");
			IOLockLock(fuxiPanelLock);
			if (!__atomic_load_n(&fuxiPanel120Active, __ATOMIC_ACQUIRE) ||
			    fuxiPanelIntfMap == nullptr || fuxiPanelDsiMap == nullptr ||
			    hakios_k64_bl_mmio_blocked(gFuxiK64PanelGuardEnable != 0u, gFuxiPanelSleepSm.state,
			        __atomic_load_n(&fuxiPanelHwSleeping, __ATOMIC_ACQUIRE), fuxiDispClkGated)) {
				fuxiPanelBlPendingDbv = 0;
				__atomic_store_n(&fuxiPanelBrightness, want, __ATOMIC_RELEASE);
				IOLockUnlock(fuxiPanelLock);
				return 0;
			}
		}
		fuxiLitAutoResumeLocked("bl");
		const uint32_t curDbv = __atomic_load_n(&fuxiPanelDbv, __ATOMIC_ACQUIRE);
		if (curDbv != dbv) {
			const uint64_t now = mach_absolute_time();
			uint64_t minGap = 0;
			nanoseconds_to_absolutetime(16ULL * NSEC_PER_MSEC, &minGap);
			const uint32_t diff = dbv > curDbv ? (dbv - curDbv) : (curDbv - dbv);
			const bool isEndpoint = (dbv <= kFuxiBrightnessMin || dbv >= kFuxiBrightnessMax);
			const bool sendNow = isEndpoint || fuxiPanelBlLastTime == 0 ||
			    (now - fuxiPanelBlLastTime >= minGap) || diff >= 64u || fuxiPanelBlCall == nullptr;
			if (sendNow) {
				fuxiPanelBlPendingDbv = 0;
				auto intf = reinterpret_cast<volatile uint32_t *>(fuxiPanelIntfMap->getVirtualAddress() + 0x2000);
				auto dsi = reinterpret_cast<volatile uint32_t *>(fuxiPanelDsiMap->getVirtualAddress());
				const bool ok = sendFuxiPanelBrightness(intf, dsi, dbv);
				if (!ok) {
					IOLockUnlock(fuxiPanelLock);
					return EIO;
				}
				__atomic_store_n(&fuxiPanelDbv, dbv, __ATOMIC_RELEASE);
				fuxiPanelBlLastTime = mach_absolute_time();
			} else {
				/* 高频连续渐变 (<16ms 且非端点微小步进) 合并下发并挂 20ms 尾拍回调，
				 * 彻底根治 317 次背光停屏风暴锁死 DPU 翻页，同时保证松手最终目标 DBV 100% 必达不漏设 */
				uint64_t tailDelay = 0;
				nanoseconds_to_absolutetime(20ULL * NSEC_PER_MSEC, &tailDelay);
				fuxiPanelBlPendingDbv = dbv;
				thread_call_enter_delayed(fuxiPanelBlCall, now + tailDelay);
			}
		} else {
			fuxiPanelBlPendingDbv = 0;
		}
		__atomic_store_n(&fuxiPanelBrightness, want, __ATOMIC_RELEASE);
		IOLockUnlock(fuxiPanelLock);
	} else {
		__atomic_store_n(&fuxiPanelBrightness, want, __ATOMIC_RELEASE);
		__atomic_store_n(&fuxiPanelDbv, dbv, __ATOMIC_RELEASE);
	}
	if (want > kFuxiBrightnessMin && hakios_fb_panel_is_dark() != 0) {
		hakios_fb_panel_wake("brightness");
	}
	if (syncBacklightProp && gAppleARMBacklight != nullptr) {
		gAppleARMBacklight->updateBrightnessProperty(want);
	}
	return active ? 0 : ENODEV;
}

IOReturn
AppleARMBacklight::setProperties(OSObject *properties)
{
	OSDictionary *dict = OSDynamicCast(OSDictionary, properties);
	if (!dict) {
		return kIOReturnBadArgument;
	}
	OSObject *obj = dict->getObject("brightness");
	if (!obj) {
		if (OSDictionary *dp = OSDynamicCast(OSDictionary, dict->getObject("IODisplayParameters"))) {
			obj = dp->getObject("brightness");
		}
	}
	if (OSDictionary *bdict = OSDynamicCast(OSDictionary, obj)) {
		obj = bdict->getObject("value");
	}
	OSNumber *num = OSDynamicCast(OSNumber, obj);
	if (!num) {
		if (dict->getObject("FadePeriod") || dict->getObject("commit")) {
			return kIOReturnSuccess;
		}
		return kIOReturnUnsupported;
	}
	uint32_t want = num->unsigned32BitValue();
	if (want < kFuxiBrightnessMin) {
		want = kFuxiBrightnessMin;
	} else if (want > kFuxiBrightnessMax) {
		want = kFuxiBrightnessMax;
	}
	int err = fuxiApplyPanelBrightness(want, true);
	if (fSetLogCount < 24) {
		fSetLogCount++;
		IOLog("AppleARMBacklight::setProperties brightness=%u -> dbv=%u (err=%d)\n",
		    want, fuxiMapBrightnessToDbv(want), err);
	}
	return (err == EIO) ? kIOReturnError : kIOReturnSuccess;
}

static void
startAppleARMBacklight(IOService *fallbackParent)
{
	if (gAppleARMBacklight != nullptr) {
		return;
	}
	AppleARMBacklight *bl = new AppleARMBacklight;
	if (!bl) {
		return;
	}
	IOService *host = fallbackParent ? fallbackParent->getProvider() : nullptr;
	if (!host) {
		host = fallbackParent;
	}
	if (bl->init(nullptr) && host != nullptr && bl->attach(host)) {
		if (bl->start(host)) {
			gAppleARMBacklight = bl;
		} else {
			bl->detach(host);
		}
	}
	bl->release();
}

static int
fuxiBrightnessSysctl(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2,
    struct sysctl_req *req)
{
	const bool active = __atomic_load_n(&fuxiPanel120Active, __ATOMIC_ACQUIRE);
	int value = active ? (int)__atomic_load_n(&fuxiPanelBrightness, __ATOMIC_ACQUIRE) : -1;
	int error = sysctl_io_number(req, value, sizeof(value), &value, NULL);

	if (error != 0 || req->newptr == 0) {
		return error;
	}
	if (!active || fuxiPanelLock == nullptr) {
		return ENODEV;
	}
	const uint32_t want = value < (int)kFuxiBrightnessMin ? kFuxiBrightnessMin :
	    (value > (int)kFuxiBrightnessMax ? kFuxiBrightnessMax : (uint32_t)value);
	int applyErr = fuxiApplyPanelBrightness(want, true);
	return applyErr;
}

SYSCTL_PROC(_kern_hakios, OID_AUTO, fuxi_brightness, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
    NULL, 0, fuxiBrightnessSysctl, "I", "Xiaomi 13 panel MIPI DCS 0x51 brightness (4..4095), or -1 if inactive");

/* 100% 纯只读 SM8550 DPU v9.0 SSPP/CTL 探针（16KB 页对齐、零写入）：确认在用 SSPP_SRC0_ADDR 与 CTL，为 r394 硬件双缓冲零撕裂翻页提供实证 */
static void
probeFuxiDpuPipes(void)
{
	static const uint32_t ssppOffs[] = {
		0x4000u, 0x6000u, 0x8000u, 0xa000u,
		0x24000u, 0x26000u, 0x28000u, 0x2a000u, 0x2c000u, 0x2e000u
	};
	for (unsigned i = 0; i < sizeof(ssppOffs) / sizeof(ssppOffs[0]); i++) {
		const uint64_t phys = kFuxiMdp + ssppOffs[i];
		IOMemoryMap * map = mapPanelRegisters(phys);
		if (!map) {
			continue;
		}
		auto regs = reinterpret_cast<volatile const uint32_t *>(map->getVirtualAddress() + (phys & 0x3fffULL));
		const uint32_t srcSize = regs[0x00u / 4u];
		const uint32_t outSize = regs[0x0cu / 4u];
		const uint32_t src0 = regs[0x14u / 4u];
		const uint32_t stride = regs[0x24u / 4u];
		const uint32_t fmt = regs[0x30u / 4u];
		map->release();
		if (src0 != 0 || srcSize != 0) {
			IOLog("[fuxi-dpu-probe] sspp[%u] off=%#x src0=%#x size=%#x out=%#x stride=%#x fmt=%#x\n",
			    i, ssppOffs[i], src0, srcSize, outSize, stride, fmt);
		}
	}
	for (unsigned c = 0; c < 6u; c++) {
		const uint32_t off = 0x15000u + c * 0x1000u;
		const uint64_t phys = kFuxiMdp + off;
		IOMemoryMap * map = mapPanelRegisters(phys);
		if (!map) {
			continue;
		}
		auto regs = reinterpret_cast<volatile const uint32_t *>(map->getVirtualAddress() + (phys & 0x3fffULL));
		const uint32_t top = regs[0x14u / 4u];
		const uint32_t flush = regs[0x18u / 4u];
		const uint32_t intfAct = regs[0xf4u / 4u];
		const uint32_t fetchAct = regs[0xfcu / 4u];
		map->release();
		if (intfAct != 0 || fetchAct != 0 || top != 0) {
			IOLog("[fuxi-dpu-probe] ctl%u off=%#x top=%#x flush=%#x intf_act=%#x fetch_act=%#x\n",
			    c, off, top, flush, intfAct, fetchAct);
		}
	}
	/* 100% 纯只读、严格 16KB 对齐 LM0 / CTL0_LAYER0 / DMA0 探针（零寄存器写入），为 r409 DPU 硬件双管道直扫混合奠基 */
	{
		const uint64_t ctl0Phys = kFuxiMdp + 0x15000u;
		const uint64_t dma0Phys = kFuxiMdp + 0x24000u;
		const uint64_t lm0Phys  = kFuxiMdp + 0x44000u;
		IOMemoryMap * mCtl = mapPanelRegisters(ctl0Phys);
		IOMemoryMap * mDma = mapPanelRegisters(dma0Phys);
		IOMemoryMap * mLm  = mapPanelRegisters(lm0Phys);
		if (mCtl && mDma && mLm) {
			auto ctl = reinterpret_cast<volatile const uint32_t *>(mCtl->getVirtualAddress() + (ctl0Phys & 0x3fffULL));
			auto dma = reinterpret_cast<volatile const uint32_t *>(mDma->getVirtualAddress() + (dma0Phys & 0x3fffULL));
			auto lm  = reinterpret_cast<volatile const uint32_t *>(mLm->getVirtualAddress()  + (lm0Phys  & 0x3fffULL));
			IOLog("[fuxi-dpu-lm-probe] ctl0(l0=%#x ext=%#x ext2=%#x ext3=%#x act=%#x) dma0(sz=%#x src0=%#x fmt=%#x) lm0(op=%#x out=%#x b0=%#x/%#x b1=%#x/%#x)\n",
			    ctl[0x00u / 4u], ctl[0x40u / 4u], ctl[0x70u / 4u], ctl[0xa0u / 4u], ctl[0xfcu / 4u],
			    dma[0x00u / 4u], dma[0x14u / 4u], dma[0x30u / 4u],
			    lm[0x00u / 4u], lm[0x04u / 4u], lm[0x20u / 4u], lm[0x24u / 4u], lm[0x38u / 4u], lm[0x3cu / 4u]);
		}
		OSSafeReleaseNULL(mLm);
		OSSafeReleaseNULL(mDma);
		OSSafeReleaseNULL(mCtl);
	}
}

static inline volatile uint32_t *
fuxiDpuVig0Regs(void)
{
	return reinterpret_cast<volatile uint32_t *>(fuxiDpuVig0Map->getVirtualAddress() + (kFuxiDpuVig0Phys & 0x3fffULL));
}

static inline volatile uint32_t *
fuxiDpuCtl0Regs(void)
{
	return reinterpret_cast<volatile uint32_t *>(fuxiDpuCtl0Map->getVirtualAddress() + (kFuxiDpuCtl0Phys & 0x3fffULL));
}

static inline volatile uint32_t *
fuxiDpuDma0Regs(void)
{
	return reinterpret_cast<volatile uint32_t *>(fuxiDpuDma0Map->getVirtualAddress() + (kFuxiDpuDma0Phys & 0x3fffULL));
}

static inline volatile uint32_t *
fuxiDpuLm0Regs(void)
{
	return reinterpret_cast<volatile uint32_t *>(fuxiDpuLm0Map->getVirtualAddress() + (kFuxiDpuLm0Phys & 0x3fffULL));
}

static inline void
fuxiDpuTriggerFlipLocked(uint32_t physAddr, uint32_t mode)
{
	auto vig0 = fuxiDpuVig0Regs();
	auto ctl0 = fuxiDpuCtl0Regs();
	vig0[0x14u / 4u] = physAddr;
	panelRegisterBarrier();
	if (mode == 2u) {
		ctl0[0x18u / 4u] = kFuxiDpuFlushVig0 | kFuxiDpuFlushCtl;
		panelRegisterBarrier();
		ctl0[0x1cu / 4u] = 0x1u;     /* CTL_START */
	} else {
		ctl0[0x18u / 4u] = kFuxiDpuFlushVig0;
	}
	panelRegisterBarrier();
}

/* AdrenoZero-DPU 统一单/双管道原子提交：同一次 CTL0_FLUSH 锁存 VIG0/DMA0 地址、步长 (0x10e0/0x1100) 及 LM0/CTL 拓扑切换，物理级 0 撕裂 0 错帧 */
/* r891 K28B-TE-Pace: physical DPU hardware flip interval counters (protected by fuxiPanelLock, 0 FP/SIMD) */
static uint64_t fuxiDpuTePacePrevAbs;
static uint32_t fuxiDpuTePaceWinN, fuxiDpuTePaceWinGt10, fuxiDpuTePaceWinGt16;
static uint64_t fuxiDpuTePaceTotN, fuxiDpuTePaceTotGt10, fuxiDpuTePaceTotGt16;
static uint32_t fuxiDpuTePacePrevFrame, fuxiDpuTePaceWinHwMiss;
static bool fuxiDpuTePaceHasPrevFrame;
static uint64_t fuxiDpuTePaceTotHwMiss;
static uint64_t fuxiDpuTePacePrevSkip;

static inline void
fuxiDpuApplyFrameLocked(uint32_t vigSlot, uint32_t dmaSlot, uint32_t mode)
{
	auto vig0 = fuxiDpuVig0Regs();
	auto ctl0 = fuxiDpuCtl0Regs();
	const bool wantDual = (dmaSlot < 4u && fuxiDpuDualReady &&
	    fuxiDpuDma0Map != nullptr && fuxiDpuLm0Map != nullptr);
	const bool topoChanged = (wantDual != fuxiDpuDualOn);

	vig0[0x14u / 4u] = kFuxiDpuBufPhys[vigSlot];
	vig0[0x24u / 4u] = fuxiDpuSlotStride[vigSlot];
	if (wantDual) {
		auto dma0 = fuxiDpuDma0Regs();
		dma0[0x14u / 4u] = kFuxiDpuBufPhys[dmaSlot];
		dma0[0x24u / 4u] = fuxiDpuSlotStride[dmaSlot];
		if (topoChanged) {
			auto lm0 = fuxiDpuLm0Regs();
			lm0[fuxiDpuLmBlendOff / 4u] = 0x00000600u; /* Premultiplied Over: FG*1 + BG*(1 - FG_pixel_alpha) */
			lm0[(fuxiDpuLmBlendOff + 0x04u) / 4u] = 0x00ff0000u;
			ctl0[0x00u / 4u] = (fuxiDpuOrigCtlLayer0 & ~(0x7u << 18)) | ((fuxiDpuDmaMix & 0x7u) << 18);
			ctl0[0xfcu / 4u] = fuxiDpuOrigFetchAct | 0x1u; /* BIT(0)=SSPP_DMA0 */
		}
	} else if (topoChanged) {
		ctl0[0x00u / 4u] = fuxiDpuOrigCtlLayer0;
		ctl0[0xfcu / 4u] = fuxiDpuOrigFetchAct;
	}
	panelRegisterBarrier();
	uint32_t flushMask = kFuxiDpuFlushVig0;
	if (topoChanged) {
		flushMask = kFuxiDpuFlushBusyMask;
	} else if (wantDual) {
		flushMask = kFuxiDpuFlushVig0 | kFuxiDpuFlushDma0 | (mode == 2u ? kFuxiDpuFlushCtl : 0u);
	} else if (mode == 2u) {
		flushMask = kFuxiDpuFlushVig0 | kFuxiDpuFlushCtl;
	}
	ctl0[0x18u / 4u] = flushMask;
	if (mode == 2u) {
		panelRegisterBarrier();
		ctl0[0x1cu / 4u] = 0x1u;
	}
	panelRegisterBarrier();
	fuxiDpuDualOn = wantDual;
	if (fuxiDpuFlips > 0ULL && fuxiDpuFlipMode != 0u && __atomic_load_n(&fuxiPanel120Active, __ATOMIC_ACQUIRE)) {
		const uint64_t flipNow = mach_absolute_time();
		const uint64_t curSkip = __atomic_load_n(&fuxiDpuDirectSkipped, __ATOMIC_RELAXED);
		const bool hadSkipGap = (gFuxiDpuK38 != 0u && curSkip != fuxiDpuTePacePrevSkip);
		fuxiDpuTePacePrevSkip = curSkip;
		if (hadSkipGap) {
			/* r901 K38A: 静态帧主动跳过后重置 te_pace 基线，杜绝假 gt16/hw_miss */
			fuxiDpuTePaceHasPrevFrame = false;
		} else if (fuxiDpuTePacePrevAbs != 0ULL && flipNow > fuxiDpuTePacePrevAbs) {
			const uint64_t dtUs = micros(flipNow - fuxiDpuTePacePrevAbs);
			if (dtUs > 0ULL && dtUs <= 50000ULL) {
				fuxiDpuTePaceWinN++;
				fuxiDpuTePaceTotN++;
				if (dtUs > 10000ULL) {
					fuxiDpuTePaceWinGt10++;
					fuxiDpuTePaceTotGt10++;
				}
				if (dtUs > 16670ULL) {
					fuxiDpuTePaceWinGt16++;
					fuxiDpuTePaceTotGt16++;
				}
				/* r896 K34C: 硬件 INTF_FRAME_COUNT 跨度 > 1 精确区分真 OLED 丢拍与提交相位抖动 */
				const vm_offset_t hwIntf = __atomic_load_n(&gFuxiFlipBeamIntf, __ATOMIC_ACQUIRE);
				if (hwIntf != 0) {
					const uint32_t curFrame = *(volatile const uint32_t *)(hwIntf + INTF_FRAME_COUNT);
					if (fuxiDpuTePaceHasPrevFrame) {
						const uint32_t fDelta = curFrame - fuxiDpuTePacePrevFrame;
						if (fDelta > 1u && fDelta <= 10u) {
							fuxiDpuTePaceWinHwMiss++;
							fuxiDpuTePaceTotHwMiss++;
						}
					}
					fuxiDpuTePacePrevFrame = curFrame;
					fuxiDpuTePaceHasPrevFrame = true;
				}
			} else {
				/* 超过 50ms 静默暂停后重置基线，避免把静态画面算作丢拍 */
				fuxiDpuTePaceHasPrevFrame = false;
			}
		}
		fuxiDpuTePacePrevAbs = flipNow;
	}
}

static bool
fuxiDpuWaitFlushClear(volatile uint32_t *ctl0, uint32_t maxUs, uint32_t mask = kFuxiDpuFlushVig0)
{
	for (uint32_t waited = 0; waited < maxUs; waited += 100u) {
		if ((ctl0[0x18u / 4u] & mask) == 0u) {
			return true;
		}
		IODelay(100);
	}
	return (ctl0[0x18u / 4u] & mask) == 0u;
}

static bool
fuxiDpuExpandStdToDirect(const uint8_t *src4320, uint8_t *dst4352)
{
	const uint32_t padBytes = kFuxiDpuDirectStride - kFuxiDpuStdStride;
	for (uint32_t y = 0; y < 2400u; y++) {
		uint8_t *dstRow = dst4352 + (size_t)y * kFuxiDpuDirectStride;
		const uint8_t *srcRow = src4320 + (size_t)y * kFuxiDpuStdStride;
		memcpy(dstRow, srcRow, kFuxiDpuStdStride);
		bzero(dstRow + kFuxiDpuStdStride, padBytes);
	}
	__asm__ volatile("dsb sy" ::: "memory");
	static const uint32_t sampleRows[] = { 0u, 0u, 100u, 1200u, 2399u, 2399u };
	static const uint32_t sampleCols[] = { 0u, 64u, 0u, 2160u, 0u, kFuxiDpuStdStride - 4u };
	for (unsigned i = 0; i < sizeof(sampleRows) / sizeof(sampleRows[0]); i++) {
		uint32_t w0 = 0, w1 = 0;
		memcpy(&w0, src4320 + (size_t)sampleRows[i] * kFuxiDpuStdStride + sampleCols[i], 4);
		memcpy(&w1, dst4352 + (size_t)sampleRows[i] * kFuxiDpuDirectStride + sampleCols[i], 4);
		if (w0 != w1) {
			return false;
		}
	}
	return true;
}

static bool
fuxiDpuVerifyBufReadback(const uint8_t *src4352, uint8_t *dst4352)
{
	memcpy(dst4352, src4352, kFuxiDpuDirectFrameBytes);
	__asm__ volatile("dsb sy" ::: "memory");
	static const uint32_t sampleOffs[] = {
		0u, 64u, kFuxiDpuDirectStride * 100u, kFuxiDpuDirectStride * 1200u + 2160u,
		kFuxiDpuDirectStride * 2399u, kFuxiDpuDirectStride * 2399u + kFuxiDpuStdStride - 4u
	};
	for (unsigned i = 0; i < sizeof(sampleOffs) / sizeof(sampleOffs[0]); i++) {
		const uint32_t off = sampleOffs[i];
		uint32_t w0 = 0, w1 = 0;
		memcpy(&w0, src4352 + off, 4);
		memcpy(&w1, dst4352 + off, 4);
		if (w0 != w1) {
			return false;
		}
	}
	return true;
}

/*
 * AdrenoZero-DPU SM8550 硬件双管道直扫混合 (VIG0 + DMA0 -> LM0) 开机零闪烁全透明双向握手自检：
 * 1) 从 100% 实机验证色彩正确的 VIG0 镜像格式/解包/QoS/PE/CDP 至空闲 DMA0，按 vigMix+1 动态挂载避免图层倒置；
 * 2) 将 Slot 3 (0xB9E00000) 清零为全透明 (a=0，屏幕零变化)，双向验证单->双->单 CTL0_FLUSH(0x20841) 25ms 自清零；
 * 3) 任意环节异常即原子复原单管道态并释放映射，100% 保底零黑屏零花屏。
 */
static void
initFuxiDpuDualPipe(uint32_t mode)
{
	fuxiDpuDualReady = false;
	fuxiDpuDualOn = false;
	fuxiDpuDmaFrontIdx = 0xffffffffu;
	fuxiDpuDmaScanIdx = 0xffffffffu;
	fuxiDpuDmaHoldIdx = 0xffffffffu;
	fuxiDpuDmaPendingIdx = 0xffffffffu;
	fuxiDpuDualBgSlot = 0xffffffffu;
	fuxiDpuClearDualFgLocked();
	fuxiDpuClearLastHkdpFgLocked();
	fuxiDpuLastFgHits = 0;
	fuxiDpuDualHits = fuxiDpuDualBgReuse = fuxiDpuDualFgReuse = fuxiDpuDualFallbacks = fuxiDpuDualUsSum = fuxiDpuDualHdrBg = 0;
	fuxiDpuDualTagRefresh = fuxiDpuNativeFgHits = fuxiDpuNativeFgSkip = 0;
	if (gFuxiDpuDual == 0 || mode == 0u || fuxiDpuBufCount < 3u ||
	    fuxiDpuVig0Map == nullptr || fuxiDpuCtl0Map == nullptr || fuxiDpuBuf[0] == nullptr) {
		return;
	}
	auto vig0 = fuxiDpuVig0Regs();
	auto ctl0 = fuxiDpuCtl0Regs();
	const uint32_t origLayer0 = ctl0[0x00u / 4u];
	const uint32_t origFetchAct = ctl0[0xfcu / 4u];
	const uint32_t vigMix = origLayer0 & 0x7u;
	if (vigMix < 1u || vigMix > 6u || (origLayer0 & (0x7u << 18)) != 0u ||
	    (origFetchAct & 0x1u) != 0u) {
		IOLog("[AdrenoZero-DPU] skip dual-pipe: unexpected ctl0(l0=%#x act=%#x)\n", origLayer0, origFetchAct);
		return;
	}
	const uint32_t dmaMix = vigMix + 1u;
	const uint32_t lmBlendOff = 0x20u + (dmaMix - 2u) * 0x18u;
	if (dmaMix < 2u || dmaMix > 7u || lmBlendOff > 0x110u) {
		return;
	}
	if (fuxiDpuBuf3Map == nullptr || fuxiDpuBuf[3] == nullptr) {
		IOLog("[AdrenoZero-DPU] skip dual-pipe: buf3 unavailable\n");
		return;
	}
	IOMemoryMap *dmaMap = mapPanelRegisters(kFuxiDpuDma0Phys);
	IOMemoryMap *lmMap = mapPanelRegisters(kFuxiDpuLm0Phys);
	if (!dmaMap || !lmMap) {
		IOLog("[AdrenoZero-DPU] dual-pipe map failed (dma=%d lm=%d), keep single-pipe\n",
		    dmaMap != nullptr, lmMap != nullptr);
		OSSafeReleaseNULL(lmMap);
		OSSafeReleaseNULL(dmaMap);
		return;
	}
	uint8_t *buf3 = fuxiDpuBuf[3];
	/* 全透明清空 Slot 3 (a=0，r863 统一 4352B 步长)，开机握手期间叠加在 VIG0 上肉眼零变化 */
	bzero(buf3, kFuxiDpuDirectFrameBytes);
	__asm__ volatile("dsb sy" ::: "memory");

	auto dma0 = reinterpret_cast<volatile uint32_t *>(dmaMap->getVirtualAddress() + (kFuxiDpuDma0Phys & 0x3fffULL));
	auto lm0  = reinterpret_cast<volatile uint32_t *>(lmMap->getVirtualAddress()  + (kFuxiDpuLm0Phys  & 0x3fffULL));
	const uint32_t origLmOp = lm0[lmBlendOff / 4u];
	const uint32_t origLmConst = lm0[(lmBlendOff + 0x04u) / 4u];
	const uint32_t vigFmt = vig0[0x30u / 4u];
	const uint32_t vigUnpack = vig0[0x34u / 4u];
	const uint32_t vigOp = vig0[0x38u / 4u];
	const uint32_t vigFetch = vig0[0x48u / 4u];

	/* 镜像配置 DMA0 全套几何、格式、QoS、PE 与 CDP 寄存器（保持线性 BGRA8888 + SRCC3_EN 像素 Alpha 使能） */
	dma0[0x00u / 4u] = 0x09600438u;               /* SSPP_SRC_SIZE: 2400x1080 */
	dma0[0x08u / 4u] = 0u;                        /* SSPP_SRC_XY */
	dma0[0x0cu / 4u] = 0x09600438u;               /* SSPP_OUT_SIZE: 2400x1080 */
	dma0[0x10u / 4u] = 0u;                        /* SSPP_OUT_XY */
	dma0[0x14u / 4u] = kFuxiDpuBufPhys[3];        /* SSPP_SRC0_ADDR */
	dma0[0x18u / 4u] = 0u;
	dma0[0x1cu / 4u] = 0u;
	dma0[0x20u / 4u] = 0u;
	dma0[0x24u / 4u] = kFuxiDpuDirectStride;      /* SSPP_SRC_YSTRIDE0: 4352 B (r863 永恒锁死) */
	dma0[0x28u / 4u] = 0u;                        /* SSPP_SRC_YSTRIDE1 */
	dma0[0x30u / 4u] = (vigFmt | (1u << 8)) & ~(3u << 30); /* 线性 32-bit + BIT(8) SRCC3_EN */
	dma0[0x34u / 4u] = vigUnpack;                 /* 继承 VIG0 真机验证零色偏解包序 */
	dma0[0x38u / 4u] = vigOp & ~((1u << 0) | (1u << 13) | (1u << 14)); /* 清 BWC/翻转，保留 PE_OVERRIDE */
	dma0[0x48u / 4u] = vigFetch != 0u ? vigFetch : 0x00000087u;
	dma0[0x60u / 4u] = vig0[0x60u / 4u];          /* DANGER_LUT */
	dma0[0x64u / 4u] = vig0[0x64u / 4u];          /* SAFE_LUT */
	dma0[0x68u / 4u] = vig0[0x68u / 4u];          /* CREQ_LUT */
	dma0[0x6cu / 4u] = vig0[0x6cu / 4u];          /* QOS_CTRL */
	dma0[0x74u / 4u] = vig0[0x74u / 4u];          /* CREQ_LUT_0 */
	dma0[0x78u / 4u] = vig0[0x78u / 4u];          /* CREQ_LUT_1 */
	/* 镜像 SW_PIX_EXT (C0 / C1C2 / C3) 防止开启 PE_OVERRIDE 时像素扩展越界或截断 */
	dma0[0x100u / 4u] = vig0[0x100u / 4u];
	dma0[0x104u / 4u] = vig0[0x104u / 4u];
	dma0[0x108u / 4u] = vig0[0x108u / 4u];
	dma0[0x110u / 4u] = vig0[0x110u / 4u];
	dma0[0x114u / 4u] = vig0[0x114u / 4u];
	dma0[0x118u / 4u] = vig0[0x118u / 4u];
	dma0[0x120u / 4u] = vig0[0x120u / 4u];
	dma0[0x124u / 4u] = vig0[0x124u / 4u];
	dma0[0x128u / 4u] = vig0[0x128u / 4u];
	dma0[0x134u / 4u] = vig0[0x134u / 4u];        /* CDP_CNTL */
	dma0[0x138u / 4u] = (1u << 31);               /* 清 UBWC_ERROR_STATUS */
	dma0[0x170u / 4u] = 0u;                       /* MULTIRECT_OPMODE = RECT_SOLO */
	panelRegisterBarrier();

	fuxiDpuDma0Map = dmaMap;
	fuxiDpuLm0Map = lmMap;
	fuxiDpuOrigCtlLayer0 = origLayer0;
	fuxiDpuOrigFetchAct = origFetchAct;
	fuxiDpuOrigLmBlendOp = origLmOp;
	fuxiDpuOrigLmConstAlpha = origLmConst;
	fuxiDpuDmaMix = dmaMix;
	fuxiDpuLmBlendOff = lmBlendOff;
	fuxiDpuDualReady = true;

	const uint64_t t0 = mach_absolute_time();
	/* 阶段 1：原子挂上 DMA0 (全透明 Slot 3) + LM0 Premultiplied Alpha，验证 25ms 自清零 */
	fuxiDpuApplyFrameLocked(0u, 3u, mode);
	const bool enterOk = fuxiDpuWaitFlushClear(ctl0, 25000u, kFuxiDpuFlushBusyMask);
	/* 阶段 2：无论进入成败均原子切回单管道 VIG0 态并验证 25ms 自清零 */
	fuxiDpuApplyFrameLocked(0u, 0xffffffffu, mode);
	const bool exitOk = fuxiDpuWaitFlushClear(ctl0, 25000u, kFuxiDpuFlushBusyMask);
	if (enterOk && exitOk) {
		__atomic_store_n(&fuxiDpuDualReady, true, __ATOMIC_RELEASE);
		IOLog("[AdrenoZero-DPU] ENABLED dual-pipe (VIG0@mix=%u + DMA0@mix=%u -> LM0@%#x blend=0x600/0xff0000 buf3=%#x vigFmt=%#x unpack=%#x op=%#x handshake=%llu us)\n",
		    vigMix, dmaMix, lmBlendOff, kFuxiDpuBufPhys[3], vigFmt, vigUnpack, vigOp,
		    micros(mach_absolute_time() - t0));
		return;
	}
	/* 握手未通过：100% 原子恢复开机单管道与 LM0 寄存器，零黑屏降级 */
	const uint32_t stuckFlush = ctl0[0x18u / 4u];
	lm0[lmBlendOff / 4u] = origLmOp;
	lm0[(lmBlendOff + 0x04u) / 4u] = origLmConst;
	ctl0[0x00u / 4u] = origLayer0;
	ctl0[0xfcu / 4u] = origFetchAct;
	panelRegisterBarrier();
	ctl0[0x18u / 4u] = kFuxiDpuFlushBusyMask;
	if (mode == 2u) {
		panelRegisterBarrier();
		ctl0[0x1cu / 4u] = 0x1u;
	}
	panelRegisterBarrier();
	(void)fuxiDpuWaitFlushClear(ctl0, 25000u, kFuxiDpuFlushBusyMask);
	__atomic_store_n(&fuxiDpuDualReady, false, __ATOMIC_RELEASE);
	fuxiDpuDualOn = false;
	OSSafeReleaseNULL(fuxiDpuLm0Map);
	OSSafeReleaseNULL(fuxiDpuDma0Map);
	IOLog("[AdrenoZero-DPU] dual-pipe handshake failed (enter=%d exit=%d flush=%#x), fallback to single-pipe triple-buffer\n",
	    (int)enterOk, (int)exitOk, stuckFlush);
}

/*
 * 安卓 SurfaceFlinger 同款 SM8550 DPU VIG0+CTL0 硬件三缓冲 (Triple Buffering + Mailbox) 开机静默握手自检：
 * 1) 映射 Buf1 (0xB8A00000, +10 MiB) 与 Buf2 (0xB9400000, +20 MiB) WC 显存并拷贝当前画面做像素读回校验；
 * 2) 验证模式 1 (autorefresh 自动锁存 CTL_FLUSH=BIT0) 或模式 2 (CTL_FLUSH+CTL_START) 双向自清零；
 * 3) Buf2 校验不通过自动降级至已验证的 2 缓冲，全失败 100% 恢复 0xB8000000 回退单缓冲，物理级保底零黑屏；
 * 4) 三缓冲就绪后继续自检 AdrenoZero-DPU 双管道 (Buf3 0xB9E00000, +30 MiB)。
 */
static void
initFuxiDpuDoubleBuffer(void)
{
	if (gFuxiDpuFlip == 0 || vinfo.v_baseaddr == 0 ||
	    vinfo.v_width != 1080 || vinfo.v_height != 2400 || vinfo.v_rowbytes != 4320) {
		return;
	}
	IOMemoryMap *vigMap = mapPanelRegisters(kFuxiDpuVig0Phys);
	IOMemoryMap *ctlMap = mapPanelRegisters(kFuxiDpuCtl0Phys);
	/* r863 强前置条件：必须独立映射完整 0x9F8000 (9.97 MiB) Slot 0 WC 显存，否则绝不启用 4352B 统一缓冲防止越界 vinfo */
	IODeviceMemory *buf0Mem = IODeviceMemory::withRange(kFuxiDpuBufPhys[0], kFuxiDpuMapBytes);
	IOMemoryMap *buf0Map = buf0Mem ? buf0Mem->map(kIOMapAnywhere | kIOMapWriteCombineCache) : nullptr;
	if (buf0Mem) {
		buf0Mem->release();
	}
	IODeviceMemory *buf1Mem = IODeviceMemory::withRange(kFuxiDpuBufPhys[1], kFuxiDpuMapBytes);
	IOMemoryMap *buf1Map = buf1Mem ? buf1Mem->map(kIOMapAnywhere | kIOMapWriteCombineCache) : nullptr;
	if (buf1Mem) {
		buf1Mem->release();
	}
	if (!vigMap || !ctlMap || !buf0Map || !buf1Map) {
		IOLog("[fuxi-dpu-flip] map failed (vig=%d ctl=%d buf0=%d buf1=%d), fallback to single-buffer\n",
		    vigMap != nullptr, ctlMap != nullptr, buf0Map != nullptr, buf1Map != nullptr);
		OSSafeReleaseNULL(buf1Map);
		OSSafeReleaseNULL(buf0Map);
		OSSafeReleaseNULL(ctlMap);
		OSSafeReleaseNULL(vigMap);
		return;
	}
	auto vig0 = reinterpret_cast<volatile uint32_t *>(vigMap->getVirtualAddress() + (kFuxiDpuVig0Phys & 0x3fffULL));
	auto ctl0 = reinterpret_cast<volatile uint32_t *>(ctlMap->getVirtualAddress() + (kFuxiDpuCtl0Phys & 0x3fffULL));
	const uint32_t src0 = vig0[0x14u / 4u];
	const uint32_t srcSize = vig0[0x00u / 4u];
	const uint32_t stride = vig0[0x24u / 4u];
	const uint32_t flush0 = ctl0[0x18u / 4u];
	const uint32_t intfAct = ctl0[0xf4u / 4u];
	const uint32_t fetchAct = ctl0[0xfcu / 4u];
	if (src0 != kFuxiDpuBufPhys[0] || srcSize != 0x09600438u || stride != 0x10e0u ||
	    flush0 != 0u || intfAct != 0x2u || (fetchAct & 0x10000u) == 0u) {
		IOLog("[fuxi-dpu-flip] pipe mismatch (src0=%#x size=%#x stride=%#x flush=%#x intf=%#x fetch=%#x), fallback\n",
		    src0, srcSize, stride, flush0, intfAct, fetchAct);
		buf1Map->release();
		buf0Map->release();
		ctlMap->release();
		vigMap->release();
		return;
	}
	uint8_t *buf0Std = reinterpret_cast<uint8_t *>(vinfo.v_baseaddr);
	uint8_t *buf0 = reinterpret_cast<uint8_t *>(buf0Map->getVirtualAddress());
	uint8_t *buf1 = reinterpret_cast<uint8_t *>(buf1Map->getVirtualAddress());
	/* r863: 先将 UEFI 当前 4320B 画面逐行安全扩写至 buf1 (4352B)，零原地踩踏 */
	if (!fuxiDpuExpandStdToDirect(buf0Std, buf1)) {
		IOLog("[fuxi-dpu-flip] buf1 4352B expand readback mismatch at %#x, fallback to single-buffer\n", kFuxiDpuBufPhys[1]);
		buf1Map->release();
		buf0Map->release();
		ctlMap->release();
		vigMap->release();
		return;
	}
	fuxiDpuVig0Map = vigMap;
	fuxiDpuCtl0Map = ctlMap;
	fuxiDpuBuf0Map = buf0Map;
	fuxiDpuBuf1Map = buf1Map;
	fuxiDpuBuf2Map = nullptr;
	fuxiDpuBuf3Map = nullptr;
	fuxiDpuDma0Map = nullptr;
	fuxiDpuLm0Map = nullptr;
	fuxiDpuBuf[0] = buf0;
	fuxiDpuBuf[1] = buf1;
	fuxiDpuBuf[2] = nullptr;
	fuxiDpuBuf[3] = nullptr;
	for (uint32_t s = 0; s < 4u; s++) {
		fuxiDpuSlotStride[s] = kFuxiDpuDirectStride;
		fuxiDpuGpuLeaseAt[s] = 0;
		fuxiDpuGpuLeaseGen[s] = 0;
		__atomic_store_n(&fuxiDpuSwapQueuedGen[s], 0u, __ATOMIC_RELEASE);
	}
	fuxiDpuGpuLeaseMask = 0u;
	fuxiDpuCpuWriteMask = 0u;
	fuxiDpuGpuLeaseNextGen = 1u;
	fuxiDpuGpuLeaseCursor = 0u;
	fuxiDpuDirectHits = fuxiDpuDirectDualFgHits = fuxiDpuDirectFallbacks = 0;
	fuxiDpuDirectLeases = fuxiDpuDirectExpired = fuxiDpuDirectSkipped = fuxiDpuDirectUsSum = 0;
	fuxiDpuDirectReused = 0;
	__atomic_store_n(&fuxiDpuDirectAllow, gFuxiScrollTrace == 0u, __ATOMIC_RELEASE);

	const uint64_t t0 = mach_absolute_time();
	uint32_t mode = 0;
	/* r863 零闪烁一次性切入 4352B (0x1100)：先原子翻上 buf1 (4352B)，buf0 彻底空闲后再整帧拷回 buf0 (4352B) 并翻回 buf0 */
	vig0[0x24u / 4u] = kFuxiDpuDirectStride;
	panelRegisterBarrier();
	uint32_t buf1Mode = 0u;
	fuxiDpuTriggerFlipLocked(kFuxiDpuBufPhys[1], 1u);
	if (fuxiDpuWaitFlushClear(ctl0, 25000u)) {
		buf1Mode = 1u;
	} else {
		vig0[0x24u / 4u] = kFuxiDpuDirectStride;
		panelRegisterBarrier();
		fuxiDpuTriggerFlipLocked(kFuxiDpuBufPhys[1], 2u);
		if (fuxiDpuWaitFlushClear(ctl0, 25000u)) {
			buf1Mode = 2u;
		}
	}
	if (buf1Mode != 0u) {
		if (fuxiDpuVerifyBufReadback(buf1, buf0)) {
			fuxiDpuTriggerFlipLocked(kFuxiDpuBufPhys[0], buf1Mode);
			if (fuxiDpuWaitFlushClear(ctl0, 25000u)) {
				mode = buf1Mode;
			} else if (buf1Mode == 1u) {
				fuxiDpuTriggerFlipLocked(kFuxiDpuBufPhys[0], 2u);
				if (fuxiDpuWaitFlushClear(ctl0, 25000u)) {
					mode = 2u;
				}
			}
		}
	}
	if (mode == 0u) {
		const uint32_t stuckFlush = ctl0[0x18u / 4u];
		if (buf1Mode != 0u) {
			/* 已在扫 buf1 (4352B) 但未能翻回 buf0：先将 buf1 逐行回缩整理为 4320B 放回 buf0，再原子复原 0x10e0 + buf0 */
			for (uint32_t y = 0; y < 2400u; y++) {
				memcpy(buf0 + (size_t)y * kFuxiDpuStdStride, buf1 + (size_t)y * kFuxiDpuDirectStride, kFuxiDpuStdStride);
			}
			__asm__ volatile("dsb sy" ::: "memory");
		}
		vig0[0x24u / 4u] = kFuxiDpuStdStride;
		vig0[0x14u / 4u] = kFuxiDpuBufPhys[0];
		panelRegisterBarrier();
		if (buf1Mode != 0u) {
			fuxiDpuTriggerFlipLocked(kFuxiDpuBufPhys[0], buf1Mode);
			(void)fuxiDpuWaitFlushClear(ctl0, 25000u);
		}
		for (uint32_t s = 0; s < 4u; s++) {
			fuxiDpuSlotStride[s] = kFuxiDpuStdStride;
		}
		IOLog("[fuxi-dpu-flip] handshake timeout (buf1Mode=%u flush=%#x), fallback to single-buffer\n", buf1Mode, stuckFlush);
		fuxiDpuBuf[0] = fuxiDpuBuf[1] = fuxiDpuBuf[2] = fuxiDpuBuf[3] = nullptr;
		OSSafeReleaseNULL(fuxiDpuBuf1Map);
		OSSafeReleaseNULL(fuxiDpuBuf0Map);
		OSSafeReleaseNULL(fuxiDpuCtl0Map);
		OSSafeReleaseNULL(fuxiDpuVig0Map);
		return;
	}
	/* 进一步探测第 3 页硬件缓冲 Buf2 (0xB9400000, +20 MiB)，通过 4352B 像素读回与双向切页握手即激活三缓冲，否则安全保留双缓冲 */
	uint32_t bufCount = 2u;
	IODeviceMemory *buf2Mem = IODeviceMemory::withRange(kFuxiDpuBufPhys[2], kFuxiDpuMapBytes);
	IOMemoryMap *buf2Map = buf2Mem ? buf2Mem->map(kIOMapAnywhere | kIOMapWriteCombineCache) : nullptr;
	if (buf2Mem) {
		buf2Mem->release();
	}
	if (buf2Map != nullptr) {
		uint8_t *buf2 = reinterpret_cast<uint8_t *>(buf2Map->getVirtualAddress());
		if (fuxiDpuVerifyBufReadback(buf0, buf2)) {
			fuxiDpuTriggerFlipLocked(kFuxiDpuBufPhys[2], mode);
			if (fuxiDpuWaitFlushClear(ctl0, 25000u)) {
				fuxiDpuTriggerFlipLocked(kFuxiDpuBufPhys[0], mode);
				if (fuxiDpuWaitFlushClear(ctl0, 25000u)) {
					fuxiDpuBuf2Map = buf2Map;
					fuxiDpuBuf[2] = buf2;
					bufCount = 3u;
				}
			}
		}
		if (bufCount < 3u) {
			fuxiDpuTriggerFlipLocked(kFuxiDpuBufPhys[0], mode);
			(void)fuxiDpuWaitFlushClear(ctl0, 25000u);
			buf2Map->release();
		}
	}
	/* 提前解耦映射第 4 槽 Buf3 (0xB9E00000, +30 MiB)：即使 gFuxiDpuDual=0 也稳享完整 4 槽，同时不影响未开 Direct 时的 3 缓冲轮转 */
	if (bufCount >= 3u) {
		IODeviceMemory *buf3Mem = IODeviceMemory::withRange(kFuxiDpuBufPhys[3], kFuxiDpuMapBytes);
		IOMemoryMap *buf3Map = buf3Mem ? buf3Mem->map(kIOMapAnywhere | kIOMapWriteCombineCache) : nullptr;
		if (buf3Mem) {
			buf3Mem->release();
		}
		if (buf3Map != nullptr) {
			uint8_t *buf3 = reinterpret_cast<uint8_t *>(buf3Map->getVirtualAddress());
			bool buf3Ok = false;
			if (fuxiDpuVerifyBufReadback(buf0, buf3)) {
				fuxiDpuTriggerFlipLocked(kFuxiDpuBufPhys[3], mode);
				if (fuxiDpuWaitFlushClear(ctl0, 25000u)) {
					fuxiDpuTriggerFlipLocked(kFuxiDpuBufPhys[0], mode);
					if (fuxiDpuWaitFlushClear(ctl0, 25000u)) {
						fuxiDpuBuf3Map = buf3Map;
						fuxiDpuBuf[3] = buf3;
						buf3Ok = true;
					}
				}
			}
			if (!buf3Ok) {
				fuxiDpuTriggerFlipLocked(kFuxiDpuBufPhys[0], mode);
				(void)fuxiDpuWaitFlushClear(ctl0, 25000u);
				buf3Map->release();
			}
		}
	}
	fuxiDpuBufCount = bufCount;
	fuxiDpuFrontIdx = 0u;
	fuxiDpuScanIdx = 0u;
	fuxiDpuHoldIdx = 0xffffffffu;
	fuxiDpuPendingIdx = 0xffffffffu;
	fuxiDpuFlipThreadRunning = false;
	fuxiDpuFlipThreadStop = false;
	fuxiDpuInFlight = 0u;
	fuxiDpuCpuWriteMask = 0u;
	fuxiDpuStopping = false;
	fuxiDpuFlips = fuxiDpuWaits = fuxiDpuReplaced = fuxiDpuTimeouts = fuxiDpuFifoSaved = 0;
	fuxiDpuRepLineSum = 0;
	fuxiDpuRepLineCount = fuxiDpuRepLineMin = fuxiDpuRepLineMax = 0;
	__atomic_store_n(&fuxiDpuFlipMode, mode, __ATOMIC_RELEASE);
	IOLog("[fuxi-dpu-flip] ENABLED mode=%u bufs=%u stride=%u buf0=%#x buf1=%#x buf2=%#x buf3=%#x handshake=%llu us\n",
	    mode, bufCount, kFuxiDpuDirectStride, kFuxiDpuBufPhys[0], kFuxiDpuBufPhys[1],
	    bufCount >= 3u ? kFuxiDpuBufPhys[2] : 0u,
	    fuxiDpuBuf[3] != nullptr ? kFuxiDpuBufPhys[3] : 0u, micros(mach_absolute_time() - t0));
	IOLog("[fuxi-dpu-flip] r887 K24-OneShot-TE-Wake enabled=%u (max_sleep=%uus margin=%uus)\n",
	    gFuxiDpuOneShot, (unsigned)FUXI_DPU_TE_ONESHOT_MAX_US, (unsigned)FUXI_DPU_TE_ONESHOT_MARGIN_US);
	IOLog("[fuxi-dpu-flip] r893 K32-DPU-TE-Precision enabled=%u (far=%uus/lw%uus near<=%uus/+%uus rep_wake=1 skip_clpc=1)\n",
	    gFuxiDpuK32, (unsigned)FUXI_DPU_TE_K32_FAR_MARGIN_US, (unsigned)FUXI_DPU_TE_K32_FAR_LEEWAY_US,
	    (unsigned)FUXI_DPU_TE_K32_NEAR_THRESH_US, (unsigned)FUXI_DPU_TE_K32_CROSS_OVER_US);
	IOLog("[fuxi-dpu-flip] r898 K36B-DPU-AdaptivePorch enabled=%u (cross=[%u..%u]us step=+%u/max%u -%uus)\n",
	    gFuxiDpuK36, (unsigned)FUXI_DPU_TE_K36_CROSS_MIN_US, (unsigned)FUXI_DPU_TE_K36_CROSS_MAX_US,
	    (unsigned)FUXI_DPU_TE_K36_STEP_PER_POLL, (unsigned)FUXI_DPU_TE_K36_STEP_MAX_US,
	    (unsigned)FUXI_DPU_TE_K36_DECAY_US);
	IOLog("[fuxi-dpu-flip] r901 K38A-DPU-PorchGuard enabled=%u (porch<=%uus cap=%u far=%uus/lw%uus near<=%uus skip_reset=1)\n",
	    gFuxiDpuK38, (unsigned)FUXI_DPU_TE_K38_PORCH_MAX_US, (unsigned)FUXI_DPU_TE_K38_PORCH_POLL_CAP,
	    (unsigned)FUXI_DPU_TE_K38_FAR_MARGIN_US, (unsigned)FUXI_DPU_TE_K38_FAR_LEEWAY_US,
	    (unsigned)FUXI_DPU_TE_K38_NEAR_THRESH_US);
	IOLog("[fuxi-dpu-flip] r902 K38A-v2-PorchCal enabled=%u (cross_max=%uus k38_max=%uus k36_max=%uus porch<=%uus cap=%u)\n",
	    gFuxiDpuK38, (unsigned)FUXI_DPU_TE_K36_CROSS_MAX_US, (unsigned)FUXI_DPU_TE_K38_MAX_CROSS_US,
	    (unsigned)FUXI_DPU_TE_K36_MAX_CROSS_US, (unsigned)FUXI_DPU_TE_K38_PORCH_MAX_US,
	    (unsigned)FUXI_DPU_TE_K38_PORCH_POLL_CAP);
	IOLog("[fuxi-dpu-flip] r945-k53c-dpu-porch=%u(porch<=%uus,cap=%u,far=%uus,cross_max=%uus,decay=-%u/%u)\n",
	    gFuxiDpuK53, (unsigned)HAKIOS_K53_DPU_PORCH_MAX_US, (unsigned)HAKIOS_K53_DPU_PORCH_POLL_CAP,
	    (unsigned)HAKIOS_K53_DPU_FAR_MARGIN_US, (unsigned)HAKIOS_K53_DPU_CROSS_MAX_US,
	    (unsigned)HAKIOS_K53_DPU_DECAY_US, (unsigned)HAKIOS_K53_DPU_CLEAN_STREAK);
	initFuxiDpuDualPipe(mode);
}

static inline bool
fuxiDpuFlipActive(void)
{
	return __atomic_load_n(&fuxiDpuFlipMode, __ATOMIC_ACQUIRE) != 0u &&
	    __atomic_load_n(&fuxiPanel120Active, __ATOMIC_ACQUIRE) &&
	    !__atomic_load_n(&fuxiDpuStopping, __ATOMIC_ACQUIRE);
}

static inline bool
fuxiDpuDualActive(void)
{
	return fuxiDpuFlipActive() &&
	    __atomic_load_n(&fuxiDpuDualReady, __ATOMIC_ACQUIRE);
}

static inline void
fuxiDpuSyncHardwareLocked(void)
{
	if (__atomic_load_n(&fuxiPanelHwSleeping, __ATOMIC_ACQUIRE)) {
		return;
	}
	fuxiLitAutoResumeLocked("sync");
	if ((fuxiDpuCtl0Regs()[0x18u / 4u] & kFuxiDpuFlushBusyMask) == 0u) {
		fuxiDpuScanIdx = fuxiDpuFrontIdx;
		fuxiDpuHoldIdx = 0xffffffffu;
		fuxiDpuDmaScanIdx = fuxiDpuDmaFrontIdx;
		fuxiDpuDmaHoldIdx = 0xffffffffu;
	}
}

/* AdrenoZero-Direct 100ms 防泄漏租约回收（需持 fuxiPanelLock）：回收被用户态丢弃的未消费槽，永不漏槽 */
static inline void
fuxiDpuReapExpiredLeasesLocked(void)
{
	if (fuxiDpuGpuLeaseMask == 0u) {
		return;
	}
	const uint64_t now = mach_absolute_time();
	uint64_t softTimeout = 0, hardTimeout = 0;
	nanoseconds_to_absolutetime(100ULL * NSEC_PER_MSEC, &softTimeout);
	nanoseconds_to_absolutetime(250ULL * NSEC_PER_MSEC, &hardTimeout);
	for (uint32_t s = 0; s < 4u; s++) {
		if ((fuxiDpuGpuLeaseMask & (1u << s)) == 0u) {
			continue;
		}
		const uint64_t age = now - fuxiDpuGpuLeaseAt[s];
		if (age >= hardTimeout ||
		    (age >= softTimeout && (hakios_gpu_direct_slot_done == nullptr || hakios_gpu_direct_slot_done(s)))) {
			fuxiDpuGpuLeaseMask &= ~(1u << s);
			fuxiDpuGpuLeaseGen[s] = 0u;
			fuxiDpuDirectExpired++;
		}
	}
}

/* 统一 0 撞槽判定：严禁任何单↔双↔Direct 切换瞬间覆写 VIG0/DMA0 正在扫屏/锁存/排队、GPU 租用中或 CPU 在途写入的物理槽 */
static inline bool
fuxiDpuSlotBusyLocked(uint32_t slot)
{
	return slot == fuxiDpuScanIdx || slot == fuxiDpuFrontIdx ||
	    slot == fuxiDpuHoldIdx || slot == fuxiDpuPendingIdx ||
	    slot == fuxiDpuDmaScanIdx || slot == fuxiDpuDmaFrontIdx ||
	    slot == fuxiDpuDmaHoldIdx || slot == fuxiDpuDmaPendingIdx ||
	    (slot < 4u && ((fuxiDpuGpuLeaseMask | fuxiDpuCpuWriteMask) & (1u << slot)) != 0u);
}

static inline bool
fuxiDpuSlotBusyNoPendingLocked(uint32_t slot)
{
	return slot == fuxiDpuScanIdx || slot == fuxiDpuFrontIdx ||
	    slot == fuxiDpuHoldIdx ||
	    slot == fuxiDpuDmaScanIdx || slot == fuxiDpuDmaFrontIdx ||
	    slot == fuxiDpuDmaHoldIdx ||
	    (slot < 4u && ((fuxiDpuGpuLeaseMask | fuxiDpuCpuWriteMask) & (1u << slot)) != 0u);
}

/* 安全回收尚未交付硬件的 pending 帧：若其持有未翻上硬件的双管线底图槽，同步失效防错帧 */
static inline void
fuxiDpuClearPendingForRecycleLocked(uint32_t recycledSlot)
{
	if (recycledSlot == fuxiDpuDualBgSlot &&
	    recycledSlot != fuxiDpuFrontIdx && recycledSlot != fuxiDpuScanIdx) {
		fuxiDpuDualBgSlot = 0xffffffffu;
	}
	if (fuxiDpuDualFgSlot < 4u &&
	    (recycledSlot == fuxiDpuDualFgSlot ||
	     (fuxiDpuDmaPendingIdx == fuxiDpuDualFgSlot &&
	      fuxiDpuDualFgSlot != fuxiDpuDmaFrontIdx && fuxiDpuDualFgSlot != fuxiDpuDmaScanIdx))) {
		fuxiDpuClearDualFgLocked();
	}
	fuxiDpuPendingIdx = 0xffffffffu;
	fuxiDpuDmaPendingIdx = 0xffffffffu;
	fuxiDpuReplaced++;
}

/* 三缓冲异步 FIFO 状态机：优先分配绝不与 VIG0/DMA0 scan/front/hold/pending/GPU租约冲突的绝对空闲槽；
 * 双切单瞬间若 0..2 被占则允许安全借用空闲 Slot 3，或回收未交给硬件的 pending 槽（0 撞槽、0 撕裂、0 等待） */
static bool
fuxiDpuBeginFrame(uint32_t *outIdx, uint8_t **outBuf)
{
	if (!fuxiDpuFlipActive() || fuxiPanelLock == nullptr) {
		return false;
	}
	IOLockLock(fuxiPanelLock);
	if (fuxiDpuFlipMode == 0u || fuxiDpuStopping || !__atomic_load_n(&fuxiPanel120Active, __ATOMIC_ACQUIRE) ||
	    fuxiDpuCtl0Map == nullptr || fuxiDpuVig0Map == nullptr || fuxiDpuBuf1Map == nullptr || fuxiDpuBufCount < 2u) {
		IOLockUnlock(fuxiPanelLock);
		return false;
	}
	fuxiDpuReapExpiredLeasesLocked();
	const uint32_t totalSlots = (fuxiDpuBuf[3] != nullptr && (fuxiDpuDualReady || gFuxiDpuDirect != 0)) ? 4u : fuxiDpuBufCount;
	auto pickFreeLocked = [&]() -> uint32_t {
		fuxiDpuSyncHardwareLocked();
		uint32_t busyMask = 0u;
		for (uint32_t s = 0; s < totalSlots; s++) {
			if (fuxiDpuBuf[s] == nullptr || fuxiDpuSlotBusyLocked(s)) {
				busyMask |= (1u << s);
			}
		}
		uint32_t picked = hakios_r929_dpu_pick_free_prefer_preserve_mask(
		    (fuxiDpuFrontIdx + 1u) % totalSlots, totalSlots, busyMask, fuxiDpuFgPreserveMaskLocked());
		if (picked < totalSlots) {
			return picked;
		}
		/* 所有槽全忙且 pendingIdx 尚未交给硬件：回收安全软件页供最新帧写入（零撕裂、零等待） */
		if (fuxiDpuBufCount >= 3u && fuxiDpuPendingIdx < totalSlots &&
		    !fuxiDpuSlotBusyNoPendingLocked(fuxiDpuPendingIdx)) {
			uint32_t recycled = fuxiDpuPendingIdx;
			fuxiDpuClearPendingForRecycleLocked(recycled);
			return recycled;
		}
		return 0xffffffffu;
	};
	uint32_t backIdx = pickFreeLocked();
	if (backIdx == 0xffffffffu) {
		fuxiDpuWaits++;
		bool cleared = false;
		for (unsigned tries = 0; tries < 60u; tries++) {
			if (gFuxiDpuK32 != 0u) {
				/* r893 K32: 事件驱动等槽释放 (0us 秒醒 on flip/replaced/lease-release, 200us 兜底上限) */
				uint64_t stepAbs = 0;
				nanoseconds_to_absolutetime(200ULL * NSEC_PER_USEC, &stepAbs);
				(void)IOLockSleepDeadline(fuxiPanelLock, &fuxiDpuFrontIdx,
				    mach_absolute_time() + stepAbs, THREAD_UNINT);
			} else {
				IOLockUnlock(fuxiPanelLock);
				delay_for_interval(200, NSEC_PER_USEC);
				IOLockLock(fuxiPanelLock);
			}
			if (fuxiDpuFlipMode == 0u || fuxiDpuStopping || !__atomic_load_n(&fuxiPanel120Active, __ATOMIC_ACQUIRE)) {
				IOLockUnlock(fuxiPanelLock);
				return false;
			}
			backIdx = pickFreeLocked();
			if (backIdx != 0xffffffffu) {
				cleared = true;
				break;
			}
		}
		if (!cleared) {
			fuxiDpuTimeouts++;
			/* r862 (#1225 真凶 #2): 超时兜底严禁踩 Hold/DmaHold 与 GPU 租约槽；若回收 Pending 必先清 Pending 态再改步长，杜绝斜向花屏 */
			uint32_t fbIdx = 0xffffffffu;
			for (uint32_t k = 0; k < totalSlots; k++) {
				const uint32_t s = (fuxiDpuFrontIdx + 1u + k) % totalSlots;
				if (fuxiDpuBuf[s] != nullptr && !fuxiDpuSlotBusyLocked(s)) {
					fbIdx = s;
					break;
				}
			}
			if (fbIdx == 0xffffffffu && fuxiDpuBufCount >= 3u && fuxiDpuPendingIdx < totalSlots &&
			    fuxiDpuBuf[fuxiDpuPendingIdx] != nullptr && !fuxiDpuSlotBusyNoPendingLocked(fuxiDpuPendingIdx)) {
				fbIdx = fuxiDpuPendingIdx;
				fuxiDpuClearPendingForRecycleLocked(fbIdx);
			}
			if (fbIdx == 0xffffffffu) {
				for (uint32_t k = 0; k < totalSlots; k++) {
					const uint32_t s = (fuxiDpuFrontIdx + 1u + k) % totalSlots;
					if (fuxiDpuBuf[s] != nullptr && !fuxiDpuSlotBusyNoPendingLocked(s)) {
						if (s == fuxiDpuPendingIdx || s == fuxiDpuDmaPendingIdx) {
							fuxiDpuClearPendingForRecycleLocked(s);
						}
						fbIdx = s;
						break;
					}
				}
			}
			if (fbIdx == 0xffffffffu) {
				IOLockUnlock(fuxiPanelLock);
				return false;
			}
			backIdx = fbIdx;
		}
	}
	uint8_t *backBuf = backIdx < 4u ? fuxiDpuBuf[backIdx] : nullptr;
	if (backBuf == nullptr) {
		IOLockUnlock(fuxiPanelLock);
		return false;
	}
	/* 单图层覆写任一槽后，立即失效旧双管道底图槽引用；r863 永恒保持 4352B 步长并置位 CPU 占槽位图杜绝 GPU 并发撞写 */
	if (backIdx == fuxiDpuDualBgSlot) {
		fuxiDpuDualBgSlot = 0xffffffffu;
	}
	if (backIdx == fuxiDpuDualFgSlot) {
		fuxiDpuClearDualFgLocked();
	}
	fuxiDpuInvalidateLastHkdpFgSlotLocked(backIdx);
	fuxiDpuSlotStride[backIdx] = kFuxiDpuDirectStride;
	fuxiDpuCpuWriteMask |= (1u << backIdx);
	fuxiDpuInFlight++;
	IOLockUnlock(fuxiPanelLock);
	*outIdx = backIdx;
	*outBuf = backBuf;
	return true;
}

static inline bool
fuxiDpuHasDualBg(void)
{
	if (!fuxiDpuDualActive() || fuxiPanelLock == nullptr) {
		return false;
	}
	IOLockLock(fuxiPanelLock);
	const bool ok = fuxiDpuDualReady && fuxiDpuDualBgSlot < 4u && fuxiDpuBuf[fuxiDpuDualBgSlot] != nullptr;
	IOLockUnlock(fuxiPanelLock);
	return ok;
}

static inline void
fuxiDpuInvalidateDualBg(void)
{
	if (fuxiPanelLock == nullptr) {
		return;
	}
	IOLockLock(fuxiPanelLock);
	fuxiDpuDualBgSlot = 0xffffffffu;
	IOLockUnlock(fuxiPanelLock);
}

/*
 * AdrenoZero-DPU 4 槽全池动态双管道分配器（严格遵守 8 态 0 撞槽）：
 * - needWriteBg=false（静止/同帧底图复用）时：VIG0 稳守 fuxiDpuDualBgSlot，其余 3 槽全部开放给 DMA0 做真三缓冲异步 FIFO，0 锁步空等；
 * - needWriteBg=true 时：从 4 槽全池动态挑选任意 2 个互不冲突空闲槽分别给 VIG0/DMA0，碰撞概率砍半。
 */
/* r887 K24: 持 fuxiPanelLock 下事件驱动等待翻页释放槽位（无翻页线程在途时按 TE 预测一跳直达，0 死等 0 150us 盲轮询） */
static void
fuxiDpuWaitSlotReleaseLocked(uint64_t endDeadline)
{
	if (gFuxiDpuOneShot == 0u) {
		IOLockUnlock(fuxiPanelLock);
		delay_for_interval(150, NSEC_PER_USEC);
		IOLockLock(fuxiPanelLock);
		return;
	}
	const uint64_t now = mach_absolute_time();
	if (now >= endDeadline) {
		return;
	}
	uint32_t waitUs = 1500u;
	const vm_offset_t bIntf = __atomic_load_n(&gFuxiFlipBeamIntf, __ATOMIC_ACQUIRE);
	if (bIntf != 0) {
		const uint32_t bLine = *(volatile const uint32_t *)(bIntf + INTF_LINE_COUNT);
		const uint32_t bLines = __atomic_load_n(&gFuxiFlipBeamLines, __ATOMIC_RELAXED);
		const uint32_t bPeriodUs = __atomic_load_n(&gFuxiFlipBeamPeriodUs, __ATOMIC_RELAXED);
		bool pred = false;
		uint32_t teUs = fuxiDpuPredictTeWaitUsEx(bLine, bLines, bPeriodUs,
		    FUXI_DPU_TE_ONESHOT_MAX_US, FUXI_DPU_TE_ONESHOT_MARGIN_US, &pred);
		/* 若有翻页线程待拍，设短超时等其 IOLockWakeup(&fuxiDpuFrontIdx) 秒醒；否则一跳对准 TE 后再加 120us 跨过清零 */
		waitUs = (fuxiDpuPendingIdx < 4u) ? (teUs + 200u) : (teUs + 120u);
		if (waitUs > FUXI_DPU_TE_ONESHOT_MAX_US) {
			waitUs = FUXI_DPU_TE_ONESHOT_MAX_US;
		}
	}
	uint64_t stepAbs = 0;
	nanoseconds_to_absolutetime((uint64_t)waitUs * NSEC_PER_USEC, &stepAbs);
	uint64_t slotDue = now + stepAbs;
	if (slotDue > endDeadline) {
		slotDue = endDeadline;
	}
	(void)IOLockSleepDeadline(fuxiPanelLock, &fuxiDpuFrontIdx, slotDue, THREAD_UNINT);
}

static bool
fuxiDpuBeginDualFrame(bool needWriteBg, uint32_t *outVigIdx, uint8_t **outVigBuf,
    uint32_t *outDmaIdx, uint8_t **outDmaBuf)
{
	if (!fuxiDpuDualActive() || fuxiPanelLock == nullptr) {
		return false;
	}
	IOLockLock(fuxiPanelLock);
	if (fuxiDpuFlipMode == 0u || fuxiDpuStopping || !fuxiDpuDualReady ||
	    !__atomic_load_n(&fuxiPanel120Active, __ATOMIC_ACQUIRE) ||
	    fuxiDpuCtl0Map == nullptr || fuxiDpuVig0Map == nullptr ||
	    fuxiDpuDma0Map == nullptr || fuxiDpuLm0Map == nullptr || fuxiDpuBuf[3] == nullptr) {
		IOLockUnlock(fuxiPanelLock);
		return false;
	}
	fuxiDpuReapExpiredLeasesLocked();
	auto tryPickLocked = [&](uint32_t *vOut, uint32_t *dOut) -> bool {
		fuxiDpuSyncHardwareLocked();
		uint32_t vSlot = 0xffffffffu;
		uint32_t dSlot = 0xffffffffu;
		bool recyclePending = false;
		if (!needWriteBg) {
			if (fuxiDpuDualBgSlot >= 4u || fuxiDpuBuf[fuxiDpuDualBgSlot] == nullptr) {
				return false;
			}
			vSlot = fuxiDpuDualBgSlot;
		} else {
			/* 全池 4 槽优先挑与上次不同的空闲槽给 VIG0 */
			const uint32_t vBase = (fuxiDpuDualBgSlot < 4u) ? ((fuxiDpuDualBgSlot + 1u) & 3u) : 0u;
			for (uint32_t k = 0; k < 4u; k++) {
				const uint32_t s = (vBase + k) & 3u;
				if (!fuxiDpuSlotBusyLocked(s)) {
					vSlot = s;
					break;
				}
			}
			if (vSlot == 0xffffffffu && fuxiDpuPendingIdx < 4u &&
			    !fuxiDpuSlotBusyNoPendingLocked(fuxiDpuPendingIdx)) {
				vSlot = fuxiDpuPendingIdx;
				recyclePending = true;
			}
			if (vSlot == 0xffffffffu) {
				return false;
			}
		}
		/* 全池 4 槽为 DMA0 挑不与 vSlot 冲突的空闲槽（底图复用时 DMA0 独占其余 3 槽构成真三缓冲） */
		const uint32_t dBase = (fuxiDpuDmaFrontIdx < 4u) ? ((fuxiDpuDmaFrontIdx + 1u) & 3u) : 3u;
		for (uint32_t k = 0; k < 4u; k++) {
			const uint32_t s = (dBase + k) & 3u;
			if (s != vSlot && !fuxiDpuSlotBusyLocked(s)) {
				dSlot = s;
				break;
			}
		}
		if (dSlot == 0xffffffffu && fuxiDpuDmaPendingIdx < 4u && fuxiDpuDmaPendingIdx != vSlot &&
		    !fuxiDpuSlotBusyNoPendingLocked(fuxiDpuDmaPendingIdx)) {
			dSlot = fuxiDpuDmaPendingIdx;
			recyclePending = true;
		}
		if (dSlot == 0xffffffffu) {
			return false;
		}
		if (recyclePending) {
			fuxiDpuClearPendingForRecycleLocked(fuxiDpuPendingIdx);
		}
		*vOut = vSlot;
		*dOut = dSlot;
		return true;
	};
	uint32_t vigIdx = 0xffffffffu, dmaIdx = 0xffffffffu;
	bool ok = tryPickLocked(&vigIdx, &dmaIdx);
	if (!ok) {
		uint64_t waitCap = 0;
		nanoseconds_to_absolutetime(7500ULL * NSEC_PER_USEC, &waitCap);
		const uint64_t endDeadline = mach_absolute_time() + waitCap;
		for (unsigned tries = 0; tries < 50u && mach_absolute_time() < endDeadline; tries++) {
			fuxiDpuWaitSlotReleaseLocked(endDeadline);
			if (fuxiDpuFlipMode == 0u || fuxiDpuStopping || !fuxiDpuDualReady ||
			    !__atomic_load_n(&fuxiPanel120Active, __ATOMIC_ACQUIRE)) {
				IOLockUnlock(fuxiPanelLock);
				return false;
			}
			ok = tryPickLocked(&vigIdx, &dmaIdx);
			if (ok) {
				break;
			}
		}
	}
	if (!ok || vigIdx >= 4u || dmaIdx >= 4u || fuxiDpuBuf[vigIdx] == nullptr || fuxiDpuBuf[dmaIdx] == nullptr) {
		IOLockUnlock(fuxiPanelLock);
		return false;
	}
	/* 非 HKDP CPU 写 DMA0 前景槽，原子失效旧 HKDP 前景槽复用元数据防误复旧 UI */
	fuxiDpuClearDualFgLocked();
	if (needWriteBg) {
		fuxiDpuInvalidateLastHkdpFgSlotLocked(vigIdx);
		fuxiDpuSlotStride[vigIdx] = kFuxiDpuDirectStride;
		fuxiDpuCpuWriteMask |= (1u << vigIdx);
	}
	fuxiDpuInvalidateLastHkdpFgSlotLocked(dmaIdx);
	fuxiDpuSlotStride[dmaIdx] = kFuxiDpuDirectStride;
	fuxiDpuCpuWriteMask |= (1u << dmaIdx);
	fuxiDpuInFlight++;
	IOLockUnlock(fuxiPanelLock);
	*outVigIdx = vigIdx;
	*outVigBuf = needWriteBg ? fuxiDpuBuf[vigIdx] : nullptr;
	*outDmaIdx = dmaIdx;
	*outDmaBuf = fuxiDpuBuf[dmaIdx];
	return true;
}

/* 独立高优 (pri=92) 异步翻页微线程：统一调度单管道 VIG0 与双管道 VIG0+DMA0 原子翻页，
 * 等 CTL_FLUSH 全位清零后微秒级拍下 pending 帧，实现 waited=0、in_drv<=1ms、0 撞槽 0 撕裂 */
static void
fuxiDpuFlipThreadMain(void * param __unused, wait_result_t result __unused)
{
	if (fuxiPanelLock == nullptr) {
		return;
	}
	IOLockLock(fuxiPanelLock);
	for (;;) {
		while (!fuxiDpuFlipThreadStop && !fuxiDpuStopping &&
		    (fuxiDpuPendingIdx == 0xffffffffu || __atomic_load_n(&fuxiPanelHwSleeping, __ATOMIC_ACQUIRE))) {
			IOLockSleep(fuxiPanelLock, &fuxiDpuPendingIdx, THREAD_UNINT);
		}
		if (fuxiDpuFlipThreadStop || fuxiDpuStopping || fuxiDpuFlipMode == 0u ||
		    !__atomic_load_n(&fuxiPanel120Active, __ATOMIC_ACQUIRE) ||
		    fuxiDpuVig0Map == nullptr || fuxiDpuCtl0Map == nullptr) {
			break;
		}
		if (fuxiDpuPendingIdx >= 4u) {
			fuxiDpuPendingIdx = 0xffffffffu;
			fuxiDpuDmaPendingIdx = 0xffffffffu;
			continue;
		}
		uint64_t waitDeadline = 0;
		nanoseconds_to_absolutetime(18ULL * NSEC_PER_MSEC, &waitDeadline);
		waitDeadline += mach_absolute_time();
		unsigned tries = 0;
		bool k32Crossed = false;
		uint32_t k36PostCrossPolls = 0u;
		uint32_t k38PorchPolls = 0u;
		uint32_t k32PrevLine = 0xffffffffu;
		while (!fuxiDpuFlipThreadStop && !fuxiDpuStopping &&
		    !__atomic_load_n(&fuxiPanelHwSleeping, __ATOMIC_ACQUIRE) &&
		    fuxiDpuPendingIdx < 4u &&
		    (fuxiDpuCtl0Regs()[0x18u / 4u] & kFuxiDpuFlushBusyMask) != 0u &&
		    tries < 240u && mach_absolute_time() < waitDeadline) {
			uint32_t sleepUs = FUXI_DPU_TE_FALLBACK_US;
			uint32_t leewayUs = 0u;
			const vm_offset_t bIntf = __atomic_load_n(&gFuxiFlipBeamIntf, __ATOMIC_ACQUIRE);
			if (bIntf != 0) {
				const uint32_t bLine = *(volatile const uint32_t *)(bIntf + INTF_LINE_COUNT);
				const uint32_t bLines = __atomic_load_n(&gFuxiFlipBeamLines, __ATOMIC_RELAXED);
				const uint32_t bPeriodUs = __atomic_load_n(&gFuxiFlipBeamPeriodUs, __ATOMIC_RELAXED);
				bool pred = false;
				if (gFuxiDpuOneShot != 0u && gFuxiDpuK32 != 0u) {
					if (gFuxiDpuK36 != 0u && gFuxiDpuK38 != 0u) {
						const uint32_t k38BeforePorch = k38PorchPolls;
						if (gFuxiDpuK53 != 0u) {
							sleepUs = hakios_k53_dpu_predict_te_wait(bLine, bLines, bPeriodUs,
							    FUXI_DPU_TE_ONESHOT_MAX_US, fuxiDpuK36CrossOverUs, tries, k32PrevLine,
							    &k32Crossed, &k38PorchPolls, &k36PostCrossPolls, &leewayUs, &pred);
						} else {
							sleepUs = fuxiDpuPredictTeWaitK38(bLine, bLines, bPeriodUs,
							    FUXI_DPU_TE_ONESHOT_MAX_US, fuxiDpuK36CrossOverUs, tries, k32PrevLine,
							    &k32Crossed, &k38PorchPolls, &k36PostCrossPolls, &leewayUs, &pred);
						}
						if (k38BeforePorch == 0u && k38PorchPolls > 0u) {
							__atomic_fetch_add(&fuxiDpuK38PorchHits, 1ULL, __ATOMIC_RELAXED);
						}
					} else if (k32Crossed || (tries > 0u && k32PrevLine != 0xffffffffu && bLine < k32PrevLine)) {
						sleepUs = FUXI_DPU_TE_FINE_POLL_US;
						leewayUs = 0u;
						pred = false;
						if (k32Crossed) {
							k36PostCrossPolls++;
						}
					} else {
						if (gFuxiDpuK36 != 0u) {
							sleepUs = fuxiDpuPredictTeWaitK36(bLine, bLines, bPeriodUs,
							    FUXI_DPU_TE_ONESHOT_MAX_US, fuxiDpuK36CrossOverUs, &leewayUs, &pred);
						} else {
							sleepUs = fuxiDpuPredictTeWaitK32(bLine, bLines, bPeriodUs,
							    FUXI_DPU_TE_ONESHOT_MAX_US, &leewayUs, &pred);
						}
						if (pred && leewayUs == 0u) {
							k32Crossed = true;
						}
					}
					k32PrevLine = bLine;
				} else if (gFuxiDpuOneShot != 0u) {
					sleepUs = fuxiDpuPredictTeWaitUsEx(bLine, bLines, bPeriodUs,
					    FUXI_DPU_TE_ONESHOT_MAX_US, FUXI_DPU_TE_ONESHOT_MARGIN_US, &pred);
				} else {
					sleepUs = fuxiDpuPredictTeWaitUs(bLine, bLines, bPeriodUs, &pred);
				}
				if (pred) {
					__atomic_fetch_add(&fuxiDpuFlipPredSleeps, 1, __ATOMIC_RELAXED);
				} else {
					__atomic_fetch_add(&fuxiDpuFlipFinePolls, 1, __ATOMIC_RELAXED);
				}
			}
			if (gFuxiDpuOneShot != 0u) {
				uint64_t deltaAbs = 0;
				nanoseconds_to_absolutetime((uint64_t)sleepUs * NSEC_PER_USEC, &deltaAbs);
				uint64_t leewayAbs = 0;
				if (leewayUs > 0u) {
					nanoseconds_to_absolutetime((uint64_t)leewayUs * NSEC_PER_USEC, &leewayAbs);
				}
				uint64_t due = mach_absolute_time() + deltaAbs;
				if (due > waitDeadline) {
					due = waitDeadline;
				}
				/* 锁内先 assert_wait 再解锁 block，确保关机 stop 唤醒 0 丢失且绕开 1ms timer coalescing */
				if (assert_wait_deadline_with_leeway((event_t)&fuxiDpuFlipThreadStop, THREAD_UNINT,
				    TIMEOUT_URGENCY_SYS_CRITICAL | TIMEOUT_URGENCY_LEEWAY, due, leewayAbs) == THREAD_WAITING) {
					IOLockUnlock(fuxiPanelLock);
					(void)thread_block(THREAD_CONTINUE_NULL);
					IOLockLock(fuxiPanelLock);
				}
			} else {
				IOLockUnlock(fuxiPanelLock);
				delay_for_interval(sleepUs, NSEC_PER_USEC);
				IOLockLock(fuxiPanelLock);
			}
			tries++;
			if (fuxiDpuFlipThreadStop || fuxiDpuStopping || fuxiDpuFlipMode == 0u ||
			    !__atomic_load_n(&fuxiPanel120Active, __ATOMIC_ACQUIRE) ||
			    fuxiDpuVig0Map == nullptr || fuxiDpuCtl0Map == nullptr) {
				break;
			}
		}
		if (fuxiDpuFlipThreadStop || fuxiDpuStopping || fuxiDpuFlipMode == 0u ||
		    !__atomic_load_n(&fuxiPanel120Active, __ATOMIC_ACQUIRE) ||
		    fuxiDpuVig0Map == nullptr || fuxiDpuCtl0Map == nullptr) {
			break;
		}
		if (gFuxiDpuOneShot != 0u && gFuxiDpuK32 != 0u && gFuxiDpuK36 != 0u && k32Crossed) {
			const bool k36Cleared = ((fuxiDpuCtl0Regs()[0x18u / 4u] & kFuxiDpuFlushBusyMask) == 0u);
			if (gFuxiDpuK53 != 0u) {
				fuxiDpuK36CrossOverUs = hakios_k53_dpu_adapt_cross_over(fuxiDpuK36CrossOverUs,
				    k32Crossed, k36PostCrossPolls, k36Cleared, &fuxiDpuK53CleanStreak);
			} else {
				fuxiDpuK36CrossOverUs = fuxiDpuAdaptCrossOverK36(fuxiDpuK36CrossOverUs,
				    k32Crossed, k36PostCrossPolls, k36Cleared);
			}
		}
		if (__atomic_load_n(&fuxiPanelHwSleeping, __ATOMIC_ACQUIRE)) {
			continue;
		}
		if (fuxiDpuPendingIdx < 4u) {
			/* r862 (#1225 真凶 #3): 若 4352B <-> 4320B 步长切换或单/双管道拓扑切换且 flushBusy 仍非零，追加等至多 1 TE (8.5ms) 再拍，物理级杜绝跨 TE 错步长花屏 */
			if ((fuxiDpuCtl0Regs()[0x18u / 4u] & kFuxiDpuFlushBusyMask) != 0u) {
				const bool strideChg = (fuxiDpuFrontIdx < 4u &&
				    fuxiDpuSlotStride[fuxiDpuPendingIdx] != fuxiDpuSlotStride[fuxiDpuFrontIdx]);
				const bool wantDualNow = (fuxiDpuDmaPendingIdx < 4u && fuxiDpuDualReady);
				const bool topoChg = (wantDualNow != fuxiDpuDualOn);
				if (strideChg || topoChg) {
					uint64_t guardDeadline = 0;
					nanoseconds_to_absolutetime(8500ULL * NSEC_PER_USEC, &guardDeadline);
					guardDeadline += mach_absolute_time();
					while (!fuxiDpuFlipThreadStop && !fuxiDpuStopping &&
					    !__atomic_load_n(&fuxiPanelHwSleeping, __ATOMIC_ACQUIRE) &&
					    fuxiDpuPendingIdx < 4u &&
					    (fuxiDpuCtl0Regs()[0x18u / 4u] & kFuxiDpuFlushBusyMask) != 0u &&
					    mach_absolute_time() < guardDeadline) {
						IOLockUnlock(fuxiPanelLock);
						delay_for_interval(200, NSEC_PER_USEC);
						IOLockLock(fuxiPanelLock);
						if (fuxiDpuFlipThreadStop || fuxiDpuStopping || fuxiDpuFlipMode == 0u ||
						    !__atomic_load_n(&fuxiPanel120Active, __ATOMIC_ACQUIRE) ||
						    fuxiDpuVig0Map == nullptr || fuxiDpuCtl0Map == nullptr) {
							break;
						}
					}
					if (fuxiDpuFlipThreadStop || fuxiDpuStopping || fuxiDpuFlipMode == 0u ||
					    !__atomic_load_n(&fuxiPanel120Active, __ATOMIC_ACQUIRE) ||
					    fuxiDpuVig0Map == nullptr || fuxiDpuCtl0Map == nullptr) {
						break;
					}
				}
			}
		}
		if (__atomic_load_n(&fuxiPanelHwSleeping, __ATOMIC_ACQUIRE)) {
			continue;
		}
		if (fuxiDpuPendingIdx < 4u) {
			const uint32_t vigIdx = fuxiDpuPendingIdx;
			const uint32_t dmaIdx = fuxiDpuDmaPendingIdx;
			fuxiDpuPendingIdx = 0xffffffffu;
			fuxiDpuDmaPendingIdx = 0xffffffffu;
			if ((fuxiDpuCtl0Regs()[0x18u / 4u] & kFuxiDpuFlushBusyMask) == 0u) {
				fuxiDpuScanIdx = fuxiDpuFrontIdx;
				fuxiDpuHoldIdx = 0xffffffffu;
				fuxiDpuDmaScanIdx = fuxiDpuDmaFrontIdx;
				fuxiDpuDmaHoldIdx = 0xffffffffu;
				fuxiDpuFifoSaved++;
			} else {
				fuxiDpuHoldIdx = fuxiDpuFrontIdx;
				fuxiDpuDmaHoldIdx = fuxiDpuDmaFrontIdx;
				fuxiDpuReplaced++;
				fuxiDpuTimeouts++;
			}
			fuxiDpuApplyFrameLocked(vigIdx, dmaIdx, fuxiDpuFlipMode);
			fuxiDpuFrontIdx = vigIdx;
			fuxiDpuDmaFrontIdx = (dmaIdx < 4u && fuxiDpuDualOn) ? dmaIdx : 0xffffffffu;
			fuxiDpuFlips++;
			IOLockWakeup(fuxiPanelLock, &fuxiDpuFrontIdx, false);
		}
	}
	fuxiDpuPendingIdx = 0xffffffffu;
	fuxiDpuDmaPendingIdx = 0xffffffffu;
	fuxiDpuFlipThreadRunning = false;
	IOLockWakeup(fuxiPanelLock, &fuxiDpuFlipThreadRunning, false);
	IOLockUnlock(fuxiPanelLock);
}

/* 持 fuxiPanelLock 下统一原子拍下或 0us 异步投递单/双管道帧（dmaIdx==0xffffffff 表示单管道，否则双管道） */
static void
fuxiDpuCommitLocked(uint32_t vigIdx, uint32_t dmaIdx)
{
	if (fuxiDpuFlipMode != 0u && !fuxiDpuStopping && __atomic_load_n(&fuxiPanel120Active, __ATOMIC_ACQUIRE) &&
	    fuxiDpuVig0Map != nullptr && fuxiDpuCtl0Map != nullptr && vigIdx < 4u) {
		const bool hwSleeping = __atomic_load_n(&fuxiPanelHwSleeping, __ATOMIC_ACQUIRE);
		if (!hwSleeping) {
			fuxiLitAutoResumeLocked("commit");
			fuxiLitIdleArmLocked();
		}
		const bool flushBusy = hwSleeping ? true : ((fuxiDpuCtl0Regs()[0x18u / 4u] & kFuxiDpuFlushBusyMask) != 0u);
		if (dmaIdx < 4u) {
			fuxiDpuDualBgSlot = vigIdx;
			if (fuxiDpuDualFgSlot < 4u && dmaIdx != fuxiDpuDualFgSlot) {
				fuxiDpuClearDualFgLocked();
			}
		} else {
			fuxiDpuDualBgSlot = 0xffffffffu;
			fuxiDpuClearDualFgLocked();
		}
		if (hwSleeping) {
			fuxiDpuPendingIdx = vigIdx;
			fuxiDpuDmaPendingIdx = dmaIdx;
		} else if (!flushBusy && fuxiDpuPendingIdx == 0xffffffffu) {
			fuxiDpuScanIdx = fuxiDpuFrontIdx;
			fuxiDpuHoldIdx = 0xffffffffu;
			fuxiDpuDmaScanIdx = fuxiDpuDmaFrontIdx;
			fuxiDpuDmaHoldIdx = 0xffffffffu;
			fuxiDpuApplyFrameLocked(vigIdx, dmaIdx, fuxiDpuFlipMode);
			fuxiDpuFrontIdx = vigIdx;
			fuxiDpuDmaFrontIdx = (dmaIdx < 4u && fuxiDpuDualOn) ? dmaIdx : 0xffffffffu;
			fuxiDpuFlips++;
		} else if (fuxiDpuBufCount >= 3u && fuxiDpuFlipThreadRunning) {
			const bool hadPending = (fuxiDpuPendingIdx != 0xffffffffu);
			if (hadPending) {
				fuxiDpuReplaced++;
			}
			fuxiDpuPendingIdx = vigIdx;
			fuxiDpuDmaPendingIdx = dmaIdx;
			IOLockWakeup(fuxiPanelLock, &fuxiDpuPendingIdx, false);
			if (hadPending && gFuxiDpuK32 != 0u) {
				/* r893 K32: 旧 pending 槽已被新帧覆写释放，立刻唤醒等待空闲槽位的单层/双管线线程 */
				IOLockWakeup(fuxiPanelLock, &fuxiDpuFrontIdx, false);
			}
		} else {
			if (!flushBusy) {
				fuxiDpuScanIdx = fuxiDpuFrontIdx;
				fuxiDpuHoldIdx = 0xffffffffu;
				fuxiDpuDmaScanIdx = fuxiDpuDmaFrontIdx;
				fuxiDpuDmaHoldIdx = 0xffffffffu;
			} else {
				fuxiDpuHoldIdx = fuxiDpuFrontIdx;
				fuxiDpuDmaHoldIdx = fuxiDpuDmaFrontIdx;
				fuxiDpuReplaced++;
				if (fuxiPanelIntfMap != nullptr) {
					auto intf = reinterpret_cast<volatile const uint32_t *>(
					    fuxiPanelIntfMap->getVirtualAddress() + (kFuxiIntf1 & 0x3fffULL));
					const uint32_t line = intf[INTF_LINE_COUNT / 4];
					fuxiDpuRepLineSum += line;
					if (fuxiDpuRepLineCount == 0u || line < fuxiDpuRepLineMin) {
						fuxiDpuRepLineMin = line;
					}
					if (line > fuxiDpuRepLineMax) {
						fuxiDpuRepLineMax = line;
					}
					fuxiDpuRepLineCount++;
				}
			}
			fuxiDpuApplyFrameLocked(vigIdx, dmaIdx, fuxiDpuFlipMode);
			fuxiDpuFrontIdx = vigIdx;
			fuxiDpuDmaFrontIdx = (dmaIdx < 4u && fuxiDpuDualOn) ? dmaIdx : 0xffffffffu;
			fuxiDpuFlips++;
		}
	}
	if (vigIdx < 4u) {
		fuxiDpuCpuWriteMask &= ~(1u << vigIdx);
	}
	if (dmaIdx < 4u) {
		fuxiDpuCpuWriteMask &= ~(1u << dmaIdx);
	}
	if (fuxiDpuInFlight > 0u) {
		fuxiDpuInFlight--;
	}
}

/* 统一刷出 WC 写入屏障并原子拍下或 0us 异步投递单/双管道帧（dmaIdx==0xffffffff 表示单管道，否则双管道） */
static void
fuxiDpuCommitInternal(uint32_t vigIdx, uint32_t dmaIdx)
{
	__asm__ volatile("dsb sy" ::: "memory");
	if (fuxiPanelLock == nullptr) {
		return;
	}
	IOLockLock(fuxiPanelLock);
	fuxiDpuCommitLocked(vigIdx, dmaIdx);
	IOLockUnlock(fuxiPanelLock);
}

static void
fuxiDpuCommitFrame(uint32_t backIdx, const unsigned *swapsWaitingPtr = nullptr)
{
	(void)swapsWaitingPtr;
	fuxiDpuCommitInternal(backIdx, 0xffffffffu);
}

static void
fuxiDpuCommitDualFrame(uint32_t vigIdx, uint32_t dmaIdx)
{
	fuxiDpuCommitInternal(vigIdx, dmaIdx);
}

/*
 * AdrenoZero-Direct 跨模块导出接口（供 HakiosGPU 映射 cont_splash_region 4 槽物理显存与跨进程零撞槽租约）：
 * - 全池与 fuxiDpuSlotBusyLocked 共享一把 fuxiPanelLock，物理级 0 撞槽 0 撕裂；
 * - 最多并发借出 2 槽，且 100ms 防泄漏自动回收，任意不可用态立返 -1 无缝回退 HK10。
 */
extern "C" uint32_t
hakios_fuxi_dpu_direct_phys(uint32_t slot, uint32_t *outBytes, uint32_t *outStride)
{
	if (gFuxiDpuDirect == 0 || slot >= 4u || !fuxiDpuFlipActive() || fuxiPanelLock == nullptr) {
		return 0u;
	}
	IOLockLock(fuxiPanelLock);
	const uint32_t totalSlots = (fuxiDpuBuf[3] != nullptr) ? 4u : fuxiDpuBufCount;
	const bool ok = (fuxiDpuFlipMode != 0u && !fuxiDpuStopping && fuxiDpuBufCount >= 3u &&
	    slot < totalSlots && fuxiDpuBuf[slot] != nullptr);
	IOLockUnlock(fuxiPanelLock);
	if (!ok) {
		return 0u;
	}
	if (outBytes != nullptr) {
		*outBytes = kFuxiDpuMapBytes;
	}
	if (outStride != nullptr) {
		*outStride = kFuxiDpuDirectStride;
	}
	return kFuxiDpuBufPhys[slot];
}

extern "C" int HAKIOS_R929_NOFP
hakios_fuxi_dpu_lease_direct(int prevSlot, uint32_t prevGen, uint32_t *outGen, uint32_t *outRecSid, uint32_t *outRecIdx)
{
	if (outRecSid != nullptr) {
		*outRecSid = 0u;
	}
	if (outRecIdx != nullptr) {
		*outRecIdx = 0u;
	}
	/* r861 A1: 放开 replayd 录屏期间的 HKDP 租约，主屏维持 6us 零拷贝直出，并按 1:2 严格分频透传闲置 gRecSurf[back] 供 GPU 硬件直写 */
	if (gFuxiDpuDirect == 0 || !fuxiDpuFlipActive() || fuxiPanelLock == nullptr ||
	    !__atomic_load_n(&fuxiDpuDirectAllow, __ATOMIC_ACQUIRE)) {
		return -1;
	}
	IOLockLock(fuxiPanelLock);
	int chosen = -1;
	uint32_t gen = 0u;
	/* r929 K1: 同帧未进 SwapEnd 队列的 prevSlot 原地续租（Adreno 严格 FIFO RingBuffer，消灭灵动岛 expired=+21/+37） */
	if (prevSlot >= 0 && prevSlot < 4 && prevGen != 0u) {
		const uint32_t ps = (uint32_t)prevSlot;
		fuxiDpuSyncHardwareLocked();
		const uint32_t queuedGen = __atomic_load_n(&fuxiDpuSwapQueuedGen[ps], __ATOMIC_ACQUIRE);
		if (hakios_r929_dpu_can_same_frame_reuse(
		        gFuxiDpuSameFrameReuse != 0u, prevSlot, prevGen,
		        fuxiDpuFlipMode, fuxiDpuStopping,
		        __atomic_load_n(&fuxiPanel120Active, __ATOMIC_ACQUIRE),
		        (fuxiDpuCtl0Map != nullptr && fuxiDpuVig0Map != nullptr),
		        fuxiDpuBuf[ps] != nullptr,
		        fuxiDpuGpuLeaseMask, fuxiDpuGpuLeaseGen[ps], queuedGen,
		        fuxiDpuScanIdx, fuxiDpuFrontIdx, fuxiDpuHoldIdx, fuxiDpuPendingIdx,
		        fuxiDpuDmaScanIdx, fuxiDpuDmaFrontIdx, fuxiDpuDmaHoldIdx, fuxiDpuDmaPendingIdx,
		        fuxiDpuCpuWriteMask)) {
			uint32_t newGen = ++fuxiDpuGpuLeaseNextGen;
			if (newGen == 0u) {
				newGen = ++fuxiDpuGpuLeaseNextGen;
			}
			fuxiDpuGpuLeaseAt[ps] = mach_absolute_time();
			fuxiDpuGpuLeaseGen[ps] = newGen;
			if (ps == fuxiDpuDualFgSlot) {
				fuxiDpuClearDualFgLocked();
			}
			fuxiDpuInvalidateLastHkdpFgSlotLocked(ps);
			fuxiDpuDirectLeases++;
			fuxiDpuDirectReused++;
			chosen = (int)ps;
			gen = newGen;
		}
	}
	/* r865 M2 (#1272): 逃生舱 dpu_same_frame_reuse=0 或已进 SwapEnd 队列时保留原 >=25ms + fence 完结回收 */
	if (chosen < 0 && prevSlot >= 0 && prevSlot < 4 && prevGen != 0u) {
		const uint32_t ps = (uint32_t)prevSlot;
		const uint64_t now = mach_absolute_time();
		uint64_t minAge = 0;
		nanoseconds_to_absolutetime(25ULL * NSEC_PER_MSEC, &minAge);
		if ((fuxiDpuGpuLeaseMask & (1u << ps)) != 0u &&
		    fuxiDpuGpuLeaseGen[ps] == prevGen &&
		    now >= fuxiDpuGpuLeaseAt[ps] &&
		    (now - fuxiDpuGpuLeaseAt[ps]) >= minAge &&
		    hakios_gpu_direct_slot_done != nullptr &&
		    hakios_gpu_direct_slot_done(ps) &&
		    ps != fuxiDpuScanIdx && ps != fuxiDpuFrontIdx &&
		    ps != fuxiDpuHoldIdx && ps != fuxiDpuPendingIdx &&
		    ps != fuxiDpuDmaScanIdx && ps != fuxiDpuDmaFrontIdx &&
		    ps != fuxiDpuDmaHoldIdx && ps != fuxiDpuDmaPendingIdx &&
		    (fuxiDpuCpuWriteMask & (1u << ps)) == 0u) {
			fuxiDpuGpuLeaseMask &= ~(1u << ps);
			fuxiDpuGpuLeaseGen[ps] = 0u;
		}
	}
	auto tryLeaseLocked = [&](int *slotOut, uint32_t *genOut) -> bool {
		if (fuxiDpuFlipMode == 0u || fuxiDpuStopping || fuxiDpuBufCount < 3u ||
		    !__atomic_load_n(&fuxiPanel120Active, __ATOMIC_ACQUIRE) ||
		    fuxiDpuCtl0Map == nullptr || fuxiDpuVig0Map == nullptr) {
			return false;
		}
		fuxiDpuSyncHardwareLocked();
		fuxiDpuReapExpiredLeasesLocked();
		/* r859 K2: 单图层全屏(!fuxiDpuDualOn)允许至多 2 槽并发在 GPU 流水线(仍稳留 >=2 槽给 Scan+Front)；双图层保持至多 1 槽 */
		const uint32_t totalSlots = (fuxiDpuBuf[3] != nullptr) ? 4u : fuxiDpuBufCount;
		const uint32_t mLease = fuxiDpuGpuLeaseMask;
		const uint32_t leasedCnt = ((mLease >> 0u) & 1u) + ((mLease >> 1u) & 1u) + ((mLease >> 2u) & 1u) + ((mLease >> 3u) & 1u);
		const uint32_t maxLease = fuxiDpuDualOn ? 1u : 2u;
		if (totalSlots < 4u || leasedCnt >= maxLease) {
			return false;
		}
		uint32_t leaseBusy = 0u;
		for (uint32_t j = 0; j < totalSlots; j++) {
			if (fuxiDpuBuf[j] == nullptr || fuxiDpuSlotBusyLocked(j)) {
				leaseBusy |= (1u << j);
			}
		}
		const uint32_t s = hakios_r929_dpu_pick_free_prefer_preserve_mask(
		    fuxiDpuGpuLeaseCursor % totalSlots, totalSlots, leaseBusy, fuxiDpuFgPreserveMaskLocked());
		if (s < totalSlots) {
			fuxiDpuGpuLeaseCursor = (s + 1u) % totalSlots;
			uint32_t nextGen = ++fuxiDpuGpuLeaseNextGen;
			if (nextGen == 0u) {
				nextGen = ++fuxiDpuGpuLeaseNextGen;
			}
			fuxiDpuGpuLeaseMask |= (1u << s);
			fuxiDpuGpuLeaseAt[s] = mach_absolute_time();
			fuxiDpuGpuLeaseGen[s] = nextGen;
			if (s == fuxiDpuDualFgSlot) {
				fuxiDpuClearDualFgLocked();
			}
			fuxiDpuInvalidateLastHkdpFgSlotLocked(s);
			fuxiDpuDirectLeases++;
			*slotOut = (int)s;
			*genOut = nextGen;
			return true;
		}
		return false;
	};
	if (chosen < 0 && !tryLeaseLocked(&chosen, &gen)) {
		/* r859 K2: 4 槽瞬时全忙时微秒轻等收紧至最多 4×100us = 400us，消除 1.8ms 硬阻塞 */
		for (unsigned tries = 0; tries < 4u; tries++) {
			if (fuxiDpuFlipMode == 0u || fuxiDpuStopping ||
			    !__atomic_load_n(&fuxiPanel120Active, __ATOMIC_ACQUIRE) ||
			    !__atomic_load_n(&fuxiDpuDirectAllow, __ATOMIC_ACQUIRE)) {
				break;
			}
			IOLockUnlock(fuxiPanelLock);
			delay_for_interval(100, NSEC_PER_USEC);
			IOLockLock(fuxiPanelLock);
			if (tryLeaseLocked(&chosen, &gen)) {
				break;
			}
		}
	}
	IOLockUnlock(fuxiPanelLock);
	if (chosen >= 0 && outGen != nullptr) {
		*outGen = gen;
	}
	if (chosen >= 0 && outRecSid != nullptr && outRecIdx != nullptr && gRecFlipLock != nullptr) {
		const uint32_t w0 = __atomic_load_n(&gRecWantSid[0], __ATOMIC_ACQUIRE);
		const uint32_t w1 = __atomic_load_n(&gRecWantSid[1], __ATOMIC_ACQUIRE);
		const uint32_t b0 = __atomic_load_n(&gRecBoundSid[0], __ATOMIC_ACQUIRE);
		const uint32_t b1 = __atomic_load_n(&gRecBoundSid[1], __ATOMIC_ACQUIRE);
		if (w0 != 0u && w1 != 0u && b0 == w0 && b1 == w1) {
			const uint64_t nowAbs = mach_absolute_time();
			IOLockLock(gRecFlipLock);
			fbRecEnsureTicksLocked();
			if (gRecPendingFlipReady && (nowAbs - gRecReadStartAbs) >= gRec12msTicks) {
				fbRecCommitPendingLocked(nowAbs);
			}
			if (!gRecPendingFlipReady && gRecGpuPendingSlot != 0xffffffffu &&
			    (nowAbs - gRecGpuPendingAt) >= gRec100msTicks) {
				gRecGpuPendingSlot = 0xffffffffu;
				gRecGpuPendingAt = 0u;
			}
			/* r862 修复 A: 60Hz 弹性相位累加器（Bresenham 欠债补帧，120Hz 精确 1:2，90-105 FPS 自动补发 0 reused，上限 clamp 33.33ms 防漂移） */
			if (gRecPhaseLastAbs == 0u) {
				gRecPhaseLastAbs = nowAbs;
				gRecPhaseAcc = gRec16_67msTicks;
			} else if (nowAbs > gRecPhaseLastAbs) {
				uint64_t dt = nowAbs - gRecPhaseLastAbs;
				gRecPhaseLastAbs = nowAbs;
				if (dt > gRec33_33msTicks) {
					dt = gRec33_33msTicks;
				}
				gRecPhaseAcc += dt;
				if (gRecPhaseAcc > gRec33_33msTicks) {
					gRecPhaseAcc = gRec33_33msTicks;
				}
			}
			if (gRecPhaseAcc >= gRec16_0msTicks && gRecGpuPendingSlot == 0xffffffffu && !gRecPendingFlipReady) {
				const uint32_t backIdx = (__atomic_load_n(&gRecFrontIdx, __ATOMIC_ACQUIRE) & 1u) ^ 1u;
				const uint32_t rsid = __atomic_load_n(&gRecBoundSid[backIdx], __ATOMIC_ACQUIRE);
				if (rsid != 0u) {
					gRecGpuPendingSlot = backIdx;
					gRecGpuPendingAt = nowAbs;
					gRecPhaseAcc = (gRecPhaseAcc >= gRec16_67msTicks) ? (gRecPhaseAcc - gRec16_67msTicks) : 0u;
					*outRecSid = rsid;
					*outRecIdx = backIdx;
				}
			}
			IOLockUnlock(gRecFlipLock);
		}
	}
	return chosen;
}

extern "C" void
hakios_fuxi_dpu_release_direct_all(void)
{
	if (fuxiPanelLock == nullptr) {
		return;
	}
	IOLockLock(fuxiPanelLock);
	fuxiDpuGpuLeaseMask = 0u;
	for (uint32_t s = 0; s < 4u; s++) {
		fuxiDpuGpuLeaseGen[s] = 0u;
		__atomic_store_n(&fuxiDpuSwapQueuedGen[s], 0u, __ATOMIC_RELEASE);
	}
	IOLockUnlock(fuxiPanelLock);
}

static bool
fuxiDpuValidateDirectLease(uint32_t slot, uint32_t gen)
{
	if (gFuxiDpuDirect == 0 || slot >= 4u || gen == 0u || !fuxiDpuFlipActive() || fuxiPanelLock == nullptr) {
		return false;
	}
	IOLockLock(fuxiPanelLock);
	const bool ok = (fuxiDpuFlipMode != 0u && !fuxiDpuStopping &&
	    (fuxiDpuGpuLeaseMask & (1u << slot)) != 0u && fuxiDpuGpuLeaseGen[slot] == gen);
	IOLockUnlock(fuxiPanelLock);
	return ok;
}

/* 单图层 AdrenoZero-Direct 原子交接并翻页：锁内验证并清除租约 + 设步长 0x1100 + 同临界区提交 DPU，零空窗零拷贝 */
static bool
fuxiDpuCommitDirectSingle(uint32_t slot, uint32_t gen)
{
	if (slot >= 4u || gen == 0u || !fuxiDpuFlipActive() || fuxiPanelLock == nullptr) {
		return false;
	}
	__asm__ volatile("dsb sy" ::: "memory");
	IOLockLock(fuxiPanelLock);
	if (fuxiDpuFlipMode == 0u || fuxiDpuStopping || !__atomic_load_n(&fuxiPanel120Active, __ATOMIC_ACQUIRE) ||
	    fuxiDpuVig0Map == nullptr || fuxiDpuCtl0Map == nullptr || fuxiDpuBuf[slot] == nullptr ||
	    (fuxiDpuGpuLeaseMask & (1u << slot)) == 0u || fuxiDpuGpuLeaseGen[slot] != gen) {
		IOLockUnlock(fuxiPanelLock);
		return false;
	}
	fuxiDpuGpuLeaseMask &= ~(1u << slot);
	fuxiDpuGpuLeaseGen[slot] = 0u;
	fuxiDpuSlotStride[slot] = kFuxiDpuDirectStride;
	if (slot == fuxiDpuDualBgSlot) {
		fuxiDpuDualBgSlot = 0xffffffffu;
	}
	fuxiDpuClearDualFgLocked();
	fuxiDpuInvalidateLastHkdpFgSlotLocked(slot);
	fuxiDpuInFlight++;
	fuxiDpuCommitLocked(slot, 0xffffffffu);
	IOLockUnlock(fuxiPanelLock);
	return true;
}

/* 释放已由软件多图层合成消费完的 AdrenoZero-Direct 租约槽（仅清租约位，杜绝过期超时） */
static void
fuxiDpuReleaseDirectLease(uint32_t slot, uint32_t gen)
{
	if (slot >= 4u || gen == 0u || fuxiPanelLock == nullptr) {
		return;
	}
	IOLockLock(fuxiPanelLock);
	if ((fuxiDpuGpuLeaseMask & (1u << slot)) != 0u && fuxiDpuGpuLeaseGen[slot] == gen) {
		fuxiDpuGpuLeaseMask &= ~(1u << slot);
		fuxiDpuGpuLeaseGen[slot] = 0u;
		if (gFuxiDpuK32 != 0u) {
			IOLockWakeup(fuxiPanelLock, &fuxiDpuFrontIdx, false);
		}
	}
	IOLockUnlock(fuxiPanelLock);
}

/* r955 K59-B1: composeMultiLayer 消费完鲜活 HKDP 租约后释锁并保留 4 槽元数据，供下帧 ReuseFg 零拷贝续接 */
static void __attribute__((noinline)) HAKIOS_R955_K59_NOFP
fuxiDpuReleaseDirectLeaseKeepFgMeta(uint32_t slot, uint32_t gen, uint32_t sid)
{
	if (slot >= 4u || gen == 0u || fuxiPanelLock == nullptr) {
		return;
	}
	IOLockLock(fuxiPanelLock);
	if ((fuxiDpuGpuLeaseMask & (1u << slot)) != 0u && fuxiDpuGpuLeaseGen[slot] == gen) {
		fuxiDpuGpuLeaseMask &= ~(1u << slot);
		fuxiDpuGpuLeaseGen[slot] = 0u;
		if (gFuxiDpuR955K59 != 0u && sid != 0u && fuxiDpuBuf[slot] != nullptr) {
			fuxiDpuSlotStride[slot] = kFuxiDpuDirectStride;
			hakios_r925_dpu_last_fg_record(&fuxiDpuLastHkdpFg, slot, sid, gen);
			hakios_r929_dpu_slot_table_record(&fuxiDpuSlotHkdpMeta, slot, sid, gen);
		}
		if (gFuxiDpuK32 != 0u) {
			IOLockWakeup(fuxiPanelLock, &fuxiDpuFrontIdx, false);
		}
	}
	IOLockUnlock(fuxiPanelLock);
}

/* r955 K59-A3/F: ndMode==2 缓存回填 DMA0 后锚定 4 槽与 live FG 元数据，使后续帧立回 0us 零拷贝复用 */
static void __attribute__((noinline)) HAKIOS_R955_K59_NOFP
fuxiDpuNoteDualFgMeta(uint32_t slot, uint32_t sid, uint32_t gen)
{
	if (gFuxiDpuR955K59 == 0u || slot >= 4u || sid == 0u || gen == 0u || fuxiPanelLock == nullptr) {
		return;
	}
	IOLockLock(fuxiPanelLock);
	if (fuxiDpuBuf[slot] != nullptr) {
		fuxiDpuDualFgSlot = slot;
		fuxiDpuDualFgSid = sid;
		fuxiDpuDualFgGen = gen;
		fuxiDpuSlotStride[slot] = kFuxiDpuDirectStride;
		hakios_r925_dpu_last_fg_record(&fuxiDpuLastHkdpFg, slot, sid, gen);
		hakios_r929_dpu_slot_table_record(&fuxiDpuSlotHkdpMeta, slot, sid, gen);
	}
	IOLockUnlock(fuxiPanelLock);
}

static inline const uint8_t *
fuxiDpuDirectSlotBuf(uint32_t slot)
{
	return (slot < 4u) ? fuxiDpuBuf[slot] : nullptr;
}

/* 双图层 AdrenoZero-Direct 前景零拷贝分配：接管 GPU 已写完的 fgSlot 给 DMA0 (0x1100)，仅为底图分配/复用 VIG0 */
static bool
fuxiDpuBeginDualFrameDirectFg(bool needWriteBg, uint32_t fgSlot, uint32_t fgGen, uint32_t fgSid,
    uint32_t *outVigIdx, uint8_t **outVigBuf)
{
	if (fgSlot >= 4u || fgGen == 0u || !fuxiDpuDualActive() || fuxiPanelLock == nullptr) {
		return false;
	}
	IOLockLock(fuxiPanelLock);
	if (fuxiDpuFlipMode == 0u || fuxiDpuStopping || !fuxiDpuDualReady ||
	    !__atomic_load_n(&fuxiPanel120Active, __ATOMIC_ACQUIRE) ||
	    fuxiDpuCtl0Map == nullptr || fuxiDpuVig0Map == nullptr ||
	    fuxiDpuDma0Map == nullptr || fuxiDpuLm0Map == nullptr || fuxiDpuBuf[fgSlot] == nullptr ||
	    (fuxiDpuGpuLeaseMask & (1u << fgSlot)) == 0u || fuxiDpuGpuLeaseGen[fgSlot] != fgGen) {
		IOLockUnlock(fuxiPanelLock);
		return false;
	}
	fuxiDpuReapExpiredLeasesLocked();
	auto pickVigLocked = [&](uint32_t *vOut) -> bool {
		fuxiDpuSyncHardwareLocked();
		if (!needWriteBg) {
			if (fuxiDpuDualBgSlot >= 4u || fuxiDpuDualBgSlot == fgSlot || fuxiDpuBuf[fuxiDpuDualBgSlot] == nullptr) {
				return false;
			}
			*vOut = fuxiDpuDualBgSlot;
			return true;
		}
		const uint32_t vBase = (fuxiDpuDualBgSlot < 4u) ? ((fuxiDpuDualBgSlot + 1u) & 3u) : 0u;
		uint32_t vigBusy = (1u << fgSlot);
		for (uint32_t s = 0u; s < 4u; s++) {
			if (fuxiDpuBuf[s] == nullptr || fuxiDpuSlotBusyLocked(s)) {
				vigBusy |= (1u << s);
			}
		}
		const uint32_t pickedVig = hakios_r929_dpu_pick_free_prefer_preserve_mask(
		    vBase, 4u, vigBusy, fuxiDpuFgPreserveMaskLocked());
		if (pickedVig < 4u) {
			if (gFuxiDpuR940K51 != 0u) {
				fuxiDpuInvalidateLastHkdpFgSlotLocked(pickedVig);
			}
			*vOut = pickedVig;
			return true;
		}
		if (fuxiDpuPendingIdx < 4u && fuxiDpuPendingIdx != fgSlot &&
		    !fuxiDpuSlotBusyNoPendingLocked(fuxiDpuPendingIdx)) {
			*vOut = fuxiDpuPendingIdx;
			fuxiDpuClearPendingForRecycleLocked(fuxiDpuPendingIdx);
			return true;
		}
		return false;
	};
	uint32_t vigIdx = 0xffffffffu;
	bool ok = pickVigLocked(&vigIdx);
	if (!ok && needWriteBg) {
		/* r880 闭环③ + r887 K24: 事件驱动等槽位释放（上限仍 9ms > 1 TE，零 150us 盲轮询） */
		uint64_t waitCap = 0;
		nanoseconds_to_absolutetime(9000ULL * NSEC_PER_USEC, &waitCap);
		const uint64_t endDeadline = mach_absolute_time() + waitCap;
		for (unsigned tries = 0; tries < 60u && mach_absolute_time() < endDeadline; tries++) {
			fuxiDpuWaitSlotReleaseLocked(endDeadline);
			if (fuxiDpuFlipMode == 0u || fuxiDpuStopping || !fuxiDpuDualReady ||
			    !__atomic_load_n(&fuxiPanel120Active, __ATOMIC_ACQUIRE) ||
			    (fuxiDpuGpuLeaseMask & (1u << fgSlot)) == 0u || fuxiDpuGpuLeaseGen[fgSlot] != fgGen) {
				IOLockUnlock(fuxiPanelLock);
				return false;
			}
			ok = pickVigLocked(&vigIdx);
			if (ok) {
				break;
			}
		}
	}
	if (!ok || vigIdx >= 4u || vigIdx == fgSlot || fuxiDpuBuf[vigIdx] == nullptr) {
		IOLockUnlock(fuxiPanelLock);
		return false;
	}
	fuxiDpuGpuLeaseMask &= ~(1u << fgSlot);
	fuxiDpuGpuLeaseGen[fgSlot] = 0u;
	fuxiDpuSlotStride[fgSlot] = kFuxiDpuDirectStride;
	fuxiDpuCpuWriteMask |= (1u << fgSlot);
	if (fgSid != 0u) {
		fuxiDpuDualFgSlot = fgSlot;
		fuxiDpuDualFgSid = fgSid;
		fuxiDpuDualFgGen = fgGen;
		hakios_r925_dpu_last_fg_record(&fuxiDpuLastHkdpFg, fgSlot, fgSid, fgGen);
		hakios_r929_dpu_slot_table_record(&fuxiDpuSlotHkdpMeta, fgSlot, fgSid, fgGen);
	} else {
		fuxiDpuClearDualFgLocked();
	}
	if (needWriteBg) {
		fuxiDpuInvalidateLastHkdpFgSlotLocked(vigIdx);
		fuxiDpuSlotStride[vigIdx] = kFuxiDpuDirectStride;
		fuxiDpuCpuWriteMask |= (1u << vigIdx);
	}
	fuxiDpuInFlight++;
	IOLockUnlock(fuxiPanelLock);
	*outVigIdx = vigIdx;
	*outVigBuf = needWriteBg ? fuxiDpuBuf[vigIdx] : nullptr;
	return true;
}

/* r880 闭环② (#1498): 双管道活体 HKDP 前景槽原地零拷贝复用 (fg=0 us)：
 * 当视频底图更新 (needWriteBg=true) 而前景 UI 未重绘（同一已消费 HKDP 槽仍在 DMA0 front/pending）时，
 * 锁定 fgSlot 严防被 GPU 借走覆写，另挑空闲 vigIdx 写新视频帧并原子双管道翻页，彻底根治 fallbacks=108 与 UI 闪灭。 */
static bool __attribute__((noinline)) HAKIOS_R929_NOFP
fuxiDpuBeginDualFrameReuseFg(bool needWriteBg, uint32_t fgSlot, uint32_t fgGen, uint32_t fgSid,
    uint32_t *outVigIdx, uint8_t **outVigBuf)
{
	if (fgSlot >= 4u || fgGen == 0u || fgSid == 0u || !fuxiDpuDualActive() || fuxiPanelLock == nullptr) {
		return false;
	}
	IOLockLock(fuxiPanelLock);
	const bool hwMapped = (fuxiDpuCtl0Map != nullptr && fuxiDpuVig0Map != nullptr &&
	    fuxiDpuDma0Map != nullptr && fuxiDpuLm0Map != nullptr && fuxiDpuBuf[fgSlot] != nullptr);
	if (!hakios_r929_dpu_can_reuse_fg_slot(
	        gFuxiDpuR929Slot4 != 0u,
	        fuxiDpuFlipMode, fuxiDpuStopping, fuxiDpuDualReady,
	        __atomic_load_n(&fuxiPanel120Active, __ATOMIC_ACQUIRE), hwMapped,
	        fuxiDpuDualOn, fuxiDpuDualFgSlot, fuxiDpuDualFgGen, fuxiDpuDualFgSid,
	        fuxiDpuDmaFrontIdx, fuxiDpuDmaPendingIdx,
	        fuxiDpuScanIdx, fuxiDpuFrontIdx, fuxiDpuHoldIdx, fuxiDpuPendingIdx,
	        fuxiDpuGpuLeaseMask, fuxiDpuCpuWriteMask, true,
	        &fuxiDpuSlotHkdpMeta, fgSlot, fgGen, fgSid)) {
		IOLockUnlock(fuxiPanelLock);
		return false;
	}
	/* 先占住 fgSlot 阻止放锁等 VIG0 槽期间被 GPU direct_lease 借走覆写（flipper 线程只读 DMA0 不受 CpuWriteMask 阻塞） */
	fuxiDpuCpuWriteMask |= (1u << fgSlot);
	fuxiDpuReapExpiredLeasesLocked();
	auto pickVigLocked = [&](uint32_t *vOut) -> bool {
		fuxiDpuSyncHardwareLocked();
		if (!needWriteBg) {
			if (fuxiDpuDualBgSlot >= 4u || fuxiDpuDualBgSlot == fgSlot || fuxiDpuBuf[fuxiDpuDualBgSlot] == nullptr) {
				return false;
			}
			*vOut = fuxiDpuDualBgSlot;
			return true;
		}
		const uint32_t vBase = (fuxiDpuDualBgSlot < 4u) ? ((fuxiDpuDualBgSlot + 1u) & 3u) : 0u;
		uint32_t vigBusy = (1u << fgSlot);
		for (uint32_t s = 0u; s < 4u; s++) {
			if (fuxiDpuBuf[s] == nullptr || fuxiDpuSlotBusyLocked(s)) {
				vigBusy |= (1u << s);
			}
		}
		const uint32_t pickedVig = hakios_r929_dpu_pick_free_prefer_preserve_mask(
		    vBase, 4u, vigBusy, fuxiDpuFgPreserveMaskLocked());
		if (pickedVig < 4u) {
			if (gFuxiDpuR940K51 != 0u) {
				fuxiDpuInvalidateLastHkdpFgSlotLocked(pickedVig);
			}
			*vOut = pickedVig;
			return true;
		}
		if (fuxiDpuPendingIdx < 4u && fuxiDpuPendingIdx != fgSlot &&
		    !fuxiDpuSlotBusyNoPendingLocked(fuxiDpuPendingIdx)) {
			*vOut = fuxiDpuPendingIdx;
			fuxiDpuClearPendingForRecycleLocked(fuxiDpuPendingIdx);
			return true;
		}
		return false;
	};
	uint32_t vigIdx = 0xffffffffu;
	bool ok = pickVigLocked(&vigIdx);
	if (!ok && needWriteBg) {
		uint64_t waitCap = 0;
		nanoseconds_to_absolutetime(9000ULL * NSEC_PER_USEC, &waitCap);
		const uint64_t endDeadline = mach_absolute_time() + waitCap;
		for (unsigned tries = 0; tries < 60u && (gFuxiDpuK32 == 0u || mach_absolute_time() < endDeadline); tries++) {
			if (gFuxiDpuK32 != 0u) {
				fuxiDpuWaitSlotReleaseLocked(endDeadline);
			} else {
				IOLockUnlock(fuxiPanelLock);
				delay_for_interval(150, NSEC_PER_USEC);
				IOLockLock(fuxiPanelLock);
			}
			const bool hwMappedNow = (fuxiDpuCtl0Map != nullptr && fuxiDpuVig0Map != nullptr &&
			    fuxiDpuDma0Map != nullptr && fuxiDpuLm0Map != nullptr && fuxiDpuBuf[fgSlot] != nullptr);
			if (!hakios_r929_dpu_can_reuse_fg_slot(
			        gFuxiDpuR929Slot4 != 0u,
			        fuxiDpuFlipMode, fuxiDpuStopping, fuxiDpuDualReady,
			        __atomic_load_n(&fuxiPanel120Active, __ATOMIC_ACQUIRE), hwMappedNow,
			        fuxiDpuDualOn, fuxiDpuDualFgSlot, fuxiDpuDualFgGen, fuxiDpuDualFgSid,
			        fuxiDpuDmaFrontIdx, fuxiDpuDmaPendingIdx,
			        fuxiDpuScanIdx, fuxiDpuFrontIdx, fuxiDpuHoldIdx, fuxiDpuPendingIdx,
			        fuxiDpuGpuLeaseMask, fuxiDpuCpuWriteMask, false,
			        &fuxiDpuSlotHkdpMeta, fgSlot, fgGen, fgSid)) {
				fuxiDpuCpuWriteMask &= ~(1u << fgSlot);
				IOLockUnlock(fuxiPanelLock);
				return false;
			}
			ok = pickVigLocked(&vigIdx);
			if (ok) {
				break;
			}
		}
	}
	if (!ok || vigIdx >= 4u || vigIdx == fgSlot || fuxiDpuBuf[vigIdx] == nullptr) {
		fuxiDpuCpuWriteMask &= ~(1u << fgSlot);
		IOLockUnlock(fuxiPanelLock);
		return false;
	}
	fuxiDpuSlotStride[fgSlot] = kFuxiDpuDirectStride;
	/* 若 pickVigLocked 回收了旧 pending 导致 fuxiDpuDualFgSlot 被清，此处在锁内重新锚定当前受 CpuWriteMask 保护的 fgSlot */
	fuxiDpuDualFgSlot = fgSlot;
	fuxiDpuDualFgSid = fgSid;
	fuxiDpuDualFgGen = fgGen;
	hakios_r925_dpu_last_fg_record(&fuxiDpuLastHkdpFg, fgSlot, fgSid, fgGen);
	hakios_r929_dpu_slot_table_record(&fuxiDpuSlotHkdpMeta, fgSlot, fgSid, fgGen);
	if (needWriteBg) {
		fuxiDpuInvalidateLastHkdpFgSlotLocked(vigIdx);
		fuxiDpuSlotStride[vigIdx] = kFuxiDpuDirectStride;
		fuxiDpuCpuWriteMask |= (1u << vigIdx);
	}
	fuxiDpuInFlight++;
	IOLockUnlock(fuxiPanelLock);
	*outVigIdx = vigIdx;
	*outVigBuf = needWriteBg ? fuxiDpuBuf[vigIdx] : nullptr;
	return true;
}

/* r880 闭环③: 供 composeMultiLayerToNative 在双管道切出首帧安全锁定并读取活体 DMA0 前景槽（不消费/不释放租约、防关机 UAF） */
static bool __attribute__((noinline)) HAKIOS_R929_NOFP
fuxiDpuAcquireDualFgReadLock(uint32_t fgSlot, uint32_t fgGen, uint32_t fgSid, const uint8_t **outBuf)
{
	if (fgSlot >= 4u || fgGen == 0u || fgSid == 0u || outBuf == nullptr || fuxiPanelLock == nullptr) {
		return false;
	}
	IOLockLock(fuxiPanelLock);
	const bool panel120 = __atomic_load_n(&fuxiPanel120Active, __ATOMIC_ACQUIRE);
	const bool canLock = hakios_r929_dpu_can_acquire_fg_read_lock_slot4(
	    gFuxiDpuR929Slot4 != 0u,
	    fuxiDpuFlipMode, fuxiDpuStopping, fuxiDpuDualReady, panel120,
	    fuxiDpuBuf[fgSlot] != nullptr,
	    fuxiDpuDualOn, fuxiDpuDualFgSlot, fuxiDpuDualFgGen, fuxiDpuDualFgSid,
	    fuxiDpuDmaFrontIdx, fuxiDpuDmaPendingIdx,
	    (fuxiDpuGpuLeaseMask | fuxiDpuCpuWriteMask),
	    fuxiDpuLastHkdpFg.slot, fuxiDpuLastHkdpFg.gen, fuxiDpuLastHkdpFg.sid,
	    &fuxiDpuSlotHkdpMeta, fgSlot, fgGen, fgSid);
	if (!canLock) {
		IOLockUnlock(fuxiPanelLock);
		return false;
	}
	if (!fuxiDpuDualOn || fgSlot != fuxiDpuDualFgSlot) {
		__atomic_fetch_add(&fuxiDpuLastFgHits, 1ULL, __ATOMIC_RELAXED);
	}
	fuxiDpuCpuWriteMask |= (1u << fgSlot);
	fuxiDpuInFlight++;
	*outBuf = fuxiDpuBuf[fgSlot];
	IOLockUnlock(fuxiPanelLock);
	return true;
}

static void
fuxiDpuReleaseDualFgReadLock(uint32_t fgSlot)
{
	if (fgSlot >= 4u || fuxiPanelLock == nullptr) {
		return;
	}
	IOLockLock(fuxiPanelLock);
	fuxiDpuCpuWriteMask &= ~(1u << fgSlot);
	if (fuxiDpuInFlight > 0u) {
		fuxiDpuInFlight--;
	}
	IOLockUnlock(fuxiPanelLock);
}

/* r943 K52-B: 锁内精确校验 DMA0 当前是否正在显示/挂起同一个 (fgSlot, fgGen, fgSid) */
static bool __attribute__((noinline)) HAKIOS_R943_K52_NOFP
fuxiDpuIsExactDualFgShowing(uint32_t fgSlot, uint32_t fgGen, uint32_t fgSid)
{
	if (fuxiPanelLock == nullptr) {
		return false;
	}
	IOLockLock(fuxiPanelLock);
	const bool ok = hakios_r943_k52_can_skip_dual_fg_same(
	    gFuxiDpuR943K52 != 0u, fuxiDpuDualOn,
	    fuxiDpuDualFgSlot, fuxiDpuDualFgGen, fuxiDpuDualFgSid,
	    fuxiDpuDmaFrontIdx, fuxiDpuDmaPendingIdx,
	    fgSlot, fgGen, fgSid);
	IOLockUnlock(fuxiPanelLock);
	return ok;
}

/* r943 K52-D: 按同 fgSid 在 4 槽与 live DMA0 中安全锁定最近一代完好物理 FG 槽 */
static bool __attribute__((noinline)) HAKIOS_R943_K52_NOFP
fuxiDpuAcquireDualFgReadLockBySid(uint32_t fgSid, uint32_t *outSlot, uint32_t *outGen, const uint8_t **outBuf)
{
	if (gFuxiDpuR943K52 == 0u || fgSid == 0u || outSlot == nullptr || outGen == nullptr || outBuf == nullptr || fuxiPanelLock == nullptr) {
		return false;
	}
	IOLockLock(fuxiPanelLock);
	const bool panel120 = __atomic_load_n(&fuxiPanel120Active, __ATOMIC_ACQUIRE);
	uint32_t bufMask = 0u;
	uint32_t slotSids[4];
	uint32_t slotGens[4];
	for (uint32_t s = 0u; s < 4u; s++) {
		if (fuxiDpuBuf[s] != nullptr) {
			bufMask |= (1u << s);
		}
		slotSids[s] = fuxiDpuSlotHkdpMeta.slots[s].sid;
		slotGens[s] = fuxiDpuSlotHkdpMeta.slots[s].gen;
	}
	uint32_t bestGen = 0u;
	const uint32_t slot = hakios_r943_k52_find_best_live_fg_slot_by_sid(
	    true, fuxiDpuFlipMode, fuxiDpuStopping, fuxiDpuDualReady, panel120,
	    (fuxiDpuGpuLeaseMask | fuxiDpuCpuWriteMask), bufMask,
	    fuxiDpuDualFgSlot, fuxiDpuDualFgSid, fuxiDpuDualFgGen,
	    slotSids, slotGens, fgSid, &bestGen);
	if (slot >= 4u || bestGen == 0u || fuxiDpuBuf[slot] == nullptr) {
		IOLockUnlock(fuxiPanelLock);
		return false;
	}
	fuxiDpuCpuWriteMask |= (1u << slot);
	fuxiDpuInFlight++;
	*outSlot = slot;
	*outGen = bestGen;
	*outBuf = fuxiDpuBuf[slot];
	IOLockUnlock(fuxiPanelLock);
	return true;
}

/* r955 K59-F: 精确 (fgSlot, fgGen) 复用失配时，按同 fgSid 从 4 槽零拷贝复挂 DMA0（0 us，保 120Hz 双管道） */
static bool __attribute__((noinline)) HAKIOS_R955_K59_NOFP
fuxiDpuBeginDualFrameReuseFgBySid(bool needWriteBg, uint32_t fgSid,
    uint32_t *outVigIdx, uint8_t **outVigBuf, uint32_t *outDmaIdx, uint32_t *outFgGen)
{
	if (gFuxiDpuR955K59 == 0u || fgSid == 0u || outVigIdx == nullptr || outVigBuf == nullptr ||
	    outDmaIdx == nullptr || outFgGen == nullptr || !fuxiDpuDualActive() || fuxiPanelLock == nullptr) {
		return false;
	}
	uint32_t pickedSlot = 0xffffffffu;
	uint32_t pickedGen = 0u;
	IOLockLock(fuxiPanelLock);
	const bool panel120 = __atomic_load_n(&fuxiPanel120Active, __ATOMIC_ACQUIRE);
	uint32_t bufMask = 0u;
	uint32_t slotSids[4];
	uint32_t slotGens[4];
	for (uint32_t s = 0u; s < 4u; s++) {
		if (fuxiDpuBuf[s] != nullptr) {
			bufMask |= (1u << s);
		}
		slotSids[s] = fuxiDpuSlotHkdpMeta.slots[s].sid;
		slotGens[s] = fuxiDpuSlotHkdpMeta.slots[s].gen;
	}
	pickedSlot = hakios_r955_k59_pick_reuse_fg_slot_by_sid(
	    true, fuxiDpuFlipMode, fuxiDpuStopping, fuxiDpuDualReady, panel120,
	    bufMask, (fuxiDpuGpuLeaseMask | fuxiDpuCpuWriteMask),
	    fuxiDpuScanIdx, fuxiDpuFrontIdx, fuxiDpuHoldIdx, fuxiDpuPendingIdx,
	    fuxiDpuDualFgSlot, fuxiDpuDualFgSid, fuxiDpuDualFgGen,
	    slotSids, slotGens, fgSid, &pickedGen);
	IOLockUnlock(fuxiPanelLock);
	if (pickedSlot >= 4u || pickedGen == 0u) {
		return false;
	}
	if (!fuxiDpuBeginDualFrameReuseFg(needWriteBg, pickedSlot, pickedGen, fgSid, outVigIdx, outVigBuf)) {
		return false;
	}
	*outDmaIdx = pickedSlot;
	*outFgGen = pickedGen;
	return true;
}

static void HAKIOS_K57_IO_NOFP __attribute__((noinline))
fuxiLitAutoResumeLocked(const char *reason __unused)
{
	gFuxiLitIdleGen++;
	if (!__atomic_load_n(&fuxiLitAutoPaused, __ATOMIC_ACQUIRE)) {
		return;
	}
	if (fuxiPanelIntfMap != nullptr && !__atomic_load_n(&fuxiPanelHwSleeping, __ATOMIC_ACQUIRE)) {
		auto intf = reinterpret_cast<volatile uint32_t *>(fuxiPanelIntfMap->getVirtualAddress() + 0x2000);
		intf[kIntfAutoRefresh / 4] = hakios_k57_lit_auto_resume_val(fuxiLitSavedAuto);
		panelRegisterBarrier();
	}
	__atomic_store_n(&fuxiLitAutoPaused, false, __ATOMIC_RELEASE);
	gFuxiLitAutoResumes++;
}

static void HAKIOS_K57_IO_NOFP __attribute__((noinline))
fuxiLitIdleArmLocked(void)
{
	gFuxiLitIdleGen++;
	if (gFuxiWb1Enable == 0u || gFuxiLitAutoGateEnable == 0u || fuxiLitIdleCall == nullptr ||
	    fuxiLitIdleTimerArmed || fuxiDpuStopping || hakios_fb_panel_is_dark() != 0 ||
	    __atomic_load_n(&fuxiPanelHwSleeping, __ATOMIC_ACQUIRE)) {
		return;
	}
	gFuxiLitExpectedTouchSeq = __atomic_load_n(&gFuxiLitTouchSeq, __ATOMIC_ACQUIRE);
	fuxiLitIdleTimerArmed = true;
	uint64_t idleDelay = 0;
	nanoseconds_to_absolutetime((uint64_t)HAKIOS_K57_LIT_IDLE_DEBOUNCE_MS * NSEC_PER_MSEC, &idleDelay);
	thread_call_enter1_delayed(fuxiLitIdleCall, (thread_call_param_t)(uintptr_t)gFuxiLitIdleGen,
	    mach_absolute_time() + idleDelay);
}

static void HAKIOS_K57_IO_NOFP __attribute__((noinline))
fuxiLitIdleCallback(thread_call_param_t param0 __unused, thread_call_param_t param1)
{
	if (fuxiPanelLock == nullptr) {
		return;
	}
	const uint32_t expectedGen = (uint32_t)(uintptr_t)param1;
	IOLockLock(fuxiPanelLock);
	fuxiLitIdleTimerArmed = false;
	const bool isDark = (hakios_fb_panel_is_dark() != 0);
	const bool hwAsleep = __atomic_load_n(&fuxiPanelHwSleeping, __ATOMIC_ACQUIRE);
	const bool active = __atomic_load_n(&fuxiPanel120Active, __ATOMIC_ACQUIRE);
	const bool paused = __atomic_load_n(&fuxiLitAutoPaused, __ATOMIC_ACQUIRE);
	if (gFuxiWb1Enable == 0u || gFuxiLitAutoGateEnable == 0u || isDark || hwAsleep ||
	    fuxiDpuStopping || !active || paused || fuxiPanelIntfMap == nullptr || fuxiPanelDsiMap == nullptr) {
		IOLockUnlock(fuxiPanelLock);
		return;
	}
	const uint32_t curTouchSeq = __atomic_load_n(&gFuxiLitTouchSeq, __ATOMIC_ACQUIRE);
	const bool genMatch = (gFuxiLitIdleGen == expectedGen);
	const bool touchMatch = (curTouchSeq == gFuxiLitExpectedTouchSeq);
	const bool flushBusy = (fuxiDpuFlipMode != 0u && fuxiDpuCtl0Map != nullptr) &&
	    ((fuxiDpuCtl0Regs()[0x18u / 4u] & kFuxiDpuFlushBusyMask) != 0u);
	const bool hasPending = (fuxiDpuPendingIdx != 0xffffffffu);
	if (!hakios_k57_lit_auto_can_pause(gFuxiWb1Enable, gFuxiLitAutoGateEnable, isDark, hwAsleep,
	    fuxiDpuStopping, active, paused, flushBusy, hasPending, genMatch, touchMatch)) {
		/* Activity occurred within the 1500ms window: reschedule one clean 1500ms check */
		fuxiLitIdleArmLocked();
		IOLockUnlock(fuxiPanelLock);
		return;
	}
	auto intf = reinterpret_cast<volatile uint32_t *>(fuxiPanelIntfMap->getVirtualAddress() + 0x2000);
	auto dsi = reinterpret_cast<volatile uint32_t *>(fuxiPanelDsiMap->getVirtualAddress());
	const uint32_t origAuto = intf[kIntfAutoRefresh / 4];
	if ((origAuto & HAKIOS_K57_INTF_AUTO_REFRESH_EN) == 0u) {
		IOLockUnlock(fuxiPanelLock);
		return;
	}
	fuxiLitSavedAuto = origAuto;
	/* Pause ONLY kIntfAutoRefresh bit 31; NEVER touch kIntfTearEnable, DCS 0x28, backlight, or DISPCC */
	intf[kIntfAutoRefresh / 4] = hakios_k57_lit_auto_pause_val(origAuto);
	panelRegisterBarrier();
	for (unsigned i = 0; i < 50u && (dsi[kFuxiDsiStatus / 4] & 0x1fu); ++i) {
		IODelay(100);
	}
	__atomic_store_n(&fuxiLitAutoPaused, true, __ATOMIC_RELEASE);
	gFuxiLitAutoPauses++;
	const uint32_t curAuto = intf[kIntfAutoRefresh / 4];
	const uint64_t pauses = gFuxiLitAutoPauses, resumes = gFuxiLitAutoResumes;
	IOLockUnlock(fuxiPanelLock);
	if (pauses <= 8ull) {
		IOLog("MiniIOMobileFramebuffer: r954-k57 lit-autorefresh paused (auto=%#x pauses=%llu resumes=%llu)\n",
		    curAuto, pauses, resumes);
	}
}

extern "C" void hakios_fuxi_panel_note_touch_activity(void);
extern "C" void HAKIOS_K57_IO_NOFP __attribute__((noinline))
hakios_fuxi_panel_note_touch_activity(void)
{
	__atomic_add_fetch(&gFuxiLitTouchSeq, 1u, __ATOMIC_RELEASE);
	if (!__atomic_load_n(&fuxiLitAutoPaused, __ATOMIC_ACQUIRE)) {
		return;
	}
	if (ml_get_interrupts_enabled() && fuxiPanelLock != nullptr) {
		IOLockLock(fuxiPanelLock);
		fuxiLitAutoResumeLocked("touch");
		fuxiLitIdleArmLocked();
		IOLockUnlock(fuxiPanelLock);
	}
}

static void HAKIOS_K57_IO_NOFP __attribute__((noinline))
fuxiDispClkGateEnterLocked(volatile uint32_t *dsi, uint32_t *outCbcrMask, uint32_t *outOffMask,
    uint32_t *outHfAxi, uint32_t *outPhyOff,
    uint32_t *outClkBefore, uint32_t *outClkAfter, uint32_t *outLaneBefore, uint32_t *outLaneAfter)
{
	*outCbcrMask = 0u; *outOffMask = 0u; *outHfAxi = 0u; *outPhyOff = 0u;
	*outClkBefore = 0u; *outClkAfter = 0u;
	*outLaneBefore = 0u; *outLaneAfter = 0u;
	if (fuxiDispClkGated || dsi == nullptr) {
		return;
	}
	/* Wait briefly for DSI0 FIFO/DMA engine idle before gating clocks */
	for (unsigned i = 0; i < 50u && (dsi[kFuxiDsiStatus / 4] & 0x1fu); ++i) {
		IODelay(100);
	}
	/* SM8550 DSI v2.7.0 uses +4 shift: LANE_CTRL=0x0ac, CLK_CTRL=0x11c */
	const uint32_t origLane = dsi[HAKIOS_K57_DSI_LANE_CTRL_OFF / 4u];
	const uint32_t origClk = dsi[HAKIOS_K57_DSI_CLK_CTRL_OFF / 4u];
	fuxiDispSavedLaneCtrl = origLane;
	fuxiDispSavedClkCtrl = origClk;
	const uint32_t newLane = hakios_k57_dsi_lane_ctrl_sleep(origLane);
	const uint32_t newClk = hakios_k57_dsi_clk_ctrl_sleep(origClk);
	if (newLane != origLane) {
		dsi[HAKIOS_K57_DSI_LANE_CTRL_OFF / 4u] = newLane;
	}
	if (newClk != origClk) {
		dsi[HAKIOS_K57_DSI_CLK_CTRL_OFF / 4u] = newClk;
	}
	panelRegisterBarrier();
	IODelay(20);
	*outLaneBefore = origLane; *outLaneAfter = dsi[HAKIOS_K57_DSI_LANE_CTRL_OFF / 4u];
	*outClkBefore = origClk; *outClkAfter = dsi[HAKIOS_K57_DSI_CLK_CTRL_OFF / 4u];
	uint32_t gatedMask = 0u, offMask = 0u;
	fuxiDispHfAxiGated = false;
	if (fuxiPanelGccDispMap != nullptr && fuxiPanelDispccMap != nullptr) {
		auto gccDisp = reinterpret_cast<volatile uint32_t *>(fuxiPanelGccDispMap->getVirtualAddress());
		auto dispcc = reinterpret_cast<volatile uint32_t *>(fuxiPanelDispccMap->getVirtualAddress());
		const uint32_t gccAhb = gccDisp[HAKIOS_K57_GCC_DISP_AHB_OFF / 4u];
		if ((gccAhb & HAKIOS_K57_CBCR_ENABLE) != 0u) {
			const uint32_t gdscr = dispcc[HAKIOS_K57_DISPCC_MDSS_GDSC_OFF / 4u];
			const uint32_t mdssAhb = dispcc[HAKIOS_K57_DISPCC_MDSS_AHB_OFF / 4u];
			if ((gdscr & HAKIOS_K57_GDSC_PWR_ON) != 0u && (mdssAhb & HAKIOS_K57_CBCR_ENABLE) != 0u) {
				for (unsigned i = 0; i < HAKIOS_K57_DISPCC_CBCR_COUNT; ++i) {
					const uint32_t off = kFuxiDispCbcrOffs[i];
					const uint32_t v = dispcc[off / 4u];
					fuxiDispSavedCbcr[i] = v;
					if (hakios_k57_disp_cbcr_can_gate(v)) {
						dispcc[off / 4u] = hakios_k57_disp_cbcr_disable(v);
						panelRegisterBarrier();
						gatedMask |= (1u << i);
						for (unsigned p = 0; p < 20u; ++p) {
							if ((dispcc[off / 4u] & HAKIOS_K57_CBCR_CLK_OFF) != 0u) {
								offMask |= (1u << i);
								break;
							}
							IODelay(10);
						}
					}
				}
				/* Gate GCC_DISP_HF_AXI_CLK (0x12700c) after MDP clock is halted (keeps GCC_DISP_AHB_CLK ON) */
				const uint32_t hfAxi = gccDisp[HAKIOS_K57_GCC_DISP_HF_AXI_OFF / 4u];
				fuxiDispSavedHfAxi = hfAxi;
				if (hakios_k57_disp_cbcr_can_gate(hfAxi)) {
					gccDisp[HAKIOS_K57_GCC_DISP_HF_AXI_OFF / 4u] = hakios_k57_disp_cbcr_disable(hfAxi);
					panelRegisterBarrier();
					fuxiDispHfAxiGated = true;
					*outHfAxi = 1u;
				}
			}
		}
	}
	/* v6: Shut down SM8550 DSI0 4nm PHY TX analog lanes + PLL (0xae95000/0xae95500) AFTER DISPCC gate */
	fuxiDsiPhyAsleep = false;
	if ((offMask & 0x3u) == 0x3u) {
		auto phy = reinterpret_cast<volatile uint32_t *>(reinterpret_cast<uintptr_t>(dsi) + HAKIOS_K57_DSI_PHY_CMN_BASE_OFF);
		auto pll = reinterpret_cast<volatile uint32_t *>(reinterpret_cast<uintptr_t>(dsi) + HAKIOS_K57_DSI_PHY_PLL_BASE_OFF);
		const uint32_t pllCntrl = phy[HAKIOS_K57_PHY_CMN_PLL_CNTRL_OFF / 4u];
		const uint32_t pllStat1 = pll[HAKIOS_K57_PHY_PLL_STATUS1_OFF / 4u];
		const uint32_t ctrl0 = phy[HAKIOS_K57_PHY_CMN_CTRL_0_OFF / 4u];
		if (hakios_k57_dsi_phy_can_sleep(gFuxiDsiPhySleepEnable, fuxiDsiPhySleepDisarmed, pllCntrl, pllStat1, ctrl0)) {
			fuxiPhySavedClkCfg1 = phy[HAKIOS_K57_PHY_CMN_CLK_CFG1_OFF / 4u];
			fuxiPhySavedRbuf = phy[HAKIOS_K57_PHY_CMN_RBUF_CTRL_OFF / 4u];
			fuxiPhySavedCtrl0 = ctrl0;
			fuxiPhySavedPllCntrl = pllCntrl;
			fuxiPhySavedLaneCtrl1 = phy[HAKIOS_K57_PHY_CMN_LANE_CTRL1_OFF / 4u];
			fuxiPhySavedSpare10 = phy[HAKIOS_K57_PHY_CMN_SPARE10_OFF / 4u];
			fuxiPhySavedSysMuxes = pll[HAKIOS_K57_PHY_PLL_SYS_MUXES_OFF / 4u];
			/* Exact Linux dsi_phy_7nm.c unprepare + analog TX/REFGEN shutdown (retains DIGTOP_PWRDN_B!) */
			phy[HAKIOS_K57_PHY_CMN_LANE_CTRL1_OFF / 4u] = hakios_k57_dsi_phy_lane_ctrl1_sleep(fuxiPhySavedLaneCtrl1);
			phy[HAKIOS_K57_PHY_CMN_CLK_CFG1_OFF / 4u] = hakios_k57_dsi_phy_clk_cfg1_sleep(fuxiPhySavedClkCfg1);
			panelRegisterBarrier();
			phy[HAKIOS_K57_PHY_CMN_PLL_CNTRL_OFF / 4u] = 0u;
			phy[HAKIOS_K57_PHY_CMN_RBUF_CTRL_OFF / 4u] = 0u;
			pll[HAKIOS_K57_PHY_PLL_SYS_MUXES_OFF / 4u] = 0u;
			phy[HAKIOS_K57_PHY_CMN_CTRL_0_OFF / 4u] = hakios_k57_dsi_phy_ctrl0_sleep(ctrl0);
			phy[HAKIOS_K57_PHY_CMN_SPARE10_OFF / 4u] = 0u;
			panelRegisterBarrier();
			IODelay(5);
			fuxiDsiPhyAsleep = true;
			*outPhyOff = 1u;
		}
	}
	fuxiDispGatedCbcrMask = gatedMask;
	fuxiDispClkGated = true;
	__atomic_store_n(&fuxiDispClkGatedAtomic, 1u, __ATOMIC_RELEASE);
	*outCbcrMask = gatedMask;
	*outOffMask = offMask;
}

static uint32_t HAKIOS_K57_IO_NOFP __attribute__((noinline))
fuxiDispClkGateExitLocked(volatile uint32_t *dsi, bool *outPhyLockOk)
{
	if (outPhyLockOk != nullptr) {
		*outPhyLockOk = true;
	}
	if (!fuxiDispClkGated) {
		return 0u;
	}
	uint32_t errMask = 0u;
	/* 1. Restore DSI0 4nm PHY TX + bounded 3-attempt PLL lock & post-CLK_CFG1 verify (opt-in fuxi_dsi_phy_sleep=1) */
	if (fuxiDsiPhyAsleep && dsi != nullptr) {
		auto phy = reinterpret_cast<volatile uint32_t *>(reinterpret_cast<uintptr_t>(dsi) + HAKIOS_K57_DSI_PHY_CMN_BASE_OFF);
		auto pll = reinterpret_cast<volatile uint32_t *>(reinterpret_cast<uintptr_t>(dsi) + HAKIOS_K57_DSI_PHY_PLL_BASE_OFF);
		const bool phyRetry = (gFuxiK64PhyRetryEnable != 0u);
		const uint32_t settleUs = hakios_k64_phy_settle_us(phyRetry);
		const uint32_t maxAtt = hakios_k64_phy_pll_max_attempts(phyRetry);
		const uint32_t pollIters = hakios_k64_phy_pll_poll_iters(phyRetry);
		phy[HAKIOS_K57_PHY_CMN_SPARE10_OFF / 4u] = fuxiPhySavedSpare10;
		panelRegisterBarrier();
		IODelay(settleUs);
		phy[HAKIOS_K57_PHY_CMN_CTRL_0_OFF / 4u] = fuxiPhySavedCtrl0;
		pll[HAKIOS_K57_PHY_PLL_SYS_MUXES_OFF / 4u] = fuxiPhySavedSysMuxes;
		panelRegisterBarrier();
		IODelay(settleUs);
		bool locked = false;
		for (uint32_t att = 0u; att < maxAtt; ++att) {
			if (att > 0u) {
				gFuxiK64PhyRetries++;
				phy[HAKIOS_K57_PHY_CMN_CLK_CFG1_OFF / 4u] = hakios_k57_dsi_phy_clk_cfg1_sleep(fuxiPhySavedClkCfg1);
				phy[HAKIOS_K57_PHY_CMN_PLL_CNTRL_OFF / 4u] = 0u;
				panelRegisterBarrier();
				IODelay(HAKIOS_K64_PHY_PLL_RETRY_GAP_US);
				phy[HAKIOS_K57_PHY_CMN_SPARE4_OFF / 4u] = 1u;
				panelRegisterBarrier();
				IODelay(5);
				phy[HAKIOS_K57_PHY_CMN_SPARE4_OFF / 4u] = 0u;
				panelRegisterBarrier();
			}
			phy[HAKIOS_K57_PHY_CMN_PLL_CNTRL_OFF / 4u] = fuxiPhySavedPllCntrl | 1u;
			panelRegisterBarrier();
			bool pllOk = false;
			for (uint32_t p = 0u; p < pollIters; ++p) {
				if (hakios_k64_phy_pll_status_locked(pll[HAKIOS_K57_PHY_PLL_STATUS1_OFF / 4u])) {
					pllOk = true;
					break;
				}
				IODelay(100);
			}
			/* PHY digital resync reset before re-enabling global clk */
			phy[HAKIOS_K57_PHY_CMN_SPARE4_OFF / 4u] = 1u;
			panelRegisterBarrier();
			phy[HAKIOS_K57_PHY_CMN_SPARE4_OFF / 4u] = 0u;
			panelRegisterBarrier();
			phy[HAKIOS_K57_PHY_CMN_CLK_CFG1_OFF / 4u] = fuxiPhySavedClkCfg1;
			phy[HAKIOS_K57_PHY_CMN_RBUF_CTRL_OFF / 4u] = fuxiPhySavedRbuf;
			phy[HAKIOS_K57_PHY_CMN_LANE_CTRL1_OFF / 4u] = fuxiPhySavedLaneCtrl1;
			panelRegisterBarrier();
			IODelay(phyRetry ? HAKIOS_K64_PHY_POST_CLK_SETTLE_US : 50u);
			if (pllOk && (!phyRetry || hakios_k64_phy_pll_status_locked(pll[HAKIOS_K57_PHY_PLL_STATUS1_OFF / 4u]))) {
				locked = true;
				break;
			}
		}
		fuxiDsiPhyAsleep = false;
		if (!locked) {
			errMask |= (1u << 16);
			fuxiDsiPhySleepDisarmed = true;
			if (outPhyLockOk != nullptr) {
				*outPhyLockOk = false;
			}
		}
	}
	/* 2. Restore GCC_DISP_HF_AXI_CLK before DISPCC functional branches */
	if (fuxiDispHfAxiGated && fuxiPanelGccDispMap != nullptr) {
		auto gccDisp = reinterpret_cast<volatile uint32_t *>(fuxiPanelGccDispMap->getVirtualAddress());
		gccDisp[HAKIOS_K57_GCC_DISP_HF_AXI_OFF / 4u] = hakios_k57_disp_cbcr_enable(fuxiDispSavedHfAxi);
		panelRegisterBarrier();
		IODelay(10);
		fuxiDispHfAxiGated = false;
	}
	/* 3. Restore DISPCC CBCRs in strict reverse order: MDP -> MDP_LUT -> VSYNC -> ESC0 -> BYTE0_INTF -> BYTE0 -> PCLK0 */
	if (fuxiDispGatedCbcrMask != 0u && fuxiPanelDispccMap != nullptr) {
		auto dispcc = reinterpret_cast<volatile uint32_t *>(fuxiPanelDispccMap->getVirtualAddress());
		for (int i = (int)HAKIOS_K57_DISPCC_CBCR_COUNT - 1; i >= 0; --i) {
			if ((fuxiDispGatedCbcrMask & (1u << (unsigned)i)) == 0u) {
				continue;
			}
			const uint32_t off = kFuxiDispCbcrOffs[i];
			dispcc[off / 4u] = hakios_k57_disp_cbcr_enable(fuxiDispSavedCbcr[i]);
			panelRegisterBarrier();
			bool running = false;
			for (unsigned p = 0; p < 200u; ++p) {
				if ((dispcc[off / 4u] & HAKIOS_K57_CBCR_CLK_OFF) == 0u) {
					running = true;
					break;
				}
				IODelay(10);
			}
			if (!running) {
				errMask |= (1u << (unsigned)i);
			}
		}
	}
	/* 4. Restore DSI0 controller CLK_CTRL (0x11c) & LANE_CTRL (0x0ac) + FIFO reset & idle wait */
	if (dsi != nullptr) {
		dsi[HAKIOS_K57_DSI_CLK_CTRL_OFF / 4u] = fuxiDispSavedClkCtrl;
		dsi[HAKIOS_K57_DSI_LANE_CTRL_OFF / 4u] = fuxiDispSavedLaneCtrl;
		panelRegisterBarrier();
		IODelay(hakios_k64_dsi_wake_settle_us(gFuxiK64PhyRetryEnable != 0u));
		if (gFuxiK64WakeResyncEnable != 0u) {
			dsi[HAKIOS_K64_DSI_FIFO_RESET_OFF / 4u] = 1u;
			panelRegisterBarrier();
			IODelay(2);
			dsi[HAKIOS_K64_DSI_FIFO_RESET_OFF / 4u] = 0u;
			panelRegisterBarrier();
			for (unsigned p = 0u; p < 50u && (dsi[kFuxiDsiStatus / 4u] & 0x1fu); ++p) {
				IODelay(100);
			}
		}
	}
	fuxiDispGatedCbcrMask = 0u;
	fuxiDispClkGated = false;
	__atomic_store_n(&fuxiDispClkGatedAtomic, 0u, __ATOMIC_RELEASE);
	if ((errMask & 0xffffu) != 0u) {
		fuxiDispClkGateDisarmed = true;
	}
	return errMask;
}

static void HAKIOS_K57_IO_NOFP __attribute__((noinline))
fuxiPanelWakeHwLocked(const char *reason)
{
	__atomic_store_n(&fuxiPanelSlpinActive, false, __ATOMIC_RELEASE);
	uint32_t savedAuto = HAKIOS_K57_INTF_AUTO_REFRESH_DFLT;
	bool wasSlpin = false;
	if (!hakios_k57_panel_begin_wake(&gFuxiPanelSleepSm, &savedAuto, &wasSlpin)) {
		if (fuxiDispClkGated && fuxiPanelDsiMap != nullptr) {
			auto dsi = reinterpret_cast<volatile uint32_t *>(fuxiPanelDsiMap->getVirtualAddress());
			(void)fuxiDispClkGateExitLocked(dsi, nullptr);
		}
		fuxiLitAutoResumeLocked(reason);
		__atomic_store_n(&fuxiPanelHwSleeping, false, __ATOMIC_RELEASE);
		return;
	}
	bool ok = false;
	const bool hadClkGate = fuxiDispClkGated;
	const bool hadPhySleep = fuxiDsiPhyAsleep;
	bool phyLockOk = true;
	uint32_t clkErrMask = 0u;
	if (fuxiPanelIntfMap != nullptr && fuxiPanelDsiMap != nullptr) {
		auto intf = reinterpret_cast<volatile uint32_t *>(fuxiPanelIntfMap->getVirtualAddress() + 0x2000);
		auto dsi = reinterpret_cast<volatile uint32_t *>(fuxiPanelDsiMap->getVirtualAddress());
		/* R959-K64C: restore DSI0 PHY/PLL -> GCC_DISP_HF_AXI -> DISPCC -> DSI0 clocks + FIFO reset FIRST */
		clkErrMask = fuxiDispClkGateExitLocked(dsi, &phyLockOk);
		const bool wakeResync = (gFuxiK64WakeResyncEnable != 0u);
		bool slpoutOk = true;
		if (wasSlpin) {
			/* R959-K64D: Enforce MIPI DCS §6.50 / Samsung E6 mandatory tSLPIN >= 120ms before 0x11 SLPOUT */
			const uint64_t slpinAbs = __atomic_load_n(&fuxiPanelSlpinDoneAbs, __ATOMIC_ACQUIRE);
			if (slpinAbs != 0ULL) {
				uint64_t slpinNs = 0ULL, nowNs = 0ULL;
				absolutetime_to_nanoseconds(slpinAbs, &slpinNs);
				absolutetime_to_nanoseconds(mach_absolute_time(), &nowNs);
				const uint32_t waitMs = hakios_k64_tslpin_wait_ms(gFuxiK64PanelGuardEnable != 0u,
				    slpinNs / NSEC_PER_MSEC, nowNs / NSEC_PER_MSEC);
				if (waitMs > 0u) {
					gFuxiK64TslpinWaits++;
					delay_for_interval(waitMs, NSEC_PER_MSEC);
				}
			}
			slpoutOk = fuxiK64SendDcsRetryLocked(intf, dsi, HAKIOS_K57_DCS_SLEEP_OUT_WORD,
			    "dcs slpout_hs", "dcs slpout_lp", 0x11u, true, savedAuto);
			delay_for_interval(HAKIOS_K57_PANEL_SLPOUT_WAIT_MS, NSEC_PER_MSEC);
		}
		/* R959-K64E: In the dark BEFORE 0x29 DISPON, restore 120Hz + DBV + push fresh DPU DSC frames into DDIC GRAM */
		if (hakios_k64_should_prescan_before_dispon(wakeResync, slpoutOk)) {
			if (wasSlpin) {
				(void)sendFuxiPanelRateEx(intf, dsi, 120u, true, savedAuto);
				const uint32_t curDbv = __atomic_load_n(&fuxiPanelDbv, __ATOMIC_ACQUIRE);
				if (curDbv >= kFuxiBrightnessMin) {
					(void)sendFuxiPanelBrightnessEx(intf, dsi, curDbv, true, savedAuto);
				}
			}
			if (fuxiDpuFlipMode != 0u && !fuxiDpuStopping && fuxiDpuVig0Map != nullptr && fuxiDpuCtl0Map != nullptr) {
				uint32_t resyncVig = (fuxiDpuPendingIdx < 4u) ? fuxiDpuPendingIdx : fuxiDpuFrontIdx;
				uint32_t resyncDma = (fuxiDpuPendingIdx < 4u) ? fuxiDpuDmaPendingIdx :
				    (fuxiDpuDualOn ? fuxiDpuDmaFrontIdx : 0xffffffffu);
				if (resyncVig < 4u && fuxiDpuBuf[resyncVig] != nullptr) {
					if (fuxiDpuPendingIdx < 4u) {
						fuxiDpuPendingIdx = 0xffffffffu;
						fuxiDpuDmaPendingIdx = 0xffffffffu;
					}
					fuxiDpuApplyFrameLocked(resyncVig, resyncDma, fuxiDpuFlipMode);
					fuxiDpuFrontIdx = resyncVig;
					fuxiDpuDmaFrontIdx = (resyncDma < 4u && fuxiDpuDualOn) ? resyncDma : 0xffffffffu;
				}
			}
			intf[kIntfAutoRefresh / 4] = savedAuto;
			panelRegisterBarrier();
			if (fuxiDpuFlipMode != 0u && fuxiDpuCtl0Map != nullptr) {
				(void)fuxiDpuWaitFlushClear(fuxiDpuCtl0Regs(), 25000u,
				    fuxiDpuDualOn ? kFuxiDpuFlushBusyMask : kFuxiDpuFlushVig0);
			}
			delay_for_interval(HAKIOS_K64_PRE_DISPON_SCAN_MS, NSEC_PER_MSEC);
		}
		ok = fuxiK64SendDcsRetryLocked(intf, dsi, HAKIOS_K57_DCS_DISPLAY_ON_WORD,
		    "dcs dispon", "dcs dispon_lp", 0x29u, false, savedAuto);
		/* Belt-and-suspenders: never leave DPU INTF_1 AutoRefresh bit 31 cleared after wake */
		if ((intf[kIntfAutoRefresh / 4] & HAKIOS_K57_INTF_AUTO_REFRESH_EN) == 0u) {
			intf[kIntfAutoRefresh / 4] = savedAuto;
			panelRegisterBarrier();
		}
		if (wasSlpin && !wakeResync) {
			(void)sendFuxiPanelRate(intf, dsi, 120u);
			const uint32_t curDbv = __atomic_load_n(&fuxiPanelDbv, __ATOMIC_ACQUIRE);
			if (curDbv >= kFuxiBrightnessMin) {
				(void)sendFuxiPanelBrightness(intf, dsi, curDbv);
			}
		}
	}
	__atomic_store_n(&fuxiPanelHwSleeping, false, __ATOMIC_RELEASE);
	hakios_k57_panel_finish_wake(&gFuxiPanelSleepSm, ok);
	IOLockWakeup(fuxiPanelLock, &fuxiDpuPendingIdx, false);
	IOLog("MiniIOMobileFramebuffer: r954-k57 panel-wake done (by=%s ok=%u slpin=%u clk_ungate=%u phy=%u/%u err=%#x wakes=%llu fail=%llu)\n",
	    reason != nullptr ? reason : "?", (unsigned)ok, (unsigned)wasSlpin,
	    (unsigned)hadClkGate, (unsigned)hadPhySleep, (unsigned)phyLockOk,
	    clkErrMask, gFuxiPanelSleepSm.wake_ok, gFuxiPanelSleepSm.wake_err);
}

static void HAKIOS_K57_IO_NOFP __attribute__((noinline))
fuxiPanelSleepCallback(thread_call_param_t param0 __unused, thread_call_param_t param1)
{
	if (fuxiPanelLock == nullptr) {
		return;
	}
	const uint32_t expectedGen = (uint32_t)(uintptr_t)param1;
	const uint32_t mode = hakios_k57_panel_clamp_mode(gFuxiPanelSleepMode);
	IOLockLock(fuxiPanelLock);
	if (!hakios_k57_panel_can_enter_sleep(&gFuxiPanelSleepSm, mode,
	    hakios_fb_panel_is_dark() != 0, fuxiDpuStopping,
	    __atomic_load_n(&fuxiPanel120Active, __ATOMIC_ACQUIRE), expectedGen) ||
	    fuxiPanelIntfMap == nullptr || fuxiPanelDsiMap == nullptr) {
		IOLockUnlock(fuxiPanelLock);
		return;
	}
	const bool k64Guard = (gFuxiK64PanelGuardEnable != 0u);
	if (k64Guard) {
		gFuxiPanelSleepSm.state = HAKIOS_K64_PANEL_ENTERING_SLEEP;
		__atomic_store_n(&fuxiPanelSleepBusy, 1u, __ATOMIC_RELEASE);
	}
	fuxiPanelBlPendingDbv = 0;
	if (fuxiDpuFlipMode != 0u && fuxiDpuCtl0Map != nullptr) {
		(void)fuxiDpuWaitFlushClear(fuxiDpuCtl0Regs(), 25000u,
		    fuxiDpuDualOn ? kFuxiDpuFlushBusyMask : kFuxiDpuFlushVig0);
	}
	auto intf = reinterpret_cast<volatile uint32_t *>(fuxiPanelIntfMap->getVirtualAddress() + 0x2000);
	auto dsi = reinterpret_cast<volatile uint32_t *>(fuxiPanelDsiMap->getVirtualAddress());
	/* Ensure lit AutoRefresh pause is cleared before reading origAuto for dark sleep */
	fuxiLitAutoResumeLocked("dark_sleep");
	const uint32_t origAuto = intf[kIntfAutoRefresh / 4];
	const uint32_t restoreAuto = (origAuto & HAKIOS_K57_INTF_AUTO_REFRESH_EN)
	    ? origAuto : HAKIOS_K57_INTF_AUTO_REFRESH_DFLT;
	const uint32_t dispOffWord = HAKIOS_K57_DCS_DISPLAY_OFF_WORD;
	const bool offOk = sendFuxiPanelCommandsEx(intf, dsi, &dispOffWord, 1u, "dcs dispoff", 0x28u, false, true, origAuto);
	if (!offOk) {
		intf[kIntfAutoRefresh / 4] = restoreAuto;
		panelRegisterBarrier();
		gFuxiPanelSleepSm.state = HAKIOS_K57_PANEL_AWAKE;
		gFuxiPanelSleepSm.sleep_aborts++;
		__atomic_store_n(&fuxiPanelSleepBusy, 0u, __ATOMIC_RELEASE);
		IOLockUnlock(fuxiPanelLock);
		IOLog("MiniIOMobileFramebuffer: r954-k57 panel-sleep aborted (dcs 0x28 failed)\n");
		return;
	}
	bool slpinSent = false;
	if (mode == HAKIOS_K57_PANEL_SLEEP_SLPIN) {
		delay_for_interval(HAKIOS_K57_PANEL_SLPIN_GAP_MS, NSEC_PER_MSEC);
		if (hakios_k64_sleep_abort_before_slpin(k64Guard, hakios_fb_panel_is_dark() != 0,
		    fuxiDpuStopping, gFuxiPanelSleepSm.gen, expectedGen)) {
			/* R959-K64D: Wake arrived during 20ms DISPOFF->SLPIN gap; restore 0x29+AutoRefresh cleanly without entering SLEEPING */
			(void)fuxiK64SendDcsRetryLocked(intf, dsi, HAKIOS_K57_DCS_DISPLAY_ON_WORD,
			    "dcs dispon_abort", "dcs dispon_abort_lp", 0x29u, false, restoreAuto);
			if ((intf[kIntfAutoRefresh / 4] & HAKIOS_K57_INTF_AUTO_REFRESH_EN) == 0u) {
				intf[kIntfAutoRefresh / 4] = restoreAuto;
				panelRegisterBarrier();
			}
			gFuxiPanelSleepSm.state = HAKIOS_K57_PANEL_AWAKE;
			gFuxiPanelSleepSm.sleep_aborts++;
			gFuxiK64MidSleepAborts++;
			__atomic_store_n(&fuxiPanelSleepBusy, 0u, __ATOMIC_RELEASE);
			IOLockUnlock(fuxiPanelLock);
			IOLog("MiniIOMobileFramebuffer: r959-k64-panel-guard sleep aborted mid-20ms, restored 0x29 cleanly\n");
			return;
		}
		if (hakios_fb_panel_is_dark() != 0 && !fuxiDpuStopping && gFuxiPanelSleepSm.gen == expectedGen) {
			const uint32_t slpInWord = HAKIOS_K57_DCS_SLEEP_IN_WORD;
			slpinSent = sendFuxiPanelCommandsEx(intf, dsi, &slpInWord, 1u, "dcs slpin", 0x10u, false, true, origAuto);
			if (slpinSent) {
				__atomic_store_n(&fuxiPanelSlpinDoneAbs, mach_absolute_time(), __ATOMIC_RELEASE);
			}
		}
	}
	const uint32_t curAuto = intf[kIntfAutoRefresh / 4];
	hakios_k57_panel_mark_sleeping(&gFuxiPanelSleepSm, origAuto, slpinSent);
	/* Publish fuxiPanelHwSleeping BEFORE gating DISPCC clocks so lockless readers skip DPU/INTF */
	__atomic_store_n(&fuxiPanelHwSleeping, true, __ATOMIC_RELEASE);
	uint32_t cbcrMask = 0u, offMask = 0u, hfAxiOff = 0u, phyOff = 0u;
	uint32_t clkB = 0u, clkA = 0u, laneB = 0u, laneA = 0u;
	const bool skipGate = hakios_k64_sleep_skip_clkgate(k64Guard, hakios_fb_panel_is_dark() != 0,
	    fuxiDpuStopping, gFuxiPanelSleepSm.gen, expectedGen);
	if (!skipGate && hakios_k57_disp_clk_should_gate(gFuxiDispClkGateEnable, fuxiDispClkGateDisarmed, slpinSent)) {
		IODelay(50);
		fuxiDispClkGateEnterLocked(dsi, &cbcrMask, &offMask, &hfAxiOff, &phyOff, &clkB, &clkA, &laneB, &laneA);
	}
	__atomic_store_n(&fuxiPanelSlpinActive, slpinSent, __ATOMIC_RELEASE);
	__atomic_store_n(&fuxiPanelSleepBusy, 0u, __ATOMIC_RELEASE);
	IOLockUnlock(fuxiPanelLock);
	IOLog("MiniIOMobileFramebuffer: r954-k57 panel-sleep entered (mode=%u slpin=%u auto=%#x clk_gate=%u(cbcr=%#x off=%#x hf_axi=%u phy=%u dsi=%#x->%#x lane=%#x->%#x) entries=%llu)\n",
	    mode, (unsigned)slpinSent, curAuto, (unsigned)fuxiDispClkGated, cbcrMask, offMask,
	    hfAxiOff, phyOff, clkB, clkA, laneB, laneA, gFuxiPanelSleepSm.sleep_entries);
}

static void
startFuxiPanel120()
{
	char version[128] = "";
	if (gFuxiPanelHz != 120 || !gFuxiPanelBeam ||
	    vinfo.v_width != 1080 || vinfo.v_height != 2400 ||
	    !PE_parse_boot_argn("hakios_kver", version, sizeof(version)) ||
	    strnstr(version, "-sm8550-r", sizeof(version)) == nullptr) {
		return;
	}
	fuxiPanelLock = IOLockAlloc();
	if (!fuxiPanelLock) {
		return;
	}
	if (gRecFlipLock == nullptr) {
		gRecFlipLock = IOLockAlloc();
	}
	fuxiPanelIntfMap = mapPanelRegisters(kFuxiIntf1);
	fuxiPanelDsiMap = mapPanelRegisters(kFuxiDsi0);
	if (fuxiPanelIntfMap && fuxiPanelDsiMap) {
		auto intf = reinterpret_cast<volatile uint32_t *>(fuxiPanelIntfMap->getVirtualAddress() + 0x2000);
		auto dsi = reinterpret_cast<volatile uint32_t *>(fuxiPanelDsiMap->getVirtualAddress());
		if (verifyFuxiCadence(intf, 60, "before")) {
			if (sendFuxiPanelRate(intf, dsi, 120) && verifyFuxiCadence(intf, 120, "after")) {
				const uint32_t initDbv = fuxiMapBrightnessToDbv(kFuxiBrightnessInit);
				sendFuxiPanelBrightness(intf, dsi, initDbv);
				__atomic_store_n(&fuxiPanelBrightness, kFuxiBrightnessInit, __ATOMIC_RELEASE);
				__atomic_store_n(&fuxiPanelDbv, initDbv, __ATOMIC_RELEASE);
				fuxiPanelBlLastTime = mach_absolute_time();
				fuxiPanelBlPendingDbv = 0;
				if (fuxiPanelBlCall == nullptr) {
					fuxiPanelBlCall = thread_call_allocate(fuxiPanelBlFlushCallback, nullptr);
				}
				hakios_k57_panel_sm_init(&gFuxiPanelSleepSm);
				__atomic_store_n(&fuxiPanelHwSleeping, false, __ATOMIC_RELEASE);
				__atomic_store_n(&fuxiPanelSlpinActive, false, __ATOMIC_RELEASE);
				__atomic_store_n(&fuxiLitAutoPaused, false, __ATOMIC_RELEASE);
				fuxiLitIdleTimerArmed = false;
				fuxiDispClkGated = false;
				fuxiDispClkGateDisarmed = false;
				fuxiDispHfAxiGated = false;
				fuxiDsiPhyAsleep = false;
				fuxiDsiPhySleepDisarmed = false;
				fuxiDispGatedCbcrMask = 0u;
				if (fuxiPanelDispccMap == nullptr) {
					fuxiPanelDispccMap = mapPanelRegisters(HAKIOS_K57_DISPCC_WIN_PHYS);
				}
				if (fuxiPanelGccDispMap == nullptr) {
					fuxiPanelGccDispMap = mapPanelRegisters(HAKIOS_K57_GCC_DISP_WIN_PHYS);
				}
				if (fuxiPanelSleepCall == nullptr) {
					fuxiPanelSleepCall = thread_call_allocate(fuxiPanelSleepCallback, nullptr);
				}
				if (fuxiLitIdleCall == nullptr) {
					fuxiLitIdleCall = thread_call_allocate(fuxiLitIdleCallback, nullptr);
				}
				__atomic_store_n(&fuxiPanelSleepBusy, 0u, __ATOMIC_RELEASE);
				__atomic_store_n(&fuxiDispClkGatedAtomic, 0u, __ATOMIC_RELEASE);
				__atomic_store_n(&fuxiPanelSlpinDoneAbs, 0ULL, __ATOMIC_RELEASE);
				IOLog("MiniIOMobileFramebuffer: r954-k57 panel-sleep armed (mode=%u disp_clk_gate=%u phy_sleep=%u lit_gate=%u dispcc=%u gcc=%u debounce_ms=%u)\n",
				    hakios_k57_panel_clamp_mode(gFuxiPanelSleepMode), gFuxiDispClkGateEnable, gFuxiDsiPhySleepEnable,
				    gFuxiLitAutoGateEnable, (unsigned)(fuxiPanelDispccMap != nullptr), (unsigned)(fuxiPanelGccDispMap != nullptr),
				    HAKIOS_K57_PANEL_DARK_DEBOUNCE_MS);
				IOLog("MiniIOMobileFramebuffer: r959-k64-panel-guard armed (phy_sleep=%u phy_retry=%u guard=%u(tslpin=%ums) resync=%u(pre_scan=%ums,dcs_try=%u))\n",
				    gFuxiDsiPhySleepEnable, gFuxiK64PhyRetryEnable, gFuxiK64PanelGuardEnable,
				    (unsigned)HAKIOS_K64_TSLPIN_MIN_MS, gFuxiK64WakeResyncEnable,
				    (unsigned)HAKIOS_K64_PRE_DISPON_SCAN_MS, (unsigned)HAKIOS_K64_DCS_MAX_RETRIES);
				probeFuxiDpuPipes();
				initFuxiDpuDoubleBuffer();
				if (gFuxiScrollTrace) {
					fuxiMisrLock = IOLockAlloc();
					if (gFuxiLinkStatus && fuxiMisrLock) {
						fuxiPanelMdpMap = mapPanelRegisters(kFuxiMdp);
						if (!fuxiPanelMdpMap) {
							IOLog("[DEBUG-fuxi-link] MDP register map unavailable\n");
						}
					}
				}
				__atomic_store_n(&fuxiPanel120Active, true, __ATOMIC_RELEASE);
				if (fuxiDpuFlipMode != 0u && fuxiDpuBufCount >= 3u) {
					thread_t ft = THREAD_NULL;
					IOLockLock(fuxiPanelLock);
					fuxiDpuFlipThreadStop = false;
					fuxiDpuFlipThreadRunning = true;
					IOLockUnlock(fuxiPanelLock);
					if (panel_thread_start(fuxiDpuFlipThreadMain, nullptr, &ft) == KERN_SUCCESS) {
						thread_set_thread_name(ft, "panel dpu flipper");
						thread_deallocate(ft);
					} else {
						IOLockLock(fuxiPanelLock);
						fuxiDpuFlipThreadRunning = false;
						IOLockUnlock(fuxiPanelLock);
					}
				}
				return;
			}
			sendFuxiPanelRate(intf, dsi, 60);
			verifyFuxiCadence(intf, 60, "rollback");
		}
	} else {
		IOLog("[DEBUG-fuxi-panel] 120 Hz register map failed\n");
	}
	OSSafeReleaseNULL(fuxiPanelDsiMap);
	OSSafeReleaseNULL(fuxiPanelIntfMap);
	IOLockFree(fuxiPanelLock);
	fuxiPanelLock = nullptr;
}

extern "C" void
hakios_fuxi_panel_restore(void)
{
	if (!__atomic_exchange_n(&fuxiPanel120Active, false, __ATOMIC_ACQ_REL)) {
		return;
	}
	/*
	 * 先在 fuxiPanelLock 下摘除 fuxiPanelBlCall 并清零待发 DBV，放锁后再 cancel_wait + free，
	 * 彻底消除与并发 fuxiApplyPanelBrightness() 之间的 thread_call_t UAF 及回调持锁死锁窗口。
	 */
	thread_call_t blCall = nullptr;
	thread_call_t sleepCall = nullptr;
	thread_call_t litIdleCall = nullptr;
	if (fuxiPanelLock != nullptr) {
		IOLockLock(fuxiPanelLock);
		blCall = fuxiPanelBlCall;
		fuxiPanelBlCall = nullptr;
		fuxiPanelBlPendingDbv = 0;
		sleepCall = fuxiPanelSleepCall;
		fuxiPanelSleepCall = nullptr;
		litIdleCall = fuxiLitIdleCall;
		fuxiLitIdleCall = nullptr;
		fuxiLitIdleTimerArmed = false;
		IOLockUnlock(fuxiPanelLock);
	} else {
		blCall = fuxiPanelBlCall;
		fuxiPanelBlCall = nullptr;
		fuxiPanelBlPendingDbv = 0;
		sleepCall = fuxiPanelSleepCall;
		fuxiPanelSleepCall = nullptr;
		litIdleCall = fuxiLitIdleCall;
		fuxiLitIdleCall = nullptr;
		fuxiLitIdleTimerArmed = false;
	}
	if (litIdleCall != nullptr) {
		thread_call_cancel_wait(litIdleCall);
		thread_call_free(litIdleCall);
	}
	if (sleepCall != nullptr) {
		thread_call_cancel_wait(sleepCall);
		thread_call_free(sleepCall);
	}
	if (blCall != nullptr) {
		thread_call_cancel_wait(blCall);
		thread_call_free(blCall);
	}
	__atomic_store_n(&fuxiPanelSlpinActive, false, __ATOMIC_RELEASE);
	if (ml_get_interrupts_enabled() && hakios_rpmh_standby_ensure_awake != nullptr) {
		hakios_rpmh_standby_ensure_awake();
	}
	if (fuxiPanelLock != nullptr) {
		IOLockLock(fuxiPanelLock);
		fuxiPanelWakeHwLocked("restore");
		__atomic_store_n(&fuxiDpuStopping, true, __ATOMIC_RELEASE);
		fuxiDpuFlipThreadStop = true;
		fuxiDpuPendingIdx = 0xffffffffu;
		IOLockWakeup(fuxiPanelLock, &fuxiDpuPendingIdx, false);
		IOLockWakeup(fuxiPanelLock, &fuxiDpuFlipThreadStop, false);
		IOLockWakeup(fuxiPanelLock, &fuxiDpuFrontIdx, false);
		AbsoluteTime stopDeadline;
		clock_interval_to_deadline(50, kMillisecondScale, &stopDeadline);
		while (fuxiDpuFlipThreadRunning) {
			if (IOLockSleepDeadline(fuxiPanelLock, &fuxiDpuFlipThreadRunning, stopDeadline, THREAD_UNINT) == THREAD_TIMED_OUT &&
			    fuxiDpuFlipThreadRunning) {
				IOLog("[fuxi-dpu-flip] restore: flipper thread stop timed out after 50ms\n");
				break;
			}
		}
		const bool flipperStopped = !fuxiDpuFlipThreadRunning;
		for (unsigned waitMs = 0; (fuxiDpuInFlight > 0u || fuxiDpuCpuWriteMask != 0u) && waitMs < 50u; waitMs++) {
			IOLockUnlock(fuxiPanelLock);
			IOSleep(1);
			IOLockLock(fuxiPanelLock);
		}
		const uint32_t mode = fuxiDpuFlipMode;
		fuxiDpuGpuLeaseMask = 0u;
		__atomic_store_n(&fuxiDpuDirectAllow, false, __ATOMIC_RELEASE);
		if (mode != 0u && fuxiDpuVig0Map != nullptr && fuxiDpuCtl0Map != nullptr) {
			if (fuxiDpuFrontIdx < 4u && fuxiDpuBuf[0] != nullptr && fuxiDpuBuf[fuxiDpuFrontIdx] != nullptr) {
				const uint32_t frontStride = fuxiDpuSlotStride[fuxiDpuFrontIdx];
				if (frontStride == kFuxiDpuDirectStride) {
					/* 将 4352B 步长的 GPU 直写帧逐行前向整理回 4320B 标准紧凑步长至 buf0（y 递增且 8B 前向写，同槽原地整理零覆盖） */
					for (uint32_t y = 0; y < 2400u; y++) {
						uint64_t *d = reinterpret_cast<uint64_t *>(fuxiDpuBuf[0] + (size_t)y * kFuxiDpuStdStride);
						const uint64_t *s = reinterpret_cast<const uint64_t *>(fuxiDpuBuf[fuxiDpuFrontIdx] + (size_t)y * kFuxiDpuDirectStride);
						if (d != s) {
							for (uint32_t w = 0; w < kFuxiDpuStdStride / 8u; w++) {
								d[w] = s[w];
							}
						}
					}
					__asm__ volatile("dsb sy" ::: "memory");
				} else if (fuxiDpuFrontIdx != 0u) {
					memcpy(fuxiDpuBuf[0], fuxiDpuBuf[fuxiDpuFrontIdx], kFuxiDpuFrameBytes);
					__asm__ volatile("dsb sy" ::: "memory");
				}
			}
			for (uint32_t s = 0; s < 4u; s++) {
				fuxiDpuSlotStride[s] = kFuxiDpuStdStride;
				fuxiDpuGpuLeaseGen[s] = 0u;
				__atomic_store_n(&fuxiDpuSwapQueuedGen[s], 0u, __ATOMIC_RELEASE);
			}
			fuxiDpuVig0Regs()[0x24u / 4u] = kFuxiDpuStdStride;
			const bool wasDualReady = fuxiDpuDualReady;
			const bool wasDualOn = fuxiDpuDualOn;
			if (wasDualReady && fuxiDpuDma0Map != nullptr) {
				fuxiDpuDma0Regs()[0x24u / 4u] = kFuxiDpuStdStride;
			}
			if (wasDualReady && fuxiDpuLm0Map != nullptr && fuxiDpuLmBlendOff <= 0x110u) {
				auto lm0 = fuxiDpuLm0Regs();
				lm0[fuxiDpuLmBlendOff / 4u] = fuxiDpuOrigLmBlendOp;
				lm0[(fuxiDpuLmBlendOff + 0x04u) / 4u] = fuxiDpuOrigLmConstAlpha;
				panelRegisterBarrier();
			}
			if (wasDualOn) {
				fuxiDpuApplyFrameLocked(0u, 0xffffffffu, mode);
			} else {
				fuxiDpuTriggerFlipLocked(kFuxiDpuBufPhys[0], mode);
			}
			const bool ok = fuxiDpuWaitFlushClear(fuxiDpuCtl0Regs(), 25000u,
			    wasDualOn ? kFuxiDpuFlushBusyMask : kFuxiDpuFlushVig0);
			IOLog("[fuxi-dpu-flip] restored buf0=%#x ok=%u (mode=%u bufs=%u flips=%llu waits=%llu fifo=%llu replaced=%llu timeouts=%llu)\n",
			    kFuxiDpuBufPhys[0], (unsigned) ok, mode, fuxiDpuBufCount, fuxiDpuFlips, fuxiDpuWaits, fuxiDpuFifoSaved, fuxiDpuReplaced, fuxiDpuTimeouts);
			if (wasDualReady) {
				const uint64_t avgDualUs = fuxiDpuDualHits != 0 ? (fuxiDpuDualUsSum / fuxiDpuDualHits) : 0;
				IOLog("[AdrenoZero-DPU] restored dual_hits=%llu bg_reuse=%llu fg_reuse=%llu fallbacks=%llu tag_ref=%llu nf1_hit=%llu nf1_skip=%llu avg_us=%llu ok=%u\n",
				    fuxiDpuDualHits, fuxiDpuDualBgReuse, fuxiDpuDualFgReuse, fuxiDpuDualFallbacks,
				    fuxiDpuDualTagRefresh, fuxiDpuNativeFgHits, fuxiDpuNativeFgSkip, avgDualUs, (unsigned) ok);
			}
			if (fuxiDpuDirectHits != 0 || fuxiDpuDirectDualFgHits != 0 || fuxiDpuDirectLeases != 0) {
				const uint64_t avgDirUs = fuxiDpuDirectHits != 0 ? (fuxiDpuDirectUsSum / fuxiDpuDirectHits) : 0;
				IOLog("[AdrenoZero-Direct] restored hits=%llu dual_fg=%llu fallbacks=%llu leases=%llu expired=%llu skipped=%llu avg_us=%llu ok=%u reused=%llu\n",
				    fuxiDpuDirectHits, fuxiDpuDirectDualFgHits, fuxiDpuDirectFallbacks,
				    fuxiDpuDirectLeases, fuxiDpuDirectExpired, fuxiDpuDirectSkipped, avgDirUs, (unsigned) ok, fuxiDpuDirectReused);
			}
			__atomic_store_n(&fuxiDpuFlipMode, 0u, __ATOMIC_RELEASE);
			__atomic_store_n(&fuxiDpuDualReady, false, __ATOMIC_RELEASE);
			fuxiDpuDualOn = false;
			fuxiDpuBufCount = 0u;
			fuxiDpuFrontIdx = 0u;
			fuxiDpuScanIdx = 0u;
			fuxiDpuHoldIdx = 0xffffffffu;
			fuxiDpuPendingIdx = 0xffffffffu;
			fuxiDpuDmaFrontIdx = 0xffffffffu;
			fuxiDpuDmaScanIdx = 0xffffffffu;
			fuxiDpuDmaHoldIdx = 0xffffffffu;
			fuxiDpuDmaPendingIdx = 0xffffffffu;
			fuxiDpuDualBgSlot = 0xffffffffu;
			fuxiDpuClearDualFgLocked();
			fuxiDpuClearLastHkdpFgLocked();
			fuxiDpuBuf[0] = fuxiDpuBuf[1] = fuxiDpuBuf[2] = fuxiDpuBuf[3] = nullptr;
			if (flipperStopped && fuxiDpuInFlight == 0u && fuxiDpuCpuWriteMask == 0u) {
				OSSafeReleaseNULL(fuxiDpuBuf3Map);
				OSSafeReleaseNULL(fuxiDpuBuf2Map);
				OSSafeReleaseNULL(fuxiDpuBuf1Map);
				OSSafeReleaseNULL(fuxiDpuBuf0Map);
				OSSafeReleaseNULL(fuxiDpuLm0Map);
				OSSafeReleaseNULL(fuxiDpuDma0Map);
				OSSafeReleaseNULL(fuxiDpuCtl0Map);
				OSSafeReleaseNULL(fuxiDpuVig0Map);
			}
		}
		/*
		 * 在 fuxiPanelLock 保护下完成 MISR 停机、背光恢复与 60Hz 切回；
		 * 退场随即返回 UEFI，保留 fuxiPanelIntfMap/DsiMap/MdpMap 映射不无锁释放，
		 * 彻底消除与并发 traceFuxiLink / 背光路径之间的无锁 UAF 窗口。
		 */
		if (fuxiPanelIntfMap != nullptr && fuxiPanelDsiMap != nullptr) {
			auto intf = reinterpret_cast<volatile uint32_t *>(fuxiPanelIntfMap->getVirtualAddress() + 0x2000);
			auto dsi = reinterpret_cast<volatile uint32_t *>(fuxiPanelDsiMap->getVirtualAddress());
			stopFuxiMisr(intf);
			const uint32_t restoreDbv = fuxiMapBrightnessToDbv(kFuxiBrightnessInit);
			if (__atomic_load_n(&fuxiPanelDbv, __ATOMIC_RELAXED) != restoreDbv) {
				sendFuxiPanelBrightness(intf, dsi, restoreDbv);
				__atomic_store_n(&fuxiPanelBrightness, kFuxiBrightnessInit, __ATOMIC_RELEASE);
				__atomic_store_n(&fuxiPanelDbv, restoreDbv, __ATOMIC_RELEASE);
			}
			sendFuxiPanelRate(intf, dsi, 60);
			verifyFuxiCadence(intf, 60, "return");
		}
		IOLockUnlock(fuxiPanelLock);
	} else if (fuxiPanelIntfMap != nullptr && fuxiPanelDsiMap != nullptr) {
		auto intf = reinterpret_cast<volatile uint32_t *>(fuxiPanelIntfMap->getVirtualAddress() + 0x2000);
		auto dsi = reinterpret_cast<volatile uint32_t *>(fuxiPanelDsiMap->getVirtualAddress());
		stopFuxiMisr(intf);
		const uint32_t restoreDbv = fuxiMapBrightnessToDbv(kFuxiBrightnessInit);
		if (__atomic_load_n(&fuxiPanelDbv, __ATOMIC_RELAXED) != restoreDbv) {
			sendFuxiPanelBrightness(intf, dsi, restoreDbv);
			__atomic_store_n(&fuxiPanelBrightness, kFuxiBrightnessInit, __ATOMIC_RELEASE);
			__atomic_store_n(&fuxiPanelDbv, restoreDbv, __ATOMIC_RELEASE);
		}
		sendFuxiPanelRate(intf, dsi, 60);
		verifyFuxiCadence(intf, 60, "return");
	}
}

/* SM8550 DPU v9.0, MDP at 0xae01000. DSI0 uses INTF_1. */
static void
measureFuxiPanel()
{
	constexpr uint64_t page = kFuxiIntf1 & ~0x3fffULL;
	constexpr unsigned interfaces[] = {0x2000, 0x3000};
	constexpr unsigned countEnable = 0x0a8, tearVsync = 0x288;
	constexpr unsigned tearIntCount = 0x298, tearLine = 0x2b0;
	IODeviceMemory *memory = IODeviceMemory::withRange(page, 0x4000);
	IOMemoryMap *map = memory ? memory->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
	if (memory) {
		memory->release();
	}
	if (!map) {
		IOLog("[DEBUG-fuxi-panel] map failed\n");
		return;
	}
	auto mmio = reinterpret_cast<volatile const uint32_t *>(map->getVirtualAddress());
	auto read = [&](unsigned i, unsigned reg) { return mmio[(interfaces[i] + reg) / 4]; };
	uint32_t first[2], line[2], previousReadLine[2], wraps[2] = {};
	for (unsigned i = 0; i < 2; ++i) {
		first[i] = read(i, INTF_FRAME_COUNT);
		line[i] = read(i, INTF_LINE_COUNT);
		previousReadLine[i] = read(i, tearLine) & 0xffff;
	}
	const uint64_t began = mach_absolute_time();
	uint64_t elapsed;
	do {
		IOSleep(1);
		for (unsigned i = 0; i < 2; ++i) {
			const uint32_t readLine = read(i, tearLine) & 0xffff;
			wraps[i] += readLine < previousReadLine[i];
			previousReadLine[i] = readLine;
		}
		absolutetime_to_nanoseconds(mach_absolute_time() - began, &elapsed);
	} while (elapsed < NSEC_PER_SEC);
	for (unsigned i = 0; i < 2; ++i) {
		IOLog("[DEBUG-fuxi-panel] intf=%u base=%#llx sample_us=%llu frames=%u "
		    "line=%u->%u te_line_wraps=%u timing=%#x counters=%#x "
		    "tear=%#x sync=%#x auto=%#x int_count=%#x\n",
		    i + 1, page + interfaces[i], elapsed / NSEC_PER_USEC,
		    read(i, INTF_FRAME_COUNT) - first[i], line[i], read(i, INTF_LINE_COUNT), wraps[i],
		    read(i, INTF_TIMING_ENGINE_EN), read(i, countEnable), read(i, kIntfTearEnable),
		    read(i, tearVsync), read(i, kIntfAutoRefresh), read(i, tearIntCount));
	}
	map->release();
}

static vm_offset_t
panelInterface(void)
{
	char version[128] = "";
	uint64_t physical = gIntfPhysical;

	if (physical == 0 && gFuxiPanelBeam) {
		physical = kFuxiIntf1;
	}
	if (physical == 0 && PE_parse_boot_argn("hakios_kver", version, sizeof(version)) && strnstr(version, "-sc7280-", sizeof(version)) != NULL) {
		physical = DPU_SC7280_INTF1;
	}
	return physical != 0 ? ml_io_map((vm_offset_t) (physical & ~0x3fffULL), 0x4000) + (vm_offset_t) (physical & 0x3fffULL) : 0;
}

static void
measurePanel(__unused void * arg, __unused wait_result_t wr)
{
	vm_offset_t intf;
	uint32_t on, first, second;

	IOSleep(60000);
	if (gFuxiPanelProbe) {
		measureFuxiPanel();
		return;
	}
	intf = panelInterface();
	if (intf == 0) {
		IOLog("MiniIOMobileFramebuffer: fb_measure: no display interface known for this SoC (fb_intf=)\n");
		return;
	}
	on = *(volatile uint32_t *)(intf + INTF_TIMING_ENGINE_EN);
	first = *(volatile uint32_t *)(intf + INTF_FRAME_COUNT);
	IOSleep(1000);
	second = *(volatile uint32_t *)(intf + INTF_FRAME_COUNT);
	IOLog("MiniIOMobileFramebuffer: the panel: DSI interface's timing engine %s, %u refreshes in one second "
	    "(frames are made at %u a second: fb_hz)\n", (on & 1) ? "on" : "OFF", second - first, refreshHz());
}

static inline uint32_t
refreshHz(void)
{
	if (__atomic_load_n(&fuxiPanel120Active, __ATOMIC_RELAXED)) {
		return 120;
	}
	return gRefreshHz >= 1 && gRefreshHz <= 240 ? gRefreshHz : kFBRefreshHz;
}
static inline uint32_t
recStep(void)
{
	return gRecStep >= 2 && gRecStep <= 8 ? gRecStep : 3;
}
#define REC_STEP        recStep()

struct rec_header {
	char     magic[8];              /* "RWREC003" */
	uint32_t width, height;
	uint32_t frames;
	uint32_t oldest;                /* the place of the oldest frame (rec_ring; 0 until the memory has once been full) */
	uint64_t began;                 /* when the first frame was recorded, in nanoseconds of the kernel's time */
};
struct rec_frame {
	uint64_t nanoseconds;           /* since the first frame of the recording */
};

extern "C" uint64_t loader_recording[3];        /* { physical address, bytes, kernel address }: osfmk/arm64/loader_return.c */

static uint32_t
swapWord(const uint8_t * swap, unsigned offset)
{
	uint32_t value;

	memcpy(&value, swap + offset, sizeof(value));
	return value;
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

struct RowJob;

class IOMobileFramebuffer : public IOService
{
	OSDeclareDefaultStructors(IOMobileFramebuffer);

public:
	IOLock *        fLock;
	uint8_t *       fBase;                  /* the boot framebuffer: the panel */
	uint8_t *       fNativeFrame;           /* the presenter's private snapshot for fuxi */
	uint8_t *       fNativeLayer0;          /* 冻结的多图层底图(layer 0) Cached RAM 快照，彻底隔离抖音 layers=0x2 时的活体复写与清黑微闪 */
	bool            fNativeLayer0Valid;
	bool            fNativeLayer0HasContent;/* 持久底图有效标志（仅显式全屏清黑或 cleared&1 时清零，防单/多图层切层黑闪） */
	uint8_t *       fNativeLayer1;          /* r880 闭环③: 冻结的 HKDP 前景 UI (layer 1) Cached RAM 缓存 (1080x2400x4)，消灭 34ms WC 回读并兜底 dual_on==0 永不丢 UI */
	bool            fNativeLayer1Valid;
	uint32_t        fNativeLayer1Sid;
	uint32_t        fNativeLayer1Gen;
	bool            fHwPrescaleLogged;      /* 首次命中 Adreno 740 硬件 1080x2400 预缩放后记录日志 */
	uint32_t        fPanelWidth, fPanelHeight, fRowBytes;
	uint32_t        fWidth, fHeight;        /* the display as user space sees it */
	MiniIOSurface * fDefaultSurface;
	uint32_t        fSwapID;
	uint32_t        fSwapsShown;
	uint32_t        fLayersShown;           /* which layers the last swap had a surface in */
	MiniIOSurface * fLastLayer0;            /* persistent bottom-layer surface to avoid black flash when only overlay layer 1 updates */
	int32_t         fLastLayer0Src[4];
	int32_t         fLastLayer0Dst[4];
	MiniIOSurface * fLastLayer1;            /* r943 K52-A: 对称保留前景 L1，防抖音仅更新 L0 视频时丢失红心/评论区 UI */
	int32_t         fLastLayer1Src[4];
	int32_t         fLastLayer1Dst[4];
	uint32_t        fLastLayer1Sid;
	uint8_t         fLastLayer1Kind;
	uint8_t         fLastLayer1Slot;
	uint32_t        fLastLayer1Gen;
	uint8_t         fLastLayer1Layer;
	bool            fLastLayer1Active;
	uint32_t        fDualBgSid;             /* 最近写入 VIG0 双管道底图槽的 sid/seed/drawn/fence/16点采样哈希与几何快照（严格零误判同帧复用） */
	uint32_t        fDualBgSeed;
	uint32_t        fDualBgDrawn;
	uint32_t        fDualBgClientFence;
	uint64_t        fDualBgHash;
	int32_t         fDualBgSrc[4];
	int32_t         fDualBgDst[4];
	bool            fGraphics;              /* the text console has been told to stop */
	/*
	 * A frame goes to the panel when the GPU is done with it: a thread of ours waits for that
	 * and copies it there, and whoever made the frame is back at the next one meanwhile. One
	 * frame waits at a time: the swap after it is held, in SwapEnd, until this one is being
	 * copied to the panel. Whoever draws is so at most two frames ahead of the panel, and
	 * needs a third surface to be that: CoreAnimation makes itself a new one for every frame.
	 * By default two frames may wait (boot-arg fb_queue=1: one, as before): CoreAnimation draws on a
	 * clock of its own, and a SwapEnd held past its next tick makes that tick late, the clock going
	 * on from there (rc.jobs.fps: 28% of the frames over 16.7 ms with two, 33% with one).
	 */
	IOLock *        fSwapLock;              /* around the next five */
	uint8_t         fSwap[SWAP_QUEUE][SWAP_SIZE];   /* the swaps on their way to the panel (fb_queue), from fSwapFirst on */
	MiniIOSurface * fSwapSurfaces[SWAP_QUEUE][SWAP_LAYERS]; /* ... their surfaces, held from SwapEnd on: their maker may let go of them */
	uint64_t        fSwapSubmitted[SWAP_QUEUE];   /* SwapEnd arrival, including any time waiting to enqueue */
	uint32_t        fSwapClientFence[SWAP_QUEUE]; /* SwapEnd 入队瞬间快照的 Turnip/client GPU fence，杜绝 show() 误等未来预渲染帧 */
	uint8_t         fSwapDirectKind[SWAP_QUEUE][SWAP_LAYERS]; /* r929 K2c: 全 4 图层 SwapEnd 入队魔数快照: 0=none, 1=HK10, 2..4=HKDP */
	uint8_t         fSwapDirectSlot[SWAP_QUEUE][SWAP_LAYERS];
	uint32_t        fSwapDirectGen[SWAP_QUEUE][SWAP_LAYERS];
	bool            fSwapLate[SWAP_QUEUE];          /* r812-clpc: 本槽位 SwapEnd 到达时是否迟到 */
	bool            fShowSwapLate;                  /* r812-clpc: 当前 show() 帧的迟到标志（单 presenter 线程） */
	bool            fLastShowDirect;              /* 上一帧走 AdrenoZero-Direct 零拷贝，禁止 settle() 回读未写入的 primary 像素 */
	unsigned        fSwapFirst, fSwapsWaiting;
	/*
	 * ... and not whenever the GPU happens to be done, but on a beat of the refresh rate
	 * (boot-arg fb_beat=0: at once): frames then follow each other at an even pace whatever
	 * each took to draw, as long as there is one for every beat. The beat is this driver's own.
	 * (CoreAnimation does not go by the refresh notifications of this driver -- it never asks
	 * for them -- but by a clock of its own at the rate it reads here; and where the panel's
	 * scan is nobody can read: the display block's register clock is off.) It starts with a
	 * frame that comes later than a beat and a half after the one before -- the first after a
	 * pause, or every one of a renderer that does not keep up, the software one: such a frame
	 * is shown at once, a beat would only make it later still -- and gives way by an eighth of
	 * what a frame is early or late, so that frames are ready some six milliseconds before
	 * their beat: neither a slow one nor a quick one then lands on the wrong side of it.
	 */
	uint64_t        fBeat;                  /* the beat the last frame was shown on */
	vm_offset_t     fBeamIntf;              /* fb_beam: the DSI interface's registers, once they were seen to count */
	uint32_t        fBeamLines;             /* ... lines of a scan, blanking included */
	uint64_t        fBeamPeriod;            /* ... how long a scan takes */
	uint64_t        fBeamScan;              /* ... when the scan that shows the frame being written begins */
	uint64_t        fBeamShare;             /* ... how long a thread's share of the rows takes to write */
	uint32_t        fRecentSid[4];          /* 单图层精准定向 dc civac 追踪：最近 4 槽 surface ID 与读取时刻 */
	uint64_t        fRecentReadAt[4];
	uint32_t        fLastSingleSid;         /* 上一帧单图层 surface ID，用于识别单缓冲复用表面 */
	uint32_t        fStatScans, fStatScansMissed;   /* ... frames in time for the next scan, and those that were not */
	/* ... for each thread's share of the rows: how many, their time, begun after the scan reached them or not done before it left them, and done after it reached them */
	uint64_t        fStatShareTime[8];
	uint32_t        fStatShares[8], fStatShareTorn[8], fStatShareClose[8];
	uint32_t        fStatFuxiScanWrites, fStatFuxiScanOverlaps, fStatFuxiScanUnknown;
	uint32_t        fStatFuxiWholeScans, fStatFuxiSplitFrames, fStatFuxiWholeUnknown;
	bool            fTriedFuxiMisr;
	uint32_t        fFuxiMisrSamples, fFuxiMisrInvalid;
	uint32_t        fFuxiMisrPairs, fFuxiMisrAnchor;
	uint32_t        fStatSettleReused;      /* ... frames not drawn again filtered: the GPU had their surface for the next frame */
	uint64_t        fReady;                 /* when the last frame was ready to be shown */
	uint32_t        fStatOnBeat;            /* frames that waited for a refresh, and for how long together */
	uint32_t        fStatSettled;           /* frames drawn again, filtered, once they stood still (fb_filter=2) */
	uint64_t        fStatBeatWait;
	uint32_t        fStatSurfaces[8];       /* the first different surfaces the bottom layer was given */
	uint32_t        fStatHeld, fStatLost;   /* swaps that waited for the one before; that gave up waiting */
	uint64_t        fSwapTime;              /* when the last swap was handed over */
	uint32_t        fStatSwapsLate;         /* swaps that came more than a refresh and a quarter after the one before (and no pause) */
	uint64_t        fStatWaiting;           /* how long frames waited for the GPU here */
	/* how the display is doing: frames and time spent drawing them here since fStatSince */
	uint32_t        fStatFrames;
	uint64_t        fStatSince, fStatDrawing;
	/* ... and how evenly: the time from each frame to the next, counted by the millisecond (the last count: longer) */
	uint64_t        fLastFrame;
	uint32_t        fFrameTimes[FRAME_TIMES + 1], fFramePauses, fFrameLongest;
	/* r791-phase1 统一量化验收门禁：活跃连续帧 (<=50ms) 0.5ms 桶直方图与 >10ms / >16.67ms 掉帧占比 */
	uint64_t        fP120PrevDrawn;
	uint32_t        fP120WinHist[64];
	uint32_t        fP120WinN, fP120WinGt10, fP120WinGt16;
	uint64_t        fP120TotHist[64];
	uint64_t        fP120TotN, fP120TotGt10, fP120TotGt16;
	/* boot-arg fb_diff=1: which pixels of the panel each frame changed (it costs: the panel's memory is slow to read) */
	bool            fDiff;
	uint64_t        fDiffPixels;
	uint32_t        fDiffLeft, fDiffTop, fDiffRight, fDiffBottom;
	/* the screen recording, if one was asked for */
	uint32_t *      fColumn;                /* drawLayer(): source column for every panel column */
	uint16_t *      fColumnWeight;          /* ... with fb_filter: how much of the column after it, of 256 */
	int32_t         fColCacheSx, fColCacheSw, fColCachePx0, fColCachePx1, fColCacheCx0, fColCacheCx1;
	bool            fColCacheFilter, fColCacheValid;
	uint32_t *      fBlendRow;              /* ... and a row of the picture blended from two (fBlendRowSize pixels) */
	uint32_t        fBlendRowSize;
	uint32_t *      fHdrRowBuf;             /* cold-path converted BGRA8888 source row */
	uint32_t        fHdrRowCap;
	uint8_t *       fRecBase;
	uint64_t        fRecSize, fRecUsed;
	uint64_t        fFirstFrame, fRecFirst; /* when the first frame was shown, and the first recorded */
	bool            fRecDone;
	bool            fRecWrapped;            /* (rec_ring) the memory has been full once: frames go over the oldest */
	uint64_t        fRecCost, fRecCostMax;  /* what copying the recorded frames took (mach_absolute_time), and the worst */
	uint32_t        fRecCosted;             /* ... of how many frames: a line every 120 */

	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
	void publishModes(void);
	void publishRefresh(void);
	MiniIOSurface * defaultSurface(void);
	void present(const uint8_t * swap);
	void show(const uint8_t * swap, MiniIOSurface ** surfaces, uint64_t submitted, uint32_t clientFence = 0,
	    const uint8_t * directKind = nullptr, const uint8_t * directSlot = nullptr, const uint32_t * directGen = nullptr);
	void settle(const uint8_t * swap, MiniIOSurface ** surfaces);
	bool fSettling;                 /* drawing the last frame again, filtered (fb_filter=2) */
	bool fFilterFrame;              /* this frame came slowly: filtered as it is (fb_filter=2) */
	bool fSuppressFilter;           /* 多图层高速视频播放 (!fSettling) 临时跳过 CPU 双线性滤波，提速 10x */
	void presenter(void);
	static void presenterMain(void * self, wait_result_t result);
	void reportFrameTimes(void);
	bool ensureBlendBuffers(uint32_t sw);
	void updateColumnTable(int32_t sx, int32_t sw, int32_t px0, int32_t px1, int32_t cx0, int32_t cx1, bool filter);
	void copyFrameParallel(uint8_t * dst, uint32_t dstStride, const uint8_t * src, uint32_t srcStride, uint32_t width, uint32_t height, bool invalSrc = false);
	void scaleToNativeFrame(MiniIOSurface * s, uint8_t * dst = nullptr);
	void blitNativeFrame(const uint8_t * snapshot, uint32_t snapshotStride, uint32_t traceSwap, bool invalSrc = false);
	void clearRetainedLayer1(void);
	void recordRetainedLayer1(MiniIOSurface * s1, uint32_t sid1, const int32_t * src1, const int32_t * dst1,
	    uint8_t fgKind, uint8_t fgSlot, uint32_t fgGen, uint8_t srcLayer = 1u);
	__attribute__((noinline)) HAKIOS_R943_K52_NOFP
	void publishFbFgSurfaceState(const uint8_t * swap, MiniIOSurface ** surfaces,
	    const uint8_t * directKind, bool retainedL1, bool dualDirectCommit, bool multiSwCommit);
	bool tryComposeDualPipeDpu(const uint8_t * swap, MiniIOSurface ** surfaces, uint32_t clientFence,
	    uint8_t fgDirectKind = 0, uint8_t fgDirectSlot = 0, uint32_t fgDirectGen = 0, uint8_t bgDirectKind = 0,
	    bool useRetainedL1 = false);
	bool composeMultiLayerToNative(const uint8_t * swap, MiniIOSurface ** surfaces, uint32_t * outDpuBackIdx = nullptr,
	    const uint8_t * directKind = nullptr, const uint8_t * directSlot = nullptr, const uint32_t * directGen = nullptr,
	    bool * outKeepScreen = nullptr, bool useRetainedL1 = false);
	void drawLayer(MiniIOSurface * s, const int32_t * src, const int32_t * dst,
	    const uint8_t * snapshot = nullptr, uint32_t traceSwap = 0, bool alphaBlend = false,
	    uint8_t * shadowDst = nullptr, const uint8_t * bgBase = nullptr, uint32_t bgRowBytes = 0, bool wcDst = false,
	    uint32_t snapshotStride = 0, uint32_t shadowDstStride = 0);
#if defined(__clang__) && defined(__aarch64__)
	__attribute__((target("no-fp-armv8,no-neon")))
#endif
	bool drawHdrCompatLayer(MiniIOSurface * s, const int32_t * src, const int32_t * dst,
	    bool alphaBlend = false, uint8_t * shadowDst = nullptr, uint32_t shadowDstStride = 0);
#if defined(__clang__) && defined(__aarch64__)
	__attribute__((target("no-fp-armv8,no-neon")))
#endif
	void drawHdrCompatRows(const struct RowJob * job, int32_t y0, int32_t y1);
	void drawRows(const struct RowJob * job, unsigned share, int32_t y0, int32_t y1, uint32_t * blendRow);
	void recordFuxiWholeScan(const struct RowJob * job, unsigned count);
	void recordFuxiMisr(uint32_t swapID);
	void recordFuxiMisrReference(uint32_t swapID, FuxiMisrSample initial);
	static void helperMain(void * self, wait_result_t result);
	static void beamProbeMain(void * self, wait_result_t result);
	void beamProbe(void);
	uint64_t beamNextScan(uint64_t now);
	uint64_t nextBeamVSync(uint64_t now, uint64_t lastVSync);
	void beamWait(const struct RowJob * job, int32_t lastRow);
	void beamShareDone(const struct RowJob * job, unsigned share, int32_t firstRow, int32_t lastRow, uint64_t began);
	/* the scaling shared out (fb_threads): fThreads drawers, the presenter and fThreads - 1 helpers */
	unsigned        fThreads;
	IOLock *        fHelperLock;
	const struct RowJob * fHelperJob;
	uint64_t        fHelperGeneration;
	unsigned        fHelpersBusy, fHelpersStarted;
	uint32_t *      fHelperBlend[7];
	bool fbRecSyncStart(void);
	void fbRecPublish(const uint8_t * src, uint32_t srcStride, bool forceSnap = false, bool invalSrc = false);
	int fbRecPublishSnapOneShot(void);
	void fbRecPublishDualPipeCached(const uint8_t * swap, MiniIOSurface ** surfaces,
	    uint8_t fgKind, uint32_t fgGen);
	int fbRecSnapFromSysctl(void);
	__attribute__((noinline)) HAKIOS_K45_NOFP
	void fbRecTriggerInitSnapAsync(uint32_t w0, uint32_t w1);
	int fbDirectSnapOneShot(uint32_t targetSid);
	int fbDirectSnapFromSysctl(uint32_t targetSid);
	void record(MiniIOSurface * s, uint32_t swapID, bool compareScanout, const uint8_t * snapshot);
};

OSDefineMetaClassAndStructors(IOMobileFramebuffer, IOService);

static void
setNumber(OSDictionary * dict, const char * key, uint64_t value)
{
	OSNumber * n = OSNumber::withNumber(value, 32);

	if (n != NULL) {
		dict->setObject(key, n);
		n->release();
	}
}

/*
 * The modes of the display, the way CoreAnimation reads them (the properties TimingElements
 * and ColorElements; without a mode it draws nothing). One timing, the panel's size at
 * 60 Hz (boot-arg fb_hz=N: at N), with one colour mode, 8-bit RGB. The identifiers are what "the current mode"
 * (block 0x40) answers with.
 */
#define kFBTimingID     1
#define kFBColorID      1

/*
 * The refresh the window server clocks its frames by: the property IOMFBDisplayRefresh, a dictionary of the shortest
 * interval between refreshes, the longest, and the step between them (QuartzCore, windowserver-apple-display.cpp:
 * displayMinRefreshInterval, displayRefreshStepMachTime; CoreMedia's FPSupport: displayMaxRefreshInterval,
 * displayRefreshStep). Without it CoreAnimation takes a built-in panel for a 60 Hz one whatever its timing says: the
 * mode it makes is "internal_panel (fixed)" at 60, UIScreen's maximumFramesPerSecond is 60, and frames came at 60 on
 * the 120 Hz panel (userland/src/fps_info.m, 30 October).
 * The intervals are in units of 2^-32 of a second (32.32 fixed point), not in mach_absolute_time's: given 1/120 s in
 * the phone's ticks (160000 of 19.2 MHz) CoreAnimation answered a refresh rate of 26844 a second, which is
 * 2^32 / 160000. Only the step whose name says MachTime is in ticks. This panel does not vary its rate, so all of
 * them are the one interval, fb_hz's.
 */
void
IOMobileFramebuffer::publishRefresh(void)
{
	OSDictionary * refresh = OSDictionary::withCapacity(4);
	uint32_t told = gCARefreshHz >= 1 && gCARefreshHz <= 480 ? gCARefreshHz : refreshHz();
	if (__atomic_load_n(&fuxiPanel120Active, __ATOMIC_RELAXED)) {
		told = 240;
	}
	uint64_t interval = (1ULL << 32) / told, ticks;
	bool fromHardware = false;

	if (refresh == NULL) {
		return;
	}
	nanoseconds_to_absolutetime(NSEC_PER_SEC / told, &ticks);
	/* 若 beamProbe 已测得小米 13 OLED 真实物理周期 (如 8257 us = 121.11 Hz)，
	 * 精确回写 IOMFBDisplayRefresh 为 fBeamPeriod / 2，消除 120.00 Hz (8333 us) 与物理 121.11 Hz 的 0.9% 拍频顿挫 */
	if (__atomic_load_n(&fuxiPanel120Active, __ATOMIC_RELAXED) && fBeamPeriod != 0) {
		uint64_t periodNs = 0;
		absolutetime_to_nanoseconds(fBeamPeriod, &periodNs);
		if (periodNs >= 7500000ULL && periodNs <= 9000000ULL) {
			/* (periodNs / 2) / 1e9 * 2^32 = (periodNs << 31) / 1e9，不溢出 64 位且精度 < 1 ns */
			interval = (periodNs << 31) / NSEC_PER_SEC;
			ticks = fBeamPeriod / 2;
			fromHardware = true;
		}
	}
	setNumber(refresh, "displayMinRefreshInterval", interval);
	setNumber(refresh, "displayMaxRefreshInterval", interval);
	setNumber(refresh, "displayRefreshStep", interval);
	setNumber(refresh, "displayRefreshStepMachTime", ticks);
	setProperty("IOMFBDisplayRefresh", refresh);
	refresh->release();
	IOLog("MiniIOMobileFramebuffer: IOMFBDisplayRefresh: %u Hz (the panel: %u%s), an interval of %llu (2^-32 s), %llu ticks\n",
	    told, refreshHz(), fromHardware ? ", hw-locked" : "", interval, ticks);
}

void
IOMobileFramebuffer::publishModes(void)
{
	OSDictionary * timing = OSDictionary::withCapacity(8);
	OSDictionary * horizontal = OSDictionary::withCapacity(4);
	OSDictionary * vertical = OSDictionary::withCapacity(4);
	OSDictionary * color = OSDictionary::withCapacity(8);
	OSArray * timings = OSArray::withCapacity(1);
	OSArray * colors = OSArray::withCapacity(1);
	const uint32_t rate = refreshHz() << 16;                /* 16.16 fixed point */

	if (timing == NULL || horizontal == NULL || vertical == NULL || color == NULL || timings == NULL || colors == NULL) {
		return;
	}
	setNumber(color, "ID", kFBColorID);
	setNumber(color, "PixelEncoding", 0);                   /* RGB 4:4:4 */
	setNumber(color, "Depth", 8);
	setNumber(color, "Colorimetry", 1);
	setNumber(color, "EOTF", 1);
	setNumber(color, "DynamicRange", 0);
	setNumber(color, "Score", 1);
	color->setObject("IsVirtual", kOSBooleanFalse);
	colors->setObject(color);

	setNumber(horizontal, "Active", fWidth);
	setNumber(horizontal, "Total", fWidth);
	setNumber(horizontal, "SyncRate", rate);
	setNumber(horizontal, "PreciseSyncRate", rate);
	setNumber(vertical, "Active", fHeight);
	setNumber(vertical, "Total", fHeight);
	setNumber(vertical, "SyncRate", rate);
	setNumber(vertical, "PreciseSyncRate", rate);
	setNumber(timing, "ID", kFBTimingID);
	setNumber(timing, "Score", 1);
	timing->setObject("IsVirtual", kOSBooleanFalse);
	timing->setObject("IsOverscanned", kOSBooleanFalse);
	timing->setObject("HorizontalAttributes", horizontal);
	timing->setObject("VerticalAttributes", vertical);
	timing->setObject("ColorModes", colors);
	timings->setObject(timing);

	setProperty("TimingElements", timings);
	setProperty("ColorElements", colors);
	publishRefresh();
	OSSafeReleaseNULL(timings);
	OSSafeReleaseNULL(colors);
	OSSafeReleaseNULL(timing);
	OSSafeReleaseNULL(horizontal);
	OSSafeReleaseNULL(vertical);
	OSSafeReleaseNULL(color);
}

bool
IOMobileFramebuffer::start(IOService * provider)
{
	thread_t thread;

	if (!IOService::start(provider)) {
		return false;
	}
	if (vinfo.v_baseaddr == 0 || vinfo.v_width == 0 || vinfo.v_height == 0 || vinfo.v_depth != 32) {
		IOLog("MiniIOMobileFramebuffer: no usable boot framebuffer (%ux%u, depth %u)\n", vinfo.v_width, vinfo.v_height,
		    vinfo.v_depth);
		return false;
	}
	startFuxiPanel120();
	if ((gMeasure || gFuxiPanelProbe) && kernel_thread_start(measurePanel, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
	fLock = IOLockAlloc();
	fSwapLock = IOLockAlloc();
	if (panel_thread_start(&IOMobileFramebuffer::presenterMain, this, &thread) != KERN_SUCCESS) {
		IOLog("MiniIOMobileFramebuffer: no thread to put frames on the panel with\n");
		return false;
	}
	thread_set_thread_name(thread, "frames to the panel");
	thread_deallocate(thread);
	fThreads = gThreads >= 1 && gThreads <= 8 ? gThreads : 1;
	fHelperLock = IOLockAlloc();
	for (unsigned i = 0; i + 1 < fThreads; i++) {
		if (panel_thread_start(&IOMobileFramebuffer::helperMain, this, &thread) != KERN_SUCCESS) {
			fThreads = i + 1;
			break;
		}
		thread_set_thread_name(thread, "frames to the panel: a helper");
		thread_deallocate(thread);
	}
	fBase = (uint8_t *) vinfo.v_baseaddr;
	fPanelWidth = vinfo.v_width;
	fPanelHeight = vinfo.v_height;
	fRowBytes = vinfo.v_rowbytes;
	if (gFuxiPanelBeam && fPanelWidth == 1080 && fPanelHeight == 2400 && fRowBytes >= fPanelWidth * 4) {
		fNativeFrame = static_cast<uint8_t *>(IOMalloc((size_t) fPanelHeight * fPanelWidth * 4));
		fNativeLayer0 = static_cast<uint8_t *>(IOMalloc((size_t) fPanelHeight * fPanelWidth * 4));
		fNativeLayer0Valid = false;
		fNativeLayer0HasContent = false;
		fNativeLayer1 = static_cast<uint8_t *>(IOMalloc((size_t) fPanelHeight * fPanelWidth * 4));
		fNativeLayer1Valid = false;
		fNativeLayer1Sid = 0u;
		fNativeLayer1Gen = 0u;
		gFuxiNativeLayer1Alt = nullptr;
		gFuxiNativeLayer1AltTried = false;
		gFuxiFgCache.lru_clock = 0ULL;
		hakios_r929_fg_cache_clear_all(&gFuxiFgCache);
		IOLog("MiniIOMobileFramebuffer: fuxi native frame snapshot %s (layer0_cache=%s layer1_cache=%s)\n",
		    fNativeFrame ? "ready" : "unavailable", fNativeLayer0 ? "ready" : "unavailable",
		    fNativeLayer1 ? "ready" : "unavailable");
	}
	__atomic_store_n(&gPrimaryFB, this, __ATOMIC_RELEASE);
	IOLog("MiniIOMobileFramebuffer: r916-rec-k1 init-snap armed (en=%u)\n",
	    gRecInitSnap != 0u ? 1u : 0u);
	IOLog("MiniIOMobileFramebuffer: r940-k51 douyin-zeroflash armed (en=%u)\n",
	    (unsigned) gFuxiDpuR940K51);
	IOLog("MiniIOMobileFramebuffer: r943-k52 douyin-ui-ss armed (en=%u)\n",
	    (unsigned) gFuxiDpuR943K52);
	IOLog("MiniIOMobileFramebuffer: r954-k58 douyin-swipe-ui armed (en=%u)\n",
	    (unsigned) gFuxiDpuR954K58);
	IOLog("MiniIOMobileFramebuffer: r955-k59 douyin-swipe-ui-v2 armed (en=%u)\n",
	    (unsigned) gFuxiDpuR955K59);
	fWidth = gFBWidth ? gFBWidth : fPanelWidth;
	fHeight = gFBHeight ? gFBHeight : fPanelHeight;
	if (gFBScale != 0 && gFBScale != kFBDefaultScale) {
		static const char * const places[][2] = { { "/chosen", "display-scale" }, { "/product", "artwork-scale-factor" } };
		uint32_t scale = gFBScale;

		if (gFBSubtype == 0) {
			fWidth = kFBPointsWide * scale;
			fHeight = kFBPointsHigh * scale;
		} else {
			IORegistryEntry * product = IORegistryEntry::fromPath("/product", gIODTPlane);
			uint32_t subtype = gFBSubtype;

			if (product != NULL) {
				product->setProperty("artwork-device-subtype", &subtype, sizeof(subtype));
				product->release();
			}
		}
		/* what the loader's device tree says about the scale is where MobileGestalt has it from */
		for (unsigned i = 0; i < sizeof(places) / sizeof(places[0]); i++) {
			IORegistryEntry * node = IORegistryEntry::fromPath(places[i][0], gIODTPlane);

			if (node != NULL) {
				node->setProperty(places[i][1], &scale, sizeof(scale));
				node->release();
			}
		}
	}
	fColumn = IONewZero(uint32_t, fPanelWidth);
	fColumnWeight = IONewZero(uint16_t, fPanelWidth);
	fDiff = gDiff != 0;
	fDiffLeft = fDiffTop = ~0u;
	IOLog("MiniIOMobileFramebuffer: display %ux%u on a panel of %ux%u (%u bytes per row)\n", fWidth, fHeight,
	    fPanelWidth, fPanelHeight, fRowBytes);

	if (gRecSeconds != 0) {
		/* one piece of physical memory: the loader will send it over USB as it lies */
		IOBufferMemoryDescriptor * memory = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
		    kIODirectionInOut | kIOMemoryPhysicallyContiguous, (mach_vm_size_t) gRecMegabytes << 20, ~0ULL);

		if (memory != NULL) {
			struct rec_header * header = (struct rec_header *) memory->getBytesNoCopy();

			fRecBase = (uint8_t *) header;
			__atomic_store_n(&fuxiDpuDirectAllow, false, __ATOMIC_RELEASE);
			fRecSize = (uint64_t) gRecMegabytes << 20;
			fRecUsed = sizeof(*header);
			bzero(header, sizeof(*header));
			memcpy(header->magic, "RWREC003", 8);
			header->width = fWidth / REC_STEP;
			header->height = fHeight / REC_STEP;
			loader_recording[0] = memory->getPhysicalSegment(0, NULL);
			loader_recording[1] = fRecUsed;
			loader_recording[2] = (uint64_t) (uintptr_t) fRecBase;
			IOLog("MiniIOMobileFramebuffer: recording %u s of the screen at %ux%u from second %u, into %u MB at %#llx%s\n",
			    gRecSeconds, header->width, header->height, gRecStart, gRecMegabytes, loader_recording[0],
			    gRecRing ? ", the last of it kept (rec_ring)" : "");
		} else {
			IOLog("MiniIOMobileFramebuffer: no memory for a recording of %u MB\n", gRecMegabytes);
		}
	}

	setProperty(kIOUserClientClassKey, "IOMobileFramebufferUserClient");
	/* for who draws with the GPU (userland/src/eagl.c): a frame need not be waited for before it is handed over */
	setProperty("HakiosWaitsForGPU", kOSBooleanTrue);
	publishModes();
	setName("disp0");
	if (gBeam != 0 && kernel_thread_start(beamProbeMain, this, &thread) == KERN_SUCCESS) {
		thread_set_thread_name(thread, "the panel's scan: looked at");
		thread_deallocate(thread);
	}
	registerService();
	startAppleARMBacklight(this);
	return true;
}

/*
 * Are the first `rows` rows of a surface, `columns` 32-bit pixels of each, inside the memory it
 * has? Its stride, element height and size come from whoever made it, so they are checked here,
 * before anything reads the rows: in 64 bits, so that nothing wraps.
 */
static bool
surfaceHolds(const MiniIOSurface * s, uint64_t rows, uint64_t columns)
{
	if (rows == 0 || columns == 0) {
		return true;
	}
	return (uint64_t) s->info.offset + (rows - 1) * s->info.bytesPerRow + columns * 4 <= s->info.allocSize;
}

/* Sparse RGB fingerprint. The callers supply validated surface or firmware geometry. */
static uint32_t
pixelSample(const volatile uint8_t * base, uint32_t width, uint32_t height, uint32_t stride)
{
	uint32_t hash = 2166136261u;
	for (uint32_t y = 1; y < 24; y += 2) {
		const volatile uint8_t * row = base + (size_t) ((uint64_t) y * height / 24) * stride;
		for (uint32_t x = 1; x < 24; x += 2) {
			const volatile uint8_t * pixel = row + (size_t) ((uint64_t) x * width / 24) * 4;
			for (unsigned channel = 0; channel < 3; channel++) {
				hash = (hash ^ pixel[channel]) * 16777619u;
			}
		}
	}
	return hash;
}

/* Keep a small copy of the frame that is about to be shown (the surface is the whole screen). */
void
IOMobileFramebuffer::record(MiniIOSurface * s, uint32_t swapID, bool compareScanout, const uint8_t * snapshot)
{
	struct rec_header * header = (struct rec_header *) fRecBase;
	uint64_t now = mach_absolute_time(), since_first, since_start = 0, frame_size;
	uint8_t * frame, * to;

	if (fFirstFrame == 0) {
		fFirstFrame = now;
	}
	if (fRecBase == NULL || fRecDone || s->info.width < fWidth || s->info.height < fHeight) {
		return;
	}
	/* a surface whose rows do not fit in its memory is not read */
	if (!surfaceHolds(s, fHeight, fWidth)) {
		return;
	}
	absolutetime_to_nanoseconds(now - fFirstFrame, &since_first);
	if (since_first < (uint64_t) gRecStart * NSEC_PER_SEC) {
		return;
	}
	if (fRecFirst == 0) {
		uint64_t began;

		fRecFirst = now;
		absolutetime_to_nanoseconds(now, &began);
		header->began = began;
		IOLog("MiniIOMobileFramebuffer: the recording begins at %llu.%03llu s of the kernel's time (mach_absolute_time)\n",
		    began / NSEC_PER_SEC, began / NSEC_PER_MSEC % 1000);
	}
	absolutetime_to_nanoseconds(now - fRecFirst, &since_start);
	frame_size = sizeof(rec_frame) + (uint64_t) header->width * header->height * 3;
	if (since_start > (uint64_t) gRecSeconds * NSEC_PER_SEC || (fRecUsed + frame_size > fRecSize && !gRecRing)) {
		fRecDone = true;
		IOLog("MiniIOMobileFramebuffer: recording finished: %u frames, %llu MB\n", header->frames, fRecUsed >> 20);
		return;
	}
	if (fRecUsed + frame_size > fRecSize) {
		/* (rec_ring) round again: over the oldest, which is the next one */
		fRecUsed = sizeof(*header);
		fRecWrapped = true;
	}
	const uint8_t * pixels = snapshot ? snapshot : s->pixels();
	const uint32_t stride = snapshot ? fWidth * 4 : s->info.bytesPerRow;
	frame = fRecBase + fRecUsed;
	memcpy(frame, &since_start, sizeof(since_start));  /* RGB rows need not leave the next timestamp aligned. */
	to = frame + sizeof(rec_frame);
	for (uint32_t y = 0; y < header->height; y++) {
		const uint32_t * from = (const uint32_t *) (pixels + (size_t) (y * REC_STEP + 1) * stride);

		for (uint32_t x = 0; x < header->width; x++) {
			uint32_t pixel = from[x * REC_STEP + 1];        /* B G R A in memory */

			*to++ = (uint8_t) (pixel >> 16);
			*to++ = (uint8_t) (pixel >> 8);
			*to++ = (uint8_t) pixel;
		}
	}
	if (compareScanout) {
		const uint32_t source = pixelSample(pixels, fWidth, fHeight, stride);
		const uint32_t gop = pixelSample(fBase, fPanelWidth, fPanelHeight, fRowBytes);
		const uint32_t sourceAgain = pixelSample(pixels, fWidth, fHeight, stride);
		hakios_tl("[DEBUG-fuxi-scroll-rgb] swap=%u capture_us=%llu source=%08x gop=%08x source_again=%08x\n",
		    swapID, micros(now), source, gop, sourceAgain);
	}
	fRecUsed += frame_size;
	/* what the copy cost: it runs in the display's thread, between one frame and the next */
	now = mach_absolute_time() - now;
	fRecCost += now;
	fRecCostMax = now > fRecCostMax ? now : fRecCostMax;
	if (++fRecCosted == 120) {
		IOLog("MiniIOMobileFramebuffer: recording a frame took %llu us on average, %llu at worst (the last 120)\n",
		    micros(fRecCost) / 120, micros(fRecCostMax));
		fRecCost = fRecCostMax = 0;
		fRecCosted = 0;
	}
	if (!fRecWrapped) {
		header->frames++;
		loader_recording[1] = fRecUsed;
	} else {
		/* the memory full of frames: all of them are handed over, from the one after this */
		header->oldest = (uint32_t) ((fRecUsed - sizeof(*header)) / frame_size);
		if (header->oldest >= header->frames) {
			header->oldest = 0;
		}
		loader_recording[1] = sizeof(*header) + (uint64_t) header->frames * frame_size;
	}
}

MiniIOSurface *
IOMobileFramebuffer::defaultSurface(void)
{
	IOLockLock(fLock);
	if (fDefaultSurface == NULL) {
		fDefaultSurface = MiniIOSurfaceCreateSimple(fWidth, fHeight, FOURCC('B', 'G', 'R', 'A'));
	}
	if (fDefaultSurface != NULL) {
		fuxiFbNoteDisplaySid(fDefaultSurface->sid);
	}
	IOLockUnlock(fLock);
	return fDefaultSurface;
}

/*
 * Two pixels mixed: `w` of 256 of the second. Two of the four channels at a time, in one word.
 */
static inline uint32_t
blend(uint32_t a, uint32_t b, uint32_t w)
{
	/* 加入 +0x00800080 四舍五入偏移（0xff*256+0x80=0xff80 不溢出），消除细笔画与浅底灰边 */
	uint32_t rb = ((a & 0xff00ff) * (256 - w) + (b & 0xff00ff) * w + 0x00800080u) >> 8 & 0xff00ff;
	uint32_t ga = ((a >> 8 & 0xff00ff) * (256 - w) + (b >> 8 & 0xff00ff) * w + 0x00800080u) & 0xff00ff00;

	return rb | ga;
}

/*
 * Where the middle of the `i`th of `out` pixels falls among `in` of them, in 256ths of a pixel,
 * kept within the first and the last.
 */
static inline int64_t
sample_at(int64_t i, int64_t in, int64_t out)
{
	int64_t at = ((2 * i + 1) * in - out) * 128 / out;

	return at < 0 ? 0 : at > (in - 1) * 256 ? (in - 1) * 256 : at;
}

/*
 * The rows of one layer, from `y0` to `y1` (panel rows), as drawLayer() has worked them out:
 * scaling a whole frame takes one processor some 9 ms, so with boot-arg fb_threads=N it is shared
 * out between N of them, each with rows of its own and a row of blending of its own.
 */
/* A layer's rectangle on the panel, in pixels, further out than this is not drawn (the panel is a few thousand wide). */
#define DST_LIMIT       (1 << 24)

struct RowJob {
	const uint8_t * pixels;
	uint32_t        stride;
	uint8_t *       dstBase;
	uint32_t        dstRowBytes;
	const uint8_t * bgBase;         /* 零拷贝单趟融合底图 (如 fNativeLayer0)，彻底省去 10.37MB copyFrameParallel */
	uint32_t        bgRowBytes;
	int32_t         sx, sy, sw, sh, px0, py0, px1, py1, cx0, cx1;
	int32_t         ry0, ry1;       /* the rows of the rectangle that are on the panel: all that is looked at, whatever its size */
	bool            filter, unscaled, preScale, alphaBlend, invalSrc, wcDst;
	uint64_t        scan;           /* fb_beam: when the scan that is to show the frame begins (0: write at once) */
	vm_offset_t     scanTraceIntf;
	uint32_t        scanTraceSwap;
	FuxiRowScan *    rowScans;
	/* Cold-path 6-core HDR compat fields (hdrMode == false on all native BGRA/HKDP fast paths) */
	bool            hdrMode;
	uint32_t        hdrFmt;
	uint32_t        hdrPlaneCount;
	uint32_t        hdrYcbcrMat;
	const uint8_t * hdrUvPlane;
	uint32_t        hdrUvStride;
	uint32_t        hdrUvW;
	uint32_t        hdrUvH;
};

/* 读取 GPU 写过的源 MiniIOSurface 前同步缓存：
 * - 当 Adreno 740 双向 IO-Coherent 硬件自证明 PASS (coh=1) 且未设 fuxi_fb_coh=0 时，
 *   GPU 写回已实时硬件嗅探 CPU 缓存，仅需 dmb ishld（免除每帧 10.7MB / 1.28GB/s dc civac，DPU 目标侧 cleanRange 严保不动）；
 * - 否则回退 dc civac + dsb sy 强制从 DRAM 重读，100% 0 花屏。 */
static inline void
invalidateRange(const void * ptr, size_t bytes)
{
#if defined(__arm64__) || defined(__aarch64__)
	if (ptr == nullptr || bytes == 0) {
		return;
	}
	if (gFuxiFbCoh != 0 && hakios_gpu_is_coherent != nullptr && hakios_gpu_is_coherent()) {
		__asm__ volatile ("dmb ishld" ::: "memory");
		return;
	}
	uintptr_t p = (uintptr_t) ptr & ~(uintptr_t) 63u;
	uintptr_t end = (uintptr_t) ptr + bytes;
	for (; p < end; p += 64u) {
		__asm__ volatile ("dc civac, %0" :: "r" (p) : "memory");
	}
	__asm__ volatile ("dsb sy" ::: "memory");
#else
	(void) ptr;
	(void) bytes;
#endif
}

/* CoreAnimation 前景叠加层 (layer > 0) Premultiplied BGRA8888 无分支 SWAR 并行 Alpha Over 混合（0 NEON/FP 寄存器） */
static inline uint32_t
alphaOver(uint32_t src, uint32_t dst)
{
	const uint32_t a = src >> 24;
	if (a == 0u) {
		return dst;
	}
	if (a == 255u) {
		return src;
	}
	const uint32_t inv = 255u - a;
	uint32_t rb = (dst & 0x00ff00ffu) * inv + 0x00800080u;
	rb = ((rb + ((rb >> 8) & 0x00ff00ffu)) >> 8) & 0x00ff00ffu;
	uint32_t g = ((dst >> 8) & 0xffu) * inv + 128u;
	g = (g + (g >> 8)) >> 8;
	const uint32_t rbSum = (src & 0x00ff00ffu) + rb;
	const uint32_t rbOv = rbSum & 0x01000100u;
	const uint32_t rbSat = (rbSum | (rbOv - (rbOv >> 8))) & 0x00ff00ffu;
	const uint32_t gSum = ((src >> 8) & 0xffu) + g;
	const uint32_t gOv = gSum & 0x100u;
	const uint32_t gSat = (gSum | (gOv - (gOv >> 8))) & 0xffu;
	return 0xff000000u | (gSat << 8) | rbSat;
}

/* 同 Alpha 双像素 64-bit SWAR 并行 Alpha Over（预计算 inv=255-a），加速整段常量半透明混叠且绝不碰 NEON/FP 寄存器 */
static inline uint64_t
alphaOver2SameAlphaInv(uint64_t src2, uint64_t dst2, uint64_t inv)
{
	uint64_t rb = (dst2 & 0x00ff00ff00ff00ffULL) * inv + 0x0080008000800080ULL;
	rb = ((rb + ((rb >> 8) & 0x00ff00ff00ff00ffULL)) >> 8) & 0x00ff00ff00ff00ffULL;
	uint64_t g = ((dst2 >> 8) & 0x000000ff000000ffULL) * inv + 0x0000008000000080ULL;
	g = ((g + ((g >> 8) & 0x000000ff000000ffULL)) >> 8) & 0x000000ff000000ffULL;
	const uint64_t rbSum = (src2 & 0x00ff00ff00ff00ffULL) + rb;
	const uint64_t rbOv = rbSum & 0x0100010001000100ULL;
	const uint64_t rbSat = (rbSum | (rbOv - (rbOv >> 8))) & 0x00ff00ff00ff00ffULL;
	const uint64_t gSum = ((src2 >> 8) & 0x000000ff000000ffULL) + g;
	const uint64_t gOv = gSum & 0x0000010000000100ULL;
	const uint64_t gSat = (gSum | (gOv - (gOv >> 8))) & 0x000000ff000000ffULL;
	return 0xff000000ff000000ULL | (gSat << 8) | rbSat;
}

static inline uint64_t
alphaOver2SameAlpha(uint64_t src2, uint64_t dst2, uint32_t a)
{
	return alphaOver2SameAlphaInv(src2, dst2, 255ULL - a);
}

/* 单行前景 alphaOver 4-态连续快路径：合并全透明/全不透明大块 memcpy，对连续同/异半透明片段零重复扫描直混至 L1 Cached 行 */
static inline void
alphaBlendSpan(uint32_t * __restrict dstRow, const uint32_t * __restrict srcRow,
    const uint32_t * __restrict bgSpan, int32_t sw, bool hasBg, bool writeAll)
{
	int32_t x = 0;

	if ((((uintptr_t) srcRow | (uintptr_t) dstRow | (uintptr_t) bgSpan) & 7u) == 0) {
		while (x + 1 < sw) {
			/* 1) 连续全透明 run (8px 步进) -> 合并为单次大块底图 memcpy */
			int32_t run = x;
			for (; run + 7 < sw; run += 8) {
				uint64_t q0, q1, q2, q3;
				memcpy(&q0, srcRow + run, sizeof(q0));
				memcpy(&q1, srcRow + run + 2, sizeof(q1));
				memcpy(&q2, srcRow + run + 4, sizeof(q2));
				memcpy(&q3, srcRow + run + 6, sizeof(q3));
				if (((q0 | q1 | q2 | q3) & 0xFF000000FF000000ULL) != 0) {
					break;
				}
			}
			if (run > x) {
				if (writeAll) {
					memcpy(dstRow + x, bgSpan + x, (size_t) (run - x) * 4);
				}
				x = run;
				continue;
			}
			/* 2) 连续全不透明 run (8px 步进) -> 合并为单次大块前景 memcpy */
			for (; run + 7 < sw; run += 8) {
				uint64_t q0, q1, q2, q3;
				memcpy(&q0, srcRow + run, sizeof(q0));
				memcpy(&q1, srcRow + run + 2, sizeof(q1));
				memcpy(&q2, srcRow + run + 4, sizeof(q2));
				memcpy(&q3, srcRow + run + 6, sizeof(q3));
				if (((q0 & q1 & q2 & q3) & 0xFF000000FF000000ULL) != 0xFF000000FF000000ULL) {
					break;
				}
			}
			if (run > x) {
				memcpy(dstRow + x, srcRow + x, (size_t) (run - x) * 4);
				x = run;
				continue;
			}
			/* 3) 连续半透明段：同 Alpha 整段预计算 inv 并行推进，异 Alpha 连续顺扫直至遇大段全0/全255 */
			unsigned pureRun = 0;
			for (; x + 1 < sw; x += 2) {
				uint64_t p0;
				memcpy(&p0, srcRow + x, sizeof(p0));
				const uint64_t am0 = p0 & 0xFF000000FF000000ULL;
				if (am0 == 0xFF000000FF000000ULL) {
					memcpy(dstRow + x, &p0, sizeof(p0));
					if (++pureRun >= 4u) {
						x += 2;
						break;
					}
					continue;
				}
				if (am0 == 0) {
					if (writeAll) {
						memcpy(dstRow + x, bgSpan + x, 8);
					}
					if (++pureRun >= 4u) {
						x += 2;
						break;
					}
					continue;
				}
				pureRun = 0;
				const uint32_t a0 = (uint32_t) (p0 >> 24) & 0xffu;
				const uint32_t a1 = (uint32_t) (p0 >> 56);
				if (a0 == a1) {
					const uint64_t inv = 255ULL - a0;
					const uint64_t matchMask = ((uint64_t) a0 << 24) | ((uint64_t) a0 << 56);
					uint64_t bg2;
					memcpy(&bg2, bgSpan + x, sizeof(bg2));
					uint64_t out2 = alphaOver2SameAlphaInv(p0, bg2, inv);
					memcpy(dstRow + x, &out2, sizeof(out2));
					x += 2;
					for (; x + 1 < sw; x += 2) {
						uint64_t pn;
						memcpy(&pn, srcRow + x, sizeof(pn));
						if ((pn & 0xFF000000FF000000ULL) != matchMask) {
							break;
						}
						memcpy(&bg2, bgSpan + x, sizeof(bg2));
						out2 = alphaOver2SameAlphaInv(pn, bg2, inv);
						memcpy(dstRow + x, &out2, sizeof(out2));
					}
					x -= 2;
				} else {
					const uint32_t sp0 = (uint32_t) p0;
					if (a0 == 0) {
						if (writeAll) dstRow[x] = bgSpan[x];
					} else {
						dstRow[x] = (a0 == 255u) ? sp0 : alphaOver(sp0, bgSpan[x]);
					}
					const uint32_t sp1 = (uint32_t) (p0 >> 32);
					if (a1 == 0) {
						if (writeAll) dstRow[x + 1] = bgSpan[x + 1];
					} else {
						dstRow[x + 1] = (a1 == 255u) ? sp1 : alphaOver(sp1, bgSpan[x + 1]);
					}
				}
			}
		}
	}
	for (; x < sw; x++) {
		const uint32_t sp = srcRow[x];
		const uint32_t a = sp >> 24;
		if (a == 0) {
			if (writeAll) dstRow[x] = bgSpan[x];
			continue;
		}
		dstRow[x] = (a == 255u) ? sp : alphaOver(sp, bgSpan[x]);
	}
	(void) hasBg;
}

static FuxiScanPosition
sampleFuxiScan(vm_offset_t intf, uint32_t height)
{
	auto regs = reinterpret_cast<volatile const uint32_t *>(intf);
	/* Retry an inconsistent sample without moving the copy into a different wait path. */
	for (unsigned attempt = 0; attempt < 3; ++attempt) {
		const uint32_t frame = regs[INTF_FRAME_COUNT / 4];
		const uint32_t line = regs[INTF_LINE_COUNT / 4];
		const uint32_t te = regs[kIntfTearReadLine / 4] & 0xffff;
		if (line <= height && te <= height && line + 4 >= te && te + 4 >= line &&
		    frame == regs[INTF_FRAME_COUNT / 4]) {
			return {frame, line, true};
		}
	}
	return {};
}

/*
 * ARM64 非临时流式显存拷贝（源 IOSurface -> WCOMB DPU 显存）：
 * - 使用通用寄存器 ldnp 绕过 L1/L2/L3 缓存分配，杜绝 120Hz 1.24 GB/s 拷贝每秒冲刷 8MB SoC L3/SLC 150 遍；
 * - 连续 4 对 stp 填满 64B Write-Combine 写合并行直冲 LPDDR5X，且全程不触碰 NEON/FP 寄存器，100% 内核安全；
 * - 非 16B 对齐或不足 64B 自动回退 memcpy；出口由 fuxiDpuCommitFrame 的 cleanRange/dsb sy 严格保序，0 花屏 0 撕裂。
 */
static inline void
streamCopyToWC(uint8_t * __restrict dst, const uint8_t * __restrict src, size_t bytes)
{
#if defined(__arm64__) || defined(__aarch64__)
	if (bytes >= 64u && ((((uintptr_t) dst) | ((uintptr_t) src)) & 15u) == 0u) {
		size_t blocks = bytes >> 6;
		while (blocks-- > 0u) {
			uint64_t a0, a1, a2, a3, a4, a5, a6, a7;
			__asm__ volatile(
			    "ldnp %0, %1, [%8, #0]\n\t"
			    "ldnp %2, %3, [%8, #16]\n\t"
			    "ldnp %4, %5, [%8, #32]\n\t"
			    "ldnp %6, %7, [%8, #48]\n\t"
			    "stp  %0, %1, [%9, #0]\n\t"
			    "stp  %2, %3, [%9, #16]\n\t"
			    "stp  %4, %5, [%9, #32]\n\t"
			    "stp  %6, %7, [%9, #48]\n\t"
			    : "=&r"(a0), "=&r"(a1), "=&r"(a2), "=&r"(a3),
			      "=&r"(a4), "=&r"(a5), "=&r"(a6), "=&r"(a7)
			    : "r"(src), "r"(dst)
			    : "memory");
			src += 64;
			dst += 64;
		}
		bytes &= 63u;
		while (bytes >= 16u) {
			uint64_t a0, a1;
			__asm__ volatile(
			    "ldnp %0, %1, [%2, #0]\n\t"
			    "stp  %0, %1, [%3, #0]\n\t"
			    : "=&r"(a0), "=&r"(a1)
			    : "r"(src), "r"(dst)
			    : "memory");
			src += 16;
			dst += 16;
			bytes -= 16;
		}
		if (bytes != 0u) {
			memcpy(dst, src, bytes);
		}
		return;
	}
#endif
	memcpy(dst, src, bytes);
}

void
IOMobileFramebuffer::drawHdrCompatRows(const RowJob * job, int32_t y0, int32_t y1)
{
	const int32_t sy = job->sy, sh = job->sh;
	const int32_t py0 = job->py0, dstSpanH = job->py1 - job->py0;
	const int32_t cx0 = job->cx0, cx1 = job->cx1;
	const uint32_t fmt = job->hdrFmt;
	const uint32_t planeCount = job->hdrPlaneCount;
	const uint32_t yStride = job->stride;
	const uint32_t uvStride = job->hdrUvStride;
	const uint32_t uvW = job->hdrUvW;
	const uint32_t uvH = job->hdrUvH;
	const uint32_t ycbcrMat = job->hdrYcbcrMat;
	const uint8_t * yPlane = job->pixels;
	const uint8_t * uvPlane = job->hdrUvPlane;
	uint8_t * dstBase = job->dstBase;
	const uint32_t dstRowBytes = job->dstRowBytes;
	const uint32_t * colMap = fColumn;
	const bool alphaBlend = job->alphaBlend;

	if (dstSpanH <= 0 || cx1 <= cx0 || yPlane == nullptr || dstBase == nullptr || colMap == nullptr) {
		return;
	}
	if (y0 < 0) y0 = 0;
	if ((uint32_t) y1 > fPanelHeight) y1 = (int32_t) fPanelHeight;
	if (y0 >= y1) {
		return;
	}
	/* 6 核按当前条带只失效自身读取的源行（coh=1 时退化为单条 dmb ishld，0 额外开销） */
	if (job->invalSrc) {
		int32_t r0 = sy + (int32_t)(((int64_t)(y0 - py0) * sh) / dstSpanH);
		int32_t r1 = sy + (int32_t)(((int64_t)(y1 - 1 - py0) * sh) / dstSpanH) + 1;
		if (r0 < sy) r0 = sy;
		if (r1 > sy + sh) r1 = sy + sh;
		if (r0 < r1) {
			invalidateRange(yPlane + (size_t) r0 * yStride, (size_t)(r1 - r0) * yStride);
			if (planeCount == 2u && uvPlane != nullptr) {
				uint32_t u0 = (uint32_t) r0 >> 1;
				uint32_t u1 = ((uint32_t)(r1 - 1) >> 1) + 1u;
				if (u1 > uvH) u1 = uvH;
				if (u0 < u1) {
					invalidateRange(uvPlane + (size_t) u0 * uvStride, (size_t)(u1 - u0) * uvStride);
				}
			}
		}
	}

	int32_t lastSrcY = -1;
	const uint32_t * lastOutRow = nullptr;
	const size_t spanBytes = (size_t)(cx1 - cx0) * sizeof(uint32_t);

	for (int32_t py = y0; py < y1; py++) {
		int32_t srcY = sy + (int32_t)(((int64_t)(py - py0) * sh) / dstSpanH);
		if (srcY < sy) srcY = sy;
		if (srcY >= sy + sh) srcY = sy + sh - 1;
		uint32_t * outRow = (uint32_t *)(dstBase + (size_t) py * dstRowBytes);
		/* 竖向放大重复行：无 alpha 混合时直接整行 memcpy 复用上一已转目标行 */
		if (!alphaBlend && srcY == lastSrcY && lastOutRow != nullptr) {
			memcpy(outRow + cx0, lastOutRow + cx0, spanBytes);
			continue;
		}
		if (planeCount == 2u) {
			uint32_t cy = (uint32_t) srcY >> 1;
			if (cy >= uvH) cy = uvH - 1u;
			miniHdrSampleYcbcr420Span(fmt, ycbcrMat,
			    yPlane + (size_t) srcY * yStride,
			    uvPlane + (size_t) cy * uvStride, uvW,
			    colMap, cx0, cx1, outRow);
		} else if (fmt == MINI_FOURCC_RGHA) {
			miniHdrSampleRghaSpan(yPlane + (size_t) srcY * yStride,
			    colMap, cx0, cx1, alphaBlend, outRow);
		} else {
			miniHdrSampleRgb10Span(fmt, yPlane + (size_t) srcY * yStride,
			    colMap, cx0, cx1, alphaBlend, outRow);
		}
		lastSrcY = srcY;
		lastOutRow = outRow;
	}
}

void
IOMobileFramebuffer::drawRows(const RowJob * job, unsigned share, int32_t y0, int32_t y1, uint32_t * blendRow)
{
	if (job->hdrMode) {
		drawHdrCompatRows(job, y0, y1);
		return;
	}
	const uint8_t * pixels = job->pixels;
	uint32_t stride = job->stride;
	uint8_t * dstBase = job->dstBase ? job->dstBase : fBase;
	uint32_t dstRowBytes = job->dstRowBytes ? job->dstRowBytes : fRowBytes;
	int32_t sx = job->sx, sy = job->sy, sw = job->sw, sh = job->sh;
	int32_t px0 = job->px0, py0 = job->py0, px1 = job->px1, py1 = job->py1, cx0 = job->cx0, cx1 = job->cx1;
	bool filter = job->filter;
	const bool trace = job->scanTraceIntf != 0 && y0 >= 0 && y0 < y1 && (uint32_t) y1 <= fPanelHeight;
	FuxiScanPosition before{};
	if (trace) {
		before = sampleFuxiScan(job->scanTraceIntf, fPanelHeight);
	}

	const bool hasBg = job->bgBase != nullptr && job->bgRowBytes != 0;
	int32_t lastSrcY = -1;
	const uint32_t * lastDstRow = nullptr;

	/* 6 核并行失效当前条带对应的源 IOSurface 缓存行，彻底根治抖音单缓冲/复用表面 CPU-GPU 缓存混叠发闪 */
	if (job->invalSrc && pixels != nullptr && stride != 0 && sh > 0) {
		int32_t cy0 = y0 < 0 ? 0 : y0;
		int32_t cy1 = y1 > (int32_t) fPanelHeight ? (int32_t) fPanelHeight : y1;
		if (cy0 < cy1) {
			int32_t srcY0, srcY1;
			if (job->unscaled) {
				srcY0 = sy + cy0 - py0;
				srcY1 = sy + cy1 - py0;
			} else {
				int32_t pySpan = py1 - py0;
				if (pySpan > 0) {
					int32_t r0 = (int32_t) ((int64_t) (cy0 - py0) * sh / pySpan) - 1;
					int32_t r1 = (int32_t) (((int64_t) (cy1 - py0) * sh + pySpan - 1) / pySpan) + 2;
					srcY0 = sy + (r0 < 0 ? 0 : r0);
					srcY1 = sy + (r1 > sh ? sh : r1);
				} else {
					srcY0 = sy;
					srcY1 = sy + sh;
				}
			}
			if (srcY0 < sy) srcY0 = sy;
			if (srcY1 > sy + sh) srcY1 = sy + sh;
			if (srcY0 < srcY1) {
				invalidateRange(pixels + (size_t) srcY0 * stride, (size_t) (srcY1 - srcY0) * stride);
			}
		}
	}

	/* 全宽连续无缩放直写（如 blitNativeFrame -> fBase，1080*4 == 4320 == fRowBytes）：合并为单次大块流式非临时拷贝，免冲刷 L3/SLC 并最大化 WC 写合并 */
	if (job->unscaled && !job->alphaBlend && !fDiff &&
	    sx == 0 && px0 == 0 && sw > 0 && (uint32_t) sw * 4 == stride && stride == dstRowBytes) {
		int32_t cy0 = y0 < 0 ? 0 : y0;
		int32_t cy1 = y1 > (int32_t) fPanelHeight ? (int32_t) fPanelHeight : y1;
		if (cy0 < cy1) {
			const uint8_t * srcStart = pixels + (size_t) (sy + cy0 - py0) * stride;
			uint8_t * dstStart = dstBase + (size_t) cy0 * dstRowBytes;
			streamCopyToWC(dstStart, srcStart, (size_t) (cy1 - cy0) * stride);
		}
	} else for (int32_t y = y0; y < y1; y++) {
		const uint32_t * from;
		uint32_t * to;

		if (y < 0 || (uint32_t) y >= fPanelHeight) {
			continue;
		}
		to = (uint32_t *) (dstBase + (size_t) y * dstRowBytes);
		const uint32_t * __restrict bgRow = hasBg ? (const uint32_t *) (job->bgBase + (size_t) y * job->bgRowBytes) : nullptr;
		if (job->unscaled) {
			/* not scaled at all */
			const uint32_t * __restrict srcRow = (const uint32_t *) (pixels + (size_t) (sy + y - py0) * stride + (size_t) sx * 4);
			if (!job->alphaBlend) {
				streamCopyToWC((uint8_t *) (to + px0), (const uint8_t *) srcRow, (size_t) sw * 4);
			} else {
				/* 抖音等 App 前景 UI 层：硬件预取下一行 + 4-态连续快路径；wcDst 时先混入 L1 1KiB wcChunk 再满 64B 流式冲入 WCOMB */
				if (y + 1 < y1) {
					__builtin_prefetch((const uint8_t *) srcRow + stride, 0, 0);
					if (hasBg) {
						__builtin_prefetch((const uint8_t *) bgRow + job->bgRowBytes, 0, 0);
					}
				}
				uint32_t * __restrict dstRow = to + px0;
				const uint32_t * __restrict bgSpan = hasBg ? (bgRow + px0) : dstRow;
				if (job->wcDst && hasBg) {
					alignas(16) uint32_t wcChunk[256];
					for (int32_t baseX = 0; baseX < sw; baseX += 256) {
						const int32_t chunkW = (sw - baseX > 256) ? 256 : (sw - baseX);
						alphaBlendSpan(wcChunk, srcRow + baseX, bgSpan + baseX, chunkW, true, true);
						streamCopyToWC((uint8_t *) (dstRow + baseX), (const uint8_t *) wcChunk, (size_t) chunkW * 4);
					}
				} else {
					alphaBlendSpan(dstRow, srcRow, bgSpan, sw, hasBg, hasBg);
				}
			}
			continue;
		}
		int32_t srcY = -1;
		if (filter) {
			int64_t at = sample_at(y - py0, sh, py1 - py0);
			uint32_t row = (uint32_t) (at >> 8), weight = (uint32_t) (at & 255);
			const uint32_t * __restrict upper = (const uint32_t *) (pixels + (size_t) (sy + row) * stride) + sx;

			if (weight == 0 || row + 1 >= (uint32_t) sh) {
				from = upper;
			} else {
				const uint32_t * __restrict lower = (const uint32_t *) (pixels + (size_t) (sy + row + 1) * stride) + sx;
				uint32_t * __restrict mixed = blendRow;
				uint32_t first = fColumn[cx0];
				uint32_t last = fColumn[cx1 - 1] + 1 < (uint32_t) sw ? fColumn[cx1 - 1] + 1 : fColumn[cx1 - 1];
				uint32_t c = first;

				/* MiniIOSurface 内核映射为 Cached RAM，直接读取 upper/lower 省去每帧 2 次 11MB memcpy！ */
				for (; c + 3 <= last; c += 4) {
					mixed[c]     = blend(upper[c],     lower[c],     weight);
					mixed[c + 1] = blend(upper[c + 1], lower[c + 1], weight);
					mixed[c + 2] = blend(upper[c + 2], lower[c + 2], weight);
					mixed[c + 3] = blend(upper[c + 3], lower[c + 3], weight);
				}
				for (; c <= last; c++) {
					mixed[c] = blend(upper[c], lower[c], weight);
				}
				from = blendRow;
			}
		} else {
			srcY = sy + (int32_t) ((int64_t) (y - py0) * sh / (py1 - py0));
			if (!job->alphaBlend && (!fDiff || job->preScale) && srcY == lastSrcY && lastDstRow != nullptr) {
				/* 视频底图垂直放大 (如 796x645 -> 1080x2400) 平均每 3.7 行共用同一源行，直接 L1 复用上一行，提速 3.5x！ */
				memcpy(to + cx0, lastDstRow + cx0, (size_t) (cx1 - cx0) * 4);
				continue;
			}
			from = (const uint32_t *) (pixels + (size_t) srcY * stride);
		}
		if (fDiff && !job->preScale) {
			for (int32_t x = cx0; x < cx1; x++) {
				uint32_t value = filter ? blend(from[fColumn[x]], from[fColumn[x] + (fColumnWeight[x] != 0)], fColumnWeight[x]) :
				    from[fColumn[x]];

				if (to[x] != value) {
					fDiffPixels++;
					fDiffLeft = (uint32_t) x < fDiffLeft ? (uint32_t) x : fDiffLeft;
					fDiffRight = (uint32_t) x > fDiffRight ? (uint32_t) x : fDiffRight;
					fDiffTop = (uint32_t) y < fDiffTop ? (uint32_t) y : fDiffTop;
					fDiffBottom = (uint32_t) y > fDiffBottom ? (uint32_t) y : fDiffBottom;
				}
			}
		}
		if (filter) {
			const uint32_t * __restrict column = fColumn + cx0;
			const uint16_t * __restrict weights = fColumnWeight + cx0;
			uint32_t * __restrict out = to + cx0;
			uint32_t i = 0, n = (uint32_t) (cx1 - cx0);

			if (!job->alphaBlend) {
				/* 保留尾部 1..4 像素走安全分支，确保 c == sw - 1 时绝不越界读 from[sw] */
				for (; i + 4 < n; i += 4) {
					uint32_t c0 = column[i],     c1 = column[i + 1];
					uint32_t c2 = column[i + 2], c3 = column[i + 3];
					out[i]     = blend(from[c0], from[c0 + 1], weights[i]);
					out[i + 1] = blend(from[c1], from[c1 + 1], weights[i + 1]);
					out[i + 2] = blend(from[c2], from[c2 + 1], weights[i + 2]);
					out[i + 3] = blend(from[c3], from[c3 + 1], weights[i + 3]);
				}
				for (; i < n; i++) {
					uint32_t c = column[i], w = weights[i];
					out[i] = w == 0 ? from[c] : blend(from[c], from[c + 1], w);
				}
			} else {
				const uint32_t * __restrict bgSpan = hasBg ? (bgRow + cx0) : out;
				for (; i < n; i++) {
					uint32_t c = column[i], w = weights[i];
					uint32_t px = w == 0 ? from[c] : blend(from[c], from[c + 1], w);
					uint32_t a = px >> 24;
					if (a == 0) {
						if (hasBg) out[i] = bgSpan[i];
						continue;
					}
					out[i] = (a == 255u) ? px : alphaOver(px, bgSpan[i]);
				}
			}
		} else if (!job->alphaBlend) {
			const uint32_t * __restrict column = fColumn;
			int32_t x = cx0;
			for (; x + 3 < cx1; x += 4) {
				to[x]     = from[column[x]];
				to[x + 1] = from[column[x + 1]];
				to[x + 2] = from[column[x + 2]];
				to[x + 3] = from[column[x + 3]];
			}
			for (; x < cx1; x++) {
				to[x] = from[column[x]];
			}
			lastSrcY = srcY;
			lastDstRow = to;
		} else {
			/* 抖音/视频前景 UI 层：先 64-bit 线性顺扫源行 Alpha，整行全透明直接跳过 column 间接寻址，提速 3x！ */
			const uint32_t * __restrict srcSpan = from + sx;
			uint64_t rowAlpha = 0;
			int32_t k = 0;
			if (((uintptr_t) srcSpan & 7u) == 0) {
				for (; k + 7 < sw; k += 8) {
					uint64_t q0, q1, q2, q3;
					memcpy(&q0, srcSpan + k, 8);
					memcpy(&q1, srcSpan + k + 2, 8);
					memcpy(&q2, srcSpan + k + 4, 8);
					memcpy(&q3, srcSpan + k + 6, 8);
					rowAlpha |= (q0 | q1 | q2 | q3);
					if ((rowAlpha & 0xFF000000FF000000ULL) != 0) {
						break;
					}
				}
			}
			if ((rowAlpha & 0xFF000000FF000000ULL) == 0) {
				for (; k < sw; k++) {
					if (srcSpan[k] & 0xFF000000u) {
						rowAlpha = 0xFF00000000000000ULL;
						break;
					}
				}
			}
			if ((rowAlpha & 0xFF000000FF000000ULL) == 0) {
				if (hasBg) {
					memcpy(to + cx0, bgRow + cx0, (size_t) (cx1 - cx0) * 4);
				}
				continue;
			}
			const uint32_t * __restrict column = fColumn;
			const uint32_t * __restrict bgSpan = hasBg ? bgRow : to;
			int32_t x = cx0;
			for (; x + 3 < cx1; x += 4) {
				uint32_t p0 = from[column[x]],     p1 = from[column[x + 1]];
				uint32_t p2 = from[column[x + 2]], p3 = from[column[x + 3]];
				if (((p0 | p1 | p2 | p3) & 0xFF000000u) == 0) {
					if (hasBg) {
						memcpy(to + x, bgSpan + x, 16);
					}
					continue;
				}
				if (((p0 & p1 & p2 & p3) & 0xFF000000u) == 0xFF000000u) {
					to[x]     = p0;
					to[x + 1] = p1;
					to[x + 2] = p2;
					to[x + 3] = p3;
					continue;
				}
				uint32_t a0 = p0 >> 24;
				if (a0 == 0) { if (hasBg) to[x] = bgSpan[x]; }
				else { to[x] = (a0 == 255u) ? p0 : alphaOver(p0, bgSpan[x]); }
				uint32_t a1 = p1 >> 24;
				if (a1 == 0) { if (hasBg) to[x + 1] = bgSpan[x + 1]; }
				else { to[x + 1] = (a1 == 255u) ? p1 : alphaOver(p1, bgSpan[x + 1]); }
				uint32_t a2 = p2 >> 24;
				if (a2 == 0) { if (hasBg) to[x + 2] = bgSpan[x + 2]; }
				else { to[x + 2] = (a2 == 255u) ? p2 : alphaOver(p2, bgSpan[x + 2]); }
				uint32_t a3 = p3 >> 24;
				if (a3 == 0) { if (hasBg) to[x + 3] = bgSpan[x + 3]; }
				else { to[x + 3] = (a3 == 255u) ? p3 : alphaOver(p3, bgSpan[x + 3]); }
			}
			for (; x < cx1; x++) {
				uint32_t px = from[column[x]];
				uint32_t a = px >> 24;
				if (a == 0) {
					if (hasBg) to[x] = bgSpan[x];
					continue;
				}
				to[x] = (a == 255u) ? px : alphaOver(px, bgSpan[x]);
			}
		}
	}
	if (trace) {
		const auto after = sampleFuxiScan(job->scanTraceIntf, fPanelHeight);
		const auto overlap = fuxiScanOverlap(before, after, (uint32_t) y0, (uint32_t) y1);
		job->rowScans[share] = fuxiFirstWholeScan(before, after, (uint32_t) y0, (uint32_t) y1);
		__atomic_fetch_add(&fStatFuxiScanWrites, 1, __ATOMIC_RELAXED);
		if (overlap == FuxiScanOverlap::Indeterminate) {
			__atomic_fetch_add(&fStatFuxiScanUnknown, 1, __ATOMIC_RELAXED);
		} else if (overlap == FuxiScanOverlap::Overlap &&
		    __atomic_fetch_add(&fStatFuxiScanOverlaps, 1, __ATOMIC_RELAXED) < 8) {
			IOLog("[DEBUG-fuxi-scan-write] swap=%u rows=%d..%d from=%u/%u to=%u/%u\n",
			    job->scanTraceSwap, y0, y1, before.frame, before.line, after.frame, after.line);
		}
	}
}

void
IOMobileFramebuffer::recordFuxiWholeScan(const RowJob * job, unsigned count)
{
	if (job->scanTraceIntf == 0) {
		return;
	}
	fStatFuxiWholeScans++;
	switch (fuxiWholeScan(job->rowScans, count)) {
		case FuxiWholeScan::SameFrame:
			break;
		case FuxiWholeScan::SplitFrame:
			if (fStatFuxiSplitFrames++ < 8) {
				IOLog("[DEBUG-fuxi-scan-frame] swap=%u shares=%u split=1\n", job->scanTraceSwap, count);
			}
			break;
		case FuxiWholeScan::Unknown:
			fStatFuxiWholeUnknown++;
			break;
	}
}

static FuxiMisrSample
readFuxiMisr(vm_offset_t intf, uint32_t height)
{
	auto regs = reinterpret_cast<volatile const uint32_t *>(intf);
	const auto scan = sampleFuxiScan(intf, height);
	const uint32_t control = regs[kIntfMisrControl / 4];
	const uint32_t checksum = regs[kIntfMisrSignature / 4];
	const bool valid = scan.stable && (control & (kMisrEnable | kMisrValid)) == (kMisrEnable | kMisrValid) &&
	    scan.frame == regs[INTF_FRAME_COUNT / 4] && checksum == regs[kIntfMisrSignature / 4];
	return {scan, checksum, valid};
}

/* The panel restore path drains fuxiMisrLock before releasing the maps. Status
 * bits may already be latched, so sample raw values without acknowledging them. */
static void
traceFuxiLink(uint32_t swapID, vm_offset_t intf, const FuxiScanPosition &position)
{
	if (!gFuxiLinkStatus) {
		return;
	}
	IOLockLock(fuxiMisrLock);
	if (!__atomic_load_n(&fuxiPanel120Active, __ATOMIC_ACQUIRE) || !fuxiPanelMdpMap) {
		IOLockUnlock(fuxiMisrLock);
		return;
	}
	auto dpu = reinterpret_cast<volatile const uint32_t *>(
	    fuxiPanelMdpMap->getVirtualAddress() + (kFuxiMdp & 0x3fff));
	auto dsi = reinterpret_cast<volatile const uint32_t *>(fuxiPanelDsiMap->getVirtualAddress());
	auto regs = reinterpret_cast<volatile const uint32_t *>(intf);
	const uint32_t te = regs[kIntfTearReadLine / 4] & 0xffff;
	const uint32_t irq = dpu[kDpuTop0Status / 4], enabled = dpu[kDpuTop0Enable / 4];
	const uint32_t dsiStatus = dsi[kFuxiDsiStatus / 4], fifo = dsi[kFuxiDsiFifo / 4];
	const uint32_t after = regs[INTF_FRAME_COUNT / 4];
	const auto stamp = micros(mach_absolute_time());
	IOLockUnlock(fuxiMisrLock);
	IOLog("[DEBUG-fuxi-link] swap=%u at_us=%llu frame=%u line=%u te=%u irq=%08x "
	    "en=%08x status=%08x fifo=%08x stable=%u\n",
	    swapID, stamp, position.frame, position.line, te, irq, enabled, dsiStatus, fifo,
	    static_cast<unsigned>(position.stable && after == position.frame));
}

/* Hold two adjacent native swaps separately. A signature outside the two
 * settled references can reveal a mixed transition without knowing the CRC polynomial. */
void
IOMobileFramebuffer::recordFuxiMisrReference(uint32_t swapID, FuxiMisrSample initial)
{
	const bool second = fFuxiMisrPairs != 0 && fFuxiMisrAnchor + 1 == fSwapsShown;
	if (!second && (fFuxiMisrSamples % 100 != 0 || fFuxiMisrPairs >= 7)) {
		return;
	}
	if (initial.position.line >= fPanelHeight / 2) {
		return;
	}
	if (!second) {
		fFuxiMisrAnchor = fSwapsShown;
		fFuxiMisrPairs++;
	}

	const auto start = mach_absolute_time();
	const auto deadline = start + 4 * fBeamPeriod;
	uint32_t seen = 0;
	uint32_t lastChecksum = initial.checksum;
	auto sample = initial;
	do {
		if (sample.valid) {
			const auto & position = sample.position;
			const uint32_t advance = position.frame - initial.position.frame;
			if (advance > 3) {
				break;
			}
			const uint32_t bit = 1u << advance;
			const bool early = position.line < fPanelHeight / 2;
			if ((early && !(seen & bit)) || sample.checksum != lastChecksum) {
				IOLog("[DEBUG-fuxi-intf-ref] pair=%u part=%u swap=%u ordinal=%u at_us=%llu "
				    "frame=%u line=%u step=%u crc=%08x\n", fFuxiMisrPairs, (unsigned) second,
				    swapID, fSwapsShown, micros(mach_absolute_time()), position.frame, position.line,
				    advance, sample.checksum);
				lastChecksum = sample.checksum;
			}
			if (early) {
				seen |= bit;
				if (advance == 3) {
					break;
				}
			}
		}
		IOSleep(1);
		sample = readFuxiMisr(fBeamIntf, fPanelHeight);
	} while (mach_absolute_time() < deadline && __atomic_load_n(&fuxiMisrArmed, __ATOMIC_ACQUIRE));
	IOLog("[DEBUG-fuxi-intf-ref] pair=%u part=%u swap=%u early=%#x hold_us=%llu\n",
	    fFuxiMisrPairs, (unsigned) second, swapID, seen, micros(mach_absolute_time() - start));
}

void
IOMobileFramebuffer::recordFuxiMisr(uint32_t swapID)
{
	if (!__atomic_load_n(&fuxiPanel120Active, __ATOMIC_RELAXED)) {
		return;
	}
	if (!fTriedFuxiMisr) {
		fTriedFuxiMisr = true;
		if (!startFuxiMisr(fBeamIntf)) {
			return;
		}
	}
	if (!__atomic_load_n(&fuxiMisrArmed, __ATOMIC_ACQUIRE)) {
		return;
	}
	const auto sample = readFuxiMisr(fBeamIntf, fPanelHeight);
	traceFuxiLink(swapID, fBeamIntf, sample.position);
	if (sample.valid) {
		fFuxiMisrSamples++;
		IOLog("[DEBUG-fuxi-intf-crc] swap=%u frame=%u line=%u crc=%08x\n",
		    swapID, sample.position.frame, sample.position.line, sample.checksum);
		if (gFuxiMisrReference) {
			recordFuxiMisrReference(swapID, sample);
		}
	} else {
		fFuxiMisrInvalid++;
	}
}

/* A helper of the scaling (fb_threads): waits for rows to do, does them, says so. */
void
IOMobileFramebuffer::helperMain(void * self, wait_result_t result __unused)
{
	IOMobileFramebuffer * fb = (IOMobileFramebuffer *) self;
	unsigned index;
	uint64_t done = 0;

	IOLockLock(fb->fHelperLock);
	index = fb->fHelpersStarted++;
	IOLockUnlock(fb->fHelperLock);
	for (;;) {
		const RowJob * job;
		int32_t rows, y0, y1;
		uint32_t * blend;

		IOLockLock(fb->fHelperLock);
		while (fb->fHelperGeneration == done) {
			IOLockSleep(fb->fHelperLock, &fb->fHelperGeneration, THREAD_UNINT);
		}
		done = fb->fHelperGeneration;
		job = fb->fHelperJob;
		IOLockUnlock(fb->fHelperLock);
		/* share index + 1 of fThreads (the presenter takes share 0) */
		rows = job->ry1 - job->ry0;
		y0 = job->ry0 + (int32_t) ((int64_t) rows * (index + 1) / fb->fThreads);
		y1 = job->ry0 + (int32_t) ((int64_t) rows * (index + 2) / fb->fThreads);
		blend = fb->fHelperBlend[index];
		if (job->preScale) {
			fb->drawRows(job, index + 1, y0, y1, blend);
		} else {
			fb->beamWait(job, y1);
			uint64_t began = mach_absolute_time();

			fb->drawRows(job, index + 1, y0, y1, blend);
			fb->beamShareDone(job, index + 1, y0, y1, began);
		}
		IOLockLock(fb->fHelperLock);
		fb->fHelpersBusy--;
		if (fb->fHelpersBusy == 0) {
			IOLockWakeup(fb->fHelperLock, &fb->fHelpersBusy, true);
		}
		IOLockUnlock(fb->fHelperLock);
	}
}

/* Command mode can finish fetching pixels while the panel is still in the same TE period. */
static void
traceFuxiScanClock(vm_offset_t intf)
{
	IOMemoryMap *dsi = mapPanelRegisters(kFuxiDsi0);
	if (dsi == NULL) {
		IOLog("[DEBUG-fuxi-scanclock] DSI register map unavailable\n");
		return;
	}
	auto regs = reinterpret_cast<volatile const uint32_t *>(intf);
	auto status = reinterpret_cast<volatile const uint32_t *>(dsi->getVirtualAddress() + kFuxiDsiStatus);
	struct ScanSample {
		uint32_t at, frame, line, te, busy;
		bool stable;
	} samples[64];
	uint64_t interval;
	nanoseconds_to_absolutetime(500 * NSEC_PER_USEC, &interval);
	const auto origin = mach_absolute_time();
	auto next = origin;
	for (auto &sample : samples) {
		if (mach_absolute_time() < next) {
			clock_delay_until(next);
		}
		sample.frame = regs[INTF_FRAME_COUNT / 4];
		sample.line = regs[INTF_LINE_COUNT / 4];
		sample.te = regs[kIntfTearReadLine / 4] & 0xffff;
		sample.busy = *status & 0x1f;
		sample.stable = sample.frame == regs[INTF_FRAME_COUNT / 4];
		sample.at = (uint32_t) micros(mach_absolute_time() - origin);
		next += interval;
	}
	dsi->release();
	for (const auto &sample : samples) {
		IOLog("[DEBUG-fuxi-scanclock] us=%u frame=%u line=%u te=%u busy=%#x stable=%u\n",
		    sample.at, sample.frame, sample.line, sample.te, sample.busy, (unsigned) sample.stable);
	}
}

/* fb_beam: whether the interface's counters count as they should, and how many lines and how long a scan is. */
void
IOMobileFramebuffer::beamProbeMain(void * self, wait_result_t result __unused)
{
	((IOMobileFramebuffer *) self)->beamProbe();
}

void
IOMobileFramebuffer::beamProbe(void)
{
	vm_offset_t intf;
	uint32_t first, frames, line, lines = 0, smallest = ~0u;
	uint64_t began, ended, until;

	/* startFuxiPanel120() already verified the panel and fetch cadence during start(). */
	if (!__atomic_load_n(&fuxiPanel120Active, __ATOMIC_RELAXED)) {
		IOSleep(60000);
	}
	intf = panelInterface();
	if (intf == 0) {
		IOLog("MiniIOMobileFramebuffer: fb_beam: no display interface known for this SoC (fb_intf=): frames stay on their beat\n");
		return;
	}
	const bool fuxiAutoRefresh = gFuxiPanelBeam && (gIntfPhysical == 0 || gIntfPhysical == kFuxiIntf1) &&
	    (*(volatile const uint32_t *)(intf + kIntfTearEnable) & 1) &&
	    (*(volatile const uint32_t *)(intf + kIntfAutoRefresh) & 0x80000000U);
	if (!fuxiAutoRefresh && !(*(volatile uint32_t *)(intf + INTF_TIMING_ENGINE_EN) & 1)) {
		IOLog("MiniIOMobileFramebuffer: fb_beam: the interface's timing engine is off: frames stay on their beat\n");
		return;
	}
	/* a whole number of scans, from one frame's start to another's */
	first = *(volatile uint32_t *)(intf + INTF_FRAME_COUNT);
	nanoseconds_to_absolutetime(100 * NSEC_PER_MSEC, &until);
	until += mach_absolute_time();
	while (*(volatile uint32_t *)(intf + INTF_FRAME_COUNT) == first && mach_absolute_time() < until) {
	}
	began = mach_absolute_time();
	first = *(volatile uint32_t *)(intf + INTF_FRAME_COUNT);
	nanoseconds_to_absolutetime(50 * NSEC_PER_MSEC, &until);
	until += began;
	while (mach_absolute_time() < until) {
		line = *(volatile uint32_t *)(intf + INTF_LINE_COUNT);
		lines = line > lines ? line : lines;
		smallest = line < smallest ? line : smallest;
	}
	IOSleep(450);
	frames = *(volatile uint32_t *)(intf + INTF_FRAME_COUNT);
	nanoseconds_to_absolutetime(100 * NSEC_PER_MSEC, &until);
	until += mach_absolute_time();
	while (*(volatile uint32_t *)(intf + INTF_FRAME_COUNT) == frames && mach_absolute_time() < until) {
	}
	ended = mach_absolute_time();
	frames = *(volatile uint32_t *)(intf + INTF_FRAME_COUNT) - first;
	if (frames == 0 || lines < fPanelHeight || lines > fPanelHeight * 2 || smallest > fPanelHeight / 4) {
		IOLog("MiniIOMobileFramebuffer: fb_beam: the interface's counters do not count as they should (%u frames, lines %u to %u): "
		    "frames stay on their beat\n", frames, smallest, lines);
		return;
	}
	fBeamLines = lines + 1;
	fBeamPeriod = (ended - began) / frames;
	absolutetime_to_nanoseconds(fBeamPeriod, &began);
	IOLog("MiniIOMobileFramebuffer: fb_beam: the panel's scan is %u lines, %llu us (%s): frames are written behind it from now on\n",
	    fBeamLines, began / NSEC_PER_USEC, fuxiAutoRefresh ? "command autorefresh" : "video timing");
	__atomic_store_n(&gFuxiFlipBeamLines, fBeamLines, __ATOMIC_RELAXED);
	__atomic_store_n(&gFuxiFlipBeamPeriodUs, (uint32_t)(began / NSEC_PER_USEC), __ATOMIC_RELAXED);
	__atomic_store_n(&gFuxiFlipBeamIntf, intf, __ATOMIC_RELEASE);
	__atomic_store_n(&fBeamIntf, intf, __ATOMIC_RELEASE);
	/* 在 backboardd 启动前立刻回写精确硬件周期至 IOMFBDisplayRefresh，实现 CoreAnimation/VSync/TE 三钟同频锁相 */
	if (__atomic_load_n(&fuxiPanel120Active, __ATOMIC_RELAXED)) {
		publishRefresh();
	}
	if (fuxiAutoRefresh && gFuxiScrollTrace) {
		traceFuxiScanClock(intf);
	}
}

/* When the next scan the frame can be whole for begins: the first share has to be written before that scan reaches it. */
uint64_t
IOMobileFramebuffer::beamNextScan(uint64_t now)
{
	uint32_t line = *(volatile uint32_t *)(fBeamIntf + INTF_LINE_COUNT);
	uint64_t scan = now - fBeamPeriod * (line < fBeamLines ? line : fBeamLines - 1) / fBeamLines + fBeamPeriod;
	/*
	 * The first share is written from its top down about as fast as the scan reads it, so it may begin just before the
	 * scan does: by what it takes longer than the scan takes over the same rows, and a little.
	 * 统一保持 fBeamPeriod/16 (~516us) 安全余量，防止抖音多图层高负载切换时 Share 0 临界追尾 (close>0)。
	 */
	uint64_t over = fThreads != 0 ? fBeamPeriod / fThreads : 0;
	uint64_t pad = fBeamPeriod / 16;
	uint64_t margin = (fBeamShare > over ? fBeamShare - over : 0) + pad;
	bool missed = false;

	if (now + margin > scan) {
		scan += fBeamPeriod;
		missed = true;
	}
	/* (one frame a scan: the last frame's scan has its own) */
	while (fBeamScan != 0 && scan < fBeamScan + fBeamPeriod / 2) {
		scan += fBeamPeriod;
	}
	fStatScans++;
	fStatScansMissed += missed;
	return scan;
}

/* 石英钟级硬件扫描线平滑锁相 PLL VSync：
 * 1) 前后夹读 INTF_FRAME_COUNT 消除跨帧 2400->0 回绕毛刺；
 * 2) 稳态下以精确 fBeamPeriod 等步进 + 1/4 低通滤波锚定 TE - 11/16*period (~5.68ms)，
 *    既永久防漂移又确保传给 CoreAnimation 的 VSync 间隔平滑如石英钟、彻底消除滑动微顿挫与顶帧抽搐。 */
uint64_t
IOMobileFramebuffer::nextBeamVSync(uint64_t now, uint64_t lastVSync)
{
	vm_offset_t intf = __atomic_load_n(&fBeamIntf, __ATOMIC_ACQUIRE);
	uint64_t period = fBeamPeriod;
	uint32_t lines = fBeamLines;

	if (intf == 0 || period == 0 || lines == 0 ||
	    __atomic_load_n(&fuxiPanelHwSleeping, __ATOMIC_ACQUIRE) ||
	    __atomic_load_n(&fuxiLitAutoPaused, __ATOMIC_ACQUIRE)) {
		return 0;
	}
	auto regs = reinterpret_cast<volatile const uint32_t *>(intf);
	uint32_t line = 0;
	uint64_t sampleNow = now;
	for (unsigned attempt = 0; attempt < 4u; attempt++) {
		const uint32_t f0 = regs[INTF_FRAME_COUNT / 4];
		const uint32_t l = regs[INTF_LINE_COUNT / 4];
		sampleNow = mach_absolute_time();
		if (f0 == regs[INTF_FRAME_COUNT / 4]) {
			line = l;
			break;
		}
		line = l;
	}
	if (line >= lines) {
		line = lines - 1;
	}
	uint64_t nextScan = sampleNow - period * line / lines + period;
	/* 启用 DPU 硬件三缓冲翻页后提前量回调至 12/16 (~6.19ms)：
	 * 消除 13/16 在实滑期导致 rep_line=1 刚跨 TE 即抢跑覆盖上一帧（replaced 高达 77/5s）的吞帧跳步，同时仍较 11/16 多留 +0.51ms 渲染预算 */
	uint64_t lead = fuxiDpuFlipActive() ? (period * 12 / 16) : (period * 5 / 8);
	uint64_t hwTarget = nextScan > lead ? (nextScan - lead) : nextScan;
	uint64_t minNow = sampleNow + period / 8;
	uint64_t minGap = lastVSync != 0 ? (lastVSync + period * 3 / 4) : 0;
	uint64_t floorTime = minNow > minGap ? minNow : minGap;

	while (hwTarget < floorTime) {
		hwTarget += period;
	}
	/* 稳态低通锁相：若距上次 VSync 未停歇（< 2*period），在 ideal = lastVSync + period 附近 1/4 温和收敛至硬件锚点 */
	if (lastVSync != 0 && sampleNow >= lastVSync && (sampleNow - lastVSync) < period * 2) {
		uint64_t ideal = lastVSync + period;
		if (ideal >= floorTime) {
			/* 将 hwTarget 归约到 ideal ± period/2 的同一周期窗口内 */
			while (hwTarget > ideal + period / 2) {
				hwTarget -= period;
			}
			while (hwTarget + period / 2 < ideal) {
				hwTarget += period;
			}
			int64_t err = (int64_t) hwTarget - (int64_t) ideal;
			uint64_t smoothed = (uint64_t) ((int64_t) ideal + err / 4);
			if (smoothed >= floorTime) {
				return smoothed;
			}
		}
	}
	return hwTarget;
}

/* fb_beam: a share of the rows that ends at lastRow waits for the scan before the frame's to have passed it. */
void
IOMobileFramebuffer::beamWait(const struct RowJob * job, int32_t lastRow)
{
	if (job->scan != 0) {
		/* (the lines of the blanking are counted before the first row, as far as one can tell: taken as a margin either way) */
		uint64_t lines = (uint64_t) lastRow + (fBeamLines - fPanelHeight);
		uint64_t passed = job->scan - fBeamPeriod + fBeamPeriod * lines / fBeamLines;

		if (mach_absolute_time() < passed) {
			clock_delay_until(passed);
		}
	}
}

/* fb_beam: what a share of the rows did against the scan it is for (a frame torn at the share's edge is seen here, not in a screenshot). */
void
IOMobileFramebuffer::beamShareDone(const struct RowJob * job, unsigned share, int32_t firstRow, int32_t lastRow, uint64_t began)
{
	uint64_t now = mach_absolute_time();

	__atomic_fetch_add(&fStatShareTime[share], now - began, __ATOMIC_RELAXED);
	__atomic_fetch_add(&fStatShares[share], 1, __ATOMIC_RELAXED);
	if (job->scan != 0) {
		uint64_t blank = fBeamLines - fPanelHeight;
		uint64_t top = job->scan + fBeamPeriod * ((uint64_t) firstRow + blank) / fBeamLines;
		uint64_t bottom = job->scan + fBeamPeriod * ((uint64_t) lastRow + blank) / fBeamLines;

		if (began > top || now > bottom) {
			__atomic_fetch_add(&fStatShareTorn[share], 1, __ATOMIC_RELAXED);
		} else if (now > top) {
			__atomic_fetch_add(&fStatShareClose[share], 1, __ATOMIC_RELAXED);
		}
	}
}

bool
IOMobileFramebuffer::ensureBlendBuffers(uint32_t sw)
{
	/* 多预留 1 像素哨兵槽位，确保无分支展开读取 from[c + 1] 在任何缩放比例（含 c == sw - 1）下均不越界 */
	const uint32_t need = sw + 1;
	if (fBlendRowSize < need) {
		if (fBlendRow != NULL) {
			IODelete(fBlendRow, uint32_t, (size_t) fBlendRowSize * 3);
		}
		for (unsigned i = 0; i + 1 < fThreads; i++) {
			if (fHelperBlend[i] != NULL) {
				IODelete(fHelperBlend[i], uint32_t, (size_t) fBlendRowSize * 3);
			}
		}
		fBlendRowSize = need;
		/* 每线程分配 3 行缓冲：[0..need) mixed, [need..2*need) upper L1 预读, [2*need..3*need) lower L1 预读 */
		fBlendRow = IONew(uint32_t, (size_t) fBlendRowSize * 3);
		bool allocated = fBlendRow != NULL;
		if (fBlendRow != NULL) {
			bzero(fBlendRow, (size_t) fBlendRowSize * 3 * sizeof(uint32_t));
		}

		for (unsigned i = 0; i + 1 < fThreads; i++) {
			fHelperBlend[i] = IONew(uint32_t, (size_t) fBlendRowSize * 3);
			allocated = allocated && fHelperBlend[i] != NULL;
			if (fHelperBlend[i] != NULL) {
				bzero(fHelperBlend[i], (size_t) fBlendRowSize * 3 * sizeof(uint32_t));
			}
		}
		if (!allocated) {
			if (fBlendRow != NULL) {
				IODelete(fBlendRow, uint32_t, (size_t) fBlendRowSize * 3);
				fBlendRow = NULL;
			}
			for (unsigned i = 0; i + 1 < fThreads; i++) {
				if (fHelperBlend[i] != NULL) {
					IODelete(fHelperBlend[i], uint32_t, (size_t) fBlendRowSize * 3);
					fHelperBlend[i] = NULL;
				}
			}
			fBlendRowSize = 0;
		}
	}
	return fBlendRow != NULL;
}

void
IOMobileFramebuffer::updateColumnTable(int32_t sx, int32_t sw, int32_t px0, int32_t px1, int32_t cx0, int32_t cx1, bool filter)
{
	if (fColCacheValid && fColCacheSx == sx && fColCacheSw == sw &&
	    fColCachePx0 == px0 && fColCachePx1 == px1 &&
	    fColCacheCx0 == cx0 && fColCacheCx1 == cx1 && fColCacheFilter == filter) {
		return;
	}
	for (int32_t x = cx0; x < cx1; x++) {
		if (filter) {
			int64_t at = sample_at(x - px0, sw, px1 - px0);

			fColumn[x] = (uint32_t) (at >> 8);              /* (in the blended row: from sx on) */
			fColumnWeight[x] = (uint16_t) (fColumn[x] + 1 < (uint32_t) sw ? at & 255 : 0);
		} else {
			fColumn[x] = (uint32_t) (sx + (int64_t) (x - px0) * sw / (px1 - px0));
		}
	}
	fColCacheSx = sx;
	fColCacheSw = sw;
	fColCachePx0 = px0;
	fColCachePx1 = px1;
	fColCacheCx0 = cx0;
	fColCacheCx1 = cx1;
	fColCacheFilter = filter;
	fColCacheValid = true;
}

void
IOMobileFramebuffer::copyFrameParallel(uint8_t * dst, uint32_t dstStride, const uint8_t * src, uint32_t srcStride,
    uint32_t width, uint32_t height, bool invalSrc)
{
	RowJob job{};

	job.pixels = src;
	job.stride = srcStride;
	job.dstBase = dst;
	job.dstRowBytes = dstStride;
	job.sx = 0;
	job.sy = 0;
	job.sw = (int32_t) width;
	job.sh = (int32_t) height;
	job.px0 = 0;
	job.py0 = 0;
	job.px1 = (int32_t) width;
	job.py1 = (int32_t) height;
	job.cx0 = 0;
	job.cx1 = (int32_t) width;
	job.ry0 = 0;
	job.ry1 = (int32_t) height;
	job.filter = false;
	job.unscaled = true;
	job.preScale = true;
	job.invalSrc = invalSrc;
	job.scan = 0;
	if (fThreads <= 1 || fHelpersStarted + 1 < fThreads) {
		drawRows(&job, 0, 0, job.ry1, nullptr);
		return;
	}
	IOLockLock(fHelperLock);
	fHelperJob = &job;
	fHelpersBusy = fThreads - 1;
	fHelperGeneration++;
	IOLockWakeup(fHelperLock, &fHelperGeneration, false);
	IOLockUnlock(fHelperLock);
	{
		int32_t last = (int32_t) ((int64_t) job.ry1 / fThreads);

		drawRows(&job, 0, 0, last, nullptr);
	}
	IOLockLock(fHelperLock);
	while (fHelpersBusy != 0) {
		IOLockSleep(fHelperLock, &fHelpersBusy, THREAD_UNINT);
	}
	IOLockUnlock(fHelperLock);
}

void
IOMobileFramebuffer::scaleToNativeFrame(MiniIOSurface * s, uint8_t * dst)
{
	if (fuxiK46ShouldRescuePrescaled(s, fPanelWidth, fPanelHeight, fWidth, fHeight)) {
		copyFrameParallel(dst != nullptr ? dst : fNativeFrame, fPanelWidth * 4u,
		    s->pixels(), s->info.bytesPerRow, fPanelWidth, fPanelHeight, s->drawn != 0);
		return;
	}
	const bool filter = gFilter != 0 && ensureBlendBuffers(fWidth);
	RowJob job{};

	updateColumnTable(0, (int32_t) fWidth, 0, (int32_t) fPanelWidth, 0, (int32_t) fPanelWidth, filter);
	job.pixels = s->pixels();
	job.stride = s->info.bytesPerRow;
	job.dstBase = dst != nullptr ? dst : fNativeFrame;
	job.dstRowBytes = fPanelWidth * 4;
	job.sx = 0;
	job.sy = 0;
	job.sw = (int32_t) fWidth;
	job.sh = (int32_t) fHeight;
	job.px0 = 0;
	job.py0 = 0;
	job.px1 = (int32_t) fPanelWidth;
	job.py1 = (int32_t) fPanelHeight;
	job.cx0 = 0;
	job.cx1 = (int32_t) fPanelWidth;
	job.ry0 = 0;
	job.ry1 = (int32_t) fPanelHeight;
	job.filter = filter;
	job.unscaled = fWidth == fPanelWidth && fHeight == fPanelHeight;
	job.preScale = true;
	job.invalSrc = (s->drawn != 0);
	job.scan = 0;
	if (fThreads <= 1 || fHelpersStarted + 1 < fThreads) {
		drawRows(&job, 0, 0, job.ry1, fBlendRow);
		return;
	}
	IOLockLock(fHelperLock);
	fHelperJob = &job;
	fHelpersBusy = fThreads - 1;
	fHelperGeneration++;
	IOLockWakeup(fHelperLock, &fHelperGeneration, false);
	IOLockUnlock(fHelperLock);
	{
		int32_t last = (int32_t) ((int64_t) job.ry1 / fThreads);

		drawRows(&job, 0, 0, last, fBlendRow);
	}
	IOLockLock(fHelperLock);
	while (fHelpersBusy != 0) {
		IOLockSleep(fHelperLock, &fHelpersBusy, THREAD_UNINT);
	}
	IOLockUnlock(fHelperLock);
}

void
IOMobileFramebuffer::blitNativeFrame(const uint8_t * snapshot, uint32_t snapshotStride, uint32_t traceSwap, bool invalSrc)
{
	RowJob job{};
	FuxiRowScan rowScans[8]{};
	uint32_t dpuBackIdx = 0;
	uint8_t * dpuBackBuf = nullptr;
	/* 安卓 HWC 同款 SM8550 DPU 硬件双缓冲翻页：直接 6 核全速写入闲置后台物理页，彻底省去 beamWait 追扫等待，物理级 0 撕裂 */
	const bool dpuActive = (traceSwap == 0) && fuxiDpuFlipActive();
	const bool useDpuFlip = dpuActive && fuxiDpuBeginFrame(&dpuBackIdx, &dpuBackBuf);
	if (dpuActive && !useDpuFlip) {
		/* r863 硬护栏：dpuFlip 激活态下若极端超时未能分槽，绝不回退按 4320B 裸写 fBase (buf[0]) 制造斜向拉丝 */
		return;
	}

	job.pixels = snapshot;
	job.stride = snapshotStride != 0 ? snapshotStride : fPanelWidth * 4;
	job.dstBase = useDpuFlip ? dpuBackBuf : fBase;
	job.dstRowBytes = useDpuFlip ? kFuxiDpuDirectStride : fRowBytes;
	job.sx = 0;
	job.sy = 0;
	job.sw = (int32_t) fPanelWidth;
	job.sh = (int32_t) fPanelHeight;
	job.px0 = 0;
	job.py0 = 0;
	job.px1 = (int32_t) fPanelWidth;
	job.py1 = (int32_t) fPanelHeight;
	job.cx0 = 0;
	job.cx1 = (int32_t) fPanelWidth;
	job.ry0 = 0;
	job.ry1 = (int32_t) fPanelHeight;
	job.filter = false;
	job.unscaled = true;
	job.preScale = false;
	job.invalSrc = invalSrc;
	job.scan = (useDpuFlip || fSettling) ? 0 : fBeamScan;
	job.scanTraceIntf = (!useDpuFlip && traceSwap != 0 && job.scan != 0) ? fBeamIntf : 0;
	job.scanTraceSwap = traceSwap;
	job.rowScans = rowScans;
	if (fThreads <= 1 || fDiff || fHelpersStarted + 1 < fThreads) {
		beamWait(&job, job.ry1);
		drawRows(&job, 0, 0, job.ry1, nullptr);
		if (useDpuFlip) {
			fuxiDpuCommitFrame(dpuBackIdx, &fSwapsWaiting);
		}
		recordFuxiWholeScan(&job, 1);
		return;
	}
	IOLockLock(fHelperLock);
	fHelperJob = &job;
	fHelpersBusy = fThreads - 1;
	fHelperGeneration++;
	IOLockWakeup(fHelperLock, &fHelperGeneration, false);
	IOLockUnlock(fHelperLock);
	{
		int32_t last = (int32_t) ((int64_t) job.ry1 / fThreads);
		uint64_t wrote;

		beamWait(&job, last);
		wrote = mach_absolute_time();
		drawRows(&job, 0, 0, last, nullptr);
		beamShareDone(&job, 0, 0, last, wrote);
		wrote = mach_absolute_time() - wrote;
		if (!useDpuFlip) {
			fBeamShare += (int64_t) (wrote - fBeamShare) / 8;
		}
	}
	IOLockLock(fHelperLock);
	while (fHelpersBusy != 0) {
		IOLockSleep(fHelperLock, &fHelpersBusy, THREAD_UNINT);
	}
	IOLockUnlock(fHelperLock);
	if (useDpuFlip) {
		fuxiDpuCommitFrame(dpuBackIdx, &fSwapsWaiting);
	}
	recordFuxiWholeScan(&job, fThreads);
}

/*
 * Cold-path HDR / 10-bit / 2-plane YCbCr scanout converter -> 8-bit BGRA8888.
 * Never entered for native 8-bit 'BGRA' surfaces (0 ns overhead on SDR / HKDP fast paths).
 */
bool
IOMobileFramebuffer::drawHdrCompatLayer(MiniIOSurface * s, const int32_t * src, const int32_t * dst,
    bool alphaBlend, uint8_t * shadowDst, uint32_t shadowDstStride)
{
	if (!isHdrCompatSurface(s) || s->kpixels == nullptr || s->pixels() == nullptr ||
	    s->info.width == 0u || s->info.height == 0u ||
	    s->info.width > 65536u || s->info.height > 65536u ||
	    fWidth == 0u || fHeight == 0u || fPanelWidth == 0u || fPanelHeight == 0u) {
		return false;
	}
	int32_t sx = src[0], sy = src[1], sw = src[2], sh = src[3];
	int32_t dx = dst[0], dy = dst[1], dw = dst[2], dh = dst[3];
	if (sw <= 0 || sh <= 0) {
		sx = sy = 0;
		sw = (int32_t) s->info.width;
		sh = (int32_t) s->info.height;
	}
	if (dw <= 0 || dh <= 0) {
		dx = dy = 0;
		dw = (int32_t) fWidth;
		dh = (int32_t) fHeight;
	}
	if (!miniHdrValidateSrcRect(sx, sy, sw, sh, s->info.width, s->info.height)) {
		return false;
	}
	int64_t qx0 = (int64_t) dx * fPanelWidth / fWidth;
	int64_t qy0 = (int64_t) dy * fPanelHeight / fHeight;
	int64_t qx1 = ((int64_t) dx + dw) * fPanelWidth / fWidth;
	int64_t qy1 = ((int64_t) dy + dh) * fPanelHeight / fHeight;
	if (qx0 < -DST_LIMIT || qy0 < -DST_LIMIT || qx1 > DST_LIMIT || qy1 > DST_LIMIT) {
		return false;
	}
	int32_t px0 = (int32_t) qx0, py0 = (int32_t) qy0;
	int32_t px1 = (int32_t) qx1, py1 = (int32_t) qy1;
	if (px1 <= px0 || py1 <= py0 || px1 <= 0 || px0 >= (int32_t) fPanelWidth ||
	    py1 <= 0 || py0 >= (int32_t) fPanelHeight) {
		return false;
	}
	int32_t cx0 = px0 < 0 ? 0 : px0;
	int32_t cx1 = (uint32_t) px1 > fPanelWidth ? (int32_t) fPanelWidth : px1;
	int32_t cy0 = py0 < 0 ? 0 : py0;
	int32_t cy1 = (uint32_t) py1 > fPanelHeight ? (int32_t) fPanelHeight : py1;

	const uint32_t srcW = s->info.width;
	const uint32_t srcH = s->info.height;
	const uint32_t fmt = s->info.pixelFormat;
	const uint8_t * base = s->pixels();
	const uint64_t alloc = s->info.allocSize;

	/* Validate source backing bounds strictly before reading */
	const uint8_t * yPlane = nullptr;
	const uint8_t * uvPlane = nullptr;
	uint32_t yStride = 0u, uvStride = 0u, uvW = 0u, uvH = 0u;
	if (s->info.planeCount == 2u) {
		const bool is10 = (fmt == MINI_FOURCC_X420 || fmt == MINI_FOURCC_XF20);
		const uint32_t yBpe = is10 ? 2u : 1u;
		const uint32_t uvBpe = is10 ? 4u : 2u;
		const uint32_t yOff = s->planes[0].offset;
		const uint32_t uvOff = s->planes[1].offset;
		yStride = s->planes[0].bytesPerRow;
		uvStride = s->planes[1].bytesPerRow;
		uvW = s->planes[1].width ? s->planes[1].width : ((srcW + 1u) >> 1);
		uvH = s->planes[1].height ? s->planes[1].height : ((srcH + 1u) >> 1);
		if (!miniHdrValidatePlaneBounds(2u, srcW, srcH,
		    yOff, yStride, yBpe, uvOff, uvStride, uvW, uvH, uvBpe, alloc)) {
			return false;
		}
		yPlane = base + yOff;
		uvPlane = base + uvOff;
	} else {
		const uint32_t bpe = s->info.bytesPerElement;
		yStride = s->info.bytesPerRow;
		if (!miniHdrValidatePlaneBounds(0u, srcW, srcH,
		    0u, yStride, bpe, 0u, 0u, 0u, 0u, 0u, alloc)) {
			return false;
		}
		yPlane = base;
	}

	uint8_t * dstBase = (shadowDst != nullptr) ? shadowDst : fBase;
	uint32_t dstRowBytes = (shadowDst != nullptr) ? (shadowDstStride != 0u ? shadowDstStride : (fPanelWidth * 4u)) : fRowBytes;
	if (dstBase == nullptr || fColumn == nullptr || (uint64_t) fPanelWidth * 4u > dstRowBytes) {
		return false;
	}
	const uint32_t ycbcrMat = (s->shared() != nullptr) ? s->shared()->ycbcrMatrix : 0u;

	/* 预构建目标列映射 fColumn[cx0..cx1)（使 4K->1080p 每行仅转 1080 目标像素而非 3840 源像素），并清缓存标志 */
	miniHdrBuildColMap(fColumn, sx, sw, px0, px1, cx0, cx1);
	fColCacheValid = false;

	RowJob job{};
	job.pixels = yPlane;
	job.stride = yStride;
	job.dstBase = dstBase;
	job.dstRowBytes = dstRowBytes;
	job.sx = sx;
	job.sy = sy;
	job.sw = sw;
	job.sh = sh;
	job.px0 = px0;
	job.py0 = py0;
	job.px1 = px1;
	job.py1 = py1;
	job.cx0 = cx0;
	job.cx1 = cx1;
	job.ry0 = cy0;
	job.ry1 = cy1;
	job.preScale = true;
	job.alphaBlend = alphaBlend;
	job.invalSrc = (s->drawn != 0);
	job.hdrMode = true;
	job.hdrFmt = fmt;
	job.hdrPlaneCount = s->info.planeCount;
	job.hdrYcbcrMat = ycbcrMat;
	job.hdrUvPlane = uvPlane;
	job.hdrUvStride = uvStride;
	job.hdrUvW = uvW;
	job.hdrUvH = uvH;

	/* 复用既有 6 核 fHelpers 线程池（0 新增线程，0 堆分配，0 FP/SIMD），大矩形按行等分并行 */
	const int32_t rows = cy1 - cy0;
	if (fThreads <= 1u || fHelpersStarted + 1u < fThreads || rows < (int32_t)(fThreads * 4u)) {
		drawHdrCompatRows(&job, cy0, cy1);
	} else {
		IOLockLock(fHelperLock);
		fHelperJob = &job;
		fHelpersBusy = fThreads - 1u;
		fHelperGeneration++;
		IOLockWakeup(fHelperLock, &fHelperGeneration, false);
		IOLockUnlock(fHelperLock);
		{
			int32_t last = cy0 + (int32_t)((int64_t) rows / fThreads);
			drawHdrCompatRows(&job, cy0, last);
		}
		IOLockLock(fHelperLock);
		while (fHelpersBusy != 0u) {
			IOLockSleep(fHelperLock, &fHelpersBusy, THREAD_UNINT);
		}
		IOLockUnlock(fHelperLock);
	}
	static uint32_t sHdrCompatLogged = 0u;
	if (sHdrCompatLogged < 8u) {
		sHdrCompatLogged++;
		IOLog("MiniIOMobileFramebuffer: HDR compat scanout #%u fmt='%c%c%c%c' (%ux%u bpe=%u planes=%u)\n",
		    sHdrCompatLogged,
		    (int)((fmt >> 24) & 0xffu), (int)((fmt >> 16) & 0xffu),
		    (int)((fmt >> 8) & 0xffu), (int)(fmt & 0xffu),
		    srcW, srcH, s->info.bytesPerElement, s->info.planeCount);
	}
	return true;
}

/*
 * Put a rectangle of a 32-bit surface on the screen. `dst` is in display coordinates; the
 * panel may be of another size, and the layer itself may be scaled: both are done in one
 * step, bilinear (or nearest neighbour: fb_filter=0).
 */
void
IOMobileFramebuffer::drawLayer(MiniIOSurface * s, const int32_t * src, const int32_t * dst, const uint8_t * snapshot, uint32_t traceSwap, bool alphaBlend, uint8_t * shadowDst, const uint8_t * bgBase, uint32_t bgRowBytes, bool wcDst, uint32_t snapshotStride, uint32_t shadowDstStride)
{
	int32_t sx = src[0], sy = src[1], sw = src[2], sh = src[3];
	int32_t dx = dst[0], dy = dst[1], dw = dst[2], dh = dst[3];
	int32_t px0, py0, px1, py1, cx0, cx1;
	bool filter = !fSuppressFilter && (gFilter == 1 || (gFilter == 2 && (fSettling || fFilterFrame)));
	RowJob job{};

	if (sw <= 0 || sh <= 0) {
		sx = sy = 0;
		sw = (int32_t) s->info.width;
		sh = (int32_t) s->info.height;
	}
	if (dw <= 0 || dh <= 0) {
		dx = dy = 0;
		dw = (int32_t) fWidth;
		dh = (int32_t) fHeight;
	}
	if (sx < 0 || sy < 0 || (uint32_t) (sx + sw) > s->info.width || (uint32_t) (sy + sh) > s->info.height) {
		return;
	}
	/* the rows and columns named must be in the surface's memory, whatever stride and size it was made with */
	if (!surfaceHolds(s, (uint32_t) (sy + sh), (uint32_t) (sx + sw))) {
		return;
	}
	/* 识别任意图层（含多图层视频播放时的 layer 1 UI 层）上的 Adreno 740 硬件 1080x2400 预缩放魔数，
	 * 命中后 1:1 零缩放直混入 fNativeFrame，既省去双线性缩放开销又保证 UI 像素级精准对齐！
	 * 若附带非全屏 src/dst（例如过渡动画缩放/平移/裁剪），则把 src 等比映射到左上 1080x2400 有效内容区，
	 * 彻底消除按 1125x2436 全图坐标采样带来的 ~4% 错位与右/下无效黑边偏移！ */
	bool isHk10Surface = false;
	if (snapshot != nullptr && fPanelWidth == 1080 && fPanelHeight == 2400 && fHeight > 2400 &&
	    s->info.width == fWidth && s->info.height == fHeight) {
		/* Caller supplied a GPU-prescaled 1080x2400 native snapshot (e.g. HKDP direct DPU slot). */
		isHk10Surface = true;
	} else if (snapshot == nullptr && fPanelWidth == 1080 && fPanelHeight == 2400 && fHeight > 2400 &&
	    s->info.width == fWidth && s->info.height == fHeight && s->pixels() != nullptr &&
	    (uint64_t) 2401u * s->info.bytesPerRow <= s->info.allocSize) {
		const uint32_t * tag = (const uint32_t *) (s->pixels() + (size_t) 2400 * s->info.bytesPerRow);
		invalidateRange(tag, 64);
		if (tag[0] == 0x484B3130u && tag[1] == 1080u && tag[2] == 2400u && tag[3] == 0xA7401080u) {
			isHk10Surface = true;
			if (gFuxiDpuR955K59 != 0u) {
				hakios_r943_sid16_remove(gFuxiHkdpSids.sids, s->sid);
			}
			hakios_r930_sid16_note(&gFuxiPrescaledSids, s->sid);
		} else if (hakios_r955_k59_drawlayer_abort_hkdp_shell(
		    gFuxiDpuR955K59 != 0u, alphaBlend, snapshot != nullptr, bgBase != nullptr,
		    hakios_r954_k58_tag_words_is_hkdp(tag))) {
			hakios_r930_sid16_note(&gFuxiHkdpSids, s->sid);
			hakios_r943_sid16_remove(gFuxiPrescaledSids.sids, s->sid);
			__atomic_fetch_add(&gK59EmptyShellBlocked, 1ULL, __ATOMIC_RELAXED);
			return;
		} else if (fuxiK46ShouldRescuePrescaled(s, fPanelWidth, fPanelHeight, fWidth, fHeight)) {
			isHk10Surface = true;
		}
	}
	const bool hwPrescaledLayer = isHk10Surface &&
	    sx == 0 && sy == 0 && sw == (int32_t) fWidth && sh == (int32_t) fHeight &&
	    dx == 0 && dy == 0 && dw == (int32_t) fWidth && dh == (int32_t) fHeight;
	if (hwPrescaledLayer) {
		sx = sy = 0;
		sw = (int32_t) fPanelWidth;
		sh = (int32_t) fPanelHeight;
		px0 = py0 = 0;
		px1 = (int32_t) fPanelWidth;
		py1 = (int32_t) fPanelHeight;
		cx0 = 0;
		cx1 = (int32_t) fPanelWidth;
		filter = false;
	} else {
		if (isHk10Surface) {
			int32_t effSx = (int32_t) ((int64_t) sx * fPanelWidth / fWidth);
			int32_t effSy = (int32_t) ((int64_t) sy * fPanelHeight / fHeight);
			int32_t effSx1 = (int32_t) (((int64_t) sx + sw) * fPanelWidth / fWidth);
			int32_t effSy1 = (int32_t) (((int64_t) sy + sh) * fPanelHeight / fHeight);
			if (effSx < 0) effSx = 0;
			if (effSy < 0) effSy = 0;
			if (effSx1 > (int32_t) fPanelWidth) effSx1 = (int32_t) fPanelWidth;
			if (effSy1 > (int32_t) fPanelHeight) effSy1 = (int32_t) fPanelHeight;
			if (effSx1 <= effSx || effSy1 <= effSy) {
				return;
			}
			sx = effSx;
			sy = effSy;
			sw = effSx1 - effSx;
			sh = effSy1 - effSy;
		}
		/*
		 * the rectangle on the panel, worked out in 64 bits: the request's numbers are the caller's, and a
		 * rectangle of billions of rows is not drawn (nor looked at row by row)
		 */
		int64_t qx0 = (int64_t) dx * fPanelWidth / fWidth;
		int64_t qy0 = (int64_t) dy * fPanelHeight / fHeight;
		int64_t qx1 = ((int64_t) dx + dw) * fPanelWidth / fWidth;
		int64_t qy1 = ((int64_t) dy + dh) * fPanelHeight / fHeight;

		if (qx0 < -DST_LIMIT || qy0 < -DST_LIMIT || qx1 > DST_LIMIT || qy1 > DST_LIMIT) {
			return;
		}
		px0 = (int32_t) qx0;
		py0 = (int32_t) qy0;
		px1 = (int32_t) qx1;
		py1 = (int32_t) qy1;
		if (px1 <= px0 || py1 <= py0) {
			return;
		}
		/* nothing of it on the panel: nothing to draw (and the columns below are only worked out for ones that are) */
		if (px1 <= 0 || px0 >= (int32_t) fPanelWidth || py1 <= 0 || py0 >= (int32_t) fPanelHeight) {
			return;
		}
		filter = filter && ensureBlendBuffers((uint32_t) sw);
		/* which pixel of a source row each pixel of a panel row takes: worked out once and cached */
		cx0 = px0 < 0 ? 0 : px0;
		cx1 = (uint32_t) px1 > fPanelWidth ? (int32_t) fPanelWidth : px1;
		updateColumnTable(sx, sw, px0, px1, cx0, cx1, filter);
	}
	const bool shadow = shadowDst != nullptr;
	job.pixels = snapshot ? snapshot : s->pixels();
	job.stride = snapshot ? (snapshotStride != 0u ? snapshotStride : fPanelWidth * 4) : s->info.bytesPerRow;
	job.dstBase = shadow ? shadowDst : fBase;
	job.dstRowBytes = shadow ? (shadowDstStride != 0u ? shadowDstStride : (fPanelWidth * 4u)) : fRowBytes;
	job.bgBase = bgBase;
	job.bgRowBytes = bgRowBytes;
	job.sx = sx;
	job.sy = sy;
	job.sw = sw;
	job.sh = sh;
	job.px0 = px0;
	job.py0 = py0;
	job.px1 = px1;
	job.py1 = py1;
	job.cx0 = cx0;
	job.cx1 = cx1;
	job.ry0 = py0 < 0 ? 0 : py0;
	job.ry1 = py1 > (int32_t) fPanelHeight ? (int32_t) fPanelHeight : py1;
	job.filter = filter;
	job.unscaled = px1 - px0 == sw && py1 - py0 == sh && px0 >= 0 && (uint32_t) px1 <= fPanelWidth;
	job.preScale = shadow;
	job.alphaBlend = alphaBlend;
	job.wcDst = shadow && wcDst && job.unscaled && bgBase != nullptr && !fDiff;
	/* 多图层合成 (shadow==true) 时无条件 6 核 dc civac 失效源表面缓存：
	 * 填补 Metal2Vulkan/Turnip userptr 渲染视频层 s->drawn==0 跳过缓存失效的漏洞（dc civac 对纯 CPU 软解写入 100% 无损） */
	job.invalSrc = (snapshot == nullptr && s != nullptr && (s->drawn != 0 || shadow));
	job.scan = (shadow || fSettling) ? 0 : fBeamScan;
	job.scanTraceIntf = (!shadow && traceSwap != 0 && job.scan != 0) ? fBeamIntf : 0;
	job.scanTraceSwap = traceSwap;
	FuxiRowScan rowScans[8]{};
	job.rowScans = rowScans;
	if (fThreads <= 1 || (!shadow && fDiff) || fHelpersStarted + 1 < fThreads) {
		drawRows(&job, 0, job.ry0, job.ry1, fBlendRow);
		recordFuxiWholeScan(&job, 1);
		return;
	}
	/* shared out: the helpers take their rows, this thread the first share, then waits for them */
	IOLockLock(fHelperLock);
	fHelperJob = &job;
	fHelpersBusy = fThreads - 1;
	fHelperGeneration++;
	IOLockWakeup(fHelperLock, &fHelperGeneration, false);
	IOLockUnlock(fHelperLock);
	{
		int32_t last = job.ry0 + (int32_t) ((int64_t) (job.ry1 - job.ry0) / fThreads);
		if (shadow) {
			drawRows(&job, 0, job.ry0, last, fBlendRow);
		} else {
			uint64_t wrote;

			beamWait(&job, last);
			wrote = mach_absolute_time();
			drawRows(&job, 0, job.ry0, last, fBlendRow);
			beamShareDone(&job, 0, job.ry0, last, wrote);
			wrote = mach_absolute_time() - wrote;
			/* (on the average, lately: one preempted now and then is no reason to give up a scan every time) */
			fBeamShare += (int64_t) (wrote - fBeamShare) / 8;
		}
	}
	IOLockLock(fHelperLock);
	while (fHelpersBusy != 0) {
		IOLockSleep(fHelperLock, &fHelpersBusy, THREAD_UNINT);
	}
	IOLockUnlock(fHelperLock);
	recordFuxiWholeScan(&job, fThreads);
}

/*
 * How evenly the frames of the last seconds came: how many followed the one before within the
 * time of one refresh at 120, 60, 40 and 30 a second, and the times half and 95 in 100 of them
 * stayed under. With the lock held.
 */
void
IOMobileFramebuffer::reportFrameTimes(void)
{
	static const uint32_t limits[] = { 10, 18, 26, 35, FRAME_TIMES + 1 };
	uint32_t within[sizeof(limits) / sizeof(limits[0])] = { 0 }, total = 0, sum = 0, half = 0, most = 0;

	for (uint32_t ms = 0; ms <= FRAME_TIMES; ms++) {
		for (uint32_t i = 0; i < sizeof(limits) / sizeof(limits[0]); i++) {
			if (ms < limits[i]) {
				within[i] += fFrameTimes[ms];
				break;
			}
		}
		total += fFrameTimes[ms];
	}
	for (uint32_t ms = 0; ms <= FRAME_TIMES && total != 0; ms++) {
		sum += fFrameTimes[ms];
		if (half == 0 && 2 * sum >= total) {
			half = ms + 1;
		}
		if (most == 0 && 100 * sum >= 95 * total) {
			most = ms + 1;
		}
	}
	if (total != 0) {
		IOLog("MiniIOMobileFramebuffer: from one frame to the next: %u times under 10 ms, %u under 18, %u under 26, %u under 35, "
		    "%u longer (the longest %u ms); half under %u ms, 95 in 100 under %u ms; %u pauses\n", within[0], within[1],
		    within[2], within[3], within[4], fFrameLongest, half, most, fFramePauses);
	}
	bzero(fFrameTimes, sizeof(fFrameTimes));
	fFramePauses = fFrameLongest = 0;
}

extern "C" void hakios_cpufreq_note_frame(void) __attribute__((weak));
extern "C" void hakios_cpufreq_anim_boost(uint32_t ms) __attribute__((weak));
extern "C" void hakios_cpufreq_frame_deadline(uint32_t frame_dt_us, uint32_t gpu_wait_us, uint32_t driver_us, bool late_swap) __attribute__((weak));
extern "C" uint32_t MiniIOSurfaceClientGPUFence(void) __attribute__((weak));
extern "C" bool MiniIOSurfaceWaitFence(uint32_t fence, uint64_t milliseconds) __attribute__((weak));
extern "C" bool MiniIOSurfaceWaitClientGPU(uint64_t milliseconds) __attribute__((weak));

/* 读取第 2400 行魔数快照（SwapEnd 入队瞬间执行，彻底消灭 2 缓冲活体踩踏）：0=none, 1=HK10, 2=HKDP */
static inline void
readSurfaceMagicTag(MiniIOSurface * s, uint32_t panelW, uint32_t panelH, uint32_t dispW, uint32_t dispH,
    uint8_t *outKind, uint8_t *outSlot, uint32_t *outGen)
{
	*outKind = 0u;
	*outSlot = 0u;
	*outGen = 0u;
	if (s == nullptr || panelW != 1080u || panelH != 2400u || dispH <= 2400u ||
	    s->info.width != dispW || s->info.height != dispH ||
	    !isNativeBGRA(s) ||
	    s->kpixels == nullptr || s->pixels() == nullptr ||
	    (uint64_t) 2401u * s->info.bytesPerRow > s->info.allocSize) {
		return;
	}
	const uint32_t * tag = (const uint32_t *) (s->pixels() + (size_t) 2400u * s->info.bytesPerRow);
	invalidateRange(tag, 64);
	/* r861 B1: tag[3] bit4 (0x10u)=gpu_rec_ready, bit5 (0x20u)=rec_idx -> dKind=3(slot0) / 4(slot1) */
	if (tag[0] == 0x484B4450u && tag[1] == 1080u && tag[2] == 2400u &&
	    (tag[3] & 0xFFFFFFCCu) == 0xA740D000u && tag[4] != 0u) {
		*outKind = ((tag[3] & 0x10u) != 0u) ? (((tag[3] & 0x20u) != 0u) ? 4u : 3u) : 2u;
		*outSlot = (uint8_t) (tag[3] & 3u);
		*outGen = tag[4];
		hakios_r930_sid16_note(&gFuxiHkdpSids, s->sid);
		if (hakios_r954_k58_should_remove_prescaled_on_hkdp(gFuxiDpuR954K58 != 0u)) {
			hakios_r943_sid16_remove(gFuxiPrescaledSids.sids, s->sid);
		}
		if (hakios_r943_k52_should_note_prescaled_sid(gFuxiDpuR943K52 != 0u, *outKind)) {
			hakios_r930_sid16_note(&gFuxiPrescaledSids, s->sid);
		}
	} else if (tag[0] == 0x484B3130u && tag[1] == 1080u && tag[2] == 2400u && tag[3] == 0xA7401080u) {
		*outKind = 1u;
		hakios_r943_sid16_remove(gFuxiHkdpSids.sids, s->sid);
		hakios_r930_sid16_note(&gFuxiPrescaledSids, s->sid);
	}
}

static bool __attribute__((noinline)) HAKIOS_R930_DPU_NOFP
fuxiK46ShouldRescuePrescaled(MiniIOSurface * s, uint32_t panelW, uint32_t panelH,
    uint32_t dispW, uint32_t dispH)
{
	if (gFuxiK46NoScaleGuard == 0u || s == nullptr || s->sid == 0u ||
	    !isNativeBGRA(s) || s->kpixels == nullptr || s->pixels() == nullptr) {
		return false;
	}
	const bool inPrescaled = hakios_r930_sid16_contains(&gFuxiPrescaledSids, s->sid);
	const bool inHkdp = hakios_r930_sid16_contains(&gFuxiHkdpSids, s->sid);
	if (!inPrescaled && gFuxiDpuR954K58 == 0u) {
		return false;
	}
	const bool boundsOk = hakios_r930_prescale_sentinel_bounds_ok(
	    panelW, panelH, dispW, dispH, s->info.width, s->info.height,
	    s->info.bytesPerRow, s->info.allocSize);
	if (!boundsOk) {
		return false;
	}
	bool rowIsHkdp = false;
	bool rowIsHk10 = false;
	if (gFuxiDpuR954K58 != 0u &&
	    (uint64_t) 2401u * s->info.bytesPerRow <= s->info.allocSize) {
		const uint32_t * tag = (const uint32_t *) (s->pixels() + (size_t) 2400u * s->info.bytesPerRow);
		invalidateRange(tag, 64);
		rowIsHkdp = hakios_r954_k58_tag_words_is_hkdp(tag);
		rowIsHk10 = hakios_r954_k58_tag_words_is_hk10(tag);
		if (rowIsHkdp) {
			hakios_r930_sid16_note(&gFuxiHkdpSids, s->sid);
			hakios_r943_sid16_remove(gFuxiPrescaledSids.sids, s->sid);
		} else if (rowIsHk10) {
			hakios_r943_sid16_remove(gFuxiHkdpSids.sids, s->sid);
			hakios_r930_sid16_note(&gFuxiPrescaledSids, s->sid);
		}
	}
	if (!inPrescaled && !rowIsHk10) {
		if (rowIsHkdp) {
			__atomic_fetch_add(&gK58K46HkdpReject, 1ULL, __ATOMIC_RELAXED);
		}
		return false;
	}
	const uint32_t * px = (const uint32_t *) (s->pixels() +
	    (size_t) HAKIOS_R930_SENTINEL_Y * s->info.bytesPerRow +
	    (size_t) HAKIOS_R930_SENTINEL_X * 4u);
	invalidateRange(px, 64);
	bool rejectedHkdp = false;
	if (hakios_r954_k58_allow_prescale_rescue(
	    gFuxiDpuR954K58 != 0u, inPrescaled, inHkdp, rowIsHkdp, rowIsHk10,
	    (*px == 0u), &rejectedHkdp)) {
		__atomic_fetch_add(&gK46PrescaleRescueCount, 1ULL, __ATOMIC_RELAXED);
		return true;
	}
	if (rejectedHkdp) {
		__atomic_fetch_add(&gK58K46HkdpReject, 1ULL, __ATOMIC_RELAXED);
	}
	return false;
}

/* SwapEnd: the swap is handed to the thread that puts frames on the panel, as soon as that has no other waiting. */
void
IOMobileFramebuffer::present(const uint8_t * swap)
{
	AbsoluteTime deadline;

	uint64_t now = mach_absolute_time(), period, pause;

	fuxiQuietActivity();

	/* (a frame that is late on the panel was late here already, or it was not: for telling whose it is) */
	nanoseconds_to_absolutetime(NSEC_PER_SEC / refreshHz() * 5 / 4, &period);
	nanoseconds_to_absolutetime(FRAME_PAUSE * NSEC_PER_MSEC, &pause);
	clock_interval_to_deadline(SWAP_HELD_MS, kMillisecondScale, &deadline);
	if (gTouchLat) {
		hakios_tl("tl: s %u at %llu\n", swapWord(swap, SWAP_ID), micros(now));
	}
	IOLockLock(fSwapLock);
	const bool wakingFromPause = (fSwapTime == 0 || now - fSwapTime >= pause);
	const bool swapLate = (fSwapTime != 0 && now - fSwapTime > period && now - fSwapTime < pause);
	fStatSwapsLate += swapLate;
	fSwapTime = now;
	const bool queuedBacklog = fSwapsWaiting >= 1;
	fStatHeld += fSwapsWaiting >= swapQueue();
	while (fSwapsWaiting >= swapQueue()) {
		if (IOLockSleepDeadline(fSwapLock, &fSwapsWaiting, deadline, THREAD_UNINT) == THREAD_TIMED_OUT &&
		    fSwapsWaiting >= swapQueue()) {
			fStatLost++;                    /* (the GPU has stopped answering: the frame before is waiting for it) */
			IOLockUnlock(fSwapLock);
			return;
		}
	}
	unsigned slot = (fSwapFirst + fSwapsWaiting) % SWAP_QUEUE;

	fSwapSubmitted[slot] = now;
	fSwapLate[slot] = swapLate;
	fSwapClientFence[slot] = MiniIOSurfaceClientGPUFence != nullptr ? MiniIOSurfaceClientGPUFence() : 0u;
	memcpy(fSwap[slot], swap, SWAP_SIZE);
	bool hasOverlay = false;
	for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
		uint32_t sid = swapWord(swap, SWAP_SURFACE(layer));

		MiniIOSurface * surfCopy = sid != 0 ? MiniIOSurfaceCopy(sid) : NULL;
		fSwapSurfaces[slot][layer] = surfCopy;
		if (layer < (gFuxiDpuR955K59 != 0u ? (unsigned) SWAP_LAYERS : 2u) && sid != 0u &&
		    hakios_r930_is_display_sid_eligible(gFuxiK46NoScaleGuard != 0u,
		        surfCopy != NULL && isNativeBGRA(surfCopy),
		        surfCopy != NULL ? surfCopy->info.width : 0u,
		        surfCopy != NULL ? surfCopy->info.height : 0u,
		        fWidth, fHeight)) {
			fuxiFbNoteDisplaySid(sid);
		}
		readSurfaceMagicTag(fSwapSurfaces[slot][layer], fPanelWidth, fPanelHeight, fWidth, fHeight,
		    &fSwapDirectKind[slot][layer], &fSwapDirectSlot[slot][layer], &fSwapDirectGen[slot][layer]);
		if (fSwapDirectKind[slot][layer] >= 2u && fSwapDirectKind[slot][layer] <= 4u &&
		    fSwapDirectSlot[slot][layer] < 4u && fSwapDirectGen[slot][layer] != 0u) {
			__atomic_store_n(&fuxiDpuSwapQueuedGen[fSwapDirectSlot[slot][layer]],
			    fSwapDirectGen[slot][layer], __ATOMIC_RELEASE);
		}
		if (layer > 0 && sid != 0) {
			hasOverlay = true;
		}
	}
	fSwapsWaiting++;
	IOLockWakeup(fSwapLock, fSwap, true);
	IOLockUnlock(fSwapLock);

	/* 仅在连续动画迟到帧/队列积压/非静止唤醒的多图层合成时触发 anim_boost；
	 * 静止 1~2fps 孤立唤醒帧只报 note_frame，避免锁死高频与高 DDR 带宽导致闲置发热 */
	if (swapLate || queuedBacklog || (hasOverlay && !wakingFromPause)) {
		if (hakios_cpufreq_anim_boost != nullptr) {
			hakios_cpufreq_anim_boost(250u);
		} else if (hakios_cpufreq_note_frame != nullptr) {
			hakios_cpufreq_note_frame();
		}
	} else if (hakios_cpufreq_note_frame != nullptr) {
		hakios_cpufreq_note_frame();
	}
}

void
IOMobileFramebuffer::presenterMain(void * self, wait_result_t result __unused)
{
	((IOMobileFramebuffer *) self)->presenter();
}

void
IOMobileFramebuffer::presenter(void)
{
	static uint8_t swap[SWAP_SIZE];         /* (one thread) */
	MiniIOSurface * surfaces[SWAP_LAYERS] = { NULL };
	bool unsettled = false;                 /* the frame on the panel was drawn unfiltered, and its surfaces are held */
	uint64_t lastFrame = 0, settleTime;
	unsigned fastFrames = 0;
	uint32_t shownDrawn[SWAP_LAYERS] = { 0 };       /* what the GPU had last been asked to draw into the surfaces on the panel */

	nanoseconds_to_absolutetime(SETTLE_MS * NSEC_PER_MSEC, &settleTime);

	for (;;) {
		IOLockLock(fSwapLock);
		while (fSwapsWaiting == 0 && gRecSnapDoneSeq == gRecSnapReqSeq &&
		    gDirectSnapDoneSeq == gDirectSnapReqSeq) {
			uint64_t deadline;

			if (!unsettled) {
				IOLockSleep(fSwapLock, fSwap, THREAD_UNINT);
				continue;
			}
			clock_interval_to_deadline(SETTLE_MS, NSEC_PER_MSEC, &deadline);
			if (IOLockSleepDeadline(fSwapLock, fSwap, deadline, THREAD_UNINT) == THREAD_TIMED_OUT &&
			    fSwapsWaiting == 0 && gRecSnapDoneSeq == gRecSnapReqSeq &&
			    gDirectSnapDoneSeq == gDirectSnapReqSeq) {
				IOLockUnlock(fSwapLock);
				/* the frame's surfaces again, by their IDs: they were let go of as soon as the frame was on the panel */
				for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
					uint32_t sid = swapWord(swap, SWAP_SURFACE(layer));

					surfaces[layer] = sid != 0 ? MiniIOSurfaceCopy(sid) : NULL;
				}
				/*
				 * Not from a surface the GPU has been asked to draw into since: CoreAnimation has it back, and the
				 * next frame in it half drawn, tile by tile, is what the panel would get (bands of the picture with
				 * pieces missing, at the start of a gesture; the next frame comes in a moment anyway).
				 */
				{
					bool reused = false;

					for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
						reused = reused || (surfaces[layer] != NULL &&
						    (surfaces[layer]->drawn != shownDrawn[layer] ||
						     (surfaces[layer]->drawn == 0u && layer > 0u)));
					}
					if (reused) {
						fStatSettleReused++;
					} else {
						settle(swap, surfaces);
					}
				}
				for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
					if (surfaces[layer] != NULL) {
						MiniIOSurfaceDrop(surfaces[layer]);
						surfaces[layer] = NULL;
					}
				}
				unsettled = false;
				IOLockLock(fSwapLock);
			}
		}
		if (fSwapsWaiting == 0 && gDirectSnapDoneSeq < gDirectSnapReqSeq) {
			const uint32_t reqSeq = gDirectSnapReqSeq;
			const uint32_t targetSid = gDirectSnapTargetSid;
			IOLockUnlock(fSwapLock);
			const int snapRc = fbDirectSnapOneShot(targetSid);
			IOLockLock(fSwapLock);
			gDirectSnapLastErr = snapRc;
			gDirectSnapTargetSid = 0u;
			gDirectSnapDoneSeq = reqSeq;
			IOLockWakeup(fSwapLock, &gDirectSnapDoneSeq, false);
			IOLockUnlock(fSwapLock);
			continue;
		}
		if (fSwapsWaiting == 0 && gRecSnapDoneSeq < gRecSnapReqSeq) {
			const uint32_t reqSeq = gRecSnapReqSeq;
			IOLockUnlock(fSwapLock);
			const int snapRc = fbRecPublishSnapOneShot();
			IOLockLock(fSwapLock);
			gRecSnapLastErr = snapRc;
			gRecSnapDoneSeq = reqSeq;
			IOLockWakeup(fSwapLock, &gRecSnapDoneSeq, false);
			IOLockUnlock(fSwapLock);
			continue;
		}
		const uint32_t activeSnapReq = gRecSnapReqSeq;
		const bool needSnapCheck = (gRecSnapDoneSeq < activeSnapReq);
		const uint32_t seqBeforeShow = needSnapCheck ? __atomic_load_n(&gRecSeq, __ATOMIC_ACQUIRE) : 0u;
		const uint32_t activeDirectReq = gDirectSnapReqSeq;
		const bool needDirectSnap = (gDirectSnapDoneSeq < activeDirectReq);
		const uint32_t activeDirectSid = needDirectSnap ? gDirectSnapTargetSid : 0u;
		IOLockUnlock(fSwapLock);
		/* the frame before is done with now, settled or not */
		for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
			if (surfaces[layer] != NULL) {
				MiniIOSurfaceDrop(surfaces[layer]);
				surfaces[layer] = NULL;
			}
		}
		IOLockLock(fSwapLock);
		memcpy(swap, fSwap[fSwapFirst], SWAP_SIZE);
		memcpy(surfaces, fSwapSurfaces[fSwapFirst], sizeof(surfaces));
		const uint64_t submitted = fSwapSubmitted[fSwapFirst];
		const bool curSwapLate = fSwapLate[fSwapFirst];
		const uint32_t clientFence = fSwapClientFence[fSwapFirst];
		uint8_t directKind[SWAP_LAYERS];
		uint8_t directSlot[SWAP_LAYERS];
		uint32_t directGen[SWAP_LAYERS];
		memcpy(directKind, fSwapDirectKind[fSwapFirst], sizeof(directKind));
		memcpy(directSlot, fSwapDirectSlot[fSwapFirst], sizeof(directSlot));
		memcpy(directGen, fSwapDirectGen[fSwapFirst], sizeof(directGen));
		/* 槽位数据与 surfaces 引用已完整拷入 presenter 局部缓冲，立即出队唤醒 backboardd，
		 * 释放完整 SWAP_QUEUE=2 缓冲深度（不再等到 show() 等完 GPU 后才出队），彻底清零 waited=119！ */
		fSwapFirst = (fSwapFirst + 1) % SWAP_QUEUE;
		fSwapsWaiting--;
		IOLockWakeup(fSwapLock, &fSwapsWaiting, true);
		IOLockUnlock(fSwapLock);
		{
			uint64_t now = mach_absolute_time();

			fastFrames = lastFrame != 0 && now - lastFrame <= settleTime ? fastFrames + 1 : 0;
			fFilterFrame = fastFrames < FAST_FRAMES;
			for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
				shownDrawn[layer] = surfaces[layer] != NULL ? surfaces[layer]->drawn : 0;
			}
			fShowSwapLate = curSwapLate;
			show(swap, surfaces, submitted, clientFence, directKind, directSlot, directGen);
			lastFrame = mach_absolute_time();
		}
		if (needSnapCheck) {
			int snapRc = 0;
			if (__atomic_load_n(&gRecSeq, __ATOMIC_ACQUIRE) == seqBeforeShow) {
				snapRc = fbRecPublishSnapOneShot();
			}
			IOLockLock(fSwapLock);
			gRecSnapLastErr = snapRc;
			gRecSnapDoneSeq = activeSnapReq;
			IOLockWakeup(fSwapLock, &gRecSnapDoneSeq, false);
			IOLockUnlock(fSwapLock);
		}
		if (needDirectSnap) {
			const int snapRc = fbDirectSnapOneShot(activeDirectSid);
			IOLockLock(fSwapLock);
			gDirectSnapLastErr = snapRc;
			gDirectSnapTargetSid = 0u;
			gDirectSnapDoneSeq = activeDirectReq;
			IOLockWakeup(fSwapLock, &gDirectSnapDoneSeq, false);
			IOLockUnlock(fSwapLock);
		}
		unsettled = gFilter == 2 && !fFilterFrame && !fLastShowDirect;
		/*
		 * The surfaces are let go of as soon as their pixels are in the panel's memory, not when the next frame comes:
		 * held, they were in use to CoreAnimation, which had no surface to draw the next frame into while that one
		 * waited for its beat (up to a refresh) -- its swaps came 9.6 ms apart at the median, not 8.3 (3 November,
		 * touch_lat=1). The filtered frame once they stop (fb_filter=2) takes them again by their IDs.
		 */
		for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
			if (surfaces[layer] != NULL) {
				MiniIOSurfaceDrop(surfaces[layer]);
				surfaces[layer] = NULL;
			}
		}
		/* 异步清理交给 MiniIOSurface 的 40ms 后台定时器线程，避免在每帧关键路径上同步 bzero 11MB 拖慢帧率 */
	}
}

/*
 * AdrenoZero-DPU SM8550 硬件双管道直扫混合 (VIG0 底图 + DMA0 前景 -> LM0 预乘 Alpha 实时混合)：
 * - 彻底消灭双图层 CPU 逐像素 alphaOver 混合、底图读取与二次 blitNativeFrame（带宽降 -60%，软混合 0 us）；
 * - sid0 == 0 静态底图帧与同帧视频底图 0 us / 0 字节直接复用 VIG0 当前槽，仅 4 核线性写入 DMA0 前景槽并原子翻页；
 * - 任一前置条件不满足立即返回 false 无缝回退 4 核软件 composeMultiLayerToNative，保 0 黑屏 0 花屏。
 */
void
IOMobileFramebuffer::clearRetainedLayer1(void)
{
	fLastLayer1Active = false;
	fLastLayer1Sid = 0u;
	fLastLayer1Kind = 0u;
	fLastLayer1Slot = 0u;
	fLastLayer1Gen = 0u;
	fLastLayer1Layer = 0u;
	bzero(fLastLayer1Src, sizeof(fLastLayer1Src));
	bzero(fLastLayer1Dst, sizeof(fLastLayer1Dst));
	if (fLastLayer1 != nullptr) {
		MiniIOSurfaceDrop(fLastLayer1);
		fLastLayer1 = nullptr;
	}
}

void
IOMobileFramebuffer::recordRetainedLayer1(MiniIOSurface * s1, uint32_t sid1, const int32_t * src1, const int32_t * dst1,
    uint8_t fgKind, uint8_t fgSlot, uint32_t fgGen, uint8_t srcLayer)
{
	if (fSettling || s1 == nullptr || sid1 == 0u || !isNativeBGRA(s1)) {
		return;
	}
	if (fLastLayer1 == nullptr || fLastLayer1Sid != sid1) {
		MiniIOSurface * next = MiniIOSurfaceCopy(sid1);
		if (next != nullptr) {
			MiniIOSurface * prev = fLastLayer1;
			fLastLayer1 = next;
			if (prev != nullptr) {
				MiniIOSurfaceDrop(prev);
			}
		}
	}
	if (fLastLayer1 == nullptr) {
		return;
	}
	if (src1 != nullptr) {
		memcpy(fLastLayer1Src, src1, sizeof(fLastLayer1Src));
	}
	if (dst1 != nullptr) {
		memcpy(fLastLayer1Dst, dst1, sizeof(fLastLayer1Dst));
	}
	fLastLayer1Sid = sid1;
	fLastLayer1Kind = fgKind;
	fLastLayer1Slot = fgSlot;
	fLastLayer1Gen = fgGen;
	fLastLayer1Layer = (srcLayer >= 1u && srcLayer < SWAP_LAYERS) ? srcLayer : 1u;
	fLastLayer1Active = true;
}

void __attribute__((noinline)) HAKIOS_R943_K52_NOFP
IOMobileFramebuffer::publishFbFgSurfaceState(const uint8_t * swap, MiniIOSurface ** surfaces,
    const uint8_t * directKind, bool retainedL1, bool dualDirectCommit, bool multiSwCommit)
{
	hakios_fb_fg_surface_v1_t st;
	bzero(&st, sizeof(st));
	st.magic = HAKIOS_FB_FG_SURFACE_MAGIC;
	st.version = HAKIOS_FB_FG_SURFACE_VERSION;
	st.panel_w = fPanelWidth;
	st.panel_h = fPanelHeight;
	st.disp_w = fWidth;
	st.disp_h = fHeight;
	st.scale_x100 = 300u;
	st.rotation = 0u;
	uint32_t sid0 = swapWord(swap, SWAP_SURFACE(0));
	bool k58Pres[SWAP_LAYERS] = { false, false, false, false };
	bool k58Bgra[SWAP_LAYERS] = { false, false, false, false };
	uint32_t k58W[SWAP_LAYERS] = { 0u, 0u, 0u, 0u };
	uint32_t k58H[SWAP_LAYERS] = { 0u, 0u, 0u, 0u };
	for (unsigned kl = 0u; kl < SWAP_LAYERS; kl++) {
		if (surfaces[kl] != nullptr) {
			k58Pres[kl] = true;
			k58Bgra[kl] = isNativeBGRA(surfaces[kl]);
			k58W[kl] = surfaces[kl]->info.width;
			k58H[kl] = surfaces[kl]->info.height;
		}
	}
	const uint32_t fgLayerIdx = hakios_r954_k58_pick_ui_overlay_layer(
	    gFuxiDpuR954K58 != 0u, k58Pres, k58Bgra, k58W, k58H, fWidth, fHeight);
	const uint32_t fgPick = (fgLayerIdx < SWAP_LAYERS) ? fgLayerIdx : 1u;
	uint32_t sid1 = (fgLayerIdx < SWAP_LAYERS) ? swapWord(swap, SWAP_SURFACE(fgLayerIdx)) : swapWord(swap, SWAP_SURFACE(1));
	MiniIOSurface * bgS = surfaces[0];
	MiniIOSurface * fgS = (fgLayerIdx < SWAP_LAYERS) ? surfaces[fgLayerIdx] : surfaces[1];
	if (bgS != nullptr) {
		memcpy(st.bg_dst, swap + SWAP_DEST(0), sizeof(st.bg_dst));
	} else if ((fgS != nullptr || retainedL1) && fLastLayer0 != nullptr) {
		bgS = fLastLayer0;
		sid0 = (fDualBgSid != 0u) ? fDualBgSid : fLastLayer0->sid;
		memcpy(st.bg_dst, fLastLayer0Dst, sizeof(st.bg_dst));
	}
	uint8_t fgKind = (directKind != nullptr) ? directKind[fgPick] : 0u;
	if (retainedL1 && fLastLayer1Active && fLastLayer1 != nullptr && fLastLayer1 != bgS &&
	    (fgS == nullptr || (gFuxiDpuR954K58 != 0u && fgLayerIdx >= SWAP_LAYERS))) {
		fgS = fLastLayer1;
		sid1 = fLastLayer1Sid;
		fgKind = fLastLayer1Kind;
		memcpy(st.fg_dst, fLastLayer1Dst, sizeof(st.fg_dst));
		st.flags |= HAKIOS_FB_FG_FLAG_RETAINED_L1;
	} else if (fgS != nullptr) {
		memcpy(st.fg_dst, swap + SWAP_DEST(fgPick), sizeof(st.fg_dst));
	}
	uint32_t lcnt = 0u;
	if (bgS != nullptr) lcnt++;
	if (fgS != nullptr) lcnt++;
	if (surfaces[2] != nullptr) lcnt++;
	if (surfaces[3] != nullptr) lcnt++;
	if (lcnt == 0u) lcnt = 1u;
	st.layer_count = lcnt;
	st.bg_sid = sid0;
	if (bgS != nullptr) {
		st.bg_w = bgS->info.width;
		st.bg_h = bgS->info.height;
		st.bg_fourcc = bgS->info.pixelFormat;
		if (!isNativeBGRA(bgS)) {
			st.flags |= HAKIOS_FB_FG_FLAG_BG_IS_YUV;
		}
		const uint8_t bgKind = (directKind != nullptr) ? directKind[0] : 0u;
		if ((bgKind >= 2u && bgKind <= 4u) ||
		    (sid0 != 0u && hakios_r930_sid16_contains(&gFuxiHkdpSids, sid0))) {
			st.flags |= HAKIOS_FB_FG_FLAG_BG_IS_HKDP;
		}
	}
	const bool dualHw = dualDirectCommit || __atomic_load_n(&fuxiDpuDualOn, __ATOMIC_ACQUIRE);
	if (fgS != nullptr && sid1 != 0u && sid1 != sid0) {
		st.fg_sid = sid1;
		st.fg_w = fgS->info.width;
		st.fg_h = fgS->info.height;
		st.fg_fourcc = fgS->info.pixelFormat;
		if ((fgKind >= 2u && fgKind <= 4u) || hakios_r930_sid16_contains(&gFuxiHkdpSids, sid1)) {
			st.flags |= HAKIOS_FB_FG_FLAG_FG_IS_HKDP;
		}
	}
	if (dualHw && lcnt >= 2u) {
		st.dual_active = 1u;
		st.flags |= HAKIOS_FB_FG_FLAG_DUAL_ACTIVE | HAKIOS_FB_FG_FLAG_MULTI_LAYER;
	} else if (multiSwCommit || lcnt >= 2u) {
		st.dual_active = 0u;
		st.flags |= HAKIOS_FB_FG_FLAG_MULTI_LAYER;
	}
	st.frame_seq = __atomic_add_fetch(&gFuxiFbFgFrameSeq, 1ULL, __ATOMIC_RELAXED);
	hakios_r943_fb_fg_seqlock_write(&gFuxiFbFgSeqlock, &st);
}

bool
IOMobileFramebuffer::tryComposeDualPipeDpu(const uint8_t * swap, MiniIOSurface ** surfaces, uint32_t clientFence,
    uint8_t fgDirectKind, uint8_t fgDirectSlotIn, uint32_t fgDirectGenIn, uint8_t bgDirectKind,
    bool useRetainedL1)
{
	if (!fuxiDpuDualActive() || fSettling || fPanelWidth != 1080u || fPanelHeight != 2400u) {
		return false;
	}
	/* 仅承接严格双层 (L0 底层 + 单个全屏 32-bit BGRA 前景 L1，含 K52-A 保留 L1)，存在 L2/L3 立即回退软件合成 */
	const bool usingRetainedL1 = (useRetainedL1 && gFuxiDpuR943K52 != 0u &&
	    surfaces[1] == nullptr && surfaces[2] == nullptr && surfaces[3] == nullptr &&
	    fLastLayer1Active && fLastLayer1 != nullptr && fLastLayer1 != surfaces[0]);
	MiniIOSurface * const s1Eff = usingRetainedL1 ? fLastLayer1 : surfaces[1];
	if (s1Eff == nullptr || surfaces[2] != nullptr || surfaces[3] != nullptr ||
	    !isNativeBGRA(s1Eff) ||
	    s1Eff->kpixels == nullptr || s1Eff->pixels() == nullptr) {
		__atomic_fetch_add(&fuxiDpuDualFallbacks, 1, __ATOMIC_RELAXED);
		return false;
	}
	int32_t src1[4], dst1[4];
	if (usingRetainedL1) {
		memcpy(src1, fLastLayer1Src, sizeof(src1));
		memcpy(dst1, fLastLayer1Dst, sizeof(dst1));
	} else {
		memcpy(src1, swap + SWAP_SOURCE(1), sizeof(src1));
		memcpy(dst1, swap + SWAP_DEST(1), sizeof(dst1));
	}
	const bool fgCoversAll = (dst1[2] <= 0 || dst1[3] <= 0 ||
	    (dst1[0] <= 0 && dst1[1] <= 0 && dst1[0] + dst1[2] >= (int32_t) fWidth && dst1[1] + dst1[3] >= (int32_t) fHeight));
	if (!fgCoversAll) {
		__atomic_fetch_add(&fuxiDpuDualFallbacks, 1, __ATOMIC_RELAXED);
		return false;
	}
	const bool fgSrcFull = (src1[0] == 0 && src1[1] == 0 &&
	    (src1[2] <= 0 || src1[2] == (int32_t) fWidth) &&
	    (src1[3] <= 0 || src1[3] == (int32_t) fHeight));
	const bool fgDstFull = (dst1[2] <= 0 || dst1[3] <= 0 ||
	    (dst1[0] == 0 && dst1[1] == 0 && dst1[2] == (int32_t) fWidth && dst1[3] == (int32_t) fHeight));
	const bool fgExactFull = fgSrcFull && fgDstFull;

	const uint64_t tStart = mach_absolute_time();
	const uint32_t cleared = swapWord(swap, SWAP_LAYERS_CLEARED);
	const uint32_t sid0 = swapWord(swap, SWAP_SURFACE(0));
	MiniIOSurface * bgSurf = nullptr;
	int32_t src0[4] = { 0, 0, 0, 0 }, dst0[4] = { 0, 0, 0, 0 };
	bool needWriteBg = false;
	bool copyFromNativeBg = false;

	if (sid0 != 0) {
		if ((!isNativeBGRA(surfaces[0]) && !isHdrCompatSurface(surfaces[0])) ||
		    surfaces[0]->kpixels == nullptr || surfaces[0]->pixels() == nullptr) {
			__atomic_fetch_add(&fuxiDpuDualFallbacks, 1, __ATOMIC_RELAXED);
			return false;
		}
		/* r862 (#1225 漏点 1A): 检查 L0 是否为 HKDP 空壳表面，严禁裸读 surfaces[0]->pixels() 刷进 VIG0，统一交 composeMultiLayerToNative 从 hkdpBuf[0] 合成并释租约 */
		uint8_t bgKind = bgDirectKind;
		if (hakios_r954_k58_should_reread_tag_post_fence(gFuxiDpuR954K58 != 0u, bgKind)) {
			uint8_t bgKindR = 0u, bgSlotTmp = 0u, bgSlotOut = 0u;
			uint32_t bgGenTmp = 0u, bgGenOut = 0u;
			bool bgUpgraded = false;
			readSurfaceMagicTag(surfaces[0], fPanelWidth, fPanelHeight, fWidth, fHeight, &bgKindR, &bgSlotTmp, &bgGenTmp);
			hakios_r954_k58_resolve_post_fence_tag(
			    gFuxiDpuR954K58 != 0u, bgKind, 0u, 0u, bgKindR, bgSlotTmp, bgGenTmp,
			    &bgKind, &bgSlotOut, &bgGenOut, &bgUpgraded);
			if (bgUpgraded) {
				__atomic_fetch_add(&gK58StaleHk10Upgrade, 1ULL, __ATOMIC_RELAXED);
				__atomic_fetch_add(&fuxiDpuDualTagRefresh, 1, __ATOMIC_RELAXED);
			}
		}
		if (bgKind >= 2u && bgKind <= 4u) {
			__atomic_fetch_add(&fuxiDpuDualFallbacks, 1, __ATOMIC_RELAXED);
			return false;
		}
		bgSurf = surfaces[0];
		memcpy(src0, swap + SWAP_SOURCE(0), sizeof(src0));
		memcpy(dst0, swap + SWAP_DEST(0), sizeof(dst0));
		const uint32_t curSeed = bgSurf->shared() != nullptr ? bgSurf->shared()->seed : 0u;
		const uint32_t curDrawn = bgSurf->drawn;
		bool sameContent = false;
		if (fuxiDpuHasDualBg() && sid0 == fDualBgSid && bgSurf->shared() != nullptr &&
		    curSeed == fDualBgSeed && curDrawn != 0u && curDrawn == fDualBgDrawn &&
		    memcmp(src0, fDualBgSrc, sizeof(src0)) == 0 && memcmp(dst0, fDualBgDst, sizeof(dst0)) == 0) {
			sameContent = true;
		}
		/* 严格零误判同帧底图复用：仅对已追踪 drawn 的表面复用；drawn==0 表面一律重绘杜绝边缘 UI 漏更 */
		needWriteBg = !sameContent;
	} else {
		if (cleared & 1u) {
			fuxiDpuInvalidateDualBg();
			fDualBgSid = 0u;
			fDualBgHash = 0ULL;
			__atomic_fetch_add(&fuxiDpuDualFallbacks, 1, __ATOMIC_RELAXED);
			return false;
		}
		if (fuxiDpuHasDualBg()) {
			needWriteBg = false;
		} else if (fNativeLayer0 != nullptr && fNativeLayer0Valid) {
			needWriteBg = true;
			copyFromNativeBg = true;
		} else if (fLastLayer0 != surfaces[1] &&
		    (isNativeBGRA(fLastLayer0) || isHdrCompatSurface(fLastLayer0)) &&
		    fLastLayer0->kpixels != nullptr && fLastLayer0->pixels() != nullptr) {
			bgSurf = fLastLayer0;
			memcpy(src0, fLastLayer0Src, sizeof(src0));
			memcpy(dst0, fLastLayer0Dst, sizeof(dst0));
			needWriteBg = true;
		} else {
			__atomic_fetch_add(&fuxiDpuDualFallbacks, 1, __ATOMIC_RELAXED);
			return false;
		}
	}

	/* 检测前景 L1 是否为 AdrenoZero-Direct GPU 直写槽 ("HKDP"，优先使用 present() 入队快照杜绝 2 缓冲活体踩踏)：命中即 0 拷贝直交 DMA0 (fg=0 us) */
	MiniIOSurface * s1 = s1Eff;
	const uint32_t sid1 = usingRetainedL1 ? fLastLayer1Sid : swapWord(swap, SWAP_SURFACE(1));
	uint8_t fgKind = usingRetainedL1 ? fLastLayer1Kind : fgDirectKind;
	uint8_t fgSlotSnap = usingRetainedL1 ? fLastLayer1Slot : fgDirectSlotIn;
	uint32_t fgGenSnap = usingRetainedL1 ? fLastLayer1Gen : fgDirectGenIn;
	if (hakios_r954_k58_should_reread_tag_post_fence(gFuxiDpuR954K58 != 0u, fgKind)) {
		uint8_t fgKindR = 0u, fgSlotR = 0u;
		uint32_t fgGenR = 0u;
		bool fgUpgraded = false;
		readSurfaceMagicTag(s1, fPanelWidth, fPanelHeight, fWidth, fHeight, &fgKindR, &fgSlotR, &fgGenR);
		hakios_r954_k58_resolve_post_fence_tag(
		    gFuxiDpuR954K58 != 0u, fgKind, fgSlotSnap, fgGenSnap, fgKindR, fgSlotR, fgGenR,
		    &fgKind, &fgSlotSnap, &fgGenSnap, &fgUpgraded);
		if (fgUpgraded) {
			__atomic_fetch_add(&gK58StaleHk10Upgrade, 1ULL, __ATOMIC_RELAXED);
			__atomic_fetch_add(&fuxiDpuDualTagRefresh, 1, __ATOMIC_RELAXED);
		}
	}
	bool fgIsHkdp = (fgKind >= 2u && fgKind <= 4u);
	bool fgDirect = false;
	bool fgReuseDirect = false;
	uint32_t fgDirectSlot = 0u, fgDirectGen = 0u;
	if (fgIsHkdp) {
		bool leaseValid = (fgGenSnap != 0u && fgSlotSnap < 4u && fuxiDpuValidateDirectLease(fgSlotSnap, fgGenSnap));
		if (!leaseValid) {
			/* r880 闭环① (#1500): SwapEnd 快照可能早于 Metal worker 写行 2400；GPU fence 完成后重读一次魔数防误判死租约 */
			uint8_t rKind = 0u, rSlot = 0u;
			uint32_t rGen = 0u;
			readSurfaceMagicTag(s1, fPanelWidth, fPanelHeight, fWidth, fHeight, &rKind, &rSlot, &rGen);
			bool rUpdated = false;
			bool rHeldZero = false;
			const bool sidInHkdp = (sid1 != 0u && hakios_r930_sid16_contains(&gFuxiHkdpSids, sid1));
			hakios_r955_k59_resolve_stale_hkdp_reread(
			    gFuxiDpuR955K59 != 0u, sidInHkdp, usingRetainedL1,
			    fgKind, fgSlotSnap, fgGenSnap, rKind, rSlot, rGen,
			    &fgKind, &fgSlotSnap, &fgGenSnap, &rUpdated, &rHeldZero);
			fgIsHkdp = (fgKind >= 2u && fgKind <= 4u);
			if (rUpdated) {
				if (fgIsHkdp) {
					leaseValid = fuxiDpuValidateDirectLease(fgSlotSnap, fgGenSnap);
				}
				__atomic_fetch_add(&fuxiDpuDualTagRefresh, 1, __ATOMIC_RELAXED);
			} else if (rHeldZero) {
				__atomic_fetch_add(&gK59ZeroTagHkdpHold, 1ULL, __ATOMIC_RELAXED);
			}
		}
		if (fgIsHkdp && fgExactFull) {
			if (leaseValid) {
				if (hakios_gpu_wait_direct_slot == nullptr || hakios_gpu_wait_direct_slot(fgSlotSnap, SWAP_GPU_MS)) {
					fgDirect = true;
					fgDirectSlot = fgSlotSnap;
					fgDirectGen = fgGenSnap;
				} else {
					__atomic_fetch_add(&fuxiDpuDirectFallbacks, 1, __ATOMIC_RELAXED);
				}
			} else if (!needWriteBg && fuxiDpuIsExactDualFgShowing(fgSlotSnap, fgGenSnap, sid1)) {
				/* r943 K52-B: 仅当 DMA0 当前确切显示同一 (slot,gen,sid1) 且底图未变时才跳过，杜绝滞留旧/空 UI */
				__atomic_fetch_add(&fuxiDpuDirectSkipped, 1, __ATOMIC_RELAXED);
				return true;
			}
		}
	}

	uint32_t vigIdx = 0, dmaIdx = 0;
	uint8_t * vigBuf = nullptr, * dmaBuf = nullptr;
	if (fgDirect) {
		if (fuxiDpuBeginDualFrameDirectFg(needWriteBg, fgDirectSlot, fgDirectGen, sid1, &vigIdx, &vigBuf)) {
			dmaIdx = fgDirectSlot;
			dmaBuf = nullptr;
			if (gFuxiDpuR929Slot4 != 0u) {
				if (!gK46RecDualActiveNow && !hakios_r940_k51_should_keep_fg_cache_on_direct_fg(gFuxiDpuR940K51 != 0u)) {
					hakios_r929_fg_cache_invalidate_sid_diff_gen(&gFuxiFgCache, sid1, fgDirectGen);
				}
				if (!hakios_r940_k51_should_keep_fg_cache_on_direct_fg(gFuxiDpuR940K51 != 0u) &&
				    fNativeLayer1Valid && fNativeLayer1Sid == sid1 && fNativeLayer1Gen != fgDirectGen) {
					fNativeLayer1Valid = false;
					fNativeLayer1Sid = 0u;
					fNativeLayer1Gen = 0u;
				}
			} else {
				hakios_r929_fg_cache_clear_all(&gFuxiFgCache);
				fNativeLayer1Valid = false;
				fNativeLayer1Sid = 0u;
				fNativeLayer1Gen = 0u;
			}
		} else {
			fgDirect = false;
			__atomic_fetch_add(&fuxiDpuDirectFallbacks, 1, __ATOMIC_RELAXED);
		}
	}
	if (fgIsHkdp && !fgDirect) {
		/* r862 (#1225 漏点 1B) + r880 闭环② (#1498):
		 * 1) 租约仍有效但 DirectFg 分配失败 -> 退 composeMultiLayerToNative（用 Cached fNativeLayer1 接管并释租约）；
		 * 2) 租约已消费且无需重绘底图 -> 安全跳过；
		 * 3) 租约已消费且 needWriteBg==true（视频切新帧而 UI 静止）-> 原地零拷贝复用当前活体 DMA0 槽 (fg=0 us)，根治 UI 闪灭！ */
		if (fgGenSnap != 0u && fgSlotSnap < 4u && fuxiDpuValidateDirectLease(fgSlotSnap, fgGenSnap)) {
			__atomic_fetch_add(&fuxiDpuDualFallbacks, 1, __ATOMIC_RELAXED);
			return false;
		}
		if (!needWriteBg && fuxiDpuIsExactDualFgShowing(fgSlotSnap, fgGenSnap, sid1)) {
			__atomic_fetch_add(&fuxiDpuDirectSkipped, 1, __ATOMIC_RELAXED);
			return true;
		}
		uint32_t rbsDma = 0u, rbsGen = 0u;
		if (fgExactFull && fgGenSnap != 0u && fgSlotSnap < 4u && sid1 != 0u &&
		    fuxiDpuBeginDualFrameReuseFg(needWriteBg, fgSlotSnap, fgGenSnap, sid1, &vigIdx, &vigBuf)) {
			fgDirect = true;
			fgReuseDirect = true;
			dmaIdx = fgSlotSnap;
			dmaBuf = nullptr;
			__atomic_fetch_add(&fuxiDpuDualFgReuse, 1, __ATOMIC_RELAXED);
		} else if (fgExactFull && sid1 != 0u &&
		    fuxiDpuBeginDualFrameReuseFgBySid(needWriteBg, sid1, &vigIdx, &vigBuf, &rbsDma, &rbsGen)) {
			fgDirect = true;
			fgReuseDirect = true;
			dmaIdx = rbsDma;
			fgSlotSnap = (uint8_t) rbsDma;
			fgGenSnap = rbsGen;
			dmaBuf = nullptr;
			__atomic_fetch_add(&fuxiDpuDualFgReuse, 1, __ATOMIC_RELAXED);
			__atomic_fetch_add(&gK59ReuseBySidHits, 1ULL, __ATOMIC_RELAXED);
		} else {
			__atomic_fetch_add(&fuxiDpuDualFallbacks, 1, __ATOMIC_RELAXED);
			return false;
		}
	}
	if (!fgDirect && gFuxiDpuR943K52 != 0u && fgKind == 0u && sid1 != 0u &&
	    hakios_r930_sid16_contains(&gFuxiHkdpSids, sid1)) {
		uint8_t rk2 = 0u, rs2 = 0u;
		uint32_t rg2 = 0u;
		readSurfaceMagicTag(s1, fPanelWidth, fPanelHeight, fWidth, fHeight, &rk2, &rs2, &rg2);
		if (rk2 >= 2u && rk2 <= 4u) {
			__atomic_fetch_add(&gK52ShellAbort, 1ULL, __ATOMIC_RELAXED);
			__atomic_fetch_add(&fuxiDpuDualFallbacks, 1, __ATOMIC_RELAXED);
			return false;
		}
	}
	if (!fgDirect && !fuxiDpuBeginDualFrame(needWriteBg, &vigIdx, &vigBuf, &dmaIdx, &dmaBuf)) {
		__atomic_fetch_add(&fuxiDpuDualFallbacks, 1, __ATOMIC_RELAXED);
		return false;
	}
	if (!fgDirect && hakios_r955_k59_should_invalidate_fg_cache_pre_bg(gFuxiDpuR955K59 != 0u)) {
		if (gFuxiDpuR929Slot4 != 0u) {
			hakios_r929_fg_cache_invalidate_sid(&gFuxiFgCache, sid1);
			if (fNativeLayer1Valid && fNativeLayer1Sid == sid1) {
				fNativeLayer1Valid = false;
				fNativeLayer1Sid = 0u;
				fNativeLayer1Gen = 0u;
			}
		} else {
			hakios_r929_fg_cache_clear_all(&gFuxiFgCache);
			fNativeLayer1Valid = false;
			fNativeLayer1Sid = 0u;
			fNativeLayer1Gen = 0u;
		}
	}
	const uint64_t tAfterAlloc = mach_absolute_time();

	const bool savedSuppressFilter = fSuppressFilter;
	fSuppressFilter = true;
	if (needWriteBg) {
		if (copyFromNativeBg) {
			copyFrameParallel(vigBuf, kFuxiDpuDirectStride, fNativeLayer0, fPanelWidth * 4, fPanelWidth, fPanelHeight, false);
			fDualBgSid = 0u;
			fDualBgHash = 0ULL;
		} else {
			if (sid0 != 0) {
				MiniIOSurface * prev = fLastLayer0;
				fLastLayer0 = MiniIOSurfaceCopy(sid0);
				if (prev != nullptr) {
					MiniIOSurfaceDrop(prev);
				}
				memcpy(fLastLayer0Src, src0, sizeof(src0));
				memcpy(fLastLayer0Dst, dst0, sizeof(dst0));
				fDualBgSid = sid0;
				fDualBgSeed = bgSurf->shared() != nullptr ? bgSurf->shared()->seed : 0u;
				fDualBgDrawn = bgSurf->drawn;
				fDualBgClientFence = clientFence;
				fDualBgHash = 0ULL;
				memcpy(fDualBgSrc, src0, sizeof(src0));
				memcpy(fDualBgDst, dst0, sizeof(dst0));
				/* 新 L0 直写 VIG0 物理槽，同时失效软件底图内容标志，严防切入 composeMultiLayer 时闪出陈旧旧帧 */
				fNativeLayer0Valid = false;
				fNativeLayer0HasContent = false;
			} else {
				fDualBgSid = 0u;
				fDualBgHash = 0ULL;
			}
			const int32_t dx = dst0[0], dy = dst0[1], dw = dst0[2], dh = dst0[3];
			const bool baseCoversAll = (dw <= 0 || dh <= 0 ||
			    (dx <= 0 && dy <= 0 && dx + dw >= (int32_t) fWidth && dy + dh >= (int32_t) fHeight));
			if (!baseCoversAll) {
				int32_t py0 = (int32_t) ((int64_t) dy * fPanelHeight / fHeight);
				int32_t py1 = (int32_t) (((int64_t) dy + dh) * fPanelHeight / fHeight);
				if (py0 < 0) py0 = 0;
				if (py1 > (int32_t) fPanelHeight) py1 = (int32_t) fPanelHeight;
				if (dx > 0 || dx + dw < (int32_t) fWidth) {
					bzero(vigBuf, kFuxiDpuDirectFrameBytes);
				} else {
					if (py0 > 0) {
						bzero(vigBuf, (size_t) py0 * kFuxiDpuDirectStride);
					}
					if (py1 < (int32_t) fPanelHeight) {
						bzero(vigBuf + (size_t) py1 * kFuxiDpuDirectStride,
						    (size_t) ((int32_t) fPanelHeight - py1) * kFuxiDpuDirectStride);
					}
				}
			}
			if (isHdrCompatSurface(bgSurf)) {
				__atomic_fetch_add(&fuxiDpuDualHdrBg, 1, __ATOMIC_RELAXED);
				(void)drawHdrCompatLayer(bgSurf, src0, dst0, false, vigBuf, kFuxiDpuDirectStride);
			} else {
				drawLayer(bgSurf, src0, dst0, nullptr, 0, false, vigBuf, nullptr, 0, false, 0, kFuxiDpuDirectStride);
			}
		}
	} else {
		__atomic_fetch_add(&fuxiDpuDualBgReuse, 1, __ATOMIC_RELAXED);
	}
	const uint64_t tAfterBg = mach_absolute_time();

	/* 前景 L1：AdrenoZero-Direct 已由 GPU 直写/复用 DMA0 槽时彻底 0 拷贝 (fg=0 us)，否则优先命中 HK10 纯线性拷贝 */
	bool hw1 = false;
	bool k59UsedCachedFg = false;
	uint32_t k59CachedFgGen = 0u;
	if (fgDirect) {
		hw1 = true;
		if (!fgReuseDirect) {
			__atomic_fetch_add(&fuxiDpuDirectDualFgHits, 1, __ATOMIC_RELAXED);
		}
	} else {
		bool tagHk10Ok = false;
		bool rescueOk = false;
		if (fgExactFull && hakios_r955_k59_should_recheck_tag_after_bg(gFuxiDpuR955K59 != 0u, fgKind) &&
		    fHeight > 2400 && s1->info.width == fWidth && s1->info.height == fHeight) {
			const uint32_t * tag1 = (const uint32_t *) (s1->pixels() + (size_t) 2400 * s1->info.bytesPerRow);
			invalidateRange(tag1, 64);
			const bool tag1IsHk10 = (tag1[0] == 0x484B3130u && tag1[1] == 1080u && tag1[2] == 2400u && tag1[3] == 0xA7401080u);
			const bool tag1IsHkdp = (gFuxiDpuR954K58 != 0u && hakios_r954_k58_tag_words_is_hkdp(tag1));
			bool midHkdp = false;
			hakios_r955_k59_resolve_mid_vig0_tag(
			    gFuxiDpuR955K59 != 0u,
			    fgKind, fgSlotSnap, fgGenSnap,
			    tag1IsHk10, tag1IsHkdp, tag1[3], tag1[4],
			    &fgKind, &fgSlotSnap, &fgGenSnap,
			    &tagHk10Ok, &midHkdp);
			if (tagHk10Ok) {
				hakios_r943_sid16_remove(gFuxiHkdpSids.sids, s1->sid);
				hakios_r930_sid16_note(&gFuxiPrescaledSids, s1->sid);
			} else if (midHkdp) {
				/* r954 K58-C + r955 K59-A2: VIG0 写入窗口期 s1 并发切为 HKDP 空壳（含原 fgKind==1u） */
				hakios_r930_sid16_note(&gFuxiHkdpSids, s1->sid);
				hakios_r943_sid16_remove(gFuxiPrescaledSids.sids, s1->sid);
				__atomic_fetch_add(&gK58MidDrawAbort, 1ULL, __ATOMIC_RELAXED);
			} else if (fgKind == 0u) {
				rescueOk = fuxiK46ShouldRescuePrescaled(s1, fPanelWidth, fPanelHeight, fWidth, fHeight);
			}
		}
		const bool sidWasHkdp = (sid1 != 0u && hakios_r930_sid16_contains(&gFuxiHkdpSids, sid1));
		const bool fgIsDispBgra = (s1 != nullptr && isNativeBGRA(s1) &&
		    fWidth != 0u && fHeight != 0u && s1->info.width == fWidth && s1->info.height == fHeight);
		const uint8_t * cachedFgBuf = nullptr;
		if (gFuxiK46NoScaleGuard != 0u && fgExactFull && sid1 != 0u &&
		    ((fgKind >= 2u && fgKind <= 4u) ||
		     (gFuxiDpuR955K59 != 0u && fgIsDispBgra && fgKind == 0u && !tagHk10Ok && sidWasHkdp))) {
			const bool hasAlt = (gFuxiDpuR929Slot4 != 0u && gFuxiNativeLayer1Alt != nullptr);
			int cIdx = (fgKind >= 2u && fgKind <= 4u && fgGenSnap != 0u)
			    ? hakios_r929_fg_cache_find_exact(&gFuxiFgCache, sid1, fgGenSnap, hasAlt)
			    : -1;
			if (cIdx < 0) {
				cIdx = hakios_r929_fg_cache_find_sid(&gFuxiFgCache, sid1, hasAlt);
			}
			if (cIdx >= 0) {
				hakios_r929_fg_cache_touch(&gFuxiFgCache, (uint32_t) cIdx);
				cachedFgBuf = (cIdx == 0) ? fNativeLayer1 : gFuxiNativeLayer1Alt;
				k59CachedFgGen = gFuxiFgCache.slots[cIdx].gen;
			}
		}
		const uint32_t ndMode = hakios_r955_k59_dual_nondirect_fg_mode(
		    gFuxiDpuR955K59 != 0u, gFuxiDpuR943K52 != 0u, gFuxiK46NoScaleGuard != 0u,
		    fgExactFull, fgIsDispBgra,
		    fgKind, tagHk10Ok, rescueOk, cachedFgBuf != nullptr, sidWasHkdp);
		if (ndMode == 2u && cachedFgBuf != nullptr) {
			hw1 = true;
			k59UsedCachedFg = true;
			copyFrameParallel(dmaBuf, kFuxiDpuDirectStride, cachedFgBuf, fPanelWidth * 4u,
			    fPanelWidth, fPanelHeight, false);
			if (gFuxiDpuR955K59 != 0u && sid1 != 0u && k59CachedFgGen != 0u) {
				fuxiDpuNoteDualFgMeta(dmaIdx, sid1, k59CachedFgGen);
			}
		} else if (ndMode == 3u) {
			/* r943 K52-C + r955 K59-A1: HKDP 空壳或历史 HKDP 无标签空壳无缓存，严禁覆写 DMA0 */
			__atomic_fetch_add(&gK52ShellAbort, 1ULL, __ATOMIC_RELAXED);
			if (gFuxiDpuR955K59 != 0u) {
				__atomic_fetch_add(&gK59EmptyShellBlocked, 1ULL, __ATOMIC_RELAXED);
			}
			if (fuxiPanelLock != nullptr) {
				IOLockLock(fuxiPanelLock);
				if (needWriteBg && vigIdx < 4u) fuxiDpuCpuWriteMask &= ~(1u << vigIdx);
				if (dmaIdx < 4u) fuxiDpuCpuWriteMask &= ~(1u << dmaIdx);
				if (fuxiDpuInFlight > 0u) fuxiDpuInFlight--;
				IOLockWakeup(fuxiPanelLock, &fuxiDpuFrontIdx, false);
				IOLockUnlock(fuxiPanelLock);
			}
			fSuppressFilter = savedSuppressFilter;
			__atomic_fetch_add(&fuxiDpuDualFallbacks, 1, __ATOMIC_RELAXED);
			return false;
		} else if (ndMode == 1u) {
			if (!hakios_r955_k59_should_invalidate_fg_cache_pre_bg(gFuxiDpuR955K59 != 0u)) {
				if (gFuxiDpuR929Slot4 != 0u) {
					hakios_r929_fg_cache_invalidate_sid(&gFuxiFgCache, sid1);
					if (fNativeLayer1Valid && fNativeLayer1Sid == sid1) {
						fNativeLayer1Valid = false;
						fNativeLayer1Sid = 0u;
						fNativeLayer1Gen = 0u;
					}
				} else {
					hakios_r929_fg_cache_clear_all(&gFuxiFgCache);
					fNativeLayer1Valid = false;
					fNativeLayer1Sid = 0u;
					fNativeLayer1Gen = 0u;
				}
			}
			hw1 = true;
			copyFrameParallel(dmaBuf, kFuxiDpuDirectStride, s1->pixels(), s1->info.bytesPerRow,
			    fPanelWidth, fPanelHeight, s1->drawn != 0);
		} else {
			if (!hakios_r955_k59_should_invalidate_fg_cache_pre_bg(gFuxiDpuR955K59 != 0u)) {
				if (gFuxiDpuR929Slot4 != 0u) {
					hakios_r929_fg_cache_invalidate_sid(&gFuxiFgCache, sid1);
					if (fNativeLayer1Valid && fNativeLayer1Sid == sid1) {
						fNativeLayer1Valid = false;
						fNativeLayer1Sid = 0u;
						fNativeLayer1Gen = 0u;
					}
				} else {
					hakios_r929_fg_cache_clear_all(&gFuxiFgCache);
					fNativeLayer1Valid = false;
					fNativeLayer1Sid = 0u;
					fNativeLayer1Gen = 0u;
				}
			}
			drawLayer(s1, src1, dst1, nullptr, 0, false, dmaBuf, nullptr, 0, false, 0, kFuxiDpuDirectStride);
		}
	}
	fSuppressFilter = savedSuppressFilter;

	fuxiDpuCommitDualFrame(vigIdx, dmaIdx);
	const uint8_t k59RecKind = (k59UsedCachedFg && gFuxiDpuR955K59 != 0u && fgKind < 2u) ? 2u : fgKind;
	const uint8_t k59RecSlot = fgDirect ? (uint8_t)dmaIdx :
	    ((k59UsedCachedFg && gFuxiDpuR955K59 != 0u) ? (uint8_t)dmaIdx : 0u);
	const uint32_t k59RecGen = fgDirect ? (fgReuseDirect ? fgGenSnap : fgDirectGen) :
	    ((k59UsedCachedFg && gFuxiDpuR955K59 != 0u) ? k59CachedFgGen : 0u);
	recordRetainedLayer1(s1, sid1, src1, dst1, k59RecKind, k59RecSlot, k59RecGen);
	if (usingRetainedL1) {
		__atomic_fetch_add(&gK52RetainedL1Hits, 1ULL, __ATOMIC_RELAXED);
	}
	const uint64_t tEnd = mach_absolute_time();
	const uint64_t totalUs = micros(tEnd - tStart);
	const uint64_t hits = __atomic_add_fetch(&fuxiDpuDualHits, 1, __ATOMIC_RELAXED);
	__atomic_fetch_add(&fuxiDpuDualUsSum, totalUs, __ATOMIC_RELAXED);
	if (hits <= 10u) {
		IOLog("[AdrenoZero-DPU] dual-pipe #%llu took %llu us (wait=%llu bg=%llu reuse=%d reuse_fg=%d fg=%llu vig=%u dma=%u sid0=%u hw1=%d thr=%u/%u)\n",
		    hits, totalUs, micros(tAfterAlloc - tStart), micros(tAfterBg - tAfterAlloc), needWriteBg ? 0 : 1,
		    fgReuseDirect ? 1 : 0,
		    micros(tEnd - tAfterBg), vigIdx, dmaIdx, sid0, hw1 ? 1 : 0, fHelpersStarted + 1, fThreads);
	}
	return true;
}

/*
 * 多图层（如抖音/B 站视频 layer 0 + 透明 UI/弹幕 layer 1）全在普通 Cached RAM fNativeFrame 上 6 核并发合成，
 * 严禁对 Write-Combining 显存 fBase 做 read-modify-write 回读（否则每帧暴涨至 61.5ms + 严重撕裂闪）。
 * 合成完毕后由调用方统一通过 blitNativeFrame() 单向顺序追扫写入 fBase（仅 ~0.18ms，0 撕裂、0 黑闪）。
 */
bool
IOMobileFramebuffer::composeMultiLayerToNative(const uint8_t * swap, MiniIOSurface ** surfaces, uint32_t * outDpuBackIdx,
    const uint8_t * directKind, const uint8_t * directSlotIn, const uint32_t * directGenIn, bool * outKeepScreen,
    bool useRetainedL1)
{
	if (outDpuBackIdx != nullptr) {
		*outDpuBackIdx = 0xffffffffu;
	}
	if (outKeepScreen != nullptr) {
		*outKeepScreen = false;
	}
	if (fNativeFrame == nullptr) {
		if (directKind != nullptr && directSlotIn != nullptr && directGenIn != nullptr) {
			for (unsigned l = 0u; l < SWAP_LAYERS; l++) {
				if ((directKind[l] >= 2u && directKind[l] <= 4u) && directGenIn[l] != 0u && directSlotIn[l] < 4u) {
					fuxiDpuReleaseDirectLease(directSlotIn[l], directGenIn[l]);
				}
			}
		}
		return false;
	}
	/* r929 K2b + K2c: 全 4 图层 HKDP 解析 + 2 槽乒乓 Cached FG（fNativeLayer1 + 懒分配 gFuxiNativeLayer1Alt），彻底消灭抖音切图闪灭与 L2/L3 漏解析 */
	const uint32_t clearedPreLayer = swapWord(swap, SWAP_LAYERS_CLEARED);
	const uint32_t k59CompSet = swapWord(swap, SWAP_LAYERS_SET);
	const uint32_t k59CompSid0 = swapWord(swap, SWAP_SURFACE(0));
	const uint32_t k59CompSid1 = swapWord(swap, SWAP_SURFACE(1));
	const uint32_t k59CompSid2 = swapWord(swap, SWAP_SURFACE(2));
	const uint32_t k59CompSid3 = swapWord(swap, SWAP_SURFACE(3));
	const bool k58S0DispBgra = (surfaces[0] != nullptr && isNativeBGRA(surfaces[0]) &&
	    fWidth != 0u && fHeight != 0u && surfaces[0]->info.width == fWidth && surfaces[0]->info.height == fHeight);
	const bool k58S1DispBgra = (surfaces[1] != nullptr && isNativeBGRA(surfaces[1]) &&
	    fWidth != 0u && fHeight != 0u && surfaces[1]->info.width == fWidth && surfaces[1]->info.height == fHeight);
	const uint32_t k59PrevRetainedLayer = fLastLayer1Layer;
	if (gFuxiDpuR955K59 != 0u) {
		if (hakios_r955_k59_should_clear_retained_ui(
		    true, k59PrevRetainedLayer,
		    k59CompSid0, k59CompSid1, k59CompSid2, k59CompSid3,
		    k59CompSet, clearedPreLayer, k58S0DispBgra)) {
			clearRetainedLayer1();
		}
	} else if ((clearedPreLayer & 2u) != 0u ||
	    hakios_r954_k58_should_clear_retained_for_layer(gFuxiDpuR954K58 != 0u, k59PrevRetainedLayer, clearedPreLayer)) {
		clearRetainedLayer1();
	}
	const bool k58LastUiDispBgra = (fLastLayer1 != nullptr && isNativeBGRA(fLastLayer1) &&
	    fWidth != 0u && fHeight != 0u && fLastLayer1->info.width == fWidth && fLastLayer1->info.height == fHeight);
	const bool usingRetainedL1 = (useRetainedL1 && surfaces[1] == nullptr && surfaces[2] == nullptr && surfaces[3] == nullptr &&
	    fLastLayer1 != surfaces[0] &&
	    hakios_r955_k59_should_retain_ui_l1(
	        gFuxiDpuR955K59 != 0u, gFuxiDpuR943K52 != 0u, k59PrevRetainedLayer,
	        k59CompSid0, k59CompSid1, k59CompSid2, k59CompSid3, clearedPreLayer,
	        fLastLayer1Active && fLastLayer1 != nullptr, fLastLayer1Sid, k58S0DispBgra));
	const bool usingRetainedL2 = (!usingRetainedL1 && gFuxiDpuR943K52 != 0u &&
	    hakios_r955_k59_should_retain_ui_l2(
	        gFuxiDpuR955K59 != 0u, gFuxiDpuR954K58 != 0u, k59PrevRetainedLayer,
	        k59CompSid0, k59CompSid1, k59CompSid2, k59CompSid3, clearedPreLayer,
	        fLastLayer1Active && fLastLayer1 != nullptr, fLastLayer1Sid, k58LastUiDispBgra,
	        k58S0DispBgra, k58S1DispBgra) &&
	    fLastLayer1 != surfaces[0] && fLastLayer1 != surfaces[1]);
	MiniIOSurface * effSurfaces[SWAP_LAYERS] = {
	    surfaces[0],
	    usingRetainedL1 ? fLastLayer1 : surfaces[1],
	    usingRetainedL2 ? fLastLayer1 : surfaces[2],
	    surfaces[3]
	};
	const uint32_t sid1 = usingRetainedL1 ? fLastLayer1Sid : k59CompSid1;
	bool k59HasLiveFgDispBgra = false;
	for (unsigned cl = 1u; cl < SWAP_LAYERS; cl++) {
		if (effSurfaces[cl] != nullptr && isNativeBGRA(effSurfaces[cl]) &&
		    fWidth != 0u && fHeight != 0u &&
		    effSurfaces[cl]->info.width == fWidth && effSurfaces[cl]->info.height == fHeight) {
			k59HasLiveFgDispBgra = true;
			break;
		}
	}
	if (hakios_r955_k59_should_clear_fg_cache_on_cleared(
	        gFuxiDpuR955K59 != 0u, k59PrevRetainedLayer, clearedPreLayer, k59HasLiveFgDispBgra) ||
	    (gFuxiDpuR929Slot4 == 0u && effSurfaces[1] == nullptr)) {
		hakios_r929_fg_cache_clear_all(&gFuxiFgCache);
		fNativeLayer1Valid = false;
		fNativeLayer1Sid = 0u;
		fNativeLayer1Gen = 0u;
	}
	auto fgCacheBufAt = [&](uint32_t cidx) -> uint8_t * {
		return (cidx == 0u) ? fNativeLayer1 : gFuxiNativeLayer1Alt;
	};
	auto fgCacheStoreFrom = [&](uint32_t cSid, uint32_t cGen, const uint8_t * srcBuf) -> const uint8_t * {
		if (fNativeLayer1 == nullptr || cSid == 0u || cGen == 0u || srcBuf == nullptr) {
			return nullptr;
		}
		if (gFuxiDpuR929Slot4 != 0u && gFuxiNativeLayer1Alt == nullptr && !gFuxiNativeLayer1AltTried &&
		    gFuxiFgCache.slots[0].valid && gFuxiFgCache.slots[0].sid != cSid) {
			gFuxiNativeLayer1AltTried = true;
			gFuxiNativeLayer1Alt = static_cast<uint8_t *>(IOMalloc((size_t) fPanelHeight * fPanelWidth * 4u));
		}
		const bool hasAlt = (gFuxiDpuR929Slot4 != 0u && gFuxiNativeLayer1Alt != nullptr);
		const uint32_t wSlot = hakios_r929_fg_cache_pick_write_slot(&gFuxiFgCache, cSid, hasAlt);
		uint8_t * dstBuf = fgCacheBufAt(wSlot);
		if (dstBuf == nullptr) {
			return nullptr;
		}
		copyFrameParallel(dstBuf, fPanelWidth * 4u, srcBuf, kFuxiDpuDirectStride, fPanelWidth, fPanelHeight, false);
		hakios_r929_fg_cache_store(&gFuxiFgCache, wSlot, cSid, cGen);
		if (wSlot == 0u) {
			fNativeLayer1Valid = true;
			fNativeLayer1Sid = cSid;
			fNativeLayer1Gen = cGen;
		}
		return dstBuf;
	};
	const uint8_t * hkdpBuf[SWAP_LAYERS] = { nullptr, nullptr, nullptr, nullptr };
	uint32_t hkdpBufStride[SWAP_LAYERS] = { kFuxiDpuDirectStride, kFuxiDpuDirectStride, kFuxiDpuDirectStride, kFuxiDpuDirectStride };
	uint8_t hkdpLeaseSlot[SWAP_LAYERS] = { 0u, 0u, 0u, 0u };
	uint32_t hkdpLeaseGen[SWAP_LAYERS] = { 0u, 0u, 0u, 0u };
	uint32_t hkdpLeaseSid[SWAP_LAYERS] = { 0u, 0u, 0u, 0u };
	bool hkdpHasLease[SWAP_LAYERS] = { false, false, false, false };
	bool hkdpTagged[SWAP_LAYERS] = { false, false, false, false };
	bool hkdpHasDualReadLock[SWAP_LAYERS] = { false, false, false, false };
	uint8_t hkdpDualReadSlot[SWAP_LAYERS] = { 0u, 0u, 0u, 0u };
	uint8_t hkdpEffKind[SWAP_LAYERS] = { 0u, 0u, 0u, 0u };
	uint8_t hkdpEffSlot[SWAP_LAYERS] = { 0u, 0u, 0u, 0u };
	uint32_t hkdpEffGen[SWAP_LAYERS] = { 0u, 0u, 0u, 0u };
	for (unsigned l = 0u; l < SWAP_LAYERS; l++) {
		if (effSurfaces[l] == nullptr) {
			continue;
		}
		const bool isRetUi = ((l == 1u && usingRetainedL1) || (l == 2u && usingRetainedL2));
		const uint32_t sidL = isRetUi ? fLastLayer1Sid : swapWord(swap, SWAP_SURFACE(l));
		uint8_t dk = isRetUi ? fLastLayer1Kind : ((directKind != nullptr) ? directKind[l] : 0u);
		uint8_t ds = isRetUi ? fLastLayer1Slot : ((directSlotIn != nullptr) ? directSlotIn[l] : 0u);
		uint32_t dg = isRetUi ? fLastLayer1Gen : ((directGenIn != nullptr) ? directGenIn[l] : 0u);
		if (hakios_r954_k58_should_reread_tag_post_fence(gFuxiDpuR954K58 != 0u, dk)) {
			uint8_t rk0 = 0u, rs0 = 0u;
			uint32_t rg0 = 0u;
			bool upgradedFromHk10 = false;
			readSurfaceMagicTag(effSurfaces[l], fPanelWidth, fPanelHeight, fWidth, fHeight, &rk0, &rs0, &rg0);
			hakios_r954_k58_resolve_post_fence_tag(
			    gFuxiDpuR954K58 != 0u, dk, ds, dg, rk0, rs0, rg0,
			    &dk, &ds, &dg, &upgradedFromHk10);
			if (upgradedFromHk10) {
				__atomic_fetch_add(&gK58StaleHk10Upgrade, 1ULL, __ATOMIC_RELAXED);
				__atomic_fetch_add(&fuxiDpuDualTagRefresh, 1, __ATOMIC_RELAXED);
			}
		}
		if (dk >= 2u && dk <= 4u) {
			bool leaseValid = (dg != 0u && ds < 4u && fuxiDpuValidateDirectLease(ds, dg));
			if (!leaseValid) {
				/* r880 闭环① (#1500): 重读行 2400，若已被本帧改写为新代 HKDP 或 HK10/0u 则即时纠偏，根治 S11896/S11897 误丢 UI */
				uint8_t rk = 0u, rs = 0u;
				uint32_t rg = 0u;
				readSurfaceMagicTag(effSurfaces[l], fPanelWidth, fPanelHeight, fWidth, fHeight, &rk, &rs, &rg);
				bool rUpdL = false;
				bool rHoldL = false;
				const bool inHkdpL = (sidL != 0u && hakios_r930_sid16_contains(&gFuxiHkdpSids, sidL));
				hakios_r955_k59_resolve_stale_hkdp_reread(
				    gFuxiDpuR955K59 != 0u, inHkdpL, isRetUi,
				    dk, ds, dg, rk, rs, rg,
				    &dk, &ds, &dg, &rUpdL, &rHoldL);
				if (rUpdL) {
					if (dk >= 2u && dk <= 4u) {
						leaseValid = fuxiDpuValidateDirectLease(ds, dg);
					}
					__atomic_fetch_add(&fuxiDpuDualTagRefresh, 1, __ATOMIC_RELAXED);
				} else if (rHoldL) {
					__atomic_fetch_add(&gK59ZeroTagHkdpHold, 1ULL, __ATOMIC_RELAXED);
				}
			}
			if (dk >= 2u && dk <= 4u) {
				hkdpTagged[l] = true;
				if (leaseValid) {
					hkdpHasLease[l] = true;
					hkdpLeaseSlot[l] = ds;
					hkdpLeaseGen[l] = dg;
					hkdpLeaseSid[l] = sidL;
					const uint8_t * b = fuxiDpuDirectSlotBuf(ds);
					if (b != nullptr && (hakios_gpu_wait_direct_slot == nullptr ||
					    hakios_gpu_wait_direct_slot(ds, SWAP_GPU_MS))) {
						__asm__ volatile("dsb sy" ::: "memory");
						if (l >= 1u && fNativeLayer1 != nullptr && sidL != 0u) {
							const uint8_t * cached = fgCacheStoreFrom(sidL, dg, b);
							if (cached != nullptr) {
								hkdpBuf[l] = cached;
								hkdpBufStride[l] = fPanelWidth * 4u;
							} else {
								hkdpBuf[l] = b;
								hkdpBufStride[l] = kFuxiDpuDirectStride;
							}
						} else {
							hkdpBuf[l] = b;
							hkdpBufStride[l] = kFuxiDpuDirectStride;
						}
					}
				} else if (l >= 1u && sidL != 0u && dg != 0u) {
					/* r929 K2b: exact (sid, gen) -> 4-slot AcquireDualFgReadLock -> same-sid Cached FG (nf1_skip == 0) */
					const bool hasAlt = (gFuxiDpuR929Slot4 != 0u && gFuxiNativeLayer1Alt != nullptr);
					const int exactIdx = hakios_r929_fg_cache_find_exact(&gFuxiFgCache, sidL, dg, hasAlt);
					if (exactIdx >= 0 && fgCacheBufAt((uint32_t)exactIdx) != nullptr) {
						hakios_r929_fg_cache_touch(&gFuxiFgCache, (uint32_t)exactIdx);
						hkdpBuf[l] = fgCacheBufAt((uint32_t)exactIdx);
						hkdpBufStride[l] = fPanelWidth * 4u;
						__atomic_fetch_add(&fuxiDpuNativeFgHits, 1, __ATOMIC_RELAXED);
					} else {
						const uint8_t * dualFgBuf = nullptr;
						if (ds < 4u && fuxiDpuAcquireDualFgReadLock(ds, dg, sidL, &dualFgBuf)) {
							__asm__ volatile("dsb sy" ::: "memory");
							const uint8_t * cached = fgCacheStoreFrom(sidL, dg, dualFgBuf);
							if (cached != nullptr) {
								fuxiDpuReleaseDualFgReadLock(ds);
								hkdpBuf[l] = cached;
								hkdpBufStride[l] = fPanelWidth * 4u;
							} else {
								hkdpBuf[l] = dualFgBuf;
								hkdpBufStride[l] = kFuxiDpuDirectStride;
								hkdpHasDualReadLock[l] = true;
								hkdpDualReadSlot[l] = ds;
							}
							__atomic_fetch_add(&fuxiDpuNativeFgHits, 1, __ATOMIC_RELAXED);
						} else {
							uint32_t recSlot = 0xffffffffu, recGen = 0u;
							if (fuxiDpuAcquireDualFgReadLockBySid(sidL, &recSlot, &recGen, &dualFgBuf)) {
								__asm__ volatile("dsb sy" ::: "memory");
								ds = (uint8_t)recSlot;
								dg = recGen;
								const uint8_t * cached = fgCacheStoreFrom(sidL, recGen, dualFgBuf);
								if (cached != nullptr) {
									fuxiDpuReleaseDualFgReadLock(recSlot);
									hkdpBuf[l] = cached;
									hkdpBufStride[l] = fPanelWidth * 4u;
								} else {
									hkdpBuf[l] = dualFgBuf;
									hkdpBufStride[l] = kFuxiDpuDirectStride;
									hkdpHasDualReadLock[l] = true;
									hkdpDualReadSlot[l] = (uint8_t)recSlot;
								}
								__atomic_fetch_add(&gK52SidFgRecov, 1ULL, __ATOMIC_RELAXED);
								__atomic_fetch_add(&fuxiDpuNativeFgHits, 1, __ATOMIC_RELAXED);
							} else if (gFuxiDpuR929Slot4 != 0u) {
								const int sidIdx = hakios_r929_fg_cache_find_sid(&gFuxiFgCache, sidL, hasAlt);
								if (sidIdx >= 0 && fgCacheBufAt((uint32_t)sidIdx) != nullptr) {
									hakios_r929_fg_cache_touch(&gFuxiFgCache, (uint32_t)sidIdx);
									hkdpBuf[l] = fgCacheBufAt((uint32_t)sidIdx);
									hkdpBufStride[l] = fPanelWidth * 4u;
									__atomic_fetch_add(&fuxiDpuNativeFgHits, 1, __ATOMIC_RELAXED);
								}
							}
						}
					}
				}
			}
		}
		if (!hkdpTagged[l] && l >= 1u && sidL != 0u) {
			const bool isDispBgraL = (isNativeBGRA(effSurfaces[l]) &&
			    fWidth != 0u && fHeight != 0u &&
			    effSurfaces[l]->info.width == fWidth && effSurfaces[l]->info.height == fHeight);
			if (hakios_r954_k58_is_untagged_hkdp_shell(
			    gFuxiDpuR954K58 != 0u, l, dk, sidL, isDispBgraL,
			    hakios_r930_sid16_contains(&gFuxiHkdpSids, sidL))) {
				hkdpTagged[l] = true;
				const bool hasAlt = (gFuxiDpuR929Slot4 != 0u && gFuxiNativeLayer1Alt != nullptr);
				const uint8_t * dualFgBuf = nullptr;
				uint32_t recSlot = 0xffffffffu, recGen = 0u;
				if (fuxiDpuAcquireDualFgReadLockBySid(sidL, &recSlot, &recGen, &dualFgBuf)) {
					__asm__ volatile("dsb sy" ::: "memory");
					ds = (uint8_t) recSlot;
					dg = recGen;
					dk = 2u;
					const uint8_t * cached = fgCacheStoreFrom(sidL, recGen, dualFgBuf);
					if (cached != nullptr) {
						fuxiDpuReleaseDualFgReadLock(recSlot);
						hkdpBuf[l] = cached;
						hkdpBufStride[l] = fPanelWidth * 4u;
					} else {
						hkdpBuf[l] = dualFgBuf;
						hkdpBufStride[l] = kFuxiDpuDirectStride;
						hkdpHasDualReadLock[l] = true;
						hkdpDualReadSlot[l] = (uint8_t) recSlot;
					}
					__atomic_fetch_add(&gK52SidFgRecov, 1ULL, __ATOMIC_RELAXED);
					__atomic_fetch_add(&fuxiDpuNativeFgHits, 1, __ATOMIC_RELAXED);
				} else if (gFuxiDpuR929Slot4 != 0u) {
					const int sidIdx = hakios_r929_fg_cache_find_sid(&gFuxiFgCache, sidL, hasAlt);
					if (sidIdx >= 0 && fgCacheBufAt((uint32_t) sidIdx) != nullptr) {
						hakios_r929_fg_cache_touch(&gFuxiFgCache, (uint32_t) sidIdx);
						hkdpBuf[l] = fgCacheBufAt((uint32_t) sidIdx);
						hkdpBufStride[l] = fPanelWidth * 4u;
						dk = 2u;
						__atomic_fetch_add(&fuxiDpuNativeFgHits, 1, __ATOMIC_RELAXED);
					}
				}
			}
		}
		hkdpEffKind[l] = dk;
		hkdpEffSlot[l] = ds;
		hkdpEffGen[l] = dg;
		if (l >= 1u && !hkdpTagged[l] && sidL != 0u) {
			hakios_r929_fg_cache_invalidate_sid(&gFuxiFgCache, sidL);
			if (l == 1u && sid1 == fNativeLayer1Sid) {
				fNativeLayer1Valid = false;
				fNativeLayer1Sid = 0u;
				fNativeLayer1Gen = 0u;
			}
		}
	}
	const uint64_t tStart = mach_absolute_time();
	uint64_t tAfterL0 = tStart, tAfterCopy = tStart;
	/* 高速多图层视频播放期间 (!fSettling) 强制跳过 gFilter==1 的 CPU 双线性插值，命中 6 核 4 像素透明零跳过极速路径 (~2ms vs 21ms) */
	const bool savedSuppressFilter = fSuppressFilter;
	if (!fSettling) {
		fSuppressFilter = true;
	}
	const size_t frameBytes = (size_t) fPanelHeight * fPanelWidth * 4;
	uint32_t cleared = swapWord(swap, SWAP_LAYERS_CLEARED);
	uint32_t sid0 = swapWord(swap, SWAP_SURFACE(0));
	MiniIOSurface * baseSurf = nullptr;
	int32_t src0[4] = { 0, 0, 0, 0 }, dst0[4] = { 0, 0, 0, 0 };
	bool drewAny = false;

	/* 检测是否可走单趟零拷贝底图融合 (fNativeLayer0 + layer 1 -> fNativeFrame)，彻底消灭 10.37MB copyFrameParallel！ */
	unsigned fgCount = 0, fgIdx = 0;
	bool fgCoversAll = false;
	bool hasHdrFg = false;
	for (unsigned layer = 1; layer < SWAP_LAYERS; layer++) {
		MiniIOSurface * s = effSurfaces[layer];
		if (!isNativeBGRA(s)) {
			if (isHdrCompatSurface(s)) {
				hasHdrFg = true;
			}
			continue;
		}
		fgCount++;
		fgIdx = layer;
		int32_t d[4];
		if ((layer == 1u && usingRetainedL1) || (layer == 2u && usingRetainedL2)) {
			memcpy(d, fLastLayer1Dst, sizeof(d));
		} else {
			memcpy(d, swap + SWAP_DEST(layer), sizeof(d));
		}
		fgCoversAll = (d[2] <= 0 || d[3] <= 0 ||
		    (d[0] <= 0 && d[1] <= 0 && d[0] + d[2] >= (int32_t) fWidth && d[1] + d[3] >= (int32_t) fHeight));
	}
	bool fuseBgIntoFg = miniHdrCanFuseBgIntoFg(fNativeLayer0 != nullptr, fgCount, fgCoversAll, hasHdrFg);
	if (fuseBgIntoFg && fgIdx < SWAP_LAYERS && hkdpTagged[fgIdx] && hkdpBuf[fgIdx] == nullptr) {
		/* r862/r929: 若唯一前景为已消费 HKDP 空壳将被跳过，禁融合确保底图写进 fNativeFrame */
		fuseBgIntoFg = false;
	}
	bool k51SurfPres[SWAP_LAYERS];
	bool k51HasBuf[SWAP_LAYERS];
	for (unsigned l = 0u; l < SWAP_LAYERS; l++) {
		k51SurfPres[l] = (effSurfaces[l] != nullptr);
		k51HasBuf[l] = (hkdpBuf[l] != nullptr);
	}
	const bool k51KeepMissingFg = hakios_r940_k51_should_keep_screen_on_missing_hkdp_fg(
	    gFuxiDpuR940K51 != 0u, outKeepScreen != nullptr, fGraphics,
	    SWAP_LAYERS, k51SurfPres, hkdpTagged, k51HasBuf);
	const bool legacyKeepMissingFg = (outKeepScreen != nullptr && sid0 == 0u && !(cleared & 1u) && !hasHdrFg &&
	    fgCount == 1u && fgIdx < SWAP_LAYERS && hkdpTagged[fgIdx] && hkdpBuf[fgIdx] == nullptr && fGraphics);
	if (k51KeepMissingFg || legacyKeepMissingFg) {
		/* r940 K51: 任意前景 HKDP 无源时严禁跳过 UI 刷裸底图（含抖音视频帧 sid0!=0），保屏 1 帧消灭闪屏 */
		if (k51KeepMissingFg) {
			__atomic_fetch_add(&gK51FgKeepScreen, 1ULL, __ATOMIC_RELAXED);
		}
		for (unsigned l = 0u; l < SWAP_LAYERS; l++) {
			if (hkdpHasLease[l]) {
				if (gFuxiDpuR955K59 != 0u && l >= 1u && hkdpBuf[l] != nullptr && hkdpLeaseSid[l] != 0u) {
					fuxiDpuReleaseDirectLeaseKeepFgMeta(hkdpLeaseSlot[l], hkdpLeaseGen[l], hkdpLeaseSid[l]);
				} else {
					fuxiDpuReleaseDirectLease(hkdpLeaseSlot[l], hkdpLeaseGen[l]);
				}
			}
			if (hkdpHasDualReadLock[l]) {
				fuxiDpuReleaseDualFgReadLock(hkdpDualReadSlot[l]);
			}
		}
		fSuppressFilter = savedSuppressFilter;
		*outKeepScreen = true;
		return true;
	}

	auto freezeCurrentDpuFrontAsBg = [&]() -> bool {
		if (!fuxiDpuFlipActive() || fuxiPanelLock == nullptr) {
			return false;
		}
		const uint8_t * frontSrc = nullptr;
		uint32_t frontStride = 0u;
		uint32_t frontSlot = 0xffffffffu;
		IOLockLock(fuxiPanelLock);
		if (fuxiDpuFrontIdx < 4u && fuxiDpuBuf[fuxiDpuFrontIdx] != nullptr) {
			frontSlot = fuxiDpuFrontIdx;
			frontSrc = fuxiDpuBuf[frontSlot];
			frontStride = fuxiDpuSlotStride[frontSlot];
		}
		IOLockUnlock(fuxiPanelLock);
		if (frontSrc == nullptr || frontStride < fPanelWidth * 4u) {
			return false;
		}
		if (frontStride == kFuxiDpuDirectStride && frontSlot < 4u && hakios_gpu_wait_direct_slot != nullptr) {
			(void)hakios_gpu_wait_direct_slot(frontSlot, SWAP_GPU_MS);
		}
		__asm__ volatile("dsb sy" ::: "memory");
		if (fNativeLayer0 != nullptr) {
			copyFrameParallel(fNativeLayer0, fPanelWidth * 4, frontSrc, frontStride, fPanelWidth, fPanelHeight, false);
			tAfterL0 = mach_absolute_time();
			fNativeLayer0Valid = true;
			fNativeLayer0HasContent = true;
			if (fuseBgIntoFg) {
				tAfterCopy = tAfterL0;
			} else {
				copyFrameParallel(fNativeFrame, fPanelWidth * 4, fNativeLayer0, fPanelWidth * 4, fPanelWidth, fPanelHeight);
				tAfterCopy = mach_absolute_time();
			}
		} else {
			fuseBgIntoFg = false;
			copyFrameParallel(fNativeFrame, fPanelWidth * 4, frontSrc, frontStride, fPanelWidth, fPanelHeight, false);
			tAfterL0 = tAfterCopy = mach_absolute_time();
		}
		return true;
	};

	if (sid0 != 0 && isNativeBGRA(surfaces[0]) && !(hkdpTagged[0] && hkdpBuf[0] == nullptr)) {
		baseSurf = surfaces[0];
		memcpy(src0, swap + SWAP_SOURCE(0), sizeof(src0));
		memcpy(dst0, swap + SWAP_DEST(0), sizeof(dst0));
		if (!fSettling && !hkdpTagged[0]) {
			MiniIOSurface * prev = fLastLayer0;
			fLastLayer0 = MiniIOSurfaceCopy(sid0);
			if (prev != nullptr) {
				MiniIOSurfaceDrop(prev);
			}
			memcpy(fLastLayer0Src, src0, sizeof(src0));
			memcpy(fLastLayer0Dst, dst0, sizeof(dst0));
		} else if (!fSettling && hkdpTagged[0] && fLastLayer0 != nullptr) {
			MiniIOSurfaceDrop(fLastLayer0);
			fLastLayer0 = nullptr;
		}
		bool baseCoversAll = false;
		int32_t dx = dst0[0], dy = dst0[1], dw = dst0[2], dh = dst0[3];
		if (dw <= 0 || dh <= 0 ||
		    (dx <= 0 && dy <= 0 && dx + dw >= (int32_t) fWidth && dy + dh >= (int32_t) fHeight)) {
			baseCoversAll = true;
		}
		if (fNativeLayer0 != nullptr) {
			if (!baseCoversAll) {
				int32_t py0 = (int32_t) ((int64_t) dy * fPanelHeight / fHeight);
				int32_t py1 = (int32_t) (((int64_t) dy + dh) * fPanelHeight / fHeight);
				if (py0 < 0) py0 = 0;
				if (py1 > (int32_t) fPanelHeight) py1 = (int32_t) fPanelHeight;
				if (dx > 0 || dx + dw < (int32_t) fWidth) {
					bzero(fNativeLayer0, frameBytes);
				} else {
					if (py0 > 0) {
						bzero(fNativeLayer0, (size_t) py0 * fPanelWidth * 4);
					}
					if (py1 < (int32_t) fPanelHeight) {
						bzero(fNativeLayer0 + (size_t) py1 * fPanelWidth * 4,
						    (size_t) ((int32_t) fPanelHeight - py1) * fPanelWidth * 4);
					}
				}
			}
			drawLayer(baseSurf, src0, dst0, hkdpBuf[0], 0, false, fNativeLayer0, nullptr, 0, false,
			    hkdpBuf[0] != nullptr ? kFuxiDpuDirectStride : 0u);
			tAfterL0 = mach_absolute_time();
			fNativeLayer0Valid = true;
			fNativeLayer0HasContent = true;
			if (fuseBgIntoFg) {
				tAfterCopy = tAfterL0;
			} else {
				copyFrameParallel(fNativeFrame, fPanelWidth * 4, fNativeLayer0, fPanelWidth * 4, fPanelWidth, fPanelHeight);
				tAfterCopy = mach_absolute_time();
			}
		} else {
			fuseBgIntoFg = false;
			if (!baseCoversAll) {
				bzero(fNativeFrame, frameBytes);
			}
			drawLayer(baseSurf, src0, dst0, hkdpBuf[0], 0, false, fNativeFrame, nullptr, 0, false,
			    hkdpBuf[0] != nullptr ? kFuxiDpuDirectStride : 0u);
			tAfterL0 = tAfterCopy = mach_absolute_time();
		}
		drewAny = true;
	} else if (sid0 != 0 && hkdpTagged[0] && hkdpBuf[0] == nullptr) {
		/* r862 (#1225): L0 为已消费 HKDP 空壳（如下拉控制中心第 2 帧底图静止），严禁裸读 surfaces[0]->pixels()！
		 * 优先复用已冻结 fNativeLayer0，否则从当前 DPU 扫屏槽 fuxiDpuFrontIdx 安全冻结画面作为底图。 */
		if (fNativeLayer0 != nullptr && (fNativeLayer0Valid || fNativeLayer0HasContent)) {
			fNativeLayer0Valid = true;
			tAfterL0 = tStart;
			if (fuseBgIntoFg) {
				tAfterCopy = tStart;
			} else {
				copyFrameParallel(fNativeFrame, fPanelWidth * 4, fNativeLayer0, fPanelWidth * 4, fPanelWidth, fPanelHeight);
				tAfterCopy = mach_absolute_time();
			}
			drewAny = true;
		} else if (freezeCurrentDpuFrontAsBg()) {
			drewAny = true;
		} else {
			fuseBgIntoFg = false;
			bzero(fNativeFrame, frameBytes);
			tAfterL0 = tStart;
			tAfterCopy = mach_absolute_time();
		}
	} else if (sid0 != 0 && surfaces[0] != nullptr) {
		bool hdrL0Ok = false;
		if (isHdrCompatSurface(surfaces[0])) {
			memcpy(src0, swap + SWAP_SOURCE(0), sizeof(src0));
			memcpy(dst0, swap + SWAP_DEST(0), sizeof(dst0));
			uint8_t * dstTarget = (fNativeLayer0 != nullptr) ? fNativeLayer0 : fNativeFrame;
			bzero(dstTarget, frameBytes);
			hdrL0Ok = drawHdrCompatLayer(surfaces[0], src0, dst0, false, dstTarget);
			if (hdrL0Ok) {
				if (!fSettling) {
					MiniIOSurface * prev = fLastLayer0;
					fLastLayer0 = MiniIOSurfaceCopy(sid0);
					if (prev != nullptr) {
						MiniIOSurfaceDrop(prev);
					}
					memcpy(fLastLayer0Src, src0, sizeof(src0));
					memcpy(fLastLayer0Dst, dst0, sizeof(dst0));
				}
				tAfterL0 = mach_absolute_time();
				if (fNativeLayer0 != nullptr) {
					fNativeLayer0Valid = true;
					fNativeLayer0HasContent = true;
					if (fuseBgIntoFg) {
						tAfterCopy = tAfterL0;
					} else {
						copyFrameParallel(fNativeFrame, fPanelWidth * 4, fNativeLayer0, fPanelWidth * 4, fPanelWidth, fPanelHeight);
						tAfterCopy = mach_absolute_time();
					}
				} else {
					fuseBgIntoFg = false;
					tAfterCopy = tAfterL0;
				}
				drewAny = true;
			}
		}
		if (hdrL0Ok) {
			/* HDR/YCbCr layer0 cleanly converted to BGRA8888 */
		} else if (fNativeLayer0 != nullptr && (fNativeLayer0Valid || fNativeLayer0HasContent)) {
			fNativeLayer0Valid = true;
			tAfterL0 = tStart;
			if (fuseBgIntoFg) {
				tAfterCopy = tStart;
			} else {
				copyFrameParallel(fNativeFrame, fPanelWidth * 4, fNativeLayer0, fPanelWidth * 4, fPanelWidth, fPanelHeight);
				tAfterCopy = mach_absolute_time();
			}
			drewAny = true;
		} else {
			fuseBgIntoFg = false;
			bzero(fNativeFrame, frameBytes);
			tAfterL0 = tStart;
			tAfterCopy = mach_absolute_time();
		}
	} else if (sid0 == 0 && !(cleared & 1u) && fNativeLayer0 != nullptr && fNativeLayer0Valid) {
		/* 抖音等播放器每隔 ~33ms 发出仅更新 UI 层的 layers=0x2 (sid0=0) 帧：
		 * 当仅单全屏前景层时直接融合读取 fNativeLayer0 (cp=0us)，兼顾 0 微闪 + 0 队列积压！ */
		tAfterL0 = tStart;
		if (fuseBgIntoFg) {
			tAfterCopy = tStart;
		} else {
			copyFrameParallel(fNativeFrame, fPanelWidth * 4, fNativeLayer0, fPanelWidth * 4, fPanelWidth, fPanelHeight);
			tAfterCopy = mach_absolute_time();
		}
		drewAny = true;
	} else if (sid0 == 0 && !(cleared & 1u)) {
		/* 单图层 dpuFlip 切入多图层 sid0=0 时防前景透明 UI 别名冲突：
		 * 若 fLastLayer0 与本帧前景层 surfaces[1..3] 指向同一块活体 2 缓冲表面（已被 backboardd 清黑重画透明 UI），
		 * 严禁将其冻结覆盖底图，优先沿用 fNativeLayer0 已有冻结底图兜底，彻底根治抖音切层黑闪/发闪！ */
		bool baseAliasedWithFg = false;
		if (fLastLayer0 != nullptr) {
			for (unsigned layer = 1; layer < SWAP_LAYERS; layer++) {
				if (surfaces[layer] == fLastLayer0) {
					baseAliasedWithFg = true;
					break;
				}
			}
		}
		MiniIOSurface * k46DualBgTmp = nullptr;
		MiniIOSurface * k46RecovSurf = (!baseAliasedWithFg) ? fLastLayer0 : nullptr;
		if (gFuxiK46NoScaleGuard != 0u && k46RecovSurf == nullptr && fDualBgSid != 0u) {
			k46DualBgTmp = MiniIOSurfaceCopy(fDualBgSid);
			bool tmpAliased = false;
			if (k46DualBgTmp != nullptr) {
				for (unsigned layer = 1; layer < SWAP_LAYERS; layer++) {
					if (surfaces[layer] == k46DualBgTmp) {
						tmpAliased = true;
						break;
					}
				}
			}
			if (!tmpAliased && k46DualBgTmp != nullptr) {
				k46RecovSurf = k46DualBgTmp;
			}
		}
		bool k46RecovOk = false;
		if (k46RecovSurf != nullptr && k46RecovSurf->pixels() != nullptr &&
		    (isNativeBGRA(k46RecovSurf) || isHdrCompatSurface(k46RecovSurf))) {
			baseSurf = k46RecovSurf;
			if (k46RecovSurf == fLastLayer0) {
				memcpy(src0, fLastLayer0Src, sizeof(src0));
				memcpy(dst0, fLastLayer0Dst, sizeof(dst0));
			} else {
				memcpy(src0, fDualBgSrc, sizeof(src0));
				memcpy(dst0, fDualBgDst, sizeof(dst0));
			}
			bool baseCoversAll = false;
			int32_t dx = dst0[0], dy = dst0[1], dw = dst0[2], dh = dst0[3];
			if (dw <= 0 || dh <= 0 ||
			    (dx <= 0 && dy <= 0 && dx + dw >= (int32_t) fWidth && dy + dh >= (int32_t) fHeight)) {
				baseCoversAll = true;
			}
			if (fNativeLayer0 != nullptr) {
				/* r930 K46A: 检查 drawHdrCompatLayer 返回值，失败绝不留全黑 fNativeLayer0，自动跌落 VIG0 冻结兜底消灭 diag_f156 黑底 */
				if (isHdrCompatSurface(baseSurf)) {
					if (!baseCoversAll) {
						bzero(fNativeLayer0, frameBytes);
					}
					k46RecovOk = drawHdrCompatLayer(baseSurf, src0, dst0, false, fNativeLayer0);
				} else {
					if (!baseCoversAll) {
						bzero(fNativeLayer0, frameBytes);
					}
					drawLayer(baseSurf, src0, dst0, nullptr, 0, false, fNativeLayer0);
					k46RecovOk = true;
				}
				if (k46RecovOk) {
					tAfterL0 = mach_absolute_time();
					fNativeLayer0Valid = true;
					fNativeLayer0HasContent = true;
					if (fuseBgIntoFg) {
						tAfterCopy = tAfterL0;
					} else {
						copyFrameParallel(fNativeFrame, fPanelWidth * 4, fNativeLayer0, fPanelWidth * 4, fPanelWidth, fPanelHeight);
						tAfterCopy = mach_absolute_time();
					}
				}
			} else {
				fuseBgIntoFg = false;
				if (isHdrCompatSurface(baseSurf)) {
					if (!baseCoversAll) {
						bzero(fNativeFrame, frameBytes);
					}
					k46RecovOk = drawHdrCompatLayer(baseSurf, src0, dst0, false, fNativeFrame);
				} else {
					if (!baseCoversAll) {
						bzero(fNativeFrame, frameBytes);
					}
					drawLayer(baseSurf, src0, dst0, nullptr, 0, false, fNativeFrame);
					k46RecovOk = true;
				}
				if (k46RecovOk) {
					tAfterL0 = tAfterCopy = mach_absolute_time();
				}
			}
			if (k46RecovOk) {
				drewAny = true;
			}
		}
		if (k46DualBgTmp != nullptr) {
			MiniIOSurfaceDrop(k46DualBgTmp);
			k46DualBgTmp = nullptr;
		}
		if (k46RecovOk) {
			/* recovered valid BG */
		} else if (fNativeLayer0 != nullptr && fNativeLayer0HasContent) {
			fNativeLayer0Valid = true;
			tAfterL0 = tStart;
			if (fuseBgIntoFg) {
				tAfterCopy = tStart;
			} else {
				copyFrameParallel(fNativeFrame, fPanelWidth * 4, fNativeLayer0, fPanelWidth * 4, fPanelWidth, fPanelHeight);
				tAfterCopy = mach_absolute_time();
			}
			drewAny = true;
		} else if (freezeCurrentDpuFrontAsBg()) {
			/* r862 (#1225 漏点 1D): 单层 HKDP 切入 sid0==0 多图层时，从当前 fuxiDpuFrontIdx (4352B/4320B) 安全冻结当前屏幕作底图 */
			drewAny = true;
		} else {
			fuseBgIntoFg = false;
			bzero(fNativeFrame, frameBytes);
		}
	} else {
		if (cleared & 1u) {
			fNativeLayer0Valid = false;
			fNativeLayer0HasContent = false;
			if (fLastLayer0 != nullptr) {
				MiniIOSurfaceDrop(fLastLayer0);
				fLastLayer0 = nullptr;
			}
		}
		fuseBgIntoFg = false;
		bzero(fNativeFrame, frameBytes);
	}

	if (gFuxiDpuR954K58 != 0u) {
		for (unsigned ml = 1u; ml < SWAP_LAYERS; ml++) {
			MiniIOSurface * ms = effSurfaces[ml];
			if (ms == nullptr || hkdpTagged[ml] || hkdpBuf[ml] != nullptr || !isNativeBGRA(ms) ||
			    ms->pixels() == nullptr || fPanelWidth != 1080u || fPanelHeight != 2400u || fHeight <= 2400u ||
			    ms->info.width != fWidth || ms->info.height != fHeight ||
			    (uint64_t) 2401u * ms->info.bytesPerRow > ms->info.allocSize) {
				continue;
			}
			const uint32_t * mtag = (const uint32_t *) (ms->pixels() + (size_t) 2400u * ms->info.bytesPerRow);
			invalidateRange(mtag, 64);
			const bool mIsHkdp = hakios_r954_k58_tag_words_is_hkdp(mtag);
			if (hakios_r954_k58_check_mid_draw_hkdp(true, false, true, mIsHkdp) == 0u) {
				continue;
			}
			const bool mIsRet = ((ml == 1u && usingRetainedL1) || (ml == 2u && usingRetainedL2));
			const uint32_t mSid = mIsRet ? fLastLayer1Sid : swapWord(swap, SWAP_SURFACE(ml));
			const uint8_t mk = ((mtag[3] & 0x10u) != 0u) ? (((mtag[3] & 0x20u) != 0u) ? 4u : 3u) : 2u;
			uint8_t msSlot = (uint8_t) (mtag[3] & 3u);
			uint32_t msGen = mtag[4];
			hakios_r930_sid16_note(&gFuxiHkdpSids, ms->sid);
			hakios_r943_sid16_remove(gFuxiPrescaledSids.sids, ms->sid);
			hkdpTagged[ml] = true;
			hkdpEffKind[ml] = mk;
			hkdpEffSlot[ml] = msSlot;
			hkdpEffGen[ml] = msGen;
			if (msGen != 0u && msSlot < 4u && fuxiDpuValidateDirectLease(msSlot, msGen)) {
				hkdpHasLease[ml] = true;
				hkdpLeaseSlot[ml] = msSlot;
				hkdpLeaseGen[ml] = msGen;
				const uint8_t * mb = fuxiDpuDirectSlotBuf(msSlot);
				if (mb != nullptr && (hakios_gpu_wait_direct_slot == nullptr ||
				    hakios_gpu_wait_direct_slot(msSlot, SWAP_GPU_MS))) {
					__asm__ volatile("dsb sy" ::: "memory");
					const uint8_t * mc = (fNativeLayer1 != nullptr && mSid != 0u) ?
					    fgCacheStoreFrom(mSid, msGen, mb) : nullptr;
					if (mc != nullptr) {
						hkdpBuf[ml] = mc;
						hkdpBufStride[ml] = fPanelWidth * 4u;
					} else {
						hkdpBuf[ml] = mb;
						hkdpBufStride[ml] = kFuxiDpuDirectStride;
					}
				}
			} else if (mSid != 0u) {
				const uint8_t * dualFgBuf = nullptr;
				uint32_t recSlot = 0xffffffffu, recGen = 0u;
				const bool hasAlt = (gFuxiDpuR929Slot4 != 0u && gFuxiNativeLayer1Alt != nullptr);
				if (msSlot < 4u && msGen != 0u && fuxiDpuAcquireDualFgReadLock(msSlot, msGen, mSid, &dualFgBuf)) {
					__asm__ volatile("dsb sy" ::: "memory");
					const uint8_t * mc = fgCacheStoreFrom(mSid, msGen, dualFgBuf);
					if (mc != nullptr) {
						fuxiDpuReleaseDualFgReadLock(msSlot);
						hkdpBuf[ml] = mc;
						hkdpBufStride[ml] = fPanelWidth * 4u;
					} else {
						hkdpBuf[ml] = dualFgBuf;
						hkdpBufStride[ml] = kFuxiDpuDirectStride;
						hkdpHasDualReadLock[ml] = true;
						hkdpDualReadSlot[ml] = msSlot;
					}
				} else if (fuxiDpuAcquireDualFgReadLockBySid(mSid, &recSlot, &recGen, &dualFgBuf)) {
					__asm__ volatile("dsb sy" ::: "memory");
					hkdpEffSlot[ml] = (uint8_t) recSlot;
					hkdpEffGen[ml] = recGen;
					const uint8_t * mc = fgCacheStoreFrom(mSid, recGen, dualFgBuf);
					if (mc != nullptr) {
						fuxiDpuReleaseDualFgReadLock(recSlot);
						hkdpBuf[ml] = mc;
						hkdpBufStride[ml] = fPanelWidth * 4u;
					} else {
						hkdpBuf[ml] = dualFgBuf;
						hkdpBufStride[ml] = kFuxiDpuDirectStride;
						hkdpHasDualReadLock[ml] = true;
						hkdpDualReadSlot[ml] = (uint8_t) recSlot;
					}
				} else if (gFuxiDpuR929Slot4 != 0u) {
					const int sidIdx = hakios_r929_fg_cache_find_sid(&gFuxiFgCache, mSid, hasAlt);
					if (sidIdx >= 0 && fgCacheBufAt((uint32_t) sidIdx) != nullptr) {
						hakios_r929_fg_cache_touch(&gFuxiFgCache, (uint32_t) sidIdx);
						hkdpBuf[ml] = fgCacheBufAt((uint32_t) sidIdx);
						hkdpBufStride[ml] = fPanelWidth * 4u;
					}
				}
			}
			__atomic_fetch_add(&gK58MidDrawAbort, 1ULL, __ATOMIC_RELAXED);
			if (hkdpBuf[ml] == nullptr) {
				if (outKeepScreen != nullptr && fGraphics) {
					for (unsigned rl = 0u; rl < SWAP_LAYERS; rl++) {
						if (hkdpHasLease[rl]) {
							if (gFuxiDpuR955K59 != 0u && rl >= 1u && hkdpBuf[rl] != nullptr && hkdpLeaseSid[rl] != 0u) {
								fuxiDpuReleaseDirectLeaseKeepFgMeta(hkdpLeaseSlot[rl], hkdpLeaseGen[rl], hkdpLeaseSid[rl]);
							} else {
								fuxiDpuReleaseDirectLease(hkdpLeaseSlot[rl], hkdpLeaseGen[rl]);
							}
						}
						if (hkdpHasDualReadLock[rl]) {
							fuxiDpuReleaseDualFgReadLock(hkdpDualReadSlot[rl]);
						}
					}
					fSuppressFilter = savedSuppressFilter;
					__atomic_fetch_add(&gK51FgKeepScreen, 1ULL, __ATOMIC_RELAXED);
					*outKeepScreen = true;
					return true;
				}
				if (fuseBgIntoFg && ml == fgIdx) {
					fuseBgIntoFg = false;
				}
			}
		}
	}
	uint8_t * fgWcOut = nullptr;
	uint32_t fgWcBackIdx = 0xffffffffu;
	if (outDpuBackIdx != nullptr && drewAny && fuseBgIntoFg && fuxiDpuFlipActive() && !fSettling && !fDiff) {
		MiniIOSurface * fgS = effSurfaces[fgIdx];
		if (fgS != nullptr && fgS->pixels() != nullptr && fgS->info.bytesPerRow >= fPanelWidth * 4u) {
			int32_t fsrc[4], fdst[4];
			if ((fgIdx == 1u && usingRetainedL1) || (fgIdx == 2u && usingRetainedL2)) {
				memcpy(fsrc, fLastLayer1Src, sizeof(fsrc));
				memcpy(fdst, fLastLayer1Dst, sizeof(fdst));
			} else {
				memcpy(fsrc, swap + SWAP_SOURCE(fgIdx), sizeof(fsrc));
				memcpy(fdst, swap + SWAP_DEST(fgIdx), sizeof(fdst));
			}
			const bool fgFullGeo = fsrc[0] == 0 && fsrc[1] == 0 &&
			    (fsrc[2] <= 0 || fsrc[2] == (int32_t) fWidth) &&
			    (fsrc[3] <= 0 || fsrc[3] == (int32_t) fHeight) &&
			    fdst[0] == 0 && fdst[1] == 0 &&
			    (fdst[2] <= 0 || fdst[2] == (int32_t) fWidth) &&
			    (fdst[3] <= 0 || fdst[3] == (int32_t) fHeight);
			bool fgUnscaled = fgFullGeo &&
			    fgS->info.width == fPanelWidth && fgS->info.height == fPanelHeight &&
			    surfaceHolds(fgS, fPanelHeight, fPanelWidth);
			if (!fgUnscaled && fgFullGeo && fPanelWidth == 1080u && fPanelHeight == 2400u && fHeight > 2400u &&
			    fgS->info.width == fWidth && fgS->info.height == fHeight &&
			    surfaceHolds(fgS, fHeight, fWidth) &&
			    (uint64_t) 2401u * fgS->info.bytesPerRow <= fgS->info.allocSize) {
				if (fgIdx < SWAP_LAYERS && hkdpBuf[fgIdx] != nullptr) {
					fgUnscaled = true;
				} else {
					const uint32_t * tag = (const uint32_t *) (fgS->pixels() + (size_t) 2400u * fgS->info.bytesPerRow);
					invalidateRange(tag, 64);
					if (tag[0] == 0x484B3130u && tag[1] == 1080u && tag[2] == 2400u && tag[3] == 0xA7401080u) {
						fgUnscaled = true;
						if (gFuxiDpuR955K59 != 0u) {
							hakios_r943_sid16_remove(gFuxiHkdpSids.sids, fgS->sid);
						}
						hakios_r930_sid16_note(&gFuxiPrescaledSids, fgS->sid);
					} else if (gFuxiDpuR955K59 != 0u && hakios_r954_k58_tag_words_is_hkdp(tag)) {
						hakios_r930_sid16_note(&gFuxiHkdpSids, fgS->sid);
						hakios_r943_sid16_remove(gFuxiPrescaledSids.sids, fgS->sid);
						fgUnscaled = false;
					} else if (fuxiK46ShouldRescuePrescaled(fgS, fPanelWidth, fPanelHeight, fWidth, fHeight)) {
						fgUnscaled = true;
					}
				}
			}
			if (fgUnscaled && fuxiDpuBeginFrame(&fgWcBackIdx, &fgWcOut)) {
				*outDpuBackIdx = fgWcBackIdx;
			}
		}
	}

	bool k58EffPres[SWAP_LAYERS] = { false, false, false, false };
	bool k58EffBgra[SWAP_LAYERS] = { false, false, false, false };
	uint32_t k58EffW[SWAP_LAYERS] = { 0u, 0u, 0u, 0u };
	uint32_t k58EffH[SWAP_LAYERS] = { 0u, 0u, 0u, 0u };
	for (unsigned el = 0u; el < SWAP_LAYERS; el++) {
		if (effSurfaces[el] != nullptr) {
			k58EffPres[el] = true;
			k58EffBgra[el] = isNativeBGRA(effSurfaces[el]);
			k58EffW[el] = effSurfaces[el]->info.width;
			k58EffH[el] = effSurfaces[el]->info.height;
		}
	}
	const uint32_t uiRetLayer = hakios_r954_k58_pick_ui_overlay_layer(
	    gFuxiDpuR954K58 != 0u, k58EffPres, k58EffBgra, k58EffW, k58EffH, fWidth, fHeight);
	for (unsigned layer = 1; layer < SWAP_LAYERS; layer++) {
		MiniIOSurface * s = effSurfaces[layer];
		if (!isNativeBGRA(s)) {
			if (isHdrCompatSurface(s)) {
				int32_t hsrc[4], hdst[4];
				memcpy(hsrc, swap + SWAP_SOURCE(layer), sizeof(hsrc));
				memcpy(hdst, swap + SWAP_DEST(layer), sizeof(hdst));
				if (drawHdrCompatLayer(s, hsrc, hdst, true, fNativeFrame)) {
					drewAny = true;
				}
			}
			continue;
		}
		int32_t src[4], dst[4];
		const bool isRetUiLayer = ((layer == 1u && usingRetainedL1) || (layer == 2u && usingRetainedL2));
		if (isRetUiLayer) {
			memcpy(src, fLastLayer1Src, sizeof(src));
			memcpy(dst, fLastLayer1Dst, sizeof(dst));
		} else {
			memcpy(src, swap + SWAP_SOURCE(layer), sizeof(src));
			memcpy(dst, swap + SWAP_DEST(layer), sizeof(dst));
		}
		if (hkdpTagged[layer] && hkdpBuf[layer] == nullptr) {
			/* r862/r929: 任意前景层为无源已消费 HKDP 空壳时严禁裸读空壳 pixels */
			__atomic_fetch_add(&fuxiDpuNativeFgSkip, 1, __ATOMIC_RELAXED);
			continue;
		}
		const uint8_t * fgSnap = hkdpBuf[layer];
		const uint32_t fgSnapStride = (fgSnap != nullptr) ? hkdpBufStride[layer] : 0u;
		if (fuseBgIntoFg && layer == fgIdx) {
			if (fgWcOut != nullptr) {
				drawLayer(s, src, dst, fgSnap, 0, true, fgWcOut, fNativeLayer0, fPanelWidth * 4, true, fgSnapStride, kFuxiDpuDirectStride);
			} else {
				drawLayer(s, src, dst, fgSnap, 0, true, fNativeFrame, fNativeLayer0, fPanelWidth * 4, false, fgSnapStride);
			}
		} else {
			drawLayer(s, src, dst, fgSnap, 0, true, fNativeFrame, nullptr, 0, false, fgSnapStride);
		}
		if (layer == uiRetLayer) {
			const uint32_t retSid = isRetUiLayer ? fLastLayer1Sid :
			    ((layer == 1u) ? sid1 : swapWord(swap, SWAP_SURFACE(layer)));
			recordRetainedLayer1(s, retSid, src, dst, hkdpEffKind[layer], hkdpEffSlot[layer], hkdpEffGen[layer], (uint8_t) layer);
			if (layer == 1u && usingRetainedL1) {
				__atomic_fetch_add(&gK52RetainedL1Hits, 1ULL, __ATOMIC_RELAXED);
			} else if (layer == 2u && usingRetainedL2) {
				__atomic_fetch_add(&gK58L2UiRetainHits, 1ULL, __ATOMIC_RELAXED);
			}
		}
		drewAny = true;
	}
	for (unsigned l = 0u; l < SWAP_LAYERS; l++) {
		if (hkdpHasLease[l]) {
			if (gFuxiDpuR955K59 != 0u && l >= 1u && hkdpBuf[l] != nullptr && hkdpLeaseSid[l] != 0u) {
				fuxiDpuReleaseDirectLeaseKeepFgMeta(hkdpLeaseSlot[l], hkdpLeaseGen[l], hkdpLeaseSid[l]);
			} else {
				fuxiDpuReleaseDirectLease(hkdpLeaseSlot[l], hkdpLeaseGen[l]);
			}
		}
		if (hkdpHasDualReadLock[l]) {
			fuxiDpuReleaseDualFgReadLock(hkdpDualReadSlot[l]);
		}
	}
	fSuppressFilter = savedSuppressFilter;
	static uint32_t sComposeDiag = 0;
	if (drewAny && sComposeDiag < 10u) {
		const uint64_t tEnd = mach_absolute_time();
		int hw1 = 0;
		if (surfaces[1] != nullptr && fPanelWidth == 1080 && fPanelHeight == 2400 && fHeight > 2400 &&
		    surfaces[1]->info.width == fWidth && surfaces[1]->info.height == fHeight && surfaces[1]->pixels() != nullptr) {
			const uint32_t * tag1 = (const uint32_t *) (surfaces[1]->pixels() + (size_t) 2400 * surfaces[1]->info.bytesPerRow);
			if (tag1[0] == 0x484B3130u && tag1[1] == 1080u && tag1[2] == 2400u && tag1[3] == 0xA7401080u) {
				hw1 = 1;
			}
		}
		sComposeDiag++;
		IOLog("MiniIOMobileFramebuffer: composeMultiLayer #%u took %llu us (l0=%llu cp=%llu l1=%llu sid0=%u l0=%ux%u l1=%ux%u hw1=%d wc=%d thr=%u/%u settling=%d)\n",
		    sComposeDiag, micros(tEnd - tStart),
		    micros(tAfterL0 - tStart), micros(tAfterCopy - tAfterL0), micros(tEnd - tAfterCopy),
		    sid0,
		    surfaces[0] ? surfaces[0]->info.width : 0, surfaces[0] ? surfaces[0]->info.height : 0,
		    surfaces[1] ? surfaces[1]->info.width : 0, surfaces[1] ? surfaces[1]->info.height : 0,
		    hw1, fgWcOut != nullptr ? 1 : 0, fHelpersStarted + 1, fThreads, (int) fSettling);
	}
	return drewAny;
}

/*
 * The frame on the panel once more, filtered (fb_filter=2): the same layers from the same surfaces where show() put
 * them, nothing else (no turn to wait for, no swap to hand on, nothing counted). Its surfaces were held since.
 */
void
IOMobileFramebuffer::settle(const uint8_t * swap, MiniIOSurface ** surfaces)
{
	int32_t src[4], dst[4];

	if (!fGraphics || fLastShowDirect) {
		return;
	}
	fSettling = true;
	uint32_t swapLayers = 0;
	for (unsigned l = 0; l < SWAP_LAYERS; l++) {
		if (swapWord(swap, SWAP_SURFACE(l)) != 0) {
			swapLayers |= (1u << l);
		}
	}
	const uint32_t stSid0 = swapWord(swap, SWAP_SURFACE(0));
	const uint32_t stSid1 = swapWord(swap, SWAP_SURFACE(1));
	const uint32_t stSid2 = swapWord(swap, SWAP_SURFACE(2));
	const uint32_t stSid3 = swapWord(swap, SWAP_SURFACE(3));
	const uint32_t stCleared = swapWord(swap, SWAP_LAYERS_CLEARED);
	const bool stS0DispBgra = (surfaces[0] != nullptr && isNativeBGRA(surfaces[0]) &&
	    fWidth != 0u && fHeight != 0u && surfaces[0]->info.width == fWidth && surfaces[0]->info.height == fHeight);
	const bool stRetainL1Need = hakios_r955_k59_should_retain_ui_l1(
	    gFuxiDpuR955K59 != 0u, gFuxiDpuR943K52 != 0u, fLastLayer1Layer,
	    stSid0, stSid1, stSid2, stSid3, stCleared,
	    fLastLayer1Active && fLastLayer1 != nullptr, fLastLayer1Sid, stS0DispBgra);
	bool settleUseRetL1 = false;
	const uint32_t settleAct = hakios_r955_k59_settle_action(
	    gFuxiDpuR955K59 != 0u, swapLayers, fNativeFrame != nullptr, stRetainL1Need, &settleUseRetL1);
	if (gFuxiDpuR955K59 != 0u && stRetainL1Need && settleAct != HAKIOS_R955_K59_SETTLE_LEGACY) {
		__atomic_fetch_add(&gK59SettleRetainGuard, 1ULL, __ATOMIC_RELAXED);
	}
	bool settleKeep = false;
	if (settleAct == HAKIOS_R955_K59_SETTLE_SKIP) {
		/* r955 K59-D: 存在活跃保留 UI 且无合成缓冲，跳过 settle 杜绝裸视频擦空 UI */
	} else if (settleAct == HAKIOS_R955_K59_SETTLE_COMPOSE &&
	    composeMultiLayerToNative(swap, surfaces, nullptr, nullptr, nullptr, nullptr,
	        gFuxiDpuR954K58 != 0u ? &settleKeep : nullptr, settleUseRetL1)) {
		if (!settleKeep) {
			blitNativeFrame(fNativeFrame, fPanelWidth * 4, 0);
		}
	} else if (!settleUseRetL1) {
		const bool settleDpuFlip = fuxiDpuFlipActive();
		bool settleDrewNative = false;
		for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
			MiniIOSurface * s = surfaces[layer];

			if (!isNativeBGRA(s)) {
				if (isHdrCompatSurface(s)) {
					memcpy(src, swap + SWAP_SOURCE(layer), sizeof(src));
					memcpy(dst, swap + SWAP_DEST(layer), sizeof(dst));
					if (settleDpuFlip) {
						if (fNativeFrame != nullptr) {
							if (!settleDrewNative) {
								bzero(fNativeFrame, (size_t) fPanelHeight * fPanelWidth * 4u);
							}
							if (drawHdrCompatLayer(s, src, dst, layer > 0, fNativeFrame)) {
								settleDrewNative = true;
							}
						}
					} else {
						drawHdrCompatLayer(s, src, dst, layer > 0);
					}
				}
				continue;
			}
			memcpy(src, swap + SWAP_SOURCE(layer), sizeof(src));
			memcpy(dst, swap + SWAP_DEST(layer), sizeof(dst));
			uint8_t stKind = 0u, stSlot = 0u;
			uint32_t stGen = 0u;
			readSurfaceMagicTag(s, fPanelWidth, fPanelHeight, fWidth, fHeight, &stKind, &stSlot, &stGen);
			if (stKind >= 2u && stKind <= 4u) {
				continue;
			}
			if (settleDpuFlip) {
				if (fNativeFrame != nullptr) {
					const bool coversAll = (dst[2] <= 0 || dst[3] <= 0 ||
					    (dst[0] <= 0 && dst[1] <= 0 && dst[0] + dst[2] >= (int32_t) fWidth && dst[1] + dst[3] >= (int32_t) fHeight));
					if (!settleDrewNative && (layer > 0 || !coversAll)) {
						bzero(fNativeFrame, (size_t) fPanelHeight * fPanelWidth * 4u);
					}
					drawLayer(s, src, dst, nullptr, 0, layer > 0, fNativeFrame);
					settleDrewNative = true;
				}
			} else {
				drawLayer(s, src, dst, nullptr, 0, layer > 0);
			}
		}
		if (settleDrewNative) {
			blitNativeFrame(fNativeFrame, fPanelWidth * 4u, 0);
		}
	}
	fSettling = false;
	fStatSettled++;
}

/* 仅在 presenter 单线程中同步录屏乒乓表面引用，杜绝跨线程释放 UAF；未录屏时分支预测直接返回 false (0 us) */
bool
IOMobileFramebuffer::fbRecSyncStart(void)
{
	uint32_t w0 = __atomic_load_n(&gRecWantSid[0], __ATOMIC_ACQUIRE);
	uint32_t w1 = __atomic_load_n(&gRecWantSid[1], __ATOMIC_ACQUIRE);
	if (__builtin_expect((w0 == 0u || w1 == 0u) && gRecSurf[0] == nullptr && gRecSurf[1] == nullptr, 1)) {
		__atomic_store_n(&gRecLastPubAbs, 0u, __ATOMIC_RELAXED);
		return false;
	}
	if (w0 != 0u && w1 != 0u) {
		uint64_t ping = __atomic_load_n(&gRecLastPingAbs, __ATOMIC_ACQUIRE);
		uint64_t timeoutTicks = 0;
		nanoseconds_to_absolutetime(5000000000ULL, &timeoutTicks);
		if (ping != 0 && (mach_absolute_time() - ping) > timeoutTicks) {
			__atomic_store_n(&gRecWantSid[0], 0u, __ATOMIC_RELEASE);
			__atomic_store_n(&gRecWantSid[1], 0u, __ATOMIC_RELEASE);
			w0 = 0u;
			w1 = 0u;
		}
	} else {
		w0 = 0u;
		w1 = 0u;
	}
	const uint32_t want[2] = { w0, w1 };
	bool recChanged = false;
	for (uint32_t i = 0; i < 2u; i++) {
		if (want[i] != gRecBoundSid[i]) {
			recChanged = true;
			__atomic_store_n(&gRecLastPubAbs, 0u, __ATOMIC_RELAXED);
			if (gRecSurf[i] != nullptr) {
				MiniIOSurfaceDrop(gRecSurf[i]);
				gRecSurf[i] = nullptr;
			}
			__atomic_store_n(&gRecBoundSid[i], 0u, __ATOMIC_RELEASE);
			if (want[i] != 0u) {
				MiniIOSurface * s = MiniIOSurfaceCopy(want[i]);
				if (s != nullptr &&
				    s->info.width == fPanelWidth && s->info.height == fPanelHeight &&
				    s->info.bytesPerElement == 4 && s->info.planeCount == 0 &&
				    s->info.bytesPerRow >= fPanelWidth * 4 && s->pixels() != nullptr &&
				    surfaceHolds(s, fPanelHeight, fPanelWidth)) {
					gRecSurf[i] = s;
					__atomic_store_n(&gRecBoundSid[i], want[i], __ATOMIC_RELEASE);
				} else if (s != nullptr) {
					MiniIOSurfaceDrop(s);
				}
			}
		}
	}
	if (recChanged) {
		fbRecResetZeroCopy();
	}
	if (gRecSurf[0] == nullptr || gRecSurf[1] == nullptr || gRecBoundSid[0] == gRecBoundSid[1]) {
		for (uint32_t i = 0; i < 2u; i++) {
			if (gRecSurf[i] != nullptr) {
				MiniIOSurfaceDrop(gRecSurf[i]);
				gRecSurf[i] = nullptr;
			}
			__atomic_store_n(&gRecBoundSid[i], 0u, __ATOMIC_RELEASE);
		}
		fbRecResetZeroCopy();
		return false;
	}
	fbRecPollPendingTimeout();
	return true;
}

void
IOMobileFramebuffer::fbRecPublish(const uint8_t * src, uint32_t srcStride, bool forceSnap, bool invalSrc)
{
	if (src == nullptr || srcStride < fPanelWidth * 4) {
		return;
	}
	/* 录屏采集目标 60fps (16.67ms)：120Hz 下按 >=14ms (~71Hz) 节流镜像；1-shot 静止抓拍 (forceSnap) 绕过节流 */
	const uint64_t now = mach_absolute_time();
	const uint64_t lastPub = __atomic_load_n(&gRecLastPubAbs, __ATOMIC_ACQUIRE);
	if (!forceSnap && lastPub != 0u) {
		if (gRecMinIntervalTicks == 0u) {
			nanoseconds_to_absolutetime(14000000ULL, &gRecMinIntervalTicks);
		}
		if ((now - lastPub) < gRecMinIntervalTicks) {
			return;
		}
	}
	/* r862 修复 B3: 多图层 fbRecPublish 避免覆盖未翻出的挂起 back 槽，并严格尊重 inConvert(12ms) 与相位时钟对齐 */
	if (!forceSnap && gRecFlipLock != nullptr) {
		IOLockLock(gRecFlipLock);
		fbRecEnsureTicksLocked();
		if (gRecPendingFlipReady && (now - gRecReadStartAbs) >= gRec12msTicks) {
			fbRecCommitPendingLocked(now);
		}
		const bool skipPending = gRecPendingFlipReady;
		IOLockUnlock(gRecFlipLock);
		if (skipPending) {
			return;
		}
	}
	const uint32_t front = __atomic_load_n(&gRecFrontIdx, __ATOMIC_ACQUIRE) & 1u;
	const uint32_t back = front ^ 1u;
	MiniIOSurface * dst = gRecSurf[back];
	if (dst == nullptr || dst->pixels() == nullptr || dst->info.bytesPerRow < fPanelWidth * 4) {
		return;
	}
	copyFrameParallel(dst->pixels(), dst->info.bytesPerRow, src, srcStride, fPanelWidth, fPanelHeight, invalSrc);
	__asm__ volatile("dsb ishst" ::: "memory");
	if (gRecFlipLock != nullptr) {
		IOLockLock(gRecFlipLock);
		fbRecEnsureTicksLocked();
		const uint64_t flipNow = mach_absolute_time();
		gRecGpuPendingSlot = 0xffffffffu;
		gRecGpuPendingAt = 0u;
		gRecPhaseLastAbs = flipNow;
		gRecPhaseAcc = 0u;
		const uint32_t curSeq = __atomic_load_n(&gRecSeq, __ATOMIC_ACQUIRE);
		const bool inConvert = (!forceSnap && curSeq != 0u && gRecReadSeq == curSeq &&
		    gRecReadCount < 3u && (flipNow - gRecReadStartAbs) < gRec12msTicks);
		gRecPendingBack = back;
		if (inConvert) {
			gRecPendingFlipReady = true;
		} else {
			fbRecCommitPendingLocked(flipNow);
		}
		IOLockUnlock(gRecFlipLock);
	} else {
		__atomic_store_n(&gRecFrontIdx, back, __ATOMIC_RELEASE);
		__atomic_add_fetch(&gRecSeq, 1u, __ATOMIC_RELEASE);
		gShownSurface = __atomic_load_n(&gRecBoundSid[back], __ATOMIC_RELAXED);
		__atomic_store_n(&gRecLastPubAbs, now, __ATOMIC_RELEASE);
	}
}

/* 仅在 presenter 单线程上下文执行：抓取当前最新已呈现帧（兼容 HK10 常规槽、HKDP Direct 4352B 槽与双管道合成帧） */
int HAKIOS_R955_K59_NOFP
IOMobileFramebuffer::fbRecPublishSnapOneShot(void)
{
	if (!fGraphics || fSwapsShown == 0u) {
		return EAGAIN;
	}
	if (!fbRecSyncStart()) {
		return EINVAL;
	}
	const uint8_t * src = nullptr;
	uint32_t stride = 0u;
	if (fuxiDpuFlipActive() && fuxiPanelLock != nullptr) {
		const uint8_t * dmaSrc = nullptr;
		uint32_t dmaStride = 0u;
		uint32_t vigSlot = 0xffffffffu;
		uint32_t dmaSlot = 0xffffffffu;
		uint32_t pinMask = 0u;
		IOLockLock(fuxiPanelLock);
		const bool dualOn = fuxiDpuDualOn;
		uint32_t bufMask = 0u;
		for (uint32_t s = 0u; s < 4u; s++) {
			if (fuxiDpuBuf[s] != nullptr) {
				bufMask |= (1u << s);
			}
		}
		hakios_r955_k59_pick_snap_dual_slots(
		    gFuxiDpuR955K59 != 0u, bufMask,
		    fuxiDpuPendingIdx, fuxiDpuDmaPendingIdx,
		    fuxiDpuFrontIdx, dualOn, fuxiDpuDmaFrontIdx, fuxiDpuDualFgSlot,
		    &vigSlot, &dmaSlot);
		if (vigSlot < 4u && fuxiDpuBuf[vigSlot] != nullptr) {
			src = fuxiDpuBuf[vigSlot];
			stride = fuxiDpuSlotStride[vigSlot];
		}
		if (gFuxiDpuR955K59 != 0u && dmaSlot < 4u && dmaSlot != vigSlot &&
		    src != nullptr && fuxiDpuBuf[dmaSlot] != nullptr && fNativeFrame != nullptr) {
			dmaSrc = fuxiDpuBuf[dmaSlot];
			dmaStride = fuxiDpuSlotStride[dmaSlot];
			if ((fuxiDpuCpuWriteMask & (1u << vigSlot)) == 0u) {
				pinMask |= (1u << vigSlot);
			}
			if ((fuxiDpuCpuWriteMask & (1u << dmaSlot)) == 0u) {
				pinMask |= (1u << dmaSlot);
			}
			if (pinMask != 0u) {
				fuxiDpuCpuWriteMask |= pinMask;
				fuxiDpuInFlight++;
			}
		}
		IOLockUnlock(fuxiPanelLock);
		if (dmaSrc != nullptr && dmaStride >= fPanelWidth * 4u &&
		    src != nullptr && stride >= fPanelWidth * 4u && fNativeFrame != nullptr) {
			/* r955 K59-H: 硬件双管直出态下直接混合真实 VIG0 + DMA0 槽位至 fNativeFrame，绝不吐出纯 VIG0 裸视频 */
			if (stride == kFuxiDpuDirectStride && vigSlot < 4u && hakios_gpu_wait_direct_slot != nullptr) {
				(void)hakios_gpu_wait_direct_slot(vigSlot, SWAP_GPU_MS);
			}
			if (dmaStride == kFuxiDpuDirectStride && dmaSlot < 4u && hakios_gpu_wait_direct_slot != nullptr) {
				(void)hakios_gpu_wait_direct_slot(dmaSlot, SWAP_GPU_MS);
			}
			__asm__ volatile("dsb sy" ::: "memory");
			for (uint32_t y = 0u; y < fPanelHeight; y++) {
				uint32_t * outRow = (uint32_t *)(fNativeFrame + (size_t) y * fPanelWidth * 4u);
				const uint32_t * fgRow = (const uint32_t *)(dmaSrc + (size_t) y * dmaStride);
				const uint32_t * bgRow = (const uint32_t *)(src + (size_t) y * stride);
				alphaBlendSpan(outRow, fgRow, bgRow, (int32_t) fPanelWidth, true, true);
			}
			if (pinMask != 0u) {
				IOLockLock(fuxiPanelLock);
				fuxiDpuCpuWriteMask &= ~pinMask;
				if (fuxiDpuInFlight > 0u) {
					fuxiDpuInFlight--;
				}
				if (gFuxiDpuK32 != 0u) {
					IOLockWakeup(fuxiPanelLock, &fuxiDpuFrontIdx, false);
				}
				IOLockUnlock(fuxiPanelLock);
				pinMask = 0u;
			}
			src = fNativeFrame;
			stride = fPanelWidth * 4u;
		} else {
			if (pinMask != 0u) {
				IOLockLock(fuxiPanelLock);
				fuxiDpuCpuWriteMask &= ~pinMask;
				if (fuxiDpuInFlight > 0u) {
					fuxiDpuInFlight--;
				}
				if (gFuxiDpuK32 != 0u) {
					IOLockWakeup(fuxiPanelLock, &fuxiDpuFrontIdx, false);
				}
				IOLockUnlock(fuxiPanelLock);
				pinMask = 0u;
			}
			if (dualOn && fNativeFrame != nullptr && fNativeLayer0Valid) {
				src = fNativeFrame;
				stride = fPanelWidth * 4u;
			} else if (src != nullptr && stride == kFuxiDpuDirectStride &&
			    vigSlot < 4u && hakios_gpu_wait_direct_slot != nullptr) {
				(void)hakios_gpu_wait_direct_slot(vigSlot, SWAP_GPU_MS);
			}
		}
		__asm__ volatile("dsb sy" ::: "memory");
	} else {
		src = fBase;
		stride = fRowBytes;
	}
	if (src == nullptr || stride < fPanelWidth * 4u) {
		return EAGAIN;
	}
	fbRecPublish(src, stride, true);
	return 0;
}

/* r930 K46B: 录屏态硬件双管道 60Hz (>=16000us) 纯 Cached 源轻量合成发布，严禁回读 WC vigBuf/dmaBuf */
void HAKIOS_R955_K59_NOFP
IOMobileFramebuffer::fbRecPublishDualPipeCached(const uint8_t * swap, MiniIOSurface ** surfaces,
    uint8_t fgKind, uint32_t fgGen)
{
	if (gFuxiDpuRecDual == 0u || fNativeFrame == nullptr || fPanelWidth != 1080u || fPanelHeight != 2400u) {
		return;
	}
	const uint64_t nowAbs = mach_absolute_time();
	const uint64_t nowUs = micros(nowAbs);
	bool pendingFlip = false;
	if (gRecFlipLock != nullptr) {
		IOLockLock(gRecFlipLock);
		fbRecEnsureTicksLocked();
		if (gRecPendingFlipReady && (nowAbs - gRecReadStartAbs) >= gRec12msTicks) {
			fbRecCommitPendingLocked(nowAbs);
		}
		pendingFlip = gRecPendingFlipReady;
		IOLockUnlock(gRecFlipLock);
	}
	const uint32_t sid0 = swapWord(swap, SWAP_SURFACE(0));
	MiniIOSurface * bgS = (sid0 != 0u && surfaces[0] != nullptr) ? surfaces[0] : fLastLayer0;
	const bool k59RecRetainL1 = (gFuxiDpuR955K59 != 0u && surfaces[1] == nullptr &&
	    fLastLayer1Active && fLastLayer1 != nullptr && fLastLayer1 != bgS);
	MiniIOSurface * effS1 = k59RecRetainL1 ? fLastLayer1 : surfaces[1];
	const uint32_t effSid1 = k59RecRetainL1 ? fLastLayer1Sid : swapWord(swap, SWAP_SURFACE(1));
	uint8_t effFgKind = k59RecRetainL1 ? fLastLayer1Kind : fgKind;
	uint32_t effFgGen = k59RecRetainL1 ? fLastLayer1Gen : fgGen;
	if (effS1 != nullptr && isNativeBGRA(effS1) &&
	    hakios_r955_k59_rec_dual_should_reread_fg_tag(gFuxiDpuR955K59 != 0u, effFgKind)) {
		uint8_t rkRec = 0u, rsRec = 0u;
		uint32_t rgRec = 0u;
		readSurfaceMagicTag(effS1, fPanelWidth, fPanelHeight, fWidth, fHeight, &rkRec, &rsRec, &rgRec);
		if (rkRec >= 2u && rkRec <= 4u) {
			effFgKind = rkRec;
			if (rgRec != 0u) {
				effFgGen = rgRec;
			}
		} else if (rkRec == 1u) {
			effFgKind = 1u;
		}
	}
	/* If GPU already mirrored fresh 1080x2400 HKDP FG UI into Cached gRecSurf[effFgKind-3u] (60Hz), capture it into Cached fNativeLayer1 before gate/compose */
	if ((effFgKind == 3u || effFgKind == 4u) && effSid1 != 0u && fNativeLayer1 != nullptr) {
		MiniIOSurface * recUi = gRecSurf[effFgKind - 3u];
		if (recUi != nullptr && recUi->pixels() != nullptr && recUi->info.bytesPerRow >= fPanelWidth * 4u) {
			copyFrameParallel(fNativeLayer1, fPanelWidth * 4u, recUi->pixels(), recUi->info.bytesPerRow,
			    fPanelWidth, fPanelHeight, true);
			fNativeLayer1Valid = true;
			fNativeLayer1Sid = effSid1;
			fNativeLayer1Gen = effFgGen;
			hakios_r929_fg_cache_store(&gFuxiFgCache, 0u, effSid1, effFgGen);
		}
	}
	if (!hakios_r930_rec_dual_should_emit(true, true, pendingFlip, nowUs, gK46RecDualLastUs)) {
		__atomic_fetch_add(&gK46RecDualSkip, 1ULL, __ATOMIC_RELAXED);
		return;
	}
	const bool hasFgSurf = (effS1 != nullptr && isNativeBGRA(effS1));
	const bool effSidWasHkdp = (effSid1 != 0u && hakios_r930_sid16_contains(&gFuxiHkdpSids, effSid1));
	const bool effIsHkdpUi = hakios_r955_k59_rec_dual_is_hkdp_ui(gFuxiDpuR955K59 != 0u, effFgKind, effSidWasHkdp);
	const uint8_t * cachedFg = nullptr;
	uint32_t cachedFgStride = fPanelWidth * 4u;
	bool recHasDualReadLock = false;
	uint32_t recDualReadSlot = 0xffffffffu;
	if (hasFgSurf && effIsHkdpUi) {
		const bool hasAlt = (gFuxiDpuR929Slot4 != 0u && gFuxiNativeLayer1Alt != nullptr);
		int cIdx = (effSid1 != 0u && effFgGen != 0u) ? hakios_r929_fg_cache_find_exact(&gFuxiFgCache, effSid1, effFgGen, hasAlt) : -1;
		if (cIdx >= 0) {
			cachedFg = (cIdx == 0) ? fNativeLayer1 : gFuxiNativeLayer1Alt;
		}
		if (cachedFg == nullptr && gFuxiDpuR955K59 != 0u && effSid1 != 0u) {
			/* r955 K59-G: 双管道硬件直出且缓存 miss 时，一次性从活体 DMA0 槽补种至 Cached gFuxiFgCache，根治 mirror 截屏/录屏丢 UI */
			uint32_t liveSlot = 0xffffffffu, liveGen = 0u;
			const uint8_t * dualFgBuf = nullptr;
			if (fuxiDpuAcquireDualFgReadLockBySid(effSid1, &liveSlot, &liveGen, &dualFgBuf)) {
				int eIdx = (liveGen != 0u) ? hakios_r929_fg_cache_find_exact(&gFuxiFgCache, effSid1, liveGen, hasAlt) : -1;
				if (eIdx >= 0) {
					fuxiDpuReleaseDualFgReadLock(liveSlot);
					hakios_r929_fg_cache_touch(&gFuxiFgCache, (uint32_t) eIdx);
					cachedFg = (eIdx == 0) ? fNativeLayer1 : gFuxiNativeLayer1Alt;
				} else if (fNativeLayer1 != nullptr && liveGen != 0u) {
					__asm__ volatile("dsb sy" ::: "memory");
					if (gFuxiDpuR929Slot4 != 0u && gFuxiNativeLayer1Alt == nullptr && !gFuxiNativeLayer1AltTried &&
					    gFuxiFgCache.slots[0].valid && gFuxiFgCache.slots[0].sid != effSid1) {
						gFuxiNativeLayer1AltTried = true;
						gFuxiNativeLayer1Alt = static_cast<uint8_t *>(IOMalloc((size_t) fPanelHeight * fPanelWidth * 4u));
					}
					const bool hasAltNow = (gFuxiDpuR929Slot4 != 0u && gFuxiNativeLayer1Alt != nullptr);
					const uint32_t wSlot = hakios_r929_fg_cache_pick_write_slot(&gFuxiFgCache, effSid1, hasAltNow);
					uint8_t * dstBuf = (wSlot == 0u) ? fNativeLayer1 : gFuxiNativeLayer1Alt;
					if (dstBuf != nullptr) {
						copyFrameParallel(dstBuf, fPanelWidth * 4u, dualFgBuf, kFuxiDpuDirectStride,
						    fPanelWidth, fPanelHeight, false);
						hakios_r929_fg_cache_store(&gFuxiFgCache, wSlot, effSid1, liveGen);
						if (wSlot == 0u) {
							fNativeLayer1Valid = true;
							fNativeLayer1Sid = effSid1;
							fNativeLayer1Gen = liveGen;
						}
						fuxiDpuReleaseDualFgReadLock(liveSlot);
						cachedFg = dstBuf;
					} else {
						cachedFg = dualFgBuf;
						cachedFgStride = kFuxiDpuDirectStride;
						recHasDualReadLock = true;
						recDualReadSlot = liveSlot;
					}
				} else {
					__asm__ volatile("dsb sy" ::: "memory");
					cachedFg = dualFgBuf;
					cachedFgStride = kFuxiDpuDirectStride;
					recHasDualReadLock = true;
					recDualReadSlot = liveSlot;
				}
			}
		}
		if (cachedFg == nullptr && effSid1 != 0u) {
			int sIdx = hakios_r929_fg_cache_find_sid(&gFuxiFgCache, effSid1, hasAlt);
			if (sIdx >= 0) {
				cachedFg = (sIdx == 0) ? fNativeLayer1 : gFuxiNativeLayer1Alt;
			}
		}
	}
	const bool fgReady = hasFgSurf && (effIsHkdpUi ? (cachedFg != nullptr) : (effS1->pixels() != nullptr));
	if (!hakios_r955_k59_rec_dual_should_publish(gFuxiDpuR955K59 != 0u, hasFgSurf, effIsHkdpUi, fgReady)) {
		if (recHasDualReadLock) {
			fuxiDpuReleaseDualFgReadLock(recDualReadSlot);
		}
		__atomic_fetch_add(&gK46RecDualSkip, 1ULL, __ATOMIC_RELAXED);
		__atomic_fetch_add(&gK59EmptyShellBlocked, 1ULL, __ATOMIC_RELAXED);
		return;
	}
	const size_t frameBytes = (size_t) fPanelHeight * fPanelWidth * 4u;
	const bool savedSup = fSuppressFilter;
	fSuppressFilter = true;
	bool bgOk = false;
	if (bgS != nullptr && bgS != effS1 && bgS->pixels() != nullptr) {
		int32_t bsrc[4], bdst[4];
		if (bgS == surfaces[0]) {
			memcpy(bsrc, swap + SWAP_SOURCE(0), sizeof(bsrc));
			memcpy(bdst, swap + SWAP_DEST(0), sizeof(bdst));
		} else {
			memcpy(bsrc, fLastLayer0Src, sizeof(bsrc));
			memcpy(bdst, fLastLayer0Dst, sizeof(bdst));
		}
		const bool covAll = (bdst[2] <= 0 || bdst[3] <= 0 ||
		    (bdst[0] <= 0 && bdst[1] <= 0 && bdst[0] + bdst[2] >= (int32_t) fWidth && bdst[1] + bdst[3] >= (int32_t) fHeight));
		if (!covAll) {
			bzero(fNativeFrame, frameBytes);
		}
		if (isHdrCompatSurface(bgS)) {
			bgOk = drawHdrCompatLayer(bgS, bsrc, bdst, false, fNativeFrame);
		} else if (isNativeBGRA(bgS)) {
			drawLayer(bgS, bsrc, bdst, nullptr, 0, false, fNativeFrame);
			bgOk = true;
		}
	}
	if (!bgOk) {
		if (fNativeLayer0 != nullptr && fNativeLayer0HasContent) {
			copyFrameParallel(fNativeFrame, fPanelWidth * 4u, fNativeLayer0, fPanelWidth * 4u, fPanelWidth, fPanelHeight, false);
			bgOk = true;
		} else {
			bzero(fNativeFrame, frameBytes);
		}
	}
	if (hasFgSurf) {
		int32_t fsrc[4], fdst[4];
		if (k59RecRetainL1) {
			memcpy(fsrc, fLastLayer1Src, sizeof(fsrc));
			memcpy(fdst, fLastLayer1Dst, sizeof(fdst));
		} else {
			memcpy(fsrc, swap + SWAP_SOURCE(1), sizeof(fsrc));
			memcpy(fdst, swap + SWAP_DEST(1), sizeof(fdst));
		}
		if (effIsHkdpUi) {
			if (cachedFg != nullptr) {
				drawLayer(effS1, fsrc, fdst, cachedFg, 0, true, fNativeFrame, nullptr, 0, false, cachedFgStride);
			}
		} else if (effS1->pixels() != nullptr) {
			drawLayer(effS1, fsrc, fdst, nullptr, 0, true, fNativeFrame);
		}
	}
	if (recHasDualReadLock) {
		fuxiDpuReleaseDualFgReadLock(recDualReadSlot);
	}
	fSuppressFilter = savedSup;
	gK46RecDualLastUs = nowUs;
	__atomic_fetch_add(&gK46RecDualHits, 1ULL, __ATOMIC_RELAXED);
	fbRecPublish(fNativeFrame, fPanelWidth * 4u, false, false);
}

void
IOMobileFramebuffer::fbRecTriggerInitSnapAsync(uint32_t w0, uint32_t w1)
{
	if (fSwapLock == nullptr) {
		return;
	}
	bool doLog = false;
	uint64_t trigCnt = 0ULL;
	IOLockLock(fSwapLock);
	if (w0 == 0u || w1 == 0u) {
		gRecInitArmedSid[0] = 0u;
		gRecInitArmedSid[1] = 0u;
	} else if (fGraphics && fSwapsShown > 0u &&
	    hakios_r916_rec_should_trigger_init_snap(w0, w1, gRecInitArmedSid[0], gRecInitArmedSid[1], gRecInitSnap != 0u)) {
		gRecInitArmedSid[0] = w0;
		gRecInitArmedSid[1] = w1;
		trigCnt = ++gRecInitSnapTriggers;
		__atomic_store_n(&gRecLastPingAbs, mach_absolute_time(), __ATOMIC_RELEASE);
		++gRecSnapReqSeq;
		IOLockWakeup(fSwapLock, fSwap, true);
		doLog = (trigCnt <= 4ULL);
	}
	IOLockUnlock(fSwapLock);
	if (doLog) {
		IOLog("MiniIOMobileFramebuffer: r916-rec-k1 init-snap triggered (sid0=%u sid1=%u cnt=%llu)\n",
		    w0, w1, (unsigned long long)trigCnt);
	}
}

static void
fbRecTriggerInitSnapBridge(uint32_t w0, uint32_t w1)
{
	IOMobileFramebuffer * fb = __atomic_load_n(&gPrimaryFB, __ATOMIC_ACQUIRE);
	if (fb != nullptr) {
		fb->fbRecTriggerInitSnapAsync(w0, w1);
	}
}

int
IOMobileFramebuffer::fbRecSnapFromSysctl(void)
{
	if (fSwapLock == nullptr) {
		return ENXIO;
	}
	IOLockLock(fSwapLock);
	if (!fGraphics || fSwapsShown == 0u) {
		IOLockUnlock(fSwapLock);
		return EAGAIN;
	}
	__atomic_store_n(&gRecLastPingAbs, mach_absolute_time(), __ATOMIC_RELEASE);
	const uint32_t target = ++gRecSnapReqSeq;
	IOLockWakeup(fSwapLock, fSwap, true);
	uint64_t deadline;
	clock_interval_to_deadline(500, NSEC_PER_MSEC, &deadline);
	while (gRecSnapDoneSeq < target) {
		wait_result_t wr = IOLockSleepDeadline(fSwapLock, &gRecSnapDoneSeq, deadline, THREAD_INTERRUPTIBLE);
		if (wr == THREAD_INTERRUPTED) {
			IOLockUnlock(fSwapLock);
			return EINTR;
		}
		if (wr == THREAD_TIMED_OUT && gRecSnapDoneSeq < target) {
			IOLockUnlock(fSwapLock);
			return ETIMEDOUT;
		}
	}
	const int rc = gRecSnapLastErr;
	IOLockUnlock(fSwapLock);
	return rc;
}

static int
fbRecSnapSysctl(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	int value = (int)__atomic_load_n(&gRecSnapDoneSeq, __ATOMIC_ACQUIRE);
	int error = sysctl_io_number(req, value, sizeof(value), &value, NULL);

	if (error != 0 || req->newptr == 0) {
		return error;
	}
	if (kauth_cred_getuid(kauth_cred_get()) != 0) {
		return EPERM;
	}
	if (value != 1) {
		return EINVAL;
	}
	const uint32_t w0 = __atomic_load_n(&gRecWantSid[0], __ATOMIC_ACQUIRE);
	const uint32_t w1 = __atomic_load_n(&gRecWantSid[1], __ATOMIC_ACQUIRE);
	if (w0 == 0u || w1 == 0u || w0 == w1) {
		return EINVAL;
	}
	IOMobileFramebuffer * fb = __atomic_load_n(&gPrimaryFB, __ATOMIC_ACQUIRE);
	if (fb == nullptr) {
		return ENXIO;
	}
	return fb->fbRecSnapFromSysctl();
}

SYSCTL_PROC(_kern_hakios, OID_AUTO, fb_rec_snap, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 0, fbRecSnapSysctl, "I",
    "root-only 1-shot static framebuffer publish into armed fb_rec_sid0/sid1 (write 1 to snap)");

/*
 * SpringBoard/root 专属单次直扫截屏通道 (kern.hakios.fb_snap_sid)：
 * 兼容 HK10、HKDP (4352B DPU 显存直扫)、双管道与 fBase，且绝不触碰 replayd 的 gRecWantSid/gRecSurf。
 */
int
IOMobileFramebuffer::fbDirectSnapOneShot(uint32_t targetSid)
{
	if (!fGraphics || fSwapsShown == 0u || targetSid == 0u) {
		return EAGAIN;
	}
	MiniIOSurface * dst = MiniIOSurfaceCopy(targetSid);
	if (dst == nullptr) {
		return ENOENT;
	}
	if (dst->info.width != fPanelWidth || dst->info.height != fPanelHeight ||
	    dst->info.bytesPerElement != 4 || dst->info.planeCount != 0 ||
	    dst->info.bytesPerRow < fPanelWidth * 4 || dst->pixels() == nullptr ||
	    !surfaceHolds(dst, fPanelHeight, fPanelWidth)) {
		MiniIOSurfaceDrop(dst);
		return EINVAL;
	}
	const uint8_t * src = nullptr;
	uint32_t stride = 0u;
	const uint8_t * dmaSrc = nullptr;
	uint32_t dmaStride = 0u;
	uint32_t snapPinMask = 0u;
	bool snapPinnedFlight = false;
	if (fuxiDpuFlipActive() && fuxiPanelLock != nullptr) {
		IOLockLock(fuxiPanelLock);
		const bool usePending = (fuxiDpuPendingIdx < 4u && fuxiDpuBuf[fuxiDpuPendingIdx] != nullptr);
		const uint32_t vig = usePending ? fuxiDpuPendingIdx : fuxiDpuFrontIdx;
		const uint32_t dma = usePending ? fuxiDpuDmaPendingIdx : (fuxiDpuDualOn ? fuxiDpuDmaFrontIdx : 0xffffffffu);
		if (vig < 4u && fuxiDpuBuf[vig] != nullptr) {
			src = fuxiDpuBuf[vig];
			stride = fuxiDpuSlotStride[vig];
			if ((fuxiDpuCpuWriteMask & (1u << vig)) == 0u) {
				fuxiDpuCpuWriteMask |= (1u << vig);
				snapPinMask |= (1u << vig);
			}
		}
		if (dma < 4u && dma != vig && fuxiDpuBuf[dma] != nullptr) {
			dmaSrc = fuxiDpuBuf[dma];
			dmaStride = fuxiDpuSlotStride[dma];
			if ((fuxiDpuCpuWriteMask & (1u << dma)) == 0u) {
				fuxiDpuCpuWriteMask |= (1u << dma);
				snapPinMask |= (1u << dma);
			}
		}
		if (snapPinMask != 0u) {
			fuxiDpuInFlight++;
			snapPinnedFlight = true;
		}
		IOLockUnlock(fuxiPanelLock);
		if (src != nullptr && stride == kFuxiDpuDirectStride &&
		    vig < 4u && hakios_gpu_wait_direct_slot != nullptr) {
			(void)hakios_gpu_wait_direct_slot(vig, SWAP_GPU_MS);
		}
		if (dmaSrc != nullptr && dmaStride == kFuxiDpuDirectStride &&
		    dma < 4u && hakios_gpu_wait_direct_slot != nullptr) {
			(void)hakios_gpu_wait_direct_slot(dma, SWAP_GPU_MS);
		}
		__asm__ volatile("dsb sy" ::: "memory");
	} else {
		src = fBase;
		stride = fRowBytes;
	}
	int snapRc = 0;
	if (src == nullptr || stride < fPanelWidth * 4u) {
		snapRc = EAGAIN;
	} else if (dmaSrc != nullptr && dmaStride >= fPanelWidth * 4u) {
		for (uint32_t y = 0u; y < fPanelHeight; y++) {
			uint32_t * outRow = (uint32_t *)(dst->pixels() + (size_t)y * dst->info.bytesPerRow);
			const uint32_t * fgRow = (const uint32_t *)(dmaSrc + (size_t)y * dmaStride);
			const uint32_t * bgRow = (const uint32_t *)(src + (size_t)y * stride);
			alphaBlendSpan(outRow, fgRow, bgRow, (int32_t)fPanelWidth, true, true);
		}
		__asm__ volatile("dsb ishst" ::: "memory");
	} else {
		copyFrameParallel(dst->pixels(), dst->info.bytesPerRow, src, stride, fPanelWidth, fPanelHeight, false);
		__asm__ volatile("dsb ishst" ::: "memory");
	}
	if (snapPinnedFlight && fuxiPanelLock != nullptr) {
		IOLockLock(fuxiPanelLock);
		fuxiDpuCpuWriteMask &= ~snapPinMask;
		if (fuxiDpuInFlight > 0u) {
			fuxiDpuInFlight--;
		}
		IOLockWakeup(fuxiPanelLock, &fuxiDpuFrontIdx, false);
		IOLockUnlock(fuxiPanelLock);
	}
	MiniIOSurfaceDrop(dst);
	return snapRc;
}

int
IOMobileFramebuffer::fbDirectSnapFromSysctl(uint32_t targetSid)
{
	if (fSwapLock == nullptr) {
		return ENXIO;
	}
	IOLockLock(fSwapLock);
	if (!fGraphics || fSwapsShown == 0u) {
		IOLockUnlock(fSwapLock);
		return EAGAIN;
	}
	if (gDirectSnapDoneSeq != gDirectSnapReqSeq) {
		IOLockUnlock(fSwapLock);
		return EBUSY;
	}
	gDirectSnapTargetSid = targetSid;
	const uint32_t target = ++gDirectSnapReqSeq;
	IOLockWakeup(fSwapLock, fSwap, true);
	uint64_t deadline;
	clock_interval_to_deadline(500, NSEC_PER_MSEC, &deadline);
	while (gDirectSnapDoneSeq < target) {
		wait_result_t wr = IOLockSleepDeadline(fSwapLock, &gDirectSnapDoneSeq, deadline, THREAD_INTERRUPTIBLE);
		if (wr == THREAD_INTERRUPTED || wr == THREAD_TIMED_OUT) {
			if (gDirectSnapDoneSeq < target) {
				if (gDirectSnapTargetSid == targetSid) {
					gDirectSnapTargetSid = 0u;
				}
				IOLockUnlock(fSwapLock);
				return (wr == THREAD_INTERRUPTED) ? EINTR : ETIMEDOUT;
			}
		}
	}
	const int rc = gDirectSnapLastErr;
	IOLockUnlock(fSwapLock);
	return rc;
}

static int
fbSnapSidSysctl(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	if (hakios_is_quiescing != NULL && hakios_is_quiescing()) {
		return ESHUTDOWN;
	}
	int value = (int)__atomic_load_n(&gDirectSnapDoneSeq, __ATOMIC_ACQUIRE);
	int error = sysctl_io_number(req, value, sizeof(value), &value, NULL);

	if (error != 0 || req->newptr == 0) {
		return error;
	}
	if (kauth_cred_getuid(kauth_cred_get()) != 0) {
		char procname[32] = "";
		proc_selfname(procname, sizeof(procname));
		if (strcmp(procname, "SpringBoard") != 0) {
			return EPERM;
		}
	}
	if (value <= 0) {
		return EINVAL;
	}
	IOMobileFramebuffer * fb = __atomic_load_n(&gPrimaryFB, __ATOMIC_ACQUIRE);
	if (fb == nullptr) {
		return ENXIO;
	}
	return fb->fbDirectSnapFromSysctl((uint32_t)value);
}

SYSCTL_PROC(_kern_hakios, OID_AUTO, fb_snap_sid, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
    NULL, 0, fbSnapSidSysctl, "I",
    "SpringBoard/root 1-shot screenshot copy from active DPU front slot (HK10/HKDP) into caller IOSurface ID");

/* A swap's surfaces onto the panel, once the GPU is done with them. */
void
IOMobileFramebuffer::show(const uint8_t * swap, MiniIOSurface ** surfaces, uint64_t submitted, uint32_t clientFence,
    const uint8_t * directKind, const uint8_t * directSlotIn, const uint32_t * directGenIn)
{
	if (hakios_cpufreq_note_frame != nullptr) {
		hakios_cpufreq_note_frame();
	}
	fLastShowDirect = false;
	uint32_t set = swapWord(swap, SWAP_LAYERS_SET);
	const uint64_t dequeued = mach_absolute_time();
	uint64_t began = dequeued, nanos, ready, shown, drawn;
	uint32_t layers = 0, timedOut = 0;
	MiniIOSurface * recorded = NULL;
	bool recordFullFrame = false;
	bool report;

	bool hasUntrackedLayer = false;
	for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
		MiniIOSurface * const s = surfaces[layer];
		if (s != NULL) {
			if (s->drawn == 0) {
				/* 仅对潜在 Metal2Vulkan/Turnip userptr 写入的较大可共享表面 (s->client == NULL && 4B && >=256x256) 等待 clientFence；
				 * 彻底屏蔽桌面 CPU 包装图标 (s->client != NULL) 与小控件图层对全局 gGPUClientWriteFence 的跨进程伪依赖拖死 */
				if (s->client == NULL && (s->info.bytesPerElement == 4 || s->info.bytesPerElement == 8) &&
				    s->info.width >= 256u && s->info.height >= 256u) {
					hasUntrackedLayer = true;
				}
			} else if (!MiniIOSurfaceDrawn(s, SWAP_GPU_MS)) {
				timedOut |= 1u << layer;
				IOLog("MiniIOMobileFramebuffer: swap %u: the GPU is not done with surface %u after %u ms; shown as it is\n",
				    swapWord(swap, SWAP_ID), swapWord(swap, SWAP_SURFACE(layer)), SWAP_GPU_MS);
			}
		}
	}
	/* 抖音等 Metal2Vulkan/Turnip 渲染视频层经 userptr 写入 IOSurface 时 s->drawn==0：
	 * 仅等待 SwapEnd 入队瞬间快照的本帧 clientFence，既严守当前帧 GPU 完工杜绝快速发闪，
	 * 又彻底斩断误等抖音后台预加载下条视频的未来 Turnip 提交（解决打开抖音滑动反应慢）！ */
	if (hasUntrackedLayer) {
		if (MiniIOSurfaceWaitFence != nullptr) {
			if (clientFence != 0u && !MiniIOSurfaceWaitFence(clientFence, SWAP_GPU_MS)) {
				timedOut |= 1u;
				IOLog("MiniIOMobileFramebuffer: swap %u: client GPU fence %u is not done after %u ms; shown as it is\n",
				    swapWord(swap, SWAP_ID), clientFence, SWAP_GPU_MS);
			}
		} else if (MiniIOSurfaceWaitClientGPU != nullptr) {
			if (!MiniIOSurfaceWaitClientGPU(SWAP_GPU_MS)) {
				timedOut |= 1u;
				IOLog("MiniIOMobileFramebuffer: swap %u: client GPU is not done after %u ms; shown as it is\n",
				    swapWord(swap, SWAP_ID), SWAP_GPU_MS);
			}
		}
	}
	__atomic_fetch_add(&fStatWaiting, mach_absolute_time() - began, __ATOMIC_RELAXED);
	began = ready = mach_absolute_time();
	const bool recActive = fbRecSyncStart();
	const bool beamActive = __atomic_load_n(&fBeamIntf, __ATOMIC_ACQUIRE) != 0;
	const bool dpuFlip = fuxiDpuFlipActive();
	const uint8_t * snapshot = nullptr;
	uint32_t snapshotStride = 0;
	bool snapshotInvalSrc = false;
	bool traceSnapshot = false;
	bool singleDirectDpu = false;
	bool singleDirectSkipped = false;
	uint64_t snapshotEnd = 0;
	unsigned snapshotRetries = 0;
	bool snapshotUnstable = false;
	uint32_t inputBefore = 0, inputAfter = 0;
	const uint32_t clearedPre = swapWord(swap, SWAP_LAYERS_CLEARED);
	unsigned activeLayerCount = 0u;
	unsigned singleIdx = 0u;
	bool hasNonRgbOther = false;
	for (unsigned l = 0; l < SWAP_LAYERS; l++) {
		MiniIOSurface * const s = surfaces[l];
		if (s == nullptr) {
			continue;
		}
		if (isNativeBGRA(s)) {
			activeLayerCount++;
			singleIdx = l;
		} else {
			hasNonRgbOther = true;
		}
	}
	/* 仅当真正只有 1 个有效图层且不存在需保留的底层 (layer 0) 画面时，才允许将 layer>=1 (如 0x2) 安全纳入单层快路径；
	 * 若 !(cleared & 1u) 且底层仍有视频/背景残帧 (如抖音/B站 0x3<->0x2 仅刷新前景透明 UI)，严禁跳过合成，保 0 黑屏 0 闪帧。 */
	bool hasRetainedLayer0 = false;
	if (activeLayerCount == 1u && singleIdx > 0u && !(clearedPre & 1u)) {
		const bool lastLayer0Usable = (fLastLayer0 != nullptr &&
		    fLastLayer0 != surfaces[singleIdx] &&
		    (isNativeBGRA(fLastLayer0) || isHdrCompatSurface(fLastLayer0)));
		hasRetainedLayer0 = fNativeLayer0Valid || fNativeLayer0HasContent || lastLayer0Usable || fuxiDpuHasDualBg();
	}
	const uint32_t k52Sid0 = swapWord(swap, SWAP_SURFACE(0));
	const uint32_t k52Sid1 = swapWord(swap, SWAP_SURFACE(1));
	const uint32_t k52Sid2 = swapWord(swap, SWAP_SURFACE(2));
	const uint32_t k52Sid3 = swapWord(swap, SWAP_SURFACE(3));
	const bool k52S0Bgra = (surfaces[0] != nullptr && isNativeBGRA(surfaces[0]));
	const uint32_t k52S0W = (surfaces[0] != nullptr) ? surfaces[0]->info.width : 0u;
	const uint32_t k52S0H = (surfaces[0] != nullptr) ? surfaces[0]->info.height : 0u;
	const bool k58S0DispBgra = (k52S0Bgra && fWidth != 0u && fHeight != 0u && k52S0W == fWidth && k52S0H == fHeight);
	const bool k58S1DispBgra = (surfaces[1] != nullptr && isNativeBGRA(surfaces[1]) &&
	    fWidth != 0u && fHeight != 0u && surfaces[1]->info.width == fWidth && surfaces[1]->info.height == fHeight);
	const uint32_t k59ShowPrevRetLayer = fLastLayer1Layer;
	if (gFuxiDpuR955K59 != 0u) {
		if (hakios_r955_k59_should_clear_retained_ui(
		    true, k59ShowPrevRetLayer,
		    k52Sid0, k52Sid1, k52Sid2, k52Sid3,
		    set, clearedPre, k58S0DispBgra)) {
			clearRetainedLayer1();
		}
	} else if (hakios_r943_k52_should_clear_retained_layer1(
	    k52Sid0, k52Sid1, k52Sid2, k52Sid3, set, clearedPre,
	    k52S0Bgra, k52S0W, k52S0H, fWidth, fHeight) ||
	    hakios_r954_k58_should_clear_retained_for_layer(
	        gFuxiDpuR954K58 != 0u, k59ShowPrevRetLayer, clearedPre)) {
		clearRetainedLayer1();
	}
	const bool k52RetainL1 = hakios_r955_k59_should_retain_ui_l1(
	    gFuxiDpuR955K59 != 0u, gFuxiDpuR943K52 != 0u, k59ShowPrevRetLayer,
	    k52Sid0, k52Sid1, k52Sid2, k52Sid3, clearedPre,
	    fLastLayer1Active && fLastLayer1 != nullptr, fLastLayer1Sid, k58S0DispBgra);
	const bool k58LastUiDispBgra = (fLastLayer1 != nullptr && isNativeBGRA(fLastLayer1) &&
	    fWidth != 0u && fHeight != 0u && fLastLayer1->info.width == fWidth && fLastLayer1->info.height == fHeight);
	const bool k58RetainL2 = (!k52RetainL1 && gFuxiDpuR943K52 != 0u &&
	    hakios_r955_k59_should_retain_ui_l2(
	        gFuxiDpuR955K59 != 0u, gFuxiDpuR954K58 != 0u, k59ShowPrevRetLayer,
	        k52Sid0, k52Sid1, k52Sid2, k52Sid3, clearedPre,
	        fLastLayer1Active && fLastLayer1 != nullptr, fLastLayer1Sid, k58LastUiDispBgra,
	        k58S0DispBgra, k58S1DispBgra) &&
	    fLastLayer1 != surfaces[0] && fLastLayer1 != surfaces[1]);
	const bool singleEffectiveLayer = (activeLayerCount == 1u) && !hasNonRgbOther &&
	    !k52RetainL1 && (singleIdx == 0u || !hasRetainedLayer0);
	const unsigned singleShownLayer = singleEffectiveLayer ? singleIdx : 0u;
	MiniIOSurface * primary = singleEffectiveLayer ? surfaces[singleIdx] : nullptr;
	const uint32_t primaryWidth = primary ? primary->info.width : 0;
	const uint32_t primaryHeight = primary ? primary->info.height : 0;
	if (beamActive && timedOut == 0 && isNativeBGRA(primary) &&
	    primaryWidth == fWidth && primaryHeight == fHeight &&
	    primary->info.bytesPerRow >= fWidth * 4 && surfaceHolds(primary, fHeight, fWidth)) {
		int32_t s0[4], d0[4];
		memcpy(s0, swap + SWAP_SOURCE(singleIdx), sizeof(s0));
		memcpy(d0, swap + SWAP_DEST(singleIdx), sizeof(d0));
		const bool fullSrc = s0[0] == 0 && s0[1] == 0 &&
		    (s0[2] == (int32_t) fWidth || s0[2] <= 0) &&
		    (s0[3] == (int32_t) fHeight || s0[3] <= 0);
		const bool fullDst = d0[0] == 0 && d0[1] == 0 &&
		    (d0[2] == (int32_t) fWidth || d0[2] <= 0) &&
		    (d0[3] == (int32_t) fHeight || d0[3] <= 0);
		const bool singleFullLayer = fullSrc && fullDst;
		if (singleFullLayer) {
			const uint32_t singleSid = swapWord(swap, SWAP_SURFACE(singleIdx));
			if (singleIdx > 0u) {
				fNativeLayer0Valid = false;
				fNativeLayer0HasContent = false;
				if ((clearedPre & 1u) != 0u && fLastLayer0 != nullptr) {
					MiniIOSurfaceDrop(fLastLayer0);
					fLastLayer0 = nullptr;
				}
				static uint32_t sPseudoMultiLogs = 0u;
				if (sPseudoMultiLogs < 8u) {
					sPseudoMultiLogs++;
					IOLog("MiniIOMobileFramebuffer: single-active layer=%u sid=%u cleared=%#x bypassed composeMultiLayer\n",
					    singleIdx, singleSid, clearedPre);
				}
			}
			/* hakios.gpu.cpp 已跳过 backboardd HK10 渲染目标的单核 10.7MB dc civac (1us 提交)：
			 * 此处统一由 6 核并行 dc civac 无条件失效 GPU 刚写完的 primary->pixels() 旧 Clean 缓存行 (~100us)，
			 * 兼得 100% 物理零花屏与 HakiosGPU 1us 零单核阻塞红利！ */
			const bool singleNeedInval = (primary->drawn != 0);
			uint8_t dKind = (singleIdx < SWAP_LAYERS && directKind != nullptr) ? directKind[singleIdx] : 0u;
			uint8_t dSlotSnap = (singleIdx < SWAP_LAYERS && directSlotIn != nullptr) ? directSlotIn[singleIdx] : 0u;
			uint32_t dGenSnap = (singleIdx < SWAP_LAYERS && directGenIn != nullptr) ? directGenIn[singleIdx] : 0u;
			if (hakios_r954_k58_should_reread_tag_post_fence(gFuxiDpuR954K58 != 0u, dKind)) {
				uint8_t rkS = 0u, rsS = 0u;
				uint32_t rgS = 0u;
				bool upS = false;
				readSurfaceMagicTag(primary, fPanelWidth, fPanelHeight, fWidth, fHeight, &rkS, &rsS, &rgS);
				hakios_r954_k58_resolve_post_fence_tag(
				    gFuxiDpuR954K58 != 0u, dKind, dSlotSnap, dGenSnap, rkS, rsS, rgS,
				    &dKind, &dSlotSnap, &dGenSnap, &upS);
				if (upS) {
					__atomic_fetch_add(&gK58StaleHk10Upgrade, 1ULL, __ATOMIC_RELAXED);
					__atomic_fetch_add(&fuxiDpuDualTagRefresh, 1, __ATOMIC_RELAXED);
				}
			}
			bool hwPrescaled = (dKind == 1u);
			bool hwDirectTag = ((dKind >= 2u && dKind <= 4u) && dGenSnap != 0u);
			if (!hwPrescaled && !hwDirectTag &&
			    fuxiK46ShouldRescuePrescaled(primary, fPanelWidth, fPanelHeight, fWidth, fHeight)) {
				hwPrescaled = true;
			}
			uint32_t directSlot = dSlotSnap;
			uint32_t directGen = dGenSnap;
			if (hwDirectTag && dpuFlip && fRecBase == nullptr && !gFuxiScrollTrace && !gFuxiFBSample) {
				bool singleLeaseValid = fuxiDpuValidateDirectLease(directSlot, directGen);
				if (!singleLeaseValid) {
					/* r880 闭环① (#1500): 单层路径 GPU fence 完成后失效重读行 2400，防 SwapEnd 旧快照吞掉新帧 */
					uint8_t rKind = 0u, rSlot = 0u;
					uint32_t rGen = 0u;
					readSurfaceMagicTag(primary, fPanelWidth, fPanelHeight, fWidth, fHeight, &rKind, &rSlot, &rGen);
					if (rKind >= 2u && rKind <= 4u) {
						if (rGen != 0u && rSlot < 4u && (rSlot != directSlot || rGen != directGen)) {
							dKind = rKind;
							directSlot = rSlot;
							directGen = rGen;
							singleLeaseValid = fuxiDpuValidateDirectLease(rSlot, rGen);
							__atomic_fetch_add(&fuxiDpuDualTagRefresh, 1, __ATOMIC_RELAXED);
						}
					} else {
						dKind = rKind;
						hwPrescaled = (rKind == 1u);
						hwDirectTag = false;
						__atomic_fetch_add(&fuxiDpuDualTagRefresh, 1, __ATOMIC_RELAXED);
					}
				}
				if (hwDirectTag && singleLeaseValid) {
					const uint64_t dirWaitStart = mach_absolute_time();
					const bool gpuDone = (hakios_gpu_wait_direct_slot == nullptr) ||
					    hakios_gpu_wait_direct_slot(directSlot, SWAP_GPU_MS);
					const uint64_t dirWaitEnd = mach_absolute_time();
					__atomic_fetch_add(&fStatWaiting, dirWaitEnd - dirWaitStart, __ATOMIC_RELAXED);
					began = ready = dirWaitEnd;
					if (gpuDone && fuxiDpuCommitDirectSingle(directSlot, directGen)) {
						const uint64_t dirCommitUs = micros(mach_absolute_time() - dirWaitEnd);
						const uint64_t hits = __atomic_add_fetch(&fuxiDpuDirectHits, 1, __ATOMIC_RELAXED);
						__atomic_fetch_add(&fuxiDpuDirectUsSum, dirCommitUs, __ATOMIC_RELAXED);
						if (!fHwPrescaleLogged) {
							fHwPrescaleLogged = true;
							IOLog("MiniIOMobileFramebuffer: Adreno 740 GPU hardware 1080x2400 GL_LINEAR prescale active (AdrenoZero-Direct zero-copy DPU flip, stride=%u)\n",
							    kFuxiDpuDirectStride);
						}
						if (hits <= 5u) {
							IOLog("[AdrenoZero-Direct] zero-copy #%llu slot=%u gen=%u wait=%llu us commit=%llu us\n",
							    hits, directSlot, directGen, micros(dirWaitEnd - dirWaitStart), dirCommitUs);
						}
						fNativeLayer0Valid = false;
						fNativeLayer0HasContent = false;
						if (gFuxiDpuR929Slot4 != 0u) {
							hakios_r929_fg_cache_invalidate_sid(&gFuxiFgCache, singleSid);
							if (fNativeLayer1Valid && fNativeLayer1Sid == singleSid) {
								fNativeLayer1Valid = false;
								fNativeLayer1Sid = 0u;
								fNativeLayer1Gen = 0u;
							}
						} else {
							hakios_r929_fg_cache_clear_all(&gFuxiFgCache);
							fNativeLayer1Valid = false;
							fNativeLayer1Sid = 0u;
							fNativeLayer1Gen = 0u;
						}
						/* r862 (#1225 漏点 1D): 单层 HKDP 上屏同步清陈旧僵尸 fLastLayer0，杜绝下次 sid0==0 切多图层回读旧 App 残帧 */
						if (fLastLayer0 != nullptr) {
							MiniIOSurfaceDrop(fLastLayer0);
							fLastLayer0 = nullptr;
						}
						singleDirectDpu = true;
						fLastShowDirect = true;
						/* r861 B1: 6us HKDP 上屏后，若 GPU 已零拷贝直写 gRecSurf[back] (dKind=3/4)，仅做 0.1us 零拷贝翻槽（0 CPU 拷贝、0 dc civac、0 hr_stable 误杀） */
						if (recActive && (dKind == 3u || dKind == 4u)) {
							fbRecFlipZeroCopy((dKind == 4u) ? 1u : 0u);
						}
						snapshotEnd = mach_absolute_time();
						if (singleSid != 0) {
							fRecentSid[singleSid & 3u] = singleSid;
							fRecentReadAt[singleSid & 3u] = snapshotEnd;
							fLastSingleSid = singleSid;
						}
					} else {
						fuxiDpuReleaseDirectLease(directSlot, directGen);
						if (recActive && (dKind == 3u || dKind == 4u) && gRecFlipLock != nullptr) {
							IOLockLock(gRecFlipLock);
							fbRecEnsureTicksLocked();
							if (!gRecPendingFlipReady) {
								gRecGpuPendingSlot = 0xffffffffu;
								gRecGpuPendingAt = 0u;
							}
							/* r862 修复 A: HKDP 提交罕见失败时保留满额相位债，下帧立刻补发 */
							if (gRecPhaseAcc < gRec16_67msTicks) {
								gRecPhaseAcc = gRec16_67msTicks;
							}
							IOLockUnlock(gRecFlipLock);
						}
						__atomic_fetch_add(&fuxiDpuDirectFallbacks, 1, __ATOMIC_RELAXED);
					}
				} else if (hwDirectTag) {
					/* r955 K59-B2: 若当前处于双管道态 (0x3 -> 0x1)，尝试从 4 槽或缓存恢复单层并清 dual_on，防滞留旧双管道 */
					bool k59SingleRecovered = false;
					if (!hakios_r955_k59_allow_single_direct_skip(
					    gFuxiDpuR955K59 != 0u, __atomic_load_n(&fuxiDpuDualOn, __ATOMIC_ACQUIRE))) {
						const uint8_t * recBuf = nullptr;
						uint32_t recSlot = 0xffffffffu, recGen = 0u;
						if (fNativeFrame != nullptr && directSlot < 4u && directGen != 0u && singleSid != 0u &&
						    fuxiDpuAcquireDualFgReadLock(directSlot, directGen, singleSid, &recBuf)) {
							__asm__ volatile("dsb sy" ::: "memory");
							copyFrameParallel(fNativeFrame, fPanelWidth * 4u, recBuf, kFuxiDpuDirectStride,
							    fPanelWidth, fPanelHeight, false);
							fuxiDpuReleaseDualFgReadLock(directSlot);
							snapshot = fNativeFrame;
							snapshotStride = fPanelWidth * 4u;
							snapshotInvalSrc = false;
							k59SingleRecovered = true;
						} else if (fNativeFrame != nullptr && singleSid != 0u &&
						    fuxiDpuAcquireDualFgReadLockBySid(singleSid, &recSlot, &recGen, &recBuf)) {
							__asm__ volatile("dsb sy" ::: "memory");
							copyFrameParallel(fNativeFrame, fPanelWidth * 4u, recBuf, kFuxiDpuDirectStride,
							    fPanelWidth, fPanelHeight, false);
							fuxiDpuReleaseDualFgReadLock(recSlot);
							snapshot = fNativeFrame;
							snapshotStride = fPanelWidth * 4u;
							snapshotInvalSrc = false;
							k59SingleRecovered = true;
						} else if (gFuxiDpuR929Slot4 != 0u && singleSid != 0u) {
							const bool hasAlt = (gFuxiNativeLayer1Alt != nullptr);
							int cIdx = (directGen != 0u)
							    ? hakios_r929_fg_cache_find_exact(&gFuxiFgCache, singleSid, directGen, hasAlt)
							    : -1;
							if (cIdx < 0) {
								cIdx = hakios_r929_fg_cache_find_sid(&gFuxiFgCache, singleSid, hasAlt);
							}
							const uint8_t * cBuf = (cIdx == 0) ? fNativeLayer1 : ((cIdx == 1) ? gFuxiNativeLayer1Alt : nullptr);
							if (cIdx >= 0 && cBuf != nullptr) {
								hakios_r929_fg_cache_touch(&gFuxiFgCache, (uint32_t) cIdx);
								snapshot = cBuf;
								snapshotStride = fPanelWidth * 4u;
								snapshotInvalSrc = false;
								k59SingleRecovered = true;
							}
						}
					}
					if (k59SingleRecovered) {
						fNativeLayer0Valid = false;
						fNativeLayer0HasContent = false;
						if (fLastLayer0 != nullptr) {
							MiniIOSurfaceDrop(fLastLayer0);
							fLastLayer0 = nullptr;
						}
						hwDirectTag = false;
						hwPrescaled = false;
						snapshotEnd = mach_absolute_time();
						if (singleSid != 0) {
							fRecentSid[singleSid & 3u] = singleSid;
							fRecentReadAt[singleSid & 3u] = snapshotEnd;
							fLastSingleSid = singleSid;
						}
					} else {
						/* 租约已消费且同一 HKDP 静态帧重显：安全跳过，严禁旧图回退或时间倒流重翻 */
						__atomic_fetch_add(&fuxiDpuDirectSkipped, 1, __ATOMIC_RELAXED);
						singleDirectDpu = true;
						singleDirectSkipped = true;
						fLastShowDirect = true;
					}
				}
			}
			if (hwDirectTag && !singleDirectDpu) {
				/* r862 (#1225 漏点 1C): 单层 HKDP 未能直交 DPU 时严禁掉进 scaleToNativeFrame(primary) 裸读空壳 primary->pixels()，释放残余租约后安全跳过 */
				fuxiDpuReleaseDirectLease(directSlot, directGen);
				singleDirectDpu = true;
				fLastShowDirect = true;
			}
			if (singleDirectDpu || snapshot != nullptr) {
				/* 已完成 GPU -> DPU 零拷贝翻页，或已由 K59-B2 恢复单层快照待 blitNativeFrame 单管道上屏 */
			} else if (hwPrescaled) {
				if (gFuxiDpuR929Slot4 != 0u) {
					hakios_r929_fg_cache_invalidate_sid(&gFuxiFgCache, singleSid);
					if (fNativeLayer1Valid && fNativeLayer1Sid == singleSid) {
						fNativeLayer1Valid = false;
						fNativeLayer1Sid = 0u;
						fNativeLayer1Gen = 0u;
					}
				} else {
					hakios_r929_fg_cache_clear_all(&gFuxiFgCache);
					fNativeLayer1Valid = false;
					fNativeLayer1Sid = 0u;
					fNativeLayer1Gen = 0u;
				}
				if (!fHwPrescaleLogged) {
					fHwPrescaleLogged = true;
					IOLog("MiniIOMobileFramebuffer: Adreno 740 GPU hardware 1080x2400 GL_LINEAR prescale active (%s, stride=%u)\n",
					    dpuFlip ? (fuxiDpuBufCount >= 3u ? "6-core DPU HW triple-buffer flip" : "6-core DPU HW double-buffer flip") :
					    "6-core frozen snapshot", primary->info.bytesPerRow);
				}
				if (dpuFlip) {
					/* 启用 DPU 硬件双缓冲翻页时：无需先拷 fNativeLayer0 中转，直接由 blitNativeFrame() 6 核一趟拷入闲置后台物理页并翻页，
					 * 整整砍掉一次 10.37MB 拷贝与 6.5ms 追扫等待；保留 fLastLayer0 供多图层切换时懒冻结防抖音黑闪 */
					fNativeLayer0Valid = false;
					fNativeLayer0HasContent = false;
					snapshot = primary->pixels();
					snapshotStride = primary->info.bytesPerRow;
					snapshotInvalSrc = singleNeedInval;
					snapshotEnd = mach_absolute_time();
				} else if (fNativeLayer0 != nullptr) {
					if (fLastLayer0 != nullptr) {
						MiniIOSurfaceDrop(fLastLayer0);
						fLastLayer0 = nullptr;
					}
					/* 6 核高速冻结至紧凑 4320B fNativeLayer0 (~0.18ms，跳过 2 缓冲冗余 dc civac)：
					 * 彻底隔绝 2 缓冲活体覆写大撕裂，且 blitNativeFrame 走单块 1.73MB memcpy 将 shares 压回 ~140us 零撕裂！ */
					copyFrameParallel(fNativeLayer0, fPanelWidth * 4, primary->pixels(), primary->info.bytesPerRow,
					    fPanelWidth, fPanelHeight, singleNeedInval);
					fNativeLayer0Valid = true;
					fNativeLayer0HasContent = true;
					snapshot = fNativeLayer0;
					snapshotStride = fPanelWidth * 4;
					snapshotInvalSrc = false;
					snapshotEnd = began = mach_absolute_time();
					if (fSwapsShown >= 8 && fRecBase == NULL && !gFuxiFBSample && surfaces[singleIdx] != NULL) {
						gShownSurface = singleSid;
						MiniIOSurfaceDrop(surfaces[singleIdx]);
						surfaces[singleIdx] = NULL;
					}
				} else {
					fNativeLayer0Valid = false;
					snapshot = primary->pixels();
					snapshotStride = primary->info.bytesPerRow;
					snapshotInvalSrc = singleNeedInval;
					snapshotEnd = began = mach_absolute_time();
				}
				if (singleSid != 0) {
					fRecentSid[singleSid & 3u] = singleSid;
					fRecentReadAt[singleSid & 3u] = snapshotEnd;
					fLastSingleSid = singleSid;
				}
			} else if (fNativeFrame != nullptr) {
				if (gFuxiDpuR929Slot4 != 0u) {
					hakios_r929_fg_cache_invalidate_sid(&gFuxiFgCache, singleSid);
					if (fNativeLayer1Valid && fNativeLayer1Sid == singleSid) {
						fNativeLayer1Valid = false;
						fNativeLayer1Sid = 0u;
						fNativeLayer1Gen = 0u;
					}
				} else {
					hakios_r929_fg_cache_clear_all(&gFuxiFgCache);
					fNativeLayer1Valid = false;
					fNativeLayer1Sid = 0u;
					fNativeLayer1Gen = 0u;
				}
				if (fLastLayer0 != nullptr) {
					MiniIOSurfaceDrop(fLastLayer0);
					fLastLayer0 = nullptr;
				}
				uint8_t * targetBuf = fNativeLayer0 != nullptr ? fNativeLayer0 : fNativeFrame;
				if (fWidth == fPanelWidth && fHeight == fPanelHeight) {
					const uint8_t * input = primary->pixels();
					const uint32_t inputStride = primary->info.bytesPerRow;
					traceSnapshot = gFuxiScrollTrace && fRecBase != nullptr && !fRecDone &&
					    fFirstFrame != 0 && micros(ready - fFirstFrame) >= (uint64_t) gRecStart * 1000000;
					const bool verifySnapshot = gFuxiPanelBeam &&
					    __atomic_load_n(&fuxiPanel120Active, __ATOMIC_RELAXED);
					const bool sampleInput = traceSnapshot || verifySnapshot;
					for (;; ++snapshotRetries) {
						if (sampleInput) {
							inputBefore = pixelSample(input, fWidth, fHeight, inputStride);
						}
						copyFrameParallel(targetBuf, fPanelWidth * 4, input, inputStride, fWidth, fHeight, primary->drawn != 0);
						if (sampleInput) {
							inputAfter = pixelSample(input, fWidth, fHeight, inputStride);
						}
						if (!verifySnapshot) {
							break;
						}
						const uint32_t copied = pixelSample(targetBuf, fWidth, fHeight, fWidth * 4);
						snapshotUnstable = copied != inputBefore && copied != inputAfter;
						if (!snapshotUnstable || snapshotRetries == 1) {
							break;
						}
					}
				} else {
					/* 直接 6 核缩放到 fNativeLayer0，省去整整一遍 10.37MB 冗余 memcpy！ */
					scaleToNativeFrame(primary, targetBuf);
				}
				if (targetBuf == fNativeLayer0) {
					fNativeLayer0Valid = true;
					fNativeLayer0HasContent = true;
				}
				snapshot = targetBuf;
				snapshotStride = fPanelWidth * 4;
				snapshotEnd = began = mach_absolute_time();
				if (singleSid != 0) {
					fRecentSid[singleSid & 3u] = singleSid;
					fRecentReadAt[singleSid & 3u] = snapshotEnd;
					fLastSingleSid = singleSid;
				}
				if (fSwapsShown >= 8 && fRecBase == NULL && !traceSnapshot && !gFuxiFBSample && surfaces[singleIdx] != NULL) {
					gShownSurface = singleSid;
					MiniIOSurfaceDrop(surfaces[singleIdx]);
					surfaces[singleIdx] = NULL;
				}
			}
		}
	}
	uint32_t swapLayers = 0;
	for (unsigned l = 0; l < SWAP_LAYERS; l++) {
		if (swapWord(swap, SWAP_SURFACE(l)) != 0) {
			swapLayers |= (1u << l);
		}
	}
	bool multiLayerSnapshot = false;
	bool multiLayerDirectDpu = false;
	bool multiKeepScreen = false;
	uint32_t multiDpuBackIdx = 0xffffffffu;
	if (snapshot == nullptr && !singleDirectDpu && ((swapLayers & ~1u) != 0 || k52RetainL1 || ((recActive || dpuFlip) && (swapLayers & 1u) != 0))) {
		const uint8_t bgKind = directKind != nullptr ? directKind[0] : 0u;
		const uint8_t fgKind = directKind != nullptr ? directKind[1] : 0u;
		const uint8_t fgSlot = directSlotIn != nullptr ? directSlotIn[1] : 0u;
		const uint32_t fgGen = directGenIn != nullptr ? directGenIn[1] : 0u;
		const bool allowMultiDirectWc = dpuFlip && !recActive && fRecBase == nullptr && !gFuxiScrollTrace && !gFuxiFBSample;
		const bool allowRecDualHw = hakios_r930_rec_dual_allow_hw_pipe(
		    dpuFlip, fuxiDpuDualActive(), recActive, gFuxiDpuRecDual != 0u,
		    fRecBase == nullptr, !gFuxiScrollTrace);
		gK46RecDualActiveNow = (recActive && gFuxiDpuRecDual != 0u);
		if (allowRecDualHw && !k58RetainL2 &&
		    tryComposeDualPipeDpu(swap, surfaces, clientFence, fgKind, fgSlot, fgGen, bgKind, k52RetainL1)) {
			if (recActive && gFuxiDpuRecDual != 0u) {
				fbRecPublishDualPipeCached(swap, surfaces, fgKind, fgGen);
			}
			gK46RecDualActiveNow = false;
			multiLayerDirectDpu = true;
			fLastShowDirect = true;
			/* 保留进入 tryComposeDualPipeDpu 前的 began，确保 in the driver 诚实计入双管道真实耗时（消除 1us 口径失真） */
			snapshotEnd = mach_absolute_time();
		} else if ((gK46RecDualActiveNow = false, fNativeFrame != nullptr) &&
		    composeMultiLayerToNative(swap, surfaces, allowMultiDirectWc ? &multiDpuBackIdx : nullptr,
		    directKind, directSlotIn, directGenIn, &multiKeepScreen, k52RetainL1)) {
			if (multiKeepScreen) {
				multiLayerDirectDpu = true;
			} else {
				multiLayerSnapshot = true;
				snapshot = fNativeFrame;
				snapshotStride = fPanelWidth * 4;
			}
			/* 保留 began 诚实计入 composeMultiLayerToNative 真实耗时，避免隐匿超预算掉帧 */
			snapshotEnd = mach_absolute_time();
		}
	}
	fBeamScan = (beamActive && !dpuFlip) ? beamNextScan(began) : 0;
	if (beamActive) {
		/* (on the panel when that scan reads it: that is the beat now, kept by the panel) */
		fStatOnBeat++;
	} else if (gOnTheBeat) {
		uint64_t period, aim, next;

		nanoseconds_to_absolutetime(NSEC_PER_SEC / refreshHz(), &period);
		aim = period * 3 / 8;
		next = fReady;
		fReady = began;
		if (fBeat == 0 || began - next > period * 3 / 2) {
			fBeat = began;
		} else {
			for (next = fBeat + period; next < began; next += period) {
			}
			if (next - began > aim) {
				next -= (next - began - aim) / 8;
			} else {
				next += (aim - (next - began)) / 8;
			}
			clock_delay_until(next);
			fBeat = next;
			fStatOnBeat++;
			fStatBeatWait += mach_absolute_time() - began;
			began = mach_absolute_time();
		}
	}
	shown = began;
	/* (队列槽位已在 scaleToNativeFrame 前提前释放，确保 backboardd 双缓冲零等待并行渲染下一帧) */
	IOLockLock(fLock);
	if (fLastFrame != 0) {
		absolutetime_to_nanoseconds(began - fLastFrame, &nanos);
		nanos /= NSEC_PER_MSEC;
		if (nanos >= FRAME_PAUSE) {
			fFramePauses++;
		} else {
			fFrameTimes[nanos < FRAME_TIMES ? nanos : FRAME_TIMES]++;
			fFrameLongest = nanos > fFrameLongest ? (uint32_t) nanos : fFrameLongest;
		}
	}
	fLastFrame = began;
	report = fSwapsShown < 8;
	if (report) {
		IOLog("MiniIOMobileFramebuffer: swap %u (#%u): surfaces %u %u %u %u, layers set 0x%x cleared 0x%x\n",
		    swapWord(swap, SWAP_ID), fSwapsShown, swapWord(swap, SWAP_SURFACE(0)), swapWord(swap, SWAP_SURFACE(1)),
		    swapWord(swap, SWAP_SURFACE(2)), swapWord(swap, SWAP_SURFACE(3)), set, swapWord(swap, SWAP_LAYERS_CLEARED));
	}
	uint32_t cleared = clearedPre;
	const unsigned primaryDrawLayer = (!multiLayerSnapshot && snapshot != nullptr) ? singleShownLayer :
	    (singleDirectDpu ? singleShownLayer : 0u);
	if (multiLayerSnapshot || multiLayerDirectDpu || singleDirectDpu) {
		if (!fGraphics) {
			fGraphics = true;
			PE_initialize_console(NULL, kPEGraphicsMode);
		}
		if (multiLayerSnapshot) {
			if (multiDpuBackIdx != 0xffffffffu) {
				fuxiDpuCommitFrame(multiDpuBackIdx, &fSwapsWaiting);
			} else {
				blitNativeFrame(snapshot, snapshotStride, 0);
				if (recActive) {
					fbRecPublish(snapshot, snapshotStride);
				}
			}
		}
		for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
			uint32_t sid = swapWord(swap, SWAP_SURFACE(layer));
			MiniIOSurface * s = surfaces[layer];
			layers |= sid != 0 ? 1u << layer : 0;
			for (unsigned i = 0; layer == primaryDrawLayer && sid != 0 && i < 8; i++) {
				if (fStatSurfaces[i] == 0 || fStatSurfaces[i] == sid) {
					fStatSurfaces[i] = sid;
					break;
				}
			}
			if (sid != 0 && report) {
				int32_t src[4], dst[4];
				memcpy(src, swap + SWAP_SOURCE(layer), sizeof(src));
				memcpy(dst, swap + SWAP_DEST(layer), sizeof(dst));
				IOLog("MiniIOMobileFramebuffer: swap %u layer %u: surface %u%s (%ux%u '%c%c%c%c') "
				    "from %d,%d %dx%d to %d,%d %dx%d, layers set 0x%x (shadow)\n", swapWord(swap, SWAP_ID), layer, sid,
				    s ? "" : " MISSING", s ? s->info.width : 0, s ? s->info.height : 0,
				    s ? (int) (s->info.pixelFormat >> 24 & 0xff) : '?', s ? (int) (s->info.pixelFormat >> 16 & 0xff) : '?',
				    s ? (int) (s->info.pixelFormat >> 8 & 0xff) : '?', s ? (int) (s->info.pixelFormat & 0xff) : '?',
				    src[0], src[1], src[2], src[3], dst[0], dst[1], dst[2], dst[3], set);
			}
			if (layer == primaryDrawLayer && sid != 0 && s != NULL) {
				recorded = s;
				if (!recActive) {
					gShownSurface = sid;
				}
			}
		}
	} else {
		bool fallbackDrewNative = false;
		for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
		uint32_t sid = swapWord(swap, SWAP_SURFACE(layer));
		int32_t src[4], dst[4];
		MiniIOSurface * s;

		layers |= sid != 0 ? 1u << layer : 0;
		/* the frames' surfaces: is it a few, in turn? */
		for (unsigned i = 0; layer == primaryDrawLayer && sid != 0 && i < 8; i++) {
			if (fStatSurfaces[i] == 0 || fStatSurfaces[i] == sid) {
				fStatSurfaces[i] = sid;
				break;
			}
		}
		if (sid == 0) {
			/* 若唯一有效层 (如 layer 1, 0x2) 已安全直走单层快路径 (snapshot != nullptr)，跳过无底图层的重复重绘/清黑 */
			if (snapshot != nullptr && primaryDrawLayer > 0u) {
				continue;
			}
			/* 当仅前景叠加层 (layer 1+) 更新而底层视频 (layer 0) 复用上一帧时，严禁 bzero 涂黑全屏，先重绘缓存底图再 Alpha 叠画 */
			if (layer == 0 && (swapLayers & ~1u) != 0 && !(cleared & 1u) && isNativeBGRA(fLastLayer0) && fGraphics) {
				if (dpuFlip) {
					if (fNativeFrame != nullptr) {
						bzero(fNativeFrame, (size_t) fPanelHeight * fPanelWidth * 4u);
						drawLayer(fLastLayer0, fLastLayer0Src, fLastLayer0Dst, nullptr, 0, false, fNativeFrame);
						fallbackDrewNative = true;
					}
				} else {
					drawLayer(fLastLayer0, fLastLayer0Src, fLastLayer0Dst, nullptr, 0, false);
				}
				continue;
			}
			/* the bottom layer taken away with no overlay layers: screen is black */
			if (layer == 0 && (swapLayers & ~1u) == 0 && (set & 1) && fGraphics) {
				fNativeLayer0Valid = false;
				fNativeLayer0HasContent = false;
				hakios_r929_fg_cache_clear_all(&gFuxiFgCache);
				fNativeLayer1Valid = false;
				fNativeLayer1Sid = 0u;
				fNativeLayer1Gen = 0u;
				if (fLastLayer0 != NULL) {
					MiniIOSurfaceDrop(fLastLayer0);
					fLastLayer0 = NULL;
				}
				uint32_t clearIdx = 0;
				uint8_t * clearBuf = nullptr;
				if (dpuFlip) {
					if (fuxiDpuBeginFrame(&clearIdx, &clearBuf)) {
						bzero(clearBuf, kFuxiDpuDirectFrameBytes);
						fuxiDpuCommitFrame(clearIdx);
					}
				} else {
					for (uint32_t y = 0; y < fPanelHeight; y++) {
						bzero(fBase + (size_t) y * fRowBytes, (size_t) fPanelWidth * 4);
					}
				}
			}
			continue;
		}
		memcpy(src, swap + SWAP_SOURCE(layer), sizeof(src));
		memcpy(dst, swap + SWAP_DEST(layer), sizeof(dst));
		s = surfaces[layer];
		uint8_t fbKind = (layer < SWAP_LAYERS && directKind != nullptr) ? directKind[layer] : 0u;
		uint8_t fbSlot = (layer < SWAP_LAYERS && directSlotIn != nullptr) ? directSlotIn[layer] : 0u;
		uint32_t fbGen = (layer < SWAP_LAYERS && directGenIn != nullptr) ? directGenIn[layer] : 0u;
		if (s != NULL && isNativeBGRA(s) &&
		    hakios_r954_k58_should_reread_tag_post_fence(gFuxiDpuR954K58 != 0u, fbKind)) {
			uint8_t rkF = 0u, rsF = 0u;
			uint32_t rgF = 0u;
			bool upF = false;
			readSurfaceMagicTag(s, fPanelWidth, fPanelHeight, fWidth, fHeight, &rkF, &rsF, &rgF);
			hakios_r954_k58_resolve_post_fence_tag(
			    gFuxiDpuR954K58 != 0u, fbKind, fbSlot, fbGen, rkF, rsF, rgF,
			    &fbKind, &fbSlot, &fbGen, &upF);
			if (upF) {
				__atomic_fetch_add(&gK58StaleHk10Upgrade, 1ULL, __ATOMIC_RELAXED);
				__atomic_fetch_add(&fuxiDpuDualTagRefresh, 1, __ATOMIC_RELAXED);
			}
		}
		const bool fbIsHkdp = (fbKind >= 2u && fbKind <= 4u);
		if (layer == 0 && isNativeBGRA(s) && !fbIsHkdp) {
			MiniIOSurface * prev = fLastLayer0;
			fLastLayer0 = MiniIOSurfaceCopy(sid);
			if (prev != NULL) {
				MiniIOSurfaceDrop(prev);
			}
			memcpy(fLastLayer0Src, src, sizeof(src));
			memcpy(fLastLayer0Dst, dst, sizeof(dst));
		}
		if (report) {
			IOLog("MiniIOMobileFramebuffer: swap %u layer %u: surface %u%s (%ux%u '%c%c%c%c') "
			    "from %d,%d %dx%d to %d,%d %dx%d, layers set 0x%x\n", swapWord(swap, SWAP_ID), layer, sid,
			    s ? "" : " MISSING", s ? s->info.width : 0, s ? s->info.height : 0,
			    s ? (int) (s->info.pixelFormat >> 24 & 0xff) : '?', s ? (int) (s->info.pixelFormat >> 16 & 0xff) : '?',
			    s ? (int) (s->info.pixelFormat >> 8 & 0xff) : '?', s ? (int) (s->info.pixelFormat & 0xff) : '?',
			    src[0], src[1], src[2], src[3], dst[0], dst[1], dst[2], dst[3], set);
		}
		if (layer == primaryDrawLayer && snapshot != nullptr && s == NULL) {
			if (!fGraphics) {
				fGraphics = true;
				PE_initialize_console(NULL, kPEGraphicsMode);
			}
			blitNativeFrame(snapshot, snapshotStride, 0);
			if (recActive) {
				fbRecPublish(snapshot, snapshotStride);
			}
			continue;
		}
		if (s == NULL) {
			continue;
		}
		if (!isNativeBGRA(s)) {
			if (isHdrCompatSurface(s)) {
				if (!fGraphics) {
					fGraphics = true;
					PE_initialize_console(NULL, kPEGraphicsMode);
				}
				if (dpuFlip) {
					if (fNativeFrame != nullptr) {
						if (!fallbackDrewNative) {
							bzero(fNativeFrame, (size_t) fPanelHeight * fPanelWidth * 4u);
						}
						if (drawHdrCompatLayer(s, src, dst, layer > 0, fNativeFrame)) {
							fallbackDrewNative = true;
						}
					}
				} else {
					drawHdrCompatLayer(s, src, dst, layer > 0);
				}
			}
			continue;
		}
		if (isNativeBGRA(s)) {
			if (!fGraphics) {
				/* the first picture: the kernel's text console must stop drawing over it */
				fGraphics = true;
				PE_initialize_console(NULL, kPEGraphicsMode);
			}
			const bool sample = gFuxiFBSample && report && layer == primaryDrawLayer &&
			    fBase && fPanelWidth && fPanelHeight && (uint64_t) fPanelWidth * 4 <= fRowBytes &&
			    s->pixels() && s->info.width && s->info.height &&
			    (uint64_t) s->info.width * 4 <= s->info.bytesPerRow &&
			    surfaceHolds(s, s->info.height, s->info.width);
			uint32_t source = 0, before = 0;
			if (sample) {
				source = pixelSample(s->pixels(), s->info.width, s->info.height, s->info.bytesPerRow);
				before = pixelSample(fBase, fPanelWidth, fPanelHeight, fRowBytes);
				IOLog("[DEBUG-fuxi-fb] swap=%u surface=%u source=%08x before=%08x\n",
				    swapWord(swap, SWAP_ID), sid, source, before);
			}
			const bool traceWrite = traceSnapshot && layer == primaryDrawLayer && gFuxiPanelBeam &&
			    (gIntfPhysical == 0 || gIntfPhysical == kFuxiIntf1) &&
			    __atomic_load_n(&fuxiPanel120Active, __ATOMIC_RELAXED);
			if (layer == primaryDrawLayer && snapshot != nullptr) {
				blitNativeFrame(snapshot, snapshotStride, traceWrite ? swapWord(swap, SWAP_ID) : 0, snapshotInvalSrc);
				if (recActive) {
					fbRecPublish(snapshot, snapshotStride);
				}
			} else if (fbIsHkdp) {
				/* r862/r863: 切任务缩放 (singleFullLayer==false) 兜底循环遇到 HKDP，严禁裸读空壳 s->pixels()，
				 * 且 dpuFlip 激活时严禁以 shadowDst=nullptr 裸写 fBase (即 slot 0) 防止 fbSlot==0 原地自踩或 4320B 越步长写！ */
				if (fbGen != 0u && fbSlot < 4u && fuxiDpuValidateDirectLease(fbSlot, fbGen)) {
					const uint8_t * hkSrc = fuxiDpuDirectSlotBuf(fbSlot);
					if (hkSrc != nullptr && (hakios_gpu_wait_direct_slot == nullptr ||
					    hakios_gpu_wait_direct_slot(fbSlot, SWAP_GPU_MS))) {
						__asm__ volatile("dsb sy" ::: "memory");
						if (dpuFlip) {
							if (fNativeFrame != nullptr) {
								if (!fallbackDrewNative) {
									bzero(fNativeFrame, (size_t) fPanelHeight * fPanelWidth * 4u);
								}
								drawLayer(s, src, dst, hkSrc, 0, layer > 0, fNativeFrame, nullptr, 0, false, kFuxiDpuDirectStride);
								fallbackDrewNative = true;
							}
						} else {
							drawLayer(s, src, dst, hkSrc, traceWrite ? swapWord(swap, SWAP_ID) : 0,
							    layer > 0, nullptr, nullptr, 0, false, kFuxiDpuDirectStride);
						}
					}
					fuxiDpuReleaseDirectLease(fbSlot, fbGen);
				} else {
					__atomic_fetch_add(&fuxiDpuDirectSkipped, 1, __ATOMIC_RELAXED);
					continue;
				}
			} else if (dpuFlip) {
				/* r863: dpuFlip 激活态下严禁裸写 4320B 至 fBase，统一经 fNativeFrame -> blitNativeFrame (4352B) 提交 */
				if (fNativeFrame != nullptr) {
					const bool coversAll = (dst[2] <= 0 || dst[3] <= 0 ||
					    (dst[0] <= 0 && dst[1] <= 0 && dst[0] + dst[2] >= (int32_t) fWidth && dst[1] + dst[3] >= (int32_t) fHeight));
					if (!fallbackDrewNative && (layer > 0 || !coversAll)) {
						bzero(fNativeFrame, (size_t) fPanelHeight * fPanelWidth * 4u);
					}
					drawLayer(s, src, dst, nullptr, 0, layer > 0, fNativeFrame);
					fallbackDrewNative = true;
				}
			} else {
				drawLayer(s, src, dst, nullptr, traceWrite ? swapWord(swap, SWAP_ID) : 0, layer > 0);
			}
			if (sample) {
				IOLog("[DEBUG-fuxi-fb] swap=%u after=%08x\n", swapWord(swap, SWAP_ID),
				    pixelSample(fBase, fPanelWidth, fPanelHeight, fRowBytes));
			}
			if (layer == primaryDrawLayer && s != NULL) {
				recorded = s;   /* (recorded once the frame is in the panel's memory: see below) */
				/* Only an unscaled, single-layer swap has the same pixels as the scanout buffer. */
				recordFullFrame = gFuxiScrollTrace && fRecBase &&
				    s->info.width == fWidth && s->info.height == fHeight &&
				    fWidth == fPanelWidth && fHeight == fPanelHeight &&
				    (uint64_t) fPanelWidth * 4 <= fRowBytes &&
				    src[0] == 0 && src[1] == 0 && src[2] == (int32_t) fWidth && src[3] == (int32_t) fHeight &&
				    dst[0] == 0 && dst[1] == 0 && dst[2] == (int32_t) fWidth && dst[3] == (int32_t) fHeight;
				if (!recActive) {
					gShownSurface = sid;
				}
			}
		}
		}
		if (fallbackDrewNative) {
			blitNativeFrame(fNativeFrame, fPanelWidth * 4u, 0);
			if (recActive) {
				fbRecPublish(fNativeFrame, fPanelWidth * 4u);
			}
		}
	}
	if (!singleDirectSkipped && !multiKeepScreen && fGraphics) {
		publishFbFgSurfaceState(swap, surfaces, directKind,
		    k52RetainL1 || (gFuxiDpuR955K59 != 0u && k58RetainL2),
		    multiLayerDirectDpu && !multiKeepScreen, multiLayerSnapshot);
	}
	drawn = mach_absolute_time();
	if (hakios_launch_wf_note_frame != nullptr) {
		hakios_launch_wf_note_frame();
	}
	if (recorded != NULL) {
		const uint32_t swapID = swapWord(swap, SWAP_ID);
		if (traceSnapshot) {
			const uint32_t live = pixelSample(recorded->pixels(), fWidth, fHeight, recorded->info.bytesPerRow);
			hakios_tl("[DEBUG-fuxi-stage] swap=%u ready_us=%llu snapshot_us=%llu input_before=%08x input_after=%08x input_present=%08x "
			    "retries=%u unstable=%u\n", swapID, micros(ready), micros(snapshotEnd - ready),
			    inputBefore, inputAfter, live, snapshotRetries, (unsigned) snapshotUnstable);
		}
		if (traceSnapshot && gFuxiPanelBeam && (gIntfPhysical == 0 || gIntfPhysical == kFuxiIntf1)) {
			recordFuxiMisr(swapID);
		}
		record(recorded, swapID, recordFullFrame && layers == 1,
		    fWidth == fPanelWidth && fHeight == fPanelHeight ? snapshot : nullptr);
	}
	if (fRecDone && __atomic_load_n(&fuxiMisrArmed, __ATOMIC_ACQUIRE)) {
		stopFuxiMisr(reinterpret_cast<volatile uint32_t *>(fBeamIntf));
		IOLog("[DEBUG-fuxi-intf-crc] summary samples=%u invalid=%u\n", fFuxiMisrSamples, fFuxiMisrInvalid);
	}
	fSwapsShown++;
	uint64_t clpcDtUs = 0ULL;
	if (fP120PrevDrawn != 0 && drawn > fP120PrevDrawn) {
		uint64_t p120Ns = 0;
		absolutetime_to_nanoseconds(drawn - fP120PrevDrawn, &p120Ns);
		uint64_t dtUs = p120Ns / 1000ULL;
		clpcDtUs = dtUs;
		if (dtUs > 0ULL && dtUs <= 50000ULL) {
			uint32_t bkt = (uint32_t)(dtUs / 500ULL);
			if (bkt > 63u) {
				bkt = 63u;
			}
			fP120WinHist[bkt]++;
			fP120WinN++;
			fP120TotHist[bkt]++;
			fP120TotN++;
			if (dtUs > 10000ULL) {
				fP120WinGt10++;
				fP120TotGt10++;
			}
			if (dtUs > 16670ULL) {
				fP120WinGt16++;
				fP120TotGt16++;
			}
		}
	}
	fP120PrevDrawn = drawn;
	if (hakios_cpufreq_frame_deadline != nullptr && clpcDtUs > 0ULL && clpcDtUs <= 35000ULL &&
	    !(singleDirectSkipped && gFuxiDpuK32 != 0u)) {
		uint64_t gpuWaitUs = (ready > dequeued) ? micros(ready - dequeued) : 0ULL;
		uint64_t driverUs = (drawn > began) ? micros(drawn - began) : 0ULL;
		hakios_cpufreq_frame_deadline((uint32_t)clpcDtUs, (uint32_t)gpuWaitUs, (uint32_t)driverUs, fShowSwapLate);
	}
	if (gFrameMeter == 1u) {
		__atomic_add_fetch(&gMeterSeq, 1u, __ATOMIC_ACQ_REL);
		uint64_t n = __atomic_load_n(&gMeterFrames, __ATOMIC_RELAXED);
		__atomic_store_n(&gMeterDone[n % FUXI_METER_SLOTS], drawn, __ATOMIC_RELAXED);
		__atomic_store_n(&gMeterFrames, n + 1u, __ATOMIC_RELAXED);
		__atomic_add_fetch(&gMeterSeq, 1u, __ATOMIC_RELEASE);
	}
	if (gTouchLat) {
		hakios_tl("tl: v %u ready %llu shown %llu done %llu\n", swapWord(swap, SWAP_ID), micros(ready), micros(shown),
		    micros(drawn));
	}
	if (gFuxiScrollTrace && fBeamScan != 0) {
		/* Keep per-swap coverage near the capture when upstream timing is also logged. */
		const uint64_t replayStartUs = (uint64_t) gRecStart * 1000000;
		const uint64_t sinceFirstUs = fFirstFrame != 0 && drawn >= fFirstFrame ?
		    micros(drawn - fFirstFrame) : 0;
		const uint64_t replayEndUs = replayStartUs + (gFuxiUpstreamTrace ? (uint64_t) gRecSeconds + 2 : 45) * 1000000;
		const bool replayActive = fFirstFrame != 0 &&
		    sinceFirstUs + 3000000 >= replayStartUs &&
		    sinceFirstUs <= replayEndUs;
		if (report || gRecSeconds == 0 || replayActive) {
			IOLog("[DEBUG-fuxi-scroll] swap=%u ready_us=%llu scan_us=%llu done_us=%llu layers=%#x "
			    "submit_us=%llu dequeue_us=%llu gpu_timeout=%#x\n",
			    swapWord(swap, SWAP_ID), micros(ready), micros(fBeamScan), micros(drawn), layers,
			    micros(submitted), micros(dequeued), timedOut);
		}
	}
	if (layers != fLayersShown) {
		static uint32_t sLayerChangeLogs = 0;
		if (sLayerChangeLogs < 16u) {
			sLayerChangeLogs++;
			IOLog("MiniIOMobileFramebuffer: swap #%u: surfaces in layers 0x%x now (0x%x before): %u %u %u %u\n", fSwapsShown, layers,
			    fLayersShown, swapWord(swap, SWAP_SURFACE(0)), swapWord(swap, SWAP_SURFACE(1)), swapWord(swap, SWAP_SURFACE(2)),
			    swapWord(swap, SWAP_SURFACE(3)));
		}
		fLayersShown = layers;
	}

	/* every five seconds in which something was drawn: how many frames, and what each cost here */
	fStatFrames++;
	fStatDrawing += mach_absolute_time() - began;
	if (fStatSince == 0) {
		fStatSince = began;
	}
	absolutetime_to_nanoseconds(mach_absolute_time() - fStatSince, &nanos);
	if (nanos >= 5 * NSEC_PER_SEC) {
		uint64_t drawing, waiting, beat;
		unsigned different;

		absolutetime_to_nanoseconds(fStatDrawing, &drawing);
		absolutetime_to_nanoseconds(fStatWaiting, &waiting);
		absolutetime_to_nanoseconds(fStatBeatWait, &beat);
		IOLog("MiniIOMobileFramebuffer: %u frames in %llu ms (%llu a second), %llu us each in the driver, after %llu us "
		    "waiting for the GPU and, %u of them, %llu us for the next refresh; %u swaps waited for the frame before, "
		    "%u gave up; %u swaps came a refresh late themselves; %u frames drawn again filtered; %u of %u too late for the next scan\n", fStatFrames, nanos / NSEC_PER_MSEC,
		    fStatFrames * NSEC_PER_SEC / nanos, drawing / fStatFrames / NSEC_PER_USEC,
		    waiting / fStatFrames / NSEC_PER_USEC, fStatOnBeat, fStatOnBeat ? beat / fStatOnBeat / NSEC_PER_USEC : 0,
		    fStatHeld, fStatLost, fStatSwapsLate, fStatSettled, fStatScansMissed, fStatScans);
		if (fP120WinN > 0u && fP120TotN > 0ULL) {
			auto pctTenths32 = [](const uint32_t *h, uint32_t total, uint32_t pct) -> uint32_t {
				uint32_t target = (total * pct + 99u) / 100u;
				if (target == 0u) target = 1u;
				uint32_t acc = 0u;
				for (uint32_t i = 0u; i < 64u; i++) {
					acc += h[i];
					if (acc >= target) {
						return i * 5u + 5u; /* 0.1 ms units (upper bound of 0.5 ms bucket) */
					}
				}
				return 320u;
			};
			auto pctTenths64 = [](const uint64_t *h, uint64_t total, uint64_t pct) -> uint32_t {
				uint64_t target = (total * pct + 99ULL) / 100ULL;
				if (target == 0ULL) target = 1ULL;
				uint64_t acc = 0ULL;
				for (uint32_t i = 0u; i < 64u; i++) {
					acc += h[i];
					if (acc >= target) {
						return i * 5u + 5u;
					}
				}
				return 320u;
			};
			uint32_t wp50 = pctTenths32(fP120WinHist, fP120WinN, 50u);
			uint32_t wp95 = pctTenths32(fP120WinHist, fP120WinN, 95u);
			uint32_t wp99 = pctTenths32(fP120WinHist, fP120WinN, 99u);
			uint32_t wgt10_t = (uint32_t)(((uint64_t)fP120WinGt10 * 1000ULL) / (uint64_t)fP120WinN);
			uint32_t wgt16_t = (uint32_t)(((uint64_t)fP120WinGt16 * 1000ULL) / (uint64_t)fP120WinN);
			uint32_t tp50 = pctTenths64(fP120TotHist, fP120TotN, 50ULL);
			uint32_t tp95 = pctTenths64(fP120TotHist, fP120TotN, 95ULL);
			uint32_t tp99 = pctTenths64(fP120TotHist, fP120TotN, 99ULL);
			uint32_t tgt10_t = (uint32_t)((fP120TotGt10 * 1000ULL) / fP120TotN);
			uint32_t tgt16_t = (uint32_t)((fP120TotGt16 * 1000ULL) / fP120TotN);
			IOLog("MiniIOMobileFramebuffer: p120-gate win(n=%u p50=%u.%ums p95=%u.%ums p99=%u.%ums gt10=%u(%u.%u%%) gt16=%u(%u.%u%%)) "
			    "total(n=%llu p50=%u.%ums p95=%u.%ums p99=%u.%ums gt10=%llu(%u.%u%%) gt16=%llu(%u.%u%%))\n",
			    fP120WinN, wp50 / 10u, wp50 % 10u, wp95 / 10u, wp95 % 10u, wp99 / 10u, wp99 % 10u,
			    fP120WinGt10, wgt10_t / 10u, wgt10_t % 10u, fP120WinGt16, wgt16_t / 10u, wgt16_t % 10u,
			    fP120TotN, tp50 / 10u, tp50 % 10u, tp95 / 10u, tp95 % 10u, tp99 / 10u, tp99 % 10u,
			    fP120TotGt10, tgt10_t / 10u, tgt10_t % 10u, fP120TotGt16, tgt16_t / 10u, tgt16_t % 10u);
			bzero(fP120WinHist, sizeof(fP120WinHist));
			fP120WinN = fP120WinGt10 = fP120WinGt16 = 0u;
		}
		fStatScans = fStatScansMissed = 0;
		if (fBeamIntf != 0) {
			char shares[8 * 24] = "";
			size_t at = 0;

			for (unsigned share = 0; share < fThreads && share < 8; share++) {
				uint64_t took;

				absolutetime_to_nanoseconds(fStatShareTime[share], &took);
				at += (size_t) snprintf(shares + at, sizeof(shares) - at, " %llu/%u/%u", fStatShares[share] != 0 ? took / fStatShares[share] / NSEC_PER_USEC : 0,
				    fStatShareTorn[share], fStatShareClose[share]);
				fStatShareTime[share] = 0;
				fStatShares[share] = fStatShareTorn[share] = fStatShareClose[share] = 0;
			}
			IOLog("MiniIOMobileFramebuffer: shares of the rows, us each/torn/close:%s; %u not drawn again, their surface taken for the next frame\n", shares, fStatSettleReused);
			fStatSettleReused = 0;
		}
		if (__atomic_load_n(&fuxiDpuFlipMode, __ATOMIC_ACQUIRE) != 0u) {
			uint32_t repN = 0, repMin = 0, repMax = 0, repAvg = 0;
			if (fuxiPanelLock != nullptr) {
				IOLockLock(fuxiPanelLock);
				repN = fuxiDpuRepLineCount;
				if (repN != 0u) {
					repMin = fuxiDpuRepLineMin;
					repMax = fuxiDpuRepLineMax;
					repAvg = (uint32_t) (fuxiDpuRepLineSum / repN);
					fuxiDpuRepLineSum = 0;
					fuxiDpuRepLineCount = fuxiDpuRepLineMin = fuxiDpuRepLineMax = 0;
				}
				IOLockUnlock(fuxiPanelLock);
			}
			IOLog("[fuxi-dpu-flip] stats mode=%u bufs=%u front=%u flips=%llu waits=%llu fifo=%llu replaced=%llu timeouts=%llu rep_line=%u/%u/%u(n=%u) te_pred=%llu/%llu porchHit=%llu cross=%u\n",
			    __atomic_load_n(&fuxiDpuFlipMode, __ATOMIC_ACQUIRE),
			    fuxiDpuBufCount, fuxiDpuFrontIdx, fuxiDpuFlips, fuxiDpuWaits, fuxiDpuFifoSaved, fuxiDpuReplaced, fuxiDpuTimeouts,
			    repMin, repAvg, repMax, repN,
			    __atomic_load_n(&fuxiDpuFlipPredSleeps, __ATOMIC_RELAXED),
			    __atomic_load_n(&fuxiDpuFlipFinePolls, __ATOMIC_RELAXED),
			    (unsigned long long)__atomic_load_n(&fuxiDpuK38PorchHits, __ATOMIC_RELAXED),
			    (unsigned)__atomic_load_n(&fuxiDpuK36CrossOverUs, __ATOMIC_RELAXED));
			if (fuxiPanelLock != nullptr) {
				uint32_t tpWinN = 0u, tpWinGt10 = 0u, tpWinGt16 = 0u, tpWinHwMiss = 0u;
				uint64_t tpTotN = 0ULL, tpTotGt10 = 0ULL, tpTotGt16 = 0ULL, tpTotHwMiss = 0ULL;
				IOLockLock(fuxiPanelLock);
				tpWinN = fuxiDpuTePaceWinN;
				tpWinGt10 = fuxiDpuTePaceWinGt10;
				tpWinGt16 = fuxiDpuTePaceWinGt16;
				tpWinHwMiss = fuxiDpuTePaceWinHwMiss;
				tpTotN = fuxiDpuTePaceTotN;
				tpTotGt10 = fuxiDpuTePaceTotGt10;
				tpTotGt16 = fuxiDpuTePaceTotGt16;
				tpTotHwMiss = fuxiDpuTePaceTotHwMiss;
				fuxiDpuTePaceWinN = fuxiDpuTePaceWinGt10 = fuxiDpuTePaceWinGt16 = fuxiDpuTePaceWinHwMiss = 0u;
				IOLockUnlock(fuxiPanelLock);
				if (tpWinN > 0u && tpTotN > 0ULL) {
					const uint32_t w10 = (uint32_t)(((uint64_t)tpWinGt10 * 1000ULL) / (uint64_t)tpWinN);
					const uint32_t w16 = (uint32_t)(((uint64_t)tpWinGt16 * 1000ULL) / (uint64_t)tpWinN);
					const uint32_t t10 = (uint32_t)((tpTotGt10 * 1000ULL) / tpTotN);
					const uint32_t t16 = (uint32_t)((tpTotGt16 * 1000ULL) / tpTotN);
					IOLog("MiniIOMobileFramebuffer: te_pace(n=%u gt10=%u(%u.%u%%) gt16=%u(%u.%u%%)) "
					    "total(n=%llu gt10=%llu(%u.%u%%) gt16=%llu(%u.%u%%)) skip=%llu hw_miss=%u/%llu\n",
					    tpWinN, tpWinGt10, w10 / 10u, w10 % 10u, tpWinGt16, w16 / 10u, w16 % 10u,
					    tpTotN, tpTotGt10, t10 / 10u, t10 % 10u, tpTotGt16, t16 / 10u, t16 % 10u,
					    __atomic_load_n(&fuxiDpuDirectSkipped, __ATOMIC_RELAXED), tpWinHwMiss, tpTotHwMiss);
				}
			}
			if (__atomic_load_n(&fuxiDpuDualReady, __ATOMIC_ACQUIRE)) {
				const uint64_t dh = __atomic_load_n(&fuxiDpuDualHits, __ATOMIC_RELAXED);
				const uint64_t df = __atomic_load_n(&fuxiDpuDualFallbacks, __ATOMIC_RELAXED);
				if (dh != 0 || df != 0) {
					const uint64_t dr = __atomic_load_n(&fuxiDpuDualBgReuse, __ATOMIC_RELAXED);
					const uint64_t dfr = __atomic_load_n(&fuxiDpuDualFgReuse, __ATOMIC_RELAXED);
					const uint64_t du = __atomic_load_n(&fuxiDpuDualUsSum, __ATOMIC_RELAXED);
					const uint64_t dhdr = __atomic_load_n(&fuxiDpuDualHdrBg, __ATOMIC_RELAXED);
					const uint64_t dtr = __atomic_load_n(&fuxiDpuDualTagRefresh, __ATOMIC_RELAXED);
					const uint64_t dnfh = __atomic_load_n(&fuxiDpuNativeFgHits, __ATOMIC_RELAXED);
					const uint64_t dnfs = __atomic_load_n(&fuxiDpuNativeFgSkip, __ATOMIC_RELAXED);
					const uint64_t dlfg = __atomic_load_n(&fuxiDpuLastFgHits, __ATOMIC_RELAXED);
					const uint64_t k46Resc = __atomic_load_n(&gK46PrescaleRescueCount, __ATOMIC_RELAXED);
					const uint64_t k46RdH = __atomic_load_n(&gK46RecDualHits, __ATOMIC_RELAXED);
					const uint64_t k46RdS = __atomic_load_n(&gK46RecDualSkip, __ATOMIC_RELAXED);
					const uint64_t k51Keep = __atomic_load_n(&gK51FgKeepScreen, __ATOMIC_RELAXED);
					const uint64_t k52Ret = __atomic_load_n(&gK52RetainedL1Hits, __ATOMIC_RELAXED);
					const uint64_t k52Rec = __atomic_load_n(&gK52SidFgRecov, __ATOMIC_RELAXED);
					const uint64_t k52Abt = __atomic_load_n(&gK52ShellAbort, __ATOMIC_RELAXED);
					const uint64_t k58Up = __atomic_load_n(&gK58StaleHk10Upgrade, __ATOMIC_RELAXED);
					const uint64_t k58Rej = __atomic_load_n(&gK58K46HkdpReject, __ATOMIC_RELAXED);
					const uint64_t k58Mid = __atomic_load_n(&gK58MidDrawAbort, __ATOMIC_RELAXED);
					const uint64_t k58L2 = __atomic_load_n(&gK58L2UiRetainHits, __ATOMIC_RELAXED);
					const uint64_t k59Shl = __atomic_load_n(&gK59EmptyShellBlocked, __ATOMIC_RELAXED);
					const uint64_t k59Zhd = __atomic_load_n(&gK59ZeroTagHkdpHold, __ATOMIC_RELAXED);
					const uint64_t k59Rbs = __atomic_load_n(&gK59ReuseBySidHits, __ATOMIC_RELAXED);
					const uint64_t k59Stl = __atomic_load_n(&gK59SettleRetainGuard, __ATOMIC_RELAXED);
					IOLog("[AdrenoZero-DPU] stats dual_hits=%llu bg_reuse=%llu fg_reuse=%llu hdr_bg=%llu fallbacks=%llu tag_ref=%llu nf1_hit=%llu nf1_skip=%llu avg_us=%llu dual_on=%u last_fg_hit=%llu k46_resc=%llu rec_dual=%llu/%llu k51_keep=%llu k52=%llu/%llu/%llu k58=%llu/%llu/%llu/%llu k59=%llu/%llu/%llu/%llu\n",
					    dh, dr, dfr, dhdr, df, dtr, dnfh, dnfs, dh != 0 ? (du / dh) : 0, (unsigned) fuxiDpuDualOn, dlfg, k46Resc, k46RdH, k46RdS, k51Keep, k52Ret, k52Rec, k52Abt, k58Up, k58Rej, k58Mid, k58L2, k59Shl, k59Zhd, k59Rbs, k59Stl);
				}
			}
			{
				const uint64_t zHits = __atomic_load_n(&fuxiDpuDirectHits, __ATOMIC_RELAXED);
				const uint64_t zDualFg = __atomic_load_n(&fuxiDpuDirectDualFgHits, __ATOMIC_RELAXED);
				const uint64_t zLeases = __atomic_load_n(&fuxiDpuDirectLeases, __ATOMIC_RELAXED);
				if (zHits != 0 || zDualFg != 0 || zLeases != 0) {
					const uint64_t zFb = __atomic_load_n(&fuxiDpuDirectFallbacks, __ATOMIC_RELAXED);
					const uint64_t zExp = __atomic_load_n(&fuxiDpuDirectExpired, __ATOMIC_RELAXED);
					const uint64_t zSkip = __atomic_load_n(&fuxiDpuDirectSkipped, __ATOMIC_RELAXED);
					const uint64_t zUs = __atomic_load_n(&fuxiDpuDirectUsSum, __ATOMIC_RELAXED);
					const uint64_t zReused = __atomic_load_n(&fuxiDpuDirectReused, __ATOMIC_RELAXED);
					IOLog("[AdrenoZero-Direct] stats hits=%llu dual_fg=%llu fallbacks=%llu leases=%llu expired=%llu skipped=%llu avg_us=%llu reused=%llu\n",
					    zHits, zDualFg, zFb, zLeases, zExp, zSkip, zHits != 0 ? (zUs / zHits) : 0, zReused);
				}
			}
		}
		if (fStatFuxiScanWrites != 0) {
			IOLog("[DEBUG-fuxi-scan-write] summary samples=%u overlap=%u unknown=%u\n",
			    fStatFuxiScanWrites, fStatFuxiScanOverlaps, fStatFuxiScanUnknown);
			fStatFuxiScanWrites = fStatFuxiScanOverlaps = fStatFuxiScanUnknown = 0;
		}
		if (fStatFuxiWholeScans != 0) {
			IOLog("[DEBUG-fuxi-scan-frame] summary total=%u split=%u unknown=%u\n",
			    fStatFuxiWholeScans, fStatFuxiSplitFrames, fStatFuxiWholeUnknown);
			fStatFuxiWholeScans = fStatFuxiSplitFrames = fStatFuxiWholeUnknown = 0;
		}
		fStatSwapsLate = 0;
		for (different = 0; different < 8 && fStatSurfaces[different] != 0; different++) {
		}
		if (different == 8 && fStatFrames > 8) {
			uint32_t made, freed, again;
			uint64_t making, freeing;

			/* (CoreAnimation has made itself a new surface for every frame: see "the frames' surfaces" above) */
			MiniIOSurfaceCost(&made, &making, &freed, &freeing, &again);
			IOLog("MiniIOMobileFramebuffer: the frames came in surfaces %u, %u, %u, %u, %u and on, none twice; in that time "
			    "%u surfaces of all kinds were made, in %llu us each (%u of them of memory kept from one before), and %u "
			    "freed, in %llu us each\n", fStatSurfaces[0], fStatSurfaces[1], fStatSurfaces[2], fStatSurfaces[3],
			    fStatSurfaces[4], made, making, again, freed, freeing);
		}
		bzero(fStatSurfaces, sizeof(fStatSurfaces));
		fStatHeld = fStatLost = fStatOnBeat = fStatSettled = 0;
		fStatWaiting = fStatBeatWait = 0;
		reportFrameTimes();
		if (fDiff) {
			IOLog("MiniIOMobileFramebuffer: %llu pixels of the panel changed a frame, all within %u,%u to %u,%u\n",
			    fDiffPixels / fStatFrames, fDiffLeft, fDiffTop, fDiffRight, fDiffBottom);
			fDiffPixels = 0;
			fDiffLeft = fDiffTop = ~0u;
			fDiffRight = fDiffBottom = 0;
		}
		fStatFrames = 0;
		fStatDrawing = 0;
		fStatSince = 0;
	}
	IOLockUnlock(fLock);
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

class IOMobileFramebufferUserClient : public IOUserClient
{
	OSDeclareDefaultStructors(IOMobileFramebufferUserClient);

	task_t                  fTask;
	IOMobileFramebuffer *   fOwner;
	IOLock *                fLock;
	mach_port_t             fPorts[kFBNotifyTypes];
	mach_vm_address_t       fCallbacks[kFBNotifyTypes];
	io_user_reference_t     fRefcons[kFBNotifyTypes];
	thread_call_t           fVSyncCall;
	uint64_t                fVSyncCount;
	uint64_t                fVSyncTime;             /* when the refresh being waited for is due */
	bool                    fQuietRegistered, fQuietPending;
	bool                    fVSyncRunning;
	bool                    fVSyncThreadRunning;    /* 零松弛高优 (pri=92) VSync 锁相线程活跃标志 */
	bool                    fVSyncStop;             /* 通知 VSync 锁相线程干净退出 */
	bool                    fVSyncRecompute;        /* Wave B1: 亮/暗屏切换时立即打断 0.5Hz 睡眠重算下拍 */
	bool                    fClosed;
	uint64_t                fVSyncJitterSum, fVSyncJitterMax;
	uint32_t                fVSyncJitterSamples;
	uint32_t                fQuietTicks; /* selected quiet deadlines that actually fired */

	static void vsyncFired(thread_call_param_t self, thread_call_param_t unused);
	static void vsyncThreadMain(void * self, wait_result_t result);
	void vsyncLoop(void);
	void sendVSyncLocked(bool armNext);
	void vsync(void);
	void computeNextVSyncLocked(void);
	void armVSync(void);

public:
	virtual bool initWithTask(task_t owningTask, void * securityID, UInt32 type, OSDictionary * properties) APPLE_KEXT_OVERRIDE;
	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
	virtual IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	virtual void free(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn registerNotificationPort(mach_port_t port, UInt32 type, io_user_reference_t refCon) APPLE_KEXT_OVERRIDE;
	virtual IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments * args,
	    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference) APPLE_KEXT_OVERRIDE;
	void notifyPowerStateChanged(void);
	void kickQuietDeadline(void);
};

/* Wave B1: 活跃 VSync 客户端安全登记表（受 gFuxiVSyncClientsLock 保护，绝无悬空指针/UAF） */
#define FUXI_MAX_VSYNC_CLIENTS 16u
static IOLock *gFuxiVSyncClientsLock = nullptr;
static IOMobileFramebufferUserClient *gFuxiVSyncClients[FUXI_MAX_VSYNC_CLIENTS];

static bool
fuxiRegisterVSyncClient(IOMobileFramebufferUserClient *client)
{
	if (gFuxiVSyncClientsLock == nullptr || client == nullptr) {
		return false;
	}
	IOLockLock(gFuxiVSyncClientsLock);
	for (unsigned i = 0; i < FUXI_MAX_VSYNC_CLIENTS; i++) {
		if (gFuxiVSyncClients[i] == client) {
			IOLockUnlock(gFuxiVSyncClientsLock);
			return true;
		}
	}
	for (unsigned i = 0; i < FUXI_MAX_VSYNC_CLIENTS; i++) {
		if (gFuxiVSyncClients[i] == nullptr) {
			gFuxiVSyncClients[i] = client;
			IOLockUnlock(gFuxiVSyncClientsLock);
			return true;
		}
	}
	IOLockUnlock(gFuxiVSyncClientsLock);
	return false;
}

static void
fuxiUnregisterVSyncClient(IOMobileFramebufferUserClient *client)
{
	if (gFuxiVSyncClientsLock == nullptr || client == nullptr) {
		return;
	}
	IOLockLock(gFuxiVSyncClientsLock);
	for (unsigned i = 0; i < FUXI_MAX_VSYNC_CLIENTS; i++) {
		if (gFuxiVSyncClients[i] == client) {
			gFuxiVSyncClients[i] = nullptr;
		}
	}
	IOLockUnlock(gFuxiVSyncClientsLock);
}

static void
fuxiKickAllVSyncClients(bool quietOnly = false)
{
	if (gFuxiVSyncClientsLock == nullptr) {
		return;
	}
	IOMobileFramebufferUserClient *snap[FUXI_MAX_VSYNC_CLIENTS];
	unsigned n = 0;
	IOLockLock(gFuxiVSyncClientsLock);
	for (unsigned i = 0; i < FUXI_MAX_VSYNC_CLIENTS; i++) {
		if (gFuxiVSyncClients[i] != nullptr) {
			gFuxiVSyncClients[i]->retain();
			snap[n++] = gFuxiVSyncClients[i];
		}
	}
	IOLockUnlock(gFuxiVSyncClientsLock);
	for (unsigned i = 0; i < n; i++) {
		if (quietOnly) snap[i]->kickQuietDeadline();
		else snap[i]->notifyPowerStateChanged();
		snap[i]->release();
	}
}

static void
fuxiQuietKickFired(thread_call_param_t, thread_call_param_t)
{
    fuxiKickAllVSyncClients(true);
}

extern "C" int
hakios_wb1_enabled(void)
{
	return gFuxiWb1Enable != 0u ? 1 : 0;
}

extern "C" int
hakios_fb_panel_is_dark(void)
{
	if (gFuxiWb1Enable == 0u || gFuxiFbDarkEnable == 0u) {
		return 0;
	}
	return __atomic_load_n(&gFuxiPanelDark, __ATOMIC_ACQUIRE) != 0u ? 1 : 0;
}

extern "C" void
hakios_fb_panel_wake(const char *reason)
{
	const bool irqOn = ml_get_interrupts_enabled();
	uint32_t prev = __atomic_exchange_n(&gFuxiPanelDark, 0u, __ATOMIC_ACQ_REL);
	const bool hwAsleep = __atomic_load_n(&fuxiPanelHwSleeping, __ATOMIC_ACQUIRE);
	const bool sleepBusy = __atomic_load_n(&fuxiPanelSleepBusy, __ATOMIC_ACQUIRE) != 0u;
	const bool clkGated = __atomic_load_n(&fuxiDispClkGatedAtomic, __ATOMIC_ACQUIRE) != 0u;
	__atomic_store_n(&fuxiPanelSlpinActive, false, __ATOMIC_RELEASE);
	if (hakios_k64_wake_must_lock(gFuxiK64PanelGuardEnable != 0u, prev, hwAsleep, sleepBusy, clkGated)) {
		/* r954-k57 contract (#2977): restore mmcx/mxc/cx/mx BEFORE touching DSI0/DPU */
		if (irqOn && hakios_rpmh_standby_ensure_awake != nullptr) {
			hakios_rpmh_standby_ensure_awake();
		}
		if (irqOn && fuxiPanelLock != nullptr) {
			IOLockLock(fuxiPanelLock);
			if (fuxiPanelSleepCall != nullptr) {
				(void)thread_call_cancel(fuxiPanelSleepCall);
			}
			fuxiPanelWakeHwLocked(reason);
			fuxiLitIdleArmLocked();
			IOLockUnlock(fuxiPanelLock);
		}
		if (irqOn && hakios_fuxi_touch_on_panel_wake != nullptr) {
			hakios_fuxi_touch_on_panel_wake();
		}
		if (irqOn && hakios_fuxi_pcie_wake_now != nullptr) {
			hakios_fuxi_pcie_wake_now();
		}
	}
	if (prev != 0u) {
		fuxiQuietActivity();
		__atomic_add_fetch(&gFuxiPanelWakeCount, 1ull, __ATOMIC_RELAXED);
		if (irqOn) {
			IOLog("MiniIOMobileFramebuffer: panel_dark -> 0 (wake by %s, wakes=%llu)\n",
			    reason != nullptr ? reason : "?", gFuxiPanelWakeCount);
			fuxiKickAllVSyncClients();
			if (hakios_cpufreq_note_frame != nullptr) {
				hakios_cpufreq_note_frame();
			}
		}
	}
}

static void
fuxiSetPanelDark(bool dark, const char *reason)
{
	if (gFuxiWb1Enable == 0u || gFuxiFbDarkEnable == 0u) {
		return;
	}
	if (!dark) {
		hakios_fb_panel_wake(reason);
		return;
	}
	uint32_t prev = __atomic_exchange_n(&gFuxiPanelDark, 1u, __ATOMIC_ACQ_REL);
	if (prev == 0u) {
		uint64_t darks = __atomic_add_fetch(&gFuxiPanelDarkTransitions, 1ull, __ATOMIC_RELAXED);
		const uint32_t mode = hakios_k57_panel_clamp_mode(gFuxiPanelSleepMode);
		IOLog("MiniIOMobileFramebuffer: panel_dark -> 1 (by %s, darks=%llu, vsync=0.5Hz; r954-k57 sleep_mode=%u)\n",
		    reason != nullptr ? reason : "?", darks, mode);
		fuxiKickAllVSyncClients();
		if (mode != HAKIOS_K57_PANEL_SLEEP_OFF && fuxiPanelLock != nullptr &&
		    __atomic_load_n(&fuxiPanel120Active, __ATOMIC_ACQUIRE)) {
			IOLockLock(fuxiPanelLock);
			uint32_t gen = 0u;
			if (fuxiPanelSleepCall != nullptr && !fuxiDpuStopping &&
			    hakios_k57_panel_on_dark_enter(&gFuxiPanelSleepSm, mode, &gen)) {
				uint64_t sleepDelay = 0;
				nanoseconds_to_absolutetime((uint64_t)HAKIOS_K57_PANEL_DARK_DEBOUNCE_MS * NSEC_PER_MSEC, &sleepDelay);
				thread_call_enter1_delayed(fuxiPanelSleepCall, (thread_call_param_t)(uintptr_t)gen,
				    mach_absolute_time() + sleepDelay);
			}
			IOLockUnlock(fuxiPanelLock);
		}
	}
}

OSDefineMetaClassAndStructors(IOMobileFramebufferUserClient, IOUserClient);

bool
IOMobileFramebufferUserClient::initWithTask(task_t owningTask, void * securityID, UInt32 type, OSDictionary * properties)
{
	if (!IOUserClient::initWithTask(owningTask, securityID, type, properties)) {
		return false;
	}
	fTask = owningTask;
	return true;
}

bool
IOMobileFramebufferUserClient::start(IOService * provider)
{
	fOwner = OSDynamicCast(IOMobileFramebuffer, provider);
	if (fOwner == NULL || !IOUserClient::start(provider)) {
		return false;
	}
	fLock = IOLockAlloc();
	fVSyncCall = thread_call_allocate(&IOMobileFramebufferUserClient::vsyncFired, this);
	if (fLock != NULL && fVSyncCall != NULL) {
		fQuietRegistered = fuxiRegisterVSyncClient(this);
		return true;
	}
	return false;
}

IOReturn
IOMobileFramebufferUserClient::clientClose(void)
{
	fuxiUnregisterVSyncClient(this);
	if (fLock != NULL) {
		IOLockLock(fLock);
		fClosed = true;
		fVSyncStop = true;
		fVSyncRunning = false;
		IOLockWakeup(fLock, &fVSyncRunning, false);
		while (fVSyncThreadRunning) {
			IOLockSleep(fLock, &fVSyncThreadRunning, THREAD_UNINT);
		}
		IOLockUnlock(fLock);
	}
	if (fVSyncCall != NULL) {
		thread_call_cancel_wait(fVSyncCall);
	}
	if (!isInactive()) {
		terminate();
	}
	return kIOReturnSuccess;
}

void
IOMobileFramebufferUserClient::free(void)
{
	fuxiUnregisterVSyncClient(this);
	if (fLock != NULL) {
		IOLockLock(fLock);
		fClosed = true;
		fVSyncStop = true;
		fVSyncRunning = false;
		IOLockWakeup(fLock, &fVSyncRunning, false);
		while (fVSyncThreadRunning) {
			IOLockSleep(fLock, &fVSyncThreadRunning, THREAD_UNINT);
		}
		IOLockUnlock(fLock);
	}
	if (fVSyncCall != NULL) {
		thread_call_cancel_wait(fVSyncCall);
		thread_call_free(fVSyncCall);
		fVSyncCall = NULL;
	}
	for (unsigned i = 0; i < kFBNotifyTypes; i++) {
		if (fPorts[i] != NULL) {
			releaseNotificationPort(fPorts[i]);
			fPorts[i] = NULL;
		}
	}
	if (fLock != NULL) {
		IOLockFree(fLock);
		fLock = NULL;
	}
	IOUserClient::free();
}

IOReturn
IOMobileFramebufferUserClient::registerNotificationPort(mach_port_t port, UInt32 type, io_user_reference_t refCon)
{
	mach_port_t old;

	IOLog("MiniIOMobileFramebuffer: notification port for type %u\n", (unsigned) type);
	if (type >= kFBNotifyTypes) {
		return kIOReturnBadArgument;
	}
	IOLockLock(fLock);
	old = fPorts[type];
	fPorts[type] = port;
	if (type == kFBNotifyVSync && port != NULL && fVSyncRunning) {
		IOLockWakeup(fLock, &fVSyncRunning, false);
	}
	IOLockUnlock(fLock);
	if (old != NULL) {
		releaseNotificationPort(old);
	}
	return kIOReturnSuccess;
}

void
IOMobileFramebufferUserClient::vsyncFired(thread_call_param_t self, thread_call_param_t unused)
{
	((IOMobileFramebufferUserClient *) self)->vsync();
}

/* With the lock held: 统一计算下一拍零抖动硬件锁相 VSync 目标时刻 */
void
IOMobileFramebufferUserClient::computeNextVSyncLocked(void)
{
	uint64_t period, now = mach_absolute_time();

	fQuietPending = false;
	/* Wave B1: 暗屏态降至 0.5 Hz (2000ms) 保活 VSync，消除 backboardd 120Hz/461 wakes/s 唤醒风暴 */
	if (hakios_fb_panel_is_dark() != 0) {
		nanoseconds_to_absolutetime(2ULL * NSEC_PER_SEC, &period);
		fVSyncTime = now + period;
		return;
	}

	uint64_t next = fOwner != NULL ? fOwner->nextBeamVSync(now, fVSyncTime) : 0;
	if (next != 0) {
        /* Keep the beam phase. No hardware, queue, fence or frequency vote changes. */
        if (gQuiet60 == 1u && fQuietRegistered && fVSyncThreadRunning &&
            refreshHz() == 120u && fuxiQuietDue(now)) {
            nanoseconds_to_absolutetime(NSEC_PER_SEC / 120u, &period);
            next += period;
            fQuietPending = true;
        }
        fVSyncTime = next;
		return;
	}
	/* one refresh after the last, not after whenever we got round to this: the rate does not drift */
	nanoseconds_to_absolutetime(NSEC_PER_SEC / refreshHz(), &period);
	fVSyncTime += period;
	if (fVSyncTime <= now || fVSyncTime > now + 2 * period) {
		fVSyncTime = now + period;
	}
}

/* Deferred from input/present: never take an I/O lock at the producer.
 * Only shorten a pending quiet tick; don't postpone one already close to delivery. */
void
IOMobileFramebufferUserClient::kickQuietDeadline(void)
{
    IOLockLock(fLock);
    if (!fClosed && fVSyncRunning && fVSyncThreadRunning && fQuietPending &&
        !hakios_fb_panel_is_dark() && !fuxiQuietDue(mach_absolute_time())) {
        uint64_t old = fVSyncTime;
        fVSyncTime = 0;
        computeNextVSyncLocked();
        if (old < fVSyncTime) fVSyncTime = old;
        fVSyncRecompute = true;
        IOLockWakeup(fLock, &fVSyncRunning, false);
    }
    IOLockUnlock(fLock);
}

void
IOMobileFramebufferUserClient::notifyPowerStateChanged(void)
{
	if (fLock == NULL) {
		return;
	}
	IOLockLock(fLock);
	if (!fClosed && fVSyncRunning) {
		fVSyncRecompute = true;
		/* Power transitions cancel the pending deadline. It was not a delivered beam tick. */
		fVSyncTime = 0;
		computeNextVSyncLocked();
		if (fVSyncThreadRunning) {
			IOLockWakeup(fLock, &fVSyncRunning, false);
		} else if (fVSyncCall != NULL) {
			thread_call_enter_delayed(fVSyncCall, fVSyncTime);
		}
	}
	IOLockUnlock(fLock);
}

/* With the lock held. */
void
IOMobileFramebufferUserClient::armVSync(void)
{
	computeNextVSyncLocked();
	if (fVSyncThreadRunning) {
		IOLockWakeup(fLock, &fVSyncRunning, false);
		return;
	}
	thread_call_enter_delayed(fVSyncCall, fVSyncTime);
}

/* With the lock held: 发送一拍 VSync 异步通知并规划下一拍 */
void
IOMobileFramebufferUserClient::sendVSyncLocked(bool armNext)
{
	OSAsyncReference64 ref;
	io_user_reference_t args[6];
	uint64_t now = fVSyncTime;

	if (fClosed || fCallbacks[kFBNotifyVSync] == 0 || fPorts[kFBNotifyVSync] == NULL) {
		fVSyncRunning = false;
		return;
	}
	fVSyncCount++;
	setAsyncReference64(ref, fPorts[kFBNotifyVSync], fCallbacks[kFBNotifyVSync], fRefcons[kFBNotifyVSync], fTask);
	args[0] = (uint32_t) now;
	args[1] = now >> 32;
	args[2] = (uint32_t) now;
	args[3] = now >> 32;
	args[4] = (uint32_t) fVSyncCount;
	args[5] = fVSyncCount >> 32;
	if (armNext) {
		armVSync();
	} else {
		computeNextVSyncLocked();
	}
	/*
	 * sent with the lock held: registerNotificationPort() swaps the port under this lock and
	 * only then lets go of the old one, so the port in `ref` cannot be released while it is sent to
	 * (the send does not wait: a full queue drops the message)
	 */
	IOReturn sent = sendAsyncResult64WithOptions(ref, kIOReturnSuccess, args, 6, kIOUserNotifyOptionCanDrop);
	if (gTouchLat) {
		/* "tl: y COUNT due US at US SENT": the refresh told to the window server, when it was due, when it went, and
		 * whether it went (0) or was dropped on a full queue -- for the window server's idle gaps (tools/frames.py) */
		hakios_tl("tl: y %llu due %llu at %llu %#x\n", fVSyncCount, micros(now), micros(mach_absolute_time()), sent);
	}
}

void
IOMobileFramebufferUserClient::vsyncThreadMain(void * self, wait_result_t result __unused)
{
	((IOMobileFramebufferUserClient *) self)->vsyncLoop();
}

/* 实时级 (pri=92) 专用 VSync 锁相线程：采用 XNU 原生 TIMEOUT_URGENCY_SYS_CRITICAL | TIMEOUT_URGENCY_LEEWAY (leeway=0)
 * 硬件精准截止睡眠，零忙等零额外功耗彻底绕开 clock_delay_until() 的 1ms SYS_NORMAL Timer Coalescing 对齐抖动；
 * 停发期 IOLockSleep 0 CPU 空耗，每 600 拍 (~5s) 输出唤醒抖动统计供真机实证。 */
void
IOMobileFramebufferUserClient::vsyncLoop(void)
{
	IOLockLock(fLock);
	for (;;) {
		while (!fVSyncStop && !fClosed &&
		       (!fVSyncRunning || fCallbacks[kFBNotifyVSync] == 0 || fPorts[kFBNotifyVSync] == NULL)) {
			IOLockSleep(fLock, &fVSyncRunning, THREAD_UNINT);
		}
		if (fVSyncStop || fClosed) {
			break;
		}
		fVSyncRecompute = false;
		const bool darkNow = (hakios_fb_panel_is_dark() != 0);
		const uint64_t due = fVSyncTime;
		const uint32_t urgency = darkNow ? TIMEOUT_URGENCY_SYS_BACKGROUND :
		    (TIMEOUT_URGENCY_SYS_CRITICAL | TIMEOUT_URGENCY_LEEWAY);
		while (!fVSyncStop && !fClosed && fVSyncRunning && !fVSyncRecompute && mach_absolute_time() < due) {
			if (assert_wait_deadline_with_leeway((event_t)&fVSyncRunning, THREAD_UNINT,
			    urgency, due, 0) == THREAD_WAITING) {
				IOLockUnlock(fLock);
				(void) thread_block(THREAD_CONTINUE_NULL);
				IOLockLock(fLock);
			}
		}
		if (fVSyncStop || fClosed) {
			break;
		}
		if (fVSyncRecompute) {
			continue;
		}
		if (!fVSyncRunning || fCallbacks[kFBNotifyVSync] == 0 || fPorts[kFBNotifyVSync] == NULL) {
			continue;
		}
		const uint64_t woke = mach_absolute_time();
		const uint64_t jitter = woke > due ? (woke - due) : 0;
		fVSyncJitterSum += jitter;
		if (jitter > fVSyncJitterMax) {
			fVSyncJitterMax = jitter;
		}
		if (gQuiet60 == 1u && fQuietPending) ++fQuietTicks;
		if (++fVSyncJitterSamples >= 600u) {
			if (gFrameMeter == 1u) {
				__atomic_fetch_add(&gMeterVSync, (uint64_t)fVSyncJitterSamples, __ATOMIC_RELAXED);
				__atomic_fetch_add(&gMeterQuiet, (uint64_t)fQuietTicks, __ATOMIC_RELAXED);
			}
			uint64_t avgNs = 0, maxNs = 0;
			absolutetime_to_nanoseconds(fVSyncJitterSum / fVSyncJitterSamples, &avgNs);
			absolutetime_to_nanoseconds(fVSyncJitterMax, &maxNs);
			if (gQuiet60 == 1u) {
				IOLog("fuxi-q60: quiet_ticks=%u total_ticks=%u\n", fQuietTicks, fVSyncJitterSamples);
				fQuietTicks = 0;
			}
			IOLog("MiniIOMobileFramebuffer: vsync: %u ticks, avg_jitter=%llu us, max_jitter=%llu us\n",
			    fVSyncJitterSamples, avgNs / NSEC_PER_USEC, maxNs / NSEC_PER_USEC);
			fVSyncJitterSum = fVSyncJitterMax = 0;
			fVSyncJitterSamples = 0;
		}
		sendVSyncLocked(false);
	}
	fVSyncThreadRunning = false;
	IOLockWakeup(fLock, &fVSyncThreadRunning, false);
	IOLockUnlock(fLock);
	release();
}

/*
 * One refresh: tell the client, which gets three 64-bit numbers as six 32-bit halves --
 * the time of this refresh, the same again (the time it was presented), and a counter.
 */
void
IOMobileFramebufferUserClient::vsync(void)
{
	IOLockLock(fLock);
	if (!fVSyncThreadRunning) {
		sendVSyncLocked(true);
	}
	IOLockUnlock(fLock);
}

IOReturn
IOMobileFramebufferUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments * args,
    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference)
{
	const uint64_t * in = args->scalarInput;
	uint64_t * out = args->scalarOutput;
	MiniIOSurface * s;

	if (selector < 128 && gFBCalls[selector] < gFBTrace) {
		char procname[32] = "?";

		gFBCalls[selector]++;
		proc_selfname(procname, sizeof(procname));
		IOLog("MiniIOMobileFramebuffer: %s[%d] selector %u (scalars %u in [0x%llx 0x%llx 0x%llx 0x%llx], %u out; "
		    "structure %u in, %u out)\n", procname, proc_selfpid(), selector, args->scalarInputCount,
		    args->scalarInputCount > 0 ? in[0] : 0, args->scalarInputCount > 1 ? in[1] : 0,
		    args->scalarInputCount > 2 ? in[2] : 0, args->scalarInputCount > 3 ? in[3] : 0, args->scalarOutputCount,
		    args->structureInputSize, args->structureOutputSize);
	}

	switch (selector) {
	case kFBMethodGetDisplaySize:                   /* out: width, height */
		if (args->scalarOutputCount < 2) {
			return kIOReturnBadArgument;
		}
		out[0] = fOwner->fWidth;
		out[1] = fOwner->fHeight;
		args->scalarOutputCount = 2;
		return kIOReturnSuccess;

	case kFBMethodGetID:
		if (args->scalarOutputCount < 1) {
			return kIOReturnBadArgument;
		}
		out[0] = 1;
		args->scalarOutputCount = 1;
		return kIOReturnSuccess;

	case kFBMethodGetDotPitch:                      /* out: pixels per inch */
		if (args->scalarOutputCount < 1) {
			return kIOReturnBadArgument;
		}
		out[0] = kFBDotsPerInch * fOwner->fWidth / kFBDefaultWidth;
		args->scalarOutputCount = 1;
		return kIOReturnSuccess;

	case kFBMethodGetLayerDefaultSurface:           /* in: size wanted (or 0, 0); out: a send right for the surface */
		if (args->scalarOutputCount < 1) {
			return kIOReturnBadArgument;
		}
		s = fOwner->defaultSurface();
		if (s == NULL) {
			return kIOReturnNoMemory;
		}
		out[0] = MiniIOSurfaceMakeSendRight(fTask, s);
		args->scalarOutputCount = 1;
		return out[0] != 0 ? kIOReturnSuccess : kIOReturnNoMemory;

	case kFBMethodSwapBegin:                        /* out: the number of the new swap */
		if (args->scalarOutputCount < 1) {
			return kIOReturnBadArgument;
		}
		{
			/* CoreAnimation 起手准备绘制新帧时（距上次通知 >=40ms）即前置触发 CPUFreq，消除静止唤醒首帧升频延迟 */
			static uint64_t gSwapBeginLastNote = 0;
			uint64_t now = mach_absolute_time(), minGap = 0;
			nanoseconds_to_absolutetime(40ULL * NSEC_PER_MSEC, &minGap);
			uint64_t prev = __atomic_load_n(&gSwapBeginLastNote, __ATOMIC_RELAXED);
			if (prev == 0 || now - prev >= minGap) {
				__atomic_store_n(&gSwapBeginLastNote, now, __ATOMIC_RELAXED);
				if (hakios_cpufreq_note_frame != nullptr) {
					hakios_cpufreq_note_frame();
				}
			}
		}
		out[0] = OSIncrementAtomic(&fOwner->fSwapID) + 1;
		args->scalarOutputCount = 1;
		return kIOReturnSuccess;

	case kFBMethodSwapEnd:
		if (args->structureInput == NULL || args->structureInputSize < SWAP_SIZE) {
			IOLog("MiniIOMobileFramebuffer: swap request of %u bytes, expected %u\n", args->structureInputSize, SWAP_SIZE);
			return kIOReturnBadArgument;
		}
		fOwner->present((const uint8_t *) args->structureInput);
		return kIOReturnSuccess;

	case kFBMethodSwapWait:                         /* a swap is on the screen as soon as it is made */
		if (gTouchLat) {
			hakios_tl("tl: w %llu %#llx %#llx at %llu\n", args->scalarInputCount > 0 ? in[0] : 0,
			    args->scalarInputCount > 1 ? in[1] : 0, args->scalarInputCount > 2 ? in[2] : 0, micros(mach_absolute_time()));
		}
		return kIOReturnSuccess;
	case kFBMethodRequestPowerChange:
		if (args->scalarInputCount >= 1) {
			fuxiSetPanelDark(in[0] == 0, "kFBMethodRequestPowerChange");
		}
		return kIOReturnSuccess;

	case kFBMethodSwapSignal:
	case kFBMethodSwapCancel:
	case kFBMethodSwapCancelAll:
	case kFBMethodChangeFrameInfo:
		return kIOReturnSuccess;

	case kFBMethodNotifications:                    /* in: callback (0 = off), its argument, type, 0 */
		if (args->scalarInputCount < 3 || in[2] >= kFBNotifyTypes) {
			return kIOReturnBadArgument;
		}
		IOLockLock(fLock);
		fCallbacks[in[2]] = in[0];
		fRefcons[in[2]] = in[1];
		if (in[2] == kFBNotifyVSync) {
			if (in[0] != 0 && !fClosed) {
				bool needSpawn = !fVSyncThreadRunning && !fVSyncStop;
				if (needSpawn) {
					fVSyncThreadRunning = true;
					retain();
				}
				if (!fVSyncRunning) {
					fVSyncRunning = true;
					computeNextVSyncLocked();
				}
				IOLockUnlock(fLock);
				if (needSpawn) {
					thread_t vt = NULL;
					if (panel_thread_start(&IOMobileFramebufferUserClient::vsyncThreadMain, this, &vt) == KERN_SUCCESS) {
						thread_set_thread_name(vt, "panel vsync pll");
						thread_deallocate(vt);
					} else {
						IOLockLock(fLock);
						fVSyncThreadRunning = false;
						IOLockWakeup(fLock, &fVSyncThreadRunning, false);
						if (fVSyncRunning && !fClosed) {
							armVSync();
						}
						IOLockUnlock(fLock);
						release();
					}
				} else {
					IOLockLock(fLock);
					IOLockWakeup(fLock, &fVSyncRunning, false);
					IOLockUnlock(fLock);
				}
				return kIOReturnSuccess;
			} else if (in[0] == 0) {
				fVSyncRunning = false;
				IOLockWakeup(fLock, &fVSyncRunning, false);
			}
		}
		IOLockUnlock(fLock);
		return kIOReturnSuccess;

	case kFBMethodSupportedFrameInfo:               /* in: type; out: how many, and their tags: none */
		if (args->scalarOutputCount >= 1) {
			out[0] = 0;
			args->scalarOutputCount = 1;
		}
		if (args->structureOutput != NULL) {
			bzero(args->structureOutput, args->structureOutputSize);
		}
		return kIOReturnSuccess;

	case kFBMethodGetBlock:                         /* in: which block; out: its bytes */
		if (args->structureOutput == NULL) {
			return kIOReturnBadArgument;
		}
		bzero(args->structureOutput, args->structureOutputSize);
		if (args->scalarInputCount >= 1 && in[0] == 0x40 && args->structureOutputSize >= 12) {
			/* the current mode: its colour and timing identifiers */
			uint32_t ids[2] = { kFBColorID, kFBTimingID };

			memcpy((uint8_t *) args->structureOutput + 4, ids, sizeof(ids));
		}
		return kIOReturnSuccess;

	case kFBMethodGetCurrentAbsoluteTime:
		if (args->scalarOutputCount < 1) {
			return kIOReturnBadArgument;
		}
		out[0] = mach_absolute_time();
		args->scalarOutputCount = 1;
		return kIOReturnSuccess;

	default:
		break;
	}

	if (selector < 128 && !(gFBLogged[selector / 64] & (1ULL << (selector % 64)))) {
		gFBLogged[selector / 64] |= 1ULL << (selector % 64);
		IOLog("MiniIOMobileFramebuffer: selector %u not implemented (scalars %u in [0x%llx 0x%llx 0x%llx], %u out; "
		    "structure %u in, %u out)\n", selector, args->scalarInputCount, args->scalarInputCount > 0 ? in[0] : 0,
		    args->scalarInputCount > 1 ? in[1] : 0, args->scalarInputCount > 2 ? in[2] : 0, args->scalarOutputCount,
		    args->structureInputSize, args->structureOutputSize);
	}
	/* a request that only sets something is accepted; one that wants an answer gets zeros */
	if (args->scalarOutputCount != 0) {
		bzero(out, args->scalarOutputCount * sizeof(out[0]));
	}
	if (args->structureOutput != NULL && args->structureOutputSize != 0) {
		bzero(args->structureOutput, args->structureOutputSize);
	}
	return kIOReturnSuccess;
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

/*
 * IOMobileFramebuffer.framework counts the displays it should wait for by looking for
 * children of /arm-io in the device tree whose device_type is "display-subsystem".
 */
static void
publishDisplayNode(void)
{
	IORegistryEntry * armio = IORegistryEntry::fromPath("/arm-io", gIODTPlane);
	IORegistryEntry * node;
	OSDictionary * props;
	OSData * data;

	if (armio == NULL) {
		IOLog("MiniIOMobileFramebuffer: no /arm-io in the device tree\n");
		return;
	}
	node = OSTypeAlloc(IORegistryEntry);
	props = OSDictionary::withCapacity(4);
	if (node != NULL && props != NULL) {
		data = OSData::withBytes("display-subsystem", sizeof("display-subsystem"));
		props->setObject("device_type", data);
		OSSafeReleaseNULL(data);
		data = OSData::withBytes("redwood,framebuffer", sizeof("redwood,framebuffer"));
		props->setObject("compatible", data);
		OSSafeReleaseNULL(data);
		data = OSData::withBytes("disp0", sizeof("disp0"));
		props->setObject("name", data);
		OSSafeReleaseNULL(data);
		if (node->init(props)) {
			node->setName("disp0");
			node->attachToParent(armio, gIODTPlane);
		}
	}
	OSSafeReleaseNULL(props);
	OSSafeReleaseNULL(node);
	armio->release();
}

/*
 * The graphics accelerator. There is none, but CoreAnimation waits half a minute for a
 * service of this class to appear before it looks for a GPU at all (once per process). An
 * accelerator without the properties that name its Metal and OpenGL ES drivers is passed
 * over by both, which leaves CoreAnimation with its software renderer, as before.
 */
class IOAcceleratorES : public IOService
{
	OSDeclareDefaultStructors(IOAcceleratorES);
};

OSDefineMetaClassAndStructors(IOAcceleratorES, IOService);

static void
publishAccelerator(IOService * provider)
{
	IOAcceleratorES * accelerator = OSTypeAlloc(IOAcceleratorES);

	if (accelerator != NULL && accelerator->init() && accelerator->attach(provider)) {
		uint32_t metal = 0;

		accelerator->setName("sgx");
		/*
		 * Boot-arg metal=1: say where Metal's device is (docs/metal-plan.md, step 1). Metal reads these two
		 * properties, opens /System/Library/Extensions/<name>.bundle and takes the class (userland/src/HakiosMetal.m).
		 * Never by default: with them a program that asks for Metal gets a device, and CoreAnimation would choose
		 * Metal for the screen; until that device can draw, a screen drawn without it is the working one.
		 */
		if (PE_parse_boot_argn("metal", &metal, sizeof(metal)) && metal != 0) {
			accelerator->setProperty("MetalPluginName", "HakiosMetal");
			accelerator->setProperty("MetalPluginClassName", "HakiosMetalDevice");
			IOLog("MiniIOMobileFramebuffer: metal=1: the accelerator names HakiosMetal as its Metal plug-in\n");
		}
		accelerator->registerService();
	}
	OSSafeReleaseNULL(accelerator);
}

/*
 * A picture from inside the kernel (the GPU driver's first ones): rows of 32-bit pixels, put at
 * the top left corner of the panel as they are and cut to its size.
 */
extern "C" void
MiniIOMobileFramebufferShow(const uint8_t * pixels, uint32_t width, uint32_t height, uint32_t rowBytes)
{
	uint32_t columns = width < vinfo.v_width ? width : (uint32_t) vinfo.v_width;
	uint32_t rows = height < vinfo.v_height ? height : (uint32_t) vinfo.v_height;

	if (vinfo.v_baseaddr == 0 || vinfo.v_depth != 32) {
		return;
	}
	for (uint32_t y = 0; y < rows; y++) {
		memcpy((void *) (vinfo.v_baseaddr + (size_t) y * vinfo.v_rowbytes), pixels + (size_t) y * rowBytes,
		    (size_t) columns * 4);
	}
}

void
MiniIOMobileFramebufferStart(IOService * provider)
{
	if (gFuxiVSyncClientsLock == nullptr) {
		gFuxiVSyncClientsLock = IOLockAlloc();
	}
	if (gQuiet60 == 1u && gFuxiVSyncClientsLock && !gQuietKick) {
        nanoseconds_to_absolutetime(2ULL * NSEC_PER_SEC, &gQuietGrace);
        __atomic_store_n(&gQuietLast, mach_absolute_time(), __ATOMIC_RELAXED);
        __atomic_store_n(&gQuietKick, thread_call_allocate(fuxiQuietKickFired, nullptr), __ATOMIC_RELEASE);
    }
    IOMobileFramebuffer * fb = OSTypeAlloc(IOMobileFramebuffer);

	if (fb == NULL || !fb->init() || !fb->attach(provider)) {
		OSSafeReleaseNULL(fb);
		return;
	}
	if (fb->start(provider)) {
		publishDisplayNode();
		publishAccelerator(provider);
	} else {
		fb->detach(provider);
	}
	fb->release();
}

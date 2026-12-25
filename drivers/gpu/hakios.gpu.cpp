/*
 * HakiosGPU: the phone's Adreno for programs to draw with.
 *
 * drivers/gpu/hakios.adreno.c wakes the GPU and, with boot-arg adreno_keep=1, keeps it on and
 * starts this service. A program that opens it speaks the interface of Linux's msm DRM driver,
 * the one Mesa's freedreno knows: every request of that interface is a call of the user client
 * with the request's number as the selector and the request's structure passed in and back
 * (userland: tools/mesa/hakios-drm, which stands in for libdrm inside Mesa). What Linux does
 * with mmap() on the device is the client memory of the type that is the buffer's handle.
 *
 * What there is of the interface is what freedreno uses to draw: parameters, buffers (made,
 * told their address in the GPU's address space, mapped, given back), submission of command
 * buffers, and waiting for one to be done. A buffer is wired kernel memory entered into the 3D
 * core's SMMU context; it is zero when made, and write-combined: what the program writes goes to
 * memory, where the GPU reads it, and not into this processor's cache (as Linux maps them for
 * freedreno; boot-arg gpu_cached=1 makes them ordinary memory, pushed out of the cache whenever
 * the GPU is given something to do: see submit()).
 *
 * One request is not Linux's: a buffer that is the memory of an IOSurface (surfaceBuffer()), for
 * drawing into what the display shows and for reading pictures where other programs have drawn
 * them. Linux hands such memory around as file descriptors; here it has a name already. That
 * memory is ordinary, cached memory, which everybody else reads and writes as such.
 *
 * Not here yet: interrupts (waiting is asking again five times a millisecond), more than one
 * program's worth of care (every client's buffers are in the one address space; a client that
 * goes takes its own away), recovery of a GPU that has stopped answering (it is reported, see
 * hakios_gpu_report(), and stays stopped), fences and buffers as file descriptors.
 */

#include <IOKit/IOLib.h>

static volatile thread_t gGPUReportLockOwner;
#include <IOKit/IOLocks.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOMultiMemoryDescriptor.h>
#include <IOKit/IOSubMemoryDescriptor.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include "hakios_r912_k43_tdp.h"
#include "hakios_r946_k54_deep_power.h"
#include "hakios_r947_k55_fusion.h"
#include "hakios_r915_k44b_gpudeny.h"
#include "hakios_r925_island_k40_k44b.h"
#include "hakios_r916_k45_bopool.h"
#include "hakios_r955_k60_mem_reclaim.h"
extern "C" unsigned int vm_page_free_count;
extern "C" unsigned int vm_page_speculative_count;
extern "C" bool hakios_fuxi_panel_is_sleeping(void) __attribute__((weak));
extern "C" uint64_t MiniIOSurfaceReclaimIdle(uint64_t nowAbs, uint64_t ttlTicks, uint64_t maxBigBytes, uint64_t maxSmallBytes) __attribute__((weak));
extern "C" uint64_t MiniIOSurfaceKeptBytes(void) __attribute__((weak));
static TUNABLE(uint32_t, gGPUR955K60, "hakios_r955_k60", 1);
static TUNABLE(uint32_t, gGPUR955K60Gpu, "hakios_r955_k60_gpu", 1);
static uint64_t gGPUR955K60GpuReclaimedBytes;
static uint64_t gGPUR955K60SurfReclaimedBytes;
static uint64_t gGPUR955K60Sweeps;
static uint64_t gGPUR955K60DarkSweeps;
extern "C" kern_return_t kernel_thread_start_priority(thread_continue_t continuation, void * parameter, integer_t priority,
    thread_t * new_thread);
#include <mach/mach_time.h>
#include <mach/vm_param.h>
extern "C" void flush_dcache64(addr64_t addr, unsigned count, int phys);
#include <sys/systm.h>

#include "MiniIOSurface.h"
#include "fuxi_r795_hdr_perf.h"

static fuxi_r795_surf_pin_table_t gGPUSurfPins;

extern "C" uint32_t
hakios_gpu_surf_iova_pins(const void * backing)
{
	return fuxi_r795_surf_pin_count(&gGPUSurfPins, backing);
}

extern "C" void hakios_tl(const char * format, ...) __printflike(1, 2);

extern "C" {
/* drivers/gpu/hakios.adreno.c ("the GPU kept on"; declared in bsd/sys/hakios.input.h, which is not seen from here) */
bool hakios_gpu_ready(void);
bool hakios_gpu_parameter(uint32_t which, uint64_t * value);
uint64_t hakios_gpu_address(uint64_t size);
void hakios_gpu_address_free(uint64_t address, uint64_t size);
bool hakios_gpu_map(uint64_t address, uint64_t phys, bool read_only);
bool hakios_gpu_map_coherent(uint64_t address, uint64_t phys, bool read_only) __attribute__((weak));
bool hakios_gpu_is_coherent(void) __attribute__((weak));
bool hakios_gpu_poll_smmu_fault(void) __attribute__((weak));
void hakios_gpu_map_tail_guard(uint64_t address, uint64_t size, bool writable_sink);
void hakios_gpu_mapped(void);
void hakios_gpu_unmap(uint64_t address, uint64_t size);
bool hakios_gpu_map_range(uint64_t address, uint64_t phys, uint64_t len, bool read_only, bool coherent) __attribute__((weak));
void hakios_gpu_unmap_notlb(uint64_t address, uint64_t size) __attribute__((weak));
void hakios_gpu_tlb_flush(void) __attribute__((weak));
void hakios_gpu_to_memory(void * start, uint64_t size);
uint32_t hakios_gpu_submit(const uint64_t * addresses, const uint32_t * words, uint32_t count);
extern uint32_t gpu_log;
bool hakios_gpu_done(uint32_t fence);
void hakios_launch_wf_note_gpu(int pid) __attribute__((weak));
extern boolean_t task_is_gpu_denied(task_t task);
bool hakios_cpufreq_touch_recent_ms(uint32_t window_ms) __attribute__((weak));
extern "C" void hakios_k46_bg_enter_pid(int pid) __attribute__((weak));
extern "C" void hakios_k46_bg_thaw_pid(int pid) __attribute__((weak));
extern "C" void hakios_k50_bg_fast_thaw_if_tracked(int pid) __attribute__((weak));
extern "C" int proc_get_effective_task_policy(task_t task, int flavor);
#ifndef TASK_POLICY_DARWIN_BG
#define TASK_POLICY_DARWIN_BG 0x21
#endif
uint32_t hakios_gpu_last(void);
void hakios_gpu_worked(uint64_t * microseconds, uint32_t * submissions, uint32_t by[7]);
void hakios_gpu_report(const char * why);
void hakios_gpu_stop(void);

void HakiosGPUStart(void);
void HakiosGPUQuiesceBegin(void);
void HakiosGPUStop(void);
void MiniIOMobileFramebufferShow(const uint8_t * pixels, uint32_t width, uint32_t height, uint32_t rowBytes);
}

/* Linux's include/uapi/drm/msm_drm.h and drm.h: the requests' numbers and structures. */
enum {
	kDrmGemClose            = 0x09,
	kMsmGetParam            = 0x40,
	kMsmSetParam            = 0x41,
	kMsmGemNew              = 0x42,
	kMsmGemInfo             = 0x43,
	kMsmGemCpuPrep          = 0x44,
	kMsmGemCpuFini          = 0x45,
	kMsmGemSubmit           = 0x46,
	kMsmWaitFence           = 0x47,
	kMsmGemMadvise          = 0x48,
	kMsmSubmitQueueNew      = 0x4a,
	kMsmSubmitQueueClose    = 0x4b,
	kMsmSubmitQueueQuery    = 0x4c,
	kHakiosUserMemory      = 0x7d,         /* ours: pages of the caller's own as a buffer (Linux's userptr) */
	kHakiosSurface         = 0x7e,         /* ours: an IOSurface's memory as a buffer */
	kHakiosShow            = 0x7f,         /* ours: pixels of the caller's onto the panel, to see a test's result */
};

struct msm_timespec {
	int64_t seconds, nanoseconds;           /* of the clock that goes on while the machine sleeps */
};
struct msm_param {
	uint32_t pipe, param;
	uint64_t value;
	uint32_t len, pad;
};
struct msm_gem_new {
	uint64_t size;
	uint32_t flags, handle;
};
struct msm_gem_info {
	uint32_t handle, info;
	uint64_t value;
	uint32_t len, pad;
};
struct msm_gem_cpu_prep {
	uint32_t handle, op;
	struct msm_timespec timeout;
};
struct msm_gem_submit_cmd {
	uint32_t type, submit_idx, submit_offset, size, pad, nr_relocs;
	uint64_t relocs;
};
struct msm_gem_submit_bo {
	uint32_t flags, handle;
	uint64_t presumed;
};
struct msm_gem_submit {
	uint32_t flags, fence, nr_bos, nr_cmds;
	uint64_t bos, cmds;
	int32_t fence_fd;
	uint32_t queueid;
	uint64_t in_syncobjs, out_syncobjs;
	uint32_t nr_in_syncobjs, nr_out_syncobjs, syncobj_stride, pad;
};
struct msm_wait_fence {
	uint32_t fence, flags;
	struct msm_timespec timeout;
	uint32_t queueid;
};
struct msm_gem_madvise {
	uint32_t handle, madv, retained;
};
struct msm_submitqueue {
	uint32_t flags, prio, id;
};
struct msm_submitqueue_query {
	uint64_t data;
	uint32_t id, param, len, pad;
};
struct drm_gem_close {
	uint32_t handle, pad;
};
struct hakios_user_memory {
	uint64_t address, size;                 /* in the caller, in whole pages */
	uint32_t handle;                        /* back: the buffer */
	uint32_t flags;
};
struct hakios_surface {
	uint32_t surface;                       /* the IOSurface's ID */
	uint32_t handle;                        /* kHakiosDescribe: no buffer is wanted; else, back: the buffer, */
	uint64_t size;                          /* how big it is, */
	uint32_t offset, rowBytes;              /* where the pixels start in it and how long a row of them is, */
	uint32_t width, height, pixelFormat, planes;    /* and what they are */
};
struct hakios_show {
	uint64_t pixels;
	uint32_t width, height, rowBytes, pad;
};

#define kHakiosDescribe        0xffffffffu
#define kHakiosDirectSlotBase  0xf0000000u      /* AdrenoZero-Direct 保留 ID: 0..3 直映 DPU 物理显存槽 */
#define kHakiosDirectLeaseId   0xf0000010u      /* AdrenoZero-Direct 跨进程槽租约请求 ID */

#define MSM_INFO_GET_OFFSET     0
#define MSM_INFO_GET_IOVA       1
#define MSM_INFO_SET_NAME       2
#define MSM_INFO_GET_FLAGS      5
#define MSM_BO_GPU_READONLY     0x00000002
#define MSM_PREP_NOSYNC         0x04
#define MSM_SUBMIT_BO_READ      0x0001
#define MSM_SUBMIT_BO_WRITE     0x0002
#define MSM_SUBMIT_CMD_BUF      1
#define MSM_SUBMIT_FENCE_FD_OUT 0x20000000

#define GPU_BUFFERS             16384           /* r796: 16K handles防大型3D游戏(王者/光遇)长局撞句柄天花板返-12闪退 */
#define GPU_BUFFER_MAX          (256u << 20)
#define GPU_SUBMIT_CMDS         128
#define GPU_SUBMIT_BOS          8192
#define GPU_PATIENCE_MS         5000            /* for a buffer or a submission that somebody waits for without a limit */
#define GPU_ASK_AGAIN_US        50              /* 兼容模式基准步长（boot-arg gpu_wait_max_us=50 可一键恢复原 25/50us 行为） */
#define GPU_WAIT_MAX_US_DEFAULT 400             /* 渐进退避封顶步长 (50->100->200->400us)，砍掉 80% 硬件定时器中断风暴，均尾延迟 <0.2ms */
#define GPU_PUSH_AGAIN_MS       4               /* 全部 IOSurface 统一保持 4ms 保底刷新周期（<120Hz 8.33ms 帧期），彻底杜绝抖音大视频/UI 表面及字形表面读到脏缓存发闪 */
#define GPU_CLIENT_PUSH_AGAIN_MS 4              /* 可写 client userptr 4ms 冷却期（对齐 GPU_PUSH_AGAIN_MS，<120Hz 帧期一半）：跨帧 100% 必刷严守抖音 0 发闪，彻底消除同帧内多笔 sub-submit 反复重刷 15MB */

static IOLock * gGPULock;                       /* around everything that is the GPU's (hakios_gpu_...) */
static bool gGPUReported;
static bool gGPUCached;                         /* boot-arg gpu_cached=1 */
static uint32_t gGPUWaitMaxUs = GPU_WAIT_MAX_US_DEFAULT; /* boot-arg gpu_wait_max_us=[50..1000] */

/* What the last seconds' submissions were and cost here, for the log. */
static struct {
	uint64_t since, flushing, waiting, taking;      /* times of the processor's clock */
	uint64_t flushed;                       /* bytes sent out of the cache */
	uint64_t flushed_surf, flushed_client, flushed_skipped; /* 分类统计 IOSurface / userptr 实刷与智能跳过字节数 */
	uint32_t submissions, commands, buffers, surfaces, waits, over;
	uint32_t made, given_again;             /* buffers of their own made for programs, and of those kept ones given again */
	uint64_t making;                        /* ... and the time it took to make the others */
	uint32_t surf_iova_hit, surf_iova_miss, surf_iova_evict, app_paced, comp_yield;
	uint32_t comp_subs, app_subs; /* r820: 拆分合成器(backboardd)与前台App(smoba等)真实提交数 */
} gGPUStat;

/* r819-fastlane: backboardd 合成器优先入环快车道（锁外让路 + VSync 前 2.1ms 窗口防 App 第 N+1 帧插队） */
static volatile uint32_t gCompositorWaiting;
static volatile uint32_t gCompositorLastFence;
static volatile uint64_t gCompositorLastSubmitAbs;

/*
 * 无锁等待 Adreno 740 硬件内存 fence 完成：
 * - hakios_gpu_done(fence) 为纯原子内存读，彻底剥离出全局 gGPULock，消除 3,200+ submit/5s 与 530 waits/5s 间的全局锁互卡；
 * - S03 渐进退避短睡（因 fuxi cpu_idle_latency=0，每次 delay_for_interval 均走完整时钟中断+调度）：
 *   默认 50us(<100us) -> 100us(<500us) -> 200us(<2ms) -> gGPUWaitMaxUs(默认 400us)，
 *   将 5.5~7.4ms 团战等待的 ~20,800 次/秒 硬件时钟中断压降至 ~4,000 次/秒 (-80.6%)；
 *   boot-arg gpu_wait_max_us=50 可一键无损退回 r762 原始 25/50us 行为。
 */
static inline uint32_t
gpuWaitStepUs(uint64_t elapsed, uint64_t t100, uint64_t t200, uint64_t t500, uint64_t t2000, uint32_t maxStepUs)
{
	if (maxStepUs <= GPU_ASK_AGAIN_US) {
		return elapsed < t200 ? 25u : GPU_ASK_AGAIN_US;
	}
	uint32_t step;
	if (elapsed < t100) {
		step = 50u;
	} else if (elapsed < t500) {
		step = 100u;
	} else if (elapsed < t2000) {
		step = 200u;
	} else {
		step = maxStepUs;
	}
	return step < maxStepUs ? step : maxStepUs;
}

/* r905 K39A (K28A-v3): all-path domain-split Eco-Precise GPU fence wait (0 GPU IRQ, GMU IFPC safe, 0 FP/SIMD) */
#define GPU_K39_WAIT_DOMAIN_LEGACY 0u
#define GPU_K39_WAIT_DOMAIN_COMP   1u
#define GPU_K39_WAIT_DOMAIN_APP    2u
#define GPU_K39_EMA_MIN_US         200u
#define GPU_K39_EMA_MAX_US         6500u
#define GPU_K39_HOP_MIN_US         250u
#define GPU_K39_HOP_MAX_US         4800u
#define GPU_K39_TAIL_TIGHT_US      1500u
#define GPU_K39_TAIL_GUARD_MAX_US  12000u

static TUNABLE(uint32_t, gGPUWaitMode, "gpu_wait_mode", 2); /* 2=K39A-v3 all-path, 1=K28A-v2 direct-only, 0=S03 */
static volatile uint32_t gGPUDisplayWaitEmaUs = 1200u;      /* compositor / display domain EMA */
static volatile uint32_t gGPUAppWaitEmaUs = 1200u;          /* foreground app domain EMA */
static uint64_t gGPUK28PreciseSleeps;
static uint64_t gGPUK28PredHops;
static uint64_t gGPUK39CompWaits;
static uint64_t gGPUK39AppWaits;
static uint64_t gGPUK39TailPrecise;

static inline void
gpuSleepPreciseLeewayUs(uint32_t stepUs, uint32_t leewayUs)
{
	uint64_t stepAbs = 0, leewayAbs = 0;
	nanoseconds_to_absolutetime((uint64_t)stepUs * NSEC_PER_USEC, &stepAbs);
	nanoseconds_to_absolutetime((uint64_t)leewayUs * NSEC_PER_USEC, &leewayAbs);
	const uint64_t due = mach_absolute_time() + stepAbs;
	if (assert_wait_deadline_with_leeway((event_t)&gGPUWaitMode, THREAD_UNINT,
	    TIMEOUT_URGENCY_SYS_CRITICAL | TIMEOUT_URGENCY_LEEWAY, due, leewayAbs) == THREAD_WAITING) {
		(void)thread_block(THREAD_CONTINUE_NULL);
	}
}

static inline uint32_t
gpuWaitStepDisplayK28(uint64_t elapsedUs, uint32_t emaUs, bool *usedPredHop, bool *wantPreciseOut)
{
	if (emaUs < 200u) {
		emaUs = 200u;
	} else if (emaUs > 4000u) {
		emaUs = 4000u;
	}
	if (wantPreciseOut != NULL) {
		*wantPreciseOut = true;
	}
	if (usedPredHop != NULL && !(*usedPredHop)) {
		*usedPredHop = true;
		if (elapsedUs < 50u && emaUs >= 400u) {
			uint32_t hopUs = (emaUs * 75u) / 100u;
			if (hopUs < 300u) {
				hopUs = 300u;
			} else if (hopUs > 2600u) {
				hopUs = 2600u;
			}
			__atomic_fetch_add(&gGPUK28PredHops, 1ULL, __ATOMIC_RELAXED);
			return hopUs;
		}
	}
	if (elapsedUs < (uint64_t)emaUs) {
		const uint32_t remPred = emaUs - (uint32_t)elapsedUs;
		if (remPred >= 500u) {
			return 250u;
		}
		return 150u;
	}
	if (elapsedUs < (uint64_t)emaUs + 300ULL) {
		return 150u;
	}
	if (wantPreciseOut != NULL) {
		*wantPreciseOut = false;
	}
	if (elapsedUs < (uint64_t)emaUs + 1000ULL) {
		return 250u;
	}
	return 400u;
}

static inline uint32_t
gpuWaitStepK39(uint64_t elapsedUs, uint32_t emaUs, bool *usedPredHop, uint32_t *leewayUsOut)
{
	if (emaUs < GPU_K39_EMA_MIN_US) {
		emaUs = GPU_K39_EMA_MIN_US;
	} else if (emaUs > GPU_K39_EMA_MAX_US) {
		emaUs = GPU_K39_EMA_MAX_US;
	}
	if (usedPredHop != NULL && !(*usedPredHop)) {
		*usedPredHop = true;
		if (elapsedUs < 50u && emaUs >= 350u) {
			uint32_t hopUs = (emaUs * 75u) / 100u;
			if (hopUs < GPU_K39_HOP_MIN_US) {
				hopUs = GPU_K39_HOP_MIN_US;
			} else if (hopUs > GPU_K39_HOP_MAX_US) {
				hopUs = GPU_K39_HOP_MAX_US;
			}
			if (leewayUsOut != NULL) {
				*leewayUsOut = 50u;
			}
			__atomic_fetch_add(&gGPUK28PredHops, 1ULL, __ATOMIC_RELAXED);
			return hopUs;
		}
	}
	if (elapsedUs < (uint64_t)emaUs) {
		const uint32_t remPred = emaUs - (uint32_t)elapsedUs;
		if (leewayUsOut != NULL) {
			*leewayUsOut = 50u;
		}
		return (remPred >= 500u) ? 250u : 150u;
	}
	if (elapsedUs < (uint64_t)emaUs + (uint64_t)GPU_K39_TAIL_TIGHT_US) {
		if (leewayUsOut != NULL) {
			*leewayUsOut = 50u;
		}
		__atomic_fetch_add(&gGPUK39TailPrecise, 1ULL, __ATOMIC_RELAXED);
		return (elapsedUs < (uint64_t)emaUs + 400ULL) ? 150u : 200u;
	}
	if (elapsedUs < (uint64_t)GPU_K39_TAIL_GUARD_MAX_US) {
		if (leewayUsOut != NULL) {
			*leewayUsOut = 100u;
		}
		__atomic_fetch_add(&gGPUK39TailPrecise, 1ULL, __ATOMIC_RELAXED);
		return 300u;
	}
	if (leewayUsOut != NULL) {
		*leewayUsOut = 0u;
	}
	return 400u;
}

static inline void
gpuDomainEmaUpdate(volatile uint32_t *emaPtr, uint64_t waitAbs, uint32_t maxEmaUs)
{
	uint64_t waitNs = 0;
	absolutetime_to_nanoseconds(waitAbs, &waitNs);
	uint64_t sampleUs = waitNs / NSEC_PER_USEC;
	if (sampleUs < (uint64_t)GPU_K39_EMA_MIN_US) {
		sampleUs = (uint64_t)GPU_K39_EMA_MIN_US;
	} else if (sampleUs > (uint64_t)maxEmaUs) {
		sampleUs = (uint64_t)maxEmaUs;
	}
	uint32_t prev = __atomic_load_n(emaPtr, __ATOMIC_RELAXED);
	if (prev < GPU_K39_EMA_MIN_US || prev > maxEmaUs) {
		prev = 1200u;
	}
	const uint32_t next = (prev * 7u + (uint32_t)sampleUs) >> 3;
	__atomic_store_n(emaPtr, next, __ATOMIC_RELAXED);
}

static __attribute__((noinline)) bool
gpuWaitUnlocked(uint32_t fence, uint64_t milliseconds, bool displayCritical = false,
    uint32_t waitDomain = GPU_K39_WAIT_DOMAIN_LEGACY)
{
	uint64_t began = mach_absolute_time(), patience, t100, t200, t500, t2000;
	const uint32_t maxStepUs = gGPUWaitMaxUs;
	const uint32_t mode = gGPUWaitMode;
	const uint32_t effDomain = (waitDomain != GPU_K39_WAIT_DOMAIN_LEGACY)
	    ? waitDomain : (displayCritical ? GPU_K39_WAIT_DOMAIN_COMP : GPU_K39_WAIT_DOMAIN_LEGACY);
	const bool useK39 = (mode >= 2u) && (effDomain != GPU_K39_WAIT_DOMAIN_LEGACY);
	const bool useK28Legacy = (mode == 1u) && displayCritical;
	volatile uint32_t *emaSlot = (effDomain == GPU_K39_WAIT_DOMAIN_APP)
	    ? &gGPUAppWaitEmaUs : &gGPUDisplayWaitEmaUs;
	const uint32_t emaSnapUs = (useK39 || useK28Legacy) ? __atomic_load_n(emaSlot, __ATOMIC_RELAXED) : 0u;
	bool usedPredHop = false;

	if (fence == 0 || !hakios_gpu_ready() || hakios_gpu_done(fence)) {
		return hakios_gpu_ready();
	}
	nanoseconds_to_absolutetime(milliseconds * NSEC_PER_MSEC, &patience);
	nanoseconds_to_absolutetime(100ULL * NSEC_PER_USEC, &t100);
	nanoseconds_to_absolutetime(200ULL * NSEC_PER_USEC, &t200);
	nanoseconds_to_absolutetime(500ULL * NSEC_PER_USEC, &t500);
	nanoseconds_to_absolutetime(2000ULL * NSEC_PER_USEC, &t2000);
	for (;;) {
		if (!hakios_gpu_ready()) {
			return false;
		}
		if (hakios_gpu_done(fence)) {
			const uint64_t waitAbs = mach_absolute_time() - began;
			__atomic_fetch_add(&gGPUStat.waits, 1, __ATOMIC_RELAXED);
			__atomic_fetch_add(&gGPUStat.waiting, waitAbs, __ATOMIC_RELAXED);
			if (useK39) {
				gpuDomainEmaUpdate(emaSlot, waitAbs, GPU_K39_EMA_MAX_US);
				if (effDomain == GPU_K39_WAIT_DOMAIN_APP) {
					__atomic_fetch_add(&gGPUK39AppWaits, 1ULL, __ATOMIC_RELAXED);
				} else {
					__atomic_fetch_add(&gGPUK39CompWaits, 1ULL, __ATOMIC_RELAXED);
				}
			} else if (useK28Legacy) {
				gpuDomainEmaUpdate(&gGPUDisplayWaitEmaUs, waitAbs, 4000u);
			}
			return true;
		}
		const uint64_t elapsed = mach_absolute_time() - began;
		if (elapsed >= patience || __atomic_load_n(&gGPUReported, __ATOMIC_RELAXED)) {
			break;                  /* (a GPU that has stopped answering is not waited for again) */
		}
		uint32_t stepUs;
		uint32_t leewayUs = 0u;
		if (useK39) {
			uint64_t elNs = 0;
			absolutetime_to_nanoseconds(elapsed, &elNs);
			stepUs = gpuWaitStepK39(elNs / NSEC_PER_USEC, emaSnapUs, &usedPredHop, &leewayUs);
		} else if (useK28Legacy) {
			bool wantPrecise = false;
			uint64_t elNs = 0;
			absolutetime_to_nanoseconds(elapsed, &elNs);
			stepUs = gpuWaitStepDisplayK28(elNs / NSEC_PER_USEC, emaSnapUs, &usedPredHop, &wantPrecise);
			leewayUs = wantPrecise ? 50u : 0u;
		} else {
			stepUs = gpuWaitStepUs(elapsed, t100, t200, t500, t2000, maxStepUs);
		}
		uint64_t remNs = 0;
		absolutetime_to_nanoseconds(patience - elapsed, &remNs);
		const uint64_t remUs = remNs / NSEC_PER_USEC;
		if (remUs < (uint64_t)stepUs) {
			stepUs = remUs > 25u ? (uint32_t)remUs : 25u;
		}
		if (leewayUs != 0u) {
			__atomic_fetch_add(&gGPUK28PreciseSleeps, 1ULL, __ATOMIC_RELAXED);
			gpuSleepPreciseLeewayUs(stepUs, leewayUs);
		} else {
			delay_for_interval(stepUs, NSEC_PER_USEC);
		}
	}
	if (hakios_gpu_ready() && milliseconds >= 1000 && !__atomic_load_n(&gGPUReported, __ATOMIC_RELAXED) && gGPULock != NULL) {
		IOLockLock(gGPULock);
		if (hakios_gpu_ready() && !gGPUReported) {
			__atomic_store_n(&gGPUReported, true, __ATOMIC_RELEASE);
			__atomic_store_n(&gGPUReportLockOwner, current_thread(), __ATOMIC_RELEASE);
			hakios_gpu_report("no answer");
			__atomic_store_n(&gGPUReportLockOwner, (thread_t) NULL, __ATOMIC_RELEASE);
		}
		IOLockUnlock(gGPULock);
	}
	return false;
}

/* Wait for the 3D core to be done with submission `fence`; with the lock held, which is let go of once while waiting. */
static bool
gpuWait(uint32_t fence, uint64_t milliseconds)
{
	if (fence == 0 || !hakios_gpu_ready() || hakios_gpu_done(fence)) {
		return hakios_gpu_ready();
	}
	IOLockUnlock(gGPULock);
	const bool ok = gpuWaitUnlocked(fence, milliseconds);
	IOLockLock(gGPULock);
	return ok;
}

static uint32_t gGPUClientWriteFence;
static uint32_t gGPUDirectSlotFence[4];
static uint32_t gGPUDirectSlotPendingGen[4]; /* 槽租出后在 submit() 写入新 fence 前保持非零，物理杜绝误判 4 帧前旧 fence 完工 */

extern "C" uint32_t hakios_fuxi_dpu_direct_phys(uint32_t slot, uint32_t *outBytes, uint32_t *outStride) __attribute__((weak));
extern "C" int hakios_fuxi_dpu_lease_direct(int prevSlot, uint32_t prevGen, uint32_t *outGen, uint32_t *outRecSid, uint32_t *outRecIdx) __attribute__((weak));
extern "C" void hakios_fuxi_dpu_release_direct_all(void) __attribute__((weak));

/* AdrenoZero-Direct 无锁 GPU 槽围栏同步：先确保本轮租约已真正 submit()（PendingGen==0），再无锁等待最新硬件 fence 完工 */
extern "C" bool
hakios_gpu_wait_direct_slot(uint32_t slot, uint64_t milliseconds)
{
	if (slot >= 4u || !hakios_gpu_ready()) {
		return true;
	}
	if (__atomic_load_n(&gGPUDirectSlotPendingGen[slot], __ATOMIC_ACQUIRE) != 0u) {
		const unsigned maxTries = (gGPUWaitMaxUs <= GPU_ASK_AGAIN_US) ? 200u : 60u;
		for (unsigned tries = 0u; tries < maxTries; tries++) {
			const uint32_t pStep = (tries < 8u || gGPUWaitMaxUs <= GPU_ASK_AGAIN_US) ? 25u : 100u;
			delay_for_interval(pStep, NSEC_PER_USEC);
			if (!hakios_gpu_ready()) {
				return false;
			}
			if (__atomic_load_n(&gGPUDirectSlotPendingGen[slot], __ATOMIC_ACQUIRE) == 0u) {
				break;
			}
		}
		if (__atomic_load_n(&gGPUDirectSlotPendingGen[slot], __ATOMIC_ACQUIRE) != 0u) {
			return false;
		}
	}
	const uint32_t fence = __atomic_load_n(&gGPUDirectSlotFence[slot], __ATOMIC_ACQUIRE);
	if (fence == 0u) {
		return true;
	}
	return gpuWaitUnlocked(fence, milliseconds, true);
}

extern "C" bool
hakios_gpu_direct_slot_done(uint32_t slot)
{
	if (slot >= 4u || !hakios_gpu_ready()) {
		return true;
	}
	if (__atomic_load_n(&gGPUDirectSlotPendingGen[slot], __ATOMIC_ACQUIRE) != 0u) {
		return false;
	}
	const uint32_t fence = __atomic_load_n(&gGPUDirectSlotFence[slot], __ATOMIC_ACQUIRE);
	return fence == 0u || hakios_gpu_done(fence);
}

bool
MiniIOSurfaceDrawn(MiniIOSurface * surface, uint64_t milliseconds)
{
	uint32_t fence = surface->drawn;

	if (fence == 0 || !hakios_gpu_ready()) {
		return true;
	}
	return gpuWaitUnlocked(fence, milliseconds, false, GPU_K39_WAIT_DOMAIN_COMP);
}

/* 原子快照当前最新的可写 client userptr GPU fence，供 MiniIOMobileFramebuffer::present() 在 SwapEnd 入队瞬间锁死本帧依赖，
 * 避免 show() 读取此刻全局最新 fence 误等抖音后台预加载下条视频的未来提交 */
extern "C" uint32_t
MiniIOSurfaceClientGPUFence(void)
{
	return __atomic_load_n(&gGPUClientWriteFence, __ATOMIC_ACQUIRE);
}

extern "C" bool
MiniIOSurfaceWaitFence(uint32_t fence, uint64_t milliseconds)
{
	if (fence == 0 || !hakios_gpu_ready()) {
		return true;
	}
	return gpuWaitUnlocked(fence, milliseconds, false, GPU_K39_WAIT_DOMAIN_COMP);
}

/* 等待最近一笔经 userptr (VK_EXT_external_memory_host / Turnip Metal2Vulkan) 写入的 GPU 提交完成，
 * 填补 b->surface == NULL 导致 MiniIOSurface->drawn == 0 的跨驱动同步断链，彻底消除抖音特定视频快速发闪 */
extern "C" bool
MiniIOSurfaceWaitClientGPU(uint64_t milliseconds)
{
	return MiniIOSurfaceWaitFence(MiniIOSurfaceClientGPUFence(), milliseconds);
}

/*
 * Boot-arg touch_lat=1: a line for every wait of a program's for the GPU that took a millisecond or
 * more ("tl: f KIND US at US"), for telling apart what holds a frame up (tools/frames.py).
 */
static TUNABLE(uint32_t, gWaitLines, "touch_lat", 0);
/* === R916-K45A/B/C: Text/Icon BO Pool + Small Surface IOVA + Spill-Donate === */
static TUNABLE(uint32_t, gGPUK45Bucket, "gpu_k45_bucket", 1);
static TUNABLE(uint32_t, gGPUK45SmallIova, "gpu_k45_small_iova", 1);
static TUNABLE(uint32_t, gGPUK45SpillDonate, "gpu_k45_spill_donate", 1);
static uint64_t gGPUK45SpillDonates;

static void
slowWait(const char * kind, uint64_t began)
{
	uint64_t now = mach_absolute_time(), ns, at;

	if (!gWaitLines) {
		return;
	}
	absolutetime_to_nanoseconds(now - began, &ns);
	if (ns >= NSEC_PER_MSEC) {
		absolutetime_to_nanoseconds(now, &at);
		hakios_tl("tl: f %s %llu at %llu\n", kind, ns / 1000, at / 1000);
	}
}

/* How long from now a time of msm's is, in milliseconds; 0: now or past. */
static uint64_t
millisecondsUntil(const struct msm_timespec * when)
{
	uint64_t now;
	int64_t left, end;

	absolutetime_to_nanoseconds(mach_continuous_time(), &now);
	/* the seconds are the caller's: a number too big to be nanoseconds is a time far ahead (or far behind), not a wrapped one */
	if (__builtin_mul_overflow(when->seconds, (int64_t) NSEC_PER_SEC, &end) || __builtin_add_overflow(end, when->nanoseconds, &end)) {
		return when->seconds > 0 && when->nanoseconds >= 0 ? GPU_PATIENCE_MS : 0;
	}
	if (end <= 0) {
		return 0;                       /* (the clock's reading is never negative: this is past) */
	}
	left = end - (int64_t) now;
	if (left <= 0) {
		return 0;
	}
	return (uint64_t) left / NSEC_PER_MSEC > GPU_PATIENCE_MS ? GPU_PATIENCE_MS : (uint64_t) left / NSEC_PER_MSEC;
}

/*
 * A wait that was to end at a time that had passed when it was asked for, and the GPU was not
 * done: whoever asked goes on as if it were (a picture is shown half drawn). That is what comes
 * of a caller whose clock is not this one, so the first few are told.
 */
static void
waitOver(const struct msm_timespec * when, uint32_t fence)
{
	static uint32_t told;
	uint64_t now;

	gGPUStat.over++;
	if (told < 4) {
		told++;
		absolutetime_to_nanoseconds(mach_continuous_time(), &now);
		IOLog("HakiosGPU: a wait for submission %u, which is not done, until %lld.%09lld s, asked for at %llu.%09llu s: "
		    "over before it began\n", fence, when->seconds, when->nanoseconds, now / NSEC_PER_SEC, now % NSEC_PER_SEC);
	}
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

class HakiosGPU : public IOService
{
	OSDeclareDefaultStructors(HakiosGPU);

public:
	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(HakiosGPU, IOService);

bool
HakiosGPU::start(IOService * provider)
{
	if (!IOService::start(provider)) {
		return false;
	}
	setProperty(kIOUserClientClassKey, "HakiosGPUUserClient");
	setName("HakiosGPU");
	registerService();
	return true;
}

static TUNABLE(uint32_t, gGPUFastKeep, "gpu_fast_keep", 1);
static uint64_t gGPUFastKeptTotal;
static uint64_t gGPUK29GemRevived;
static uint64_t gGPUK29SurfRevived;
/* r896 K34B: Cross-client hardware-drained idle GEM BO pool (zeroed outside gGPULock on take) */
#define GPU_GLOBAL_KEPT           256u           /* r897 K35: 2x slots (128->256) eliminates 128/128 saturation */
#define GPU_GLOBAL_KEPT_MAX_BYTES (128ull << 20) /* r897 K35: 128 MiB cross-client idle cap */
#define GPU_GLOBAL_KEPT_MAX_OBJ   (16ull << 20)
#define GPU_GLOBAL_KEPT_PRIO_MIN  (256ull << 10) /* r897 K35: >=256 KiB high-cost BOs donated in Pass 1 */
static TUNABLE(uint32_t, gGPUK34GKept, "gpu_k34_gkept", 1);
static TUNABLE(uint32_t, gGPUK35GKeptPrio, "gpu_k35_gkept_prio", 1);
static uint64_t gGPUGlobalKeptBytes;
static uint64_t gGPUK34GKeptDonate;
static uint64_t gGPUK34GKeptHit;
static uint64_t gGPUK34AntiNukeSaved;
static uint64_t gGPUK35GKeptPrioDonate;
extern "C" uint64_t MiniIOSurfacePurgeKept(void) __attribute__((weak));
static TUNABLE(uint32_t, gGPUK36OomReclaim, "gpu_k36_oom", 1);
static uint64_t gGPUK36OomSaved;
static uint64_t gGPUK36SurfReclaimedBytes;
#define GPU_K37_CHUNK_SMALL_BYTES (4ULL << 20)
#define GPU_K37_CHUNK_LARGE_BYTES (8ULL << 20)
#define GPU_K37_MAX_CHUNKS        32u
static TUNABLE(uint32_t, gGPUK37Chunk, "gpu_k37_chunk", 1);
static TUNABLE(uint32_t, gGPUK37MinMB, "gpu_k37_min_mb", 16);
static TUNABLE(uint32_t, gGPUK37OomCooldownMs, "gpu_k37_oom_cd_ms", 2000);
static uint64_t gGPUK37ChunkedOk;
static uint64_t gGPUK37CooldownSkips;
static uint64_t gGPUK37LastSurfPurgeAbs;
#define GPU_K38_CHUNK_KEPT_SLOTS   2u
#define GPU_K38_CHUNK_MIN_BYTES    (16ull << 20)
#define GPU_K38_CHUNK_MAX_BYTES    (64ull << 20)
#define GPU_K38_CHUNK_CAP_BYTES    (96ull << 20)
#define GPU_K38_CHUNK_SLACK_BYTES  (4ull << 20)
#define GPU_K38_CHUNK_TTL_SEC      15u
static TUNABLE(uint32_t, gGPUK38ChunkKeep, "gpu_k38_chunk_keep", 1);
static uint64_t gGPUK38ChunkHit;
static uint64_t gGPUK38ChunkPush;
static TUNABLE(uint32_t, gGPUK39Revive, "gpu_k39_revive", 1);
static uint64_t gGPUK39LeftRevived;
static uint64_t gGPUK39ReapEarlyKept;
/* r908 K41A + r910 K42A: 8x/4x Defer Queue + Event-Driven Async Reaper (pri=31) +
 * Zero-Drain Compositor + Cooperative clientClose() Yield to eliminate heavy-multitask lock spikes. */
#define GPU_K41_DEFER_MEM_CAP      2048u
#define GPU_K41_DEFER_SURF_CAP     256u
#define GPU_K41_DEFER_COMP_HI      128u
#define GPU_K42_DEFER_PRESSURE_HI  1024u
#define GPU_K42_DEFER_SURF_HI      128u
#define GPU_K42_CLOSE_SLICE        16u
#define GPU_K42_REAPER_PRI         31
#define GPU_K41_REAP_UNMAP_CAP     32u
static TUNABLE(uint32_t, gGPUK41Defer, "gpu_k41_defer", 1);
static TUNABLE(uint32_t, gGPUK42Async, "gpu_k42_async", 1);
static IOMemoryDescriptor * gGPUDeferMem[GPU_K41_DEFER_MEM_CAP];
static MiniIOSurface * gGPUDeferSurf[GPU_K41_DEFER_SURF_CAP];
static uint32_t gGPUDeferMemCount;
static uint32_t gGPUDeferSurfCount;
static volatile uint32_t gGPUDeferPending;
static uint64_t gGPUK41DeferCount;
static uint64_t gGPUK41CompLockMaxUs;
static uint64_t gGPUK42OverflowCount;
static uint64_t gGPUK42AsyncDrained;
static uint64_t gGPUK42CloseYields;
static uint64_t gGPUK42CompSkipDrains;

/* r912 K43A: True 3D game discriminator (excludes compositor/replayd/media/aperture daemons) */
static hakios_k43_game_tracker_t gGPUK43GameTracker;
static uint64_t gGPUK43OneSecAbs;
static volatile uint32_t gGPUK43GameActiveAtomic;
static volatile uint64_t gGPUK43GameLastActiveAbs;
static uint32_t gGPUK44BGpuDeny = 1u;
static uint64_t gGPUK44BDenyHits;
static uint64_t gGPUK44BYields;
static uint32_t gGPUK44BTouchGrace = 1u;
static volatile uint64_t gGPUK44BTouchGraceHits = 0ULL;

extern "C" uint32_t HAKIOS_K43_NOFP
hakios_gpu_3d_game_active(void)
{
	const uint64_t one_sec = __atomic_load_n(&gGPUK43OneSecAbs, __ATOMIC_ACQUIRE);
	const uint32_t active = __atomic_load_n(&gGPUK43GameActiveAtomic, __ATOMIC_ACQUIRE);
	if (active == 0u || one_sec == 0ULL) {
		return 0u;
	}
	const uint64_t last_abs = __atomic_load_n(&gGPUK43GameLastActiveAbs, __ATOMIC_ACQUIRE);
	return hakios_k43_game_is_active(active, last_abs, mach_absolute_time(), one_sec) ? 1u : 0u;
}
static bool gGPUDeferWorkerRunning;
static bool gGPUDeferWorkerSleeping;
static bool gGPUDeferWorkerStop;
static volatile uint32_t gGPUDeferWorkerOnline;
static uint32_t gGPUDeferWaitEvent;

static inline void
gpuWakeDeferReaperLocked(void)
{
	if (gGPUDeferWorkerRunning && gGPUDeferWorkerSleeping &&
	    (gGPUDeferMemCount > 0u || gGPUDeferSurfCount > 0u)) {
		gGPUDeferWorkerSleeping = false;
		IOLockWakeup(gGPULock, &gGPUDeferWaitEvent, true);
	}
}

static inline void
gpuDeferReleaseMemLocked(IOMemoryDescriptor * m)
{
	if (m == NULL) {
		return;
	}
	if (gGPUK41Defer != 0u) {
		if (gGPUDeferMemCount < GPU_K41_DEFER_MEM_CAP) {
			gGPUDeferMem[gGPUDeferMemCount++] = m;
			__atomic_store_n(&gGPUDeferPending, gGPUDeferMemCount + gGPUDeferSurfCount, __ATOMIC_RELEASE);
			__atomic_fetch_add(&gGPUK41DeferCount, 1ULL, __ATOMIC_RELAXED);
			gpuWakeDeferReaperLocked();
			return;
		}
		__atomic_fetch_add(&gGPUK42OverflowCount, 1ULL, __ATOMIC_RELAXED);
	}
	m->release();
}

static inline void
gpuDeferDropSurfLocked(MiniIOSurface * s)
{
	if (s == NULL) {
		return;
	}
	if (gGPUK41Defer != 0u) {
		if (gGPUDeferSurfCount < GPU_K41_DEFER_SURF_CAP) {
			gGPUDeferSurf[gGPUDeferSurfCount++] = s;
			__atomic_store_n(&gGPUDeferPending, gGPUDeferMemCount + gGPUDeferSurfCount, __ATOMIC_RELEASE);
			__atomic_fetch_add(&gGPUK41DeferCount, 1ULL, __ATOMIC_RELAXED);
			gpuWakeDeferReaperLocked();
			return;
		}
		__atomic_fetch_add(&gGPUK42OverflowCount, 1ULL, __ATOMIC_RELAXED);
	}
	MiniIOSurfaceDrop(s);
}

#if defined(__clang__) && defined(__aarch64__)
static __attribute__((noinline, target("no-fp-armv8,no-neon"))) uint32_t
#else
static __attribute__((noinline)) uint32_t
#endif
gpuDrainDeferredOneBatchUnlocked(bool countAsync)
{
	if (gGPULock == NULL) {
		return 0u;
	}
	IOMemoryDescriptor * memBatch[32] __attribute__((uninitialized));
	MiniIOSurface * surfBatch[16] __attribute__((uninitialized));
	uint32_t nm = 0u, ns = 0u;
	IOLockLock(gGPULock);
	while (nm < 32u && gGPUDeferMemCount > 0u) {
		memBatch[nm++] = gGPUDeferMem[--gGPUDeferMemCount];
	}
	while (ns < 16u && gGPUDeferSurfCount > 0u) {
		surfBatch[ns++] = gGPUDeferSurf[--gGPUDeferSurfCount];
	}
	__atomic_store_n(&gGPUDeferPending, gGPUDeferMemCount + gGPUDeferSurfCount, __ATOMIC_RELEASE);
	IOLockUnlock(gGPULock);
	for (uint32_t i = 0u; i < nm; i++) {
		memBatch[i]->release();
	}
	for (uint32_t i = 0u; i < ns; i++) {
		MiniIOSurfaceDrop(surfBatch[i]);
	}
	const uint32_t total = nm + ns;
	if (countAsync && total > 0u) {
		__atomic_fetch_add(&gGPUK42AsyncDrained, (uint64_t)total, __ATOMIC_RELAXED);
	}
	return total;
}

#if defined(__clang__) && defined(__aarch64__)
static __attribute__((noinline, target("no-fp-armv8,no-neon"))) void
#else
static __attribute__((noinline)) void
#endif
gpuDrainDeferredUnlocked(void)
{
	if (__atomic_load_n(&gGPUDeferPending, __ATOMIC_ACQUIRE) == 0u || gGPULock == NULL) {
		return;
	}
	while (gpuDrainDeferredOneBatchUnlocked(false) != 0u) {
	}
}

#if defined(__clang__) && defined(__aarch64__)
static __attribute__((noinline, target("no-fp-armv8,no-neon"))) void
#else
static __attribute__((noinline)) void
#endif
gpuDrainDeferredCooperativeUnlocked(bool isCompositor)
{
	const uint32_t pending = __atomic_load_n(&gGPUDeferPending, __ATOMIC_ACQUIRE);
	if (pending == 0u || gGPULock == NULL) {
		return;
	}
	if (gGPUK42Async != 0u && __atomic_load_n(&gGPUDeferWorkerOnline, __ATOMIC_ACQUIRE) != 0u) {
		if (isCompositor) {
			__atomic_fetch_add(&gGPUK42CompSkipDrains, 1ULL, __ATOMIC_RELAXED);
			return;
		}
		if (pending >= GPU_K42_DEFER_PRESSURE_HI) {
			(void)gpuDrainDeferredOneBatchUnlocked(false);
		}
		return;
	}
	/* Kill-Switch fallback (gpu_k42_async=0 or reaper offline): exact r908 K41A semantics */
	if (!isCompositor || pending >= GPU_K41_DEFER_COMP_HI) {
		gpuDrainDeferredUnlocked();
	}
}

static bool gpuK60HasCachedBytesBridgeLocked(void);
static uint64_t gpuK60ReclaimIdleBridgeLocked(uint64_t now, uint32_t tier, bool darkSweep, bool * moreOut);

#if defined(__clang__) && defined(__aarch64__)
static __attribute__((noinline, target("no-fp-armv8,no-neon"))) void
#else
static __attribute__((noinline)) void
#endif
gpuDeferReaperMain(void * param __unused, wait_result_t result __unused)
{
	if (gGPULock == NULL) {
		return;
	}
	uint64_t sweepStepAbs = 0ULL;
	uint64_t contStepAbs = 0ULL;
	nanoseconds_to_absolutetime((uint64_t)HAKIOS_R955_K60_SWEEP_INTERVAL_MS * NSEC_PER_MSEC, &sweepStepAbs);
	nanoseconds_to_absolutetime((uint64_t)HAKIOS_R955_K60_SWEEP_CONT_MS * NSEC_PER_MSEC, &contStepAbs);
	uint64_t nextSweepAbs = mach_absolute_time() + sweepStepAbs;
	bool k60DarkSwept = false;
	IOLockLock(gGPULock);
	for (;;) {
		while (!gGPUDeferWorkerStop && gGPUDeferMemCount == 0u && gGPUDeferSurfCount == 0u) {
			const bool k60En = (gGPUR955K60 != 0u && gGPUR955K60Gpu != 0u && hakios_gpu_ready());
			const bool isDark = (hakios_fuxi_panel_is_sleeping != NULL && hakios_fuxi_panel_is_sleeping());
			if (!isDark) {
				k60DarkSwept = false;
			}
			const bool hasCached = k60En && (gpuK60HasCachedBytesBridgeLocked() ||
			    (MiniIOSurfaceKeptBytes != NULL && MiniIOSurfaceKeptBytes() > 0ULL));
			if (!hakios_r955_k60_should_arm_timer(k60En, isDark, k60DarkSwept, hasCached)) {
				gGPUDeferWorkerSleeping = true;
				IOLockSleep(gGPULock, &gGPUDeferWaitEvent, THREAD_UNINT);
				gGPUDeferWorkerSleeping = false;
				continue;
			}
			const uint64_t now = mach_absolute_time();
			if (now < nextSweepAbs && !(isDark && !k60DarkSwept)) {
				gGPUDeferWorkerSleeping = true;
				(void)IOLockSleepDeadline(gGPULock, &gGPUDeferWaitEvent, nextSweepAbs, THREAD_UNINT);
				gGPUDeferWorkerSleeping = false;
				continue;
			}
			if (!isDark && __atomic_load_n(&gCompositorWaiting, __ATOMIC_ACQUIRE) != 0u) {
				nextSweepAbs = now + contStepAbs;
				continue;
			}
			const uint64_t availBytes = ((uint64_t)vm_page_free_count + (uint64_t)vm_page_speculative_count) * (uint64_t)PAGE_SIZE;
			const uint32_t tier = hakios_r955_k60_pressure_tier(availBytes);
			const struct hakios_r955_k60_reclaim_policy pol = hakios_r955_k60_select_policy(tier, isDark);
			bool moreGpu = false;
			uint64_t gpuFreed = gpuK60ReclaimIdleBridgeLocked(now, tier, isDark, &moreGpu);
			if (gpuFreed > 0ULL) {
				__atomic_fetch_add(&gGPUR955K60GpuReclaimedBytes, gpuFreed, __ATOMIC_RELAXED);
			}
			__atomic_fetch_add(&gGPUR955K60Sweeps, 1ULL, __ATOMIC_RELAXED);
			if (isDark) {
				__atomic_fetch_add(&gGPUR955K60DarkSweeps, 1ULL, __ATOMIC_RELAXED);
			}
			/* Strictly unlock gGPULock before touching MiniIOSurfaceKeptLock (DAG lock order) */
			if (MiniIOSurfaceReclaimIdle != NULL) {
				IOLockUnlock(gGPULock);
				uint64_t surfTtlTicks = 0ULL;
				nanoseconds_to_absolutetime((uint64_t)pol.minisurf_ttl_ms * NSEC_PER_MSEC, &surfTtlTicks);
				uint64_t surfFreed = MiniIOSurfaceReclaimIdle(now, surfTtlTicks,
				    pol.minisurf_big_cap_bytes, pol.minisurf_small_cap_bytes);
				if (surfFreed > 0ULL) {
					__atomic_fetch_add(&gGPUR955K60SurfReclaimedBytes, surfFreed, __ATOMIC_RELAXED);
				}
				IOLockLock(gGPULock);
			}
			if (isDark && !moreGpu && gGPUDeferMemCount == 0u && gGPUDeferSurfCount == 0u) {
				k60DarkSwept = true;
			}
			nextSweepAbs = mach_absolute_time() + (moreGpu ? contStepAbs : sweepStepAbs);
		}
		if (gGPUDeferWorkerStop) {
			break;
		}
		IOMemoryDescriptor * memBatch[32] __attribute__((uninitialized));
		MiniIOSurface * surfBatch[16] __attribute__((uninitialized));
		uint32_t nm = 0u, ns = 0u;
		while (nm < 32u && gGPUDeferMemCount > 0u) {
			memBatch[nm++] = gGPUDeferMem[--gGPUDeferMemCount];
		}
		while (ns < 16u && gGPUDeferSurfCount > 0u) {
			surfBatch[ns++] = gGPUDeferSurf[--gGPUDeferSurfCount];
		}
		__atomic_store_n(&gGPUDeferPending, gGPUDeferMemCount + gGPUDeferSurfCount, __ATOMIC_RELEASE);
		IOLockUnlock(gGPULock);
		for (uint32_t i = 0u; i < nm; i++) {
			memBatch[i]->release();
		}
		for (uint32_t i = 0u; i < ns; i++) {
			MiniIOSurfaceDrop(surfBatch[i]);
		}
		if (nm + ns > 0u) {
			__atomic_fetch_add(&gGPUK42AsyncDrained, (uint64_t)(nm + ns), __ATOMIC_RELAXED);
		}
		if (__atomic_load_n(&gCompositorWaiting, __ATOMIC_ACQUIRE) != 0u) {
			delay_for_interval(50u, NSEC_PER_USEC);
		}
		IOLockLock(gGPULock);
	}
	gGPUDeferWorkerSleeping = false;
	gGPUDeferWorkerRunning = false;
	__atomic_store_n(&gGPUDeferWorkerOnline, 0u, __ATOMIC_RELEASE);
	IOLockWakeup(gGPULock, &gGPUDeferWorkerRunning, false);
	IOLockUnlock(gGPULock);
}

static uint64_t gpuGlobalKeptPurgeLocked(void);

void
HakiosGPUStart(void)
{
	IOService * provider = IOService::getPlatform();
	HakiosGPU * gpu;
	uint32_t cached = 0, waitMaxUs = GPU_WAIT_MAX_US_DEFAULT;

	gGPUCached = PE_parse_boot_argn("gpu_cached", &cached, sizeof(cached)) && cached != 0;
	if (PE_parse_boot_argn("gpu_wait_max_us", &waitMaxUs, sizeof(waitMaxUs))) {
		if (waitMaxUs < GPU_ASK_AGAIN_US) waitMaxUs = GPU_ASK_AGAIN_US;
		if (waitMaxUs > 1000u) waitMaxUs = 1000u;
		gGPUWaitMaxUs = waitMaxUs;
	}
	IOLog("HakiosGPU: gpu_wait_max_us=%u (boot-arg tunable 50..1000)\n", gGPUWaitMaxUs);
	IOLog("HakiosGPU: r892 K29-GPU-PoolRevive enabled=%u surf_kept=48 (384 MiB) per_client_inflight=1 left_revive=1\n", gGPUFastKeep);
	IOLog("HakiosGPU: r896 K34-IOVA-GKept gkept=%u (slots=%u cap=%lluMB maxobj=%lluMB) anti_nuke=1 batch_tlb=1\n",
	    gGPUK34GKept, (unsigned)GPU_GLOBAL_KEPT, (unsigned long long)(GPU_GLOBAL_KEPT_MAX_BYTES >> 20),
	    (unsigned long long)(GPU_GLOBAL_KEPT_MAX_OBJ >> 20));
	IOLog("HakiosGPU: r897 K35-GKept256-Prio gkept=%u prio=%u (slots=%u cap=%lluMB prio_min=%uKB)\n",
	    gGPUK34GKept, gGPUK35GKeptPrio, (unsigned)GPU_GLOBAL_KEPT,
	    (unsigned long long)(GPU_GLOBAL_KEPT_MAX_BYTES >> 20),
	    (unsigned)(GPU_GLOBAL_KEPT_PRIO_MIN >> 10));
	IOLog("HakiosGPU: r898 K36A-OOM-AntiNuke enabled=%u (stage1=all_clients_gem stage2=minisurf_kept stage3=fallback)\n",
	    gGPUK36OomReclaim);
	IOLog("HakiosGPU: r899 K37-ChunkedGEM enabled=%u min_mb=%u chunk=4/8MB oom_cd_ms=%u\n",
	    gGPUK37Chunk, gGPUK37MinMB, gGPUK37OomCooldownMs);
	IOLog("HakiosGPU: r901 K38B-ChunkKept2 enabled=%u (slots=%u range=16..64MB cap=96MB slack=4MB ttl=%us same_proc=1)\n",
	    gGPUK38ChunkKeep, (unsigned)GPU_K38_CHUNK_KEPT_SLOTS, (unsigned)GPU_K38_CHUNK_TTL_SEC);
	IOLog("HakiosGPU: r892 K28A-v2-Eco-Precise enabled=%u (direct-slot only, leeway=50us, 75%%-hop/150us-floor, tail->S03, zero GPU IRQ)\n", gGPUWaitMode);
	IOLog("HakiosGPU: r905 K39A-EcoWaitV3 mode=%u (comp/app split EMA<=6500us, hop=75%%, tail=50/100us<=12ms, zero GPU IRQ)\n", gGPUWaitMode);
	IOLog("HakiosGPU: r905 K39B-LeftRevive enabled=%u (safeToRevive=1 zero-unmap early-fKept, unmap-grace=450ms intact)\n", gGPUK39Revive);
	IOLog("HakiosGPU: r908 K41A-GPU-DeferRel enabled=%u (defer_mem=%u defer_surf=%u batch_reap_tlb=1)\n",
	    gGPUK41Defer, (unsigned)GPU_K41_DEFER_MEM_CAP, (unsigned)GPU_K41_DEFER_SURF_CAP);
	gGPULock = IOLockAlloc();
	{
		uint32_t k42Started = 0u;
		if (gGPUK41Defer != 0u && gGPUK42Async != 0u && gGPULock != NULL) {
			IOLockLock(gGPULock);
			gGPUDeferWorkerStop = false;
			gGPUDeferWorkerSleeping = false;
			gGPUDeferWorkerRunning = true;
			__atomic_store_n(&gGPUDeferWorkerOnline, 1u, __ATOMIC_RELEASE);
			IOLockUnlock(gGPULock);
			thread_t reaperThread = THREAD_NULL;
			if (kernel_thread_start_priority(gpuDeferReaperMain, NULL, GPU_K42_REAPER_PRI, &reaperThread) == KERN_SUCCESS) {
				thread_set_thread_name(reaperThread, "hakios_gpu_defer_reaper");
				thread_deallocate(reaperThread);
				k42Started = 1u;
			} else {
				IOLockLock(gGPULock);
				gGPUDeferWorkerRunning = false;
				__atomic_store_n(&gGPUDeferWorkerOnline, 0u, __ATOMIC_RELEASE);
				IOLockUnlock(gGPULock);
			}
		}
		IOLog("HakiosGPU: r910 K42A-AsyncDeferReap enabled=%u (defer_mem=%u defer_surf=%u async_thread=%u pri=%d close_yield=1)\n",
		    (gGPUK41Defer != 0u && gGPUK42Async != 0u) ? 1u : 0u,
		    (unsigned)GPU_K41_DEFER_MEM_CAP, (unsigned)GPU_K41_DEFER_SURF_CAP, k42Started, (int)GPU_K42_REAPER_PRI);
		uint64_t k43_sec = 0ULL;
		nanoseconds_to_absolutetime(NSEC_PER_SEC, &k43_sec);
		__atomic_store_n(&gGPUK43OneSecAbs, k43_sec, __ATOMIC_RELEASE);
		IOLog("HakiosGPU: r912 K43A-True3DGame enabled=1 (min_subs=%u/s nongame_filter=1)\n",
		    HAKIOS_K43_GAME_MIN_SUBS_PER_SEC);
		{
			uint32_t k44bVal = 1u;
			if (PE_parse_boot_argn("k44b_gpu_deny", &k44bVal, sizeof(k44bVal))) {
				gGPUK44BGpuDeny = (k44bVal != 0u) ? 1u : 0u;
			}
			IOLog("HakiosGPU: r915 K44B-GpuDeny enabled=%u (exempt=backboardd/SpringBoard pace_ms=%u yield_us=%u no_eio=1)\n",
			    gGPUK44BGpuDeny, HAKIOS_K44B_MIN_INTERVAL_MS, HAKIOS_K44B_COMP_YIELD_US);
			uint32_t k44bTgVal = 1u;
			if (PE_parse_boot_argn("k44b_touch_grace", &k44bTgVal, sizeof(k44bTgVal))) {
				gGPUK44BTouchGrace = (k44bTgVal != 0u) ? 1u : 0u;
			}
			IOLog("HakiosGPU: r921 K44B-IslandExempt active (exempt=backboardd/SpringBoard/MediaRemoteUI/ClockAngel/InCallService)\n");
			IOLog("HakiosGPU: r925 K44B-TouchGrace active (r925_touch_grace=%u win=%ums)\n",
			    gGPUK44BTouchGrace, HAKIOS_R925_K44B_TOUCH_GRACE_MS);
		}
		IOLog("HakiosGPU: r916 K45-BoPool bkt=%u(13cls,sm=320/48MB,lg=192/144MB) sm_iova=%u(512/128MB,pins=1024) spill=%u(max4MB,idle5s)\n",
		    gGPUK45Bucket != 0u ? 1u : 0u, gGPUK45SmallIova != 0u ? 1u : 0u, gGPUK45SpillDonate != 0u ? 1u : 0u);
		IOLog("HakiosGPU: r955 K60A-MemReclaim en=%u (cadence=2s dark_zero_wake=1 warn=2048MB crit=1280MB)\n",
		    (gGPUR955K60 != 0u && gGPUR955K60Gpu != 0u) ? 1u : 0u);
	}
	gpu = OSTypeAlloc(HakiosGPU);
	if (gpu == NULL || provider == NULL || !gpu->init() || !gpu->attach(provider)) {
		OSSafeReleaseNULL(gpu);
		IOLog("HakiosGPU: cannot create the service\n");
		return;
	}
	if (!gpu->start(provider)) {
		gpu->detach(provider);
		IOLog("HakiosGPU: the service did not start\n");
	}
	gpu->release();
}

static volatile bool gGPUQuiescing;
static volatile bool gGPUStopped;
static volatile uint32_t gInFlightSubmits;

static inline bool
gpuIsQuiescingOrStopped(void)
{
	return __atomic_load_n(&gGPUQuiescing, __ATOMIC_ACQUIRE) ||
	       __atomic_load_n(&gGPUStopped, __ATOMIC_ACQUIRE);
}

/* 退场第一拍：立即发布 quiescing 闸门，拒绝新用户客户端、新 BO 分配与新提交，放行在途 fence 排空 */
void
HakiosGPUQuiesceBegin(void)
{
	if (gGPULock != NULL) {
		IOLockLock(gGPULock);
		__atomic_store_n(&gGPUQuiescing, true, __ATOMIC_RELEASE);
		IOLockUnlock(gGPULock);
	} else {
		__atomic_store_n(&gGPUQuiescing, true, __ATOMIC_RELEASE);
	}
	IOLog("HakiosGPU: quiescing begun (inflight=%u, last_fence=%u)\n",
	    __atomic_load_n(&gInFlightSubmits, __ATOMIC_ACQUIRE),
	    hakios_gpu_ready() ? hakios_gpu_last() : 0u);
}

/* The run is ending (hakios.adreno.c): nobody is in the middle of anything when the GPU goes. */
void
HakiosGPUStop(void)
{
	__atomic_store_n(&gGPUQuiescing, true, __ATOMIC_RELEASE);
	/* 锁外有界等待已进入 submit() 的线程退出，避免与锁外刷缓存路径互锁 */
	uint32_t inflight_wait_us = 0u;
	while (__atomic_load_n(&gInFlightSubmits, __ATOMIC_ACQUIRE) != 0u && inflight_wait_us < 100000u) {
		delay_for_interval(200u, NSEC_PER_USEC);
		inflight_wait_us += 200u;
	}
	if (gGPULock != NULL) {
		IOLockLock(gGPULock);
	}
	if (hakios_gpu_ready()) {
		uint32_t last = hakios_gpu_last();
		uint32_t fence_wait_us = 0u;
		while (last != 0u && !hakios_gpu_done(last) && fence_wait_us < 200000u) {
			delay_for_interval(200u, NSEC_PER_USEC);
			fence_wait_us += 200u;
		}
		IOLog("HakiosGPU: quiesce drained inflight=%u (wait=%u us), fence=%u done=%u (wait=%u us)\n",
		    __atomic_load_n(&gInFlightSubmits, __ATOMIC_ACQUIRE), inflight_wait_us,
		    last, (last == 0u || hakios_gpu_done(last)) ? 1u : 0u, fence_wait_us);
	}
	(void)gpuGlobalKeptPurgeLocked();
	__atomic_store_n(&gGPUStopped, true, __ATOMIC_RELEASE);
	hakios_gpu_stop();
	if (gGPULock != NULL) {
		if (gGPUDeferWorkerRunning) {
			gGPUDeferWorkerStop = true;
			gGPUDeferWorkerSleeping = false;
			__atomic_store_n(&gGPUDeferWorkerOnline, 0u, __ATOMIC_RELEASE);
			IOLockWakeup(gGPULock, &gGPUDeferWaitEvent, false);
			AbsoluteTime stopDeadline;
			clock_interval_to_deadline(100, kMillisecondScale, &stopDeadline);
			while (gGPUDeferWorkerRunning) {
				if (IOLockSleepDeadline(gGPULock, &gGPUDeferWorkerRunning, stopDeadline, THREAD_UNINT) == THREAD_TIMED_OUT &&
				    gGPUDeferWorkerRunning) {
					IOLog("HakiosGPU: r910 K42A reaper stop timed out after 100ms\n");
					break;
				}
			}
		}
		IOLockUnlock(gGPULock);
	}
	gpuDrainDeferredUnlocked();
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

/*
 * userBuffer() 物理锁页后的合并物理段缓存（带原子引用计数）：
 * 消除 submit() 锁外刷 20MB client userptr 时每次调用数千次虚函数 getPhysicalSegment() 的查表开销；
 * 超出 GPU_PHYS_SEG_MAX 自动返回 NULL 回退原逐段遍历，释放由原子引用计数归零回收，零 UAF 零泄漏。
 */
#define GPU_PHYS_SEG_MAX        4096u

struct gpu_phys_seg {
	addr64_t                        phys;
	uint32_t                        len;
	uint32_t                        pad;
};

struct gpu_phys_list {
	volatile int32_t                refs;
	uint32_t                        count;
	uint32_t                        capacity;
	struct gpu_phys_seg *           segs;
};

static inline void
gpuPhysListRetain(struct gpu_phys_list * list)
{
	if (list != NULL) {
		__atomic_fetch_add(&list->refs, 1, __ATOMIC_RELAXED);
	}
}

static inline void
gpuPhysListRelease(struct gpu_phys_list * list)
{
	if (list != NULL && __atomic_sub_fetch(&list->refs, 1, __ATOMIC_ACQ_REL) == 0) {
		if (list->segs != NULL && list->capacity > 0u) {
			IODelete(list->segs, struct gpu_phys_seg, list->capacity);
		}
		IODelete(list, struct gpu_phys_list, 1);
	}
}

static struct gpu_phys_list *
gpuPhysListBuild(IOMemoryDescriptor * memory, uint64_t size)
{
	if (memory == NULL || size == 0 || size > GPU_BUFFER_MAX) {
		return NULL;
	}
	uint32_t segCount = 0u;
	addr64_t prevEnd = 0;
	uint32_t prevLen = 0u;
	for (uint64_t offset = 0; offset < size;) {
		IOByteCount length = 0;
		addr64_t phys = memory->getPhysicalSegment(offset, &length, kIOMemoryMapperNone);
		if (phys == 0 || length == 0) {
			return NULL;
		}
		uint64_t take = MIN((uint64_t) length, size - offset);
		if (take > 0x40000000ULL) {
			take = 0x40000000ULL;
		}
		if (segCount > 0u && prevEnd == phys && (uint64_t) prevLen + take <= 0x40000000ULL) {
			prevEnd += take;
			prevLen += (uint32_t) take;
		} else {
			if (++segCount > GPU_PHYS_SEG_MAX) {
				return NULL;
			}
			prevEnd = phys + take;
			prevLen = (uint32_t) take;
		}
		offset += take;
	}
	if (segCount == 0u) {
		return NULL;
	}
	struct gpu_phys_list * list = IONew(struct gpu_phys_list, 1);
	if (list == NULL) {
		return NULL;
	}
	struct gpu_phys_seg * segs = IONew(struct gpu_phys_seg, segCount);
	if (segs == NULL) {
		IODelete(list, struct gpu_phys_list, 1);
		return NULL;
	}
	uint32_t filled = 0u;
	uint64_t covered = 0;
	for (uint64_t offset = 0; offset < size;) {
		IOByteCount length = 0;
		addr64_t phys = memory->getPhysicalSegment(offset, &length, kIOMemoryMapperNone);
		if (phys == 0 || length == 0) {
			covered = 0;
			break;
		}
		uint64_t take = MIN((uint64_t) length, size - offset);
		if (take > 0x40000000ULL) {
			take = 0x40000000ULL;
		}
		if (filled > 0u && segs[filled - 1u].phys + segs[filled - 1u].len == phys &&
		    (uint64_t) segs[filled - 1u].len + take <= 0x40000000ULL) {
			segs[filled - 1u].len += (uint32_t) take;
		} else {
			if (filled >= segCount) {
				covered = 0;
				break;
			}
			segs[filled].phys = phys;
			segs[filled].len = (uint32_t) take;
			segs[filled].pad = 0u;
			filled++;
		}
		covered += take;
		offset += take;
	}
	if (covered != size || filled == 0u) {
		IODelete(segs, struct gpu_phys_seg, segCount);
		IODelete(list, struct gpu_phys_list, 1);
		return NULL;
	}
	list->refs = 1;
	list->count = filled;
	list->capacity = segCount;
	list->segs = segs;
	return list;
}

/*
 * 锁外物理页段预采样：在获取全局 gGPULock 前遍历并合并已 wired 的 IOMemoryDescriptor 物理段，
 * 把耗时 VM 页表查询移出全局互斥锁临界区；栈占 128*16B = 2KB（安全远低于 XNU 16KB 内核栈），
 * 若物理页极度碎片超过 128 段则自动返回 0，由 newBuffer() 透明回退锁内遍历。
 */
struct gpu_map_seg {
	addr64_t phys;
	uint64_t len;
};
#define GPU_PRESAMPLE_SEGS      128u

static uint32_t
gpuPresampleSegments(IOMemoryDescriptor * memory, uint64_t from, uint64_t size,
    struct gpu_map_seg * segs, uint32_t maxSegs)
{
	if (memory == NULL || size == 0u || segs == NULL || maxSegs == 0u) {
		return 0u;
	}
	uint32_t count = 0u;
	uint64_t offset = 0u;
	while (offset < size) {
		IOByteCount length = 0;
		addr64_t phys = memory->getPhysicalSegment(from + offset, &length, kIOMemoryMapperNone);
		if (phys == 0 || length == 0) {
			return 0u;
		}
		uint64_t seg = MIN((uint64_t) length, size - offset);
		seg &= ~4095ULL;
		if (seg == 0) {
			seg = 4096ULL;
		}
		if (count > 0u && segs[count - 1u].phys + segs[count - 1u].len == phys) {
			segs[count - 1u].len += seg;
		} else {
			if (count >= maxSegs) {
				return 0u;
			}
			segs[count].phys = phys;
			segs[count].len = seg;
			count++;
		}
		offset += seg;
	}
	return (offset == size) ? count : 0u;
}

struct gpu_buffer {
	IOMemoryDescriptor *            memory;         /* NULL: this handle is free */
	uint8_t *                       kernel;         /* where it is in the kernel */
	MiniIOSurface *                 surface;        /* whose memory it is, when not its own */
	struct gpu_phys_list *          physList;       /* userBuffer 合并物理段缓存（可为 NULL 回退遍历） */
	bool                            client;         /* the client's own pages (no kernel view: out of the cache by their physical addresses) */
	uint64_t                        address;        /* the GPU's for it */
	uint64_t                        size;
	uint32_t                        flags;
	uint32_t                        seed;           /* the surface's when it was last pushed out of the cache, */
	uint64_t                        pushed;         /* ... and when that was */
	bool                            seen;           /* by the program: mapped, and from then on written by it */
	bool                            coherent;       /* 本缓冲已按 WBWA+SH_INNER 一致性页表映射且硬件自证明通过，submit 可免 dc civac */
	bool                            hw_prescale_target; /* backboardd 1125x2436 HK10 硬件预缩放纯 GPU 渲染目标，首刷后 seed 未变免 10.7MB dc civac */
	int8_t                          directSlot;     /* AdrenoZero-Direct 物理显存槽号 (0..3)，普通缓冲为 -1 */
	uint32_t                        fence;          /* the last submission that names it (0: none has) */
};

/*
 * A buffer given back while the GPU is still at it: its memory and its place in the GPU's
 * address space are kept until the submission is done, and nobody waits for that. (A window
 * server that makes a surface for every frame gives the last frame's back while the GPU draws
 * this one: waiting there, for all the GPU had been given, cost it some five milliseconds a
 * frame.)
 */
struct gpu_left {
	IOMemoryDescriptor *            memory;
	MiniIOSurface *                 surface;
	bool                            client;
	bool                            direct;
	bool                            coherent;
	bool                            safeToRevive;   /* r905 K39B: freed with clientInFlight==0 & handle cleared -> 0-unmap revive/fKept safe */
	uint64_t                        address, size;
	uint64_t                        retireUntil;    /* r787: SMMU unmap 安全宽限截止时间（防跨线程/未入 bos[] 引用 freed-IOVA fault） */
	uint32_t                        fence, flags;
};
#define GPU_LEFT                768
#define GPU_LEFT_SOFT_COUNT     672
#define GPU_LEFT_SOFT_BYTES     (160ull << 20)
#define GPU_LEFT_TARGET_BYTES   (120ull << 20)  /* r817: 软水位渐进回收目标线，避免一把清空近帧 BO */
#define GPU_UNMAP_GRACE_MS      450u            /* r816: 适配三缓冲+硬编录屏高并发流水线，释放 BO 后 SMMU 保活至 safeFence + 450ms */
#define GPU_UNMAP_MIN_GRACE_MS  150u            /* r817: 软水位回收时仍强制保底 150ms SMMU 映射，根治王者切场景 0xef.. 偶发 fault */

/*
 * A buffer of the program's own given back, and done with: kept, memory and place in the GPU's
 * address space, for the next one of the same size and kind. CoreAnimation makes a new texture to
 * draw a blur into for every frame of an animation with one (Search: 1082 x 1226, 6 MB with Mesa's
 * rounding), and gives them back only later, a score at a time; Mesa keeps what is given back for
 * a second and then lets it go. Each made afresh here took 2 to 3.5 ms of the window server's frame
 * (memory got, cleared, made write-combined, and entered page by page into the GPU's address
 * space). A buffer kept is given again as it is, not cleared: it was the same program's (Mesa's own
 * cache gives buffers back the same way). At most GPU_KEPT_BYTES are kept (the one kept longest
 * makes way), none for longer than GPU_KEPT_SECONDS. rc.jobs.fps, Search: 8 such textures made
 * slowly instead of 77, the window server's frames drawn in 6.8 ms instead of 9.3-10 (median).
 */
#define GPU_SURF_KEPT           48
#define GPU_SURF_KEPT_MIN_BYTES (4u << 20)
#define GPU_SURF_KEPT_MAX_BYTES (384u << 20)
static_assert(GPU_SURF_KEPT == 48 && (GPU_SURF_KEPT_MAX_BYTES >> 20) == 384, "K29 SurfIOVA48");
#define GPU_SURF_KEPT_GRACE_MS  450ULL
/* r866 K1 / r867 / r869 (#1347): PAGE_SIZE(4KB)..<4MB 中小文字/红点/头像 IOSurface SMMU IOVA 复用池（128 槽 / 64MiB，严守 450ms 冷静期与精确 size 匹配） */
#define GPU_SURF_SMALL_KEPT      HAKIOS_K45_SURF_SMALL_SLOTS_ON
#define GPU_SURF_SMALL_MIN_BYTES PAGE_SIZE
#define GPU_SURF_SMALL_MAX_BYTES HAKIOS_K45_SURF_SMALL_BYTES_ON
static uint32_t gGPUSurfSmallHit;
static uint32_t gGPUSurfSmallMiss;
static uint32_t gGPUSurfSmallEvict;

struct gpu_surf_kept {
	IOMemoryDescriptor *            backing;        /* retained while cached so physical pages remain pinned */
	uint64_t                        backingOff;
	uint64_t                        address;
	uint64_t                        size;
	bool                            coherent;
	uint64_t                        since;
};

struct gpu_kept {
	IOMemoryDescriptor *            memory;         /* NULL: this place is free */
	uint8_t *                       kernel;
	uint64_t                        address, size, since;
	uint32_t                        flags;
	bool                            coherent;
};
/* r866 K1: 4KB 起步 + 384 槽覆盖高频小字形/图标 BO，砍掉每次释放触发 SMMU_CB_TLBIASID */
#define GPU_KEPT                HAKIOS_K45_KEPT_SLOTS_ON
#define GPU_KEPT_BYTES_DEFAULT  ((uint64_t)HAKIOS_K45_KEPT_MB_ON << 20)
#define GPU_KEPT_SECONDS        60              /* a buffer not asked for again in so long is let go */
#define GPU_KEEP_FROM           (4u << 10)      /* r866 K1: 4KB 以上均纳入复用，全覆盖字形/小红点/图标/模糊与阴影临时纹理 */
static TUNABLE(uint32_t, gGPUKeep, "gpu_keep", 1);      /* boot-arg gpu_keep=0 (a test): none kept; gpu_keep=2: kept ones cleared when given again */
static TUNABLE(uint32_t, gGPUKeptMB, "gpu_kept_mb", HAKIOS_K45_KEPT_MB_ON);
static struct gpu_kept gGPUGlobalKept[GPU_GLOBAL_KEPT];

static inline uint64_t
gpuKeptLimitBytes(void)
{
	return hakios_k45_effective_kept_limit(gGPUKeptMB, gGPUK45Bucket != 0u);
}

class HakiosGPUUserClient : public IOUserClient
{
	OSDeclareDefaultStructors(HakiosGPUUserClient);

	task_t                  fTask;
	struct gpu_buffer *     fBuffers;               /* handle n is fBuffers[n - 1] */
	uint32_t                fNextQueue;
	uint32_t                fNextBuffer;            /* where the search for a free handle starts: one given back is not the next given */
	uint32_t                fMaxBufferEnd;          /* 当前活跃 fBuffers 最高槽位上界 + 1，消除 surfaceBuffer 全表线性空扫 */
	uint32_t                fBufferCount;
	uint64_t                fBufferBytes;
	uint32_t                fSubmits;
	uint32_t                fStrangers;             /* requests that named a buffer the client does not have */
	struct gpu_left *       fLeft;
	uint32_t                fLeftCount;
	uint64_t                fLeftBytes;
	uint64_t                fGraceDeferred;
	struct gpu_kept *       fKept;
	uint64_t                fKeptBytes;
	uint32_t                fKeptSmallCount;
	uint64_t                fKeptSmallBytes;
	uint32_t                fKeptLargeCount;
	uint64_t                fKeptLargeBytes;
	struct gpu_kept         fChunkKept[GPU_K38_CHUNK_KEPT_SLOTS];
	uint64_t                fChunkKeptBytes;
	struct gpu_surf_kept    fSurfKept[GPU_SURF_KEPT];
	uint64_t                fSurfKeptBytes;
	struct gpu_surf_kept *  fSurfSmallKept;
	uint64_t                fSurfSmallKeptBytes;
	bool                    fIsCompositor;          /* r796: backboardd 合成器免队列背压，优先保 120Hz */
	bool                    fIsNonGameSystem;       /* r912 K43A: compositor/replayd/media/aperture excluded from 3D game */
	bool                    fIsK44BExempt;          /* r915 K44B: backboardd/SpringBoard exempt from TASK_POLICY_GPU_DENY */
	uint64_t                fK44BLastDenyAbs;       /* r915 K44B: last GPU_DENY submit timestamp (mach_absolute_time) */
	char                    fProcName[32];          /* r818: 客户端进程名，用于 SMMU fault 零开销溯源 */
	uint32_t                fAppFenceRing[2];       /* r796: 非合成器客户端最多 2 笔在途 GPU 队列背压 */
	uint32_t                fInFlightSubmits;       /* r892 K29A: 本客户端独立在途 submit 计数，私有 BO 免被他进程提交误杀 */
	uint32_t                fLastFence;             /* r892 K29A: 本客户端最近一次成功入队 fence */
	bool                    fUsedDirect;            /* 本客户端是否使用过 AdrenoZero-Direct 租约，退出时瞬间归还防泄漏 */
	HakiosGPUUserClient *   fClientNext;
	bool                    fClientLinked;

	struct gpu_buffer * buffer(uint32_t handle);
	struct gpu_buffer * newBuffer(IOMemoryDescriptor * memory, uint64_t from, uint64_t size, uint32_t flags,
	    uint32_t * handle, bool coherent = false, const struct gpu_map_seg * preSegs = NULL, uint32_t preCount = 0u,
	    bool writableTail = false);
	void freeBuffer(struct gpu_buffer * b, bool immediate = false);
	bool keep(IOMemoryDescriptor * memory, uint8_t * kernel, uint64_t address, uint64_t size, uint32_t flags, bool coherent);
	void dropKept(struct gpu_kept * k);
	bool keepChunkedLocked(IOMemoryDescriptor * memory, uint64_t address, uint64_t size, uint32_t flags, bool coherent, bool respectGrace);
	void dropChunkKeptLocked(struct gpu_kept * k);
	bool keepSurfIova(IOMemoryDescriptor * backing, uint64_t backingOff, uint64_t address, uint64_t size, bool coherent);
	bool takeSurfIova(IOMemoryDescriptor * backing, uint64_t backingOff, uint64_t size, bool coherent, uint64_t * outAddress);
	void dropSurfKept(struct gpu_surf_kept * k);
	void dropSurfSmallKept(struct gpu_surf_kept * k);
	uint64_t purgeAllKept(void);
	uint64_t purgeGemKeptOnlyLocked(void);
	void unlinkClientLocked(void);
	static uint64_t purgeAllClientsGemKeptLocked(void);
	static uint64_t purgeAllClientsKeptLocked(void);
	static bool globalKeptPushLocked(struct gpu_kept * k);
	static bool globalKeptTakeLocked(uint64_t size, uint64_t maxReuse, uint32_t flags, bool coherent, uint64_t now, uint64_t maxAge, struct gpu_kept * out);
	static bool globalKeptTryPushNoEvictLocked(struct gpu_kept * k);
	static uint64_t globalKeptPurgeLocked(void);
public:
	static bool k60HasCachedBytesLocked(void);
	static __attribute__((noinline)) HAKIOS_R955_K60_NOFP uint64_t k60ReclaimIdleLocked(uint64_t now, uint32_t tier, bool darkSweep, bool * moreOut);
protected:
	void keptAccountAddLocked(uint64_t size);
	void keptAccountSubLocked(uint64_t size);
	void keptAccountResetLocked(void);
	__attribute__((noinline)) HAKIOS_K45_NOFP
	void spillDonateIdleLocked(uint64_t now);
	void reap(bool ignoreGrace = false, bool softOnly = false);
	IOReturn gemNew(struct msm_gem_new * request);
	IOReturn surfaceBuffer(struct hakios_surface * request);
	IOReturn userBuffer(struct hakios_user_memory * request);
	IOReturn gemInfo(struct msm_gem_info * request);
	IOReturn submit(struct msm_gem_submit * request);
	IOReturn show(const struct hakios_show * request);

public:
	static void diagIova(uint64_t far);
	static void dumpIova(const char * tag, uint64_t iova, uint32_t beforeDw, uint32_t afterDw);
	virtual bool initWithTask(task_t owningTask, void * securityID, UInt32 type, OSDictionary * properties) APPLE_KEXT_OVERRIDE;
	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
	virtual IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	virtual void free(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn clientMemoryForType(UInt32 type, IOOptionBits * options, IOMemoryDescriptor ** memory) APPLE_KEXT_OVERRIDE;
	virtual IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments * args,
	    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(HakiosGPUUserClient, IOUserClient);

static HakiosGPUUserClient * gGPUClients;

/* r819: 256 槽近期 SMMU unmap 带时间戳环形记录，配合 5s SMMU 巡检精准抓获开局最后 1 次 fault 归属 */
#define GPU_UNMAP_RING 256u
struct gpu_unmap_rec {
	uint64_t address;
	uint64_t size;
	uint64_t unmap_abs;
	uint32_t fence;
	uint32_t tag;   /* 1=freeBuffer 2=reap 3=dropKept 4=dropSurfKept */
	char     proc[20];
};
static struct gpu_unmap_rec gRecentUnmaps[GPU_UNMAP_RING];
static uint32_t gRecentUnmapHead;

static inline void
gpuRecordUnmapLocked(uint64_t addr, uint64_t size, uint32_t fence, uint32_t tag, const char * proc)
{
	struct gpu_unmap_rec * r = &gRecentUnmaps[gRecentUnmapHead++ % GPU_UNMAP_RING];
	r->address = addr;
	r->size = size;
	r->unmap_abs = mach_absolute_time();
	r->fence = fence;
	r->tag = tag;
	strlcpy(r->proc, proc ? proc : "?", sizeof(r->proc));
}

void
HakiosGPUUserClient::diagIova(uint64_t far)
{
	const bool alreadyHeld = (__atomic_load_n(&gGPUReportLockOwner, __ATOMIC_ACQUIRE) == current_thread());
	if (!alreadyHeld) {
		if (gGPULock == NULL || !IOLockTryLock(gGPULock)) {
			IOLog("HakiosGPU: iova-diag far=%#llx lock=busy\n", far);
			return;
		}
	}
	bool found = false;
	bool hitRecent = false;
	for (HakiosGPUUserClient * c = gGPUClients; c != NULL && !found; c = c->fClientNext) {
		if (c->fBuffers != NULL) {
			uint32_t end = c->fMaxBufferEnd <= GPU_BUFFERS ? c->fMaxBufferEnd : GPU_BUFFERS;
			for (uint32_t i = 0; i < end; i++) {
				struct gpu_buffer * b = &c->fBuffers[i];
				if (b->memory != NULL && far >= b->address && far < b->address + b->size) {
					IOLog("HakiosGPU: iova-diag far=%#llx HIT active proc=%s h=%u base=%#llx sz=%llu surf=%d cli=%d coh=%d fence=%u\n",
					    far, c->fProcName, i + 1u, b->address, b->size,
					    b->surface != NULL ? 1 : 0, b->client ? 1 : 0, b->coherent ? 1 : 0, b->fence);
					found = true;
					break;
				}
			}
		}
		if (!found && c->fLeft != NULL) {
			for (uint32_t i = 0; i < c->fLeftCount; i++) {
				struct gpu_left * l = &c->fLeft[i];
				if (far >= l->address && far < l->address + l->size) {
					IOLog("HakiosGPU: iova-diag far=%#llx HIT fLeft proc=%s base=%#llx sz=%llu surf=%d cli=%d fence=%u\n",
					    far, c->fProcName, l->address, l->size,
					    l->surface != NULL ? 1 : 0, l->client ? 1 : 0, l->fence);
					found = true;
					break;
				}
			}
		}
		if (!found && c->fKept != NULL) {
			for (uint32_t i = 0; i < GPU_KEPT; i++) {
				struct gpu_kept * k = &c->fKept[i];
				if (k->memory != NULL && far >= k->address && far < k->address + k->size) {
					IOLog("HakiosGPU: iova-diag far=%#llx HIT fKept proc=%s base=%#llx sz=%llu\n",
					    far, c->fProcName, k->address, k->size);
					found = true;
					break;
				}
			}
		}
		if (!found) {
			for (uint32_t i = 0; i < GPU_K38_CHUNK_KEPT_SLOTS; i++) {
				struct gpu_kept * k = &c->fChunkKept[i];
				if (k->memory != NULL && far >= k->address && far < k->address + k->size) {
					IOLog("HakiosGPU: iova-diag far=%#llx HIT fChunkKept proc=%s base=%#llx sz=%llu\n",
					    far, c->fProcName, k->address, k->size);
					found = true;
					break;
				}
			}
		}
		if (!found) {
			for (uint32_t i = 0; i < GPU_SURF_KEPT; i++) {
				struct gpu_surf_kept * k = &c->fSurfKept[i];
				if (k->backing != NULL && far >= k->address && far < k->address + k->size) {
					IOLog("HakiosGPU: iova-diag far=%#llx HIT fSurfKept proc=%s base=%#llx sz=%llu\n",
					    far, c->fProcName, k->address, k->size);
					found = true;
					break;
				}
			}
		}
		if (!found && c->fSurfSmallKept != NULL) {
			for (uint32_t i = 0; i < GPU_SURF_SMALL_KEPT; i++) {
				struct gpu_surf_kept * k = &c->fSurfSmallKept[i];
				if (k->backing != NULL && far >= k->address && far < k->address + k->size) {
					IOLog("HakiosGPU: iova-diag far=%#llx HIT fSurfSmallKept proc=%s base=%#llx sz=%llu\n",
					    far, c->fProcName, k->address, k->size);
					found = true;
					break;
				}
			}
		}
	}
	if (!found) {
		for (uint32_t i = 0; i < GPU_GLOBAL_KEPT; i++) {
			struct gpu_kept * k = &gGPUGlobalKept[i];
			if (k->memory != NULL && far >= k->address && far < k->address + k->size) {
				IOLog("HakiosGPU: iova-diag far=%#llx HIT gGlobalKept base=%#llx sz=%llu\n",
				    far, k->address, k->size);
				found = true;
				break;
			}
		}
	}
	if (!found) {
		uint32_t head = gRecentUnmapHead;
		uint64_t nowAbs = mach_absolute_time();
		for (uint32_t n = 0; n < GPU_UNMAP_RING; n++) {
			uint32_t idx = (head - 1u - n) % GPU_UNMAP_RING;
			struct gpu_unmap_rec * r = &gRecentUnmaps[idx];
			if (r->size != 0 && far >= r->address && far < r->address + r->size) {
				uint64_t ageNs = 0ULL;
				if (nowAbs > r->unmap_abs) {
					absolutetime_to_nanoseconds(nowAbs - r->unmap_abs, &ageNs);
				}
				IOLog("HakiosGPU: iova-diag far=%#llx HIT recent-unmap[%u] proc=%s base=%#llx sz=%llu age_ms=%llu fence=%u tag=%u\n",
				    far, n, r->proc, r->address, r->size, ageNs / NSEC_PER_MSEC, r->fence, r->tag);
				hitRecent = true;
				break;
			}
		}
	}
	if (!found) {
		uint64_t bestPrevDelta = ~0ULL;
		uint64_t prevBase = 0ULL, prevSz = 0ULL;
		uint32_t prevH = 0u, prevFence = 0u;
		int prevSurf = 0, prevCli = 0;
		const char * prevProc = "?";
		uint64_t bestNextGap = ~0ULL;
		uint64_t nextBase = 0ULL, nextSz = 0ULL;
		const char * nextProc = "?";
		for (HakiosGPUUserClient * c = gGPUClients; c != NULL; c = c->fClientNext) {
			if (c->fBuffers == NULL) {
				continue;
			}
			uint32_t end = c->fMaxBufferEnd <= GPU_BUFFERS ? c->fMaxBufferEnd : GPU_BUFFERS;
			for (uint32_t i = 0; i < end; i++) {
				struct gpu_buffer * b = &c->fBuffers[i];
				if (b->memory == NULL || b->size == 0) {
					continue;
				}
				uint64_t bend = b->address + b->size;
				if (bend <= far && (far - bend) < bestPrevDelta) {
					bestPrevDelta = far - bend;
					prevBase = b->address;
					prevSz = b->size;
					prevH = i + 1u;
					prevFence = b->fence;
					prevSurf = b->surface != NULL ? 1 : 0;
					prevCli = b->client ? 1 : 0;
					prevProc = c->fProcName;
				} else if (b->address > far && (b->address - far) < bestNextGap) {
					bestNextGap = b->address - far;
					nextBase = b->address;
					nextSz = b->size;
					nextProc = c->fProcName;
				}
			}
		}
		IOLog("HakiosGPU: iova-diag far=%#llx %s (last_fence=%u) prev=[%s h=%u base=%#llx sz=%llu +delta=%#llx surf=%d cli=%d f=%u] next=[%s base=%#llx sz=%llu -gap=%#llx]\n",
		    far, hitRecent ? "NEIGHBORS" : "NOT_FOUND", hakios_gpu_last(),
		    prevProc, prevH, prevBase, prevSz, bestPrevDelta, prevSurf, prevCli, prevFence,
		    nextProc, nextBase, nextSz, bestNextGap);
	}
	if (!alreadyHeld) {
		IOLockUnlock(gGPULock);
	}
}

/* r849: 挂死瞬间 32-DWORD PM4 机器码黑匣子转储（直接经 IOMemoryDescriptor::readBytes 零风险读出 IB1/IB2 原文） */
void
HakiosGPUUserClient::dumpIova(const char * tag, uint64_t iova, uint32_t beforeDw, uint32_t afterDw)
{
	if (iova == 0ULL) {
		return;
	}
	const bool alreadyHeld = (__atomic_load_n(&gGPUReportLockOwner, __ATOMIC_ACQUIRE) == current_thread());
	if (!alreadyHeld) {
		if (gGPULock == NULL || !IOLockTryLock(gGPULock)) {
			IOLog("HakiosGPU: dump-%s iova=%#llx lock=busy\n", tag ? tag : "?", iova);
			return;
		}
	}
	bool found = false;
	for (HakiosGPUUserClient * c = gGPUClients; c != NULL && !found; c = c->fClientNext) {
		if (c->fBuffers == NULL) {
			continue;
		}
		uint32_t end = c->fMaxBufferEnd <= GPU_BUFFERS ? c->fMaxBufferEnd : GPU_BUFFERS;
		for (uint32_t i = 0; i < end; i++) {
			struct gpu_buffer * b = &c->fBuffers[i];
			if (b->memory == NULL || b->size == 0 || iova < b->address || iova >= b->address + b->size) {
				continue;
			}
			found = true;
			const uint64_t curOff = (iova - b->address) & ~3ULL;
			const uint64_t backBytes = (uint64_t)beforeDw * 4ULL;
			const uint64_t fwdBytes = (uint64_t)afterDw * 4ULL;
			const uint64_t startOff = (curOff > backBytes) ? (curOff - backBytes) : 0ULL;
			uint64_t endOff = curOff + fwdBytes;
			if (endOff > b->size) {
				endOff = b->size & ~3ULL;
			}
			if (endOff <= startOff) {
				IOLog("HakiosGPU: dump-%s proc=%s h=%u base=%#llx sz=%llu off=%#llx (empty)\n",
				    tag ? tag : "?", c->fProcName, i + 1u, b->address, b->size, curOff);
				break;
			}
			uint64_t bytes = endOff - startOff;
			if (bytes > 256ULL) {
				bytes = 256ULL;
			}
			uint32_t words[64];
			bzero(words, sizeof(words));
			const IOByteCount got = b->memory->readBytes((IOByteCount)startOff, words, (IOByteCount)bytes);
			const uint32_t nw = (uint32_t)(got / 4u);
			IOLog("HakiosGPU: dump-%s proc=%s h=%u base=%#llx sz=%llu off=%#llx cur_iova=%#llx got_dw=%u\n",
			    tag ? tag : "?", c->fProcName, i + 1u, b->address, b->size, curOff, iova, nw);
			for (uint32_t k = 0; k < nw; k += 8u) {
				const uint64_t rowIova = b->address + startOff + (uint64_t)k * 4ULL;
				IOLog("HakiosGPU:   %s@%#llx: %08x %08x %08x %08x %08x %08x %08x %08x\n",
				    tag ? tag : "?", rowIova,
				    k + 0u < nw ? words[k + 0u] : 0u, k + 1u < nw ? words[k + 1u] : 0u,
				    k + 2u < nw ? words[k + 2u] : 0u, k + 3u < nw ? words[k + 3u] : 0u,
				    k + 4u < nw ? words[k + 4u] : 0u, k + 5u < nw ? words[k + 5u] : 0u,
				    k + 6u < nw ? words[k + 6u] : 0u, k + 7u < nw ? words[k + 7u] : 0u);
			}
			break;
		}
	}
	if (!found) {
		IOLog("HakiosGPU: dump-%s iova=%#llx NOT_IN_ACTIVE_BUFFERS\n", tag ? tag : "?", iova);
	}
	if (!alreadyHeld) {
		IOLockUnlock(gGPULock);
	}
}

extern "C" void
hakios_gpu_diag_iova(uint64_t far)
{
	HakiosGPUUserClient::diagIova(far);
}

extern "C" void
hakios_gpu_dump_iova(const char * tag, uint64_t iova, uint32_t beforeDw, uint32_t afterDw)
{
	HakiosGPUUserClient::dumpIova(tag, iova, beforeDw, afterDw);
}

bool
HakiosGPUUserClient::initWithTask(task_t owningTask, void * securityID, UInt32 type, OSDictionary * properties)
{
	if (!IOUserClient::initWithTask(owningTask, securityID, type, properties)) {
		return false;
	}
	fTask = owningTask;
	return true;
}

bool
HakiosGPUUserClient::start(IOService * provider)
{
	if (!hakios_gpu_ready() || gpuIsQuiescingOrStopped() || !IOUserClient::start(provider)) {
		return false;
	}
	fBuffers = IONewZero(struct gpu_buffer, GPU_BUFFERS);
	if (fBuffers == NULL) {
		return false;
	}
	char procName[32] = "";
	proc_selfname(procName, sizeof(procName));
	strlcpy(fProcName, procName, sizeof(fProcName));
	fIsCompositor = (strcmp(procName, "backboardd") == 0);
	fIsNonGameSystem = hakios_k43_is_nongame_system_proc(procName) || hakios_k55_is_nongame_proc(procName);
	fIsK44BExempt = fIsCompositor || hakios_k44b_is_exempt_proc(procName);
	fK44BLastDenyAbs = 0ULL;
	fAppFenceRing[0] = fAppFenceRing[1] = 0u;
	fInFlightSubmits = 0u;
	fLastFence = 0u;
	fLeft = IONewZero(struct gpu_left, GPU_LEFT);
	if (fLeft == NULL) {
		IODelete(fBuffers, struct gpu_buffer, GPU_BUFFERS);
		fBuffers = NULL;
		return false;
	}
	fKept = IONewZero(struct gpu_kept, GPU_KEPT);
	if (fKept == NULL) {
		IODelete(fLeft, struct gpu_left, GPU_LEFT);
		fLeft = NULL;
		IODelete(fBuffers, struct gpu_buffer, GPU_BUFFERS);
		fBuffers = NULL;
		return false;
	}
	fSurfSmallKept = IONewZero(struct gpu_surf_kept, GPU_SURF_SMALL_KEPT);
	if (fSurfSmallKept == NULL) {
		IODelete(fKept, struct gpu_kept, GPU_KEPT);
		fKept = NULL;
		IODelete(fLeft, struct gpu_left, GPU_LEFT);
		fLeft = NULL;
		IODelete(fBuffers, struct gpu_buffer, GPU_BUFFERS);
		fBuffers = NULL;
		return false;
	}
	if (gGPULock != NULL) {
		IOLockLock(gGPULock);
		fClientNext = gGPUClients;
		gGPUClients = this;
		fClientLinked = true;
		IOLockUnlock(gGPULock);
	}
	return true;
}

void
HakiosGPUUserClient::unlinkClientLocked(void)
{
	if (!fClientLinked) {
		return;
	}
	for (HakiosGPUUserClient ** pp = &gGPUClients; *pp != NULL; pp = &(*pp)->fClientNext) {
		if (*pp == this) {
			*pp = fClientNext;
			break;
		}
	}
	fClientNext = NULL;
	fClientLinked = false;
}

bool
HakiosGPUUserClient::globalKeptPushLocked(struct gpu_kept * k)
{
	if (gGPUK34GKept == 0u || gGPUKeep == 0u || gpuIsQuiescingOrStopped() || !hakios_gpu_ready() ||
	    k == NULL || k->memory == NULL || k->kernel == NULL ||
	    k->size < GPU_KEEP_FROM || k->size > GPU_GLOBAL_KEPT_MAX_OBJ ||
	    OSDynamicCast(IOBufferMemoryDescriptor, k->memory) == NULL) {
		return false;
	}
	const uint64_t size = k->size;
	struct gpu_kept * place = NULL;
	for (;;) {
		struct gpu_kept * oldest = NULL;
		place = NULL;
		for (uint32_t i = 0; i < GPU_GLOBAL_KEPT; i++) {
			if (gGPUGlobalKept[i].memory == NULL) {
				if (place == NULL) {
					place = &gGPUGlobalKept[i];
				}
			} else if (oldest == NULL || gGPUGlobalKept[i].since < oldest->since) {
				oldest = &gGPUGlobalKept[i];
			}
		}
		if (place != NULL && gGPUGlobalKeptBytes + size <= GPU_GLOBAL_KEPT_MAX_BYTES) {
			break;
		}
		if (oldest == NULL) {
			return false;
		}
		const uint64_t evSz = oldest->size;
		if (hakios_gpu_ready()) {
			gpuRecordUnmapLocked(oldest->address, evSz, 0u, 6u, "gkept");
			hakios_gpu_unmap(oldest->address, evSz);
			hakios_gpu_address_free(oldest->address, evSz);
		}
		gpuDeferReleaseMemLocked(oldest->memory);
		oldest->memory = NULL;
		gGPUGlobalKeptBytes = (gGPUGlobalKeptBytes >= evSz) ? (gGPUGlobalKeptBytes - evSz) : 0ULL;
	}
	*place = *k;
	place->since = mach_absolute_time();
	gGPUGlobalKeptBytes += size;
	__atomic_fetch_add(&gGPUK34GKeptDonate, 1ULL, __ATOMIC_RELAXED);
	k->memory = NULL;
	return true;
}

/* R916-K45C: Strictly zero-eviction push into gGPUGlobalKept (0 hakios_gpu_unmap / 0 TLBIASID). */
bool
HakiosGPUUserClient::globalKeptTryPushNoEvictLocked(struct gpu_kept * k)
{
	if (gGPUK34GKept == 0u || gGPUKeep == 0u || gpuIsQuiescingOrStopped() || !hakios_gpu_ready() ||
	    k == NULL || k->memory == NULL || k->kernel == NULL ||
	    k->size < GPU_KEEP_FROM || k->size > GPU_GLOBAL_KEPT_MAX_OBJ ||
	    OSDynamicCast(IOBufferMemoryDescriptor, k->memory) == NULL) {
		return false;
	}
	const uint64_t size = k->size;
	if (gGPUGlobalKeptBytes + size > GPU_GLOBAL_KEPT_MAX_BYTES) {
		return false;
	}
	struct gpu_kept * place = NULL;
	for (uint32_t i = 0; i < GPU_GLOBAL_KEPT; i++) {
		if (gGPUGlobalKept[i].memory == NULL) {
			place = &gGPUGlobalKept[i];
			break;
		}
	}
	if (place == NULL) {
		return false;
	}
	*place = *k;
	place->since = mach_absolute_time();
	gGPUGlobalKeptBytes += size;
	__atomic_fetch_add(&gGPUK34GKeptDonate, 1ULL, __ATOMIC_RELAXED);
	k->memory = NULL;
	return true;
}

bool
HakiosGPUUserClient::globalKeptTakeLocked(uint64_t size, uint64_t maxReuse, uint32_t flags,
    bool coherent, uint64_t now, uint64_t maxAge, struct gpu_kept * out)
{
	if (gGPUK34GKept == 0u || gGPUKeep == 0u || out == NULL || gGPUGlobalKeptBytes == 0ULL) {
		return false;
	}
	struct gpu_kept * found = NULL;
	struct gpu_kept * approx = NULL;
	bool anyExpired = false;
	const bool canBatch = (hakios_gpu_unmap_notlb != NULL && hakios_gpu_tlb_flush != NULL);
	for (uint32_t i = 0; i < GPU_GLOBAL_KEPT; i++) {
		struct gpu_kept * k = &gGPUGlobalKept[i];
		if (k->memory == NULL) {
			continue;
		}
		if (now > k->since && now - k->since > maxAge) {
			if (hakios_gpu_ready()) {
				gpuRecordUnmapLocked(k->address, k->size, 0u, 6u, "gkept-exp");
				if (canBatch) {
					hakios_gpu_unmap_notlb(k->address, k->size);
					anyExpired = true;
				} else {
					hakios_gpu_unmap(k->address, k->size);
					hakios_gpu_address_free(k->address, k->size);
					gpuDeferReleaseMemLocked(k->memory);
					gGPUGlobalKeptBytes = (gGPUGlobalKeptBytes >= k->size) ? (gGPUGlobalKeptBytes - k->size) : 0ULL;
					k->memory = NULL;
				}
			} else {
				gpuDeferReleaseMemLocked(k->memory);
				gGPUGlobalKeptBytes = (gGPUGlobalKeptBytes >= k->size) ? (gGPUGlobalKeptBytes - k->size) : 0ULL;
				k->memory = NULL;
			}
			continue;
		}
		if (k->flags != flags || k->coherent != coherent) {
			continue;
		}
		if (k->size == size) {
			if (found == NULL || k->since > found->since) {
				found = k;
			}
		} else if (found == NULL && k->size > size && k->size <= maxReuse) {
			if (approx == NULL || k->size < approx->size || (k->size == approx->size && k->since > approx->since)) {
				approx = k;
			}
		}
	}
	if (anyExpired) {
		hakios_gpu_tlb_flush();
		for (uint32_t i = 0; i < GPU_GLOBAL_KEPT; i++) {
			struct gpu_kept * k = &gGPUGlobalKept[i];
			if (k->memory != NULL && now > k->since && now - k->since > maxAge) {
				hakios_gpu_address_free(k->address, k->size);
				gpuDeferReleaseMemLocked(k->memory);
				gGPUGlobalKeptBytes = (gGPUGlobalKeptBytes >= k->size) ? (gGPUGlobalKeptBytes - k->size) : 0ULL;
				k->memory = NULL;
			}
		}
	}
	if (found == NULL) {
		found = approx;
	}
	if (found == NULL) {
		return false;
	}
	*out = *found;
	gGPUGlobalKeptBytes = (gGPUGlobalKeptBytes >= found->size) ? (gGPUGlobalKeptBytes - found->size) : 0ULL;
	found->memory = NULL;
	return true;
}

static uint64_t
gpuGlobalKeptPurgeLocked(void)
{
	uint64_t freed = 0ULL;
	const bool gpuReady = hakios_gpu_ready();
	const bool canBatch = gpuReady && (hakios_gpu_unmap_notlb != NULL && hakios_gpu_tlb_flush != NULL);
	bool anyUnmapped = false;
	if (canBatch) {
		for (uint32_t i = 0; i < GPU_GLOBAL_KEPT; i++) {
			struct gpu_kept * k = &gGPUGlobalKept[i];
			if (k->memory != NULL) {
				gpuRecordUnmapLocked(k->address, k->size, 0u, 6u, "gkept-purge");
				hakios_gpu_unmap_notlb(k->address, k->size);
				anyUnmapped = true;
			}
		}
		if (anyUnmapped) {
			hakios_gpu_tlb_flush();
		}
	}
	for (uint32_t i = 0; i < GPU_GLOBAL_KEPT; i++) {
		struct gpu_kept * k = &gGPUGlobalKept[i];
		if (k->memory != NULL) {
			freed += k->size;
			if (gpuReady) {
				if (!canBatch) {
					gpuRecordUnmapLocked(k->address, k->size, 0u, 6u, "gkept-purge");
					hakios_gpu_unmap(k->address, k->size);
				}
				hakios_gpu_address_free(k->address, k->size);
			}
			gpuDeferReleaseMemLocked(k->memory);
			k->memory = NULL;
		}
	}
	gGPUGlobalKeptBytes = 0ULL;
	return freed;
}

uint64_t
HakiosGPUUserClient::globalKeptPurgeLocked(void)
{
	return gpuGlobalKeptPurgeLocked();
}

uint64_t
HakiosGPUUserClient::purgeGemKeptOnlyLocked(void)
{
	uint64_t freed = 0ULL;
	const bool gpuReady = hakios_gpu_ready();
	const bool canBatch = gpuReady && (hakios_gpu_unmap_notlb != NULL && hakios_gpu_tlb_flush != NULL);
	bool anyUnmapped = false;
	if (canBatch) {
		if (fKept != NULL) {
			for (uint32_t i = 0; i < GPU_KEPT; i++) {
				if (fKept[i].memory != NULL) {
					gpuRecordUnmapLocked(fKept[i].address, fKept[i].size, 0u, 3u, fProcName);
					hakios_gpu_unmap_notlb(fKept[i].address, fKept[i].size);
					anyUnmapped = true;
				}
			}
		}
		for (uint32_t i = 0; i < GPU_K38_CHUNK_KEPT_SLOTS; i++) {
			if (fChunkKept[i].memory != NULL) {
				gpuRecordUnmapLocked(fChunkKept[i].address, fChunkKept[i].size, 0u, 3u, fProcName);
				hakios_gpu_unmap_notlb(fChunkKept[i].address, fChunkKept[i].size);
				anyUnmapped = true;
			}
		}
		if (anyUnmapped) {
			hakios_gpu_tlb_flush();
		}
	}
	if (fKept != NULL) {
		for (uint32_t i = 0; i < GPU_KEPT; i++) {
			if (fKept[i].memory != NULL) {
				freed += fKept[i].size;
				if (canBatch) {
					hakios_gpu_address_free(fKept[i].address, fKept[i].size);
					gpuDeferReleaseMemLocked(fKept[i].memory);
					fKept[i].memory = NULL;
					keptAccountSubLocked(fKept[i].size);
				} else {
					dropKept(&fKept[i]);
				}
			}
		}
		keptAccountResetLocked();
	}
	for (uint32_t i = 0; i < GPU_K38_CHUNK_KEPT_SLOTS; i++) {
		if (fChunkKept[i].memory != NULL) {
			freed += fChunkKept[i].size;
			if (canBatch) {
				hakios_gpu_address_free(fChunkKept[i].address, fChunkKept[i].size);
				gpuDeferReleaseMemLocked(fChunkKept[i].memory);
				fChunkKept[i].memory = NULL;
				fChunkKeptBytes = (fChunkKeptBytes >= fChunkKept[i].size) ? (fChunkKeptBytes - fChunkKept[i].size) : 0ULL;
			} else {
				dropChunkKeptLocked(&fChunkKept[i]);
			}
		}
	}
	fChunkKeptBytes = 0ULL;
	return freed;
}

uint64_t
HakiosGPUUserClient::purgeAllClientsGemKeptLocked(void)
{
	uint64_t total = globalKeptPurgeLocked();
	for (HakiosGPUUserClient * c = gGPUClients; c != NULL; c = c->fClientNext) {
		total += c->purgeGemKeptOnlyLocked();
	}
	return total;
}

uint64_t
HakiosGPUUserClient::purgeAllClientsKeptLocked(void)
{
	uint64_t total = globalKeptPurgeLocked();

	for (HakiosGPUUserClient * c = gGPUClients; c != NULL; c = c->fClientNext) {
		c->reap(true);
		total += c->purgeAllKept();
	}
	return total;
}

bool
HakiosGPUUserClient::k60HasCachedBytesLocked(void)
{
	if (gGPUGlobalKeptBytes > 0ULL) {
		return true;
	}
	for (HakiosGPUUserClient * c = gGPUClients; c != NULL; c = c->fClientNext) {
		if (c->fKeptBytes > 0ULL || c->fChunkKeptBytes > 0ULL ||
		    c->fSurfKeptBytes > 0ULL || c->fSurfSmallKeptBytes > 0ULL) {
			return true;
		}
	}
	return false;
}

/* With gGPULock held: bounded (<=16 entries/pass) 2-pass batch SMMU unmap + deferred release. */
__attribute__((noinline)) HAKIOS_R955_K60_NOFP uint64_t
HakiosGPUUserClient::k60ReclaimIdleLocked(uint64_t now, uint32_t tier, bool darkSweep, bool * moreOut)
{
	if (moreOut != NULL) {
		*moreOut = false;
	}
	if (!hakios_gpu_ready() || gpuIsQuiescingOrStopped()) {
		return 0ULL;
	}
	const struct hakios_r955_k60_reclaim_policy pol = hakios_r955_k60_select_policy(tier, darkSweep);
	uint64_t gkeptTtl = 0ULL, fgKeptTtl = 0ULL, bgKeptTtl = 0ULL, chunkTtl = 0ULL;
	uint64_t fgSurfTtl = 0ULL, bgSurfTtl = 0ULL;
	nanoseconds_to_absolutetime((uint64_t)pol.gkept_ttl_ms * NSEC_PER_MSEC, &gkeptTtl);
	nanoseconds_to_absolutetime((uint64_t)pol.fg_kept_ttl_ms * NSEC_PER_MSEC, &fgKeptTtl);
	nanoseconds_to_absolutetime((uint64_t)pol.bg_kept_ttl_ms * NSEC_PER_MSEC, &bgKeptTtl);
	nanoseconds_to_absolutetime((uint64_t)pol.chunk_ttl_ms * NSEC_PER_MSEC, &chunkTtl);
	nanoseconds_to_absolutetime((uint64_t)pol.fg_surf_ttl_ms * NSEC_PER_MSEC, &fgSurfTtl);
	nanoseconds_to_absolutetime((uint64_t)pol.bg_surf_ttl_ms * NSEC_PER_MSEC, &bgSurfTtl);

	const bool canBatch = (hakios_gpu_unmap_notlb != NULL && hakios_gpu_tlb_flush != NULL);
	uint64_t batchAddr[HAKIOS_R955_K60_GPU_BATCH_MAX] __attribute__((uninitialized));
	uint64_t batchSize[HAKIOS_R955_K60_GPU_BATCH_MAX] __attribute__((uninitialized));
	uint32_t nBatch = 0u;
	uint64_t freed = 0ULL;

	/* 1. Global kept pool (expired or over cap) */
	for (uint32_t i = 0u; i < GPU_GLOBAL_KEPT; i++) {
		struct gpu_kept * k = &gGPUGlobalKept[i];
		if (k->memory == NULL) {
			continue;
		}
		const bool expired = (now >= k->since && (now - k->since) >= gkeptTtl);
		const bool overCap = (gGPUGlobalKeptBytes > pol.gkept_cap_bytes);
		if (!expired && !overCap) {
			continue;
		}
		if (nBatch >= HAKIOS_R955_K60_GPU_BATCH_MAX) {
			if (moreOut != NULL) *moreOut = true;
			goto flush_batch;
		}
		const uint64_t sz = k->size;
		if (canBatch) {
			hakios_gpu_unmap_notlb(k->address, sz);
			batchAddr[nBatch] = k->address;
			batchSize[nBatch] = sz;
			nBatch++;
		} else {
			hakios_gpu_unmap(k->address, sz);
			hakios_gpu_address_free(k->address, sz);
			nBatch++;
		}
		gpuDeferReleaseMemLocked(k->memory);
		k->memory = NULL;
		gGPUGlobalKeptBytes = (gGPUGlobalKeptBytes >= sz) ? (gGPUGlobalKeptBytes - sz) : 0ULL;
		freed += sz;
	}

	/* 2. Per-client fKept, fChunkKept, fSurfKept, fSurfSmallKept */
	for (HakiosGPUUserClient * c = gGPUClients; c != NULL; c = c->fClientNext) {
		const bool isBg = (!c->fIsCompositor && c->fTask != NULL && task_is_gpu_denied(c->fTask) != 0);
		const uint64_t kTtl = isBg ? bgKeptTtl : fgKeptTtl;
		const uint64_t sTtl = isBg ? bgSurfTtl : fgSurfTtl;
		if (c->fKept != NULL && c->fKeptBytes > 0ULL) {
			for (uint32_t i = 0u; i < GPU_KEPT; i++) {
				struct gpu_kept * k = &c->fKept[i];
				if (k->memory == NULL || now < k->since || (now - k->since) < kTtl) {
					continue;
				}
				if (nBatch >= HAKIOS_R955_K60_GPU_BATCH_MAX) {
					if (moreOut != NULL) *moreOut = true;
					goto flush_batch;
				}
				const uint64_t sz = k->size;
				gpuRecordUnmapLocked(k->address, sz, 0u, 3u, c->fProcName);
				if (canBatch) {
					hakios_gpu_unmap_notlb(k->address, sz);
					batchAddr[nBatch] = k->address;
					batchSize[nBatch] = sz;
					nBatch++;
				} else {
					hakios_gpu_unmap(k->address, sz);
					hakios_gpu_address_free(k->address, sz);
					nBatch++;
				}
				gpuDeferReleaseMemLocked(k->memory);
				k->memory = NULL;
				c->keptAccountSubLocked(sz);
				freed += sz;
			}
		}
		if (c->fChunkKeptBytes > 0ULL) {
			for (uint32_t i = 0u; i < GPU_K38_CHUNK_KEPT_SLOTS; i++) {
				struct gpu_kept * k = &c->fChunkKept[i];
				if (k->memory == NULL || now < k->since || (now - k->since) < chunkTtl) {
					continue;
				}
				if (nBatch >= HAKIOS_R955_K60_GPU_BATCH_MAX) {
					if (moreOut != NULL) *moreOut = true;
					goto flush_batch;
				}
				const uint64_t sz = k->size;
				gpuRecordUnmapLocked(k->address, sz, 0u, 3u, c->fProcName);
				if (canBatch) {
					hakios_gpu_unmap_notlb(k->address, sz);
					batchAddr[nBatch] = k->address;
					batchSize[nBatch] = sz;
					nBatch++;
				} else {
					hakios_gpu_unmap(k->address, sz);
					hakios_gpu_address_free(k->address, sz);
					nBatch++;
				}
				gpuDeferReleaseMemLocked(k->memory);
				k->memory = NULL;
				c->fChunkKeptBytes = (c->fChunkKeptBytes >= sz) ? (c->fChunkKeptBytes - sz) : 0ULL;
				freed += sz;
			}
		}
		if (c->fSurfKeptBytes > 0ULL) {
			for (uint32_t i = 0u; i < GPU_SURF_KEPT; i++) {
				struct gpu_surf_kept * sk = &c->fSurfKept[i];
				if (sk->backing == NULL || now < sk->since || (now - sk->since) < sTtl) {
					continue;
				}
				if (nBatch >= HAKIOS_R955_K60_GPU_BATCH_MAX) {
					if (moreOut != NULL) *moreOut = true;
					goto flush_batch;
				}
				const uint64_t sz = sk->size;
				IOMemoryDescriptor * mem = sk->backing;
				gpuRecordUnmapLocked(sk->address, sz, 0u, 4u, c->fProcName);
				if (canBatch) {
					hakios_gpu_unmap_notlb(sk->address, sz);
					batchAddr[nBatch] = sk->address;
					batchSize[nBatch] = sz;
					nBatch++;
				} else {
					hakios_gpu_unmap(sk->address, sz);
					hakios_gpu_address_free(sk->address, sz);
					nBatch++;
				}
				sk->backing = NULL;
				c->fSurfKeptBytes = (c->fSurfKeptBytes >= sz) ? (c->fSurfKeptBytes - sz) : 0ULL;
				fuxi_r795_surf_pin_dec(&gGPUSurfPins, mem);
				gpuDeferReleaseMemLocked(mem);
				freed += sz;
			}
		}
		if (c->fSurfSmallKept != NULL && c->fSurfSmallKeptBytes > 0ULL) {
			for (uint32_t i = 0u; i < GPU_SURF_SMALL_KEPT; i++) {
				struct gpu_surf_kept * sk = &c->fSurfSmallKept[i];
				if (sk->backing == NULL || now < sk->since || (now - sk->since) < sTtl) {
					continue;
				}
				if (nBatch >= HAKIOS_R955_K60_GPU_BATCH_MAX) {
					if (moreOut != NULL) *moreOut = true;
					goto flush_batch;
				}
				const uint64_t sz = sk->size;
				IOMemoryDescriptor * mem = sk->backing;
				gpuRecordUnmapLocked(sk->address, sz, 0u, 5u, c->fProcName);
				if (canBatch) {
					hakios_gpu_unmap_notlb(sk->address, sz);
					batchAddr[nBatch] = sk->address;
					batchSize[nBatch] = sz;
					nBatch++;
				} else {
					hakios_gpu_unmap(sk->address, sz);
					hakios_gpu_address_free(sk->address, sz);
					nBatch++;
				}
				sk->backing = NULL;
				c->fSurfSmallKeptBytes = (c->fSurfSmallKeptBytes >= sz) ? (c->fSurfSmallKeptBytes - sz) : 0ULL;
				fuxi_r795_surf_pin_dec(&gGPUSurfPins, mem);
				gpuDeferReleaseMemLocked(mem);
				freed += sz;
			}
		}
	}

flush_batch:
	if (canBatch && nBatch > 0u) {
		hakios_gpu_tlb_flush();
		for (uint32_t bi = 0u; bi < nBatch; bi++) {
			hakios_gpu_address_free(batchAddr[bi], batchSize[bi]);
		}
	}
	return freed;
}

static bool
gpuK60HasCachedBytesBridgeLocked(void)
{
	return HakiosGPUUserClient::k60HasCachedBytesLocked();
}

static uint64_t
gpuK60ReclaimIdleBridgeLocked(uint64_t now, uint32_t tier, bool darkSweep, bool * moreOut)
{
	return HakiosGPUUserClient::k60ReclaimIdleLocked(now, tier, darkSweep, moreOut);
}

/*
 * With the lock held, and the GPU done with everything it has been given (`idle`). If it is
 * not -- it has stopped answering -- the buffer's memory stays the GPU's for good: it may yet be
 * written, and must not be somebody else's by then.
 */
void
HakiosGPUUserClient::freeBuffer(struct gpu_buffer * slot, bool immediate)
{
	/*
	 * gpuWait() below lets go of the lock: take the buffer out of its handle first and work on a copy, so that
	 * a second close of the same handle (or the client's closing) cannot free the same memory and address twice.
	 */
	struct gpu_buffer saved = *slot;
	struct gpu_buffer * b = &saved;

	slot->memory = NULL;
	slot->surface = NULL;
	slot->physList = NULL;
	slot->client = false;
	slot->directSlot = -1;
	while (fMaxBufferEnd > 0u && fBuffers[fMaxBufferEnd - 1u].memory == NULL) {
		fMaxBufferEnd--;
	}
	fBufferCount--;
	fBufferBytes -= b->size;
	/* 释放缓冲自身持有的物理段缓存引用（若 submit() 正在锁外刷缓存，其各自持有独立引用，零 UAF） */
	gpuPhysListRelease(b->physList);
	b->physList = NULL;

	const bool gpuReady = hakios_gpu_ready();
	const bool isPrivGem = (b->surface == NULL && !b->client && b->directSlot < 0);
	const uint32_t clientInFlight = __atomic_load_n(&fInFlightSubmits, __ATOMIC_ACQUIRE);
	uint32_t safeFence = b->fence;
	if (gpuReady && !immediate) {
		if (gGPUFastKeep != 0u && isPrivGem) {
			/* r892 K29A: 私有 GEM BO 仅本客户端持有 handle/IOVA，使用本客户端 fLastFence + fInFlightSubmits，
			 * 解除 120Hz backboardd/他进程提交对私有 BO FastKeep 的全局误杀；共享 IOSurface 仍严守全局 fence */
			if (fLastFence != 0u && (safeFence == 0u || (int32_t)(fLastFence - safeFence) > 0)) {
				safeFence = fLastFence;
			}
			if (clientInFlight != 0u) {
				const uint32_t baseLast = (fLastFence != 0u) ? fLastFence : hakios_gpu_last();
				safeFence = baseLast + 1u;
			}
		} else {
			const uint32_t last = hakios_gpu_last();
			if (last != 0u && (safeFence == 0u || (int32_t)(last - safeFence) > 0)) {
				safeFence = last;
			}
			if (__atomic_load_n(&gInFlightSubmits, __ATOMIC_ACQUIRE) != 0u) {
				safeFence = last + 1u;
			}
		}
	}
	bool busy = gpuReady && safeFence != 0u && !hakios_gpu_done(safeFence);
	/* r892 K29A + r887 K26-GPU-FastKeep: 已 100% 硬件完工 (!busy && clientInFlight==0) 的私有 GEM BO，
	 * 若 fKept 有空槽且无新鲜驱逐（0 提前拆 SMMU 页表），直接原地保活复用 */
	if (gGPUFastKeep != 0u && gGPUKeep != 0u && !busy && gpuReady && !gpuIsQuiescingOrStopped() &&
	    clientInFlight == 0u &&
	    isPrivGem && b->memory != NULL && fKept != NULL &&
	    (b->kernel != NULL || OSDynamicCast(IOBufferMemoryDescriptor, b->memory) != NULL)) {
		const uint64_t keptLimit = gpuKeptLimitBytes();
		const bool k45En = (gGPUK45Bucket != 0u);
		const bool isSmall = hakios_k45_is_small_bo(b->size);
		uint32_t tierSlots = GPU_KEPT;
		uint64_t tierMaxBytes = keptLimit;
		hakios_k45_kept_limits(k45En, keptLimit, isSmall, &tierSlots, &tierMaxBytes);
		if (b->size >= GPU_KEEP_FROM && b->size <= keptLimit / 4u && b->size <= tierMaxBytes) {
			bool hasFree = false;
			const uint64_t nowFk = mach_absolute_time();
			uint64_t graceFk = 0;
			nanoseconds_to_absolutetime((uint64_t)GPU_UNMAP_GRACE_MS * NSEC_PER_MSEC, &graceFk);
			uint64_t evictableBytes = 0;
			uint32_t evictableSlots = 0u;
			for (uint32_t fi = 0; fi < GPU_KEPT; fi++) {
				if (fKept[fi].memory == NULL) {
					hasFree = true;
				} else if (hakios_k45_tier_matches(k45En, isSmall, fKept[fi].size) &&
				    nowFk >= fKept[fi].since && (nowFk - fKept[fi].since) >= graceFk) {
					evictableBytes += fKept[fi].size;
					evictableSlots++;
				}
			}
			uint32_t curTierCount = k45En ? (isSmall ? fKeptSmallCount : fKeptLargeCount) : (fKeptSmallCount + fKeptLargeCount);
			uint64_t curTierBytes = k45En ? (isSmall ? fKeptSmallBytes : fKeptLargeBytes) : fKeptBytes;
			const bool directFit = hasFree && (curTierCount < tierSlots) &&
			    (curTierBytes + b->size <= tierMaxBytes) && (fKeptBytes + b->size <= keptLimit);
			const bool evictFit = (evictableSlots > 0u) && (curTierBytes + b->size <= tierMaxBytes + evictableBytes) &&
			    (fKeptBytes + b->size <= keptLimit + evictableBytes);
			if (directFit || evictFit) {
				/* R916-K45A/C: 仅淘汰同层已过 450ms 冷静期的陈旧槽，优先零拆表捐献至 gGPUGlobalKept */
				if (!directFit) {
					while (!hasFree || curTierCount >= tierSlots ||
					    (curTierBytes + b->size > tierMaxBytes) || (fKeptBytes + b->size > keptLimit)) {
						struct gpu_kept * oldSafe = NULL;
						for (uint32_t fi = 0; fi < GPU_KEPT; fi++) {
							if (fKept[fi].memory != NULL &&
							    hakios_k45_tier_matches(k45En, isSmall, fKept[fi].size) &&
							    nowFk >= fKept[fi].since && (nowFk - fKept[fi].since) >= graceFk) {
								if (oldSafe == NULL || fKept[fi].since < oldSafe->since) {
									oldSafe = &fKept[fi];
								}
							}
						}
						if (oldSafe == NULL) {
							break;
						}
						const uint64_t oldSz = oldSafe->size;
						if (hakios_k45_spill_eligible(gGPUK45SpillDonate != 0u, gGPUK34GKept != 0u, oldSz, oldSafe->kernel != NULL) &&
						    globalKeptTryPushNoEvictLocked(oldSafe)) {
							keptAccountSubLocked(oldSz);
							__atomic_fetch_add(&gGPUK45SpillDonates, 1ULL, __ATOMIC_RELAXED);
						} else {
							dropKept(oldSafe);
						}
						hasFree = true;
						curTierCount = k45En ? (isSmall ? fKeptSmallCount : fKeptLargeCount) : (fKeptSmallCount + fKeptLargeCount);
						curTierBytes = k45En ? (isSmall ? fKeptSmallBytes : fKeptLargeBytes) : fKeptBytes;
					}
				}
				if (hasFree && curTierCount < tierSlots && (curTierBytes + b->size <= tierMaxBytes) &&
				    (fKeptBytes + b->size <= keptLimit) &&
				    keep(b->memory, b->kernel, b->address, b->size, b->flags, b->coherent)) {
					__atomic_fetch_add(&gGPUFastKeptTotal, 1ULL, __ATOMIC_RELAXED);
					return;
				}
			}
		}
	}
	/* r901 K38B: 已 100% 硬件完工的同进程 16..64MiB 分块 GEM 直接入 2 槽热池 (尊重 450ms 冷静期防提前拆页表) */
	if (gGPUFastKeep != 0u && gGPUK38ChunkKeep != 0u && gGPUKeep == 1u && !busy && gpuReady &&
	    !gpuIsQuiescingOrStopped() && clientInFlight == 0u && isPrivGem && b->memory != NULL &&
	    b->kernel == NULL && b->size >= GPU_K38_CHUNK_MIN_BYTES && b->size <= GPU_K38_CHUNK_MAX_BYTES &&
	    keepChunkedLocked(b->memory, b->address, b->size, b->flags, b->coherent, true)) {
		__atomic_fetch_add(&gGPUFastKeptTotal, 1ULL, __ATOMIC_RELAXED);
		return;
	}
	const bool wantDefer = gpuReady && fLeft != NULL && (!immediate || busy);

	if (wantDefer) {
		reap(false, false);
		if (fLeftCount >= GPU_LEFT_SOFT_COUNT || (fLeftBytes + b->size) > GPU_LEFT_SOFT_BYTES) {
			reap(true, true);
		}
		if (fLeftCount == GPU_LEFT) {
			/* 768 槽全在途时才同步等待最老/当前围栏，避免 SMMU 提前拆页表 */
			const uint32_t wf = (fLeftCount > 0u && fLeft[0].fence != 0u) ? fLeft[0].fence : safeFence;
			(void)gpuWait(wf, 1000);
			reap(true, false);
			busy = gpuReady && safeFence != 0u && !hakios_gpu_done(safeFence);
		}
		if (fLeftCount < GPU_LEFT) {
			uint64_t graceAbs = 0;
			nanoseconds_to_absolutetime((uint64_t)GPU_UNMAP_GRACE_MS * NSEC_PER_MSEC, &graceAbs);
			struct gpu_left * left = &fLeft[fLeftCount++];

			left->memory = b->memory;
			left->surface = b->surface;
			left->client = b->client;
			left->direct = (b->directSlot >= 0);
			left->coherent = b->coherent;
			left->safeToRevive = (isPrivGem && clientInFlight == 0u && b->memory != NULL &&
			    OSDynamicCast(IOBufferMemoryDescriptor, b->memory) != NULL);
			left->address = b->address;
			left->size = b->size;
			left->retireUntil = immediate ? 0ULL : (mach_absolute_time() + graceAbs);
			left->fence = safeFence;
			left->flags = b->flags;
			fLeftBytes += b->size;
			fGraceDeferred++;
			return;
		}
	}

	if (busy) {
		static uint32_t said;

		if (b->surface == NULL) {
			b->memory->retain();
		} else if (b->surface->client != NULL) {
			b->surface->client->retain();
		} else {
			b->surface->memory->retain();
		}
		if (said++ < 8) {
			IOLog("HakiosGPU: the GPU is not done with what it was given: a buffer of %llu bytes stays its own\n", b->size);
		}
	} else if (b->surface == NULL && !b->client && b->directSlot < 0 && gpuReady &&
	    keep(b->memory, b->kernel, b->address, b->size, b->flags, b->coherent)) {
		b->memory = NULL;               /* (now the kept one's) */
	} else if (b->surface == NULL && !b->client && b->directSlot < 0 && gpuReady &&
	    b->kernel == NULL && keepChunkedLocked(b->memory, b->address, b->size, b->flags, b->coherent, false)) {
		b->memory = NULL;               /* (now fChunkKept's) */
	} else if (b->surface != NULL && b->surface->client == NULL && b->surface->memory != NULL &&
	    b->directSlot < 0 && gpuReady &&
	    keepSurfIova(b->surface->memory, PAGE_SIZE, b->address, b->size, b->coherent)) {
		/* r795: 大表面 SMMU IOVA 映射保留在 fSurfKept，免下次重扫 8100 页与 TLB 失效 */
	} else if (gpuReady) {
		gpuRecordUnmapLocked(b->address, b->size, b->fence, 1u, fProcName);
		hakios_gpu_unmap(b->address, b->size);
		hakios_gpu_address_free(b->address, b->size);
	}
	if (b->memory != NULL) {
		gpuDeferReleaseMemLocked(b->memory);
	}
	if (b->surface != NULL) {
		gpuDeferDropSurfLocked(b->surface);
	}
}

/* The buffers that were given back early and that the GPU is done with now: freed. With the lock held. */
void
HakiosGPUUserClient::reap(bool ignoreGrace, bool softOnly)
{
	if (fLeft == NULL || fLeftCount == 0u) {
		return;
	}
	const bool gpuReady = hakios_gpu_ready();
	const uint64_t now = (gpuReady && (!ignoreGrace || softOnly)) ? mach_absolute_time() : 0ULL;
	uint64_t softRelaxAbs = 0ULL;
	if (gpuReady && ignoreGrace && softOnly) {
		/* r817: 仅允许提前回收距到期 <= (450 - 150) = 300ms 的较老条目（即已至少保活 >= 150ms） */
		nanoseconds_to_absolutetime((uint64_t)(GPU_UNMAP_GRACE_MS - GPU_UNMAP_MIN_GRACE_MS) * NSEC_PER_MSEC,
		    &softRelaxAbs);
	}
	const bool canBatchReap = (gGPUK41Defer != 0u) && gpuReady &&
	    (hakios_gpu_unmap_notlb != NULL && hakios_gpu_tlb_flush != NULL);
	uint64_t reapUnmapAddr[GPU_K41_REAP_UNMAP_CAP] __attribute__((uninitialized));
	uint64_t reapUnmapSize[GPU_K41_REAP_UNMAP_CAP] __attribute__((uninitialized));
	uint32_t reapUnmapN = 0u;

	for (uint32_t i = 0; i < fLeftCount;) {
		struct gpu_left * left = &fLeft[i];

		if (gpuReady && left->fence != 0u && !hakios_gpu_done(left->fence)) {
			i++;
			continue;
		}
		if (gpuReady && left->retireUntil != 0ULL) {
			if (!ignoreGrace) {
				if (now < left->retireUntil) {
					/* r905 K39B: hardware-done safeToRevive private BO -> zero-unmap early reflow into fKept
					 * ONLY if a free fKept slot + byte budget exists (0 evictions, 0 hakios_gpu_unmap, 0 TLBIASID) */
					if (gGPUK39Revive != 0u && gGPUKeep != 0u && left->safeToRevive &&
					    left->surface == NULL && !left->client && !left->direct &&
					    left->memory != NULL && fKept != NULL) {
						const uint64_t keptLimit = gpuKeptLimitBytes();
						const bool k45En = (gGPUK45Bucket != 0u);
						const bool isSmall = hakios_k45_is_small_bo(left->size);
						uint32_t tierSlots = GPU_KEPT;
						uint64_t tierMaxBytes = keptLimit;
						hakios_k45_kept_limits(k45En, keptLimit, isSmall, &tierSlots, &tierMaxBytes);
						const uint32_t curTierCount = k45En ? (isSmall ? fKeptSmallCount : fKeptLargeCount) : (fKeptSmallCount + fKeptLargeCount);
						const uint64_t curTierBytes = k45En ? (isSmall ? fKeptSmallBytes : fKeptLargeBytes) : fKeptBytes;
						if (left->size >= GPU_KEEP_FROM && left->size <= keptLimit / 4u &&
						    curTierCount < tierSlots && (curTierBytes + left->size <= tierMaxBytes) &&
						    (fKeptBytes + left->size <= keptLimit)) {
							bool hasFreeSlot = false;
							for (uint32_t fi = 0u; fi < GPU_KEPT; fi++) {
								if (fKept[fi].memory == NULL) {
									hasFreeSlot = true;
									break;
								}
							}
							if (hasFreeSlot &&
							    keep(left->memory, NULL, left->address, left->size, left->flags, left->coherent)) {
								fLeftBytes = (fLeftBytes >= left->size) ? (fLeftBytes - left->size) : 0ULL;
								*left = fLeft[--fLeftCount];
								__atomic_fetch_add(&gGPUK39ReapEarlyKept, 1ULL, __ATOMIC_RELAXED);
								continue;
							}
						}
					}
					i++;
					continue;
				}
			} else if (softOnly) {
				/* 渐进止损：水位回到安全线后停止无视宽限；未回到安全线也强制保护近 150ms 条目 */
				if (fLeftCount < GPU_LEFT_SOFT_COUNT && fLeftBytes <= GPU_LEFT_TARGET_BYTES) {
					if (now < left->retireUntil) {
						i++;
						continue;
					}
				} else if (now + softRelaxAbs < left->retireUntil) {
					i++;
					continue;
				}
			}
		}
		if (fLeftBytes >= left->size) {
			fLeftBytes -= left->size;
		} else {
			fLeftBytes = 0ULL;
		}
		if (left->surface == NULL && !left->client && !left->direct && gpuReady &&
		    keep(left->memory, NULL, left->address, left->size, left->flags, left->coherent)) {
			left->memory = NULL;
		} else if (left->surface == NULL && !left->client && !left->direct && gpuReady &&
		    keepChunkedLocked(left->memory, left->address, left->size, left->flags, left->coherent, false)) {
			left->memory = NULL;
		} else if (left->surface != NULL && left->surface->client == NULL && left->surface->memory != NULL &&
		    !left->direct && gpuReady &&
		    keepSurfIova(left->surface->memory, PAGE_SIZE, left->address, left->size, left->coherent)) {
			/* r795: 延迟归还的大表面 SMMU 映射进入 fSurfKept 复用 */
		} else if (gpuReady) {
			gpuRecordUnmapLocked(left->address, left->size, left->fence, 2u, fProcName);
			if (canBatchReap) {
				hakios_gpu_unmap_notlb(left->address, left->size);
				reapUnmapAddr[reapUnmapN] = left->address;
				reapUnmapSize[reapUnmapN] = left->size;
				reapUnmapN++;
				if (reapUnmapN >= GPU_K41_REAP_UNMAP_CAP) {
					hakios_gpu_tlb_flush();
					for (uint32_t ri = 0u; ri < reapUnmapN; ri++) {
						hakios_gpu_address_free(reapUnmapAddr[ri], reapUnmapSize[ri]);
					}
					reapUnmapN = 0u;
				}
			} else {
				hakios_gpu_unmap(left->address, left->size);
				hakios_gpu_address_free(left->address, left->size);
			}
		}
		if (left->memory != NULL) {
			gpuDeferReleaseMemLocked(left->memory);
		}
		if (left->surface != NULL) {
			gpuDeferDropSurfLocked(left->surface);
		}
		*left = fLeft[--fLeftCount];
	}
	if (reapUnmapN > 0u) {
		hakios_gpu_tlb_flush();
		for (uint32_t ri = 0u; ri < reapUnmapN; ri++) {
			hakios_gpu_address_free(reapUnmapAddr[ri], reapUnmapSize[ri]);
		}
	}
	if (!fIsCompositor && now != 0ULL) {
		spillDonateIdleLocked(now);
	}
}

IOReturn
HakiosGPUUserClient::clientClose(void)
{
	if (fBuffers != NULL) {
		IOLockLock(gGPULock);
		unlinkClientLocked();
		/* what the client had the GPU do last may still be going on, in these buffers */
		if (hakios_gpu_ready()) {
			gpuWait(hakios_gpu_last(), 1000);
		}
		uint32_t k42Slice = 0u;
		for (uint32_t i = 0; i < GPU_BUFFERS; i++) {
			if (fBuffers[i].memory != NULL) {
				freeBuffer(&fBuffers[i], true);
				k42Slice++;
				if (gGPUK41Defer != 0u && gGPUK42Async != 0u) {
					const bool k42CompWait = (__atomic_load_n(&gCompositorWaiting, __ATOMIC_ACQUIRE) != 0u);
					const bool k42HighWater = (gGPUDeferMemCount >= GPU_K42_DEFER_PRESSURE_HI ||
					    gGPUDeferSurfCount >= GPU_K42_DEFER_SURF_HI);
					if (k42CompWait || k42HighWater || k42Slice >= GPU_K42_CLOSE_SLICE) {
						k42Slice = 0u;
						gpuWakeDeferReaperLocked();
						IOLockUnlock(gGPULock);
						__atomic_fetch_add(&gGPUK42CloseYields, 1ULL, __ATOMIC_RELAXED);
						if (k42HighWater || __atomic_load_n(&gGPUDeferWorkerOnline, __ATOMIC_ACQUIRE) == 0u) {
							(void)gpuDrainDeferredOneBatchUnlocked(false);
						}
						if (k42CompWait) {
							delay_for_interval(50u, NSEC_PER_USEC);
						}
						IOLockLock(gGPULock);
						if (fBuffers == NULL) {
							break;
						}
					}
				}
			}
		}
		fMaxBufferEnd = 0u;
		if (gGPUK41Defer != 0u && gGPUK42Async != 0u &&
		    (__atomic_load_n(&gCompositorWaiting, __ATOMIC_ACQUIRE) != 0u ||
		     gGPUDeferMemCount >= GPU_K42_DEFER_PRESSURE_HI ||
		     gGPUDeferSurfCount >= GPU_K42_DEFER_SURF_HI)) {
			const bool k42CompWait = (__atomic_load_n(&gCompositorWaiting, __ATOMIC_ACQUIRE) != 0u);
			const bool k42HighWater = (gGPUDeferMemCount >= GPU_K42_DEFER_PRESSURE_HI ||
			    gGPUDeferSurfCount >= GPU_K42_DEFER_SURF_HI);
			gpuWakeDeferReaperLocked();
			IOLockUnlock(gGPULock);
			__atomic_fetch_add(&gGPUK42CloseYields, 1ULL, __ATOMIC_RELAXED);
			if (k42HighWater || __atomic_load_n(&gGPUDeferWorkerOnline, __ATOMIC_ACQUIRE) == 0u) {
				(void)gpuDrainDeferredOneBatchUnlocked(false);
			}
			if (k42CompWait) {
				delay_for_interval(50u, NSEC_PER_USEC);
			}
			IOLockLock(gGPULock);
		}
		reap(true);
		if (fKept != NULL && fLeftCount == 0u && gGPUK34GKept != 0u && !gpuIsQuiescingOrStopped() && hakios_gpu_ready()) {
			/* r896 K34B: clientClose 已 gpuWait 100% 硬件排空，将安全私有 GEM BO 移交跨进程全局池 (0 unmap / 0 TLBIASID) */
			/* r897 K35: 两遍按体积优先移交（Pass 0 优先保 >=256KiB 高成本纹理/大 BO，Pass 1 再填小 BO，防小块挤占槽位） */
			uint32_t donated = 0u;
			uint64_t donatedBytes = 0ULL;
			const uint32_t nPasses = (gGPUK35GKeptPrio != 0u) ? 2u : 1u;
			for (uint32_t pass = 0u; pass < nPasses && donated < GPU_GLOBAL_KEPT; pass++) {
				for (uint32_t i = 0u; i < GPU_KEPT && donated < GPU_GLOBAL_KEPT; i++) {
					if (fKept[i].memory != NULL) {
						const uint64_t dsz = fKept[i].size;
						if (nPasses == 2u && pass == 0u && dsz < GPU_GLOBAL_KEPT_PRIO_MIN) {
							continue;
						}
						if (donatedBytes + dsz <= GPU_GLOBAL_KEPT_MAX_BYTES && globalKeptPushLocked(&fKept[i])) {
							keptAccountSubLocked(dsz);
							donated++;
							donatedBytes += dsz;
							if (dsz >= GPU_GLOBAL_KEPT_PRIO_MIN) {
								__atomic_fetch_add(&gGPUK35GKeptPrioDonate, 1ULL, __ATOMIC_RELAXED);
							}
						}
					}
				}
			}
		}
		if (gGPUK41Defer != 0u && gGPUK42Async != 0u &&
		    (__atomic_load_n(&gCompositorWaiting, __ATOMIC_ACQUIRE) != 0u ||
		     gGPUDeferMemCount >= GPU_K42_DEFER_PRESSURE_HI ||
		     gGPUDeferSurfCount >= GPU_K42_DEFER_SURF_HI)) {
			const bool k42CompWait = (__atomic_load_n(&gCompositorWaiting, __ATOMIC_ACQUIRE) != 0u);
			const bool k42HighWater = (gGPUDeferMemCount >= GPU_K42_DEFER_PRESSURE_HI ||
			    gGPUDeferSurfCount >= GPU_K42_DEFER_SURF_HI);
			gpuWakeDeferReaperLocked();
			IOLockUnlock(gGPULock);
			__atomic_fetch_add(&gGPUK42CloseYields, 1ULL, __ATOMIC_RELAXED);
			if (k42HighWater || __atomic_load_n(&gGPUDeferWorkerOnline, __ATOMIC_ACQUIRE) == 0u) {
				(void)gpuDrainDeferredOneBatchUnlocked(false);
			}
			if (k42CompWait) {
				delay_for_interval(50u, NSEC_PER_USEC);
			}
			IOLockLock(gGPULock);
		}
		/* r896 K34A: 剩余 fKept/fSurfKept/fSurfSmallKept 走两阶段批量 unmap + 单次 hakios_gpu_tlb_flush() */
		(void)purgeAllKept();
		if (fGraceDeferred != 0ULL) {
			IOLog("HakiosGPU: r790-smmu-grace deferred=%llu left=%u\n", fGraceDeferred, fLeftCount);
		}
		if (fLeftCount != 0) {
			IOLog("HakiosGPU: the GPU is not done with %u buffers of a program that is gone: they stay its own\n", fLeftCount);
		}
		IOLockUnlock(gGPULock);
		gpuDrainDeferredCooperativeUnlocked(fIsCompositor);
	}
	if (fUsedDirect && hakios_fuxi_dpu_release_direct_all != NULL) {
		for (uint32_t s = 0; s < 4u; s++) {
			__atomic_store_n(&gGPUDirectSlotPendingGen[s], 0u, __ATOMIC_RELEASE);
		}
		hakios_fuxi_dpu_release_direct_all();
		fUsedDirect = false;
	}
	if (!isInactive()) {
		terminate();
	}
	return kIOReturnSuccess;
}

void
HakiosGPUUserClient::free(void)
{
	if (fClientLinked && gGPULock != NULL) {
		IOLockLock(gGPULock);
		unlinkClientLocked();
		IOLockUnlock(gGPULock);
	}
	if (fBuffers != NULL) {
		IODelete(fBuffers, struct gpu_buffer, GPU_BUFFERS);
		fBuffers = NULL;
	}
	if (fLeft != NULL) {
		IODelete(fLeft, struct gpu_left, GPU_LEFT);
		fLeft = NULL;
	}
	if (fKept != NULL) {
		IODelete(fKept, struct gpu_kept, GPU_KEPT);
		fKept = NULL;
	}
	if (fSurfSmallKept != NULL) {
		IODelete(fSurfSmallKept, struct gpu_surf_kept, GPU_SURF_SMALL_KEPT);
		fSurfSmallKept = NULL;
	}
	IOUserClient::free();
}

struct gpu_buffer *
HakiosGPUUserClient::buffer(uint32_t handle)
{
	if (handle == 0 || handle > GPU_BUFFERS || fBuffers[handle - 1].memory == NULL) {
		/* (a program that names a buffer it has given back draws into somebody else's next: worth knowing) */
		if (handle != 0 && fStrangers++ < 16) {
			IOLog("HakiosGPU: buffer %u is asked for and is not there\n", handle);
		}
		return NULL;
	}
	return &fBuffers[handle - 1];
}

/*
 * A handle and addresses of the GPU's for `size` bytes of a memory descriptor, from byte `from`
 * of it on (wired memory; both in whole pages). With the lock held; NULL: there is no room.
 */
struct gpu_buffer *
HakiosGPUUserClient::newBuffer(IOMemoryDescriptor * memory, uint64_t from, uint64_t size, uint32_t flags,
    uint32_t * handle, bool coherent, const struct gpu_map_seg * preSegs, uint32_t preCount, bool writableTail)
{
	struct gpu_buffer * b = NULL;
	bool mapped = true;
	/* 仅对确凿 CPU Cached WBWA 缓冲（userBuffer / surfaceBuffer / gGPUCached）且开机双向脏缓存哨兵自证明通过时启用 WBWA+SH_INNER；
	 * WCOMB gemNew 与 directSlot 物理显存严格走 NC 映射，物理杜绝 ARM64 缓存属性不匹配导致的花屏 */
	const bool useCoh = coherent && hakios_gpu_is_coherent != NULL && hakios_gpu_is_coherent() && hakios_gpu_map_coherent != NULL;

	if (!hakios_gpu_ready()) {
		return NULL;
	}
	for (uint32_t n = 0; n < GPU_BUFFERS; n++) {
		uint32_t i = (fNextBuffer + n) % GPU_BUFFERS;

		if (fBuffers[i].memory == NULL) {
			b = &fBuffers[i];
			*handle = i + 1;
			fNextBuffer = i + 1;
			if (i + 1u > fMaxBufferEnd) {
				fMaxBufferEnd = i + 1u;
			}
			break;
		}
	}
	if (b != NULL) {
		b->address = hakios_gpu_address(size);
		if (b->address == 0) {
			/* r896 K34A 两段防核爆回收: 先仅回收 gGlobalKept+fKept，严保 341MB fSurfKept (big_iova) 不被误杀 */
			uint64_t reclaimed = purgeAllClientsGemKeptLocked();
			b->address = hakios_gpu_address(size);
			if (b->address != 0) {
				__atomic_fetch_add(&gGPUK34AntiNukeSaved, 1ULL, __ATOMIC_RELAXED);
			} else {
				reclaimed += purgeAllClientsKeptLocked();
				b->address = hakios_gpu_address(size);
			}
			if (b->address != 0) {
				static uint32_t reclaim_said;
				if (reclaim_said++ < 16) {
					IOLog("HakiosGPU: reclaimed %llu MB across clients for %llu-byte IOVA\n",
					    reclaimed >> 20, size);
				}
			}
		}
	}
	if (b == NULL || b->address == 0) {
		IOLog("HakiosGPU: no %s left for a buffer of %llu bytes\n", b ? "addresses" : "handles", size);
		return NULL;
	}
	/* 优先消费锁外已预采样的连续物理段，彻底避免持有全局 gGPULock 时查 VM 页表阻塞其他进程提交；
	 * 超 128 碎片段未预采样时透明回退锁内批量段映射 */
	const bool ro = (flags & MSM_BO_GPU_READONLY) != 0;
	if (preSegs != NULL && preCount > 0u) {
		uint64_t offset = 0;
		for (uint32_t s = 0; s < preCount && mapped; s++) {
			const addr64_t phys = preSegs[s].phys;
			const uint64_t seg = preSegs[s].len;
			if (hakios_gpu_map_range != NULL) {
				mapped = hakios_gpu_map_range(b->address + offset, phys, seg, ro, useCoh);
			} else {
				for (uint64_t p = 0; p < seg && mapped; p += 4096ULL) {
					mapped = useCoh ? hakios_gpu_map_coherent(b->address + offset + p, phys + p, ro)
					                : hakios_gpu_map(b->address + offset + p, phys + p, ro);
				}
			}
			offset += seg;
		}
		if (offset != size) {
			mapped = false;
		}
	} else {
		for (uint64_t offset = 0; offset < size && mapped;) {
			IOByteCount length = 0;
			addr64_t phys = memory->getPhysicalSegment(from + offset, &length, kIOMemoryMapperNone);

			if (phys == 0 || length == 0) {
				mapped = false;
				break;
			}
			uint64_t seg = MIN((uint64_t) length, size - offset);
			seg &= ~4095ULL;
			if (seg == 0) {
				seg = 4096ULL;
			}
			if (hakios_gpu_map_range != NULL) {
				mapped = hakios_gpu_map_range(b->address + offset, phys, seg, ro, useCoh);
			} else {
				for (uint64_t p = 0; p < seg && mapped; p += 4096ULL) {
					mapped = useCoh ? hakios_gpu_map_coherent(b->address + offset + p, phys + p, ro)
					                : hakios_gpu_map(b->address + offset + p, phys + p, ro);
				}
			}
			offset += seg;
		}
	}
	if (mapped) {
		/* r845: 只读 BO 仍映射只读全零页 gpu_zero_guard_pa(0 荧光绿)；全部可写 BO(含 IOSurface 与 smoba RenderTarget)
		 * 尾间隙映射独立 4KiB 丢弃页 gpu_surf_sink_pa，物理级彻底清零 r844 最后 1 次 smoba RenderTarget PF -> 0 SMMU fault! */
		hakios_gpu_map_tail_guard(b->address, size, !ro || writableTail);
	}
	hakios_gpu_mapped();
	if (!mapped) {
		hakios_gpu_unmap(b->address, size);
		hakios_gpu_address_free(b->address, size);
		IOLog("HakiosGPU: a buffer of %llu bytes cannot be entered into the GPU's address space\n", size);
		return NULL;
	}
	b->size = size;
	b->flags = flags;
	b->seed = 0;
	b->pushed = 0;
	b->seen = false;
	b->coherent = useCoh;
	b->hw_prescale_target = false;
	b->directSlot = -1;
	b->fence = 0;
	b->surface = NULL;
	b->physList = NULL;
	b->client = false;
	fBufferCount++;
	fBufferBytes += size;
	return b;
}

void
HakiosGPUUserClient::keptAccountAddLocked(uint64_t size)
{
	fKeptBytes += size;
	if (hakios_k45_is_small_bo(size)) {
		fKeptSmallCount++;
		fKeptSmallBytes += size;
	} else {
		fKeptLargeCount++;
		fKeptLargeBytes += size;
	}
}

void
HakiosGPUUserClient::keptAccountSubLocked(uint64_t size)
{
	fKeptBytes = (fKeptBytes >= size) ? (fKeptBytes - size) : 0ULL;
	if (hakios_k45_is_small_bo(size)) {
		if (fKeptSmallCount > 0u) {
			fKeptSmallCount--;
		}
		fKeptSmallBytes = (fKeptSmallBytes >= size) ? (fKeptSmallBytes - size) : 0ULL;
	} else {
		if (fKeptLargeCount > 0u) {
			fKeptLargeCount--;
		}
		fKeptLargeBytes = (fKeptLargeBytes >= size) ? (fKeptLargeBytes - size) : 0ULL;
	}
}

void
HakiosGPUUserClient::keptAccountResetLocked(void)
{
	fKeptBytes = 0ULL;
	fKeptSmallCount = 0u;
	fKeptSmallBytes = 0ULL;
	fKeptLargeCount = 0u;
	fKeptLargeBytes = 0ULL;
}

/* With gGPULock held: bounded (<=8) idle/background spill-donate into gGPUGlobalKept headroom. */
void
HakiosGPUUserClient::spillDonateIdleLocked(uint64_t now)
{
	if (gGPUK45SpillDonate == 0u || gGPUK34GKept == 0u || gGPUKeep == 0u ||
	    fKept == NULL || gpuIsQuiescingOrStopped() || !hakios_gpu_ready() ||
	    gGPUGlobalKeptBytes >= GPU_GLOBAL_KEPT_MAX_BYTES) {
		return;
	}
	const bool isDenied = (!fIsK44BExempt && fTask != NULL && task_is_gpu_denied(fTask) != 0);
	uint64_t graceTicks = 0ULL;
	uint64_t idleTicks = 0ULL;
	nanoseconds_to_absolutetime((uint64_t)GPU_UNMAP_GRACE_MS * NSEC_PER_MSEC, &graceTicks);
	nanoseconds_to_absolutetime(HAKIOS_K45_SPILL_IDLE_SEC * NSEC_PER_SEC, &idleTicks);
	uint32_t left = HAKIOS_K45_SPILL_SCAN_BUDGET;
	for (uint32_t i = 0u; i < GPU_KEPT && left > 0u; i++) {
		struct gpu_kept * k = &fKept[i];
		if (k->memory == NULL || now < k->since) {
			continue;
		}
		const uint64_t dsz = k->size;
		if (gGPUGlobalKeptBytes + dsz > GPU_GLOBAL_KEPT_MAX_BYTES) {
			continue;
		}
		if (!hakios_k45_spill_eligible(true, true, dsz, k->kernel != NULL)) {
			continue;
		}
		if (!hakios_k45_idle_spill_due(fIsCompositor, isDenied, now - k->since, graceTicks, idleTicks)) {
			continue;
		}
		if (globalKeptTryPushNoEvictLocked(k)) {
			keptAccountSubLocked(dsz);
			__atomic_fetch_add(&gGPUK45SpillDonates, 1ULL, __ATOMIC_RELAXED);
			left--;
		} else {
			break;
		}
	}
}

/* With the lock held. */
void
HakiosGPUUserClient::dropKept(struct gpu_kept * k)
{
	if (k->memory == NULL) {
		return;
	}
	const uint64_t sz = k->size;
	if (hakios_gpu_ready()) {
		gpuRecordUnmapLocked(k->address, sz, 0u, 3u, fProcName);
		hakios_gpu_unmap(k->address, sz);
		hakios_gpu_address_free(k->address, sz);
	}
	gpuDeferReleaseMemLocked(k->memory);
	k->memory = NULL;
	keptAccountSubLocked(sz);
}

/* With the lock held. */
void
HakiosGPUUserClient::dropSurfKept(struct gpu_surf_kept * k)
{
	if (k->backing == NULL) {
		return;
	}
	if (hakios_gpu_ready()) {
		gpuRecordUnmapLocked(k->address, k->size, 0u, 4u, fProcName);
		hakios_gpu_unmap(k->address, k->size);
		hakios_gpu_address_free(k->address, k->size);
	}
	IOMemoryDescriptor * mem = k->backing;
	const uint64_t sz = k->size;
	k->backing = NULL;
	fSurfKeptBytes = (fSurfKeptBytes >= sz) ? (fSurfKeptBytes - sz) : 0ULL;
	fuxi_r795_surf_pin_dec(&gGPUSurfPins, mem);
	gpuDeferReleaseMemLocked(mem);
}

/* With the lock held. */
void
HakiosGPUUserClient::dropSurfSmallKept(struct gpu_surf_kept * k)
{
	if (k->backing == NULL) {
		return;
	}
	if (hakios_gpu_ready()) {
		gpuRecordUnmapLocked(k->address, k->size, 0u, 5u, fProcName);
		hakios_gpu_unmap(k->address, k->size);
		hakios_gpu_address_free(k->address, k->size);
	}
	IOMemoryDescriptor * mem = k->backing;
	const uint64_t sz = k->size;
	k->backing = NULL;
	fSurfSmallKeptBytes = (fSurfSmallKeptBytes >= sz) ? (fSurfSmallKeptBytes - sz) : 0ULL;
	fuxi_r795_surf_pin_dec(&gGPUSurfPins, mem);
	gpuDeferReleaseMemLocked(mem);
}

/* With the lock held: cache SMMU IOVA mapping of MiniIOSurface backing (big >=4MB or r866 K1 small 16KB..<4MB). */
bool
HakiosGPUUserClient::keepSurfIova(IOMemoryDescriptor * backing, uint64_t backingOff,
    uint64_t address, uint64_t size, bool coherent)
{
	if (gGPUKeep == 0 || gpuIsQuiescingOrStopped() || backing == NULL) {
		return false;
	}
	const bool isSmall = (size >= GPU_SURF_SMALL_MIN_BYTES && size < GPU_SURF_KEPT_MIN_BYTES);
	if (!isSmall && (size < GPU_SURF_KEPT_MIN_BYTES || size > (GPU_SURF_KEPT_MAX_BYTES / 2u))) {
		return false;
	}
	struct gpu_surf_kept * pool = isSmall ? fSurfSmallKept : fSurfKept;
	if (pool == NULL) {
		return false;
	}
	const uint32_t capSlots = isSmall ? hakios_k45_surf_small_cap_slots(gGPUK45SmallIova != 0u) : GPU_SURF_KEPT;
	const uint64_t capBytes = isSmall ? hakios_k45_surf_small_cap_bytes(gGPUK45SmallIova != 0u) : GPU_SURF_KEPT_MAX_BYTES;
	uint64_t * curBytes = isSmall ? &fSurfSmallKeptBytes : &fSurfKeptBytes;
	struct gpu_surf_kept * place = NULL;
	const uint64_t now = mach_absolute_time();
	uint64_t graceTicks = 0ULL;
	nanoseconds_to_absolutetime(GPU_SURF_KEPT_GRACE_MS * NSEC_PER_MSEC, &graceTicks);
	for (;;) {
		struct gpu_surf_kept * oldest = NULL;
		place = NULL;
		for (uint32_t i = 0; i < capSlots; i++) {
			if (pool[i].backing == NULL) {
				place = place != NULL ? place : &pool[i];
			} else if ((now >= pool[i].since + graceTicks) &&
			    (oldest == NULL || pool[i].since < oldest->since)) {
				oldest = &pool[i];
			}
		}
		if (place != NULL && (*curBytes) + size <= capBytes) {
			break;
		}
		if (oldest == NULL) {
			/* r796/r866: 所有已缓存槽位仍在 450ms SMMU 冷静期内，拒绝强制提前拆表，严守 0 SMMU Fault */
			return false;
		}
		if (isSmall) {
			dropSurfSmallKept(oldest);
			gGPUSurfSmallEvict++;
		} else {
			dropSurfKept(oldest);
			gGPUStat.surf_iova_evict++;
		}
	}
	if (!fuxi_r795_surf_pin_inc(&gGPUSurfPins, backing)) {
		return false;
	}
	backing->retain();
	place->backing = backing;
	place->backingOff = backingOff;
	place->address = address;
	place->size = size;
	place->coherent = coherent;
	place->since = mach_absolute_time();
	*curBytes += size;
	return true;
}

/* With the lock held: reuse cached SMMU IOVA mapping of an existing MiniIOSurface backing (exact backing+off+size+coh). */
bool
HakiosGPUUserClient::takeSurfIova(IOMemoryDescriptor * backing, uint64_t backingOff,
    uint64_t size, bool coherent, uint64_t * outAddress)
{
	if (backing == NULL || outAddress == NULL) {
		return false;
	}
	const bool isSmall = (size >= GPU_SURF_SMALL_MIN_BYTES && size < GPU_SURF_KEPT_MIN_BYTES);
	struct gpu_surf_kept * pool = isSmall ? fSurfSmallKept : fSurfKept;
	if (pool == NULL) {
		return false;
	}
	const uint32_t capSlots = isSmall ? hakios_k45_surf_small_cap_slots(gGPUK45SmallIova != 0u) : GPU_SURF_KEPT;
	uint64_t * curBytes = isSmall ? &fSurfSmallKeptBytes : &fSurfKeptBytes;
	for (uint32_t i = 0; i < capSlots; i++) {
		struct gpu_surf_kept * k = &pool[i];
		if (k->backing == backing && k->backingOff == backingOff &&
		    k->size == size && k->coherent == coherent) {
			*outAddress = k->address;
			k->backing = NULL;
			*curBytes = (*curBytes >= size) ? (*curBytes - size) : 0ULL;
			fuxi_r795_surf_pin_dec(&gGPUSurfPins, backing);
			gpuDeferReleaseMemLocked(backing);
			if (isSmall) {
				gGPUSurfSmallHit++;
			} else {
				gGPUStat.surf_iova_hit++;
			}
			return true;
		}
	}
	return false;
}

/* With the lock held: drop all kept buffers of this client to reclaim memory under pressure. */
uint64_t
HakiosGPUUserClient::purgeAllKept(void)
{
	uint64_t freed = 0;
	const bool gpuReady = hakios_gpu_ready();
	const bool canBatch = gpuReady && (hakios_gpu_unmap_notlb != NULL && hakios_gpu_tlb_flush != NULL);
	if (canBatch) {
		/* r896 K34A Pass 1: 批量清 PTE（不还 IOVA）-> 单次 space_commit + smmu_tlb_sync */
		bool anyUnmapped = false;
		if (fKept != NULL) {
			for (uint32_t i = 0; i < GPU_KEPT; i++) {
				if (fKept[i].memory != NULL) {
					gpuRecordUnmapLocked(fKept[i].address, fKept[i].size, 0u, 3u, fProcName);
					hakios_gpu_unmap_notlb(fKept[i].address, fKept[i].size);
					anyUnmapped = true;
				}
			}
		}
		for (uint32_t i = 0; i < GPU_K38_CHUNK_KEPT_SLOTS; i++) {
			if (fChunkKept[i].memory != NULL) {
				gpuRecordUnmapLocked(fChunkKept[i].address, fChunkKept[i].size, 0u, 3u, fProcName);
				hakios_gpu_unmap_notlb(fChunkKept[i].address, fChunkKept[i].size);
				anyUnmapped = true;
			}
		}
		for (uint32_t i = 0; i < GPU_SURF_KEPT; i++) {
			if (fSurfKept[i].backing != NULL) {
				gpuRecordUnmapLocked(fSurfKept[i].address, fSurfKept[i].size, 0u, 4u, fProcName);
				hakios_gpu_unmap_notlb(fSurfKept[i].address, fSurfKept[i].size);
				anyUnmapped = true;
			}
		}
		if (fSurfSmallKept != NULL) {
			for (uint32_t i = 0; i < GPU_SURF_SMALL_KEPT; i++) {
				if (fSurfSmallKept[i].backing != NULL) {
					gpuRecordUnmapLocked(fSurfSmallKept[i].address, fSurfSmallKept[i].size, 0u, 5u, fProcName);
					hakios_gpu_unmap_notlb(fSurfSmallKept[i].address, fSurfSmallKept[i].size);
					anyUnmapped = true;
				}
			}
		}
		if (anyUnmapped) {
			hakios_gpu_tlb_flush();
		}
		/* r896 K34A Pass 2 + r908 K41A: TLB 已同步，安全归还全部 IOVA 并延迟锁外释放物理页引用 */
		if (fKept != NULL) {
			for (uint32_t i = 0; i < GPU_KEPT; i++) {
				if (fKept[i].memory != NULL) {
					freed += fKept[i].size;
					hakios_gpu_address_free(fKept[i].address, fKept[i].size);
					gpuDeferReleaseMemLocked(fKept[i].memory);
					fKept[i].memory = NULL;
				}
			}
			keptAccountResetLocked();
		}
		for (uint32_t i = 0; i < GPU_K38_CHUNK_KEPT_SLOTS; i++) {
			if (fChunkKept[i].memory != NULL) {
				freed += fChunkKept[i].size;
				hakios_gpu_address_free(fChunkKept[i].address, fChunkKept[i].size);
				gpuDeferReleaseMemLocked(fChunkKept[i].memory);
				fChunkKept[i].memory = NULL;
			}
		}
		fChunkKeptBytes = 0ULL;
		for (uint32_t i = 0; i < GPU_SURF_KEPT; i++) {
			if (fSurfKept[i].backing != NULL) {
				IOMemoryDescriptor * mem = fSurfKept[i].backing;
				const uint64_t sz = fSurfKept[i].size;
				freed += sz;
				hakios_gpu_address_free(fSurfKept[i].address, sz);
				fSurfKept[i].backing = NULL;
				fuxi_r795_surf_pin_dec(&gGPUSurfPins, mem);
				gpuDeferReleaseMemLocked(mem);
			}
		}
		fSurfKeptBytes = 0ULL;
		if (fSurfSmallKept != NULL) {
			for (uint32_t i = 0; i < GPU_SURF_SMALL_KEPT; i++) {
				if (fSurfSmallKept[i].backing != NULL) {
					IOMemoryDescriptor * mem = fSurfSmallKept[i].backing;
					const uint64_t sz = fSurfSmallKept[i].size;
					freed += sz;
					hakios_gpu_address_free(fSurfSmallKept[i].address, sz);
					fSurfSmallKept[i].backing = NULL;
					fuxi_r795_surf_pin_dec(&gGPUSurfPins, mem);
					gpuDeferReleaseMemLocked(mem);
				}
			}
			fSurfSmallKeptBytes = 0ULL;
		}
		return freed;
	}
	if (fKept != NULL) {
		for (uint32_t i = 0; i < GPU_KEPT; i++) {
			if (fKept[i].memory != NULL) {
				freed += fKept[i].size;
				dropKept(&fKept[i]);
			}
		}
	}
	for (uint32_t i = 0; i < GPU_K38_CHUNK_KEPT_SLOTS; i++) {
		if (fChunkKept[i].memory != NULL) {
			freed += fChunkKept[i].size;
			dropChunkKeptLocked(&fChunkKept[i]);
		}
	}
	fChunkKeptBytes = 0ULL;
	for (uint32_t i = 0; i < GPU_SURF_KEPT; i++) {
		if (fSurfKept[i].backing != NULL) {
			freed += fSurfKept[i].size;
			dropSurfKept(&fSurfKept[i]);
		}
	}
	if (fSurfSmallKept != NULL) {
		for (uint32_t i = 0; i < GPU_SURF_SMALL_KEPT; i++) {
			if (fSurfSmallKept[i].backing != NULL) {
				freed += fSurfSmallKept[i].size;
				dropSurfSmallKept(&fSurfSmallKept[i]);
			}
		}
	}
	return freed;
}

/* With the lock held, the GPU done with the buffer: kept if it is worth it (those kept longest make way). */
bool
HakiosGPUUserClient::keep(IOMemoryDescriptor * memory, uint8_t * kernel, uint64_t address, uint64_t size, uint32_t flags, bool coherent)
{
	struct gpu_kept * place = NULL;
	const uint64_t keptLimit = gpuKeptLimitBytes();

	const bool k45En = (gGPUK45Bucket != 0u);
	const bool isSmall = hakios_k45_is_small_bo(size);
	uint32_t tierSlots = GPU_KEPT;
	uint64_t tierMaxBytes = keptLimit;
	hakios_k45_kept_limits(k45En, keptLimit, isSmall, &tierSlots, &tierMaxBytes);
	if (gGPUKeep == 0 || gpuIsQuiescingOrStopped() || fKept == NULL || size < GPU_KEEP_FROM || size > keptLimit / 4 ||
	    size > tierMaxBytes || memory == NULL ||
	    (kernel == NULL && OSDynamicCast(IOBufferMemoryDescriptor, memory) == NULL)) {
		return false;
	}
	for (;;) {
		struct gpu_kept * oldest = NULL;
		const uint32_t curTierCount = k45En ? (isSmall ? fKeptSmallCount : fKeptLargeCount) : (fKeptSmallCount + fKeptLargeCount);
		const uint64_t curTierBytes = k45En ? (isSmall ? fKeptSmallBytes : fKeptLargeBytes) : fKeptBytes;

		place = NULL;
		for (uint32_t i = 0; i < GPU_KEPT; i++) {
			if (fKept[i].memory == NULL) {
				place = place != NULL ? place : &fKept[i];
			} else if (hakios_k45_tier_matches(k45En, isSmall, fKept[i].size) &&
			    (oldest == NULL || fKept[i].since < oldest->since)) {
				oldest = &fKept[i];
			}
		}
		if (place != NULL && curTierCount < tierSlots && curTierBytes + size <= tierMaxBytes &&
		    fKeptBytes + size <= keptLimit) {
			break;
		}
		if (oldest == NULL) {
			return false;
		}
		const uint64_t oldSz = oldest->size;
		if (hakios_k45_spill_eligible(gGPUK45SpillDonate != 0u, gGPUK34GKept != 0u, oldSz, oldest->kernel != NULL) &&
		    globalKeptTryPushNoEvictLocked(oldest)) {
			keptAccountSubLocked(oldSz);
			__atomic_fetch_add(&gGPUK45SpillDonates, 1ULL, __ATOMIC_RELAXED);
		} else {
			dropKept(oldest);
		}
	}
	place->memory = memory;
	place->kernel = kernel != NULL ? kernel : (uint8_t *) OSDynamicCast(IOBufferMemoryDescriptor, memory)->getBytesNoCopy();
	place->address = address;
	place->size = size;
	place->flags = flags;
	place->coherent = coherent;
	place->since = mach_absolute_time();
	keptAccountAddLocked(size);
	return true;
}

void
HakiosGPUUserClient::dropChunkKeptLocked(struct gpu_kept * k)
{
	if (k == NULL || k->memory == NULL) {
		return;
	}
	const uint64_t sz = k->size;
	if (hakios_gpu_ready()) {
		uint32_t recTag = 3u;
		__asm__ volatile("" : "+r"(recTag));
		gpuRecordUnmapLocked(k->address, sz, 0u, recTag, fProcName);
		hakios_gpu_unmap(k->address, sz);
		hakios_gpu_address_free(k->address, sz);
	}
	gpuDeferReleaseMemLocked(k->memory);
	k->memory = NULL;
	fChunkKeptBytes = (fChunkKeptBytes >= sz) ? (fChunkKeptBytes - sz) : 0ULL;
}

/*
 * r901 K38B: Same-process 2-slot hot-pool for K37A chunked IOMultiMemoryDescriptor buffers
 * (16..64 MiB, 96 MiB cap, 15s TTL). Strictly requires gGPUKeep == 1 (zero bzero needed,
 * never dereferences b->kernel, never donated to cross-process gGlobalKept).
 */
bool
HakiosGPUUserClient::keepChunkedLocked(IOMemoryDescriptor * memory, uint64_t address,
    uint64_t size, uint32_t flags, bool coherent, bool respectGrace)
{
	if (gGPUK38ChunkKeep == 0u || gGPUKeep != 1u || gpuIsQuiescingOrStopped() || !hakios_gpu_ready() ||
	    memory == NULL || size < GPU_K38_CHUNK_MIN_BYTES || size > GPU_K38_CHUNK_MAX_BYTES ||
	    OSDynamicCast(IOBufferMemoryDescriptor, memory) != NULL) {
		return false;
	}
	const uint64_t now = mach_absolute_time();
	uint64_t ttlAbs = 0ULL, graceAbs = 0ULL;
	nanoseconds_to_absolutetime((uint64_t)GPU_K38_CHUNK_TTL_SEC * NSEC_PER_SEC, &ttlAbs);
	if (respectGrace) {
		nanoseconds_to_absolutetime((uint64_t)GPU_UNMAP_GRACE_MS * NSEC_PER_MSEC, &graceAbs);
	}
	for (uint32_t i = 0u; i < GPU_K38_CHUNK_KEPT_SLOTS; i++) {
		if (fChunkKept[i].memory != NULL && now > fChunkKept[i].since && (now - fChunkKept[i].since) > ttlAbs) {
			dropChunkKeptLocked(&fChunkKept[i]);
		}
	}
	struct gpu_kept * place = NULL;
	for (;;) {
		struct gpu_kept * oldest = NULL;
		place = NULL;
		for (uint32_t i = 0u; i < GPU_K38_CHUNK_KEPT_SLOTS; i++) {
			if (fChunkKept[i].memory == NULL) {
				if (place == NULL) {
					place = &fChunkKept[i];
				}
			} else if (!respectGrace || (now >= fChunkKept[i].since && (now - fChunkKept[i].since) >= graceAbs)) {
				if (oldest == NULL || fChunkKept[i].since < oldest->since) {
					oldest = &fChunkKept[i];
				}
			}
		}
		if (place != NULL && fChunkKeptBytes + size <= GPU_K38_CHUNK_CAP_BYTES) {
			break;
		}
		if (oldest == NULL) {
			return false;
		}
		dropChunkKeptLocked(oldest);
	}
	place->memory = memory;
	place->kernel = NULL;
	place->address = address;
	place->size = size;
	place->flags = flags;
	place->coherent = coherent;
	place->since = now;
	fChunkKeptBytes += size;
	__atomic_fetch_add(&gGPUK38ChunkPush, 1ULL, __ATOMIC_RELAXED);
	return true;
}

/*
 * r899 K37A: Chunked IOMultiMemoryDescriptor allocator (4 MiB chunks <= 128 MiB, 8 MiB chunks
 * for 128..256 MiB, <= 32 chunks = 256 B stack with __attribute__((uninitialized)), 0 FP/SIMD).
 * Eliminates KMA_DATA contiguous kernel-VA fragmentation while presenting a single contiguous
 * 64-bit userland VA (via IOMultiMemoryDescriptor::doMap) and single contiguous GPU IOVA.
 */
extern "C" __attribute__((noinline)) IOMemoryDescriptor *
gpuAllocChunkedMemory(uint64_t size)
{
	if (size <= GPU_K37_CHUNK_SMALL_BYTES || size > GPU_BUFFER_MAX) {
		return NULL;
	}
	const uint64_t chunkBytes = (size <= (GPU_K37_CHUNK_SMALL_BYTES * GPU_K37_MAX_CHUNKS))
	    ? GPU_K37_CHUNK_SMALL_BYTES : GPU_K37_CHUNK_LARGE_BYTES;
	const uint32_t nChunks = (uint32_t)((size + chunkBytes - 1ULL) / chunkBytes);
	if (nChunks < 2u || nChunks > GPU_K37_MAX_CHUNKS) {
		return NULL;
	}
	IOMemoryDescriptor * chunks[GPU_K37_MAX_CHUNKS] __attribute__((uninitialized));
	const IOOptionBits opts = kIODirectionInOut | kIOMemoryKernelUserShared |
	    (gGPUCached ? 0 : kIOMapWriteCombineCache);
	const bool needFlushZero = gGPUCached && !(hakios_gpu_is_coherent != NULL && hakios_gpu_is_coherent());
	uint64_t rem = size;
	uint32_t built = 0u;
	for (uint32_t i = 0u; i < nChunks; i++) {
		const uint64_t thisLen = (rem > chunkBytes) ? chunkBytes : rem;
		IOBufferMemoryDescriptor * sub = IOBufferMemoryDescriptor::inTaskWithOptions(
		    kernel_task, opts, (vm_size_t)thisLen, PAGE_SIZE);
		if (sub == NULL) {
			for (uint32_t j = built; j > 0u; j--) {
				chunks[j - 1u]->release();
			}
			return NULL;
		}
		if (needFlushZero) {
			hakios_gpu_to_memory(sub->getBytesNoCopy(), thisLen);
		}
		chunks[built++] = sub;
		rem -= thisLen;
	}
	IOMultiMemoryDescriptor * multi = IOMultiMemoryDescriptor::withDescriptors(
	    chunks, built, kIODirectionInOut, false);
	for (uint32_t j = built; j > 0u; j--) {
		chunks[j - 1u]->release();
	}
	return multi;
}

static inline IOMemoryDescriptor *
gpuAllocGemMemory(uint64_t size)
{
	const IOOptionBits opts = kIODirectionInOut | kIOMemoryKernelUserShared |
	    (gGPUCached ? 0 : kIOMapWriteCombineCache);
	if (gGPUK37Chunk != 0u) {
		uint32_t minMB = gGPUK37MinMB;
		if (minMB < 4u) minMB = 4u;
		else if (minMB > 64u) minMB = 64u;
		const uint64_t minBytes = (uint64_t)minMB << 20;
		if (size >= minBytes) {
			IOMemoryDescriptor * m = gpuAllocChunkedMemory(size);
			if (m != NULL) {
				__atomic_fetch_add(&gGPUK37ChunkedOk, 1ULL, __ATOMIC_RELAXED);
			}
			return m;
		}
	}
	IOMemoryDescriptor * single = IOBufferMemoryDescriptor::inTaskWithOptions(
	    kernel_task, opts, (vm_size_t)size, PAGE_SIZE);
	if (single != NULL) {
		return single;
	}
	/* Transparent fragmentation fallback for 4 MiB < size < minBytes before any pool reclaim */
	if (gGPUK37Chunk != 0u && size > GPU_K37_CHUNK_SMALL_BYTES) {
		IOMemoryDescriptor * m = gpuAllocChunkedMemory(size);
		if (m != NULL) {
			__atomic_fetch_add(&gGPUK37ChunkedOk, 1ULL, __ATOMIC_RELAXED);
			return m;
		}
	}
	return NULL;
}

IOReturn
HakiosGPUUserClient::gemNew(struct msm_gem_new * request)
{
	uint64_t size = round_page_64(request->size), began = mach_absolute_time();
	struct gpu_buffer * b;
	IOMemoryDescriptor * memory;

	if (size == 0 || size > GPU_BUFFER_MAX) {
		return kIOReturnBadArgument;
	}
	if (gGPUK45Bucket != 0u) {
		size = hakios_k45_quantize_size(size, true);
	}
	/* one kept of this size and kind, if there is one (the one kept last: likeliest still in the caches' way) */
	IOLockLock(gGPULock);
	if (gpuIsQuiescingOrStopped()) {
		IOLockUnlock(gGPULock);
		return kIOReturnAborted;
	}
	if (!hakios_gpu_ready()) {
		IOLockUnlock(gGPULock);
		return kIOReturnNotReady;
	}
	if (gGPUFastKeep != 0u && gGPUKeep != 0u && fLeftCount > 0u) {
		/* r892 K29B: 查 fKept 前先将 fLeft 中已过 450ms 冷静期且完工的 BO 收池，消除过期滞留 miss */
		reap(false, false);
	}
	/* r901 K38B: 同进程 16..64MiB 分块 GEM 热池零拷贝极速命中 (0 alloc / 0 SMMU map / 0 TLB) */
	if (gGPUK38ChunkKeep != 0u && gGPUKeep == 1u &&
	    size >= GPU_K38_CHUNK_MIN_BYTES && size <= GPU_K38_CHUNK_MAX_BYTES) {
		uint64_t chunkTtl = 0ULL;
		nanoseconds_to_absolutetime((uint64_t)GPU_K38_CHUNK_TTL_SEC * NSEC_PER_SEC, &chunkTtl);
		struct gpu_kept * cExact = NULL;
		struct gpu_kept * cApprox = NULL;
		const uint64_t cMaxReuse = size + GPU_K38_CHUNK_SLACK_BYTES;
		for (uint32_t ci = 0u; ci < GPU_K38_CHUNK_KEPT_SLOTS; ci++) {
			struct gpu_kept * ck = &fChunkKept[ci];
			if (ck->memory != NULL && began > ck->since && (began - ck->since) > chunkTtl) {
				dropChunkKeptLocked(ck);
			}
			if (ck->memory == NULL || ck->flags != request->flags || ck->coherent != gGPUCached) {
				continue;
			}
			if (ck->size == size) {
				if (cExact == NULL || ck->since > cExact->since) {
					cExact = ck;
				}
			} else if (cExact == NULL && ck->size > size && ck->size <= cMaxReuse) {
				if (cApprox == NULL || ck->size < cApprox->size || (ck->size == cApprox->size && ck->since > cApprox->since)) {
					cApprox = ck;
				}
			}
		}
		struct gpu_kept * cPick = (cExact != NULL) ? cExact : cApprox;
		for (uint32_t n = 0; cPick != NULL && n < GPU_BUFFERS; n++) {
			uint32_t h = (fNextBuffer + n) % GPU_BUFFERS;
			if (fBuffers[h].memory == NULL) {
				const uint64_t keptSize = cPick->size;
				b = &fBuffers[h];
				bzero(b, sizeof(*b));
				b->memory = cPick->memory;
				b->kernel = NULL;
				b->address = cPick->address;
				b->size = keptSize;
				b->flags = cPick->flags;
				b->coherent = cPick->coherent;
				b->directSlot = -1;
				fNextBuffer = h + 1;
				fBufferCount++;
				fBufferBytes += keptSize;
				if (h + 1u > fMaxBufferEnd) {
					fMaxBufferEnd = h + 1u;
				}
				request->handle = h + 1;
				cPick->memory = NULL;
				fChunkKeptBytes = (fChunkKeptBytes >= keptSize) ? (fChunkKeptBytes - keptSize) : 0ULL;
				gGPUStat.given_again++;
				__atomic_fetch_add(&gGPUK38ChunkHit, 1ULL, __ATOMIC_RELAXED);
				IOLockUnlock(gGPULock);
				gpuDrainDeferredCooperativeUnlocked(fIsCompositor);
				return kIOReturnSuccess;
			}
		}
	}
	struct gpu_kept * found = NULL;
	struct gpu_kept * approx = NULL;
	/* <= 1 MiB 中小临时纹理/UI 贴图允许 50% 向上近似复用，> 1 MiB 维持 25%（上限 2 MiB），大幅削减切页/点击期新分配抖动 */
	const uint64_t slack = (size <= (1ull << 20)) ? (size >> 1) : MIN(size >> 2, 2ull << 20);
	const uint64_t maxReuse = size + slack;
	uint64_t old;

	uint64_t k45GraceTicks = 0ULL;
	uint64_t k45IdleTicks = 0ULL;
	const bool k45CanSpill = (gGPUK45SpillDonate != 0u && gGPUK34GKept != 0u && gGPUKeep != 0u &&
	    gGPUGlobalKeptBytes < GPU_GLOBAL_KEPT_MAX_BYTES);
	const bool k45Denied = (k45CanSpill && !fIsK44BExempt && fTask != NULL && task_is_gpu_denied(fTask) != 0);
	uint32_t k45SpillLeft = k45CanSpill ? HAKIOS_K45_SPILL_SCAN_BUDGET : 0u;
	if (k45CanSpill) {
		nanoseconds_to_absolutetime((uint64_t)GPU_UNMAP_GRACE_MS * NSEC_PER_MSEC, &k45GraceTicks);
		nanoseconds_to_absolutetime(HAKIOS_K45_SPILL_IDLE_SEC * NSEC_PER_SEC, &k45IdleTicks);
	}
	nanoseconds_to_absolutetime(GPU_KEPT_SECONDS * NSEC_PER_SEC, &old);
	for (uint32_t i = 0; fKept != NULL && i < GPU_KEPT; i++) {
		struct gpu_kept * k = &fKept[i];

		if (k->memory != NULL && began > k->since && began - k->since > old) {
			dropKept(k);
		}
		if (k->memory == NULL) {
			continue;
		}
		const bool isReqCandidate = (k->flags == request->flags && k->size >= size && k->size <= maxReuse);
		if (!isReqCandidate && k45SpillLeft > 0u && began >= k->since) {
			const uint64_t dsz = k->size;
			if ((gGPUGlobalKeptBytes + dsz <= GPU_GLOBAL_KEPT_MAX_BYTES) &&
			    hakios_k45_spill_eligible(true, true, dsz, k->kernel != NULL) &&
			    hakios_k45_idle_spill_due(fIsCompositor, k45Denied, began - k->since, k45GraceTicks, k45IdleTicks)) {
				if (globalKeptTryPushNoEvictLocked(k)) {
					keptAccountSubLocked(dsz);
					__atomic_fetch_add(&gGPUK45SpillDonates, 1ULL, __ATOMIC_RELAXED);
					k45SpillLeft--;
					continue;
				}
				k45SpillLeft = 0u;
			}
		}
		if (k->flags != request->flags) {
			continue;
		}
		/* 优先精确大小复用（最新最热）；未命中时按 slack 向上最小冗余复用，大幅降低应用内切页/点击分配抖动 */
		if (k->size == size) {
			if (found == NULL || k->since > found->since) {
				found = k;
			}
		} else if (found == NULL && k->size > size && k->size <= maxReuse) {
			if (approx == NULL || k->size < approx->size || (k->size == approx->size && k->since > approx->since)) {
				approx = k;
			}
		}
	}
	if (found == NULL) {
		found = approx;
	}
	for (uint32_t n = 0; found != NULL && n < GPU_BUFFERS; n++) {
		uint32_t h = (fNextBuffer + n) % GPU_BUFFERS;

		if (fBuffers[h].memory == NULL) {
			const uint64_t keptSize = found->size;
			b = &fBuffers[h];
			bzero(b, sizeof(*b));
			b->memory = found->memory;
			b->kernel = found->kernel;
			b->address = found->address;
			b->size = keptSize;
			b->flags = found->flags;
			b->coherent = found->coherent;
			b->directSlot = -1;
			fNextBuffer = h + 1;
			fBufferCount++;
			fBufferBytes += keptSize;
			if (h + 1u > fMaxBufferEnd) {
				fMaxBufferEnd = h + 1u;
			}
			request->handle = h + 1;
			found->memory = NULL;
			keptAccountSubLocked(keptSize);
			gGPUStat.given_again++;
			IOLockUnlock(gGPULock);
			gpuDrainDeferredCooperativeUnlocked(fIsCompositor);
			if (gGPUKeep == 2) {
				bzero(b->kernel, (size_t) b->size);
			}
			return kIOReturnSuccess;
		}
	}
	/* r892 K29B: 若 fKept 未命中且本客户端 0 在途 submit，原地复活 fLeft 中硬件已完工的同进程私有 BO：
	 * 全程 0 hakios_gpu_unmap / 0 hakios_gpu_map / 0 TLBIASID，SMMU 页表不动，0 SMMU Fault 风险 */
	const uint32_t curInFlight = __atomic_load_n(&fInFlightSubmits, __ATOMIC_ACQUIRE);
	if (found == NULL && gGPUFastKeep != 0u && gGPUKeep != 0u && fLeft != NULL && fLeftCount > 0u &&
	    (curInFlight == 0u || gGPUK39Revive != 0u)) {
		uint32_t revExact = UINT32_MAX;
		uint32_t revApprox = UINT32_MAX;
		for (uint32_t li = 0u; li < fLeftCount; li++) {
			struct gpu_left * left = &fLeft[li];
			if (left->surface != NULL || left->client || left->direct || left->memory == NULL) {
				continue;
			}
			if (curInFlight != 0u && !left->safeToRevive) {
				continue;
			}
			if (left->flags != request->flags || left->coherent != gGPUCached) {
				continue;
			}
			if (left->fence != 0u && !hakios_gpu_done(left->fence)) {
				continue;
			}
			if (OSDynamicCast(IOBufferMemoryDescriptor, left->memory) == NULL) {
				continue;
			}
			if (left->size == size) {
				if (revExact == UINT32_MAX || left->retireUntil > fLeft[revExact].retireUntil) {
					revExact = li;
				}
			} else if (revExact == UINT32_MAX && left->size > size && left->size <= maxReuse) {
				if (revApprox == UINT32_MAX || left->size < fLeft[revApprox].size ||
				    (left->size == fLeft[revApprox].size && left->retireUntil > fLeft[revApprox].retireUntil)) {
					revApprox = li;
				}
			}
		}
		const uint32_t pick = (revExact != UINT32_MAX) ? revExact : revApprox;
		if (pick != UINT32_MAX) {
			for (uint32_t n = 0; n < GPU_BUFFERS; n++) {
				uint32_t h = (fNextBuffer + n) % GPU_BUFFERS;
				if (fBuffers[h].memory == NULL) {
					struct gpu_left rev = fLeft[pick];
					const uint64_t revSize = rev.size;
					fLeft[pick] = fLeft[--fLeftCount];
					fLeftBytes = (fLeftBytes >= revSize) ? (fLeftBytes - revSize) : 0ULL;
					b = &fBuffers[h];
					bzero(b, sizeof(*b));
					b->memory = rev.memory;
					b->kernel = (uint8_t *) OSDynamicCast(IOBufferMemoryDescriptor, rev.memory)->getBytesNoCopy();
					b->address = rev.address;
					b->size = revSize;
					b->flags = rev.flags;
					b->coherent = rev.coherent;
					b->directSlot = -1;
					fNextBuffer = h + 1;
					if (h + 1u > fMaxBufferEnd) {
						fMaxBufferEnd = h + 1u;
					}
					fBufferCount++;
					fBufferBytes += revSize;
					request->handle = h + 1;
					gGPUStat.given_again++;
					__atomic_fetch_add(&gGPUK29GemRevived, 1ULL, __ATOMIC_RELAXED);
					__atomic_fetch_add(&gGPUK39LeftRevived, 1ULL, __ATOMIC_RELAXED);
					IOLockUnlock(gGPULock);
					gpuDrainDeferredCooperativeUnlocked(fIsCompositor);
					if (gGPUKeep == 2) {
						bzero(b->kernel, (size_t) b->size);
					}
					return kIOReturnSuccess;
				}
			}
		}
	}
	/* r896 K34B: 跨进程全局空闲池复用（锁外 bzero 100% 进程内存隔离，0 alloc / 0 map / 0 TLBIASID） */
	struct gpu_kept gk = {};
	const bool gotGlobal = (found == NULL && fBufferCount < GPU_BUFFERS && gGPUK34GKept != 0u && gGPUKeep != 0u &&
	    size <= GPU_GLOBAL_KEPT_MAX_OBJ &&
	    globalKeptTakeLocked(size, maxReuse, request->flags, gGPUCached, began, old, &gk));
	IOLockUnlock(gGPULock);
	gpuDrainDeferredCooperativeUnlocked(fIsCompositor);
	if (gotGlobal) {
		bzero(gk.kernel, (size_t)gk.size);
		if (gk.coherent && !(hakios_gpu_is_coherent != NULL && hakios_gpu_is_coherent())) {
			hakios_gpu_to_memory(gk.kernel, gk.size);
		}
		IOLockLock(gGPULock);
		if (!gpuIsQuiescingOrStopped() && hakios_gpu_ready() && !isInactive()) {
			for (uint32_t n = 0; n < GPU_BUFFERS; n++) {
				uint32_t h = (fNextBuffer + n) % GPU_BUFFERS;
				if (fBuffers[h].memory == NULL) {
					b = &fBuffers[h];
					bzero(b, sizeof(*b));
					b->memory = gk.memory;
					b->kernel = gk.kernel;
					b->address = gk.address;
					b->size = gk.size;
					b->flags = gk.flags;
					b->coherent = gk.coherent;
					b->directSlot = -1;
					fNextBuffer = h + 1;
					if (h + 1u > fMaxBufferEnd) {
						fMaxBufferEnd = h + 1u;
					}
					fBufferCount++;
					fBufferBytes += gk.size;
					request->handle = h + 1;
					gGPUStat.given_again++;
					__atomic_fetch_add(&gGPUK34GKeptHit, 1ULL, __ATOMIC_RELAXED);
					IOLockUnlock(gGPULock);
					return kIOReturnSuccess;
				}
			}
		}
		/* 退场或句柄满兜底：安全解绑并释放，零泄漏 */
		if (hakios_gpu_ready()) {
			gpuRecordUnmapLocked(gk.address, gk.size, 0u, 6u, "gkept-abort");
			hakios_gpu_unmap(gk.address, gk.size);
			hakios_gpu_address_free(gk.address, gk.size);
		}
		IOLockUnlock(gGPULock);
		gk.memory->release();
		return gpuIsQuiescingOrStopped() ? kIOReturnAborted : kIOReturnNoMemory;
	}
	/* r899 K37A: >=16 MiB direct 4/8 MiB chunked alloc; 4..16 MiB single-fail chunked fallback */
	memory = gpuAllocGemMemory(size);
	if (memory == NULL) {
		if (gGPUK36OomReclaim != 0u) {
			/*
			 * r898 K36A + r899 K37B 三段 OOM 防核爆回收（严格 DAG 锁序 + 2000ms CAS 反抖动冷却）：
			 *   仅当连 4 MiB 子块或 <=4 MiB 单块都分配失败（真实物理内存压力）时进入；
			 *   Stage 2/3 受原子 CAS 2000ms 冷却保护，杜绝连续重试反复清光 MiniIOSurface 热池。
			 */
			IOLockLock(gGPULock);
			uint64_t reclaimedGem = purgeAllClientsGemKeptLocked();
			bool quiescingNow = gpuIsQuiescingOrStopped();
			IOLockUnlock(gGPULock);
			gpuDrainDeferredUnlocked();
			if (quiescingNow) {
				return kIOReturnAborted;
			}
			if (reclaimedGem > 0ULL) {
				IOLog("HakiosGPU: K36A stage1 reclaimed %llu MB idle GEM across clients before retrying %llu-byte alloc\n",
				    reclaimedGem >> 20, size);
				memory = gpuAllocGemMemory(size);
				if (memory != NULL) {
					__atomic_fetch_add(&gGPUK36OomSaved, 1ULL, __ATOMIC_RELAXED);
				}
			}
			bool k37CooldownHit = false;
			if (memory == NULL && MiniIOSurfacePurgeKept != NULL) {
				bool allowSurfPurge = true;
				const uint32_t cdMs = gGPUK37OomCooldownMs;
				const uint64_t nowAbs = mach_absolute_time();
				if (cdMs > 0u) {
					uint64_t cdTicks = 0ULL;
					nanoseconds_to_absolutetime((uint64_t)cdMs * NSEC_PER_MSEC, &cdTicks);
					uint64_t prevAbs = __atomic_load_n(&gGPUK37LastSurfPurgeAbs, __ATOMIC_ACQUIRE);
					if (prevAbs != 0ULL && nowAbs >= prevAbs && (nowAbs - prevAbs) < cdTicks) {
						allowSurfPurge = false;
					} else if (!__atomic_compare_exchange_n(&gGPUK37LastSurfPurgeAbs, &prevAbs, nowAbs,
					    false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
						allowSurfPurge = false;
					}
				}
				if (allowSurfPurge) {
					uint64_t reclaimedSurf = MiniIOSurfacePurgeKept();
					if (reclaimedSurf > 0ULL) {
						__atomic_fetch_add(&gGPUK36SurfReclaimedBytes, reclaimedSurf, __ATOMIC_RELAXED);
						IOLog("HakiosGPU: K36A stage2 reclaimed %llu MB MiniIOSurface kept before retrying %llu-byte alloc\n",
						    reclaimedSurf >> 20, size);
						memory = gpuAllocGemMemory(size);
						if (memory != NULL) {
							__atomic_fetch_add(&gGPUK36OomSaved, 1ULL, __ATOMIC_RELAXED);
						}
					}
				} else {
					k37CooldownHit = true;
					__atomic_fetch_add(&gGPUK37CooldownSkips, 1ULL, __ATOMIC_RELAXED);
				}
			}
			if (memory == NULL && !k37CooldownHit) {
				IOLockLock(gGPULock);
				uint64_t reclaimedSelf = purgeAllKept();
				quiescingNow = gpuIsQuiescingOrStopped();
				IOLockUnlock(gGPULock);
				gpuDrainDeferredUnlocked();
				if (quiescingNow) {
					return kIOReturnAborted;
				}
				if (reclaimedSelf > 0ULL) {
					IOLog("HakiosGPU: reclaimed %llu MB from kept pool before retrying %llu-byte alloc\n",
					    reclaimedSelf >> 20, size);
					memory = gpuAllocGemMemory(size);
				}
			}
		} else {
			/* Kill-Switch gpu_k36_oom=0: 100% 回退 r897 原逻辑 */
			IOLockLock(gGPULock);
			uint64_t reclaimed = globalKeptPurgeLocked() + purgeAllKept();
			bool quiescingNow = gpuIsQuiescingOrStopped();
			IOLockUnlock(gGPULock);
			gpuDrainDeferredUnlocked();
			if (quiescingNow) {
				return kIOReturnAborted;
			}
			if (reclaimed > 0) {
				IOLog("HakiosGPU: reclaimed %llu MB from kept pool before retrying %llu-byte alloc\n",
				    reclaimed >> 20, size);
				memory = gpuAllocGemMemory(size);
			}
		}
	}
	if (memory == NULL) {
		IOLog("HakiosGPU: no memory for a buffer of %llu bytes (%u buffers, %llu MB with this client)\n", size, fBufferCount,
		    fBufferBytes >> 20);
		return kIOReturnNoMemory;
	}
	IOBufferMemoryDescriptor * singleMem = OSDynamicCast(IOBufferMemoryDescriptor, memory);
	if (singleMem != NULL && gGPUCached && !(hakios_gpu_is_coherent != NULL && hakios_gpu_is_coherent())) {
		hakios_gpu_to_memory(singleMem->getBytesNoCopy(), size);
	}
	struct gpu_map_seg preSegs[GPU_PRESAMPLE_SEGS];
	const uint32_t preCount = gpuPresampleSegments(memory, 0, size, preSegs, GPU_PRESAMPLE_SEGS);

	IOLockLock(gGPULock);
	if (gpuIsQuiescingOrStopped()) {
		IOLockUnlock(gGPULock);
		memory->release();
		return kIOReturnAborted;
	}
	b = newBuffer(memory, 0, size, request->flags, &request->handle, gGPUCached, preSegs, preCount);
	if (b != NULL) {
		b->memory = memory;
		b->kernel = (singleMem != NULL) ? (uint8_t *) singleMem->getBytesNoCopy() : NULL;
		gGPUStat.made++;
		gGPUStat.making += mach_absolute_time() - began;
	}
	IOLockUnlock(gGPULock);
	gpuDrainDeferredCooperativeUnlocked(fIsCompositor);
	if (b == NULL) {
		memory->release();
		return kIOReturnNoMemory;
	}
	return kIOReturnSuccess;
}

/*
 * The memory of an IOSurface as a buffer: its pixels, from the page after the surface's shared
 * state on (MiniIOSurface.h). The surface is held for as long as the buffer is there. A surface
 * that is a buffer of this client's already is that buffer again, as with Linux's handles: so
 * the client must not be giving that buffer back at the same moment (freedreno asks under the
 * lock it gives buffers back under). Asked only to describe (kHakiosDescribe), no buffer is made.
 */
IOReturn
HakiosGPUUserClient::surfaceBuffer(struct hakios_surface * request)
{
	if (gpuIsQuiescingOrStopped()) {
		return kIOReturnAborted;
	}
	/* AdrenoZero-Direct 跨进程槽租约请求（复用 kHakiosSurface 零新增 ioctl 结构体） */
	if (request->surface == kHakiosDirectLeaseId) {
		if (hakios_fuxi_dpu_lease_direct == NULL) {
			return kIOReturnUnsupported;
		}
		const int prevSlot = (request->offset < 4u) ? (int) request->offset : -1;
		const uint32_t prevGen = request->width;
		uint32_t gen = 0u;
		uint32_t recSid = 0u, recIdx = 0u;
		const int slot = hakios_fuxi_dpu_lease_direct(prevSlot, prevGen, &gen, &recSid, &recIdx);
		if (slot < 0 || slot >= 4 || gen == 0u) {
			return kIOReturnBusy;
		}
		/* 租出瞬间立即标记该槽待 submit，防止任何竞态把 4 帧前旧 fence 误判为本帧已完工 */
		__atomic_store_n(&gGPUDirectSlotPendingGen[slot], gen, __ATOMIC_RELEASE);
		fUsedDirect = true;
		request->handle = (uint32_t) slot | (recSid != 0u ? (0x10u | ((recIdx & 1u) << 5)) : 0u);
		request->offset = gen;
		request->rowBytes = 4352u;
		request->width = 1080u;
		request->height = 2400u;
		request->pixelFormat = 0x42475241u; /* 'BGRA' */
		request->planes = recSid;
		request->size = recIdx;
		return kIOReturnSuccess;
	}
	/* AdrenoZero-Direct 物理显存直映：保留 ID 0xF0000000..0xF0000003 映射 cont_splash_region 4 槽 (1080x2400, stride=4352)，0 字节 dc civac */
	if (request->surface >= kHakiosDirectSlotBase && request->surface < kHakiosDirectSlotBase + 4u) {
		if (hakios_fuxi_dpu_direct_phys == NULL) {
			return kIOReturnUnsupported;
		}
		const uint32_t slot = request->surface - kHakiosDirectSlotBase;
		uint32_t mapBytes = 0u, stride = 0u;
		const uint32_t phys = hakios_fuxi_dpu_direct_phys(slot, &mapBytes, &stride);
		if (phys == 0u || mapBytes == 0u || stride == 0u || mapBytes > GPU_BUFFER_MAX) {
			return kIOReturnNotFound;
		}
		request->size = mapBytes;
		request->offset = 0u;
		request->rowBytes = stride;
		request->width = 1080u;
		request->height = 2400u;
		request->pixelFormat = 0x42475241u; /* 'BGRA' */
		request->planes = 0u;
		if (request->handle == kHakiosDescribe) {
			request->handle = 0u;
			return kIOReturnSuccess;
		}
		IOMemoryDescriptor * dmem = IOMemoryDescriptor::withPhysicalAddress((IOPhysicalAddress) phys, mapBytes, kIODirectionInOut);
		if (dmem == NULL) {
			return kIOReturnNoMemory;
		}
		const struct gpu_map_seg directSeg = { (addr64_t) phys, (uint64_t) mapBytes };
		struct gpu_buffer * db = NULL;
		IOLockLock(gGPULock);
		if (!hakios_gpu_ready()) {
			IOLockUnlock(gGPULock);
			dmem->release();
			return kIOReturnNotReady;
		}
		for (uint32_t i = 0; i < GPU_BUFFERS; i++) {
			if (fBuffers[i].memory != NULL && fBuffers[i].directSlot == (int8_t) slot) {
				db = &fBuffers[i];
				request->handle = i + 1;
				break;
			}
		}
		if (db != NULL) {
			dmem->release();
		} else if ((db = newBuffer(dmem, 0, mapBytes, 0, &request->handle, false, &directSeg, 1u)) != NULL) {
			db->memory = dmem;
			db->kernel = NULL;
			db->surface = NULL;
			db->directSlot = (int8_t) slot;
			fUsedDirect = true;
			gGPUStat.surfaces++;
		}
		IOLockUnlock(gGPULock);
		if (db == NULL) {
			dmem->release();
			return kIOReturnNoMemory;
		}
		return kIOReturnSuccess;
	}

	MiniIOSurface * s = MiniIOSurfaceCopy(request->surface);
	struct gpu_buffer * b = NULL;
	IOMemoryDescriptor * memory;
	uint64_t size, began = mach_absolute_time();

	if (s == NULL) {
		return kIOReturnNotFound;
	}
	const bool wantCoh = hakios_gpu_is_coherent != NULL && hakios_gpu_is_coherent() && hakios_gpu_map_coherent != NULL;
	size = round_page_64(s->info.allocSize);
	if (size == 0 || size > GPU_BUFFER_MAX) {
		MiniIOSurfaceDrop(s);
		return kIOReturnNoMemory;
	}
	IOMemoryDescriptor * backing = NULL;
	uint64_t backingOff = PAGE_SIZE;
	uint64_t mapSize = size;
	if (s->client != NULL) {
		/* 按 5 重硬条件安全放行可读写进程自有页 BGRA 零拷贝共享：
		 * 1) BGRA 单平面; 2) 64B pitch 对齐; 3) 整页地址与整页长度; 4) 可读写 client 描述符完整覆盖; 5) coh=1 双向硬件一致免 dc civac */
		const bool clientOk = wantCoh &&
		    s->info.pixelFormat == 0x42475241u &&
		    s->info.planeCount == 0u &&
		    (s->info.bytesPerRow & 63u) == 0u &&
		    (s->clientAddress & PAGE_MASK) == 0ULL &&
		    (s->info.allocSize & PAGE_MASK) == 0u &&
		    ((unsigned) s->client->getDirection() & (unsigned) kIODirectionInOut) == (unsigned) kIODirectionInOut &&
		    (uint64_t) s->client->getLength() >= size;
		if (!clientOk) {
			MiniIOSurfaceDrop(s);
			return kIOReturnUnsupported;
		}
		backing = s->client;
		backingOff = 0ULL;
	} else {
		backing = s->memory;
		backingOff = PAGE_SIZE;
		/* r868 (#1330): 映射与 IOVA 缓存统一用 backing 物理整页容量 (getCapacity - PAGE_SIZE) 而非可变 allocSize，
		 * 让 MiniIOSurface 向上兼容复用池中同一块物理内存的 (backing, PAGE_SIZE, mapSize, wantCoh) 成为 100% 不变量！
		 * request->size 保持精确 allocSize (0 ABI 变化)，解绑时按 b->size == mapSize 精确释放 (0 SMMU fault)。 */
		if (s->memory != NULL) {
			const uint64_t cap = (uint64_t) s->memory->getCapacity();
			if (cap > PAGE_SIZE) {
				const uint64_t avail = (cap - PAGE_SIZE) & ~(uint64_t) PAGE_MASK;
				if (avail >= size && avail <= GPU_BUFFER_MAX) {
					mapSize = avail;
				}
			}
		}
	}
	request->size = size;
	request->offset = s->info.offset;
	request->rowBytes = s->info.bytesPerRow;
	request->width = s->info.width;
	request->height = s->info.height;
	request->pixelFormat = s->info.pixelFormat;
	request->planes = s->info.planeCount;
	if (request->handle == kHakiosDescribe) {
		request->handle = 0;
		MiniIOSurfaceDrop(s);
		return kIOReturnSuccess;
	}
	memory = IOSubMemoryDescriptor::withSubRange(backing, backingOff, mapSize, kIODirectionInOut);
	if (memory == NULL) {
		MiniIOSurfaceDrop(s);
		return kIOReturnNoMemory;
	}
	/* r795/r866/r868: 大表面(>=4MB)与中小 UI 表面(PAGE_SIZE..<4MB)均按不变量 mapSize 查 SMMU IOVA 缓存 */
	if (s->client == NULL && mapSize >= GPU_SURF_SMALL_MIN_BYTES) {
		IOLockLock(gGPULock);
		if (!hakios_gpu_ready()) {
			IOLockUnlock(gGPULock);
			memory->release();
			MiniIOSurfaceDrop(s);
			return kIOReturnNotReady;
		}
		for (uint32_t i = 0; i < fMaxBufferEnd; i++) {
			if (fBuffers[i].memory != NULL && fBuffers[i].surface == s) {
				b = &fBuffers[i];
				request->handle = i + 1;
				break;
			}
		}
		if (b != NULL) {
			memory->release();
			MiniIOSurfaceDrop(s);
			gGPUStat.taking += mach_absolute_time() - began;
			IOLockUnlock(gGPULock);
			return kIOReturnSuccess;
		}
		if (gGPUFastKeep != 0u && gGPUKeep != 0u && fLeftCount > 0u) {
			/* r892 K29B: 查 fSurfKept 前先回收已到期 fLeft 条目入池 */
			reap(false, false);
		}
		uint64_t cachedAddr = 0ULL;
		if (takeSurfIova(backing, backingOff, mapSize, wantCoh, &cachedAddr)) {
			for (uint32_t i = 0; i < GPU_BUFFERS; i++) {
				if (fBuffers[i].memory == NULL) {
					b = &fBuffers[i];
					request->handle = i + 1;
					if (i + 1 > fMaxBufferEnd) {
						fMaxBufferEnd = i + 1;
					}
					break;
				}
			}
			if (b != NULL) {
				b->address = cachedAddr;
				b->size = mapSize;
				b->flags = 0u;
				b->seed = 0;
				b->pushed = 0;
				b->seen = false;
				b->coherent = wantCoh;
				b->hw_prescale_target = false;
				b->directSlot = -1;
				b->fence = 0;
				b->memory = memory;
				b->kernel = s->kbase + PAGE_SIZE;
				b->surface = s;
				b->physList = NULL;
				b->client = false;
				fBufferCount++;
				fBufferBytes += mapSize;
				gGPUStat.surfaces++;
				gGPUStat.taking += mach_absolute_time() - began;
				IOLockUnlock(gGPULock);
				gpuDrainDeferredCooperativeUnlocked(fIsCompositor);
				return kIOReturnSuccess;
			}
			/* 极端情况无空闲 handle：安全解绑 cachedAddr */
			hakios_gpu_unmap(cachedAddr, mapSize);
			hakios_gpu_address_free(cachedAddr, mapSize);
			IOLockUnlock(gGPULock);
			memory->release();
			MiniIOSurfaceDrop(s);
			return kIOReturnNoMemory;
		}
		/* r892 K29B: 同 backing IOSurface 若尚在 fLeft 冷静期内（SMMU PTE 全程未拆、物理页仍钉住），
		 * 直接原址复活 left->address 并继承 left->fence（0 unmap / 0 map / 0 TLBIASID / 0 SMMU Fault） */
		if (gGPUFastKeep != 0u && gGPUKeep != 0u && backingOff == PAGE_SIZE &&
		    fLeft != NULL && fLeftCount > 0u) {
			for (uint32_t li = 0u; li < fLeftCount; li++) {
				struct gpu_left * left = &fLeft[li];
				if (left->surface != NULL && left->surface->client == NULL &&
				    left->surface->memory == backing && !left->direct &&
				    left->size == mapSize && left->coherent == wantCoh) {
					for (uint32_t hi = 0u; hi < GPU_BUFFERS; hi++) {
						if (fBuffers[hi].memory == NULL) {
							struct gpu_left rev = *left;
							fLeft[li] = fLeft[--fLeftCount];
							fLeftBytes = (fLeftBytes >= rev.size) ? (fLeftBytes - rev.size) : 0ULL;
							b = &fBuffers[hi];
							request->handle = hi + 1u;
							if (hi + 1u > fMaxBufferEnd) {
								fMaxBufferEnd = hi + 1u;
							}
							b->address = rev.address;
							b->size = mapSize;
							b->flags = 0u;
							b->seed = 0;
							b->pushed = 0;
							b->seen = false;
							b->coherent = wantCoh;
							b->hw_prescale_target = false;
							b->directSlot = -1;
							b->fence = rev.fence;
							b->memory = memory;
							b->kernel = s->kbase + PAGE_SIZE;
							b->surface = s;
							b->physList = NULL;
							b->client = false;
							fBufferCount++;
							fBufferBytes += mapSize;
							gGPUStat.surfaces++;
							if (mapSize >= GPU_SURF_KEPT_MIN_BYTES) {
								gGPUStat.surf_iova_hit++;
							} else {
								gGPUSurfSmallHit++;
							}
							__atomic_fetch_add(&gGPUK29SurfRevived, 1ULL, __ATOMIC_RELAXED);
							gGPUStat.taking += mach_absolute_time() - began;
							IOLockUnlock(gGPULock);
							if (rev.memory != NULL) {
								rev.memory->release();
							}
							if (rev.surface != NULL) {
								MiniIOSurfaceDrop(rev.surface);
							}
							return kIOReturnSuccess;
						}
					}
					break;
				}
			}
		}
		if (mapSize >= GPU_SURF_KEPT_MIN_BYTES) {
			gGPUStat.surf_iova_miss++;
		} else {
			gGPUSurfSmallMiss++;
		}
		IOLockUnlock(gGPULock);
		gpuDrainDeferredCooperativeUnlocked(fIsCompositor);
	}
	struct gpu_map_seg preSegs[GPU_PRESAMPLE_SEGS];
	const uint32_t preCount = gpuPresampleSegments(backing, backingOff, mapSize, preSegs, GPU_PRESAMPLE_SEGS);

	IOLockLock(gGPULock);
	if (!hakios_gpu_ready()) {
		IOLockUnlock(gGPULock);
		memory->release();
		MiniIOSurfaceDrop(s);
		return kIOReturnNotReady;
	}
	for (uint32_t i = 0; i < fMaxBufferEnd; i++) {
		if (fBuffers[i].memory != NULL && fBuffers[i].surface == s) {
			b = &fBuffers[i];
			request->handle = i + 1;
			break;
		}
	}
	if (b != NULL) {
		memory->release();
		MiniIOSurfaceDrop(s);
	} else if ((b = newBuffer(backing, backingOff, mapSize, 0u, &request->handle, true, preSegs, preCount, true)) != NULL) {
		b->memory = memory;
		b->kernel = s->client != NULL ? s->kpixels : (s->kbase + PAGE_SIZE);
		b->surface = s;
		gGPUStat.surfaces++;
	}
	gGPUStat.taking += mach_absolute_time() - began;
	IOLockUnlock(gGPULock);
	if (b == NULL) {
		memory->release();
		MiniIOSurfaceDrop(s);
		return kIOReturnNoMemory;
	}
	return kIOReturnSuccess;
}

/*
 * Pages of the client's own as a buffer, as Linux's userptr: wired for as long as the buffer is there,
 * entered into the GPU's address space, and seen by the kernel through a mapping of its own (for the
 * cache: they are ordinary memory, pushed out of this processor's cache at every submission that
 * names them). Vulkan's VK_EXT_external_memory_host over it (Turnip, tools/mesa/hakios-drm): Metal's
 * no-copy buffers, CoreAnimation's backing stores.
 */
IOReturn
HakiosGPUUserClient::userBuffer(struct hakios_user_memory * request)
{
	IOMemoryDescriptor * memory = NULL;
	struct gpu_buffer * b;
	uint64_t began = mach_absolute_time();

	if (gpuIsQuiescingOrStopped()) {
		return kIOReturnAborted;
	}

	if ((request->address & PAGE_MASK) || (request->size & PAGE_MASK) || request->size == 0 ||
	    request->size > GPU_BUFFER_MAX) {
		static uint32_t said;

		if (said++ < 8) {
			IOLog("HakiosGPU: pages at %#llx (%llu bytes) of the client's: not whole pages of %u bytes\n",
			    request->address, request->size, (unsigned) PAGE_SIZE);
		}
		return kIOReturnBadArgument;
	}
	/* pages the client may only read (a window server's view of another program's backing store): the GPU reads them only */
	IOReturn prepared = kIOReturnNoMemory;
	for (int pass = 0; pass < 2 && prepared != kIOReturnSuccess; pass++) {
		memory = IOMemoryDescriptor::withAddressRange(request->address, request->size,
		    pass == 0 ? kIODirectionInOut : kIODirectionOut, fTask);
		if (memory == NULL) {
			IOLog("HakiosGPU: pages at %#llx (%llu bytes) of the client's: no descriptor\n", request->address, request->size);
			return kIOReturnNoMemory;
		}
		prepared = memory->prepare();
		if (prepared != kIOReturnSuccess) {
			memory->release();
			memory = NULL;
		} else if (pass == 1) {
			request->flags |= MSM_BO_GPU_READONLY;
		}
	}
	if (memory == NULL) {
		static uint32_t said;

		if (said++ < 8) {
			IOLog("HakiosGPU: pages at %#llx (%llu bytes) of the client's cannot be wired: %#x\n",
			    request->address, request->size, prepared);
		}
		return kIOReturnVMError;
	}
	/* 若硬件双向 IO-Coherent 自证明已通过则直走 WBWA+SH_INNER 免刷缓存，无需再构建物理段缓存；否则在锁外合并物理段 */
	const bool wantCoh = hakios_gpu_is_coherent != NULL && hakios_gpu_is_coherent() && hakios_gpu_map_coherent != NULL;
	struct gpu_phys_list * physList = wantCoh ? NULL : gpuPhysListBuild(memory, request->size);
	struct gpu_map_seg preSegs[GPU_PRESAMPLE_SEGS];
	const uint32_t preCount = gpuPresampleSegments(memory, 0, request->size, preSegs, GPU_PRESAMPLE_SEGS);
	IOLockLock(gGPULock);
	b = newBuffer(memory, 0, request->size, request->flags, &request->handle, true, preSegs, preCount);
	if (b != NULL) {
		b->memory = memory;             /* (its pages unwired as it goes: IOGeneralMemoryDescriptor::free) */
		b->kernel = NULL;
		b->physList = physList;
		b->client = true;
		b->seen = true;
		gGPUStat.surfaces++;
	}
	gGPUStat.taking += mach_absolute_time() - began;
	IOLockUnlock(gGPULock);
	if (b == NULL) {
		static uint32_t said;

		if (said++ < 8) {
			IOLog("HakiosGPU: pages at %#llx (%llu bytes) of the client's: no room for them in the GPU\n",
			    request->address, request->size);
		}
		gpuPhysListRelease(physList);
		memory->complete();
		memory->release();
		return kIOReturnNoMemory;
	}
	return kIOReturnSuccess;
}

IOReturn
HakiosGPUUserClient::gemInfo(struct msm_gem_info * request)
{
	struct gpu_buffer * b;
	IOReturn ret = kIOReturnSuccess;

	IOLockLock(gGPULock);
	b = buffer(request->handle);
	if (b == NULL) {
		ret = kIOReturnBadArgument;
	} else if (request->info == MSM_INFO_GET_OFFSET) {
		request->value = (uint64_t) request->handle << 32;      /* nobody maps by it here */
	} else if (request->info == MSM_INFO_GET_IOVA) {
		request->value = b->address;
	} else if (request->info == MSM_INFO_GET_FLAGS) {
		request->value = b->flags;
	} else if (request->info != MSM_INFO_SET_NAME) {            /* a name for somebody's debugger: not kept */
		ret = kIOReturnUnsupported;
	}
	IOLockUnlock(gGPULock);
	return ret;
}

struct gpu_flush_item {
	IOMemoryDescriptor *    memory;
	uint8_t *               kernel;
	struct gpu_phys_list *  physList;
	uint64_t                size;
	uint32_t                handle;
	uint32_t                seed;
	bool                    client;
	bool                    is_surface;
};

IOReturn
HakiosGPUUserClient::submit(struct msm_gem_submit * request)
{
	struct msm_gem_submit_bo stack_bos[64];
	struct msm_gem_submit_cmd stack_cmds[16];
	struct gpu_flush_item stack_flushes[32];
	struct gpu_buffer * stack_buf_ptrs[128];
	struct msm_gem_submit_bo * bos = NULL;
	struct msm_gem_submit_cmd * cmds = NULL;
	struct gpu_flush_item * flushes = NULL;
	struct gpu_buffer ** buf_ptrs = NULL;
	uint32_t nflush = 0;
	uint64_t addresses[GPU_SUBMIT_CMDS];
	uint32_t words[GPU_SUBMIT_CMDS], count = 0;
	uint64_t began, nanos, again, clientAgain, flushed_bytes = 0, flushed_surf_bytes = 0, flushed_client_bytes = 0, skipped_bytes = 0, flush_elapsed = 0;
	bool inflight_counted = false;
	bool comp_counted = false;
	bool do_smmu_poll = false;
	IOReturn ret = kIOReturnBadArgument;
	hakios_k44b_action_t k44bAct = { false, false, false, false, 0u, 0u };

	if (gpuIsQuiescingOrStopped()) {
		request->fence = hakios_gpu_last();
		request->fence_fd = -1;
		return kIOReturnSuccess;
	}

	if (request->nr_cmds == 0 || request->nr_cmds > GPU_SUBMIT_CMDS || request->nr_bos == 0 || request->nr_bos > GPU_SUBMIT_BOS) {
		IOLog("HakiosGPU: a submission of %u command buffers in %u buffers: not taken\n", request->nr_cmds, request->nr_bos);
		return kIOReturnBadArgument;
	}
	bos = request->nr_bos <= 64 ? stack_bos : IONew(struct msm_gem_submit_bo, request->nr_bos);
	cmds = request->nr_cmds <= 16 ? stack_cmds : IONew(struct msm_gem_submit_cmd, request->nr_cmds);
	flushes = request->nr_bos <= 32 ? stack_flushes : IONew(struct gpu_flush_item, request->nr_bos);
	buf_ptrs = request->nr_bos <= 128 ? stack_buf_ptrs : NULL;
	if (bos == NULL || cmds == NULL || flushes == NULL) {
		ret = kIOReturnNoMemory;
		goto out;
	}
	if (copyin((user_addr_t) request->bos, bos, request->nr_bos * sizeof(*bos)) != 0 ||
	    copyin((user_addr_t) request->cmds, cmds, request->nr_cmds * sizeof(*cmds)) != 0) {
		ret = kIOReturnVMError;
		goto out;
	}
	if (fIsCompositor) {
		__atomic_add_fetch(&gCompositorWaiting, 1u, __ATOMIC_ACQ_REL);
		comp_counted = true;
	}
	/* r796 + r819-fastlane: 非 backboardd 客户端双级防堵（全部锁外无死锁）：
	 * 1) 门口直接让路：backboardd 正在门口等入环时，App 最多让路 1.8ms 让 0.6ms 合成 CB 抢先入环；
	 * 2) VSync 边缘防插队：距上次 120Hz 合成 6.2~9.0ms 窗口或合成器 CB 正在 GPU 执行时，
	 *    若本 App 已有 1 笔在途提交未完，则先等其收尾(上限 6ms)再发第 N+1 帧，消除 4.2ms 合成排队；
	 * 3) 平时前 6.2ms 全程保持 2 笔满血双缓冲并行，60Hz/静态场景零触发、零吞吐损失！ */
	if (!fIsCompositor && !fIsK44BExempt && gGPUK44BGpuDeny != 0u && hakios_gpu_ready() && !gpuIsQuiescingOrStopped()) {
		task_t k44bTask = (fTask != NULL) ? fTask : current_task();
		if (k44bTask != NULL && task_is_gpu_denied(k44bTask) != 0) {
			const uint64_t k44bNow = mach_absolute_time();
			const uint64_t k44bPrev = __atomic_load_n(&fK44BLastDenyAbs, __ATOMIC_RELAXED);
			uint64_t k44bElapsedUs = UINT64_MAX;
			if (k44bPrev != 0ULL && k44bNow > k44bPrev) {
				uint64_t k44bDtNs = 0ULL;
				absolutetime_to_nanoseconds(k44bNow - k44bPrev, &k44bDtNs);
				k44bElapsedUs = k44bDtNs / NSEC_PER_USEC;
			}
			const bool k44bCompWait = (__atomic_load_n(&gCompositorWaiting, __ATOMIC_ACQUIRE) != 0u);
			const uint32_t k44bCompFence = __atomic_load_n(&gCompositorLastFence, __ATOMIC_ACQUIRE);
			const bool k44bCompAct = (k44bCompFence != 0u && !hakios_gpu_done(k44bCompFence));
			k44bAct = hakios_k44b_decide(true, false, true, k44bCompWait, k44bCompAct, k44bElapsedUs);
			const bool k44bTouchAct = (gGPUK44BTouchGrace != 0u &&
			    hakios_cpufreq_touch_recent_ms != NULL &&
			    hakios_cpufreq_touch_recent_ms(HAKIOS_R925_K44B_TOUCH_GRACE_MS));
			if (hakios_r925_k44b_apply_touch_grace(gGPUK44BTouchGrace != 0u, k44bTouchAct, &k44bAct.pace_sleep_us)) {
				__atomic_fetch_add(&gGPUK44BTouchGraceHits, 1ULL, __ATOMIC_RELAXED);
			}
			if (k44bAct.is_denied) {
				__atomic_fetch_add(&gGPUK44BDenyHits, 1ULL, __ATOMIC_RELAXED);
				if (hakios_k46_bg_enter_pid != NULL && k44bTask != NULL &&
				    proc_get_effective_task_policy(k44bTask, TASK_POLICY_DARWIN_BG) != 0) {
					hakios_k46_bg_enter_pid(proc_selfpid());
				}
				bool k44bDidYield = false;
				if (k44bAct.serialize_inflight) {
					const uint32_t k44bPrev1 = __atomic_load_n(&fAppFenceRing[1], __ATOMIC_ACQUIRE);
					if (k44bPrev1 != 0u && !hakios_gpu_done(k44bPrev1)) {
						(void)gpuWaitUnlocked(k44bPrev1, HAKIOS_K44B_SERIAL_WAIT_MS, false, GPU_K39_WAIT_DOMAIN_APP);
						k44bDidYield = true;
					}
				}
				if (k44bAct.comp_yield_us > 0u) {
					for (uint32_t slept = 0u; slept < k44bAct.comp_yield_us && !gpuIsQuiescingOrStopped() && task_is_gpu_denied(k44bTask) != 0; slept += HAKIOS_K44B_COMP_SLICE_US) {
						if (__atomic_load_n(&gCompositorWaiting, __ATOMIC_ACQUIRE) == 0u) {
							const uint32_t cf = __atomic_load_n(&gCompositorLastFence, __ATOMIC_ACQUIRE);
							if (cf == 0u || hakios_gpu_done(cf)) {
								break;
							}
						}
						delay_for_interval(HAKIOS_K44B_COMP_SLICE_US, NSEC_PER_USEC);
						k44bDidYield = true;
					}
				}
				if (k44bAct.pace_sleep_us > 0u) {
					for (uint32_t slept = 0u; slept < k44bAct.pace_sleep_us && !gpuIsQuiescingOrStopped() && task_is_gpu_denied(k44bTask) != 0; slept += HAKIOS_K44B_PACE_SLICE_US) {
						const uint32_t rem = k44bAct.pace_sleep_us - slept;
						const uint32_t sl = (rem < HAKIOS_K44B_PACE_SLICE_US) ? rem : HAKIOS_K44B_PACE_SLICE_US;
						delay_for_interval(sl, NSEC_PER_USEC);
						k44bDidYield = true;
					}
				}
				if (k44bDidYield) {
					__atomic_fetch_add(&gGPUK44BYields, 1ULL, __ATOMIC_RELAXED);
				}
				__atomic_store_n(&fK44BLastDenyAbs, mach_absolute_time(), __ATOMIC_RELAXED);
			}
		} else if (__atomic_load_n(&fK44BLastDenyAbs, __ATOMIC_RELAXED) != 0ULL) {
			__atomic_store_n(&fK44BLastDenyAbs, 0ULL, __ATOMIC_RELAXED);
			if (hakios_k46_bg_thaw_pid != NULL) {
				hakios_k46_bg_thaw_pid(proc_selfpid());
			}
		} else if (hakios_k50_bg_fast_thaw_if_tracked != NULL) {
			hakios_k50_bg_fast_thaw_if_tracked(proc_selfpid());
		}
	}
	if (!fIsCompositor && hakios_gpu_ready() && !gpuIsQuiescingOrStopped()) {
		if (__atomic_load_n(&gCompositorWaiting, __ATOMIC_ACQUIRE) != 0u) {
			for (uint32_t w = 0; w < 12u && __atomic_load_n(&gCompositorWaiting, __ATOMIC_ACQUIRE) != 0u &&
			    !gpuIsQuiescingOrStopped(); w++) {
				delay_for_interval(150u, NSEC_PER_USEC);
			}
			__atomic_fetch_add(&gGPUStat.comp_yield, 1u, __ATOMIC_RELAXED);
		}
		const uint32_t compFence = __atomic_load_n(&gCompositorLastFence, __ATOMIC_ACQUIRE);
		const uint64_t compAt = __atomic_load_n(&gCompositorLastSubmitAbs, __ATOMIC_ACQUIRE);
		bool compWindow = (compFence != 0u && !hakios_gpu_done(compFence));
		if (!compWindow && compAt != 0ULL) {
			uint64_t nowAbs = mach_absolute_time();
			if (nowAbs > compAt) {
				uint64_t dtNs = 0ULL;
				absolutetime_to_nanoseconds(nowAbs - compAt, &dtNs);
				/* r858 P4: 收窄 compWindow 预让路窗 6.8~8.5ms 并将 prev1 上限从 6ms 降至 3ms，消除 5V5 cyld 提交气泡 */
				if (dtNs >= 6800ULL * NSEC_PER_USEC && dtNs <= 8500ULL * NSEC_PER_USEC) {
					compWindow = true;
				}
			}
		}
		if (compWindow) {
			const uint32_t prev1 = __atomic_load_n(&fAppFenceRing[1], __ATOMIC_ACQUIRE);
			if (prev1 != 0u && !hakios_gpu_done(prev1)) {
				(void)gpuWaitUnlocked(prev1, 3, false, GPU_K39_WAIT_DOMAIN_APP);
				__atomic_fetch_add(&gGPUStat.comp_yield, 1u, __ATOMIC_RELAXED);
			}
		}
		const uint32_t paceFence = __atomic_load_n(&fAppFenceRing[0], __ATOMIC_ACQUIRE);
		if (paceFence != 0u && !hakios_gpu_done(paceFence)) {
			(void)gpuWaitUnlocked(paceFence, 32, false, GPU_K39_WAIT_DOMAIN_APP);
			__atomic_fetch_add(&gGPUStat.app_paced, 1u, __ATOMIC_RELAXED);
		}
	}
	{
		const uint64_t k41LockT0 = fIsCompositor ? mach_absolute_time() : 0ULL;
		IOLockLock(gGPULock);
		if (fIsCompositor && k41LockT0 != 0ULL) {
			uint64_t k41WaitNs = 0ULL;
			absolutetime_to_nanoseconds(mach_absolute_time() - k41LockT0, &k41WaitNs);
			const uint64_t k41WaitUs = k41WaitNs / NSEC_PER_USEC;
			uint64_t prevMax = __atomic_load_n(&gGPUK41CompLockMaxUs, __ATOMIC_RELAXED);
			while (k41WaitUs > prevMax &&
			    !__atomic_compare_exchange_n(&gGPUK41CompLockMaxUs, &prevMax, k41WaitUs,
			        false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
			}
		}
	}
	if (!hakios_gpu_ready() || gpuIsQuiescingOrStopped()) {
		IOLockUnlock(gGPULock);
		if (gpuIsQuiescingOrStopped()) {
			request->fence = hakios_gpu_last();
			request->fence_fd = -1;
			ret = kIOReturnSuccess;
		} else {
			ret = kIOReturnNotReady;
		}
		goto out;
	}
	__atomic_add_fetch(&gInFlightSubmits, 1u, __ATOMIC_ACQ_REL);
	__atomic_add_fetch(&fInFlightSubmits, 1u, __ATOMIC_ACQ_REL);
	inflight_counted = true;
	/*
	 * 将耗时的 dc civac / flush_dcache64 缓存刷出移至全局 gGPULock 之外并行执行：
	 * 锁内仅收集需刷缓冲并 retain() 底层 memory 描述符保活（零 UAF），刷完后重新加锁再更新 seed/pushed 并提交 ring，
	 * 彻底消除跨进程 11MB 刷缓存锁死 backboardd glFlush 与 MiniIOSurfaceDrawn 的长尾卡顿。
	 */
	began = mach_absolute_time();
	nanoseconds_to_absolutetime(GPU_PUSH_AGAIN_MS * NSEC_PER_MSEC, &again);
	nanoseconds_to_absolutetime(GPU_CLIENT_PUSH_AGAIN_MS * NSEC_PER_MSEC, &clientAgain);
	for (uint32_t i = 0; i < request->nr_bos; i++) {
		struct gpu_buffer * b = buffer(bos[i].handle);

		if (buf_ptrs != NULL) {
			buf_ptrs[i] = b;
		}
		if (b == NULL) {
			static uint32_t sStaleHandleLogs = 0u;
			if (__atomic_fetch_add(&sStaleHandleLogs, 1u, __ATOMIC_RELAXED) < 32u) {
				IOLog("HakiosGPU: submit-STALE-HANDLE proc=%s handle=%u idx=%u/%u\n",
				    fProcName, bos[i].handle, i, request->nr_bos);
			}
			continue;
		}
		/* 本缓冲已按 WBWA+SH_INNER 硬件一致映射且开机双向自证明 PASS：彻底免除 dc civac / flush_dcache64，
		 * 仅靠出口 dsb ishst + 屏障保证 CPU 缓存写对 Adreno 740 硬件嗅探立即可见（零花屏风险） */
		const bool forceAllDc = (request->flags & 0x40000000u) != 0u;
		if (b->coherent && !forceAllDc) {
			if (b->surface != NULL || b->client || (b->seen && gGPUCached)) {
				skipped_bytes += b->size;
			}
			continue;
		}
		if (b->surface != NULL) {
			uint32_t seed = b->surface->shared()->seed;

			/* 精准识别 backboardd 独占 1125x2436 HK10 硬件预缩放纯 GPU 渲染目标（第 2400 行 16B 魔数）：
			 * 除首帧写入 16B 魔数外 CPU 永不写入像素，因 freedreno 对 blit 目标同打 READ|WRITE 标志，
			 * 命中后在首刷完成且 seed 未变时永久免刷 10.7MB dc civac，其余一切纹理严守 4ms 防抖音发闪 */
			if (!b->hw_prescale_target && b->kernel != NULL &&
			    b->surface->info.width == 1125u && b->surface->info.height == 2436u &&
			    b->surface->info.planeCount == 0 && b->surface->info.bytesPerRow >= 1080u * 4u &&
			    (uint64_t) 2400u * b->surface->info.bytesPerRow + 16u <= b->size) {
				const uint32_t * tag = (const uint32_t *) (b->kernel + (size_t) 2400u * b->surface->info.bytesPerRow);
				if (tag[0] == 0x484B3130u && tag[1] == 1080u && tag[2] == 2400u && tag[3] == 0xA7401080u) {
					b->hw_prescale_target = true;
				}
			}
			if (!forceAllDc && seed == b->seed && !b->seen && b->pushed != 0) {
				/* 首刷后：仅 backboardd HK10 硬件预缩放渲染目标永久免复刷；
				 * 移除宽泛的 !gpu_reads 跳过，杜绝 Non-Coherent SMMU 下 CPU 脏缓存行异步驱逐回写踩坏抖音视频帧发闪，
				 * 其余普通表面一律严格维持 4ms 保底刷新周期 */
				if (b->hw_prescale_target || (began - b->pushed < again)) {
					skipped_bytes += b->size;
					continue;
				}
			}
			b->memory->retain();
			struct gpu_flush_item * it = &flushes[nflush++];
			it->memory = b->memory;
			it->kernel = b->kernel;
			it->physList = NULL;
			it->size = b->size;
			it->handle = bos[i].handle;
			it->seed = seed;
			it->client = false;
			it->is_surface = true;
		} else if (b->client) {
			/* 只读用户页 (MSM_BO_GPU_READONLY) 首刷后永久免复刷；
			 * 可写 userptr 首次及跨帧 (>=4ms，严守 120Hz 半帧期保抖音 0 发闪) 100% 必刷，
			 * 仅跳过同一帧内多笔 sub-submit 反复重刷造成的内存总线阻塞 */
			const bool ro_client = (b->flags & MSM_BO_GPU_READONLY) != 0;
			if (!forceAllDc && b->pushed != 0 && (ro_client || (began - b->pushed < clientAgain))) {
				skipped_bytes += b->size;
				continue;
			}
			b->memory->retain();
			gpuPhysListRetain(b->physList);
			struct gpu_flush_item * it = &flushes[nflush++];
			it->memory = b->memory;
			it->kernel = NULL;
			it->physList = b->physList;
			it->size = b->size;
			it->handle = bos[i].handle;
			it->seed = 0;
			it->client = true;
			it->is_surface = false;
		} else if ((b->seen && gGPUCached) || (forceAllDc && b->kernel != NULL)) {
			b->memory->retain();
			struct gpu_flush_item * it = &flushes[nflush++];
			it->memory = b->memory;
			it->kernel = b->kernel;
			it->physList = NULL;
			it->size = b->size;
			it->handle = bos[i].handle;
			it->seed = 0;
			it->client = (b->kernel == NULL);
			it->is_surface = false;
		}
	}
	if (nflush > 0 && (request->flags & 0x40000000u) != 0u) {
		static uint32_t sR857DcLogs = 0u;
		if (__atomic_fetch_add(&sR857DcLogs, 1u, __ATOMIC_RELAXED) < 8u) {
			IOLog("HakiosGPU: r857-force-all-dcache proc=%s nflush=%u nr_bos=%u\n", fProcName, nflush, request->nr_bos);
		}
	}
	if (nflush > 0) {
		IOLockUnlock(gGPULock);
		for (uint32_t i = 0; i < nflush; i++) {
			struct gpu_flush_item * item = &flushes[i];

			if (item->client) {
				if (item->physList != NULL) {
					const struct gpu_phys_seg * segs = item->physList->segs;
					const uint32_t segCount = item->physList->count;
					for (uint32_t s = 0; s < segCount; s++) {
						flush_dcache64(segs[s].phys, (unsigned) segs[s].len, TRUE);
					}
					gpuPhysListRelease(item->physList);
					item->physList = NULL;
				} else {
					for (uint64_t offset = 0; offset < item->size;) {
						IOByteCount length = 0;
						addr64_t phys = item->memory->getPhysicalSegment(offset, &length, kIOMemoryMapperNone);

						if (phys == 0 || length == 0) {
							break;
						}
						length = MIN(length, item->size - offset);
						flush_dcache64(phys, (unsigned) length, TRUE);
						offset += length;
					}
				}
				flushed_client_bytes += item->size;
			} else {
				hakios_gpu_to_memory(item->kernel, item->size);
				if (item->is_surface) {
					flushed_surf_bytes += item->size;
				}
			}
			flushed_bytes += item->size;
			item->memory->release();
		}
		hakios_gpu_to_memory(NULL, 0);                 /* 刷缓存屏障，确保 GPU 读取前全量落盘 DRAM */
		flush_elapsed = mach_absolute_time() - began;
		IOLockLock(gGPULock);
		if (!hakios_gpu_ready()) {
			IOLockUnlock(gGPULock);
			if (__atomic_load_n(&gGPUStopped, __ATOMIC_ACQUIRE)) {
				request->fence = hakios_gpu_last();
				request->fence_fd = -1;
				ret = kIOReturnSuccess;
			} else {
				ret = kIOReturnNotReady;
			}
			goto out;
		}
		if (buf_ptrs != NULL) {
			for (uint32_t i = 0; i < request->nr_bos; i++) {
				buf_ptrs[i] = buffer(bos[i].handle);
			}
		}
		/* 缓存已确认落盘后再回写 seed/pushed，杜绝同进程并发提交跳过未完成的刷缓存 */
		for (uint32_t i = 0; i < nflush; i++) {
			struct gpu_buffer * b = buffer(flushes[i].handle);
			if (b == NULL) {
				continue;
			}
			if (flushes[i].is_surface && b->surface != NULL) {
				b->seed = flushes[i].seed;
				b->pushed = began;
			} else if (flushes[i].client && b->client) {
				b->pushed = began;
			}
		}
		gGPUStat.flushed += flushed_bytes;
		gGPUStat.flushed_surf += flushed_surf_bytes;
		gGPUStat.flushed_client += flushed_client_bytes;
		gGPUStat.flushed_skipped += skipped_bytes;
		gGPUStat.flushing += flush_elapsed;
	} else {
		__asm__ volatile ("dsb ishst" ::: "memory");
		hakios_gpu_to_memory(NULL, 0);
		gGPUStat.flushed_skipped += skipped_bytes;
		gGPUStat.flushing += mach_absolute_time() - began;
	}
	gGPUStat.buffers += request->nr_bos;
	for (uint32_t i = 0; i < request->nr_cmds; i++) {
		const uint32_t sidx = cmds[i].submit_idx;
		struct gpu_buffer * b = sidx < request->nr_bos ?
		    (buf_ptrs != NULL ? buf_ptrs[sidx] : buffer(bos[sidx].handle)) : NULL;

		if (cmds[i].type != MSM_SUBMIT_CMD_BUF) {
			continue;                               /* the other kinds are for a GPU shared between address spaces */
		}
		if (b == NULL || cmds[i].nr_relocs != 0 || (cmds[i].size & 3) || (cmds[i].submit_offset & 3) ||
		    (uint64_t) cmds[i].submit_offset + cmds[i].size > b->size) {
			IOLog("HakiosGPU: command buffer %u of a submission: buffer %u, offset %u, %u bytes, %u relocations: not taken\n",
			    i, cmds[i].submit_idx, cmds[i].submit_offset, cmds[i].size, cmds[i].nr_relocs);
			IOLockUnlock(gGPULock);
			goto out;
		}
		addresses[count] = b->address + cmds[i].submit_offset;
		words[count++] = cmds[i].size / 4;
	}
	request->fence = hakios_gpu_submit(addresses, words, count);
	if (request->fence != 0 && !k44bAct.suppress_launch_wf && hakios_launch_wf_note_gpu != NULL) {
		hakios_launch_wf_note_gpu(proc_selfpid());
	}
	if (gpu_log && request->fence != 0) {
		/* "tl: Q FENCE at US: N buffers, B of 4 MB or more, W words of commands": what was given (tl: q: what it took) */
		uint32_t big = 0, all_words = 0;
		uint64_t ns;

		for (uint32_t i = 0; i < request->nr_bos; i++) {
			struct gpu_buffer * b = buf_ptrs != NULL ? buf_ptrs[i] : buffer(bos[i].handle);

			big += b != NULL && b->size >= (4u << 20);
		}
		for (uint32_t i = 0; i < count; i++) {
			all_words += words[i];
		}
		absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
		hakios_tl("tl: Q %u at %llu: %u buffers, %u big, %u words\n", request->fence, ns / 1000, request->nr_bos, big, all_words);
	}
	if (request->flags & MSM_SUBMIT_FENCE_FD_OUT) {
		request->fence_fd = -1;
	}
	/*
	 * The surfaces named are being drawn into, or read, until this submission is done: the
	 * display's driver waits for that before it puts one on the panel (MiniIOSurfaceDrawn()).
	 * (freedreno names every buffer for reading and writing alike, so which it is cannot be
	 * told; the last submission of a frame names the surface the frame is drawn into.)
	 */
	{
		bool has_client_write = false;
		for (uint32_t i = 0; request->fence != 0 && i < request->nr_bos; i++) {
			struct gpu_buffer * b = buf_ptrs != NULL ? buf_ptrs[i] : buffer(bos[i].handle);

			if (b != NULL) {
				b->fence = request->fence;
				if (b->directSlot >= 0 && b->directSlot < 4) {
					__atomic_store_n(&gGPUDirectSlotFence[b->directSlot], request->fence, __ATOMIC_RELEASE);
					__atomic_store_n(&gGPUDirectSlotPendingGen[b->directSlot], 0u, __ATOMIC_RELEASE);
				} else if (b->surface != NULL) {
					b->surface->drawn = request->fence;
					if ((bos[i].flags & MSM_SUBMIT_BO_WRITE) != 0 && b->surface->shared() != NULL) {
						const uint32_t newSeed = __atomic_add_fetch(&b->surface->shared()->seed, 1u, __ATOMIC_RELEASE);
						if (b->hw_prescale_target) {
							b->seed = newSeed;
						}
					}
				} else if (b->client && (b->flags & MSM_BO_GPU_READONLY) == 0 && b->size >= (256u << 10)) {
					has_client_write = true;
				}
			}
		}
		if (request->fence != 0u) {
			fLastFence = request->fence;
		}
		if (has_client_write) {
			__atomic_store_n(&gGPUClientWriteFence, request->fence, __ATOMIC_RELEASE);
		}
		if (fIsCompositor) {
			if (request->fence != 0u) {
				__atomic_store_n(&gCompositorLastFence, request->fence, __ATOMIC_RELEASE);
				__atomic_store_n(&gCompositorLastSubmitAbs, mach_absolute_time(), __ATOMIC_RELEASE);
			}
		} else {
			const uint32_t prev1 = __atomic_load_n(&fAppFenceRing[1], __ATOMIC_RELAXED);
			__atomic_store_n(&fAppFenceRing[0], prev1, __ATOMIC_RELEASE);
			__atomic_store_n(&fAppFenceRing[1], request->fence, __ATOMIC_RELEASE);
		}
	}
	reap();
	if (request->fence == 0 && !gGPUReported) {
		gGPUReported = true;
		hakios_gpu_report("the ring is full");
	}
	if (fSubmits++ < 4) {
		/* (addresses and words are only set up to `count`: with no command buffer among the commands, the first would be stack garbage) */
		IOLog("HakiosGPU: submission %u: %u command buffers, the first at %#llx, %u words\n", request->fence, count,
		    count != 0 ? addresses[0] : 0ull, count != 0 ? words[0] : 0u);
	}
	/* every five seconds in which something was submitted: how much, and what it cost here */
	gGPUStat.submissions++;
	if (fIsCompositor) {
		gGPUStat.comp_subs++;
	} else {
		gGPUStat.app_subs++;
	}
	if (!fIsNonGameSystem && !k44bAct.suppress_3d_game) {
		const uint64_t k43_sec = __atomic_load_n(&gGPUK43OneSecAbs, __ATOMIC_RELAXED);
		const bool k43_act = hakios_k43_game_note_submit(&gGPUK43GameTracker, false, began, k43_sec);
		if (k43_act) {
			__atomic_store_n(&gGPUK43GameLastActiveAbs, gGPUK43GameTracker.last_active_ticks, __ATOMIC_RELEASE);
		}
		__atomic_store_n(&gGPUK43GameActiveAtomic, k43_act ? 1u : 0u, __ATOMIC_RELEASE);
	}
	gGPUStat.commands += count;
	if (gGPUStat.since == 0) {
		gGPUStat.since = began;
	}
	absolutetime_to_nanoseconds(mach_absolute_time() - gGPUStat.since, &nanos);
	if (nanos >= 5 * NSEC_PER_SEC) {
		uint64_t flushing, waiting, taking, worked;
		uint32_t timed, by[7];

		absolutetime_to_nanoseconds(gGPUStat.flushing, &flushing);
		const uint32_t statWaits = __atomic_exchange_n(&gGPUStat.waits, 0, __ATOMIC_RELAXED);
		const uint64_t statWaiting = __atomic_exchange_n(&gGPUStat.waiting, 0, __ATOMIC_RELAXED);
		absolutetime_to_nanoseconds(statWaiting, &waiting);
		absolutetime_to_nanoseconds(gGPUStat.taking, &taking);
		hakios_gpu_worked(&worked, &timed, by);
		uint64_t making;

		absolutetime_to_nanoseconds(gGPUStat.making, &making);
		const uint64_t k42DeferNow = __atomic_load_n(&gGPUK41DeferCount, __ATOMIC_RELAXED);
		const uint64_t k42CompLockMaxNow = __atomic_exchange_n(&gGPUK41CompLockMaxUs, 0ULL, __ATOMIC_RELAXED);
		IOLog("HakiosGPU: buffers: %u made in %llu us each, %u kept ones given again (%llu MB kept) [k29 fk=%llu grev=%llu srev=%llu gk=%llu/%llu(%lluMB) an=%llu gkp=%llu oom=%llu/%llu k37=%llu/%llu ck=%llu/%llu(%lluMB) k39w=%llu/%llu/%llu k39r=%llu/%llu k41a=%llu/%llu k42a=%llu/%llu k42_ovf=%llu k42_bg=%llu/%llu/%llu k44b=(en=%u,deny_hits=%llu,yields=%llu) k45=(bkt=%u,sm=%u,sp=%llu) k60=%llu/%llu/%llu/%llu]\n", gGPUStat.made,
		    gGPUStat.made ? making / NSEC_PER_USEC / gGPUStat.made : 0, gGPUStat.given_again, fKeptBytes >> 20,
		    (unsigned long long)__atomic_load_n(&gGPUFastKeptTotal, __ATOMIC_RELAXED),
		    (unsigned long long)__atomic_load_n(&gGPUK29GemRevived, __ATOMIC_RELAXED),
		    (unsigned long long)__atomic_load_n(&gGPUK29SurfRevived, __ATOMIC_RELAXED),
		    (unsigned long long)__atomic_load_n(&gGPUK34GKeptHit, __ATOMIC_RELAXED),
		    (unsigned long long)__atomic_load_n(&gGPUK34GKeptDonate, __ATOMIC_RELAXED),
		    (unsigned long long)(gGPUGlobalKeptBytes >> 20),
		    (unsigned long long)__atomic_load_n(&gGPUK34AntiNukeSaved, __ATOMIC_RELAXED),
		    (unsigned long long)__atomic_load_n(&gGPUK35GKeptPrioDonate, __ATOMIC_RELAXED),
		    (unsigned long long)__atomic_load_n(&gGPUK36OomSaved, __ATOMIC_RELAXED),
		    (unsigned long long)(__atomic_load_n(&gGPUK36SurfReclaimedBytes, __ATOMIC_RELAXED) >> 20),
		    (unsigned long long)__atomic_load_n(&gGPUK37ChunkedOk, __ATOMIC_RELAXED),
		    (unsigned long long)__atomic_load_n(&gGPUK37CooldownSkips, __ATOMIC_RELAXED),
		    (unsigned long long)__atomic_load_n(&gGPUK38ChunkHit, __ATOMIC_RELAXED),
		    (unsigned long long)__atomic_load_n(&gGPUK38ChunkPush, __ATOMIC_RELAXED),
		    (unsigned long long)(fChunkKeptBytes >> 20),
		    (unsigned long long)__atomic_load_n(&gGPUK39CompWaits, __ATOMIC_RELAXED),
		    (unsigned long long)__atomic_load_n(&gGPUK39AppWaits, __ATOMIC_RELAXED),
		    (unsigned long long)__atomic_load_n(&gGPUK39TailPrecise, __ATOMIC_RELAXED),
		    (unsigned long long)__atomic_load_n(&gGPUK39LeftRevived, __ATOMIC_RELAXED),
		    (unsigned long long)__atomic_load_n(&gGPUK39ReapEarlyKept, __ATOMIC_RELAXED),
		    (unsigned long long)k42DeferNow,
		    (unsigned long long)k42CompLockMaxNow,
		    (unsigned long long)k42DeferNow,
		    (unsigned long long)k42CompLockMaxNow,
		    (unsigned long long)__atomic_load_n(&gGPUK42OverflowCount, __ATOMIC_RELAXED),
		    (unsigned long long)__atomic_load_n(&gGPUK42AsyncDrained, __ATOMIC_RELAXED),
		    (unsigned long long)__atomic_load_n(&gGPUK42CloseYields, __ATOMIC_RELAXED),
		    (unsigned long long)__atomic_load_n(&gGPUK42CompSkipDrains, __ATOMIC_RELAXED),
		    gGPUK44BGpuDeny,
		    (unsigned long long)__atomic_load_n(&gGPUK44BDenyHits, __ATOMIC_RELAXED),
		    (unsigned long long)__atomic_load_n(&gGPUK44BYields, __ATOMIC_RELAXED),
		    gGPUK45Bucket != 0u ? 1u : 0u,
		    gGPUK45SmallIova != 0u ? 1u : 0u,
		    (unsigned long long)__atomic_load_n(&gGPUK45SpillDonates, __ATOMIC_RELAXED),
		    (unsigned long long)(__atomic_load_n(&gGPUR955K60GpuReclaimedBytes, __ATOMIC_RELAXED) >> 20),
		    (unsigned long long)(__atomic_load_n(&gGPUR955K60SurfReclaimedBytes, __ATOMIC_RELAXED) >> 20),
		    (unsigned long long)__atomic_load_n(&gGPUR955K60Sweeps, __ATOMIC_RELAXED),
		    (unsigned long long)__atomic_load_n(&gGPUR955K60DarkSweeps, __ATOMIC_RELAXED));
		const uint32_t cohActive = (hakios_gpu_is_coherent != NULL && hakios_gpu_is_coherent() && hakios_gpu_map_coherent != NULL) ? 1u : 0u;
		const uint64_t winMs = nanos / NSEC_PER_MSEC;
		const uint32_t appFpsX10 = (winMs > 0) ? (uint32_t)(((uint64_t)gGPUStat.app_subs * 10000ull + (winMs >> 1)) / winMs) : 0u;
		IOLog("HakiosGPU: %u submissions in %llu ms: %u command buffers and %u buffers named, %llu KB out of the cache "
		    "(surf %llu, client %llu, skipped %llu, coh=%u) in %llu us a submission; the GPU worked %llu us on each of %u (%u under 0.1 ms, %u under 0.25, %u under 0.5, "
		    "%u under 1, %u under 2, %u under 4, %u longer; %llu ms in all); %u waits of %llu us, %u over before they "
		    "began; %u IOSurfaces taken as buffers in %llu us each (iova=%u/%u/%u,%lluMB siova=%u/%u/%u,%lluMB pace=%u cyld=%u comp=%u app=%u/%u.%ufps); %u buffers, %llu MB\n",
		    gGPUStat.submissions, winMs, gGPUStat.commands, gGPUStat.buffers,
		    (gGPUStat.flushed >> 10) / gGPUStat.submissions,
		    (gGPUStat.flushed_surf >> 10) / gGPUStat.submissions,
		    (gGPUStat.flushed_client >> 10) / gGPUStat.submissions,
		    (gGPUStat.flushed_skipped >> 10) / gGPUStat.submissions,
		    cohActive,
		    flushing / NSEC_PER_USEC / gGPUStat.submissions,
		    timed ? worked / timed : 0, timed, by[0], by[1], by[2], by[3], by[4], by[5], by[6], worked / 1000,
		    statWaits, statWaits ? waiting / NSEC_PER_USEC / statWaits : 0, gGPUStat.over,
		    gGPUStat.surfaces, gGPUStat.surfaces ? taking / NSEC_PER_USEC / gGPUStat.surfaces : 0,
		    gGPUStat.surf_iova_hit, gGPUStat.surf_iova_miss, gGPUStat.surf_iova_evict, fSurfKeptBytes >> 20,
		    gGPUSurfSmallHit, gGPUSurfSmallMiss, gGPUSurfSmallEvict, fSurfSmallKeptBytes >> 20,
		    __atomic_exchange_n(&gGPUStat.app_paced, 0u, __ATOMIC_RELAXED),
		    __atomic_exchange_n(&gGPUStat.comp_yield, 0u, __ATOMIC_RELAXED),
		    gGPUStat.comp_subs, gGPUStat.app_subs, appFpsX10 / 10u, appFpsX10 % 10u,
		    fBufferCount, fBufferBytes >> 20);
		gGPUSurfSmallHit = 0u;
		gGPUSurfSmallMiss = 0u;
		gGPUSurfSmallEvict = 0u;
		bzero(&gGPUStat, sizeof(gGPUStat));
		do_smmu_poll = true;
	}
	IOLockUnlock(gGPULock);
	/* r910 K42A: compositor NEVER drains while async reaper is online (0 us overhead); app applies
	 * 1-batch backpressure only when pending >= 1024; gpu_k42_async=0 falls back to r908 K41A. */
	gpuDrainDeferredCooperativeUnlocked(fIsCompositor);
	/* r851: 每次非合成器 app 提交或每 8 次提交瞬时零锁读 1 次 SMMU_CB_FSR (<0.2us)，命中即刻抓现行进程与 IB1 */
	if (hakios_gpu_poll_smmu_fault != NULL) {
		static uint32_t s_fast_poll_cnt = 0u;
		const bool fast_check = do_smmu_poll || !fIsCompositor || ((__atomic_add_fetch(&s_fast_poll_cnt, 1u, __ATOMIC_RELAXED) & 7u) == 0u);
		if (fast_check && hakios_gpu_poll_smmu_fault()) {
			IOLog("HakiosGPU: fault-submitter proc=%s fence=%u last=%u\n",
			    fProcName, request->fence, hakios_gpu_last());
		}
	}
	ret = request->fence != 0 ? kIOReturnSuccess : kIOReturnTimeout;
out:
	if (comp_counted) {
		__atomic_sub_fetch(&gCompositorWaiting, 1u, __ATOMIC_RELEASE);
	}
	if (inflight_counted) {
		__atomic_sub_fetch(&fInFlightSubmits, 1u, __ATOMIC_RELEASE);
		__atomic_sub_fetch(&gInFlightSubmits, 1u, __ATOMIC_RELEASE);
	}
	if (flushes != NULL && flushes != stack_flushes) {
		IODelete(flushes, struct gpu_flush_item, request->nr_bos);
	}
	if (bos != NULL && bos != stack_bos) {
		IODelete(bos, struct msm_gem_submit_bo, request->nr_bos);
	}
	if (cmds != NULL && cmds != stack_cmds) {
		IODelete(cmds, struct msm_gem_submit_cmd, request->nr_cmds);
	}
	return ret;
}

/* Pixels of the caller's (32 bits each, blue first) copied to the panel: for a test to show what it has drawn. */
IOReturn
HakiosGPUUserClient::show(const struct hakios_show * request)
{
	uint64_t size = (uint64_t) request->rowBytes * request->height;
	uint8_t * pixels;
	IOReturn ret = kIOReturnSuccess;

	if (request->width == 0 || request->width > 4096 || request->height == 0 || request->height > 4096 ||
	    request->rowBytes < 4 * request->width) {
		return kIOReturnBadArgument;
	}
	/* rowBytes is the caller's own number: without a limit it asks for terabytes of wired memory (no more than a buffer may be) */
	if (size > GPU_BUFFER_MAX) {
		return kIOReturnBadArgument;
	}
	pixels = (uint8_t *) IOMallocData(size);
	if (pixels == NULL) {
		return kIOReturnNoMemory;
	}
	if (copyin((user_addr_t) request->pixels, pixels, size) != 0) {
		ret = kIOReturnVMError;
	} else {
		MiniIOMobileFramebufferShow(pixels, request->width, request->height, request->rowBytes);
	}
	IOFreeData(pixels, size);
	return ret;
}

IOReturn
HakiosGPUUserClient::clientMemoryForType(UInt32 type, IOOptionBits * options, IOMemoryDescriptor ** memory)
{
	struct gpu_buffer * b;
	IOReturn ret = kIOReturnBadArgument;

	IOLockLock(gGPULock);
	b = buffer(type);
	if (b != NULL) {
		b->memory->retain();
		b->seen = true;
		*memory = b->memory;
		*options = 0;
		ret = kIOReturnSuccess;
	}
	IOLockUnlock(gGPULock);
	return ret;
}

IOReturn
HakiosGPUUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments * args,
    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference)
{
	union {
		struct msm_param param;
		struct msm_gem_new gemNew;
		struct msm_gem_info gemInfo;
		struct msm_gem_cpu_prep cpuPrep;
		struct msm_gem_submit submit;
		struct msm_wait_fence waitFence;
		struct msm_gem_madvise madvise;
		struct msm_submitqueue queue;
		struct msm_submitqueue_query query;
		struct drm_gem_close close;
		struct hakios_surface surface;
		struct hakios_user_memory user;
		struct hakios_show show;
	} r;
	size_t size = args->structureInputSize;
	struct gpu_buffer * b;
	IOReturn ret = kIOReturnSuccess;
	uint64_t zero = 0, patience, waitBegan;

	if (args->structureInput == NULL || size > sizeof(r) || fBuffers == NULL) {
		return kIOReturnBadArgument;
	}
	if ((!hakios_gpu_ready() || gpuIsQuiescingOrStopped()) && selector != kHakiosShow) {
		const bool stopped = __atomic_load_n(&gGPUStopped, __ATOMIC_ACQUIRE);
		const bool quiescing = __atomic_load_n(&gGPUQuiescing, __ATOMIC_ACQUIRE);
		/* 退场 quiescing/stopped 期间：放行释放类请求与已发 fence 等待，拒新分配/映射，静默吸收新 submit */
		if (selector == kDrmGemClose || selector == kMsmGetParam || selector == kMsmSetParam ||
		    selector == kMsmGemCpuFini || selector == kMsmSubmitQueueClose || selector == kMsmGemMadvise) {
			/* fall through */
		} else if (quiescing && !stopped && hakios_gpu_ready() &&
		    (selector == kMsmWaitFence || selector == kMsmGemCpuPrep)) {
			/* 允许在途 fence 在下电前正常等完 */
		} else if (quiescing || stopped) {
			if (selector == kMsmGemSubmit && size >= sizeof(struct msm_gem_submit)) {
				bzero(&r, sizeof(r));
				memcpy(&r, args->structureInput, size);
				r.submit.fence = hakios_gpu_last();
				r.submit.fence_fd = -1;
				if (args->structureOutput != NULL) {
					if (args->structureOutputSize > size) {
						args->structureOutputSize = (uint32_t) size;
					}
					memcpy(args->structureOutput, &r, args->structureOutputSize);
				}
				return kIOReturnSuccess;
			}
			if (selector == kMsmWaitFence || selector == kMsmGemCpuPrep) {
				return kIOReturnSuccess;
			}
			if (selector == kMsmGemNew || selector == kHakiosSurface || selector == kHakiosUserMemory) {
				return kIOReturnAborted;
			}
			return kIOReturnNotReady;
		} else {
			return kIOReturnNotReady;               /* given back: the run is ending */
		}
	}
	bzero(&r, sizeof(r));
	memcpy(&r, args->structureInput, size);

	switch (selector) {
	case kMsmGetParam:
		ret = hakios_gpu_parameter(r.param.param, &r.param.value) ? kIOReturnSuccess : kIOReturnBadArgument;
		break;
	case kMsmSetParam:                              /* the program's name, for Linux's lists of who uses the GPU */
	case kMsmGemCpuFini:
	case kMsmSubmitQueueClose:
		break;
	case kMsmGemNew:
		ret = gemNew(&r.gemNew);
		break;
	case kMsmGemInfo:
		ret = gemInfo(&r.gemInfo);
		break;
	case kMsmGemCpuPrep:                            /* 按指定 buffer 的实际 fence 精准同步，锁外纯无锁等待消除 gGPULock 争抢 */
		/* 无锁快路径：若 GPU 队列已全部完工（所有历史 BO fence 必然 <= hakios_gpu_last()），零抢 gGPULock 直接返回 */
		if (hakios_gpu_ready() && hakios_gpu_done(hakios_gpu_last())) {
			break;
		}
		waitBegan = mach_absolute_time();
		IOLockLock(gGPULock);
		if (!hakios_gpu_ready()) {
			IOLockUnlock(gGPULock);
			ret = kIOReturnNotReady;
			break;
		}
		b = buffer(r.cpuPrep.handle);
		{
			uint32_t target_fence = b != NULL ? b->fence : hakios_gpu_last();
			IOLockUnlock(gGPULock);
			patience = (r.cpuPrep.op & MSM_PREP_NOSYNC) ? 0 : millisecondsUntil(&r.cpuPrep.timeout);
			if (target_fence != 0 && !gpuWaitUnlocked(target_fence, patience, false,
			    fIsCompositor ? GPU_K39_WAIT_DOMAIN_COMP : GPU_K39_WAIT_DOMAIN_APP)) {
				ret = kIOReturnBusy;
				if (patience == 0 && !(r.cpuPrep.op & MSM_PREP_NOSYNC)) {
					IOLockLock(gGPULock);
					waitOver(&r.cpuPrep.timeout, target_fence);
					IOLockUnlock(gGPULock);
				}
			}
		}
		slowWait("cpu-prep", waitBegan);
		break;
	case kMsmGemSubmit:
		ret = submit(&r.submit);
		break;
	case kMsmWaitFence:
		/* 无锁快路径：目标 fence 已完工直返成功；非阻塞轮询或合法 fence 直接锁外无锁等待，彻底消除全局 gGPULock 互卡 */
		if (r.waitFence.fence != 0 && hakios_gpu_ready()) {
			const uint32_t last = hakios_gpu_last();
			if ((int32_t)(r.waitFence.fence - last) <= 0) {
				if (hakios_gpu_done(r.waitFence.fence)) {
					break;
				}
				if (r.waitFence.timeout.seconds == 0 && r.waitFence.timeout.nanoseconds == 0) {
					ret = kIOReturnTimeout;
					break;
				}
				waitBegan = mach_absolute_time();
				patience = millisecondsUntil(&r.waitFence.timeout);
				if (!gpuWaitUnlocked(r.waitFence.fence, patience, false,
				    fIsCompositor ? GPU_K39_WAIT_DOMAIN_COMP : GPU_K39_WAIT_DOMAIN_APP)) {
					ret = kIOReturnTimeout;
					if (patience == 0) {
						IOLockLock(gGPULock);
						waitOver(&r.waitFence.timeout, r.waitFence.fence);
						IOLockUnlock(gGPULock);
					}
				}
				slowWait("fence", waitBegan);
				break;
			}
		}
		waitBegan = mach_absolute_time();
		IOLockLock(gGPULock);
		if (!hakios_gpu_ready()) {
			IOLockUnlock(gGPULock);
			ret = kIOReturnNotReady;
			break;
		}
		/* a fence that was never issued is never done: refuse it, so that waiting for it cannot make gpuWait() declare the GPU dead for every client */
		if ((int32_t)(r.waitFence.fence - hakios_gpu_last()) > 0) {
			IOLockUnlock(gGPULock);
			ret = kIOReturnBadArgument;
			break;
		}
		IOLockUnlock(gGPULock);
		patience = millisecondsUntil(&r.waitFence.timeout);
		if (!gpuWaitUnlocked(r.waitFence.fence, patience, false,
		    fIsCompositor ? GPU_K39_WAIT_DOMAIN_COMP : GPU_K39_WAIT_DOMAIN_APP)) {
			ret = kIOReturnTimeout;
			if (patience == 0) {
				IOLockLock(gGPULock);
				waitOver(&r.waitFence.timeout, r.waitFence.fence);
				IOLockUnlock(gGPULock);
			}
		}
		slowWait("fence", waitBegan);
		break;
	case kMsmGemMadvise:
		r.madvise.retained = 1;
		break;
	case kMsmSubmitQueueNew:
		r.queue.id = ++fNextQueue;
		break;
	case kMsmSubmitQueueQuery:                      /* how often the GPU has faulted on this client's commands */
		if (r.query.data != 0 && r.query.len >= sizeof(zero)) {
			copyout(&zero, (user_addr_t) r.query.data, sizeof(zero));
		}
		break;
	case kDrmGemClose:
		IOLockLock(gGPULock);
		b = buffer(r.close.handle);
		if (b == NULL) {
			ret = kIOReturnBadArgument;
		} else {
			freeBuffer(b);
			reap();
		}
		IOLockUnlock(gGPULock);
		gpuDrainDeferredCooperativeUnlocked(fIsCompositor);
		break;
	case kHakiosSurface:
		ret = surfaceBuffer(&r.surface);
		break;
	case kHakiosUserMemory:
		ret = userBuffer(&r.user);
		break;
	case kHakiosShow:
		ret = show(&r.show);
		break;
	default:
		IOLog("HakiosGPU: request %#x (%zu bytes) is not known here\n", selector, size);
		ret = kIOReturnUnsupported;
		break;
	}
	if (ret == kIOReturnSuccess && args->structureOutput != NULL) {
		if (args->structureOutputSize > size) {
			args->structureOutputSize = (uint32_t) size;
		}
		memcpy(args->structureOutput, &r, args->structureOutputSize);
	}
	return ret;
}

/*
 * 向 IOKit IOService 平面发布名为 "bluetooth" 的标准服务节点：
 * iOS 16 MobileBluetooth.framework 的 BTSessionAttachWithQueue 在发起 XPC 连接前会调用
 * IOServiceGetMatchingService(IOServiceNameMatching("bluetooth"))，缺失该节点会直接返回
 * error 9 (BT_ERROR_UNSUPPORTED) 导致 BluetoothManager.sharedInstance 返回 nil、设置蓝牙 UI 无法打开。
 */
class HakiosBluetooth : public IOService
{
	OSDeclareDefaultStructors(HakiosBluetooth);

public:
	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(HakiosBluetooth, IOService);

static HakiosBluetooth * gHakiosBTService;

bool
HakiosBluetooth::start(IOService * provider)
{
	if (!IOService::start(provider)) {
		return false;
	}
	setName("bluetooth");
	registerService();
	return true;
}

extern "C" void
hakios_bt_publish_ioservice(const uint8_t mac[6])
{
	IOService * provider;
	HakiosBluetooth * svc;

	if (gHakiosBTService != NULL) {
		return;
	}
	provider = IOService::getPlatform();
	svc = OSTypeAlloc(HakiosBluetooth);
	if (svc == NULL || provider == NULL || !svc->init() || !svc->attach(provider)) {
		if (svc != NULL) {
			svc->release();
		}
		IOLog("HakiosBluetooth: failed to publish IOService \"bluetooth\"\n");
		return;
	}
	if (mac != NULL) {
		svc->setProperty("local-mac-address", (void *)mac, 6);
	}
	svc->setProperty("transport-type", 1ULL, 32);
	svc->setProperty("baud-rate", 3200000ULL, 32);
	if (!svc->start(provider)) {
		svc->detach(provider);
		svc->release();
		IOLog("HakiosBluetooth: start() failed\n");
		return;
	}
	gHakiosBTService = svc;
	IOLog("HakiosBluetooth: published IOService \"bluetooth\" for MobileBluetooth/BluetoothManager\n");
}

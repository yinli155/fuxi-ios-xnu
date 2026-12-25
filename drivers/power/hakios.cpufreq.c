/*
 * The clock speed of the processor cores the kernel runs on, on the POCO X5 Pro (redwood).
 * Only with boot-arg cpufreq=1: the addresses are this phone's.
 *
 * The boot loader leaves each group of cores at a modest frequency and expects the operating
 * system to ask for more. On this SoC that is one register write: the hardware ("EPSS") has
 * a table of frequencies per group and switches the clock source and the supply voltage by
 * itself when told which row is wanted. There is no reason for us ever to want less than the
 * top row, for every group that has a core of ours in it (one core, unless boot-arg cpus=N
 * says more).
 *
 * Register layout: Linux drivers/cpufreq/qcom-cpufreq-hw.c ("epss" variant).
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/policy_internal.h>
#include <kern/sched_prim.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <os/atomic_private.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <sys/hakios.input.h>
#include <sys/proc.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
#include <vm/vm_kern.h>
#include "fuxi_r795_hdr_perf.h"
#include "hakios_r912_k43_tdp.h"
#include "hakios_r925_island_k40_k44b.h"
#include "hakios_r929_island_douyin_dpu.h"
#include "hakios_r930_bg_freeze.h"
#include "hakios_r931_bg_freeze_v2.h"
#include "hakios_r932_k48_posix_spawn.h"
#include "hakios_r933_k49_sfi_freeze.h"
#include "hakios_r939_k50_smooth_freeze.h"
#include "hakios_r945_k53_smooth_power.h"
#include "hakios_r946_k54_deep_power.h"
#include "hakios_r947_k55_fusion.h"
#include "hakios_r953_k56_batt_power_vpn.h"
#include "hakios_r954_k57_standby_power.h"
#include "hakios_r956_k61_pwr_hud.h"
#include "hakios_r957_k63_subwatt.h"
#include "hakios_r959_k64_snowscreen.h"
extern int hakios_fuxi_vdec_is_idle(void) __attribute__((weak));
extern int hakios_fuxi_camera_is_active(void) __attribute__((weak));
extern int hakios_fuxi_panel_is_sleeping(void) __attribute__((weak));
extern int hakios_fuxi_panel_is_lit_idle(void) __attribute__((weak));
extern void hakios_mpss_k57_ipa_stats(uint32_t *in_eco, uint32_t *hits) __attribute__((weak));
extern void hakios_mpss_k57_ipa_ensure_awake(void) __attribute__((weak));
extern void psci_smp_k57_stats(uint32_t *armed, uint32_t *state, uint64_t *ok_cnt, uint64_t *fb_cnt) __attribute__((weak));
extern bool psci_smp_k57_park_needs_park(void) __attribute__((weak));
extern void psci_smp_k57_park_sync(bool want_park) __attribute__((weak));
extern void psci_smp_k57_park_quiesce(void) __attribute__((weak));
extern void psci_smp_k57_park_stats(uint32_t *parked_mask, uint32_t *enters, uint32_t *wakes, uint32_t *errs) __attribute__((weak));
extern uint32_t hakios_ufshc_k57_ahit_cur(void) __attribute__((weak));
extern void hakios_gpu_k57_stats(uint32_t *bw0_active, uint32_t *bw0_hits) __attribute__((weak));
extern void hakios_gpu_k57_cx_stats(uint32_t *sleeping, uint32_t *sleeps, uint32_t *wakes, uint32_t *errs) __attribute__((weak));
extern void hakios_gpu_k57_on_panel_wake(void) __attribute__((weak));
extern void hakios_ath12k_k57_ps_stats(uint32_t *mode, uint32_t *enters, uint32_t *wakes) __attribute__((weak));
void hakios_rpmh_standby_ensure_awake(void);
void hakios_rpmh_k57_lift_cx_nom(void);
extern uint32_t hakios_gpu_ewma_work_us(void) __attribute__((weak));
extern void hakios_sched_k54_set_bg_ecore_pids(const int32_t *pids, uint32_t count) __attribute__((weak));
extern void hakios_sched_k54_clear_bg_ecore_pid(int32_t pid) __attribute__((weak));
extern boolean_t task_is_gpu_denied(task_t task);
static hakios_k50_state_t k50_bg_state;
static uint32_t hakios_r939_k50 = HAKIOS_K50_DEFAULT_EN;
static uint32_t hakios_r933_sfi = HAKIOS_K50_DEFAULT_EN;
static uint32_t cpufreq_k46_bg_freeze = HAKIOS_K50_DEFAULT_EN;
static uint32_t hakios_k47_bgfreeze = HAKIOS_K50_DEFAULT_EN;
static uint32_t hakios_bg_freeze = HAKIOS_K50_DEFAULT_EN;
static int32_t k50_active_bg_slots_cnt = 0;
static uint64_t k50_active_bg_pid_mask = 0ULL;
void hakios_k50_bg_fast_thaw_if_tracked(int pid);
static uint32_t k48_tp_reg_log_cnt;
static uint64_t k47_gen_seq;
static uint64_t k47_last_patrol_ms;
static int k46_bg_freeze_en_sysctl = 1;
static int k46_bg_freeze_grace_ms_sysctl = (int)HAKIOS_K50_GRACE_MS;
static int k46_bg_freeze_cnt_sysctl;
static int k46_bg_thaw_cnt_sysctl;
void hakios_k47_bg_demote_pid(int pid);
static void k47_fg_switch_sync(int prev_fg, int new_fg);

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern vm_offset_t ml_io_map_wcomb(vm_offset_t phys_addr, vm_size_t size);
extern void loader_log_putc(char c);
extern void hakios_tl(const char *format, ...) __printflike(1, 2);
extern bool ml_cpu_idle_time(int cpu_id, uint64_t *idle);
extern int hakios_thermal_max_mc(void);
extern void hakios_gpu_touch_boost(void) __attribute__((weak));
extern void hakios_gpu_anim_boost(void) __attribute__((weak));
extern void hakios_gpu_launch_boost(uint32_t ms) __attribute__((weak));
extern void hakios_gpu_deadline_boost(uint32_t gpu_wait_us) __attribute__((weak));
extern void hakios_gpu_fling_keep(void) __attribute__((weak));
extern uint32_t hakios_gpu_busy_pct(void) __attribute__((weak));
extern uint32_t hakios_gpu_3d_game_active(void) __attribute__((weak));
extern uint32_t hakios_gpu_cur_opp_get(void) __attribute__((weak));
extern void hakios_sched_note_launch_fg(int pid, uint32_t ms) __attribute__((weak));
extern void hakios_sched_note_touch_fg(int pid, uint32_t ms) __attribute__((weak));
extern int hakios_fb_panel_is_dark(void) __attribute__((weak));
extern void hakios_fb_panel_wake(const char *reason) __attribute__((weak));
extern lck_mtx_t hakios_rsc_lock;
extern void (*hakios_bg_duty_enter_fn)(int pid);
extern void (*hakios_bg_duty_leave_fn)(int pid);
extern void (*hakios_launch_boost_fn)(uint32_t ms);

#define HAKIOS_PROC_ALLPROCLIST  (1U << 0)
#define HAKIOS_PROC_NOWAITTRANS  (1U << 2)
#define HAKIOS_PROC_RETURNED     (0)
typedef int (*hakios_proc_iter_fn_t)(proc_t, void *);
extern void proc_iterate(unsigned int flags, hakios_proc_iter_fn_t callout, void *arg,
    hakios_proc_iter_fn_t filterfn, void *filterarg);
extern char *proc_name_address(struct proc *p);
extern uint64_t get_task_cpu_time(task_t task);

/*
 * The loader's log as well: this runs early, and the kernel's own log of a run keeps only its end. With
 * interrupts off -- on the way back to the loader (hakios_ddr_quiesce()) -- the loader's log only: the
 * kernel's console may not be written there, and printf was a panic ("Console I/O from interrupt-disabled
 * context") at the end of every run once the memory vote was taken away on the way back.
 */
static void
tell(const char *format, ...) __printflike(1, 2);

static void
tell(const char *format, ...)
{
	char line[256];
	va_list list;

	va_start(list, format);
	vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	for (const char *c = line; *c != 0; c++) {
		loader_log_putc(*c);
	}
	if (ml_get_interrupts_enabled()) {
		printf("%s", line);
	}
}

#define EPSS_PHYS_SC7280        0x18591000UL    /* sc7280: 0..3 小核, 4..6 大核, 7 超大核 */
#define EPSS_PHYS_SM8550        0x17d91000UL    /* SM8550 (fuxi): 0..2 小核, 3..6 大核, 7 超大核 */
#define EPSS_DOMAIN_SIZE        0x1000UL
#define EPSS_DOMAINS            3
#define EPSS_FREQ_TABLE         0x100           /* a word per row: [31:30] clock source, [7:0] multiple of 19.2 MHz */
#define EPSS_TABLE_ROWS         40
#define EPSS_PERF_STATE         0x320           /* the row that is wanted */
#define XO_KHZ                  19200
#define ALTERNATE_KHZ           300000          /* source 0: a fixed 300 MHz */

static bool is_fuxi_soc;
static vm_offset_t epss_base[EPSS_DOMAINS];
static uint32_t epss_khz[EPSS_DOMAINS][EPSS_TABLE_ROWS];
static uint32_t epss_max_row[EPSS_DOMAINS];
static uint32_t epss_cur_row[EPSS_DOMAINS];
static uint32_t epss_domain_cores[EPSS_DOMAINS];
static volatile uint64_t cpufreq_touch_boost_until;
static volatile uint64_t cpufreq_last_touch_at;
static volatile bool cpufreq_touch_held;
static volatile uint64_t cpufreq_anim_boost_until;
static volatile uint64_t cpufreq_last_anim_req;
static volatile uint64_t cpufreq_launch_boost_until;
static volatile uint64_t cpufreq_last_launch_req;
static volatile int cpufreq_last_launch_pid;

/* r864/r865 K5: 极轻量级「点击 → spawn → 首 GPU → 首帧 UI」无锁毫秒瀑布遥测 (<2us 零开销) */
static volatile uint64_t launch_wf_tap_abs;
static volatile uint64_t launch_wf_t0_abs;
static volatile uint64_t launch_wf_tracked_tap;
static volatile uint64_t launch_wf_spawn_abs;
static volatile uint64_t launch_wf_gpu_abs;
static volatile int launch_wf_pid;
static volatile uint32_t launch_wf_logged;
static volatile uint32_t launch_wf_api_mode;
static volatile uint32_t launch_wf_fg_promoted;
static char launch_wf_comm[24];

void hakios_launch_wf_note_touch_up(void);
void
hakios_launch_wf_note_touch_up(void)
{
	os_atomic_store(&launch_wf_tap_abs, mach_absolute_time(), release);
}

static uint32_t k40_no_ext_wf = 1u;
static volatile uint64_t k40_ext_wf_blocked_cnt = 0ULL;

bool hakios_k40_ext_wf_blocked(const char *comm);
bool __attribute__((noinline)) HAKIOS_R929_NOFP
hakios_k40_ext_wf_blocked(const char *comm)
{
	if (hakios_r929_k40_should_block_ext_wf(k40_no_ext_wf != 0u, comm)) {
		(void)os_atomic_add(&k40_ext_wf_blocked_cnt, 1ULL, relaxed);
		return true;
	}
	return false;
}

void hakios_launch_wf_note_spawn_ex(int pid, const char *comm, bool is_app_bundle);
void
hakios_launch_wf_note_spawn_ex(int pid, const char *comm, bool is_app_bundle)
{
	if (pid <= 1 || hakios_k40_ext_wf_blocked(comm)) {
		return;
	}
	/* r868 (#1330) + r906 K40C: 同 PID 经 posix_spawn(xpcproxy)->execve(App) 变名时原地刷新 launch_wf_comm */
	if (pid == os_atomic_load(&launch_wf_pid, acquire) && (os_atomic_load(&launch_wf_logged, relaxed) & 2u) == 0u) {
		if (comm != NULL && comm[0] != '\0' && strcmp(comm, "xpcproxy") != 0) {
			strlcpy(launch_wf_comm, comm, sizeof(launch_wf_comm));
		}
		return;
	}
	uint64_t now = mach_absolute_time();
	uint64_t tap = os_atomic_load(&launch_wf_tap_abs, acquire);
	uint64_t dt_ns = 0;
	bool valid_tap = (tap != 0ULL && now >= tap);
	if (valid_tap) {
		absolutetime_to_nanoseconds(now - tap, &dt_ns);
		if (dt_ns > 1500ULL * NSEC_PER_MSEC) {
			valid_tap = false;
		}
	}
	uint32_t api_mode = 0u;
	if (valid_tap) {
		/* r864 (#1257): 每个新 tap 仅认领首个非噪声 spawn，避免伴生 XPC helper 覆盖 launch_wf_pid */
		uint64_t prev_tap = os_atomic_load(&launch_wf_tracked_tap, relaxed);
		if (prev_tap == tap || !os_atomic_cmpxchg(&launch_wf_tracked_tap, prev_tap, tap, acq_rel)) {
			if (!is_app_bundle) {
				return;
			}
			/* r867 (#1308): 若已有未落首帧的前台 App 正在 4s 跟踪窗内，禁止后台 pri=30 预热 spawn 洗槽 */
			int cur_pid = os_atomic_load(&launch_wf_pid, acquire);
			uint64_t cur_spn = os_atomic_load(&launch_wf_spawn_abs, relaxed);
			if (cur_pid > 1 && (os_atomic_load(&launch_wf_logged, relaxed) & 2u) == 0u && cur_spn != 0ULL && now >= cur_spn) {
				uint64_t age_ns = 0ULL;
				absolutetime_to_nanoseconds(now - cur_spn, &age_ns);
				if (age_ns < 4000ULL * NSEC_PER_MSEC) {
					return;
				}
			}
			/* r865 K2: 连续 api.launch() 无新 tap 时仍记录真实 App Bundle 的 (api) 瀑布 */
			tap = now;
			api_mode = 1u;
		}
	} else {
		if (!is_app_bundle) {
			return;
		}
		int cur_pid = os_atomic_load(&launch_wf_pid, acquire);
		uint64_t cur_spn = os_atomic_load(&launch_wf_spawn_abs, relaxed);
		if (cur_pid > 1 && (os_atomic_load(&launch_wf_logged, relaxed) & 2u) == 0u && cur_spn != 0ULL && now >= cur_spn) {
			uint64_t age_ns = 0ULL;
			absolutetime_to_nanoseconds(now - cur_spn, &age_ns);
			if (age_ns < 4000ULL * NSEC_PER_MSEC) {
				return;
			}
		}
		tap = now;
		api_mode = 1u;
	}
	os_atomic_store(&launch_wf_logged, 3u, relaxed);
	os_atomic_store(&launch_wf_api_mode, api_mode, relaxed);
	os_atomic_store(&launch_wf_fg_promoted, 0u, relaxed);
	os_atomic_store(&launch_wf_t0_abs, tap, relaxed);
	os_atomic_store(&launch_wf_gpu_abs, 0ULL, relaxed);
	os_atomic_store(&launch_wf_spawn_abs, now, relaxed);
	if (comm != NULL) {
		strlcpy(launch_wf_comm, comm, sizeof(launch_wf_comm));
	} else {
		launch_wf_comm[0] = '\0';
	}
	os_atomic_store(&launch_wf_pid, pid, release);
	os_atomic_store(&launch_wf_logged, 0u, release);
}

void hakios_launch_wf_note_spawn(int pid, const char *comm);
void
hakios_launch_wf_note_spawn(int pid, const char *comm)
{
	hakios_launch_wf_note_spawn_ex(pid, comm, false);
}

extern void hakios_sched_k40_note_launch_fg(int pid, uint32_t ms) __attribute__((weak));
extern void hakios_sched_k40_end_launch_fg(void) __attribute__((weak));
bool hakios_cpufreq_in_launch_boost(void);

/* r907+r908 K41B: hoisted s3d state & instant clear on new foreground app launch */
static volatile uint32_t cpufreq_k40_sustained_3d = 0u;
static uint32_t cpufreq_k41_s3d_clear = 1u;
static volatile uint32_t cpufreq_k41_s3d_clear_gen = 0u;
static volatile uint32_t cpufreq_k41_s3d_clears = 0u;
/* r912 K43: True-3D-game discriminator + all-core smooth TDP ramp + CLPC high-heat bound */
static uint32_t cpufreq_k43_tdp = 1u;
static uint32_t cpufreq_k53_power = 1u;
static uint32_t cpufreq_k54_power = 1u;
static uint32_t cpufreq_k55_fusion = 1u;
static uint32_t cpufreq_k56_power = 1u;
static uint32_t cpufreq_k57_rpmh_en = 1u;
static uint32_t cpufreq_k57_low_rail_en = 1u;
static uint32_t cpufreq_k57_cx_lvl = HAKIOS_K57_CX_DARK_LVL;
static uint32_t cpufreq_k57_mmcx_lvl = HAKIOS_K57_MMCX_DARK_LVL;
static uint32_t cpufreq_k57_ddr_dark = HAKIOS_K57_DDR_DARK_VOTE;
static uint32_t cpufreq_k57_park_delay_ms = HAKIOS_K57_CPU_PARK_HOLD_MS;
static uint32_t cpufreq_k57_lit_eco_en = 0u;
static uint32_t cpufreq_k57_lit_eco_ddr = HAKIOS_K57_LIT_ECO_DDR_VOTE;
static uint32_t cpufreq_k57_wakeup_en = 1u;
static volatile uint32_t ddr_k57_mm_cur_vote = 0x2400u;
static bool ddr_k57_acv_cur = true;
static volatile uint32_t k57_rpmh_in_standby = 0u;
static uint32_t k57_rpmh_enters = 0u;
static uint32_t k57_rpmh_wakes = 0u;
static bool k57_rpmh_rails_ready = false;
static uint32_t k57_rail_addrs[4] = { 0, 0, 0, 0 };
static uint32_t k57_rail_dark_nosleep_idx[4] = { 0, 0, 0, 0 };
static uint32_t k57_rail_dark_sleep_idx[4] = { 0, 0, 0, 0 };
static uint32_t k57_rail_wake_idx[4] = { 0, 0, 0, 0 };
static uint32_t k57_rail_count = 0u;
static uint32_t k57_rail_mask = 0u;
static uint32_t bg_duty_wake;
static uint32_t ddr_extra_addrs[4];
static unsigned ddr_extra_count;
static volatile uint64_t cpufreq_k56_last_dl_boost_at = 0ULL;
static uint32_t cpufreq_k61_lit_eco = 1u;
static uint32_t cpufreq_k61_ddr_eco = 1u;
static uint32_t cpufreq_k61_mxc_nom = HAKIOS_K61_MXC_NOM_DEFAULT_EN;
static volatile uint64_t cpufreq_k61_last_eco_dl_at = 0ULL;
static volatile uint32_t cpufreq_k61_clpc_eco_skip = 0u;
static uint32_t cpufreq_k63_rpmh_en = 1u;
static uint32_t cpufreq_k63_mmcx_en = 0u;
static uint32_t cpufreq_k63_ddr10_en = 0u;
static uint32_t cpufreq_k63_dark_en = 1u;
static uint32_t cpufreq_k63_wakeups_en = 1u;
static uint32_t cpufreq_k63_lit_en = 1u;
static volatile uint32_t cpufreq_k63_dark_boost_blocked = 0u;
static uint32_t cpufreq_k64_mmcx_safe = 1u;
static uint32_t cpufreq_k64_ddr_sync = 1u;
static uint32_t cpufreq_k64_mm_unvote = 0u;
static uint32_t cpufreq_k64_explicit_mmcx = 0u;
static volatile uint32_t cpufreq_k64_stale_dark_aborts = 0u;
static volatile uint32_t cpufreq_k64_wake_ddr_lifts = 0u;
static volatile uint32_t cpufreq_k43_last_total_busy = 0u;
static volatile uint32_t cpufreq_k43_last_game_or_hold = 0u;
static volatile uint32_t cpufreq_k43_3d_polls = 0u;
static volatile uint32_t cpufreq_k43_tdp_polls = 0u;
static volatile uint32_t cpufreq_k43_clpc_cap_hits = 0u;

static inline bool
cpufreq_k41_should_clear_s3d(uint32_t enabled, bool new_pid, uint32_t ms)
{
	return enabled != 0u && new_pid && ms >= 1500u;
}

static inline void
cpufreq_k41_clear_sustained_3d_now(void)
{
	os_atomic_store(&cpufreq_k40_sustained_3d, 0u, release);
	os_atomic_inc(&cpufreq_k41_s3d_clear_gen, acq_rel);
	os_atomic_inc(&cpufreq_k41_s3d_clears, relaxed);
}

void hakios_launch_wf_note_fg(int pid, const char *comm);
void
hakios_launch_wf_note_fg(int pid, const char *comm)
{
	if (pid <= 1 || hakios_k40_ext_wf_blocked(comm)) {
		return;
	}
	if (hakios_cpufreq_in_launch_boost()) {
		if (cpufreq_k41_s3d_clear != 0u) {
			cpufreq_k41_clear_sustained_3d_now();
		}
		if (hakios_sched_k40_note_launch_fg != NULL) {
			hakios_sched_k40_note_launch_fg(pid, 4000u);
		}
	}
	/* r868 (#1330) + r906 K40C: 同 PID 已在跟踪时不覆盖起表时间，但原地刷新真实进程名并置位前台标记 */
	if (pid == os_atomic_load(&launch_wf_pid, acquire) && (os_atomic_load(&launch_wf_logged, relaxed) & 2u) == 0u) {
		if (comm != NULL && comm[0] != '\0' && strcmp(comm, "xpcproxy") != 0) {
			strlcpy(launch_wf_comm, comm, sizeof(launch_wf_comm));
		}
		os_atomic_store(&launch_wf_fg_promoted, 1u, release);
		return;
	}
	uint64_t now = mach_absolute_time();
	os_atomic_store(&launch_wf_logged, 3u, relaxed);
	os_atomic_store(&launch_wf_api_mode, 1u, relaxed);
	os_atomic_store(&launch_wf_fg_promoted, 1u, relaxed);
	os_atomic_store(&launch_wf_t0_abs, now, relaxed);
	os_atomic_store(&launch_wf_gpu_abs, 0ULL, relaxed);
	os_atomic_store(&launch_wf_spawn_abs, now, relaxed);
	if (comm != NULL) {
		strlcpy(launch_wf_comm, comm, sizeof(launch_wf_comm));
	} else {
		launch_wf_comm[0] = '\0';
	}
	os_atomic_store(&launch_wf_pid, pid, release);
	os_atomic_store(&launch_wf_logged, 0u, release);
}

void hakios_launch_wf_note_gpu(int pid);
void
hakios_launch_wf_note_gpu(int pid)
{
	if (pid <= 1 || pid != os_atomic_load(&launch_wf_pid, relaxed)) {
		return;
	}
	if (os_atomic_load(&launch_wf_gpu_abs, relaxed) != 0ULL) {
		return;
	}
	uint64_t zero = 0ULL;
	(void)os_atomic_cmpxchg(&launch_wf_gpu_abs, zero, mach_absolute_time(), acq_rel);
}

void hakios_launch_wf_note_surface(int pid);
void
hakios_launch_wf_note_surface(int pid)
{
	hakios_launch_wf_note_gpu(pid);
}

void hakios_launch_wf_note_frame(void);
void
hakios_launch_wf_note_frame(void)
{
	uint32_t cur_mask = os_atomic_load(&launch_wf_logged, relaxed);
	if ((cur_mask & 2u) != 0u) {
		return;
	}
	uint64_t now = mach_absolute_time();
	uint64_t gpu_abs = os_atomic_load(&launch_wf_gpu_abs, acquire);
	bool ui_only_frame = false;
	if (gpu_abs == 0ULL) {
		if ((cur_mask & 1u) != 0u || os_atomic_load(&launch_wf_fg_promoted, acquire) == 0u) {
			return;
		}
		uint64_t spn_chk = os_atomic_load(&launch_wf_spawn_abs, relaxed);
		if (spn_chk == 0ULL || now <= spn_chk) {
			return;
		}
		uint64_t age_ns = 0ULL;
		absolutetime_to_nanoseconds(now - spn_chk, &age_ns);
		if (age_ns < 120ULL * NSEC_PER_MSEC) {
			return;
		}
		ui_only_frame = true;
	}
	const uint32_t bit = ui_only_frame ? 1u : 2u;
	uint32_t prev_mask = cur_mask;
	for (;;) {
		if ((prev_mask & bit) != 0u) {
			return;
		}
		if (os_atomic_cmpxchg(&launch_wf_logged, prev_mask, prev_mask | bit, acq_rel)) {
			break;
		}
		prev_mask = os_atomic_load(&launch_wf_logged, relaxed);
	}
	uint64_t tap = os_atomic_load(&launch_wf_t0_abs, relaxed);
	uint64_t spn = os_atomic_load(&launch_wf_spawn_abs, relaxed);
	int pid = os_atomic_load(&launch_wf_pid, relaxed);
	uint32_t api_mode = os_atomic_load(&launch_wf_api_mode, relaxed);
	if (tap == 0ULL || spn < tap || now < tap || (!ui_only_frame && gpu_abs < spn)) {
		return;
	}
	uint64_t t2s_ns = 0, s2g_ns = 0, t2g_ns = 0, t2f_ns = 0;
	absolutetime_to_nanoseconds(spn - tap, &t2s_ns);
	if (!ui_only_frame) {
		absolutetime_to_nanoseconds(gpu_abs - spn, &s2g_ns);
		absolutetime_to_nanoseconds(gpu_abs - tap, &t2g_ns);
	}
	absolutetime_to_nanoseconds(now - tap, &t2f_ns);
	const uint64_t max_wf_ns = ui_only_frame ? (5000ULL * NSEC_PER_MSEC) : (10000ULL * NSEC_PER_MSEC);
	if (t2f_ns > max_wf_ns) {
		return;
	}
	uint32_t c1_pct = (epss_max_row[1] != 0u) ? ((os_atomic_load(&epss_cur_row[1], relaxed) * 100u) / epss_max_row[1]) : 0u;
	uint32_t c2_pct = (epss_max_row[2] != 0u) ? ((os_atomic_load(&epss_cur_row[2], relaxed) * 100u) / epss_max_row[2]) : 0u;
	uint32_t g_opp = (hakios_gpu_cur_opp_get != NULL) ? hakios_gpu_cur_opp_get() : 0u;
	/* r906 K40C: 2-bit bitmask ensures SpringBoard ui_only_frame never suppresses real App GPU first-frame telemetry or early-exit */
	if (strcmp(launch_wf_comm, "xpcproxy") != 0) {
		if (ui_only_frame) {
			tell("[launch-wf]%s pid=%d comm=%s tap2spawn=%ums spawn2gpu=0(ui) tap2first_frame=%ums c1=%u%% c2=%u%% gpu_opp=%u\n",
			    api_mode ? "(api)" : "",
			    pid, launch_wf_comm[0] ? launch_wf_comm : "?",
			    (unsigned)(t2s_ns / NSEC_PER_MSEC),
			    (unsigned)(t2f_ns / NSEC_PER_MSEC), c1_pct, c2_pct, g_opp);
		} else {
			if ((prev_mask & 1u) == 0u) {
				tell("[launch-wf]%s pid=%d comm=%s tap2spawn=%ums spawn2gpu=%ums tap2first_frame=%ums c1=%u%% c2=%u%% gpu_opp=%u\n",
				    api_mode ? "(api)" : "",
				    pid, launch_wf_comm[0] ? launch_wf_comm : "?",
				    (unsigned)(t2s_ns / NSEC_PER_MSEC), (unsigned)(s2g_ns / NSEC_PER_MSEC),
				    (unsigned)(t2f_ns / NSEC_PER_MSEC), c1_pct, c2_pct, g_opp);
			}
			tell("[launch-wf-real]%s pid=%d comm=%s tap2spawn=%ums spawn2gpu=%ums app_gpu_ms=%ums tap2first_frame=%ums c1=%u%% c2=%u%% gpu_opp=%u\n",
			    api_mode ? "(api)" : "",
			    pid, launch_wf_comm[0] ? launch_wf_comm : "?",
			    (unsigned)(t2s_ns / NSEC_PER_MSEC), (unsigned)(s2g_ns / NSEC_PER_MSEC),
			    (unsigned)(t2g_ns / NSEC_PER_MSEC), (unsigned)(t2f_ns / NSEC_PER_MSEC),
			    c1_pct, c2_pct, g_opp);
		}
	}
	/* r869+r906 K40C: 仅当真正收到 App 自身 gpu_abs!=0 渲染首帧时执行 250ms launch_boost 早退收敛与 XPC 隔离收尾 */
	if (!ui_only_frame) {
		uint64_t tail_add = 0;
		nanoseconds_to_absolutetime(250ULL * NSEC_PER_MSEC, &tail_add);
		uint64_t cap_until = now + tail_add;
		uint64_t cur_until = os_atomic_load(&cpufreq_launch_boost_until, relaxed);
		while (cur_until > cap_until &&
		    !os_atomic_cmpxchg(&cpufreq_launch_boost_until, cur_until, cap_until, acq_rel)) {
			cur_until = os_atomic_load(&cpufreq_launch_boost_until, relaxed);
		}
		if (hakios_sched_k40_end_launch_fg != NULL) {
			hakios_sched_k40_end_launch_fg();
		}
	}
}
static volatile int cpufreq_fg_app_pid;
static volatile uint64_t cpufreq_fling_fg_note_at;

extern bool hakios_fuxi_audio_is_active(void) __attribute__((weak));
void hakios_k46_note_third_party_pid(int pid, const char *comm, uint32_t uid);
void hakios_k46_bg_enter_pid(int pid);
void hakios_k46_bg_thaw_pid(int pid);
bool hakios_k46_bg_claim_freeze(int pid);
void hakios_k46_bg_on_sys_resume(int pid);
void hakios_k46_bg_on_exit(int pid);

void hakios_cpufreq_note_fg_app_pid(int pid);
void
hakios_cpufreq_note_fg_app_pid(int pid)
{
	if (pid > 1) {
		int prev_fg = os_atomic_xchg(&cpufreq_fg_app_pid, pid, relaxed);
		k47_fg_switch_sync(prev_fg, pid);
	}
}

bool hakios_cpufreq_in_launch_boost(void);
bool
hakios_cpufreq_in_launch_boost(void)
{
	uint64_t until = os_atomic_load(&cpufreq_launch_boost_until, relaxed);
	return until != 0ULL && mach_absolute_time() < until;
}
static volatile uint64_t cpufreq_frame_active_until;
static volatile uint64_t cpufreq_fling_until;
static volatile uint64_t cpufreq_deadline_boost_until;
static volatile uint64_t cpufreq_deadline_ddr_until;
static volatile uint32_t cpufreq_deadline_good_streak;
static volatile uint32_t cpufreq_deadline_hits;
static volatile uint32_t cpufreq_deadline_pseudo_skipped;
static uint32_t cpufreq_k28_truemiss = 1u;
static uint32_t cpufreq_k31_eco = 1u;
static uint32_t cpufreq_k34_c1 = 1u;
static uint32_t cpufreq_k40_launch = 1u;

/* r907 K40A-v2: track true sustained 3D games (gpu_busy >= 45% for >= 2000ms) so transient
 * SpringBoard zoom / app-switch GPU bursts (25..44%) and touch_held NEVER suppress launch X3 100%. */
static inline bool
cpufreq_k40_update_sustained_3d(uint32_t *acc_ms, uint32_t dt_ms, bool panel_dark,
    bool frame_active, uint32_t gpu_busy)
{
	uint32_t cur = *acc_ms;
	if (!panel_dark && frame_active && gpu_busy >= 45u) {
		uint32_t next = cur + dt_ms;
		cur = (next > 5000u) ? 5000u : next;
	} else if (panel_dark || !frame_active || gpu_busy < 35u) {
		uint32_t dec = dt_ms * 2u;
		cur = (cur > dec) ? (cur - dec) : 0u;
	}
	*acc_ms = cur;
	return cur >= 2000u;
}

static inline uint32_t
cpufreq_k40_cool_launch_x3_cap(uint32_t d, uint32_t base_cap, uint32_t top, int temp_mc,
    bool launch_boosted, bool sustained_3d)
{
	if (cpufreq_k40_launch != 0u && d == 2u && launch_boosted && !sustained_3d && temp_mc < 82000) {
		return top;
	}
	return base_cap;
}
static volatile uint32_t cpufreq_clpc_prev_dt_us;
static volatile uint64_t cpufreq_last_frame_at;
static volatile uint64_t cpufreq_prev_frame_dt_ns;
static volatile uint64_t cpufreq_last_urgent_anim_at;
static volatile uint32_t cpufreq_c0_last_busy;
static volatile bool cpufreq_gov_active;
static volatile bool cpufreq_gov_stop;
static volatile bool cpufreq_gov_deep_sleep;
static volatile uint32_t ddr_cur_vote;
static uint32_t cpufreq_gov_wake;
static int cpufreq_cur_mhz_sysctl;
static int cpufreq_gov_scales_sysctl;
static int cpufreq_ddr_vote_sysctl;
static int bg_duty_pct_sysctl = 3;
static int bg_duty_cycles_sysctl;
static volatile int cpufreq_debounced_temp_mc = -273000;
static int cpufreq_temp_sample_prev_mc = -273000;
static uint64_t cpufreq_temp_sample_at;

#include "hakios_r957_k63r_return.h"
SYSCTL_DECL(_kern_hakios);
SYSCTL_INT(_kern_hakios, OID_AUTO, cpu_freq_mhz, CTLFLAG_RD | CTLFLAG_LOCKED, &cpufreq_cur_mhz_sysctl, 0,
    "current SM8550 big cluster frequency in MHz");
SYSCTL_INT(_kern_hakios, OID_AUTO, cpu_gov_scales, CTLFLAG_RD | CTLFLAG_LOCKED, &cpufreq_gov_scales_sysctl, 0,
    "number of dynamic EPSS CPU frequency transitions");
SYSCTL_INT(_kern_hakios, OID_AUTO, ddr_vote_cur, CTLFLAG_RD | CTLFLAG_LOCKED, &cpufreq_ddr_vote_sysctl, 0,
    "current dynamic DDR/NoC BCM bandwidth vote");

/* R957-K63R: read-only fb_dark & per-cluster MHz sysctls */
static int
hakios_k63r_fb_dark_sysctl(__unused struct sysctl_oid *oidp, __unused void *arg1,
    __unused int arg2, struct sysctl_req *req)
{
	int dark = hakios_k63r_fb_dark_norm((hakios_fb_panel_is_dark != NULL) ? hakios_fb_panel_is_dark() : 0);
	return sysctl_io_number(req, dark, sizeof(dark), NULL, NULL);
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, fb_dark, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, hakios_k63r_fb_dark_sysctl, "I", "1 when panel_dark is active, 0 when lit");

static int
hakios_k63r_cluster_mhz_sysctl(__unused struct sysctl_oid *oidp, __unused void *arg1,
    int arg2, struct sysctl_req *req)
{
	int mhz = 0;
	if (arg2 >= 0 && arg2 < (int)EPSS_DOMAINS) {
		uint32_t row = os_atomic_load(&epss_cur_row[arg2], relaxed);
		if (row <= epss_max_row[arg2] && row < (uint32_t)(sizeof(epss_khz[0]) / sizeof(epss_khz[0][0]))) {
			mhz = hakios_k63r_khz_to_mhz_clamped(epss_khz[arg2][row]);
		}
	}
	return sysctl_io_number(req, mhz, sizeof(mhz), NULL, NULL);
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, cpu_c0_mhz, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, hakios_k63r_cluster_mhz_sysctl, "I", "SM8550 Silver cluster frequency in MHz");
SYSCTL_PROC(_kern_hakios, OID_AUTO, cpu_c1_mhz, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 1, hakios_k63r_cluster_mhz_sysctl, "I", "SM8550 Gold cluster frequency in MHz");
SYSCTL_PROC(_kern_hakios, OID_AUTO, cpu_c2_mhz, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 2, hakios_k63r_cluster_mhz_sysctl, "I", "SM8550 Prime cluster frequency in MHz");

/*
 * 按当前热点温度、集群负载与交互/3D 游戏渲染态计算各集群 EPSS 最高允许档位：
 * - 严守 >=82°C 终极安全墙与单调非增；
 * - r697: 在 3D 高 GPU 连续出帧 (frame_active && gpu_busy>=35%) 或持续按屏 (touch_held) 窗口下，
 *   将 68~76°C 温区上限温和放宽至 72~80%，清凉重载允许首开/团战瞬顶 92/88%，
 *   同时保持纯静置/非交互后台零增耗与原有冷静降频曲线不变。
 */
/*
 * r764 S1 SM8550 满血电竞/重负载温控曲线（严格单调非增、100% 原厂 EPSS 频表、零待机增耗、严守 105°C 硬件熔断）：
/*
 * r818-120hz-lock: 真苹果 SM8550 黄金甜点 TDP 热预算算法（长局焊死 120Hz，严守 >=92°C 安全底线与待机零增耗）：
 * - 实测 r817 王者第 2 分钟 Prime X3 冲 3.19GHz(100%) 暴增 ~2.2W 单核废热把 cpu-1-9 烤至 91.1°C 触发全芯片热墙；
 * - game_or_hold 将 Prime X3(d==2) 封顶在最高能效甜点 88%(~2.80GHz: 88->88->86->84->76->50%)，直降单核热点 6~8°C；
 * - 4xA715 主力大核(d==1)全程保持高能效满血输出 (100->98->96->94->86->56%)，配合 AMP 解放 pri=31 吃满 4xA715；
 * - 3xA510 小核(d==0)采用不堵队甜点 (80->74->68->64->56->48%)，消除 1228MHz 97% 排队；
 * - 纯非交互静置/后台 (!frame_active): 逐字节沿用原 60/62/58% 封顶，待机功耗 +0 mW。
 */
static uint32_t
epss_thermal_cap(uint32_t d, int temp_mc, uint32_t busy, bool interactive_burst, bool frame_active, bool game_or_hold)
{
	uint32_t top = epss_max_row[d];
	if (top == 0) {
		return 0;
	}
	uint32_t pct;
	if (temp_mc >= 95000) {
		/* r862 (#1222): 硬熔断保命墙对齐 95.0°C (0ms 防抖直通线)，原样保留安全降频与待机零增耗 */
		if (interactive_burst || game_or_hold) {
			pct = (d == 0u) ? 48u : (d == 1u ? 56u : 50u);
		} else {
			pct = (d == 0u) ? 50u : (d == 1u ? 48u : 40u);
		}
	} else if (interactive_burst || game_or_hold) {
		if (temp_mc >= 92000) {
			/* r862 + r893 K31 + r896 K34C [92,95)C: X3 仍严格封顶 54% 控温，仅保高能效 c1(4xA715) 72% 抗单核瞬峰 */
			pct = game_or_hold ? ((d == 0u) ? 54u : (d == 1u ? 80u : 66u))
			                   : (cpufreq_k31_eco != 0u
			                      ? ((d == 0u) ? 50u : (d == 1u ? (cpufreq_k34_c1 != 0u ? 72u : 64u) : 54u))
			                      : ((d == 0u) ? 50u : (d == 1u ? 56u : 50u)));
		} else if (temp_mc >= 89000) {
			/* r862 + r893 K31 + r896 K34C [89,92)C: X3 仍严格压在 64%，仅保高能效 c1(4xA715) 84% 消抖音 1920MHz 抖动 */
			pct = game_or_hold ? ((d == 0u) ? 60u : (d == 1u ? 88u : 74u))
			                   : (cpufreq_k31_eco != 0u
			                      ? ((d == 0u) ? 54u : (d == 1u ? (cpufreq_k34_c1 != 0u ? 84u : 76u) : 64u))
			                      : ((d == 0u) ? 54u : (d == 1u ? 64u : 58u)));
		} else if (temp_mc >= 86000) {
			/* r860/r862 + r893 K31 [86,89)C: 彻底消灭非游戏交互态 86C 腰斩至 64%/58%，4xA715 稳保 86% + X3 柔压 72% */
			pct = game_or_hold ? ((d == 0u) ? 64u : (d == 1u ? 94u : 80u))
			                   : (cpufreq_k31_eco != 0u
			                      ? ((d == 0u) ? 58u : (d == 1u ? 86u : 72u))
			                      : ((d == 0u) ? 54u : (d == 1u ? 64u : 58u)));
		} else if (temp_mc >= 80000) {
			/* r860/r893 K31 [80,86)C: 交互态 4xA715 稳保 92% 甜点 + X3 柔压 80% 控温，零热浪滑坡 */
			pct = game_or_hold ? ((d == 0u) ? 70u : (d == 1u ? 98u : 86u))
			                   : (cpufreq_k31_eco != 0u
			                      ? ((d == 0u) ? 64u : (d == 1u ? 92u : 80u))
			                      : ((d == 0u) ? 62u : (d == 1u ? 78u : 74u)));
		} else if (temp_mc >= 74000) {
			/* r860/r893 K31 [74,80)C: 交互态 4xA715 94% / X3 86% 平滑过渡 */
			pct = game_or_hold ? ((d == 0u) ? 74u : (d == 1u ? 100u : 88u))
			                   : (cpufreq_k31_eco != 0u
			                      ? ((d == 0u) ? 72u : (d == 1u ? 94u : 86u))
			                      : ((d == 0u) ? 72u : (d == 1u ? 88u : 84u)));
		} else if (game_or_hold) {
			if (temp_mc >= 70000) {
				pct = (d == 0u) ? 74u : (d == 1u ? 98u : 88u);
			} else {
				pct = (d == 0u) ? 80u : (d == 1u ? 100u : 88u);
			}
		} else {
			pct = (d == 0u) ? 84u : (d == 1u ? 96u : 92u);
		}
	} else if (!frame_active) {
		if (temp_mc >= 74000) {
			pct = (d == 0u) ? 54u : (d == 1u ? 52u : 44u);
		} else if (temp_mc >= 68000) {
			pct = (d == 0u) ? 58u : (d == 1u ? 60u : 58u);
		} else {
			uint32_t c0_cap = (temp_mc >= 62000) ? 58u : 60u;
			pct = (d == 0u) ? c0_cap : (d == 1u ? 62u : 58u);
		}
	} else if (temp_mc >= 86000) {
		pct = (d == 0u) ? 54u : (d == 1u ? 52u : 44u);
	} else if (temp_mc >= 80000) {
		pct = (d == 0u) ? 64u : (d == 1u ? 66u : 62u);
	} else if (busy >= 70u) {
		if (temp_mc >= 74000) {
			pct = (d == 0u) ? 78u : (d == 1u ? 82u : 78u);
		} else {
			pct = (d == 0u) ? 88u : (d == 1u ? 92u : 88u);
		}
	} else if (temp_mc >= 74000) {
		pct = (d == 0u) ? 64u : (d == 1u ? 66u : 62u);
	} else if (temp_mc >= 68000) {
		pct = (d == 0u) ? 64u : (d == 1u ? 68u : 66u);
	} else {
		pct = (d == 0u) ? 64u : (d == 1u ? 72u : 70u);
	}
	return (top * pct) / 100u;
}

static inline uint32_t HAKIOS_K43_NOFP
epss_thermal_cap_k43(uint32_t d, int temp_mc, uint32_t busy, uint32_t total_busy,
    bool interactive_burst, bool frame_active, bool base_headroom, bool true_game_or_hold,
    bool launch_cool, bool *out_tdp_hit)
{
	uint32_t top = epss_max_row[d];
	if (top == 0u) {
		if (out_tdp_hit != NULL) *out_tdp_hit = false;
		return 0u;
	}
	uint32_t base_row = epss_thermal_cap(d, temp_mc, busy, interactive_burst, frame_active, base_headroom);
	if (cpufreq_k43_tdp == 0u) {
		if (out_tdp_hit != NULL) *out_tdp_hit = false;
		return base_row;
	}
	uint32_t base_pct = (base_row * 100u + top - 1u) / top;
	if (base_pct > 100u) base_pct = 100u;
	bool hit = false;
	uint32_t eff_pct = hakios_k43_tdp_cap_pct(cpufreq_k43_tdp, d, temp_mc, total_busy,
	    true_game_or_hold, launch_cool, base_pct, &hit);
	if (out_tdp_hit != NULL) {
		*out_tdp_hit = hit;
	}
	if (!hit) {
		return base_row;
	}
	uint32_t tdp_row = (top * eff_pct) / 100u;
	return (tdp_row < base_row) ? tdp_row : base_row;
}

/* 原子写入 EPSS 目标档位（仅允许单调升频快路径与 governor 主线程并发安全更新） */
static void
epss_apply_row(uint32_t d, uint32_t want, bool boost_only)
{
	if (d >= EPSS_DOMAINS || epss_base[d] == 0 || epss_max_row[d] == 0) {
		return;
	}
	if (want > epss_max_row[d]) {
		want = epss_max_row[d];
	}
	uint32_t cur = os_atomic_load(&epss_cur_row[d], relaxed);
	for (;;) {
		if (want == cur || (boost_only && want <= cur)) {
			return;
		}
		if (os_atomic_cmpxchg(&epss_cur_row[d], cur, want, acq_rel)) {
			*(volatile uint32_t *)(epss_base[d] + EPSS_PERF_STATE) = want;
			os_atomic_inc(&cpufreq_gov_scales_sysctl, relaxed);
			if (d == 1) {
				cpufreq_cur_mhz_sysctl = (int)(epss_khz[d][want] / 1000u);
			}
			return;
		}
		cur = os_atomic_load(&epss_cur_row[d], relaxed);
	}
}

/* 2 周期高温峰值防抖（>=450ms 独立热样确认才升档封顶，>=84°C 紧急安全墙直通、降温秒追，消除单核 1 秒尖峰误杀大核） */
static int
cpufreq_update_debounced_temp_mc(uint64_t now)
{
	int raw_mc = hakios_thermal_max_mc();
	int cur_deb = os_atomic_load(&cpufreq_debounced_temp_mc, relaxed);
	/* r843: 92-95C 走 2 周期(450ms)防抖确认后再降频，杜绝单核 1ms 瞬峰毛刺误触发全核 1651MHz+GPU 615MHz 急刹；>=95C 仍 0ms 立即硬直通 */
	if (cur_deb <= -200000 || raw_mc >= 95000 || raw_mc <= cur_deb) {
		cpufreq_temp_sample_prev_mc = raw_mc;
		cpufreq_temp_sample_at = now;
		os_atomic_store(&cpufreq_debounced_temp_mc, raw_mc, relaxed);
		return raw_mc;
	}
	uint64_t dt_ns = 0;
	if (now > cpufreq_temp_sample_at) {
		absolutetime_to_nanoseconds(now - cpufreq_temp_sample_at, &dt_ns);
	}
	if (cpufreq_temp_sample_at == 0 || dt_ns >= 450ULL * NSEC_PER_MSEC) {
		int prev = (cpufreq_temp_sample_prev_mc <= -200000) ? raw_mc : cpufreq_temp_sample_prev_mc;
		int confirmed = (prev < raw_mc) ? prev : raw_mc;
		int eff = (confirmed > cur_deb) ? confirmed : cur_deb;
		cpufreq_temp_sample_prev_mc = raw_mc;
		cpufreq_temp_sample_at = now;
		os_atomic_store(&cpufreq_debounced_temp_mc, eff, relaxed);
		return eff;
	}
	return cur_deb;
}

static inline int
cpufreq_effective_temp_mc(void)
{
	int eff = os_atomic_load(&cpufreq_debounced_temp_mc, relaxed);
	return (eff <= -200000) ? hakios_thermal_max_mc() : eff;
}

/* 零延迟快升活跃集群至交互甜点档（空载小核 c0 <20% 时跳过升频永驻 307MHz，杜绝白烧漏电） */
static void
epss_fast_boost(uint32_t big_pct, uint32_t little_pct, uint32_t prime_pct, bool interactive_burst, bool wake_gov, bool launch_burst)
{
	if (!os_atomic_load(&cpufreq_gov_active, acquire) || os_atomic_load(&cpufreq_gov_stop, relaxed)) {
		return;
	}
	int temp_mc = cpufreq_effective_temp_mc();
	const bool fb_is_game = (cpufreq_k43_tdp != 0u)
	    ? (os_atomic_load(&cpufreq_k43_last_game_or_hold, relaxed) != 0u)
	    : os_atomic_load(&cpufreq_touch_held, acquire);
	const bool fb_launch_cool = launch_burst && (temp_mc < 82000);
	const bool burst_headroom = fb_is_game || (launch_burst && temp_mc < 86000);
	const uint32_t fb_total_busy = os_atomic_load(&cpufreq_k43_last_total_busy, relaxed);
	const uint32_t pcts[EPSS_DOMAINS] = { little_pct, big_pct, prime_pct };
	for (uint32_t d = 0; d < EPSS_DOMAINS; d++) {
		if (pcts[d] == 0u || epss_base[d] == 0 || epss_max_row[d] == 0) {
			continue;
		}
		if (d == 0u && !interactive_burst && os_atomic_load(&cpufreq_c0_last_busy, relaxed) < 20u) {
			continue;
		}
		uint32_t cap = epss_thermal_cap_k43(d, temp_mc, (pcts[d] >= 80u) ? 85u : 60u,
		    fb_total_busy, interactive_burst, interactive_burst, burst_headroom, fb_is_game, fb_launch_cool, NULL);
		bool fb_sustained_3d = (os_atomic_load(&cpufreq_k40_sustained_3d, relaxed) != 0u);
		cap = cpufreq_k40_cool_launch_x3_cap(d, cap, epss_max_row[d], temp_mc,
		    launch_burst, fb_sustained_3d);
		if (cpufreq_k61_lit_eco != 0u && !launch_burst) {
			cap = hakios_k61_cap_override(d, cap, epss_max_row[d], temp_mc,
			    fb_is_game, interactive_burst, interactive_burst, fb_total_busy);
		} else if (cpufreq_k56_power != 0u && !launch_burst) {
			cap = hakios_k56_cap_override(d, cap, epss_max_row[d], temp_mc,
			    fb_is_game, interactive_burst, interactive_burst, fb_total_busy);
		}
		uint32_t target = (epss_max_row[d] * pcts[d]) / 100u;
		if (target > cap) {
			target = cap;
		}
		epss_apply_row(d, target, true);
	}
	/* 若 governor 正在静默休眠，或 DDR 尚低于 0x2400（如看抖音视频 0x1000 时手指突然起滑），<1ms 立即唤醒同步拉满 DDR 带宽 */
	if (wake_gov && ml_get_interrupts_enabled() &&
	    (os_atomic_load(&cpufreq_gov_deep_sleep, acquire) ||
	     os_atomic_load(&ddr_cur_vote, relaxed) < 0x2400u)) {
		thread_wakeup((event_t)&cpufreq_gov_wake);
	}
}

void hakios_cpufreq_touch_boost_ex(bool is_down);
void
hakios_cpufreq_touch_boost_ex(bool is_down)
{
	uint64_t now = mach_absolute_time();
	uint64_t prev_touch = os_atomic_load(&cpufreq_last_touch_at, relaxed);
	uint64_t add = 0;
	/* 记录最近一次真实用户触控时间戳（回调 450ms 完整覆盖真实滑屏-停顿-再滑间隔，彻底消灭连续慢滑 DDR 锯齿抖动） */
	os_atomic_store(&cpufreq_last_touch_at, now, relaxed);
	nanoseconds_to_absolutetime(450ULL * NSEC_PER_MSEC, &add);
	os_atomic_store(&cpufreq_touch_boost_until, now + add, relaxed);

	uint64_t since_prev_ns = ~0ULL;
	if (prev_touch != 0 && now >= prev_touch) {
		absolutetime_to_nanoseconds(now - prev_touch, &since_prev_ns);
	}
	/* r864 K1: 新手指按下沿 (is_down) 0ms 直顶，绕开 <200ms 连点打断吞 boost */
	bool first_touch = is_down || (prev_touch == 0 || now <= prev_touch || since_prev_ns >= 200ULL * NSEC_PER_MSEC);
	if (first_touch) {
		if (hakios_fb_panel_is_dark != NULL && hakios_fb_panel_is_dark() != 0 &&
		    hakios_fb_panel_wake != NULL) {
			hakios_fb_panel_wake("touch");
		}
		/*
		 * r791-phase1 / r864 真首触起手沿：0ms 一步直顶当前温区 cap (c1=96% / c2=96%)，
		 * 并立刻唤醒 governor 拉满 DDR 0x3fff (16383)；连续 move 期间只要 DDR 未达 0x3fff 亦立刻唤醒拉满。
		 */
		if (cpufreq_k56_power != 0u) {
			uint32_t k56_c0 = (os_atomic_load(&cpufreq_c0_last_busy, relaxed) >= 35u) ? 52u : 38u;
			epss_fast_boost(86u, k56_c0, 82u, true, true, is_down);
		} else {
			uint32_t c0_pct = (os_atomic_load(&cpufreq_c0_last_busy, relaxed) >= 35u) ? 62u : 46u;
			epss_fast_boost(96u, c0_pct, 96u, true, true, is_down);
		}
	} else if (os_atomic_load(&ddr_cur_vote, relaxed) < (cpufreq_k56_power != 0u ? 0x2400u : 0x3fffu) && ml_get_interrupts_enabled()) {
		thread_wakeup((event_t)&cpufreq_gov_wake);
	}
	if (hakios_gpu_touch_boost != NULL) {
		hakios_gpu_touch_boost();
	}
	/* r866 K4: 触控滑屏期同步给当前前台 App 续期 300ms Prime X3 快车道（不挤压 backboardd/游戏） */
	{
		int fg_pid = os_atomic_load(&cpufreq_fg_app_pid, relaxed);
		if (fg_pid > 1 && hakios_sched_note_launch_fg != NULL) {
			hakios_sched_note_launch_fg(fg_pid, 300u);
		}
		if (hakios_sched_note_touch_fg != NULL) {
			hakios_sched_note_touch_fg(fg_pid, 650u);
		}
	}
}

void hakios_cpufreq_touch_boost(void);
void
hakios_cpufreq_touch_boost(void)
{
	hakios_cpufreq_touch_boost_ex(false);
}

/* 实时同步手指物理按屏状态（抬手瞬间即清 0，静置功耗 +0 mW） */
void hakios_cpufreq_touch_set_held(bool held);
void
hakios_cpufreq_touch_set_held(bool held)
{
	os_atomic_store(&cpufreq_touch_held, held, release);
}

/*
 * r698 收紧长按保频与 DDR 续期（根除日常静态按屏死锁 DDR 0x2400 lo=0% 烤机）：
 * - 仅真 3D 连续渲染 (frame_active && gpu_busy >= 25%) 才延展 450ms 触控窗口、维持 DDR 0x2400 并续期 GPU；
 * - 普通静态按屏/非游戏触控仅维持高能效中档 DDR 0x1000，不拉 0x2400 也不空醒 GPU。
 */
void hakios_cpufreq_touch_hold_keep(void);
void
hakios_cpufreq_touch_hold_keep(void)
{
	uint64_t now = mach_absolute_time();
	bool frame_active = now < os_atomic_load(&cpufreq_frame_active_until, relaxed);
	uint32_t gpu_busy = (hakios_gpu_busy_pct != NULL) ? hakios_gpu_busy_pct() : 0u;
	uint64_t prev_dt_ns = os_atomic_load(&cpufreq_prev_frame_dt_ns, relaxed);
	bool real_3d_hold = frame_active && (gpu_busy >= 10u || (prev_dt_ns != 0ULL && prev_dt_ns <= 20ULL * NSEC_PER_MSEC));

	os_atomic_store(&cpufreq_touch_held, true, release);
	os_atomic_store(&cpufreq_last_touch_at, now, relaxed);
	if (real_3d_hold) {
		uint64_t add = 0;
		nanoseconds_to_absolutetime(450ULL * NSEC_PER_MSEC, &add);
		os_atomic_store(&cpufreq_touch_boost_until, now + add, relaxed);
		if (ml_get_interrupts_enabled() &&
		    (os_atomic_load(&cpufreq_gov_deep_sleep, acquire) ||
		     os_atomic_load(&ddr_cur_vote, relaxed) < 0x2400u)) {
			thread_wakeup((event_t)&cpufreq_gov_wake);
		}
		if (hakios_gpu_touch_boost != NULL) {
			hakios_gpu_touch_boost();
		}
	} else if (ml_get_interrupts_enabled() &&
	    (os_atomic_load(&cpufreq_gov_deep_sleep, acquire) ||
	     os_atomic_load(&ddr_cur_vote, relaxed) < 0x1000u)) {
		thread_wakeup((event_t)&cpufreq_gov_wake);
	}
}

bool hakios_cpufreq_touch_recent_ms(uint32_t window_ms);
bool
hakios_cpufreq_touch_recent_ms(uint32_t window_ms)
{
	uint64_t last = os_atomic_load(&cpufreq_last_touch_at, relaxed);
	uint64_t now = mach_absolute_time();
	if (last == 0 || now < last) {
		return false;
	}
	uint64_t dt_ns = 0;
	absolutetime_to_nanoseconds(now - last, &dt_ns);
	return dt_ns < (uint64_t)window_ms * NSEC_PER_MSEC;
}

void hakios_cpufreq_launch_boost_pid(int pid, uint32_t ms);
void
hakios_cpufreq_launch_boost_pid(int pid, uint32_t ms)
{
	if (!os_atomic_load(&cpufreq_gov_active, acquire) || os_atomic_load(&cpufreq_gov_stop, relaxed)) {
		return;
	}
	if (!hakios_k63_allow_boost_in_state(cpufreq_k63_dark_en != 0u,
	    (hakios_fb_panel_is_dark != NULL) && (hakios_fb_panel_is_dark() != 0))) {
		os_atomic_inc(&cpufreq_k63_dark_boost_blocked, relaxed);
		return;
	}
	if (ms < 200u) {
		ms = 200u;
	} else if (ms > 4000u) {
		/* Cold app launch (e.g. Unity/smoba/bili) stays black for >650ms before first frame;
		 * allow bounded launch_boost up to 4000ms (still thermal-capped, +0mW when idle). */
		ms = 4000u;
	}
	/* r867 K3/Q7: 新 PID 立刻登记至多 2600ms 冷启 5 核高速通道（覆盖 QQ T4=2.57s 首 Metal CB，轻量 App 首帧 250ms 早退熄火） */
	if (pid > 1 && hakios_sched_note_launch_fg != NULL) {
		hakios_sched_note_launch_fg(pid, ms < 4000u ? ms : 4000u);
	}
	uint64_t now = mach_absolute_time();
	/* r864 K1: 连点冷却从 300ms 缩至 40ms，且新 PID 切换 0ms 无冷却放行 */
	int prev_pid = os_atomic_load(&cpufreq_last_launch_pid, relaxed);
	bool new_pid = (pid > 1 && pid != prev_pid);
	uint64_t min_gap = 0;
	nanoseconds_to_absolutetime(40ULL * NSEC_PER_MSEC, &min_gap);
	uint64_t last_req = os_atomic_load(&cpufreq_last_launch_req, relaxed);
	for (;;) {
		if (!new_pid && last_req != 0 && now > last_req && (now - last_req) < min_gap) {
			return;
		}
		if (os_atomic_cmpxchg(&cpufreq_last_launch_req, last_req, now, acq_rel)) {
			break;
		}
		last_req = os_atomic_load(&cpufreq_last_launch_req, relaxed);
	}
	if (pid > 1) {
		os_atomic_store(&cpufreq_last_launch_pid, pid, relaxed);
	}

	uint64_t add = 0;
	nanoseconds_to_absolutetime((uint64_t)ms * NSEC_PER_MSEC, &add);
	uint64_t until = now + add;
	uint64_t prev = os_atomic_load(&cpufreq_launch_boost_until, relaxed);
	while (until > prev && !os_atomic_cmpxchg(&cpufreq_launch_boost_until, prev, until, acq_rel)) {
		prev = os_atomic_load(&cpufreq_launch_boost_until, relaxed);
	}
	/* r908 K41B: clear stale post-game sustained_3d immediately on new app launch so epss_fast_boost
	 * and governor deliver 100% Prime X3 (3187MHz) when temp < 82C (e.g. QQ#2 right after smoba). */
	if (cpufreq_k41_should_clear_s3d(cpufreq_k41_s3d_clear, new_pid, ms)) {
		cpufreq_k41_clear_sustained_3d_now();
	}
	/* r864+r906 K40A: 清凉冷启 (<82°C 非持续3D) 瞬时释放 Prime X3 100% (3187MHz) 并启用 <=4.0s XPC 小核隔离 */
	epss_fast_boost(96u, 66u, (cpufreq_k40_launch != 0u) ? 100u : 96u, true, true, true);
	if (hakios_sched_k40_note_launch_fg != NULL) {
		hakios_sched_k40_note_launch_fg(pid, (ms > 4000u) ? 4000u : ms);
	}
	if (hakios_gpu_launch_boost != NULL) {
		hakios_gpu_launch_boost(ms < 1000u ? ms : 1000u);
	} else if (hakios_gpu_anim_boost != NULL) {
		hakios_gpu_anim_boost();
	}
}

void hakios_cpufreq_launch_boost(uint32_t ms);
void
hakios_cpufreq_launch_boost(uint32_t ms)
{
	hakios_cpufreq_launch_boost_pid(0, ms);
}

static int
sysctl_cpufreq_launch_boost(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	int val = 0;
	uint64_t now = mach_absolute_time();
	uint64_t until = os_atomic_load(&cpufreq_launch_boost_until, relaxed);
	if (until > now) {
		uint64_t rem_ns = 0;
		absolutetime_to_nanoseconds(until - now, &rem_ns);
		val = (int)(rem_ns / NSEC_PER_MSEC);
	}
	int error = sysctl_handle_int(oidp, &val, 0, req);
	if (error != 0 || req->newptr == USER_ADDR_NULL) {
		return error;
	}
	if (val > 0) {
		/* r866 Q2: 修复 pid=0 空转 Bug，透传 proc_selfpid() 真正激活 5 核快车道并绕开冷却 */
		hakios_cpufreq_launch_boost_pid(proc_selfpid(), (uint32_t)val);
	}
	return 0;
}

SYSCTL_PROC(_kern_hakios, OID_AUTO, launch_boost, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
    NULL, 0, sysctl_cpufreq_launch_boost, "I", "trigger transient app launch/foreground boost (ms)");

void hakios_cpufreq_note_frame(void);
void
hakios_cpufreq_note_frame(void)
{
	if (!hakios_k63_allow_boost_in_state(cpufreq_k63_dark_en != 0u,
	    (hakios_fb_panel_is_dark != NULL) && (hakios_fb_panel_is_dark() != 0))) {
		return;
	}
	uint64_t now = mach_absolute_time();
	uint64_t prev_frame = os_atomic_load(&cpufreq_last_frame_at, relaxed);
	os_atomic_store(&cpufreq_last_frame_at, now, relaxed);
	if (prev_frame == 0 || now <= prev_frame) {
		return;
	}
	uint64_t frame_dt_ns = 0;
	absolutetime_to_nanoseconds(now - prev_frame, &frame_dt_ns);
	os_atomic_store(&cpufreq_prev_frame_dt_ns, frame_dt_ns, relaxed);
	/*
	 * 精准区分真实连续出帧 (>=20fps 即 dt<=50ms，100% 覆盖 24/30/60/120Hz 视频与滚动) 与静默桌面偶发单帧 (1~5fps)：
	 * - 仅连续出帧才续期 120ms frame_active（拉 DDR 0x1000 + 保出帧地板，且若 governor 正 300ms 深睡则 0ms 瞬醒）；
	 * - 静默偶发单帧 (dt>50ms) 绝不再把 DDR 从 0x0400 顶回 0x1000 或抬升频率地板，稳守静默低唤醒！
	 */
	if (frame_dt_ns <= 50ULL * NSEC_PER_MSEC) {
		uint64_t add = 0;
		nanoseconds_to_absolutetime(120ULL * NSEC_PER_MSEC, &add);
		bool edge_active = (now >= os_atomic_load(&cpufreq_frame_active_until, relaxed));
		os_atomic_store(&cpufreq_frame_active_until, now + add, relaxed);
		if (edge_active) {
			/* 从静默转入连续出帧的唯一第 1 帧边沿：轻量化预升大核/X3 至 58%，消抹 50ms 冷启升频盲区且不抬高 DDR 0x2400 */
			epss_fast_boost(58u, 0u, 58u, false, true, false);
		} else if (os_atomic_load(&cpufreq_gov_deep_sleep, acquire) && ml_get_interrupts_enabled()) {
			thread_wakeup((event_t)&cpufreq_gov_wake);
		}
	}

	uint64_t last_touch = os_atomic_load(&cpufreq_last_touch_at, relaxed);
	if (last_touch != 0 && now >= last_touch) {
		uint64_t since_touch_ns = 0;
		absolutetime_to_nanoseconds(now - last_touch, &since_touch_ns);
		/*
		 * r866 K2: 扩宽 Fling 惯性滚屏窗口至 2200ms、单帧容错 40ms、CPU 提至 86/84%，
		 * 彻底消灭 iOS 长列表快甩惯性中后段掉频与“偶发卡顿掐死 Fling”死循环；停滑 100ms 仍瞬灭。
		 */
		uint64_t fling_dt_cap_ns = (cpufreq_k31_eco != 0u) ? (75ULL * NSEC_PER_MSEC) : (40ULL * NSEC_PER_MSEC);
		const uint64_t k55_fl_win_ns = (cpufreq_k55_fusion != 0u)
		    ? ((uint64_t)hakios_k55_fling_window_ms(frame_dt_ns) * NSEC_PER_MSEC)
		    : (2200ULL * NSEC_PER_MSEC);
		if (since_touch_ns <= k55_fl_win_ns && frame_dt_ns <= fling_dt_cap_ns) {
			uint64_t fling_add = 0;
			nanoseconds_to_absolutetime(100ULL * NSEC_PER_MSEC, &fling_add);
			os_atomic_store(&cpufreq_fling_until, now + fling_add, relaxed);
			if (cpufreq_k56_power != 0u) {
				uint32_t fl_c0 = (os_atomic_load(&cpufreq_c0_last_busy, relaxed) >= 35u) ? 46u : 34u;
				epss_fast_boost(78u, fl_c0, 72u, true, false, false);
			} else {
				uint32_t fl_c0 = (os_atomic_load(&cpufreq_c0_last_busy, relaxed) >= 35u) ? 52u : 40u;
				epss_fast_boost(86u, fl_c0, 84u, true, false, false);
			}
			if (hakios_gpu_fling_keep != NULL) {
				hakios_gpu_fling_keep();
			}
			/* r866 K4: 惯性滚屏期每 100ms 续期一次前台 App 300ms Prime X3 快车道 */
			int fg_pid = os_atomic_load(&cpufreq_fg_app_pid, relaxed);
			if (fg_pid > 1 && hakios_sched_note_launch_fg != NULL) {
				uint64_t last_fn = os_atomic_load(&cpufreq_fling_fg_note_at, relaxed);
				uint64_t fn_gap = 0;
				nanoseconds_to_absolutetime(100ULL * NSEC_PER_MSEC, &fn_gap);
				if (last_fn == 0ULL || now >= last_fn + fn_gap) {
					if (os_atomic_cmpxchg(&cpufreq_fling_fg_note_at, last_fn, now, acq_rel)) {
						hakios_sched_note_launch_fg(fg_pid, 300u);
						if (hakios_sched_note_touch_fg != NULL) {
							hakios_sched_note_touch_fg(fg_pid, 650u);
						}
					}
				}
			}
		}
	}
}

void hakios_cpufreq_anim_boost(uint32_t ms);
void
hakios_cpufreq_anim_boost(uint32_t ms)
{
	if (!hakios_k63_allow_boost_in_state(cpufreq_k63_dark_en != 0u,
	    (hakios_fb_panel_is_dark != NULL) && (hakios_fb_panel_is_dark() != 0))) {
		os_atomic_inc(&cpufreq_k63_dark_boost_blocked, relaxed);
		return;
	}
	uint64_t now = mach_absolute_time();
	uint64_t last_touch = os_atomic_load(&cpufreq_last_touch_at, relaxed);
	uint64_t since_touch_ns = ~0ULL;
	if (last_touch != 0 && now >= last_touch) {
		absolutetime_to_nanoseconds(now - last_touch, &since_touch_ns);
	}
	bool launch_active = now < os_atomic_load(&cpufreq_launch_boost_until, relaxed);
	bool touch_held_now = os_atomic_load(&cpufreq_touch_held, acquire);
	const bool anim_frame_act = (now < os_atomic_load(&cpufreq_frame_active_until, relaxed));
	const uint32_t anim_gpu_busy = (hakios_gpu_busy_pct != NULL) ? hakios_gpu_busy_pct() : 0u;
	const bool anim_gpu_3d = (hakios_gpu_3d_game_active != NULL) ? (hakios_gpu_3d_game_active() != 0u) : false;
	const uint32_t anim_gpu_work = (hakios_gpu_ewma_work_us != NULL) ? hakios_gpu_ewma_work_us() : 0u;
	bool game_3d_now = (cpufreq_k55_fusion != 0u)
	    ? hakios_k55_anim_game3d_active(anim_frame_act, anim_gpu_busy, anim_gpu_work, anim_gpu_3d)
	    : ((cpufreq_k54_power != 0u)
	       ? hakios_k54_anim_game3d_active(anim_frame_act, anim_gpu_busy, anim_gpu_work, anim_gpu_3d)
	    : ((cpufreq_k53_power != 0u)
	       ? hakios_k53_anim_game3d_active(anim_frame_act, anim_gpu_busy, anim_gpu_3d)
	       : (anim_frame_act && anim_gpu_busy >= 20u)));
	if (since_touch_ns > 1500ULL * NSEC_PER_MSEC && !launch_active && !touch_held_now && !game_3d_now) {
		/*
		 * 超过 1.5s 无触控且非冷启期：稳态 24/30/60/120fps 视频 100% 降级 note_frame() 零增耗；
		 * 仅当高帧率流 (<=18ms) 突发掉拍 (>=24ms 且 <90ms) 时放行 1 次 140ms 急救（带 400ms 冷却防误伤）。
		 */
		uint64_t last_f = os_atomic_load(&cpufreq_last_frame_at, relaxed);
		uint64_t prev_dt = os_atomic_load(&cpufreq_prev_frame_dt_ns, relaxed);
		uint64_t cur_dt = ~0ULL;
		if (last_f != 0 && now > last_f) {
			absolutetime_to_nanoseconds(now - last_f, &cur_dt);
		}
		uint64_t last_urg = os_atomic_load(&cpufreq_last_urgent_anim_at, relaxed);
		uint64_t urg_gap = ~0ULL;
		if (last_urg != 0 && now > last_urg) {
			absolutetime_to_nanoseconds(now - last_urg, &urg_gap);
		}
		if (prev_dt > 0 && prev_dt <= 18ULL * NSEC_PER_MSEC &&
		    cur_dt >= 24ULL * NSEC_PER_MSEC && cur_dt < 90ULL * NSEC_PER_MSEC &&
		    urg_gap >= 400ULL * NSEC_PER_MSEC) {
			os_atomic_store(&cpufreq_last_urgent_anim_at, now, relaxed);
			ms = 140u;
		} else {
			hakios_cpufreq_note_frame();
			return;
		}
	}
	if (ms < 50u) {
		ms = 50u;
	} else if (ms > 180u) {
		ms = 180u;
	}
	os_atomic_store(&cpufreq_last_anim_req, now, relaxed);

	uint64_t add = 0;
	nanoseconds_to_absolutetime((uint64_t)ms * NSEC_PER_MSEC, &add);
	uint64_t until = now + add;
	uint64_t prev = os_atomic_load(&cpufreq_anim_boost_until, relaxed);
	if (until > prev) {
		os_atomic_store(&cpufreq_anim_boost_until, until, relaxed);
	}
	/* 真实交互多图层过渡帧：0ms 瞬拉高能效甜点大核 78% + Prime X3 74% + 小核 54% + 联动 GPU OPP 7 (受 >=70°C 温控封顶 OPP 6) */
	if (cpufreq_k56_power != 0u) {
		uint32_t k56_ac0 = (os_atomic_load(&cpufreq_c0_last_busy, relaxed) >= 35u) ? 42u : 0u;
		epss_fast_boost(68u, k56_ac0, 62u, true, true, false);
	} else {
		epss_fast_boost(78u, 54u, 74u, true, true, false);
	}
	if (hakios_gpu_anim_boost != NULL) {
		hakios_gpu_anim_boost();
	}
}

/*
 * r812-apple-clpc: 真苹果 CLPC 帧期限闭环回调（由 MiniIOMobileFramebuffer::show 每帧完工零锁上报）
 * - 仅在真实连续出帧 (0 < frame_dt_us <= 35000) 生效，静默单帧 0 触发、待机功耗 +0 mW；
 * - 检测到帧期限逼近/迟到 (late_swap || frame_dt_us > 9500 || gpu_wait_us > 4200 || driver_us > 1500) 且 <84°C 时，
 *   0ms 瞬拉大核/X3 能效甜点并联动 GPU/DDR，连续 8 帧稳态达标 (<=8800us 且 gpu_wait<2800us) 即刻自动撤回省电。
 */
void hakios_cpufreq_frame_deadline(uint32_t frame_dt_us, uint32_t gpu_wait_us, uint32_t driver_us, bool late_swap);
void
hakios_cpufreq_frame_deadline(uint32_t frame_dt_us, uint32_t gpu_wait_us, uint32_t driver_us, bool late_swap)
{
	if (!os_atomic_load(&cpufreq_gov_active, acquire) || os_atomic_load(&cpufreq_gov_stop, relaxed)) {
		return;
	}
	if (frame_dt_us == 0u || frame_dt_us > 35000u) {
		os_atomic_store(&cpufreq_clpc_prev_dt_us, 0u, relaxed);
		return;
	}
	uint32_t prev_dt = os_atomic_load(&cpufreq_clpc_prev_dt_us, relaxed);
	os_atomic_store(&cpufreq_clpc_prev_dt_us, frame_dt_us, relaxed);
	/* r813-gpu-clpc: 精准区分「真 120Hz 掉拍 / 管线超时」与「匀速 60fps 锁帧 App」：
	 * - 管线真超时 (gpu_wait > 3800us || driver > 1400us) 或 SwapEnd 迟到 (late_swap) 立即补给；
	 * - 120Hz 稳态突发掉拍 (prev_dt <= 10500us && frame_dt_us > 9800us) 立即补给；
	 * - 匀速 60fps (prev_dt > 10500us && gpu_wait <= 3800us && driver <= 1400us && !late_swap) 0 误触发，保留低温热容！ */
	/* r891 K28B-CLPC-TrueMiss-Decouple: 剔除满帧 120Hz 仅因异步 GPU 完工时长正常波动导致的伪超标，
	 * 仅对真迟到 (late_swap)、重合成 (driver>1400us)、真掉帧 (>13500us) 或 CPU 侧拖慢 (dt > gpu_wait+8500us) 拉起大核/X3。
	 * boot-arg cpufreq_k28_truemiss=0 可一键恢复旧版阈值（0 B 默认 boot_args）。 */
	bool cpu_pressure = false;
	bool gpu_pressure = false;
	bool wake_gpu_dl = false;
	bool pseudo_skip = false;
	bool eco_dl_boost = false;
	if (cpufreq_k55_fusion != 0u) {
		uint64_t dl_now = mach_absolute_time();
		bool dl_interact = hakios_cpufreq_touch_recent_ms(HAKIOS_K55_CLPC_INTERACT_MS) ||
		    (dl_now < os_atomic_load(&cpufreq_anim_boost_until, relaxed)) ||
		    (dl_now < os_atomic_load(&cpufreq_fling_until, relaxed)) ||
		    (dl_now < os_atomic_load(&cpufreq_launch_boost_until, relaxed)) ||
		    os_atomic_load(&cpufreq_touch_held, acquire);
		hakios_k55_classify_deadline(prev_dt, frame_dt_us, gpu_wait_us, driver_us, late_swap,
		    cpufreq_k28_truemiss != 0u, dl_interact, &cpu_pressure, &gpu_pressure, &wake_gpu_dl, &pseudo_skip, &eco_dl_boost);
	} else if (cpufreq_k54_power != 0u) {
		uint64_t dl_now = mach_absolute_time();
		bool dl_interact = hakios_cpufreq_touch_recent_ms(HAKIOS_K54_CLPC_INTERACT_MS) ||
		    (dl_now < os_atomic_load(&cpufreq_fling_until, relaxed)) ||
		    (dl_now < os_atomic_load(&cpufreq_launch_boost_until, relaxed)) ||
		    os_atomic_load(&cpufreq_touch_held, acquire);
		hakios_k54_classify_deadline(prev_dt, frame_dt_us, gpu_wait_us, driver_us, late_swap,
		    cpufreq_k28_truemiss != 0u, dl_interact, &cpu_pressure, &gpu_pressure, &wake_gpu_dl, &pseudo_skip);
	} else if (cpufreq_k53_power != 0u) {
		uint64_t dl_now = mach_absolute_time();
		bool dl_interact = hakios_cpufreq_touch_recent_ms(HAKIOS_K53_CLPC_INTERACT_MS) ||
		    (dl_now < os_atomic_load(&cpufreq_anim_boost_until, relaxed)) ||
		    (dl_now < os_atomic_load(&cpufreq_fling_until, relaxed)) ||
		    (dl_now < os_atomic_load(&cpufreq_launch_boost_until, relaxed)) ||
		    os_atomic_load(&cpufreq_touch_held, acquire);
		hakios_k53_classify_deadline(prev_dt, frame_dt_us, gpu_wait_us, driver_us, late_swap,
		    cpufreq_k28_truemiss != 0u, dl_interact, &cpu_pressure, &gpu_pressure, &wake_gpu_dl, &pseudo_skip);
	} else {
		bool raw_drop_120 = (prev_dt > 0u && prev_dt <= 10500u && frame_dt_us > 9800u);
		bool pseudo_gpu_jitter = (cpufreq_k28_truemiss != 0u) && !late_swap && (driver_us <= 1400u) &&
		    (frame_dt_us <= 13500u) && (frame_dt_us <= gpu_wait_us + 8500u);
		bool drop_from_120 = raw_drop_120 && !pseudo_gpu_jitter;
		cpu_pressure = late_swap || (driver_us > 1400u) || drop_from_120;
		gpu_pressure = (cpufreq_k28_truemiss != 0u)
		    ? ((gpu_wait_us > 4600u) || (gpu_wait_us > 3800u && (late_swap || frame_dt_us > 11000u)))
		    : (gpu_wait_us > 3800u);
		wake_gpu_dl = cpu_pressure || gpu_pressure;
		pseudo_skip = !cpu_pressure && !gpu_pressure && raw_drop_120 && pseudo_gpu_jitter;
	}
	if (pseudo_skip) {
		os_atomic_inc(&cpufreq_deadline_pseudo_skipped, relaxed);
	}
	bool pressure = cpu_pressure || gpu_pressure;
	if (pressure) {
		int temp_mc = cpufreq_effective_temp_mc();
		/* r862 (#1222): CLPC 帧期限兜底对齐 95°C 0ms 硬熔断墙（仍严格受 epss_thermal_cap 封顶，[92,95)C 最高 c1=80%/c2=66%） */
		if (temp_mc >= 95000) {
			return;
		}
		uint64_t now = mach_absolute_time();
		uint64_t last_dl = os_atomic_load(&cpufreq_k56_last_dl_boost_at, relaxed);
		uint64_t since_dl_ns = ~0ULL;
		if (last_dl != 0ULL && now > last_dl) {
			absolutetime_to_nanoseconds(now - last_dl, &since_dl_ns);
		}
		uint64_t since_dl_ms = (since_dl_ns == ~0ULL) ? 1000ULL : (since_dl_ns / NSEC_PER_MSEC);
		uint64_t last_eco_dl = os_atomic_load(&cpufreq_k61_last_eco_dl_at, relaxed);
		uint64_t since_eco_ns = ~0ULL;
		if (last_eco_dl != 0ULL && now > last_eco_dl) {
			absolutetime_to_nanoseconds(now - last_eco_dl, &since_eco_ns);
		}
		uint64_t since_eco_ms = (since_eco_ns == ~0ULL) ? 1000ULL : (since_eco_ns / NSEC_PER_MSEC);
		bool k56_arm_until = true;
		bool k56_allow_fb = true;
		bool k61_allow_gpu = true;
		if (!hakios_k61_clpc_should_arm_boost(cpufreq_k61_lit_eco != 0u, cpufreq_k56_power != 0u,
		    eco_dl_boost, late_swap, frame_dt_us, gpu_wait_us, driver_us,
		    since_dl_ms, since_eco_ms, &k56_arm_until, &k56_allow_fb, &k61_allow_gpu)) {
			os_atomic_inc(&cpufreq_deadline_pseudo_skipped, relaxed);
			if (eco_dl_boost) {
				os_atomic_inc(&cpufreq_k61_clpc_eco_skip, relaxed);
			}
			return;
		}
		if (eco_dl_boost) {
			os_atomic_store(&cpufreq_k61_last_eco_dl_at, now, relaxed);
		} else {
			os_atomic_store(&cpufreq_k56_last_dl_boost_at, now, relaxed);
		}
		uint64_t add = 0;
		nanoseconds_to_absolutetime((cpufreq_k56_power != 0u ? 90ULL : 120ULL) * NSEC_PER_MSEC, &add);
		uint64_t until = now + add;
		if (cpu_pressure && k56_arm_until) {
			if (until > os_atomic_load(&cpufreq_deadline_boost_until, relaxed)) {
				os_atomic_store(&cpufreq_deadline_boost_until, until, relaxed);
			}
		}
		const bool clpc_is_game = (os_atomic_load(&cpufreq_k43_last_game_or_hold, relaxed) != 0u);
		const bool clpc_k43_bound = hakios_k43_should_bound_clpc(cpufreq_k43_tdp, temp_mc, clpc_is_game);
		if (clpc_k43_bound) {
			os_atomic_inc(&cpufreq_k43_clpc_cap_hits, relaxed);
		} else if (!eco_dl_boost && k56_arm_until && (gpu_pressure || frame_dt_us > 11000u)) {
			if (until > os_atomic_load(&cpufreq_deadline_ddr_until, relaxed)) {
				os_atomic_store(&cpufreq_deadline_ddr_until, until, relaxed);
			}
		}
		os_atomic_store(&cpufreq_deadline_good_streak, 0u, relaxed);
		os_atomic_inc(&cpufreq_deadline_hits, relaxed);
		if (cpu_pressure && k56_allow_fb) {
			if (clpc_k43_bound) {
				/* r912 K43C: high-heat non-game CLPC stays strictly inside smooth TDP cap & never wakes DDR to 0x3fff */
				epss_fast_boost(76u, 0u, 62u, true, false, false);
			} else if (eco_dl_boost) {
				/* r956 K61A: rare non-interactive severe stall uses mild eco boost without touching X3 turbo */
				epss_fast_boost(cpufreq_k61_lit_eco != 0u ? 56u : (cpufreq_k56_power != 0u ? 66u : 72u), 0u,
				    cpufreq_k61_lit_eco != 0u ? 44u : (cpufreq_k56_power != 0u ? 56u : 64u),
				    cpufreq_k56_power == 0u && cpufreq_k61_lit_eco == 0u, false, false);
			} else if ((cpufreq_k61_lit_eco != 0u || cpufreq_k56_power != 0u) && !clpc_is_game) {
				uint32_t c0_p = (os_atomic_load(&cpufreq_c0_last_busy, relaxed) >= 35u) ? 42u : 0u;
				epss_fast_boost(cpufreq_k61_lit_eco != 0u ? 82u : 84u, c0_p,
				    cpufreq_k61_lit_eco != 0u ? 64u : 76u, true, true, false);
			} else {
				uint32_t c0_p = (os_atomic_load(&cpufreq_c0_last_busy, relaxed) >= 35u)
				                ? ((temp_mc >= 74000) ? 48u : 52u)
				                : 0u;
				epss_fast_boost(98u, c0_p, 88u, true, true, false);
			}
		}
		if (wake_gpu_dl && k61_allow_gpu) {
			if (hakios_gpu_deadline_boost != NULL) {
				hakios_gpu_deadline_boost(gpu_wait_us);
			} else if (hakios_gpu_anim_boost != NULL) {
				hakios_gpu_anim_boost();
			}
		}
	} else if (frame_dt_us <= 8800u && gpu_wait_us < 2800u && !late_swap) {
		uint32_t s = os_atomic_load(&cpufreq_deadline_good_streak, relaxed) + 1u;
		if (s >= 8u) {
			os_atomic_store(&cpufreq_deadline_good_streak, 8u, relaxed);
			if (os_atomic_load(&cpufreq_deadline_boost_until, relaxed) != 0) {
				os_atomic_store(&cpufreq_deadline_boost_until, 0ULL, relaxed);
			}
			if (os_atomic_load(&cpufreq_deadline_ddr_until, relaxed) != 0) {
				os_atomic_store(&cpufreq_deadline_ddr_until, 0ULL, relaxed);
			}
		} else {
			os_atomic_store(&cpufreq_deadline_good_streak, s, relaxed);
		}
	}
}

static bool
detect_fuxi_soc(void)
{
	uint32_t low_pa = 0, smem = 0;

	if (PE_parse_boot_argn("fuxi_low_pa", &low_pa, sizeof(low_pa)) && low_pa != 0) {
		return true;
	}
	if (PE_parse_boot_argn("soc_smem", &smem, sizeof(smem)) && smem == 0x81d00000u) {
		return true;
	}
	return false;
}

/* How fast a simple loop runs, in thousands of iterations per millisecond. */
static uint32_t
loop_speed(void)
{
	volatile uint64_t sink = 0;
	uint64_t start = mach_absolute_time(), nanos;

	for (uint32_t i = 0; i < 2000000; i++) {
		sink += i;
	}
	absolutetime_to_nanoseconds(mach_absolute_time() - start, &nanos);
	return nanos ? (uint32_t)(2000000ULL * 1000 / nanos) : 0;
}

/* The group of the core with that number in its MPIDR (the device tree's "reg": the number is the second field). */
static uint32_t
domain_of(uint32_t phys_id)
{
	uint32_t core = (phys_id >> 8) & 0xff;

	if (is_fuxi_soc) {
		return core < 3 ? 0 : core < 7 ? 1 : 2;
	}
	return core < 4 ? 0 : core < 7 ? 1 : 2;
}

static void
raise_domain(uint32_t domain, uint32_t cores)
{
	uint32_t top = 0, top_khz = 0, was;
	vm_offset_t base;
	vm_offset_t epss_phys = is_fuxi_soc ? EPSS_PHYS_SM8550 : EPSS_PHYS_SC7280;

	base = ml_io_map(epss_phys + domain * EPSS_DOMAIN_SIZE, EPSS_DOMAIN_SIZE);
	epss_base[domain] = base;
	epss_domain_cores[domain] = cores;
	for (uint32_t row = 0; row < EPSS_TABLE_ROWS; row++) {
		uint32_t entry = *(volatile uint32_t *)(base + EPSS_FREQ_TABLE + 4 * row);
		uint32_t khz = (entry >> 30) ? XO_KHZ * (entry & 0xff) : ALTERNATE_KHZ;

		if (row > 0 && khz <= top_khz) {
			break;                  /* the table ends by repeating its last row */
		}
		epss_khz[domain][row] = khz;
		top = row;
		top_khz = khz;
	}
	epss_max_row[domain] = top;
	/* fuxi 开机回归高能效甜点（大核 78% ~2.19GHz / Prime X3 72% ~2.34GHz，彻底杜绝开机预烤 78°C 透支热容） */
	uint32_t boot_row = top;
	if (is_fuxi_soc && top > 0) {
		if (domain == 1) {
			boot_row = (top * 78u) / 100u;
		} else if (domain == 2) {
			boot_row = (top * 72u) / 100u;
		}
	}
	was = *(volatile uint32_t *)(base + EPSS_PERF_STATE);
	*(volatile uint32_t *)(base + EPSS_PERF_STATE) = boot_row;
	epss_cur_row[domain] = boot_row;
	if (domain == 1) {
		cpufreq_cur_mhz_sysctl = (int)(epss_khz[domain][boot_row] / 1000u);
	}
	tell("cpufreq: group %u (%u of our cores): row %u -> %u/%u of the frequency table, %u..%u MHz (boot %u MHz)\n",
	    domain, cores, was, boot_row, top, epss_khz[domain][0] / 1000, top_khz / 1000,
	    epss_khz[domain][boot_row] / 1000);
}

/*
 * Boot-arg membench=1: how fast this processor reads, writes and copies memory, in MB a second
 * (32 MB at a time, far more than any cache): what the memory's clock allows a processor, which
 * nobody here asks to be raised.
 */
static void
memory_bench(void)
{
	const vm_size_t size = 32u << 20;
	vm_offset_t a = 0, b = 0;
	uint64_t began, ns[3] = { 0, 0, 0 };
	volatile uint64_t sum = 0;

	if (kmem_alloc(kernel_map, &a, size, KMA_KOBJECT | KMA_DATA, VM_KERN_MEMORY_DIAG) != KERN_SUCCESS ||
	    kmem_alloc(kernel_map, &b, size, KMA_KOBJECT | KMA_DATA, VM_KERN_MEMORY_DIAG) != KERN_SUCCESS) {
		printf("membench: no memory\n");
		return;
	}
	memset((void *)a, 1, size);
	memset((void *)b, 2, size);
	for (int round = 0; round < 4; round++) {
		uint64_t t;

		began = mach_absolute_time();
		memset((void *)a, round, size);
		absolutetime_to_nanoseconds(mach_absolute_time() - began, &t);
		ns[0] += t;
		began = mach_absolute_time();
		for (const uint64_t *p = (const uint64_t *)b, *end = (const uint64_t *)(b + size); p < end; p += 8) {
			sum += p[0] + p[1] + p[2] + p[3] + p[4] + p[5] + p[6] + p[7];
		}
		absolutetime_to_nanoseconds(mach_absolute_time() - began, &t);
		ns[1] += t;
		began = mach_absolute_time();
		memcpy((void *)b, (const void *)a, size);
		absolutetime_to_nanoseconds(mach_absolute_time() - began, &t);
		ns[2] += t;
	}
	tell("membench: on core %llu: writing %llu MB/s, reading %llu MB/s, copying %llu MB/s\n",
	    (__builtin_arm_rsr64("MPIDR_EL1") >> 8) & 0xff, 4ull * (size >> 20) * 1000000000ull / ns[0],
	    4ull * (size >> 20) * 1000000000ull / ns[1], 4ull * (size >> 20) * 1000000000ull / ns[2]);
	kmem_free(kernel_map, a, size);
	kmem_free(kernel_map, b, size);
}

/*
 * Boot-arg membench=2: the same on every core of ours at once (a thread each, started together, 16 MB
 * at a time), 2 s after this starts, so that all the cores are up: the sum of what they get is what
 * the memory gives at the clock it has been left at.
 */
#define BENCH_THREADS   8
static struct {
	volatile uint32_t ready, go, done;
	uint64_t ns[BENCH_THREADS][3];
	uint32_t core[BENCH_THREADS];
} bench;

static void
bench_thread(void *arg, wait_result_t wr __unused)
{
	const vm_size_t size = 16u << 20;
	uintptr_t index = (uintptr_t)arg;
	vm_offset_t a = 0, b = 0;
	volatile uint64_t sum = 0;

	if (kmem_alloc(kernel_map, &a, size, KMA_KOBJECT | KMA_DATA, VM_KERN_MEMORY_DIAG) != KERN_SUCCESS ||
	    kmem_alloc(kernel_map, &b, size, KMA_KOBJECT | KMA_DATA, VM_KERN_MEMORY_DIAG) != KERN_SUCCESS) {
		os_atomic_inc(&bench.ready, relaxed);
		os_atomic_inc(&bench.done, relaxed);
		return;
	}
	memset((void *)a, 1, size);
	memset((void *)b, 2, size);
	os_atomic_inc(&bench.ready, relaxed);
	while (!os_atomic_load(&bench.go, acquire)) {
	}
	bench.core[index] = (uint32_t)(__builtin_arm_rsr64("MPIDR_EL1") >> 8) & 0xff;
	for (int round = 0; round < 4; round++) {
		uint64_t began, t;

		began = mach_absolute_time();
		memset((void *)a, round, size);
		absolutetime_to_nanoseconds(mach_absolute_time() - began, &t);
		bench.ns[index][0] += t;
		began = mach_absolute_time();
		for (const uint64_t *p = (const uint64_t *)b, *end = (const uint64_t *)(b + size); p < end; p += 8) {
			sum += p[0] + p[1] + p[2] + p[3] + p[4] + p[5] + p[6] + p[7];
		}
		absolutetime_to_nanoseconds(mach_absolute_time() - began, &t);
		bench.ns[index][1] += t;
		began = mach_absolute_time();
		memcpy((void *)b, (const void *)a, size);
		absolutetime_to_nanoseconds(mach_absolute_time() - began, &t);
		bench.ns[index][2] += t;
	}
	os_atomic_inc(&bench.done, release);
	kmem_free(kernel_map, a, size);
	kmem_free(kernel_map, b, size);
}

static void
bench_all(void *arg __unused, wait_result_t wr __unused)
{
	const uint32_t threads = MIN(ml_get_topology_info()->num_cpus, BENCH_THREADS);
	const uint64_t mb = 4 * 16;                     /* per thread and test */
	uint64_t total[3] = { 0, 0, 0 };

	delay_for_interval(2000, NSEC_PER_MSEC);
	for (uintptr_t i = 0; i < threads; i++) {
		thread_t thread;

		if (kernel_thread_start(bench_thread, (void *)i, &thread) == KERN_SUCCESS) {
			thread_deallocate(thread);
		} else {
			os_atomic_inc(&bench.ready, relaxed);
			os_atomic_inc(&bench.done, relaxed);
		}
	}
	while (os_atomic_load(&bench.ready, relaxed) < threads) {
		delay_for_interval(1, NSEC_PER_MSEC);
	}
	os_atomic_store(&bench.go, 1, release);
	while (os_atomic_load(&bench.done, acquire) < threads) {
		delay_for_interval(1, NSEC_PER_MSEC);
	}
	for (uint32_t i = 0; i < threads; i++) {
		tell("membench: all at once: core %u: writing %llu MB/s, reading %llu MB/s, copying %llu MB/s\n", bench.core[i],
		    bench.ns[i][0] ? mb * 1000000000ull / bench.ns[i][0] : 0, bench.ns[i][1] ? mb * 1000000000ull / bench.ns[i][1] : 0,
		    bench.ns[i][2] ? mb * 1000000000ull / bench.ns[i][2] : 0);
		for (int k = 0; k < 3; k++) {
			total[k] += bench.ns[i][k] ? mb * 1000000000ull / bench.ns[i][k] : 0;
		}
	}
	tell("membench: all %u at once, together: writing %llu MB/s, reading %llu MB/s, copying %llu MB/s\n", threads, total[0],
	    total[1], total[2]);
}

/*
 * Boot-arg cpuload=MS: every MS milliseconds, how busy each of our cores was meanwhile, in
 * percent, to the loader's log (tools/frames.py shows it per gesture):
 *   tl: u at US 7:NN 6:NN ... 1:NN      the core's number (as in its MPIDR), then its share
 * of the time it was not idle (interrupts included).
 */
static uint32_t load_every_ms;

static void
load_thread(void *arg __unused, wait_result_t wr __unused)
{
	const ml_topology_info_t *topology = ml_get_topology_info();
	uint64_t idle_before[MAX_CPUS] = { 0 }, then = mach_absolute_time();

	for (;;) {
		char line[192];
		int at;
		uint64_t now, us;

		delay_for_interval(load_every_ms, NSEC_PER_MSEC);
		now = mach_absolute_time();
		absolutetime_to_nanoseconds(now, &us);
		at = snprintf(line, sizeof(line), "tl: u at %llu", us / 1000);
		for (unsigned int i = 0; i < topology->num_cpus && i < MAX_CPUS; i++) {
			uint64_t idle = 0, busy;

			if (!ml_cpu_idle_time((int)i, &idle)) {
				continue;
			}
			busy = (now - then) > (idle - idle_before[i]) ? (now - then) - (idle - idle_before[i]) : 0;
			idle_before[i] = idle;
			if (at < (int)sizeof(line) - 12) {
				at += snprintf(line + at, sizeof(line) - at, " %u:%llu", (topology->cpus[i].phys_id >> 8) & 0xff,
				    100 * busy / (now - then));
			}
		}
		then = now;
		hakios_tl("%s\n", line);
	}
}

static void
load_start(void)
{
	thread_t thread;

	if (!PE_parse_boot_argn("cpuload", &load_every_ms, sizeof(load_every_ms)) || load_every_ms == 0) {
		return;
	}
	if (kernel_thread_start(load_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}

/*
 * Boot-arg ddr=1: the memory's bus clock managers ("BCM") in the command database the boot loader
 * left, with what is needed to vote for bandwidth on them -- only read. (membench=2 says the cores
 * together get no more from memory than one alone: 12 GB/s; nobody here votes for more.)
 */
#define CMD_DB_PHYS_SC7280      0x80860000UL
#define CMD_DB_PHYS_SM8550      0x81c60000UL
#define CMD_DB_SIZE             0x20000UL
#define CMD_DB_BCM              5               /* the kind of resource in a slave's id: bus clock managers */

struct cmd_db_slave {
	uint16_t id, header_offset, data_offset, count, version, reserved[3];
};
struct cmd_db_header {
	uint32_t version;
	uint8_t magic[4];
	struct cmd_db_slave slave[8];
	uint32_t checksum, reserved;
	uint8_t data[];
};
struct cmd_db_entry {
	char id[8];
	uint32_t priority[2];
	uint32_t address;
	uint16_t length, offset;
};
struct cmd_db_bcm {                             /* a BCM's auxiliary data (Linux: struct bcm_db) */
	uint32_t unit;
	uint16_t width;
	uint8_t vcd, reserved;
};

/* (the same condition as the cores' clocks: the addresses are this phone's) */
static bool
cpufreq_wanted(void)
{
	uint32_t on = is_fuxi_soc ? 1u : 0u;

	(void)PE_parse_boot_argn("cpufreq", &on, sizeof(on));
	return on != 0;
}

static vm_offset_t
cmd_db_phys_addr(void)
{
	return is_fuxi_soc ? CMD_DB_PHYS_SM8550 : CMD_DB_PHYS_SC7280;
}

static void
ddr_look(void)
{
	/* (memory, not registers: mapped so that reads of any size and alignment are allowed) */
	const struct cmd_db_header *db = (const struct cmd_db_header *)ml_io_map_wcomb(cmd_db_phys_addr(), CMD_DB_SIZE);

	if (db->magic[0] != 0xdb || db->magic[1] != 0x30 || db->magic[2] != 0x03 || db->magic[3] != 0x0c) {
		tell("ddr: no command database\n");
		return;
	}
	for (unsigned s = 0; s < 8; s++) {
		const struct cmd_db_slave *slave = &db->slave[s];
		const struct cmd_db_entry *entry = (const struct cmd_db_entry *)(db->data + slave->header_offset);

		if (slave->id != CMD_DB_BCM || slave->header_offset >= CMD_DB_SIZE - 0x1000 || slave->count > 512) {
			continue;
		}
		for (unsigned i = 0; i < slave->count; i++) {
			struct cmd_db_bcm aux = { 0 };
			char name[9] = { 0 };

			memcpy(name, entry[i].id, 8);
			/* (the data starts after the header, so the header counts: this keeps the read inside the mapped database) */
			if (entry[i].length >= sizeof(aux) &&
			    sizeof(*db) + slave->data_offset + entry[i].offset + sizeof(aux) <= CMD_DB_SIZE) {
				memcpy(&aux, db->data + slave->data_offset + entry[i].offset, sizeof(aux));
			}
			tell("ddr: BCM %-8s at %#x: unit %u, width %u, vcd %u (aux %u bytes)\n", name, entry[i].address, aux.unit,
			    aux.width, aux.vcd, entry[i].length);
		}
	}
}

/*
 * ... and what the boot loader's firmware left in the application processor's RPMh command slots
 * ("DRV 2"; Linux: rpmh-rsc.c): 2 active, 3 sleep, 3 wake slot sets and a control one, of 16 commands
 * each (sc7280's qcom,tcs-config): every command with an address, and which of them go to the BCMs
 * above -- the bandwidth it asked for, and that is in force whenever the processors are awake.
 */
#define RSC_PHYS_SC7280         0x18220000UL
#define RSC_PHYS_SM8550         0x17a20000UL
#define RSC_SIZE                0x10000UL
#define RSC_TCS(n, reg)         (0xd00 + 0x2a0 * (n) + (reg))
#define RSC_TCS_COUNT           9
#define RSC_CMDS                16

struct ddr_rsc_layout {
	uint32_t cmd_stride;
	uint32_t wait_for_done, control, status, cmd_enable;
	uint32_t cmd_base;
};

static struct ddr_rsc_layout
ddr_rsc_layout_for(uint32_t drv_id)
{
	/* SM8550 APPS RSC v3 (major >= 3) 偏移与步长，与 hakios.adsp.c / hakios.mpss.c 完全一致 */
	if (((drv_id >> 16) & 0xffu) >= 3u) {
		return (struct ddr_rsc_layout){
			.cmd_stride = 24,
			.wait_for_done = 0x20,
			.control = 0x24,
			.status = 0x28,
			.cmd_enable = 0x2c,
			.cmd_base = 0x34,
		};
	}
	return (struct ddr_rsc_layout){
		.cmd_stride = 20,
		.wait_for_done = 0x10,
		.control = 0x14,
		.status = 0x18,
		.cmd_enable = 0x1c,
		.cmd_base = 0x30,
	};
}

static vm_offset_t
rsc_phys_addr(void)
{
	return is_fuxi_soc ? RSC_PHYS_SM8550 : RSC_PHYS_SC7280;
}

static void
ddr_slots(void)
{
	vm_offset_t rsc = ml_io_map(rsc_phys_addr(), RSC_SIZE);
	struct ddr_rsc_layout lay = ddr_rsc_layout_for(*(volatile uint32_t *)rsc);

	for (unsigned t = 0; t < RSC_TCS_COUNT; t++) {
		uint32_t enabled = *(volatile uint32_t *)(rsc + RSC_TCS(t, lay.cmd_enable));

		for (unsigned c = 0; c < RSC_CMDS; c++) {
			uint32_t off = lay.cmd_base + lay.cmd_stride * c;
			uint32_t msgid = *(volatile uint32_t *)(rsc + RSC_TCS(t, off + 0));
			uint32_t address = *(volatile uint32_t *)(rsc + RSC_TCS(t, off + 4));
			uint32_t data = *(volatile uint32_t *)(rsc + RSC_TCS(t, off + 8));

			if (address == 0 && data == 0) {
				continue;
			}
			tell("ddr: slot set %u (%s) command %u%s: message %#x, address %#x, data %#x%s\n", t,
			    t < 2 ? "active" : t < 5 ? "sleep" : t < 8 ? "wake" : "control", c, enabled & (1u << c) ? " (on)" : "",
			    msgid, address, data, (address >> 16 & 0xf) == CMD_DB_BCM ? " <- a BCM" : "");
		}
	}
}

#define BCM_COMMIT              (1u << 30)
#define BCM_VALID               (1u << 29)
#define BCM_VOTE(x, y)          (BCM_COMMIT | BCM_VALID | ((uint32_t)(x) & 0x3fff) << 14 | ((uint32_t)(y) & 0x3fff))
#define TCS_REG(reg)            (ddr_rsc + 0xd00 + (reg))       /* command slot set 0, an "active" one */
#define BCM_ACV_APPS            8
#define DDR_REST                1024            /* the vote left for the loader (ddr_rest=N); see hakios_ddr_quiesce() */

static vm_offset_t ddr_rsc;
static const struct cmd_db_header *ddr_cmd_db;
static uint32_t ddr_mc0, ddr_sh0, ddr_acv;
static bool ddr_voted;

static const struct cmd_db_header *
get_cmd_db(void)
{
	if (ddr_cmd_db == NULL) {
		ddr_cmd_db = (const struct cmd_db_header *)ml_io_map_wcomb(cmd_db_phys_addr(), CMD_DB_SIZE);
	}
	return ddr_cmd_db;
}

static uint32_t
cmd_db_address(const char *name)
{
	const struct cmd_db_header *db = get_cmd_db();
	char id[8] = { 0 };

	if (db->magic[0] != 0xdb || db->magic[1] != 0x30 || db->magic[2] != 0x03 || db->magic[3] != 0x0c) {
		return 0;
	}
	strlcpy(id, name, sizeof(id));
	for (unsigned s = 0; s < 8; s++) {
		const struct cmd_db_slave *slave = &db->slave[s];
		const struct cmd_db_entry *entry = (const struct cmd_db_entry *)(db->data + slave->header_offset);

		if (slave->id != CMD_DB_BCM || slave->header_offset >= CMD_DB_SIZE - 0x1000 || slave->count > 512) {
			continue;
		}
		for (unsigned i = 0; i < slave->count; i++) {
			if (memcmp(entry[i].id, id, sizeof(id)) == 0) {
				return entry[i].address;
			}
		}
	}
	return 0;
}

/* 通过 APPS RSC TCS 0 同步写入 1~4 条 RPMh 命令；兼容 RSC v2 (sc7280) 与 RSC v3 (SM8550) */
static bool
ddr_rpmh_write(const uint32_t *address, const uint32_t *data, unsigned count)
{
	bool locked = false;
	if (count == 0 || count > 4) {
		return false;
	}
	if (ml_get_interrupts_enabled()) {
		lck_mtx_lock(&hakios_rsc_lock);
		locked = true;
	}
	uint32_t drv_id = *(volatile uint32_t *)ddr_rsc;
	struct ddr_rsc_layout lay = ddr_rsc_layout_for(drv_id);
	uint32_t irq_enable = *(volatile uint32_t *)TCS_REG(0x00);
	bool done = false;

	for (int i = 0; *(volatile uint32_t *)TCS_REG(lay.status) == 0; i++) {
		if (i > 2000) {
			tell("ddr: RPMh: the command slots stay busy (drv_id=%#x)\n", drv_id);
			if (locked) {
				lck_mtx_unlock(&hakios_rsc_lock);
			}
			return false;
		}
		delay_for_interval(100, NSEC_PER_USEC);
	}
	*(volatile uint32_t *)TCS_REG(lay.control) &= ~(1u << 24);
	*(volatile uint32_t *)TCS_REG(lay.control) &= ~(1u << 16);
	*(volatile uint32_t *)TCS_REG(0x08) = 1;
	for (unsigned i = 0; i < count; i++) {
		uint32_t off = lay.cmd_base + lay.cmd_stride * i;
		*(volatile uint32_t *)TCS_REG(off + 0) = 0x10008 | 0x100;        /* a 4-byte write, with a response */
		*(volatile uint32_t *)TCS_REG(off + 4) = address[i];
		*(volatile uint32_t *)TCS_REG(off + 8) = data[i];
	}
	*(volatile uint32_t *)TCS_REG(lay.wait_for_done) = (1u << count) - 1;
	*(volatile uint32_t *)TCS_REG(lay.cmd_enable) = (1u << count) - 1;
	*(volatile uint32_t *)TCS_REG(0x00) = irq_enable | 1;
	__builtin_arm_dsb(0xf);
	*(volatile uint32_t *)TCS_REG(lay.control) = 1u << 16;
	*(volatile uint32_t *)TCS_REG(lay.control) = (1u << 16) | (1u << 24);
	for (int i = 0; i < 2000 && !done; i++) {
		done = ((*(volatile uint32_t *)TCS_REG(0x04) & 1u) != 0) ||
		    ((*(volatile uint32_t *)TCS_REG(lay.status) & 1u) != 0);
		if (!done) {
			delay_for_interval(100, NSEC_PER_USEC);
		}
	}
	*(volatile uint32_t *)TCS_REG(lay.control) &= ~(1u << 24);
	*(volatile uint32_t *)TCS_REG(lay.control) &= ~(1u << 16);
	*(volatile uint32_t *)TCS_REG(lay.cmd_enable) = 0;
	*(volatile uint32_t *)TCS_REG(lay.wait_for_done) = 0;
	*(volatile uint32_t *)TCS_REG(0x08) = 1;
	*(volatile uint32_t *)TCS_REG(0x00) = irq_enable;
	if (locked) {
		lck_mtx_unlock(&hakios_rsc_lock);
	}
	if (!done) {
		tell("ddr: RPMh: no answer to the vote (drv_id=%#x)\n", drv_id);
	}
	return done;
}

static LCK_GRP_DECLARE(k57_rpmh_lck_grp, "hakios.k57_rpmh");
static LCK_MTX_DECLARE(k57_rpmh_lock, &k57_rpmh_lck_grp);

#define CMD_DB_ARC 3u

static bool
k57_cmd_db_find_arc(const char *name, uint32_t want_dark, uint32_t want_wake,
    uint32_t *addr_out, uint32_t *dark_idx_out, uint32_t *wake_idx_out)
{
	const struct cmd_db_header *db = get_cmd_db();
	char id[8];
	if (db == NULL || db->magic[0] != 0xdb || db->magic[1] != 0x30 ||
	    db->magic[2] != 0x03 || db->magic[3] != 0x0c) {
		return false;
	}
	if (cpufreq_k63_rpmh_en != 0u) {
		hakios_k63_cmd_db_pack_id8(name, id);
	} else {
		bzero(id, sizeof(id));
		strlcpy(id, name, sizeof(id));
	}
	for (unsigned s = 0; s < 8; s++) {
		const struct cmd_db_slave *slave = &db->slave[s];
		if (slave->id != CMD_DB_ARC || slave->header_offset >= CMD_DB_SIZE - 0x1000 || slave->count > 512) {
			continue;
		}
		const struct cmd_db_entry *entry = (const struct cmd_db_entry *)(db->data + slave->header_offset);
		for (unsigned i = 0; i < slave->count; i++) {
			if (memcmp(entry[i].id, id, sizeof(id)) != 0 || entry[i].address == 0) {
				continue;
			}
			uint16_t levels[16] = { 0 };
			uint32_t nlevels = 0;
			size_t at = (size_t)slave->data_offset + (size_t)entry[i].offset;
			if (sizeof(*db) + at + entry[i].length <= CMD_DB_SIZE) {
				for (uint32_t l = 0; l + 1 < entry[i].length && nlevels < 16u; l += 2u) {
					uint16_t lv = (uint16_t)db->data[at + l] | ((uint16_t)db->data[at + l + 1u] << 8);
					if (nlevels > 0u && lv == 0u) {
						break;
					}
					levels[nlevels++] = lv;
				}
			}
			if (nlevels < 2u) {
				return false;
			}
			*addr_out = entry[i].address;
			*dark_idx_out = hakios_k57_cmd_db_pick_arc_index(levels, nlevels, want_dark);
			*wake_idx_out = hakios_k57_cmd_db_pick_arc_index(levels, nlevels, want_wake);
			return (*dark_idx_out > 0u && *wake_idx_out >= *dark_idx_out);
		}
	}
	return false;
}

static void
k57_rpmh_init_rails(void)
{
	if (!is_fuxi_soc || ddr_rsc == 0 || k57_rpmh_rails_ready) {
		return;
	}
	const uint32_t k61_mxc_wk = hakios_k61_mxc_wake_level(cpufreq_k61_mxc_nom != 0u);
	const struct { const char *name; uint32_t wake_lvl; } spec[4] = {
		{ "cx.lvl",   HAKIOS_K57_CX_WAKE_LVL },
		{ "mx.lvl",   HAKIOS_K57_MX_WAKE_LVL },
		{ "mmcx.lvl", HAKIOS_K57_MMCX_WAKE_LVL },
		{ "mxc.lvl",  k61_mxc_wk },
	};
	uint32_t n = 0;
	for (unsigned i = 0; i < 4; i++) {
		if (hakios_k64_rail_should_skip_dark(cpufreq_k64_mmcx_safe != 0u,
		    cpufreq_k63_mmcx_en != 0u, cpufreq_k64_explicit_mmcx, i)) {
			continue;
		}
		uint32_t addr = 0, didx_ns = 0, didx_sl = 0, widx = 0, widx2 = 0;
		uint32_t dl_ns = hakios_k57_rpmh_rail_dark_level_ex(cpufreq_k57_low_rail_en != 0u, false, i, cpufreq_k57_cx_lvl, cpufreq_k57_mmcx_lvl);
		uint32_t dl_sl = hakios_k57_rpmh_rail_dark_level_ex(cpufreq_k57_low_rail_en != 0u, true, i, cpufreq_k57_cx_lvl, cpufreq_k57_mmcx_lvl);
		if (k57_cmd_db_find_arc(spec[i].name, dl_ns, spec[i].wake_lvl, &addr, &didx_ns, &widx) &&
		    k57_cmd_db_find_arc(spec[i].name, dl_sl, spec[i].wake_lvl, &addr, &didx_sl, &widx2)) {
			k57_rail_addrs[n] = addr;
			k57_rail_dark_nosleep_idx[n] = didx_ns;
			k57_rail_dark_sleep_idx[n] = didx_sl;
			k57_rail_wake_idx[n] = widx;
			k57_rail_mask |= (1u << i);
			n++;
		}
	}
	k57_rail_count = n;
	k57_rpmh_rails_ready = (n > 0u);
}

void HAKIOS_K57_NOFP
hakios_rpmh_standby_ensure_awake(void)
{
	const bool ddr_sync = (cpufreq_k64_ddr_sync != 0u);
	const uint32_t mm_floor = hakios_k64_ensure_awake_mm_floor(ddr_sync);
	const uint32_t k64_mm_wake_vals[4] = {
		BCM_VOTE(mm_floor, mm_floor), BCM_VOTE(mm_floor, mm_floor),
		BCM_VOTE(mm_floor, mm_floor), BCM_VOTE(mm_floor, mm_floor),
	};
	const uint32_t k64_ddr_addrs[3] = { ddr_mc0, ddr_sh0, ddr_acv };
	const uint32_t k64_ddr_vals[3] = {
		BCM_VOTE(HAKIOS_K64_WAKE_DDR_FLOOR, HAKIOS_K64_WAKE_DDR_FLOOR),
		BCM_VOTE(HAKIOS_K64_WAKE_DDR_FLOOR, HAKIOS_K64_WAKE_DDR_FLOOR),
		BCM_VOTE(0, BCM_ACV_APPS),
	};
	if (!k57_rpmh_rails_ready || ddr_rsc == 0) {
		os_atomic_store(&k57_rpmh_in_standby, 0u, release);
		return;
	}
	/* Strictly serialize under k57_rpmh_lock BEFORE DISPCC/DSI0/DPU resume */
	if (ml_get_interrupts_enabled()) {
		bool any_lifted = false;
		lck_mtx_lock(&k57_rpmh_lock);
		if (os_atomic_load(&k57_rpmh_in_standby, acquire) != 0u) {
			(void)ddr_rpmh_write(k57_rail_addrs, k57_rail_wake_idx, k57_rail_count);
			os_atomic_store(&k57_rpmh_in_standby, 0u, release);
			k57_rpmh_wakes++;
			any_lifted = true;
		}
		/* R959-K64B: Synchronously restore MC0/SH0=0x0800 + ACV=1 BEFORE DPU scans first frame */
		if (ddr_voted && ddr_mc0 != 0u && ddr_sh0 != 0u && ddr_acv != 0u &&
		    hakios_k64_ensure_awake_needs_ddr_lift(ddr_sync,
		        os_atomic_load(&ddr_cur_vote, acquire), ddr_k57_acv_cur)) {
			if (ddr_rpmh_write(k64_ddr_addrs, k64_ddr_vals, 3u)) {
				os_atomic_store(&ddr_cur_vote, HAKIOS_K64_WAKE_DDR_FLOOR, release);
				cpufreq_ddr_vote_sysctl = (int)HAKIOS_K64_WAKE_DDR_FLOOR;
				ddr_k57_acv_cur = true;
				os_atomic_inc(&cpufreq_k64_wake_ddr_lifts, relaxed);
				any_lifted = true;
			}
		}
		/* Synchronously restore MM0/MM1 + SN0/CN0 to 0x0800 BEFORE DISPCC/DSI0/Camera/VDEC touch MMNOC */
		if (ddr_voted && ddr_extra_count > 0 && ddr_extra_count <= 4u &&
		    hakios_k64_ensure_awake_needs_mm_lift(ddr_sync,
		        os_atomic_load(&ddr_k57_mm_cur_vote, acquire))) {
			if (ddr_rpmh_write(ddr_extra_addrs, k64_mm_wake_vals, ddr_extra_count)) {
				os_atomic_store(&ddr_k57_mm_cur_vote, mm_floor, release);
				any_lifted = true;
			}
		}
		lck_mtx_unlock(&k57_rpmh_lock);
		/* R959-K64A: Deterministic 500us PMIC rail + DDR/MMNOC settle before DSI0/DISPCC un-gate */
		const uint32_t settle_us = hakios_k64_wake_settle_us(cpufreq_k64_mmcx_safe != 0u, any_lifted);
		if (settle_us != 0u) {
			delay_for_interval(settle_us, NSEC_PER_USEC);
		}
		if (any_lifted && os_atomic_load(&cpufreq_gov_active, acquire)) {
			thread_wakeup((event_t)&cpufreq_gov_wake);
		}
		if (hakios_mpss_k57_ipa_ensure_awake != NULL) {
			hakios_mpss_k57_ipa_ensure_awake();
		}
		if (hakios_gpu_k57_on_panel_wake != NULL) {
			hakios_gpu_k57_on_panel_wake();
		}
	} else {
		if (os_atomic_load(&k57_rpmh_in_standby, acquire) != 0u) {
			(void)ddr_rpmh_write(k57_rail_addrs, k57_rail_wake_idx, k57_rail_count);
			os_atomic_store(&k57_rpmh_in_standby, 0u, release);
		}
		if (ddr_voted && ddr_mc0 != 0u && ddr_sh0 != 0u && ddr_acv != 0u &&
		    hakios_k64_ensure_awake_needs_ddr_lift(ddr_sync,
		        os_atomic_load(&ddr_cur_vote, acquire), ddr_k57_acv_cur)) {
			if (ddr_rpmh_write(k64_ddr_addrs, k64_ddr_vals, 3u)) {
				os_atomic_store(&ddr_cur_vote, HAKIOS_K64_WAKE_DDR_FLOOR, release);
				ddr_k57_acv_cur = true;
			}
		}
		if (ddr_voted && ddr_extra_count > 0 && ddr_extra_count <= 4u &&
		    hakios_k64_ensure_awake_needs_mm_lift(ddr_sync,
		        os_atomic_load(&ddr_k57_mm_cur_vote, acquire))) {
			if (ddr_rpmh_write(ddr_extra_addrs, k64_mm_wake_vals, ddr_extra_count)) {
				os_atomic_store(&ddr_k57_mm_cur_vote, mm_floor, release);
			}
		}
	}
}

void HAKIOS_K57_NOFP
hakios_rpmh_k57_lift_cx_nom(void)
{
	if (!k57_rpmh_rails_ready || ddr_rsc == 0 || !ml_get_interrupts_enabled()) {
		return;
	}
	lck_mtx_lock(&k57_rpmh_lock);
	if (os_atomic_load(&k57_rpmh_in_standby, acquire) != 0u) {
		(void)ddr_rpmh_write(k57_rail_addrs, k57_rail_wake_idx, k57_rail_count);
		os_atomic_store(&k57_rpmh_in_standby, 0u, release);
	}
	lck_mtx_unlock(&k57_rpmh_lock);
}

static void
k57_rpmh_try_enter_standby(bool vdec_idle, bool cam_idle, bool panel_sleeping)
{
	if (!k57_rpmh_rails_ready || ddr_rsc == 0 || cpufreq_k57_rpmh_en == 0u) {
		return;
	}
	uint32_t want_tier = panel_sleeping ? 2u : 1u;
	if (os_atomic_load(&k57_rpmh_in_standby, acquire) == want_tier) {
		return;
	}
	lck_mtx_lock(&k57_rpmh_lock);
	bool still_dark = (hakios_fb_panel_is_dark != NULL) && (hakios_fb_panel_is_dark() != 0);
	bool still_sleep = (hakios_fuxi_panel_is_sleeping != NULL) && (hakios_fuxi_panel_is_sleeping() != 0);
	uint32_t eff_tier = still_sleep ? 2u : 1u;
	if (still_dark && vdec_idle && cam_idle && os_atomic_load(&k57_rpmh_in_standby, acquire) != eff_tier) {
		const uint32_t *target_idx = (eff_tier == 2u) ? k57_rail_dark_sleep_idx : k57_rail_dark_nosleep_idx;
		if (ddr_rpmh_write(k57_rail_addrs, target_idx, k57_rail_count)) {
			os_atomic_store(&k57_rpmh_in_standby, eff_tier, release);
			k57_rpmh_enters++;
			/* Race guard: if panel woke or exited SLPIN during TCS write, restore synchronously under lock */
			if (hakios_fb_panel_is_dark == NULL || hakios_fb_panel_is_dark() == 0 ||
			    (eff_tier == 2u && (hakios_fuxi_panel_is_sleeping == NULL || hakios_fuxi_panel_is_sleeping() == 0))) {
				(void)ddr_rpmh_write(k57_rail_addrs, k57_rail_wake_idx, k57_rail_count);
				os_atomic_store(&k57_rpmh_in_standby, 0u, release);
				k57_rpmh_wakes++;
			}
		}
	}
	lck_mtx_unlock(&k57_rpmh_lock);
}

static bool
ddr_vote_ex(uint32_t vote, bool panel_dark)
{
	bool want_acv = hakios_k57_rpmh_ddr_acv_enable_ex(cpufreq_k57_rpmh_en != 0u, panel_dark, vote);
	uint32_t acv_word = want_acv ? BCM_VOTE(0, BCM_ACV_APPS) : BCM_COMMIT;
	uint32_t address[3] = { ddr_mc0, ddr_sh0, ddr_acv };
	uint32_t data[3] = { BCM_VOTE(vote, vote), BCM_VOTE(vote, vote), acv_word };

	bool ok = ddr_rpmh_write(address, data, 3);
	if (ok) {
		ddr_k57_acv_cur = want_acv;
	}
	return ok;
}

static bool
ddr_vote(uint32_t vote)
{
	return ddr_vote_ex(vote, false);
}

static uint32_t ddr_extra_addrs[4];
static unsigned ddr_extra_count;

/* 每分钟零开销 Top-5 耗 CPU 进程采样（proc_iterate 回调内仅做纯内存读取，严禁锁/分配/打印） */
#define CPUFREQ_TOP_MAX_PROCS 256
struct cpufreq_proc_snap {
	int pid;
	uint64_t ticks;
	char name[16];
};
struct cpufreq_proc_ctx {
	struct cpufreq_proc_snap *arr;
	unsigned count;
};
static struct cpufreq_proc_snap cpufreq_proc_prev[CPUFREQ_TOP_MAX_PROCS];
static struct cpufreq_proc_snap cpufreq_proc_cur[CPUFREQ_TOP_MAX_PROCS];
static unsigned cpufreq_proc_prev_count;
static bool cpufreq_proc_prev_valid;

static int
cpufreq_proc_cb(proc_t p, void *arg)
{
	struct cpufreq_proc_ctx *ctx = (struct cpufreq_proc_ctx *)arg;
	if (ctx->count >= CPUFREQ_TOP_MAX_PROCS || p == NULL) {
		return HAKIOS_PROC_RETURNED;
	}
	task_t t = proc_task(p);
	uint64_t ticks = (t != TASK_NULL) ? get_task_cpu_time(t) : 0ULL;
	struct cpufreq_proc_snap *s = &ctx->arr[ctx->count++];
	s->pid = proc_pid(p);
	s->ticks = ticks;
	const char *nm = proc_name_address(p);
	strlcpy(s->name, (nm != NULL && nm[0] != '\0') ? nm : "?", sizeof(s->name));
	return HAKIOS_PROC_RETURNED;
}

static void
cpufreq_sample_top_procs(uint64_t dt_ticks, bool do_log)
{
	struct cpufreq_proc_ctx ctx = { .arr = cpufreq_proc_cur, .count = 0 };
	proc_iterate(HAKIOS_PROC_ALLPROCLIST | HAKIOS_PROC_NOWAITTRANS, cpufreq_proc_cb, &ctx, NULL, NULL);

	if (do_log && cpufreq_proc_prev_valid && dt_ticks > 0) {
		int top_idx[5] = { -1, -1, -1, -1, -1 };
		uint64_t top_dt[5] = { 0, 0, 0, 0, 0 };
		uint64_t sum_user_dt = 0;

		for (unsigned i = 0; i < ctx.count; i++) {
			uint64_t prev_t = 0;
			for (unsigned j = 0; j < cpufreq_proc_prev_count; j++) {
				if (cpufreq_proc_prev[j].pid == cpufreq_proc_cur[i].pid) {
					prev_t = cpufreq_proc_prev[j].ticks;
					break;
				}
			}
			uint64_t d = (cpufreq_proc_cur[i].ticks >= prev_t) ? (cpufreq_proc_cur[i].ticks - prev_t) : 0ULL;
			sum_user_dt += d;
			if (d == 0) {
				continue;
			}
			for (int k = 0; k < 5; k++) {
				if (d > top_dt[k]) {
					for (int m = 4; m > k; m--) {
						top_dt[m] = top_dt[m - 1];
						top_idx[m] = top_idx[m - 1];
					}
					top_dt[k] = d;
					top_idx[k] = (int)i;
					break;
				}
			}
		}

		char buf[220];
		int pos = snprintf(buf, sizeof(buf), "cpufreq: top(sum=%llu%%):",
		    (unsigned long long)(sum_user_dt * 100ULL / dt_ticks));
		for (int k = 0; k < 5 && top_idx[k] >= 0 && pos > 0 && (size_t)pos < sizeof(buf) - 1; k++) {
			uint64_t pct = top_dt[k] * 100ULL / dt_ticks;
			if (pct == 0) {
				break;
			}
			const struct cpufreq_proc_snap *s = &cpufreq_proc_cur[top_idx[k]];
			pos += snprintf(buf + pos, sizeof(buf) - (size_t)pos, " %s[%d]=%llu%%",
			    s->name, s->pid, (unsigned long long)pct);
		}
		tell("%s\n", buf);
	}

	memcpy(cpufreq_proc_prev, cpufreq_proc_cur, ctx.count * sizeof(cpufreq_proc_cur[0]));
	cpufreq_proc_prev_count = ctx.count;
	cpufreq_proc_prev_valid = true;
}

static void HAKIOS_K61_NOFP
ddr_apply_dynamic_ex(uint32_t vote, bool panel_dark, bool panel_sleeping, uint32_t dark_ms,
    bool panel_lit_idle, bool lit_quiet, uint32_t lit_idle_ms)
{
	const bool ddr_sync = (cpufreq_k64_ddr_sync != 0u);
	const bool mm_unvote = hakios_k64_mm_allow_unvote(cpufreq_k64_mm_unvote != 0u, panel_sleeping);
	uint32_t eff_vote = hakios_k57_rpmh_dark_ddr_vote_ex(cpufreq_k57_rpmh_en != 0u, panel_dark, dark_ms, vote, cpufreq_k57_ddr_dark);
	eff_vote = hakios_k57_lit_eco_ddr_vote(cpufreq_k57_lit_eco_en != 0u, panel_dark, lit_quiet, lit_idle_ms, eff_vote, cpufreq_k57_lit_eco_ddr);
	bool k61_vdec_id = (hakios_fuxi_vdec_is_idle == NULL) || (hakios_fuxi_vdec_is_idle() != 0);
	bool k61_cam_id = (hakios_fuxi_camera_is_active == NULL) || (hakios_fuxi_camera_is_active() == 0);
	uint32_t want_mm = panel_dark
	    ? hakios_k57_rpmh_extra_noc_vote_ex(cpufreq_k57_rpmh_en != 0u, panel_dark, mm_unvote, dark_ms, 2u, eff_vote)
	    : hakios_k61_lit_noc_vote(cpufreq_k61_ddr_eco != 0u, panel_dark, k61_vdec_id, k61_cam_id, 2u,
	        hakios_k57_lit_eco_noc_vote(cpufreq_k57_lit_eco_en != 0u, panel_dark, panel_lit_idle, lit_quiet, lit_idle_ms, 2u, eff_vote));
	bool want_acv = hakios_k57_rpmh_ddr_acv_enable_ex(cpufreq_k57_rpmh_en != 0u, panel_dark, eff_vote);
	if (!ddr_voted || (eff_vote == os_atomic_load(&ddr_cur_vote, relaxed) &&
	    want_mm == os_atomic_load(&ddr_k57_mm_cur_vote, relaxed) && want_acv == ddr_k57_acv_cur)) {
		return;
	}
	const bool take_lock = ddr_sync && ml_get_interrupts_enabled() &&
	    hakios_k64_ddr_is_dark_transition(panel_dark, eff_vote, want_mm, want_acv);
	if (take_lock) {
		lck_mtx_lock(&k57_rpmh_lock);
		const bool live_dark = (hakios_fb_panel_is_dark != NULL) && (hakios_fb_panel_is_dark() != 0);
		if (!hakios_k64_ddr_dark_drop_allowed(true, panel_dark, live_dark)) {
			lck_mtx_unlock(&k57_rpmh_lock);
			os_atomic_inc(&cpufreq_k64_stale_dark_aborts, relaxed);
			return;
		}
		if (panel_dark) {
			const bool live_slp = (hakios_fuxi_panel_is_sleeping != NULL) && (hakios_fuxi_panel_is_sleeping() != 0);
			const bool eff_unvote = hakios_k64_mm_allow_unvote(cpufreq_k64_mm_unvote != 0u, live_slp);
			want_mm = hakios_k57_rpmh_extra_noc_vote_ex(cpufreq_k57_rpmh_en != 0u, true, eff_unvote, dark_ms, 2u, eff_vote);
		}
	}
	if (ddr_vote_ex(eff_vote, panel_dark)) {
		os_atomic_store(&ddr_cur_vote, eff_vote, release);
		cpufreq_ddr_vote_sysctl = (int)eff_vote;
		if (ddr_extra_count > 0) {
			const bool final_unvote = panel_dark && hakios_k64_mm_allow_unvote(cpufreq_k64_mm_unvote != 0u,
			    take_lock ? ((hakios_fuxi_panel_is_sleeping != NULL) && (hakios_fuxi_panel_is_sleeping() != 0)) : panel_sleeping);
			uint32_t vals[4];
			for (unsigned i = 0; i < ddr_extra_count; i++) {
				uint32_t nv = panel_dark
				    ? hakios_k57_rpmh_extra_noc_vote_ex(cpufreq_k57_rpmh_en != 0u, panel_dark, final_unvote, dark_ms, i, eff_vote)
				    : hakios_k61_lit_noc_vote(cpufreq_k61_ddr_eco != 0u, panel_dark, k61_vdec_id, k61_cam_id, i,
				        hakios_k57_lit_eco_noc_vote(cpufreq_k57_lit_eco_en != 0u, panel_dark, panel_lit_idle, lit_quiet, lit_idle_ms, i, eff_vote));
				vals[i] = (nv != 0u) ? BCM_VOTE(nv, nv) : BCM_COMMIT;
			}
			if (ddr_rpmh_write(ddr_extra_addrs, vals, ddr_extra_count)) {
				os_atomic_store(&ddr_k57_mm_cur_vote, want_mm, release);
			}
		}
	}
	if (take_lock) {
		lck_mtx_unlock(&k57_rpmh_lock);
	}
}

static void
ddr_apply_dynamic(uint32_t vote)
{
	ddr_apply_dynamic_ex(vote, false, false, 0u, false, false, 0u);
}

/* SM8550 3 集群实时动态调频调度器（自适应 50/150ms 采样 + 前移温控闭环 + 零延迟快升 + 速降 row 0 + DDR 三档协同） */
static void
cpufreq_governor_thread(void *arg __unused, wait_result_t wr __unused)
{
	const ml_topology_info_t *topology = ml_get_topology_info();
	uint64_t idle_prev[MAX_CPUS] = { 0 };
	uint64_t then = mach_absolute_time();
	uint32_t low_ms[EPSS_DOMAINS] = { 0 };
	uint32_t ddr_hi_drop_ms = 0, ddr_idle_ms = 0;
	uint64_t stat_since = 0;
	uint32_t stat_polls = 0, stat_idle_polls = 0, stat_ddr_lo_polls = 0;
	uint64_t boot_add = 0;
	nanoseconds_to_absolutetime(4000ULL * NSEC_PER_MSEC, &boot_add);
	uint64_t boot_boost_until = then + boot_add;
	/* 静默安全 DDR 低档稳留 0x0400（支持 boot-arg ddr_idle_vote 覆写）；游戏重载顶档默认 0x3fff（支持 ddr_game_vote 覆写） */
	uint32_t ddr_idle_vote = 0x0400u;
	uint32_t ddr_game_vote = 0x3fffu;
	PE_parse_boot_argn("ddr_idle_vote", &ddr_idle_vote, sizeof(ddr_idle_vote));
	PE_parse_boot_argn("ddr_game_vote", &ddr_game_vote, sizeof(ddr_game_vote));
	if (ddr_game_vote < 0x2400u) {
		ddr_game_vote = 0x2400u;
	} else if (ddr_game_vote > 0x3fffu) {
		ddr_game_vote = 0x3fffu;
	}
	uint32_t wb1_en = 1u;
	uint32_t dark_poll_en = 1u;
	PE_parse_boot_argn("wb1", &wb1_en, sizeof(wb1_en));
	PE_parse_boot_argn("fuxi_dark_poll", &dark_poll_en, sizeof(dark_poll_en));
	PE_parse_boot_argn("cpufreq_k28_truemiss", &cpufreq_k28_truemiss, sizeof(cpufreq_k28_truemiss));
	PE_parse_boot_argn("cpufreq_k31_eco", &cpufreq_k31_eco, sizeof(cpufreq_k31_eco));
	PE_parse_boot_argn("cpufreq_k34_c1", &cpufreq_k34_c1, sizeof(cpufreq_k34_c1));
	PE_parse_boot_argn("cpufreq_k40_launch", &cpufreq_k40_launch, sizeof(cpufreq_k40_launch));
	PE_parse_boot_argn("cpufreq_k41_s3d_clear", &cpufreq_k41_s3d_clear, sizeof(cpufreq_k41_s3d_clear));
	PE_parse_boot_argn("cpufreq_k43_tdp", &cpufreq_k43_tdp, sizeof(cpufreq_k43_tdp));
	PE_parse_boot_argn("cpufreq_k53_power", &cpufreq_k53_power, sizeof(cpufreq_k53_power));
	PE_parse_boot_argn("cpufreq_k54_power", &cpufreq_k54_power, sizeof(cpufreq_k54_power));
	PE_parse_boot_argn("cpufreq_k55_fusion", &cpufreq_k55_fusion, sizeof(cpufreq_k55_fusion));
	PE_parse_boot_argn("cpufreq_k56_power", &cpufreq_k56_power, sizeof(cpufreq_k56_power));
	PE_parse_boot_argn("fuxi_rpmh_standby", &cpufreq_k57_rpmh_en, sizeof(cpufreq_k57_rpmh_en));
	PE_parse_boot_argn("fuxi_rpmh_low_rail", &cpufreq_k57_low_rail_en, sizeof(cpufreq_k57_low_rail_en));
	PE_parse_boot_argn("fuxi_rpmh_cx_lvl", &cpufreq_k57_cx_lvl, sizeof(cpufreq_k57_cx_lvl));
	PE_parse_boot_argn("fuxi_rpmh_mmcx_lvl", &cpufreq_k57_mmcx_lvl, sizeof(cpufreq_k57_mmcx_lvl));
	PE_parse_boot_argn("fuxi_rpmh_k63", &cpufreq_k63_rpmh_en, sizeof(cpufreq_k63_rpmh_en));
	PE_parse_boot_argn("fuxi_rpmh_k63_mmcx", &cpufreq_k63_mmcx_en, sizeof(cpufreq_k63_mmcx_en));
	PE_parse_boot_argn("fuxi_rpmh_k63_ddr10", &cpufreq_k63_ddr10_en, sizeof(cpufreq_k63_ddr10_en));
	PE_parse_boot_argn("cpufreq_k63_dark", &cpufreq_k63_dark_en, sizeof(cpufreq_k63_dark_en));
	PE_parse_boot_argn("fuxi_k63_wakeups", &cpufreq_k63_wakeups_en, sizeof(cpufreq_k63_wakeups_en));
	PE_parse_boot_argn("cpufreq_k63_lit", &cpufreq_k63_lit_en, sizeof(cpufreq_k63_lit_en));
	cpufreq_k57_mmcx_lvl = hakios_k63_mmcx_dark_default(cpufreq_k63_mmcx_en != 0u);
	cpufreq_k57_ddr_dark = hakios_k63_dark_ddr_default(cpufreq_k63_ddr10_en != 0u);
	PE_parse_boot_argn("fuxi_k64_mmcx_safe", &cpufreq_k64_mmcx_safe, sizeof(cpufreq_k64_mmcx_safe));
	PE_parse_boot_argn("fuxi_k64_ddr_sync", &cpufreq_k64_ddr_sync, sizeof(cpufreq_k64_ddr_sync));
	PE_parse_boot_argn("fuxi_k64_mm_unvote", &cpufreq_k64_mm_unvote, sizeof(cpufreq_k64_mm_unvote));
	if (PE_parse_boot_argn("fuxi_rpmh_mmcx_lvl", &cpufreq_k57_mmcx_lvl, sizeof(cpufreq_k57_mmcx_lvl))) {
		cpufreq_k64_explicit_mmcx = cpufreq_k57_mmcx_lvl;
	}
	PE_parse_boot_argn("fuxi_ddr_dark", &cpufreq_k57_ddr_dark, sizeof(cpufreq_k57_ddr_dark));
	PE_parse_boot_argn("fuxi_cpu_park_delay_ms", &cpufreq_k57_park_delay_ms, sizeof(cpufreq_k57_park_delay_ms));
	PE_parse_boot_argn("fuxi_lit_eco", &cpufreq_k57_lit_eco_en, sizeof(cpufreq_k57_lit_eco_en));
	PE_parse_boot_argn("fuxi_lit_eco_ddr", &cpufreq_k57_lit_eco_ddr, sizeof(cpufreq_k57_lit_eco_ddr));
	PE_parse_boot_argn("fuxi_standby_wakeups", &cpufreq_k57_wakeup_en, sizeof(cpufreq_k57_wakeup_en));
	PE_parse_boot_argn("cpufreq_k61_lit_eco", &cpufreq_k61_lit_eco, sizeof(cpufreq_k61_lit_eco));
	PE_parse_boot_argn("cpufreq_k61_ddr_eco", &cpufreq_k61_ddr_eco, sizeof(cpufreq_k61_ddr_eco));
	PE_parse_boot_argn("fuxi_k61_mxc_nom", &cpufreq_k61_mxc_nom, sizeof(cpufreq_k61_mxc_nom));
	k57_rpmh_init_rails();
	uint32_t k57_dark_ms = 0u;
	uint32_t k57_lit_idle_ms = 0u;
	PE_parse_boot_argn("k40_no_ext_wf", &k40_no_ext_wf, sizeof(k40_no_ext_wf));
	PE_parse_boot_argn("hakios_r939_k50", &hakios_r939_k50, sizeof(hakios_r939_k50));
	PE_parse_boot_argn("hakios_r933_sfi", &hakios_r933_sfi, sizeof(hakios_r933_sfi));
	PE_parse_boot_argn("cpufreq_k46_bg_freeze", &cpufreq_k46_bg_freeze, sizeof(cpufreq_k46_bg_freeze));
	PE_parse_boot_argn("hakios_k47_bgfreeze", &hakios_k47_bgfreeze, sizeof(hakios_k47_bgfreeze));
	PE_parse_boot_argn("hakios_bg_freeze", &hakios_bg_freeze, sizeof(hakios_bg_freeze));
	k46_bg_freeze_en_sysctl = hakios_k50_all_killswitches_on(hakios_r939_k50, hakios_r933_sfi, cpufreq_k46_bg_freeze, hakios_k47_bgfreeze, hakios_bg_freeze, 1) ? 1 : 0;
	hakios_k50_state_init(&k50_bg_state, HAKIOS_K50_GRACE_MS, HAKIOS_K50_SPAWN_GUARD_MS,
	    HAKIOS_K50_SFI_SUSPEND_MS, HAKIOS_K50_SFI_BREATHE_MS, HAKIOS_K50_AUDIO_TAIL_MS);
	os_atomic_store(&k50_active_bg_slots_cnt, 0, relaxed);
	if (wb1_en == 0u) {
		dark_poll_en = 0u;
	}
	if (ddr_idle_vote < 0x0200u) {
		ddr_idle_vote = 0x0200u;
	} else if (ddr_idle_vote > 0x0800u) {
		ddr_idle_vote = 0x0800u;
	}

	/* 开机 1.5s 即激活实时温控闭环，仅温和维持 4s (<66°C 且首触自动退场) 启动甜点，杜绝 16s 预烤机身 */
	delay_for_interval(1500, NSEC_PER_MSEC);
	then = mach_absolute_time();
	stat_since = then;
	for (unsigned int i = 0; i < topology->num_cpus && i < MAX_CPUS; i++) {
		(void)ml_cpu_idle_time((int)i, &idle_prev[i]);
	}
	cpufreq_sample_top_procs(0, false);
	os_atomic_store(&cpufreq_gov_active, true, release);
	tell("cpufreq: SM8550 S1 full-boost EPSS governor active (r862-smooth-95c x3cap=88%% r816-clpc-split r815-tdp-steer r812-apple-clpc r791-phase1 r891-k28b-truemiss=%u r893-k31-eco=%u r896-k34c-c1=%u r906-k40a-launch=%u r907-k40a-v2=%u(82C/4s/s3d2s) r908-k41b=%u(s3d_clear=1) r912-k43=%u(tdp=74/78/82/86C) r925-k40-noext=%u r929-k40-ext=1 r930-k46-bgfreeze=%u lit_floor=40/46/48%% ddr_touch=0x3fff ddr_lit=0x1000, 16/200ms poll, 70/74/80/86/89/92/95C tdp-cap, ddr_idle=%#x ddr_game=%#x)\n",
	    cpufreq_k28_truemiss, cpufreq_k31_eco, cpufreq_k34_c1, cpufreq_k40_launch, cpufreq_k40_launch, cpufreq_k41_s3d_clear, cpufreq_k43_tdp, k40_no_ext_wf, cpufreq_k46_bg_freeze, ddr_idle_vote, ddr_game_vote);
	const uint32_t k50_armed = hakios_k50_all_killswitches_on(hakios_r939_k50, hakios_r933_sfi, cpufreq_k46_bg_freeze, hakios_k47_bgfreeze, hakios_bg_freeze, 1) ? 1u : 0u;
	tell("cpufreq: r931-k47-bgfreeze=%u(grace=%ums,tail=%ums) r930-k46-bgfreeze=%u\n",
	    k50_armed, HAKIOS_K50_GRACE_MS, HAKIOS_K50_AUDIO_TAIL_MS, k50_armed);
	tell("cpufreq: r933-k49-sfi=%u(susp=%ums,breathe=%ums,guard=%ums,4gate=1)\n",
	    k50_armed, HAKIOS_K50_SFI_SUSPEND_MS, HAKIOS_K50_SFI_BREATHE_MS, HAKIOS_K50_SPAWN_GUARD_MS);
	tell("cpufreq: r939-k50-sfi=%u(grace=%ums,susp=%ums,breathe=%ums,patrol=%ums,tail=%ums,legacy=0)\n",
	    k50_armed, HAKIOS_K50_GRACE_MS, HAKIOS_K50_SFI_SUSPEND_MS, HAKIOS_K50_SFI_BREATHE_MS,
	    HAKIOS_K50_PATROL_MS, HAKIOS_K50_AUDIO_TAIL_MS);
	tell("cpufreq: r945-k53a-power=%u(idle_floor=0/16/0%%,ddr_eco=0x800->0x400,clpc_idle_filter=1,anim_3d_gate=1)\n",
	    cpufreq_k53_power);
	tell("cpufreq: r946-k54a-power=%u(clpc_gpu=5.6ms,3d_busy=48%%,step=60/180ms,idle_busy<65%%,bg_ecore=1)\n",
	    cpufreq_k54_power);
	tell("cpufreq: r947-k55a-fusion=%u(3d_strict=1,clpc_anim=550ms,step=140/300ms,fa_eco=42/38%%,audio_grace=%ums)\n",
	    cpufreq_k55_fusion, (unsigned)HAKIOS_K55_AUDIO_APP_GRACE_MS);
	tell("cpufreq: r953-k56-power=%u(dl_leak_fix=1,clpc_cd=60ms,nongame_cap=64..80C,ddr_max=0x2400,c0_zero_idle=1)\n",
	    cpufreq_k56_power);
	tell("hakios: r953-k56-vpn-exempt armed K46/K47/K50/Jetsam comm exemption\n");
	tell("cpufreq: r954-k57-rpmh=%u(rails=%u,rmask=%#x,low_rail=%u,dark_hold=%ums,ddr_dark=%#x,mm_dark=%#x/%#x,cx_mx=%u,mmcx_mxc=%u,park_ms=%u,lit_eco=%u/%#x,acv_eco=1) wakeups=%u(sfi_dark=%ums)\n",
	    cpufreq_k57_rpmh_en, k57_rail_count, k57_rail_mask, cpufreq_k57_low_rail_en, (unsigned)HAKIOS_K57_RPMH_DARK_HOLD_MS,
	    hakios_k57_rpmh_clamp_ddr_dark(cpufreq_k57_ddr_dark), (unsigned)HAKIOS_K57_MM_DARK_VOTE, (unsigned)HAKIOS_K57_MM_SLEEP_VOTE,
	    hakios_k57_rpmh_rail_dark_level_ex(cpufreq_k57_low_rail_en != 0u, true, 0u, cpufreq_k57_cx_lvl, cpufreq_k57_mmcx_lvl),
	    hakios_k57_rpmh_rail_dark_level_ex(cpufreq_k57_low_rail_en != 0u, true, 2u, cpufreq_k57_cx_lvl, cpufreq_k57_mmcx_lvl),
	    hakios_k57_cpu_park_clamp_delay(cpufreq_k57_park_delay_ms),
	    cpufreq_k57_lit_eco_en, hakios_k57_rpmh_clamp_ddr_dark(cpufreq_k57_lit_eco_ddr),
	    cpufreq_k57_wakeup_en, cpufreq_k57_wakeup_en != 0u ? (unsigned)HAKIOS_K57_K50_DARK_SUSPEND_MS : 200u);
	tell("cpufreq: r956-k61-lit-eco=%u(clpc_eco_cd=%ums,late_cd=%ums,fa_cap=44/64/52%%) ddr_eco=%u(lit_floor=%#x,mm_cap=%#x,acv=1) mxc_nom=%u(%u)\n",
	    cpufreq_k61_lit_eco, (unsigned)HAKIOS_K61_CLPC_ECO_COOLDOWN_MS,
	    (unsigned)HAKIOS_K61_CLPC_LATE_COOLDOWN_MS, cpufreq_k61_ddr_eco,
	    (unsigned)HAKIOS_K61_DDR_LIT_SAFE_FLOOR, (unsigned)HAKIOS_K61_MM_LIT_IDLE_CAP,
	    cpufreq_k61_mxc_nom, hakios_k61_mxc_wake_level(cpufreq_k61_mxc_nom != 0u));
	tell("cpufreq: r957-k63-subwatt rpmh=%u(rmask=%#x,ddr_dark=%#x,mmcx64=%u,ddr10=%u) dark=%u(c0_cap=20%%) wake=%u(deep=%ums,sfi=%ums) lit=%u(quiet_cap=16/28/22%%,idle=%ums)\n",
	    cpufreq_k63_rpmh_en, k57_rail_mask, hakios_k57_rpmh_clamp_ddr_dark(cpufreq_k57_ddr_dark), cpufreq_k63_mmcx_en, cpufreq_k63_ddr10_en,
	    cpufreq_k63_dark_en, cpufreq_k63_wakeups_en,
	    cpufreq_k63_wakeups_en != 0u ? (unsigned)HAKIOS_K63_CPUFREQ_DEEP_SLEEP_MS : 2000u,
	    cpufreq_k63_wakeups_en != 0u ? (unsigned)HAKIOS_K63_SFI_DARK_SUSPEND_MS : 2000u,
	    cpufreq_k63_lit_en, (unsigned)HAKIOS_K63_LIT_IDLE_SLEEP_MS);
	tell("cpufreq: r959-k64-snowscreen mmcx_safe=%u(rmask=%#x,settle=%uus) ddr_sync=%u(wake=0x800+acv1) mm_unvote=%u\n",
	    cpufreq_k64_mmcx_safe, k57_rail_mask,
	    cpufreq_k64_mmcx_safe != 0u ? (unsigned)HAKIOS_K64_RPMH_WAKE_SETTLE_US : 0u,
	    cpufreq_k64_ddr_sync, cpufreq_k64_mm_unvote);

	uint32_t sleep_ms = 16u;
	uint32_t k40_game3d_ms = 0u;
	uint32_t k41_seen_clear_gen = os_atomic_load(&cpufreq_k41_s3d_clear_gen, acquire);
	while (!os_atomic_load(&cpufreq_gov_stop, relaxed)) {
		uint64_t deadline;
		clock_interval_to_deadline(sleep_ms, NSEC_PER_MSEC, &deadline);
		os_atomic_store(&cpufreq_gov_deep_sleep, sleep_ms > 50u, release);
		assert_wait_deadline((event_t)&cpufreq_gov_wake, THREAD_UNINT, deadline);
		if (os_atomic_load(&cpufreq_gov_stop, relaxed)) {
			clear_wait(current_thread(), THREAD_AWAKENED);
			break;
		}
		thread_block(THREAD_CONTINUE_NULL);
		os_atomic_store(&cpufreq_gov_deep_sleep, false, release);
		if (os_atomic_load(&cpufreq_gov_stop, relaxed)) {
			break;
		}
		uint64_t now = mach_absolute_time();
		uint64_t dt = (now > then) ? (now - then) : 1;
		then = now;
		uint64_t dt_ns_loop = 0;
		absolutetime_to_nanoseconds(dt, &dt_ns_loop);
		uint32_t dt_ms = (uint32_t)(dt_ns_loop / NSEC_PER_MSEC);
		if (dt_ms == 0u) dt_ms = 1u;
		if (dt_ms > 500u) dt_ms = 500u;

		uint32_t max_busy[EPSS_DOMAINS] = { 0 };
		uint32_t total_busy = 0;
		for (unsigned int i = 0; i < topology->num_cpus && i < MAX_CPUS; i++) {
			uint64_t idle_now = 0;
			if (!ml_cpu_idle_time((int)i, &idle_now)) {
				continue;
			}
			uint64_t didle = (idle_now >= idle_prev[i]) ? (idle_now - idle_prev[i]) : 0;
			idle_prev[i] = idle_now;
			uint64_t busy = (dt > didle) ? (dt - didle) : 0;
			uint32_t pct = (uint32_t)(busy * 100ULL / dt);
			if (pct > 100u) pct = 100u;
			uint32_t dom = domain_of(topology->cpus[i].phys_id);
			if (dom < EPSS_DOMAINS && pct > max_busy[dom]) {
				max_busy[dom] = pct;
			}
			total_busy += pct;
		}

		os_atomic_store(&cpufreq_c0_last_busy, max_busy[0], relaxed);

		int raw_temp_mc = hakios_thermal_max_mc();
		int temp_mc = cpufreq_update_debounced_temp_mc(now);
		bool boot_boost = (now < boot_boost_until) && (temp_mc < 66000) &&
		    (os_atomic_load(&cpufreq_last_touch_at, relaxed) == 0);
		bool panel_dark = (dark_poll_en != 0u) && (hakios_fb_panel_is_dark != NULL) &&
		    (hakios_fb_panel_is_dark() != 0);
		bool panel_sleeping = panel_dark && (hakios_fuxi_panel_is_sleeping != NULL) &&
		    (hakios_fuxi_panel_is_sleeping() != 0);
		bool panel_lit_idle = !panel_dark && (hakios_fuxi_panel_is_lit_idle != NULL) &&
		    (hakios_fuxi_panel_is_lit_idle() != 0);
		if (panel_dark) {
			if (k57_dark_ms < 600000u) {
				k57_dark_ms += dt_ms;
			}
		} else {
			if (k57_dark_ms > 0u) {
				thread_wakeup((event_t)&bg_duty_wake);
			}
			k57_dark_ms = 0u;
			hakios_rpmh_standby_ensure_awake();
			if (psci_smp_k57_park_sync != NULL) {
				psci_smp_k57_park_sync(false);
			}
		}
		bool touch_held = !panel_dark && os_atomic_load(&cpufreq_touch_held, acquire);
		bool boosted = !panel_dark && (now < os_atomic_load(&cpufreq_touch_boost_until, relaxed));
		bool anim_boosted = !panel_dark && (now < os_atomic_load(&cpufreq_anim_boost_until, relaxed));
		bool deadline_boosted = !panel_dark && (now < os_atomic_load(&cpufreq_deadline_boost_until, relaxed));
		bool deadline_ddr = !panel_dark && (now < os_atomic_load(&cpufreq_deadline_ddr_until, relaxed));
		bool launch_boosted = !panel_dark && (now < os_atomic_load(&cpufreq_launch_boost_until, relaxed));
		bool fling_active = !panel_dark && (now < os_atomic_load(&cpufreq_fling_until, relaxed));
		bool frame_active = !panel_dark && (now < os_atomic_load(&cpufreq_frame_active_until, relaxed));
		uint32_t gpu_busy = (hakios_gpu_busy_pct != NULL) ? hakios_gpu_busy_pct() : 0u;
		bool gpu_3d_game = (cpufreq_k43_tdp != 0u && hakios_gpu_3d_game_active != NULL)
		    ? (hakios_gpu_3d_game_active() != 0u) : true;
		uint32_t gpu_ewma_us = (hakios_gpu_ewma_work_us != NULL) ? hakios_gpu_ewma_work_us() : 0u;
		bool game_active = (cpufreq_k55_fusion != 0u)
		    ? hakios_k55_is_game_active(cpufreq_k43_tdp, panel_dark, frame_active, gpu_busy, gpu_ewma_us, gpu_3d_game)
		    : ((cpufreq_k54_power != 0u)
		       ? hakios_k54_is_game_active(cpufreq_k43_tdp, panel_dark, frame_active, gpu_busy, gpu_ewma_us, gpu_3d_game)
		       : hakios_k43_is_game_active(cpufreq_k43_tdp, panel_dark, frame_active, gpu_busy, gpu_3d_game));
		bool hold_3d = (cpufreq_k55_fusion != 0u)
		    ? hakios_k55_is_hold_3d(cpufreq_k43_tdp, touch_held, frame_active, gpu_busy, gpu_ewma_us, gpu_3d_game)
		    : ((cpufreq_k54_power != 0u)
		       ? hakios_k54_is_hold_3d(cpufreq_k43_tdp, touch_held, frame_active, gpu_busy, gpu_ewma_us, gpu_3d_game)
		       : hakios_k43_is_hold_3d(cpufreq_k43_tdp, touch_held, frame_active, gpu_busy, gpu_3d_game));
		bool game_or_hold = game_active || hold_3d;
		os_atomic_store(&cpufreq_k43_last_total_busy, total_busy, relaxed);
		os_atomic_store(&cpufreq_k43_last_game_or_hold, game_or_hold ? 1u : 0u, relaxed);
		if (cpufreq_k43_tdp != 0u && game_or_hold) {
			os_atomic_inc(&cpufreq_k43_3d_polls, relaxed);
		}
		bool k43_tdp_hit_this_poll = false;
		uint32_t cur_cgen = os_atomic_load(&cpufreq_k41_s3d_clear_gen, acquire);
		if (cur_cgen != k41_seen_clear_gen) {
			k41_seen_clear_gen = cur_cgen;
			k40_game3d_ms = 0u;
		}
		bool sustained_3d = cpufreq_k40_update_sustained_3d(&k40_game3d_ms, dt_ms, panel_dark, frame_active, gpu_busy);
		os_atomic_store(&cpufreq_k40_sustained_3d, sustained_3d ? 1u : 0u, release);
		/* r795: 亮屏地板温度上限放宽至 82°C（仍严格低于 86/92/105°C 硬件热保护墙），
		 * 消灭亮屏播 4K HDR 刚到 77°C 就误把 DDR 踹到 0x0400 地板引发 3× 减速与 85°C 死循环 */
		bool lit_floor_en = fuxi_r795_lit_floor_enabled(panel_dark, temp_mc);
		uint32_t video_ddr_min = (cpufreq_k55_fusion != 0u)
		    ? hakios_k55_video_ddr_min_vote(panel_dark, frame_active, gpu_busy, temp_mc)
		    : ((cpufreq_k54_power != 0u)
		       ? hakios_k54_video_ddr_min_vote(panel_dark, frame_active, gpu_busy, temp_mc)
		    : ((cpufreq_k53_power != 0u)
		       ? hakios_k53_video_ddr_min_vote(panel_dark, frame_active, gpu_busy, temp_mc)
		       : fuxi_r795_video_ddr_min_vote(panel_dark, frame_active, gpu_busy, temp_mc)));
		bool all_at_idle = true;

		for (uint32_t d = 0; d < EPSS_DOMAINS; d++) {
			if (epss_base[d] == 0 || epss_max_row[d] == 0) {
				continue;
			}
			uint32_t top = epss_max_row[d];
			uint32_t b = max_busy[d];
			bool dom_interactive = boot_boost || boosted || touch_held || anim_boosted || deadline_boosted || fling_active || launch_boosted;
			bool active_fg = dom_interactive || frame_active;
			/* Multi-core cold-launch burst while panel is lit but first frame has not arrived yet
			 * (e.g. r734 L16771: frame_active=0, temp=43.2C, total_busy=390, busy=48/51/51):
			 * prevent collapsing into idle_row=0 (307/499/595 MHz); idle (<160%) is untouched. */
			bool launch_multicore = !panel_dark && !active_fg && temp_mc < 68000 && (total_busy >= 160u);
			/* r864 K2 + r906 K40A + r912 K43B: non-game all-core TDP smooth ramp (>=74C/350%, >=82C all); 3D game & cool launch untouched */
			bool dom_tdp_hit = false;
			bool launch_cool = launch_boosted && (temp_mc < 82000);
			uint32_t cap = epss_thermal_cap_k43(d, temp_mc, b, total_busy, dom_interactive, frame_active,
			    game_or_hold || (launch_boosted && temp_mc < 86000), game_or_hold, launch_cool, &dom_tdp_hit);
			if (dom_tdp_hit) {
				k43_tdp_hit_this_poll = true;
			}
			cap = cpufreq_k40_cool_launch_x3_cap(d, cap, top, temp_mc, launch_boosted, sustained_3d);
			if (cpufreq_k61_lit_eco != 0u && !launch_boosted) {
				cap = hakios_k61_cap_override(d, cap, top, temp_mc, game_or_hold,
				    dom_interactive, frame_active, total_busy);
				if (!panel_dark) {
					cap = hakios_k63_lit_cap_override(cpufreq_k63_lit_en != 0u, d, cap, top,
					    game_or_hold, dom_interactive, frame_active, total_busy);
				}
			} else if (cpufreq_k56_power != 0u && !launch_boosted) {
				cap = hakios_k56_cap_override(d, cap, top, temp_mc, game_or_hold,
				    dom_interactive, frame_active, total_busy);
			}
			if (panel_dark) {
				cap = hakios_k63_dark_cpu_cap(cpufreq_k63_dark_en != 0u, true, k57_dark_ms, d, cap, top);
			}

			uint32_t idle_row = (cpufreq_k56_power != 0u)
			    ? hakios_k56_lit_idle_row(d, top, cap, lit_floor_en, dom_interactive, game_or_hold, total_busy, b)
			    : ((cpufreq_k55_fusion != 0u)
			       ? hakios_k55_lit_idle_row(d, top, cap, lit_floor_en, dom_interactive, game_or_hold, total_busy, b)
			    : ((cpufreq_k54_power != 0u)
			       ? hakios_k54_lit_idle_row(d, top, cap, lit_floor_en, dom_interactive, game_or_hold, total_busy, b)
			       : ((cpufreq_k53_power != 0u)
			          ? hakios_k53_lit_idle_row(d, top, cap, lit_floor_en, dom_interactive, game_or_hold, total_busy, b)
			          : (lit_floor_en ? ((top * (d == 0u ? 40u : (d == 1u ? 46u : 48u))) / 100u) : 0u))));
			if (idle_row > cap) idle_row = cap;
			uint32_t mid_pct  = (cpufreq_k56_power != 0u)
			    ? hakios_k56_mid_pct(lit_floor_en, dom_interactive, game_or_hold, total_busy)
			    : ((cpufreq_k55_fusion != 0u)
			       ? hakios_k55_mid_pct(lit_floor_en, dom_interactive, game_or_hold, total_busy)
			       : ((cpufreq_k53_power != 0u && !dom_interactive && !game_or_hold && total_busy < 45u) ? 34u : (lit_floor_en ? 52u : 34u)));
			uint32_t mid_row  = (top * mid_pct) / 100u;
			uint32_t mild_row = (top * (cpufreq_k56_power != 0u ? 38u : (cpufreq_k55_fusion != 0u ? 46u : 58u))) / 100u;
			uint32_t high_pct = (cpufreq_k56_power != 0u)
			    ? hakios_k56_high_pct(dom_interactive, game_or_hold)
			    : ((cpufreq_k55_fusion != 0u)
			       ? hakios_k55_high_pct(dom_interactive, game_or_hold)
			       : (game_or_hold ? 92u : 82u));
			uint32_t high_row = (top * high_pct) / 100u;
			if (mid_row < idle_row) mid_row = idle_row;
			if (mid_row > cap) mid_row = cap;
			if (mild_row < idle_row) mild_row = idle_row;
			if (mild_row > cap) mild_row = cap;
			if (high_row < idle_row) high_row = idle_row;
			if (high_row > cap) high_row = cap;

			uint32_t cur = os_atomic_load(&epss_cur_row[d], relaxed);
			uint32_t want = cur;
			if (boot_boost) {
				/* 开机 4s (<66°C 且首触自动退场) 温和启动甜点，杜绝提前把机身预烤至 78°C */
				uint32_t b_pct = (d == 0u) ? 72u : (d == 1u ? 78u : 72u);
				want = (top * b_pct) / 100u;
				if (want > cap) want = cap;
				low_ms[d] = 0;
			} else if (b >= 80u && cpufreq_k56_power != 0u && !game_or_hold) {
				want = hakios_k56_b_high_row(d, top, cap, temp_mc, dom_interactive, frame_active, b);
				low_ms[d] = 0;
			} else if (b >= 80u ||
			    (game_or_hold && temp_mc < 95000 && (d == 0u ? b >= 25u : b >= 35u)) ||
			    (dom_interactive && temp_mc < 86000 && b >= (cpufreq_k56_power != 0u ? 68u : 58u))) {
				/* r860 K2: game_or_hold 小核 d==0 门槛降至 b>=25%，吃掉杂项线程减轻 A715 抢占 */
				want = cap;
				low_ms[d] = 0;
			} else if (b >= (active_fg ? 55u : (launch_multicore ? 50u : 72u))) {
				/* 交互/活跃出帧期 55%、亮屏多核冷启突发 50% 上 high_row(70%)；纯单核后台仍收紧至 72% */
				want = high_row;
				low_ms[d] = 0;
			} else if (d != 0u && !active_fg && b >= (launch_multicore ? 35u : 55u)) {
				/* 纯非交互大/超大核：多核冷启突发 35~49% 稳守 mild_row(54%) 防跌回 499/595MHz 谷底 */
				if (want < mild_row) {
					want = mild_row;
					low_ms[d] = 0;
				} else if (want > mild_row) {
					low_ms[d] += dt_ms;
					if (low_ms[d] >= 100u) {
						want = mild_row;
					}
				}
			} else if (deadline_boosted || launch_boosted || anim_boosted || boosted || fling_active) {
				/* r893 K31: 统一 5 路 boost 地板逻辑，并根治 c0(3xA510) 在 b<25% 低载下永久锁死 1670MHz 烤机 */
				uint32_t b_pct;
				if (cpufreq_k61_lit_eco != 0u) {
					b_pct = hakios_k61_boost_b_pct(d, deadline_boosted, launch_boosted,
					    anim_boosted, boosted, game_or_hold, sustained_3d,
					    cpufreq_k40_launch != 0u, temp_mc, b);
				} else if (cpufreq_k56_power != 0u) {
					b_pct = hakios_k56_boost_b_pct(d, deadline_boosted, launch_boosted,
					    anim_boosted, boosted, game_or_hold, sustained_3d,
					    cpufreq_k40_launch != 0u, temp_mc, b);
				} else if (deadline_boosted) {
					b_pct = (d == 1u ? 98u : (d == 0u ? 52u : 88u));
				} else if (launch_boosted) {
					uint32_t x3_lb = (cpufreq_k40_launch != 0u && !sustained_3d && temp_mc < 82000) ? 100u : 96u;
					b_pct = (d == 1u ? 96u : (d == 0u ? 66u : x3_lb));
				} else if (anim_boosted) {
					b_pct = (d == 1u ? 78u : (d == 0u ? 54u : 74u));
				} else if (boosted) {
					uint32_t c0_b = (b >= 35u) ? 62u : 48u;
					b_pct = (d == 1u ? 90u : (d == 0u ? c0_b : 88u));
				} else {
					uint32_t c0_f = (b >= 35u) ? 58u : 48u;
					b_pct = (d == 1u ? 86u : (d == 0u ? c0_f : 84u));
				}
				uint32_t b_row = (top * b_pct) / 100u;
				if (b_row > cap) b_row = cap;
				if (want < b_row) {
					want = b_row;
					low_ms[d] = 0;
				} else if (cpufreq_k31_eco != 0u && d == 0u && want > b_row && b < 25u) {
					low_ms[0] += dt_ms;
					if (low_ms[0] >= 100u) {
						want = b_row;
						low_ms[0] = 0;
					}
				} else {
					low_ms[d] = 0;
				}
			} else if (frame_active &&
			    ((cpufreq_k61_lit_eco != 0u)
			     ? (hakios_k61_frame_active_pct(d, b, temp_mc) != 0u)
			     : ((cpufreq_k56_power != 0u)
			        ? (hakios_k56_frame_active_pct(d, b, temp_mc) != 0u)
			     : ((cpufreq_k55_fusion != 0u)
			        ? (hakios_k55_frame_active_pct(d, b, temp_mc) != 0u)
			     : ((cpufreq_k53_power != 0u)
			        ? hakios_k53_frame_active_floor_ok(d, b)
			        : ((d == 0u && b >= 16u) ||
			           (d == 1u && (temp_mc < 72000 || b >= 16u)) ||
			           (d == 2u && (temp_mc < 72000 || b >= 8u)))))))) {
				uint32_t f_pct;
				if (cpufreq_k61_lit_eco != 0u) {
					f_pct = hakios_k61_frame_active_pct(d, b, temp_mc);
				} else if (cpufreq_k56_power != 0u) {
					f_pct = hakios_k56_frame_active_pct(d, b, temp_mc);
				} else if (cpufreq_k55_fusion != 0u) {
					f_pct = hakios_k55_frame_active_pct(d, b, temp_mc);
				} else if (d == 0u) {
					f_pct = 34u;
				} else if (temp_mc < 72000) {
					f_pct = (d == 1u) ? ((b >= 22u) ? 66u : 58u) :
					                    ((b >= 22u) ? 66u : 60u);
				} else {
					f_pct = (d == 1u) ? ((b >= 22u) ? 64u : 50u) :
					                    ((b >= 22u) ? 64u : 54u);
				}
				uint32_t f_row = (top * f_pct) / 100u;
				if (f_row > cap) f_row = cap;
				if (want < f_row) {
					want = f_row;
					low_ms[d] = 0;
				} else if (want > f_row) {
					low_ms[d] += dt_ms;
					if (low_ms[d] >= 100u) {
						want = f_row;
					}
				}
			} else if (b >= ((boosted || anim_boosted || deadline_boosted || frame_active) ? 30u :
			    (launch_multicore ? (d == 0u ? 40u : 30u) : (d == 0u ? 55u : 52u)))) {
				/* 活跃/出帧期 30% 保 mid_row；纯非交互且非出帧期提高大中/小核留驻门槛，加速空闲归位 */
				if (want <= mid_row) {
					want = mid_row;
					low_ms[d] = 0;
				} else {
					low_ms[d] += dt_ms;
					if (low_ms[d] >= 100u) {
						want = mid_row;
					}
				}
			} else {
				/*
				 * r812 毫秒级空闲二阶防抖回落（兼容 16ms/200ms 自适应轮询）：
				 * - 亮屏态：经 100~150ms 先平稳退至 mid_row 省电，经 450~500ms 才退回 idle_row；
				 * - 息屏态 (panel_dark)：100/150ms 快速归零保待机续航。
				 */
				uint32_t mid_thresh_ms;
				uint32_t idle_thresh_ms;
				if (cpufreq_k56_power != 0u) {
					hakios_k56_stepdown_thresholds(panel_dark, dom_interactive, frame_active,
					    &mid_thresh_ms, &idle_thresh_ms);
				} else if (cpufreq_k55_fusion != 0u) {
					hakios_k55_stepdown_thresholds(panel_dark, dom_interactive, frame_active,
					    &mid_thresh_ms, &idle_thresh_ms);
				} else if (cpufreq_k54_power != 0u) {
					hakios_k54_stepdown_thresholds(panel_dark, dom_interactive, frame_active,
					    &mid_thresh_ms, &idle_thresh_ms);
				} else {
					mid_thresh_ms = (!panel_dark && cpufreq_k31_eco != 0u && (dom_interactive || frame_active))
					    ? 260u : ((dom_interactive || frame_active) ? 150u : 100u);
					idle_thresh_ms = panel_dark ? (mid_thresh_ms + 50u)
					    : ((dom_interactive || frame_active) ? (cpufreq_k31_eco != 0u ? 560u : 500u) : 450u);
				}
				if (low_ms[d] < idle_thresh_ms) {
					low_ms[d] += dt_ms;
				}
				if (want > mid_row) {
					if (low_ms[d] >= mid_thresh_ms) {
						want = mid_row;
					}
				} else if (low_ms[d] >= idle_thresh_ms) {
					want = idle_row;
				}
			}
			if (want < idle_row) {
				want = idle_row;
			}
			if (want > cap) {
				want = cap;
			}

			epss_apply_row(d, want, false);
			if (os_atomic_load(&epss_cur_row[d], relaxed) > idle_row) {
				all_at_idle = false;
			}
		}

		/*
		 * r791-phase1 DDR/NoC 平滑四档动态带宽（严守红线：绝不清零 SH0/MC0/CN0）：
		 * - 真触控 (boosted 450ms) / 动画 (anim_boosted) / 冷启 (launch_boosted) / 3D 游戏 (<88°C) -> 满血 0x3fff (16383)；
		 * - 松手惯性滚屏 / 过渡缓冲 (200ms) -> 0x2400 (9216)；
		 * - 亮屏常规保底 (!panel_dark && temp < 76°C) -> 稳守 0x1000 (4096)，绝不跌穿至 0x0400 (1024)；
		 * - 仅息屏 (panel_dark) 或高温 (>=76°C) 回落 ddr_idle_vote (0x0400) 省电散热。
		 */
		bool ddr_interactive = boot_boost || boosted || hold_3d || anim_boosted || deadline_ddr || launch_boosted || game_active;
		uint32_t prev_ddr = os_atomic_load(&ddr_cur_vote, relaxed);
		uint32_t ddr_floor = lit_floor_en ? 0x1000u : ddr_idle_vote;
		bool ddr_launch_burst = !panel_dark && temp_mc < 68000 && total_busy >= 240u &&
		    (max_busy[1] >= 45u || max_busy[2] >= 45u);
		if (k43_tdp_hit_this_poll) {
			os_atomic_inc(&cpufreq_k43_tdp_polls, relaxed);
		}
		bool k43_ddr_cap2400 = hakios_k43_should_cap_ddr_2400(cpufreq_k43_tdp, temp_mc, total_busy,
		    game_or_hold, launch_boosted && (temp_mc < 82000));
		if (cpufreq_k56_power != 0u) {
			uint32_t next_ddr = (cpufreq_k61_ddr_eco != 0u)
			    ? hakios_k61_ddr_next_vote(prev_ddr, ddr_idle_vote, ddr_game_vote,
			        panel_dark, game_or_hold,
			        boosted, anim_boosted, launch_boosted, ddr_interactive,
			        fling_active, touch_held, frame_active, ddr_launch_burst, video_ddr_min,
			        total_busy, max_busy[1], max_busy[2], temp_mc, dt_ms,
			        &ddr_hi_drop_ms, &ddr_idle_ms)
			    : hakios_k56_ddr_next_vote(prev_ddr, ddr_idle_vote, ddr_game_vote,
			        panel_dark, game_or_hold, k43_ddr_cap2400,
			        boosted, anim_boosted, launch_boosted, ddr_interactive,
			        fling_active, touch_held, frame_active, ddr_launch_burst, video_ddr_min,
			        total_busy, max_busy[1], max_busy[2], temp_mc, dt_ms,
			        &ddr_hi_drop_ms, &ddr_idle_ms);
			bool k57_lit_quiet = !panel_dark && !boot_boost && !boosted && !touch_held &&
			    !anim_boosted && !launch_boosted && !fling_active && !frame_active &&
			    !game_or_hold && !video_ddr_min && (total_busy < HAKIOS_K57_LIT_ECO_MAX_BUSY);
			if (k57_lit_quiet) {
				if (k57_lit_idle_ms < 600000u) {
					k57_lit_idle_ms += dt_ms;
				}
			} else {
				k57_lit_idle_ms = 0u;
			}
			ddr_apply_dynamic_ex(next_ddr, panel_dark, panel_sleeping, k57_dark_ms,
			    panel_lit_idle, k57_lit_quiet, k57_lit_idle_ms);
			bool k57_vdec_idle = (hakios_fuxi_vdec_is_idle == NULL) || (hakios_fuxi_vdec_is_idle() != 0);
			bool k57_cam_idle = (hakios_fuxi_camera_is_active == NULL) || (hakios_fuxi_camera_is_active() == 0);
			/* v6: Defer cpu-park until 8000ms + total_busy<35% (30s ceiling) to skip lockscreen poster burst;
			 * strictly lift cx/mx to NOM(256) via lift_cx_nom() BEFORE PSCI_CPU_OFF, then re-enter SVS below */
			if (hakios_k57_cpu_park_ready(panel_dark, k57_vdec_idle, k57_cam_idle,
			    k57_dark_ms, cpufreq_k57_park_delay_ms, total_busy) &&
			    psci_smp_k57_park_needs_park != NULL && psci_smp_k57_park_needs_park()) {
				if (os_atomic_load(&k57_rpmh_in_standby, acquire) != 0u) {
					hakios_rpmh_k57_lift_cx_nom();
				}
				if (psci_smp_k57_park_sync != NULL) {
					psci_smp_k57_park_sync(true);
				}
			}
			if (hakios_k57_rpmh_should_enter_standby(cpufreq_k57_rpmh_en != 0u, panel_dark, k57_vdec_idle, k57_cam_idle, k57_dark_ms)) {
				k57_rpmh_try_enter_standby(k57_vdec_idle, k57_cam_idle, panel_sleeping);
			} else if (!k57_vdec_idle || !k57_cam_idle) {
				hakios_rpmh_standby_ensure_awake();
				if (psci_smp_k57_park_sync != NULL) {
					psci_smp_k57_park_sync(false);
				}
			}
		} else if (cpufreq_k55_fusion != 0u) {
			uint32_t next_ddr = hakios_k55_ddr_next_vote(prev_ddr, ddr_idle_vote, ddr_game_vote,
			    panel_dark, game_or_hold, k43_ddr_cap2400,
			    boosted, anim_boosted, launch_boosted, ddr_interactive,
			    fling_active, touch_held, frame_active, ddr_launch_burst, video_ddr_min,
			    total_busy, max_busy[1], max_busy[2], temp_mc, cpufreq_k31_eco, dt_ms,
			    &ddr_hi_drop_ms, &ddr_idle_ms);
			ddr_apply_dynamic(next_ddr);
		} else if (cpufreq_k54_power != 0u) {
			uint32_t next_ddr = hakios_k54_ddr_next_vote(prev_ddr, ddr_idle_vote, ddr_game_vote,
			    panel_dark, game_or_hold, k43_ddr_cap2400,
			    boosted, anim_boosted, launch_boosted, ddr_interactive,
			    fling_active, touch_held, frame_active, ddr_launch_burst, video_ddr_min,
			    total_busy, max_busy[1], max_busy[2], temp_mc, cpufreq_k31_eco, dt_ms,
			    &ddr_hi_drop_ms, &ddr_idle_ms);
			ddr_apply_dynamic(next_ddr);
		} else if (cpufreq_k53_power != 0u) {
			uint32_t next_ddr = hakios_k53_ddr_next_vote(prev_ddr, ddr_idle_vote, ddr_game_vote,
			    panel_dark, game_or_hold, k43_ddr_cap2400,
			    boosted, anim_boosted, launch_boosted, ddr_interactive,
			    fling_active, touch_held, frame_active, ddr_launch_burst, video_ddr_min,
			    total_busy, max_busy[1], max_busy[2], temp_mc, cpufreq_k31_eco, dt_ms,
			    &ddr_hi_drop_ms, &ddr_idle_ms);
			ddr_apply_dynamic(next_ddr);
		} else if ((game_or_hold && temp_mc < 95000) ||
		    (!k43_ddr_cap2400 && (boosted || anim_boosted || launch_boosted || video_ddr_min >= 0x3fffu) && temp_mc < 88000)) {
			ddr_hi_drop_ms = 0;
			ddr_idle_ms = 0;
			ddr_apply_dynamic(ddr_game_vote);
		} else if (ddr_interactive || (fling_active && temp_mc < (cpufreq_k31_eco != 0u ? 88000 : 82000)) || ddr_launch_burst || video_ddr_min >= 0x2400u ||
		    (frame_active && (max_busy[1] >= 80u || max_busy[2] >= 80u ||
			(total_busy >= 260u && (max_busy[1] >= 70u || max_busy[2] >= 70u))))) {
			ddr_hi_drop_ms = 0;
			ddr_idle_ms = 0;
			ddr_apply_dynamic(0x2400u);
		} else if (prev_ddr > 0x2400u) {
			ddr_hi_drop_ms = 0;
			ddr_idle_ms = 0;
			ddr_apply_dynamic(0x2400u);
		} else if (prev_ddr > 0x1000u && (ddr_hi_drop_ms += dt_ms) < ((ddr_interactive || fling_active) ? 200u : 100u)) {
			ddr_idle_ms = 0;
		} else if (lit_floor_en || touch_held || fling_active || frame_active || total_busy >= 80u || max_busy[1] >= 50u || max_busy[2] >= 50u) {
			ddr_hi_drop_ms = 0;
			ddr_idle_ms = 0;
			ddr_apply_dynamic(0x1000u);
		} else if (prev_ddr > 0x1000u) {
			ddr_hi_drop_ms = 0;
			ddr_idle_ms = 0;
			ddr_apply_dynamic(0x1000u);
		} else {
			uint32_t ddr_idle_thresh_ms = panel_dark ? 50u : 200u;
			if (ddr_idle_ms < ddr_idle_thresh_ms) {
				ddr_idle_ms += dt_ms;
			}
			if (ddr_idle_ms >= ddr_idle_thresh_ms) {
				ddr_hi_drop_ms = 0;
				ddr_apply_dynamic(ddr_floor);
			}
		}

		stat_polls++;
		uint32_t cur_ddr = os_atomic_load(&ddr_cur_vote, relaxed);
		if (cur_ddr <= 0x1000u) {
			stat_ddr_lo_polls++;
		}
		const bool any_interact = boot_boost || boosted || touch_held || anim_boosted || deadline_boosted || launch_boosted || fling_active;
		if (cpufreq_k56_power != 0u) {
			if (hakios_k56_eval_idle_cadence(all_at_idle, cur_ddr, panel_dark, any_interact, frame_active, game_active, total_busy, &sleep_ms)) {
				stat_idle_polls++;
				bool k57_deep_steady = (os_atomic_load(&k57_rpmh_in_standby, relaxed) != 0u) &&
				    (psci_smp_k57_park_needs_park == NULL || !psci_smp_k57_park_needs_park());
				sleep_ms = hakios_k63_cpufreq_dark_sleep_ms(cpufreq_k57_wakeup_en != 0u,
				    cpufreq_k63_wakeups_en != 0u, panel_dark, k57_deep_steady, sleep_ms);
				sleep_ms = hakios_k63_lit_idle_sleep_ms(cpufreq_k63_lit_en != 0u, all_at_idle, cur_ddr,
				    panel_dark, any_interact, frame_active, game_active, total_busy, sleep_ms);
			}
		} else if (cpufreq_k55_fusion != 0u) {
			if (hakios_k55_eval_idle_cadence(all_at_idle, cur_ddr, panel_dark, any_interact, frame_active, game_active, total_busy, &sleep_ms)) {
				stat_idle_polls++;
			}
		} else if (cpufreq_k54_power != 0u) {
			if (hakios_k54_eval_idle_cadence(all_at_idle, cur_ddr, panel_dark, any_interact, frame_active, game_active, total_busy, &sleep_ms)) {
				stat_idle_polls++;
			}
		} else if (cpufreq_k53_power != 0u) {
			if (hakios_k53_eval_idle_cadence(all_at_idle, cur_ddr, panel_dark, any_interact, frame_active, game_active, total_busy, &sleep_ms)) {
				stat_idle_polls++;
			}
		} else if (all_at_idle && cur_ddr <= ddr_floor && !any_interact && !frame_active && !game_active) {
			stat_idle_polls++;
			sleep_ms = panel_dark ? 500u : 200u;
		} else if (any_interact || frame_active || game_active) {
			sleep_ms = 16u;
		} else {
			sleep_ms = 50u;
		}

		/* 每 60s 输出 1 行轻量遥测，透明呈现各集群频率、DDR 回落率、负载、空闲驻留率与 CLPC 帧期限触发数 */
		uint64_t stat_ns = 0;
		absolutetime_to_nanoseconds(now - stat_since, &stat_ns);
		if (stat_ns >= 60ULL * NSEC_PER_SEC) {
			uint32_t c0 = epss_khz[0][os_atomic_load(&epss_cur_row[0], relaxed)] / 1000u;
			uint32_t c1 = epss_khz[1][os_atomic_load(&epss_cur_row[1], relaxed)] / 1000u;
			uint32_t c2 = epss_khz[2][os_atomic_load(&epss_cur_row[2], relaxed)] / 1000u;
			uint32_t idle_pct = stat_polls ? (stat_idle_polls * 100u / stat_polls) : 0u;
			uint32_t ddr_lo_pct = stat_polls ? (stat_ddr_lo_polls * 100u / stat_polls) : 0u;
			int duty_cycles = os_atomic_load(&bg_duty_cycles_sysctl, relaxed);
			uint32_t dl_hits = os_atomic_load(&cpufreq_deadline_hits, relaxed);
			uint32_t dl_skip = os_atomic_load(&cpufreq_deadline_pseudo_skipped, relaxed);
			uint32_t k41_clr = os_atomic_load(&cpufreq_k41_s3d_clears, relaxed);
			uint32_t k43_3d = __atomic_exchange_n(&cpufreq_k43_3d_polls, 0u, __ATOMIC_RELAXED);
			uint32_t k43_tdp = __atomic_exchange_n(&cpufreq_k43_tdp_polls, 0u, __ATOMIC_RELAXED);
			uint32_t k43_clpc = __atomic_exchange_n(&cpufreq_k43_clpc_cap_hits, 0u, __ATOMIC_RELAXED);
			tell("cpufreq: minute: c0=%u c1=%u c2=%u MHz ddr=%#x(lo=%u%%) temp=%d.%dC busy=%u(%u/%u/%u) scales=%d idle_pct=%u%% bg_duty_cycles=%d clpc_hits=%u clpc_skip=%u k41_s3d_clr=%u k43=(3d=%u,tdp=%u,clpc_cap=%u)\n",
			    c0, c1, c2, cur_ddr, ddr_lo_pct, raw_temp_mc / 1000, (raw_temp_mc >= 0 ? (raw_temp_mc % 1000) / 100 : 0),
			    total_busy, max_busy[0], max_busy[1], max_busy[2], cpufreq_gov_scales_sysctl, idle_pct, duty_cycles, dl_hits, dl_skip, k41_clr,
			    k43_3d, k43_tdp, k43_clpc);
			{
				uint32_t p_arm = 0u, p_st = 0u, g_bw0 = 0u, g_hits = 0u, ipa_e = 0u, ipa_h = 0u;
				uint32_t pk_mask = 0u, pk_in = 0u, pk_wk = 0u, pk_err = 0u;
				uint32_t gcx_s = 0u, gcx_in = 0u, gcx_wk = 0u, gcx_err = 0u;
				uint32_t wps_m = 0u, wps_in = 0u, wps_wk = 0u;
				uint64_t p_ok = 0ULL, p_fb = 0ULL;
				if (psci_smp_k57_stats != NULL) {
					psci_smp_k57_stats(&p_arm, &p_st, &p_ok, &p_fb);
				}
				if (psci_smp_k57_park_stats != NULL) {
					psci_smp_k57_park_stats(&pk_mask, &pk_in, &pk_wk, &pk_err);
				}
				if (hakios_gpu_k57_stats != NULL) {
					hakios_gpu_k57_stats(&g_bw0, &g_hits);
				}
				if (hakios_gpu_k57_cx_stats != NULL) {
					hakios_gpu_k57_cx_stats(&gcx_s, &gcx_in, &gcx_wk, &gcx_err);
				}
				if (hakios_mpss_k57_ipa_stats != NULL) {
					hakios_mpss_k57_ipa_stats(&ipa_e, &ipa_h);
				}
				if (hakios_ath12k_k57_ps_stats != NULL) {
					hakios_ath12k_k57_ps_stats(&wps_m, &wps_in, &wps_wk);
				}
				uint32_t u_ahit = (hakios_ufshc_k57_ahit_cur != NULL) ? hakios_ufshc_k57_ahit_cur() : 0u;
				tell("r954-k57-standby: dark=%u pslp=%u lit_idle=%u rpmh_low=%u(in=%u,wk=%u,ddr=%#x,mm=%#x,acv=%u) ipa_eco=%u(hits=%u) cpu_park=(mask=%#x,in=%u,wk=%u,err=%u) psci=(arm=%u,st=%#x,ok=%llu,fb=%llu) ufs_ahit=%#x gpu_bw0=%u(hits=%u) gpu_cx=(slp=%u,in=%u,wk=%u,err=%u) wifi_ps=(m=%u,in=%u,wk=%u)\n",
				    panel_dark ? 1u : 0u, panel_sleeping ? 1u : 0u, panel_lit_idle ? 1u : 0u,
				    os_atomic_load(&k57_rpmh_in_standby, relaxed),
				    k57_rpmh_enters, k57_rpmh_wakes, cur_ddr, os_atomic_load(&ddr_k57_mm_cur_vote, relaxed),
				    ddr_k57_acv_cur ? 1u : 0u, ipa_e, ipa_h, pk_mask, pk_in, pk_wk, pk_err,
				    p_arm, p_st, (unsigned long long)p_ok, (unsigned long long)p_fb,
				    u_ahit, g_bw0, g_hits, gcx_s, gcx_in, gcx_wk, gcx_err, wps_m, wps_in, wps_wk);
			}
			cpufreq_sample_top_procs(now - stat_since, true);
			stat_since = now;
			stat_polls = 0;
			stat_idle_polls = 0;
			stat_ddr_lo_polls = 0;
		}
	}
	os_atomic_store(&cpufreq_gov_active, false, release);
}

static void
ddr_raise(void)
{
	uint32_t vote = is_fuxi_soc ? 0x2400u : 0x3fffu;

	PE_parse_boot_argn("ddr_vote", &vote, sizeof(vote));
	ddr_mc0 = cmd_db_address("MC0");
	ddr_sh0 = cmd_db_address("SH0");
	ddr_acv = cmd_db_address("ACV");
	if (ddr_mc0 == 0 || ddr_sh0 == 0 || ddr_acv == 0 || vote == 0 || vote > 0x3fff) {
		tell("ddr: no vote (MC0 %#x, SH0 %#x, ACV %#x, vote %u)\n", ddr_mc0, ddr_sh0, ddr_acv, vote);
		return;
	}
	ddr_rsc = ml_io_map(rsc_phys_addr(), RSC_SIZE);
	ddr_voted = ddr_vote(vote);
	uint32_t init_ddr = ddr_voted ? vote : 0u;
	os_atomic_store(&ddr_cur_vote, init_ddr, release);
	cpufreq_ddr_vote_sysctl = (int)init_ddr;
	tell("ddr: memory bandwidth vote %u on MC0 (%#x) and SH0 (%#x) ACV (%#x)%s\n", vote, ddr_mc0, ddr_sh0, ddr_acv,
	    ddr_voted ? "" : ": FAILED");

	/* SM8550 NoC BCM 带宽初始化并保存地址供动态节能降压使用 */
	if (is_fuxi_soc && ddr_voted) {
		static const char *const extra_names[] = { "SN0", "CN0", "MM0", "MM1" };
		uint32_t vals[4] = { 0 };
		unsigned n = 0;

		for (unsigned i = 0; i < 4; i++) {
			uint32_t a = cmd_db_address(extra_names[i]);
			if (a != 0) {
				ddr_extra_addrs[n] = a;
				vals[n] = BCM_VOTE(vote, vote);
				n++;
			}
		}
		ddr_extra_count = n;
		if (n > 0) {
			bool ex_ok = ddr_rpmh_write(ddr_extra_addrs, vals, n);
			tell("ddr: fuxi dynamic-bw init vote %u on %u extra NoC BCMs (SN0/CN0/MM0/MM1): %s\n",
			    vote, n, ex_ok ? "OK" : "FAILED");
		}
	}
}

/* On the way back to the loader (osfmk/arm64/loader_return.c: loader_return(), whatever the reason; the other processors are stopped) */
void hakios_ddr_quiesce(void);

/*
 * r894 K33A-DDR-ExtraNoC-Quiesce: symmetrically restore SM8550 extra NoC BCMs
 * (SN0/CN0/MM0/MM1) alongside MC0/SH0 on return to UEFI so DWC3/USB on System/Config
 * NoC never inherits a stale dynamic-idle vote. Kill-switch: ddr_quiesce_extra=0.
 */
void
hakios_ddr_quiesce(void)
{
	os_atomic_store(&cpufreq_gov_stop, true, relaxed);
	if (psci_smp_k57_park_quiesce != NULL) {
		psci_smp_k57_park_quiesce();
	}
	hakios_rpmh_standby_ensure_awake();
	if (ddr_voted && ddr_acv != 0 && !ddr_k57_acv_cur) {
		uint32_t acv_addr = ddr_acv;
		uint32_t acv_val = BCM_VOTE(0, BCM_ACV_APPS);
		if (ddr_rpmh_write(&acv_addr, &acv_val, 1)) {
			ddr_k57_acv_cur = true;
		}
	}
	uint32_t address[2] = { ddr_mc0, ddr_sh0 };
	uint32_t rest = DDR_REST, data[2];
	uint32_t quiesce_extra = 1u;
	unsigned extra_n = 0u;
	bool done, ex_done = true;

	if (!ddr_voted) {
		return;
	}
	ddr_voted = false;
	PE_parse_boot_argn("ddr_rest", &rest, sizeof(rest));
	PE_parse_boot_argn("ddr_quiesce_extra", &quiesce_extra, sizeof(quiesce_extra));
	rest = MIN(rest, 0x3fff);
	data[0] = data[1] = rest != 0 ? BCM_VOTE(rest, rest) : BCM_COMMIT;     /* 0: no request */
	done = ddr_rpmh_write(address, data, 2);
	if (quiesce_extra != 0u && ddr_extra_count > 0u && ddr_extra_count <= 4u) {
		uint32_t ex_data[4];
		uint32_t ex_vote = rest != 0 ? BCM_VOTE(rest, rest) : BCM_COMMIT;
		extra_n = ddr_extra_count;
		for (unsigned i = 0; i < extra_n; i++) {
			ex_data[i] = ex_vote;
		}
		ex_done = ddr_rpmh_write(ddr_extra_addrs, ex_data, extra_n);
	}
	os_atomic_store(&ddr_cur_vote, rest, release);
	cpufreq_ddr_vote_sysctl = (int)rest;
	tell("ddr: memory bandwidth vote %u for the loader: %s (gov_scales=%d, k33_extra=%u:%s)\n",
	    rest, done ? "done" : "FAILED", cpufreq_gov_scales_sysctl,
	    extra_n, (extra_n == 0u) ? "skip" : (ex_done ? "done" : "FAILED"));
}

/*
 * 后台保活进程（QQ/WeChat/TIM）安全占空比脉冲门控（等价 3% 非整秒错相 SFI）：
 * - 退后台 1.2s 宽限期后，每 780ms 放行 23ms / task_pidsuspend 757ms，打破 1.000s 定时器谐振，
 *   将多核并发后台 QQ 稳态进一步压低，同时确保 NTKernel 私聊收包 + DND 4 项掩码 <0.76s 瞬达；
 * - 严格使用 bg_duty_lock + duty_suspended 布尔位成对守恒 task_pidsuspend / task_pidresume，绝不卡死 QQ。
 */
#define BG_DUTY_MAX_SLOTS       8u
#define BG_DUTY_GRACE_MS        1200u
#define BG_DUTY_PERIOD_MS       780u

static LCK_GRP_DECLARE(cpufreq_lck_grp, "hakios.cpufreq");
static LCK_MTX_DECLARE(bg_duty_lock, &cpufreq_lck_grp);
static uint32_t bg_duty_wake;

SYSCTL_INT(_kern_hakios, OID_AUTO, bg_duty_pct, CTLFLAG_RW | CTLFLAG_LOCKED, &bg_duty_pct_sysctl, 0,
    "duty cycle percentage for bg-keepalive processes (0 disables)");
SYSCTL_INT(_kern_hakios, OID_AUTO, bg_duty_cycles, CTLFLAG_RD | CTLFLAG_LOCKED, &bg_duty_cycles_sysctl, 0,
    "number of bg-keepalive duty-cycle suspend pulses");

struct bg_duty_slot {
	bool in_use;
	int pid;
	uint64_t enter_abs;
	bool duty_suspended;
};

static struct bg_duty_slot bg_duty_slots[BG_DUTY_MAX_SLOTS] __unused;

SYSCTL_INT(_kern_hakios, OID_AUTO, bg_freeze_en, CTLFLAG_RW | CTLFLAG_LOCKED, &k46_bg_freeze_en_sysctl, 0,
    "R939 K50 micro-pulse 200ms/12ms third-party background freeze enable (0 disables and thaws all)");
SYSCTL_INT(_kern_hakios, OID_AUTO, bg_freeze_grace_ms, CTLFLAG_RW | CTLFLAG_LOCKED, &k46_bg_freeze_grace_ms_sysctl, 0,
    "R939 K50 background freeze grace window in ms (default 4500)");
SYSCTL_INT(_kern_hakios, OID_AUTO, bg_freeze_cnt, CTLFLAG_RD | CTLFLAG_LOCKED, &k46_bg_freeze_cnt_sysctl, 0,
    "R939 K50 total initial background SFI freezes executed");
SYSCTL_INT(_kern_hakios, OID_AUTO, bg_thaw_cnt, CTLFLAG_RD | CTLFLAG_LOCKED, &k46_bg_thaw_cnt_sysctl, 0,
    "R939 K50 total background SFI thaws executed");

static inline uint64_t HAKIOS_R939_NOFP
k46_now_ms(void)
{
	uint64_t ns = 0ULL;
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / 1000000ULL;
}

static inline bool HAKIOS_R939_NOFP
k46_is_enabled(void)
{
	return hakios_k50_all_killswitches_on(
	    os_atomic_load(&hakios_r939_k50, relaxed),
	    os_atomic_load(&hakios_r933_sfi, relaxed),
	    os_atomic_load(&cpufreq_k46_bg_freeze, relaxed),
	    os_atomic_load(&hakios_k47_bgfreeze, relaxed),
	    os_atomic_load(&hakios_bg_freeze, relaxed),
	    os_atomic_load(&k46_bg_freeze_en_sysctl, relaxed));
}

static inline uint32_t HAKIOS_R939_NOFP
k46_grace_ms(void)
{
	int g = os_atomic_load(&k46_bg_freeze_grace_ms_sysctl, relaxed);
	if (g < 500) {
		g = (int)HAKIOS_K50_GRACE_MS;
	} else if (g > 60000) {
		g = 60000;
	}
	return (uint32_t)g;
}

static inline void HAKIOS_R939_NOFP
k50_sync_active_slots_locked(void)
{
	uint64_t mask = 0ULL;
	int32_t cnt = 0;
	for (uint32_t i = 0u; i < HAKIOS_K50_BG_MAX_SLOTS; i++) {
		const int32_t p = k50_bg_state.bg_slots[i].pid;
		if (p > 1) {
			mask |= (1ULL << ((uint32_t)p & 63u));
			cnt++;
		}
	}
	os_atomic_store(&k50_active_bg_pid_mask, mask, relaxed);
	os_atomic_store(&k50_active_bg_slots_cnt, cnt, relaxed);
}

/* Strictly unlocked task_pidresume helper: NEVER called while holding bg_duty_lock */
static void
k46_resume_pid_unlocked(int32_t pid)
{
	if (pid <= 1) {
		return;
	}
	proc_t p = proc_find((int)pid);
	if (p != PROC_NULL) {
		task_t t = proc_task(p);
		if (t != TASK_NULL) {
			task_reference(t);
		}
		proc_rele(p);
		if (t != TASK_NULL) {
			(void)task_pidresume(t);
			task_deallocate(t);
		}
	}
}

void __attribute__((noinline)) HAKIOS_R939_NOFP
hakios_k46_note_third_party_pid(int pid, const char *comm, uint32_t uid)
{
	if (pid <= 1 || !hakios_k50_is_eligible_third_party(uid, comm, NULL, true)) {
		return;
	}
	const uint64_t now = k46_now_ms();
	char reg_comm[HAKIOS_K50_COMM_LEN];
	hakios_k50_copy_comm(reg_comm, comm);
	bool do_log = false;
	lck_mtx_lock(&bg_duty_lock);
	const bool was_present = (hakios_k50_find_tp_reg(&k50_bg_state, (int32_t)pid) >= 0);
	const uint64_t gid = ++k47_gen_seq;
	const int32_t slot = hakios_k50_tp_register(&k50_bg_state, (int32_t)pid, gid, reg_comm, true, false, now);
	if (slot >= 0) {
		do_log = hakios_k48_should_log_new_tp_reg(was_present, &k48_tp_reg_log_cnt, HAKIOS_K48_REG_LOG_CAP);
	}
	lck_mtx_unlock(&bg_duty_lock);
	if (do_log) {
		tell("hakios: k48-tp-reg: %s(pid=%d) uid=%u\n", reg_comm[0] ? reg_comm : "?", pid, uid);
	}
	thread_wakeup((event_t)&bg_duty_wake);
}

static void __attribute__((noinline))
k47_fg_switch_sync(int prev_fg, int new_fg)
{
	(void)prev_fg;
	if (new_fg <= 1) {
		return;
	}
	if (hakios_sched_k54_clear_bg_ecore_pid != NULL) {
		hakios_sched_k54_clear_bg_ecore_pid((int32_t)new_fg);
	}
	const uint64_t now = k46_now_ms();
	int32_t thaw_pid = 0;
	bool was_sfi = false;
	char thaw_comm[HAKIOS_K50_COMM_LEN];
	thaw_comm[0] = '\0';
	lck_mtx_lock(&bg_duty_lock);
	int32_t bidx = hakios_k50_find_bg_slot(&k50_bg_state, (int32_t)new_fg);
	if (bidx >= 0) {
		hakios_k50_copy_comm(thaw_comm, k50_bg_state.bg_slots[(uint32_t)bidx].comm);
	}
	const bool need_thaw = hakios_k50_note_fg_promote(
	    &k50_bg_state, (int32_t)new_fg, now, &thaw_pid, &was_sfi);
	k50_sync_active_slots_locked();
	lck_mtx_unlock(&bg_duty_lock);
	if (need_thaw && thaw_pid > 1) {
		k46_resume_pid_unlocked(thaw_pid);
		os_atomic_inc(&k46_bg_thaw_cnt_sysctl, relaxed);
		tell("hakios: k46-bg-freeze: thawed %s(pid=%d) reason=fg_switch\n", thaw_comm[0] ? thaw_comm : "?", (int)thaw_pid);
	} else if (was_sfi) {
		os_atomic_inc(&k46_bg_thaw_cnt_sysctl, relaxed);
		tell("hakios: k46-bg-freeze: thawed %s(pid=%d) reason=fg_switch\n", thaw_comm[0] ? thaw_comm : "?", new_fg);
	}
}

static void
k47_bg_enter_with_src(int pid, uint32_t src_bit)
{
	if (pid <= 1 || !k46_is_enabled()) {
		return;
	}
	if (pid == os_atomic_load(&cpufreq_fg_app_pid, relaxed)) {
		return;
	}
	bool is_dbg = false;
	bool is_gd = false;
	proc_t pp = proc_find(pid);
	if (pp != PROC_NULL && !proc_exiting(pp)) {
		task_t pt = proc_task(pp);
		if (pt != TASK_NULL) {
			is_dbg = (proc_get_effective_task_policy(pt, TASK_POLICY_DARWIN_BG) != 0);
			is_gd = (task_is_gpu_denied(pt) != 0);
		}
	}
	if (pp != PROC_NULL) {
		proc_rele(pp);
	}
	if (!is_dbg || !is_gd) {
		return;
	}
	const uint64_t now = k46_now_ms();
	const bool audio_act = (hakios_fuxi_audio_is_active != NULL && hakios_fuxi_audio_is_active());
	bool woke = false;
	lck_mtx_lock(&bg_duty_lock);
	if (hakios_k50_bg_enter_checked(&k50_bg_state, (int32_t)pid,
	    true, true, audio_act, src_bit, now, NULL) >= 0) {
		k50_sync_active_slots_locked();
		woke = true;
	}
	lck_mtx_unlock(&bg_duty_lock);
	if (woke) {
		thread_wakeup((event_t)&bg_duty_wake);
	}
}

void __attribute__((noinline))
hakios_k47_bg_demote_pid(int pid)
{
	if (pid <= 1) {
		return;
	}
	(void)os_atomic_cmpxchg(&cpufreq_fg_app_pid, pid, 0, relaxed);
	lck_mtx_lock(&bg_duty_lock);
	if (k50_bg_state.current_fg_pid == (int32_t)pid) {
		k50_bg_state.current_fg_pid = 0;
	}
	lck_mtx_unlock(&bg_duty_lock);
	thread_wakeup((event_t)&bg_duty_wake);
}

void __attribute__((noinline))
hakios_k46_bg_enter_pid(int pid)
{
	k47_bg_enter_with_src(pid, HAKIOS_K47_SRC_GPU_DENIED_CB);
}

void __attribute__((noinline))
hakios_k46_bg_thaw_pid(int pid)
{
	if (pid <= 1) {
		return;
	}
	char comm_buf[HAKIOS_K50_COMM_LEN];
	comm_buf[0] = '\0';
	bool was_sfi = false;
	lck_mtx_lock(&bg_duty_lock);
	int32_t idx = hakios_k50_find_bg_slot(&k50_bg_state, (int32_t)pid);
	if (idx >= 0) {
		hakios_k50_copy_comm(comm_buf, k50_bg_state.bg_slots[(uint32_t)idx].comm);
	}
	const bool need_resume = hakios_k50_on_foreground_or_resume(&k50_bg_state, (int32_t)pid, &was_sfi);
	k50_sync_active_slots_locked();
	lck_mtx_unlock(&bg_duty_lock);
	if (need_resume) {
		k46_resume_pid_unlocked((int32_t)pid);
		os_atomic_inc(&k46_bg_thaw_cnt_sysctl, relaxed);
		tell("hakios: k46-bg-freeze: thawed %s(pid=%d) reason=fg_or_resume\n", comm_buf[0] ? comm_buf : "?", pid);
	} else if (was_sfi) {
		os_atomic_inc(&k46_bg_thaw_cnt_sysctl, relaxed);
		tell("hakios: k46-bg-freeze: thawed %s(pid=%d) reason=fg_or_resume\n", comm_buf[0] ? comm_buf : "?", pid);
	}
}

/* R939-K50: O(1) lock-free Bloom-filtered fast-path thaw for GPU !is_denied submit */
void __attribute__((noinline)) HAKIOS_R939_NOFP
hakios_k50_bg_fast_thaw_if_tracked(int pid)
{
	if (pid <= 1) {
		return;
	}
	if (hakios_sched_k54_clear_bg_ecore_pid != NULL) {
		hakios_sched_k54_clear_bg_ecore_pid((int32_t)pid);
	}
	const uint64_t mask = os_atomic_load(&k50_active_bg_pid_mask, relaxed);
	if ((mask & (1ULL << ((uint32_t)pid & 63u))) == 0ULL) {
		return;
	}
	hakios_k46_bg_thaw_pid(pid);
}

/* Called unlocked from vm_unix.c pid_suspend(): transfer K50 hw_suspended hold cleanly */
bool __attribute__((noinline))
hakios_k46_bg_claim_freeze(int pid)
{
	if (pid <= 1) {
		return false;
	}
	lck_mtx_lock(&bg_duty_lock);
	const bool owned = hakios_k50_on_foreground_or_resume(&k50_bg_state, (int32_t)pid, NULL);
	k50_sync_active_slots_locked();
	lck_mtx_unlock(&bg_duty_lock);
	return owned;
}

/* Called unlocked from vm_unix.c pid_resume() right before task_pidresume(target) */
void __attribute__((noinline))
hakios_k46_bg_on_sys_resume(int pid)
{
	if (pid <= 1) {
		return;
	}
	bool was_sfi = false;
	lck_mtx_lock(&bg_duty_lock);
	const bool was_hw = hakios_k50_on_foreground_or_resume(&k50_bg_state, (int32_t)pid, &was_sfi);
	k50_sync_active_slots_locked();
	lck_mtx_unlock(&bg_duty_lock);
	if (was_hw || was_sfi) {
		os_atomic_inc(&k46_bg_thaw_cnt_sysctl, relaxed);
	}
}

void __attribute__((noinline))
hakios_k46_bg_on_exit(int pid)
{
	if (pid <= 1) {
		return;
	}
	(void)os_atomic_cmpxchg(&cpufreq_fg_app_pid, pid, 0, relaxed);
	lck_mtx_lock(&bg_duty_lock);
	(void)hakios_k50_on_proc_exit(&k50_bg_state, (int32_t)pid);
	k50_sync_active_slots_locked();
	lck_mtx_unlock(&bg_duty_lock);
}

static void
bg_duty_release_all(void)
{
	int32_t k50_pids[HAKIOS_K50_BG_MAX_SLOTS];
	lck_mtx_lock(&bg_duty_lock);
	const uint32_t n_k50 = hakios_k50_thaw_all_collect(
	    &k50_bg_state, k50_pids, HAKIOS_K50_BG_MAX_SLOTS, true);
	k50_sync_active_slots_locked();
	lck_mtx_unlock(&bg_duty_lock);
	for (uint32_t i = 0u; i < n_k50; i++) {
		k46_resume_pid_unlocked(k50_pids[i]);
		os_atomic_inc(&k46_bg_thaw_cnt_sysctl, relaxed);
	}
}

/* R939-K50: legacy bg_duty_slots retired (#2606); ONLY eligible registered 3P apps enter K50 */
static void
bg_duty_enter(int pid)
{
	if (pid <= 0 || !k46_is_enabled()) {
		return;
	}
	lck_mtx_lock(&bg_duty_lock);
	const int32_t ridx = hakios_k50_find_tp_reg(&k50_bg_state, (int32_t)pid);
	const bool is_tp = (ridx >= 0 && k50_bg_state.tp_reg[(uint32_t)ridx].is_third_party &&
	    !k50_bg_state.tp_reg[(uint32_t)ridx].is_system_exempt);
	lck_mtx_unlock(&bg_duty_lock);
	if (is_tp) {
		k47_bg_enter_with_src(pid, HAKIOS_K47_SRC_PID_SUSPEND);
	}
}

static void
bg_duty_leave(int pid)
{
	if (pid <= 0) {
		return;
	}
	hakios_k46_bg_thaw_pid(pid);
}

static void
bg_duty_thread(void *arg __unused, wait_result_t wr __unused)
{
	bool run_phase = true;

	while (!os_atomic_load(&cpufreq_gov_stop, relaxed)) {
		uint64_t now = mach_absolute_time();
		int pct = bg_duty_pct_sysctl;
		bool any_in_use = false;
		bool any_pulsing = false;

		if (pct > 0) {
			if (pct < 2) pct = 2;
			else if (pct > 50) pct = 50;
		}

		(void)now;
		(void)pct;
		(void)any_in_use;
		(void)any_pulsing;
		/* R939-K50: legacy lock-held bg_duty_slots loop RETIRED (#2606); 100% unlocked 200ms/12ms micro-pulse */
		static int32_t k47_patrol_pids[HAKIOS_K50_TP_REG_MAX];
		static uint8_t k47_patrol_flags[HAKIOS_K50_TP_REG_MAX];
		uint32_t n_k47_patrol = 0u;
		bool k47_has_tp_reg = false;
		const uint64_t k46_ms = k46_now_ms();
		const bool k46_en = k46_is_enabled();
		const bool k47_do_patrol = k46_en &&
		    (k47_last_patrol_ms == 0ULL || k46_ms < k47_last_patrol_ms ||
		     (k46_ms - k47_last_patrol_ms) >= (uint64_t)HAKIOS_K50_PATROL_MS);
		lck_mtx_lock(&bg_duty_lock);
		for (uint32_t i = 0u; i < HAKIOS_K50_TP_REG_MAX; i++) {
			if (k50_bg_state.tp_reg[i].in_use && k50_bg_state.tp_reg[i].is_third_party &&
			    !k50_bg_state.tp_reg[i].is_system_exempt) {
				k47_has_tp_reg = true;
				if (k47_do_patrol && n_k47_patrol < HAKIOS_K50_TP_REG_MAX) {
					k47_patrol_pids[n_k47_patrol++] = k50_bg_state.tp_reg[i].pid;
				}
			}
		}
		lck_mtx_unlock(&bg_duty_lock);

		/* Execute 200ms DARWIN_BG + GPU_DENIED patrol strictly UNLOCKED */
		if (k47_do_patrol) {
			k47_last_patrol_ms = k46_ms;
			for (uint32_t i = 0u; i < n_k47_patrol; i++) {
				uint8_t fl = 0u;
				proc_t pp = proc_find((int)k47_patrol_pids[i]);
				if (pp != PROC_NULL && !proc_exiting(pp)) {
					fl |= 1u; /* alive */
					task_t pt = proc_task(pp);
					if (pt != TASK_NULL) {
						const bool is_gd = (task_is_gpu_denied(pt) != 0);
						const bool is_dbg = (proc_get_effective_task_policy(pt, TASK_POLICY_DARWIN_BG) != 0);
						if (is_gd) {
							fl |= 2u; /* gpu_denied */
						}
						if (is_dbg) {
							fl |= 4u; /* darwin_bg */
						}
						if (is_gd && is_dbg) {
							(void)os_atomic_cmpxchg(&cpufreq_fg_app_pid, (int)k47_patrol_pids[i], 0, relaxed);
						}
					}
				}
				if (pp != PROC_NULL) {
					proc_rele(pp);
				}
				k47_patrol_flags[i] = fl;
			}
			if (hakios_sched_k54_set_bg_ecore_pids != NULL) {
				int32_t k54_ecore_pids[HAKIOS_K54_BG_ECORE_MAX_PIDS];
				uint32_t n_k54_ecore = 0u;
				const int32_t cur_fg_now = (int32_t)os_atomic_load(&cpufreq_fg_app_pid, relaxed);
				for (uint32_t i = 0u; i < n_k47_patrol && n_k54_ecore < HAKIOS_K54_BG_ECORE_MAX_PIDS; i++) {
					const uint8_t fl = k47_patrol_flags[i];
					const int32_t ppid = k47_patrol_pids[i];
					/* Confine any alive hidden (gpu_denied) 3P app != FG to 3xA510 (non-RT only; RT audio untouched!) */
					if ((fl & 1u) != 0u && (fl & 2u) != 0u && ppid > 1 && ppid != cur_fg_now) {
						k54_ecore_pids[n_k54_ecore++] = ppid;
					}
				}
				hakios_sched_k54_set_bg_ecore_pids(k54_ecore_pids, n_k54_ecore);
			}
		}

		/* Commit patrol results & evaluate K50 200ms/12ms micro-pulse bg_slots */
		static int32_t k46_freeze_pids[HAKIOS_K50_BG_MAX_SLOTS];
		static uint64_t k47_freeze_gens[HAKIOS_K50_BG_MAX_SLOTS];
		static uint8_t k49_freeze_is_init[HAKIOS_K50_BG_MAX_SLOTS];
		static char k46_freeze_comms[HAKIOS_K50_BG_MAX_SLOTS][HAKIOS_K50_COMM_LEN];
		uint32_t n_k46_freeze = 0u;
		static int32_t k46_thaw_pids[HAKIOS_K50_BG_MAX_SLOTS];
		static uint8_t k49_thaw_need_res[HAKIOS_K50_BG_MAX_SLOTS];
		static char k46_thaw_comms[HAKIOS_K50_BG_MAX_SLOTS][HAKIOS_K50_COMM_LEN];
		uint32_t n_k46_thaw = 0u;
		static int32_t k49_pulse_res_pids[HAKIOS_K50_BG_MAX_SLOTS];
		uint32_t n_k49_pulse_res = 0u;
		const bool k46_audio = (hakios_fuxi_audio_is_active != NULL && hakios_fuxi_audio_is_active());
		const uint32_t k46_grace = k46_grace_ms();
		const int32_t k46_fg = (int32_t)os_atomic_load(&cpufreq_fg_app_pid, relaxed);
		lck_mtx_lock(&bg_duty_lock);
		if (k47_do_patrol) {
			for (uint32_t i = 0u; i < n_k47_patrol; i++) {
				const int32_t ppid = k47_patrol_pids[i];
				const uint8_t fl = k47_patrol_flags[i];
				if ((fl & 1u) == 0u) {
					(void)hakios_k50_on_proc_exit(&k50_bg_state, ppid);
					continue;
				}
				const bool is_gd = ((fl & 2u) != 0u);
				const bool is_dbg = ((fl & 4u) != 0u);
				if (is_gd && is_dbg && k50_bg_state.current_fg_pid == ppid) {
					k50_bg_state.current_fg_pid = 0;
				}
				const int32_t eff_fg = (is_gd && is_dbg && k46_fg == ppid) ? 0 : k46_fg;
				char pcomm[HAKIOS_K50_COMM_LEN];
				pcomm[0] = '\0';
				int32_t pb = hakios_k50_find_bg_slot(&k50_bg_state, ppid);
				if (pb >= 0) {
					hakios_k50_copy_comm(pcomm, k50_bg_state.bg_slots[(uint32_t)pb].comm);
				}
				const hakios_k50_patrol_result_t pr = hakios_k50_patrol_candidate(
				    &k50_bg_state, ppid, is_dbg, is_gd, eff_fg, k46_audio, k46_ms);
				if ((pr == HAKIOS_K50_PATROL_NEED_THAW || pr == HAKIOS_K50_PATROL_CLEARED_BREATHE) &&
				    n_k46_thaw < HAKIOS_K50_BG_MAX_SLOTS) {
					k46_thaw_pids[n_k46_thaw] = ppid;
					k49_thaw_need_res[n_k46_thaw] = (pr == HAKIOS_K50_PATROL_NEED_THAW) ? 1u : 0u;
					hakios_k50_copy_comm(k46_thaw_comms[n_k46_thaw], pcomm[0] ? pcomm : "?");
					n_k46_thaw++;
				}
			}
		}
		for (uint32_t i = 0u; i < HAKIOS_K50_BG_MAX_SLOTS; i++) {
			hakios_k50_bg_slot_t *ks = &k50_bg_state.bg_slots[i];
			if (!ks->in_use) {
				continue;
			}
			const uint32_t k55_slot_grace = (cpufreq_k55_fusion != 0u)
			    ? hakios_k55_effective_slot_grace_ms(ks->is_audio_app, ks->audio_active_hint, k46_grace)
			    : k46_grace;
			const bool k57_sfi_dark = (hakios_fb_panel_is_dark != NULL) && (hakios_fb_panel_is_dark() != 0);
			const uint32_t k57_sfi_susp_ms = hakios_k63_sfi_suspend_ms(cpufreq_k57_wakeup_en != 0u, cpufreq_k63_wakeups_en != 0u, k57_sfi_dark, HAKIOS_K50_SFI_SUSPEND_MS);
			const hakios_k50_action_t act = hakios_k50_tick_eval_slot(
			    ks, k46_ms, k46_fg, k46_audio, k46_en, k55_slot_grace,
			    k57_sfi_susp_ms, HAKIOS_K50_SFI_BREATHE_MS);
			if (act == HAKIOS_K50_ACT_THAW_EXIT) {
				const bool clear_sl = (!k46_en || (k46_fg > 0 && ks->pid == k46_fg));
				const int32_t tpid = ks->pid;
				char tcomm[HAKIOS_K50_COMM_LEN];
				hakios_k50_copy_comm(tcomm, ks->comm);
				const bool need_res = hakios_k50_commit_thaw_exit(&k50_bg_state, ks, clear_sl);
				if (n_k46_thaw < HAKIOS_K50_BG_MAX_SLOTS) {
					k46_thaw_pids[n_k46_thaw] = tpid;
					k49_thaw_need_res[n_k46_thaw] = need_res ? 1u : 0u;
					hakios_k50_copy_comm(k46_thaw_comms[n_k46_thaw], tcomm[0] ? tcomm : "?");
					n_k46_thaw++;
				}
			} else if (act == HAKIOS_K50_ACT_SFI_PULSE_RESUME) {
				const int32_t ppid = ks->pid;
				if (hakios_k50_commit_pulse_resume(&k50_bg_state, ks, k46_ms) &&
				    n_k49_pulse_res < HAKIOS_K50_BG_MAX_SLOTS) {
					k49_pulse_res_pids[n_k49_pulse_res++] = ppid;
				}
			} else if (act == HAKIOS_K50_ACT_FREEZE_INITIAL || act == HAKIOS_K50_ACT_SFI_PULSE_SUSPEND) {
				if (n_k46_freeze < HAKIOS_K50_BG_MAX_SLOTS) {
					k46_freeze_pids[n_k46_freeze] = ks->pid;
					k47_freeze_gens[n_k46_freeze] = ks->gen_id;
					k49_freeze_is_init[n_k46_freeze] = (act == HAKIOS_K50_ACT_FREEZE_INITIAL) ? 1u : 0u;
					hakios_k50_copy_comm(k46_freeze_comms[n_k46_freeze], ks->comm);
					n_k46_freeze++;
				}
			} else if (act == HAKIOS_K50_ACT_EXEMPT_AUDIO) {
				k50_bg_state.audio_exempt_count++;
			}
		}
		k50_sync_active_slots_locked();
		const bool k57_sfi_dark_w1 = (hakios_fb_panel_is_dark != NULL) && (hakios_fb_panel_is_dark() != 0);
		uint32_t k50_wait_ms = hakios_k63_sfi_wait_ms(cpufreq_k57_wakeup_en != 0u, cpufreq_k63_wakeups_en != 0u, k57_sfi_dark_w1,
		    hakios_k50_next_wait_ms(&k50_bg_state, k46_en, k47_has_tp_reg));
		lck_mtx_unlock(&bg_duty_lock);

		/* Execute K50 full thaw exits strictly UNLOCKED */
		for (uint32_t i = 0u; i < n_k46_thaw; i++) {
			if (k49_thaw_need_res[i] != 0u) {
				k46_resume_pid_unlocked(k46_thaw_pids[i]);
			}
			os_atomic_inc(&k46_bg_thaw_cnt_sysctl, relaxed);
			tell("hakios: k46-bg-freeze: thawed %s(pid=%d) reason=tick\n", k46_thaw_comms[i], (int)k46_thaw_pids[i]);
		}
		/* Execute K50 silent 12ms micro-pulse resumes strictly UNLOCKED (0 serial log) */
		for (uint32_t i = 0u; i < n_k49_pulse_res; i++) {
			k46_resume_pid_unlocked(k49_pulse_res_pids[i]);
		}
		/* Execute K50 initial freezes & 200ms re-suspends strictly UNLOCKED with #2606 rollback */
		for (uint32_t i = 0u; i < n_k46_freeze; i++) {
			const int32_t fpid = k46_freeze_pids[i];
			const uint64_t fgen = k47_freeze_gens[i];
			const bool is_init = (k49_freeze_is_init[i] != 0u);
			proc_t fp = proc_find((int)fpid);
			if (fp == PROC_NULL || proc_exiting(fp)) {
				if (fp != PROC_NULL) {
					proc_rele(fp);
				}
				hakios_k46_bg_on_exit((int)fpid);
				continue;
			}
			task_t ft = proc_task(fp);
			if (ft != TASK_NULL) {
				task_reference(ft);
			}
			proc_rele(fp);
			if (ft == TASK_NULL) {
				continue;
			}
			const kern_return_t kr = task_pidsuspend(ft);
			if (kr == KERN_SUCCESS) {
				const bool audio_after = (hakios_fuxi_audio_is_active != NULL && hakios_fuxi_audio_is_active());
				const uint64_t commit_ms = k46_now_ms();
				lck_mtx_lock(&bg_duty_lock);
				const int32_t cur_fg = (int32_t)os_atomic_load(&cpufreq_fg_app_pid, relaxed);
				const bool committed = hakios_k50_verify_post_suspend_commit(
				    &k50_bg_state, fpid, fgen, is_init, cur_fg, audio_after, k46_is_enabled(), commit_ms);
				k50_sync_active_slots_locked();
				const bool k57_sfi_dark_w2 = (hakios_fb_panel_is_dark != NULL) && (hakios_fb_panel_is_dark() != 0);
				k50_wait_ms = hakios_k63_sfi_wait_ms(cpufreq_k57_wakeup_en != 0u, cpufreq_k63_wakeups_en != 0u, k57_sfi_dark_w2,
				    hakios_k50_next_wait_ms(&k50_bg_state, k46_en, k47_has_tp_reg));
				lck_mtx_unlock(&bg_duty_lock);
				if (!committed) {
					(void)task_pidresume(ft);
					tell("hakios: k46-bg-freeze: rollback-thaw %s(pid=%d)\n", k46_freeze_comms[i], (int)fpid);
				} else if (is_init) {
					os_atomic_inc(&k46_bg_freeze_cnt_sysctl, relaxed);
					tell("hakios: k46-bg-freeze: froze %s(pid=%d) grace=%ums\n", k46_freeze_comms[i], (int)fpid, k46_grace);
				}
			}
			task_deallocate(ft);
		}

		if (os_atomic_load(&cpufreq_gov_stop, relaxed)) {
			break;
		}
		if (k50_wait_ms == 0u) {
			run_phase = true;
			assert_wait((event_t)&bg_duty_wake, THREAD_UNINT);
		} else {
			uint32_t wait_ms = k50_wait_ms;
			if (any_pulsing && pct > 0) {
				uint32_t run_ms = (BG_DUTY_PERIOD_MS * (uint32_t)pct) / 100u;
				if (run_ms < 10u) run_ms = 10u;
				uint32_t susp_ms = (BG_DUTY_PERIOD_MS > run_ms) ? (BG_DUTY_PERIOD_MS - run_ms) : 20u;
				wait_ms = run_phase ? run_ms : susp_ms;
				run_phase = !run_phase;
			} else {
				run_phase = true;
			}
			uint64_t deadline;
			clock_interval_to_deadline(wait_ms, NSEC_PER_MSEC, &deadline);
			assert_wait_deadline((event_t)&bg_duty_wake, THREAD_UNINT, deadline);
		}
		if (os_atomic_load(&cpufreq_gov_stop, relaxed)) {
			clear_wait(current_thread(), THREAD_AWAKENED);
			break;
		}
		thread_block(THREAD_CONTINUE_NULL);
	}
	bg_duty_release_all();
}

void
hakios_cpufreq_init(void)
{
	const ml_topology_info_t *topology = ml_get_topology_info();
	uint32_t enabled = 0, membench = 0, cores[EPSS_DOMAINS] = { 0 }, before, here;

	is_fuxi_soc = detect_fuxi_soc();
	load_start();
	enabled = 2;
	PE_parse_boot_argn("ddr", &enabled, sizeof(enabled));
	if (enabled == 1) {
		ddr_look();
		ddr_slots();
	} else if (enabled == 2 && (is_fuxi_soc || cpufreq_wanted())) {
		ddr_raise();
	}
	if (!cpufreq_wanted()) {
		return;
	}
	for (unsigned int i = 0; i < topology->num_cpus; i++) {
		cores[domain_of(topology->cpus[i].phys_id)]++;
	}
	/* (whichever core this thread happens to be on, and stays on or not: it only goes to the log) */
	here = (uint32_t)(__builtin_arm_rsr64("MPIDR_EL1") >> 8) & 0xff;
	before = loop_speed();
	for (uint32_t domain = 0; domain < EPSS_DOMAINS; domain++) {
		if (cores[domain] != 0) {
			raise_domain(domain, cores[domain]);
		}
	}
	delay_for_interval(5, NSEC_PER_MSEC);
	tell("cpufreq: on core %u a loop ran at %u, now at %u\n", here, before, loop_speed());
	if (is_fuxi_soc) {
		hakios_bg_duty_enter_fn = bg_duty_enter;
		hakios_bg_duty_leave_fn = bg_duty_leave;
		hakios_launch_boost_fn = hakios_cpufreq_launch_boost;
		/* r893 K30: run bg_duty_thread at BASEPRI_UTILITY (20) so scheduler keeps it on 3xA510 */
		extern kern_return_t kernel_thread_start_priority(thread_continue_t, void *, integer_t, thread_t *);
		thread_t bgthread;
		if (kernel_thread_start_priority(bg_duty_thread, NULL, 20, &bgthread) == KERN_SUCCESS) {
			thread_deallocate(bgthread);
		}
		uint32_t gov_on = 1;
		PE_parse_boot_argn("cpufreq_gov", &gov_on, sizeof(gov_on));
		if (gov_on != 0) {
			thread_t gthread;
			if (kernel_thread_start(cpufreq_governor_thread, NULL, &gthread) == KERN_SUCCESS) {
				thread_deallocate(gthread);
			}
		}
	}
	/* membench: fuxi 默认关闭开机全核烤机 membench，加速开机并省电 (membench=1 可按需开启) */
	membench = 0u;
	PE_parse_boot_argn("membench", &membench, sizeof(membench));
	if (membench == 1) {
		memory_bench();
	} else if (membench == 2) {
		thread_t thread;

		if (kernel_thread_start(bench_all, NULL, &thread) == KERN_SUCCESS) {
			thread_deallocate(thread);
		}
	}
}

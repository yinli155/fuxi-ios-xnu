#ifndef HAKIOS_R946_K54_DEEP_POWER_H
#define HAKIOS_R946_K54_DEEP_POWER_H

/*
 * R946-K54: Deep Lossless 120Hz Smoothness + True Power & Thermal Containment (0-FP/SIMD)
 *
 * Single-source-of-truth pure-integer header compiled into BOTH:
 *   - XNU kernel (`hakios.cpufreq.c`, `hakios.fuxi_adreno.c`, `hakios.gpu.cpp`, `sched_prim.c`)
 *   - Host O2 + ASan/UBSan unit test suite (`test_r946_k54_deep_power.c`)
 *
 * Strictly layered on top of R945-K53 (100% preserving K53C DPU 320us porch lock,
 * R943-K52, R940-K51, R939-K50, and K17..K49).
 *
 * Highest Redline: ZERO foreground performance degradation!
 * Active touch, fling, cold launch, 120Hz animations, Dynamic Island, and true 3D games
 * remain 0ms full-boost; K54 surgically eliminates the 3 kernel power/thermal leaks proven
 * in r945 450s physical flight (`xnu-return.log`):
 *   - K54A (`cpufreq_k54_power=0` kill-switch):
 *       1) Eliminates `clpc_hits=6,958` false storm (normal 3.8..4.8ms on-time GPU waits &
 *          13.5..15.8ms 120->60Hz idle stepdowns) while keeping 100% 0ms rescue during real
 *          interactive misses & true stalls.
 *       2) Eliminates `k43 3d=588/1099/1139` false 3D-game classification on 2D UI/video/
 *          poster/weather apps while preserving 95C esports profile for real 3D games (`smoba`).
 *       3) Restores genuine `idle_pct` residency & fast non-interactive C0/C1/C2/DDR eco
 *          stepdown (C0=307 / C1=806 / C2=595 MHz, DDR=0x0800->0x0400) when quiet.
 *   - K54B (`fuxi_gpu_k54=0` kill-switch):
 *       1) Replaces single-submit stale `last_work_us` trigger with 4-sample EWMA + 80ms
 *          silence decay, ending `busy=0%` stuck at `OPP 8 (680 MHz)`.
 *       2) Requires sustained heavy load (`ewma>=4.5ms && busy>=35%`, `busy>=50%`, or huge
 *          3D PM4 CB) for `OPP 8`, letting normal 2.2ms UI/video settle cleanly in `OPP 2..5`
 *          (270..475 MHz) with 120ms smooth descent and `OPP 2/1` before 500ms sleep.
 *   - K54C (`sched_k54_bg_ecore=0` kill-switch):
 *       1) Lock-free Bloom-filtered background non-RT E-core (3xA510) confinement for hidden
 *          GPU-denied 3P apps (incl. audio-exempt `QQMusic` & background `bili-universal`),
 *          keeping RT / Audio IO (`pri >= 47` / `TH_MODE_REALTIME`) 100% untouched for zero
 *          audio glitches and clearing in 0ms on foreground return.
 */

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(__aarch64__) && defined(__clang__)
#define HAKIOS_K54_NOFP __attribute__((target("no-fp-armv8,no-neon")))
#else
#define HAKIOS_K54_NOFP
#endif

/* ---- K54A: CLPC / True-3D / Idle Stepdown Constants ---------------------- */
#define HAKIOS_K54_CLPC_INTERACT_MS      450u
#define HAKIOS_K54_CLPC_DRIVER_US        1400u
#define HAKIOS_K54_CLPC_INT_HARD_GPU_US  5600u
#define HAKIOS_K54_CLPC_INT_SOFT_GPU_US  4400u
#define HAKIOS_K54_CLPC_BG_HARD_GPU_US   6000u
#define HAKIOS_K54_CLPC_BG_SOFT_GPU_US   4800u
#define HAKIOS_K54_CLPC_BG_LATE_DT_US    18000u
#define HAKIOS_K54_CLPC_WAKE_GPU_US      4200u

#define HAKIOS_K54_DDR_IDLE_FLOOR        0x0400u
#define HAKIOS_K54_DDR_ECO_STEP          0x0800u
#define HAKIOS_K54_DDR_LIT_STEP          0x1000u
#define HAKIOS_K54_DDR_MID_STEP          0x2400u
#define HAKIOS_K54_DDR_MAX_STEP          0x3fffu

/* ---- K54B: Adreno 740 EWMA DVFS & IFPC Constants ------------------------- */
#define HAKIOS_K54_GPU_HEAVY_WORDS       24576ULL
#define HAKIOS_K54_GPU_HEAVY_WIN_WORDS   65536ULL
#define HAKIOS_K54_GPU_BURST_WIN_CNT     14u
#define HAKIOS_K54_GPU_BURST_WIN_WORDS   28672ULL
#define HAKIOS_K54_GPU_HEAVY_WORK_US     4500u
#define HAKIOS_K54_GPU_HEAVY_BUSY_PCT    50u
#define HAKIOS_K54_GPU_HEAVY_COMBO_BUSY  35u
#define HAKIOS_K54_GPU_TOUCH_WORK_US     3600u
#define HAKIOS_K54_GPU_BURST_WORK_US     3000u
#define HAKIOS_K54_GPU_OPP5_WORK_US      2500u
#define HAKIOS_K54_GPU_OPP4_WORK_US      1900u
#define HAKIOS_K54_GPU_OPP3_WORK_US      1200u
#define HAKIOS_K54_GPU_STEPDOWN_MS       120u
#define HAKIOS_K54_GPU_SIL_DECAY_MS      80u
#define HAKIOS_K54_GPU_IDLE_HOLD_MS      160u
#define HAKIOS_K54_GPU_DEEP_SIL_MS       800u
#define HAKIOS_K54_GPU_IFPC_KA_BUSY_PCT  42u
#define HAKIOS_K54_GPU_IFPC_KA_WORK_US   4000u
#define HAKIOS_K54_GPU_IFPC_DROP_SIL_MS  30u
#define HAKIOS_K54_GPU_IFPC_DROP_LT_MS   120u
#define HAKIOS_K54_GPU_DL_HEAVY_US       5200u
#define HAKIOS_K54_GPU_DL_ANIM_US        3800u

/* ---- K54C: Background Non-RT E-Core Confinement Constants ---------------- */
#define HAKIOS_K54_BG_ECORE_MAX_PIDS     16u
#define HAKIOS_K54_BG_ECORE_RT_PRI_EXEMPT 47

/* ========================================================================== */
/* Freestanding Bounded Pure-Integer String Helpers                           */
/* ========================================================================== */

static inline bool HAKIOS_K54_NOFP
hakios_k54_streq(const char *a, const char *b)
{
	if (a == NULL || b == NULL) {
		return false;
	}
	for (uint32_t i = 0u; i < 64u; i++) {
		char ca = a[i];
		char cb = b[i];
		if (ca != cb) {
			return false;
		}
		if (ca == '\0') {
			return true;
		}
	}
	return false;
}

static inline bool HAKIOS_K54_NOFP
hakios_k54_starts_with(const char *s, const char *prefix)
{
	if (s == NULL || prefix == NULL) {
		return false;
	}
	for (uint32_t i = 0u; i < 64u; i++) {
		char cp = prefix[i];
		if (cp == '\0') {
			return true;
		}
		if (s[i] != cp) {
			return false;
		}
	}
	return false;
}

static inline bool HAKIOS_K54_NOFP
hakios_k54_contains(const char *haystack, const char *needle)
{
	if (haystack == NULL || needle == NULL || needle[0] == '\0') {
		return false;
	}
	for (uint32_t i = 0u; i < 64u && haystack[i] != '\0'; i++) {
		uint32_t j = 0u;
		while (j < 64u && needle[j] != '\0' && (i + j) < 64u && haystack[i + j] == needle[j]) {
			j++;
		}
		if (needle[j] == '\0') {
			return true;
		}
	}
	return false;
}

/* ========================================================================== */
/* K54A: CLPC False-Hit Cure + True-3D Discriminator + Honest Idle Residency  */
/* ========================================================================== */

/*
 * K54A Non-Game Process Filter (for HakiosGPUUserClient::fIsNonGameSystem):
 * Excludes all Apple system UI/compositor/poster/widget/weather/browser daemons
 * AND known 2D video/music/social/browser apps so normal 60/120Hz scrolling or
 * video playback NEVER falsely enters the 95C 3D-esports profile (`k43 3d`).
 * Real 3D games (`smoba`, Genshin, Unity/Unreal games) pass through as eligible!
 */
static inline bool HAKIOS_K54_NOFP
hakios_k54_is_nongame_proc(const char *proc_name)
{
	static const char *const k_nongame_exact[] = {
		"backboardd",
		"replayd",
		"mediaserverd",
		"SpringBoard",
		"MediaRemoteUI",
		"ReplayKitAngel",
		"ClockAngel",
		"PosterBoard",
		"AegirPoster",
		"WeatherPoster",
		"WeatherWidget",
		"Weather",
		"MobileSafari",
		"AppStore",
		"Preferences",
		"Compass",
		"Spotlight",
		"MobileSlideShow",
		"MobileNotes",
		"MobilePhone",
		"MobileSMS",
		"Files",
		"Aweme",
		"bili-universal",
		"QQ",
		"QQMusic",
		"CoolMarket",
		"Chrome",
		"WeChat",
		"NeteaseMusic",
		"CloudMusic",
		"Spotify",
		"Sileo",
	};

	if (proc_name == NULL || proc_name[0] == '\0') {
		return true;
	}
	for (uint32_t i = 0u; i < (uint32_t)(sizeof(k_nongame_exact) / sizeof(k_nongame_exact[0])); i++) {
		if (hakios_k54_streq(proc_name, k_nongame_exact[i])) {
			return true;
		}
	}
	if (hakios_k54_starts_with(proc_name, "com.apple.")) {
		return true;
	}
	if (hakios_k54_contains(proc_name, "Poster") ||
	    hakios_k54_contains(proc_name, "Widget") ||
	    hakios_k54_contains(proc_name, "WebKit") ||
	    hakios_k54_contains(proc_name, "ViewService") ||
	    hakios_k54_contains(proc_name, "Input") ||
	    hakios_k54_contains(proc_name, "Keyboard")) {
		return true;
	}
	return false;
}

/*
 * K54A True 3D Game Predicate:
 * Requires confirmed non-2D-app GPU submit cadence (`gpu_3d_game_active`) PLUS real
 * 3D GPU load (`gpu_busy >= 48%` or `gpu_busy >= 35% && ewma_work_us >= 4200us`),
 * OR extreme GPU saturation `gpu_busy >= 68%` (catches any uncategorized 3D game).
 */
static inline bool HAKIOS_K54_NOFP
hakios_k54_is_game_active(uint32_t k43_en, bool panel_dark, bool frame_active,
    uint32_t gpu_busy, uint32_t gpu_ewma_work_us, bool gpu_3d_game_active)
{
	if (panel_dark || !frame_active) {
		return false;
	}
	if (k43_en == 0u) {
		return gpu_busy >= 25u;
	}
	if (gpu_busy >= 68u) {
		return true;
	}
	if (!gpu_3d_game_active) {
		return false;
	}
	return (gpu_busy >= 48u) || (gpu_busy >= 35u && gpu_ewma_work_us >= 4200u);
}

static inline bool HAKIOS_K54_NOFP
hakios_k54_is_hold_3d(uint32_t k43_en, bool touch_held, bool frame_active,
    uint32_t gpu_busy, uint32_t gpu_ewma_work_us, bool gpu_3d_game_active)
{
	if (!touch_held || !frame_active) {
		return false;
	}
	return hakios_k54_is_game_active(k43_en, false, true, gpu_busy, gpu_ewma_work_us, gpu_3d_game_active);
}

/*
 * K54A anim_boost 3D-game gate (consistent with K54A true-3D predicate).
 */
static inline bool HAKIOS_K54_NOFP
hakios_k54_anim_game3d_active(bool frame_active, uint32_t gpu_busy,
    uint32_t gpu_ewma_work_us, bool gpu_3d_game_active)
{
	if (!frame_active) {
		return false;
	}
	return (gpu_busy >= 68u) ||
	       (gpu_3d_game_active && (gpu_busy >= 48u || (gpu_busy >= 35u && gpu_ewma_work_us >= 4200u)));
}

/*
 * K54A CLPC Frame-Deadline Classifier:
 * Cures the r945 `clpc_hits=6,958` false-trigger storm while preserving 100% 0ms
 * rescue for real interactive drops and severe stalls:
 *   - Interactive (`touch_recent(450ms) || touch_held || fling || launch`):
 *       * `late_swap || driver > 1400us || (raw_drop_120 && !pseudo_gpu_jitter)` -> 0ms CPU rescue.
 *       * `gpu_wait > 5600us || (gpu_wait > 4400us && (late_swap || frame_dt > 11000us))` -> 0ms GPU rescue.
 *       * Normal on-time 120Hz frames (`frame_dt <= 9800us`, `gpu_wait <= 5600us`, `!late_swap`) -> 0 false boosts!
 *   - Non-interactive (static UI / steady 60fps video / 120->60/30Hz cadence drop):
 *       * Closes the 13.5..15.8ms hole: any `!late_swap && driver <= 1400 && gpu_wait <= 4200`
 *         frame cadence drop is cleanly skipped.
 *       * Single harmless non-interactive `late_swap` with `frame_dt <= 18000us && driver <= 1400`
 *         does NOT slam C1=98% / C2=88% / GPU=OPP8.
 *       * True stalls (`driver > 1400us`, `frame_dt > 18000us && late_swap`, or `gpu_wait > 6000us`)
 *         still rescue immediately.
 */
static inline void HAKIOS_K54_NOFP
hakios_k54_classify_deadline(uint32_t prev_dt_us, uint32_t frame_dt_us,
    uint32_t gpu_wait_us, uint32_t driver_us, bool late_swap,
    bool k28_truemiss, bool interactive_recent,
    bool *out_cpu_pressure, bool *out_gpu_pressure,
    bool *out_wake_gpu, bool *out_pseudo_skip)
{
	const bool raw_drop_120 = (prev_dt_us > 0u && prev_dt_us <= 10500u && frame_dt_us > 9800u);
	const bool pseudo_gpu_jitter = k28_truemiss && !late_swap &&
	    (driver_us <= HAKIOS_K54_CLPC_DRIVER_US) &&
	    (frame_dt_us <= 13500u) && (frame_dt_us <= gpu_wait_us + 8500u);

	bool cpu_p = false;
	bool gpu_p = false;
	bool pskip = false;

	if (interactive_recent) {
		const bool drop_from_120 = raw_drop_120 && !pseudo_gpu_jitter;
		cpu_p = late_swap || (driver_us > HAKIOS_K54_CLPC_DRIVER_US) || drop_from_120;
		gpu_p = (gpu_wait_us > HAKIOS_K54_CLPC_INT_HARD_GPU_US) ||
		        (gpu_wait_us > HAKIOS_K54_CLPC_INT_SOFT_GPU_US && (late_swap || frame_dt_us > 11000u));
		pskip = !cpu_p && !gpu_p && raw_drop_120 && pseudo_gpu_jitter;
	} else {
		const bool clean_idle_stepdown = !late_swap &&
		    (driver_us <= HAKIOS_K54_CLPC_DRIVER_US) &&
		    (gpu_wait_us <= 4200u);
		const bool harmless_bg_late = late_swap &&
		    (driver_us <= HAKIOS_K54_CLPC_DRIVER_US) &&
		    (frame_dt_us <= HAKIOS_K54_CLPC_BG_LATE_DT_US) &&
		    (gpu_wait_us <= HAKIOS_K54_CLPC_BG_SOFT_GPU_US);
		const bool drop_from_120 = raw_drop_120 && !pseudo_gpu_jitter && !clean_idle_stepdown &&
		    (frame_dt_us > HAKIOS_K54_CLPC_BG_LATE_DT_US);

		cpu_p = (driver_us > HAKIOS_K54_CLPC_DRIVER_US) ||
		        (late_swap && !harmless_bg_late) ||
		        drop_from_120;
		gpu_p = (gpu_wait_us > HAKIOS_K54_CLPC_BG_HARD_GPU_US) ||
		        (gpu_wait_us > HAKIOS_K54_CLPC_BG_SOFT_GPU_US && frame_dt_us > 14000u);
		pskip = !cpu_p && !gpu_p && (raw_drop_120 || harmless_bg_late);
	}

	const bool wake_gpu = gpu_p || (interactive_recent && cpu_p && gpu_wait_us >= HAKIOS_K54_CLPC_WAKE_GPU_US);

	if (out_cpu_pressure != NULL) *out_cpu_pressure = cpu_p;
	if (out_gpu_pressure != NULL) *out_gpu_pressure = gpu_p;
	if (out_wake_gpu != NULL) *out_wake_gpu = wake_gpu;
	if (out_pseudo_skip != NULL) *out_pseudo_skip = pskip;
}

/*
 * K54A Demand-Driven Lit Idle Floor:
 * Quiet/low-load lit screen (`total_busy < 60%` out of 800%, `!dom_interactive`, `!game_or_hold`):
 * C0(A510)=0 (307 MHz), C1(A715)=12% (~710 MHz), C2(X3)=0 (595 MHz).
 * Active interaction/gaming keeps warm responsive floor (24/34/30%) + 0ms epss_fast_boost.
 */
static inline uint32_t HAKIOS_K54_NOFP
hakios_k54_lit_idle_row(uint32_t d, uint32_t top, uint32_t cap,
    bool lit_floor_en, bool dom_interactive, bool game_or_hold,
    uint32_t total_busy, uint32_t dom_busy)
{
	if (!lit_floor_en || top == 0u) {
		return 0u;
	}
	uint32_t pct;
	if (dom_interactive || game_or_hold) {
		pct = (d == 0u) ? 24u : ((d == 1u) ? 34u : 30u);
	} else if (total_busy >= 65u || dom_busy >= 25u) {
		pct = (d == 0u) ? 18u : ((d == 1u) ? 24u : 18u);
	} else {
		pct = (d == 1u) ? 12u : 0u;
	}
	uint32_t row = (top * pct) / 100u;
	if (row > cap) {
		row = cap;
	}
	return row;
}

/*
 * K54A Fast Non-Interactive Stepdown Thresholds:
 * Interactive windows keep full 150ms/400ms warmth; non-interactive windows drop
 * briskly (60ms -> mid_row, 140..180ms -> idle_row) so C0/C1/C2 actually reach
 * idle_row between bursts instead of stalling for 500ms at mid_row (1363+ MHz).
 */
static inline void HAKIOS_K54_NOFP
hakios_k54_stepdown_thresholds(bool panel_dark, bool dom_interactive, bool frame_active,
    uint32_t *out_mid_ms, uint32_t *out_idle_ms)
{
	uint32_t mid_ms;
	uint32_t idle_ms;
	if (panel_dark) {
		mid_ms = 50u;
		idle_ms = 100u;
	} else if (dom_interactive) {
		mid_ms = 150u;
		idle_ms = 400u;
	} else if (frame_active) {
		mid_ms = 60u;
		idle_ms = 180u;
	} else {
		mid_ms = 60u;
		idle_ms = 140u;
	}
	if (out_mid_ms != NULL) *out_mid_ms = mid_ms;
	if (out_idle_ms != NULL) *out_idle_ms = idle_ms;
}

static inline uint32_t HAKIOS_K54_NOFP
hakios_k54_video_ddr_min_vote(bool panel_dark, bool frame_active, uint32_t gpu_busy, int temp_mc)
{
	if (panel_dark || !frame_active || temp_mc >= 84000) {
		return 0u;
	}
	if (gpu_busy >= 55u) {
		return HAKIOS_K54_DDR_MAX_STEP;
	}
	if (gpu_busy >= 38u) {
		return HAKIOS_K54_DDR_MID_STEP;
	}
	return 0u;
}

/*
 * K54A Smooth Demand-Driven DDR Vote State Machine:
 * - Touch/Launch/Anim/3D-game/Heavy-video -> 0x3fff at 0ms.
 * - Fling / high CPU burst / mid video -> 0x2400.
 * - Moderate active work (`total_busy >= 65 || c1 >= 30 || c2 >= 20`) -> 0x1000.
 * - Quiet lit screen (even with light background/video compositing when CPU/GPU are calm):
 *   smoothly steps 0x2400 -> 0x1000 (60ms) -> 0x0800 (160ms) -> ddr_idle_vote (360ms, >=0x0400, NEVER 0).
 */
static inline uint32_t HAKIOS_K54_NOFP
hakios_k54_ddr_next_vote(uint32_t prev_ddr, uint32_t ddr_idle_vote, uint32_t ddr_game_vote,
    bool panel_dark, bool game_or_hold, bool k43_ddr_cap2400,
    bool boosted, bool anim_boosted, bool launch_boosted, bool ddr_interactive,
    bool fling_active, bool touch_held, bool frame_active,
    bool ddr_launch_burst, uint32_t video_ddr_min,
    uint32_t total_busy, uint32_t max_busy_c1, uint32_t max_busy_c2,
    int temp_mc, uint32_t k31_eco, uint32_t dt_ms,
    uint32_t *io_hi_drop_ms, uint32_t *io_idle_ms)
{
	if (ddr_idle_vote < HAKIOS_K54_DDR_IDLE_FLOOR) {
		ddr_idle_vote = HAKIOS_K54_DDR_IDLE_FLOOR;
	}
	if ((game_or_hold && temp_mc < 95000) ||
	    (!k43_ddr_cap2400 && (boosted || anim_boosted || launch_boosted || video_ddr_min >= HAKIOS_K54_DDR_MAX_STEP) && temp_mc < 88000)) {
		if (io_hi_drop_ms != NULL) *io_hi_drop_ms = 0u;
		if (io_idle_ms != NULL) *io_idle_ms = 0u;
		return ddr_game_vote;
	}
	if (ddr_interactive || (fling_active && temp_mc < (k31_eco != 0u ? 88000 : 82000)) ||
	    ddr_launch_burst || video_ddr_min >= HAKIOS_K54_DDR_MID_STEP ||
	    (frame_active && (max_busy_c1 >= 75u || max_busy_c2 >= 75u ||
	     (total_busy >= 240u && (max_busy_c1 >= 60u || max_busy_c2 >= 60u))))) {
		if (io_hi_drop_ms != NULL) *io_hi_drop_ms = 0u;
		if (io_idle_ms != NULL) *io_idle_ms = 0u;
		return HAKIOS_K54_DDR_MID_STEP;
	}
	if (prev_ddr > HAKIOS_K54_DDR_MID_STEP) {
		if (io_hi_drop_ms != NULL) *io_hi_drop_ms = 0u;
		if (io_idle_ms != NULL) *io_idle_ms = 0u;
		return HAKIOS_K54_DDR_MID_STEP;
	}
	uint32_t hi_ms = (io_hi_drop_ms != NULL) ? *io_hi_drop_ms : 0u;
	if (prev_ddr > HAKIOS_K54_DDR_LIT_STEP) {
		hi_ms += dt_ms;
		if (io_hi_drop_ms != NULL) *io_hi_drop_ms = hi_ms;
		if (io_idle_ms != NULL) *io_idle_ms = 0u;
		uint32_t hold = (ddr_interactive || fling_active) ? 180u : 60u;
		if (hi_ms < hold) {
			return prev_ddr;
		}
		if (io_hi_drop_ms != NULL) *io_hi_drop_ms = 0u;
		return HAKIOS_K54_DDR_LIT_STEP;
	}
	if (io_hi_drop_ms != NULL) *io_hi_drop_ms = 0u;

	const bool moderate_active = touch_held || fling_active ||
	    total_busy >= 65u || max_busy_c1 >= 30u || max_busy_c2 >= 20u;
	if (moderate_active) {
		if (io_idle_ms != NULL) *io_idle_ms = 0u;
		return HAKIOS_K54_DDR_LIT_STEP;
	}

	uint32_t id_ms = (io_idle_ms != NULL) ? *io_idle_ms : 0u;
	if (id_ms < 1000u) {
		id_ms += dt_ms;
		if (io_idle_ms != NULL) *io_idle_ms = id_ms;
	}
	if (panel_dark) {
		if (id_ms >= 50u) {
			return ddr_idle_vote;
		}
		return (prev_ddr > HAKIOS_K54_DDR_LIT_STEP) ? HAKIOS_K54_DDR_LIT_STEP : prev_ddr;
	}
	if (id_ms >= 360u) {
		return ddr_idle_vote;
	}
	if (id_ms >= 160u) {
		return (ddr_idle_vote > HAKIOS_K54_DDR_ECO_STEP) ? ddr_idle_vote : HAKIOS_K54_DDR_ECO_STEP;
	}
	return (prev_ddr < HAKIOS_K54_DDR_LIT_STEP) ? prev_ddr : HAKIOS_K54_DDR_LIT_STEP;
}

/*
 * K54A Honest Idle Residency & Adaptive Governor Cadence:
 * Counts idle when all 3 clusters are at idle_row, DDR <= 0x1000, not interactive/gaming,
 * and total_busy < 65% (out of 800% SoC capacity = <8.1% average core load).
 */
static inline bool HAKIOS_K54_NOFP
hakios_k54_eval_idle_cadence(bool all_at_idle, uint32_t cur_ddr, bool panel_dark,
    bool any_interact, bool frame_active, bool game_active, uint32_t total_busy,
    uint32_t *out_sleep_ms)
{
	if (all_at_idle && cur_ddr <= HAKIOS_K54_DDR_LIT_STEP &&
	    !any_interact && !game_active && total_busy < 65u) {
		if (out_sleep_ms != NULL) {
			if (panel_dark) {
				*out_sleep_ms = 500u;
			} else if (!frame_active) {
				*out_sleep_ms = 200u;
			} else {
				*out_sleep_ms = 60u;
			}
		}
		return true;
	}
	if (out_sleep_ms != NULL) {
		if (any_interact || game_active || (frame_active && total_busy >= 65u)) {
			*out_sleep_ms = 16u;
		} else {
			*out_sleep_ms = 50u;
		}
	}
	return false;
}

/* ========================================================================== */
/* K54B: Adreno 740 EWMA DVFS + Zero-Idle-OPP8 + Fast IFPC OOB Release        */
/* ========================================================================== */

static inline uint32_t HAKIOS_K54_NOFP
hakios_k54_gpu_ewma_update(uint32_t prev_ewma_us, uint32_t cur_work_us)
{
	if (cur_work_us > 100000u) {
		cur_work_us = 100000u;
	}
	if (prev_ewma_us == 0u) {
		return cur_work_us;
	}
	return (prev_ewma_us * 3u + cur_work_us + 2u) / 4u;
}

static inline void HAKIOS_K54_NOFP
hakios_k54_gpu_classify_submit(uint64_t submit_words, uint32_t win_cnt,
    uint64_t win_words, uint32_t ewma_work_us, uint32_t cur_busy_pct,
    bool *out_heavy, bool *out_burst)
{
	const bool heavy = (submit_words >= HAKIOS_K54_GPU_HEAVY_WORDS) ||
	    (win_words >= HAKIOS_K54_GPU_HEAVY_WIN_WORDS) ||
	    (cur_busy_pct >= HAKIOS_K54_GPU_HEAVY_BUSY_PCT) ||
	    (ewma_work_us >= HAKIOS_K54_GPU_HEAVY_WORK_US && cur_busy_pct >= HAKIOS_K54_GPU_HEAVY_COMBO_BUSY);
	const bool burst = (win_cnt >= HAKIOS_K54_GPU_BURST_WIN_CNT && cur_busy_pct >= 25u) ||
	    (win_words >= HAKIOS_K54_GPU_BURST_WIN_WORDS) ||
	    (ewma_work_us >= HAKIOS_K54_GPU_BURST_WORK_US && cur_busy_pct >= 25u);
	if (out_heavy != NULL) *out_heavy = heavy;
	if (out_burst != NULL) *out_burst = burst;
}

/*
 * K54B Graded Adreno 740 DVFS Controller:
 * - Instant 0ms upscale on touch/anim/heavy/high work/high busy -> ZERO frame drops.
 * - Eliminates `busy=0%` stuck at `OPP 8`: silence >= 80ms drops cleanly to `OPP 2` (270 MHz)
 *   after 160ms and `OPP 1` (220 MHz) after 800ms.
 * - Normal light UI/video (`busy 6..25%`, `work 1.2..2.5ms`) settles in SVS/SVS_L1
 *   sweet-spot `OPP 2..5` (270..475 MHz) with crisp 120ms/2-OPP step-down.
 */
static inline uint32_t HAKIOS_K54_NOFP
hakios_k54_gpu_target_opp(uint32_t cur_opp, uint32_t cap, bool panel_dark,
    uint32_t dsub, uint32_t dsub_80ms, uint32_t busy_pct, uint32_t eff_work_us,
    uint64_t silent_ms, bool anim_boosted, bool touch_boosted,
    bool burst_boosted, bool heavy_boosted, uint32_t dt_ms,
    uint32_t *io_idle_ms, uint32_t *io_low_ms)
{
	if (cap < 1u) {
		cap = 1u;
	}
	const uint32_t lit_idle_opp = (!panel_dark && cap >= 2u && silent_ms < HAKIOS_K54_GPU_DEEP_SIL_MS) ? 2u : 1u;
	uint32_t idle_ms = (io_idle_ms != NULL) ? *io_idle_ms : 0u;
	uint32_t low_ms = (io_low_ms != NULL) ? *io_low_ms : 0u;
	uint32_t want = cur_opp;

	if (dsub == 0u && !anim_boosted && !touch_boosted && !heavy_boosted && silent_ms >= HAKIOS_K54_GPU_SIL_DECAY_MS) {
		low_ms = 0u;
		if (idle_ms < HAKIOS_K54_GPU_IDLE_HOLD_MS) {
			idle_ms += dt_ms;
		}
		if (idle_ms >= HAKIOS_K54_GPU_IDLE_HOLD_MS || silent_ms >= HAKIOS_K54_GPU_IDLE_HOLD_MS) {
			want = lit_idle_opp;
		}
	} else {
		idle_ms = 0u;
		uint32_t target;
		if (cap >= 8u && (heavy_boosted || busy_pct >= HAKIOS_K54_GPU_HEAVY_BUSY_PCT ||
		    (eff_work_us >= HAKIOS_K54_GPU_HEAVY_WORK_US && busy_pct >= HAKIOS_K54_GPU_HEAVY_COMBO_BUSY) ||
		    dsub_80ms >= 50u)) {
			target = cap;
		} else if (touch_boosted || anim_boosted || heavy_boosted ||
		    busy_pct >= 38u || (eff_work_us >= HAKIOS_K54_GPU_TOUCH_WORK_US && busy_pct >= 24u) || dsub_80ms >= 38u) {
			target = (cap < 7u) ? cap : 7u;
		} else if (burst_boosted || busy_pct >= 30u || (eff_work_us >= HAKIOS_K54_GPU_BURST_WORK_US && busy_pct >= 18u)) {
			target = (cap < 6u) ? cap : 6u;
		} else if (busy_pct >= 22u || (eff_work_us >= HAKIOS_K54_GPU_OPP5_WORK_US && busy_pct >= 10u)) {
			target = (cap < 5u) ? cap : 5u;
		} else if (busy_pct >= 14u || (eff_work_us >= HAKIOS_K54_GPU_OPP4_WORK_US && busy_pct >= 6u)) {
			target = (cap < 4u) ? cap : 4u;
		} else if (busy_pct >= 6u || eff_work_us >= HAKIOS_K54_GPU_OPP3_WORK_US || (cur_opp <= 1u && dsub > 0u)) {
			target = (cap < 3u) ? cap : 3u;
		} else {
			target = (cap < 2u) ? cap : 2u;
		}

		if (cur_opp < target) {
			want = target;
			low_ms = 0u;
		} else if (cur_opp > target) {
			low_ms += dt_ms;
			if (low_ms >= HAKIOS_K54_GPU_STEPDOWN_MS) {
				uint32_t stepped = (cur_opp > target + 2u) ? (cur_opp - 2u) : target;
				want = stepped;
				low_ms = 0u;
			}
		} else {
			low_ms = 0u;
		}
	}

	if (want > cap) {
		want = cap;
	}
	if (want < 1u) {
		want = 1u;
	}
	if (io_idle_ms != NULL) *io_idle_ms = idle_ms;
	if (io_low_ms != NULL) *io_low_ms = low_ms;
	return want;
}

static inline void HAKIOS_K54_NOFP
hakios_k54_gpu_ifpc_ka_update(bool ifpc_active, bool panel_dark, bool ka_held,
    uint32_t busy_pct, uint32_t eff_work_us,
    bool touch_boosted, bool heavy_boosted,
    uint64_t silent_ms, uint32_t dt_ms,
    uint32_t *io_light_ka_ms, bool *out_want_ka, bool *out_drop_ka)
{
	const bool want_ka = ifpc_active && !panel_dark &&
	    (touch_boosted || heavy_boosted ||
	     busy_pct >= HAKIOS_K54_GPU_IFPC_KA_BUSY_PCT ||
	     (eff_work_us >= HAKIOS_K54_GPU_IFPC_KA_WORK_US && busy_pct >= 25u));
	uint32_t light_ms = (io_light_ka_ms != NULL) ? *io_light_ka_ms : 0u;
	if (want_ka || !ka_held) {
		light_ms = 0u;
	} else if (light_ms < 1000u) {
		light_ms += dt_ms;
	}
	if (io_light_ka_ms != NULL) *io_light_ka_ms = light_ms;

	const bool drop_ka = !ifpc_active || panel_dark ||
	    (!want_ka && (silent_ms >= HAKIOS_K54_GPU_IFPC_DROP_SIL_MS ||
	                  light_ms >= HAKIOS_K54_GPU_IFPC_DROP_LT_MS));
	if (out_want_ka != NULL) *out_want_ka = want_ka;
	if (out_drop_ka != NULL) *out_drop_ka = drop_ka;
}

/* ========================================================================== */
/* K54C: Lock-Free Background Non-RT E-Core (3xA510) Confinement Helpers      */
/* ========================================================================== */

static inline uint64_t HAKIOS_K54_NOFP
hakios_k54_pid_bloom_bit(int32_t pid)
{
	if (pid <= 1) {
		return 0ULL;
	}
	return 1ULL << ((uint32_t)pid & 63u);
}

/*
 * K54C Scheduler Predicate:
 * Confines non-RT threads (`sched_pri < 47 && !is_realtime`) of hidden GPU-denied
 * background third-party apps (e.g. background audio `QQMusic`, background `bili-universal`)
 * onto the 3xA510 efficiency cores.
 *
 * Guarantees:
 * - Foreground app (`pid == fg_pid`), launching app (`pid == launch_pid`),
 *   `backboardd`, `SpringBoard`, and `pid <= 1` are NEVER confined.
 * - Real-time / CoreAudio HAL / Turnstile PI-boosted lock holders (`is_rt || sched_pri >= 47`)
 *   are NEVER confined -> ZERO audio underruns and ZERO priority inversion!
 */
static inline bool HAKIOS_K54_NOFP
hakios_k54_should_confine_bg_ecore(uint32_t en, int32_t pid,
    int32_t sched_pri, bool is_realtime,
    int32_t fg_pid, int32_t launch_pid, int32_t bb_pid, int32_t sb_pid,
    uint64_t bloom_mask, const int32_t *bg_pids, uint32_t bg_count)
{
	if (en == 0u || bloom_mask == 0ULL || pid <= 1) {
		return false;
	}
	if (is_realtime || sched_pri >= HAKIOS_K54_BG_ECORE_RT_PRI_EXEMPT) {
		return false;
	}
	if (pid == fg_pid || (launch_pid > 1 && pid == launch_pid) ||
	    (bb_pid > 1 && pid == bb_pid) || (sb_pid > 1 && pid == sb_pid)) {
		return false;
	}
	if ((bloom_mask & hakios_k54_pid_bloom_bit(pid)) == 0ULL) {
		return false;
	}
	if (bg_pids == NULL || bg_count == 0u) {
		return false;
	}
	if (bg_count > HAKIOS_K54_BG_ECORE_MAX_PIDS) {
		bg_count = HAKIOS_K54_BG_ECORE_MAX_PIDS;
	}
	for (uint32_t i = 0u; i < bg_count; i++) {
		if (bg_pids[i] == pid) {
			return true;
		}
	}
	return false;
}

#ifdef __cplusplus
}
#endif

#endif /* HAKIOS_R946_K54_DEEP_POWER_H */

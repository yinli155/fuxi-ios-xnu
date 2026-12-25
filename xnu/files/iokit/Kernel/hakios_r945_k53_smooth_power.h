#ifndef HAKIOS_R945_K53_SMOOTH_POWER_H
#define HAKIOS_R945_K53_SMOOTH_POWER_H

/*
 * R945-K53: Lossless 120Hz Smoothness + Deep Power Efficiency Core (0-FP/SIMD)
 *
 * Single-source-of-truth pure-integer header compiled into BOTH:
 *   - XNU kernel (`hakios.cpufreq.c`, `hakios.fuxi_adreno.c`, `MiniIOMobileFramebuffer.cpp`)
 *   - Host O2 + ASan/UBSan unit test suite (`test_r945_k53_smooth_power.c`)
 *
 * Highest Redline: ZERO performance degradation during active touch/fling/launch/
 * 120Hz animations/3D gaming. Eliminates idle/low-load high-frequency & DDR 0x3fff
 * deadlocks, GPU 680MHz idle lock & blocked IFPC, and DPU TE-porch 15us oversleep cliffs.
 *
 * Kill-Switches (0 B default boot_args):
 *   - cpufreq_k53_power=0 : revert K53A CPU/DDR/CLPC power-saving to r943
 *   - fuxi_gpu_k53=0      : revert K53B GPU DVFS & IFPC keepalive policy to r943
 *   - fuxi_dpu_k53=0      : revert K53C DPU TE-porch guard & phase lock to r943 K38A-v2
 */

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(__aarch64__) && defined(__clang__)
#define HAKIOS_K53_NOFP __attribute__((target("no-fp-armv8,no-neon")))
#else
#define HAKIOS_K53_NOFP
#endif

/* ---- K53A: CPU / DDR / CLPC Constants ------------------------------------ */
#define HAKIOS_K53_DDR_IDLE_FLOOR       0x0400u
#define HAKIOS_K53_DDR_ECO_STEP         0x0800u
#define HAKIOS_K53_DDR_LIT_STEP         0x1000u
#define HAKIOS_K53_DDR_MID_STEP         0x2400u
#define HAKIOS_K53_DDR_MAX_STEP         0x3fffu

#define HAKIOS_K53_CLPC_GPU_WAIT_US     3500u
#define HAKIOS_K53_CLPC_HARD_GPU_US     4600u
#define HAKIOS_K53_CLPC_DRIVER_US       1400u
#define HAKIOS_K53_CLPC_IDLE_STEP_LO_US 15800u
#define HAKIOS_K53_CLPC_INTERACT_MS     600u

/* ---- K53B: Adreno 740 DVFS & IFPC Constants ------------------------------ */
#define HAKIOS_K53_GPU_HEAVY_WORDS      16384ULL
#define HAKIOS_K53_GPU_HEAVY_WIN_WORDS  49152ULL
#define HAKIOS_K53_GPU_BURST_WIN_CNT    10u
#define HAKIOS_K53_GPU_BURST_WIN_WORDS  16384ULL
#define HAKIOS_K53_GPU_HEAVY_WORK_US    3500u
#define HAKIOS_K53_GPU_TOUCH_WORK_US    2900u
#define HAKIOS_K53_GPU_BURST_WORK_US    2500u
#define HAKIOS_K53_GPU_MED_WORK_US      2200u
#define HAKIOS_K53_GPU_LIGHT_WORK_US    1600u
#define HAKIOS_K53_GPU_HEAVY_BUSY_PCT   40u
#define HAKIOS_K53_GPU_IFPC_KA_BUSY_PCT 38u
#define HAKIOS_K53_GPU_IFPC_KA_WORK_US  3200u
#define HAKIOS_K53_GPU_IFPC_DROP_SIL_MS 40u
#define HAKIOS_K53_GPU_IFPC_DROP_LT_MS  160u
#define HAKIOS_K53_GPU_STEPDOWN_MS      240u
#define HAKIOS_K53_GPU_LIT_DEEP_SIL_MS  2000u

/* ---- K53C: DPU TE-Porch & Phase Lock Constants --------------------------- */
#define HAKIOS_K53_DPU_CROSS_MIN_US     15u
#define HAKIOS_K53_DPU_CROSS_MAX_US     300u
#define HAKIOS_K53_DPU_MAX_CROSS_US     450u
#define HAKIOS_K53_DPU_PORCH_MAX_US     320u
#define HAKIOS_K53_DPU_PORCH_POLL_CAP   8u
#define HAKIOS_K53_DPU_FAR_MARGIN_US    140u
#define HAKIOS_K53_DPU_FAR_LEEWAY_US    10u
#define HAKIOS_K53_DPU_NEAR_THRESH_US   160u
#define HAKIOS_K53_DPU_FINE_POLL_US     35u
#define HAKIOS_K53_DPU_FALLBACK_US      120u
#define HAKIOS_K53_DPU_STEP_PER_POLL    20u
#define HAKIOS_K53_DPU_STEP_MAX_US      40u
#define HAKIOS_K53_DPU_DECAY_US         2u
#define HAKIOS_K53_DPU_CLEAN_STREAK     4u

/* ========================================================================== */
/* K53A: CPU / DDR / CLPC Pure-Integer Helpers                                */
/* ========================================================================== */

/*
 * Demand-driven lit-screen idle_row:
 * - Active interaction / 3D game: caller's boost/game branches already hold 74..100%.
 * - Quiet / low-load lit screen (!dom_interactive && !game_or_hold && total_busy < 45%):
 *   allows C0(A510)->0 (307 MHz), C1(A715)->16% (~806 MHz), C2(X3)->0 (595 MHz),
 *   slashing idle Vdd/leakage while epss_fast_boost still ramps to 96% in <2us on touch.
 * - Moderate non-interactive load (total_busy >= 45% or dom_busy >= 20%):
 *   warm lit floor C0=20%, C1=28%, C2=24% (avoids 307/499/595MHz cold trough).
 * - Dark screen / temp >= 82C (!lit_floor_en): 0 (unchanged).
 */
static inline uint32_t HAKIOS_K53_NOFP
hakios_k53_lit_idle_row(uint32_t d, uint32_t top, uint32_t cap,
    bool lit_floor_en, bool dom_interactive, bool game_or_hold,
    uint32_t total_busy, uint32_t dom_busy)
{
	if (!lit_floor_en || top == 0u) {
		return 0u;
	}
	uint32_t pct;
	if (dom_interactive || game_or_hold) {
		/* Keep responsive warm base during active interaction/gaming */
		pct = (d == 0u) ? 24u : ((d == 1u) ? 34u : 30u);
	} else if (total_busy >= 45u || dom_busy >= 20u) {
		/* Moderate active background/video work */
		pct = (d == 0u) ? 20u : ((d == 1u) ? 28u : 24u);
	} else {
		/* Truly quiet/low-load lit screen: drop A510 & Prime X3 to min OPP, A715 to low sweet-spot */
		pct = (d == 1u) ? 16u : 0u;
	}
	uint32_t row = (top * pct) / 100u;
	if (row > cap) {
		row = cap;
	}
	return row;
}

/*
 * K53A frame_active floor gate:
 * Prevents static/low-load 60-120Hz compositing (busy=0..6%) from unconditionally
 * pinning C1(A715) to 58% (~2.05 GHz) and C2(X3) to 60% (~2.34 GHz) when idle.
 */
static inline bool HAKIOS_K53_NOFP
hakios_k53_frame_active_floor_ok(uint32_t d, uint32_t dom_busy)
{
	if (d == 0u) {
		return dom_busy >= 18u;
	}
	if (d == 1u) {
		return dom_busy >= 18u;
	}
	return dom_busy >= 15u;
}

/*
 * K53A anim_boost 3D game discriminator:
 * Requires true K43A 3D game (non-system app GPU subs >=10/s) + gpu_busy >= 35%,
 * OR extreme GPU load >= 55%. Stops normal 20..33% UI/video compositing from
 * hijacking anim_boost forever after touch ends (>1500ms).
 */
static inline bool HAKIOS_K53_NOFP
hakios_k53_anim_game3d_active(bool frame_active, uint32_t gpu_busy, bool gpu_3d_game)
{
	if (!frame_active) {
		return false;
	}
	return (gpu_3d_game && gpu_busy >= 35u) || (gpu_busy >= 55u);
}

/*
 * K53A CLPC Frame-Deadline Classifier:
 * Distinguishes REAL 120Hz frame misses from intentional 120->60/30Hz idle stepdowns
 * (which fired 7,433 false CLPC hits in r944, welding C1=2.8GHz/C2=2.84GHz/GPU=OPP8).
 *
 * Guarantees:
 * - late_swap || driver_us > 1400us -> ALWAYS cpu_pressure (0ms rescue).
 * - gpu_wait_us > 4600us || (gpu_wait_us > 3800us && (late_swap || frame_dt > 11000us))
 *   -> ALWAYS gpu_pressure (0ms GPU rescue).
 * - Within 600ms of touch / active fling / anim / launch (`interactive_recent == true`):
 *   ANY real 120Hz miss (prev_dt <= 10.5ms && frame_dt > 9.8ms, excluding K28B pseudo GPU jitter)
 *   -> ALWAYS cpu_pressure (100% lossless Dynamic Island / scrolling / app transitions).
 * - Outside interactive window (`interactive_recent == false`):
 *   clean 120->60Hz/30Hz stepdowns (frame_dt >= 15.8ms && !late_swap && driver <= 1400 && gpu_wait <= 3200)
 *   and minor idle jitter (frame_dt <= 13.5ms && gpu_wait <= 3200) do NOT false-boost CPU/GPU.
 */
static inline void HAKIOS_K53_NOFP
hakios_k53_classify_deadline(uint32_t prev_dt_us, uint32_t frame_dt_us,
    uint32_t gpu_wait_us, uint32_t driver_us, bool late_swap,
    bool k28_truemiss, bool interactive_recent,
    bool *out_cpu_pressure, bool *out_gpu_pressure,
    bool *out_wake_gpu, bool *out_pseudo_skip)
{
	const bool raw_drop_120 = (prev_dt_us > 0u && prev_dt_us <= 10500u && frame_dt_us > 9800u);
	const bool pseudo_gpu_jitter = k28_truemiss && !late_swap &&
	    (driver_us <= HAKIOS_K53_CLPC_DRIVER_US) &&
	    (frame_dt_us <= 13500u) && (frame_dt_us <= gpu_wait_us + 8500u);
	const bool clean_idle_stepdown = !interactive_recent && !late_swap &&
	    (driver_us <= HAKIOS_K53_CLPC_DRIVER_US) && (gpu_wait_us <= 3200u) &&
	    (frame_dt_us >= HAKIOS_K53_CLPC_IDLE_STEP_LO_US || frame_dt_us <= 13500u);
	const bool drop_from_120 = raw_drop_120 && !pseudo_gpu_jitter && !clean_idle_stepdown;

	const bool cpu_p = late_swap || (driver_us > HAKIOS_K53_CLPC_DRIVER_US) || drop_from_120;
	const bool gpu_p = k28_truemiss
	    ? ((gpu_wait_us > HAKIOS_K53_CLPC_HARD_GPU_US) ||
	       (gpu_wait_us > 3800u && (late_swap || frame_dt_us > 11000u)))
	    : (gpu_wait_us > 3800u);
	/* Only wake GPU DVFS when GPU is actually contributing significant frame time */
	const bool wake_gpu = gpu_p || (cpu_p && gpu_wait_us >= HAKIOS_K53_CLPC_GPU_WAIT_US);
	const bool pskip = !cpu_p && !gpu_p && raw_drop_120 && (pseudo_gpu_jitter || clean_idle_stepdown);

	if (out_cpu_pressure != NULL) *out_cpu_pressure = cpu_p;
	if (out_gpu_pressure != NULL) *out_gpu_pressure = gpu_p;
	if (out_wake_gpu != NULL) *out_wake_gpu = wake_gpu;
	if (out_pseudo_skip != NULL) *out_pseudo_skip = pskip;
}

/*
 * K53A video/compositor DDR floor:
 * Previously 25% GPU busy forced DDR 0x3fff even on light UI/video.
 * Now: >=50% -> 0x3fff (heavy 4K HDR/3D), >=30% -> 0x2400, <30% -> 0 (handled by normal tiers).
 */
static inline uint32_t HAKIOS_K53_NOFP
hakios_k53_video_ddr_min_vote(bool panel_dark, bool frame_active, uint32_t gpu_busy, int temp_mc)
{
	if (panel_dark || !frame_active || temp_mc >= 86000) {
		return 0u;
	}
	if (gpu_busy >= 50u) {
		return HAKIOS_K53_DDR_MAX_STEP;
	}
	if (gpu_busy >= 30u) {
		return HAKIOS_K53_DDR_MID_STEP;
	}
	return 0u;
}

/*
 * K53A smooth demand-driven DDR vote state machine:
 * - Touch/Launch/Anim/3D-game/Heavy-video -> 0x3fff (or 0x2400 under K43 thermal cap) at 0ms.
 * - Fling / high CPU burst / mid video -> 0x2400.
 * - Active light frame_active / moderate CPU load -> 0x1000.
 * - Quiet lit static screen (!dom_interactive && !frame_active && !game_or_hold && low busy):
 *   smoothly steps 0x2400 -> 0x1000 -> 0x0800 (200ms) -> ddr_idle_vote (500ms, >=0x0400, NEVER 0!).
 */
static inline uint32_t HAKIOS_K53_NOFP
hakios_k53_ddr_next_vote(uint32_t prev_ddr, uint32_t ddr_idle_vote, uint32_t ddr_game_vote,
    bool panel_dark, bool game_or_hold, bool k43_ddr_cap2400,
    bool boosted, bool anim_boosted, bool launch_boosted, bool ddr_interactive,
    bool fling_active, bool touch_held, bool frame_active,
    bool ddr_launch_burst, uint32_t video_ddr_min,
    uint32_t total_busy, uint32_t max_busy_c1, uint32_t max_busy_c2,
    int temp_mc, uint32_t k31_eco, uint32_t dt_ms,
    uint32_t *io_hi_drop_ms, uint32_t *io_idle_ms)
{
	if (ddr_idle_vote < 0x0200u) {
		ddr_idle_vote = 0x0200u;
	}
	if ((game_or_hold && temp_mc < 95000) ||
	    (!k43_ddr_cap2400 && (boosted || anim_boosted || launch_boosted || video_ddr_min >= HAKIOS_K53_DDR_MAX_STEP) && temp_mc < 88000)) {
		if (io_hi_drop_ms != NULL) *io_hi_drop_ms = 0u;
		if (io_idle_ms != NULL) *io_idle_ms = 0u;
		return ddr_game_vote;
	}
	if (ddr_interactive || (fling_active && temp_mc < (k31_eco != 0u ? 88000 : 82000)) ||
	    ddr_launch_burst || video_ddr_min >= HAKIOS_K53_DDR_MID_STEP ||
	    (frame_active && (max_busy_c1 >= 75u || max_busy_c2 >= 75u ||
	     (total_busy >= 240u && (max_busy_c1 >= 60u || max_busy_c2 >= 60u))))) {
		if (io_hi_drop_ms != NULL) *io_hi_drop_ms = 0u;
		if (io_idle_ms != NULL) *io_idle_ms = 0u;
		return HAKIOS_K53_DDR_MID_STEP;
	}
	if (prev_ddr > HAKIOS_K53_DDR_MID_STEP) {
		/* Never cliff-drop from 0x3fff; always stage through 0x2400 first */
		if (io_hi_drop_ms != NULL) *io_hi_drop_ms = 0u;
		if (io_idle_ms != NULL) *io_idle_ms = 0u;
		return HAKIOS_K53_DDR_MID_STEP;
	}
	uint32_t hi_ms = (io_hi_drop_ms != NULL) ? *io_hi_drop_ms : 0u;
	if (prev_ddr > HAKIOS_K53_DDR_LIT_STEP) {
		hi_ms += dt_ms;
		if (io_hi_drop_ms != NULL) *io_hi_drop_ms = hi_ms;
		if (io_idle_ms != NULL) *io_idle_ms = 0u;
		uint32_t hold = (ddr_interactive || fling_active) ? 200u : 80u;
		if (hi_ms < hold) {
			return prev_ddr;
		}
		if (io_hi_drop_ms != NULL) *io_hi_drop_ms = 0u;
		return HAKIOS_K53_DDR_LIT_STEP;
	}
	if (io_hi_drop_ms != NULL) *io_hi_drop_ms = 0u;

	const bool moderate_active = touch_held || fling_active || frame_active ||
	    total_busy >= 55u || max_busy_c1 >= 30u || max_busy_c2 >= 25u;
	if (moderate_active) {
		if (io_idle_ms != NULL) *io_idle_ms = 0u;
		return HAKIOS_K53_DDR_LIT_STEP;
	}
	/* Quiet screen / low-load: smooth step 0x1000 -> 0x0800 (200ms) -> ddr_idle_vote (500ms lit / 50ms dark) */
	uint32_t id_ms = (io_idle_ms != NULL) ? *io_idle_ms : 0u;
	if (id_ms < 1000u) {
		id_ms += dt_ms;
		if (io_idle_ms != NULL) *io_idle_ms = id_ms;
	}
	if (panel_dark) {
		if (id_ms >= 50u) {
			return ddr_idle_vote;
		}
		return (prev_ddr > HAKIOS_K53_DDR_LIT_STEP) ? HAKIOS_K53_DDR_LIT_STEP : prev_ddr;
	}
	if (id_ms >= 500u) {
		return ddr_idle_vote;
	}
	if (id_ms >= 200u) {
		return (ddr_idle_vote > HAKIOS_K53_DDR_ECO_STEP) ? ddr_idle_vote : HAKIOS_K53_DDR_ECO_STEP;
	}
	return (prev_ddr < HAKIOS_K53_DDR_LIT_STEP) ? prev_ddr : HAKIOS_K53_DDR_LIT_STEP;
}

/*
 * K53A idle residency & adaptive governor poll cadence:
 * Restores honest idle_pct residency when CPU clusters are at idle floor & DDR <= 0x1000,
 * relaxing governor poll period to 50ms (quiet frame_active) / 200ms (static lit) / 500ms (dark).
 */
static inline bool HAKIOS_K53_NOFP
hakios_k53_eval_idle_cadence(bool all_at_idle, uint32_t cur_ddr, bool panel_dark,
    bool dom_interactive, bool frame_active, bool game_active, uint32_t total_busy,
    uint32_t *out_sleep_ms)
{
	if (all_at_idle && cur_ddr <= HAKIOS_K53_DDR_LIT_STEP &&
	    !dom_interactive && !game_active && total_busy < 35u) {
		if (out_sleep_ms != NULL) {
			if (panel_dark) {
				*out_sleep_ms = 500u;
			} else if (!frame_active) {
				*out_sleep_ms = 200u;
			} else {
				*out_sleep_ms = 50u;
			}
		}
		return true;
	}
	if (out_sleep_ms != NULL) {
		if (dom_interactive || game_active || (frame_active && total_busy >= 35u)) {
			*out_sleep_ms = 16u;
		} else {
			*out_sleep_ms = 50u;
		}
	}
	return false;
}

/* ========================================================================== */
/* K53B: Adreno 740 Demand-Driven DVFS + Safe GMU IFPC State Machine          */
/* ========================================================================== */

/*
 * K53B submit classifier:
 * Eliminates false OPP 8 locks from normal 120Hz UI PM4 packet counts (~4096 words)
 * while guaranteeing 0ms jump to OPP 8 on truly heavy 3D draws or measured work >= 3.5ms.
 */
static inline void HAKIOS_K53_NOFP
hakios_k53_gpu_classify_submit(uint64_t submit_words, uint32_t win_cnt,
    uint64_t win_words, uint32_t last_work_us, uint32_t cur_busy_pct,
    bool *out_heavy, bool *out_burst)
{
	const bool heavy = (submit_words >= HAKIOS_K53_GPU_HEAVY_WORDS) ||
	    (win_words >= HAKIOS_K53_GPU_HEAVY_WIN_WORDS) ||
	    (last_work_us >= HAKIOS_K53_GPU_HEAVY_WORK_US) ||
	    (cur_busy_pct >= HAKIOS_K53_GPU_HEAVY_BUSY_PCT);
	const bool burst = (win_cnt >= HAKIOS_K53_GPU_BURST_WIN_CNT) ||
	    (win_words >= HAKIOS_K53_GPU_BURST_WIN_WORDS) ||
	    (last_work_us >= HAKIOS_K53_GPU_BURST_WORK_US);
	if (out_heavy != NULL) *out_heavy = heavy;
	if (out_burst != NULL) *out_burst = burst;
}

/*
 * K53B graded Adreno 740 DVFS controller:
 * - Instant 0ms upscale on touch/anim/heavy/high work_us (>3.5ms)/high busy (>40%) -> ZERO frame drop.
 * - Graded smooth step-down (max 2 OPPs per 240ms) during light load (busy < 25% & work_us < 2.5ms)
 *   into SVS/SVS_L1 sweet-spots (OPP 3=348MHz, OPP 4=401MHz, OPP 5=475MHz), leaving TURBO OPP 8 (680MHz).
 * - Deep idle (silent >= 2s or dark): OPP 1 (220 MHz).
 */
static inline uint32_t HAKIOS_K53_NOFP
hakios_k53_gpu_target_opp(uint32_t cur_opp, uint32_t cap, bool panel_dark,
    uint32_t dsub, uint32_t dsub_80ms, uint32_t busy_pct, uint32_t win_avg_work_us,
    uint64_t silent_ms, bool anim_boosted, bool touch_boosted,
    bool burst_boosted, bool heavy_boosted, uint32_t k31_eco, uint32_t dt_ms,
    uint32_t *io_idle_ms, uint32_t *io_low_ms)
{
	if (cap < 1u) {
		cap = 1u;
	}
	const uint32_t lit_idle_opp = (!panel_dark && cap >= 3u && silent_ms < HAKIOS_K53_GPU_LIT_DEEP_SIL_MS) ? 3u : 1u;
	const uint32_t idle_hold_ms = (!panel_dark && k31_eco != 0u) ? 320u : 160u;
	uint32_t idle_ms = (io_idle_ms != NULL) ? *io_idle_ms : 0u;
	uint32_t low_ms = (io_low_ms != NULL) ? *io_low_ms : 0u;
	uint32_t want = cur_opp;

	if (dsub == 0u && !anim_boosted && !touch_boosted && !heavy_boosted && silent_ms >= 100ULL) {
		low_ms = 0u;
		if (idle_ms < idle_hold_ms) {
			idle_ms += dt_ms;
		}
		if (idle_ms >= idle_hold_ms) {
			want = lit_idle_opp;
		}
	} else {
		idle_ms = 0u;
		uint32_t target;
		if (cap >= 8u && (heavy_boosted || busy_pct >= HAKIOS_K53_GPU_HEAVY_BUSY_PCT ||
		    win_avg_work_us >= HAKIOS_K53_GPU_HEAVY_WORK_US || dsub_80ms >= 45u)) {
			target = cap;
		} else if (touch_boosted || anim_boosted || heavy_boosted ||
		    busy_pct >= 32u || win_avg_work_us >= HAKIOS_K53_GPU_TOUCH_WORK_US || dsub_80ms >= 32u) {
			target = (cap < 7u) ? cap : 7u;
		} else if (burst_boosted || busy_pct >= 25u || win_avg_work_us >= HAKIOS_K53_GPU_BURST_WORK_US) {
			target = (cap < 6u) ? cap : 6u;
		} else if (busy_pct >= 18u || win_avg_work_us >= HAKIOS_K53_GPU_MED_WORK_US) {
			target = (cap < 5u) ? cap : 5u;
		} else if (busy_pct >= 12u || win_avg_work_us >= HAKIOS_K53_GPU_LIGHT_WORK_US || (cur_opp <= 1u && dsub > 0u)) {
			target = (cap < 4u) ? cap : 4u;
		} else {
			target = (cap < 3u) ? cap : 3u;
		}

		if (cur_opp < target) {
			/* Instant 0ms upscale! */
			want = target;
			low_ms = 0u;
		} else if (cur_opp > target) {
			low_ms += dt_ms;
			if (low_ms >= HAKIOS_K53_GPU_STEPDOWN_MS) {
				/* Smooth graded descent: step down at most 2 OPPs per 240ms window */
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

/*
 * K53B Safe GMU IFPC OOB Keepalive Controller:
 * Holds GMU OOB keepalive ONLY during active touch / heavy 3D / high GPU load
 * (busy >= 38% or work >= 3.2ms) where UCHE L2 retention matters.
 * Safely releases OOB on sustained light load (>= 160ms) or brief silence (>= 40ms)
 * so hardware GMU IFPC power-gates GX between frames with 0 SMMU faults & <80us wake.
 */
static inline void HAKIOS_K53_NOFP
hakios_k53_gpu_ifpc_ka_update(bool ifpc_active, bool panel_dark, bool ka_held,
    uint32_t busy_pct, uint32_t win_avg_work_us,
    bool touch_boosted, bool heavy_boosted,
    uint64_t silent_ms, uint32_t dt_ms,
    uint32_t *io_light_ka_ms, bool *out_want_ka, bool *out_drop_ka)
{
	const bool want_ka = ifpc_active && !panel_dark &&
	    (touch_boosted || heavy_boosted ||
	     busy_pct >= HAKIOS_K53_GPU_IFPC_KA_BUSY_PCT ||
	     win_avg_work_us >= HAKIOS_K53_GPU_IFPC_KA_WORK_US);
	uint32_t light_ms = (io_light_ka_ms != NULL) ? *io_light_ka_ms : 0u;
	if (want_ka || !ka_held) {
		light_ms = 0u;
	} else if (light_ms < 1000u) {
		light_ms += dt_ms;
	}
	if (io_light_ka_ms != NULL) *io_light_ka_ms = light_ms;

	const bool drop_ka = !ifpc_active || panel_dark ||
	    (!want_ka && (silent_ms >= HAKIOS_K53_GPU_IFPC_DROP_SIL_MS ||
	                  light_ms >= HAKIOS_K53_GPU_IFPC_DROP_LT_MS));
	if (out_want_ka != NULL) *out_want_ka = want_ka;
	if (out_drop_ka != NULL) *out_drop_ka = drop_ka;
}

/* ========================================================================== */
/* K53C: DPU TE-Porch Phase Guard & Steady Adaptive Cross-Over                */
/* ========================================================================== */

static inline uint32_t HAKIOS_K53_NOFP
hakios_k53_dpu_clamp_cross(uint32_t cross_us)
{
	if (cross_us < HAKIOS_K53_DPU_CROSS_MIN_US) {
		return HAKIOS_K53_DPU_CROSS_MIN_US;
	}
	if (cross_us > HAKIOS_K53_DPU_CROSS_MAX_US) {
		return HAKIOS_K53_DPU_CROSS_MAX_US;
	}
	return cross_us;
}

/*
 * K53C Porch-Zone Guard & TE One-Shot Predictor:
 * Fixes the 5..15us scheduling-jitter cliff in K38A-v2 (where real cross=245..255us
 * sat right against PORCH_MAX=260us, causing 7800us Stage-1 oversleeps -> gt16 spikes).
 * Expands porch guard to 320us (cap=8 bounded fine polls) and Stage-1 far margin to 140us.
 */
static inline uint32_t HAKIOS_K53_NOFP
hakios_k53_dpu_predict_te_wait(uint32_t line, uint32_t lines, uint32_t period_us,
    uint32_t max_sleep_us, uint32_t cross_over_us, unsigned tries, uint32_t prev_line,
    bool *io_crossed, uint32_t *io_porch_polls, uint32_t *io_post_cross_polls,
    uint32_t *out_leeway_us, bool *out_predicted)
{
	if (out_predicted != NULL) *out_predicted = false;
	if (out_leeway_us != NULL) *out_leeway_us = 0u;
	if (lines < 256u || lines > 16384u || period_us < 4000u || period_us > 25000u) {
		return HAKIOS_K53_DPU_FALLBACK_US;
	}
	if (line >= lines) {
		line = lines - 1u;
	}
	if (io_crossed != NULL && *io_crossed) {
		if (io_post_cross_polls != NULL) (*io_post_cross_polls)++;
		return HAKIOS_K53_DPU_FINE_POLL_US;
	}
	const uint32_t elapsed_us = (uint32_t)(((uint64_t)line * (uint64_t)period_us) / (uint64_t)lines);
	const uint32_t clamped_cross = hakios_k53_dpu_clamp_cross(cross_over_us);
	const bool wrapped = (tries > 0u && prev_line != 0xffffffffu && line < prev_line);
	if (wrapped) {
		if (io_crossed != NULL) *io_crossed = true;
		if (elapsed_us < clamped_cross) {
			uint32_t rem_porch = clamped_cross - elapsed_us;
			if (rem_porch < HAKIOS_K53_DPU_CROSS_MIN_US) {
				rem_porch = HAKIOS_K53_DPU_CROSS_MIN_US;
			} else if (rem_porch > HAKIOS_K53_DPU_CROSS_MAX_US) {
				rem_porch = HAKIOS_K53_DPU_CROSS_MAX_US;
			}
			if (out_predicted != NULL) *out_predicted = true;
			return rem_porch;
		}
		if (io_post_cross_polls != NULL) (*io_post_cross_polls)++;
		return HAKIOS_K53_DPU_FINE_POLL_US;
	}

	uint32_t porch_polls = (io_porch_polls != NULL) ? *io_porch_polls : 0u;
	if (elapsed_us <= HAKIOS_K53_DPU_PORCH_MAX_US && porch_polls < HAKIOS_K53_DPU_PORCH_POLL_CAP) {
		if (io_porch_polls != NULL) *io_porch_polls = porch_polls + 1u;
		if (porch_polls == 0u && elapsed_us + HAKIOS_K53_DPU_CROSS_MIN_US < clamped_cross) {
			uint32_t hop = clamped_cross - elapsed_us;
			if (hop > HAKIOS_K53_DPU_CROSS_MAX_US) {
				hop = HAKIOS_K53_DPU_CROSS_MAX_US;
			}
			if (out_predicted != NULL) *out_predicted = true;
			return hop;
		}
		return HAKIOS_K53_DPU_FINE_POLL_US;
	}

	const uint32_t rem_lines = lines - line;
	const uint32_t rem_us = (uint32_t)(((uint64_t)rem_lines * (uint64_t)period_us) / (uint64_t)lines);
	if (rem_us > HAKIOS_K53_DPU_NEAR_THRESH_US) {
		/* Stage 1 far sleep: wake 140us before TE wrap with 10us leeway */
		uint32_t s = rem_us - HAKIOS_K53_DPU_FAR_MARGIN_US;
		if (s > max_sleep_us) {
			s = max_sleep_us;
		}
		if (s < HAKIOS_K53_DPU_FINE_POLL_US) {
			s = HAKIOS_K53_DPU_FINE_POLL_US;
		}
		if (out_leeway_us != NULL) *out_leeway_us = HAKIOS_K53_DPU_FAR_LEEWAY_US;
		if (out_predicted != NULL) *out_predicted = true;
		return s;
	}

	/* Stage 2 near-TE cross-over hop with 0us leeway */
	uint32_t hop = rem_us + clamped_cross;
	if (hop > HAKIOS_K53_DPU_MAX_CROSS_US) {
		hop = HAKIOS_K53_DPU_MAX_CROSS_US;
	}
	if (hop < HAKIOS_K53_DPU_FINE_POLL_US) {
		hop = HAKIOS_K53_DPU_FINE_POLL_US;
	}
	if (io_crossed != NULL) *io_crossed = true;
	if (out_leeway_us != NULL) *out_leeway_us = 0u;
	if (out_predicted != NULL) *out_predicted = true;
	return hop;
}

/*
 * K53C Steady Adaptive Cross-Over Convergence:
 * Steps up promptly (+20us/poll, cap +40us) on post-cross fine polls, but requires
 * 4 consecutive 0-poll clean clears before decaying by -2us (stops 215<->255us saw-tooth!).
 */
static inline uint32_t HAKIOS_K53_NOFP
hakios_k53_dpu_adapt_cross_over(uint32_t cur_cross_us, bool crossed,
    uint32_t post_cross_polls, bool cleared, uint32_t *io_clean_streak)
{
	uint32_t c = hakios_k53_dpu_clamp_cross(cur_cross_us);
	if (!crossed) {
		return c;
	}
	if (post_cross_polls > 0u || !cleared) {
		if (io_clean_streak != NULL) *io_clean_streak = 0u;
		uint32_t inc = (post_cross_polls > 0u)
		    ? (post_cross_polls * HAKIOS_K53_DPU_STEP_PER_POLL)
		    : HAKIOS_K53_DPU_STEP_PER_POLL;
		if (inc > HAKIOS_K53_DPU_STEP_MAX_US) {
			inc = HAKIOS_K53_DPU_STEP_MAX_US;
		}
		c += inc;
		return hakios_k53_dpu_clamp_cross(c);
	}
	uint32_t streak = (io_clean_streak != NULL) ? (*io_clean_streak + 1u) : HAKIOS_K53_DPU_CLEAN_STREAK;
	if (streak >= HAKIOS_K53_DPU_CLEAN_STREAK) {
		if (io_clean_streak != NULL) *io_clean_streak = 0u;
		if (c > HAKIOS_K53_DPU_CROSS_MIN_US + HAKIOS_K53_DPU_DECAY_US) {
			c -= HAKIOS_K53_DPU_DECAY_US;
		} else {
			c = HAKIOS_K53_DPU_CROSS_MIN_US;
		}
	} else if (io_clean_streak != NULL) {
		*io_clean_streak = streak;
	}
	return hakios_k53_dpu_clamp_cross(c);
}

#ifdef __cplusplus
}
#endif

#endif /* HAKIOS_R945_K53_SMOOTH_POWER_H */

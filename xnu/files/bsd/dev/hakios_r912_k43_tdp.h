#ifndef HAKIOS_R912_K43_TDP_H
#define HAKIOS_R912_K43_TDP_H

/*
 * R912-K43: Pure-Integer (0-FP/SIMD) SM8550 Thermal-TDP & True-3D-Game Governor Core
 *
 * Shared single-source-of-truth header compiled into BOTH:
 *   - XNU kernel (`iokit/Kernel/hakios.gpu.cpp` & `bsd/dev/hakios.cpufreq.c`)
 *   - Host O2+ASan/UBSan unit test suite (`test_r912_k43.c`)
 *
 * Components:
 *   - K43A: True 3D game discriminator excluding system/compositor/capture/media daemons
 *           (`backboardd`, `replayd`, `mediaserverd`, `SpringBoard`, `MediaRemoteUI`,
 *            `ReplayKitAngel`, `ClockAngel`) with >=10 subs/s sustained rate & 2s idle decay.
 *   - K43B: Non-game all-core TDP smooth thermal ramp (`total_busy >= 350` from 74C; any
 *           non-game from 82C) + DDR 0x2400 cap, eliminating the 91.1-95.0C heat storm and
 *           95.0C 0ms cliff saw-tooth while leaving 1-2 core 120Hz scrolling, <82C app launch
 *           boost, real 3D gaming (`smoba`), and idle/dark power 100% untouched.
 *   - K43C: High-heat (`>=80C`) non-game CLPC frame-deadline bound preventing 28x/s positive
 *           thermal feedback and `ddr_interactive=0x3fff` runaway.
 *
 * Kill-Switch: boot-arg `cpufreq_k43_tdp=0` reverts runtime policy cleanly to r910 (0 B default).
 */

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(__aarch64__) && defined(__clang__)
#define HAKIOS_K43_NOFP __attribute__((target("no-fp-armv8,no-neon")))
#else
#define HAKIOS_K43_NOFP
#endif

#define HAKIOS_K43_GAME_MIN_SUBS_PER_SEC   10u
#define HAKIOS_K43_ALLCORE_BUSY_THRESH     350u
#define HAKIOS_K43_TDP_T1_MC               74000
#define HAKIOS_K43_TDP_T2_MC               78000
#define HAKIOS_K43_TDP_T3_MC               82000
#define HAKIOS_K43_TDP_T4_MC               86000
#define HAKIOS_K43_CLPC_BOUND_TEMP_MC      80000
#define HAKIOS_K43_HARD_WALL_MC            95000

static inline bool HAKIOS_K43_NOFP
hakios_k43_streq(const char *a, const char *b)
{
	if (a == NULL || b == NULL) {
		return false;
	}
	for (size_t i = 0u; i < 64u; i++) {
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

/*
 * K43A: Identify non-game system compositors / screen recorders / media / aperture daemons
 * whose GPU submissions (e.g. backboardd 5311 CB/5s, replayd 60fps NV12 compute) must NEVER
 * falsely trigger the 95C esports thermal profile.
 */
static inline bool HAKIOS_K43_NOFP
hakios_k43_is_nongame_system_proc(const char *proc_name)
{
	if (proc_name == NULL || proc_name[0] == '\0') {
		return true;
	}
	return hakios_k43_streq(proc_name, "backboardd") ||
	       hakios_k43_streq(proc_name, "replayd") ||
	       hakios_k43_streq(proc_name, "mediaserverd") ||
	       hakios_k43_streq(proc_name, "SpringBoard") ||
	       hakios_k43_streq(proc_name, "MediaRemoteUI") ||
	       hakios_k43_streq(proc_name, "ReplayKitAngel") ||
	       hakios_k43_streq(proc_name, "ClockAngel");
}

/*
 * K43A: Lock-friendly / pure-integer state machine for true 3D game detection.
 * - Call `hakios_k43_game_note_submit()` on every non-system GPU submission.
 * - Call `hakios_k43_game_is_active()` lock-freely from cpufreq governor poll.
 * Window duration `win_ticks` is 1 second in platform ticks; idle expiry is 2 * win_ticks.
 */
typedef struct {
	uint64_t win_start_ticks;
	uint64_t last_active_ticks;
	uint32_t win_subs;
	uint32_t active;
} hakios_k43_game_tracker_t;

static inline bool HAKIOS_K43_NOFP
hakios_k43_game_note_submit(hakios_k43_game_tracker_t *tr, bool is_nongame_system,
    uint64_t now_ticks, uint64_t one_sec_ticks)
{
	if (tr == NULL || one_sec_ticks == 0ULL) {
		return false;
	}
	if (is_nongame_system) {
		return tr->active != 0u;
	}
	if (tr->win_start_ticks == 0ULL || now_ticks < tr->win_start_ticks ||
	    (now_ticks - tr->win_start_ticks) >= one_sec_ticks) {
		/* Roll over completed 1s window: keep active only if previous window qualified
		 * or idle grace (< 2s since last active) has not elapsed yet. */
		if (tr->win_subs < HAKIOS_K43_GAME_MIN_SUBS_PER_SEC) {
			if (tr->last_active_ticks == 0ULL || now_ticks < tr->last_active_ticks ||
			    (now_ticks - tr->last_active_ticks) >= (one_sec_ticks * 2ULL)) {
				tr->active = 0u;
			}
		}
		tr->win_start_ticks = now_ticks;
		tr->win_subs = 1u;
	} else {
		if (tr->win_subs < 0xffffffffu) {
			tr->win_subs++;
		}
	}
	if (tr->win_subs >= HAKIOS_K43_GAME_MIN_SUBS_PER_SEC) {
		tr->active = 1u;
		tr->last_active_ticks = now_ticks;
	}
	return tr->active != 0u;
}

static inline bool HAKIOS_K43_NOFP
hakios_k43_game_is_active(uint32_t active_flag, uint64_t last_active_ticks,
    uint64_t now_ticks, uint64_t one_sec_ticks)
{
	if (active_flag == 0u || one_sec_ticks == 0ULL || last_active_ticks == 0ULL) {
		return false;
	}
	if (now_ticks < last_active_ticks) {
		return true;
	}
	return (now_ticks - last_active_ticks) < (one_sec_ticks * 2ULL);
}

/*
 * K43A: Combined game_active / hold_3d predicate for cpufreq governor.
 * When `k43_enabled == 0`, falls back bit-for-bit to r910 (`gpu_busy >= 25u`).
 */
static inline bool HAKIOS_K43_NOFP
hakios_k43_is_game_active(uint32_t k43_enabled, bool panel_dark, bool frame_active,
    uint32_t gpu_busy, bool gpu_3d_game_active)
{
	if (panel_dark || !frame_active || gpu_busy < 25u) {
		return false;
	}
	if (k43_enabled == 0u) {
		return true;
	}
	return gpu_3d_game_active;
}

static inline bool HAKIOS_K43_NOFP
hakios_k43_is_hold_3d(uint32_t k43_enabled, bool touch_held, bool frame_active,
    uint32_t gpu_busy, bool gpu_3d_game_active)
{
	if (!touch_held || !frame_active || gpu_busy < 25u) {
		return false;
	}
	if (k43_enabled == 0u) {
		return true;
	}
	return gpu_3d_game_active;
}

/*
 * K43B: Non-game all-core smooth TDP ceiling (strictly <= base_pct, monotonically non-increasing).
 *
 * Bands (when k43_enabled != 0 && !game_or_hold && !launch_cool && temp_mc < 95000):
 *   - temp >= 86C (any non-game):              c0=48%, c1=64%, c2=50%
 *   - temp [82, 86)C (any non-game):           c0=50%, c1=70%, c2=56%
 *   - temp [78, 82)C && total_busy >= 350:     c0=54%, c1=76%, c2=62%
 *   - temp [74, 78)C && total_busy >= 350:     c0=58%, c1=84%, c2=72%
 *   - otherwise (1-2 core scroll, <74C, game, cool launch, idle): untouched (`base_pct`).
 */
static inline uint32_t HAKIOS_K43_NOFP
hakios_k43_tdp_cap_pct(uint32_t k43_enabled, uint32_t domain, int temp_mc,
    uint32_t total_busy, bool game_or_hold, bool launch_cool, uint32_t base_pct,
    bool *out_engaged)
{
	if (out_engaged != NULL) {
		*out_engaged = false;
	}
	if (k43_enabled == 0u || game_or_hold || launch_cool || temp_mc >= HAKIOS_K43_HARD_WALL_MC) {
		return base_pct;
	}
	uint32_t tdp_pct = 100u;
	bool band_hit = false;
	if (temp_mc >= HAKIOS_K43_TDP_T4_MC) {
		tdp_pct = (domain == 0u) ? 48u : (domain == 1u ? 64u : 50u);
		band_hit = true;
	} else if (temp_mc >= HAKIOS_K43_TDP_T3_MC) {
		tdp_pct = (domain == 0u) ? 50u : (domain == 1u ? 70u : 56u);
		band_hit = true;
	} else if (temp_mc >= HAKIOS_K43_TDP_T2_MC && total_busy >= HAKIOS_K43_ALLCORE_BUSY_THRESH) {
		tdp_pct = (domain == 0u) ? 54u : (domain == 1u ? 76u : 62u);
		band_hit = true;
	} else if (temp_mc >= HAKIOS_K43_TDP_T1_MC && total_busy >= HAKIOS_K43_ALLCORE_BUSY_THRESH) {
		tdp_pct = (domain == 0u) ? 58u : (domain == 1u ? 84u : 72u);
		band_hit = true;
	}
	if (band_hit && tdp_pct < base_pct) {
		if (out_engaged != NULL) {
			*out_engaged = true;
		}
		return tdp_pct;
	}
	return base_pct;
}

/*
 * K43B: Non-game high-heat DDR cap to 0x2400 (prevents 0x3fff max-rail bake during
 * sustained multi-core media/capture while preserving 0x3fff for cool scrolling/launches & 3D games).
 */
static inline bool HAKIOS_K43_NOFP
hakios_k43_should_cap_ddr_2400(uint32_t k43_enabled, int temp_mc, uint32_t total_busy,
    bool game_or_hold, bool launch_cool)
{
	if (k43_enabled == 0u || game_or_hold || launch_cool) {
		return false;
	}
	if (temp_mc >= HAKIOS_K43_TDP_T3_MC) {
		return true;
	}
	if (temp_mc >= HAKIOS_K43_TDP_T2_MC && total_busy >= HAKIOS_K43_ALLCORE_BUSY_THRESH) {
		return true;
	}
	return false;
}

/*
 * K43C: Non-game high-heat (>=80C) CLPC deadline bound.
 * Breaks the 28x/s CLPC -> 98%/88% + DDR 0x3fff positive thermal feedback loop.
 */
static inline bool HAKIOS_K43_NOFP
hakios_k43_should_bound_clpc(uint32_t k43_enabled, int temp_mc, bool game_or_hold)
{
	return (k43_enabled != 0u) && !game_or_hold && (temp_mc >= HAKIOS_K43_CLPC_BOUND_TEMP_MC);
}

#ifdef __cplusplus
}
#endif

#endif /* HAKIOS_R912_K43_TDP_H */

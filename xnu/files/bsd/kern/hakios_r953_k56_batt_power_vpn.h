#ifndef HAKIOS_R953_K56_BATT_POWER_VPN_H
#define HAKIOS_R953_K56_BATT_POWER_VPN_H

/*
 * R953-K56: Real-Time Battery Refresh + Deep Anti-Heat Low-Power + VPN Exemption
 *           (0-FP/SIMD, pure integer freestanding C11 / C++ compatible header)
 *
 * Single-source-of-truth header compiled into BOTH:
 *   - XNU kernel (`hakios.cpufreq.c`, `hakios.fuxi_adreno.c`, `hakios.adsp.c`,
 *                 `hakios.battery.c`, `hakios.battery.cpp`)
 *   - Host O2 + ASan/UBSan unit test suite (`test_r953_k56_batt_power_vpn.c`)
 *
 * Strictly layered on top of R947-K55 (preserving K55A/B/D, K54C bg E-core,
 * K53C DPU 320us porch lock, K52, K51, K50, and K17..K49) with 0 B default
 * boot-args delta and independent per-subsystem kill-switches:
 *   - `cpufreq_k56_power=0`
 *   - `fuxi_gpu_k56=0`
 *   - `battmgr_k56=0`
 *   - `adsp_k56_link_eco=0`
 */

#include <stddef.h>
#include <stdint.h>
#ifndef __cplusplus
#include <stdbool.h>
#endif

#if defined(__aarch64__) && defined(__clang__)
#define HAKIOS_K56_NOFP __attribute__((target("no-fp-armv8,no-neon")))
#else
#define HAKIOS_K56_NOFP
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Battery / ADSP K56D constants ---- */
#define HAKIOS_K56_BATTMGR_LIT_SECONDS    15u
#define HAKIOS_K56_BATTMGR_DARK_SECONDS   60u
#define HAKIOS_K56_BATTMGR_DEBOUNCE_MS    2000u
#define HAKIOS_K56_IOPM_MIN_NOTIFY_MS     5000u
#define HAKIOS_K56_IOPM_MAX_SILENCE_MS    15000u
#define HAKIOS_K56_LINK_BASE_US           1000u
#define HAKIOS_K56_LINK_STEP_US           1000u
#define HAKIOS_K56_LINK_IDLE_MAX_US       4000u

/* ---- CPUFreq / CLPC / GPU K56A/B constants ---- */
#define HAKIOS_K56_CLPC_COOLDOWN_MS       60u
#define HAKIOS_K56_GPU_TOUCH_MS           180u
#define HAKIOS_K56_GPU_ANIM_MS            120u
#define HAKIOS_K56_GPU_DL_ANIM_US         3600u
#define HAKIOS_K56_GPU_DL_HEAVY_US        4400u
#define HAKIOS_K56_GPU_SIL_DROP_MS        60u
#define HAKIOS_K56_GPU_SIL_OPP2_MS        160u
#define HAKIOS_K56_GPU_SIL_OPP1_MS        500u
#define HAKIOS_K56_GPU_STEPDOWN_MS        100u
#define HAKIOS_K56_GPU_KA_SIL_DROP_MS     40u
#define HAKIOS_K56_GPU_KA_LIGHT_MAX_MS    120u

/* ========================================================================== *
 * K56D: Battery Amperage Sign Normalization, TimeRemaining, Event Debounce   *
 *       & ADSP link_thread Adaptive Idle Backoff                             *
 * ========================================================================== */

static inline int32_t HAKIOS_K56_NOFP
hakios_k56_normalize_amperage_ma(int32_t current_ua, int32_t status, bool external)
{
	int32_t ma = current_ua / 1000;
	/* Apple IOPMPowerSource convention: < 0 discharging, >= 0 charging */
	if ((!external || status == 2) && ma > 0) {
		ma = -ma;
	} else if (external && status == 1 && ma < 0) {
		ma = -ma;
	}
	return ma;
}

static inline int32_t HAKIOS_K56_NOFP
hakios_k56_time_remaining_min(int32_t charge_uah, int32_t full_uah,
    int32_t norm_ma, bool external, bool charging)
{
	if (!external && charge_uah > 0 && norm_ma < -1) {
		int64_t denom = (int64_t)(-norm_ma) * 1000LL;
		int64_t mins = ((int64_t)charge_uah * 60LL) / denom;
		if (mins < 1LL) {
			return 1;
		}
		if (mins > 9999LL) {
			return 9999;
		}
		return (int32_t)mins;
	}
	if (external && charging && full_uah > charge_uah && charge_uah >= 0 && norm_ma > 1) {
		int64_t rem_uah = (int64_t)(full_uah - charge_uah);
		int64_t denom = (int64_t)norm_ma * 1000LL;
		int64_t mins = (rem_uah * 60LL) / denom;
		if (mins < 1LL) {
			return 1;
		}
		if (mins > 9999LL) {
			return 9999;
		}
		return (int32_t)mins;
	}
	if (external && !charging) {
		return 0;
	}
	return 0xffff;
}

static inline bool HAKIOS_K56_NOFP
hakios_k56_iopm_should_push(bool k56_en, bool state_changed, bool telem_changed,
    bool force_post_reg, uint64_t elapsed_ms)
{
	if (state_changed || force_post_reg) {
		return true;
	}
	if (k56_en) {
		if (telem_changed && elapsed_ms >= (uint64_t)HAKIOS_K56_IOPM_MIN_NOTIFY_MS) {
			return true;
		}
		return elapsed_ms >= (uint64_t)HAKIOS_K56_IOPM_MAX_SILENCE_MS;
	}
	return elapsed_ms >= 30000ULL;
}

static inline uint32_t HAKIOS_K56_NOFP
hakios_k56_battmgr_poll_seconds(bool k56_en, bool is_dark)
{
	if (k56_en) {
		return is_dark ? HAKIOS_K56_BATTMGR_DARK_SECONDS : HAKIOS_K56_BATTMGR_LIT_SECONDS;
	}
	return is_dark ? 30u : 2u;
}

static inline uint32_t HAKIOS_K56_NOFP
hakios_k56_battmgr_debounce_wait_ms(bool k56_en, bool usb_urgent, uint64_t since_last_poll_ms)
{
	if (!k56_en || usb_urgent || since_last_poll_ms >= (uint64_t)HAKIOS_K56_BATTMGR_DEBOUNCE_MS) {
		return 0u;
	}
	return (uint32_t)((uint64_t)HAKIOS_K56_BATTMGR_DEBOUNCE_MS - since_last_poll_ms);
}

static inline uint32_t HAKIOS_K56_NOFP
hakios_k56_link_sleep_us(uint32_t idle_loops, bool eco_en)
{
	if (!eco_en || idle_loops == 0u) {
		return HAKIOS_K56_LINK_BASE_US;
	}
	if (idle_loops >= 3u) {
		return HAKIOS_K56_LINK_IDLE_MAX_US;
	}
	uint32_t us = HAKIOS_K56_LINK_BASE_US + (idle_loops * HAKIOS_K56_LINK_STEP_US);
	return (us > HAKIOS_K56_LINK_IDLE_MAX_US) ? HAKIOS_K56_LINK_IDLE_MAX_US : us;
}

/* ========================================================================== *
 * K56A: CPUFreq / CLPC / DDR Anti-Heat Low-Power (Zero 120Hz Regression)     *
 * ========================================================================== */

static inline uint32_t HAKIOS_K56_NOFP
hakios_k56_cap_pct(uint32_t d, int temp_mc, bool game_or_hold,
    bool dom_interactive, bool frame_active, uint32_t total_busy)
{
	if (game_or_hold) {
		return 100u;
	}
	uint32_t pct;
	if (temp_mc < 64000) {
		pct = (d == 0u) ? 60u : (d == 1u ? 84u : 78u);
	} else if (temp_mc < 68000) {
		pct = (d == 0u) ? 52u : (d == 1u ? 74u : 68u);
	} else if (temp_mc < 72000) {
		pct = (d == 0u) ? 44u : (d == 1u ? 64u : 58u);
	} else if (temp_mc < 76000) {
		pct = (d == 0u) ? 36u : (d == 1u ? 54u : 48u);
	} else if (temp_mc < 80000) {
		pct = (d == 0u) ? 28u : (d == 1u ? 44u : 38u);
	} else {
		pct = (d == 0u) ? 22u : (d == 1u ? 36u : 30u);
	}
	if (!dom_interactive && !frame_active) {
		pct = (pct > 10u) ? (pct - 8u) : 2u;
		if (total_busy < 120u) {
			uint32_t quiet_lim = (d == 0u) ? 24u : (d == 1u ? 42u : 36u);
			if (pct > quiet_lim) {
				pct = quiet_lim;
			}
		}
	}
	return pct;
}

static inline uint32_t HAKIOS_K56_NOFP
hakios_k56_cap_override(uint32_t d, uint32_t cap, uint32_t top, int temp_mc,
    bool game_or_hold, bool dom_interactive, bool frame_active, uint32_t total_busy)
{
	if (game_or_hold || top == 0u) {
		return cap;
	}
	uint32_t pct = hakios_k56_cap_pct(d, temp_mc, false, dom_interactive, frame_active, total_busy);
	uint32_t lim = (top * pct) / 100u;
	return (lim < cap) ? lim : cap;
}

static inline uint32_t HAKIOS_K56_NOFP
hakios_k56_b_high_row(uint32_t d, uint32_t top, uint32_t cap, int temp_mc,
    bool dom_interactive, bool frame_active, uint32_t b)
{
	uint32_t pct;
	if (d == 0u) {
		pct = (b >= 92u && dom_interactive) ? 54u : 44u;
	} else if (d == 1u) {
		if (dom_interactive) {
			pct = (temp_mc < 70000) ? 80u : 68u;
		} else {
			pct = (frame_active && temp_mc < 70000) ? 68u : 56u;
		}
	} else {
		if (dom_interactive) {
			pct = (temp_mc < 70000) ? 74u : 60u;
		} else {
			pct = (frame_active && temp_mc < 70000) ? 62u : 48u;
		}
	}
	uint32_t r = (top * pct) / 100u;
	return (r > cap) ? cap : r;
}

static inline uint32_t HAKIOS_K56_NOFP
hakios_k56_lit_idle_row(uint32_t d, uint32_t top, uint32_t cap, bool lit_floor_en,
    bool dom_interactive, bool game_or_hold, uint32_t total_busy, uint32_t dom_busy)
{
	if (!lit_floor_en || top == 0u) {
		return 0u;
	}
	uint32_t pct;
	if (game_or_hold) {
		pct = (d == 0u) ? 20u : (d == 1u ? 30u : 26u);
	} else if (dom_interactive) {
		pct = (d == 0u) ? 8u : (d == 1u ? 20u : 16u);
	} else if (total_busy >= 85u || dom_busy >= 32u) {
		pct = (d == 0u) ? 6u : (d == 1u ? 14u : 10u);
	} else {
		/* Quiet lit screen: zero C0/C2 idle pin, minimal C1 responsiveness */
		pct = (d == 1u) ? 4u : 0u;
	}
	uint32_t r = (top * pct) / 100u;
	return (r > cap) ? cap : r;
}

static inline uint32_t HAKIOS_K56_NOFP
hakios_k56_mid_pct(bool lit_floor_en, bool dom_interactive, bool game_or_hold, uint32_t total_busy)
{
	if (game_or_hold) {
		return 52u;
	}
	if (!lit_floor_en) {
		return 26u;
	}
	if (dom_interactive) {
		return 40u;
	}
	return (total_busy >= 85u) ? 34u : 26u;
}

static inline uint32_t HAKIOS_K56_NOFP
hakios_k56_high_pct(bool dom_interactive, bool game_or_hold)
{
	if (game_or_hold) {
		return 92u;
	}
	return dom_interactive ? 72u : 58u;
}

static inline uint32_t HAKIOS_K56_NOFP
hakios_k56_boost_b_pct(uint32_t d, bool deadline_boosted, bool launch_boosted,
    bool anim_boosted, bool boosted, bool game_or_hold, bool sustained_3d,
    bool k40_launch, int temp_mc, uint32_t b)
{
	if (deadline_boosted) {
		if (game_or_hold) {
			return (d == 1u) ? 98u : (d == 0u ? 52u : 88u);
		}
		return (d == 1u) ? 84u : (d == 0u ? ((b >= 35u) ? 44u : 0u) : 76u);
	}
	if (launch_boosted) {
		if (temp_mc >= 74000 && !game_or_hold) {
			return (d == 1u) ? 82u : (d == 0u ? ((b >= 35u) ? 48u : 38u) : 78u);
		}
		uint32_t x3_lb = (k40_launch && !sustained_3d && temp_mc < 82000) ? 98u : 92u;
		return (d == 1u) ? 94u : (d == 0u ? ((b >= 35u) ? 58u : 44u) : x3_lb);
	}
	if (anim_boosted) {
		return (d == 1u) ? 68u : (d == 0u ? ((b >= 35u) ? 42u : 0u) : 62u);
	}
	if (boosted) {
		uint32_t c0_b = (b >= 35u) ? 48u : 36u;
		return (d == 1u) ? 82u : (d == 0u ? c0_b : 76u);
	}
	/* fling_active */
	uint32_t c0_f = (b >= 35u) ? 46u : 34u;
	return (d == 1u) ? 78u : (d == 0u ? c0_f : 72u);
}

static inline uint32_t HAKIOS_K56_NOFP
hakios_k56_frame_active_pct(uint32_t d, uint32_t b, int temp_mc)
{
	if (d == 0u) {
		return (b >= 28u) ? 24u : 0u;
	}
	if (d == 1u) {
		if (b >= 45u) {
			return (temp_mc < 72000) ? 48u : 42u;
		}
		if (b >= 24u) {
			return (temp_mc < 72000) ? 38u : 32u;
		}
		return 0u;
	}
	if (b >= 50u) {
		return (temp_mc < 72000) ? 44u : 38u;
	}
	if (b >= 28u) {
		return (temp_mc < 72000) ? 34u : 28u;
	}
	return 0u;
}

static inline void HAKIOS_K56_NOFP
hakios_k56_stepdown_thresholds(bool panel_dark, bool dom_interactive, bool frame_active,
    uint32_t *out_mid_ms, uint32_t *out_idle_ms)
{
	if (panel_dark) {
		*out_mid_ms = 36u;
		*out_idle_ms = 72u;
	} else if (dom_interactive) {
		*out_mid_ms = 120u;
		*out_idle_ms = 320u;
	} else if (frame_active) {
		*out_mid_ms = 90u;
		*out_idle_ms = 220u;
	} else {
		*out_mid_ms = 60u;
		*out_idle_ms = 150u;
	}
}

/*
 * K56A CLPC leak cure:
 * - Non-interactive (`eco_dl_boost`) NEVER arms `cpufreq_deadline_boost_until`
 *   (which leaked into governor `deadline_boosted -> dom_interactive -> 98/52/88%`),
 *   and only fires a mild one-shot boost on genuine severe late frames.
 * - Interactive mild jitters (`!late_swap && gpu_wait < 4200 && frame_dt < 12000`)
 *   respect a 60ms cooldown to eliminate 785/min CLPC storms while keeping 0ms
 *   instant rescue on real `late_swap` or heavy GPU waits.
 */
static inline bool HAKIOS_K56_NOFP
hakios_k56_clpc_should_arm_boost(bool k56_en, bool eco_dl_boost, bool late_swap,
    uint32_t frame_dt_us, uint32_t gpu_wait_us, uint64_t since_last_ms,
    bool *out_arm_deadline_until, bool *out_allow_fast_boost)
{
	if (!k56_en) {
		*out_arm_deadline_until = true;
		*out_allow_fast_boost = true;
		return true;
	}
	if (eco_dl_boost) {
		*out_arm_deadline_until = false;
		bool severe = late_swap || gpu_wait_us >= 5600u || frame_dt_us >= 14000u;
		*out_allow_fast_boost = severe;
		return severe;
	}
	bool mild_jitter = !late_swap && (gpu_wait_us < 4200u) && (frame_dt_us < 12000u);
	if (mild_jitter && since_last_ms < (uint64_t)HAKIOS_K56_CLPC_COOLDOWN_MS) {
		*out_arm_deadline_until = false;
		*out_allow_fast_boost = false;
		return false;
	}
	*out_arm_deadline_until = true;
	*out_allow_fast_boost = true;
	return true;
}

static inline uint32_t HAKIOS_K56_NOFP
hakios_k56_ddr_next_vote(uint32_t prev_ddr, uint32_t ddr_idle_vote, uint32_t ddr_game_vote,
    bool panel_dark, bool game_or_hold, bool k43_ddr_cap2400,
    bool boosted, bool anim_boosted, bool launch_boosted, bool ddr_interactive,
    bool fling_active, bool touch_held, bool frame_active, bool ddr_launch_burst,
    uint32_t video_ddr_min, uint32_t total_busy, uint32_t c1_busy, uint32_t c2_busy,
    int temp_mc, uint32_t dt_ms, uint32_t *ddr_hi_drop_ms, uint32_t *ddr_idle_ms)
{
	(void)k43_ddr_cap2400;
	if (panel_dark) {
		*ddr_hi_drop_ms = 0u;
		if (*ddr_idle_ms < 50u) {
			*ddr_idle_ms += dt_ms;
		}
		if (*ddr_idle_ms >= 50u) {
			return ddr_idle_vote;
		}
		return (prev_ddr > 0x0800u) ? 0x0800u : prev_ddr;
	}
	/* True 3D game keeps full ddr_game_vote (0x3fff) below 95C */
	if (game_or_hold && temp_mc < 95000) {
		*ddr_hi_drop_ms = 0u;
		*ddr_idle_ms = 0u;
		return ddr_game_vote;
	}
	/* Non-game NEVER locks 0x3fff: cap at 0x2400 (LPDDR5X high bandwidth) */
	bool want_2400 = false;
	if (launch_boosted && temp_mc < 80000) {
		want_2400 = true;
	} else if ((boosted || anim_boosted || ddr_interactive || fling_active) && temp_mc < 72000) {
		want_2400 = true;
	} else if (boosted && temp_mc < 78000) {
		want_2400 = true;
	} else if ((ddr_launch_burst || video_ddr_min >= 0x2400u) && temp_mc < 72000) {
		want_2400 = true;
	} else if (frame_active && temp_mc < 70000 && (c1_busy >= 82u || c2_busy >= 82u)) {
		want_2400 = true;
	}
	if (want_2400) {
		*ddr_hi_drop_ms = 0u;
		*ddr_idle_ms = 0u;
		return 0x2400u;
	}
	if (prev_ddr > 0x2400u) {
		*ddr_hi_drop_ms = 0u;
		*ddr_idle_ms = 0u;
		return 0x2400u;
	}
	if (prev_ddr > 0x1000u) {
		uint32_t hold_ms = (ddr_interactive || fling_active) ? 60u : 40u;
		*ddr_hi_drop_ms += dt_ms;
		*ddr_idle_ms = 0u;
		if (*ddr_hi_drop_ms < hold_ms) {
			return prev_ddr;
		}
		*ddr_hi_drop_ms = 0u;
		return 0x1000u;
	}
	bool need_1000 = (touch_held && temp_mc < 76000) ||
	    (frame_active && temp_mc < 74000 && (total_busy >= 95u || c1_busy >= 45u || c2_busy >= 45u)) ||
	    (video_ddr_min >= 0x1000u && temp_mc < 74000) ||
	    (total_busy >= 130u && temp_mc < 76000);
	if (need_1000) {
		*ddr_hi_drop_ms = 0u;
		*ddr_idle_ms = 0u;
		return 0x1000u;
	}
	*ddr_hi_drop_ms = 0u;
	if (*ddr_idle_ms < 240u) {
		*ddr_idle_ms += dt_ms;
	}
	if (*ddr_idle_ms >= 240u) {
		return ddr_idle_vote;
	}
	if (*ddr_idle_ms >= 120u && prev_ddr > 0x0800u) {
		return 0x0800u;
	}
	return (prev_ddr > 0x1000u) ? 0x1000u : prev_ddr;
}

static inline bool HAKIOS_K56_NOFP
hakios_k56_eval_idle_cadence(bool all_at_idle, uint32_t cur_ddr, bool panel_dark,
    bool any_interact, bool frame_active, bool game_active, uint32_t total_busy,
    uint32_t *out_sleep_ms)
{
	if (all_at_idle && cur_ddr <= 0x1000u && !any_interact && !frame_active && !game_active) {
		*out_sleep_ms = panel_dark ? 500u : 200u;
		return true;
	}
	if (all_at_idle && cur_ddr <= 0x1000u && !any_interact && !game_active && total_busy < 85u) {
		*out_sleep_ms = 80u;
		return true;
	}
	if (any_interact || game_active) {
		*out_sleep_ms = 16u;
		return false;
	}
	if (frame_active) {
		*out_sleep_ms = (total_busy < 100u) ? 50u : 16u;
		return false;
	}
	*out_sleep_ms = 64u;
	return false;
}

/* ========================================================================== *
 * K56B: Adreno 740 GPU Anti-Linger DVFS + Thermal Guard + Fast IFPC Drop     *
 * ========================================================================== */

static inline uint32_t HAKIOS_K56_NOFP
hakios_k56_gpu_thermal_cap(uint32_t base_cap, int gpu_mc, int soc_mc, bool heavy_3d)
{
	if (heavy_3d) {
		return base_cap;
	}
	uint32_t lim = base_cap;
	if (gpu_mc >= 86000 || soc_mc >= 90000) {
		lim = 3u;
	} else if (gpu_mc >= 82000 || soc_mc >= 86000) {
		lim = 4u;
	} else if (gpu_mc >= 78000 || soc_mc >= 82000) {
		lim = 5u;
	} else if (gpu_mc >= 74000 || soc_mc >= 78000) {
		lim = 6u;
	}
	return (lim < base_cap) ? lim : base_cap;
}

static inline uint32_t HAKIOS_K56_NOFP
hakios_k56_gpu_target_opp(uint32_t cur_opp, uint32_t cap, bool panel_dark,
    uint32_t dsub, uint32_t dsub_80ms, uint32_t busy_pct, uint32_t eff_work_us,
    uint64_t sil_ms, bool anim_boosted, bool touch_boosted, bool burst_boosted,
    bool heavy_boosted, uint32_t dt_ms, uint32_t *idle_ms, uint32_t *low_ms)
{
	uint32_t want = cur_opp;
	bool true_heavy = heavy_boosted || (busy_pct >= 50u) ||
	    (eff_work_us >= 4500u && busy_pct >= 35u);

	if (dsub == 0u && !anim_boosted && !touch_boosted && !heavy_boosted &&
	    sil_ms >= (uint64_t)HAKIOS_K56_GPU_SIL_DROP_MS) {
		*low_ms = 0u;
		if (*idle_ms < HAKIOS_K56_GPU_SIL_OPP1_MS) {
			*idle_ms += dt_ms;
		}
		if (panel_dark || sil_ms >= (uint64_t)HAKIOS_K56_GPU_SIL_OPP1_MS) {
			want = 1u;
		} else if (sil_ms >= (uint64_t)HAKIOS_K56_GPU_SIL_OPP2_MS) {
			want = (cap < 2u) ? cap : 2u;
		} else {
			want = (cap < 3u) ? cap : 3u;
		}
		return (want > cap) ? cap : want;
	}

	*idle_ms = 0u;
	uint32_t target;
	if (true_heavy) {
		target = cap;
	} else if (anim_boosted) {
		target = (cap < 6u) ? cap : 6u;
	} else if (touch_boosted || burst_boosted || busy_pct >= 28u || dsub_80ms >= 22u) {
		target = (cap < 5u) ? cap : 5u;
	} else if (busy_pct >= 12u || dsub_80ms >= 8u || (cur_opp <= 1u && dsub > 0u)) {
		target = (cap < 3u) ? cap : 3u;
	} else {
		target = (cap < 2u) ? cap : 2u;
	}

	if (cur_opp < target) {
		want = target;
		*low_ms = 0u;
	} else if (cur_opp > target) {
		*low_ms += dt_ms;
		if (*low_ms >= HAKIOS_K56_GPU_STEPDOWN_MS) {
			want = target;
			*low_ms = 0u;
		}
	} else {
		*low_ms = 0u;
	}
	return (want > cap) ? cap : want;
}

static inline void HAKIOS_K56_NOFP
hakios_k56_gpu_ifpc_ka_update(bool ifpc_active, bool panel_dark, bool ka_held,
    uint32_t busy_pct, uint32_t eff_work_us, bool touch_boosted, bool heavy_boosted,
    uint64_t sil_ms, uint32_t dt_ms, uint32_t *light_ka_ms,
    bool *out_want_ka, bool *out_drop_ka)
{
	if (!ifpc_active || panel_dark) {
		*light_ka_ms = 0u;
		*out_want_ka = false;
		*out_drop_ka = ka_held;
		return;
	}
	bool heavy_work = heavy_boosted || (busy_pct >= 40u) ||
	    (eff_work_us >= 4000u && busy_pct >= 25u);
	bool light_work = !heavy_work && (touch_boosted || busy_pct >= 22u);

	if (heavy_work) {
		*light_ka_ms = 0u;
		*out_want_ka = true;
		*out_drop_ka = false;
		return;
	}
	if (sil_ms >= (uint64_t)HAKIOS_K56_GPU_KA_SIL_DROP_MS) {
		*light_ka_ms = 0u;
		*out_want_ka = false;
		*out_drop_ka = ka_held;
		return;
	}
	if (light_work) {
		if (ka_held) {
			if (*light_ka_ms < HAKIOS_K56_GPU_KA_LIGHT_MAX_MS) {
				*light_ka_ms += dt_ms;
			}
			if (*light_ka_ms >= HAKIOS_K56_GPU_KA_LIGHT_MAX_MS) {
				*out_want_ka = false;
				*out_drop_ka = true;
				return;
			}
		} else {
			*light_ka_ms = 0u;
		}
		*out_want_ka = true;
		*out_drop_ka = false;
		return;
	}
	*light_ka_ms = 0u;
	*out_want_ka = false;
	*out_drop_ka = ka_held;
}

#ifdef __cplusplus
}
#endif

#endif /* HAKIOS_R953_K56_BATT_POWER_VPN_H */

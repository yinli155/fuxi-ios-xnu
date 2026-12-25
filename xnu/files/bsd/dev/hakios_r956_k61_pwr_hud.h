#ifndef HAKIOS_R956_K61_PWR_HUD_H
#define HAKIOS_R956_K61_PWR_HUD_H

/*
 * R956-K61: Floating HUD `0mA` Fix (AppleSmartBattery + 64-bit Signed Amperage +
 *           BatteryData + Fuxi Sign + Silent Live Refresh) & Lit-Screen Daily
 *           Power Slimdown (Zero 120Hz Regression, 0-FP/SIMD Pure Integer Header)
 *
 * Single-source-of-truth header compiled into BOTH:
 *   - XNU kernel (`hakios.battery.cpp`, `hakios.battery.c`, `hakios.adsp.c`,
 *                 `hakios.cpufreq.c`, `hakios.fuxi_adreno.c`, `hakios.mpss.c`)
 *   - Host O2 + ASan/UBSan unit test suite (`test_r956_k61_pwr_hud.c`)
 *
 * Strictly layered on top of R955-v3 / R954-K57 / R953-K56 with 0 B default
 * boot-args delta and independent per-subsystem kill-switches:
 *   - `battmgr_k61_hud=0`       (K61H: AppleSmartBattery + 64b amp + BatteryData + fuxi sign + 3s live sync)
 *   - `battmgr_k61_lit_poll_s`  (K61H: lit battmgr poll seconds, default 3, clamped 2..15; dark stays 60s)
 *   - `cpufreq_k61_lit_eco=0`   (K61A: CLPC 30/60fps storm cure + non-interactive CPU sweet-spot)
 *   - `fuxi_gpu_k61=0`          (K61B: Adreno 740 anti-false-OPP8 + lit GX IFPC release)
 *   - `cpufreq_k61_ddr_eco=0`   (K61C: Lit DDR 0x0800 floor w/ ACV=1 + MM0/MM1 decoupling)
 *   - `fuxi_k61_mxc_nom=1`      (K61C-v2: Opt-in mxc.lvl NOM(256); default 0 = r954 65535 dark-safe)
 *   - `fuxi_ipa_lit_eco=0`      (K61D-v2: Lit non-voice/non-WDS IPA IP0 active low-mid OPP, 0 ping-pong)
 */

#include <stddef.h>
#include <stdint.h>
#ifndef __cplusplus
#include <stdbool.h>
#endif

#if defined(__aarch64__) && defined(__clang__)
#define HAKIOS_K61_NOFP __attribute__((target("no-fp-armv8,no-neon")))
#else
#define HAKIOS_K61_NOFP
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* ---- K61H: Battery / HUD Constants ---- */
#define HAKIOS_K61_BATTMGR_LIT_DEFAULT_S   3u
#define HAKIOS_K61_BATTMGR_LIT_MIN_S       2u
#define HAKIOS_K61_BATTMGR_LIT_MAX_S       15u
#define HAKIOS_K61_BATTMGR_DARK_S          60u
#define HAKIOS_K61_AMP_SANITY_MAX_MA       25000

/* ---- K61A: CPUFreq / CLPC Lit-Screen Constants ---- */
#define HAKIOS_K61_CLPC_ECO_DRV_US         2400u
#define HAKIOS_K61_CLPC_ECO_GPU_US         6800u
#define HAKIOS_K61_CLPC_ECO_COOLDOWN_MS    250u
#define HAKIOS_K61_CLPC_LATE_COOLDOWN_MS   40u
#define HAKIOS_K61_CLPC_MILD_COOLDOWN_MS   60u
#define HAKIOS_K61_CLPC_WAKE_GPU_US        4200u

/* ---- K61B: Adreno 740 GPU Anti-OPP8 & Lit GX IFPC Constants ---- */
#define HAKIOS_K61_GPU_HEAVY_WORDS         24576ULL
#define HAKIOS_K61_GPU_HEAVY_WIN_WORDS     65536ULL
#define HAKIOS_K61_GPU_BURST_WIN_CNT       14u
#define HAKIOS_K61_GPU_BURST_WIN_WORDS     28672ULL
#define HAKIOS_K61_GPU_HEAVY_BUSY_PCT      52u
#define HAKIOS_K61_GPU_HEAVY_WORD_BUSY     42u
#define HAKIOS_K61_GPU_HEAVY_WORD_WORK_US  4200u
#define HAKIOS_K61_GPU_HEAVY_WORK_US       4600u
#define HAKIOS_K61_GPU_HEAVY_COMBO_BUSY    38u
#define HAKIOS_K61_GPU_TOUCH_MS            140u
#define HAKIOS_K61_GPU_ANIM_MS             100u
#define HAKIOS_K61_GPU_DL_ANIM_US          4200u
#define HAKIOS_K61_GPU_DL_HEAVY_US         5800u
#define HAKIOS_K61_GPU_STEPDOWN_MS         80u
#define HAKIOS_K61_GPU_SIL_OPP2_MS         40u
#define HAKIOS_K61_GPU_SIL_OPP1_MS         250u
#define HAKIOS_K61_GPU_KA_SIL_DROP_MS      16u
#define HAKIOS_K61_GPU_KA_LIGHT_MAX_MS     60u
#define HAKIOS_K61_GPU_KA_HEAVY_BUSY       45u
#define HAKIOS_K61_GPU_KA_HEAVY_WORK_US    4200u
#define HAKIOS_K61_GPU_KA_HEAVY_COMBO_BUSY 30u

/* ---- K61C: Safe Lit DDR / MMNOC / mxc Constants (NEVER clears ACV when lit!) ---- */
#define HAKIOS_K61_DDR_LIT_SAFE_FLOOR      0x0800u
#define HAKIOS_K61_DDR_LIT_MID             0x1000u
#define HAKIOS_K61_DDR_LIT_HIGH            0x2400u
#define HAKIOS_K61_DDR_HI_HOLD_INT_MS      48u
#define HAKIOS_K61_DDR_HI_HOLD_BG_MS       32u
#define HAKIOS_K61_DDR_LIT_QUIET_MS        400u
#define HAKIOS_K61_MM_LIT_IDLE_CAP         0x0800u
#define HAKIOS_K61_MXC_NOM_DEFAULT_EN      0u
#define HAKIOS_K61_MXC_LIT_NOM_LVL         256u
#define HAKIOS_K61_MXC_TURBO_LVL           65535u
#define HAKIOS_K61_PTD_POWER_MAX_MW        100000LL

/* ---- K61D: MPSS IPA Lit-Screen Wi-Fi-Only Eco Constants ---- */
#define HAKIOS_K61_IPA_DARK_ECO_VOTE       0x60000001u
#define HAKIOS_K61_IPA_LIT_ECO_VOTE        0x60000040u
#define HAKIOS_K61_IPA_FULL_VOTE           0x60003fffu

/* ========================================================================== *
 * K61H: Battery HUD Sign Normalization, Poll Cadence & Silent Refresh Gate   *
 * ========================================================================== */

/*
 * On Xiaomi 13 (SM8550 fuxi), QCOM ADSP PMIC GLINK `BATT_CURR_NOW` reports
 * positive uA when discharging and negative uA when charging (proven by r954/r955
 * coulomb counter drops while `current_ua > 0` even on weak 500mA USB-SDP).
 * Apple `IOPMPowerSource` / `AppleSmartBattery` requires `< 0` discharging and
 * `> 0` charging in signed 64-bit `OSNumber`.
 */
static inline int32_t HAKIOS_K61_NOFP
hakios_k61_normalize_fuxi_amperage_ma(int32_t current_ua)
{
	int64_t ma = -((int64_t)current_ua / 1000LL);
	if (ma > (int64_t)HAKIOS_K61_AMP_SANITY_MAX_MA) {
		ma = (int64_t)HAKIOS_K61_AMP_SANITY_MAX_MA;
	} else if (ma < -(int64_t)HAKIOS_K61_AMP_SANITY_MAX_MA) {
		ma = -(int64_t)HAKIOS_K61_AMP_SANITY_MAX_MA;
	}
	return (int32_t)ma;
}

/*
 * Convert signed mA to exact 64-bit two's-complement bit pattern for
 * `OSNumber::withNumber(bits, 64)` so `CFNumberGetValue(..., kCFNumberSInt64Type)`
 * returns exact negative signed integers (never 32-bit `4294965796` wraparound).
 */
static inline uint64_t HAKIOS_K61_NOFP
hakios_k61_signed_osnumber64_bits(int32_t value)
{
	return (uint64_t)(int64_t)value;
}

static inline int32_t HAKIOS_K61_NOFP
hakios_k61_time_remaining_min(int32_t charge_uah, int32_t full_uah,
    int32_t amp_ma, bool external, bool charging)
{
	/* Net discharging (unplugged OR draining faster than weak 500mA USB-SDP) */
	if (charge_uah > 0 && amp_ma < -1) {
		int64_t denom = (int64_t)(-(int64_t)amp_ma) * 1000LL;
		int64_t mins = ((int64_t)charge_uah * 60LL) / denom;
		if (mins < 1LL) {
			return 1;
		}
		if (mins > 9999LL) {
			return 9999;
		}
		return (int32_t)mins;
	}
	/* Net charging on charger */
	if (external && charging && full_uah > charge_uah && charge_uah >= 0 && amp_ma > 1) {
		int64_t rem_uah = (int64_t)(full_uah - charge_uah);
		int64_t denom = (int64_t)amp_ma * 1000LL;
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

static inline uint32_t HAKIOS_K61_NOFP
hakios_k61_battmgr_clamp_lit_poll_s(uint32_t raw_s)
{
	if (raw_s == 0u) {
		return HAKIOS_K61_BATTMGR_LIT_DEFAULT_S;
	}
	if (raw_s < HAKIOS_K61_BATTMGR_LIT_MIN_S) {
		return HAKIOS_K61_BATTMGR_LIT_MIN_S;
	}
	if (raw_s > HAKIOS_K61_BATTMGR_LIT_MAX_S) {
		return HAKIOS_K61_BATTMGR_LIT_MAX_S;
	}
	return raw_s;
}

static inline uint32_t HAKIOS_K61_NOFP
hakios_k61_battmgr_poll_seconds(bool k61_hud_en, bool k56_en, bool panel_dark, uint32_t lit_poll_s)
{
	if (panel_dark) {
		return HAKIOS_K61_BATTMGR_DARK_S;
	}
	if (k61_hud_en) {
		return hakios_k61_battmgr_clamp_lit_poll_s(lit_poll_s);
	}
	return k56_en ? 15u : 2u;
}

/*
 * K61H-v3: Physically consistent IsCharging semantics matching real iOS
 * AppleSmartBattery / IOPMPowerSource:
 *   - 100% full (fully_charged=true)               -> false
 *   - Fast / net charging (ext=1, status=1, amp>0) -> true
 *   - Weak USB-SDP net drain (ext=1, amp<=0)       -> false (ExternalConnected & ExternalChargeCapable stay true!)
 *   - Unplugged (ext=0)                            -> false
 */
static inline bool HAKIOS_K61_NOFP
hakios_k61_effective_is_charging(bool external, int32_t status, int32_t amp_ma, bool fully_charged)
{
	return external && (status == 1) && (amp_ma > 0) && !fully_charged;
}

static inline const char * HAKIOS_K61_NOFP
hakios_k61_adapter_desc(int32_t usb_type)
{
	switch (usb_type) {
	case 1: return "usb host";
	case 2: return "usb charger";
	case 3: return "usb cdp";
	case 5: return "usb-c charger";
	case 6:
	case 7:
	case 8: return "pd charger";
	default: return "usb";
	}
}

typedef struct hakios_k61_power_telemetry {
	uint32_t system_voltage_in_mv;
	uint32_t system_current_in_ma;
	uint32_t system_power_in_mw;
	int64_t  battery_power_mw;
	uint32_t system_load_mw;
} hakios_k61_power_telemetry_t;

static inline bool HAKIOS_K61_NOFP
hakios_k61_streq(const char *a, const char *b)
{
	if (a == NULL || b == NULL) {
		return false;
	}
	while (*a != '\0' && *a == *b) {
		a++;
		b++;
	}
	return (*a == '\0' && *b == '\0');
}

/*
 * K61H-v2: Single-instance IOServiceNameMatching compatibility across every
 * Apple iOS power-source/charger name used by SpringBoard HUD tweaks
 * (CTHermesBatteryUI / CTHermesChargeTool / ChargeLimiter / NiceBarX / powerd)
 * without ever registering a duplicate IOPMPowerSource service.
 */
static inline bool HAKIOS_K61_NOFP
hakios_k61_match_battery_service_name(const char *name)
{
	if (name == NULL) {
		return false;
	}
	return hakios_k61_streq(name, "AppleSmartBattery") ||
	    hakios_k61_streq(name, "AppleARMPMUCharger") ||
	    hakios_k61_streq(name, "IOPMPowerSource") ||
	    hakios_k61_streq(name, "HakiosBattery") ||
	    hakios_k61_streq(name, "charger") ||
	    hakios_k61_streq(name, "gas-gauge");
}

/*
 * K61H-v2: Pure-integer PowerTelemetryData calculation matching real iOS 16
 * AppleSmartBattery / AppleARMPMUCharger power telemetry (all values in mV/mA/mW).
 */
static inline void HAKIOS_K61_NOFP
hakios_k61_calc_power_telemetry(int32_t amp_ma, uint32_t volt_mv, bool external,
    int32_t usb_uv, int32_t usb_ua, hakios_k61_power_telemetry_t *out)
{
	if (out == NULL) {
		return;
	}
	uint32_t v_in = (external && usb_uv > 0) ? (uint32_t)(usb_uv / 1000) : 0u;
	uint32_t i_in = (external && usb_ua > 0) ? (uint32_t)(usb_ua / 1000) : 0u;
	int64_t p_in = ((int64_t)v_in * (int64_t)i_in) / 1000LL;
	if (p_in < 0LL) {
		p_in = 0LL;
	} else if (p_in > HAKIOS_K61_PTD_POWER_MAX_MW) {
		p_in = HAKIOS_K61_PTD_POWER_MAX_MW;
	}

	int64_t batt_p = ((int64_t)amp_ma * (int64_t)volt_mv) / 1000LL;
	if (batt_p > HAKIOS_K61_PTD_POWER_MAX_MW) {
		batt_p = HAKIOS_K61_PTD_POWER_MAX_MW;
	} else if (batt_p < -HAKIOS_K61_PTD_POWER_MAX_MW) {
		batt_p = -HAKIOS_K61_PTD_POWER_MAX_MW;
	}

	int64_t sys_load = p_in - batt_p;
	if (sys_load < 0LL) {
		sys_load = 0LL;
	} else if (sys_load > HAKIOS_K61_PTD_POWER_MAX_MW) {
		sys_load = HAKIOS_K61_PTD_POWER_MAX_MW;
	}

	out->system_voltage_in_mv = v_in;
	out->system_current_in_ma = i_in;
	out->system_power_in_mw = (uint32_t)p_in;
	out->battery_power_mw = batt_p;
	out->system_load_mw = (uint32_t)sys_load;
}

/* ========================================================================== *
 * K61A: CPUFreq / CLPC 30/60fps Storm Cure & Non-Interactive Sweet-Spot      *
 * ========================================================================== */

static inline bool HAKIOS_K61_NOFP
hakios_k61_clpc_should_arm_boost(bool k61_en, bool k56_en, bool eco_dl_boost,
    bool late_swap, uint32_t frame_dt_us, uint32_t gpu_wait_us, uint32_t driver_us,
    uint64_t since_last_ms, uint64_t since_eco_ms,
    bool *out_arm_deadline_until, bool *out_allow_fast_boost, bool *out_allow_gpu_wake)
{
	if (!k61_en) {
		/* Exact fallback to R953-K56 semantics */
		if (!k56_en) {
			if (out_arm_deadline_until != NULL) *out_arm_deadline_until = true;
			if (out_allow_fast_boost != NULL) *out_allow_fast_boost = true;
			if (out_allow_gpu_wake != NULL) *out_allow_gpu_wake = true;
			return true;
		}
		if (eco_dl_boost) {
			bool severe = late_swap || gpu_wait_us >= 5600u || frame_dt_us >= 14000u;
			if (out_arm_deadline_until != NULL) *out_arm_deadline_until = false;
			if (out_allow_fast_boost != NULL) *out_allow_fast_boost = severe;
			if (out_allow_gpu_wake != NULL) *out_allow_gpu_wake = severe;
			return severe;
		}
		bool mild_jitter = !late_swap && (gpu_wait_us < 4200u) && (frame_dt_us < 12000u);
		if (mild_jitter && since_last_ms < 60ULL) {
			if (out_arm_deadline_until != NULL) *out_arm_deadline_until = false;
			if (out_allow_fast_boost != NULL) *out_allow_fast_boost = false;
			if (out_allow_gpu_wake != NULL) *out_allow_gpu_wake = false;
			return false;
		}
		if (out_arm_deadline_until != NULL) *out_arm_deadline_until = true;
		if (out_allow_fast_boost != NULL) *out_allow_fast_boost = true;
		if (out_allow_gpu_wake != NULL) *out_allow_gpu_wake = true;
		return true;
	}

	/*
	 * K61A non-interactive cure:
	 * Normal 60fps (16.6ms) and 30fps (33.3ms) video frames ALWAYS have
	 * frame_dt_us >= 14000u and are NOT dropped 120Hz frames! Only rescue genuine
	 * severe pipeline stalls with a 250ms cooldown, never arming deadline_until
	 * or waking GPU to OPP 7/8.
	 */
	if (eco_dl_boost) {
		bool genuine_stall = (driver_us > HAKIOS_K61_CLPC_ECO_DRV_US) ||
		    (gpu_wait_us >= HAKIOS_K61_CLPC_ECO_GPU_US);
		bool allow = genuine_stall && (since_eco_ms >= (uint64_t)HAKIOS_K61_CLPC_ECO_COOLDOWN_MS);
		if (out_arm_deadline_until != NULL) *out_arm_deadline_until = false;
		if (out_allow_fast_boost != NULL) *out_allow_fast_boost = allow;
		if (out_allow_gpu_wake != NULL) *out_allow_gpu_wake = false;
		return allow;
	}

	/* Interactive 120Hz path: 0ms rescue on first real miss, 40ms anti-double-tap guard */
	bool mild_jitter = !late_swap && (gpu_wait_us < HAKIOS_K61_CLPC_WAKE_GPU_US) && (frame_dt_us < 12000u);
	if (mild_jitter && since_last_ms < (uint64_t)HAKIOS_K61_CLPC_MILD_COOLDOWN_MS) {
		if (out_arm_deadline_until != NULL) *out_arm_deadline_until = false;
		if (out_allow_fast_boost != NULL) *out_allow_fast_boost = false;
		if (out_allow_gpu_wake != NULL) *out_allow_gpu_wake = false;
		return false;
	}
	if (late_swap && gpu_wait_us < HAKIOS_K61_CLPC_ECO_GPU_US &&
	    since_last_ms < (uint64_t)HAKIOS_K61_CLPC_LATE_COOLDOWN_MS) {
		if (out_arm_deadline_until != NULL) *out_arm_deadline_until = false;
		if (out_allow_fast_boost != NULL) *out_allow_fast_boost = false;
		if (out_allow_gpu_wake != NULL) *out_allow_gpu_wake = false;
		return false;
	}

	if (out_arm_deadline_until != NULL) *out_arm_deadline_until = true;
	if (out_allow_fast_boost != NULL) *out_allow_fast_boost = true;
	if (out_allow_gpu_wake != NULL) *out_allow_gpu_wake = (gpu_wait_us >= HAKIOS_K61_CLPC_WAKE_GPU_US);
	return true;
}

static inline uint32_t HAKIOS_K61_NOFP
hakios_k61_cap_pct(uint32_t d, int temp_mc, bool game_or_hold,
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

	if (!dom_interactive) {
		if (frame_active) {
			/* Steady non-interactive video / HUD redraw: keep X3 out of 2.5..3.19 GHz power cliff */
			uint32_t fa_lim = (d == 0u) ? 44u : (d == 1u ? 64u : 52u);
			if (pct > fa_lim) {
				pct = fa_lim;
			}
		} else {
			pct = (pct > 10u) ? (pct - 8u) : 2u;
			if (total_busy < 120u) {
				uint32_t quiet_lim = (d == 0u) ? 20u : (d == 1u ? 36u : 28u);
				if (pct > quiet_lim) {
					pct = quiet_lim;
				}
			}
		}
	}
	return pct;
}

static inline uint32_t HAKIOS_K61_NOFP
hakios_k61_cap_override(uint32_t d, uint32_t cap, uint32_t top, int temp_mc,
    bool game_or_hold, bool dom_interactive, bool frame_active, uint32_t total_busy)
{
	if (game_or_hold || top == 0u) {
		return cap;
	}
	uint32_t pct = hakios_k61_cap_pct(d, temp_mc, false, dom_interactive, frame_active, total_busy);
	uint32_t lim = (top * pct) / 100u;
	return (lim < cap) ? lim : cap;
}

static inline uint32_t HAKIOS_K61_NOFP
hakios_k61_boost_b_pct(uint32_t d, bool deadline_boosted, bool launch_boosted,
    bool anim_boosted, bool boosted, bool game_or_hold, bool sustained_3d,
    bool k40_launch, int temp_mc, uint32_t b)
{
	if (deadline_boosted) {
		if (game_or_hold) {
			return (d == 1u) ? 98u : (d == 0u ? 52u : 88u);
		}
		/* Sweet-spot X3 64% (~2.09 GHz) saves ~40% X3 power vs 3.19 GHz with <0.3ms render delta */
		return (d == 1u) ? 82u : (d == 0u ? ((b >= 35u) ? 42u : 0u) : 64u);
	}
	if (launch_boosted) {
		if (temp_mc >= 74000 && !game_or_hold) {
			return (d == 1u) ? 82u : (d == 0u ? ((b >= 35u) ? 48u : 38u) : 78u);
		}
		uint32_t x3_lb = (k40_launch && !sustained_3d && temp_mc < 82000) ? 98u : 92u;
		return (d == 1u) ? 94u : (d == 0u ? ((b >= 35u) ? 58u : 44u) : x3_lb);
	}
	if (anim_boosted) {
		return (d == 1u) ? 68u : (d == 0u ? ((b >= 35u) ? 40u : 0u) : 58u);
	}
	if (boosted) {
		uint32_t c0_b = (b >= 35u) ? 48u : 36u;
		return (d == 1u) ? 82u : (d == 0u ? c0_b : 72u);
	}
	/* fling_active */
	uint32_t c0_f = (b >= 35u) ? 46u : 34u;
	return (d == 1u) ? 78u : (d == 0u ? c0_f : 68u);
}

static inline uint32_t HAKIOS_K61_NOFP
hakios_k61_frame_active_pct(uint32_t d, uint32_t b, int temp_mc)
{
	if (d == 0u) {
		return (b >= 32u) ? 22u : 0u;
	}
	if (d == 1u) {
		if (b >= 52u) {
			return (temp_mc < 72000) ? 44u : 38u;
		}
		if (b >= 30u) {
			return (temp_mc < 72000) ? 34u : 28u;
		}
		return 0u;
	}
	/* Prime X3 (d == 2): do not lift X3 for light <42% video/HUD frames */
	if (b >= 60u) {
		return (temp_mc < 72000) ? 40u : 34u;
	}
	if (b >= 42u) {
		return (temp_mc < 72000) ? 30u : 24u;
	}
	return 0u;
}

/* ========================================================================== *
 * K61B: Adreno 740 Anti-False-OPP8 Submit Classifier, DVFS & Lit GX IFPC     *
 * ========================================================================== */

static inline void HAKIOS_K61_NOFP
hakios_k61_gpu_classify_submit(uint64_t submit_words, uint32_t win_cnt,
    uint64_t win_words, uint32_t ewma_work_us, uint32_t cur_busy_pct,
    bool *out_heavy, bool *out_burst)
{
	/*
	 * Fix r955pass5 `busy=7..25%` stuck at OPP 8 (680 MHz) + `ka=1`:
	 * Large 2D UI PM4 submits (`submit_words >= 24576` or `win_words >= 65536`)
	 * only qualify as true 3D `heavy` when backed by real GPU utilization or work!
	 */
	const bool words_large = (submit_words >= HAKIOS_K61_GPU_HEAVY_WORDS) ||
	    (win_words >= HAKIOS_K61_GPU_HEAVY_WIN_WORDS);
	const bool load_heavy = (cur_busy_pct >= HAKIOS_K61_GPU_HEAVY_WORD_BUSY) ||
	    (ewma_work_us >= HAKIOS_K61_GPU_HEAVY_WORD_WORK_US);
	const bool heavy = (cur_busy_pct >= HAKIOS_K61_GPU_HEAVY_BUSY_PCT) ||
	    (ewma_work_us >= HAKIOS_K61_GPU_HEAVY_WORK_US && cur_busy_pct >= HAKIOS_K61_GPU_HEAVY_COMBO_BUSY) ||
	    (words_large && load_heavy);
	const bool burst = words_large ||
	    (win_cnt >= HAKIOS_K61_GPU_BURST_WIN_CNT && cur_busy_pct >= 24u) ||
	    (win_words >= HAKIOS_K61_GPU_BURST_WIN_WORDS && cur_busy_pct >= 16u) ||
	    (ewma_work_us >= 3200u && cur_busy_pct >= 24u);
	if (out_heavy != NULL) *out_heavy = heavy;
	if (out_burst != NULL) *out_burst = burst;
}

static inline bool HAKIOS_K61_NOFP
hakios_k61_gpu_deadline_plan(uint32_t gpu_wait_us, uint32_t cap,
    bool *out_is_heavy, uint32_t *out_wake_opp, uint32_t *out_dur_ms)
{
	if (gpu_wait_us < HAKIOS_K61_GPU_DL_ANIM_US) {
		return false;
	}
	if (gpu_wait_us >= HAKIOS_K61_GPU_DL_HEAVY_US) {
		if (out_is_heavy != NULL) *out_is_heavy = true;
		if (out_wake_opp != NULL) *out_wake_opp = (cap < 7u) ? cap : 7u;
		if (out_dur_ms != NULL) *out_dur_ms = 100u;
		return true;
	}
	if (out_is_heavy != NULL) *out_is_heavy = false;
	if (out_wake_opp != NULL) *out_wake_opp = (cap < 6u) ? cap : 6u;
	if (out_dur_ms != NULL) *out_dur_ms = 80u;
	return true;
}

static inline uint32_t HAKIOS_K61_NOFP
hakios_k61_gpu_target_opp(uint32_t cur_opp, uint32_t cap, bool panel_dark,
    uint32_t dsub, uint32_t dsub_80ms, uint32_t busy_pct, uint32_t eff_work_us,
    uint64_t sil_ms, bool anim_boosted, bool touch_boosted, bool burst_boosted,
    bool heavy_boosted, uint32_t dt_ms, uint32_t *idle_ms, uint32_t *low_ms)
{
	if (cap < 1u) {
		cap = 1u;
	}
	uint32_t want = cur_opp;
	bool true_heavy = heavy_boosted || (busy_pct >= HAKIOS_K61_GPU_HEAVY_BUSY_PCT) ||
	    (eff_work_us >= HAKIOS_K61_GPU_HEAVY_WORK_US && busy_pct >= HAKIOS_K61_GPU_HEAVY_COMBO_BUSY);

	if (dsub == 0u && !anim_boosted && !touch_boosted && !heavy_boosted &&
	    sil_ms >= (uint64_t)HAKIOS_K61_GPU_SIL_OPP2_MS) {
		if (low_ms != NULL) *low_ms = 0u;
		if (idle_ms != NULL && *idle_ms < HAKIOS_K61_GPU_SIL_OPP1_MS) {
			*idle_ms += dt_ms;
		}
		if (panel_dark || sil_ms >= (uint64_t)HAKIOS_K61_GPU_SIL_OPP1_MS) {
			want = 1u;
		} else {
			want = (cap < 2u) ? cap : 2u;
		}
		return (want > cap) ? cap : want;
	}

	if (idle_ms != NULL) *idle_ms = 0u;
	uint32_t target;
	if (true_heavy) {
		target = cap;
	} else if (anim_boosted) {
		uint32_t anim_t = (busy_pct >= 25u || eff_work_us >= 3200u) ? 6u : 5u;
		target = (cap < anim_t) ? cap : anim_t;
	} else if (touch_boosted || burst_boosted || busy_pct >= 30u || dsub_80ms >= 26u) {
		target = (cap < 5u) ? cap : 5u;
	} else if (busy_pct >= 14u || dsub_80ms >= 10u || (cur_opp <= 1u && dsub > 0u)) {
		target = (cap < 3u) ? cap : 3u;
	} else {
		target = (cap < 2u) ? cap : 2u;
	}

	if (cur_opp < target) {
		want = target;
		if (low_ms != NULL) *low_ms = 0u;
	} else if (cur_opp > target) {
		uint32_t lm = (low_ms != NULL) ? (*low_ms + dt_ms) : dt_ms;
		if (lm >= HAKIOS_K61_GPU_STEPDOWN_MS) {
			want = target;
			lm = 0u;
		}
		if (low_ms != NULL) *low_ms = lm;
	} else {
		if (low_ms != NULL) *low_ms = 0u;
	}
	return (want > cap) ? cap : want;
}

static inline void HAKIOS_K61_NOFP
hakios_k61_gpu_ifpc_ka_update(bool ifpc_active, bool panel_dark, bool ka_held,
    uint32_t busy_pct, uint32_t eff_work_us, bool touch_boosted, bool heavy_boosted,
    uint64_t sil_ms, uint32_t dt_ms, uint32_t *light_ka_ms,
    bool *out_want_ka, bool *out_drop_ka)
{
	if (!ifpc_active || panel_dark) {
		if (light_ka_ms != NULL) *light_ka_ms = 0u;
		if (out_want_ka != NULL) *out_want_ka = false;
		if (out_drop_ka != NULL) *out_drop_ka = ka_held;
		return;
	}
	bool heavy_work = heavy_boosted || (busy_pct >= HAKIOS_K61_GPU_KA_HEAVY_BUSY) ||
	    (eff_work_us >= HAKIOS_K61_GPU_KA_HEAVY_WORK_US && busy_pct >= HAKIOS_K61_GPU_KA_HEAVY_COMBO_BUSY);
	bool light_work = !heavy_work && (touch_boosted || busy_pct >= 26u);

	if (heavy_work) {
		if (light_ka_ms != NULL) *light_ka_ms = 0u;
		if (out_want_ka != NULL) *out_want_ka = true;
		if (out_drop_ka != NULL) *out_drop_ka = false;
		return;
	}
	if (sil_ms >= (uint64_t)HAKIOS_K61_GPU_KA_SIL_DROP_MS) {
		if (light_ka_ms != NULL) *light_ka_ms = 0u;
		if (out_want_ka != NULL) *out_want_ka = false;
		if (out_drop_ka != NULL) *out_drop_ka = ka_held;
		return;
	}
	if (light_work) {
		uint32_t lkm = (light_ka_ms != NULL) ? *light_ka_ms : 0u;
		if (ka_held) {
			if (lkm < HAKIOS_K61_GPU_KA_LIGHT_MAX_MS) {
				lkm += dt_ms;
			}
			if (light_ka_ms != NULL) *light_ka_ms = lkm;
			if (lkm >= HAKIOS_K61_GPU_KA_LIGHT_MAX_MS) {
				if (out_want_ka != NULL) *out_want_ka = false;
				if (out_drop_ka != NULL) *out_drop_ka = true;
				return;
			}
		} else if (light_ka_ms != NULL) {
			*light_ka_ms = 0u;
		}
		if (out_want_ka != NULL) *out_want_ka = true;
		if (out_drop_ka != NULL) *out_drop_ka = false;
		return;
	}
	if (light_ka_ms != NULL) *light_ka_ms = 0u;
	if (out_want_ka != NULL) *out_want_ka = false;
	if (out_drop_ka != NULL) *out_drop_ka = ka_held;
}

/* ========================================================================== *
 * K61C: Safe Lit DDR (0x0800 Floor + ACV=1 Always) & MM0/MM1 Decoupling      *
 * ========================================================================== */

static inline uint32_t HAKIOS_K61_NOFP
hakios_k61_ddr_next_vote(uint32_t prev_ddr, uint32_t ddr_idle_vote, uint32_t ddr_game_vote,
    bool panel_dark, bool game_or_hold,
    bool boosted, bool anim_boosted, bool launch_boosted, bool ddr_interactive,
    bool fling_active, bool touch_held, bool frame_active, bool ddr_launch_burst,
    uint32_t video_ddr_min, uint32_t total_busy, uint32_t c1_busy, uint32_t c2_busy,
    int temp_mc, uint32_t dt_ms, uint32_t *ddr_hi_drop_ms, uint32_t *ddr_idle_ms)
{
	if (panel_dark) {
		if (ddr_hi_drop_ms != NULL) *ddr_hi_drop_ms = 0u;
		uint32_t id = (ddr_idle_ms != NULL) ? *ddr_idle_ms : 0u;
		if (id < 50u) {
			id += dt_ms;
		}
		if (ddr_idle_ms != NULL) *ddr_idle_ms = id;
		if (id >= 50u) {
			return ddr_idle_vote;
		}
		return (prev_ddr > HAKIOS_K61_DDR_LIT_SAFE_FLOOR) ? HAKIOS_K61_DDR_LIT_SAFE_FLOOR : prev_ddr;
	}

	/* True 3D game preserves full 0x3fff DDR headroom below 95C */
	if (game_or_hold && temp_mc < 95000) {
		if (ddr_hi_drop_ms != NULL) *ddr_hi_drop_ms = 0u;
		if (ddr_idle_ms != NULL) *ddr_idle_ms = 0u;
		return ddr_game_vote;
	}

	/* Interactive bursts or true heavy single-cluster CPU load get instant 0x2400 */
	bool want_2400 = false;
	if (launch_boosted && temp_mc < 80000) {
		want_2400 = true;
	} else if ((boosted || anim_boosted || ddr_interactive || fling_active) && temp_mc < 72000) {
		want_2400 = true;
	} else if (boosted && temp_mc < 78000) {
		want_2400 = true;
	} else if ((ddr_launch_burst || video_ddr_min >= HAKIOS_K61_DDR_LIT_HIGH) && temp_mc < 72000) {
		want_2400 = true;
	} else if (frame_active && temp_mc < 70000 && (c1_busy >= 85u || c2_busy >= 85u)) {
		want_2400 = true;
	}
	if (want_2400) {
		if (ddr_hi_drop_ms != NULL) *ddr_hi_drop_ms = 0u;
		if (ddr_idle_ms != NULL) *ddr_idle_ms = 0u;
		return HAKIOS_K61_DDR_LIT_HIGH;
	}
	if (prev_ddr > HAKIOS_K61_DDR_LIT_HIGH) {
		if (ddr_hi_drop_ms != NULL) *ddr_hi_drop_ms = 0u;
		if (ddr_idle_ms != NULL) *ddr_idle_ms = 0u;
		return HAKIOS_K61_DDR_LIT_HIGH;
	}
	if (prev_ddr > HAKIOS_K61_DDR_LIT_MID) {
		uint32_t hold_ms = (ddr_interactive || fling_active)
		    ? HAKIOS_K61_DDR_HI_HOLD_INT_MS
		    : HAKIOS_K61_DDR_HI_HOLD_BG_MS;
		uint32_t hi = (ddr_hi_drop_ms != NULL) ? (*ddr_hi_drop_ms + dt_ms) : dt_ms;
		if (ddr_idle_ms != NULL) *ddr_idle_ms = 0u;
		if (hi < hold_ms) {
			if (ddr_hi_drop_ms != NULL) *ddr_hi_drop_ms = hi;
			return prev_ddr;
		}
		if (ddr_hi_drop_ms != NULL) *ddr_hi_drop_ms = 0u;
		return HAKIOS_K61_DDR_LIT_MID;
	}

	bool need_1000 = (touch_held && temp_mc < 76000) ||
	    (frame_active && temp_mc < 74000 && (total_busy >= 85u || c1_busy >= 45u || c2_busy >= 45u)) ||
	    (video_ddr_min >= HAKIOS_K61_DDR_LIT_MID && temp_mc < 74000) ||
	    (total_busy >= 120u && temp_mc < 76000);
	if (need_1000) {
		if (ddr_hi_drop_ms != NULL) *ddr_hi_drop_ms = 0u;
		if (ddr_idle_ms != NULL) *ddr_idle_ms = 0u;
		return HAKIOS_K61_DDR_LIT_MID;
	}

	/*
	 * Safe lit quiet floor = 0x0800 (NEVER 0x0400/0x0100 while lit, and ACV stays 1):
	 * eliminates r954pass9 cold-ramp scroll jank while saving LPDDR5X idle power!
	 */
	if (ddr_hi_drop_ms != NULL) *ddr_hi_drop_ms = 0u;
	uint32_t id = (ddr_idle_ms != NULL) ? *ddr_idle_ms : 0u;
	if (id < HAKIOS_K61_DDR_LIT_QUIET_MS) {
		id += dt_ms;
	}
	if (ddr_idle_ms != NULL) *ddr_idle_ms = id;
	if (id >= HAKIOS_K61_DDR_LIT_QUIET_MS) {
		return HAKIOS_K61_DDR_LIT_SAFE_FLOOR;
	}
	return (prev_ddr > HAKIOS_K61_DDR_LIT_MID) ? HAKIOS_K61_DDR_LIT_MID : prev_ddr;
}

/*
 * Decouple MM0/MM1 (extra_addrs indices 2, 3) from high DDR bursts on lit screen
 * when neither VDEC nor Camera is active: 1080p120Hz MDSS scanout runs cleanly
 * within 0x0800 MMNOC without riding 0x2400 DDR touch bursts.
 */
static inline uint32_t HAKIOS_K61_NOFP
hakios_k61_lit_noc_vote(bool k61_ddr_en, bool panel_dark, bool vdec_idle,
    bool cam_idle, uint32_t noc_idx, uint32_t base_noc_vote)
{
	if (!k61_ddr_en || panel_dark || !vdec_idle || !cam_idle) {
		return base_noc_vote;
	}
	if ((noc_idx == 2u || noc_idx == 3u) && base_noc_vote > HAKIOS_K61_MM_LIT_IDLE_CAP) {
		return HAKIOS_K61_MM_LIT_IDLE_CAP;
	}
	return base_noc_vote;
}

static inline uint32_t HAKIOS_K61_NOFP
hakios_k61_mxc_wake_level(bool mxc_nom_en)
{
	return mxc_nom_en ? HAKIOS_K61_MXC_LIT_NOM_LVL : HAKIOS_K61_MXC_TURBO_LVL;
}

/* ========================================================================== *
 * K61D: MPSS IPA Lit-Screen Wi-Fi-Only Eco (Never Off, 0ms Restore on WDS)   *
 * ========================================================================== */

static inline uint32_t HAKIOS_K61_NOFP
hakios_k61_ipa_target_vote(bool k57_eco_en, bool k61_lit_eco_en, bool ipa_loaded,
    bool panel_dark, bool voice_active, bool wds_up)
{
	if (!ipa_loaded || voice_active) {
		return HAKIOS_K61_IPA_FULL_VOTE;
	}
	if (panel_dark) {
		return k57_eco_en ? HAKIOS_K61_IPA_DARK_ECO_VOTE : HAKIOS_K61_IPA_FULL_VOTE;
	}
	if (k61_lit_eco_en && !wds_up) {
		return HAKIOS_K61_IPA_LIT_ECO_VOTE;
	}
	return HAKIOS_K61_IPA_FULL_VOTE;
}

static inline bool HAKIOS_K61_NOFP
hakios_k61_ipa_is_dark_eco(uint32_t vote)
{
	return vote == HAKIOS_K61_IPA_DARK_ECO_VOTE;
}

/*
 * K61D-v2: Wake target when leaving dark IPA eco (0x60000001) on panel wake.
 * Prevents cpufreq_governor_thread -> hakios_rpmh_standby_ensure_awake() from
 * fighting K61D's steady lit-screen 0x60000040 vote.
 */
static inline uint32_t HAKIOS_K61_NOFP
hakios_k61_ipa_wake_vote(bool k61_lit_eco_en, bool ipa_loaded,
    bool voice_active, bool wds_up)
{
	return hakios_k61_ipa_target_vote(false, k61_lit_eco_en, ipa_loaded,
	    false, voice_active, wds_up);
}

#ifdef __cplusplus
}
#endif

#endif /* HAKIOS_R956_K61_PWR_HUD_H */

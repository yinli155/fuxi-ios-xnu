#ifndef HAKIOS_R957_K63_SUBWATT_H
#define HAKIOS_R957_K63_SUBWATT_H

/*
 * R957-K63: SM8550 Deep Dark-Screen Sub-Watt Push & Lit-Screen Daily Slimdown
 *           (0-FP/SIMD, pure integer freestanding C11 / C++17 compatible header)
 *
 * Single-source-of-truth header compiled into BOTH:
 *   - XNU kernel (`hakios.cpufreq.c`, `hakios.fuxi_adreno.c`, `hakios.fuxi_pcie.c`,
 *                 `hakios.fuxi_wifi.c`, `hakios.battery.cpp`, `hakios.adsp.c`,
 *                 `hakios.mpss.c`, `hakios.thermal.c`, `hakios.fuxi_bt.c`)
 *   - Host O2 + ASan/UBSan unit test suite (`test_r957_k63_subwatt.c`)
 *
 * Strictly layered on top of R956-K61/K62 + R955-K59/K60 + R954-K57/K58 with
 * 0 B default boot-args delta and independent per-subsystem kill-switches:
 *   - `fuxi_rpmh_k63=0`          (K63A: mmcx.lvl 8B cmd-db fix)
 *   - `fuxi_rpmh_k63_mmcx=1`     (opt-in K63A: lower mmcx dark vote from SVS(128) to LOW_SVS(64))
 *   - `fuxi_rpmh_k63_ddr10=1`    (opt-in K63A: lower dark DDR floor from 0x0040 to 0x0010)
 *   - `cpufreq_k63_dark=0`       (K63B: dark ghost-boost gate + dark CPU0 <= 20% cap)
 *   - `fuxi_k63_wakeups=0`       (K63C: ADSP/MPSS 200ms, BT 500ms, thermal 30s, SFI 4s/1.5s, cpufreq 4s)
 *   - `battmgr_k63_dark_quiet=0` (K63C: dark battmgr broadcast suppress on mV/mA noise, 180s heartbeat)
 *   - `fuxi_pcie_l1ss=1`         (opt-in K63D: PCIe0 Ext Cap 0x001E ASPM L1.1; default 0 = stock r956 L1.0 + teardown guards)
 *   - `fuxi_ath12k_k63=0`        (K63E: WCN7850 dark 20ms/64-pkt + lit 100ms/24-pkt + 1s dark ticker)
 *   - `fuxi_ath12k_dark_txp=0`   (K63E: WCN7850 dark TX power 15 dBm / instant wake restore)
 *   - `cpufreq_k63_lit=0`        (K63F: quiet lit CPU cap + 250ms lit-idle cadence; ACV=1 & DDR>=0x800 kept)
 *   - `fuxi_gpu_k63=0`           (K63B+K63F: dark GPU boost gate + non-3D anti-OPP8 cliff + fast lit IFPC)
 */

#include <stddef.h>
#include <stdint.h>
#ifndef __cplusplus
#include <stdbool.h>
#endif

#if defined(__aarch64__) && defined(__clang__) && !defined(HAKIOS_K63_HOST_TEST)
#define HAKIOS_K63_NOFP __attribute__((target("no-fp-armv8,no-neon")))
#else
#define HAKIOS_K63_NOFP
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* ---- K63A: RPMh mmcx.lvl Fix & Dark DDR Floor ---- */
#define HAKIOS_K63_DDR_DARK_VOTE            0x0010u /* Opt-in minimum non-zero active OPP */
#define HAKIOS_K63_DDR_DARK_FALLBACK_VOTE   0x0040u /* Stable default; r956 dark baseline was artifact-free */
#define HAKIOS_K63_MMCX_DARK_VOTE           0x0040u /* Opt-in LOW_SVS; stable default uses SVS(128) */
#define HAKIOS_K63_MMCX_DARK_SAFE_VOTE      0x0080u

/* ---- K63B: Dark CPU0 Ceiling & Ghost-Boost Gate ---- */
#define HAKIOS_K63_DARK_CPU_HOLD_MS         3000u
#define HAKIOS_K63_DARK_CPU0_CAP_PCT        20u     /* <= 499 MHz SVS_MIN rail on isolated CPU0 */

/* ---- K63C: Dark Wakeup Coalescing & Battmgr Quiet Constants ---- */
#define HAKIOS_K63_BATTMGR_DARK_HB_MS       180000ULL
#define HAKIOS_K63_ADSP_LINK_DARK_US        200000u /* 200ms = 5 Hz (vs r954 50ms = 20 Hz) */
#define HAKIOS_K63_MPSS_LINK_DARK_US        200000u /* 200ms = 5 Hz (vs r954 50ms = 20 Hz) */
#define HAKIOS_K63_BT_DARK_POLL_MS          500u    /* 500ms = 2 Hz (vs r954 200ms = 5 Hz) */
#define HAKIOS_K63_THERMAL_DARK_MS          30000u  /* 30s cool dark poll (vs r954 15s) */
#define HAKIOS_K63_CPUFREQ_DEEP_SLEEP_MS    4000u   /* 4s parked steady poll (vs r954 2s) */
#define HAKIOS_K63_SFI_DARK_SUSPEND_MS      4000u   /* 4s dark SFI suspend (12ms breathe = 0.3% duty) */
#define HAKIOS_K63_SFI_DARK_WAIT_MS         1500u   /* 1.5s dark K50 worker sleep */

/* ---- K63D: PCIe0 Extended Capability L1 PM Substates (PCIe Base Spec 4.0 §7.8.3) ---- */
#define HAKIOS_K63_PCIE_EXT_CAP_START       0x100u
#define HAKIOS_K63_PCIE_EXT_CAP_LIMIT       0xffcu
#define HAKIOS_K63_PCIE_EXT_CAP_L1SS        0x001Eu
#define HAKIOS_K63_L1SS_CAP_OFF             0x04u
#define HAKIOS_K63_L1SS_CTL1_OFF            0x08u
#define HAKIOS_K63_L1SS_CTL2_OFF            0x0cu
#define HAKIOS_K63_L1SS_CAP_PCIPM_L12       (1u << 0)
#define HAKIOS_K63_L1SS_CAP_PCIPM_L11       (1u << 1)
#define HAKIOS_K63_L1SS_CAP_ASPM_L12        (1u << 2)
#define HAKIOS_K63_L1SS_CAP_ASPM_L11        (1u << 3)
#define HAKIOS_K63_L1SS_CAP_SUPPORTED       (1u << 4)
#define HAKIOS_K63_L1SS_CTL1_ASPM_L12_EN    (1u << 2)
#define HAKIOS_K63_L1SS_CTL1_ASPM_L11_EN    (1u << 3)
#define HAKIOS_K63_L1SS_CTL1_ASPM_MASK      (HAKIOS_K63_L1SS_CTL1_ASPM_L11_EN | HAKIOS_K63_L1SS_CTL1_ASPM_L12_EN)

/* ---- K63E: WCN7850 ath12k_r957 Dynamic PS & Dark TX Power ---- */
#define HAKIOS_K63_WIFI_DARK_TO_MS          20
#define HAKIOS_K63_WIFI_LIT_TO_MS           100
#define HAKIOS_K63_WIFI_DARK_BURST_PKTS     64u
#define HAKIOS_K63_WIFI_DARK_TRICKLE_PKTS   8u
#define HAKIOS_K63_WIFI_LIT_BURST_PKTS      24u
#define HAKIOS_K63_WIFI_LIT_TRICKLE_PKTS    6u
#define HAKIOS_K63_WIFI_DARK_TXPOWER_DBM    15

/* ---- K63F: Lit-Screen Adreno 740 Anti-OPP8 Cliff & Quiet CPU Constants ---- */
#define HAKIOS_K63_GPU_OPP8_BUSY_PCT        72u
#define HAKIOS_K63_GPU_OPP8_COMBO_BUSY      56u
#define HAKIOS_K63_GPU_OPP8_COMBO_WORK_US   3600u
#define HAKIOS_K63_GPU_OPP7_BUSY_PCT        56u
#define HAKIOS_K63_GPU_OPP6_BUSY_PCT        42u
#define HAKIOS_K63_GPU_OPP6_WORK_US         3600u
#define HAKIOS_K63_GPU_SIL_OPP1_MS          200u
#define HAKIOS_K63_GPU_KA_SIL_DROP_MS       12u
#define HAKIOS_K63_GPU_KA_LIGHT_MAX_MS      48u
#define HAKIOS_K63_GPU_KA_HEAVY_BUSY        56u
#define HAKIOS_K63_GPU_KA_HEAVY_WORK_US     4200u
#define HAKIOS_K63_GPU_KA_HEAVY_COMBO_BUSY  36u
#define HAKIOS_K63_LIT_QUIET_BUSY_MAX       60u
#define HAKIOS_K63_LIT_IDLE_SLEEP_MS        250u

/* ========================================================================== *
 * K63A: Exact 8-Byte cmd-db Resource ID Packing & Dark DDR Default           *
 * ========================================================================== */

/*
 * Fixes r954-k57 `strlcpy(id, "mmcx.lvl", sizeof(id))` bug where sizeof(id)==8
 * truncated 8-character "mmcx.lvl" to "mmcx.lv\0" (causing rmask=0xb and leaving
 * mmcx.lvl at TURBO_L1 throughout dark standby).
 */
static inline void HAKIOS_K63_NOFP
hakios_k63_cmd_db_pack_id8(const char *name, char out[8])
{
	if (out == NULL) {
		return;
	}
	for (unsigned i = 0u; i < 8u; i++) {
		out[i] = '\0';
	}
	if (name == NULL) {
		return;
	}
	for (unsigned i = 0u; i < 8u && name[i] != '\0'; i++) {
		out[i] = name[i];
	}
}

static inline uint32_t HAKIOS_K63_NOFP
hakios_k63_dark_ddr_default(bool ddr10_opt_in)
{
	return ddr10_opt_in ? HAKIOS_K63_DDR_DARK_VOTE : HAKIOS_K63_DDR_DARK_FALLBACK_VOTE;
}

static inline uint32_t HAKIOS_K63_NOFP
hakios_k63_mmcx_dark_default(bool mmcx64_opt_in)
{
	return mmcx64_opt_in ? HAKIOS_K63_MMCX_DARK_VOTE : HAKIOS_K63_MMCX_DARK_SAFE_VOTE;
}

/* ========================================================================== *
 * K63B: Dark-Screen Ghost-Boost Gate & CPU0 Deep Standby Ceiling             *
 * ========================================================================== */

static inline bool HAKIOS_K63_NOFP
hakios_k63_allow_boost_in_state(bool k63_dark_en, bool panel_dark)
{
	return !(k63_dark_en && panel_dark);
}

static inline uint32_t HAKIOS_K63_NOFP
hakios_k63_dark_cpu_cap(bool k63_dark_en, bool panel_dark, uint32_t dark_ms,
    uint32_t d, uint32_t cap, uint32_t top)
{
	if (!k63_dark_en || !panel_dark || dark_ms < HAKIOS_K63_DARK_CPU_HOLD_MS || top == 0u) {
		return cap;
	}
	if (d != 0u) {
		return 0u;
	}
	uint32_t lim = (top * HAKIOS_K63_DARK_CPU0_CAP_PCT) / 100u;
	return (lim < cap) ? lim : cap;
}

/* ========================================================================== *
 * K63C: Dark-Screen Wakeup Coalescing & Battmgr Broadcast Suppression        *
 * ========================================================================== */

static inline bool HAKIOS_K63_NOFP
hakios_k63_iopm_should_push(bool k63_dark_quiet, bool k56_en, bool panel_dark,
    bool state_changed, bool telem_changed, bool force_reg, uint64_t elapsed_ms)
{
	if (force_reg || state_changed) {
		return true;
	}
	if (k63_dark_quiet && panel_dark) {
		/* Suppress 20s mV/mA noise broadcasts in dark screen; silent IORegistry stays fresh */
		return elapsed_ms >= HAKIOS_K63_BATTMGR_DARK_HB_MS;
	}
	if (!k56_en) {
		return elapsed_ms >= 30000ULL;
	}
	if (telem_changed && elapsed_ms >= 5000ULL) {
		return true;
	}
	return elapsed_ms >= 15000ULL;
}

static inline uint32_t HAKIOS_K63_NOFP
hakios_k63_adsp_link_sleep_us(uint32_t idle_loops, bool eco_en, bool wakeup_en,
    bool k63_en, bool panel_dark, bool audio_active, bool rpc_busy)
{
	if (!eco_en || idle_loops == 0u || rpc_busy) {
		return 1000u;
	}
	if (!wakeup_en || !panel_dark || audio_active) {
		if (idle_loops >= 3u) {
			return 4000u;
		}
		return 1000u + (idle_loops * 1000u);
	}
	if (!k63_en) {
		switch (idle_loops) {
		case 1u: return 2000u;
		case 2u: return 4000u;
		case 3u: return 8000u;
		case 4u: return 16000u;
		case 5u: return 32000u;
		default: return 50000u;
		}
	}
	switch (idle_loops) {
	case 1u: return 2000u;
	case 2u: return 4000u;
	case 3u: return 8000u;
	case 4u: return 16000u;
	case 5u: return 32000u;
	case 6u: return 64000u;
	case 7u: return 128000u;
	default: return HAKIOS_K63_ADSP_LINK_DARK_US;
	}
}

static inline uint32_t HAKIOS_K63_NOFP
hakios_k63_mpss_link_sleep_us(uint32_t idle_ticks, bool busy, bool wakeup_en,
    bool k63_en, bool panel_dark)
{
	if (busy || idle_ticks < 200u) {
		return 1000u;
	}
	if (idle_ticks < 300u) {
		return 4000u;
	}
	if (idle_ticks < 400u) {
		return 10000u;
	}
	if (wakeup_en && panel_dark) {
		return k63_en ? HAKIOS_K63_MPSS_LINK_DARK_US : 50000u;
	}
	return 20000u;
}

static inline uint32_t HAKIOS_K63_NOFP
hakios_k63_bt_read_poll_ms(uint32_t bt_dark_en, bool k63_en, bool is_dark, uint64_t idle_ms)
{
	if (bt_dark_en != 0u && is_dark && idle_ms >= 5000ULL) {
		return k63_en ? HAKIOS_K63_BT_DARK_POLL_MS : 200u;
	}
	return 20u;
}

static inline uint32_t HAKIOS_K63_NOFP
hakios_k63_thermal_poll_ms(uint32_t base_ms, int32_t max_mc, bool wakeup_en,
    bool k63_en, bool panel_dark)
{
	uint32_t next_ms = base_ms;
	if (max_mc >= 68000 && next_ms > 500u) {
		return 500u;
	}
	if (wakeup_en && panel_dark && max_mc < 55000) {
		uint32_t target = k63_en ? HAKIOS_K63_THERMAL_DARK_MS : 15000u;
		if (next_ms < target) {
			return target;
		}
	}
	return next_ms;
}

static inline uint32_t HAKIOS_K63_NOFP
hakios_k63_cpufreq_dark_sleep_ms(bool wakeup_en, bool k63_en, bool panel_dark,
    bool deep_steady, uint32_t base_sleep_ms)
{
	if (wakeup_en && panel_dark && base_sleep_ms >= 500u) {
		if (deep_steady) {
			return k63_en ? HAKIOS_K63_CPUFREQ_DEEP_SLEEP_MS : 2000u;
		}
		return 1000u;
	}
	return base_sleep_ms;
}

static inline uint32_t HAKIOS_K63_NOFP
hakios_k63_sfi_suspend_ms(bool wakeup_en, bool k63_en, bool panel_dark, uint32_t base_suspend_ms)
{
	if (wakeup_en && panel_dark) {
		uint32_t target = k63_en ? HAKIOS_K63_SFI_DARK_SUSPEND_MS : 2000u;
		if (base_suspend_ms < target) {
			return target;
		}
	}
	return base_suspend_ms;
}

static inline uint32_t HAKIOS_K63_NOFP
hakios_k63_sfi_wait_ms(bool wakeup_en, bool k63_en, bool panel_dark, uint32_t base_wait_ms)
{
	if (!wakeup_en || !panel_dark || base_wait_ms == 0u || base_wait_ms <= 20u) {
		return base_wait_ms;
	}
	uint32_t target = k63_en ? HAKIOS_K63_SFI_DARK_WAIT_MS : 500u;
	return (base_wait_ms < target) ? target : base_wait_ms;
}

/* ========================================================================== *
 * K63D: PCIe0 Extended Capability L1 PM Substates (ASPM L1.1 Only Default)   *
 * ========================================================================== */

static inline uint32_t HAKIOS_K63_NOFP
hakios_k63_pcie_ext_cap_id(uint32_t hdr)
{
	return hdr & 0xffffu;
}

static inline uint32_t HAKIOS_K63_NOFP
hakios_k63_pcie_ext_cap_next(uint32_t hdr)
{
	return (hdr >> 20) & 0xffcu;
}

static inline bool HAKIOS_K63_NOFP
hakios_k63_pcie_ext_cap_hdr_valid(uint32_t hdr)
{
	return (hdr != 0u) && (hdr != 0xffffffffu) && (hakios_k63_pcie_ext_cap_id(hdr) != 0u);
}

static inline uint32_t HAKIOS_K63_NOFP
hakios_k63_pcie_l1ss_mask(uint32_t l1ss_mode, uint32_t rc_cap, uint32_t ep_cap)
{
	if (l1ss_mode == 0u) {
		return 0u;
	}
	if ((rc_cap & HAKIOS_K63_L1SS_CAP_SUPPORTED) == 0u ||
	    (ep_cap & HAKIOS_K63_L1SS_CAP_SUPPORTED) == 0u) {
		return 0u;
	}
	uint32_t common = rc_cap & ep_cap;
	uint32_t mask = 0u;
	if ((common & HAKIOS_K63_L1SS_CAP_ASPM_L11) != 0u) {
		mask |= HAKIOS_K63_L1SS_CTL1_ASPM_L11_EN;
	}
	/* Strictly opt-in L1.2 (fuxi_pcie_l1ss=2); default mode=1 is ASPM L1.1 only */
	if (l1ss_mode >= 2u && (common & HAKIOS_K63_L1SS_CAP_ASPM_L12) != 0u) {
		mask |= HAKIOS_K63_L1SS_CTL1_ASPM_L12_EN;
	}
	return mask;
}

static inline uint32_t HAKIOS_K63_NOFP
hakios_k63_pcie_l1ss_ctl1_enable(uint32_t ctl1, uint32_t enable_mask)
{
	uint32_t clean = ctl1 & ~HAKIOS_K63_L1SS_CTL1_ASPM_MASK;
	return clean | (enable_mask & HAKIOS_K63_L1SS_CTL1_ASPM_MASK);
}

static inline uint32_t HAKIOS_K63_NOFP
hakios_k63_pcie_l1ss_ctl1_disable(uint32_t ctl1, uint32_t clear_mask)
{
	return ctl1 & ~(clear_mask & HAKIOS_K63_L1SS_CTL1_ASPM_MASK);
}

/* ========================================================================== *
 * K63E: WCN7850 ath12k_r957 Dynamic PS & Dark TX Power Policy Mirror         *
 * ========================================================================== */

static inline void HAKIOS_K63_NOFP
hakios_k63_ath12k_ps_eval(uint32_t ps_en, uint32_t k63_en, bool is_dark, uint32_t delta_pkts,
    bool cur_ps, int cur_timeout_ms, uint32_t cur_quiet_ticks,
    bool *out_ps, int *out_timeout_ms, uint32_t *out_quiet_ticks)
{
	bool want_ps = cur_ps;
	int want_to = cur_timeout_ms;
	uint32_t quiet = cur_quiet_ticks;

	const uint32_t burst_thr = (k63_en != 0u)
	    ? (is_dark ? HAKIOS_K63_WIFI_DARK_BURST_PKTS : HAKIOS_K63_WIFI_LIT_BURST_PKTS)
	    : 12u;
	const uint32_t trickle_thr = (k63_en != 0u)
	    ? (is_dark ? HAKIOS_K63_WIFI_DARK_TRICKLE_PKTS : HAKIOS_K63_WIFI_LIT_TRICKLE_PKTS)
	    : 3u;
	const int target_to = (k63_en != 0u)
	    ? (is_dark ? HAKIOS_K63_WIFI_DARK_TO_MS : HAKIOS_K63_WIFI_LIT_TO_MS)
	    : (is_dark ? 50 : 200);

	if (ps_en == 0u) {
		quiet = 0u;
		want_ps = false;
		want_to = 0;
	} else if (delta_pkts >= burst_thr) {
		quiet = 0u;
		want_ps = false;
		want_to = 0;
	} else if (delta_pkts >= trickle_thr) {
		quiet = 0u;
		if (want_ps) {
			want_to = target_to;
		}
	} else {
		if (quiet < 100u) {
			quiet++;
		}
		if (is_dark && quiet >= 1u) {
			want_ps = true;
			want_to = target_to;
		} else if (!is_dark && quiet >= 2u) {
			want_ps = true;
			want_to = target_to;
		}
	}
	if (out_ps != NULL) *out_ps = want_ps;
	if (out_timeout_ms != NULL) *out_timeout_ms = want_to;
	if (out_quiet_ticks != NULL) *out_quiet_ticks = quiet;
}

static inline int HAKIOS_K63_NOFP
hakios_k63_ath12k_dark_txpower(bool dark_txp_en, bool is_dark, int lit_txpower)
{
	if (!dark_txp_en || !is_dark || lit_txpower <= HAKIOS_K63_WIFI_DARK_TXPOWER_DBM) {
		return lit_txpower;
	}
	return HAKIOS_K63_WIFI_DARK_TXPOWER_DBM;
}

/* ========================================================================== *
 * K63F: Lit-Screen Adreno 740 Anti-OPP8 Cliff & Quiet Lit CPU Refinement     *
 * ========================================================================== */

static inline uint32_t HAKIOS_K63_NOFP
hakios_k63_gpu_target_opp(uint32_t cur_opp, uint32_t cap, bool panel_dark,
    uint32_t dsub, uint32_t dsub_80ms, uint32_t busy_pct, uint32_t eff_work_us,
    uint64_t sil_ms, bool anim_boosted, bool touch_boosted, bool burst_boosted,
    bool heavy_boosted, uint32_t dt_ms, uint32_t *idle_ms, uint32_t *low_ms)
{
	if (cap < 1u) {
		cap = 1u;
	}
	if (panel_dark && dsub == 0u) {
		/* Never climb off OPP 1 in dark screen with zero submissions */
		if (low_ms != NULL) *low_ms = 0u;
		return 1u;
	}
	uint32_t want = cur_opp;
	bool true_opp8 = heavy_boosted ||
	    (busy_pct >= HAKIOS_K63_GPU_OPP8_BUSY_PCT) ||
	    (busy_pct >= HAKIOS_K63_GPU_OPP8_COMBO_BUSY && eff_work_us >= HAKIOS_K63_GPU_OPP8_COMBO_WORK_US);

	if (dsub == 0u && !anim_boosted && !touch_boosted && !heavy_boosted && sil_ms >= 40ULL) {
		if (low_ms != NULL) *low_ms = 0u;
		if (idle_ms != NULL && *idle_ms < HAKIOS_K63_GPU_SIL_OPP1_MS) {
			*idle_ms += dt_ms;
		}
		if (panel_dark || sil_ms >= (uint64_t)HAKIOS_K63_GPU_SIL_OPP1_MS) {
			want = 1u;
		} else {
			want = (cap < 2u) ? cap : 2u;
		}
		return (want > cap) ? cap : want;
	}

	if (idle_ms != NULL) *idle_ms = 0u;
	uint32_t target;
	if (true_opp8) {
		target = cap;
	} else if (busy_pct >= HAKIOS_K63_GPU_OPP7_BUSY_PCT) {
		target = (cap < 7u) ? cap : 7u;
	} else if (busy_pct >= HAKIOS_K63_GPU_OPP6_BUSY_PCT || eff_work_us >= HAKIOS_K63_GPU_OPP6_WORK_US) {
		target = (cap < 6u) ? cap : 6u;
	} else if (anim_boosted) {
		uint32_t anim_t = (busy_pct >= 28u || eff_work_us >= 3400u) ? 6u : 5u;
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
		if (lm >= 80u) {
			want = target;
			lm = 0u;
		}
		if (low_ms != NULL) *low_ms = lm;
	} else {
		if (low_ms != NULL) *low_ms = 0u;
	}
	return (want > cap) ? cap : want;
}

static inline void HAKIOS_K63_NOFP
hakios_k63_gpu_ifpc_ka_update(bool ifpc_active, bool panel_dark, bool ka_held,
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
	bool heavy_work = heavy_boosted || (busy_pct >= HAKIOS_K63_GPU_KA_HEAVY_BUSY) ||
	    (eff_work_us >= HAKIOS_K63_GPU_KA_HEAVY_WORK_US && busy_pct >= HAKIOS_K63_GPU_KA_HEAVY_COMBO_BUSY);
	bool light_work = !heavy_work && (touch_boosted || busy_pct >= 28u);

	if (heavy_work) {
		if (light_ka_ms != NULL) *light_ka_ms = 0u;
		if (out_want_ka != NULL) *out_want_ka = true;
		if (out_drop_ka != NULL) *out_drop_ka = false;
		return;
	}
	if (sil_ms >= (uint64_t)HAKIOS_K63_GPU_KA_SIL_DROP_MS) {
		if (light_ka_ms != NULL) *light_ka_ms = 0u;
		if (out_want_ka != NULL) *out_want_ka = false;
		if (out_drop_ka != NULL) *out_drop_ka = ka_held;
		return;
	}
	if (light_work) {
		uint32_t lkm = (light_ka_ms != NULL) ? *light_ka_ms : 0u;
		if (ka_held) {
			if (lkm < HAKIOS_K63_GPU_KA_LIGHT_MAX_MS) {
				lkm += dt_ms;
			}
			if (light_ka_ms != NULL) *light_ka_ms = lkm;
			if (lkm >= HAKIOS_K63_GPU_KA_LIGHT_MAX_MS) {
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

static inline uint32_t HAKIOS_K63_NOFP
hakios_k63_lit_cap_override(bool k63_lit_en, uint32_t d, uint32_t cap, uint32_t top,
    bool game_or_hold, bool dom_interactive, bool frame_active, uint32_t total_busy)
{
	if (!k63_lit_en || game_or_hold || dom_interactive || frame_active || top == 0u ||
	    total_busy >= HAKIOS_K63_LIT_QUIET_BUSY_MAX) {
		return cap;
	}
	uint32_t pct = (d == 0u) ? 16u : (d == 1u ? 28u : 22u);
	uint32_t lim = (top * pct) / 100u;
	return (lim < cap) ? lim : cap;
}

static inline uint32_t HAKIOS_K63_NOFP
hakios_k63_lit_idle_sleep_ms(bool k63_lit_en, bool all_at_idle, uint32_t cur_ddr,
    bool panel_dark, bool any_interact, bool frame_active, bool game_active,
    uint32_t total_busy, uint32_t base_sleep_ms)
{
	if (k63_lit_en && !panel_dark && all_at_idle && cur_ddr <= 0x0800u &&
	    !any_interact && !frame_active && !game_active && total_busy < 35u &&
	    base_sleep_ms < HAKIOS_K63_LIT_IDLE_SLEEP_MS) {
		return HAKIOS_K63_LIT_IDLE_SLEEP_MS;
	}
	return base_sleep_ms;
}

#ifdef __cplusplus
}
#endif

#endif /* HAKIOS_R957_K63_SUBWATT_H */

#ifndef HAKIOS_R954_K57_STANDBY_POWER_H
#define HAKIOS_R954_K57_STANDBY_POWER_H

/*
 * R954-K57: SM8550 Deep Dark-Screen Standby Power Reduction
 *           (0-FP/SIMD, pure integer freestanding C11 / C++ compatible header)
 *
 * Single-source-of-truth header compiled into BOTH:
 *   - XNU kernel (`psci_smp.c`, `cpu.c`, `hakios.cpufreq.c`, `hakios.fuxi_adreno.c`,
 *                 `hakios.ufshc.c`, `hakios.adsp.c`, `hakios.mpss.c`, `hakios.thermal.c`)
 *   - Host O2 + ASan/UBSan unit test suite (`test_r954_k57_standby_power.c`)
 *
 * Strictly layered on top of R953-K56 (preserving K17..K56, 120Hz p120-gate,
 * battery real-time refresh, and VPN exemptions) with 0 B default boot-args delta
 * and independent per-subsystem kill-switches:
 *   - `fuxi_psci_idle=0`       (K57A: CPU dark-screen PSCI Standby/Retention idle)
 *   - `fuxi_rpmh_standby=0`    (K57B: RPMh shared rail low-voltage + dark DDR/NoC/ACV)
 *   - `fuxi_gpu_standby=0`     (K57C: Adreno GMU dark-screen bw_idx=0 + 2s cadence)
 *   - `ufs_ahit=0`             (K57D: UFS 4.0 hardware Auto-Hibern8, default 15ms)
 *   - `fuxi_standby_wakeups=0` (K57E: ADSP/MPSS/NAS/Thermal/CPUFreq dark backoff)
 */

#include <stddef.h>
#include <stdint.h>
#ifndef __cplusplus
#include <stdbool.h>
#endif

#if defined(__aarch64__) && defined(__clang__)
#define HAKIOS_K57_NOFP __attribute__((target("no-fp-armv8,no-neon")))
#else
#define HAKIOS_K57_NOFP
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* ---- K57A: PSCI Standby/Retention constants ---- */
#define HAKIOS_K57_PSCI_MODE_OFF          0u
#define HAKIOS_K57_PSCI_MODE_DARK         1u
#define HAKIOS_K57_PSCI_MODE_ALWAYS       2u
/* Default OFF (0): XNU lacks SM8550 qcom-pdc wakeup routing; keep read-only PSCI probe banner */
#define HAKIOS_K57_PSCI_DEFAULT_MODE      HAKIOS_K57_PSCI_MODE_OFF
#define HAKIOS_K57_PSCI_DEFAULT_STATE     0x00000001u
/* Clear StateType in BOTH Extended (bit 30) and Original (bit 16) formats */
#define HAKIOS_K57_PSCI_POWERDOWN_MASK    ((1u << 30) | (1u << 16))

/* ---- K57B: RPMh Shared Rail & DDR/NoC/IPA Standby constants ---- */
#define HAKIOS_K57_RPMH_DARK_HOLD_MS      3000u
#define HAKIOS_K57_DDR_DARK_HOLD_MS       2500u   /* Strictly after panel_sleep (1520ms) */
#define HAKIOS_K57_RAIL_SAFE_NOM_LVL      256u    /* NOM: SM8550 active PCIe/MDSS floor */
#define HAKIOS_K57_CX_DARK_LVL            128u    /* v6 default: SVS (idx 3; kill-switch fuxi_rpmh_cx_lvl=192) */
#define HAKIOS_K57_MX_DARK_LVL            128u    /* v6 default: SVS (idx 3; kill-switch fuxi_rpmh_cx_lvl=192) */
#define HAKIOS_K57_MMCX_DARK_LVL          64u     /* v6 default: LOW_SVS (idx 2, gated on SLPIN) */
#define HAKIOS_K57_MXC_DARK_LVL           64u     /* v6 default: LOW_SVS (idx 2, gated on SLPIN) */
#define HAKIOS_K57_CX_MIN_SAFE_LVL        64u     /* LOW_SVS hard lower clamp (default stays 128 SVS) */
#define HAKIOS_K57_MMCX_MIN_SAFE_LVL      64u     /* LOW_SVS hard lower clamp */
#define HAKIOS_K57_CX_WAKE_LVL            256u    /* NOM */
#define HAKIOS_K57_MX_WAKE_LVL            256u    /* NOM */
#define HAKIOS_K57_MMCX_WAKE_LVL          65535u  /* cmd-db top_idx (100% lit parity) */
#define HAKIOS_K57_MXC_WAKE_LVL           65535u  /* cmd-db top_idx (100% lit parity) */
#define HAKIOS_K57_DDR_DARK_VOTE          0x0040u /* 64: v6 LPDDR5X/LLCC/SNOC/CNOC minimum active OPP */
#define HAKIOS_K57_DDR_DARK_MIN_VOTE      0x0010u /* 16: hard non-zero lower clamp for fuxi_ddr_dark */
#define HAKIOS_K57_DDR_DARK_MAX_VOTE      0x0400u /* 1024: upper clamp for fuxi_ddr_dark */
#define HAKIOS_K57_MM_DARK_VOTE           0x0040u /* 64: minimal non-zero MM0/MM1 dark floor (pre-SLPIN) */
#define HAKIOS_K57_MM_SLEEP_VOTE          0x0000u /* 0 (BCM_COMMIT): unvote MM0/MM1 when SLPIN+DISPCC gated */
#define HAKIOS_K57_ACV_DROP_MAX_VOTE      0x0800u /* drop ACV perf bit when DDR <= 0x0800 */
#define HAKIOS_K57_IPA_ECO_VOTE           0x60000001u /* IP0 BCM_VOTE(1, 1): lowest active OPP (never 0) */
#define HAKIOS_K57_IPA_FULL_VOTE          0x60003fffu /* IP0 BCM_VOTE(1, 0x3fff): full active */

/* ---- K57F: Secondary CPU Physical Power Collapse (PSCI_CPU_OFF/ON) ---- */
#define HAKIOS_K57_CPU_PARK_DEFAULT_EN    1u          /* kill-switch: fuxi_cpu_park=0 */
#define HAKIOS_K57_CPU_PARK_DEFAULT_MASK  0x000000feu /* CPUs 1..7 (2 Silver + 4 Gold + 1 X3 Prime) */
#define HAKIOS_K57_CPU_PARK_HOLD_MS       8000u       /* v6: skip lockscreen poster burst (2800ms -> 8000ms) */
#define HAKIOS_K57_CPU_PARK_MIN_HOLD_MS   2000u
#define HAKIOS_K57_CPU_PARK_MAX_HOLD_MS   60000u
#define HAKIOS_K57_CPU_PARK_MAX_BUSY      35u         /* wait until total_busy < 35% before parking */
#define HAKIOS_K57_CPU_PARK_FORCE_MS      30000u      /* ceiling so noisy bg daemon cannot block forever */

/* ---- K57C: Adreno 740 GPU Dark-Screen & Lit-Static Standby constants ---- */
#define HAKIOS_K57_GPU_DARK_BW0_MS        3000u
#define HAKIOS_K57_GPU_LIT_BW0_MS         1500u   /* v8: opt-in only (fuxi_lit_eco=0 default for 0-drop 120Hz) */
#define HAKIOS_K57_GPU_CX_SLEEP_MS        10000u  /* v8: opt-in only (fuxi_gpu_cx_sleep=0 default; GX IFPC+bw0 active) */
#define HAKIOS_K57_GPU_DARK_WAIT_MS       2000u
#define HAKIOS_K57_GPU_LIT_IDLE_WAIT_MS   500u
#define HAKIOS_K57_GPU_ACTIVE_WAIT_MS     80u

/* ---- K57G: Bright-Screen Static Eco (v8: default OFF = 0 for 100% r953 120Hz parity) ---- */
#define HAKIOS_K57_LIT_ECO_HOLD_MS        1500u   /* v8: opt-in conservative hold (never drops on brief scroll pause) */
#define HAKIOS_K57_LIT_ECO_DDR_VOTE       0x0400u /* 1024: opt-in safe floor (no sub-0x400 cold-ramp hitch) */
#define HAKIOS_K57_LIT_ECO_MM_VOTE        0x0040u /* 64: active non-zero MM0/MM1 when opt-in AutoRefresh paused */
#define HAKIOS_K57_LIT_ECO_MAX_BUSY       25u     /* require total_busy < 25% for opt-in lit-static eco */

/* ---- K57D: UFS 4.0 Hardware Auto-Hibern8 (JESD223 UFSHC_AHIT) ---- */
#define HAKIOS_K57_UFS_AHIT_DEFAULT_MS    15u
#define HAKIOS_K57_UFS_AHIT_MAX_MS        10000u
#define HAKIOS_K57_UFS_CAP_AUTOH8         (1u << 23)

/* ---- K57E: Kernel Wakeup Eradication constants ---- */
#define HAKIOS_K57_ADSP_DARK_MAX_US       50000u      /* v6: 25ms -> 50ms when dark & idle (instant IRQ wake) */
#define HAKIOS_K57_MPSS_LINK_DARK_US      50000u
#define HAKIOS_K57_MPSS_NAS_LIT_MS        2000u
#define HAKIOS_K57_MPSS_NAS_DARK_MS       30000u
#define HAKIOS_K57_THERMAL_DARK_MS        15000u
#define HAKIOS_K57_THERMAL_COOL_MC        55000
#define HAKIOS_K57_THERMAL_HOT_MC         68000
#define HAKIOS_K57_CPUFREQ_DARK_SLEEP_MS  1000u       /* dark pre-park cadence */
#define HAKIOS_K57_CPUFREQ_DEEP_SLEEP_MS  2000u       /* v6: steady parked+standby cadence (instant wake) */
#define HAKIOS_K57_K50_DARK_SUSPEND_MS    2000u   /* Dark SFI suspend window (12ms breathe = 0.6% duty) */
#define HAKIOS_K57_K50_DARK_WAIT_MS       500u    /* Dark K50 worker sleep while slots suspended */
#define HAKIOS_K57_PWR_DARK_POLL_MS       120u    /* Dark buttons SPMI poll (-58% wakeups, <120ms wake) */
#define HAKIOS_K57_PWR_DARK_POLL_MIN_MS   50u
#define HAKIOS_K57_PWR_DARK_POLL_MAX_MS   200u

/* ========================================================================== *
 * K57A: PSCI Standby/Retention Safety Helpers                                *
 * ========================================================================== */

static inline uint32_t HAKIOS_K57_NOFP
hakios_k57_psci_sanitize_standby_state(uint32_t raw_state)
{
	/*
	 * Mathematically enforce StateType == 0 (Standby/Retention, full CPU
	 * architectural state preserved, direct return from PSCI_CPU_SUSPEND)
	 * in BOTH Original (bit 16) and Extended StateID (bit 30) encodings.
	 */
	return raw_state & ~HAKIOS_K57_PSCI_POWERDOWN_MASK;
}

static inline bool HAKIOS_K57_NOFP
hakios_k57_psci_version_ok(int64_t ver_raw)
{
	if (ver_raw <= 0) {
		return false;
	}
	uint32_t major = ((uint32_t)ver_raw >> 16) & 0xffffu;
	return major >= 1u;
}

static inline bool HAKIOS_K57_NOFP
hakios_k57_psci_should_suspend(uint32_t mode, bool armed, bool panel_dark)
{
	if (!armed || mode == HAKIOS_K57_PSCI_MODE_OFF) {
		return false;
	}
	if (mode == HAKIOS_K57_PSCI_MODE_DARK) {
		return panel_dark;
	}
	return true;
}

static inline uint32_t HAKIOS_K57_NOFP
hakios_k57_psci_next_state_on_err(uint32_t cur_state, bool *out_keep_armed)
{
	if (cur_state != 0u) {
		if (out_keep_armed != NULL) {
			*out_keep_armed = true;
		}
		return 0u; /* Fall back once to architected shallowest standby state 0 */
	}
	if (out_keep_armed != NULL) {
		*out_keep_armed = false;
	}
	return 0u;
}

/* ========================================================================== *
 * K57B: RPMh Shared Rail & DDR/NoC Standby Helpers                           *
 * ========================================================================== */

static inline uint32_t HAKIOS_K57_NOFP
hakios_k57_cmd_db_pick_arc_index(const uint16_t *levels, uint32_t count, uint32_t want_level)
{
	if (levels == NULL || count == 0u) {
		return 0u;
	}
	if (want_level == 0u) {
		return 0u;
	}
	for (uint32_t i = 0u; i < count; i++) {
		if ((uint32_t)levels[i] >= want_level) {
			/* Never return index 0 (OFF) when a non-zero level was requested */
			if (i == 0u && count > 1u) {
				return 1u;
			}
			return i;
		}
	}
	return count - 1u;
}

static inline uint32_t HAKIOS_K57_NOFP
hakios_k57_rpmh_clamp_rail_lvl(uint32_t raw_lvl, uint32_t def_lvl, uint32_t min_lvl, uint32_t max_lvl)
{
	uint32_t v = (raw_lvl > 0u) ? raw_lvl : def_lvl;
	if (v < min_lvl) {
		v = min_lvl;
	}
	if (v > max_lvl) {
		v = max_lvl;
	}
	return v;
}

static inline uint32_t HAKIOS_K57_NOFP
hakios_k57_rpmh_rail_dark_level_ex(bool low_rail_en, bool panel_sleeping,
    uint32_t rail_idx, uint32_t cx_dark_lvl, uint32_t mmcx_dark_lvl)
{
	/*
	 * rail_idx: 0=cx.lvl, 1=mx.lvl, 2=mmcx.lvl, 3=mxc.lvl
	 * - low_rail_en=false: hold safe NOM(256) on all rails.
	 * - low_rail_en=true:
	 *     * cx.lvl / mx.lvl: gentle step down to clamped cx_dark_lvl (default 192 SVS_L1).
	 *     * mmcx.lvl / mxc.lvl: drop to clamped mmcx_dark_lvl (default 64 LOW_SVS) ONLY when
	 *       panel_sleeping==true (OLED DCS 0x10 Sleep In complete); otherwise hold safe NOM(256).
	 */
	if (!low_rail_en) {
		return HAKIOS_K57_RAIL_SAFE_NOM_LVL;
	}
	if (rail_idx == 0u || rail_idx == 1u) {
		return hakios_k57_rpmh_clamp_rail_lvl(cx_dark_lvl, HAKIOS_K57_CX_DARK_LVL,
		    HAKIOS_K57_CX_MIN_SAFE_LVL, HAKIOS_K57_RAIL_SAFE_NOM_LVL);
	}
	if (!panel_sleeping) {
		return HAKIOS_K57_RAIL_SAFE_NOM_LVL;
	}
	return hakios_k57_rpmh_clamp_rail_lvl(mmcx_dark_lvl, HAKIOS_K57_MMCX_DARK_LVL,
	    HAKIOS_K57_MMCX_MIN_SAFE_LVL, HAKIOS_K57_RAIL_SAFE_NOM_LVL);
}

static inline uint32_t HAKIOS_K57_NOFP
hakios_k57_rpmh_rail_dark_level(bool low_rail_en, uint32_t rail_idx)
{
	return hakios_k57_rpmh_rail_dark_level_ex(low_rail_en, true, rail_idx,
	    HAKIOS_K57_CX_DARK_LVL, HAKIOS_K57_MMCX_DARK_LVL);
}

static inline bool HAKIOS_K57_NOFP
hakios_k57_ipa_should_eco(bool eco_en, bool ipa_loaded, bool panel_dark,
    bool voice_active)
{
	/*
	 * Keep IPA 5.5 clock alive at low active OPP (0x60000040, NEVER off) during dark screen
	 * even when 5G NR WDS session is up (r954pass4 SIM inserted: wds_up==true throughout).
	 * Restore full turbo (0x60003fff) immediately on bright wake, voice call, or IPA teardown.
	 */
	return eco_en && ipa_loaded && panel_dark && !voice_active;
}

static inline bool HAKIOS_K57_NOFP
hakios_k57_rpmh_should_enter_standby(bool en, bool panel_dark, bool vdec_idle,
    bool cam_idle, uint32_t dark_ms)
{
	return en && panel_dark && vdec_idle && cam_idle &&
	    (dark_ms >= HAKIOS_K57_RPMH_DARK_HOLD_MS);
}

static inline bool HAKIOS_K57_NOFP
hakios_k57_rpmh_ddr_acv_enable_ex(bool rpmh_standby_en, bool panel_dark, uint32_t ddr_vote)
{
	/* v8 120Hz zero-drop rule: NEVER clear ACV during bright screen (eliminates DDR=0x400->0x2400 ramp jank) */
	if (!rpmh_standby_en || !panel_dark) {
		return true;
	}
	return ddr_vote > HAKIOS_K57_ACV_DROP_MAX_VOTE;
}

static inline bool HAKIOS_K57_NOFP
hakios_k57_rpmh_ddr_acv_enable(bool rpmh_standby_en, uint32_t ddr_vote)
{
	return hakios_k57_rpmh_ddr_acv_enable_ex(rpmh_standby_en, true, ddr_vote);
}

static inline uint32_t HAKIOS_K57_NOFP
hakios_k57_rpmh_clamp_ddr_dark(uint32_t raw_vote)
{
	uint32_t v = (raw_vote > 0u) ? raw_vote : HAKIOS_K57_DDR_DARK_VOTE;
	if (v < HAKIOS_K57_DDR_DARK_MIN_VOTE) {
		v = HAKIOS_K57_DDR_DARK_MIN_VOTE;
	}
	if (v > HAKIOS_K57_DDR_DARK_MAX_VOTE) {
		v = HAKIOS_K57_DDR_DARK_MAX_VOTE;
	}
	return v;
}

static inline uint32_t HAKIOS_K57_NOFP
hakios_k57_rpmh_dark_ddr_vote_ex(bool rpmh_standby_en, bool panel_dark, uint32_t dark_ms,
    uint32_t base_vote, uint32_t dark_floor)
{
	if (!rpmh_standby_en || !panel_dark || dark_ms < HAKIOS_K57_DDR_DARK_HOLD_MS) {
		return base_vote;
	}
	uint32_t floor_v = hakios_k57_rpmh_clamp_ddr_dark(dark_floor);
	return (base_vote > floor_v) ? floor_v : base_vote;
}

static inline uint32_t HAKIOS_K57_NOFP
hakios_k57_rpmh_dark_ddr_vote(bool rpmh_standby_en, bool panel_dark, uint32_t dark_ms, uint32_t base_vote)
{
	return hakios_k57_rpmh_dark_ddr_vote_ex(rpmh_standby_en, panel_dark, dark_ms,
	    base_vote, HAKIOS_K57_DDR_DARK_VOTE);
}

static inline uint32_t HAKIOS_K57_NOFP
hakios_k57_rpmh_extra_noc_vote_ex(bool rpmh_standby_en, bool panel_dark, bool panel_sleeping,
    uint32_t dark_ms, uint32_t noc_idx, uint32_t ddr_vote)
{
	/* extra_names[] = { "SN0", "CN0", "MM0", "MM1" } -> indices 2,3 are MM NoCs */
	if (rpmh_standby_en && panel_dark && dark_ms >= HAKIOS_K57_DDR_DARK_HOLD_MS && noc_idx >= 2u) {
		uint32_t mm_floor = panel_sleeping ? HAKIOS_K57_MM_SLEEP_VOTE : HAKIOS_K57_MM_DARK_VOTE;
		return (ddr_vote > mm_floor) ? mm_floor : ddr_vote;
	}
	return ddr_vote;
}

static inline uint32_t HAKIOS_K57_NOFP
hakios_k57_rpmh_extra_noc_vote(bool rpmh_standby_en, bool panel_dark, uint32_t dark_ms,
    uint32_t noc_idx, uint32_t ddr_vote)
{
	return hakios_k57_rpmh_extra_noc_vote_ex(rpmh_standby_en, panel_dark, false,
	    dark_ms, noc_idx, ddr_vote);
}

/* ========================================================================== *
 * K57C + K57G: Adreno 740 GPU Zero-BW / CX-Collapse & Lit-Static Eco         *
 * ========================================================================== */

static inline uint32_t HAKIOS_K57_NOFP
hakios_k57_lit_eco_ddr_vote(bool lit_eco_en, bool panel_dark, bool lit_quiet,
    uint32_t lit_idle_ms, uint32_t base_vote, uint32_t eco_floor)
{
	if (!lit_eco_en || panel_dark || !lit_quiet || lit_idle_ms < HAKIOS_K57_LIT_ECO_HOLD_MS) {
		return base_vote;
	}
	uint32_t floor_v = hakios_k57_rpmh_clamp_ddr_dark((eco_floor > 0u) ? eco_floor : HAKIOS_K57_LIT_ECO_DDR_VOTE);
	return (base_vote > floor_v) ? floor_v : base_vote;
}

static inline uint32_t HAKIOS_K57_NOFP
hakios_k57_lit_eco_noc_vote(bool lit_eco_en, bool panel_dark, bool panel_lit_idle,
    bool lit_quiet, uint32_t lit_idle_ms, uint32_t noc_idx, uint32_t ddr_vote)
{
	/* Drop MM0/MM1 (noc_idx >= 2) to active non-zero 0x0040 ONLY when ProMotion AutoRefresh is paused */
	if (lit_eco_en && !panel_dark && panel_lit_idle && lit_quiet &&
	    lit_idle_ms >= HAKIOS_K57_LIT_ECO_HOLD_MS && noc_idx >= 2u) {
		return (ddr_vote > HAKIOS_K57_LIT_ECO_MM_VOTE) ? HAKIOS_K57_LIT_ECO_MM_VOTE : ddr_vote;
	}
	return ddr_vote;
}

static inline bool HAKIOS_K57_NOFP
hakios_k57_gpu_want_bw0_ex(bool en, bool lit_eco_en, bool supported, bool panel_dark,
    bool ifpc_active, bool ka_held, uint32_t cur_opp, uint32_t dsub, bool fence_done, uint64_t sil_ms)
{
	if (!supported || !ifpc_active || ka_held || cur_opp > 1u || dsub != 0u || !fence_done) {
		return false;
	}
	if (panel_dark) {
		return en && (sil_ms >= (uint64_t)HAKIOS_K57_GPU_DARK_BW0_MS);
	}
	return en && lit_eco_en && (sil_ms >= (uint64_t)HAKIOS_K57_GPU_LIT_BW0_MS);
}

static inline bool HAKIOS_K57_NOFP
hakios_k57_gpu_want_bw0(bool en, bool supported, bool panel_dark, bool ifpc_active,
    bool ka_held, uint32_t cur_opp, uint32_t dsub, bool fence_done, uint64_t sil_ms)
{
	return hakios_k57_gpu_want_bw0_ex(en, false, supported, panel_dark,
	    ifpc_active, ka_held, cur_opp, dsub, fence_done, sil_ms);
}

static inline bool HAKIOS_K57_NOFP
hakios_k57_gpu_want_cx_sleep(bool cx_en, bool armed, bool ready, bool panel_dark,
    bool ifpc_active, bool ka_held, uint32_t dsub, bool fence_done, uint64_t dark_idle_ms)
{
	return cx_en && armed && ready && panel_dark && ifpc_active && !ka_held &&
	    dsub == 0u && fence_done && (dark_idle_ms >= (uint64_t)HAKIOS_K57_GPU_CX_SLEEP_MS);
}

static inline uint32_t HAKIOS_K57_NOFP
hakios_k57_gpu_wait_ms(bool wakeup_en, bool panel_dark, uint32_t cur_opp, uint32_t dsub)
{
	if (cur_opp <= 1u) {
		if (wakeup_en && panel_dark && dsub == 0u) {
			return HAKIOS_K57_GPU_DARK_WAIT_MS;
		}
		return HAKIOS_K57_GPU_LIT_IDLE_WAIT_MS;
	}
	return HAKIOS_K57_GPU_ACTIVE_WAIT_MS;
}

/* ========================================================================== *
 * K57D: UFS 4.0 Hardware Auto-Hibern8 (UFSHC_AHIT, JESD223)                  *
 * ========================================================================== */

static inline uint32_t HAKIOS_K57_NOFP
hakios_k57_ufs_ahit_encode(uint32_t idle_ms)
{
	if (idle_ms == 0u) {
		return 0u;
	}
	if (idle_ms > HAKIOS_K57_UFS_AHIT_MAX_MS) {
		idle_ms = HAKIOS_K57_UFS_AHIT_MAX_MS;
	}
	if (idle_ms <= 1000u) {
		/* TS = 3 (1 ms), AH8ITV = idle_ms (1..1000 fits in 10 bits) */
		return (3u << 10) | (idle_ms & 0x3ffu);
	}
	/* TS = 4 (10 ms), AH8ITV = ceil(idle_ms / 10) (101..1000 fits in 10 bits) */
	uint32_t units = (idle_ms + 9u) / 10u;
	if (units > 0x3ffu) {
		units = 0x3ffu;
	}
	return (4u << 10) | units;
}

static inline uint32_t HAKIOS_K57_NOFP
hakios_k57_ufs_ahit_decode_ms(uint32_t ahit_reg)
{
	uint32_t tv = ahit_reg & 0x3ffu;
	uint32_t ts = (ahit_reg >> 10) & 0x7u;
	if (tv == 0u) {
		return 0u;
	}
	switch (ts) {
	case 0u: return (tv + 999u) / 1000u;     /* 1 us */
	case 1u: return (tv + 99u) / 100u;       /* 10 us */
	case 2u: return (tv + 9u) / 10u;         /* 100 us */
	case 3u: return tv;                      /* 1 ms */
	case 4u: return tv * 10u;                /* 10 ms */
	case 5u: return tv * 100u;               /* 100 ms */
	default: return 0u;
	}
}

/* ========================================================================== *
 * K57E: Kernel Wakeup Source Eradication Helpers                             *
 * ========================================================================== */

static inline uint32_t HAKIOS_K57_NOFP
hakios_k57_adsp_link_sleep_us(uint32_t idle_loops, bool eco_en, bool wakeup_en,
    bool panel_dark, bool audio_active, bool rpc_busy)
{
	if (!eco_en || idle_loops == 0u || rpc_busy) {
		return 1000u;
	}
	if (!wakeup_en || !panel_dark || audio_active) {
		/* Exact r953 K56D lit/audio behavior: 1 -> 2 -> 3 -> 4ms */
		if (idle_loops >= 3u) {
			return 4000u;
		}
		return 1000u + (idle_loops * 1000u);
	}
	/* Dark screen, no active audio, no in-flight RPC: 1->2->4->8->16->32->50ms */
	switch (idle_loops) {
	case 1u:  return 2000u;
	case 2u:  return 4000u;
	case 3u:  return 8000u;
	case 4u:  return 16000u;
	case 5u:  return 32000u;
	default:  return HAKIOS_K57_ADSP_DARK_MAX_US;
	}
}

static inline uint32_t HAKIOS_K57_NOFP
hakios_k57_mpss_link_sleep_us(uint32_t idle_ticks, bool busy, bool wakeup_en, bool panel_dark)
{
	if (busy) {
		return 1000u;
	}
	if (idle_ticks < 200u) {
		return 1000u;
	}
	if (idle_ticks < 300u) {
		return 4000u;
	}
	if (idle_ticks < 400u) {
		return 10000u;
	}
	if (wakeup_en && panel_dark) {
		return HAKIOS_K57_MPSS_LINK_DARK_US;
	}
	return 20000u;
}

static inline uint32_t HAKIOS_K57_NOFP
hakios_k57_mpss_nas_sleep_ms(bool wakeup_en, bool panel_dark, bool voice_active)
{
	if (wakeup_en && panel_dark && !voice_active) {
		return HAKIOS_K57_MPSS_NAS_DARK_MS;
	}
	return HAKIOS_K57_MPSS_NAS_LIT_MS;
}

static inline uint32_t HAKIOS_K57_NOFP
hakios_k57_thermal_poll_ms(uint32_t base_ms, int32_t max_mc, bool wakeup_en, bool panel_dark)
{
	uint32_t next_ms = base_ms;
	if (max_mc >= HAKIOS_K57_THERMAL_HOT_MC && next_ms > 500u) {
		return 500u;
	}
	if (wakeup_en && panel_dark && max_mc < HAKIOS_K57_THERMAL_COOL_MC &&
	    next_ms < HAKIOS_K57_THERMAL_DARK_MS) {
		return HAKIOS_K57_THERMAL_DARK_MS;
	}
	return next_ms;
}

static inline uint32_t HAKIOS_K57_NOFP
hakios_k57_cpufreq_dark_sleep_ms_ex(bool wakeup_en, bool panel_dark, bool deep_steady, uint32_t base_sleep_ms)
{
	if (wakeup_en && panel_dark && base_sleep_ms >= 500u) {
		return deep_steady ? HAKIOS_K57_CPUFREQ_DEEP_SLEEP_MS : HAKIOS_K57_CPUFREQ_DARK_SLEEP_MS;
	}
	return base_sleep_ms;
}

static inline uint32_t HAKIOS_K57_NOFP
hakios_k57_cpufreq_dark_sleep_ms(bool wakeup_en, bool panel_dark, uint32_t base_sleep_ms)
{
	return hakios_k57_cpufreq_dark_sleep_ms_ex(wakeup_en, panel_dark, false, base_sleep_ms);
}

static inline uint32_t HAKIOS_K57_NOFP
hakios_k57_sfi_suspend_ms(bool wakeup_en, bool panel_dark, uint32_t base_suspend_ms)
{
	if (wakeup_en && panel_dark && base_suspend_ms < HAKIOS_K57_K50_DARK_SUSPEND_MS) {
		return HAKIOS_K57_K50_DARK_SUSPEND_MS;
	}
	return base_suspend_ms;
}

static inline uint32_t HAKIOS_K57_NOFP
hakios_k57_sfi_wait_ms(bool wakeup_en, bool panel_dark, uint32_t base_wait_ms)
{
	/* Preserve 0 (idle infinite sleep) and <= 20ms (12ms breathe pulse); relax dark steady poll */
	if (!wakeup_en || !panel_dark || base_wait_ms == 0u || base_wait_ms <= 20u) {
		return base_wait_ms;
	}
	return (base_wait_ms < HAKIOS_K57_K50_DARK_WAIT_MS) ? HAKIOS_K57_K50_DARK_WAIT_MS : base_wait_ms;
}

static inline uint32_t HAKIOS_K57_NOFP
hakios_k57_buttons_dark_poll_ms(uint32_t r922_dark_poll_ms, uint32_t wakeup_en,
    uint32_t dark_poll_en, uint32_t pwr_fast_wake_en, uint32_t override_ms)
{
	if (dark_poll_en == 0u || pwr_fast_wake_en == 0u || wakeup_en == 0u) {
		return r922_dark_poll_ms;
	}
	uint32_t ms = (override_ms > 0u) ? override_ms : HAKIOS_K57_PWR_DARK_POLL_MS;
	if (ms < HAKIOS_K57_PWR_DARK_POLL_MIN_MS) {
		ms = HAKIOS_K57_PWR_DARK_POLL_MIN_MS;
	} else if (ms > HAKIOS_K57_PWR_DARK_POLL_MAX_MS) {
		ms = HAKIOS_K57_PWR_DARK_POLL_MAX_MS;
	}
	return ms;
}

static inline uint32_t HAKIOS_K57_NOFP
hakios_k57_buttons_step_ms(uint32_t dark_poll_en, bool edge_pending, bool is_dark,
    uint32_t lit_ms, uint32_t dark_ms, uint32_t edge_ms)
{
	if (dark_poll_en == 0u) {
		return lit_ms;
	}
	if (edge_pending) {
		return edge_ms;
	}
	return is_dark ? dark_ms : lit_ms;
}

/* ========================================================================== *
 * K57F: Secondary CPU Physical Power-Collapse (PSCI_CPU_OFF/ON) Helpers      *
 * ========================================================================== */

static inline uint32_t HAKIOS_K57_NOFP
hakios_k57_cpu_park_sanitize_mask(uint32_t raw_mask, uint32_t max_cpu, uint32_t master_cpu)
{
	if (max_cpu == 0u) {
		return 0u; /* Single-CPU (e.g. QEMU 1-vCPU): never park */
	}
	uint32_t limit = (max_cpu >= 31u) ? 31u : max_cpu;
	uint32_t valid_bits = (limit == 31u) ? 0xffffffffu : ((1u << (limit + 1u)) - 1u);
	uint32_t m = raw_mask & valid_bits;
	if (master_cpu < 32u) {
		m &= ~(1u << master_cpu); /* NEVER park master/boot CPU */
	}
	return m;
}

static inline uint32_t HAKIOS_K57_NOFP
hakios_k57_cpu_park_clamp_delay(uint32_t raw_ms)
{
	uint32_t ms = (raw_ms > 0u) ? raw_ms : HAKIOS_K57_CPU_PARK_HOLD_MS;
	if (ms < HAKIOS_K57_CPU_PARK_MIN_HOLD_MS) {
		ms = HAKIOS_K57_CPU_PARK_MIN_HOLD_MS;
	}
	if (ms > HAKIOS_K57_CPU_PARK_MAX_HOLD_MS) {
		ms = HAKIOS_K57_CPU_PARK_MAX_HOLD_MS;
	}
	return ms;
}

static inline bool HAKIOS_K57_NOFP
hakios_k57_cpu_park_ready(bool panel_dark, bool vdec_idle, bool cam_idle,
    uint32_t dark_ms, uint32_t delay_ms, uint32_t total_busy)
{
	if (!panel_dark || !vdec_idle || !cam_idle) {
		return false;
	}
	uint32_t hold_ms = hakios_k57_cpu_park_clamp_delay(delay_ms);
	if (dark_ms < hold_ms) {
		return false;
	}
	uint32_t force_ms = (hold_ms > HAKIOS_K57_CPU_PARK_FORCE_MS) ? hold_ms : HAKIOS_K57_CPU_PARK_FORCE_MS;
	return (total_busy < HAKIOS_K57_CPU_PARK_MAX_BUSY) || (dark_ms >= force_ms);
}

static inline bool HAKIOS_K57_NOFP
hakios_k57_cpu_park_should_enter(bool en, bool armed, bool panel_dark,
    uint32_t dark_ms, uint32_t valid_mask)
{
	return en && armed && panel_dark && (dark_ms >= HAKIOS_K57_CPU_PARK_HOLD_MS) && (valid_mask != 0u);
}

#ifdef __cplusplus
}
#endif

#endif /* HAKIOS_R954_K57_STANDBY_POWER_H */

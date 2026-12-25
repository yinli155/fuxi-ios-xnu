#ifndef HAKIOS_R959_K64_SNOWSCREEN_H
#define HAKIOS_R959_K64_SNOWSCREEN_H

/*
 * R959-K64: SM8550 Intermittent Snowscreen (2-Slice DSC 1.2 / DSI0 PHY-PLL /
 *           MMCX / MMNOC-DDR / Panel Sleep-Wake Race) Root-Cause Eradication
 *           (0-FP/SIMD, pure integer freestanding C11 / C++17 compatible header)
 *
 * Single-source-of-truth header compiled into BOTH:
 *   - XNU kernel (`hakios.cpufreq.c`, `MiniIOMobileFramebuffer.cpp`, `hakios.fuxi_camera.c`)
 *   - Host O2 + ASan/UBSan unit test suite (`test_r959_k64_snowscreen.c`)
 *
 * Strictly layered on top of R957-K63/K63R + R956-K61/K62 + R955-K59/K60 + R954-K57/K58
 * with 0 B default boot-args delta and independent per-item kill-switches:
 *   - `fuxi_k64_mmcx_safe=0`    (K64A: keep mmcx.lvl=65535 in dark & camera close + 500us wake settle)
 *   - `fuxi_k64_ddr_sync=0`     (K64B: sync MC0/SH0=0x0800+ACV=1+MM0/MM1=0x0800 on wake + locked stale-dark abort)
 *   - `fuxi_k64_mm_unvote=1`    (K64B opt-in: default 0 keeps safe minimal active MM0/MM1=0x0040 in dark)
 *   - `fuxi_dsi_phy_sleep=1`    (K64C opt-in: default 0 keeps DSI0 PHY in clean LP-11 stop state; DISPCC+HF_AXI still gated)
 *   - `fuxi_k64_phy_retry=0`    (K64C: 100us REFGEN/bias settle + 3-attempt bounded PLL lock retry + post-lock verify)
 *   - `fuxi_k64_panel_guard=0`  (K64D: 5-state atomic sleep/wake SM + MIPI DCS tSLPIN>=120ms + locked BL MMIO guard)
 *   - `fuxi_k64_wake_resync=0`  (K64E: 3-try DCS 0x11/0x29 + DSI FIFO reset + 120Hz/DBV/fresh DPU scan BEFORE 0x29)
 */

#include <stddef.h>
#include <stdint.h>
#ifndef __cplusplus
#include <stdbool.h>
#endif

#if defined(__aarch64__) && defined(__clang__) && !defined(HAKIOS_K64_HOST_TEST)
#define HAKIOS_K64_NOFP __attribute__((target("no-fp-armv8,no-neon"), unused))
#else
#define HAKIOS_K64_NOFP __attribute__((unused))
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* ---- K64A: MMCX Rail Safety & Regulator Wake Settle ---- */
#define HAKIOS_K64_MMCX_SAFE_LVL            65535u /* Match r956 368s zero-snowscreen mmcx stability */
#define HAKIOS_K64_RPMH_WAKE_SETTLE_US      500u   /* PM8550 buck + MMNOC settle before DISPCC/DSI0 */

/* ---- K64B: Synchronous DDR/ACV/MMNOC Wake & Safe Dark MM Floor ---- */
#define HAKIOS_K64_WAKE_DDR_FLOOR           0x0800u
#define HAKIOS_K64_WAKE_MM_FLOOR            0x0800u
#define HAKIOS_K64_DARK_MM_SAFE_FLOOR       0x0040u

/* ---- K64C: DSI0 4nm PHY Safe Default (LP-11) & Bounded PLL Retry ---- */
#define HAKIOS_K64_DSI_PHY_SLEEP_DEFAULT    0u
#define HAKIOS_K64_PHY_REFGEN_SETTLE_US     100u
#define HAKIOS_K64_PHY_BIAS_SETTLE_US       100u
#define HAKIOS_K64_PHY_PLL_RETRY_GAP_US     100u
#define HAKIOS_K64_PHY_PLL_POLL_TRIES       200u   /* 200 * 100us = 20ms per attempt */
#define HAKIOS_K64_PHY_PLL_MAX_ATTEMPTS     3u
#define HAKIOS_K64_PHY_POST_CLK_SETTLE_US   200u
#define HAKIOS_K64_DSI_WAKE_SETTLE_US       200u
#define HAKIOS_K64_DSI_FIFO_RESET_OFF       0x1ecu

/* ---- K64D: 5-State Panel SM & Samsung E6 MIPI DCS tSLPIN Contract ---- */
#define HAKIOS_K64_PANEL_AWAKE              0u
#define HAKIOS_K64_PANEL_DARK_PENDING       1u
#define HAKIOS_K64_PANEL_SLEEPING           2u
#define HAKIOS_K64_PANEL_WAKING             3u
#define HAKIOS_K64_PANEL_ENTERING_SLEEP     4u
#define HAKIOS_K64_TSLPIN_MIN_MS            120u   /* MIPI DCS §6.50 mandatory 0x10 -> 0x11 gap */

/* ---- K64E: Wake DCS Retry & Pre-DISPON DDIC GRAM Refresh ---- */
#define HAKIOS_K64_DCS_MAX_RETRIES          3u
#define HAKIOS_K64_PRE_DISPON_SCAN_MS       18u    /* >= 2 TE frames @ 120Hz (8.33ms/TE) */

/* ========================================================================== *
 * K64A: MMCX Safe Rail Policy & Wake Settle                                  *
 * ========================================================================== */

/*
 * Returns true if rail_idx (0=cx, 1=mx, 2=mmcx, 3=mxc) must be excluded from
 * dark-screen voltage step-down to prevent SM8550 MDSS/DSC/PHY retention loss.
 * By default (k64_mmcx_safe=true, k63_mmcx64=false, explicit_mmcx_lvl=0),
 * mmcx.lvl (rail_idx==2) stays untouched at 65535 (exact r956 zero-snowscreen
 * parity) while cx/mx/mxc continue saving dark standby power.
 */
static inline bool HAKIOS_K64_NOFP
hakios_k64_rail_should_skip_dark(bool k64_mmcx_safe, bool k63_mmcx64,
    uint32_t explicit_mmcx_lvl, uint32_t rail_idx)
{
	if (rail_idx != 2u) {
		return false;
	}
	return k64_mmcx_safe && !k63_mmcx64 && (explicit_mmcx_lvl == 0u);
}

static inline uint32_t HAKIOS_K64_NOFP
hakios_k64_wake_settle_us(bool k64_mmcx_safe, bool any_lifted)
{
	return (k64_mmcx_safe && any_lifted) ? HAKIOS_K64_RPMH_WAKE_SETTLE_US : 0u;
}

static inline uint32_t HAKIOS_K64_NOFP
hakios_k64_cam_mmcx_relax_level(bool k64_mmcx_safe, uint32_t cam_relax_en)
{
	if (k64_mmcx_safe || cam_relax_en == 0u) {
		return HAKIOS_K64_MMCX_SAFE_LVL;
	}
	return 256u; /* NOM */
}

/* ========================================================================== *
 * K64B: Synchronous DDR/ACV/MMNOC Wake & Stale Dark-Drop Guard               *
 * ========================================================================== */

static inline bool HAKIOS_K64_NOFP
hakios_k64_mm_allow_unvote(bool mm_unvote_opt_in, bool panel_sleeping)
{
	return mm_unvote_opt_in && panel_sleeping;
}

static inline uint32_t HAKIOS_K64_NOFP
hakios_k64_ensure_awake_mm_floor(bool k64_ddr_sync)
{
	return k64_ddr_sync ? HAKIOS_K64_WAKE_MM_FLOOR : 0x0400u;
}

static inline bool HAKIOS_K64_NOFP
hakios_k64_ensure_awake_needs_ddr_lift(bool k64_ddr_sync, uint32_t cur_ddr, bool cur_acv)
{
	return k64_ddr_sync && ((cur_ddr < HAKIOS_K64_WAKE_DDR_FLOOR) || !cur_acv);
}

static inline bool HAKIOS_K64_NOFP
hakios_k64_ensure_awake_needs_mm_lift(bool k64_ddr_sync, uint32_t cur_mm)
{
	return cur_mm < hakios_k64_ensure_awake_mm_floor(k64_ddr_sync);
}

static inline bool HAKIOS_K64_NOFP
hakios_k64_ddr_is_dark_transition(bool panel_dark, uint32_t eff_vote,
    uint32_t want_mm, bool want_acv)
{
	return panel_dark ||
	    (eff_vote < HAKIOS_K64_WAKE_DDR_FLOOR) ||
	    (want_mm < HAKIOS_K64_WAKE_MM_FLOOR) ||
	    !want_acv;
}

/*
 * Called under k57_rpmh_lock inside ddr_apply_dynamic_ex() to prevent a stale
 * governor tick (which sampled panel_dark=true before a concurrent power-button
 * wake) from overwriting restored lit DDR/ACV/MMNOC back to dark 0x40/ACV=0/MM=0.
 */
static inline bool HAKIOS_K64_NOFP
hakios_k64_ddr_dark_drop_allowed(bool k64_ddr_sync, bool sampled_dark, bool live_dark)
{
	if (!k64_ddr_sync) {
		return true;
	}
	if (sampled_dark && !live_dark) {
		return false;
	}
	return true;
}

/* ========================================================================== *
 * K64C: DSI0 4nm PHY/PLL Bounded Retry & Lock Verification                   *
 * ========================================================================== */

static inline uint32_t HAKIOS_K64_NOFP
hakios_k64_phy_pll_max_attempts(bool k64_phy_retry)
{
	return k64_phy_retry ? HAKIOS_K64_PHY_PLL_MAX_ATTEMPTS : 1u;
}

static inline uint32_t HAKIOS_K64_NOFP
hakios_k64_phy_pll_poll_iters(bool k64_phy_retry)
{
	return k64_phy_retry ? HAKIOS_K64_PHY_PLL_POLL_TRIES : 50u;
}

static inline uint32_t HAKIOS_K64_NOFP
hakios_k64_phy_settle_us(bool k64_phy_retry)
{
	return k64_phy_retry ? HAKIOS_K64_PHY_REFGEN_SETTLE_US : 5u;
}

static inline uint32_t HAKIOS_K64_NOFP
hakios_k64_dsi_wake_settle_us(bool k64_phy_retry)
{
	return k64_phy_retry ? HAKIOS_K64_DSI_WAKE_SETTLE_US : 100u;
}

static inline bool HAKIOS_K64_NOFP
hakios_k64_phy_pll_status_locked(uint32_t pll_status1)
{
	return (pll_status1 & 1u) != 0u;
}

/*
 * Pure-integer bounded PLL lock retry helper (used by both kernel & host tests).
 * `attempt_fn` runs one PLL power-up / SPARE4-reset / lock-poll cycle and returns
 * true iff PLL_STATUS1 bit 0 locked AND remained locked after CLK_CFG1 enable.
 */
typedef bool (*hakios_k64_pll_attempt_fn)(uint32_t attempt_idx, void *ctx);

static inline bool HAKIOS_K64_NOFP
hakios_k64_phy_pll_lock_with_retry(bool k64_phy_retry,
    hakios_k64_pll_attempt_fn attempt_fn, void *ctx, uint32_t *out_attempts)
{
	uint32_t max_att = hakios_k64_phy_pll_max_attempts(k64_phy_retry);
	uint32_t done = 0u;
	bool ok = false;
	if (attempt_fn != NULL) {
		for (uint32_t a = 0u; a < max_att; a++) {
			done = a + 1u;
			if (attempt_fn(a, ctx)) {
				ok = true;
				break;
			}
		}
	}
	if (out_attempts != NULL) {
		*out_attempts = done;
	}
	return ok;
}

/* ========================================================================== *
 * K64D: 5-State Atomic Panel Sleep/Wake Guards & MIPI DCS tSLPIN >= 120ms    *
 * ========================================================================== */

/*
 * Computes remaining milliseconds [0..120] to wait before issuing DCS 0x11 SLPOUT
 * after DCS 0x10 SLPIN completed at `slpin_done_ms`.
 */
static inline uint32_t HAKIOS_K64_NOFP
hakios_k64_tslpin_wait_ms(bool k64_panel_guard, uint64_t slpin_done_ms, uint64_t now_ms)
{
	if (!k64_panel_guard || slpin_done_ms == 0ULL) {
		return 0u;
	}
	if (now_ms < slpin_done_ms) {
		return HAKIOS_K64_TSLPIN_MIN_MS;
	}
	uint64_t elapsed = now_ms - slpin_done_ms;
	if (elapsed >= (uint64_t)HAKIOS_K64_TSLPIN_MIN_MS) {
		return 0u;
	}
	return (uint32_t)((uint64_t)HAKIOS_K64_TSLPIN_MIN_MS - elapsed);
}

static inline bool HAKIOS_K64_NOFP
hakios_k64_wake_must_lock(bool k64_panel_guard, uint32_t prev_dark,
    bool hw_asleep, bool sleep_busy, bool clk_gated)
{
	if (prev_dark != 0u || hw_asleep) {
		return true;
	}
	if (!k64_panel_guard) {
		return false;
	}
	return sleep_busy || clk_gated;
}

static inline bool HAKIOS_K64_NOFP
hakios_k64_bl_mmio_blocked(bool k64_panel_guard, uint32_t panel_state,
    bool hw_asleep, bool clk_gated)
{
	if (!k64_panel_guard) {
		return false;
	}
	return hw_asleep || clk_gated ||
	    (panel_state == HAKIOS_K64_PANEL_SLEEPING) ||
	    (panel_state == HAKIOS_K64_PANEL_WAKING) ||
	    (panel_state == HAKIOS_K64_PANEL_ENTERING_SLEEP);
}

/*
 * Checked inside fuxiPanelSleepCallback() right after the 20ms DISPOFF->SLPIN gap:
 * if wake arrived or generation advanced, abort BEFORE 0x10 and immediately send
 * 0x29 DISPON + restore AutoRefresh -> return cleanly to AWAKE.
 */
static inline bool HAKIOS_K64_NOFP
hakios_k64_sleep_abort_before_slpin(bool k64_panel_guard, bool live_dark,
    bool stopping, uint32_t cur_gen, uint32_t expected_gen)
{
	if (!k64_panel_guard) {
		return false;
	}
	return !live_dark || stopping || (cur_gen != expected_gen);
}

/*
 * Checked inside fuxiPanelSleepCallback() right after 0x10 SLPIN completes:
 * if wake arrived during the 1-2ms 0x10 transaction, skip DISPCC/HF_AXI/PHY
 * gating so the waiting wake thread does not pay a needless gate/ungate cycle.
 */
static inline bool HAKIOS_K64_NOFP
hakios_k64_sleep_skip_clkgate(bool k64_panel_guard, bool live_dark,
    bool stopping, uint32_t cur_gen, uint32_t expected_gen)
{
	if (!k64_panel_guard) {
		return false;
	}
	return !live_dark || stopping || (cur_gen != expected_gen);
}

/* ========================================================================== *
 * K64E: Wake DCS Bounded Retry Ladder & Pre-DISPON DDIC GRAM Resync          *
 * ========================================================================== */

static inline uint32_t HAKIOS_K64_NOFP
hakios_k64_dcs_max_attempts(bool k64_wake_resync)
{
	return k64_wake_resync ? HAKIOS_K64_DCS_MAX_RETRIES : 1u;
}

/* HS -> LP -> HS retry ladder */
static inline bool HAKIOS_K64_NOFP
hakios_k64_dcs_retry_use_lp(uint32_t attempt_idx)
{
	return (attempt_idx & 1u) != 0u;
}

static inline bool HAKIOS_K64_NOFP
hakios_k64_should_prescan_before_dispon(bool k64_wake_resync, bool slpout_ok)
{
	return k64_wake_resync && slpout_ok;
}

#ifdef __cplusplus
}
#endif

#endif /* HAKIOS_R959_K64_SNOWSCREEN_H */

#ifndef HAKIOS_R954_K57_IO_DISPLAY_H
#define HAKIOS_R954_K57_IO_DISPLAY_H

/*
 * R954-K57 Display & I/O Peripheral Deep Standby Policy Header
 *
 * Pure integer, zero FP/SIMD, zero allocation, dual C/C++ compatible.
 * Shared between XNU kernel drivers and Host O2 + ASan/UBSan unit tests:
 *   1. OLED Panel + MIPI DSI0 + DPU AutoRefresh + SM8550 DISPCC/DSI0 Clock Gate
 *      (kill-switches: `fuxi_panel_sleep=0`, `fuxi_disp_clk_gate=0`; default `2` =
 *       DCS 0x28 + 0x10 Sleep In + DISPCC/DSI0 functional clock gate / reverse-order
 *       clock ungate + HS(LP) 0x11 + 120ms + 0x29).
 *   2. FTM5 Touch dark-screen Sense-Off sleep + instant wake state machine
 *      (kill-switch: `fuxi_touch_sleep=0`, default `1`).
 *   3. PCIe0 ASPM L1-only + CLKPM + SN7 dark bandwidth floor + Wi-Fi dark IRQ poll
 *      (kill-switches: `fuxi_pcie_aspm=0`, `fuxi_pcie_clkpm=0`, `fuxi_pcie_dark_sn7=0`, `fuxi_wifi_ps=0`).
 *   4. Camera RPMh ARC rail relax (`fuxi_cam_rail_relax=0`), Audio idle mic/amp
 *      power-down + dark thread backoff (`fuxi_audio_idle_sleep=0`), and BT
 *      dark UART poll backoff (`fuxi_bt_dark_poll=0`).
 */

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(__aarch64__) && !defined(HAKIOS_K57_IO_HOST_TEST)
#define HAKIOS_K57_IO_NOFP __attribute__((target("no-fp-armv8,no-neon"), unused))
#else
#define HAKIOS_K57_IO_NOFP __attribute__((unused))
#endif

/* ======================================================================== *
 * 1. Display Panel + MIPI DSI0 + DPU AutoRefresh Sleep State Machine       *
 * ======================================================================== */

#define HAKIOS_K57_PANEL_SLEEP_OFF          0u
#define HAKIOS_K57_PANEL_SLEEP_DISPOFF      1u  /* Fallback: DCS 0x28 + INTF_1 AutoRefresh=0 */
#define HAKIOS_K57_PANEL_SLEEP_SLPIN        2u  /* Default v4: DCS 0x28 + 20ms + 0x10 / HS(LP) 0x11 + 120ms + 0x29 */

#define HAKIOS_K57_PANEL_DARK_DEBOUNCE_MS   1500u
#define HAKIOS_K57_PANEL_SLPIN_GAP_MS       20u
#define HAKIOS_K57_PANEL_SLPOUT_WAIT_MS     120u
#define HAKIOS_K57_LIT_IDLE_DEBOUNCE_MS     1500u /* Opt-in ProMotion CMD-mode static AutoRefresh pause debounce */

/* SM8550 DSI0 embedded FIFO short-write-0-param words (LAST=1, LONG=0, DT=0x05) */
#define HAKIOS_K57_DCS_DISPLAY_OFF_WORD     0x80050028u
#define HAKIOS_K57_DCS_SLEEP_IN_WORD        0x80050010u
#define HAKIOS_K57_DCS_SLEEP_OUT_WORD       0x80050011u
#define HAKIOS_K57_DCS_DISPLAY_ON_WORD      0x80050029u

/* SM8550 DSI_CMD_MODE_DMA_CTRL (0x03c) bit 26: 0 = HS mode, 1 = LP mode */
#define HAKIOS_K57_DSI_DMA_LP_BIT           (1u << 26)
/* SM8550 DPU INTF_1 kIntfAutoRefresh (0x2b4) bit 31: AUTO_REFRESH_ENABLE */
#define HAKIOS_K57_INTF_AUTO_REFRESH_EN     (1u << 31)
#define HAKIOS_K57_INTF_AUTO_REFRESH_DFLT   0x80000001u

/*
 * SM8550 (kalama) verified DISPCC (0x0af00000) & DSI0 (0x0ae94000) clock gating
 * (offsets verified against upstream Linux drivers/clk/qcom/dispcc-sm8550.c,
 *  gcc-sm8550.c, and drivers/gpu/drm/msm/registers/display/dsi.xml).
 *
 * Strictly keeps MDSS_GDSC (0x9000) and DISP_CC_MDSS_AHB_CLK (0x80a4) +
 * DSI0 AHBS/AHBM clocks ON so 100% of DPU/DSC/DSI0 registers stay retained
 * with ZERO re-initialization and ZERO AHB bus-hang risk.
 */
#define HAKIOS_K57_GCC_DISP_WIN_PHYS        0x00124000ULL
#define HAKIOS_K57_GCC_DISP_AHB_OFF         0x3004u  /* 0x00127004: GCC_DISP_AHB_CLK (KEEP ON) */
#define HAKIOS_K57_GCC_DISP_HF_AXI_OFF      0x300cu  /* 0x0012700c: GCC_DISP_HF_AXI_CLK */
#define HAKIOS_K57_DISPCC_WIN_PHYS          0x0af08000ULL
#define HAKIOS_K57_DISPCC_MDSS_AHB_OFF      0x00a4u  /* 0x0af080a4: DISP_CC_MDSS_AHB_CLK (KEEP ON) */
#define HAKIOS_K57_DISPCC_MDSS_GDSC_OFF     0x1000u  /* 0x0af09000: MDSS_GDSC (KEEP ON) */

/* Functional MDSS branch CBCR offsets relative to 0x0af08000 (leaf DSI -> DPU core) */
#define HAKIOS_K57_DISPCC_CBCR_COUNT        7u
#define HAKIOS_K57_DISPCC_PCLK0_OFF         0x0004u  /* 0x8004: DISP_CC_MDSS_PCLK0_CLK */
#define HAKIOS_K57_DISPCC_BYTE0_OFF         0x0028u  /* 0x8028: DISP_CC_MDSS_BYTE0_CLK */
#define HAKIOS_K57_DISPCC_BYTE0_INTF_OFF    0x002cu  /* 0x802c: DISP_CC_MDSS_BYTE0_INTF_CLK */
#define HAKIOS_K57_DISPCC_ESC0_OFF          0x0038u  /* 0x8038: DISP_CC_MDSS_ESC0_CLK */
#define HAKIOS_K57_DISPCC_VSYNC_OFF         0x0024u  /* 0x8024: DISP_CC_MDSS_VSYNC_CLK */
#define HAKIOS_K57_DISPCC_MDP_LUT_OFF       0x0018u  /* 0x8018: DISP_CC_MDSS_MDP_LUT_CLK */
#define HAKIOS_K57_DISPCC_MDP_OFF           0x000cu  /* 0x800c: DISP_CC_MDSS_MDP_CLK */

#define HAKIOS_K57_CBCR_ENABLE              0x00000001u
#define HAKIOS_K57_CBCR_CLK_OFF             0x80000000u
#define HAKIOS_K57_GDSC_PWR_ON              0x80000000u

/*
 * SM8550 DSI0 (0x0ae94000, v2.7.0) uses DSI_6G_REG_SHIFT = +4 (verified in Linux dsi_cfg.c):
 *   LANE_STATUS = 0x0a8, LANE_CTRL = 0x0ac, CLK_CTRL = 0x11c, CLK_STATUS = 0x120.
 */
#define HAKIOS_K57_DSI_LANE_STATUS_OFF      0x0a8u
#define HAKIOS_K57_DSI_LANE_CTRL_OFF        0x0acu
#define HAKIOS_K57_DSI_CLKLN_HS_FORCE       (1u << 28) /* CLKLN_HS_FORCE_REQUEST */
#define HAKIOS_K57_DSI_CLK_CTRL_OFF         0x11cu
#define HAKIOS_K57_DSI_CLK_AHB_KEEP_MASK    0x03u      /* AHBS_HCLK_ON | AHBM_SCLK_ON */
#define HAKIOS_K57_DSI_CLK_FUNC_MASK        0x3cu      /* PCLK | DSICLK | BYTECLK | ESCCLK */

/*
 * SM8550 DSI0 4nm PHY (0x0ae95000 = dsi+0x1000) & PLL (0x0ae95500 = dsi+0x1500),
 * verified against upstream Linux sm8550.dtsi + dsi_phy_7nm.{c,xml}.
 * Strictly keeps CMN_CTRL_0 bit 6 (DIGTOP_PWRDN_B) & bit 7 (CLKSL_SHUTDOWNB) ON
 * so 100% of PHY timing/strength/PLL VCO divider calibration registers remain retained.
 */
#define HAKIOS_K57_DSI_PHY_CMN_BASE_OFF     0x1000u
#define HAKIOS_K57_DSI_PHY_PLL_BASE_OFF     0x1500u
#define HAKIOS_K57_PHY_CMN_CLK_CFG1_OFF     0x014u
#define HAKIOS_K57_PHY_CMN_CLK_CFG1_EN      (1u << 5)  /* CLK_EN */
#define HAKIOS_K57_PHY_CMN_RBUF_CTRL_OFF    0x01cu
#define HAKIOS_K57_PHY_CMN_CTRL_0_OFF       0x024u
#define HAKIOS_K57_PHY_CTRL0_DIGTOP_B       (1u << 6)  /* KEEP ON for retention */
#define HAKIOS_K57_PHY_CTRL0_ANALOG_MASK    0x3fu      /* PLL_SHUTDOWNB(5) | DLN0..3+CLK(0..4) */
#define HAKIOS_K57_PHY_CMN_PLL_CNTRL_OFF    0x03cu
#define HAKIOS_K57_PHY_CMN_LANE_CTRL1_OFF   0x0a4u
#define HAKIOS_K57_PHY_LANE_CONT_CLK_MASK   0x60u      /* BIT(5) | BIT(6) */
#define HAKIOS_K57_PHY_CMN_SPARE4_OFF       0x128u     /* GLBL_DIGTOP_SPARE4 (dig reset) */
#define HAKIOS_K57_PHY_CMN_SPARE10_OFF      0x1acu     /* GLBL_DIGTOP_SPARE10 (REFGEN vote) */
#define HAKIOS_K57_PHY_PLL_SYS_MUXES_OFF    0x028u     /* SYSTEM_MUXES */
#define HAKIOS_K57_PHY_PLL_STATUS1_OFF      0x1b0u     /* COMMON_STATUS_ONE (bit 0 = LOCK) */

static inline bool HAKIOS_K57_IO_NOFP
hakios_k57_dsi_phy_can_sleep(uint32_t phy_sleep_en, bool disarmed,
    uint32_t pll_cntrl, uint32_t pll_status1, uint32_t ctrl0)
{
	return (phy_sleep_en != 0u) && !disarmed &&
	       ((pll_cntrl & 1u) != 0u) &&
	       ((pll_status1 & 1u) != 0u) &&
	       ((ctrl0 & HAKIOS_K57_PHY_CTRL0_DIGTOP_B) != 0u);
}

static inline uint32_t HAKIOS_K57_IO_NOFP
hakios_k57_dsi_phy_ctrl0_sleep(uint32_t ctrl0)
{
	/* Shut down analog PLL bias + 5 TX lanes; strictly retain DIGTOP_PWRDN_B (6) & CLKSL (7) */
	return ctrl0 & ~HAKIOS_K57_PHY_CTRL0_ANALOG_MASK;
}

static inline uint32_t HAKIOS_K57_IO_NOFP
hakios_k57_dsi_phy_clk_cfg1_sleep(uint32_t cfg1)
{
	return cfg1 & ~HAKIOS_K57_PHY_CMN_CLK_CFG1_EN;
}

static inline uint32_t HAKIOS_K57_IO_NOFP
hakios_k57_dsi_phy_lane_ctrl1_sleep(uint32_t lc1)
{
	return lc1 & ~HAKIOS_K57_PHY_LANE_CONT_CLK_MASK;
}

static inline bool HAKIOS_K57_IO_NOFP
hakios_k57_disp_clk_should_gate(uint32_t gate_en, bool disarmed, bool slpin_sent)
{
	return (gate_en != 0u) && !disarmed && slpin_sent;
}

static inline bool HAKIOS_K57_IO_NOFP
hakios_k57_disp_cbcr_can_gate(uint32_t cbcr_val)
{
	/* Only gate clocks that are actively SW-enabled (BIT 0 == 1) */
	return (cbcr_val & HAKIOS_K57_CBCR_ENABLE) != 0u;
}

static inline uint32_t HAKIOS_K57_IO_NOFP
hakios_k57_disp_cbcr_disable(uint32_t cbcr_val)
{
	return cbcr_val & ~HAKIOS_K57_CBCR_ENABLE;
}

static inline uint32_t HAKIOS_K57_IO_NOFP
hakios_k57_disp_cbcr_enable(uint32_t cbcr_val)
{
	return cbcr_val | HAKIOS_K57_CBCR_ENABLE;
}

static inline uint32_t HAKIOS_K57_IO_NOFP
hakios_k57_dsi_lane_ctrl_sleep(uint32_t lane_ctrl)
{
	return lane_ctrl & ~HAKIOS_K57_DSI_CLKLN_HS_FORCE;
}

static inline uint32_t HAKIOS_K57_IO_NOFP
hakios_k57_dsi_clk_ctrl_sleep(uint32_t clk_ctrl)
{
	/* Gate PCLK/DSICLK/BYTECLK/ESCCLK; strictly preserve AHBS/AHBM bits 0..1 */
	return clk_ctrl & ~HAKIOS_K57_DSI_CLK_FUNC_MASK;
}

enum hakios_k57_panel_state {
	HAKIOS_K57_PANEL_AWAKE        = 0,
	HAKIOS_K57_PANEL_DARK_PENDING = 1,
	HAKIOS_K57_PANEL_SLEEPING     = 2,
	HAKIOS_K57_PANEL_WAKING       = 3,
};

typedef struct hakios_k57_panel_sm {
	uint32_t state;
	uint32_t gen;
	uint32_t saved_auto_refresh;
	uint8_t  slpin_active;
	uint8_t  need_rate_restore;
	uint8_t  pad[2];
	uint64_t sleep_entries;
	uint64_t sleep_aborts;
	uint64_t wake_ok;
	uint64_t wake_err;
} hakios_k57_panel_sm_t;

static inline void HAKIOS_K57_IO_NOFP
hakios_k57_panel_sm_init(hakios_k57_panel_sm_t *sm)
{
	sm->state = HAKIOS_K57_PANEL_AWAKE;
	sm->gen = 0u;
	sm->saved_auto_refresh = HAKIOS_K57_INTF_AUTO_REFRESH_DFLT;
	sm->slpin_active = 0u;
	sm->need_rate_restore = 0u;
	sm->pad[0] = 0u;
	sm->pad[1] = 0u;
	sm->sleep_entries = 0ull;
	sm->sleep_aborts = 0ull;
	sm->wake_ok = 0ull;
	sm->wake_err = 0ull;
}

static inline uint32_t HAKIOS_K57_IO_NOFP
hakios_k57_panel_clamp_mode(uint32_t raw_mode)
{
	return (raw_mode > HAKIOS_K57_PANEL_SLEEP_SLPIN) ? HAKIOS_K57_PANEL_SLEEP_DISPOFF : raw_mode;
}

/*
 * Called under fuxiPanelLock when panel_dark transitions 0 -> 1.
 * Returns true if caller should arm the 1500ms delayed sleep callback with *out_gen.
 */
static inline bool HAKIOS_K57_IO_NOFP
hakios_k57_panel_on_dark_enter(hakios_k57_panel_sm_t *sm, uint32_t mode, uint32_t *out_gen)
{
	if (mode == HAKIOS_K57_PANEL_SLEEP_OFF) {
		if (out_gen) {
			*out_gen = sm->gen;
		}
		return false;
	}
	if (sm->state == HAKIOS_K57_PANEL_SLEEPING) {
		if (out_gen) {
			*out_gen = sm->gen;
		}
		return false;
	}
	sm->gen++;
	sm->state = HAKIOS_K57_PANEL_DARK_PENDING;
	if (out_gen) {
		*out_gen = sm->gen;
	}
	return true;
}

/*
 * Validated under fuxiPanelLock when the 1500ms debounce timer fires.
 * Rejects stale timers after rapid power-button double-press or shutdown.
 */
static inline bool HAKIOS_K57_IO_NOFP
hakios_k57_panel_can_enter_sleep(hakios_k57_panel_sm_t *sm, uint32_t mode,
    bool is_dark, bool stopping, bool panel120_active, uint32_t expected_gen)
{
	if (mode == HAKIOS_K57_PANEL_SLEEP_OFF || !is_dark || stopping || !panel120_active) {
		sm->sleep_aborts++;
		if (sm->state == HAKIOS_K57_PANEL_DARK_PENDING) {
			sm->state = HAKIOS_K57_PANEL_AWAKE;
		}
		return false;
	}
	if (sm->state != HAKIOS_K57_PANEL_DARK_PENDING || sm->gen != expected_gen) {
		sm->sleep_aborts++;
		return false;
	}
	return true;
}

static inline void HAKIOS_K57_IO_NOFP
hakios_k57_panel_mark_sleeping(hakios_k57_panel_sm_t *sm, uint32_t saved_auto_refresh, bool slpin_sent)
{
	sm->saved_auto_refresh = (saved_auto_refresh & HAKIOS_K57_INTF_AUTO_REFRESH_EN)
	    ? saved_auto_refresh : HAKIOS_K57_INTF_AUTO_REFRESH_DFLT;
	sm->slpin_active = slpin_sent ? 1u : 0u;
	sm->need_rate_restore = slpin_sent ? 1u : 0u;
	sm->state = HAKIOS_K57_PANEL_SLEEPING;
	sm->sleep_entries++;
}

/*
 * Called under fuxiPanelLock on any wake event (power button, brightness>min,
 * kFBMethodRequestPowerChange(1), or hakios_fuxi_panel_restore).
 * Always increments gen to invalidate any queued debounce timer.
 * Returns true strictly when hardware is asleep and must be woken now.
 */
static inline bool HAKIOS_K57_IO_NOFP
hakios_k57_panel_begin_wake(hakios_k57_panel_sm_t *sm, uint32_t *out_saved_auto, bool *out_slpin)
{
	sm->gen++;
	if (sm->state == HAKIOS_K57_PANEL_SLEEPING) {
		sm->state = HAKIOS_K57_PANEL_WAKING;
		if (out_saved_auto) {
			*out_saved_auto = (sm->saved_auto_refresh & HAKIOS_K57_INTF_AUTO_REFRESH_EN)
			    ? sm->saved_auto_refresh : HAKIOS_K57_INTF_AUTO_REFRESH_DFLT;
		}
		if (out_slpin) {
			*out_slpin = (sm->slpin_active != 0u);
		}
		return true;
	}
	if (sm->state == HAKIOS_K57_PANEL_DARK_PENDING) {
		sm->state = HAKIOS_K57_PANEL_AWAKE;
		sm->sleep_aborts++;
	}
	if (out_saved_auto) {
		*out_saved_auto = HAKIOS_K57_INTF_AUTO_REFRESH_DFLT;
	}
	if (out_slpin) {
		*out_slpin = false;
	}
	return false;
}

static inline void HAKIOS_K57_IO_NOFP
hakios_k57_panel_finish_wake(hakios_k57_panel_sm_t *sm, bool ok)
{
	sm->state = HAKIOS_K57_PANEL_AWAKE;
	sm->slpin_active = 0u;
	sm->need_rate_restore = 0u;
	if (ok) {
		sm->wake_ok++;
	} else {
		sm->wake_err++;
	}
}

/*
 * While hardware is asleep, suppress redundant min-brightness writes so dark
 * dimming callbacks do not needlessly wake DSI0; any brightness > min wakes first.
 */
static inline bool HAKIOS_K57_IO_NOFP
hakios_k57_panel_should_defer_bl(const hakios_k57_panel_sm_t *sm, uint32_t want_level, uint32_t min_level)
{
	return (sm->state == HAKIOS_K57_PANEL_SLEEPING) && (want_level <= min_level);
}

/*
 * True ONLY when DCS 0x10 (Sleep In) has completed and wake has not begun:
 * gates K57B RPMh mmcx.lvl LOW_SVS step-down safely behind full panel sleep.
 */
static inline bool HAKIOS_K57_IO_NOFP
hakios_k57_panel_is_slpin_sleeping(const hakios_k57_panel_sm_t *sm)
{
	return (sm->state == HAKIOS_K57_PANEL_SLEEPING) && (sm->slpin_active != 0u);
}

/*
 * Lit-screen CMD-mode adaptive AutoRefresh gating (ProMotion idle hold):
 * Pauses ONLY kIntfAutoRefresh bit 31 while screen is lit & static >= 300ms
 * (keeps kIntfTearEnable, backlight, DISPCC, and DSI0 PHY untouched for <5us resume).
 */
static inline bool HAKIOS_K57_IO_NOFP
hakios_k57_lit_auto_can_pause(uint32_t wb1_en, uint32_t gate_en, bool is_dark,
    bool hw_sleeping, bool stopping, bool panel120_active, bool already_paused,
    bool flush_busy, bool has_pending_frame, bool gen_match, bool touch_match)
{
	return (wb1_en != 0u) && (gate_en != 0u) && !is_dark && !hw_sleeping &&
	       !stopping && panel120_active && !already_paused &&
	       !flush_busy && !has_pending_frame && gen_match && touch_match;
}

static inline uint32_t HAKIOS_K57_IO_NOFP
hakios_k57_lit_auto_pause_val(uint32_t orig_auto)
{
	return orig_auto & ~HAKIOS_K57_INTF_AUTO_REFRESH_EN;
}

static inline uint32_t HAKIOS_K57_IO_NOFP
hakios_k57_lit_auto_resume_val(uint32_t saved_auto)
{
	return (saved_auto & HAKIOS_K57_INTF_AUTO_REFRESH_EN)
	    ? saved_auto : HAKIOS_K57_INTF_AUTO_REFRESH_DFLT;
}

/* Pure-integer mirror of ath12k_r954 dynamic WMI STA Power Save policy */
static inline void HAKIOS_K57_IO_NOFP
hakios_k57_ath12k_ps_eval(uint32_t ps_en, bool is_dark, uint32_t delta_pkts,
    bool cur_ps, int cur_timeout_ms, uint32_t cur_quiet_ticks,
    bool *out_ps, int *out_timeout_ms, uint32_t *out_quiet_ticks)
{
	bool want_ps = cur_ps;
	int want_to = cur_timeout_ms;
	uint32_t quiet = cur_quiet_ticks;

	if (ps_en == 0u) {
		quiet = 0u;
		want_ps = false;
		want_to = 0;
	} else if (delta_pkts >= 12u) {
		quiet = 0u;
		want_ps = false;
		want_to = 0;
	} else if (delta_pkts >= 3u) {
		quiet = 0u;
		if (want_ps) {
			want_to = is_dark ? 50 : 200;
		}
	} else {
		if (quiet < 100u) {
			quiet++;
		}
		if (is_dark && quiet >= 1u) {
			want_ps = true;
			want_to = 50;
		} else if (!is_dark && quiet >= 2u) {
			want_ps = true;
			want_to = 200;
		}
	}
	*out_ps = want_ps;
	*out_timeout_ms = want_to;
	*out_quiet_ticks = quiet;
}

/* ======================================================================== *
 * 2. FTM5 Touch Dark-Screen Sleep State Machine                            *
 * ======================================================================== */

#define HAKIOS_K57_TOUCH_DARK_DEBOUNCE_MS   1500u
#define HAKIOS_K57_TOUCH_SLEEP_POLL_US      2000000u

enum hakios_k57_touch_action {
	HAKIOS_K57_TOUCH_ACT_NONE        = 0,
	HAKIOS_K57_TOUCH_ACT_ENTER_SLEEP = 1,
	HAKIOS_K57_TOUCH_ACT_EXIT_SLEEP  = 2,
};

typedef struct hakios_k57_touch_sm {
	uint8_t  sleeping;
	uint8_t  dark_armed;
	uint8_t  pad[6];
	uint64_t dark_since_ms;
	uint64_t sleep_entries;
	uint64_t wake_count;
} hakios_k57_touch_sm_t;

static inline void HAKIOS_K57_IO_NOFP
hakios_k57_touch_sm_init(hakios_k57_touch_sm_t *sm)
{
	sm->sleeping = 0u;
	sm->dark_armed = 0u;
	for (unsigned i = 0; i < 6u; i++) {
		sm->pad[i] = 0u;
	}
	sm->dark_since_ms = 0ull;
	sm->sleep_entries = 0ull;
	sm->wake_count = 0ull;
}

static inline uint32_t HAKIOS_K57_IO_NOFP
hakios_k57_touch_step(hakios_k57_touch_sm_t *sm, uint32_t enabled, bool is_dark,
    uint16_t contacts_down, uint64_t now_ms)
{
	if (enabled == 0u || !is_dark) {
		sm->dark_armed = 0u;
		sm->dark_since_ms = 0ull;
		if (sm->sleeping != 0u) {
			sm->sleeping = 0u;
			sm->wake_count++;
			return HAKIOS_K57_TOUCH_ACT_EXIT_SLEEP;
		}
		return HAKIOS_K57_TOUCH_ACT_NONE;
	}
	if (sm->sleeping != 0u) {
		return HAKIOS_K57_TOUCH_ACT_NONE;
	}
	if (contacts_down != 0u) {
		sm->dark_armed = 0u;
		sm->dark_since_ms = 0ull;
		return HAKIOS_K57_TOUCH_ACT_NONE;
	}
	if (sm->dark_armed == 0u) {
		sm->dark_armed = 1u;
		sm->dark_since_ms = now_ms;
		return HAKIOS_K57_TOUCH_ACT_NONE;
	}
	if (now_ms >= sm->dark_since_ms &&
	    (now_ms - sm->dark_since_ms) >= (uint64_t)HAKIOS_K57_TOUCH_DARK_DEBOUNCE_MS) {
		sm->sleeping = 1u;
		sm->sleep_entries++;
		return HAKIOS_K57_TOUCH_ACT_ENTER_SLEEP;
	}
	return HAKIOS_K57_TOUCH_ACT_NONE;
}

/* ======================================================================== *
 * 3. PCIe0 ASPM L1-Only + SN7 Dark Standby Floor                           *
 * ======================================================================== */

#define HAKIOS_K57_PCIE_DARK_DEBOUNCE_MS    2000u
#define HAKIOS_K57_PCIE_SN7_ACTIVE_KBPS     2000000u
#define HAKIOS_K57_PCIE_SN7_DARK_KBPS       1000u   /* 1 MB/s non-zero minimum active eco floor */
#define HAKIOS_K57_PCIE_LNKCAP_ASPM_L1      (1u << 11)
#define HAKIOS_K57_PCIE_LNKCAP_CLKPM        (1u << 18) /* Clock Power Management capability */
#define HAKIOS_K57_PCIE_LNKCTL_ASPM_MASK    0x3u
#define HAKIOS_K57_PCIE_LNKCTL_ASPM_L1      0x2u /* Strictly L1 ONLY, NEVER L0s (bit 0) */
#define HAKIOS_K57_PCIE_LNKCTL_CLKPM        (1u << 8) /* Enable Clock Power Management (CLKREQ#) */

enum hakios_k57_pcie_action {
	HAKIOS_K57_PCIE_ACT_NONE       = 0,
	HAKIOS_K57_PCIE_ACT_ENTER_DARK = 1,
	HAKIOS_K57_PCIE_ACT_EXIT_DARK  = 2,
};

typedef struct hakios_k57_pcie_sm {
	uint8_t  dark_active;
	uint8_t  aspm_l1_on;
	uint8_t  clkpm_on;
	uint8_t  sn7_relaxed;
	uint8_t  aspm_fault;
	uint8_t  dark_armed;
	uint8_t  pad[2];
	uint64_t dark_since_ms;
	uint64_t entries;
	uint64_t exits;
} hakios_k57_pcie_sm_t;

static inline void HAKIOS_K57_IO_NOFP
hakios_k57_pcie_sm_init(hakios_k57_pcie_sm_t *sm)
{
	sm->dark_active = 0u;
	sm->aspm_l1_on = 0u;
	sm->clkpm_on = 0u;
	sm->sn7_relaxed = 0u;
	sm->aspm_fault = 0u;
	sm->dark_armed = 0u;
	sm->pad[0] = sm->pad[1] = 0u;
	sm->dark_since_ms = 0ull;
	sm->entries = 0ull;
	sm->exits = 0ull;
}

static inline bool HAKIOS_K57_IO_NOFP
hakios_k57_pcie_can_enable_l1(uint32_t rc_lnkcap, uint32_t ep_lnkcap)
{
	return ((rc_lnkcap & HAKIOS_K57_PCIE_LNKCAP_ASPM_L1) != 0u) &&
	       ((ep_lnkcap & HAKIOS_K57_PCIE_LNKCAP_ASPM_L1) != 0u);
}

static inline bool HAKIOS_K57_IO_NOFP
hakios_k57_pcie_can_enable_clkpm(uint32_t ep_lnkcap)
{
	return (ep_lnkcap & HAKIOS_K57_PCIE_LNKCAP_CLKPM) != 0u;
}

static inline uint32_t HAKIOS_K57_IO_NOFP
hakios_k57_pcie_lnkctl_enable_l1(uint32_t lnkctl)
{
	return (lnkctl & ~HAKIOS_K57_PCIE_LNKCTL_ASPM_MASK) | HAKIOS_K57_PCIE_LNKCTL_ASPM_L1;
}

static inline uint32_t HAKIOS_K57_IO_NOFP
hakios_k57_pcie_lnkctl_enable_l1_clkpm(uint32_t lnkctl, bool with_clkpm)
{
	uint32_t out = hakios_k57_pcie_lnkctl_enable_l1(lnkctl);
	return with_clkpm ? (out | HAKIOS_K57_PCIE_LNKCTL_CLKPM) : out;
}

static inline uint32_t HAKIOS_K57_IO_NOFP
hakios_k57_pcie_lnkctl_disable_aspm(uint32_t lnkctl)
{
	return (lnkctl & ~HAKIOS_K57_PCIE_LNKCTL_ASPM_MASK);
}

static inline uint32_t HAKIOS_K57_IO_NOFP
hakios_k57_pcie_lnkctl_disable_aspm_clkpm(uint32_t lnkctl, bool clear_clkpm)
{
	uint32_t out = hakios_k57_pcie_lnkctl_disable_aspm(lnkctl);
	return clear_clkpm ? (out & ~HAKIOS_K57_PCIE_LNKCTL_CLKPM) : out;
}

static inline uint32_t HAKIOS_K57_IO_NOFP
hakios_k57_pcie_step(hakios_k57_pcie_sm_t *sm, uint32_t aspm_en, uint32_t sn7_en,
    bool wifi_ready, bool is_dark, uint64_t now_ms)
{
	const bool any_en = (aspm_en != 0u || sn7_en != 0u);
	if (!any_en || !wifi_ready || !is_dark) {
		sm->dark_armed = 0u;
		sm->dark_since_ms = 0ull;
		if (sm->dark_active != 0u) {
			sm->dark_active = 0u;
			sm->exits++;
			return HAKIOS_K57_PCIE_ACT_EXIT_DARK;
		}
		return HAKIOS_K57_PCIE_ACT_NONE;
	}
	if (sm->dark_active != 0u) {
		return HAKIOS_K57_PCIE_ACT_NONE;
	}
	if (sm->dark_armed == 0u) {
		sm->dark_armed = 1u;
		sm->dark_since_ms = now_ms;
		return HAKIOS_K57_PCIE_ACT_NONE;
	}
	if (now_ms >= sm->dark_since_ms &&
	    (now_ms - sm->dark_since_ms) >= (uint64_t)HAKIOS_K57_PCIE_DARK_DEBOUNCE_MS) {
		sm->dark_active = 1u;
		sm->entries++;
		return HAKIOS_K57_PCIE_ACT_ENTER_DARK;
	}
	return HAKIOS_K57_PCIE_ACT_NONE;
}

/* ======================================================================== *
 * 4. Wi-Fi / Audio / BT / Camera Standby Helpers                           *
 * ======================================================================== */

#define HAKIOS_K57_CAM_NOM_LEVEL            256u  /* RPMH_REGULATOR_LEVEL_NOM */
#define HAKIOS_K57_CAM_TURBO_LEVEL          65535u
#define HAKIOS_K57_BT_DARK_IDLE_MS          5000u

static inline uint32_t HAKIOS_K57_IO_NOFP
hakios_k57_wifi_irq_wait_us(uint32_t wifi_ps_en, bool dark_poll_en, bool is_dark)
{
	if (!is_dark || !dark_poll_en) {
		return 200000u;
	}
	return (wifi_ps_en != 0u) ? 2000000u : 500000u;
}

static inline uint32_t HAKIOS_K57_IO_NOFP
hakios_k57_audio_idle_wait_ms(uint32_t audio_sleep_en, bool is_dark,
    bool stream_active, bool mic_active, uint64_t buffered, bool held_partial)
{
	if (held_partial) {
		return 2u;
	}
	if (stream_active || mic_active || buffered > 0ull) {
		return 5u;
	}
	if (audio_sleep_en != 0u && is_dark) {
		return 2000u;
	}
	return 200u;
}

static inline bool HAKIOS_K57_IO_NOFP
hakios_k57_audio_should_mic_power_down(uint32_t audio_sleep_en, bool hw_ready,
    bool voice_active, bool voice_want)
{
	return (audio_sleep_en != 0u) && hw_ready && !voice_active && !voice_want;
}

static inline bool HAKIOS_K57_IO_NOFP
hakios_k57_audio_should_touch_mic_mmio(bool hw_ready, bool prm_voted)
{
	/* Never read/write LPASS TX/VA/SWR MMIO after Q6PRM LPASS+DCODEC power collapse! */
	return hw_ready && prm_voted;
}

static inline uint32_t HAKIOS_K57_IO_NOFP
hakios_k57_bt_read_poll_ms(uint32_t bt_dark_en, bool is_dark, uint64_t idle_ms)
{
	if (bt_dark_en != 0u && is_dark && idle_ms >= (uint64_t)HAKIOS_K57_BT_DARK_IDLE_MS) {
		return 200u;
	}
	return 20u;
}

static inline uint32_t HAKIOS_K57_IO_NOFP
hakios_k57_cam_idle_rail_level(uint32_t cam_relax_en)
{
	return (cam_relax_en != 0u) ? HAKIOS_K57_CAM_NOM_LEVEL : HAKIOS_K57_CAM_TURBO_LEVEL;
}

#ifdef __cplusplus
}
#endif

#endif /* HAKIOS_R954_K57_IO_DISPLAY_H */

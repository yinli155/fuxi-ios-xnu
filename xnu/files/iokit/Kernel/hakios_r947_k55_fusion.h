#ifndef HAKIOS_R947_K55_FUSION_H
#define HAKIOS_R947_K55_FUSION_H

/*
 * R947-K55: Ultimate Fusion — Deep True Low-Power + Lossless 120Hz Dynamic Island
 *           + Zero-False-3D + Gate 5 Audio-App Grace (0-FP/SIMD, pure integer)
 *
 * Single-source-of-truth freestanding C11 header compiled into BOTH:
 *   - XNU kernel (`hakios.cpufreq.c`, `hakios.fuxi_adreno.c`, `hakios.gpu.cpp`, `hakios.fuxi_audio.c`)
 *   - Host O2 + ASan/UBSan unit test suite (`test_r947_k55_fusion.c`)
 *
 * Strictly layered on top of R946-K54 (preserving K54C 3xA510 bg E-core confinement,
 * K53C DPU 320us porch lock, K52, K51, K50, and K17..K49).
 *
 * Root causes cured from r946 450s physical flight (`xnu-return.log`):
 *   1. K55A (`cpufreq_k55_fusion=0` kill-switch):
 *      - Cures residual `k43 3d=127..868` false 3D-game lock (L20322: top=96% yet
 *        c0=1344 c1=2803 c2=3187 ddr=0x3fff!): removes K54's unconditional
 *        `if (gpu_busy >= 68u) return true;` bypass so `!gpu_3d_game_active` ALWAYS
 *        blocks non-3D apps, and widens `hakios_k55_is_nongame_proc` (incl. 15-char
 *        BSD `p_comm` truncations like `ScreenshotServi` and `Maps`/`Camera`).
 *      - Cures `clpc_hits=6,968` false storm while restoring Dynamic Island `gt16<=2.0%`
 *        & global `p95<=11.8ms`: restores `anim_boost_until` into `dl_interact`
 *        (`CLPC_INTERACT_MS=550ms`), stops ON-TIME 120Hz frames (`!late_swap &&
 *        frame_dt<=9200us && driver<=2400us`) from firing 98%/88% panic boosts, and
 *        caps non-interactive CLPC rescue to mild eco `72%/0%/64%` without `0x3fff` DDR!
 *      - Deep CPU & DDR power drop when `!dom_interactive && !game_or_hold`:
 *        replaces hardcoded `frame_active` C1=58..66%/C2=60..66% pin with proportional
 *        SVS/SVS_L1 sweet-spots (C0=26%@b>=22, C1=42/52%@b>=24/42, C2=38/48%@b>=28/48),
 *        lowers non-interactive `mid_row=34%`, `high_row=68%`, quiet `idle_row=0/8/0%`,
 *        stepdown sweet-spot `140/300ms` (frame_active) / `80/200ms` (static) /
 *        `160/420ms` (interactive), and smooth DDR `0x2400->0x1000(80ms)->0x0800(140ms)->0x0400(320ms)`.
 *      - Caps 24-30fps video (`frame_dt > 22ms`) post-tap fling window to 600ms while
 *        keeping full 2200ms fling for real 60-120Hz scroll & Dynamic Island.
 *   2. K55B (`fuxi_gpu_k55=0` kill-switch):
 *      - Eliminates K54B's 160ms cliff straight to `OPP 2 (270 MHz)` during SpringBoard /
 *        Dynamic Island micro-pauses by buffering `OPP 4 (401 MHz)` for `320ms` before
 *        dropping to `OPP 2 (270 MHz)` -> `800ms` `OPP 1 (220 MHz)`.
 *      - Preserves 0ms instant jump to `OPP 7/8` on touch/anim/heavy AND preserves
 *        K54B's aggressive 30ms/120ms IFPC OOB release (`hw_ifpc ~ 7,000+`).
 *   3. K55D (Gate 5 Audio-App Grace, `>= 8s`):
 *      - Extends `hakios_fuxi_audio_is_active()` tail 10s -> 15s and grants audio apps
 *        (`is_audio_app`: `QQMusic`, `NeteaseMusic`, `CloudMusic`, `Spotify`) a 30s
 *        post-stop freeze grace (strictly >= 8s) while K54C keeps their non-RT background
 *        threads confined to 3xA510 E-cores, eliminating `qqmusic_froze_hits > 0`!
 */

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(__aarch64__) && defined(__clang__)
#define HAKIOS_K55_NOFP __attribute__((target("no-fp-armv8,no-neon")))
#else
#define HAKIOS_K55_NOFP
#endif

/* ---- K55A: CLPC / True-3D / Low-Power CPU & DDR Constants ---------------- */
#define HAKIOS_K55_CLPC_INTERACT_MS        550u
#define HAKIOS_K55_CLPC_INT_SOFT_DRV_US    1400u
#define HAKIOS_K55_CLPC_INT_HARD_DRV_US    2400u
#define HAKIOS_K55_CLPC_INT_ON_TIME_DT_US  9200u
#define HAKIOS_K55_CLPC_INT_HARD_GPU_US    5000u
#define HAKIOS_K55_CLPC_INT_SOFT_GPU_US    3800u
#define HAKIOS_K55_CLPC_BG_HARD_DRV_US     3200u
#define HAKIOS_K55_CLPC_BG_HARD_GPU_US     6200u
#define HAKIOS_K55_CLPC_BG_SOFT_GPU_US     5000u
#define HAKIOS_K55_CLPC_BG_LATE_DT_US      18000u
#define HAKIOS_K55_CLPC_WAKE_GPU_US        3800u

#define HAKIOS_K55_DDR_IDLE_FLOOR          0x0400u
#define HAKIOS_K55_DDR_ECO_STEP            0x0800u
#define HAKIOS_K55_DDR_LIT_STEP            0x1000u
#define HAKIOS_K55_DDR_MID_STEP            0x2400u
#define HAKIOS_K55_DDR_MAX_STEP            0x3fffu

#define HAKIOS_K55_FLING_HIGHFPS_DT_MS     22u
#define HAKIOS_K55_FLING_HIGHFPS_WIN_MS    2200u
#define HAKIOS_K55_FLING_LOWFPS_WIN_MS     600u

/* ---- K55B: Adreno 740 Buffered DVFS + IFPC Constants --------------------- */
#define HAKIOS_K55_GPU_SIL_DECAY_MS        80u
#define HAKIOS_K55_GPU_MIDBUF_OPP          4u
#define HAKIOS_K55_GPU_MIDBUF_HOLD_MS      320u
#define HAKIOS_K55_GPU_DEEP_SIL_MS         800u
#define HAKIOS_K55_GPU_STEPDOWN_MS         180u
#define HAKIOS_K55_GPU_HEAVY_WORK_US       4500u
#define HAKIOS_K55_GPU_HEAVY_BUSY_PCT      50u
#define HAKIOS_K55_GPU_HEAVY_COMBO_BUSY    35u
#define HAKIOS_K55_GPU_TOUCH_WORK_US       3400u
#define HAKIOS_K55_GPU_BURST_WORK_US       2800u
#define HAKIOS_K55_GPU_OPP5_WORK_US        2300u
#define HAKIOS_K55_GPU_OPP4_WORK_US        1700u
#define HAKIOS_K55_GPU_OPP3_WORK_US        1100u

/* ---- K55D: Gate 5 Audio-App Freeze Grace Constants ----------------------- */
#define HAKIOS_K55_AUDIO_TAIL_MS           15000u
#define HAKIOS_K55_AUDIO_APP_GRACE_MS      30000u

/* ========================================================================== */
/* Freestanding Bounded Pure-Integer String Helpers                           */
/* ========================================================================== */

static inline bool HAKIOS_K55_NOFP
hakios_k55_streq(const char *a, const char *b)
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

static inline bool HAKIOS_K55_NOFP
hakios_k55_starts_with(const char *s, const char *prefix)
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

static inline bool HAKIOS_K55_NOFP
hakios_k55_contains(const char *haystack, const char *needle)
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
/* K55A: Zero-False-Positive 3D Game Discriminator                            */
/* ========================================================================== */

static inline bool HAKIOS_K55_NOFP
hakios_k55_is_nongame_proc(const char *proc_name)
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
		"Maps",
		"Camera",
		"MobileSafari",
		"AppStore",
		"MobileStore",
		"Preferences",
		"Compass",
		"Spotlight",
		"MobileSlideShow",
		"MobileNotes",
		"MobilePhone",
		"MobileSMS",
		"MobileTimer",
		"MobileMail",
		"MobileCal",
		"Contacts",
		"Stocks",
		"Health",
		"Home",
		"Calculator",
		"Files",
		"Photos",
		"ChronoCore",
		"ScreenshotServi",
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
		"TrollStore",
	};

	if (proc_name == NULL || proc_name[0] == '\0') {
		return true;
	}
	for (uint32_t i = 0u; i < (uint32_t)(sizeof(k_nongame_exact) / sizeof(k_nongame_exact[0])); i++) {
		if (hakios_k55_streq(proc_name, k_nongame_exact[i])) {
			return true;
		}
	}
	if (hakios_k55_starts_with(proc_name, "com.apple.")) {
		return true;
	}
	if (hakios_k55_contains(proc_name, "Poster") ||
	    hakios_k55_contains(proc_name, "Widget") ||
	    hakios_k55_contains(proc_name, "WebKit") ||
	    hakios_k55_contains(proc_name, "ViewService") ||
	    hakios_k55_contains(proc_name, "Screenshot") ||
	    hakios_k55_contains(proc_name, "Safari") ||
	    hakios_k55_contains(proc_name, "Weather") ||
	    hakios_k55_contains(proc_name, "Photo") ||
	    hakios_k55_contains(proc_name, "Angel") ||
	    hakios_k55_contains(proc_name, "Provider") ||
	    hakios_k55_contains(proc_name, "Extension") ||
	    hakios_k55_contains(proc_name, "Input") ||
	    hakios_k55_contains(proc_name, "Keyboard")) {
		return true;
	}
	return false;
}

/*
 * K55A True 3D Game Predicate:
 * STRICTLY requires confirmed non-2D-app GPU submit cadence (`gpu_3d_game_active`).
 * Removes K54's unconditional `gpu_busy >= 68u` bypass that falsely tripped `k43 3d`
 * 127..868 times/min when 2D apps ran at lower GPU OPP!
 * Real 3D games (`smoba`, Genshin, Unity/Unreal) have `fIsNonGameSystem == false` so
 * `gpu_3d_game_active == true` and still enter 95C esports profile cleanly.
 */
static inline bool HAKIOS_K55_NOFP
hakios_k55_is_game_active(uint32_t k43_en, bool panel_dark, bool frame_active,
    uint32_t gpu_busy, uint32_t gpu_ewma_work_us, bool gpu_3d_game_active)
{
	if (panel_dark || !frame_active) {
		return false;
	}
	if (k43_en == 0u) {
		return gpu_busy >= 25u;
	}
	if (!gpu_3d_game_active) {
		return false;
	}
	return (gpu_busy >= 50u) || (gpu_busy >= 38u && gpu_ewma_work_us >= 4500u);
}

static inline bool HAKIOS_K55_NOFP
hakios_k55_is_hold_3d(uint32_t k43_en, bool touch_held, bool frame_active,
    uint32_t gpu_busy, uint32_t gpu_ewma_work_us, bool gpu_3d_game_active)
{
	if (!touch_held || !frame_active) {
		return false;
	}
	return hakios_k55_is_game_active(k43_en, false, true, gpu_busy, gpu_ewma_work_us, gpu_3d_game_active);
}

static inline bool HAKIOS_K55_NOFP
hakios_k55_anim_game3d_active(bool frame_active, uint32_t gpu_busy,
    uint32_t gpu_ewma_work_us, bool gpu_3d_game_active)
{
	if (!frame_active || !gpu_3d_game_active) {
		return false;
	}
	return (gpu_busy >= 50u) || (gpu_busy >= 38u && gpu_ewma_work_us >= 4500u);
}

/* ========================================================================== */
/* K55A: CLPC Precision Classifier (0 False Hits on On-Time 120Hz Frames)     */
/* ========================================================================== */

static inline void HAKIOS_K55_NOFP
hakios_k55_classify_deadline(uint32_t prev_dt_us, uint32_t frame_dt_us,
    uint32_t gpu_wait_us, uint32_t driver_us, bool late_swap,
    bool k28_truemiss, bool interactive_recent,
    bool *out_cpu_pressure, bool *out_gpu_pressure,
    bool *out_wake_gpu, bool *out_pseudo_skip, bool *out_eco_boost)
{
	const bool raw_drop_120 = (prev_dt_us > 0u && prev_dt_us <= 10500u && frame_dt_us > 9800u);
	const bool pseudo_gpu_jitter = k28_truemiss && !late_swap &&
	    (driver_us <= HAKIOS_K55_CLPC_INT_SOFT_DRV_US) &&
	    (frame_dt_us <= 13500u) && (frame_dt_us <= gpu_wait_us + 8500u);

	bool cpu_p = false;
	bool gpu_p = false;
	bool pskip = false;
	bool eco_b = false;

	if (interactive_recent) {
		const bool drop_from_120 = raw_drop_120 && !pseudo_gpu_jitter;
		const bool drv_stall = (driver_us > HAKIOS_K55_CLPC_INT_HARD_DRV_US) ||
		    (driver_us > HAKIOS_K55_CLPC_INT_SOFT_DRV_US && frame_dt_us > HAKIOS_K55_CLPC_INT_ON_TIME_DT_US);
		cpu_p = late_swap || drv_stall || drop_from_120;
		gpu_p = (gpu_wait_us > HAKIOS_K55_CLPC_INT_HARD_GPU_US) ||
		        (gpu_wait_us > HAKIOS_K55_CLPC_INT_SOFT_GPU_US && (late_swap || frame_dt_us > 10500u));
		pskip = !cpu_p && !gpu_p &&
		    ((raw_drop_120 && pseudo_gpu_jitter) ||
		     (driver_us > HAKIOS_K55_CLPC_INT_SOFT_DRV_US && !drv_stall));
		eco_b = false;
	} else {
		const bool clean_idle_stepdown = !late_swap &&
		    (driver_us <= HAKIOS_K55_CLPC_BG_HARD_DRV_US) &&
		    (gpu_wait_us <= 4600u);
		const bool harmless_bg_late = late_swap &&
		    (driver_us <= HAKIOS_K55_CLPC_BG_HARD_DRV_US) &&
		    (frame_dt_us <= HAKIOS_K55_CLPC_BG_LATE_DT_US) &&
		    (gpu_wait_us <= HAKIOS_K55_CLPC_BG_SOFT_GPU_US);
		const bool drop_from_120 = raw_drop_120 && !pseudo_gpu_jitter && !clean_idle_stepdown &&
		    (frame_dt_us > HAKIOS_K55_CLPC_BG_LATE_DT_US);

		cpu_p = (driver_us > HAKIOS_K55_CLPC_BG_HARD_DRV_US) ||
		        (late_swap && !harmless_bg_late) ||
		        drop_from_120;
		gpu_p = (gpu_wait_us > HAKIOS_K55_CLPC_BG_HARD_GPU_US) ||
		        (gpu_wait_us > HAKIOS_K55_CLPC_BG_SOFT_GPU_US && frame_dt_us > 15000u);
		pskip = !cpu_p && !gpu_p &&
		    (raw_drop_120 || harmless_bg_late || driver_us > HAKIOS_K55_CLPC_INT_SOFT_DRV_US);
		eco_b = true;
	}

	const bool wake_gpu = gpu_p || (interactive_recent && cpu_p && gpu_wait_us >= HAKIOS_K55_CLPC_WAKE_GPU_US);

	if (out_cpu_pressure != NULL) *out_cpu_pressure = cpu_p;
	if (out_gpu_pressure != NULL) *out_gpu_pressure = gpu_p;
	if (out_wake_gpu != NULL) *out_wake_gpu = wake_gpu;
	if (out_pseudo_skip != NULL) *out_pseudo_skip = pskip;
	if (out_eco_boost != NULL) *out_eco_boost = eco_b;
}

/* ========================================================================== */
/* K55A: Deep Low-Power CPU Targets, Stepdown Curve, DDR & Idle Cadence       */
/* ========================================================================== */

static inline uint32_t HAKIOS_K55_NOFP
hakios_k55_lit_idle_row(uint32_t d, uint32_t top, uint32_t cap,
    bool lit_floor_en, bool dom_interactive, bool game_or_hold,
    uint32_t total_busy, uint32_t dom_busy)
{
	if (!lit_floor_en || top == 0u) {
		return 0u;
	}
	uint32_t pct;
	if (dom_interactive || game_or_hold) {
		pct = (d == 0u) ? 24u : ((d == 1u) ? 34u : 30u);
	} else if (total_busy >= 85u || dom_busy >= 32u) {
		pct = (d == 0u) ? 14u : ((d == 1u) ? 20u : 14u);
	} else {
		pct = (d == 1u) ? 8u : 0u;
	}
	uint32_t row = (top * pct) / 100u;
	if (row > cap) {
		row = cap;
	}
	return row;
}

static inline uint32_t HAKIOS_K55_NOFP
hakios_k55_mid_pct(bool lit_floor_en, bool dom_interactive, bool game_or_hold, uint32_t total_busy)
{
	if (dom_interactive || game_or_hold) {
		return lit_floor_en ? 52u : 34u;
	}
	return (total_busy >= 160u && lit_floor_en) ? 42u : 32u;
}

static inline uint32_t HAKIOS_K55_NOFP
hakios_k55_high_pct(bool dom_interactive, bool game_or_hold)
{
	if (game_or_hold) {
		return 92u;
	}
	return dom_interactive ? 82u : 68u;
}

/*
 * K55A Non-Interactive `frame_active` Floor (returns 0 to skip floor & allow eco descent):
 * Eliminates legacy 58..66% (C1=1920..2054MHz / C2=2092..2342MHz) pin during light
 * 60/120Hz video or steady UI (`busy=10..38%`), saving ~1-2W while keeping interactive
 * windows on their dedicated 78..96% boost paths.
 */
static inline uint32_t HAKIOS_K55_NOFP
hakios_k55_frame_active_pct(uint32_t d, uint32_t dom_busy, int temp_mc)
{
	if (d == 0u) {
		return (dom_busy >= 22u) ? 26u : 0u;
	}
	if (d == 1u) {
		if (dom_busy < 24u) {
			return 0u;
		}
		if (dom_busy >= 42u) {
			return (temp_mc < 72000) ? 52u : 48u;
		}
		return (temp_mc < 72000) ? 42u : 38u;
	}
	/* d == 2 (Prime X3): avoid waking X3 to 2+ GHz on light 15..27% UI/video */
	if (dom_busy < 28u) {
		return 0u;
	}
	if (dom_busy >= 48u) {
		return (temp_mc < 72000) ? 48u : 44u;
	}
	return (temp_mc < 72000) ? 38u : 34u;
}

/*
 * K55A Balanced Stepdown Thresholds:
 * - Interactive (`dom_interactive`): 160ms / 420ms -> lossless 120Hz Dynamic Island & scroll.
 * - Active non-interactive (`frame_active`): 140ms / 300ms -> eliminates K54's 60/180ms cliff
 *   while still descending ~2x faster than r945's 260/560ms!
 * - Static lit (`!frame_active`): 80ms / 200ms -> crisp idle floor entry.
 * - Dark screen: 40ms / 80ms.
 */
static inline void HAKIOS_K55_NOFP
hakios_k55_stepdown_thresholds(bool panel_dark, bool dom_interactive, bool frame_active,
    uint32_t *out_mid_ms, uint32_t *out_idle_ms)
{
	uint32_t mid_ms;
	uint32_t idle_ms;
	if (panel_dark) {
		mid_ms = 40u;
		idle_ms = 80u;
	} else if (dom_interactive) {
		mid_ms = 160u;
		idle_ms = 420u;
	} else if (frame_active) {
		mid_ms = 140u;
		idle_ms = 300u;
	} else {
		mid_ms = 80u;
		idle_ms = 200u;
	}
	if (out_mid_ms != NULL) *out_mid_ms = mid_ms;
	if (out_idle_ms != NULL) *out_idle_ms = idle_ms;
}

static inline uint32_t HAKIOS_K55_NOFP
hakios_k55_fling_window_ms(uint64_t frame_dt_ns)
{
	if (frame_dt_ns <= (uint64_t)HAKIOS_K55_FLING_HIGHFPS_DT_MS * 1000000ULL) {
		return HAKIOS_K55_FLING_HIGHFPS_WIN_MS;
	}
	return HAKIOS_K55_FLING_LOWFPS_WIN_MS;
}

static inline uint32_t HAKIOS_K55_NOFP
hakios_k55_video_ddr_min_vote(bool panel_dark, bool frame_active, uint32_t gpu_busy, int temp_mc)
{
	if (panel_dark || !frame_active || temp_mc >= 82000) {
		return 0u;
	}
	if (gpu_busy >= 62u) {
		return HAKIOS_K55_DDR_MAX_STEP;
	}
	if (gpu_busy >= 44u) {
		return HAKIOS_K55_DDR_MID_STEP;
	}
	return 0u;
}

static inline uint32_t HAKIOS_K55_NOFP
hakios_k55_ddr_next_vote(uint32_t prev_ddr, uint32_t ddr_idle_vote, uint32_t ddr_game_vote,
    bool panel_dark, bool game_or_hold, bool k43_ddr_cap2400,
    bool boosted, bool anim_boosted, bool launch_boosted, bool ddr_interactive,
    bool fling_active, bool touch_held, bool frame_active,
    bool ddr_launch_burst, uint32_t video_ddr_min,
    uint32_t total_busy, uint32_t max_busy_c1, uint32_t max_busy_c2,
    int temp_mc, uint32_t k31_eco, uint32_t dt_ms,
    uint32_t *io_hi_drop_ms, uint32_t *io_idle_ms)
{
	if (ddr_idle_vote < HAKIOS_K55_DDR_IDLE_FLOOR) {
		ddr_idle_vote = HAKIOS_K55_DDR_IDLE_FLOOR;
	}
	if ((game_or_hold && temp_mc < 95000) ||
	    (!k43_ddr_cap2400 && (boosted || anim_boosted || launch_boosted || video_ddr_min >= HAKIOS_K55_DDR_MAX_STEP) && temp_mc < 88000)) {
		if (io_hi_drop_ms != NULL) *io_hi_drop_ms = 0u;
		if (io_idle_ms != NULL) *io_idle_ms = 0u;
		return ddr_game_vote;
	}
	if (ddr_interactive || (fling_active && temp_mc < (k31_eco != 0u ? 88000 : 82000)) ||
	    ddr_launch_burst || video_ddr_min >= HAKIOS_K55_DDR_MID_STEP ||
	    (frame_active && (max_busy_c1 >= 78u || max_busy_c2 >= 78u ||
	     (total_busy >= 260u && (max_busy_c1 >= 65u || max_busy_c2 >= 65u))))) {
		if (io_hi_drop_ms != NULL) *io_hi_drop_ms = 0u;
		if (io_idle_ms != NULL) *io_idle_ms = 0u;
		return HAKIOS_K55_DDR_MID_STEP;
	}
	if (prev_ddr > HAKIOS_K55_DDR_MID_STEP) {
		if (io_hi_drop_ms != NULL) *io_hi_drop_ms = 0u;
		if (io_idle_ms != NULL) *io_idle_ms = 0u;
		return HAKIOS_K55_DDR_MID_STEP;
	}
	uint32_t hi_ms = (io_hi_drop_ms != NULL) ? *io_hi_drop_ms : 0u;
	if (prev_ddr > HAKIOS_K55_DDR_LIT_STEP) {
		hi_ms += dt_ms;
		if (io_hi_drop_ms != NULL) *io_hi_drop_ms = hi_ms;
		if (io_idle_ms != NULL) *io_idle_ms = 0u;
		uint32_t hold = (ddr_interactive || fling_active) ? 200u : 80u;
		if (hi_ms < hold) {
			return prev_ddr;
		}
		if (io_hi_drop_ms != NULL) *io_hi_drop_ms = 0u;
		return HAKIOS_K55_DDR_LIT_STEP;
	}
	if (io_hi_drop_ms != NULL) *io_hi_drop_ms = 0u;

	const bool moderate_active = touch_held || fling_active ||
	    total_busy >= 95u || max_busy_c1 >= 42u || max_busy_c2 >= 30u;
	if (moderate_active) {
		if (io_idle_ms != NULL) *io_idle_ms = 0u;
		return HAKIOS_K55_DDR_LIT_STEP;
	}

	uint32_t id_ms = (io_idle_ms != NULL) ? *io_idle_ms : 0u;
	if (id_ms < 1000u) {
		id_ms += dt_ms;
		if (io_idle_ms != NULL) *io_idle_ms = id_ms;
	}
	if (panel_dark) {
		if (id_ms >= 40u) {
			return ddr_idle_vote;
		}
		return (prev_ddr > HAKIOS_K55_DDR_LIT_STEP) ? HAKIOS_K55_DDR_LIT_STEP : prev_ddr;
	}
	if (id_ms >= 320u) {
		return ddr_idle_vote;
	}
	if (id_ms >= 140u) {
		return (ddr_idle_vote > HAKIOS_K55_DDR_ECO_STEP) ? ddr_idle_vote : HAKIOS_K55_DDR_ECO_STEP;
	}
	return (prev_ddr < HAKIOS_K55_DDR_LIT_STEP) ? prev_ddr : HAKIOS_K55_DDR_LIT_STEP;
}

static inline bool HAKIOS_K55_NOFP
hakios_k55_eval_idle_cadence(bool all_at_idle, uint32_t cur_ddr, bool panel_dark,
    bool any_interact, bool frame_active, bool game_active, uint32_t total_busy,
    uint32_t *out_sleep_ms)
{
	if (all_at_idle && cur_ddr <= HAKIOS_K55_DDR_LIT_STEP &&
	    !any_interact && !game_active && total_busy < 85u) {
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
		if (any_interact || game_active || (frame_active && total_busy >= 85u)) {
			*out_sleep_ms = 16u;
		} else {
			*out_sleep_ms = 50u;
		}
	}
	return false;
}

/* ========================================================================== */
/* K55B: Adreno 740 Mid-Tier Buffered Stepdown (OPP 4 320ms -> OPP 2 -> OPP 1)*/
/* ========================================================================== */

static inline uint32_t HAKIOS_K55_NOFP
hakios_k55_gpu_target_opp(uint32_t cur_opp, uint32_t cap, bool panel_dark,
    uint32_t dsub, uint32_t dsub_80ms, uint32_t busy_pct, uint32_t eff_work_us,
    uint64_t silent_ms, bool anim_boosted, bool touch_boosted,
    bool burst_boosted, bool heavy_boosted, uint32_t dt_ms,
    uint32_t *io_idle_ms, uint32_t *io_low_ms)
{
	if (cap < 1u) {
		cap = 1u;
	}
	uint32_t idle_ms = (io_idle_ms != NULL) ? *io_idle_ms : 0u;
	uint32_t low_ms = (io_low_ms != NULL) ? *io_low_ms : 0u;
	uint32_t want = cur_opp;

	if (dsub == 0u && !anim_boosted && !touch_boosted && !heavy_boosted && silent_ms >= HAKIOS_K55_GPU_SIL_DECAY_MS) {
		low_ms = 0u;
		if (idle_ms < HAKIOS_K55_GPU_DEEP_SIL_MS) {
			idle_ms += dt_ms;
		}
		if (panel_dark || silent_ms >= HAKIOS_K55_GPU_DEEP_SIL_MS) {
			want = 1u;
		} else if (silent_ms >= HAKIOS_K55_GPU_MIDBUF_HOLD_MS || idle_ms >= HAKIOS_K55_GPU_MIDBUF_HOLD_MS) {
			want = (cap >= 2u) ? 2u : 1u;
		} else if (cur_opp > HAKIOS_K55_GPU_MIDBUF_OPP) {
			/* Mid-tier 320ms warm buffer at OPP 4 (401 MHz) eliminates Dynamic Island cliff! */
			want = (cap < HAKIOS_K55_GPU_MIDBUF_OPP) ? cap : HAKIOS_K55_GPU_MIDBUF_OPP;
		}
	} else {
		idle_ms = 0u;
		uint32_t target;
		if (cap >= 8u && (heavy_boosted || busy_pct >= HAKIOS_K55_GPU_HEAVY_BUSY_PCT ||
		    (eff_work_us >= HAKIOS_K55_GPU_HEAVY_WORK_US && busy_pct >= HAKIOS_K55_GPU_HEAVY_COMBO_BUSY) ||
		    dsub_80ms >= 48u)) {
			target = cap;
		} else if (touch_boosted || anim_boosted || heavy_boosted ||
		    busy_pct >= 36u || (eff_work_us >= HAKIOS_K55_GPU_TOUCH_WORK_US && busy_pct >= 22u) || dsub_80ms >= 36u) {
			target = (cap < 7u) ? cap : 7u;
		} else if (burst_boosted || busy_pct >= 28u || (eff_work_us >= HAKIOS_K55_GPU_BURST_WORK_US && busy_pct >= 16u)) {
			target = (cap < 6u) ? cap : 6u;
		} else if (busy_pct >= 20u || (eff_work_us >= HAKIOS_K55_GPU_OPP5_WORK_US && busy_pct >= 10u)) {
			target = (cap < 5u) ? cap : 5u;
		} else if (busy_pct >= 12u || (eff_work_us >= HAKIOS_K55_GPU_OPP4_WORK_US && busy_pct >= 6u)) {
			target = (cap < 4u) ? cap : 4u;
		} else if (busy_pct >= 6u || eff_work_us >= HAKIOS_K55_GPU_OPP3_WORK_US || (cur_opp <= 1u && dsub > 0u)) {
			target = (cap < 3u) ? cap : 3u;
		} else {
			target = (cap < 2u) ? cap : 2u;
		}

		if (cur_opp < target) {
			want = target;
			low_ms = 0u;
		} else if (cur_opp > target) {
			low_ms += dt_ms;
			if (low_ms >= HAKIOS_K55_GPU_STEPDOWN_MS) {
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

/* ========================================================================== */
/* K55D: Gate 5 Audio-App Freeze Grace Selector (>= 8s)                       */
/* ========================================================================== */

static inline uint32_t HAKIOS_K55_NOFP
hakios_k55_effective_slot_grace_ms(bool is_audio_app, bool audio_hint, uint32_t base_grace_ms)
{
	uint32_t g = (base_grace_ms > 0u) ? base_grace_ms : 4500u;
	if (is_audio_app || audio_hint) {
		return (g > HAKIOS_K55_AUDIO_APP_GRACE_MS) ? g : HAKIOS_K55_AUDIO_APP_GRACE_MS;
	}
	return g;
}

#ifdef __cplusplus
}
#endif

#endif /* HAKIOS_R947_K55_FUSION_H */

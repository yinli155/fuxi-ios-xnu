/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * cthermes_bridge_policy.h — R957 CTHermes Status Bridge pure-C policy header.
 *
 * Shared single source of truth between `hakios-jb-pkgd.m` and Host O2 + ASan/UBSan tests.
 *
 * Exact wire protocol verified on device via #3131 read-only probe of CTHermes build 2.0.306:
 *   - Writer (`CTHermes.dylib` @0x3615c):
 *       freq=%.0f mode=%s deep=%d boost=%d video=%d chg=%d pw=%d cap=%d cr=%s cur=%d net=%d temp=%.1f cpu=%d
 *   - Reader (`CTHermesFaceDownLock.dylib` @0x20842):
 *       reads `/tmp/CTHermes/run/CTHermesStatus.txt` (and `/tmp/CTHermes/CTHermesStatus.txt`,
 *       `/var/tmp/CTHermes/run/CTHermesStatus.txt`).
 *   - Sign convention: Apple `AppleSmartBattery` `InstantAmperage` (negative = discharging,
 *     positive = charging). Raw Qualcomm ADSP `kern.hakios.battery_current_ma` is inverted
 *     (positive = discharging), so fallback negates it.
 *   - Dark-screen zero-wakeup rule:
 *       When confirmed dark (`sb_blanked != 0`), sleep indefinitely on condvar (0 wakeups/hr).
 *       When kernel `fb_dark == 1` before SpringBoard notify arrives, sleep 15s on condvar.
 *       When lit (`!dark`), update every 2s only if `/tmp/CTHermes` or `/var/tmp/CTHermes` exists.
 *   - Escape hatch: `HAKIOS_R957_NO_CTHERMES_BRIDGE=1` disables bridge completely.
 */
#ifndef HAKIOS_R957_CTHERMES_BRIDGE_POLICY_H
#define HAKIOS_R957_CTHERMES_BRIDGE_POLICY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define HAKIOS_R957_NO_CTHERMES_BRIDGE_ENV "HAKIOS_R957_NO_CTHERMES_BRIDGE"
#define CTH_LIT_POLL_MS                    2000u
#define CTH_DARK_FALLBACK_MS               15000u
#define CTH_NO_DIR_POLL_MS                 30000u
#define CTH_BOOST_FREQ_MHZ                 2400

typedef enum {
	CTH_WAIT_LIT_2S            = 0,
	CTH_WAIT_DARK_INDEFINITE   = 1,
	CTH_WAIT_DARK_FALLBACK_15S = 2,
	CTH_WAIT_NO_DIR_30S        = 3
} cth_wait_mode_t;

typedef struct {
	int freq_mhz;    /* big/prime cluster MHz (0..10000) */
	int cur_ma;      /* Apple signed mA: negative=discharging, positive=charging (-20000..20000) */
	int volt_mv;     /* battery voltage in mV (0..10000) */
	int soc_pct;     /* battery capacity % (0..100) */
	int temp_deci_c; /* battery temp in 0.1 deg C, e.g. 335 -> 33.5 (-400..1200) */
	int charging;    /* 1 if charging, 0 otherwise */
	int cpu_pct;     /* CPU utilization % (0..100) */
} cth_sample_t;

static inline bool
cth_bridge_should_enable(const char *no_env)
{
	if (no_env == NULL || no_env[0] == '\0') {
		return true;
	}
	if (strcmp(no_env, "0") == 0 || strcmp(no_env, "false") == 0 || strcmp(no_env, "no") == 0) {
		return true;
	}
	return false;
}

static inline int
cth_clamp_int(int v, int lo, int hi)
{
	if (v < lo) {
		return lo;
	}
	if (v > hi) {
		return hi;
	}
	return v;
}

static inline int
cth_pick_display_freq_mhz(int c0_mhz, int c1_mhz, int c2_mhz, int big_mhz)
{
	int best = big_mhz;
	if (c2_mhz > best) {
		best = c2_mhz;
	}
	if (c1_mhz > best) {
		best = c1_mhz;
	}
	if (best <= 0 && c0_mhz > 0) {
		best = c0_mhz;
	}
	return cth_clamp_int(best, 0, 10000);
}

/*
 * Convert raw Qualcomm ADSP `kern.hakios.battery_current_ma` (positive = discharging)
 * to Apple `AppleSmartBattery` `InstantAmperage` sign (negative = discharging, positive = charging).
 */
static inline int
cth_normalize_qcom_ma_to_apple(int raw_qcom_ma)
{
	int apple_ma = -raw_qcom_ma;
	return cth_clamp_int(apple_ma, -20000, 20000);
}

/*
 * Compute integer rounded battery power in Watts: round(|cur_ma| * volt_mv / 1e6).
 */
static inline int
cth_calc_power_watts(int cur_ma, int volt_mv)
{
	int64_t abs_ma = (cur_ma < 0) ? -(int64_t)cur_ma : (int64_t)cur_ma;
	int64_t mv = (volt_mv > 0) ? (int64_t)volt_mv : 0;
	if (abs_ma > 20000) {
		abs_ma = 20000;
	}
	if (mv > 10000) {
		mv = 10000;
	}
	int64_t uw = abs_ma * mv;
	int64_t w = (uw + 500000LL) / 1000000LL;
	return cth_clamp_int((int)w, 0, 120);
}

/*
 * Decide whether the bridge should write a sample now or sleep, guaranteeing 0 wakeups during
 * confirmed dark standby.
 *
 * Precedence:
 *   1. If kernel explicitly reports `fb_dark == 1`: NEVER write; if SpringBoard notify is armed
 *      and `sb_blanked != 0`, sleep indefinitely (0 wakeups), else wait 15s fallback.
 *   2. If kernel `fb_dark == 0` (explicitly lit): treat as LIT even if `sb_blanked` was stale.
 *   3. If kernel `fb_dark < 0` (sysctl unavailable): trust `sb_blanked` (if notify_ok & blanked ->
 *      indefinite sleep).
 *   4. When LIT: if CTHermes dir is absent -> `CTH_WAIT_NO_DIR_30S` (no writes); else write and
 *      sleep 2s (`CTH_WAIT_LIT_2S`).
 */
static inline cth_wait_mode_t
cth_eval_wait_mode(bool dir_present, int fb_dark_sysctl, int sb_blanked, bool notify_ok)
{
	bool is_dark = false;
	if (fb_dark_sysctl > 0) {
		is_dark = true;
	} else if (fb_dark_sysctl == 0) {
		is_dark = false;
	} else {
		is_dark = (sb_blanked != 0);
	}

	if (is_dark) {
		if (notify_ok && sb_blanked != 0) {
			return CTH_WAIT_DARK_INDEFINITE;
		}
		return CTH_WAIT_DARK_FALLBACK_15S;
	}
	if (!dir_present) {
		return CTH_WAIT_NO_DIR_30S;
	}
	return CTH_WAIT_LIT_2S;
}

/*
 * Format exact `CTHermesStatus.txt` line matching `CTHermes.dylib` @0x3615c:
 *   freq=%.0f mode=%s deep=%d boost=%d video=%d chg=%d pw=%d cap=%d cr=%s cur=%d net=%d temp=%.1f cpu=%d
 * Returns byte length written (excluding NUL), or 0 on error.
 */
static inline size_t
cth_format_status_line(const cth_sample_t *s, char *out, size_t cap)
{
	if (s == NULL || out == NULL || cap < 64u) {
		return 0u;
	}
	int freq = cth_clamp_int(s->freq_mhz, 0, 10000);
	int cur = cth_clamp_int(s->cur_ma, -20000, 20000);
	int volt = cth_clamp_int(s->volt_mv, 0, 10000);
	int cap_pct = cth_clamp_int(s->soc_pct, 0, 100);
	int temp_d = cth_clamp_int(s->temp_deci_c, -400, 1200);
	int chg = (s->charging != 0) ? 1 : 0;
	int cpu = cth_clamp_int(s->cpu_pct, 0, 100);
	int boost = (freq >= CTH_BOOST_FREQ_MHZ) ? 1 : 0;
	int pw = cth_calc_power_watts(cur, volt);

	bool t_neg = (temp_d < 0);
	int t_abs = t_neg ? -temp_d : temp_d;
	int t_whole = t_abs / 10;
	int t_frac = t_abs % 10;

	int n = snprintf(out, cap,
	    "freq=%d mode=SMART deep=0 boost=%d video=0 chg=%d pw=%d cap=%d cr=- cur=%d net=0 temp=%s%d.%d cpu=%d\n",
	    freq, boost, chg, pw, cap_pct, cur, t_neg ? "-" : "", t_whole, t_frac, cpu);
	if (n <= 0 || (size_t)n >= cap) {
		out[0] = '\0';
		return 0u;
	}
	return (size_t)n;
}

/*
 * Compute CPU usage percentage (0..100) from cumulative Mach CPU ticks delta.
 */
static inline int
cth_calc_cpu_pct(uint64_t prev_active, uint64_t prev_total, uint64_t cur_active, uint64_t cur_total)
{
	if (cur_total <= prev_total || cur_active < prev_active) {
		return 0;
	}
	uint64_t dt = cur_total - prev_total;
	uint64_t da = cur_active - prev_active;
	if (da > dt) {
		da = dt;
	}
	return cth_clamp_int((int)((da * 100ULL + (dt / 2ULL)) / dt), 0, 100);
}

#ifdef __cplusplus
}
#endif

#endif /* HAKIOS_R957_CTHERMES_BRIDGE_POLICY_H */

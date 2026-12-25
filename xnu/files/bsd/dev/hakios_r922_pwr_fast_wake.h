#ifndef HAKIOS_R922_PWR_FAST_WAKE_H
#define HAKIOS_R922_PWR_FAST_WAKE_H

/*
 * R922-KERNEL-PWR-FAST-WAKE: Pure-Integer (0-FP/SIMD) Policy Header
 *
 * Shared single-source-of-truth header compiled into BOTH:
 *   - XNU kernel (`bsd/dev/hakios.buttons.c`)
 *   - Host O2+ASan/UBSan unit test suite (`test_r922_kernel_pwr_fast_wake.c`)
 *
 * Design:
 *   1. Lowers dark-screen steady poll interval from 200 ms (5 Hz) to 50 ms (20 Hz)
 *      when `pwr_fast_wake != 0` and `dark_poll_en != 0` (boot-arg kill-switch:
 *      `pwr_fast_wake=0` reverts to 200 ms; `wb1=0` / `fuxi_dark_poll=0` keeps 64 ms).
 *   2. Allows single-sample instant wake strictly for dark-screen power-button PRESS
 *      edges (`pwr_fast_wake != 0 && is_dark && is_power && pressed && live && !down`),
 *      leveraging PMK8550 PON hardware debouncing so crisp 60..180 ms taps never get
 *      dropped by 2-sample steady polling.
 *   3. Preserves 2-sample `steady` debounce for:
 *        - bright-screen power presses (`!is_dark`),
 *        - volume up / volume down keys (`!is_power`),
 *        - release edges (`!pressed`, followed up at `POLL_EDGE_MS = 10 ms`),
 *        - stuck-at-boot guard (`!live`),
 *        - already-down repeat polls (`down`),
 *        - kill-switch (`pwr_fast_wake=0`).
 */

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(__aarch64__) && defined(__clang__) && !defined(HAKIOS_BUTTONS_HOST_TEST)
#define HAKIOS_R922_PWR_NOFP __attribute__((target("no-fp-armv8,no-neon")))
#else
#define HAKIOS_R922_PWR_NOFP
#endif

#define HAKIOS_R922_POLL_LIT_MS          64u
#define HAKIOS_R922_POLL_DARK_FAST_MS    50u
#define HAKIOS_R922_POLL_DARK_LEGACY_MS  200u
#define HAKIOS_R922_POLL_EDGE_MS         10u

static inline uint32_t HAKIOS_R922_PWR_NOFP
hakios_r922_pwr_dark_poll_ms(uint32_t dark_poll_en, uint32_t fast_wake_en,
    uint32_t lit_ms, uint32_t legacy_dark_ms)
{
	if (dark_poll_en == 0u) {
		return lit_ms;
	}
	return (fast_wake_en != 0u) ? HAKIOS_R922_POLL_DARK_FAST_MS : legacy_dark_ms;
}

static inline uint32_t HAKIOS_R922_PWR_NOFP
hakios_r922_pwr_step_ms(uint32_t dark_poll_en, uint32_t fast_wake_en,
    bool edge_pending, bool is_dark, uint32_t lit_ms,
    uint32_t legacy_dark_ms, uint32_t edge_ms)
{
	if (dark_poll_en == 0u) {
		return lit_ms;
	}
	if (edge_pending) {
		return edge_ms;
	}
	if (is_dark) {
		return hakios_r922_pwr_dark_poll_ms(dark_poll_en, fast_wake_en, lit_ms, legacy_dark_ms);
	}
	return lit_ms;
}

static inline bool HAKIOS_R922_PWR_NOFP
hakios_r922_pwr_should_instant_wake(uint32_t fast_wake_en, bool is_dark,
    bool is_power, bool pressed, bool live, bool down)
{
	return (fast_wake_en != 0u) && is_dark && is_power && pressed && live && !down;
}

#ifdef __cplusplus
}
#endif

#endif /* HAKIOS_R922_PWR_FAST_WAKE_H */

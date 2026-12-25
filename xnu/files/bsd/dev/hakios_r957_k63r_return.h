/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * hakios_r957_k63r_return.h — R957-K63R v3 Read-Only Telemetry Sysctl Policy
 *
 * Pure integer, 0-FP/SIMD, C11/C++17 dual-compatible single source of truth shared between
 * XNU kernel (`bsd/dev/hakios.cpufreq.c`) and Host O2 + ASan/UBSan unit tests.
 *
 * v3 Scope (per #3151/#3152 2x2 physical matrix):
 *   - Reverts all `loader_return.c` and `psci_smp.c` orderly-return mutations back to 100%
 *     proven `r956-v3` parity (which passed 4/4 `1209:0001` recoveries in `r956pass7/8/9`
 *     and `cthermes-probe`).
 *   - Retains solely the 4 lightweight, 0-stack, read-only sysctls in `bsd/dev/hakios.cpufreq.c`
 *     consumed by `hakios-jb-pkgd` r957's live-verified CTHermes status bridge:
 *       * `kern.hakios.fb_dark`
 *       * `kern.hakios.cpu_c0_mhz`
 *       * `kern.hakios.cpu_c1_mhz`
 *       * `kern.hakios.cpu_c2_mhz`
 */
#ifndef HAKIOS_R957_K63R_RETURN_H
#define HAKIOS_R957_K63R_RETURN_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(__clang__) || defined(__GNUC__)
#define HAKIOS_K63R_INLINE static inline __attribute__((always_inline))
#else
#define HAKIOS_K63R_INLINE static inline
#endif

#define HAKIOS_K63R_MAX_MHZ              10000u

/*
 * Clamp per-cluster MHz readout for `kern.hakios.cpu_c{0,1,2}_mhz` sysctls.
 */
HAKIOS_K63R_INLINE int
hakios_k63r_khz_to_mhz_clamped(uint32_t khz)
{
	uint32_t mhz = khz / 1000u;
	if (mhz > HAKIOS_K63R_MAX_MHZ) {
		mhz = HAKIOS_K63R_MAX_MHZ;
	}
	return (int)mhz;
}

/*
 * Normalize raw `hakios_fb_panel_is_dark()` return value to strict `{0, 1}`.
 */
HAKIOS_K63R_INLINE int
hakios_k63r_fb_dark_norm(int raw_dark)
{
	return (raw_dark != 0) ? 1 : 0;
}

#ifdef __cplusplus
}
#endif

#endif /* HAKIOS_R957_K63R_RETURN_H */

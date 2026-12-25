#ifndef HAKIOS_R915_K44B_GPUDENY_H
#define HAKIOS_R915_K44B_GPUDENY_H

/*
 * R915-K44B + R921-K44B-ISLAND-EXEMPT: Pure-Integer (0-FP/SIMD) Apple 20F66
 * TASK_POLICY_GPU_DENY Isolation Core
 *
 * Shared single-source-of-truth header compiled into BOTH:
 *   - XNU kernel (`iokit/Kernel/hakios.gpu.cpp`)
 *   - Host O2+ASan/UBSan unit test suite (`test_r921_kernel_wifi_k44b.c`)
 *
 * R921 upgrade (ZERO mutation to frozen r915/kernel/include/):
 *   - Extends `hakios_k44b_is_exempt_proc()` to exempt SystemAperture / Dynamic Island
 *     live-surface hosts (`MediaRemoteUI`, `ClockAngel`, `InCallService`) alongside
 *     `backboardd` and `SpringBoard` so Dynamic Island 120Hz morph animations are never
 *     artificially throttled by RunningBoard background GPU_DENY pacing.
 *   - All other background apps (`QQMusic`, `Aweme`, `PosterBoard`, `PhotosPosterProvider`,
 *     `AegirPoster`, `smoba`, `bili-universal`, etc.) remain governed by K44B.
 *
 * Kill-Switch: boot-arg `k44b_gpu_deny=0` disables all K44B actions (0 B default boot-args).
 */

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(__aarch64__) && defined(__clang__)
#define HAKIOS_K44B_NOFP __attribute__((target("no-fp-armv8,no-neon")))
#else
#define HAKIOS_K44B_NOFP
#endif

#define HAKIOS_K44B_COMP_YIELD_US        4000u
#define HAKIOS_K44B_COMP_SLICE_US         500u
#define HAKIOS_K44B_MIN_INTERVAL_MS        66u
#define HAKIOS_K44B_PACE_CAP_US         16000u
#define HAKIOS_K44B_PACE_SLICE_US        2000u
#define HAKIOS_K44B_SERIAL_WAIT_MS         12u
#define HAKIOS_K44B_R921_ISLAND_EXEMPT      1u

typedef struct {
	bool     is_denied;
	bool     suppress_3d_game;
	bool     suppress_launch_wf;
	bool     serialize_inflight;
	uint32_t comp_yield_us;
	uint32_t pace_sleep_us;
} hakios_k44b_action_t;

static inline bool HAKIOS_K44B_NOFP
hakios_k44b_streq(const char *a, const char *b)
{
	if (a == NULL || b == NULL) {
		return false;
	}
	for (size_t i = 0u; i < 64u; i++) {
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

/*
 * Exempt display compositor (`backboardd`), shell (`SpringBoard`), and
 * live Dynamic Island / SystemAperture / Call overlay hosts (`MediaRemoteUI`,
 * `ClockAngel`, `InCallService`).
 */
static inline bool HAKIOS_K44B_NOFP
hakios_k44b_is_exempt_proc(const char *proc_name)
{
	if (proc_name == NULL || proc_name[0] == '\0') {
		return true;
	}
	return hakios_k44b_streq(proc_name, "backboardd") ||
	       hakios_k44b_streq(proc_name, "SpringBoard") ||
	       hakios_k44b_streq(proc_name, "MediaRemoteUI") ||
	       hakios_k44b_streq(proc_name, "ClockAngel") ||
	       hakios_k44b_streq(proc_name, "InCallService");
}

/*
 * Pure-integer decision function for a single `HakiosGPUUserClient::submit()` call.
 */
static inline hakios_k44b_action_t HAKIOS_K44B_NOFP
hakios_k44b_decide(bool enabled, bool is_exempt, bool task_gpu_denied,
    bool comp_waiting, bool comp_active, uint64_t elapsed_us)
{
	hakios_k44b_action_t act;
	act.is_denied = false;
	act.suppress_3d_game = false;
	act.suppress_launch_wf = false;
	act.serialize_inflight = false;
	act.comp_yield_us = 0u;
	act.pace_sleep_us = 0u;

	if (!enabled || is_exempt || !task_gpu_denied) {
		return act;
	}

	act.is_denied = true;
	act.suppress_3d_game = true;
	act.suppress_launch_wf = true;
	act.serialize_inflight = true;

	if (comp_waiting || comp_active) {
		act.comp_yield_us = HAKIOS_K44B_COMP_YIELD_US;
	}

	const uint64_t min_interval_us = (uint64_t)HAKIOS_K44B_MIN_INTERVAL_MS * 1000ULL;
	if (elapsed_us < min_interval_us) {
		uint64_t rem_us = min_interval_us - elapsed_us;
		if (rem_us > (uint64_t)HAKIOS_K44B_PACE_CAP_US) {
			rem_us = (uint64_t)HAKIOS_K44B_PACE_CAP_US;
		}
		act.pace_sleep_us = (uint32_t)rem_us;
	}
	return act;
}

#ifdef __cplusplus
}
#endif

#endif /* HAKIOS_R915_K44B_GPUDENY_H */

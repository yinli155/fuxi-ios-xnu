#ifndef HAKIOS_R932_K48_POSIX_SPAWN_H
#define HAKIOS_R932_K48_POSIX_SPAWN_H

/*
 * R932-K48A: posix_spawn Third-Party Registration & Saturated Telemetry Helper
 *
 * Pure-C11 freestanding (0 libc deps), 0-FP/SIMD (-mgeneral-regs-only),
 * bounded-stack (<= 64 B), zero-allocation helper shared by:
 *   - bsd/dev/hakios.cpufreq.c (hakios_k46_note_third_party_pid + kill-switch gate)
 *   - bsd/kern/kern_exec.c (posix_spawn L4612 + __mac_execve L5193 dual coverage)
 *   - Host O2 + ASan/UBSan test suite (kernel/tests/test_r932_k48_posix_spawn.c)
 *
 * Kill-Switches (0 B default boot-args delta):
 *   - cpufreq_k46_bg_freeze=0, hakios_k47_bgfreeze=0, or hakios_bg_freeze=0
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(__aarch64__) && defined(__clang__)
#define HAKIOS_R932_NOFP __attribute__((target("no-fp-armv8,no-neon")))
#else
#define HAKIOS_R932_NOFP
#endif

#define HAKIOS_K48_BOOT_ARG_BG_FREEZE "hakios_bg_freeze"
#define HAKIOS_K48_REG_LOG_CAP        64u

/*
 * Returns true iff all three boot-arg kill-switches and the runtime sysctl
 * permit K47/K48 background freezing.
 */
static inline bool HAKIOS_R932_NOFP
hakios_k48_all_killswitches_on(uint32_t k46_en, uint32_t k47_en,
    uint32_t bg_en, int sysctl_en)
{
	return (k46_en != 0u) && (k47_en != 0u) && (bg_en != 0u) && (sysctl_en != 0);
}

/*
 * Saturating new-registration log gate:
 *   - Returns true strictly when a third-party app PID is NEWLY inserted into
 *     the 64-slot registry (!was_already_registered) AND *log_count < cap.
 *   - Increments *log_count on true; never overflows and never spams on repeat
 *     idempotent registrations.
 */
static inline bool HAKIOS_R932_NOFP
hakios_k48_should_log_new_tp_reg(bool was_already_registered,
    uint32_t *log_count, uint32_t cap)
{
	if (was_already_registered || log_count == NULL) {
		return false;
	}
	uint32_t eff_cap = (cap > 0u) ? cap : HAKIOS_K48_REG_LOG_CAP;
	if (*log_count >= eff_cap) {
		return false;
	}
	(*log_count)++;
	return true;
}

#ifdef __cplusplus
}
#endif

#endif /* HAKIOS_R932_K48_POSIX_SPAWN_H */

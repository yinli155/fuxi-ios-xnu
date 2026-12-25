// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * hakios_r957_rec_captured.h — Single-source-of-truth policy for R957-REC-CAPTURED
 *
 * Bridges replayd's active hardware/fallback screen recording state across processes
 * via Darwin notification "com.hakios.replayd.captured" (event-driven, 0 polling,
 * 0 dark-screen wakeups) so SpringBoard and UI apps observe accurate
 * -[UIScreen isCaptured], KVO "captured", and UIScreenCapturedDidChangeNotification.
 *
 * Escape hatch: HAKIOS_R957_NO_REC_CAPTURED=1 disables both publisher and consumers.
 */
#ifndef HAKIOS_R957_REC_CAPTURED_H
#define HAKIOS_R957_REC_CAPTURED_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define HAKIOS_R957_REC_CAPTURED_NOTIFY_NAME "com.hakios.replayd.captured"
#define HAKIOS_R957_NO_REC_CAPTURED_ENV      "HAKIOS_R957_NO_REC_CAPTURED"

static inline bool
hakios_r957_rec_captured_enabled(const char *env_val)
{
	if (env_val == NULL || env_val[0] == '\0') {
		return true;
	}
	if (strcmp(env_val, "1") == 0 ||
	    strcmp(env_val, "true") == 0 ||
	    strcmp(env_val, "TRUE") == 0 ||
	    strcmp(env_val, "yes") == 0 ||
	    strcmp(env_val, "YES") == 0 ||
	    strcmp(env_val, "on") == 0 ||
	    strcmp(env_val, "ON") == 0) {
		return false;
	}
	return true;
}

static inline bool
hakios_r957_rec_should_hook_process(const char *progname)
{
	static const char *const kSkip[] = {
		"replayd",
		"launchd",
		"backboardd",
		"mediaserverd",
		"audiomxd",
		"installd",
		"containermanagerd",
		"securityd",
		"CommCenter",
		"apsd",
		"hakios-jb-pkgd",
	};

	if (progname == NULL || progname[0] == '\0') {
		return false;
	}
	for (size_t i = 0; i < sizeof(kSkip) / sizeof(kSkip[0]); i++) {
		if (strcmp(progname, kSkip[i]) == 0) {
			return false;
		}
	}
	return true;
}

static inline uint32_t
hakios_r957_rec_decode_notify_state(uint64_t raw_state)
{
	return raw_state != 0ULL ? 1u : 0u;
}

static inline bool
hakios_r957_rec_state_transition(uint32_t prev_state, bool new_captured, uint32_t *out_next_state)
{
	uint32_t prev = (prev_state != 0u) ? 1u : 0u;
	uint32_t next = new_captured ? 1u : 0u;

	if (out_next_state != NULL) {
		*out_next_state = next;
	}
	return next != prev;
}

static inline bool
hakios_r957_rec_effective_is_captured(bool orig_captured, uint32_t bridge_state, bool enabled)
{
	if (orig_captured) {
		return true;
	}
	if (!enabled) {
		return false;
	}
	return bridge_state != 0u;
}

#endif /* HAKIOS_R957_REC_CAPTURED_H */

#ifndef HAKIOS_TOUCH_RESAMPLE_R906_H
#define HAKIOS_TOUCH_RESAMPLE_R906_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

/*
 * R906-T1: Touch Resampling & ReportInterval Downgrade Guard for libhakios.dylib (backboardd).
 *
 * Forensic evidence (r903 serial.log L3586/L5609/L5610):
 *   - backboardd event server sets ReportInterval=0 and BatchInterval=1 during app switches.
 *   - Without a valid positive ReportInterval (8333 us for 120Hz FTM5) + minimal BatchInterval=1,
 *     UIKit/BackBoardServices VSync touch resampling degrades, exposing raw asynchronous 108~120Hz
 *     FTM5 samples to 120Hz display beat-frequency stutter (~12Hz single-frame stalls).
 *
 * Escape valves (0 B default boot-args):
 *   - kernel boot-arg: fuxi_touch_ri=0
 *   - env var:         HK_R906_TOUCH_RESAMPLE=0
 */

#define HAKIOS_R906_TOUCH_RI_MIN_US     1000
#define HAKIOS_R906_TOUCH_RI_DEFAULT_US 8333
#define HAKIOS_R906_TOUCH_RI_MAX_US     16667
#define HAKIOS_R906_TOUCH_BATCH_US      1

static inline bool
hakios_r906_bootarg_is_zero(const char *args, const char *key)
{
	if (!args || !key) {
		return false;
	}
	size_t klen = strlen(key);
	const char *p = args;
	while (*p) {
		p += strspn(p, " \t\r\n");
		size_t n = strcspn(p, " \t\r\n");
		if (n == klen + 2u && memcmp(p, key, klen) == 0 && p[klen] == '=' && p[klen + 1u] == '0') {
			return true;
		}
		p += n;
	}
	return false;
}

static inline bool
hakios_r906_touch_resample_enabled(const char *bootargs, const char *env_val)
{
	if (env_val != NULL && env_val[0] == '0' && env_val[1] == '\0') {
		return false;
	}
	if (hakios_r906_bootarg_is_zero(bootargs, "fuxi_touch_ri")) {
		return false;
	}
	return true;
}

static inline int
hakios_r906_effective_report_interval_us(int base_period_us, bool enabled)
{
	if (!enabled) {
		return base_period_us;
	}
	if (base_period_us >= HAKIOS_R906_TOUCH_RI_MIN_US && base_period_us <= HAKIOS_R906_TOUCH_RI_MAX_US) {
		return base_period_us;
	}
	if (base_period_us <= 0) {
		return HAKIOS_R906_TOUCH_RI_DEFAULT_US;
	}
	return base_period_us;
}

static inline int
hakios_r906_effective_batch_interval_us(bool is_display_service, bool enabled)
{
	return (enabled && is_display_service) ? HAKIOS_R906_TOUCH_BATCH_US : 0;
}

static inline bool
hakios_r906_should_block_report_interval_set(bool is_display_service, int requested_us, bool enabled)
{
	if (!enabled || !is_display_service) {
		return false;
	}
	/* Block 0/negative downgrades or >16.67ms slow-rate throttling on the main touch digitizer. */
	return (requested_us <= 0 || requested_us > HAKIOS_R906_TOUCH_RI_MAX_US);
}

#endif /* HAKIOS_TOUCH_RESAMPLE_R906_H */

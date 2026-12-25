#ifndef AZ_PRESENT_POLL_H
#define AZ_PRESENT_POLL_H

#include <stdbool.h>
#include <stdint.h>

/* The completion worker owns this history. Only a negative hardware probe
 * can establish that the fence was still pending at the third deadline. */
struct az_present_poll {
	uint64_t last_submit_us;
	unsigned slow_streak;
};

static inline bool
az_present_fold_first_wait(struct az_present_poll *history, uint64_t submit_us,
    uint64_t now_us)
{
	if (!history->last_submit_us || submit_us <= history->last_submit_us ||
	    submit_us - history->last_submit_us > 50000u)
		history->slow_streak = 0u;
	return history->slow_streak >= 3u && now_us >= submit_us && now_us - submit_us < 250u;
}

static inline void
az_present_poll_observed(struct az_present_poll *history, uint64_t submit_us, bool still_pending)
{
	history->last_submit_us = submit_us;
	if (!still_pending)
		history->slow_streak = 0u;
	else if (history->slow_streak < 3u)
		history->slow_streak++;
}

#endif

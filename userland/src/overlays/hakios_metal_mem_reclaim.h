/*
 * R956-M44-v2: Burst-Aware Watermark Guard & Fast Idle Reclamation for AdrenoZero-Metal
 * Pure-C policy helper layered on R955-M44 (zero ObjC/UIKit deps, zero FP/SIMD).
 *
 * Independent 0 B default env kill-switch:
 *   HAKIOS_M44_V2=0          -> exact R955-M44 behavior
 *   HAKIOS_M44_MEM_RECLAIM=0 -> disables M44 entirely
 */
#ifndef HAKIOS_R956_M44_V2_MEM_RECLAIM_H
#define HAKIOS_R956_M44_V2_MEM_RECLAIM_H

#include <stdbool.h>
#include <stdint.h>
#include "hakios_r955_m44_mem_reclaim.h"

#ifdef __cplusplus
extern "C" {
#endif

#define AZ_R956_TRIM_BURST_GUARD       4u

/* R956-M44-v2 burst watermarks (caps backboardd 771 MB 5-swipe spike to <=430-460 MB) */
#define AZ_R956_BURST_ALLOC_WATERMARK  (224ULL * 1024ULL * 1024ULL)
#define AZ_R956_BURST_LARGE_WATERMARK  (48ULL * 1024ULL * 1024ULL)
#define AZ_R956_BURST_SMALL_WATERMARK  (16ULL * 1024ULL * 1024ULL)

/* Steady-state periodic trim tuning (preserves >=12 1080p/120Hz render targets hot) */
#define AZ_R956_IDLE_AGE_SUBS          240ULL /* ~2s @ 120Hz (was 600 = 5s) */
#define AZ_R956_IDLE_IOSURF_MAX_ENT    48u
#define AZ_R956_IDLE_IOSURF_MAX_BYTES  (24ULL * 1024ULL * 1024ULL)

/* Burst-guard trim budget (never touches BOs used within last 64 submits ~= 0.5s) */
#define AZ_R956_BURST_LARGE_FLOOR      (24ULL * 1024ULL * 1024ULL)
#define AZ_R956_BURST_SMALL_FLOOR      (8ULL * 1024ULL * 1024ULL)
#define AZ_R956_BURST_MIN_AGE_SUBS     64ULL
#define AZ_R956_BURST_IOSURF_MAX_ENT   24u
#define AZ_R956_BURST_IOSURF_MAX_BYTES (16ULL * 1024ULL * 1024ULL)
#define AZ_R956_BURST_VOL_WATERMARK    (48ULL * 1024ULL * 1024ULL)

static inline az_r955_trim_plan_t
az_r956_select_trim_plan_v2(uint32_t level, uint64_t alloc_bytes,
    uint64_t pool_large_bytes, uint64_t pool_small_bytes,
    bool v2_enabled, uint32_t *out_eff_level)
{
	az_r955_trim_plan_t p = az_r955_select_trim_plan(level);
	uint32_t eff = level;

	if (v2_enabled && level == AZ_R955_TRIM_IDLE_PERIODIC) {
		if (alloc_bytes > AZ_R956_BURST_ALLOC_WATERMARK ||
		    pool_large_bytes > AZ_R956_BURST_LARGE_WATERMARK ||
		    pool_small_bytes > AZ_R956_BURST_SMALL_WATERMARK) {
			eff = AZ_R956_TRIM_BURST_GUARD;
			p.large_floor_bytes = AZ_R956_BURST_LARGE_FLOOR;
			p.small_floor_bytes = AZ_R956_BURST_SMALL_FLOOR;
			p.min_age_subs = AZ_R956_BURST_MIN_AGE_SUBS;
			p.max_large_drop = 24u;
			p.max_small_drop = 32u;
			p.iosurf_max_entries = AZ_R956_BURST_IOSURF_MAX_ENT;
			p.iosurf_max_bytes = AZ_R956_BURST_IOSURF_MAX_BYTES;
			p.max_vol_purge = 16u;
			p.vol_alloc_watermark = AZ_R956_BURST_VOL_WATERMARK;
			p.drain_pending = true;
		} else {
			p.min_age_subs = AZ_R956_IDLE_AGE_SUBS;
			p.max_large_drop = 16u;
			p.max_small_drop = 32u;
			p.iosurf_max_entries = AZ_R956_IDLE_IOSURF_MAX_ENT;
			p.iosurf_max_bytes = AZ_R956_IDLE_IOSURF_MAX_BYTES;
		}
	}
	if (out_eff_level != NULL) {
		*out_eff_level = eff;
	}
	return p;
}

#ifdef __cplusplus
}
#endif

#endif /* HAKIOS_R956_M44_V2_MEM_RECLAIM_H */

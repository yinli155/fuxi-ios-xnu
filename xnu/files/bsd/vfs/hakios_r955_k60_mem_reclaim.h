#ifndef HAKIOS_R955_K60_MEM_RECLAIM_H
#define HAKIOS_R955_K60_MEM_RECLAIM_H

/*
 * R955-K60: Kernel Wired Memory Reclamation & Big-Prefetch RAM Guard
 *
 * Pure integer, zero FP/SIMD, zero allocation, dual C11/C++17 compatible.
 * Shared between XNU kernel (hakios.gpu.cpp, MiniIOSurface.cpp, vfs_cluster.c)
 * and Host O2 + ASan/UBSan unit tests.
 *
 * Independent 0 B default boot-args kill-switches:
 *   - hakios_r955_k60=0          (master switch, default 1)
 *   - hakios_r955_k60_gpu=0      (K60A GPU idle/pressure/dark-entry reaper, default 1)
 *   - hakios_r955_k60_surf=0     (K60B MiniIOSurface idle/pressure TTL reclaim, default 1)
 *   - hakios_r955_k60_prefetch=0 (K60C vfs_cluster big_prefetch RAM guard, default 1)
 */

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(__aarch64__) && !defined(HAKIOS_K60_HOST_TEST)
#define HAKIOS_R955_K60_NOFP __attribute__((target("no-fp-armv8,no-neon"), unused))
#else
#define HAKIOS_R955_K60_NOFP __attribute__((unused))
#endif

/* Available RAM pressure tiers (free + speculative bytes) */
#define HAKIOS_R955_K60_TIER_NORMAL          0u
#define HAKIOS_R955_K60_TIER_WARN            1u
#define HAKIOS_R955_K60_TIER_CRITICAL        2u

#define HAKIOS_R955_K60_AVAIL_WARN_BYTES     (2048ULL << 20) /* < 2048 MiB -> WARN */
#define HAKIOS_R955_K60_AVAIL_CRIT_BYTES     (1280ULL << 20) /* < 1280 MiB -> CRITICAL */

/* K60A/B sweep cadence & bounded batch size */
#define HAKIOS_R955_K60_SWEEP_INTERVAL_MS    2000u
#define HAKIOS_R955_K60_SWEEP_CONT_MS        50u
#define HAKIOS_R955_K60_GPU_BATCH_MAX        16u
#define HAKIOS_R955_K60_MIN_HOT_GRACE_MS     500u /* strictly > GPU_UNMAP_GRACE_MS (450ms) */

/* K60C big_prefetch RAM-safe tiers (prevents -3.3GB launch cliff killing bg apps) */
#define HAKIOS_R955_K60_PREFETCH_FLOOR_BYTES (1024ULL << 20) /* < 1024 MiB -> 0 */
#define HAKIOS_R955_K60_PREFETCH_MID_AVAIL   (2048ULL << 20) /* 1024..2048 MiB -> 128 MiB */
#define HAKIOS_R955_K60_PREFETCH_HI_AVAIL    (3072ULL << 20) /* 2048..3072 MiB -> 256 MiB; >=3072 -> 448 MiB */
#define HAKIOS_R955_K60_PREFETCH_CAP_LO      (128ULL << 20)
#define HAKIOS_R955_K60_PREFETCH_CAP_MID     (256ULL << 20)
#define HAKIOS_R955_K60_PREFETCH_CAP_HI      (448ULL << 20)

/* Legacy r908 P1-v2 tiers for kill-switch parity */
#define HAKIOS_R955_K60_R908_MIN_FREE        (256ULL << 20)
#define HAKIOS_R955_K60_R908_MED_AVAIL       (768ULL << 20)
#define HAKIOS_R955_K60_R908_HI_AVAIL        (1536ULL << 20)
#define HAKIOS_R955_K60_R908_CAP_BASE        (448ULL << 20)
#define HAKIOS_R955_K60_R908_CAP_MED         (576ULL << 20)
#define HAKIOS_R955_K60_R908_CAP_HI          (768ULL << 20)

struct hakios_r955_k60_reclaim_policy {
	uint32_t gkept_ttl_ms;
	uint64_t gkept_cap_bytes;
	uint32_t fg_kept_ttl_ms;
	uint32_t bg_kept_ttl_ms;
	uint32_t chunk_ttl_ms;
	uint32_t fg_surf_ttl_ms;
	uint32_t bg_surf_ttl_ms;
	uint32_t minisurf_ttl_ms;
	uint64_t minisurf_big_cap_bytes;
	uint64_t minisurf_small_cap_bytes;
};

static inline HAKIOS_R955_K60_NOFP uint32_t
hakios_r955_k60_pressure_tier(uint64_t avail_bytes)
{
	if (avail_bytes < HAKIOS_R955_K60_AVAIL_CRIT_BYTES) {
		return HAKIOS_R955_K60_TIER_CRITICAL;
	}
	if (avail_bytes < HAKIOS_R955_K60_AVAIL_WARN_BYTES) {
		return HAKIOS_R955_K60_TIER_WARN;
	}
	return HAKIOS_R955_K60_TIER_NORMAL;
}

static inline HAKIOS_R955_K60_NOFP struct hakios_r955_k60_reclaim_policy
hakios_r955_k60_select_policy(uint32_t tier, bool dark_sweep)
{
	struct hakios_r955_k60_reclaim_policy p;
	if (dark_sweep || tier >= HAKIOS_R955_K60_TIER_CRITICAL) {
		p.gkept_ttl_ms = 1000u;
		p.gkept_cap_bytes = 0ULL;
		p.fg_kept_ttl_ms = dark_sweep ? 1000u : 1500u;
		p.bg_kept_ttl_ms = HAKIOS_R955_K60_MIN_HOT_GRACE_MS;
		p.chunk_ttl_ms = 1000u;
		p.fg_surf_ttl_ms = dark_sweep ? 1000u : 2000u;
		p.bg_surf_ttl_ms = HAKIOS_R955_K60_MIN_HOT_GRACE_MS;
		p.minisurf_ttl_ms = 1000u;
		p.minisurf_big_cap_bytes = 0ULL;
		p.minisurf_small_cap_bytes = 0ULL;
		return p;
	}
	if (tier == HAKIOS_R955_K60_TIER_WARN) {
		p.gkept_ttl_ms = 3000u;
		p.gkept_cap_bytes = (32ULL << 20);
		p.fg_kept_ttl_ms = 3000u;
		p.bg_kept_ttl_ms = 1000u;
		p.chunk_ttl_ms = 2000u;
		p.fg_surf_ttl_ms = 5000u;
		p.bg_surf_ttl_ms = 1000u;
		p.minisurf_ttl_ms = 3000u;
		p.minisurf_big_cap_bytes = (32ULL << 20);
		p.minisurf_small_cap_bytes = (8ULL << 20);
		return p;
	}
	/* TIER_NORMAL: preserve 120Hz active hot pools while bounding multi-app idle retention */
	p.gkept_ttl_ms = 15000u;
	p.gkept_cap_bytes = (96ULL << 20);
	p.fg_kept_ttl_ms = 15000u;
	p.bg_kept_ttl_ms = 5000u;
	p.chunk_ttl_ms = 10000u;
	p.fg_surf_ttl_ms = 20000u;
	p.bg_surf_ttl_ms = 5000u;
	p.minisurf_ttl_ms = 15000u;
	p.minisurf_big_cap_bytes = (96ULL << 20);
	p.minisurf_small_cap_bytes = (24ULL << 20);
	return p;
}

static inline HAKIOS_R955_K60_NOFP bool
hakios_r955_k60_should_arm_timer(bool k60_gpu_en, bool panel_sleeping,
    bool dark_swept, bool has_cached_bytes)
{
	if (!k60_gpu_en) {
		return false;
	}
	/* Dark-screen standby invariant (r954-k57): do at most 1 dark sweep, then 0 timer wakeups */
	if (panel_sleeping) {
		return !dark_swept;
	}
	return has_cached_bytes;
}

static inline HAKIOS_R955_K60_NOFP uint64_t
hakios_r955_k60_prefetch_cap_bytes(uint64_t avail_bytes, bool k60_prefetch_en)
{
	if (!k60_prefetch_en) {
		/* Exact r908 P1-v2 fallback when kill-switched */
		if (avail_bytes < HAKIOS_R955_K60_R908_MIN_FREE) {
			return 0ULL;
		}
		if (avail_bytes >= HAKIOS_R955_K60_R908_HI_AVAIL) {
			return HAKIOS_R955_K60_R908_CAP_HI;
		}
		if (avail_bytes >= HAKIOS_R955_K60_R908_MED_AVAIL) {
			return HAKIOS_R955_K60_R908_CAP_MED;
		}
		return HAKIOS_R955_K60_R908_CAP_BASE;
	}
	if (avail_bytes < HAKIOS_R955_K60_PREFETCH_FLOOR_BYTES) {
		return 0ULL;
	}
	if (avail_bytes >= HAKIOS_R955_K60_PREFETCH_HI_AVAIL) {
		return HAKIOS_R955_K60_PREFETCH_CAP_HI;
	}
	if (avail_bytes >= HAKIOS_R955_K60_PREFETCH_MID_AVAIL) {
		return HAKIOS_R955_K60_PREFETCH_CAP_MID;
	}
	return HAKIOS_R955_K60_PREFETCH_CAP_LO;
}

#ifdef __cplusplus
}
#endif

#endif /* HAKIOS_R955_K60_MEM_RECLAIM_H */

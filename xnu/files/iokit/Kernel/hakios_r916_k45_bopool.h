#ifndef HAKIOS_R916_K45_BOPOOL_H
#define HAKIOS_R916_K45_BOPOOL_H

/*
 * R916-K45A/B/C + R916-REC-K1: Pure-Integer (0-FP/SIMD) Policy Core
 *
 * Shared single-source-of-truth header compiled into:
 *   - XNU kernel (`iokit/Kernel/hakios.gpu.cpp` + `iokit/Kernel/MiniIOMobileFramebuffer.cpp`)
 *   - Host O2+ASan/UBSan unit test suite (`test_r916_k45_rec.c`)
 *
 * Components:
 *   - R916-K45A (`gpu_k45_bucket=0` Kill-Switch):
 *       13-level Sub-Po2 BO quantization for `< 16 MiB` (strictly exempts `>= 16 MiB`
 *       K37A/K38B chunked GEM and prevents any `< 16 MiB` request from crossing into
 *       `>= 16 MiB` chunked GEM), paired with single-array dual-quota `fKept` isolation
 *       (`512` slots / `192 MiB`: Small `<= 1 MiB` dedicated `320` slots / `48 MiB`,
 *       Large `> 1 MiB` `192` slots / `144 MiB` so Large RT NEVER evicts Small UI BOs).
 *   - R916-K45B (`gpu_k45_small_iova=0` Kill-Switch):
 *       Small IOSurface SMMU IOVA cache 4x expansion (`128 -> 512` slots, `64 -> 128 MiB`)
 *       paired with `FUXI_R795_SURF_PIN_SLOTS 512 -> 1024` (0 extra physical DRAM pages;
 *       `450 ms` SMMU unmap grace preserved intact).
 *   - R916-K45C (`gpu_k45_spill_donate=0` Kill-Switch):
 *       Eviction + bounded idle/background spill-donate (`<= 4 MiB`, `<= 8` entries/scan,
 *       age `>= 5 s` or `task_is_gpu_denied` with `>= 450 ms` grace) into `gGPUGlobalKept`.
 *   - R916-REC-K1 (`rec_init_snap=0` Kill-Switch):
 *       Non-blocking initial steady-state recording frame trigger when `(sid0, sid1)`
 *       transitions to a new valid distinct non-zero pair (0 touch to main flip path).
 */

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(__aarch64__) && defined(__clang__)
#define HAKIOS_K45_NOFP __attribute__((target("no-fp-armv8,no-neon")))
#else
#define HAKIOS_K45_NOFP
#endif

/* R916-K45A constants */
#define HAKIOS_K45_SMALL_MAX_OBJ          (1ULL << 20)    /* 1 MiB */
#define HAKIOS_K45_QUANT_EXEMPT_MIN       (16ULL << 20)   /* 16 MiB (K37A/K38B exempt) */
#define HAKIOS_K45_MID_ALIGN              (256ULL << 10)  /* 256 KiB alignment for (1 MiB, 16 MiB) */
#define HAKIOS_K45_SMALL_CLASS_COUNT      13u

#define HAKIOS_K45_KEPT_SLOTS_ON          512u
#define HAKIOS_K45_KEPT_SLOTS_OFF         384u
#define HAKIOS_K45_KEPT_MB_ON             192u
#define HAKIOS_K45_KEPT_MB_OFF            160u
#define HAKIOS_K45_SMALL_SLOTS            320u
#define HAKIOS_K45_SMALL_MAX_BYTES        (48ULL << 20)
#define HAKIOS_K45_LARGE_SLOTS            (HAKIOS_K45_KEPT_SLOTS_ON - HAKIOS_K45_SMALL_SLOTS)
#define HAKIOS_K45_LARGE_MAX_BYTES        (144ULL << 20)

/* R916-K45B constants */
#define HAKIOS_K45_SURF_SMALL_SLOTS_ON    512u
#define HAKIOS_K45_SURF_SMALL_SLOTS_OFF   128u
#define HAKIOS_K45_SURF_SMALL_BYTES_ON    (128ULL << 20)
#define HAKIOS_K45_SURF_SMALL_BYTES_OFF   (64ULL << 20)
#define HAKIOS_K45_SURF_PIN_SLOTS         1024u

/* R916-K45C constants */
#define HAKIOS_K45_SPILL_MIN_BYTES        4096ULL
#define HAKIOS_K45_SPILL_MAX_BYTES        (4ULL << 20)    /* <= 4 MiB keeps lock-outside bzero < 0.3ms */
#define HAKIOS_K45_SPILL_IDLE_SEC         5ULL
#define HAKIOS_K45_SPILL_SCAN_BUDGET      8u

/*
 * R916-K45A: 13-level Sub-Po2 quantization for `<= 1 MiB`, 256 KiB alignment for
 * `(1 MiB, 15.75 MiB]`, and strict passthrough for `0`, `(15.75 MiB, 16 MiB)`,
 * and `>= 16 MiB` (so `< 16 MiB` NEVER crosses into K37A chunked GEM and `>= 16 MiB`
 * is 100% untouched). Input `size` is assumed page-rounded (`>= 4096` if non-zero).
 */
static inline uint64_t HAKIOS_K45_NOFP
hakios_k45_quantize_size(uint64_t size, bool enabled)
{
	if (!enabled || size == 0ULL || size >= HAKIOS_K45_QUANT_EXEMPT_MIN) {
		return size;
	}
	if (size <= HAKIOS_K45_SMALL_MAX_OBJ) {
		static const uint64_t kSmallClasses[HAKIOS_K45_SMALL_CLASS_COUNT] = {
			4ULL << 10,
			8ULL << 10,
			16ULL << 10,
			32ULL << 10,
			64ULL << 10,
			96ULL << 10,
			128ULL << 10,
			192ULL << 10,
			256ULL << 10,
			384ULL << 10,
			512ULL << 10,
			768ULL << 10,
			1024ULL << 10,
		};
		for (uint32_t i = 0u; i < HAKIOS_K45_SMALL_CLASS_COUNT; i++) {
			if (size <= kSmallClasses[i]) {
				return kSmallClasses[i];
			}
		}
		return HAKIOS_K45_SMALL_MAX_OBJ;
	}
	/* Strictly prevent (15.75 MiB, 16 MiB) from rounding up into K37A >= 16 MiB */
	if (size > (HAKIOS_K45_QUANT_EXEMPT_MIN - HAKIOS_K45_MID_ALIGN)) {
		return size;
	}
	return (size + (HAKIOS_K45_MID_ALIGN - 1ULL)) & ~(HAKIOS_K45_MID_ALIGN - 1ULL);
}

static inline bool HAKIOS_K45_NOFP
hakios_k45_is_small_bo(uint64_t size)
{
	return size <= HAKIOS_K45_SMALL_MAX_OBJ;
}

static inline uint64_t HAKIOS_K45_NOFP
hakios_k45_effective_kept_limit(uint32_t kept_mb_tunable, bool bucket_en)
{
	uint32_t mb = kept_mb_tunable;
	if (!bucket_en && mb == HAKIOS_K45_KEPT_MB_ON) {
		mb = HAKIOS_K45_KEPT_MB_OFF;
	}
	if (mb < 16u) {
		mb = 16u;
	} else if (mb > 512u) {
		mb = 512u;
	}
	return (uint64_t)mb << 20;
}

/*
 * Dual-tier quota split on a single `fKept[512]` array:
 *   - `bucket_en == true` (default 192 MiB):
 *       Small (`<= 1 MiB`): 320 slots / 48 MiB (clamped <= total/2 if user shrinks gpu_kept_mb)
 *       Large (`> 1 MiB`):  192 slots / 144 MiB (`total - small`)
 *     Invariant: small_slots + large_slots == 512 && small_bytes + large_bytes == total.
 *   - `bucket_en == false` (Kill-Switch):
 *       Legacy single shared pool: 384 slots / `total_limit_bytes` (default 160 MiB).
 */
static inline void HAKIOS_K45_NOFP
hakios_k45_kept_limits(bool bucket_en, uint64_t total_limit_bytes, bool is_small,
    uint32_t *out_slots, uint64_t *out_bytes)
{
	if (!bucket_en) {
		if (out_slots != NULL) {
			*out_slots = HAKIOS_K45_KEPT_SLOTS_OFF;
		}
		if (out_bytes != NULL) {
			*out_bytes = total_limit_bytes;
		}
		return;
	}
	uint64_t small_bytes = HAKIOS_K45_SMALL_MAX_BYTES;
	const uint64_t half_total = total_limit_bytes >> 1;
	if (small_bytes > half_total) {
		small_bytes = half_total;
	}
	if (is_small) {
		if (out_slots != NULL) {
			*out_slots = HAKIOS_K45_SMALL_SLOTS;
		}
		if (out_bytes != NULL) {
			*out_bytes = small_bytes;
		}
	} else {
		if (out_slots != NULL) {
			*out_slots = HAKIOS_K45_LARGE_SLOTS;
		}
		if (out_bytes != NULL) {
			*out_bytes = (total_limit_bytes > small_bytes) ? (total_limit_bytes - small_bytes) : 0ULL;
		}
	}
}

static inline bool HAKIOS_K45_NOFP
hakios_k45_tier_matches(bool bucket_en, bool want_small, uint64_t entry_size)
{
	if (!bucket_en) {
		return true;
	}
	return hakios_k45_is_small_bo(entry_size) == want_small;
}

/* R916-K45B runtime caps with Kill-Switch fallback to 128 slots / 64 MiB */
static inline uint32_t HAKIOS_K45_NOFP
hakios_k45_surf_small_cap_slots(bool small_iova_en)
{
	return small_iova_en ? HAKIOS_K45_SURF_SMALL_SLOTS_ON : HAKIOS_K45_SURF_SMALL_SLOTS_OFF;
}

static inline uint64_t HAKIOS_K45_NOFP
hakios_k45_surf_small_cap_bytes(bool small_iova_en)
{
	return small_iova_en ? HAKIOS_K45_SURF_SMALL_BYTES_ON : HAKIOS_K45_SURF_SMALL_BYTES_OFF;
}

/* R916-K45C spill-donate eligibility & idle/background predicate */
static inline bool HAKIOS_K45_NOFP
hakios_k45_spill_eligible(bool spill_en, bool gkept_en, uint64_t size, bool has_kernel)
{
	return spill_en && gkept_en && has_kernel &&
	       size >= HAKIOS_K45_SPILL_MIN_BYTES &&
	       size <= HAKIOS_K45_SPILL_MAX_BYTES;
}

static inline bool HAKIOS_K45_NOFP
hakios_k45_idle_spill_due(bool is_compositor, bool is_gpu_denied,
    uint64_t age_ticks, uint64_t grace_ticks, uint64_t idle_ticks)
{
	if (age_ticks < grace_ticks) {
		return false;
	}
	if (is_compositor) {
		return age_ticks >= idle_ticks;
	}
	return is_gpu_denied || (age_ticks >= idle_ticks);
}

/*
 * R916-REC-K1: Determine whether an update of `(gRecWantSid[0], gRecWantSid[1])`
 * should arm a one-shot non-blocking initial recording snapshot on the presenter thread.
 */
static inline bool HAKIOS_K45_NOFP
hakios_r916_rec_should_trigger_init_snap(uint32_t w0, uint32_t w1,
    uint32_t armed0, uint32_t armed1, bool init_snap_en)
{
	if (!init_snap_en) {
		return false;
	}
	if (w0 == 0u || w1 == 0u || w0 == w1) {
		return false;
	}
	if (w0 == armed0 && w1 == armed1) {
		return false;
	}
	return true;
}

#ifdef __cplusplus
}
#endif

#endif /* HAKIOS_R916_K45_BOPOOL_H */

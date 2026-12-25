#ifndef HAKIOS_R956_K62_MAXRAM_H
#define HAKIOS_R956_K62_MAXRAM_H

/*
 * R956-K62: 12 GiB Fuxi Multi-Bank Physical RAM Engine (K62M) &
 *           Big-RAM Free Page Target Governor (K62T)
 *
 * Pure integer, zero FP/SIMD, zero heap allocation, dual C11/C++17 & host-testable.
 *
 * Safety invariants (hardware-measured on 12 GiB Xiaomi 13 fuxi, SM8550):
 *   1. SM8550 SError moving hole [0x8B9D00000, 0x8C0000000) is NEVER accepted or mapped.
 *   2. Top-of-DRAM 16 MiB guard [0xAFF000000, 0xAFFFFFFFF] (protecting 0xAFFFFF000
 *      top-level reserved page) is NEVER accepted or mapped.
 *   3. All low-4 GiB hardware/UEFI/Display/DXE-Heap/TZ/TrustUI carveouts are hard-rejected.
 *   4. Independent 0 B default boot-arg kill-switches:
 *      - fuxi_extra_ram=0        -> disables ALL extra banks (fallback to contiguous main bank)
 *      - fuxi_extra_ram_low4g=0  -> disables <4 GiB extra banks (keeps high bank 0x880000000)
 *      - fuxi_free_target_mb=0   -> disables K62T big-RAM free-target scaling (stock 4000p)
 */

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(__aarch64__) && !defined(HAKIOS_K62_HOST_TEST)
#define HAKIOS_R956_K62_NOFP __attribute__((target("no-fp-armv8,no-neon"), unused))
#else
#define HAKIOS_R956_K62_NOFP __attribute__((unused))
#endif

#define HAKIOS_K62_MAX_BANKS             8u
#define HAKIOS_K62_PAGE_SHIFT            14u
#define HAKIOS_K62_PAGE_SIZE             (1ULL << HAKIOS_K62_PAGE_SHIFT)
#define HAKIOS_K62_PAGE_MASK             (HAKIOS_K62_PAGE_SIZE - 1ULL)

/* Hardcoded SM8550 12 GiB fuxi safety boundaries (verified against fuxi-live-ddr12-iomem.txt & DTS) */
#define HAKIOS_K62_LOW4G_LIMIT           0x100000000ULL
#define HAKIOS_K62_SERROR_HOLE_LO        0x8B9D00000ULL
#define HAKIOS_K62_SERROR_HOLE_HI        0x8C0000000ULL
#define HAKIOS_K62_HIGH_TOP_GUARD        0xAFF000000ULL /* 16 MiB below 0xAFFFFF000 reserved */

/* R956-K62T Big-RAM vm_page_free_target / vm_page_free_min tunables */
#define HAKIOS_K62T_MIN_RAM_MB           6144ULL        /* engage only on >= 6 GiB devices */
#define HAKIOS_K62T_DEFAULT_TARGET_MB    320ULL         /* 320 MiB target (20,480 x 16K pages) */
#define HAKIOS_K62T_MAX_TARGET_PCT       5ULL           /* hard cap <= 5% of total RAM */

struct hakios_ram_bank {
	uint64_t base;      /* inclusive 16 KiB-aligned PA */
	uint64_t end;       /* exclusive 16 KiB-aligned PA */
	uint32_t pai_base;  /* dense pv_head_table / pp_attr_table start index */
	uint32_t npages;    /* (end - base) >> 14 */
};

struct hakios_ram_map {
	uint32_t nbanks;       /* >= 1 after init; slot 0 is always main bank [gPhysBase, avail_end) */
	uint32_t total_pages;  /* sum of banks[0..nbanks-1].npages */
	uint64_t extra_bytes;  /* sum of banks[1..nbanks-1] byte sizes */
	uint32_t rejected_cnt; /* diagnostic count of rejected extra ranges */
	uint32_t skipped_low4g;/* diagnostic count of low4g ranges skipped by boot-arg */
	struct hakios_ram_bank banks[HAKIOS_K62_MAX_BANKS];
};

static inline HAKIOS_R956_K62_NOFP bool
hakios_k62_ranges_overlap(uint64_t a_lo, uint64_t a_hi, uint64_t b_lo, uint64_t b_hi)
{
	return (a_lo < b_hi) && (b_lo < a_hi);
}

/*
 * Verify that an extra RAM candidate [lo, hi) lies strictly inside a verified
 * clean fuxi 12 GiB RAM window and NEVER touches any SM8550 SError hole,
 * hardware carveout, UEFI FD/Kernel/Display/DXE-Heap region, or top guard.
 */
static inline HAKIOS_R956_K62_NOFP bool
hakios_k62_extra_range_is_safe(uint64_t lo, uint64_t hi, bool allow_low4g)
{
	if (lo >= hi) {
		return false;
	}
	if ((lo & HAKIOS_K62_PAGE_MASK) != 0ULL || (hi & HAKIOS_K62_PAGE_MASK) != 0ULL) {
		return false;
	}
	/* Absolute redline 1: SM8550 moving SError hole + sandwiched 30 MiB */
	if (hakios_k62_ranges_overlap(lo, hi, HAKIOS_K62_SERROR_HOLE_LO, HAKIOS_K62_SERROR_HOLE_HI)) {
		return false;
	}
	/* Absolute redline 2: top-of-DRAM 16 MiB guard below 0xAFFFFF000 */
	if (hi > HAKIOS_K62_HIGH_TOP_GUARD) {
		return false;
	}
	/* High-low clean bank: 0x880000000..0x8B9C00000 (924 MiB, 1 MiB below 0x8B9D00000 hole) */
	if (lo >= 0x880000000ULL && hi <= 0x8B9C00000ULL) {
		return true;
	}
	/* High main bank extension is handled by slot 0, not extra banks */
	if (lo >= HAKIOS_K62_LOW4G_LIMIT) {
		return false;
	}
	/* Low-4 GiB clean banks (strictly gated by allow_low4g) */
	if (!allow_low4g) {
		return false;
	}
	/* Verified 5 clean low-4 GiB Conv banks (0 DTS overlap, 0 driver/UEFI/DXE-Heap overlap):
	 *   LOW0: 0x82800000..0x8A800000 (128.00 MiB)
	 *   LOW1: 0xA4A84000..0xA7000000 ( 37.48 MiB, 14 KiB above dump_display@0xA4A80000)
	 *   LOW2: 0xC7CC0000..0xD4D00000 (208.25 MiB; loader excludes 64 MiB relocated payload)
	 *   LOW3: 0xE7CC0000..0xF3800000 (187.25 MiB, strictly below trust_ui_vm@0xF3800000)
	 *   LOW4: 0xFC400000..0xFF800000 ( 52.00 MiB, strictly below llcc_lpi@0xFF800000)
	 */
	if (lo >= 0x82800000ULL && hi <= 0x8A800000ULL) {
		return true;
	}
	if (lo >= 0xA4A84000ULL && hi <= 0xA7000000ULL) {
		return true;
	}
	if (lo >= 0xC7CC0000ULL && hi <= 0xD4D00000ULL) {
		return true;
	}
	if (lo >= 0xE7CC0000ULL && hi <= 0xF3800000ULL) {
		return true;
	}
	if (lo >= 0xFC400000ULL && hi <= 0xFF800000ULL) {
		return true;
	}
	return false;
}

static inline HAKIOS_R956_K62_NOFP void
hakios_ram_map_init(struct hakios_ram_map *m, uint64_t main_base, uint64_t main_size)
{
	uint32_t i;
	m->nbanks = 0u;
	m->total_pages = 0u;
	m->extra_bytes = 0ULL;
	m->rejected_cnt = 0u;
	m->skipped_low4g = 0u;
	for (i = 0u; i < HAKIOS_K62_MAX_BANKS; i++) {
		m->banks[i].base = 0ULL;
		m->banks[i].end = 0ULL;
		m->banks[i].pai_base = 0u;
		m->banks[i].npages = 0u;
	}
	uint64_t aligned_size = main_size & ~HAKIOS_K62_PAGE_MASK;
	if (aligned_size == 0ULL || (main_base & HAKIOS_K62_PAGE_MASK) != 0ULL) {
		return;
	}
	uint32_t np = (uint32_t)(aligned_size >> HAKIOS_K62_PAGE_SHIFT);
	m->banks[0].base = main_base;
	m->banks[0].end = main_base + aligned_size;
	m->banks[0].pai_base = 0u;
	m->banks[0].npages = np;
	m->nbanks = 1u;
	m->total_pages = np;
}

static inline HAKIOS_R956_K62_NOFP bool
hakios_ram_map_add_extra(struct hakios_ram_map *m, uint64_t base, uint64_t size, bool allow_low4g)
{
	if (m == NULL || m->nbanks == 0u || m->nbanks >= HAKIOS_K62_MAX_BANKS) {
		if (m != NULL) m->rejected_cnt++;
		return false;
	}
	if (size == 0ULL || base > (UINT64_MAX - size)) {
		m->rejected_cnt++;
		return false;
	}
	uint64_t end = base + size;
	if (!allow_low4g && base < HAKIOS_K62_LOW4G_LIMIT && end <= HAKIOS_K62_LOW4G_LIMIT) {
		m->skipped_low4g++;
		return false;
	}
	if (!hakios_k62_extra_range_is_safe(base, end, allow_low4g)) {
		m->rejected_cnt++;
		return false;
	}
	for (uint32_t i = 0u; i < m->nbanks; i++) {
		if (hakios_k62_ranges_overlap(base, end, m->banks[i].base, m->banks[i].end)) {
			m->rejected_cnt++;
			return false;
		}
	}
	uint64_t pages64 = size >> HAKIOS_K62_PAGE_SHIFT;
	if (pages64 == 0ULL || pages64 > (uint64_t)(UINT32_MAX - m->total_pages)) {
		m->rejected_cnt++;
		return false;
	}
	uint32_t idx = m->nbanks++;
	m->banks[idx].base = base;
	m->banks[idx].end = end;
	m->banks[idx].pai_base = m->total_pages;
	m->banks[idx].npages = (uint32_t)pages64;
	m->total_pages += (uint32_t)pages64;
	m->extra_bytes += size;
	return true;
}

/*
 * Ingest packed binary {uint64_t base, uint64_t size} array from DT /chosen/hakios-extra-ram.
 */
static inline HAKIOS_R956_K62_NOFP uint32_t
hakios_ram_map_ingest_dt_pairs(struct hakios_ram_map *m, const uint64_t *pairs,
    uint32_t byte_len, bool allow_low4g)
{
	if (m == NULL || pairs == NULL || byte_len < (2u * sizeof(uint64_t))) {
		return 0u;
	}
	uint32_t n_pairs = byte_len / (2u * (uint32_t)sizeof(uint64_t));
	uint32_t added = 0u;
	for (uint32_t i = 0u; i < n_pairs; i++) {
		uint64_t base = pairs[i * 2u];
		uint64_t size = pairs[i * 2u + 1u];
		if (hakios_ram_map_add_extra(m, base, size, allow_low4g)) {
			added++;
		}
	}
	return added;
}

/* Hot-path lookups: slot 0 (main bank) hits on the first compare for >85% of traffic */
static inline HAKIOS_R956_K62_NOFP bool
hakios_ram_map_pa_valid(const struct hakios_ram_map *m, uint64_t pa)
{
	const uint32_t n = m->nbanks;
	if (n == 0u) {
		return false;
	}
	if (pa >= m->banks[0].base && pa < m->banks[0].end) {
		return true;
	}
	for (uint32_t i = 1u; i < n; i++) {
		if (pa >= m->banks[i].base && pa < m->banks[i].end) {
			return true;
		}
	}
	return false;
}

static inline HAKIOS_R956_K62_NOFP unsigned int
hakios_ram_map_pa_index(const struct hakios_ram_map *m, uint64_t pa)
{
	const uint32_t n = m->nbanks;
	if (n > 0u && pa >= m->banks[0].base && pa < m->banks[0].end) {
		return (unsigned int)((pa - m->banks[0].base) >> HAKIOS_K62_PAGE_SHIFT);
	}
	for (uint32_t i = 1u; i < n; i++) {
		if (pa >= m->banks[i].base && pa < m->banks[i].end) {
			return (unsigned int)(m->banks[i].pai_base +
			    (uint32_t)((pa - m->banks[i].base) >> HAKIOS_K62_PAGE_SHIFT));
		}
	}
	return 0u;
}

static inline HAKIOS_R956_K62_NOFP uint64_t
hakios_ram_map_pai_to_pa(const struct hakios_ram_map *m, unsigned int pai)
{
	const uint32_t n = m->nbanks;
	if (n > 0u && pai < m->banks[0].npages) {
		return m->banks[0].base + ((uint64_t)pai << HAKIOS_K62_PAGE_SHIFT);
	}
	for (uint32_t i = 1u; i < n; i++) {
		uint32_t lo = m->banks[i].pai_base;
		uint32_t hi = lo + m->banks[i].npages;
		if (pai >= lo && pai < hi) {
			return m->banks[i].base + ((uint64_t)(pai - lo) << HAKIOS_K62_PAGE_SHIFT);
		}
	}
	return m->nbanks > 0u ? m->banks[0].base : 0ULL;
}

static inline HAKIOS_R956_K62_NOFP bool
hakios_ram_map_has_managed_page(const struct hakios_ram_map *m, uint64_t first_pa, uint64_t last_pa)
{
	if (last_pa < first_pa) {
		return false;
	}
	const uint32_t n = m->nbanks;
	for (uint32_t i = 0u; i < n; i++) {
		if (first_pa < m->banks[i].end && last_pa >= m->banks[i].base) {
			return true;
		}
	}
	return false;
}

/*
 * R956-K62T: Big-RAM free-page target scaling (eliminates 54~93 MB free cliffs & 99% HUD).
 * target_mb_arg == 0 -> exact stock XNU behavior (0 B kill-switch).
 */
static inline HAKIOS_R956_K62_NOFP void
hakios_r956_k62_compute_free_targets(uint64_t total_pages, uint32_t reserved_pages,
    uint32_t stock_min, uint32_t stock_target, uint32_t target_mb_arg,
    uint32_t *out_min, uint32_t *out_target)
{
	uint32_t res_min = stock_min;
	uint32_t res_tgt = stock_target;
	const uint64_t total_mb = (total_pages << HAKIOS_K62_PAGE_SHIFT) >> 20;

	if (target_mb_arg != 0u && total_mb >= HAKIOS_K62T_MIN_RAM_MB) {
		uint64_t want_pages = ((uint64_t)target_mb_arg << 20) >> HAKIOS_K62_PAGE_SHIFT;
		uint64_t max_pages = (total_pages * HAKIOS_K62T_MAX_TARGET_PCT) / 100ULL;
		if (want_pages > max_pages) {
			want_pages = max_pages;
		}
		if (want_pages > (uint64_t)reserved_pages + 64ULL && want_pages > (uint64_t)stock_target) {
			uint64_t new_tgt = want_pages;
			uint64_t new_min = (new_tgt * 7ULL) / 10ULL;
			if (new_min < (uint64_t)stock_min) {
				new_min = stock_min;
			}
			if (new_min + 5ULL > new_tgt) {
				new_min = new_tgt - 5ULL;
			}
			res_tgt = (uint32_t)new_tgt;
			res_min = (uint32_t)new_min;
		}
	}
	if (out_min != NULL) {
		*out_min = res_min;
	}
	if (out_target != NULL) {
		*out_target = res_tgt;
	}
}

#ifdef __cplusplus
}
#endif

#endif /* HAKIOS_R956_K62_MAXRAM_H */

/* Physical limits for fuxi and the EFI memory-map window selector. */
#ifndef XNULOADER_MEMORY_WINDOW_H
#define XNULOADER_MEMORY_WINDOW_H

#include "efi.h"

/* Common to both fuxi DDR variants; excludes the holes below and the
 * Android reservations near the top of the 12 GiB variant's DRAM. */
#define FUXI_RAM_LO 0x8c0000000ULL
#ifdef HAKIOS_FUXI_DDR12
/* 小米 13 12GB 实测 iomem 连续 RAM 0x8c0000000..0xaffffefff，顶部首个保留区在 0xaea700000，取 0xae8000000 留足 39MB 安全缓冲 */
#define FUXI_RAM_HI 0xae8000000ULL
#else
#define FUXI_RAM_HI 0xa00000000ULL
#endif

struct memory_window {
	uint64_t base, size;
};

static inline int
memory_map_shape(uint64_t bytes, uint64_t stride)
{
	return stride >= sizeof(efi_memory_descriptor) && !(stride & 7) && bytes % stride == 0;
}

static inline void
consider_window(struct memory_window *best, uint64_t lo, uint64_t hi, uint64_t align)
{
	if (lo > UINT64_MAX - (align - 1)) {
		return;
	}
	lo = (lo + align - 1) & ~(align - 1);
	hi &= ~(align - 1);
	if (hi > lo && hi - lo > best->size) {
		best->base = lo;
		best->size = hi - lo;
	}
}

/* All ranges are half-open. The caller must own any range before writing. */
static inline struct memory_window
memory_window(const void *map, uint64_t bytes, uint64_t stride,
    uint64_t min, uint64_t max, uint64_t align, uint64_t avoid_lo, uint64_t avoid_hi)
{
	struct memory_window best = { 0, 0 };
	if (!memory_map_shape(bytes, stride) || !align || (align & (align - 1))) {
		return best;
	}
	for (uint64_t off = 0; off < bytes; off += stride) {
		const efi_memory_descriptor *d = (const void *)((const uint8_t *)map + off);
		if (d->type != EfiConventionalMemory || d->pages > ((UINT64_MAX - d->phys_start) >> 12)) {
			continue;
		}
		uint64_t lo = d->phys_start, hi = lo + (d->pages << 12);
		if (lo < min) {
			lo = min;
		}
		if (hi > max) {
			hi = max;
		}
		if (hi <= lo) {
			continue;
		}
		if (avoid_lo < avoid_hi && lo < avoid_hi && hi > avoid_lo) {
			if (lo < avoid_lo) {
				consider_window(&best, lo, avoid_lo, align);
			}
			if (hi > avoid_hi) {
				consider_window(&best, avoid_hi, hi, align);
			}
		} else {
			consider_window(&best, lo, hi, align);
		}
	}
	return best;
}

#endif

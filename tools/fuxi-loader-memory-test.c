#include <assert.h>
#include <stdio.h>

#include "../xnuloader/memory_window.h"

#define MIB (1ULL << 20)

struct padded_descriptor {
	efi_memory_descriptor d;
	uint64_t padding;
};

static struct padded_descriptor
descriptor(unsigned type, uint64_t start, uint64_t size)
{
	return (struct padded_descriptor){ .d = { .type = type, .phys_start = start, .pages = size >> 12 } };
}

static void
check(struct memory_window got, uint64_t base, uint64_t size)
{
	assert(got.base == base);
	assert(got.size == size);
}

int
main(void)
{
	const uint64_t lo = FUXI_RAM_LO, hi = FUXI_RAM_HI;
	const uint64_t boot_align = 32 * MIB, payload_align = 16 * 1024;
	const uint64_t stride = sizeof(struct padded_descriptor);
	struct padded_descriptor map[] = {
		descriptor(EfiConventionalMemory, 0x80000000, 6ULL << 30),
		descriptor(EfiConventionalMemory, lo + 0x1000, hi - lo + MIB - 0x1000),
		descriptor(EfiLoaderData, hi + 16 * MIB, 128 * MIB),
	};
	check(memory_window(map, sizeof(map), stride, lo, hi, payload_align, 0, 0),
	    lo + payload_align, hi - lo - payload_align);
	check(memory_window(map, sizeof(map), stride, lo, hi, boot_align, hi - 64 * MIB, hi),
	    lo + boot_align, hi - lo - 96 * MIB);

	map[1] = descriptor(EfiLoaderData, lo, hi - lo);
	check(memory_window(map, sizeof(map), stride, lo, hi, boot_align, 0, 0), 0, 0);

	/* Both pieces must be rounded before comparing their capacities. */
	map[1] = descriptor(EfiConventionalMemory, lo + MIB, 159 * MIB);
	check(memory_window(map, sizeof(map), stride, lo, hi, boot_align, lo + 81 * MIB, lo + 82 * MIB),
	    lo + 96 * MIB, 64 * MIB);

	/* An allocation that crosses a boundary from below must be clipped. */
	map[1] = descriptor(EfiConventionalMemory, lo - 32 * MIB, 96 * MIB);
	check(memory_window(map, sizeof(map), stride, lo, hi, boot_align, lo - MIB, lo + MIB),
	    lo + 32 * MIB, 32 * MIB);
	check(memory_window(map, sizeof(map), stride, lo, hi, boot_align, lo - MIB, hi + MIB), 0, 0);

	map[1] = descriptor(EfiConventionalMemory, UINT64_MAX - 0xfff, 0x2000);
	check(memory_window(map + 1, stride, stride, 0, UINT64_MAX, 0x1000, 0, 0), 0, 0);
	check(memory_window(map, sizeof(map) - 1, stride, 0, hi, 0x1000, 0, 0), 0, 0);
	check(memory_window(map, sizeof(map), 0, 0, hi, 0x1000, 0, 0), 0, 0);
	check(memory_window(map, sizeof(map), 41, 0, hi, 0x1000, 0, 0), 0, 0);
	check(memory_window(map, sizeof(map), stride, 0, hi, 0x3000, 0, 0), 0, 0);

	map[0] = descriptor(EfiConventionalMemory, 0x40000000, 6ULL << 30);
	check(memory_window(map, stride, stride, 0, UINT64_MAX, boot_align, 0xf0000000, 0xf4000000),
	    0xf4000000, 0xcc000000);
	puts("Fuxi DDR / EFI memory-map selector: all cases passed");
	return 0;
}

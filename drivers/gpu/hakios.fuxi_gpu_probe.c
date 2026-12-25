/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Fuxi GPU clock and power snapshot. Register definitions follow the pinned
 * SM8550 GCC/GPUCC descriptions and GpuPowerBoard.h from UniXNU-sheng. */
#include <vm/memory_types.h>
#include <pexpert/pexpert.h>
#include <sys/systm.h>

extern vm_offset_t ml_io_map_unmappable(vm_offset_t phys_addr, vm_size_t size, unsigned int flags);
extern void ml_io_unmap(vm_offset_t addr, vm_size_t size);

void hakios_fuxi_gpu_probe(void);

static uint32_t
read_reg(vm_offset_t base, uint32_t offset)
{
	return *(volatile uint32_t *)(base + offset);
}

void
hakios_fuxi_gpu_probe(void)
{
	uint32_t enabled = 0;
	if (!PE_parse_boot_argn("fuxi_gpu_probe", &enabled, sizeof(enabled)) || enabled != 1) {
		return;
	}

	/* Match XNU arm64's 16 KiB page boundaries on map and unmap. */
	const vm_size_t gcc_size = 0x4000;
	vm_offset_t gcc = ml_io_map_unmappable(0x00170000, gcc_size, VM_WIMG_IO);
	if (!gcc) {
		printf("fuxi-gpu: GCC map failed\n");
		return;
	}
	uint32_t cfg = read_reg(gcc, 0x1004);
	uint32_t memnoc = read_reg(gcc, 0x1010);
	uint32_t dvm = read_reg(gcc, 0x1018);
	ml_io_unmap(gcc, gcc_size);
	printf("fuxi-gpu: GCC cfg_ahb=%#x memnoc=%#x dvm=%#x\n", cfg, memnoc, dvm);
	if (cfg == UINT32_MAX || (cfg & 1u) == 0) {
		printf("fuxi-gpu: GPUCC skipped, cfg_ahb unavailable\n");
		return;
	}

	const vm_size_t gpucc_size = 0xc000;
	vm_offset_t gpucc = ml_io_map_unmappable(0x03d90000, gpucc_size, VM_WIMG_IO);
	if (!gpucc) {
		printf("fuxi-gpu: GPUCC map failed\n");
		return;
	}
	uint32_t cx = read_reg(gpucc, 0x9108);
	uint32_t gx = read_reg(gpucc, 0x905c);
	uint32_t ahb = read_reg(gpucc, 0x911c);
	uint32_t smmu = read_reg(gpucc, 0x7000);
	uint32_t gmu = read_reg(gpucc, 0x913c);
	ml_io_unmap(gpucc, gpucc_size);
	printf("fuxi-gpu: GPUCC cx=%#x gx=%#x ahb=%#x smmu=%#x gmu=%#x\n", cx, gx, ahb, smmu, gmu);
}

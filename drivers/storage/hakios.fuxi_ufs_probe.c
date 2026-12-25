/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Fuxi (Xiaomi 13, SM8550) UFS storage: read-only diagnostic probe (fuxi_ufs_probe=1).
 *
 * Reads SM8550 GCC UFS PHY GDSC/reset/branch clocks (drivers/clk/qcom/gcc-sm8550.c, Linux 7.0.14)
 * and apps_smmu (0x15000000) global SMR/S2CR/CBAR/CBA2R entries for stream 0x60.
 *   fuxi_ufs_probe=1: GCC UFS clocks/GDSC/BCR + apps_smmu global stream 0x60 match (no CB bank or UFSHCI read).
 *   fuxi_ufs_probe=2: if GCC_UFS_PHY_AHB has HW_CTL (bit 1) gating CLK_OFF, temporarily clears HW_CTL,
 *     polls for CLK_OFF == 0, reads UFSHCI 0x01d84000 operational regs if ready, then restores AHB HW_CTL.
 * Writes nothing to UFS controller or flash.
 */
#include <kern/clock.h>
#include <vm/memory_types.h>
#include <pexpert/pexpert.h>
#include <sys/systm.h>

extern vm_offset_t ml_io_map_unmappable(vm_offset_t phys_addr, vm_size_t size, unsigned int flags);
extern void ml_io_unmap(vm_offset_t addr, vm_size_t size);

void hakios_fuxi_ufs_probe(void);

#define UFS_PAGE_16K            0x4000u

/* SM8550 GCC (0x00100000): UFS PHY registers lie at 0x77000..0x770f0 and 0x9e000 */
#define GCC_UFS_PAGE_PHYS       0x00174000u
#define GCC_UFS_OFF(reg)        ((reg) - 0x74000u)
#define GCC_UFS_PHY_BCR         0x77000u
#define GCC_UFS_PHY_GDSCR       0x77004u
#define GCC_UFS_PHY_AXI         0x77018u
#define GCC_UFS_PHY_AHB         0x77024u
#define GCC_UFS_PHY_TX0         0x77028u
#define GCC_UFS_PHY_RX0         0x7702cu
#define GCC_UFS_PHY_UNIPRO      0x77068u
#define GCC_UFS_PHY_ICE         0x77074u
#define GCC_UFS_PHY_AUX         0x770b0u
#define GCC_UFS_PHY_RX1         0x770ccu
#define GCC_AGGRE_UFS_AXI       0x770e4u
#define GCC_UFS_MEM_PAGE_PHYS   0x0019c000u
#define GCC_UFS_MEM_GDSCR_OFF   0x2000u         /* 0x9e000 - 0x9c000 */

#define APPS_SMMU_PHYS          0x15000000u
#define UFSHC_SMMU_SID          0x60u
#define UFSHC_PHYS              0x01d84000u

static uint32_t
ufs_rd(vm_offset_t base, uint32_t off)
{
	return *(volatile uint32_t *)(base + off);
}

static void
ufs_wr(vm_offset_t base, uint32_t off, uint32_t val)
{
	__asm__ volatile ("dsb sy" ::: "memory");
	*(volatile uint32_t *)(base + off) = val;
	__asm__ volatile ("dsb sy" ::: "memory");
}

static void
ufs_probe_smmu(void)
{
	static const char *const kinds[] = { "translate", "BYPASS", "fault", "reserved" };
	vm_offset_t s = ml_io_map_unmappable(APPS_SMMU_PHYS, UFS_PAGE_16K, VM_WIMG_IO);
	uint32_t scr0, idr0, idr1, matches, wide, covering = 0;

	if (!s) {
		printf("fuxi-ufs: apps_smmu map failed\n");
		return;
	}
	scr0 = ufs_rd(s, 0x000u);
	idr0 = ufs_rd(s, 0x020u);
	idr1 = ufs_rd(s, 0x024u);
	matches = idr0 & 0xffu;
	wide = scr0 & (1u << 3);
	printf("fuxi-ufs: smmu scr0=%#x idr0=%#x idr1=%#x matches=%u unmatched=%s\n",
	    scr0, idr0, idr1, matches, (scr0 & (1u << 10)) ? "FAULT" : "bypass");
	for (uint32_t n = 0; n < matches && n < 0x100u; n++) {
		uint32_t smr = ufs_rd(s, 0x800u + 4u * n);
		uint32_t s2cr = ufs_rd(s, 0xc00u + 4u * n);
		uint32_t valid = wide ? (s2cr & (1u << 10)) : (smr >> 31);
		uint32_t id = smr & (wide ? 0xffffu : 0x7fffu);
		uint32_t mask = (smr >> 16) & (wide ? 0xffffu : 0x7fffu);

		if (!valid || ((id ^ UFSHC_SMMU_SID) & ~mask) != 0) {
			continue;
		}
		covering++;
		uint32_t type = (s2cr >> 16) & 3u;
		uint32_t cb = s2cr & 0xffu;
		uint32_t cbar = ufs_rd(s, 0x1000u + 4u * cb);
		uint32_t cba2r = ufs_rd(s, 0x1800u + 4u * cb);
		printf("fuxi-ufs: smmu smr%u=%#x (id=%#x mask=%#x) s2cr=%#x (%s cb=%u cbar=%#x cba2r=%#x)\n",
		    n, smr, id, mask, s2cr, kinds[type], cb, cbar, cba2r);
	}
	if (covering == 0) {
		printf("fuxi-ufs: smmu no entry matches SID %#x\n", UFSHC_SMMU_SID);
	}
	ml_io_unmap(s, UFS_PAGE_16K);
}

void
hakios_fuxi_ufs_probe(void)
{
	uint32_t enabled = 0;

	if (!PE_parse_boot_argn("fuxi_ufs_probe", &enabled, sizeof(enabled)) || enabled < 1 || enabled > 2) {
		return;
	}

	vm_offset_t gcc = ml_io_map_unmappable(GCC_UFS_PAGE_PHYS, UFS_PAGE_16K, VM_WIMG_IO);
	vm_offset_t mem = ml_io_map_unmappable(GCC_UFS_MEM_PAGE_PHYS, UFS_PAGE_16K, VM_WIMG_IO);
	if (!gcc || !mem) {
		if (gcc) {
			ml_io_unmap(gcc, UFS_PAGE_16K);
		}
		if (mem) {
			ml_io_unmap(mem, UFS_PAGE_16K);
		}
		printf("fuxi-ufs: GCC map failed\n");
		return;
	}

	uint32_t bcr = ufs_rd(gcc, GCC_UFS_OFF(GCC_UFS_PHY_BCR));
	uint32_t gdsc = ufs_rd(gcc, GCC_UFS_OFF(GCC_UFS_PHY_GDSCR));
	uint32_t mem_gdsc = ufs_rd(mem, GCC_UFS_MEM_GDSCR_OFF);
	uint32_t axi = ufs_rd(gcc, GCC_UFS_OFF(GCC_UFS_PHY_AXI));
	uint32_t ahb = ufs_rd(gcc, GCC_UFS_OFF(GCC_UFS_PHY_AHB));
	uint32_t tx0 = ufs_rd(gcc, GCC_UFS_OFF(GCC_UFS_PHY_TX0));
	uint32_t rx0 = ufs_rd(gcc, GCC_UFS_OFF(GCC_UFS_PHY_RX0));
	uint32_t rx1 = ufs_rd(gcc, GCC_UFS_OFF(GCC_UFS_PHY_RX1));
	uint32_t unipro = ufs_rd(gcc, GCC_UFS_OFF(GCC_UFS_PHY_UNIPRO));
	uint32_t ice = ufs_rd(gcc, GCC_UFS_OFF(GCC_UFS_PHY_ICE));
	uint32_t aux = ufs_rd(gcc, GCC_UFS_OFF(GCC_UFS_PHY_AUX));
	uint32_t aggre = ufs_rd(gcc, GCC_UFS_OFF(GCC_AGGRE_UFS_AXI));
	uint32_t ahb_probe = ahb;
	bool ahb_ungated = false;

	if (enabled >= 2 && ahb != UINT32_MAX && (ahb & (1u << 31)) != 0 && (ahb & 0x3u) == 0x3u) {
		ufs_wr(gcc, GCC_UFS_OFF(GCC_UFS_PHY_AHB), ahb & ~(1u << 1));
		ahb_ungated = true;
		for (unsigned us = 0; us < 2000; us++) {
			ahb_probe = ufs_rd(gcc, GCC_UFS_OFF(GCC_UFS_PHY_AHB));
			if ((ahb_probe & (1u << 31)) == 0) {
				break;
			}
			delay_for_interval(1, NSEC_PER_USEC);
		}
		printf("fuxi-ufs: ahb ungate %#x -> %#x\n", ahb, ahb_probe);
	}

	printf("fuxi-ufs: gcc bcr=%#x gdsc=%#x mem_gdsc=%#x ahb=%#x axi=%#x aggre=%#x unipro=%#x ice=%#x aux=%#x tx0=%#x rx0=%#x rx1=%#x\n",
	    bcr, gdsc, mem_gdsc, ahb_probe, axi, aggre, unipro, ice, aux, tx0, rx0, rx1);

	ufs_probe_smmu();

	/* Every SM8550 clock branch must have CBCR_CLK_OFF (bit 31) == 0, both GDSCs PWR_ON (bit 31) == 1, and BCR_ARES == 0. */
	bool hc_ready = (gdsc != UINT32_MAX && (gdsc & (1u << 31)) != 0) &&
	    (mem_gdsc != UINT32_MAX && (mem_gdsc & (1u << 31)) != 0) &&
	    (bcr != UINT32_MAX && (bcr & 1u) == 0) &&
	    (ahb_probe != UINT32_MAX && (ahb_probe & (1u << 31)) == 0) &&
	    (axi != UINT32_MAX && (axi & (1u << 31)) == 0) &&
	    (aggre != UINT32_MAX && (aggre & (1u << 31)) == 0);
	if (enabled < 2 || !hc_ready) {
		printf("fuxi-ufs: controller skipped (stage=%u ready=%d gdsc=%#x mem_gdsc=%#x bcr=%#x ahb=%#x axi=%#x aggre=%#x)\n",
		    enabled, hc_ready ? 1 : 0, gdsc, mem_gdsc, bcr, ahb_probe, axi, aggre);
		if (ahb_ungated) {
			ufs_wr(gcc, GCC_UFS_OFF(GCC_UFS_PHY_AHB), ahb);
		}
		ml_io_unmap(gcc, UFS_PAGE_16K);
		ml_io_unmap(mem, UFS_PAGE_16K);
		return;
	}

	vm_offset_t hc = ml_io_map_unmappable(UFSHC_PHYS, UFS_PAGE_16K, VM_WIMG_IO);
	if (!hc) {
		if (ahb_ungated) {
			ufs_wr(gcc, GCC_UFS_OFF(GCC_UFS_PHY_AHB), ahb);
		}
		ml_io_unmap(gcc, UFS_PAGE_16K);
		ml_io_unmap(mem, UFS_PAGE_16K);
		printf("fuxi-ufs: controller map failed\n");
		return;
	}
	uint32_t cap = ufs_rd(hc, 0x00u);
	uint32_t ver = ufs_rd(hc, 0x08u);
	uint32_t hcddid = ufs_rd(hc, 0x10u);
	uint32_t hcpmid = ufs_rd(hc, 0x14u);
	uint32_t ahit = ufs_rd(hc, 0x18u);
	uint32_t is = ufs_rd(hc, 0x20u);
	uint32_t ie = ufs_rd(hc, 0x24u);
	uint32_t hcs = ufs_rd(hc, 0x30u);
	uint32_t hce = ufs_rd(hc, 0x34u);
	uint32_t iacr = ufs_rd(hc, 0x4cu);
	uint32_t lba = ufs_rd(hc, 0x50u);
	uint32_t lbau = ufs_rd(hc, 0x54u);
	uint32_t dbr = ufs_rd(hc, 0x58u);
	uint32_t rsr = ufs_rd(hc, 0x60u);
	uint32_t cnr = ufs_rd(hc, 0x64u);
	uint32_t mba = ufs_rd(hc, 0x70u);
	uint32_t mbau = ufs_rd(hc, 0x74u);
	uint32_t mdbr = ufs_rd(hc, 0x78u);
	uint32_t mrsr = ufs_rd(hc, 0x80u);
	ml_io_unmap(hc, UFS_PAGE_16K);
	if (ahb_ungated) {
		ufs_wr(gcc, GCC_UFS_OFF(GCC_UFS_PHY_AHB), ahb);
	}
	ml_io_unmap(gcc, UFS_PAGE_16K);
	ml_io_unmap(mem, UFS_PAGE_16K);

	printf("fuxi-ufs: hc CAP=%#x VER=%#x HCE=%#x HCS=%#x IS=%#x IE=%#x AHIT=%#x IACR=%#x HCDDID=%#x HCPMID=%#x\n",
	    cap, ver, hce, hcs, is, ie, ahit, iacr, hcddid, hcpmid);
	printf("fuxi-ufs: utrl=%#x:%08x rsr=%#x dbr=%#x cnr=%#x utmrl=%#x:%08x mrsr=%#x mdbr=%#x\n",
	    lbau, lba, rsr, dbr, cnr, mbau, mba, mrsr, mdbr);
}

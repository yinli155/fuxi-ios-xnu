/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * A temporary, translated DMA domain for Fuxi's SPI4 stream. Register
 * layout follows ARM SMMUv2 and the HakiOS Wi-Fi driver's context setup.
 * Only the two transfer pages are visible to the serial engine.
 */
#ifndef HAKIOS_FUXI_TOUCH_DMA_H
#define HAKIOS_FUXI_TOUCH_DMA_H

#include <vm/vm_kern.h>
#include <vm/pmap.h>

extern uint64_t kvtophys(vm_offset_t va);

#define FUXI_DMA_PAGE 4096u
#define FUXI_DMA_SIZE (5 * FUXI_DMA_PAGE)
#define FUXI_DMA_IOVA 0x200000u
#define SMMU_MATCH(n) (0x800u + 4 * (n))
#define SMMU_ROUTE(n) (0xc00u + 4 * (n))
#define SMMU_CB_CTL 0x00u
#define SMMU_CB_TCR2 0x10u
#define SMMU_CB_TTBR0 0x20u
#define SMMU_CB_TCR 0x30u
#define SMMU_CB_MAIR0 0x38u
#define SMMU_CB_FSR 0x58u
#define SMMU_CB_TLBIASID 0x610u
#define SMMU_CB_TLBSYNC 0x7f0u
#define SMMU_CB_TLBSTATUS 0x7f4u

struct fuxi_dma {
	void *smmu;
	void *context;
	vm_offset_t memory;
	uint32_t match, bank;
	uint32_t saved_smr, saved_s2cr;
	uint32_t cbar, cba2r, saved_cbar, saved_cba2r;
	uint32_t saved_regs[6];
	const char *stage;
	bool touched, routed;
};

static const uint32_t fuxi_context_regs[] = {
	SMMU_CB_CTL, SMMU_CB_TCR2, SMMU_CB_TTBR0, SMMU_CB_TTBR0 + 4, SMMU_CB_TCR, SMMU_CB_MAIR0,
};

static void
smmu_write(void *base, uint32_t offset, uint32_t value)
{
	uintptr_t address = (uintptr_t)base + offset;
	/* Qualcomm firmware expects a general register for emulated stores. */
	__asm__ volatile("str %w0, [%1]\n\tdsb sy" :: "r"(value), "r"(address) : "memory");
}

static void
dma_cache(void *buffer, size_t bytes, unsigned operation)
{
	uint64_t ctr;
	__asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
	uintptr_t line = 4u << ((ctr >> 16) & 15u);
	uintptr_t end = (uintptr_t)buffer + bytes;
	for (uintptr_t address = (uintptr_t)buffer & ~(line - 1); address < end; address += line) {
		if (operation == 0) {
			__asm__ volatile("dc cvac, %0" :: "r"(address) : "memory");
		} else if (operation == 1) {
			__asm__ volatile("dc civac, %0" :: "r"(address) : "memory");
		} else {
			__asm__ volatile("dc ivac, %0" :: "r"(address) : "memory");
		}
	}
	__asm__ volatile("dsb sy" ::: "memory");
}

static void dma_clean(void *ctx, void *p, size_t n) { (void)ctx; dma_cache(p, n, 0); }
static void dma_clean_inval(void *ctx, void *p, size_t n) { (void)ctx; dma_cache(p, n, 1); }
static void dma_inval(void *ctx, void *p, size_t n) { (void)ctx; dma_cache(p, n, 2); }

static bool
dma_sync(struct fuxi_dma *d)
{
	smmu_write(d->context, SMMU_CB_TLBIASID, d->bank + 1);
	smmu_write(d->context, SMMU_CB_TLBSYNC, 0);
	return wait_for(d->context, SMMU_CB_TLBSTATUS, 1, 0, 1000);
}

static bool
dma_context(struct fuxi_dma *d)
{
	void *smmu = d->smmu;
	uint32_t id0 = mmio_read(smmu, 0x20), id1 = mmio_read(smmu, 0x24), id2 = mmio_read(smmu, 0x28);
	uint32_t pages = 2u << ((id1 >> 28) & 7u);
	uint32_t banks = id1 & 255u, groups = id0 & 255u;
	bool in_use[256] = {0};

	d->stage = "SMMU geometry";
	if ((mmio_read(smmu, 0x0) & 9u) || !(id0 & (1u << 30)) || !(id0 & (1u << 27)) ||
	    !(id2 & (1u << 12)) || ((id2 >> 4) & 15u) < 1 || ((id2 >> 8) & 15u) < 1 ||
	    (id1 >> 31) || groups == 0 || groups > 128 || banks < 2 ||
	    (pages + banks) * FUXI_DMA_PAGE > TB_APPS_SMMU_SIZE) {
		printf("fuxi-touch: SMMU IDR0=%#x IDR1=%#x IDR2=%#x\n", id0, id1, id2);
		return false;
	}
	d->stage = "free stream and unused context";
	d->match = UINT32_MAX;
	for (uint32_t i = 0; i < groups; i++) {
		uint32_t match = mmio_read(smmu, SMMU_MATCH(i));
		if (match >> 31) {
			uint32_t mask = (match >> 16) & 0x7fffu;
			if (((match ^ FTB_QUP_SMMU_SID) & 0xffffu & ~mask) == 0) {
				d->stage = "SPI4 stream already assigned";
				return false;
			}
			in_use[mmio_read(smmu, SMMU_ROUTE(i)) & 255u] = true;
		} else if (d->match == UINT32_MAX) {
			d->match = i;
			d->saved_smr = match;
			d->saved_s2cr = mmio_read(smmu, SMMU_ROUTE(i));
		}
	}
	if (d->match == UINT32_MAX) {
		return false;
	}
	/* The final bank is reserved by the board's firmware. */
	for (uint32_t i = (id1 >> 16) & 255u; i + 1 < banks; i++) {
		void *context = (void *)((uintptr_t)smmu + (pages + i) * FUXI_DMA_PAGE);
		if (!in_use[i] && !(mmio_read(context, SMMU_CB_CTL) & 1u)) {
			d->context = context;
			d->bank = i;
			d->cbar = 0x1000u + 4 * i;
			d->cba2r = 0x1800u + 4 * i;
			return true;
		}
	}
	return false;
}

static bool
fuxi_dma_open(struct fuxi_dma *d, struct geni_spi *engine)
{
	d->stage = "SMMU register map";
	d->smmu = (void *)ml_io_map(TB_APPS_SMMU_BASE, TB_APPS_SMMU_SIZE);
	if (!d->smmu || !dma_context(d)) {
		return false;
	}
	d->stage = "DMA page allocation";
	if (kmem_alloc_contig(kernel_map, &d->memory, round_page(FUXI_DMA_SIZE), PAGE_MASK, 0, 0,
	    KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		return false;
	}
	uint64_t pa = kvtophys(d->memory);
	if (!pa || pa + FUXI_DMA_SIZE > (1ULL << 36)) {
		return false;
	}
	uint64_t *l1 = (void *)d->memory;
	uint64_t *l2 = (void *)(d->memory + FUXI_DMA_PAGE);
	uint64_t *l3 = (void *)(d->memory + 2 * FUXI_DMA_PAGE);
	l1[0] = (pa + FUXI_DMA_PAGE) | 3;
	l2[FUXI_DMA_IOVA >> 21] = (pa + 2 * FUXI_DMA_PAGE) | 3;
	const uint64_t pte = 3 | (1u << 10) | (3u << 8) | (1u << 6);
	l3[0] = (pa + 3 * FUXI_DMA_PAGE) | pte | (1u << 7); /* TX, read access */
	l3[1] = (pa + 4 * FUXI_DMA_PAGE) | pte;             /* RX, write access */
	dma_cache((void *)d->memory, 3 * FUXI_DMA_PAGE, 0);

	d->saved_cbar = mmio_read(d->smmu, d->cbar);
	d->saved_cba2r = mmio_read(d->smmu, d->cba2r);
	for (unsigned i = 0; i < sizeof(fuxi_context_regs) / sizeof(*fuxi_context_regs); i++) {
		d->saved_regs[i] = mmio_read(d->context, fuxi_context_regs[i]);
	}
	d->touched = true;
	d->stage = "context register verification";
	smmu_write(d->smmu, d->cbar, 0x1f300);
	smmu_write(d->smmu, d->cba2r, 1);
	smmu_write(d->context, SMMU_CB_TCR2, 1u | (1u << 4) | (7u << 15));
	smmu_write(d->context, SMMU_CB_TTBR0, (uint32_t)pa);
	smmu_write(d->context, SMMU_CB_TTBR0 + 4, (uint32_t)(pa >> 32) | ((d->bank + 1) << 16));
	smmu_write(d->context, SMMU_CB_TCR, 28u | (1u << 8) | (1u << 10) | (3u << 12) | (1u << 23));
	smmu_write(d->context, SMMU_CB_MAIR0, 0x44);
	if (!dma_sync(d) || mmio_read(d->context, SMMU_CB_TTBR0) != (uint32_t)pa ||
	    mmio_read(d->smmu, d->cbar) != 0x1f300 || mmio_read(d->smmu, d->cba2r) != 1) {
		return false;
	}
	smmu_write(d->context, SMMU_CB_CTL, 0x1127);
	if (!(mmio_read(d->context, SMMU_CB_CTL) & 1u)) {
		return false;
	}
	d->routed = true;
	d->stage = "SPI4 stream readback";
	smmu_write(d->smmu, SMMU_ROUTE(d->match), d->bank);
	smmu_write(d->smmu, SMMU_MATCH(d->match), 0x80000000u | FTB_QUP_SMMU_SID);
	if (mmio_read(d->smmu, SMMU_ROUTE(d->match)) != d->bank ||
	    mmio_read(d->smmu, SMMU_MATCH(d->match)) != (0x80000000u | FTB_QUP_SMMU_SID)) {
		return false;
	}
	engine->dma = (struct geni_dma){
		.clean = dma_clean, .clean_inval = dma_clean_inval, .inval = dma_inval,
		.tx_virt = (void *)(d->memory + 3 * FUXI_DMA_PAGE),
		.rx_virt = (void *)(d->memory + 4 * FUXI_DMA_PAGE),
		.tx_phys = FUXI_DMA_IOVA, .rx_phys = FUXI_DMA_IOVA + FUXI_DMA_PAGE,
		.size = FUXI_DMA_PAGE,
	};
	engine->use_dma = 1;
	return true;
}

static bool
fuxi_dma_close(struct fuxi_dma *d, bool idle, bool free_pages)
{
	if (!d->memory) {
		return true;
	}
	if (!idle) {
		/* Keep both mappings and their pages until the one-shot reset. */
		return false;
	}
	if (d->routed) {
		smmu_write(d->smmu, SMMU_MATCH(d->match), d->saved_smr);
		smmu_write(d->smmu, SMMU_ROUTE(d->match), d->saved_s2cr);
		if (mmio_read(d->smmu, SMMU_MATCH(d->match)) != d->saved_smr ||
		    mmio_read(d->smmu, SMMU_ROUTE(d->match)) != d->saved_s2cr) {
			return false;
		}
	}
	if (d->touched) {
		smmu_write(d->context, SMMU_CB_CTL, 0);
		if ((mmio_read(d->context, SMMU_CB_CTL) & 1) || !dma_sync(d)) {
			return false;
		}
		for (unsigned i = 1; i < sizeof(fuxi_context_regs) / sizeof(*fuxi_context_regs); i++) {
			smmu_write(d->context, fuxi_context_regs[i], d->saved_regs[i]);
		}
		smmu_write(d->smmu, d->cbar, d->saved_cbar);
		smmu_write(d->smmu, d->cba2r, d->saved_cba2r);
		smmu_write(d->context, SMMU_CB_CTL, d->saved_regs[0]);
	}
	if (free_pages) {
		kmem_free(kernel_map, d->memory, round_page(FUXI_DMA_SIZE));
	}
	return true;
}
#endif

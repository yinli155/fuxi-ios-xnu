/*
 * hakios.fuxi_pcie.c - PCIe 0 bring-up for fuxi (SM8550, WCN7850 on PCIe 0).
 * Boot-arg fuxi_pcie=N runs stages 1..N (FACTS.md "STAGE PLAN"); 0 or absent
 * does nothing at all. Any failure, and the end of every run below stage 6,
 * tears down in reverse order. A failing stage undoes its own partial work.
 * Shared rails are never voted off.
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <libkern/libkern.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <sys/systm.h>
#include <vm/memory_types.h>
#include <vm/vm_kern.h>
#include <vm/pmap.h>
#include "hakios.fuxi_rpmh.h"
#include "hakios.fuxi_wifi_power.h"
#include "hakios.fuxi_pcie.h"
#include "hakios_r954_k57_io_display.h"
#include "hakios_r957_k63_subwatt.h"
extern lck_mtx_t hakios_rsc_lock;
static uint32_t fxp_sn7_dark_word;

extern vm_offset_t ml_io_map_unmappable(vm_offset_t phys_addr, vm_size_t size, unsigned int flags);
extern void ml_io_unmap(vm_offset_t addr, vm_size_t size);
extern void loader_log_line(const char *line);

/*
 * XNU ARM64 runs 16 KiB VM pages: io_map() truncates phys_addr down to 16 KiB
 * and returns (va + (phys_addr & 0x3fff)), whereas ml_io_unmap() passes (va, size)
 * straight into pmap_remove() and panics in write_pte_fast if unaligned.
 */
#define FXP_MMIO_PAGE_SIZE 0x4000u
#define FXP_MMIO_PAGE_MASK (FXP_MMIO_PAGE_SIZE - 1u)

static vm_offset_t
fxp_io_map_aligned(vm_offset_t phys, vm_size_t size, unsigned int flags,
    vm_offset_t *raw_va, vm_size_t *raw_size)
{
	vm_offset_t base = phys & ~(vm_offset_t)FXP_MMIO_PAGE_MASK;
	vm_offset_t off = phys - base;
	vm_size_t span = (off + size + FXP_MMIO_PAGE_MASK) & ~(vm_size_t)FXP_MMIO_PAGE_MASK;
	vm_offset_t va = ml_io_map_unmappable(base, span, flags);

	if (raw_va != NULL)
		*raw_va = va;
	if (raw_size != NULL)
		*raw_size = va ? span : 0;
	return va ? (va + off) : 0;
}

static void
fxp_io_unmap_aligned(vm_offset_t *raw_va, vm_size_t *raw_size)
{
	if (*raw_va && *raw_size)
		ml_io_unmap(*raw_va, *raw_size);
	*raw_va = 0;
	*raw_size = 0;
}

static FxpResult fxp_result;

typedef int (*FxpUp)(void);
typedef void (*FxpDown)(void);

/* Same values as hakios.fuxi_wifi_power.c (static there, so repeated here). */
#define FXP_CMD_DB_PHYS   0x81c60000u
#define FXP_CMD_DB_SIZE   0x20000u
#define FXP_APPS_RSC_DRV2 0x17a20000u   /* apps_rsc drv-2 */
#define FXP_DRV_SIZE      0x10000u
#define FXP_TCS_OFFSET    0xd00u
#define FXP_TCS           2u
#define FXP_PINS_PHYS     0x0f150000u   /* gpio80 .. gpio83 */
#define FXP_PINS_SIZE     0x4000u
#define FXP_PIN_STRIDE    0x1000u
#define FXP_SW_CTRL_GPIO  83u           /* wlan_sw_ctrl, io bit0 = in */
#define FXP_SW_CTRL_MS    200u          /* FACTS stage plan 2: poll 1 ms, cap 200 ms */
#define FXP_STEPS         16u

static vm_offset_t fxp_drv, fxp_pins;
static FwpStep fxp_on[FXP_STEPS];
static unsigned fxp_on_count, fxp_on_done;

/* PHY rails (FACTS "PHY rails"): shared with UFS/USB PHYs, voted on, NEVER released. */
static const struct {
	const char *resource;
	uint32_t millivolts;
} fxp_phy_rails[2] = {
	{ "ldoe1", 880 },       /* pm_v6e_l1, dt 880000..912000 uV (vote = dt min) */
	{ "ldoe3", 1200 },      /* pm_v6e_l3, dt fixed 1200000 uV */
};

/* cx/mx ARC levels: dt pcie@1c00000 qcom,vreg-cx/mx-voltage-level = <0xffff 0x100 0> (max, min, opt),
 * so the vote is NOM (0x100). Voted after the PHY rails, given back to 0 in fxp_rails_down. */
#define FXP_LEVEL_NOM 0x100u
static const char *const fxp_level_rails[2] = { "cx.lvl", "mx.lvl" };
static uint32_t fxp_level_address[2];
static bool fxp_levels_voted;
/* r131: SN7 (pcie_noc BCM) interconnect vote (2 GB/s PCIe path), unvoted on teardown. */
#define FXP_SN7_KBPS    2000000u
#define FXP_SN7_UNVOTE  ((1u << 30) | (1u << 29))
static uint32_t fxp_sn7_address, fxp_sn7_word;
static bool fxp_sn7_voted;

#ifdef FXP_HOST_TEST
/* scratch/pcie-check: the host fixture models every register access instead */
uint32_t fxp_host_rd(vm_offset_t base, uint32_t offset);
void fxp_host_wr(vm_offset_t base, uint32_t offset, uint32_t value);
#define fxp_rd fxp_host_rd
#define fxp_wr fxp_host_wr
#else
static uint32_t
fxp_rd(vm_offset_t base, uint32_t offset)
{
	return *(volatile uint32_t *)(base + offset);
}

static void
fxp_wr(vm_offset_t base, uint32_t offset, uint32_t value)
{
	*(volatile uint32_t *)(base + offset) = value;
	__asm__ volatile("dsb sy" ::: "memory");
}
#endif

/* Poll until (reg & mask) == value, attempts x step_us. */
static bool
fxp_wait_bits(vm_offset_t base, uint32_t offset, uint32_t mask, uint32_t value, unsigned attempts, unsigned step_us)
{
	for (unsigned i = 0; i < attempts; i++) {
		if ((fxp_rd(base, offset) & mask) == value) {
			return true;
		}
		delay_for_interval(step_us, NSEC_PER_USEC);
	}
	return (fxp_rd(base, offset) & mask) == value;
}

/* RPMh VRM vote through TCS 2, as vote() in hakios.fuxi_wifi_power.c.
 * 0: taken; 1: TCS busy, nothing written; 2: written, completion not seen. */
static int
fxp_send(vm_offset_t drv, const uint32_t *addresses, const uint32_t *values, unsigned count)
{
	QcomRscLayout layout = qcom_rsc_layout(fxp_rd(drv, 0));
	vm_offset_t tcs = drv + FXP_TCS_OFFSET;
	uint32_t status = FXP_TCS * layout.tcs_stride + layout.status;
	QcomRpmhWrite writes[24];

	if (!fxp_wait_bits(tcs, status, 1, 1, 1000, 10)) {
		return 1;
	}
	unsigned n = qcom_rpmh_active_request(&layout, FXP_TCS, addresses, values, count, writes, 24);
	if (!n) {
		return 1;
	}
	for (unsigned i = 0; i < n; i++) {
		fxp_wr(tcs, writes[i].offset, writes[i].value);
	}
	if (!(fxp_wait_bits(tcs, layout.irq_status, 1u << FXP_TCS, 1u << FXP_TCS, 1000, 10) || (fxp_rd(tcs, status) & 1u))) {
		return 2;
	}
	n = qcom_rpmh_finish(&layout, FXP_TCS, writes, 24);
	for (unsigned i = 0; i < n; i++) {
		fxp_wr(tcs, writes[i].offset, writes[i].value);
	}
	return 0;
}

/* VRM vote, as vote() in hakios.fuxi_wifi_power.c: on = voltage, HPM, enable; off = enable 0. */
static int
fxp_vote(vm_offset_t drv, uint32_t address, uint32_t millivolts, bool on)
{
	uint32_t addresses[3] = { address + FWP_VRM_VOLTAGE, address + FWP_VRM_MODE, address + FWP_VRM_ENABLE };
	uint32_t values[3] = { millivolts, FWP_VRM_MODE_HPM, 1 };

	if (!on) {
		values[2] = 0;
		return fxp_send(drv, &addresses[2], &values[2], 1);
	}
	return fxp_send(drv, addresses, values, 3);
}

/* ARC level vote: one write of the level index found in cmd-db (dt pcie@1c00000
 * qcom,vreg-cx/mx-voltage-level = <0xffff 0x100 0>, i.e. at least NOM). */
static int
fxp_level_vote(vm_offset_t drv, uint32_t address, uint32_t index)
{
	return fxp_send(drv, &address, &index, 1);
}

static int
fxp_run_step(const FwpStep *s, unsigned index, const char *what)
{
	int rc = 0;

	switch (s->kind) {
	case FWP_VOTE_ON:
	case FWP_VOTE_OFF:
		rc = fxp_vote(fxp_drv, s->address, s->value, s->kind == FWP_VOTE_ON);
		break;
	case FWP_GPIO_IO:
		fxp_wr(fxp_pins, (s->address - FWP_WLAN_EN_GPIO) * FXP_PIN_STRIDE + 4, s->value);
		break;
	case FWP_GPIO_CTL_WRITE:
		fxp_wr(fxp_pins, (s->address - FWP_WLAN_EN_GPIO) * FXP_PIN_STRIDE, s->value);
		break;
	case FWP_DELAY_MS:
		delay_for_interval(s->value, NSEC_PER_MSEC);
		break;
	}
	printf("fuxi-pcie: %s %u kind=%d address=%#x value=%#x rc=%d\n", what, index, s->kind, s->address, s->value, rc);
	return rc;
}

/* Undo every stage-1 step done so far (WLAN_EN first, then the radio-only
 * rails); fwp_stage1_off never releases the shared ldob15/smpg4. */
static void
fxp_stage1_undo(void)
{
	FwpStep off[FXP_STEPS];
	unsigned n = fwp_stage1_off(fxp_on_done, off, FXP_STEPS);

	for (unsigned i = 0; i < n; i++) {
		(void)fxp_run_step(&off[i], i, "off");
	}
	fxp_on_done = 0;
}

static void
fxp_unmap_power(void)
{
	if (fxp_pins) {
		ml_io_unmap(fxp_pins, FXP_PINS_SIZE);
		fxp_pins = 0;
	}
	if (fxp_drv) {
		ml_io_unmap(fxp_drv, FXP_DRV_SIZE);
		fxp_drv = 0;
	}
}

/* Stage 1: check all 8 rails in cmd-db first (any miss: nothing voted), then
 * the six wifi votes in the fwp_stage1_on order, then ldoe1/ldoe3. */
/*
 * Send the 13 AOP QMP {class: wlan_pdc, ...} messages from fuxi.dts before raising WCN7850
 * rails / WLAN_EN so the always-on processor configures the RF/BB PDC rails & PMM thresholds.
 */
#define FXP_AOSS_PHYS           0x0c300000u
#define FXP_AOSS_SIZE           0x400u
#define FXP_IPCC_PHYS           0x00408000u
#define FXP_IPCC_SIZE           0x1000u
#define FXP_QMP_MAGIC           0x00u
#define FXP_QMP_MAGIC_VALUE     0x4d41494cu
#define FXP_QMP_VERSION         0x04u
#define FXP_QMP_THEIR_LINK      0x0cu
#define FXP_QMP_THEIR_LINK_ACK  0x10u
#define FXP_QMP_THEIR_CHAN      0x14u
#define FXP_QMP_THEIR_CHAN_ACK  0x18u
#define FXP_QMP_OUR_LINK        0x24u
#define FXP_QMP_OUR_LINK_ACK    0x28u
#define FXP_QMP_OUR_CHAN        0x2cu
#define FXP_QMP_OUR_CHAN_ACK    0x30u
#define FXP_QMP_OUR_BOX_SIZE    0x34u
#define FXP_QMP_OUR_BOX         0x38u
#define FXP_QMP_UP              0x0000ffffu
#define FXP_QMP_DOWN            0xffff0000u
#define FXP_QMP_MESSAGE         64u
#define FXP_IPCC_SEND           0x0cu
#define FXP_IPCC_AOP            0u

#ifdef FXP_HOST_TEST
static bool
fxp_aop_wlan_pdc_init(void)
{
	return true;
}
#else
extern lck_mtx_t hakios_aop_mailbox_lock;

static const char *const fxp_wlan_pdc_msgs[] = {
	"{class: wlan_pdc, ss: rf, res: s4e.v, upval: 916}",
	"{class: wlan_pdc, ss: rf, res: s4e.v, dwnval: 612}",
	"{class: wlan_pdc, ss: rf, res: s4g.v, upval: 1316}",
	"{class: wlan_pdc, ss: rf, res: s4g.v, dwnval: 944}",
	"{class: wlan_pdc, ss: rf, res: s6g.v, upval: 1864}",
	"{class: wlan_pdc, ss: rf, res: s6g.v, dwnval: 1820}",
	"{class: wlan_pdc, ss: rf, res: s2g.m, enable: 0}",
	"{class: wlan_pdc, ss: rf, res: s2g.v, enable: 0}",
	"{class: wlan_pdc, ss: bb, res: pdc, enable: 1}",
	"{class: wlan_pdc, ss: bb, res: s2g.v, upval: 976}",
	"{class: wlan_pdc, ss: bb, res: s2g.v, dwnval: 512}",
	"{class: wlan_pdc, ss: bb, res: s5g.v, upval: 940}",
	"{class: wlan_pdc, ss: bb, res: s5g.v, dwnval: 420}",
};

static bool
fxp_qmp_wait_eq(vm_offset_t aoss, uint32_t offset, uint32_t want, uint32_t timeout_ms)
{
	for (uint32_t i = 0; i < timeout_ms * 10u; i++) {
		if (fxp_rd(aoss, offset) == want)
			return true;
		delay_for_interval(100, NSEC_PER_USEC);
	}
	return fxp_rd(aoss, offset) == want;
}

static bool
fxp_aop_wlan_pdc_init(void)
{
	static bool sent;
	vm_offset_t aoss_raw = 0, ipcc_raw = 0, aoss, ipcc;
	vm_size_t aoss_span = 0, ipcc_span = 0;
	uint32_t box, size, sent_count = 0;
	bool ok = false;

	lck_mtx_lock(&hakios_aop_mailbox_lock);
	if (sent) {
		lck_mtx_unlock(&hakios_aop_mailbox_lock);
		return true;
	}
	aoss = fxp_io_map_aligned(FXP_AOSS_PHYS, FXP_AOSS_SIZE, VM_WIMG_IO, &aoss_raw, &aoss_span);
	ipcc = fxp_io_map_aligned(FXP_IPCC_PHYS, FXP_IPCC_SIZE, VM_WIMG_IO, &ipcc_raw, &ipcc_span);
	if (!aoss || !ipcc) {
		printf("fuxi-pcie: wlan_pdc failed to map AOSS/IPCC\n");
		goto out;
	}
	if (fxp_rd(aoss, FXP_QMP_MAGIC) != FXP_QMP_MAGIC_VALUE || fxp_rd(aoss, FXP_QMP_VERSION) != 1u) {
		printf("fuxi-pcie: wlan_pdc invalid QMP header magic=%#x ver=%#x\n",
		    fxp_rd(aoss, FXP_QMP_MAGIC), fxp_rd(aoss, FXP_QMP_VERSION));
		goto out;
	}
	box = fxp_rd(aoss, FXP_QMP_OUR_BOX);
	size = fxp_rd(aoss, FXP_QMP_OUR_BOX_SIZE);
	if (size < FXP_QMP_MESSAGE + 4u || box < 0x3cu || box >= FXP_AOSS_SIZE ||
	    size > FXP_AOSS_SIZE - box || (box & 3u) != 0u) {
		printf("fuxi-pcie: wlan_pdc invalid QMP box=%#x size=%#x\n", box, size);
		goto out;
	}
	if (!(fxp_rd(aoss, FXP_QMP_OUR_LINK) == FXP_QMP_UP &&
	      fxp_rd(aoss, FXP_QMP_OUR_LINK_ACK) == FXP_QMP_UP &&
	      fxp_rd(aoss, FXP_QMP_OUR_CHAN) == FXP_QMP_UP &&
	      fxp_rd(aoss, FXP_QMP_THEIR_CHAN) == FXP_QMP_UP &&
	      fxp_rd(aoss, FXP_QMP_OUR_CHAN_ACK) == FXP_QMP_UP)) {
		fxp_wr(aoss, FXP_QMP_THEIR_LINK_ACK, fxp_rd(aoss, FXP_QMP_THEIR_LINK));
		fxp_wr(aoss, FXP_QMP_OUR_LINK, FXP_QMP_UP);
		fxp_wr(ipcc, FXP_IPCC_SEND, (FXP_IPCC_AOP << 16) | 0u);
		if (!fxp_qmp_wait_eq(aoss, FXP_QMP_OUR_LINK_ACK, FXP_QMP_UP, 1000u)) {
			printf("fuxi-pcie: wlan_pdc AOP link ack timeout (%#x)\n", fxp_rd(aoss, FXP_QMP_OUR_LINK_ACK));
			fxp_wr(aoss, FXP_QMP_OUR_LINK, FXP_QMP_DOWN);
			fxp_wr(ipcc, FXP_IPCC_SEND, (FXP_IPCC_AOP << 16) | 0u);
			goto out;
		}
		fxp_wr(aoss, FXP_QMP_OUR_CHAN, FXP_QMP_UP);
		fxp_wr(ipcc, FXP_IPCC_SEND, (FXP_IPCC_AOP << 16) | 0u);
		if (!fxp_qmp_wait_eq(aoss, FXP_QMP_THEIR_CHAN, FXP_QMP_UP, 1000u)) {
			printf("fuxi-pcie: wlan_pdc AOP channel open timeout (%#x)\n", fxp_rd(aoss, FXP_QMP_THEIR_CHAN));
			fxp_wr(aoss, FXP_QMP_OUR_CHAN, FXP_QMP_DOWN);
			fxp_wr(aoss, FXP_QMP_OUR_LINK, FXP_QMP_DOWN);
			fxp_wr(ipcc, FXP_IPCC_SEND, (FXP_IPCC_AOP << 16) | 0u);
			goto out;
		}
		fxp_wr(aoss, FXP_QMP_THEIR_CHAN_ACK, FXP_QMP_UP);
		fxp_wr(ipcc, FXP_IPCC_SEND, (FXP_IPCC_AOP << 16) | 0u);
		if (!fxp_qmp_wait_eq(aoss, FXP_QMP_OUR_CHAN_ACK, FXP_QMP_UP, 1000u)) {
			printf("fuxi-pcie: wlan_pdc AOP channel ack timeout (%#x)\n", fxp_rd(aoss, FXP_QMP_OUR_CHAN_ACK));
			fxp_wr(aoss, FXP_QMP_OUR_CHAN, FXP_QMP_DOWN);
			fxp_wr(aoss, FXP_QMP_OUR_LINK, FXP_QMP_DOWN);
			fxp_wr(ipcc, FXP_IPCC_SEND, (FXP_IPCC_AOP << 16) | 0u);
			goto out;
		}
	}
	for (unsigned i = 0; i < (unsigned)(sizeof(fxp_wlan_pdc_msgs) / sizeof(fxp_wlan_pdc_msgs[0])); i++) {
		uint32_t words[FXP_QMP_MESSAGE / 4u] = { 0 };
		if (!fxp_qmp_wait_eq(aoss, box, 0u, 1000u)) {
			printf("fuxi-pcie: wlan_pdc msg %u box busy (%u B)\n", i, fxp_rd(aoss, box));
			goto out;
		}
		strlcpy((char *)words, fxp_wlan_pdc_msgs[i], sizeof(words));
		for (unsigned w = 0; w < FXP_QMP_MESSAGE / 4u; w++)
			fxp_wr(aoss, box + 4u + 4u * w, words[w]);
		fxp_wr(aoss, box, FXP_QMP_MESSAGE);
		(void)fxp_rd(aoss, box);
		fxp_wr(ipcc, FXP_IPCC_SEND, (FXP_IPCC_AOP << 16) | 0u);
		if (!fxp_qmp_wait_eq(aoss, box, 0u, 1000u)) {
			printf("fuxi-pcie: wlan_pdc msg %u (%s) timeout\n", i, fxp_wlan_pdc_msgs[i]);
			fxp_wr(aoss, box, 0u);
			goto out;
		}
		sent_count++;
	}
	sent = true;
	ok = true;
	printf("fuxi-pcie: wlan_pdc %u/%u sent via AOP QMP (box=%#x)\n", sent_count,
	    (unsigned)(sizeof(fxp_wlan_pdc_msgs) / sizeof(fxp_wlan_pdc_msgs[0])), box);
out:
	fxp_io_unmap_aligned(&ipcc_raw, &ipcc_span);
	fxp_io_unmap_aligned(&aoss_raw, &aoss_span);
	lck_mtx_unlock(&hakios_aop_mailbox_lock);
	return ok;
}
#endif /* FXP_HOST_TEST */

static void fxp_rails_down(void);

static int
fxp_rails_up(void)
{
	uint32_t phy_address[2] = { 0, 0 };
	uint32_t level_index[2] = { 0, 0 };
	QcomRpmhResource r;
	int rc = FXP_OK;
	const uint8_t *db = (const uint8_t *)ml_io_map_unmappable(FXP_CMD_DB_PHYS, FXP_CMD_DB_SIZE, VM_WIMG_WCOMB);

	if (!db) {
		printf("fuxi-pcie: cmd-db map failed, nothing done\n");
		return FXP_ERR_MAP;
	}
	for (unsigned i = 0; i < FWP_RAIL_COUNT && rc == FXP_OK; i++) {
		if (qcom_cmd_db_find(db, FXP_CMD_DB_SIZE, fwp_rails[i].resource, &r) || r.address != fwp_rails[i].address) {
			printf("fuxi-pcie: rail %s not at %#x in cmd-db, nothing voted\n", fwp_rails[i].resource, fwp_rails[i].address);
			rc = FXP_ERR_CMDDB;
		}
	}
	for (unsigned i = 0; i < 2 && rc == FXP_OK; i++) {
		if (qcom_cmd_db_find(db, FXP_CMD_DB_SIZE, fxp_phy_rails[i].resource, &r) || !r.address) {
			printf("fuxi-pcie: rail %s not in cmd-db, nothing voted\n", fxp_phy_rails[i].resource);
			rc = FXP_ERR_CMDDB;
		} else {
			phy_address[i] = r.address;
			printf("fuxi-pcie: cmd-db %s addr=%#x\n", fxp_phy_rails[i].resource, r.address);
		}
	}
	for (unsigned i = 0; i < 2 && rc == FXP_OK; i++) {
		if (qcom_cmd_db_find(db, FXP_CMD_DB_SIZE, fxp_level_rails[i], &r) || !r.address ||
		    qcom_rpmh_level_index(&r, FXP_LEVEL_NOM, &level_index[i])) {
			printf("fuxi-pcie: %s not in cmd-db or has no levels, nothing voted\n", fxp_level_rails[i]);
			rc = FXP_ERR_CMDDB;
		} else {
			fxp_level_address[i] = r.address;
			printf("fuxi-pcie: cmd-db %s addr=%#x NOM -> index %u of %u\n", fxp_level_rails[i], r.address,
			    level_index[i], r.level_count);
		}
	}
	if (rc == FXP_OK) {
		if (qcom_cmd_db_find(db, FXP_CMD_DB_SIZE, "SN7", &r) || !r.address || r.level_count < 3) {
			printf("fuxi-pcie: SN7 not in cmd-db or invalid aux, nothing voted\n");
			rc = FXP_ERR_CMDDB;
		} else {
			uint32_t unit = (uint32_t)r.levels[0] | ((uint32_t)r.levels[1] << 16);
			uint32_t vote = unit ? (uint32_t)(((uint64_t)FXP_SN7_KBPS * 1000u + unit - 1u) / unit) : 0;
			if (!unit || !vote || vote > 0x3fffu) {
				printf("fuxi-pcie: SN7 invalid unit=%#x vote=%#x, nothing voted\n", unit, vote);
				rc = FXP_ERR_CMDDB;
			} else {
				fxp_sn7_address = r.address;
				fxp_sn7_word = FXP_SN7_UNVOTE | (vote << 14) | vote;
				uint32_t dark_vote = (uint32_t)(((uint64_t)HAKIOS_K57_PCIE_SN7_DARK_KBPS * 1000u + unit - 1u) / unit);
				if (dark_vote == 0u) { dark_vote = 1u; }
				if (dark_vote > vote) { dark_vote = vote; }
				fxp_sn7_dark_word = FXP_SN7_UNVOTE | (dark_vote << 14) | dark_vote;
				printf("fuxi-pcie: cmd-db SN7 addr=%#x levels=%u [%#x %#x %#x %#x] unit=%u vote=%#x word=%#x\n",
				    r.address, r.level_count, r.levels[0], r.levels[1], r.levels[2], r.levels[3],
				    unit, vote, fxp_sn7_word);
			}
		}
	}
	ml_io_unmap((vm_offset_t)db, FXP_CMD_DB_SIZE);
	if (rc != FXP_OK) {
		return rc;
	}
	fxp_drv = ml_io_map_unmappable(FXP_APPS_RSC_DRV2, FXP_DRV_SIZE, VM_WIMG_IO);
	fxp_pins = ml_io_map_unmappable(FXP_PINS_PHYS, FXP_PINS_SIZE, VM_WIMG_IO);
	fxp_on_count = fwp_stage1_on(fxp_on, FXP_STEPS);
	fxp_on_done = 0;
	if (!fxp_drv || !fxp_pins || !fxp_on_count) {
		printf("fuxi-pcie: drv/pins map or plan failed, nothing voted\n");
		fxp_unmap_power();
		return FXP_ERR_MAP;
	}
	if (!fxp_aop_wlan_pdc_init()) {
		fxp_unmap_power();
		return FXP_ERR_RAIL;
	}
	for (unsigned i = 0; i < fxp_on_count && fxp_on[i].kind == FWP_VOTE_ON; i++) {
		if (fxp_run_step(&fxp_on[i], i, "on")) {
			fxp_stage1_undo();
			fxp_unmap_power();
			return FXP_ERR_RAIL;
		}
		fxp_on_done++;
	}
	for (unsigned i = 0; i < 2; i++) {
		int v = fxp_vote(fxp_drv, phy_address[i], fxp_phy_rails[i].millivolts, true);
		printf("fuxi-pcie: phy rail %s %u mV rc=%d (shared, kept on)\n", fxp_phy_rails[i].resource,
		    fxp_phy_rails[i].millivolts, v);
		if (v) {
			fxp_stage1_undo();
			fxp_unmap_power();
			return FXP_ERR_RAIL;
		}
	}
	for (unsigned i = 0; i < 2; i++) {
		int v = fxp_level_vote(fxp_drv, fxp_level_address[i], level_index[i]);
		printf("fuxi-pcie: %s NOM index %u rc=%d\n", fxp_level_rails[i], level_index[i], v);
		if (v) {
			for (unsigned j = 0; j < i; j++) {
				(void)fxp_level_vote(fxp_drv, fxp_level_address[j], 0);
			}
			fxp_stage1_undo();
			fxp_unmap_power();
			return FXP_ERR_RAIL;
		}
	}
	fxp_levels_voted = true;
	{
		int v = fxp_send(fxp_drv, &fxp_sn7_address, &fxp_sn7_word, 1);
		printf("fuxi-pcie: SN7 vote %#x at %#x rc=%d\n", fxp_sn7_word, fxp_sn7_address, v);
		if (v) {
			fxp_rails_down();
			return FXP_ERR_RAIL;
		}
		fxp_sn7_voted = true;
	}
	return FXP_OK;
}

static void
fxp_rails_down(void)
{
	if (fxp_sn7_voted && fxp_drv) {
		uint32_t unvote = FXP_SN7_UNVOTE;
		int v = fxp_send(fxp_drv, &fxp_sn7_address, &unvote, 1);
		printf("fuxi-pcie: SN7 given back rc=%d\n", v);
		fxp_sn7_voted = false;
	}
	if (fxp_levels_voted && fxp_drv) {
		for (unsigned i = 0; i < 2; i++) {
			int v = fxp_level_vote(fxp_drv, fxp_level_address[i], 0);
			printf("fuxi-pcie: %s given back rc=%d\n", fxp_level_rails[i], v);
		}
		fxp_levels_voted = false;
	}
	if (fxp_on_done) {
		fxp_stage1_undo();
	}
	fxp_unmap_power();
}

/* Stage 2: the rest of the fwp_stage1_on plan (WLAN_EN io, ctl, 50 ms), then
 * poll wlan_sw_ctrl. On failure the partial GPIO steps stay counted in
 * fxp_on_done, so the stage-1 teardown undoes them. */
static int
fxp_wlan_en_up(void)
{
	uint32_t sw_ctrl = (FXP_SW_CTRL_GPIO - FWP_WLAN_EN_GPIO) * FXP_PIN_STRIDE + 4;
	unsigned ms;

	for (unsigned i = fxp_on_done; i < fxp_on_count; i++) {
		if (fxp_run_step(&fxp_on[i], i, "on")) {
			return FXP_ERR_WLAN_EN;
		}
		fxp_on_done++;
	}
	for (ms = 0; ms < FXP_SW_CTRL_MS && !(fxp_rd(fxp_pins, sw_ctrl) & 1u); ms++) {
		delay_for_interval(1, NSEC_PER_MSEC);
	}
	if (!(fxp_rd(fxp_pins, sw_ctrl) & 1u)) {
		printf("fuxi-pcie: wlan_sw_ctrl still 0 after %u ms\n", FXP_SW_CTRL_MS);
		return FXP_ERR_WLAN_EN;
	}
	printf("fuxi-pcie: wlan_sw_ctrl in=1 after %u ms poll\n", ms);
	return FXP_OK;
}

/* Undone together with stage 1 (one fwp_stage1_off plan covers both). */
static void
fxp_wlan_en_down(void)
{
	fxp_stage1_undo();
}
/* GCC (FACTS "GCC" / "GDSC"): base 0x100000; the PCIe 0 registers used here
 * all sit below 0x80000. */
#define FXP_GCC_PHYS          0x00100000u
#define FXP_GCC_SIZE          0x80000u
#define FXP_GDSC_COLLAPSE     0x52020u      /* VOTABLE collapse_ctrl */
#define FXP_GDSC_POWER_UP     (1u << 16)    /* CFG_GDSCR (gdscr + 4) */
#define FXP_GDSC_RETAIN_FF    (1u << 11)
#define FXP_GDSC_TIMEOUT_US   500u

static vm_offset_t fxp_gcc;

static const struct {
	const char *name;
	uint32_t gdscr, collapse_bit;
} fxp_gdscs[2] = {
	{ "pcie_0_gdsc",     0x6b004u, 1u << 0 },
	{ "pcie_0_phy_gdsc", 0x6c000u, 1u << 3 },
};
static unsigned fxp_gdsc_on;    /* how many of fxp_gdscs were enabled */

/* gdsc_disable for VOTABLE: set the collapse bit, wait 500 us, no poll. */
static void
fxp_gdsc_down(void)
{
	while (fxp_gdsc_on > 0) {
		fxp_gdsc_on--;
		uint32_t v = fxp_rd(fxp_gcc, FXP_GDSC_COLLAPSE);
		fxp_wr(fxp_gcc, FXP_GDSC_COLLAPSE, v | fxp_gdscs[fxp_gdsc_on].collapse_bit);
		delay_for_interval(FXP_GDSC_TIMEOUT_US, NSEC_PER_USEC);
		printf("fuxi-pcie: %s off gdscr=%#x\n", fxp_gdscs[fxp_gdsc_on].name,
		    fxp_rd(fxp_gcc, fxp_gdscs[fxp_gdsc_on].gdscr));
	}
	if (fxp_gcc) {
		ml_io_unmap(fxp_gcc, FXP_GCC_SIZE);
		fxp_gcc = 0;
	}
}

/* Stage 3: gdsc_enable for VOTABLE|POLL_CFG_GDSCR|RETAIN_FF_ENABLE, core then
 * PHY: clear the collapse bit, poll gdscr+4 BIT16 (500 us), set RETAIN_FF. */
static int
fxp_gdsc_up(void)
{
	fxp_gdsc_on = 0;
	fxp_gcc = ml_io_map_unmappable(FXP_GCC_PHYS, FXP_GCC_SIZE, VM_WIMG_IO);
	if (!fxp_gcc) {
		printf("fuxi-pcie: gcc map failed\n");
		return FXP_ERR_MAP;
	}
	for (unsigned i = 0; i < 2; i++) {
		uint32_t gdscr = fxp_gdscs[i].gdscr;
		uint32_t v = fxp_rd(fxp_gcc, FXP_GDSC_COLLAPSE);

		printf("fuxi-pcie: %s before gdscr=%#x cfg=%#x collapse=%#x\n", fxp_gdscs[i].name,
		    fxp_rd(fxp_gcc, gdscr), fxp_rd(fxp_gcc, gdscr + 4), v);
		fxp_wr(fxp_gcc, FXP_GDSC_COLLAPSE, v & ~fxp_gdscs[i].collapse_bit);
		fxp_gdsc_on = i + 1;    /* the vote is cast: teardown must undo it */
		if (!fxp_wait_bits(fxp_gcc, gdscr + 4, FXP_GDSC_POWER_UP, FXP_GDSC_POWER_UP, FXP_GDSC_TIMEOUT_US, 1)) {
			printf("fuxi-pcie: %s no POWER_UP_COMPLETE cfg=%#x\n", fxp_gdscs[i].name, fxp_rd(fxp_gcc, gdscr + 4));
			fxp_gdsc_down();
			return FXP_ERR_GDSC;
		}
		fxp_wr(fxp_gcc, gdscr, fxp_rd(fxp_gcc, gdscr) | FXP_GDSC_RETAIN_FF);
		printf("fuxi-pcie: %s on gdscr=%#x\n", fxp_gdscs[i].name, fxp_rd(fxp_gcc, gdscr));
	}
	return FXP_OK;
}
/* Stage 4 (FACTS "PCIe 0 branches", stage plan 4). */
#define FXP_TCSR_CLKREF_PHYS  0x01fd4000u   /* tcsr 0x1fc0000 + 0x15100, 16 KiB page */
#define FXP_TCSR_CLKREF_OFF   0x1100u
#define FXP_TCSR_SIZE         0x4000u
#define FXP_GCC_VOTE_A        0x52008u
#define FXP_GCC_VOTE_B        0x52000u
#define FXP_VOTE_A_BITS       0x7fu         /* b0..b6 */
#define FXP_VOTE_B_BITS       ((1u << 12) | (1u << 19) | (1u << 20))  /* b22 phy_rchng: left as found */
#define FXP_CBCR_CLK_OFF      (1u << 31)
#define FXP_CLK_POLL_US       200u          /* GUESS: Linux branch halt wait is 200 us */

static const struct {
	const char *name;
	uint32_t halt, vote, bit;
	bool poll;      /* VOTED: poll CLK_OFF clear; SKIP: log only */
} fxp_clocks[10] = {
	{ "slv_axi",               0x6b020u, FXP_GCC_VOTE_A, 0,  true },
	{ "mstr_axi",              0x6b02cu, FXP_GCC_VOTE_A, 1,  false },
	{ "cfg_ahb",               0x6b038u, FXP_GCC_VOTE_A, 2,  true },
	{ "aux",                   0x6b03cu, FXP_GCC_VOTE_A, 3,  true },
	{ "pipe",                  0x6b048u, FXP_GCC_VOTE_A, 4,  false },
	{ "slv_q2a",               0x6b01cu, FXP_GCC_VOTE_A, 5,  true },
	{ "cnoc_pcie_sf_axi",      0x10030u, FXP_GCC_VOTE_A, 6,  true },
	{ "aggre_noc_pcie",        0x1003cu, FXP_GCC_VOTE_B, 12, false },
	{ "ddrss_pcie_sf_qtb",     0x1004cu, FXP_GCC_VOTE_B, 19, false },
	{ "cfg_noc_pcie_anoc_ahb", 0x10028u, FXP_GCC_VOTE_B, 20, false },
};

static vm_offset_t fxp_tcsr;
static uint32_t fxp_clkref_was, fxp_vote_a_was, fxp_vote_b_was;
static bool fxp_clocks_voted;

/* Unvote only the bits this driver turned on; clkref back to what it was. */
static void
fxp_clocks_down(void)
{
	if (fxp_clocks_voted) {
		uint32_t a = fxp_rd(fxp_gcc, FXP_GCC_VOTE_A), b = fxp_rd(fxp_gcc, FXP_GCC_VOTE_B);
		fxp_wr(fxp_gcc, FXP_GCC_VOTE_A, (a & ~FXP_VOTE_A_BITS) | (fxp_vote_a_was & FXP_VOTE_A_BITS));
		fxp_wr(fxp_gcc, FXP_GCC_VOTE_B, (b & ~FXP_VOTE_B_BITS) | (fxp_vote_b_was & FXP_VOTE_B_BITS));
		fxp_clocks_voted = false;
		printf("fuxi-pcie: clocks unvoted a=%#x b=%#x\n", fxp_rd(fxp_gcc, FXP_GCC_VOTE_A), fxp_rd(fxp_gcc, FXP_GCC_VOTE_B));
	}
	if (fxp_tcsr) {
		uint32_t v = fxp_rd(fxp_tcsr, FXP_TCSR_CLKREF_OFF);
		fxp_wr(fxp_tcsr, FXP_TCSR_CLKREF_OFF, (v & ~1u) | (fxp_clkref_was & 1u));
		ml_io_unmap(fxp_tcsr, FXP_TCSR_SIZE);
		fxp_tcsr = 0;
	}
}

static int
fxp_clocks_up(void)
{
	fxp_tcsr = ml_io_map_unmappable(FXP_TCSR_CLKREF_PHYS, FXP_TCSR_SIZE, VM_WIMG_IO);
	if (!fxp_tcsr) {
		printf("fuxi-pcie: tcsr map failed\n");
		return FXP_ERR_MAP;
	}
	fxp_clkref_was = fxp_rd(fxp_tcsr, FXP_TCSR_CLKREF_OFF);
	fxp_wr(fxp_tcsr, FXP_TCSR_CLKREF_OFF, fxp_clkref_was | 1u);
	fxp_vote_a_was = fxp_rd(fxp_gcc, FXP_GCC_VOTE_A);
	fxp_vote_b_was = fxp_rd(fxp_gcc, FXP_GCC_VOTE_B);
	printf("fuxi-pcie: clkref was %#x, votes a=%#x b=%#x\n", fxp_clkref_was, fxp_vote_a_was, fxp_vote_b_was);
	fxp_wr(fxp_gcc, FXP_GCC_VOTE_A, fxp_vote_a_was | FXP_VOTE_A_BITS);
	fxp_wr(fxp_gcc, FXP_GCC_VOTE_B, fxp_vote_b_was | FXP_VOTE_B_BITS);
	fxp_clocks_voted = true;
	for (unsigned i = 0; i < sizeof(fxp_clocks) / sizeof(fxp_clocks[0]); i++) {
		bool on = !fxp_clocks[i].poll ||
		    fxp_wait_bits(fxp_gcc, fxp_clocks[i].halt, FXP_CBCR_CLK_OFF, 0, FXP_CLK_POLL_US, 1);
		printf("fuxi-pcie: clk %s cbcr=%#x%s\n", fxp_clocks[i].name, fxp_rd(fxp_gcc, fxp_clocks[i].halt),
		    fxp_clocks[i].poll ? "" : " (no poll)");
		if (!on) {
			fxp_clocks_down();
			return FXP_ERR_CLOCK;
		}
	}
	return FXP_OK;
}
/* Stage 5 (FACTS "QMP PHY", stage plan 5). PHY @0x1c06000, offsets v5 are
 * absolute from the PHY base (pcs 0x200, pcs_misc 0x600, tx/rx 0xe00..). */
#define FXP_PHY_PHYS          0x01c06000u
#define FXP_PHY_SIZE          0x2000u       /* table tops out at 0x19f8 */
#define FXP_PHY_SW_RESET      0x200u
#define FXP_PHY_PCS_STATUS    0x214u
#define FXP_PHY_POWER_DOWN    0x240u
#define FXP_PHY_START_CTRL    0x244u
#define FXP_PHY_PHYSTATUS     (1u << 6)
#define FXP_PHY_POLL_STEP_US  200u
#define FXP_PHY_POLL_STEPS    50u           /* 10 ms cap */
#define FXP_BCR_PCIE_0        0x6b000u
#define FXP_BCR_PCIE_0_PHY    0x6c01cu
#define FXP_PIPE_MUX          0x6b070u      /* [1:0]: 0 PHY_SRC, 2 REF_SRC */
#define FXP_PIPE_MUX_PHY      0u
#define FXP_PIPE_MUX_REF      2u

static const struct {
	uint32_t offset, value;
} fxp_phy_init[] = {
/* TODO(wiring): path is relative to this file; the kernel build may want it copied in. */
#include "hakios.fuxi_pcie_phy.inc"
};

static vm_offset_t fxp_phy;
static vm_offset_t fxp_phy_raw;
static vm_size_t fxp_phy_map_size;
static bool fxp_phy_touched;

static void
fxp_bcr(uint32_t bcr, bool assert)
{
	uint32_t v = fxp_rd(fxp_gcc, bcr);
	fxp_wr(fxp_gcc, bcr, assert ? (v | 1u) : (v & ~1u));
}

static void
fxp_pipe_mux(uint32_t src)
{
	fxp_wr(fxp_gcc, FXP_PIPE_MUX, (fxp_rd(fxp_gcc, FXP_PIPE_MUX) & ~3u) | src);
}

/* qmp power_off, pipe mux back to ref, both BCRs asserted (left asserted, as
 * Linux exit does). */
static void
fxp_phy_down(void)
{
	if (fxp_phy && fxp_phy_touched) {
		fxp_wr(fxp_phy, FXP_PHY_SW_RESET, fxp_rd(fxp_phy, FXP_PHY_SW_RESET) | 1u);
		fxp_wr(fxp_phy, FXP_PHY_START_CTRL, fxp_rd(fxp_phy, FXP_PHY_START_CTRL) & ~3u);
		fxp_wr(fxp_phy, FXP_PHY_POWER_DOWN, fxp_rd(fxp_phy, FXP_PHY_POWER_DOWN) & ~3u);
	}
	fxp_phy_touched = false;
	fxp_pipe_mux(FXP_PIPE_MUX_REF);
	fxp_bcr(FXP_BCR_PCIE_0_PHY, true);
	fxp_bcr(FXP_BCR_PCIE_0, true);
	if (fxp_phy) {
		fxp_io_unmap_aligned(&fxp_phy_raw, &fxp_phy_map_size);
		fxp_phy = 0;
	}
	printf("fuxi-pcie: phy off, mux=ref, bcrs asserted\n");
}

static int
fxp_phy_up(void)
{
	unsigned count = sizeof(fxp_phy_init) / sizeof(fxp_phy_init[0]);

	fxp_phy = fxp_io_map_aligned(FXP_PHY_PHYS, FXP_PHY_SIZE, VM_WIMG_IO, &fxp_phy_raw, &fxp_phy_map_size);
	if (!fxp_phy) {
		printf("fuxi-pcie: phy map failed\n");
		return FXP_ERR_MAP;
	}
	/* Core and PHY BCR: assert 1 ms, deassert 1 ms. */
	fxp_bcr(FXP_BCR_PCIE_0, true);
	fxp_bcr(FXP_BCR_PCIE_0_PHY, true);
	delay_for_interval(1, NSEC_PER_MSEC);
	fxp_bcr(FXP_BCR_PCIE_0_PHY, false);
	fxp_bcr(FXP_BCR_PCIE_0, false);
	delay_for_interval(1, NSEC_PER_MSEC);

	fxp_phy_touched = true;
	fxp_wr(fxp_phy, FXP_PHY_POWER_DOWN, fxp_rd(fxp_phy, FXP_PHY_POWER_DOWN) | 3u);  /* SW_PWRDN|REFCLK_DRV_DSBL */
	for (unsigned i = 0; i < count; i++) {
		fxp_wr(fxp_phy, fxp_phy_init[i].offset, fxp_phy_init[i].value);
	}
	printf("fuxi-pcie: phy table %u writes\n", count);
	fxp_wr(fxp_phy, FXP_PHY_SW_RESET, fxp_rd(fxp_phy, FXP_PHY_SW_RESET) & ~1u);
	fxp_wr(fxp_phy, FXP_PHY_START_CTRL, fxp_rd(fxp_phy, FXP_PHY_START_CTRL) | 3u);  /* SERDES_START|PCS_START */
	fxp_pipe_mux(FXP_PIPE_MUX_PHY);
	if (!fxp_wait_bits(fxp_phy, FXP_PHY_PCS_STATUS, FXP_PHY_PHYSTATUS, 0, FXP_PHY_POLL_STEPS, FXP_PHY_POLL_STEP_US)) {
		printf("fuxi-pcie: PHYSTATUS stuck, pcs_status=%#x\n", fxp_rd(fxp_phy, FXP_PHY_PCS_STATUS));
		fxp_phy_down();
		return FXP_ERR_PHY;
	}
	printf("fuxi-pcie: phy ready pcs_status=%#x mux=%#x\n", fxp_rd(fxp_phy, FXP_PHY_PCS_STATUS),
	    fxp_rd(fxp_gcc, FXP_PIPE_MUX));
	return FXP_OK;
}
/* Stage 6 (FACTS "Phone DT pcie@1c00000", "pcie-qcom.c v6.12", stage plan 6). */
#define FXP_PARF_PHYS         0x01c00000u
#define FXP_PARF_SIZE         0x4000u       /* dt 0x3000, rounded to 16 KiB */
#define FXP_DBI_PHYS          0x60000000u   /* dm_core; iatu at +0x1000 */
#define FXP_DBI_SIZE          0x4000u
#define FXP_ATU_PHYS          0x60001000u
#define FXP_PARF_SYS_CTRL     0x0u
#define FXP_PARF_PM_CTRL      0x20u
#define FXP_PARF_PHY_CTRL     0x40u
#define FXP_PARF_MHI_CLK_RST  0x174u
#define FXP_PARF_AXI_MSTR_WR  0x1a8u
#define FXP_PARF_LTSSM        0x1b0u
#define FXP_PARF_DBI_BASE     0x350u
#define FXP_PARF_SLV_SIZE     0x358u
#define FXP_PARF_ATU_BASE     0x634u
#define FXP_PARF_DEVICE_TYPE  0x1000u
#define FXP_LTSSM_EN          (1u << 8)
#define FXP_DBI_PORT_DEBUG1   0x72cu
#define FXP_DBI_MISC_CTRL_1   0x8bcu        /* RO_WR_EN BIT0 */
#define FXP_LINK_UP           (1u << 4)
#define FXP_IN_TRAINING       (1u << 29)
#define FXP_LINK_TRIES        10u
#define FXP_LINK_WAIT_MS      90u
#define FXP_PERST_GPIO        94u
#define FXP_PERST_MAP_PHYS    0x0f15c000u   /* TLMM tiles 0x0f100000 + 0x1000 * 94, 16 KiB aligned */
#define FXP_PERST_MAP_SIZE    0x4000u
#define FXP_PERST_OFF         ((FXP_PERST_GPIO * 0x1000u) - (FXP_PERST_MAP_PHYS - 0x0f100000u))
#define FXP_PERST_CTL         FWP_GPIO_CTL(1, 0, 2, 1)  /* dt: gpio, drv2, pull-down; output */

static vm_offset_t fxp_parf, fxp_dbi, fxp_perst;
static bool fxp_bhi_wanted;   /* fuxi_pcie=7 */
static bool fxp_wifi_wanted;  /* fuxi_pcie=8 */
static bool fxp_wifi_active;
static vm_offset_t fxp_epcfg;
static vm_offset_t fxp_bar0_va;
static vm_offset_t fxp_bar0_raw;
static vm_size_t fxp_bar0_map_size;
static uint32_t fxp_bar0_phys;
static uint32_t fxp_bar0_size;
static uint32_t fxp_bar0_flags;

static void
fxp_set(vm_offset_t base, uint32_t offset, uint32_t set, uint32_t clear)
{
	fxp_wr(base, offset, (fxp_rd(base, offset) & ~clear) | set);
}

/*
 * r126: requester ID -> SMMU stream table (qcom_pcie_config_sid_1_9_0). PARF + 0x2000 holds 256
 * words (BDF << 16 | stream offset << 8 | next), indexed by CRC-8 (poly 7, MSB first) of the BDF's
 * two bytes; PARF + 0x2c00 bit 0 is the bypass. dt iommu-map: rid 0 -> 0x1400, rid 0x100 -> 0x1401.
 * r127 records the original configuration and leaves both registers and table untouched.
 */
#define FXP_PARF_BDF_TO_SID   0x2000u
#define FXP_PARF_SID_BYPASS   0x2c00u

static uint8_t
fxp_bdf_crc8(uint16_t bdf)
{
	uint8_t crc = 0;
	const uint8_t bytes[2] = { (uint8_t)(bdf >> 8), (uint8_t)bdf };
	for (unsigned b = 0; b < 2; b++) {
		crc ^= bytes[b];
		for (int bit = 0; bit < 8; bit++) {
			crc = (crc & 0x80u) ? (uint8_t)((crc << 1) ^ 7u) : (uint8_t)(crc << 1);
		}
	}
	return crc;
}

static uint32_t fxp_sid_saved[256], fxp_sid_saved_bypass;
static bool fxp_sid_touched;

static void
fxp_log_sid_original(void)
{
	const uint32_t table = FXP_PARF_BDF_TO_SID;
	const uint8_t endpoint = fxp_bdf_crc8(0x100);
	const uint8_t sid1400 = fxp_bdf_crc8(0x1400), sid1401 = fxp_bdf_crc8(0x1401);

	printf("fuxi-pcie: sid table original bypass=%#x hash(0x100)=%#x entry=%#x"
	    " hash(0x1400)=%#x entry=%#x hash(0x1401)=%#x entry=%#x\n",
	    fxp_rd(fxp_parf, FXP_PARF_SID_BYPASS), endpoint, fxp_rd(fxp_parf, table + 4u * endpoint),
	    sid1400, fxp_rd(fxp_parf, table + 4u * sid1400), sid1401, fxp_rd(fxp_parf, table + 4u * sid1401));

	for (unsigned i = 0; i < 16; i += 4) {
		printf("fuxi-pcie: sid table original [%02x..%02x] %08x %08x %08x %08x\n", i, i + 3,
		    fxp_rd(fxp_parf, table + 4u * i), fxp_rd(fxp_parf, table + 4u * (i + 1)),
		    fxp_rd(fxp_parf, table + 4u * (i + 2)), fxp_rd(fxp_parf, table + 4u * (i + 3)));
	}
}

static void
fxp_config_sid(bool on)
{
	if (!fxp_parf) {
		return;
	}
	if (!on) {
		if (fxp_sid_touched) {
			for (unsigned i = 0; i < 256; i++) {
				fxp_wr(fxp_parf, FXP_PARF_BDF_TO_SID + 4 * i, fxp_sid_saved[i]);
			}
			fxp_wr(fxp_parf, FXP_PARF_SID_BYPASS, fxp_sid_saved_bypass);
			fxp_sid_touched = false;
			printf("fuxi-pcie: sid table restored bypass=%#x\n", fxp_rd(fxp_parf, FXP_PARF_SID_BYPASS));
		}
		return;
	}
	fxp_log_sid_original();
	unsigned used = 0;
	for (unsigned i = 0; i < 256; i++) {
		fxp_sid_saved[i] = fxp_rd(fxp_parf, FXP_PARF_BDF_TO_SID + 4 * i);
		used += fxp_sid_saved[i] != 0;
	}
	fxp_sid_saved_bypass = fxp_rd(fxp_parf, FXP_PARF_SID_BYPASS);
	fxp_sid_touched = true;
	for (unsigned i = 0; i < 256; i++) {
		fxp_wr(fxp_parf, FXP_PARF_BDF_TO_SID + 4 * i, 0);
	}
	fxp_set(fxp_parf, FXP_PARF_SID_BYPASS, 0, 1u);
	/* rid 0 hashes to entry 0 with offset 0: the zeroed word already says that. */
	const uint8_t h = fxp_bdf_crc8(0x100);
	fxp_wr(fxp_parf, FXP_PARF_BDF_TO_SID + 4 * h, (0x100u << 16) | (1u << 8));
	__asm__ volatile("dsb sy" ::: "memory");
	printf("fuxi-pcie: sid table before: %u words used, bypass=%#x; now hash(0x100)=%#x entry=%#x bypass=%#x\n",
	    used, fxp_sid_saved_bypass, h, fxp_rd(fxp_parf, FXP_PARF_BDF_TO_SID + 4 * h),
	    fxp_rd(fxp_parf, FXP_PARF_SID_BYPASS));
}

/* PERST# is active low: assert = drive 0. Level first, then output enable. */
/* gpio95 = pcie0_clkreq. Android DT (read on the phone for r120): pcie0_clkreq_default = function
 * pcie0_clk_req_n, bias-pull-up, drive-strength 2; sleep = function gpio. Upstream pinctrl-sm8550.c:
 * PINGROUP(95, pcie0_clk_req_n, ...) -> func 1 (func 0 = gpio). r119 had func 0, i.e. not muxed.
 * TLMM ctl: pull [1:0] (3 = up), func [5:2], drv [8:6] (0 = 2 mA), oe [9]. Default ctl = 0x7. */
#define FXP_CLKREQ_GPIO       95u
#define FXP_CLKREQ_OFF        ((FXP_CLKREQ_GPIO * 0x1000u) - (FXP_PERST_MAP_PHYS - 0x0f100000u))
#define FXP_CLKREQ_CTL_ON     ((1u << 2) | 3u)
static bool fxp_clkreq_logged;
static bool fxp_clkreq_muxed;
static uint32_t fxp_clkreq_saved;

/* loader_return stops PCIe with IRQs masked; the console cannot run there. */
static void fxp_stop_log(const char *fmt, ...) __printflike(1, 2);

static void
fxp_stop_log(const char *fmt, ...)
{
	char line[256];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	if (ml_get_interrupts_enabled()) {
		printf("%s", line);
	} else {
		loader_log_line(line);
	}
}

static void
fxp_clkreq_log(const char *what)
{
	uint32_t ctl = fxp_rd(fxp_perst, FXP_CLKREQ_OFF);
	fxp_stop_log("fuxi-pcie: gpio95 clkreq %s ctl=%#x (func %u pull %u drv %u mA oe %u) io=%#x\n", what, ctl,
	    (ctl >> 2) & 0xfu, ctl & 3u, (((ctl >> 6) & 7u) + 1) * 2, (ctl >> 9) & 1u, fxp_rd(fxp_perst, FXP_CLKREQ_OFF + 4));
}

/* Mux gpio95 to pcie0_clk_req_n (on), or put back the value found before muxing (off). */
static void
fxp_clkreq_mux(bool on)
{
	if (!fxp_perst) {
		return;
	}
	if (on && !fxp_clkreq_muxed) {
		fxp_clkreq_saved = fxp_rd(fxp_perst, FXP_CLKREQ_OFF);
		fxp_wr(fxp_perst, FXP_CLKREQ_OFF, FXP_CLKREQ_CTL_ON);
		fxp_clkreq_muxed = true;
		fxp_clkreq_log("muxed");
	} else if (!on && fxp_clkreq_muxed) {
		fxp_wr(fxp_perst, FXP_CLKREQ_OFF, fxp_clkreq_saved);
		fxp_clkreq_muxed = false;
		fxp_clkreq_log("restored");
	}
}

static void
fxp_perst_assert(bool assert)
{
	if (!fxp_clkreq_logged) {
		fxp_clkreq_log("found");
		fxp_clkreq_logged = true;
	}
	fxp_wr(fxp_perst, FXP_PERST_OFF + 4, assert ? 0 : FWP_GPIO_IO_OUT);
	fxp_wr(fxp_perst, FXP_PERST_OFF, FXP_PERST_CTL);
}

/* Byte/halfword reads of either PCI configuration header. */
static uint32_t
fxp_cfg(vm_offset_t base, uint32_t offset, unsigned bytes)
{
	uint32_t v = fxp_rd(base, offset & ~3u) >> ((offset & 3u) * 8);
	return bytes == 4 ? v : v & ((1u << (bytes * 8)) - 1);
}

/* Walk the PCI capability list for id, returning its config offset or 0. */
static uint32_t
fxp_find_cap(vm_offset_t base, uint8_t id)
{
	uint32_t p = fxp_cfg(base, 0x34, 1) & ~3u;
	for (unsigned n = 0; p >= 0x40 && n < 48; n++) {
		if (fxp_cfg(base, p, 1) == id) {
			return p;
		}
		p = fxp_cfg(base, p + 1, 1) & ~3u;
	}
	return 0;
}

static uint32_t
fxp_pcie_cap(vm_offset_t base)
{
	return fxp_find_cap(base, 0x10u);
}

static void
fxp_link_down(void)
{
#ifndef FXP_HOST_TEST
	if (fxp_bar0_va) {
		fxp_io_unmap_aligned(&fxp_bar0_raw, &fxp_bar0_map_size);
		fxp_bar0_va = 0;
	}
	if (fxp_epcfg) {
		ml_io_unmap(fxp_epcfg, FXP_MMIO_PAGE_SIZE);
		fxp_epcfg = 0;
	}
	if (fxp_dbi) {
		fxp_wr(fxp_dbi, 0x1200u + 0x04u, 0);
		fxp_wr(fxp_dbi, 0x1000u + 0x04u, 0);
	}
#endif
	fxp_wifi_active = false;
	if (fxp_perst) {
		fxp_perst_assert(true);
		delay_for_interval(1, NSEC_PER_MSEC);
		fxp_clkreq_mux(false);   /* put gpio95 back while the TLMM tile is still mapped */
		ml_io_unmap(fxp_perst, FXP_PERST_MAP_SIZE);
		fxp_perst = 0;
	}
	if (fxp_parf) {
		fxp_set(fxp_parf, FXP_PARF_LTSSM, 0, FXP_LTSSM_EN);
		fxp_config_sid(false);
		ml_io_unmap(fxp_parf, FXP_PARF_SIZE);
		fxp_parf = 0;
	}
	if (fxp_dbi) {
		ml_io_unmap(fxp_dbi, FXP_DBI_SIZE);
		fxp_dbi = 0;
	}
	printf("fuxi-pcie: link down, PERST asserted, LTSSM off\n");
}

/* r125: read-only look at the apps SMMU (0x15000000) for the WCN7850's stream. DT pcie0 iommu-map:
 * RID 0x0 -> 0x1400 (root port), RID 0x100 (bus 1, the radio) -> 0x1401. Same reading as smmu_look()
 * in hakios.wifi.c: sCR0 bit 3 = 16-bit streams (valid then in S2CR bit 10), bit 10 = unmatched
 * streams fault. Nothing is written; this decides how the radio may later reach its firmware. */
#define FXP_SMMU_PHYS   0x15000000u
static void
fxp_smmu_look(uint32_t sid)
{
	static const char *const kinds[] = { "translate", "BYPASS", "fault", "reserved" };
	vm_offset_t s = ml_io_map_unmappable(FXP_SMMU_PHYS, FXP_MMIO_PAGE_SIZE, VM_WIMG_IO);
	uint32_t scr0, idr0, n, matches, valid = 0, covering = 0;
	if (!s) {
		printf("fuxi-pcie: smmu map failed\n");
		return;
	}
	scr0 = fxp_rd(s, 0x000);
	idr0 = fxp_rd(s, 0x020);
	matches = idr0 & 0xffu;
	printf("fuxi-pcie: smmu scr0=%#x idr0=%#x idr1=%#x: %u match regs, unmatched streams %s\n", scr0, idr0,
	    fxp_rd(s, 0x024), matches, (scr0 & (1u << 10)) ? "FAULT" : "bypass");
	for (n = 0; n < matches && n < 0x100; n++) {
		uint32_t smr = fxp_rd(s, 0x800 + 4 * n), s2cr = fxp_rd(s, 0xc00 + 4 * n);
		uint32_t wide = scr0 & (1u << 3), id = smr & (wide ? 0xffffu : 0x7fffu);
		uint32_t mask = (smr >> 16) & (wide ? 0xffffu : 0x7fffu);
		if (!(wide ? (s2cr & (1u << 10)) : (smr >> 31))) {
			continue;
		}
		valid++;
		if (((id ^ sid) & ~mask) != 0) {
			continue;
		}
		covering++;
		printf("fuxi-pcie: smmu smr%u=%#x (id %#x mask %#x) covers %#x: s2cr=%#x %s cb %u\n", n, smr, id,
		    mask, sid, s2cr, kinds[(s2cr >> 16) & 3u], s2cr & 0xffu);
	}
	printf("fuxi-pcie: smmu %u of %u match regs valid, %u cover stream %#x%s\n", valid, matches, covering, sid,
	    covering ? "" : " (nothing set up for it)");
	ml_io_unmap(s, FXP_MMIO_PAGE_SIZE);
}

/*
 * Standalone PCIe stage-1 domain. The 4 KiB stage-1 format and register
 * programming follow hakios.fuxi_touch_dma.h, but no touch state is shared.
 */
#define FXP_SMMU_SIZE          0xd0000u
#define FXP_S1_PAGE            4096u
#define FXP_S1_IOVA            0x200000u
#define FXP_S1_L3_COUNT        5u
#define FXP_S1_TABLE_BYTES     ((2u + FXP_S1_L3_COUNT) * FXP_S1_PAGE)
#define FXP_BHI_SBL_MAX        (512u * 1024u)
#define FXP_FW_MAX_BYTES       (8u * 1024u * 1024u)
#define FXP_RW_IOVA            (FXP_S1_IOVA + FXP_FW_MAX_BYTES)
#define FXP_RW_BYTES           (128u * 1024u)
#define FXP_S1_ALLOC_BYTES     (FXP_FW_MAX_BYTES + FXP_RW_BYTES)
/* RW region offsets relative to FXP_RW_IOVA (0xa00000): strictly disjoint, 4 KiB aligned */
#define FXP_MHI_CHAN_CTXT_OFF  0x00000u /* 128 * 44 = 5632 B (reserve 8 KiB) */
#define FXP_MHI_ER_CTXT_OFF    0x02000u /* 2 * 44 = 88 B */
#define FXP_MHI_CMD_CTXT_OFF   0x03000u /* 1 * 44 = 44 B */
#define FXP_MHI_BHIE_TAB_OFF   0x04000u /* up to 32 * 16 = 512 B */
#define FXP_MHI_CMD_RING_OFF   0x05000u /* 128 * 16 = 2048 B */
#define FXP_MHI_ER0_RING_OFF   0x06000u /* 32 * 16 = 512 B */
#define FXP_MHI_ER1_RING_OFF   0x07000u /* 256 * 16 = 4096 B */
#define FXP_MSI_OFF            0x08000u /* 4 KiB */
#define FXP_MHI_IPCR_TX_OFF    0x09000u /* ch 20: 64 * 16 = 1024 B */
#define FXP_MHI_IPCR_RX_OFF    0x0a000u /* ch 21: 64 * 16 = 1024 B */
#define FXP_MHI_IPCR_BUF_OFF   0x0b000u /* 16 * 4096 = 64 KiB RX + 4 KiB TX */
#define FXP_MSI_IOVA           (FXP_RW_IOVA + FXP_MSI_OFF)
#define FXP_WCN7850_SID        0x1401u
#define FXP_S1_SMR(n)          (0x800u + 4u * (n))
#define FXP_S1_S2CR(n)         (0xc00u + 4u * (n))
#define FXP_S1_CBAR(n)         (0x1000u + 4u * (n))
#define FXP_S1_CBA2R(n)        (0x1800u + 4u * (n))
#define FXP_S1_SMR_VALID       (1u << 31)
#define FXP_S1_CB_FSR          0x58u
/* r129: CB_FSR[10:9] is FORMAT (0x400 = AArch64), not a fault. Same mask as Linux
 * ARM_SMMU_CB_FSR_FAULT: MULTI|SS|UUT|ASF|TLBLKF|TLBMCF|EF|PF|AFF|TF. */
#define FXP_S1_FSR_FAULT       0xc00001feu
#define FXP_S1_CB_TLBIASID     0x610u
#define FXP_S1_CB_TLBSYNC      0x7f0u
#define FXP_S1_CB_TLBSTATUS    0x7f4u

enum {
	FXP_S1_SCTLR, FXP_S1_TCR2, FXP_S1_TTBR0_LO, FXP_S1_TTBR0_HI,
	FXP_S1_TCR, FXP_S1_MAIR0, FXP_S1_CB_REGS,
};
static const uint32_t fxp_s1_cb_offset[FXP_S1_CB_REGS] = {
	0x00u, 0x10u, 0x20u, 0x24u, 0x30u, 0x38u,
};

struct fxp_s1_regs {
	uint32_t smr, s2cr, cbar, cba2r, cb[FXP_S1_CB_REGS];
};

struct fxp_s1 {
	vm_offset_t smmu, cb, buffer, tables;
	uint32_t slot, bank;
	struct fxp_s1_regs saved;
	bool cb_touched, stream_touched;
};

struct fxp_s1_faults {
	uint32_t gfsr, syn0, syn1, syn2, fsr, far_lo, far_hi, cb_syn0;
};

extern uint64_t kvtophys(vm_offset_t va);

static void
fxp_s1_wr(vm_offset_t base, uint32_t offset, uint32_t value)
{
	uintptr_t address = (uintptr_t)base + offset;
	/* The firmware's MMIO emulation decodes a general-register store. */
	__asm__ volatile("str %w0, [%1]\n\tdsb sy" :: "r"(value), "r"(address) : "memory");
}

static bool
fxp_s1_sync(const struct fxp_s1 *d)
{
	fxp_s1_wr(d->cb, FXP_S1_CB_TLBIASID, d->bank + 1u);
	fxp_s1_wr(d->cb, FXP_S1_CB_TLBSYNC, 0);
	return fxp_wait_bits(d->cb, FXP_S1_CB_TLBSTATUS, 1, 0, 1000, 1);
}

static struct fxp_s1_regs
fxp_s1_read(const struct fxp_s1 *d)
{
	struct fxp_s1_regs r = {
		.smr = fxp_rd(d->smmu, FXP_S1_SMR(d->slot)),
		.s2cr = fxp_rd(d->smmu, FXP_S1_S2CR(d->slot)),
		.cbar = fxp_rd(d->smmu, FXP_S1_CBAR(d->bank)),
		.cba2r = fxp_rd(d->smmu, FXP_S1_CBA2R(d->bank)),
	};
	for (unsigned i = 0; i < FXP_S1_CB_REGS; i++) {
		r.cb[i] = fxp_rd(d->cb, fxp_s1_cb_offset[i]);
	}
	return r;
}

static bool __attribute__((unused))
fxp_s1_equal(const struct fxp_s1_regs *a, const struct fxp_s1_regs *b)
{
	return a->smr == b->smr && a->s2cr == b->s2cr &&
	       a->cbar == b->cbar && a->cba2r == b->cba2r &&
	       memcmp(a->cb, b->cb, sizeof(a->cb)) == 0;
}

static void
fxp_s1_log(const struct fxp_s1 *d, const char *stage, const struct fxp_s1_regs *r, bool ok)
{
	printf("fuxi-pcie: smmu s1 %s sid=%#x slot=%u cb=%u SMR=%#x S2CR=%#x TTBR=%#x:%08x SCTLR=%#x"
	    " CBAR=%#x CBA2R=%#x TCR2=%#x TCR=%#x MAIR0=%#x ok=%u\n",
	    stage, FXP_WCN7850_SID, d->slot, d->bank, r->smr, r->s2cr, r->cb[FXP_S1_TTBR0_HI],
	    r->cb[FXP_S1_TTBR0_LO], r->cb[FXP_S1_SCTLR], r->cbar, r->cba2r,
	    r->cb[FXP_S1_TCR2], r->cb[FXP_S1_TCR], r->cb[FXP_S1_MAIR0], (unsigned)ok);
}

static struct fxp_s1_faults
fxp_s1_faults(const struct fxp_s1 *d)
{
	return (struct fxp_s1_faults){
		.gfsr = d->smmu ? fxp_rd(d->smmu, 0x48) : UINT32_MAX,
		.syn0 = d->smmu ? fxp_rd(d->smmu, 0x50) : UINT32_MAX,
		.syn1 = d->smmu ? fxp_rd(d->smmu, 0x54) : UINT32_MAX,
		.syn2 = d->smmu ? fxp_rd(d->smmu, 0x58) : UINT32_MAX,
		.fsr = d->cb ? fxp_rd(d->cb, FXP_S1_CB_FSR) : UINT32_MAX,
		.far_lo = d->cb ? fxp_rd(d->cb, 0x60) : UINT32_MAX,
		.far_hi = d->cb ? fxp_rd(d->cb, 0x64) : UINT32_MAX,
		.cb_syn0 = d->cb ? fxp_rd(d->cb, 0x68) : UINT32_MAX,
	};
}

static bool
fxp_s1_select(struct fxp_s1 *d)
{
	d->smmu = ml_io_map_unmappable(FXP_SMMU_PHYS, FXP_SMMU_SIZE, VM_WIMG_IO);
	if (!d->smmu) {
		printf("fuxi-pcie: smmu s1 register map failed\n");
		return false;
	}
	const uint32_t scr0 = fxp_rd(d->smmu, 0x00), id0 = fxp_rd(d->smmu, 0x20);
	const uint32_t id1 = fxp_rd(d->smmu, 0x24), id2 = fxp_rd(d->smmu, 0x28);
	const uint32_t groups = id0 & 255u, banks = id1 & 255u;
	const uint32_t pages = 2u << ((id1 >> 28) & 7u);
	if ((scr0 & 9u) || !(scr0 & (1u << 10)) || !(id0 & (1u << 30)) || !(id0 & (1u << 27)) ||
	    !(id2 & (1u << 12)) || ((id2 >> 4) & 15u) < 1 || ((id2 >> 8) & 15u) < 1 ||
	    (id1 >> 31) || groups == 0 || groups > 128 || banks < 2 ||
	    banks > pages || (pages + banks) * FXP_S1_PAGE > FXP_SMMU_SIZE) {
		printf("fuxi-pcie: smmu s1 unsupported layout sCR0=%#x IDR0=%#x IDR1=%#x IDR2=%#x\n",
		    scr0, id0, id1, id2);
		return false;
	}

	bool in_use[256] = {0};
	d->slot = UINT32_MAX;
	for (uint32_t i = 0; i < groups; i++) {
		uint32_t smr = fxp_rd(d->smmu, FXP_S1_SMR(i));
		if (smr & FXP_S1_SMR_VALID) {
			uint32_t mask = (smr >> 16) & 0x7fffu;
			if (((smr ^ FXP_WCN7850_SID) & 0x7fffu & ~mask) == 0) {
				printf("fuxi-pcie: smmu s1 stream %#x already covered by SMR%u=%#x\n",
				    FXP_WCN7850_SID, i, smr);
				return false;
			}
			in_use[fxp_rd(d->smmu, FXP_S1_S2CR(i)) & 255u] = true;
		} else if (d->slot == UINT32_MAX) {
			d->slot = i;
		}
	}
	/* Skip stage-2-only banks and the last bank reserved by board firmware. */
	for (uint32_t i = (id1 >> 16) & 255u; d->slot != UINT32_MAX && i + 1 < banks; i++) {
		vm_offset_t cb = d->smmu + (pages + i) * FXP_S1_PAGE;
		if (!in_use[i] && !(fxp_rd(cb, fxp_s1_cb_offset[FXP_S1_SCTLR]) & 1u) &&
		    fxp_rd(cb, FXP_S1_CB_FSR) == 0) {
			d->bank = i;
			d->cb = cb;
			d->saved = fxp_s1_read(d);
			return true;
		}
	}
	printf("fuxi-pcie: smmu s1 no free stream slot or idle context bank\n");
	return false;
}

static void
fxp_s1_clean(vm_offset_t va, size_t bytes)
{
	uint64_t ctr;
	__asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
	uintptr_t line = 4u << ((ctr >> 16) & 15u);
	for (uintptr_t p = va & ~(line - 1); p < va + bytes; p += line) {
		__asm__ volatile("dc cvac, %0" :: "r"(p) : "memory");
	}
	__asm__ volatile("dsb sy" ::: "memory");
}

static void
fxp_s1_inval(vm_offset_t va, size_t bytes)
{
	uint64_t ctr;
	__asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
	uintptr_t line = 4u << ((ctr >> 16) & 15u);
	for (uintptr_t p = va & ~(line - 1); p < va + bytes; p += line) {
		__asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
	}
	__asm__ volatile("dsb sy" ::: "memory");
}

static uint64_t
fxp_s1_page_pa(vm_offset_t va)
{
	uint64_t pa = kvtophys(va);
	return pa < (1ULL << 36) && !(pa & (FXP_S1_PAGE - 1u)) ? pa : 0;
}

static uint64_t
fxp_s1_prepare(struct fxp_s1 *d, const uint8_t *fw, uint32_t fw_copy)
{
	const kmem_flags_t flags = KMA_KOBJECT | KMA_ZERO | KMA_DATA;
	if (kmem_alloc(kernel_map, &d->buffer, round_page(FXP_S1_ALLOC_BYTES), flags,
	    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS ||
	    kmem_alloc(kernel_map, &d->tables, round_page(FXP_S1_TABLE_BYTES), flags,
	    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		printf("fuxi-pcie: smmu s1 wired page allocation failed\n");
		return 0;
	}
	uint64_t pa[2u + FXP_S1_L3_COUNT];
	for (unsigned i = 0; i < 2u + FXP_S1_L3_COUNT; i++) {
		pa[i] = fxp_s1_page_pa(d->tables + i * FXP_S1_PAGE);
		if (!pa[i]) {
			printf("fuxi-pcie: smmu s1 invalid table page L%u\n", i + 1);
			return 0;
		}
	}
	uint64_t *l1 = (void *)d->tables;
	uint64_t *l2 = (void *)(d->tables + FXP_S1_PAGE);
	uint64_t *l3 = (void *)(d->tables + 2u * FXP_S1_PAGE);
	l1[0] = pa[1] | 3u;
	for (uint32_t t = 0; t < FXP_S1_L3_COUNT; t++) {
		l2[(FXP_S1_IOVA >> 21) + t] = pa[2u + t] | 3u;
	}
	/* Stage-1 4 KiB pages, AF, inner-shareable, nG: RO firmware + RW MHI/MSI/IPCR area. */
	const uint64_t ro_pte = 3u | (1u << 10) | (3u << 8) | (3u << 6) | (1u << 11);
	const uint64_t rw_pte = 3u | (1u << 10) | (3u << 8) | (1u << 6) | (1u << 11);
	const uint32_t fw_pages = FXP_FW_MAX_BYTES / FXP_S1_PAGE;
	const uint32_t total_pages = FXP_S1_ALLOC_BYTES / FXP_S1_PAGE;
	for (uint32_t i = 0; i < total_pages; i++) {
		uint64_t page = fxp_s1_page_pa(d->buffer + i * FXP_S1_PAGE);
		if (!page) {
			printf("fuxi-pcie: smmu s1 invalid DMA page %u\n", i);
			return 0;
		}
		l3[i] = page | (i >= fw_pages ? rw_pte : ro_pte);
	}

	if (fw_copy > FXP_FW_MAX_BYTES) {
		fw_copy = FXP_FW_MAX_BYTES;
	}
	memcpy((void *)d->buffer, fw, fw_copy);
	fxp_s1_clean(d->buffer, FXP_S1_ALLOC_BYTES);
	fxp_s1_clean(d->tables, FXP_S1_TABLE_BYTES);
	return pa[0];
}

static bool
fxp_s1_route(struct fxp_s1 *d, uint64_t ttbr)
{
	const struct fxp_s1_regs want = {
		.smr = FXP_S1_SMR_VALID | FXP_WCN7850_SID, .s2cr = d->bank,
		.cbar = 0x1f300u, .cba2r = 1,
		.cb = {
			[FXP_S1_SCTLR] = 0x1127u,
			[FXP_S1_TCR2] = 1u | (1u << 4) | (7u << 15),
			[FXP_S1_TTBR0_LO] = (uint32_t)ttbr,
			[FXP_S1_TTBR0_HI] = (uint32_t)(ttbr >> 32) | ((d->bank + 1u) << 16),
			[FXP_S1_TCR] = 28u | (1u << 8) | (1u << 10) | (3u << 12) | (1u << 23),
			[FXP_S1_MAIR0] = 0x44u,
		},
	};
	d->cb_touched = true;
	fxp_s1_wr(d->cb, fxp_s1_cb_offset[FXP_S1_SCTLR], 0);
	fxp_s1_wr(d->smmu, FXP_S1_CBAR(d->bank), want.cbar);
	fxp_s1_wr(d->smmu, FXP_S1_CBA2R(d->bank), want.cba2r);
	for (unsigned i = 1; i < FXP_S1_CB_REGS; i++) {
		fxp_s1_wr(d->cb, fxp_s1_cb_offset[i], want.cb[i]);
	}
	fxp_s1_wr(d->cb, fxp_s1_cb_offset[FXP_S1_SCTLR], want.cb[FXP_S1_SCTLR]);
	d->stream_touched = true;
	fxp_s1_wr(d->smmu, FXP_S1_S2CR(d->slot), want.s2cr);
	fxp_s1_wr(d->smmu, FXP_S1_SMR(d->slot), want.smr);

	const bool synced = fxp_s1_sync(d);
	const struct fxp_s1_regs actual = fxp_s1_read(d);
	/*
	 * r128: verify only the functional routing state, matching the proven
	 * touch DMA driver (hakios.fuxi_touch_dma.h). SCTLR bit 12 and TCR2
	 * bits 5-6 are hardware-reflected/RAZ bits that never read back exactly
	 * as written, so an exact fxp_s1_equal() compare wrongly reported ok=0
	 * on r127, aborted the BHI, and the strict teardown then took an
	 * external abort on the global CBAR. Require TTBR0/CBAR/CBA2R exact and
	 * the stage-1 MMU enable bit, plus a clean TLB sync and no new CB fault.
	 */
	const bool routed = actual.cb[FXP_S1_TTBR0_LO] == want.cb[FXP_S1_TTBR0_LO] &&
	    actual.cb[FXP_S1_TTBR0_HI] == want.cb[FXP_S1_TTBR0_HI] &&
	    actual.cbar == want.cbar && actual.cba2r == want.cba2r &&
	    (actual.cb[FXP_S1_SCTLR] & 1u) &&
	    actual.smr == want.smr && (actual.s2cr & 0xffu) == (want.s2cr & 0xffu);
	const bool no_fault = (fxp_rd(d->cb, FXP_S1_CB_FSR) & FXP_S1_FSR_FAULT) == 0;
	const bool ok = synced && routed && no_fault;
	fxp_s1_log(d, "route readback", &actual, ok);
	if (!ok) {
		fxp_s1_log(d, "route expected", &want, true);
		printf("fuxi-pcie: smmu s1 route tlb_sync=%u routed=%u fsr=%#x\n",
		    (unsigned)synced, (unsigned)routed, fxp_rd(d->cb, FXP_S1_CB_FSR));
	}
	return ok;
}

static bool
fxp_s1_restore(struct fxp_s1 *d, struct fxp_s1_regs *restored, uint32_t *fsr)
{
	if (!d->cb_touched) {
		return true;
	}
	if (d->stream_touched) {
		fxp_s1_wr(d->smmu, FXP_S1_SMR(d->slot), d->saved.smr);
		fxp_s1_wr(d->smmu, FXP_S1_S2CR(d->slot), d->saved.s2cr);
	}
	fxp_s1_wr(d->cb, fxp_s1_cb_offset[FXP_S1_SCTLR], 0);
	const bool disabled = !(fxp_rd(d->cb, fxp_s1_cb_offset[FXP_S1_SCTLR]) & 1u);
	const bool synced = fxp_s1_sync(d);
	/* The selected bank originally had no fault. Its FSR fault bits are W1C. Leave sGFSR alone. */
	uint32_t fault = fxp_rd(d->cb, FXP_S1_CB_FSR) & FXP_S1_FSR_FAULT;
	if (fault) {
		fxp_s1_wr(d->cb, FXP_S1_CB_FSR, fault);
	}
	/*
	 * r129: do not write the original CBAR/CBA2R or context registers back. On r127/r128 the
	 * firmware's SMMU access emulation accepted CBAR=0x1f300 but injected a synchronous
	 * external abort (_fxp_bhi_sbl+0x6d4, smmu+0x1018) for the saved value, panicking XNU.
	 * With the stream match restored to its original (invalid) SMR and the bank's MMU off,
	 * no transaction can reach this bank, so the leftover CBAR is inert.
	 */
	*restored = fxp_s1_read(d);
	*fsr = fxp_rd(d->cb, FXP_S1_CB_FSR);
	return disabled && synced && (*fsr & FXP_S1_FSR_FAULT) == 0 &&
	    restored->smr == d->saved.smr && restored->s2cr == d->saved.s2cr &&
	    !(restored->cb[FXP_S1_SCTLR] & 1u);
}

#define FXP_BHI_IMGADDR_LO  0x08u
#define FXP_BHI_IMGADDR_HI  0x0cu
#define FXP_BHI_IMGSIZE     0x10u
#define FXP_BHI_IMGTXDB     0x18u
#define FXP_BHI_INTVEC      0x20u
#define FXP_BHI_EXECENV     0x28u
#define FXP_BHI_STATUS      0x2cu
#define FXP_BHI_ERRCODE     0x30u
#define FXP_BHI_ERRDBG3     0x3cu
#define FXP_PCI_MEM          0x2u
#define FXP_PCI_MASTER       0x4u
/* Device Status is the upper half of the Device Control/Status word. */
#define FXP_PCI_TRANS_PENDING (1u << 21)
extern const uint8_t *hakios_image_file(const char *dir, const char *name, uint64_t *size, int *disk_out);

static bool
fxp_pci_command(vm_offset_t base, uint32_t set, uint32_t clear)
{
	uint32_t cmd = fxp_rd(base, 0x04);
	if (cmd == UINT32_MAX) {
		return false;
	}
	uint32_t want = ((cmd & 0xffffu) & ~clear) | set;
	if ((cmd & 0xffffu) != want) {
		fxp_wr(base, 0x04, want);
	}
	cmd = fxp_rd(base, 0x04);
	return cmd != UINT32_MAX && (cmd & (set | clear)) == set;
}

static bool
fxp_bhi_stop_dma(vm_offset_t ep, uint32_t cap, bool master_attempted)
{
	const bool ep_off = fxp_pci_command(ep, 0, FXP_PCI_MASTER);
	const bool rc_off = fxp_pci_command(fxp_dbi, 0, FXP_PCI_MASTER);
	if (!master_attempted) {
		return ep_off && rc_off;
	}
	const bool drained = ep_off && rc_off && cap >= 0x40u && cap <= 0xf4u &&
	    fxp_wait_bits(ep, cap + 8, FXP_PCI_TRANS_PENDING, 0, 200, 100);
	if (drained) {
		return true;
	}
	/* A timeout, missing cap, or failed config read can leave PCIe requests pending. */
	fxp_perst_assert(true);
	delay_for_interval(10, NSEC_PER_MSEC);
	const bool held = fxp_rd(fxp_perst, FXP_PERST_OFF) == FXP_PERST_CTL &&
	    !(fxp_rd(fxp_perst, FXP_PERST_OFF + 4) & FWP_GPIO_IO_OUT);
	fxp_stop_log("fuxi-pcie: bhi DMA drain not verified, PERST asserted=%u ep_master_off=%u rc_master_off=%u\n",
	    (unsigned)held, (unsigned)ep_off, (unsigned)rc_off);
	return held;
}

struct fxp_msi_state {
	bool saved, has_msi, is64;
	uint32_t lnk_off, msi_off;
	uint32_t orig_lnkctl, orig_msictl, orig_addr_lo, orig_addr_hi, orig_data;
	uint32_t orig_imsi_lo, orig_imsi_hi, orig_imsi_en, orig_imsi_mask;
};

/* WCN7850 BAR0 window helper matching ath12k_pci_select_window / WifiProbe.cpp. */
static uint32_t
fxp_wcn_sel(vm_offset_t m, uint32_t off, uint32_t *win)
{
	if (off < 0x80000u) {
		return off;
	}
	uint32_t window = (off >> 19) & 0x3fu;
	if (window != *win) {
		fxp_wr(m, 0x310cu, 0x40000000u | window);
		(void)fxp_rd(m, 0x310cu);
		*win = window;
	}
	if (off >= 0x1e0e100u && off <= 0x1e0effcu) {
		return (off - 0x1e0e100u) & 0x7ffffu;
	}
	return 0x80000u + (off & 0x7ffffu);
}

static uint32_t
fxp_wcn_rd(vm_offset_t m, uint32_t off, uint32_t *win)
{
	return fxp_rd(m, fxp_wcn_sel(m, off, win));
}

static void
fxp_wcn_wr(vm_offset_t m, uint32_t off, uint32_t val, uint32_t *win)
{
	fxp_wr(m, fxp_wcn_sel(m, off, win), val);
}

/* ath12k_pci_sw_reset() / chipPowerUp() before BHI download. */
static void
fxp_wcn_sw_reset(vm_offset_t ep, vm_offset_t m, uint32_t bhi, uint32_t bar_size, uint32_t bar0_val)
{
	if (bar_size < 0x100000u) {
		printf("fuxi-pcie: wcn sw_reset skipped (bar_size=%#x)\n", bar_size);
		return;
	}
	uint32_t win = UINT32_MAX, v = 0;
	for (unsigned i = 0; i < 5; i++) {
		v = fxp_wcn_rd(m, 0x1e081b0u, &win);
		if (v == 0x111u) {
			break;
		}
		if (v == UINT32_MAX) {
			delay_for_interval(5, NSEC_PER_MSEC);
		}
		fxp_wcn_wr(m, 0x1e081b0u, 0x111u, &win);
		v = fxp_wcn_rd(m, 0x1e081b0u, &win);
	}
	uint32_t ltssm = v;
	uint32_t hot304 = fxp_wcn_rd(m, 0x1e40304u, &win);
	uint32_t hot338 = fxp_wcn_rd(m, 0x1e38338u, &win);
	if (hot304 != UINT32_MAX) {
		fxp_wcn_wr(m, 0x1e40304u, hot304 | 0x10u, &win);
	}
	delay_for_interval(5, NSEC_PER_MSEC);
	fxp_wcn_wr(m, 0x1e08228u, 0xffffffffu, &win);
	uint32_t qf = fxp_wcn_rd(m, 0x1f8031cu, &win);
	if (qf != UINT32_MAX) {
		fxp_wcn_wr(m, 0x1f8031cu, qf & ~0x4u, &win);
	}
	fxp_wr(m, 0x360u, 0);
	fxp_wr(m, 0x368u, 0);
	fxp_wr(m, 0x394u, 0);
	fxp_wr(m, 0x39cu, 0);
	uint32_t bhie_off = fxp_rd(m, 0x2cu);
	if (bhie_off >= 0x40u && bhie_off + 0x80u <= bar_size && !(bhie_off & 3u)) {
		fxp_wr(m, bhie_off + 0x3cu, 0);
		fxp_wr(m, bhie_off + 0x44u, 0);
		fxp_wr(m, bhie_off + 0x70u, 0);
		fxp_wr(m, bhie_off + 0x78u, 0);
	}
	uint32_t cookie = fxp_wcn_rd(m, 0x1f80500u, &win);
	uint32_t warm = fxp_wcn_rd(m, 0x1f80504u, &win);
	delay_for_interval(10, NSEC_PER_MSEC);
	fxp_wcn_wr(m, 0x1f80504u, 0, &win);
	delay_for_interval(10, NSEC_PER_MSEC);
	uint32_t cause = fxp_wcn_rd(m, 0x1f8060cu, &win);

	uint32_t g0 = fxp_rd(m, 0x3008u);
	fxp_wr(m, 0x3008u, g0 | 1u);
	(void)fxp_rd(m, 0x3008u);
	delay_for_interval(10, NSEC_PER_MSEC);
	fxp_wr(m, 0x3008u, g0 & ~1u);
	(void)fxp_rd(m, 0x3008u);
	delay_for_interval(10, NSEC_PER_MSEC);
	uint32_t g1 = fxp_rd(m, 0x3008u);
	fxp_wr(m, 0x310cu, 0x40000000u);
	(void)fxp_rd(m, 0x310cu);

	uint32_t ep_id = UINT32_MAX;
	for (unsigned i = 0; i < 50; i++) {
		ep_id = fxp_rd(ep, 0);
		if (ep_id != UINT32_MAX) {
			break;
		}
		delay_for_interval(1, NSEC_PER_MSEC);
	}
	bool recovered = false;
	if (ep_id == 0x110717cbu &&
	    ((fxp_rd(ep, 0x10) & ~0xfu) != (bar0_val & ~0xfu) || (fxp_rd(ep, 0x04) & 6u) != 6u)) {
		fxp_wr(ep, 0x10, bar0_val);
		fxp_wr(ep, 0x14, 0);
		(void)fxp_pci_command(ep, FXP_PCI_MEM | FXP_PCI_MASTER, 0);
		recovered = true;
	}
	bool mhi_clr = false;
	if (ep_id == 0x110717cbu) {
		fxp_wr(m, 0x38u, 2u); /* MHI_CTRL_RESET */
		mhi_clr = fxp_wait_bits(m, 0x38u, 2u, 0, 500, 1000);
		fxp_wr(m, bhi + FXP_BHI_INTVEC, 0);
	}
	printf("fuxi-pcie: wcn sw_reset ltssm=%#x hot=%#x/%#x cookie=%#x warm=%#x cause=%#x grst=%#x->%#x"
	    " ep_id=%#x rec=%u mhi_clr=%u ver=%#x ctrl=%#x status=%#x ee=%#x bhi_st=%#x\n",
	    ltssm, hot304, hot338, cookie, warm, cause, g0, g1, ep_id, (unsigned)recovered,
	    (unsigned)mhi_clr, fxp_rd(m, 0x08u), fxp_rd(m, 0x38u), fxp_rd(m, 0x48u),
	    fxp_rd(m, bhi + FXP_BHI_EXECENV), fxp_rd(m, bhi + FXP_BHI_STATUS));
}

static void
fxp_ep_msi_setup(vm_offset_t ep, uint32_t cap, bool on, struct fxp_msi_state *s)
{
	if (!on) {
		if (!s->saved) {
			return;
		}
		if (fxp_rd(ep, 0) != UINT32_MAX) {
			if (s->has_msi) {
				fxp_wr(ep, s->msi_off + 4u, s->orig_addr_lo);
				if (s->is64) {
					fxp_wr(ep, s->msi_off + 8u, s->orig_addr_hi);
					fxp_wr(ep, s->msi_off + 0xcu, s->orig_data);
				} else {
					fxp_wr(ep, s->msi_off + 8u, s->orig_data);
				}
				fxp_wr(ep, s->msi_off, s->orig_msictl);
			}
			if (s->lnk_off) {
				fxp_wr(ep, s->lnk_off, s->orig_lnkctl);
			}
		}
		if (fxp_dbi) {
			fxp_wr(fxp_dbi, 0x820u, s->orig_imsi_lo);
			fxp_wr(fxp_dbi, 0x824u, s->orig_imsi_hi);
			fxp_wr(fxp_dbi, 0x82cu, s->orig_imsi_mask);
			fxp_wr(fxp_dbi, 0x828u, s->orig_imsi_en);
		}
		s->saved = false;
		return;
	}
	memset(s, 0, sizeof(*s));
	s->saved = true;
	s->lnk_off = (cap && cap <= 0xecu) ? cap + 0x10u : 0;
	if (s->lnk_off) {
		s->orig_lnkctl = fxp_rd(ep, s->lnk_off);
		fxp_wr(ep, s->lnk_off, s->orig_lnkctl & ~3u); /* disable ASPM L0s/L1 */
	}
	if (fxp_dbi) {
		s->orig_imsi_lo = fxp_rd(fxp_dbi, 0x820u);
		s->orig_imsi_hi = fxp_rd(fxp_dbi, 0x824u);
		s->orig_imsi_en = fxp_rd(fxp_dbi, 0x828u);
		s->orig_imsi_mask = fxp_rd(fxp_dbi, 0x82cu);
		uint32_t st = fxp_rd(fxp_dbi, 0x830u);
		if (st) {
			fxp_wr(fxp_dbi, 0x830u, st);
		}
		fxp_wr(fxp_dbi, 0x820u, FXP_MSI_IOVA);
		fxp_wr(fxp_dbi, 0x824u, 0);
		fxp_wr(fxp_dbi, 0x82cu, 0);
		fxp_wr(fxp_dbi, 0x828u, 0xffffffffu);
	}
	uint32_t msi = fxp_find_cap(ep, 0x05u);
	if (msi && msi <= 0xecu) {
		s->has_msi = true;
		s->msi_off = msi;
		s->orig_msictl = fxp_rd(ep, msi);
		s->is64 = (s->orig_msictl & (1u << 23)) != 0;
		s->orig_addr_lo = fxp_rd(ep, msi + 4u);
		s->orig_addr_hi = s->is64 ? fxp_rd(ep, msi + 8u) : 0;
		s->orig_data = fxp_rd(ep, msi + (s->is64 ? 0xcu : 8u));
		uint32_t mmc = (s->orig_msictl >> 17) & 7u;
		uint32_t mme = mmc < 2u ? mmc : 2u;
		fxp_wr(ep, msi + 4u, FXP_MSI_IOVA);
		if (s->is64) {
			fxp_wr(ep, msi + 8u, 0);
			fxp_wr(ep, msi + 0xcu, 0);
		} else {
			fxp_wr(ep, msi + 8u, 0);
		}
		fxp_wr(ep, msi, (s->orig_msictl & ~((7u << 20) | (1u << 16))) | (mme << 20) | (1u << 16));
		printf("fuxi-pcie: ep msi cap=%#x is64=%u mmc=%u mme=%u ctl=%#x lnkctl=%#x->%#x\n",
		    msi, (unsigned)s->is64, mmc, mme, fxp_rd(ep, msi), s->orig_lnkctl,
		    s->lnk_off ? fxp_rd(ep, s->lnk_off) : UINT32_MAX);
	} else {
		printf("fuxi-pcie: ep msi capability not found\n");
	}
}

struct __attribute__((packed)) fxp_mhi_chan_ctxt {
	uint32_t chcfg;
	uint32_t chtype;
	uint32_t erindex;
	uint64_t rbase;
	uint64_t rlen;
	uint64_t rp;
	uint64_t wp;
};

struct __attribute__((packed)) fxp_mhi_er_ctxt {
	uint32_t intmod;
	uint32_t ertype;
	uint32_t msivec;
	uint64_t rbase;
	uint64_t rlen;
	uint64_t rp;
	uint64_t wp;
};

struct __attribute__((packed)) fxp_mhi_cmd_ctxt {
	uint32_t rsvd[3];
	uint64_t rbase;
	uint64_t rlen;
	uint64_t rp;
	uint64_t wp;
};

struct fxp_mhi_tre {
	uint64_t ptr;
	uint32_t dword[2];
};

struct fxp_bhie_vec {
	uint64_t addr;
	uint64_t size;
};

_Static_assert(sizeof(struct fxp_mhi_chan_ctxt) == 44, "mhi chan ctxt");
_Static_assert(sizeof(struct fxp_mhi_er_ctxt) == 44, "mhi er ctxt");
_Static_assert(sizeof(struct fxp_mhi_cmd_ctxt) == 44, "mhi cmd ctxt");
_Static_assert(sizeof(struct fxp_mhi_tre) == 16, "mhi tre");
_Static_assert(sizeof(struct fxp_bhie_vec) == 16, "bhie vec");
_Static_assert(FXP_MHI_CHAN_CTXT_OFF + 128u * sizeof(struct fxp_mhi_chan_ctxt) <= FXP_MHI_ER_CTXT_OFF, "chan/er overlap");
_Static_assert(FXP_MHI_IPCR_BUF_OFF + 17u * FXP_S1_PAGE <= FXP_RW_BYTES, "rw bounds");

static void
fxp_mhi_db(vm_offset_t m, uint32_t off, uint64_t val)
{
	fxp_wr(m, off + 4u, (uint32_t)(val >> 32));
	fxp_wr(m, off, (uint32_t)val);
}

static uint32_t
fxp_mhi_drain_er0(vm_offset_t m, uint32_t erdb, vm_offset_t rw_va, uint32_t *idx, uint32_t count,
    const char *tag, uint32_t *logged, bool *saw_m0, bool *saw_sbl, bool *saw_amss)
{
	volatile struct fxp_mhi_er_ctxt *er = (volatile struct fxp_mhi_er_ctxt *)(rw_va + FXP_MHI_ER_CTXT_OFF);
	volatile struct fxp_mhi_tre *ring = (volatile struct fxp_mhi_tre *)(rw_va + FXP_MHI_ER0_RING_OFF);
	const uint64_t base = FXP_RW_IOVA + FXP_MHI_ER0_RING_OFF;
	uint32_t handled = 0;

	fxp_s1_inval(rw_va + FXP_MHI_ER_CTXT_OFF, FXP_S1_PAGE);
	fxp_s1_inval(rw_va + FXP_MHI_ER0_RING_OFF, FXP_S1_PAGE);
	uint64_t rp_dma = er[0].rp;
	if (rp_dma < base || rp_dma >= base + (uint64_t)count * sizeof(*ring) ||
	    ((rp_dma - base) & (sizeof(*ring) - 1u))) {
		return 0;
	}
	uint32_t dev_idx = (uint32_t)((rp_dma - base) / sizeof(*ring));
	while (*idx != dev_idx && handled < count) {
		uint64_t ptr = ring[*idx].ptr;
		uint32_t dw0 = ring[*idx].dword[0];
		uint32_t dw1 = ring[*idx].dword[1];
		uint32_t type = (dw1 >> 16) & 0xffu;
		uint32_t code = (dw0 >> 24) & 0xffu;
		uint32_t chid = (dw1 >> 24) & 0xffu;
		if (type == 0x20u && code == 2u && saw_m0) {
			*saw_m0 = true;
		}
		if (type == 0x40u && code == 1u && saw_sbl) {
			*saw_sbl = true;
		}
		if (type == 0x40u && (code == 2u || code == 4u) && saw_amss) {
			*saw_amss = true;
		}
		if (*logged < 24u) {
			printf("fuxi-pcie: mhi er0[%s] idx=%u type=%#x code=%#x ch=%u ptr=%#llx\n",
			    tag, *idx, type, code, chid, (unsigned long long)ptr);
			(*logged)++;
		}
		*idx = (*idx + 1u) % count;
		handled++;
	}
	if (handled) {
		uint32_t new_wp_idx = (*idx + count - 1u) % count;
		uint64_t new_wp = base + (uint64_t)new_wp_idx * sizeof(*ring);
		er[0].wp = new_wp;
		fxp_s1_clean(rw_va + FXP_MHI_ER_CTXT_OFF, FXP_S1_PAGE);
		fxp_mhi_db(m, erdb, new_wp);
	}
	return handled;
}

static void
fxp_qrtr_log_pkt(const uint8_t *pkt, uint32_t len, uint32_t idx)
{
	if (len < 32u) {
		printf("fuxi-pcie: qrtr rx[%u] short len=%u\n", idx, len);
		return;
	}
	uint32_t ver, type, snode, sport, sz, dnode, dport;
	memcpy(&ver, pkt + 0, 4);
	memcpy(&type, pkt + 4, 4);
	memcpy(&snode, pkt + 8, 4);
	memcpy(&sport, pkt + 12, 4);
	memcpy(&sz, pkt + 20, 4);
	memcpy(&dnode, pkt + 24, 4);
	memcpy(&dport, pkt + 28, 4);
	if (type == 4u && len >= 52u) {
		uint32_t svc, inst, rnode, rport;
		memcpy(&svc, pkt + 36, 4);
		memcpy(&inst, pkt + 40, 4);
		memcpy(&rnode, pkt + 44, 4);
		memcpy(&rport, pkt + 48, 4);
		printf("fuxi-pcie: qrtr rx[%u] NEW_SERVER svc=%#x inst=%#x node=%u port=%u\n",
		    idx, svc, inst, rnode, rport);
	} else {
		printf("fuxi-pcie: qrtr rx[%u] ver=%u type=%u src=%u:%#x dst=%u:%#x sz=%u len=%u\n",
		    idx, ver, type, snode, sport, dnode, dport, sz, len);
	}
}

/* Stage-1 DMA bring-up through BHI -> MHI READY/M0 -> BHIe AMSS -> IPCR QRTR probe. */
static void
fxp_bhi_sbl(vm_offset_t ep, vm_offset_t m, uint32_t bhi, uint32_t bar_size, uint32_t bar0_val)
{
	struct fxp_s1 dma = {0};
	struct fxp_s1_regs restored;
	struct fxp_msi_state msi = {0};
	const bool selected = fxp_s1_select(&dma);
	const struct fxp_s1_faults before = fxp_s1_faults(&dma);
	const uint32_t cap = fxp_pcie_cap(ep);
	const char *result = "SKIP", *why = "no stage-1 context";
	const char *fw_name = "amss20.bin";
	uint32_t status = UINT32_MAX, ms = 0, restored_fsr = UINT32_MAX;
	uint32_t mhi_ready_ms = UINT32_MAX, sbl_ms = UINT32_MAX, mission_ms = UINT32_MAX;
	uint32_t bhie = fxp_rd(m, 0x2cu), bhie_st = UINT32_MAX;
	uint32_t win = UINT32_MAX, hw_ver = UINT32_MAX, qrtr_nid = UINT32_MAX;
	uint32_t er0_logged = 0, er0_idx = 0, cmd_done = 0, qrtr_rx = 0;
	bool master_attempted = false, rang = false, mhi_started = false;
	vm_offset_t rw_va = 0;

	if (!selected) {
		goto out;
	}
	why = "missing PCIe device capability";
	if (!cap || cap > 0xf4u) {
		goto out;
	}
	uint64_t fw_size = 0;
	const uint8_t *fw = hakios_image_file("fw", fw_name, &fw_size, NULL);
	if (!fw || fw_size < 0x1000u) {
		fw_name = "amss.bin";
		fw = hakios_image_file("fw", fw_name, &fw_size, NULL);
	}
	why = "fw/amss20.bin and fw/amss.bin missing or too small";
	if (!fw || fw_size < 0x1000u || fw_size > FXP_FW_MAX_BYTES) {
		goto out;
	}
	const uint32_t sbl = fw_size < FXP_BHI_SBL_MAX ? (uint32_t)fw_size : FXP_BHI_SBL_MAX;
	why = "page preparation failed";
	uint64_t ttbr = fxp_s1_prepare(&dma, fw, (uint32_t)fw_size);
	if (!ttbr) {
		goto out;
	}
	rw_va = dma.buffer + FXP_FW_MAX_BYTES;
	*(volatile uint32_t *)(rw_va + FXP_MSI_OFF) = 0xffffffffu;
	fxp_s1_clean(rw_va + FXP_MSI_OFF, 64u);
	why = "stage-1 verification failed";
	if (!fxp_s1_route(&dma, ttbr)) {
		goto out;
	}
	printf("fuxi-pcie: bhi: %s %llu bytes, sbl %u bytes, IOVA %#x, rw %#x (msi=%#x)\n",
	    fw_name, fw_size, sbl, FXP_S1_IOVA, FXP_RW_IOVA, FXP_MSI_IOVA);

	why = "bus master enable did not verify";
	master_attempted = true;
	if (!fxp_pci_command(fxp_dbi, FXP_PCI_MEM | FXP_PCI_MASTER, 0) ||
	    !fxp_pci_command(ep, FXP_PCI_MEM | FXP_PCI_MASTER, 0)) {
		goto out;
	}
	fxp_wcn_sw_reset(ep, m, bhi, bar_size, bar0_val);
	fxp_ep_msi_setup(ep, cap, true, &msi);
	hw_ver = fxp_wcn_rd(m, 0x1b00000u, &win);
	uint32_t ee_now = fxp_rd(m, bhi + FXP_BHI_EXECENV);
	printf("fuxi-pcie: wcn hw_ver=%#x bhi_ver=%#x.%#x serial=%#x ee=%#x bhie=%#x\n",
	    hw_ver, fxp_rd(m, bhi + 4u), fxp_rd(m, bhi), fxp_rd(m, bhi + 0x40u), ee_now, bhie);
	if (ee_now != 0 && ee_now != 6u) {
		result = "SKIP";
		why = "not in PBL/EDL after reset";
		goto out;
	}
	fxp_wr(m, bhi + FXP_BHI_STATUS, 0);
	fxp_wr(m, bhi + FXP_BHI_INTVEC, 0);
	fxp_wr(m, bhi + FXP_BHI_IMGADDR_HI, 0);
	fxp_wr(m, bhi + FXP_BHI_IMGADDR_LO, FXP_S1_IOVA);
	fxp_wr(m, bhi + FXP_BHI_IMGSIZE, sbl);
	rang = true;
	fxp_wr(m, bhi + FXP_BHI_IMGTXDB, 0x5eedu);
	result = "TIMEOUT";
	why = "no terminal BHI status";
	for (ms = 0; ms < 3000; ms++) {
		status = fxp_rd(m, bhi + FXP_BHI_STATUS);
		if (status != UINT32_MAX && ((status >> 30) == 2u || (status >> 30) == 3u)) {
			result = (status >> 30) == 2u ? "SUCCESS" : "ERROR";
			why = "terminal BHI status";
			break;
		}
		delay_for_interval(1, NSEC_PER_MSEC);
	}
	if ((status >> 30) != 2u) {
		goto out;
	}

	/* Wait for PBL -> MHI READY (MHISTATUS bit 0). */
	uint32_t mhistatus = 0;
	for (uint32_t w = 0; w < 3000; w++) {
		mhistatus = fxp_rd(m, 0x48u);
		if (mhistatus != UINT32_MAX && ((mhistatus & 1u) || (mhistatus & 4u))) {
			mhi_ready_ms = w;
			break;
		}
		delay_for_interval(1, NSEC_PER_MSEC);
	}
	uint32_t ee_post_bhi = fxp_rd(m, bhi + FXP_BHI_EXECENV);
	printf("fuxi-pcie: mhi wait_ready ms=%u mhistatus=%#x mhictrl=%#x ee=%#x\n",
	    mhi_ready_ms, mhistatus, fxp_rd(m, 0x38u), ee_post_bhi);
	if (mhi_ready_ms == UINT32_MAX || !(mhistatus & 1u) || (mhistatus & 4u)) {
		why = "MHI did not reach READY";
		goto out;
	}

	/* Program MHI Channel / Event / Command contexts + BHIe vector table, then request M0. */
	const uint32_t chdb = fxp_rd(m, 0x18u);
	const uint32_t erdb = fxp_rd(m, 0x20u);
	const uint32_t cfg_orig = fxp_rd(m, 0x10u);
	if (chdb == UINT32_MAX || erdb == UINT32_MAX ||
	    chdb + 8u * 128u > bar_size || erdb + 8u * 2u > bar_size) {
		why = "MHI DB offsets out of BAR0";
		goto out;
	}
	struct fxp_mhi_chan_ctxt *chan = (void *)(rw_va + FXP_MHI_CHAN_CTXT_OFF);
	struct fxp_mhi_er_ctxt *er = (void *)(rw_va + FXP_MHI_ER_CTXT_OFF);
	struct fxp_mhi_cmd_ctxt *cmdc = (void *)(rw_va + FXP_MHI_CMD_CTXT_OFF);
	struct fxp_bhie_vec *vec = (void *)(rw_va + FXP_MHI_BHIE_TAB_OFF);
	for (uint32_t c = 0; c < 128u; c++) {
		chan[c].chcfg = (2u << 8); /* DISABLED, MHI_DB_BRST_DISABLE */
		chan[c].chtype = (c == 20u) ? 1u : (c == 21u) ? 2u : 0u;
		chan[c].erindex = (c == 20u || c == 21u) ? 1u : 0u;
	}
	er[0].intmod = 0u;
	er[0].ertype = 1u; /* MHI_ER_TYPE_VALID */
	er[0].msivec = 1u;
	er[0].rbase = FXP_RW_IOVA + FXP_MHI_ER0_RING_OFF;
	er[0].rlen = 32u * sizeof(struct fxp_mhi_tre);
	er[0].rp = er[0].rbase;
	er[0].wp = er[0].rbase + er[0].rlen - sizeof(struct fxp_mhi_tre);

	er[1].intmod = (1u << 16);
	er[1].ertype = 1u; /* MHI_ER_TYPE_VALID */
	er[1].msivec = 2u;
	er[1].rbase = FXP_RW_IOVA + FXP_MHI_ER1_RING_OFF;
	er[1].rlen = 256u * sizeof(struct fxp_mhi_tre);
	er[1].rp = er[1].rbase;
	er[1].wp = er[1].rbase + er[1].rlen - sizeof(struct fxp_mhi_tre);

	cmdc[0].rbase = FXP_RW_IOVA + FXP_MHI_CMD_RING_OFF;
	cmdc[0].rlen = 128u * sizeof(struct fxp_mhi_tre);
	cmdc[0].rp = cmdc[0].rbase;
	cmdc[0].wp = cmdc[0].rbase;

	uint32_t n_segs = 0;
	for (uint64_t off = 0; off < fw_size && n_segs < 32u; off += FXP_BHI_SBL_MAX) {
		uint64_t left = fw_size - off;
		vec[n_segs].addr = FXP_S1_IOVA + off;
		vec[n_segs].size = left < FXP_BHI_SBL_MAX ? left : FXP_BHI_SBL_MAX;
		n_segs++;
	}
	fxp_s1_clean(rw_va, FXP_RW_BYTES);

	mhi_started = true;
	fxp_wr(m, 0x5cu, 0);
	fxp_wr(m, 0x58u, FXP_RW_IOVA + FXP_MHI_CHAN_CTXT_OFF);
	fxp_wr(m, 0x64u, 0);
	fxp_wr(m, 0x60u, FXP_RW_IOVA + FXP_MHI_ER_CTXT_OFF);
	fxp_wr(m, 0x6cu, 0);
	fxp_wr(m, 0x68u, FXP_RW_IOVA + FXP_MHI_CMD_CTXT_OFF);
	fxp_wr(m, 0x84u, 0);
	fxp_wr(m, 0x80u, FXP_S1_IOVA);
	fxp_wr(m, 0x9cu, 0);
	fxp_wr(m, 0x98u, FXP_S1_IOVA);
	fxp_wr(m, 0x8cu, 0);
	fxp_wr(m, 0x88u, FXP_RW_IOVA + FXP_RW_BYTES - 1u);
	fxp_wr(m, 0xa4u, 0);
	fxp_wr(m, 0xa0u, FXP_RW_IOVA + FXP_RW_BYTES - 1u);
	fxp_wr(m, 0x10u, (cfg_orig & 0x0000ffffu) | (2u << 16));
	fxp_mhi_db(m, erdb, er[0].wp);
	fxp_mhi_db(m, erdb + 8u, er[1].wp);
	fxp_wr(m, 0x38u, 2u << 8); /* MHICTRL = M0 */

	uint32_t ee_sbl = ee_post_bhi;
	bool saw_m0 = false, saw_sbl = false, saw_amss = false;
	for (uint32_t w = 0; w < 3000; w++) {
		fxp_mhi_drain_er0(m, erdb, rw_va, &er0_idx, 32u, "sbl", &er0_logged, &saw_m0, &saw_sbl, &saw_amss);
		ee_sbl = fxp_rd(m, bhi + FXP_BHI_EXECENV);
		mhistatus = fxp_rd(m, 0x48u);
		if ((mhistatus & 4u) || ee_sbl == 3u) {
			sbl_ms = w;
			break;
		}
		if (((mhistatus >> 8) & 0xffu) == 2u && saw_m0 && (saw_sbl || saw_amss) && (ee_sbl == 1u || ee_sbl == 2u)) {
			sbl_ms = w;
			break;
		}
		delay_for_interval(1, NSEC_PER_MSEC);
	}
	printf("fuxi-pcie: mhi m0->sbl ms=%u ee=%#x mhistatus=%#x mhictrl=%#x saw=%u/%u err=%#x dbg=%#x/%#x/%#x\n",
	    sbl_ms, ee_sbl, mhistatus, fxp_rd(m, 0x38u), (unsigned)saw_m0, (unsigned)saw_sbl,
	    fxp_rd(m, bhi + FXP_BHI_ERRCODE), fxp_rd(m, bhi + 0x34u), fxp_rd(m, bhi + 0x38u), fxp_rd(m, bhi + FXP_BHI_ERRDBG3));
	if (ee_sbl == 1u && bhie >= 0x40u && bhie + 0x48u <= bar_size) {
		uint32_t bhie_pre = fxp_rd(m, bhie + 0x44u);
		uint32_t db_pre = fxp_rd(m, bhie + 0x3cu);
		fxp_wr(m, bhie + 0x30u, 0);
		fxp_wr(m, bhie + 0x2cu, FXP_RW_IOVA + FXP_MHI_BHIE_TAB_OFF);
		fxp_wr(m, bhie + 0x34u, n_segs * (uint32_t)sizeof(struct fxp_bhie_vec));
		fxp_wr(m, bhie + 0x3cu, (db_pre & ~0x3fffffffu) | 0x5eedu);
		printf("fuxi-pcie: bhie kick txvec_pre=%#x db=%#x->%#x lo=%#x sz=%#x immed=%#x err=%#x\n",
		    bhie_pre, db_pre, fxp_rd(m, bhie + 0x3cu), fxp_rd(m, bhie + 0x2cu),
		    fxp_rd(m, bhie + 0x34u), fxp_rd(m, bhie + 0x44u), fxp_rd(m, bhi + FXP_BHI_ERRCODE));
		for (uint32_t w = 0; w < 5000; w++) {
			fxp_mhi_drain_er0(m, erdb, rw_va, &er0_idx, 32u, "bhie", &er0_logged, &saw_m0, &saw_sbl, &saw_amss);
			bhie_st = fxp_rd(m, bhie + 0x44u);
			ee_sbl = fxp_rd(m, bhi + FXP_BHI_EXECENV);
			mhistatus = fxp_rd(m, 0x48u);
			if (ee_sbl == 2u && bhie_st != UINT32_MAX && (bhie_st >> 30) == 2u) {
				mission_ms = w;
				break;
			}
			if (ee_sbl == 3u || (mhistatus & 4u) ||
			    (bhie_st != UINT32_MAX && ((bhie_st >> 30) == 3u ||
			     (bhie_st == 0x0fffffffu && fxp_rd(m, bhi + FXP_BHI_ERRCODE) != 0u)))) {
				mission_ms = w;
				break;
			}
			delay_for_interval(1, NSEC_PER_MSEC);
		}
		printf("fuxi-pcie: bhie result ms=%u txvec=%#x ee=%#x mhistatus=%#x segs=%u err=%#x\n",
		    mission_ms, bhie_st, ee_sbl, mhistatus, n_segs, fxp_rd(m, bhi + FXP_BHI_ERRCODE));
	}

	if (ee_sbl == 2u && !(mhistatus & 4u)) {
		qrtr_nid = fxp_wcn_rd(m, 0x1e03164u, &win);
		/* Start IPCR UL ch 20 & DL ch 21, pre-queue 16 RX buffers, send QRTR HELLO, observe ER1. */
		chan[20].chcfg = 1u | (2u << 8);
		chan[20].rbase = FXP_RW_IOVA + FXP_MHI_IPCR_TX_OFF;
		chan[20].rlen = 64u * sizeof(struct fxp_mhi_tre);
		chan[20].rp = chan[20].rbase;
		chan[20].wp = chan[20].rbase;

		chan[21].chcfg = 1u | (2u << 8);
		chan[21].rbase = FXP_RW_IOVA + FXP_MHI_IPCR_RX_OFF;
		chan[21].rlen = 64u * sizeof(struct fxp_mhi_tre);
		chan[21].rp = chan[21].rbase;
		struct fxp_mhi_tre *rx_ring = (void *)(rw_va + FXP_MHI_IPCR_RX_OFF);
		for (uint32_t k = 0; k < 16u; k++) {
			rx_ring[k].ptr = FXP_RW_IOVA + FXP_MHI_IPCR_BUF_OFF + k * FXP_S1_PAGE;
			rx_ring[k].dword[0] = FXP_S1_PAGE;
			rx_ring[k].dword[1] = (2u << 16) | (1u << 9); /* TRANSFER | IEOT */
		}
		chan[21].wp = chan[21].rbase + 16u * sizeof(struct fxp_mhi_tre);

		struct fxp_mhi_tre *cmd_ring = (void *)(rw_va + FXP_MHI_CMD_RING_OFF);
		cmd_ring[0].ptr = 0;
		cmd_ring[0].dword[0] = 0;
		cmd_ring[0].dword[1] = (20u << 24) | (18u << 16); /* START_CHAN 20 */
		cmd_ring[1].ptr = 0;
		cmd_ring[1].dword[0] = 0;
		cmd_ring[1].dword[1] = (21u << 24) | (18u << 16); /* START_CHAN 21 */
		cmdc[0].wp = cmdc[0].rbase + 2u * sizeof(struct fxp_mhi_tre);
		fxp_s1_clean(rw_va, FXP_RW_BYTES);
		fxp_mhi_db(m, 0x70u, cmdc[0].wp); /* CRDB */

		volatile struct fxp_mhi_er_ctxt *er_v = er;
		volatile struct fxp_mhi_tre *er0_v = (volatile struct fxp_mhi_tre *)(rw_va + FXP_MHI_ER0_RING_OFF);
		for (uint32_t w = 0; w < 500 && cmd_done < 2u; w++) {
			fxp_s1_inval(rw_va + FXP_MHI_ER_CTXT_OFF, FXP_S1_PAGE);
			fxp_s1_inval(rw_va + FXP_MHI_ER0_RING_OFF, FXP_S1_PAGE);
			uint64_t rp_d = er_v[0].rp;
			uint64_t base0 = FXP_RW_IOVA + FXP_MHI_ER0_RING_OFF;
			uint32_t dev_i = (rp_d >= base0 && rp_d < base0 + 32u * 16u) ?
			    (uint32_t)((rp_d - base0) / 16u) : er0_idx;
			while (er0_idx != dev_i) {
				uint32_t dw0 = er0_v[er0_idx].dword[0];
				uint32_t dw1 = er0_v[er0_idx].dword[1];
				uint32_t typ = (dw1 >> 16) & 0xffu;
				uint32_t cod = (dw0 >> 24) & 0xffu;
				printf("fuxi-pcie: mhi er0[cmd] idx=%u type=%#x code=%#x\n", er0_idx, typ, cod);
				if (typ == 0x21u) {
					cmd_done++;
				}
				er0_idx = (er0_idx + 1u) % 32u;
				er_v[0].wp = base0 + ((er0_idx + 31u) % 32u) * 16u;
				fxp_s1_clean(rw_va + FXP_MHI_ER_CTXT_OFF, FXP_S1_PAGE);
				fxp_mhi_db(m, erdb, er_v[0].wp);
			}
			delay_for_interval(1, NSEC_PER_MSEC);
		}
		if (cmd_done >= 2u) {
			/* Ring DL ch 21 DB, build QRTR HELLO at +0x1b000 (64 KiB after RX buffers), send on ch 20. */
			fxp_mhi_db(m, chdb + 8u * 21u, chan[21].wp);
			uint32_t *hello = (uint32_t *)(rw_va + FXP_MHI_IPCR_BUF_OFF + 16u * FXP_S1_PAGE);
			hello[0] = 1u;
			hello[1] = 2u; /* QCOM_QRTR_HELLO */
			hello[2] = 1u; /* local_node */
			hello[3] = 0xfffffffeu;
			hello[4] = 0u;
			hello[5] = 20u;
			hello[6] = 0xffffffffu;
			hello[7] = 0xfffffffeu;
			hello[8] = 2u;
			hello[9] = 0; hello[10] = 0; hello[11] = 0; hello[12] = 0;
			struct fxp_mhi_tre *tx_ring = (void *)(rw_va + FXP_MHI_IPCR_TX_OFF);
			tx_ring[0].ptr = FXP_RW_IOVA + FXP_MHI_IPCR_BUF_OFF + 16u * FXP_S1_PAGE;
			tx_ring[0].dword[0] = 52u;
			tx_ring[0].dword[1] = (2u << 16) | (1u << 9); /* TRANSFER | IEOT */
			chan[20].wp = chan[20].rbase + sizeof(struct fxp_mhi_tre);
			fxp_s1_clean(rw_va, FXP_RW_BYTES);
			fxp_mhi_db(m, chdb + 8u * 20u, chan[20].wp);

			uint32_t er1_idx = 0;
			uint32_t er1_unexp = 0;
			volatile struct fxp_mhi_tre *er1_v = (volatile struct fxp_mhi_tre *)(rw_va + FXP_MHI_ER1_RING_OFF);
			for (uint32_t w = 0; w < 1000; w++) {
				fxp_mhi_drain_er0(m, erdb, rw_va, &er0_idx, 32u, "run", &er0_logged, &saw_m0, &saw_sbl, &saw_amss);
				fxp_s1_inval(rw_va + FXP_MHI_ER_CTXT_OFF, FXP_S1_PAGE);
				fxp_s1_inval(rw_va + FXP_MHI_ER1_RING_OFF, FXP_S1_PAGE);
				uint64_t rp1 = er_v[1].rp;
				uint64_t base1 = FXP_RW_IOVA + FXP_MHI_ER1_RING_OFF;
				uint32_t dev1 = (rp1 >= base1 && rp1 < base1 + 256u * 16u) ?
				    (uint32_t)((rp1 - base1) / 16u) : er1_idx;
				uint32_t got = 0;
				while (er1_idx != dev1) {
					uint64_t eptr = er1_v[er1_idx].ptr;
					uint32_t dw0 = er1_v[er1_idx].dword[0];
					uint32_t dw1 = er1_v[er1_idx].dword[1];
					uint32_t chid = (dw1 >> 24) & 0xffu;
					uint32_t typ = (dw1 >> 16) & 0xffu;
					uint32_t xlen = dw0 & 0xffffu;
					if (chid == 21u && typ == 0x22u && xlen > 0 &&
					    eptr >= chan[21].rbase && eptr < chan[21].rbase + 16u * 16u) {
						uint32_t ridx = (uint32_t)((eptr - chan[21].rbase) / 16u);
						vm_offset_t buf_va = rw_va + FXP_MHI_IPCR_BUF_OFF + ridx * FXP_S1_PAGE;
						fxp_s1_inval(buf_va, FXP_S1_PAGE);
						fxp_qrtr_log_pkt((const uint8_t *)buf_va, xlen, qrtr_rx);
						qrtr_rx++;
					} else if (er1_unexp < 8u) {
						printf("fuxi-pcie: er1 unexp[%u] ch=%u typ=%#x len=%u ptr=%#llx dw0=%#x dw1=%#x\n",
						    er1_unexp, chid, typ, xlen,
						    (unsigned long long)eptr, dw0, dw1);
						er1_unexp++;
					}
					er1_idx = (er1_idx + 1u) % 256u;
					got++;
				}
				if (got) {
					er_v[1].wp = base1 + ((er1_idx + 255u) % 256u) * 16u;
					fxp_s1_clean(rw_va + FXP_MHI_ER_CTXT_OFF, FXP_S1_PAGE);
					fxp_mhi_db(m, erdb + 8u, er_v[1].wp);
				}
				delay_for_interval(1, NSEC_PER_MSEC);
			}
		}
		printf("fuxi-pcie: ipcr probe nid=%#x cmd_done=%u qrtr_rx=%u\n",
		    qrtr_nid, cmd_done, qrtr_rx);
	}

out:
	if (!rang) {
		status = fxp_rd(m, bhi + FXP_BHI_STATUS);
	}
	if (rw_va) {
		fxp_s1_inval(rw_va + FXP_MSI_OFF, 64u);
	}
	const struct fxp_s1_faults after = fxp_s1_faults(&dma);
	const uint32_t dbi_aer = fxp_dbi ? fxp_rd(fxp_dbi, 0x104u) : UINT32_MAX;
	const uint32_t dbi_ce = fxp_dbi ? fxp_rd(fxp_dbi, 0x110u) : UINT32_MAX;
	const uint32_t dbi_root = fxp_dbi ? fxp_rd(fxp_dbi, 0x130u) : UINT32_MAX;
	const uint32_t dbi_devsts = fxp_dbi ? fxp_rd(fxp_dbi, 0x78u) : UINT32_MAX;
	const uint32_t dbi_imsi = fxp_dbi ? fxp_rd(fxp_dbi, 0x830u) : UINT32_MAX;
	const uint32_t ep_cmd = fxp_rd(ep, 0x04u);
	const uint32_t ep_bar0 = fxp_rd(ep, 0x10u);
	const uint32_t ep_devsts = (cap && cap <= 0xecu) ? fxp_rd(ep, cap + 0x08u) : UINT32_MAX;
	const uint32_t ep_lnkctl = (cap && cap <= 0xecu) ? fxp_rd(ep, cap + 0x10u) : UINT32_MAX;
	const uint32_t msi_sink = dma.buffer ? *(volatile uint32_t *)(dma.buffer + FXP_FW_MAX_BYTES + FXP_MSI_OFF) : 0;
	const uint32_t bhi_ver = (bhi + 8u <= bar_size) ? (fxp_rd(m, bhi) | (fxp_rd(m, bhi + 4u) << 16)) : 0;
	const uint32_t numseg = (bhi + 0x4cu <= bar_size) ? fxp_rd(m, bhi + 0x48u) : UINT32_MAX;
	printf("fuxi-pcie: bhi result %s after %u ms: %s doorbell=%u status=%#x execenv=%#x errcode=%#x"
	    " dbg=%#x/%#x/%#x mhictrl=%#x mhistatus=%#x bhi_ver=%#x numseg=%#x\n",
	    result, ms, why, (unsigned)rang, status, fxp_rd(m, bhi + FXP_BHI_EXECENV),
	    fxp_rd(m, bhi + FXP_BHI_ERRCODE), fxp_rd(m, bhi + 0x34u), fxp_rd(m, bhi + 0x38u),
	    fxp_rd(m, bhi + FXP_BHI_ERRDBG3), fxp_rd(m, 0x38u), fxp_rd(m, 0x48u), bhi_ver, numseg);
	printf("fuxi-pcie: pci diag dbi_aer=%#x/%#x/%#x dbi_devsts=%#x dbi_bar0=%#x dbi_bus=%#x dbi_imsi=%#x"
	    " ep_cmd=%#x ep_bar0=%#x ep_devsts=%#x ep_lnkctl=%#x msi_sink=%#x\n",
	    dbi_aer, dbi_ce, dbi_root, dbi_devsts, fxp_dbi ? fxp_rd(fxp_dbi, 0x10u) : UINT32_MAX,
	    fxp_dbi ? fxp_rd(fxp_dbi, 0x18u) : UINT32_MAX, dbi_imsi, ep_cmd, ep_bar0, ep_devsts,
	    ep_lnkctl, msi_sink);
	printf("fuxi-pcie: smmu s1 faults mapped=%u cb=%u before sGFSR=%#x sGFSYNR=%#x/%#x sGFSYNR2=%#x FSR=%#x"
	    " FAR=%#x:%08x CB_FSYNR0=%#x after sGFSR=%#x sGFSYNR=%#x/%#x sGFSYNR2=%#x FSR=%#x FAR=%#x:%08x"
	    " CB_FSYNR0=%#x (0xffffffff=unavailable)\n",
	    (unsigned)(dma.smmu != 0), dma.cb ? dma.bank : UINT32_MAX,
	    before.gfsr, before.syn0, before.syn1, before.syn2, before.fsr, before.far_hi, before.far_lo, before.cb_syn0,
	    after.gfsr, after.syn0, after.syn1, after.syn2, after.fsr, after.far_hi, after.far_lo, after.cb_syn0);

	if (mhi_started) {
		fxp_wr(m, 0x38u, 2u); /* MHICTRL_RESET before stopping DMA */
		delay_for_interval(10, NSEC_PER_MSEC);
	}
	fxp_ep_msi_setup(ep, cap, false, &msi);
	const bool stopped = fxp_bhi_stop_dma(ep, cap, master_attempted);
	const bool reset = fxp_s1_restore(&dma, &restored, &restored_fsr);
	if (stopped) {
		fxp_config_sid(false);
	}
	const bool release = !dma.cb_touched || (stopped && reset);
	if (release) {
		if (dma.buffer) {
			kmem_free(kernel_map, dma.buffer, round_page(FXP_S1_ALLOC_BYTES));
		}
		if (dma.tables) {
			kmem_free(kernel_map, dma.tables, round_page(FXP_S1_TABLE_BYTES));
		}
	}
	if (dma.cb_touched) {
		fxp_s1_log(&dma, "restored", &restored, reset);
		printf("fuxi-pcie: smmu s1 cleanup FSR=%#x dma_stopped=%u pages_released=%u\n",
		    restored_fsr, (unsigned)stopped, (unsigned)release);
		if (!release) {
			printf("fuxi-pcie: smmu s1 holding wired pages until reset\n");
		}
	}
	if (dma.smmu) {
		ml_io_unmap(dma.smmu, FXP_SMMU_SIZE);
	}
}

/* r124: first look at the WCN7850's MHI registers. BAR0 is sized and placed in the DT's 32-bit
 * memory window (0x60300000..0x63ffffff, identity mapped), the root port's memory window and
 * command are opened, iATU outbound region 1 is set up as MEM, and MHI's and BHI's registers
 * (drivers/bus/mhi/common.h) are read. Bus mastering stays off apart from the verified r127 BHI
 * window. Afterwards endpoint memory decode and region 1 are disabled again. */
#define FXP_IATU_OB1    0x1200u
#define FXP_MEM_LO      0x60300000u
#define FXP_MEM_HI      0x64000000u
static void
fxp_mhi_peek(vm_offset_t ep)
{
	uint32_t lo, hi, size, base;
	const bool ep_off = fxp_pci_command(ep, 0, FXP_PCI_MEM | FXP_PCI_MASTER);
	const bool rc_off = fxp_pci_command(fxp_dbi, 0, FXP_PCI_MASTER);
	if (!ep_off || !rc_off) {
		printf("fuxi-pcie: MHI probe skipped: PCI bus master not confirmed off\n");
		return;
	}
	fxp_wr(ep, 0x10, 0xffffffffu);
	lo = fxp_rd(ep, 0x10);
	fxp_wr(ep, 0x14, 0xffffffffu);
	hi = fxp_rd(ep, 0x14);
	size = ~(lo & ~0xfu) + 1u;
	printf("fuxi-pcie: bar0 probe lo=%#x hi=%#x -> %u KiB, %s\n", lo, hi, size >> 10,
	    (lo & 0x6u) == 0x4u ? "64-bit" : "32-bit");
	if ((lo & 1u) || size < 0x1000u || size > 0x2000000u || (size & (size - 1u))) {
		printf("fuxi-pcie: bar0 not usable, MHI not read\n");
		fxp_wr(ep, 0x10, 0);
		fxp_wr(ep, 0x14, 0);
		return;
	}
	base = (FXP_MEM_LO + size - 1u) & ~(size - 1u);
	if (base + size > FXP_MEM_HI) {
		printf("fuxi-pcie: bar0 does not fit the window, MHI not read\n");
		return;
	}
	fxp_wr(ep, 0x10, base | (lo & 0xfu));
	fxp_wr(ep, 0x14, 0);
	/* Memory decode only on RC and radio until stage-1 translation is verified. */
	fxp_wr(fxp_dbi, 0x20, ((base + size - 1u) & 0xfff00000u) | ((base >> 16) & 0xfff0u));
	if (!fxp_pci_command(fxp_dbi, FXP_PCI_MEM, FXP_PCI_MASTER) ||
	    !fxp_pci_command(ep, FXP_PCI_MEM, FXP_PCI_MASTER)) {
		(void)fxp_pci_command(ep, 0, FXP_PCI_MEM | FXP_PCI_MASTER);
		printf("fuxi-pcie: MHI probe skipped: PCI memory command readback failed\n");
		return;
	}
	fxp_wr(fxp_dbi, FXP_IATU_OB1 + 0x08, base);
	fxp_wr(fxp_dbi, FXP_IATU_OB1 + 0x0c, 0);
	fxp_wr(fxp_dbi, FXP_IATU_OB1 + 0x10, base + size - 1u);
	fxp_wr(fxp_dbi, FXP_IATU_OB1 + 0x14, base);
	fxp_wr(fxp_dbi, FXP_IATU_OB1 + 0x18, 0);
	fxp_wr(fxp_dbi, FXP_IATU_OB1 + 0x00, 0);                     /* CTRL1: type MEM */
	fxp_wr(fxp_dbi, FXP_IATU_OB1 + 0x04, 1u << 31);              /* CTRL2: region enable */
	if (!fxp_wait_bits(fxp_dbi, FXP_IATU_OB1 + 0x04, 1u << 31, 1u << 31, 5, 9000)) {
		printf("fuxi-pcie: iatu region 1 did not enable, MHI not read\n");
	} else {
		uint32_t bar_map = size <= 0x200000u ? size : 0x200000u;
		vm_offset_t m_raw = 0;
		vm_size_t m_span = 0;
		vm_offset_t m = fxp_io_map_aligned(base, bar_map, VM_WIMG_IO, &m_raw, &m_span);
		if (!m) {
			printf("fuxi-pcie: bar0 map failed\n");
		} else {
			uint32_t bhi = fxp_rd(m, 0x28);
			printf("fuxi-pcie: mhi at %#x (map %#x): reglen=%#x ver=%#x cfg=%#x bhioff=%#x bhieoff=%#x ctrl=%#x status=%#x\n",
			    base, bar_map, fxp_rd(m, 0x00), fxp_rd(m, 0x08), fxp_rd(m, 0x10), bhi, fxp_rd(m, 0x2c),
			    fxp_rd(m, 0x38), fxp_rd(m, 0x48));
			if (bhi >= 0x40u && bhi <= 0x10000u && bhi + FXP_BHI_ERRDBG3 + sizeof(uint32_t) <= bar_map && !(bhi & 3u)) {
				uint32_t ee = fxp_rd(m, bhi + 0x28);
				printf("fuxi-pcie: bhi execenv=%#x (%s) status=%#x\n", ee,
				    ee == 0 ? "PBL" : ee == 1 ? "SBL" : ee == 2 ? "AMSS" : "other",
				    fxp_rd(m, bhi + 0x2c));
				uint32_t want = 0;
				PE_parse_boot_argn("fuxi_pcie_bhi", &want, sizeof(want));
				if ((want || fxp_bhi_wanted) && ee == 0) {
					fxp_bhi_sbl(ep, m, bhi, bar_map, base | (lo & 0xfu));
				}
			}
			fxp_io_unmap_aligned(&m_raw, &m_span);
		}
	}
	fxp_wr(fxp_dbi, FXP_IATU_OB1 + 0x04, 0);                     /* region 1 disabled again */
	(void)fxp_pci_command(ep, 0, FXP_PCI_MEM | FXP_PCI_MASTER);
}

static int
fxp_link_up(void)
{
	uint32_t cap, dbg = 0, tries;

	fxp_parf = ml_io_map_unmappable(FXP_PARF_PHYS, FXP_PARF_SIZE, VM_WIMG_IO);
	fxp_dbi = ml_io_map_unmappable(FXP_DBI_PHYS, FXP_DBI_SIZE, VM_WIMG_IO);
	fxp_perst = ml_io_map_unmappable(FXP_PERST_MAP_PHYS, FXP_PERST_MAP_SIZE, VM_WIMG_IO);
	if (!fxp_parf || !fxp_dbi || !fxp_perst) {
		printf("fuxi-pcie: parf/dbi/perst map failed\n");
		fxp_link_down();
		return FXP_ERR_MAP;
	}
	/* r121: mux gpio95 to pcie0_clk_req_n (func 1, pull-up) before PERST, as the Android DT's
	 * pcie0_clkreq_default does; r119 left it as a plain GPIO. Restored in fxp_link_down. */
	fxp_clkreq_mux(true);
	/* ep_reset_assert: PERST low, 1 ms. */
	fxp_perst_assert(true);
	delay_for_interval(1, NSEC_PER_MSEC);

	/* init_2_7_0 PARF writes. */
	fxp_wr(fxp_parf, FXP_PARF_DEVICE_TYPE, 0x4);                 /* RC */
	fxp_set(fxp_parf, FXP_PARF_PHY_CTRL, 0, 1u << 0);            /* PHY_TEST_PWR_DOWN */
	fxp_wr(fxp_parf, FXP_PARF_DBI_BASE, FXP_DBI_PHYS);
	fxp_wr(fxp_parf, FXP_PARF_DBI_BASE + 4, 0);
	fxp_wr(fxp_parf, FXP_PARF_ATU_BASE, FXP_ATU_PHYS);
	fxp_wr(fxp_parf, FXP_PARF_ATU_BASE + 4, 0);
	fxp_wr(fxp_parf, FXP_PARF_SLV_SIZE, 0);
	fxp_wr(fxp_parf, FXP_PARF_SLV_SIZE + 4, 0x80000000u);
	fxp_set(fxp_parf, FXP_PARF_SYS_CTRL, 0, 1u << 29);           /* MAC_PHY_POWERDOWN_IN_P2_D_MUX_EN */
	fxp_set(fxp_parf, FXP_PARF_MHI_CLK_RST, 1u << 4, 0);         /* BYPASS */
	fxp_set(fxp_parf, FXP_PARF_PM_CTRL, 0, 1u << 5);             /* REQ_NOT_ENTR_L1 */
	fxp_set(fxp_parf, FXP_PARF_AXI_MSTR_WR, 1u << 31, 0);        /* EN_2K_HALT */

	fxp_config_sid(true); /* r131: map RID 0x100 -> SID 0x1401 via PARF hash table. */

	/* post_init_2_7_0: clear_hpc (SLTCAP HPC BIT6 at cap + 0x14), clear RC BAR0/1, disable inbound iATU, bus numbers. */
	cap = fxp_pcie_cap(fxp_dbi);
	uint32_t rc_bar0 = fxp_rd(fxp_dbi, 0x10u), rc_bar1 = fxp_rd(fxp_dbi, 0x14u);
	uint32_t rc_bus = fxp_rd(fxp_dbi, 0x18u), rc_mem = fxp_rd(fxp_dbi, 0x20u);
	uint32_t rc_pref = fxp_rd(fxp_dbi, 0x24u), rc_cmd = fxp_rd(fxp_dbi, 0x04u);
	uint32_t ib_was = 0;
	for (unsigned i = 0; i < 8; i++) {
		uint32_t ctrl2 = fxp_rd(fxp_dbi, 0x1100u + 0x200u * i + 0x04u);
		if (ctrl2 != UINT32_MAX && (ctrl2 & (1u << 31))) {
			ib_was |= 1u << i;
			fxp_wr(fxp_dbi, 0x1100u + 0x200u * i + 0x04u, 0);
		}
	}
	fxp_set(fxp_dbi, FXP_DBI_MISC_CTRL_1, 1u, 0);
	if (cap) {
		fxp_set(fxp_dbi, cap + 0x14, 0, 1u << 6);
	}
	fxp_wr(fxp_dbi, 0x10u, 0);
	fxp_wr(fxp_dbi, 0x14u, 0);
	fxp_set(fxp_dbi, FXP_DBI_MISC_CTRL_1, 0, 1u);
	fxp_wr(fxp_dbi, 0x18u, (rc_bus & 0xff000000u) | 0x00ff0100u);
	printf("fuxi-pcie: parf configured, rc id=%#x pcie cap=%#x init bar=%#x/%#x->%#x/%#x bus=%#x->%#x"
	    " mem=%#x pref=%#x cmd=%#x ib_en=%#x\n", fxp_rd(fxp_dbi, 0), cap, rc_bar0, rc_bar1,
	    fxp_rd(fxp_dbi, 0x10u), fxp_rd(fxp_dbi, 0x14u), rc_bus, fxp_rd(fxp_dbi, 0x18u), rc_mem, rc_pref,
	    rc_cmd, ib_was);

	/* ep_reset_deassert: 100 ms, PERST high, 1 ms; then LTSSM_EN. */
	delay_for_interval(100, NSEC_PER_MSEC);
	fxp_perst_assert(false);
	delay_for_interval(1, NSEC_PER_MSEC);
	fxp_set(fxp_parf, FXP_PARF_LTSSM, FXP_LTSSM_EN, 0);

	for (tries = 0; tries < FXP_LINK_TRIES; tries++) {
		dbg = fxp_rd(fxp_dbi, FXP_DBI_PORT_DEBUG1);
		if ((dbg & FXP_LINK_UP) && !(dbg & FXP_IN_TRAINING)) {
			break;
		}
		delay_for_interval(FXP_LINK_WAIT_MS, NSEC_PER_MSEC);
	}
	fxp_result.vendor_device = fxp_rd(fxp_dbi, 0);
	fxp_result.lnksta = cap ? fxp_cfg(fxp_dbi, cap + 0x12, 2) : 0;
	printf("fuxi-pcie: port_debug0=%#x port_debug1=%#x lnksta=%#x (speed %u width x%u) id=%#x tries=%u\n",
	    fxp_rd(fxp_dbi, 0x728u), dbg, fxp_result.lnksta, fxp_result.lnksta & 0xf,
	    (fxp_result.lnksta >> 4) & 0x3f, fxp_result.vendor_device, tries);
	if (tries == FXP_LINK_TRIES) {
		printf("fuxi-pcie: no link after %u x %u ms\n", FXP_LINK_TRIES, FXP_LINK_WAIT_MS);
		fxp_link_down();
		return FXP_ERR_LINK;
	}
	/* r123: the id above is the root port's own (DBI word 0). Read the endpoint's config word 0
	 * (17cb:1107 for the WCN7850) as dw_pcie_prog_outbound_atu does: iATU outbound region 0
	 * (unrolled, DT "atu" 0x60001000 = DBI map + 0x1000) as CFG0 to bus 1 dev 0 fn 0, over the
	 * DT "config" window 0x60100000 (4 KiB); then disable the region again. Only reads the EP. */
#define FXP_IATU_OB0    0x1000u
#define FXP_EPCFG_PHYS  0x60100000u
	fxp_wr(fxp_dbi, 0x18, 0x00ff0100u);                          /* primary 0, secondary 1, subordinate 0xff */
	fxp_wr(fxp_dbi, FXP_IATU_OB0 + 0x08, FXP_EPCFG_PHYS);        /* LWR_BASE */
	fxp_wr(fxp_dbi, FXP_IATU_OB0 + 0x0c, 0);                     /* UPPER_BASE */
	fxp_wr(fxp_dbi, FXP_IATU_OB0 + 0x10, FXP_EPCFG_PHYS + 0xfffu); /* LIMIT */
	fxp_wr(fxp_dbi, FXP_IATU_OB0 + 0x14, 1u << 24);              /* LWR_TARGET: bus 1, dev 0, fn 0 */
	fxp_wr(fxp_dbi, FXP_IATU_OB0 + 0x18, 0);                     /* UPPER_TARGET */
	fxp_wr(fxp_dbi, FXP_IATU_OB0 + 0x00, 0x4u);                  /* CTRL1: type CFG0 */
	fxp_wr(fxp_dbi, FXP_IATU_OB0 + 0x04, 1u << 31);              /* CTRL2: region enable */
	if (!fxp_wait_bits(fxp_dbi, FXP_IATU_OB0 + 0x04, 1u << 31, 1u << 31, 5, 9000)) {
		printf("fuxi-pcie: iatu region 0 did not enable (ctrl2=%#x), endpoint not read\n",
		    fxp_rd(fxp_dbi, FXP_IATU_OB0 + 0x04));
	} else {
		vm_offset_t ep = ml_io_map_unmappable(FXP_EPCFG_PHYS, FXP_MMIO_PAGE_SIZE, VM_WIMG_IO);
		if (!ep) {
			printf("fuxi-pcie: endpoint config map failed\n");
		} else {
			uint32_t id = fxp_rd(ep, 0), cc = fxp_rd(ep, 0x08), bar0 = fxp_rd(ep, 0x10);
			printf("fuxi-pcie: endpoint id=%#x (vendor %#x device %#x) class=%#x bar0=%#x%s\n", id,
			    id & 0xffffu, id >> 16, cc >> 8, bar0,
			    id == 0x110717cbu ? " = WCN7850" : " (not the WCN7850's 17cb:1107)");
			fxp_result.vendor_device = id;
			if (id == 0x110717cbu && fxp_wifi_wanted) {
				fxp_epcfg = ep;
				fxp_bar0_va = 0;
				fxp_bar0_phys = 0;
				fxp_bar0_size = 0;
				fxp_bar0_flags = 0;
				if (fxp_pci_command(ep, 0, FXP_PCI_MEM | FXP_PCI_MASTER) &&
				    fxp_pci_command(fxp_dbi, 0, FXP_PCI_MASTER)) {
					fxp_wr(ep, 0x10, 0xffffffffu);
					uint32_t lo = fxp_rd(ep, 0x10);
					fxp_wr(ep, 0x14, 0xffffffffu);
					(void)fxp_rd(ep, 0x14);
					uint32_t sz = ~(lo & ~0xfu) + 1u;
					if (!(lo & 1u) && sz >= 0x1000u && sz <= 0x2000000u && !(sz & (sz - 1u))) {
						uint32_t base = (FXP_MEM_LO + sz - 1u) & ~(sz - 1u);
						if (base + sz <= FXP_MEM_HI) {
							fxp_bar0_phys = base;
							fxp_bar0_size = sz;
							fxp_bar0_flags = lo & 0xfu;
							fxp_wr(ep, 0x10, base | fxp_bar0_flags);
							fxp_wr(ep, 0x14, 0);
							fxp_wr(fxp_dbi, 0x20, ((base + sz - 1u) & 0xfff00000u) | ((base >> 16) & 0xfff0u));
							fxp_wr(fxp_dbi, FXP_IATU_OB1 + 0x08, base);
							fxp_wr(fxp_dbi, FXP_IATU_OB1 + 0x0c, 0);
							fxp_wr(fxp_dbi, FXP_IATU_OB1 + 0x10, base + sz - 1u);
							fxp_wr(fxp_dbi, FXP_IATU_OB1 + 0x14, base);
							fxp_wr(fxp_dbi, FXP_IATU_OB1 + 0x18, 0);
							fxp_wr(fxp_dbi, FXP_IATU_OB1 + 0x00, 0);
							fxp_wr(fxp_dbi, FXP_IATU_OB1 + 0x04, 1u << 31);
							if (fxp_wait_bits(fxp_dbi, FXP_IATU_OB1 + 0x04, 1u << 31, 1u << 31, 5, 9000)) {
								fxp_wifi_active = true;
								printf("fuxi-pcie: wifi runtime bar0=%#x size=%#x epcfg kept open\n",
								    base, sz);
								return FXP_OK;
							}
						}
					}
				}
				fxp_epcfg = 0;
			}
			if (id == 0x110717cbu && !fxp_wifi_wanted) {
				fxp_smmu_look(FXP_WCN7850_SID); /* Original routing before the BHI probe. */
				fxp_smmu_look(0x1400u);
				fxp_mhi_peek(ep);
			}
			ml_io_unmap(ep, FXP_MMIO_PAGE_SIZE);
		}
	}
	fxp_wr(fxp_dbi, FXP_IATU_OB0 + 0x04, 0);                     /* region disabled again */
	return FXP_OK;
}

/* Index i is stage i+1. */
static const struct {
	const char *name;
	FxpUp up;
	FxpDown down;
} fxp_stages[FXP_STATE_COUNT - 1] = {
	{ "rails",   fxp_rails_up,   fxp_rails_down },
	{ "wlan_en", fxp_wlan_en_up, fxp_wlan_en_down },
	{ "gdsc",    fxp_gdsc_up,    fxp_gdsc_down },
	{ "clocks",  fxp_clocks_up,  fxp_clocks_down },
	{ "phy",     fxp_phy_up,     fxp_phy_down },
	{ "link",    fxp_link_up,    fxp_link_down },
};

static void
fxp_teardown(FxpState from)
{
	for (int i = (int)from; i > 0; i--) {
		printf("fuxi-pcie: teardown %s\n", fxp_stages[i - 1].name);
		fxp_stages[i - 1].down();
	}
}

const FxpResult *
hakios_fuxi_pcie_result(void)
{
	return &fxp_result;
}

int
hakios_fuxi_pcie(void)
{
	uint32_t want = 0;

	fxp_bhi_wanted = false;
	fxp_wifi_wanted = false;
	fxp_wifi_active = false;
	fxp_result.reached = FXP_STATE_OFF;
	fxp_result.error = FXP_ERR_DISABLED;
	if (!PE_parse_boot_argn("fuxi_pcie", &want, sizeof(want)) || want == 0) {
		return FXP_ERR_DISABLED;
	}
	/* r126: fuxi_pcie=7 is stage 6 plus the BHI SBL hand-off (a separate boot-arg did not fit the
	 * loader's 607-character line). fuxi_pcie=8 leaves the link/EP open for ath12k (hakios.fuxi_wifi.c). */
	if (want == FXP_STATE_COUNT) {
		fxp_bhi_wanted = true;
		want = FXP_STATE_LINK;
		printf("fuxi-pcie: fuxi_pcie=%u: link, then BHI SBL hand-off\n", (unsigned)FXP_STATE_COUNT);
	} else if (want == FXP_STATE_COUNT + 1u) {
		fxp_wifi_wanted = true;
		want = FXP_STATE_LINK;
		printf("fuxi-pcie: fuxi_pcie=%u: link kept up for ath12k runtime\n", (unsigned)(FXP_STATE_COUNT + 1u));
	}
	if (want >= FXP_STATE_COUNT) {
		printf("fuxi-pcie: fuxi_pcie=%u out of range, nothing done\n", want);
		fxp_result.error = FXP_ERR_ARG;
		return FXP_ERR_ARG;
	}
	fxp_result.error = FXP_OK;
	for (uint32_t s = 1; s <= want; s++) {
		int rc = fxp_stages[s - 1].up();
		printf("fuxi-pcie: stage %u %s rc=%d\n", s, fxp_stages[s - 1].name, rc);
		if (rc != FXP_OK) {
			fxp_result.error = rc;
			break;
		}
		fxp_result.reached = (FxpState)s;
	}
	/* Keep the link only when it came up at stage 6; otherwise undo all. */
	if (fxp_result.error != FXP_OK || fxp_result.reached != FXP_STATE_LINK ||
	    (fxp_wifi_wanted && !fxp_wifi_active)) {
		if (fxp_result.error == FXP_OK && fxp_wifi_wanted && !fxp_wifi_active)
			fxp_result.error = FXP_ERR_LINK;
		fxp_teardown(fxp_result.reached);
	}
	return fxp_result.error;
}

#ifndef FXP_HOST_TEST

/* ---- Runtime Wi-Fi PCIe / MSI / SMMU hooks (used by hakios.fuxi_wifi.c) ------------------- */

static struct fxp_s1 fxp_wifi_s1;
static struct fxp_msi_state fxp_wifi_msi;
static uint32_t fxp_wifi_msi_iova;
static uint32_t fxp_wifi_msi_mme;
static vm_offset_t fxp_wifi_smmu_mem;
static uint64_t fxp_wifi_smmu_mem_bytes;

static LCK_GRP_DECLARE(fxp_k57_lck_grp, "hakios-fuxi-pcie-k57");
static LCK_MTX_DECLARE(fxp_k57_lock, &fxp_k57_lck_grp);
static hakios_k57_pcie_sm_t fxp_k57_sm;
static uint32_t fxp_k57_dark_mirror;
static uint32_t fxp_k57_rc_lnk_off, fxp_k57_ep_lnk_off;
static uint32_t fxp_k63_rc_l1ss_off, fxp_k63_ep_l1ss_off;
static uint32_t fxp_k63_l1ss_mask_on;
static uint8_t  fxp_k63_l1ss_fault;
static int fxp_k57_cfg_inited;
static uint32_t fxp_k57_aspm_en = 1u; /* v4+: pure ASPM L1.0 (PARF clears REQ_NOT_ENTR_L1, gpio95 clkreq muxed) */
static uint32_t fxp_k57_clkpm_en = 1u; /* v5: Clock Power Management (LNKCTL bit 8 if EP LNKCAP bit 18 set) */
static uint32_t fxp_k57_sn7_en = 1u;
static uint32_t fxp_k63_l1ss_mode = 0u; /* r957-k63-l1ss v3: default 0 (stock r956 ASPM L1.0 + teardown guards); opt-in 1=L1.1, 2=L1.1+L1.2 */
extern bool hakios_is_quiescing(void) __attribute__((weak));

static uint32_t __attribute__((noinline)) HAKIOS_K63_NOFP
fxp_k63_find_ext_cap(vm_offset_t base, uint32_t cap_id)
{
	if (!base) {
		return 0u;
	}
	uint32_t off = HAKIOS_K63_PCIE_EXT_CAP_START;
	for (unsigned n = 0u; n < 32u && off >= HAKIOS_K63_PCIE_EXT_CAP_START && off <= HAKIOS_K63_PCIE_EXT_CAP_LIMIT; n++) {
		uint32_t hdr = fxp_rd(base, off);
		if (!hakios_k63_pcie_ext_cap_hdr_valid(hdr)) {
			return 0u;
		}
		if (hakios_k63_pcie_ext_cap_id(hdr) == cap_id) {
			return off;
		}
		uint32_t next = hakios_k63_pcie_ext_cap_next(hdr);
		if (next == 0u || next == off) {
			return 0u;
		}
		off = next;
	}
	return 0u;
}

static void
fxp_k57_init_cfg_locked(void)
{
	if (fxp_k57_cfg_inited) {
		return;
	}
	uint32_t wb1 = 1u;
	(void)PE_parse_boot_argn("wb1", &wb1, sizeof(wb1));
	(void)PE_parse_boot_argn("fuxi_pcie_aspm", &fxp_k57_aspm_en, sizeof(fxp_k57_aspm_en));
	(void)PE_parse_boot_argn("fuxi_pcie_clkpm", &fxp_k57_clkpm_en, sizeof(fxp_k57_clkpm_en));
	(void)PE_parse_boot_argn("fuxi_pcie_dark_sn7", &fxp_k57_sn7_en, sizeof(fxp_k57_sn7_en));
	(void)PE_parse_boot_argn("fuxi_pcie_l1ss", &fxp_k63_l1ss_mode, sizeof(fxp_k63_l1ss_mode));
	if (wb1 == 0u) {
		fxp_k57_aspm_en = 0u;
		fxp_k57_clkpm_en = 0u;
		fxp_k57_sn7_en = 0u;
		fxp_k63_l1ss_mode = 0u;
	}
	hakios_k57_pcie_sm_init(&fxp_k57_sm);
	fxp_k63_l1ss_mask_on = 0u;
	fxp_k57_cfg_inited = 1;
	printf("fuxi-pcie: r954-k57 standby armed (aspm_l1=%u clkpm=%u dark_sn7=%u l1ss=%u debounce_ms=%u)\n",
	    fxp_k57_aspm_en, fxp_k57_clkpm_en, fxp_k57_sn7_en, fxp_k63_l1ss_mode, HAKIOS_K57_PCIE_DARK_DEBOUNCE_MS);
}

static void
fxp_k57_clear_aspm_hw(void)
{
	if (!fxp_k57_sm.aspm_l1_on && !fxp_k57_sm.clkpm_on && fxp_k63_l1ss_mask_on == 0u) {
		return;
	}
	bool k63_link_up = false;
	if (fxp_dbi) {
		uint32_t dbg1 = fxp_rd(fxp_dbi, FXP_DBI_PORT_DEBUG1);
		k63_link_up = (dbg1 != UINT32_MAX && (dbg1 & FXP_LINK_UP) != 0u && !(dbg1 & FXP_IN_TRAINING));
	}
	/* PCIe spec reverse order: disable CLKPM + ASPM on EP first (only if link up), then RC, then L1SS on EP then RC */
	bool k63_ep_ok = k63_link_up && fxp_epcfg && (fxp_rd(fxp_epcfg, 0) == 0x110717cbu);
	if (k63_ep_ok && fxp_k57_ep_lnk_off) {
		uint32_t cur = fxp_rd(fxp_epcfg, fxp_k57_ep_lnk_off);
		fxp_wr(fxp_epcfg, fxp_k57_ep_lnk_off,
		    hakios_k57_pcie_lnkctl_disable_aspm_clkpm(cur, fxp_k57_sm.clkpm_on != 0u));
	}
	if (fxp_dbi && fxp_k57_rc_lnk_off) {
		uint32_t cur = fxp_rd(fxp_dbi, fxp_k57_rc_lnk_off);
		fxp_wr(fxp_dbi, fxp_k57_rc_lnk_off, hakios_k57_pcie_lnkctl_disable_aspm(cur));
	}
	if (fxp_k63_l1ss_mask_on != 0u) {
		if (k63_ep_ok && fxp_k63_ep_l1ss_off && fxp_rd(fxp_epcfg, 0) == 0x110717cbu) {
			uint32_t c1 = fxp_rd(fxp_epcfg, fxp_k63_ep_l1ss_off + HAKIOS_K63_L1SS_CTL1_OFF);
			fxp_wr(fxp_epcfg, fxp_k63_ep_l1ss_off + HAKIOS_K63_L1SS_CTL1_OFF,
			    hakios_k63_pcie_l1ss_ctl1_disable(c1, fxp_k63_l1ss_mask_on));
		}
		if (fxp_dbi && fxp_k63_rc_l1ss_off) {
			uint32_t c1 = fxp_rd(fxp_dbi, fxp_k63_rc_l1ss_off + HAKIOS_K63_L1SS_CTL1_OFF);
			fxp_wr(fxp_dbi, fxp_k63_rc_l1ss_off + HAKIOS_K63_L1SS_CTL1_OFF,
			    hakios_k63_pcie_l1ss_ctl1_disable(c1, fxp_k63_l1ss_mask_on));
		}
		fxp_k63_l1ss_mask_on = 0u;
	}
	fxp_k57_sm.aspm_l1_on = 0u;
	fxp_k57_sm.clkpm_on = 0u;
}

void hakios_fuxi_pcie_dark_tick(bool is_dark);
void
hakios_fuxi_pcie_dark_tick(bool is_dark)
{
	if (is_dark && hakios_is_quiescing != NULL && hakios_is_quiescing()) {
		is_dark = false;
	}
	if (!is_dark && __atomic_load_n(&fxp_k57_dark_mirror, __ATOMIC_ACQUIRE) == 0u &&
	    __atomic_load_n(&fxp_k57_cfg_inited, __ATOMIC_ACQUIRE) != 0) {
		return;
	}
	if (!ml_get_interrupts_enabled()) {
		return;
	}
	lck_mtx_lock(&fxp_k57_lock);
	fxp_k57_init_cfg_locked();
	const bool ready = (fxp_wifi_active && fxp_epcfg != 0 && fxp_dbi != 0 &&
	    fxp_result.reached == FXP_STATE_LINK && fxp_result.error == FXP_OK);
	uint64_t now_ns = 0ull;
	absolutetime_to_nanoseconds(mach_absolute_time(), &now_ns);
	const uint32_t act = hakios_k57_pcie_step(&fxp_k57_sm, fxp_k57_aspm_en, fxp_k57_sn7_en,
	    ready, is_dark, now_ns / NSEC_PER_MSEC);
	if (act == HAKIOS_K57_PCIE_ACT_ENTER_DARK) {
		uint32_t log_rc_lcap = 0u, log_ep_lcap = 0u, log_rc_ctl = 0u, log_ep_ctl = 0u;
		if (fxp_k57_aspm_en != 0u && fxp_k57_sm.aspm_fault == 0u) {
			uint32_t dbg1 = fxp_rd(fxp_dbi, FXP_DBI_PORT_DEBUG1);
			bool link_up = (dbg1 != UINT32_MAX && (dbg1 & FXP_LINK_UP) != 0u && !(dbg1 & FXP_IN_TRAINING));
			if (link_up && fxp_rd(fxp_epcfg, 0) == 0x110717cbu) {
				uint32_t rc_cap = fxp_pcie_cap(fxp_dbi);
				uint32_t ep_cap = fxp_pcie_cap(fxp_epcfg);
				if (rc_cap && rc_cap <= 0xecu && ep_cap && ep_cap <= 0xecu) {
					uint32_t rc_lcap = fxp_rd(fxp_dbi, rc_cap + 0x0cu);
					uint32_t ep_lcap = fxp_rd(fxp_epcfg, ep_cap + 0x0cu);
					log_rc_lcap = rc_lcap; log_ep_lcap = ep_lcap;
					if (hakios_k57_pcie_can_enable_l1(rc_lcap, ep_lcap)) {
						fxp_k57_rc_lnk_off = rc_cap + 0x10u;
						fxp_k57_ep_lnk_off = ep_cap + 0x10u;
						uint32_t rc_ctl = fxp_rd(fxp_dbi, fxp_k57_rc_lnk_off);
						uint32_t ep_ctl = fxp_rd(fxp_epcfg, fxp_k57_ep_lnk_off);
						const bool want_clkpm = (fxp_k57_clkpm_en != 0u) && hakios_k57_pcie_can_enable_clkpm(ep_lcap);
						/* r957-k63d: program L1SS_CTL1 (ASPM L1.1 only by default) BEFORE enabling ASPM L1 */
						uint32_t k63_rc_l1cap = 0u, k63_ep_l1cap = 0u, k63_l1mask = 0u;
						if (fxp_k63_l1ss_mode != 0u && fxp_k63_l1ss_fault == 0u) {
							uint32_t rc_l1 = fxp_k63_find_ext_cap(fxp_dbi, HAKIOS_K63_PCIE_EXT_CAP_L1SS);
							uint32_t ep_l1 = fxp_k63_find_ext_cap(fxp_epcfg, HAKIOS_K63_PCIE_EXT_CAP_L1SS);
							if (rc_l1 && ep_l1) {
								k63_rc_l1cap = fxp_rd(fxp_dbi, rc_l1 + HAKIOS_K63_L1SS_CAP_OFF);
								k63_ep_l1cap = fxp_rd(fxp_epcfg, ep_l1 + HAKIOS_K63_L1SS_CAP_OFF);
								k63_l1mask = hakios_k63_pcie_l1ss_mask(fxp_k63_l1ss_mode, k63_rc_l1cap, k63_ep_l1cap);
								if (k63_l1mask != 0u) {
									fxp_k63_rc_l1ss_off = rc_l1;
									fxp_k63_ep_l1ss_off = ep_l1;
									uint32_t rc_c1 = fxp_rd(fxp_dbi, rc_l1 + HAKIOS_K63_L1SS_CTL1_OFF);
									uint32_t ep_c1 = fxp_rd(fxp_epcfg, ep_l1 + HAKIOS_K63_L1SS_CTL1_OFF);
									fxp_wr(fxp_dbi, rc_l1 + HAKIOS_K63_L1SS_CTL1_OFF, hakios_k63_pcie_l1ss_ctl1_enable(rc_c1, k63_l1mask));
									fxp_wr(fxp_epcfg, ep_l1 + HAKIOS_K63_L1SS_CTL1_OFF, hakios_k63_pcie_l1ss_ctl1_enable(ep_c1, k63_l1mask));
									fxp_k63_l1ss_mask_on = k63_l1mask;
								}
							}
						}
						/* PCIe spec order: enable ASPM L1 on RC first, then EP (+ optional CLKPM) */
						fxp_wr(fxp_dbi, fxp_k57_rc_lnk_off, hakios_k57_pcie_lnkctl_enable_l1(rc_ctl));
						fxp_wr(fxp_epcfg, fxp_k57_ep_lnk_off, hakios_k57_pcie_lnkctl_enable_l1_clkpm(ep_ctl, want_clkpm));
						if (fxp_rd(fxp_epcfg, 0) == 0x110717cbu) {
							log_rc_ctl = fxp_rd(fxp_dbi, fxp_k57_rc_lnk_off);
							log_ep_ctl = fxp_rd(fxp_epcfg, fxp_k57_ep_lnk_off);
							fxp_k57_sm.aspm_l1_on = 1u;
							fxp_k57_sm.clkpm_on = (want_clkpm && (log_ep_ctl & HAKIOS_K57_PCIE_LNKCTL_CLKPM) != 0u) ? 1u : 0u;
							if (fxp_k57_sm.entries <= 4ull) {
								printf("fuxi-pcie: r957-k63-l1ss rc_off=%#x ep_off=%#x cap=%#x/%#x mask=%#x\n",
								    fxp_k63_rc_l1ss_off, fxp_k63_ep_l1ss_off, k63_rc_l1cap & 0x1fu, k63_ep_l1cap & 0x1fu, fxp_k63_l1ss_mask_on);
							}
						} else {
							if (fxp_k63_l1ss_mask_on != 0u) { fxp_k63_l1ss_fault = 1u; }
							fxp_k57_sm.aspm_l1_on = 1u;
							fxp_k57_sm.clkpm_on = want_clkpm ? 1u : 0u;
							fxp_k57_clear_aspm_hw();
							fxp_k57_sm.aspm_fault = 1u;
							printf("fuxi-pcie: r954-k57 aspm_l1 readback fault, self-disarmed\n");
						}
					}
				}
			}
		}
		if (fxp_k57_sn7_en != 0u && fxp_sn7_voted && fxp_drv && fxp_sn7_dark_word != 0u) {
			lck_mtx_lock(&hakios_rsc_lock);
			int v = fxp_send(fxp_drv, &fxp_sn7_address, &fxp_sn7_dark_word, 1);
			lck_mtx_unlock(&hakios_rsc_lock);
			if (v == 0) {
				fxp_k57_sm.sn7_relaxed = 1u;
			}
		}
		__atomic_store_n(&fxp_k57_dark_mirror, 1u, __ATOMIC_RELEASE);
		if (fxp_k57_sm.entries <= 8ull) {
			printf("fuxi-pcie: r954-k57 dark-enter aspm_l1=%u clkpm=%u(rc=%#x ep=%#x lcap=%#x/%#x cap_clkpm=%u) sn7_lo=%u(word=%#x) (entries=%llu)\n",
			    (unsigned)fxp_k57_sm.aspm_l1_on, (unsigned)fxp_k57_sm.clkpm_on,
			    log_rc_ctl & 0xffffu, log_ep_ctl & 0xffffu,
			    (log_rc_lcap >> 10) & 3u, (log_ep_lcap >> 10) & 3u,
			    (unsigned)hakios_k57_pcie_can_enable_clkpm(log_ep_lcap),
			    (unsigned)fxp_k57_sm.sn7_relaxed, fxp_sn7_dark_word,
			    (unsigned long long)fxp_k57_sm.entries);
		}
	} else if (act == HAKIOS_K57_PCIE_ACT_EXIT_DARK) {
		if (fxp_k57_sm.sn7_relaxed && fxp_sn7_voted && fxp_drv && fxp_sn7_word != 0u) {
			lck_mtx_lock(&hakios_rsc_lock);
			(void)fxp_send(fxp_drv, &fxp_sn7_address, &fxp_sn7_word, 1);
			lck_mtx_unlock(&hakios_rsc_lock);
			fxp_k57_sm.sn7_relaxed = 0u;
		}
		fxp_k57_clear_aspm_hw();
		__atomic_store_n(&fxp_k57_dark_mirror, 0u, __ATOMIC_RELEASE);
		if (fxp_k57_sm.exits <= 8ull) {
			printf("fuxi-pcie: r954-k57 dark-exit aspm_l1=0 sn7_hi=1 (exits=%llu)\n",
			    (unsigned long long)fxp_k57_sm.exits);
		}
	}
	lck_mtx_unlock(&fxp_k57_lock);
}

void hakios_fuxi_pcie_wake_now(void);
void
hakios_fuxi_pcie_wake_now(void)
{
	if (__atomic_load_n(&fxp_k57_dark_mirror, __ATOMIC_ACQUIRE) == 0u) {
		return;
	}
	hakios_fuxi_pcie_dark_tick(false);
}

bool
hakios_fuxi_pcie_wifi_ready(void)
{
	return fxp_wifi_active && fxp_epcfg != 0 && fxp_dbi != 0 &&
	       fxp_result.reached == FXP_STATE_LINK && fxp_result.error == FXP_OK;
}

uint32_t
hakios_fuxi_pcie_bar0_len(void)
{
	return fxp_wifi_active ? fxp_bar0_size : 0u;
}

volatile void *
hakios_fuxi_pcie_bar0_map(void)
{
	if (!hakios_fuxi_pcie_wifi_ready() || fxp_bar0_phys == 0 || fxp_bar0_size == 0)
		return NULL;
	if (fxp_bar0_va == 0)
		fxp_bar0_va = fxp_io_map_aligned(fxp_bar0_phys, fxp_bar0_size, VM_WIMG_IO, &fxp_bar0_raw, &fxp_bar0_map_size);
	return (volatile void *)fxp_bar0_va;
}

int
hakios_fuxi_pcie_cfg_read(unsigned offset, unsigned size, unsigned *value)
{
	uint32_t dword;

	if (!hakios_fuxi_pcie_wifi_ready() || value == NULL || offset >= 0x1000u ||
	    (size != 1u && size != 2u && size != 4u) || ((offset & 3u) + size > 4u))
		return -1;
	dword = fxp_rd(fxp_epcfg, offset & ~3u);
	dword >>= (offset & 3u) * 8u;
	if (size == 1u)
		*value = dword & 0xffu;
	else if (size == 2u)
		*value = dword & 0xffffu;
	else
		*value = dword;
	return 0;
}

int
hakios_fuxi_pcie_cfg_write(unsigned offset, unsigned size, unsigned value)
{
	uint32_t aligned, dword, shift, mask;

	if (!hakios_fuxi_pcie_wifi_ready() || offset >= 0x1000u ||
	    (size != 1u && size != 2u && size != 4u) || ((offset & 3u) + size > 4u))
		return -1;
	aligned = offset & ~3u;
	shift = (offset & 3u) * 8u;
	mask = (size == 4u) ? 0xffffffffu : (((1u << (size * 8u)) - 1u) << shift);
	if (size == 4u) {
		dword = value;
	} else {
		dword = fxp_rd(fxp_epcfg, aligned);
		dword = (dword & ~mask) | ((value << shift) & mask);
	}
	/* Preserve MME and re-apply 32-bit MSI address/data whenever MSI enable is written after chip reset. */
	if (fxp_wifi_msi.saved && fxp_wifi_msi.has_msi && aligned == fxp_wifi_msi.msi_off &&
	    fxp_wifi_msi_iova != 0) {
		if (dword & (1u << 16)) {
			dword = (dword & ~(7u << 20)) | (fxp_wifi_msi_mme << 20);
			fxp_wr(fxp_epcfg, fxp_wifi_msi.msi_off + 4u, fxp_wifi_msi_iova);
			if (fxp_wifi_msi.is64) {
				fxp_wr(fxp_epcfg, fxp_wifi_msi.msi_off + 8u, 0);
				fxp_wr(fxp_epcfg, fxp_wifi_msi.msi_off + 0xcu, 0);
			} else {
				fxp_wr(fxp_epcfg, fxp_wifi_msi.msi_off + 8u, 0);
			}
			if (fxp_rd(fxp_epcfg, 0x10u) == 0 && fxp_bar0_phys != 0) {
				fxp_wr(fxp_epcfg, 0x10u, fxp_bar0_phys | fxp_bar0_flags);
				fxp_wr(fxp_epcfg, 0x14u, 0);
			}
			/* Global/hot reset in ath12k_pci_sw_reset can drop EP command or OB1 enable. */
			if ((fxp_rd(fxp_epcfg, 0x04u) & (FXP_PCI_MEM | FXP_PCI_MASTER)) !=
			    (FXP_PCI_MEM | FXP_PCI_MASTER)) {
				(void)fxp_pci_command(fxp_epcfg, FXP_PCI_MEM | FXP_PCI_MASTER, 0);
			}
			(void)fxp_pci_command(fxp_dbi, FXP_PCI_MEM | FXP_PCI_MASTER, 0);
			if ((fxp_rd(fxp_dbi, FXP_IATU_OB1 + 0x04) & (1u << 31)) == 0 && fxp_bar0_phys != 0) {
				fxp_wr(fxp_dbi, 0x20, ((fxp_bar0_phys + fxp_bar0_size - 1u) & 0xfff00000u) |
				    ((fxp_bar0_phys >> 16) & 0xfff0u));
				fxp_wr(fxp_dbi, FXP_IATU_OB1 + 0x08, fxp_bar0_phys);
				fxp_wr(fxp_dbi, FXP_IATU_OB1 + 0x0c, 0);
				fxp_wr(fxp_dbi, FXP_IATU_OB1 + 0x10, fxp_bar0_phys + fxp_bar0_size - 1u);
				fxp_wr(fxp_dbi, FXP_IATU_OB1 + 0x14, fxp_bar0_phys);
				fxp_wr(fxp_dbi, FXP_IATU_OB1 + 0x18, 0);
				fxp_wr(fxp_dbi, FXP_IATU_OB1 + 0x00, 0);
				fxp_wr(fxp_dbi, FXP_IATU_OB1 + 0x04, 1u << 31);
			}
		}
	}
	fxp_wr(fxp_epcfg, aligned, dword);
	if (aligned == 0x04u) {
		uint32_t rc_bits = dword & (FXP_PCI_MEM | FXP_PCI_MASTER);
		if (rc_bits)
			(void)fxp_pci_command(fxp_dbi, rc_bits, 0);
	}
	return 0;
}

int
hakios_fuxi_pcie_enable(int bus_master)
{
	uint32_t bits = FXP_PCI_MEM | (bus_master ? FXP_PCI_MASTER : 0u);

	if (!hakios_fuxi_pcie_wifi_ready())
		return -1;
	if (fxp_rd(fxp_epcfg, 0x10u) == 0 && fxp_bar0_phys != 0) {
		fxp_wr(fxp_epcfg, 0x10u, fxp_bar0_phys | fxp_bar0_flags);
		fxp_wr(fxp_epcfg, 0x14u, 0);
	}
	fxp_wr(fxp_dbi, 0x20, ((fxp_bar0_phys + fxp_bar0_size - 1u) & 0xfff00000u) | ((fxp_bar0_phys >> 16) & 0xfff0u));
	fxp_wr(fxp_dbi, FXP_IATU_OB1 + 0x04, 1u << 31);
	if (!fxp_pci_command(fxp_dbi, bits, 0) || !fxp_pci_command(fxp_epcfg, bits, 0))
		return -1;
	return 0;
}

void
hakios_fuxi_pcie_disable(void)
{
	if (!hakios_fuxi_pcie_wifi_ready())
		return;
	(void)fxp_pci_command(fxp_epcfg, 0, FXP_PCI_MASTER);
}

int
hakios_fuxi_pcie_msi_setup(bool on, uint32_t vectors, uint32_t msi_iova, uint32_t *out_granted)
{
	uint32_t cap;

	if (!hakios_fuxi_pcie_wifi_ready())
		return -1;
	cap = fxp_pcie_cap(fxp_epcfg);
	if (!on) {
		fxp_ep_msi_setup(fxp_epcfg, cap, false, &fxp_wifi_msi);
		fxp_wifi_msi_iova = 0;
		fxp_wifi_msi_mme = 0;
		return 0;
	}
	if (msi_iova == 0 || vectors == 0)
		return -1;
	memset(&fxp_wifi_msi, 0, sizeof(fxp_wifi_msi));
	fxp_wifi_msi.saved = true;
	fxp_wifi_msi.lnk_off = (cap && cap <= 0xecu) ? cap + 0x10u : 0;
	if (fxp_wifi_msi.lnk_off) {
		fxp_wifi_msi.orig_lnkctl = fxp_rd(fxp_epcfg, fxp_wifi_msi.lnk_off);
		fxp_wr(fxp_epcfg, fxp_wifi_msi.lnk_off, fxp_wifi_msi.orig_lnkctl & ~3u);
	}
	fxp_wifi_msi.orig_imsi_lo = fxp_rd(fxp_dbi, 0x820u);
	fxp_wifi_msi.orig_imsi_hi = fxp_rd(fxp_dbi, 0x824u);
	fxp_wifi_msi.orig_imsi_en = fxp_rd(fxp_dbi, 0x828u);
	fxp_wifi_msi.orig_imsi_mask = fxp_rd(fxp_dbi, 0x82cu);
	uint32_t st = fxp_rd(fxp_dbi, 0x830u);
	if (st)
		fxp_wr(fxp_dbi, 0x830u, st);
	fxp_wr(fxp_dbi, 0x820u, msi_iova);
	fxp_wr(fxp_dbi, 0x824u, 0);
	fxp_wr(fxp_dbi, 0x82cu, 0xffffffffu); /* vectors unmasked individually as handlers attach */
	fxp_wr(fxp_dbi, 0x828u, 0xffffffffu);

	uint32_t msi = fxp_find_cap(fxp_epcfg, 0x05u);
	if (!msi || msi > 0xecu) {
		fxp_ep_msi_setup(fxp_epcfg, cap, false, &fxp_wifi_msi);
		return -1;
	}
	fxp_wifi_msi.has_msi = true;
	fxp_wifi_msi.msi_off = msi;
	fxp_wifi_msi.orig_msictl = fxp_rd(fxp_epcfg, msi);
	fxp_wifi_msi.is64 = (fxp_wifi_msi.orig_msictl & (1u << 23)) != 0;
	fxp_wifi_msi.orig_addr_lo = fxp_rd(fxp_epcfg, msi + 4u);
	fxp_wifi_msi.orig_addr_hi = fxp_wifi_msi.is64 ? fxp_rd(fxp_epcfg, msi + 8u) : 0;
	fxp_wifi_msi.orig_data = fxp_rd(fxp_epcfg, msi + (fxp_wifi_msi.is64 ? 0xcu : 8u));
	uint32_t mmc = (fxp_wifi_msi.orig_msictl >> 17) & 7u;
	uint32_t mme = 0;
	while ((1u << mme) < vectors && mme < mmc && mme < 5u)
		mme++;
	if ((1u << mme) > vectors && mme > mmc)
		mme = mmc;
	fxp_wifi_msi_iova = msi_iova;
	fxp_wifi_msi_mme = mme;
	fxp_wr(fxp_epcfg, msi + 4u, msi_iova);
	if (fxp_wifi_msi.is64) {
		fxp_wr(fxp_epcfg, msi + 8u, 0);
		fxp_wr(fxp_epcfg, msi + 0xcu, 0);
	} else {
		fxp_wr(fxp_epcfg, msi + 8u, 0);
	}
	fxp_wr(fxp_epcfg, msi, (fxp_wifi_msi.orig_msictl & ~((7u << 20) | (1u << 16))) | (mme << 20));
	if (out_granted != NULL)
		*out_granted = 1u << mme;
	printf("fuxi-pcie: wifi msi iova=%#x is64=%u mmc=%u mme=%u granted=%u\n",
	    msi_iova, (unsigned)fxp_wifi_msi.is64, mmc, mme, 1u << mme);
	return 0;
}

uint32_t
hakios_fuxi_pcie_imsi_poll_ack(uint32_t mask_shadow)
{
	if (!fxp_dbi)
		return 0u;
	uint32_t st = fxp_rd(fxp_dbi, 0x830u);
	uint32_t active = st & ~mask_shadow;
	if (active)
		fxp_wr(fxp_dbi, 0x830u, active);
	return active;
}

void
hakios_fuxi_pcie_imsi_set_mask(uint32_t mask)
{
	if (fxp_dbi)
		fxp_wr(fxp_dbi, 0x82cu, mask);
}

bool
hakios_fuxi_pcie_smmu_map_wifi(uint64_t phys_base, uint64_t size, uint64_t *out_iova, uint64_t *out_msi_iova)
{
	const uint64_t pool_iova = 0x10000000ull; /* inside L1[0], 2 MiB aligned */
	const uint64_t rw_pte = 3ull | (1ull << 10) | (3ull << 8) | (1ull << 6) | (1ull << 11);
	uint64_t rounded_size, n_pages, n_pool_l2, msi_iova, n_tables, total_bytes;
	uint64_t tables_phys, *l1, *l2;
	vm_offset_t tables_va = 0;

	if (!hakios_fuxi_pcie_wifi_ready() || size == 0 || out_iova == NULL || out_msi_iova == NULL)
		return false;
	if (fxp_wifi_s1.cb_touched)
		return false;
	rounded_size = round_page(size);
	n_pages = rounded_size / FXP_S1_PAGE;
	n_pool_l2 = (rounded_size + 0x1fffffull) / 0x200000ull;
	msi_iova = pool_iova + n_pool_l2 * 0x200000ull;
	if (msi_iova + FXP_S1_PAGE >= 0x40000000ull || (pool_iova & 0x1fffffull))
		return false;

	memset(&fxp_wifi_s1, 0, sizeof(fxp_wifi_s1));
	if (!fxp_s1_select(&fxp_wifi_s1))
		return false;

	/* Pages: [0]=L1, [1]=L2, [2 .. 2+n_pool_l2-1]=pool L3, [2+n_pool_l2]=msi L3, [3+n_pool_l2]=msi sink */
	n_tables = 3ull + n_pool_l2;
	total_bytes = (n_tables + 1ull) * FXP_S1_PAGE;
	if (kmem_alloc_contig(kernel_map, &tables_va, total_bytes, 0, 0, 0,
	    KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		printf("fuxi-pcie: wifi smmu table alloc failed (%llu B)\n", total_bytes);
		ml_io_unmap(fxp_wifi_s1.smmu, FXP_SMMU_SIZE);
		fxp_wifi_s1.smmu = 0;
		return false;
	}
	tables_phys = kvtophys(tables_va);
	if (!tables_phys || (tables_phys & (FXP_S1_PAGE - 1u))) {
		kmem_free(kernel_map, tables_va, total_bytes);
		ml_io_unmap(fxp_wifi_s1.smmu, FXP_SMMU_SIZE);
		fxp_wifi_s1.smmu = 0;
		return false;
	}
	fxp_wifi_smmu_mem = tables_va;
	fxp_wifi_smmu_mem_bytes = total_bytes;

	l1 = (uint64_t *)tables_va;
	l2 = (uint64_t *)(tables_va + FXP_S1_PAGE);
	l1[0] = (tables_phys + FXP_S1_PAGE) | 3ull;
	for (uint64_t b = 0; b < n_pool_l2; b++) {
		uint64_t l2_idx = (pool_iova >> 21) + b;
		l2[l2_idx] = (tables_phys + (2ull + b) * FXP_S1_PAGE) | 3ull;
	}
	for (uint64_t p = 0; p < n_pages; p++) {
		uint64_t *l3 = (uint64_t *)(tables_va + (2ull + p / 512ull) * FXP_S1_PAGE);
		l3[p % 512ull] = (phys_base + p * FXP_S1_PAGE) | rw_pte;
	}
	uint64_t *msi_l3 = (uint64_t *)(tables_va + (2ull + n_pool_l2) * FXP_S1_PAGE);
	uint64_t msi_sink_phys = tables_phys + (3ull + n_pool_l2) * FXP_S1_PAGE;
	l2[msi_iova >> 21] = (tables_phys + (2ull + n_pool_l2) * FXP_S1_PAGE) | 3ull;
	msi_l3[0] = msi_sink_phys | rw_pte;

	fxp_s1_clean(tables_va, (size_t)total_bytes);
	if (!fxp_s1_route(&fxp_wifi_s1, tables_phys)) {
		struct fxp_s1_regs restored = { 0 };
		uint32_t rfsr = 0;
		(void)fxp_s1_restore(&fxp_wifi_s1, &restored, &rfsr);
		kmem_free(kernel_map, tables_va, total_bytes);
		fxp_wifi_smmu_mem = 0;
		fxp_wifi_smmu_mem_bytes = 0;
		ml_io_unmap(fxp_wifi_s1.smmu, FXP_SMMU_SIZE);
		memset(&fxp_wifi_s1, 0, sizeof(fxp_wifi_s1));
		return false;
	}

	*out_iova = pool_iova;
	*out_msi_iova = msi_iova;
	printf("fuxi-pcie: wifi smmu s1 mapped pool=%#llx..%#llx (%llu MiB) msi=%#llx slot=%u cb=%u\n",
	    pool_iova, pool_iova + rounded_size - 1ull, rounded_size >> 20, msi_iova,
	    fxp_wifi_s1.slot, fxp_wifi_s1.bank);
	return true;
}

static void
fxp_stop_endpoint_and_smmu(bool quiesce)
{
	if (!quiesce && ml_get_interrupts_enabled()) {
		hakios_fuxi_pcie_wake_now();
	} else {
		fxp_k57_clear_aspm_hw();
		__atomic_store_n(&fxp_k57_dark_mirror, 0u, __ATOMIC_RELEASE);
	}
	if (fxp_epcfg && fxp_dbi) {
		uint32_t dbg1 = fxp_rd(fxp_dbi, FXP_DBI_PORT_DEBUG1);
		bool link_up = dbg1 != UINT32_MAX && (dbg1 & FXP_LINK_UP) != 0 && !(dbg1 & FXP_IN_TRAINING);
		uint32_t ep_id = link_up ? fxp_rd(fxp_epcfg, 0) : UINT32_MAX;
		bool ep_ok = link_up && ep_id == 0x110717cbu;
		uint32_t cap = ep_ok ? fxp_pcie_cap(fxp_epcfg) : 0;

		fxp_wr(fxp_dbi, 0x82cu, 0xffffffffu);
		fxp_wr(fxp_dbi, 0x828u, 0);
		fxp_wr(fxp_dbi, 0x830u, 0xffffffffu);
		if (fxp_bar0_va && ep_ok) {
			uint32_t ep_bar0 = fxp_rd(fxp_epcfg, 0x10u);
			uint32_t ep_cmd = fxp_rd(fxp_epcfg, 0x04u);
			uint32_t ob1 = fxp_rd(fxp_dbi, FXP_IATU_OB1 + 0x04u);
			if ((ep_bar0 & ~0xfu) == (fxp_bar0_phys & ~0xfu) &&
			    (ep_cmd & FXP_PCI_MEM) != 0 &&
			    ob1 != UINT32_MAX && (ob1 & (1u << 31)) != 0) {
				fxp_wr(fxp_bar0_va, 0x38u, 2u); /* MHICTRL RESET */
				delay_for_interval(5, NSEC_PER_MSEC);
			}
		}
		if (ep_ok && cap) {
			fxp_ep_msi_setup(fxp_epcfg, cap, false, &fxp_wifi_msi);
		}
		if (!quiesce) {
			fxp_wifi_msi_iova = 0;
			fxp_wifi_msi_mme = 0;
			memset(&fxp_wifi_msi, 0, sizeof(fxp_wifi_msi));
		}
		bool stopped;
		if (ep_ok) {
			stopped = fxp_bhi_stop_dma(fxp_epcfg, cap, true);
		} else {
			(void)fxp_pci_command(fxp_dbi, 0, FXP_PCI_MASTER);
			if (fxp_perst) {
				fxp_perst_assert(true);
				delay_for_interval(1, NSEC_PER_MSEC);
			}
			stopped = true;
			fxp_stop_log("fuxi-pcie: wifi stop skipped EP access (link_up=%u dbg1=%#x ep_id=%#x)\n",
			    (unsigned)link_up, dbg1, ep_id);
		}
		/* Hold PERST# low before disconnecting SMMU S1 so WCN7850 cannot issue late DMA (including single-core quiesce). */
		if (fxp_perst) {
			fxp_perst_assert(true);
			delay_for_interval(1, NSEC_PER_MSEC);
			if (!quiesce && fxp_parf) {
				fxp_set(fxp_parf, FXP_PARF_LTSSM, 0, FXP_LTSSM_EN);
			}
		}
		vm_offset_t s1_smmu = fxp_wifi_s1.smmu;
		if (fxp_wifi_s1.cb_touched) {
			struct fxp_s1_faults faults = fxp_s1_faults(&fxp_wifi_s1);
			struct fxp_s1_regs restored = { 0 };
			uint32_t rfsr = 0;
			bool reset = fxp_s1_restore(&fxp_wifi_s1, &restored, &rfsr);
			fxp_stop_log("fuxi-pcie: wifi smmu s1 stop sGFSR=%#x FSR=%#x FAR=%#x:%08x stopped=%u restored=%u\n",
			    faults.gfsr, faults.fsr, faults.far_hi, faults.far_lo, (unsigned)stopped, (unsigned)reset);
			/* During panic quiesce(), IRQs are off and VM locks cannot be taken safely. */
			if (!quiesce && stopped && reset && fxp_wifi_smmu_mem) {
				kmem_free(kernel_map, fxp_wifi_smmu_mem, fxp_wifi_smmu_mem_bytes);
				fxp_wifi_smmu_mem = 0;
				fxp_wifi_smmu_mem_bytes = 0;
			}
			memset(&fxp_wifi_s1, 0, sizeof(fxp_wifi_s1));
		}
		if (!quiesce && s1_smmu) {
			ml_io_unmap(s1_smmu, FXP_SMMU_SIZE);
		}
	}
}

void
hakios_fuxi_pcie_wifi_stop(bool quiesce)
{
	fxp_stop_endpoint_and_smmu(quiesce);
	if (!quiesce && fxp_result.reached > FXP_STATE_OFF) {
		fxp_teardown(fxp_result.reached);
		fxp_result.reached = FXP_STATE_OFF;
	}
	fxp_wifi_active = false;
	fxp_wifi_wanted = false;
}

/*
 * Cold-power-cycle WCN7850 across retry attempts while keeping pcie_0_gdsc /
 * pcie_0_phy_gdsc (PWRSTS_RET_ON in Linux gcc-sm8550.c) enabled and parent
 * rails / cx.lvl / mx.lvl / SN7 intact so re-enabling GDSC cannot wedge.
 */
int
hakios_fuxi_pcie_wifi_cold_cycle(unsigned off_ms)
{
	int rc;

	fxp_stop_endpoint_and_smmu(false);
	fxp_wifi_active = false;

	if (fxp_result.reached < FXP_STATE_GDSC || !fxp_drv || !fxp_pins || !fxp_on_count) {
		if (fxp_result.reached > FXP_STATE_OFF) {
			fxp_teardown(fxp_result.reached);
			fxp_result.reached = FXP_STATE_OFF;
		}
		fxp_wifi_wanted = false;
		if (off_ms > 0)
			delay_for_interval(off_ms, NSEC_PER_MSEC);
		return hakios_fuxi_pcie();
	}

	while (fxp_result.reached >= FXP_STATE_CLOCKS) {
		FxpState s = fxp_result.reached;
		printf("fuxi-pcie: cold-cycle teardown %s\n", fxp_stages[s - 1].name);
		fxp_stages[s - 1].down();
		fxp_result.reached = (FxpState)(s - 1);
	}

	fxp_stage1_undo();
	if (off_ms > 0)
		delay_for_interval(off_ms, NSEC_PER_MSEC);

	for (unsigned i = 0; i < fxp_on_count && fxp_on[i].kind == FWP_VOTE_ON; i++) {
		if (fxp_run_step(&fxp_on[i], i, "on")) {
			fxp_stage1_undo();
			fxp_result.error = FXP_ERR_RAIL;
			return FXP_ERR_RAIL;
		}
		fxp_on_done++;
	}

	fxp_bhi_wanted = false;
	fxp_wifi_wanted = true;
	fxp_result.error = FXP_OK;

	rc = fxp_wlan_en_up();
	printf("fuxi-pcie: cold-cycle stage 2 wlan_en rc=%d\n", rc);
	if (rc != FXP_OK) {
		fxp_stage1_undo();
		fxp_result.error = rc;
		return rc;
	}

	/*
	 * fxp_phy_down() asserts FXP_BCR_PCIE_0 & FXP_BCR_PCIE_0_PHY, whereas
	 * GCC clock branches (slv_axi) stay CLK_OFF while core BCR is asserted
	 * (cold boot enters with BCR=0, and Linux qcom_pcie_init_2_7_0 enables
	 * clocks before pulsing BCR reset in fxp_phy_up).
	 */
	fxp_bcr(FXP_BCR_PCIE_0, false);
	fxp_bcr(FXP_BCR_PCIE_0_PHY, false);
	delay_for_interval(1, NSEC_PER_MSEC);
	printf("fuxi-pcie: cold-cycle pre-clk bcr=%#x phy_bcr=%#x gdscr=%#x/%#x\n",
	    fxp_rd(fxp_gcc, FXP_BCR_PCIE_0), fxp_rd(fxp_gcc, FXP_BCR_PCIE_0_PHY),
	    fxp_rd(fxp_gcc, fxp_gdscs[0].gdscr), fxp_rd(fxp_gcc, fxp_gdscs[1].gdscr));

	for (uint32_t s = FXP_STATE_CLOCKS; s <= FXP_STATE_LINK; s++) {
		rc = fxp_stages[s - 1].up();
		printf("fuxi-pcie: cold-cycle stage %u %s rc=%d\n", s, fxp_stages[s - 1].name, rc);
		if (rc != FXP_OK) {
			fxp_result.error = rc;
			break;
		}
		fxp_result.reached = (FxpState)s;
	}

	if (fxp_result.error != FXP_OK || fxp_result.reached != FXP_STATE_LINK || !fxp_wifi_active) {
		if (fxp_result.error == FXP_OK)
			fxp_result.error = FXP_ERR_LINK;
		while (fxp_result.reached >= FXP_STATE_CLOCKS) {
			FxpState s = fxp_result.reached;
			fxp_stages[s - 1].down();
			fxp_result.reached = (FxpState)(s - 1);
		}
		fxp_stage1_undo();
		return fxp_result.error;
	}
	return FXP_OK;
}

#endif /* !FXP_HOST_TEST */

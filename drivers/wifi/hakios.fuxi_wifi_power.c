/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Fuxi (Xiaomi 13, SM8550) WCN7850 power stage 1, carried out once and undone at once (boot-arg fuxi_wifi_power=1;
 * without it nothing here runs). The plan, its sources and the undo are in hakios.fuxi_wifi_power.h; its host test is
 * scratch/wifi-power-check/power_test.c (check.sh).
 *
 * The RPMh votes go through TCS 2 of the apps RSC DRV2, the slot hakios.fuxi_touch.c uses on this phone. Touch votes in
 * hakios_fuxi_touch_init (earlier in the same thread, finished before this runs) and when it is quiesced on the way back to
 * the loader (after this has returned), so the slot is never in use by both at once.
 *
 * Guards: it runs only on the fuxi device tree, only when cmd-db gives the six addresses of the plan, and only when gpio80
 * is in the state the undo puts back (r115: ctl=0x1, level 0). A vote the TCS does not take stops the run and undoes what
 * was done. Reported: each step's result, and gpio80..83 (WLAN_EN, BT_EN, -, WLAN_SW_CTRL) before, after the 50 ms and
 * after the undo.
 */
#include <kern/clock.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <pexpert/device_tree.h>
#include <sys/systm.h>
#include <vm/memory_types.h>
#include "hakios.fuxi_rpmh.h"
#include "hakios.fuxi_wifi_power.h"

extern vm_offset_t ml_io_map_unmappable(vm_offset_t phys_addr, vm_size_t size, unsigned int flags);
extern void ml_io_unmap(vm_offset_t addr, vm_size_t size);

void hakios_fuxi_wifi_power(void);

#define FWP_CMD_DB_PHYS   0x81c60000u   /* hakios.fuxi_touch.c */
#define FWP_CMD_DB_SIZE   0x20000u
#define FWP_APPS_RSC_DRV2 0x17a20000u   /* dt: apps_rsc@17a00000 drv-2, qcom,drv-id 2 */
#define FWP_DRV_SIZE      0x10000u
#define FWP_TCS_OFFSET    0xd00u        /* dt: qcom,tcs-offset */
#define FWP_TCS           2u            /* hakios.fuxi_touch.c TOUCH_TCS */
#define FWP_PINS_PHYS     0x0f150000u   /* dt: pinctrl@f000000; gpio80 at 0x0f100000 + 0x1000 * 80 */
#define FWP_PINS_SIZE     0x4000u       /* gpio80 .. gpio83, one 16 KiB page */
#define FWP_PIN_STRIDE    0x1000u

#ifdef FWP_HOST_TEST
/* scratch/wifi-power-check: the host fixture records every access instead */
uint32_t fwp_host_rd(vm_offset_t base, uint32_t offset);
void fwp_host_wr(vm_offset_t base, uint32_t offset, uint32_t value);
#define rd fwp_host_rd
#define wr fwp_host_wr
#else
static uint32_t
rd(vm_offset_t base, uint32_t offset)
{
	return *(volatile uint32_t *)(base + offset);
}

static void
wr(vm_offset_t base, uint32_t offset, uint32_t value)
{
	*(volatile uint32_t *)(base + offset) = value;
	__asm__ volatile("dsb sy" ::: "memory");
}
#endif

static bool
wait_bits(vm_offset_t base, uint32_t offset, uint32_t mask, uint32_t value, unsigned attempts)
{
	for (unsigned i = 0; i < attempts; i++) {
		if ((rd(base, offset) & mask) == value) {
			return true;
		}
		delay_for_interval(10, NSEC_PER_USEC);
	}
	return false;
}

/* 0: taken; 1: the TCS stayed busy, nothing written; 2: written, completion not seen. As vote_rail in hakios.fuxi_touch.c. */
static int
vote(vm_offset_t drv, uint32_t address, uint32_t millivolts, bool on)
{
	QcomRscLayout layout = qcom_rsc_layout(rd(drv, 0));
	vm_offset_t tcs = drv + FWP_TCS_OFFSET;
	uint32_t status = FWP_TCS * layout.tcs_stride + layout.status;
	uint32_t addresses[3] = { address + FWP_VRM_VOLTAGE, address + FWP_VRM_MODE, address + FWP_VRM_ENABLE };
	uint32_t values[3] = { millivolts, FWP_VRM_MODE_HPM, 1 };
	unsigned count = 3;
	QcomRpmhWrite writes[24];

	if (!on) {
		addresses[0] = address + FWP_VRM_ENABLE;
		values[0] = 0;
		count = 1;
	}
	if (!wait_bits(tcs, status, 1, 1, 1000)) {
		return 1;
	}
	unsigned n = qcom_rpmh_active_request(&layout, FWP_TCS, addresses, values, count, writes, 24);
	if (!n) {
		return 1;
	}
	for (unsigned i = 0; i < n; i++) {
		wr(tcs, writes[i].offset, writes[i].value);
	}
	/* As vote_rail: a request whose completion is not seen is left alone (a TCS still in flight is not cleared). */
	if (!(wait_bits(tcs, layout.irq_status, 1u << FWP_TCS, 1u << FWP_TCS, 1000) || (rd(tcs, status) & 1u))) {
		return 2;
	}
	n = qcom_rpmh_finish(&layout, FWP_TCS, writes, 24);
	for (unsigned i = 0; i < n; i++) {
		wr(tcs, writes[i].offset, writes[i].value);
	}
	return 0;
}

static void
show_pins(vm_offset_t pins, const char *when)
{
	uint32_t c[4], io[4];
	for (unsigned i = 0; i < 4; i++) {
		c[i] = rd(pins, i * FWP_PIN_STRIDE);
		io[i] = rd(pins, i * FWP_PIN_STRIDE + 4);
	}
	printf("fuxi-wifi-power: %s gpio80 ctl=%#x io=%#x gpio81 ctl=%#x io=%#x gpio83 ctl=%#x io=%#x (sw_ctrl in=%u)\n", when,
	    c[0], io[0], c[1], io[1], c[3], io[3], io[3] & 1);
}

/* One step of the plan or of its undo: 0 done, else the vote's code (1 nothing written, 2 written but not confirmed). */
static int
run_step(vm_offset_t drv, vm_offset_t pins, const FwpStep *s, unsigned index, const char *what)
{
	int rc = 0;
	switch (s->kind) {
	case FWP_VOTE_ON:
	case FWP_VOTE_OFF:
		rc = vote(drv, s->address, s->value, s->kind == FWP_VOTE_ON);
		break;
	case FWP_GPIO_IO:
		wr(pins, (s->address - FWP_WLAN_EN_GPIO) * FWP_PIN_STRIDE + 4, s->value);
		break;
	case FWP_GPIO_CTL_WRITE:
		wr(pins, (s->address - FWP_WLAN_EN_GPIO) * FWP_PIN_STRIDE, s->value);
		break;
	case FWP_DELAY_MS:
		delay_for_interval(s->value, NSEC_PER_MSEC);
		break;
	}
	printf("fuxi-wifi-power: %s %u kind=%d address=%#x value=%#x rc=%d\n", what, index, s->kind, s->address, s->value, rc);
	return rc;
}

void
hakios_fuxi_wifi_power(void)
{
	unsigned requested = 0;
	DTEntry arm_io;
	const void *type;
	unsigned size;
	if (!PE_parse_boot_argn("fuxi_wifi_power", &requested, sizeof(requested)) || requested != 1 ||
	    SecureDTLookupEntry(NULL, "/arm-io", &arm_io) != kSuccess ||
	    SecureDTGetProperty(arm_io, "device_type", &type, &size) != kSuccess ||
	    size != sizeof("fuxi") || memcmp(type, "fuxi", size) != 0) {
		return;
	}

	/* unmappable, as hakios.adsp.c maps cmd-db: only such a mapping is given back with ml_io_unmap */
	const uint8_t *db = (const uint8_t *)ml_io_map_unmappable(FWP_CMD_DB_PHYS, FWP_CMD_DB_SIZE, VM_WIMG_WCOMB);
	if (!db) {
		printf("fuxi-wifi-power: cmd-db map failed, nothing done\n");
		return;
	}
	unsigned missing = FWP_RAIL_COUNT;
	for (unsigned i = 0; i < FWP_RAIL_COUNT; i++) {
		QcomRpmhResource r = { 0 };
		if (qcom_cmd_db_find(db, FWP_CMD_DB_SIZE, fwp_rails[i].resource, &r) || r.address != fwp_rails[i].address) {
			missing = i;
			break;
		}
	}
	ml_io_unmap((vm_offset_t)db, FWP_CMD_DB_SIZE);
	if (missing < FWP_RAIL_COUNT) {
		printf("fuxi-wifi-power: rail %s not at %#x in cmd-db, nothing done\n", fwp_rails[missing].resource,
		    fwp_rails[missing].address);
		return;
	}
	vm_offset_t drv = ml_io_map_unmappable(FWP_APPS_RSC_DRV2, FWP_DRV_SIZE, VM_WIMG_IO);
	vm_offset_t pins = ml_io_map_unmappable(FWP_PINS_PHYS, FWP_PINS_SIZE, VM_WIMG_IO);
	if (!drv || !pins) {
		printf("fuxi-wifi-power: map failed (drv=%d pins=%d), nothing done\n", drv != 0, pins != 0);
		if (drv) {
			ml_io_unmap(drv, FWP_DRV_SIZE);
		}
		if (pins) {
			ml_io_unmap(pins, FWP_PINS_SIZE);
		}
		return;
	}
	show_pins(pins, "before");
	/* the whole control word, not only its low ten bits: the undo writes FWP_WLAN_EN_BOOT_CTL back as it is, so any other
	 * bit set now would not be restored */
	uint32_t ctl = rd(pins, 0), io = rd(pins, 4);
	if (ctl != FWP_WLAN_EN_BOOT_CTL || (io & 3u) != 0) {
		printf("fuxi-wifi-power: gpio80 is not in its boot state (ctl=%#x io=%#x), nothing done\n", ctl, io);
		ml_io_unmap(drv, FWP_DRV_SIZE);
		ml_io_unmap(pins, FWP_PINS_SIZE);
		return;
	}

	FwpStep on[16], off[16];
	unsigned n = fwp_stage1_on(on, 16), done = 0;
	int rc = 0;
	while (done < n && (rc = run_step(drv, pins, &on[done], done, "on")) == 0) {
		done++;
	}
	/* a vote written but not confirmed (2) may still have reached the AOP: undo it too; a busy TCS (1) wrote nothing */
	unsigned undo_from = done < n && rc == 2 ? done + 1 : done;
	if (done == n) {
		show_pins(pins, "powered");
	} else {
		printf("fuxi-wifi-power: stopped at step %u of %u\n", done, n);
	}
	unsigned m = fwp_stage1_off(undo_from, off, 16), failed = 0;
	for (unsigned i = 0; i < m; i++) {
		failed += run_step(drv, pins, &off[i], i, "off") != 0;
	}
	show_pins(pins, "undone");
	printf("fuxi-wifi-power: stage 1 %s, %u of %u undo steps failed; ldob15 and smpg4 left on (shared)\n",
	    done == n ? "completed" : "stopped", failed, m);
	ml_io_unmap(drv, FWP_DRV_SIZE);
	ml_io_unmap(pins, FWP_PINS_SIZE);
}

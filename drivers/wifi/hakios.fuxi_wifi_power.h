/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Fuxi (Xiaomi 13, SM8550) WCN7850: the first stage of powering the radio on, as a plan of steps, and the plan that undoes
 * it. Nothing here touches hardware: the caller carries the steps out (RPMh votes the way hakios.fuxi_touch.c does, pin
 * writes, delays). Kept as data so that a host test can check the order, the values and the undo before any of it runs.
 *
 * Stage 1 (this file): the six supplies on, then WLAN_EN high, then 50 ms for the chip's PMU. PCIe 0 (its supplies, GDSCs,
 * clocks, PERST#) is the next stage and is not here.
 *
 * Sources:
 *   linux:  Linux 7.0.14 drivers/power/sequencing/pwrseq-qcom-wcn.c, pwrseq_wcn7850_of_data: supplies "vdd", "vddio",
 *           "vddio1p2", "vddaon", "vdddig", "vddrfa1p2", "vddrfa1p8" enabled first (regulator_bulk_enable), then
 *           wlan-enable-gpios set to 1, then pwup_delay_ms = 50; gpio_enable_delay_ms is 0 for the WCN7850. Off: the
 *           GPIO to 0, then the supplies off. arch/arm64/boot/dts/qcom/sm8550-qrd.dts wcn7850-pmu wires vdd s5g,
 *           vddio l15b, vddaon s2g, vdddig s4e, vddrfa1p2 s4g, vddrfa1p8 s6g (no vddio1p2), all in HPM.
 *   dt:     the phone's own device tree (/sys/firmware/fdt under its Android): qcom,cnss-qca-converged chip_cfg@1
 *           (supported-ids 0x1107, the WCN7850) gives the same six rails and the voltage of each in
 *           qcom,vdd-wlan-*-config; cnss_wlan_en_active is gpio80, function gpio, pull-up, 16 mA, output high.
 *   r115:   evidence/fuxi-r115-physical-93be85a2ecf2: at our kernel's start gpio80 reads ctl=0x1 (input, pull-down,
 *           2 mA) and level 0. The undo puts exactly that back.
 *   r116:   evidence/fuxi-r116-physical-d0e4880d8b39: the cmd-db addresses of the six rails.
 *   users:  evidence/fuxi-wifi-android/rail-consumers.txt (the phone's Android, /sys/class/regulator, read only):
 *           ldob15 also feeds the eUSB2 repeater (our USB log), two I2C devices and the audio codec; smpg4 is also
 *           the parent of UFS VCCQ (the phone's storage). A vote of the apps DRV replaces that DRV's earlier vote,
 *           which the firmware before us may have cast for those users, so the undo never votes these two off:
 *           they are left on, at a voltage inside their range (what Android itself does while Wi-Fi is on).
 *           smpg2, smpg5, smpg6 and smpe4 feed only the WCN7850 (its Wi-Fi and Bluetooth sides) and are voted off.
 */
#ifndef HAKIOS_FUXI_WIFI_POWER_H
#define HAKIOS_FUXI_WIFI_POWER_H
#include <stdbool.h>
#include <stdint.h>

enum {
	FWP_RAIL_COUNT = 6,
	FWP_VRM_VOLTAGE = 0x0,          /* linux: drivers/regulator/qcom-rpmh-regulator.c, mV */
	FWP_VRM_ENABLE = 0x4,
	FWP_VRM_MODE = 0x8,
	FWP_VRM_MODE_HPM = 7,           /* PMIC5 LDO and HFSMPS: 7 is HPM */
	FWP_WLAN_EN_GPIO = 80,
	FWP_PMU_DELAY_MS = 50,          /* linux: pwup_delay_ms */
};

/* In the order Linux enables them (pwrseq_wcn7850_vregs), with the phone's voltages (dt) and the cmd-db addresses (r116). */
static const struct {
	const char *resource, *supply;
	uint32_t millivolts, address;
	bool shared;            /* other users (see users above): never voted off */
} fwp_rails[FWP_RAIL_COUNT] = {
	{ "smpg5", "vdd",       1000, 0x44000, false },
	{ "ldob15", "vddio",    1800, 0x40a00, true },
	{ "smpg2", "vddaon",     980, 0x40400, false },
	{ "smpe4", "vdddig",     950, 0x40200, false },
	{ "smpg4", "vddrfa1p2", 1350, 0x40500, true },
	{ "smpg6", "vddrfa1p8", 1900, 0x40600, false },
};

/* The TLMM control word of gpio80: pull 1:0 (3 up, 1 down), function 5:2, drive 8:6 ((mA / 2) - 1), output enable 9. */
#define FWP_GPIO_CTL(pull, func, ma, oe) ((uint32_t)(pull) | (uint32_t)(func) << 2 | (uint32_t)((ma) / 2 - 1) << 6 | (uint32_t)(oe) << 9)
#define FWP_WLAN_EN_ACTIVE_CTL FWP_GPIO_CTL(3, 0, 16, 1)   /* dt: cnss_wlan_en_active */
#define FWP_WLAN_EN_BOOT_CTL   FWP_GPIO_CTL(1, 0, 2, 0)    /* r115: ctl=0x1 */
#define FWP_GPIO_IO_OUT        (1u << 1)

typedef enum { FWP_VOTE_ON, FWP_VOTE_OFF, FWP_GPIO_IO, FWP_GPIO_CTL_WRITE, FWP_DELAY_MS } FwpKind;

typedef struct {
	FwpKind kind;
	uint32_t address;       /* the rail's cmd-db address, or the GPIO number */
	uint32_t value;         /* mV for a vote on, the word for a GPIO write, ms for a delay */
} FwpStep;

/* Stage 1 on: returns the number of steps (0 when capacity is short). The level goes to the pin before its output is enabled,
 * so the pin never drives low on the way up. */
static inline unsigned
fwp_stage1_on(FwpStep *s, unsigned capacity)
{
	unsigned n = 0;
	if (capacity < FWP_RAIL_COUNT + 3) {
		return 0;
	}
	for (unsigned i = 0; i < FWP_RAIL_COUNT; i++) {
		s[n++] = (FwpStep){ FWP_VOTE_ON, fwp_rails[i].address, fwp_rails[i].millivolts };
	}
	s[n++] = (FwpStep){ FWP_GPIO_IO, FWP_WLAN_EN_GPIO, FWP_GPIO_IO_OUT };
	s[n++] = (FwpStep){ FWP_GPIO_CTL_WRITE, FWP_WLAN_EN_GPIO, FWP_WLAN_EN_ACTIVE_CTL };
	s[n++] = (FwpStep){ FWP_DELAY_MS, 0, FWP_PMU_DELAY_MS };
	return n;
}

/* Undo the first done steps of stage 1 on (all of them after a full run): WLAN_EN low and back to its boot state when the pin
 * was touched, then every vote that was cast on a rail of the radio alone taken back, last first. */
static inline unsigned
fwp_stage1_off(unsigned done, FwpStep *s, unsigned capacity)
{
	unsigned n = 0, votes = done < FWP_RAIL_COUNT ? done : FWP_RAIL_COUNT;
	if (capacity < FWP_RAIL_COUNT + 2) {
		return 0;
	}
	if (done > FWP_RAIL_COUNT) {
		s[n++] = (FwpStep){ FWP_GPIO_IO, FWP_WLAN_EN_GPIO, 0 };
		s[n++] = (FwpStep){ FWP_GPIO_CTL_WRITE, FWP_WLAN_EN_GPIO, FWP_WLAN_EN_BOOT_CTL };
	}
	while (votes) {
		votes--;
		if (!fwp_rails[votes].shared) {
			s[n++] = (FwpStep){ FWP_VOTE_OFF, fwp_rails[votes].address, 0 };
		}
	}
	return n;
}
#endif

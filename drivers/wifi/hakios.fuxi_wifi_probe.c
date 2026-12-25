/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Fuxi (Xiaomi 13, SM8550) Wi-Fi: a first look, reads only.
 *
 * The radio is a WCN7850 ("kiwi"). Unlike the WCN6750 of drivers/wifi/hakios.wifi.c it has no DSP in
 * the SoC: its firmware runs on the chip itself, which sits behind PCIe root complex 0 and is driven
 * by Linux's ath12k over MHI. Before anything is switched on, this file reads what that path is left
 * in when our kernel starts, so that the next step knows what it has to turn on and in what order.
 *
 * Sources (each constant below says which):
 *   dt:   the phone's own device tree, read from /sys/firmware/fdt under its Android
 *         (qcom,pcie@1c00000, cnss_pins, qcom,cnss-qca-converged, pinctrl@f000000)
 *   gcc:  Linux 7.0.14 drivers/clk/qcom/gcc-sm8550.c (sha256-checked archive, tools/mk-ath11k.sh)
 *
 * Boot-arg fuxi_wifi_probe=1 reads the global clock controller and the radio's pins: both are
 * always clocked, a read there cannot hang the bus. fuxi_wifi_probe=2 also reads two words of the
 * PCIe controller (PARF), but only when the controller's power switch is on, its configuration
 * clock is running and it is out of reset: a read of an unclocked block on this SoC ends the
 * kernel. fuxi_wifi_probe=3 also looks the radio's six power rails up in the AOP command database (cmd-db, the
 * same read-only table hakios.fuxi_touch.c reads): it gives the address each rail's RPMh request goes to, which the
 * power-on step needs. Nothing is ever written.
 */
#include <vm/memory_types.h>
#include <pexpert/pexpert.h>
#include <sys/systm.h>
#include "hakios.fuxi_rpmh.h"

extern vm_offset_t ml_io_map_unmappable(vm_offset_t phys_addr, vm_size_t size, unsigned int flags);
extern void ml_io_unmap(vm_offset_t addr, vm_size_t size);
extern vm_offset_t ml_io_map_wcomb(vm_offset_t phys_addr, vm_size_t size);

void hakios_fuxi_wifi_probe(void);

#define PAGE_16K                0x4000u

/* gcc: GCC at 0x100000 (dt: clock-controller@100000) */
#define GCC_PHYS                0x00100000u
#define GCC_VOTE_A              0x52000u        /* aggre_noc_pcie_axi BIT(12), ddrss_pcie_sf_qtb BIT(19), pcie_0_phy_rchng BIT(22) */
#define GCC_VOTE_B              0x52008u        /* pcie_0: slv_axi 0, mstr_axi 1, cfg_ahb 2, aux 3, pipe 4, slv_q2a 5; cnoc_pcie_sf_axi 6 */
#define VOTE_A_PCIE0            ((1u << 12) | (1u << 19) | (1u << 22))
#define VOTE_B_PCIE0            0x7fu
#define GCC_PCIE0_BCR           0x6b000u        /* gcc: [GCC_PCIE_0_BCR] */
#define GCC_PCIE0_GDSCR         0x6b004u        /* gcc: pcie_0_gdsc; dt: qcom,gdsc@16b004 */
#define GCC_PCIE0_SLV_Q2A_CBCR  0x6b01cu
#define GCC_PCIE0_SLV_AXI_CBCR  0x6b020u
#define GCC_PCIE0_MSTR_AXI_CBCR 0x6b02cu
#define GCC_PCIE0_CFG_AHB_CBCR  0x6b038u
#define GCC_PCIE0_AUX_CBCR      0x6b03cu
#define GCC_PCIE0_PIPE_CBCR     0x6b048u
#define GCC_PCIE0_RCHNG_CBCR    0x6b054u
#define GCC_PCIE0_PIPE_MUX      0x6b070u        /* gcc: gcc_pcie_0_pipe_clk_src .reg */
#define GCC_PCIE0_PHY_GDSCR     0x6c000u        /* gcc: pcie_0_phy_gdsc; dt: qcom,gdsc@16c000 */
#define GCC_PCIE0_LINK_DOWN_BCR 0x6c014u
#define GCC_PCIE0_PHY_BCR       0x6c01cu
#define GCC_PCIE0_NOCSR_PHY_BCR 0x6c020u
#define GCC_CNOC_PCIE_SF_CBCR   0x10030u
#define GCC_AGGRE_NOC_PCIE_CBCR 0x1003cu
#define GCC_DDRSS_PCIE_SF_CBCR  0x1004cu
#define CBCR_CLK_OFF            (1u << 31)
#define GDSC_PWR_ON             (1u << 31)
#define BCR_BLK_ARES            (1u << 0)

/* dt: pinctrl@f000000, GPIO n's control at 0x0f100000 + 0x1000 * n, its level at +4 */
#define TLMM_GPIO_PHYS          0x0f100000u
#define TLMM_STRIDE             0x1000u

/* dt: qcom,pcie@1c00000 reg-names "parf"; PARF_LTSSM is the first of qcom,parf-debug-reg */
#define PARF_PHYS               0x01c00000u
#define PARF_LTSSM              0x1b0u
#define PARF_PHY_CTRL           0x40u

/* hakios.fuxi_touch.c: the command database, reserved memory; normal non-cacheable mapping, as there */
#define CMD_DB_PHYS             0x81c60000u
#define CMD_DB_SIZE             0x20000u

/* dt: qcom,cnss-qca-converged chip_cfg@1 (WCN7850, supported-ids 0x1107) vdd-wlan-*-supply -> rpmh-regulator-*,
 * with the microvolts of its qcom,vdd-wlan-*-config; and qcom,pmu_vreg_map for what each feeds in the chip */
static const struct {
	const char *resource, *supply;
	unsigned microvolts;
} rails[] = {
	{ "smpg2", "aon (VDD_PMU_AON)",        980000 },
	{ "smpe4", "dig",                      950000 },
	{ "smpg5", "wlan (VDD095_PMU)",       1000000 },
	{ "smpg4", "rfa2 (VDD13_PMU_*)",      1350000 },
	{ "smpg6", "rfa1 (VDD19_PMU_*)",      1900000 },
	{ "ldob15", "io",                     1800000 },
};

static const struct {
	unsigned gpio;
	const char *what;
} pins[] = {
	{ 80, "wlan_en" },              /* dt: cnss_wlan_en_active, wlan-en-gpio */
	{ 81, "bt_en" },                /* dt: qcom,bt-en-gpio */
	{ 83, "wlan_sw_ctrl" },         /* dt: qcom,wlan-sw-ctrl-gpio */
	{ 94, "pcie0_perst" },          /* dt: perst-gpio, pcie0_perst_default */
	{ 95, "pcie0_clkreq" },         /* dt: pcie0_clkreq_default, function pcie0_clk_req_n */
	{ 96, "pcie0_wake" },           /* dt: wake-gpio, pcie0_wake_default */
};

static bool
read_words(vm_offset_t phys, const uint32_t *offsets, uint32_t *out, unsigned count)
{
	vm_offset_t page = phys & ~(vm_offset_t)(PAGE_16K - 1);
	vm_offset_t end = phys;
	for (unsigned i = 0; i < count; i++) {
		if (phys + offsets[i] + 4 > end) {
			end = phys + offsets[i] + 4;
		}
	}
	vm_size_t size = ((end - page) + PAGE_16K - 1) & ~(vm_size_t)(PAGE_16K - 1);
	vm_offset_t va = ml_io_map_unmappable(page, size, VM_WIMG_IO);
	if (!va) {
		return false;
	}
	for (unsigned i = 0; i < count; i++) {
		out[i] = *(volatile uint32_t *)(va + (phys - page) + offsets[i]);
	}
	ml_io_unmap(va, size);
	return true;
}

static const char *
on_off(uint32_t cbcr)
{
	return cbcr == UINT32_MAX ? "?" : (cbcr & CBCR_CLK_OFF) ? "off" : "on";
}

void
hakios_fuxi_wifi_probe(void)
{
	unsigned level = 0;
	if (!PE_parse_boot_argn("fuxi_wifi_probe", &level, sizeof(level)) || level < 1 || level > 3) {
		return;
	}

	static const uint32_t vote_off[] = { GCC_VOTE_A, GCC_VOTE_B };
	static const uint32_t noc_off[] = { GCC_CNOC_PCIE_SF_CBCR, GCC_AGGRE_NOC_PCIE_CBCR, GCC_DDRSS_PCIE_SF_CBCR };
	static const uint32_t core_off[] = {
		GCC_PCIE0_BCR, GCC_PCIE0_GDSCR, GCC_PCIE0_SLV_Q2A_CBCR, GCC_PCIE0_SLV_AXI_CBCR, GCC_PCIE0_MSTR_AXI_CBCR,
		GCC_PCIE0_CFG_AHB_CBCR, GCC_PCIE0_AUX_CBCR, GCC_PCIE0_PIPE_CBCR, GCC_PCIE0_RCHNG_CBCR, GCC_PCIE0_PIPE_MUX,
	};
	static const uint32_t phy_off[] = { 0x0, GCC_PCIE0_LINK_DOWN_BCR - GCC_PCIE0_PHY_GDSCR,
		GCC_PCIE0_PHY_BCR - GCC_PCIE0_PHY_GDSCR, GCC_PCIE0_NOCSR_PHY_BCR - GCC_PCIE0_PHY_GDSCR };
	uint32_t vote[2], noc[3], core[10], phy[4];

	printf("fuxi-wifi: reading GCC (PCIe 0 clocks, power switches, resets); nothing is written\n");
	if (!read_words(GCC_PHYS, vote_off, vote, 2) || !read_words(GCC_PHYS, noc_off, noc, 3) ||
	    !read_words(GCC_PHYS, core_off, core, 10) || !read_words(GCC_PHYS + GCC_PCIE0_PHY_GDSCR, phy_off, phy, 4)) {
		printf("fuxi-wifi: GCC map failed\n");
		return;
	}
	printf("fuxi-wifi: GCC votes a=%#x (pcie0 %#x) b=%#x (pcie0 %#x)\n",
	    vote[0], vote[0] & VOTE_A_PCIE0, vote[1], vote[1] & VOTE_B_PCIE0);
	printf("fuxi-wifi: GDSC core=%#x (%s) phy=%#x (%s)\n", core[1], (core[1] & GDSC_PWR_ON) ? "on" : "off",
	    phy[0], (phy[0] & GDSC_PWR_ON) ? "on" : "off");
	printf("fuxi-wifi: BCR core=%#x link_down=%#x phy=%#x nocsr_phy=%#x\n", core[0], phy[1], phy[2], phy[3]);
	printf("fuxi-wifi: clocks cfg_ahb=%s aux=%s mstr=%s slv=%s q2a=%s pipe=%s rchng=%s mux=%#x\n",
	    on_off(core[5]), on_off(core[6]), on_off(core[4]), on_off(core[3]), on_off(core[2]), on_off(core[7]),
	    on_off(core[8]), core[9]);
	printf("fuxi-wifi: noc cnoc_sf=%s aggre=%s ddrss_sf=%s\n", on_off(noc[0]), on_off(noc[1]), on_off(noc[2]));

	for (unsigned i = 0; i < sizeof(pins) / sizeof(pins[0]); i++) {
		static const uint32_t pin_off[] = { 0x0, 0x4 };
		uint32_t w[2];
		if (!read_words(TLMM_GPIO_PHYS + pins[i].gpio * TLMM_STRIDE, pin_off, w, 2)) {
			printf("fuxi-wifi: gpio%u map failed\n", pins[i].gpio);
			continue;
		}
		/* ctl: pull 1:0, function 5:2, drive 8:6, output enable 9; io: in 0, out 1 */
		printf("fuxi-wifi: gpio%u %s ctl=%#x func=%u pull=%u drive=%umA oe=%u in=%u out=%u\n", pins[i].gpio,
		    pins[i].what, w[0], (w[0] >> 2) & 0xf, w[0] & 3, 2 * (((w[0] >> 6) & 7) + 1), (w[0] >> 9) & 1,
		    w[1] & 1, (w[1] >> 1) & 1);
	}

	if (level >= 3) {
		const uint8_t *db = (const uint8_t *)ml_io_map_wcomb(CMD_DB_PHYS, CMD_DB_SIZE);
		for (unsigned i = 0; db && i < sizeof(rails) / sizeof(rails[0]); i++) {
			QcomRpmhResource r = { 0 };
			int rc = qcom_cmd_db_find(db, CMD_DB_SIZE, rails[i].resource, &r);
			printf("fuxi-wifi: rail %s %s %u uV: cmd-db rc=%d address=%#x\n", rails[i].resource, rails[i].supply,
			    rails[i].microvolts, rc, rc ? 0u : r.address);
		}
		if (!db) {
			printf("fuxi-wifi: cmd-db map failed\n");
		}
	}
	if (level < 2) {
		return;
	}
	bool powered = (core[1] & GDSC_PWR_ON) && core[1] != UINT32_MAX;
	bool clocked = core[5] != UINT32_MAX && !(core[5] & CBCR_CLK_OFF);
	bool released = core[0] != UINT32_MAX && !(core[0] & BCR_BLK_ARES);
	if (!powered || !clocked || !released) {
		printf("fuxi-wifi: PARF not read (power=%d cfg_ahb=%d out_of_reset=%d)\n", powered, clocked, released);
		return;
	}
	static const uint32_t parf_off[] = { PARF_PHY_CTRL, PARF_LTSSM };
	uint32_t parf[2];
	if (!read_words(PARF_PHYS, parf_off, parf, 2)) {
		printf("fuxi-wifi: PARF map failed\n");
		return;
	}
	printf("fuxi-wifi: PARF phy_ctrl=%#x ltssm=%#x (state %#x)\n", parf[0], parf[1], parf[1] & 0x3f);
}

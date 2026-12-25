/*
 * hakios.fuxi_pcie.h - PCIe 0 root complex bring-up for fuxi (SM8550), the
 * link the WCN7850 sits on. Gated on boot-arg fuxi_pcie=N (0 or absent: the
 * driver does nothing). N selects the highest stage to run (see FACTS.md
 * "STAGE PLAN"); every failure tears down what was done, in reverse order.
 * Shared rails (the ones fuxi_wifi_power marks shared) are never released.
 */
#ifndef HAKIOS_FUXI_PCIE_H
#define HAKIOS_FUXI_PCIE_H

#include <stdint.h>
#include <stdbool.h>

/* How far bring-up got. Teardown walks back from the reached state. */
typedef enum {
	FXP_STATE_OFF = 0,
	FXP_STATE_RAILS,        /* 1: wifi rails + PHY rails voted */
	FXP_STATE_WLAN_EN,      /* 2: WLAN_EN high, sw_ctrl seen */
	FXP_STATE_GDSC,         /* 3: PCIe 0 core + PHY GDSC on */
	FXP_STATE_CLOCKS,       /* 4: clkref + branch clocks on */
	FXP_STATE_PHY,          /* 5: resets cycled, PHY table loaded, PHY ready */
	FXP_STATE_LINK,         /* 6: PARF/DBI configured, PERST released, link up */
	FXP_STATE_COUNT
} FxpState;

/* Error codes: 0 is success, all failures negative. */
enum {
	FXP_OK = 0,
	FXP_ERR_DISABLED = -1,  /* boot-arg absent or 0 */
	FXP_ERR_MAP = -2,       /* ml_io_map failed */
	FXP_ERR_CMDDB = -3,     /* rail not found in cmd-db */
	FXP_ERR_RAIL = -4,      /* rail vote failed */
	FXP_ERR_WLAN_EN = -5,   /* sw_ctrl never rose */
	FXP_ERR_GDSC = -6,      /* GDSC did not report on */
	FXP_ERR_CLOCK = -7,     /* branch clock stayed halted */
	FXP_ERR_PHY = -8,       /* PHY status never cleared */
	FXP_ERR_LINK = -9,      /* LTSSM never reached link up */
	FXP_ERR_ARG = -10,      /* bad stage number */
};

typedef struct {
	FxpState reached;       /* last state completed */
	int error;              /* FXP_OK or the first failure */
	uint32_t lnksta;        /* LNKSTA at link up (stage 6) */
	uint32_t vendor_device; /* endpoint config word 0 (stage 6) */
} FxpResult;

/* Entry point: reads boot-arg fuxi_pcie and runs up to that stage.
 * Returns FXP_ERR_DISABLED (and touches nothing) when it is 0 or absent. */
int hakios_fuxi_pcie(void);

/* Last run's outcome (valid after hakios_fuxi_pcie returns). */
const FxpResult *hakios_fuxi_pcie_result(void);

/* Runtime hooks used by hakios.fuxi_wifi.c when fuxi_pcie=8 brings the link up. */
bool hakios_fuxi_pcie_wifi_ready(void);
uint32_t hakios_fuxi_pcie_bar0_len(void);
volatile void *hakios_fuxi_pcie_bar0_map(void);
int hakios_fuxi_pcie_cfg_read(unsigned offset, unsigned size, unsigned *value);
int hakios_fuxi_pcie_cfg_write(unsigned offset, unsigned size, unsigned value);
int hakios_fuxi_pcie_enable(int bus_master);
void hakios_fuxi_pcie_disable(void);
int hakios_fuxi_pcie_msi_setup(bool on, uint32_t vectors, uint32_t msi_iova, uint32_t *out_granted);
uint32_t hakios_fuxi_pcie_imsi_poll_ack(uint32_t mask_shadow);
void hakios_fuxi_pcie_imsi_set_mask(uint32_t mask);
bool hakios_fuxi_pcie_smmu_map_wifi(uint64_t phys_base, uint64_t size, uint64_t *out_iova, uint64_t *out_msi_iova);
void hakios_fuxi_pcie_wifi_stop(bool quiesce);
int hakios_fuxi_pcie_wifi_cold_cycle(unsigned off_ms);

#endif /* HAKIOS_FUXI_PCIE_H */

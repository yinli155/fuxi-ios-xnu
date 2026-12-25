/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Clean-room MHI host API header for the WCN7850 ath12k build on HakiOS.
 * Shadows FreeBSD LinuxKPI's stubbed <linux/mhi.h> (which provides inline no-op
 * stubs for mhi_prepare_for_power_up / mhi_sync_power_up / mhi_power_down).
 * Preserves the exact public struct layouts while declaring real extern
 * implementations provided by wifi/lx/src/lx_mhi.c.
 */
#ifndef _LX_LINUX_MHI_H
#define _LX_LINUX_MHI_H

#include <linux/types.h>

#define MHI_DB_BRST_DISABLE	0
#define MHI_ER_CTRL		0

enum mhi_callback {
	MHI_CB_IDLE,
	MHI_CB_PENDING_DATA,
	MHI_CB_LPM_ENTER,
	MHI_CB_LPM_EXIT,
	MHI_CB_EE_RDDM,
	MHI_CB_EE_MISSION_MODE,
	MHI_CB_SYS_ERROR,
	MHI_CB_FATAL_ERROR,
	MHI_CB_BW_REQ,
};

struct mhi_channel_config {
	const char		*name;
	int	auto_queue, dir, doorbell, doorbell_mode_switch, ee_mask, event_ring, lpm_notify, num, num_elements, offload_channel, pollcfg;
};

struct mhi_event_config {
	int	client_managed, data_type, hardware_event, irq, irq_moderation_ms, mode, num_elements, offload_channel, priority;
};

struct mhi_device {
	void	*priv;
};

struct mhi_controller_config {
	const struct mhi_channel_config	*ch_cfg;
	struct mhi_event_config		*event_cfg;

	int	buf_len, max_channels, num_channels, num_events, use_bounce_buf;

	uint32_t			timeout_ms;
};

struct mhi_controller {
	struct device			*cntrl_dev;
	struct mhi_device		*mhi_dev;
	void				*regs;
	int				*irq;
	const char			*fw_image;
	const u8			*fw_data;
	size_t				fw_sz;

	bool				fbc_download;
	size_t				rddm_size;
	size_t				sbl_size;
	size_t				seg_len;
	size_t				reg_len;
	int				nr_irqs;
	unsigned long			irq_flags;
	uint32_t			timeout_ms;

	dma_addr_t			iova_start;
	dma_addr_t			iova_stop;

	int				(*runtime_get)(struct mhi_controller *);
	void				(*runtime_put)(struct mhi_controller *);
	void				(*status_cb)(struct mhi_controller *, enum mhi_callback);
	int				(*read_reg)(struct mhi_controller *, void __iomem *, uint32_t *);
	void				(*write_reg)(struct mhi_controller *, void __iomem *, uint32_t);
};

struct mhi_controller *linuxkpi_mhi_alloc_controller(void);
void linuxkpi_mhi_free_controller(struct mhi_controller *mhi_ctrl);
int linuxkpi_mhi_register_controller(struct mhi_controller *mhi_ctrl,
    const struct mhi_controller_config *cfg);
void linuxkpi_mhi_unregister_controller(struct mhi_controller *mhi_ctrl);

static inline struct mhi_controller *
mhi_alloc_controller(void)
{
	return (linuxkpi_mhi_alloc_controller());
}

static inline void
mhi_free_controller(struct mhi_controller *mhi_ctrl)
{
	linuxkpi_mhi_free_controller(mhi_ctrl);
}

static inline int
mhi_register_controller(struct mhi_controller *mhi_ctrl,
    const struct mhi_controller_config *cfg)
{
	return (linuxkpi_mhi_register_controller(mhi_ctrl, cfg));
}

static inline void
mhi_unregister_controller(struct mhi_controller *mhi_ctrl)
{
	linuxkpi_mhi_unregister_controller(mhi_ctrl);
}

int mhi_device_get_sync(struct mhi_device *mhi_dev);
void mhi_device_put(struct mhi_device *mhi_dev);

int mhi_prepare_for_power_up(struct mhi_controller *mhi_ctrl);
int mhi_sync_power_up(struct mhi_controller *mhi_ctrl);
int mhi_async_power_up(struct mhi_controller *mhi_ctrl);
void mhi_power_down(struct mhi_controller *mhi_ctrl, bool graceful);
void mhi_power_down_keep_dev(struct mhi_controller *mhi_ctrl, bool graceful);
void mhi_unprepare_after_power_down(struct mhi_controller *mhi_ctrl);

int mhi_pm_suspend(struct mhi_controller *mhi_ctrl);
int mhi_pm_resume(struct mhi_controller *mhi_ctrl);
int mhi_pm_resume_force(struct mhi_controller *mhi_ctrl);

int mhi_force_rddm_mode(struct mhi_controller *mhi_ctrl);
int mhi_download_rddm_image(struct mhi_controller *mhi_ctrl, bool in_panic);

#endif	/* _LX_LINUX_MHI_H */

/*
 * ahb.h (the radios inside an IPQ SoC, started by a remote processor) is included by core.c even
 * for PCI. The WCN7850 has no remote processor of the SoC's: its firmware is loaded over MHI.
 */
#ifndef _LX12_LINUX_REMOTEPROC_QCOM_RPROC_H
#define _LX12_LINUX_REMOTEPROC_QCOM_RPROC_H

#include <linux/remoteproc.h>

enum qcom_ssr_notify_type {
	QCOM_SSR_BEFORE_POWERUP,
	QCOM_SSR_AFTER_POWERUP,
	QCOM_SSR_BEFORE_SHUTDOWN,
	QCOM_SSR_AFTER_SHUTDOWN,
};

#endif

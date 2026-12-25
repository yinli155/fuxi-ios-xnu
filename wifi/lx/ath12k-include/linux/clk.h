/*
 * Only ahb.c (the radios inside an IPQ SoC) takes a clock; the WCN7850 is on PCIe and its clocks
 * are the PCIe driver's (drivers/wifi/hakios.fuxi_pcie.c). Declared so that headers compile.
 */
#ifndef _LX12_LINUX_CLK_H
#define _LX12_LINUX_CLK_H

struct clk;

#endif

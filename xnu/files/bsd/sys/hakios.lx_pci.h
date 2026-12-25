/*
 * The PCIe radio as the Wi-Fi driver's object sees it (tools/mk-ath12k.sh: ath12k's pci.c on
 * FreeBSD's LinuxKPI headers and wifi/lx). The kernel side is drivers/wifi/hakios.fuxi_pcie.c,
 * which brings the link up and owns the root port; the driver side builds LinuxKPI's pci_*,
 * pcie_capability_*, request_irq and dma_set_mask on these calls. Only what ath12k pci.c asks
 * for is here. As with hakios.lx.h, nothing but C's own types crosses.
 *
 * One radio, one function (bus 1, device 0, function 0 behind the one root port). Every call
 * but lx_pci_attach() takes the handle lx_pci_attach() gave. Errors are errnos; 0 is success.
 * Threads: as in hakios.lx.h. The interrupt handler is the exception, see below.
 */
#ifndef _SYS_HAKIOS_LX_PCI_H_
#define _SYS_HAKIOS_LX_PCI_H_

/* ---- finding it ---- */
/*
 * The link up and the radio's function found: its handle, vendor and device id (to match
 * pci_device_id tables), and its domain (pci_domain_nr). NULL when there is no link; the
 * link is then left down and nothing is held.
 */
void	*lx_pci_attach(unsigned short *vendor, unsigned short *device, int *domain);
void	 lx_pci_detach(void *pci);				/* link down; the handle is gone */

/* ---- configuration space (the function's own; 4 KB) ---- */
/* size 1, 2 or 4, offset aligned to it; reads of a dead link give all ones and EIO */
int	 lx_pci_config_read(void *pci, unsigned offset, unsigned size, unsigned *value);
int	 lx_pci_config_write(void *pci, unsigned offset, unsigned size, unsigned value);

/*
 * Memory and bus mastering on (pci_enable_device, pci_set_master) or off
 * (pci_disable_device). Off also leaves the interrupts masked.
 */
int	 lx_pci_enable(void *pci, int bus_master);
void	 lx_pci_disable(void *pci);

/* ---- registers ---- */
/*
 * BAR0, assigned by the kernel side before attach returns: its length (pci_resource_len),
 * and mapped uncached for ioread32/iowrite32 (pci_iomap). Mapped once and kept until detach;
 * pci_iounmap does nothing. Other BARs: length 0, NULL.
 */
unsigned long	 lx_pci_bar_length(void *pci, int bar);
volatile void	*lx_pci_bar_map(void *pci, int bar);

/* ---- interrupts ---- */
/*
 * How many vectors the radio is given, at most wanted (pci_alloc_irq_vectors): MSI with one
 * or with a power of two up to 32, else 1 legacy (INTx). The kernel side decides from what
 * the root port can route; *msi says which. The driver asks for 32 and falls back to 1 itself.
 * Returns the count, or a negative errno.
 */
int	 lx_pci_vectors(void *pci, int wanted, int *msi);
void	 lx_pci_vectors_free(void *pci);
/*
 * The handler for vector n (0 .. count-1). It runs on a kernel thread made for that
 * vector, not in the interrupt itself, so it may take lx_os_lock() but must not sleep.
 * Installed masked when masked is 1 (IRQ_NOAUTOEN). NULL removes it, waiting for a run
 * in progress (free_irq).
 */
int	 lx_pci_handler(void *pci, int n, void (*handler)(void *argument), void *argument,
	    int masked);
/* mask (does not wait: disable_irq_nosync) and unmask (enable_irq); nested as in Linux */
void	 lx_pci_mask(void *pci, int n);
void	 lx_pci_unmask(void *pci, int n);

/* ---- memory the radio reads and writes ---- */
/*
 * The widest address the radio can use (dma_set_mask, dma_set_coherent_mask: ath12k asks
 * for 32 bits). The kernel side says how many bits it gives, at most those asked; memory
 * from lx_os_radio_memory() is then within that limit and within the SMMU's window for
 * the radio.
 */
int	 lx_pci_dma_bits(void *pci, int asked, int *given);

/* ---- reset and power ---- */
/*
 * The radio's power and the link (around firmware restart and suspend): off is PERST
 * asserted and link down, then WLAN_EN low; on is the reverse, and returns once the link is
 * up again, or ETIMEDOUT. Configuration space and BAR0 contents are lost; the handle,
 * mapping and handlers stay.
 */
int	 lx_pci_power(void *pci, int on);

#endif /* _SYS_HAKIOS_LX_PCI_H_ */

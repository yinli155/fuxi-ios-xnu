/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * LinuxKPI PCIe, MSI/IRQ and DMA bridge for WCN7850 (ath12k) on FreeBSD/XNU.
 * Implements the FreeBSD LinuxKPI PCI/MSI/kobj/dma symbols declared by
 * pci.h, interrupt.h, dma-mapping.h and pci_if.h on top of <sys/hakios.lx_pci.h>.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/bus.h>
#include <sys/kobj.h>

#include <linux/device.h>
#include <linux/dma-mapping.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/pci.h>
#include <linux/slab.h>

#include <lx_os.h>
#include "lx.h"
#include LX_HAKIOS_LX_PCI_H

#define LX_PCI_IRQ_BASE		1
#define LX_PCI_MAX_VECTORS	32
#define LX_PCI_MAX_SHARES	8

/* Minimal FreeBSD kobj / _device matching sys/types.h (device_t = struct _device *) & sys/kobj.h. */
struct _device {
	KOBJ_FIELDS;
	struct _device	*parent;
	void		*softc;
};

struct lx_irq_slot {
	bool		in_use;
	irq_handler_t	handler;
	irq_handler_t	thread_handler;
	void		*arg;
	char		name[32];
};

static struct {
	bool			attached;
	volatile int		probing;
	bool			probed;
	void			*handle;
	struct pci_dev		*pdev;
	struct pci_driver	*pdrv;
	struct pci_bus		bus;
	struct _device		bsd_bus;
	struct _device		bsd_dev;
	struct kobj_ops		bus_kops;
	struct msi_desc		msi_descs[LX_PCI_MAX_VECTORS];
	struct msi_desc		*msi_desc_ptrs[LX_PCI_MAX_VECTORS];
	int			nvec;
	int			msi_mode;
	int			bar0_requested;
	volatile void		*bar0_va;
	unsigned long		bar0_len;
	int			irq_mask_depth[LX_PCI_MAX_VECTORS];
	struct lx_irq_slot	irq_slots[LX_PCI_MAX_VECTORS][LX_PCI_MAX_SHARES];
} lx_pci;

static void *lx_pci_dma_priv_marker = &lx_pci;

/* ---- PCI config & capability helpers -------------------------------------------------------- */

static u32
lx_pci_read_cfg(device_t bus, device_t dev, int reg, int width)
{
	unsigned val = 0xffffffffu;

	(void)bus;
	(void)dev;
	if (!lx_pci.attached || reg < 0)
		return (0xffffffffu);
	if (lx_pci_config_read(lx_pci.handle, (unsigned)reg, (unsigned)width, &val) != 0)
		return (0xffffffffu);
	return (val);
}

static void
lx_pci_write_cfg(device_t bus, device_t dev, int reg, u32 val, int width)
{
	(void)bus;
	(void)dev;
	if (!lx_pci.attached || reg < 0)
		return;
	(void)lx_pci_config_write(lx_pci.handle, (unsigned)reg, (unsigned)width, val);
}

static int
lx_pci_find_cap(device_t bus, device_t dev, int capability, int *capreg)
{
	unsigned pos = 0;
	unsigned status = 0;

	(void)bus;
	(void)dev;
	if (!lx_pci.attached || capreg == NULL)
		return (ENOENT);
	if (lx_pci_config_read(lx_pci.handle, 0x06u, 2, &status) != 0 || !(status & 0x10u))
		return (ENOENT);
	if (lx_pci_config_read(lx_pci.handle, 0x34u, 1, &pos) != 0)
		return (ENOENT);
	pos &= 0xfcu;
	for (unsigned steps = 0; steps < 48u && pos >= 0x40u; steps++) {
		unsigned id = 0, next = 0;
		if (lx_pci_config_read(lx_pci.handle, pos, 1, &id) != 0)
			break;
		if ((int)id == capability) {
			*capreg = (int)pos;
			return (0);
		}
		if (lx_pci_config_read(lx_pci.handle, pos + 1u, 1, &next) != 0)
			break;
		pos = next & 0xfcu;
	}
	return (ENOENT);
}

static int
lx_pci_enable_io(device_t bus, device_t dev, int space)
{
	(void)bus;
	(void)dev;
	(void)space;
	if (!lx_pci.attached)
		return (ENODEV);
	return (lx_pci_enable(lx_pci.handle, 1));
}

static int
lx_pci_enable_busmaster(device_t bus, device_t dev)
{
	(void)bus;
	(void)dev;
	if (!lx_pci.attached)
		return (ENODEV);
	return (lx_pci_enable(lx_pci.handle, 1));
}

static int
lx_pci_disable_busmaster(device_t bus, device_t dev)
{
	(void)bus;
	(void)dev;
	if (!lx_pci.attached)
		return (0);
	lx_pci_disable(lx_pci.handle);
	return (0);
}

static int lx_pci_release_msi_op(device_t bus, device_t dev);

struct kobjop_desc pci_read_config_desc = { .id = 1 };
struct kobjop_desc pci_write_config_desc = { .id = 2 };
struct kobjop_desc pci_find_cap_desc = { .id = 3 };
struct kobjop_desc pci_enable_io_desc = { .id = 4 };
struct kobjop_desc pci_enable_busmaster_desc = { .id = 5 };
struct kobjop_desc pci_disable_busmaster_desc = { .id = 6 };
struct kobjop_desc pci_release_msi_desc = { .id = 7 };

static struct kobj_method lx_pci_methods[] = {
	{ &pci_read_config_desc, (kobjop_t)lx_pci_read_cfg },
	{ &pci_write_config_desc, (kobjop_t)lx_pci_write_cfg },
	{ &pci_find_cap_desc, (kobjop_t)lx_pci_find_cap },
	{ &pci_enable_io_desc, (kobjop_t)lx_pci_enable_io },
	{ &pci_enable_busmaster_desc, (kobjop_t)lx_pci_enable_busmaster },
	{ &pci_disable_busmaster_desc, (kobjop_t)lx_pci_disable_busmaster },
	{ &pci_release_msi_desc, (kobjop_t)lx_pci_release_msi_op },
};

static int
lx_pci_fallback_fn(void)
{
	return (ENXIO);
}

static struct kobj_method lx_pci_fallback_method = { NULL, (kobjop_t)lx_pci_fallback_fn };

kobj_method_t *
kobj_lookup_method(kobj_class_t cls, kobj_method_t **cep, kobjop_desc_t desc)
{
	(void)cls;
	for (unsigned i = 0; i < nitems(lx_pci_methods); i++) {
		if (lx_pci_methods[i].desc == desc) {
			if (cep != NULL)
				*cep = &lx_pci_methods[i];
			return (&lx_pci_methods[i]);
		}
	}
	lx_tell("lx-pci: unknown kobj method id=%u\n", desc ? desc->id : 0u);
	return (&lx_pci_fallback_method);
}

device_t
device_get_parent(device_t dev)
{
	return (dev ? dev->parent : NULL);
}

int
device_printf(device_t dev, const char *fmt, ...)
{
	char line[360];
	va_list ap;

	(void)dev;
	if (fmt != NULL && (strcmp(fmt, "%pV") == 0 || strcmp(fmt, "ath12k: %pV") == 0)) {
		const struct va_format *vaf;
		va_start(ap, fmt);
		vaf = va_arg(ap, const struct va_format *);
		va_end(ap);
		if (vaf != NULL && vaf->fmt != NULL) {
			va_list aq;
			char msg[336];
			size_t len;
			va_copy(aq, *vaf->va);
			vsnprintf(msg, sizeof(msg), vaf->fmt, aq);
			va_end(aq);
			snprintf(line, sizeof(line), "ath12k: %s", msg);
			len = strlen(line);
			if (len > 0 && line[len - 1] != '\n' && len + 1 < sizeof(line)) {
				line[len] = '\n';
				line[len + 1] = '\0';
			}
			lx_os_print(line);
		}
		return (0);
	}
	va_start(ap, fmt);
	vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	lx_os_print(line);
	return (0);
}

/* ---- BAR / Resources ------------------------------------------------------------------------ */

unsigned long
pci_resource_start(struct pci_dev *pdev, int bar)
{
	(void)pdev;
	return (bar == 0 && lx_pci.attached ? 0x60400000ul : 0ul);
}

unsigned long
pci_resource_len(struct pci_dev *pdev, int bar)
{
	(void)pdev;
	if (!lx_pci.attached)
		return (0);
	return (lx_pci_bar_length(lx_pci.handle, bar));
}

int
linuxkpi_pci_request_region(struct pci_dev *pdev, int bar, const char *name)
{
	(void)pdev;
	(void)name;
	if (!lx_pci.attached || bar != 0)
		return (-ENODEV);
	if (lx_pci.bar0_requested)
		return (-EBUSY);
	lx_pci.bar0_len = lx_pci_bar_length(lx_pci.handle, 0);
	if (lx_pci.bar0_len == 0)
		return (-ENOMEM);
	lx_pci.bar0_requested = 1;
	return (0);
}

void
linuxkpi_pci_release_region(struct pci_dev *pdev, int bar)
{
	(void)pdev;
	if (bar == 0)
		lx_pci.bar0_requested = 0;
}

void *
linuxkpi_pci_iomap(struct pci_dev *pdev, int bar, unsigned long maxlen)
{
	(void)pdev;
	(void)maxlen;
	if (!lx_pci.attached || bar != 0)
		return (NULL);
	if (lx_pci.bar0_va == NULL)
		lx_pci.bar0_va = lx_pci_bar_map(lx_pci.handle, 0);
	return (__DECONST(void *, lx_pci.bar0_va));
}

void
linuxkpi_pci_iounmap(struct pci_dev *pdev, void *res)
{
	(void)pdev;
	(void)res;
	/* Kept mapped until detach, per sys/hakios.lx_pci.h. */
}

/* ---- DMA masks ------------------------------------------------------------------------------ */

int
linux_dma_tag_init(struct device *dev, u64 mask)
{
	int given = 0;

	if (!lx_pci.attached)
		return (-ENODEV);
	(void)lx_pci_dma_bits(lx_pci.handle, mask >= DMA_BIT_MASK(36) ? 36 : 32, &given);
	if (dev != NULL)
		dev->dma_priv = lx_pci_dma_priv_marker;
	return (0);
}

int
linux_dma_tag_init_coherent(struct device *dev, u64 mask)
{
	return (linux_dma_tag_init(dev, mask));
}

/* ---- MSI / IRQ dispatch --------------------------------------------------------------------- */

static void
lx_pci_vector_dispatch(void *arg)
{
	int vec = (int)(uintptr_t)arg;
	struct lx_irq_slot copy[LX_PCI_MAX_SHARES];

	if (vec < 0 || vec >= LX_PCI_MAX_VECTORS)
		return;
	lx_os_lock();
	if (lx_pci.irq_mask_depth[vec] > 0) {
		lx_os_unlock();
		return;
	}
	memcpy(copy, lx_pci.irq_slots[vec], sizeof(copy));
	lx_os_unlock();

	for (unsigned i = 0; i < LX_PCI_MAX_SHARES; i++) {
		if (!copy[i].in_use)
			continue;
		if (copy[i].handler != NULL) {
			irqreturn_t rc = copy[i].handler(LX_PCI_IRQ_BASE + vec, copy[i].arg);
			if (rc == IRQ_WAKE_THREAD && copy[i].thread_handler != NULL)
				(void)copy[i].thread_handler(LX_PCI_IRQ_BASE + vec, copy[i].arg);
		} else if (copy[i].thread_handler != NULL) {
			(void)copy[i].thread_handler(LX_PCI_IRQ_BASE + vec, copy[i].arg);
		}
	}
}

int
pci_alloc_irq_vectors(struct pci_dev *pdev, int minv, int maxv, unsigned int flags)
{
	int msi = 0;
	int got;

	(void)flags;
	if (!lx_pci.attached || pdev == NULL || maxv < 1)
		return (-EINVAL);
	got = lx_pci_vectors(lx_pci.handle, maxv, &msi);
	if (got < 0)
		return (got);
	if (got < minv) {
		lx_pci_vectors_free(lx_pci.handle);
		return (-ENOSPC);
	}
	if (got > LX_PCI_MAX_VECTORS)
		got = LX_PCI_MAX_VECTORS;

	unsigned cap_val = 0;
	bool is_64 = false;
	if (pdev->msi_cap != 0 &&
	    lx_pci_config_read(lx_pci.handle, pdev->msi_cap + 2u, 2, &cap_val) == 0) {
		is_64 = (cap_val & 0x0080u) != 0;
	}

	lx_pci.nvec = got;
	lx_pci.msi_mode = msi;
	for (int i = 0; i < got; i++) {
		lx_pci.msi_descs[i].msg.data = 0;
		lx_pci.msi_descs[i].pci.msi_attrib.is_64 = is_64;
		lx_pci.msi_desc_ptrs[i] = &lx_pci.msi_descs[i];
	}
	pdev->msi_desc = lx_pci.msi_desc_ptrs;
	pdev->dev.irq_start = LX_PCI_IRQ_BASE;
	pdev->dev.irq_end = LX_PCI_IRQ_BASE + (unsigned int)got;
	pdev->irq = LX_PCI_IRQ_BASE;
	pdev->dev.irq = LX_PCI_IRQ_BASE;
	pdev->msi_enabled = (msi != 0);
	pdev->msix_enabled = false;
	return (got);
}

struct msi_desc *
lkpi_pci_msi_desc_alloc(int irq)
{
	int vec = irq - LX_PCI_IRQ_BASE;
	if (vec < 0 || vec >= lx_pci.nvec)
		return (NULL);
	return (&lx_pci.msi_descs[vec]);
}

/* FreeBSD pcivar.h inline pci_release_msi() invokes PCI_RELEASE_MSI(parent, dev)
 * via kobj using pci_release_msi_desc. */
static int
lx_pci_release_msi_op(device_t bus, device_t dev)
{
	(void)bus;
	(void)dev;
	if (!lx_pci.attached)
		return (0);
	for (int v = 0; v < lx_pci.nvec; v++) {
		bool had_handler = false;
		lx_os_lock();
		for (int s = 0; s < LX_PCI_MAX_SHARES; s++) {
			if (lx_pci.irq_slots[v][s].in_use) {
				had_handler = true;
				break;
			}
		}
		lx_os_unlock();
		if (had_handler)
			(void)lx_pci_handler(lx_pci.handle, v, NULL, NULL, 1);
		bzero(lx_pci.irq_slots[v], sizeof(lx_pci.irq_slots[v]));
		lx_pci.irq_mask_depth[v] = 0;
	}
	lx_pci_vectors_free(lx_pci.handle);
	lx_pci.nvec = 0;
	return (0);
}

int
lkpi_request_irq(struct device *dev, unsigned int irq, irq_handler_t handler,
    irq_handler_t thread_handler, unsigned long flags, const char *name, void *arg)
{
	int vec = (int)irq - LX_PCI_IRQ_BASE;
	int slot = -1;
	bool need_attach = false;

	(void)dev;
	(void)flags;
	if (!lx_pci.attached || vec < 0 || vec >= lx_pci.nvec)
		return (-EINVAL);

	lx_os_lock();
	for (int i = 0; i < LX_PCI_MAX_SHARES; i++) {
		if (!lx_pci.irq_slots[vec][i].in_use && slot < 0)
			slot = i;
	}
	if (slot < 0) {
		lx_os_unlock();
		return (-ENOSPC);
	}
	need_attach = true;
	for (int i = 0; i < LX_PCI_MAX_SHARES; i++) {
		if (lx_pci.irq_slots[vec][i].in_use) {
			need_attach = false;
			break;
		}
	}
	lx_pci.irq_slots[vec][slot].in_use = true;
	lx_pci.irq_slots[vec][slot].handler = handler;
	lx_pci.irq_slots[vec][slot].thread_handler = thread_handler;
	lx_pci.irq_slots[vec][slot].arg = arg;
	strlcpy(lx_pci.irq_slots[vec][slot].name, name ? name : "ath12k", sizeof(lx_pci.irq_slots[vec][slot].name));
	lx_os_unlock();

	if (need_attach) {
		/* Attach unmasked; if caller subsequently invokes disable_irq, mask depth tracks it. */
		int rc = lx_pci_handler(lx_pci.handle, vec, lx_pci_vector_dispatch,
		    (void *)(uintptr_t)vec, 0);
		if (rc != 0) {
			lx_os_lock();
			lx_pci.irq_slots[vec][slot].in_use = false;
			lx_os_unlock();
			return (rc < 0 ? rc : -rc);
		}
	}
	return (0);
}

void
lkpi_free_irq(unsigned int irq, void *arg)
{
	int vec = (int)irq - LX_PCI_IRQ_BASE;
	bool empty = true;

	if (vec < 0 || vec >= LX_PCI_MAX_VECTORS)
		return;
	lx_os_lock();
	for (int i = 0; i < LX_PCI_MAX_SHARES; i++) {
		if (lx_pci.irq_slots[vec][i].in_use && lx_pci.irq_slots[vec][i].arg == arg)
			lx_pci.irq_slots[vec][i].in_use = false;
		if (lx_pci.irq_slots[vec][i].in_use)
			empty = false;
	}
	lx_os_unlock();

	if (empty && lx_pci.attached)
		(void)lx_pci_handler(lx_pci.handle, vec, NULL, NULL, 1);
}

int
lkpi_enable_irq(unsigned int irq)
{
	int vec = (int)irq - LX_PCI_IRQ_BASE;
	bool unmask_hw = false;

	if (!lx_pci.attached || vec < 0 || vec >= lx_pci.nvec)
		return (-EINVAL);
	lx_os_lock();
	if (lx_pci.irq_mask_depth[vec] > 0) {
		lx_pci.irq_mask_depth[vec]--;
		if (lx_pci.irq_mask_depth[vec] == 0)
			unmask_hw = true;
	}
	lx_os_unlock();
	if (unmask_hw)
		lx_pci_unmask(lx_pci.handle, vec);
	return (0);
}

void
lkpi_disable_irq(unsigned int irq)
{
	int vec = (int)irq - LX_PCI_IRQ_BASE;
	bool mask_hw = false;

	if (!lx_pci.attached || vec < 0 || vec >= lx_pci.nvec)
		return;
	lx_os_lock();
	if (lx_pci.irq_mask_depth[vec] == 0)
		mask_hw = true;
	lx_pci.irq_mask_depth[vec]++;
	lx_os_unlock();
	if (mask_hw)
		lx_pci_mask(lx_pci.handle, vec);
}

/* ---- Driver registration & probing ---------------------------------------------------------- */

static const struct pci_device_id *
lx_pci_match_id(const struct pci_device_id *id, u16 vendor, u16 device)
{
	if (id == NULL)
		return (NULL);
	for (; id->vendor != 0 || id->device != 0; id++) {
		if ((id->vendor == (uint32_t)PCI_ANY_ID || id->vendor == vendor) &&
		    (id->device == (uint32_t)PCI_ANY_ID || id->device == device))
			return (id);
	}
	return (NULL);
}

int
linux_pci_register_driver(struct pci_driver *pdrv)
{
	unsigned short vendor = 0, device = 0;
	int domain = 0, rc = 0;
	const struct pci_device_id *match;
	struct pci_dev *pdev;
	unsigned subsys = 0;
	int cap = 0;

	if (pdrv == NULL || pdrv->probe == NULL)
		return (-EINVAL);
	if (lx_pci.attached)
		return (-EBUSY);

	bzero(&lx_pci, sizeof(lx_pci));
	lx_ticker_set_paused(0);
	lx_napi_quiesce(0);
	lx_pci.handle = lx_pci_attach(&vendor, &device, &domain);
	if (lx_pci.handle == NULL) {
		lx_tell("lx-pci: attach failed (no PCIe link)\n");
		return (-ENODEV);
	}
	lx_pci.attached = true;

	match = lx_pci_match_id(pdrv->id_table, vendor, device);
	if (match == NULL) {
		lx_tell("lx-pci: %04x:%04x did not match driver %s\n", vendor, device,
		    pdrv->name ? pdrv->name : "?");
		lx_pci_detach(lx_pci.handle);
		lx_pci.attached = false;
		return (-ENODEV);
	}

	pdev = lx_os_alloc(sizeof(*pdev));
	if (pdev == NULL) {
		lx_pci_detach(lx_pci.handle);
		lx_pci.attached = false;
		return (-ENOMEM);
	}

	static char lx_pci_dev_name[] = "0000:01:00.0";

	for (unsigned i = 0; i < KOBJ_CACHE_SIZE; i++)
		lx_pci.bus_kops.cache[i] = &lx_pci_fallback_method;
	lx_pci.bsd_bus.ops = &lx_pci.bus_kops;
	lx_pci.bsd_dev.ops = &lx_pci.bus_kops;
	lx_pci.bsd_dev.parent = &lx_pci.bsd_bus;
	lx_pci.bus.self = pdev;
	lx_pci.bus.domain = domain;
	lx_pci.bus.number = 1;

	pdev->pdrv = pdrv;
	pdev->bus = &lx_pci.bus;
	pdev->vendor = vendor;
	pdev->device = device;
	pdev->path_name = lx_pci_dev_name;
	if (lx_pci_config_read(lx_pci.handle, 0x2cu, 4, &subsys) == 0 && subsys != 0xffffffffu) {
		pdev->subsystem_vendor = (uint16_t)(subsys & 0xffffu);
		pdev->subsystem_device = (uint16_t)(subsys >> 16);
	}
	if (lx_pci_find_cap(NULL, NULL, PCIY_MSI, &cap) == 0)
		pdev->msi_cap = (uint8_t)cap;
	pdev->dev.bsddev = &lx_pci.bsd_dev;
	pdev->dev.kobj.name = lx_pci_dev_name;
	pdev->dev.dma_priv = lx_pci_dma_priv_marker;
	spin_lock_init(&pdev->pcie_cap_lock);
	INIT_LIST_HEAD(&pdev->dev.devres_head);
	spin_lock_init(&pdev->dev.devres_lock);
	TAILQ_INIT(&pdev->mmio);

	lx_pci.pdev = pdev;
	lx_pci.pdrv = pdrv;
	lx_tell("lx-pci: probing %04x:%04x (sub %04x:%04x, msi_cap=0x%x) via %s\n",
	    pdev->vendor, pdev->device, pdev->subsystem_vendor, pdev->subsystem_device,
	    pdev->msi_cap, pdrv->name ? pdrv->name : "ath12k");

	__atomic_store_n(&lx_pci.probing, 1, __ATOMIC_RELEASE);
	rc = pdrv->probe(pdev, match);
	__atomic_store_n(&lx_pci.probing, 0, __ATOMIC_RELEASE);
	if (rc == 0) {
		lx_pci.probed = true;
		lx_tell("lx-pci: probe succeeded\n");
	} else {
		lx_tell("lx-pci: probe failed: %d\n", rc);
		if (lx_pci.nvec > 0)
			pci_release_msi(&lx_pci.bsd_dev);
		lx_pci_detach(lx_pci.handle);
		lx_pci.attached = false;
		lx_os_free(pdev, sizeof(*pdev));
		lx_pci.pdev = NULL;
		lx_pci.pdrv = NULL;
	}
	return (rc);
}

void
linux_pci_unregister_driver(struct pci_driver *pdrv)
{
	if (!lx_pci.attached || lx_pci.pdrv != pdrv)
		return;
	__atomic_store_n(&lx_stopping, 1, __ATOMIC_RELEASE);
	for (unsigned w = 0; w < 400u && __atomic_load_n(&lx_pci.probing, __ATOMIC_ACQUIRE); w++)
		lx_pause_ms(5);
	if (__atomic_load_n(&lx_pci.probing, __ATOMIC_ACQUIRE)) {
		lx_tell("lx-pci: probe still busy at unregister; skipping remove()\n");
		lx_pci_detach(lx_pci.handle);
		lx_pci.attached = false;
		lx_pci.handle = NULL;
		return;
	}
	if (lx_pci.probed && lx_pci.pdrv != NULL && lx_pci.pdrv->remove != NULL && lx_pci.pdev != NULL) {
		__atomic_store_n(&lx_in_remove, 1, __ATOMIC_SEQ_CST);
		lx_pci.pdrv->remove(lx_pci.pdev);
		__atomic_store_n(&lx_in_remove, 0, __ATOMIC_SEQ_CST);
	}
	lx_ticker_set_paused(1);
	lx_napi_quiesce(1);
	if (lx_pci.nvec > 0)
		pci_release_msi(&lx_pci.bsd_dev);
	lx_pci_detach(lx_pci.handle);
	if (lx_pci.pdev != NULL)
		lx_os_free(lx_pci.pdev, sizeof(*lx_pci.pdev));
	lx_pci.attached = false;
	lx_pci.probed = false;
	lx_pci.handle = NULL;
	lx_pci.pdev = NULL;
	lx_pci.pdrv = NULL;
}

/* Kernel-side power helper exposed to lx12_bus / lx_mhi if needed. */
int
lx_pci_set_power(int on)
{
	return (lx_pci.attached ? lx_pci_power(lx_pci.handle, on) : -ENODEV);
}

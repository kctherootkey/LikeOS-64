/* LikeOS wireless compat layer -- PCI drivers, the struct pci_dev
 * wrapper, interrupt handlers and MMIO mappings (see wl/pci.h).
 *
 * Lock order: wl_pci_mutex (wrapper creation, lazy vector allocation,
 * driver binding; process context) before wl_pci_lock (the registry
 * spinlock, any context) and wl_irq_lock (the handler registry).
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include <wl/compat.h>

/* pdev->irq before any vector is allocated: a marker naming the wrapper. */
#define WL_IRQ_LAZY_BASE 0x10000
#define WL_PCI_MAX 256

static struct pci_dev *wl_pci_by_index[WL_PCI_MAX];
static int wl_pci_count;
static spinlock_t wl_pci_lock = SPINLOCK_INIT("wl_pci");
static DEFINE_MUTEX(wl_pci_mutex);

/* The ACPI companion's handle of a function (wl_acpi.c), NULL when none. */
void *wl_acpi_pci_handle(pci_device_t *native);

/* ==========================================================================
 * Wrappers
 * ========================================================================== */

static struct pci_dev *wl_pci_find(const pci_device_t *native)
{
	struct pci_dev *found = NULL;
	unsigned long flags;

	spin_lock_irqsave(&wl_pci_lock, flags);
	for (int i = 0; i < wl_pci_count; i++) {
		if (wl_pci_by_index[i] && wl_pci_by_index[i]->native == native) {
			found = wl_pci_by_index[i];
			break;
		}
	}
	spin_unlock_irqrestore(&wl_pci_lock, flags);
	return found;
}

struct pci_dev *wl_pci_dev_get(pci_device_t *native)
{
	struct pci_dev *pdev, *parent = NULL;
	unsigned long flags;
	char name[24];

	if (!native)
		return NULL;
	pdev = wl_pci_find(native);
	if (pdev)
		return pdev;
	might_sleep();
	/* The bridge above first (outside every lock: this recurses up the
	 * hierarchy, a few levels at most). */
	if (native->bus_self)
		parent = wl_pci_dev_get(pci_dev_mut(native->bus_self));

	pdev = wl_kmalloc(sizeof(*pdev), GFP_KERNEL | __GFP_ZERO);
	if (!pdev)
		return NULL;
	pdev->native = native;
	device_initialize(&pdev->dev);
	(pci_name)(native, name, sizeof(name));
	dev_set_name(&pdev->dev, "%s", name);
	pdev->dev.wl_pci = native;
	pdev->dev.wl_dma_mask = native->dma_mask ? native->dma_mask :
						   DMA_BIT_MASK(32);
	pdev->dev.coherent_dma_mask = pdev->dev.wl_dma_mask;
	pdev->dev.parent = parent ? &parent->dev : NULL;
	pdev->vendor = native->vendor_id;
	pdev->device = native->device_id;
	pdev->subsystem_vendor = native->subsystem_vendor;
	pdev->subsystem_device = native->subsystem_device;
	pdev->revision = native->revision;
	pdev->hdr_type = native->hdr_type;
	pdev->class = native->class_full;
	pdev->pcie_cap = native->pcie_cap;
	pdev->msi_cap = native->msi_cap;
	pdev->msix_cap = native->msix_cap;
	pdev->pm_cap = native->pm_cap;
	pdev->devfn = PCI_DEVFN(native->device, native->function);
	pdev->wl_bus.number = native->bus;
	pdev->wl_bus.domain_nr = (int)native->segment;
	pdev->wl_bus.self = parent;
	pdev->wl_bus.parent = parent ? parent->bus : NULL;
	pdev->bus = &pdev->wl_bus;
	pdev->current_state = PCI_D0;
	pdev->d3cold_allowed = 1;
	pdev->dma_mask = pdev->dev.wl_dma_mask;
	pdev->wl_shadow = 1;
	INIT_LIST_HEAD(&pdev->wl_node);

	mutex_lock(&wl_pci_mutex);
	/* Somebody else may have made it meanwhile. */
	{
		struct pci_dev *other = wl_pci_find(native);

		if (other) {
			mutex_unlock(&wl_pci_mutex);
			wl_kfree(pdev);
			return other;
		}
	}
	if (wl_pci_count >= WL_PCI_MAX) {
		mutex_unlock(&wl_pci_mutex);
		wl_kfree(pdev);
		return NULL;
	}
	spin_lock_irqsave(&wl_pci_lock, flags);
	pdev->wl_index = wl_pci_count;
	pdev->irq = WL_IRQ_LAZY_BASE + pdev->wl_index;
	wl_pci_by_index[wl_pci_count++] = pdev;
	spin_unlock_irqrestore(&wl_pci_lock, flags);
	mutex_unlock(&wl_pci_mutex);
	return pdev;
}

static struct pci_dev *wl_pci_by_marker(int irq)
{
	struct pci_dev *pdev = NULL;
	unsigned long flags;
	int idx = irq - WL_IRQ_LAZY_BASE;

	if (idx < 0 || idx >= WL_PCI_MAX)
		return NULL;
	spin_lock_irqsave(&wl_pci_lock, flags);
	if (idx < wl_pci_count)
		pdev = wl_pci_by_index[idx];
	spin_unlock_irqrestore(&wl_pci_lock, flags);
	return pdev;
}

/* ==========================================================================
 * Driver binding
 * ========================================================================== */

static struct wl_pci_driver *wl_drv_of(pci_device_t *dev)
{
	return dev->driver ? container_of(dev->driver, struct wl_pci_driver,
					  native) :
			     NULL;
}

static void wl_pci_unbind_cleanup(struct pci_dev *pdev)
{
	wl_devres_release_all(&pdev->dev);
	if (pdev->wl_lazy_irq || pdev->msi_enabled || pdev->msix_enabled)
		wl_pci_free_irq_vectors(pdev);
	if (pdev->wl_enabled && pdev->wl_managed)
		wl_pci_disable_device(pdev);
	pdev->wl_managed = 0;
	pdev->driver = NULL;
	pdev->dev.driver = NULL;
	pdev->dev.driver_data = NULL;
	for (int i = 0; i < 6; i++) {
		pdev->wl_iomap[i] = NULL;
		pdev->wl_iomap_len[i] = 0;
	}
}

static int wl_pci_probe_tramp(pci_device_t *dev, const struct pci_device_id *id)
{
	struct wl_pci_driver *drv = wl_drv_of(dev);
	struct pci_dev *pdev;
	int rc;

	if (!drv || !drv->probe)
		return -ENODEV;
	pdev = wl_pci_dev_get(dev);
	if (!pdev)
		return -ENOMEM;
	if (pdev->driver) {
		WARN_ON_ONCE(1);
		return -EBUSY;
	}
	pdev->wl_shadow = 0;
	pdev->driver = drv;
	pdev->dev.driver = &drv->driver;
	if (!pdev->dev.wl_acpi_handle)
		pdev->dev.wl_acpi_handle = wl_acpi_pci_handle(dev);
	wl_pci_fw_note_reset(pdev);
	rc = drv->probe(pdev, id);
	if (rc) {
		if (rc != -ENODEV)
			kprintf("wifi: %s: probe of %s failed with error %d\n",
				drv->name, dev_name(&pdev->dev), rc);
		wl_pci_unbind_cleanup(pdev);
		pdev->wl_shadow = 1;
		return rc;
	}
	return 0;
}

static void wl_pci_remove_tramp(pci_device_t *dev)
{
	struct wl_pci_driver *drv = wl_drv_of(dev);
	struct pci_dev *pdev = wl_pci_find(dev);

	if (!pdev || !drv)
		return;
	if (drv->remove)
		drv->remove(pdev);
	wl_pci_unbind_cleanup(pdev);
	pdev->wl_shadow = 1;
}

static void wl_pci_shutdown_tramp(pci_device_t *dev)
{
	struct wl_pci_driver *drv = wl_drv_of(dev);
	struct pci_dev *pdev = wl_pci_find(dev);

	if (pdev && drv && drv->shutdown)
		drv->shutdown(pdev);
}

static int wl_pci_suspend_tramp(pci_device_t *dev)
{
	struct wl_pci_driver *drv = wl_drv_of(dev);
	struct pci_dev *pdev = wl_pci_find(dev);

	if (!pdev || !drv)
		return 0;
	if (drv->driver.pm && drv->driver.pm->suspend)
		return drv->driver.pm->suspend(&pdev->dev);
	if (drv->suspend)
		return drv->suspend(pdev, PMSG_SUSPEND);
	return 0;
}

static int wl_pci_resume_tramp(pci_device_t *dev)
{
	struct wl_pci_driver *drv = wl_drv_of(dev);
	struct pci_dev *pdev = wl_pci_find(dev);

	if (!pdev || !drv)
		return 0;
	if (drv->driver.pm && drv->driver.pm->resume)
		return drv->driver.pm->resume(&pdev->dev);
	if (drv->resume)
		return drv->resume(pdev);
	return 0;
}

#define WL_ERR_TRAMP_RET(field, ...)                                     \
	struct wl_pci_driver *drv = wl_drv_of(dev);                      \
	struct pci_dev *pdev = wl_pci_find(dev);                         \
	if (!pdev || !drv || !drv->err_handler ||                        \
	    !drv->err_handler->field)                                    \
		return PCI_ERS_RESULT_NONE;                              \
	return drv->err_handler->field(pdev, ##__VA_ARGS__)
#define WL_ERR_TRAMP_VOID(field)                                         \
	struct wl_pci_driver *drv = wl_drv_of(dev);                      \
	struct pci_dev *pdev = wl_pci_find(dev);                         \
	if (pdev && drv && drv->err_handler && drv->err_handler->field)  \
		drv->err_handler->field(pdev)

static pci_ers_result_t wl_err_detected(pci_device_t *dev,
					pci_channel_state_t state)
{
	WL_ERR_TRAMP_RET(error_detected, state);
}
static pci_ers_result_t wl_err_mmio_enabled(pci_device_t *dev)
{
	WL_ERR_TRAMP_RET(mmio_enabled);
}
static pci_ers_result_t wl_err_slot_reset(pci_device_t *dev)
{
	WL_ERR_TRAMP_RET(slot_reset);
}
static void wl_err_reset_prepare(pci_device_t *dev)
{
	WL_ERR_TRAMP_VOID(reset_prepare);
}
static void wl_err_reset_done(pci_device_t *dev)
{
	WL_ERR_TRAMP_VOID(reset_done);
}
static void wl_err_resume(pci_device_t *dev)
{
	WL_ERR_TRAMP_VOID(resume);
}
static void wl_err_cor(pci_device_t *dev)
{
	WL_ERR_TRAMP_VOID(cor_error_detected);
}

int wl_pci_register_driver(struct wl_pci_driver *drv)
{
	int rc;

	might_sleep();
	if (!drv || !drv->probe || !drv->id_table)
		return -EINVAL;
	if (drv->registered)
		return -EBUSY;
	if (!drv->driver.name)
		drv->driver.name = drv->name;
	kmemset(&drv->native, 0, sizeof(drv->native));
	drv->native.name = drv->name;
	drv->native.id_table = drv->id_table;
	drv->native.probe = wl_pci_probe_tramp;
	drv->native.remove = wl_pci_remove_tramp;
	drv->native.shutdown = wl_pci_shutdown_tramp;
	drv->native.suspend = wl_pci_suspend_tramp;
	drv->native.resume = wl_pci_resume_tramp;
	if (drv->err_handler) {
		drv->native_err.error_detected = wl_err_detected;
		drv->native_err.mmio_enabled = wl_err_mmio_enabled;
		drv->native_err.slot_reset = wl_err_slot_reset;
		drv->native_err.reset_prepare = wl_err_reset_prepare;
		drv->native_err.reset_done = wl_err_reset_done;
		drv->native_err.resume = wl_err_resume;
		drv->native_err.cor_error_detected = wl_err_cor;
		drv->native.err_handler = &drv->native_err;
	}
	drv->registered = 1;
	rc = (pci_register_driver)(&drv->native);
	if (rc)
		drv->registered = 0;
	return rc;
}

/* The PCI core's unbind and (re)bind of one function (kernel/hal). */
void pci_device_release_driver(pci_device_t *dev);
void pci_bus_add_device(pci_device_t *dev);

/* The text every "gave the device up" line of wl_pci_note_given_up()
 * starts with. */
#define WL_PCI_GAVE_UP "the driver gave the device up"

static void wl_pci_release(struct pci_dev *pdev)
{
	if (pdev && pdev->native)
		pci_device_release_driver(pdev->native);
}

/* A driver lets its own device go after its probe succeeded (a firmware
 * it could not load, a device that did not come up): the PCI core drops
 * the binding from /sys, and driver_error says why. */
void wl_pci_unbind(struct pci_dev *pdev)
{
	struct wl_pci_driver *drv;

	might_sleep();
	if (!pdev || !pdev->native)
		return;
	drv = pdev->driver;
	wl_pci_release(pdev);
	if (drv && !pdev->driver)
		wl_pci_note_given_up(pdev, drv->name);
}

int wl_pci_reprobe(struct pci_dev *pdev)
{
	might_sleep();
	if (!pdev || !pdev->native)
		return -ENODEV;
	if (!pdev->native->driver)
		pci_bus_add_device(pdev->native);
	if (!pdev->native->driver)
		return -ENODEV;
	/* bound again: the driver has the device after all */
	if (pdev->driver)
		(void)sysfs_pci_clear_driver_error_prefix(pdev->native,
							  pdev->driver->name,
							  WL_PCI_GAVE_UP);
	return 0;
}

void device_release_driver(struct device *dev)
{
	might_sleep();
	if (dev_is_pci(dev))
		wl_pci_unbind(to_pci_dev(dev));
	else if (dev && dev->wl_on_bus)
		wl_bus_release_driver(dev);
}

int device_reprobe(struct device *dev)
{
	might_sleep();
	if (dev && !dev_is_pci(dev) && dev->wl_on_bus)
		return wl_bus_reprobe(dev);
	if (!dev_is_pci(dev))
		return -ENODEV;
	/* unbound only to be bound again: not a driver giving up */
	wl_pci_release(to_pci_dev(dev));
	return wl_pci_reprobe(to_pci_dev(dev));
}

void wl_pci_unregister_driver(struct wl_pci_driver *drv)
{
	might_sleep();
	if (!drv || !drv->registered)
		return;
	(pci_unregister_driver)(&drv->native);
	drv->registered = 0;
}

/* ==========================================================================
 * Lookups
 * ========================================================================== */

struct pci_dev *wl_pci_get_device(unsigned int vendor, unsigned int device,
				  struct pci_dev *from)
{
	const pci_device_t *devs;
	int count, i = 0;

	devs = pci_get_devices(&count);
	if (from) {
		for (; i < count; i++)
			if (&devs[i] == from->native) {
				i++;
				break;
			}
	}
	for (; i < count; i++) {
		if ((vendor == PCI_ANY_ID || devs[i].vendor_id == vendor) &&
		    (device == PCI_ANY_ID || devs[i].device_id == device))
			return wl_pci_dev_get(pci_dev_mut(&devs[i]));
	}
	return NULL;
}

struct pci_dev *wl_pci_get_domain_bus_and_slot(int domain, unsigned int bus,
					       unsigned int devfn)
{
	const pci_device_t *devs;
	int count;

	devs = pci_get_devices(&count);
	for (int i = 0; i < count; i++) {
		if ((int)devs[i].segment == domain && devs[i].bus == bus &&
		    PCI_DEVFN(devs[i].device, devs[i].function) == devfn)
			return wl_pci_dev_get(pci_dev_mut(&devs[i]));
	}
	return NULL;
}

/* ==========================================================================
 * Enabling, mappings
 * ========================================================================== */

int wl_pci_enable_device(struct pci_dev *pdev)
{
	int rc = (pci_enable_device_mem)(pdev->native);

	if (!rc)
		pdev->wl_enabled = 1;
	return rc;
}

void wl_pci_disable_device(struct pci_dev *pdev)
{
	if (!pdev->wl_enabled)
		return;
	(pci_disable_device)(pdev->native);
	pdev->wl_enabled = 0;
	pdev->is_busmaster = 0;
}

static void wl_pcim_disable(void *data)
{
	struct pci_dev *pdev = data;

	if (pdev->wl_managed)
		wl_pci_disable_device(pdev);
	pdev->wl_managed = 0;
}

int pcim_enable_device(struct pci_dev *pdev)
{
	int rc = wl_pci_enable_device(pdev);

	if (rc)
		return rc;
	pdev->wl_managed = 1;
	return devm_add_action_or_reset(&pdev->dev, wl_pcim_disable, pdev);
}

void wl_pci_set_master(struct pci_dev *pdev)
{
	(pci_set_master)(pdev->native);
	pdev->is_busmaster = 1;
}

void wl_pci_clear_master(struct pci_dev *pdev)
{
	(pci_clear_master)(pdev->native);
	pdev->is_busmaster = 0;
}

void __iomem *wl_pci_iomap(struct pci_dev *pdev, int bar, unsigned long maxlen)
{
	if (bar < 0 || bar > 5)
		return NULL;
	return (void __iomem *)(pci_iomap)(pdev->native, bar, maxlen);
}

void wl_pci_iounmap(struct pci_dev *pdev, void __iomem *addr)
{
	if (addr)
		(pci_iounmap)(pdev->native, addr);
}

struct wl_pcim_map {
	struct pci_dev *pdev;
	int bar;
};

static void wl_pcim_unmap(struct device *dev, void *res)
{
	struct wl_pcim_map *m = res;

	(void)dev;
	if (m->pdev->wl_iomap[m->bar]) {
		wl_pci_iounmap(m->pdev, m->pdev->wl_iomap[m->bar]);
		m->pdev->wl_iomap[m->bar] = NULL;
	}
}

static int wl_pcim_map_match(struct device *dev, void *res, void *data)
{
	(void)dev;
	return ((struct wl_pcim_map *)res)->bar == (int)(uintptr_t)data;
}

void __iomem *pcim_iomap(struct pci_dev *pdev, int bar, unsigned long maxlen)
{
	struct wl_pcim_map *m;
	void __iomem *addr;

	if (bar < 0 || bar > 5)
		return NULL;
	if (pdev->wl_iomap[bar])
		return pdev->wl_iomap[bar];
	m = devres_alloc(wl_pcim_unmap, sizeof(*m), GFP_KERNEL);
	if (!m)
		return NULL;
	addr = wl_pci_iomap(pdev, bar, maxlen);
	if (!addr) {
		devres_free(m);
		return NULL;
	}
	m->pdev = pdev;
	m->bar = bar;
	pdev->wl_iomap[bar] = addr;
	pdev->wl_iomap_len[bar] = (u32)min_t(u64, maxlen ? maxlen :
				  (pci_resource_len)(pdev->native, bar), U32_MAX);
	devres_add(&pdev->dev, m);
	return addr;
}

void pcim_iounmap(struct pci_dev *pdev, void __iomem *addr)
{
	for (int bar = 0; bar < 6; bar++) {
		if (pdev->wl_iomap[bar] == addr && addr) {
			devres_release(&pdev->dev, wl_pcim_unmap,
				       wl_pcim_map_match, (void *)(uintptr_t)bar);
			return;
		}
	}
}

int pcim_iomap_regions(struct pci_dev *pdev, int mask, const char *name)
{
	(void)name;
	for (int bar = 0; bar < 6; bar++) {
		if (!(mask & (1 << bar)))
			continue;
		if (!(pci_resource_len)(pdev->native, bar))
			continue;
		if (!pcim_iomap(pdev, bar, 0))
			return -ENOMEM;
	}
	return 0;
}

void __iomem *const *pcim_iomap_table(struct pci_dev *pdev)
{
	return pdev->wl_iomap;
}

void __iomem *pcim_iomap_region(struct pci_dev *pdev, int bar, const char *name)
{
	void __iomem *a;

	(void)name;
	a = pcim_iomap(pdev, bar, 0);
	return a ? a : (void __iomem *)ERR_PTR(-ENOMEM);
}

unsigned long wl_pci_resource_flags(const struct pci_dev *pdev, int bar)
{
	u32 f;
	unsigned long out;

	if (bar < 0 || bar > 5 || !(pci_resource_len)(pdev->native, bar))
		return 0;
	f = (pci_resource_flags)(pdev->native, bar);
	out = (f & PCI_BAR_IO) ? IORESOURCE_IO : IORESOURCE_MEM;
	if (f & PCI_BAR_MEM64)
		out |= IORESOURCE_MEM_64;
	if (f & PCI_BAR_PREFETCH)
		out |= IORESOURCE_PREFETCH;
	return out;
}

/* ioremap of an arbitrary physical range (outside the PCI helpers). */
struct wl_ioremap {
	struct wl_ioremap *next;
	u64 virt;
	size_t pages;
};
static struct wl_ioremap *wl_ioremaps;

void __iomem *wl_ioremap(phys_addr_t phys, size_t size)
{
	u64 base = phys & ~(u64)(PAGE_SIZE - 1), virt;
	size_t pages = (size_t)((phys + size - base + PAGE_SIZE - 1) / PAGE_SIZE);
	struct wl_ioremap *r;

	might_sleep();
	if (!size)
		return NULL;
	r = wl_kmalloc(sizeof(*r), GFP_KERNEL);
	if (!r)
		return NULL;
	virt = mm_map_mmio_flags(base, pages, MM_MMIO_UC);
	if (!virt) {
		wl_kfree(r);
		return NULL;
	}
	r->virt = virt;
	r->pages = pages;
	mutex_lock(&wl_pci_mutex);
	r->next = wl_ioremaps;
	wl_ioremaps = r;
	mutex_unlock(&wl_pci_mutex);
	return (void __iomem *)(uintptr_t)(virt + (phys - base));
}

void wl_iounmap(volatile void __iomem *addr)
{
	u64 v = (u64)(uintptr_t)addr & ~(u64)(PAGE_SIZE - 1);
	struct wl_ioremap **pp, *r = NULL;

	if (!addr)
		return;
	mutex_lock(&wl_pci_mutex);
	for (pp = &wl_ioremaps; *pp; pp = &(*pp)->next) {
		if ((*pp)->virt == v) {
			r = *pp;
			*pp = r->next;
			break;
		}
	}
	mutex_unlock(&wl_pci_mutex);
	if (!r) {
		WARN_ONCE(1, "wifi: iounmap of %p: not mapped by ioremap",
			  (const void *)addr);
		return;
	}
	mm_unmap_mmio(r->virt, r->pages);
	wl_kfree(r);
}

/* ==========================================================================
 * Interrupt vectors
 * ========================================================================== */

static void wl_pci_note_vectors(struct pci_dev *pdev)
{
	pdev->msix_enabled = pdev->native->irq_type == PCI_IRQ_MSIX;
	pdev->msi_enabled = pdev->native->irq_type == PCI_IRQ_MSI;
}

/* A managed device (pcim_enable_device) gets its vectors released by
 * devres, registered before they are allocated: devres runs in reverse
 * order, so they go after the driver's devm interrupt handlers and before
 * the device is disabled. */
static void pcim_msi_release(void *data)
{
	struct pci_dev *pdev = data;

	pdev->is_msi_managed = false;
	if (pdev->wl_lazy_irq || pdev->msi_enabled || pdev->msix_enabled)
		wl_pci_free_irq_vectors(pdev);
}

static int pcim_setup_msi_release(struct pci_dev *pdev)
{
	int rc;

	if (!pdev->wl_managed || pdev->is_msi_managed)
		return 0;
	rc = devm_add_action(&pdev->dev, pcim_msi_release, pdev);
	if (rc)
		return rc;
	pdev->is_msi_managed = true;
	return 0;
}

int wl_pci_alloc_irq_vectors(struct pci_dev *pdev, unsigned int min_vecs,
			     unsigned int max_vecs, unsigned int flags,
			     struct irq_affinity *affd)
{
	int rc;

	might_sleep();
	rc = pcim_setup_msi_release(pdev);
	if (rc)
		return rc;
	mutex_lock(&wl_pci_mutex);
	if (pdev->wl_lazy_irq) {
		/* request_irq(pdev->irq) came first and allocated INTx/MSI:
		 * the vectors are taken.  A driver does not do both. */
		mutex_unlock(&wl_pci_mutex);
		WARN_ON_ONCE(1);
		return -EBUSY;
	}
	rc = (pci_alloc_irq_vectors_affinity)(pdev->native, min_vecs, max_vecs,
					      flags, affd);
	if (rc > 0) {
		pdev->irq = (pci_irq_vector)(pdev->native, 0);
		wl_pci_note_vectors(pdev);
	}
	mutex_unlock(&wl_pci_mutex);
	return rc;
}

void wl_pci_free_irq_vectors(struct pci_dev *pdev)
{
	might_sleep();
	mutex_lock(&wl_pci_mutex);
	(pci_free_irq_vectors)(pdev->native);
	pdev->irq = WL_IRQ_LAZY_BASE + pdev->wl_index;
	pdev->wl_lazy_irq = 0;
	pdev->msi_enabled = 0;
	pdev->msix_enabled = 0;
	pdev->wl_want_msi = 0;
	mutex_unlock(&wl_pci_mutex);
}

int wl_pci_assign_resource(struct pci_dev *pdev, int bar)
{
	u64 start, len;
	u32 lo, hi = 0;
	int reg;

	if (bar < 0 || bar > 5)
		return -EINVAL;
	start = (u64)pci_resource_start(pdev, bar);
	len = (u64)pci_resource_len(pdev, bar);
	if (!start || !len) {
		dev_err(&pdev->dev, "BAR %d is not assigned\n", bar);
		return -ENODEV;
	}
	reg = PCI_BASE_ADDRESS_0 + 4 * bar;
	pci_read_config_dword(pdev, reg, &lo);
	if (lo & PCI_BASE_ADDRESS_SPACE_IO)
		return 0; /* port BARs are never lost here */
	if ((lo & PCI_BASE_ADDRESS_MEM_TYPE_MASK) ==
	    PCI_BASE_ADDRESS_MEM_TYPE_64 && bar < 5)
		pci_read_config_dword(pdev, reg + 4, &hi);
	if ((((u64)hi << 32) | (lo & PCI_BASE_ADDRESS_MEM_MASK)) == start)
		return 0;
	dev_info(&pdev->dev, "BAR %d lost its address, restoring 0x%llx\n",
		 bar, (unsigned long long)start);
	pci_write_config_dword(pdev, reg, (u32)start |
			       (lo & ~PCI_BASE_ADDRESS_MEM_MASK));
	if ((lo & PCI_BASE_ADDRESS_MEM_TYPE_MASK) ==
	    PCI_BASE_ADDRESS_MEM_TYPE_64 && bar < 5)
		pci_write_config_dword(pdev, reg + 4, (u32)(start >> 32));
	return 0;
}

const struct cpumask *wl_cpumask_of(unsigned int cpu)
{
	static cpumask_t masks[MAX_CPUS];
	cpumask_t *m;

	if (cpu >= MAX_CPUS)
		cpu = 0;
	m = &masks[cpu];
	/* the same value by every writer */
	WRITE_ONCE(m->bits[cpu / 64], 1ULL << (cpu % 64));
	return m;
}

struct msi_desc *irq_get_msi_desc(unsigned int irq)
{
	struct pci_dev *pdev = NULL;
	struct msi_desc *desc;
	unsigned long flags;
	u16 ctrl;
	u32 v;

	spin_lock_irqsave(&wl_pci_lock, flags);
	for (int i = 0; i < wl_pci_count; i++) {
		struct pci_dev *p = wl_pci_by_index[i];

		if (p && p->msi_enabled && p->msi_cap &&
		    p->irq == (int)irq) {
			pdev = p;
			break;
		}
	}
	spin_unlock_irqrestore(&wl_pci_lock, flags);
	if (!pdev)
		return NULL;
	desc = &pdev->wl_msi_desc;
	memset(desc, 0, sizeof(*desc));
	desc->irq = irq;
	pci_read_config_word(pdev, pdev->msi_cap + PCI_MSI_FLAGS, &ctrl);
	desc->nvec_used = 1u << ((ctrl & PCI_MSI_FLAGS_QSIZE) >> 4);
	desc->pci.msi_attrib.is_64 = !!(ctrl & PCI_MSI_FLAGS_64BIT);
	desc->pci.msi_attrib.can_mask = !!(ctrl & PCI_MSI_FLAGS_MASKBIT);
	pci_read_config_dword(pdev, pdev->msi_cap + PCI_MSI_ADDRESS_LO,
			      &desc->msg.address_lo);
	if (desc->pci.msi_attrib.is_64) {
		pci_read_config_dword(pdev, pdev->msi_cap + PCI_MSI_ADDRESS_HI,
				      &desc->msg.address_hi);
		pci_read_config_dword(pdev, pdev->msi_cap + PCI_MSI_DATA_64,
				      &v);
	} else {
		pci_read_config_dword(pdev, pdev->msi_cap + PCI_MSI_DATA_32,
				      &v);
	}
	desc->msg.data = v & 0xffff;
	return desc;
}

int wl_pci_enable_msi(struct pci_dev *pdev)
{
	int rc;

	if (pdev->msi_enabled || pdev->msix_enabled)
		return 0;
	rc = wl_pci_alloc_irq_vectors(pdev, 1, 1, PCI_IRQ_MSI, NULL);
	return rc < 0 ? rc : 0;
}

void wl_pci_disable_msi(struct pci_dev *pdev)
{
	if (pdev->msi_enabled)
		wl_pci_free_irq_vectors(pdev);
}

int pci_enable_msix_range(struct pci_dev *pdev, struct msix_entry *entries,
			  int minvec, int maxvec)
{
	int rc;

	if (minvec < 1 || maxvec < minvec || !entries)
		return -EINVAL;
	for (int i = 0; i < maxvec; i++)
		if (entries[i].entry != i)
			return -EINVAL; /* only the identity layout here */
	rc = wl_pci_alloc_irq_vectors(pdev, (unsigned int)minvec,
				      (unsigned int)maxvec, PCI_IRQ_MSIX, NULL);
	if (rc < 0)
		return rc;
	for (int i = 0; i < rc; i++)
		entries[i].vector = (u32)(pci_irq_vector)(pdev->native,
							  (unsigned int)i);
	return rc;
}

/* The interrupt number behind `irq' (which may be a wrapper's marker);
 * with `alloc' the marker's vector is allocated on first use. */
static int wl_irq_resolve(int irq, int alloc)
{
	struct pci_dev *pdev;
	int rc;

	if (irq < WL_IRQ_LAZY_BASE)
		return irq;
	pdev = wl_pci_by_marker(irq);
	if (!pdev)
		return -EINVAL;
	if (pdev->wl_lazy_irq)
		return (int)pdev->wl_lazy_irq;
	if (!alloc)
		return -EINVAL;
	rc = pcim_setup_msi_release(pdev);
	if (rc)
		return rc;
	mutex_lock(&wl_pci_mutex);
	if (!pdev->wl_lazy_irq) {
		/* pdev->irq of a driver that enabled no vectors itself is
		 * the legacy line: such a driver programs its device for
		 * INTx only (ath9k, ath5k, rt2x00, rtl8723ae/be, b43, mt76x0e
		 * and mt76x2e never set up the chip's message signalling),
		 * so MSI here would leave it without interrupts.  MSI only
		 * when the line cannot be routed at all. */
		rc = (pci_alloc_irq_vectors)(pdev->native, 1, 1, PCI_IRQ_INTX);
		if (rc < 0)
			rc = (pci_alloc_irq_vectors)(pdev->native, 1, 1,
						     PCI_IRQ_MSI);
		if (rc < 0) {
			mutex_unlock(&wl_pci_mutex);
			return rc;
		}
		pdev->wl_lazy_irq = (unsigned int)(pci_irq_vector)(pdev->native, 0);
		wl_pci_note_vectors(pdev);
	}
	rc = (int)pdev->wl_lazy_irq;
	mutex_unlock(&wl_pci_mutex);
	return rc;
}

/* ==========================================================================
 * Handlers
 * ========================================================================== */

struct wl_irq_action {
	struct wl_irq_action *next;
	int irq; /* as requested */
	int real; /* the LikeOS interrupt number */
	irq_handler_fn_t handler;
	irq_handler_fn_t thread_fn;
	void *dev_id;
	char name[32];
};
static struct wl_irq_action *wl_irq_actions;
static spinlock_t wl_irq_lock = SPINLOCK_INIT("wl_irq");

static int wl_irq_primary(void *arg)
{
	struct wl_irq_action *a = arg;

	return a->handler(a->irq, a->dev_id);
}

static int wl_irq_thread(void *arg)
{
	struct wl_irq_action *a = arg;

	return a->thread_fn(a->irq, a->dev_id);
}

int wl_request_threaded_irq(int irq, irq_handler_fn_t handler,
			    irq_handler_fn_t thread_fn, unsigned long flags,
			    const char *name, void *dev_id)
{
	struct wl_irq_action *a;
	unsigned long lf;
	int real, rc;

	might_sleep();
	if (!handler && !thread_fn)
		return -EINVAL;
	if ((flags & IRQF_SHARED) && !dev_id)
		return -EINVAL;
	real = wl_irq_resolve(irq, 1);
	if (real < 0)
		return real;
	a = wl_kmalloc(sizeof(*a), GFP_KERNEL | __GFP_ZERO);
	if (!a)
		return -ENOMEM;
	a->irq = irq;
	a->real = real;
	a->handler = handler;
	a->thread_fn = thread_fn;
	a->dev_id = dev_id;
	sized_strscpy(a->name, name ? name : "wifi", sizeof(a->name));
	/* Published before the handler can run: free_irq finds it. */
	spin_lock_irqsave(&wl_irq_lock, lf);
	a->next = wl_irq_actions;
	wl_irq_actions = a;
	spin_unlock_irqrestore(&wl_irq_lock, lf);
	rc = (request_threaded_irq)(real, handler ? wl_irq_primary : NULL,
				    thread_fn ? wl_irq_thread : NULL, flags,
				    a->name, a);
	if (rc) {
		struct wl_irq_action **pp;

		spin_lock_irqsave(&wl_irq_lock, lf);
		for (pp = &wl_irq_actions; *pp; pp = &(*pp)->next)
			if (*pp == a) {
				*pp = a->next;
				break;
			}
		spin_unlock_irqrestore(&wl_irq_lock, lf);
		wl_kfree(a);
	}
	return rc;
}

const char *wl_free_irq(int irq, void *dev_id)
{
	struct wl_irq_action **pp, *a = NULL;
	unsigned long lf;

	might_sleep();
	spin_lock_irqsave(&wl_irq_lock, lf);
	for (pp = &wl_irq_actions; *pp; pp = &(*pp)->next) {
		if ((*pp)->irq == irq && (*pp)->dev_id == dev_id) {
			a = *pp;
			*pp = a->next;
			break;
		}
	}
	spin_unlock_irqrestore(&wl_irq_lock, lf);
	if (!a) {
		WARN_ONCE(1, "wifi: free_irq(%d): no such handler", irq);
		return NULL;
	}
	/* Waits for running handlers: afterwards nothing uses `a'. */
	(free_irq)(a->real, a);
	wl_kfree(a);
	return dev_id ? "wifi" : NULL;
}

void wl_disable_irq(int irq)
{
	int real = wl_irq_resolve(irq, 0);

	if (real >= 0)
		(disable_irq)(real);
}

void wl_disable_irq_nosync(int irq)
{
	int real = wl_irq_resolve(irq, 0);

	if (real >= 0)
		(disable_irq_nosync)(real);
}

void wl_enable_irq(int irq)
{
	int real = wl_irq_resolve(irq, 0);

	if (real >= 0)
		(enable_irq)(real);
}

void wl_synchronize_irq(int irq)
{
	int real = wl_irq_resolve(irq, 0);

	if (real >= 0)
		(synchronize_irq)(real);
}

struct wl_devm_irq {
	int irq;
	void *dev_id;
};

static void wl_devm_irq_release(struct device *dev, void *res)
{
	struct wl_devm_irq *r = res;

	(void)dev;
	wl_free_irq(r->irq, r->dev_id);
}

static int wl_devm_irq_match(struct device *dev, void *res, void *data)
{
	struct wl_devm_irq *r = res, *want = data;

	(void)dev;
	return r->irq == want->irq && r->dev_id == want->dev_id;
}

int devm_request_threaded_irq(struct device *dev, int irq,
			      irq_handler_fn_t handler,
			      irq_handler_fn_t thread_fn,
			      unsigned long flags, const char *name,
			      void *dev_id)
{
	struct wl_devm_irq *r;
	int rc;

	r = devres_alloc(wl_devm_irq_release, sizeof(*r), GFP_KERNEL);
	if (!r)
		return -ENOMEM;
	rc = wl_request_threaded_irq(irq, handler, thread_fn, flags, name,
				     dev_id);
	if (rc) {
		devres_free(r);
		return rc;
	}
	r->irq = irq;
	r->dev_id = dev_id;
	devres_add(dev, r);
	return 0;
}

void devm_free_irq(struct device *dev, int irq, void *dev_id)
{
	struct wl_devm_irq want = { .irq = irq, .dev_id = dev_id };

	WARN_ON(devres_release(dev, wl_devm_irq_release, wl_devm_irq_match,
			       &want));
}

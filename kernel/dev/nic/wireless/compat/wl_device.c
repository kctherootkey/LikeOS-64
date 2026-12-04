/* LikeOS wireless compat layer -- struct device and managed resources
 * (see wl/device.h), DMA masks and managed DMA memory, buses with
 * driver matching.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include <wl/compat.h>

/* ==========================================================================
 * struct device
 * ========================================================================== */

void device_initialize(struct device *dev)
{
	if (dev->wl_initialised)
		return;
	INIT_LIST_HEAD(&dev->devres_head);
	spinlock_init(&dev->devres_lock, "devres");
	dev->wl_dma_mask = DMA_BIT_MASK(32);
	dev->dma_mask = &dev->wl_dma_mask;
	if (!dev->coherent_dma_mask)
		dev->coherent_dma_mask = DMA_BIT_MASK(32);
	dev->dma_parms = &dev->wl_dma_parms;
	dev->wl_dma_parms.max_segment_size = 0x10000;
	dev->wl_initialised = 1;
}

void wl_device_refcounted(struct device *dev)
{
	device_initialize(dev);
	refcount_set(&dev->wl_ref, 1);
	dev->wl_refcounted = true;
}

/* The last put_device() of a counted device (any sleeping context). */
void wl_device_release(struct device *dev)
{
	might_sleep();
	if (WARN_ON_ONCE(dev->wl_on_bus))
		wl_bus_device_del(dev);
	wl_devres_release_all(dev);
	if (dev->release)
		dev->release(dev);
	else if (dev->type && dev->type->release)
		dev->type->release(dev);
	else
		pr_warn("device %s: no release function, memory kept\n",
			dev_name(dev));
}

int dev_set_name(struct device *dev, const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	wl_vsnprintf(dev->name, sizeof(dev->name), fmt, ap);
	va_end(ap);
	dev->kobj.name = dev->name;
	return 0;
}

const char *dev_name(const struct device *dev)
{
	if (!dev)
		return "(null)";
	if (dev->name[0])
		return dev->name;
	return dev->init_name ? dev->init_name : "(unnamed)";
}

const char *dev_driver_string(const struct device *dev)
{
	if (dev && dev->driver && dev->driver->name)
		return dev->driver->name;
	if (dev && dev->bus && dev->bus->name)
		return dev->bus->name;
	return "";
}

static const char *wl_fw_dev_name(const struct device *dev)
{
	return dev_name(dev);
}

/* ==========================================================================
 * What /sys says about a driver that failed after its probe
 * ========================================================================== */

/* The firmware loads' record of every function (struct pci_dev wl_fw_*). */
static spinlock_t wl_fw_note_lock = SPINLOCK_INIT("wl_fw_note");

/* The PCI function's wrapper `dev' sits on, however deep below it. */
static struct pci_dev *wl_dev_pci(struct device *dev)
{
	while (dev && !dev_is_pci(dev))
		dev = dev->parent;
	return dev ? to_pci_dev(dev) : NULL;
}

/* The nearest driver from `dev' up to its PCI function. */
static const char *wl_dev_drv_name(struct device *dev)
{
	for (; dev; dev = dev->parent) {
		if (dev->driver && dev->driver->name && dev->driver->name[0])
			return dev->driver->name;
		if (dev_is_pci(dev))
			break;
	}
	return "wifi";
}

static void wl_fw_result(struct device *dev, const char *name, int err)
{
	struct pci_dev *pdev = wl_dev_pci(dev);
	unsigned long flags;

	if (!pdev || !name)
		return;
	spin_lock_irqsave(&wl_fw_note_lock, flags);
	if (err) {
		strscpy(pdev->wl_fw_failed, name);
		pdev->wl_fw_err = err;
	} else {
		pdev->wl_fw_failed[0] = 0;
		pdev->wl_fw_err = 0;
		pdev->wl_fw_loaded = true;
	}
	spin_unlock_irqrestore(&wl_fw_note_lock, flags);
}

/* Copy the function's firmware record; returns the failed load's errno
 * (0: none failed since the last success, name empty). */
static int wl_fw_snapshot(struct pci_dev *pdev, char *name, size_t cap,
			  bool *loaded)
{
	unsigned long flags;
	int err;

	spin_lock_irqsave(&wl_fw_note_lock, flags);
	strscpy(name, pdev->wl_fw_failed, cap);
	err = name[0] ? pdev->wl_fw_err : 0;
	if (loaded)
		*loaded = pdev->wl_fw_loaded;
	spin_unlock_irqrestore(&wl_fw_note_lock, flags);
	return err;
}

void wl_pci_fw_note_reset(struct pci_dev *pdev)
{
	unsigned long flags;

	spin_lock_irqsave(&wl_fw_note_lock, flags);
	pdev->wl_fw_failed[0] = 0;
	pdev->wl_fw_err = 0;
	pdev->wl_fw_loaded = false;
	spin_unlock_irqrestore(&wl_fw_note_lock, flags);
}

void wl_pci_note_given_up(struct pci_dev *pdev, const char *driver)
{
	char name[sizeof(pdev->wl_fw_failed)], text[160];
	bool loaded;
	int err;

	if (!pdev || !pdev->native)
		return;
	err = wl_fw_snapshot(pdev, name, sizeof(name), &loaded);
	if (err) {
		snprintf(text, sizeof(text),
			 "the driver gave the device up: firmware file %s %s",
			 name, err == -ENOENT ? "was not found" :
						"could not be loaded");
	} else if (loaded) {
		err = -EIO;
		strscpy(text, "the driver gave the device up: its firmware did not start or stopped");
	} else {
		err = -ENODEV;
		strscpy(text, "the driver gave the device up while starting it");
	}
	(void)sysfs_pci_set_driver_error(pdev->native, driver, err, text);
}

void wl_dev_driver_error(struct device *dev, int err, const char *text)
{
	struct pci_dev *pdev = wl_dev_pci(dev);

	if (pdev && pdev->native && text)
		(void)sysfs_pci_set_driver_error(pdev->native,
						 wl_dev_drv_name(dev), err,
						 text);
}

void wl_dev_driver_error_fw(struct device *dev, int err, const char *text)
{
	struct pci_dev *pdev = wl_dev_pci(dev);
	char name[sizeof(pdev->wl_fw_failed)], line[160];

	if (!pdev || !pdev->native || !text)
		return;
	if (err == -ENOENT && wl_fw_snapshot(pdev, name, sizeof(name), NULL)) {
		snprintf(line, sizeof(line),
			 "%s: firmware file %s was not found", text, name);
		text = line;
	}
	(void)sysfs_pci_set_driver_error(pdev->native, wl_dev_drv_name(dev),
					 err, text);
}

void wl_dev_driver_error_clear(struct device *dev, const char *text)
{
	struct pci_dev *pdev = wl_dev_pci(dev);

	if (pdev && pdev->native && text)
		(void)sysfs_pci_clear_driver_error_prefix(pdev->native,
							  wl_dev_drv_name(dev),
							  text);
}

/* Let the firmware loader name devices in its messages and tell the
 * outcome of its loads. */
void wl_device_init(void)
{
	firmware_dev_name_hook = wl_fw_dev_name;
	firmware_result_hook = wl_fw_result;
}

int wl_device_add(struct device *dev)
{
	device_initialize(dev);
	if (!dev->name[0] && dev->init_name)
		dev_set_name(dev, "%s", dev->init_name);
	/* a device on a bus with drivers: bind it (wl_bus.c) */
	if (dev->bus)
		return wl_bus_device_add(dev);
	return 0;
}

int wl_device_register(struct device *dev)
{
	device_initialize(dev);
	return device_add(dev);
}

void wl_device_del(struct device *dev)
{
	if (dev->wl_on_bus)
		wl_bus_device_del(dev);
	wl_devres_release_all(dev);
}

void wl_device_unregister(struct device *dev)
{
	device_del(dev);
	if (dev->release)
		dev->release(dev);
	else if (dev->type && dev->type->release)
		dev->type->release(dev);
}

struct wl_simple_device {
	struct device dev;
	const struct class *cls;
	struct wl_simple_device *next;
};
static struct wl_simple_device *wl_simple_devices;
static DEFINE_MUTEX(wl_simple_lock);

struct device *device_create(const struct class *cls, struct device *parent,
			     u32 devt, void *drvdata, const char *fmt, ...)
{
	struct wl_simple_device *sd;
	va_list ap;

	sd = wl_kmalloc(sizeof(*sd), GFP_KERNEL | __GFP_ZERO);
	if (!sd)
		return ERR_PTR(-ENOMEM);
	device_initialize(&sd->dev);
	sd->dev.parent = parent;
	sd->dev.devt = devt;
	sd->dev.class = cls;
	sd->dev.driver_data = drvdata;
	va_start(ap, fmt);
	wl_vsnprintf(sd->dev.name, sizeof(sd->dev.name), fmt, ap);
	va_end(ap);
	sd->cls = cls;
	mutex_lock(&wl_simple_lock);
	sd->next = wl_simple_devices;
	wl_simple_devices = sd;
	mutex_unlock(&wl_simple_lock);
	return &sd->dev;
}

void device_destroy(const struct class *cls, u32 devt)
{
	struct wl_simple_device **pp, *sd = NULL;

	mutex_lock(&wl_simple_lock);
	for (pp = &wl_simple_devices; *pp; pp = &(*pp)->next) {
		if ((*pp)->cls == cls && (*pp)->dev.devt == devt) {
			sd = *pp;
			*pp = sd->next;
			break;
		}
	}
	mutex_unlock(&wl_simple_lock);
	if (sd) {
		wl_devres_release_all(&sd->dev);
		wl_kfree(sd);
	}
}

struct class *class_create(const char *name)
{
	struct class *c = wl_kmalloc(sizeof(*c), GFP_KERNEL | __GFP_ZERO);

	if (!c)
		return ERR_PTR(-ENOMEM);
	c->name = name;
	return c;
}

void class_destroy(const struct class *cls)
{
	if (!IS_ERR_OR_NULL(cls))
		wl_kfree(cls);
}

/* ==========================================================================
 * Managed resources
 * ========================================================================== */

#define WL_DEVRES_MAGIC 0x44455652u /* "DEVR" */

struct wl_devres {
	struct list_head node;
	dr_release_t release;
	size_t size;
	u32 magic;
	u32 added;
	/* data follows, 16-aligned */
	u8 data[] __aligned(16);
};

static struct wl_devres *wl_devres_of(const void *res)
{
	struct wl_devres *dr = (struct wl_devres *)((u8 *)res -
						    offsetof(struct wl_devres, data));

	if (WARN_ON(dr->magic != WL_DEVRES_MAGIC))
		return NULL;
	return dr;
}

void *devres_alloc(dr_release_t release, size_t size, gfp_t gfp)
{
	struct wl_devres *dr;

	if (size > (64UL << 20))
		return NULL;
	dr = wl_kmalloc(sizeof(*dr) + size, gfp | __GFP_ZERO);
	if (!dr)
		return NULL;
	INIT_LIST_HEAD(&dr->node);
	dr->release = release;
	dr->size = size;
	dr->magic = WL_DEVRES_MAGIC;
	return dr->data;
}

size_t wl_devres_size(const void *res)
{
	struct wl_devres *dr = wl_devres_of(res);

	return dr ? dr->size : 0;
}

void devres_free(void *res)
{
	struct wl_devres *dr;

	if (!res)
		return;
	dr = wl_devres_of(res);
	if (!dr)
		return;
	WARN_ON(dr->added);
	dr->magic = 0;
	wl_kfree(dr);
}

void devres_add(struct device *dev, void *res)
{
	struct wl_devres *dr = wl_devres_of(res);
	unsigned long flags;

	if (!dr)
		return;
	device_initialize(dev);
	spin_lock_irqsave(&dev->devres_lock, flags);
	list_add(&dr->node, &dev->devres_head); /* newest first */
	dr->added = 1;
	spin_unlock_irqrestore(&dev->devres_lock, flags);
}

static struct wl_devres *wl_devres_find_locked(struct device *dev,
					       dr_release_t release,
					       dr_match_t match,
					       void *match_data)
{
	struct wl_devres *dr;

	list_for_each_entry(dr, &dev->devres_head, node) {
		if (dr->release != release)
			continue;
		if (match && !match(dev, dr->data, match_data))
			continue;
		return dr;
	}
	return NULL;
}

void *devres_find(struct device *dev, dr_release_t release, dr_match_t match,
		  void *match_data)
{
	struct wl_devres *dr;
	unsigned long flags;

	if (!dev->wl_initialised)
		return NULL;
	spin_lock_irqsave(&dev->devres_lock, flags);
	dr = wl_devres_find_locked(dev, release, match, match_data);
	spin_unlock_irqrestore(&dev->devres_lock, flags);
	return dr ? dr->data : NULL;
}

static struct wl_devres *wl_devres_remove(struct device *dev,
					  dr_release_t release,
					  dr_match_t match, void *match_data)
{
	struct wl_devres *dr;
	unsigned long flags;

	if (!dev->wl_initialised)
		return NULL;
	spin_lock_irqsave(&dev->devres_lock, flags);
	dr = wl_devres_find_locked(dev, release, match, match_data);
	if (dr) {
		list_del_init(&dr->node);
		dr->added = 0;
	}
	spin_unlock_irqrestore(&dev->devres_lock, flags);
	return dr;
}

int devres_destroy(struct device *dev, dr_release_t release, dr_match_t match,
		   void *match_data)
{
	struct wl_devres *dr = wl_devres_remove(dev, release, match,
						match_data);

	if (!dr)
		return -ENOENT;
	devres_free(dr->data);
	return 0;
}

int devres_release(struct device *dev, dr_release_t release,
		   dr_match_t match, void *match_data)
{
	struct wl_devres *dr = wl_devres_remove(dev, release, match,
						match_data);

	if (!dr)
		return -ENOENT;
	dr->release(dev, dr->data);
	devres_free(dr->data);
	return 0;
}

void wl_devres_release_all(struct device *dev)
{
	if (!dev->wl_initialised)
		return;
	might_sleep();
	for (;;) {
		struct wl_devres *dr = NULL;
		unsigned long flags;

		/* One at a time, newest first: a release may add or remove
		 * resources of its own. */
		spin_lock_irqsave(&dev->devres_lock, flags);
		if (!list_empty(&dev->devres_head)) {
			dr = list_first_entry(&dev->devres_head,
					      struct wl_devres, node);
			list_del_init(&dr->node);
			dr->added = 0;
		}
		spin_unlock_irqrestore(&dev->devres_lock, flags);
		if (!dr)
			break;
		dr->release(dev, dr->data);
		devres_free(dr->data);
	}
}

struct wl_devm_action {
	void (*action)(void *);
	void *data;
};

static void wl_devm_action_release(struct device *dev, void *res)
{
	struct wl_devm_action *a = res;

	(void)dev;
	a->action(a->data);
}

static int wl_devm_action_match(struct device *dev, void *res, void *p)
{
	struct wl_devm_action *a = res, *want = p;

	(void)dev;
	return a->action == want->action && a->data == want->data;
}

int devm_add_action(struct device *dev, void (*action)(void *), void *data)
{
	struct wl_devm_action *a;

	a = devres_alloc(wl_devm_action_release, sizeof(*a), GFP_KERNEL);
	if (!a)
		return -ENOMEM;
	a->action = action;
	a->data = data;
	devres_add(dev, a);
	return 0;
}

int devm_add_action_or_reset(struct device *dev, void (*action)(void *),
			     void *data)
{
	int rc = devm_add_action(dev, action, data);

	if (rc)
		action(data);
	return rc;
}

void devm_remove_action(struct device *dev, void (*action)(void *), void *data)
{
	struct wl_devm_action want = { .action = action, .data = data };

	WARN_ON(devres_destroy(dev, wl_devm_action_release,
			       wl_devm_action_match, &want));
}

void devm_release_action(struct device *dev, void (*action)(void *),
			 void *data)
{
	struct wl_devm_action want = { .action = action, .data = data };

	WARN_ON(devres_release(dev, wl_devm_action_release,
			       wl_devm_action_match, &want));
}

/* ==========================================================================
 * DMA masks and managed DMA memory
 * ========================================================================== */

int wl_dma_set_mask(struct device *dev, u64 mask)
{
	if (!dev)
		return -EIO;
	device_initialize(dev);
	/* Every mask down to 24 bits can be honoured (memory is found below
	 * the mask or the mapping bounces). */
	if (mask < DMA_BIT_MASK(24))
		return -EIO;
	*dev->dma_mask = mask;
	if (dev->wl_pci)
		dev->wl_pci->dma_mask = mask;
	return 0;
}

int wl_dma_set_coherent_mask(struct device *dev, u64 mask)
{
	if (!dev)
		return -EIO;
	device_initialize(dev);
	if (mask < DMA_BIT_MASK(24))
		return -EIO;
	dev->coherent_dma_mask = mask;
	return 0;
}

struct wl_dmam_res {
	size_t size;
	void *vaddr;
	dma_addr_t handle;
};

static void wl_dmam_release(struct device *dev, void *res)
{
	struct wl_dmam_res *r = res;

	(void)dev;
	kdma_free_coherent(r->size, r->vaddr, r->handle);
}

static int wl_dmam_match(struct device *dev, void *res, void *data)
{
	(void)dev;
	return ((struct wl_dmam_res *)res)->vaddr == data;
}

void *dmam_alloc_coherent(struct device *dev, size_t size, dma_addr_t *handle,
			  gfp_t gfp)
{
	struct wl_dmam_res *r;
	void *vaddr;

	r = devres_alloc(wl_dmam_release, sizeof(*r), gfp);
	if (!r)
		return NULL;
	vaddr = dma_alloc_coherent(dev, size, handle, gfp);
	if (!vaddr) {
		devres_free(r);
		return NULL;
	}
	r->size = size;
	r->vaddr = vaddr;
	r->handle = *handle;
	devres_add(dev, r);
	return vaddr;
}

void dmam_free_coherent(struct device *dev, size_t size, void *vaddr,
			dma_addr_t handle)
{
	(void)size;
	(void)handle;
	WARN_ON(devres_release(dev, wl_dmam_release, wl_dmam_match, vaddr));
}

static void wl_dmam_pool_release(struct device *dev, void *res)
{
	(void)dev;
	kdma_pool_destroy(*(struct dma_pool **)res);
}

struct dma_pool *dmam_pool_create(const char *name, struct device *dev,
				  size_t size, size_t align, size_t boundary)
{
	struct dma_pool **ptr, *pool;

	ptr = devres_alloc(wl_dmam_pool_release, sizeof(*ptr), GFP_KERNEL);
	if (!ptr)
		return NULL;
	pool = dma_pool_create(name, dev, size, align, boundary);
	if (!pool) {
		devres_free(ptr);
		return NULL;
	}
	*ptr = pool;
	devres_add(dev, ptr);
	return pool;
}

/* ==========================================================================
 * Buses with driver matching
 * ========================================================================== */

/* Buses with driver matching.
 *
 * The Broadcom on-chip backplanes (ssb, bcma) are buses in the device
 * model sense: the PCI host driver of a card registers one device per
 * backplane core, the wireless driver (b43) registers a driver for the
 * 802.11 core, and the bus binds the two by its match() rule.  This file
 * gives the conventional bus/driver/device calls that behaviour:
 *
 *   bus_register()/bus_unregister()   the bus is known (a small table)
 *   driver_register()                 bind to every unbound matching device
 *   device_add() with dev->bus set    bind to the first matching driver
 *   device_del()/driver_unregister()  unbind (remove, managed resources)
 *   device_release_driver()/device_reprobe()  unbind / unbind + bind again
 *
 * Binding: match(dev, drv) > 0 selects the driver; then the bus's probe()
 * (or the driver's own probe()) runs with dev->driver set.  A failing
 * probe leaves the device unbound, releases its managed resources and is
 * logged unless it said "not mine" (-ENODEV/-ENXIO); the next driver is
 * tried.  Unbinding calls the bus's remove() (or the driver's), releases
 * the managed resources and clears driver and driver data.
 *
 * Locking: one mutex for all buses, held across probe and remove (they
 * may sleep).  A bus driver's probe or remove must therefore not add or
 * remove devices or drivers of a bus (none of the users does; the PCI
 * host drivers register their bus devices from their PCI probe, outside
 * this lock).  Never called from atomic context.
 *
 */

#define WL_MAX_BUSES 8

static DEFINE_MUTEX(wl_bus_mutex);
static LIST_HEAD(wl_bus_devices);
static LIST_HEAD(wl_bus_drivers);
static const struct bus_type *wl_buses[WL_MAX_BUSES];

static bool wl_bus_known(const struct bus_type *bus)
{
	int i;

	lockdep_assert_held(&wl_bus_mutex);
	if (!bus)
		return false;
	for (i = 0; i < WL_MAX_BUSES; i++)
		if (wl_buses[i] == bus)
			return true;
	return false;
}

int wl_bus_register(const struct bus_type *bus)
{
	int i, rc = -ENOSPC;

	might_sleep();
	if (!bus)
		return -EINVAL;
	mutex_lock(&wl_bus_mutex);
	if (wl_bus_known(bus)) {
		rc = -EBUSY;
		goto out;
	}
	for (i = 0; i < WL_MAX_BUSES; i++) {
		if (!wl_buses[i]) {
			wl_buses[i] = bus;
			rc = 0;
			break;
		}
	}
out:
	mutex_unlock(&wl_bus_mutex);
	if (rc)
		pr_err("bus %s: cannot register (%d)\n", bus->name, rc);
	return rc;
}

void wl_bus_unregister(const struct bus_type *bus)
{
	struct device_driver *drv;
	struct device *dev;
	int i;

	might_sleep();
	mutex_lock(&wl_bus_mutex);
	/* devices and drivers go first; a leftover keeps its entry and is
	 * no longer matched */
	list_for_each_entry(dev, &wl_bus_devices, wl_bus_node)
		WARN_ON_ONCE(dev->bus == bus);
	list_for_each_entry(drv, &wl_bus_drivers, wl_bus_node)
		WARN_ON_ONCE(drv->bus == bus);
	for (i = 0; i < WL_MAX_BUSES; i++)
		if (wl_buses[i] == bus)
			wl_buses[i] = NULL;
	mutex_unlock(&wl_bus_mutex);
}

/* 1 = bound, 0 = no match, < 0 = the probe failed */
static int wl_bus_try_bind(struct device *dev, struct device_driver *drv)
{
	const struct bus_type *bus = dev->bus;
	int rc;

	lockdep_assert_held(&wl_bus_mutex);
	if (dev->driver || drv->bus != bus || !wl_bus_known(bus))
		return 0;
	if (bus->match) {
		rc = bus->match(dev, drv);
		if (rc <= 0)
			return 0;
	}
	dev->driver = drv;
	if (bus->probe)
		rc = bus->probe(dev);
	else if (drv->probe)
		rc = drv->probe(dev);
	else
		rc = 0;
	if (rc) {
		dev->driver = NULL;
		wl_devres_release_all(dev);
		dev_set_drvdata(dev, NULL);
		if (rc != -ENODEV && rc != -ENXIO)
			dev_warn(dev, "probe of %s failed with error %d\n",
				 drv->name ? drv->name : "?", rc);
		return rc;
	}
	return 1;
}

static void wl_bus_attach(struct device *dev)
{
	struct device_driver *drv;

	lockdep_assert_held(&wl_bus_mutex);
	list_for_each_entry(drv, &wl_bus_drivers, wl_bus_node)
		if (wl_bus_try_bind(dev, drv) == 1)
			return;
}

static void wl_bus_unbind(struct device *dev)
{
	struct device_driver *drv = dev->driver;
	const struct bus_type *bus = dev->bus;

	lockdep_assert_held(&wl_bus_mutex);
	if (!drv)
		return;
	if (bus && bus->remove)
		bus->remove(dev);
	else if (drv->remove)
		drv->remove(dev);
	wl_devres_release_all(dev);
	dev->driver = NULL;
	dev_set_drvdata(dev, NULL);
}

int wl_bus_device_add(struct device *dev)
{
	might_sleep();
	mutex_lock(&wl_bus_mutex);
	if (dev->wl_on_bus || !wl_bus_known(dev->bus)) {
		mutex_unlock(&wl_bus_mutex);
		return dev->wl_on_bus ? -EEXIST : -EINVAL;
	}
	list_add_tail(&dev->wl_bus_node, &wl_bus_devices);
	dev->wl_on_bus = true;
	wl_bus_attach(dev);
	mutex_unlock(&wl_bus_mutex);
	return 0;
}

void wl_bus_device_del(struct device *dev)
{
	might_sleep();
	mutex_lock(&wl_bus_mutex);
	if (dev->wl_on_bus) {
		wl_bus_unbind(dev);
		list_del(&dev->wl_bus_node);
		dev->wl_on_bus = false;
	}
	mutex_unlock(&wl_bus_mutex);
}

int wl_driver_register(struct device_driver *drv)
{
	struct device *dev;

	might_sleep();
	mutex_lock(&wl_bus_mutex);
	if (drv->wl_on_bus || !wl_bus_known(drv->bus)) {
		mutex_unlock(&wl_bus_mutex);
		pr_err("driver %s: bus not registered\n",
		       drv->name ? drv->name : "?");
		return drv->wl_on_bus ? -EEXIST : -EINVAL;
	}
	list_add_tail(&drv->wl_bus_node, &wl_bus_drivers);
	drv->wl_on_bus = true;
	list_for_each_entry(dev, &wl_bus_devices, wl_bus_node)
		wl_bus_try_bind(dev, drv);
	mutex_unlock(&wl_bus_mutex);
	return 0;
}

void wl_driver_unregister(struct device_driver *drv)
{
	struct device *dev;

	might_sleep();
	mutex_lock(&wl_bus_mutex);
	if (drv->wl_on_bus) {
		list_for_each_entry(dev, &wl_bus_devices, wl_bus_node)
			if (dev->driver == drv)
				wl_bus_unbind(dev);
		list_del(&drv->wl_bus_node);
		drv->wl_on_bus = false;
	}
	mutex_unlock(&wl_bus_mutex);
}

int device_for_each_child(struct device *parent, void *data,
			  int (*fn)(struct device *dev, void *data))
{
	struct device **kids = NULL;
	struct device *dev;
	int n = 0, i, rc = 0;

	might_sleep();
	if (!parent)
		return 0;
	mutex_lock(&wl_bus_mutex);
	list_for_each_entry(dev, &wl_bus_devices, wl_bus_node)
		if (dev->parent == parent)
			n++;
	if (n) {
		kids = kmalloc_array(n, sizeof(*kids), GFP_KERNEL);
		if (!kids) {
			mutex_unlock(&wl_bus_mutex);
			return -ENOMEM;
		}
		i = 0;
		list_for_each_entry(dev, &wl_bus_devices, wl_bus_node)
			if (dev->parent == parent && i < n)
				kids[i++] = get_device(dev);
		n = i;
	}
	mutex_unlock(&wl_bus_mutex);
	for (i = 0; i < n; i++) {
		/* A device without a use count may be gone after fn: its
		 * hold is dropped only when it has one. */
		bool counted = kids[i]->wl_refcounted;

		if (!rc)
			rc = fn(kids[i], data);
		if (counted)
			put_device(kids[i]);
	}
	kfree(kids);
	return rc;
}

void wl_bus_release_driver(struct device *dev)
{
	might_sleep();
	mutex_lock(&wl_bus_mutex);
	if (dev->wl_on_bus)
		wl_bus_unbind(dev);
	mutex_unlock(&wl_bus_mutex);
}

int wl_bus_reprobe(struct device *dev)
{
	int rc = -ENODEV;

	might_sleep();
	mutex_lock(&wl_bus_mutex);
	if (dev->wl_on_bus) {
		wl_bus_unbind(dev);
		wl_bus_attach(dev);
		if (dev->driver)
			rc = 0;
	}
	mutex_unlock(&wl_bus_mutex);
	return rc;
}

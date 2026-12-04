/* LikeOS wireless compat layer -- the device model subset drivers use:
 * struct device, managed resources (devres), driver and power-management
 * descriptors, runtime PM (always active), wake-up flags, platform
 * devices, firmware nodes (none), resources (device.h, devres, pm.h,
 * pm_runtime.h, pm_wakeup.h, ioport.h, of.h, property.h,
 * platform_device.h).
 *
 * A struct device here is a name, a parent, driver data, DMA masks and a
 * devres list.  Managed resources are released last-allocated-first when
 * the driver is unbound or its probe fails (wl_devres_release_all).
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef WL_DEVICE_H
#define WL_DEVICE_H

#include <wl/types.h>
#include <wl/list.h>
#include <wl/spinlock.h>
#include <wl/slab.h>
#include <wl/printk.h>

struct device;
struct device_driver;
struct device_node;
struct fwnode_handle;

/* ---- power management descriptors ---- */
typedef struct pm_message {
	int event;
} pm_message_t;
#define PM_EVENT_SUSPEND 0x0002
#define PM_EVENT_FREEZE 0x0001
#define PMSG_SUSPEND ((struct pm_message){ .event = PM_EVENT_SUSPEND })
struct dev_pm_ops {
	int (*prepare)(struct device *dev);
	void (*complete)(struct device *dev);
	int (*suspend)(struct device *dev);
	int (*resume)(struct device *dev);
	int (*freeze)(struct device *dev);
	int (*thaw)(struct device *dev);
	int (*poweroff)(struct device *dev);
	int (*restore)(struct device *dev);
	int (*suspend_late)(struct device *dev);
	int (*resume_early)(struct device *dev);
	int (*suspend_noirq)(struct device *dev);
	int (*resume_noirq)(struct device *dev);
	int (*freeze_noirq)(struct device *dev);
	int (*thaw_noirq)(struct device *dev);
	int (*poweroff_noirq)(struct device *dev);
	int (*restore_noirq)(struct device *dev);
	int (*runtime_suspend)(struct device *dev);
	int (*runtime_resume)(struct device *dev);
	int (*runtime_idle)(struct device *dev);
};
#ifdef WL_NO_PM_SLEEP
/* A driver built without system sleep support gets no sleep callbacks
 * from the SET_ forms (as they build without CONFIG_PM_SLEEP: empty);
 * the functions stay referenced, so no unused-function warnings. */
#define SET_SYSTEM_SLEEP_PM_OPS(s, r)                                    \
	.suspend = 0 ? (s) : NULL, .resume = 0 ? (r) : NULL,             \
	.freeze = 0 ? (s) : NULL, .thaw = 0 ? (r) : NULL,                \
	.poweroff = 0 ? (s) : NULL, .restore = 0 ? (r) : NULL,
#else
#define SET_SYSTEM_SLEEP_PM_OPS(s, r)                                    \
	.suspend = (s), .resume = (r), .freeze = (s), .thaw = (r),       \
	.poweroff = (s), .restore = (r),
#endif
#define SYSTEM_SLEEP_PM_OPS(s, r) SET_SYSTEM_SLEEP_PM_OPS(s, r)
#ifdef WL_NO_PM_SLEEP
#define SET_LATE_SYSTEM_SLEEP_PM_OPS(s, r)                               \
	.suspend_late = 0 ? (s) : NULL, .resume_early = 0 ? (r) : NULL,
#else
#define SET_LATE_SYSTEM_SLEEP_PM_OPS(s, r)                               \
	.suspend_late = (s), .resume_early = (r),
#endif
#define LATE_SYSTEM_SLEEP_PM_OPS(s, r) SET_LATE_SYSTEM_SLEEP_PM_OPS(s, r)
#define SET_NOIRQ_SYSTEM_SLEEP_PM_OPS(s, r)                              \
	.suspend_noirq = (s), .resume_noirq = (r), .freeze_noirq = (s),  \
	.thaw_noirq = (r), .poweroff_noirq = (s), .restore_noirq = (r),
#define NOIRQ_SYSTEM_SLEEP_PM_OPS(s, r) SET_NOIRQ_SYSTEM_SLEEP_PM_OPS(s, r)
#define SET_RUNTIME_PM_OPS(s, r, i)                                      \
	.runtime_suspend = (s), .runtime_resume = (r), .runtime_idle = (i),
#define RUNTIME_PM_OPS(s, r, i) SET_RUNTIME_PM_OPS(s, r, i)
#define SIMPLE_DEV_PM_OPS(name, s, r)                                    \
	const struct dev_pm_ops __maybe_unused name = {                  \
		SET_SYSTEM_SLEEP_PM_OPS(s, r) }
#define DEFINE_SIMPLE_DEV_PM_OPS(name, s, r) SIMPLE_DEV_PM_OPS(name, s, r)
#define DEFINE_RUNTIME_DEV_PM_OPS(name, s, r, i)                         \
	const struct dev_pm_ops name = { SET_RUNTIME_PM_OPS(s, r, i) }
#define pm_ptr(p) (p)
/* A driver built without system sleep support (WL_NO_PM_SLEEP in its
 * configuration) gets no suspend/resume callbacks: the PCI core then
 * leaves its device alone at suspend. */
#ifdef WL_NO_PM_SLEEP
#define pm_sleep_ptr(p) (0 ? (p) : NULL)
#else
#define pm_sleep_ptr(p) (p)
#endif

struct dev_pm_info {
	bool can_wakeup;
	bool should_wakeup;
	bool runtime_auto;
	int usage_count;
	int runtime_status;
};
#define RPM_ACTIVE 0
#define RPM_SUSPENDED 2

/* ---- objects named in sysfs (no sysfs here) ---- */
struct kobject {
	const char *name;
	struct kobject *parent;
};
struct kobj_uevent_env {
	int envp_idx;
};
/* no uevents here: bus uevent callbacks are never called */
static inline __printf(2, 3) int add_uevent_var(struct kobj_uevent_env *env,
						const char *fmt, ...)
{
	(void)env;
	(void)fmt;
	return 0;
}
enum kobject_action {
	KOBJ_ADD,
	KOBJ_REMOVE,
	KOBJ_CHANGE,
	KOBJ_MOVE,
	KOBJ_ONLINE,
	KOBJ_OFFLINE,
	KOBJ_BIND,
	KOBJ_UNBIND,
};
#define kobject_uevent(k, a) ((void)(k), 0)
#define kobject_uevent_env(k, a, e) ({ (void)(k); (void)(e); 0; })
#define kobject_name(k) ((k)->name)

/* A bus with drivers bound by matching (the Broadcom backplanes ssb and
 * bcma; see wl_device.c).  Devices with dev->bus set are bound to the
 * drivers of the same bus at device_add()/driver_register(). */
struct bus_type {
	const char *name;
	const char *dev_name; /* not used for naming here */
	const struct attribute_group **dev_groups;
	int (*match)(struct device *dev, const struct device_driver *drv);
	int (*uevent)(const struct device *dev, struct kobj_uevent_env *env);
	int (*probe)(struct device *dev);
	void (*remove)(struct device *dev);
	void (*shutdown)(struct device *dev);
	int (*suspend)(struct device *dev, pm_message_t state);
	int (*resume)(struct device *dev);
	const struct dev_pm_ops *pm;
};
struct device_type {
	const char *name;
	void (*release)(struct device *dev);
};
struct class {
	const char *name;
};
struct device_dma_parameters {
	unsigned int max_segment_size;
	unsigned long segment_boundary_mask;
};

struct device_driver {
	const char *name;
	const struct bus_type *bus;
	struct module *owner;
	const char *mod_name;
	bool suppress_bind_attrs;
	int probe_type;
	const struct of_device_id *of_match_table;
	const struct acpi_device_id *acpi_match_table;
	int (*probe)(struct device *dev);
	int (*remove)(struct device *dev);
	void (*shutdown)(struct device *dev);
	const struct dev_pm_ops *pm;
	const struct attribute_group **groups;
	const struct attribute_group **dev_groups;
	bool async_probe;
	void (*coredump)(struct device *dev); /* never called here */
	/* on its bus's driver list (wl_device.c) */
	struct list_head wl_bus_node;
	bool wl_on_bus;
};
#define PROBE_DEFAULT_STRATEGY 0
#define PROBE_PREFER_ASYNCHRONOUS 1
#define PROBE_FORCE_SYNCHRONOUS 2

struct pci_device;

struct device {
	struct device *parent;
	const char *init_name;
	char name[48];
	void *driver_data;
	void *platform_data;
	u64 *dma_mask;
	u64 coherent_dma_mask;
	u64 wl_dma_mask; /* what dma_mask points at */
	u64 bus_dma_limit;
	struct device_dma_parameters *dma_parms;
	struct device_dma_parameters wl_dma_parms;
	/* Managed resources, newest first. */
	struct list_head devres_head;
	spinlock_t devres_lock;
	const struct bus_type *bus;
	struct device_driver *driver;
	const struct device_type *type;
	const struct class *class;
	struct device_node *of_node;
	struct fwnode_handle *fwnode;
	struct dev_pm_info power;
	struct kobject kobj;
	void (*release)(struct device *dev);
	const struct attribute_group **groups;
	u32 id;
	u32 devt;
	bool dma_coherent;
	bool wl_initialised;
	/* The PCI function behind it (NULL for other devices). */
	pci_device_t *wl_pci;
	/* Its ACPI companion's handle, NULL when firmware describes none. */
	void *wl_acpi_handle;
	/* on its bus's device list (wl_device.c) */
	struct list_head wl_bus_node;
	bool wl_on_bus;
	/* Use count (get_device/put_device), honoured only for devices whose
	 * owner opted in with wl_device_refcounted(): the last put_device()
	 * then releases the managed resources and calls the release
	 * callback (dev->release, else type->release).  Other devices keep
	 * the no-op get/put of this layer (their owners free them). */
	refcount_t wl_ref;
	bool wl_refcounted;
};

/* Name devices in the firmware loader's messages and keep the firmware
 * loads' outcome per PCI function (wl_late_init). */
void wl_device_init(void);
/* What /sys/bus/pci/devices/<slot>/driver_error says about a driver that
 * failed after its probe returned (async firmware, start work, interface
 * up, restart): recorded on the PCI function `dev' sits on, however deep
 * below it, under the name of the nearest driver on the way (the device's
 * own, else its parents' up to the function's); nothing for a device not
 * on a PCI function.  wl_dev_driver_error_fw() adds the name of the
 * firmware file that could not be loaded, when `err' is -ENOENT and a
 * load of one failed for the function with no successful load since.
 * wl_dev_driver_error_clear() takes back that driver's line if its text
 * starts with `text'.  Any context that may take a spinlock. */
void wl_dev_driver_error(struct device *dev, int err, const char *text);
void wl_dev_driver_error_fw(struct device *dev, int err, const char *text);
void wl_dev_driver_error_clear(struct device *dev, const char *text);
/* Set up an embedded struct device (devres list, DMA mask 32-bit). */
void device_initialize(struct device *dev);
int dev_set_name(struct device *dev, const char *fmt, ...) __printf(2, 3);
const char *dev_name(const struct device *dev);
const char *dev_driver_string(const struct device *dev);
static inline void *dev_get_drvdata(const struct device *dev)
{
	return dev->driver_data;
}
static inline void dev_set_drvdata(struct device *dev, void *data)
{
	dev->driver_data = data;
}
/* Opt in to the use count (after device_initialize; count = 1). */
void wl_device_refcounted(struct device *dev);
void wl_device_release(struct device *dev);
static inline struct device *get_device(struct device *dev)
{
	if (dev && dev->wl_refcounted)
		refcount_inc(&dev->wl_ref);
	return dev;
}
static inline void put_device(struct device *dev)
{
	if (dev && dev->wl_refcounted &&
	    refcount_dec_and_test(&dev->wl_ref))
		wl_device_release(dev);
}
/* Call fn for every child of parent that is on a bus (device_add with
 * dev->bus set), with a hold on each, without any lock held: fn may
 * remove the device.  Stops at the first nonzero return (returned). */
int device_for_each_child(struct device *parent, void *data,
			  int (*fn)(struct device *dev, void *data));
/* (wl_ names: the LikeOS device filesystem has its own device_register.) */
int wl_device_add(struct device *dev);
void wl_device_del(struct device *dev);
int wl_device_register(struct device *dev);
void wl_device_unregister(struct device *dev);
#define device_add(dev) wl_device_add(dev)
#define device_del(dev) wl_device_del(dev)
#define device_register(dev) wl_device_register(dev)
#define device_unregister(dev) wl_device_unregister(dev)
/* Buses with driver matching (wl_device.c).  device_add() of a device with
 * dev->bus set binds it to a matching driver of that bus; driver_register()
 * binds the driver to every unbound matching device.  Probe and remove run
 * with the bus mutex held: a bus driver's probe/remove must not add or
 * remove devices or drivers of a bus.  May sleep. */
int wl_bus_register(const struct bus_type *bus);
void wl_bus_unregister(const struct bus_type *bus);
int wl_driver_register(struct device_driver *drv);
void wl_driver_unregister(struct device_driver *drv);
int wl_bus_device_add(struct device *dev);
void wl_bus_device_del(struct device *dev);
void wl_bus_release_driver(struct device *dev);
int wl_bus_reprobe(struct device *dev);
#define bus_register(bus) wl_bus_register(bus)
#define bus_unregister(bus) wl_bus_unregister(bus)
#define driver_register(drv) wl_driver_register(drv)
#define driver_unregister(drv) wl_driver_unregister(drv)
struct device *device_create(const struct class *cls, struct device *parent,
			     u32 devt, void *drvdata, const char *fmt, ...)
	__printf(5, 6);
void device_destroy(const struct class *cls, u32 devt);
struct class *class_create(const char *name);
void class_destroy(const struct class *cls);
/* statically defined classes: nothing to register */
#define class_register(cls) ((void)(cls), 0)
#define class_unregister(cls) do { (void)(cls); } while (0)
/* a device created with device_create() for a driver: the binding is the
 * driver pointer the caller stored in dev->driver */
#define device_bind_driver(dev) ((void)(dev), 0)
#define device_is_registered(dev) ((dev)->wl_initialised)
static inline bool device_is_bound(struct device *dev)
{
	return dev->driver != NULL;
}
#define device_lock(dev) do { (void)(dev); } while (0)
#define device_unlock(dev) do { (void)(dev); } while (0)
#define device_lock_assert(dev) do { (void)(dev); } while (0)
/* Unbind the driver of `dev' (its remove() runs).  May sleep; not from
 * the driver's own probe or remove. */
void device_release_driver(struct device *dev);
/* Unbind and bind the matching driver again: 0, or -ENODEV when no
 * driver took the device.  May sleep; not from the driver's probe or
 * remove. */
int device_reprobe(struct device *dev);
#define dev_to_node_wl(dev) NUMA_NO_NODE
#define dev_is_pci(dev) ((dev) && (dev)->wl_pci != NULL)

/* ---- wake-up (no system sleep here: flags only) ---- */
static inline int device_init_wakeup(struct device *dev, bool enable)
{
	dev->power.can_wakeup = enable;
	dev->power.should_wakeup = enable;
	return 0;
}
static inline void device_set_wakeup_capable(struct device *dev, bool c)
{
	dev->power.can_wakeup = c;
}
static inline int device_set_wakeup_enable(struct device *dev, bool e)
{
	dev->power.should_wakeup = e;
	return 0;
}
#define device_wakeup_enable(dev) device_set_wakeup_enable(dev, 1)
#define device_wakeup_disable(dev) device_set_wakeup_enable(dev, 0)
#define device_can_wakeup(dev) ((dev)->power.can_wakeup)
#define device_may_wakeup(dev) ((dev)->power.can_wakeup && (dev)->power.should_wakeup)
#define device_set_wakeup_path(dev) do { (void)(dev); } while (0)
#define pm_wakeup_event(dev, ms) do { (void)(dev); (void)(ms); } while (0)
#define pm_wakeup_hard_event(dev) do { (void)(dev); } while (0)
#define pm_wakeup_dev_event(dev, ms, hard) do { (void)(dev); } while (0)
#define pm_stay_awake(dev) do { (void)(dev); } while (0)
#define pm_relax(dev) do { (void)(dev); } while (0)
#define pm_system_wakeup() do { } while (0)
#define pm_suspend_via_firmware() 0
#define pm_resume_via_firmware() 0
#define pm_suspend_target_state 0
#define PM_SUSPEND_ON 0
#define PM_SUSPEND_TO_IDLE 1
#define PM_SUSPEND_MEM 3

/* ---- runtime PM: devices are always on ---- */
#define pm_runtime_enable(dev) do { (void)(dev); } while (0)
#define pm_runtime_disable(dev) do { (void)(dev); } while (0)
#define devm_pm_runtime_enable(dev) ((void)(dev), 0)
#define pm_runtime_allow(dev) do { (void)(dev); } while (0)
#define pm_runtime_forbid(dev) do { (void)(dev); } while (0)
#define pm_runtime_set_active(dev) ((void)(dev), 0)
#define pm_runtime_set_suspended(dev) ((void)(dev), 0)
#define pm_runtime_use_autosuspend(dev) do { (void)(dev); } while (0)
#define pm_runtime_dont_use_autosuspend(dev) do { (void)(dev); } while (0)
#define pm_runtime_set_autosuspend_delay(dev, d) do { (void)(dev); } while (0)
#define pm_runtime_mark_last_busy(dev) do { (void)(dev); } while (0)
#define pm_runtime_get(dev) ((void)(dev), 0)
#define pm_runtime_get_sync(dev) ((void)(dev), 0)
#define pm_runtime_resume_and_get(dev) ((void)(dev), 0)
#define pm_runtime_get_noresume(dev) do { (void)(dev); } while (0)
#define pm_runtime_get_if_in_use(dev) ((void)(dev), 1)
#define pm_runtime_get_if_active(dev, ...) ((void)(dev), 1)
#define pm_runtime_put(dev) ((void)(dev), 0)
#define pm_runtime_put_sync(dev) ((void)(dev), 0)
#define pm_runtime_put_noidle(dev) do { (void)(dev); } while (0)
#define pm_runtime_put_autosuspend(dev) ((void)(dev), 0)
#define pm_runtime_put_sync_suspend(dev) ((void)(dev), 0)
#define pm_runtime_put_sync_autosuspend(dev) ((void)(dev), 0)
#define pm_runtime_resume(dev) ((void)(dev), 0)
#define pm_runtime_suspend(dev) ((void)(dev), 0)
#define pm_runtime_idle(dev) ((void)(dev), 0)
#define pm_request_resume(dev) ((void)(dev), 0)
#define pm_runtime_active(dev) ((void)(dev), 1)
#define pm_runtime_suspended(dev) ((void)(dev), 0)
#define pm_runtime_status_suspended(dev) ((void)(dev), 0)
#define pm_runtime_enabled(dev) ((void)(dev), 0)
#define pm_runtime_irq_safe(dev) do { (void)(dev); } while (0)
#define pm_runtime_barrier(dev) do { (void)(dev); } while (0)
#define pm_runtime_no_callbacks(dev) do { (void)(dev); } while (0)
#define pm_runtime_force_suspend(dev) ((void)(dev), 0)
#define pm_runtime_force_resume(dev) ((void)(dev), 0)
#define dev_pm_set_driver_flags(dev, f) do { (void)(dev); } while (0)
#define DPM_FLAG_SMART_SUSPEND 0
#define DPM_FLAG_NO_DIRECT_COMPLETE 0

/* CPU latency requests (no idle-state governor to tell). */
struct pm_qos_request {
	int value;
};
#define PM_QOS_DEFAULT_VALUE (-1)
#define cpu_latency_qos_add_request(r, v) ((r)->value = (v))
#define cpu_latency_qos_update_request(r, v) ((r)->value = (v))
#define cpu_latency_qos_remove_request(r) do { (void)(r); } while (0)
#define cpu_latency_qos_request_active(r) 0

/* ---- managed resources ---- */
typedef void (*dr_release_t)(struct device *dev, void *res);
typedef int (*dr_match_t)(struct device *dev, void *res, void *match_data);
void *devres_alloc(dr_release_t release, size_t size, gfp_t gfp);
#define devres_alloc_node(release, size, gfp, nid) devres_alloc(release, size, gfp)
void devres_add(struct device *dev, void *res);
void devres_free(void *res);
void *devres_find(struct device *dev, dr_release_t release, dr_match_t match,
		  void *match_data);
/* Remove (without releasing) / release the newest matching resource:
 * 0 or -ENOENT. */
int devres_destroy(struct device *dev, dr_release_t release, dr_match_t match,
		   void *match_data);
int devres_release(struct device *dev, dr_release_t release,
		   dr_match_t match, void *match_data);
/* The data size of a devres allocation. */
size_t wl_devres_size(const void *res);
/* Release everything, newest first (unbind, failed probe). */
void wl_devres_release_all(struct device *dev);
int devm_add_action(struct device *dev, void (*action)(void *), void *data);
int devm_add_action_or_reset(struct device *dev, void (*action)(void *),
			     void *data);
void devm_remove_action(struct device *dev, void (*action)(void *), void *data);
void devm_release_action(struct device *dev, void (*action)(void *),
			 void *data);

/* ---- resources ---- */
struct resource {
	resource_size_t start;
	resource_size_t end;
	const char *name;
	unsigned long flags;
};
#define IORESOURCE_IO 0x00000100
#define IORESOURCE_MEM 0x00000200
#define IORESOURCE_IRQ 0x00000400
#define IORESOURCE_DMA 0x00000800
#define IORESOURCE_PREFETCH 0x00002000
#define IORESOURCE_MEM_64 0x00100000
#define IORESOURCE_UNSET 0x20000000
static inline resource_size_t resource_size(const struct resource *res)
{
	return res->end - res->start + 1;
}
#define DEFINE_RES_MEM(_start, _size)                                    \
	{ .start = (_start), .end = (_start) + (_size) - 1, .flags = IORESOURCE_MEM }

/* ---- firmware nodes: none on this platform ---- */
struct device_node {
	const char *name;
	const char *full_name;
};
struct fwnode_handle {
	int unused;
};
struct of_device_id {
	char name[32];
	char type[32];
	char compatible[128];
	const void *data;
};
struct property {
	char *name;
	int length;
	void *value;
};
#define of_match_ptr(p) NULL
#define of_node_get(n) (n)
#define of_node_put(n) do { (void)(n); } while (0)
DEFINE_FREE(device_node, struct device_node *, if (_T) of_node_put(_T))
#define dev_of_node(dev) ((struct device_node *)NULL)
#define dev_fwnode(dev) ((struct fwnode_handle *)NULL)
#define of_device_is_compatible(n, c) ((void)(n), 0)
#define of_device_is_available(n) ((void)(n), 0)
#define of_find_property(n, name, len) ((void)(n), (struct property *)NULL)
#define of_get_property(n, name, len) ((void)(n), (const void *)NULL)
#define of_property_read_bool(n, name) ((void)(n), 0)
#define of_property_present(n, name) ((void)(n), 0)
#define of_property_read_u8(n, name, v) ((void)(n), -EINVAL)
#define of_property_read_u16(n, name, v) ((void)(n), -EINVAL)
#define of_property_read_u32(n, name, v) ((void)(n), -EINVAL)
#define of_property_read_u64(n, name, v) ((void)(n), -EINVAL)
#define of_property_read_string(n, name, v) ({ (void)(n); -EINVAL; })
#define of_property_read_string_index(n, name, i, v) ({ (void)(n); -EINVAL; })
#define of_property_read_u32_array(n, name, v, c) ((void)(n), -EINVAL)
#define of_property_read_u8_array(n, name, v, c) ((void)(n), -EINVAL)
#define of_property_count_elems_of_size(n, name, s) ((void)(n), -EINVAL)
#define of_property_count_u32_elems(n, name) ((void)(n), -EINVAL)
#define of_property_match_string(n, p, s) ((void)(n), -EINVAL)
#define of_get_child_by_name(n, name) ((void)(n), (struct device_node *)NULL)
#define of_find_node_by_name(n, name) ((void)(n), (struct device_node *)NULL)
#define of_find_compatible_node(f, t, c) ((struct device_node *)NULL)
#define of_parse_phandle(n, name, i) ((void)(n), (struct device_node *)NULL)
#define of_get_mac_address(n, mac) ((void)(n), -ENODEV)
#define of_get_named_gpio(n, name, i) ((void)(n), -ENODEV)
#define of_irq_get(n, i) ((void)(n), -ENODEV)
#define of_irq_parse_and_map(n, i) ((void)(n), 0)
#define of_address_to_resource(n, i, r) ((void)(n), -EINVAL)
#define of_reserved_mem_lookup(n) ((void)(n), NULL)
#define of_reserved_mem_region_to_resource(n, i, r) ((void)(n), (void)(r), -ENODEV)
#define of_reserved_mem_region_to_resource_byname(n, name, r) ((void)(n), (void)(r), -ENODEV)
#define of_find_node_by_type(n, type) ((void)(n), (struct device_node *)NULL)
#define for_each_child_of_node(parent, child) for ((child) = NULL; 0;)
#define for_each_available_child_of_node(parent, child) for ((child) = NULL; 0;)
#define of_machine_is_compatible(c) 0
#define device_property_present(dev, name) ((void)(dev), 0)
#define device_property_read_bool(dev, name) ((void)(dev), 0)
#define device_property_read_u8(dev, name, v) ((void)(dev), -EINVAL)
#define device_property_read_u16(dev, name, v) ((void)(dev), -EINVAL)
#define device_property_read_u32(dev, name, v) ((void)(dev), -EINVAL)
#define device_property_read_u32_array(dev, name, v, n) ((void)(dev), -EINVAL)
#define device_property_read_u8_array(dev, name, v, n) ((void)(dev), -EINVAL)
#define device_property_read_string(dev, name, v) ((void)(dev), -EINVAL)
#define device_get_mac_address(dev, mac) ({ (void)(dev); -ENODEV; })
#define fwnode_property_present(f, name) ((void)(f), 0)
#define fwnode_handle_put(f) do { (void)(f); } while (0)
#define device_get_match_data(dev) ((void)(dev), (const void *)NULL)
#define of_device_get_match_data(dev) ((void)(dev), (const void *)NULL)
#define nvmem_cell_get(dev, name) ((void)(dev), ERR_PTR(-ENOENT))
#define nvmem_cell_read(c, len) ((void)(c), ERR_PTR(-ENOENT))
#define nvmem_cell_put(c) do { (void)(c); } while (0)
#define devm_nvmem_cell_get(dev, name) ((void)(dev), ERR_PTR(-ENOENT))
#define of_get_nvmem_cell(n, name) ((void)(n), ERR_PTR(-ENOENT))
#define of_nvmem_cell_get(n, name) ((void)(n), ERR_PTR(-ENOENT))
#define of_prop_next_string(prop, cur) ((void)(prop), (void)(cur), (const char *)NULL)
struct nvmem_cell;

/* ---- platform devices (for code that names them; none probe here) ---- */
struct platform_device {
	const char *name;
	int id;
	struct device dev;
	u32 num_resources;
	struct resource *resource;
};
#define to_platform_device(d) container_of(d, struct platform_device, dev)
static inline void *platform_get_drvdata(const struct platform_device *p)
{
	return dev_get_drvdata(&p->dev);
}
static inline void platform_set_drvdata(struct platform_device *p, void *d)
{
	dev_set_drvdata(&p->dev, d);
}
struct platform_driver {
	int (*probe)(struct platform_device *);
	void (*remove)(struct platform_device *);
	void (*shutdown)(struct platform_device *);
	struct device_driver driver;
};
#define platform_driver_register(d) ((void)(d), 0)
#define platform_driver_unregister(d) do { (void)(d); } while (0)
/* No platform devices are created here: nothing to probe. */
#define platform_driver_probe(d, probe) ((void)(d), (void)(probe), -ENODEV)
/* Child platform devices (a router SoC's watchdog, flash, ...) are not
 * created: registration fails cleanly. */
#define platform_device_register_data(parent, name, id, data, size)      \
	((void)(parent), (void)(name), (void)(id), (void)(data),         \
	 (void)(size), (struct platform_device *)ERR_PTR(-ENODEV))
#define platform_device_unregister(p) do { (void)(p); } while (0)
#define platform_get_irq(p, n) ((void)(p), -ENXIO)
#define platform_get_irq_byname(p, n) ((void)(p), -ENXIO)
#define platform_get_resource(p, t, n) ((void)(p), (struct resource *)NULL)
#define platform_get_resource_byname(p, t, n) ((void)(p), (struct resource *)NULL)
#define dev_get_platdata(dev) ((dev)->platform_data)

/* ---- attributes (no sysfs: creation succeeds and shows nothing) ---- */
struct attribute {
	const char *name;
	umode_t mode;
};
struct attribute_group {
	const char *name;
	umode_t (*is_visible)(struct kobject *, struct attribute *, int);
	struct attribute **attrs;
	const struct bin_attribute *const *bin_attrs;
};
struct device_attribute {
	struct attribute attr;
	ssize_t (*show)(struct device *dev, struct device_attribute *attr,
			char *buf);
	ssize_t (*store)(struct device *dev, struct device_attribute *attr,
			 const char *buf, size_t count);
};
struct bin_attribute {
	struct attribute attr;
	size_t size;
};
#define __ATTR(_name, _mode, _show, _store)                              \
	{ .attr = { .name = #_name, .mode = (_mode) }, .show = (_show),  \
	  .store = (_store) }
#define __ATTR_RO(_name) __ATTR(_name, 0444, _name##_show, NULL)
#define __ATTR_WO(_name) __ATTR(_name, 0200, NULL, _name##_store)
#define __ATTR_RW(_name) __ATTR(_name, 0644, _name##_show, _name##_store)
#define DEVICE_ATTR(_name, _mode, _show, _store)                         \
	struct device_attribute dev_attr_##_name = __ATTR(_name, _mode, _show, _store)
#define DEVICE_ATTR_RO(_name) struct device_attribute dev_attr_##_name = __ATTR_RO(_name)
#define DEVICE_ATTR_WO(_name) struct device_attribute dev_attr_##_name = __ATTR_WO(_name)
#define DEVICE_ATTR_RW(_name) struct device_attribute dev_attr_##_name = __ATTR_RW(_name)
#define DEVICE_ATTR_ADMIN_RW(_name)                                      \
	struct device_attribute dev_attr_##_name =                       \
		__ATTR(_name, 0600, _name##_show, _name##_store)
#define DEVICE_ATTR_ADMIN_RO(_name)                                      \
	struct device_attribute dev_attr_##_name =                       \
		__ATTR(_name, 0400, _name##_show, NULL)
#define ATTRIBUTE_GROUPS(_name)                                          \
	static const struct attribute_group _name##_group = {            \
		.attrs = _name##_attrs,                                  \
	};                                                               \
	static const struct attribute_group *_name##_groups[] = {        \
		&_name##_group, NULL,                                    \
	}
#define device_create_file(dev, attr) ((void)(dev), (void)(attr), 0)
#define device_remove_file(dev, attr) do { (void)(dev); (void)(attr); } while (0)
#define sysfs_create_group(k, g) ((void)(k), (void)(g), 0)
#define sysfs_remove_group(k, g) do { (void)(k); (void)(g); } while (0)
#define sysfs_create_link(k, t, n) ((void)(k), 0)
#define sysfs_remove_link(k, n) do { (void)(k); } while (0)
#define sysfs_create_file(k, a) ((void)(k), (void)(a), 0)
#define sysfs_remove_file(k, a) do { (void)(k); (void)(a); } while (0)
#define devm_device_add_group(dev, g) ((void)(dev), (void)(g), 0)
#define devm_device_add_groups(dev, g) ((void)(dev), (void)(g), 0)
#define sysfs_notify(k, d, a) do { (void)(k); } while (0)

#endif /* WL_DEVICE_H */

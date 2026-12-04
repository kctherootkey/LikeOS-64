/* LikeOS wireless compat layer -- PCI drivers and interrupts with the
 * conventional signatures (pci.h, interrupt.h, msi.h, pci_ids subset).
 *
 * A driver sees a struct pci_dev that wraps the LikeOS pci_device_t of
 * the function (pdev->native) and embeds its struct device.  The wrapper
 * is made when the driver binds (probe) and freed after remove().  The
 * pci_* calls take either a struct pci_dev * or a pci_device_t * (they
 * look through the wrapper); `struct pci_driver' in a file including this
 * header is the conventional driver structure (wl_pci_driver), registered
 * through the LikeOS PCI core.
 *
 * Interrupt handlers have the conventional form irqreturn_t (*)(int irq,
 * void *dev_id); an adapter registers them with the LikeOS dispatcher.
 * pdev->irq is usable before pci_alloc_irq_vectors() (legacy drivers):
 * the first request_irq on it allocates the device's INTx (or MSI after
 * pci_enable_msi) vector then.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef WL_PCI_H
#define WL_PCI_H

#include <wl/types.h>
#include <wl/device.h>
#include <kernel/hal/pci_regs.h>

/* The LikeOS driver structure, under a name of its own: in this code
 * `struct pci_driver' is the conventional one below. */
typedef struct pci_driver wl_native_pci_driver_t;
typedef struct pci_error_handlers wl_native_pci_error_handlers_t;
#define pci_driver wl_pci_driver
#define pci_error_handlers wl_pci_error_handlers

/* ---- interrupts ---- */
typedef int irqreturn_t;
typedef irqreturn_t (*irq_handler_fn_t)(int irq, void *dev_id);
#define IRQ_RETVAL(x) ((x) ? IRQ_HANDLED : IRQ_NONE)
#define IRQF_TRIGGER_NONE 0u
#define IRQF_TRIGGER_RISING 0u
#define IRQF_TRIGGER_FALLING 0u
#define IRQF_TRIGGER_HIGH 0u
#define IRQF_TRIGGER_LOW 0u
#define IRQF_NO_SUSPEND 0u
#define IRQF_NO_THREAD 0u
#define IRQF_COND_SUSPEND 0u
#define IRQF_EARLY_RESUME 0u
#define IRQF_NOBALANCING 0u
int wl_request_threaded_irq(int irq, irq_handler_fn_t handler,
			    irq_handler_fn_t thread_fn, unsigned long flags,
			    const char *name, void *dev_id);
const char *wl_free_irq(int irq, void *dev_id);
void wl_disable_irq(int irq);
void wl_disable_irq_nosync(int irq);
void wl_enable_irq(int irq);
void wl_synchronize_irq(int irq);
#define request_irq(irq, h, flags, name, dev)                            \
	wl_request_threaded_irq((irq), (h), NULL, (flags), (name), (dev))
#define request_threaded_irq(irq, h, t, flags, name, dev)                \
	wl_request_threaded_irq((irq), (h), (t), (flags), (name), (dev))
#define request_any_context_irq(irq, h, flags, name, dev)                \
	wl_request_threaded_irq((irq), (h), NULL, (flags), (name), (dev))
#define free_irq(irq, dev) wl_free_irq((irq), (dev))
#define disable_irq(irq) wl_disable_irq(irq)
#define disable_irq_nosync(irq) wl_disable_irq_nosync(irq)
#define enable_irq(irq) wl_enable_irq(irq)
#define synchronize_irq(irq) wl_synchronize_irq(irq)
int devm_request_threaded_irq(struct device *dev, int irq,
			      irq_handler_fn_t handler,
			      irq_handler_fn_t thread_fn,
			      unsigned long flags, const char *name,
			      void *dev_id);
#define devm_request_irq(dev, irq, h, flags, name, dev_id)               \
	devm_request_threaded_irq((dev), (irq), (h), NULL, (flags), (name), (dev_id))
void devm_free_irq(struct device *dev, int irq, void *dev_id);
#define irq_set_affinity_hint(irq, m) ({ (void)(irq); 0; })
/* The mask holding only `cpu' (cpu 0 for a number out of range). */
const struct cpumask *wl_cpumask_of(unsigned int cpu);
#define cpumask_of(cpu) wl_cpumask_of(cpu)
/* Affinity is not changed by drivers here (hints are ignored). */
#define irq_can_set_affinity(irq) ((void)(irq), 1)
#define irq_update_affinity_hint(irq, m) ({ (void)(irq); 0; })
#define irq_set_affinity_and_hint(irq, m) ({ (void)(irq); 0; })
#define irq_set_status_flags(irq, f) do { (void)(irq); } while (0)
#define irq_clear_status_flags(irq, f) do { (void)(irq); } while (0)
#define IRQ_NOAUTOEN 0
#define IRQ_DISABLE_UNLAZY 0
#define irq_wake_thread(irq, dev) do { (void)(irq); } while (0)

/* ---- the PCI function ---- */
struct pci_dev;
struct pci_bus {
	unsigned char number;
	struct pci_dev *self; /* the bridge above, NULL on the root bus */
	struct pci_bus *parent;
	int domain_nr;
};
#define PCI_DEVFN(slot, func) ((((slot) & 0x1f) << 3) | ((func) & 0x07))
#define PCI_SLOT(devfn) (((devfn) >> 3) & 0x1f)
#define PCI_FUNC(devfn) ((devfn) & 0x07)
#define pci_domain_nr(bus) ((bus)->domain_nr)

struct msix_entry {
	u32 vector;
	u16 entry;
};

/* The MSI message of a function's first vector, read back from its MSI
 * capability (irq_get_msi_desc): drivers whose device writes MSIs on its
 * own (base data + vector offset) program it from this. */
struct msi_msg {
	u32 address_lo;
	u32 address_hi;
	u32 data;
};
struct msi_desc {
	unsigned int irq;
	unsigned int nvec_used;
	struct msi_msg msg;
	struct {
		struct {
			u8 is_64 : 1;
			u8 can_mask : 1;
		} msi_attrib;
	} pci;
};

struct pci_dev {
	struct device dev;
	pci_device_t *native;
	struct pci_bus *bus;
	struct pci_bus wl_bus;
	unsigned int devfn;
	unsigned short vendor;
	unsigned short device;
	unsigned short subsystem_vendor;
	unsigned short subsystem_device;
	unsigned int class;
	u8 revision;
	u8 hdr_type;
	u8 pcie_cap;
	u8 msi_cap;
	u8 msix_cap;
	u8 pm_cap;
	int irq; /* first vector, or the lazy INTx marker */
	pci_power_t current_state;
	u64 dma_mask;
	bool msi_enabled;
	bool msix_enabled;
	bool is_busmaster;
	bool no_d3cold;
	bool d3cold_allowed;
	bool is_virtfn;
	bool untrusted;
	bool wl_enabled; /* pci_enable_device done */
	bool wl_managed; /* pcim_enable_device: disable on unbind */
	bool is_msi_managed; /* vectors released by devres (pcim_msi_release) */
	bool wl_want_msi; /* pci_enable_msi before the first request_irq */
	bool wl_shadow; /* a wrapper of a function nobody here drives */
	struct wl_pci_driver *driver;
	void __iomem *wl_iomap[6]; /* pcim_iomap_table */
	u32 wl_iomap_len[6];
	int wl_index; /* registry slot (lazy INTx marker) */
	unsigned int wl_lazy_irq; /* the vector allocated for the marker */
	struct msi_desc wl_msi_desc; /* irq_get_msi_desc() */
	struct list_head wl_node;
	/* The firmware loads made for it since the driver bound (wl_device.c,
	 * under its own lock): the last file that failed and why, cleared by
	 * a later successful load; whether any load succeeded. */
	char wl_fw_failed[64];
	int wl_fw_err;
	bool wl_fw_loaded;
};
#define to_pci_dev(d) container_of(d, struct pci_dev, dev)

/* The function's firmware record starts afresh (a driver binds); a driver
 * that bound let the function go on its own: driver_error names the
 * firmware file that failed, or says the firmware did not start
 * (wl_device.c). */
void wl_pci_fw_note_reset(struct pci_dev *pdev);
void wl_pci_note_given_up(struct pci_dev *pdev, const char *driver);

static inline pci_device_t *wl_pci_to_native(const void *p)
{
	return p ? ((const struct pci_dev *)p)->native : NULL;
}
/* Accept the wrapper or the LikeOS device. */
#define WL_PCI_NATIVE(p)                                                 \
	_Generic((p),                                                    \
		struct pci_dev *: wl_pci_to_native((const void *)(p)),   \
		const struct pci_dev *: wl_pci_to_native((const void *)(p)), \
		default: (pci_device_t *)(p))

struct pci_device_id;
struct wl_pci_error_handlers {
	pci_ers_result_t (*error_detected)(struct pci_dev *dev,
					   pci_channel_state_t state);
	pci_ers_result_t (*mmio_enabled)(struct pci_dev *dev);
	pci_ers_result_t (*slot_reset)(struct pci_dev *dev);
	void (*reset_prepare)(struct pci_dev *dev);
	void (*reset_done)(struct pci_dev *dev);
	void (*resume)(struct pci_dev *dev);
	void (*cor_error_detected)(struct pci_dev *dev);
};
struct wl_pci_driver {
	const char *name;
	const struct pci_device_id *id_table;
	int (*probe)(struct pci_dev *dev, const struct pci_device_id *id);
	void (*remove)(struct pci_dev *dev);
	int (*suspend)(struct pci_dev *dev, pm_message_t state);
	int (*resume)(struct pci_dev *dev);
	void (*shutdown)(struct pci_dev *dev);
	int (*sriov_configure)(struct pci_dev *dev, int num_vfs);
	const struct wl_pci_error_handlers *err_handler;
	struct device_driver driver;
	/* The registration with the LikeOS PCI core. */
	wl_native_pci_driver_t native;
	wl_native_pci_error_handlers_t native_err;
	bool registered;
};
#define to_pci_driver(drv) container_of(drv, struct wl_pci_driver, driver)

int wl_pci_register_driver(struct wl_pci_driver *drv);
void wl_pci_unregister_driver(struct wl_pci_driver *drv);
#define pci_register_driver(drv) wl_pci_register_driver(drv)
#define __pci_register_driver(drv, owner, name) wl_pci_register_driver(drv)
#define pci_unregister_driver(drv) wl_pci_unregister_driver(drv)

/* The wrapper of a native device (made on demand for functions no
 * driver of this layer binds: bridges, pci_get_device results).
 * Never freed. */
struct pci_dev *wl_pci_dev_get(pci_device_t *native);

static inline void wl_pci_set_drvdata(struct pci_dev *pdev, void *data)
{
	pdev->dev.driver_data = data;
}
static inline void *wl_pci_get_drvdata(struct pci_dev *pdev)
{
	return pdev->dev.driver_data;
}
#undef pci_set_drvdata
#undef pci_get_drvdata
#define pci_set_drvdata(p, d) wl_pci_set_drvdata((p), (d))
#define pci_get_drvdata(p) wl_pci_get_drvdata(p)
#define __wl_pci_name1(p) dev_name(&(p)->dev)
#define __wl_pci_name3(p, out, cap) (pci_name)((p), (out), (cap))
#define __wl_pci_name_sel(_1, _2, _3, NAME, ...) NAME
#define pci_name(...)                                                    \
	__wl_pci_name_sel(__VA_ARGS__, __wl_pci_name3, _, __wl_pci_name1)(__VA_ARGS__)
static inline struct pci_dev *wl_pci_dev_ref(struct pci_dev *p)
{
	return p;
}
#define pci_dev_get(p) wl_pci_dev_ref(p)
#define pci_dev_put(p) do { (void)(p); } while (0)
#define pci_dev_id(p) ((u16)(((p)->bus->number << 8) | (p)->devfn))
static inline struct pci_dev *pci_upstream_bridge(struct pci_dev *pdev)
{
	return pdev->bus ? pdev->bus->self : NULL;
}
static inline struct pci_dev *pci_physfn(struct pci_dev *pdev)
{
	return pdev;
}
#define pci_is_root_bus(b) ((b)->self == NULL)
#define pci_is_bridge(p) (((p)->hdr_type & 0x7f) == 1)
#define pci_pcie_cap(p) (WL_PCI_NATIVE(p)->pcie_cap)
#define pci_dev_msi_enabled(p) ((p)->msi_enabled || (p)->msix_enabled)
struct pci_dev *wl_pci_get_device(unsigned int vendor, unsigned int device,
				  struct pci_dev *from);
struct pci_dev *wl_pci_get_domain_bus_and_slot(int domain, unsigned int bus,
					       unsigned int devfn);
#define pci_get_device(v, d, from) wl_pci_get_device((v), (d), (from))
#define pci_get_domain_bus_and_slot(dom, bus, devfn) \
	wl_pci_get_domain_bus_and_slot((dom), (bus), (devfn))
#define pci_get_slot(bus, devfn)                                         \
	pci_get_domain_bus_and_slot((bus)->domain_nr, (bus)->number, (devfn))
#define pci_get_bus_and_slot(bus, devfn) pci_get_domain_bus_and_slot(0, bus, devfn)

/* ---- enabling, BARs, regions ---- */
int wl_pci_enable_device(struct pci_dev *pdev);
void wl_pci_disable_device(struct pci_dev *pdev);
int pcim_enable_device(struct pci_dev *pdev);
#define pci_enable_device(p) wl_pci_enable_device(p)
#define pci_enable_device_mem(p) wl_pci_enable_device(p)
#undef pci_disable_device
#define pci_disable_device(p) wl_pci_disable_device(p)
#define pci_is_enabled(p) (pci_is_enabled)(WL_PCI_NATIVE(p))
void wl_pci_set_master(struct pci_dev *pdev);
void wl_pci_clear_master(struct pci_dev *pdev);
#define pci_set_master(p) wl_pci_set_master(p)
/* Memory-Write-Invalidate: the command bit only (x86 needs no cache line
 * size programming for it to be harmless; 0 = done) */
#define pci_set_mwi(p)                                                   \
	({                                                               \
		u16 __cmd = 0;                                           \
		int __rc = pci_read_config_word((p), PCI_COMMAND, &__cmd); \
		if (!__rc && !(__cmd & PCI_COMMAND_INVALIDATE))          \
			__rc = pci_write_config_word((p), PCI_COMMAND,   \
					__cmd | PCI_COMMAND_INVALIDATE); \
		__rc ? -EIO : 0;                                         \
	})
#define pci_try_set_mwi(p) pci_set_mwi(p)
#define pci_clear_mwi(p)                                                 \
	do {                                                             \
		u16 __cmd = 0;                                           \
		if (!pci_read_config_word((p), PCI_COMMAND, &__cmd) &&   \
		    (__cmd & PCI_COMMAND_INVALIDATE))                    \
			pci_write_config_word((p), PCI_COMMAND,          \
					__cmd & ~PCI_COMMAND_INVALIDATE); \
	} while (0)
#define pci_clear_master(p) wl_pci_clear_master(p)
#define pci_intx(p, e) (pci_intx)(WL_PCI_NATIVE(p), (e))
#define pci_request_regions(p, name) ((void)(p), 0)
#define pci_request_region(p, bar, name) ((void)(p), 0)
#define pci_request_selected_regions(p, bars, name) ((void)(p), 0)
#define pci_release_regions(p) do { (void)(p); } while (0)
#define pci_release_region(p, bar) do { (void)(p); } while (0)
#define pci_release_selected_regions(p, bars) do { (void)(p); } while (0)
#define pcim_request_all_regions(p, name) ((void)(p), 0)
#define pcim_pin_device(p) do { (void)(p); } while (0)
#define pci_select_bars(p, flags) 0x3f
void __iomem *wl_pci_iomap(struct pci_dev *pdev, int bar, unsigned long maxlen);
void wl_pci_iounmap(struct pci_dev *pdev, void __iomem *addr);
#define pci_iomap(p, bar, maxlen) wl_pci_iomap((p), (bar), (maxlen))
#define pci_iomap_wc(p, bar, maxlen) wl_pci_iomap((p), (bar), (maxlen))
#define pci_ioremap_bar(p, bar) wl_pci_iomap((p), (bar), 0)
#define pci_ioremap_wc_bar(p, bar) wl_pci_iomap((p), (bar), 0)
#define pci_iounmap(p, addr) wl_pci_iounmap((p), (addr))
/* Managed mappings: unmapped when the driver unbinds. */
int pcim_iomap_regions(struct pci_dev *pdev, int mask, const char *name);
#define pcim_iomap_regions_request_all(p, mask, name) pcim_iomap_regions(p, mask, name)
void __iomem *const *pcim_iomap_table(struct pci_dev *pdev);
void __iomem *pcim_iomap(struct pci_dev *pdev, int bar, unsigned long maxlen);
void __iomem *pcim_iomap_region(struct pci_dev *pdev, int bar, const char *name);
void pcim_iounmap(struct pci_dev *pdev, void __iomem *addr);
#define pcim_iounmap_regions(p, mask) do { (void)(p); } while (0)
unsigned long wl_pci_resource_flags(const struct pci_dev *pdev, int bar);
#define pci_resource_start(p, bar) ((resource_size_t)(pci_resource_start)(WL_PCI_NATIVE(p), (bar)))
#define pci_resource_len(p, bar) ((resource_size_t)(pci_resource_len)(WL_PCI_NATIVE(p), (bar)))
#define pci_resource_end(p, bar) (pci_resource_start(p, bar) + pci_resource_len(p, bar) - 1)
#define pci_resource_flags(p, bar) wl_pci_resource_flags((p), (bar))
void __iomem *wl_ioremap(phys_addr_t phys, size_t size);
#define ioremap(phys, size) wl_ioremap((phys), (size))
#define ioremap_wc(phys, size) ioremap((phys), (size))
#define ioremap_uc(phys, size) ioremap((phys), (size))
#define ioremap_cache(phys, size) ioremap((phys), (size))
#define devm_ioremap(dev, phys, size) ioremap((phys), (size))
#define devm_ioremap_resource(dev, r) ioremap((r)->start, resource_size(r))
void wl_iounmap(volatile void __iomem *addr);
#define iounmap(addr) wl_iounmap(addr)
#define devm_iounmap(dev, addr) iounmap(addr)

/* MMIO accessors in the ioread/iowrite spelling. */
#define ioread8(a) readb(a)
#define ioread16(a) readw(a)
#define ioread32(a) readl(a)
#define ioread64(a) readq(a)
#define iowrite8(v, a) writeb((v), (a))
#define iowrite16(v, a) writew((v), (a))
#define iowrite32(v, a) writel((v), (a))
#define iowrite64(v, a) writeq((v), (a))
#define ioread16be(a) be16_to_cpu(readw(a))
#define ioread32be(a) be32_to_cpu(readl(a))
#define iowrite16be(v, a) writew(cpu_to_be16(v), (a))
#define iowrite32be(v, a) writel(cpu_to_be32(v), (a))
#define readb_relaxed(a) readb(a)
#define readw_relaxed(a) readw(a)
#define writeb_relaxed(v, a) writeb((v), (a))
#define writew_relaxed(v, a) writew((v), (a))
#define __raw_readl(a) readl(a)
#define __raw_writel(v, a) writel((v), (a))
#define __raw_readw(a) readw(a)
#define __raw_writew(v, a) writew((v), (a))
#define __raw_readb(a) readb(a)
#define __raw_writeb(v, a) writeb((v), (a))
#define __raw_readq(a) readq(a)
#define __raw_writeq(v, a) writeq((v), (a))
#define ioread32_rep(a, buf, n)                                          \
	do {                                                             \
		u32 *__b = (u32 *)(buf);                                 \
		for (unsigned long __i = 0; __i < (n); __i++)            \
			__b[__i] = readl(a);                             \
	} while (0)
#define iowrite32_rep(a, buf, n)                                         \
	do {                                                             \
		const u32 *__b = (const u32 *)(buf);                     \
		for (unsigned long __i = 0; __i < (n); __i++)            \
			writel(__b[__i], (a));                           \
	} while (0)
#define mmiowb() wmb()
#define ioread8_rep(a, buf, n)                                           \
	do {                                                             \
		u8 *__b = (u8 *)(buf);                                   \
		for (unsigned long __i = 0; __i < (n); __i++)            \
			__b[__i] = readb(a);                             \
	} while (0)
#define ioread16_rep(a, buf, n)                                          \
	do {                                                             \
		u16 *__b = (u16 *)(buf);                                 \
		for (unsigned long __i = 0; __i < (n); __i++)            \
			__b[__i] = readw(a);                             \
	} while (0)
#define iowrite8_rep(a, buf, n)                                          \
	do {                                                             \
		const u8 *__b = (const u8 *)(buf);                       \
		for (unsigned long __i = 0; __i < (n); __i++)            \
			writeb(__b[__i], (a));                           \
	} while (0)
#define iowrite16_rep(a, buf, n)                                         \
	do {                                                             \
		const u16 *__b = (const u16 *)(buf);                     \
		for (unsigned long __i = 0; __i < (n); __i++)            \
			writew(__b[__i], (a));                           \
	} while (0)
/* copy count 32-bit words to MMIO, one access each (no combining) */
static inline void __iowrite32_copy(void __iomem *to, const void *from,
				    size_t count)
{
	u32 __iomem *dst = to;
	const u32 *src = from;

	while (count--)
		writel(*src++, dst++);
}
static inline void __ioread32_copy(void *to, const void __iomem *from,
				   size_t count)
{
	u32 *dst = to;
	const u32 __iomem *src = from;

	while (count--)
		*dst++ = readl(src++);
}

/* ---- configuration space ---- */
#define pci_read_config_byte(p, w, v) (pci_read_config_byte)(WL_PCI_NATIVE(p), (w), (v))
#define pci_read_config_word(p, w, v) (pci_read_config_word)(WL_PCI_NATIVE(p), (w), (v))
#define pci_read_config_dword(p, w, v) (pci_read_config_dword)(WL_PCI_NATIVE(p), (w), (v))
#define pci_write_config_byte(p, w, v) (pci_write_config_byte)(WL_PCI_NATIVE(p), (w), (v))
#define pci_write_config_word(p, w, v) (pci_write_config_word)(WL_PCI_NATIVE(p), (w), (v))
#define pci_write_config_dword(p, w, v) (pci_write_config_dword)(WL_PCI_NATIVE(p), (w), (v))
/* Read-modify-write of a configuration dword (errors ignored, as the
 * conventional helper does). */
#define pci_clear_and_set_config_dword(p, pos, c, s)                     \
	do {                                                             \
		u32 __v;                                                 \
		if (!pci_read_config_dword((p), (pos), &__v)) {          \
			__v &= ~(u32)(c);                                \
			__v |= (u32)(s);                                 \
			pci_write_config_dword((p), (pos), __v);         \
		}                                                        \
	} while (0)
#define pci_find_capability(p, cap) ((int)(pci_find_capability)(WL_PCI_NATIVE(p), (cap)))
#define pci_find_next_capability(p, pos, cap) ((int)(pci_find_next_capability)(WL_PCI_NATIVE(p), (pos), (cap)))
#define pci_find_ext_capability(p, cap) ((int)(pci_find_ext_capability)(WL_PCI_NATIVE(p), (cap)))
#define pci_find_next_ext_capability(p, s, cap) ((int)(pci_find_next_ext_capability)(WL_PCI_NATIVE(p), (s), (cap)))
#define pcie_capability_read_word(p, pos, v) (pcie_capability_read_word)(WL_PCI_NATIVE(p), (pos), (v))
#define pcie_capability_read_dword(p, pos, v) (pcie_capability_read_dword)(WL_PCI_NATIVE(p), (pos), (v))
#define pcie_capability_write_word(p, pos, v) (pcie_capability_write_word)(WL_PCI_NATIVE(p), (pos), (v))
#define pcie_capability_write_dword(p, pos, v) (pcie_capability_write_dword)(WL_PCI_NATIVE(p), (pos), (v))
#define pcie_capability_clear_and_set_word(p, pos, c, s) (pcie_capability_clear_and_set_word)(WL_PCI_NATIVE(p), (pos), (c), (s))
#define pcie_capability_clear_and_set_dword(p, pos, c, s) (pcie_capability_clear_and_set_dword)(WL_PCI_NATIVE(p), (pos), (c), (s))
#define pcie_capability_set_word(p, pos, s) pcie_capability_clear_and_set_word(p, pos, 0, s)
#define pcie_capability_clear_word(p, pos, c) pcie_capability_clear_and_set_word(p, pos, c, 0)
#define pcie_capability_set_dword(p, pos, s) pcie_capability_clear_and_set_dword(p, pos, 0, s)
#define pcie_capability_clear_dword(p, pos, c) pcie_capability_clear_and_set_dword(p, pos, c, 0)
#define pci_is_pcie(p) ((pci_is_pcie)(WL_PCI_NATIVE(p)) != 0)
#define pci_pcie_type(p) (pci_pcie_type)(WL_PCI_NATIVE(p))
#define pcie_get_readrq(p) (pcie_get_readrq)(WL_PCI_NATIVE(p))
#define pcie_set_readrq(p, rq) (pcie_set_readrq)(WL_PCI_NATIVE(p), (rq))
#define pcie_get_mps(p) (pcie_get_mps)(WL_PCI_NATIVE(p))
#define pci_disable_link_state(p, s) (pci_disable_link_state)(WL_PCI_NATIVE(p), (s))
#define pci_disable_link_state_locked(p, s) (pci_disable_link_state)(WL_PCI_NATIVE(p), (s))
#define pci_enable_link_state(p, s) ((void)(p), 0)
#define pcie_aspm_enabled(p) ((pcie_aspm_enabled)(WL_PCI_NATIVE(p)) != 0)
#define pcie_aspm_support_enabled() 1
#define pci_device_is_present(p) ((pci_device_is_present)(WL_PCI_NATIVE(p)) != 0)
#define pci_channel_offline(p) ((pci_channel_offline)(WL_PCI_NATIVE(p)) != 0)
#define pci_dev_is_disconnected(p) ((pci_dev_is_disconnected)(WL_PCI_NATIVE(p)) != 0)
#define pci_match_id(ids, p) (pci_match_id)((ids), WL_PCI_NATIVE(p))

/* ---- interrupt vectors ---- */
int wl_pci_alloc_irq_vectors(struct pci_dev *pdev, unsigned int min_vecs,
			     unsigned int max_vecs, unsigned int flags,
			     struct irq_affinity *affd);
void wl_pci_free_irq_vectors(struct pci_dev *pdev);
#define pci_alloc_irq_vectors(p, min, max, flags) wl_pci_alloc_irq_vectors((p), (min), (max), (flags), NULL)
#define pci_alloc_irq_vectors_affinity(p, min, max, flags, affd) wl_pci_alloc_irq_vectors((p), (min), (max), (flags), (affd))
#define pci_free_irq_vectors(p) wl_pci_free_irq_vectors(p)
#define pci_irq_vector(p, nr) (pci_irq_vector)(WL_PCI_NATIVE(p), (nr))
#define pci_irq_get_affinity(p, nr) (pci_irq_get_affinity)(WL_PCI_NATIVE(p), (nr))
#define pci_msix_vec_count(p) (pci_msix_vec_count)(WL_PCI_NATIVE(p))
#define pci_msi_vec_count(p) (pci_msi_vec_count)(WL_PCI_NATIVE(p))
int wl_pci_enable_msi(struct pci_dev *pdev);
/* The MSI descriptor behind the first vector `irq' of an MSI-enabled
 * function (message read from its capability), NULL otherwise. */
struct msi_desc *irq_get_msi_desc(unsigned int irq);
void wl_pci_disable_msi(struct pci_dev *pdev);
#undef pci_enable_msi
#define pci_enable_msi(p) wl_pci_enable_msi(p)
#define pci_disable_msi(p) wl_pci_disable_msi(p)
int pci_enable_msix_range(struct pci_dev *pdev, struct msix_entry *entries,
			  int minvec, int maxvec);
static inline int pci_enable_msix_exact(struct pci_dev *pdev,
					struct msix_entry *entries, int nvec)
{
	int rc = pci_enable_msix_range(pdev, entries, nvec, nvec);

	return rc < 0 ? rc : 0;
}
#define pci_disable_msix(p) wl_pci_free_irq_vectors(p)

/* ---- power management, reset ---- */
#ifndef PCI_D0
#define PCI_D0 0
#define PCI_D1 1
#define PCI_D2 2
#define PCI_D3hot 3
#define PCI_D3cold 4
#endif
#define pci_set_power_state(p, s) (pci_set_power_state)(WL_PCI_NATIVE(p), (s))
#define pci_save_state(p) (pci_save_state)(WL_PCI_NATIVE(p))
#define pci_restore_state(p) (pci_restore_state)(WL_PCI_NATIVE(p))
#define pci_enable_wake(p, s, e) (pci_enable_wake)(WL_PCI_NATIVE(p), (s), (e))
#define pci_wake_from_d3(p, e) (pci_enable_wake)(WL_PCI_NATIVE(p), PCI_D3hot, (e))
#define pci_prepare_to_sleep(p) ((void)(p), 0)
#define pci_back_from_sleep(p) ((void)(p), 0)
#define pci_choose_state(p, msg) PCI_D3hot
#define pci_d3cold_disable(p) do { (p)->d3cold_allowed = 0; } while (0)
#define pci_d3cold_enable(p) do { (p)->d3cold_allowed = 1; } while (0)
#define pci_ignore_hotplug(p) do { (void)(p); } while (0)
#define pci_reset_function(p) (pci_reset_function)(WL_PCI_NATIVE(p))
#define pci_reset_function_locked(p) (pci_reset_function_locked)(WL_PCI_NATIVE(p))
#define __pci_reset_function_locked(p) (pci_reset_function_locked)(WL_PCI_NATIVE(p))
#define pci_try_reset_function(p) (pci_reset_function)(WL_PCI_NATIVE(p))
#define pcie_flr(p) (pcie_flr)(WL_PCI_NATIVE(p))
#define pcie_reset_flr(p, probe) (pcie_reset_flr)(WL_PCI_NATIVE(p), (probe))
#define pci_dev_lock(p) do { (void)(p); } while (0)
#define pci_dev_unlock(p) do { (void)(p); } while (0)
#define pci_dev_trylock(p) ((void)(p), 1)
#define pci_stop_and_remove_bus_device_locked(p) (pci_stop_and_remove_bus_device)(WL_PCI_NATIVE(p))
#define pci_lock_rescan_remove() do { } while (0)
#define pci_unlock_rescan_remove() do { } while (0)
#define pci_rescan_bus(b) ({ (void)(b); 0; })
#define pci_vpd_read(p, pos, n, buf) ((void)(p), -ENODEV)
/* Unbind the driver and bind the matching driver again (the in-place
 * substitute for remove + bus rescan: functions are never re-enumerated
 * here).  May sleep; not from the driver's probe or remove. */
void wl_pci_unbind(struct pci_dev *pdev);
int wl_pci_reprobe(struct pci_dev *pdev);
/* PME# from `state' (PCI_D0..PCI_D3cold) supported (PM capability). */
static inline bool pci_pme_capable(struct pci_dev *pdev, int state)
{
	u16 pmc = 0;

	if (!pdev->pm_cap ||
	    pci_read_config_word(pdev, pdev->pm_cap + PCI_PM_PMC, &pmc))
		return false;
	return (pmc >> (PCI_PM_CAP_PME_SHIFT + state)) & 1;
}
/* The PCIe root port above `pdev' (or `pdev' itself), NULL when none. */
static inline struct pci_dev *pcie_find_root_port(struct pci_dev *pdev)
{
	while (pdev) {
		if (pci_is_pcie(pdev) &&
		    pci_pcie_type(pdev) == PCI_EXP_TYPE_ROOT_PORT)
			return pdev;
		pdev = pci_upstream_bridge(pdev);
	}
	return NULL;
}
/* The PCI core assigns every BAR before a driver binds; a BAR found
 * unassigned later cannot be placed again here. */
/* No BAR (re)allocation here: a memory BAR the firmware assigned (as
 * enumerated) is kept, and written back to the function when its register
 * lost it (runtime power-management races); a BAR without an address
 * fails with -ENODEV. */
int wl_pci_assign_resource(struct pci_dev *pdev, int bar);
#define pci_assign_resource(p, bar) wl_pci_assign_resource((p), (bar))
#define for_each_pci_dev(d)                                              \
	while (((d) = pci_get_device(PCI_ANY_ID, PCI_ANY_ID, (d))) != NULL)
#define pci_printk(level, p, fmt, ...) wl_dev_printk(level, &(p)->dev, fmt, ##__VA_ARGS__)
#define pci_emerg(p, fmt, ...) dev_emerg(&(p)->dev, fmt, ##__VA_ARGS__)
#define pci_crit(p, fmt, ...) dev_crit(&(p)->dev, fmt, ##__VA_ARGS__)
#define pci_err(p, fmt, ...) dev_err(&(p)->dev, fmt, ##__VA_ARGS__)
#define pci_warn(p, fmt, ...) dev_warn(&(p)->dev, fmt, ##__VA_ARGS__)
#define pci_notice(p, fmt, ...) dev_notice(&(p)->dev, fmt, ##__VA_ARGS__)
#define pci_info(p, fmt, ...) dev_info(&(p)->dev, fmt, ##__VA_ARGS__)
#define pci_dbg(p, fmt, ...) dev_dbg(&(p)->dev, fmt, ##__VA_ARGS__)

/* ---- DMA masks on the device ---- */
int wl_dma_set_mask(struct device *dev, u64 mask);
int wl_dma_set_coherent_mask(struct device *dev, u64 mask);
#undef dma_set_mask_and_coherent
#define dma_set_mask_and_coherent(dev, mask)                             \
	({                                                               \
		struct device *__d = (dev);                              \
		u64 __m = (mask);                                        \
		int __r = wl_dma_set_mask(__d, __m);                     \
		if (!__r)                                                \
			__r = wl_dma_set_coherent_mask(__d, __m);        \
		__r;                                                     \
	})
#define dma_set_mask(dev, mask) wl_dma_set_mask((dev), (mask))
#define dma_set_coherent_mask(dev, mask) wl_dma_set_coherent_mask((dev), (mask))
#define dma_get_mask(dev) (*(dev)->dma_mask)
#define pci_set_dma_mask(p, m) dma_set_mask(&(p)->dev, (m))
#define pci_set_consistent_dma_mask(p, m) dma_set_coherent_mask(&(p)->dev, (m))

/* ---- vendor ids the drivers name ---- */
#ifndef PCI_VENDOR_ID_INTEL
#define PCI_VENDOR_ID_INTEL 0x8086
#endif
#ifndef PCI_VENDOR_ID_ATHEROS
#define PCI_VENDOR_ID_ATHEROS 0x168c
#endif
#ifndef PCI_VENDOR_ID_QCOM
#define PCI_VENDOR_ID_QCOM 0x17cb
#endif
#ifndef PCI_VENDOR_ID_REALTEK
#define PCI_VENDOR_ID_REALTEK 0x10ec
#endif
#ifndef PCI_VENDOR_ID_MEDIATEK
#define PCI_VENDOR_ID_MEDIATEK 0x14c3
#endif
#ifndef PCI_VENDOR_ID_RALINK
#define PCI_VENDOR_ID_RALINK 0x1814
#endif
#ifndef PCI_VENDOR_ID_BROADCOM
#define PCI_VENDOR_ID_BROADCOM 0x14e4
#endif
#ifndef PCI_VENDOR_ID_AMD
#define PCI_VENDOR_ID_AMD 0x1022
#endif
#ifndef PCI_VENDOR_ID_AIROHA
#define PCI_VENDOR_ID_AIROHA 0x1e0d
#endif
#ifndef PCI_VENDOR_ID_AZWAVE
#define PCI_VENDOR_ID_AZWAVE 0x1a3b
#endif
#ifndef PCI_VENDOR_ID_LENOVO
#define PCI_VENDOR_ID_LENOVO 0x17aa
#endif
#ifndef PCI_VENDOR_ID_HP
#define PCI_VENDOR_ID_HP 0x103c
#endif
#ifndef PCI_VENDOR_ID_DELL
#define PCI_VENDOR_ID_DELL 0x1028
#endif
#ifndef PCI_VENDOR_ID_ASUSTEK
#define PCI_VENDOR_ID_ASUSTEK 0x1043
#endif
#ifndef PCI_VENDOR_ID_FOXCONN
#define PCI_VENDOR_ID_FOXCONN 0x105b
#endif
#ifndef PCI_VENDOR_ID_SAMSUNG
#define PCI_VENDOR_ID_SAMSUNG 0x144d
#endif
#ifndef PCI_VENDOR_ID_APPLE
#define PCI_VENDOR_ID_APPLE 0x106b
#endif
#ifndef PCI_VENDOR_ID_TOSHIBA
#define PCI_VENDOR_ID_TOSHIBA 0x1179
#endif
#ifndef PCI_VENDOR_ID_SONY
#define PCI_VENDOR_ID_SONY 0x104d
#endif
#ifndef PCI_DEVICE_ID_BCM4401
#define PCI_DEVICE_ID_BCM4401 0x4401
#define PCI_DEVICE_ID_BCM4401B0 0x4402
#define PCI_DEVICE_ID_BCM4401B1 0x170c
#endif
#ifndef PCI_VENDOR_ID_LINKSYS
#define PCI_VENDOR_ID_LINKSYS 0x1737
#endif
#ifndef PCI_VENDOR_ID_MOTOROLA
#define PCI_VENDOR_ID_MOTOROLA 0x1057
#endif
#ifndef PCI_VENDOR_ID_BCM_GVC
#define PCI_VENDOR_ID_BCM_GVC 0x14a4
#endif
#ifndef PCI_VENDOR_ID_ACER
#define PCI_VENDOR_ID_ACER 0x1025
#endif
#ifndef PCI_VENDOR_ID_ATTANSIC
#define PCI_VENDOR_ID_ATTANSIC 0x1969
#endif
#ifndef PCI_VENDOR_ID_LITEON
#define PCI_VENDOR_ID_LITEON 0x11ad
#endif
#ifndef PCI_VENDOR_ID_MICROSOFT
#define PCI_VENDOR_ID_MICROSOFT 0x1414
#endif
#ifndef PCI_VENDOR_ID_ITTIM
#define PCI_VENDOR_ID_ITTIM 0x1a51
#endif
#ifndef PCI_VENDOR_ID_3COM
#define PCI_VENDOR_ID_3COM 0x10b7
#endif
#ifndef PCI_VENDOR_ID_3COM_2
#define PCI_VENDOR_ID_3COM_2 0xa727
#endif
#ifndef PCI_VENDOR_ID_COMPAQ
#define PCI_VENDOR_ID_COMPAQ 0x0e11
#endif
#ifndef PCI_VENDOR_ID_AMBIT
#define PCI_VENDOR_ID_AMBIT 0x1468
#endif
#ifndef PCI_VENDOR_ID_QMI
#define PCI_VENDOR_ID_QMI 0x1a32
#endif
#ifndef PCI_VENDOR_ID_IBM
#define PCI_VENDOR_ID_IBM 0x1014
#endif
#ifndef PCI_VENDOR_ID_UBIQUITI
#define PCI_VENDOR_ID_UBIQUITI 0x0777
#endif
#ifndef PCI_VENDOR_ID_ASMEDIA
#define PCI_VENDOR_ID_ASMEDIA 0x1b21
#endif
#ifndef PCI_VENDOR_ID_SPACEMIT
#define PCI_VENDOR_ID_SPACEMIT 0x201f
#endif
#ifndef PCI_DEVICE_ID_SPACEMIT_K3
#define PCI_DEVICE_ID_SPACEMIT_K3 0x0002
#endif
#define PCI_ANY_ID_U16 0xffff

/* ---- driver entry points ---- */
/* module_pci_driver(drv): the init function wl_init_<drv> registers it;
 * kernel/dev/nic/wireless/wl_drivers.c calls it after the root
 * filesystem is mounted. */
#define module_pci_driver(__drv)                                         \
	int wl_init_##__drv(void);                                       \
	int wl_init_##__drv(void)                                        \
	{                                                                \
		return wl_pci_register_driver(&(__drv));                 \
	}                                                                \
	void wl_exit_##__drv(void);                                      \
	void wl_exit_##__drv(void)                                       \
	{                                                                \
		wl_pci_unregister_driver(&(__drv));                      \
	}

#endif /* WL_PCI_H */

// LikeOS -- /sys: PCI devices and character device classes.
//
// Copyright (C) 2026 The LikeOS Project

#include <kernel/fs/sysfs.h>
#include <kernel/fs/pseudofs.h>
#include <kernel/fs/vfs.h>
#include <kernel/hal/pci.h>
#include <kernel/ke/syscall.h>
#include <kernel/ke/sched.h>
#include <kernel/ke/smp.h>
#include <kernel/ke/percpu.h>
#include <kernel/hal/lapic.h>
#include <kernel/hal/cpu_pstate.h>
#include <kernel/mm/memory.h>
#include <kernel/mm/pti.h>
#include <kernel/io/console.h>
#include <kernel/uapi/dirent.h>
#include <kernel/uapi/bug.h>

void blk_sysfs_init(void); /* kernel/dev/block/blk_sysfs.c */
void usb_sysfs_init(void); /* kernel/dev/usb/usb_sysfs.c */
void acpi_sysfs_init(void); /* kernel/hal/acpi_sysfs.c */
void ext4_sysfs_init(void); /* kernel/fs/ext4/resize.c */

static struct pfs g_sysfs;

static struct pfs_node *g_sysfs_pci_dir; /* bus/pci/devices, once set up */

/* "SSSS:BB:DD.F": the segment (domain) is part of the name -- a VMD
 * domain's functions repeat the bus numbers of segment 0. */
void sysfs_pci_path(const pci_device_t *dev, char *out, size_t cap)
{
	ksnprintf(out, cap, "/sys/bus/pci/devices/%04x:%02x:%02x.%x",
		  dev->segment, dev->bus, dev->device, dev->function);
}

static void pci_relpath(const pci_device_t *dev, char *out, size_t cap)
{
	ksnprintf(out, cap, "bus/pci/devices/%04x:%02x:%02x.%x", dev->segment,
		  dev->bus, dev->device, dev->function);
}

/* ---- PCI attribute files ---- */

static long pci_show_hex16(struct pfs_node *n, char *buf, long cap)
{
	const pci_device_t *d = n->arg;
	uint32_t v;

	switch (n->arg2) {
	case 0:
		v = d->vendor_id;
		break;
	case 1:
		v = d->device_id;
		break;
	case 2: /* subsystem vendor */
		v = pci_cfg_read32_dev(d, 0x2C) & 0xFFFF;
		break;
	case 3: /* subsystem device */
		v = pci_cfg_read32_dev(d, 0x2C) >> 16;
		break;
	case 4: /* revision */
		return pfs_printf(buf, cap, 0, "0x%02x\n",
				  pci_cfg_read32_dev(d, 0x08) & 0xFF);
	case 5: /* class: base<<16 | sub<<8 | prog_if */
		return pfs_printf(buf, cap, 0, "0x%06x\n",
				  ((uint32_t)d->class_code << 16) |
					  ((uint32_t)d->subclass << 8) |
					  d->prog_if);
	default:
		v = 0;
	}
	return pfs_printf(buf, cap, 0, "0x%04x\n", v);
}

static long pci_show_config(struct pfs_node *n, char *buf, long cap)
{
	const pci_device_t *d = n->arg;

	/* The 256-byte header space, raw. */
	for (int off = 0; off < 256; off += 4) {
		uint32_t v = pci_cfg_read32_dev(d, (unsigned char)off);
		for (int b = 0; b < 4; b++)
			if (off + b < cap)
				buf[off + b] = (char)((v >> (8 * b)) & 0xFF);
	}
	return 256;
}

static long pci_show_uevent(struct pfs_node *n, char *buf, long cap)
{
	const pci_device_t *d = n->arg;
	/* read once: an unbind clears it under a reader */
	const char *drv = (const char *)(uintptr_t)__atomic_load_n(
		&n->parent->arg2, __ATOMIC_ACQUIRE);
	long p = 0;

	p = pfs_printf(buf, cap, p, "DRIVER=%s\n", drv ? drv : "");
	p = pfs_printf(buf, cap, p, "PCI_CLASS=%X\n",
		       ((uint32_t)d->class_code << 16) |
			       ((uint32_t)d->subclass << 8) | d->prog_if);
	p = pfs_printf(buf, cap, p, "PCI_ID=%04X:%04X\n", d->vendor_id,
		       d->device_id);
	uint32_t sub = pci_cfg_read32_dev(d, 0x2C);
	p = pfs_printf(buf, cap, p, "PCI_SUBSYS_ID=%04X:%04X\n", sub & 0xFFFF,
		       sub >> 16);
	p = pfs_printf(buf, cap, p, "PCI_SLOT_NAME=%04x:%02x:%02x.%x\n",
		       d->segment, d->bus, d->device, d->function);
	p = pfs_printf(buf, cap, p, "MODALIAS=pci:v%08Xd%08Xsv%08Xsd%08Xbc%02Xsc%02Xi%02X\n",
		       d->vendor_id, d->device_id, sub & 0xFFFF, sub >> 16,
		       d->class_code, d->subclass, d->prog_if);
	return p;
}

static long pci_show_resource(struct pfs_node *n, char *buf, long cap)
{
	const pci_device_t *d = n->arg;
	long p = 0;

	for (int i = 0; i < 6; i++) {
		uint64_t bar = d->bar[i];
		uint64_t start = 0, end = 0, flags = 0;

		if (bar & 1) {
			start = bar & ~3ULL;
			flags = 0x101; /* I/O */
		} else if (bar) {
			start = bar & ~0xFULL;
			flags = 0x200; /* memory */
			if (((bar >> 1) & 3) == 2 && i < 5)
				start |= (uint64_t)d->bar[i + 1] << 32;
		}
		/* The size the PCI core measured before a driver bound (never
		 * measured here: that would pause a live device's decode).  A
		 * function it never sized (a bridge) gets a one-page span so
		 * the line stays well-formed. */
		if (start) {
			uint64_t len = pci_resource_len(d, i);

			end = start + (len ? len - 1 : 0xFFF);
		}
		p = pfs_printf(buf, cap, p, "0x%016llx 0x%016llx 0x%016llx\n",
			       (unsigned long long)start,
			       (unsigned long long)end,
			       (unsigned long long)flags);
	}
	return p;
}

/* The interrupts the function uses now: "msix 3: 300 301 302",
 * "msi 1: 61", "intx 16" or "none" (pci_irq_describe). */
static long pci_show_irq(struct pfs_node *n, char *buf, long cap)
{
	struct pci_irq_info info;
	const char *kind;
	long p = 0;

	pci_irq_describe(n->arg, &info);
	switch (info.type) {
	case PCI_IRQ_MSIX:
		kind = "msix";
		break;
	case PCI_IRQ_MSI:
		kind = "msi";
		break;
	case PCI_IRQ_INTX:
		if (!info.n)
			return pfs_printf(buf, cap, 0, "intx\n");
		return pfs_printf(buf, cap, 0, "intx %d\n", info.num[0]);
	default:
		return pfs_printf(buf, cap, 0, "none\n");
	}
	/* MSI-X a driver enabled on its own: how many vectors it uses is
	 * not known here. */
	if (!info.count)
		return pfs_printf(buf, cap, 0, "%s\n", kind);
	p = pfs_printf(buf, cap, p, "%s %d:", kind, info.count);
	for (int i = 0; i < info.n; i++)
		p = pfs_printf(buf, cap, p, " %d", info.num[i]);
	return pfs_printf(buf, cap, p, "\n");
}

/* Why the driver that found the function could not start it (or started
 * it only partly): one line, or an empty file. */
static long pci_show_driver_error(struct pfs_node *n, char *buf, long cap)
{
	return pci_driver_error_copy(n->arg, buf, cap);
}

void sysfs_add_pci(const pci_device_t *d)
{
	char base[64], path[96];

	/* Before sysfs_init the boot-time walk below adds it. */
	if (!d || !__atomic_load_n(&g_sysfs_pci_dir, __ATOMIC_ACQUIRE))
		return;

	pci_relpath(d, base, sizeof(base));
	/* The directory carries its function from the moment it is visible
	 * (published complete, see pfs_add_node). */
	struct pfs_node dtmpl;

	mm_memset(&dtmpl, 0, sizeof(dtmpl));
	dtmpl.arg = (void *)d;
	struct pfs_node *dir = pfs_add_node(&g_sysfs, base, PFS_DIR, &dtmpl);
	if (!dir)
		return;
	static const char *names[] = { "vendor", "device", "subsystem_vendor",
				       "subsystem_device", "revision", "class" };
	for (int i = 0; i < 6; i++) {
		ksnprintf(path, sizeof(path), "%s/%s", base, names[i]);
		pfs_add_file(&g_sysfs, path, pci_show_hex16, (void *)d, (uint64_t)i);
	}
	ksnprintf(path, sizeof(path), "%s/config", base);
	pfs_add_file(&g_sysfs, path, pci_show_config, (void *)d, 0);
	ksnprintf(path, sizeof(path), "%s/uevent", base);
	pfs_add_file(&g_sysfs, path, pci_show_uevent, (void *)d, 0);
	ksnprintf(path, sizeof(path), "%s/resource", base);
	pfs_add_file(&g_sysfs, path, pci_show_resource, (void *)d, 0);
	ksnprintf(path, sizeof(path), "%s/irq", base);
	pfs_add_file(&g_sysfs, path, pci_show_irq, (void *)d, 0);
	ksnprintf(path, sizeof(path), "%s/driver_error", base);
	pfs_add_file(&g_sysfs, path, pci_show_driver_error, (void *)d, 0);
	ksnprintf(path, sizeof(path), "%s/subsystem", base);
	pfs_add_link(&g_sysfs, path, "../../../bus/pci");
}

int sysfs_pci_set_driver(const pci_device_t *dev, const char *name)
{
	char base[64], path[128], target[128];

	if (!dev || !name)
		return -EINVAL;
	pci_relpath(dev, base, sizeof(base));
	struct pfs_node *dir = pfs_lookup(&g_sysfs, base);
	if (!dir)
		return -ENOENT;
	__atomic_store_n(&dir->arg2, (uint64_t)(uintptr_t)name,
			 __ATOMIC_RELEASE);
	ksnprintf(path, sizeof(path), "bus/pci/drivers/%s", name);
	if (!pfs_mkdir(&g_sysfs, path))
		return -ENOMEM;
	/* Both links may be there from an earlier binding that went
	 * (sysfs_pci_clear_driver): adding them again brings them back. */
	ksnprintf(path, sizeof(path), "bus/pci/drivers/%s/%04x:%02x:%02x.%x",
		  name, dev->segment, dev->bus, dev->device, dev->function);
	ksnprintf(target, sizeof(target), "/sys/%s", base);
	pfs_add_link(&g_sysfs, path, target);
	/* Relative to the device's directory, bus/pci/devices/<slot>. */
	ksnprintf(path, sizeof(path), "%s/driver", base);
	ksnprintf(target, sizeof(target), "../../drivers/%s", name);
	pfs_add_link(&g_sysfs, path, target);
	return 0;
}

int sysfs_pci_clear_driver(const pci_device_t *dev, const char *name)
{
	char base[64], path[128];
	const char *cur;

	if (!dev || !name)
		return -EINVAL;
	pci_relpath(dev, base, sizeof(base));
	struct pfs_node *dir = pfs_lookup(&g_sysfs, base);
	if (!dir)
		return -ENOENT;
	/* /sys/bus/pci/drivers/<name> itself stays (the driver is still
	 * there), only this function's entry in it goes. */
	ksnprintf(path, sizeof(path), "bus/pci/drivers/%s/%04x:%02x:%02x.%x",
		  name, dev->segment, dev->bus, dev->device, dev->function);
	(void)pfs_remove(&g_sysfs, path);
	/* The `driver' link and DRIVER= name the function's driver; they go
	 * only when that is the one unbinding (another driver that recorded
	 * itself on the same function later keeps them). */
	cur = (const char *)(uintptr_t)__atomic_load_n(&dir->arg2,
						       __ATOMIC_ACQUIRE);
	if (!cur || (cur != name && kstrcmp(cur, name) != 0))
		return 0;
	__atomic_store_n(&dir->arg2, 0, __ATOMIC_RELEASE);
	ksnprintf(path, sizeof(path), "%s/driver", base);
	(void)pfs_remove(&g_sysfs, path);
	return 0;
}

/* ---- driver_error ---- */

int sysfs_driver_error_line(char *out, size_t cap, const char *driver,
			    int err, const char *text)
{
	char name[32];
	size_t i = 0;
	int p, t = 0;

	if (!out || cap < 2)
		return 0;
	if (!driver || !*driver)
		driver = "?";
	for (; driver[i] && i < sizeof(name) - 1; i++) {
		char c = driver[i];

		if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
		      (c >= '0' && c <= '9') || c == '_' || c == '-' ||
		      c == '.'))
			c = '_';
		name[i] = c;
	}
	name[i] = 0;
	if (err > 0)
		err = -err;
	if (err == 0)
		err = -EIO;
	p = ksnprintf(out, cap, "%s %d ", name, err);
	if (p < 0)
		p = 0;
	if ((size_t)p > cap - 2)
		p = (int)(cap - 2);
	for (; text && text[t] && t < SYSFS_DRIVER_ERROR_TEXT &&
	       (size_t)p < cap - 2;
	     t++) {
		char c = text[t];

		out[p++] = (c < 0x20 || c > 0x7e) ? ' ' : c;
	}
	out[p++] = '\n';
	out[p] = 0;
	return p;
}

int sysfs_driver_error_owned(const char *line, const char *driver)
{
	char want[SYSFS_DRIVER_ERROR_LEN];
	size_t k;

	/* compared as written, after the same clean-up */
	sysfs_driver_error_line(want, sizeof(want), driver, -1, NULL);
	for (k = 0; want[k] && want[k] != ' '; k++)
		if (line[k] != want[k])
			return 0;
	return line[k] == ' ';
}

int sysfs_driver_error_has_text(const char *line, const char *driver,
				const char *text)
{
	char want[SYSFS_DRIVER_ERROR_LEN];
	const char *a = line, *b = want;
	int sp;

	if (!line || !text || !sysfs_driver_error_owned(line, driver))
		return 0;
	/* the text as it would have been stored */
	sysfs_driver_error_line(want, sizeof(want), driver, -1, text);
	/* past "<driver> <errno> " in both */
	for (sp = 0; *a && sp < 2; a++)
		sp += *a == ' ';
	for (sp = 0; *b && sp < 2; b++)
		sp += *b == ' ';
	while (*b && *b != '\n') {
		if (*a != *b)
			return 0;
		a++;
		b++;
	}
	return 1;
}

int sysfs_pci_set_driver_error(const pci_device_t *dev, const char *driver,
			       int err, const char *text)
{
	char line[SYSFS_DRIVER_ERROR_LEN];

	if (!dev)
		return -EINVAL;
	if (err == 0 && !text)
		return pci_driver_error_store(dev, NULL, driver);
	sysfs_driver_error_line(line, sizeof(line), driver, err, text);
	return pci_driver_error_store(dev, line, NULL);
}

int sysfs_pci_clear_driver_error_prefix(const pci_device_t *dev,
					const char *driver, const char *text)
{
	if (!dev || !driver || !text)
		return -EINVAL;
	return pci_driver_error_clear_prefix(dev, driver, text);
}

/* ---- character devices ---- */

static long chr_show_uevent(struct pfs_node *n, char *buf, long cap)
{
	long p = 0;

	p = pfs_printf(buf, cap, p, "MAJOR=%u\n", (unsigned)(n->arg2 >> 20));
	p = pfs_printf(buf, cap, p, "MINOR=%u\n", (unsigned)(n->arg2 & 0xFFFFF));
	p = pfs_printf(buf, cap, p, "DEVNAME=%s\n", (const char *)n->arg);
	return p;
}

static long chr_show_dev(struct pfs_node *n, char *buf, long cap)
{
	return pfs_printf(buf, cap, 0, "%u:%u\n", (unsigned)(n->arg2 >> 20),
			  (unsigned)(n->arg2 & 0xFFFFF));
}

/* The directory of character device `name', relative to /sys; returns the
 * name's last part.  It lives with its PCI parent (or under
 * /sys/devices/virtual when it has none); everything else links to it,
 * which is how the consumers walk it: realpath() of
 * /sys/dev/char/M:m/device must end in the PCI slot name. */
static const char *chr_base(const char *name, const char *class,
			    const pci_device_t *pci, char *base, size_t cap)
{
	const char *bn = name;

	for (const char *q = name; *q; q++)
		if (*q == '/')
			bn = q + 1;
	if (pci) {
		char pcirel[64];
		pci_relpath(pci, pcirel, sizeof(pcirel));
		ksnprintf(base, cap, "%s/%s/%s", pcirel, class, bn);
	} else {
		ksnprintf(base, cap, "devices/virtual/%s/%s", class, bn);
	}
	return bn;
}

int sysfs_add_char_device(const char *name, uint32_t major, uint32_t minor,
			  const char *class, const pci_device_t *pci)
{
	char base[64], path[128], target[128];
	const char *bn = chr_base(name, class, pci, base, sizeof(base));

	if (!pfs_mkdir(&g_sysfs, base))
		return -ENOMEM;

	/* Removed nodes are only hidden: a device registered again under the
	 * same name (a hot re-plug) gets them back, refreshed, and keeps its
	 * name buffer. */
	char *devname = NULL;
	ksnprintf(path, sizeof(path), "%s/uevent", base);
	struct pfs_node *old = pfs_lookup(&g_sysfs, path);
	if (old) {
		if (!old->transient && old->show == chr_show_uevent)
			devname = (char *)old->arg;
		pfs_node_put(old);
	}
	if (!devname) {
		devname = kalloc(64);
		if (!devname)
			return -ENOMEM;
	}
	ksnprintf(devname, 64, "%s", name);
	uint64_t devnum = ((uint64_t)major << 20) | minor;

	pfs_add_file(&g_sysfs, path, chr_show_uevent, devname, devnum);
	ksnprintf(path, sizeof(path), "%s/dev", base);
	pfs_add_file(&g_sysfs, path, chr_show_dev, devname, devnum);
	if (pci) {
		ksnprintf(path, sizeof(path), "%s/device", base);
		pfs_add_link(&g_sysfs, path, "../..");
	}
	ksnprintf(path, sizeof(path), "%s/subsystem", base);
	ksnprintf(target, sizeof(target), "/sys/class/%s", class);
	pfs_add_link(&g_sysfs, path, target);

	/* /sys/dev/char/MAJ:MIN -> the directory */
	ksnprintf(path, sizeof(path), "dev/char/%u:%u", major, minor);
	ksnprintf(target, sizeof(target), "/sys/%s", base);
	pfs_add_link(&g_sysfs, path, target);
	/* /sys/class/<class>/<name> -> the directory */
	ksnprintf(path, sizeof(path), "class/%s/%s", class, bn);
	pfs_add_link(&g_sysfs, path, target);
	return 0;
}

void sysfs_remove_char_device(const char *name, uint32_t major, uint32_t minor,
			      const char *class, const pci_device_t *pci)
{
	char base[64], path[128];
	const char *bn = chr_base(name, class, pci, base, sizeof(base));

	ksnprintf(path, sizeof(path), "class/%s/%s", class, bn);
	(void)pfs_remove(&g_sysfs, path);
	ksnprintf(path, sizeof(path), "dev/char/%u:%u", major, minor);
	(void)pfs_remove(&g_sysfs, path);
	(void)pfs_remove(&g_sysfs, base);
}

int sysfs_add_class_device(const char *class, const char *name,
			   const pci_device_t *pci, char *base, size_t cap)
{
	char path[128], target[128];

	if (pci) {
		char pcirel[64];
		pci_relpath(pci, pcirel, sizeof(pcirel));
		ksnprintf(base, cap, "%s/%s/%s", pcirel, class, name);
	} else {
		ksnprintf(base, cap, "devices/virtual/%s/%s", class, name);
	}
	if (!pfs_mkdir(&g_sysfs, base))
		return -ENOMEM;
	if (pci) {
		ksnprintf(path, sizeof(path), "%s/device", base);
		pfs_add_link(&g_sysfs, path, "../..");
	}
	ksnprintf(path, sizeof(path), "%s/subsystem", base);
	ksnprintf(target, sizeof(target), "/sys/class/%s", class);
	pfs_add_link(&g_sysfs, path, target);
	ksnprintf(path, sizeof(path), "class/%s", class);
	pfs_mkdir(&g_sysfs, path);
	ksnprintf(path, sizeof(path), "class/%s/%s", class, name);
	ksnprintf(target, sizeof(target), "/sys/%s", base);
	pfs_add_link(&g_sysfs, path, target);
	return 0;
}

/* ---- /sys/class/hwmon ---- */

/*
 * The class directory of hardware monitors: hwmon<N> for every monitor a
 * driver registered, each a link to the monitor's own directory (which
 * the driver serves, e.g. under its device).  N comes from one number
 * space for all drivers, lowest free first, as tools expect.  Dynamic:
 * a monitor that goes away disappears from the listing at once.
 */
#define SYSFS_HWMON_MAX 128
#define SYSFS_HWMON_TARGET 112
static char g_hwmon_target[SYSFS_HWMON_MAX][SYSFS_HWMON_TARGET];
static uint8_t g_hwmon_used[SYSFS_HWMON_MAX];
static spinlock_t g_hwmon_lock = SPINLOCK_INIT("sysfs_hwmon");

int sysfs_hwmon_register(const char *parent)
{
	uint64_t fl;
	int id = -ENOSPC;

	/* Room for "/hwmon<NNN>" after the parent. */
	if (!parent || parent[0] != '/' ||
	    kstrlen(parent) + 10 >= SYSFS_HWMON_TARGET)
		return -EINVAL;
	spin_lock_irqsave(&g_hwmon_lock, &fl);
	for (int i = 0; i < SYSFS_HWMON_MAX; i++) {
		if (g_hwmon_used[i])
			continue;
		ksnprintf(g_hwmon_target[i], SYSFS_HWMON_TARGET, "%s/hwmon%d",
			  parent, i);
		g_hwmon_used[i] = 1;
		id = i;
		break;
	}
	spin_unlock_irqrestore(&g_hwmon_lock, fl);
	return id;
}

void sysfs_hwmon_unregister(int id)
{
	uint64_t fl;

	if (id < 0 || id >= SYSFS_HWMON_MAX)
		return;
	spin_lock_irqsave(&g_hwmon_lock, &fl);
	WARN_ON(!g_hwmon_used[id]);
	g_hwmon_used[id] = 0;
	g_hwmon_target[id][0] = 0;
	spin_unlock_irqrestore(&g_hwmon_lock, fl);
}

static int sysfs_hwmon_list(struct pfs_node *dir, unsigned *cursor,
			    char *name, long cap, int *type)
{
	uint64_t fl;
	int found = 0;

	(void)dir;
	spin_lock_irqsave(&g_hwmon_lock, &fl);
	for (unsigned i = *cursor; i < SYSFS_HWMON_MAX; i++) {
		if (!g_hwmon_used[i])
			continue;
		ksnprintf(name, (size_t)cap, "hwmon%u", i);
		*type = DT_LNK;
		*cursor = i + 1;
		found = 1;
		break;
	}
	spin_unlock_irqrestore(&g_hwmon_lock, fl);
	return found;
}

static struct pfs_node *sysfs_hwmon_lookup(struct pfs_node *dir,
					   const char *name)
{
	char target[SYSFS_HWMON_TARGET];
	struct pfs_node *n;
	unsigned id = 0;
	const char *p;
	uint64_t fl;

	if (kstrncmp(name, "hwmon", 5) != 0)
		return NULL;
	p = name + 5;
	if (*p < '0' || *p > '9' || (*p == '0' && p[1]))
		return NULL;
	while (*p >= '0' && *p <= '9') {
		id = id * 10 + (unsigned)(*p++ - '0');
		if (id >= SYSFS_HWMON_MAX)
			return NULL;
	}
	if (*p)
		return NULL;
	target[0] = 0;
	spin_lock_irqsave(&g_hwmon_lock, &fl);
	if (g_hwmon_used[id])
		ksnprintf(target, sizeof(target), "%s", g_hwmon_target[id]);
	spin_unlock_irqrestore(&g_hwmon_lock, fl);
	if (!target[0])
		return NULL;
	n = pfs_node_new(dir->fs, dir, name, PFS_LINK);
	if (n)
		ksnprintf(n->link, sizeof(n->link), "%s", target);
	return n;
}

/* /sys/devices/system/cpu: the processor lists and each processor's
 * highest clock.  The lists are read at open time, so they are right
 * whether read before or after the application processors came up. */
static long show_cpu_range(struct pfs_node *n, char *buf, long cap)
{
	uint32_t ncpu = smp_get_cpu_count();

	(void)n;
	if (ncpu <= 1)
		return pfs_printf(buf, cap, 0, "0\n");
	return pfs_printf(buf, cap, 0, "0-%u\n", ncpu - 1);
}

/* The highest clock of a processor in kHz, else the measured time stamp
 * counter rate.  0 = not known. */
static uint64_t sysfs_cpu_max_khz(uint32_t cpu)
{
	return cpu_clock_max_khz(cpu, lapic_get_tsc_freq() / 1000ULL);
}

static long show_cpu_max_freq(struct pfs_node *n, char *buf, long cap)
{
	return pfs_printf(buf, cap, 0, "%llu\n",
			  (unsigned long long)sysfs_cpu_max_khz(
				  (uint32_t)n->arg2));
}

static long show_cpu_meltdown(struct pfs_node *n, char *buf, long cap)
{
	(void)n;
	return pfs_printf(buf, cap, 0, "%s\n", pti_meltdown_text());
}

void sysfs_cpu_init(void)
{
	uint32_t ncpu = smp_get_cpu_count();
	bool freq_known = sysfs_cpu_max_khz(0) != 0;
	char path[96];

	if (ncpu > MAX_CPUS)
		ncpu = MAX_CPUS;
	for (uint32_t i = 0; i < ncpu; i++) {
		ksnprintf(path, sizeof(path), "devices/system/cpu/cpu%u", i);
		pfs_mkdir(&g_sysfs, path);
		if (!freq_known)
			continue;
		ksnprintf(path, sizeof(path),
			  "devices/system/cpu/cpu%u/cpufreq/cpuinfo_max_freq", i);
		pfs_add_file(&g_sysfs, path, show_cpu_max_freq, NULL, i);
	}
	pfs_add_file(&g_sysfs, "devices/system/cpu/vulnerabilities/meltdown",
		     show_cpu_meltdown, NULL, 0);
}

struct pfs_node *sysfs_add_attr(const char *base, const char *name,
				pfs_show_t show, pfs_store_t store, void *arg,
				uint64_t arg2)
{
	char path[192];
	ksnprintf(path, sizeof(path), "%s/%s", base, name);
	if (store)
		return pfs_add_file_rw(&g_sysfs, path, show, store, arg, arg2);
	return pfs_add_file(&g_sysfs, path, show, arg, arg2);
}

struct pfs_node *sysfs_mkdir(const char *path)
{
	return pfs_mkdir(&g_sysfs, path);
}

struct pfs_node *sysfs_add_node(const char *path, enum pfs_type type,
				const struct pfs_node *tmpl)
{
	return pfs_add_node(&g_sysfs, path, type, tmpl);
}

void sysfs_init(void)
{
	int count = 0;
	const pci_device_t *devs = pci_get_devices(&count);

	pfs_init(&g_sysfs, "/sys");
	g_sysfs.magic = 0x62656572UL; /* SYSFS_MAGIC ("beer") */
	__atomic_store_n(&g_sysfs_pci_dir, pfs_mkdir(&g_sysfs, "bus/pci/devices"),
			 __ATOMIC_RELEASE);
	/* Physical slots: none are registered (there is no hot-plug slot
	 * driver), but the directory is part of the PCI bus layout and
	 * tools list it to name a device's slot. */
	pfs_mkdir(&g_sysfs, "bus/pci/slots");
	pfs_mkdir(&g_sysfs, "dev/char");
	pfs_mkdir(&g_sysfs, "class");
	{
		/* dynamic from the moment it exists */
		struct pfs_node hw;

		mm_memset(&hw, 0, sizeof(hw));
		hw.list = sysfs_hwmon_list;
		hw.lookup = sysfs_hwmon_lookup;
		pfs_add_node(&g_sysfs, "class/hwmon", PFS_DIR, &hw);
	}
	pfs_mkdir(&g_sysfs, "devices/virtual");
	{
		/* What the drivers show of their insides is for root: there
		 * are addresses in it. */
		struct pfs_node dbg;

		mm_memset(&dbg, 0, sizeof(dbg));
		dbg.mode = 0700;
		pfs_add_node(&g_sysfs, "kernel/debug", PFS_DIR, &dbg);
	}
	pfs_add_file(&g_sysfs, "devices/system/cpu/online", show_cpu_range,
		     NULL, 0);
	pfs_add_file(&g_sysfs, "devices/system/cpu/possible", show_cpu_range,
		     NULL, 0);
	pfs_add_file(&g_sysfs, "devices/system/cpu/present", show_cpu_range,
		     NULL, 0);
	for (int i = 0; i < count; i++)
		sysfs_add_pci(&devs[i]);
	/* /sys/block, /sys/class/block, /sys/dev/block and the disk power
	 * trigger: directories the block layer fills from its registry. */
	blk_sysfs_init();
	/* /sys/bus/usb/devices and /sys/bus/acpi: directories listed from
	 * the USB controllers' slots and the ACPI namespace. */
	usb_sysfs_init();
	acpi_sysfs_init();
	/* /sys/fs/ext4/features: what the ext4 driver offers that the
	 * e2fsprogs tools ask about before using it (online resize). */
	ext4_sysfs_init();
	vfs_register_mount("/sys", pfs_ops(&g_sysfs), "sysfs", &g_sysfs,
			   /* Shown as the conventional options, but not
			    * enforced: a program re-executes itself through
			    * /proc/self/exe, which lexically is below here. */
			   0, "ro,nosuid,nodev,noexec", 1);
}

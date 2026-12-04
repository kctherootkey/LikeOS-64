// LikeOS -- /sys/bus/acpi: the devices of the ACPI namespace and the
// drivers that drive them.
//
//   /sys/bus/acpi/devices/<id>:<NN>/   one directory per namespace device
//                                      with a _HID, named as acpi_dev_name()
//                                      names it (the I2C clients' names
//                                      "i2c-<id>:<NN>" use the same numbers)
//       hid            the _HID
//       uid            the _UID (empty when there is none)
//       cids           the _CID list, space separated (empty when none)
//       path           the full namespace path
//       status         _STA as found when the table was built, "0x0f"
//                      for a device without _STA
//       description    _STR as ASCII (empty when there is none)
//       adr            the _ADR, when the device has one
//       driver         -> ../../drivers/<name>, when a driver drives it
//       driver_error   "<driver> <errno> <text>" when a driver found the
//                      device and could not start it (empty otherwise)
//       physical_node  -> the PCI function the device describes, when
//                         it is one's firmware node
//   /sys/bus/acpi/drivers/<name>/<id>:<NN> -> ../../devices/<id>:<NN>
//
// The table is built once, the first time anything below /sys/bus/acpi is
// looked at (process context; building runs AML), and kept: LikeOS has no
// ACPI hot-plug.  Drivers record what they drive with acpi_dev_set_driver()
// (by handle, at any time) or acpi_dev_bind_ids() (by id, for the legacy
// platform devices whose drivers never see a namespace handle); the
// bindings are kept here and applied to the table when it is built.  The
// host bridges are bound when the PCI core found functions on their bus,
// the serial port when the console's UART answered.
//
// Copyright (C) 2026 The LikeOS Project

#include <kernel/hal/acpi_dev.h>
#include <kernel/hal/pci.h>
#include <kernel/hal/serial.h>
#include <kernel/fs/sysfs.h>
#include <kernel/fs/pseudofs.h>
#include <kernel/ke/mutex.h>
#include <kernel/ke/sched.h>
#include <kernel/ke/syscall.h>
#include <kernel/io/console.h>
#include <kernel/mm/memory.h>
#include <kernel/uapi/dirent.h>
#include <kernel/uapi/status.h>

#define ACPI_SYSFS_DESC_LEN 128
#define ACPI_SYSFS_NAME_LEN (ACPI_ID_LEN + 12)
#define ACPI_BIND_HANDLES 64
#define ACPI_BIND_IDS 16

struct acpi_sysfs_dev {
	void *handle;
	char name[ACPI_SYSFS_NAME_LEN];
	char hid[ACPI_ID_LEN];
	char uid[ACPI_ID_LEN];
	char cid[ACPI_DEV_MAX_CIDS][ACPI_ID_LEN];
	int ncids;
	char path[ACPI_PATH_LEN];
	char desc[ACPI_SYSFS_DESC_LEN];
	uint64_t adr;
	uint32_t sta;
	uint8_t has_adr;
	const pci_device_t *pci; /* physical_node */
	/* g_bind_lock: by handle (wins), by id or rule */
	const char *drv_handle;
	const char *drv_auto;
};

/* The table: written once under g_build_lock, then published (g_built);
 * the entries' driver fields change under g_bind_lock afterwards. */
static DEFINE_MUTEX(g_build_lock);
static struct acpi_sysfs_dev *g_devs;
static int g_ndevs;
static int g_built;

/* Bindings by handle, kept for good (the table may be built after
 * them, and is looked up through them when it is). */
static spinlock_t g_bind_lock = SPINLOCK_INIT("acpi_bind");
static struct {
	void *handle;
	const char *name;
} g_hbind[ACPI_BIND_HANDLES];
static int g_nhbind;

/* Bindings by id: slots taken with an atomic increment and published
 * with `ready', so a caller needs no lock at all. */
static struct {
	const char *const *ids;
	uint16_t io_base;
	const char *name;
	int ready;
} g_idbind[ACPI_BIND_IDS];
static int g_nidbind;
static int g_idbind_applied; /* g_build_lock */

/* Failures, by handle and by ids (g_bind_lock).  Kept for good, like the
 * bindings: the table may be built after them. */
static struct {
	void *handle;
	char line[SYSFS_DRIVER_ERROR_LEN];
} g_herr[ACPI_BIND_HANDLES];
static int g_nherr;
static struct {
	const char *const *ids;
	char line[SYSFS_DRIVER_ERROR_LEN];
} g_iderr[ACPI_BIND_IDS];
static int g_niderr;

static const char *const g_host_bridge_ids[] = { "PNP0A03", "PNP0A08",
						 NULL };
static const char *const g_serial_ids[] = { "PNP0501", NULL };

/* ---- binding API ---- */

int acpi_dev_set_driver(void *handle, const char *name)
{
	uint64_t fl;
	int i, rc = 0;

	if (!handle)
		return -EINVAL;
	spin_lock_irqsave(&g_bind_lock, &fl);
	for (i = 0; i < g_nhbind; i++)
		if (g_hbind[i].handle == handle)
			break;
	if (i < g_nhbind) {
		if (name) {
			g_hbind[i].name = name;
		} else {
			g_hbind[i] = g_hbind[g_nhbind - 1];
			g_nhbind--;
		}
	} else if (name) {
		if (g_nhbind < ACPI_BIND_HANDLES) {
			g_hbind[g_nhbind].handle = handle;
			g_hbind[g_nhbind].name = name;
			g_nhbind++;
		} else {
			rc = -ENOSPC;
		}
	}
	if (!rc && __atomic_load_n(&g_built, __ATOMIC_ACQUIRE))
		for (i = 0; i < g_ndevs; i++)
			if (g_devs[i].handle == handle)
				g_devs[i].drv_handle = name;
	spin_unlock_irqrestore(&g_bind_lock, fl);
	return rc;
}

int acpi_dev_bind_ids(const char *const *ids, uint16_t io_base,
		      const char *name)
{
	int i;

	if (!ids || !name)
		return -EINVAL;
	i = __atomic_fetch_add(&g_nidbind, 1, __ATOMIC_RELAXED);
	if (i >= ACPI_BIND_IDS)
		return -ENOSPC;
	g_idbind[i].ids = ids;
	g_idbind[i].io_base = io_base;
	g_idbind[i].name = name;
	__atomic_store_n(&g_idbind[i].ready, 1, __ATOMIC_RELEASE);
	return 0;
}

int acpi_dev_set_driver_error(void *handle, const char *driver, int err,
			      const char *text)
{
	char line[SYSFS_DRIVER_ERROR_LEN];
	int clear = err == 0 && !text;
	uint64_t fl;
	int i, rc = 0;

	if (!handle)
		return -EINVAL;
	if (!clear)
		sysfs_driver_error_line(line, sizeof(line), driver, err, text);
	spin_lock_irqsave(&g_bind_lock, &fl);
	for (i = 0; i < g_nherr; i++)
		if (g_herr[i].handle == handle)
			break;
	if (clear) {
		if (i < g_nherr &&
		    (!driver || sysfs_driver_error_owned(g_herr[i].line, driver))) {
			g_herr[i] = g_herr[g_nherr - 1];
			g_nherr--;
		}
	} else if (i < g_nherr || g_nherr < ACPI_BIND_HANDLES) {
		if (i == g_nherr)
			g_nherr++;
		g_herr[i].handle = handle;
		kmemcpy(g_herr[i].line, line, sizeof(line));
	} else {
		rc = -ENOSPC;
	}
	spin_unlock_irqrestore(&g_bind_lock, fl);
	return rc;
}

/* The text of a driver_error line: what follows "<driver> <errno> ". */
static const char *drverr_text(const char *line)
{
	for (int spaces = 0; *line && spaces < 2; line++)
		if (*line == ' ')
			spaces++;
	return line;
}

int acpi_dev_clear_driver_error_text(void *handle, const char *driver,
				     const char *text)
{
	char want[SYSFS_DRIVER_ERROR_LEN];
	uint64_t fl;
	int i;

	if (!handle || !driver || !text)
		return -EINVAL;
	sysfs_driver_error_line(want, sizeof(want), driver, -EIO, text);
	spin_lock_irqsave(&g_bind_lock, &fl);
	for (i = 0; i < g_nherr; i++)
		if (g_herr[i].handle == handle)
			break;
	if (i < g_nherr && sysfs_driver_error_owned(g_herr[i].line, driver) &&
	    !kstrcmp(drverr_text(g_herr[i].line), drverr_text(want))) {
		g_herr[i] = g_herr[g_nherr - 1];
		g_nherr--;
	}
	spin_unlock_irqrestore(&g_bind_lock, fl);
	return 0;
}

int acpi_dev_ids_set_driver_error(const char *const *ids,
				  const char *driver, int err,
				  const char *text)
{
	char line[SYSFS_DRIVER_ERROR_LEN];
	int clear = err == 0 && !text;
	uint64_t fl;
	int i, rc = 0;

	if (!ids)
		return -EINVAL;
	if (!clear)
		sysfs_driver_error_line(line, sizeof(line), driver, err, text);
	spin_lock_irqsave(&g_bind_lock, &fl);
	for (i = 0; i < g_niderr; i++)
		if (g_iderr[i].ids == ids)
			break;
	if (clear) {
		if (i < g_niderr &&
		    (!driver || sysfs_driver_error_owned(g_iderr[i].line, driver))) {
			g_iderr[i] = g_iderr[g_niderr - 1];
			g_niderr--;
		}
	} else if (i < g_niderr || g_niderr < ACPI_BIND_IDS) {
		if (i == g_niderr)
			g_niderr++;
		g_iderr[i].ids = ids;
		kmemcpy(g_iderr[i].line, line, sizeof(line));
	} else {
		rc = -ENOSPC;
	}
	spin_unlock_irqrestore(&g_bind_lock, fl);
	return rc;
}

/* The id bindings that can be applied now: those up to the first one
 * still being filled in. */
static int idbind_ready_count(void)
{
	int n = __atomic_load_n(&g_nidbind, __ATOMIC_ACQUIRE), i;

	if (n > ACPI_BIND_IDS)
		n = ACPI_BIND_IDS;
	for (i = 0; i < n; i++)
		if (!__atomic_load_n(&g_idbind[i].ready, __ATOMIC_ACQUIRE))
			break;
	return i;
}

/* ---- building ---- */

static int id_eq(const char *a, const char *b)
{
	for (;; a++, b++) {
		char x = *a, y = *b;

		if (x >= 'a' && x <= 'z')
			x = (char)(x - 'a' + 'A');
		if (y >= 'a' && y <= 'z')
			y = (char)(y - 'a' + 'A');
		if (x != y)
			return 0;
		if (!x)
			return 1;
	}
}

static int dev_has_id(const struct acpi_sysfs_dev *d, const char *const *ids)
{
	for (; *ids; ids++) {
		if (id_eq(d->hid, *ids))
			return 1;
		for (int c = 0; c < d->ncids; c++)
			if (id_eq(d->cid[c], *ids))
				return 1;
	}
	return 0;
}

static int adev_has_id(const struct acpi_device *a, const char *const *ids)
{
	for (; *ids; ids++) {
		if (a->has_hid && id_eq(a->hid, *ids))
			return 1;
		for (int c = 0; c < a->ncids; c++)
			if (id_eq(a->cid[c], *ids))
				return 1;
	}
	return 0;
}

/* _STR: a Unicode buffer (sometimes a plain string), folded to ASCII. */
static void read_description(void *handle, char *out, size_t cap)
{
	struct acpi_value *v = NULL;
	size_t o = 0;

	out[0] = 0;
	if (acpi_evaluate(handle, "_STR", NULL, 0, &v) || !v)
		goto done;
	if (v->type == ACPI_VALUE_BUFFER) {
		for (uint32_t i = 0; i + 1 < v->length && o + 1 < cap; i += 2) {
			uint16_t c = (uint16_t)(v->buffer[i] |
						(v->buffer[i + 1] << 8));

			if (!c)
				break;
			out[o++] = (c >= 0x20 && c < 0x7F) ? (char)c : '_';
		}
	} else if (v->type == ACPI_VALUE_STRING) {
		for (uint32_t i = 0; i < v->length && o + 1 < cap; i++) {
			unsigned char c = (unsigned char)v->string[i];

			out[o++] = (c >= 0x20 && c < 0x7F) ? (char)c : '_';
		}
	}
	while (o > 0 && out[o - 1] == ' ')
		o--;
	out[o] = 0;
done:
	acpi_value_free(v);
}

static const pci_device_t *pci_at(uint32_t seg, unsigned bus, unsigned dev,
				  unsigned fn)
{
	int count = 0;
	const pci_device_t *t = pci_get_devices(&count);

	for (int i = 0; t && i < count; i++)
		if (!t[i].is_removed && t[i].segment == seg && t[i].bus == bus &&
		    t[i].device == dev && t[i].function == fn)
			return &t[i];
	return NULL;
}

static int pci_bus_populated(uint32_t seg, unsigned bus)
{
	int count = 0;
	const pci_device_t *t = pci_get_devices(&count);

	for (int i = 0; t && i < count; i++)
		if (!t[i].is_removed && t[i].segment == seg && t[i].bus == bus)
			return 1;
	return 0;
}

/* A host bridge's segment and root bus (_SEG, _BBN; 0 when absent). */
static void host_bridge_bus(void *handle, uint32_t *seg, unsigned *bus)
{
	uint64_t v;

	*seg = 0;
	*bus = 0;
	if (!acpi_evaluate_integer(handle, "_SEG", NULL, 0, &v))
		*seg = (uint32_t)v;
	if (!acpi_evaluate_integer(handle, "_BBN", NULL, 0, &v))
		*bus = (unsigned)(v & 0xFF);
}

static const pci_device_t *pci_of_adr(void *parent, uint64_t adr, int depth);

/* The PCI bus below a namespace device: a host bridge's root bus, or the
 * secondary bus of the bridge function it describes.  0 or -1. */
static int bus_below(void *handle, int depth, uint32_t *seg, unsigned *bus)
{
	struct acpi_device *a = acpi_dev_from_handle(handle);
	int rc = -1;

	if (!a)
		return -1;
	if (adev_has_id(a, g_host_bridge_ids)) {
		host_bridge_bus(handle, seg, bus);
		rc = 0;
	} else if (a->has_adr && depth < 8) {
		const pci_device_t *p =
			pci_of_adr(acpi_handle_parent(handle), a->adr, depth + 1);

		if (p && p->hdr_type == 1) {
			*seg = p->segment;
			*bus = pci_cfg_read8(p, 0x19); /* secondary bus */
			rc = 0;
		}
	}
	acpi_dev_put(a);
	return rc;
}

/* The PCI function whose firmware node is the child with `adr' of
 * `parent', or NULL. */
static const pci_device_t *pci_of_adr(void *parent, uint64_t adr, int depth)
{
	uint32_t seg;
	unsigned bus;

	if (!parent || bus_below(parent, depth, &seg, &bus))
		return NULL;
	if (((adr >> 16) & 0xFFFF) > 31 || (adr & 0xFFFF) > 7)
		return NULL;
	return pci_at(seg, bus, (unsigned)((adr >> 16) & 0xFFFF),
		      (unsigned)(adr & 0xFFFF));
}

/* The start of the device's first I/O range in _CRS, 0 when none. */
static uint64_t first_io_base(void *handle)
{
	struct acpi_res_list res;
	const struct acpi_res *r;
	uint64_t base = 0;

	mm_memset(&res, 0, sizeof(res));
	if (acpi_get_resources(handle, "_CRS", &res))
		return 0;
	r = acpi_res_find(&res, ACPI_RES_IO, 0);
	if (r)
		base = r->io.start;
	acpi_dev_free_resource_list(&res);
	return base;
}

static void apply_ids(const char **autos, struct acpi_sysfs_dev *devs, int n,
		      const char *const *ids, uint16_t io_base, const char *name)
{
	for (int i = 0; i < n; i++) {
		struct acpi_sysfs_dev *d = &devs[i];

		if (!(d->sta & ACPI_DEV_STA_PRESENT) || !dev_has_id(d, ids))
			continue;
		if (io_base && first_io_base(d->handle) != io_base)
			continue;
		autos[i] = name;
	}
}

/* The drivers that follow from ids and rules, into devs[].drv_auto.
 * g_build_lock held; runs AML. */
static void resolve_auto(struct acpi_sysfs_dev *devs, int n)
{
	const char **autos;
	int nid = idbind_ready_count();
	uint64_t fl;

	autos = kcalloc(n ? (size_t)n : 1, sizeof(*autos));
	if (!autos)
		return;
	/* The host bridges the PCI core enumerated a bus of. */
	for (int i = 0; i < n; i++) {
		uint32_t seg;
		unsigned bus;

		if (!(devs[i].sta & ACPI_DEV_STA_PRESENT) ||
		    !dev_has_id(&devs[i], g_host_bridge_ids))
			continue;
		host_bridge_bus(devs[i].handle, &seg, &bus);
		if (pci_bus_populated(seg, bus))
			autos[i] = "pci_root";
	}
	/* The console's UART. */
	if (serial_is_available())
		apply_ids(autos, devs, n, g_serial_ids, 0x3F8, "serial");
	/* What the drivers asked for; a later binding wins. */
	for (int b = 0; b < nid; b++)
		apply_ids(autos, devs, n, g_idbind[b].ids, g_idbind[b].io_base,
			  g_idbind[b].name);
	spin_lock_irqsave(&g_bind_lock, &fl);
	for (int i = 0; i < n; i++)
		devs[i].drv_auto = autos[i];
	spin_unlock_irqrestore(&g_bind_lock, fl);
	__atomic_store_n(&g_idbind_applied, nid, __ATOMIC_RELAXED);
	kfree(autos);
}

static void fill_dev(struct acpi_sysfs_dev *d, const struct acpi_device *a,
		     const struct acpi_dev_name_info *ni)
{
	d->handle = a->handle;
	ksnprintf(d->name, sizeof(d->name), "%s:%02x", ni->id,
		  (unsigned int)ni->instance);
	kmemcpy(d->hid, a->hid, sizeof(d->hid));
	if (a->has_uid)
		kmemcpy(d->uid, a->uid, sizeof(d->uid));
	for (int c = 0; c < a->ncids && c < ACPI_DEV_MAX_CIDS; c++)
		kmemcpy(d->cid[c], a->cid[c], sizeof(d->cid[c]));
	d->ncids = a->ncids < ACPI_DEV_MAX_CIDS ? a->ncids : ACPI_DEV_MAX_CIDS;
	kmemcpy(d->path, a->path, sizeof(d->path));
	d->sta = a->sta;
	d->adr = a->adr;
	d->has_adr = a->has_adr;
	read_description(a->handle, d->desc, sizeof(d->desc));
}

/* g_build_lock held. */
static int build_locked(void)
{
	struct acpi_dev_name_info *names = NULL;
	struct acpi_device **adevs = NULL;
	struct acpi_sysfs_dev *devs = NULL;
	int nn, n = 0, k = 0;
	uint64_t fl;

	nn = acpi_dev_names_copy(&names);
	if (nn < 0)
		return nn;
	if (nn > 0) {
		adevs = kcalloc((size_t)nn, sizeof(*adevs));
		if (!adevs) {
			kfree(names);
			return -ENOMEM;
		}
	}
	for (int i = 0; i < nn; i++) {
		struct acpi_device *a = acpi_dev_from_handle(names[i].handle);

		if (a && a->has_hid && names[i].id[0]) {
			adevs[i] = a;
			n++;
		} else if (a) {
			acpi_dev_put(a);
		}
	}
	devs = kcalloc(n ? (size_t)n : 1, sizeof(*devs));
	if (!devs) {
		for (int i = 0; i < nn; i++)
			if (adevs[i])
				acpi_dev_put(adevs[i]);
		kfree(adevs);
		kfree(names);
		return -ENOMEM;
	}
	for (int i = 0; i < nn; i++) {
		if (!adevs[i])
			continue;
		fill_dev(&devs[k++], adevs[i], &names[i]);
		acpi_dev_put(adevs[i]);
	}
	kfree(adevs);
	kfree(names);

	for (int i = 0; i < n; i++)
		if (devs[i].has_adr)
			devs[i].pci = pci_of_adr(acpi_handle_parent(devs[i].handle),
						 devs[i].adr, 0);
	resolve_auto(devs, n);

	/* Publish, with the bindings by handle made so far. */
	spin_lock_irqsave(&g_bind_lock, &fl);
	for (int b = 0; b < g_nhbind; b++)
		for (int i = 0; i < n; i++)
			if (devs[i].handle == g_hbind[b].handle)
				devs[i].drv_handle = g_hbind[b].name;
	g_devs = devs;
	g_ndevs = n;
	__atomic_store_n(&g_built, 1, __ATOMIC_RELEASE);
	spin_unlock_irqrestore(&g_bind_lock, fl);
	return 0;
}

/* The table, built (and id bindings made since applied) on demand.  0 or
 * -errno (no ACPI). */
static int acpi_sysfs_ready(void)
{
	int rc = 0;

	if (__atomic_load_n(&g_built, __ATOMIC_ACQUIRE) &&
	    idbind_ready_count() == __atomic_load_n(&g_idbind_applied,
						    __ATOMIC_RELAXED))
		return 0;
	if (!acpi_dev_ready())
		return -ENODEV;
	mutex_lock(&g_build_lock);
	if (!g_built)
		rc = build_locked();
	else if (idbind_ready_count() != g_idbind_applied)
		resolve_auto(g_devs, g_ndevs);
	mutex_unlock(&g_build_lock);
	return rc;
}

/* The driver of entry i (g_bind_lock held). */
static const char *drv_of(int i)
{
	return g_devs[i].drv_handle ? g_devs[i].drv_handle : g_devs[i].drv_auto;
}

static const char *driver_name(int i)
{
	const char *d;
	uint64_t fl;

	spin_lock_irqsave(&g_bind_lock, &fl);
	d = drv_of(i);
	spin_unlock_irqrestore(&g_bind_lock, fl);
	return d;
}

static int find_dev(const char *name)
{
	for (int i = 0; i < g_ndevs; i++)
		if (!kstrcmp(g_devs[i].name, name))
			return i;
	return -1;
}

/* ---- a device's directory ---- */

enum {
	AA_HID,
	AA_UID,
	AA_CIDS,
	AA_PATH,
	AA_STATUS,
	AA_DESC,
	AA_ADR,
	AA_DRIVER,
	AA_PHYS,
	AA_DRIVER_ERROR,
	AA_N
};

static const char *const g_attr_names[AA_N] = {
	[AA_HID] = "hid",	    [AA_UID] = "uid",
	[AA_CIDS] = "cids",	    [AA_PATH] = "path",
	[AA_STATUS] = "status",	    [AA_DESC] = "description",
	[AA_ADR] = "adr",	    [AA_DRIVER] = "driver",
	[AA_PHYS] = "physical_node",
	[AA_DRIVER_ERROR] = "driver_error",
};

static int attr_present(int i, int a)
{
	switch (a) {
	case AA_ADR:
		return g_devs[i].has_adr;
	case AA_DRIVER:
		return driver_name(i) != NULL;
	case AA_PHYS:
		return g_devs[i].pci != NULL;
	default:
		return 1;
	}
}

/* The failure recorded for a device: by its handle, else by an id it
 * carries. */
static long driver_error_show(const struct acpi_sysfs_dev *d, char *buf,
			      long cap)
{
	const char *line = NULL;
	uint64_t fl;
	long p = 0;

	spin_lock_irqsave(&g_bind_lock, &fl);
	for (int i = 0; i < g_nherr && !line; i++)
		if (g_herr[i].handle == d->handle)
			line = g_herr[i].line;
	/* by id only on a device the firmware says is present: a driver
	 * that found nothing to drive does not blame an absent node */
	for (int i = 0; i < g_niderr && !line && (d->sta & 1); i++)
		if (dev_has_id(d, g_iderr[i].ids))
			line = g_iderr[i].line;
	for (; line && line[p] && p < cap; p++)
		buf[p] = line[p];
	spin_unlock_irqrestore(&g_bind_lock, fl);
	/* The console's UART is looked for at 0x3F8 at every boot: the
	 * firmware's port there that did not answer. */
	if (!line && (d->sta & 1) && dev_has_id(d, g_serial_ids) &&
	    !serial_is_available() && first_io_base(d->handle) == 0x3F8) {
		char l[SYSFS_DRIVER_ERROR_LEN];
		int n = sysfs_driver_error_line(l, sizeof(l), "serial", -ENODEV,
						"the serial port at 0x3F8 does not answer");

		for (p = 0; p < n && p < cap; p++)
			buf[p] = l[p];
	}
	return p;
}

static long attr_show(struct pfs_node *n, char *buf, long cap)
{
	const struct acpi_sysfs_dev *d;
	int i = (int)n->arg2;
	long p = 0;

	if (!__atomic_load_n(&g_built, __ATOMIC_ACQUIRE) || i < 0 ||
	    i >= g_ndevs)
		return -ENODEV;
	d = &g_devs[i];
	switch ((int)(uintptr_t)n->arg) {
	case AA_HID:
		return pfs_printf(buf, cap, 0, "%s\n", d->hid);
	case AA_UID:
		return d->uid[0] ? pfs_printf(buf, cap, 0, "%s\n", d->uid) : 0;
	case AA_CIDS:
		for (int c = 0; c < d->ncids; c++)
			p = pfs_printf(buf, cap, p, "%s%s", c ? " " : "",
				       d->cid[c]);
		return p ? pfs_printf(buf, cap, p, "\n") : 0;
	case AA_PATH:
		return pfs_printf(buf, cap, 0, "%s\n", d->path);
	case AA_STATUS:
		return pfs_printf(buf, cap, 0, "0x%02x\n", d->sta);
	case AA_DESC:
		return d->desc[0] ? pfs_printf(buf, cap, 0, "%s\n", d->desc) : 0;
	case AA_ADR:
		return pfs_printf(buf, cap, 0, "0x%08llx\n",
				  (unsigned long long)d->adr);
	case AA_DRIVER_ERROR:
		return driver_error_show(d, buf, cap);
	default:
		return -EINVAL;
	}
}

static int dev_list(struct pfs_node *dir, unsigned *cursor, char *name,
		    long cap, int *type)
{
	int i = (int)dir->arg2;

	if (acpi_sysfs_ready() || i < 0 || i >= g_ndevs)
		return 0;
	for (unsigned a = *cursor; a < AA_N; a++) {
		if (!attr_present(i, (int)a))
			continue;
		ksnprintf(name, (size_t)cap, "%s", g_attr_names[a]);
		*type = (a == AA_DRIVER || a == AA_PHYS) ? DT_LNK : DT_REG;
		*cursor = a + 1;
		return 1;
	}
	return 0;
}

static struct pfs_node *dev_lookup(struct pfs_node *dir, const char *name)
{
	int i = (int)dir->arg2, a;
	struct pfs_node *n;
	char target[96];

	if (acpi_sysfs_ready() || i < 0 || i >= g_ndevs)
		return NULL;
	for (a = 0; a < AA_N; a++)
		if (!kstrcmp(name, g_attr_names[a]))
			break;
	if (a == AA_N)
		return NULL;
	if (a == AA_DRIVER || a == AA_PHYS) {
		if (a == AA_DRIVER) {
			const char *drv = driver_name(i);

			if (!drv)
				return NULL;
			ksnprintf(target, sizeof(target), "../../drivers/%s",
				  drv);
		} else {
			if (!g_devs[i].pci)
				return NULL;
			sysfs_pci_path(g_devs[i].pci, target, sizeof(target));
		}
		n = pfs_node_new(dir->fs, dir, name, PFS_LINK);
		if (n && pfs_set_link(n, target) != ST_OK) {
			pfs_node_put(n);
			n = NULL;
		}
		return n;
	}
	if (!attr_present(i, a))
		return NULL;
	n = pfs_node_new(dir->fs, dir, name, PFS_FILE);
	if (!n)
		return NULL;
	n->arg = (void *)(uintptr_t)a;
	n->arg2 = dir->arg2;
	n->show = attr_show;
	return n;
}

/* ---- /sys/bus/acpi/devices ---- */

static int devices_list(struct pfs_node *dir, unsigned *cursor, char *name,
			long cap, int *type)
{
	(void)dir;
	if (acpi_sysfs_ready() || *cursor >= (unsigned)g_ndevs)
		return 0;
	ksnprintf(name, (size_t)cap, "%s", g_devs[*cursor].name);
	*type = DT_DIR;
	*cursor += 1;
	return 1;
}

static struct pfs_node *devices_lookup(struct pfs_node *dir, const char *name)
{
	struct pfs_node *n;
	int i;

	if (acpi_sysfs_ready() || (i = find_dev(name)) < 0)
		return NULL;
	n = pfs_node_new(dir->fs, dir, name, PFS_DIR);
	if (!n)
		return NULL;
	n->arg2 = (uint64_t)i;
	pfs_set_dynamic(n, dev_list, dev_lookup);
	return n;
}

/* ---- /sys/bus/acpi/drivers ---- */

/* The driver directory's arg: the driver's (static) name. */
static int drv_dir_list(struct pfs_node *dir, unsigned *cursor, char *name,
			long cap, int *type)
{
	const char *drv = dir->arg;
	uint64_t fl;
	int found = 0;

	if (acpi_sysfs_ready())
		return 0;
	spin_lock_irqsave(&g_bind_lock, &fl);
	for (unsigned i = *cursor; i < (unsigned)g_ndevs; i++) {
		const char *d = drv_of((int)i);

		if (!d || kstrcmp(d, drv))
			continue;
		ksnprintf(name, (size_t)cap, "%s", g_devs[i].name);
		*type = DT_LNK;
		*cursor = i + 1;
		found = 1;
		break;
	}
	spin_unlock_irqrestore(&g_bind_lock, fl);
	return found;
}

static struct pfs_node *drv_dir_lookup(struct pfs_node *dir, const char *name)
{
	const char *drv = dir->arg, *d;
	struct pfs_node *n;
	char target[ACPI_SYSFS_NAME_LEN + 16];
	int i;

	if (acpi_sysfs_ready() || (i = find_dev(name)) < 0)
		return NULL;
	d = driver_name(i);
	if (!d || kstrcmp(d, drv))
		return NULL;
	n = pfs_node_new(dir->fs, dir, name, PFS_LINK);
	if (!n)
		return NULL;
	ksnprintf(target, sizeof(target), "../../devices/%s", g_devs[i].name);
	if (pfs_set_link(n, target) != ST_OK) {
		pfs_node_put(n);
		return NULL;
	}
	return n;
}

/* Every driver once: listed at the first device it drives. */
static int drivers_list(struct pfs_node *dir, unsigned *cursor, char *name,
			long cap, int *type)
{
	uint64_t fl;
	int found = 0;

	(void)dir;
	if (acpi_sysfs_ready())
		return 0;
	spin_lock_irqsave(&g_bind_lock, &fl);
	for (unsigned i = *cursor; i < (unsigned)g_ndevs && !found; i++) {
		const char *d = drv_of((int)i);
		int seen = 0;

		if (!d)
			continue;
		for (unsigned j = 0; j < i && !seen; j++) {
			const char *e = drv_of((int)j);

			seen = e && (e == d || !kstrcmp(e, d));
		}
		if (seen)
			continue;
		ksnprintf(name, (size_t)cap, "%s", d);
		*type = DT_DIR;
		*cursor = i + 1;
		found = 1;
	}
	spin_unlock_irqrestore(&g_bind_lock, fl);
	return found;
}

static struct pfs_node *drivers_lookup(struct pfs_node *dir, const char *name)
{
	const char *drv = NULL;
	struct pfs_node *n;
	uint64_t fl;

	if (acpi_sysfs_ready())
		return NULL;
	spin_lock_irqsave(&g_bind_lock, &fl);
	for (int i = 0; i < g_ndevs && !drv; i++) {
		const char *d = drv_of(i);

		if (d && !kstrcmp(d, name))
			drv = d;
	}
	spin_unlock_irqrestore(&g_bind_lock, fl);
	if (!drv)
		return NULL;
	n = pfs_node_new(dir->fs, dir, name, PFS_DIR);
	if (!n)
		return NULL;
	n->arg = (void *)(uintptr_t)drv;
	pfs_set_dynamic(n, drv_dir_list, drv_dir_lookup);
	return n;
}

void acpi_sysfs_init(void)
{
	struct pfs_node t;

	/* dynamic from the moment they exist */
	mm_memset(&t, 0, sizeof(t));
	t.list = devices_list;
	t.lookup = devices_lookup;
	sysfs_add_node("bus/acpi/devices", PFS_DIR, &t);
	mm_memset(&t, 0, sizeof(t));
	t.list = drivers_list;
	t.lookup = drivers_lookup;
	sysfs_add_node("bus/acpi/drivers", PFS_DIR, &t);
}

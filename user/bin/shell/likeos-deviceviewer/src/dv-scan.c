// LikeOS -- Device Viewer: gathering the devices (dv_scan_run, dv-model.h).
//
// Sources, each read below the root (DvScanInput.sysroot):
//   /sys/bus/pci/devices      every PCI function: IDs, class, the driver
//                             link, the interrupts (irq), the address
//                             ranges (resource), the bridges' secondary
//                             bus (config) for the tree by connection
//   /sys/bus/usb/devices      every USB device with its interfaces and the
//                             driver that claimed each one
//   /sys/bus/acpi/devices     every device the firmware describes, with
//                             its _STA and the driver bound to it; a node
//                             that is a PCI function's companion only adds
//                             its path to that function
//   /proc/cpuinfo             the processors
//   /proc/bus/input/devices   input devices (the I2C ones hang from their
//                             firmware node, "i2c-<name>")
//   /sys/block, /dev/disk/by-path, /sys/class/nvme
//                             the drives and the controller each is on
//   /sys/class/net            interfaces, shown on their adapter
//   /sys/class/sound          the PCI function each sound card is on, and
//                             through its node the card's inputs and
//                             outputs (DvScanInput.audio)
//   /sys/class/dmi/id         the computer and its firmware
// and the screens the window passes in.
//
// Copyright (C) 2026 The LikeOS Project

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "dv-ids.h"
#include "dv-priv.h"

#if defined(__x86_64__) || defined(__i386__)
#include <cpuid.h>
#endif

typedef struct {
	const DvScanInput *in;
	const char *root;
	const DvIds *ids;
	DvScan *scan;
	GHashTable *acpi_path;	/* firmware path -> device id */
	GHashTable *pci_bus;	/* "SSSS:BB" -> the bridge's id */
	GHashTable *pci_on_bus;	/* device id -> "SSSS:BB" */
	GPtrArray *cpu_paths;	/* firmware paths of the processors */
	GPtrArray *roots;	/* ids of the firmware's PCI roots */
	char *screen;		/* what puts the picture on the screen */
	char *screen_pci;	/* ... its PCI function, NULL: none */
} Ctx;

/* ---- reading files -------------------------------------------------------- */

static char *rpath(Ctx *c, const char *path)
{
	return g_strconcat(c->root, path, NULL);
}

/* The whole file, up to `max' bytes; NULL when it cannot be read.  Not
 * g_file_get_contents: kernel files report a size that is not theirs. */
static char *read_all(const char *path, gsize max, gsize *len)
{
	GString *s;
	char buf[4096];
	int fd = open(path, O_RDONLY | O_CLOEXEC);

	if (len)
		*len = 0;
	if (fd < 0)
		return NULL;
	s = g_string_new(NULL);
	for (;;) {
		ssize_t n = read(fd, buf, sizeof(buf));

		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0) {
			close(fd);
			g_string_free(s, TRUE);
			return NULL;
		}
		if (n == 0)
			break;
		g_string_append_len(s, buf, n);
		if (s->len >= max) {
			g_string_truncate(s, max);
			break;
		}
	}
	close(fd);
	if (len)
		*len = s->len;
	return g_string_free(s, FALSE);
}

/* A one-value attribute: the text without white space around it, NUL
 * bytes ending it.  NULL when absent. */
static char *attr(const char *dir, const char *name)
{
	char *path = g_build_filename(dir, name, NULL);
	char *s = read_all(path, 64 * 1024, NULL);

	g_free(path);
	if (s)
		g_strstrip(s);
	return s;
}

/* An attribute that is a non-empty text, else NULL. */
static char *attr_text(const char *dir, const char *name)
{
	char *s = attr(dir, name);

	if (s && !*s) {
		g_free(s);
		return NULL;
	}
	return s;
}

static gboolean parse_hex(const char *s, guint *out)
{
	char *end;
	unsigned long v;

	if (!s || !*s)
		return FALSE;
	errno = 0;
	v = strtoul(s, &end, 16);
	if (errno || end == s)
		return FALSE;
	while (*end == ' ' || *end == '\n')
		end++;
	if (*end)
		return FALSE;
	*out = (guint)v;
	return TRUE;
}

static gboolean attr_hex(const char *dir, const char *name, guint *out)
{
	char *s = attr(dir, name);
	gboolean ok = parse_hex(s, out);

	g_free(s);
	return ok;
}

/* What the link points at, or NULL. */
static char *link_target(const char *path)
{
	char buf[PATH_MAX];
	ssize_t n = readlink(path, buf, sizeof(buf) - 1);

	if (n <= 0)
		return NULL;
	buf[n] = '\0';
	return g_strdup(buf);
}

static char *link_base(const char *dir, const char *name)
{
	char *path = g_build_filename(dir, name, NULL);
	char *t = link_target(path);
	char *b = NULL;

	g_free(path);
	if (t) {
		while (*t && t[strlen(t) - 1] == '/')
			t[strlen(t) - 1] = '\0';
		b = g_path_get_basename(t);
		g_free(t);
	}
	return b;
}

static gint cmp_str(gconstpointer a, gconstpointer b)
{
	return strcmp(*(char *const *)a, *(char *const *)b);
}

/* The names in a directory, sorted; empty when it cannot be read. */
static GPtrArray *list_dir(const char *path)
{
	GPtrArray *names = g_ptr_array_new_with_free_func(g_free);
	GDir *d = g_dir_open(path, 0, NULL);
	const char *n;

	if (!d)
		return names;
	while ((n = g_dir_read_name(d)))
		g_ptr_array_add(names, g_strdup(n));
	g_dir_close(d);
	g_ptr_array_sort(names, cmp_str);
	return names;
}

static gboolean is_dir(const char *path)
{
	struct stat st;

	return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

/* "SSSS:BB:DD.F" */
static gboolean is_pci_addr(const char *s)
{
	static const char form[] = "hhhh:hh:hh.h";

	if (strlen(s) != sizeof(form) - 1)
		return FALSE;
	for (guint i = 0; i < sizeof(form) - 1; i++) {
		if (form[i] == 'h' ? !g_ascii_isxdigit(s[i]) : s[i] != form[i])
			return FALSE;
	}
	return TRUE;
}

/* The last component of `p' that is a PCI address, or NULL. */
static char *pci_in_path(const char *p)
{
	char **parts = g_strsplit(p, "/", -1);
	char *found = NULL;

	for (guint i = 0; parts[i]; i++)
		if (is_pci_addr(parts[i])) {
			g_free(found);
			found = g_strdup(parts[i]);
		}
	g_strfreev(parts);
	return found;
}

/* The PCI function a link leads to: its target names it, or the resolved
 * path passes through it.  NULL if neither. */
static char *link_pci(const char *path)
{
	char *t = link_target(path);
	char *addr = NULL;

	if (t) {
		char *b = g_path_get_basename(t);

		if (is_pci_addr(b))
			addr = b;
		else
			g_free(b);
		/* a link into a PCI function's directory */
		if (!addr && t[0] == '/')
			addr = pci_in_path(t);
		g_free(t);
	}
	if (!addr) {
		char *real = realpath(path, NULL);

		if (real) {
			addr = pci_in_path(real);
			free(real);
		}
	}
	return addr;
}

static DvDevice *add_device(Ctx *c, DvDevice *d)
{
	g_ptr_array_add(c->scan->devices, d);
	g_hash_table_replace(c->scan->by_id, d->id, d);
	return d;
}

static DvDevice *find(Ctx *c, const char *id)
{
	return g_hash_table_lookup(c->scan->by_id, id);
}

static char *size_text(guint64 bytes)
{
	char *h = g_format_size_full(bytes, G_FORMAT_SIZE_DEFAULT);
	char *s = g_strdup_printf("%s (%" G_GUINT64_FORMAT " bytes)", h, bytes);

	g_free(h);
	return s;
}

/* ---- PCI ------------------------------------------------------------------ */

static DvCategory pci_category(guint cls, guint sub)
{
	switch (cls) {
	case 0x00:
		return sub == 0x01 ? DV_CAT_GRAPHICS : DV_CAT_OTHER;
	case 0x01:
	case 0x0e:
		return DV_CAT_STORAGE;
	case 0x02:
		return DV_CAT_NETWORK;
	case 0x03:
		return DV_CAT_GRAPHICS;
	case 0x04:
		return DV_CAT_SOUND;
	case 0x05:
	case 0x06:
	case 0x0b:
	case 0x11:
	case 0x12:
		return DV_CAT_SYSTEM;
	case 0x07:
		return sub <= 0x01 ? DV_CAT_PORTS : sub == 0x03 ?
						DV_CAT_OTHER :
						DV_CAT_SYSTEM;
	case 0x08:
		return sub == 0x05 ? DV_CAT_STORAGE : DV_CAT_SYSTEM;
	case 0x09:
		return DV_CAT_INPUT;
	case 0x0c:
		switch (sub) {
		case 0x03:
		case 0x0a:
			return DV_CAT_USB;
		case 0x04:
			return DV_CAT_STORAGE;
		case 0x00:
		case 0x09:
			return DV_CAT_OTHER;
		default:
			return DV_CAT_SYSTEM;
		}
	case 0x0d:
		return sub == 0x11 ? DV_CAT_BLUETOOTH : DV_CAT_NETWORK;
	case 0x10:
		return DV_CAT_SECURITY;
	default:
		return DV_CAT_OTHER;
	}
}

/* Functions the PCI core itself looks after: the host bridge, the bridges
 * to further PCI buses and the bridge to the legacy (LPC/ISA) bus. */
static gboolean pci_system_managed(guint cls, guint sub)
{
	return cls == 0x06 &&
	       (sub == 0x00 || sub == 0x01 || sub == 0x04 || sub == 0x09);
}

/* The words the type line uses where pci.ids has no class name. */
static const char *pci_category_noun(DvCategory cat)
{
	switch (cat) {
	case DV_CAT_STORAGE:
		return "Storage controller";
	case DV_CAT_NETWORK:
		return "Network controller";
	case DV_CAT_GRAPHICS:
		return "Graphics adapter";
	case DV_CAT_SOUND:
		return "Multimedia controller";
	case DV_CAT_USB:
		return "USB controller";
	case DV_CAT_SYSTEM:
		return "System device";
	default:
		return "PCI device";
	}
}

static void pci_resources(DvDevice *d, const char *dir, guint cls)
{
	char *path = g_build_filename(dir, "resource", NULL);
	char *text = read_all(path, 16 * 1024, NULL);
	char *irq;

	g_free(path);
	if (text) {
		char **lines = g_strsplit(text, "\n", -1);

		for (guint i = 0; lines[i]; i++) {
			unsigned long long start, end, flags;

			if (sscanf(lines[i], "%llx %llx %llx", &start, &end,
				   &flags) != 3 ||
			    !start)
				continue;
			/* The kernel reports the size it measured before a
			 * driver bound; bridges are never measured and get
			 * one page: for them only the start is known. */
			gboolean sized = end > start &&
					 !(cls == 0x06 && end - start + 1 == 0x1000);

			if (flags & 0x100) {
				if (sized)
					dv_res_add(d, "I/O ports",
						   "0x%04llX \xe2\x80\x93 0x%04llX",
						   start, end);
				else
					dv_res_add(d, "I/O ports",
						   "From 0x%04llX", start);
			} else if (flags & 0x200) {
				if (sized)
					dv_res_add(d, "Memory",
						   "0x%llX \xe2\x80\x93 0x%llX",
						   start, end);
				else
					dv_res_add(d, "Memory", "From 0x%llX",
						   start);
			}
		}
		g_strfreev(lines);
		g_free(text);
	}

	/* "msi 3: 48 49 50", "msix 5: ...", "intx 16", "none" */
	irq = attr(dir, "irq");
	if (irq) {
		char *colon = strchr(irq, ':');
		gboolean msix = g_str_has_prefix(irq, "msix");

		if (g_str_has_prefix(irq, "intx ")) {
			dv_res_add(d, "Interrupt", "Line %s",
				   g_strstrip(irq + 5));
		} else if ((msix || g_str_has_prefix(irq, "msi")) && colon) {
			char **v = g_strsplit_set(colon + 1, " ", -1);
			GString *list = g_string_new(NULL);
			guint n = 0;

			for (guint i = 0; v[i]; i++) {
				if (!*v[i])
					continue;
				g_string_append_printf(list, "%s%s",
						       n ? ", " : "", v[i]);
				n++;
			}
			dv_res_add(d, "Interrupt", "%s, %u vector%s: %s",
				   msix ? "MSI-X" : "MSI", n,
				   n == 1 ? "" : "s", list->str);
			g_string_free(list, TRUE);
			g_strfreev(v);
		} else if (!strcmp(irq, "msix") || !strcmp(irq, "msi")) {
			dv_res_add(d, "Interrupt", "%s, vectors not reported",
				   msix ? "MSI-X" : "MSI");
		} else if (!strcmp(irq, "intx")) {
			dv_res_add(d, "Interrupt", "Line (number not reported)");
		} else if (!strcmp(irq, "none")) {
			dv_res_add(d, "Interrupt", "None in use");
		} else if (*irq) {
			dv_res_add(d, "Interrupt", "%s", irq);
		}
		g_free(irq);
	}
}

/* What a driver recorded when it found the function but could not start
 * it, or started it only in part (kernel/fs/sysfs.c, driver_error): one
 * line "<driver> <errno> <sentence>".  FALSE when there is nothing. */
static gboolean driver_error(const char *dir, char **drv, int *err,
			     char **text)
{
	char *line = attr_text(dir, "driver_error");
	char **f;
	gboolean ok = FALSE;

	*drv = *text = NULL;
	*err = 0;
	if (!line)
		return FALSE;
	f = g_strsplit(line, " ", 3);
	if (f[0] && *f[0] && f[1]) {
		*drv = g_strdup(f[0]);
		*err = atoi(f[1]);
		*text = f[2] ? g_strstrip(g_strdup(f[2])) : g_strdup("");
		ok = TRUE;
	}
	g_strfreev(f);
	g_free(line);
	return ok;
}

/* The driver's sentence as the status's second line: a capital first, a
 * full stop last, and the error the kernel returned. */
static char *driver_error_note(int err, const char *text)
{
	GString *s = g_string_new(text);

	if (s->len) {
		s->str[0] = g_ascii_toupper(s->str[0]);
		if (s->str[s->len - 1] != '.')
			g_string_append_c(s, '.');
	}
	if (err < 0)
		g_string_append_printf(s, "%sError %d: %s.", s->len ? " " : "",
				       err, g_strerror(-err));
	return g_string_free(s, FALSE);
}

static void scan_pci(Ctx *c)
{
	char *base = rpath(c, "/sys/bus/pci/devices");
	GPtrArray *names = list_dir(base);

	for (guint i = 0; i < names->len; i++) {
		const char *addr = g_ptr_array_index(names, i);
		char *dir, *drv, *id, *config;
		guint vendor = 0xffff, device = 0xffff, sv = 0, sd = 0;
		guint rev = 0, class = 0, seg, bus, dev, fn;
		guint cls, sub, pif;
		const char *vn, *dn, *sn, *cn;
		char *edrv, *etext;
		int eerr;
		gsize clen = 0;
		DvDevice *d;
		gboolean have_sub;

		if (!is_pci_addr(addr) ||
		    sscanf(addr, "%x:%x:%x.%x", &seg, &bus, &dev, &fn) != 4)
			continue;
		dir = g_build_filename(base, addr, NULL);
		attr_hex(dir, "vendor", &vendor);
		attr_hex(dir, "device", &device);
		have_sub = attr_hex(dir, "subsystem_vendor", &sv) &&
			   attr_hex(dir, "subsystem_device", &sd) && sv &&
			   sv != 0xffff;
		attr_hex(dir, "revision", &rev);
		attr_hex(dir, "class", &class);
		cls = class >> 16 & 0xff;
		sub = class >> 8 & 0xff;
		pif = class & 0xff;

		drv = link_base(dir, "driver");
		if (!drv) {
			char *ue = attr(dir, "uevent");
			char *p = ue ? strstr(ue, "DRIVER=") : NULL;

			if (p && (p == ue || p[-1] == '\n')) {
				char *e = strchr(p, '\n');

				p += 7;
				drv = e ? g_strndup(p, (gsize)(e - p)) :
					  g_strdup(p);
				if (!*drv)
					g_clear_pointer(&drv, g_free);
			}
			g_free(ue);
		}

		id = g_strconcat("pci:", addr, NULL);
		d = add_device(c, dv_device_new(id, DV_BUS_PCI,
						pci_category(cls, sub)));
		dv_set(&d->sysfs, dir + strlen(c->root));

		vn = dv_ids_pci_vendor(c->ids, vendor);
		dn = dv_ids_pci_device(c->ids, vendor, device);
		sn = have_sub ? dv_ids_pci_subsystem(c->ids, vendor, device,
						     sv, sd) :
				NULL;
		cn = dv_ids_pci_class(c->ids, cls, sub, (int)pif);
		if (!cn)
			cn = pci_category_noun(d->category);
		if (dn)
			dv_set(&d->name, dn);
		else
			dv_setf(&d->name, "%s (%04x:%04x)", cn, vendor, device);
		if (vn)
			dv_set(&d->vendor, vn);
		else
			dv_setf(&d->vendor, "Vendor %04x", vendor);
		dv_set(&d->type, cn);
		if (seg)
			dv_setf(&d->location,
				"PCI segment %u, bus %u, device %u, function %u",
				seg, bus, dev, fn);
		else
			dv_setf(&d->location,
				"PCI bus %u, device %u, function %u", bus,
				dev, fn);

		if (driver_error(dir, &edrv, &eerr, &etext)) {
			/* Bound with a part that did not start, or found by
			 * its driver and not started at all. */
			d->status = drv ? DV_ST_PROBLEM : DV_ST_FAILED;
			dv_set(&d->driver, drv ? drv : edrv);
			g_free(d->note);
			d->note = driver_error_note(eerr, etext);
			dv_prop_addf(d, "Driver problem", "%s %d %s", edrv, eerr,
				     etext);
			g_free(edrv);
			g_free(etext);
		} else if (drv) {
			d->status = DV_ST_WORKING;
			dv_set(&d->driver, drv);
		} else if (pci_system_managed(cls, sub)) {
			d->status = DV_ST_SYSTEM;
			dv_set(&d->note, "The PCI core of LikeOS sets up and "
					 "uses this bridge itself.");
		} else {
			d->status = DV_ST_NO_DRIVER;
		}

		dv_prop_addf(d, "Hardware IDs",
			     "pci:v%08Xd%08Xsv%08Xsd%08Xbc%02Xsc%02Xi%02X",
			     vendor, device, sv, sd, cls, sub, pif);
		dv_prop_addf(d, "Hardware IDs", "PCI %04x:%04x", vendor,
			     device);
		if (have_sub)
			dv_prop_addf(d, "Hardware IDs",
				     "PCI %04x:%04x, subsystem %04x:%04x",
				     vendor, device, sv, sd);
		dv_prop_addf(d, "Compatible IDs", "pci:bc%02Xsc%02Xi%02X", cls,
			     sub, pif);
		dv_prop_addf(d, "Compatible IDs", "pci:bc%02Xsc%02X", cls,
			     sub);
		dv_prop_addf(d, "Class", "%06x \xe2\x80\x94 %s", class, cn);
		dv_prop_addf(d, "Revision", "%02x", rev);
		if (have_sub) {
			const char *svn = dv_ids_pci_vendor(c->ids, sv);

			if (sn)
				dv_prop_add(d, "Subsystem", sn);
			dv_prop_addf(d, "Subsystem", "%04x:%04x%s%s%s", sv, sd,
				     svn ? " (" : "", svn ? svn : "",
				     svn ? ")" : "");
		}
		dv_prop_add(d, "Bus address", addr);
		dv_prop_add(d, "Location", d->location);
		dv_prop_add(d, "Kernel directory", d->sysfs);
		dv_prop_add(d, "Driver", drv ? drv : d->driver);
		if (c->screen_pci && !strcmp(c->screen_pci, addr))
			dv_prop_add(d, "Screen",
				    "This adapter puts the picture on the screen");
		d->resources_known = TRUE;
		pci_resources(d, dir, cls);

		/* Header type 1 is a bridge: what is on its secondary bus
		 * hangs from it. */
		{
			char *cpath = g_build_filename(dir, "config", NULL);

			config = read_all(cpath, 256, &clen);
			g_free(cpath);
		}
		if (config && clen > 0x1a && (config[0x0e] & 0x7f) == 1) {
			guint secondary = (guchar)config[0x19];

			if (secondary)
				g_hash_table_replace(
					c->pci_bus,
					g_strdup_printf("%04x:%02x", seg,
							secondary),
					g_strdup(d->id));
		}
		g_free(config);
		g_hash_table_replace(c->pci_on_bus, g_strdup(d->id),
				     g_strdup_printf("%04x:%02x", seg, bus));
		g_free(drv);
		g_free(id);
		g_free(dir);
	}
	g_ptr_array_unref(names);
	g_free(base);
}

/* ---- USB ------------------------------------------------------------------ */

typedef struct {
	guint num, cls, sub, proto;
	char *driver;	/* NULL: none */
	char *err_driver; /* a driver that tried it and failed, or NULL */
	int err;
	char *err_text;
} UsbIf;

static void usbif_clear(gpointer p)
{
	g_free(((UsbIf *)p)->driver);
	g_free(((UsbIf *)p)->err_driver);
	g_free(((UsbIf *)p)->err_text);
}

/* What an interface is, for its category.  *minor: it only accompanies the
 * others (data, firmware update, vendor channels) and says nothing about
 * what the device is when it has other interfaces. */
static DvCategory usb_if_category(guint cls, guint sub, guint proto,
				  gboolean *minor)
{
	*minor = FALSE;
	switch (cls) {
	case 0x01:
		return DV_CAT_SOUND;
	case 0x02:
		if (sub == 0x06 || sub == 0x07 || sub == 0x0a ||
		    sub == 0x0d || sub == 0x0e)
			return DV_CAT_NETWORK;
		return DV_CAT_OTHER;
	case 0x03:
		if (sub == 0x01 && proto == 0x01)
			return DV_CAT_KEYBOARDS;
		if (sub == 0x01 && proto == 0x02)
			return DV_CAT_POINTING;
		return DV_CAT_INPUT;
	case 0x05:
		return DV_CAT_INPUT;
	case 0x06:
	case 0x0e:
	case 0x10:
		return DV_CAT_CAMERAS;
	case 0x08:
		return DV_CAT_STORAGE;
	case 0x09:
	case 0x11:
	case 0x12:
		return DV_CAT_USB;
	case 0x0a:
		*minor = TRUE;
		return DV_CAT_NETWORK;
	case 0x0b:
	case 0x0d:
		return DV_CAT_SECURITY;
	case 0xe0:
		if (sub == 0x01 && (proto == 0x01 || proto == 0x04))
			return DV_CAT_BLUETOOTH;
		if (sub == 0x01 && proto == 0x03)
			return DV_CAT_NETWORK;
		return DV_CAT_OTHER;
	case 0xef:
		if (sub == 0x04)
			return DV_CAT_NETWORK;
		return DV_CAT_OTHER;
	case 0xdc:
	case 0xfe:
	case 0xff:
		*minor = TRUE;
		return DV_CAT_OTHER;
	default:
		return DV_CAT_OTHER;
	}
}

static const char *usb_category_noun(DvCategory cat)
{
	switch (cat) {
	case DV_CAT_KEYBOARDS:
		return "keyboard";
	case DV_CAT_POINTING:
		return "pointing device";
	case DV_CAT_INPUT:
		return "input device";
	case DV_CAT_SOUND:
		return "sound device";
	case DV_CAT_CAMERAS:
		return "camera";
	case DV_CAT_STORAGE:
		return "storage";
	case DV_CAT_NETWORK:
		return "network adapter";
	case DV_CAT_BLUETOOTH:
		return "Bluetooth radio";
	case DV_CAT_SECURITY:
		return "smart card reader";
	case DV_CAT_USB:
		return "hub";
	default:
		return "device";
	}
}

static const char *usb_speed_text(const char *s)
{
	static const struct {
		const char *mbit, *text;
	} map[] = {
		{ "1.5", "1.5 Mbit/s (low speed)" },
		{ "12", "12 Mbit/s (full speed)" },
		{ "480", "480 Mbit/s (high speed)" },
		{ "5000", "5 Gbit/s" },
		{ "10000", "10 Gbit/s" },
		{ "20000", "20 Gbit/s" },
	};

	for (guint i = 0; s && i < G_N_ELEMENTS(map); i++)
		if (!strcmp(map[i].mbit, s))
			return map[i].text;
	return s;
}

/* The drivers of the interfaces in `ifs' whose category is `cat' (all of
 * them for DV_CAT_NONE), joined; NULL when none has one. */
static char *usb_drivers(GArray *ifs, DvCategory cat)
{
	GPtrArray *seen = g_ptr_array_new();
	GString *s = g_string_new(NULL);

	for (guint i = 0; i < ifs->len; i++) {
		UsbIf *f = &g_array_index(ifs, UsbIf, i);
		gboolean minor, dup = FALSE;
		DvCategory fc = usb_if_category(f->cls, f->sub, f->proto,
						&minor);

		(void)minor;
		if (!f->driver || (cat != DV_CAT_NONE && fc != cat))
			continue;
		for (guint k = 0; k < seen->len; k++)
			dup |= !strcmp(g_ptr_array_index(seen, k), f->driver);
		if (dup)
			continue;
		g_ptr_array_add(seen, f->driver);
		g_string_append_printf(s, "%s%s", s->len ? ", " : "",
				       f->driver);
	}
	g_ptr_array_unref(seen);
	if (!s->len) {
		g_string_free(s, TRUE);
		return NULL;
	}
	return g_string_free(s, FALSE);
}

static void usb_status(DvDevice *d, GArray *ifs, DvCategory cat,
		       gboolean hub)
{
	char *drv = usb_drivers(ifs, cat);
	UsbIf *bad = NULL;

	/* An interface whose driver tried it and failed: the device does
	 * not work, or only in part when another interface's driver runs. */
	for (guint i = 0; i < ifs->len && !bad; i++) {
		UsbIf *f = &g_array_index(ifs, UsbIf, i);
		gboolean minor;

		if (f->err_driver &&
		    (cat == DV_CAT_NONE ||
		     usb_if_category(f->cls, f->sub, f->proto, &minor) == cat))
			bad = f;
	}
	if (bad) {
		d->status = drv ? DV_ST_PROBLEM : DV_ST_FAILED;
		dv_set(&d->driver, drv ? drv : bad->err_driver);
		g_free(d->note);
		d->note = driver_error_note(bad->err, bad->err_text);
	} else if (drv) {
		d->status = DV_ST_WORKING;
		dv_set(&d->driver, drv);
	} else {
		d->status = DV_ST_NO_DRIVER;
		if (hub)
			dv_set(&d->note,
			       "LikeOS does not support USB hubs yet: devices "
			       "plugged into this hub cannot be used.");
	}
	g_free(drv);
}

static void usb_interface_props(Ctx *c, DvDevice *d, GArray *ifs,
				DvCategory only)
{
	for (guint i = 0; i < ifs->len; i++) {
		UsbIf *f = &g_array_index(ifs, UsbIf, i);
		gboolean minor;
		DvCategory fc = usb_if_category(f->cls, f->sub, f->proto,
						&minor);
		const char *cn = dv_ids_usb_class(c->ids, f->cls, f->sub,
						  (int)f->proto);

		if (only != DV_CAT_NONE && fc != only)
			continue;
		if (f->err_driver)
			dv_prop_addf(d, "Interfaces",
				     "%u: %s (%02x/%02x/%02x) \xe2\x80\x94 %s "
				     "could not start it (error %d)",
				     f->num, cn ? cn : "class", f->cls, f->sub,
				     f->proto, f->err_driver, f->err);
		else
			dv_prop_addf(d, "Interfaces",
				     "%u: %s (%02x/%02x/%02x) \xe2\x80\x94 %s",
				     f->num, cn ? cn : "class", f->cls, f->sub,
				     f->proto,
				     f->driver ? f->driver : "no driver");
		dv_prop_addf(d, "Compatible IDs", "usb:ic%02Xisc%02Xip%02X",
			     f->cls, f->sub, f->proto);
	}
}

static void scan_usb(Ctx *c)
{
	char *base = rpath(c, "/sys/bus/usb/devices");
	GPtrArray *names = list_dir(base);

	for (guint i = 0; i < names->len; i++) {
		const char *name = g_ptr_array_index(names, i);
		char *dir = g_build_filename(base, name, NULL);
		char *ctrl, *product, *maker, *serial, *speed, *ifl;
		guint vendor = 0, prod = 0, bcd = 0, dcls = 0, dsub = 0,
		      dproto = 0, busnum = 0;
		GArray *ifs;
		const char *iv, *ip;
		DvCategory cats[DV_CAT_COUNT] = { 0 };
		int ncat = 0;
		DvCategory main_cat = DV_CAT_NONE;
		gboolean hub, failed;
		char *id, *pname, *dev_err_drv = NULL, *dev_err_text = NULL;
		int dev_err = 0;
		DvDevice *d;
		char **bp;

		if (!strchr(name, '-') || !is_dir(dir)) {
			g_free(dir);
			continue;
		}
		attr_hex(dir, "idVendor", &vendor);
		attr_hex(dir, "idProduct", &prod);
		attr_hex(dir, "bcdDevice", &bcd);
		attr_hex(dir, "bDeviceClass", &dcls);
		attr_hex(dir, "bDeviceSubClass", &dsub);
		attr_hex(dir, "bDeviceProtocol", &dproto);
		{
			char *b = attr(dir, "busnum");

			busnum = b ? (guint)atoi(b) : 0;
			g_free(b);
		}
		ctrl = attr_text(dir, "controller");
		product = attr_text(dir, "product");
		maker = attr_text(dir, "manufacturer");
		serial = attr_text(dir, "serial");
		speed = attr_text(dir, "speed");

		/* "<num> <class> <subclass> <protocol> <driver or ->" */
		ifs = g_array_new(FALSE, TRUE, sizeof(UsbIf));
		g_array_set_clear_func(ifs, usbif_clear);
		ifl = attr(dir, "interfaces");
		if (ifl) {
			char **lines = g_strsplit(ifl, "\n", -1);

			for (guint k = 0; lines[k]; k++) {
				UsbIf f = { 0 };
				char drv[64];

				if (sscanf(lines[k], "%u %x %x %x %63s", &f.num,
					   &f.cls, &f.sub, &f.proto,
					   drv) != 5)
					continue;
				f.driver = strcmp(drv, "-") ? g_strdup(drv) :
							      NULL;
				g_array_append_val(ifs, f);
			}
			g_strfreev(lines);
			g_free(ifl);
		}

		/* "<iface> <driver> <errno> <text>": an interface driver
		 * that failed; "-" for the device as a whole. */
		{
			char *el = attr(dir, "driver_error");
			char **lines = el ? g_strsplit(el, "\n", -1) : NULL;

			for (guint k = 0; lines && lines[k]; k++) {
				char **f = g_strsplit(lines[k], " ", 4);

				if (f[0] && f[1] && f[2] && *f[1]) {
					if (!strcmp(f[0], "-")) {
						if (!dev_err_drv) {
							dev_err_drv =
								g_strdup(f[1]);
							dev_err = atoi(f[2]);
							dev_err_text = g_strdup(
								f[3] ? f[3] :
								       "");
						}
					} else {
						guint num = (guint)atoi(f[0]);

						for (guint j = 0; j < ifs->len;
						     j++) {
							UsbIf *u = &g_array_index(
								ifs, UsbIf, j);

							if (u->num != num ||
							    u->err_driver)
								continue;
							u->err_driver =
								g_strdup(f[1]);
							u->err = atoi(f[2]);
							u->err_text = g_strdup(
								f[3] ? f[3] :
								       "");
						}
					}
				}
				g_strfreev(f);
			}
			g_strfreev(lines);
			g_free(el);
		}
		{
			char *st = attr_text(dir, "state");

			failed = st && !strcmp(st, "failed");
			g_free(st);
		}

		/* The categories its interfaces belong to. */
		for (guint k = 0; k < ifs->len; k++) {
			UsbIf *f = &g_array_index(ifs, UsbIf, k);
			gboolean minor;
			DvCategory fc = usb_if_category(f->cls, f->sub,
							f->proto, &minor);

			if (minor)
				continue;
			if (!cats[fc]++)
				ncat++;
			if (main_cat == DV_CAT_NONE)
				main_cat = fc;
		}
		hub = dcls == 0x09;
		if (ncat == 0) {
			gboolean minor;

			if (hub)
				main_cat = DV_CAT_USB;
			else if (dcls && dcls != 0xef && dcls != 0xff)
				main_cat = usb_if_category(dcls, dsub, dproto,
							   &minor);
			else if (ifs->len) {
				UsbIf *f = &g_array_index(ifs, UsbIf, 0);

				main_cat = usb_if_category(f->cls, f->sub,
							   f->proto, &minor);
			} else {
				main_cat = DV_CAT_OTHER;
			}
		}

		iv = dv_ids_usb_vendor(c->ids, vendor);
		ip = dv_ids_usb_product(c->ids, vendor, prod);
		if (product)
			pname = g_strdup(product);
		else if (ip)
			pname = g_strdup(ip);
		else if (failed)
			pname = g_strdup("USB device that could not be set up");
		else
			pname = g_strdup_printf("USB %s (%04x:%04x)",
						usb_category_noun(main_cat),
						vendor, prod);

		id = g_strconcat("usb:", name, NULL);
		d = add_device(c, dv_device_new(
					  id, DV_BUS_USB,
					  ncat > 1 ? DV_CAT_USB : main_cat));
		dv_set(&d->sysfs, dir + strlen(c->root));
		if (hub && !product && !ip)
			dv_set(&d->name, "USB hub");
		else
			dv_set(&d->name, pname);
		dv_set(&d->vendor, maker ? maker : iv);
		if (!d->vendor && failed && !vendor)
			dv_set(&d->vendor, "Not known");
		else if (!d->vendor)
			dv_setf(&d->vendor, "Vendor %04x", vendor);
		if (ncat > 1)
			dv_set(&d->type, "USB device with several functions");
		else
			dv_setf(&d->type, "USB %s", usb_category_noun(main_cat));
		bp = g_strsplit(name, "-", 2);
		dv_setf(&d->location, "USB bus %s, port %s", bp[0],
			bp[1] ? bp[1] : "?");
		g_strfreev(bp);
		if (ctrl && is_pci_addr(ctrl))
			d->parent = g_strconcat("pci:", ctrl, NULL);

		usb_status(d, ifs, DV_CAT_NONE, hub);
		if (failed || dev_err_drv) {
			/* Connected, but setting it up failed: nothing
			 * of it can be used -- or, set up with a part that
			 * failed, only what an interface driver runs. */
			d->status = !failed && d->status == DV_ST_WORKING ?
					    DV_ST_PROBLEM :
					    DV_ST_FAILED;
			if (d->status == DV_ST_FAILED)
				dv_set(&d->driver,
				       dev_err_drv ? dev_err_drv : "usbcore");
			g_free(d->note);
			d->note = dev_err_drv ?
					  driver_error_note(dev_err, dev_err_text) :
					  g_strdup("Something is connected here, "
						   "but it could not be set up.");
			if (dev_err_drv)
				dv_prop_addf(d, "Driver problem", "%s %d %s",
					     dev_err_drv, dev_err,
					     dev_err_text);
		}
		dv_prop_addf(d, "Hardware IDs", "usb:v%04Xp%04Xd%04X", vendor,
			     prod, bcd);
		dv_prop_addf(d, "Hardware IDs", "USB %04x:%04x", vendor, prod);
		dv_prop_addf(d, "Compatible IDs", "usb:dc%02Xdsc%02Xdp%02X",
			     dcls, dsub, dproto);
		usb_interface_props(c, d, ifs, DV_CAT_NONE);
		dv_prop_add(d, "Manufacturer (as the device says)", maker);
		dv_prop_add(d, "Product (as the device says)", product);
		dv_prop_add(d, "Serial number", serial);
		dv_prop_add(d, "Speed", usb_speed_text(speed));
		dv_prop_addf(d, "Device release", "%x.%02x", bcd >> 8,
			     bcd & 0xff);
		dv_prop_add(d, "Bus address", name);
		if (busnum)
			dv_prop_addf(d, "USB bus", "%u", busnum);
		dv_prop_add(d, "Location", d->location);
		dv_prop_add(d, "Kernel directory", d->sysfs);
		dv_prop_add(d, "Driver", d->driver);
		d->resources_known = TRUE;

		/* A device with functions of several kinds: each kind is a
		 * device of its own, on the USB device. */
		if (ncat > 1) {
			for (int k = 1; k < DV_CAT_COUNT; k++) {
				DvDevice *f;
				char *fid;

				if (!cats[k])
					continue;
				fid = g_strdup_printf("%s:%d", id, k);
				f = add_device(c, dv_device_new(fid, DV_BUS_USB,
								(DvCategory)k));
				dv_setf(&f->name, "%s (%s)", pname,
					usb_category_noun((DvCategory)k));
				dv_set(&f->vendor, d->vendor);
				dv_setf(&f->type, "USB %s",
					usb_category_noun((DvCategory)k));
				dv_set(&f->location, d->location);
				dv_set(&f->parent, id);
				dv_set(&f->sysfs, d->sysfs);
				usb_status(f, ifs, (DvCategory)k, FALSE);
				dv_prop_addf(f, "Hardware IDs",
					     "usb:v%04Xp%04Xd%04X", vendor,
					     prod, bcd);
				usb_interface_props(c, f, ifs, (DvCategory)k);
				dv_prop_add(f, "Serial number", serial);
				dv_prop_add(f, "Location", d->location);
				dv_prop_add(f, "Driver", f->driver);
				f->resources_known = TRUE;
				g_free(fid);
			}
		}
		g_free(id);
		g_free(pname);
		g_free(dev_err_drv);
		g_free(dev_err_text);
		g_array_unref(ifs);
		g_free(ctrl);
		g_free(product);
		g_free(maker);
		g_free(serial);
		g_free(speed);
		g_free(dir);
	}
	g_ptr_array_unref(names);
	g_free(base);
}

/* ---- ACPI ----------------------------------------------------------------- */

typedef struct {
	const char *id;
	DvCategory cat;
	const char *name;
	gboolean system;	/* the core looks after it, no driver needed */
	gboolean structure;	/* only a part of the firmware's description:
				 * hidden unless asked for */
} AcpiKnown;

/* Firmware IDs in LikeOS's own words.  A node matches by its _HID first,
 * then by its _CID list. */
static const AcpiKnown acpi_known[] = {
	{ "PNP0C0A", DV_CAT_BATTERIES, "Battery", FALSE, FALSE },
	{ "ACPI0003", DV_CAT_BATTERIES, "Mains power adapter", FALSE, FALSE },
	{ "PNP0C0C", DV_CAT_SYSTEM, "Power button", FALSE, FALSE },
	{ "PNP0C0D", DV_CAT_SYSTEM, "Lid switch", FALSE, FALSE },
	{ "PNP0C0E", DV_CAT_SYSTEM, "Sleep button", FALSE, FALSE },
	{ "ACPI0011", DV_CAT_SYSTEM, "Hardware buttons", FALSE, FALSE },
	{ "PNP0C09", DV_CAT_SYSTEM, "Embedded controller", FALSE, FALSE },
	{ "PNP0B00", DV_CAT_SYSTEM, "Real-time clock", FALSE, FALSE },
	{ "PNP0B01", DV_CAT_SYSTEM, "Real-time clock", FALSE, FALSE },
	{ "PNP0B02", DV_CAT_SYSTEM, "Real-time clock", FALSE, FALSE },
	{ "PNP0100", DV_CAT_SYSTEM, "Interval timer (8254)", FALSE, FALSE },
	{ "PNP0103", DV_CAT_SYSTEM,
	  "High-precision event timer", FALSE, FALSE },
	{ "PNP0000", DV_CAT_SYSTEM,
	  "Interrupt controller (8259)", TRUE, FALSE },
	{ "PNP0001", DV_CAT_SYSTEM,
	  "Interrupt controller (EISA)", TRUE, FALSE },
	{ "PNP0003", DV_CAT_SYSTEM,
	  "Interrupt controller (APIC)", TRUE, FALSE },
	{ "PNP0200", DV_CAT_SYSTEM, "DMA controller (8237)", TRUE, FALSE },
	{ "PNP0800", DV_CAT_SYSTEM, "Built-in beeper", FALSE, FALSE },
	{ "PNP0C01", DV_CAT_SYSTEM, "Reserved board resources", TRUE, FALSE },
	{ "PNP0C02", DV_CAT_SYSTEM, "Reserved board resources", TRUE, FALSE },
	{ "PNP0A03", DV_CAT_SYSTEM, "PCI root bridge", TRUE, FALSE },
	{ "PNP0A08", DV_CAT_SYSTEM, "PCI Express root bridge", TRUE, FALSE },
	{ "PNP0A05", DV_CAT_SYSTEM, "Device group", TRUE, TRUE },
	{ "PNP0A06", DV_CAT_SYSTEM, "Device group", TRUE, TRUE },
	{ "ACPI0004", DV_CAT_SYSTEM, "Device group", TRUE, TRUE },
	{ "PNP0C04", DV_CAT_SYSTEM, "Numeric coprocessor", TRUE, FALSE },
	{ "PNP0C0B", DV_CAT_SYSTEM, "Fan", FALSE, FALSE },
	{ "PNP0C0F", DV_CAT_SYSTEM, "PCI interrupt link", TRUE, TRUE },
	{ "PNP0C14", DV_CAT_SYSTEM,
	  "Firmware management interface", FALSE, FALSE },
	{ "PNP0C33", DV_CAT_SYSTEM, "Hardware error reporting", FALSE, FALSE },
	{ "PNP0C80", DV_CAT_SYSTEM, "Memory module", TRUE, FALSE },
	{ "PNP0D80", DV_CAT_SYSTEM, "Low-power idle controller", FALSE, FALSE },
	{ "ACPI0006", DV_CAT_SYSTEM, "Event block", TRUE, FALSE },
	{ "ACPI0008", DV_CAT_SYSTEM, "Ambient light sensor", FALSE, FALSE },
	{ "ACPI000C", DV_CAT_SYSTEM, "Processor power aggregator", TRUE, TRUE },
	{ "ACPI000D", DV_CAT_SYSTEM, "Power meter", FALSE, FALSE },
	{ "ACPI000E", DV_CAT_SYSTEM, "Wake-up timer", FALSE, FALSE },
	{ "ACPI0010", DV_CAT_SYSTEM, "Processor group", TRUE, TRUE },
	{ "PNP0303", DV_CAT_KEYBOARDS, "PS/2 keyboard", FALSE, FALSE },
	{ "PNP0301", DV_CAT_KEYBOARDS, "PS/2 keyboard", FALSE, FALSE },
	{ "PNP0302", DV_CAT_KEYBOARDS, "PS/2 keyboard", FALSE, FALSE },
	{ "PNP0304", DV_CAT_KEYBOARDS, "PS/2 keyboard", FALSE, FALSE },
	{ "PNP030B", DV_CAT_KEYBOARDS, "PS/2 keyboard", FALSE, FALSE },
	{ "PNP0320", DV_CAT_KEYBOARDS, "PS/2 keyboard", FALSE, FALSE },
	{ "PNP0F03", DV_CAT_POINTING, "PS/2 pointing device", FALSE, FALSE },
	{ "PNP0F0B", DV_CAT_POINTING, "PS/2 pointing device", FALSE, FALSE },
	{ "PNP0F0E", DV_CAT_POINTING, "PS/2 pointing device", FALSE, FALSE },
	{ "PNP0F12", DV_CAT_POINTING, "PS/2 pointing device", FALSE, FALSE },
	{ "PNP0F13", DV_CAT_POINTING, "PS/2 pointing device", FALSE, FALSE },
	{ "PNP0F19", DV_CAT_POINTING, "PS/2 pointing device", FALSE, FALSE },
	{ "VMW0003", DV_CAT_POINTING, "Absolute pointer of the virtual machine",
	  FALSE, FALSE },
	{ "VMW0005", DV_CAT_POINTING, "Absolute pointer of the virtual machine",
	  FALSE, FALSE },
	{ "PNP0500", DV_CAT_PORTS, "Serial port", FALSE, FALSE },
	{ "PNP0501", DV_CAT_PORTS, "Serial port", FALSE, FALSE },
	{ "PNP0400", DV_CAT_PORTS, "Parallel port", FALSE, FALSE },
	{ "PNP0401", DV_CAT_PORTS, "Parallel port", FALSE, FALSE },
	{ "PNP0C50", DV_CAT_INPUT, "Input device on I2C", FALSE, FALSE },
	{ "ACPI0C50", DV_CAT_INPUT, "Input device on I2C", FALSE, FALSE },
	{ "PNP0C31", DV_CAT_SECURITY,
	  "Trusted platform module (1.2)", FALSE, FALSE },
	{ "MSFT0101", DV_CAT_SECURITY,
	  "Trusted platform module (2.0)", FALSE, FALSE },
	{ "USBC000", DV_CAT_USB, "USB-C connector manager", FALSE, FALSE },
	{ "INT33A1", DV_CAT_SYSTEM, "Power engine plug-in", FALSE, FALSE },
	{ "INT3400", DV_CAT_SYSTEM,
	  "Platform thermal framework", FALSE, FALSE },
	{ "INTC1040", DV_CAT_SYSTEM,
	  "Platform thermal framework", FALSE, FALSE },
	{ "INTC1041", DV_CAT_SYSTEM,
	  "Platform thermal framework", FALSE, FALSE },
	{ "INTC10A0", DV_CAT_SYSTEM,
	  "Platform thermal framework", FALSE, FALSE },
	{ "INT3403", DV_CAT_SYSTEM, "Thermal sensor", FALSE, FALSE },
	{ "INTC1043", DV_CAT_SYSTEM, "Thermal sensor", FALSE, FALSE },
	{ "INTC1062", DV_CAT_SYSTEM, "Thermal sensor", FALSE, FALSE },
	{ "INT3472", DV_CAT_CAMERAS, "Camera power controller", FALSE, FALSE },
	{ "INT33D5", DV_CAT_SYSTEM, "Hotkey and button device", FALSE, FALSE },
	{ "INTC1051", DV_CAT_SYSTEM, "Hotkey and button device", FALSE, FALSE },
	{ "INTC1070", DV_CAT_SYSTEM, "Hotkey and button device", FALSE, FALSE },
	{ "INT34C5", DV_CAT_SYSTEM, "GPIO controller", FALSE, FALSE },
	{ "INTC1055", DV_CAT_SYSTEM, "GPIO controller", FALSE, FALSE },
	{ "INTC1056", DV_CAT_SYSTEM, "GPIO controller", FALSE, FALSE },
	{ "INTC1057", DV_CAT_SYSTEM, "GPIO controller", FALSE, FALSE },
	{ "INTC1083", DV_CAT_SYSTEM, "GPIO controller", FALSE, FALSE },
	{ "INT3F0D", DV_CAT_SYSTEM, "Watchdog alert", FALSE, FALSE },
	{ "INT33C2", DV_CAT_SYSTEM, "I2C controller", FALSE, FALSE },
	{ "INT33C3", DV_CAT_SYSTEM, "I2C controller", FALSE, FALSE },
	{ "INT3432", DV_CAT_SYSTEM, "I2C controller", FALSE, FALSE },
	{ "INT3433", DV_CAT_SYSTEM, "I2C controller", FALSE, FALSE },
	{ "80860F41", DV_CAT_SYSTEM, "I2C controller", FALSE, FALSE },
	{ "808622C1", DV_CAT_SYSTEM, "I2C controller", FALSE, FALSE },
};

/* Processor objects: the processors themselves, shown from /proc. */
static gboolean acpi_is_processor(const char *hid)
{
	return !strcmp(hid, "ACPI0007") || !strcmp(hid, "LNXCPU");
}

static const AcpiKnown *acpi_lookup(const char *hid, const char *cids)
{
	char **cid;
	const AcpiKnown *k = NULL;

	for (guint i = 0; i < G_N_ELEMENTS(acpi_known); i++)
		if (!g_ascii_strcasecmp(acpi_known[i].id, hid))
			return &acpi_known[i];
	if (!cids)
		return NULL;
	cid = g_strsplit_set(cids, " \t", -1);
	for (guint j = 0; cid[j] && !k; j++)
		for (guint i = 0; i < G_N_ELEMENTS(acpi_known) && !k; i++)
			if (*cid[j] && !g_ascii_strcasecmp(acpi_known[i].id,
							   cid[j]))
				k = &acpi_known[i];
	g_strfreev(cid);
	return k;
}

/* Who made it, from the ID's vendor prefix.  The prefixes of the standard
 * IDs name no maker. */
static char *acpi_vendor(Ctx *c, const char *hid)
{
	static const struct {
		const char *prefix, *name;
	} own[] = {
		{ "PNP", NULL },	{ "ACPI", NULL },
		{ "LNX", NULL },	{ "INTC", "Intel Corporation" },
		{ "INT", "Intel Corporation" },
		{ "8086", "Intel Corporation" },
		{ "AMDI", "Advanced Micro Devices" },
		{ "AMD", "Advanced Micro Devices" },
		{ "ELAN", "ELAN Microelectronics" },
		{ "SYNA", "Synaptics" },
		{ "NVDA", "NVIDIA Corporation" },
		{ "QCOM", "Qualcomm" },
		{ "MSFT", NULL },	{ "USBC", NULL },
		{ "BOOT", NULL },	{ "FUJ", "Fujitsu" },
	};
	const char *n;

	for (guint i = 0; i < G_N_ELEMENTS(own); i++)
		if (g_str_has_prefix(hid, own[i].prefix))
			return g_strdup(own[i].name);
	/* Three letters and four hex digits: a registered company code. */
	if (strlen(hid) == 7 && g_ascii_isalpha(hid[0]) &&
	    g_ascii_isalpha(hid[1]) && g_ascii_isalpha(hid[2]) &&
	    (n = dv_ids_pnp(c->ids, hid)))
		return g_strdup(n);
	return NULL;
}

/* The nearest firmware ancestor that is a device in the list. */
static const char *acpi_parent_of(Ctx *c, const char *path)
{
	char *p = g_strdup(path);
	const char *found = NULL;

	for (;;) {
		char *dot = strrchr(p, '.');

		if (!dot)
			break;
		*dot = '\0';
		found = g_hash_table_lookup(c->acpi_path, p);
		if (found)
			break;
	}
	g_free(p);
	return found;
}

static void scan_acpi(Ctx *c)
{
	char *base = rpath(c, "/sys/bus/acpi/devices");
	GPtrArray *names = list_dir(base);
	GPtrArray *made = g_ptr_array_new();

	for (guint i = 0; i < names->len; i++) {
		const char *name = g_ptr_array_index(names, i);
		char *dir = g_build_filename(base, name, NULL);
		char *hid = attr_text(dir, "hid");
		char *uid = attr_text(dir, "uid");
		char *cids = attr_text(dir, "cids");
		char *path = attr_text(dir, "path");
		char *desc = attr_text(dir, "description");
		char *adr = attr_text(dir, "adr");
		char *drv = link_base(dir, "driver");
		char *pnode = NULL, *id, *edrv, *etext;
		int eerr;
		guint sta = 0x0f;
		const AcpiKnown *k;
		DvDevice *d;

		if (!hid) {
			char *colon = strrchr(name, ':');

			hid = colon ? g_strndup(name, (gsize)(colon - name)) :
				      g_strdup(name);
		}
		attr_hex(dir, "status", &sta);
		{
			char *lp = g_build_filename(dir, "physical_node", NULL);

			pnode = link_pci(lp);
			g_free(lp);
		}

		if (pnode) {
			/* A PCI function's firmware companion. */
			char *pid = g_strconcat("pci:", pnode, NULL);
			DvDevice *pd = find(c, pid);

			if (pd) {
				dv_prop_add(pd, "Firmware path", path);
				dv_prop_add(pd, "Firmware ID", hid);
				if (path)
					g_hash_table_replace(c->acpi_path,
							     g_strdup(path),
							     g_strdup(pid));
				g_free(pid);
				goto next;
			}
			g_free(pid);
		}
		if (acpi_is_processor(hid)) {
			g_ptr_array_add(c->cpu_paths,
					g_strdup(path ? path : name));
			goto next;
		}

		k = acpi_lookup(hid, cids);
		id = g_strconcat("acpi:", name, NULL);
		d = add_device(c, dv_device_new(id, DV_BUS_ACPI,
						k ? k->cat : DV_CAT_OTHER));
		g_free(id);
		g_ptr_array_add(made, d);
		dv_set(&d->sysfs, dir + strlen(c->root));
		if (k)
			dv_set(&d->name, k->name);
		else if (desc)
			dv_set(&d->name, desc);
		else
			dv_setf(&d->name, "Firmware device %s", hid);
		d->vendor = acpi_vendor(c, hid);
		dv_set(&d->type, k ? k->name : "Device the firmware describes");
		if (path)
			dv_setf(&d->location, "Firmware path %s", path);

		if (!(sta & 0x01)) {
			d->status = DV_ST_OFF;
			dv_set(&d->note, "The firmware lists this device but "
					 "reports it as not present or "
					 "switched off.");
		} else if (driver_error(dir, &edrv, &eerr, &etext)) {
			/* An I2C, platform or built-in driver that found
			 * the device and could not (fully) start it. */
			d->status = drv ? DV_ST_PROBLEM : DV_ST_FAILED;
			dv_set(&d->driver, drv ? drv : edrv);
			g_free(d->note);
			d->note = driver_error_note(eerr, etext);
			dv_prop_addf(d, "Driver problem", "%s %d %s", edrv, eerr,
				     etext);
			g_free(edrv);
			g_free(etext);
		} else if (drv) {
			d->status = DV_ST_WORKING;
			dv_set(&d->driver, drv);
		} else if (k && k->system) {
			d->status = DV_ST_SYSTEM;
			if (k->structure) {
				d->hidden = TRUE;
				dv_set(&d->note,
				       "Only a part of the firmware's description "
				       "of the computer, not a device of its "
				       "own.");
			}
		} else {
			d->status = DV_ST_NO_DRIVER;
		}

		dv_prop_addf(d, "Hardware IDs", "acpi:%s:", hid);
		dv_prop_add(d, "Hardware IDs", hid);
		if (cids) {
			char **cid = g_strsplit_set(cids, " \t", -1);

			for (guint j = 0; cid[j]; j++)
				dv_prop_add(d, "Compatible IDs", cid[j]);
			g_strfreev(cid);
		}
		dv_prop_add(d, "Instance", uid);
		dv_prop_add(d, "Firmware path", path);
		dv_prop_add(d, "Firmware description", desc);
		dv_prop_add(d, "Firmware address", adr);
		dv_prop_addf(d, "Firmware status", "0x%02x \xe2\x80\x94 %s%s%s",
			     sta, sta & 0x01 ? "present" : "not present",
			     sta & 0x02 ? ", enabled" : ", not enabled",
			     sta & 0x08 ? ", functioning" : "");
		dv_prop_add(d, "Bus address", name);
		dv_prop_add(d, "Kernel directory", d->sysfs);
		dv_prop_add(d, "Driver", drv);
		if (path)
			g_hash_table_replace(c->acpi_path, g_strdup(path),
					     g_strdup(d->id));
		if (!strcmp(hid, "PNP0A03") || !strcmp(hid, "PNP0A08"))
			g_ptr_array_add(c->roots, g_strdup(d->id));
next:
		g_free(pnode);
		g_free(hid);
		g_free(uid);
		g_free(cids);
		g_free(path);
		g_free(desc);
		g_free(adr);
		g_free(drv);
		g_free(dir);
	}

	/* By connection, each hangs from its nearest described ancestor. */
	for (guint i = 0; i < made->len; i++) {
		DvDevice *d = g_ptr_array_index(made, i);
		const char *path = dv_device_prop(d, "Firmware path");
		const char *p = path ? acpi_parent_of(c, path) : NULL;

		if (p && strcmp(p, d->id))
			dv_set(&d->parent, p);
	}
	g_ptr_array_unref(made);
	g_ptr_array_unref(names);
	g_free(base);
}

/* ---- the PCI tree --------------------------------------------------------- */

static void link_pci_tree(Ctx *c)
{
	GHashTableIter it;
	gpointer key, val;
	const char *root = c->roots->len == 1 ?
				   g_ptr_array_index(c->roots, 0) :
				   NULL;

	g_hash_table_iter_init(&it, c->pci_on_bus);
	while (g_hash_table_iter_next(&it, &key, &val)) {
		DvDevice *d = find(c, key);
		const char *bridge = g_hash_table_lookup(c->pci_bus, val);

		if (!d || d->parent)
			continue;
		if (bridge && strcmp(bridge, d->id))
			dv_set(&d->parent, bridge);
		else if (root && g_str_has_prefix(val, "0000:"))
			dv_set(&d->parent, root);
	}
}

/* ---- processors ----------------------------------------------------------- */

static char *cpu_brand(void)
{
#if defined(__x86_64__) || defined(__i386__)
	unsigned int r[12], a, b, cc, dd;
	char *s;

	if (!__get_cpuid(0x80000000, &a, &b, &cc, &dd) || a < 0x80000004)
		return NULL;
	for (unsigned int i = 0; i < 3; i++)
		__get_cpuid(0x80000002 + i, &r[i * 4], &r[i * 4 + 1],
			    &r[i * 4 + 2], &r[i * 4 + 3]);
	s = g_strndup((const char *)r, sizeof(r));
	g_strstrip(s);
	if (!*s)
		g_clear_pointer(&s, g_free);
	return s;
#else
	return NULL;
#endif
}

static const char *cpu_maker(const char *vendor_id)
{
	if (!vendor_id)
		return NULL;
	if (!strcmp(vendor_id, "GenuineIntel"))
		return "Intel Corporation";
	if (!strcmp(vendor_id, "AuthenticAMD"))
		return "Advanced Micro Devices";
	if (!strcmp(vendor_id, "CentaurHauls"))
		return "Centaur Technology";
	if (!strcmp(vendor_id, "HygonGenuine"))
		return "Hygon";
	return vendor_id;
}

static void add_cpu(Ctx *c, int n, const char *model, const char *vendor_id,
		    const char *mhz, const char *brand)
{
	char *id = g_strdup_printf("cpu:%d", n);
	DvDevice *d = add_device(c, dv_device_new(id, DV_BUS_CPU,
						  DV_CAT_PROCESSORS));
	char *path, *text;
	double khz;

	g_free(id);
	if (model && *model)
		dv_set(&d->name, model);
	else if (brand)
		dv_set(&d->name, brand);
	else
		dv_set(&d->name, "x86-64 processor");
	dv_set(&d->vendor, cpu_maker(vendor_id));
	dv_set(&d->type, "Processor");
	dv_setf(&d->location, "Processor %d", n);
	d->status = DV_ST_SYSTEM;
	dv_set(&d->note, "The LikeOS kernel runs programs on this processor.");
	dv_prop_addf(d, "Processor number", "%d", n);
	dv_prop_add(d, "Maker's ID", vendor_id);
	id = g_strdup_printf("/sys/devices/system/cpu/cpu%d/cpufreq/"
			     "cpuinfo_max_freq", n);
	path = rpath(c, id);
	text = read_all(path, 64, NULL);
	khz = text ? g_ascii_strtod(text, NULL) : 0;
	if (khz > 0)
		dv_prop_addf(d, "Maximum clock", "%.2f GHz", khz / 1e6);
	if (mhz && g_ascii_strtod(mhz, NULL) > 0)
		dv_prop_addf(d, "Current clock", "%.2f GHz",
			     g_ascii_strtod(mhz, NULL) / 1e3);
	g_free(text);
	g_free(path);
	g_free(id);
	if ((guint)n < c->cpu_paths->len)
		dv_prop_add(d, "Firmware path",
			    g_ptr_array_index(c->cpu_paths, (guint)n));
	d->resources_known = TRUE;
}

static void scan_cpus(Ctx *c)
{
	char *path = rpath(c, "/proc/cpuinfo");
	char *text = read_all(path, 4 * 1024 * 1024, NULL);
	char **lines;
	int n = -1;
	char *model = NULL, *vendor = NULL, *mhz = NULL, *brand = NULL;

	g_free(path);
	if (!text)
		return;
	if (c->in->cpu_brand && !strstr(text, "model name"))
		brand = cpu_brand();
	lines = g_strsplit(text, "\n", -1);
	for (guint i = 0;; i++) {
		char *l = lines[i], *colon, *key, *val;

		if (!l || g_str_has_prefix(l, "processor")) {
			if (n >= 0)
				add_cpu(c, n, model, vendor, mhz, brand);
			g_clear_pointer(&model, g_free);
			g_clear_pointer(&mhz, g_free);
			if (!l)
				break;
		}
		colon = strchr(l, ':');
		if (!colon)
			continue;
		key = g_strstrip(g_strndup(l, (gsize)(colon - l)));
		val = g_strstrip(g_strdup(colon + 1));
		if (!strcmp(key, "processor"))
			n = atoi(val);
		else if (!strcmp(key, "model name"))
			dv_set(&model, val);
		else if (!strcmp(key, "vendor_id"))
			dv_set(&vendor, val);
		else if (!strcmp(key, "cpu MHz"))
			dv_set(&mhz, val);
		g_free(key);
		g_free(val);
	}
	g_strfreev(lines);
	g_free(vendor);
	g_free(brand);
	g_free(text);
}

/* ---- input devices -------------------------------------------------------- */

typedef struct {
	guint bus, vendor, product, version;
	char *name, *phys, *sysfs, *handlers;
	char *prop, *ev, *key, *rel, *abs;
} InputDev;

static void input_clear(InputDev *in)
{
	g_free(in->name);
	g_free(in->phys);
	g_free(in->sysfs);
	g_free(in->handlers);
	g_free(in->prop);
	g_free(in->ev);
	g_free(in->key);
	g_free(in->rel);
	g_free(in->abs);
	memset(in, 0, sizeof(*in));
}

/* Bit `bit' of a bitmap as /proc prints it: words of 64 bits in hex, the
 * highest first. */
static gboolean bit_set(const char *map, guint bit)
{
	char **w;
	guint n = 0, word = bit / 64;
	gboolean set = FALSE;

	if (!map)
		return FALSE;
	w = g_strsplit(map, " ", -1);
	while (w[n])
		n++;
	if (word < n) {
		guint64 v = g_ascii_strtoull(w[n - 1 - word], NULL, 16);

		set = (v >> (bit % 64)) & 1;
	}
	g_strfreev(w);
	return set;
}

enum { IN_KEYBOARD = 1, IN_TOUCHPAD, IN_MOUSE, IN_STICK, IN_TOUCHSCREEN,
       IN_TABLET, IN_JOYSTICK, IN_SWITCH, IN_KEYS, IN_OTHER };

static int input_kind(const InputDev *in)
{
	gboolean abs_xy = bit_set(in->abs, 0x00) || bit_set(in->abs, 0x35);

	if (bit_set(in->prop, 0x05))
		return IN_STICK;
	if (abs_xy && bit_set(in->key, 0x145) && !bit_set(in->prop, 0x01))
		return IN_TOUCHPAD;
	if (abs_xy && bit_set(in->prop, 0x01))
		return bit_set(in->key, 0x140) ? IN_TABLET : IN_TOUCHSCREEN;
	if (bit_set(in->rel, 0x00) && bit_set(in->rel, 0x01))
		return IN_MOUSE;
	if (abs_xy && bit_set(in->key, 0x110))
		return IN_MOUSE;
	if (bit_set(in->key, 0x120) || bit_set(in->key, 0x130))
		return IN_JOYSTICK;
	/* Q, A and the space bar: a keyboard rather than a few keys. */
	if (bit_set(in->key, 16) && bit_set(in->key, 30) &&
	    bit_set(in->key, 57))
		return IN_KEYBOARD;
	if (bit_set(in->ev, 0x05))
		return IN_SWITCH;
	if (bit_set(in->ev, 0x01))
		return IN_KEYS;
	return IN_OTHER;
}

static const char *input_kind_text(int kind)
{
	switch (kind) {
	case IN_KEYBOARD:
		return "Keyboard";
	case IN_TOUCHPAD:
		return "Touchpad";
	case IN_MOUSE:
		return "Mouse";
	case IN_STICK:
		return "Pointing stick";
	case IN_TOUCHSCREEN:
		return "Touch screen";
	case IN_TABLET:
		return "Pen tablet";
	case IN_JOYSTICK:
		return "Game controller";
	case IN_SWITCH:
		return "Switches";
	case IN_KEYS:
		return "Buttons";
	default:
		return "Input device";
	}
}

static const char *input_bus_text(guint bus)
{
	switch (bus) {
	case 0x03:
		return "USB";
	case 0x05:
		return "Bluetooth";
	case 0x06:
		return "virtual";
	case 0x11:
		return "PS/2 (i8042)";
	case 0x18:
		return "I2C";
	case 0x19:
		return "built into the platform";
	default:
		return NULL;
	}
}

static void add_input(Ctx *c, InputDev *in, int index)
{
	int kind = input_kind(in);
	DvCategory cat;
	char *id;
	const char *num;
	DvDevice *d, *parent = NULL;
	const char *bus = input_bus_text(in->bus);
	char *ev = NULL;

	switch (kind) {
	case IN_KEYBOARD:
		cat = DV_CAT_KEYBOARDS;
		break;
	case IN_TOUCHPAD:
	case IN_MOUSE:
	case IN_STICK:
		cat = DV_CAT_POINTING;
		break;
	default:
		cat = DV_CAT_INPUT;
	}

	num = in->sysfs ? strrchr(in->sysfs, '/') : NULL;
	if (num && g_str_has_prefix(num, "/input"))
		id = g_strconcat("input:", num + 6, NULL);
	else
		id = g_strdup_printf("input:%d", index);

	/* The input of every keyboard and every mouse, joined. */
	if (in->bus == 0x11 && in->vendor == 0x0001 &&
	    (in->product == 0x0001 || in->product == 0x0002)) {
		cat = DV_CAT_SOFTWARE;
	} else if (in->bus == 0x18 && in->phys &&
		   g_str_has_prefix(in->phys, "i2c-")) {
		char *pid = g_strconcat("acpi:", in->phys + 4, NULL);

		parent = find(c, pid);
		g_free(pid);
	}

	d = add_device(c, dv_device_new(id, DV_BUS_INPUT, cat));
	g_free(id);
	if (cat == DV_CAT_SOFTWARE) {
		dv_set(&d->name, in->product == 0x0001 ?
					 "Combined keyboard input" :
					 "Combined mouse input");
		dv_set(&d->type, "Input device of the system");
		d->status = DV_ST_SYSTEM;
		dv_set(&d->note,
		       in->product == 0x0001 ?
			       "LikeOS passes the keys of every keyboard, PS/2 "
			       "and USB, through this one device." :
			       "LikeOS passes the movement of every mouse, PS/2 "
			       "and USB, through this one device.");
	} else {
		dv_set(&d->name, in->name && *in->name ?
					 in->name :
					 input_kind_text(kind));
		if (bus)
			dv_setf(&d->type, "%s on %s", input_kind_text(kind),
				bus);
		else
			dv_set(&d->type, input_kind_text(kind));
		if (parent) {
			dv_set(&d->parent, parent->id);
			dv_set(&d->vendor, parent->vendor);
			if (parent->status == DV_ST_WORKING) {
				d->status = DV_ST_WORKING;
				dv_set(&d->driver, parent->driver);
			}
			dv_setf(&d->location, "On %s", parent->name);
		} else {
			d->status = DV_ST_SYSTEM;
		}
	}
	dv_prop_add(d, "Input name", in->name);
	dv_prop_addf(d, "Hardware IDs", "input:b%04Xv%04Xp%04Xe%04X", in->bus,
		     in->vendor, in->product, in->version);
	dv_prop_add(d, "Bus", bus);
	dv_prop_add(d, "Physical path", in->phys);
	dv_prop_add(d, "Kernel path", in->sysfs);
	if (in->handlers) {
		char **h = g_strsplit(in->handlers, " ", -1);

		for (guint i = 0; h[i]; i++)
			if (g_str_has_prefix(h[i], "event"))
				ev = g_strconcat("/dev/input/", h[i], NULL);
		g_strfreev(h);
	}
	dv_prop_add(d, "Event device", ev);
	g_free(ev);
	dv_prop_add(d, "Kind", input_kind_text(kind));
	if (bit_set(in->ev, 0x01))
		dv_prop_add(d, "Reports", "keys or buttons");
	if (bit_set(in->ev, 0x02))
		dv_prop_add(d, "Reports", "relative movement");
	if (bit_set(in->ev, 0x03))
		dv_prop_add(d, "Reports", "absolute positions");
	if (bit_set(in->ev, 0x05))
		dv_prop_add(d, "Reports", "switches");
	if (bit_set(in->ev, 0x11))
		dv_prop_add(d, "Reports", "indicator lights");
	dv_prop_add(d, "Driver", d->driver);
	d->resources_known = TRUE;
}

static void scan_input(Ctx *c)
{
	char *path = rpath(c, "/proc/bus/input/devices");
	char *text = read_all(path, 4 * 1024 * 1024, NULL);
	char **lines;
	InputDev in = { 0 };
	gboolean have = FALSE;
	int index = 0;

	g_free(path);
	if (!text)
		return;
	lines = g_strsplit(text, "\n", -1);
	for (guint i = 0;; i++) {
		char *l = lines[i];

		if (!l || !*l) {
			if (have)
				add_input(c, &in, index++);
			input_clear(&in);
			have = FALSE;
			if (!l)
				break;
			continue;
		}
		have = TRUE;
		if (g_str_has_prefix(l, "I: ")) {
			char *p;

			if ((p = strstr(l, "Bus=")))
				in.bus = (guint)strtoul(p + 4, NULL, 16);
			if ((p = strstr(l, "Vendor=")))
				in.vendor = (guint)strtoul(p + 7, NULL, 16);
			if ((p = strstr(l, "Product=")))
				in.product = (guint)strtoul(p + 8, NULL, 16);
			if ((p = strstr(l, "Version=")))
				in.version = (guint)strtoul(p + 8, NULL, 16);
		} else if (g_str_has_prefix(l, "N: Name=")) {
			char *v = l + 8;
			gsize n = strlen(v);

			g_free(in.name);
			if (n >= 2 && v[0] == '"' && v[n - 1] == '"')
				in.name = g_strndup(v + 1, n - 2);
			else
				in.name = g_strdup(v);
		} else if (g_str_has_prefix(l, "P: Phys=")) {
			dv_set(&in.phys, l + 8);
		} else if (g_str_has_prefix(l, "S: Sysfs=")) {
			dv_set(&in.sysfs, l + 9);
		} else if (g_str_has_prefix(l, "H: Handlers=")) {
			dv_set(&in.handlers, g_strstrip(l + 12));
		} else if (g_str_has_prefix(l, "B: PROP=")) {
			dv_set(&in.prop, l + 8);
		} else if (g_str_has_prefix(l, "B: EV=")) {
			dv_set(&in.ev, l + 6);
		} else if (g_str_has_prefix(l, "B: KEY=")) {
			dv_set(&in.key, l + 7);
		} else if (g_str_has_prefix(l, "B: REL=")) {
			dv_set(&in.rel, l + 7);
		} else if (g_str_has_prefix(l, "B: ABS=")) {
			dv_set(&in.abs, l + 7);
		}
	}
	input_clear(&in);
	g_strfreev(lines);
	g_free(text);
}

/* ---- drives --------------------------------------------------------------- */

typedef struct {
	char *pci;	/* the controller's address */
	char *how;	/* "ata", "usb", "nvme", ... */
	char *port;	/* the rest of the path name */
} DiskPath;

static void diskpath_free(gpointer p)
{
	DiskPath *dp = p;

	g_free(dp->pci);
	g_free(dp->how);
	g_free(dp->port);
	g_free(dp);
}

/* /dev/disk/by-path: "pci-0000:00:17.0-ata-1.0" -> ../../sda */
static GHashTable *disk_paths(Ctx *c)
{
	GHashTable *map = g_hash_table_new_full(g_str_hash, g_str_equal,
						g_free, diskpath_free);
	char *base = rpath(c, "/dev/disk/by-path");
	GPtrArray *names = list_dir(base);

	for (guint i = 0; i < names->len; i++) {
		const char *n = g_ptr_array_index(names, i);
		char *lp = g_build_filename(base, n, NULL);
		char *t = link_target(lp);
		char *disk, *rest, *dash;
		DiskPath *dp;

		g_free(lp);
		if (!t)
			continue;
		disk = g_path_get_basename(t);
		g_free(t);
		if (!g_str_has_prefix(n, "pci-") || strlen(n) < 17 ||
		    strstr(n, "-part") || g_hash_table_contains(map, disk)) {
			g_free(disk);
			continue;
		}
		dp = g_new0(DiskPath, 1);
		dp->pci = g_strndup(n + 4, 12);
		if (!is_pci_addr(dp->pci)) {
			diskpath_free(dp);
			g_free(disk);
			continue;
		}
		rest = g_strdup(n + 16);
		if (rest[0] == '-')
			memmove(rest, rest + 1, strlen(rest));
		dash = strchr(rest, '-');
		dp->how = dash ? g_strndup(rest, (gsize)(dash - rest)) :
				 g_strdup(rest);
		dp->port = dash ? g_strdup(dash + 1) : NULL;
		g_free(rest);
		g_hash_table_replace(map, disk, dp);
	}
	g_ptr_array_unref(names);
	g_free(base);
	return map;
}

/* The one USB storage device on controller `pci' whose interface the
 * storage driver claimed, or NULL when there is not exactly one. */
static const char *usb_storage_on(Ctx *c, const char *pci)
{
	char *pid = g_strconcat("pci:", pci, NULL);
	const char *found = NULL;
	int n = 0;

	for (guint i = 0; i < c->scan->devices->len; i++) {
		DvDevice *d = g_ptr_array_index(c->scan->devices, i);
		const DvProp *p = NULL;

		if (d->bus != DV_BUS_USB || g_strcmp0(d->parent, pid))
			continue;
		for (guint k = 0; k < d->props->len; k++)
			if (!strcmp(((DvProp *)g_ptr_array_index(d->props, k))
					    ->label,
				    "Interfaces"))
				p = g_ptr_array_index(d->props, k);
		for (guint k = 0; p && k < p->values->len; k++)
			if (strstr(g_ptr_array_index(p->values, k),
				   "(08/") &&
			    !strstr(g_ptr_array_index(p->values, k),
				    "no driver")) {
				found = d->id;
				n++;
				break;
			}
	}
	g_free(pid);
	return n == 1 ? found : NULL;
}

static void scan_drives(Ctx *c)
{
	char *base = rpath(c, "/sys/block");
	GPtrArray *names = list_dir(base);
	GHashTable *paths = disk_paths(c);

	for (guint i = 0; i < names->len; i++) {
		const char *name = g_ptr_array_index(names, i);
		char *dir = g_build_filename(base, name, NULL);
		char *ddir = g_build_filename(dir, "device", NULL);
		char *hidden = attr(dir, "hidden");
		char *size = attr(dir, "size");
		char *rem = attr(dir, "removable");
		char *ro = attr(dir, "ro");
		char *rot = NULL, *model, *vendor, *rev, *serial, *id;
		gboolean optical = g_str_has_prefix(name, "sr");
		gboolean nvme = g_str_has_prefix(name, "nvme");
		guint64 bytes = size ? g_ascii_strtoull(size, NULL, 10) * 512 : 0;
		DiskPath *dp = g_hash_table_lookup(paths, name);
		GString *parts = g_string_new(NULL);
		GPtrArray *sub;
		DvDevice *d;

		if (hidden && !strcmp(hidden, "1")) {
			g_free(hidden);
			g_free(size);
			g_free(rem);
			g_free(ro);
			g_free(ddir);
			g_free(dir);
			g_string_free(parts, TRUE);
			continue;
		}
		{
			char *q = g_build_filename(dir, "queue", NULL);

			rot = attr(q, "rotational");
			g_free(q);
		}
		model = attr_text(ddir, "model");
		vendor = attr_text(ddir, "vendor");
		rev = attr_text(ddir, "rev");
		serial = attr_text(ddir, "serial");
		/* SATA disks name "ATA" as their vendor: no maker. */
		if (vendor && !g_ascii_strcasecmp(vendor, "ATA"))
			g_clear_pointer(&vendor, g_free);

		id = g_strconcat("disk:", name, NULL);
		d = add_device(c, dv_device_new(id, DV_BUS_BLOCK,
						DV_CAT_DRIVES));
		g_free(id);
		dv_set(&d->sysfs, dir + strlen(c->root));
		if (model && vendor &&
		    g_ascii_strncasecmp(model, vendor,
					strcspn(vendor, " ,.")))
			dv_setf(&d->name, "%s %s", vendor, model);
		else if (model)
			dv_set(&d->name, model);
		else
			dv_setf(&d->name, optical ? "Optical drive %s" :
						    "Drive %s",
				name);
		dv_set(&d->vendor, vendor);
		if (optical)
			dv_set(&d->type, "CD/DVD drive");
		else if (nvme)
			dv_set(&d->type, "Solid-state drive (NVMe)");
		else if (dp && !g_strcmp0(dp->how, "usb"))
			dv_set(&d->type, "USB drive");
		else if (rot && !strcmp(rot, "0"))
			dv_set(&d->type, "Solid-state drive");
		else if (rot && !strcmp(rot, "1"))
			dv_set(&d->type, "Hard disk");
		else
			dv_set(&d->type, "Drive");
		d->status = DV_ST_WORKING;
		dv_set(&d->driver, optical ? "sr" : nvme ? "nvme" : "sd");

		if (dp) {
			const char *parent = NULL;

			if (!g_strcmp0(dp->how, "usb"))
				parent = usb_storage_on(c, dp->pci);
			if (parent) {
				dv_set(&d->parent, parent);
			} else {
				char *pid = g_strconcat("pci:", dp->pci, NULL);

				if (find(c, pid))
					dv_set(&d->parent, pid);
				g_free(pid);
			}
			if (!g_strcmp0(dp->how, "ata") && dp->port)
				dv_setf(&d->location, "SATA port %.*s",
					(int)strcspn(dp->port, "."), dp->port);
			dv_prop_addf(d, "Connection", "%s on PCI %s", dp->how,
				     dp->pci);
		} else if (nvme) {
			/* nvme0n1 -> the controller nvme0 */
			char *ctrl = g_strndup(name, strcspn(name + 4, "nc") + 4);
			char *link = g_strdup_printf("%s/sys/class/nvme/%s/device",
						     c->root, ctrl);
			char *pci = link_pci(link);

			if (pci) {
				char *pid = g_strconcat("pci:", pci, NULL);

				if (find(c, pid))
					dv_set(&d->parent, pid);
				g_free(pid);
			}
			dv_setf(&d->location, "Namespace %s of %s", name, ctrl);
			g_free(pci);
			g_free(link);
			g_free(ctrl);
		}

		sub = list_dir(dir);
		for (guint k = 0; k < sub->len; k++) {
			const char *s = g_ptr_array_index(sub, k);

			if (g_str_has_prefix(s, name) && strcmp(s, name))
				g_string_append_printf(parts, "%s%s",
						       parts->len ? ", " : "",
						       s);
		}
		g_ptr_array_unref(sub);

		if (bytes) {
			char *st = size_text(bytes);

			dv_prop_add(d, "Capacity", st);
			g_free(st);
		} else if (optical) {
			dv_prop_add(d, "Capacity", "No disc");
		}
		dv_prop_add(d, "Model", model);
		dv_prop_add(d, "Firmware revision", rev);
		dv_prop_add(d, "Serial number", serial);
		dv_prop_addf(d, "Device file", "/dev/%s", name);
		dv_prop_add(d, "Partitions", parts->len ? parts->str : NULL);
		dv_prop_add(d, "Removable",
			    rem ? (!strcmp(rem, "1") ? "Yes" : "No") : NULL);
		dv_prop_add(d, "Read-only",
			    ro ? (!strcmp(ro, "1") ? "Yes" : "No") : NULL);
		dv_prop_add(d, "Kernel directory", d->sysfs);
		dv_prop_add(d, "Driver", d->driver);
		d->resources_known = TRUE;

		g_string_free(parts, TRUE);
		g_free(model);
		g_free(vendor);
		g_free(rev);
		g_free(serial);
		g_free(rot);
		g_free(hidden);
		g_free(size);
		g_free(rem);
		g_free(ro);
		g_free(ddir);
		g_free(dir);
	}
	g_hash_table_unref(paths);
	g_ptr_array_unref(names);
	g_free(base);
}

/* NVMe controllers: their name and identity on the PCI function. */
static void scan_nvme(Ctx *c)
{
	char *base = rpath(c, "/sys/class/nvme");
	GPtrArray *names = list_dir(base);

	for (guint i = 0; i < names->len; i++) {
		const char *name = g_ptr_array_index(names, i);
		char *dir = g_build_filename(base, name, NULL);
		char *dev = g_build_filename(dir, "device", NULL);
		char *pci = link_pci(dev);
		char *pid = pci ? g_strconcat("pci:", pci, NULL) : NULL;
		DvDevice *d = pid ? find(c, pid) : NULL;

		if (d) {
			char *v;

			dv_prop_add(d, "NVMe controller", name);
			if ((v = attr_text(dir, "model")))
				dv_prop_add(d, "Model", v);
			g_free(v);
			if ((v = attr_text(dir, "serial")))
				dv_prop_add(d, "Serial number", v);
			g_free(v);
			if ((v = attr_text(dir, "firmware_rev")))
				dv_prop_add(d, "Firmware revision", v);
			g_free(v);
			if ((v = attr_text(dir, "state")))
				dv_prop_add(d, "Controller state", v);
			g_free(v);
		}
		g_free(pid);
		g_free(pci);
		g_free(dev);
		g_free(dir);
	}
	g_ptr_array_unref(names);
	g_free(base);
}

/* ---- network interfaces --------------------------------------------------- */

/* Seconds since boot, or -1 when not known. */
static double uptime(Ctx *c)
{
	char *p = rpath(c, "/proc/uptime");
	char *t = read_all(p, 128, NULL);
	double v = -1;

	if (t)
		v = g_ascii_strtod(t, NULL);
	g_free(p);
	g_free(t);
	return v;
}

/* A network adapter whose driver runs but has made no network interface
 * of it: its start failed somewhere no driver reported (a Wi-Fi driver's
 * firmware loads and starts after it took the device).  Only once the
 * system has been up long enough for every driver to be done. */
static void check_net_adapters(Ctx *c)
{
	double up = uptime(c);

	if (up < 30)
		return;
	for (guint i = 0; i < c->scan->devices->len; i++) {
		DvDevice *d = g_ptr_array_index(c->scan->devices, i);
		const char *cls;
		guint class;

		if (d->bus != DV_BUS_PCI || d->status != DV_ST_WORKING ||
		    dv_device_prop(d, "Network interface"))
			continue;
		cls = dv_device_prop(d, "Class");
		if (!cls)
			continue;
		class = (guint)strtoul(cls, NULL, 16) >> 8;
		if (class != 0x0200 && class != 0x0280)
			continue;
		d->status = DV_ST_PROBLEM;
		dv_set(&d->note,
		       class == 0x0280 ?
			       "The driver runs, but it has not made a Wi-Fi "
			       "interface of this adapter: its firmware may "
			       "not have loaded or started. The system's log "
			       "(dmesg) has the driver's messages." :
			       "The driver runs, but it has not made a network "
			       "interface of this adapter. The system's log "
			       "(dmesg) has the driver's messages.");
	}
}

static void scan_net(Ctx *c)
{
	char *base = rpath(c, "/sys/class/net");
	GPtrArray *names = list_dir(base);

	for (guint i = 0; i < names->len; i++) {
		const char *name = g_ptr_array_index(names, i);
		char *dir = g_build_filename(base, name, NULL);
		char *dev = g_build_filename(dir, "device", NULL);
		char *wl = g_build_filename(dir, "wireless", NULL);
		gboolean wireless = is_dir(wl);
		char *pci = link_pci(dev);
		char *pid = pci ? g_strconcat("pci:", pci, NULL) : NULL;
		char *mac = attr_text(dir, "address");
		char *state = attr_text(dir, "operstate");
		char *type = attr_text(dir, "type");
		DvDevice *d = pid ? find(c, pid) : NULL;

		if (d) {
			dv_prop_addf(d, "Network interface", "%s%s", name,
				     wireless ? " (Wi-Fi)" : "");
			dv_prop_add(d, "Hardware address", mac);
			dv_prop_add(d, "Link state", state);
		} else {
			char *id = g_strconcat("net:", name, NULL);
			gboolean lo = type && !strcmp(type, "772");

			d = add_device(c, dv_device_new(
						  id, DV_BUS_NET,
						  lo ? DV_CAT_SOFTWARE :
						       DV_CAT_NETWORK));
			g_free(id);
			dv_set(&d->sysfs, dir + strlen(c->root));
			if (lo) {
				dv_set(&d->name, "Loopback network interface");
				dv_set(&d->type, "Network interface of the "
						 "system itself");
			} else {
				dv_setf(&d->name, "Network interface %s", name);
				dv_set(&d->type, "Network interface without a "
						 "PCI adapter");
			}
			d->status = DV_ST_SYSTEM;
			dv_prop_add(d, "Network interface", name);
			dv_prop_add(d, "Hardware address", mac);
			dv_prop_add(d, "Link state", state);
			dv_prop_add(d, "Kernel directory", d->sysfs);
			d->resources_known = TRUE;
		}
		g_free(mac);
		g_free(state);
		g_free(type);
		g_free(pid);
		g_free(pci);
		g_free(wl);
		g_free(dev);
		g_free(dir);
	}
	g_ptr_array_unref(names);
	g_free(base);
}

/* ---- sound ---------------------------------------------------------------- */

static const char *audio_type_text(unsigned type, gboolean input)
{
	switch (type) {
	case 1:
		return input ? "Built-in microphone" : "Speaker";
	case 2:
		return input ? "Headset microphone" : "Headphones";
	case 3:
		return input ? "Line in" : "Line out";
	case 4:
		return "HDMI";
	case 5:
		return "DisplayPort";
	case 6:
		return "Digital (S/PDIF)";
	case 7:
		return "Headset";
	default:
		return input ? "Sound input" : "Sound output";
	}
}

static void add_audio_ports(Ctx *c, DvDevice *card, const DvAudioCard *ac,
			    gboolean input)
{
	int n = input ? ac->n_in : ac->n_out;

	for (int i = 0; i < n && i < DV_AUDIO_MAX; i++) {
		const DvAudioPort *p = input ? &ac->in[i] : &ac->out[i];
		char *id = g_strdup_printf("audio:%s:%s:%d", card->id + 4,
					   input ? "in" : "out", i);
		DvDevice *d = add_device(c, dv_device_new(id, DV_BUS_AUDIO,
							  DV_CAT_AUDIO_IO));

		g_free(id);
		dv_setf(&d->name, "%s (%s)",
			p->name[0] ? p->name : audio_type_text(p->type, input),
			ac->card_name[0] ? ac->card_name : card->name);
		dv_setf(&d->type, "%s: %s", input ? "Sound input" : "Sound output",
			audio_type_text(p->type, input));
		dv_set(&d->vendor, card->vendor);
		dv_setf(&d->location, "On %s", card->name);
		dv_set(&d->parent, card->id);
		d->status = DV_ST_WORKING;
		dv_set(&d->driver, ac->driver[0] ? ac->driver : card->driver);
		if (p->built_in)
			dv_prop_add(d, "Connection", "Built in");
		else if (p->jack_detect)
			dv_prop_add(d, "Connection",
				    p->present ? "Plugged in" :
						 "Nothing plugged in");
		dv_prop_add(d, "In use", p->active ? "Yes" : "No");
		if (p->monitor[0])
			dv_prop_add(d, "Screen", p->monitor);
		dv_prop_add(d, "Codec", ac->codec);
		dv_prop_add(d, "Driver", d->driver);
		d->resources_known = TRUE;
	}
}

static void scan_sound(Ctx *c)
{
	char *base = rpath(c, "/sys/class/sound");
	GPtrArray *names = list_dir(base);
	GHashTable *probed = g_hash_table_new_full(g_str_hash, g_str_equal,
						   g_free, NULL);

	for (guint i = 0; i < names->len; i++) {
		const char *name = g_ptr_array_index(names, i);
		char *dir = g_build_filename(base, name, NULL);
		char *dev = g_build_filename(dir, "device", NULL);
		char *pci = link_pci(dev);
		char *ue = attr(dir, "uevent");
		char *node = NULL;
		DvDevice *d = NULL;

		if (!pci)
			pci = link_pci(dir);
		if (pci) {
			char *pid = g_strconcat("pci:", pci, NULL);

			d = find(c, pid);
			g_free(pid);
		}
		if (ue) {
			char *p = strstr(ue, "DEVNAME=");

			if (p) {
				p += 8;
				node = g_strndup(p, strcspn(p, "\n"));
			}
		}
		if (!node)
			node = g_strdup(name);
		if (d) {
			char *devnode = g_strconcat("/dev/", node, NULL);

			dv_prop_add(d, "Sound device files", devnode);
			/* One question per card, on its mixer node: opening
			 * a sound node claims its stream.  A node without an
			 * answer is of a card another driver has replaced. */
			if (c->in->audio && g_str_has_prefix(node, "mixer") &&
			    !g_hash_table_contains(probed, d->id)) {
				DvAudioCard *ac = g_new0(DvAudioCard, 1);

				if (c->in->audio(devnode, ac,
						 c->in->audio_data)) {
					g_hash_table_add(probed,
							 g_strdup(d->id));
					dv_prop_add(d, "Sound card",
						    ac->card_name);
					dv_prop_add(d, "Codec", ac->codec);
					add_audio_ports(c, d, ac, FALSE);
					add_audio_ports(c, d, ac, TRUE);
				}
				g_free(ac);
			}
			g_free(devnode);
		}
		g_free(node);
		g_free(ue);
		g_free(pci);
		g_free(dev);
		g_free(dir);
	}
	g_hash_table_unref(probed);
	g_ptr_array_unref(names);
	g_free(base);
}

/* ---- the computer and its firmware ---------------------------------------- */

static const char *chassis_text(guint t)
{
	switch (t) {
	case 3:
	case 4:
	case 5:
	case 6:
	case 7:
	case 15:
	case 16:
		return "Desktop computer";
	case 8:
	case 9:
	case 10:
	case 14:
		return "Notebook computer";
	case 11:
		return "Handheld computer";
	case 13:
		return "All-in-one computer";
	case 17:
	case 23:
	case 28:
		return "Server";
	case 30:
		return "Tablet";
	case 31:
	case 32:
		return "Convertible notebook";
	case 35:
	case 36:
		return "Mini computer";
	default:
		return "Computer";
	}
}

/* Placeholder texts firmware leaves in fields it did not fill. */
static gboolean dmi_real(const char *s)
{
	static const char *const junk[] = {
		"To be filled by O.E.M.", "To Be Filled By O.E.M.",
		"System Product Name", "System manufacturer", "Default string",
		"Not Specified", "None", "0", "N/A", "OEM",
	};

	if (!s || !*s)
		return FALSE;
	for (guint i = 0; i < G_N_ELEMENTS(junk); i++)
		if (!g_ascii_strcasecmp(s, junk[i]))
			return FALSE;
	return TRUE;
}

/* A product name that is an order number ("21KV0027GE") rather than a name. */
static gboolean looks_like_part_number(const char *s)
{
	guint digits = 0, n = 0;

	for (; s && *s; s++, n++) {
		if (*s == ' ')
			return FALSE;
		digits += g_ascii_isdigit(*s) != 0;
	}
	return n >= 6 && digits * 2 >= n;
}

static void scan_dmi(Ctx *c)
{
	char *dir = rpath(c, "/sys/class/dmi/id");
	char *f[11];
	static const char *const keys[] = {
		"sys_vendor",	 "product_name", "product_version",
		"product_family", "product_sku", "board_vendor",
		"board_name",	 "chassis_type", "bios_vendor",
		"bios_version",	 "bios_date",
	};
	gboolean any = FALSE;
	DvDevice *d;
	const char *efi;
	guint chassis = 0;

	for (guint i = 0; i < G_N_ELEMENTS(keys); i++) {
		f[i] = attr_text(dir, keys[i]);
		if (f[i] && !dmi_real(f[i]))
			g_clear_pointer(&f[i], g_free);
		any |= f[i] != NULL;
	}
	if (f[7])
		chassis = (guint)atoi(f[7]);

	d = add_device(c, dv_device_new("dmi:system", DV_BUS_DMI,
					DV_CAT_COMPUTER));
	if (f[2] && f[1] && looks_like_part_number(f[1]) &&
	    !looks_like_part_number(f[2]))
		dv_set(&d->name, f[2]);
	else if (f[1])
		dv_set(&d->name, f[1]);
	else
		dv_set(&d->name, chassis_text(chassis));
	if (f[0] && d->name && !g_str_has_prefix(d->name, f[0]) &&
	    g_ascii_strncasecmp(d->name, f[0], strlen(f[0]))) {
		char *n = g_strdup_printf("%s %s", f[0], d->name);

		dv_set(&d->name, n);
		g_free(n);
	}
	dv_set(&d->vendor, f[0]);
	dv_set(&d->type, chassis_text(chassis));
	d->status = DV_ST_SYSTEM;
	dv_prop_add(d, "Product name", f[1]);
	dv_prop_add(d, "Product version", f[2]);
	dv_prop_add(d, "Product family", f[3]);
	dv_prop_add(d, "Product SKU", f[4]);
	if (f[5] || f[6])
		dv_prop_addf(d, "Main board", "%s%s%s", f[5] ? f[5] : "",
			     f[5] && f[6] ? " " : "", f[6] ? f[6] : "");
	dv_prop_add(d, "Host name", c->scan->host_name);
	if (any)
		dv_set(&d->sysfs, "/sys/class/dmi/id");
	dv_prop_add(d, "Kernel directory", d->sysfs);
	d->resources_known = TRUE;

	if (f[8] || f[9]) {
		char *efipath = rpath(c, "/sys/firmware/efi");

		efi = is_dir(efipath) ? " (UEFI)" : "";
		g_free(efipath);
		d = add_device(c, dv_device_new("dmi:firmware", DV_BUS_DMI,
						DV_CAT_FIRMWARE));
		dv_setf(&d->name, "System firmware%s", efi);
		dv_set(&d->vendor, f[8]);
		dv_set(&d->type, "Firmware of the main board");
		d->status = DV_ST_SYSTEM;
		dv_set(&d->note, "LikeOS reads the firmware's tables and "
				 "uses its services while it starts.");
		dv_prop_add(d, "Version", f[9]);
		dv_prop_add(d, "Date", f[10]);
		dv_set(&d->sysfs, "/sys/class/dmi/id");
		dv_prop_add(d, "Kernel directory", d->sysfs);
		d->resources_known = TRUE;
	}
	for (guint i = 0; i < G_N_ELEMENTS(keys); i++)
		g_free(f[i]);
	g_free(dir);
}

/* ---- screens -------------------------------------------------------------- */

static void scan_monitors(Ctx *c)
{
	const char *gpu = NULL;
	int ngpu = 0;

	for (guint i = 0; i < c->scan->devices->len; i++) {
		DvDevice *d = g_ptr_array_index(c->scan->devices, i);

		if (d->category == DV_CAT_GRAPHICS &&
		    d->status == DV_ST_WORKING) {
			gpu = d->id;
			ngpu++;
		}
	}
	for (int i = 0; i < c->in->n_monitors; i++) {
		const DvMonitor *m = &c->in->monitors[i];
		char *id = g_strdup_printf("monitor:%d", i);
		DvDevice *d = add_device(c, dv_device_new(id, DV_BUS_MONITOR,
							  DV_CAT_MONITORS));
		const char *maker = m->manufacturer;

		g_free(id);
		if (maker && strlen(maker) == 3) {
			const char *n = dv_ids_pnp(c->ids, maker);

			if (n)
				maker = n;
		}
		if (m->model && *m->model)
			dv_set(&d->name, m->model);
		else
			dv_setf(&d->name, "Screen %d", i + 1);
		dv_set(&d->vendor, maker);
		dv_set(&d->type, m->connector &&
						 (g_str_has_prefix(m->connector, "eDP") ||
						  g_str_has_prefix(m->connector, "LVDS")) ?
					 "Built-in screen" :
					 "Screen");
		if (m->connector)
			dv_setf(&d->location, "Connector %s", m->connector);
		if (ngpu == 1)
			dv_set(&d->parent, gpu);
		d->status = DV_ST_SYSTEM;
		dv_set(&d->note, "The graphics adapter's driver shows the "
				 "desktop on this screen.");
		dv_prop_addf(d, "Resolution", "%d \xc3\x97 %d", m->width,
			     m->height);
		if (m->refresh_mhz > 0)
			dv_prop_addf(d, "Refresh rate", "%.2f Hz",
				     m->refresh_mhz / 1000.0);
		if (m->width_mm > 0 && m->height_mm > 0)
			dv_prop_addf(d, "Size", "%d \xc3\x97 %d mm (%.1f inches)",
				     m->width_mm, m->height_mm,
				     sqrt((double)m->width_mm * m->width_mm +
					  (double)m->height_mm * m->height_mm) /
					     25.4);
		dv_prop_add(d, "Connector", m->connector);
		dv_prop_add(d, "Manufacturer code", m->manufacturer);
		if (m->manufacturer && m->product)
			dv_prop_addf(d, "Hardware IDs", "%s%04X",
				     m->manufacturer, m->product);
		dv_prop_add(d, "Serial number", m->serial);
		if (m->year)
			dv_prop_addf(d, "Year made", "%d", m->year);
		dv_prop_add(d, "Primary screen", m->primary ? "Yes" : "No");
		d->resources_known = TRUE;
	}
}

/* ---- the whole scan ------------------------------------------------------- */

static GMutex ids_lock;
static DvIds *ids_cache;
static char *ids_dir;

static const DvIds *ids_for(const char *dir)
{
	const DvIds *r;

	g_mutex_lock(&ids_lock);
	if (!ids_cache || g_strcmp0(ids_dir, dir)) {
		dv_ids_free(ids_cache);
		g_free(ids_dir);
		ids_cache = dv_ids_load(dir);
		ids_dir = g_strdup(dir);
	}
	r = ids_cache;
	g_mutex_unlock(&ids_lock);
	return r;
}

/* Where a device without a location of its own sits: on its parent. */
static void fill_locations(DvScan *s)
{
	for (guint i = 0; i < s->devices->len; i++) {
		DvDevice *d = g_ptr_array_index(s->devices, i);
		DvDevice *p;

		if (d->parent && !g_hash_table_contains(s->by_id, d->parent))
			g_clear_pointer(&d->parent, g_free);
		if (d->location || !d->parent)
			continue;
		p = g_hash_table_lookup(s->by_id, d->parent);
		if (p)
			dv_setf(&d->location, "On %s", p->name);
	}
}

/* Who shows the picture (kernel/dev/video/fbdev.c): "firmware" for the
 * frame buffer the firmware set up at boot, else the driver's name. */
static void read_screen(Ctx *c)
{
	char *dir = rpath(c, "/sys/kernel/display");

	c->screen = attr_text(dir, "backend");
	c->screen_pci = attr_text(dir, "backend_pci");
	g_free(dir);
}

/* While the firmware's frame buffer shows the picture -- no graphics
 * driver took the screen over, or the one there could not -- it is a
 * display adapter of its own: the screen as the firmware set it up, at
 * that resolution, without acceleration. */
static void scan_screen(Ctx *c)
{
	DvDevice *d, *gpu = NULL;

	if (!c->screen || strcmp(c->screen, "firmware"))
		return;
	for (guint i = 0; i < c->scan->devices->len; i++) {
		DvDevice *g = g_ptr_array_index(c->scan->devices, i);

		if (g->bus == DV_BUS_PCI && g->category == DV_CAT_GRAPHICS) {
			gpu = g;
			break;
		}
	}
	d = add_device(c, dv_device_new("display:firmware", DV_BUS_NONE,
					DV_CAT_GRAPHICS));
	dv_set(&d->name, "Firmware frame buffer");
	dv_set(&d->vendor, "The computer's firmware");
	dv_set(&d->type, "Basic screen output");
	d->status = DV_ST_WORKING;
	dv_set(&d->driver, "fb");
	if (gpu)
		dv_set(&d->parent, gpu->id);
	dv_set(&d->note, gpu && (gpu->status == DV_ST_FAILED ||
				 gpu->status == DV_ST_PROBLEM) ?
				 "The graphics driver could not take the screen "
				 "over, so it stays as the firmware set it up at "
				 "start: one resolution, no acceleration." :
				 "No graphics driver has taken the screen over, "
				 "so it stays as the firmware set it up at "
				 "start: one resolution, no acceleration.");
	dv_prop_add(d, "Screen", "Shows the picture now");
	if (gpu)
		dv_prop_add(d, "Graphics adapter", gpu->name);
}

DvScan *dv_scan_run(const DvScanInput *in)
{
	DvScan *s = g_new0(DvScan, 1);
	Ctx c = { 0 };
	char *hw;

	s->ref = 1;
	s->devices = g_ptr_array_new_with_free_func(
		(GDestroyNotify)dv_device_free);
	s->by_id = g_hash_table_new(g_str_hash, g_str_equal);
	s->when = g_get_real_time();
	s->host_name = g_strdup(in->host_name ? in->host_name :
						g_get_host_name());

	c.in = in;
	c.root = in->sysroot ? in->sysroot : "";
	hw = in->hwdata ? g_strdup(in->hwdata) :
			  g_strconcat(c.root, "/usr/share/hwdata", NULL);
	c.ids = ids_for(hw);
	g_free(hw);
	c.scan = s;
	c.acpi_path = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
					    g_free);
	c.pci_bus = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
					  g_free);
	c.pci_on_bus = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
					     g_free);
	c.cpu_paths = g_ptr_array_new_with_free_func(g_free);
	c.roots = g_ptr_array_new_with_free_func(g_free);

	read_screen(&c);
	scan_pci(&c);
	scan_screen(&c);
	scan_acpi(&c);
	link_pci_tree(&c);
	scan_cpus(&c);
	scan_usb(&c);
	scan_input(&c);
	scan_nvme(&c);
	scan_drives(&c);
	scan_net(&c);
	check_net_adapters(&c);
	scan_sound(&c);
	scan_dmi(&c);
	scan_monitors(&c);

	g_hash_table_unref(c.acpi_path);
	g_hash_table_unref(c.pci_bus);
	g_hash_table_unref(c.pci_on_bus);
	g_ptr_array_unref(c.cpu_paths);
	g_ptr_array_unref(c.roots);
	g_free(c.screen);
	g_free(c.screen_pci);

	dv_scan_finish(s);
	fill_locations(s);
	return s;
}

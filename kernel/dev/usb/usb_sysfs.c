// LikeOS -- /sys/bus/usb/devices: the USB devices the xHCI controllers
// have addressed.
//
//   /sys/bus/usb/devices/<bus>-<port>/   one directory per configured device
//       idVendor, idProduct, bcdDevice      four hex digits
//       bDeviceClass, bDeviceSubClass,
//       bDeviceProtocol                     two hex digits (device descriptor)
//       speed        Mbit/s: 1.5, 12, 480, 5000
//       busnum       the controller's number (g_xhci 1, g_xhci_hid 2)
//       devnum       the USB address the controller gave the device
//       controller   the controller's PCI function, "0000:00:14.0"
//       manufacturer, product, serial
//                    the string descriptors, when the device has them
//       interfaces   one line per interface of configuration 1, alternate
//                    setting 0: "<num> <class> <subclass> <protocol>
//                    <driver or ->"
//       state        "configured"
//       driver_error zero or more lines "<iface> <driver> <errno> <text>":
//                    interface drivers that tried an interface and failed
//
//   A device the controller could not set up (reset, address, descriptor
//   or configuration failed while something is connected) is listed under
//   the same name with only
//       state        "failed"
//       speed        when the port reported one
//       controller
//       driver_error "- usbcore <errno> <text>"
//   until the port is disconnected or a later attempt succeeds.
//
// <bus>-<port> is the name the device events use for the same device
// (xhci_devevent).  Nothing here is kept: every listing asks the
// controllers' slot tables what is configured now, and a directory names
// its device by controller, slot and generation, so a file opened after
// the device went (or after another device took its slot) reads ENODEV
// instead of describing somebody else.  There are no hubs: a hub shows up
// as a device of class 09 that no driver took.
//
// Copyright (C) 2026 The LikeOS Project

#include <kernel/fs/sysfs.h>
#include <kernel/fs/pseudofs.h>
#include <kernel/dev/usb/xhci.h>
#include <kernel/ke/syscall.h>
#include <kernel/ke/sched.h>
#include <kernel/io/console.h>
#include <kernel/mm/memory.h>
#include <kernel/uapi/dirent.h>

#define USB_SYSFS_CTRLS 2
#define USB_SYSFS_PORTS 256

/* ---- what went wrong on a port ----
 *
 * Kept per root port for as long as the port has the device it is about:
 * a device that could not be set up, and the interface drivers that
 * failed on one that could.  A few records are enough (a failure is the
 * exception); when they are all taken a new one is not kept. */

#define USB_PORT_RECS 16
#define USB_PORT_ERR_LINES 4
#define USB_PORT_ERR_LEN (SYSFS_DRIVER_ERROR_LEN + 8)

struct usb_port_rec {
	uint8_t used;
	uint8_t ctrl, port;
	uint8_t failed; /* the device on the port could not be set up */
	uint8_t speed; /* XHCI_SPEED_*, 0 when unknown */
	uint8_t nlines;
	const pci_device_t *pci; /* the controller (failed devices) */
	char lines[USB_PORT_ERR_LINES][USB_PORT_ERR_LEN];
};

static struct usb_port_rec g_usb_recs[USB_PORT_RECS];
static spinlock_t g_usb_rec_lock = SPINLOCK_INIT("usb_port_rec");

/* The record of (ctrl, port), or a free one when `make' (lock held). */
static struct usb_port_rec *usb_rec_find(int ctrl, uint8_t port, int make)
{
	struct usb_port_rec *free_rec = NULL;

	for (int i = 0; i < USB_PORT_RECS; i++) {
		struct usb_port_rec *r = &g_usb_recs[i];

		if (r->used && r->ctrl == ctrl && r->port == port)
			return r;
		if (!r->used && !free_rec)
			free_rec = r;
	}
	if (!make || !free_rec)
		return NULL;
	mm_memset(free_rec, 0, sizeof(*free_rec));
	free_rec->used = 1;
	free_rec->ctrl = (uint8_t)ctrl;
	free_rec->port = port;
	return free_rec;
}

void usb_sysfs_port_failed(int ctrl, uint8_t port, uint8_t speed,
			   const pci_device_t *pci, int err, const char *text)
{
	char line[SYSFS_DRIVER_ERROR_LEN];
	struct usb_port_rec *r;
	uint64_t fl;

	if (ctrl < 0 || ctrl >= USB_SYSFS_CTRLS || !port)
		return;
	sysfs_driver_error_line(line, sizeof(line), "usbcore", err, text);
	spin_lock_irqsave(&g_usb_rec_lock, &fl);
	r = usb_rec_find(ctrl, port, 1);
	if (r) {
		r->failed = 1;
		r->speed = speed;
		r->pci = pci;
		ksnprintf(r->lines[0], USB_PORT_ERR_LEN, "- %s", line);
		r->nlines = 1;
	}
	spin_unlock_irqrestore(&g_usb_rec_lock, fl);
}

void usb_sysfs_port_clear(int ctrl, uint8_t port)
{
	struct usb_port_rec *r;
	uint64_t fl;

	spin_lock_irqsave(&g_usb_rec_lock, &fl);
	r = usb_rec_find(ctrl, port, 0);
	if (r)
		r->used = 0;
	spin_unlock_irqrestore(&g_usb_rec_lock, fl);
}

void usb_sysfs_iface_error(int ctrl, uint8_t port, int iface,
			   const char *driver, int err, const char *text)
{
	char line[SYSFS_DRIVER_ERROR_LEN], prefix[48];
	struct usb_port_rec *r;
	uint64_t fl;
	int i, plen;

	if (ctrl < 0 || ctrl >= USB_SYSFS_CTRLS || !port)
		return;
	sysfs_driver_error_line(line, sizeof(line), driver, err, text);
	/* "<iface> <driver> ": the line it replaces, if there is one */
	if (iface < 0)
		plen = ksnprintf(prefix, sizeof(prefix), "- ");
	else
		plen = ksnprintf(prefix, sizeof(prefix), "%d ", iface);
	for (i = 0; line[i] && line[i] != ' ' && plen < (int)sizeof(prefix) - 2;
	     i++)
		prefix[plen++] = line[i];
	prefix[plen++] = ' ';
	prefix[plen] = 0;
	spin_lock_irqsave(&g_usb_rec_lock, &fl);
	if (err == 0 && !text) {
		/* the driver got it working after all: its line goes */
		r = usb_rec_find(ctrl, port, 0);
		for (i = 0; r && i < r->nlines; i++) {
			if (kstrncmp(r->lines[i], prefix, (size_t)plen))
				continue;
			for (int k = i + 1; k < r->nlines; k++)
				kmemcpy(r->lines[k - 1], r->lines[k],
					USB_PORT_ERR_LEN);
			r->nlines--;
			break;
		}
		if (r && !r->nlines && !r->failed)
			r->used = 0;
		spin_unlock_irqrestore(&g_usb_rec_lock, fl);
		return;
	}
	r = usb_rec_find(ctrl, port, 1);
	if (r) {
		for (i = 0; i < r->nlines; i++)
			if (!kstrncmp(r->lines[i], prefix, (size_t)plen))
				break;
		if (i == r->nlines) {
			if (r->nlines < USB_PORT_ERR_LINES)
				r->nlines++;
			i = r->nlines - 1;
		}
		if (iface < 0)
			ksnprintf(r->lines[i], USB_PORT_ERR_LEN, "- %s", line);
		else
			ksnprintf(r->lines[i], USB_PORT_ERR_LEN, "%d %s",
				  iface, line);
	}
	spin_unlock_irqrestore(&g_usb_rec_lock, fl);
}

/* What a port's record says: its lines (into buf) and, through *failed
 * and *speed, whether it is a device that could not be set up. */
static long usb_rec_show(int ctrl, uint8_t port, char *buf, long cap,
			 int *failed, uint8_t *speed,
			 const pci_device_t **pci)
{
	struct usb_port_rec *r;
	uint64_t fl;
	long p = 0;

	*failed = 0;
	spin_lock_irqsave(&g_usb_rec_lock, &fl);
	r = usb_rec_find(ctrl, port, 0);
	if (r) {
		*failed = r->failed;
		if (speed)
			*speed = r->speed;
		if (pci)
			*pci = r->pci;
		for (int i = 0; buf && i < r->nlines; i++)
			p = pfs_printf(buf, cap, p, "%s", r->lines[i]);
	}
	spin_unlock_irqrestore(&g_usb_rec_lock, fl);
	return p;
}

/* A device directory's arg2: controller, slot, generation. */
static uint64_t usb_dev_key(int ctrl, int slot, uint32_t gen)
{
	return ((uint64_t)ctrl << 40) | ((uint64_t)slot << 32) | gen;
}

static int usb_dev_get(const struct pfs_node *n, usb_device_t *out,
		       const pci_device_t **pci, int *ctrl)
{
	uint64_t k = n->arg2;

	*ctrl = (int)((k >> 40) & 0xFF);
	return xhci_usb_snapshot(*ctrl, (int)((k >> 32) & 0xFF),
				 (uint32_t)k, out, pci);
}

/* ---- attribute files ---- */

enum {
	UA_VENDOR,
	UA_PRODUCT,
	UA_BCD,
	UA_CLASS,
	UA_SUBCLASS,
	UA_PROTOCOL,
	UA_SPEED,
	UA_BUSNUM,
	UA_DEVNUM,
	UA_CONTROLLER,
	UA_MANUFACTURER,
	UA_PRODUCT_STR,
	UA_SERIAL,
	UA_INTERFACES,
	UA_STATE,
	UA_DRIVER_ERROR,
	UA_N
};

static const char *const g_usb_attr_names[UA_N] = {
	[UA_VENDOR] = "idVendor",
	[UA_PRODUCT] = "idProduct",
	[UA_BCD] = "bcdDevice",
	[UA_CLASS] = "bDeviceClass",
	[UA_SUBCLASS] = "bDeviceSubClass",
	[UA_PROTOCOL] = "bDeviceProtocol",
	[UA_SPEED] = "speed",
	[UA_BUSNUM] = "busnum",
	[UA_DEVNUM] = "devnum",
	[UA_CONTROLLER] = "controller",
	[UA_MANUFACTURER] = "manufacturer",
	[UA_PRODUCT_STR] = "product",
	[UA_SERIAL] = "serial",
	[UA_INTERFACES] = "interfaces",
	[UA_STATE] = "state",
	[UA_DRIVER_ERROR] = "driver_error",
};

static const char *usb_speed_name(uint8_t speed)
{
	switch (speed) {
	case XHCI_SPEED_LOW:
		return "1.5";
	case XHCI_SPEED_FULL:
		return "12";
	case XHCI_SPEED_HIGH:
		return "480";
	case XHCI_SPEED_SUPER:
		return "5000";
	default:
		return "unknown";
	}
}

/* Is the attribute there for this device (the strings only when it has
 * them). */
static int usb_attr_present(const usb_device_t *d, int a)
{
	switch (a) {
	case UA_MANUFACTURER:
		return d->manufacturer[0] != 0;
	case UA_PRODUCT_STR:
		return d->product[0] != 0;
	case UA_SERIAL:
		return d->serial[0] != 0;
	default:
		return 1;
	}
}

static long usb_attr_show(struct pfs_node *n, char *buf, long cap)
{
	const pci_device_t *pci = NULL;
	usb_device_t d;
	long p = 0;
	int ctrl;

	/* the attribute's index is in the node's arg, the device in arg2 */
	if (usb_dev_get(n, &d, &pci, &ctrl))
		return -ENODEV;
	switch ((int)(uintptr_t)n->arg) {
	case UA_VENDOR:
		return pfs_printf(buf, cap, 0, "%04x\n", d.vendor_id);
	case UA_PRODUCT:
		return pfs_printf(buf, cap, 0, "%04x\n", d.product_id);
	case UA_BCD:
		return pfs_printf(buf, cap, 0, "%04x\n", d.bcd_device);
	case UA_CLASS:
		return pfs_printf(buf, cap, 0, "%02x\n", d.dev_class);
	case UA_SUBCLASS:
		return pfs_printf(buf, cap, 0, "%02x\n", d.dev_subclass);
	case UA_PROTOCOL:
		return pfs_printf(buf, cap, 0, "%02x\n", d.dev_protocol);
	case UA_SPEED:
		return pfs_printf(buf, cap, 0, "%s\n", usb_speed_name(d.speed));
	case UA_BUSNUM:
		return pfs_printf(buf, cap, 0, "%d\n", ctrl + 1);
	case UA_DEVNUM:
		return pfs_printf(buf, cap, 0, "%u\n", (unsigned)d.address);
	case UA_CONTROLLER:
		if (!pci)
			return 0;
		return pfs_printf(buf, cap, 0, "%04x:%02x:%02x.%x\n",
				  pci->segment, pci->bus, pci->device,
				  pci->function);
	case UA_MANUFACTURER:
		return pfs_printf(buf, cap, 0, "%s\n", d.manufacturer);
	case UA_PRODUCT_STR:
		return pfs_printf(buf, cap, 0, "%s\n", d.product);
	case UA_SERIAL:
		return pfs_printf(buf, cap, 0, "%s\n", d.serial);
	case UA_INTERFACES:
		for (int i = 0; i < d.num_ifaces && i < USB_SYSFS_MAX_IFACES;
		     i++) {
			const struct usb_iface_info *ii = &d.ifaces[i];

			p = pfs_printf(buf, cap, p, "%u %02x %02x %02x %s\n",
				       (unsigned)ii->num, ii->class_code,
				       ii->subclass, ii->protocol,
				       ii->driver ? ii->driver : "-");
		}
		return p;
	case UA_STATE:
		return pfs_printf(buf, cap, 0, "configured\n");
	case UA_DRIVER_ERROR: {
		int failed;

		return usb_rec_show(ctrl, d.port, buf, cap, &failed, NULL,
				    NULL);
	}
	default:
		return -EINVAL;
	}
}

/* ---- a device that could not be set up ---- */

/* Its directory's arg2: this bit, controller, port. */
#define USB_FAILED_KEY (1ULL << 63)

static int usb_failed_get(const struct pfs_node *n, int *ctrl, uint8_t *port)
{
	int failed;

	*ctrl = (int)((n->arg2 >> 8) & 0xFF);
	*port = (uint8_t)(n->arg2 & 0xFF);
	usb_rec_show(*ctrl, *port, NULL, 0, &failed, NULL, NULL);
	return failed ? 0 : -ENODEV;
}

enum { UF_STATE, UF_SPEED, UF_CONTROLLER, UF_DRIVER_ERROR, UF_N };

static const char *const g_usb_failed_names[UF_N] = {
	[UF_STATE] = "state",
	[UF_SPEED] = "speed",
	[UF_CONTROLLER] = "controller",
	[UF_DRIVER_ERROR] = "driver_error",
};

static int usb_failed_present(int ctrl, uint8_t port, int a)
{
	const pci_device_t *pci = NULL;
	uint8_t speed = 0;
	int failed;

	usb_rec_show(ctrl, port, NULL, 0, &failed, &speed, &pci);
	if (!failed)
		return 0;
	if (a == UF_SPEED)
		return speed != 0;
	if (a == UF_CONTROLLER)
		return pci != NULL;
	return 1;
}

static long usb_failed_show(struct pfs_node *n, char *buf, long cap)
{
	const pci_device_t *pci = NULL;
	uint8_t speed = 0, port;
	int ctrl, failed;

	if (usb_failed_get(n, &ctrl, &port))
		return -ENODEV;
	switch ((int)(uintptr_t)n->arg) {
	case UF_STATE:
		return pfs_printf(buf, cap, 0, "failed\n");
	case UF_SPEED:
		usb_rec_show(ctrl, port, NULL, 0, &failed, &speed, NULL);
		return pfs_printf(buf, cap, 0, "%s\n", usb_speed_name(speed));
	case UF_CONTROLLER:
		usb_rec_show(ctrl, port, NULL, 0, &failed, NULL, &pci);
		if (!pci)
			return 0;
		return pfs_printf(buf, cap, 0, "%04x:%02x:%02x.%x\n",
				  pci->segment, pci->bus, pci->device,
				  pci->function);
	case UF_DRIVER_ERROR:
		return usb_rec_show(ctrl, port, buf, cap, &failed, NULL, NULL);
	default:
		return -EINVAL;
	}
}

static int usb_failed_list(struct pfs_node *dir, unsigned *cursor,
			   char *name, long cap, int *type)
{
	uint8_t port;
	int ctrl;

	if (usb_failed_get(dir, &ctrl, &port))
		return 0;
	for (unsigned a = *cursor; a < UF_N; a++) {
		if (!usb_failed_present(ctrl, port, (int)a))
			continue;
		ksnprintf(name, (size_t)cap, "%s", g_usb_failed_names[a]);
		*type = DT_REG;
		*cursor = a + 1;
		return 1;
	}
	return 0;
}

static struct pfs_node *usb_failed_lookup(struct pfs_node *dir,
					  const char *name)
{
	struct pfs_node *n;
	uint8_t port;
	int ctrl, a;

	for (a = 0; a < UF_N; a++)
		if (!kstrcmp(name, g_usb_failed_names[a]))
			break;
	if (a == UF_N || usb_failed_get(dir, &ctrl, &port) ||
	    !usb_failed_present(ctrl, port, a))
		return NULL;
	n = pfs_node_new(dir->fs, dir, name, PFS_FILE);
	if (!n)
		return NULL;
	n->arg = (void *)(uintptr_t)a;
	n->arg2 = dir->arg2;
	n->show = usb_failed_show;
	return n;
}

/* Is the port's device one that could not be set up (and no configured
 * device there)? */
static int usb_port_failed(int ctrl, uint8_t port)
{
	int failed;

	usb_rec_show(ctrl, port, NULL, 0, &failed, NULL, NULL);
	return failed;
}

/* ---- a device's directory ---- */

static int usb_dev_list(struct pfs_node *dir, unsigned *cursor, char *name,
			long cap, int *type)
{
	const pci_device_t *pci;
	usb_device_t d;
	int ctrl;

	if (usb_dev_get(dir, &d, &pci, &ctrl))
		return 0;
	for (unsigned a = *cursor; a < UA_N; a++) {
		if (!usb_attr_present(&d, (int)a))
			continue;
		ksnprintf(name, (size_t)cap, "%s", g_usb_attr_names[a]);
		*type = DT_REG;
		*cursor = a + 1;
		return 1;
	}
	return 0;
}

static struct pfs_node *usb_dev_lookup(struct pfs_node *dir, const char *name)
{
	const pci_device_t *pci;
	struct pfs_node *n;
	usb_device_t d;
	int ctrl, a;

	for (a = 0; a < UA_N; a++)
		if (!kstrcmp(name, g_usb_attr_names[a]))
			break;
	if (a == UA_N || usb_dev_get(dir, &d, &pci, &ctrl) ||
	    !usb_attr_present(&d, a))
		return NULL;
	n = pfs_node_new(dir->fs, dir, name, PFS_FILE);
	if (!n)
		return NULL;
	n->arg = (void *)(uintptr_t)a;
	n->arg2 = dir->arg2;
	n->show = usb_attr_show;
	return n;
}

/* ---- /sys/bus/usb/devices ---- */

/* The listing's key: controller * 256 + root port. */
static int usb_devices_list(struct pfs_node *dir, unsigned *cursor,
			    char *name, long cap, int *type)
{
	(void)dir;
	for (unsigned key = *cursor; key < USB_SYSFS_CTRLS * USB_SYSFS_PORTS;
	     key++) {
		int ctrl = (int)(key / USB_SYSFS_PORTS), slot;
		uint8_t port = (uint8_t)(key % USB_SYSFS_PORTS);
		uint32_t gen;

		if (!port || (xhci_usb_find(ctrl, port, &slot, &gen) &&
			       !usb_port_failed(ctrl, port)))
			continue;
		ksnprintf(name, (size_t)cap, "%d-%u", ctrl + 1, (unsigned)port);
		*type = DT_DIR;
		*cursor = key + 1;
		return 1;
	}
	return 0;
}

/* A decimal number without sign or leading zeros at *p, up to `max'. */
static int usb_parse_num(const char **p, unsigned max, unsigned *out)
{
	const char *s = *p;
	unsigned v = 0;

	if (*s < '0' || *s > '9' || (*s == '0' && s[1] >= '0' && s[1] <= '9'))
		return -1;
	while (*s >= '0' && *s <= '9') {
		v = v * 10 + (unsigned)(*s++ - '0');
		if (v > max)
			return -1;
	}
	*p = s;
	*out = v;
	return 0;
}

static struct pfs_node *usb_devices_lookup(struct pfs_node *dir,
					   const char *name)
{
	const char *p = name;
	unsigned bus, port;
	struct pfs_node *n;
	uint32_t gen;
	int slot;

	if (usb_parse_num(&p, USB_SYSFS_CTRLS, &bus) || bus < 1 || *p++ != '-' ||
	    usb_parse_num(&p, USB_SYSFS_PORTS - 1, &port) || port < 1 || *p)
		return NULL;
	if (xhci_usb_find((int)bus - 1, (uint8_t)port, &slot, &gen)) {
		if (!usb_port_failed((int)bus - 1, (uint8_t)port))
			return NULL;
		n = pfs_node_new(dir->fs, dir, name, PFS_DIR);
		if (!n)
			return NULL;
		n->arg2 = USB_FAILED_KEY | ((uint64_t)(bus - 1) << 8) | port;
		pfs_set_dynamic(n, usb_failed_list, usb_failed_lookup);
		return n;
	}
	n = pfs_node_new(dir->fs, dir, name, PFS_DIR);
	if (!n)
		return NULL;
	n->arg2 = usb_dev_key((int)bus - 1, slot, gen);
	pfs_set_dynamic(n, usb_dev_list, usb_dev_lookup);
	return n;
}

void usb_sysfs_init(void)
{
	struct pfs_node t;

	/* dynamic from the moment it exists */
	mm_memset(&t, 0, sizeof(t));
	t.list = usb_devices_list;
	t.lookup = usb_devices_lookup;
	sysfs_add_node("bus/usb/devices", PFS_DIR, &t);
}

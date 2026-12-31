// LikeOS -- Device Viewer tests: fixture trees (fixture.h).
//
// Copyright (C) 2026 The LikeOS Project

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <glib/gstdio.h>

#include "fixture.h"

char *fx_new_root(void)
{
	GError *err = NULL;
	char *root = g_dir_make_tmp("dv-fixture-XXXXXX", &err);

	g_assert_no_error(err);
	return root;
}

static void remove_tree(const char *path)
{
	GDir *d = g_dir_open(path, 0, NULL);
	const char *n;

	if (d) {
		while ((n = g_dir_read_name(d))) {
			char *p = g_build_filename(path, n, NULL);

			if (g_file_test(p, G_FILE_TEST_IS_SYMLINK) ||
			    !g_file_test(p, G_FILE_TEST_IS_DIR))
				g_unlink(p);
			else
				remove_tree(p);
			g_free(p);
		}
		g_dir_close(d);
	}
	g_rmdir(path);
}

void fx_remove(char *root)
{
	if (root && strlen(root) > 8)
		remove_tree(root);
	g_free(root);
}

static char *full(const char *root, const char *path)
{
	return g_strconcat(root, path, NULL);
}

void fx_dir(const char *root, const char *path)
{
	char *p = full(root, path);

	g_assert_cmpint(g_mkdir_with_parents(p, 0755), ==, 0);
	g_free(p);
}

static void parent_dir(const char *p)
{
	char *d = g_path_get_dirname(p);

	g_assert_cmpint(g_mkdir_with_parents(d, 0755), ==, 0);
	g_free(d);
}

void fx_file(const char *root, const char *path, const char *fmt, ...)
{
	char *p = full(root, path);
	char *text;
	va_list ap;
	GError *err = NULL;

	va_start(ap, fmt);
	text = g_strdup_vprintf(fmt, ap);
	va_end(ap);
	parent_dir(p);
	g_file_set_contents(p, text, -1, &err);
	g_assert_no_error(err);
	g_free(text);
	g_free(p);
}

static void fx_bytes(const char *root, const char *path, const guchar *b,
		     gsize n)
{
	char *p = full(root, path);
	GError *err = NULL;

	parent_dir(p);
	g_file_set_contents(p, (const char *)b, (gssize)n, &err);
	g_assert_no_error(err);
	g_free(p);
}

void fx_link(const char *root, const char *path, const char *target)
{
	char *p = full(root, path);

	parent_dir(p);
	g_unlink(p);
	g_assert_cmpint(symlink(target, p), ==, 0);
	g_free(p);
}

void fx_unlink(const char *root, const char *path)
{
	char *p = full(root, path);

	if (g_file_test(p, G_FILE_TEST_IS_DIR) &&
	    !g_file_test(p, G_FILE_TEST_IS_SYMLINK))
		remove_tree(p);
	else
		g_unlink(p);
	g_free(p);
}

/* ---- PCI: what kernel/fs/sysfs.c makes ----------------------------------- */

/* secondary >= 0: a bridge (header type 1) to that bus. */
static void pci(const char *root, const char *addr, guint vendor,
		guint device, guint sv, guint sd, guint rev, guint cls,
		const char *driver, const char *irq, int secondary,
		const char *resource)
{
	char *base = g_strdup_printf("/sys/bus/pci/devices/%s", addr);
	char *p;
	guchar config[256] = { 0 };

#define F(name, ...)                                              \
	do {                                                      \
		p = g_strdup_printf("%s/%s", base, name);         \
		fx_file(root, p, __VA_ARGS__);                    \
		g_free(p);                                        \
	} while (0)
	F("vendor", "0x%04x\n", vendor);
	F("device", "0x%04x\n", device);
	F("subsystem_vendor", "0x%04x\n", sv);
	F("subsystem_device", "0x%04x\n", sd);
	F("revision", "0x%02x\n", rev);
	F("class", "0x%06x\n", cls);
	F("uevent",
	  "DRIVER=%s\nPCI_CLASS=%X\nPCI_ID=%04X:%04X\nPCI_SUBSYS_ID=%04X:%04X\n"
	  "PCI_SLOT_NAME=%s\n",
	  driver ? driver : "", cls, vendor, device, sv, sd, addr);
	F("resource", "%s",
	  resource ? resource :
		     "0x0000000000000000 0x0000000000000000 0x0000000000000000\n");
	if (irq)
		F("irq", "%s\n", irq);
#undef F
	config[0] = (guchar)vendor;
	config[1] = (guchar)(vendor >> 8);
	config[2] = (guchar)device;
	config[3] = (guchar)(device >> 8);
	config[0x08] = (guchar)rev;
	config[0x09] = (guchar)cls;
	config[0x0a] = (guchar)(cls >> 8);
	config[0x0b] = (guchar)(cls >> 16);
	if (secondary >= 0) {
		config[0x0e] = 0x01;
		config[0x19] = (guchar)secondary;
		config[0x1a] = (guchar)secondary;
	}
	p = g_strdup_printf("%s/config", base);
	fx_bytes(root, p, config, sizeof(config));
	g_free(p);
	p = g_strdup_printf("%s/subsystem", base);
	fx_link(root, p, "../../../bus/pci");
	g_free(p);
	if (driver) {
		char *t = g_strdup_printf("../../drivers/%s", driver);

		p = g_strdup_printf("%s/driver", base);
		fx_link(root, p, t);
		g_free(p);
		g_free(t);
	}
	g_free(base);
}

/* ---- USB: kernel/dev/usb/usb_sysfs.c ----------------------------------- */

static void usb(const char *root, const char *name, guint vendor,
		guint product, guint bcd, guint cls, guint sub, guint proto,
		const char *speed, const char *controller,
		const char *manufacturer, const char *productstr,
		const char *serial, const char *interfaces)
{
	char *base = g_strdup_printf("/sys/bus/usb/devices/%s", name);
	char *p;
	guint bus = 0;

	sscanf(name, "%u-", &bus);
#define F(n, ...)                                              \
	do {                                                   \
		p = g_strdup_printf("%s/%s", base, n);         \
		fx_file(root, p, __VA_ARGS__);                 \
		g_free(p);                                     \
	} while (0)
	F("idVendor", "%04x\n", vendor);
	F("idProduct", "%04x\n", product);
	F("bcdDevice", "%04x\n", bcd);
	F("bDeviceClass", "%02x\n", cls);
	F("bDeviceSubClass", "%02x\n", sub);
	F("bDeviceProtocol", "%02x\n", proto);
	F("speed", "%s\n", speed);
	F("busnum", "%u\n", bus);
	F("devnum", "%u\n", 3);
	F("controller", "%s\n", controller);
	if (manufacturer)
		F("manufacturer", "%s\n", manufacturer);
	if (productstr)
		F("product", "%s\n", productstr);
	if (serial)
		F("serial", "%s\n", serial);
	F("interfaces", "%s", interfaces);
#undef F
	g_free(base);
}

/* ---- ACPI: kernel/hal/acpi_sysfs.c ------------------------------------- */

static void acpi(const char *root, const char *name, const char *hid,
		 const char *cids, const char *path, guint sta,
		 const char *driver, const char *physical_node)
{
	char *base = g_strdup_printf("/sys/bus/acpi/devices/%s", name);
	char *p;

#define F(n, ...)                                              \
	do {                                                   \
		p = g_strdup_printf("%s/%s", base, n);         \
		fx_file(root, p, __VA_ARGS__);                 \
		g_free(p);                                     \
	} while (0)
	F("hid", "%s\n", hid);
	F("uid", "%s", "");
	F("cids", "%s%s", cids ? cids : "", cids ? "\n" : "");
	F("path", "%s\n", path);
	F("status", "0x%02x\n", sta);
	F("description", "%s", "");
#undef F
	if (driver) {
		char *t = g_strdup_printf("../../drivers/%s", driver);

		p = g_strdup_printf("%s/driver", base);
		fx_link(root, p, t);
		g_free(p);
		g_free(t);
	}
	if (physical_node) {
		char *t = g_strdup_printf("/sys/bus/pci/devices/%s",
					  physical_node);

		p = g_strdup_printf("%s/physical_node", base);
		fx_link(root, p, t);
		g_free(p);
		g_free(t);
	}
	g_free(base);
}

/* ---- the rest ---------------------------------------------------------- */

static void cpuinfo(const char *root, int n, const char *model)
{
	GString *s = g_string_new(NULL);

	for (int i = 0; i < n; i++) {
		g_string_append_printf(s, "processor\t: %d\n", i);
		g_string_append_printf(s, "vendor_id\t: GenuineIntel\n");
		if (model)
			g_string_append_printf(s, "model name\t: %s\n", model);
		g_string_append_printf(s, "cpu MHz\t\t: 2995.204\n\n");
		if (model) {
			char *p = g_strdup_printf(
				"/sys/devices/system/cpu/cpu%d/cpufreq/"
				"cpuinfo_max_freq", i);
			fx_file(root, p, "4800000\n");
			g_free(p);
		}
	}
	fx_file(root, "/proc/cpuinfo", "%s", s->str);
	g_string_free(s, TRUE);
}

/* /sys/block/<disk> with its device/ directory and partitions. */
static void disk(const char *root, const char *name, guint64 sectors,
		 int removable, int rotational, const char *vendor,
		 const char *model, const char *rev, const char *serial,
		 int nparts)
{
	char *p;

	p = g_strdup_printf("/sys/block/%s/size", name);
	fx_file(root, p, "%" G_GUINT64_FORMAT "\n", sectors);
	g_free(p);
	p = g_strdup_printf("/sys/block/%s/removable", name);
	fx_file(root, p, "%d\n", removable);
	g_free(p);
	p = g_strdup_printf("/sys/block/%s/ro", name);
	fx_file(root, p, "0\n");
	g_free(p);
	p = g_strdup_printf("/sys/block/%s/hidden", name);
	fx_file(root, p, "0\n");
	g_free(p);
	p = g_strdup_printf("/sys/block/%s/queue/rotational", name);
	fx_file(root, p, "%d\n", rotational);
	g_free(p);
	p = g_strdup_printf("/sys/block/%s/device/vendor", name);
	fx_file(root, p, "%s\n", vendor ? vendor : "");
	g_free(p);
	p = g_strdup_printf("/sys/block/%s/device/model", name);
	fx_file(root, p, "%s\n", model);
	g_free(p);
	p = g_strdup_printf("/sys/block/%s/device/rev", name);
	fx_file(root, p, "%s\n", rev);
	g_free(p);
	p = g_strdup_printf("/sys/block/%s/device/serial", name);
	fx_file(root, p, "%s\n", serial);
	g_free(p);
	p = g_strdup_printf("/sys/block/%s/subsystem", name);
	fx_link(root, p, "../../class/block");
	g_free(p);
	for (int i = 1; i <= nparts; i++) {
		gboolean sep = g_ascii_isdigit(name[strlen(name) - 1]);

		p = g_strdup_printf("/sys/block/%s/%s%s%d/partition", name,
				    name, sep ? "p" : "", i);
		fx_file(root, p, "%d\n", i);
		g_free(p);
	}
}

static void netif(const char *root, const char *name, int type,
		  const char *mac, const char *state, const char *pci,
		  gboolean wireless)
{
	char *p;

	p = g_strdup_printf("/sys/class/net/%s/type", name);
	fx_file(root, p, "%d\n", type);
	g_free(p);
	p = g_strdup_printf("/sys/class/net/%s/address", name);
	fx_file(root, p, "%s\n", mac);
	g_free(p);
	p = g_strdup_printf("/sys/class/net/%s/operstate", name);
	fx_file(root, p, "%s\n", state);
	g_free(p);
	p = g_strdup_printf("/sys/class/net/%s/subsystem", name);
	fx_link(root, p, "/sys/class/net");
	g_free(p);
	if (pci) {
		char *t = g_strdup_printf("/sys/bus/pci/devices/%s", pci);

		p = g_strdup_printf("/sys/class/net/%s/device", name);
		fx_link(root, p, t);
		g_free(p);
		g_free(t);
	}
	if (wireless) {
		p = g_strdup_printf("/sys/class/net/%s/wireless", name);
		fx_dir(root, p);
		g_free(p);
	}
}

/* kernel/fs/sysfs.c sysfs_add_char_device(): the node's directory with its
 * PCI function, an absolute class link to it. */
static void sound_node(const char *root, const char *name, const char *pci,
		       guint minor)
{
	char *dir = g_strdup_printf("/sys/bus/pci/devices/%s/sound/%s", pci,
				    name);
	char *p, *t;

	p = g_strdup_printf("%s/uevent", dir);
	fx_file(root, p, "MAJOR=14\nMINOR=%u\nDEVNAME=%s\n", minor, name);
	g_free(p);
	p = g_strdup_printf("%s/dev", dir);
	fx_file(root, p, "14:%u\n", minor);
	g_free(p);
	p = g_strdup_printf("%s/device", dir);
	fx_link(root, p, "../..");
	g_free(p);
	p = g_strdup_printf("/sys/class/sound/%s", name);
	t = g_strdup_printf("/sys%s", dir + 4);
	fx_link(root, p, t);
	g_free(p);
	g_free(t);
	g_free(dir);
}

/* Windows with the sizes the kernel measured before a driver bound
 * (kernel/fs/sysfs.c pci_show_resource); a bridge, never measured, gets
 * one page (res_bridge). */
static const char res_iwl[] =
	"0x0000006045214000 0x0000006045217fff 0x0000000000000200\n"
	"0x0000000000000000 0x0000000000000000 0x0000000000000000\n";
static const char res_e1000e[] =
	"0x00000000a5100000 0x00000000a511ffff 0x0000000000000200\n";
static const char res_smbus[] =
	"0x000000604522c000 0x000000604522c0ff 0x0000000000000200\n"
	"0x000000000000efa0 0x000000000000efbf 0x0000000000000101\n";
static const char res_bridge[] =
	"0x0000000080000000 0x0000000080000fff 0x0000000000000200\n";

void fx_notebook(const char *root)
{
	/* PCI */
	pci(root, "0000:00:00.0", 0x8086, 0x7d01, 0x17aa, 0x2312, 0x04,
	    0x060000, NULL, "none", -1, res_bridge);
	pci(root, "0000:00:02.0", 0x8086, 0x7d55, 0x17aa, 0x2312, 0x08,
	    0x030000, "i915", "msi 1: 140", -1, NULL);
	pci(root, "0000:00:04.0", 0x8086, 0x7d03, 0x17aa, 0x2312, 0x04,
	    0x118000, NULL, "intx 16", -1, NULL);
	pci(root, "0000:00:06.0", 0x8086, 0x7e4d, 0x17aa, 0x2312, 0x20,
	    0x060400, NULL, "none", 2, NULL);
	pci(root, "0000:00:0b.0", 0x8086, 0x7d1d, 0x17aa, 0x2312, 0x04,
	    0x120000, NULL, "none", -1, NULL);
	pci(root, "0000:00:0d.0", 0x8086, 0x7ec0, 0x17aa, 0x2312, 0x10,
	    0x0c0330, "xhci", "msi 1: 128", -1, NULL);
	pci(root, "0000:00:14.0", 0x8086, 0x7e7d, 0x17aa, 0x2312, 0x20,
	    0x0c0330, "xhci", "msi 1: 129", -1, NULL);
	pci(root, "0000:00:14.3", 0x8086, 0x7740, 0x8086, 0x0094, 0x1a,
	    0x028000, "iwlwifi", "msix 5: 120 121 122 123 124", -1, res_iwl);
	pci(root, "0000:00:15.0", 0x8086, 0x7e78, 0x17aa, 0x2312, 0x20,
	    0x0c8000, "i2c_designware", "intx 27", -1, NULL);
	pci(root, "0000:00:16.0", 0x8086, 0x7e70, 0x17aa, 0x2312, 0x20,
	    0x078000, NULL, "intx 16", -1, NULL);
	pci(root, "0000:00:1f.0", 0x8086, 0x7e02, 0x17aa, 0x2312, 0x20,
	    0x060100, NULL, "none", -1, NULL);
	pci(root, "0000:00:1f.3", 0x8086, 0x7e28, 0x17aa, 0x2312, 0x20,
	    0x040100, "sof", "msi 1: 141", -1, NULL);
	pci(root, "0000:00:1f.4", 0x8086, 0x7e22, 0x17aa, 0x2312, 0x20,
	    0x0c0500, NULL, "intx 18", -1, res_smbus);
	pci(root, "0000:00:1f.6", 0x8086, 0x550a, 0x17aa, 0x2312, 0x20,
	    0x020000, "e1000e", "msi 1: 125", -1, res_e1000e);
	pci(root, "0000:02:00.0", 0x144d, 0xa80a, 0x144d, 0xa801, 0x00,
	    0x010802, "nvme", "msix 9: 60 61 62 63 64 65 66 67 68", -1, NULL);

	/* USB */
	usb(root, "1-10", 0x8087, 0x0033, 0x0000, 0xe0, 0x01, 0x01, "12",
	    "0000:00:14.0", NULL, NULL, NULL,
	    "0 e0 01 01 -\n1 e0 01 01 -\n");
	usb(root, "1-6", 0x04f2, 0xb7ba, 0x0021, 0xef, 0x02, 0x01, "480",
	    "0000:00:14.0", "Chicony Electronics Co.,Ltd.", "Integrated Camera",
	    "0001", "0 0e 01 00 -\n1 0e 02 00 -\n");
	usb(root, "1-3", 0x046d, 0xc52b, 0x1211, 0x00, 0x00, 0x00, "12",
	    "0000:00:14.0", "Logitech", "USB Receiver", NULL,
	    "0 03 01 01 usbhid\n1 03 01 02 usbhid\n2 03 00 00 usbhid\n");
	usb(root, "1-9", 0x06cb, 0x00fc, 0x0000, 0xff, 0x10, 0xff, "12",
	    "0000:00:14.0", NULL, NULL, "a1b2c3", "0 ff 00 00 -\n");
	usb(root, "2-1", 0x0781, 0x5581, 0x0100, 0x00, 0x00, 0x00, "5000",
	    "0000:00:0d.0", " SanDisk", "Ultra", "4C530001", "0 08 06 50 usb-storage\n");

	/* ACPI */
	acpi(root, "PNP0A08:00", "PNP0A08", "PNP0A03", "\\_SB_.PCI0", 0x0f,
	     "pci_root", NULL);
	acpi(root, "PNP0C0A:00", "PNP0C0A", NULL, "\\_SB_.PCI0.LPCB.EC0_.BAT0",
	     0x1f, NULL, NULL);
	acpi(root, "ACPI0003:00", "ACPI0003", NULL, "\\_SB_.PCI0.LPCB.EC0_.AC__",
	     0x0f, NULL, NULL);
	acpi(root, "PNP0C09:00", "PNP0C09", NULL, "\\_SB_.PCI0.LPCB.EC0_", 0x0f,
	     "ec", NULL);
	acpi(root, "PNP0C0D:00", "PNP0C0D", NULL, "\\_SB_.LID_", 0x0f, NULL,
	     NULL);
	acpi(root, "PNP0303:00", "PNP0303", "PNP030B",
	     "\\_SB_.PCI0.LPCB.KBD_", 0x0f, "i8042", NULL);
	acpi(root, "ELAN0670:00", "ELAN0670", "PNP0C50",
	     "\\_SB_.PCI0.I2C0.TPD0", 0x0f, "i2c_hid", NULL);
	acpi(root, "PNP0C02:00", "PNP0C02", NULL, "\\_SB_.PCI0.LDRC", 0x0f,
	     NULL, NULL);
	acpi(root, "PNP0B00:00", "PNP0B00", NULL, "\\_SB_.PCI0.LPCB.RTC_", 0x0f,
	     "rtc_cmos", NULL);
	acpi(root, "MSFT0101:00", "MSFT0101", NULL, "\\_SB_.TPM_", 0x0f, NULL,
	     NULL);
	acpi(root, "PNP0C0B:00", "PNP0C0B", NULL, "\\_TZ_.FAN0", 0x00, NULL,
	     NULL);
	acpi(root, "INT33C3:00", "INT33C3", NULL, "\\_SB_.PCI0.I2C0", 0x0f,
	     NULL, "0000:00:15.0");
	for (int i = 0; i < 4; i++) {
		char name[32], path[32];

		g_snprintf(name, sizeof(name), "ACPI0007:%02x", i);
		g_snprintf(path, sizeof(path), "\\_SB_.PR%02d", i);
		acpi(root, name, "ACPI0007", NULL, path, 0x0f, NULL, NULL);
	}

	cpuinfo(root, 4, "Intel(R) Core(TM) Ultra 7 155H");

	/* kernel/dev/input/input.c input_format_device() */
	fx_file(root, "/proc/bus/input/devices",
		"I: Bus=0011 Vendor=0001 Product=0001 Version=0100\n"
		"N: Name=\"LikeOS Keyboard\"\n"
		"P: Phys=isa0060/serio0/input0\n"
		"S: Sysfs=/devices/platform/i8042/serio0/input/input0\n"
		"U: Uniq=\n"
		"H: Handlers=event0 \n"
		"B: PROP=0\n"
		"B: EV=120013\n"
		"B: KEY=402000000 3803078f800d001 feffffdfffefffff fffffffffffffffe\n"
		"B: MSC=10\n"
		"B: LED=7\n"
		"\n"
		"I: Bus=0011 Vendor=0001 Product=0002 Version=0100\n"
		"N: Name=\"LikeOS Mouse\"\n"
		"P: Phys=isa0060/serio1/input0\n"
		"S: Sysfs=/devices/platform/i8042/serio1/input/input1\n"
		"U: Uniq=\n"
		"H: Handlers=event1 \n"
		"B: PROP=1\n"
		"B: EV=7\n"
		"B: KEY=1f0000 0 0 0 0\n"
		"B: REL=3\n"
		"\n"
		"I: Bus=0018 Vendor=04f3 Product=3150 Version=0100\n"
		"N: Name=\"ELAN0670:00 04F3:3150 Touchpad\"\n"
		"P: Phys=i2c-ELAN0670:00\n"
		"S: Sysfs=/devices/pci0000:00/0000:00:15.0/i2c_designware.0/"
		"i2c-0/i2c-ELAN0670:00/0018:04F3:3150.0001/input/input4\n"
		"U: Uniq=\n"
		"H: Handlers=event4 \n"
		"B: PROP=5\n"
		"B: EV=1b\n"
		"B: KEY=e520 10000 0 0 0 0\n"
		"B: ABS=2e0800000000003\n"
		"B: MSC=20\n"
		"\n");

	/* Drives */
	disk(root, "nvme0n1", 1953525168ULL, 0, 0, NULL,
	     "Samsung SSD 980 PRO 1TB", "5B2QGXA7", "S5GXNF0R123456", 3);
	disk(root, "sdb", 60088320ULL, 1, 1, "SanDisk", "Ultra", "1.00",
	     "4C530001", 1);
	fx_link(root, "/dev/disk/by-path/pci-0000:02:00.0-nvme-1",
		"../../nvme0n1");
	fx_link(root, "/dev/disk/by-path/pci-0000:02:00.0-nvme-1-part1",
		"../../nvme0n1p1");
	fx_link(root,
		"/dev/disk/by-path/pci-0000:00:0d.0-usb-0:1:1.0-scsi-0:0:0:0",
		"../../sdb");
	fx_file(root, "/sys/class/nvme/nvme0/model",
		"Samsung SSD 980 PRO 1TB\n");
	fx_file(root, "/sys/class/nvme/nvme0/serial", "S5GXNF0R123456\n");
	fx_file(root, "/sys/class/nvme/nvme0/firmware_rev", "5B2QGXA7\n");
	fx_file(root, "/sys/class/nvme/nvme0/state", "live\n");
	fx_file(root, "/sys/class/nvme/nvme0/transport", "pcie\n");
	fx_link(root, "/sys/class/nvme/nvme0/device",
		"/sys/bus/pci/devices/0000:02:00.0");

	/* Network */
	netif(root, "lo", 772, "00:00:00:00:00:00", "unknown", NULL, FALSE);
	netif(root, "enp0s31f6", 1, "8c:8c:aa:01:02:03", "down",
	      "0000:00:1f.6", FALSE);
	netif(root, "wlan0", 1, "a0:b3:39:04:05:06", "up", "0000:00:14.3",
	      TRUE);

	/* Sound */
	sound_node(root, "audio0", "0000:00:1f.3", 4);
	sound_node(root, "dsp", "0000:00:1f.3", 3);
	sound_node(root, "mixer", "0000:00:1f.3", 0);

	/* DMI */
	fx_file(root, "/sys/class/dmi/id/sys_vendor", "LENOVO\n");
	fx_file(root, "/sys/class/dmi/id/product_name", "21KV0027GE\n");
	fx_file(root, "/sys/class/dmi/id/product_version",
		"ThinkPad X1 Carbon Gen 12\n");
	fx_file(root, "/sys/class/dmi/id/product_family",
		"ThinkPad X1 Carbon Gen 12\n");
	fx_file(root, "/sys/class/dmi/id/board_vendor", "LENOVO\n");
	fx_file(root, "/sys/class/dmi/id/board_name", "21KV0027GE\n");
	fx_file(root, "/sys/class/dmi/id/chassis_type", "10\n");
	fx_file(root, "/sys/class/dmi/id/bios_vendor", "LENOVO\n");
	fx_file(root, "/sys/class/dmi/id/bios_version", "N3YET59W (1.34 )\n");
	fx_file(root, "/sys/class/dmi/id/bios_date", "05/23/2024\n");
	fx_dir(root, "/sys/firmware/efi");

	fx_hwdata(root);
}

void fx_sound_handover(const char *root, gboolean stale)
{
	pci(root, "0000:00:1f.3", 0x8086, 0x7728, 0x1028, 0x0cc7, 0, 0x040100,
	    "sof", "msi 130", -1, NULL);
	if (stale) {
		sound_node(root, "audio0", "0000:00:1f.3", 4);
		sound_node(root, "mixer", "0000:00:1f.3", 0);
	}
	sound_node(root, "audio1", "0000:00:1f.3", 20);
	sound_node(root, "mixer1", "0000:00:1f.3", 16);
}

void fx_vm(const char *root)
{
	pci(root, "0000:00:00.0", 0x8086, 0x29c0, 0x1af4, 0x1100, 0x00,
	    0x060000, NULL, NULL, -1, NULL);
	pci(root, "0000:00:01.0", 0x15ad, 0x0405, 0x15ad, 0x0405, 0x00,
	    0x030000, "vmsvga2", "intx 11", -1, NULL);
	pci(root, "0000:00:02.0", 0x8086, 0x10d3, 0x8086, 0x0000, 0x00,
	    0x020000, "e1000e", "msi 1: 50", -1, NULL);
	pci(root, "0000:00:03.0", 0x1274, 0x1371, 0x1274, 0x1371, 0x02,
	    0x040100, "es1371", "intx 10", -1, NULL);
	pci(root, "0000:00:1d.0", 0x1b36, 0x000d, 0x1af4, 0x1100, 0x01,
	    0x0c0330, "xhci", "msix", -1, NULL);
	pci(root, "0000:00:1f.2", 0x8086, 0x2922, 0x1af4, 0x1100, 0x02,
	    0x010601, "ahci", "intx", -1, NULL);
	pci(root, "0000:00:1f.3", 0x8086, 0x2930, 0x1af4, 0x1100, 0x02,
	    0x0c0500, NULL, "intx 16", -1, NULL);

	usb(root, "1-1", 0x0627, 0x0001, 0x0000, 0x00, 0x00, 0x00, "12",
	    "0000:00:1d.0", "QEMU", "QEMU USB Tablet", "28754-0000:00:1d.0-1",
	    "0 03 00 00 usbhid\n");
	usb(root, "1-2", 0x0409, 0x55aa, 0x0101, 0x09, 0x00, 0x00, "480",
	    "0000:00:1d.0", NULL, NULL, NULL, "0 09 00 00 -\n");

	acpi(root, "PNP0A08:00", "PNP0A08", "PNP0A03", "\\_SB_.PCI0", 0x0f,
	     NULL, NULL);
	acpi(root, "PNP0303:00", "PNP0303", NULL, "\\_SB_.PCI0.SF8_.KBD_",
	     0x0f, "i8042", NULL);
	acpi(root, "PNP0F13:00", "PNP0F13", NULL, "\\_SB_.PCI0.SF8_.MOU_",
	     0x0f, "i8042", NULL);
	acpi(root, "PNP0501:00", "PNP0501", NULL, "\\_SB_.PCI0.SF8_.COM1",
	     0x0f, "serial", NULL);
	acpi(root, "PNP0400:00", "PNP0400", NULL, "\\_SB_.PCI0.SF8_.LPT_",
	     0x0d, NULL, NULL);
	acpi(root, "QEMU0002:00", "QEMU0002", NULL, "\\_SB_.FWCF", 0x0b, NULL,
	     NULL);
	acpi(root, "VMW0003:00", "VMW0003", "PNP0F13", "\\_SB_.PCI0.SF8_.MOUS",
	     0x0f, "vmmouse", NULL);

	cpuinfo(root, 2, NULL);

	disk(root, "sda", 41943040ULL, 0, 1, "ATA", "VMware Virtual SATA",
	     "0001", "", 2);
	disk(root, "sr0", 0, 1, 1, "NECVMWar", "VMware SATA CD01", "1.00", "",
	     0);
	fx_link(root, "/dev/disk/by-path/pci-0000:00:1f.2-ata-1.0",
		"../../sda");
	fx_link(root, "/dev/disk/by-path/pci-0000:00:1f.2-ata-2.0",
		"../../sr0");

	netif(root, "lo", 772, "00:00:00:00:00:00", "unknown", NULL, FALSE);
	netif(root, "eth0", 1, "00:0c:29:aa:bb:cc", "up", "0000:00:02.0",
	      FALSE);

	sound_node(root, "audio0", "0000:00:03.0", 4);
	sound_node(root, "mixer", "0000:00:03.0", 0);

	fx_hwdata(root);
}

void fx_hwdata(const char *root)
{
	fx_file(root, "/usr/share/hwdata/pci.ids",
		"#\n#\tList of PCI ID's (test excerpt)\n#\n"
		"1274  Ensoniq\n"
		"\t1371  ES1371/ES1373 / Creative Labs CT2518\n"
		"144d  Samsung Electronics Co Ltd\n"
		"\ta80a  NVMe SSD Controller PM9A1/PM9A3/980PRO\n"
		"\t\t144d a801  SSD 980 PRO\n"
		"15ad  VMware\n"
		"\t0405  SVGA II Adapter\n"
		"1b36  Red Hat, Inc.\n"
		"\t000d  QEMU XHCI Host Controller\n"
		"8086  Intel Corporation\n"
		"\t10d3  82574L Gigabit Network Connection\n"
		"\t2922  82801IR/IO/IH (ICH9R/DO/DH) 6 port SATA Controller [AHCI mode]\n"
		"\t2930  82801I (ICH9 Family) SMBus Controller\n"
		"\t29c0  82G33/G31/P35/P31 Express DRAM Controller\n"
		"\t550a  Ethernet Connection (18) I219-LM\n"
		"\t7d01  Meteor Lake-H 6p+8e cores Host Bridge/DRAM Controller\n"
		"\t7d55  Meteor Lake-P [Intel Arc Graphics]\n"
		"\t7e7d  Meteor Lake-P USB 3.2 Gen 2x1 xHCI Host Controller\n"
		"\t7e28  Meteor Lake-P HD Audio Controller\n"
		"C 00  Unclassified device\n"
		"C 01  Mass storage controller\n"
		"\t06  SATA controller\n"
		"\t\t01  AHCI 1.0\n"
		"\t08  Non-Volatile memory controller\n"
		"\t\t02  NVM Express\n"
		"C 02  Network controller\n"
		"\t00  Ethernet controller\n"
		"\t80  Network controller\n"
		"C 03  Display controller\n"
		"\t00  VGA compatible controller\n"
		"C 04  Multimedia controller\n"
		"\t01  Multimedia audio controller\n"
		"C 06  Bridge\n"
		"\t00  Host bridge\n"
		"\t01  ISA bridge\n"
		"\t04  PCI bridge\n"
		"C 0c  Serial bus controller\n"
		"\t03  USB controller\n"
		"\t\t30  XHCI\n"
		"\t05  SMBus\n"
		"\t80  Serial bus controller\n");
	fx_file(root, "/usr/share/hwdata/usb.ids",
		"#\n#\tList of USB ID's (test excerpt)\n#\n"
		"0409  NEC Corp.\n"
		"\t55aa  Hub\n"
		"046d  Logitech, Inc.\n"
		"\tc52b  Unifying Receiver\n"
		"\t\t00  some interface line\n"
		"04f2  Chicony Electronics Co., Ltd\n"
		"0627  Adomax Technology Co., Ltd\n"
		"\t0001  QEMU Tablet\n"
		"06cb  Synaptics, Inc.\n"
		"\t00fc  Prometheus Fingerprint Reader\n"
		"0781  SanDisk Corp.\n"
		"\t5581  Ultra\n"
		"8087  Intel Corp.\n"
		"\t0033  AX211 Bluetooth\n"
		"C 03  Human Interface Device\n"
		"\t01  Boot Interface Subclass\n"
		"\t\t01  Keyboard\n"
		"\t\t02  Mouse\n"
		"C 0e  Video\n"
		"\t01  Video Control\n"
		"\t02  Video Streaming\n"
		"C e0  Wireless\n"
		"\t01  Radio Frequency\n"
		"\t\t01  Bluetooth\n"
		"AT 0001  Audio Terminal (section to skip)\n"
		"HID 00  None\n"
		"R 00  None\n"
		"L 0001  Arabic\n");
	fx_file(root, "/usr/share/hwdata/pnp.ids",
		"BOE\tBOE\n"
		"LEN\tLenovo Group Limited\n"
		"SDC\tSamsung Display Corp\n");
}

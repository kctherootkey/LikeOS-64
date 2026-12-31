// LikeOS -- Device Viewer tests: the scan of the fixture trees.
//
// Copyright (C) 2026 The LikeOS Project

#include <string.h>

#include "../src/dv-model.h"
#include "fixture.h"

static DvScan *scan(const char *root, gboolean with_audio);

static DvDevice *need(DvScan *s, const char *id)
{
	DvDevice *d = dv_scan_find(s, id);

	if (!d)
		g_error("no device %s", id);
	return d;
}

static gboolean fake_audio(const char *devnode, DvAudioCard *card,
			   gpointer data)
{
	int *calls = data;

	(*calls)++;
	g_assert_cmpstr(devnode, ==, "/dev/mixer");
	memset(card, 0, sizeof(*card));
	g_strlcpy(card->card_name, "HDA Intel PCH", sizeof(card->card_name));
	g_strlcpy(card->driver, "sof", sizeof(card->driver));
	g_strlcpy(card->codec, "Realtek ALC3306", sizeof(card->codec));
	card->n_out = 2;
	g_strlcpy(card->out[0].name, "Speaker", sizeof(card->out[0].name));
	card->out[0].type = 1;
	card->out[0].built_in = TRUE;
	card->out[0].active = TRUE;
	g_strlcpy(card->out[1].name, "HDMI 1", sizeof(card->out[1].name));
	card->out[1].type = 4;
	card->out[1].jack_detect = TRUE;
	g_strlcpy(card->out[1].monitor, "DELL U2720Q",
		  sizeof(card->out[1].monitor));
	card->n_in = 1;
	g_strlcpy(card->in[0].name, "Microphone", sizeof(card->in[0].name));
	card->in[0].type = 1;
	return TRUE;
}

static int audio_calls;

static DvScan *scan(const char *root, gboolean with_audio)
{
	static const DvMonitor mon[] = {
		{ .manufacturer = "LEN", .model = "", .connector = "eDP-1",
		  .product = 0x40a9, .year = 2023, .width = 2880,
		  .height = 1800, .width_mm = 302, .height_mm = 189,
		  .refresh_mhz = 120000, .primary = TRUE },
		{ .manufacturer = "DEL", .model = "DELL U2720Q",
		  .connector = "DP-2", .serial = "ABC123", .width = 3840,
		  .height = 2160, .width_mm = 597, .height_mm = 336,
		  .refresh_mhz = 60000 },
	};
	DvScanInput in = { 0 };

	in.sysroot = root;
	in.monitors = mon;
	in.n_monitors = 2;
	in.host_name = "testbox";
	if (with_audio) {
		in.audio = fake_audio;
		in.audio_data = &audio_calls;
	}
	return dv_scan_run(&in);
}

static void test_notebook(void)
{
	char *root = fx_new_root();
	DvScan *s;
	DvDevice *d;
	char *st, *dump;

	fx_notebook(root);
	audio_calls = 0;
	s = scan(root, TRUE);
	g_assert_cmpint(audio_calls, ==, 1);

	/* Wi-Fi, bound: name from the database's vendor, class words for
	 * the device the excerpt does not know. */
	d = need(s, "pci:0000:00:14.3");
	g_assert_cmpint(d->category, ==, DV_CAT_NETWORK);
	g_assert_cmpint(d->status, ==, DV_ST_WORKING);
	g_assert_cmpstr(d->driver, ==, "iwlwifi");
	g_assert_cmpstr(d->vendor, ==, "Intel Corporation");
	g_assert_cmpstr(d->name, ==, "Network controller (8086:7740)");
	g_assert_cmpstr(d->location, ==, "PCI bus 0, device 20, function 3");
	g_assert_cmpstr(dv_device_prop(d, "Network interface"), ==,
			"wlan0 (Wi-Fi)");
	g_assert_cmpstr(dv_device_prop(d, "Hardware address"), ==,
			"a0:b3:39:04:05:06");
	g_assert_true(d->resources_known);
	g_assert_cmpuint(d->resources->len, ==, 2);
	g_assert_cmpstr(((DvResource *)g_ptr_array_index(d->resources, 0))->text,
			==, "0x6045214000 \xe2\x80\x93 0x6045217FFF");
	g_assert_cmpstr(((DvResource *)g_ptr_array_index(d->resources, 1))->text,
			==, "MSI-X, 5 vectors: 120, 121, 122, 123, 124");
	st = dv_status_sentence(d);
	g_assert_cmpstr(st, ==, "Working \xe2\x80\x94 driven by iwlwifi");
	g_free(st);

	/* Ethernet, bound, its window with the measured size. */
	d = need(s, "pci:0000:00:1f.6");
	g_assert_cmpint(d->status, ==, DV_ST_WORKING);
	g_assert_cmpstr(d->driver, ==, "e1000e");
	g_assert_cmpstr(d->name, ==, "Ethernet Connection (18) I219-LM");
	g_assert_cmpstr(dv_device_prop(d, "Network interface"), ==,
			"enp0s31f6");
	g_assert_cmpstr(((DvResource *)g_ptr_array_index(d->resources, 0))->text,
			==, "0xA5100000 \xe2\x80\x93 0xA511FFFF");

	/* SMBus: no driver; I/O window and the interrupt line. */
	d = need(s, "pci:0000:00:1f.4");
	g_assert_cmpint(d->status, ==, DV_ST_NO_DRIVER);
	g_assert_cmpint(d->category, ==, DV_CAT_SYSTEM);
	st = dv_status_sentence(d);
	g_assert_cmpstr(st, ==,
			"No driver: LikeOS does not support this device yet");
	g_free(st);
	g_assert_cmpstr(((DvResource *)g_ptr_array_index(d->resources, 1))->text,
			==, "0xEFA0 \xe2\x80\x93 0xEFBF");
	g_assert_cmpstr(((DvResource *)g_ptr_array_index(d->resources, 2))->text,
			==, "Line 18");

	/* Bridges the PCI core runs itself; never measured, so only where
	 * a window starts is known. */
	g_assert_cmpint(need(s, "pci:0000:00:00.0")->status, ==, DV_ST_SYSTEM);
	g_assert_cmpstr(((DvResource *)g_ptr_array_index(
				 need(s, "pci:0000:00:00.0")->resources, 0))->text,
			==, "From 0x80000000");
	g_assert_cmpint(need(s, "pci:0000:00:06.0")->status, ==, DV_ST_SYSTEM);
	g_assert_cmpint(need(s, "pci:0000:00:1f.0")->status, ==, DV_ST_SYSTEM);
	/* The NPU, the MEI: no driver. */
	g_assert_cmpint(need(s, "pci:0000:00:0b.0")->status, ==,
			DV_ST_NO_DRIVER);
	g_assert_cmpint(need(s, "pci:0000:00:16.0")->status, ==,
			DV_ST_NO_DRIVER);

	/* The tree: the NVMe behind its root port, the root port on the
	 * firmware's PCI root. */
	d = need(s, "pci:0000:02:00.0");
	g_assert_cmpstr(d->parent, ==, "pci:0000:00:06.0");
	g_assert_cmpstr(d->name, ==, "NVMe SSD Controller PM9A1/PM9A3/980PRO");
	g_assert_cmpstr(dv_device_prop(d, "Subsystem"), ==, "SSD 980 PRO");
	g_assert_cmpstr(dv_device_prop(d, "NVMe controller"), ==, "nvme0");
	g_assert_cmpstr(dv_device_prop(d, "Firmware revision"), ==, "5B2QGXA7");
	g_assert_cmpint(d->category, ==, DV_CAT_STORAGE);
	g_assert_cmpstr(need(s, "pci:0000:00:06.0")->parent, ==,
			"acpi:PNP0A08:00");

	/* The firmware companion of the I2C controller is not a device of
	 * its own. */
	g_assert_null(dv_scan_find(s, "acpi:INT33C3:00"));
	g_assert_cmpstr(dv_device_prop(need(s, "pci:0000:00:15.0"),
				       "Firmware path"),
			==, "\\_SB_.PCI0.I2C0");

	/* USB Bluetooth radio, no driver. */
	d = need(s, "usb:1-10");
	g_assert_cmpint(d->category, ==, DV_CAT_BLUETOOTH);
	g_assert_cmpint(d->status, ==, DV_ST_NO_DRIVER);
	g_assert_cmpstr(d->name, ==, "AX211 Bluetooth");
	g_assert_cmpstr(d->vendor, ==, "Intel Corp.");
	g_assert_cmpstr(d->parent, ==, "pci:0000:00:14.0");
	g_assert_cmpstr(d->location, ==, "USB bus 1, port 10");

	/* USB camera (class 0e), no driver; the device's own strings. */
	d = need(s, "usb:1-6");
	g_assert_cmpint(d->category, ==, DV_CAT_CAMERAS);
	g_assert_cmpint(d->status, ==, DV_ST_NO_DRIVER);
	g_assert_cmpstr(d->name, ==, "Integrated Camera");
	g_assert_cmpstr(d->vendor, ==, "Chicony Electronics Co.,Ltd.");
	g_assert_cmpstr(dv_device_prop(d, "Speed"), ==,
			"480 Mbit/s (high speed)");

	/* A receiver with a keyboard, a mouse and a further HID interface:
	 * the USB device and one device per kind. */
	d = need(s, "usb:1-3");
	g_assert_cmpint(d->category, ==, DV_CAT_USB);
	g_assert_cmpint(d->status, ==, DV_ST_WORKING);
	g_assert_cmpstr(d->driver, ==, "usbhid");
	d = need(s, "usb:1-3:10");
	g_assert_cmpint(d->category, ==, DV_CAT_KEYBOARDS);
	g_assert_cmpstr(d->parent, ==, "usb:1-3");
	g_assert_cmpstr(d->name, ==, "USB Receiver (keyboard)");
	g_assert_cmpint(d->status, ==, DV_ST_WORKING);
	g_assert_cmpint(need(s, "usb:1-3:11")->category, ==, DV_CAT_POINTING);
	g_assert_cmpint(need(s, "usb:1-3:9")->category, ==, DV_CAT_INPUT);

	/* The fingerprint reader: vendor class only, no driver. */
	d = need(s, "usb:1-9");
	g_assert_cmpint(d->category, ==, DV_CAT_OTHER);
	g_assert_cmpint(d->status, ==, DV_ST_NO_DRIVER);
	g_assert_cmpstr(d->name, ==, "Prometheus Fingerprint Reader");

	/* The stick: storage, under its controller, its drive under it. */
	d = need(s, "usb:2-1");
	g_assert_cmpint(d->category, ==, DV_CAT_STORAGE);
	g_assert_cmpstr(d->vendor, ==, "SanDisk");
	g_assert_cmpstr(d->parent, ==, "pci:0000:00:0d.0");
	d = need(s, "disk:sdb");
	g_assert_cmpstr(d->parent, ==, "usb:2-1");
	g_assert_cmpstr(d->type, ==, "USB drive");
	g_assert_cmpstr(d->name, ==, "SanDisk Ultra");

	/* NVMe namespace: on its controller, partitions listed. */
	d = need(s, "disk:nvme0n1");
	g_assert_cmpint(d->category, ==, DV_CAT_DRIVES);
	g_assert_cmpstr(d->parent, ==, "pci:0000:02:00.0");
	g_assert_cmpstr(d->driver, ==, "nvme");
	g_assert_cmpstr(dv_device_prop(d, "Partitions"), ==,
			"nvme0n1p1, nvme0n1p2, nvme0n1p3");
	g_assert_nonnull(strstr(dv_device_prop(d, "Capacity"),
				"1000204886016 bytes"));
	g_assert_null(dv_scan_find(s, "disk:nvme0n1p1"));

	/* ACPI battery, no driver; the AC adapter likewise. */
	d = need(s, "acpi:PNP0C0A:00");
	g_assert_cmpint(d->category, ==, DV_CAT_BATTERIES);
	g_assert_cmpint(d->status, ==, DV_ST_NO_DRIVER);
	g_assert_cmpstr(d->name, ==, "Battery");
	g_assert_cmpstr(d->parent, ==, "acpi:PNP0C09:00");
	g_assert_null(d->vendor);
	g_assert_cmpint(need(s, "acpi:ACPI0003:00")->status, ==,
			DV_ST_NO_DRIVER);
	g_assert_cmpint(need(s, "acpi:PNP0C09:00")->status, ==, DV_ST_WORKING);
	g_assert_cmpint(need(s, "acpi:PNP0C02:00")->status, ==, DV_ST_SYSTEM);
	g_assert_cmpint(need(s, "acpi:MSFT0101:00")->category, ==,
			DV_CAT_SECURITY);

	/* A fan the firmware has switched off: hidden. */
	d = need(s, "acpi:PNP0C0B:00");
	g_assert_cmpint(d->status, ==, DV_ST_OFF);
	g_assert_cmpint(s->n_hidden, ==, 1);

	/* The I2C touchpad, bound, and its input device on it. */
	d = need(s, "acpi:ELAN0670:00");
	g_assert_cmpint(d->category, ==, DV_CAT_INPUT);
	g_assert_cmpint(d->status, ==, DV_ST_WORKING);
	g_assert_cmpstr(d->driver, ==, "i2c_hid");
	g_assert_cmpstr(d->vendor, ==, "ELAN Microelectronics");
	d = need(s, "input:4");
	g_assert_cmpint(d->category, ==, DV_CAT_POINTING);
	g_assert_cmpstr(d->parent, ==, "acpi:ELAN0670:00");
	g_assert_cmpint(d->status, ==, DV_ST_WORKING);
	g_assert_cmpstr(d->driver, ==, "i2c_hid");
	g_assert_cmpstr(d->type, ==, "Touchpad on I2C");
	g_assert_cmpstr(dv_device_prop(d, "Event device"), ==,
			"/dev/input/event4");

	/* The PS/2 keyboard, and the joined input devices of the system. */
	g_assert_cmpint(need(s, "acpi:PNP0303:00")->category, ==,
			DV_CAT_KEYBOARDS);
	g_assert_cmpint(need(s, "acpi:PNP0303:00")->status, ==, DV_ST_WORKING);
	d = need(s, "input:0");
	g_assert_cmpint(d->category, ==, DV_CAT_SOFTWARE);
	g_assert_cmpstr(d->name, ==, "Combined keyboard input");
	g_assert_cmpstr(need(s, "input:1")->name, ==, "Combined mouse input");

	/* Processors, with their firmware paths. */
	d = need(s, "cpu:3");
	g_assert_cmpstr(d->name, ==, "Intel(R) Core(TM) Ultra 7 155H");
	g_assert_cmpint(d->status, ==, DV_ST_SYSTEM);
	g_assert_cmpstr(dv_device_prop(d, "Firmware path"), ==, "\\_SB_.PR03");
	g_assert_cmpstr(dv_device_prop(d, "Maximum clock"), ==, "4.80 GHz");
	g_assert_cmpstr(dv_device_prop(d, "Current clock"), ==, "3.00 GHz");
	g_assert_null(dv_scan_find(s, "acpi:ACPI0007:00"));

	/* Sound card and its connections. */
	d = need(s, "pci:0000:00:1f.3");
	g_assert_cmpstr(dv_device_prop(d, "Codec"), ==, "Realtek ALC3306");
	g_assert_cmpstr(dv_device_prop(d, "Sound device files"), ==,
			"/dev/audio0");
	d = need(s, "audio:0000:00:1f.3:out:1");
	g_assert_cmpint(d->category, ==, DV_CAT_AUDIO_IO);
	g_assert_cmpstr(d->name, ==, "HDMI 1 (HDA Intel PCH)");
	g_assert_cmpstr(dv_device_prop(d, "Screen"), ==, "DELL U2720Q");
	g_assert_cmpstr(dv_device_prop(d, "Connection"), ==,
			"Nothing plugged in");
	g_assert_cmpstr(d->parent, ==, "pci:0000:00:1f.3");
	g_assert_nonnull(dv_scan_find(s, "audio:0000:00:1f.3:in:0"));

	/* The computer: the product version is its name here. */
	d = need(s, "dmi:system");
	g_assert_cmpstr(d->name, ==, "LENOVO ThinkPad X1 Carbon Gen 12");
	g_assert_cmpstr(d->type, ==, "Notebook computer");
	d = need(s, "dmi:firmware");
	g_assert_cmpstr(d->name, ==, "System firmware (UEFI)");
	g_assert_cmpstr(dv_device_prop(d, "Version"), ==, "N3YET59W (1.34 )");

	/* Screens, by their maker's code; on the one bound graphics
	 * adapter. */
	d = need(s, "monitor:0");
	g_assert_cmpstr(d->vendor, ==, "Lenovo Group Limited");
	g_assert_cmpstr(d->name, ==, "Screen 1");
	g_assert_cmpstr(d->type, ==, "Built-in screen");
	g_assert_cmpstr(d->parent, ==, "pci:0000:00:02.0");
	g_assert_cmpstr(dv_device_prop(d, "Hardware IDs"), ==, "LEN40A9");
	g_assert_cmpstr(dv_device_prop(d, "Year made"), ==, "2023");
	g_assert_nonnull(strstr(dv_device_prop(d, "Size"), "14.0 inches"));
	g_assert_cmpstr(need(s, "monitor:1")->name, ==, "DELL U2720Q");
	g_assert_cmpstr(dv_device_prop(need(s, "monitor:1"), "Serial number"),
			==, "ABC123");

	/* Network interfaces without an adapter. */
	d = need(s, "net:lo");
	g_assert_cmpint(d->category, ==, DV_CAT_SOFTWARE);
	g_assert_null(dv_scan_find(s, "net:wlan0"));

	/* The counts: what has no driver, shown and hidden. */
	{
		int nd = 0;

		for (guint i = 0; i < s->devices->len; i++) {
			DvDevice *x = g_ptr_array_index(s->devices, i);

			nd += x->status == DV_ST_NO_DRIVER;
		}
		g_assert_cmpint(nd, ==, s->n_no_driver);
		g_assert_cmpint(s->n_shown + s->n_hidden, ==,
				(int)s->devices->len);
	}
	/* Sorted by category heading, then name. */
	for (guint i = 1; i < s->devices->len; i++) {
		DvDevice *a = g_ptr_array_index(s->devices, i - 1);
		DvDevice *b = g_ptr_array_index(s->devices, i);

		g_assert_cmpint(g_utf8_collate(dv_category_name(a->category),
					       dv_category_name(b->category)),
				<=, 0);
	}
	/* Every parent exists. */
	for (guint i = 0; i < s->devices->len; i++) {
		DvDevice *x = g_ptr_array_index(s->devices, i);

		if (x->parent)
			g_assert_nonnull(dv_scan_find(s, x->parent));
		g_assert_nonnull(x->name);
	}

	dump = dv_scan_dump(s, TRUE);
	g_assert_nonnull(strstr(dump, "! AX211 Bluetooth"));
	g_free(dump);
	dv_scan_unref(s);
	fx_remove(root);
}

static void test_vm(void)
{
	char *root = fx_new_root();
	DvScan *s;
	DvDevice *d;

	fx_vm(root);
	s = scan(root, FALSE);

	/* No DMI: the computer still is there. */
	d = need(s, "dmi:system");
	g_assert_cmpstr(d->name, ==, "Computer");
	g_assert_null(dv_scan_find(s, "dmi:firmware"));

	/* No model name, no question to the processor: a plain name. */
	g_assert_cmpstr(need(s, "cpu:1")->name, ==, "x86-64 processor");
	g_assert_cmpstr(need(s, "cpu:1")->vendor, ==, "Intel Corporation");
	g_assert_null(dv_device_prop(need(s, "cpu:1"), "Maximum clock"));

	/* SATA disk and optical drive on the AHCI controller. */
	d = need(s, "disk:sda");
	g_assert_cmpstr(d->parent, ==, "pci:0000:00:1f.2");
	g_assert_cmpstr(d->name, ==, "VMware Virtual SATA");
	g_assert_cmpstr(d->location, ==, "SATA port 1");
	g_assert_cmpstr(d->type, ==, "Hard disk");
	d = need(s, "disk:sr0");
	g_assert_cmpstr(d->type, ==, "CD/DVD drive");
	g_assert_cmpstr(dv_device_prop(d, "Capacity"), ==, "No disc");

	/* A hub: no hub driver. */
	d = need(s, "usb:1-2");
	g_assert_cmpint(d->category, ==, DV_CAT_USB);
	g_assert_cmpint(d->status, ==, DV_ST_NO_DRIVER);
	g_assert_cmpstr(d->name, ==, "Hub");
	g_assert_nonnull(d->note);

	/* The tablet: one HID interface. */
	d = need(s, "usb:1-1");
	g_assert_cmpint(d->category, ==, DV_CAT_INPUT);
	g_assert_cmpstr(d->driver, ==, "usbhid");

	/* Interrupts the kernel cannot name. */
	d = need(s, "pci:0000:00:1d.0");
	g_assert_cmpstr(((DvResource *)g_ptr_array_index(d->resources, 0))->text,
			==, "MSI-X, vectors not reported");
	d = need(s, "pci:0000:00:1f.2");
	g_assert_cmpstr(((DvResource *)g_ptr_array_index(d->resources, 0))->text,
			==, "Line (number not reported)");
	g_assert_cmpstr(d->type, ==, "AHCI 1.0");

	/* The legacy devices of the firmware. */
	g_assert_cmpint(need(s, "acpi:PNP0501:00")->status, ==, DV_ST_WORKING);
	g_assert_cmpint(need(s, "acpi:PNP0501:00")->category, ==,
			DV_CAT_PORTS);
	g_assert_cmpint(need(s, "acpi:PNP0400:00")->status, ==,
			DV_ST_NO_DRIVER);
	g_assert_cmpint(need(s, "acpi:PNP0F13:00")->category, ==,
			DV_CAT_POINTING);
	/* VMware's absolute pointer: named by its own ID, not its PS/2
	 * compatible one. */
	d = need(s, "acpi:VMW0003:00");
	g_assert_cmpint(d->category, ==, DV_CAT_POINTING);
	g_assert_cmpstr(d->driver, ==, "vmmouse");
	g_assert_cmpstr(d->name, ==, "Absolute pointer of the virtual machine");
	/* An ID no table knows: unidentified, no driver. */
	d = need(s, "acpi:QEMU0002:00");
	g_assert_cmpint(d->category, ==, DV_CAT_OTHER);
	g_assert_cmpint(d->status, ==, DV_ST_NO_DRIVER);
	g_assert_cmpstr(d->name, ==, "Firmware device QEMU0002");
	/* Without a firmware root driver the root is the system's. */
	g_assert_cmpint(need(s, "acpi:PNP0A08:00")->status, ==, DV_ST_SYSTEM);

	/* No inputs: no endpoints (the probe was not given). */
	g_assert_null(dv_scan_find(s, "audio:0000:00:03.0:out:0"));
	g_assert_cmpstr(dv_device_prop(need(s, "pci:0000:00:03.0"),
				       "Sound device files"),
			==, "/dev/audio0");

	dv_scan_unref(s);
	fx_remove(root);
}

/* Nothing there at all: an empty, valid list. */
/* A driver that found its device and could not start it, one that runs
 * its device with a part that did not start, and the screen left on the
 * firmware's frame buffer. */
static void test_failures(void)
{
	char *root = fx_new_root();
	DvScan *s;
	DvDevice *d;
	char *st, *dump;

	fx_notebook(root);
	fx_file(root, "/sys/bus/pci/devices/0000:00:02.0/driver_error",
		"i915 -19 the display could not be brought up; the screen "
		"stays on the firmware framebuffer\n");
	/* Never bound: neither the link nor the uevent line. */
	fx_unlink(root, "/sys/bus/pci/devices/0000:00:1f.6/driver");
	fx_file(root, "/sys/bus/pci/devices/0000:00:1f.6/uevent",
		"DRIVER=\nPCI_CLASS=20000\nPCI_SLOT_NAME=0000:00:1f.6\n");
	fx_file(root, "/sys/bus/pci/devices/0000:00:1f.6/driver_error",
		"e1000e -110 the controller did not come out of reset\n");
	fx_file(root, "/sys/kernel/display/backend", "firmware\n");
	fx_file(root, "/sys/kernel/display/backend_pci", "\n");
	/* The touchpad's I2C driver failed its probe. */
	fx_unlink(root, "/sys/bus/acpi/devices/ELAN0670:00/driver");
	fx_file(root, "/sys/bus/acpi/devices/ELAN0670:00/driver_error",
		"i2c_hid_acpi -121 the HID descriptor could not be read\n");
	/* The receiver's mouse interface: usbhid tried it and failed. */
	fx_file(root, "/sys/bus/usb/devices/1-3/interfaces",
		"0 03 01 01 usbhid\n1 03 01 02 -\n2 03 00 00 usbhid\n");
	fx_file(root, "/sys/bus/usb/devices/1-3/driver_error",
		"1 usbhid -71 the report descriptor could not be read\n");
	/* Something on port 4 that never got an address. */
	fx_file(root, "/sys/bus/usb/devices/1-4/state", "failed\n");
	fx_file(root, "/sys/bus/usb/devices/1-4/speed", "480\n");
	fx_file(root, "/sys/bus/usb/devices/1-4/controller", "0000:00:14.0\n");
	fx_file(root, "/sys/bus/usb/devices/1-4/driver_error",
		"- usbcore -110 the device did not answer when it was given an "
		"address\n");
	s = scan(root, FALSE);

	d = need(s, "acpi:ELAN0670:00");
	g_assert_cmpint(d->status, ==, DV_ST_FAILED);
	g_assert_cmpstr(d->driver, ==, "i2c_hid_acpi");
	g_assert_true(g_str_has_prefix(d->note, "The HID descriptor could "
						"not be read. Error -121: "));

	/* The receiver still works as a keyboard; the mouse part does
	 * not. */
	d = need(s, "usb:1-3");
	g_assert_cmpint(d->status, ==, DV_ST_PROBLEM);
	g_assert_cmpint(need(s, "usb:1-3:10")->status, ==, DV_ST_WORKING);
	d = need(s, "usb:1-3:11");
	g_assert_cmpint(d->status, ==, DV_ST_FAILED);
	g_assert_cmpstr(d->driver, ==, "usbhid");

	d = need(s, "usb:1-4");
	g_assert_cmpint(d->status, ==, DV_ST_FAILED);
	g_assert_cmpstr(d->name, ==, "USB device that could not be set up");
	g_assert_cmpstr(d->vendor, ==, "Not known");
	g_assert_cmpstr(d->parent, ==, "pci:0000:00:14.0");
	g_assert_true(g_str_has_prefix(d->note, "The device did not answer "
						"when it was given an "
						"address. Error -110: "));

	d = need(s, "pci:0000:00:02.0");
	g_assert_cmpint(d->status, ==, DV_ST_PROBLEM);
	g_assert_cmpstr(d->driver, ==, "i915");
	st = dv_status_sentence(d);
	g_assert_cmpstr(st, ==,
			"Working with a problem \xe2\x80\x94 driven by i915");
	g_free(st);
	g_assert_true(g_str_has_prefix(d->note, "The display could not be "
						"brought up; the screen stays "
						"on the firmware framebuffer. "
						"Error -19: "));

	d = need(s, "pci:0000:00:1f.6");
	g_assert_cmpint(d->status, ==, DV_ST_FAILED);
	g_assert_cmpstr(d->driver, ==, "e1000e");
	st = dv_status_sentence(d);
	g_assert_cmpstr(st, ==, "Not working \xe2\x80\x94 the driver e1000e "
				"could not start it");
	g_free(st);
	g_assert_true(g_str_has_prefix(d->note, "The controller did not come "
						"out of reset. Error -110: "));
	g_assert_cmpint(s->n_failed, ==, 6);

	d = need(s, "display:firmware");
	g_assert_cmpint(d->category, ==, DV_CAT_GRAPHICS);
	g_assert_cmpint(d->status, ==, DV_ST_WORKING);
	g_assert_cmpstr(d->parent, ==, "pci:0000:00:02.0");
	g_assert_true(g_str_has_prefix(d->note, "The graphics driver could "
						"not take the screen over"));

	/* Up long enough: the Wi-Fi adapter's driver runs but there is no
	 * interface of it. */
	dv_scan_unref(s);
	fx_unlink(root, "/sys/class/net/wlan0");
	fx_file(root, "/proc/uptime", "95.12 300.00\n");
	s = scan(root, FALSE);
	d = need(s, "pci:0000:00:14.3");
	g_assert_cmpint(d->status, ==, DV_ST_PROBLEM);
	g_assert_true(g_str_has_prefix(d->note, "The driver runs, but it has "
						"not made a Wi-Fi interface"));

	dump = dv_scan_dump(s, FALSE);
	g_assert_nonnull(strstr(dump, "7 with a driver problem\n"));
	g_free(dump);
	dv_scan_unref(s);

	/* A driver on the screen: no frame buffer device, the adapter says
	 * it shows the picture. */
	fx_file(root, "/sys/kernel/display/backend", "i915\n");
	fx_file(root, "/sys/kernel/display/backend_pci", "0000:00:02.0\n");
	s = scan(root, FALSE);
	g_assert_null(dv_scan_find(s, "display:firmware"));
	g_assert_nonnull(dv_device_prop(need(s, "pci:0000:00:02.0"),
					"Screen"));
	dv_scan_unref(s);
	fx_remove(root);
}

static void test_empty(void)
{
	char *root = fx_new_root();
	DvScan *s = scan(root, TRUE);

	g_assert_nonnull(dv_scan_find(s, "dmi:system"));
	g_assert_cmpint(s->n_no_driver, ==, 0);
	dv_scan_unref(s);
	fx_remove(root);
}

/* Broken files: truncated, binary, absurd values. */
static void test_garbage(void)
{
	char *root = fx_new_root();
	DvScan *s;

	fx_file(root, "/sys/bus/pci/devices/0000:00:01.0/vendor", "zz\n");
	fx_file(root, "/sys/bus/pci/devices/0000:00:01.0/class", "%s", "");
	fx_file(root, "/sys/bus/pci/devices/0000:00:01.0/irq", "msix 9:");
	fx_file(root, "/sys/bus/pci/devices/0000:00:01.0/resource",
		"garbage\n0x1 0x0 0x200\n");
	fx_file(root, "/sys/bus/pci/devices/not-an-address/vendor", "0x8086\n");
	fx_file(root, "/sys/bus/usb/devices/1-1/interfaces",
		"x\n0 03\n0 03 01 01 %s\n", "usbhid");
	fx_file(root, "/sys/bus/acpi/devices/X:00/status", "nonsense\n");
	fx_file(root, "/proc/bus/input/devices",
		"I: Bus=\nN: Name=\"\nB: KEY=zz zz\nB: ABS=\n\n\n");
	fx_file(root, "/proc/cpuinfo", "processor : x\n:::\n");
	fx_file(root, "/sys/block/sda/size", "-5\n");
	fx_link(root, "/dev/disk/by-path/pci-0000:00:1f.2", "../../sda");
	fx_link(root, "/dev/disk/by-path/pci-zz", "../../sda");
	s = scan(root, TRUE);
	g_assert_nonnull(dv_scan_find(s, "pci:0000:00:01.0"));
	g_assert_null(dv_scan_find(s, "pci:not-an-address"));
	g_assert_nonnull(dv_scan_find(s, "usb:1-1"));
	g_assert_nonnull(dv_scan_find(s, "acpi:X:00"));
	dv_scan_unref(s);
	fx_remove(root);
}

static gboolean second_card(const char *devnode, DvAudioCard *card,
			    gpointer data)
{
	int *calls = data;

	(*calls)++;
	if (strcmp(devnode, "/dev/mixer1"))
		return FALSE; /* no such node any more */
	memset(card, 0, sizeof(*card));
	g_strlcpy(card->card_name, "SOF ARL cs42l43", sizeof(card->card_name));
	card->n_out = 1;
	card->out[0].type = 1;
	card->n_in = 1;
	card->in[0].type = 1;
	return TRUE;
}

/* The controller's first card gave way to the audio DSP's: its inputs and
 * outputs show whether or not the first one's entries are still there. */
static void test_second_card(void)
{
	for (int stale = 0; stale < 2; stale++) {
		char *root = fx_new_root();
		DvScanInput in = { 0 };
		int calls = 0;
		DvScan *s;

		fx_sound_handover(root, stale);
		in.sysroot = root;
		in.audio = second_card;
		in.audio_data = &calls;
		s = dv_scan_run(&in);
		g_assert_cmpint(calls, ==, 1 + stale);
		g_assert_cmpstr(dv_device_prop(need(s, "pci:0000:00:1f.3"),
					       "Sound card"),
				==, "SOF ARL cs42l43");
		need(s, "audio:0000:00:1f.3:out:0");
		need(s, "audio:0000:00:1f.3:in:0");
		dv_scan_unref(s);
		fx_remove(root);
	}
}

int main(int argc, char **argv)
{
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/scan/notebook", test_notebook);
	g_test_add_func("/scan/vm", test_vm);
	g_test_add_func("/scan/failures", test_failures);
	g_test_add_func("/scan/empty", test_empty);
	g_test_add_func("/scan/garbage", test_garbage);
	g_test_add_func("/scan/second-card", test_second_card);
	return g_test_run();
}

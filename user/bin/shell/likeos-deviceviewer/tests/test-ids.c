// LikeOS -- Device Viewer tests: reading the hardware databases.
//
// Copyright (C) 2026 The LikeOS Project

#include <string.h>

#include "../src/dv-edid.h"
#include "../src/dv-ids.h"
#include "fixture.h"

static void test_excerpt(void)
{
	char *root = fx_new_root();
	char *dir;
	DvIds *ids;

	fx_hwdata(root);
	dir = g_strconcat(root, "/usr/share/hwdata", NULL);
	ids = dv_ids_load(dir);

	g_assert_cmpstr(dv_ids_pci_vendor(ids, 0x8086), ==,
			"Intel Corporation");
	g_assert_cmpstr(dv_ids_pci_device(ids, 0x8086, 0x550a), ==,
			"Ethernet Connection (18) I219-LM");
	g_assert_null(dv_ids_pci_device(ids, 0x8086, 0x7740));
	g_assert_cmpstr(dv_ids_pci_subsystem(ids, 0x144d, 0xa80a, 0x144d,
					     0xa801),
			==, "SSD 980 PRO");
	/* Most specific class name first, then the levels above. */
	g_assert_cmpstr(dv_ids_pci_class(ids, 0x0c, 0x03, 0x30), ==, "XHCI");
	g_assert_cmpstr(dv_ids_pci_class(ids, 0x0c, 0x03, 0x99), ==,
			"USB controller");
	g_assert_cmpstr(dv_ids_pci_class(ids, 0x0c, 0x77, -1), ==,
			"Serial bus controller");
	g_assert_null(dv_ids_pci_class(ids, 0x42, 0, 0));

	g_assert_cmpstr(dv_ids_usb_vendor(ids, 0x046d), ==, "Logitech, Inc.");
	g_assert_cmpstr(dv_ids_usb_product(ids, 0x046d, 0xc52b), ==,
			"Unifying Receiver");
	g_assert_cmpstr(dv_ids_usb_class(ids, 0x03, 0x01, 0x02), ==, "Mouse");
	g_assert_cmpstr(dv_ids_usb_class(ids, 0xe0, 0x01, 0x01), ==,
			"Bluetooth");
	/* The sections after the classes are not vendors. */
	g_assert_null(dv_ids_usb_vendor(ids, 0x0001));

	g_assert_cmpstr(dv_ids_pnp(ids, "len"), ==, "Lenovo Group Limited");
	g_assert_null(dv_ids_pnp(ids, "XYZ"));
	g_assert_null(dv_ids_pnp(ids, "LE"));
	g_assert_null(dv_ids_pnp(ids, NULL));

	dv_ids_free(ids);
	g_free(dir);
	fx_remove(root);
}

static void test_missing(void)
{
	DvIds *ids = dv_ids_load("/nonexistent/hwdata");

	g_assert_cmpuint(dv_ids_count(ids), ==, 0);
	g_assert_null(dv_ids_pci_vendor(ids, 0x8086));
	dv_ids_free(ids);
	dv_ids_free(NULL);
	g_assert_null(dv_ids_pci_vendor(NULL, 0x8086));
}

/* The full databases of the build machine, when it has them: they load,
 * and a few well-known IDs resolve. */
static void test_host_databases(void)
{
	const char *dir = "/usr/share/hwdata";
	DvIds *ids;

	if (!g_file_test("/usr/share/hwdata/pci.ids", G_FILE_TEST_EXISTS)) {
		g_test_skip("no hardware databases on this machine");
		return;
	}
	ids = dv_ids_load(dir);
	g_assert_cmpuint(dv_ids_count(ids), >, 10000);
	g_assert_cmpstr(dv_ids_pci_vendor(ids, 0x8086), ==,
			"Intel Corporation");
	g_assert_nonnull(dv_ids_pci_class(ids, 0x02, 0x00, -1));
	if (g_file_test("/usr/share/hwdata/usb.ids", G_FILE_TEST_EXISTS)) {
		g_assert_nonnull(dv_ids_usb_vendor(ids, 0x046d));
		g_assert_nonnull(dv_ids_usb_class(ids, 0x09, 0x00, 0x00));
	}
	dv_ids_free(ids);
}

/* A base block as a screen sends it: maker "LEN", product 0x40a9, made
 * 2023, 30 x 19 cm, a name and a serial number descriptor. */
static void make_edid(guchar *e)
{
	static const guchar header[8] = { 0, 0xff, 0xff, 0xff,
					  0xff, 0xff, 0xff, 0 };
	guint m = (12u << 10) | (5u << 5) | 14u; /* L E N */
	guchar sum = 0;

	memset(e, 0, 128);
	memcpy(e, header, 8);
	e[8] = (guchar)(m >> 8);
	e[9] = (guchar)m;
	e[10] = 0xa9;
	e[11] = 0x40;
	e[17] = 33;
	e[21] = 30;
	e[22] = 19;
	/* descriptor 1: a timing (pixel clock not 0) */
	e[54] = 0x12;
	e[55] = 0x34;
	/* descriptor 2: the name */
	e[75] = 0xfc;
	memcpy(e + 77, "LEN X1 OLED\n ", 13);
	/* descriptor 3: the serial */
	e[93] = 0xff;
	memcpy(e + 95, "V9012345    ", 12);
	e[107] = '\n';
	for (int i = 0; i < 127; i++)
		sum += e[i];
	e[127] = (guchar)(0x100 - sum);
}

static void test_edid(void)
{
	guchar e[256];
	DvEdid d;

	make_edid(e);
	g_assert_true(dv_edid_parse(e, 128, &d));
	g_assert_cmpstr(d.maker, ==, "LEN");
	g_assert_cmpuint(d.product, ==, 0x40a9);
	g_assert_cmpstr(d.name, ==, "LEN X1 OLED");
	g_assert_cmpstr(d.serial, ==, "V9012345");
	g_assert_cmpint(d.year, ==, 2023);
	g_assert_cmpint(d.width_cm, ==, 30);

	/* too short, a bad header, a bad sum */
	g_assert_false(dv_edid_parse(e, 127, &d));
	g_assert_false(dv_edid_parse(NULL, 128, &d));
	e[127]++;
	g_assert_false(dv_edid_parse(e, 128, &d));
	make_edid(e);
	e[0] = 1;
	g_assert_false(dv_edid_parse(e, 128, &d));
	/* a maker code out of the alphabet */
	make_edid(e);
	e[8] = 0;
	e[9] = 0;
	e[127] = 0;
	{
		guchar sum = 0;

		for (int i = 0; i < 127; i++)
			sum += e[i];
		e[127] = (guchar)(0x100 - sum);
	}
	g_assert_false(dv_edid_parse(e, 128, &d));
}

int main(int argc, char **argv)
{
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/ids/edid", test_edid);
	g_test_add_func("/ids/excerpt", test_excerpt);
	g_test_add_func("/ids/missing", test_missing);
	g_test_add_func("/ids/host", test_host_databases);
	return g_test_run();
}

/* The ACPI device layer's binding and driver_error setters
 * (kernel/hal/acpi_sysfs.c) for the harnesses that compile drivers but
 * not /sys: checked as strictly as the real ones format their lines --
 * a NULL handle or driver, an error line without text, a text longer than
 * the line holds or with a control character in it fails the test -- and
 * otherwise only counted.  Included by exactly one source per binary
 * (host/kshim/kshim.c, host/input/kstubs.c).
 *
 * Copyright (C) 2026 The LikeOS Project */
#ifndef HOST_KSHIM_DRVERR_STUB_H
#define HOST_KSHIM_DRVERR_STUB_H

#include <kernel/hal/acpi_dev.h>

static unsigned long g_stub_drverr_set, g_stub_drverr_clear;

static void stub_drverr_check(const void *key, const char *driver, int err,
			      const char *text, int clear_by_text)
{
	const char *why = 0;
	int n = 0;

	if (!key)
		why = "no device";
	else if (!driver || !*driver)
		why = "no driver name";
	else if (!clear_by_text && err != 0 && !text)
		why = "an error without text";
	else if (clear_by_text && !text)
		why = "a step clear without its text";
	for (; !why && text && text[n]; n++)
		if ((unsigned char)text[n] < 0x20 || (unsigned char)text[n] > 0x7e)
			why = "a control or non-ASCII character in the text";
	if (!why && n > 120)
		why = "a text longer than 120 characters";
	if (why) {
		kprintf("\nFATAL: driver_error from %s: %s (\"%s\")\n",
			driver ? driver : "?", why, text ? text : "");
		h_abort();
	}
	if (text && !clear_by_text)
		__atomic_add_fetch(&g_stub_drverr_set, 1, __ATOMIC_RELAXED);
	else
		__atomic_add_fetch(&g_stub_drverr_clear, 1, __ATOMIC_RELAXED);
}

int acpi_dev_set_driver(void *handle, const char *name)
{
	if (!handle) {
		kprintf("\nFATAL: acpi_dev_set_driver without a handle\n");
		h_abort();
	}
	(void)name;
	return 0;
}

int acpi_dev_set_driver_error(void *handle, const char *driver, int err,
			      const char *text)
{
	if (err == 0 && !text && !driver)
		driver = "(any)";
	stub_drverr_check(handle, driver, err, text, 0);
	return 0;
}

int acpi_dev_clear_driver_error_text(void *handle, const char *driver,
				     const char *text)
{
	stub_drverr_check(handle, driver, 0, text, 1);
	return 0;
}

int acpi_dev_ids_set_driver_error(const char *const *ids, const char *driver,
				  int err, const char *text)
{
	if (err == 0 && !text && !driver)
		driver = "(any)";
	stub_drverr_check(ids, driver, err, text, 0);
	return 0;
}

#endif

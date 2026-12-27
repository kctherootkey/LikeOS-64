// LikeOS -- Device Viewer tests: fixture trees of /sys, /proc and /dev.
//
// Each fixture is made afresh in a temporary directory, file by file, in
// the shapes the LikeOS kernel produces (the show functions of
// kernel/fs/sysfs.c, kernel/net/net_sysfs.c, kernel/dev/block/blk_sysfs.c,
// kernel/dev/nvme/nvme_sysfs.c, kernel/dev/input/input.c, ...) -- links
// included, absolute where the kernel's are absolute.
//
// Copyright (C) 2026 The LikeOS Project

#ifndef DV_TEST_FIXTURE_H
#define DV_TEST_FIXTURE_H

#include <glib.h>

/* A new empty directory; free with fx_remove(). */
char *fx_new_root(void);
void fx_remove(char *root);

void fx_file(const char *root, const char *path, const char *fmt, ...)
	G_GNUC_PRINTF(3, 4);
void fx_link(const char *root, const char *path, const char *target);
void fx_dir(const char *root, const char *path);
void fx_unlink(const char *root, const char *path);

/* A modern Intel notebook: Wi-Fi (iwlwifi) and Ethernet (e1000e) bound,
 * a USB Bluetooth radio and a USB camera without a driver, an ACPI battery
 * without a driver, an I2C touchpad bound, NVMe, a USB stick. */
void fx_notebook(const char *root);

/* A small virtual machine: no DMI, no names in /proc/cpuinfo. */
void fx_vm(const char *root);

/* A sound controller whose first card was replaced by a second one; `stale':
 * the first one's class entries are still there. */
void fx_sound_handover(const char *root, gboolean stale);

/* The hardware databases, cut down to what the fixtures use. */
void fx_hwdata(const char *root);

#endif

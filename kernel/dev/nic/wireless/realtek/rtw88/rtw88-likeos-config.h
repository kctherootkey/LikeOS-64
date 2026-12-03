/* SPDX-License-Identifier: GPL-2.0 OR BSD-3-Clause */
/*
 * LikeOS -- the build configuration of the Realtek rtw88 wireless driver
 * (the core, the PCIe bus and the PCIe chips RTL8822BE, RTL8822CE,
 * RTL8821CE, RTL8723DE and RTL8814AE).  Force-included into every file
 * of the driver (see the Realtek sub-block of the WIFI block in the
 * Makefile).
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef RTW88_LIKEOS_CONFIG_H
#define RTW88_LIKEOS_CONFIG_H

/* PAGE_SIZE is unsigned long (see wl/types.h). */
#define WL_CONVENTIONAL_DRIVER 1

/* The PCIe bus only.  The USB and SDIO buses of the family are not part
 * of this system: their glue (usb.c, sdio.c and the *u / *s chip
 * drivers) is not built; usb.h/sdio.h are only seen for their types. */
#define CONFIG_PCI 1
#define CONFIG_RTW88_CORE 1
#define CONFIG_RTW88_PCI 1
#define CONFIG_RTW88_8822BE 1
#define CONFIG_RTW88_8822CE 1
#define CONFIG_RTW88_8821CE 1
#define CONFIG_RTW88_8723DE 1
#define CONFIG_RTW88_8814AE 1
/* rtw_dbg() messages, switched on per class with
 * wifi.rtw88_core.debug_mask=<mask> on the boot command line. */
#define CONFIG_RTW88_DEBUG 1
/* No system sleep callbacks (pm_sleep_ptr() is NULL, see wl/device.h):
 * the suspend path needs the stack's WoWLAN/suspend support, which is
 * not built (CONFIG_PM off). */
#define WL_NO_PM_SLEEP 1

/* Not built: debugfs, LEDs, WoWLAN (wow.c, CONFIG_PM), device core
 * dumps (the firmware crash dump is logged by size only). */

#endif /* RTW88_LIKEOS_CONFIG_H */

/* SPDX-License-Identifier: GPL-2.0 OR BSD-3-Clause */
/*
 * LikeOS -- the build configuration of the Realtek rtw89 wireless driver
 * (the core, the PCIe bus and the PCIe chips RTL8851BE, RTL8852AE,
 * RTL8852BE, RTL8852BE-VT, RTL8852CE, RTL8922AE and RTL8922DE).
 * Force-included into every file of the driver (see the Realtek sub-block of
 * the WIFI block in the Makefile).
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef RTW89_LIKEOS_CONFIG_H
#define RTW89_LIKEOS_CONFIG_H

/* PAGE_SIZE is unsigned long (see wl/types.h). */
#define WL_CONVENTIONAL_DRIVER 1

/* The PCIe bus only (no USB glue: usb.c and the *u chip drivers are not
 * built). */
#define CONFIG_PCI 1
#define CONFIG_RTW89_CORE 1
#define CONFIG_RTW89_PCI 1
#define CONFIG_RTW89_8851BE 1
#define CONFIG_RTW89_8852AE 1
#define CONFIG_RTW89_8852BE 1
#define CONFIG_RTW89_8852BTE 1
#define CONFIG_RTW89_8852CE 1
#define CONFIG_RTW89_8922AE 1
#define CONFIG_RTW89_8922DE 1
/* Regulatory and SAR tables of the platform firmware (ACPI _DSM and
 * vendor tables, acpi.c). */
#define CONFIG_ACPI 1
/* rtw89_debug() messages, switched on per class with
 * wifi.rtw89_core.debug_mask=<mask> on the boot command line. */
#define CONFIG_RTW89_DEBUGMSG 1
/* No system sleep callbacks (pm_sleep_ptr() is NULL, see wl/device.h):
 * the suspend path needs the stack's WoWLAN/suspend support, which is
 * not built (CONFIG_PM off). */
#define WL_NO_PM_SLEEP 1

/* Not built: debugfs, LEDs, WoWLAN (wow.c, CONFIG_PM), device core
 * dumps (the firmware crash dump is logged by size only). */

#endif /* RTW89_LIKEOS_CONFIG_H */

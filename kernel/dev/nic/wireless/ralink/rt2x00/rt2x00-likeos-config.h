/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * LikeOS -- the build configuration of the Ralink rt2x00 wireless
 * drivers: rt2x00lib with its MMIO and PCI glue, rt2800lib + rt2800mmio,
 * and the PCI/PCIe chips rt2800pci (RT2860/RT2890/RT3060/RT3062/RT3090/
 * RT3091/RT3092/RT3290/RT3390/RT3562/RT3592/RT5360/RT5362/RT5390/RT5392/
 * RT5592), rt61pci (RT2561/RT2561S/RT2661), rt2500pci (RT2560) and
 * rt2400pci (RT2460).  Force-included into every file of the family (see
 * the sub-block of the older PCI/PCIe drivers in the WIFI block of the
 * Makefile).
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef RT2X00_LIKEOS_CONFIG_H
#define RT2X00_LIKEOS_CONFIG_H

/* PAGE_SIZE is unsigned long (see wl/types.h). */
#define WL_CONVENTIONAL_DRIVER 1

/* The PCI bus only: the USB glue (rt2x00usb, rt2500usb, rt73usb,
 * rt2800usb) and the on-chip variant (rt2800soc) are not built. */
#define CONFIG_PCI 1
#define CONFIG_RT2X00 1
#define CONFIG_RT2X00_LIB 1
#define CONFIG_RT2X00_LIB_MMIO 1
#define CONFIG_RT2X00_LIB_PCI 1
#define CONFIG_RT2X00_LIB_FIRMWARE 1
#define CONFIG_RT2X00_LIB_CRYPTO 1
#define CONFIG_RT2800_LIB 1
#define CONFIG_RT2800_LIB_MMIO 1
#define CONFIG_RT2400PCI 1
#define CONFIG_RT2500PCI 1
#define CONFIG_RT61PCI 1
#define CONFIG_RT2800PCI 1
#define CONFIG_RT2800PCI_RT33XX 1
#define CONFIG_RT2800PCI_RT35XX 1
#define CONFIG_RT2800PCI_RT53XX 1
#define CONFIG_RT2800PCI_RT3290 1
#define CONFIG_EEPROM_93CX6 1
/* No system sleep callbacks (pm_sleep_ptr() is NULL, see wl/device.h). */
#define WL_NO_PM_SLEEP 1

/* Not built: debugfs (CONFIG_RT2X00_LIB_DEBUGFS), LEDs
 * (CONFIG_RT2X00_LIB_LEDS), the verbose debug (CONFIG_RT2X00_DEBUG). */

#endif /* RT2X00_LIKEOS_CONFIG_H */

/* SPDX-License-Identifier: BSD-3-Clause-Clear */
/*
 * LikeOS -- the build configuration of the MediaTek wireless drivers
 * (mt76: the common core, the connac and mt76x02/mt792x libraries and
 * the PCIe drivers mt76x0e, mt76x2e, mt7915e, mt7921e (MT7921/MT7922)
 * and mt7925e).  Force-included into every file of the drivers (see the
 * MediaTek sub-block of the WIFI block in the Makefile).
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef MT76_LIKEOS_CONFIG_H
#define MT76_LIKEOS_CONFIG_H

/* PAGE_SIZE is unsigned long (see wl/types.h). */
#define WL_CONVENTIONAL_DRIVER 1

/* The PCIe bus only.  The USB and SDIO buses of the family are not part
 * of this system: their glue (usb.c, sdio.c, mt76x02_usb_*, mt792x_usb.c,
 * the *u / *s drivers) is not built, mt76.h sees only the types. */
#define CONFIG_PCI 1
#define CONFIG_MT76_CORE 1
#define CONFIG_MT76_CONNAC_LIB 1
#define CONFIG_MT76x02_LIB 1
#define CONFIG_MT792x_LIB 1
#define CONFIG_MT76x0E 1
#define CONFIG_MT76x2E 1
#define CONFIG_MT7915E 1
#define CONFIG_MT7921E 1
#define CONFIG_MT7925E 1
/* The SAR power tables of the platform firmware (mt792x_acpi_sar.c). */
#define CONFIG_ACPI 1
/* 64-bit bus addresses (the descriptor's upper address bits). */
#define CONFIG_ARCH_DMA_ADDR_T_64BIT 1
/* No system sleep callbacks (pm_sleep_ptr() is NULL, see wl/device.h):
 * the drivers' suspend paths need the stack's WoWLAN/suspend support,
 * which is not built (CONFIG_PM off). */
#define WL_NO_PM_SLEEP 1

/* Built as the wireless core is: test mode (nl80211 TESTMODE, root only;
 * test frames are limited to one buffer, testmode.c).
 *
 * Not built: debugfs (the drivers' debugfs files; their entry points are
 * in mt76-likeos-nodebugfs.c), LEDs, trace points, the router offload
 * engines (WED, NPU) and the system-on-chip variants (MT7622/MT798x
 * WMAC), device-tree and MTD calibration data (on PCIe cards the
 * EEPROM/efuse is read from the chip), hardware monitoring (hwmon),
 * device core dumps,
 * system sleep (no suspend to RAM: the PCI suspend/resume hooks and
 * WoWLAN are left out; the chips' own runtime power management is not
 * affected), IPv6 offloads, mesh. */

#endif /* MT76_LIKEOS_CONFIG_H */

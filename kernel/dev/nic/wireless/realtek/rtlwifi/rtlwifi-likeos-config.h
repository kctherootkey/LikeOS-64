/* SPDX-License-Identifier: GPL-2.0 */
/*
 * LikeOS -- the build configuration of the Realtek rtlwifi wireless
 * drivers (the rtlwifi core with its own rate control, the PCI bus glue,
 * the Bluetooth coexistence library and the PCI chips RTL8192CE,
 * RTL8192SE, RTL8192DE, RTL8723AE, RTL8723BE, RTL8188EE, RTL8192EE and
 * RTL8821AE/RTL8812AE).  Force-included into every file of the family
 * (see the sub-block of the older PCI/PCIe drivers in the WIFI block of
 * the Makefile).
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef RTLWIFI_LIKEOS_CONFIG_H
#define RTLWIFI_LIKEOS_CONFIG_H

/* PAGE_SIZE is unsigned long (see wl/types.h). */
#define WL_CONVENTIONAL_DRIVER 1

/* The PCI bus only: the USB chips (rtl8192cu, rtl8192du) and usb.c are
 * not built; usb.h is only seen for its types. */
#define CONFIG_PCI 1
#define CONFIG_RTLWIFI 1
#define CONFIG_RTLWIFI_PCI 1
#define CONFIG_RTLBTCOEXIST 1
#define CONFIG_RTL8192C_COMMON 1
#define CONFIG_RTL8192D_COMMON 1
#define CONFIG_RTL8723_COMMON 1
#define CONFIG_RTL8192CE 1
#define CONFIG_RTL8192SE 1
#define CONFIG_RTL8192DE 1
#define CONFIG_RTL8723AE 1
#define CONFIG_RTL8723BE 1
#define CONFIG_RTL8188EE 1
#define CONFIG_RTL8192EE 1
#define CONFIG_RTL8821AE 1
/* rtl_dbg() messages, switched on per chip driver with e.g.
 * wifi.rtl8192ce.debug_level=<0..5> and wifi.rtl8192ce.debug_mask=<mask>
 * on the boot command line. */
#define CONFIG_RTLWIFI_DEBUG 1
/* No system sleep callbacks (pm_sleep_ptr() is NULL, see wl/device.h):
 * the stack's suspend/WoWLAN support is not built (CONFIG_PM off). */
#define WL_NO_PM_SLEEP 1

/* Not built: debugfs, LEDs (the led.c files only switch GPIO pins and
 * are kept, no LED class device is registered), WoWLAN. */

#endif /* RTLWIFI_LIKEOS_CONFIG_H */

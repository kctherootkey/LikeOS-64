/* SPDX-License-Identifier: ISC */
/*
 * LikeOS -- the build configuration of the Qualcomm Atheros wireless
 * drivers: the common library (ath), ath5k, ath9k (ath9k_hw, ath9k_common,
 * ath9k) and ath10k (ath10k_core, ath10k_pci).  Force-included into every
 * file of the drivers (see the Qualcomm Atheros sub-block of the WIFI block in the
 * Makefile).
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef ATH_LIKEOS_CONFIG_H
#define ATH_LIKEOS_CONFIG_H

/* PAGE_SIZE is unsigned long (see wl/types.h). */
#define WL_CONVENTIONAL_DRIVER 1

/* The PCI/PCIe bus only.  The on-chip (AHB) variants of ath5k/ath9k/
 * ath10k, ath9k_htc (USB), ath10k SDIO/USB/SNOC and ath6kl are not part
 * of this system: their glue is not built. */
#define CONFIG_PCI 1
#define CONFIG_ATH_COMMON 1
#define CONFIG_ATH5K 1
#define CONFIG_ATH5K_PCI 1
#define CONFIG_ATH9K 1
#define CONFIG_ATH9K_HW 1
#define CONFIG_ATH9K_COMMON 1
#define CONFIG_ATH9K_PCI 1
#define CONFIG_ATH10K 1
#define CONFIG_ATH10K_CE 1
#define CONFIG_ATH10K_PCI 1

/* ath9k: WLAN/Bluetooth coexistence of the combo cards (AR9462, AR9565:
 * MCI, AIC), the PC OEM extras (RTT calibration of AR9462/AR9565) and the
 * hardware radio switch (GPIO, polled) -- all on, as upstream defaults. */
#define CONFIG_ATH9K_BTCOEX_SUPPORT 1
#define CONFIG_ATH9K_PCOEM 1
#define CONFIG_ATH9K_RFKILL 1

/* Debug messages (ath_dbg, ath10k_dbg), off until switched on per class:
 * wifi.ath9k.debug=<mask>, wifi.ath10k_core.debug_mask=<mask>. */
#define CONFIG_ATH_DEBUG 1
#define CONFIG_ATH10K_DEBUG 1

/* No system sleep callbacks (pm_sleep_ptr() is NULL, see wl/device.h):
 * the suspend paths need the stack's WoWLAN/suspend support, which is not
 * built (CONFIG_PM off). */
#define WL_NO_PM_SLEEP 1

/* ath10k test mode (nl80211 TESTMODE, root only; the wireless core has
 * CONFIG_NL80211_TESTMODE on) is built: testmode.c.
 *
 * Not built: debugfs (ATH9K_DEBUGFS, ATH10K_DEBUGFS, ATH5K_DEBUG, the
 * common ath9k debug/spectral files), LEDs (MAC80211_LEDS), trace points
 * (ATH_TRACEPOINTS, ATH5K_TRACER, ATH10K_TRACING), spectral scan (relay
 * files), thermal/hwmon, device core dumps (DEV_COREDUMP: the firmware
 * crash is logged, not kept), WoWLAN (ATH9K_WOW, PM), TX99, the hardware
 * random number generator (ATH9K_HWRNG), dynamic ACK timeout (ATH9K_DYNACK),
 * multi-channel contexts (ATH9K_CHANNEL_CONTEXT, default off upstream),
 * mesh.
 *
 * DFS: the radar pattern detector of the common library is built (part of
 * the ath module upstream), but radar detection is not enabled in the
 * drivers (ATH9K_DFS_CERTIFIED / ATH10K_DFS_CERTIFIED off, also the
 * upstream default): it is needed only to run an access point on DFS
 * channels; a client follows the AP's channel switch announcements. */

#endif /* ATH_LIKEOS_CONFIG_H */

/* SPDX-License-Identifier: ISC */
/*
 * LikeOS -- the build configuration of the Qualcomm Wi-Fi 6/6E/7 drivers
 * and the buses they sit on: ath11k (ath11k, ath11k_pci), ath12k (ath12k,
 * ath12k_wifi7), the MHI host stack (mhi), the in-kernel QRTR router with
 * its name service and MHI transport (qrtr, qrtr_mhi) and the QMI helpers
 * (qmi_helpers).  Force-included into every file of them (see the
 * Qualcomm Wi-Fi 6/6E/7 sub-block of the WIFI block in the Makefile).
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef ATH1X_LIKEOS_CONFIG_H
#define ATH1X_LIKEOS_CONFIG_H

/* PAGE_SIZE is unsigned long (see wl/types.h). */
#define WL_CONVENTIONAL_DRIVER 1

/* The PCIe bus only.  The on-chip (AHB) parts (IPQ*) need remoteproc,
 * SMEM and the RPMsg/SMD QRTR transport: their glue is not built. */
#define CONFIG_PCI 1
#define CONFIG_ATH_COMMON 1
#define CONFIG_ATH11K 1
#define CONFIG_ATH11K_PCI 1
#define CONFIG_ATH12K 1
#define CONFIG_MHI_BUS 1
#define CONFIG_QRTR 1
#define CONFIG_QRTR_MHI 1
#define CONFIG_QCOM_QMI_HELPERS 1

/* Debug messages (ath11k_dbg, ath12k_dbg), off until switched on per
 * class: wifi.ath11k.debug_mask=<mask>, wifi.ath12k.debug_mask=<mask>. */
#define CONFIG_ATH11K_DEBUG 1
#define CONFIG_ATH12K_DEBUG 1

/* ath12k ACPI: the BIOS SAR/CCA/band-edge tables and the per-board
 * firmware feature bits (acpi.c). */
#define CONFIG_ACPI 1

/* ath12k hardware groups stay non-MLO (see the LikeOS note in ath12k
 * core.c): the stack associates single-link EHT. */
#define WL_ATH12K_NO_MLO 1

/* No system sleep callbacks (pm_sleep_ptr() is NULL, see wl/device.h):
 * the suspend paths need the stack's WoWLAN/suspend support, which is not
 * built (CONFIG_PM off). */
#define WL_NO_PM_SLEEP 1

/* Test mode (nl80211 TESTMODE, root only; the wireless core has
 * CONFIG_NL80211_TESTMODE on) is built: testmode.c of both drivers.
 *
 * Not built: debugfs (ATH11K_DEBUGFS, ATH12K_DEBUGFS, MHI_BUS_DEBUG),
 * trace points (ATH11K_TRACING, ATH12K_TRACING), spectral scan and channel
 * frequency response (relay files), thermal/hwmon, device core dumps
 * (DEV_COREDUMP, ATH12K_COREDUMP: a firmware crash is logged and recovered,
 * the RDDM image is not kept), WoWLAN (PM), mesh (MAC80211_MESH), IPv6
 * neighbour offload (IPV6). */

#endif /* ATH1X_LIKEOS_CONFIG_H */

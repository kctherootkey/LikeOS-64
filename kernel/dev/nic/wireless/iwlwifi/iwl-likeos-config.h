/* SPDX-License-Identifier: GPL-2.0 OR BSD-3-Clause */
/*
 * LikeOS -- the build configuration of the Intel wireless driver
 * (iwlwifi).  Force-included into every file of the driver (see the
 * iwlwifi sub-block of the WIFI block in the Makefile).
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef IWL_LIKEOS_CONFIG_H
#define IWL_LIKEOS_CONFIG_H

/* PAGE_SIZE is unsigned long (see wl/types.h). */
#define WL_CONVENTIONAL_DRIVER 1

/* The driver and all three op modes are built in: dvm (1000..6000
 * series), mvm (7260..AX211) and mld (BE200 and newer). */
#define CONFIG_IWLWIFI 1
#define CONFIG_IWLDVM 1
#define CONFIG_IWLMVM 1
#define CONFIG_IWLMLD 1
/* Platform tables (SAR, geo, PPAG, DSM, ...) from ACPI and the UEFI
 * variables of the firmware: both are available here. */
#define CONFIG_ACPI 1
#define CONFIG_EFI 1
/* IWL_DEBUG_* messages, switched on per class with
 * wifi.iwlwifi.debug=<mask> on the boot command line. */
#define CONFIG_IWLWIFI_DEBUG 1

/* Not built: debugfs, trace points, the CSME link (mei), system sleep
 * (no suspend to RAM), the unit tests, and the TCP segmentation offload
 * A-MSDU path (the network stack hands out no GSO packets; without
 * CONFIG_INET the transport builds A-MSDUs only from plain frames).
 * CONFIG_IWLWIFI_OPMODE_MODULAR stays off: the op modes are linked in
 * and registered by iwl_opmodes_init() (iwl-opmodes.c) before the PCI
 * driver binds. */

#endif /* IWL_LIKEOS_CONFIG_H */

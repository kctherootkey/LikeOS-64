/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * LikeOS -- the build configuration of the Broadcom b43 wireless driver
 * and of the two Broadcom on-chip buses it sits on, built for PCI/PCIe
 * cards only: the Sonics Silicon Backplane (ssb: PCI host, b43 PCI
 * bridge, PCI core, chipcommon + PMU, SPROM) and the AMBA/AXI backplane
 * (bcma: PCI host, PCI/PCIe gen 2 cores, chipcommon + PMU, SPROM).
 * Force-included into every file of b43, ssb and bcma (see the
 * sub-block of the older PCI/PCIe drivers in the WIFI block of the
 * Makefile): the structures the
 * three share must be laid out the same in all of them.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef B43_LIKEOS_CONFIG_H
#define B43_LIKEOS_CONFIG_H

/* PAGE_SIZE is unsigned long (see wl/types.h). */
#define WL_CONVENTIONAL_DRIVER 1

#define CONFIG_PCI 1

/* ssb: PCI host only (no PCMCIA/SDIO/SoC hosts, no MIPS/EXTIF/GigE/GPIO
 * drivers, no serial flash). */
#define CONFIG_SSB 1
#define CONFIG_SSB_PCIHOST 1
#define CONFIG_SSB_B43_PCI_BRIDGE 1
#define CONFIG_SSB_SPROM 1
#define CONFIG_SSB_BLOCKIO 1
#define CONFIG_SSB_DRIVER_PCICORE 1

/* bcma: PCI host only (no SoC host, no MIPS/GPIO/GMAC drivers, no
 * flash, no PCI host mode). */
#define CONFIG_BCMA 1
#define CONFIG_BCMA_HOST_PCI 1
#define CONFIG_BCMA_DRIVER_PCI 1
#define CONFIG_BCMA_BLOCKIO 1

/* b43 on both buses; the PHYs upstream builds by default: G (802.11g),
 * N (802.11n), LP (low-power 802.11g) and HT (BCM4331 class).  The LCN
 * PHY (BCM4313) and the AC PHY (BCM4352/BCM4360) are marked broken
 * upstream and stay off: such cards are refused at probe with the
 * "FOUND UNSUPPORTED PHY" message instead of being half-driven. */
#define CONFIG_B43 1
#define CONFIG_B43_BCMA 1
#define CONFIG_B43_SSB 1
#define CONFIG_B43_BUSES_BCMA_AND_SSB 1
#define CONFIG_B43_PCI_AUTOSELECT 1
#define CONFIG_B43_PCICORE_AUTOSELECT 1
#define CONFIG_B43_BCMA_PIO 1
#define CONFIG_B43_PIO 1
#define CONFIG_B43_PHY_G 1
#define CONFIG_B43_PHY_N 1
#define CONFIG_B43_PHY_LP 1
#define CONFIG_B43_PHY_HT 1

/* No system sleep callbacks (pm_sleep_ptr() is NULL, see wl/device.h). */
#define WL_NO_PM_SLEEP 1

/* Not built: debugfs (CONFIG_B43_DEBUG), LEDs (CONFIG_B43_LEDS), the
 * hardware random number generator (CONFIG_B43_HWRNG), SDIO. */

#endif /* B43_LIKEOS_CONFIG_H */

/* SPDX-License-Identifier: ISC */
/*
 * LikeOS -- the build configuration of the Broadcom FullMAC wireless
 * driver (brcmfmac).  Force-included into every file of the driver (see
 * the brcmfmac sub-block of the WIFI block in the Makefile).
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef BRCMF_LIKEOS_CONFIG_H
#define BRCMF_LIKEOS_CONFIG_H

/* PAGE_SIZE is unsigned long (see wl/types.h). */
#define WL_CONVENTIONAL_DRIVER 1

/* The driver is built in, with the PCIe bus and its message-buffer
 * protocol only.  The SDIO and USB buses (and with them the BCDC
 * protocol and firmware signalling) are not part of this system. */
#define CONFIG_BRCMFMAC 1
#define CONFIG_BRCMFMAC_PCIE 1
#define CONFIG_BRCMFMAC_PROTO_MSGBUF 1
/* The board name for the NVRAM file comes from the SMBIOS strings
 * (dmi.c); boards that keep their NVRAM in a UEFI variable are read
 * through the UEFI runtime services. */
#define CONFIG_DMI 1
#define CONFIG_EFI 1
#define CONFIG_HAVE_EFFICIENT_UNALIGNED_ACCESS 1

/* Not built: debug messages and debugfs (brcmf_dbg compiles to nothing;
 * brcmf_err/brcmf_info are logged), trace points, device tree board
 * data, the ACPI module-instance/antenna properties of the Apple parts
 * (no _DSD property access here; those boards also need the firmware
 * from their own system), system sleep, and the IPv4/IPv6 address
 * offload (ARP/NS offload from inetaddr notifiers). */

#endif /* BRCMF_LIKEOS_CONFIG_H */

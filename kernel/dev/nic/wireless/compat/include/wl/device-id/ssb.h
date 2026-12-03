/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef WL_DEVICE_ID_SSB_H
#define WL_DEVICE_ID_SSB_H

#include <wl/types.h> /* LikeOS: always (kernel-only here) */

#define SSB_ANY_VENDOR		0xFFFF
#define SSB_ANY_ID		0xFFFF
#define SSB_ANY_REV		0xFF

/* SSB core, see drivers/ssb/ */
struct ssb_device_id {
	__u16	vendor;
	__u16	coreid;
	__u8	revision;
	__u8	__pad;
} __attribute__((packed, aligned(2)));

#define SSB_DEVICE(_vendor, _coreid, _revision)  \
	{ .vendor = _vendor, .coreid = _coreid, .revision = _revision }

#endif /* ifndef WL_DEVICE_ID_SSB_H */

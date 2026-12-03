/* SPDX-License-Identifier: GPL-2.0 */
/*
 * The MHI channel match entry (mod_devicetable.h), reproduced for the MHI
 * bus (ath/mhi) and its client drivers.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef WL_DEVICE_ID_MHI_H
#define WL_DEVICE_ID_MHI_H

#include <wl/types.h>

#define MHI_DEVICE_MODALIAS_FMT "mhi:%s"
#define MHI_NAME_SIZE 32

/**
 * struct mhi_device_id - MHI device identification
 * @chan: MHI channel name
 * @driver_data: driver data;
 */
struct mhi_device_id {
	const char chan[MHI_NAME_SIZE];
	kernel_ulong_t driver_data;
};

#endif /* WL_DEVICE_ID_MHI_H */

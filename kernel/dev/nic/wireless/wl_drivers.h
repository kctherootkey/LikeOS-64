// LikeOS -- wireless bring-up (kernel/dev/nic/wireless/wl_drivers.c).
//
// Copyright (C) 2026 The LikeOS Project

#ifndef KERNEL_DEV_NIC_WIRELESS_WL_DRIVERS_H
#define KERNEL_DEV_NIC_WIRELESS_WL_DRIVERS_H

/* Start the wireless bring-up: a kernel thread that waits for the root
 * filesystem, then initialises the compat layer, the wireless core and
 * the drivers.  Returns at once; never fails boot.  Once, after the
 * scheduler and the work queues are up. */
void wl_late_init(void);

#endif

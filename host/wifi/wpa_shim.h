/* The real-program harness (host/test-wifi.sh wpa): the system-call
 * boundary of host/wifi/wpa_shim.c.
 *
 * Copyright (C) 2026 The LikeOS Project */
#ifndef HOST_WIFI_WPA_SHIM_H
#define HOST_WIFI_WPA_SHIM_H

/* Once, before the programs start: the kernel's wake-ups reach the
 * descriptors. */
void shim_init(void);
/* The calling thread's program (named in reports). */
void shim_set_program(const char *name);
/* How long a blocking netlink receive may wait before it is a hang. */
extern int shim_hang_seconds;

#endif

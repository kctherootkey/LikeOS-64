/* LikeOS wireless core -- what /sys shows of it: the interface between the
 * core (core.c, rfkill.c: the compat world) and the /sys directories
 * (wl_sysfs.c, kernel/net/net_sysfs.c: built without the compat headers).
 * Plain types only; every answer is a snapshot taken under the owning
 * lock (rtnl for the wiphys, the rfkill core mutex for the switches), so
 * nothing here keeps a pointer into the core.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef LIKEOS_NET_WIRELESS_WL_SYSFS_H
#define LIKEOS_NET_WIRELESS_WL_SYSFS_H

#include <kernel/uapi/types.h>
#include <kernel/hal/pci.h>

#define WL_SYSFS_NAME 64
#define WL_SYSFS_ADDRS 16

struct wl_sysfs_wiphy {
	int idx; /* wiphy index (the N of phyN) */
	char name[WL_SYSFS_NAME]; /* current name */
	uint8_t perm_addr[6];
	uint8_t addr_mask[6];
	int n_addresses; /* entries of addresses[] */
	uint8_t addresses[WL_SYSFS_ADDRS][6];
	const pci_device_t *pci; /* the PCI function it sits on, or NULL */
};

/* The wiphy with the lowest index above `after' (-1: from the start), by
 * index, or by name: 0 and *out, or -ENOENT.  Process context (rtnl). */
int wl_sysfs_wiphy_next(int after, struct wl_sysfs_wiphy *out);
int wl_sysfs_wiphy_by_idx(int idx, struct wl_sysfs_wiphy *out);
int wl_sysfs_wiphy_by_name(const char *name, struct wl_sysfs_wiphy *out);
/* The name of the wiphy whose device is `dev' (an rfkill switch's
 * parent): 0, or -ENOENT. */
int wl_sysfs_wiphy_of_device(const void *dev, char *name, size_t cap);
/* The wiphy of network interface `ifindex': 0 and *out, or -ENOENT (not a
 * wireless interface). */
int wl_sysfs_netdev_wiphy(int ifindex, struct wl_sysfs_wiphy *out);

struct wl_sysfs_rfkill {
	uint32_t idx;
	char name[WL_SYSFS_NAME];
	int type; /* RFKILL_TYPE_* */
	int soft, hard, persistent;
	uint32_t hard_block_reasons;
	const void *parent; /* struct device *, compared only */
};

/* The registered switch with the lowest index at or above `from', or with
 * index `idx': 0 and *out, or -ENOENT.  Process context (core mutex). */
int wl_sysfs_rfkill_next(uint32_t from, struct wl_sysfs_rfkill *out);
int wl_sysfs_rfkill_by_idx(uint32_t idx, struct wl_sysfs_rfkill *out);
/* A user's soft block (1) or unblock (0) of one switch, as a write to
 * /dev/rfkill does: 0 or -errno. */
int wl_sysfs_rfkill_set_soft(uint32_t idx, int blocked);

/* wl_sysfs.c: /sys/class/ieee80211 and /sys/class/rfkill (the wireless
 * core's start-up) */
void wl_sysfs_init(void);

#endif /* LIKEOS_NET_WIRELESS_WL_SYSFS_H */

/* LikeOS wireless compat layer -- ethtool.h: the types the
 * wireless driver interfaces name (statistics and driver information);
 * there is no ethtool interface here.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef WL_ETHTOOL_H
#define WL_ETHTOOL_H

#include <wl/compat.h>

#define ETH_GSTRING_LEN 32
#define ETHTOOL_FWVERS_LEN 32
#define ETHTOOL_BUSINFO_LEN 32
#define ETHTOOL_EROMVERS_LEN 32
enum ethtool_stringset {
	ETH_SS_TEST = 0,
	ETH_SS_STATS,
	ETH_SS_PRIV_FLAGS,
};
struct ethtool_drvinfo {
	u32 cmd;
	char driver[32];
	char version[32];
	char fw_version[ETHTOOL_FWVERS_LEN];
	char bus_info[ETHTOOL_BUSINFO_LEN];
	char erom_version[ETHTOOL_EROMVERS_LEN];
	char reserved2[12];
	u32 n_priv_flags;
	u32 n_stats;
	u32 testinfo_len;
	u32 eedump_len;
	u32 regdump_len;
};
struct ethtool_stats {
	u32 cmd;
	u32 n_stats;
	u64 data[];
};
struct ethtool_ringparam {
	u32 cmd;
	u32 rx_max_pending;
	u32 rx_mini_max_pending;
	u32 rx_jumbo_max_pending;
	u32 tx_max_pending;
	u32 rx_pending;
	u32 rx_mini_pending;
	u32 rx_jumbo_pending;
	u32 tx_pending;
};
struct ethtool_wolinfo {
	u32 cmd;
	u32 supported;
	u32 wolopts;
	u8 sopass[6];
};
struct net_device;
/* The operations a driver offers (only kept: no ethtool interface). */
struct ethtool_ops {
	void (*get_drvinfo)(struct net_device *dev,
			    struct ethtool_drvinfo *info);
	u32 (*get_link)(struct net_device *dev);
};
struct kernel_ethtool_ringparam;
struct netlink_ext_ack;

#endif /* WL_ETHTOOL_H */

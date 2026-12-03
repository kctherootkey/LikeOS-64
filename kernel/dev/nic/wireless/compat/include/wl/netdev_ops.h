/* LikeOS wireless compat layer -- the conventional net_device driver
 * interface of drivers that run their own network interfaces (full-MAC
 * drivers such as brcmfmac; SoftMAC drivers get theirs from net80211).
 *
 * The network core (kernel/net/net.h) has per-device callbacks of its
 * own: open, stop, xmit, set_rx_mode, set_mac_address.  A driver names
 * its struct net_device_ops with wl_netdev_set_ops(dev, ops) where the
 * conventional code assigns dev->netdev_ops; the helper installs the
 * core callbacks (directly where the signatures agree, through a
 * trampoline for set_mac_address, which takes a struct sockaddr here)
 * and keeps the table in dev->driver_data, which wl_netdev_ops(dev)
 * returns (the conventional `dev->netdev_ops' reads).  Statistics are
 * the core's own counters (dev->rx_packets, dev->tx_dropped, ...).
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef WL_NETDEV_OPS_H
#define WL_NETDEV_OPS_H

#include <wl/types.h>
#include <wl/string.h>
#include <wl/skbuff.h>

typedef int netdev_tx_t;

struct net_device_ops {
	int (*ndo_open)(struct net_device *dev);
	int (*ndo_stop)(struct net_device *dev);
	netdev_tx_t (*ndo_start_xmit)(struct sk_buff *skb,
				      struct net_device *dev);
	void (*ndo_set_rx_mode)(struct net_device *dev);
	int (*ndo_set_mac_address)(struct net_device *dev, void *addr);
	void (*ndo_tx_timeout)(struct net_device *dev, unsigned int txqueue);
};

/* Install `ops' (NULL: remove the driver's callbacks).  Before
 * registration or under the rtnl lock. */
void wl_netdev_set_ops(struct net_device *dev,
		       const struct net_device_ops *ops);
static inline const struct net_device_ops *
wl_netdev_ops(const struct net_device *dev)
{
	return (const struct net_device_ops *)dev->driver_data;
}
/* No ethtool interface: the table is only named. */
#define wl_netdev_set_ethtool_ops(dev, ops) ((void)(dev), (void)(ops))

/* How the link-layer address was chosen (kept by the driver only). */
#define NET_ADDR_PERM 0
#define NET_ADDR_RANDOM 1
#define NET_ADDR_STOLEN 2
#define NET_ADDR_SET 3

static inline void eth_hw_addr_set(struct net_device *dev, const u8 *addr)
{
	memcpy(dev->dev_addr, addr, ETH_ALEN);
}
/* No platform (firmware-node) MAC addresses here. */
#define eth_platform_get_mac_address(dev, mac) \
	((void)(dev), (void)(mac), -ENODEV)

/* The multicast list (a fixed array in the core; read without its lock
 * like the conventional callers under the rtnl/work context do). */
static inline int netdev_mc_count(const struct net_device *dev)
{
	u32 n = __atomic_load_n(&dev->mc.count, __ATOMIC_ACQUIRE);

	return n > NETDEV_MC_MAX ? NETDEV_MC_MAX : (int)n;
}
#define netdev_mc_empty(dev) (netdev_mc_count(dev) == 0)
#define netdev_for_each_mc_addr(ha, dev)                                 \
	for ((ha) = (dev)->mc.a; (ha) < (dev)->mc.a + netdev_mc_count(dev); \
	     (ha)++)

/* No device-model parent or network namespaces for net devices here. */
#define SET_NETDEV_DEV(net, pdev) do { (void)(net); (void)(pdev); } while (0)
#define dev_net_set(dev, net) do { (void)(dev); (void)(net); } while (0)

/* TCP small-queue pacing does not exist here. */
#define sk_pacing_shift_update(sk, val) do { (void)(sk); (void)(val); } while (0)

#endif /* WL_NETDEV_OPS_H */

/* LikeOS wireless compat layer -- struct net_device_ops on the network
 * core's per-device callbacks (see wl/netdev_ops.h).
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include <wl/compat.h>
#include <wl/netdev_ops.h>

/* The core passes the raw 6-byte address; the conventional operation
 * takes a struct sockaddr with the address in sa_data. */
static int wl_ndo_set_mac_address(struct net_device *dev, const u8 *addr)
{
	const struct net_device_ops *ops = wl_netdev_ops(dev);
	struct sockaddr sa;

	if (!ops || !ops->ndo_set_mac_address)
		return -EOPNOTSUPP;
	memset(&sa, 0, sizeof(sa));
	sa.sa_family = ARPHRD_ETHER;
	memcpy(sa.sa_data, addr, ETH_ALEN);
	return ops->ndo_set_mac_address(dev, &sa);
}

static void wl_ndo_tx_timeout(struct net_device *dev)
{
	const struct net_device_ops *ops = wl_netdev_ops(dev);

	if (ops && ops->ndo_tx_timeout)
		ops->ndo_tx_timeout(dev, 0);
}

void wl_netdev_set_ops(struct net_device *dev,
		       const struct net_device_ops *ops)
{
	dev->driver_data = (void *)ops;
	if (!ops) {
		dev->open = NULL;
		dev->stop = NULL;
		dev->xmit = NULL;
		dev->set_rx_mode = NULL;
		dev->set_mac_address = NULL;
		dev->tx_timeout = NULL;
		return;
	}
	dev->open = ops->ndo_open;
	dev->stop = ops->ndo_stop;
	dev->xmit = ops->ndo_start_xmit;
	dev->set_rx_mode = ops->ndo_set_rx_mode;
	dev->set_mac_address = ops->ndo_set_mac_address ?
				       wl_ndo_set_mac_address : NULL;
	dev->tx_timeout = ops->ndo_tx_timeout ? wl_ndo_tx_timeout : NULL;
}

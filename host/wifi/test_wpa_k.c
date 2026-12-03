/* Kernel side of the real-program harness (host/test-wifi.sh wpa): the
 * boot of the wireless stack with two simulated radios (hwsim), the
 * network core's receive side for them, and the probes the host side
 * (host/wifi/test_wpa.c) asks about the stack's state.
 *
 * The programs themselves -- wpa_supplicant and hostapd 2.12 with libnl
 * 3.12, built from the ports' sources -- talk to this stack through
 * host/wifi/wpa_shim.c and host/wifi/hsock.c.
 *
 * Copyright (C) 2026 The LikeOS Project */
#define KBUILD_MODNAME "wpatest"
#include "kernel/net/net80211/ieee80211_i.h"
#include "kernel/net/wireless/core.h"
#include "kernel/net/wireless/wl_sysfs.h"
#include "hnet.h"
#include "hsock.h"
#include "cb_rec.h"

void skb_pool_init(void);
int wl_init_cfg80211(void);
int wl_init_net80211(void);
int wl_init_init_mac80211_hwsim(void);
void netlink_init(void);

const char *storage_boot_cmdline(void);
const char *storage_boot_cmdline(void)
{
	return "root=x wifi.hwsim=2 quiet";
}

void device_release_driver(struct device *dev)
{
	(void)dev;
}

volatile int packet_sockets_active;

void packet_rcv_tap(struct sk_buff *skb, uint16_t ethertype)
{
	(void)skb;
	(void)ethertype;
}

/* ---- the network core's side: frames up the stack are counted ---- */

static net_device_t *g_dev[2];
uint64_t twpa_rx_frames[2];

int netif_receive_skb(sk_buff_t *skb)
{
	for (int i = 0; i < 2; i++)
		if (skb->dev == g_dev[i])
			__atomic_add_fetch(&twpa_rx_frames[i], 1,
					   __ATOMIC_RELAXED);
	skb_free(skb);
	return 0;
}

void napi_gro_receive(struct napi_struct *n, sk_buff_t *skb)
{
	(void)n;
	netif_receive_skb(skb);
}

int (netif_rx)(sk_buff_t *skb)
{
	return netif_receive_skb(skb);
}

/* ---- the operational state, as kernel/net/dev.c keeps it (the
 * registry here is hnet.c's) ---- */

static uint8_t twpa_default_operstate(const net_device_t *dev)
{
	if (!(dev->flags & IFF_RUNNING))
		return IF_OPER_DOWN;
	if (dev->dormant)
		return IF_OPER_DORMANT;
	return IF_OPER_UP;
}

void dev_update_operstate(net_device_t *dev)
{
	uint8_t op = twpa_default_operstate(dev);

	if (op == __atomic_load_n(&dev->operstate, __ATOMIC_ACQUIRE))
		return;
	if (op == IF_OPER_UP) {
		if (dev->link_mode == IF_LINK_MODE_DORMANT)
			op = IF_OPER_DORMANT;
		else if (dev->link_mode == IF_LINK_MODE_TESTING)
			op = IF_OPER_TESTING;
	}
	__atomic_store_n(&dev->operstate, op, __ATOMIC_RELEASE);
}

void netdev_state_change(net_device_t *dev)
{
	if (dev->reg_state == NETREG_REGISTERED)
		call_netdevice_notifiers(NETDEV_CHANGE, dev);
}

int dev_set_operstate_request(net_device_t *dev, uint8_t transition)
{
	uint8_t cur = __atomic_load_n(&dev->operstate, __ATOMIC_ACQUIRE);
	uint8_t op = cur;

	switch (transition) {
	case IF_OPER_UP:
		if ((cur == IF_OPER_DORMANT || cur == IF_OPER_TESTING ||
		     cur == IF_OPER_UNKNOWN) &&
		    !dev->dormant)
			op = IF_OPER_UP;
		break;
	case IF_OPER_TESTING:
	case IF_OPER_DORMANT:
		if (cur == IF_OPER_UP)
			op = transition;
		break;
	default:
		break;
	}
	if (op == cur)
		return 0;
	__atomic_store_n(&dev->operstate, op, __ATOMIC_RELEASE);
	netdev_state_change(dev);
	return 1;
}

int dev_set_link_mode(net_device_t *dev, uint8_t mode)
{
	if (mode > IF_LINK_MODE_TESTING || dev->link_mode == mode)
		return 0;
	dev->link_mode = mode;
	return 1;
}

unsigned int dev_get_flags(const net_device_t *dev)
{
	unsigned int f = __atomic_load_n(&dev->flags, __ATOMIC_ACQUIRE);
	unsigned int out = f & (IFF_UP | IFF_BROADCAST | IFF_MULTICAST);
	uint8_t op = __atomic_load_n(&dev->operstate, __ATOMIC_ACQUIRE);

	if (f & IFF_UP) {
		if (op == IF_OPER_UP || op == IF_OPER_UNKNOWN)
			out |= IFF_RUNNING;
		if (f & IFF_RUNNING)
			out |= IFF_LOWER_UP;
		if (dev->dormant || op == IF_OPER_DORMANT)
			out |= IFF_DORMANT;
	}
	return out;
}

net_device_t *net_get_loopback(void)
{
	return NULL;
}

net_device_t *dev_get_next(int ifindex)
{
	for (int i = ifindex + 1; i < 256; i++) {
		net_device_t *d = dev_get_by_index(i);

		if (d)
			return d;
	}
	return NULL;
}

net_device_t *dev_get_by_name(const char *name)
{
	for (int i = 1; i < 256; i++) {
		net_device_t *d = dev_get_by_index(i);

		if (!d)
			continue;
		if (!kstrncmp(d->ifname, name, 16))
			return d;
		dev_put(d);
	}
	return NULL;
}

void dev_get_stats64(net_device_t *dev, struct net_device_stats64 *s)
{
	(void)dev;
	kmemset(s, 0, sizeof(*s));
}

void netif_carrier_on(net_device_t *dev)
{
	if (!(dev->flags & IFF_RUNNING))
		dev->carrier_up_count++;
	dev->flags |= IFF_RUNNING;
	dev_update_operstate(dev);
	netdev_state_change(dev);
}

void netif_carrier_off(net_device_t *dev)
{
	if (dev->flags & IFF_RUNNING)
		dev->carrier_down_count++;
	dev->flags &= ~IFF_RUNNING;
	dev_update_operstate(dev);
	netdev_state_change(dev);
}

int netif_carrier_ok(const net_device_t *dev)
{
	return !!(dev->flags & IFF_RUNNING);
}

void netif_dormant_on(net_device_t *dev)
{
	dev->dormant = 1;
	dev_update_operstate(dev);
}

void netif_dormant_off(net_device_t *dev)
{
	dev->dormant = 0;
	dev_update_operstate(dev);
}

void netif_stop_queue(net_device_t *dev)
{
	(void)dev;
}

void netif_wake_queue(net_device_t *dev)
{
	(void)dev;
}

int netif_queue_stopped(const net_device_t *dev)
{
	(void)dev;
	return 0;
}

int dev_mc_snapshot(net_device_t *dev, uint8_t (*out)[6], int max, int *all)
{
	(void)dev;
	(void)out;
	(void)max;
	*all = 0;
	return 0;
}

/* ---- boot and probes ---- */

/* The timer wheel's tick at its real rate (100 Hz): the programs run in
 * real time, so the kernel's timers and delayed work (scan dwell, the
 * authentication and association timeouts, the key handshake's) must too. */
static void twpa_ticker(void *arg)
{
	(void)arg;
	for (;;) {
		msleep(10);
		wl_host_tick(1);
	}
}

/* The stack and two radios: 0 on success, else a line number. */
int twpa_boot(char names[2][16])
{
	int n = 0;

	kshim_init_main();
	h_set_sim_cpu(0);
	workqueue_init();
	if (wl_alloc_init() || wl_sched_init() || wl_rcu_init())
		return __LINE__;
	skb_pool_init();
	if (!sched_add_task(twpa_ticker, NULL, NULL, 0))
		return __LINE__;
	netlink_init();
	if (wl_init_cfg80211() || wl_init_net80211())
		return __LINE__;
	if (wl_init_init_mac80211_hwsim())
		return __LINE__;
	for (int i = 1; i < 64 && n < 2; i++) {
		net_device_t *dev = dev_get_by_index(i);

		if (!dev)
			continue;
		if (dev->ieee80211_ptr) {
			g_dev[n] = dev;
			kmemcpy(names[n], dev->ifname, 16);
			n++;
		}
		dev_put(dev);
	}
	if (n != 2)
		return __LINE__;
	/* the client radio's driver calls are recorded from the start */
	{
		struct ieee80211_sub_if_data *cl =
			IEEE80211_DEV_TO_SUB_IF(g_dev[1]);
		const struct ieee80211_ops *o = cl->local->ops;

		if (!o->add_interface || !o->conf_tx || !o->add_chanctx ||
		    !o->change_chanctx || !o->link_info_changed ||
		    !o->vif_cfg_changed ||
		    !(o->sta_state || (o->sta_add && o->sta_remove)) ||
		    !o->set_key)
			return __LINE__;
		cb_install(cl->local, cl, g_dev[0]->dev_addr);
	}
	return 0;
}

/* The client radio's driver calls: a new window, and whether the
 * connection in it called the driver in the original stack's order (0)
 * or not (-1, the calls printed). */
int twpa_cb_mark(void)
{
	return cb_mark();
}

int twpa_cb_check(void)
{
	return cb_check_connect(0) ? 0 : -1;
}

/* The station `cl' (radio 1's address) at the access point (radio 0):
 * bit 0 associated, bit 1 authorized (the 802.1X port open), bit 2 a
 * pairwise key installed. */
int twpa_ap_station_state(void)
{
	struct ieee80211_sub_if_data *ap;
	struct sta_info *sta;
	int r = 0;

	if (!g_dev[0] || !g_dev[1])
		return -1;
	ap = IEEE80211_DEV_TO_SUB_IF(g_dev[0]);
	rcu_read_lock();
	sta = sta_info_get(ap, g_dev[1]->dev_addr);
	if (sta) {
		if (test_sta_flag(sta, WLAN_STA_ASSOC))
			r |= 1;
		if (test_sta_flag(sta, WLAN_STA_AUTHORIZED))
			r |= 2;
		if (sta->ptk_idx < NUM_DEFAULT_KEYS &&
		    rcu_access_pointer(sta->ptk[sta->ptk_idx]))
			r |= 4;
	}
	rcu_read_unlock();
	return r;
}

/* Frames radio `i' passed up the stack so far. */
uint64_t twpa_rx_count(int i)
{
	return __atomic_load_n(&twpa_rx_frames[i & 1], __ATOMIC_RELAXED);
}

/* An Ethernet frame of `len' bytes from radio `from' to radio `to''s
 * address, through the radio's transmit path (the 802.11 data path with
 * the keys installed). */
int twpa_send_eth(int from, int len)
{
	net_device_t *src = g_dev[from & 1], *dst = g_dev[!(from & 1)];
	sk_buff_t *skb;
	u8 *p;

	if (len < 14 || len > 1514)
		return -EINVAL;
	skb = dev_alloc_skb((unsigned int)len + 128);
	if (!skb)
		return -ENOMEM;
	skb_reserve(skb, 128);
	p = skb_put(skb, (unsigned int)len);
	memset(p, 0x5a, len);
	memcpy(p, dst->dev_addr, ETH_ALEN);
	memcpy(p + 6, src->dev_addr, ETH_ALEN);
	p[12] = 0x08;
	p[13] = 0x00;
	skb->dev = src;
	skb->protocol = ETH_P_IP;
	src->xmit(skb, src);
	return 0;
}

int twpa_warnings(void)
{
	return g_test_warnings;
}

/* /sys/class/ieee80211/<name>/index as the wireless core answers it
 * (wl_sysfs.h; the pseudo file system itself is not built here): the
 * index, or -1. */
int twpa_phy_index(const char *name)
{
	struct wl_sysfs_wiphy w;

	return wl_sysfs_wiphy_by_name(name, &w) ? -1 : w.idx;
}

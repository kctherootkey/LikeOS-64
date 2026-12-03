// LikeOS -- /sys/class/net: one directory per network interface.
//
//   /sys/class/net/<if>/
//       ifindex, iflink, address, broadcast, addr_len, addr_assign_type,
//       type (ARPHRD_*), flags (hex, as SIOCGIFFLAGS), mtu, tx_queue_len,
//       operstate (RFC 2863 name), carrier (EINVAL while down), dormant
//       (EINVAL while down), dev_id, name_assign_type, ifalias, uevent
//       (INTERFACE, IFINDEX, DEVTYPE)
//       statistics/  rx_/tx_ packets, bytes, errors, dropped; multicast,
//                    collisions
//       subsystem    -> /sys/class/net
//   and for a wireless interface
//       phy80211     -> /sys/class/ieee80211/<phy>  (its wiphy)
//       device       -> the PCI function the wiphy sits on
//       wireless/    (marks a wireless interface)
//
// The directory is dynamic: listing and lookup ask the device registry
// what exists now, so an interface that comes, goes or is renamed is
// shown as it is.  Each file names its interface by index and reads it
// afresh (gone meanwhile: ENODEV).  Process context.
//
// Copyright (C) 2026 The LikeOS Project

#include <kernel/net/net.h>
#include <kernel/net/netdevice.h>
#include <kernel/fs/sysfs.h>
#include <kernel/fs/pseudofs.h>
#include <kernel/ke/syscall.h>
#include <kernel/io/console.h>
#include <kernel/mm/memory.h>
#include <kernel/uapi/dirent.h>
#include "wireless/wl_sysfs.h"

static const char *const net_operstates[] = {
	"unknown", "notpresent", "down", "lowerlayerdown",
	"testing", "dormant",	 "up",
};

/* The interface a node names (held), or NULL. */
static net_device_t *ns_dev(struct pfs_node *n)
{
	return dev_get_by_index((int)n->arg2);
}

#define NS_SHOW(fn, body)                                               \
	static long fn(struct pfs_node *n, char *buf, long cap)         \
	{                                                               \
		net_device_t *dev = ns_dev(n);                          \
		long r;                                                 \
                                                                        \
		if (!dev)                                               \
			return -ENODEV;                                 \
		r = (body);                                             \
		dev_put(dev);                                           \
		return r;                                               \
	}

static int ns_type(const net_device_t *dev)
{
	if (dev == net_get_loopback())
		return ARPHRD_LOOPBACK;
	return dev->type ? dev->type : ARPHRD_ETHER;
}

static long ns_mac(char *buf, long cap, const uint8_t *a)
{
	return pfs_printf(buf, cap, 0, "%02x:%02x:%02x:%02x:%02x:%02x\n", a[0],
			  a[1], a[2], a[3], a[4], a[5]);
}

static long ns_carrier(const net_device_t *dev, char *buf, long cap)
{
	if (!(dev_get_flags(dev) & IFF_UP))
		return -EINVAL;
	return pfs_printf(buf, cap, 0, "%d\n", netif_carrier_ok(dev) ? 1 : 0);
}

static long ns_dormant(const net_device_t *dev, char *buf, long cap)
{
	if (!(dev_get_flags(dev) & IFF_UP))
		return -EINVAL;
	return pfs_printf(buf, cap, 0, "%d\n", netif_dormant(dev) ? 1 : 0);
}

static long ns_operstate(const net_device_t *dev, char *buf, long cap)
{
	uint8_t op = __atomic_load_n(&dev->operstate, __ATOMIC_ACQUIRE);

	if (op >= sizeof(net_operstates) / sizeof(net_operstates[0]))
		op = 0;
	/* a device that is down reports down, whatever it last was */
	if (!(dev_get_flags(dev) & IFF_UP) && op != 0)
		op = 2;
	return pfs_printf(buf, cap, 0, "%s\n", net_operstates[op]);
}

static long ns_uevent(const net_device_t *dev, char *buf, long cap)
{
	long pos = pfs_printf(buf, cap, 0, "INTERFACE=%s\nIFINDEX=%d\n",
			      dev->name ? dev->name : dev->ifname,
			      dev->ifindex);

	if (dev->ieee80211_ptr)
		pos = pfs_printf(buf, cap, pos, "DEVTYPE=wlan\n");
	return pos;
}

NS_SHOW(ns_show_ifindex, pfs_printf(buf, cap, 0, "%d\n", dev->ifindex))
NS_SHOW(ns_show_iflink, pfs_printf(buf, cap, 0, "%d\n", dev->ifindex))
NS_SHOW(ns_show_address, ns_mac(buf, cap, dev->mac_addr))
NS_SHOW(ns_show_broadcast, ns_mac(buf, cap, dev->broadcast))
NS_SHOW(ns_show_addr_len, pfs_printf(buf, cap, 0, "%d\n", ETH_ALEN))
NS_SHOW(ns_show_addr_assign, pfs_printf(buf, cap, 0, "0\n"))
NS_SHOW(ns_show_type, pfs_printf(buf, cap, 0, "%d\n", ns_type(dev)))
NS_SHOW(ns_show_flags, pfs_printf(buf, cap, 0, "0x%x\n",
				  dev_get_flags(dev) & 0xFFFFu))
NS_SHOW(ns_show_mtu, pfs_printf(buf, cap, 0, "%u\n", (unsigned)dev->mtu))
NS_SHOW(ns_show_txqlen, pfs_printf(buf, cap, 0, "%u\n",
				   dev->tx_queue_len ? dev->tx_queue_len :
						       NETDEV_TX_QUEUE_LEN))
NS_SHOW(ns_show_operstate, ns_operstate(dev, buf, cap))
NS_SHOW(ns_show_carrier, ns_carrier(dev, buf, cap))
NS_SHOW(ns_show_dormant, ns_dormant(dev, buf, cap))
NS_SHOW(ns_show_dev_id, pfs_printf(buf, cap, 0, "0x0\n"))
NS_SHOW(ns_show_name_assign, pfs_printf(buf, cap, 0, "%u\n",
					dev->name_assign_type))
NS_SHOW(ns_show_ifalias, pfs_printf(buf, cap, 0, "\n"))
NS_SHOW(ns_show_uevent, ns_uevent(dev, buf, cap))

/* statistics/<counter>: arg2 the interface, the node's name the counter */
static long ns_show_stat(struct pfs_node *n, char *buf, long cap)
{
	static const char *const names[] = {
		"rx_packets", "tx_packets", "rx_bytes",	 "tx_bytes",
		"rx_errors",  "tx_errors",  "rx_dropped", "tx_dropped",
		"multicast",  "collisions",
	};
	struct net_device_stats64 st;
	const uint64_t *v = &st.rx_packets;
	net_device_t *dev = ns_dev(n);

	if (!dev)
		return -ENODEV;
	dev_get_stats64(dev, &st);
	dev_put(dev);
	for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++)
		if (!kstrcmp(n->name, names[i]))
			return pfs_printf(buf, cap, 0, "%llu\n",
					  (unsigned long long)v[i]);
	return -ENOENT;
}

static const char *const ns_stat_names[] = {
	"collisions", "multicast",  "rx_bytes",	 "rx_dropped", "rx_errors",
	"rx_packets", "tx_bytes",   "tx_dropped", "tx_errors",  "tx_packets",
};
#define NS_NSTATS (sizeof(ns_stat_names) / sizeof(ns_stat_names[0]))

static int ns_stats_list(struct pfs_node *dir, unsigned *cursor, char *name,
			 long cap, int *type)
{
	(void)dir;
	if (*cursor >= NS_NSTATS)
		return 0;
	ksnprintf(name, (size_t)cap, "%s", ns_stat_names[*cursor]);
	*type = DT_REG;
	(*cursor)++;
	return 1;
}

static struct pfs_node *ns_stats_lookup(struct pfs_node *dir, const char *name)
{
	struct pfs_node *n;
	net_device_t *dev;

	for (unsigned i = 0; i < NS_NSTATS; i++) {
		if (kstrcmp(name, ns_stat_names[i]))
			continue;
		dev = ns_dev(dir);
		if (!dev)
			return NULL;
		dev_put(dev);
		n = pfs_node_new(dir->fs, dir, name, PFS_FILE);
		if (!n)
			return NULL;
		n->arg2 = dir->arg2;
		n->show = ns_show_stat;
		return n;
	}
	return NULL;
}

static int ns_empty_list(struct pfs_node *dir, unsigned *cursor, char *name,
			 long cap, int *type)
{
	(void)dir;
	(void)cursor;
	(void)name;
	(void)cap;
	(void)type;
	return 0;
}

static struct pfs_node *ns_empty_lookup(struct pfs_node *dir, const char *name)
{
	(void)dir;
	(void)name;
	return NULL;
}

/* the entries of an interface's directory */
enum { NS_FILE, NS_STATS, NS_SUBSYSTEM, NS_PHY80211, NS_DEVICE, NS_WIRELESS };

static const struct {
	const char *name;
	int kind;
	pfs_show_t show;
} ns_tab[] = {
	{ "addr_assign_type", NS_FILE, ns_show_addr_assign },
	{ "addr_len", NS_FILE, ns_show_addr_len },
	{ "address", NS_FILE, ns_show_address },
	{ "broadcast", NS_FILE, ns_show_broadcast },
	{ "carrier", NS_FILE, ns_show_carrier },
	{ "dev_id", NS_FILE, ns_show_dev_id },
	{ "device", NS_DEVICE, NULL },
	{ "dormant", NS_FILE, ns_show_dormant },
	{ "flags", NS_FILE, ns_show_flags },
	{ "ifalias", NS_FILE, ns_show_ifalias },
	{ "ifindex", NS_FILE, ns_show_ifindex },
	{ "iflink", NS_FILE, ns_show_iflink },
	{ "mtu", NS_FILE, ns_show_mtu },
	{ "name_assign_type", NS_FILE, ns_show_name_assign },
	{ "operstate", NS_FILE, ns_show_operstate },
	{ "phy80211", NS_PHY80211, NULL },
	{ "statistics", NS_STATS, NULL },
	{ "subsystem", NS_SUBSYSTEM, NULL },
	{ "tx_queue_len", NS_FILE, ns_show_txqlen },
	{ "type", NS_FILE, ns_show_type },
	{ "uevent", NS_FILE, ns_show_uevent },
	{ "wireless", NS_WIRELESS, NULL },
};
#define NS_N (sizeof(ns_tab) / sizeof(ns_tab[0]))

/* The PCI function behind an interface: a wired device's own (set by its
 * driver), a wireless interface's wiphy's.  NULL for a virtual device.
 * *w is filled for a wireless interface. */
static const pci_device_t *ns_parent_pci(int ifindex, struct wl_sysfs_wiphy *w)
{
	net_device_t *dev = dev_get_by_index(ifindex);
	const pci_device_t *pci = NULL;

	if (dev) {
		pci = dev->pci_parent;
		dev_put(dev);
	}
	if (!wl_sysfs_netdev_wiphy(ifindex, w) && w->pci)
		pci = w->pci;
	return pci;
}

/* Is entry `i' there for the interface (the wireless ones only for a
 * wireless interface, `device' only when the interface or its wiphy
 * sits on a PCI function)?  *w filled for the wireless entries. */
static int ns_present(int ifindex, unsigned i, struct wl_sysfs_wiphy *w)
{
	switch (ns_tab[i].kind) {
	case NS_PHY80211:
	case NS_WIRELESS:
		return !wl_sysfs_netdev_wiphy(ifindex, w);
	case NS_DEVICE:
		return ns_parent_pci(ifindex, w) != NULL;
	default:
		return 1;
	}
}

static int ns_dir_list(struct pfs_node *dir, unsigned *cursor, char *name,
		       long cap, int *type)
{
	struct wl_sysfs_wiphy w;

	for (unsigned i = *cursor; i < NS_N; i++) {
		if (!ns_present((int)dir->arg2, i, &w))
			continue;
		ksnprintf(name, (size_t)cap, "%s", ns_tab[i].name);
		*type = ns_tab[i].kind == NS_FILE ? DT_REG :
			ns_tab[i].kind == NS_STATS ||
					ns_tab[i].kind == NS_WIRELESS ?
						    DT_DIR :
						    DT_LNK;
		*cursor = i + 1;
		return 1;
	}
	return 0;
}

static struct pfs_node *ns_dir_lookup(struct pfs_node *dir, const char *name)
{
	struct wl_sysfs_wiphy w;
	struct pfs_node *n = NULL;
	net_device_t *dev;

	for (unsigned i = 0; i < NS_N; i++) {
		if (kstrcmp(name, ns_tab[i].name))
			continue;
		dev = ns_dev(dir);
		if (!dev)
			return NULL;
		dev_put(dev);
		if (!ns_present((int)dir->arg2, i, &w))
			return NULL;
		switch (ns_tab[i].kind) {
		case NS_FILE:
			n = pfs_node_new(dir->fs, dir, name, PFS_FILE);
			if (n)
				n->show = ns_tab[i].show;
			break;
		case NS_STATS:
			n = pfs_node_new(dir->fs, dir, name, PFS_DIR);
			if (n)
				pfs_set_dynamic(n, ns_stats_list,
						ns_stats_lookup);
			break;
		case NS_WIRELESS:
			n = pfs_node_new(dir->fs, dir, name, PFS_DIR);
			if (n)
				pfs_set_dynamic(n, ns_empty_list,
						ns_empty_lookup);
			break;
		case NS_SUBSYSTEM:
			n = pfs_node_new(dir->fs, dir, name, PFS_LINK);
			if (n)
				ksnprintf(n->link, sizeof(n->link),
					  "/sys/class/net");
			break;
		case NS_PHY80211:
			n = pfs_node_new(dir->fs, dir, name, PFS_LINK);
			if (n)
				ksnprintf(n->link, sizeof(n->link),
					  "/sys/class/ieee80211/%s", w.name);
			break;
		case NS_DEVICE: {
			const pci_device_t *pci =
				ns_parent_pci((int)dir->arg2, &w);

			if (!pci)
				break;
			n = pfs_node_new(dir->fs, dir, name, PFS_LINK);
			if (n)
				sysfs_pci_path(pci, n->link, sizeof(n->link));
			break;
		}
		}
		if (n)
			n->arg2 = dir->arg2;
		return n;
	}
	return NULL;
}

/* /sys/class/net: the loopback device (key 0), then the registry's slots
 * (key slot + 1). */
static int ns_class_list(struct pfs_node *dir, unsigned *cursor, char *name,
			 long cap, int *type)
{
	(void)dir;
	if (*cursor == 0) {
		net_device_t *lo = net_get_loopback();

		*cursor = 1;
		if (lo) {
			ksnprintf(name, (size_t)cap, "%s", lo->name ? lo->name : lo->ifname);
			*type = DT_DIR;
			return 1;
		}
	}
	for (unsigned slot = *cursor - 1; slot < NET_MAX_DEVICES; slot++) {
		net_device_t *d = dev_get_slot((int)slot);

		if (!d)
			continue;
		ksnprintf(name, (size_t)cap, "%s", d->name ? d->name : d->ifname);
		dev_put(d);
		*type = DT_DIR;
		*cursor = slot + 2;
		return 1;
	}
	return 0;
}

static struct pfs_node *ns_class_lookup(struct pfs_node *dir, const char *name)
{
	net_device_t *dev = dev_get_by_name(name);
	struct pfs_node *n;

	if (!dev)
		return NULL;
	n = pfs_node_new(dir->fs, dir, name, PFS_DIR);
	if (n) {
		n->arg2 = (uint64_t)dev->ifindex;
		pfs_set_dynamic(n, ns_dir_list, ns_dir_lookup);
	}
	dev_put(dev);
	return n;
}

void net_sysfs_init(void)
{
	struct pfs_node t;

	mm_memset(&t, 0, sizeof(t));
	t.list = ns_class_list;
	t.lookup = ns_class_lookup;
	if (!sysfs_add_node("class/net", PFS_DIR, &t))
		kprintf("net: no /sys/class/net\n");
}

// LikeOS — rtnetlink: links, IPv4 addresses and IPv4 routes over netlink
//
// See rtnetlink.h for the messages.  Requests run in the sender's context
// (netlink_rcv_skb); changes take the rtnl lock, lookups hold the device
// (dev_get_by_*).  Dumps walk the interfaces in ifindex order, resumable
// by the last index dumped (cb->args[0]), each device held while its
// message is built.  Events are built and multicast from the netdevice
// notifier (process or softirq context), only when the group has a
// listener.
//
// Copyright (C) 2026 The LikeOS Project

#include <kernel/net/netlink/rtnetlink.h>
#include <kernel/net/net.h>
#include <kernel/net/netdevice.h>
#include <kernel/net/fib.h>
#include <kernel/net/ip.h>
#include <kernel/ke/mutex.h>
#include <kernel/mm/memory.h>
#include <kernel/io/console.h>
#include <kernel/uapi/bug.h>

#define RTNL_MAX_ADDR_LEN 32 // MAX_ADDR_LEN
#define RTNL_IFALIASZ 256

static struct netlink_ksock *rtnl;

struct netlink_ksock *rtnl_ksock(void)
{
	return rtnl;
}

static const struct nla_policy ifla_policy[IFLA_MAX + 1] = {
	[IFLA_UNSPEC] = { .strict_start_type = IFLA_DPLL_PIN },
	[IFLA_IFNAME] = { .type = NLA_STRING, .len = NETDEV_NAME_SIZE - 1 },
	[IFLA_ADDRESS] = { .type = NLA_BINARY, .len = RTNL_MAX_ADDR_LEN },
	[IFLA_BROADCAST] = { .type = NLA_BINARY, .len = RTNL_MAX_ADDR_LEN },
	[IFLA_MAP] = { .len = sizeof(struct rtnl_link_ifmap) },
	[IFLA_MTU] = { .type = NLA_U32 },
	[IFLA_LINK] = { .type = NLA_U32 },
	[IFLA_MASTER] = { .type = NLA_U32 },
	[IFLA_CARRIER] = { .type = NLA_U8 },
	[IFLA_TXQLEN] = { .type = NLA_U32 },
	[IFLA_WEIGHT] = { .type = NLA_U32 },
	[IFLA_OPERSTATE] = { .type = NLA_U8 },
	[IFLA_LINKMODE] = { .type = NLA_U8 },
	[IFLA_LINKINFO] = { .type = NLA_NESTED },
	[IFLA_NET_NS_PID] = { .type = NLA_U32 },
	[IFLA_NET_NS_FD] = { .type = NLA_U32 },
	[IFLA_IFALIAS] = { .type = NLA_STRING, .len = RTNL_IFALIASZ - 1 },
	[IFLA_VFINFO_LIST] = { .type = NLA_NESTED },
	[IFLA_VF_PORTS] = { .type = NLA_NESTED },
	[IFLA_PORT_SELF] = { .type = NLA_NESTED },
	[IFLA_AF_SPEC] = { .type = NLA_NESTED },
	[IFLA_EXT_MASK] = { .type = NLA_U32 },
	[IFLA_PROMISCUITY] = { .type = NLA_U32 },
	[IFLA_NUM_TX_QUEUES] = { .type = NLA_U32 },
	[IFLA_NUM_RX_QUEUES] = { .type = NLA_U32 },
	[IFLA_GSO_MAX_SEGS] = { .type = NLA_U32 },
	[IFLA_GSO_MAX_SIZE] = { .type = NLA_U32 },
	[IFLA_PHYS_PORT_ID] = { .type = NLA_BINARY, .len = 32 },
	[IFLA_CARRIER_CHANGES] = { .type = NLA_U32 },
	[IFLA_PHYS_SWITCH_ID] = { .type = NLA_BINARY, .len = 32 },
	[IFLA_LINK_NETNSID] = { .type = NLA_S32 },
	[IFLA_PROTO_DOWN] = { .type = NLA_U8 },
	[IFLA_XDP] = { .type = NLA_NESTED },
	[IFLA_EVENT] = { .type = NLA_U32 },
	[IFLA_GROUP] = { .type = NLA_U32 },
	[IFLA_TARGET_NETNSID] = { .type = NLA_S32 },
	[IFLA_CARRIER_UP_COUNT] = { .type = NLA_U32 },
	[IFLA_CARRIER_DOWN_COUNT] = { .type = NLA_U32 },
	[IFLA_MIN_MTU] = { .type = NLA_U32 },
	[IFLA_MAX_MTU] = { .type = NLA_U32 },
	[IFLA_PROP_LIST] = { .type = NLA_NESTED },
	[IFLA_ALT_IFNAME] = { .type = NLA_STRING, .len = 127 },
	[IFLA_PERM_ADDRESS] = NLA_POLICY_REJECT_MSG(
		"setting the permanent address is not supported"),
	[IFLA_PROTO_DOWN_REASON] = { .type = NLA_NESTED },
	[IFLA_NEW_IFINDEX] = NLA_POLICY_MIN(NLA_S32, 1),
	[IFLA_PARENT_DEV_NAME] = { .type = NLA_NUL_STRING },
	[IFLA_GRO_MAX_SIZE] = { .type = NLA_U32 },
	[IFLA_TSO_MAX_SIZE] = { .type = NLA_REJECT },
	[IFLA_TSO_MAX_SEGS] = { .type = NLA_REJECT },
	[IFLA_ALLMULTI] = { .type = NLA_REJECT },
	[IFLA_GSO_IPV4_MAX_SIZE] = NLA_POLICY_MIN(NLA_U32, 1),
	[IFLA_GRO_IPV4_MAX_SIZE] = NLA_POLICY_MIN(NLA_U32, 1),
	[IFLA_HEADROOM] = { .type = NLA_REJECT },
	[IFLA_TAILROOM] = { .type = NLA_REJECT },
};

static const struct nla_policy ifa_policy[IFA_MAX + 1] = {
	[IFA_ADDRESS] = { .type = NLA_U32 },
	[IFA_LOCAL] = { .type = NLA_U32 },
	[IFA_LABEL] = { .type = NLA_STRING, .len = NETDEV_NAME_SIZE - 1 },
	[IFA_BROADCAST] = { .type = NLA_U32 },
	[IFA_CACHEINFO] = { .len = sizeof(struct ifa_cacheinfo) },
	[IFA_FLAGS] = { .type = NLA_U32 },
	[IFA_RT_PRIORITY] = { .type = NLA_U32 },
	[IFA_TARGET_NETNSID] = { .type = NLA_S32 },
	[IFA_PROTO] = { .type = NLA_U8 },
};

static const struct nla_policy rtm_policy[RTA_MAX + 1] = {
	[RTA_UNSPEC] = { .strict_start_type = RTA_DPORT + 1 },
	[RTA_DST] = { .type = NLA_U32 },
	[RTA_SRC] = { .type = NLA_U32 },
	[RTA_IIF] = { .type = NLA_U32 },
	[RTA_OIF] = { .type = NLA_U32 },
	[RTA_GATEWAY] = { .type = NLA_U32 },
	[RTA_PRIORITY] = { .type = NLA_U32 },
	[RTA_PREFSRC] = { .type = NLA_U32 },
	[RTA_METRICS] = { .type = NLA_NESTED },
	[RTA_MULTIPATH] = { .len = 8 }, // struct rtnexthop
	[RTA_FLOW] = { .type = NLA_U32 },
	[RTA_TABLE] = { .type = NLA_U32 },
	[RTA_MARK] = { .type = NLA_U32 },
	[RTA_UID] = { .type = NLA_U32 },
	[RTA_IP_PROTO] = { .type = NLA_U8 },
	[RTA_SPORT] = { .type = NLA_U16 },
	[RTA_DPORT] = { .type = NLA_U16 },
	[RTA_NH_ID] = { .type = NLA_U32 },
};

static uint32_t rtnl_htonl(uint32_t x)
{
	return net_htonl(x);
}

static int mask_plen(uint32_t mask)
{
	int n = 0;

	while (mask & 0x80000000u) {
		n++;
		mask <<= 1;
	}
	return n;
}

static uint32_t plen_mask(int plen)
{
	return plen <= 0 ? 0 : plen >= 32 ? 0xFFFFFFFFu :
					    0xFFFFFFFFu << (32 - plen);
}

/* ===========================================================================
 * Links
 * ======================================================================== */

static unsigned int rtnl_if_flags(const net_device_t *dev)
{
	unsigned int f = dev_get_flags(dev);

	if (dev == net_get_loopback())
		f = (f & ~(unsigned int)(IFF_BROADCAST | IFF_MULTICAST)) |
		    IFF_LOOPBACK;
	return f;
}

static int if_nlmsg_size(void)
{
	return NLMSG_ALIGN(sizeof(struct ifinfomsg)) +
	       nla_total_size(NETDEV_NAME_SIZE) + // IFLA_IFNAME
	       nla_total_size(RTNL_IFALIASZ) + // spare
	       nla_total_size(sizeof(struct rtnl_link_ifmap)) +
	       nla_total_size(sizeof(struct rtnl_link_stats)) +
	       nla_total_size_64bit(sizeof(struct rtnl_link_stats64)) +
	       3 * nla_total_size(RTNL_MAX_ADDR_LEN) + // addresses
	       nla_total_size(16) + // IFLA_QDISC
	       20 * nla_total_size(4); // the u8/u32 attributes
}

static int rtnl_fill_ifinfo(sk_buff_t *skb, net_device_t *dev, int type,
			    uint32_t pid, uint32_t seq, unsigned int change,
			    int flags, uint32_t ext_filter_mask)
{
	struct nlmsghdr *nlh;
	struct ifinfomsg *ifm;
	int lo = dev == net_get_loopback();
	uint8_t zero[6] = { 0 };
	uint8_t op;

	nlh = nlmsg_put(skb, pid, seq, type, sizeof(*ifm), flags);
	if (!nlh)
		return -EMSGSIZE;
	ifm = (struct ifinfomsg *)nlmsg_data(nlh);
	ifm->ifi_family = 0; // AF_UNSPEC
	ifm->__ifi_pad = 0;
	ifm->ifi_type = lo ? ARPHRD_LOOPBACK :
			     (dev->type ? dev->type : ARPHRD_ETHER);
	ifm->ifi_index = dev->ifindex;
	ifm->ifi_flags = rtnl_if_flags(dev);
	ifm->ifi_change = change;

	op = netif_running(dev) ?
		     __atomic_load_n(&dev->operstate, __ATOMIC_ACQUIRE) :
		     IF_OPER_DOWN;
	if (nla_put_string(skb, IFLA_IFNAME, dev->name))
		goto nla_put_failure;
	if (ext_filter_mask & RTEXT_FILTER_NAME_ONLY)
		goto done;
	if (nla_put_u32(skb, IFLA_TXQLEN, dev->tx_queue_len) ||
	    nla_put_u8(skb, IFLA_OPERSTATE, op) ||
	    nla_put_u8(skb, IFLA_LINKMODE, dev->link_mode) ||
	    nla_put_u32(skb, IFLA_MTU, dev->mtu) ||
	    nla_put_u32(skb, IFLA_MIN_MTU, lo ? 68 : dev->min_mtu) ||
	    nla_put_u32(skb, IFLA_MAX_MTU, lo ? 65535 : dev->max_mtu) ||
	    nla_put_u32(skb, IFLA_GROUP, 0) ||
	    nla_put_u32(skb, IFLA_PROMISCUITY, (uint32_t)dev->promiscuity) ||
	    nla_put_u32(skb, IFLA_ALLMULTI, (uint32_t)dev->allmulti) ||
	    nla_put_u32(skb, IFLA_NUM_TX_QUEUES, 1) ||
	    nla_put_u32(skb, IFLA_NUM_RX_QUEUES, 1) ||
	    nla_put_u32(skb, IFLA_GSO_MAX_SEGS, 65535) ||
	    nla_put_u32(skb, IFLA_GSO_MAX_SIZE, 65536) ||
	    nla_put_u8(skb, IFLA_CARRIER, netif_carrier_ok(dev) ? 1 : 0) ||
	    nla_put_u32(skb, IFLA_CARRIER_CHANGES,
			dev->carrier_up_count + dev->carrier_down_count) ||
	    nla_put_u32(skb, IFLA_CARRIER_UP_COUNT, dev->carrier_up_count) ||
	    nla_put_u32(skb, IFLA_CARRIER_DOWN_COUNT,
			dev->carrier_down_count) ||
	    nla_put_u8(skb, IFLA_PROTO_DOWN, 0) ||
	    nla_put_string(skb, IFLA_QDISC,
			   (dev->priv_flags & IFF_NO_QUEUE) ? "noqueue" :
							      "pfifo_fast"))
		goto nla_put_failure;
	{
		struct rtnl_link_ifmap map;

		mm_memset(&map, 0, sizeof(map));
		if (nla_put_64bit(skb, IFLA_MAP, sizeof(map), &map, IFLA_PAD))
			goto nla_put_failure;
	}
	if (nla_put(skb, IFLA_ADDRESS, ETH_ALEN, lo ? zero : dev->mac_addr) ||
	    nla_put(skb, IFLA_BROADCAST, ETH_ALEN,
		    lo ? zero : dev->broadcast))
		goto nla_put_failure;
	if (!lo) {
		int z = 1;

		for (int i = 0; i < ETH_ALEN; i++)
			z &= dev->perm_addr[i] == 0;
		if (!z && nla_put(skb, IFLA_PERM_ADDRESS, ETH_ALEN,
				  dev->perm_addr))
			goto nla_put_failure;
	}
	if (!(ext_filter_mask & RTEXT_FILTER_SKIP_STATS)) {
		struct net_device_stats64 st;
		struct rtnl_link_stats64 s64;
		struct rtnl_link_stats s32;

		dev_get_stats64(dev, &st);
		mm_memset(&s64, 0, sizeof(s64));
		s64.rx_packets = st.rx_packets;
		s64.tx_packets = st.tx_packets;
		s64.rx_bytes = st.rx_bytes;
		s64.tx_bytes = st.tx_bytes;
		s64.rx_errors = st.rx_errors;
		s64.tx_errors = st.tx_errors;
		s64.rx_dropped = st.rx_dropped;
		s64.tx_dropped = st.tx_dropped;
		s64.multicast = st.multicast;
		s64.collisions = st.collisions;
		s64.rx_length_errors = st.rx_length_errors;
		s64.rx_over_errors = st.rx_over_errors;
		s64.rx_crc_errors = st.rx_crc_errors;
		s64.rx_frame_errors = st.rx_frame_errors;
		s64.rx_fifo_errors = st.rx_fifo_errors;
		s64.rx_missed_errors = st.rx_missed_errors;
		s64.tx_aborted_errors = st.tx_aborted_errors;
		s64.tx_carrier_errors = st.tx_carrier_errors;
		s64.tx_fifo_errors = st.tx_fifo_errors;
		mm_memset(&s32, 0, sizeof(s32));
		s32.rx_packets = (uint32_t)s64.rx_packets;
		s32.tx_packets = (uint32_t)s64.tx_packets;
		s32.rx_bytes = (uint32_t)s64.rx_bytes;
		s32.tx_bytes = (uint32_t)s64.tx_bytes;
		s32.rx_errors = (uint32_t)s64.rx_errors;
		s32.tx_errors = (uint32_t)s64.tx_errors;
		s32.rx_dropped = (uint32_t)s64.rx_dropped;
		s32.tx_dropped = (uint32_t)s64.tx_dropped;
		s32.multicast = (uint32_t)s64.multicast;
		s32.collisions = (uint32_t)s64.collisions;
		s32.rx_length_errors = (uint32_t)s64.rx_length_errors;
		s32.rx_over_errors = (uint32_t)s64.rx_over_errors;
		s32.rx_crc_errors = (uint32_t)s64.rx_crc_errors;
		s32.rx_frame_errors = (uint32_t)s64.rx_frame_errors;
		s32.rx_fifo_errors = (uint32_t)s64.rx_fifo_errors;
		s32.rx_missed_errors = (uint32_t)s64.rx_missed_errors;
		s32.tx_aborted_errors = (uint32_t)s64.tx_aborted_errors;
		s32.tx_carrier_errors = (uint32_t)s64.tx_carrier_errors;
		s32.tx_fifo_errors = (uint32_t)s64.tx_fifo_errors;
		if (nla_put_64bit(skb, IFLA_STATS64, sizeof(s64), &s64,
				  IFLA_PAD) ||
		    nla_put(skb, IFLA_STATS, sizeof(s32), &s32))
			goto nla_put_failure;
	}
done:
	nlmsg_end(skb, nlh);
	return 0;

nla_put_failure:
	nlmsg_cancel(skb, nlh);
	return -EMSGSIZE;
}

/* A link event to RTNLGRP_LINK (any context but hard IRQ). */
static void rtmsg_ifinfo(int type, net_device_t *dev, unsigned int change)
{
	sk_buff_t *skb;

	if (!rtnl || !netlink_has_listeners(rtnl, RTNLGRP_LINK))
		return;
	skb = nlmsg_new((size_t)if_nlmsg_size(), 0);
	if (!skb) {
		netlink_set_err(rtnl, 0, RTNLGRP_LINK, ENOBUFS);
		return;
	}
	if (rtnl_fill_ifinfo(skb, dev, type, 0, 0, change, 0, 0) < 0) {
		WARN_ON_ONCE(1); // if_nlmsg_size() too small
		nlmsg_free(skb);
		return;
	}
	(void)nlmsg_multicast(rtnl, skb, 0, RTNLGRP_LINK, 0);
}

/* The request's device: ifi_index when set, else IFLA_IFNAME.  Held. */
static net_device_t *rtnl_dev_get(const struct ifinfomsg *ifm,
				  struct nlattr **tb)
{
	if (ifm->ifi_index > 0)
		return dev_get_by_index(ifm->ifi_index);
	if (tb[IFLA_IFNAME]) {
		char name[NETDEV_NAME_SIZE];

		nla_strscpy(name, tb[IFLA_IFNAME], sizeof(name));
		return dev_get_by_name(name);
	}
	return NULL;
}

static int rtnl_valid_getlink_req(sk_buff_t *skb, const struct nlmsghdr *nlh,
				  struct nlattr **tb,
				  struct netlink_ext_ack *extack)
{
	const struct ifinfomsg *ifm;
	int strict = netlink_strict_get_check(skb), err;

	if (nlh->nlmsg_len < (uint32_t)nlmsg_msg_size(sizeof(*ifm))) {
		NL_SET_ERR_MSG(extack, "Invalid header for get link");
		return -EINVAL;
	}
	ifm = (const struct ifinfomsg *)nlmsg_data(nlh);
	if (strict && (ifm->__ifi_pad || ifm->ifi_type || ifm->ifi_flags ||
		       ifm->ifi_change)) {
		NL_SET_ERR_MSG(extack, "Invalid values in header for get link request");
		return -EINVAL;
	}
	if (!strict)
		return nlmsg_parse_deprecated(nlh, sizeof(*ifm), tb, IFLA_MAX,
					      ifla_policy, extack);
	err = nlmsg_parse_deprecated_strict(nlh, sizeof(*ifm), tb, IFLA_MAX,
					    ifla_policy, extack);
	if (err)
		return err;
	for (int i = 0; i <= IFLA_MAX; i++) {
		if (!tb[i])
			continue;
		switch (i) {
		case IFLA_IFNAME:
		case IFLA_ALT_IFNAME:
		case IFLA_EXT_MASK:
		case IFLA_TARGET_NETNSID:
			break;
		default:
			NL_SET_ERR_MSG(extack, "Unsupported attribute in get link request");
			return -EINVAL;
		}
	}
	return 0;
}

static int rtnl_getlink(sk_buff_t *skb, struct nlmsghdr *nlh,
			struct netlink_ext_ack *extack)
{
	struct nlattr *tb[IFLA_MAX + 1];
	const struct ifinfomsg *ifm;
	uint32_t ext_filter_mask = 0;
	net_device_t *dev;
	sk_buff_t *nskb;
	int err;

	err = rtnl_valid_getlink_req(skb, nlh, tb, extack);
	if (err < 0)
		return err;
	ifm = (const struct ifinfomsg *)nlmsg_data(nlh);
	if (tb[IFLA_EXT_MASK])
		ext_filter_mask = nla_get_u32(tb[IFLA_EXT_MASK]);
	if (ifm->ifi_index <= 0 && !tb[IFLA_IFNAME]) {
		NL_SET_ERR_MSG(extack, "no device given");
		return -EINVAL;
	}
	dev = rtnl_dev_get(ifm, tb);
	if (!dev)
		return -ENODEV;
	nskb = nlmsg_new((size_t)if_nlmsg_size(), 0);
	if (!nskb) {
		dev_put(dev);
		return -ENOBUFS;
	}
	err = rtnl_fill_ifinfo(nskb, dev, RTM_NEWLINK,
			       NETLINK_CB(skb).portid, nlh->nlmsg_seq, 0, 0,
			       ext_filter_mask);
	dev_put(dev);
	if (err < 0) {
		nlmsg_free(nskb);
		return err;
	}
	return nlmsg_unicast(rtnl, nskb, NETLINK_CB(skb).portid);
}

/* A link dump request: strict when the requester asked for strict
 * checking (only the header and a few filter attributes). */
static int rtnl_valid_dump_ifinfo_req(const struct nlmsghdr *nlh, int strict,
				      struct nlattr **tb,
				      struct netlink_ext_ack *extack)
{
	if (strict) {
		const struct ifinfomsg *ifm;
		int err;

		if (nlh->nlmsg_len < (uint32_t)nlmsg_msg_size(sizeof(*ifm))) {
			NL_SET_ERR_MSG(extack, "Invalid header for link dump");
			return -EINVAL;
		}
		ifm = (const struct ifinfomsg *)nlmsg_data(nlh);
		if (ifm->__ifi_pad || ifm->ifi_type || ifm->ifi_flags ||
		    ifm->ifi_change) {
			NL_SET_ERR_MSG(extack, "Invalid values in header for link dump request");
			return -EINVAL;
		}
		if (ifm->ifi_index) {
			NL_SET_ERR_MSG(extack, "Filter by device index not supported for link dumps");
			return -EINVAL;
		}
		err = nlmsg_parse_deprecated_strict(nlh, sizeof(*ifm), tb,
						    IFLA_MAX, ifla_policy,
						    extack);
		if (err < 0)
			return err;
		for (int i = 0; i <= IFLA_MAX; i++) {
			if (!tb[i])
				continue;
			switch (i) {
			case IFLA_TARGET_NETNSID:
			case IFLA_EXT_MASK:
			case IFLA_MASTER:
			case IFLA_LINKINFO:
				break;
			default:
				NL_SET_ERR_MSG(extack, "Unsupported attribute in link dump request");
				return -EINVAL;
			}
		}
		return 0;
	}
	{
		int hdrlen = nlmsg_len(nlh) < (int)sizeof(struct ifinfomsg) ?
				     (int)sizeof(struct rtgenmsg) :
				     (int)sizeof(struct ifinfomsg);

		return nlmsg_parse_deprecated(nlh, hdrlen, tb, IFLA_MAX,
					      ifla_policy, extack);
	}
}

static int rtnl_dump_ifinfo(sk_buff_t *skb, struct netlink_callback *cb)
{
	struct nlattr *tb[IFLA_MAX + 1];
	uint32_t ext_filter_mask = 0;
	int last = (int)cb->args[0];
	net_device_t *dev;
	int err;

	err = rtnl_valid_dump_ifinfo_req(cb->nlh, cb->strict_check, tb,
					 cb->extack);
	if (err < 0) {
		if (cb->strict_check)
			return err;
		mm_memset(tb, 0, sizeof(tb)); // liberal: dump anyway
	}
	if (tb[IFLA_EXT_MASK])
		ext_filter_mask = nla_get_u32(tb[IFLA_EXT_MASK]);
	while ((dev = dev_get_next(last)) != NULL) {
		err = rtnl_fill_ifinfo(skb, dev, RTM_NEWLINK,
				       NETLINK_CB(cb->skb).portid,
				       cb->nlh->nlmsg_seq, 0, NLM_F_MULTI,
				       ext_filter_mask);
		if (err < 0) {
			dev_put(dev);
			if (!skb->len)
				return err;
			break;
		}
		last = dev->ifindex;
		dev_put(dev);
	}
	cb->args[0] = last;
	return (int)skb->len;
}

static unsigned int rtnl_dev_combine_flags(const net_device_t *dev,
					   const struct ifinfomsg *ifm)
{
	unsigned int flags = ifm->ifi_flags;

	// what is not in ifi_change stays as it is
	if (ifm->ifi_change)
		flags = (flags & ifm->ifi_change) |
			(rtnl_if_flags(dev) & ~ifm->ifi_change);
	return flags;
}

/* Apply a link request.  Rtnl held.  0 or -errno (what was applied before
 * an error stays, as everywhere). */
static int do_setlink(net_device_t *dev, const struct ifinfomsg *ifm,
		      struct nlattr **tb, struct netlink_ext_ack *extack)
{
	int notify = 0, err;

	if (tb[IFLA_NET_NS_PID] || tb[IFLA_NET_NS_FD] ||
	    tb[IFLA_TARGET_NETNSID]) {
		NL_SET_ERR_MSG(extack, "network namespaces are not supported");
		return -EOPNOTSUPP;
	}
	if (tb[IFLA_MAP] || tb[IFLA_VFINFO_LIST] || tb[IFLA_VF_PORTS] ||
	    tb[IFLA_PORT_SELF] || tb[IFLA_XDP] || tb[IFLA_MASTER] ||
	    tb[IFLA_LINKINFO] || tb[IFLA_PROP_LIST] ||
	    tb[IFLA_PROTO_DOWN_REASON]) {
		NL_SET_ERR_MSG(extack, "attribute not supported for this device");
		return -EOPNOTSUPP;
	}
	if (tb[IFLA_AF_SPEC]) {
		NL_SET_ERR_MSG_ATTR(extack, tb[IFLA_AF_SPEC],
				    "no address family settings here");
		return -EAFNOSUPPORT;
	}
	if (tb[IFLA_CARRIER]) {
		NL_SET_ERR_MSG(extack, "the carrier is the driver's");
		return -EOPNOTSUPP;
	}
	if (tb[IFLA_PROTO_DOWN] && nla_get_u8(tb[IFLA_PROTO_DOWN])) {
		NL_SET_ERR_MSG(extack, "protodown is not supported");
		return -EOPNOTSUPP;
	}
	if (tb[IFLA_ADDRESS]) {
		if (nla_len(tb[IFLA_ADDRESS]) < ETH_ALEN) {
			NL_SET_ERR_MSG_ATTR(extack, tb[IFLA_ADDRESS],
					    "address too short");
			return -EINVAL;
		}
		err = dev_set_mac_address(dev,
					  (const uint8_t *)nla_data(tb[IFLA_ADDRESS]));
		if (err)
			return err;
	}
	if (tb[IFLA_MTU]) {
		err = dev_set_mtu(dev, (int)nla_get_u32(tb[IFLA_MTU]));
		if (err) {
			NL_SET_ERR_MSG_ATTR(extack, tb[IFLA_MTU],
					    "MTU out of range for this device");
			return err;
		}
	}
	if (tb[IFLA_GROUP] && nla_get_u32(tb[IFLA_GROUP]) != 0) {
		NL_SET_ERR_MSG(extack, "device groups are not supported");
		return -EOPNOTSUPP;
	}
	/* A name with ifi_index given is a rename; without, it named the
	 * device. */
	if (ifm->ifi_index > 0 && tb[IFLA_IFNAME]) {
		char name[NETDEV_NAME_SIZE];

		nla_strscpy(name, tb[IFLA_IFNAME], sizeof(name));
		err = dev_change_name(dev, name);
		if (err)
			return err;
	}
	if (tb[IFLA_BROADCAST]) {
		if (nla_len(tb[IFLA_BROADCAST]) < ETH_ALEN)
			return -EINVAL;
		mm_memcpy(dev->broadcast, nla_data(tb[IFLA_BROADCAST]),
			  ETH_ALEN);
		call_netdevice_notifiers(NETDEV_CHANGEHWADDR, dev);
	}
	if (ifm->ifi_flags || ifm->ifi_change) {
		err = dev_change_flags_full(dev, rtnl_dev_combine_flags(dev, ifm));
		if (err)
			return err;
	}
	if (tb[IFLA_TXQLEN]) {
		err = dev_set_tx_queue_len(dev, nla_get_u32(tb[IFLA_TXQLEN]));
		if (err)
			return err;
	}
	if (tb[IFLA_LINKMODE])
		notify |= dev_set_link_mode(dev, nla_get_u8(tb[IFLA_LINKMODE]));
	if (tb[IFLA_OPERSTATE])
		(void)dev_set_operstate_request(dev,
						nla_get_u8(tb[IFLA_OPERSTATE]));
	if (notify)
		netdev_state_change(dev);
	return 0;
}

static int rtnl_setlink(sk_buff_t *skb, struct nlmsghdr *nlh,
			struct netlink_ext_ack *extack)
{
	struct nlattr *tb[IFLA_MAX + 1];
	const struct ifinfomsg *ifm;
	net_device_t *dev;
	int err;

	(void)skb;
	err = nlmsg_parse_deprecated(nlh, sizeof(*ifm), tb, IFLA_MAX,
				     ifla_policy, extack);
	if (err < 0)
		return err;
	ifm = (const struct ifinfomsg *)nlmsg_data(nlh);
	if (ifm->ifi_index <= 0 && !tb[IFLA_IFNAME]) {
		NL_SET_ERR_MSG(extack, "no device given");
		return -EINVAL;
	}
	dev = rtnl_dev_get(ifm, tb);
	if (!dev)
		return -ENODEV;
	rtnl_lock();
	if (dev->reg_state == NETREG_REGISTERED || dev == net_get_loopback())
		err = do_setlink(dev, ifm, tb, extack);
	else
		err = -ENODEV;
	rtnl_unlock();
	dev_put(dev);
	return err;
}

static int rtnl_newlink(sk_buff_t *skb, struct nlmsghdr *nlh,
			struct netlink_ext_ack *extack)
{
	struct nlattr *tb[IFLA_MAX + 1];
	const struct ifinfomsg *ifm;
	net_device_t *dev;
	int err;

	(void)skb;
	err = nlmsg_parse_deprecated(nlh, sizeof(*ifm), tb, IFLA_MAX,
				     ifla_policy, extack);
	if (err < 0)
		return err;
	ifm = (const struct ifinfomsg *)nlmsg_data(nlh);
	dev = (ifm->ifi_index > 0 || tb[IFLA_IFNAME]) ? rtnl_dev_get(ifm, tb) :
							 NULL;
	if (dev) {
		if (nlh->nlmsg_flags & NLM_F_EXCL) {
			dev_put(dev);
			return -EEXIST;
		}
		rtnl_lock();
		err = do_setlink(dev, ifm, tb, extack);
		rtnl_unlock();
		dev_put(dev);
		return err;
	}
	if (!(nlh->nlmsg_flags & NLM_F_CREATE))
		return -ENODEV;
	NL_SET_ERR_MSG(extack, "creating links is not supported");
	return -EOPNOTSUPP;
}

static int rtnl_dellink(sk_buff_t *skb, struct nlmsghdr *nlh,
			struct netlink_ext_ack *extack)
{
	struct nlattr *tb[IFLA_MAX + 1];
	const struct ifinfomsg *ifm;
	net_device_t *dev;
	int err;

	(void)skb;
	err = nlmsg_parse_deprecated(nlh, sizeof(*ifm), tb, IFLA_MAX,
				     ifla_policy, extack);
	if (err < 0)
		return err;
	ifm = (const struct ifinfomsg *)nlmsg_data(nlh);
	if (ifm->ifi_index <= 0 && !tb[IFLA_IFNAME])
		return -EINVAL;
	dev = rtnl_dev_get(ifm, tb);
	if (!dev)
		return -ENODEV;
	dev_put(dev);
	NL_SET_ERR_MSG(extack, "this device cannot be deleted");
	return -EOPNOTSUPP;
}

/* ===========================================================================
 * IPv4 addresses
 * ======================================================================== */

static int inet_fill_ifaddr(sk_buff_t *skb, net_device_t *dev, uint32_t addr,
			    uint32_t mask, int type, uint32_t pid, uint32_t seq,
			    int flags)
{
	struct nlmsghdr *nlh;
	struct ifaddrmsg *ifm;
	int lo = dev == net_get_loopback();
	int plen = mask_plen(mask);
	struct ifa_cacheinfo ci;

	nlh = nlmsg_put(skb, pid, seq, type, sizeof(*ifm), flags);
	if (!nlh)
		return -EMSGSIZE;
	ifm = (struct ifaddrmsg *)nlmsg_data(nlh);
	ifm->ifa_family = AF_INET;
	ifm->ifa_prefixlen = (uint8_t)plen;
	ifm->ifa_flags = IFA_F_PERMANENT;
	ifm->ifa_scope = lo ? RT_SCOPE_HOST : RT_SCOPE_UNIVERSE;
	ifm->ifa_index = (uint32_t)dev->ifindex;
	ci.ifa_prefered = 0xFFFFFFFFu; // forever
	ci.ifa_valid = 0xFFFFFFFFu;
	ci.cstamp = 0;
	ci.tstamp = 0;
	if (nla_put_in_addr(skb, IFA_ADDRESS, rtnl_htonl(addr)) ||
	    nla_put_in_addr(skb, IFA_LOCAL, rtnl_htonl(addr)) ||
	    (!lo && plen < 31 &&
	     nla_put_in_addr(skb, IFA_BROADCAST, rtnl_htonl(addr | ~mask))) ||
	    nla_put_string(skb, IFA_LABEL, dev->name) ||
	    nla_put_u32(skb, IFA_FLAGS, IFA_F_PERMANENT) ||
	    nla_put(skb, IFA_CACHEINFO, sizeof(ci), &ci)) {
		nlmsg_cancel(skb, nlh);
		return -EMSGSIZE;
	}
	nlmsg_end(skb, nlh);
	return 0;
}

#define IFADDR_MSG_SIZE                                                  \
	(NLMSG_ALIGN(sizeof(struct ifaddrmsg)) + 4 * nla_total_size(4) + \
	 nla_total_size(NETDEV_NAME_SIZE) +                              \
	 nla_total_size(sizeof(struct ifa_cacheinfo)))

static void rtmsg_ifa(int type, net_device_t *dev, uint32_t addr,
		      uint32_t mask)
{
	sk_buff_t *skb;

	if (!rtnl || !netlink_has_listeners(rtnl, RTNLGRP_IPV4_IFADDR))
		return;
	skb = nlmsg_new(IFADDR_MSG_SIZE, 0);
	if (!skb) {
		netlink_set_err(rtnl, 0, RTNLGRP_IPV4_IFADDR, ENOBUFS);
		return;
	}
	if (inet_fill_ifaddr(skb, dev, addr, mask, type, 0, 0, 0) < 0) {
		nlmsg_free(skb);
		return;
	}
	(void)nlmsg_multicast(rtnl, skb, 0, RTNLGRP_IPV4_IFADDR, 0);
}

/* The addresses announced last, per interface (for RTM_DELADDR of an
 * address that has changed under the event). */
struct rtnl_addr_seen {
	int ifindex;
	uint32_t addr, mask;
};
#define RTNL_ADDR_SEEN_MAX (NET_MAX_DEVICES + 1)
static struct rtnl_addr_seen addr_seen[RTNL_ADDR_SEEN_MAX];
static spinlock_t addr_seen_lock = SPINLOCK_INIT("rtnl_addr");

/* The address of `dev' changed (NETDEV_CHANGEADDR): the old one is
 * deleted, the new one added, as the events say. */
static void rtnl_addr_event(net_device_t *dev, int gone)
{
	uint32_t old_addr = 0, old_mask = 0;
	uint32_t addr = gone ? 0 : dev->ip_addr, mask = gone ? 0 : dev->netmask;
	struct rtnl_addr_seen *e = NULL, *free_e = NULL;
	uint64_t f;

	spin_lock_irqsave(&addr_seen_lock, &f);
	for (int i = 0; i < RTNL_ADDR_SEEN_MAX; i++) {
		if (addr_seen[i].ifindex == dev->ifindex)
			e = &addr_seen[i];
		else if (!addr_seen[i].ifindex && !free_e)
			free_e = &addr_seen[i];
	}
	if (e) {
		old_addr = e->addr;
		old_mask = e->mask;
	} else {
		e = free_e;
	}
	if (e) {
		e->ifindex = addr || mask ? dev->ifindex : 0;
		e->addr = addr;
		e->mask = mask;
	}
	spin_unlock_irqrestore(&addr_seen_lock, f);
	if (old_addr && (old_addr != addr || old_mask != mask))
		rtmsg_ifa(RTM_DELADDR, dev, old_addr, old_mask);
	if (addr && (old_addr != addr || old_mask != mask))
		rtmsg_ifa(RTM_NEWADDR, dev, addr, mask);
}

static int inet_dump_ifaddr(sk_buff_t *skb, struct netlink_callback *cb)
{
	int last = (int)cb->args[0], filter_index = 0;
	net_device_t *dev;
	int err;

	if (cb->strict_check) {
		const struct ifaddrmsg *ifm;
		struct nlattr *tb[IFA_MAX + 1];

		if (cb->nlh->nlmsg_len <
		    (uint32_t)nlmsg_msg_size(sizeof(*ifm))) {
			NL_SET_ERR_MSG(cb->extack, "Invalid header for address dump request");
			return -EINVAL;
		}
		ifm = (const struct ifaddrmsg *)nlmsg_data(cb->nlh);
		if (ifm->ifa_prefixlen || ifm->ifa_flags || ifm->ifa_scope) {
			NL_SET_ERR_MSG(cb->extack, "Invalid values in header for address dump request");
			return -EINVAL;
		}
		filter_index = (int)ifm->ifa_index;
		err = nlmsg_parse_deprecated_strict(cb->nlh, sizeof(*ifm), tb,
						    IFA_MAX, ifa_policy,
						    cb->extack);
		if (err < 0)
			return err;
		for (int i = 0; i <= IFA_MAX; i++) {
			if (tb[i] && i != IFA_TARGET_NETNSID) {
				NL_SET_ERR_MSG(cb->extack, "Unsupported attribute in address dump request");
				return -EINVAL;
			}
		}
	}
	while ((dev = dev_get_next(last)) != NULL) {
		uint32_t addr = dev->ip_addr, mask = dev->netmask;

		if (addr && (!filter_index || filter_index == dev->ifindex)) {
			err = inet_fill_ifaddr(skb, dev, addr, mask,
					       RTM_NEWADDR,
					       NETLINK_CB(cb->skb).portid,
					       cb->nlh->nlmsg_seq, NLM_F_MULTI);
			if (err < 0) {
				dev_put(dev);
				if (!skb->len)
					return err;
				break;
			}
		}
		last = dev->ifindex;
		dev_put(dev);
	}
	cb->args[0] = last;
	return (int)skb->len;
}

static int inet_rtm_addr(sk_buff_t *skb, struct nlmsghdr *nlh,
			 struct netlink_ext_ack *extack)
{
	struct nlattr *tb[IFA_MAX + 1];
	const struct ifaddrmsg *ifm;
	uint32_t addr = 0, mask, flags, metric = 0;
	int add = nlh->nlmsg_type == RTM_NEWADDR;
	net_device_t *dev;
	int err = 0;

	(void)skb;
	err = nlmsg_parse_deprecated(nlh, sizeof(*ifm), tb, IFA_MAX,
				     ifa_policy, extack);
	if (err < 0)
		return err;
	ifm = (const struct ifaddrmsg *)nlmsg_data(nlh);
	if (ifm->ifa_family != AF_INET) {
		NL_SET_ERR_MSG(extack, "only IPv4 addresses");
		return -EAFNOSUPPORT;
	}
	if (ifm->ifa_prefixlen > 32) {
		NL_SET_ERR_MSG(extack, "invalid prefix length");
		return -EINVAL;
	}
	flags = tb[IFA_FLAGS] ? nla_get_u32(tb[IFA_FLAGS]) : ifm->ifa_flags;
	if (tb[IFA_LOCAL])
		addr = net_ntohl(nla_get_in_addr(tb[IFA_LOCAL]));
	else if (tb[IFA_ADDRESS])
		addr = net_ntohl(nla_get_in_addr(tb[IFA_ADDRESS]));
	if (add && !addr) {
		NL_SET_ERR_MSG(extack, "no address given");
		return -EINVAL;
	}
	if (tb[IFA_RT_PRIORITY])
		metric = nla_get_u32(tb[IFA_RT_PRIORITY]);
	mask = plen_mask(ifm->ifa_prefixlen);
	dev = dev_get_by_index((int)ifm->ifa_index);
	if (!dev)
		return -ENODEV;
	if (dev == net_get_loopback()) {
		dev_put(dev);
		NL_SET_ERR_MSG(extack, "the loopback address is fixed");
		return -EOPNOTSUPP;
	}
	rtnl_lock();
	if (add) {
		/* One IPv4 address per interface: a new one replaces the
		 * old (and its prefix route). */
		if (dev->ip_addr == addr && dev->netmask == mask &&
		    (nlh->nlmsg_flags & NLM_F_EXCL)) {
			err = -EEXIST;
		} else {
			if (dev->ip_addr && dev->netmask && dev->netmask != 0xFFFFFFFFu)
				(void)fib_table_delete_ex(dev->ip_addr & dev->netmask,
							  dev->netmask, 0,
							  FIB_METRIC_ANY, dev);
			dev->ip_addr = addr;
			dev->netmask = mask;
			call_netdevice_notifiers(NETDEV_CHANGEADDR, dev);
			inetaddr_sync();
			if (!(flags & IFA_F_NOPREFIXROUTE) && mask &&
			    mask != 0xFFFFFFFFu)
				(void)route_add(addr & mask, mask, 0, dev, metric,
						RTF_UP);
		}
	} else {
		if (!dev->ip_addr || (addr && addr != dev->ip_addr) ||
		    (ifm->ifa_prefixlen && mask != dev->netmask)) {
			err = -EADDRNOTAVAIL;
		} else {
			if (dev->netmask && dev->netmask != 0xFFFFFFFFu)
				(void)fib_table_delete_ex(dev->ip_addr & dev->netmask,
							  dev->netmask, 0,
							  FIB_METRIC_ANY, dev);
			dev->ip_addr = 0;
			dev->netmask = 0;
			call_netdevice_notifiers(NETDEV_CHANGEADDR, dev);
			inetaddr_sync();
		}
	}
	rtnl_unlock();
	dev_put(dev);
	return err;
}

/* ===========================================================================
 * IPv4 routes
 * ======================================================================== */

static int rt_fill(sk_buff_t *skb, const struct fib_route_view *r, int type,
		   uint32_t pid, uint32_t seq, int flags, uint32_t rtm_flags)
{
	struct nlmsghdr *nlh;
	struct rtmsg *rtm;

	nlh = nlmsg_put(skb, pid, seq, type, sizeof(*rtm), flags);
	if (!nlh)
		return -EMSGSIZE;
	rtm = (struct rtmsg *)nlmsg_data(nlh);
	rtm->rtm_family = AF_INET;
	rtm->rtm_dst_len = r->plen;
	rtm->rtm_src_len = 0;
	rtm->rtm_tos = 0;
	rtm->rtm_table = RT_TABLE_MAIN;
	rtm->rtm_protocol = RTPROT_BOOT;
	rtm->rtm_scope = (r->gw || r->type != RTN_UNICAST) ? RT_SCOPE_UNIVERSE :
							     RT_SCOPE_LINK;
	rtm->rtm_type = r->type ? r->type : RTN_UNICAST;
	rtm->rtm_flags = rtm_flags;
	if (nla_put_u32(skb, RTA_TABLE, RT_TABLE_MAIN) ||
	    (r->plen && nla_put_in_addr(skb, RTA_DST, rtnl_htonl(r->dst))) ||
	    (r->metric && nla_put_u32(skb, RTA_PRIORITY, r->metric)) ||
	    (r->prefsrc &&
	     nla_put_in_addr(skb, RTA_PREFSRC, rtnl_htonl(r->prefsrc))) ||
	    (r->gw && nla_put_in_addr(skb, RTA_GATEWAY, rtnl_htonl(r->gw))) ||
	    (r->ifindex && nla_put_u32(skb, RTA_OIF, (uint32_t)r->ifindex))) {
		nlmsg_cancel(skb, nlh);
		return -EMSGSIZE;
	}
	nlmsg_end(skb, nlh);
	return 0;
}

#define RT_MSG_SIZE (NLMSG_ALIGN(sizeof(struct rtmsg)) + 7 * nla_total_size(4))

static void rtmsg_route(int type, const struct fib_route_view *r,
			const struct nlmsghdr *req, uint32_t portid)
{
	sk_buff_t *skb;

	if (!rtnl)
		return;
	skb = nlmsg_new(RT_MSG_SIZE, 0);
	if (!skb)
		return;
	if (rt_fill(skb, r, type, portid, req ? req->nlmsg_seq : 0, 0, 0)) {
		nlmsg_free(skb);
		return;
	}
	(void)nlmsg_notify(rtnl, skb, portid, RTNLGRP_IPV4_ROUTE,
			   nlmsg_report(req), 0);
}

static int inet_dump_fib(sk_buff_t *skb, struct netlink_callback *cb)
{
	struct fib_route_view v[8];
	int skip = (int)cb->args[0], filter_oif = 0, err;
	uint32_t filter_table = 0;

	if (cb->strict_check) {
		const struct rtmsg *rtm;
		struct nlattr *tb[RTA_MAX + 1];

		if (cb->nlh->nlmsg_len < (uint32_t)nlmsg_msg_size(sizeof(*rtm))) {
			NL_SET_ERR_MSG(cb->extack, "Invalid header for FIB dump request");
			return -EINVAL;
		}
		rtm = (const struct rtmsg *)nlmsg_data(cb->nlh);
		if (rtm->rtm_dst_len || rtm->rtm_src_len || rtm->rtm_tos ||
		    rtm->rtm_scope) {
			NL_SET_ERR_MSG(cb->extack, "Invalid values in header for FIB dump request");
			return -EINVAL;
		}
		if (rtm->rtm_flags & ~(RTM_F_CLONED | RTM_F_PREFIX)) {
			NL_SET_ERR_MSG(cb->extack, "Invalid flags for FIB dump request");
			return -EINVAL;
		}
		err = nlmsg_parse_deprecated_strict(cb->nlh, sizeof(*rtm), tb,
						    RTA_MAX, rtm_policy,
						    cb->extack);
		if (err < 0)
			return err;
		for (int i = 0; i <= RTA_MAX; i++) {
			if (!tb[i])
				continue;
			switch (i) {
			case RTA_TABLE:
				filter_table = nla_get_u32(tb[i]);
				break;
			case RTA_OIF:
				filter_oif = (int)nla_get_u32(tb[i]);
				break;
			default:
				NL_SET_ERR_MSG(cb->extack, "Unsupported attribute in dump request");
				return -EINVAL;
			}
		}
		if (filter_table && filter_table != RT_TABLE_MAIN)
			return 0; // nothing in other tables
		if (rtm->rtm_flags & RTM_F_CLONED)
			return 0; // no cached routes are kept to report
	}
	for (;;) {
		int n = fib_dump_view(v, 8, skip);

		if (n <= 0)
			break;
		for (int i = 0; i < n; i++) {
			if (filter_oif && v[i].ifindex != filter_oif) {
				skip++;
				continue;
			}
			err = rt_fill(skb, &v[i], RTM_NEWROUTE,
				      NETLINK_CB(cb->skb).portid,
				      cb->nlh->nlmsg_seq, NLM_F_MULTI, 0);
			if (err < 0) {
				cb->args[0] = skip;
				return skb->len ? (int)skb->len : err;
			}
			skip++;
		}
		if (n < 8)
			break;
	}
	cb->args[0] = skip;
	return (int)skb->len;
}

/* RTM_NEWROUTE / RTM_DELROUTE (the main table only). */
static int inet_rtm_route(sk_buff_t *skb, struct nlmsghdr *nlh,
			  struct netlink_ext_ack *extack)
{
	struct nlattr *tb[RTA_MAX + 1];
	const struct rtmsg *rtm;
	struct fib_route_view v;
	uint32_t dst = 0, gw = 0, metric = 0, table, mask;
	uint16_t flags = RTF_UP;
	net_device_t *dev = NULL;
	int add = nlh->nlmsg_type == RTM_NEWROUTE, err;

	err = nlmsg_parse_deprecated(nlh, sizeof(*rtm), tb, RTA_MAX, rtm_policy,
				     extack);
	if (err < 0)
		return err;
	rtm = (const struct rtmsg *)nlmsg_data(nlh);
	if (rtm->rtm_family != AF_INET) {
		NL_SET_ERR_MSG(extack, "only IPv4 routes");
		return -EAFNOSUPPORT;
	}
	if (rtm->rtm_dst_len > 32 || rtm->rtm_src_len) {
		NL_SET_ERR_MSG(extack, "invalid prefix length");
		return -EINVAL;
	}
	table = tb[RTA_TABLE] ? nla_get_u32(tb[RTA_TABLE]) : rtm->rtm_table;
	if (table != RT_TABLE_MAIN && table != RT_TABLE_UNSPEC) {
		NL_SET_ERR_MSG(extack, "only the main table");
		return -EOPNOTSUPP;
	}
	if (tb[RTA_MULTIPATH] || tb[RTA_METRICS] || tb[RTA_NH_ID]) {
		NL_SET_ERR_MSG(extack, "multipath, metrics and next-hop objects are not supported");
		return -EOPNOTSUPP;
	}
	if (tb[RTA_DST])
		dst = net_ntohl(nla_get_in_addr(tb[RTA_DST]));
	if (tb[RTA_GATEWAY])
		gw = net_ntohl(nla_get_in_addr(tb[RTA_GATEWAY]));
	if (tb[RTA_PRIORITY])
		metric = nla_get_u32(tb[RTA_PRIORITY]);
	mask = plen_mask(rtm->rtm_dst_len);
	if (dst & ~mask) {
		NL_SET_ERR_MSG(extack, "Invalid prefix for given prefix length");
		return -EINVAL;
	}
	if (tb[RTA_OIF]) {
		dev = dev_get_by_index((int)nla_get_u32(tb[RTA_OIF]));
		if (!dev)
			return -ENODEV;
	}
	if (gw)
		flags |= RTF_GATEWAY;
	if (rtm->rtm_dst_len == 32)
		flags |= RTF_HOST;
	if (rtm->rtm_type == RTN_UNREACHABLE || rtm->rtm_type == RTN_PROHIBIT ||
	    rtm->rtm_type == RTN_BLACKHOLE)
		flags |= RTF_REJECT;
	else if (add && rtm->rtm_type != RTN_UNICAST && rtm->rtm_type != 0) {
		dev_put(dev);
		NL_SET_ERR_MSG(extack, "route type not supported");
		return -EOPNOTSUPP;
	}
	rtnl_lock();
	if (add)
		err = route_add_ex(dst, mask, gw, dev, metric, flags, 1);
	else
		err = fib_table_delete_ex(dst, mask, gw,
					  tb[RTA_PRIORITY] ? metric :
							     FIB_METRIC_ANY,
					  dev);
	rtnl_unlock();
	if (!err) {
		mm_memset(&v, 0, sizeof(v));
		v.dst = dst;
		v.mask = mask;
		v.plen = rtm->rtm_dst_len;
		v.gw = gw;
		v.metric = metric;
		v.flags = flags;
		v.type = (flags & RTF_REJECT) ? RTN_UNREACHABLE : RTN_UNICAST;
		v.ifindex = dev ? dev->ifindex : 0;
		rtmsg_route(add ? RTM_NEWROUTE : RTM_DELROUTE, &v, nlh,
			    NETLINK_CB(skb).portid);
	}
	dev_put(dev);
	return err;
}

/* RTM_GETROUTE for one destination: the route a packet to it takes. */
static int inet_rtm_getroute(sk_buff_t *skb, struct nlmsghdr *nlh,
			     struct netlink_ext_ack *extack)
{
	struct nlattr *tb[RTA_MAX + 1];
	struct fib_result res;
	struct fib_route_view v;
	sk_buff_t *nskb;
	uint32_t daddr;
	int err;

	err = nlmsg_parse_deprecated(nlh, sizeof(struct rtmsg), tb, RTA_MAX,
				     rtm_policy, extack);
	if (err < 0)
		return err;
	if (!tb[RTA_DST]) {
		NL_SET_ERR_MSG(extack, "no destination");
		return -EINVAL;
	}
	daddr = net_ntohl(nla_get_in_addr(tb[RTA_DST]));
	if (fib_lookup(daddr, &res))
		return -ENETUNREACH;
	mm_memset(&v, 0, sizeof(v));
	v.dst = daddr;
	v.mask = 0xFFFFFFFFu;
	v.plen = 32;
	v.gw = res.gw;
	v.metric = res.metric;
	v.type = res.type;
	v.prefsrc = res.prefsrc ? res.prefsrc :
				  (res.dev ? res.dev->ip_addr : 0);
	v.ifindex = res.dev ? res.dev->ifindex : 0;
	nskb = nlmsg_new(RT_MSG_SIZE, 0);
	if (!nskb)
		return -ENOBUFS;
	err = rt_fill(nskb, &v, RTM_NEWROUTE, NETLINK_CB(skb).portid,
		      nlh->nlmsg_seq, 0, RTM_F_CLONED);
	if (err) {
		nlmsg_free(nskb);
		return err;
	}
	return nlmsg_unicast(rtnl, nskb, NETLINK_CB(skb).portid);
}

/* ===========================================================================
 * Dispatch
 * ======================================================================== */

static int rtnl_dump_start(sk_buff_t *skb, struct nlmsghdr *nlh,
			   int (*dump)(sk_buff_t *, struct netlink_callback *))
{
	struct netlink_dump_control c = {
		.dump = dump,
		.min_dump_alloc = 0,
	};

	return netlink_dump_start(rtnl, skb, nlh, &c);
}

/* A dump of a family that has nothing: an empty dump (NLMSG_DONE). */
static int rtnl_dump_empty(sk_buff_t *skb, struct netlink_callback *cb)
{
	(void)cb;
	return (int)skb->len;
}

static int rtnetlink_rcv_msg(sk_buff_t *skb, struct nlmsghdr *nlh,
			     struct netlink_ext_ack *extack)
{
	int type = nlh->nlmsg_type, kind;
	int dump = (nlh->nlmsg_flags & NLM_F_DUMP) == NLM_F_DUMP;
	unsigned char family;

	if (type > RTM_MAX)
		return -EOPNOTSUPP;
	if (type < RTM_BASE)
		return 0; // the control range ends below
	// every message has at least the family byte
	if (nlmsg_len(nlh) < (int)sizeof(struct rtgenmsg))
		return 0;
	family = ((const struct rtgenmsg *)nlmsg_data(nlh))->rtgen_family;
	kind = (type - RTM_BASE) & 3;
	if (kind != RTNL_KIND_GET && !netlink_capable(skb))
		return -EPERM;

	switch (type) {
	case RTM_GETLINK:
		return dump ? rtnl_dump_start(skb, nlh, rtnl_dump_ifinfo) :
			      rtnl_getlink(skb, nlh, extack);
	case RTM_SETLINK:
		return rtnl_setlink(skb, nlh, extack);
	case RTM_NEWLINK:
		return rtnl_newlink(skb, nlh, extack);
	case RTM_DELLINK:
		return rtnl_dellink(skb, nlh, extack);
	case RTM_GETADDR:
		if (!dump)
			return -EOPNOTSUPP;
		if (family != 0 && family != AF_INET)
			return rtnl_dump_start(skb, nlh, rtnl_dump_empty);
		return rtnl_dump_start(skb, nlh, inet_dump_ifaddr);
	case RTM_NEWADDR:
	case RTM_DELADDR:
		return inet_rtm_addr(skb, nlh, extack);
	case RTM_GETROUTE:
		if (!dump)
			return family == AF_INET ?
				       inet_rtm_getroute(skb, nlh, extack) :
				       -EOPNOTSUPP;
		if (family != 0 && family != AF_INET)
			return rtnl_dump_start(skb, nlh, rtnl_dump_empty);
		return rtnl_dump_start(skb, nlh, inet_dump_fib);
	case RTM_NEWROUTE:
	case RTM_DELROUTE:
		return inet_rtm_route(skb, nlh, extack);
	default:
		return -EOPNOTSUPP;
	}
}

static void rtnetlink_rcv(sk_buff_t *skb)
{
	netlink_rcv_skb(skb, rtnetlink_rcv_msg);
}

/* ===========================================================================
 * Device events
 * ======================================================================== */

static void rtnetlink_event(struct netdev_notifier *nb, unsigned long ev,
			    net_device_t *dev)
{
	(void)nb;
	switch (ev) {
	case NETDEV_REGISTER:
	case NETDEV_CHANGE:
	case NETDEV_CHANGEMTU:
	case NETDEV_CHANGENAME:
	case NETDEV_CHANGEHWADDR:
	case NETDEV_CHANGEINFO:
		rtmsg_ifinfo(RTM_NEWLINK, dev, 0);
		break;
	case NETDEV_UP:
	case NETDEV_DOWN:
		rtmsg_ifinfo(RTM_NEWLINK, dev, IFF_UP);
		break;
	case NETDEV_UNREGISTER:
		rtnl_addr_event(dev, 1);
		rtmsg_ifinfo(RTM_DELLINK, dev, 0);
		break;
	case NETDEV_CHANGEADDR:
		rtnl_addr_event(dev, 0);
		break;
	default:
		break;
	}
}

static struct netdev_notifier rtnetlink_notifier = {
	.fn = rtnetlink_event,
};

void rtnetlink_init(void)
{
	struct netlink_kernel_cfg cfg = {
		.groups = RTNLGRP_MAX,
		.flags = NL_CFG_F_NONROOT_RECV,
		.input = rtnetlink_rcv,
	};

	rtnl = netlink_kernel_create(NETLINK_ROUTE, &cfg);
	if (!rtnl) {
		kprintf("rtnetlink: no kernel socket\n");
		return;
	}
	register_netdevice_notifier(&rtnetlink_notifier);
}

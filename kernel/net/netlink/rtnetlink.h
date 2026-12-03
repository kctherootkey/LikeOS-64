// LikeOS — rtnetlink (NETLINK_ROUTE): message formats and the kernel API
//
// The routing netlink protocol reports and configures links (RTM_*LINK),
// IPv4 addresses (RTM_*ADDR) and IPv4 routes (RTM_*ROUTE).  The values
// below are the interface's (the user-space rtnetlink, link and address
// headers).  Messages implemented by rtnetlink.c:
//
//   RTM_GETLINK   by index or IFLA_IFNAME, and as a dump
//   RTM_SETLINK   IFF_UP / IFF_PROMISC / IFF_ALLMULTI (ifi_flags and
//                 ifi_change), IFLA_OPERSTATE, IFLA_LINKMODE, IFLA_MTU,
//                 IFLA_TXQLEN, IFLA_IFNAME (rename, down only),
//                 IFLA_ADDRESS (when the driver can), IFLA_BROADCAST
//   RTM_NEWLINK   on an existing device: as RTM_SETLINK (EEXIST with
//                 NLM_F_EXCL); creating links: EOPNOTSUPP
//   RTM_DELLINK   EOPNOTSUPP (no virtual links), ENODEV
//   RTM_GETADDR / RTM_NEWADDR / RTM_DELADDR   IPv4, one address per link
//   RTM_GETROUTE / RTM_NEWROUTE / RTM_DELROUTE   IPv4, the main table
//
// Events: RTM_NEWLINK / RTM_DELLINK on RTNLGRP_LINK for registration,
// up/down, carrier, operational state, link mode, MTU, name and
// link-layer address changes; RTM_NEWADDR / RTM_DELADDR on
// RTNLGRP_IPV4_IFADDR; RTM_NEWROUTE / RTM_DELROUTE on RTNLGRP_IPV4_ROUTE
// for routes changed through rtnetlink.
//
// Everything but RTM_GET* needs a privileged sender (EPERM).
//
// Copyright (C) 2026 The LikeOS Project

#ifndef LIKEOS_NET_RTNETLINK_H
#define LIKEOS_NET_RTNETLINK_H

#include <kernel/net/netlink/netlink.h>
#include <kernel/net/dst.h>

#define RTM_BASE 16
#define RTM_NEWLINK 16
#define RTM_DELLINK 17
#define RTM_GETLINK 18
#define RTM_SETLINK 19
#define RTM_NEWADDR 20
#define RTM_DELADDR 21
#define RTM_GETADDR 22
#define RTM_NEWROUTE 24
#define RTM_DELROUTE 25
#define RTM_GETROUTE 26
#define RTM_NEWNEIGH 28
#define RTM_MAX 123 // ((__RTM_MAX + 3) & ~3) - 1

#define RTNL_KIND_NEW 0
#define RTNL_KIND_DEL 1
#define RTNL_KIND_GET 2
#define RTNL_KIND_SET 3

struct rtgenmsg {
	unsigned char rtgen_family;
};

struct ifinfomsg {
	unsigned char ifi_family;
	unsigned char __ifi_pad;
	unsigned short ifi_type;
	int ifi_index;
	unsigned int ifi_flags;
	unsigned int ifi_change;
};

struct ifaddrmsg {
	uint8_t ifa_family;
	uint8_t ifa_prefixlen;
	uint8_t ifa_flags;
	uint8_t ifa_scope;
	uint32_t ifa_index;
};

struct rtmsg {
	unsigned char rtm_family;
	unsigned char rtm_dst_len;
	unsigned char rtm_src_len;
	unsigned char rtm_tos;
	unsigned char rtm_table;
	unsigned char rtm_protocol;
	unsigned char rtm_scope;
	unsigned char rtm_type;
	unsigned int rtm_flags;
};

struct rtnl_link_stats {
	uint32_t rx_packets, tx_packets, rx_bytes, tx_bytes;
	uint32_t rx_errors, tx_errors, rx_dropped, tx_dropped;
	uint32_t multicast, collisions;
	uint32_t rx_length_errors, rx_over_errors, rx_crc_errors;
	uint32_t rx_frame_errors, rx_fifo_errors, rx_missed_errors;
	uint32_t tx_aborted_errors, tx_carrier_errors, tx_fifo_errors;
	uint32_t tx_heartbeat_errors, tx_window_errors;
	uint32_t rx_compressed, tx_compressed, rx_nohandler;
};

struct rtnl_link_stats64 {
	uint64_t rx_packets, tx_packets, rx_bytes, tx_bytes;
	uint64_t rx_errors, tx_errors, rx_dropped, tx_dropped;
	uint64_t multicast, collisions;
	uint64_t rx_length_errors, rx_over_errors, rx_crc_errors;
	uint64_t rx_frame_errors, rx_fifo_errors, rx_missed_errors;
	uint64_t tx_aborted_errors, tx_carrier_errors, tx_fifo_errors;
	uint64_t tx_heartbeat_errors, tx_window_errors;
	uint64_t rx_compressed, tx_compressed, rx_nohandler;
	uint64_t rx_otherhost_dropped;
};

struct rtnl_link_ifmap {
	uint64_t mem_start;
	uint64_t mem_end;
	uint64_t base_addr;
	uint16_t irq;
	uint8_t dma;
	uint8_t port;
};

struct ifa_cacheinfo {
	uint32_t ifa_prefered;
	uint32_t ifa_valid;
	uint32_t cstamp;
	uint32_t tstamp;
};

// IFLA_*
#define IFLA_UNSPEC 0
#define IFLA_ADDRESS 1
#define IFLA_BROADCAST 2
#define IFLA_IFNAME 3
#define IFLA_MTU 4
#define IFLA_LINK 5
#define IFLA_QDISC 6
#define IFLA_STATS 7
#define IFLA_COST 8
#define IFLA_PRIORITY 9
#define IFLA_MASTER 10
#define IFLA_WIRELESS 11
#define IFLA_PROTINFO 12
#define IFLA_TXQLEN 13
#define IFLA_MAP 14
#define IFLA_WEIGHT 15
#define IFLA_OPERSTATE 16
#define IFLA_LINKMODE 17
#define IFLA_LINKINFO 18
#define IFLA_NET_NS_PID 19
#define IFLA_IFALIAS 20
#define IFLA_NUM_VF 21
#define IFLA_VFINFO_LIST 22
#define IFLA_STATS64 23
#define IFLA_VF_PORTS 24
#define IFLA_PORT_SELF 25
#define IFLA_AF_SPEC 26
#define IFLA_GROUP 27
#define IFLA_NET_NS_FD 28
#define IFLA_EXT_MASK 29
#define IFLA_PROMISCUITY 30
#define IFLA_NUM_TX_QUEUES 31
#define IFLA_NUM_RX_QUEUES 32
#define IFLA_CARRIER 33
#define IFLA_PHYS_PORT_ID 34
#define IFLA_CARRIER_CHANGES 35
#define IFLA_PHYS_SWITCH_ID 36
#define IFLA_LINK_NETNSID 37
#define IFLA_PHYS_PORT_NAME 38
#define IFLA_PROTO_DOWN 39
#define IFLA_GSO_MAX_SEGS 40
#define IFLA_GSO_MAX_SIZE 41
#define IFLA_PAD 42
#define IFLA_XDP 43
#define IFLA_EVENT 44
#define IFLA_NEW_NETNSID 45
#define IFLA_TARGET_NETNSID 46
#define IFLA_CARRIER_UP_COUNT 47
#define IFLA_CARRIER_DOWN_COUNT 48
#define IFLA_NEW_IFINDEX 49
#define IFLA_MIN_MTU 50
#define IFLA_MAX_MTU 51
#define IFLA_PROP_LIST 52
#define IFLA_ALT_IFNAME 53
#define IFLA_PERM_ADDRESS 54
#define IFLA_PROTO_DOWN_REASON 55
#define IFLA_PARENT_DEV_NAME 56
#define IFLA_PARENT_DEV_BUS_NAME 57
#define IFLA_GRO_MAX_SIZE 58
#define IFLA_TSO_MAX_SIZE 59
#define IFLA_TSO_MAX_SEGS 60
#define IFLA_ALLMULTI 61
#define IFLA_DEVLINK_PORT 62
#define IFLA_GSO_IPV4_MAX_SIZE 63
#define IFLA_GRO_IPV4_MAX_SIZE 64
#define IFLA_DPLL_PIN 65
#define IFLA_MAX_PACING_OFFLOAD_HORIZON 66
#define IFLA_NETNS_IMMUTABLE 67
#define IFLA_HEADROOM 68
#define IFLA_TAILROOM 69
#define IFLA_MAX 69

#define RTEXT_FILTER_VF (1 << 0)
#define RTEXT_FILTER_SKIP_STATS (1 << 3)
#define RTEXT_FILTER_NAME_ONLY (1 << 8)

// IFA_*
#define IFA_UNSPEC 0
#define IFA_ADDRESS 1
#define IFA_LOCAL 2
#define IFA_LABEL 3
#define IFA_BROADCAST 4
#define IFA_ANYCAST 5
#define IFA_CACHEINFO 6
#define IFA_MULTICAST 7
#define IFA_FLAGS 8
#define IFA_RT_PRIORITY 9
#define IFA_TARGET_NETNSID 10
#define IFA_PROTO 11
#define IFA_MAX 12

#define IFA_F_SECONDARY 0x01
#define IFA_F_NODAD 0x02
#define IFA_F_PERMANENT 0x80
#define IFA_F_NOPREFIXROUTE 0x200

// RTA_*
#define RTA_UNSPEC 0
#define RTA_DST 1
#define RTA_SRC 2
#define RTA_IIF 3
#define RTA_OIF 4
#define RTA_GATEWAY 5
#define RTA_PRIORITY 6
#define RTA_PREFSRC 7
#define RTA_METRICS 8
#define RTA_MULTIPATH 9
#define RTA_FLOW 11
#define RTA_CACHEINFO 12
#define RTA_TABLE 15
#define RTA_MARK 16
#define RTA_PREF 20
#define RTA_ENCAP_TYPE 21
#define RTA_EXPIRES 23
#define RTA_PAD 24
#define RTA_UID 25
#define RTA_IP_PROTO 27
#define RTA_SPORT 28
#define RTA_DPORT 29
#define RTA_NH_ID 30
#define RTA_MAX 32

// The route types RTN_* are kernel/net/dst.h's.

#define RTPROT_UNSPEC 0
#define RTPROT_KERNEL 2
#define RTPROT_BOOT 3
#define RTPROT_STATIC 4

#define RT_SCOPE_UNIVERSE 0
#define RT_SCOPE_LINK 253
#define RT_SCOPE_HOST 254
#define RT_SCOPE_NOWHERE 255

#define RT_TABLE_UNSPEC 0
#define RT_TABLE_MAIN 254
#define RT_TABLE_LOCAL 255

#define RTM_F_NOTIFY 0x100
#define RTM_F_CLONED 0x200
#define RTM_F_PREFIX 0x800
#define RTM_F_LOOKUP_TABLE 0x1000
#define RTM_F_FIB_MATCH 0x2000

// multicast groups
#define RTNLGRP_NONE 0
#define RTNLGRP_LINK 1
#define RTNLGRP_NOTIFY 2
#define RTNLGRP_NEIGH 3
#define RTNLGRP_TC 4
#define RTNLGRP_IPV4_IFADDR 5
#define RTNLGRP_IPV4_MROUTE 6
#define RTNLGRP_IPV4_ROUTE 7
#define RTNLGRP_IPV4_RULE 8
#define RTNLGRP_MAX 39

// The routing netlink kernel socket (for kernel senders).
struct netlink_ksock *rtnl_ksock(void);

#endif // LIKEOS_NET_RTNETLINK_H

/*
 * <linux/netlink.h> -- the netlink socket interface (AF_NETLINK).
 *
 * The binary interface every netlink user speaks: the socket address, the
 * message header and its flags, the attribute header, the socket options
 * of SOL_NETLINK and the extended acknowledgement attributes.  The values
 * are the established ones, so a program built against any copy of this
 * interface talks to the LikeOS kernel unchanged.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef _LIKEOS_UAPI_NETLINK_H
#define _LIKEOS_UAPI_NETLINK_H

#include <linux/types.h>
#include <sys/socket.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Protocols (the third argument of socket(AF_NETLINK, ...)). */
#define NETLINK_ROUTE 0 /* links, addresses, routes */
#define NETLINK_UNUSED 1
#define NETLINK_USERSOCK 2
#define NETLINK_FIREWALL 3
#define NETLINK_SOCK_DIAG 4
#define NETLINK_NFLOG 5
#define NETLINK_XFRM 6
#define NETLINK_SELINUX 7
#define NETLINK_ISCSI 8
#define NETLINK_AUDIT 9
#define NETLINK_FIB_LOOKUP 10
#define NETLINK_CONNECTOR 11
#define NETLINK_NETFILTER 12
#define NETLINK_IP6_FW 13
#define NETLINK_DNRTMSG 14
#define NETLINK_KOBJECT_UEVENT 15
#define NETLINK_GENERIC 16 /* generic netlink (nl80211, ...) */
#define NETLINK_SCSITRANSPORT 18
#define NETLINK_ECRYPTFS 19
#define NETLINK_RDMA 20
#define NETLINK_CRYPTO 21
#define NETLINK_SMC 22
#define NETLINK_INET_DIAG NETLINK_SOCK_DIAG

#define MAX_LINKS 32

#ifndef __kernel_sa_family_t_defined
#define __kernel_sa_family_t_defined
typedef unsigned short __kernel_sa_family_t;
#endif

struct sockaddr_nl {
	__kernel_sa_family_t nl_family; /* AF_NETLINK */
	unsigned short nl_pad; /* zero */
	__u32 nl_pid; /* port id */
	__u32 nl_groups; /* multicast groups mask (groups 1..32) */
};

struct nlmsghdr {
	__u32 nlmsg_len; /* length of the message, header included */
	__u16 nlmsg_type; /* message content */
	__u16 nlmsg_flags; /* NLM_F_* */
	__u32 nlmsg_seq; /* sequence number */
	__u32 nlmsg_pid; /* sending process port id */
};

/* Flags of every message. */
#define NLM_F_REQUEST 0x01 /* a request */
#define NLM_F_MULTI 0x02 /* part of a multipart message, NLMSG_DONE ends it */
#define NLM_F_ACK 0x04 /* reply with an acknowledgement */
#define NLM_F_ECHO 0x08 /* echo this request */
#define NLM_F_DUMP_INTR 0x10 /* the dump was inconsistent (data changed) */
#define NLM_F_DUMP_FILTERED 0x20 /* the dump was filtered as requested */

/* Modifiers of GET requests. */
#define NLM_F_ROOT 0x100 /* the whole table */
#define NLM_F_MATCH 0x200 /* every entry that matches */
#define NLM_F_ATOMIC 0x400 /* an atomic snapshot */
#define NLM_F_DUMP (NLM_F_ROOT | NLM_F_MATCH)

/* Modifiers of NEW requests. */
#define NLM_F_REPLACE 0x100 /* replace an existing entry */
#define NLM_F_EXCL 0x200 /* do not touch an existing entry */
#define NLM_F_CREATE 0x400 /* create when it does not exist */
#define NLM_F_APPEND 0x800 /* add to the end of the list */

/* Modifiers of DELETE requests. */
#define NLM_F_NONREC 0x100 /* do not delete recursively */
#define NLM_F_BULK 0x200 /* delete several objects */

/* Flags of an acknowledgement (NLMSG_ERROR). */
#define NLM_F_CAPPED 0x100 /* the request payload was not echoed */
#define NLM_F_ACK_TLVS 0x200 /* extended acknowledgement attributes follow */

#define NLMSG_ALIGNTO 4U
#define NLMSG_ALIGN(len) (((len) + NLMSG_ALIGNTO - 1) & ~(NLMSG_ALIGNTO - 1))
#define NLMSG_HDRLEN ((int)NLMSG_ALIGN(sizeof(struct nlmsghdr)))
#define NLMSG_LENGTH(len) ((len) + NLMSG_HDRLEN)
#define NLMSG_SPACE(len) NLMSG_ALIGN(NLMSG_LENGTH(len))
#define NLMSG_DATA(nlh) ((void *)(((char *)(nlh)) + NLMSG_HDRLEN))
#define NLMSG_NEXT(nlh, len)                          \
	((len) -= NLMSG_ALIGN((nlh)->nlmsg_len),      \
	 (struct nlmsghdr *)(((char *)(nlh)) +        \
			     NLMSG_ALIGN((nlh)->nlmsg_len)))
#define NLMSG_OK(nlh, len)                                  \
	((len) >= (int)sizeof(struct nlmsghdr) &&           \
	 (nlh)->nlmsg_len >= sizeof(struct nlmsghdr) &&     \
	 (__u64)(nlh)->nlmsg_len <= (__u64)(len))
#define NLMSG_PAYLOAD(nlh, len) ((nlh)->nlmsg_len - NLMSG_SPACE((len)))

/* Control message types (below NLMSG_MIN_TYPE). */
#define NLMSG_NOOP 0x1 /* nothing */
#define NLMSG_ERROR 0x2 /* error or acknowledgement */
#define NLMSG_DONE 0x3 /* end of a multipart message */
#define NLMSG_OVERRUN 0x4 /* data lost */

#define NLMSG_MIN_TYPE 0x10 /* below this: reserved control messages */

struct nlmsgerr {
	int error; /* 0: acknowledgement, otherwise -errno */
	struct nlmsghdr msg; /* the request it answers */
	/* followed by the request payload (unless NLM_F_CAPPED), then the
	 * extended acknowledgement attributes (NLM_F_ACK_TLVS) */
};

/* Extended acknowledgement attributes (NETLINK_EXT_ACK). */
enum nlmsgerr_attrs {
	NLMSGERR_ATTR_UNUSED,
	NLMSGERR_ATTR_MSG, /* string: what went wrong */
	NLMSGERR_ATTR_OFFS, /* u32: offset of the bad attribute in the request */
	NLMSGERR_ATTR_COOKIE, /* binary: per-request cookie */
	NLMSGERR_ATTR_POLICY, /* nested: the policy the attribute broke */
	NLMSGERR_ATTR_MISS_TYPE, /* u32: type of a missing attribute */
	NLMSGERR_ATTR_MISS_NEST, /* u32: offset of the nest it was missing in */
	__NLMSGERR_ATTR_MAX,
	NLMSGERR_ATTR_MAX = __NLMSGERR_ATTR_MAX - 1
};

/* Socket options of SOL_NETLINK. */
#define NETLINK_ADD_MEMBERSHIP 1
#define NETLINK_DROP_MEMBERSHIP 2
#define NETLINK_PKTINFO 3
#define NETLINK_BROADCAST_ERROR 4
#define NETLINK_NO_ENOBUFS 5
#define NETLINK_RX_RING 6
#define NETLINK_TX_RING 7
#define NETLINK_LISTEN_ALL_NSID 8
#define NETLINK_LIST_MEMBERSHIPS 9
#define NETLINK_CAP_ACK 10
#define NETLINK_EXT_ACK 11
#define NETLINK_GET_STRICT_CHK 12

/* Ancillary data of NETLINK_PKTINFO: the multicast group. */
struct nl_pktinfo {
	__u32 group;
};

struct nl_mmap_req {
	unsigned int nm_block_size;
	unsigned int nm_block_nr;
	unsigned int nm_frame_size;
	unsigned int nm_frame_nr;
};

struct nl_mmap_hdr {
	unsigned int nm_status;
	unsigned int nm_len;
	__u32 nm_group;
	__u32 nm_pid;
	__u32 nm_uid;
	__u32 nm_gid;
};

enum nl_mmap_status {
	NL_MMAP_STATUS_UNUSED,
	NL_MMAP_STATUS_RESERVED,
	NL_MMAP_STATUS_VALID,
	NL_MMAP_STATUS_COPY,
	NL_MMAP_STATUS_SKIP,
};

#ifndef __ALIGN_KERNEL
#define __ALIGN_KERNEL(x, a) \
	(((x) + ((__typeof__(x))(a) - 1)) & ~((__typeof__(x))(a) - 1))
#endif
#define NL_MMAP_MSG_ALIGNMENT NLMSG_ALIGNTO
#define NL_MMAP_MSG_ALIGN(sz) __ALIGN_KERNEL(sz, NL_MMAP_MSG_ALIGNMENT)
#define NL_MMAP_HDRLEN NL_MMAP_MSG_ALIGN(sizeof(struct nl_mmap_hdr))

#define NET_MAJOR 36

enum {
	NETLINK_UNCONNECTED = 0,
	NETLINK_CONNECTED,
};

/* Attributes: a header, the payload, padding to NLA_ALIGNTO.
 *
 *  <------- NLA_HDRLEN ------> <-- NLA_ALIGN(payload)-->
 * +---------------------+- - -+- - - - - - - - - -+- - -+
 * |        Header       | Pad |     Payload       | Pad |
 * |   (struct nlattr)   | ing |                   | ing |
 * +---------------------+- - -+- - - - - - - - - -+- - -+
 *  <-------------- nlattr->nla_len -------------->
 */
struct nlattr {
	__u16 nla_len;
	__u16 nla_type;
};

/* The two high bits of nla_type: the payload is nested attributes, the
 * payload is in network byte order. */
#define NLA_F_NESTED (1 << 15)
#define NLA_F_NET_BYTEORDER (1 << 14)
#define NLA_TYPE_MASK ~(NLA_F_NESTED | NLA_F_NET_BYTEORDER)

#define NLA_ALIGNTO 4
#define NLA_ALIGN(len) (((len) + NLA_ALIGNTO - 1) & ~(NLA_ALIGNTO - 1))
#define NLA_HDRLEN ((int)NLA_ALIGN(sizeof(struct nlattr)))

/* A 32-bit bit field and the bits of it that are meant. */
struct nla_bitfield32 {
	__u32 value;
	__u32 selector;
};

/* Policy introspection (generic netlink CTRL_CMD_GETPOLICY, the
 * NLMSGERR_ATTR_POLICY nest). */
enum netlink_attribute_type {
	NL_ATTR_TYPE_INVALID,
	NL_ATTR_TYPE_FLAG,
	NL_ATTR_TYPE_U8,
	NL_ATTR_TYPE_U16,
	NL_ATTR_TYPE_U32,
	NL_ATTR_TYPE_U64,
	NL_ATTR_TYPE_S8,
	NL_ATTR_TYPE_S16,
	NL_ATTR_TYPE_S32,
	NL_ATTR_TYPE_S64,
	NL_ATTR_TYPE_BINARY,
	NL_ATTR_TYPE_STRING,
	NL_ATTR_TYPE_NUL_STRING,
	NL_ATTR_TYPE_NESTED,
	NL_ATTR_TYPE_NESTED_ARRAY,
	NL_ATTR_TYPE_BITFIELD32,
	NL_ATTR_TYPE_SINT,
	NL_ATTR_TYPE_UINT,
};

enum netlink_policy_type_attr {
	NL_POLICY_TYPE_ATTR_UNSPEC,
	NL_POLICY_TYPE_ATTR_TYPE,
	NL_POLICY_TYPE_ATTR_MIN_VALUE_S,
	NL_POLICY_TYPE_ATTR_MAX_VALUE_S,
	NL_POLICY_TYPE_ATTR_MIN_VALUE_U,
	NL_POLICY_TYPE_ATTR_MAX_VALUE_U,
	NL_POLICY_TYPE_ATTR_MIN_LENGTH,
	NL_POLICY_TYPE_ATTR_MAX_LENGTH,
	NL_POLICY_TYPE_ATTR_POLICY_IDX,
	NL_POLICY_TYPE_ATTR_POLICY_MAXTYPE,
	NL_POLICY_TYPE_ATTR_BITFIELD32_MASK,
	NL_POLICY_TYPE_ATTR_PAD,
	NL_POLICY_TYPE_ATTR_MASK,
	__NL_POLICY_TYPE_ATTR_MAX,
	NL_POLICY_TYPE_ATTR_MAX = __NL_POLICY_TYPE_ATTR_MAX - 1
};

#ifdef __cplusplus
}
#endif

#endif /* _LIKEOS_UAPI_NETLINK_H */

// LikeOS — netlink: the kernel side of AF_NETLINK
//
// Netlink carries messages between the kernel and user space (and between
// user processes) over datagram sockets of family AF_NETLINK.  A message
// is a struct nlmsghdr followed by a family header and attributes (struct
// nlattr: type, length, payload, 4-byte aligned).  This header is the
// kernel API every netlink protocol uses: rtnetlink (NETLINK_ROUTE),
// generic netlink (NETLINK_GENERIC, kernel/net/netlink/genetlink.h) and
// the families built on it (nl80211).
//
// Building messages
// -----------------
//   skb = nlmsg_new(payload, 0)            an skb sized for the payload
//   nlh = nlmsg_put(skb, portid, seq, type, hdrlen, flags)
//         nla_put_u32(skb, ATTR, v) ...    attributes (-EMSGSIZE: no room)
//         nest = nla_nest_start(skb, ATTR); ...; nla_nest_end(skb, nest)
//   nlmsg_end(skb, nlh)                    fixes nlmsg_len
//   nlmsg_cancel(skb, nlh)                 drops a half-built message
//   nlmsg_unicast(ksk, skb, portid)        to one socket (consumes skb)
//   nlmsg_multicast(ksk, skb, 0, group, 0) to a group's listeners
// Every put returns 0 or -EMSGSIZE and never writes past the skb.
//
// Receiving requests
// ------------------
// A protocol's input(skb) runs in the sender's process context, no lock
// held, with NETLINK_CB(skb) describing the sender.  It normally calls
// netlink_rcv_skb(skb, handler): every complete message flagged
// NLM_F_REQUEST of type >= NLMSG_MIN_TYPE goes to handler(skb, nlh,
// extack); an error, or NLM_F_ACK, is answered with NLMSG_ERROR
// (netlink_ack), the extended acknowledgement attributes included when the
// socket set NETLINK_EXT_ACK.  A handler returning -EINTR started a dump
// and is not acknowledged.  Malformed messages (nlmsg_len below the header
// or beyond the data) end the batch silently, as everywhere.
//
// Attributes are parsed and validated against a policy (struct nla_policy,
// one entry per attribute type): nla_parse() / nlmsg_parse() strictly
// (unknown types, trailing bytes, wrong lengths of fixed-size types and a
// missing NLA_F_NESTED are errors), the _deprecated() forms liberally (old
// protocols).  Failures set extack (message, offending attribute, policy)
// and return -EINVAL or -ERANGE.
//
// Dumps
// -----
// netlink_dump_start(ksk, skb, nlh, &control) runs control.dump(skb, cb)
// whenever the requesting socket has room: first at once, then from its
// recvmsg() each time its queue drains below half of SO_RCVBUF.  dump()
// fills the skb with NLM_F_MULTI messages and returns skb->len while there
// is more to come, 0 when done, or -errno; the state between calls is
// kept in cb->args[] / cb->ctx (zeroed at start).  The NLMSG_DONE carrying
// the final status is added by the core; control.done(cb) runs at the end
// or when the socket is closed mid-dump.  One dump per socket at a time
// (-EBUSY).  Dump callbacks run in process context under the socket's dump
// mutex and may sleep and take the rtnl lock or a family mutex -- but no
// such lock may be held when netlink_dump_start() is called.
//
// Locking and context
// -------------------
// nlmsg_unicast / netlink_broadcast / nlmsg_multicast: any context but
// hard IRQ (they take spinlocks with interrupts off); the skb is always
// consumed.  A kernel sender never blocks: a full receiver loses the
// message and gets ENOBUFS on its next receive (unless it set
// NETLINK_NO_ENOBUFS), and is "congested" -- receives nothing more -- until
// it has read its queue empty.  Lock order: the socket's dump mutex ->
// protocol locks (rtnl, genl) -> the netlink table lock -> a socket's lock.
//
// Security: every message is length-checked before use; only privileged
// senders (capable() when they sent) pass the protocols' permission
// checks for configuration requests; no kernel pointer is ever copied to a
// message; a socket's queue is bounded by SO_RCVBUF.
//
// Copyright (C) 2026 The LikeOS Project

#ifndef LIKEOS_NET_NETLINK_H
#define LIKEOS_NET_NETLINK_H

#include <kernel/uapi/types.h>
#include <kernel/uapi/bug.h>
#include <kernel/net/skb.h>
#include <kernel/ke/syscall.h> // errno values (after skb.h: vfs.h first)

#ifndef EPROTONOSUPPORT
#define EPROTONOSUPPORT 93 // Protocol not supported
#endif

struct net_socket;
struct netlink_sock;
struct netlink_ksock;

/* ===========================================================================
 * The interface's binary format (the same values as the user-space netlink header)
 * ======================================================================== */

#define NETLINK_ROUTE 0
#define NETLINK_USERSOCK 2
#define NETLINK_SOCK_DIAG 4
#define NETLINK_KOBJECT_UEVENT 15
#define NETLINK_GENERIC 16
#define NETLINK_MAX_PROTOCOLS 32 // MAX_LINKS

struct sockaddr_nl {
	uint16_t nl_family; // AF_NETLINK
	uint16_t nl_pad;
	uint32_t nl_pid; // port id
	uint32_t nl_groups; // groups 1..32 as a mask
};

struct nlmsghdr {
	uint32_t nlmsg_len;
	uint16_t nlmsg_type;
	uint16_t nlmsg_flags;
	uint32_t nlmsg_seq;
	uint32_t nlmsg_pid;
};

#define NLM_F_REQUEST 0x01
#define NLM_F_MULTI 0x02
#define NLM_F_ACK 0x04
#define NLM_F_ECHO 0x08
#define NLM_F_DUMP_INTR 0x10
#define NLM_F_DUMP_FILTERED 0x20
#define NLM_F_ROOT 0x100
#define NLM_F_MATCH 0x200
#define NLM_F_ATOMIC 0x400
#define NLM_F_DUMP (NLM_F_ROOT | NLM_F_MATCH)
#define NLM_F_REPLACE 0x100
#define NLM_F_EXCL 0x200
#define NLM_F_CREATE 0x400
#define NLM_F_APPEND 0x800
#define NLM_F_NONREC 0x100
#define NLM_F_BULK 0x200
#define NLM_F_CAPPED 0x100
#define NLM_F_ACK_TLVS 0x200

#define NLMSG_ALIGNTO 4U
#define NLMSG_ALIGN(len) (((len) + NLMSG_ALIGNTO - 1) & ~(NLMSG_ALIGNTO - 1))
#define NLMSG_HDRLEN ((int)NLMSG_ALIGN(sizeof(struct nlmsghdr)))
#define NLMSG_LENGTH(len) ((len) + NLMSG_HDRLEN)
#define NLMSG_SPACE(len) NLMSG_ALIGN(NLMSG_LENGTH(len))
#define NLMSG_DATA(nlh) ((void *)(((char *)(nlh)) + NLMSG_HDRLEN))

#define NLMSG_NOOP 0x1
#define NLMSG_ERROR 0x2
#define NLMSG_DONE 0x3
#define NLMSG_OVERRUN 0x4
#define NLMSG_MIN_TYPE 0x10

struct nlmsgerr {
	int error;
	struct nlmsghdr msg;
};

#define NLMSGERR_ATTR_UNUSED 0
#define NLMSGERR_ATTR_MSG 1
#define NLMSGERR_ATTR_OFFS 2
#define NLMSGERR_ATTR_COOKIE 3
#define NLMSGERR_ATTR_POLICY 4
#define NLMSGERR_ATTR_MISS_TYPE 5
#define NLMSGERR_ATTR_MISS_NEST 6
#define NLMSGERR_ATTR_MAX 6

// SOL_NETLINK options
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

struct nl_pktinfo {
	uint32_t group;
};

struct nlattr {
	uint16_t nla_len;
	uint16_t nla_type;
};

#define NLA_F_NESTED (1 << 15)
#define NLA_F_NET_BYTEORDER (1 << 14)
#define NLA_TYPE_MASK ~(NLA_F_NESTED | NLA_F_NET_BYTEORDER)
#define NLA_ALIGNTO 4
#define NLA_ALIGN(len) (((len) + NLA_ALIGNTO - 1) & ~(NLA_ALIGNTO - 1))
#define NLA_HDRLEN ((int)NLA_ALIGN(sizeof(struct nlattr)))

struct nla_bitfield32 {
	uint32_t value;
	uint32_t selector;
};

// Policy introspection (NLMSGERR_ATTR_POLICY nest)
#define NL_ATTR_TYPE_INVALID 0
#define NL_ATTR_TYPE_FLAG 1
#define NL_ATTR_TYPE_U8 2
#define NL_ATTR_TYPE_U16 3
#define NL_ATTR_TYPE_U32 4
#define NL_ATTR_TYPE_U64 5
#define NL_ATTR_TYPE_S8 6
#define NL_ATTR_TYPE_S16 7
#define NL_ATTR_TYPE_S32 8
#define NL_ATTR_TYPE_S64 9
#define NL_ATTR_TYPE_BINARY 10
#define NL_ATTR_TYPE_STRING 11
#define NL_ATTR_TYPE_NUL_STRING 12
#define NL_ATTR_TYPE_NESTED 13
#define NL_ATTR_TYPE_NESTED_ARRAY 14
#define NL_ATTR_TYPE_BITFIELD32 15
#define NL_ATTR_TYPE_SINT 16
#define NL_ATTR_TYPE_UINT 17

#define NL_POLICY_TYPE_ATTR_UNSPEC 0
#define NL_POLICY_TYPE_ATTR_TYPE 1
#define NL_POLICY_TYPE_ATTR_MIN_VALUE_S 2
#define NL_POLICY_TYPE_ATTR_MAX_VALUE_S 3
#define NL_POLICY_TYPE_ATTR_MIN_VALUE_U 4
#define NL_POLICY_TYPE_ATTR_MAX_VALUE_U 5
#define NL_POLICY_TYPE_ATTR_MIN_LENGTH 6
#define NL_POLICY_TYPE_ATTR_MAX_LENGTH 7
#define NL_POLICY_TYPE_ATTR_POLICY_IDX 8
#define NL_POLICY_TYPE_ATTR_POLICY_MAXTYPE 9
#define NL_POLICY_TYPE_ATTR_BITFIELD32_MASK 10
#define NL_POLICY_TYPE_ATTR_PAD 11
#define NL_POLICY_TYPE_ATTR_MASK 12

/* ===========================================================================
 * Per-skb metadata (skb->cb) of a netlink message
 * ======================================================================== */

struct netlink_creds {
	int32_t pid; // the sender's process (0: the kernel)
	uint32_t uid;
	uint32_t gid;
};

struct netlink_skb_parms {
	struct netlink_sock *sk; // the sending user socket (requests), or NULL
	uint32_t portid; // the sender's port id (0: the kernel)
	uint32_t dst_group; // multicast group it was sent to, 0: unicast
	uint32_t flags; // NETLINK_SKB_*
	int32_t nsid;
	struct netlink_creds creds;
	uint8_t sender_capable; // the sender was privileged when it sent
};
#define NETLINK_SKB_DST 0x8 // the sender named its destination
#define NETLINK_CB(skb) (*(struct netlink_skb_parms *)&((skb)->cb))
BUILD_BUG_ON(sizeof(struct netlink_skb_parms) > SKB_CB_SIZE);

// The sender of `skb' was privileged (CAP_NET_ADMIN and the like).
static inline int netlink_capable(const sk_buff_t *skb)
{
	return NETLINK_CB(skb).sender_capable != 0;
}
#define netlink_net_capable(skb, cap) netlink_capable(skb)
// The sender of request `skb' asked for strict checking of its GET
// requests (NETLINK_GET_STRICT_CHK).
int netlink_strict_get_check(const sk_buff_t *skb);
#define netlink_ns_capable(skb, ns, cap) netlink_capable(skb)

/* ===========================================================================
 * Extended acknowledgement
 * ======================================================================== */

#define NETLINK_MAX_COOKIE_LEN 20
#define NETLINK_MAX_FMTMSG_LEN 80

struct nla_policy;

struct netlink_ext_ack {
	const char *_msg; // static string (or _msg_buf)
	const struct nlattr *bad_attr; // inside the request
	const struct nla_policy *policy; // the policy it broke
	const struct nlattr *miss_nest;
	uint16_t miss_type;
	uint8_t cookie[NETLINK_MAX_COOKIE_LEN];
	uint8_t cookie_len;
	char _msg_buf[NETLINK_MAX_FMTMSG_LEN];
};

#define NL_SET_ERR_MSG(extack, msg)                     \
	do {                                            \
		struct netlink_ext_ack *__ea = (extack); \
		if (__ea)                               \
			__ea->_msg = (msg);             \
	} while (0)
#define NL_SET_ERR_MSG_MOD(extack, msg) NL_SET_ERR_MSG(extack, msg)
#define NL_SET_BAD_ATTR_POLICY(extack, attr, pol)         \
	do {                                              \
		struct netlink_ext_ack *__ea = (extack);   \
		if (__ea) {                               \
			__ea->bad_attr = (attr);          \
			__ea->policy = (pol);             \
		}                                         \
	} while (0)
#define NL_SET_BAD_ATTR(extack, attr) NL_SET_BAD_ATTR_POLICY(extack, attr, NULL)
#define NL_SET_ERR_MSG_ATTR_POL(extack, attr, pol, msg)   \
	do {                                              \
		struct netlink_ext_ack *__ea = (extack);   \
		if (__ea) {                               \
			__ea->_msg = (msg);               \
			__ea->bad_attr = (attr);          \
			__ea->policy = (pol);             \
		}                                         \
	} while (0)
#define NL_SET_ERR_MSG_ATTR(extack, attr, msg) \
	NL_SET_ERR_MSG_ATTR_POL(extack, attr, NULL, msg)
// A formatted message (kept in the ext_ack itself).
void netlink_ext_ack_fmt(struct netlink_ext_ack *extack, const char *fmt, ...);
#define NL_SET_ERR_MSG_FMT(extack, fmt, ...) \
	netlink_ext_ack_fmt(extack, fmt, ##__VA_ARGS__)
#define NL_SET_ERR_MSG_FMT_MOD NL_SET_ERR_MSG_FMT
#define NL_SET_ERR_ATTR_MISS(extack, nest, type)           \
	do {                                               \
		struct netlink_ext_ack *__ea = (extack);    \
		if (__ea) {                                \
			__ea->miss_nest = (nest);          \
			__ea->miss_type = (type);          \
		}                                          \
	} while (0)
/* tb[type] must be present (in `nest', NULL: the message): otherwise the
 * extack names it as missing and the macro is true. */
#define NL_REQ_ATTR_CHECK(extack, nest, tb, type)             \
	({                                                    \
		struct nlattr **__tb = (tb);                  \
		uint32_t __attr = (type);                     \
		int __retval = 0;                             \
		if (!__tb[__attr]) {                          \
			NL_SET_ERR_ATTR_MISS(extack, nest, __attr); \
			__retval = 1;                         \
		}                                             \
		__retval;                                     \
	})

/* ===========================================================================
 * Attribute policies
 * ======================================================================== */

enum {
	NLA_UNSPEC, // any payload; length at least .len
	NLA_U8,
	NLA_U16,
	NLA_U32,
	NLA_U64,
	NLA_STRING, // up to .len bytes (a trailing NUL not counted)
	NLA_FLAG, // no payload; presence is the value
	NLA_MSECS, // u64 milliseconds
	NLA_NESTED, // attributes of .nested_policy (maxtype .len)
	NLA_NESTED_ARRAY, // nests of .nested_policy, each an element
	NLA_NUL_STRING, // NUL-terminated within .len + 1
	NLA_BINARY, // at most .len bytes (0: any)
	NLA_S8,
	NLA_S16,
	NLA_S32,
	NLA_S64,
	NLA_BITFIELD32, // struct nla_bitfield32, bits within .bitfield32_valid
	NLA_REJECT, // never allowed (.reject_message)
	NLA_BE16,
	NLA_BE32,
	NLA_SINT, // signed, 4 or 8 bytes
	NLA_UINT, // unsigned, 4 or 8 bytes
	__NLA_TYPE_MAX,
};
#define NLA_TYPE_MAX (__NLA_TYPE_MAX - 1)

enum nla_policy_validation {
	NLA_VALIDATE_NONE,
	NLA_VALIDATE_RANGE, // .min <= value <= .max (length for NLA_BINARY)
	NLA_VALIDATE_RANGE_WARN_TOO_LONG, // binary: too long only warned of
	NLA_VALIDATE_MIN,
	NLA_VALIDATE_MAX,
	NLA_VALIDATE_MASK, // no bits outside .mask
	NLA_VALIDATE_RANGE_PTR, // .range / .range_signed
	NLA_VALIDATE_FUNCTION, // .validate(attr, extack)
};

struct netlink_range_validation {
	uint64_t min, max;
};

struct netlink_range_validation_signed {
	int64_t min, max;
};

struct nla_policy {
	uint8_t type; // NLA_*
	uint8_t validation_type; // NLA_VALIDATE_*
	uint16_t len; // see the type
	union {
		/* policy[0]: attributes from this type on are checked
		 * strictly even by a liberal parse. */
		uint16_t strict_start_type;
		const uint32_t bitfield32_valid;
		const uint32_t mask;
		const char *reject_message;
		const struct nla_policy *nested_policy;
		const struct netlink_range_validation *range;
		const struct netlink_range_validation_signed *range_signed;
		struct {
			int16_t min, max;
		};
		int (*validate)(const struct nlattr *attr,
				struct netlink_ext_ack *extack);
	};
};

#define NLA_POLICY_ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define _NLA_POLICY_NESTED(maxattr, policy) \
	{ .type = NLA_NESTED, .len = (maxattr), .nested_policy = (policy) }
#define _NLA_POLICY_NESTED_ARRAY(maxattr, policy)                         \
	{                                                                 \
		.type = NLA_NESTED_ARRAY, .len = (maxattr),               \
		.nested_policy = (policy)                                 \
	}
#define NLA_POLICY_NESTED(policy) \
	_NLA_POLICY_NESTED(NLA_POLICY_ARRAY_SIZE(policy) - 1, policy)
#define NLA_POLICY_NESTED_ARRAY(policy) \
	_NLA_POLICY_NESTED_ARRAY(NLA_POLICY_ARRAY_SIZE(policy) - 1, policy)
#define NLA_POLICY_BITFIELD32(valid) \
	{ .type = NLA_BITFIELD32, .bitfield32_valid = (valid) }
#define NLA_POLICY_REJECT_MSG(msg) \
	{ .type = NLA_REJECT, .reject_message = (msg) }
#define NLA_POLICY_RANGE(tp, _min, _max)                                  \
	{                                                                 \
		.type = (tp), .validation_type = NLA_VALIDATE_RANGE,      \
		.min = (_min), .max = (_max)                              \
	}
#define NLA_POLICY_FULL_RANGE(tp, _range)                                 \
	{                                                                 \
		.type = (tp), .validation_type = NLA_VALIDATE_RANGE_PTR,  \
		.range = (_range)                                         \
	}
#define NLA_POLICY_FULL_RANGE_SIGNED(tp, _range)                          \
	{                                                                 \
		.type = (tp), .validation_type = NLA_VALIDATE_RANGE_PTR,  \
		.range_signed = (_range)                                  \
	}
#define NLA_POLICY_MIN(tp, _min) \
	{ .type = (tp), .validation_type = NLA_VALIDATE_MIN, .min = (_min) }
#define NLA_POLICY_MAX(tp, _max) \
	{ .type = (tp), .validation_type = NLA_VALIDATE_MAX, .max = (_max) }
#define NLA_POLICY_MASK(tp, _mask) \
	{ .type = (tp), .validation_type = NLA_VALIDATE_MASK, .mask = (_mask) }
#define NLA_POLICY_VALIDATE_FN(tp, fn, ...)                               \
	{                                                                 \
		.type = (tp), .validation_type = NLA_VALIDATE_FUNCTION,   \
		.validate = (fn), .len = __VA_ARGS__ + 0                  \
	}
#define NLA_POLICY_EXACT_LEN(_len) NLA_POLICY_RANGE(NLA_BINARY, _len, _len)
#define NLA_POLICY_EXACT_LEN_WARN(_len)                                   \
	{                                                                 \
		.type = NLA_BINARY,                                       \
		.validation_type = NLA_VALIDATE_RANGE_WARN_TOO_LONG,      \
		.min = (_len), .max = (_len)                              \
	}
#define NLA_POLICY_MIN_LEN(_len) NLA_POLICY_MIN(NLA_BINARY, _len)
#define NLA_POLICY_MAX_LEN(_len) NLA_POLICY_MAX(NLA_BINARY, _len)
#define NLA_POLICY_ETH_ADDR NLA_POLICY_EXACT_LEN(6)
#define NLA_POLICY_ETH_ADDR_COMPAT NLA_POLICY_EXACT_LEN_WARN(6)

// How strictly a parse validates (combinations of the bits).
#define NL_VALIDATE_LIBERAL 0
#define NL_VALIDATE_TRAILING 0x01 // no bytes after the last attribute
#define NL_VALIDATE_MAXTYPE 0x02 // no unknown attribute types
#define NL_VALIDATE_UNSPEC 0x04 // no attributes of policy type NLA_UNSPEC
#define NL_VALIDATE_STRICT_ATTRS 0x08 // fixed-size types: exact length
#define NL_VALIDATE_NESTED 0x10 // NLA_F_NESTED set exactly on nests
#define NL_VALIDATE_DEPRECATED_STRICT \
	(NL_VALIDATE_TRAILING | NL_VALIDATE_MAXTYPE)
#define NL_VALIDATE_STRICT                                         \
	(NL_VALIDATE_TRAILING | NL_VALIDATE_MAXTYPE |              \
	 NL_VALIDATE_UNSPEC | NL_VALIDATE_STRICT_ATTRS |           \
	 NL_VALIDATE_NESTED)

#define NL_MAX_POLICY_DEPTH 10 // nesting levels a policy may describe

/* Parse the attributes at [head, head + len) into tb[0..maxtype] (NULL
 * where absent; tb may be NULL to validate only), each checked against
 * policy[type] (policy may be NULL).  `validate' is NL_VALIDATE_*.
 * 0, -EINVAL or -ERANGE (extack says why). */
int __nla_parse(struct nlattr **tb, int maxtype, const struct nlattr *head,
		int len, const struct nla_policy *policy, unsigned int validate,
		struct netlink_ext_ack *extack);
int __nla_validate(const struct nlattr *head, int len, int maxtype,
		   const struct nla_policy *policy, unsigned int validate,
		   struct netlink_ext_ack *extack);

/* ===========================================================================
 * Attributes: access
 * ======================================================================== */

static inline int nla_attr_size(int payload)
{
	return NLA_HDRLEN + payload;
}

static inline int nla_total_size(int payload)
{
	return NLA_ALIGN(nla_attr_size(payload));
}

static inline int nla_padlen(int payload)
{
	return nla_total_size(payload) - nla_attr_size(payload);
}

static inline int nla_type(const struct nlattr *nla)
{
	return nla->nla_type & NLA_TYPE_MASK;
}

static inline void *nla_data(const struct nlattr *nla)
{
	return (char *)nla + NLA_HDRLEN;
}

static inline uint16_t nla_len(const struct nlattr *nla)
{
	return nla->nla_len - NLA_HDRLEN;
}

static inline int nla_ok(const struct nlattr *nla, int remaining)
{
	return remaining >= (int)sizeof(*nla) &&
	       nla->nla_len >= sizeof(*nla) && nla->nla_len <= remaining;
}

static inline struct nlattr *nla_next(const struct nlattr *nla, int *remaining)
{
	unsigned int totlen = NLA_ALIGN(nla->nla_len);

	*remaining -= totlen;
	return (struct nlattr *)((char *)nla + totlen);
}

static inline int nla_is_last(const struct nlattr *nla, int rem)
{
	return nla->nla_len == rem;
}

#define nla_for_each_attr(pos, head, len, rem)                        \
	for (pos = (head), rem = (len); nla_ok(pos, rem);             \
	     pos = nla_next(pos, &(rem)))
#define nla_for_each_attr_type(pos, type, head, len, rem) \
	nla_for_each_attr(pos, head, len, rem)            \
		if (nla_type(pos) == (type))
#define nla_for_each_nested(pos, nla, rem) \
	nla_for_each_attr(pos, (struct nlattr *)nla_data(nla), nla_len(nla), rem)
#define nla_for_each_nested_type(pos, type, nla, rem) \
	nla_for_each_nested(pos, nla, rem)           \
		if (nla_type(pos) == (type))

static inline uint8_t nla_get_u8(const struct nlattr *nla)
{
	return *(const uint8_t *)nla_data(nla);
}

static inline uint16_t nla_get_u16(const struct nlattr *nla)
{
	uint16_t v;

	__builtin_memcpy(&v, nla_data(nla), sizeof(v));
	return v;
}

static inline uint32_t nla_get_u32(const struct nlattr *nla)
{
	uint32_t v;

	__builtin_memcpy(&v, nla_data(nla), sizeof(v));
	return v;
}

static inline uint64_t nla_get_u64(const struct nlattr *nla)
{
	uint64_t v;

	__builtin_memcpy(&v, nla_data(nla), sizeof(v));
	return v;
}

static inline int8_t nla_get_s8(const struct nlattr *nla)
{
	return (int8_t)nla_get_u8(nla);
}

static inline int16_t nla_get_s16(const struct nlattr *nla)
{
	return (int16_t)nla_get_u16(nla);
}

static inline int32_t nla_get_s32(const struct nlattr *nla)
{
	return (int32_t)nla_get_u32(nla);
}

static inline int64_t nla_get_s64(const struct nlattr *nla)
{
	return (int64_t)nla_get_u64(nla);
}

static inline uint16_t nla_get_be16(const struct nlattr *nla)
{
	return nla_get_u16(nla); // the raw (network order) value
}

static inline uint32_t nla_get_be32(const struct nlattr *nla)
{
	return nla_get_u32(nla);
}

static inline uint32_t nla_get_in_addr(const struct nlattr *nla)
{
	return nla_get_u32(nla); // network order
}

static inline int nla_get_flag(const struct nlattr *nla)
{
	return nla != NULL;
}

static inline uint64_t nla_get_msecs(const struct nlattr *nla)
{
	return nla_get_u64(nla);
}

// NLA_UINT / NLA_SINT: 4 or 8 bytes.
static inline uint64_t nla_get_uint(const struct nlattr *nla)
{
	return nla_len(nla) == sizeof(uint32_t) ? nla_get_u32(nla) :
						  nla_get_u64(nla);
}

static inline int64_t nla_get_sint(const struct nlattr *nla)
{
	return nla_len(nla) == sizeof(int32_t) ? nla_get_s32(nla) :
						 nla_get_s64(nla);
}

static inline struct nla_bitfield32 nla_get_bitfield32(const struct nlattr *nla)
{
	struct nla_bitfield32 v;

	__builtin_memcpy(&v, nla_data(nla), sizeof(v));
	return v;
}

#define nla_get_u8_default(nla, d) ((nla) ? nla_get_u8(nla) : (d))
#define nla_get_u16_default(nla, d) ((nla) ? nla_get_u16(nla) : (d))
#define nla_get_u32_default(nla, d) ((nla) ? nla_get_u32(nla) : (d))
#define nla_get_u64_default(nla, d) ((nla) ? nla_get_u64(nla) : (d))
#define nla_get_s32_default(nla, d) ((nla) ? nla_get_s32(nla) : (d))

// Copy at most `count' bytes of the payload; the number copied.
int nla_memcpy(void *dest, const struct nlattr *src, int count);
/* Copy a string attribute into dst (size bytes, always terminated).  The
 * length copied, or -E2BIG when it had to be truncated. */
int nla_strscpy(char *dst, const struct nlattr *nla, size_t dstsize);
// Compare a string attribute with `str' (strcmp semantics).
int nla_strcmp(const struct nlattr *nla, const char *str);
int nla_memcmp(const struct nlattr *nla, const void *data, size_t size);
// The first attribute of type `attrtype' in [head, head + len), or NULL.
struct nlattr *nla_find(const struct nlattr *head, int len, int attrtype);
static inline struct nlattr *nla_find_nested(const struct nlattr *nla,
					     int attrtype)
{
	return nla_find(nla_data(nla), nla_len(nla), attrtype);
}

static inline int nla_parse(struct nlattr **tb, int maxtype,
			    const struct nlattr *head, int len,
			    const struct nla_policy *policy,
			    struct netlink_ext_ack *extack)
{
	return __nla_parse(tb, maxtype, head, len, policy, NL_VALIDATE_STRICT,
			   extack);
}

static inline int nla_parse_deprecated(struct nlattr **tb, int maxtype,
				       const struct nlattr *head, int len,
				       const struct nla_policy *policy,
				       struct netlink_ext_ack *extack)
{
	return __nla_parse(tb, maxtype, head, len, policy,
			   NL_VALIDATE_LIBERAL, extack);
}

static inline int nla_parse_deprecated_strict(struct nlattr **tb, int maxtype,
					      const struct nlattr *head,
					      int len,
					      const struct nla_policy *policy,
					      struct netlink_ext_ack *extack)
{
	return __nla_parse(tb, maxtype, head, len, policy,
			   NL_VALIDATE_DEPRECATED_STRICT, extack);
}

static inline int nla_parse_nested(struct nlattr **tb, int maxtype,
				   const struct nlattr *nla,
				   const struct nla_policy *policy,
				   struct netlink_ext_ack *extack)
{
	if (!(nla->nla_type & NLA_F_NESTED)) {
		NL_SET_ERR_MSG_ATTR(extack, nla, "NLA_F_NESTED is missing");
		return -EINVAL;
	}
	return __nla_parse(tb, maxtype, nla_data(nla), nla_len(nla), policy,
			   NL_VALIDATE_STRICT, extack);
}

static inline int nla_parse_nested_deprecated(struct nlattr **tb, int maxtype,
					      const struct nlattr *nla,
					      const struct nla_policy *policy,
					      struct netlink_ext_ack *extack)
{
	return __nla_parse(tb, maxtype, nla_data(nla), nla_len(nla), policy,
			   NL_VALIDATE_LIBERAL, extack);
}

static inline int nla_validate(const struct nlattr *head, int len, int maxtype,
			       const struct nla_policy *policy,
			       struct netlink_ext_ack *extack)
{
	return __nla_validate(head, len, maxtype, policy, NL_VALIDATE_STRICT,
			      extack);
}

static inline int nla_validate_nested(const struct nlattr *start, int maxtype,
				      const struct nla_policy *policy,
				      struct netlink_ext_ack *extack)
{
	if (!(start->nla_type & NLA_F_NESTED)) {
		NL_SET_ERR_MSG_ATTR(extack, start, "NLA_F_NESTED is missing");
		return -EINVAL;
	}
	return __nla_validate(nla_data(start), nla_len(start), maxtype,
			      policy, NL_VALIDATE_STRICT, extack);
}

static inline int nla_validate_nested_deprecated(
	const struct nlattr *start, int maxtype,
	const struct nla_policy *policy, struct netlink_ext_ack *extack)
{
	return __nla_validate(nla_data(start), nla_len(start), maxtype,
			      policy, NL_VALIDATE_LIBERAL, extack);
}

/* ===========================================================================
 * Attributes: building
 * ======================================================================== */

/* This machine loads unaligned 64-bit values efficiently, so 64-bit
 * attributes are never padded (the pad attribute type is accepted for
 * interface compatibility and unused). */
static inline int nla_need_padding_for_64bit(const sk_buff_t *skb)
{
	(void)skb;
	return 0;
}

static inline int nla_total_size_64bit(int payload)
{
	return NLA_ALIGN(nla_attr_size(payload));
}

// Reserve an attribute of `attrlen' payload bytes (zeroed padding); the
// caller fills nla_data().  NULL without room.
struct nlattr *nla_reserve(sk_buff_t *skb, int attrtype, int attrlen);
struct nlattr *nla_reserve_64bit(sk_buff_t *skb, int attrtype, int attrlen,
				 int padattr);
void *nla_reserve_nohdr(sk_buff_t *skb, int attrlen);
int nla_put(sk_buff_t *skb, int attrtype, int attrlen, const void *data);
int nla_put_64bit(sk_buff_t *skb, int attrtype, int attrlen, const void *data,
		  int padattr);
// Raw payload without a header (aligned).
int nla_put_nohdr(sk_buff_t *skb, int attrlen, const void *data);
// Append raw bytes to the message (not aligned).
int nla_append(sk_buff_t *skb, int attrlen, const void *data);

static inline int nla_put_u8(sk_buff_t *skb, int attrtype, uint8_t value)
{
	return nla_put(skb, attrtype, sizeof(value), &value);
}

static inline int nla_put_u16(sk_buff_t *skb, int attrtype, uint16_t value)
{
	return nla_put(skb, attrtype, sizeof(value), &value);
}

static inline int nla_put_u32(sk_buff_t *skb, int attrtype, uint32_t value)
{
	return nla_put(skb, attrtype, sizeof(value), &value);
}

static inline int nla_put_u64_64bit(sk_buff_t *skb, int attrtype,
				    uint64_t value, int padattr)
{
	return nla_put_64bit(skb, attrtype, sizeof(value), &value, padattr);
}

static inline int nla_put_s8(sk_buff_t *skb, int attrtype, int8_t value)
{
	return nla_put(skb, attrtype, sizeof(value), &value);
}

static inline int nla_put_s16(sk_buff_t *skb, int attrtype, int16_t value)
{
	return nla_put(skb, attrtype, sizeof(value), &value);
}

static inline int nla_put_s32(sk_buff_t *skb, int attrtype, int32_t value)
{
	return nla_put(skb, attrtype, sizeof(value), &value);
}

static inline int nla_put_s64(sk_buff_t *skb, int attrtype, int64_t value,
			      int padattr)
{
	return nla_put_64bit(skb, attrtype, sizeof(value), &value, padattr);
}

// NLA_UINT / NLA_SINT: 4 bytes when the value fits, else 8.
static inline int nla_put_uint(sk_buff_t *skb, int attrtype, uint64_t value)
{
	uint32_t v32 = (uint32_t)value;

	if (value == v32)
		return nla_put_u32(skb, attrtype, v32);
	return nla_put(skb, attrtype, sizeof(value), &value);
}

static inline int nla_put_sint(sk_buff_t *skb, int attrtype, int64_t value)
{
	int32_t v32 = (int32_t)value;

	if (value == v32)
		return nla_put_s32(skb, attrtype, v32);
	return nla_put(skb, attrtype, sizeof(value), &value);
}

static inline int nla_put_be16(sk_buff_t *skb, int attrtype, uint16_t value)
{
	return nla_put(skb, attrtype, sizeof(value), &value);
}

static inline int nla_put_be32(sk_buff_t *skb, int attrtype, uint32_t value)
{
	return nla_put(skb, attrtype, sizeof(value), &value);
}

static inline int nla_put_net16(sk_buff_t *skb, int attrtype, uint16_t value)
{
	return nla_put_be16(skb, attrtype | NLA_F_NET_BYTEORDER, value);
}

static inline int nla_put_net32(sk_buff_t *skb, int attrtype, uint32_t value)
{
	return nla_put_be32(skb, attrtype | NLA_F_NET_BYTEORDER, value);
}

static inline int nla_put_in_addr(sk_buff_t *skb, int attrtype, uint32_t addr)
{
	return nla_put_be32(skb, attrtype, addr); // network order
}

static inline int nla_put_flag(sk_buff_t *skb, int attrtype)
{
	return nla_put(skb, attrtype, 0, NULL);
}

static inline int nla_put_msecs(sk_buff_t *skb, int attrtype, uint64_t msecs,
				int padattr)
{
	return nla_put_u64_64bit(skb, attrtype, msecs, padattr);
}

static inline int nla_put_bitfield32(sk_buff_t *skb, int attrtype,
				     uint32_t value, uint32_t selector)
{
	struct nla_bitfield32 tmp = { value, selector };

	return nla_put(skb, attrtype, sizeof(tmp), &tmp);
}

// A NUL-terminated string (the NUL included).
int nla_put_string(sk_buff_t *skb, int attrtype, const char *str);

/* Nests: the start (NULL without room) sets NLA_F_NESTED (the _noflag
 * form does not); the end fixes the length and returns skb->len. */
struct nlattr *nla_nest_start_noflag(sk_buff_t *skb, int attrtype);
static inline struct nlattr *nla_nest_start(sk_buff_t *skb, int attrtype)
{
	return nla_nest_start_noflag(skb, attrtype | NLA_F_NESTED);
}
int nla_nest_end(sk_buff_t *skb, struct nlattr *start);
void nla_nest_cancel(sk_buff_t *skb, struct nlattr *start);

/* ===========================================================================
 * Messages
 * ======================================================================== */

/* The size an skb for one netlink message of a usual size gets (a little
 * under a page with every header), and the largest one dumps use. */
#define NLMSG_GOODSIZE 3776
#define NLMSG_DEFAULT_SIZE (NLMSG_GOODSIZE - NLMSG_HDRLEN)
#define NLMSG_DUMP_MAX 32768

static inline int nlmsg_msg_size(int payload)
{
	return NLMSG_HDRLEN + payload;
}

static inline int nlmsg_total_size(int payload)
{
	return NLMSG_ALIGN(nlmsg_msg_size(payload));
}

static inline int nlmsg_padlen(int payload)
{
	return nlmsg_total_size(payload) - nlmsg_msg_size(payload);
}

static inline void *nlmsg_data(const struct nlmsghdr *nlh)
{
	return (unsigned char *)nlh + NLMSG_HDRLEN;
}

static inline int nlmsg_len(const struct nlmsghdr *nlh)
{
	return (int)nlh->nlmsg_len - NLMSG_HDRLEN;
}

static inline struct nlattr *nlmsg_attrdata(const struct nlmsghdr *nlh,
					    int hdrlen)
{
	unsigned char *data = nlmsg_data(nlh);

	return (struct nlattr *)(data + NLMSG_ALIGN(hdrlen));
}

static inline int nlmsg_attrlen(const struct nlmsghdr *nlh, int hdrlen)
{
	return nlmsg_len(nlh) - NLMSG_ALIGN(hdrlen);
}

static inline int nlmsg_ok(const struct nlmsghdr *nlh, int remaining)
{
	return remaining >= (int)sizeof(struct nlmsghdr) &&
	       nlh->nlmsg_len >= sizeof(struct nlmsghdr) &&
	       nlh->nlmsg_len <= (uint32_t)remaining;
}

static inline struct nlmsghdr *nlmsg_next(const struct nlmsghdr *nlh,
					  int *remaining)
{
	int totlen = NLMSG_ALIGN(nlh->nlmsg_len);

	*remaining -= totlen;
	return (struct nlmsghdr *)((unsigned char *)nlh + totlen);
}

#define nlmsg_for_each_msg(pos, head, len, rem) \
	for (pos = head, rem = len; nlmsg_ok(pos, rem); pos = nlmsg_next(pos, &(rem)))
#define nlmsg_for_each_attr(pos, nlh, hdrlen, rem)                      \
	nla_for_each_attr(pos, nlmsg_attrdata(nlh, hdrlen),             \
			  nlmsg_attrlen(nlh, hdrlen), rem)

static inline struct nlmsghdr *nlmsg_hdr(const sk_buff_t *skb)
{
	return (struct nlmsghdr *)skb->data;
}

// Parse a message's attributes (after `hdrlen' bytes of family header).
int __nlmsg_parse(const struct nlmsghdr *nlh, int hdrlen, struct nlattr **tb,
		  int maxtype, const struct nla_policy *policy,
		  unsigned int validate, struct netlink_ext_ack *extack);
static inline int nlmsg_parse(const struct nlmsghdr *nlh, int hdrlen,
			      struct nlattr **tb, int maxtype,
			      const struct nla_policy *policy,
			      struct netlink_ext_ack *extack)
{
	return __nlmsg_parse(nlh, hdrlen, tb, maxtype, policy,
			     NL_VALIDATE_STRICT, extack);
}

static inline int nlmsg_parse_deprecated(const struct nlmsghdr *nlh,
					 int hdrlen, struct nlattr **tb,
					 int maxtype,
					 const struct nla_policy *policy,
					 struct netlink_ext_ack *extack)
{
	return __nlmsg_parse(nlh, hdrlen, tb, maxtype, policy,
			     NL_VALIDATE_LIBERAL, extack);
}

static inline int nlmsg_parse_deprecated_strict(
	const struct nlmsghdr *nlh, int hdrlen, struct nlattr **tb,
	int maxtype, const struct nla_policy *policy,
	struct netlink_ext_ack *extack)
{
	return __nlmsg_parse(nlh, hdrlen, tb, maxtype, policy,
			     NL_VALIDATE_DEPRECATED_STRICT, extack);
}

static inline struct nlattr *nlmsg_find_attr(const struct nlmsghdr *nlh,
					     int hdrlen, int attrtype)
{
	return nla_find(nlmsg_attrdata(nlh, hdrlen),
			nlmsg_attrlen(nlh, hdrlen), attrtype);
}

/* A new skb for a message of `payload' bytes (more fit; it has at least
 * nlmsg_total_size(payload) of room).  `flags' is accepted for interface
 * compatibility (allocation is the same in every context the netlink
 * paths run in).  NULL without memory. */
sk_buff_t *nlmsg_new(size_t payload, unsigned int flags);
static inline void nlmsg_free(sk_buff_t *skb)
{
	skb_put(skb);
}

/* Start a message: the header and `payload' bytes of family header
 * (zeroed).  NULL without room. */
struct nlmsghdr *nlmsg_put(sk_buff_t *skb, uint32_t portid, uint32_t seq,
			   int type, int payload, int flags);
// Room for `size' more bytes in the current message (zeroed), or NULL.
void *nlmsg_append(sk_buff_t *skb, uint32_t size);
// Finish a message: nlmsg_len covers everything appended since nlh.
static inline void nlmsg_end(sk_buff_t *skb, struct nlmsghdr *nlh)
{
	nlh->nlmsg_len = (uint32_t)(skb->tail - (uint8_t *)nlh);
}
// Drop everything from `mark' (a message or an attribute) on.
void nlmsg_trim(sk_buff_t *skb, const void *mark);
static inline void nlmsg_cancel(sk_buff_t *skb, struct nlmsghdr *nlh)
{
	nlmsg_trim(skb, nlh);
}

/* ===========================================================================
 * Kernel sockets, delivery, acknowledgements
 * ======================================================================== */

// netlink_kernel_cfg.flags
#define NL_CFG_F_NONROOT_RECV 0x1 // anybody may join the groups
#define NL_CFG_F_NONROOT_SEND 0x2 // anybody may send to groups / ports

struct netlink_kernel_cfg {
	unsigned int groups; // multicast groups (ids 1..groups)
	unsigned int flags; // NL_CFG_F_*
	// A message from user space (process context, no lock held).
	void (*input)(sk_buff_t *skb);
	// A socket joins / leaves `group': 0 or -errno (join refused).
	int (*bind)(int group);
	void (*unbind)(int group);
};

/* The protocol's kernel socket (port id 0).  Boot time; NULL when the
 * protocol is taken or invalid. */
struct netlink_ksock *netlink_kernel_create(int unit,
					    const struct netlink_kernel_cfg *cfg);
// Grow the protocol's group count (generic netlink families).  0/-errno.
int netlink_change_ngroups(struct netlink_ksock *ksk, unsigned int groups);
unsigned int netlink_ngroups(const struct netlink_ksock *ksk);

/* To the socket with port id `portid' (the skb is consumed).  The kernel
 * never waits: `nonblock' is accepted for compatibility.  The byte count,
 * -ECONNREFUSED (no such port), -EAGAIN (its queue is full: it gets
 * ENOBUFS). */
int netlink_unicast(struct netlink_ksock *ksk, sk_buff_t *skb,
		    uint32_t portid, int nonblock);
/* To every listener of `group' except port `portid' (when non-zero); the
 * skb is consumed.  0 when delivered to at least one, -ESRCH to none,
 * -ENOBUFS when a listener that asked for delivery errors
 * (NETLINK_BROADCAST_ERROR) lost it. */
int netlink_broadcast(struct netlink_ksock *ksk, sk_buff_t *skb,
		      uint32_t portid, uint32_t group, unsigned int allocation);
// Does `group' have a listener?  (A cheap test before building a message.)
int netlink_has_listeners(struct netlink_ksock *ksk, unsigned int group);
// Raise an error (positive errno) on every listener of `group'.
void netlink_set_err(struct netlink_ksock *ksk, uint32_t portid,
		     uint32_t group, int code);

static inline int nlmsg_unicast(struct netlink_ksock *ksk, sk_buff_t *skb,
				uint32_t portid)
{
	int err = netlink_unicast(ksk, skb, portid, 1);

	return err > 0 ? 0 : err;
}

static inline int nlmsg_multicast(struct netlink_ksock *ksk, sk_buff_t *skb,
				  uint32_t portid, unsigned int group,
				  unsigned int flags)
{
	int err;

	NETLINK_CB(skb).dst_group = group;
	err = netlink_broadcast(ksk, skb, portid, group, flags);
	return err > 0 ? 0 : err;
}

/* A notification to `group', and to the requester `portid' as well when
 * `report' (NLM_F_ECHO).  The skb is consumed. */
int nlmsg_notify(struct netlink_ksock *ksk, sk_buff_t *skb, uint32_t portid,
		 unsigned int group, int report, unsigned int flags);

static inline int nlmsg_report(const struct nlmsghdr *nlh)
{
	return nlh ? !!(nlh->nlmsg_flags & NLM_F_ECHO) : 0;
}

/* Answer request `nlh' of `in_skb' with NLMSG_ERROR (err 0: an
 * acknowledgement), the request echoed unless the socket set
 * NETLINK_CAP_ACK, the extack attributes when it set NETLINK_EXT_ACK. */
void netlink_ack(sk_buff_t *in_skb, struct nlmsghdr *nlh, int err,
		 const struct netlink_ext_ack *extack);
// Run every request of a received skb through `cb' (see above).
int netlink_rcv_skb(sk_buff_t *skb,
		    int (*cb)(sk_buff_t *, struct nlmsghdr *,
			      struct netlink_ext_ack *));

/* ===========================================================================
 * Dumps
 * ======================================================================== */

struct netlink_callback {
	sk_buff_t *skb; // the request (NETLINK_CB: the requester)
	const struct nlmsghdr *nlh; // the request message
	int (*dump)(sk_buff_t *skb, struct netlink_callback *cb);
	int (*done)(struct netlink_callback *cb);
	void *data; // control.data (generic netlink: its dump info)
	struct netlink_ext_ack *extack; // during dump(): for NLMSG_DONE
	uint16_t family;
	uint16_t answer_flags;
	uint32_t min_dump_alloc; // dump skbs of at least this size
	unsigned int prev_seq, seq; // nl_dump_check_consistent()
	int flags;
	uint8_t strict_check; // the requester set NETLINK_GET_STRICT_CHK
	union {
		uint8_t ctx[48];
		long args[6];
	};
};

struct netlink_dump_control {
	int (*start)(struct netlink_callback *cb); // 0 or -errno (no dump)
	int (*dump)(sk_buff_t *skb, struct netlink_callback *cb);
	int (*done)(struct netlink_callback *cb);
	void *data;
	uint32_t min_dump_alloc;
	int flags;
};

/* Start a dump for request `nlh' of `skb' (see above).  -EINTR: started
 * (the request is not acknowledged); otherwise the error to acknowledge
 * with.  Process context, no rtnl/genl lock held. */
int netlink_dump_start(struct netlink_ksock *ksk, sk_buff_t *skb,
		       const struct nlmsghdr *nlh,
		       struct netlink_dump_control *control);

/* Mark the message NLM_F_DUMP_INTR when cb->seq changed since the last
 * message (the dumped data changed under the dump). */
static inline void nl_dump_check_consistent(struct netlink_callback *cb,
					    struct nlmsghdr *nlh)
{
	if (cb->prev_seq && cb->seq != cb->prev_seq)
		nlh->nlmsg_flags |= NLM_F_DUMP_INTR;
	cb->prev_seq = cb->seq;
}

// A message answering the dump request (its port id and sequence).
static inline struct nlmsghdr *nlmsg_put_answer(sk_buff_t *skb,
						struct netlink_callback *cb,
						int type, int payload,
						int flags)
{
	return nlmsg_put(skb, NETLINK_CB(cb->skb).portid, cb->nlh->nlmsg_seq,
			 type, payload, flags);
}

/* ===========================================================================
 * Policy description for extended acknowledgements
 * ======================================================================== */

/* Write the nested description of attribute policy `pt' as attribute
 * `nestattr' (NL_POLICY_TYPE_ATTR_*).  0 or -EMSGSIZE. */
int netlink_policy_dump_write_attr(sk_buff_t *skb, const struct nla_policy *pt,
				   int nestattr);
int netlink_policy_dump_attr_size_estimate(const struct nla_policy *pt);

/* ===========================================================================
 * Internal: the socket family (af_netlink.c) and the protocols' init
 * ======================================================================== */

/* Release notification (the wireless core drops what a socket set up --
 * frame registrations, owned interfaces, connections -- when it goes
 * away).  fn(protocol, portid) runs in process context, no lock held,
 * after a bound socket left every table.  Registered at start-up; the
 * list only grows. */
struct netlink_release_notifier {
	struct netlink_release_notifier *next;
	void (*fn)(int protocol, uint32_t portid);
};
void netlink_register_release_notifier(struct netlink_release_notifier *nb);

void genl_init(void); // genetlink.c
void rtnetlink_init(void); // rtnetlink.c

#endif // LIKEOS_NET_NETLINK_H

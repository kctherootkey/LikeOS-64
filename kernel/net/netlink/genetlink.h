// LikeOS — generic netlink (NETLINK_GENERIC): the family API
//
// A generic netlink family is a named set of commands with attribute
// policies and multicast groups, multiplexed over NETLINK_GENERIC: its
// messages carry the family id as nlmsg_type, then struct genlmsghdr
// (cmd, version), the family's own header (hdrsize bytes) and attributes.
// User space finds a family by name with the controller family "nlctrl"
// (CTRL_CMD_GETFAMILY), which reports its id, version, header size,
// maximum attribute, commands and multicast groups (name and id).
//
// Defining a family (nl80211 is the model):
//
//   static const struct nla_policy my_policy[MY_ATTR_MAX + 1] = { ... };
//   static const struct genl_ops my_ops[] = {
//       { .cmd = MY_CMD_GET, .doit = my_get, .dumpit = my_dump,
//         .validate = GENL_DONT_VALIDATE_STRICT | GENL_DONT_VALIDATE_DUMP },
//       { .cmd = MY_CMD_SET, .doit = my_set, .flags = GENL_UNS_ADMIN_PERM,
//         .internal_flags = MY_FLAG_NEED_DEV },
//   };
//   static const struct genl_multicast_group my_mcgrps[] = {
//       [MY_MCGRP_CONFIG] = { .name = "config" },
//       [MY_MCGRP_SCAN] = { .name = "scan" },
//   };
//   static struct genl_family my_family = {
//       .name = "my", .version = 1, .maxattr = MY_ATTR_MAX,
//       .policy = my_policy, .netnsok = true, .parallel_ops = true,
//       .pre_doit = my_pre_doit, .post_doit = my_post_doit,
//       .ops = my_ops, .n_ops = ARRAY_SIZE(my_ops),
//       .small_ops = ..., .n_small_ops = ...,
//       .mcgrps = my_mcgrps, .n_mcgrps = ARRAY_SIZE(my_mcgrps),
//       .resv_start_op = MY_CMD_LAST_OLD + 1,
//   };
//   genl_register_family(&my_family);       // boot or driver init
//
// Requests (process context, the sender's):
//   * The message must hold the family header: shorter is -EINVAL.  An
//     unknown command is -EOPNOTSUPP; NLM_F_DUMP needs a dumpit, otherwise
//     a doit is needed (-EOPNOTSUPP).
//   * GENL_ADMIN_PERM / GENL_UNS_ADMIN_PERM in op->flags: the sender must
//     have been privileged (-EPERM).
//   * Attributes are parsed against the op's policy (op->policy and
//     op->maxattr when set, else the family's) into info->attrs[0..max]:
//     strictly, unless the op asks for GENL_DONT_VALIDATE_STRICT -- which
//     only commands below family->resv_start_op may (registration refuses
//     the flag on newer commands).  The attrs array is allocated per
//     request; no attribute pointer outlives the call.
//   * pre_doit(ops, skb, info) runs first (its error is the answer),
//     then doit(skb, info), then post_doit(ops, skb, info) -- post_doit
//     only when pre_doit succeeded.  `ops' is the command resolved to a
//     struct genl_split_ops (its internal_flags are the op's).
//   * Families without parallel_ops run every doit and every dump batch
//     under the genl mutex (one at a time); parallel ones lock
//     themselves (nl80211: rtnl + the wiphy lock in pre_doit).
//   * Dumps: genl_dumpit_info(cb) / genl_info_dump(cb)->attrs hold the
//     parsed request (unless GENL_DONT_VALIDATE_DUMP); the op's start(cb)
//     runs first, dumpit(skb, cb) per batch, done(cb) at the end.  State
//     between batches goes in cb->args[] / cb->ctx, never cb->data.
//
// Replies and events:
//   msg = genlmsg_new(NLMSG_DEFAULT_SIZE, GFP_KERNEL);
//   hdr = genlmsg_put_reply(msg, info, &my_family, 0, MY_CMD_NEW);
//         ... nla_put_*(msg, ...) ...
//   genlmsg_end(msg, hdr);
//   return genlmsg_reply(msg, info);            // to the requester
//   genlmsg_multicast(&my_family, msg, 0, MY_MCGRP_SCAN, GFP_KERNEL);
// Group numbers passed here are the family's own (indexes into mcgrps);
// the global ids user space joins are mcgrp_offset + index.  A group
// marked GENL_MCAST_CAP_NET_ADMIN / _SYS_ADMIN may only be joined by a
// privileged socket.  genl_has_listeners() avoids building events nobody
// would receive.
//
// The send functions consume the skb, never sleep and take only
// spinlocks: they may be called from any context but hard IRQ, with the
// family's own locks held.
//
// Copyright (C) 2026 The LikeOS Project

#ifndef LIKEOS_NET_GENETLINK_H
#define LIKEOS_NET_GENETLINK_H

#include <kernel/net/netlink/netlink.h>

/* ---- the interface's values (the user-space header's) ---- */
#define GENL_NAMSIZ 16
#define GENL_MIN_ID NLMSG_MIN_TYPE
#define GENL_MAX_ID 1023

struct genlmsghdr {
	uint8_t cmd;
	uint8_t version;
	uint16_t reserved;
};

#define GENL_HDRLEN NLMSG_ALIGN(sizeof(struct genlmsghdr))

// op->flags (also reported in CTRL_ATTR_OP_FLAGS)
#define GENL_ADMIN_PERM 0x01
#define GENL_CMD_CAP_DO 0x02
#define GENL_CMD_CAP_DUMP 0x04
#define GENL_CMD_CAP_HASPOL 0x08
#define GENL_UNS_ADMIN_PERM 0x10

#define GENL_ID_CTRL NLMSG_MIN_TYPE
#define GENL_ID_VFS_DQUOT (NLMSG_MIN_TYPE + 1)
#define GENL_ID_PMCRAID (NLMSG_MIN_TYPE + 2)
#define GENL_START_ALLOC (NLMSG_MIN_TYPE + 3)

#define CTRL_CMD_UNSPEC 0
#define CTRL_CMD_NEWFAMILY 1
#define CTRL_CMD_DELFAMILY 2
#define CTRL_CMD_GETFAMILY 3
#define CTRL_CMD_NEWOPS 4
#define CTRL_CMD_DELOPS 5
#define CTRL_CMD_GETOPS 6
#define CTRL_CMD_NEWMCAST_GRP 7
#define CTRL_CMD_DELMCAST_GRP 8
#define CTRL_CMD_GETMCAST_GRP 9
#define CTRL_CMD_GETPOLICY 10

#define CTRL_ATTR_UNSPEC 0
#define CTRL_ATTR_FAMILY_ID 1
#define CTRL_ATTR_FAMILY_NAME 2
#define CTRL_ATTR_VERSION 3
#define CTRL_ATTR_HDRSIZE 4
#define CTRL_ATTR_MAXATTR 5
#define CTRL_ATTR_OPS 6
#define CTRL_ATTR_MCAST_GROUPS 7
#define CTRL_ATTR_POLICY 8
#define CTRL_ATTR_OP_POLICY 9
#define CTRL_ATTR_OP 10
#define CTRL_ATTR_MAX 10

#define CTRL_ATTR_OP_UNSPEC 0
#define CTRL_ATTR_OP_ID 1
#define CTRL_ATTR_OP_FLAGS 2

#define CTRL_ATTR_MCAST_GRP_UNSPEC 0
#define CTRL_ATTR_MCAST_GRP_NAME 1
#define CTRL_ATTR_MCAST_GRP_ID 2

/* ---- families ---- */

// op->validate: what a parse may skip (commands below resv_start_op only)
#define GENL_DONT_VALIDATE_STRICT 0x01 // liberal attribute parse (doit)
#define GENL_DONT_VALIDATE_DUMP 0x02 // no attribute parse for dumps
#define GENL_DONT_VALIDATE_DUMP_STRICT 0x04 // liberal parse for dumps

// genl_multicast_group.flags
#define GENL_MCAST_CAP_NET_ADMIN 0x01 // joining needs privilege
#define GENL_MCAST_CAP_SYS_ADMIN 0x02

#define GENL_MAX_FAMILIES 64
#define GENL_MAX_GROUPS 256 // global multicast group ids 1..255

struct genl_multicast_group {
	char name[GENL_NAMSIZ];
	uint8_t flags; // GENL_MCAST_CAP_*
};

struct genl_family;
struct genl_split_ops;

struct genl_info {
	uint32_t snd_seq;
	uint32_t snd_portid; // the requester (replies go here)
	const struct genl_family *family;
	const struct nlmsghdr *nlhdr;
	struct genlmsghdr *genlhdr;
	struct nlattr **attrs; // [0..maxattr], NULL where absent
	void *user_ptr[2]; // the family's (pre_doit -> doit -> post_doit)
	struct netlink_ext_ack *extack;
};

struct genl_ops {
	int (*doit)(sk_buff_t *skb, struct genl_info *info);
	int (*start)(struct netlink_callback *cb);
	int (*dumpit)(sk_buff_t *skb, struct netlink_callback *cb);
	int (*done)(struct netlink_callback *cb);
	const struct nla_policy *policy; // NULL: the family's
	unsigned int maxattr;
	uint8_t cmd;
	uint8_t internal_flags; // the family's own, for pre/post_doit
	uint8_t flags; // GENL_ADMIN_PERM, GENL_UNS_ADMIN_PERM
	uint8_t validate; // GENL_DONT_VALIDATE_*
};

// A command without start/done and with the family's policy.
struct genl_small_ops {
	int (*doit)(sk_buff_t *skb, struct genl_info *info);
	int (*dumpit)(sk_buff_t *skb, struct netlink_callback *cb);
	uint8_t cmd;
	uint8_t internal_flags;
	uint8_t flags;
	uint8_t validate;
};

/* One kind (do or dump, GENL_CMD_CAP_DO / _DUMP in flags) of a command:
 * what pre_doit/post_doit are given, and what a family may declare
 * directly (split_ops). */
struct genl_split_ops {
	union {
		struct {
			int (*pre_doit)(const struct genl_split_ops *ops,
					sk_buff_t *skb,
					struct genl_info *info);
			int (*doit)(sk_buff_t *skb, struct genl_info *info);
			void (*post_doit)(const struct genl_split_ops *ops,
					  sk_buff_t *skb,
					  struct genl_info *info);
		};
		struct {
			int (*start)(struct netlink_callback *cb);
			int (*dumpit)(sk_buff_t *skb,
				      struct netlink_callback *cb);
			int (*done)(struct netlink_callback *cb);
		};
	};
	const struct nla_policy *policy;
	unsigned int maxattr;
	uint8_t cmd;
	uint8_t internal_flags;
	uint8_t flags; // GENL_ADMIN_PERM ... | GENL_CMD_CAP_DO / _DUMP
	uint8_t validate;
};

struct genl_family {
	unsigned int hdrsize; // the family header after genlmsghdr
	char name[GENL_NAMSIZ];
	unsigned int version;
	unsigned int maxattr;
	uint8_t netnsok; // accepted (there are no namespaces)
	uint8_t parallel_ops; // the family locks itself
	uint8_t n_ops;
	uint8_t n_small_ops;
	uint8_t n_split_ops;
	uint8_t n_mcgrps;
	uint8_t resv_start_op; // commands from here on are parsed strictly
	const struct nla_policy *policy; // the default policy
	int (*pre_doit)(const struct genl_split_ops *ops, sk_buff_t *skb,
			struct genl_info *info);
	void (*post_doit)(const struct genl_split_ops *ops, sk_buff_t *skb,
			  struct genl_info *info);
	int (*bind)(int mcgrp); // a socket joins mcgrps[mcgrp]
	void (*unbind)(int mcgrp);
	const struct genl_ops *ops;
	const struct genl_small_ops *small_ops;
	const struct genl_split_ops *split_ops;
	const struct genl_multicast_group *mcgrps;
	void *module; // accepted, unused (everything is built in)
	/* private: set by registration */
	int id;
	unsigned int mcgrp_offset;
	volatile int inflight; // doit calls running
	uint8_t registered;
};

/* Register a family: validates its commands (unique, each with a doit or
 * a dumpit; no GENL_DONT_VALIDATE_* from resv_start_op on) and groups
 * (named, unique), gives it an id and its group ids, announces it to the
 * controller's "notify" group.  Process context.  0, -EEXIST (the name
 * is taken), -EINVAL, -ENOSPC (ids or groups exhausted). */
int genl_register_family(struct genl_family *family);
/* Unregister: no new request finds it; waits for the doit calls in
 * progress.  Process context, no genl or family lock held. */
int genl_unregister_family(const struct genl_family *family);

/* ---- messages ---- */

static inline int genlmsg_msg_size(int payload)
{
	return GENL_HDRLEN + payload;
}

static inline int genlmsg_total_size(int payload)
{
	return NLMSG_ALIGN(genlmsg_msg_size(payload));
}

static inline sk_buff_t *genlmsg_new(size_t payload, unsigned int flags)
{
	return nlmsg_new((size_t)genlmsg_total_size((int)payload), flags);
}

/* Start a message of `family': netlink header, genlmsghdr, family header.
 * The family header (user header) pointer, NULL without room. */
void *genlmsg_put(sk_buff_t *skb, uint32_t portid, uint32_t seq,
		  const struct genl_family *family, int flags, uint8_t cmd);

static inline void *genlmsg_put_reply(sk_buff_t *skb, struct genl_info *info,
				      const struct genl_family *family,
				      int flags, uint8_t cmd)
{
	return genlmsg_put(skb, info->snd_portid, info->snd_seq, family, flags,
			   cmd);
}

static inline struct nlmsghdr *genlmsg_nlhdr(void *user_hdr)
{
	return (struct nlmsghdr *)((char *)user_hdr - GENL_HDRLEN -
				   NLMSG_HDRLEN);
}

static inline void genlmsg_end(sk_buff_t *skb, void *hdr)
{
	nlmsg_end(skb, genlmsg_nlhdr(hdr));
}

static inline void genlmsg_cancel(sk_buff_t *skb, void *hdr)
{
	if (hdr)
		nlmsg_cancel(skb, genlmsg_nlhdr(hdr));
}

static inline void *genlmsg_data(const struct genlmsghdr *gnlh)
{
	return (unsigned char *)gnlh + GENL_HDRLEN;
}

static inline int genlmsg_len(const struct genlmsghdr *gnlh)
{
	const struct nlmsghdr *nlh =
		(const struct nlmsghdr *)((const unsigned char *)gnlh -
					  NLMSG_HDRLEN);

	return (int)nlh->nlmsg_len - GENL_HDRLEN - NLMSG_HDRLEN;
}

static inline int genlmsg_parse(const struct nlmsghdr *nlh,
				const struct genl_family *family,
				struct nlattr **tb, int maxtype,
				const struct nla_policy *policy,
				struct netlink_ext_ack *extack)
{
	return nlmsg_parse(nlh, family->hdrsize + GENL_HDRLEN, tb, maxtype,
			   policy, extack);
}

static inline int genlmsg_parse_deprecated(const struct nlmsghdr *nlh,
					   const struct genl_family *family,
					   struct nlattr **tb, int maxtype,
					   const struct nla_policy *policy,
					   struct netlink_ext_ack *extack)
{
	return nlmsg_parse_deprecated(nlh, family->hdrsize + GENL_HDRLEN, tb,
				      maxtype, policy, extack);
}

static inline void genl_dump_check_consistent(struct netlink_callback *cb,
					      void *user_hdr)
{
	nl_dump_check_consistent(cb, genlmsg_nlhdr(user_hdr));
}

// To one port / the requester (the skb is consumed).  0 or -errno.
int genlmsg_unicast(void *net, sk_buff_t *skb, uint32_t portid);
static inline int genlmsg_reply(sk_buff_t *skb, struct genl_info *info)
{
	return genlmsg_unicast(NULL, skb, info->snd_portid);
}

/* To the family's group `group' (an index into mcgrps), except port
 * `portid' (0: none).  The skb is consumed.  0, -ESRCH (no listener),
 * -EINVAL. */
int genlmsg_multicast(const struct genl_family *family, sk_buff_t *skb,
		      uint32_t portid, unsigned int group, unsigned int flags);
static inline int genlmsg_multicast_netns(const struct genl_family *family,
					  void *net, sk_buff_t *skb,
					  uint32_t portid, unsigned int group,
					  unsigned int flags)
{
	(void)net;
	return genlmsg_multicast(family, skb, portid, group, flags);
}

static inline int genlmsg_multicast_allns(const struct genl_family *family,
					  sk_buff_t *skb, uint32_t portid,
					  unsigned int group)
{
	return genlmsg_multicast(family, skb, portid, group, 0);
}

// An event for the group that is also echoed to the requester when it
// asked (NLM_F_ECHO).  The skb is consumed.
void genl_notify(const struct genl_family *family, sk_buff_t *skb,
		 struct genl_info *info, uint32_t group, unsigned int flags);

int genl_has_listeners(const struct genl_family *family, void *net,
		       unsigned int group);

/* ---- dumps ---- */

struct genl_dumpit_info {
	struct genl_split_ops op;
	struct genl_info info;
};

static inline const struct genl_dumpit_info *
genl_dumpit_info(struct netlink_callback *cb)
{
	return (const struct genl_dumpit_info *)cb->data;
}

static inline const struct genl_info *genl_info_dump(struct netlink_callback *cb)
{
	return &genl_dumpit_info(cb)->info;
}

/* ---- odds and ends ---- */

static inline void *genl_info_net(const struct genl_info *info)
{
	(void)info;
	return NULL; // one network namespace
}

static inline void *genl_info_userhdr(const struct genl_info *info)
{
	return (uint8_t *)info->genlhdr + GENL_HDRLEN;
}

#define GENL_REQ_ATTR_CHECK(info, attr) \
	NL_REQ_ATTR_CHECK((info)->extack, NULL, (info)->attrs, attr)
#define GENL_SET_ERR_MSG(info, msg) NL_SET_ERR_MSG((info)->extack, msg)
#define GENL_SET_ERR_MSG_FMT(info, msg, ...) \
	NL_SET_ERR_MSG_FMT((info)->extack, msg, ##__VA_ARGS__)

/* The genl mutex: held around every doit and dump batch of a family
 * without parallel_ops. */
void genl_lock(void);
void genl_unlock(void);

#endif // LIKEOS_NET_GENETLINK_H

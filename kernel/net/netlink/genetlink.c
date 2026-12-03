// LikeOS — generic netlink: families, command dispatch, the controller
//
// See genetlink.h for the family API.  Here:
//   * the family table (ids, names, multicast group ids), changed under
//     genl_reg_mutex and read under genl_fam_lock (a spinlock) -- a request
//     takes a hold on its family (inflight) for the doit call, so an
//     unregistration waits for the calls in progress;
//   * the request path: family by nlmsg_type, command by genlmsghdr.cmd,
//     permission, attribute parse, pre_doit/doit/post_doit or a dump;
//   * the controller family "nlctrl" (GENL_ID_CTRL): CTRL_CMD_GETFAMILY by
//     id or name and as a dump, and the NEWFAMILY / DELFAMILY /
//     NEWMCAST_GRP / DELMCAST_GRP events on its "notify" group.
//
// Lock order: genl_reg_mutex -> genl_mutex -> genl_fam_lock.  The dump
// mutex of a socket comes before genl_mutex (netlink.h): a dump is never
// started with genl_mutex held.
//
// Copyright (C) 2026 The LikeOS Project

#include <kernel/net/netlink/genetlink.h>
#include <kernel/net/net.h>
#include <kernel/ke/mutex.h>
#include <kernel/ke/sched.h>
#include <kernel/ke/cred.h>
#include <kernel/ke/hrtimer.h>
#include <kernel/mm/memory.h>
#include <kernel/io/console.h>
#include <kernel/uapi/bug.h>

static struct netlink_ksock *genl_ksk;
static DEFINE_MUTEX(genl_mutex); // non-parallel families' requests
static DEFINE_MUTEX(genl_reg_mutex); // registration
static spinlock_t genl_fam_lock = SPINLOCK_INIT("genl_families");
static struct genl_family *genl_fams[GENL_MAX_FAMILIES];
/* Global multicast group ids in use (bit per id).  0 is no group; the
 * controller's "notify" group is GENL_ID_CTRL; the two fixed family ids
 * after it are kept free as everywhere. */
static uint64_t genl_groups_used[GENL_MAX_GROUPS / 64];

static struct genl_family genl_ctrl;

void genl_lock(void)
{
	mutex_lock(&genl_mutex);
}

void genl_unlock(void)
{
	mutex_unlock(&genl_mutex);
}

static void genl_op_lock(const struct genl_family *family)
{
	if (!family->parallel_ops)
		genl_lock();
}

static void genl_op_unlock(const struct genl_family *family)
{
	if (!family->parallel_ops)
		genl_unlock();
}

static int genl_name_len(const char *name)
{
	int n = 0;

	while (n < GENL_NAMSIZ && name[n])
		n++;
	return n;
}

static int genl_name_eq(const char *a, const char *b)
{
	for (int i = 0; i < GENL_NAMSIZ; i++) {
		if (a[i] != b[i])
			return 0;
		if (!a[i])
			return 1;
	}
	return 1;
}

/* ===========================================================================
 * The family table
 * ======================================================================== */

static struct genl_family *genl_find_byid_locked(int id)
{
	for (int i = 0; i < GENL_MAX_FAMILIES; i++)
		if (genl_fams[i] && genl_fams[i]->id == id)
			return genl_fams[i];
	return NULL;
}

static struct genl_family *genl_find_byname_locked(const char *name)
{
	for (int i = 0; i < GENL_MAX_FAMILIES; i++)
		if (genl_fams[i] && genl_name_eq(genl_fams[i]->name, name))
			return genl_fams[i];
	return NULL;
}

/* The registered family with id `id', with a hold for the request
 * (genl_family_put), or NULL. */
static struct genl_family *genl_family_get(int id)
{
	struct genl_family *f;
	uint64_t fl;

	spin_lock_irqsave(&genl_fam_lock, &fl);
	f = genl_find_byid_locked(id);
	if (f)
		__atomic_fetch_add(&f->inflight, 1, __ATOMIC_ACQ_REL);
	spin_unlock_irqrestore(&genl_fam_lock, fl);
	return f;
}

static void genl_family_put(struct genl_family *f)
{
	__atomic_fetch_sub(&f->inflight, 1, __ATOMIC_ACQ_REL);
}

/* The family owning global group `group' and the index within it. */
static struct genl_family *genl_find_group_locked(unsigned int group,
						  unsigned int *idx)
{
	for (int i = 0; i < GENL_MAX_FAMILIES; i++) {
		struct genl_family *f = genl_fams[i];

		if (!f || !f->n_mcgrps)
			continue;
		if (group >= f->mcgrp_offset &&
		    group < f->mcgrp_offset + f->n_mcgrps) {
			*idx = group - f->mcgrp_offset;
			return f;
		}
	}
	return NULL;
}

static int group_used(unsigned int id)
{
	return (genl_groups_used[id / 64] >> (id % 64)) & 1;
}

static void group_set(unsigned int id, int on)
{
	if (on)
		genl_groups_used[id / 64] |= 1ULL << (id % 64);
	else
		genl_groups_used[id / 64] &= ~(1ULL << (id % 64));
}

/* A run of `n' free group ids (genl_reg_mutex held): the first, or 0. */
static unsigned int genl_alloc_groups(unsigned int n)
{
	for (unsigned int start = 1; start + n <= GENL_MAX_GROUPS; start++) {
		unsigned int k;

		for (k = 0; k < n; k++)
			if (group_used(start + k))
				break;
		if (k == n) {
			for (k = 0; k < n; k++)
				group_set(start + k, 1);
			return start;
		}
		start += k; // skip past the used one
	}
	return 0;
}

/* ===========================================================================
 * Messages
 * ======================================================================== */

void *genlmsg_put(sk_buff_t *skb, uint32_t portid, uint32_t seq,
		  const struct genl_family *family, int flags, uint8_t cmd)
{
	struct nlmsghdr *nlh;
	struct genlmsghdr *hdr;

	nlh = nlmsg_put(skb, portid, seq, family->id,
			(int)(GENL_HDRLEN + family->hdrsize), flags);
	if (!nlh)
		return NULL;
	hdr = (struct genlmsghdr *)nlmsg_data(nlh);
	hdr->cmd = cmd;
	hdr->version = (uint8_t)family->version;
	hdr->reserved = 0;
	return (char *)hdr + GENL_HDRLEN;
}

int genlmsg_unicast(void *net, sk_buff_t *skb, uint32_t portid)
{
	(void)net;
	return nlmsg_unicast(genl_ksk, skb, portid);
}

int genlmsg_multicast(const struct genl_family *family, sk_buff_t *skb,
		      uint32_t portid, unsigned int group, unsigned int flags)
{
	if (!family->registered || group >= family->n_mcgrps) {
		WARN_ON_ONCE(group >= family->n_mcgrps);
		nlmsg_free(skb);
		return -EINVAL;
	}
	return nlmsg_multicast(genl_ksk, skb, portid,
			       family->mcgrp_offset + group, flags);
}

void genl_notify(const struct genl_family *family, sk_buff_t *skb,
		 struct genl_info *info, uint32_t group, unsigned int flags)
{
	if (!family->registered || group >= family->n_mcgrps) {
		WARN_ON_ONCE(group >= family->n_mcgrps);
		nlmsg_free(skb);
		return;
	}
	(void)nlmsg_notify(genl_ksk, skb, info ? info->snd_portid : 0,
			   family->mcgrp_offset + group,
			   info ? nlmsg_report(info->nlhdr) : 0, flags);
}

int genl_has_listeners(const struct genl_family *family, void *net,
		       unsigned int group)
{
	(void)net;
	if (!family->registered || group >= family->n_mcgrps)
		return 0;
	return netlink_has_listeners(genl_ksk, family->mcgrp_offset + group);
}

/* ===========================================================================
 * The controller: messages
 * ======================================================================== */

static void genl_op_from_full(const struct genl_family *family,
			      const struct genl_ops *full, int dump,
			      struct genl_split_ops *op)
{
	mm_memset(op, 0, sizeof(*op));
	if (dump) {
		op->start = full->start;
		op->dumpit = full->dumpit;
		op->done = full->done;
	} else {
		op->pre_doit = family->pre_doit;
		op->doit = full->doit;
		op->post_doit = family->post_doit;
	}
	if (dump && (full->validate & GENL_DONT_VALIDATE_DUMP)) {
		op->policy = NULL;
		op->maxattr = 0;
	} else {
		op->policy = full->policy ? full->policy : family->policy;
		op->maxattr = full->maxattr ? full->maxattr : family->maxattr;
	}
	op->cmd = full->cmd;
	op->internal_flags = full->internal_flags;
	op->flags = full->flags | (dump ? GENL_CMD_CAP_DUMP : GENL_CMD_CAP_DO);
	op->validate = full->validate;
}

static void genl_op_from_small(const struct genl_family *family,
			       const struct genl_small_ops *small, int dump,
			       struct genl_split_ops *op)
{
	mm_memset(op, 0, sizeof(*op));
	if (dump) {
		op->dumpit = small->dumpit;
	} else {
		op->pre_doit = family->pre_doit;
		op->doit = small->doit;
		op->post_doit = family->post_doit;
	}
	if (dump && (small->validate & GENL_DONT_VALIDATE_DUMP)) {
		op->policy = NULL;
		op->maxattr = 0;
	} else {
		op->policy = family->policy;
		op->maxattr = family->maxattr;
	}
	op->cmd = small->cmd;
	op->internal_flags = small->internal_flags;
	op->flags = small->flags | (dump ? GENL_CMD_CAP_DUMP : GENL_CMD_CAP_DO);
	op->validate = small->validate;
}

/* Command `cmd' of `family' for a do (dump = 0) or a dump, as a split op.
 * 0 or -EOPNOTSUPP (no such command, or it has no handler of the kind). */
static int genl_get_cmd(uint8_t cmd, int dump, const struct genl_family *family,
			struct genl_split_ops *op)
{
	for (int i = 0; i < family->n_ops; i++) {
		const struct genl_ops *o = &family->ops[i];

		if (o->cmd != cmd)
			continue;
		if (dump ? !o->dumpit : !o->doit)
			return -EOPNOTSUPP;
		genl_op_from_full(family, o, dump, op);
		return 0;
	}
	for (int i = 0; i < family->n_small_ops; i++) {
		const struct genl_small_ops *o = &family->small_ops[i];

		if (o->cmd != cmd)
			continue;
		if (dump ? !o->dumpit : !o->doit)
			return -EOPNOTSUPP;
		genl_op_from_small(family, o, dump, op);
		return 0;
	}
	for (int i = 0; i < family->n_split_ops; i++) {
		const struct genl_split_ops *o = &family->split_ops[i];
		uint8_t kind = dump ? GENL_CMD_CAP_DUMP : GENL_CMD_CAP_DO;

		if (o->cmd != cmd || !(o->flags & kind))
			continue;
		*op = *o;
		return 0;
	}
	return -EOPNOTSUPP;
}

/* What CTRL_ATTR_OP_FLAGS says about command `cmd' (0: no such). */
static uint32_t genl_cmd_flags(const struct genl_family *family, uint8_t cmd)
{
	struct genl_split_ops op;
	uint32_t flags = 0;

	if (!genl_get_cmd(cmd, 0, family, &op)) {
		flags |= op.flags & ~(uint32_t)GENL_CMD_CAP_DUMP;
		if (op.policy)
			flags |= GENL_CMD_CAP_HASPOL;
	}
	if (!genl_get_cmd(cmd, 1, family, &op)) {
		flags |= op.flags & ~(uint32_t)GENL_CMD_CAP_DO;
		if (op.policy)
			flags |= GENL_CMD_CAP_HASPOL;
	}
	return flags;
}

static int ctrl_fill_ops(const struct genl_family *family, sk_buff_t *skb)
{
	struct nlattr *nla_ops;
	int idx = 1;
	uint8_t seen[32];

	if (!family->n_ops && !family->n_small_ops && !family->n_split_ops)
		return 0;
	mm_memset(seen, 0, sizeof(seen));
	nla_ops = nla_nest_start_noflag(skb, CTRL_ATTR_OPS);
	if (!nla_ops)
		return -EMSGSIZE;
	/* Every command once, whichever table declares it (split ops may
	 * declare one twice: do and dump). */
	for (int t = 0; t < 3; t++) {
		int n = t == 0 ? family->n_ops :
			t == 1 ? family->n_small_ops :
				 family->n_split_ops;

		for (int i = 0; i < n; i++) {
			uint8_t cmd = t == 0 ? family->ops[i].cmd :
				      t == 1 ? family->small_ops[i].cmd :
					       family->split_ops[i].cmd;
			struct nlattr *nest;

			if (seen[cmd / 8] & (1u << (cmd % 8)))
				continue;
			seen[cmd / 8] |= 1u << (cmd % 8);
			nest = nla_nest_start_noflag(skb, idx++);
			if (!nest ||
			    nla_put_u32(skb, CTRL_ATTR_OP_ID, cmd) ||
			    nla_put_u32(skb, CTRL_ATTR_OP_FLAGS,
					genl_cmd_flags(family, cmd)))
				return -EMSGSIZE;
			nla_nest_end(skb, nest);
		}
	}
	nla_nest_end(skb, nla_ops);
	return 0;
}

static int ctrl_fill_info(const struct genl_family *family, uint32_t portid,
			  uint32_t seq, int flags, sk_buff_t *skb, uint8_t cmd)
{
	void *hdr;

	hdr = genlmsg_put(skb, portid, seq, &genl_ctrl, flags, cmd);
	if (!hdr)
		return -EMSGSIZE;
	if (nla_put_string(skb, CTRL_ATTR_FAMILY_NAME, family->name) ||
	    nla_put_u16(skb, CTRL_ATTR_FAMILY_ID, (uint16_t)family->id) ||
	    nla_put_u32(skb, CTRL_ATTR_VERSION, family->version) ||
	    nla_put_u32(skb, CTRL_ATTR_HDRSIZE, family->hdrsize) ||
	    nla_put_u32(skb, CTRL_ATTR_MAXATTR, family->maxattr))
		goto nla_put_failure;
	if (ctrl_fill_ops(family, skb))
		goto nla_put_failure;
	if (family->n_mcgrps) {
		struct nlattr *nla_grps =
			nla_nest_start_noflag(skb, CTRL_ATTR_MCAST_GROUPS);

		if (!nla_grps)
			goto nla_put_failure;
		for (int i = 0; i < family->n_mcgrps; i++) {
			struct nlattr *nest = nla_nest_start_noflag(skb, i + 1);

			if (!nest ||
			    nla_put_u32(skb, CTRL_ATTR_MCAST_GRP_ID,
					family->mcgrp_offset + (unsigned)i) ||
			    nla_put_string(skb, CTRL_ATTR_MCAST_GRP_NAME,
					   family->mcgrps[i].name))
				goto nla_put_failure;
			nla_nest_end(skb, nest);
		}
		nla_nest_end(skb, nla_grps);
	}
	genlmsg_end(skb, hdr);
	return 0;

nla_put_failure:
	genlmsg_cancel(skb, hdr);
	return -EMSGSIZE;
}

static int ctrl_fill_mcgrp_info(const struct genl_family *family,
				unsigned int idx, uint32_t portid, uint32_t seq,
				int flags, sk_buff_t *skb, uint8_t cmd)
{
	struct nlattr *nla_grps, *nest;
	void *hdr;

	hdr = genlmsg_put(skb, portid, seq, &genl_ctrl, flags, cmd);
	if (!hdr)
		return -EMSGSIZE;
	if (nla_put_string(skb, CTRL_ATTR_FAMILY_NAME, family->name) ||
	    nla_put_u16(skb, CTRL_ATTR_FAMILY_ID, (uint16_t)family->id))
		goto nla_put_failure;
	nla_grps = nla_nest_start_noflag(skb, CTRL_ATTR_MCAST_GROUPS);
	if (!nla_grps)
		goto nla_put_failure;
	nest = nla_nest_start_noflag(skb, 1);
	if (!nest ||
	    nla_put_u32(skb, CTRL_ATTR_MCAST_GRP_ID, family->mcgrp_offset + idx) ||
	    nla_put_string(skb, CTRL_ATTR_MCAST_GRP_NAME,
			   family->mcgrps[idx].name))
		goto nla_put_failure;
	nla_nest_end(skb, nest);
	nla_nest_end(skb, nla_grps);
	genlmsg_end(skb, hdr);
	return 0;

nla_put_failure:
	genlmsg_cancel(skb, hdr);
	return -EMSGSIZE;
}

/* An event on the controller's "notify" group (once it exists). */
static void genl_ctrl_event(uint8_t event, const struct genl_family *family,
			    int grp_idx)
{
	sk_buff_t *msg;
	int rc;

	if (!genl_ksk || !genl_ctrl.registered ||
	    !netlink_has_listeners(genl_ksk, GENL_ID_CTRL))
		return;
	msg = nlmsg_new(NLMSG_DEFAULT_SIZE, 0);
	if (!msg)
		return;
	if (grp_idx < 0)
		rc = ctrl_fill_info(family, 0, 0, 0, msg, event);
	else
		rc = ctrl_fill_mcgrp_info(family, (unsigned)grp_idx, 0, 0, 0,
					  msg, event);
	if (rc) {
		nlmsg_free(msg);
		return;
	}
	(void)genlmsg_multicast(&genl_ctrl, msg, 0, 0, 0);
}

/* ===========================================================================
 * The controller: commands
 * ======================================================================== */

static const struct nla_policy ctrl_policy_family[CTRL_ATTR_MAX + 1] = {
	[CTRL_ATTR_FAMILY_ID] = { .type = NLA_U16 },
	[CTRL_ATTR_FAMILY_NAME] = { .type = NLA_NUL_STRING,
				    .len = GENL_NAMSIZ - 1 },
};

static int ctrl_getfamily(sk_buff_t *skb, struct genl_info *info)
{
	struct genl_family *res = NULL;
	sk_buff_t *msg;
	int err = -EINVAL;
	uint64_t fl;

	(void)skb;
	spin_lock_irqsave(&genl_fam_lock, &fl);
	if (info->attrs[CTRL_ATTR_FAMILY_ID]) {
		res = genl_find_byid_locked(
			nla_get_u16(info->attrs[CTRL_ATTR_FAMILY_ID]));
		err = -ENOENT;
	}
	if (info->attrs[CTRL_ATTR_FAMILY_NAME]) {
		/* NUL-terminated within GENL_NAMSIZ (the policy). */
		res = genl_find_byname_locked(
			(const char *)nla_data(info->attrs[CTRL_ATTR_FAMILY_NAME]));
		err = -ENOENT;
	}
	spin_unlock_irqrestore(&genl_fam_lock, fl);
	if (!res)
		return err;
	/* A registered family's description does not change; the family
	 * itself is static memory. */
	msg = nlmsg_new(NLMSG_DEFAULT_SIZE, 0);
	if (!msg)
		return -ENOMEM;
	if (ctrl_fill_info(res, info->snd_portid, info->snd_seq, 0, msg,
			   CTRL_CMD_NEWFAMILY)) {
		nlmsg_free(msg);
		return -EMSGSIZE;
	}
	return genlmsg_reply(msg, info);
}

static int ctrl_dumpfamily(sk_buff_t *skb, struct netlink_callback *cb)
{
	struct genl_family *list[GENL_MAX_FAMILIES];
	int n = 0, idx = 0, skip = (int)cb->args[0];
	uint64_t fl;

	/* In id order, resumed by count (as everywhere: a family that
	 * comes or goes between two batches may shift the rest). */
	spin_lock_irqsave(&genl_fam_lock, &fl);
	for (int id = GENL_MIN_ID; id <= GENL_MAX_ID && n < GENL_MAX_FAMILIES;
	     id++) {
		struct genl_family *f = genl_find_byid_locked(id);

		if (f)
			list[n++] = f;
	}
	spin_unlock_irqrestore(&genl_fam_lock, fl);
	for (int i = 0; i < n; i++) {
		if (idx++ < skip)
			continue;
		if (ctrl_fill_info(list[i], NETLINK_CB(cb->skb).portid,
				   cb->nlh->nlmsg_seq, NLM_F_MULTI, skb,
				   CTRL_CMD_NEWFAMILY) < 0) {
			idx--;
			break;
		}
	}
	cb->args[0] = idx;
	return (int)skb->len;
}

static const struct genl_ops genl_ctrl_ops[] = {
	{
		.cmd = CTRL_CMD_GETFAMILY,
		.validate = GENL_DONT_VALIDATE_STRICT | GENL_DONT_VALIDATE_DUMP,
		.policy = ctrl_policy_family,
		.maxattr = CTRL_ATTR_MAX,
		.doit = ctrl_getfamily,
		.dumpit = ctrl_dumpfamily,
	},
};

static const struct genl_multicast_group genl_ctrl_groups[] = {
	{ .name = "notify" },
};

static struct genl_family genl_ctrl = {
	.name = "nlctrl",
	.version = 0x2,
	.maxattr = CTRL_ATTR_MAX,
	.netnsok = 1,
	.parallel_ops = 1,
	.ops = genl_ctrl_ops,
	.n_ops = sizeof(genl_ctrl_ops) / sizeof(genl_ctrl_ops[0]),
	.mcgrps = genl_ctrl_groups,
	.n_mcgrps = 1,
	.resv_start_op = CTRL_CMD_GETPOLICY + 1,
};

/* ===========================================================================
 * Registration
 * ======================================================================== */

static int genl_validate_family(const struct genl_family *family)
{
	uint8_t seen_do[32], seen_dump[32];
	int nl;

	nl = genl_name_len(family->name);
	if (nl == 0 || nl >= GENL_NAMSIZ)
		return -EINVAL;
	if (family->n_ops && !family->ops)
		return -EINVAL;
	if (family->n_small_ops && !family->small_ops)
		return -EINVAL;
	if (family->n_split_ops && !family->split_ops)
		return -EINVAL;
	if (family->n_mcgrps && !family->mcgrps)
		return -EINVAL;
	mm_memset(seen_do, 0, sizeof(seen_do));
	mm_memset(seen_dump, 0, sizeof(seen_dump));
	for (int t = 0; t < 3; t++) {
		int n = t == 0 ? family->n_ops :
			t == 1 ? family->n_small_ops :
				 family->n_split_ops;

		for (int i = 0; i < n; i++) {
			uint8_t cmd, validate;
			int has_do, has_dump;

			if (t == 0) {
				cmd = family->ops[i].cmd;
				validate = family->ops[i].validate;
				has_do = !!family->ops[i].doit;
				has_dump = !!family->ops[i].dumpit;
			} else if (t == 1) {
				cmd = family->small_ops[i].cmd;
				validate = family->small_ops[i].validate;
				has_do = !!family->small_ops[i].doit;
				has_dump = !!family->small_ops[i].dumpit;
			} else {
				const struct genl_split_ops *o =
					&family->split_ops[i];

				cmd = o->cmd;
				validate = o->validate;
				has_do = (o->flags & GENL_CMD_CAP_DO) && o->doit;
				has_dump = (o->flags & GENL_CMD_CAP_DUMP) &&
					   o->dumpit;
				if (!!(o->flags & GENL_CMD_CAP_DO) ==
				    !!(o->flags & GENL_CMD_CAP_DUMP))
					return -EINVAL; // exactly one kind
			}
			if (!has_do && !has_dump)
				return -EINVAL;
			if (family->resv_start_op &&
			    cmd >= family->resv_start_op && validate)
				return -EINVAL;
			if ((has_do && (seen_do[cmd / 8] & (1u << (cmd % 8)))) ||
			    (has_dump &&
			     (seen_dump[cmd / 8] & (1u << (cmd % 8)))))
				return -EINVAL; // declared twice
			if (has_do)
				seen_do[cmd / 8] |= 1u << (cmd % 8);
			if (has_dump)
				seen_dump[cmd / 8] |= 1u << (cmd % 8);
		}
	}
	for (int i = 0; i < family->n_mcgrps; i++) {
		int gl = genl_name_len(family->mcgrps[i].name);

		if (gl == 0 || gl >= GENL_NAMSIZ)
			return -EINVAL;
		for (int j = 0; j < i; j++)
			if (genl_name_eq(family->mcgrps[i].name,
					 family->mcgrps[j].name))
				return -EINVAL;
	}
	return 0;
}

int genl_register_family(struct genl_family *family)
{
	unsigned int first = 0;
	uint64_t fl;
	int rc, slot = -1, id;

	might_sleep();
	rc = genl_validate_family(family);
	if (rc)
		return rc;
	mutex_lock(&genl_reg_mutex);
	spin_lock_irqsave(&genl_fam_lock, &fl);
	if (family->registered || genl_find_byname_locked(family->name)) {
		spin_unlock_irqrestore(&genl_fam_lock, fl);
		mutex_unlock(&genl_reg_mutex);
		return -EEXIST;
	}
	for (int i = 0; i < GENL_MAX_FAMILIES; i++) {
		if (!genl_fams[i]) {
			slot = i;
			break;
		}
	}
	if (family == &genl_ctrl) {
		id = GENL_ID_CTRL;
	} else {
		for (id = GENL_START_ALLOC; id <= GENL_MAX_ID; id++)
			if (!genl_find_byid_locked(id))
				break;
	}
	spin_unlock_irqrestore(&genl_fam_lock, fl);
	if (slot < 0 || id > GENL_MAX_ID) {
		mutex_unlock(&genl_reg_mutex);
		return -ENOSPC;
	}
	if (family->n_mcgrps) {
		if (family == &genl_ctrl) {
			first = GENL_ID_CTRL; // reserved at init
		} else {
			first = genl_alloc_groups(family->n_mcgrps);
			if (!first) {
				mutex_unlock(&genl_reg_mutex);
				return -ENOSPC;
			}
		}
		(void)netlink_change_ngroups(genl_ksk,
					     first + family->n_mcgrps);
	}
	family->id = id;
	family->mcgrp_offset = first;
	family->inflight = 0;
	spin_lock_irqsave(&genl_fam_lock, &fl);
	family->registered = 1;
	genl_fams[slot] = family;
	spin_unlock_irqrestore(&genl_fam_lock, fl);
	mutex_unlock(&genl_reg_mutex);

	genl_ctrl_event(CTRL_CMD_NEWFAMILY, family, -1);
	for (int i = 0; i < family->n_mcgrps; i++)
		genl_ctrl_event(CTRL_CMD_NEWMCAST_GRP, family, i);
	return 0;
}

int genl_unregister_family(const struct genl_family *family)
{
	struct genl_family *f = NULL;
	uint64_t fl;

	might_sleep();
	mutex_lock(&genl_reg_mutex);
	spin_lock_irqsave(&genl_fam_lock, &fl);
	for (int i = 0; i < GENL_MAX_FAMILIES; i++) {
		if (genl_fams[i] == family) {
			f = genl_fams[i];
			genl_fams[i] = NULL;
			break;
		}
	}
	spin_unlock_irqrestore(&genl_fam_lock, fl);
	if (!f) {
		mutex_unlock(&genl_reg_mutex);
		return -ENOENT;
	}
	/* No request finds it now; let the running ones finish. */
	while (__atomic_load_n(&f->inflight, __ATOMIC_ACQUIRE) > 0)
		hrtimer_sleep_until(hrtimer_now_ns() + 1000000ULL, NULL);
	for (int i = 0; i < f->n_mcgrps; i++)
		genl_ctrl_event(CTRL_CMD_DELMCAST_GRP, f, i);
	genl_ctrl_event(CTRL_CMD_DELFAMILY, f, -1);
	if (f != &genl_ctrl)
		for (unsigned int i = 0; i < f->n_mcgrps; i++)
			group_set(f->mcgrp_offset + i, 0);
	f->registered = 0;
	mutex_unlock(&genl_reg_mutex);
	return 0;
}

/* A socket joins global group `group': refused when the group is marked
 * privileged and the caller is not. */
static int genl_bind(int group)
{
	struct genl_family *f;
	unsigned int idx = 0;
	int (*bind)(int) = NULL;
	uint8_t flags = 0;
	uint64_t fl;

	spin_lock_irqsave(&genl_fam_lock, &fl);
	f = genl_find_group_locked((unsigned int)group, &idx);
	if (f) {
		flags = f->mcgrps[idx].flags;
		bind = f->bind;
	}
	spin_unlock_irqrestore(&genl_fam_lock, fl);
	if (!f)
		return 0; // an id no family has (yet): nothing to check
	if ((flags & (GENL_MCAST_CAP_NET_ADMIN | GENL_MCAST_CAP_SYS_ADMIN)) &&
	    !capable())
		return -EPERM;
	return bind ? bind((int)idx) : 0;
}

static void genl_unbind(int group)
{
	struct genl_family *f;
	unsigned int idx = 0;
	void (*unbind)(int) = NULL;
	uint64_t fl;

	spin_lock_irqsave(&genl_fam_lock, &fl);
	f = genl_find_group_locked((unsigned int)group, &idx);
	if (f)
		unbind = f->unbind;
	spin_unlock_irqrestore(&genl_fam_lock, fl);
	if (unbind)
		unbind((int)idx);
}

/* ===========================================================================
 * Requests
 * ======================================================================== */

/* The attributes of a request parsed into a new array (NULL: the op has
 * none).  *err set on failure. */
static struct nlattr **genl_attrs_parse(const struct nlmsghdr *nlh,
					struct netlink_ext_ack *extack,
					const struct genl_split_ops *op,
					int hdrlen, uint8_t no_strict_flag,
					int *err)
{
	struct nlattr **attrbuf;
	unsigned int validate;

	*err = 0;
	if (!op->maxattr)
		return NULL;
	attrbuf = (struct nlattr **)kcalloc(op->maxattr + 1,
					    sizeof(struct nlattr *));
	if (!attrbuf) {
		*err = -ENOMEM;
		return NULL;
	}
	validate = (op->validate & no_strict_flag) ? NL_VALIDATE_LIBERAL :
						     NL_VALIDATE_STRICT;
	*err = __nlmsg_parse(nlh, hdrlen, attrbuf, (int)op->maxattr, op->policy,
			     validate, extack);
	if (*err) {
		kfree(attrbuf);
		return NULL;
	}
	return attrbuf;
}

struct genl_start_context {
	const struct genl_family *family;
	struct genl_split_ops op;
	int hdrlen;
};

static int genl_start(struct netlink_callback *cb)
{
	struct genl_start_context *ctx =
		(struct genl_start_context *)cb->data;
	struct genl_dumpit_info *info;
	struct nlattr **attrs = NULL;
	int rc = 0;

	if (!(ctx->op.validate & GENL_DONT_VALIDATE_DUMP)) {
		if (cb->nlh->nlmsg_len < (uint32_t)nlmsg_msg_size(ctx->hdrlen))
			return -EINVAL;
		attrs = genl_attrs_parse(cb->nlh, cb->extack, &ctx->op,
					 ctx->hdrlen,
					 GENL_DONT_VALIDATE_DUMP_STRICT, &rc);
		if (rc)
			return rc;
	}
	info = (struct genl_dumpit_info *)kcalloc(1, sizeof(*info));
	if (!info) {
		if (attrs)
			kfree(attrs);
		return -ENOMEM;
	}
	info->op = ctx->op;
	info->info.family = ctx->family;
	info->info.snd_seq = cb->nlh->nlmsg_seq;
	info->info.snd_portid = NETLINK_CB(cb->skb).portid;
	info->info.nlhdr = cb->nlh;
	info->info.genlhdr = (struct genlmsghdr *)nlmsg_data(cb->nlh);
	info->info.attrs = attrs;
	info->info.extack = cb->extack;
	cb->data = info;
	if (ctx->op.start) {
		genl_op_lock(ctx->family);
		rc = ctx->op.start(cb);
		genl_op_unlock(ctx->family);
	}
	if (rc) {
		if (attrs)
			kfree(attrs);
		kfree(info);
		cb->data = NULL;
	}
	return rc;
}

static int genl_dumpit(sk_buff_t *skb, struct netlink_callback *cb)
{
	struct genl_dumpit_info *info = (struct genl_dumpit_info *)cb->data;
	const struct genl_family *family = info->info.family;
	int rc;

	if (!family->registered)
		return -ENOENT; // unregistered mid-dump
	info->info.extack = cb->extack;
	genl_op_lock(family);
	rc = info->op.dumpit(skb, cb);
	genl_op_unlock(family);
	return rc;
}

static int genl_done(struct netlink_callback *cb)
{
	struct genl_dumpit_info *info = (struct genl_dumpit_info *)cb->data;
	int rc = 0;

	if (!info)
		return 0;
	info->info.extack = cb->extack;
	if (info->op.done) {
		genl_op_lock(info->info.family);
		rc = info->op.done(cb);
		genl_op_unlock(info->info.family);
	}
	if (info->info.attrs)
		kfree(info->info.attrs);
	kfree(info);
	cb->data = NULL;
	return rc;
}

static int genl_rcv_dumpit(const struct genl_family *family, sk_buff_t *skb,
			   struct nlmsghdr *nlh, const struct genl_split_ops *op,
			   int hdrlen)
{
	struct genl_start_context ctx = {
		.family = family,
		.op = *op,
		.hdrlen = hdrlen,
	};
	struct netlink_dump_control c = {
		.start = genl_start,
		.dump = genl_dumpit,
		.done = genl_done,
		.data = &ctx,
	};

	/* ctx lives on this stack: genl_start (run by the dump start,
	 * before it returns) copies what it needs. */
	return netlink_dump_start(genl_ksk, skb, nlh, &c);
}

static int genl_rcv_doit(const struct genl_family *family, sk_buff_t *skb,
			 struct nlmsghdr *nlh, struct netlink_ext_ack *extack,
			 const struct genl_split_ops *op, int hdrlen)
{
	struct genl_info info;
	struct nlattr **attrbuf;
	int err;

	attrbuf = genl_attrs_parse(nlh, extack, op, hdrlen,
				   GENL_DONT_VALIDATE_STRICT, &err);
	if (err)
		return err;
	mm_memset(&info, 0, sizeof(info));
	info.snd_seq = nlh->nlmsg_seq;
	info.snd_portid = NETLINK_CB(skb).portid;
	info.family = family;
	info.nlhdr = nlh;
	info.genlhdr = (struct genlmsghdr *)nlmsg_data(nlh);
	info.attrs = attrbuf;
	info.extack = extack;

	genl_op_lock(family);
	if (op->pre_doit) {
		err = op->pre_doit(op, skb, &info);
		if (err)
			goto out;
	}
	err = op->doit(skb, &info);
	if (op->post_doit)
		op->post_doit(op, skb, &info);
out:
	genl_op_unlock(family);
	if (attrbuf)
		kfree(attrbuf);
	return err;
}

static int genl_rcv_msg(sk_buff_t *skb, struct nlmsghdr *nlh,
			struct netlink_ext_ack *extack)
{
	struct genl_family *family;
	struct genl_split_ops op;
	struct genlmsghdr *hdr;
	int hdrlen, dump, err;

	family = genl_family_get(nlh->nlmsg_type);
	if (!family)
		return -ENOENT;
	hdrlen = (int)(GENL_HDRLEN + family->hdrsize);
	if (nlh->nlmsg_len < (uint32_t)nlmsg_msg_size(hdrlen)) {
		err = -EINVAL;
		goto out;
	}
	hdr = (struct genlmsghdr *)nlmsg_data(nlh);
	dump = (nlh->nlmsg_flags & NLM_F_DUMP) == NLM_F_DUMP;
	if (genl_get_cmd(hdr->cmd, dump, family, &op)) {
		err = -EOPNOTSUPP;
		goto out;
	}
	if ((op.flags & (GENL_ADMIN_PERM | GENL_UNS_ADMIN_PERM)) &&
	    !netlink_capable(skb)) {
		err = -EPERM;
		goto out;
	}
	if (dump)
		err = genl_rcv_dumpit(family, skb, nlh, &op, hdrlen);
	else
		err = genl_rcv_doit(family, skb, nlh, extack, &op, hdrlen);
out:
	genl_family_put(family);
	return err;
}

static void genl_rcv(sk_buff_t *skb)
{
	netlink_rcv_skb(skb, genl_rcv_msg);
}

void genl_init(void)
{
	struct netlink_kernel_cfg cfg = {
		.groups = 32,
		.flags = NL_CFG_F_NONROOT_RECV,
		.input = genl_rcv,
		.bind = genl_bind,
		.unbind = genl_unbind,
	};

	mm_memset(genl_groups_used, 0, sizeof(genl_groups_used));
	group_set(0, 1);
	group_set(GENL_ID_CTRL, 1);
	group_set(GENL_ID_VFS_DQUOT, 1);
	group_set(GENL_ID_PMCRAID, 1);
	genl_ksk = netlink_kernel_create(NETLINK_GENERIC, &cfg);
	if (!genl_ksk) {
		kprintf("genetlink: no kernel socket\n");
		return;
	}
	if (genl_register_family(&genl_ctrl))
		kprintf("genetlink: the controller family did not register\n");
}

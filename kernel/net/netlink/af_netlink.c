// LikeOS — AF_NETLINK sockets
//
// A netlink socket is a slot of the socket table (struct net_proto_ops,
// net.h) whose family state is a struct netlink_sock.  Its port id
// (portid) names it: chosen with bind(), or given on first use (the
// process id when free, otherwise a negative number from a rover).  The
// kernel side of every protocol is port 0.
//
// Tables (per protocol, under nl_table_lock, a spinlock taken with
// interrupts off): the sockets by port id, and the sockets subscribed to
// at least one multicast group with a listener count per group.  A socket
// leaves both before its state is freed (release), so a delivery that
// found it under the lock may use it until the lock is dropped.
//
// Queues: what a socket receives is a queue of skbs on its slot (the
// datagram helpers' accounting: rx_mem against rcvbuf_size, readiness in
// udp_rx_ready, dgram_wake()).  Each skb is one datagram: one message, or
// a batch of a dump.  A kernel sender never waits for room: the receiver
// loses the message, is marked congested (nothing more is queued until
// its queue has been read empty) and reads ENOBUFS once, unless it set
// NETLINK_NO_ENOBUFS.  A user sender waits for room (or EAGAIN).
//
// Dumps run in the requester's context: the first batch when the request
// arrives, the next ones from its recvmsg() whenever its queue is at most
// half full.  The socket's dump mutex (cb_mutex) serialises them; protocol
// locks are taken inside the callbacks only.
//
// Lock order: cb_mutex -> (rtnl, genl) -> nl_table_lock -> s->lock.
// Wakeups are done after nl_table_lock is released (the socket slot is
// static memory, so waking a slot that closed meanwhile is harmless).
//
// Copyright (C) 2026 The LikeOS Project

#include <kernel/net/netlink/netlink.h>
#include <kernel/net/net.h>
#include <kernel/net/ip.h>
#include <kernel/ke/mutex.h>
#include <kernel/ke/sched.h>
#include <kernel/ke/cred.h>
#include <kernel/ke/timer.h>
#include <kernel/ke/hrtimer.h>
#include <kernel/ke/uaccess.h>
#include <kernel/mm/memory.h>
#include <kernel/io/console.h>
#include <kernel/uapi/bug.h>

#define NL_HASH_SIZE 64
#define NL_MAX_GROUPS 1024 // group ids per protocol: 1..NL_MAX_GROUPS
#define NL_GROUP_WORDS (NL_MAX_GROUPS / 64)
#define NL_ROVER_START (-4096)

// netlink_sock.flags
#define NLK_F_RECV_PKTINFO 0x01
#define NLK_F_BROADCAST_SEND_ERROR 0x02
#define NLK_F_RECV_NO_ENOBUFS 0x04
#define NLK_F_LISTEN_ALL_NSID 0x08
#define NLK_F_CAP_ACK 0x10
#define NLK_F_EXT_ACK 0x20
#define NLK_F_STRICT_CHK 0x40
#define NLK_F_PASSCRED 0x80

struct netlink_sock {
	net_socket_t *s;
	int protocol;
	uint32_t portid;
	volatile uint8_t bound; // portid valid and in the table
	uint8_t on_mc; // on the table's multicast list
	uint8_t congested; // under s->lock: refusing until read empty
	uint8_t connected;
	uint32_t flags; // NLK_F_*
	uint32_t dst_portid; // connect()
	uint32_t dst_group;
	uint64_t *groups; // NL_GROUP_WORDS words, NULL: none ever joined
	uint32_t subscriptions; // groups joined
	uint32_t max_recvmsg_len; // the largest receive buffer seen
	uint64_t drops;
	struct netlink_sock *hnext; // port table chain
	struct netlink_sock *mcnext; // multicast list
	// dumps
	struct mutex cb_mutex;
	uint8_t cb_running;
	int dump_done_errno;
	struct netlink_callback cb;
};

struct netlink_ksock {
	int protocol;
};

struct netlink_table {
	struct netlink_sock *hash[NL_HASH_SIZE];
	struct netlink_sock *mc_list;
	uint32_t *listeners; // per group (index group - 1)
	unsigned int groups;
	unsigned int flags; // NL_CFG_F_*
	uint8_t registered;
	struct netlink_ksock ksk;
	void (*input)(sk_buff_t *skb);
	int (*bind)(int group);
	void (*unbind)(int group);
	int32_t rover;
};

static struct netlink_table nl_table[NETLINK_MAX_PROTOCOLS];
static spinlock_t nl_table_lock = SPINLOCK_INIT("netlink");

static int netlink_dump(struct netlink_sock *nlk);

static inline struct netlink_sock *nlk_of(net_socket_t *s)
{
	return (struct netlink_sock *)s->proto_priv;
}

static inline unsigned int nl_hash(uint32_t portid)
{
	portid ^= portid >> 16;
	portid *= 0x45d9f3bU;
	portid ^= portid >> 16;
	return portid & (NL_HASH_SIZE - 1);
}

static struct netlink_sock *nl_lookup_locked(int protocol, uint32_t portid)
{
	for (struct netlink_sock *n = nl_table[protocol].hash[nl_hash(portid)];
	     n; n = n->hnext)
		if (n->portid == portid)
			return n;
	return NULL;
}

/* May this socket's caller do `what' (NL_CFG_F_*)?  The privileged caller
 * always may. */
static int nl_allowed(const struct netlink_sock *nlk, unsigned int what)
{
	return (nl_table[nlk->protocol].flags & what) || capable();
}

static inline int nl_group_bit(const struct netlink_sock *nlk, uint32_t group)
{
	return nlk->groups && group >= 1 && group <= NL_MAX_GROUPS &&
	       (nlk->groups[(group - 1) / 64] & (1ULL << ((group - 1) % 64)));
}

static inline uint32_t nl_group_mask(uint32_t group)
{
	return group && group <= 32 ? 1u << (group - 1) : 0;
}

/* ===========================================================================
 * Queueing
 * ======================================================================== */

#define NLQ_OK 0
#define NLQ_FULL 1 // refused, no room (the caller may wait)
#define NLQ_OVERRUN 2 // refused, the socket marked (wake it)
#define NLQ_GONE 3

/* Queue `skb' on nlk's socket.  `kernel': the sender cannot wait, so a
 * full queue is an overrun.  `force': a dump batch, queued whatever the
 * room (dumps are throttled by their caller).  Takes s->lock; called with
 * nl_table_lock held (the socket cannot be released meanwhile) or by the
 * socket's own context. */
static int nl_queue(struct netlink_sock *nlk, sk_buff_t *skb, int kernel,
		    int force)
{
	net_socket_t *s = nlk->s;
	uint64_t f;

	spin_lock_irqsave(&s->lock, &f);
	if (!s->active || s->closed) {
		spin_unlock_irqrestore(&s->lock, f);
		return NLQ_GONE;
	}
	if (!force &&
	    (s->rx_mem > (uint32_t)s->rcvbuf_size || nlk->congested)) {
		int rc = NLQ_FULL;

		if (kernel) {
			nlk->drops++;
			if (!(nlk->flags & NLK_F_RECV_NO_ENOBUFS) &&
			    !nlk->congested) {
				nlk->congested = 1;
				s->error = ENOBUFS;
				s->udp_rx_ready = 1;
			}
			rc = NLQ_OVERRUN;
		}
		spin_unlock_irqrestore(&s->lock, f);
		return rc;
	}
	s->rx_mem += skb->truesize;
	if (!skb->tstamp_ns)
		skb->tstamp_ns = hrtimer_now_ns();
	__skb_queue_tail(&s->rx_queue, skb);
	s->udp_rx_ready = 1;
	spin_unlock_irqrestore(&s->lock, f);
	return NLQ_OK;
}

static void nl_set_error(net_socket_t *s, int err)
{
	uint64_t f;

	spin_lock_irqsave(&s->lock, &f);
	if (s->active) {
		s->error = err;
		s->udp_rx_ready = 1;
	}
	spin_unlock_irqrestore(&s->lock, f);
	dgram_wake(s);
}

/* ===========================================================================
 * Port ids and groups
 * ======================================================================== */

static int nl_insert_locked(struct netlink_sock *nlk, uint32_t portid)
{
	struct netlink_table *t = &nl_table[nlk->protocol];
	unsigned int h = nl_hash(portid);

	if (nlk->bound)
		return nlk->portid == portid ? 0 : -EBUSY;
	if (nl_lookup_locked(nlk->protocol, portid))
		return -EADDRINUSE;
	nlk->portid = portid;
	nlk->hnext = t->hash[h];
	t->hash[h] = nlk;
	__atomic_store_n(&nlk->bound, 1, __ATOMIC_RELEASE);
	return 0;
}

static int nl_autobind(struct netlink_sock *nlk)
{
	struct netlink_table *t = &nl_table[nlk->protocol];
	task_t *cur = sched_current();
	uint32_t portid = cur && cur->tgid > 0 ? (uint32_t)cur->tgid : 0;
	uint64_t f;
	int rc = -EADDRINUSE;

	spin_lock_irqsave(&nl_table_lock, &f);
	if (nlk->bound) {
		spin_unlock_irqrestore(&nl_table_lock, f);
		return 0;
	}
	/* The process id first (what most programs expect for their first
	 * socket), then numbers below -4096 that no process id takes. */
	for (int tries = 0; tries < 4096; tries++) {
		if (portid && !nl_lookup_locked(nlk->protocol, portid)) {
			rc = nl_insert_locked(nlk, portid);
			break;
		}
		portid = (uint32_t)t->rover;
		t->rover--;
		if (t->rover > NL_ROVER_START) // wrapped
			t->rover = NL_ROVER_START;
	}
	spin_unlock_irqrestore(&nl_table_lock, f);
	return rc;
}

static void nl_unhash_locked(struct netlink_sock *nlk)
{
	struct netlink_table *t = &nl_table[nlk->protocol];

	if (!nlk->bound)
		return;
	for (struct netlink_sock **pp = &t->hash[nl_hash(nlk->portid)]; *pp;
	     pp = &(*pp)->hnext) {
		if (*pp == nlk) {
			*pp = nlk->hnext;
			break;
		}
	}
	nlk->hnext = NULL;
	__atomic_store_n(&nlk->bound, 0, __ATOMIC_RELEASE);
}

/* Join (on) or leave group `group', keeping the listener counts and the
 * multicast list.  nl_table_lock held; nlk->groups allocated.  1 when the
 * membership changed. */
static int nl_update_group_locked(struct netlink_sock *nlk, uint32_t group,
				  int on)
{
	struct netlink_table *t = &nl_table[nlk->protocol];
	uint64_t bit = 1ULL << ((group - 1) % 64);
	uint64_t *w = &nlk->groups[(group - 1) / 64];

	if (on == !!(*w & bit))
		return 0;
	if (on) {
		*w |= bit;
		nlk->subscriptions++;
		t->listeners[group - 1]++;
	} else {
		*w &= ~bit;
		nlk->subscriptions--;
		t->listeners[group - 1]--;
	}
	if (nlk->subscriptions && !nlk->on_mc) {
		nlk->mcnext = t->mc_list;
		t->mc_list = nlk;
		nlk->on_mc = 1;
	} else if (!nlk->subscriptions && nlk->on_mc) {
		for (struct netlink_sock **pp = &t->mc_list; *pp;
		     pp = &(*pp)->mcnext) {
			if (*pp == nlk) {
				*pp = nlk->mcnext;
				break;
			}
		}
		nlk->mcnext = NULL;
		nlk->on_mc = 0;
	}
	return 1;
}

static int nl_alloc_groups(struct netlink_sock *nlk)
{
	uint64_t *g;
	uint64_t f;

	if (nlk->groups)
		return 0;
	g = (uint64_t *)kcalloc(NL_GROUP_WORDS, sizeof(uint64_t));
	if (!g)
		return -ENOMEM;
	spin_lock_irqsave(&nl_table_lock, &f);
	if (!nlk->groups) {
		nlk->groups = g;
		g = NULL;
	}
	spin_unlock_irqrestore(&nl_table_lock, f);
	if (g)
		kfree(g);
	return 0;
}

/* Join or leave one group from process context: the protocol's bind hook
 * first (it may refuse), its unbind hook after leaving. */
static int nl_set_membership(struct netlink_sock *nlk, uint32_t group, int on)
{
	struct netlink_table *t = &nl_table[nlk->protocol];
	uint64_t f;
	int changed, rc;

	if (group == 0 || group > t->groups || group > NL_MAX_GROUPS)
		return -EINVAL;
	rc = nl_alloc_groups(nlk);
	if (rc)
		return rc;
	if (on && !nl_group_bit(nlk, group) && t->bind) {
		rc = t->bind((int)group);
		if (rc)
			return rc;
	}
	spin_lock_irqsave(&nl_table_lock, &f);
	changed = nl_update_group_locked(nlk, group, on);
	spin_unlock_irqrestore(&nl_table_lock, f);
	if (!on && changed && t->unbind)
		t->unbind((int)group);
	return 0;
}

/* ===========================================================================
 * Kernel sockets and delivery
 * ======================================================================== */

struct netlink_ksock *netlink_kernel_create(int unit,
					    const struct netlink_kernel_cfg *cfg)
{
	struct netlink_table *t;
	uint32_t *listeners;
	uint64_t f;

	if (unit < 0 || unit >= NETLINK_MAX_PROTOCOLS || !cfg ||
	    cfg->groups > NL_MAX_GROUPS)
		return NULL;
	listeners = (uint32_t *)kcalloc(NL_MAX_GROUPS, sizeof(uint32_t));
	if (!listeners)
		return NULL;
	t = &nl_table[unit];
	spin_lock_irqsave(&nl_table_lock, &f);
	if (t->registered) {
		spin_unlock_irqrestore(&nl_table_lock, f);
		kfree(listeners);
		return NULL;
	}
	t->listeners = listeners;
	t->groups = cfg->groups < 32 ? 32 : cfg->groups;
	t->flags = cfg->flags;
	t->input = cfg->input;
	t->bind = cfg->bind;
	t->unbind = cfg->unbind;
	t->rover = NL_ROVER_START;
	t->ksk.protocol = unit;
	t->registered = 1;
	spin_unlock_irqrestore(&nl_table_lock, f);
	return &t->ksk;
}

int netlink_change_ngroups(struct netlink_ksock *ksk, unsigned int groups)
{
	uint64_t f;

	if (!ksk || groups > NL_MAX_GROUPS)
		return -EINVAL;
	spin_lock_irqsave(&nl_table_lock, &f);
	if (groups > nl_table[ksk->protocol].groups)
		nl_table[ksk->protocol].groups = groups;
	spin_unlock_irqrestore(&nl_table_lock, f);
	return 0;
}

unsigned int netlink_ngroups(const struct netlink_ksock *ksk)
{
	return ksk ? nl_table[ksk->protocol].groups : 0;
}

int netlink_has_listeners(struct netlink_ksock *ksk, unsigned int group)
{
	struct netlink_table *t;

	if (!ksk || group == 0 || group > NL_MAX_GROUPS)
		return 0;
	t = &nl_table[ksk->protocol];
	return t->listeners &&
	       __atomic_load_n(&t->listeners[group - 1], __ATOMIC_RELAXED) != 0;
}

/* Deliver to user port `portid' of `protocol': NLQ_* with the socket's
 * slot in *slot for the wakeup. */
static int nl_unicast_user(int protocol, uint32_t portid, sk_buff_t *skb,
			   int kernel, net_socket_t **slot)
{
	struct netlink_sock *dst;
	uint64_t f;
	int rc;

	*slot = NULL;
	spin_lock_irqsave(&nl_table_lock, &f);
	dst = nl_lookup_locked(protocol, portid);
	if (!dst) {
		spin_unlock_irqrestore(&nl_table_lock, f);
		return NLQ_GONE;
	}
	*slot = dst->s;
	rc = nl_queue(dst, skb, kernel, 0);
	spin_unlock_irqrestore(&nl_table_lock, f);
	return rc;
}

int netlink_unicast(struct netlink_ksock *ksk, sk_buff_t *skb,
		    uint32_t portid, int nonblock)
{
	net_socket_t *s;
	uint32_t len;
	int rc;

	(void)nonblock;
	if (!ksk || !skb) {
		skb_put(skb);
		return -EINVAL;
	}
	len = skb->len;
	if (portid == 0) {
		// the kernel answering itself: nothing listens there
		skb_put(skb);
		return -ECONNREFUSED;
	}
	rc = nl_unicast_user(ksk->protocol, portid, skb, 1, &s);
	if (rc == NLQ_OK) {
		dgram_wake(s);
		return (int)len;
	}
	skb_put(skb);
	if (rc == NLQ_OVERRUN && s)
		dgram_wake(s); // to report ENOBUFS
	return rc == NLQ_GONE ? -ECONNREFUSED : -EAGAIN;
}

/* Broadcast `skb' (consumed) to `group' of `protocol', skipping port
 * `exclude' (0: none) and socket `self'.  A broadcast never waits, from
 * the kernel or from user space: a full listener loses the message and
 * is told so (ENOBUFS).  Returns 0 delivered, -ESRCH none, -ENOBUFS a
 * NETLINK_BROADCAST_ERROR listener lost it. */
static int nl_broadcast(int protocol, sk_buff_t *skb, uint32_t exclude,
			uint32_t group, const struct netlink_sock *self)
{
	uint64_t wake[NET_MAX_SOCKETS / 64];
	int delivered = 0, failure = 0;
	uint64_t f;

	if (!group || group > NL_MAX_GROUPS) {
		skb_put(skb);
		return -EINVAL;
	}
	mm_memset(wake, 0, sizeof(wake));
	NETLINK_CB(skb).dst_group = group;
	spin_lock_irqsave(&nl_table_lock, &f);
	for (struct netlink_sock *p = nl_table[protocol].mc_list; p;
	     p = p->mcnext) {
		sk_buff_t *c;
		int rc, slot;

		if (p == self || (exclude && p->portid == exclude) ||
		    !nl_group_bit(p, group))
			continue;
		slot = sock_slot(p->s);
		c = skb_clone(skb);
		if (!c) {
			/* No buffer for this listener: it lost the
			 * message, as with a full queue. */
			uint64_t sf;

			spin_lock_irqsave(&p->s->lock, &sf);
			p->drops++;
			if (!(p->flags & NLK_F_RECV_NO_ENOBUFS)) {
				p->s->error = ENOBUFS;
				p->s->udp_rx_ready = 1;
			}
			spin_unlock_irqrestore(&p->s->lock, sf);
			if (p->flags & NLK_F_BROADCAST_SEND_ERROR)
				failure = 1;
			if (slot >= 0)
				wake[slot / 64] |= 1ULL << (slot % 64);
			continue;
		}
		rc = nl_queue(p, c, 1, 0);
		if (rc == NLQ_OK) {
			delivered = 1;
		} else {
			skb_put(c);
			if (rc != NLQ_GONE &&
			    (p->flags & NLK_F_BROADCAST_SEND_ERROR))
				failure = 1;
		}
		if (rc != NLQ_GONE && slot >= 0)
			wake[slot / 64] |= 1ULL << (slot % 64);
	}
	spin_unlock_irqrestore(&nl_table_lock, f);
	sock_wake_slots(wake);
	skb_put(skb);
	if (failure)
		return -ENOBUFS;
	return delivered ? 0 : -ESRCH;
}

int netlink_broadcast(struct netlink_ksock *ksk, sk_buff_t *skb,
		      uint32_t portid, uint32_t group, unsigned int allocation)
{
	(void)allocation;
	if (!ksk) {
		skb_put(skb);
		return -EINVAL;
	}
	return nl_broadcast(ksk->protocol, skb, portid, group, NULL);
}

int nlmsg_notify(struct netlink_ksock *ksk, sk_buff_t *skb, uint32_t portid,
		 unsigned int group, int report, unsigned int flags)
{
	int err = 0;

	if (group) {
		uint32_t exclude = 0;

		if (report) {
			skb_get(skb);
			exclude = portid;
		}
		err = nlmsg_multicast(ksk, skb, exclude, group, flags);
		if (err == -ESRCH)
			err = 0;
	}
	if (report) {
		int err2 = nlmsg_unicast(ksk, skb, portid);

		if (!err)
			err = err2;
	}
	return err;
}

void netlink_set_err(struct netlink_ksock *ksk, uint32_t portid,
		     uint32_t group, int code)
{
	uint64_t wake[NET_MAX_SOCKETS / 64];
	uint64_t f;

	if (!ksk || !group || group > NL_MAX_GROUPS)
		return;
	mm_memset(wake, 0, sizeof(wake));
	spin_lock_irqsave(&nl_table_lock, &f);
	for (struct netlink_sock *p = nl_table[ksk->protocol].mc_list; p;
	     p = p->mcnext) {
		uint64_t sf;
		int slot;

		if ((portid && p->portid == portid) || !nl_group_bit(p, group))
			continue;
		if (code == ENOBUFS && (p->flags & NLK_F_RECV_NO_ENOBUFS))
			continue;
		spin_lock_irqsave(&p->s->lock, &sf);
		p->s->error = code;
		p->s->udp_rx_ready = 1;
		spin_unlock_irqrestore(&p->s->lock, sf);
		slot = sock_slot(p->s);
		if (slot >= 0)
			wake[slot / 64] |= 1ULL << (slot % 64);
	}
	spin_unlock_irqrestore(&nl_table_lock, f);
	sock_wake_slots(wake);
}

int netlink_strict_get_check(const sk_buff_t *skb)
{
	const struct netlink_sock *nlk = NETLINK_CB(skb).sk;

	return nlk && (nlk->flags & NLK_F_STRICT_CHK);
}

/* ===========================================================================
 * Acknowledgements and the request loop
 * ======================================================================== */

static size_t nl_strlen(const char *s)
{
	size_t n = 0;

	while (s[n])
		n++;
	return n;
}

static int nl_ack_tlv_len(const struct netlink_sock *nlk, int err,
			  const struct netlink_ext_ack *extack)
{
	int len = 0;

	if (!extack || !(nlk->flags & NLK_F_EXT_ACK))
		return 0;
	if (extack->_msg)
		len += nla_total_size((int)nl_strlen(extack->_msg) + 1);
	if (!err) {
		if (extack->cookie_len)
			len += nla_total_size(extack->cookie_len);
		return len;
	}
	if (extack->bad_attr)
		len += nla_total_size(sizeof(uint32_t));
	if (extack->policy)
		len += netlink_policy_dump_attr_size_estimate(extack->policy);
	if (extack->miss_type)
		len += nla_total_size(sizeof(uint32_t));
	if (extack->miss_nest)
		len += nla_total_size(sizeof(uint32_t));
	return len;
}

static void nl_ack_tlv_fill(const sk_buff_t *in_skb, sk_buff_t *skb,
			    const struct nlmsghdr *nlh, int err,
			    const struct netlink_ext_ack *extack)
{
	const uint8_t *lo = (const uint8_t *)nlh;
	const uint8_t *hi = lo + nlh->nlmsg_len;

	(void)in_skb;
	if (extack->_msg &&
	    nla_put_string(skb, NLMSGERR_ATTR_MSG, extack->_msg))
		return;
	if (!err) {
		if (extack->cookie_len)
			(void)nla_put(skb, NLMSGERR_ATTR_COOKIE,
				      extack->cookie_len, extack->cookie);
		return;
	}
	/* Offsets only for what lies inside this request: never a kernel
	 * address. */
	if (extack->bad_attr && (const uint8_t *)extack->bad_attr >= lo &&
	    (const uint8_t *)extack->bad_attr < hi &&
	    nla_put_u32(skb, NLMSGERR_ATTR_OFFS,
			(uint32_t)((const uint8_t *)extack->bad_attr - lo)))
		return;
	if (extack->policy &&
	    netlink_policy_dump_write_attr(skb, extack->policy,
					   NLMSGERR_ATTR_POLICY))
		return;
	if (extack->miss_type &&
	    nla_put_u32(skb, NLMSGERR_ATTR_MISS_TYPE, extack->miss_type))
		return;
	if (extack->miss_nest && (const uint8_t *)extack->miss_nest >= lo &&
	    (const uint8_t *)extack->miss_nest < hi)
		(void)nla_put_u32(skb, NLMSGERR_ATTR_MISS_NEST,
				  (uint32_t)((const uint8_t *)extack->miss_nest -
					     lo));
}

void netlink_ack(sk_buff_t *in_skb, struct nlmsghdr *nlh, int err,
		 const struct netlink_ext_ack *extack)
{
	struct netlink_sock *nlk = NETLINK_CB(in_skb).sk;
	struct nlmsgerr *errmsg;
	struct nlmsghdr *rep;
	unsigned int flags = 0;
	sk_buff_t *skb;
	int payload = sizeof(*errmsg), tlvlen;

	if (!nlk)
		return;
	/* An error echoes the request (unless the socket capped acks); an
	 * acknowledgement only its header. */
	if (err && !(nlk->flags & NLK_F_CAP_ACK))
		payload += nlmsg_len(nlh);
	else
		flags |= NLM_F_CAPPED;
	tlvlen = nl_ack_tlv_len(nlk, err, extack);
	if (tlvlen)
		flags |= NLM_F_ACK_TLVS;
	skb = nlmsg_new((size_t)(payload + tlvlen), 0);
	if (!skb)
		goto err_skb;
	rep = nlmsg_put(skb, NETLINK_CB(in_skb).portid, nlh->nlmsg_seq,
			NLMSG_ERROR, sizeof(*errmsg), (int)flags);
	if (!rep)
		goto err_bad_put;
	errmsg = (struct nlmsgerr *)nlmsg_data(rep);
	errmsg->error = err;
	errmsg->msg = *nlh;
	if (!(flags & NLM_F_CAPPED)) {
		if (!nlmsg_append(skb, (uint32_t)nlmsg_len(nlh)))
			goto err_bad_put;
		mm_memcpy(nlmsg_data(&errmsg->msg), nlmsg_data(nlh),
			  (size_t)nlmsg_len(nlh));
	}
	if (tlvlen)
		nl_ack_tlv_fill(in_skb, skb, nlh, err, extack);
	nlmsg_end(skb, rep);
	(void)nlmsg_unicast(&nl_table[nlk->protocol].ksk, skb,
			    NETLINK_CB(in_skb).portid);
	return;

err_bad_put:
	nlmsg_free(skb);
err_skb:
	nl_set_error(nlk->s, ENOBUFS);
}

int netlink_rcv_skb(sk_buff_t *skb,
		    int (*cb)(sk_buff_t *, struct nlmsghdr *,
			      struct netlink_ext_ack *))
{
	struct netlink_ext_ack extack;
	struct nlmsghdr *nlh;
	int err;

	while (skb->len >= (uint32_t)nlmsg_total_size(0)) {
		uint32_t msglen;

		mm_memset(&extack, 0, sizeof(extack));
		nlh = nlmsg_hdr(skb);
		err = 0;
		if (nlh->nlmsg_len < (uint32_t)NLMSG_HDRLEN ||
		    skb->len < nlh->nlmsg_len)
			return 0;
		// only requests are for the kernel; control messages skipped
		if (!(nlh->nlmsg_flags & NLM_F_REQUEST))
			goto ack;
		if (nlh->nlmsg_type < NLMSG_MIN_TYPE)
			goto ack;
		err = cb(skb, nlh, &extack);
		if (err == -EINTR) // a dump started: no acknowledgement
			goto skip;
ack:
		if ((nlh->nlmsg_flags & NLM_F_ACK) || err)
			netlink_ack(skb, nlh, err, &extack);
skip:
		msglen = NLMSG_ALIGN(nlh->nlmsg_len);
		if (msglen > skb->len)
			msglen = skb->len;
		skb_pull(skb, msglen);
	}
	return 0;
}

/* ===========================================================================
 * Dumps
 * ======================================================================== */

static sk_buff_t *nl_dump_alloc(struct netlink_sock *nlk)
{
	uint32_t min = nlk->cb.min_dump_alloc > NLMSG_GOODSIZE ?
			       nlk->cb.min_dump_alloc :
			       NLMSG_GOODSIZE;
	uint32_t want = nlk->max_recvmsg_len > min ? nlk->max_recvmsg_len : min;
	sk_buff_t *skb;

	if (min > SKB_MAX_ALLOC)
		min = SKB_MAX_ALLOC;
	if (want > SKB_MAX_ALLOC)
		want = SKB_MAX_ALLOC;
	for (;;) {
		skb = skb_alloc_fit(0, want);
		if (!skb)
			skb = skb_alloc_headroom(0, want);
		if (skb || want == min)
			break;
		want = min;
	}
	/* A batch never exceeds what the reader takes in one receive (the
	 * buffer may be larger: its class). */
	if (skb && skb_tailroom(skb) > want)
		skb->end = skb->tail + want;
	return skb;
}

/* The NLMSG_DONE that ends a dump, with the dump's status (and the
 * extack message for a socket that asked for them). */
static int nl_dump_done(struct netlink_sock *nlk, sk_buff_t *skb,
			struct netlink_callback *cb,
			const struct netlink_ext_ack *extack)
{
	struct nlmsghdr *nlh;

	nlh = nlmsg_put_answer(skb, cb, NLMSG_DONE, sizeof(int),
			       NLM_F_MULTI | cb->answer_flags);
	if (!nlh)
		return -ENOBUFS;
	nl_dump_check_consistent(cb, nlh);
	mm_memcpy(nlmsg_data(nlh), &nlk->dump_done_errno, sizeof(int));
	if (extack->_msg && (nlk->flags & NLK_F_EXT_ACK)) {
		nlh->nlmsg_flags |= NLM_F_ACK_TLVS;
		if (!nla_put_string(skb, NLMSGERR_ATTR_MSG, extack->_msg))
			nlmsg_end(skb, nlh);
	}
	return 0;
}

/* One batch of the running dump.  Process context; takes cb_mutex. */
static int netlink_dump(struct netlink_sock *nlk)
{
	struct netlink_callback *cb = &nlk->cb;
	struct netlink_ext_ack extack;
	net_socket_t *s = nlk->s;
	sk_buff_t *skb = NULL, *req;
	int err = -EINVAL;

	mm_memset(&extack, 0, sizeof(extack));
	mutex_lock(&nlk->cb_mutex);
	if (!nlk->cb_running)
		goto errout_skb;
	err = -ENOBUFS;
	if (__atomic_load_n(&s->rx_mem, __ATOMIC_RELAXED) >=
	    (uint32_t)s->rcvbuf_size)
		goto errout_skb;
	skb = nl_dump_alloc(nlk);
	if (!skb)
		goto errout_skb;
	mm_memset(&NETLINK_CB(skb), 0, sizeof(struct netlink_skb_parms));
	if (nlk->dump_done_errno > 0) {
		cb->extack = &extack;
		nlk->dump_done_errno = cb->dump(skb, cb);
		/* EMSGSIZE with something in the skb: it is full and there
		 * is more.  (A callback that means EMSGSIZE for real returns
		 * it again on the next call with nothing put.) */
		if (nlk->dump_done_errno == -EMSGSIZE && skb->len)
			nlk->dump_done_errno = (int)skb->len;
		cb->extack = NULL;
	}
	if (nlk->dump_done_errno > 0 ||
	    skb_tailroom(skb) < (uint32_t)nlmsg_total_size(sizeof(int))) {
		mutex_unlock(&nlk->cb_mutex);
		if (nl_queue(nlk, skb, 0, 1) != NLQ_OK)
			skb_put(skb);
		dgram_wake(s);
		return 0;
	}
	if (nl_dump_done(nlk, skb, cb, &extack))
		goto errout_skb;
	if (nl_queue(nlk, skb, 0, 1) != NLQ_OK)
		skb_put(skb);
	dgram_wake(s);
	if (cb->done)
		cb->done(cb);
	nlk->cb_running = 0;
	req = cb->skb;
	cb->skb = NULL;
	mutex_unlock(&nlk->cb_mutex);
	skb_put(req);
	return 0;

errout_skb:
	mutex_unlock(&nlk->cb_mutex);
	skb_put(skb);
	return err;
}

int netlink_dump_start(struct netlink_ksock *ksk, sk_buff_t *skb,
		       const struct nlmsghdr *nlh,
		       struct netlink_dump_control *control)
{
	struct netlink_sock *nlk = NETLINK_CB(skb).sk;
	struct netlink_callback *cb;
	int ret;

	(void)ksk;
	might_sleep();
	if (!nlk || !control || !control->dump)
		return -ECONNREFUSED;
	mutex_lock(&nlk->cb_mutex);
	if (nlk->cb_running) {
		mutex_unlock(&nlk->cb_mutex);
		return -EBUSY;
	}
	cb = &nlk->cb;
	mm_memset(cb, 0, sizeof(*cb));
	cb->dump = control->dump;
	cb->done = control->done;
	cb->nlh = nlh;
	cb->data = control->data;
	cb->min_dump_alloc = control->min_dump_alloc;
	cb->flags = control->flags;
	cb->skb = skb_get(skb);
	cb->strict_check = (nlk->flags & NLK_F_STRICT_CHK) ? 1 : 0;
	if (control->start) {
		struct netlink_ext_ack extack;

		mm_memset(&extack, 0, sizeof(extack));
		cb->extack = &extack;
		ret = control->start(cb);
		cb->extack = NULL;
		if (ret) {
			skb_put(cb->skb);
			cb->skb = NULL;
			mutex_unlock(&nlk->cb_mutex);
			return ret;
		}
	}
	nlk->cb_running = 1;
	nlk->dump_done_errno = 0x7FFFFFFF;
	mutex_unlock(&nlk->cb_mutex);

	ret = netlink_dump(nlk);
	if (ret)
		return ret;
	/* Started: the request is not acknowledged (NLMSG_DONE ends it). */
	return -EINTR;
}

/* ===========================================================================
 * The socket family
 * ======================================================================== */

static int nl_create(net_socket_t *s, int type, int protocol)
{
	struct netlink_sock *nlk;

	if (type != SOCK_RAW && type != SOCK_DGRAM)
		return -ESOCKTNOSUPPORT;
	if (protocol < 0 || protocol >= NETLINK_MAX_PROTOCOLS ||
	    !__atomic_load_n(&nl_table[protocol].registered, __ATOMIC_ACQUIRE))
		return -EPROTONOSUPPORT;
	nlk = (struct netlink_sock *)kcalloc(1, sizeof(*nlk));
	if (!nlk)
		return -ENOMEM;
	nlk->s = s;
	nlk->protocol = protocol;
	mutex_init(&nlk->cb_mutex, "netlink-dump");
	s->protocol = protocol;
	s->proto_priv = nlk;
	return 0;
}

static struct netlink_release_notifier *nl_release_notifiers;

void netlink_register_release_notifier(struct netlink_release_notifier *nb)
{
	struct netlink_release_notifier *head;

	do {
		head = __atomic_load_n(&nl_release_notifiers, __ATOMIC_ACQUIRE);
		nb->next = head;
	} while (!__atomic_compare_exchange_n(&nl_release_notifiers, &head, nb,
					      0, __ATOMIC_RELEASE,
					      __ATOMIC_RELAXED));
}

static void nl_release(net_socket_t *s)
{
	struct netlink_sock *nlk = nlk_of(s);
	struct netlink_table *t;
	uint64_t left[NL_GROUP_WORDS];
	sk_buff_t *req = NULL;
	uint64_t f;

	if (!nlk)
		return;
	t = &nl_table[nlk->protocol];
	mm_memset(left, 0, sizeof(left));
	/* Off every table first: from here on nothing finds the socket, so
	 * nothing delivers to it while its state goes away. */
	spin_lock_irqsave(&nl_table_lock, &f);
	nl_unhash_locked(nlk);
	if (nlk->groups) {
		for (uint32_t g = 1; g <= NL_MAX_GROUPS; g++) {
			if (nl_group_bit(nlk, g)) {
				left[(g - 1) / 64] |= 1ULL << ((g - 1) % 64);
				nl_update_group_locked(nlk, g, 0);
			}
		}
	}
	spin_unlock_irqrestore(&nl_table_lock, f);
	if (t->unbind)
		for (uint32_t g = 1; g <= NL_MAX_GROUPS; g++)
			if (left[(g - 1) / 64] & (1ULL << ((g - 1) % 64)))
				t->unbind((int)g);

	if (nlk->portid)
		for (struct netlink_release_notifier *nb = __atomic_load_n(
			     &nl_release_notifiers, __ATOMIC_ACQUIRE);
		     nb; nb = nb->next)
			nb->fn(nlk->protocol, nlk->portid);

	mutex_lock(&nlk->cb_mutex);
	if (nlk->cb_running) {
		if (nlk->cb.done)
			nlk->cb.done(&nlk->cb);
		nlk->cb_running = 0;
		req = nlk->cb.skb;
		nlk->cb.skb = NULL;
	}
	mutex_unlock(&nlk->cb_mutex);
	skb_put(req);
	mutex_destroy(&nlk->cb_mutex);
	if (nlk->groups)
		kfree(nlk->groups);
	s->proto_priv = NULL;
	kfree(nlk);
}

static int nl_bind(net_socket_t *s, const void *addr, socklen_t len)
{
	struct netlink_sock *nlk = nlk_of(s);
	const struct sockaddr_nl *nla = (const struct sockaddr_nl *)addr;
	uint32_t groups, bound_portid;
	uint64_t f;
	int rc;

	if (!nlk)
		return -EBADF;
	if (len < sizeof(struct sockaddr_nl))
		return -EINVAL;
	if (nla->nl_family != AF_NETLINK)
		return -EINVAL;
	groups = nla->nl_groups;
	if (groups && !nl_allowed(nlk, NL_CFG_F_NONROOT_RECV))
		return -EPERM;
	if (nl_table[nlk->protocol].groups < 32)
		groups &= (1u << nl_table[nlk->protocol].groups) - 1;

	bound_portid = __atomic_load_n(&nlk->bound, __ATOMIC_ACQUIRE) ?
			       nlk->portid :
			       0;
	if (nlk->bound && nla->nl_pid != bound_portid)
		return -EINVAL;
	/* The groups first (their hooks may refuse), then the port. */
	for (uint32_t g = 1; g <= 32; g++) {
		int on = !!(groups & (1u << (g - 1)));

		if (!on && !nl_group_bit(nlk, g))
			continue;
		rc = nl_set_membership(nlk, g, on);
		if (rc)
			return rc;
	}
	if (!nlk->bound) {
		if (nla->nl_pid) {
			spin_lock_irqsave(&nl_table_lock, &f);
			rc = nl_insert_locked(nlk, nla->nl_pid);
			spin_unlock_irqrestore(&nl_table_lock, f);
		} else {
			rc = nl_autobind(nlk);
		}
		if (rc)
			return rc;
	}
	s->bound = 1;
	return 0;
}

static int nl_connect(net_socket_t *s, const void *addr, socklen_t len)
{
	struct netlink_sock *nlk = nlk_of(s);
	const struct sockaddr_nl *nla = (const struct sockaddr_nl *)addr;
	int rc = 0;

	if (!nlk)
		return -EBADF;
	if (len < sizeof(uint16_t))
		return -EINVAL;
	if (nla->nl_family == 0) { // AF_UNSPEC: disconnect
		nlk->dst_portid = 0;
		nlk->dst_group = 0;
		nlk->connected = 0;
		s->connected = 0;
		return 0;
	}
	if (nla->nl_family != AF_NETLINK)
		return -EINVAL;
	if (len < sizeof(struct sockaddr_nl))
		return -EINVAL;
	if ((nla->nl_groups || nla->nl_pid) &&
	    !nl_allowed(nlk, NL_CFG_F_NONROOT_SEND))
		return -EPERM;
	if (!nlk->bound)
		rc = nl_autobind(nlk);
	if (rc)
		return rc;
	nlk->dst_portid = nla->nl_pid;
	nlk->dst_group = nla->nl_groups ?
				 (uint32_t)__builtin_ffs((int)nla->nl_groups) :
				 0;
	nlk->connected = 1;
	s->connected = 1;
	return 0;
}

static int nl_getname(net_socket_t *s, void *addr, socklen_t *len, int peer)
{
	struct netlink_sock *nlk = nlk_of(s);
	struct sockaddr_nl *nla = (struct sockaddr_nl *)addr;

	if (!nlk)
		return -EBADF;
	mm_memset(nla, 0, sizeof(*nla));
	nla->nl_family = AF_NETLINK;
	if (peer) {
		if (!nlk->connected)
			return -ENOTCONN;
		nla->nl_pid = nlk->dst_portid;
		nla->nl_groups = nl_group_mask(nlk->dst_group);
	} else {
		nla->nl_pid = __atomic_load_n(&nlk->bound, __ATOMIC_ACQUIRE) ?
				      nlk->portid :
				      0;
		nla->nl_groups =
			nlk->groups ? (uint32_t)(nlk->groups[0] & 0xFFFFFFFFu) :
				      0;
	}
	*len = sizeof(*nla);
	return 0;
}

static size_t nl_iov_total(const struct msghdr *msg)
{
	size_t total = 0;

	for (int i = 0; i < msg->msg_iovlen; i++) {
		size_t l = msg->msg_iov[i].iov_len;

		if (l > 0x7FFFFFFF - total)
			return 0x7FFFFFFF;
		total += l;
	}
	return total;
}

/* Wait for room on the user socket at `portid' (a user sender): 0 to try
 * again, or -errno.  Sleeps a little at a time; nothing wakes a sender
 * when a reader drains (the receive side has no writer list). */
static int nl_wait_room(net_socket_t *s, uint64_t deadline)
{
	task_t *cur = sched_current();

	if (deadline && timer_ticks() >= deadline)
		return -EAGAIN;
	if (cur && signal_pending(cur))
		return -EINTR;
	hrtimer_sleep_until(hrtimer_now_ns() + 1000000ULL, NULL);
	(void)s;
	return 0;
}

static int nl_sendmsg(net_socket_t *s, const struct msghdr *msg, int flags)
{
	struct netlink_sock *nlk = nlk_of(s);
	struct netlink_table *t;
	uint32_t dst_portid, dst_group, skb_flags = 0;
	task_t *cur = sched_current();
	size_t len;
	sk_buff_t *skb;
	int err;

	if (!nlk)
		return -EBADF;
	if (flags & MSG_OOB)
		return -EOPNOTSUPP;
	if (__atomic_load_n(&s->tx_shutdown, __ATOMIC_ACQUIRE))
		return -EPIPE;
	t = &nl_table[nlk->protocol];
	if (msg->msg_name && msg->msg_namelen) {
		struct sockaddr_nl addr;

		if (msg->msg_namelen < sizeof(struct sockaddr_nl))
			return -EINVAL;
		if (copy_from_user(&addr, msg->msg_name, sizeof(addr)))
			return -EFAULT;
		if (addr.nl_family != AF_NETLINK)
			return -EINVAL;
		dst_portid = addr.nl_pid;
		dst_group = addr.nl_groups ?
				    (uint32_t)__builtin_ffs((int)addr.nl_groups) :
				    0;
		if ((dst_group || dst_portid) &&
		    !nl_allowed(nlk, NL_CFG_F_NONROOT_SEND))
			return -EPERM;
		skb_flags |= NETLINK_SKB_DST;
	} else {
		dst_portid = nlk->dst_portid;
		dst_group = nlk->dst_group;
	}
	if (!__atomic_load_n(&nlk->bound, __ATOMIC_ACQUIRE)) {
		err = nl_autobind(nlk);
		if (err)
			return err;
	}
	len = nl_iov_total(msg);
	if (len > (size_t)s->sndbuf_size - 32 || len > SKB_MAX_ALLOC)
		return -EMSGSIZE;
	skb = skb_alloc_fit(0, (uint32_t)(len ? len : 1));
	if (!skb)
		skb = skb_alloc_headroom(0, (uint32_t)(len ? len : 1));
	if (!skb)
		return -ENOBUFS;
	for (int i = 0; i < msg->msg_iovlen; i++) {
		size_t l = msg->msg_iov[i].iov_len;

		if (!l)
			continue;
		if (copy_from_user(skb_append(skb, (uint32_t)l),
				   msg->msg_iov[i].iov_base, l)) {
			skb_put(skb);
			return -EFAULT;
		}
	}
	mm_memset(&NETLINK_CB(skb), 0, sizeof(struct netlink_skb_parms));
	NETLINK_CB(skb).sk = nlk;
	NETLINK_CB(skb).portid = nlk->portid;
	NETLINK_CB(skb).dst_group = dst_group;
	NETLINK_CB(skb).flags = skb_flags;
	NETLINK_CB(skb).creds.pid = cur ? cur->tgid : 0;
	NETLINK_CB(skb).creds.uid = current_uid();
	NETLINK_CB(skb).creds.gid = current_gid();
	NETLINK_CB(skb).sender_capable = capable() ? 1 : 0;

	if (dst_group) {
		skb_get(skb);
		(void)nl_broadcast(nlk->protocol, skb, dst_portid, dst_group,
				   nlk);
	}
	if (dst_portid == 0) {
		/* To the kernel: the protocol's input, in this context; the
		 * message is the sender's until input() returns. */
		if (!t->input) {
			skb_put(skb);
			return -ECONNREFUSED;
		}
		t->input(skb);
		skb_put(skb);
		return (int)len;
	}
	/* To another user socket: it may make the sender wait for room. */
	{
		uint64_t deadline = s->snd_timeout_ticks ?
					    timer_ticks() + s->snd_timeout_ticks :
					    0;
		int nonblock = s->nonblock || (flags & MSG_DONTWAIT);

		for (;;) {
			net_socket_t *ds;
			int rc = nl_unicast_user(nlk->protocol, dst_portid,
						 skb, 0, &ds);

			if (rc == NLQ_OK) {
				dgram_wake(ds);
				return (int)len;
			}
			if (rc == NLQ_GONE) {
				skb_put(skb);
				return -ECONNREFUSED;
			}
			if (nonblock) {
				skb_put(skb);
				return -EAGAIN;
			}
			err = nl_wait_room(ds, deadline);
			if (err) {
				skb_put(skb);
				return err;
			}
		}
	}
}

/* Ancillary data of a received message into `cbuf' (cap bytes): the
 * group (NETLINK_PKTINFO) and the sender's credentials (SO_PASSCRED).
 * The bytes used; *trunc set when something did not fit. */
static size_t nl_build_cmsg(const struct netlink_sock *nlk, const sk_buff_t *skb,
			    uint8_t *cbuf, size_t cap, int *trunc)
{
	size_t used = 0;

	if (nlk->flags & NLK_F_RECV_PKTINFO) {
		struct nl_pktinfo info = { .group = NETLINK_CB(skb).dst_group };

		if (used + CMSG_SPACE(sizeof(info)) <= cap) {
			struct cmsghdr *c = (struct cmsghdr *)(cbuf + used);

			c->cmsg_len = CMSG_LEN(sizeof(info));
			c->cmsg_level = SOL_NETLINK;
			c->cmsg_type = NETLINK_PKTINFO;
			mm_memcpy(CMSG_DATA(c), &info, sizeof(info));
			used += CMSG_SPACE(sizeof(info));
		} else {
			*trunc = 1;
		}
	}
	if (nlk->flags & NLK_F_PASSCRED) {
		struct ucred cr = { .pid = NETLINK_CB(skb).creds.pid,
				    .uid = NETLINK_CB(skb).creds.uid,
				    .gid = NETLINK_CB(skb).creds.gid };

		if (used + CMSG_SPACE(sizeof(cr)) <= cap) {
			struct cmsghdr *c = (struct cmsghdr *)(cbuf + used);

			c->cmsg_len = CMSG_LEN(sizeof(cr));
			c->cmsg_level = SOL_SOCKET;
			c->cmsg_type = SCM_CREDENTIALS;
			mm_memcpy(CMSG_DATA(c), &cr, sizeof(cr));
			used += CMSG_SPACE(sizeof(cr));
		} else {
			*trunc = 1;
		}
	}
	return used;
}

static int nl_recvmsg(net_socket_t *s, struct msghdr *msg, int flags)
{
	struct netlink_sock *nlk = nlk_of(s);
	uint64_t deadline;
	size_t total, copied, off = 0;
	int peek = (flags & MSG_PEEK) != 0;
	sk_buff_t *skb;
	uint64_t f;
	int ret;

	if (!nlk)
		return -EBADF;
	if (flags & MSG_OOB)
		return -EOPNOTSUPP;
	msg->msg_flags = 0;
	if (flags & MSG_ERRQUEUE) {
		msg->msg_controllen = 0;
		return -EAGAIN; // no error queue on netlink sockets
	}
	total = nl_iov_total(msg);
	deadline = s->rcv_timeout_ticks ? timer_ticks() + s->rcv_timeout_ticks :
					  0;
	for (;;) {
		int e = dgram_take_error(s);

		if (e)
			return -e;
		skb = dgram_dequeue(s, peek);
		if (skb)
			break;
		if (__atomic_load_n(&s->rx_shutdown, __ATOMIC_ACQUIRE))
			return 0;
		e = dgram_wait(s, s->nonblock || (flags & MSG_DONTWAIT),
			       deadline);
		if (e)
			return e;
	}

	/* Read empty: the socket takes messages again. */
	spin_lock_irqsave(&s->lock, &f);
	if (skb_queue_empty(&s->rx_queue))
		nlk->congested = 0;
	spin_unlock_irqrestore(&s->lock, f);

	/* The largest buffer the reader offers sizes the dump batches. */
	if (total > nlk->max_recvmsg_len)
		nlk->max_recvmsg_len =
			total > NLMSG_DUMP_MAX ? NLMSG_DUMP_MAX : (uint32_t)total;

	copied = skb->len < total ? skb->len : total;
	for (int i = 0; i < msg->msg_iovlen && off < copied; i++) {
		size_t chunk = msg->msg_iov[i].iov_len;

		if (chunk > copied - off)
			chunk = copied - off;
		if (chunk && copy_to_user(msg->msg_iov[i].iov_base,
					  skb->data + off, chunk)) {
			skb_put(skb);
			return -EFAULT;
		}
		off += chunk;
	}
	if (skb->len > total)
		msg->msg_flags |= MSG_TRUNC;

	if (msg->msg_name) {
		struct sockaddr_nl a;
		socklen_t n = msg->msg_namelen < sizeof(a) ? msg->msg_namelen :
							     sizeof(a);

		mm_memset(&a, 0, sizeof(a));
		a.nl_family = AF_NETLINK;
		a.nl_pid = NETLINK_CB(skb).portid;
		a.nl_groups = nl_group_mask(NETLINK_CB(skb).dst_group);
		if (n && copy_to_user(msg->msg_name, &a, n)) {
			skb_put(skb);
			return -EFAULT;
		}
		msg->msg_namelen = sizeof(a);
	} else {
		msg->msg_namelen = 0;
	}

	if (msg->msg_control && msg->msg_controllen) {
		uint8_t cbuf[64];
		int trunc = 0;
		size_t cap = msg->msg_controllen < sizeof(cbuf) ?
				     msg->msg_controllen :
				     sizeof(cbuf);
		size_t used;

		mm_memset(cbuf, 0, sizeof(cbuf));
		used = nl_build_cmsg(nlk, skb, cbuf, cap, &trunc);
		if (used && copy_to_user(msg->msg_control, cbuf, used)) {
			skb_put(skb);
			return -EFAULT;
		}
		msg->msg_controllen = used;
		if (trunc)
			msg->msg_flags |= MSG_CTRUNC;
	} else {
		int trunc = 0;

		if (nl_build_cmsg(nlk, skb, NULL, 0, &trunc) || trunc)
			msg->msg_flags |= MSG_CTRUNC;
		msg->msg_controllen = 0;
	}

	ret = (flags & MSG_TRUNC) ? (int)skb->len : (int)copied;
	skb_put(skb);

	/* A dump in progress continues once the queue is half empty. */
	if (__atomic_load_n(&nlk->cb_running, __ATOMIC_ACQUIRE) &&
	    __atomic_load_n(&s->rx_mem, __ATOMIC_RELAXED) <=
		    (uint32_t)s->rcvbuf_size / 2) {
		int e = netlink_dump(nlk);

		if (e)
			nl_set_error(s, -e);
	}
	return ret;
}

static int nl_opt_int(const void *optval, socklen_t optlen, int *val)
{
	if (!optval || optlen < sizeof(int))
		return -EINVAL;
	mm_memcpy(val, optval, sizeof(int));
	return 0;
}

static void nl_flag(struct netlink_sock *nlk, uint32_t flag, int on)
{
	if (on)
		__atomic_fetch_or(&nlk->flags, flag, __ATOMIC_ACQ_REL);
	else
		__atomic_fetch_and(&nlk->flags, ~flag, __ATOMIC_ACQ_REL);
}

#define NL_RMEM_MAX 212992

static int nl_setsockopt(net_socket_t *s, int level, int optname,
			 const void *optval, socklen_t optlen)
{
	struct netlink_sock *nlk = nlk_of(s);
	int val = 0, rc;

	if (!nlk)
		return -EBADF;
	if (level == SOL_SOCKET) {
		switch (optname) {
		case SO_PASSCRED:
			rc = nl_opt_int(optval, optlen, &val);
			if (rc)
				return rc;
			nl_flag(nlk, NLK_F_PASSCRED, val != 0);
			return 0;
		case SO_RCVBUFFORCE:
		case SO_SNDBUFFORCE:
			rc = nl_opt_int(optval, optlen, &val);
			if (rc)
				return rc;
			if (!capable())
				return -EPERM;
			if (val < 0)
				val = 0;
			if (val > 0x7FFFFFFF / 2)
				val = 0x7FFFFFFF / 2;
			if (optname == SO_RCVBUFFORCE)
				s->rcvbuf_size = val * 2 > 2304 ? val * 2 : 2304;
			else
				s->sndbuf_size = val * 2 > 4608 ? val * 2 : 4608;
			return 0;
		default:
			return SOCK_OPT_GENERIC;
		}
	}
	if (level != SOL_NETLINK)
		return -ENOPROTOOPT;
	switch (optname) {
	case NETLINK_ADD_MEMBERSHIP:
	case NETLINK_DROP_MEMBERSHIP:
		rc = nl_opt_int(optval, optlen, &val);
		if (rc)
			return rc;
		if (!nl_allowed(nlk, NL_CFG_F_NONROOT_RECV))
			return -EPERM;
		return nl_set_membership(nlk, (uint32_t)val,
					 optname == NETLINK_ADD_MEMBERSHIP);
	case NETLINK_PKTINFO:
	case NETLINK_BROADCAST_ERROR:
	case NETLINK_NO_ENOBUFS:
	case NETLINK_LISTEN_ALL_NSID:
	case NETLINK_CAP_ACK:
	case NETLINK_EXT_ACK:
	case NETLINK_GET_STRICT_CHK: {
		uint32_t flag = optname == NETLINK_PKTINFO ? NLK_F_RECV_PKTINFO :
				optname == NETLINK_BROADCAST_ERROR ?
							     NLK_F_BROADCAST_SEND_ERROR :
				optname == NETLINK_NO_ENOBUFS ? NLK_F_RECV_NO_ENOBUFS :
				optname == NETLINK_LISTEN_ALL_NSID ?
							     NLK_F_LISTEN_ALL_NSID :
				optname == NETLINK_CAP_ACK ? NLK_F_CAP_ACK :
				optname == NETLINK_EXT_ACK ? NLK_F_EXT_ACK :
							     NLK_F_STRICT_CHK;

		rc = nl_opt_int(optval, optlen, &val);
		if (rc)
			return rc;
		if (optname == NETLINK_LISTEN_ALL_NSID && val && !capable())
			return -EPERM;
		nl_flag(nlk, flag, val != 0);
		if (optname == NETLINK_NO_ENOBUFS && val) {
			uint64_t f;

			/* No more overrun reports: a socket marked congested
			 * takes messages again. */
			spin_lock_irqsave(&s->lock, &f);
			nlk->congested = 0;
			spin_unlock_irqrestore(&s->lock, f);
			dgram_wake(s);
		}
		return 0;
	}
	case NETLINK_RX_RING:
	case NETLINK_TX_RING:
		return -ENOPROTOOPT; // mapped rings are not implemented
	default:
		return -ENOPROTOOPT;
	}
}

static int nl_getsockopt(net_socket_t *s, int level, int optname, void *optval,
			 socklen_t *optlen)
{
	struct netlink_sock *nlk = nlk_of(s);
	int val;

	if (!nlk)
		return -EBADF;
	if (level == SOL_SOCKET) {
		if (optname != SO_PASSCRED)
			return SOCK_OPT_GENERIC;
		val = (nlk->flags & NLK_F_PASSCRED) ? 1 : 0;
		goto put_int;
	}
	if (level != SOL_NETLINK)
		return -ENOPROTOOPT;
	switch (optname) {
	case NETLINK_PKTINFO:
		val = !!(nlk->flags & NLK_F_RECV_PKTINFO);
		break;
	case NETLINK_BROADCAST_ERROR:
		val = !!(nlk->flags & NLK_F_BROADCAST_SEND_ERROR);
		break;
	case NETLINK_NO_ENOBUFS:
		val = !!(nlk->flags & NLK_F_RECV_NO_ENOBUFS);
		break;
	case NETLINK_LISTEN_ALL_NSID:
		val = !!(nlk->flags & NLK_F_LISTEN_ALL_NSID);
		break;
	case NETLINK_CAP_ACK:
		val = !!(nlk->flags & NLK_F_CAP_ACK);
		break;
	case NETLINK_EXT_ACK:
		val = !!(nlk->flags & NLK_F_EXT_ACK);
		break;
	case NETLINK_GET_STRICT_CHK:
		val = !!(nlk->flags & NLK_F_STRICT_CHK);
		break;
	case NETLINK_LIST_MEMBERSHIPS: {
		/* The joined groups as 32-bit words, as many as the buffer
		 * holds (the length reports what was written). */
		uint32_t groups = nl_table[nlk->protocol].groups;
		socklen_t need = (socklen_t)(((groups + 31) / 32) * 4);
		socklen_t n = 0;
		uint64_t f;

		if (!optval || !optlen)
			return -EINVAL;
		spin_lock_irqsave(&nl_table_lock, &f);
		for (socklen_t pos = 0; pos + 4 <= *optlen && pos < need;
		     pos += 4) {
			uint32_t w = 0;
			uint32_t word = pos / 4;

			if (nlk->groups)
				w = (uint32_t)(nlk->groups[word / 2] >>
					       ((word % 2) * 32));
			mm_memcpy((uint8_t *)optval + pos, &w, 4);
			n = pos + 4;
		}
		spin_unlock_irqrestore(&nl_table_lock, f);
		*optlen = n;
		return 0;
	}
	default:
		return -ENOPROTOOPT;
	}
put_int:
	if (!optval || !optlen || *optlen < sizeof(int))
		return -EINVAL;
	mm_memcpy(optval, &val, sizeof(int));
	*optlen = sizeof(int);
	return 0;
}

const struct net_proto_ops netlink_proto_ops = {
	.family = AF_NETLINK,
	.create = nl_create,
	.release = nl_release,
	.bind = nl_bind,
	.connect = nl_connect,
	.getname = nl_getname,
	.sendmsg = nl_sendmsg,
	.recvmsg = nl_recvmsg,
	.setsockopt = nl_setsockopt,
	.getsockopt = nl_getsockopt,
	.ioctl = NULL,
};

void netlink_init(void)
{
	/* The protocols register their kernel sockets: rtnetlink first,
	 * so it hears of every device the drivers register next. */
	rtnetlink_init();
	genl_init();
}

/* Host harness of the wireless core (host/test-wifi.sh cfg): the kernel
 * pieces the core runs on, as small host fakes --
 *   - the netlink transport (af_netlink): kernel sockets, in-memory user
 *     sockets with a receive queue and multicast memberships, requests
 *     run synchronously through the protocol's input, dumps driven batch
 *     by batch until done, acknowledgements with extended-ack messages,
 *     release notifiers;
 *   - the net device registry: alloc/register/unregister, the rtnl
 *     mutex, holds, up/down with the wireless pre-up hook and the
 *     notifiers;
 *   - devfs for /dev/rfkill: one registered node, file handles with
 *     private data, user copies as memory copies, poll wake-ups;
 *   - the slab allocator of skb.c.
 * The real generic netlink (genetlink.c), attribute code (nlattr.c) and
 * skb code (skb.c) run on top of these.  With HN_REAL_NETLINK (the
 * real-program harness, host/test-wifi.sh wpa) the transport is the real
 * af_netlink.c over host/wifi/hsock.c instead.
 *
 * Copyright (C) 2026 The LikeOS Project */
#include <kernel/net/skb.h>
#include <kernel/net/net.h>
#include <kernel/net/netdevice.h>
#include <kernel/net/netlink/netlink.h>
#include <kernel/fs/device.h>
#include <kernel/ke/uaccess.h>
#include "hnet.h"

/* ---- memory.h and console.h ---- */
void mm_memset(void *dest, int val, size_t len)
{
	kmemset(dest, val, len);
}

void mm_memcpy(void *dest, const void *src, size_t len)
{
	kmemcpy(dest, src, len);
}

int kvsnprintf(char *buffer, size_t size, const char *format,
	       __builtin_va_list args)
{
	return h_vsnprintf(buffer, size, format, args);
}

/* ---- free memory the boot-time packet limits are sized from ---- */
uint64_t mm_get_free_pages(void);
uint64_t mm_get_free_pages(void)
{
	return 131072; // 512 MB
}

/* ---- slab of skb.c ---- */
void *slab_alloc(size_t size);
void slab_free(void *p);
void *slab_alloc(size_t size)
{
	return kcalloc(1, size);
}
void slab_free(void *p)
{
	kfree(p);
}
void net_housekeeping_kick(void);
void net_housekeeping_kick(void)
{
}

int mutex_held(const struct mutex *m)
{
	return m->locked && m->owner == (void *)sched_current();
}

/* ===========================================================================
 * The net device registry
 * ======================================================================== */

#define HN_MAX_DEVS 32
static net_device_t *hn_devs[HN_MAX_DEVS];
static int hn_next_ifindex = 2;
static struct mutex hn_rtnl = MUTEX_INITIALIZER("rtnl");
static struct netdev_notifier *hn_notifiers;
int (*volatile netdev_wireless_pre_up)(net_device_t *dev);
int hn_up_calls, hn_down_calls;

void rtnl_lock(void)
{
	mutex_lock(&hn_rtnl);
}
void rtnl_unlock(void)
{
	mutex_unlock(&hn_rtnl);
}
int rtnl_trylock(void)
{
	return mutex_trylock(&hn_rtnl);
}
int rtnl_is_locked(void)
{
	return mutex_is_locked(&hn_rtnl);
}

void register_netdevice_notifier(struct netdev_notifier *nb)
{
	nb->next = hn_notifiers;
	hn_notifiers = nb;
}

void call_netdevice_notifiers(unsigned long event, net_device_t *dev)
{
	for (struct netdev_notifier *nb = hn_notifiers; nb; nb = nb->next)
		nb->fn(nb, event, dev);
}

/* ---- IPv4 address notifiers: each device's addresses as a test sets
 * them (hn_set_inet_addrs), more than one possible ---- */
#define HN_MAX_INET 8
static struct inetaddr_notifier *hn_inet_chain;
static struct {
	net_device_t *dev;
	int n;
	uint32_t a[HN_MAX_INET];
} hn_inet[HN_MAX_DEVS];

void inetaddr_notifier_register(struct inetaddr_notifier *nb)
{
	rtnl_lock();
	nb->next = hn_inet_chain;
	hn_inet_chain = nb;
	rtnl_unlock();
}

void inetaddr_notifier_unregister(struct inetaddr_notifier *nb)
{
	rtnl_lock();
	for (struct inetaddr_notifier **pp = &hn_inet_chain; *pp;
	     pp = &(*pp)->next)
		if (*pp == nb) {
			*pp = nb->next;
			break;
		}
	rtnl_unlock();
}

void inetaddr_sync(void)
{
}

static void hn_inet_call(unsigned long ev, net_device_t *dev, uint32_t a)
{
	struct inet_addr_event ifa = { .dev = dev, .address = a,
				       .mask = 0xffffff00u };

	for (struct inetaddr_notifier *nb = hn_inet_chain; nb; nb = nb->next)
		nb->fn(nb, ev, &ifa);
}

int inet_dev_addr_list(net_device_t *dev, uint32_t *addrs, int max)
{
	int slot = dev->reg_slot;

	if (!rtnl_is_locked())
		test_bug("inet_dev_addr_list without rtnl", __FILE__, __LINE__,
			 __func__);
	if (slot < 0 || slot >= HN_MAX_DEVS || hn_inet[slot].dev != dev)
		return 0;
	for (int i = 0; i < hn_inet[slot].n && i < max; i++)
		addrs[i] = hn_inet[slot].a[i];
	return hn_inet[slot].n;
}

static int hn_inet_has(const uint32_t *a, int n, uint32_t x)
{
	for (int i = 0; i < n; i++)
		if (a[i] == x)
			return 1;
	return 0;
}

/* The addresses of `dev' become `addrs' (rtnl held): the ones that go
 * are reported gone one by one, then the new ones added. */
static void hn_set_inet_addrs_locked(net_device_t *dev, const uint32_t *addrs,
				     int n)
{
	int slot = dev->reg_slot;

	if (slot < 0 || slot >= HN_MAX_DEVS || n > HN_MAX_INET)
		test_bug("hn_set_inet_addrs: bad device or count", __FILE__,
			 __LINE__, __func__);
	if (hn_inet[slot].dev != dev) {
		hn_inet[slot].dev = dev;
		hn_inet[slot].n = 0;
	}
	for (int i = 0; i < hn_inet[slot].n;) {
		uint32_t x = hn_inet[slot].a[i];

		if (hn_inet_has(addrs, n, x)) {
			i++;
			continue;
		}
		for (int j = i; j + 1 < hn_inet[slot].n; j++)
			hn_inet[slot].a[j] = hn_inet[slot].a[j + 1];
		hn_inet[slot].n--;
		hn_inet_call(NETDEV_DOWN, dev, x);
	}
	for (int i = 0; i < n; i++) {
		if (hn_inet_has(hn_inet[slot].a, hn_inet[slot].n, addrs[i]))
			continue;
		hn_inet[slot].a[hn_inet[slot].n++] = addrs[i];
		hn_inet_call(NETDEV_UP, dev, addrs[i]);
	}
}

void hn_set_inet_addrs(net_device_t *dev, const uint32_t *addrs, int n)
{
	rtnl_lock();
	hn_set_inet_addrs_locked(dev, addrs, n);
	rtnl_unlock();
}

net_device_t *alloc_netdev_mqs(size_t sizeof_priv, const char *name,
			       unsigned char name_assign_type,
			       void (*setup)(net_device_t *dev),
			       unsigned int txqs, unsigned int rxqs)
{
	net_device_t *dev;
	size_t n = kstrlen(name);

	(void)txqs;
	(void)rxqs;
	if (n >= NETDEV_NAME_SIZE)
		return NULL;
	dev = kcalloc(1, sizeof(*dev) + sizeof_priv + 32);
	if (!dev)
		return NULL;
	dev->priv = (void *)(((uint64_t)(dev + 1) + 31) & ~(uint64_t)31);
	kmemcpy(dev->ifname, name, n + 1);
	dev->name = dev->ifname;
	dev->name_assign_type = name_assign_type;
	dev->mtu = 1500;
	dev->reg_slot = -1;
	if (setup)
		setup(dev);
	return dev;
}

/* A device's NAPI contexts, as kernel/net/napi.c keeps them: on
 * dev->napi_list from netif_napi_add() (the groups' own stand-ins call
 * hn_napi_link) until netif_napi_del(); free_netdev() takes off what is
 * left -- touching each context, so one freed while still listed (a
 * missing netif_napi_del) is a use after free here as there. */
void hn_napi_link(net_device_t *dev, struct napi_struct *n)
{
	if (!dev)
		return;
	for (struct napi_struct **pp = &dev->napi_list; *pp;
	     pp = &(*pp)->dev_next)
		if (*pp == n) {
			*pp = n->dev_next;
			break;
		}
	n->dev_next = dev->napi_list;
	dev->napi_list = n;
}

unsigned int hn_napi_deleted;

void netif_napi_del(struct napi_struct *n)
{
	net_device_t *dev = n->dev;

	hn_napi_deleted++;
	if (!dev)
		return;
	for (struct napi_struct **pp = &dev->napi_list; *pp;
	     pp = &(*pp)->dev_next)
		if (*pp == n) {
			*pp = n->dev_next;
			break;
		}
	n->dev_next = NULL;
}

void free_netdev(net_device_t *dev)
{
	if (!dev)
		return;
	while (dev->napi_list)
		netif_napi_del(dev->napi_list);
	if (dev->priv_destructor)
		dev->priv_destructor(dev);
	kfree(dev);
}

static void hn_expand_name(net_device_t *dev)
{
	const char *t = dev->ifname;
	char prefix[NETDEV_NAME_SIZE];
	size_t pl = 0;

	while (t[pl] && t[pl] != '%' && pl < NETDEV_NAME_SIZE - 4) {
		prefix[pl] = t[pl];
		pl++;
	}
	if (!t[pl])
		return; /* a fixed name */
	for (int n = 0; n < 100; n++) {
		char cand[NETDEV_NAME_SIZE];
		int taken = 0;

		ksnprintf(cand, sizeof(cand), "%.*s%d", (int)pl, prefix, n);
		for (int i = 0; i < HN_MAX_DEVS; i++)
			if (hn_devs[i] && !kstrcmp(hn_devs[i]->ifname, cand))
				taken = 1;
		if (!taken) {
			kmemcpy(dev->ifname, cand, kstrlen(cand) + 1);
			return;
		}
	}
}

int register_netdevice(net_device_t *dev)
{
	if (!rtnl_is_locked())
		test_bug("register_netdevice without rtnl", __FILE__, __LINE__,
			 __func__);
	for (int i = 0; i < HN_MAX_DEVS; i++) {
		if (hn_devs[i])
			continue;
		hn_expand_name(dev);
		dev->ifindex = hn_next_ifindex++;
		dev->reg_slot = (int16_t)i;
		dev->reg_state = NETREG_REGISTERED;
		dev->refcnt = 1;
		dev->core_ready = 1;
		hn_devs[i] = dev;
		call_netdevice_notifiers(NETDEV_REGISTER, dev);
		return 0;
	}
	return -ENOSPC;
}

int register_netdev(net_device_t *dev)
{
	int r;

	rtnl_lock();
	r = register_netdevice(dev);
	rtnl_unlock();
	return r;
}

int dev_change_flags(net_device_t *dev, uint32_t flags)
{
	if (flags & IFF_UP) {
		if (dev->flags & IFF_UP)
			return 0;
		if (dev->ieee80211_ptr && netdev_wireless_pre_up) {
			int rc = netdev_wireless_pre_up(dev);

			if (rc < 0)
				return rc;
		}
		if (dev->open) {
			int rc = dev->open(dev);

			if (rc < 0)
				return rc;
		}
		dev->flags |= IFF_UP;
		hn_up_calls++;
		call_netdevice_notifiers(NETDEV_UP, dev);
		return 0;
	}
	if (!(dev->flags & IFF_UP))
		return 0;
	call_netdevice_notifiers(NETDEV_GOING_DOWN, dev);
	dev->flags &= ~IFF_UP;
	if (dev->stop)
		(void)dev->stop(dev);
	hn_down_calls++;
	call_netdevice_notifiers(NETDEV_DOWN, dev);
	return 0;
}

void unregister_netdevice(net_device_t *dev)
{
	if (!rtnl_is_locked())
		test_bug("unregister_netdevice without rtnl", __FILE__,
			 __LINE__, __func__);
	if (dev->flags & IFF_UP)
		(void)dev_change_flags(dev, 0);
	dev->reg_state = NETREG_UNREGISTERING;
	hn_devs[dev->reg_slot] = NULL;
	if (hn_inet[dev->reg_slot].dev == dev) {
		hn_set_inet_addrs_locked(dev, NULL, 0);
		hn_inet[dev->reg_slot].dev = NULL;
	}
	call_netdevice_notifiers(NETDEV_UNREGISTER, dev);
	dev->reg_slot = -1;
	dev->reg_state = NETREG_UNREGISTERED;
}

void unregister_netdev(net_device_t *dev)
{
	rtnl_lock();
	unregister_netdevice(dev);
	rtnl_unlock();
}

void dev_hold(net_device_t *dev)
{
	if (dev)
		__atomic_add_fetch(&dev->refcnt, 1, __ATOMIC_RELAXED);
}

void dev_put(net_device_t *dev)
{
	if (dev)
		__atomic_sub_fetch(&dev->refcnt, 1, __ATOMIC_RELAXED);
}

net_device_t *dev_get_by_index(int ifindex)
{
	for (int i = 0; i < HN_MAX_DEVS; i++) {
		if (hn_devs[i] && hn_devs[i]->ifindex == ifindex) {
			dev_hold(hn_devs[i]);
			return hn_devs[i];
		}
	}
	return NULL;
}

#ifndef HN_REAL_NETLINK /* the real af_netlink.c instead (hsock.c) */
/* ===========================================================================
 * The netlink transport
 * ======================================================================== */

struct netlink_ksock {
	int unit;
	int used;
	struct netlink_kernel_cfg cfg;
};

struct hn_sock {
	int used;
	uint32_t portid;
	int capable;
	uint64_t groups[4];
	skb_queue_t q;
	int dump_running;
	struct netlink_callback cb;
	struct netlink_ext_ack dump_ext;
};

#define HN_MAX_SOCKS 64
static struct netlink_ksock hn_ksk[NETLINK_MAX_PROTOCOLS];
static struct hn_sock hn_socks[HN_MAX_SOCKS];
static uint32_t hn_next_portid = 1000;
static struct netlink_release_notifier *hn_release;
int hn_dump_batches;

static struct hn_sock *hn_find(uint32_t portid)
{
	for (int i = 0; i < HN_MAX_SOCKS; i++)
		if (hn_socks[i].used && hn_socks[i].portid == portid)
			return &hn_socks[i];
	return NULL;
}

struct netlink_ksock *netlink_kernel_create(int unit,
					    const struct netlink_kernel_cfg *cfg)
{
	if (unit < 0 || unit >= NETLINK_MAX_PROTOCOLS)
		return NULL;
	hn_ksk[unit].unit = unit;
	hn_ksk[unit].used = 1;
	hn_ksk[unit].cfg = *cfg;
	return &hn_ksk[unit];
}

int netlink_change_ngroups(struct netlink_ksock *ksk, unsigned int groups)
{
	(void)ksk;
	(void)groups;
	return 0;
}

int netlink_strict_get_check(const sk_buff_t *skb)
{
	(void)skb;
	return 0;
}

void netlink_register_release_notifier(struct netlink_release_notifier *nb)
{
	nb->next = hn_release;
	hn_release = nb;
}

static void hn_enqueue(struct hn_sock *s, sk_buff_t *skb)
{
	skb_queue_tail(&s->q, skb);
}

int netlink_unicast(struct netlink_ksock *ksk, sk_buff_t *skb,
		    uint32_t portid, int nonblock)
{
	struct hn_sock *s = hn_find(portid);
	int len = (int)skb->len;

	(void)ksk;
	(void)nonblock;
	if (!s) {
		skb_put(skb);
		return -ECONNREFUSED;
	}
	hn_enqueue(s, skb);
	return len;
}

static int hn_in_group(struct hn_sock *s, uint32_t group)
{
	if (!group || group > 255)
		return 0;
	return (s->groups[group / 64] >> (group % 64)) & 1;
}

int netlink_broadcast(struct netlink_ksock *ksk, sk_buff_t *skb,
		      uint32_t portid, uint32_t group, unsigned int allocation)
{
	int delivered = 0;

	(void)ksk;
	(void)allocation;
	for (int i = 0; i < HN_MAX_SOCKS; i++) {
		struct hn_sock *s = &hn_socks[i];
		sk_buff_t *c;

		if (!s->used || s->portid == portid || !hn_in_group(s, group))
			continue;
		c = skb_copy(skb);
		if (!c)
			continue;
		hn_enqueue(s, c);
		delivered++;
	}
	skb_put(skb);
	return delivered ? 0 : -ESRCH;
}

int netlink_has_listeners(struct netlink_ksock *ksk, unsigned int group)
{
	(void)ksk;
	for (int i = 0; i < HN_MAX_SOCKS; i++)
		if (hn_socks[i].used && hn_in_group(&hn_socks[i], group))
			return 1;
	return 0;
}

int nlmsg_notify(struct netlink_ksock *ksk, sk_buff_t *skb, uint32_t portid,
		 unsigned int group, int report, unsigned int flags)
{
	if (group) {
		sk_buff_t *c = report ? skb_copy(skb) : NULL;

		(void)netlink_broadcast(ksk, skb, portid, group, flags);
		if (c)
			(void)netlink_unicast(ksk, c, portid, 1);
		return 0;
	}
	if (report)
		return netlink_unicast(ksk, skb, portid, 1);
	skb_put(skb);
	return 0;
}

void netlink_ack(sk_buff_t *in_skb, struct nlmsghdr *nlh, int err,
		 const struct netlink_ext_ack *extack)
{
	uint32_t portid = NETLINK_CB(in_skb).portid;
	size_t mlen = 0;
	const char *msg = extack ? (extack->_msg ? extack->_msg : NULL) : NULL;
	struct nlmsghdr *rep;
	struct nlmsgerr *e;
	sk_buff_t *skb;

	if (msg)
		mlen = kstrlen(msg) + 1;
	skb = nlmsg_new(sizeof(struct nlmsgerr) + nlmsg_len(nlh) + mlen + 64, 0);
	if (!skb)
		return;
	rep = nlmsg_put(skb, portid, nlh->nlmsg_seq, NLMSG_ERROR,
			sizeof(struct nlmsgerr), msg ? NLM_F_ACK_TLVS : 0);
	if (!rep) {
		skb_put(skb);
		return;
	}
	e = nlmsg_data(rep);
	e->error = err;
	e->msg = *nlh;
	if (msg)
		(void)nla_put_string(skb, NLMSGERR_ATTR_MSG, msg);
	nlmsg_end(skb, rep);
	(void)netlink_unicast(NULL, skb, portid, 1);
}

int netlink_rcv_skb(sk_buff_t *skb,
		    int (*cb)(sk_buff_t *, struct nlmsghdr *,
			      struct netlink_ext_ack *))
{
	uint32_t off = 0;

	while (off + NLMSG_HDRLEN <= skb->len) {
		struct nlmsghdr *nlh = (struct nlmsghdr *)(skb->data + off);
		struct netlink_ext_ack extack;
		int err = 0;
		uint32_t mlen;

		kmemset(&extack, 0, sizeof(extack));
		if (nlh->nlmsg_len < (uint32_t)NLMSG_HDRLEN ||
		    nlh->nlmsg_len > skb->len - off)
			return 0;
		if (!(nlh->nlmsg_flags & NLM_F_REQUEST))
			goto ack;
		if (nlh->nlmsg_type < NLMSG_MIN_TYPE)
			goto ack;
		err = cb(skb, nlh, &extack);
		if (err == -EINTR)
			goto skip;
ack:
		if ((nlh->nlmsg_flags & NLM_F_ACK) || err)
			netlink_ack(skb, nlh, err, &extack);
skip:
		mlen = NLMSG_ALIGN(nlh->nlmsg_len);
		if (mlen > skb->len - off)
			mlen = skb->len - off;
		off += mlen;
	}
	return 0;
}

int netlink_dump_start(struct netlink_ksock *ksk, sk_buff_t *skb,
		       const struct nlmsghdr *nlh,
		       struct netlink_dump_control *control)
{
	struct hn_sock *s = hn_find(NETLINK_CB(skb).portid);
	int err;

	(void)ksk;
	if (!s)
		return -ECONNREFUSED;
	if (s->dump_running)
		return -EBUSY;
	kmemset(&s->cb, 0, sizeof(s->cb));
	kmemset(&s->dump_ext, 0, sizeof(s->dump_ext));
	s->cb.skb = skb_get(skb);
	s->cb.nlh = nlh;
	s->cb.dump = control->dump;
	s->cb.done = control->done;
	s->cb.data = control->data;
	s->cb.min_dump_alloc = control->min_dump_alloc;
	s->cb.extack = &s->dump_ext;
	if (control->start) {
		err = control->start(&s->cb);
		if (err) {
			skb_put(s->cb.skb);
			s->cb.skb = NULL;
			return err;
		}
	}
	s->dump_running = 1;
	return -EINTR;
}

static void hn_run_dump(struct hn_sock *s)
{
	int guard = 0;

	while (s->dump_running) {
		uint32_t size = s->cb.min_dump_alloc > NLMSG_GOODSIZE ?
					s->cb.min_dump_alloc :
					NLMSG_GOODSIZE;
		sk_buff_t *out = nlmsg_new(size, 0);
		int rc;

		if (!out)
			test_bug("dump skb", __FILE__, __LINE__, __func__);
		hn_dump_batches++;
		rc = s->cb.dump(out, &s->cb);
		if (rc > 0) {
			if (!out->len)
				test_bug("dump made no progress", __FILE__,
					 __LINE__, __func__);
			hn_enqueue(s, out);
			if (++guard > 100000)
				test_bug("endless dump", __FILE__, __LINE__,
					 __func__);
			continue;
		}
		{
			struct nlmsghdr *d = nlmsg_put(out,
						       NETLINK_CB(s->cb.skb).portid,
						       s->cb.nlh->nlmsg_seq,
						       NLMSG_DONE, sizeof(int),
						       NLM_F_MULTI);

			if (d) {
				*(int *)nlmsg_data(d) = rc < 0 ? rc : 0;
				nlmsg_end(out, d);
			}
		}
		hn_enqueue(s, out);
		if (s->cb.done)
			s->cb.done(&s->cb);
		s->dump_running = 0;
		skb_put(s->cb.skb);
		s->cb.skb = NULL;
	}
}

uint32_t hn_open(int capable)
{
	for (int i = 0; i < HN_MAX_SOCKS; i++) {
		struct hn_sock *s = &hn_socks[i];

		if (s->used)
			continue;
		kmemset(s, 0, sizeof(*s));
		s->used = 1;
		s->portid = hn_next_portid++;
		s->capable = capable;
		skb_queue_init(&s->q, "hn_sock");
		return s->portid;
	}
	return 0;
}

void hn_close(uint32_t portid)
{
	struct hn_sock *s = hn_find(portid);
	sk_buff_t *skb;

	if (!s)
		return;
	s->used = 0;
	if (s->dump_running) {
		if (s->cb.done)
			s->cb.done(&s->cb);
		skb_put(s->cb.skb);
		s->dump_running = 0;
	}
	while ((skb = skb_dequeue(&s->q)))
		skb_put(skb);
	for (struct netlink_release_notifier *nb = hn_release; nb; nb = nb->next)
		nb->fn(NETLINK_GENERIC, portid);
}

void hn_join(uint32_t portid, uint32_t group)
{
	struct hn_sock *s = hn_find(portid);

	if (s && group && group < 256)
		s->groups[group / 64] |= 1ULL << (group % 64);
}

int hn_send(uint32_t portid, const void *buf, uint32_t len)
{
	struct hn_sock *s = hn_find(portid);
	sk_buff_t *skb;

	if (!s || !hn_ksk[NETLINK_GENERIC].used)
		return -EINVAL;
	skb = skb_alloc_fit(0, len ? len : 1);
	if (!skb)
		return -ENOMEM;
	if (len)
		kmemcpy(skb_append(skb, len), buf, len);
	kmemset(&NETLINK_CB(skb), 0, sizeof(NETLINK_CB(skb)));
	NETLINK_CB(skb).portid = portid;
	NETLINK_CB(skb).sender_capable = (uint8_t)s->capable;
	hn_ksk[NETLINK_GENERIC].cfg.input(skb);
	skb_put(skb);
	s = hn_find(portid);
	if (s && s->dump_running)
		hn_run_dump(s);
	return 0;
}

int hn_recv(uint32_t portid, void *buf, uint32_t len)
{
	struct hn_sock *s = hn_find(portid);
	sk_buff_t *skb;
	uint32_t n;

	if (!s)
		return -EINVAL;
	skb = skb_dequeue(&s->q);
	if (!skb)
		return -EAGAIN;
	n = skb->len < len ? skb->len : len;
	kmemcpy(buf, skb->data, n);
	n = skb->len;
	skb_put(skb);
	return (int)n;
}

int hn_pending(uint32_t portid)
{
	struct hn_sock *s = hn_find(portid);

	return s ? (int)skb_queue_len(&s->q) : 0;
}

void hn_drain(uint32_t portid)
{
	struct hn_sock *s = hn_find(portid);
	sk_buff_t *skb;

	if (!s)
		return;
	while ((skb = skb_dequeue(&s->q)))
		skb_put(skb);
}

#endif /* !HN_REAL_NETLINK */

/* ===========================================================================
 * devfs for /dev/rfkill
 * ======================================================================== */

struct vfs_file {
	void *priv;
	struct devfs_node *node;
};

static struct devfs_node *hn_nodes[8];

int chrdev_register(unsigned int major, const char *name)
{
	(void)major;
	(void)name;
	return 0;
}

int device_register(struct devfs_node *node)
{
	for (int i = 0; i < 8; i++) {
		if (!hn_nodes[i]) {
			hn_nodes[i] = node;
			node->registered = 1;
			return 0;
		}
	}
	return -ENOSPC;
}

void *device_file_priv(vfs_file_t *file)
{
	return file->priv;
}

void device_file_set_priv(vfs_file_t *file, void *priv)
{
	file->priv = priv;
}

void poll_wait(struct poll_table *pt, void *owner, struct wait_queue_head *h)
{
	(void)pt;
	(void)owner;
	(void)h;
}

void poll_notify_wq(struct wait_queue_head *h)
{
	(void)h;
	h_wq_wake();
}

int copy_to_user(void *dst, const void *src, size_t len)
{
	kmemcpy(dst, src, len);
	return 0;
}

int copy_from_user(void *dst, const void *src, size_t len)
{
	kmemcpy(dst, src, len);
	return 0;
}

int hn_capable = 1;
int capable(void)
{
	return hn_capable;
}

vfs_file_t *hn_dev_open(const char *path)
{
	for (int i = 0; i < 8; i++) {
		struct devfs_node *n = hn_nodes[i];
		vfs_file_t *f;

		if (!n || kstrcmp(n->path, path))
			continue;
		f = kcalloc(1, sizeof(*f));
		f->node = n;
		if (n->ops->open && n->ops->open(n, f, 0, sched_current())) {
			kfree(f);
			return NULL;
		}
		return f;
	}
	return NULL;
}

void hn_dev_close(vfs_file_t *f)
{
	if (f->node->ops->release)
		f->node->ops->release(f);
	kfree(f);
}

long hn_dev_read(vfs_file_t *f, void *buf, long n, int nonblock)
{
	return f->node->ops->read(f, buf, n, nonblock);
}

long hn_dev_write(vfs_file_t *f, const void *buf, long n)
{
	return f->node->ops->write(f, buf, n, 0);
}

long hn_dev_ioctl(vfs_file_t *f, unsigned long req, void *arg)
{
	return f->node->ops->ioctl(f, req, arg, sched_current());
}

short hn_dev_poll(vfs_file_t *f, short events)
{
	return f->node->ops->poll(f, events, NULL);
}

/* ===========================================================================
 * /sys: the wireless core's directories (kernel/net/wireless/wl_sysfs.c)
 * live in the pseudo file system, which the harnesses do not build; the
 * core's accessors behind them (wl_sysfs.h) are tested directly.
 * ======================================================================== */
void wl_sysfs_init(void);
void wl_sysfs_init(void)
{
}

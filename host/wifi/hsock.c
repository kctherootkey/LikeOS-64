/* Kernel-side socket layer of the real-program harness (host/test-wifi.sh
 * wpa): the part of kernel/net/socket.c and kernel/net/datagram.c the
 * netlink family (kernel/net/netlink/af_netlink.c, compiled unchanged)
 * runs on, and the interface ioctls of kernel/net/socket.c over the
 * device registry of hnet.c.
 *
 *   - a socket table of net_socket_t slots, set up as sock_create() does
 *     for a family socket (the datagram defaults, the family's create);
 *   - the socket-level options netlink leaves to the socket layer
 *     (SO_RCVBUF/SO_SNDBUF: twice the value, the same limits);
 *   - the datagram queue helpers (dgram_*), with the same accounting and
 *     readiness; a blocking wait parks the caller on the global wake
 *     sequence and is reported as a hang when nothing comes for a long
 *     time (a reply or acknowledgement the kernel never sent);
 *   - SIOCGIFINDEX/SIOCGIFNAME/SIOCGIFFLAGS/SIOCSIFFLAGS/SIOCGIFHWADDR/
 *     SIOCSIFHWADDR/SIOCGIFMTU with net_ioctl()'s semantics.
 *
 * The host side (host/wifi/wpa_shim.c) reaches these as hs_*() after the
 * kernel objects' symbols were renamed (k_ prefix): every program's
 * AF_NETLINK descriptor is one of these sockets.
 *
 * Copyright (C) 2026 The LikeOS Project */
#include <kernel/net/net.h>
#include <kernel/net/ip.h>
#include <kernel/net/skb.h>
#include <kernel/net/netdevice.h>
#include <kernel/net/netlink/netlink.h>
#include <kernel/ke/hrtimer.h>
#include "hsock.h"

#define HS_MAX 128
#define HS_RMEM_MAX 212992
#define HS_WMEM_MAX 212992
#define HS_MIN_RCVBUF 2304
#define HS_MIN_SNDBUF 4608
/* A blocking receive that waits this long waits for something the kernel
 * will never send. */
#define HS_HANG_NS (20ULL * 1000 * 1000 * 1000)

static net_socket_t hs_socks[HS_MAX];
static spinlock_t hs_lock = SPINLOCK_INIT("hs_socks");
static void (*hs_hook)(int idx);
unsigned long long hs_hangs;

void hs_set_wake_hook(void (*fn)(int idx))
{
	hs_hook = fn;
}

/* A thread of a host program entering the kernel: its own task. */
static void hs_enter(void)
{
	if (!kshim_current_or_null())
		kshim_init_main();
}

static net_socket_t *hs_get(int idx)
{
	if (idx < 0 || idx >= HS_MAX ||
	    !__atomic_load_n(&hs_socks[idx].active, __ATOMIC_ACQUIRE))
		return NULL;
	return &hs_socks[idx];
}

/* ---- what the socket layer gives a family ---- */

int sock_slot(const net_socket_t *s)
{
	if (s < hs_socks || s >= hs_socks + HS_MAX)
		return -1;
	return (int)(s - hs_socks);
}

void dgram_wake(net_socket_t *s)
{
	int idx = sock_slot(s);

	h_wq_wake();
	if (idx >= 0 && hs_hook)
		hs_hook(idx);
}

void sock_wake_slots(const uint64_t *bits)
{
	for (int i = 0; i < HS_MAX; i++)
		if (bits[i / 64] & (1ULL << (i % 64)))
			dgram_wake(&hs_socks[i]);
}

static void dgram_update_ready_locked(net_socket_t *s)
{
	s->udp_rx_ready = !skb_queue_empty(&s->rx_queue) ||
			  !skb_queue_empty(&s->err_queue) || s->error != 0;
}

int dgram_wait(net_socket_t *s, int nonblock, uint64_t deadline)
{
	uint64_t until = hrtimer_now_ns() + HS_HANG_NS;

	(void)deadline;
	if (nonblock)
		return -EAGAIN;
	for (;;) {
		unsigned long seq = h_wq_seq();

		if (__atomic_load_n(&s->udp_rx_ready, __ATOMIC_ACQUIRE) ||
		    __atomic_load_n(&s->rx_shutdown, __ATOMIC_ACQUIRE))
			return 0;
		if (hrtimer_now_ns() > until) {
			hs_hangs++;
			kprintf("hsock: a blocking receive on socket %d waited "
				"%llu s for nothing\n",
				sock_slot(s), HS_HANG_NS / 1000000000ULL);
			return -ETIMEDOUT;
		}
		h_wq_wait(seq);
	}
}

sk_buff_t *dgram_dequeue(net_socket_t *s, int peek)
{
	sk_buff_t *skb;
	uint64_t f;

	spin_lock_irqsave(&s->lock, &f);
	if (peek) {
		skb = skb_get(skb_peek(&s->rx_queue));
	} else {
		skb = __skb_dequeue(&s->rx_queue);
		if (skb) {
			BUG_ON(s->rx_mem < skb->truesize);
			s->rx_mem -= skb->truesize;
		}
	}
	dgram_update_ready_locked(s);
	spin_unlock_irqrestore(&s->lock, f);
	return skb;
}

int dgram_take_error(net_socket_t *s)
{
	uint64_t f;
	int e;

	spin_lock_irqsave(&s->lock, &f);
	e = s->error;
	s->error = 0;
	dgram_update_ready_locked(s);
	spin_unlock_irqrestore(&s->lock, f);
	return e;
}

int signal_pending(task_t *t)
{
	(void)t;
	return 0;
}

uint32_t current_uid(void)
{
	return 0;
}

uint32_t current_gid(void)
{
	return 0;
}

/* ---- the socket calls ---- */

int hs_socket(int domain, int type, int protocol)
{
	const struct net_proto_ops *ops;
	net_socket_t *s = NULL;
	uint64_t f;
	int idx = -ENOMEM, rc;

	hs_enter();
	if (domain != AF_NETLINK)
		return -EAFNOSUPPORT;
	ops = &netlink_proto_ops;
	if (type != SOCK_RAW && type != SOCK_DGRAM)
		return -ESOCKTNOSUPPORT;
	spin_lock_irqsave(&hs_lock, &f);
	for (int i = 0; i < HS_MAX; i++) {
		if (hs_socks[i].active)
			continue;
		s = &hs_socks[i];
		mm_memset(s, 0, sizeof(*s));
		s->type = type;
		s->protocol = (uint8_t)protocol;
		s->domain = domain;
		s->ref_count = 1;
		s->sndbuf_size = HS_WMEM_MAX;
		s->rcvbuf_size = HS_RMEM_MAX;
		s->lock = (spinlock_t)SPINLOCK_INIT("sock");
		skb_queue_init(&s->rx_queue, "sock_rxq");
		skb_queue_init(&s->err_queue, "sock_errq");
		s->pops = ops;
		__atomic_store_n(&s->active, 1, __ATOMIC_RELEASE);
		idx = i;
		break;
	}
	spin_unlock_irqrestore(&hs_lock, f);
	if (idx < 0)
		return idx;
	rc = ops->create(s, type, protocol);
	if (rc < 0) {
		hs_close(idx);
		return rc;
	}
	return idx;
}

int hs_close(int idx)
{
	net_socket_t *s = hs_get(idx);
	sk_buff_t *skb;
	uint64_t f;

	hs_enter();
	if (!s)
		return -EBADF;
	spin_lock_irqsave(&s->lock, &f);
	s->closed = 1;
	spin_unlock_irqrestore(&s->lock, f);
	if (s->pops && s->pops->release)
		s->pops->release(s);
	while ((skb = skb_dequeue(&s->rx_queue)))
		skb_put(skb);
	while ((skb = skb_dequeue(&s->err_queue)))
		skb_put(skb);
	__atomic_store_n(&s->active, 0, __ATOMIC_RELEASE);
	return 0;
}

int hs_bind(int idx, const void *addr, unsigned len)
{
	net_socket_t *s = hs_get(idx);
	uint8_t k[128];

	hs_enter();
	if (!s)
		return -EBADF;
	if (len > sizeof(k))
		return -EINVAL;
	mm_memset(k, 0, sizeof(k));
	mm_memcpy(k, addr, len);
	return s->pops->bind(s, k, len);
}

int hs_connect(int idx, const void *addr, unsigned len)
{
	net_socket_t *s = hs_get(idx);
	uint8_t k[128];

	hs_enter();
	if (!s)
		return -EBADF;
	if (len > sizeof(k))
		return -EINVAL;
	mm_memset(k, 0, sizeof(k));
	mm_memcpy(k, addr, len);
	return s->pops->connect(s, k, len);
}

/* getsockname()/getpeername() as sock_family_getname(): as much as the
 * buffer holds, the real length back. */
int hs_getname(int idx, void *addr, unsigned *len, int peer)
{
	net_socket_t *s = hs_get(idx);
	uint8_t k[128];
	socklen_t klen = sizeof(k);
	unsigned given = *len;
	int rc;

	hs_enter();
	if (!s)
		return -EBADF;
	mm_memset(k, 0, sizeof(k));
	rc = s->pops->getname(s, k, &klen, peer);
	if (rc < 0)
		return rc;
	if (given > klen)
		given = klen;
	mm_memcpy(addr, k, given);
	*len = klen;
	return 0;
}

int hs_setsockopt(int idx, int level, int name, const void *val, unsigned len)
{
	net_socket_t *s = hs_get(idx);
	int rc, ival = 0;

	hs_enter();
	if (!s)
		return -EBADF;
	rc = s->pops->setsockopt(s, level, name, val, len);
	if (rc != SOCK_OPT_GENERIC)
		return rc;
	if (level != SOL_SOCKET)
		return -ENOPROTOOPT;
	if (val && len >= sizeof(int))
		mm_memcpy(&ival, val, sizeof(int));
	switch (name) {
	case SO_SNDBUF: {
		int v = ival < 0 ? 0 : ival > HS_WMEM_MAX ? HS_WMEM_MAX : ival;

		s->sndbuf_size = v * 2 > HS_MIN_SNDBUF ? v * 2 : HS_MIN_SNDBUF;
		return 0;
	}
	case SO_RCVBUF: {
		int v = ival < 0 ? 0 : ival > HS_RMEM_MAX ? HS_RMEM_MAX : ival;

		s->rcvbuf_size = v * 2 > HS_MIN_RCVBUF ? v * 2 : HS_MIN_RCVBUF;
		return 0;
	}
	case SO_PRIORITY:
		return 0;
	default:
		return -ENOPROTOOPT;
	}
}

int hs_getsockopt(int idx, int level, int name, void *val, unsigned *len)
{
	net_socket_t *s = hs_get(idx);
	socklen_t l = *len;
	int rc, v;

	hs_enter();
	if (!s)
		return -EBADF;
	rc = s->pops->getsockopt(s, level, name, val, &l);
	if (rc != SOCK_OPT_GENERIC) {
		*len = l;
		return rc;
	}
	if (level != SOL_SOCKET)
		return -ENOPROTOOPT;
	switch (name) {
	case SO_SNDBUF:
		v = s->sndbuf_size;
		break;
	case SO_RCVBUF:
		v = s->rcvbuf_size;
		break;
	case SO_TYPE:
		v = s->type;
		break;
	case SO_PROTOCOL:
		v = s->protocol;
		break;
	case SO_DOMAIN:
		v = s->domain;
		break;
	default:
		return -ENOPROTOOPT;
	}
	if (*len < sizeof(int))
		return -EINVAL;
	mm_memcpy(val, &v, sizeof(int));
	*len = sizeof(int);
	return 0;
}

long hs_sendmsg(int idx, struct msghdr *m, int flags)
{
	net_socket_t *s = hs_get(idx);

	hs_enter();
	if (!s)
		return -EBADF;
	return s->pops->sendmsg(s, m, flags);
}

long hs_recvmsg(int idx, struct msghdr *m, int flags)
{
	net_socket_t *s = hs_get(idx);

	hs_enter();
	if (!s)
		return -EBADF;
	return s->pops->recvmsg(s, m, flags);
}

void hs_set_nonblock(int idx, int on)
{
	net_socket_t *s = hs_get(idx);

	if (s)
		s->nonblock = on;
}

int hs_readable(int idx)
{
	net_socket_t *s = hs_get(idx);

	return s && (__atomic_load_n(&s->udp_rx_ready, __ATOMIC_ACQUIRE) ||
		     __atomic_load_n(&s->rx_shutdown, __ATOMIC_ACQUIRE));
}

/* ---- interface ioctls (net_ioctl's semantics) ---- */

static net_device_t *hs_dev_by_name(const char *name)
{
	for (int i = 1; i < 256; i++) {
		net_device_t *d = dev_get_by_index(i);

		if (!d)
			continue;
		if (!kstrncmp(d->ifname, name, IFNAMSIZ))
			return d;
		dev_put(d);
	}
	return NULL;
}

int hs_ifindex(const char *name)
{
	net_device_t *d;
	int i;

	hs_enter();
	d = hs_dev_by_name(name);
	if (!d)
		return 0;
	i = d->ifindex;
	dev_put(d);
	return i;
}

int hs_ifname(int ifindex, char *name)
{
	net_device_t *d;

	hs_enter();
	d = ifindex > 0 ? dev_get_by_index(ifindex) : NULL;
	if (!d)
		return -ENODEV;
	mm_memset(name, 0, IFNAMSIZ);
	mm_memcpy(name, d->ifname, kstrlen(d->ifname) < IFNAMSIZ - 1 ?
					   kstrlen(d->ifname) :
					   IFNAMSIZ - 1);
	dev_put(d);
	return 0;
}

int hs_ioctl(unsigned long req, struct ifreq *ifr)
{
	char name[IFNAMSIZ];
	net_device_t *dev;
	int rc = 0;

	hs_enter();
	if (req == SIOCGIFNAME)
		return hs_ifname(ifr->ifr_ifindex, ifr->ifr_name);
	mm_memcpy(name, ifr->ifr_name, IFNAMSIZ);
	name[IFNAMSIZ - 1] = 0;
	dev = hs_dev_by_name(name);
	if (!dev)
		return -ENODEV;
	switch (req) {
	case SIOCGIFINDEX:
		ifr->ifr_ifindex = dev->ifindex;
		break;
	case SIOCGIFFLAGS: {
		uint32_t f = dev->flags & IFF_UP;

		if ((dev->flags & IFF_UP) && (dev->flags & IFF_RUNNING))
			f |= IFF_RUNNING;
		f |= IFF_BROADCAST | IFF_MULTICAST;
		ifr->ifr_flags = (short)f;
		break;
	}
	case SIOCSIFFLAGS:
		rtnl_lock();
		rc = dev_change_flags(dev, (uint16_t)ifr->ifr_flags & IFF_UP);
		rtnl_unlock();
		break;
	case SIOCGIFHWADDR:
		ifr->ifr_hwaddr.sa_family = ARPHRD_ETHER;
		mm_memcpy(ifr->ifr_hwaddr.sa_data, dev->mac_addr, ETH_ALEN);
		break;
	case SIOCSIFHWADDR:
		if (ifr->ifr_hwaddr.sa_family != ARPHRD_ETHER) {
			rc = -EINVAL;
			break;
		}
		rtnl_lock();
		rc = dev_set_mac_address(dev,
					 (const uint8_t *)ifr->ifr_hwaddr.sa_data);
		rtnl_unlock();
		break;
	case SIOCGIFMTU:
		ifr->ifr_mtu = (int)dev->mtu;
		break;
	default:
		rc = -EINVAL;
		break;
	}
	dev_put(dev);
	return rc;
}

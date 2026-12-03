// LikeOS — AF_PACKET sockets
//
// See packet.h.  The sockets are on one list (packet_list).  Writers --
// socket creation and release, bind, the device events, filter and
// membership changes -- change it and the sockets' state under
// packet_lock (a spinlock taken with interrupts off); the taps walk it
// under RCU with no lock (kernel/ke/rcu.h): a frame is matched against
// every running socket -- protocol (or ETH_P_ALL), bound interface,
// direction -- its filter run on the frame where it lies (linear or in
// page fragments), and what the filter keeps copied into a new skb
// queued on the socket (dgram_enqueue: charged to SO_RCVBUF, under the
// socket's own lock).  A socket that receives ("running": it has a
// protocol and its device is up) is counted in packet_sockets_active,
// which the taps read first, and in per-protocol counters that let a
// frame no socket wants go by without the walk.  The wakeups happen
// after the walk.
//
// Lifetime: a released socket is unlinked (list_del_rcu) and its state
// freed only after a grace period (synchronize_net), so a tap that found
// it finishes with it first; a replaced filter is freed after a grace
// period too (kfree_rcu).  The per-socket counters are atomic (the taps
// of several CPUs count concurrently).
//
// A socket bound to an interface holds the device; the device
// notifier takes the socket off the interface when it goes down (the
// socket reads ENETDOWN once) and lets go of it when it unregisters.
//
// Frames without a link header (the loopback device; this stack carries
// bare IPv4 datagrams there) are shown to SOCK_RAW sockets with an
// Ethernet header of zero addresses and the frame's protocol, as a
// loopback interface with an Ethernet-like header shows them everywhere.
//
// Copyright (C) 2026 The LikeOS Project

#include <kernel/net/packet/packet.h>
#include <kernel/net/net.h>
#include <kernel/net/ip.h>
#include <kernel/net/netdevice.h>
#include <kernel/ke/sched.h>
#include <kernel/ke/cred.h>
#include <kernel/ke/timer.h>
#include <kernel/ke/hrtimer.h>
#include <kernel/ke/uaccess.h>
#include <kernel/ke/percpu.h>
#include <kernel/ke/rculist.h>
#include <kernel/mm/memory.h>
#include <kernel/io/console.h>
#include <kernel/dev/rand/random.h>
#include <kernel/uapi/bug.h>

struct packet_mc {
	struct packet_mc *next;
	int ifindex;
	uint16_t type; // PACKET_MR_*
	uint16_t alen;
	uint8_t addr[8];
	int count;
};

struct packet_sock {
	struct list_head node; // packet_list (RCU)
	net_socket_t *s;
	int type; // SOCK_RAW or SOCK_DGRAM
	uint16_t num; // protocol (host order), 0: none
	uint8_t running; // on the receive path
	uint8_t auxdata;
	uint8_t origdev;
	uint8_t ignore_outgoing;
	uint8_t filter_locked;
	uint8_t _pad;
	int ifindex; // bound interface, 0: any, -1: it went away
	net_device_t *dev; // held while bound to an interface
	int version; // PACKET_VERSION
	int reserve; // PACKET_RESERVE (accepted)
	int copy_thresh, loss, tstamp_type, qdisc_bypass;
	struct bpf_classic_prog *filter; // RCU
	struct packet_mc *mclist;
	volatile uint32_t st_packets, st_drops; // PACKET_STATISTICS (atomic)
};

// What a queued frame carries beside its bytes (skb->cb).
struct packet_skb_cb {
	struct sockaddr_ll sa;
	uint32_t origlen; // the frame's length before the filter cut it
	uint16_t net_off; // the network header's offset in the copy
};
#define PACKET_CB(skb) ((struct packet_skb_cb *)((skb)->cb))
BUILD_BUG_ON(sizeof(struct packet_skb_cb) > SKB_CB_SIZE);

volatile int packet_sockets_active;
static LIST_HEAD(packet_list); // RCU readers: the taps; writers: packet_lock
static spinlock_t packet_lock = SPINLOCK_INIT("packet");

/* The receiving sockets by protocol, for the taps to skip a frame no
 * socket wants without taking packet_lock: the ETH_P_ALL ones, and the
 * others counted in buckets by protocol.  Changed under packet_lock with
 * `running'; read without it (a socket starting meanwhile may miss the
 * frame in flight, as it would a moment earlier). */
#define PK_PROTO_BUCKETS 64
static volatile int pk_all_running;
static volatile int pk_proto_running[PK_PROTO_BUCKETS];

static inline unsigned int pk_proto_bucket(uint16_t proto)
{
	return (proto ^ (proto >> 6) ^ (proto >> 12)) & (PK_PROTO_BUCKETS - 1);
}

static inline int pk_frame_wanted(uint16_t proto)
{
	return __atomic_load_n(&pk_all_running, __ATOMIC_RELAXED) ||
	       __atomic_load_n(&pk_proto_running[pk_proto_bucket(proto)],
			       __ATOMIC_RELAXED);
}

static inline struct packet_sock *pk_of(net_socket_t *s)
{
	return (struct packet_sock *)s->proto_priv;
}

static inline uint16_t pk_htons(uint16_t v)
{
	return (uint16_t)((v >> 8) | (v << 8));
}

static inline uint32_t pk_cpu(void)
{
	return read_gs_base_msr() ? this_cpu_id() : 0;
}

static int pk_is_l3_dev(const net_device_t *dev)
{
	return dev == net_get_loopback() || dev->type == ARPHRD_LOOPBACK;
}

/* Start or stop receiving (packet_lock held). */
static void pk_set_running_locked(struct packet_sock *po, int on)
{
	volatile int *cnt;

	if (on == po->running)
		return;
	__atomic_store_n(&po->running, (uint8_t)on, __ATOMIC_RELEASE);
	cnt = po->num == ETH_P_ALL ? &pk_all_running :
				     &pk_proto_running[pk_proto_bucket(po->num)];
	if (on) {
		__atomic_fetch_add(cnt, 1, __ATOMIC_ACQ_REL);
		__atomic_fetch_add(&packet_sockets_active, 1, __ATOMIC_ACQ_REL);
	} else {
		__atomic_fetch_sub(cnt, 1, __ATOMIC_ACQ_REL);
		__atomic_fetch_sub(&packet_sockets_active, 1, __ATOMIC_ACQ_REL);
	}
}

static void pk_set_error(net_socket_t *s, int err)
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
 * Receive: the taps
 * ======================================================================== */

// A frame as the taps see it: an skb (linear or not) and where its
// headers are.
struct pk_frame {
	net_device_t *dev;
	const sk_buff_t *skb;
	int has_eth; // an Ethernet header at offset 0 of the skb's data
	uint32_t l3_off; // the network header's offset in the skb's data
	uint32_t l3_len;
	uint16_t proto; // host order
	uint8_t pkttype;
	const struct packet_sock *origin; // the sender, which never sees it
	uint64_t tstamp;
};

// The transport header's offset from the network header (IPv4), 0 when
// unknown.
static uint32_t pk_pay_offset(const struct pk_frame *fr)
{
	uint8_t buf;
	const uint8_t *v;

	if (fr->proto != ETH_P_IP || fr->l3_len < 20)
		return 0;
	v = skb_header_pointer(fr->skb, (int)fr->l3_off, 1, &buf);
	if (!v || (v[0] >> 4) != 4)
		return 0;
	return (uint32_t)(v[0] & 0xF) * 4;
}

// The made-up Ethernet header of a frame that has none.
static void pk_synth_eth(const struct pk_frame *fr, uint8_t hdr[ETH_HLEN])
{
	mm_memset(hdr, 0, ETH_HLEN);
	hdr[12] = (uint8_t)(fr->proto >> 8);
	hdr[13] = (uint8_t)fr->proto;
}

/* A copy of the frame for socket `type', the first `snap' bytes of its
 * view (RAW: from the Ethernet header, a zero one made up when there is
 * none; DGRAM: from the network header), gathered from wherever the bytes
 * are. */
static sk_buff_t *pk_copy(int type, const struct pk_frame *fr, uint32_t snap,
			  uint32_t origlen)
{
	uint32_t l2 = type == SOCK_RAW ? ETH_HLEN : 0;
	sk_buff_t *skb;
	uint8_t *p;
	struct packet_skb_cb *cb;
	int rc = 0;

	if (snap > origlen)
		snap = origlen;
	skb = skb_alloc(snap ? snap : 1);
	if (!skb)
		return NULL;
	p = skb_append(skb, snap);
	if (l2 && fr->has_eth) {
		rc = skb_copy_bits(fr->skb, 0, p, snap);
	} else if (l2) {
		uint8_t hdr[ETH_HLEN];
		uint32_t n = snap < ETH_HLEN ? snap : ETH_HLEN;

		pk_synth_eth(fr, hdr);
		mm_memcpy(p, hdr, n);
		if (snap > ETH_HLEN)
			rc = skb_copy_bits(fr->skb, fr->l3_off, p + ETH_HLEN,
					   snap - ETH_HLEN);
	} else if (snap) {
		rc = skb_copy_bits(fr->skb, fr->l3_off, p, snap);
	}
	if (rc) {
		skb_put(skb);
		return NULL;
	}
	skb->tstamp_ns = fr->tstamp;
	skb->protocol = fr->proto;
	skb->pkt_type = fr->pkttype;
	skb->dev = NULL; // the socket keeps no device pointer
	cb = PACKET_CB(skb);
	mm_memset(cb, 0, sizeof(*cb));
	cb->sa.sll_family = AF_PACKET;
	cb->sa.sll_protocol = pk_htons(fr->proto);
	cb->sa.sll_ifindex = fr->dev->ifindex;
	cb->sa.sll_hatype = pk_is_l3_dev(fr->dev) ? ARPHRD_LOOPBACK :
				    (fr->dev->type ? fr->dev->type :
						     ARPHRD_ETHER);
	cb->sa.sll_pkttype = fr->pkttype;
	cb->sa.sll_halen = ETH_ALEN;
	if (fr->has_eth &&
	    skb_copy_bits(fr->skb, ETH_ALEN, cb->sa.sll_addr, ETH_ALEN))
		mm_memset(cb->sa.sll_addr, 0, ETH_ALEN);
	cb->origlen = origlen;
	cb->net_off = (uint16_t)l2;
	return skb;
}

/* Run socket `po''s filter on the frame as the socket would read it: the
 * bytes to keep (0: drop). */
static uint32_t pk_run_filter(const struct packet_sock *po, int type,
			      const struct bpf_classic_prog *filter,
			      const struct pk_frame *fr, uint32_t origlen)
{
	struct bpf_pkt v;
	uint8_t synth[ETH_HLEN];

	mm_memset(&v, 0, sizeof(v));
	v.skb = fr->skb;
	if (type == SOCK_RAW && fr->has_eth) {
		v.skb_off = 0;
	} else if (type == SOCK_RAW) {
		/* No link header: the filter sees the made-up one followed by
		 * the frame, as the reader will. */
		pk_synth_eth(fr, synth);
		v.pre = synth;
		v.pre_len = ETH_HLEN;
		v.skb_off = fr->l3_off;
	} else {
		v.skb_off = fr->l3_off;
	}
	v.len = origlen;
	v.mac_off = fr->has_eth ? 0 : -1;
	v.mac_len = fr->has_eth ? fr->l3_len + ETH_HLEN : 0;
	v.net_off = (int32_t)fr->l3_off;
	v.net_len = fr->l3_len;
	v.protocol = fr->proto;
	v.pkttype = fr->pkttype;
	v.ifindex = fr->dev->ifindex;
	v.hatype = fr->dev->type;
	v.pay_offset = pk_pay_offset(fr) + (type == SOCK_RAW ? ETH_HLEN : 0);
	v.cpu = pk_cpu();
	v.random = random_u32();
	(void)po;
	return bpf_classic_run(filter, &v);
}

/* Deliver to every socket that wants the frame.  Lock-free (RCU): any
 * context, the skb is only read. */
static void pk_deliver(const struct pk_frame *fr)
{
	uint64_t wake[NET_MAX_SOCKETS / 64];
	struct packet_sock *po;
	int any = 0;

	/* Most frames are of a protocol no socket asked for (the EAPOL
	 * socket of a supplicant sees no data traffic): those go on without
	 * the walk. */
	if (!pk_frame_wanted(fr->proto))
		return;
	mm_memset(wake, 0, sizeof(wake));
	rcu_read_lock();
	list_for_each_entry_rcu(po, &packet_list, node) {
		const struct bpf_classic_prog *filter;
		uint16_t num;
		int ifindex, type = po->type;
		uint32_t origlen, snap;
		sk_buff_t *c;
		int slot;

		if (!__atomic_load_n(&po->running, __ATOMIC_ACQUIRE))
			continue;
		num = __atomic_load_n(&po->num, __ATOMIC_RELAXED);
		if (num != ETH_P_ALL && num != fr->proto)
			continue;
		ifindex = __atomic_load_n(&po->ifindex, __ATOMIC_RELAXED);
		if (ifindex && ifindex != fr->dev->ifindex)
			continue;
		if (fr->pkttype == PACKET_OUTGOING &&
		    (__atomic_load_n(&po->ignore_outgoing, __ATOMIC_RELAXED) ||
		     po == fr->origin))
			continue;
		origlen = fr->l3_len + (type == SOCK_RAW ? ETH_HLEN : 0);
		snap = origlen;
		filter = rcu_dereference(po->filter);
		if (filter) {
			snap = pk_run_filter(po, type, filter, fr, origlen);
			if (!snap)
				continue; // filtered out: not counted
		}
		__atomic_fetch_add(&po->st_packets, 1, __ATOMIC_RELAXED);
		c = pk_copy(type, fr, snap, origlen);
		if (!c || dgram_enqueue(po->s, c) < 0) {
			__atomic_fetch_add(&po->st_drops, 1, __ATOMIC_RELAXED);
			skb_put(c);
			continue;
		}
		slot = sock_slot(po->s);
		if (slot >= 0) {
			wake[slot / 64] |= 1ULL << (slot % 64);
			any = 1;
		}
	}
	rcu_read_unlock();
	if (any)
		sock_wake_slots(wake);
}

void packet_rcv_tap(sk_buff_t *skb, uint16_t ethertype)
{
	struct pk_frame fr;

	if (!skb->dev || skb->len < ETH_HLEN)
		return;
	fr.dev = skb->dev;
	fr.skb = skb;
	fr.has_eth = 1;
	fr.l3_off = ETH_HLEN;
	fr.l3_len = skb->len - ETH_HLEN;
	fr.proto = ethertype;
	fr.pkttype = skb->pkt_type;
	fr.origin = NULL;
	fr.tstamp = skb->tstamp_ns ? skb->tstamp_ns : hrtimer_now_ns();
	pk_deliver(&fr);
}

void packet_rcv_tap_l3(sk_buff_t *skb)
{
	struct pk_frame fr;

	if (!skb->dev || !skb->len)
		return;
	fr.dev = skb->dev;
	fr.skb = skb;
	fr.has_eth = 0;
	fr.l3_off = 0;
	fr.l3_len = skb->len;
	fr.proto = skb->protocol ? skb->protocol : ETH_P_IP;
	// the loopback device's own frames are to us; looped back group ones
	fr.pkttype = pk_is_l3_dev(skb->dev) ? PACKET_HOST : PACKET_LOOPBACK;
	fr.origin = NULL;
	fr.tstamp = skb->tstamp_ns ? skb->tstamp_ns : hrtimer_now_ns();
	pk_deliver(&fr);
}

void packet_xmit_tap(sk_buff_t *skb)
{
	struct pk_frame fr;
	net_device_t *dev = skb->dev;

	if (!dev || !skb->len)
		return;
	fr.dev = dev;
	fr.skb = skb;
	if (pk_is_l3_dev(dev)) {
		fr.has_eth = 0;
		fr.l3_off = 0;
		fr.l3_len = skb->len;
		fr.proto = skb->protocol ? skb->protocol : ETH_P_IP;
	} else {
		uint8_t et[2];

		if (skb->len < ETH_HLEN ||
		    skb_copy_bits(skb, 12, et, 2))
			return;
		fr.has_eth = 1;
		fr.l3_off = ETH_HLEN;
		fr.l3_len = skb->len - ETH_HLEN;
		fr.proto = (uint16_t)((et[0] << 8) | et[1]);
	}
	fr.pkttype = PACKET_OUTGOING;
	/* A packet socket does not see what it sent itself. */
	fr.origin = (const struct packet_sock *)skb->sk;
	fr.tstamp = hrtimer_now_ns();
	pk_deliver(&fr);
}

/* ===========================================================================
 * Binding and the device events
 * ======================================================================== */

static int pk_do_bind(struct packet_sock *po, int ifindex, uint16_t proto)
{
	net_device_t *dev = NULL, *old;
	int down = 0;
	uint64_t f;

	if (ifindex < 0)
		return -EINVAL;
	if (ifindex) {
		dev = dev_get_by_index(ifindex);
		if (!dev)
			return -ENODEV;
	}
	spin_lock_irqsave(&packet_lock, &f);
	pk_set_running_locked(po, 0);
	old = po->dev;
	po->dev = dev; // the hold moves to the socket
	po->ifindex = ifindex;
	po->num = proto;
	if (proto) {
		if (!dev || netif_running(dev))
			pk_set_running_locked(po, 1);
		else
			down = 1;
	}
	spin_unlock_irqrestore(&packet_lock, f);
	dev_put(old);
	if (down)
		pk_set_error(po->s, ENETDOWN);
	po->s->bound = 1;
	return 0;
}

static void packet_netdev_event(struct netdev_notifier *nb, unsigned long ev,
				net_device_t *dev)
{
	uint64_t wake[NET_MAX_SOCKETS / 64];
	struct packet_mc *dead = NULL;
	int puts = 0, any = 0;
	uint64_t f;

	struct packet_sock *po;

	(void)nb;
	if (ev != NETDEV_DOWN && ev != NETDEV_UNREGISTER && ev != NETDEV_UP)
		return;
	mm_memset(wake, 0, sizeof(wake));
	spin_lock_irqsave(&packet_lock, &f);
	list_for_each_entry(po, &packet_list, node) {
		if (ev == NETDEV_UNREGISTER) {
			/* Memberships on it end with it (nothing to undo on
			 * a device that is gone); freed after the lock. */
			struct packet_mc **pp = &po->mclist;

			while (*pp) {
				struct packet_mc *m = *pp;

				if (m->ifindex == dev->ifindex) {
					*pp = m->next;
					m->next = dead;
					dead = m;
				} else {
					pp = &m->next;
				}
			}
		}
		if (!po->ifindex || po->ifindex != dev->ifindex)
			continue;
		if (ev == NETDEV_UP) {
			if (po->num && !po->running)
				pk_set_running_locked(po, 1);
			continue;
		}
		if (po->running) {
			int slot = sock_slot(po->s);
			uint64_t sf;

			pk_set_running_locked(po, 0);
			spin_lock_irqsave(&po->s->lock, &sf);
			if (po->s->active) {
				po->s->error = ENETDOWN;
				po->s->udp_rx_ready = 1;
			}
			spin_unlock_irqrestore(&po->s->lock, sf);
			if (slot >= 0) {
				wake[slot / 64] |= 1ULL << (slot % 64);
				any = 1;
			}
		}
		if (ev == NETDEV_UNREGISTER) {
			po->ifindex = -1;
			if (po->dev == dev) {
				po->dev = NULL;
				puts++;
			}
		}
	}
	spin_unlock_irqrestore(&packet_lock, f);
	while (puts--)
		dev_put(dev);
	while (dead) {
		struct packet_mc *next = dead->next;

		kfree(dead);
		dead = next;
	}
	if (any)
		sock_wake_slots(wake);
}

static struct netdev_notifier packet_notifier = {
	.fn = packet_netdev_event,
};

/* ===========================================================================
 * Memberships (PACKET_ADD_MEMBERSHIP / PACKET_DROP_MEMBERSHIP)
 * ======================================================================== */

static int pk_mc_apply(net_device_t *dev, const struct packet_mc *m, int on)
{
	switch (m->type) {
	case PACKET_MR_MULTICAST:
		return on ? dev_mc_add(dev, m->addr) : dev_mc_del(dev, m->addr);
	case PACKET_MR_PROMISC:
		return dev_set_promiscuity(dev, on ? 1 : -1);
	case PACKET_MR_ALLMULTI:
		return dev_set_allmulti(dev, on ? 1 : -1);
	default:
		return -EINVAL;
	}
}

static int pk_mc_eq(const struct packet_mc *m, const struct packet_mreq *mr)
{
	if (m->ifindex != mr->mr_ifindex || m->type != mr->mr_type ||
	    m->alen != mr->mr_alen)
		return 0;
	for (int i = 0; i < mr->mr_alen; i++)
		if (m->addr[i] != mr->mr_address[i])
			return 0;
	return 1;
}

static int pk_mc_add(struct packet_sock *po, const struct packet_mreq *mr)
{
	struct packet_mc *m, *nm;
	net_device_t *dev;
	uint64_t f;
	int rc;

	if (mr->mr_type != PACKET_MR_MULTICAST &&
	    mr->mr_type != PACKET_MR_PROMISC &&
	    mr->mr_type != PACKET_MR_ALLMULTI) {
		return mr->mr_type == PACKET_MR_UNICAST ? -EOPNOTSUPP : -EINVAL;
	}
	if (mr->mr_alen > 8)
		return -EINVAL;
	dev = dev_get_by_index(mr->mr_ifindex);
	if (!dev)
		return -ENODEV;
	if (mr->mr_type == PACKET_MR_MULTICAST &&
	    (mr->mr_alen != ETH_ALEN || !(mr->mr_address[0] & 1))) {
		dev_put(dev);
		return -EINVAL;
	}
	nm = (struct packet_mc *)kcalloc(1, sizeof(*nm));
	if (!nm) {
		dev_put(dev);
		return -ENOBUFS;
	}
	spin_lock_irqsave(&packet_lock, &f);
	for (m = po->mclist; m; m = m->next) {
		if (pk_mc_eq(m, mr)) {
			m->count++;
			spin_unlock_irqrestore(&packet_lock, f);
			kfree(nm);
			dev_put(dev);
			return 0;
		}
	}
	nm->ifindex = mr->mr_ifindex;
	nm->type = mr->mr_type;
	nm->alen = mr->mr_alen;
	mm_memcpy(nm->addr, mr->mr_address, mr->mr_alen);
	nm->count = 1;
	nm->next = po->mclist;
	po->mclist = nm;
	spin_unlock_irqrestore(&packet_lock, f);
	rc = pk_mc_apply(dev, nm, 1);
	if (rc) {
		spin_lock_irqsave(&packet_lock, &f);
		for (struct packet_mc **pp = &po->mclist; *pp; pp = &(*pp)->next) {
			if (*pp == nm) {
				*pp = nm->next;
				break;
			}
		}
		spin_unlock_irqrestore(&packet_lock, f);
		kfree(nm);
	}
	dev_put(dev);
	return rc < 0 ? rc : 0;
}

static int pk_mc_drop(struct packet_sock *po, const struct packet_mreq *mr)
{
	struct packet_mc *gone = NULL;
	net_device_t *dev;
	uint64_t f;
	int found = 0;

	spin_lock_irqsave(&packet_lock, &f);
	for (struct packet_mc **pp = &po->mclist; *pp; pp = &(*pp)->next) {
		struct packet_mc *m = *pp;

		if (!pk_mc_eq(m, mr))
			continue;
		found = 1;
		if (--m->count == 0) {
			*pp = m->next;
			gone = m;
		}
		break;
	}
	spin_unlock_irqrestore(&packet_lock, f);
	if (!found)
		return -EADDRNOTAVAIL;
	if (gone) {
		dev = dev_get_by_index(gone->ifindex);
		if (dev) {
			(void)pk_mc_apply(dev, gone, 0);
			dev_put(dev);
		}
		kfree(gone);
	}
	return 0;
}

/* ===========================================================================
 * The socket family
 * ======================================================================== */

static int pk_create(net_socket_t *s, int type, int protocol)
{
	struct packet_sock *po;
	uint16_t proto = pk_htons((uint16_t)protocol); // given in network order
	uint64_t f;

	/* Raw frames: reading every frame of the network and sending any
	 * frame at all are privileged. */
	if (!capable())
		return -EPERM;
	if (type != SOCK_RAW && type != SOCK_DGRAM)
		return -ESOCKTNOSUPPORT;
	po = (struct packet_sock *)kcalloc(1, sizeof(*po));
	if (!po)
		return -ENOMEM;
	po->s = s;
	po->type = type;
	po->num = proto;
	s->protocol = protocol;
	s->proto_priv = po;
	spin_lock_irqsave(&packet_lock, &f);
	list_add_rcu(&po->node, &packet_list);
	// with a protocol it receives at once, on every interface
	if (proto)
		pk_set_running_locked(po, 1);
	spin_unlock_irqrestore(&packet_lock, f);
	return 0;
}

static void pk_release(net_socket_t *s)
{
	struct packet_sock *po = pk_of(s);
	struct bpf_classic_prog *filter;
	struct packet_mc *mc;
	net_device_t *dev;
	uint64_t f;

	if (!po)
		return;
	/* Off the list first: no tap finds it after this... */
	spin_lock_irqsave(&packet_lock, &f);
	list_del_rcu(&po->node);
	pk_set_running_locked(po, 0);
	dev = po->dev;
	po->dev = NULL;
	filter = rcu_dereference_protected(po->filter, 1);
	RCU_INIT_POINTER(po->filter, NULL);
	mc = po->mclist;
	po->mclist = NULL;
	spin_unlock_irqrestore(&packet_lock, f);
	/* ... and a tap that found it before has finished with it (and with
	 * its filter) after a grace period. */
	synchronize_net();
	dev_put(dev);
	if (filter)
		kfree(filter);
	while (mc) {
		struct packet_mc *next = mc->next;
		net_device_t *d = mc->ifindex > 0 ? dev_get_by_index(mc->ifindex) :
						    NULL;

		/* Applied once however often it was added (pk_mc_add counts
		 * the repeats only), so undone once. */
		if (d) {
			(void)pk_mc_apply(d, mc, 0);
			dev_put(d);
		}
		kfree(mc);
		mc = next;
	}
	s->proto_priv = NULL;
	kfree(po);
}

static int pk_bind(net_socket_t *s, const void *addr, socklen_t len)
{
	struct packet_sock *po = pk_of(s);
	const struct sockaddr_ll *sll = (const struct sockaddr_ll *)addr;
	uint16_t proto;

	if (!po)
		return -EBADF;
	if (len < sizeof(struct sockaddr_ll))
		return -EINVAL;
	if (sll->sll_family != AF_PACKET)
		return -EINVAL;
	proto = sll->sll_protocol ? pk_htons(sll->sll_protocol) : po->num;
	return pk_do_bind(po, sll->sll_ifindex, proto);
}

static int pk_connect(net_socket_t *s, const void *addr, socklen_t len)
{
	(void)s;
	(void)addr;
	(void)len;
	return -EOPNOTSUPP;
}

static int pk_getname(net_socket_t *s, void *addr, socklen_t *len, int peer)
{
	struct packet_sock *po = pk_of(s);
	struct sockaddr_ll *sll = (struct sockaddr_ll *)addr;
	net_device_t *dev;

	if (!po)
		return -EBADF;
	if (peer)
		return -EOPNOTSUPP;
	mm_memset(sll, 0, sizeof(*sll));
	sll->sll_family = AF_PACKET;
	sll->sll_ifindex = po->ifindex;
	sll->sll_protocol = pk_htons(po->num);
	dev = po->ifindex > 0 ? dev_get_by_index(po->ifindex) : NULL;
	if (dev) {
		sll->sll_hatype = pk_is_l3_dev(dev) ? ARPHRD_LOOPBACK :
						      dev->type;
		sll->sll_halen = ETH_ALEN;
		mm_memcpy(sll->sll_addr, dev->mac_addr, ETH_ALEN);
		dev_put(dev);
	}
	*len = SOCKADDR_LL_ADDR_OFF + sll->sll_halen;
	return 0;
}

static size_t pk_iov_total(const struct msghdr *msg)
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

static int pk_copy_iov(uint8_t *dst, const struct msghdr *msg, size_t len)
{
	size_t off = 0;

	for (int i = 0; i < msg->msg_iovlen && off < len; i++) {
		size_t l = msg->msg_iov[i].iov_len;

		if (l > len - off)
			l = len - off;
		if (l && copy_from_user(dst + off, msg->msg_iov[i].iov_base, l))
			return -EFAULT;
		off += l;
	}
	return 0;
}

/* A frame for the loopback device: an IPv4 datagram goes through the
 * device (and so to the stack, and to the taps both ways); anything else
 * is shown to the packet sockets as sent and as received. */
static int pk_send_loopback(struct packet_sock *po, net_device_t *dev,
			    const uint8_t *l3, uint32_t l3_len, uint16_t proto,
			    const uint8_t *eth)
{
	if (proto == ETH_P_IP) {
		sk_buff_t *skb = skb_alloc(l3_len ? l3_len : 1);

		if (!skb)
			return -ENOBUFS;
		mm_memcpy(skb_append(skb, l3_len), l3, l3_len);
		skb->dev = dev;
		skb->protocol = ETH_P_IP;
		skb->sk = po;
		skb_reset_network_header(skb);
		return dev_queue_xmit(skb) == NET_XMIT_SUCCESS ? 0 : -ENOBUFS;
	}
	if (__atomic_load_n(&packet_sockets_active, __ATOMIC_RELAXED)) {
		uint32_t l2 = eth ? ETH_HLEN : 0;
		sk_buff_t *skb = skb_alloc(l2 + l3_len ? l2 + l3_len : 1);
		struct pk_frame fr = {
			.dev = dev,
			.has_eth = eth != NULL,
			.l3_off = l2,
			.l3_len = l3_len,
			.proto = proto,
			.pkttype = PACKET_OUTGOING,
			.origin = po,
			.tstamp = hrtimer_now_ns(),
		};

		if (!skb)
			return -ENOBUFS;
		if (l2)
			mm_memcpy(skb_append(skb, l2), eth, l2);
		mm_memcpy(skb_append(skb, l3_len), l3, l3_len);
		fr.skb = skb;
		pk_deliver(&fr);
		fr.pkttype = PACKET_HOST;
		fr.origin = NULL;
		pk_deliver(&fr);
		skb_put(skb);
	}
	return 0;
}

static int pk_sendmsg(net_socket_t *s, const struct msghdr *msg, int flags)
{
	struct packet_sock *po = pk_of(s);
	struct sockaddr_ll sll;
	uint8_t daddr[ETH_ALEN];
	int have_daddr = 0, ifindex;
	uint16_t proto;
	net_device_t *dev;
	size_t len = pk_iov_total(msg);
	sk_buff_t *skb;
	int err;

	if (!po)
		return -EBADF;
	if (flags & MSG_OOB)
		return -EOPNOTSUPP;
	if (__atomic_load_n(&s->tx_shutdown, __ATOMIC_ACQUIRE))
		return -EPIPE;
	if (msg->msg_name && msg->msg_namelen) {
		socklen_t n = msg->msg_namelen;

		if (n < SOCKADDR_LL_ADDR_OFF)
			return -EINVAL;
		mm_memset(&sll, 0, sizeof(sll));
		if (copy_from_user(&sll, msg->msg_name,
				   n < sizeof(sll) ? n : sizeof(sll)))
			return -EFAULT;
		if (sll.sll_family != AF_PACKET)
			return -EINVAL;
		if (n < (socklen_t)(SOCKADDR_LL_ADDR_OFF + sll.sll_halen) ||
		    sll.sll_halen > 8)
			return -EINVAL;
		proto = pk_htons(sll.sll_protocol);
		ifindex = sll.sll_ifindex;
		if (po->type == SOCK_DGRAM) {
			if (n < SOCKADDR_LL_ADDR_OFF + ETH_ALEN)
				return -EINVAL;
			mm_memcpy(daddr, sll.sll_addr, ETH_ALEN);
			have_daddr = 1;
		}
	} else {
		proto = po->num;
		ifindex = po->ifindex;
	}
	if (ifindex <= 0)
		return -ENXIO;
	dev = dev_get_by_index(ifindex);
	if (!dev)
		return -ENXIO;
	err = -ENETDOWN;
	if (!netif_running(dev))
		goto out;

	if (pk_is_l3_dev(dev)) {
		/* The loopback device carries no link header here. */
		uint8_t *buf;

		err = -EMSGSIZE;
		if (len > (size_t)dev->mtu + (po->type == SOCK_RAW ? ETH_HLEN : 0))
			goto out;
		err = -EINVAL;
		if (po->type == SOCK_RAW && len < ETH_HLEN)
			goto out;
		err = -ENOBUFS;
		buf = (uint8_t *)kalloc(len ? len : 1);
		if (!buf)
			goto out;
		err = pk_copy_iov(buf, msg, len);
		if (!err) {
			if (po->type == SOCK_RAW)
				err = pk_send_loopback(
					po, dev, buf + ETH_HLEN,
					(uint32_t)(len - ETH_HLEN),
					(uint16_t)((buf[12] << 8) | buf[13]), buf);
			else
				err = pk_send_loopback(po, dev, buf,
						       (uint32_t)len, proto,
						       NULL);
		}
		kfree(buf);
		if (!err)
			err = (int)len;
		goto out;
	}

	if (po->type == SOCK_RAW) {
		err = -EINVAL;
		if (len < ETH_HLEN)
			goto out;
		err = -EMSGSIZE;
		if (len > (size_t)dev->mtu + ETH_HLEN) {
			/* A VLAN tag may take four bytes more; check after
			 * the copy. */
			if (len > (size_t)dev->mtu + ETH_HLEN + 4)
				goto out;
		}
	} else {
		err = -EMSGSIZE;
		if (len > dev->mtu)
			goto out;
	}
	err = -ENOBUFS;
	skb = skb_alloc((uint32_t)len + ETH_HLEN);
	if (!skb)
		goto out;
	if (po->type == SOCK_RAW) {
		uint8_t *p = skb_append(skb, (uint32_t)len);

		err = pk_copy_iov(p, msg, len);
		if (err) {
			skb_put(skb);
			goto out;
		}
		if (len > (size_t)dev->mtu + ETH_HLEN &&
		    !(p[12] == 0x81 && p[13] == 0x00)) {
			skb_put(skb);
			err = -EMSGSIZE;
			goto out;
		}
		skb_reset_mac_header(skb);
		skb->protocol = (uint16_t)((p[12] << 8) | p[13]);
	} else {
		uint8_t *p = skb_append(skb, (uint32_t)len);
		eth_header_t *eh;

		err = pk_copy_iov(p, msg, len);
		if (err) {
			skb_put(skb);
			goto out;
		}
		skb_reset_network_header(skb);
		eh = (eth_header_t *)skb_push(skb, ETH_HLEN);
		if (have_daddr)
			mm_memcpy(eh->dst, daddr, ETH_ALEN);
		else
			mm_memset(eh->dst, 0, ETH_ALEN);
		mm_memcpy(eh->src, dev->mac_addr, ETH_ALEN);
		eh->ethertype = pk_htons(proto);
		skb_reset_mac_header(skb);
		skb->protocol = proto;
	}
	skb->dev = dev;
	skb->sk = po; // the taps leave the sender out
	skb->tstamp_ns = 0;
	/* Consumed either way; a frame the device could not take is lost
	 * as ENOBUFS. */
	err = dev_queue_xmit(skb) == NET_XMIT_SUCCESS ? (int)len : -ENOBUFS;
out:
	dev_put(dev);
	return err;
}

static int pk_recvmsg(net_socket_t *s, struct msghdr *msg, int flags)
{
	struct packet_sock *po = pk_of(s);
	uint64_t deadline;
	size_t total, copied, off = 0;
	sk_buff_t *skb;
	int peek = (flags & MSG_PEEK) != 0;
	int ret;

	if (!po)
		return -EBADF;
	// MSG_CMSG_CLOEXEC (0x40000000) means nothing here and is accepted
	if (flags & ~(MSG_PEEK | MSG_DONTWAIT | MSG_TRUNC | MSG_ERRQUEUE |
		      0x40000000))
		return -EINVAL;
	msg->msg_flags = 0;
	if (flags & MSG_ERRQUEUE) {
		msg->msg_controllen = 0;
		return -EAGAIN; // no transmit timestamps are kept
	}
	total = pk_iov_total(msg);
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
		socklen_t n = msg->msg_namelen < sizeof(struct sockaddr_ll) ?
				      msg->msg_namelen :
				      sizeof(struct sockaddr_ll);

		if (n && copy_to_user(msg->msg_name, &PACKET_CB(skb)->sa, n)) {
			skb_put(skb);
			return -EFAULT;
		}
		msg->msg_namelen = sizeof(struct sockaddr_ll);
	} else {
		msg->msg_namelen = 0;
	}

	{
		uint8_t cbuf[96];
		size_t used = 0;
		size_t cap = msg->msg_control ? msg->msg_controllen : 0;
		int trunc = 0;

		if (cap > sizeof(cbuf))
			cap = sizeof(cbuf);
		mm_memset(cbuf, 0, sizeof(cbuf));
		if (s->rcv_tstamp) {
			uint64_t mono = skb->tstamp_ns ? skb->tstamp_ns :
							 hrtimer_now_ns();
			uint64_t rt = mono + timer_realtime_offset_ns(mono);
			int64_t ts[2];

			ts[0] = (int64_t)(rt / 1000000000ULL);
			ts[1] = s->rcv_tstamp == 2 ?
					(int64_t)(rt % 1000000000ULL) :
					(int64_t)(rt % 1000000000ULL / 1000ULL);
			if (used + CMSG_SPACE(sizeof(ts)) <= cap) {
				struct cmsghdr *c = (struct cmsghdr *)(cbuf + used);

				c->cmsg_len = CMSG_LEN(sizeof(ts));
				c->cmsg_level = SOL_SOCKET;
				c->cmsg_type = s->rcv_tstamp == 2 ?
						       SCM_TIMESTAMPNS :
						       SCM_TIMESTAMP;
				mm_memcpy(CMSG_DATA(c), ts, sizeof(ts));
				used += CMSG_SPACE(sizeof(ts));
			} else {
				trunc = 1;
			}
		}
		if (po->auxdata) {
			struct tpacket_auxdata aux;

			mm_memset(&aux, 0, sizeof(aux));
			aux.tp_status = TP_STATUS_USER;
			aux.tp_len = PACKET_CB(skb)->origlen;
			aux.tp_snaplen = skb->len;
			aux.tp_mac = 0;
			aux.tp_net = PACKET_CB(skb)->net_off;
			if (used + CMSG_SPACE(sizeof(aux)) <= cap) {
				struct cmsghdr *c = (struct cmsghdr *)(cbuf + used);

				c->cmsg_len = CMSG_LEN(sizeof(aux));
				c->cmsg_level = SOL_PACKET;
				c->cmsg_type = PACKET_AUXDATA;
				mm_memcpy(CMSG_DATA(c), &aux, sizeof(aux));
				used += CMSG_SPACE(sizeof(aux));
			} else {
				trunc = 1;
			}
		}
		if (used && copy_to_user(msg->msg_control, cbuf, used)) {
			skb_put(skb);
			return -EFAULT;
		}
		if (msg->msg_control)
			msg->msg_controllen = used;
		if (trunc)
			msg->msg_flags |= MSG_CTRUNC;
	}
	ret = (flags & MSG_TRUNC) ? (int)skb->len : (int)copied;
	skb_put(skb);
	return ret;
}

static int pk_opt_int(const void *optval, socklen_t optlen, int *val)
{
	if (!optval || optlen < sizeof(int))
		return -EINVAL;
	mm_memcpy(val, optval, sizeof(int));
	return 0;
}

static int pk_attach_filter(struct packet_sock *po, const void *optval,
			    socklen_t optlen)
{
	struct sock_fprog fprog;
	struct bpf_classic_prog *prog, *old;
	uint64_t f;
	size_t bytes;
	int rc;

	if (!optval || optlen < sizeof(fprog))
		return -EINVAL;
	mm_memcpy(&fprog, optval, sizeof(fprog));
	if (fprog.len == 0 || fprog.len > BPF_MAXINSNS || !fprog.filter)
		return -EINVAL;
	bytes = (size_t)fprog.len * sizeof(struct sock_filter);
	prog = (struct bpf_classic_prog *)kalloc(sizeof(*prog) + bytes);
	if (!prog)
		return -ENOMEM;
	prog->len = fprog.len;
	if (copy_from_user(prog->insns, (const void *)fprog.filter, bytes)) {
		kfree(prog);
		return -EFAULT;
	}
	rc = bpf_classic_check(prog->insns, prog->len);
	if (rc) {
		kfree(prog);
		return rc;
	}
	spin_lock_irqsave(&packet_lock, &f);
	if (po->filter_locked) {
		spin_unlock_irqrestore(&packet_lock, f);
		kfree(prog);
		return -EPERM;
	}
	old = rcu_dereference_protected(po->filter, 1);
	rcu_assign_pointer(po->filter, prog);
	spin_unlock_irqrestore(&packet_lock, f);
	kfree_rcu(old, rcu); // a tap may still be running it
	return 0;
}

static int pk_setsockopt(net_socket_t *s, int level, int optname,
			 const void *optval, socklen_t optlen)
{
	struct packet_sock *po = pk_of(s);
	int val = 0, rc;
	uint64_t f;

	if (!po)
		return -EBADF;
	if (level == SOL_SOCKET) {
		switch (optname) {
		case SO_ATTACH_FILTER:
			return pk_attach_filter(po, optval, optlen);
		case SO_DETACH_FILTER: {
			struct bpf_classic_prog *old;

			spin_lock_irqsave(&packet_lock, &f);
			if (po->filter_locked) {
				spin_unlock_irqrestore(&packet_lock, f);
				return -EPERM;
			}
			old = rcu_dereference_protected(po->filter, 1);
			RCU_INIT_POINTER(po->filter, NULL);
			spin_unlock_irqrestore(&packet_lock, f);
			if (!old)
				return -ENOENT;
			kfree_rcu(old, rcu); // a tap may still be running it
			return 0;
		}
		case SO_LOCK_FILTER:
			rc = pk_opt_int(optval, optlen, &val);
			if (rc)
				return rc;
			spin_lock_irqsave(&packet_lock, &f);
			if (po->filter_locked && !val)
				rc = -EPERM;
			else
				po->filter_locked = val ? 1 : 0;
			spin_unlock_irqrestore(&packet_lock, f);
			return rc;
		case SO_RCVBUFFORCE:
		case SO_SNDBUFFORCE:
			rc = pk_opt_int(optval, optlen, &val);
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
	if (level != SOL_PACKET)
		return -ENOPROTOOPT;
	switch (optname) {
	case PACKET_ADD_MEMBERSHIP:
	case PACKET_DROP_MEMBERSHIP: {
		struct packet_mreq mr;

		if (!optval || optlen < sizeof(mr))
			return -EINVAL;
		mm_memcpy(&mr, optval, sizeof(mr));
		if (mr.mr_alen > sizeof(mr.mr_address))
			return -EINVAL;
		return optname == PACKET_ADD_MEMBERSHIP ? pk_mc_add(po, &mr) :
							  pk_mc_drop(po, &mr);
	}
	case PACKET_AUXDATA:
	case PACKET_ORIGDEV:
	case PACKET_IGNORE_OUTGOING:
	case PACKET_COPY_THRESH:
	case PACKET_RESERVE:
	case PACKET_LOSS:
	case PACKET_TIMESTAMP:
	case PACKET_QDISC_BYPASS:
	case PACKET_VERSION:
		rc = pk_opt_int(optval, optlen, &val);
		if (rc)
			return rc;
		switch (optname) {
		case PACKET_AUXDATA:
			po->auxdata = val ? 1 : 0;
			break;
		case PACKET_ORIGDEV:
			po->origdev = val ? 1 : 0;
			break;
		case PACKET_IGNORE_OUTGOING:
			if (val < 0 || val > 1)
				return -EINVAL;
			po->ignore_outgoing = (uint8_t)val;
			break;
		case PACKET_COPY_THRESH:
			po->copy_thresh = val;
			break;
		case PACKET_RESERVE:
			if (val < 0 || val > 0x7FFF)
				return -EINVAL;
			po->reserve = val;
			break;
		case PACKET_LOSS:
			po->loss = !!val;
			break;
		case PACKET_TIMESTAMP:
			po->tstamp_type = val;
			break;
		case PACKET_QDISC_BYPASS:
			po->qdisc_bypass = !!val;
			break;
		case PACKET_VERSION:
			if (val < TPACKET_V1 || val > TPACKET_V3)
				return -EINVAL;
			po->version = val;
			break;
		}
		return 0;
	case PACKET_RX_RING:
	case PACKET_TX_RING:
	case PACKET_FANOUT:
	case PACKET_FANOUT_DATA:
	case PACKET_VNET_HDR:
	case PACKET_VNET_HDR_SZ:
	case PACKET_TX_HAS_OFF:
	case PACKET_TX_TIMESTAMP:
		return -ENOPROTOOPT; // mapped rings and fanout: not here
	default:
		return -ENOPROTOOPT;
	}
}

static int pk_getsockopt(net_socket_t *s, int level, int optname, void *optval,
			 socklen_t *optlen)
{
	struct packet_sock *po = pk_of(s);
	int val;
	uint64_t f;

	if (!po)
		return -EBADF;
	if (!optval || !optlen)
		return -EINVAL;
	if (level == SOL_SOCKET) {
		switch (optname) {
		case SO_LOCK_FILTER:
			val = po->filter_locked;
			goto put_int;
		case SO_ATTACH_FILTER: { // SO_GET_FILTER
			/* *optlen counts instructions: 0 asks how many. */
			uint32_t want = *optlen, n;

			spin_lock_irqsave(&packet_lock, &f);
			n = po->filter ? po->filter->len : 0;
			if (want && n) {
				if (want < n || n * sizeof(struct sock_filter) > 256) {
					spin_unlock_irqrestore(&packet_lock, f);
					return -EINVAL;
				}
				mm_memcpy(optval, po->filter->insns,
					  n * sizeof(struct sock_filter));
			}
			spin_unlock_irqrestore(&packet_lock, f);
			*optlen = n;
			return 0;
		}
		default:
			return SOCK_OPT_GENERIC;
		}
	}
	if (level != SOL_PACKET)
		return -ENOPROTOOPT;
	switch (optname) {
	case PACKET_STATISTICS: {
		struct tpacket_stats st;
		socklen_t n = *optlen < sizeof(st) ? *optlen : sizeof(st);

		/* read and reset (the taps count without a lock) */
		st.tp_drops = __atomic_exchange_n(&po->st_drops, 0,
						  __ATOMIC_ACQ_REL);
		st.tp_packets = __atomic_exchange_n(&po->st_packets, 0,
						    __ATOMIC_ACQ_REL);
		mm_memcpy(optval, &st, n);
		*optlen = n;
		return 0;
	}
	case PACKET_AUXDATA:
		val = po->auxdata;
		break;
	case PACKET_ORIGDEV:
		val = po->origdev;
		break;
	case PACKET_IGNORE_OUTGOING:
		val = po->ignore_outgoing;
		break;
	case PACKET_VERSION:
		val = po->version;
		break;
	case PACKET_RESERVE:
		val = po->reserve;
		break;
	case PACKET_LOSS:
		val = po->loss;
		break;
	case PACKET_TIMESTAMP:
		val = po->tstamp_type;
		break;
	case PACKET_QDISC_BYPASS:
		val = po->qdisc_bypass;
		break;
	case PACKET_COPY_THRESH:
		val = po->copy_thresh;
		break;
	case PACKET_FANOUT:
		val = 0;
		break;
	case PACKET_HDRLEN:
		/* The frame header length of a ring version (given in). */
		if (*optlen < sizeof(int))
			return -EINVAL;
		mm_memcpy(&val, optval, sizeof(int));
		switch (val) {
		case TPACKET_V1:
			val = 32 + (int)sizeof(struct sockaddr_ll);
			break;
		case TPACKET_V2:
			val = 32 + (int)sizeof(struct sockaddr_ll);
			break;
		case TPACKET_V3:
			val = 48 + (int)sizeof(struct sockaddr_ll);
			break;
		default:
			return -EINVAL;
		}
		break;
	default:
		return -ENOPROTOOPT;
	}
put_int:
	if (*optlen < sizeof(int))
		return -EINVAL;
	mm_memcpy(optval, &val, sizeof(int));
	*optlen = sizeof(int);
	return 0;
}

const struct net_proto_ops packet_proto_ops = {
	.family = AF_PACKET,
	.create = pk_create,
	.release = pk_release,
	.bind = pk_bind,
	.connect = pk_connect,
	.getname = pk_getname,
	.sendmsg = pk_sendmsg,
	.recvmsg = pk_recvmsg,
	.setsockopt = pk_setsockopt,
	.getsockopt = pk_getsockopt,
	.ioctl = NULL,
};

void packet_init(void)
{
	register_netdevice_notifier(&packet_notifier);
}

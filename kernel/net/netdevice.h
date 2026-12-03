// LikeOS — network device core: transmit queue, NAPI, link state, watchdog
//
// struct net_device itself is in kernel/net/net.h (drivers embed it); this
// header defines the core's parts of it and the core API.
//
// Transmit contract
// -----------------
// dev_queue_xmit(skb) takes a complete layer-2 frame (skb->dev set) and
// always consumes the skb.  What the device cannot take is fixed first
// (validate_xmit_skb): a non-linear skb is made linear unless the device
// declares NETIF_F_SG (page fragments) and NETIF_F_FRAGLIST (a frag_list)
// for what it has, and a CHECKSUM_PARTIAL checksum is finished in
// software unless the device offloads it.  Legacy byte drivers
// (dev->send) always get linear frames.  The frame goes onto the device's transmit
// queue (bounded by dev->tx_queue_len; beyond it the frame is dropped and
// counted in tx_dropped) and the queue is run -- frames handed to the
// driver in order, by one CPU at a time:
//   * right away in the caller's context when interrupts are enabled.
//     Every lock of the network stack is taken with interrupts disabled,
//     so such a caller holds none of them and the driver is never entered
//     under a protocol lock;
//   * otherwise (a protocol lock is held, or hard-IRQ context) the device
//     is put on this CPU's transmit list and the NET_TX softirq raised.
//     A protocol that drops its last interrupts-off lock calls
//     net_tx_flush_local() to send at once what it queued meanwhile; the
//     TCP and socket lock-release helpers do.
// A driver that cannot take a frame (its ring is full) answers
// NETDEV_TX_BUSY (an skb driver, dev->xmit) or -1 (a legacy driver,
// dev->send): the frame goes back to the head of the queue and the queue
// is retried at the next transmit, from the NET_TX softirq and at the next
// tick.  A device that has refused every frame for NETDEV_TX_STUCK_MS is
// treated as unable to send: its queue is dropped and it gets one attempt
// per frame from then on, until it accepts one again.  Devices flagged
// IFF_NO_QUEUE (loopback) are called directly, in any context.
//
// Receive (NAPI)
// --------------
// A driver calls napi_schedule() from its interrupt; the NET_RX softirq --
// always on CPU NET_RX_CPU, so every received frame is processed in order
// by one CPU -- calls the napi's poll(budget) which delivers up to `budget'
// frames with napi_gro_receive()/netif_receive_skb() and calls
// napi_complete_done() when it did less than its budget.  net_rx_action()
// polls with a weight of NAPI_POLL_WEIGHT per napi, a total budget of
// netdev_budget frames and netdev_budget_usecs per run, and raises itself
// again when work is left.  Drivers that are not converted yet call
// net_rx_packet() from their interrupt; the frame goes to the backlog,
// which is itself a napi (bounded by netdev_max_backlog).
//
// Lock order (all taken with interrupts disabled, all leaves except where
// noted): dev registry lock; txq.q.lock; the per-CPU transmit list (IRQs
// off only); napi poll-list lock; backlog queue lock; mc list lock (taken
// under igmp_lock by __dev_mc_add/__dev_mc_del).  None is held across a
// driver call or a protocol call.
//
// Copyright (C) 2026 The LikeOS Project

#ifndef LIKEOS_NETDEVICE_H
#define LIKEOS_NETDEVICE_H

#include <kernel/uapi/types.h>
#include <kernel/net/skb.h>
#include <kernel/net/net_timer.h>

struct net_device;
typedef struct net_device net_device_t;

// ---- device flags: dev->flags holds the ifreq IFF_* values (net.h);
// IFF_UP is administrative, IFF_RUNNING is the carrier ----

// ---- private flags (dev->priv_flags) ----
#define IFF_NO_QUEUE 0x1 // no transmit queue: xmit called directly
#define IFF_LIVE_ADDR_CHANGE 0x2

// ---- features (dev->features) ----
#define NETIF_F_SG (1ULL << 0)
#define NETIF_F_IP_CSUM (1ULL << 1) // TX checksum offload (IPv4 TCP/UDP)
#define NETIF_F_RXCSUM (1ULL << 2) // RX checksum offload
#define NETIF_F_TSO (1ULL << 3)
#define NETIF_F_GRO (1ULL << 4) // merge received TCP segments
#define NETIF_F_LLTX (1ULL << 5) // driver does its own TX locking
#define NETIF_F_HW_VLAN (1ULL << 6)
#define NETIF_F_LOOPBACK (1ULL << 7)
#define NETIF_F_FRAGLIST (1ULL << 8) // takes skbs with a frag_list
#define NETIF_F_HW_CSUM (1ULL << 9) // TX checksum offload (any protocol)
/* NETIF_F_SG: the device takes skbs with page fragments.  The core
 * transmit path (dev_queue_xmit: validate_xmit_skb) makes an skb linear
 * for a device without NETIF_F_SG / NETIF_F_FRAGLIST, and finishes a
 * CHECKSUM_PARTIAL checksum in software for one without
 * NETIF_F_IP_CSUM / NETIF_F_HW_CSUM. */

// ---- link-layer headroom ----
/* The most any device needs in front of the network header (Ethernet,
 * or a wireless interface's 802.11 header, LLC/SNAP, IV and driver
 * descriptor): the headroom a protocol reserves for a frame before it
 * knows the device (TCP: TCP_MAX_HEADER). */
#define LL_MAX_HEADER 96
#define HH_DATA_MOD 16
/* What the device's link layer needs in front of the network header,
 * rounded up: the headroom IP leaves (makes) below its header. */
#define LL_RESERVED_SPACE(dev)                                        \
	(((ETH_HLEN + (uint32_t)(dev)->needed_headroom) &              \
	  ~(uint32_t)(HH_DATA_MOD - 1)) + HH_DATA_MOD)

// ---- transmit return codes ----
#define NETDEV_TX_OK 0x00
#define NETDEV_TX_BUSY 0x10
#define NET_XMIT_SUCCESS 0
#define NET_XMIT_DROP (-1)

#define NETDEV_TX_QUEUE_LEN 1000 // default dev->tx_queue_len
#define NETDEV_WATCHDOG_MS 5000 // default dev->watchdog_timeo
#define NETDEV_TX_WEIGHT 64 // frames per queue run
#define NETDEV_TX_STUCK_MS 100

// ---- receive budgets ----
#define NAPI_POLL_WEIGHT 64
#define NETDEV_BUDGET 300
#define NETDEV_BUDGET_USECS 2000
#define NETDEV_MAX_BACKLOG 1000
#define NET_RX_CPU 0 // the CPU every frame is processed on

#define NET_RX_SUCCESS 0
#define NET_RX_DROP 1

// ---- notifier events ----
#define NETDEV_UP 0x0001 // administratively up (registration, SIOCSIFFLAGS)
#define NETDEV_DOWN 0x0002 // administratively down (SIOCSIFFLAGS)
#define NETDEV_CHANGE 0x0004 // carrier (IFF_RUNNING) changed
#define NETDEV_REGISTER 0x0005
#define NETDEV_CHANGEMTU 0x0007 // dev->mtu changed (SIOCSIFMTU)
#define NETDEV_CHANGEADDR 0x0008 // the interface's address or netmask
	// changed (SIOCSIFADDR/SIOCSIFNETMASK, a DHCP lease bound, lost or
	// released): what was learned on the old network is stale
#define NETDEV_UNREGISTER 0x0006 // leaving the registry: drop every
	// hold on it (routes, neighbours, sockets, memberships)
#define NETDEV_GOING_DOWN 0x000A // about to go down (still up)
#define NETDEV_CHANGENAME 0x000B // renamed
#define NETDEV_CHANGEHWADDR 0x0020 // the link-layer address changed
#define NETDEV_CHANGEINFO 0x0021 // a reported property changed (link
	// mode, queue length): nothing to flush, user space is told

struct netdev_notifier {
	struct netdev_notifier *next;
	void (*fn)(struct netdev_notifier *nb, unsigned long event,
		   net_device_t *dev);
};

// Register a notifier (boot time).  Called from process or softirq
// context, interrupts enabled, no lock held.
void register_netdevice_notifier(struct netdev_notifier *nb);
// Raise `event' for `dev' (every notifier, in the caller's context).
// Process or softirq context, no lock held: whoever changes what the event
// is about calls this after the change.
void call_netdevice_notifiers(unsigned long event, net_device_t *dev);

// ---- IPv4 address notifiers ----
// An interface's IPv4 address appearing (NETDEV_UP) or going away
// (NETDEV_DOWN): a changed address or netmask is the old one going and the
// new one coming, an unregistering device loses its address.  Addresses
// are not removed when a device goes down.  The listeners run in process
// context with the rtnl lock held (they may sleep and take locks that
// nest inside the rtnl lock), one event at a time.  The loopback
// device's fixed address is not reported.
struct inet_addr_event {
	net_device_t *dev;
	uint32_t address; // host byte order
	uint32_t mask; // host byte order
};

struct inetaddr_notifier {
	struct inetaddr_notifier *next;
	void (*fn)(struct inetaddr_notifier *nb, unsigned long event,
		   const struct inet_addr_event *ifa);
};

// Process context, rtnl not held (both take it).  After unregistration
// returns, `nb' is not called any more.
void inetaddr_notifier_register(struct inetaddr_notifier *nb);
void inetaddr_notifier_unregister(struct inetaddr_notifier *nb);
// Report what changed since the last report: every registered device's
// address against the one last reported (rtnl held, process context).
// Whoever changes dev->ip_addr/netmask calls it after the change (and
// after NETDEV_CHANGEADDR); from softirq context, a work item does.
void inetaddr_sync(void);
// The IPv4 addresses reported for `dev' (rtnl held): up to `max' of them
// into `addrs' (host byte order); returns how many there are, which may
// be more than `max'.
int inet_dev_addr_list(net_device_t *dev, uint32_t *addrs, int max);

// The device's transmit queue (dev->txq).
#define TXQ_XOFF 0x1u // stopped by the driver
#define TXQ_RUNNING 0x2u // a CPU is handing frames to the driver
#define TXQ_SCHED 0x4u // on a CPU's transmit list
#define TXQ_STUCK 0x8u // refused everything for NETDEV_TX_STUCK_MS

struct netdev_queue {
	skb_queue_t q;
	volatile uint32_t state; // TXQ_*
	uint32_t _pad;
	uint64_t trans_start; // tick of the last frame the driver took
	uint64_t busy_since; // tick the driver began refusing, 0 = no
	net_device_t *sched_next; // per-CPU transmit list linkage
	uint64_t requeues; // frames refused and put back
	uint64_t timeouts; // watchdog: transmit stalled
	uint32_t busy_retries; // immediate retries in this busy episode
	uint32_t _pad2;
	net_timer_t retry; // retry a refusing driver at the next tick
};

// Multicast hardware addresses the driver should receive (dev->mc).
#define NETDEV_MC_MAX 32
struct netdev_hw_addr {
	uint8_t addr[6];
	uint16_t users;
};

struct netdev_mc_list {
	spinlock_t lock;
	uint32_t count;
	uint32_t overflow; // more addresses wanted than fit: receive all
	struct netdev_hw_addr a[NETDEV_MC_MAX];
};

// 64-bit statistics (dev_get_stats64).
struct net_device_stats64 {
	uint64_t rx_packets, tx_packets;
	uint64_t rx_bytes, tx_bytes;
	uint64_t rx_errors, tx_errors;
	uint64_t rx_dropped, tx_dropped;
	uint64_t multicast, collisions;
	uint64_t rx_length_errors, rx_over_errors, rx_crc_errors;
	uint64_t rx_frame_errors, rx_fifo_errors, rx_missed_errors;
	uint64_t tx_aborted_errors, tx_carrier_errors, tx_fifo_errors;
	uint64_t tx_timeouts, tx_requeues;
	uint64_t rx_backlog_drops;
};

// ---- NAPI ----
#define NAPI_STATE_SCHED 0x1u // scheduled or being polled
#define NAPI_STATE_MISSED 0x2u // scheduled again while polled
#define NAPI_STATE_DISABLE 0x4u // being disabled
#define NAPI_GRO_MAX_HELD 8 // flows held for merging per napi

struct napi_struct {
	struct napi_struct *poll_next; // the poll list
	struct napi_struct *dev_next; // the device's napi_list
	net_device_t *dev;
	int (*poll)(struct napi_struct *n, int budget);
	int weight;
	volatile uint32_t state; // NAPI_STATE_*
	uint32_t gro_count;
	sk_buff_t *gro_held[NAPI_GRO_MAX_HELD]; // oldest first
	uint64_t polls; // poll calls
	uint64_t frames; // frames the polls reported
};

void netif_napi_add(net_device_t *dev, struct napi_struct *n,
		    int (*poll)(struct napi_struct *, int), int weight);
// Take `n' off its device (after napi_disable()).  Process context.
void netif_napi_del(struct napi_struct *n);
// Drop the backlog frames received on `dev' (unregistration).
void napi_flush_backlog_dev(net_device_t *dev);
void napi_enable(struct napi_struct *n);
// Wait until a running poll is done and keep it from being scheduled.
// Process context, interrupts enabled.
void napi_disable(struct napi_struct *n);
// From the interrupt handler (any context): poll `n' soon on NET_RX_CPU.
// Returns 1 if this call scheduled it.
int napi_schedule(struct napi_struct *n);
// napi_schedule() in two steps, for a driver that masks its interrupt
// between them: claim `n' (1), or 0 when it is disabled or scheduled
// already (then its running poll goes round once more); then queue the
// claimed `n' with __napi_schedule().  Any context.
int napi_schedule_prep(struct napi_struct *n);
void __napi_schedule(struct napi_struct *n);
// From poll(), when it did less than its budget.  Returns 1 when the napi
// is now idle (the driver re-enables its interrupt), 0 when it was
// scheduled again meanwhile (the interrupt stays off; poll runs again).
int napi_complete_done(struct napi_struct *n, int work_done);
// Deliver a received frame from poll(): merged with held segments of its
// TCP flow when GRO is on for the device (NETIF_F_GRO and the global
// switch), otherwise right away.
void napi_gro_receive(struct napi_struct *n, sk_buff_t *skb);
void napi_gro_flush(struct napi_struct *n);
// Deliver one frame to the protocols now (softirq on NET_RX_CPU).  Consumes
// the skb.
int netif_receive_skb(sk_buff_t *skb);
// Queue a frame for the protocols from any context (the backlog napi).
// Consumes the skb.  NET_RX_DROP when the backlog is full.
int netif_rx(sk_buff_t *skb);

/* GRO needs this switch (on by default) and NETIF_F_GRO on the device,
 * which netif_napi_add() sets for every device with a NAPI context (its
 * poll hands frames to napi_gro_receive).  TCP takes a merged segment as
 * the segments it holds (cb->segs: the peer's MSS estimate, segment
 * counts, one ACK for all of them).  A merge is delivered in a buffer
 * sized for its data (skb_copy_fit), so the receive queue is charged
 * about what it carries. */
extern int net_gro_enabled;

struct napi_stats {
	uint64_t rx_action_runs;
	uint64_t time_squeeze; // a run ended by budget/time with work left
	uint64_t backlog_drops;
	uint64_t backlog_frames;
	uint64_t gro_merged; // segments merged into held ones
	uint64_t gro_flushed; // merged segments delivered
	uint64_t gro_held_max;
	uint32_t backlog_len;
	uint32_t _pad;
};
void napi_get_stats(struct napi_stats *out);
uint32_t net_backlog_len(void);
void napi_init_subsys(void); // net_init()

// ---- transmit ----
int dev_queue_xmit(sk_buff_t *skb);
void net_tx_flush_local(void); // run this CPU's deferred transmits now
void netif_schedule(net_device_t *dev);
void netif_stop_queue(net_device_t *dev);
void netif_wake_queue(net_device_t *dev); // any context
int netif_queue_stopped(const net_device_t *dev);
void dev_core_init_subsys(void); // net_init()

// ---- link state ----
void netif_carrier_on(net_device_t *dev); // any context
void netif_carrier_off(net_device_t *dev); // any context
int netif_carrier_ok(const net_device_t *dev);
// Administrative state (SIOCSIFFLAGS): IFF_UP in `flags' brings the device
// up (NETDEV_UP), its absence takes it down -- the transmit queue dropped,
// nothing sent or received, NETDEV_DOWN.  Other flags are not changed.
// Process context, no lock held.  0, or -1 for a device without the core.
int dev_change_flags(net_device_t *dev, uint32_t flags);
// Run pending link-change notifications (housekeeping softirq).
void linkwatch_run(void);

// ---- registration and the housekeeping hooks ----
// Prepare the core part of a device that is not in the registry (the
// loopback device).
void dev_init_core(net_device_t *dev);
// Watchdog: transmit timeouts and the driver's link supervision for every
// registered device (housekeeping softirq, ~10 Hz).
void dev_watchdog_run(void);

// ---- multicast list ----
int dev_mc_add(net_device_t *dev, const uint8_t addr[6]);
int dev_mc_del(net_device_t *dev, const uint8_t addr[6]);
/* The list change alone, for a caller that keeps it in step with state of
 * its own under its own lock (IGMP: the membership and the address change
 * together under igmp_lock; mc.lock nests inside).  Returns 1 when the
 * device's filter must be reprogrammed -- dev_set_rx_mode() once that lock
 * is dropped -- 0 when it need not, -1 on error (add: no device core;
 * del: address not on the list).  The drivers' set_rx_mode only flags the
 * change for their watchdog, which programs the list as it then is, so
 * late or repeated calls are harmless. */
int __dev_mc_add(net_device_t *dev, const uint8_t addr[6]);
int __dev_mc_del(net_device_t *dev, const uint8_t addr[6]);
void dev_set_rx_mode(net_device_t *dev);
// Copy the list for the driver's set_rx_mode (returns the count; *all set
// when the list overflowed and every multicast frame should be received).
int dev_mc_snapshot(net_device_t *dev, uint8_t (*out)[6], int max, int *all);

// ---- statistics ----
void dev_get_stats64(net_device_t *dev, struct net_device_stats64 *s);

/* ===========================================================================
 * Registration, lifetime, names, operational state
 * ===========================================================================
 *
 * The registry holds up to NET_MAX_DEVICES devices in fixed slots (plus the
 * loopback device, outside it, ifindex 1).  Interface indexes are handed
 * out in increasing order and never reused while the system runs.
 *
 * Two ways in:
 *   * net_register(dev): the legacy drivers.  The device is up from
 *     registration with carrier, keeps the name the driver set unless
 *     another device has it already (then the next free "<prefix>N").
 *   * alloc_netdev() + register_netdev(): the device and the driver's
 *     private area in one allocation (netdev_priv()), the name from a
 *     template ("wlan%d": the lowest free number), administratively DOWN
 *     until someone brings it up (dev->open is called then).
 *
 * The rtnl lock (a mutex) serialises every configuration change:
 * register/unregister, up/down, renames, MTU, link-layer address,
 * operational state and link mode set by user space, and every rtnetlink
 * request.  It is taken in process context only, never under a spinlock.
 * Lock order: rtnl -> (the wireless core's locks) -> the registry lock.
 *
 * Lifetime: dev->refcnt counts holds -- one for the registration,
 * one per dev_hold().  Lookups by index or name return a held device
 * (dev_put() when done); code that keeps a device pointer beyond the call
 * (a bound packet socket) holds it and lets go on NETDEV_UNREGISTER.
 *
 * Unregistration (unregister_netdevice(), rtnl held): the device goes
 * down (NETDEV_GOING_DOWN, the driver's stop(), NETDEV_DOWN), its
 * transmit queue is dropped and its retry timer stopped, its NAPI
 * contexts disabled and its backlog frames dropped, it leaves the
 * registry (lookups no longer find it), NETDEV_UNREGISTER runs (routes,
 * route exceptions, neighbours, multicast memberships, packet sockets
 * and the rtnetlink RTM_DELLINK all follow), and when the rtnl lock is
 * released the caller waits until every other hold is gone.
 * free_netdev() then retires the memory: a device that was registered is
 * never reused for anything else, so a stale pointer kept by protocol
 * state (a TCP connection's MTU source, a cached route) reads a device
 * that is down and sends nothing.  A device that was never registered is
 * freed outright.
 * ======================================================================== */

#define NETREG_UNINITIALIZED 0
#define NETREG_REGISTERED 1
#define NETREG_UNREGISTERING 2
#define NETREG_UNREGISTERED 3
#define NETREG_RELEASED 4

// How the name was chosen (dev->name_assign_type).
#define NET_NAME_UNKNOWN 0
#define NET_NAME_ENUM 1 // from a template by the kernel
#define NET_NAME_PREDICTABLE 2
#define NET_NAME_USER 3 // asked for by user space
#define NET_NAME_RENAMED 4

// RFC 2863 operational states (dev->operstate, IFLA_OPERSTATE).
#define IF_OPER_UNKNOWN 0
#define IF_OPER_NOTPRESENT 1
#define IF_OPER_DOWN 2
#define IF_OPER_LOWERLAYERDOWN 3
#define IF_OPER_TESTING 4
#define IF_OPER_DORMANT 5
#define IF_OPER_UP 6

// Link modes (dev->link_mode, IFLA_LINKMODE).
#define IF_LINK_MODE_DEFAULT 0
#define IF_LINK_MODE_DORMANT 1 // up goes to DORMANT; user space sets UP
#define IF_LINK_MODE_TESTING 2

// Flags reported to user space beside dev->flags (dev_get_flags()).
#define IFF_MASTER 0x400
#define IFF_SLAVE 0x800
#define IFF_LOWER_UP 0x10000 // carrier
#define IFF_DORMANT 0x20000 // dormant
#define IFF_ECHO 0x40000

// Hardware types (dev->type, ifi_type, sll_hatype).
#define ARPHRD_ETHER 1
#define ARPHRD_LOOPBACK 772
#define ARPHRD_IEEE80211 801
#define ARPHRD_IEEE80211_RADIOTAP 803
#define ARPHRD_NONE 0xFFFE

#define NETDEV_NAME_SIZE 16 // IFNAMSIZ

// dev->gflags
#define DEV_GFLAG_PROMISC 0x1
#define DEV_GFLAG_ALLMULTI 0x2

// ---- the rtnl lock ----
void rtnl_lock(void);
int rtnl_trylock(void); // 1 taken
// Releases the lock and finishes the unregistrations begun under it
// (waits for their holds).
void rtnl_unlock(void);
int rtnl_is_locked(void);
#define ASSERT_RTNL() WARN_ON_ONCE(!rtnl_is_locked())

// ---- allocation ----
/* A device with `sizeof_priv' bytes of private area (netdev_priv(),
 * zeroed, 32-byte aligned), named from `name' (a template with "%d" or a
 * fixed name), `setup' called on it before return (may be NULL).  The
 * queue counts are accepted for interface compatibility; every device has
 * one transmit queue.  Process context.  NULL without memory or with a
 * name longer than NETDEV_NAME_SIZE - 1. */
net_device_t *alloc_netdev_mqs(size_t sizeof_priv, const char *name,
			       unsigned char name_assign_type,
			       void (*setup)(net_device_t *dev),
			       unsigned int txqs, unsigned int rxqs);
#define alloc_netdev4(sizeof_priv, name, name_assign_type, setup) \
	alloc_netdev_mqs(sizeof_priv, name, name_assign_type, setup, 1, 1)
#define alloc_netdev3(sizeof_priv, name, setup) \
	alloc_netdev_mqs(sizeof_priv, name, NET_NAME_ENUM, setup, 1, 1)
#define __alloc_netdev_sel(_1, _2, _3, _4, fn, ...) fn
/* alloc_netdev(priv, name, setup) or alloc_netdev(priv, name, assign_type,
 * setup). */
#define alloc_netdev(...)                                                \
	__alloc_netdev_sel(__VA_ARGS__, alloc_netdev4, alloc_netdev3, ,)( \
		__VA_ARGS__)
// An Ethernet device ("eth%d", ether_setup()).
net_device_t *alloc_etherdev(size_t sizeof_priv);
// The Ethernet defaults: type, MTU limits, broadcast address, flags.
void ether_setup(net_device_t *dev);

static inline void *netdev_priv(const net_device_t *dev);
/* Release a device from alloc_netdev(): never registered, or
 * unregistered (unregister_netdev() returned).  Process context. */
void free_netdev(net_device_t *dev);

// ---- registration ----
/* Register a device: a unique name (template expanded), an ifindex, the
 * registry, NETDEV_REGISTER (and NETDEV_UP for a device that is up).
 * register_netdevice() with the rtnl lock held, register_netdev() takes
 * it.  0, -EEXIST (the fixed name is taken), -ENFILE (registry full,
 * names exhausted), -EINVAL. */
int register_netdevice(net_device_t *dev);
int register_netdev(net_device_t *dev);
void unregister_netdevice(net_device_t *dev); // rtnl held; ends at unlock
void unregister_netdev(net_device_t *dev); // takes rtnl, waits for refs

// ---- holds and lookups ----
void dev_hold(net_device_t *dev);
void dev_put(net_device_t *dev);
// A registered device (or the loopback device), held; NULL if none.
net_device_t *dev_get_by_index(int ifindex);
net_device_t *dev_get_by_name(const char *name);
/* The registered device (or loopback) with the smallest ifindex above
 * `ifindex', held: walks every interface in index order, resumably. */
net_device_t *dev_get_next(int ifindex);
// The device in registry slot `slot', held (NULL: empty slot).
net_device_t *dev_get_slot(int slot);
// Devices registered now (the loopback device not counted).
int net_device_live_count(void);
// Wake whoever waits for the last hold of an unregistering device.
void netdev_refs_wake(void);

static inline int netdev_is_wireless(const net_device_t *dev);
/* The wireless core's veto before a wireless interface comes up (radio
 * blocked by rfkill: -ERFKILL); set once at its start, NULL before. */
extern int (*volatile netdev_wireless_pre_up)(net_device_t *dev);

// ---- names ----
/* Give `dev' the first free name of template `name' ("wlan%d"); a name
 * without "%d" is taken as it is when free.  Rtnl held.  The number, 0,
 * or -errno. */
int dev_alloc_name(net_device_t *dev, const char *name);
// Rename a device that is down.  Rtnl held.  0, -EBUSY, -EEXIST, -EINVAL.
int dev_change_name(net_device_t *dev, const char *newname);

// ---- configuration (rtnl held) ----
// The flags user space sees: IFF_UP etc., IFF_RUNNING when operationally
// up, IFF_LOWER_UP with carrier, IFF_DORMANT when dormant.
unsigned int dev_get_flags(const net_device_t *dev);
// IFF_UP and IFF_PROMISC/IFF_ALLMULTI from `flags' (the rest ignored).
int dev_change_flags_full(net_device_t *dev, unsigned int flags);
int dev_set_mtu(net_device_t *dev, int mtu); // 0, -EINVAL
int dev_set_mac_address(net_device_t *dev, const uint8_t *addr);
int dev_set_tx_queue_len(net_device_t *dev, uint32_t len);
/* Users of promiscuous / all-multicast reception (packet sockets): the
 * flag is on while the count is above zero; the driver's set_rx_mode is
 * told when it changes.  Any process context. */
int dev_set_promiscuity(net_device_t *dev, int inc);
int dev_set_allmulti(net_device_t *dev, int inc);

// ---- operational state (RFC 2863) ----
// Any context: the driver says the link is dormant (802.1X pending...).
void netif_dormant_on(net_device_t *dev);
void netif_dormant_off(net_device_t *dev);
static inline int netif_dormant(const net_device_t *dev);
static inline int netif_oper_up(const net_device_t *dev);
// Recompute dev->operstate from carrier, dormancy and the link mode.
void dev_update_operstate(net_device_t *dev);
/* User space asks for an operational state (IFLA_OPERSTATE): UP from
 * DORMANT/TESTING/UNKNOWN when the driver does not hold the link dormant,
 * DORMANT/TESTING from UP.  Rtnl held.  1 when it changed. */
int dev_set_operstate_request(net_device_t *dev, uint8_t transition);
// IFLA_LINKMODE.  Rtnl held.  1 when it changed.
int dev_set_link_mode(net_device_t *dev, uint8_t mode);
// A reported property changed: NETDEV_CHANGE to every notifier.
void netdev_state_change(net_device_t *dev);

/* The inline accessors above (netdev_priv, netdev_is_wireless,
 * netif_dormant, netif_oper_up) and netif_running() are defined in
 * kernel/net/net.h after struct net_device. */
static inline int netif_running(const net_device_t *dev);

/* AF_PACKET hooks (kernel/net/packet): non-zero while any packet socket
 * exists, so the receive and transmit paths pay one load otherwise. */
extern volatile int packet_sockets_active;
struct sk_buff;
// A received Ethernet frame (data at its header, pkt_type set).
void packet_rcv_tap(struct sk_buff *skb, uint16_t ethertype);
// A received frame without a link-layer header (loopback, looped back).
void packet_rcv_tap_l3(struct sk_buff *skb);
// A frame handed to dev_queue_xmit() (PACKET_OUTGOING).
void packet_xmit_tap(struct sk_buff *skb);

#endif // LIKEOS_NETDEVICE_H

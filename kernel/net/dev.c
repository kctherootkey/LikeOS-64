// LikeOS — network device core: registry, allocation and lifetime,
// transmit queues, link and operational state, watchdog, multicast lists,
// statistics
//
// See kernel/net/netdevice.h for the transmit contract, the registration
// and lifetime rules and the lock order.
//
// Copyright (C) 2026 The LikeOS Project

#include <kernel/net/net.h>
#include <kernel/net/netdevice.h>
#include <kernel/net/softirq.h>
#include <kernel/net/skb.h>
#include <kernel/ke/percpu.h>
#include <kernel/ke/timer.h>
#include <kernel/ke/hrtimer.h>
#include <kernel/ke/mutex.h>
#include <kernel/ke/sched.h>
#include <kernel/ke/syscall.h>
#include <kernel/io/console.h>
#include <kernel/mm/memory.h>
#include <kernel/uapi/bug.h>

// ============================================================================
// Registry
// ============================================================================

/* The published table: what the lock-free walkers (net_get_device(), the
 * protocol paths) see.  A slot is NULL while empty. */
static net_device_t *net_devices[NET_MAX_DEVICES];
/* One past the highest slot ever published: the bound of a slot walk. */
static volatile int net_device_num;
/* Under net_registry_lock: the device owning each slot from the start of
 * its registration to the end of its unregistration's NETDEV_UNREGISTER
 * (names are checked against these), and the slots reserved meanwhile. */
static net_device_t *reg_devs[NET_MAX_DEVICES];
static uint32_t slot_busy;
static int net_live;
static spinlock_t net_registry_lock = SPINLOCK_INIT("net_registry");
static int next_ifindex = 2; // 1 is the loopback device

static struct netdev_notifier *notifiers;

/* Unregistrations waiting for their holders (rtnl_unlock()), and the
 * devices free_netdev() retired; both under net_registry_lock. */
static net_device_t *todo_list;
static net_device_t *retired_list;
static uint32_t retired_count;

static struct mutex rtnl_mutex = MUTEX_INITIALIZER("rtnl");

BUILD_BUG_ON(NET_MAX_DEVICES > 32); // slot_busy is one word

static inline uint32_t dev_cpu_id(void)
{
	return read_gs_base_msr() ? this_cpu_id() : 0;
}

void register_netdevice_notifier(struct netdev_notifier *nb)
{
	uint64_t f;

	spin_lock_irqsave(&net_registry_lock, &f);
	nb->next = notifiers;
	notifiers = nb;
	spin_unlock_irqrestore(&net_registry_lock, f);
}

/* Call every notifier.  The list only grows (boot time), so it is walked
 * without the lock: no notifier runs under one. */
void call_netdevice_notifiers(unsigned long event, net_device_t *dev)
{
	for (struct netdev_notifier *nb =
		     __atomic_load_n(&notifiers, __ATOMIC_ACQUIRE);
	     nb; nb = nb->next)
		nb->fn(nb, event, dev);
}

// ============================================================================
// IPv4 address notifiers
// ============================================================================

/* Under the rtnl lock: the listeners, and per registry slot the device
 * and the address last reported for it (address 0: none). */
static struct inetaddr_notifier *inetaddr_chain;
static struct {
	net_device_t *dev;
	uint32_t address, mask;
} inetaddr_seen[NET_MAX_DEVICES];

void inetaddr_notifier_register(struct inetaddr_notifier *nb)
{
	rtnl_lock();
	nb->next = inetaddr_chain;
	inetaddr_chain = nb;
	rtnl_unlock();
}

void inetaddr_notifier_unregister(struct inetaddr_notifier *nb)
{
	rtnl_lock();
	for (struct inetaddr_notifier **pp = &inetaddr_chain; *pp;
	     pp = &(*pp)->next) {
		if (*pp == nb) {
			*pp = nb->next;
			break;
		}
	}
	nb->next = NULL;
	rtnl_unlock();
}

static void inetaddr_call(unsigned long event, net_device_t *dev,
			  uint32_t address, uint32_t mask)
{
	struct inet_addr_event ifa = {
		.dev = dev,
		.address = address,
		.mask = mask,
	};

	ASSERT_RTNL();
	for (struct inetaddr_notifier *nb = inetaddr_chain; nb; nb = nb->next)
		nb->fn(nb, event, &ifa);
}

/* `dev' in `slot' has (address, mask) now: the old address goes, then
 * the new one comes. */
static void inetaddr_update(int slot, net_device_t *dev, uint32_t address,
			    uint32_t mask)
{
	uint32_t old = inetaddr_seen[slot].address;
	uint32_t old_mask = inetaddr_seen[slot].mask;

	if (inetaddr_seen[slot].dev != dev) {
		/* a new device in the slot: nothing reported for it yet */
		inetaddr_seen[slot].dev = dev;
		old = old_mask = 0;
		inetaddr_seen[slot].address = 0;
		inetaddr_seen[slot].mask = 0;
	}
	if (!address)
		mask = 0;
	if (old == address && old_mask == mask)
		return;
	if (old) {
		inetaddr_seen[slot].address = 0;
		inetaddr_seen[slot].mask = 0;
		inetaddr_call(NETDEV_DOWN, dev, old, old_mask);
	}
	if (address) {
		inetaddr_seen[slot].address = address;
		inetaddr_seen[slot].mask = mask;
		inetaddr_call(NETDEV_UP, dev, address, mask);
	}
}

void inetaddr_sync(void)
{
	ASSERT_RTNL();
	for (int slot = 0; slot < NET_MAX_DEVICES; slot++) {
		/* registered devices stay while the rtnl lock is held */
		net_device_t *dev = __atomic_load_n(&net_devices[slot],
						    __ATOMIC_ACQUIRE);

		if (!dev || dev->reg_state != NETREG_REGISTERED)
			continue;
		inetaddr_update(slot, dev, __atomic_load_n(&dev->ip_addr,
							   __ATOMIC_RELAXED),
				__atomic_load_n(&dev->netmask,
						__ATOMIC_RELAXED));
	}
}

/* Unregistration (rtnl held): the device's address goes with it. */
static void inetaddr_dev_gone(net_device_t *dev)
{
	int slot = dev->reg_slot;

	ASSERT_RTNL();
	if (slot < 0 || slot >= NET_MAX_DEVICES ||
	    inetaddr_seen[slot].dev != dev)
		return;
	inetaddr_update(slot, dev, 0, 0);
	inetaddr_seen[slot].dev = NULL;
}

int inet_dev_addr_list(net_device_t *dev, uint32_t *addrs, int max)
{
	int slot = dev->reg_slot;

	ASSERT_RTNL();
	if (slot < 0 || slot >= NET_MAX_DEVICES ||
	    inetaddr_seen[slot].dev != dev || !inetaddr_seen[slot].address)
		return 0;
	if (max > 0)
		addrs[0] = inetaddr_seen[slot].address;
	return 1;
}

static void dev_tx_retry(net_timer_t *t);
static void txq_drop_all(net_device_t *dev);

void dev_init_core(net_device_t *dev)
{
	if (dev->core_ready)
		return;
	skb_queue_init(&dev->txq.q, "dev_txq");
	dev->txq.state = 0;
	dev->txq.trans_start = timer_ticks();
	dev->txq.busy_since = 0;
	dev->txq.busy_retries = 0;
	dev->txq.sched_next = NULL;
	net_timer_setup(&dev->txq.retry, dev_tx_retry);
	spinlock_init(&dev->mc.lock, "dev_mc");
	dev->mc.count = 0;
	dev->mc.overflow = 0;
	if (!dev->tx_queue_len)
		dev->tx_queue_len = NETDEV_TX_QUEUE_LEN;
	if (!dev->watchdog_timeo_ms)
		dev->watchdog_timeo_ms = NETDEV_WATCHDOG_MS;
	/* Administratively up with carrier: the drivers have no way yet to
	 * report a carrier of their own (they will call netif_carrier_*). */
	__atomic_fetch_or(&dev->flags, IFF_UP | IFF_RUNNING, __ATOMIC_ACQ_REL);
	__atomic_store_n(&dev->core_ready, 1, __ATOMIC_RELEASE);
}

// ---- the rtnl lock ----

void rtnl_lock(void)
{
	mutex_lock(&rtnl_mutex);
}

int rtnl_trylock(void)
{
	return mutex_trylock(&rtnl_mutex);
}

int rtnl_is_locked(void)
{
	return mutex_is_locked(&rtnl_mutex);
}

static void netdev_run_todo(net_device_t *list);

void rtnl_unlock(void)
{
	net_device_t *list;
	uint64_t f;

	/* Only the holder queues unregistrations, so what is on the list
	 * now is this holder's: finished after the lock is released, the
	 * way the holders are waited for without blocking every other
	 * configuration change. */
	spin_lock_irqsave(&net_registry_lock, &f);
	list = todo_list;
	todo_list = NULL;
	spin_unlock_irqrestore(&net_registry_lock, f);
	mutex_unlock(&rtnl_mutex);
	if (list)
		netdev_run_todo(list);
}

// ---- holds ----

void dev_hold(net_device_t *dev)
{
	if (dev)
		__atomic_fetch_add(&dev->refcnt, 1, __ATOMIC_ACQ_REL);
}

void dev_put(net_device_t *dev)
{
	int v;

	if (!dev)
		return;
	v = __atomic_sub_fetch(&dev->refcnt, 1, __ATOMIC_ACQ_REL);
	WARN_ON_ONCE(v < 0);
}

void netdev_refs_wake(void)
{
	/* The waiter polls (netdev_wait_allrefs); nothing to do. */
}

// ---- names ----

static int name_len(const char *s)
{
	int n = 0;

	while (n < NETDEV_NAME_SIZE && s[n])
		n++;
	return n;
}

static int name_eq(const char *a, const char *b)
{
	for (int i = 0; i < NETDEV_NAME_SIZE; i++) {
		if (a[i] != b[i])
			return 0;
		if (!a[i])
			return 1;
	}
	return 1;
}

/* Is `name' taken by the loopback device or a device owning a slot (or
 * `self')?  net_registry_lock held. */
static int name_taken_locked(const char *name, const net_device_t *self)
{
	net_device_t *lo = net_get_loopback();

	if (lo && lo != self && name_eq(lo->name, name))
		return 1;
	for (int i = 0; i < NET_MAX_DEVICES; i++) {
		net_device_t *d = reg_devs[i];

		if (d && d != self && name_eq(d->ifname, name))
			return 1;
	}
	return 0;
}

/* `name' is prefix + decimal number + suffix: the number, else -1. */
static int name_number(const char *name, const char *prefix, int plen,
		       const char *suffix, int slen)
{
	int len = name_len(name), n = 0, digits = 0;

	if (len < plen + 1 + slen)
		return -1;
	for (int i = 0; i < plen; i++)
		if (name[i] != prefix[i])
			return -1;
	for (int i = 0; i < slen; i++)
		if (name[len - slen + i] != suffix[i])
			return -1;
	for (int i = plen; i < len - slen; i++) {
		if (name[i] < '0' || name[i] > '9')
			return -1;
		if (digits && name[plen] == '0')
			return -1; // "eth01" is not number 1
		n = n * 10 + (name[i] - '0');
		if (n > 100000)
			return -1;
		digits++;
	}
	return n;
}

#define NAME_NUM_MAX 1024 // numbers one template may hand out

/* Expand template `tmpl' into `out' (NETDEV_NAME_SIZE bytes): the lowest
 * number no device in a slot (or `self') uses.  A name without "%d" is
 * copied when free.  net_registry_lock held.  The number (0 for a fixed
 * name) or -errno. */
static int alloc_name_locked(const net_device_t *self, const char *tmpl,
			     char *out)
{
	uint64_t used[NAME_NUM_MAX / 64];
	const char *pct = NULL;
	int tlen = name_len(tmpl), plen, slen, n;
	net_device_t *lo = net_get_loopback();

	if (tlen == 0 || tlen >= NETDEV_NAME_SIZE)
		return -EINVAL;
	for (int i = 0; i < tlen; i++) {
		if (tmpl[i] == '/' || tmpl[i] == ':' || tmpl[i] == ' ')
			return -EINVAL;
		if (tmpl[i] != '%')
			continue;
		if (pct || tmpl[i + 1] != 'd')
			return -EINVAL; // one "%d", nothing else
		pct = &tmpl[i];
	}
	if (!pct) {
		if (name_taken_locked(tmpl, self))
			return -EEXIST;
		for (int i = 0; i < NETDEV_NAME_SIZE; i++)
			out[i] = i < tlen ? tmpl[i] : 0;
		return 0;
	}
	plen = (int)(pct - tmpl);
	slen = tlen - plen - 2;
	mm_memset(used, 0, sizeof(used));
	for (int i = -1; i < NET_MAX_DEVICES; i++) {
		net_device_t *d = i < 0 ? lo : reg_devs[i];

		if (!d || d == self)
			continue;
		n = name_number(i < 0 ? d->name : d->ifname, tmpl, plen,
				pct + 2, slen);
		if (n >= 0 && n < NAME_NUM_MAX)
			used[n / 64] |= 1ULL << (n % 64);
	}
	for (n = 0; n < NAME_NUM_MAX; n++) {
		char num[8];
		int nl = 0, v = n, k = 0;

		if (used[n / 64] & (1ULL << (n % 64)))
			continue;
		do {
			num[nl++] = (char)('0' + v % 10);
			v /= 10;
		} while (v);
		if (plen + nl + slen >= NETDEV_NAME_SIZE)
			return -ENFILE;
		for (int i = 0; i < plen; i++)
			out[k++] = tmpl[i];
		while (nl)
			out[k++] = num[--nl];
		for (int i = 0; i < slen; i++)
			out[k++] = pct[2 + i];
		while (k < NETDEV_NAME_SIZE)
			out[k++] = 0;
		return n;
	}
	return -ENFILE;
}

int dev_alloc_name(net_device_t *dev, const char *name)
{
	char out[NETDEV_NAME_SIZE];
	uint64_t f;
	int rc;

	spin_lock_irqsave(&net_registry_lock, &f);
	rc = alloc_name_locked(dev, name, out);
	if (rc >= 0)
		mm_memcpy(dev->ifname, out, NETDEV_NAME_SIZE);
	spin_unlock_irqrestore(&net_registry_lock, f);
	if (rc >= 0 && dev->reg_state == NETREG_UNINITIALIZED)
		dev->name = dev->ifname;
	return rc;
}

int dev_change_name(net_device_t *dev, const char *newname)
{
	char out[NETDEV_NAME_SIZE];
	uint64_t f;
	int rc;

	ASSERT_RTNL();
	if (dev == net_get_loopback())
		return -EINVAL;
	if (dev->reg_state != NETREG_REGISTERED)
		return -ENODEV;
	if (netif_running(dev))
		return -EBUSY;
	if (name_eq(dev->ifname, newname))
		return 0;
	spin_lock_irqsave(&net_registry_lock, &f);
	rc = alloc_name_locked(dev, newname, out);
	if (rc >= 0) {
		mm_memcpy(dev->ifname, out, NETDEV_NAME_SIZE);
		dev->name_assign_type = NET_NAME_RENAMED;
	}
	spin_unlock_irqrestore(&net_registry_lock, f);
	if (rc < 0)
		return rc;
	call_netdevice_notifiers(NETDEV_CHANGENAME, dev);
	return 0;
}

// ---- allocation ----

void ether_setup(net_device_t *dev)
{
	dev->type = ARPHRD_ETHER;
	dev->mtu = NET_MTU_DEFAULT;
	dev->min_mtu = 68;
	dev->max_mtu = NET_MTU_DEFAULT;
	dev->flags |= IFF_BROADCAST | IFF_MULTICAST;
	dev->tx_queue_len = NETDEV_TX_QUEUE_LEN;
	for (int i = 0; i < ETH_ALEN; i++)
		dev->broadcast[i] = 0xFF;
}

net_device_t *alloc_netdev_mqs(size_t sizeof_priv, const char *name,
			       unsigned char name_assign_type,
			       void (*setup)(net_device_t *dev),
			       unsigned int txqs, unsigned int rxqs)
{
	size_t head = (sizeof(net_device_t) + 31) & ~(size_t)31;
	net_device_t *dev;
	uint8_t *mem;
	int nl;

	(void)txqs;
	(void)rxqs;
	might_sleep();
	if (!name || sizeof_priv > (1u << 24))
		return NULL;
	nl = name_len(name);
	if (nl == 0 || nl >= NETDEV_NAME_SIZE)
		return NULL;
	mem = (uint8_t *)kalloc(head + sizeof_priv + 32);
	if (!mem)
		return NULL;
	mm_memset(mem, 0, head + sizeof_priv + 32);
	dev = (net_device_t *)mem;
	dev->alloc_base = mem;
	if (sizeof_priv)
		dev->priv = (void *)(((uintptr_t)mem + head + 31) &
				     ~(uintptr_t)31);
	for (int i = 0; i < nl; i++)
		dev->ifname[i] = name[i];
	dev->name = dev->ifname;
	dev->name_assign_type = name_assign_type;
	dev->lock = (spinlock_t)SPINLOCK_INIT("netdev");
	dev->reg_slot = -1;
	dev->mtu = NET_MTU_DEFAULT;
	dev->tx_queue_len = NETDEV_TX_QUEUE_LEN;
	dev->operstate = IF_OPER_DOWN;
	/* The core is ready from allocation (a driver may turn the carrier
	 * off before registering), the device starts administratively
	 * down: it is brought up by user space. */
	dev_init_core(dev);
	__atomic_fetch_and(&dev->flags, ~(uint32_t)IFF_UP, __ATOMIC_ACQ_REL);
	if (setup)
		setup(dev);
	return dev;
}

net_device_t *alloc_etherdev(size_t sizeof_priv)
{
	return alloc_netdev_mqs(sizeof_priv, "eth%d", NET_NAME_ENUM,
				ether_setup, 1, 1);
}

void free_netdev(net_device_t *dev)
{
	struct napi_struct *n;
	uint64_t f;

	if (!dev)
		return;
	might_sleep();
	if (dev->reg_state == NETREG_REGISTERED ||
	    dev->reg_state == NETREG_UNREGISTERING) {
		WARN(1, "free_netdev: %s is still registered", dev->ifname);
		return;
	}
	while ((n = __atomic_load_n(&dev->napi_list, __ATOMIC_ACQUIRE)) !=
	       NULL)
		netif_napi_del(n);
	if (dev->reg_state == NETREG_UNINITIALIZED) {
		// never registered: nobody else knows it
		if (dev->alloc_base)
			kfree(dev->alloc_base);
		return;
	}
	if (dev->reg_state == NETREG_RELEASED)
		return; // retired already
	/* Registered once: the memory is retired, never reused (see the
	 * lifetime note in netdevice.h). */
	dev->reg_state = NETREG_RELEASED;
	spin_lock_irqsave(&net_registry_lock, &f);
	dev->retired_next = retired_list;
	retired_list = dev;
	retired_count++;
	spin_unlock_irqrestore(&net_registry_lock, f);
}

// ---- registration ----

/* Claim a slot, a name and an ifindex for `dev', in one locked step.
 * `legacy': a fixed name already taken becomes "<letters>%d". */
static int dev_claim_slot(net_device_t *dev, int legacy)
{
	char out[NETDEV_NAME_SIZE], tmpl[NETDEV_NAME_SIZE];
	int slot = -1, rc;
	uint64_t f;

	spin_lock_irqsave(&net_registry_lock, &f);
	for (int i = 0; i < NET_MAX_DEVICES; i++) {
		if (!reg_devs[i] && !(slot_busy & (1u << i))) {
			slot = i;
			break;
		}
	}
	if (slot < 0) {
		spin_unlock_irqrestore(&net_registry_lock, f);
		WARN_RATELIMIT(1, "net: device registry full (%d devices)",
			       NET_MAX_DEVICES);
		return -ENFILE;
	}
	rc = alloc_name_locked(dev, dev->ifname, out);
	if (rc == -EEXIST && legacy) {
		/* Two cards of a driver that names its device "eth0": the
		 * second is the next free ethN. */
		int k = 0;

		while (k < NETDEV_NAME_SIZE - 3 && dev->ifname[k] &&
		       !(dev->ifname[k] >= '0' && dev->ifname[k] <= '9')) {
			tmpl[k] = dev->ifname[k];
			k++;
		}
		tmpl[k++] = '%';
		tmpl[k++] = 'd';
		while (k < NETDEV_NAME_SIZE)
			tmpl[k++] = 0;
		rc = alloc_name_locked(dev, tmpl, out);
	}
	if (rc < 0) {
		spin_unlock_irqrestore(&net_registry_lock, f);
		return rc;
	}
	mm_memcpy(dev->ifname, out, NETDEV_NAME_SIZE);
	reg_devs[slot] = dev;
	slot_busy |= 1u << slot;
	dev->reg_slot = (int16_t)slot;
	if (!dev->ifindex) {
		dev->ifindex = next_ifindex++;
		if (next_ifindex <= 1) // wrapped (never in practice)
			next_ifindex = 2;
	}
	spin_unlock_irqrestore(&net_registry_lock, f);
	return 0;
}

static void dev_publish(net_device_t *dev)
{
	int slot = dev->reg_slot;
	uint64_t f;

	spin_lock_irqsave(&net_registry_lock, &f);
	__atomic_store_n(&net_devices[slot], dev, __ATOMIC_RELEASE);
	if (slot + 1 > net_device_num)
		__atomic_store_n(&net_device_num, slot + 1, __ATOMIC_RELEASE);
	net_live++;
	spin_unlock_irqrestore(&net_registry_lock, f);
}

static int dev_register_common(net_device_t *dev, int legacy)
{
	int rc;

	BUG_ON(dev == NULL);
	if (dev->reg_state != NETREG_UNINITIALIZED)
		return -EINVAL;
	if (legacy) {
		/* The driver's name (a literal) goes into the device's own
		 * storage, which the name points to from now on. */
		const char *n = dev->name ? dev->name : "eth%d";
		int nl = name_len(n);

		if (nl == 0 || nl >= NETDEV_NAME_SIZE)
			return -EINVAL;
		mm_memset(dev->ifname, 0, sizeof(dev->ifname));
		for (int i = 0; i < nl; i++)
			dev->ifname[i] = n[i];
		dev->reg_slot = -1;
		if (!(dev->priv_flags & IFF_NO_QUEUE))
			dev->flags |= IFF_BROADCAST | IFF_MULTICAST;
		dev_init_core(dev);
	}
	if (!dev->core_ready)
		dev_init_core(dev);
	rc = dev_claim_slot(dev, legacy);
	if (rc < 0)
		return rc;
	dev->name = dev->ifname;
	if (!dev->type)
		dev->type = ARPHRD_ETHER;
	if (dev->type == ARPHRD_ETHER) {
		int zero = 1;

		for (int i = 0; i < ETH_ALEN; i++)
			zero &= dev->broadcast[i] == 0;
		if (zero)
			for (int i = 0; i < ETH_ALEN; i++)
				dev->broadcast[i] = 0xFF;
	}
	{
		int zero = 1;

		for (int i = 0; i < ETH_ALEN; i++)
			zero &= dev->perm_addr[i] == 0;
		if (zero)
			mm_memcpy(dev->perm_addr, dev->mac_addr, ETH_ALEN);
	}
	if (!dev->min_mtu)
		dev->min_mtu = 68;
	if (!dev->max_mtu)
		dev->max_mtu = legacy ? 9000 : 65535; // legacy: as SIOCSIFMTU
	if (!dev->mtu)
		dev->mtu = NET_MTU_DEFAULT;
	__atomic_fetch_add(&dev->refcnt, 1, __ATOMIC_ACQ_REL); // the registry
	dev->reg_state = NETREG_REGISTERED;
	dev_update_operstate(dev);
	dev_publish(dev);
	call_netdevice_notifiers(NETDEV_REGISTER, dev);
	if (netif_running(dev))
		call_netdevice_notifiers(NETDEV_UP, dev);
	return 0;
}

int net_register(net_device_t *dev)
{
	int rc;

	rtnl_lock();
	rc = dev_register_common(dev, 1);
	rtnl_unlock();
	return rc < 0 ? -1 : 0;
}

int register_netdevice(net_device_t *dev)
{
	ASSERT_RTNL();
	return dev_register_common(dev, 0);
}

int register_netdev(net_device_t *dev)
{
	int rc;

	rtnl_lock();
	rc = register_netdevice(dev);
	rtnl_unlock();
	return rc;
}

/* No CPU is inside the driver's transmit for `dev' any more (IFF_UP is
 * clear, so none enters again). */
static void dev_wait_xmit_idle(net_device_t *dev)
{
	while (__atomic_load_n(&dev->txq.state, __ATOMIC_ACQUIRE) &
	       TXQ_RUNNING) {
		if (irqs_enabled())
			sched_yield_in_kernel();
		else
			__asm__ volatile("pause" ::: "memory");
	}
}

void unregister_netdevice(net_device_t *dev)
{
	struct napi_struct *n;
	uint64_t f;
	int slot;

	ASSERT_RTNL();
	might_sleep();
	if (!dev || dev->reg_state != NETREG_REGISTERED) {
		WARN(1, "unregister_netdevice: %s is not registered",
		     dev ? dev->ifname : "(null)");
		return;
	}
	if (netif_running(dev))
		(void)dev_change_flags(dev, 0); // down, with the driver's stop()
	dev->reg_state = NETREG_UNREGISTERING;

	/* Nothing is sent or received from here on. */
	netif_stop_queue(dev);
	txq_drop_all(dev);
	net_timer_del_sync(&dev->txq.retry);
	dev_wait_xmit_idle(dev);
	for (n = __atomic_load_n(&dev->napi_list, __ATOMIC_ACQUIRE); n;
	     n = n->dev_next)
		if (!(__atomic_load_n(&n->state, __ATOMIC_ACQUIRE) &
		      NAPI_STATE_DISABLE))
			napi_disable(n);
	napi_flush_backlog_dev(dev);

	/* Out of the published table: lookups and walkers no longer find
	 * it.  The slot (and the name) stay reserved until the notifiers
	 * have dropped what they keep by slot. */
	slot = dev->reg_slot;
	spin_lock_irqsave(&net_registry_lock, &f);
	__atomic_store_n(&net_devices[slot], NULL, __ATOMIC_RELEASE);
	net_live--;
	spin_unlock_irqrestore(&net_registry_lock, f);
	__atomic_store_n(&dev->link_events, 0, __ATOMIC_RELEASE);

	inetaddr_dev_gone(dev);
	call_netdevice_notifiers(NETDEV_UNREGISTER, dev);

	spin_lock_irqsave(&net_registry_lock, &f);
	reg_devs[slot] = NULL;
	slot_busy &= ~(1u << slot);
	dev->reg_slot = -1;
	dev->todo_next = todo_list;
	todo_list = dev;
	spin_unlock_irqrestore(&net_registry_lock, f);
}

void unregister_netdev(net_device_t *dev)
{
	rtnl_lock();
	unregister_netdevice(dev);
	rtnl_unlock();
}

#define NETDEV_REF_WARN_MS 10000

/* Wait until the registry's is the last hold.  Process context, no
 * lock held.  The holders let go on NETDEV_UNREGISTER; a hold taken by a
 * walker (the watchdog, linkwatch) lasts one callback. */
static void netdev_wait_allrefs(net_device_t *dev)
{
	uint64_t warned = hrtimer_now_ns();

	while (__atomic_load_n(&dev->refcnt, __ATOMIC_ACQUIRE) > 1) {
		uint64_t now;

		hrtimer_sleep_until(hrtimer_now_ns() + 10000000ULL, NULL);
		now = hrtimer_now_ns();
		if (now - warned >= NETDEV_REF_WARN_MS * 1000000ULL) {
			warned = now;
			kprintf("net: waiting for %s to become free, %d holds\n",
				dev->ifname,
				__atomic_load_n(&dev->refcnt, __ATOMIC_ACQUIRE) -
					1);
		}
	}
}

static void netdev_run_todo(net_device_t *list)
{
	might_sleep();
	while (list) {
		net_device_t *dev = list;

		list = dev->todo_next;
		dev->todo_next = NULL;
		netdev_wait_allrefs(dev);
		dev->reg_state = NETREG_UNREGISTERED;
		if (dev->priv_destructor)
			dev->priv_destructor(dev);
		dev_put(dev); // the registry's hold
		if (dev->needs_free_netdev)
			free_netdev(dev);
	}
}

// ---- lookups ----

net_device_t *net_get_device(int index)
{
	if (index < 0 ||
	    index >= __atomic_load_n(&net_device_num, __ATOMIC_ACQUIRE))
		return NULL;
	return __atomic_load_n(&net_devices[index], __ATOMIC_ACQUIRE);
}

/* The first registered device in slot order: the one the boot-time
 * configuration (kernel DHCP, the resolver, routes added without a
 * device) is about.  The legacy drivers register at boot, before any
 * other, so this is the first wired device whenever there is one. */
net_device_t *net_get_default_device(void)
{
	int n = __atomic_load_n(&net_device_num, __ATOMIC_ACQUIRE);

	for (int i = 0; i < n; i++) {
		net_device_t *d = __atomic_load_n(&net_devices[i],
						  __ATOMIC_ACQUIRE);

		if (d)
			return d;
	}
	return NULL;
}

/* One past the highest slot in use: the bound of a walk with
 * net_get_device(), whose empty slots are NULL. */
int net_device_count(void)
{
	return __atomic_load_n(&net_device_num, __ATOMIC_ACQUIRE);
}

int net_device_live_count(void)
{
	return __atomic_load_n(&net_live, __ATOMIC_ACQUIRE);
}

net_device_t *dev_get_slot(int slot)
{
	net_device_t *d = NULL;
	uint64_t f;

	if (slot < 0 || slot >= NET_MAX_DEVICES)
		return NULL;
	spin_lock_irqsave(&net_registry_lock, &f);
	d = net_devices[slot];
	if (d)
		dev_hold(d);
	spin_unlock_irqrestore(&net_registry_lock, f);
	return d;
}

net_device_t *dev_get_by_index(int ifindex)
{
	net_device_t *lo = net_get_loopback(), *d = NULL;
	uint64_t f;

	if (ifindex <= 0)
		return NULL;
	if (lo && lo->ifindex == ifindex) {
		dev_hold(lo);
		return lo;
	}
	spin_lock_irqsave(&net_registry_lock, &f);
	for (int i = 0; i < NET_MAX_DEVICES; i++) {
		if (net_devices[i] && net_devices[i]->ifindex == ifindex) {
			d = net_devices[i];
			dev_hold(d);
			break;
		}
	}
	spin_unlock_irqrestore(&net_registry_lock, f);
	return d;
}

net_device_t *dev_get_by_name(const char *name)
{
	net_device_t *lo = net_get_loopback(), *d = NULL;
	uint64_t f;

	if (!name || !name[0])
		return NULL;
	if (lo && name_eq(lo->name, name)) {
		dev_hold(lo);
		return lo;
	}
	spin_lock_irqsave(&net_registry_lock, &f);
	for (int i = 0; i < NET_MAX_DEVICES; i++) {
		if (net_devices[i] && name_eq(net_devices[i]->ifname, name)) {
			d = net_devices[i];
			dev_hold(d);
			break;
		}
	}
	spin_unlock_irqrestore(&net_registry_lock, f);
	return d;
}

net_device_t *dev_get_next(int ifindex)
{
	net_device_t *lo = net_get_loopback(), *best = NULL;
	uint64_t f;

	if (lo && lo->ifindex > ifindex)
		best = lo;
	spin_lock_irqsave(&net_registry_lock, &f);
	for (int i = 0; i < NET_MAX_DEVICES; i++) {
		net_device_t *d = net_devices[i];

		if (d && d->ifindex > ifindex &&
		    (!best || d->ifindex < best->ifindex))
			best = d;
	}
	if (best)
		dev_hold(best);
	spin_unlock_irqrestore(&net_registry_lock, f);
	return best;
}

// Called from acpi_poweroff() before writing SLP_TYP|SLP_EN.  Each NIC
// driver may register a shutdown() callback that masks its interrupts,
// stops bus-master DMA, and clears any Wake-on-LAN enables.  Skipping
// this leaves PME# / WUC asserted on PCH-LAN integrated NICs (notably
// the I219 LOM on Lenovo business laptops), which causes the chipset
// to refuse the S5 transition: screen goes black and fans stop, but
// the power rail stays hot until the user presses the power button.
void net_quiesce_for_poweroff(void)
{
	// No locking -- by the time we get here the acpi_poweroff() caller
	// is about to mask interrupts, and this has to run even if the
	// registry lock is held by some stuck path.
	for (int i = 0; i < net_device_num; i++) {
		net_device_t *d = net_devices[i];
		if (d && d->shutdown) {
			d->shutdown(d);
		}
	}
}

// ============================================================================
// Transmit
// ============================================================================

/* Devices with frames to send, per CPU, linked through txq.sched_next.
 * Only the owning CPU touches its list, with interrupts disabled. */
static net_device_t *tx_list[MAX_CPUS];

static volatile uint64_t st_tx_deferred; // frames queued for NET_TX
static volatile uint64_t st_tx_direct_runs;

static inline uint32_t txq_state(const net_device_t *dev)
{
	return __atomic_load_n(&dev->txq.state, __ATOMIC_ACQUIRE);
}

void netif_schedule(net_device_t *dev)
{
	uint64_t f;
	uint32_t cpu;

	if (__atomic_fetch_or(&dev->txq.state, TXQ_SCHED, __ATOMIC_ACQ_REL) &
	    TXQ_SCHED)
		return;
	f = local_irq_save();
	cpu = dev_cpu_id();
	dev->txq.sched_next = tx_list[cpu];
	tx_list[cpu] = dev;
	local_irq_restore(f);
	softirq_raise(SOFTIRQ_NET_TX);
}

void netif_stop_queue(net_device_t *dev)
{
	__atomic_fetch_or(&dev->txq.state, TXQ_XOFF, __ATOMIC_ACQ_REL);
}

void netif_wake_queue(net_device_t *dev)
{
	if (__atomic_fetch_and(&dev->txq.state, ~TXQ_XOFF, __ATOMIC_ACQ_REL) &
	    TXQ_XOFF)
		netif_schedule(dev);
}

int netif_queue_stopped(const net_device_t *dev)
{
	return (txq_state(dev) & TXQ_XOFF) != 0;
}

/* Hand one frame to the driver.  NETDEV_TX_OK: the driver took it (and the
 * skb is gone); NETDEV_TX_BUSY: refused, the skb is still the caller's. */
static int dev_hard_xmit(net_device_t *dev, sk_buff_t *skb)
{
	if (dev->xmit) {
		int rc = dev->xmit(skb, dev);

		return rc == NETDEV_TX_BUSY ? NETDEV_TX_BUSY : NETDEV_TX_OK;
	}
	if (!dev->send || skb->len == 0 || skb->len > 0xFFFFu) {
		dev->tx_dropped++;
		skb_put(skb);
		return NETDEV_TX_OK;
	}
	if (dev->send(dev, skb->data, (uint16_t)skb->len) < 0)
		return NETDEV_TX_BUSY;
	skb_put(skb);
	return NETDEV_TX_OK;
}

static void txq_drop_all(net_device_t *dev)
{
	sk_buff_t *skb;
	uint32_t n = 0;

	skb = skb_queue_take_all(&dev->txq.q, &n);
	dev->tx_dropped += n;
	while (skb) {
		sk_buff_t *next = skb->next;

		skb->next = skb->prev = NULL;
		skb_put(skb);
		skb = next;
	}
}

/* Retry budget of one busy episode before the retries move to the tick. */
#define TX_BUSY_FAST_RETRIES 64

/* Hand queued frames to the driver, in order, as the only CPU doing so for
 * this device.  Returns with the queue empty, stopped, refused (retry
 * scheduled) or the quota used up (NET_TX scheduled).  One quota per call:
 * a sender whose frames keep being joined by other CPUs' hands the rest to
 * the NET_TX softirq instead of transmitting for everybody indefinitely. */
static void qdisc_run(net_device_t *dev)
{
	struct netdev_queue *txq = &dev->txq;
	int quota = NETDEV_TX_WEIGHT;

	for (;;) {
		int busy = 0;
		uint64_t now = timer_ticks();

		if (__atomic_fetch_or(&txq->state, TXQ_RUNNING,
				      __ATOMIC_ACQ_REL) &
		    TXQ_RUNNING)
			return; // another CPU runs it and will see our frames
		while (quota > 0 && !(txq_state(dev) & TXQ_XOFF)) {
			sk_buff_t *skb;
			int rc;

			if (!(__atomic_load_n(&dev->flags, __ATOMIC_ACQUIRE) &
			      IFF_UP)) {
				txq_drop_all(dev); // taken down meanwhile
				break;
			}
			skb = skb_dequeue(&txq->q);
			if (!skb)
				break;
			rc = dev_hard_xmit(dev, skb);
			quota--;
			if (rc == NETDEV_TX_OK) {
				txq->trans_start = now;
				txq->busy_since = 0;
				txq->busy_retries = 0;
				__atomic_fetch_and(&txq->state, ~TXQ_STUCK,
						   __ATOMIC_ACQ_REL);
				continue;
			}
			if (txq_state(dev) & TXQ_STUCK) {
				// one attempt per frame while stuck
				dev->tx_dropped++;
				skb_put(skb);
				continue;
			}
			skb_queue_head(&txq->q, skb);
			txq->requeues++;
			if (!txq->busy_since) {
				txq->busy_since = now ? now : 1;
			} else if (now - txq->busy_since >=
				   net_ms_to_ticks(NETDEV_TX_STUCK_MS)) {
				__atomic_fetch_or(&txq->state, TXQ_STUCK,
						  __ATOMIC_ACQ_REL);
				txq_drop_all(dev);
				txq->busy_since = 0;
				txq->busy_retries = 0;
				break;
			}
			busy = 1;
			break;
		}
		__atomic_fetch_and(&txq->state, ~TXQ_RUNNING, __ATOMIC_ACQ_REL);
		if (busy) {
			if (txq->busy_retries < TX_BUSY_FAST_RETRIES) {
				txq->busy_retries++;
				netif_schedule(dev);
			} else {
				net_timer_mod(&txq->retry, timer_ticks() + 1);
			}
			return;
		}
		if (skb_queue_empty(&txq->q) || (txq_state(dev) & TXQ_XOFF))
			return;
		if (quota <= 0) {
			netif_schedule(dev);
			return;
		}
		/* Frames were queued after our last dequeue found the queue
		 * empty and before RUNNING was cleared: their senders saw it
		 * running, so they are ours. */
	}
}

static void dev_tx_retry(net_timer_t *t)
{
	net_device_t *dev = (net_device_t *)((char *)t -
					     __builtin_offsetof(net_device_t,
								txq.retry));

	if (!skb_queue_empty(&dev->txq.q))
		netif_schedule(dev);
}

/* Make `skb' something the device can take: linear unless it declares
 * the scatter-gather features for what the skb has, the checksum
 * finished unless it offloads it.  0, or -ENOMEM (the caller drops). */
static int validate_xmit_skb(net_device_t *dev, sk_buff_t *skb)
{
	uint64_t features = dev->send && !dev->xmit ? 0 : dev->features;

	if (skb_is_nonlinear(skb) &&
	    ((skb_has_frag_list(skb) && !(features & NETIF_F_FRAGLIST)) ||
	     (skb_shinfo(skb)->nr_frags && !(features & NETIF_F_SG))) &&
	    __skb_linearize(skb))
		return -ENOMEM;
	if (skb->ip_summed == CHECKSUM_PARTIAL &&
	    !(features & (NETIF_F_IP_CSUM | NETIF_F_HW_CSUM)) &&
	    skb_checksum_help(skb))
		return -ENOMEM;
	return 0;
}

int dev_queue_xmit(sk_buff_t *skb)
{
	net_device_t *dev;
	struct netdev_queue *txq;
	uint64_t f;

	if (!skb)
		return NET_XMIT_DROP;
	dev = skb->dev;
	BUG_ON(dev == NULL);
	if (validate_xmit_skb(dev, skb)) {
		dev->tx_dropped++;
		skb_put(skb);
		return NET_XMIT_DROP;
	}
	if (!dev->core_ready) {
		/* A device the core was never told about: send in place,
		 * as before the core existed. */
		int rc = dev->send ? dev->send(dev, skb->data,
					       (uint16_t)skb->len) :
				     -1;
		skb_put(skb);
		return rc < 0 ? NET_XMIT_DROP : NET_XMIT_SUCCESS;
	}
	if ((dev->flags & (IFF_UP | IFF_RUNNING)) != (IFF_UP | IFF_RUNNING)) {
		dev->tx_dropped++;
		skb_put(skb);
		return NET_XMIT_DROP;
	}
	/* Packet sockets see what is sent (PACKET_OUTGOING); one load when
	 * there are none. */
	if (__atomic_load_n(&packet_sockets_active, __ATOMIC_RELAXED))
		packet_xmit_tap(skb);
	if (dev->priv_flags & IFF_NO_QUEUE) {
		if (dev_hard_xmit(dev, skb) == NETDEV_TX_BUSY) {
			dev->tx_dropped++;
			skb_put(skb);
			return NET_XMIT_DROP;
		}
		return NET_XMIT_SUCCESS;
	}
	txq = &dev->txq;
	spin_lock_irqsave(&txq->q.lock, &f);
	if (txq->q.len >= dev->tx_queue_len) {
		spin_unlock_irqrestore(&txq->q.lock, f);
		dev->tx_dropped++;
		skb_put(skb);
		return NET_XMIT_DROP;
	}
	__skb_queue_tail(&txq->q, skb);
	spin_unlock_irqrestore(&txq->q.lock, f);

	if (!irqs_disabled()) {
		/* No interrupts-off lock is held (they all disable
		 * interrupts): hand the frames over now. */
		st_tx_direct_runs++;
		qdisc_run(dev);
	} else {
		st_tx_deferred++;
		netif_schedule(dev);
	}
	return NET_XMIT_SUCCESS;
}

/* The NET_TX softirq: run every device on this CPU's transmit list. */
static void net_tx_action(void)
{
	net_device_t *list;
	uint64_t f;

	f = local_irq_save();
	list = tx_list[dev_cpu_id()];
	tx_list[dev_cpu_id()] = NULL;
	local_irq_restore(f);
	while (list) {
		net_device_t *dev = list;

		list = dev->txq.sched_next;
		dev->txq.sched_next = NULL;
		__atomic_fetch_and(&dev->txq.state, ~TXQ_SCHED,
				   __ATOMIC_ACQ_REL);
		qdisc_run(dev);
	}
}

void net_tx_flush_local(void)
{
	if (irqs_disabled())
		return;
	if (!__atomic_load_n(&tx_list[dev_cpu_id()], __ATOMIC_ACQUIRE))
		return;
	net_tx_action();
}

void dev_core_init_subsys(void)
{
	softirq_register(SOFTIRQ_NET_TX, net_tx_action);
}

// ============================================================================
// Link state
// ============================================================================

static volatile int linkwatch_pending;

static void linkwatch_fire(net_device_t *dev)
{
	__atomic_store_n(&dev->link_events, 1, __ATOMIC_RELEASE);
	__atomic_store_n(&linkwatch_pending, 1, __ATOMIC_RELEASE);
	net_housekeeping_kick();
}

void netif_carrier_on(net_device_t *dev)
{
	if (!(__atomic_fetch_or(&dev->flags, IFF_RUNNING, __ATOMIC_ACQ_REL) &
	      IFF_RUNNING)) {
		__atomic_fetch_add(&dev->carrier_up_count, 1, __ATOMIC_RELAXED);
		linkwatch_fire(dev);
		if (!skb_queue_empty(&dev->txq.q))
			netif_schedule(dev);
	}
}

void netif_carrier_off(net_device_t *dev)
{
	if (__atomic_fetch_and(&dev->flags, ~IFF_RUNNING, __ATOMIC_ACQ_REL) &
	    IFF_RUNNING) {
		__atomic_fetch_add(&dev->carrier_down_count, 1,
				   __ATOMIC_RELAXED);
		/* Without a carrier nothing queued will go out: drop it, as
		 * the queue would be dropped on its way to the driver. */
		txq_drop_all(dev);
		linkwatch_fire(dev);
	}
}

int netif_carrier_ok(const net_device_t *dev)
{
	return (__atomic_load_n(&dev->flags, __ATOMIC_ACQUIRE) &
		IFF_RUNNING) != 0;
}

void netif_dormant_on(net_device_t *dev)
{
	if (!__atomic_exchange_n(&dev->dormant, 1, __ATOMIC_ACQ_REL))
		linkwatch_fire(dev);
}

void netif_dormant_off(net_device_t *dev)
{
	if (__atomic_exchange_n(&dev->dormant, 0, __ATOMIC_ACQ_REL))
		linkwatch_fire(dev);
}

/* RFC 2863 from what the driver reports: no carrier is DOWN, a dormant
 * link DORMANT, otherwise UP. */
static uint8_t dev_default_operstate(const net_device_t *dev)
{
	if (!netif_carrier_ok(dev))
		return IF_OPER_DOWN;
	if (netif_dormant(dev))
		return IF_OPER_DORMANT;
	return IF_OPER_UP;
}

/* The state from the driver's report, limited by the link mode: with
 * IF_LINK_MODE_DORMANT a link coming up stays DORMANT until user space
 * says UP (dev_set_operstate_request) -- and a state user space set is
 * kept while the driver's report does not change. */
void dev_update_operstate(net_device_t *dev)
{
	uint8_t op = dev_default_operstate(dev);

	if (dev == net_get_loopback())
		return; // UNKNOWN, as the loopback device always is
	if (op == __atomic_load_n(&dev->operstate, __ATOMIC_ACQUIRE))
		return;
	if (op == IF_OPER_UP) {
		if (dev->link_mode == IF_LINK_MODE_DORMANT)
			op = IF_OPER_DORMANT;
		else if (dev->link_mode == IF_LINK_MODE_TESTING)
			op = IF_OPER_TESTING;
	}
	__atomic_store_n(&dev->operstate, op, __ATOMIC_RELEASE);
}

int dev_set_operstate_request(net_device_t *dev, uint8_t transition)
{
	uint8_t cur = __atomic_load_n(&dev->operstate, __ATOMIC_ACQUIRE);
	uint8_t op = cur;

	switch (transition) {
	case IF_OPER_UP:
		if ((cur == IF_OPER_DORMANT || cur == IF_OPER_TESTING ||
		     cur == IF_OPER_UNKNOWN) &&
		    !netif_dormant(dev))
			op = IF_OPER_UP;
		break;
	case IF_OPER_TESTING:
	case IF_OPER_DORMANT:
		if (netif_oper_up(dev))
			op = transition;
		break;
	default:
		break;
	}
	if (op == cur)
		return 0;
	__atomic_store_n(&dev->operstate, op, __ATOMIC_RELEASE);
	netdev_state_change(dev);
	return 1;
}

int dev_set_link_mode(net_device_t *dev, uint8_t mode)
{
	if (mode > IF_LINK_MODE_TESTING)
		return 0;
	if (dev->link_mode == mode)
		return 0;
	dev->link_mode = mode;
	return 1;
}

void netdev_state_change(net_device_t *dev)
{
	if (dev->reg_state == NETREG_REGISTERED || dev == net_get_loopback())
		call_netdevice_notifiers(NETDEV_CHANGE, dev);
}

unsigned int dev_get_flags(const net_device_t *dev)
{
	unsigned int f = __atomic_load_n(&dev->flags, __ATOMIC_ACQUIRE);
	unsigned int out;

	if (!dev->core_ready)
		return (f & ~(unsigned int)IFF_RUNNING) | IFF_UP | IFF_RUNNING |
		       IFF_LOWER_UP;
	out = f & (IFF_UP | IFF_BROADCAST | IFF_DEBUG | IFF_LOOPBACK |
		   IFF_POINTOPOINT | IFF_NOTRAILERS | IFF_NOARP | IFF_PROMISC |
		   IFF_ALLMULTI | IFF_MULTICAST);
	if (dev == net_get_loopback())
		out |= IFF_LOOPBACK;
	if (f & IFF_UP) {
		if (netif_oper_up(dev))
			out |= IFF_RUNNING;
		if (f & IFF_RUNNING)
			out |= IFF_LOWER_UP;
		if (netif_dormant(dev) || __atomic_load_n(&dev->operstate,
							  __ATOMIC_ACQUIRE) ==
						  IF_OPER_DORMANT)
			out |= IFF_DORMANT;
	}
	return out;
}

int (*volatile netdev_wireless_pre_up)(net_device_t *dev);

int dev_change_flags(net_device_t *dev, uint32_t flags)
{
	uint32_t old;

	if (!dev || !dev->core_ready)
		return -1;
	if (flags & IFF_UP) {
		if (netif_running(dev))
			return 0;
		if (dev->reg_state == NETREG_UNREGISTERING)
			return -ENODEV;
		if (dev->ieee80211_ptr) {
			int (*pre_up)(net_device_t *) = __atomic_load_n(
				&netdev_wireless_pre_up, __ATOMIC_ACQUIRE);
			int rc = pre_up ? pre_up(dev) : 0;

			if (rc < 0)
				return rc;
		}
		if (dev->open) {
			int rc = dev->open(dev);

			if (rc < 0)
				return rc;
		}
		old = __atomic_fetch_or(&dev->flags, IFF_UP, __ATOMIC_ACQ_REL);
		if (!(old & IFF_UP)) {
			dev_update_operstate(dev);
			call_netdevice_notifiers(NETDEV_UP, dev);
			if (!skb_queue_empty(&dev->txq.q))
				netif_schedule(dev);
		}
		return 0;
	}
	if (!netif_running(dev))
		return 0;
	call_netdevice_notifiers(NETDEV_GOING_DOWN, dev);
	old = __atomic_fetch_and(&dev->flags, ~IFF_UP, __ATOMIC_ACQ_REL);
	if (old & IFF_UP) {
		/* Down: nothing more is sent or received; what waits to be
		 * sent is dropped, and the neighbours and routes learned
		 * through the device are forgotten (the notifiers).  The
		 * driver stops once no CPU is in its transmit. */
		txq_drop_all(dev);
		if (dev->stop) {
			while (__atomic_load_n(&dev->txq.state,
					       __ATOMIC_ACQUIRE) &
			       TXQ_RUNNING) {
				if (irqs_enabled())
					sched_yield_in_kernel();
				else
					__asm__ volatile("pause" ::: "memory");
			}
			(void)dev->stop(dev);
		}
		call_netdevice_notifiers(NETDEV_DOWN, dev);
	}
	return 0;
}

int dev_change_flags_full(net_device_t *dev, unsigned int flags)
{
	unsigned int cur = __atomic_load_n(&dev->flags, __ATOMIC_ACQUIRE);
	int rc = 0;

	if ((flags ^ cur) & IFF_UP) {
		rc = dev_change_flags(dev, flags & IFF_UP);
		if (rc < 0)
			return rc;
	}
	/* The user's own promiscuous / all-multicast request counts as one
	 * user of each (dev->gflags remembers it), beside those of packet
	 * sockets. */
	{
		int want = !!(flags & IFF_PROMISC);
		int had = !!(dev->gflags & DEV_GFLAG_PROMISC);

		if (want != had && !dev_set_promiscuity(dev, want ? 1 : -1))
			dev->gflags ^= DEV_GFLAG_PROMISC;
		want = !!(flags & IFF_ALLMULTI);
		had = !!(dev->gflags & DEV_GFLAG_ALLMULTI);
		if (want != had && !dev_set_allmulti(dev, want ? 1 : -1))
			dev->gflags ^= DEV_GFLAG_ALLMULTI;
	}
	(void)cur;
	return 0;
}

static int dev_counted_flag(net_device_t *dev, int *count, uint32_t flag,
			    int inc)
{
	uint64_t f;
	int before, after;

	spin_lock_irqsave(&dev->mc.lock, &f);
	before = *count;
	after = before + inc;
	if (after < 0) {
		spin_unlock_irqrestore(&dev->mc.lock, f);
		return -EINVAL;
	}
	*count = after;
	if (!before && after)
		__atomic_fetch_or(&dev->flags, flag, __ATOMIC_ACQ_REL);
	else if (before && !after)
		__atomic_fetch_and(&dev->flags, ~flag, __ATOMIC_ACQ_REL);
	spin_unlock_irqrestore(&dev->mc.lock, f);
	if (!before != !after)
		dev_set_rx_mode(dev);
	return 0;
}

int dev_set_promiscuity(net_device_t *dev, int inc)
{
	if (!dev || !dev->core_ready)
		return -ENODEV;
	return dev_counted_flag(dev, &dev->promiscuity, IFF_PROMISC, inc);
}

int dev_set_allmulti(net_device_t *dev, int inc)
{
	if (!dev || !dev->core_ready)
		return -ENODEV;
	return dev_counted_flag(dev, &dev->allmulti, IFF_ALLMULTI, inc);
}

int dev_set_mtu(net_device_t *dev, int mtu)
{
	int lo = dev->min_mtu ? dev->min_mtu : 68;
	int hi = dev->max_mtu ? dev->max_mtu : 65535;

	if (dev == net_get_loopback())
		lo = 68, hi = 65535;
	if (mtu < lo || mtu > hi || mtu > 65535)
		return -EINVAL;
	if (dev->mtu == (uint16_t)mtu)
		return 0;
	dev->mtu = (uint16_t)mtu;
	// every route's MTU is looked up again
	call_netdevice_notifiers(NETDEV_CHANGEMTU, dev);
	return 0;
}

int dev_set_mac_address(net_device_t *dev, const uint8_t *addr)
{
	int rc;

	if (!dev->set_mac_address)
		return -EOPNOTSUPP;
	if (addr[0] & 0x01)
		return -EADDRNOTAVAIL; // a group address
	if (netif_running(dev) && !(dev->priv_flags & IFF_LIVE_ADDR_CHANGE))
		return -EBUSY;
	rc = dev->set_mac_address(dev, addr);
	if (rc < 0)
		return rc;
	call_netdevice_notifiers(NETDEV_CHANGEHWADDR, dev);
	return 0;
}

int dev_set_tx_queue_len(net_device_t *dev, uint32_t len)
{
	if (len == 0 || len > 100000)
		return -EINVAL;
	if (dev->tx_queue_len == len)
		return 0;
	dev->tx_queue_len = len;
	call_netdevice_notifiers(NETDEV_CHANGEINFO, dev);
	return 0;
}

void linkwatch_run(void)
{
	net_device_t *lo = net_get_loopback();

	if (!__atomic_exchange_n(&linkwatch_pending, 0, __ATOMIC_ACQ_REL))
		return;
	if (lo && __atomic_exchange_n(&lo->link_events, 0, __ATOMIC_ACQ_REL))
		call_netdevice_notifiers(NETDEV_CHANGE, lo);
	for (int i = 0; i < net_device_count(); i++) {
		net_device_t *dev = dev_get_slot(i);

		if (!dev)
			continue;
		if (dev->reg_state == NETREG_REGISTERED &&
		    __atomic_exchange_n(&dev->link_events, 0,
					__ATOMIC_ACQ_REL)) {
			dev_update_operstate(dev);
			call_netdevice_notifiers(NETDEV_CHANGE, dev);
		}
		dev_put(dev);
	}
}

// ============================================================================
// Watchdog
// ============================================================================

void dev_watchdog_run(void)
{
	uint64_t now = timer_ticks();

	for (int i = 0; i < net_device_count(); i++) {
		/* Held for the callbacks: an unregistration waits for it. */
		net_device_t *d = dev_get_slot(i);
		struct netdev_queue *txq;

		if (!d)
			continue;
		if (d->reg_state != NETREG_REGISTERED)
			goto next;
		/* The driver's link supervision first, as it always ran. */
		if (d->watchdog)
			d->watchdog(d);
		if (!d->core_ready || !netif_carrier_ok(d))
			goto next;
		txq = &d->txq;
		if (skb_queue_empty(&txq->q))
			goto next;
		if (!(txq_state(d) & TXQ_XOFF) && !txq->busy_since)
			goto next;
		if (now - txq->trans_start <
		    net_ms_to_ticks(d->watchdog_timeo_ms))
			goto next;
		txq->timeouts++;
		txq->trans_start = now;
		if (d->tx_timeout)
			d->tx_timeout(d);
		netif_schedule(d);
next:
		dev_put(d);
	}
}

// ============================================================================
// Multicast list
// ============================================================================

static int mac_eq(const uint8_t *a, const uint8_t *b)
{
	for (int i = 0; i < 6; i++)
		if (a[i] != b[i])
			return 0;
	return 1;
}

void dev_set_rx_mode(net_device_t *dev)
{
	if (dev && dev->set_rx_mode)
		dev->set_rx_mode(dev);
}

int __dev_mc_add(net_device_t *dev, const uint8_t addr[6])
{
	int changed = 0, found = 0;
	uint64_t f;

	if (!dev || !dev->core_ready)
		return -1;
	spin_lock_irqsave(&dev->mc.lock, &f);
	for (uint32_t i = 0; i < dev->mc.count; i++) {
		if (mac_eq(dev->mc.a[i].addr, addr)) {
			dev->mc.a[i].users++;
			found = 1;
			break;
		}
	}
	if (!found) {
		if (dev->mc.count < NETDEV_MC_MAX) {
			struct netdev_hw_addr *a = &dev->mc.a[dev->mc.count++];

			for (int i = 0; i < 6; i++)
				a->addr[i] = addr[i];
			a->users = 1;
		} else {
			dev->mc.overflow++;
		}
		changed = 1;
	}
	spin_unlock_irqrestore(&dev->mc.lock, f);
	return changed;
}

int __dev_mc_del(net_device_t *dev, const uint8_t addr[6])
{
	int changed = 0, found = 0;
	uint64_t f;

	if (!dev || !dev->core_ready)
		return -1;
	spin_lock_irqsave(&dev->mc.lock, &f);
	for (uint32_t i = 0; i < dev->mc.count; i++) {
		if (!mac_eq(dev->mc.a[i].addr, addr))
			continue;
		found = 1;
		if (--dev->mc.a[i].users == 0) {
			dev->mc.a[i] = dev->mc.a[dev->mc.count - 1];
			dev->mc.count--;
			changed = 1;
		}
		break;
	}
	if (!found && dev->mc.overflow) {
		dev->mc.overflow--;
		found = 1;
		changed = !dev->mc.overflow;
	}
	spin_unlock_irqrestore(&dev->mc.lock, f);
	return found ? changed : -1;
}

int dev_mc_add(net_device_t *dev, const uint8_t addr[6])
{
	int rc = __dev_mc_add(dev, addr);

	if (rc > 0)
		dev_set_rx_mode(dev);
	return rc < 0 ? -1 : 0;
}

int dev_mc_del(net_device_t *dev, const uint8_t addr[6])
{
	int rc = __dev_mc_del(dev, addr);

	if (rc > 0)
		dev_set_rx_mode(dev);
	return rc < 0 ? -1 : 0;
}

int dev_mc_snapshot(net_device_t *dev, uint8_t (*out)[6], int max, int *all)
{
	int n = 0;
	uint64_t f;

	spin_lock_irqsave(&dev->mc.lock, &f);
	for (uint32_t i = 0; i < dev->mc.count && n < max; i++, n++)
		for (int j = 0; j < 6; j++)
			out[n][j] = dev->mc.a[i].addr[j];
	if (all)
		*all = dev->mc.overflow != 0 || (int)dev->mc.count > max;
	spin_unlock_irqrestore(&dev->mc.lock, f);
	return n;
}

// ============================================================================
// Statistics
// ============================================================================

void dev_get_stats64(net_device_t *dev, struct net_device_stats64 *s)
{
	mm_memset(s, 0, sizeof(*s));
	s->rx_packets = dev->rx_packets;
	s->tx_packets = dev->tx_packets;
	s->rx_bytes = dev->rx_bytes;
	s->tx_bytes = dev->tx_bytes;
	s->rx_errors = dev->rx_errors;
	s->tx_errors = dev->tx_errors;
	s->rx_dropped = dev->rx_dropped + dev->rx_backlog_drops;
	s->tx_dropped = dev->tx_dropped;
	s->multicast = dev->multicast;
	s->tx_timeouts = dev->txq.timeouts;
	s->tx_requeues = dev->txq.requeues;
	s->rx_backlog_drops = dev->rx_backlog_drops;
	if (dev->get_stats64)
		dev->get_stats64(dev, s);
}

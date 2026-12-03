/* LikeOS wireless compat layer -- timer_list on the network timer wheel
 * (see wl/jiffies.h).
 *
 * A timer's deadline is kept in jiffies (milliseconds); arming converts
 * the distance from now into ticks of the wheel (the scheduler tick,
 * calibrated at boot), rounded up, so a timer never fires early.  The
 * wheel's callback is a trampoline that calls the driver's function.
 * The wheel serialises arming against expiry with its own lock; the
 * net_timer calls here are the whole of the synchronisation.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include <wl/compat.h>

/* The timer whose callback each CPU runs (the callback may free its own
 * timer: nothing of the timer is touched once it returned). */
#define WL_TRUN 64
static struct timer_list *volatile wl_trun[WL_TRUN];

void wl_timer_trampoline(net_timer_t *nt)
{
	struct timer_list *t = container_of(nt, struct timer_list, nt);
	unsigned int cpu = (unsigned int)raw_smp_processor_id() % WL_TRUN;
	struct timer_list *prev = wl_trun[cpu];

	__atomic_store_n(&wl_trun[cpu], t, __ATOMIC_RELEASE);
	t->function(t);
	__atomic_store_n(&wl_trun[cpu], prev, __ATOMIC_RELEASE);
}

/* Whether this CPU runs the callback of `t' (a call from the callback
 * itself: waiting for it would never end). */
static bool wl_timer_running_here(const struct timer_list *t)
{
	unsigned int me = (unsigned int)raw_smp_processor_id() % WL_TRUN;

	return __atomic_load_n(&wl_trun[me], __ATOMIC_ACQUIRE) == t;
}

/* Whether the callback of `t' runs on another CPU. */
static bool wl_timer_running_elsewhere(const struct timer_list *t)
{
	unsigned int me = (unsigned int)raw_smp_processor_id() % WL_TRUN;

	for (unsigned int i = 0; i < WL_TRUN; i++)
		if (i != me && __atomic_load_n(&wl_trun[i], __ATOMIC_ACQUIRE) == t)
			return true;
	return false;
}

void wl_timer_setup(struct timer_list *t, void (*fn)(struct timer_list *),
		    unsigned int flags)
{
	net_timer_setup(&t->nt, wl_timer_trampoline);
	t->function = fn;
	t->flags = flags;
	t->expires = 0;
	t->shutdown = 0;
}

/* The wheel tick for a deadline of `expires' jiffies. */
static u64 wl_timer_tick_for(unsigned long expires)
{
	long delta = (long)(expires - jiffies);

	if (delta <= 0)
		return timer_ticks();
	return timer_ticks() + timer_ms_to_ticks((u64)delta);
}

static void wl_timer_ensure(struct timer_list *t)
{
	/* A DEFINE_TIMER initialiser leaves the wheel linkage zeroed and
	 * names the trampoline already; nothing else to do.  A timer that
	 * was never set up is a driver bug. */
	WARN_ON_ONCE(t->nt.fn != wl_timer_trampoline);
}

/* Serialises arming against timer_shutdown (a timer must not be armed
 * after its shutdown returned).  Hashed by the timer's address; leaf
 * locks above the wheel's own. */
#define WL_TLOCKS 16
static spinlock_t wl_tlocks[WL_TLOCKS] = {
	[0 ... WL_TLOCKS - 1] = SPINLOCK_INIT("wl_timer")
};

static spinlock_t *wl_tlock(const struct timer_list *t)
{
	return &wl_tlocks[hash_ptr(t, 4)];
}

int mod_timer(struct timer_list *t, unsigned long expires)
{
	spinlock_t *l = wl_tlock(t);
	unsigned long flags;
	int ret = 0;

	wl_timer_ensure(t);
	spin_lock_irqsave(l, flags);
	if (!t->shutdown) {
		t->expires = expires;
		ret = net_timer_mod(&t->nt, wl_timer_tick_for(expires));
	}
	spin_unlock_irqrestore(l, flags);
	return ret;
}

int mod_timer_pending(struct timer_list *t, unsigned long expires)
{
	if (!timer_pending(t))
		return 0;
	return mod_timer(t, expires);
}

int timer_reduce(struct timer_list *t, unsigned long expires)
{
	if (timer_pending(t) && !time_before(expires, t->expires))
		return 1;
	return mod_timer(t, expires);
}

void add_timer(struct timer_list *t)
{
	WARN_ON_ONCE(timer_pending(t));
	mod_timer(t, t->expires);
}

int timer_delete(struct timer_list *t)
{
	return net_timer_del(&t->nt);
}

/* Not pending and not running on return, as the conventional call
 * guarantees: a callback running meanwhile may re-arm its own timer
 * (periodic timers do), and that arming is taken off again once the
 * callback has returned -- otherwise the timer fires after the caller
 * freed what it uses.  It waits by spinning, never by sleeping: drivers
 * call it under spinlocks and with interrupts disabled (ath9k's power
 * save wake-up does, under its irqsave lock); only hard interrupt
 * context (for a timer that is not irq-safe) and the timer's own
 * callback are excluded. */
int timer_delete_sync(struct timer_list *t)
{
	int ret = 0;

	WARN_ON_ONCE(in_hardirq() && !(t->flags & TIMER_IRQSAFE));
	/* from its own callback: the arming goes, nothing is waited for */
	if (WARN_ON_ONCE(wl_timer_running_here(t)))
		return net_timer_del(&t->nt);
	if (!irqs_disabled()) {
		do
			ret |= net_timer_del_sync(&t->nt);
		while (timer_pending(t));
		return ret;
	}
	/* interrupts off: the callback cannot run on this CPU meanwhile;
	 * one running on another CPU is waited for */
	do {
		ret |= net_timer_del(&t->nt);
		while (wl_timer_running_elsewhere(t))
			cpu_relax();
	} while (timer_pending(t));
	return ret;
}

int timer_shutdown(struct timer_list *t)
{
	spinlock_t *l = wl_tlock(t);
	unsigned long flags;
	int ret;

	spin_lock_irqsave(l, flags);
	t->shutdown = 1;
	ret = net_timer_del(&t->nt);
	spin_unlock_irqrestore(l, flags);
	return ret;
}

int timer_shutdown_sync(struct timer_list *t)
{
	int ret;

	/* (spins as timer_delete_sync does: atomic callers allowed) */
	WARN_ON_ONCE(in_hardirq() && !(t->flags & TIMER_IRQSAFE));
	ret = timer_shutdown(t);
	if (WARN_ON_ONCE(wl_timer_running_here(t)))
		return ret;
	/* A callback running now cannot re-arm it any more (mod_timer sees
	 * the flag under the lock): wait for it. */
	if (!irqs_disabled())
		return net_timer_del_sync(&t->nt) | ret;
	ret |= net_timer_del(&t->nt);
	while (wl_timer_running_elsewhere(t))
		cpu_relax();
	return ret;
}

/* LikeOS wireless compat layer -- the conventional hrtimer interface for
 * drivers whose timers need no better than millisecond resolution (beacon
 * and slot timers of the simulated radio).  It is built on timer_list, so
 * the callbacks run in the timer softirq (HRTIMER_MODE_*_SOFT semantics;
 * the _HARD modes behave the same); expiry times are on ktime_get().
 *
 * The kernel's own high-resolution timer (kernel/ke/hrtimer.h, hrtimer_t)
 * runs its callbacks in hard interrupt context with interrupts off and is
 * a different object: in a translation unit that includes this header the
 * conventional names (struct hrtimer, hrtimer_start(t, time, mode) ...)
 * mean the timers below.  No wireless file uses the kernel's timer itself.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef WL_HRTIMER_H
#define WL_HRTIMER_H

#include <wl/compat.h>
#include <wl/jiffies.h>
#include <wl/timer.h>

enum hrtimer_restart {
	HRTIMER_NORESTART,
	HRTIMER_RESTART,
};

enum hrtimer_mode {
	HRTIMER_MODE_ABS = 0x00,
	HRTIMER_MODE_REL = 0x01,
	HRTIMER_MODE_PINNED = 0x02,
	HRTIMER_MODE_SOFT = 0x04,
	HRTIMER_MODE_HARD = 0x08,
	HRTIMER_MODE_ABS_PINNED = HRTIMER_MODE_ABS | HRTIMER_MODE_PINNED,
	HRTIMER_MODE_REL_PINNED = HRTIMER_MODE_REL | HRTIMER_MODE_PINNED,
	HRTIMER_MODE_ABS_SOFT = HRTIMER_MODE_ABS | HRTIMER_MODE_SOFT,
	HRTIMER_MODE_REL_SOFT = HRTIMER_MODE_REL | HRTIMER_MODE_SOFT,
	HRTIMER_MODE_ABS_HARD = HRTIMER_MODE_ABS | HRTIMER_MODE_HARD,
	HRTIMER_MODE_REL_HARD = HRTIMER_MODE_REL | HRTIMER_MODE_HARD,
};

#ifndef CLOCK_MONOTONIC
#define CLOCK_MONOTONIC 1
#endif
#ifndef CLOCK_BOOTTIME
#define CLOCK_BOOTTIME 7
#endif

/* the conventional name of the object (see the comment at the top) */
#define hrtimer wl_hrtimer

struct wl_hrtimer {
	struct timer_list timer;
	enum hrtimer_restart (*function)(struct wl_hrtimer *t);
	ktime_t expires; /* absolute, ktime_get() clock */
	atomic_t active; /* armed or the callback is running */
	atomic_t cancelling; /* hrtimer_cancel(): the callback must not re-arm */
};

static inline void wl_hrtimer_arm(struct wl_hrtimer *t)
{
	s64 delta = t->expires - ktime_get();
	unsigned long j = 0;

	if (delta > 0)
		j = (unsigned long)((delta + NSEC_PER_MSEC - 1) / NSEC_PER_MSEC);
	atomic_set(&t->active, 1);
	mod_timer(&t->timer, jiffies + (j ? j : 1));
}

static inline void wl_hrtimer_fire(struct timer_list *tl)
{
	struct wl_hrtimer *t = container_of(tl, struct wl_hrtimer, timer);
	enum hrtimer_restart r = HRTIMER_NORESTART;

	if (t->function)
		r = t->function(t);
	if (r == HRTIMER_RESTART && !atomic_read(&t->cancelling))
		wl_hrtimer_arm(t);
	else if (!timer_pending(&t->timer))
		atomic_set(&t->active, 0);
}

static inline void wl_hrtimer_setup(struct wl_hrtimer *t,
				    enum hrtimer_restart (*fn)(struct wl_hrtimer *),
				    int clock, int mode)
{
	(void)clock;
	(void)mode;
	memset(t, 0, sizeof(*t));
	timer_setup(&t->timer, wl_hrtimer_fire, 0);
	t->function = fn;
}

static inline void wl_hrtimer_start(struct wl_hrtimer *t, ktime_t tim,
				    int mode)
{
	t->expires = (mode & HRTIMER_MODE_REL) ? ktime_get() + tim : tim;
	wl_hrtimer_arm(t);
}

/* 1 when it was armed or running; waits for a running callback */
static inline int wl_hrtimer_cancel(struct wl_hrtimer *t)
{
	int was = atomic_read(&t->active);

	atomic_set(&t->cancelling, 1);
	timer_delete_sync(&t->timer);
	timer_delete_sync(&t->timer); /* re-armed by the callback meanwhile */
	atomic_set(&t->active, 0);
	atomic_set(&t->cancelling, 0);
	return was;
}

static inline int wl_hrtimer_try_to_cancel(struct wl_hrtimer *t)
{
	int ret = timer_delete(&t->timer);

	if (ret)
		atomic_set(&t->active, 0);
	return ret;
}

static inline u64 wl_hrtimer_forward(struct wl_hrtimer *t, ktime_t now,
				     ktime_t interval)
{
	u64 n = 0;

	if (interval <= 0 || t->expires > now)
		return 0;
	n = (u64)((now - t->expires) / interval) + 1;
	t->expires += (ktime_t)n * interval;
	return n;
}

#define hrtimer_setup(t, fn, clock, mode) wl_hrtimer_setup((t), (fn), (clock), (mode))
#define hrtimer_start(t, tim, mode) wl_hrtimer_start((t), (tim), (mode))
#define hrtimer_cancel(t) wl_hrtimer_cancel(t)
#define hrtimer_try_to_cancel(t) wl_hrtimer_try_to_cancel(t)
#define hrtimer_active(t) (atomic_read(&(t)->active) != 0)
#define hrtimer_is_queued(t) timer_pending(&(t)->timer)
#define hrtimer_set_expires(t, tim) ((t)->expires = (tim))
#define hrtimer_get_expires(t) ((t)->expires)
#define hrtimer_forward(t, now, interval) wl_hrtimer_forward((t), (now), (interval))
#define hrtimer_forward_now(t, interval) wl_hrtimer_forward((t), ktime_get(), (interval))
#define hrtimer_cb_get_time(t) ktime_get()
#define hrtimer_update_function(t, fn) ((t)->function = (fn))

/* the callback of a timer whose real one is set later */
static inline enum hrtimer_restart hrtimer_dummy_timeout(struct wl_hrtimer *t)
{
	(void)t;
	return HRTIMER_NORESTART;
}

#endif /* WL_HRTIMER_H */

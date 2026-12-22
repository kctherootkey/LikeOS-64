// LikeOS -- high-resolution timers.
//
// The scheduler tick is periodic and coarse (100-200 Hz as calibrated), and
// every timed wait used to be rounded up to it.  That is fine for a shell
// and useless for a display refresh, a media pipeline or a runtime's timed
// waits, all of which want a callback within tens of microseconds of a
// nanosecond deadline.
//
// A timer here is a deadline on the monotonic nanosecond clock and a
// callback.  Each CPU keeps its own queue and its local timer, running
// one-shot, is armed for the earlier of its next tick and the head of that
// queue (lapic.c): a timer goes on the queue of the CPU that arms it and its
// callback runs there.  Until the local timers run one-shot -- and on a
// machine where they cannot -- one queue is served by an HPET comparator,
// or scanned from the periodic tick without one.  Callbacks run in
// interrupt context on the CPU that took the timer interrupt, with
// interrupts disabled: they may wake tasks (sched_claim_wake +
// sched_enqueue_ready, poll_notify_wq) and re-arm timers, and nothing else.
//
// Copyright (C) 2026 The LikeOS Project

#ifndef KERNEL_KE_HRTIMER_H
#define KERNEL_KE_HRTIMER_H

#include <kernel/uapi/types.h>

struct hrtimer;
typedef void (*hrtimer_fn_t)(struct hrtimer *t);

typedef struct hrtimer {
	uint64_t expires_ns; /* monotonic deadline */
	hrtimer_fn_t fn;
	void *arg;
	struct hrtimer *next; /* queue link, valid while armed */
	volatile int armed;
	int cpu; /* whose queue it is on, valid while armed */
} hrtimer_t;

/* Monotonic time in nanoseconds (the CLOCK_MONOTONIC the timers run on). */
uint64_t hrtimer_now_ns(void);

void hrtimer_init(hrtimer_t *t, hrtimer_fn_t fn, void *arg);
/* Arm for an absolute monotonic deadline.  Re-arming an armed timer moves
 * it.  A deadline already in the past fires at the next opportunity. */
void hrtimer_start(hrtimer_t *t, uint64_t abs_ns);
static inline void hrtimer_start_rel(hrtimer_t *t, uint64_t rel_ns)
{
	hrtimer_start(t, hrtimer_now_ns() + rel_ns);
}
/* Disarm.  Returns 1 if the timer was armed (and so its callback will not
 * run for that arming), 0 if it had already fired or was never started.
 * It does NOT wait for a callback that is already running, or about to
 * run, on another processor: the expiry path unlinks the timer before it
 * calls the callback without any lock held.  A caller that frees the
 * memory the callback uses must wait for it: hrtimer_cancel_sync(), or its own
 * means (a count or flag the callback drops as its last access). */
int hrtimer_cancel(hrtimer_t *t);
/* Disarm, and return only once the callback is not running anywhere: the
 * timer's memory (a stack frame, an object about to be freed) is the caller's
 * again.  Not from the callback itself or an interrupt, and not with a lock
 * held that the callback takes.  Returns 1 if the timer was armed. */
int hrtimer_cancel_sync(hrtimer_t *t);
static inline int hrtimer_is_armed(const hrtimer_t *t)
{
	return t->armed;
}

/* The precise end of a timed wait that parks the task some other way (a
 * futex, a poll): armed after the task has published TASK_BLOCKED, it wakes
 * the task at `abs_ns' as any waker would; disarmed when the wait is over.
 * The wait keeps its tick deadline as a backstop.  Without this a timeout
 * ended at the scheduler tick after its deadline, plus one: an 8 ms wait took
 * 10-15 ms at 200 Hz. */
struct task;
void hrtimer_wait_arm(struct task *task, uint64_t abs_ns);
void hrtimer_wait_disarm(struct task *task);

/* Sleep the calling task until `abs_ns' (monotonic) or a signal.
 * Returns 0 when the deadline passed, -EINTR when a signal cut it short
 * (with *remaining_ns, if non-NULL, set to what was left). */
int hrtimer_sleep_until(uint64_t abs_ns, uint64_t *remaining_ns);

/* Platform hooks. */
void hrtimer_init_hw(void); /* after timer_init_hpet(), before use */
void hrtimer_irq(void); /* the HPET comparator interrupt */
void hrtimer_tick(void); /* from the periodic tick (fallback + safety net) */
/* One-shot local timers (lapic.c): this CPU's expired timers run, and the
 * deadline of the next one queued here comes back (0: none).  Interrupts
 * off, from the local timer's interrupt. */
uint64_t hrtimer_run_local(void);
/* The boot CPU's local timer has gone one-shot: timers move off the HPET
 * comparator onto the CPUs' own local timers from here on. */
void hrtimer_clockevent_started(void);
int hrtimer_is_highres(void); /* 1 when an HPET comparator drives it */

#endif

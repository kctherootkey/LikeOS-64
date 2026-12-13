// LikeOS - flock(2) host tests: the kernel interfaces, faked
//
// kernel/fs/flock.c builds on the build machine against this file instead
// of the kernel headers (FLOCK_HOST_TEST); the system call glue is left
// out.  The fakes are real threads (pthreads) and strict:
//   - a spinlock is a mutex that one thread may not take twice; nothing
//     that sleeps or allocates (kalloc, kfree, a wait, a wake-up) may run
//     with one held -- flock.c's design is that it never nests anything
//     under its lock, and the fakes hold it to that;
//   - a wait queue follows the kernel's protocol: wq_waiter_prepare()
//     queues the task and marks it blocked, a wake-up unqueues blocked
//     tasks and makes them runnable, wq_waiter_sleep() returns when that
//     has happened or a signal is pending (-ERESTARTSYS, off the queue).
//     There is no periodic backstop: a lost wake-up leaves the sleeper
//     blocked, and after KSHIM_SLEEP_LIMIT_S seconds the test fails;
//   - a single-threaded test can install a sleep hook: it runs in place of
//     the sleep (the caller's spinlocks are all dropped by then), and when
//     it has not woken the sleeper the wait would never end -- the test
//     fails;
//   - every allocation is counted (a test ends with what it started with)
//     and can be made to fail.
//
// Copyright (C) 2026 The LikeOS Project

#ifndef LIKEOS_FLOCK_TESTS_KSHIM_H
#define LIKEOS_FLOCK_TESTS_KSHIM_H

#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <pthread.h>

#ifndef ERESTARTSYS
#define ERESTARTSYS 512
#endif

#define KSHIM_SLEEP_LIMIT_S 20

void kshim_fail(const char *what, const char *file, int line);

/* ---- memory --------------------------------------------------------------- */

void *kalloc(size_t n);
void kfree(void *p);
extern long g_kshim_allocs; /* live allocations */
extern long g_kshim_fail_allocs; /* the next N kalloc()s return NULL */
extern long g_kshim_fail_skip; /* ...after this many have succeeded */

/* ---- spinlocks ------------------------------------------------------------ */

typedef struct {
	pthread_mutex_t m;
	pthread_t owner;
	int held;
	const char *name;
} spinlock_t;

#define SPINLOCK_INIT(n)                                           \
	{                                                          \
		.m = PTHREAD_MUTEX_INITIALIZER, .held = 0, .name = (n) \
	}

extern __thread int t_kshim_spin_depth;

void spin_lock_irqsave(spinlock_t *l, uint64_t *flags);
void spin_unlock_irqrestore(spinlock_t *l, uint64_t flags);

static inline void kshim_may_sleep_at(const char *what, const char *file,
				      int line)
{
	if (t_kshim_spin_depth)
		kshim_fail(what, file, line);
}
#define kshim_may_sleep(what) kshim_may_sleep_at(what, __FILE__, __LINE__)

/* ---- tasks, signals ------------------------------------------------------- */

#define KT_RUNNING 0
#define KT_BLOCKED 1

struct ktask {
	int state; /* KT_*, under the wait-queue mutex */
	int sigpending;
	long sleeps; /* sleeps that actually blocked */
	long restarts; /* waits ended by a signal */
	struct ktask *all_next; /* every task made, for kshim_teardown() */
};

/* The calling thread's fake task (made on first use). */
struct ktask *kshim_current(void);
/* Free every fake task (the end of the run). */
void kshim_teardown(void);
/* Post / clear a fake signal on `t' (wakes it if it sleeps). */
void kshim_signal(struct ktask *t);
void kshim_clear_signal(struct ktask *t);
/* Tasks asleep in wq_waiter_sleep() right now. */
int kshim_sleepers(void);
/* Wait (really, up to `secs') until exactly `n' tasks are asleep; fails the
 * test when that does not happen. */
void kshim_wait_sleepers(int n, int secs);
/* Single-threaded tests: run in place of a sleep (see the top). */
extern void (*g_kshim_sleep_hook)(void);
extern long g_kshim_wakeups; /* tasks woken by wake_up_all() */

/* ---- wait queues ---------------------------------------------------------- */

struct wq_waiter;
struct wait_queue_head {
	struct wq_waiter *first;
	const char *name;
};

#define WAIT_QUEUE_HEAD_INIT(n)        \
	{                              \
		.first = NULL, .name = (n) \
	}

#define WQ_WAIT_UNINTERRUPTIBLE 0
#define WQ_WAIT_INTERRUPTIBLE 1

struct wq_waiter {
	struct wq_waiter *next;
	struct wait_queue_head *head;
	struct ktask *task;
	int queued;
	int mode;
	int inited;
};

void wq_waiter_init(struct wq_waiter *w, struct wait_queue_head *h,
		    uint64_t deadline_ns, int mode);
void wq_waiter_prepare(struct wq_waiter *w);
void wq_waiter_finish(struct wq_waiter *w);
int wq_waiter_sleep(struct wq_waiter *w);
void kshim_wake_all(struct wait_queue_head *h);
#define wake_up_all(h) kshim_wake_all(h)

#endif /* LIKEOS_FLOCK_TESTS_KSHIM_H */

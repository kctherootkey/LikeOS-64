// LikeOS kernel - read-copy-update (RCU)
//
// A reader walks a shared structure without taking a lock; a writer
// changes it by publishing a new version (or unlinking an element) under
// its own lock and frees the old one only after a GRACE PERIOD: once every
// reader that could still see the old version has finished.
//
// Read side
// ---------
//   rcu_read_lock();
//   p = rcu_dereference(gp);      // or list_for_each_entry_rcu(...)
//   ... use *p ...
//   rcu_read_unlock();
//
// rcu_read_lock() raises this CPU's preemption gate (one per-CPU
// increment: no atomic instruction, no barrier; kernel/ke/percpu.h), so a
// reader is never switched away from.  The rules:
//   * a reader must not sleep, block, yield or call anything that may
//     (a mutex, wait_event, msleep): the gate belongs to the CPU, and a
//     task that left the CPU with it raised would stall every grace
//     period on that CPU;
//   * readers nest, and may take spinlocks and allocate skbs (neither
//     sleeps);
//   * everything else that keeps the scheduler off this CPU is a reader
//     too, without calling rcu_read_lock(): code with interrupts disabled
//     (every spin_lock_irqsave holder), hard interrupt handlers, and any
//     other raised-gate section.  So a hard-IRQ or spinlock-holding path
//     may use rcu_dereference() on its own;
//   * rcu_read_lock_bh()/rcu_read_lock_sched() are the same read side
//     (they do not hold softirqs off on this CPU: nothing here relies on
//     that).
//
// Update side
// -----------
//   * publish with rcu_assign_pointer() (a release store) or the _rcu
//     list operations (kernel/ke/rculist.h), under the writer's own lock;
//   * synchronize_rcu() (= synchronize_net()) waits for a grace period:
//     every reader that was inside a read-side section when it was called
//     has left it, and every reader that starts later sees the stores made
//     before the call.  It sleeps: process context only, never from a
//     reader, with no spinlock held and interrupts on;
//   * call_rcu(head, fn) runs fn(head) after a grace period, in process
//     context (a work queue worker: fn may sleep, allocate, free).  It may
//     be called from any context, hard interrupts included.  Callbacks run
//     in the order they were queued;
//   * kfree_rcu(ptr, field) frees ptr (kalloc memory) after a grace period
//     through its rcu_head `field';
//   * rcu_barrier() waits until every callback queued before it has run
//     (before freeing what the callbacks use, at teardown).  It sleeps.
//
// How grace periods are detected: one kernel thread per CPU ("rcu_gp/N"),
// pinned to it, sleeps until a grace period asks for it.  A pinned thread
// can only run on its CPU when no reader is active there (the raised gate
// or disabled interrupts keep it off), and the context switch and the
// hand-shake are full barriers.  synchronize_rcu() numbers a new grace
// period, posts it to every CPU's thread and waits until each has run.
// Concurrent callers share grace periods.  Callbacks are batched: a work
// item takes the whole pending list, waits for one grace period, and runs
// the batch oldest first.
//
// Before rcu_init() (early boot: only the boot CPU runs, nothing reads)
// synchronize_rcu() returns at once and callbacks wait for the threads.
//
// Copyright (C) 2026 The LikeOS Project

#ifndef KERNEL_KE_RCU_H
#define KERNEL_KE_RCU_H

#include <kernel/uapi/types.h>
#include <kernel/uapi/bug.h> // irqs_disabled
#include <kernel/ke/percpu.h>

struct rcu_head {
	struct rcu_head *next;
	void (*func)(struct rcu_head *head);
};
typedef void (*rcu_callback_t)(struct rcu_head *head);

// ---- read side ----

static inline void rcu_read_lock(void)
{
	percpu_preempt_disable();
}

static inline void rcu_read_unlock(void)
{
	percpu_preempt_enable();
}

#define rcu_read_lock_bh() rcu_read_lock()
#define rcu_read_unlock_bh() rcu_read_unlock()
#define rcu_read_lock_sched() rcu_read_lock()
#define rcu_read_unlock_sched() rcu_read_unlock()

/* "Possibly inside a reader": the gate is raised or interrupts are off
 * (for assertions; a CPU that takes no part in a section reads 0). */
#define rcu_read_lock_held() \
	(percpu_preempt_count() != 0 || irqs_disabled())

// ---- pointers ----

/* A load the compiler performs exactly once and does not move before the
 * pointer it depends on (x86 keeps dependent loads in order). */
#define rcu_dereference(p) __atomic_load_n(&(p), __ATOMIC_CONSUME)
#define rcu_dereference_bh(p) rcu_dereference(p)
#define rcu_dereference_sched(p) rcu_dereference(p)
#define rcu_dereference_raw(p) rcu_dereference(p)
/* Read where the update-side lock is held (`c' documents the lock; it is
 * type-checked, never evaluated). */
#define rcu_dereference_protected(p, c) ((void)(0 && (c)), (p))
#define rcu_dereference_check(p, c) ((void)(0 && (c)), rcu_dereference(p))
/* The pointer's value only (compare with NULL, never read through it). */
#define rcu_access_pointer(p) __atomic_load_n(&(p), __ATOMIC_RELAXED)
/* Publish `v': every store that initialised *v is visible to a reader
 * that sees the new pointer. */
#define rcu_assign_pointer(p, v)                                         \
	do {                                                             \
		__typeof__(p) __rcu_v = (v);                             \
		__atomic_store_n(&(p), __rcu_v, __ATOMIC_RELEASE);       \
	} while (0)
/* Store without ordering: NULL, or before any reader can see `p'. */
#define RCU_INIT_POINTER(p, v)                                           \
	do {                                                             \
		__typeof__(p) __rcu_v = (v);                             \
		__atomic_store_n(&(p), __rcu_v, __ATOMIC_RELAXED);       \
	} while (0)
#define RCU_INITIALIZER(v) (v)
/* Publish `ptr' in `rcu_ptr' and return the old value. */
#define rcu_replace_pointer(rcu_ptr, ptr, c)                             \
	({                                                               \
		__typeof__(ptr) __rcu_tmp = (rcu_ptr);                   \
		(void)(0 && (c));                                        \
		rcu_assign_pointer((rcu_ptr), (ptr));                    \
		__rcu_tmp;                                               \
	})

// ---- update side (kernel/ke/rcu.c) ----

/* Start the grace-period threads.  After the APs are online, before
 * interrupts are enabled; process context.  0 or -ENOMEM. */
int rcu_init(void);
/* Wait for a grace period.  May sleep; not from a reader. */
void synchronize_rcu(void);
#define synchronize_net() synchronize_rcu()
/* Run func(head) after a grace period, in process context.  Any
 * context. */
void call_rcu(struct rcu_head *head, rcu_callback_t func);
/* Free (kfree) the object holding `head' at `offset' after a grace
 * period.  Any context. */
void kfree_rcu_offset(struct rcu_head *head, size_t offset);
#define kfree_rcu(ptr, field)                                            \
	do {                                                             \
		__typeof__(ptr) __kr_p = (ptr);                          \
		if (__kr_p)                                              \
			kfree_rcu_offset(&__kr_p->field,                 \
					 __builtin_offsetof(             \
						 __typeof__(*__kr_p), field)); \
	} while (0)
/* Wait until every callback queued before the call has run.  May
 * sleep. */
void rcu_barrier(void);

/* Grace-period polling: a cookie now, and whether a full grace period has
 * passed since it was taken. */
unsigned long get_state_synchronize_rcu(void);
int poll_state_synchronize_rcu(unsigned long cookie);
void cond_synchronize_rcu(unsigned long cookie);
/* Grace periods completed (statistics, tests). */
unsigned long rcu_gp_count(void);

static inline void init_rcu_head(struct rcu_head *h)
{
	h->next = NULL;
	h->func = NULL;
}

#endif // KERNEL_KE_RCU_H

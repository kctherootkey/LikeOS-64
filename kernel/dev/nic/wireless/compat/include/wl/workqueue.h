/* LikeOS wireless compat layer -- deferred work: work queues (the LikeOS
 * ones, delays in jiffies = ms), tasklets and kernel threads
 * (workqueue.h, interrupt.h tasklets, kthread.h).
 *
 * Tasklets run on a high-priority work queue of this layer: process
 * context, interrupts on, never concurrently with themselves, in order of
 * scheduling per tasklet.  A section that disables bottom halves keeps
 * them off its CPU (see wl/spinlock.h).
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef WL_WORKQUEUE_H
#define WL_WORKQUEUE_H

#include <wl/types.h>
#include <wl/atomic.h>
#include <wl/bitops.h>
#include <wl/spinlock.h>
#include <wl/jiffies.h>

/* ---- work queues ---- */
#define WQ_SYSFS 0
#define WQ_CPU_INTENSIVE 0
#define WQ_POWER_EFFICIENT 0
#define WQ_BH WQ_HIGHPRI
#define WQ_PERCPU 0
#define __WQ_LEGACY 0
#define WQ_DFL_ACTIVE 4
#define WQ_UNBOUND_MAX_ACTIVE WQ_MAX_ACTIVE
#define system_power_efficient_wq system_wq
#define system_freezable_power_efficient_wq system_freezable_wq
#define system_bh_wq system_highpri_wq
#define system_percpu_wq system_wq
#define system_dfl_wq system_unbound_wq
/* The name may be a format; it is printed into a static-size copy. */
struct workqueue_struct *wl_alloc_workqueue(unsigned int flags, int max_active,
					   const char *fmt, ...) __printf(3, 4);
#define alloc_workqueue(fmt, flags, max_active, ...)                     \
	wl_alloc_workqueue((flags), (max_active), fmt, ##__VA_ARGS__)
#define alloc_ordered_workqueue(fmt, flags, ...)                         \
	wl_alloc_workqueue((flags) | WQ_ORDERED, 1, fmt, ##__VA_ARGS__)
#define create_singlethread_workqueue(name) alloc_ordered_workqueue("%s", 0, name)
#define create_workqueue(name) alloc_workqueue("%s", 0, 1, name)
#define create_freezable_workqueue(name) alloc_ordered_workqueue("%s", 0, name)
#define flush_scheduled_work() flush_workqueue(system_wq)
#define queue_work_on(cpu, wq, w) queue_work((wq), (w))
#define queue_delayed_work_on(cpu, wq, dw, d) queue_delayed_work((wq), (dw), (d))
#define mod_delayed_work_on(cpu, wq, dw, d) mod_delayed_work((wq), (dw), (d))
#define schedule_work_on(cpu, w) schedule_work(w)
#define INIT_WORK_ONSTACK(w, f) INIT_WORK((w), (f))
#define INIT_DELAYED_WORK_ONSTACK(w, f) INIT_DELAYED_WORK((w), (f))
#define INIT_DEFERRABLE_WORK(w, f) INIT_DELAYED_WORK((w), (f))
#define destroy_work_on_stack(w) do { (void)(w); } while (0)
#define destroy_delayed_work_on_stack(w) do { (void)(w); } while (0)
#define DECLARE_WORK(n, f) struct work_struct n = { .func = (f) }
#define work_busy(w) work_pending(w)
#define disable_work_sync(w) cancel_work_sync(w)
#define disable_delayed_work_sync(w) cancel_delayed_work_sync(w)
/* disable = cancel here (no disable count): the work item may be queued
 * again before the matching enable, which then does nothing. */
static inline bool wl_enable_work(const void *w)
{
	(void)w;
	return true;
}
#define enable_work(w) wl_enable_work(w)
#define enable_delayed_work(w) wl_enable_work(w)
/* A statically declared work item is initialised on first use by this
 * layer's helpers; driver code calls INIT_WORK as usual. */
static inline bool wl_mod_delayed_work(struct workqueue_struct *wq,
				       struct delayed_work *dw,
				       unsigned long delay)
{
	return mod_delayed_work(wq, dw, delay);
}

/* ---- tasklets (wl_sched.c) ---- */
enum {
	TASKLET_STATE_SCHED, /* scheduled, not yet started */
	TASKLET_STATE_RUN, /* running */
	TASKLET_STATE_DEFER, /* came due while disabled */
};
struct tasklet_struct {
	struct work_struct work;
	unsigned long state;
	atomic_t count; /* > 0: disabled */
	bool use_callback;
	bool hi;
	union {
		void (*func)(unsigned long data);
		void (*callback)(struct tasklet_struct *t);
	};
	unsigned long data;
};
void tasklet_init(struct tasklet_struct *t, void (*func)(unsigned long),
		  unsigned long data);
void tasklet_setup(struct tasklet_struct *t,
		   void (*callback)(struct tasklet_struct *));
/* Any context. */
void tasklet_schedule(struct tasklet_struct *t);
void tasklet_hi_schedule(struct tasklet_struct *t);
/* Wait until it is neither scheduled nor running.  May sleep. */
void tasklet_kill(struct tasklet_struct *t);
void tasklet_disable_nosync(struct tasklet_struct *t);
/* Disable and wait for a running instance (spins).  Any context but its
 * own callback. */
void tasklet_disable(struct tasklet_struct *t);
#define tasklet_disable_in_atomic(t) tasklet_disable(t)
void tasklet_enable(struct tasklet_struct *t);
void tasklet_unlock_wait(struct tasklet_struct *t);
static inline bool tasklet_is_scheduled(struct tasklet_struct *t)
{
	return test_bit(TASKLET_STATE_SCHED, &t->state);
}
#define from_tasklet(var, callback_tasklet, tasklet_fieldname)           \
	container_of(callback_tasklet, typeof(*var), tasklet_fieldname)
#define from_work(var, callback_work, work_fieldname)                    \
	container_of(callback_work, typeof(*var), work_fieldname)
#define DECLARE_TASKLET(name, _callback)                                 \
	struct tasklet_struct name = { .count = ATOMIC_INIT(0),          \
				       .callback = (_callback),          \
				       .use_callback = 1 }
#define DECLARE_TASKLET_DISABLED(name, _callback)                        \
	struct tasklet_struct name = { .count = ATOMIC_INIT(1),          \
				       .callback = (_callback),          \
				       .use_callback = 1 }

/* ---- kernel threads (wl_sched.c) ----
 * A thread made by kthread_create/kthread_run runs `fn(data)' as a LikeOS
 * kernel thread.  It sleeps with the conventional idiom
 *     set_current_state(TASK_INTERRUPTIBLE); if (!work) schedule();
 * and is woken by wake_up_process(); kthread_stop() sets the stop flag,
 * wakes it and waits for `fn' to return. */
struct task_struct {
	task_t *task; /* the LikeOS task */
	int (*fn)(void *data);
	void *data;
	volatile int woken; /* wake_up_process() since the last sleep */
	volatile int started; /* first wake_up_process() done */
	volatile int should_stop;
	volatile int should_park;
	volatile int parked;
	volatile int exited;
	int ret;
	struct wait_queue_head wait; /* the thread sleeps here */
	struct completion done; /* fn returned */
	struct completion park_done;
	void *stack;
	char comm[32];
	int pid;
	u32 task_id; /* for reaping the stack */
	struct task_struct *next; /* registry */
};
struct task_struct *wl_kthread_create(int (*fn)(void *data), void *data,
				      const char *fmt, ...) __printf(3, 4);
#define kthread_create(fn, data, fmt, ...)                               \
	wl_kthread_create((fn), (data), fmt, ##__VA_ARGS__)
#define kthread_run(fn, data, fmt, ...)                                  \
	({                                                               \
		struct task_struct *__k =                                \
			wl_kthread_create((fn), (data), fmt, ##__VA_ARGS__); \
		if (!IS_ERR(__k))                                        \
			wake_up_process(__k);                            \
		__k;                                                     \
	})
int wake_up_process(struct task_struct *k);
int kthread_stop(struct task_struct *k);
bool kthread_should_stop(void);
bool kthread_should_park(void);
void kthread_parkme(void);
int kthread_park(struct task_struct *k);
void kthread_unpark(struct task_struct *k);
/* The calling thread as a struct task_struct, NULL when it was not made
 * by kthread_create. */
struct task_struct *wl_current_kthread(void);
#define set_user_nice(k, nice) do { (void)(k); (void)(nice); } while (0)
#define sched_set_fifo(k) do { (void)(k); } while (0)
#define sched_set_fifo_low(k) do { (void)(k); } while (0)
#define kthread_bind(k, cpu) do { (void)(k); (void)(cpu); } while (0)
#define task_pid_nr(k) ((k) ? (k)->pid : 0)

/* Create the tasklet queues (wl_late_init).  0 or -ENOMEM. */
int wl_sched_init(void);

#endif /* WL_WORKQUEUE_H */

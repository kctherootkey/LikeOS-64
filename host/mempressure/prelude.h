/* Host test of the kernel's memory under pressure (host/test-mempressure.sh):
 * what the real allocator, slab, page cache and reclaim code need of the rest
 * of the kernel.  Locks fail the test on recursion; the interrupt flag is
 * simulated, so the code's own "may I reclaim here" decisions are the ones
 * tested.
 *
 * Copyright (C) 2026 The LikeOS Project */
#ifndef HOST_MEMPRESSURE_PRELUDE_H
#define HOST_MEMPRESSURE_PRELUDE_H
#define _KERNEL_SCHED_H_ 1
#define KERNEL_KE_MUTEX_H 1

#define irqs_disabled __kh_irqs_disabled
#include <kernel/uapi/types.h>
#include <kernel/uapi/bug.h>
#undef irqs_disabled

void test_fatal(const char *what, const char *name);
extern uint64_t test_irq_flag; /* 0x200: interrupts on */
extern int test_locks_held;

static inline int irqs_disabled(void)
{
	return !(test_irq_flag & 0x200);
}
static inline int irqs_enabled(void)
{
	return !irqs_disabled();
}

#undef might_sleep
#define might_sleep()                                                  \
	do {                                                           \
		if (test_locks_held || irqs_disabled())                \
			test_fatal("might_sleep in atomic", __func__); \
	} while (0)

typedef struct {
	volatile int locked;
	const char *name;
} spinlock_t;
#define SPINLOCK_INIT(n) { 0, n }

static inline void spinlock_init(spinlock_t *l, const char *name)
{
	l->locked = 0;
	l->name = name;
}
static inline void spin_lock(spinlock_t *l)
{
	if (l->locked)
		test_fatal("recursive spin_lock (deadlock)", l->name);
	l->locked = 1;
	test_locks_held++;
}
static inline void spin_unlock(spinlock_t *l)
{
	if (!l->locked)
		test_fatal("spin_unlock of a free lock", l->name);
	l->locked = 0;
	test_locks_held--;
}
static inline void spin_lock_irqsave(spinlock_t *l, uint64_t *f)
{
	*f = test_irq_flag;
	test_irq_flag = 0;
	spin_lock(l);
}
static inline void spin_unlock_irqrestore(spinlock_t *l, uint64_t f)
{
	spin_unlock(l);
	test_irq_flag = f;
}

/* What the reclaim thread uses of the scheduler; the test calls the thread's
 * work itself. */
typedef struct task {
	int state;
	void *wait_channel;
	uint64_t wakeup_tick;
	char comm[32];
} task_t;
#define TASK_RUNNING 1
static inline task_t *sched_current(void)
{
	return 0;
}
static inline void task_set_blocked(task_t *t)
{
	(void)t;
}
static inline void sched_schedule(void)
{
}
static inline task_t *sched_add_task(void (*fn)(void *), void *arg, void *stack,
				     size_t size)
{
	(void)fn, (void)arg, (void)stack, (void)size;
	return 0;
}
extern int test_reclaim_wakes;
static inline int sched_wake_channel_once(void *ch, int max)
{
	(void)ch, (void)max;
	return ++test_reclaim_wakes;
}
void sched_yield_in_kernel(void);

typedef spinlock_t mutex_t;
#define DEFINE_MUTEX(n) mutex_t n = SPINLOCK_INIT(#n)
static inline void mutex_lock(mutex_t *m)
{
	if (test_locks_held || irqs_disabled())
		test_fatal("mutex_lock in atomic", m->name);
	if (m->locked)
		test_fatal("recursive mutex_lock", m->name);
	m->locked = 1;
}
static inline void mutex_unlock(mutex_t *m)
{
	m->locked = 0;
}
#endif

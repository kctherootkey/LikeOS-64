/*
 * The timers of a process that timer_create() makes.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef _KERNEL_KE_POSIX_TIMERS_H_
#define _KERNEL_KE_POSIX_TIMERS_H_

#include <kernel/ke/signal.h>

struct task;
struct posix_timer;

/* The system calls, for the process of `cur', the calling thread.  0 (the
 * overrun count) or an error. */
int posix_timer_create(struct task *cur, clockid_t clock,
		       const struct k_sigevent *sev, ktimer_t *id);
int posix_timer_settime(struct task *cur, ktimer_t id, int flags,
			const struct k_itimerspec *new_value,
			struct k_itimerspec *old_value);
int posix_timer_gettime(struct task *cur, ktimer_t id,
			struct k_itimerspec *value);
int posix_timer_getoverrun(struct task *cur, ktimer_t id);
int posix_timer_delete(struct task *cur, ktimer_t id);

/* Every timer of a process ends: with the process, and with an exec. */
void posix_timers_drop(int tgid);

/* A timer's signal has been taken off its queue to be acted on: the number of
 * expirations since it was queued, beside the one it stands for.  No locks
 * held. */
int posix_timer_overrun_of(struct posix_timer *pt);
/* Its queue entry is not in use any more (instead of kfree(); see
 * signal_free_nodes()). */
void posix_timer_node_free(struct posix_timer *pt);

/* The running thread was charged processor time (the tick; interrupts off). */
void posix_timers_cpu_tick(struct task *cur);
/* CLOCK_REALTIME was set. */
void posix_timers_clock_set(void);

#endif /* _KERNEL_KE_POSIX_TIMERS_H_ */

/*
 * The timers of a process that timer_create() makes.
 *
 * A timer sends its signal when it expires, to the process or to one of its
 * threads.  At most one signal of a timer is queued at a time: the timer has
 * one queue entry of its own, made with it, so an expiry needs no memory.  A
 * periodic timer whose signal has not been taken yet does not run on; what it
 * missed is worked out when the signal is taken, is reported with it as its
 * overrun count, and the timer starts again from there.  So a timer with a
 * very short period costs a program its own time and nobody else's.
 *
 * Timers on the wall clock and on the monotonic clock are high-resolution
 * timers.  Those on the processor time of a process or of a thread are looked
 * at by the tick that charges the time.
 *
 * Lifetime: a timer is counted by the table, by its queue entry while that is
 * in use, by its high-resolution timer while that is armed or its callback is
 * running, and by whoever works on it without the lock.  Locks: g_lock is
 * taken inside every other (the task list's, the signal queues') and nothing
 * but the high-resolution timers' own is taken inside it; a signal is sent
 * without it.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <kernel/ke/posix_timers.h>
#include <kernel/ke/hrtimer.h>
#include <kernel/ke/sched.h>
#include <kernel/ke/syscall.h>
#include <kernel/ke/timer.h>
#include <kernel/mm/memory.h>
#include <kernel/mm/slab.h>
#include <kernel/uapi/bug.h>

#define NSEC 1000000000LL
#define TIME_MAX 0x7fffffffffffffffLL
#define BUCKETS 64
/* What one process may have. */
#define PROCESS_MAX 1024
/* Expiries handled in one tick; the rest in the next. */
#define CPU_BATCH 8

enum pt_kind { PT_WALL, PT_PROCESS, PT_THREAD };

struct posix_timer {
	struct posix_timer *next; /* in its bucket */
	struct posix_timer *cpu_next; /* in g_cpu_timers */
	int refs;
	ktimer_t id;
	int tgid;
	clockid_t clock;
	enum pt_kind kind;
	int clock_tid; /* PT_THREAD: whose time */
	int notify, signo, sig_tid;
	union k_sigval value;

	/* g_lock: */
	bool deleted;
	/* `expires' is a time of CLOCK_REALTIME.  Otherwise of the monotonic
	 * clock (also for a relative time on CLOCK_REALTIME, which setting
	 * the clock does not change) or of the processor time. */
	bool realtime;
	int64_t expires; /* the next expiry; 0: not running */
	int64_t interval;
	unsigned int generation; /* counts timer_settime() */
	int64_t overrun; /* since the signal was queued */
	int overrun_last; /* of the signal taken last */

	bool queued; /* `node' is in use ... */
	unsigned int queued_generation; /* ... for an expiry of this one */
	pending_signal_t node;

	hrtimer_t timer;
};

static spinlock_t g_lock = SPINLOCK_INIT("posix_timers");
static struct posix_timer *g_buckets[BUCKETS];
static struct posix_timer *g_cpu_timers;
static ktimer_t g_last_id;

static struct posix_timer **bucket_of(int tgid)
{
	return &g_buckets[(unsigned int)tgid % BUCKETS];
}

/* ---- times ----------------------------------------------------------- */

static bool spec_ok(const struct k_timespec *t)
{
	return t->tv_sec >= 0 && t->tv_nsec >= 0 && t->tv_nsec < NSEC;
}

static int64_t add_time(int64_t a, int64_t b)
{
	return a > TIME_MAX - b ? TIME_MAX : a + b;
}

static int64_t from_spec(const struct k_timespec *t)
{
	if (t->tv_sec >= TIME_MAX / NSEC)
		return TIME_MAX;
	return t->tv_sec * NSEC + t->tv_nsec;
}

static struct k_timespec to_spec(int64_t ns)
{
	struct k_timespec t = { ns / NSEC, ns % NSEC };

	return t;
}

/* The processor time a timer goes by; 0 for the other clocks.  The caller runs
 * in the timer's process.  Without g_lock. */
static int64_t cpu_now(const struct posix_timer *pt)
{
	uint64_t us = 0, st = 0, fl;
	task_t *t;

	switch (pt->kind) {
	case PT_PROCESS:
		task_proc_cputime(sched_current(), &us, &st);
		return (int64_t)((us + st) * 1000);
	case PT_THREAD:
		spin_lock_irqsave(&g_task_list_lock, &fl);
		t = sched_find_task_by_id_locked((uint32_t)pt->clock_tid);
		if (t && (int)(t->tgid ? t->tgid : t->id) == pt->tgid)
			us = t->utime_us + t->stime_us;
		spin_unlock_irqrestore(&g_task_list_lock, fl);
		return (int64_t)(us * 1000);
	default:
		return 0;
	}
}

/* The time on the timer's clock, `cpu' being what cpu_now() said.  Under
 * g_lock: which clock it is, timer_settime() changes. */
static int64_t now_locked(const struct posix_timer *pt, int64_t cpu)
{
	uint64_t now;

	if (pt->kind != PT_WALL)
		return cpu;
	now = hrtimer_now_ns();
	if (pt->realtime)
		now += timer_realtime_offset_ns(now);
	return (int64_t)now;
}

/* ---- the timers themselves -------------------------------------------- */

static void get(struct posix_timer *pt)
{
	pt->refs++;
}

/* Under g_lock.  true: that was the last one, and the caller frees it once the
 * lock is let go. */
static bool put_locked(struct posix_timer *pt)
{
	WARN_ON(pt->refs <= 0);
	return --pt->refs == 0;
}

static void put(struct posix_timer *pt)
{
	uint64_t fl;
	bool last;

	spin_lock_irqsave(&g_lock, &fl);
	last = put_locked(pt);
	spin_unlock_irqrestore(&g_lock, fl);
	if (last)
		kfree(pt);
}

/* Does the timer wait for the signal of its last expiry to be taken?  Under
 * g_lock. */
static bool waits(const struct posix_timer *pt)
{
	return pt->queued && pt->queued_generation == pt->generation;
}

/* The process's timer `id', counted, or NULL. */
static struct posix_timer *find(task_t *cur, ktimer_t id)
{
	int tgid = (int)(cur->tgid ? cur->tgid : cur->id);
	struct posix_timer *pt;
	uint64_t fl;

	spin_lock_irqsave(&g_lock, &fl);
	for (pt = *bucket_of(tgid); pt; pt = pt->next)
		if (pt->id == id && pt->tgid == tgid)
			break;
	if (pt)
		get(pt);
	spin_unlock_irqrestore(&g_lock, fl);
	return pt;
}

/* Point the high-resolution timer at the next expiry, not before `earliest'
 * (monotonic).  Under g_lock, and the caller has the timer counted. */
static void arm_locked(struct posix_timer *pt, int64_t earliest)
{
	int64_t at = pt->expires;

	if (hrtimer_cancel(&pt->timer))
		pt->refs--; /* never the last: the caller's */
	if (pt->deleted || !at || pt->notify == SIGEV_NONE ||
	    pt->kind != PT_WALL)
		return;
	if (pt->realtime) {
		uint64_t now = hrtimer_now_ns();

		at -= (int64_t)timer_realtime_offset_ns(now);
	}
	if (at < earliest)
		at = earliest;
	if (at < 1)
		at = 1;
	get(pt);
	hrtimer_start(&pt->timer, (uint64_t)at);
}

/* Move the next expiry of a periodic timer past `now': how many went by.
 * Under g_lock. */
static int64_t forward_locked(struct posix_timer *pt, int64_t now)
{
	int64_t n;

	if (!pt->interval || !pt->expires || now < pt->expires)
		return 0;
	n = (now - pt->expires) / pt->interval + 1;
	pt->expires = add_time(pt->expires, n * pt->interval);
	return n;
}

/* Send the signal, with the timer's own queue entry.  *node is NULL afterwards
 * if it was queued.  -ESRCH: there is nobody any more. */
static int send_signal(struct posix_timer *pt, pending_signal_t **node)
{
	task_t *t;
	uint64_t fl;

	if (pt->notify != SIGEV_THREAD_ID)
		return sched_signal_process_node(pt->tgid, pt->signo, node);

	spin_lock_irqsave(&g_task_list_lock, &fl);
	t = sched_find_task_by_id_locked((uint32_t)pt->sig_tid);
	if (t && ((int)(t->tgid ? t->tgid : t->id) != pt->tgid ||
		  t->has_exited || t->reaped || t->condemned ||
		  !sched_task_pin(t)))
		t = NULL;
	spin_unlock_irqrestore(&g_task_list_lock, fl);
	if (!t)
		return -ESRCH;
	signal_send_node(t, pt->signo, node);
	sched_task_unpin(t);
	return 0;
}

/* It may have expired (`cpu': see now_locked()).  Counted by the caller; no
 * locks held. */
static void expire(struct posix_timer *pt, int64_t cpu)
{
	pending_signal_t *node = &pt->node;
	siginfo_t *info = &node->info;
	int64_t missed = 0, now;
	uint64_t fl;
	int r;

	spin_lock_irqsave(&g_lock, &fl);
	now = now_locked(pt, cpu);
	if (pt->deleted || !pt->expires || now < pt->expires) {
		/* It was set to another time, or its clock was. */
		arm_locked(pt, 0);
		spin_unlock_irqrestore(&g_lock, fl);
		return;
	}
	if (pt->interval)
		missed = forward_locked(pt, now) - 1;
	else
		pt->expires = 0;
	if (pt->queued) {
		/* The entry is still in use.  If it is for an expiry before
		 * the timer was set anew, it stands for this one now. */
		if (waits(pt))
			missed = add_time(pt->overrun, missed + 1);
		pt->queued_generation = pt->generation;
		pt->overrun = missed;
		spin_unlock_irqrestore(&g_lock, fl);
		return;
	}
	pt->queued = true;
	pt->queued_generation = pt->generation;
	pt->overrun = missed;
	get(pt);
	mm_memset(node, 0, sizeof(*node));
	node->timer = pt;
	node->sig = pt->signo;
	info->si_signo = pt->signo;
	info->si_code = SI_TIMER;
	info->si_timerid = pt->id;
	info->si_int = pt->value.sival_int;
	info->si_ptr = pt->value.sival_ptr;
	spin_unlock_irqrestore(&g_lock, fl);

	r = send_signal(pt, &node);
	if (!node)
		return; /* (it may be taken already) */

	/* The program ignores the signal, or is not there.  Should it come to
	 * want the signal, the timer has to be running -- but not faster than
	 * the tick, for nothing. */
	spin_lock_irqsave(&g_lock, &fl);
	pt->queued = false;
	pt->overrun = 0;
	(void)put_locked(pt); /* never the last: the caller's */
	if (r == -ESRCH)
		pt->expires = 0;
	arm_locked(pt, (int64_t)hrtimer_now_ns() +
			       (int64_t)timer_us_per_tick() * 1000);
	spin_unlock_irqrestore(&g_lock, fl);
}

static void timer_fired(hrtimer_t *t)
{
	struct posix_timer *pt = (struct posix_timer *)t->arg;

	expire(pt, 0);
	put(pt); /* the armed timer's */
}

int posix_timer_overrun_of(struct posix_timer *pt)
{
	int64_t cpu = cpu_now(pt), n = 0;
	uint64_t fl;

	spin_lock_irqsave(&g_lock, &fl);
	if (pt->queued_generation == pt->generation) {
		pt->overrun = add_time(pt->overrun,
				       forward_locked(pt, now_locked(pt, cpu)));
		n = pt->overrun > 0x7fffffff ? 0x7fffffff : pt->overrun;
		pt->overrun = 0;
		pt->overrun_last = (int)n;
	}
	spin_unlock_irqrestore(&g_lock, fl);
	return (int)n;
}

void posix_timer_node_free(struct posix_timer *pt)
{
	uint64_t fl;
	bool last;

	spin_lock_irqsave(&g_lock, &fl);
	WARN_ON(!pt->queued);
	pt->queued = false;
	pt->overrun = 0;
	arm_locked(pt, 0);
	last = put_locked(pt);
	spin_unlock_irqrestore(&g_lock, fl);
	if (last)
		kfree(pt);
}

/* ---- the system calls ------------------------------------------------- */

static bool thread_of_process(task_t *cur, int tid)
{
	bool yes;
	uint64_t fl;
	task_t *t;

	spin_lock_irqsave(&g_task_list_lock, &fl);
	t = sched_find_task_by_id_locked((uint32_t)tid);
	yes = t && !t->has_exited && !t->reaped && !t->condemned &&
	      t->tgid == cur->tgid;
	spin_unlock_irqrestore(&g_task_list_lock, fl);
	return yes;
}

int posix_timer_create(task_t *cur, clockid_t clock,
		       const struct k_sigevent *sev, ktimer_t *id)
{
	struct posix_timer *pt, *x;
	int n = 0;
	uint64_t fl;

	pt = (struct posix_timer *)kcalloc(1, sizeof(*pt));
	if (!pt)
		return -EAGAIN;
	pt->refs = 1;
	pt->tgid = (int)(cur->tgid ? cur->tgid : cur->id);
	pt->clock = clock;
	switch (clock) {
	case CLOCK_REALTIME:
	case CLOCK_MONOTONIC:
	case CLOCK_BOOTTIME:
		pt->kind = PT_WALL;
		break;
	case CLOCK_PROCESS_CPUTIME:
		pt->kind = PT_PROCESS;
		break;
	case CLOCK_THREAD_CPUTIME:
		pt->kind = PT_THREAD;
		pt->clock_tid = (int)cur->id;
		break;
	case CLOCK_MONOTONIC_RAW:
	case CLOCK_REALTIME_COARSE:
	case CLOCK_MONOTONIC_COARSE:
		kfree(pt);
		return -EOPNOTSUPP;
	default:
		/* (pthread_getcpuclockid(), as clock_gettime() knows it) */
		pt->kind = PT_THREAD;
		pt->clock_tid = clock & 0x3FFFFFFF;
		if (clock < 0x40000000 ||
		    !thread_of_process(cur, pt->clock_tid)) {
			kfree(pt);
			return -EINVAL;
		}
	}
	hrtimer_init(&pt->timer, timer_fired, pt);

	spin_lock_irqsave(&g_lock, &fl);
	for (x = *bucket_of(pt->tgid); x; x = x->next)
		n += x->tgid == pt->tgid;
	if (n >= PROCESS_MAX) {
		spin_unlock_irqrestore(&g_lock, fl);
		kfree(pt);
		return -EAGAIN;
	}
	g_last_id = g_last_id == 0x7fffffff ? 1 : g_last_id + 1;
	*id = pt->id = g_last_id;
	if (sev) {
		pt->notify = sev->sigev_notify;
		pt->signo = sev->sigev_signo;
		pt->sig_tid = sev->sigev_tid;
		pt->value = sev->sigev_value;
	} else {
		pt->notify = SIGEV_SIGNAL;
		pt->signo = SIGALRM;
		pt->value.sival_int = pt->id;
	}
	pt->next = *bucket_of(pt->tgid);
	*bucket_of(pt->tgid) = pt;
	if (pt->kind != PT_WALL) {
		pt->cpu_next = g_cpu_timers;
		__atomic_store_n(&g_cpu_timers, pt, __ATOMIC_RELEASE);
	}
	spin_unlock_irqrestore(&g_lock, fl);
	return 0;
}

/* What is left, and the interval.  Under g_lock. */
static void value_locked(struct posix_timer *pt, int64_t now,
			 struct k_itimerspec *v)
{
	int64_t left = 0;

	if (pt->expires) {
		/* A periodic timer that waits for its signal to be taken, or
		 * sends none, is not moved on by itself. */
		if (waits(pt))
			pt->overrun = add_time(pt->overrun,
					       forward_locked(pt, now));
		else if (pt->notify == SIGEV_NONE)
			(void)forward_locked(pt, now);
		left = pt->expires - now;
		if (left <= 0)
			left = pt->notify == SIGEV_NONE ? 0 : 1;
	}
	v->it_value = to_spec(left);
	v->it_interval = to_spec(pt->interval);
}

int posix_timer_settime(task_t *cur, ktimer_t id, int flags,
			const struct k_itimerspec *new_value,
			struct k_itimerspec *old_value)
{
	struct posix_timer *pt;
	int64_t cpu, value;
	uint64_t fl;

	if (!spec_ok(&new_value->it_value) || !spec_ok(&new_value->it_interval))
		return -EINVAL;
	pt = find(cur, id);
	if (!pt)
		return -EINVAL;
	cpu = cpu_now(pt);
	value = from_spec(&new_value->it_value);

	spin_lock_irqsave(&g_lock, &fl);
	if (old_value)
		value_locked(pt, now_locked(pt, cpu), old_value);
	pt->generation++;
	pt->overrun = 0;
	pt->overrun_last = 0;
	pt->interval = value ? from_spec(&new_value->it_interval) : 0;
	pt->realtime = value && (flags & TIMER_ABSTIME) &&
		       pt->clock == CLOCK_REALTIME;
	pt->expires = value;
	if (value && !(flags & TIMER_ABSTIME))
		pt->expires = add_time(now_locked(pt, cpu), value);
	arm_locked(pt, 0);
	spin_unlock_irqrestore(&g_lock, fl);
	put(pt);
	return 0;
}

int posix_timer_gettime(task_t *cur, ktimer_t id, struct k_itimerspec *value)
{
	struct posix_timer *pt = find(cur, id);
	int64_t cpu;
	uint64_t fl;

	if (!pt)
		return -EINVAL;
	cpu = cpu_now(pt);
	spin_lock_irqsave(&g_lock, &fl);
	value_locked(pt, now_locked(pt, cpu), value);
	spin_unlock_irqrestore(&g_lock, fl);
	put(pt);
	return 0;
}

int posix_timer_getoverrun(task_t *cur, ktimer_t id)
{
	struct posix_timer *pt = find(cur, id);
	int n;

	if (!pt)
		return -EINVAL;
	n = __atomic_load_n(&pt->overrun_last, __ATOMIC_RELAXED);
	put(pt);
	return n;
}

/* Take one timer of a process out of the table: `id', or any with 0. */
static int delete_one(int tgid, ktimer_t id)
{
	struct posix_timer *pt, **pp;
	uint64_t fl;
	bool last;

	spin_lock_irqsave(&g_lock, &fl);
	for (pp = bucket_of(tgid); (pt = *pp); pp = &pt->next)
		if (pt->tgid == tgid && (!id || pt->id == id))
			break;
	if (!pt) {
		spin_unlock_irqrestore(&g_lock, fl);
		return -EINVAL;
	}
	*pp = pt->next;
	if (pt->kind != PT_WALL)
		for (pp = &g_cpu_timers; *pp; pp = &(*pp)->cpu_next)
			if (*pp == pt) {
				*pp = pt->cpu_next;
				break;
			}
	pt->deleted = true;
	arm_locked(pt, 0);
	last = put_locked(pt);
	spin_unlock_irqrestore(&g_lock, fl);
	if (last)
		kfree(pt);
	return 0;
}

int posix_timer_delete(task_t *cur, ktimer_t id)
{
	return id > 0 ? delete_one((int)(cur->tgid ? cur->tgid : cur->id), id) :
			-EINVAL;
}

void posix_timers_drop(int tgid)
{
	while (delete_one(tgid, 0) == 0)
		;
}

/* ---- clocks that do not run by themselves ------------------------------ */

void posix_timers_cpu_tick(task_t *cur)
{
	struct posix_timer *due[CPU_BATCH], *pt;
	int tgid = (int)(cur->tgid ? cur->tgid : cur->id), n = 0;
	int64_t process = -1, thread;
	uint64_t us, st, fl;
	bool any = false;

	if (!__atomic_load_n(&g_cpu_timers, __ATOMIC_ACQUIRE))
		return;
	spin_lock_irqsave(&g_lock, &fl);
	for (pt = g_cpu_timers; pt; pt = pt->cpu_next)
		any |= pt->tgid == tgid && pt->kind == PT_PROCESS &&
		       pt->expires;
	spin_unlock_irqrestore(&g_lock, fl);
	if (any) {
		task_proc_cputime(cur, &us, &st);
		process = (int64_t)((us + st) * 1000);
	}
	thread = (int64_t)((cur->utime_us + cur->stime_us) * 1000);

	spin_lock_irqsave(&g_lock, &fl);
	for (pt = g_cpu_timers; pt && n < CPU_BATCH; pt = pt->cpu_next) {
		if (pt->tgid != tgid || !pt->expires ||
		    pt->notify == SIGEV_NONE || (waits(pt) && pt->interval) ||
		    (pt->kind == PT_THREAD && pt->clock_tid != (int)cur->id) ||
		    pt->expires > (pt->kind == PT_THREAD ? thread : process))
			continue;
		get(pt);
		due[n++] = pt;
	}
	spin_unlock_irqrestore(&g_lock, fl);
	for (int i = 0; i < n; i++) {
		expire(due[i], due[i]->kind == PT_THREAD ? thread : process);
		put(due[i]);
	}
}

void posix_timers_clock_set(void)
{
	uint64_t fl;

	spin_lock_irqsave(&g_lock, &fl);
	for (int i = 0; i < BUCKETS; i++)
		for (struct posix_timer *pt = g_buckets[i]; pt; pt = pt->next)
			if (pt->realtime && pt->expires &&
			    !(waits(pt) && pt->interval))
				arm_locked(pt, 0);
	spin_unlock_irqrestore(&g_lock, fl);
}

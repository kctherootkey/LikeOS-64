// LikeOS - flock(2) host tests: the fake kernel (see kshim.h)
//
// Copyright (C) 2026 The LikeOS Project

#include "kshim.h"

#include <time.h>

long g_kshim_allocs;
long g_kshim_fail_allocs;
long g_kshim_fail_skip;
__thread int t_kshim_spin_depth;
void (*g_kshim_sleep_hook)(void);
long g_kshim_wakeups;

/* One mutex and one condition for every wait queue: the queues' lists, the
 * tasks' states and the sleeper count are all under it. */
static pthread_mutex_t g_wq_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_wq_cond = PTHREAD_COND_INITIALIZER;
static int g_sleepers;
static __thread struct ktask *t_task;
static struct ktask *g_all_tasks;
static pthread_mutex_t g_alloc_mutex = PTHREAD_MUTEX_INITIALIZER;

void kshim_fail(const char *what, const char *file, int line)
{
	fprintf(stderr, "FATAL: %s at %s:%d\n", what, file, line);
	abort();
}

/* ---- memory --------------------------------------------------------------- */

void *kalloc(size_t n)
{
	void *p;

	kshim_may_sleep("kalloc under a spinlock");
	pthread_mutex_lock(&g_alloc_mutex);
	if (g_kshim_fail_allocs > 0 && g_kshim_fail_skip > 0) {
		g_kshim_fail_skip--;
	} else if (g_kshim_fail_allocs > 0) {
		g_kshim_fail_allocs--;
		pthread_mutex_unlock(&g_alloc_mutex);
		return NULL;
	}
	p = malloc(n ? n : 1);
	if (p) {
		memset(p, 0xA5, n); /* uninitialised reads show */
		g_kshim_allocs++;
	}
	pthread_mutex_unlock(&g_alloc_mutex);
	return p;
}

void kfree(void *p)
{
	kshim_may_sleep("kfree under a spinlock");
	if (!p)
		return;
	pthread_mutex_lock(&g_alloc_mutex);
	g_kshim_allocs--;
	pthread_mutex_unlock(&g_alloc_mutex);
	free(p);
}

/* ---- spinlocks ------------------------------------------------------------ */

void spin_lock_irqsave(spinlock_t *l, uint64_t *flags)
{
	/* Read unlocked, so atomically: only this thread can have stored
	 * its own id there, and it cannot be doing so right now. */
	if (__atomic_load_n(&l->held, __ATOMIC_ACQUIRE) &&
	    pthread_equal(__atomic_load_n(&l->owner, __ATOMIC_RELAXED),
			  pthread_self()))
		kshim_fail("spinlock taken twice", __FILE__, __LINE__);
	pthread_mutex_lock(&l->m);
	__atomic_store_n(&l->owner, pthread_self(), __ATOMIC_RELAXED);
	__atomic_store_n(&l->held, 1, __ATOMIC_RELEASE);
	*flags = (uint64_t)t_kshim_spin_depth++;
}

void spin_unlock_irqrestore(spinlock_t *l, uint64_t flags)
{
	if (!l->held || !pthread_equal(l->owner, pthread_self()))
		kshim_fail("spinlock released unheld", __FILE__, __LINE__);
	t_kshim_spin_depth--;
	if ((uint64_t)t_kshim_spin_depth != flags)
		kshim_fail("spinlocks released out of order", __FILE__,
			   __LINE__);
	__atomic_store_n(&l->held, 0, __ATOMIC_RELEASE);
	pthread_mutex_unlock(&l->m);
}

/* ---- tasks ---------------------------------------------------------------- */

struct ktask *kshim_current(void)
{
	if (!t_task) {
		/* Kept until kshim_teardown(): a thread's task outlives it
		 * so a test can still read its counters; not a kalloc, so
		 * not counted. */
		t_task = calloc(1, sizeof(*t_task));
		if (!t_task)
			kshim_fail("out of memory", __FILE__, __LINE__);
		pthread_mutex_lock(&g_wq_mutex);
		t_task->all_next = g_all_tasks;
		g_all_tasks = t_task;
		pthread_mutex_unlock(&g_wq_mutex);
	}
	return t_task;
}

void kshim_teardown(void)
{
	pthread_mutex_lock(&g_wq_mutex);
	while (g_all_tasks) {
		struct ktask *next = g_all_tasks->all_next;

		free(g_all_tasks);
		g_all_tasks = next;
	}
	pthread_mutex_unlock(&g_wq_mutex);
	t_task = NULL;
}

void kshim_signal(struct ktask *t)
{
	pthread_mutex_lock(&g_wq_mutex);
	t->sigpending = 1;
	pthread_cond_broadcast(&g_wq_cond);
	pthread_mutex_unlock(&g_wq_mutex);
}

void kshim_clear_signal(struct ktask *t)
{
	pthread_mutex_lock(&g_wq_mutex);
	t->sigpending = 0;
	pthread_mutex_unlock(&g_wq_mutex);
}

int kshim_sleepers(void)
{
	int n;

	pthread_mutex_lock(&g_wq_mutex);
	n = g_sleepers;
	pthread_mutex_unlock(&g_wq_mutex);
	return n;
}

void kshim_wait_sleepers(int n, int secs)
{
	struct timespec ts;
	int ok = 0;

	clock_gettime(CLOCK_REALTIME, &ts);
	ts.tv_sec += secs;
	pthread_mutex_lock(&g_wq_mutex);
	for (;;) {
		if (g_sleepers == n) {
			ok = 1;
			break;
		}
		if (pthread_cond_timedwait(&g_wq_cond, &g_wq_mutex, &ts) ==
		    ETIMEDOUT) {
			ok = g_sleepers == n;
			break;
		}
	}
	pthread_mutex_unlock(&g_wq_mutex);
	if (!ok) {
		fprintf(stderr, "expected %d sleepers, have %d\n", n,
			kshim_sleepers());
		kshim_fail("sleepers never reached the expected count",
			   __FILE__, __LINE__);
	}
}

/* ---- wait queues (g_wq_mutex held for the list helpers) ------------------- */

static void q_add(struct wq_waiter *w)
{
	struct wq_waiter **link = &w->head->first;

	while (*link)
		link = &(*link)->next;
	w->next = NULL;
	*link = w;
	w->queued = 1;
}

static void q_remove(struct wq_waiter *w)
{
	struct wq_waiter **link = &w->head->first;

	if (!w->queued)
		return;
	while (*link && *link != w)
		link = &(*link)->next;
	if (!*link)
		kshim_fail("queued waiter not on its queue", __FILE__,
			   __LINE__);
	*link = w->next;
	w->next = NULL;
	w->queued = 0;
}

void wq_waiter_init(struct wq_waiter *w, struct wait_queue_head *h,
		    uint64_t deadline_ns, int mode)
{
	kshim_may_sleep("wait under a spinlock");
	if (deadline_ns)
		kshim_fail("deadline not faked", __FILE__, __LINE__);
	memset(w, 0, sizeof(*w));
	w->head = h;
	w->task = kshim_current();
	w->mode = mode;
	w->inited = 1;
}

void wq_waiter_prepare(struct wq_waiter *w)
{
	kshim_may_sleep("wq_waiter_prepare under a spinlock");
	if (!w->inited)
		kshim_fail("waiter not initialised", __FILE__, __LINE__);
	pthread_mutex_lock(&g_wq_mutex);
	if (!w->queued)
		q_add(w);
	w->task->state = KT_BLOCKED;
	pthread_mutex_unlock(&g_wq_mutex);
}

void wq_waiter_finish(struct wq_waiter *w)
{
	pthread_mutex_lock(&g_wq_mutex);
	q_remove(w);
	w->task->state = KT_RUNNING;
	pthread_mutex_unlock(&g_wq_mutex);
}

static int signal_ends(const struct wq_waiter *w)
{
	return w->mode == WQ_WAIT_INTERRUPTIBLE && w->task->sigpending;
}

int wq_waiter_sleep(struct wq_waiter *w)
{
	struct ktask *t = w->task;
	int r = 0;

	kshim_may_sleep("sleep under a spinlock");
	if (t != kshim_current())
		kshim_fail("sleep by a task not the waiter's", __FILE__,
			   __LINE__);
	pthread_mutex_lock(&g_wq_mutex);
	if (signal_ends(w)) {
		q_remove(w);
		t->state = KT_RUNNING;
		t->restarts++;
		pthread_mutex_unlock(&g_wq_mutex);
		return -ERESTARTSYS;
	}
	if (t->state != KT_BLOCKED) {
		/* Woken between prepare and here: no sleep. */
		pthread_mutex_unlock(&g_wq_mutex);
		return 0;
	}
	if (!w->queued)
		kshim_fail("sleep without wq_waiter_prepare", __FILE__,
			   __LINE__);
	t->sleeps++;
	if (g_kshim_sleep_hook) {
		pthread_mutex_unlock(&g_wq_mutex);
		g_kshim_sleep_hook();
		pthread_mutex_lock(&g_wq_mutex);
		if (t->state == KT_BLOCKED && !signal_ends(w))
			kshim_fail("the wait would never end", __FILE__,
				   __LINE__);
	} else {
		struct timespec ts;

		clock_gettime(CLOCK_REALTIME, &ts);
		ts.tv_sec += KSHIM_SLEEP_LIMIT_S;
		g_sleepers++;
		pthread_cond_broadcast(&g_wq_cond); /* kshim_wait_sleepers */
		while (t->state == KT_BLOCKED && !signal_ends(w)) {
			if (pthread_cond_timedwait(&g_wq_cond, &g_wq_mutex,
						   &ts) == ETIMEDOUT &&
			    t->state == KT_BLOCKED && !signal_ends(w))
				kshim_fail("lost wake-up: sleeper never woken",
					   __FILE__, __LINE__);
		}
		g_sleepers--;
		pthread_cond_broadcast(&g_wq_cond);
	}
	if (signal_ends(w)) {
		q_remove(w);
		t->state = KT_RUNNING;
		t->restarts++;
		r = -ERESTARTSYS;
	}
	pthread_mutex_unlock(&g_wq_mutex);
	return r;
}

void kshim_wake_all(struct wait_queue_head *h)
{
	struct wq_waiter *w, *next;

	kshim_may_sleep("wake-up under a spinlock");
	pthread_mutex_lock(&g_wq_mutex);
	for (w = h->first; w; w = next) {
		next = w->next;
		if (w->task->state != KT_BLOCKED)
			continue;
		q_remove(w);
		w->task->state = KT_RUNNING;
		g_kshim_wakeups++;
	}
	pthread_cond_broadcast(&g_wq_cond);
	pthread_mutex_unlock(&g_wq_mutex);
}

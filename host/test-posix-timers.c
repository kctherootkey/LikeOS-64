/* Host test: the timers of timer_create() (built around the kernel's own file
 * by host/test-posix-timers.sh).
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- what the file needs from the kernel ------------------------------- */

typedef int clockid_t, ktimer_t;
struct k_timespec {
	int64_t tv_sec, tv_nsec;
};
struct k_itimerspec {
	struct k_timespec it_interval, it_value;
};
union k_sigval {
	int sival_int;
	void *sival_ptr;
};
struct k_sigevent {
	union k_sigval sigev_value;
	int sigev_signo, sigev_notify, sigev_tid;
};
typedef struct {
	int si_signo, si_code, si_timerid, si_overrun, si_int;
	void *si_ptr;
} siginfo_t;
struct posix_timer;
typedef struct pending_signal {
	int sig;
	siginfo_t info;
	struct pending_signal *next;
	struct posix_timer *timer;
} pending_signal_t;
enum { SIGEV_SIGNAL, SIGEV_NONE, SIGEV_THREAD, SIGEV_THREAD_ID = 4 };
enum { CLOCK_REALTIME, CLOCK_MONOTONIC, CLOCK_PROCESS_CPUTIME,
       CLOCK_THREAD_CPUTIME, CLOCK_MONOTONIC_RAW, CLOCK_REALTIME_COARSE,
       CLOCK_MONOTONIC_COARSE, CLOCK_BOOTTIME };
#define TIMER_ABSTIME 1
#define SI_TIMER -2
#define SIGALRM 14

typedef struct task {
	int id, tgid;
	bool has_exited, reaped, condemned;
	uint64_t utime_us, stime_us;
	int pins;
} task_t;

static int fails;
#define CHECK(c)                                                        \
	do {                                                            \
		if (!(c)) {                                             \
			printf("FAIL %s:%d: %s\n", __func__, __LINE__, #c); \
			if (++fails > 20)                               \
				exit(1);                                \
		}                                                       \
	} while (0)

typedef struct {
	int held;
	const char *name;
} spinlock_t;
#define SPINLOCK_INIT(n) { 0, n }
static spinlock_t g_task_list_lock;
static void spin_lock_irqsave(spinlock_t *l, uint64_t *fl)
{
	if (l->held++)
		abort();
	*fl = 0x200;
}
static void spin_unlock_irqrestore(spinlock_t *l, uint64_t fl)
{
	if (--l->held || fl != 0x200)
		abort();
}
#define WARN_ON(c) CHECK(!(c))
#define kcalloc calloc
#define kfree free
#define mm_memset memset

/* Two processes: 10 with the threads 10 and 11, and 74 (in the same
 * bucket). */
static task_t tasks[] = { { .id = 10, .tgid = 10 },
			  { .id = 11, .tgid = 10 },
			  { .id = 74, .tgid = 74 } };
static task_t *cur = &tasks[0];
static task_t *sched_current(void)
{
	return cur;
}
static task_t *sched_find_task_by_id_locked(uint32_t id)
{
	if (!g_task_list_lock.held)
		abort();
	for (int i = 0; i < 3; i++)
		if (tasks[i].id == (int)id)
			return &tasks[i];
	return NULL;
}
static bool sched_task_pin(task_t *t)
{
	return ++t->pins;
}
static void sched_task_unpin(task_t *t)
{
	t->pins--;
}

/* The clock. */
static uint64_t mono = 1000000000ull, wall = 1700000000000000000ull;
static uint64_t hrtimer_now_ns(void)
{
	return mono;
}
static uint64_t timer_realtime_offset_ns(uint64_t now)
{
	(void)now;
	return wall;
}
static uint64_t timer_us_per_tick(void)
{
	return 5000;
}

typedef struct hrtimer {
	uint64_t expires_ns;
	void (*fn)(struct hrtimer *);
	void *arg;
	struct hrtimer *next;
	int armed;
} hrtimer_t;
static hrtimer_t *armed;
static unsigned long fired;
static void hrtimer_init(hrtimer_t *t, void (*fn)(hrtimer_t *), void *arg)
{
	memset(t, 0, sizeof(*t));
	t->fn = fn;
	t->arg = arg;
}
static int hrtimer_cancel(hrtimer_t *t)
{
	for (hrtimer_t **p = &armed; *p; p = &(*p)->next)
		if (*p == t) {
			*p = t->next;
			t->armed = 0;
			return 1;
		}
	return 0;
}
static void hrtimer_start(hrtimer_t *t, uint64_t at)
{
	CHECK(!t->armed);
	t->expires_ns = at;
	t->armed = 1;
	t->next = armed;
	armed = t;
}
/* Time passes; timers fire in order, up to `late' late. */
static void advance(uint64_t ns, uint64_t late)
{
	uint64_t end = mono + ns;

	for (;;) {
		hrtimer_t *t, *first = NULL;

		for (t = armed; t; t = t->next)
			if (!first || t->expires_ns < first->expires_ns)
				first = t;
		if (!first || first->expires_ns > end)
			break;
		if (first->expires_ns + late > mono)
			mono = first->expires_ns + late;
		if (mono > end)
			mono = end;
		hrtimer_cancel(first);
		fired++;
		first->fn(first);
	}
	mono = end;
}

/* Signals: one queue, for the process and all its threads. */
static bool ignored, gone;
static int last_target;
static pending_signal_t *pending;
static int queue_signal(pending_signal_t **node)
{
	if (gone)
		return -ESRCH;
	if (!ignored) {
		pending_signal_t **p = &pending;

		while (*p)
			p = &(*p)->next;
		(*node)->next = NULL;
		*p = *node;
		*node = NULL;
	}
	return 0;
}

struct posix_timer;
int posix_timer_overrun_of(struct posix_timer *pt);
void posix_timer_node_free(struct posix_timer *pt);
static int sched_signal_process_node(int pid, int sig, pending_signal_t **node)
{
	CHECK((*node)->sig == sig && (*node)->info.si_signo == sig);
	last_target = pid;
	return queue_signal(node);
}
static int signal_send_node(task_t *t, int sig, pending_signal_t **node)
{
	CHECK((*node)->sig == sig && t->pins);
	last_target = t->id;
	return queue_signal(node);
}
static void task_proc_cputime(task_t *t, uint64_t *us, uint64_t *st)
{
	*us = *st = 0;
	for (int i = 0; i < 3; i++)
		if (tasks[i].tgid == t->tgid) {
			*us += tasks[i].utime_us;
			*st += tasks[i].stime_us;
		}
}

#include "timers.inc"

/* ---- the program ------------------------------------------------------- */

#define MS 1000000ll

/* Take the oldest signal: its timer's id, or 0. */
static int take(siginfo_t *info)
{
	pending_signal_t *p = pending;

	if (!p)
		return 0;
	pending = p->next;
	*info = p->info;
	info->si_overrun = posix_timer_overrun_of(p->timer);
	posix_timer_node_free(p->timer);
	return info->si_timerid;
}

static struct k_itimerspec its(int64_t value, int64_t interval)
{
	struct k_itimerspec v = { to_spec(interval), to_spec(value) };

	return v;
}

static int64_t ns(struct k_timespec t)
{
	return t.tv_sec * NSEC + t.tv_nsec;
}

static int make(clockid_t clock, int notify)
{
	struct k_sigevent sev = { .sigev_signo = 34, .sigev_notify = notify };
	int id = -1;

	sev.sigev_value.sival_ptr = (void *)0x123456789abcull;
	sev.sigev_tid = 11;
	CHECK(posix_timer_create(cur, clock, &sev, &id) == 0 && id > 0);
	return id;
}

static void set(int id, int flags, int64_t value, int64_t interval)
{
	struct k_itimerspec v = its(value, interval);

	CHECK(posix_timer_settime(cur, id, flags, &v, NULL) == 0);
}

static int64_t left(int id, int64_t *interval)
{
	struct k_itimerspec v = { { -1, -1 }, { -1, -1 } };

	CHECK(posix_timer_gettime(cur, id, &v) == 0);
	if (interval)
		*interval = ns(v.it_interval);
	return ns(v.it_value);
}

static void nothing_left(void)
{
	siginfo_t i;

	posix_timers_drop(10);
	posix_timers_drop(74);
	while (take(&i))
		;
	CHECK(!armed && !g_cpu_timers);
	for (int b = 0; b < BUCKETS; b++)
		CHECK(!g_buckets[b]);
}

static void test_one_shot(void)
{
	siginfo_t i;
	int id = make(CLOCK_MONOTONIC, SIGEV_SIGNAL);
	int64_t iv;

	CHECK(left(id, NULL) == 0);
	set(id, 0, 50 * MS, 0);
	advance(20 * MS, 0);
	CHECK(left(id, &iv) == 30 * MS && iv == 0);
	CHECK(!pending);
	advance(30 * MS, 0);
	CHECK(last_target == 10 && left(id, NULL) == 0);
	CHECK(take(&i) == id && i.si_overrun == 0 && i.si_code == SI_TIMER &&
	      i.si_signo == 34 && i.si_ptr == (void *)0x123456789abcull &&
	      i.si_int == (int)0x56789abc);
	advance(1000 * MS, 0);
	CHECK(!pending && !armed);

	/* No description: SIGALRM with the timer's number. */
	CHECK(posix_timer_create(cur, CLOCK_BOOTTIME, NULL, &id) == 0);
	set(id, 0, 1, 0);
	advance(1, 0);
	CHECK(take(&i) == id && i.si_signo == SIGALRM && i.si_int == id);

	/* To a thread. */
	id = make(CLOCK_MONOTONIC, SIGEV_THREAD_ID);
	set(id, 0, 1, 0);
	advance(1, 0);
	CHECK(last_target == 11 && take(&i) == id);
	tasks[1].has_exited = true;
	set(id, 0, 1, 1);
	advance(MS, 0);
	CHECK(!pending && !armed);
	tasks[1].has_exited = false;
	nothing_left();
	CHECK(!tasks[0].pins && !tasks[1].pins);
}

static void test_periodic(void)
{
	siginfo_t i;
	int id = make(CLOCK_MONOTONIC, SIGEV_SIGNAL);
	int64_t iv;

	set(id, 0, 10 * MS, 10 * MS);
	advance(10 * MS, 0);
	CHECK(take(&i) == id && i.si_overrun == 0);
	CHECK(left(id, &iv) == 10 * MS && iv == 10 * MS);
	/* Nobody takes it: one is queued, and the timer costs nothing. */
	fired = 0;
	advance(75 * MS, 0);
	CHECK(fired == 1 && pending && !pending->next);
	CHECK(left(id, NULL) == 5 * MS);
	CHECK(posix_timer_getoverrun(cur, id) == 0);
	CHECK(take(&i) == id && i.si_overrun == 6);
	CHECK(posix_timer_getoverrun(cur, id) == 6);
	/* It goes on in step. */
	advance(5 * MS, 0);
	CHECK(take(&i) == id && i.si_overrun == 0);
	CHECK(posix_timer_getoverrun(cur, id) == 0);
	/* The interrupt came late. */
	advance(40 * MS, 25 * MS);
	CHECK(take(&i) == id && i.si_overrun == 3);
	/* More than the count can say. */
	set(id, 0, 1, 1);
	advance(4ll * NSEC, 0);
	CHECK(take(&i) == id && i.si_overrun == 0x7fffffff);

	/* Set anew while its signal is queued: that counts for nothing. */
	set(id, 0, 10 * MS, 10 * MS);
	advance(45 * MS, 0);
	set(id, 0, 10 * MS, 10 * MS);
	CHECK(posix_timer_getoverrun(cur, id) == 0);
	CHECK(take(&i) == id && i.si_overrun == 0);
	advance(10 * MS, 0);
	CHECK(take(&i) == id && i.si_overrun == 0);
	advance(15 * MS, 0);
	set(id, 0, 10 * MS, 10 * MS);
	advance(35 * MS, 0);
	CHECK(pending && !pending->next);
	CHECK(take(&i) == id && i.si_overrun == 2);
	/* Setting returns what was, and takes the overrun count back. */
	{
		struct k_itimerspec v = its(0, 7), old;

		CHECK(posix_timer_settime(cur, id, 0, &v, &old) == 0);
		CHECK(ns(old.it_value) == 5 * MS &&
		      ns(old.it_interval) == 10 * MS);
		CHECK(left(id, &iv) == 0 && iv == 0 && !armed);
		CHECK(posix_timer_getoverrun(cur, id) == 0);
	}
	nothing_left();
}

static void test_ignored(void)
{
	siginfo_t i;
	int id = make(CLOCK_MONOTONIC, SIGEV_SIGNAL);

	/* Not more often than the tick, however short the period. */
	ignored = true;
	set(id, 0, 1000, 1000);
	fired = 0;
	advance(100 * MS, 0);
	CHECK(fired >= 19 && fired <= 21 && !pending);
	/* And it is running when the program comes to want the signal. */
	ignored = false;
	advance(5 * MS, 0);
	CHECK(take(&i) == id);
	gone = true;
	advance(10 * MS, 0);
	CHECK(!armed);
	gone = false;
	nothing_left();
}

static void test_wall_clock(void)
{
	siginfo_t i;
	int abs = make(CLOCK_REALTIME, SIGEV_SIGNAL);
	int rel = make(CLOCK_REALTIME, SIGEV_SIGNAL);
	int mon = make(CLOCK_MONOTONIC, SIGEV_SIGNAL);

	set(abs, TIMER_ABSTIME, (int64_t)(mono + wall) + 100 * MS, 0);
	set(rel, 0, 100 * MS, 0);
	set(mon, TIMER_ABSTIME, (int64_t)mono + 100 * MS, 0);
	CHECK(left(abs, NULL) == 100 * MS && left(rel, NULL) == 100 * MS &&
	      left(mon, NULL) == 100 * MS);
	wall += 60 * MS;
	posix_timers_clock_set();
	CHECK(left(abs, NULL) == 40 * MS && left(rel, NULL) == 100 * MS);
	advance(40 * MS, 0);
	CHECK(take(&i) == abs && !pending);
	advance(60 * MS, 0);
	CHECK(take(&i) && take(&i) && !pending);
	/* Set back, and the timer interrupt already under way. */
	set(abs, TIMER_ABSTIME, (int64_t)(mono + wall) + 100 * MS, 0);
	wall -= 50 * MS;
	advance(100 * MS, 0);
	CHECK(!pending);
	advance(50 * MS, 0);
	CHECK(take(&i) == abs);
	/* In the past: at once. */
	set(abs, TIMER_ABSTIME, 1, 0);
	set(mon, TIMER_ABSTIME, 1, 0);
	advance(0, 0);
	CHECK(take(&i) && take(&i));
	nothing_left();
}

static void cpu(int t, uint64_t us)
{
	task_t *was = cur;

	cur = &tasks[t];
	cur->utime_us += us - us / 3;
	cur->stime_us += us / 3;
	posix_timers_cpu_tick(cur);
	cur = was;
}

static void test_cpu_clocks(void)
{
	siginfo_t i;
	int proc = make(CLOCK_PROCESS_CPUTIME, SIGEV_SIGNAL);
	int own = make(CLOCK_THREAD_CPUTIME, SIGEV_SIGNAL);
	int other = make(0x40000000 | 11, SIGEV_SIGNAL);

	set(proc, 0, 20 * MS, 20 * MS);
	set(own, 0, 20 * MS, 0);
	set(other, 0, 20 * MS, 0);
	CHECK(!armed);
	advance(1000 * MS, 0);
	cpu(2, 50000); /* somebody else's time */
	CHECK(!pending && left(proc, NULL) == 20 * MS);
	cpu(0, 10000);
	CHECK(left(own, NULL) == 10 * MS && left(other, NULL) == 20 * MS);
	cpu(1, 10000);
	CHECK(take(&i) == proc && !pending);
	cpu(0, 10000);
	CHECK(take(&i) == own && !pending);
	cpu(1, 10000);
	CHECK(take(&i) && take(&i) && !pending);
	cpu(1, 65000);
	cpu(1, 5000);
	CHECK(take(&i) == proc && i.si_overrun == 2 && !pending);
	nothing_left();
	/* More than one tick handles. */
	for (int n = 0; n < 20; n++)
		set(make(CLOCK_PROCESS_CPUTIME, SIGEV_SIGNAL), 0, MS, 0);
	for (int n = 0; n < 3; n++)
		cpu(0, 5000);
	for (int n = 0; n < 20; n++)
		CHECK(take(&i));
	CHECK(!pending);
	nothing_left();
}

static void test_refusals(void)
{
	struct k_itimerspec ok = its(1, 0), v = ok;
	int id = make(CLOCK_MONOTONIC, SIGEV_SIGNAL), x, n;

	CHECK(posix_timer_create(cur, 99, NULL, &x) == -EINVAL);
	CHECK(posix_timer_create(cur, -1, NULL, &x) == -EINVAL);
	CHECK(posix_timer_create(cur, 0x40000000 | 74, NULL, &x) == -EINVAL);
	CHECK(posix_timer_create(cur, CLOCK_MONOTONIC_RAW, NULL, &x) ==
	      -EOPNOTSUPP);
	v.it_value.tv_nsec = NSEC;
	CHECK(posix_timer_settime(cur, id, 0, &v, NULL) == -EINVAL);
	v = ok;
	v.it_interval.tv_nsec = -1;
	CHECK(posix_timer_settime(cur, id, 0, &v, NULL) == -EINVAL);
	v = ok;
	v.it_value.tv_sec = -1;
	CHECK(posix_timer_settime(cur, id, 0, &v, NULL) == -EINVAL);
	/* The farthest there is. */
	v = ok;
	v.it_value.tv_sec = INT64_MAX;
	v.it_interval.tv_sec = INT64_MAX;
	CHECK(posix_timer_settime(cur, id, 0, &v, NULL) == 0 &&
	      left(id, NULL) > INT64_MAX / 2);

	/* Another process's, and none. */
	cur = &tasks[2];
	posix_timers_drop(74);
	CHECK(posix_timer_settime(cur, id, 0, &ok, NULL) == -EINVAL);
	CHECK(posix_timer_gettime(cur, id, &v) == -EINVAL);
	CHECK(posix_timer_getoverrun(cur, id) == -EINVAL);
	CHECK(posix_timer_delete(cur, id) == -EINVAL);
	cur = &tasks[0];
	CHECK(posix_timer_delete(cur, 0) == -EINVAL);
	CHECK(posix_timer_delete(cur, id) == 0);
	CHECK(posix_timer_delete(cur, id) == -EINVAL);

	for (n = 0; n < 2000; n++)
		if (posix_timer_create(cur, 0, NULL, &x))
			break;
	CHECK(n == PROCESS_MAX);
	cur = &tasks[2];
	CHECK(posix_timer_create(cur, 0, NULL, &x) == 0);
	cur = &tasks[0];
	nothing_left();
}

static void test_no_signal(void)
{
	int id = make(CLOCK_MONOTONIC, SIGEV_NONE);

	set(id, 0, 10 * MS, 0);
	CHECK(!armed && left(id, NULL) == 10 * MS);
	advance(20 * MS, 0);
	CHECK(left(id, NULL) == 0);
	set(id, 0, 10 * MS, 10 * MS);
	advance(25 * MS, 0);
	CHECK(left(id, NULL) == 5 * MS && !pending);
	nothing_left();
}

/* Everything at random.  Every expiry of a periodic timer is told about: with
 * a signal, or in the overrun count of one. */
static void test_random(void)
{
	struct {
		int id;
		int64_t start, first, interval, told;
	} t[6] = { 0 };

	for (int step = 0; step < 300000; step++) {
		int k = rand() % 6;
		siginfo_t i;

		switch (rand() % 8) {
		case 0:
			if (t[k].id && rand() % 4 == 0) {
				CHECK(!posix_timer_delete(cur, t[k].id));
				t[k].id = 0;
			} else if (!t[k].id) {
				t[k].id = make(rand() % 2, SIGEV_SIGNAL);
				t[k].start = 0;
			}
			break;
		case 1:
			if (!t[k].id)
				break;
			t[k].start = (int64_t)mono;
			t[k].first = 1 + rand() % (20 * MS);
			t[k].interval = 1 + rand() % (20 * MS);
			set(t[k].id, 0, t[k].first, t[k].interval);
			/* A signal from before is not counted. */
			for (pending_signal_t *p = pending; p; p = p->next)
				if (p->info.si_timerid == t[k].id)
					t[k].start = 0;
			t[k].told = 0;
			break;
		case 2:
			if (t[k].id && t[k].start) {
				int64_t gone = (int64_t)mono - t[k].start;
				int64_t l = left(t[k].id, NULL);
				int64_t want = gone < t[k].first ?
					t[k].first - gone :
					t[k].interval - (gone - t[k].first) %
								t[k].interval;

				CHECK(l == want);
			}
			break;
		case 3:
		case 4: {
			int id = take(&i), n;

			for (n = 0; n < 6 && t[n].id != id; n++)
				;
			if (!id || n == 6 || !t[n].start)
				break;
			t[n].told += 1 + i.si_overrun;
			CHECK(t[n].told == ((int64_t)mono - t[n].start -
					    t[n].first) / t[n].interval + 1);
			break;
		}
		default:
			advance((uint64_t)(rand() % (10 * MS)),
				rand() % 2 ? (uint64_t)(rand() % MS) : 0);
		}
	}
	nothing_left();
}

int main(void)
{
	test_one_shot();
	test_periodic();
	test_ignored();
	test_wall_clock();
	test_cpu_clocks();
	test_refusals();
	test_no_signal();
	test_random();
	printf("test-posix-timers: %s\n", fails ? "FAILED" : "all passed");
	return fails != 0;
}

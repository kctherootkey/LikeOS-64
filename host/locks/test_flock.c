// LikeOS - flock(2) host tests: the lock table of kernel/fs/flock.c
//
// Owners stand for open file descriptions: a struct ofd with a reference
// count, shared by "dup" and "fork" (a reference more) and released to
// flock_release_owner() when the last reference goes -- what vfs_close()
// does.  Files are (dev, ino) pairs.  Blocking requests run on real
// threads; the fakes (kshim.c) fail the test on a lost wake-up, a sleep
// or allocation under the spinlock, or a wait that could never end.
//
// Copyright (C) 2026 The LikeOS Project

#include "kshim.h"
#include <kernel/fs/flock.h>

#include <sched.h>
#include <time.h>
#include <unistd.h>

static int g_checks, g_failed;

#define CHECK(c)                                                        \
	do {                                                            \
		g_checks++;                                             \
		if (!(c)) {                                             \
			g_failed++;                                     \
			fprintf(stderr, "  FAIL %s:%d: %s\n", __FILE__, \
				__LINE__, #c);                          \
		}                                                       \
	} while (0)

/* ---- open file descriptions ------------------------------------------------ */

struct ofd {
	int refs;
};

static struct ofd *ofd_open(void)
{
	struct ofd *o = calloc(1, sizeof(*o));

	if (!o)
		abort();
	o->refs = 1;
	return o;
}

/* dup(), fork(): one more reference to the same description. */
static void ofd_get(struct ofd *o)
{
	__atomic_add_fetch(&o->refs, 1, __ATOMIC_ACQ_REL);
}

/* close(): the last reference releases the locks, as vfs_close() does. */
static void ofd_put(struct ofd *o)
{
	if (__atomic_sub_fetch(&o->refs, 1, __ATOMIC_ACQ_REL) == 0) {
		flock_release_owner(o);
		free(o);
	}
}

static int lk(struct ofd *o, uint64_t ino, int type, int nb)
{
	return flock_set(o, 1, ino, type, nb);
}

static int held(struct ofd *o, uint64_t ino)
{
	return flock_query(o, 1, ino);
}

static void end_test(const char *name, long allocs0)
{
	CHECK(flock_count() == 0);
	CHECK(!flock_any());
	CHECK(g_kshim_allocs == allocs0);
	CHECK(kshim_sleepers() == 0);
	printf("%-44s %s\n", name, g_failed ? "(failures so far)" : "ok");
}

static void sleep_ms(int ms)
{
	struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };

	nanosleep(&ts, NULL);
}

/* ---- a blocking request on its own thread ---------------------------------- */

struct req {
	pthread_t th;
	struct ofd *o;
	uint64_t dev, ino;
	int type;
	int result;
	int done;
	struct ktask *task;
	int task_ready;
	long order; /* when it finished, by g_order */
};

static long g_order;

static void *req_main(void *arg)
{
	struct req *q = arg;

	__atomic_store_n(&q->task, kshim_current(), __ATOMIC_RELEASE);
	__atomic_store_n(&q->task_ready, 1, __ATOMIC_RELEASE);
	q->result = flock_set(q->o, q->dev, q->ino, q->type, 0);
	q->order = __atomic_add_fetch(&g_order, 1, __ATOMIC_ACQ_REL);
	__atomic_store_n(&q->done, 1, __ATOMIC_RELEASE);
	return NULL;
}

static void req_start(struct req *q, struct ofd *o, uint64_t ino, int type)
{
	memset(q, 0, sizeof(*q));
	q->o = o;
	q->dev = 1;
	q->ino = ino;
	q->type = type;
	q->result = 12345;
	if (pthread_create(&q->th, NULL, req_main, q) != 0)
		abort();
	while (!__atomic_load_n(&q->task_ready, __ATOMIC_ACQUIRE))
		sleep_ms(1);
}

static int req_done(struct req *q)
{
	return __atomic_load_n(&q->done, __ATOMIC_ACQUIRE);
}

static int req_join(struct req *q)
{
	pthread_join(q->th, NULL);
	return q->result;
}

/* ---- the tests ------------------------------------------------------------- */

static void test_parse(void)
{
	long a0 = g_kshim_allocs;
	int type = -1, nb = -1;

	CHECK(flock_parse_cmd(LOCK_SH, &type, &nb) == 0 && type == FLOCK_SH &&
	      nb == 0);
	CHECK(flock_parse_cmd(LOCK_EX | LOCK_NB, &type, &nb) == 0 &&
	      type == FLOCK_EX && nb == 1);
	CHECK(flock_parse_cmd(LOCK_UN, &type, &nb) == 0 && type == 0);
	CHECK(flock_parse_cmd(LOCK_UN | LOCK_NB, &type, &nb) == 0 && type == 0);
	CHECK(flock_parse_cmd(0, &type, &nb) == -EINVAL);
	CHECK(flock_parse_cmd(LOCK_NB, &type, &nb) == -EINVAL);
	CHECK(flock_parse_cmd(LOCK_SH | LOCK_EX, &type, &nb) == -EINVAL);
	CHECK(flock_parse_cmd(LOCK_SH | LOCK_UN, &type, &nb) == -EINVAL);
	CHECK(flock_parse_cmd(LOCK_SH | 16, &type, &nb) == -EINVAL);
	CHECK(flock_parse_cmd(LOCK_EX | LOCK_READ, &type, &nb) == -EINVAL);
	CHECK(flock_parse_cmd(0x80000000u | LOCK_SH, &type, &nb) == -EINVAL);
	/* The old share modes: accepted and ignored. */
	CHECK(flock_parse_cmd(LOCK_MAND | LOCK_READ, &type, &nb) == 1);
	CHECK(flock_parse_cmd(LOCK_MAND | LOCK_RW, &type, &nb) == 1);
	CHECK(flock_parse_cmd(LOCK_MAND, &type, &nb) == 1);
	CHECK(flock_set((void *)1, 1, 1, 7, 0) == -EINVAL);
	end_test("operation word", a0);
}

static void test_conflicts(void)
{
	long a0 = g_kshim_allocs;
	struct ofd *a = ofd_open(), *b = ofd_open(), *c = ofd_open();

	/* Shared with shared. */
	CHECK(!flock_any());
	CHECK(lk(a, 10, FLOCK_SH, 1) == 0);
	CHECK(flock_any());
	CHECK(lk(b, 10, FLOCK_SH, 1) == 0);
	CHECK(held(a, 10) == FLOCK_SH && held(b, 10) == FLOCK_SH);
	/* Exclusive against shared, in both directions. */
	CHECK(lk(c, 10, FLOCK_EX, 1) == -EAGAIN);
	CHECK(held(c, 10) == 0);
	CHECK(lk(a, 10, 0, 0) == 0);
	CHECK(lk(b, 10, 0, 0) == 0);
	CHECK(lk(c, 10, FLOCK_EX, 1) == 0);
	CHECK(lk(a, 10, FLOCK_SH, 1) == -EAGAIN);
	CHECK(lk(b, 10, FLOCK_EX, 1) == -EAGAIN);
	/* Same mode again by the holder: success, still one record. */
	CHECK(lk(c, 10, FLOCK_EX, 1) == 0);
	CHECK(lk(c, 10, FLOCK_EX, 0) == 0);
	CHECK(flock_count() == 1);
	/* Unlocking what is not held is success and changes nothing. */
	CHECK(lk(a, 10, 0, 0) == 0);
	CHECK(lk(a, 11, 0, 1) == 0);
	CHECK(held(c, 10) == FLOCK_EX);
	/* Other files are independent: another inode, the same inode
	 * number on another device. */
	CHECK(lk(a, 11, FLOCK_EX, 1) == 0);
	CHECK(flock_set(b, 2, 10, FLOCK_EX, 1) == 0);
	CHECK(flock_set(b, 2, 10, 0, 0) == 0);
	/* One description, two files: two locks. */
	CHECK(lk(c, 11, FLOCK_SH, 1) == -EAGAIN);
	CHECK(lk(c, 12, FLOCK_SH, 1) == 0);
	CHECK(held(c, 10) == FLOCK_EX && held(c, 12) == FLOCK_SH);
	ofd_put(a);
	ofd_put(b);
	ofd_put(c);
	end_test("conflicts, same-mode relock, unlock", a0);
}

static void test_conversion(void)
{
	long a0 = g_kshim_allocs;
	struct ofd *a = ofd_open(), *b = ofd_open(), *c = ofd_open();

	/* Upgrade alone: fine. */
	CHECK(lk(a, 20, FLOCK_SH, 1) == 0);
	CHECK(lk(a, 20, FLOCK_EX, 1) == 0);
	CHECK(held(a, 20) == FLOCK_EX && flock_count() == 1);
	/* Downgrade lets another shared holder in. */
	CHECK(lk(b, 20, FLOCK_SH, 1) == -EAGAIN);
	CHECK(lk(a, 20, FLOCK_SH, 1) == 0);
	CHECK(lk(b, 20, FLOCK_SH, 1) == 0);
	/* Upgrade against another shared holder with LOCK_NB: fails, and
	 * the shared lock is gone -- the old lock is dropped first. */
	CHECK(lk(a, 20, FLOCK_EX, 1) == -EAGAIN);
	CHECK(held(a, 20) == 0);
	CHECK(lk(b, 20, FLOCK_EX, 1) == 0); /* b is alone now */
	CHECK(lk(c, 20, FLOCK_SH, 1) == -EAGAIN);
	ofd_put(a);
	ofd_put(b);
	ofd_put(c);
	end_test("conversion drops the old lock first", a0);
}

static void test_sharing(void)
{
	long a0 = g_kshim_allocs;
	struct ofd *p = ofd_open(), *other = ofd_open();

	CHECK(lk(p, 30, FLOCK_EX, 1) == 0);
	/* dup() and fork(): the same description, the same lock. */
	ofd_get(p); /* dup */
	ofd_get(p); /* fork: the child's copy */
	CHECK(lk(p, 30, FLOCK_EX, 1) == 0); /* "the child" locks: no-op */
	CHECK(flock_count() == 1);
	/* Closing some of the descriptors keeps it. */
	ofd_put(p);
	ofd_put(p);
	CHECK(lk(other, 30, FLOCK_SH, 1) == -EAGAIN);
	/* Any holder can convert it, for all of them. */
	CHECK(lk(p, 30, FLOCK_SH, 1) == 0);
	CHECK(lk(other, 30, FLOCK_SH, 1) == 0);
	CHECK(lk(other, 30, 0, 0) == 0);
	CHECK(lk(p, 30, FLOCK_EX, 1) == 0);
	/* The last close releases. */
	ofd_put(p);
	CHECK(flock_count() == 0);
	CHECK(lk(other, 30, FLOCK_EX, 1) == 0);
	/* LOCK_UN through any descriptor releases for all of them. */
	ofd_get(other);
	CHECK(lk(other, 30, 0, 0) == 0);
	CHECK(flock_count() == 0);
	ofd_put(other);
	/* A release of a description that never locked anything. */
	flock_release_owner(&a0);
	ofd_put(other);
	end_test("dup/fork sharing, release on last put", a0);
}

static struct ofd *g_hook_holder;
static int g_hook_calls;

static void hook_release_holder(void)
{
	g_hook_calls++;
	ofd_put(g_hook_holder); /* the holder's last close */
}

static void test_wait_single_thread(void)
{
	long a0 = g_kshim_allocs;
	struct ofd *h = ofd_open(), *w = ofd_open();
	struct ktask *me = kshim_current();
	long sleeps0 = me->sleeps;

	CHECK(lk(h, 40, FLOCK_EX, 1) == 0);
	g_hook_holder = h;
	g_hook_calls = 0;
	g_kshim_sleep_hook = hook_release_holder;
	CHECK(lk(w, 40, FLOCK_EX, 0) == 0); /* sleeps once, then has it */
	g_kshim_sleep_hook = NULL;
	CHECK(g_hook_calls == 1 && me->sleeps == sleeps0 + 1);
	CHECK(held(w, 40) == FLOCK_EX);
	ofd_put(w);
	end_test("blocking wait ends at the last close", a0);
}

static void test_signal(void)
{
	long a0 = g_kshim_allocs;
	struct ofd *h = ofd_open(), *w = ofd_open();
	struct req q;

	CHECK(lk(h, 50, FLOCK_EX, 1) == 0);
	/* A signal already pending: the wait ends before sleeping. */
	kshim_signal(kshim_current());
	CHECK(lk(w, 50, FLOCK_SH, 0) == -ERESTARTSYS);
	kshim_clear_signal(kshim_current());
	CHECK(held(w, 50) == 0);
	/* A signal to a sleeper. */
	req_start(&q, w, 50, FLOCK_EX);
	kshim_wait_sleepers(1, 10);
	kshim_signal(q.task);
	CHECK(req_join(&q) == -ERESTARTSYS);
	CHECK(held(w, 50) == 0 && held(h, 50) == FLOCK_EX);
	/* A conversion interrupted while waiting holds nothing. */
	CHECK(lk(h, 50, FLOCK_SH, 1) == 0); /* downgrade */
	CHECK(lk(w, 50, FLOCK_SH, 1) == 0);
	req_start(&q, w, 50, FLOCK_EX);
	kshim_wait_sleepers(1, 10);
	CHECK(held(w, 50) == 0); /* dropped before waiting */
	kshim_signal(q.task);
	CHECK(req_join(&q) == -ERESTARTSYS);
	CHECK(held(w, 50) == 0);
	/* Lock free when the signal is seen: taken, not failed. */
	CHECK(lk(h, 50, FLOCK_EX, 1) == 0);
	req_start(&q, w, 50, FLOCK_SH);
	kshim_wait_sleepers(1, 10);
	CHECK(lk(h, 50, 0, 0) == 0); /* wakes it ... */
	kshim_signal(q.task); /* ... and a signal arrives too */
	CHECK(req_join(&q) == 0);
	CHECK(held(w, 50) == FLOCK_SH);
	ofd_put(h);
	ofd_put(w);
	end_test("signals end the wait (-ERESTARTSYS)", a0);
}

static void test_wakeups(void)
{
	long a0 = g_kshim_allocs;
	struct ofd *h = ofd_open(), *x = ofd_open();
	struct ofd *s[3];
	struct req qs[3], qx;

	for (int i = 0; i < 3; i++)
		s[i] = ofd_open();
	CHECK(lk(h, 60, FLOCK_EX, 1) == 0);
	for (int i = 0; i < 3; i++)
		req_start(&qs[i], s[i], 60, FLOCK_SH);
	kshim_wait_sleepers(3, 10);
	req_start(&qx, x, 60, FLOCK_EX);
	kshim_wait_sleepers(4, 10);
	/* An unrelated file's release wakes nobody for good. */
	{
		struct ofd *u = ofd_open();

		CHECK(lk(u, 61, FLOCK_EX, 1) == 0);
		ofd_put(u);
		kshim_wait_sleepers(4, 10);
		CHECK(!req_done(&qx));
	}
	/* The holder's downgrade lets every shared waiter in; the
	 * exclusive one sleeps on. */
	CHECK(lk(h, 60, FLOCK_SH, 0) == 0);
	for (int i = 0; i < 3; i++)
		CHECK(req_join(&qs[i]) == 0);
	kshim_wait_sleepers(1, 10);
	CHECK(!req_done(&qx));
	for (int i = 0; i < 3; i++)
		CHECK(held(s[i], 60) == FLOCK_SH);
	/* Shared holders leave one by one; the exclusive waiter gets it
	 * only after the last. */
	ofd_put(h);
	ofd_put(s[0]);
	CHECK(lk(s[1], 60, 0, 0) == 0);
	sleep_ms(50);
	CHECK(!req_done(&qx));
	ofd_put(s[2]);
	CHECK(req_join(&qx) == 0);
	CHECK(held(x, 60) == FLOCK_EX);
	ofd_put(s[1]);
	ofd_put(x);
	end_test("wake-ups: all shared waiters, then exclusive", a0);
}

static void test_exclusive_handoff(void)
{
	long a0 = g_kshim_allocs;
	enum { N = 6 };
	struct ofd *h = ofd_open(), *o[N];
	struct req q[N];
	int seen[N] = { 0 };

	CHECK(lk(h, 70, FLOCK_EX, 1) == 0);
	for (int i = 0; i < N; i++) {
		o[i] = ofd_open();
		req_start(&q[i], o[i], 70, FLOCK_EX);
	}
	kshim_wait_sleepers(N, 10);
	ofd_put(h);
	/* Exactly one gets it at a time; each release hands it on. */
	for (int round = 0; round < N; round++) {
		int owner = -1, n = 0;

		/* Until one of them holds it and the rest sleep again. */
		for (int tries = 0; tries < 10000; tries++) {
			owner = -1;
			n = 0;
			for (int i = 0; i < N; i++)
				if (!seen[i] && held(o[i], 70) == FLOCK_EX) {
					owner = i;
					n++;
				}
			if (n && kshim_sleepers() == N - 1 - round)
				break;
			CHECK(n <= 1);
			sleep_ms(1);
		}
		CHECK(n == 1);
		if (owner < 0)
			break;
		CHECK(!seen[owner]);
		seen[owner] = 1;
		CHECK(req_join(&q[owner]) == 0);
		/* Every other time LOCK_UN hands it on, not the close. */
		if (round & 1)
			CHECK(lk(o[owner], 70, 0, 0) == 0);
		ofd_put(o[owner]);
	}
	for (int i = 0; i < N; i++)
		CHECK(seen[i]);
	end_test("exclusive hand-off, one at a time", a0);
}

/* A release racing the waiter's first look: it must not be lost whichever
 * side of the waiter's queueing it lands on. */
static void test_release_race(void)
{
	long a0 = g_kshim_allocs;
	struct ofd *w = ofd_open();
	unsigned seed = 99;

	for (int i = 0; i < 300; i++) {
		struct ofd *h = ofd_open();
		struct req q;

		CHECK(lk(h, 75, FLOCK_EX, 1) == 0);
		req_start(&q, w, 75, FLOCK_EX);
		{
			struct timespec ts = { 0, (long)(rand_r(&seed) % 3000) *
							  1000L };

			nanosleep(&ts, NULL);
		}
		ofd_put(h); /* the release, at a random point of its wait */
		CHECK(req_join(&q) == 0);
		CHECK(lk(w, 75, 0, 0) == 0);
	}
	ofd_put(w);
	end_test("release racing the first look: never lost", a0);
}

static void test_many(void)
{
	long a0 = g_kshim_allocs;
	enum { FILES = 20000 };
	struct ofd **o = calloc(FILES, sizeof(*o));
	struct ofd *shared = ofd_open();
	int bad = 0;

	for (int i = 0; i < FILES; i++) {
		o[i] = ofd_open();
		if (lk(o[i], 1000 + (uint64_t)i, (i & 1) ? FLOCK_SH : FLOCK_EX,
		       1) != 0)
			bad++;
	}
	CHECK(bad == 0);
	CHECK(flock_count() == FILES);
	/* One description locking many files (its own records only go). */
	for (int i = 0; i < 100; i++)
		if (flock_set(shared, 9, (uint64_t)i, FLOCK_EX, 1) != 0)
			bad++;
	CHECK(bad == 0);
	for (int i = 0; i < FILES; i += 2)
		CHECK(lk(shared, 1000 + (uint64_t)i, FLOCK_SH, 1) == -EAGAIN);
	ofd_put(shared);
	CHECK(flock_count() == FILES);
	for (int i = 0; i < FILES; i++)
		ofd_put(o[i]);
	free(o);
	end_test("20000 locks held at once, no table limit", a0);
}

static void test_enolck(void)
{
	long a0 = g_kshim_allocs;
	struct ofd *a = ofd_open(), *b = ofd_open();

	CHECK(lk(a, 80, FLOCK_SH, 1) == 0);
	g_kshim_fail_allocs = 1;
	CHECK(lk(b, 80, FLOCK_SH, 1) == -ENOLCK);
	g_kshim_fail_allocs = 1;
	/* An unlock needs no memory. */
	CHECK(lk(a, 80, 0, 0) == 0);
	g_kshim_fail_allocs = 0;
	CHECK(held(a, 80) == 0 && held(b, 80) == 0);
	ofd_put(a);
	ofd_put(b);
	end_test("allocation failure: -ENOLCK, nothing changed", a0);
}

/* ---- stress: many threads, few files, every operation ---------------------- */

enum { S_THREADS = 8, S_FILES = 3, S_ITERS = 4000 };

static int g_readers[S_FILES], g_writers[S_FILES];
static int g_violations;
static int g_stop_signals;
static struct ktask *g_stress_tasks[S_THREADS];

static void hold_a_moment(unsigned *seed)
{
	if ((rand_r(seed) & 7) == 0)
		sched_yield();
}

static void enter(int f, int type, unsigned *seed)
{
	if (type == FLOCK_EX) {
		if (__atomic_add_fetch(&g_writers[f], 1, __ATOMIC_ACQ_REL) != 1 ||
		    __atomic_load_n(&g_readers[f], __ATOMIC_ACQUIRE) != 0)
			__atomic_add_fetch(&g_violations, 1, __ATOMIC_RELAXED);
	} else {
		__atomic_add_fetch(&g_readers[f], 1, __ATOMIC_ACQ_REL);
		if (__atomic_load_n(&g_writers[f], __ATOMIC_ACQUIRE) != 0)
			__atomic_add_fetch(&g_violations, 1, __ATOMIC_RELAXED);
	}
	hold_a_moment(seed);
}

static void leave(int f, int type)
{
	if (type == FLOCK_EX)
		__atomic_sub_fetch(&g_writers[f], 1, __ATOMIC_ACQ_REL);
	else if (type == FLOCK_SH)
		__atomic_sub_fetch(&g_readers[f], 1, __ATOMIC_ACQ_REL);
}

static void *stress_main(void *arg)
{
	int id = (int)(intptr_t)arg;
	unsigned seed = 0x9e3779b9u * (unsigned)(id + 1);
	struct ktask *me = kshim_current();
	struct ofd *o = ofd_open();
	int f = 0, have = 0; /* the mode o holds on file f */

	__atomic_store_n(&g_stress_tasks[id], me, __ATOMIC_RELEASE);
	for (int it = 0; it < S_ITERS; it++) {
		int op = rand_r(&seed) % 10;
		int want = (rand_r(&seed) & 1) ? FLOCK_EX : FLOCK_SH;
		int nb = (rand_r(&seed) % 4) == 0;
		int r;

		if (op < 2 && have) {
			/* close of the description: releases */
			leave(f, have);
			ofd_put(o);
			o = ofd_open();
			have = 0;
			continue;
		}
		if (op < 4 && have) {
			leave(f, have);
			if (flock_set(o, 1, (uint64_t)f, 0, 0) != 0)
				__atomic_add_fetch(&g_violations, 1,
						   __ATOMIC_RELAXED);
			have = 0;
			continue;
		}
		if (!have)
			f = rand_r(&seed) % S_FILES;
		if (have == want)
			continue;
		/* A conversion drops the old lock first: leave before. */
		if (have)
			leave(f, have);
		r = flock_set(o, 1, (uint64_t)f, want, nb);
		if (r == 0) {
			have = want;
			enter(f, have, &seed);
		} else {
			if (r == -ERESTARTSYS)
				kshim_clear_signal(me);
			else if (!(nb && r == -EAGAIN))
				__atomic_add_fetch(&g_violations, 1,
						   __ATOMIC_RELAXED);
			/* Holding nothing after a failed request. */
			if (flock_query(o, 1, (uint64_t)f) != 0)
				__atomic_add_fetch(&g_violations, 1,
						   __ATOMIC_RELAXED);
			have = 0;
		}
	}
	if (have)
		leave(f, have);
	ofd_put(o);
	return NULL;
}

static void *signaller_main(void *arg)
{
	unsigned seed = 4242;

	(void)arg;
	while (!__atomic_load_n(&g_stop_signals, __ATOMIC_ACQUIRE)) {
		struct ktask *t = __atomic_load_n(
			&g_stress_tasks[rand_r(&seed) % S_THREADS],
			__ATOMIC_ACQUIRE);

		if (t)
			kshim_signal(t);
		sleep_ms(1);
	}
	return NULL;
}

static void test_stress(void)
{
	long a0 = g_kshim_allocs;
	pthread_t th[S_THREADS], sig;
	long restarts = 0, sleeps = 0;

	if (pthread_create(&sig, NULL, signaller_main, NULL) != 0)
		abort();
	for (int i = 0; i < S_THREADS; i++)
		if (pthread_create(&th[i], NULL, stress_main,
				   (void *)(intptr_t)i) != 0)
			abort();
	for (int i = 0; i < S_THREADS; i++)
		pthread_join(th[i], NULL);
	__atomic_store_n(&g_stop_signals, 1, __ATOMIC_RELEASE);
	pthread_join(sig, NULL);
	for (int i = 0; i < S_THREADS; i++) {
		restarts += g_stress_tasks[i]->restarts;
		sleeps += g_stress_tasks[i]->sleeps;
		kshim_clear_signal(g_stress_tasks[i]);
	}
	CHECK(g_violations == 0);
	CHECK(sleeps > 0);
	for (int f = 0; f < S_FILES; f++)
		CHECK(g_readers[f] == 0 && g_writers[f] == 0);
	printf("  stress: %d threads x %d ops, %ld sleeps, %ld signal ends, "
	       "%ld wake-ups\n",
	       S_THREADS, S_ITERS, sleeps, restarts, g_kshim_wakeups);
	end_test("stress: exclusion holds, no lost wake-up", a0);
}

int main(void)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	test_parse();
	test_conflicts();
	test_conversion();
	test_sharing();
	test_wait_single_thread();
	test_signal();
	test_wakeups();
	test_exclusive_handoff();
	test_release_race();
	test_many();
	test_enolck();
	test_stress();
	kshim_teardown();
	printf("%d checks, %d failed\n", g_checks, g_failed);
	return g_failed ? 1 : 0;
}

/*
 * The libc's read-write lock with threads and futexes of the build machine.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#define _GNU_SOURCE
#include <errno.h>
#include <linux/futex.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

/* The layout every program was built with. */
typedef struct {
	volatile int state, waiters_readers, waiters_writers, writer_tid, pshared;
} rw_t;

int lk_pthread_rwlock_rdlock(rw_t *);
int lk_pthread_rwlock_tryrdlock(rw_t *);
int lk_pthread_rwlock_timedrdlock(rw_t *, const struct timespec *);
int lk_pthread_rwlock_wrlock(rw_t *);
int lk_pthread_rwlock_trywrlock(rw_t *);
int lk_pthread_rwlock_timedwrlock(rw_t *, const struct timespec *);
int lk_pthread_rwlock_unlock(rw_t *);
int lk_pthread_rwlock_destroy(rw_t *);

static atomic_long calls;

static long futex(volatile int *u, int op, int v, const struct timespec *t)
{
	atomic_fetch_add(&calls, 1);
	return syscall(SYS_futex, u, op, v, t, NULL, FUTEX_BITSET_MATCH_ANY);
}

int lk_futex_wait(volatile int *u, int v, const struct timespec *t)
{
	return futex(u, FUTEX_WAIT_PRIVATE, v, t);
}
int lk_futex_wait_shared(volatile int *u, int v, const struct timespec *t)
{
	return futex(u, FUTEX_WAIT, v, t);
}
int lk_futex_wake(volatile int *u, int n)
{
	return futex(u, FUTEX_WAKE_PRIVATE, n, NULL);
}
int lk_futex_wake_shared(volatile int *u, int n)
{
	return futex(u, FUTEX_WAKE, n, NULL);
}
int lk___futex_wait_deadline(volatile int *u, int v, const struct timespec *t,
			     int clk, int shared)
{
	(void)clk;
	return futex(u, FUTEX_WAIT_BITSET | FUTEX_CLOCK_REALTIME |
				(shared ? 0 : FUTEX_PRIVATE_FLAG), v, t);
}
int *lk___errno_location(void)
{
	return __errno_location();
}
int lk_gettid(void)
{
	return gettid();
}
/* The barrier and spin lock functions of the same file are not used. */
int lk_sched_yield(void)
{
	return sched_yield();
}

static _Thread_local unsigned seed;
static unsigned rnd(void)
{
	seed = seed * 1103515245 + 12345;
	return seed >> 16;
}
void lk_test_yield(void)
{
	unsigned r = rnd() & 15;

	if (r == 0)
		sched_yield();
	else if (r < 4)
		for (volatile int i = 0; i < 200; i++)
			;
}

static int failed;
static void check(int ok, const char *what)
{
	printf("%s %s\n", ok ? "ok  " : "FAIL", what);
	failed |= !ok;
}

static struct timespec in_us(long us)
{
	struct timespec t;

	clock_gettime(CLOCK_REALTIME, &t);
	t.tv_nsec += us * 1000;
	t.tv_sec += t.tv_nsec / 1000000000;
	t.tv_nsec %= 1000000000;
	return t;
}

#define THREADS 8
static rw_t lock;
static int inside_w, guarded[2];
static atomic_int inside_r, wrong, stop;
static atomic_long done[THREADS];

static void *worker(void *arg)
{
	long id = (long)arg;

	seed = (unsigned)id * 7919 + (unsigned)time(NULL);
	while (!stop) {
		unsigned r = rnd();
		struct timespec t = in_us(rnd() % 60);
		int err = 0, write = r % 3 == 0;

		switch (r / 3 % 4) {
		case 0:
			err = write ? lk_pthread_rwlock_trywrlock(&lock) :
				      lk_pthread_rwlock_tryrdlock(&lock);
			break;
		case 1:
			err = write ? lk_pthread_rwlock_timedwrlock(&lock, &t) :
				      lk_pthread_rwlock_timedrdlock(&lock, &t);
			break;
		default:
			err = write ? lk_pthread_rwlock_wrlock(&lock) :
				      lk_pthread_rwlock_rdlock(&lock);
		}
		if (err) {
			if (err != EBUSY && err != ETIMEDOUT)
				wrong++;
			done[id]++;
			continue;
		}
		if (write) {
			if (inside_w++ || inside_r)
				wrong++;
			guarded[0]++;
			if (r & 64)
				sched_yield();
			guarded[1]++;
			inside_w--;
		} else {
			inside_r++;
			if (inside_w || guarded[0] != guarded[1])
				wrong++;
			if (r & 64)
				sched_yield();
			inside_r--;
		}
		if (lk_pthread_rwlock_unlock(&lock))
			wrong++;
		done[id]++;
	}
	return NULL;
}

/* Every thread has to go on; one that hangs sleeps on a free lock. */
static void stress(int shared, int seconds)
{
	pthread_t th[THREADS];
	long before[THREADS] = { 0 };
	int stuck = 0;
	char what[80];

	memset(&lock, 0, sizeof(lock));
	lock.pshared = shared;
	stop = 0;
	for (long i = 0; i < THREADS; i++) {
		done[i] = 0;
		pthread_create(&th[i], NULL, worker, (void *)i);
	}
	for (int s = 0; s < seconds; s++) {
		sleep(1);
		for (int i = 0; i < THREADS; i++) {
			stuck |= done[i] == before[i];
			before[i] = done[i];
		}
	}
	stop = 1;
	for (int i = 0; i < THREADS; i++) {
		struct timespec t = in_us(5000000);

		stuck |= pthread_timedjoin_np(th[i], NULL, &t) != 0;
	}
	snprintf(what, sizeof(what), "%s: nobody left asleep",
		 shared ? "shared" : "private");
	check(!stuck, what);
	if (stuck)
		exit(1);
	check(!wrong, "a writer is alone, readers see whole updates");
	check(lock.state == 0 && !lock.waiters_readers && !lock.waiters_writers,
	      "the lock is free at the end");
}

static void *read_once(void *arg)
{
	lk_pthread_rwlock_rdlock(arg);
	lk_pthread_rwlock_unlock(arg);
	return NULL;
}
static void *write_once(void *arg)
{
	lk_pthread_rwlock_wrlock(arg);
	lk_pthread_rwlock_unlock(arg);
	return NULL;
}

/* The memory goes away as soon as the next owner has given the lock back;
 * the unlock of the first owner may still be under way. */
static rw_t *_Atomic handed;
static void *owner(void *arg)
{
	(void)arg;
	while (!stop) {
		rw_t *l = atomic_exchange(&handed, NULL);

		if (l)
			lk_pthread_rwlock_unlock(l);
	}
	return NULL;
}
static void destroy_after_unlock(int rounds)
{
	pthread_t th;

	stop = 0;
	pthread_create(&th, NULL, owner, NULL);
	for (int i = 0; i < rounds; i++) {
		rw_t *l = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
			       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

		lk_pthread_rwlock_wrlock(l); /* the thread gives it back */
		handed = l;
		if (i & 1)
			lk_pthread_rwlock_wrlock(l);
		else
			while (lk_pthread_rwlock_trywrlock(l))
				;
		lk_pthread_rwlock_unlock(l);
		if (lk_pthread_rwlock_destroy(l))
			wrong++;
		munmap(l, 4096);
	}
	stop = 1;
	pthread_join(th, NULL);
	check(!wrong, "the lock may go away right after an unlock");
}

int main(void)
{
	struct timespec past = { 1, 0 };
	pthread_t a, b;
	long n;

	setlinebuf(stdout);
	n = calls;
	for (int i = 0; i < 1000; i++) {
		lk_pthread_rwlock_rdlock(&lock);
		lk_pthread_rwlock_rdlock(&lock);
		lk_pthread_rwlock_unlock(&lock);
		lk_pthread_rwlock_unlock(&lock);
		lk_pthread_rwlock_wrlock(&lock);
		lk_pthread_rwlock_unlock(&lock);
		lk_pthread_rwlock_timedwrlock(&lock, &past);
		lk_pthread_rwlock_unlock(&lock);
	}
	printf("     %ld kernel calls\n", calls - n);
	check(calls == n, "no kernel call without waiters");
	check(lk_pthread_rwlock_unlock(&lock) == EPERM, "unlock of a free lock");

	lk_pthread_rwlock_rdlock(&lock);
	check(lk_pthread_rwlock_timedwrlock(&lock, &past) == ETIMEDOUT,
	      "a writer gives up");
	check(lk_pthread_rwlock_tryrdlock(&lock) == 0,
	      "and no longer keeps readers out");
	check(lk_pthread_rwlock_trywrlock(&lock) == EBUSY, "two readers inside");
	lk_pthread_rwlock_unlock(&lock);
	lk_pthread_rwlock_unlock(&lock);
	check(lk_pthread_rwlock_trywrlock(&lock) == 0, "free after both");
	check(lk_pthread_rwlock_timedrdlock(&lock, &past) == ETIMEDOUT,
	      "a reader gives up");
	check(lk_pthread_rwlock_destroy(&lock) == EBUSY, "destroy while held");
	pthread_create(&a, NULL, read_once, &lock);
	pthread_create(&b, NULL, write_once, &lock);
	usleep(50000);
	lk_pthread_rwlock_unlock(&lock);
	pthread_join(a, NULL);
	pthread_join(b, NULL);
	check(lk_pthread_rwlock_destroy(&lock) == 0, "waiters woken, free again");

	destroy_after_unlock(40000);
	stress(0, 6);
	stress(1, 4);
	return failed;
}

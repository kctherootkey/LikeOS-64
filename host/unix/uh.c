/* Host side of the local-socket harness (host/test-unix.sh): the C
 * library and threads, behind h_* functions the kernel-side files call
 * (the two worlds share no header).
 *
 * Copyright (C) 2026 The LikeOS Project */
#define _GNU_SOURCE
#include <pthread.h>
#include <sched.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static pthread_mutex_t g_m = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_c = PTHREAD_COND_INITIALIZER;

void *h_calloc(unsigned long n)
{
	return calloc(1, n);
}

void h_free(void *p)
{
	free(p);
}

void h_lock(void)
{
	pthread_mutex_lock(&g_m);
}

void h_unlock(void)
{
	pthread_mutex_unlock(&g_m);
}

/* Wait (g_m held) for a broadcast or 20 ms. */
void h_wait(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_REALTIME, &ts);
	ts.tv_nsec += 20 * 1000 * 1000;
	if (ts.tv_nsec >= 1000000000) {
		ts.tv_sec++;
		ts.tv_nsec -= 1000000000;
	}
	pthread_cond_timedwait(&g_c, &g_m, &ts);
}

void h_broadcast(void)
{
	pthread_cond_broadcast(&g_c);
}

void h_yield(void)
{
	sched_yield();
}

void h_usleep(unsigned long us)
{
	usleep(us);
}

unsigned long long h_now_ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (unsigned long long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

int h_vprintf(const char *fmt, va_list ap)
{
	int n = vprintf(fmt, ap);

	fflush(stdout);
	return n;
}

void h_abort(void)
{
	fflush(stdout);
	abort();
}

void h_exit(int code)
{
	fflush(stdout);
	exit(code);
}

struct h_thr {
	pthread_t t;
	void (*fn)(void *);
	void *arg;
};

static void *h_tramp(void *p)
{
	struct h_thr *h = p;

	h->fn(h->arg);
	return NULL;
}

void *h_thread(void (*fn)(void *), void *arg)
{
	struct h_thr *h = calloc(1, sizeof(*h));

	h->fn = fn;
	h->arg = arg;
	if (pthread_create(&h->t, NULL, h_tramp, h)) {
		free(h);
		return NULL;
	}
	return h;
}

void h_join(void *t)
{
	struct h_thr *h = t;

	pthread_join(h->t, NULL);
	free(h);
}

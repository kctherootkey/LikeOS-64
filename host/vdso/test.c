/*
 * Host test for the vDSO (kernel/ke/vdso_image.c, kernel/ke/vdso_data.h).
 *
 *  - The arithmetic: the TSC-to-nanoseconds conversion and the wall-clock
 *    offset against an independent 128-bit computation over many random
 *    inputs.
 *  - The sequence counter: a reader against a writer that keeps
 *    publishing; no copy the reader returns may mix two snapshots.
 *  - The vDSO's own code, run here against a page this test fills: every
 *    clock it answers must lie between the kernel's computation at a TSC
 *    reading taken just before the call and one taken just after it, with
 *    a writer publishing meanwhile.  Only the fast paths are taken (the
 *    page never asks for the system call), so no system call of the other
 *    system's numbering is ever made.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#define _GNU_SOURCE
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <cpuid.h>

#include <kernel/ke/vdso_data.h>

struct vd_timespec {
	int64_t tv_sec;
	int64_t tv_nsec;
};

struct vd_timeval {
	int64_t tv_sec;
	int64_t tv_usec;
};

/* The page the vDSO code reads (vdso_image.c declares it). */
struct vdso_data vdso_vvar __attribute__((visibility("hidden"), aligned(4096)));

int __vdso_clock_gettime(long clk, struct vd_timespec *ts);
int __vdso_gettimeofday(struct vd_timeval *tv, void *tz);
long __vdso_time(long *t);
int __vdso_getcpu(unsigned *cpu, unsigned *node, void *unused);
int __vdso_clock_getres(long clk, struct vd_timespec *res);

static unsigned long g_checks, g_fail;

#define CHECK(cond, ...)                                                     \
	do {                                                                 \
		g_checks++;                                                  \
		if (!(cond)) {                                               \
			if (g_fail++ < 20) {                                 \
				fprintf(stderr, "FAIL %s:%d: ", __FILE__,    \
					__LINE__);                           \
				fprintf(stderr, __VA_ARGS__);                \
				fputc('\n', stderr);                         \
			}                                                    \
		}                                                            \
	} while (0)

static uint64_t rng_state = 0x9E3779B97F4A7C15ULL;

static uint64_t rnd(void)
{
	uint64_t x = rng_state;

	x ^= x << 13;
	x ^= x >> 7;
	x ^= x << 17;
	return rng_state = x;
}

static uint64_t rnd_below(uint64_t n)
{
	return n ? rnd() % n : 0;
}

static uint64_t host_rdtsc(void)
{
	uint32_t lo, hi;

	__asm__ volatile("lfence\n\trdtsc" : "=a"(lo), "=d"(hi)::"memory");
	return ((uint64_t)hi << 32) | lo;
}

/* ---- independent computations ---------------------------------------- */

static uint64_t ref_mono_ns(uint64_t base_us, uint64_t base_cycles,
			    uint64_t hz, uint64_t tsc)
{
	unsigned __int128 d = (int64_t)(tsc - base_cycles) < 0 ?
				      0 : (uint64_t)(tsc - base_cycles);

	return (uint64_t)((unsigned __int128)base_us * 1000u +
			  d * 1000000000u / hz);
}

static int64_t ref_slewed(int64_t slew, uint64_t start, uint64_t mono)
{
	__int128 el, max, mag;

	if (!slew)
		return 0;
	el = mono > start ? (__int128)(mono - start) : 0;
	max = el * 500 / 1000000;
	mag = slew < 0 ? -(__int128)slew : slew;
	if (max >= mag)
		return slew;
	return slew < 0 ? (int64_t)-max : (int64_t)max;
}

static uint64_t ref_rt_ns(const struct vdso_time *t, uint64_t mono)
{
	__int128 v = (__int128)t->boot_epoch * 1000000000 + t->rt_adj_ns +
		     ref_slewed(t->rt_slew_ns, t->rt_slew_start_ns, mono) +
		     mono;

	return (uint64_t)v;
}

/* ---- the arithmetic --------------------------------------------------- */

static void test_math(void)
{
	for (int i = 0; i < 2000000; i++) {
		/* Rates from 1 MHz to 10 GHz, every rate shape. */
		uint64_t hz = 1000000ULL + rnd_below(10000000000ULL);
		uint64_t base_us = rnd_below(1ULL << 50);
		uint64_t base_cycles = rnd();
		uint64_t delta;

		switch (i & 3) {
		case 0: delta = rnd_below(hz); break; /* under a second */
		case 1: delta = rnd_below(hz * 100000ULL); break; /* days */
		case 2: delta = rnd() >> 4; break; /* centuries */
		default: /* around the base, before it included */
			delta = rnd_below(8) - 4;
			break;
		}
		uint64_t tsc = base_cycles + delta;
		uint64_t got = vdso_tsc_mono_ns(base_us, base_cycles, hz, tsc);
		uint64_t want = ref_mono_ns(base_us, base_cycles, hz, tsc);

		CHECK(got == want,
		      "mono hz=%llu base_us=%llu delta=%llu: %llu != %llu",
		      (unsigned long long)hz, (unsigned long long)base_us,
		      (unsigned long long)delta, (unsigned long long)got,
		      (unsigned long long)want);
	}

	/* Monotonic in the TSC reading. */
	for (int i = 0; i < 200000; i++) {
		uint64_t hz = 1000000ULL + rnd_below(6000000000ULL);
		uint64_t bc = rnd(), bu = rnd_below(1ULL << 40);
		uint64_t d = rnd_below(1ULL << 50);
		uint64_t a = vdso_tsc_mono_ns(bu, bc, hz, bc + d);
		uint64_t b = vdso_tsc_mono_ns(bu, bc, hz, bc + d + 1);

		CHECK(b >= a, "mono not monotonic at delta %llu",
		      (unsigned long long)d);
	}

	/* The slew and the wall-clock offset. */
	for (int i = 0; i < 2000000; i++) {
		struct vdso_time t;
		int64_t mag = (int64_t)rnd_below(3000000000ULL);
		uint64_t mono = rnd_below(1ULL << 60);

		memset(&t, 0, sizeof(t));
		t.boot_epoch = 1500000000ULL + rnd_below(1000000000ULL);
		t.rt_adj_ns = (int64_t)rnd_below(2000000000000ULL) -
			      1000000000000LL;
		t.rt_slew_ns = (i % 5 == 0) ? 0 : ((rnd() & 1) ? -mag : mag);
		switch (i & 3) {
		case 0: t.rt_slew_start_ns = mono + rnd_below(1000000); break;
		case 1: t.rt_slew_start_ns = mono - rnd_below(1000000000ULL); break;
		case 2: t.rt_slew_start_ns = mono - rnd_below(1ULL << 45); break;
		default: t.rt_slew_start_ns = mono; break;
		}

		int64_t s = vdso_rt_slewed(t.rt_slew_ns, t.rt_slew_start_ns,
					   mono);
		CHECK(s == ref_slewed(t.rt_slew_ns, t.rt_slew_start_ns, mono),
		      "slew %lld start %llu mono %llu: %lld != %lld",
		      (long long)t.rt_slew_ns,
		      (unsigned long long)t.rt_slew_start_ns,
		      (unsigned long long)mono, (long long)s,
		      (long long)ref_slewed(t.rt_slew_ns, t.rt_slew_start_ns,
					    mono));
		uint64_t off = vdso_rt_offset_ns(t.boot_epoch, t.rt_adj_ns,
						 t.rt_slew_ns,
						 t.rt_slew_start_ns, mono);
		CHECK(off + mono == ref_rt_ns(&t, mono),
		      "rt offset at mono %llu", (unsigned long long)mono);
	}
}

/* ---- the sequence counter --------------------------------------------- */

/* Snapshot k: every field a different function of k, so a copy that
 * mixes two snapshots cannot satisfy them all. */
static void snap_fill(struct vdso_time *t, uint64_t k)
{
	t->fallback = (uint32_t)(k * 3u + 1u);
	t->cpu_mode = (uint32_t)(k * 5u + 2u);
	t->tsc_hz = k * 7 + 3;
	t->base_cycles = k * 11 + 4;
	t->base_us = k * 13 + 5;
	t->boot_epoch = k * 17 + 6;
	t->rt_adj_ns = -(int64_t)(k * 19 + 7);
	t->rt_slew_ns = (int64_t)(k * 23 + 8);
	t->rt_slew_start_ns = k * 29 + 9;
	t->res_ns = k;
}

static int snap_valid(const struct vdso_time *t)
{
	struct vdso_time w;

	snap_fill(&w, t->res_ns);
	return memcmp(&w, t, sizeof(w)) == 0;
}

static struct vdso_data g_seq_page;
static volatile int g_stop;

/* The kernel's publication (vdso_publish_time): the snapshot written as
 * one structure between the two counter steps. */
static void publish(struct vdso_data *d, const struct vdso_time *t)
{
	vdso_write_begin(d);
	d->t = *t;
	vdso_write_end(d);
}

static void *seq_writer(void *arg)
{
	struct vdso_time t;
	uint64_t k = 1;

	(void)arg;
	while (!__atomic_load_n(&g_stop, __ATOMIC_RELAXED)) {
		snap_fill(&t, k++);
		publish(&g_seq_page, &t);
	}
	return NULL;
}

static void test_seqcount(void)
{
	pthread_t w;
	struct vdso_time t, first;
	uint64_t distinct = 0, last = 0;
	time_t until;

	snap_fill(&first, 0);
	publish(&g_seq_page, &first);
	g_stop = 0;
	if (pthread_create(&w, NULL, seq_writer, NULL)) {
		CHECK(0, "pthread_create");
		return;
	}
	until = time(NULL) + 3;
	for (unsigned long i = 0;; i++) {
		vdso_read(&g_seq_page, &t);
		CHECK(snap_valid(&t), "torn snapshot k=%llu",
		      (unsigned long long)t.res_ns);
		if (t.res_ns != last) {
			distinct++;
			last = t.res_ns;
		}
		if ((i & 0xFFF) == 0 && time(NULL) >= until && distinct > 1000)
			break;
	}
	__atomic_store_n(&g_stop, 1, __ATOMIC_RELAXED);
	pthread_join(w, NULL);
	printf("test-vdso: seqcount: %llu distinct snapshots seen\n",
	       (unsigned long long)distinct);
	CHECK(distinct > 1000, "reader saw too few snapshots: %llu",
	      (unsigned long long)distinct);
}

/* ---- the vDSO's code against the kernel's computation ------------------ */

#define TSC_HZ 2893456789ULL
#define SHIFT_US 123456789ULL /* the second snapshot's base moved by this */

static struct vdso_time g_live[2];

/* Two snapshots of one clock: the second's TSC base is SHIFT_US later on
 * the same line, so both give the same times (to within a nanosecond of
 * rounding) -- but a reading that mixed their fields would be SHIFT_US
 * off. */
static void live_setup(void)
{
	uint64_t now = host_rdtsc();

	memset(g_live, 0, sizeof(g_live));
	g_live[0].fallback = 0;
	g_live[0].cpu_mode = VDSO_CPU_RDTSCP;
	g_live[0].tsc_hz = TSC_HZ;
	/* Both bases in the past: 200 s and 77 s before now. */
	g_live[0].base_cycles = now - 200 * TSC_HZ;
	g_live[0].base_us = 1000000;
	g_live[0].boot_epoch = 1766000000ULL;
	g_live[0].rt_adj_ns = 250000000;
	g_live[0].rt_slew_ns = -40000000;
	g_live[0].rt_slew_start_ns = 3000000000ULL;
	g_live[0].res_ns = 1000;
	g_live[1] = g_live[0];
	/* SHIFT_US microseconds of clock later, on the same line. */
	g_live[1].base_cycles = g_live[0].base_cycles + SHIFT_US * TSC_HZ / 1000000ULL;
	g_live[1].base_us = g_live[0].base_us + SHIFT_US;
}

static void *live_writer(void *arg)
{
	uint64_t k = 0;

	(void)arg;
	while (!__atomic_load_n(&g_stop, __ATOMIC_RELAXED)) {
		/* The vDSO page carries cpu_mode as published at start;
		 * the kernel keeps it across publications. */
		publish(&vdso_vvar, &g_live[k++ & 1]);
	}
	return NULL;
}

static int host_has_rdtscp(void)
{
	unsigned a, b, c, d;

	if (!__get_cpuid(0x80000001, &a, &b, &c, &d))
		return 0;
	return (d >> 27) & 1;
}

static void test_live(void)
{
	pthread_t w;
	time_t until;
	unsigned long calls = 0;
	/* SHIFT_US * TSC_HZ is a whole number of cycles per microsecond only
	 * approximately; the two snapshots then differ by under one ns. */
	const uint64_t slack = 2;

	live_setup();
	publish(&vdso_vvar, &g_live[0]);
	g_stop = 0;
	if (pthread_create(&w, NULL, live_writer, NULL)) {
		CHECK(0, "pthread_create");
		return;
	}
	until = time(NULL) + 3;
	for (unsigned long i = 0;; i++) {
		struct vd_timespec ts;
		struct vd_timeval tv;
		const struct vdso_time *t = &g_live[0];
		long clk = (long)(i % 7);
		uint64_t t0, t1, lo, hi, got;
		int rc;

		if (clk == 2 || clk == 3)
			clk = 0; /* the CPU-time clocks are syscall-only */
		t0 = host_rdtsc();
		rc = __vdso_clock_gettime(clk, &ts);
		t1 = host_rdtsc();
		calls++;
		CHECK(rc == 0, "clock_gettime(%ld) = %d", clk, rc);
		CHECK(ts.tv_nsec >= 0 && ts.tv_nsec < 1000000000,
		      "tv_nsec %lld", (long long)ts.tv_nsec);
		got = (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
		lo = ref_mono_ns(t->base_us, t->base_cycles, t->tsc_hz, t0);
		hi = ref_mono_ns(t->base_us, t->base_cycles, t->tsc_hz, t1);
		if (clk == VDSO_CLOCK_REALTIME ||
		    clk == VDSO_CLOCK_REALTIME_COARSE) {
			lo = ref_rt_ns(t, lo);
			hi = ref_rt_ns(t, hi);
		}
		CHECK(got + slack >= lo && got <= hi + slack,
		      "clock %ld: %llu outside [%llu, %llu]", clk,
		      (unsigned long long)got, (unsigned long long)lo,
		      (unsigned long long)hi);

		t0 = host_rdtsc();
		rc = __vdso_gettimeofday(&tv, NULL);
		t1 = host_rdtsc();
		CHECK(rc == 0, "gettimeofday = %d", rc);
		lo = ref_rt_ns(t, ref_mono_ns(t->base_us, t->base_cycles,
					      t->tsc_hz, t0)) / 1000ULL;
		hi = ref_rt_ns(t, ref_mono_ns(t->base_us, t->base_cycles,
					      t->tsc_hz, t1)) / 1000ULL;
		got = (uint64_t)tv.tv_sec * 1000000ULL + (uint64_t)tv.tv_usec;
		CHECK(tv.tv_usec >= 0 && tv.tv_usec < 1000000, "tv_usec");
		CHECK(got + 1 >= lo && got <= hi + 1,
		      "gettimeofday %llu outside [%llu, %llu]",
		      (unsigned long long)got, (unsigned long long)lo,
		      (unsigned long long)hi);

		if ((i & 63) == 0) {
			long s1 = 0, s0;

			t0 = host_rdtsc();
			s0 = __vdso_time(&s1);
			t1 = host_rdtsc();
			lo = (ref_rt_ns(t, ref_mono_ns(t->base_us,
						       t->base_cycles,
						       t->tsc_hz, t0)) -
			      slack) / 1000000000ULL;
			hi = (ref_rt_ns(t, ref_mono_ns(t->base_us,
						       t->base_cycles,
						       t->tsc_hz, t1)) +
			      slack) / 1000000000ULL;
			CHECK(s0 == s1, "time() %ld vs *t %ld", s0, s1);
			CHECK((uint64_t)s0 >= lo && (uint64_t)s0 <= hi,
			      "time() %ld outside [%llu, %llu]", s0,
			      (unsigned long long)lo, (unsigned long long)hi);
			CHECK(__vdso_time(NULL) >= s0, "time(NULL)");
		}
		if ((i & 0xFFF) == 0 && time(NULL) >= until)
			break;
	}
	__atomic_store_n(&g_stop, 1, __ATOMIC_RELAXED);
	pthread_join(w, NULL);
	printf("test-vdso: live: %lu clock reads under a racing writer\n",
	       calls);

	/* clock_getres: the published resolution for every fast clock. */
	publish(&vdso_vvar, &g_live[0]);
	for (long clk = 0; clk < 8; clk++) {
		struct vd_timespec r = { -1, -1 };

		if (clk == 2 || clk == 3)
			continue;
		CHECK(__vdso_clock_getres(clk, &r) == 0, "getres %ld", clk);
		CHECK(r.tv_sec == 0 && r.tv_nsec == 1000, "getres %ld value",
		      clk);
		CHECK(__vdso_clock_getres(clk, NULL) == 0, "getres NULL");
	}

	/* getcpu: IA32_TSC_AUX's low 12 bits, pinned to one processor so
	 * the answer cannot change under the test. */
	if (host_has_rdtscp()) {
		cpu_set_t set;
		int cpu = sched_getcpu();

		CPU_ZERO(&set);
		CPU_SET(cpu, &set);
		if (cpu >= 0 && sched_setaffinity(0, sizeof(set), &set) == 0) {
			unsigned c = 9999, n = 9999;

			CHECK(__vdso_getcpu(&c, &n, NULL) == 0, "getcpu");
			CHECK(c == (unsigned)cpu && n == 0,
			      "getcpu %u/%u, expected %d/0", c, n, cpu);
			CHECK(__vdso_getcpu(NULL, NULL, NULL) == 0,
			      "getcpu NULL");
		}
	} else {
		printf("test-vdso: no RDTSCP on this host, getcpu not run\n");
	}
}

int main(void)
{
	test_math();
	test_seqcount();
	test_live();
	printf("test-vdso: %lu checks, %lu failures\n", g_checks, g_fail);
	return g_fail ? 1 : 0;
}

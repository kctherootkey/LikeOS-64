/*
 * Tests for the seeding of the kernel's random numbers.  See test-random.sh.
 * Each case starts in a process of its own, as the generator starts once.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <kernel/dev/rand/hwrand.h>
#include <kernel/dev/rand/random.h>

int printf(const char *, ...);
int fflush(void *);
int fork(void);
int waitpid(int, int *, int);
void _exit(int) __attribute__((noreturn));
int memcmp(const void *, const void *, size_t);
void *memcpy(void *, const void *, size_t);
int pipe(int[2]);
long read(int, void *, size_t);
long write(int, const void *, size_t);
int close(int);

static int fails, checks;
#define CHECK(cond, ...)                                            \
	do {                                                        \
		checks++;                                           \
		if (!(cond)) {                                      \
			fails++;                                    \
			printf("FAIL %s:%d: ", __FILE__, __LINE__); \
			printf(__VA_ARGS__);                        \
			printf("\n");                               \
		}                                                   \
	} while (0)

#ifdef REAL_PROCESSOR

int main(void)
{
	static const char *const name[] = { "RDSEED", "RDRAND" };

	for (int w = HW_RDSEED; w <= HW_RDRAND; w++) {
		uint64_t a = 0, b = 0;
		int got = 0;

		if (!hw_random_present((enum hw_random)w)) {
			printf("this processor has no %s\n", name[w]);
			continue;
		}
		for (int i = 0; i < 100000 && got < 2; i++)
			if (hw_random_try((enum hw_random)w, got ? &b : &a))
				got++;
		CHECK(got == 2 && a != b && a && ~a, "%s: %d, %llx %llx",
		      name[w], got, a, b);
	}
	CHECK(hw_jitter_sample() != hw_jitter_sample(), "no clock");
	printf("random, this processor: %d checks, %d failed\n", checks, fails);
	return fails != 0;
}

#else

/* ---- the processor ---- */
enum kind { ABSENT, GOOD, SLOW, DEAD, ONES, ZEROS, STUCK, LATE_STUCK };
static enum kind kind[2];
static unsigned long tries[2], gave[2];
static uint64_t hw_state, clock_now, clock_step;

bool hw_random_present(enum hw_random w)
{
	return kind[w] != ABSENT;
}

bool hw_random_try(enum hw_random w, uint64_t *v)
{
	tries[w]++;
	switch (kind[w]) {
	case SLOW:
		if (tries[w] % 60)
			return false;
		break;
	case DEAD:
		return false;
	case ONES:
		*v = ~0ULL;
		return true;
	case ZEROS:
		*v = 0;
		return true;
	case STUCK:
		*v = 0x1234567812345678ULL;
		return true;
	case LATE_STUCK:
		*v = gave[w]++ < 3 ? 0x1111111111111111ULL * gave[w] : 77;
		return true;
	default:
		break;
	}
	hw_state = hw_state * 6364136223846793005ULL + 1442695040888963407ULL;
	*v = hw_state ^ (hw_state >> 29);
	gave[w]++;
	return true;
}

uint64_t hw_jitter_sample(void)
{
	return clock_now += clock_step;
}

/* ---- the rest of the kernel ---- */
volatile uint32_t g_smp_up_mode;
void spin_report_stall(void *lock)
{
	(void)lock;
	CHECK(0, "a lock is taken twice");
}
void bug_report_atomic_sleep(void)
{
}
int copy_to_user(void *to, const void *from, size_t n)
{
	memcpy(to, from, n);
	return 0;
}
static int console_lines;
int kprintf(const char *fmt, ...)
{
	(void)fmt;
	return console_lines++;
}
void pointer_hash_init(void)
{
	uint8_t key[16];

	CHECK(random_get_bytes(key, sizeof(key), 0) == 16,
	      "not usable for the first caller");
}
int validate_user_ptr(uint64_t p, size_t n)
{
	(void)p;
	(void)n;
	return 1;
}
void *kalloc(size_t n)
{
	(void)n;
	return 0;
}
void kfree(void *p)
{
	(void)p;
}

int random_entropy_bits(void); /* appended to random.c by the script */

/* ---- the cases ---- */
struct outcome {
	uint8_t out[64];
	unsigned long tries[2];
	int fails, checks;
	int blocking; /* can 32 bytes for /dev/random be had at once? */
};

static struct outcome run(enum kind seed, enum kind rand, uint64_t hw,
			  uint64_t clock, const void *boot, size_t boot_len,
			  unsigned boot_bits)
{
	struct outcome o;
	int p[2], st;

	fflush(0);
	if (pipe(p))
		_exit(2);
	if (!fork()) {
		fails = checks = 0;
		kind[HW_RDSEED] = seed;
		kind[HW_RDRAND] = rand;
		hw_state = hw;
		clock_now = clock;
		clock_step = 25;
		if (boot_len)
			random_add_seed(boot, boot_len, boot_bits);
		random_init();
		CHECK(random_get_bytes(o.out, 64, 0) == 64, "refused");
		for (int i = 0; i < 2; i++)
			o.tries[i] = tries[i];
		/* A second start changes nothing. */
		random_init();
		CHECK(tries[0] == o.tries[0] && tries[1] == o.tries[1],
		      "seeded twice");
		o.blocking = random_entropy_bits() >= 256;
		o.fails = fails;
		o.checks = checks;
		if (write(p[1], &o, sizeof(o)) != sizeof(o))
			_exit(2);
		_exit(0);
	}
	close(p[1]);
	st = read(p[0], &o, sizeof(o)) == sizeof(o);
	close(p[0]);
	waitpid(-1, &p[0], 0);
	CHECK(st, "the case crashed (%d, %d)", seed, rand);
	if (!st)
		o.fails = o.checks = 0;
	fails += o.fails;
	checks += o.checks;
	return o;
}

static int same(const struct outcome *a, const struct outcome *b)
{
	return !memcmp(a->out, b->out, 64);
}

int main(void)
{
	static const enum kind broken[] = { DEAD, ONES, ZEROS, STUCK,
					    LATE_STUCK };
	struct outcome a, b;
	uint64_t boot[5] = { 1, 2, 3, 4, 5 };

	/* The processor's numbers get into what comes out. */
	a = run(GOOD, GOOD, 1, 100, 0, 0, 0);
	b = run(GOOD, GOOD, 2, 100, 0, 0, 0);
	CHECK(!same(&a, &b), "RDSEED is not used");
	CHECK(a.blocking, "RDSEED is not counted");
	CHECK(a.tries[HW_RDRAND] == 0, "RDRAND asked although RDSEED works");
	a = run(ABSENT, GOOD, 1, 100, 0, 0, 0);
	b = run(ABSENT, GOOD, 2, 100, 0, 0, 0);
	CHECK(!same(&a, &b) && a.blocking, "RDRAND is not used");
	a = run(SLOW, ABSENT, 1, 100, 0, 0, 0);
	CHECK(a.blocking && a.tries[HW_RDSEED] == 8 * 60,
	      "RDSEED that is slow: %lu tries", a.tries[HW_RDSEED]);

	/* Broken ones: given up soon, not counted, and the other is asked. */
	for (unsigned i = 0; i < sizeof(broken) / sizeof(broken[0]); i++) {
		a = run(broken[i], ABSENT, 1, 100, 0, 0, 0);
		CHECK(!a.blocking, "broken RDSEED %d counted", broken[i]);
		CHECK(a.tries[HW_RDSEED] <= 100, "broken RDSEED %d: %lu tries",
		      broken[i], a.tries[HW_RDSEED]);
		a = run(broken[i], GOOD, 1, 100, 0, 0, 0);
		b = run(broken[i], GOOD, 2, 100, 0, 0, 0);
		CHECK(a.blocking && !same(&a, &b),
		      "RDRAND not used beside broken RDSEED %d", broken[i]);
		a = run(ABSENT, broken[i], 1, 100, 0, 0, 0);
		CHECK(!a.blocking, "broken RDRAND %d counted", broken[i]);
	}

	/* Neither: it starts, on timing, and says that it is not much. */
	a = run(ABSENT, ABSENT, 1, 100, 0, 0, 0);
	b = run(ABSENT, ABSENT, 1, 101, 0, 0, 0);
	CHECK(!a.blocking && !same(&a, &b), "timing is not used");
	b = run(ABSENT, ABSENT, 1, 100, 0, 0, 0);
	CHECK(same(&a, &b), "the test itself is not repeatable");

	/* A seed from outside: every word of it counts, equal ones too. */
	for (int i = 0; i < 5; i++) {
		a = run(ABSENT, ABSENT, 1, 100, boot, sizeof(boot), 0);
		boot[i] ^= 1;
		b = run(ABSENT, ABSENT, 1, 100, boot, sizeof(boot), 0);
		CHECK(!same(&a, &b) && !a.blocking, "boot word %d", i);
	}
	{
		uint8_t twice[64] = { 7 };

		a = run(ABSENT, ABSENT, 1, 100, twice, 64, 0);
		twice[0] = 9;
		twice[32] = 7 ^ 9;
		b = run(ABSENT, ABSENT, 1, 100, twice, 64, 0);
		CHECK(!same(&a, &b), "parts of a seed cancel each other");
	}
	a = run(ABSENT, ABSENT, 1, 100, boot, 32, 256);
	CHECK(a.blocking, "a seed that counts is not counted");

	printf("random: %d checks, %d failed\n", checks, fails);
	return fails != 0;
}
#endif

/*
 * Tests for kernel/mm/layout.h: where the parts of a program go.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <kernel/mm/layout.h>

int printf(const char *, ...);
int puts(const char *);

static unsigned long long checks;
static int fails;
#define CHECK(cond, ...)                                            \
	do {                                                        \
		checks++;                                           \
		if (!(cond) && fails++ < 20) {                      \
			printf("FAIL %s:%d: ", __FILE__, __LINE__); \
			printf(__VA_ARGS__);                        \
			printf("\n");                               \
		}                                                   \
	} while (0)

static uint64_t seed = 0x123456789abcdefULL;
static uint64_t rnd64(void)
{
	uint64_t z = (seed += 0x9E3779B97F4A7C15ULL);

	z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
	z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
	return z ^ (z >> 31);
}

#define MB (1ULL << 20)

/* What must hold for every layout, with the largest vDSO there can be and
 * the largest program that is accepted. */
static void check_layout(const struct user_layout *l, unsigned bits)
{
	uint64_t stack_low = l->stack_top - l->stack_size;
	uint64_t program = 4 * LAYOUT_GB;

	CHECK(!(l->stack_top & 4095) && !(l->stack_size & 4095) &&
		      !(l->vdso & 4095) && !(l->mmap_ceiling & 4095) &&
		      !(l->pie_base & 4095) && !(l->heap_offset & 4095) &&
		      !(l->low_offset & 4095) && !(l->sp_offset & 15),
	      "alignment");
	CHECK(l->stack_top <= TASK_SIZE &&
		      TASK_SIZE - l->stack_top < 16 * LAYOUT_GB,
	      "stack top %llx", l->stack_top);
	CHECK(l->stack_size >= 2 * MB + 4096 && l->stack_size <= 256 * MB,
	      "stack size %llx", l->stack_size);
	CHECK(l->sp_offset < 8192, "sp offset %llx", l->sp_offset);
	CHECK(l->vdso + LAYOUT_VDSO_MAX + LAYOUT_GUARD <= stack_low,
	      "vdso %llx under the stack %llx", l->vdso, stack_low);
	CHECK(l->mmap_ceiling + LAYOUT_GUARD <= l->vdso,
	      "ceiling %llx under the vdso %llx", l->mmap_ceiling, l->vdso);
	/* Program and heap end far below what is mapped from the ceiling
	 * downwards: at least a terabyte is there for each. */
	CHECK(l->pie_base + program + l->heap_offset + (1ULL << 40) <
		      l->mmap_ceiling,
	      "program %llx, ceiling %llx (%u bits)", l->pie_base,
	      l->mmap_ceiling, bits);
	CHECK(l->pie_base >= LAYOUT_PIE_BASE, "pie %llx", l->pie_base);
	CHECK(l->heap_offset < LAYOUT_GB, "heap %llx", l->heap_offset);
	CHECK(l->low_offset < LAYOUT_LOW_RND, "low %llx", l->low_offset);
}

/* Random, but often with whole parts of it at their smallest or largest, so
 * that every part's extreme meets every other's. */
static uint64_t rnd_extreme(void)
{
	uint64_t v = rnd64(), how = rnd64();

	if (how & 1)
		v = (v & 0xffffffffULL) | (how & 2 ? ~0ULL << 32 : 0);
	if (how & 4)
		v = (v & ~0xffffffffULL) | (how & 8 ? 0xffffffffULL : 0);
	return v;
}

static const uint64_t limits[] = {
	0,	  1,	    4096,	65536,	    2 * MB - 1, 2 * MB,
	2 * MB + 1, 8 * MB, 8 * MB + 1, 64 * MB,    256 * MB,	256 * MB + 1,
	1ULL << 40, ~0ULL >> 1, ~0ULL - 4096, ~0ULL - 1, ~0ULL,
};
#define NLIMITS (sizeof(limits) / sizeof(limits[0]))

static void test_bounds(void)
{
	struct user_layout l;

	for (int i = 0; i < 6000000; i++) {
		uint64_t r[LAYOUT_RND_WORDS];
		uint64_t limit = limits[(unsigned)i % NLIMITS];
		unsigned bits = 28 + (unsigned)(i / 7) % 5;
		unsigned what = (unsigned)(i / 3) % 4;

		for (int k = 0; k < LAYOUT_RND_WORDS; k++)
			r[k] = rnd_extreme();
		layout_compute(&l, r, what, bits,
			       layout_stack_size(limit, limit == ~0ULL));
		check_layout(&l, bits);
		CHECK(l.pie_base - LAYOUT_PIE_BASE < 1ULL << (bits + 12),
		      "pie range, %u bits", bits);
	}
	/* Settings out of range are taken as the nearest one. */
	for (unsigned bits = 0; bits < 70; bits++) {
		uint64_t r[LAYOUT_RND_WORDS] = { ~0ULL, ~0ULL, ~0ULL };

		layout_compute(&l, r, 3, bits, 0);
		check_layout(&l, bits);
	}
}

static void test_stack_size(void)
{
	CHECK(layout_stack_size(~0ULL, 1) == 8 * MB, "unlimited");
	CHECK(layout_stack_size(0, 0) == 2 * MB + 4096, "none");
	CHECK(layout_stack_size(8 * MB, 0) == 8 * MB, "8 MB");
	CHECK(layout_stack_size(8 * MB - 1, 0) == 8 * MB, "rounded up");
	CHECK(layout_stack_size(~0ULL - 1, 0) == 256 * MB, "huge");
}

/* Without randomisation: the same every time, whatever was drawn. */
static void test_fixed(void)
{
	uint64_t a[LAYOUT_RND_WORDS] = { 1, 2, 3 };
	uint64_t b[LAYOUT_RND_WORDS] = { ~0ULL, ~5ULL, ~9ULL };
	struct user_layout l, m;

	layout_compute(&l, a, 0, 32, 8 * MB);
	layout_compute(&m, b, 0, 28, 8 * MB);
	CHECK(l.stack_top == m.stack_top && l.vdso == m.vdso &&
		      l.mmap_ceiling == m.mmap_ceiling &&
		      l.pie_base == m.pie_base && !l.heap_offset &&
		      !m.heap_offset && !l.sp_offset && !m.sp_offset &&
		      !l.low_offset && !m.low_offset,
	      "not the same");
	CHECK(l.stack_top == TASK_SIZE && l.pie_base == LAYOUT_PIE_BASE,
	      "not at the end");
	/* Setting 1: the heap is right behind the program. */
	layout_compute(&l, b, LAYOUT_RANDOM, 32, 8 * MB);
	CHECK(!l.heap_offset && l.pie_base != LAYOUT_PIE_BASE, "setting 1");
}

/* Every bit that is promised is 1 half of the time, whatever the others are,
 * and the bits of no two parts go together. */
#define PARTS 7
static const char *const part_name[PARTS] = { "stack", "vdso-ceiling", "ceiling",
					      "pie",   "heap",	       "sp",
					      "low" };
static void test_even(unsigned rnd_bits)
{
	enum { N = 400000 };
	static unsigned ones[PARTS][64], both[PARTS][64][PARTS];
	const unsigned nbits[PARTS] = { 22, 18, rnd_bits, rnd_bits, 18, 9, 13 };
	static unsigned bucket[PARTS][256];
	unsigned total = 0;

	for (int p = 0; p < PARTS; p++) {
		for (int b = 0; b < 64; b++)
			ones[p][b] = 0;
		for (int b = 0; b < 64 * PARTS; b++)
			both[p][b / PARTS][b % PARTS] = 0;
		for (int b = 0; b < 256; b++)
			bucket[p][b] = 0;
		total += nbits[p];
	}
	CHECK(total <= LAYOUT_RND_WORDS * 64, "%u bits from %u", total,
	      LAYOUT_RND_WORDS * 64);
	for (int i = 0; i < N; i++) {
		uint64_t r[LAYOUT_RND_WORDS], v[PARTS];
		struct user_layout l;

		for (int k = 0; k < LAYOUT_RND_WORDS; k++)
			r[k] = rnd64();
		layout_compute(&l, r, 3, rnd_bits, 8 * MB);
		v[0] = (TASK_SIZE - l.stack_top) >> 12;
		v[1] = (l.vdso - l.mmap_ceiling - LAYOUT_GUARD) >> 12;
		v[2] = (TASK_SIZE - LAYOUT_TOP_ROOM(8 * MB) - l.mmap_ceiling) >>
		       12;
		v[3] = (l.pie_base - LAYOUT_PIE_BASE) >> 12;
		v[4] = l.heap_offset >> 12;
		v[5] = l.sp_offset >> 4;
		v[6] = l.low_offset >> 12;
		for (int p = 0; p < PARTS; p++) {
			CHECK(v[p] < 1ULL << nbits[p], "%s range", part_name[p]);
			bucket[p][v[p] >> (nbits[p] - 8)]++;
			for (unsigned b = 0; b < nbits[p]; b++) {
				unsigned one = (v[p] >> b) & 1;
				int o = (p + 1 + i % (PARTS - 1)) % PARTS;

				ones[p][b] += one;
				both[p][b][o] +=
					one ^ ((v[o] >> (b % nbits[o])) & 1);
			}
		}
	}
	/* Half of N, give or take six standard deviations. */
	for (int p = 0; p < PARTS; p++) {
		for (unsigned b = 0; b < nbits[p]; b++) {
			int d = (int)ones[p][b] - N / 2;

			CHECK(d > -1900 && d < 1900, "%s bit %u: %u of %u",
			      part_name[p], b, ones[p][b], N);
			for (int o = 0; o < PARTS; o++) {
				int e = (int)both[p][b][o] -
					N / (PARTS - 1) / 2;

				CHECK(o == p || (e > -800 && e < 800),
				      "%s bit %u goes with %s", part_name[p],
				      b, part_name[o]);
			}
		}
		for (int b = 0; b < 256; b++)
			CHECK(bucket[p][b] > N / 256 - 240 &&
				      bucket[p][b] < N / 256 + 240,
			      "%s: %u in one 256th", part_name[p],
			      bucket[p][b]);
	}
}

/* No random bit goes into two parts. */
static void test_used_once(void)
{
	for (unsigned bit = 0; bit < LAYOUT_RND_WORDS * 64; bit++) {
		uint64_t r[LAYOUT_RND_WORDS] = { 0 };
		struct user_layout a, b;
		int moved;

		layout_compute(&a, r, 3, 32, 8 * MB);
		r[bit / 64] = 1ULL << (bit % 64);
		layout_compute(&b, r, 3, 32, 8 * MB);
		moved = (a.stack_top != b.stack_top) +
			(a.mmap_ceiling != b.mmap_ceiling) +
			(a.vdso - a.mmap_ceiling != b.vdso - b.mmap_ceiling) +
			(a.pie_base != b.pie_base) +
			(a.heap_offset != b.heap_offset) +
			(a.sp_offset != b.sp_offset) +
			(a.low_offset != b.low_offset);
		CHECK(moved <= 1, "bit %u is used %d times", bit, moved);
	}
}

static void test_place(void)
{
	/* A program of a size at every alignment, at its place and in mmap's
	 * area. */
	for (int i = 0; i < 1000000; i++) {
		uint64_t align = 4096ULL << (rnd64() % 19);
		uint64_t lo = rnd64() % 3 ? 0 : (rnd64() % 1024) * 4096 + rnd64() % 4096;
		uint64_t hi = lo + 1 + rnd64() % (4 * LAYOUT_GB);
		uint64_t base = LAYOUT_PIE_BASE + ((rnd64() >> 32) << 12);
		uint64_t top = 0x6ffbbeef0000ULL + ((rnd64() >> 32) << 12);
		uint64_t b = layout_bias_at(base, lo, align);

		CHECK(!(b & (align - 1)), "bias alignment");
		CHECK(b + layout_page_down(lo) <= base &&
			      base - (b + layout_page_down(lo)) < align,
		      "bias at");
		b = layout_bias_below(top, lo, hi, align);
		CHECK(b && !(b & (align - 1)), "bias below, alignment");
		CHECK(layout_page_up(b + hi) <= top &&
			      top - layout_page_up(b + hi) < align,
		      "bias below");
	}
	CHECK(!layout_bias_below(0x100000, 0, 0x100000, 4096), "no room");
	CHECK(!layout_bias_below(0x100000, 0, 0xf8000, 4096), "below the minimum");
	CHECK(!layout_bias_below(0x100000, 0, ~0ULL, 4096), "huge");
	CHECK(layout_align(0) == 4096 && layout_align(3) == 4096 &&
		      layout_align(1ULL << 21) == 1ULL << 21 &&
		      layout_align(12288) == 4096 &&
		      layout_align(1ULL << 40) == 4096,
	      "layout_align");
}

static void test_ranges(void)
{
	CHECK(user_range_valid(0x10000, TASK_SIZE - 0x10000), "all of it");
	CHECK(!user_range_valid(0x10000, TASK_SIZE - 0xffff), "one byte more");
	CHECK(!user_range_valid(0xffff, 1) && !user_range_valid(0, 0), "low");
	CHECK(user_range_valid(TASK_SIZE - 1, 1) &&
		      !user_range_valid(TASK_SIZE, 0) &&
		      !user_range_valid(TASK_SIZE - 1, 2),
	      "end");
	CHECK(!user_range_valid(0x20000, ~0ULL) &&
		      !user_range_valid(~0ULL, 1) &&
		      !user_range_valid(0xffff880000000000ULL, 4096),
	      "kernel");
	CHECK(layout_ranges_meet(1, 3, 2, 4) && !layout_ranges_meet(1, 2, 2, 4) &&
		      !layout_ranges_meet(2, 2, 1, 4) &&
		      layout_ranges_meet(1, 9, 3, 4),
	      "meet");
}

int main(void)
{
	test_bounds();
	test_stack_size();
	test_fixed();
	for (unsigned b = LAYOUT_RND_BITS_MIN; b <= LAYOUT_RND_BITS_MAX; b++)
		test_even(b);
	test_used_once();
	test_place();
	test_ranges();
	printf("layout: %llu checks, %d failed\n", checks, fails);
	return fails != 0;
}

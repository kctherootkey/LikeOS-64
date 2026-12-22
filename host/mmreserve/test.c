/*
 * Tests for the address-space reservation rules of kernel/mm/reserve.h:
 * the bounds a mapping meets at mmap() time, the check mprotect() makes when
 * it opens a reservation, the entry bits a protection gives a resident page
 * (PROT_NONE must leave no user access), and the walk that steps over
 * absent page tables -- checked against a page-by-page walk of the same
 * tables -- the leaf lookup and the PROT_NONE prefix built on it, what
 * smaps_rollup counts a resident page as, and the out-of-memory badness
 * score.  The constants come from the kernel headers (see
 * test-mmreserve.sh), the code under test is the kernel's own header.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "consts.h" /* generated from the kernel headers */

#define MM_PT_TABLE(e) ((const uint64_t *)(uintptr_t)((e) & PTE_ADDR_MASK))
#include <kernel/mm/reserve.h>

static int fails, checks;
#define CHECK(cond, ...)                                                  \
	do {                                                              \
		checks++;                                                 \
		if (!(cond)) {                                            \
			fails++;                                          \
			printf("FAIL %s:%d: ", __FILE__, __LINE__);       \
			printf(__VA_ARGS__);                              \
			printf("\n");                                     \
		}                                                         \
	} while (0)

#define GB (1ULL << 30)
#define TB (1ULL << 40)

static void test_mmap_bounds(void)
{
	const uint64_t ram = 8 * GB;
	const uint64_t priv = MAP_PRIVATE | MAP_ANONYMOUS;

	/* Reservations: no memory check, the large bound only. */
	CHECK(mm_reserve_check_mmap(1 * TB, PROT_NONE, priv, 1, ram) == 0,
	      "1 TB PROT_NONE reservation refused");
	CHECK(mm_reserve_check_mmap(1 * TB + 32 * GB, PROT_NONE, priv, 1,
				    ram) == 0,
	      "cage with guard refused");
	CHECK(mm_reserve_check_mmap(MM_RESERVE_MAX, PROT_NONE, priv, 1, ram) ==
		      0,
	      "reservation at the bound refused");
	CHECK(mm_reserve_check_mmap(MM_RESERVE_MAX + PAGE_SIZE, PROT_NONE, priv,
				    1, ram) == -ENOMEM,
	      "reservation past the bound accepted");
	CHECK(mm_reserve_check_mmap(16 * GB, PROT_NONE, MAP_PRIVATE, 0, ram) ==
		      0,
	      "file PROT_NONE reservation refused");

	/* Accessible: 64 GB per call, and anonymous memory within RAM. */
	CHECK(mm_reserve_check_mmap(1 * TB, PROT_READ, priv, 1, ram) == -ENOMEM,
	      "1 TB readable mapping accepted");
	CHECK(mm_reserve_check_mmap(16 * GB, PROT_READ | PROT_WRITE, priv, 1,
				    ram) == -ENOMEM,
	      "anonymous mapping larger than RAM accepted");
	CHECK(mm_reserve_check_mmap(4 * GB, PROT_READ | PROT_WRITE, priv, 1,
				    ram) == 0,
	      "anonymous mapping within RAM refused");
	CHECK(mm_reserve_check_mmap(16 * GB, PROT_READ | PROT_WRITE,
				    priv | MAP_NORESERVE, 1, ram) == 0,
	      "MAP_NORESERVE mapping refused");
	CHECK(mm_reserve_check_mmap(65 * GB, PROT_READ | PROT_WRITE,
				    priv | MAP_NORESERVE, 1, ram) == -ENOMEM,
	      "MAP_NORESERVE past 64 GB accepted");
	CHECK(mm_reserve_check_mmap(16 * GB, PROT_READ, MAP_PRIVATE, 0, ram) ==
		      0,
	      "file mapping larger than RAM refused");
	CHECK(mm_reserve_check_mmap(16 * GB, PROT_READ | PROT_WRITE, priv, 1,
				    0) == 0,
	      "unknown RAM size refused");

	/* Shared anonymous memory is filled in at once: never a
	 * reservation, PROT_NONE or not. */
	CHECK(mm_reserve_check_mmap(16 * GB, PROT_NONE,
				    MAP_SHARED | MAP_ANONYMOUS, 1, ram) ==
		      -ENOMEM,
	      "shared PROT_NONE larger than RAM accepted");
	CHECK(mm_reserve_check_mmap(1 * TB, PROT_NONE,
				    MAP_SHARED | MAP_ANONYMOUS | MAP_NORESERVE,
				    1, ram) == -ENOMEM,
	      "shared 1 TB accepted");
}

static void test_opening(void)
{
	const uint64_t ram = 8 * GB;
	const uint64_t priv = MAP_PRIVATE | MAP_ANONYMOUS;
	const uint64_t base = 0x100000000000ULL;
	uint64_t o;

	/* A 1 TB reservation, 2 MB of it opened: 2 MB charged. */
	o = mm_reserve_opening(base, TB, PROT_NONE, priv, 1, base + 4 * GB,
			       base + 4 * GB + (2ULL << 20),
			       PROT_READ | PROT_WRITE);
	CHECK(o == (2ULL << 20), "opening 2 MB counted %llu",
	      (unsigned long long)o);
	CHECK(mm_reserve_check_open(o, ram) == 0, "2 MB opening refused");

	/* Opening the whole of it at once: more than the machine. */
	o = mm_reserve_opening(base, TB, PROT_NONE, priv, 1, base, base + TB,
			       PROT_READ);
	CHECK(o == TB, "whole reservation counted %llu", (unsigned long long)o);
	CHECK(mm_reserve_check_open(o, ram) == -ENOMEM,
	      "opening 1 TB accepted");
	CHECK(mm_reserve_check_open(9 * GB, 0) == 0,
	      "unknown RAM, 9 GB refused");
	CHECK(mm_reserve_check_open(65 * GB, 0) == -ENOMEM,
	      "unknown RAM, 65 GB accepted");

	/* Range partly outside the region: only the overlap. */
	o = mm_reserve_opening(base, 8 * GB, PROT_NONE, priv, 1, base - GB,
			       base + GB, PROT_READ);
	CHECK(o == GB, "head overlap counted %llu", (unsigned long long)o);
	o = mm_reserve_opening(base, 8 * GB, PROT_NONE, priv, 1, base + 7 * GB,
			       base + 9 * GB, PROT_READ);
	CHECK(o == GB, "tail overlap counted %llu", (unsigned long long)o);
	o = mm_reserve_opening(base, 8 * GB, PROT_NONE, priv, 1, base + 8 * GB,
			       base + 9 * GB, PROT_READ);
	CHECK(o == 0, "disjoint range counted");

	/* Nothing opened: to PROT_NONE, an already accessible region, a
	 * file or device region, MAP_NORESERVE. */
	CHECK(mm_reserve_opening(base, TB, PROT_NONE, priv, 1, base, base + TB,
				 PROT_NONE) == 0,
	      "PROT_NONE to PROT_NONE counted");
	CHECK(mm_reserve_opening(base, TB, PROT_READ, priv, 1, base, base + TB,
				 PROT_READ | PROT_WRITE) == 0,
	      "accessible region counted");
	CHECK(mm_reserve_opening(base, TB, PROT_NONE, MAP_PRIVATE, 0, base,
				 base + TB, PROT_READ) == 0,
	      "file region counted");
	CHECK(mm_reserve_opening(base, TB, PROT_NONE, priv | MAP_NORESERVE, 1,
				 base, base + TB, PROT_READ) == 0,
	      "MAP_NORESERVE region counted");
}

static void test_pte_flags(void)
{
	uint64_t f;

	f = mm_prot_pte_flags(PROT_NONE);
	CHECK(f & PAGE_PRESENT, "PROT_NONE entry not present (page lost)");
	CHECK(!(f & PAGE_USER), "PROT_NONE entry user-accessible");
	CHECK(!(f & PAGE_WRITABLE), "PROT_NONE entry writable");
	CHECK(f & PAGE_NO_EXECUTE, "PROT_NONE entry executable");
	CHECK(f & PAGE_PROT_NONE, "PROT_NONE entry unmarked");
	CHECK(!(PAGE_PROT_NONE & PTE_ADDR_MASK),
	      "marker overlaps the frame address");
	CHECK(!(PAGE_PROT_NONE & (PAGE_COW | PAGE_DEVICE | PAGE_DIRTY_TRACKED)),
	      "marker reuses another software bit");

	f = mm_prot_pte_flags(PROT_READ);
	CHECK((f & (PAGE_PRESENT | PAGE_USER)) == (PAGE_PRESENT | PAGE_USER),
	      "read entry not user-readable");
	CHECK(!(f & PAGE_WRITABLE) && (f & PAGE_NO_EXECUTE) &&
		      !(f & PAGE_PROT_NONE),
	      "read entry bits wrong: %llx", (unsigned long long)f);

	f = mm_prot_pte_flags(PROT_READ | PROT_WRITE);
	CHECK((f & PAGE_WRITABLE) && (f & PAGE_USER) && (f & PAGE_NO_EXECUTE),
	      "rw entry bits wrong: %llx", (unsigned long long)f);

	f = mm_prot_pte_flags(PROT_READ | PROT_EXEC);
	CHECK(!(f & PAGE_NO_EXECUTE) && !(f & PAGE_WRITABLE),
	      "rx entry bits wrong: %llx", (unsigned long long)f);

	f = mm_prot_pte_flags(PROT_WRITE);
	CHECK((f & PAGE_USER) && (f & PAGE_WRITABLE),
	      "write-only entry bits wrong: %llx", (unsigned long long)f);
}

/* ---- page-table walk -------------------------------------------------- */

static uint64_t *new_table(void)
{
	uint64_t *t = aligned_alloc(4096, 4096);

	if (!t) {
		perror("aligned_alloc");
		exit(2);
	}
	memset(t, 0, 4096);
	return t;
}

static uint64_t entry_for(const uint64_t *t)
{
	return (uint64_t)(uintptr_t)t | PAGE_PRESENT | PAGE_WRITABLE |
	       PAGE_USER;
}

/* Make the last-level table covering `va' exist. */
static void add_table(uint64_t *pml4, uint64_t va)
{
	uint64_t *pdpt, *pd;
	unsigned i4 = (va >> 39) & 0x1FF, i3 = (va >> 30) & 0x1FF,
		 i2 = (va >> 21) & 0x1FF;

	if (!(pml4[i4] & PAGE_PRESENT))
		pml4[i4] = entry_for(new_table());
	pdpt = (uint64_t *)(uintptr_t)(pml4[i4] & PTE_ADDR_MASK);
	if (!(pdpt[i3] & PAGE_PRESENT))
		pdpt[i3] = entry_for(new_table());
	pd = (uint64_t *)(uintptr_t)(pdpt[i3] & PTE_ADDR_MASK);
	if (!(pd[i2] & PAGE_PRESENT))
		pd[i2] = entry_for(new_table());
}

/* A 1 GB large page at `va' (only the PDPT level). */
static void add_huge(uint64_t *pml4, uint64_t va)
{
	unsigned i4 = (va >> 39) & 0x1FF, i3 = (va >> 30) & 0x1FF;
	uint64_t *pdpt;

	if (!(pml4[i4] & PAGE_PRESENT))
		pml4[i4] = entry_for(new_table());
	pdpt = (uint64_t *)(uintptr_t)(pml4[i4] & PTE_ADDR_MASK);
	pdpt[i3] = 0x40000000ULL | PAGE_PRESENT | PAGE_SIZE_FLAG | PAGE_USER;
}

/* Page by page: does a last-level table (or large page) cover `va'? */
static int naive_has_table(const uint64_t *pml4, uint64_t va)
{
	uint64_t e = pml4[(va >> 39) & 0x1FF];

	if (!(e & PAGE_PRESENT))
		return 0;
	e = MM_PT_TABLE(e)[(va >> 30) & 0x1FF];
	if (!(e & PAGE_PRESENT))
		return 0;
	if (e & PAGE_SIZE_FLAG)
		return 1;
	e = MM_PT_TABLE(e)[(va >> 21) & 0x1FF];
	return (e & PAGE_PRESENT) != 0;
}

static void free_tables(uint64_t *pml4)
{
	for (int i = 0; i < 512; i++) {
		uint64_t *pdpt;

		if (!(pml4[i] & PAGE_PRESENT))
			continue;
		pdpt = (uint64_t *)(uintptr_t)(pml4[i] & PTE_ADDR_MASK);
		for (int j = 0; j < 512; j++) {
			if (!(pdpt[j] & PAGE_PRESENT) || (pdpt[j] & PAGE_SIZE_FLAG))
				continue;
			uint64_t *pd =
				(uint64_t *)(uintptr_t)(pdpt[j] & PTE_ADDR_MASK);
			for (int k = 0; k < 512; k++)
				if (pd[k] & PAGE_PRESENT)
					free((void *)(uintptr_t)(pd[k] &
								 PTE_ADDR_MASK));
			free(pd);
		}
		free(pdpt);
	}
	free(pml4);
}

/* Visit [start, end) the way the kernel's loops do; count visits and calls,
 * and check each visited page has a table and that no page with one is
 * skipped (against the naive walk, when the range is small enough). */
static void walk_compare(const uint64_t *pml4, uint64_t start, uint64_t end,
			 int naive, uint64_t expect_visits, const char *what)
{
	uint64_t visits = 0, calls = 0, va;

	for (va = mm_pt_next_table(pml4, start, end), calls++; va < end;
	     va = mm_pt_next_table(pml4, va + PAGE_SIZE, end), calls++) {
		CHECK(naive_has_table(pml4, va), "%s: visited %llx without a table",
		      what, (unsigned long long)va);
		visits++;
	}
	CHECK(visits == expect_visits, "%s: %llu visits, expected %llu", what,
	      (unsigned long long)visits, (unsigned long long)expect_visits);
	CHECK(calls == visits + 1, "%s: %llu calls for %llu visits", what,
	      (unsigned long long)calls, (unsigned long long)visits);
	if (naive) {
		uint64_t n = 0;

		for (va = start; va < end; va += PAGE_SIZE)
			n += naive_has_table(pml4, va);
		CHECK(n == visits, "%s: naive walk finds %llu pages, the skip %llu",
		      what, (unsigned long long)n, (unsigned long long)visits);
	}
}

static void test_walk(void)
{
	uint64_t *pml4 = new_table();
	const uint64_t base = 0x200000000000ULL; /* a 1 TB reservation */

	/* Empty: a terabyte in one call. */
	walk_compare(pml4, base, base + TB, 0, 0, "empty 1 TB");

	/* A few tables scattered over the terabyte, one of them straddling
	 * a 512 GB boundary between two PML4 slots. */
	add_table(pml4, base + 0x1000);
	add_table(pml4, base + 300 * GB + 0x5000);
	add_table(pml4, base + 512 * GB - 0x1000);
	add_table(pml4, base + 512 * GB);
	add_table(pml4, base + TB - 0x1000);
	walk_compare(pml4, base, base + TB, 0, 5 * 512, "scattered 1 TB");

	/* A sub-range starting and ending inside covered 2 MB windows. */
	walk_compare(pml4, base + 0x3000, base + 0x5000, 1, 2, "inside one table");
	walk_compare(pml4, base + 0x1FF000, base + 0x201000, 1, 1,
		     "end of one table");
	walk_compare(pml4, base + 512 * GB - 0x3000, base + 512 * GB + 0x2000, 1,
		     5, "across the PML4 boundary");

	/* Small range, compared page by page. */
	add_table(pml4, base + 2 * GB + 6 * (2ULL << 20));
	walk_compare(pml4, base, base + 4 * GB, 1, 1024, "4 GB, naive");

	/* A large page counts as resident. */
	add_huge(pml4, base + 5 * GB);
	walk_compare(pml4, base + 5 * GB, base + 6 * GB, 1, 262144, "1 GB page");

	/* Unaligned start: rounded down to its page. */
	CHECK(mm_pt_next_table(pml4, base + 0x1234, base + 0x2000) == base + 0x1000,
	      "unaligned start not rounded");

	/* The top of the user half: no wrap, no overrun. */
	CHECK(mm_pt_next_table(pml4, 0x7FFFFFFFF000ULL, 0x800000000000ULL) ==
		      0x800000000000ULL,
	      "walk at the top of the user half");
	CHECK(mm_pt_next_table(pml4, 0xFFFFFFFFFFFFF000ULL, ~0ULL) == ~0ULL,
	      "walk at the top of the address space");
	CHECK(mm_pt_next_table(pml4, base, base) == base, "empty range");

	free_tables(pml4);
}

/* The last-level entry for `va' (its table made first). */
static uint64_t *pte_for(uint64_t *pml4, uint64_t va)
{
	uint64_t *pdpt, *pd, *pt;

	add_table(pml4, va);
	pdpt = (uint64_t *)(uintptr_t)(pml4[(va >> 39) & 0x1FF] & PTE_ADDR_MASK);
	pd = (uint64_t *)(uintptr_t)(pdpt[(va >> 30) & 0x1FF] & PTE_ADDR_MASK);
	pt = (uint64_t *)(uintptr_t)(pd[(va >> 21) & 0x1FF] & PTE_ADDR_MASK);
	return &pt[(va >> 12) & 0x1FF];
}

static void test_leaf_and_prot_none(void)
{
	uint64_t *pml4 = new_table();
	const uint64_t base = 0x100000000000ULL;
	const uint64_t user = mm_prot_pte_flags(PROT_READ | PROT_WRITE);
	const uint64_t none = mm_prot_pte_flags(PROT_NONE);
	uint64_t bytes = 0;

	CHECK(mm_pt_leaf(pml4, base, &bytes) == NULL, "leaf of an empty space");

	*pte_for(pml4, base) = 0x5000 | user;
	*pte_for(pml4, base + 0x1000) = 0x6000 | user;
	/* base + 0x2000 not resident */
	*pte_for(pml4, base + 0x3000) = 0x7000 | none;
	*pte_for(pml4, base + 0x4000) = 0x8000 | user;

	const uint64_t *e = mm_pt_leaf(pml4, base + 0x1234, &bytes);
	CHECK(e && (*e & PTE_ADDR_MASK) == 0x6000 && bytes == PAGE_SIZE,
	      "leaf of a 4 KB page");
	CHECK(mm_pt_leaf(pml4, base + 0x2000, NULL) &&
		      !(*mm_pt_leaf(pml4, base + 0x2000, NULL) & PAGE_PRESENT),
	      "leaf of an empty slot is the slot");
	CHECK(mm_pte_prot_none(0x7000 | none) && !mm_pte_prot_none(0x5000 | user) &&
		      !mm_pte_prot_none(none & ~(uint64_t)PAGE_PRESENT),
	      "PROT_NONE entry test");

	/* Up to the PROT_NONE page; the absent page in between is not judged. */
	CHECK(mm_prot_none_prefix(pml4, base, 0x5000) == 0x3000,
	      "prefix stops at the PROT_NONE page: %llx",
	      (unsigned long long)mm_prot_none_prefix(pml4, base, 0x5000));
	CHECK(mm_prot_none_prefix(pml4, base + 0x10, 0x5000) == 0x2FF0,
	      "unaligned start");
	CHECK(mm_prot_none_prefix(pml4, base + 0x3800, 0x100) == 0,
	      "starting inside the PROT_NONE page");
	CHECK(mm_prot_none_prefix(pml4, base, 0x3000) == 0x3000,
	      "range ending before it");
	CHECK(mm_prot_none_prefix(pml4, base + 0x4000, 0x1000) == 0x1000,
	      "range after it");
	CHECK(mm_prot_none_prefix(pml4, base, 0) == 0, "empty range");

	/* Far apart: an absent terabyte in between costs nothing, and the
	 * PROT_NONE page past it is found. */
	*pte_for(pml4, base + TB) = 0x9000 | none;
	CHECK(mm_prot_none_prefix(pml4, base + 0x4000, TB) == TB - 0x4000,
	      "PROT_NONE page a terabyte away");

	/* A large page: one entry, its size reported. */
	add_huge(pml4, base + 5 * GB);
	e = mm_pt_leaf(pml4, base + 5 * GB + 0x123000, &bytes);
	CHECK(e && bytes == GB, "leaf of a 1 GB page");
	CHECK(mm_prot_none_prefix(pml4, base + 5 * GB, 4 * 4096) == 4 * 4096,
	      "large page without PROT_NONE");

	free_tables(pml4);
}

/* ---- smaps_rollup --------------------------------------------------------- */

static void test_rollup(void)
{
	struct mm_rollup ro;
	const uint64_t rw = PAGE_PRESENT | PAGE_USER | PAGE_WRITABLE;
	const uint64_t ro_e = PAGE_PRESENT | PAGE_USER;

	/* A written anonymous page, ours alone. */
	memset(&ro, 0, sizeof(ro));
	mm_rollup_add(&ro, rw | PAGE_DIRTY | PAGE_ACCESSED, PAGE_SIZE, 1, 0, 0);
	CHECK(ro.rss == PAGE_SIZE && ro.private_dirty == PAGE_SIZE &&
		      ro.anonymous == PAGE_SIZE && ro.accessed == PAGE_SIZE &&
		      ro.shared_clean + ro.shared_dirty + ro.private_clean == 0,
	      "private dirty anonymous page");
	CHECK(ro.pss == (PAGE_SIZE << MM_PSS_SHIFT) &&
		      ro.pss_dirty == ro.pss && ro.pss_anon == ro.pss &&
		      ro.pss_file == 0,
	      "its proportional share is the whole page");

	/* An anonymous page shared copy-on-write with a forked child. */
	memset(&ro, 0, sizeof(ro));
	mm_rollup_add(&ro, ro_e | PAGE_COW, PAGE_SIZE, 2, 0, 0);
	CHECK(ro.shared_clean == PAGE_SIZE && ro.anonymous == PAGE_SIZE &&
		      ro.pss == (PAGE_SIZE << MM_PSS_SHIFT) / 2 &&
		      ro.accessed == 0,
	      "copy-on-write anonymous page, two holders");

	/* A library page of a private file mapping, read only: the cache
	 * holds it too, which is no sharer. */
	memset(&ro, 0, sizeof(ro));
	mm_rollup_add(&ro, ro_e, PAGE_SIZE, 2, 1, 1);
	CHECK(ro.private_clean == PAGE_SIZE && ro.anonymous == 0 &&
		      ro.pss_file == (PAGE_SIZE << MM_PSS_SHIFT),
	      "cached file page, mapped once");
	/* ...mapped by two processes. */
	memset(&ro, 0, sizeof(ro));
	mm_rollup_add(&ro, ro_e, PAGE_SIZE, 3, 1, 1);
	CHECK(ro.shared_clean == PAGE_SIZE &&
		      ro.pss_file == (PAGE_SIZE << MM_PSS_SHIFT) / 2,
	      "cached file page, mapped twice");

	/* A private copy made by a write into a file mapping: anonymous. */
	memset(&ro, 0, sizeof(ro));
	mm_rollup_add(&ro, rw | PAGE_DIRTY, PAGE_SIZE, 1, 1, 1);
	CHECK(ro.anonymous == PAGE_SIZE && ro.private_dirty == PAGE_SIZE &&
		      ro.pss_anon == (PAGE_SIZE << MM_PSS_SHIFT),
	      "written page of a private file mapping");

	/* A shared file mapping, written, three mappers: file, shared. */
	memset(&ro, 0, sizeof(ro));
	mm_rollup_add(&ro, rw | PAGE_DIRTY, PAGE_SIZE, 3, 1, 0);
	CHECK(ro.shared_dirty == PAGE_SIZE && ro.anonymous == 0 &&
		      ro.pss_file == (PAGE_SIZE << MM_PSS_SHIFT) / 3 &&
		      ro.pss_dirty == ro.pss_file,
	      "shared file mapping, three mappers");

	/* No holder recorded: counted as one. */
	memset(&ro, 0, sizeof(ro));
	mm_rollup_add(&ro, rw, 2ULL << 20, 0, 0, 0);
	CHECK(ro.rss == (2ULL << 20) && ro.private_clean == (2ULL << 20) &&
		      ro.pss == ((2ULL << 20) << MM_PSS_SHIFT),
	      "large page, no refcount");
}

/* ---- out of memory -------------------------------------------------------- */

static void test_oom_badness(void)
{
	const uint64_t total = 1000000;

	CHECK(mm_oom_badness(5000, -1000, total) == 0, "-1000 is never chosen");
	CHECK(mm_oom_badness(5000, -2000, total) == 0, "below -1000 likewise");
	CHECK(mm_oom_badness(5000, 0, total) == 5000, "0: what is resident");
	CHECK(mm_oom_badness(5000, 1000, total) == 5000 + total,
	      "+1000: ahead of any process without it");
	CHECK(mm_oom_badness(5000, 1000, total) > mm_oom_badness(total, 0, total),
	      "+1000 beats the largest unadjusted process");
	CHECK(mm_oom_badness(5000, 5000, total) == 5000 + total,
	      "above +1000 clamped");
	CHECK(mm_oom_badness(5000, 500, total) == 5000 + total / 2,
	      "+500: half of all memory more");
	CHECK(mm_oom_badness(5000, -999, total) == 1,
	      "a large negative adjustment floors at 1, still a candidate");
	CHECK(mm_oom_badness(600000, -500, total) == 100000,
	      "-500: half of all memory less");
	CHECK(mm_oom_badness(0, 0, total) == 1, "nothing resident still 1");
	CHECK(mm_oom_badness(2000, 1000, 1000) == 4000,
	      "a total below the resident count is raised to it");
	CHECK(mm_oom_badness(UINT32_MAX, 1000, 1ULL << 40) ==
		      (uint64_t)UINT32_MAX + (1ULL << 40),
	      "no overflow at large sizes");
}

int main(void)
{
	test_mmap_bounds();
	test_opening();
	test_pte_flags();
	test_walk();
	test_leaf_and_prot_none();
	test_rollup();
	test_oom_badness();
	printf("test-mmreserve: %d checks, %d failures\n", checks, fails);
	return fails ? 1 : 0;
}

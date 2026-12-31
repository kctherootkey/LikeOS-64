/*
 * The kernel's vmalloc area against a model of what is around it:
 *
 *   page tables	every address has at most one entry; tables stay
 *   pages		who has each one, never two, never one given back twice
 *   two buffers	an address or a page may be used again only when both
 *			this processor and the others were flushed after it was
 *			unmapped (the counters `here' and `others')
 *
 * Allocations of all kinds fail now and then.  Then the same with threads.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#define _GNU_SOURCE
#include <asm/prctl.h>
#include <pthread.h>
#include <sched.h>
#include <setjmp.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define PG 4096ULL
#define BIG 0x200000ULL
#define TB (1ULL << 40)
#define GB (1ULL << 30)
#define STACK 16384
#define P 1ULL
#define W 2ULL
#define PWT 8ULL
#define PCD 16ULL
#define PS 128ULL
#define G 256ULL
#define NX (1ULL << 63)
#define ADDR 0x000FFFFFFFFFF000ULL
#define N(a) (sizeof(a) / sizeof((a)[0]))

/* kernel/mm/vmalloc.h */
void vmalloc_init(uint64_t bytes, const uint64_t key[2]);
void *vmalloc(size_t size);
void *vzalloc(size_t size);
void vfree(const void *addr);
void *vmap(const uint64_t *phys, size_t n, uint64_t flags);
void vunmap(const void *addr);
void *ioremap(uint64_t phys, size_t size, uint64_t flags);
void iounmap(const volatile void *addr);
void vmalloc_flush(void);
uint64_t vmalloc_random(void);
void *mm_alloc_guarded_kstack(size_t size);
void mm_free_guarded_kstack(void *base, size_t size);
/* inside.c */
int test_lock_held(void);
uint64_t test_check_tree(void);
uint64_t test_fit(uint64_t lo, uint64_t size);
void *test_piece_new(uint64_t pages, bool large, uint64_t phys, uint64_t *at);
void test_piece_drop(uint64_t at);
uint64_t test_slot_take(void);
void test_slot_free(uint64_t slot);
void test_stack_area(uint64_t *start, uint64_t *end);
uint64_t test_waiting(void);
void test_forget(void);
uint64_t test_used(bool large);
void test_set_counts(uint64_t counts);
void test_stop(const char *what, uint64_t a, uint64_t b)
	__attribute__((noreturn));

#define CHECK(c, ...)                                               \
	do {                                                        \
		if (!(c)) {                                         \
			printf("FAIL %s:%d: ", __FILE__, __LINE__); \
			printf(__VA_ARGS__);                        \
			printf("\n");                               \
			fflush(stdout);                             \
			_exit(1);                                   \
		}                                                   \
	} while (0)
#define L(x) ((unsigned long long)(x))

void test_stop(const char *what, uint64_t a, uint64_t b)
{
	CHECK(0, "%s: %#llx %#llx", what, L(a), L(b));
	__builtin_unreachable();
}

static __thread uint64_t seed = 1;
static uint64_t rnd(uint64_t n)
{
	uint64_t z = (seed += 0x9E3779B97F4A7C15ULL);

	z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
	z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
	return (z ^ (z >> 31)) % n;
}

/* ---- the model -------------------------------------------------------------- */

uint64_t test_PHYS_MAP, test_VMALLOC, test_PAGEREF;
uint64_t g_direct_map_bytes = 16 * GB;

static int threads;
static unsigned faults; /* one allocation in so many fails; 0: none */
static __thread bool irqs_off; /* may not wait for other processors */
static __thread int why_not; /* 0: interrupts are off, 1, 2: a count */
static bool no_answer; /* another processor does not */
static uint64_t unanswered;
static bool smp = true;
static uint64_t here, others; /* flushes begun */
static uint64_t bytes_in_area;

static bool unlucky(void)
{
	return faults && !rnd(faults);
}

/* 2 MB of addresses each. */
struct block {
	uint64_t large;
	uint64_t *table;
	uint64_t *stamp; /* of each page: 1 + here, others when unmapped */
};
static struct block *blocks;
static pthread_mutex_t table_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t n_tables;

static struct block *block_of(uint64_t va)
{
	CHECK(va - test_VMALLOC < bytes_in_area, "%#llx is not in the area",
	      L(va));
	return &blocks[(va - test_VMALLOC) / BIG];
}
uint64_t *mm_kernel_entry(uint64_t va, bool large)
{
	struct block *b = block_of(va);

	CHECK(!(va % (large ? BIG : PG)), "entry for %#llx", L(va));
	if (large)
		return b->table || b->large ? NULL : &b->large;
	if (b->large)
		return NULL;
	if (!__atomic_load_n(&b->table, __ATOMIC_ACQUIRE)) {
		if (unlucky())
			return NULL;
		pthread_mutex_lock(&table_lock);
		if (!b->table) {
			__atomic_store_n(&b->table, calloc(512, 8),
					 __ATOMIC_RELEASE);
			n_tables++;
		}
		pthread_mutex_unlock(&table_lock);
	}
	return &b->table[va / PG % 512];
}
uint64_t *mm_leaf_entry(uint64_t va, uint64_t *size)
{
	struct block *b = block_of(va);
	uint64_t *t = __atomic_load_n(&b->table, __ATOMIC_ACQUIRE);

	*size = t ? PG : BIG;
	if (t)
		return t[va / PG % 512] & P ? &t[va / PG % 512] : NULL;
	return b->large & P ? &b->large : NULL;
}

/* When an address was given back.  Taken before the kernel's code runs, so a
 * flush that began in between counts; with one thread there is none. */
static uint64_t *stamp_of(uint64_t va)
{
	struct block *b = block_of(va);

	if (!__atomic_load_n(&b->stamp, __ATOMIC_ACQUIRE)) {
		pthread_mutex_lock(&table_lock);
		if (!b->stamp)
			__atomic_store_n(&b->stamp, calloc(1024, 8),
					 __ATOMIC_RELEASE);
		pthread_mutex_unlock(&table_lock);
	}
	return &b->stamp[va / PG % 512 * 2];
}
static void stamp(uint64_t *s)
{
	s[0] = 1 + __atomic_load_n(&here, __ATOMIC_SEQ_CST);
	s[1] = 1 + __atomic_load_n(&others, __ATOMIC_SEQ_CST);
}
static bool flushed(const uint64_t *s)
{
	return !s[0] || (__atomic_load_n(&here, __ATOMIC_SEQ_CST) >= s[0] &&
			 (!smp || __atomic_load_n(&others, __ATOMIC_SEQ_CST) >=
					  s[1]));
}

/* Memory: only the first bytes of a page are ever used. */
#define PAGES 400000
static struct page {
	uint8_t used;
	uint64_t stamp[2];
} page[PAGES];
static uint32_t free_page[PAGES];
static uint64_t n_free;
static pthread_mutex_t page_lock = PTHREAD_MUTEX_INITIALIZER;

uint64_t mm_allocate_physical_page(void)
{
	uint64_t i;

	if (unlucky())
		return 0;
	pthread_mutex_lock(&page_lock);
	if (!n_free) {
		pthread_mutex_unlock(&page_lock);
		return 0;
	}
	i = free_page[--n_free];
	CHECK(!page[i].used, "page %llu twice", L(i));
	page[i].used = 1;
	pthread_mutex_unlock(&page_lock);
	return i * PG;
}
static void put_page(uint64_t phys)
{
	uint64_t i = phys / PG;

	CHECK(!(phys % PG) && i && i < PAGES, "page %#llx given back", L(phys));
	pthread_mutex_lock(&page_lock);
	CHECK(page[i].used, "page %llu given back twice", L(i));
	CHECK(flushed(page[i].stamp), "page %llu given back without a flush",
	      L(i));
	page[i].used = 0;
	page[i].stamp[0] = 0;
	free_page[n_free++] = (uint32_t)i;
	pthread_mutex_unlock(&page_lock);
}
void mm_free_physical_pages_batch(const uint64_t *phys, unsigned n)
{
	for (unsigned i = 0; i < n; i++) {
		CHECK(!((uint64_t *)(test_PHYS_MAP + phys[i]))[0] &&
			      !((uint64_t *)(test_PHYS_MAP + phys[i]))[1],
		      "page %#llx is given back dirty", L(phys[i]));
		put_page(phys[i]);
	}
}

static uint64_t objects;
void *kalloc(size_t size)
{
	if (unlucky())
		return NULL;
	__atomic_add_fetch(&objects, 1, __ATOMIC_RELAXED);
	return malloc(size);
}
void kfree(void *p)
{
	CHECK(p, "kfree of nothing");
	__atomic_sub_fetch(&objects, 1, __ATOMIC_RELAXED);
	free(p);
}

/* What preemptible() looks at. */
uint64_t test_flags(void);
uint64_t test_flags(void)
{
	return irqs_off && !why_not ? 2 : 0x202;
}
static void set_wait(bool may)
{
	uint64_t counts;

	irqs_off = !may;
	why_not = (int)rnd(3);
	counts = may || !why_not ? 0 : (1 + rnd(3)) << (why_not == 2 ? 32 : 0);
	test_set_counts(counts);
}
int sched_is_smp(void)
{
	return smp;
}
void mm_flush_all_tlb(void)
{
	__atomic_add_fetch(&here, 1, __ATOMIC_SEQ_CST);
}
bool smp_tlb_shootdown_kernel_sync(void)
{
	CHECK(!irqs_off, "waits for other processors with interrupts off");
	CHECK(threads || !test_lock_held(), "waits with the lock held");
	__atomic_add_fetch(&here, 1, __ATOMIC_SEQ_CST);
	if (no_answer && rnd(4)) {
		__atomic_add_fetch(&unanswered, 1, __ATOMIC_RELAXED);
		return false;
	}
	__atomic_add_fetch(&others, 1, __ATOMIC_SEQ_CST);
	return true;
}

static int random_there;
static int fixed; /* nothing may ask for a random number */
int random_get_bytes(void *buf, size_t len, unsigned int flags);
int random_get_bytes(void *buf, size_t len, unsigned int flags)
{
	(void)flags;
	CHECK(!fixed, "a random number");
	if (!random_there)
		return -1;
	for (size_t i = 0; i < len; i++)
		((uint8_t *)buf)[i] = (uint8_t)rnd(256);
	return (int)len;
}
uint64_t siphash_2_4(const uint8_t key[16], const void *data, size_t len)
{
	uint64_t h = ((const uint64_t *)key)[0] ^ len;

	CHECK(!fixed, "a random number");
	for (size_t i = 0; i < len; i++)
		h = (h ^ ((const uint8_t *)data)[i]) * 0x100000001B3ULL;
	return h ^ h >> 29;
}

/* The stacks are cleared when they are used again. */
static __thread uint64_t cleared;
void mm_memset(void *dest, int val, size_t len)
{
	CHECK(!val && len == STACK, "memset");
	for (size_t at = 0; at < len; at += PG) {
		uint64_t size;

		CHECK(mm_leaf_entry((uint64_t)dest + at, &size),
		      "memset of what is not mapped");
	}
	cleared = (uint64_t)dest;
}
static int may_refuse;
static jmp_buf warned;
static int expect_warning;
int kprintf(const char *fmt, ...)
{
	if (expect_warning && strstr(fmt, "WARNING"))
		longjmp(warned, 1);
	CHECK((may_refuse || faults) && !strstr(fmt, "WARNING"),
	      "the kernel says: %s", fmt);
	return 0;
}
void bug_report_atomic_sleep(const char *file, int line, const char *func);
void bug_report_atomic_sleep(const char *file, int line, const char *func)
{
	CHECK(0, "%s:%d %s must not wait", file, line, func);
}
volatile uint32_t g_smp_up_mode;
/* (a thread that has the lock may have to wait for a processor) */
void spin_report_stall(const void *lock);
void spin_report_stall(const void *lock)
{
	(void)lock;
	sched_yield();
}

static uint64_t mtrr_cap, mtrr_def, mtrr[64];
static uint64_t msr_reads;
uint64_t test_rdmsr(uint32_t msr)
{
	msr_reads++;
	if (msr == 0xFE)
		return mtrr_cap;
	if (msr == 0x2FF)
		return mtrr_def;
	CHECK(msr >= 0x200 && msr < 0x200 + 2 * (mtrr_cap & 0xff),
	      "register %#x", msr);
	return mtrr[msr - 0x200];
}

static void set_gs(void)
{
	/* preemption counts */
	syscall(SYS_arch_prctl, ARCH_SET_GS, calloc(1, 65536));
}

static void model_start(uint64_t bytes)
{
	static uint64_t key[2] = { 0x1234, 0x5678 };
	size_t room = 32 * TB / BIG * sizeof(*blocks);

	bytes_in_area = bytes;
	test_PHYS_MAP = (uint64_t)mmap(NULL, PAGES * PG, PROT_READ | PROT_WRITE,
				       MAP_PRIVATE | MAP_ANONYMOUS |
					       MAP_NORESERVE,
				       -1, 0);
	blocks = mmap(NULL, room, PROT_READ | PROT_WRITE,
		      MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	CHECK((void *)blocks != MAP_FAILED &&
		      test_PHYS_MAP != (uint64_t)MAP_FAILED,
	      "no memory");
	test_VMALLOC = 0xFFFF880000000000ULL + GB * rnd(1000);
	for (uint64_t i = PAGES - 1; i; i--)
		free_page[n_free++] = (uint32_t)i;
	key[0] ^= rnd(~0ULL);
	vmalloc_init(bytes, key);
}

/* ---- what there is ------------------------------------------------------------- */

enum kind { NONE, MEMORY, MAPPED, DEVICE, KSTACK };
struct area {
	enum kind kind;
	uint64_t at, bytes; /* whole pages */
	uint64_t phys, flags;
	uint64_t *list;
	uint64_t offset;
};

#define MEM (P | W | G | NX)

/* Must these 2 MB of a device be cut up? */
static bool mixed(uint64_t phys)
{
	if (!(mtrr_def & 1 << 11))
		return phys < 0x100000;
	for (unsigned i = 0; i < (mtrr_cap & 0xff); i++) {
		uint64_t first = 0, base = mtrr[2 * i], mask = mtrr[2 * i + 1];

		if (!(mask & 1 << 11))
			continue;
		base &= ADDR, mask &= ADDR;
		for (uint64_t at = 0; at < BIG; at += PG) {
			bool in = ((phys + at) & mask) == (base & mask);

			if (!at)
				first = in;
			else if (in != first)
				return true;
		}
	}
	return phys < 0x100000;
}

static uint64_t n_large, n_cut;
static uint64_t places; /* of all that was made, in this order */

static void check_mapped(const struct area *a, bool fresh)
{
	uint64_t va = a->at, size;
	bool had_table = false;

	CHECK(!(va % PG) && !(a->bytes % PG), "%#llx is not a page", L(va));
	CHECK(!mm_leaf_entry(va - PG, &size), "no hole before %#llx", L(va));
	CHECK(!mm_leaf_entry(va + a->bytes, &size), "no hole behind %#llx",
	      L(va));
	for (uint64_t off = 0; off < a->bytes; off += size) {
		uint64_t *e = mm_leaf_entry(va + off, &size), want = 0;

		CHECK(e, "%#llx is not mapped", L(va + off));
		if (size == BIG)
			CHECK(!((va + off) % BIG) && off + BIG <= a->bytes,
			      "large page at %#llx", L(va + off));
		switch (a->kind) {
		case MEMORY:
		case KSTACK:
			want = (*e & ADDR) | MEM;
			CHECK(page[(*e & ADDR) / PG].used == 1,
			      "%#llx has somebody else's page", L(va + off));
			if (fresh)
				page[(*e & ADDR) / PG].used = 2;
			break;
		case MAPPED:
			want = a->list[off / PG] | a->flags;
			break;
		default:
			want = (a->phys + off) | a->flags |
			       (size == BIG ? PS : 0);
			if (size == BIG)
				n_large++;
			if (size == BIG && fresh)
				CHECK(!mixed(a->phys + off),
				      "large page over two memory types: %#llx",
				      L(a->phys + off));
			if (size == PG && !((va + off) % BIG) &&
			    off + BIG <= a->bytes)
				had_table = true;
		}
		CHECK(*e == want, "%#llx: entry %#llx, not %#llx", L(va + off),
		      L(*e), L(want));
	}
	if (fresh && a->kind != DEVICE)
		for (uint64_t off = 0; off < a->bytes; off += PG) {
			uint64_t *e = mm_leaf_entry(va + off, &size);

			if (a->kind != MAPPED)
				page[(*e & ADDR) / PG].used = 1;
		}
	n_cut += had_table;
	if (fresh)
		for (uint64_t off = 0; off < a->bytes; off += PG)
			CHECK(flushed(stamp_of(va + off)),
			      "%#llx (kind %d) is used again without a flush",
			      L(va + off), a->kind);
}

static bool make(struct area *a)
{
	uint64_t n = rnd(4) ? 1 + rnd(12) : 1 + rnd(200);
	void *p = NULL;

	memset(a, 0, sizeof(*a));
	a->kind = 1 + rnd(4);
	a->bytes = n * PG;
	switch (a->kind) {
	case MEMORY:
		p = (rnd(2) ? vmalloc : vzalloc)(a->bytes - rnd(PG));
		break;
	case MAPPED:
		a->list = malloc(n * 8);
		for (uint64_t i = 0; i < n; i++)
			a->list[i] = (PAGES + rnd(1 << 20)) * PG;
		a->flags = P | NX | (rnd(2) ? W : 0) | (rnd(2) ? G : 0);
		p = vmap(a->list, n, a->flags);
		break;
	case DEVICE:
		a->phys = 0xC0000000 + rnd(1 << 18) * PG;
		if (!rnd(3)) { /* large */
			a->bytes = (1 + rnd(9)) * BIG + rnd(3) * rnd(512) * PG;
			if (rnd(2))
				a->phys &= ~(BIG - 1);
		}
		a->flags = P | W | NX | PWT | (rnd(2) ? PCD : 0) |
			   (rnd(2) ? G : 0);
		a->offset = rnd(2) ? rnd(PG) : 0;
		p = ioremap(a->phys + a->offset,
			    a->bytes - a->offset - rnd(PG - a->offset),
			    a->flags);
		CHECK(!p || (uint64_t)p % PG == a->offset, "offset");
		break;
	default:
		if (rnd(4))
			a->bytes = STACK;
		else
			a->bytes = (1 + rnd(9)) * PG;
		cleared = 0;
		p = mm_alloc_guarded_kstack(a->bytes);
	}
	a->at = (uint64_t)p & ~(PG - 1);
	places = (places ^ a->at) * 0x100000001B3ULL;
	if (p) {
		/* a kept one was never unmapped */
		for (uint64_t off = 0; a->kind == KSTACK && cleared == a->at &&
				       off < STACK; off += PG)
			stamp_of(a->at + off)[0] = 0;
		check_mapped(a, true);
		return true;
	}
	CHECK(faults || may_refuse, "kind %d: refused", a->kind);
	free(a->list);
	a->kind = NONE;
	return false;
}

static void drop(struct area *a)
{
	uint64_t size;
	void *p = (void *)(a->at + a->offset);

	check_mapped(a, false);
	for (uint64_t off = 0; off < a->bytes; off += PG) {
		uint64_t *e = mm_leaf_entry(a->at + off, &size);

		stamp(stamp_of(a->at + off));
		if (a->kind == MEMORY || a->kind == KSTACK)
			stamp(page[(*e & ADDR) / PG].stamp);
	}
	switch (a->kind) {
	case MEMORY:
		vfree(p);
		break;
	case MAPPED:
		vunmap(p);
		break;
	case DEVICE:
		iounmap(p);
		break;
	default:
		mm_free_guarded_kstack(p, a->bytes);
	}
	if (!threads && a->kind == KSTACK && a->bytes == STACK &&
	    mm_leaf_entry(a->at, &size))
		; /* kept for the next task */
	else if (!threads)
		for (uint64_t off = 0; off < a->bytes; off += PG)
			CHECK(!mm_leaf_entry(a->at + off, &size),
			      "%#llx is still mapped", L(a->at + off));
	free(a->list);
	memset(a, 0, sizeof(*a));
}

/* ---- the tests ---------------------------------------------------------------------- */

#define KEPT 16
/* Everything has been given back: what may be left? */
static void check_empty_at(int line)
{
	vmalloc_flush();
	CHECK(!test_waiting(), "pages wait after a flush");
	CHECK(!test_check_tree(), "line %d: %llu pieces are left", line,
	      L(test_check_tree()));
	CHECK(!objects, "%llu objects are left", L(objects));
	CHECK(!test_used(false) && !test_used(true), "%llu and %llu bytes in use",
	      L(test_used(false)), L(test_used(true)));
	CHECK(PAGES - 1 - n_free <= KEPT * STACK / PG, "%llu pages are lost",
	      L(PAGES - 1 - n_free));
}

#define check_empty() check_empty_at(__LINE__)

static void random_mtrrs(void)
{
	mtrr_cap = 0x500 | rnd(12);
	mtrr_def = rnd(8) ? 0xC06 : 6;
	for (int i = 0; i < 12; i++) {
		uint64_t size = PG << rnd(17);

		mtrr[2 * i] = ((0xC0000000 + rnd(1 << 18) * PG) &
			       ~(size - 1)) | rnd(7);
		mtrr[2 * i + 1] = ((0x7FFFFFFFFFULL & ~(size - 1)) & ADDR) |
				  (rnd(4) ? 1 << 11 : 0);
	}
}

static void one_thread(int steps, int slots)
{
	struct area *a = calloc((size_t)slots, sizeof(*a));
	int late = 0;

	for (int i = 0; i < steps; i++) {
		struct area *x = &a[rnd((uint64_t)slots)];

		if (!rnd(50))
			set_wait(irqs_off);
		if (!rnd(200))
			random_mtrrs();
		if (x->kind)
			drop(x);
		else
			make(x);
		if (!rnd(16))
			test_fit(test_VMALLOC + rnd(bytes_in_area),
				 PG * (1 + rnd(1 << rnd(28))));
		if (!rnd(200)) {
			test_check_tree();
			for (int k = 0; k < slots; k++)
				if (a[k].kind)
					check_mapped(&a[k], false);
		}
		/* (a stack that is kept is no occasion to look) */
		late = irqs_off || test_waiting() < 512 ? 0 : late + 1;
		CHECK(late < 25 || no_answer, "%llu pages wait", L(test_waiting()));
	}
	set_wait(true);
	for (int k = 0; k < slots; k++)
		if (a[k].kind)
			drop(&a[k]);
	free(a);
	no_answer = false;
	check_empty();
}

/* Nothing but addresses, until there are none left. */
static void full(void)
{
	static struct {
		uint64_t at, bytes;
	} a[3000];
	uint64_t before;
	int n = 0, refused = 0;

	may_refuse = 1;
	vmalloc_flush();
	for (int i = 0; i < 40000; i++) {
		bool large = rnd(2);
		uint64_t pages = 1 + rnd(1ULL << (10 + rnd(16)));
		uint64_t phys = rnd(1 << 20) * PG, at;

		if (n && !rnd(refused % 100 > 50 ? 2 : 5)) {
			int k = (int)rnd((uint64_t)n);

			test_piece_drop(a[k].at);
			a[k] = a[--n];
			continue;
		}
		if (n == 3000)
			continue;
		if (!test_piece_new(pages, large, phys, &at)) {
			refused++;
			vmalloc_flush();
			/* (a little more is asked for with a large one) */
			CHECK(!test_fit(0, (pages + 1) * PG + 2 * BIG),
			      "%llu pages refused, but there is room",
			      L(pages));
			continue;
		}
		CHECK(!large || !((at ^ phys) % BIG),
		      "%#llx for memory at %#llx", L(at), L(phys));
		a[n].at = at;
		a[n++].bytes = (pages + 1) * PG;
		if (i % 100 == 0)
			test_check_tree();
	}
	CHECK(refused > 100, "the area was never full");
	/* what waits for a flush is enough */
	for (int k = 0; k < n; k++)
		test_piece_drop(a[k].at);
	before = others;
	{
		uint64_t at, size = 0;

		for (uint64_t s = TB; s >= GB; s -= GB)
			if (test_fit(0, s)) {
				size = s;
				break;
			}
		set_wait(false);
		CHECK(!test_piece_new(size / PG + GB / PG, false, 0, &at),
		      "got %#llx", L(at));
		CHECK(others == before, "flushed with interrupts off");
		set_wait(true);
		if (test_piece_new(size / PG + GB / PG, false, 0, &at)) {
			CHECK(others > before, "without a flush");
			test_piece_drop(at);
		}
	}
	may_refuse = 0;
	check_empty();
}

static void stacks(void)
{
	static uint8_t used[65536];
	static uint64_t slot[65536];
	uint64_t start, end, far = 0, last = 0, size;
	void *s[40];

	test_stack_area(&start, &end);
	CHECK(start > test_VMALLOC && end < test_VMALLOC + bytes_in_area,
	      "the stacks are outside");
	/* where they lie: not one behind the other, but close together */
	for (int i = 0; i < 40; i++) {
		s[i] = mm_alloc_guarded_kstack(STACK);
		CHECK(s[i], "no stack");
		CHECK((uint64_t)s[i] > start && (uint64_t)s[i] < end,
		      "stack at %p", s[i]);
		far += (uint64_t)s[i] - last != STACK + PG;
		CHECK((uint64_t)s[i] - start < (1024 + 1) * (STACK + PG),
		      "the first stacks need many tables");
		last = (uint64_t)s[i];
	}
	CHECK(far > 30, "one stack behind the other");
	CHECK(!mm_leaf_entry((uint64_t)s[3] - 1, &size), "no guard");
	for (int i = 0; i < 40; i++)
		mm_free_guarded_kstack(s[i], STACK);
	/* the last one is the first to be used again, and empty */
	CHECK(mm_alloc_guarded_kstack(STACK) == s[15] &&
		      cleared == (uint64_t)s[15],
	      "a kept stack");
	mm_free_guarded_kstack(s[15], STACK);
	CHECK(!mm_alloc_guarded_kstack(0) && !mm_alloc_guarded_kstack(100),
	      "a stack of no size");
	/* what the pages carry with them has freed the slots of the others */
	vmalloc_flush();
	for (int i = 0; i < 65536 - KEPT; i++) {
		slot[i] = test_slot_take();
		CHECK(slot[i] < 65536 && !used[slot[i]], "slot %llu",
		      L(slot[i]));
		CHECK(slot[i] < 1024 || slot[i] < 8 * ((uint64_t)i + KEPT),
		      "slot %llu is far up", L(slot[i]));
		used[slot[i]] = 1;
	}
	CHECK(test_slot_take() == 65536, "more slots than there are");
	for (int i = 0; i < 40; i++) { /* the rest lies elsewhere */
		s[i] = mm_alloc_guarded_kstack(STACK);
		CHECK(s[i], "no stack");
		CHECK((i < KEPT) == ((uint64_t)s[i] > start &&
				     (uint64_t)s[i] < end),
		      "stack at %p", s[i]);
	}
	/* (the first ones are kept) */
	for (int i = 0; i < 40; i++)
		mm_free_guarded_kstack(s[i], STACK);
	for (int i = 0; i < 65536 - KEPT; i++)
		test_slot_free(slot[i]);
	vmalloc_flush();
}

static void wrong(void)
{
	static char no[64];
	void *v = vmalloc(3 * PG), *d = ioremap(0xD0000000, 2 * PG, MEM | PWT);
	const void *bad[] = { no, (char *)v + PG, (char *)v - PG, d,
			      (void *)(test_VMALLOC + bytes_in_area), NULL };
	uint64_t start, end;

	test_stack_area(&start, &end);
	bad[N(bad) - 1] = (void *)start;
	expect_warning = 1;
	for (volatile unsigned i = 0; i < N(bad); i++)
		if (!setjmp(warned)) {
			vfree(bad[i]);
			CHECK(0, "vfree of %p", bad[i]);
		}
	if (!setjmp(warned)) {
		iounmap(v);
		CHECK(0, "iounmap of vmalloc's");
	}
	vfree(v);
	if (!setjmp(warned)) {
		vfree(v);
		CHECK(0, "vfree twice");
	}
	expect_warning = 0;
	iounmap(d);
	vfree(NULL);
	vunmap(NULL);
	iounmap(NULL);
	CHECK(!vmalloc(0) && !vmap(NULL, 0, MEM), "nothing");
	CHECK(!vmalloc(~0ULL) && !vmalloc(1ULL << 63), "too much");
	may_refuse = 1;
	CHECK(!ioremap(0, 0, MEM) && !ioremap(PG, ~0ULL - 100, MEM) &&
		      !ioremap(~0ULL - 100, 200, MEM) &&
		      !ioremap(5, ~0ULL, MEM),
	      "no such device");
	may_refuse = 0;
	check_empty();
}

/* The memory for a new stack is there, but still waits for a flush. */
static void last_stack(void)
{
	static uint64_t kept[PAGES];
	void *s[KEPT + 1], *v = vmalloc(9 * PG);
	uint64_t n = 0;

	for (int i = 0; i < KEPT; i++) /* none is left over */
		s[i] = mm_alloc_guarded_kstack(STACK);
	while (n_free)
		kept[n++] = mm_allocate_physical_page();
	CHECK(!mm_alloc_guarded_kstack(STACK), "a stack out of nothing");
	vmalloc_flush();
	for (uint64_t off = 0, size; off < 9 * PG; off += PG)
		stamp(page[(*mm_leaf_entry((uint64_t)v + off, &size) & ADDR) /
			   PG].stamp);
	vfree(v);
	for (int i = 0; i < 6; i++) {
		set_wait(false);
		CHECK(!mm_alloc_guarded_kstack(STACK) && !n_free,
		      "flushed where nobody may wait");
	}
	set_wait(true);
	s[KEPT] = mm_alloc_guarded_kstack(STACK);
	CHECK(s[KEPT], "no stack, but there was memory for one");
	while (n)
		put_page(kept[--n]);
	for (int i = 0; i <= KEPT; i++) {
		for (uint64_t off = 0, size; off < STACK; off += PG)
			stamp(page[(*mm_leaf_entry((uint64_t)s[i] + off, &size) &
				    ADDR) / PG].stamp);
		mm_free_guarded_kstack(s[i], STACK);
	}
	check_empty();
}

/* Another processor does not answer: nothing is used again before it does. */
static void silent(int steps)
{
	uint64_t before = others, all;

	no_answer = true;
	one_thread(steps, 100);
	all = others - before + unanswered;
	CHECK(unanswered > 10 && all < (uint64_t)steps / 10,
	      "%llu of %llu flushes without an answer", L(unanswered), L(all));
}

/* Without random numbers: the same calls give the same places. */
static void same_places(void)
{
	uint64_t at[2], s = seed;

	fixed = 1;
	for (int i = 0; i < 2; i++) {
		/* (the stacks that are kept are the first ones again) */
		test_forget();
		vmalloc_init(bytes_in_area, NULL);
		CHECK(!vmalloc_random(), "a random number");
		others++, here++;
		seed = s;
		places = 0;
		one_thread(3000, 60);
		at[i] = places;
	}
	CHECK(at[0] == at[1], "another place the second time");
	fixed = 0;
}

/* ---- threads ---- */

static int thread_steps;
static void *thread(void *arg)
{
	struct area a[24] = { 0 };

	seed = (uint64_t)arg * 1000003;
	set_gs();
	for (int i = 0; i < thread_steps; i++) {
		struct area *x = &a[rnd(24)];

		set_wait(rnd(4));
		if (x->kind)
			drop(x);
		else
			make(x);
		if (!rnd(500) && !irqs_off)
			vmalloc_flush();
		if (!rnd(300))
			test_check_tree();
	}
	set_wait(true);
	for (int i = 0; i < 24; i++)
		if (a[i].kind)
			drop(&a[i]);
	return NULL;
}

static void many(int steps)
{
	pthread_t t[6];

	threads = 1;
	thread_steps = steps;
	for (uint64_t i = 0; i < N(t); i++)
		pthread_create(&t[i], NULL, thread, (void *)(i + 1 + rnd(1000)));
	for (unsigned i = 0; i < N(t); i++)
		pthread_join(t[i], NULL);
	threads = 0;
	faults = 0;
	check_empty();
}

static void speed(void)
{
	struct timespec a, b;
	enum { ROUNDS = 200000 };
	uint64_t before = others;
	void *p[64] = { 0 };

	clock_gettime(CLOCK_MONOTONIC, &a);
	for (int i = 0; i < ROUNDS; i++) {
		int k = (int)rnd(64);

		if (p[k])
			vfree(p[k]);
		p[k] = vmalloc(4 * PG);
	}
	clock_gettime(CLOCK_MONOTONIC, &b);
	for (int k = 0; k < 64; k++)
		vfree(p[k]);
	printf("  %.2f us for 16 KB taken and given back, %.4f flushes\n",
	       ((double)(b.tv_sec - a.tv_sec) * 1e9 +
		(double)(b.tv_nsec - a.tv_nsec)) / ROUNDS / 1000,
	       (double)(others - before) / ROUNDS);
	check_empty();
}

int main(int argc, char **argv)
{
	int scale = argc > 1 ? atoi(argv[1]) : 1;

	seed = (uint64_t)time(NULL);
	if (argc > 2)
		seed = strtoull(argv[2], NULL, 0);
	printf("vmalloc area, seed %llu\n", L(seed));
	fflush(stdout);
	set_gs();
	model_start(TB * (1 + rnd(32)));
	/* before there are good random numbers, on one processor */
	smp = false;
	one_thread(3000, 40);
	smp = true;
	others++; /* it has seen nothing yet */
	random_there = 1;
	one_thread(30000 * scale, 300);
	wrong();
	stacks();
	last_stack();
	silent(10000 * scale);
	faults = 30;
	one_thread(30000 * scale, 200);
	faults = 0;
	CHECK(n_large > 1000 && n_cut > 100, "%llu large pages, %llu cut up",
	      L(n_large), L(n_cut));
	many(4000 * scale);
	faults = 40;
	many(4000 * scale);
	printf("  %llu page tables for up to 300 pieces at a time, %llu "
	       "flushes\n", L(n_tables), L(others));
	speed();
	same_places();
	bytes_in_area = TB;
	{ /* a new area, a small one */
		uint64_t key[2] = { rnd(~0ULL), 1 };

		test_forget();
		vmalloc_init(TB, key);
	}
	full();
	return 0;
}

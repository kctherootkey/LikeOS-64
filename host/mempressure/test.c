/* Files far bigger than memory through the page cache, on machines of 1 to
 * 16 GB (see host/test-mempressure.sh).
 *
 * While files are written and read in a stream, the rest of the kernel keeps
 * allocating: small and large objects, single frames, some of it with
 * interrupts off.  None of it may ever fail.  The reclaim thread runs at
 * once, late, or never; the last is the worst case, in which every
 * allocation has to make its own room.
 *
 * Copyright (C) 2026 The LikeOS Project */
#include <kernel/mm/memory.h>
#include <kernel/mm/slab.h>
#include <kernel/fs/pagecache.h>
#include <kernel/fs/vfs_sb.h>
#include <kernel/fs/icache.h>

/* the reclaim code, with its internals in reach */
#include "kernel/mm/vmscan.c"

extern int printf(const char *, ...);
extern int vsnprintf(char *, unsigned long, const char *, __builtin_va_list);
extern void exit(int);
extern void *calloc(unsigned long, unsigned long);
extern void free(void *);
extern int atoi(const char *);
extern char *strstr(const char *, const char *);
extern int clock_gettime(int, long *);

void machine_init(uint64_t ram_pages, uint64_t busy);
uint64_t machine_low_free(void);
uint64_t machine_low_reserve(void);
int machine_check(void);

uint64_t test_irq_flag = 0x200;
int test_locks_held, test_reclaim_wakes;
vfs_superblock_t *g_root_sb;
static int failures, warnings;
static unsigned long checks;

#define CHECK(cond, ...)                                             \
	do {                                                         \
		checks++;                                            \
		if (!(cond)) {                                       \
			if (failures++ < 10) {                       \
				printf("FAIL %s:%d: ", __FILE__, __LINE__); \
				printf(__VA_ARGS__);                 \
				printf("\n");                        \
			}                                            \
		}                                                    \
	} while (0)

void test_fatal(const char *what, const char *name)
{
	printf("FATAL: %s (%s)\n", what, name ? name : "?");
	exit(1);
}

int kprintf(const char *fmt, ...)
{
	char buf[512];
	__builtin_va_list ap;

	__builtin_va_start(ap, fmt);
	vsnprintf(buf, sizeof(buf), fmt, ap);
	__builtin_va_end(ap);
	if (strstr(buf, "WARN") || strstr(buf, "SLAB: ") ||
	    strstr(buf, "mm_"))
		if (warnings++ < 10)
			printf("  kernel: %s", buf);
	return 0;
}

void panic(const char *fmt, ...)
{
	test_fatal("panic", fmt);
	for (;;)
		;
}

void *kalloc(size_t size)
{
	return slab_alloc(size);
}
void *kcalloc(size_t n, size_t size)
{
	return slab_calloc(n, size);
}
void kfree(void *p)
{
	slab_free(p);
}
uint64_t timer_ticks(void)
{
	return 0;
}
uint32_t timer_get_frequency(void)
{
	return 100;
}
unsigned long icache_chain_get(unsigned long s, unsigned long i,
			       struct vfs_superblock *sb)
{
	(void)s, (void)i, (void)sb;
	return 0;
}
int icache_flush_all(void)
{
	return 0;
}
void sched_yield_in_kernel(void)
{
}

/* A cache of kernel objects of its own, as the inode cache is. */
struct obj {
	struct obj *next;
	char body[600];
};
static struct obj *objs;
static unsigned long nobjs;

static unsigned long obj_count(void *arg)
{
	(void)arg;
	return nobjs;
}
static unsigned long obj_scan(void *arg, unsigned long nr)
{
	unsigned long n = 0;

	(void)arg;
	for (; n < nr && objs; n++) {
		struct obj *o = objs;

		objs = o->next;
		kfree(o);
		nobjs--;
	}
	return n;
}
static struct vm_shrinker obj_shrinker = { "objs", obj_count, obj_scan, 0, 0 };

static unsigned long rnd_state = 88172645463325252UL;
static unsigned long rnd(void)
{
	rnd_state ^= rnd_state << 13;
	rnd_state ^= rnd_state >> 7;
	return rnd_state ^= rnd_state << 17;
}

static vfs_sb_ops_t ops;
static vfs_superblock_t sb;

/* The other users of memory: a changing set of live objects. */
#define LIVE 4096
static void *live[LIVE];
static uint64_t live_page[LIVE];

static void other_users(int n)
{
	static const int sizes[] = { 32,   48,	 120,  200,  500, 1000,
				     2000, 2048, 2049, 4096, 9000, 20000 };

	while (n--) {
		int i = rnd() % LIVE, irq_off = rnd() % 4 == 0;
		int size = sizes[rnd() % (irq_off ? 8 : 12)];

		if (irq_off)
			test_irq_flag = 0;
		if (live[i])
			slab_free(live[i]);
		live[i] = slab_alloc(size);
		CHECK(live[i], "allocation of %d bytes failed, irqs %s", size,
		      irq_off ? "off" : "on");
		if (live[i])
			*(volatile char *)live[i] = 1;
		if (rnd() % 4 == 0) {
			if (live_page[i])
				mm_free_physical_page(live_page[i]);
			live_page[i] = mm_allocate_physical_page();
			CHECK(live_page[i], "page allocation failed");
		}
		test_irq_flag = 0x200;
	}
}

/* thread: 0 never runs, else runs this many cached pages after the wake */
static void stream(unsigned long file, unsigned long pages, int thread,
		   const char *what)
{
	unsigned long since = 0, hot_misses = 0;
	uint64_t min_free = ~0UL, min_low = ~0UL;
	long t0[2], t1[2];
	unsigned long nhot = pages / 24;

	clock_gettime(1, t0);
	for (unsigned long p = 0; p < pages; p++) {
		/* files of 256 MB */
		unsigned long f = file + (p >> 16);
		pc_page_t *pg = pagecache_get_for_write(f, p & 0xffff, 0, &sb,
							f, 1);

		CHECK(pg, "page %lu of the stream not cached", p);
		if (pg)
			pagecache_put(pg);
		/* a set of pages in constant use beside the stream */
		if (p % 4 == 0 && nhot) {
			static unsigned long h;
			pc_page_t *q;

			h = (h + 1) % nhot;
			q = pagecache_lookup_held(&sb, 7, h);
			if (!q) {
				hot_misses++;
				q = pagecache_get_for_write(7, h, 0, &sb, 7, 1);
			}
			CHECK(q, "hot page not cached");
			pagecache_put(q);
		}
		if (p % 16 == 0)
			other_users(1);
		if (p % 256 == 0) {
			struct obj *o = kalloc(sizeof(*o));

			CHECK(o, "object allocation failed");
			if (o) {
				o->next = objs;
				objs = o;
				nobjs++;
			}
		}
		if (mm_get_free_pages() < min_free)
			min_free = mm_get_free_pages();
		if (machine_low_free() < min_low)
			min_low = machine_low_free();
		if (thread && g_reclaim_wanted &&
		    ++since >= (unsigned long)thread) {
			g_reclaim_wanted = 0;
			vm_reclaim();
			since = 0;
		}
	}
	clock_gettime(1, t1);
	/* The memory kept for devices is there with the cache at its largest,
	 * but for what the other users' runs of pages take of it. */
	CHECK(!machine_low_reserve() || machine_low_reserve() < 12000 ||
		      min_low >= machine_low_reserve() / 2,
	      "low memory used up: %lu of %lu pages left",
	      (unsigned long)min_low, (unsigned long)machine_low_reserve());
	CHECK(test_locks_held == 0, "locks left held");
	CHECK(machine_check(), "free page counters are wrong");
	CHECK(slab_validate("test") == 0, "slab lists are wrong");
	/* pages in constant use stay: the first round brings each in once,
	 * the rest may cost a few */
	CHECK(file != 1000 ? hot_misses < nhot / 10 : 1,
	      "%lu of %lu pages in constant use were dropped", hot_misses,
	      nhot);
	printf("  %-34s %5lu MB, least free %7lu KB, %4ld ms\n", what,
	       pages / 256, (unsigned long)min_free * 4,
	       (t1[0] - t0[0]) * 1000 + (t1[1] - t0[1]) / 1000000);
}

int main(int argc, char **argv)
{
	int gb = argc > 1 ? atoi(argv[1]) : 1;
	/* On the biggest machines all but 6 GB is in programs' hands, which
	 * leaves the allocator the whole map to search and this test a size
	 * of its own that a build machine can hold. */
	unsigned long total = (unsigned long)gb << 18;
	unsigned long ram = gb > 16 ? 6UL << 18 : total, over = ram + ram / 2;
	slab_stats_t s0, s1;
	pc_stats_t pc;

	machine_init(total, total - ram);
	slab_init();
	pagecache_init();
	vm_register_shrinker(&obj_shrinker);
	g_reclaim_ready = 1;
	sb.ops = &ops;
	printf("machine with %d GB: %lu MB kept below 4 GB\n", gb,
	       (unsigned long)machine_low_reserve() / 256);

	slab_get_stats(&s0);
	/* fills memory for the first time */
	stream(1000, over, 512, "stream, reclaim thread in time");
	if (gb == 16) {
		slab_get_stats(&s1);
		CHECK(s1.total_pages_used * PAGE_SIZE > 256UL << 20,
		      "the test does not reach past the old limit");
	}
	stream(2000, ram / 2, 65536, "stream, reclaim thread late");
	stream(3000, ram / 2, 0, "stream, reclaim thread never runs");

	/* memory taken by programs: file pages make way, all of them */
	{
		unsigned long got = 0, want;
		uint64_t *held;

		pagecache_get_stats(&pc);
		want = pc.total_pages * 9 / 10;
		held = calloc(want, sizeof(*held));
		for (; got < want; got++) {
			held[got] = mm_allocate_physical_page();
			CHECK(held[got], "a program's page %lu of %lu failed",
			      got, want);
			if (!held[got])
				break;
		}
		other_users(2000);
		while (got)
			mm_free_physical_page(held[--got]);
		free(held);
	}

	/* everything given back again */
	for (int i = 0; i < LIVE; i++) {
		slab_free(live[i]);
		if (live_page[i])
			mm_free_physical_page(live_page[i]);
	}
	obj_scan(0, ~0UL);
	pagecache_invalidate_all();
	slab_shrink();
	slab_get_stats(&s1);
	pagecache_get_stats(&pc);
	CHECK(pc.total_pages == 0, "%lu cached pages left",
	      (unsigned long)pc.total_pages);
	CHECK(s1.total_pages_used <= s0.total_pages_used + 2 * SLAB_NUM_CLASSES,
	      "slab keeps %lu pages (%lu at the start)",
	      (unsigned long)s1.total_pages_used,
	      (unsigned long)s0.total_pages_used);
	CHECK(machine_check(), "free page counters are wrong at the end");
	CHECK(!warnings, "%d kernel warnings", warnings);
	printf("  %lu checks, %d failed\n", checks, failures);
	return failures != 0;
}

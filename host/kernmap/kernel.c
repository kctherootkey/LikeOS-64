/*
 * The kernel's first memory code on the page tables of the real boot loader:
 * from the jump into the kernel to the first address spaces, on hundreds of
 * made-up machines.  See test-kernel-boot-mm.sh.
 *
 * kernel/mm/memory.c and slab.c run as they are, but at addresses this
 * process can have (mmu.h).  After every step all page tables are walked:
 * what must be mapped is, at its place and with its rights, nothing else is,
 * and nothing can be both written and executed.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <kernel/dev/video/fb.h>
#include <kernel/fs/pagecache.h>
#include <kernel/ke/cpu_area.h>
#include <kernel/ke/interrupt.h>
#include <kernel/ke/percpu.h>
#include <kernel/ke/sched.h>
#include <kernel/ke/smp.h>
#include <kernel/mm/memory.h>
#include <kernel/mm/pti.h>
#include <kernel/mm/slab.h>
#include <kernel/mm/vmalloc.h>
#include <kernel/mm/vmscan.h>
#include "mmu.h"

int printf(const char *, ...);
int vprintf(const char *, __builtin_va_list);
int sscanf(const char *, const char *, ...);
void *calloc(size_t, size_t);
void *fopen(const char *, const char *);
char *fgets(char *, int, void *);
int fclose(void *);
int fflush(void *);
int atoi(const char *);
int fork(void);
int waitpid(int, int *, int);
void _exit(int) __attribute__((noreturn));
void *mmap(void *, size_t, int, int, int, long);

#define P(x) ((unsigned long long)(x))
#define MB 0x100000ULL
#define GB 0x40000000ULL
#define TOP_HALF 0xFFFF800000000000ULL

/* What memory.h names (test-kernel-boot-mm.sh). */
uint64_t test_PHYS_MAP, test_VMALLOC, test_PAGEREF;
char *test_text_start, *test_text_end, *test_rodata_start, *test_rodata_end,
	*test_data_start, *test_data_end, *test_bss_start, *test_bss_end,
	*test_end;
/* What the test script adds to memory.c. */
bool test_page_in_use(uint64_t phys);
uint64_t test_window_used_end(void);
uint64_t test_managed_end(void);
uint64_t test_managed_start(void);
uint64_t test_wrong_count(void);
uint64_t mm_virt_to_phys_heap(uint64_t virt);

static struct start_state m;
static const char *step = "start";
static struct counts {
	u64 machines, started, checks, pages, large_image, two_slots, no_nx,
		own_pool, old, alone, huge, low_stack, refs_small, refs_large, large_devices;
	u64 affected, own_tables, numbered;
	u64 twins, place[400];
} *sum;

/* Some machines are started twice with "nokaslr", with other random numbers:
 * 1 the first time, 2 the second.  Everything has to be in the same place. */
static int twin;
static int n_places;

static uint64_t seed;
static uint64_t rnd(uint64_t n)
{
	uint64_t z = (seed += 0x9E3779B97F4A7C15ULL);

	z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
	z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
	return (z ^ (z >> 31)) % n;
}

#define CHECK(c, ...)                                             \
	do {                                                      \
		sum->checks++;                                    \
		if (!(c)) {                                       \
			printf("FAIL %s:%d: %s: ", __FILE__, __LINE__, step); \
			printf(__VA_ARGS__);                      \
			printf("\n");                             \
			fflush(0);                                \
			_exit(1);                                 \
		}                                                 \
	} while (0)

/* ---- the rest of the kernel -------------------------------------------------- */

static int talk, smp;
uint32_t g_cpu_features_ext;
volatile uint32_t g_smp_up_mode;

int kprintf(const char *fmt, ...)
{
	__builtin_va_list ap;

	if (talk) {
		__builtin_va_start(ap, fmt);
		vprintf(fmt, ap);
		__builtin_va_end(ap);
	}
	/* a machine without a block of memory for the pool may say so */
	for (const char *p = fmt; *p; p++)
		if (p[0] == 'E' && p[1] == 'R' && p[2] == 'R')
			die("%s: the kernel says: %s", step, fmt);
	return 0;
}
void __warn_printk(const char *fmt, ...);
void __warn_printk(const char *fmt, ...)
{
	die("%s: WARN: %s", step, fmt);
}
int sched_is_smp(void)
{
	return smp;
}
static percpu_t cpu;
percpu_t *percpu_get(uint32_t id)
{
	return id ? NULL : &cpu;
}
uint32_t percpu_get_online_count(void)
{
	return 1;
}
struct task *sched_current(void)
{
	return NULL;
}
void smp_tlb_shootdown_sync(void)
{
	mmu_other_flush(0);
}
/* (smp_tlb_shootdown_kernel_sync() is the kernel's) */
bool test_send_and_wait(bool kernel);
bool test_send_and_wait(bool kernel)
{
	CHECK(cpu.preempt_count > 0, "could be moved to another processor");
	mmu_other_flush(kernel);
	return true;
}
void smp_tlb_shootdown_mm_sync(uint64_t pml4)
{
	(void)pml4;
	mmu_other_flush(0);
}

void sched_mmu_track_enter(uint64_t pml4)
{
	(void)pml4;
}
void sched_mmu_track_done(uint64_t pml4)
{
	(void)pml4;
}
uint64_t vm_wmark_min(void)
{
	return 0;
}
void vm_check_free_memory(void)
{
}
unsigned long vm_direct_reclaim(unsigned long pages)
{
	(void)pages;
	return 0;
}
unsigned long vm_direct_reclaim_some(void)
{
	return 0;
}
void pagecache_get_stats(pc_stats_t *stats)
{
	mm_memset(stats, 0, sizeof(*stats));
}

/* Half of the machines have no good random numbers yet. */
static int random_there;
int random_get_bytes(void *buf, size_t len, unsigned int flags);
int random_get_bytes(void *buf, size_t len, unsigned int flags)
{
	(void)flags;
	if (!random_there)
		return -1;
	if (twin) {
		static uint8_t n;

		mm_memset(buf, twin * 100 + n++, len);
		return (int)len;
	}
	for (size_t i = 0; i < len; i++)
		((uint8_t *)buf)[i] = (uint8_t)rnd(256);
	return (int)len;
}
uint64_t siphash_2_4(const uint8_t key[16], const void *data, size_t len);
uint64_t siphash_2_4(const uint8_t key[16], const void *data, size_t len)
{
	uint64_t h = 0xcbf29ce484222325ULL;

	for (int i = 0; i < 16; i++)
		h = (h ^ key[i]) * 0x100000001B3ULL;
	for (size_t i = 0; i < len; i++)
		h = (h ^ ((const uint8_t *)data)[i]) * 0x100000001B3ULL;
	return h ^ h >> 29;
}

/* Pages that vmalloc.c gives back: no processor may still reach them. */
void test_free_pages(const uint64_t *phys, unsigned n);
void test_free_pages(const uint64_t *phys, unsigned n)
{
	for (unsigned i = 0; i < n; i++)
		CHECK(!mmu_still_used(phys[i], m.physmap_base,
				      g_direct_map_bytes),
		      "page %llx given back while it can be reached",
		      P(phys[i]));
	mm_free_physical_pages_batch(phys, n);
}
/* What was unmapped in the vmalloc area is flushed later, as long as nobody
 * else has got the address (that is a translation that changed) or the page. */
static int may_stay(u64 real, u64 phys)
{
	return real - m.vmalloc_base < VMALLOC_MAX_BYTES &&
	       test_page_in_use(phys);
}

/* ---- what must be mapped ------------------------------------------------------- */

static u64 image_phys[KERNEL_IMAGE_WINDOW / PAGE_SIZE];
static int parts_known; /* a finished kernel, not a made-up one */
static u64 used_end; /* of the window of the image, a real address */
static struct extra {
	u64 virt, bytes;
	u64 phys; /* ~0: any */
	u64 cache; /* bits 3 and 4 of the entries */
	int ro;
} extra[4096];
static int n_extra;
static struct device {
	u64 start, end, cache; /* of the direct map */
} device[16];
static int n_device;
static struct hole {
	u64 start, end; /* physical, taken out of the direct map */
} hole[16];
static int n_hole;

static void extra_add(void *virt, u64 bytes, u64 phys, u64 cache)
{
	extra[n_extra++] = (struct extra){ to_real((u64)virt), bytes, phys,
					   cache, 0 };
}
static void extra_drop(void *virt)
{
	for (int i = 0; i < n_extra; i++)
		if (extra[i].virt == to_real((u64)virt)) {
			extra[i] = extra[--n_extra];
			return;
		}
	die("the test looks for a mapping it has not made");
}

static int must_keep(u64 phys);

enum { IDENTITY = 1, REMAPPED = 2, FILLED = 4, ISOLATED = 8 };

/* The image page at `off' has a read-only first address? */
static u64 *alias_lo, *alias_hi;
static int n_alias;

/* Physical ranges of code and constants. */
static void find_aliases(void)
{
	static u64 lo[KERNEL_IMAGE_WINDOW / PAGE_SIZE],
		hi[KERNEL_IMAGE_WINDOW / PAGE_SIZE];
	u64 n = (test_data_start - test_text_start) / PAGE_SIZE;

	alias_lo = lo;
	alias_hi = hi;
	for (u64 i = 0; i < n; i++) {
		if (n_alias && hi[n_alias - 1] == image_phys[i]) {
			hi[n_alias - 1] += PAGE_SIZE;
			continue;
		}
		lo[n_alias] = image_phys[i];
		hi[n_alias++] = image_phys[i] + PAGE_SIZE;
	}
}
static int is_alias(u64 phys)
{
	for (int i = 0; i < n_alias; i++)
		if (phys >= alias_lo[i] && phys < alias_hi[i])
			return 1;
	return 0;
}

/* How far [phys, ...) is the same: the next address where one of the lists
 * begins or ends. */
static u64 same_until(u64 phys, u64 end)
{
#define EDGE(x)                                     \
	do {                                        \
		if ((x) > phys && (x) < end)        \
			end = (x);                  \
	} while (0)
	for (int i = 0; i < n_alias; i++) {
		EDGE(alias_lo[i]);
		EDGE(alias_hi[i]);
	}
	for (int i = 0; i < n_device; i++) {
		EDGE(device[i].start);
		EDGE(device[i].end);
	}
	for (int i = 0; i < n_hole; i++) {
		EDGE(hole[i].start);
		EDGE(hole[i].end);
	}
	return end;
}

static void check_direct(const struct walk *w, int state)
{
	u64 base = w->phys, end = base + w->size, at = base;

	CHECK(w->base - m.physmap_base == w->phys, "direct map: %llx -> %llx",
	      w->base, w->phys);
	if (state & REMAPPED)
		CHECK(w->noexec && w->global, "direct map of %llx: entry %llx", base,
	      w->leaf);
	while (at < end) {
		u64 next = same_until(at, end), cache = 0;

		for (int i = 0; i < n_device; i++)
			if (at >= device[i].start && at < device[i].end)
				cache = device[i].cache;
		CHECK(w->writable == !((state & REMAPPED) && is_alias(at)),
		      "direct map of %llx is%s writable", at,
		      w->writable ? "" : " not");
		CHECK((w->leaf & 0x18) == cache,
		      "direct map of %llx: cache bits %llx, not %llx", at,
		      w->leaf & 0x18, cache);
		for (int i = 0; i < n_hole; i++)
			CHECK(at < hole[i].start || at >= hole[i].end,
			      "direct map of %llx should be gone", at);
		at = next;
	}
}

static void check_image(const struct walk *w, int state)
{
	u64 text = to_real((u64)test_text_start);

	for (u64 va = w->base; va < w->base + w->size; va += PAGE_SIZE) {
		u64 i = (va - text) / PAGE_SIZE;

		CHECK(w->phys + (va - w->base) == image_phys[i],
		      "image page %llx moved", va);
	}
	if (!(state & REMAPPED))
		return;
	CHECK(w->base + w->size <= used_end, "window mapped behind its end: %llx",
	      w->base);
	CHECK(w->global, "image page %llx not global", w->base);
	if (w->base < to_real((u64)test_text_end)) {
		CHECK(!w->writable && !w->noexec, "code at %llx: entry %llx",
		      w->base, w->leaf);
		CHECK(w->base + w->size <=
			      PAGE_ALIGN(to_real((u64)test_text_end)) ||
			      w->size > PAGE_SIZE,
		      "code beyond its end");
	} else if (w->base < to_real((u64)test_data_start)) {
		CHECK(!w->writable && w->noexec,
		      "constants at %llx: entry %llx", w->base, w->leaf);
	} else {
		CHECK(w->writable && w->noexec, "data at %llx: entry %llx",
		      w->base, w->leaf);
	}
}

/* How many references each page has. */
static void check_refs(const struct walk *w, int state)
{
	CHECK(w->writable && !(w->leaf & 0x18), "page references: entry %llx",
	      w->leaf);
	if (state & REMAPPED)
		CHECK(w->noexec && w->global, "page references: entry %llx",
		      w->leaf);
	for (u64 at = 0; at < w->size; at += PAGE_SIZE) {
		CHECK(test_page_in_use(w->phys + at),
		      "page references in free memory at %llx", w->phys + at);
		if (state & FILLED && !(at % (16 * PAGE_SIZE)))
			CHECK(!must_keep(w->phys + at),
			      "page references in %llx", w->phys + at);
	}
	sum->refs_small += w->size == PAGE_SIZE;
	sum->refs_large += w->size > PAGE_SIZE;
}
static void check_refs_size(u64 bytes)
{
	u64 pages = (test_managed_end() - test_managed_start()) / PAGE_SIZE;

	/* not before there is a page allocator */
	if (!test_managed_end())
		return;
	CHECK(bytes >= pages * 2 && bytes < pages * 2 + 2 * MB,
	      "%llx bytes of references for %llu pages", bytes, pages);
	/* a small rest is no reason for one more large page */
	pages = PAGE_ALIGN(pages * 2);
	if (pages % (2 * MB) < 64 * PAGE_SIZE)
		CHECK(bytes == pages, "%llx bytes for %llx of references", bytes,
		      pages);
}

/* A page of the tables themselves: not given away, not the loader's to take
 * back. */
static void check_table(u64 phys)
{
	sum->pages++;
	CHECK(phys < 27 * MB || test_page_in_use(phys),
	      "page table at %llx is free memory", phys);
}

/* ---- what a program's tables map of the kernel (pti.h) ---- */

/* the code of the ways in and out, part of the image */
uint8_t *test_entry_text_start, *test_entry_text_end;
static int n_processors;

static int in_entry_text(u64 real)
{
	return real - to_real((u64)test_entry_text_start) <
	       (u64)(test_entry_text_end - test_entry_text_start);
}

/* `table': the one a program runs on.  Its upper half has the entry code, not
 * writable, the second page of each processor's data, and the areas of the
 * processors, which audit() has looked at. */
static void audit_program(u64 table)
{
	const u64 *l4 = (u64 *)mmu_phys(table);
	const u64 *kernel = (u64 *)mmu_phys(mmu.cr3 & ~0xfffULL);
	u64 areas = to_real(CPU_ENTRY_BASE), code = 0, data = 0;

	for (int a = 256; a < 512; a++) {
		const u64 *l3;

		if (a == (int)(areas >> 39 & 511)) {
			CHECK(l4[a] == kernel[a], "the processors' areas");
			continue;
		}
		if (!(l4[a] & 1))
			continue;
		CHECK(l4[a] != kernel[a], "all of the kernel's entry %d", a);
		check_table(l4[a] & 0x000FFFFFFFFFF000ULL);
		l3 = (u64 *)mmu_phys(l4[a] & 0x000FFFFFFFFFF000ULL);
		for (int b = 0; b < 512; b++) {
			u64 va = 0xFFFFULL << 48 | (u64)a << 39 | (u64)b << 30;
			struct walk w, k;

			if (!(l3[b] & 1))
				continue;
			for (u64 end = va + GB; va != end; va = w.base + w.size) {
				if (!mmu_walk(table, va, &w))
					continue;
				CHECK(!w.user && w.size == PAGE_SIZE,
				      "%llx for a program", w.base);
				CHECK(mmu_walk(mmu.cr3, va, &k) &&
					      k.phys + (va - k.base) == w.phys,
				      "%llx -> %llx, elsewhere for the kernel",
				      va, w.phys);
				if (in_entry_text(va)) {
					CHECK(!w.writable && !w.noexec,
					      "entry code: %llx", w.leaf);
					code += PAGE_SIZE;
					continue;
				}
				for (int i = 0; i < n_processors; i++)
					if (va == to_real((u64)cpu_area_percpu(
							 (uint32_t)i)) +
							  PAGE_SIZE)
						goto known;
				CHECK(0, "a program can read %llx", va);
known:
				CHECK(w.writable && w.noexec,
				      "a processor's data: %llx", w.leaf);
				data += PAGE_SIZE;
			}
		}
	}
	CHECK(code == (u64)(test_entry_text_end - test_entry_text_start),
	      "%llx bytes of entry code", code);
	CHECK(data == (u64)n_processors * PAGE_SIZE,
	      "%llx bytes of data for %d processors", data, n_processors);
}

static void audit(int state)
{
	static u64 seen[4096];
	u64 text = to_real((u64)test_text_start), direct = 0, image = 0;
	u64 *l4 = (u64 *)mmu_phys(mmu.cr3 & ~0xfffULL), user = 0, refs = 0;
	int filled = 0;

	mmu_check_stale(step);
	if (state & ISOLATED)
		CHECK(!(mmu.cr4 & 1 << 7) && !mmu_any_global(),
		      "global translations, CR4 %llx", mmu.cr4);
	else if (state & REMAPPED)
		CHECK(mmu.cr4 & 1 << 7, "CR4 %llx", mmu.cr4);
	CHECK(mmu.cr0 & 1 << 16, "CR0 %llx", mmu.cr0);
	for (int i = 0; i < n_extra; i++)
		seen[i] = 0;
	for (int a = 0; a < 512; a++) {
		u64 *l3;

		if (!(l4[a] & 1))
			continue;
		filled += a >= 256;
		CHECK(a < 256 || !(l4[a] & 4), "top entry %d for programs", a);
		if (state & FILLED)
			check_table(l4[a] & 0x000FFFFFFFFFF000ULL);
		l3 = (u64 *)mmu_phys(l4[a] & 0x000FFFFFFFFFF000ULL);
		for (int b = 0; b < 512; b++) {
			u64 va = (u64)a << 39 | (u64)b << 30, end;

			if (!(l3[b] & 1))
				continue;
			if (a >= 256)
				va |= 0xFFFFULL << 48;
			end = va + GB;
			if (state & FILLED)
				check_table(l3[b] & 0x000FFFFFFFFFF000ULL);
			while (va != end) {
				struct walk w;
				int i;

				if (!mmu_walk(mmu.cr3, va, &w)) {
					va = w.base + w.size;
					continue;
				}
				va = w.base + w.size;
				CHECK(!(state & REMAPPED) || !w.writable ||
					      w.noexec || a < 256,
				      "%llx can be written and executed", w.base);
				if (a < 256) {
					user++;
					CHECK((state & IDENTITY) &&
						      w.base == w.phys,
					      "%llx is mapped", w.base);
					continue;
				}
				CHECK(!w.user, "%llx is open to programs",
				      w.base);
				if (w.base >= text &&
				    w.base - text < KERNEL_IMAGE_WINDOW) {
					check_image(&w, state);
					image += w.size;
					continue;
				}
				if (w.base >= m.physmap_base &&
				    w.base - m.physmap_base <
					    g_direct_map_bytes) {
					check_direct(&w, state);
					direct += w.size;
					continue;
				}
				if (w.base - m.pageref_base < GB) {
					check_refs(&w, state);
					refs += w.size;
					continue;
				}
				for (i = 0; i < n_extra; i++)
					if (w.base >= extra[i].virt &&
					    w.base - extra[i].virt <
						    extra[i].bytes)
						break;
				CHECK(i < n_extra,
				      "a mapping nobody asked for: %llx -> %llx",
				      w.base, w.phys);
				seen[i] += w.size;
				CHECK(w.writable == !extra[i].ro && w.noexec,
				      "%llx: entry %llx", w.base, w.leaf);
				CHECK((w.leaf & 0x18) == extra[i].cache,
				      "%llx: cache bits", w.base);
				if (extra[i].phys != ~0ULL)
					CHECK(w.phys == extra[i].phys + w.base -
								extra[i].virt,
					      "%llx -> %llx", w.base, w.phys);
				else
					CHECK(test_page_in_use(w.phys),
					      "%llx is mapped to free memory",
					      w.base);
			}
		}
	}
	check_refs_size(refs);
	{
		u64 gone = 0;

		for (int i = 0; i < n_hole; i++)
			gone += hole[i].end - hole[i].start;
		CHECK(direct == g_direct_map_bytes - gone,
		      "%llx bytes of direct map, not %llx", direct,
		      P(g_direct_map_bytes - gone));
	}
	if (state & REMAPPED)
		CHECK(image == used_end - text &&
			      used_end - text >=
				      m.kernel_bytes + KERNEL_HEAP_SIZE,
		      "%llx bytes of image, not %llx", image, used_end - text);
	else
		CHECK(image == KERNEL_IMAGE_WINDOW, "%llx bytes of image", image);
	for (int i = 0; i < n_extra; i++)
		CHECK(seen[i] == extra[i].bytes, "%llx: %llx of %llx bytes mapped",
		      extra[i].virt, seen[i], extra[i].bytes);
	CHECK((state & IDENTITY) || !user, "%llu pages below", user);
	if (state & FILLED)
		CHECK(filled == 256, "%d top entries of the kernel", filled);
}

/* ---- memory in use ----------------------------------------------------------------- */

/* The loader's own page tables. */
static u64 loader_table[8192];
static int n_loader_table;

static void loader_tables(u64 table, int level)
{
	u64 *t = (u64 *)mmu_phys(table);

	CHECK(n_loader_table < 8192, "too many page tables");
	loader_table[n_loader_table++] = table;
	for (int i = 0; i < 512 && level > 1; i++)
		if ((t[i] & 1) && !(t[i] & 0x80))
			loader_tables(t[i] & 0x000FFFFFFFFFF000ULL, level - 1);
}

static int must_keep(u64 phys)
{
	/* the image, heap and bitmap */
	u64 n = (used_end - to_real((u64)test_text_start)) / PAGE_SIZE, lo, hi;

	mm_pt_pool_range(&lo, &hi);
	if (phys >= lo && phys < hi)
		return 1;
	if (m.stack && phys >= m.stack - m.stack_bytes + 8 * PAGE_SIZE &&
	    phys < m.stack)
		return 1;
	for (u64 i = 0; i < n; i++)
		if (image_phys[i] == phys)
			return 1;
	for (int i = 0; i < n_loader_table; i++)
		if (loader_table[i] == phys)
			return 1;
	for (unsigned i = 0; i < m.n_pieces; i++)
		if (phys >= m.pieces[i].start && phys < m.pieces[i].end)
			return m.pieces[i].runtime ||
			       !((m.pieces[i].type >= 1 &&
				  m.pieces[i].type <= 4) ||
				 m.pieces[i].type == 7);
	return 1; /* no memory at all */
}

static void check_kept(void)
{
	u64 n = (used_end - to_real((u64)test_text_start)) / PAGE_SIZE;
	u64 end = test_managed_end(), at = 32 * MB, lo, hi, ours = 0, left = 0;

	for (u64 i = 0; i < n; i++)
		CHECK(test_page_in_use(image_phys[i]), "image page %llx is free",
		      image_phys[i]);
	for (int i = 0; i < n_loader_table; i++)
		CHECK(loader_table[i] < 32 * MB ||
			      test_page_in_use(loader_table[i]),
		      "the loader's page table %llx is free", loader_table[i]);
	mm_pt_pool_range(&lo, &hi);
	CHECK(lo || !hi, "pool %llx-%llx", P(lo), P(hi));
	for (int i = 0; i < n_loader_table; i++)
		CHECK(loader_table[i] < lo || loader_table[i] >= hi,
		      "pool on the loader's page table %llx", loader_table[i]);
	CHECK(!(m.flags & BOOT_KASLR_PT_POOL) ||
		      (lo == ((boot_info_t *)m.boot_info)->pt_pool_phys &&
		       hi - lo <= ((boot_info_t *)m.boot_info)->pt_pool_bytes),
	      "not the loader's pool");
	for (u64 p = lo; p < hi; p += PAGE_SIZE) {
		int in_pieces = 0;

		CHECK(test_page_in_use(p), "pool page %llx is free", p);
		for (u64 i = 0; i < n; i += 511)
			CHECK(image_phys[i] != p, "pool in the image");
		if (p % (64 * PAGE_SIZE) && p + PAGE_SIZE < hi)
			continue;
		for (unsigned i = 0; i < m.n_pieces; i++)
			if (p >= m.pieces[i].start && p < m.pieces[i].end)
				in_pieces = !m.pieces[i].runtime &&
					    ((m.pieces[i].type >= 1 &&
					      m.pieces[i].type <= 4) ||
					     m.pieces[i].type == 7);
		CHECK(in_pieces, "pool page %llx is not ours", p);
	}
	for (u64 i = 0; i < n; i++)
		CHECK(image_phys[i] < lo || image_phys[i] >= hi,
		      "pool in the image");
	if (m.stack)
		for (u64 p = m.stack - m.stack_bytes + 8 * PAGE_SIZE;
		     p < m.stack; p += PAGE_SIZE)
			CHECK(p < 32 * MB || test_page_in_use(p),
			      "the stack at %llx is free", p);
	/* everything the firmware keeps, and what is no memory */
	for (unsigned i = 0; i <= m.n_pieces; i++) {
		const struct start_piece *p = &m.pieces[i];
		u64 s = i < m.n_pieces ? p->start : end;

		for (u64 q = at; q < s && q < end; q += PAGE_SIZE)
			CHECK(test_page_in_use(q), "no memory at %llx, but free",
			      q);
		if (i == m.n_pieces)
			break;
		if (p->end > at)
			at = p->end;
		if (p->runtime || p->type == 0 || p->type > 7 || p->type == 5 ||
		    p->type == 6) {
			for (u64 q = s < 32 * MB ? 32 * MB : s;
			     q < p->end && q < end; q += PAGE_SIZE)
				CHECK(test_page_in_use(q),
				      "memory of the firmware free: %llx", q);
			continue;
		}
		for (u64 q = s < 32 * MB ? 32 * MB : s; q < p->end && q < end;
		     q += PAGE_SIZE) {
			ours++;
			left += !test_page_in_use(q);
		}
	}
	/* 128 MB of window, 48 MB of pool, the array of references */
	CHECK(left + (128 + 48 + 2) * MB / PAGE_SIZE + ours / 400 >= ours,
	      "only %llu of %llu pages left", left, ours);
	CHECK(mm_get_free_pages() == left, "%llu pages free, says %llu", left,
	      P(mm_get_free_pages()));
}

/* ---- the course of things -------------------------------------------------------------- */

static int state;

static void allocations(void)
{
	static u64 page[600];
	uint64_t before = mm_get_free_pages();
	int n = 0;

	while (n < 600 && before > 20000) {
		u64 p = mm_allocate_physical_page();

		CHECK(p && !(p & (PAGE_SIZE - 1)), "page %llx", p);
		CHECK(!must_keep(p), "page %llx is in use", p);
		for (int i = n - 1; i >= 0; i--)
			CHECK(page[i] != p, "page %llx twice", p);
		*(u64 *)phys_to_virt(p) = p;
		*(u64 *)phys_to_virt(p + PAGE_SIZE - 8) = p;
		page[n++] = p;
		if (n == 300 && m.ram_end > 5 * GB) { /* a piece from above */
			u64 q = mm_allocate_contiguous_pages_high(700);

			CHECK(q, "no 700 pages");
			for (int i = 0; i < 700; i += 33)
				CHECK(!must_keep(q + i * PAGE_SIZE),
				      "page %llx is in use", q + i * PAGE_SIZE);
			*(u64 *)phys_to_virt(q + 699 * PAGE_SIZE) = 1;
			mm_free_contiguous_pages(q, 700);
		}
	}
	for (int i = 0; i < n; i++) {
		CHECK(*(u64 *)mmu_phys(page[i]) == page[i], "contents of %llx",
		      page[i]);
		mm_free_physical_page(page[i]);
	}
	CHECK(mm_get_free_pages() == before, "%llu pages, before %llu",
	      P(mm_get_free_pages()), P(before));
}

static void small_memory(void)
{
	static struct {
		u64 *p, n;
	} a[400];

	for (int i = 0; i < 4000; i++) {
		int k = (int)rnd(400);

		if (a[k].p) {
			CHECK(a[k].p[0] == (u64)k + 1 &&
				      a[k].p[a[k].n - 1] == (u64)k + 1,
			      "allocation overwritten");
			kfree(a[k].p);
			a[k].p = NULL;
			continue;
		}
		a[k].n = 1 + rnd(rnd(20) ? 100 : 3000);
		a[k].p = kalloc(a[k].n * 8);
		CHECK(a[k].p, "no %llu bytes", a[k].n * 8);
		a[k].p[0] = a[k].p[a[k].n - 1] = k + 1;
		if (i % 64 == 0) {
			struct walk w;

			CHECK(mmu_walk(mmu.cr3, to_real((u64)a[k].p), &w) &&
				      mm_virt_to_phys_heap((u64)a[k].p) ==
					      w.phys + to_real((u64)a[k].p) -
						      w.base,
			      "physical address of %llx", P(a[k].p));
		}
	}
	for (int k = 0; k < 400; k++)
		kfree(a[k].p), a[k].p = NULL;
}

/* Addresses the kernel asks about. */
static void questions(void)
{
	struct walk w;
	u64 text = (u64)test_text_start;

	for (int i = 0; i < 300; i++) {
		u64 va = i % 9 == 2 ? to_alias(m.pageref_base) + rnd(32 * MB) :
			 i % 3 == 0 ? text + rnd(KERNEL_IMAGE_WINDOW) :
			 i % 3 == 1 ? PHYS_MAP_BASE + rnd(g_direct_map_bytes) :
				      to_alias(m.vmalloc_base) + rnd(GB);
		int there = mmu_walk(mmu.cr3, to_real(va), &w);

		CHECK(mm_is_page_mapped(va) == !!there, "%llx mapped?", va);
		CHECK(mm_get_physical_address(va) ==
			      (there ? w.phys + to_real(va) - w.base : 0) ||
			      i % 3 == 1,
		      "%llx is at %llx?", va, P(mm_get_physical_address(va)));
		CHECK(mm_get_page_flags(va) ==
			      (there ? (w.leaf & 0xfff) | (w.leaf & 1ULL << 63) :
				       0),
		      "flags of %llx", va);
	}
}

static void address_spaces(void)
{
	uint64_t *kernel = mm_get_current_address_space();
	uint64_t before = mm_get_free_pages();
	u64 kernel_cr3 = mmu.cr3 & ~0xfffULL, at = 0x4000000000ULL;
	/* pairs of tables stay pairs */
	static int kept;
	int keep = pti_on() && !kept++ ? 4 * 2 : 0;
	uint64_t *space[4];

	for (int i = 0; i < 4; i++) {
		u64 *l4, *k4 = (u64 *)mmu_phys(kernel_cr3), page;

		space[i] = mm_create_user_address_space();
		CHECK(space[i], "no address space");
		l4 = (u64 *)mmu_phys(virt_to_phys(space[i]));
		for (int k = 0; k < 512; k++)
			CHECK(l4[k] == (k < 256 ? 0 : k4[k]), "top entry %d", k);
		CHECK(!pti_on() || !(virt_to_phys(space[i]) & PAGE_SIZE),
		      "no pair");
		for (int k = 0; pti_on() && k < 256; k++)
			CHECK(!l4[PTI_USER + k], "entry %d of a program", k);
		page = mm_allocate_physical_page();
		CHECK(mm_map_page_in_address_space(
			      space[i], at, page,
			      PAGE_PRESENT | PAGE_WRITABLE | PAGE_USER),
		      "not mapped");
		mm_switch_address_space(space[i]);
		CHECK((mmu.cr3 & ~0xfffULL) == virt_to_phys(space[i]), "CR3");
		CHECK(!(mmu.cr3 & 0xfff) == !pti_pcid, "CR3 %llx", mmu.cr3);
		if (pti_on()) {
			struct walk w;

			CHECK(cpu.entry_user_cr3 << 1 >> 1 ==
				      (mmu.cr3 | PTI_CR3_USER_TABLE |
				       (pti_pcid ? PTI_CR3_USER_PCID : 0)),
			      "the program's CR3 %llx", P(cpu.entry_user_cr3));
			CHECK(mmu_walk(mmu.cr3, at, &w) && w.phys == page &&
				      w.noexec,
			      "the kernel can execute the program");
			CHECK(mmu_walk(virt_to_phys(space[i]) + PAGE_SIZE, at,
				       &w) && w.phys == page && !w.noexec &&
				      w.user && w.writable,
			      "the program's own memory");
			audit_program(virt_to_phys(space[i]) + PAGE_SIZE);
		}
		*(volatile u64 *)at = i + 77;
		CHECK(*(u64 *)mmu_phys(page) == (u64)i + 77, "wrong page");
		if (i == 2) { /* a mapping of the kernel made in this one */
			void *stack = mm_alloc_guarded_kstack(2 * PAGE_SIZE);

			CHECK(stack, "no stack");
			extra_add(stack, 2 * PAGE_SIZE, ~0ULL, 0);
			*(volatile char *)stack = 1;
		}
		mmu_check_stale(step);
	}
	mm_switch_address_space(space[0]);
	CHECK(*(volatile u64 *)at == 77, "the first space");
	*(volatile char *)to_alias(extra[n_extra - 1].virt) = 2;
	mm_switch_address_space(kernel);
	CHECK((mmu.cr3 & ~0xfffULL) == kernel_cr3, "back in the kernel's");
	for (int i = 0; i < 4; i++) {
		smp_tlb_shootdown_sync();
		mm_destroy_address_space(space[i]);
	}
	audit(state);
	{
		void *stack = (void *)to_alias(extra[n_extra - 1].virt);

		extra_drop(stack);
		mm_free_guarded_kstack(stack, 2 * PAGE_SIZE);
	}
	vmalloc_flush();
	CHECK(before - mm_get_free_pages() <= 3 + (u64)keep, "%llu pages lost",
	      P(before - mm_get_free_pages()));
}

static void stacks(void)
{
	enum { N = 120 };
	static void *s[N];
	static u64 size[N];

	for (int i = 0; i < 600; i++) {
		int k = (int)rnd(N);
		struct walk w;

		if (s[k]) {
			CHECK(*(u64 *)((char *)s[k] + size[k] - 8) == (u64)k,
			      "stack overwritten");
			mm_free_guarded_kstack(s[k], size[k]);
			/* a kept one stays mapped */
			if (!mmu_walk(mmu.cr3, to_real((u64)s[k]), &w))
				extra_drop(s[k]);
			s[k] = NULL;
			continue;
		}
		size[k] = rnd(4) ? KERNEL_STACK_SIZE :
				   (1 + rnd(9)) * PAGE_SIZE;
		s[k] = mm_alloc_guarded_kstack(size[k]);
		CHECK(s[k], "no stack");
		CHECK(!mmu_walk(mmu.cr3, to_real((u64)s[k]) - 1, &w),
		      "no guard below %llx", P(s[k]));
		for (int j = 0; j < n_extra; j++)
			if (extra[j].virt == to_real((u64)s[k]))
				goto known; /* one of the kept */
		extra_add(s[k], size[k], ~0ULL, 0);
known:
		for (u64 off = 0; off < size[k]; off += PAGE_SIZE)
			*(u64 *)((char *)s[k] + off) = k;
		*(u64 *)((char *)s[k] + size[k] - 8) = k;
		if (i % 50 == 0)
			audit(state);
	}
	audit(state);
	for (int k = 0; k < N; k++) {
		struct walk w;

		if (!s[k])
			continue;
		mm_free_guarded_kstack(s[k], size[k]);
		if (!mmu_walk(mmu.cr3, to_real((u64)s[k]), &w))
			extra_drop(s[k]);
	}
}

/* Framebuffers and register windows above everything, of many sizes: the
 * right memory with the right attributes, in large pages where that may be. */
static void big_devices(void)
{
	static struct {
		u64 at, pages;
	} a[12];

	mmu_mtrr_cap = 0x500 | 8;
	mmu_mtrr_def = rnd(4) ? 0xC06 : 0;
	for (int i = 0; i < 8; i++) {
		u64 size = PAGE_SIZE << rnd(15);

		mmu_mtrr[2 * i] = ((900 * GB + PAGE_SIZE * rnd(1 << 18)) &
				   ~(size - 1)) | 1;
		mmu_mtrr[2 * i + 1] = (0x7FFFFFFFFFULL & ~(size - 1) &
				       ~0xfffULL) | (rnd(4) ? 0x800 : 0);
	}
	for (int i = 0; i < 80; i++) {
		int k = (int)rnd(12), wc = (int)rnd(2);
		u64 phys = 900 * GB + 0x1000 * rnd(1 << 17), size, large = 0;
		u64 one = 0; /* in a large page */
		struct walk w;

		if (a[k].at) {
			mm_unmap_mmio(a[k].at, a[k].pages);
			extra_drop((void *)a[k].at);
			a[k].at = 0;
			continue;
		}
		if (rnd(2))
			phys &= ~(2 * MB - 1);
		a[k].pages = rnd(3) ? 512 + rnd(1 << rnd(14)) : 1 + rnd(9);
		size = a[k].pages * PAGE_SIZE;
		a[k].at = mm_map_mmio_flags(phys, a[k].pages,
					    wc ? MM_MMIO_WC : MM_MMIO_UC);
		CHECK(a[k].at, "%llu pages not mapped", a[k].pages);
		extra_add((void *)a[k].at, size, phys, wc ? 0x08 : 0x18);
		CHECK(!mmu_walk(mmu.cr3, to_real(a[k].at) - 1, &w) &&
			      !mmu_walk(mmu.cr3, to_real(a[k].at) + size, &w),
		      "no hole around %llx", a[k].at);
		for (u64 va = to_real(a[k].at), end = va + size; va < end;
		     va += w.size) {
			CHECK(mmu_walk(mmu.cr3, va, &w), "%llx", va);
			large += w.size > PAGE_SIZE;
			if (w.size > PAGE_SIZE)
				one = a[k].at + (va - to_real(a[k].at));
		}
		/* (not where tables are left of something else: with fixed places
		 * the first free one is taken) */
		if (size >= 4 * MB && !mmu_mtrr_def && !twin)
			CHECK(large, "no large page in %llx bytes", size);
		if (large)
			CHECK(!mm_kernel_entry(one, false),
			      "a page table in the place of a large page");
		sum->large_devices += large;
		*(volatile unsigned *)(a[k].at + size - 4) = 7;
		CHECK(*(unsigned *)mmu_phys(phys + size - 4) == 7,
		      "wrong registers");
		if (i % 8 == 0)
			audit(state);
	}
	for (int k = 0; k < 12; k++)
		if (a[k].at) {
			mm_unmap_mmio(a[k].at, a[k].pages);
			extra_drop((void *)a[k].at);
			a[k].at = 0;
		}
	vmalloc_flush();
	audit(state);
}

static void devices(void)
{
	/* registers below 4 GB, within one large page and across two, and
	 * above everything */
	u64 low = 0xFE000000 + 0x1000 * rnd(300), cross = 0xFD1FE000;
	u64 high = 900 * GB + 0x1000 * rnd(1000), at;

	mmu_device(0xFD000000, 0x2000000);
	mmu_device(900 * GB, GB);

	/* seen by both processors as ordinary memory before */
	(void)*(volatile char *)phys_to_virt(low);
	(void)*(volatile char *)phys_to_virt(low + 0x5000);
	at = mm_map_device_mmio(low, 3);
	CHECK(at == (u64)phys_to_virt(low), "registers at %llx", at);
	device[n_device++] = (struct device){ low, low + 0x3000, 0x18 };
	*(volatile unsigned *)at = 5;
	audit(state);

	at = mm_map_mmio_flags(cross, 4, MM_MMIO_WC);
	CHECK(at == (u64)phys_to_virt(cross), "memory at %llx", at);
	device[n_device++] = (struct device){ cross, cross + 0x4000, 0x08 };
	*(volatile unsigned *)(at + 0x3000) = 5;
	audit(state);

	at = mm_map_device_mmio(high + 0x10, 5);
	CHECK(at && !(at < (u64)phys_to_virt(0) + g_direct_map_bytes &&
		      at >= (u64)phys_to_virt(0)) &&
		      (at & 0xfff) == 0x10,
	      "registers at %llx", at);
	extra_add((void *)(at & ~0xfffULL), 5 * PAGE_SIZE, high, 0x18);
	CHECK(!mm_kernel_entry(at & ~(2 * MB - 1), true),
	      "a large page in the place of a page table");
	*(volatile unsigned *)at = 5;
	CHECK(*(unsigned *)mmu_phys(high + 0x10) == 5, "wrong registers");
	audit(state);
	big_devices();
	at = mm_map_mmio_flags(high, 3, MM_MMIO_WC);
	CHECK(at, "not mapped");
	extra_add((void *)at, 3 * PAGE_SIZE, high, 0x08);
	*(volatile unsigned *)at = 5;
	audit(state);
	mm_unmap_mmio(at, 3);
	extra_drop((void *)at);
	audit(state);
	mm_unmap_mmio((u64)phys_to_virt(cross), 4);
	n_device--;
	audit(state);
}

/* vmalloc(): the pages are its own, and all of them come back. */
static void memory_in_pages(void)
{
	static struct {
		char *p;
		u64 n;
	} a[60];
	uint64_t before;

	vmalloc_flush();
	before = mm_get_free_pages();
	for (int i = 0; i < 400; i++) {
		int k = (int)rnd(60);

		if (a[k].p) {
			for (u64 j = 0; j < a[k].n; j++)
				CHECK(*(u64 *)(a[k].p + j * PAGE_SIZE) ==
					      (u64)k * 1000 + j,
				      "overwritten");
			vfree(a[k].p);
			extra_drop(a[k].p);
			a[k].p = NULL;
			continue;
		}
		a[k].n = 1 + rnd(40);
		a[k].p = vzalloc(a[k].n * PAGE_SIZE - rnd(100));
		CHECK(a[k].p && kptr_plausible((u64)a[k].p), "no memory");
		extra_add(a[k].p, a[k].n * PAGE_SIZE, ~0ULL, 0);
		for (u64 j = 0; j < a[k].n; j++) {
			CHECK(!*(u64 *)(a[k].p + j * PAGE_SIZE), "not empty");
			*(u64 *)(a[k].p + j * PAGE_SIZE) = (u64)k * 1000 + j;
		}
		if (i % 40 == 0)
			audit(state);
	}
	for (int k = 0; k < 60; k++)
		if (a[k].p) {
			vfree(a[k].p);
			extra_drop(a[k].p);
			a[k].p = NULL;
		}
	vmalloc_flush();
	audit(state);
	/* (page tables, and slabs of the descriptions) */
	CHECK(before - mm_get_free_pages() <= 700, "%llu pages lost",
	      P(before - mm_get_free_pages()));
}

static void trampoline(void)
{
	u64 at = 0x8000;
	struct walk w;

	CHECK(mm_identity_map_for_smp(at, PAGE_SIZE), "no identity map");
	CHECK(mmu_walk(mmu.cr3, at, &w) && w.phys == at && !w.noexec,
	      "trampoline");
	mm_remove_smp_identity_map(at, PAGE_SIZE);
	CHECK(!mmu_walk(mmu.cr3, at, &w), "trampoline still mapped");
}

static void processors(void);
static void check_clac(void);

/* On the kernel's own stack (mm_switch_to_kernel_stack). */
void continue_system_startup(void)
{
	step = "after the identity map";
	state &= ~IDENTITY;
	audit(state);
	check_clac();
	step = "questions";
	questions();
	step = "pages";
	allocations();
	step = "small allocations";
	small_memory();
	audit(state);
	/* more than one processor from here on, and it has seen everything */
	smp = mmu_other_cpu = 1;
	mm_flush_all_tlb();
	step = "processors";
	processors();
	step = "address spaces";
	address_spaces();
	address_spaces();
	step = "kernel stacks";
	stacks();
	audit(state);
	step = "devices";
	devices();
	step = "memory in pages";
	memory_in_pages();
	step = "trampoline";
	trampoline();
	audit(state);
	step = "at the end";
	small_memory();
	allocations();
	questions();
	audit(state);
	sum->started++;
	fflush(0);
	_exit(0);
}

void test_early_sequence(boot_info_t *boot_info, uint64_t memory_size);
void gdt_init(void);

static void boot(void)
{
	boot_info_t *b = m.boot_info;
	uint64_t memory = b->mem_info.total_memory;

	state = IDENTITY;
	if (memory < 256 * MB)
		memory = 256 * MB;
	gdt_init();
	test_early_sequence(b, memory);
	die("came back");
}

/* Between the kernel's steps: the script puts a call behind each. */
void test_after(const char *what);
void test_after(const char *what)
{
	step = what;
	audit(state);
	if (test_managed_end())
		CHECK(!test_wrong_count(), "free page %llx has users",
		      test_wrong_count() - 1);
}
/* console_init_fb_optimization(), before anything else */
void test_framebuffer(void);
void test_framebuffer(void)
{
	u64 big = 0x200000 - 1;

	step = "framebuffer";
	audit(state);
	if (!m.fb)
		return;
	configure_pat_write_combining(m.fb, m.fb_size);
	device[n_device++] = (struct device){
		m.fb & ~big, (m.fb + m.fb_size + big) & ~big, 0x08
	};
	if (is_phys_in_direct_map(m.fb))
		*(volatile char *)phys_to_virt(m.fb) = 1;
	audit(state);
}
void fb_pat_program_wc_this_cpu(void)
{
}
void test_pool_ready(void);
void test_pool_ready(void)
{
	step = "mm_init_pt_pool";
	state |= FILLED;
	used_end = to_real(test_window_used_end());
	find_aliases();
	check_kept();
	audit(state);
}
void test_remapped(void);
void test_remapped(void)
{
	step = "mm_remap_kernel_with_nx";
	state |= REMAPPED;
	audit(state);
}

/* ---- does the processor need them (pti.c) ---- */

static struct {
	int affected, amd, pcid, invpcid;
	int own_tables, want_pcid; /* what has to come out */
} pti;

void test_cpuid(uint32_t leaf, uint32_t *a, uint32_t *b, uint32_t *c,
		uint32_t *d);
void test_cpuid(uint32_t leaf, uint32_t *a, uint32_t *b, uint32_t *c,
		uint32_t *d)
{
	const char *vendor = pti.amd ? "AuthenticAMD" : "GenuineIntel";

	*a = *b = *c = *d = 0;
	if (leaf == 0) {
		*a = 7;
		*b = *(const uint32_t *)vendor;
		*d = *(const uint32_t *)(vendor + 4);
		*c = *(const uint32_t *)(vendor + 8);
	} else if (leaf == 1) {
		*a = 0x506E3;
		*c = (uint32_t)pti.pcid << 17;
	} else if (leaf == 7) {
		*b = (uint32_t)pti.invpcid << 10;
		*d = (uint32_t)mmu_has_arch_caps << 29;
	}
}

/* Places in the code to be changed, one of each kind: in the first pages of a
 * made-up image, with the lists of them. */
extern const uint8_t *test_pti_sites_start, *test_pti_sites_end,
	*test_pti_pcid_sites_start, *test_pti_pcid_sites_end,
	*test_pti_nopcid_start, *test_pti_nopcid_end, *test_pti_clac_start,
	*test_pti_clac_end;
const uint8_t *test_pti_sites_start, *test_pti_sites_end,
	*test_pti_pcid_sites_start, *test_pti_pcid_sites_end,
	*test_pti_nopcid_start, *test_pti_nopcid_end, *test_pti_clac_start,
	*test_pti_clac_end;
static const uint8_t nop5[5] = { 0x0F, 0x1F, 0x44, 0, 0 };
static const uint8_t bts5[5] = { 0x48, 0x0F, 0xBA, 0xE8, 0x3F };
static const uint8_t nop3[5] = { 0x0F, 0x1F, 0x00, 0x90, 0x90 };
enum { SITES = 0x100, SITE = 0x1FFE, TARGET = 0x3000 };

static uint8_t *image_byte(u64 off)
{
	return mmu_phys(image_phys[off / PAGE_SIZE]) + off % PAGE_SIZE;
}
static void pti_machine(u64 id, boot_info_t *b)
{
	static const char *const words[4] = { "quiet", "quiet pti=auto",
					      "root=x pti=on", "nopti quiet" };
	int kind = (int)(id / 3 % 4), has_line = 0;
	const uint8_t *base = (uint8_t *)test_text_start;
	u64 text = PAGE_ALIGN((u64)test_text_end) - (u64)test_text_start;

	pti.affected = !(kind & 1) == !(kind & 2);
	if (kind == 3)
		pti.affected = 1;
	if (!pti.affected) {
		pti.amd = (int)(id / 12 & 1);
		mmu_has_arch_caps = !pti.amd;
		mmu_arch_caps = 1;
	} else {
		mmu_has_arch_caps = (int)(id / 12 & 1);
	}
	pti.pcid = id / 24 % 3 != 2;
	pti.invpcid = (int)(id / 6 & 1);
	if (b->kaslr_magic == BOOT_KASLR_MAGIC) {
		const char *s = words[kind];
		int i = 0;

		has_line = 1;
		b->rootid_magic = BOOT_ROOTID_MAGIC;
		do
			b->cmdline[i] = s[i];
		while (s[i++]);
	}
	pti.own_tables = has_line && kind >= 2 ? kind == 2 : pti.affected;
	pti.want_pcid = pti.own_tables && pti.pcid;
	sum->affected += (u64)pti.affected;

	test_entry_text_end = (uint8_t *)base + text;
	test_entry_text_start = test_entry_text_end - 2 * PAGE_SIZE;
	test_pti_sites_start = test_pti_sites_end = base;
	test_pti_pcid_sites_start = test_pti_pcid_sites_end = base;
	test_pti_nopcid_start = test_pti_nopcid_end = base;
	test_pti_clac_start = test_pti_clac_end = base;
	if (parts_known)
		return;
	for (int i = 0; i < 4; i++) {
		int32_t list = SITES + 8 * i, at = SITE + 32 * i;
		int32_t to = i == 3 ? 3 :
			     i == 2 ? 5 : TARGET + i - (list + 4);

		for (int k = 0; k < 5; k++)
			*image_byte((u64)(at + k)) = i == 3 ? nop3[k] :
						     i == 2 ? bts5[k] : nop5[k];
		*(int32_t *)image_byte((u64)list) = at - list;
		*(int32_t *)image_byte((u64)list + 4) = to;
	}
	test_pti_sites_start = base + SITES;
	test_pti_sites_end = test_pti_pcid_sites_start = base + SITES + 8;
	test_pti_pcid_sites_end = test_pti_nopcid_start = base + SITES + 16;
	test_pti_nopcid_end = test_pti_clac_start = base + SITES + 24;
	test_pti_clac_end = base + SITES + 32;
}

/* The place for CLAC, once SMAP is on if there is any. */
static void check_clac(void)
{
	static const uint8_t clac[5] = { 0x0F, 0x01, 0xCA, 0x90, 0x90 };

	for (int k = 0; !parts_known && k < 5; k++)
		CHECK(*image_byte((u64)(SITE + 32 * 3 + k)) ==
			      (mmu.cr4 >> 21 & 1 ? clac : nop3)[k],
		      "the place for CLAC, CR4 %llx", mmu.cr4);
}

/* Once the boot processor is ready. */
static void check_pti(void)
{
	int changed[3] = { pti.own_tables, pti.want_pcid,
			   pti.own_tables && !pti.want_pcid };

	CHECK(pti_on() == pti.own_tables && pti_tagged() == pti.want_pcid,
	      "tables of their own %d, PCID %d", pti_on(), pti_tagged());
	CHECK(!(mmu.cr4 >> 17 & 1) == !pti.want_pcid, "CR4 %llx", mmu.cr4);
	CHECK(pti_meltdown_text()[0] == (!pti.affected	  ? 'N' :
					 pti.own_tables ? 'M' :
							  'V'),
	      "says %s", pti_meltdown_text());
	if (pti.own_tables) {
		u64 l4 = mmu.cr3 & ~0xfffULL;

		CHECK(l4 == mm_kernel_pml4() && !(l4 & PAGE_SIZE) &&
			      l4 < 4 * GB && test_page_in_use(l4) &&
			      test_page_in_use(l4 + PAGE_SIZE),
		      "the kernel's table at %llx", l4);
	}
	sum->own_tables += (u64)pti.own_tables;
	sum->numbered += (u64)pti.want_pcid;
	for (int i = 0; !parts_known && i < 3; i++) {
		int at = SITE + 32 * i;
		int32_t by = TARGET + i - (at + 5);
		const uint8_t *old = i == 2 ? bts5 : nop5;
		uint8_t is[5];

		for (int k = 0; k < 5; k++)
			is[k] = *image_byte((u64)(at + k));
		if (!changed[i] || i == 2)
			for (int k = 0; k < 5; k++)
				CHECK(is[k] == (changed[i] ? nop5 : old)[k],
				      "place %d in the code", i);
		else
			CHECK(is[0] == 0xE9 && *(int32_t *)&is[1] == by,
			      "jump %d in the code", i);
	}
}

/* ---- what each processor has for itself (cpu_area.c) ---- */

/* the registers cpu_area_load() sets */
static struct {
	u64 gs, gdt, idt, tss;
} reg;

void test_gs_base(uint64_t v);
void test_gs_base(uint64_t v)
{
	reg.gs = v;
}
void test_table(int which, const struct idt_descriptor *d);
void test_table(int which, const struct idt_descriptor *d)
{
	CHECK(d->limit == (which == 'g' ? 63 : 4095), "limit of a table");
	*(which == 'g' ? &reg.gdt : &reg.idt) = d->base;
}
void test_ltr(int selector);
void test_ltr(int selector)
{
	u64 *e = (u64 *)(reg.gdt + (u64)selector), base;
	struct walk w;

	CHECK(selector == 5 * 8, "selector %x", selector);
	/* the processor marks the segment as in use */
	CHECK(mmu_walk(mmu.cr3, to_real((u64)e), &w) && w.writable,
	      "the table cannot be written");
	CHECK((e[0] >> 40 & 0xFF) == 0x89, "no task state segment: %llx",
	      e[0]);
	CHECK((e[0] & 0xFFFF) == sizeof(struct tss_entry) - 1, "its limit");
	base = (e[0] >> 16 & 0xFFFFFF) | e[0] >> 56 << 24 | e[1] << 32;
	e[0] |= 0x2ULL << 40;
	reg.tss = base;
}
void gdt_flush(uint64_t pointer);
void gdt_flush(uint64_t pointer)
{
	(void)pointer;
}
/* A page among the image's constants: audit() sees to it that nothing can
 * write to those, by whatever address. */
const void *interrupts_idt(void)
{
	return test_rodata_end - test_rodata_start >= (long)PAGE_SIZE ?
		       test_rodata_start :
		       test_data_start - PAGE_SIZE;
}

static void place(const void *at)
{
	if (!twin)
		return;
	CHECK(n_places < 400, "too many places");
	if (twin == 1)
		sum->place[n_places] = (u64)at;
	CHECK(sum->place[n_places] == (u64)at,
	      "place %d: %p now, %llx before", n_places, at,
	      sum->place[n_places]);
	n_places++;
}

static void on_stack(u64 base, u64 size)
{
	uint64_t lo, hi;

	for (int i = 0; i < 6; i++) {
		u64 at = i == 0 ? base + 1 :
			 i == 1 ? base + size :
				  base + 1 + rnd(size);

		CHECK(cpu_area_stack_bounds(at, &lo, &hi) && lo == base &&
			      hi == base + size,
		      "bounds of the stack at %llx", at);
		*(volatile char *)(at - 1) = 1;
	}
	CHECK(!cpu_area_stack_bounds(base, &lo, &hi) &&
		      !cpu_area_stack_bounds(base - rnd(PAGE_SIZE), &lo, &hi) &&
		      !cpu_area_stack_bounds(base + size + 1 + rnd(PAGE_SIZE - 8),
					     &lo, &hi),
	      "a stack where there is none, around %llx", base);
}

static void processor(uint32_t id)
{
	percpu_t *p = cpu_area_percpu(id);
	u64 entry = p->tss.ist1 - IST_STACK_START - CPU_ENTRY_IST(0), *e;
	u64 first;
	uint64_t ist[CPU_ENTRY_ISTS] = { p->tss.ist1, p->tss.ist2,
					 p->tss.ist3, p->tss.ist4 };
	struct walk w;

	CHECK(p->self == p && p->cpu_id == id && !((u64)p % PAGE_SIZE),
	      "per-CPU data");
	CHECK(cpu_area_create(id) == p, "made twice");
	CHECK(reg.gs == (u64)p, "GS base");
	CHECK(entry - CPU_ENTRY_BASE < CPU_ENTRY_BYTES &&
		      !(entry % CPU_ENTRY_SIZE) && entry == cpu_area_entry(id),
	      "entry area at %llx", entry);
	place(p);
	place((void *)entry);
	place((void *)p->kernel_stack_top);
	extra_add(p, sizeof(*p), ~0ULL, 0);
	extra_add((void *)(p->kernel_stack_top - KERNEL_STACK_SIZE),
		  KERNEL_STACK_SIZE, ~0ULL, 0);
	CHECK(mmu_walk(mmu.cr3, to_real((u64)interrupts_idt()), &w), "no IDT");
	extra_add((void *)(entry + CPU_ENTRY_IDT), PAGE_SIZE,
		  w.phys + (to_real((u64)interrupts_idt()) - w.base), 0);
	extra[n_extra - 1].ro = 1;
	extra_add((void *)(entry + CPU_ENTRY_GDT), PAGE_SIZE, ~0ULL, 0);
	extra[n_extra - 1].ro = 1;
	extra_add((void *)(entry + CPU_ENTRY_TSS), PAGE_SIZE,
		  mm_get_physical_address((u64)&p->tss) & ~(PAGE_SIZE - 1ULL),
		  0);
	extra[n_extra - 1].ro = 1;
	extra_add((void *)(entry + CPU_ENTRY_STACK), PAGE_SIZE, ~0ULL, 0);
	*(volatile u64 *)(entry + CPU_ENTRY_STACK) = 1;
	for (int i = 0; i < CPU_ENTRY_ISTS; i++) {
		u64 stack = entry + CPU_ENTRY_IST(i);

		extra_add((void *)stack, IST_STACK_SIZE, ~0ULL, 0);
		CHECK(ist[i] == stack + IST_STACK_SIZE - 16, "IST %d", i + 1);
		CHECK(*(u64 *)ist[i] == id + 1, "IST %d: whose stack", i + 1);
		on_stack(stack, IST_STACK_SIZE);
		*(u64 *)ist[i] = id + 1;
	}
	on_stack(entry + CPU_ENTRY_STACK, PAGE_SIZE);
	first = pti_on() ? entry + CPU_ENTRY_STACK + PAGE_SIZE :
			   p->kernel_stack_top;
	n_processors = (int)id + 1;
	/* everything there and nothing else */
	audit(state);
	CHECK(p->tss.rsp0 == first &&
		      p->syscall_kernel_rsp == p->kernel_stack_top,
	      "first stack");
	CHECK(p->tss.iopb_offset == sizeof(p->tss), "ports open to programs");
	on_stack(p->kernel_stack_top - KERNEL_STACK_SIZE, KERNEL_STACK_SIZE);

	CHECK(reg.gdt == entry + CPU_ENTRY_GDT && reg.idt == entry + CPU_ENTRY_IDT,
	      "tables at %llx, %llx", reg.gdt, reg.idt);
	for (int i = 0; i < 4096; i++)
		CHECK(((uint8_t *)reg.idt)[i] ==
			      ((const uint8_t *)interrupts_idt())[i],
		      "IDT");
	/* never written to again: every segment is marked as used */
	e = (u64 *)reg.gdt;
	for (int i = 1; i < 6; i++)
		CHECK((e[i] >> 40 & 0x91) == (i < 5 ? 0x91 : 0x81),
		      "segment %d: %llx", i, e[i]);
	CHECK((e[1] >> 32 & 0x00F0FF00) == 0x00A09B00 && /* 64-bit code */
		      (e[4] >> 32 & 0x00F0FF00) == 0x00A0FB00 &&
		      (e[2] >> 32 & 0xFF00) == 0x9300 &&
		      (e[3] >> 32 & 0xFF00) == 0xF300 && !e[0] && !e[7],
	      "segments");
	CHECK(mmu_walk(mmu.cr3, to_real(reg.tss), &w) &&
		      reg.tss % PAGE_SIZE + sizeof(p->tss) <= PAGE_SIZE,
	      "no task state segment");
	p->tss.rsp0 = 0x1234567890ULL + id; /* seen by the processor */
	CHECK(((struct tss_entry *)reg.tss)->rsp0 == p->tss.rsp0,
	      "another task state segment");
	p->tss.rsp0 = first;
}

void test_processor(void);
void test_processor(void)
{
	step = "the boot processor's area";
	if (pti_on())
		state |= ISOLATED;
	processor(0);
	check_pti();
}
static void processors(void)
{
	int n = 2 + (int)rnd(rnd(4) ? 6 : MAX_CPUS - 1);

	for (int i = 1; i < n; i++) {
		CHECK(!cpu_area_percpu((uint32_t)i) &&
			      !cpu_area_entry((uint32_t)i),
		      "too early");
		CHECK(cpu_area_create((uint32_t)i), "no area");
		CHECK(pti_map_cpu((uint32_t)i), "no page tables");
		cpu_area_load((uint32_t)i);
		processor((uint32_t)i);
		for (int k = 0; k < i; k++)
			CHECK(cpu_area_entry((uint32_t)k) !=
				      cpu_area_entry((uint32_t)i),
			      "two in one place");
	}
	CHECK(!cpu_area_percpu(MAX_CPUS) && !cpu_area_entry(MAX_CPUS),
	      "one too many");
	for (int i = 0; twin && i < 20; i++) {
		void *v = vmalloc(PAGE_SIZE * (1 + rnd(20)));
		void *s = mm_alloc_guarded_kstack(KERNEL_STACK_SIZE);
		void *d = ioremap(1ULL << 45, PAGE_SIZE << rnd(11),
				  PAGE_PRESENT | PAGE_NO_EXECUTE);

		place(v);
		place(s);
		place(d);
		extra_add(s, KERNEL_STACK_SIZE, ~0ULL, 0);
		iounmap(d);
		vfree(v);
		if (rnd(2))
			vmalloc_flush();
	}
	if (twin)
		vmalloc_flush();
}

/* Memory that ends anywhere, and memory without a free piece of 2 MB. */
static int scattered;
bool test_scattered(void);
bool test_scattered(void)
{
	return scattered && !rnd((uint64_t)scattered);
}
/* Not even 1 MB in one piece for the pool of page tables. */
static int no_pool;
bool test_no_pool(void);
bool test_no_pool(void)
{
	return no_pool;
}
static void odd_memory(void)
{
	boot_info_t *b = m.boot_info;
	memory_map_entry_t *last = NULL;

	for (uint32_t i = 0; i < b->mem_info.entry_count; i++) {
		memory_map_entry_t *e = &b->mem_info.entries[i];

		if (!last || e->physical_start > last->physical_start)
			last = e;
	}
	if (rnd(2) && last->type == 7 && last->number_of_pages > 100000)
		/* (the counts of 4 GB fill a large page) */
		last->number_of_pages -= rnd(last->number_of_pages > 0x120000 ?
						     0x100000 : 100000);
	if (!rnd(3) && last->type == 7) {
		/* or a little more than so many large pages hold */
		u64 end = last->physical_start +
			  last->number_of_pages * PAGE_SIZE;

		end = (end - GB / 2) / (4 * GB) * (4 * GB) + rnd(GB / 2);
		if (end > last->physical_start + 16 * MB)
			last->number_of_pages =
				(end - last->physical_start) / PAGE_SIZE;
	}
	scattered = rnd(3) ? 0 : 1 + (int)rnd(20);
}

/* The firmware does not clear memory: what the first pages the kernel may take
 * begin with, from 16 MB and from 4 GB on. */
static void dirty_memory(void)
{
	static const u64 from[2] = { 16 * MB, 4 * GB };

	for (int k = 0; k < 2; k++) {
		u64 left = 24 * MB;

		for (unsigned i = 0; i < m.n_pieces; i++) {
			u64 at = m.pieces[i].start, end = m.pieces[i].end;

			if (at < from[k])
				at = from[k];
			for (; m.pieces[i].type == 7 && at < end && left;
			     at += PAGE_SIZE, left -= PAGE_SIZE)
				*(u64 *)mmu_phys(at) = 0xA5A5A5A5A5A5A5A5ULL;
		}
	}
}

static void early_look(void)
{
	/* what the loader made, before the kernel's code sees it */
	boot_info_t *b = m.boot_info;
	struct walk w;

	for (u64 i = 0; i < KERNEL_IMAGE_WINDOW / PAGE_SIZE; i++) {
		if (!mmu_walk(m.cr3, m.image_virt + i * PAGE_SIZE, &w)) {
			sum->alone++;
			_exit(0); /* no memory for the image: never started */
		}
		image_phys[i] = w.phys + m.image_virt + i * PAGE_SIZE - w.base;
		if (!i)
			sum->large_image += w.size > PAGE_SIZE;
	}
	loader_tables(m.cr3 & ~0xfffULL, 4);
	sum->two_slots += m.physmap_base >> 39 !=
			  (m.physmap_base + b->direct_map_bytes - 1) >> 39;
	sum->no_nx += !(m.flags & BOOT_KASLR_PHYSMAP_NX);
	sum->own_pool += !(m.flags & BOOT_KASLR_PT_POOL);
	sum->huge += b->direct_map_bytes >= 256 * GB;
	sum->low_stack += !!m.stack;
}

/* Where the parts of the image are: text end, constants, their end, data, its
 * end, bss, its end, end; from the image's base. */
static u64 part[8];

static void read_parts(const char *path)
{
	static const char *const name[8] = {
		"kernel_text_end",  "kernel_rodata_start",
		"kernel_rodata_end", "kernel_data_start",
		"kernel_data_end",  "kernel_bss_start",
		"kernel_bss_end",   "kernel_end"
	};
	char line[200], sym[200], type;
	void *f = fopen(path, "r");
	unsigned long long v;

	if (!f)
		die("cannot open %s", path);
	while (fgets(line, sizeof(line), f))
		if (sscanf(line, "%llx %c %199s", &v, &type, sym) == 3)
			for (int i = 0; i < 8; i++) {
				const char *a = name[i], *b = sym;

				while (*a && *a == *b)
					a++, b++;
				if (!*a && !*b) {
					part[i] = v - 0xFFFFFFFF80000000ULL;
					parts_known++;
				}
			}
	fclose(f);
	if (parts_known != 8)
		die("%s: only %d of the image's symbols", path, parts_known);
}

static void image_parts(void)
{
	u64 at = to_alias(m.image_virt), n = m.kernel_bytes;

	if (!parts_known) { /* made up: each part on a 2 MB boundary */
		u64 ro = 0x200000 * (1 + rnd((n - 0x400000) / 0x200000));
		u64 data = ro + 0x200000 *
				      (1 + rnd((n - ro) / 0x200000));

		if (data >= n)
			data = ro + 0x200000 < n ? ro + 0x200000 : ro;
		part[0] = ro - rnd(0x200000 - 0x6000);
		part[1] = ro;
		part[2] = data - rnd(data - ro + 1);
		part[3] = data;
		part[4] = data + rnd((n - data) / 2);
		part[5] = PAGE_ALIGN(part[4]);
		if (part[5] > n)
			part[5] = n;
		part[6] = part[7] = n;
	}
	test_text_start = (char *)at;
	test_text_end = (char *)at + part[0];
	test_rodata_start = (char *)at + part[1];
	test_rodata_end = (char *)at + part[2];
	test_data_start = (char *)at + part[3];
	test_data_end = (char *)at + part[4];
	test_bss_start = (char *)at + part[5];
	test_bss_end = (char *)at + part[6];
	test_end = (char *)at + part[7];
	CHECK(part[7] == n, "the image has %llx bytes, not %llx", part[7], n);
}

void switch_stack_and_call(uint64_t new_rsp, void (*func)(void));
__asm__(".globl switch_stack_and_call\n"
	"switch_stack_and_call:\n"
	"	mov %rdi, %rsp\n"
	"	xor %ebp, %ebp\n"
	"	and $-16, %rsp\n"
	"	call *%rsi\n"
	"	ud2\n");

static void one(u64 id, unsigned can)
{
	unsigned f;

	seed = id * 7919 + 1;
	f = rnd(3) ? can : ((unsigned)rnd(256) & can);
	if (twin)
		f = 0;
	if (id % 16 == 7) /* the kernel has to find the pool's place itself */
		f &= ~64u;
	if (id % 16 == 11) {
		f &= ~64u;
		no_pool = 1;
	}
	sum->machines++;
	if (!loader_start(id, f, &m)) {
		sum->alone++;
		_exit(0);
	}
	if (twin) {
		boot_info_t *b = m.boot_info;

		b->kaslr_flags |= BOOT_KASLR_OFF;
		b->seed[5] ^= (uint8_t)twin;
	}
	mmu_start(&m);
	mmu_may_stay = may_stay;
	random_there = (int)rnd(2);
	early_look();
	cpu.self = &cpu;
	mmu_set_gs(&cpu);
	test_PHYS_MAP = to_alias(m.physmap_base);
	test_VMALLOC = to_alias(m.vmalloc_base);
	test_PAGEREF = to_alias(m.pageref_base);
	image_parts();
	pti_machine(id, m.boot_info);
	odd_memory();
	if (id % 4 == 1)
		dirty_memory();
	if (((boot_info_t *)m.boot_info)->kaslr_magic != BOOT_KASLR_MAGIC)
		sum->old++;
	if (m.stack) /* on the firmware's stack, as at the real start */
		switch_stack_and_call(m.stack - 0x80, boot);
	boot();
}

int main(int argc, char **argv)
{
	/* kernel.elf SYMBOLS or - -; first machine, count, flags in hex */
	u64 first, count;
	unsigned can = 0;
	int bad = 0;

	if (argc < 6 || sscanf(argv[5], "%x", &can) != 1)
		return 2;
	first = (u64)atoi(argv[3]);
	count = (u64)atoi(argv[4]);
	talk = argc > 6;
	sum = mmap(NULL, 4096, 3, 0x21, -1, 0);
	if (argv[1][0] != '-') {
		loader_kernel(argv[1]);
		read_parts(argv[2]);
	}
	for (u64 id = first; id < first + count && bad < 5; id++) {
		int st, pid;

		twin = id % 8 == 4 && id < 5000 ? twin + 1 : 0;
		fflush(0);
		pid = fork();

		if (!pid)
			one(id, can);
		if (waitpid(pid, &st, 0) != pid || st) {
			printf("machine %llu failed (status %#x)\n", id, st);
			bad++;
		}
		if (twin == 1)
			id--; /* once more */
		else
			sum->twins += twin == 2;
	}
	printf("  %llu machines: %llu ran, %llu had no memory for the image; "
	       "%llu with an old loader, large pages %llu, two slots %llu, "
	       "direct map executable %llu, pool found by the kernel %llu, "
	       "256 GB and more %llu, low stack %llu; page references in %llu "
	       "large and %llu small pages, devices in %llu large ones; "
	       "%llu processors with Meltdown, tables for programs %llu, with "
	       "PCID %llu; %llu checks\n",
	       sum->machines, sum->started, sum->alone, sum->old,
	       sum->large_image, sum->two_slots, sum->no_nx, sum->own_pool,
	       sum->huge, sum->low_stack, sum->refs_large, sum->refs_small,
	       sum->large_devices, sum->affected, sum->own_tables,
	       sum->numbered, sum->checks);
	return bad || !sum->started;
}

/*
 * Which module holds an address (kernel/ke/modmap.c), with damaged ELF
 * headers, notes that are not in memory, a region table that changes or is
 * broken, and a lock that is held.  See test-modmap.sh.
 *
 * What the kernel reads is memory whose page tables are right but whose
 * neighbours are not there: reading anything a page table does not allow is a
 * real fault.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include <kernel/ke/modmap.h>
#include <kernel/ke/percpu.h>
#include <kernel/ke/sched.h>
#include <kernel/fs/vfs.h>
#include <kernel/ke/syscall.h>
#include <kernel/ke/vdso.h>
#include <kernel/mm/layout.h>
#include <kernel/mm/memory.h>
#include <kernel/mm/regions.h>
#include <kernel/mm/reserve.h>
#define WORLD_KERNEL
#include "world.h"

int printf(const char *, ...);
int snprintf(char *, size_t, const char *, ...);
int vsnprintf(char *, size_t, const char *, va_list);
int vfprintf(void *, const char *, va_list);
int fprintf(void *, const char *, ...);
extern void *stderr;
void _exit(int) __attribute__((noreturn));
void *mmap(void *, size_t, int, int, int, long);
int memfd_create(const char *, unsigned);
int ftruncate(int, long);
long syscall(long, ...);
void *malloc(size_t);
void free(void *);
void *memcpy(void *, const void *, size_t);
void *memset(void *, int, size_t);
int strcmp(const char *, const char *);
int memcmp(const void *, const void *, size_t);
size_t strlen(const char *);
char *strcpy(char *, const char *);
void *fopen(const char *, const char *);
size_t fread(void *, size_t, size_t, void *);
int fseek(void *, long, int);
long ftell(void *);
int fclose(void *);
unsigned alarm(unsigned);
void exit(int) __attribute__((noreturn));
int pthread_create(unsigned long *, const void *, void *(*)(void *), void *);
int pthread_join(unsigned long, void **);

static unsigned long checks, bad;
#define OK(c, ...)                                         \
	do {                                               \
		checks++;                                  \
		if (!(c)) {                                \
			bad++;                             \
			printf("FAIL line %d: ", __LINE__); \
			printf(__VA_ARGS__);               \
			printf("\n");                      \
		}                                          \
	} while (0)
#define X(v) ((unsigned long long)(v))

void die(const char *fmt, ...)
{
	va_list ap;

	__builtin_va_start(ap, fmt);
	fprintf(stderr, "BROKEN: ");
	vfprintf(stderr, fmt, ap);
	fprintf(stderr, "\n");
	_exit(3);
}

static uint64_t seed = 1;
static uint64_t rnd(void)
{
	uint64_t z = (seed += 0x9E3779B97F4A7C15ULL);

	z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
	z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
	return z ^ (z >> 31);
}

/* ---- the rest of the kernel ---- */
uint64_t slide;
uint64_t test_cr3, test_flags = 0x202;
uint64_t g_direct_map_bytes, g_direct_map_limit;
int g_percpu_ready, g_smp_initialized, g_cpus_online;
volatile uint32_t g_smp_up_mode;
static percpu_t *percpu_ptrs[MAX_CPUS];
static uint64_t cpu_areas[MAX_CPUS][3];
static task_t *task_list;
static char klog[4096];
static int vdso_obj;
extern const uint8_t vdso_image_start[], vdso_image_end[];

uint64_t sym(const char *name)
{
	static const struct {
		const char *name;
		void *at;
	} all[] = {
		{ "g_percpu_ptrs", percpu_ptrs },
		{ "cpu_areas", cpu_areas },
		{ "g_task_list_head", &task_list },
		{ "g_cpus_online", &g_cpus_online },
		{ "g_percpu_ready", &g_percpu_ready },
		{ "g_smp_initialized", &g_smp_initialized },
		{ "g_smp_up_mode", (void *)&g_smp_up_mode },
		{ "g_direct_map_bytes", &g_direct_map_bytes },
		{ "g_direct_map_limit", &g_direct_map_limit },
		{ "g_klog_buffer", klog },
		{ "mm_regions_reset", mm_regions_reset },
		{ "mm_region_insert", mm_region_insert },
		{ "vdso_image_start", (void *)vdso_image_start },
		{ "vdso_image_end", (void *)vdso_image_end },
		{ "g_vdso_obj", &vdso_obj },
	};

	for (size_t i = 0; i < sizeof(all) / sizeof(all[0]); i++)
		if (!strcmp(all[i].name, name))
			return (uint64_t)all[i].at;
	die("no %s", name);
}
const char *vdso_region_name(const void *obj, uint64_t offset)
{
	return obj != &vdso_obj ? NULL : offset ? "[vdso]" : "[vvar]";
}
task_t *sched_current(void)
{
	return task_of[0];
}
void mm_memset(void *to, int v, size_t n)
{
	memset(to, v, n);
}
int ksnprintf(char *buf, size_t size, const char *fmt, ...)
{
	va_list ap;
	int n;

	__builtin_va_start(ap, fmt);
	n = vsnprintf(buf, size, fmt, ap);
	__builtin_va_end(ap);
	return n;
}

/* What is checked here has nothing to say; world.c has a list to read. */
int kprintf(const char *fmt, ...)
{
	va_list ap;

	__builtin_va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	__builtin_va_end(ap);
	die("(printed by the kernel)");
}

void sched_wake_channel(void *channel)
{
	(void)channel;
}
/* Whoever waits, or says that it did, is wrong. */
void waited(void);
void waited(void)
{
	die("a question about an address waited");
}
__asm__(".globl spin_report_stall, sched_wc_link, sched_schedule\n"
	".globl bug_report_atomic_sleep, mm_close_deferred\n"
	"spin_report_stall: sched_wc_link: sched_schedule:\n"
	"bug_report_atomic_sleep: mm_close_deferred: jmp waited\n");

/* ---- files made up for the test ---- */
struct spec {
	uint64_t vaddr; /* of the first segment */
	const uint8_t *id;
	uint32_t id_len; /* 0: no note */
	uint32_t note_at; /* in the file */
	int extra_note; /* another one before it */
};
static uint8_t made[0x9000];
static const uint8_t some_id[64] = { 0xab, 0xcd, 0xef, 0x01, 2, 3, 4, 5, 6, 7,
				     8,	   9,	 10,   11,   12, 13, 14, 15,
				     16,   17,	 18,   19 };
#define PUT(at, type, v) (*(type *)(made + (at)) = (type)(v))
#define PH(n, field) (64 + 56 * (n) + (field))

/* A read-only segment with the headers, one with code, a writable one. */
static void make(const struct spec *s)
{
	uint32_t at = s->note_at;

	memset(made, 0x90, sizeof(made));
	memset(made, 0, 4096);
	memcpy(made, "\177ELF\2\1\1", 7);
	PUT(16, uint16_t, 3);
	PUT(18, uint16_t, 62);
	PUT(32, uint64_t, 64);
	PUT(54, uint16_t, 56);
	PUT(56, uint16_t, s->id_len ? 4 : 3);
	for (int i = 0; i < 3; i++) {
		static const uint32_t flags[3] = { 4, 5, 6 };
		uint64_t off = (uint64_t)i * 0x3000;

		PUT(PH(i, 0), uint32_t, 1);
		PUT(PH(i, 4), uint32_t, flags[i]);
		PUT(PH(i, 8), uint64_t, off);
		PUT(PH(i, 16), uint64_t, s->vaddr + off + (i == 2) * 0x1000);
		PUT(PH(i, 32), uint64_t, 0x3000);
		PUT(PH(i, 40), uint64_t, i == 2 ? 0x5123 : 0x3000);
	}
	if (!s->id_len)
		return;
	PUT(PH(3, 0), uint32_t, 4);
	PUT(PH(3, 4), uint32_t, 4);
	PUT(PH(3, 8), uint64_t, at);
	PUT(PH(3, 16), uint64_t, s->vaddr + at);
	PUT(PH(3, 32), uint64_t, 16 + s->id_len + s->extra_note * 24);
	if (s->extra_note) { /* another kind, with an odd length */
		PUT(at, uint32_t, 4);
		PUT(at + 4, uint32_t, 5);
		PUT(at + 8, uint32_t, 5);
		memcpy(made + at + 12, "GNU", 4);
		at += 24;
	}
	PUT(at, uint32_t, 4);
	PUT(at + 4, uint32_t, s->id_len);
	PUT(at + 8, uint32_t, 3);
	memcpy(made + at + 12, "GNU", 4);
	memcpy(made + at + 16, some_id, s->id_len);
}
unsigned char *slurp(const char *path, uint64_t *size)
{
	(void)path;
	*size = sizeof(made);
	return memcpy(malloc(sizeof(made)), made, sizeof(made));
}

#define BIAS 0x7f1234560000ULL
static task_t *t;
static void process(void)
{
	process_init(0, "test", NULL);
	while (n_modules) {
		free(modules[--n_modules].calls);
		memset(&modules[n_modules], 0, sizeof(modules[0]));
	}
	test_cr3 = process_root(0);
	t = task_of[0];
}
static struct modmap m;

static void expect(uint64_t addr, uint64_t bias, uint64_t end, uint32_t id_len,
		   int line)
{
	int r = modmap_find(t, addr, &m);

	OK(r == 1 && m.kind == MODMAP_FILE && m.bias_known && m.bias == bias &&
		   m.end == end && m.id_len == id_len &&
		   !memcmp(m.id, some_id, id_len) &&
		   !strcmp(m.path, "/lib/libtest.so.1") &&
		   !strcmp(modmap_name(&m), "libtest.so.1") && m.code,
	   "of line %d: %d kind %d known %d bias %llx end %llx id %d %s", line,
	   r, m.kind, m.bias_known, X(m.bias), X(m.end), m.id_len, m.path);
}
#define EXPECT(addr, bias, end, id) expect(addr, bias, end, id, __LINE__)

static struct spec plain = { .id_len = 20, .note_at = 0x400 };
static void load(const struct spec *s, uint64_t bias)
{
	make(s);
	process_load(0, "/lib/libtest.so.1", "", bias, 100);
}
/* All of a file: [0,3000) r, [3000,6000) x, [7000,a000) w, [a000,d000) more */
#define ALL 0xd000

static void files(void)
{
	static const uint32_t places[] = { 0, 0x2fff, 0x3000, 0x5fff, 0x7000,
					   0x9fff };
	struct spec s = plain;
	char text[64];
	uint8_t b8;

	process();
	load(&s, BIAS);
	for (int i = 0; i < 6; i++) {
		EXPECT(BIAS + places[i], BIAS, BIAS + ALL, 20);
		OK(m.start == BIAS && m.map_start <= BIAS + places[i] &&
			   m.map_end > BIAS + places[i],
		   "range %llx-%llx", X(m.map_start), X(m.map_end));
	}
	OK(modmap_text(text, sizeof(text), &m, BIAS + 0x9fff) == 19 &&
		   !strcmp(text, "libtest.so.1+0x9fff"),
	   "%s", text);
	OK(!strcmp(modmap_id_text(text, &m, 12), "abcdef010203") &&
		   strlen(modmap_id_text(text, &m, 0)) == 40,
	   "%s", text);
	/* between two segments, behind the file: memory of nobody's */
	OK(!modmap_find(t, BIAS + 0x6000, &m) && m.kind == MODMAP_NONE, "gap");
	OK(!modmap_find(t, BIAS + 0xb000, &m) && m.kind == MODMAP_ANON &&
		   !strcmp(m.path, "[anonymous]") && m.map_prot == 3,
	   "bss: %d %s", m.kind, m.path);
	OK(!modmap_find(t, BIAS - 1, &m) && m.kind == MODMAP_NONE, "below");
	OK(!modmap_find(t, TASK_SIZE, &m) && !modmap_find(t, ~0ULL, &m) &&
		   !modmap_find(NULL, BIAS, &m) && !modmap_find(t, 0, &m),
	   "no address");

	/* linked for an address of its own */
	s.vaddr = 0x40000000;
	process();
	load(&s, 0);
	EXPECT(0x40003010, 0, 0x40000000 + ALL, 20);
	/* the ID behind another note, and of other lengths */
	s = plain;
	s.extra_note = 1;
	process();
	load(&s, BIAS);
	EXPECT(BIAS + 0x3000, BIAS, BIAS + ALL, 20);
	s = plain;
	for (uint32_t n = 0; n <= 33; n += n < 8 ? 8 : n == 32 ? 1 : 12) {
		s.id_len = n;
		process();
		load(&s, BIAS);
		EXPECT(BIAS + 0x3000, BIAS, BIAS + ALL, n == 33 ? 0 : n);
	}

	/* the note over the end of a page, of which one is not in memory */
	s = plain;
	s.note_at = 0x1ff0;
	process();
	load(&s, BIAS);
	EXPECT(BIAS + 0x3000, BIAS, BIAS + ALL, 20);
	for (uint64_t page = 0x1000; page <= 0x2000; page += 0x1000) {
		uint64_t *e = page_entry(process_root(0), BIAS + page);
		uint64_t old = *e;

		*e = 0;
		EXPECT(BIAS + 0x3000, BIAS, BIAS + ALL, 0);
		/* swapped out, or taken away by mprotect */
		*e = (old & ~P_PRESENT) | 0x5A5A0000;
		EXPECT(BIAS + 0x3000, BIAS, BIAS + ALL, 0);
		*e = old | PAGE_PROT_NONE;
		EXPECT(BIAS + 0x3000, BIAS, BIAS + ALL, 0);
		/* a page behind the end of memory */
		*e = (0xFFFFFFFFFULL << 12) | 1;
		EXPECT(BIAS + 0x3000, BIAS, BIAS + ALL, 0);
		*e = old;
	}
	/* the header itself is not there: the place in the file still is */
	*page_entry(process_root(0), BIAS) = 0;
	OK(modmap_find(t, BIAS + 0x3004, &m) && m.bias == BIAS && !m.id_len,
	   "no header");
	/* and with the first mapping gone as well */
	mm_region_remove(t, mm_region_first(t));
	OK(modmap_find(t, BIAS + 0x3004, &m) && !m.bias_known && !m.id_len,
	   "no beginning");
	modmap_text(text, sizeof(text), &m, BIAS + 0x3004);
	OK(!strcmp(text, "libtest.so.1@0x3004"), "%s", text);
	OK(!strcmp(modmap_id_text(text, &m, 12), "unknown"), "id");

	/* the same file twice, one directly behind the other */
	process();
	load(&plain, BIAS);
	{
		void *file = mm_region_first(t)->file;

		load(&plain, BIAS + ALL);
		for (mmap_region_t *r = mm_region_first(t); r;
		     r = mm_region_next(t, r))
			if (r->file)
				r->file = file;
	}
	EXPECT(BIAS + 0x3000, BIAS, BIAS + ALL, 20);
	EXPECT(BIAS + ALL + 0x3000, BIAS + ALL, BIAS + 2 * ALL, 20);

	/* the list: every file with code once, and the vDSO */
	process();
	load(&plain, BIAS);
	load(&plain, BIAS + 0x20000);
	process_memory(0, BIAS + 0x40000, 0x3000, 1);
	process_memory(0, BIAS + 0x50000, 0x3000, 2);
	process_vdso(0, BIAS + 0x60000);
	{
		uint32_t searches = 1000;
		uint64_t at = 0;
		int n = 0;

		while (modmap_next(t, at, &m, &searches) && n < 9) {
			OK(m.start >= at && m.end > at, "order");
			at = m.end;
			n++;
		}
		OK(n == 3 && searches && searches < 1000, "%d modules, %d", n,
		   searches);
	}
	OK(!modmap_find(t, BIAS + 0x41000, &m) && !strcmp(m.path, "[stack]"),
	   "%s", m.path);
	OK(!modmap_find(t, BIAS + 0x51000, &m) && !strcmp(m.path, "[heap]"),
	   "%s", m.path);
	OK(!modmap_find(t, BIAS + 0x60000, &m) && !strcmp(m.path, "[vvar]"),
	   "%s", m.path);
	OK(modmap_find(t, BIAS + 0x61010, &m) && m.kind == MODMAP_VDSO &&
		   m.bias == BIAS + 0x61000 && m.id_len == 20 &&
		   m.end == BIAS + 0x63000,
	   "vdso: %llx %d", X(m.bias), m.id_len);

	/* a path that is long, or is no text, or is not there */
	{
		vfs_file_t *f = (vfs_file_t *)mm_region_first(t)->file;
		char *old = f->at_path, *page = (char *)PHYSMAP + phys_pages(2);

		memset(page, 'a', 8191);
		page[4000] = '/';
		strcpy(page + 4070, "/the-end.so");
		f->at_path = page;
		OK(modmap_find(t, BIAS, &m) && !strcmp(m.path + strlen(m.path) -
							      11,
						      "/the-end.so") &&
			   m.path[0] == '.' &&
			   strlen(m.path) < sizeof(m.path),
		   "%s", m.path);
		memset(page + 4070, 'b', 4000);
		OK(modmap_find(t, BIAS, &m) && !strcmp(m.path, "[file]"),
		   "endless: %s", m.path);
		strcpy(page, "/a\033[2J\377\n");
		OK(modmap_find(t, BIAS, &m) && !strcmp(m.path, "/a?[2J??"),
		   "%s", m.path);
		f->at_path = (char *)0xdead000000000000ULL;
		OK(modmap_find(t, BIAS, &m) && !strcmp(m.path, "[file]"),
		   "%s", m.path);
		f->at_path = NULL;
		OK(modmap_find(t, BIAS, &m) && !strcmp(m.path, "[file]"),
		   "%s", m.path);
		f->at_path = old;
	}

	/* call instructions */
	{
		static const struct {
			uint8_t code[8];
			uint8_t len, call;
		} code[] = {
			{ { 0xe8, 1, 2, 3, 4 }, 5, 1 },
			{ { 0xff, 0xd0 }, 2, 1 }, /* *%rax */
			{ { 0x41, 0xff, 0xd3 }, 3, 1 }, /* *%r11 */
			{ { 0xff, 0x10 }, 2, 1 }, /* *(%rax) */
			{ { 0xff, 0x14, 0x24 }, 3, 1 }, /* *(%rsp) */
			{ { 0xff, 0x50, 8 }, 3, 1 },
			{ { 0xff, 0x54, 0x24, 8 }, 4, 1 },
			{ { 0xff, 0x90, 1, 2, 3, 4 }, 6, 1 },
			{ { 0xff, 0x15, 1, 2, 3, 4 }, 6, 1 }, /* (%rip) */
			{ { 0xff, 0x94, 0x24, 1, 2, 3, 4 }, 7, 1 },
			{ { 0xff, 0x14, 0xc5, 1, 2, 3, 4 }, 7, 1 },
			{ { 0xff, 0xe0 }, 2, 0 }, /* jmp *%rax */
			{ { 0xff, 0x25, 1, 2, 3, 4 }, 6, 0 },
			{ { 0xff, 0x30 }, 2, 0 }, /* push */
			{ { 0xff, 0x58, 8 }, 3, 0 }, /* to another segment */
			{ { 0xff, 0x50 }, 2, 0 }, /* cut short */
			{ { 0xe9, 1, 2, 3, 4 }, 5, 0 },
			{ { 0x90 }, 1, 0 },
		};
		uint8_t before[8];

		for (size_t i = 0; i < sizeof(code) / sizeof(code[0]); i++) {
			memset(before, 0x90, 8);
			memcpy(before + 8 - code[i].len, code[i].code,
			       code[i].len);
			process_write(0, BIAS + 0x3ffd, before, 8);
			OK(modmap_after_call(t, BIAS + 0x4005) == code[i].call,
			   "call %zu", i);
		}
		OK(!modmap_after_call(t, 3) && !modmap_after_call(t, BIAS),
		   "nothing before");
	}

	/* reading */
	{
		uint64_t root = process_root(0), big = 0x7e0000000000ULL;
		uint64_t two[2] = { 0, 0 }, *e;

		OK(crash_read(root, BIAS + 0xffc, two, 16), "over a page");
		OK(!crash_read(root, BIAS + 0x5ff8, two, 16), "half of it");
		OK(!crash_read(root, 0x0000800000000000ULL, two, 1) &&
			   !crash_read(root, 0xffff7fffffffffffULL, two, 1) &&
			   !crash_read(root, ~7ULL, two, 16),
		   "no address");
		/* like one that is there, but for the upper bits; and from
		 * the last page there is to the first */
		OK(!crash_read(root, BIAS | 1ULL << 48, two, 8) &&
			   !crash_read(root, BIAS | 1ULL << 63, two, 8),
		   "the upper bits");
		map_page(root, ~0xFFFULL, POOL_PHYS | P_PRESENT);
		map_page(root, 0, POOL_PHYS | P_PRESENT);
		OK(crash_read(root, ~15ULL, two, 8) &&
			   !crash_read(root, ~7ULL, two, 16),
		   "over the end");
		*page_entry(root, 0) = 0;
		/* a 2 MB page whose end is not in memory */
		map_page(root, big, 0);
		e = (uint64_t *)(PHYSMAP + (root & ~0xFFFULL)) +
		    (big >> 39 & 511);
		e = (uint64_t *)(PHYSMAP + (*e & PTE_ADDR_MASK)) +
		    (big >> 30 & 511);
		e = (uint64_t *)(PHYSMAP + (*e & PTE_ADDR_MASK)) +
		    (big >> 21 & 511);
		*e = POOL_PHYS | P_PRESENT | PAGE_SIZE_FLAG;
		OK(crash_read(root, big + 0x1ffff8, two, 8) &&
			   two[0] == *(uint64_t *)(PHYSMAP + POOL_PHYS +
						   0x1ffff8),
		   "large page");
		OK(!crash_read(root, big + 0x1ffff8, two, 16), "behind it");
		*e = (PHYS_BYTES - 0x200000 + 0x40000000) | P_PRESENT |
		     PAGE_SIZE_FLAG;
		OK(!crash_read(root, big, two, 8), "no memory there");
		*e = POOL_PHYS | P_PRESENT | PAGE_SIZE_FLAG |
		     PAGE_CACHE_DISABLE;
		OK(!crash_read(root, big, two, 8), "a device");
		*e = 0xFFFFFFFFFF000ULL | P_PRESENT; /* a table nowhere */
		OK(!crash_read(root, big, two, 8), "a table nowhere");
		b8 = 0;
		OK(crash_read(0, (uint64_t)PHYSMAP + PHYS_BYTES - 1, &b8, 1) &&
			   !crash_read(0, (uint64_t)PHYSMAP + PHYS_BYTES - 1,
				       two, 2),
		   "the end of memory");
	}
}

/* Any damage to the header and the notes, and to the program headers. */
static void damaged_files(void)
{
	static const struct {
		uint16_t at;
		uint8_t bytes;
		uint64_t v;
	} one[] = {
		{ 0, 1, 0 },	 { 4, 1, 1 },	  { 5, 1, 2 },
		{ 54, 2, 32 },	 { 56, 2, 0 },	  { 56, 2, 65535 },
		{ 32, 8, ~0ULL }, { 32, 8, 0xfff },
		{ PH(3, 32), 8, ~0ULL }, { PH(3, 16), 8, ~0ULL - 4 },
		{ PH(3, 32), 8, 35 },	 { PH(3, 32), 8, 15 },	 { PH(3, 32), 8, 0 },
		{ PH(0, 8), 8, 0x5000 },
		{ 0x400, 4, ~0ULL }, { 0x404, 4, ~0ULL }, { 0x404, 4, 0 },
		{ 0x400, 4, 0xfffffff0 }, { 0x408, 4, 1 }, { 0x40c, 1, 'X' },
	};

	for (size_t i = 0; i < sizeof(one) / sizeof(one[0]); i++) {
		process();
		load(&plain, BIAS);
		process_write(0, BIAS + one[i].at, &one[i].v, one[i].bytes);
		OK(modmap_find(t, BIAS + 0x3000, &m) && m.bias == BIAS &&
			   !m.id_len,
		   "damage %zu: bias %llx, id %d", i, X(m.bias), m.id_len);
	}
	process();
	load(&plain, BIAS);
	for (int i = 0; i < 100000; i++) {
		uint8_t old[4][8];
		uint64_t at[4], v;
		int n = (int)(rnd() % 4) + 1;

		for (int k = 0; k < n; k++) {
			at[k] = rnd() & 3 ? rnd() % 288 : 0x400 + rnd() % 36;
			at[k] &= ~3ULL;
			memcpy(old[k],
			       (void *)(PHYSMAP +
					(*page_entry(process_root(0), BIAS) &
					 PTE_ADDR_MASK) +
					at[k]),
			       8);
			v = rnd() >> (rnd() & 63);
			process_write(0, BIAS + at[k], &v, 8);
		}
		OK(modmap_find(t, BIAS + 0x3000 + rnd() % 0x3000, &m) &&
			   m.id_len <= MODMAP_ID_MAX && m.end > m.start &&
			   m.end <= TASK_SIZE,
		   "damage at random %d", i);
		while (n--)
			process_write(0, BIAS + at[n], old[n], 8);
	}
	EXPECT(BIAS + 0x3000, BIAS, BIAS + ALL, 20);
}

/* A region table that is broken. */
static void damaged_tables(void)
{
	uint64_t mark = phys_pages(1);

	/* records that are none: freed, without an end, outside of the table */
	process();
	load(&plain, BIAS);
	mm_region_first(t)->in_use = 0;
	OK(!modmap_find(t, BIAS + 8, &m), "a free record");
	mm_region_first(t)->in_use = 1;
	mm_region_first(t)->length = 1ULL << 60;
	OK(!modmap_find(t, BIAS + 8, &m), "a record without an end");
	mm_region_first(t)->length = 0x3000;
	EXPECT(BIAS + 8, BIAS, BIAS + ALL, 20);
	t->mmap_capacity = (uint16_t)(t->mmap_tree.root - 1);
	OK(!modmap_find(t, BIAS + 8, &m), "a record outside of the table");

	for (int i = 0; i < 1500; i++) {
		phys_reset(mark);
		process();
		for (int k = 0; k < 6; k++)
			load(&plain, BIAS + (uint64_t)k * 0x20000);
		process_memory(0, BIAS - 0x10000, 0x3000, 2);
		for (uint64_t k = rnd() % 6 + 1; k; k--)
			break_regions(0, rnd());
		for (int k = 0; k < 40; k++) {
			int found = modmap_find(t, k & 7 ? BIAS + rnd() %
								  0xE0000 :
							   rnd() >> 16,
						&m);

			OK(found == (m.kind > MODMAP_ANON) &&
				   strlen(m.path) < sizeof(m.path) &&
				   m.id_len <= MODMAP_ID_MAX,
			   "round %d", i);
		}
		uint32_t searches = ~0U;

		for (uint64_t at = 0, n = 0;
		     modmap_next(t, at, &m, &searches); n++) {
			OK(m.end > at && n < 2000, "no end, round %d", i);
			if (m.end <= at || n >= 2000)
				break;
			at = m.end;
		}
	}
}

/* A file that says its note, or its segments, were somewhere else: nothing
 * of the kernel's half is read for it. */
static void led_away(void)
{
	/* a note ends in the last page of a process and begins in the first
	 * one that is not a process's; and one far above it */
	static const uint64_t pages[] = { TASK_SIZE - PAGE_SIZE, TASK_SIZE,
					  0xffff900012345000ULL };
	uint8_t note[36] = { 4, 0, 0, 0, 20, 0, 0, 0, 3, 0, 0, 0, 'G', 'N',
			     'U' };
	static const struct {
		uint64_t at, len;
		uint32_t id_len;
	} notes[] = {
		{ TASK_SIZE - 36, 36, 20 },
		{ TASK_SIZE - 72, 72, 20 },
		{ TASK_SIZE - 16, 36, 0 }, /* only its ID is behind */
		{ TASK_SIZE - 20, 36, 0 }, /* and the end of it */
		{ TASK_SIZE - 8, 36, 0 },
		{ TASK_SIZE, 36, 0 },
		{ 0xffff900012345000ULL, 36, 0 },
		{ 0xffff900012345100ULL, 36, 0 },
		{ ~0ULL - 7, 36, 0 },
		{ TASK_SIZE - 72, ~0ULL, 0 },
	};
	uint8_t b[36];

	memcpy(note + 16, some_id, 20);
	for (size_t i = 0; i < sizeof(notes) / sizeof(notes[0]); i++) {
		uint64_t v = notes[i].at - BIAS;

		process();
		load(&plain, BIAS);
		for (int k = 0; k < 3; k++)
			map_page(process_root(0), pages[k],
				 phys_pages(1) | P_PRESENT | P_USER | P_WRITE);
		if (notes[i].at < ~0ULL - 36) {
			process_write(0, notes[i].at, note, 36);
			/* (it is there for whoever may read it) */
			OK(crash_read(process_root(0), notes[i].at, b, 36) &&
				   !memcmp(b, note, 36),
			   "no note, %zu", i);
		}
		if (notes[i].at == TASK_SIZE - 72) { /* of another kind first */
			note[8] = 9;
			process_write(0, notes[i].at, note, 36);
			note[8] = 3;
			process_write(0, notes[i].at + 36, note, 36);
		}
		process_write(0, BIAS + PH(3, 16), &v, 8);
		process_write(0, BIAS + PH(3, 32), &notes[i].len, 8);
		EXPECT(BIAS + 0x3000, BIAS, BIAS + ALL, notes[i].id_len);
	}
	/* return addresses are not looked for there either */
	b[0] = 0xe8;
	process_write(0, TASK_SIZE + 0x100, b, 1);
	OK(!modmap_after_call(t, TASK_SIZE + 0x105), "a call");
	process_write(0, TASK_SIZE - 0x100, b, 1);
	OK(modmap_after_call(t, TASK_SIZE - 0x100 + 5), "no call");
}

/* The list of files ends after as many searches as it was given. */
static void many(void)
{
	uint32_t searches;
	uint64_t at = 0;
	int n = 0;

	process();
	for (uint64_t i = 0; i < 900; i++)
		process_memory(0, 0x10000000 + i * 0x3000, 0x1000, 0);
	load(&plain, BIAS);
	searches = 100;
	OK(!modmap_next(t, 0, &m, &searches) && !searches, "%d left",
	   searches);
	searches = 2000;
	OK(modmap_next(t, 0, &m, &searches) && m.start == BIAS &&
		   searches < 1200 && searches > 500,
	   "%d left", searches);

	process();
	process_many(0, 0x10000000, 900, 1);
	for (searches = 1000; modmap_next(t, at, &m, &searches); n++)
		at = m.end;
	OK(!searches && n > 100 && n < 500, "%d files, %d left", n, searches);
}

/* ---- the lock ---- */
static int tried;
bool __real_mm_read_trylock(mm_rwsem_t *sem);
bool __wrap_mm_read_trylock(mm_rwsem_t *sem);
bool __wrap_mm_read_trylock(mm_rwsem_t *sem)
{
	tried++;
	return __real_mm_read_trylock(sem);
}

static void locks(void)
{
	percpu_t *cpu = (percpu_t *)percpu_of[0];

	process();
	load(&plain, BIAS);
	t->mmap_lock.lock.locked = 0;
	EXPECT(BIAS, BIAS, BIAS + ALL, 20);
	OK(!t->mmap_lock.readers && !t->mmap_lock.lock.locked &&
		   !t->mm_rdepth,
	   "the lock is given back");
	/* somebody writes, waits, or is at the lock itself */
	process_lock(0, 1);
	EXPECT(BIAS, BIAS, BIAS + ALL, 20);
	OK(t->mmap_lock.writer && !t->mmap_lock.readers &&
		   t->mmap_lock.lock.locked,
	   "somebody else's lock was changed");
	t->mmap_lock.lock.locked = 0;
	EXPECT(BIAS, BIAS, BIAS + ALL, 20);
	OK(t->mmap_lock.writer && !t->mmap_lock.readers, "changed");
	process_lock(0, 0);
	t->mmap_lock.w_wait = 1;
	EXPECT(BIAS, BIAS, BIAS + ALL, 20);
	OK(!t->mmap_lock.readers && t->mmap_lock.w_wait == 1, "changed");
	t->mmap_lock.w_wait = 0;
	/* with interrupts off, and in an interrupt, it is not even tried */
	for (int i = 0; i < 3; i++) {
		mm_rwsem_t before;

		cpu->interrupt_nesting = i == 1 ? 1 : i == 2 ? NMI_NESTING : 0;
		test_flags = i ? 0x202 : 2;
		memcpy(&before, &t->mmap_lock, sizeof(before));
		tried = 0;
		EXPECT(BIAS, BIAS, BIAS + ALL, 20);
		OK(!tried && !memcmp(&before, &t->mmap_lock, sizeof(before)),
		   "the lock was tried, %d", i);
	}
	cpu->interrupt_nesting = 0;
	test_flags = 0x202;
	tried = 0;
	EXPECT(BIAS, BIAS, BIAS + ALL, 20);
	OK(tried == 1, "the lock was tried %d times", tried);
}

/* Somebody else has the lock and unmaps the file, maps another, and the
 * memory of the old one's name gets new contents. */
static volatile int swaps_done, swaps_seen;
static uint64_t swap_pages;
#define SWAPS 30000
static void *swapper(void *arg)
{
	vfs_file_t *old = mm_region_first(arg)->file;

	for (int i = 0; i < SWAPS; i++) {
		uint8_t *page = (uint8_t *)(PHYSMAP + swap_pages) + i * 1024;
		vfs_file_t *f = (vfs_file_t *)page;
		int seen = swaps_seen;

		f->at_path = (char *)page + 1024 - 24;
		strcpy(f->at_path, "/lib/libtest.so.1");
		for (mmap_region_t *r = mm_region_first(arg); r;
		     r = mm_region_next(arg, r))
			if (r->file)
				__atomic_store_n(&r->file, f,
						 __ATOMIC_RELEASE);
		for (int k = 0; old->at_path[k]; k++)
			((volatile char *)old->at_path)[k] = "SECRET"[k % 6];
		old = f;
		/* (as often as the other one looks, but somewhere in it) */
		for (int k = 0; k < 100000 && swaps_seen == seen; k++)
			__asm__ volatile("pause");
		for (uint64_t k = (uint64_t)i % 97; k; k--)
			__asm__ volatile("pause");
	}
	swaps_done = 1;
	return NULL;
}
static void swapped(void)
{
	unsigned long thread, right = 0, none = 0, wrong = 0;

	_Static_assert(sizeof(vfs_file_t) <= 1000, "no room for the name");
	process();
	load(&plain, BIAS);
	process_lock(0, 1);
	swap_pages = phys_pages(SWAPS / 4);
	pthread_create(&thread, NULL, swapper, t);
	while (!swaps_done) {
		modmap_find(t, BIAS + 0x3000, &m);
		swaps_seen++;
		if (!strcmp(m.path, "/lib/libtest.so.1"))
			right++;
		else if (!strcmp(m.path, "[file]"))
			none++;
		else if (!wrong++)
			printf("read: %s\n", m.path);
	}
	pthread_join(thread, NULL);
	OK(!wrong, "somebody else's bytes, %lu times", wrong);
	OK(right > 1000 && none > 10, "%lu right, %lu without a name", right,
	   none);
	process_lock(0, 0);
	EXPECT(BIAS, BIAS, BIAS + ALL, 20);
}

/* ---- the kernel and what is beside it ---- */
/* (test-modmap.sh puts the names of kernel.lds on these) */
__asm__(".data\n.balign 4096\n"
	".globl kernel_text_start, kernel_end\n"
	"kernel_text_start: .fill 8192\nkernel_end:\n"
	".globl __notes_start, __notes_end\n"
	".globl test_note\n"
	"__notes_start: test_note: .fill 36\n__notes_end:\n"
	".balign 4096\n"
	".globl vdso_image_start, vdso_image_end, test_vdso\n"
	"vdso_image_start: test_vdso: .fill 0x1f00\nvdso_image_end:\n"
	".balign 4096\n.text\n");
extern uint8_t test_note[], test_vdso[];

static void kernel(void)
{
	/* the name of a task, from that of a file */
	for (int c = 0; c < 256; c++)
		OK(task_comm_char((char)c) ==
			   (c < 32 || c == 127 ? '?' : (char)c),
		   "the character %d", c);
	uint64_t at = (uint64_t)kernel_text_start;
	char text[80];

	for (int i = 0; i < 2; i++) {
		OK(modmap_find(i ? t : NULL, at + 0x1fff, &m) &&
			   m.kind == MODMAP_KERNEL && m.start == at &&
			   m.end == at + 0x2000 && m.id_len == 20 &&
			   !memcmp(m.id, some_id, 20) &&
			   m.bias == at - KERNEL_LINK_BASE,
		   "the kernel: %d %llx", m.kind, X(m.bias));
		modmap_text(text, sizeof(text), &m, at + 0x123);
		OK(!strcmp(text, "kernel+0xffffffff80000123"), "%s", text);
	}
	OK(!modmap_find(NULL, 0xffffffffffffffffULL, &m), "nobody's");
}

#define SLOT 0xffffffffc0000000ULL
static volatile int slots_done;
static void set_gs(int cpu)
{
	syscall(158, 0x1001, percpu_of[cpu]);
}
static void *slot_writer(void *arg)
{
	uint8_t id[MODMAP_ID_MAX];
	char name[60];

	(void)arg;
	set_gs(1);
	for (uint64_t n = 0; n < 200000; n++) {
		memset(id, (int)n & 0xff, sizeof(id));
		memset(name, 'a' + (int)(n % 26), 50);
		name[50] = 0;
		modmap_add(name, SLOT, 0x1000 + (n & 0xff) * 16, n, id, 32);
		modmap_remove(SLOT);
	}
	slots_done = 1;
	return NULL;
}
/* 0 when the places in the kernel's address space are not to be random */
static int random_there;
uint64_t vmalloc_random(void);
uint64_t vmalloc_random(void)
{
	return random_there ? rnd() : 0;
}

/* The place for code that is loaded into the kernel. */
static void module_place(void)
{
	uint64_t last = modmap_modules(), low = ~0ULL, high = 0;
	int changed = 0;

	OK(last == MODULE_RANGE_BASE + PAGE_SIZE, "modules at %#lx", last);
	modmap_init();
	OK(modmap_modules() == last, "changed without a random number");
	random_there = 1;
	for (int i = 0; i < 20000; i++) {
		uint64_t at;

		modmap_init();
		at = modmap_modules();
		changed += at != last;
		last = at;
		low = at < low ? at : low;
		high = at > high ? at : high;
		OK(!(at % PAGE_SIZE) && at > MODULE_RANGE_BASE &&
			   at <= MODULE_RANGE_BASE + 1024 * PAGE_SIZE,
		   "modules at %#lx", at);
	}
	OK(changed > 19000 && high - low > 900 * PAGE_SIZE,
	   "always the same place");
	OK(!modmap_add("module", last, 0x3000, last, NULL, 0) &&
		   modmap_find(NULL, last + 0x2fff, &m) &&
		   m.kind == MODMAP_SLOT && m.start == last,
	   "a module there");
	modmap_remove(last);
}

static void slots(void)
{
	static const uint64_t wrong[][2] = {
		{ 0x1000, 0x1000 },	 { 0, 0x1000 },
		{ SLOT, 0 },		 { SLOT, ~0ULL },
		{ 0x7fffffffffff, 4096 },
	};
	unsigned long thread;
	uint64_t seen = 0;
	int n = 0;

	for (int i = 0; i < 5; i++)
		OK(modmap_add("x", wrong[i][0], wrong[i][1], 0, some_id, 20) ==
			   -1,
		   "a wrong range, %d", i);
	OK(modmap_add("x", SLOT, 4096, 0, some_id, 33) == -1, "a long ID");
	while (n < 99 && !modmap_add("a-module-with-a-name-that-is-longer-"
				     "than-there-is-room-for-it",
				     SLOT + (uint64_t)n * 0x10000, 0x8000,
				     SLOT + (uint64_t)n * 0x10000 - 0x100,
				     some_id, n & 1 ? 0 : 32))
		n++;
	OK(n == MODMAP_SLOTS, "%d slots", n);
	for (int i = 0; i < n; i++) {
		uint64_t at = SLOT + (uint64_t)i * 0x10000;

		OK(modmap_find(NULL, at + 0x7fff, &m) &&
			   m.kind == MODMAP_SLOT && m.start == at &&
			   m.bias == at - 0x100 &&
			   m.id_len == (i & 1 ? 0 : 32) &&
			   strlen(m.path) == 55,
		   "slot %d: %s", i, m.path);
		OK(!modmap_find(NULL, at + 0x8000, &m) &&
			   m.kind == MODMAP_NONE && !m.path[0],
		   "behind slot %d", i);
	}
	modmap_remove(SLOT + 1);
	modmap_remove(SLOT + 0x30000);
	OK(!modmap_find(NULL, SLOT + 0x30000, &m), "removed");
	OK(!modmap_add("again", SLOT + 0x30000, 1, 0, NULL, 0) &&
		   modmap_find(NULL, SLOT + 0x30000, &m) &&
		   !strcmp(m.path, "again") && !m.id_len,
	   "taken again");
	for (int i = 0; i < n; i++)
		modmap_remove(SLOT + (uint64_t)i * 0x10000);

	/* somebody changes them all the time */
	pthread_create(&thread, NULL, slot_writer, NULL);
	while (!slots_done) {
		int bad_one = 0;

		if (!modmap_find(NULL, SLOT + 8, &m))
			continue;
		seen++;
		for (int i = 0; i < 32; i++)
			bad_one |= m.id[i] != (m.bias & 0xff);
		for (int i = 0; i < 50; i++)
			bad_one |= m.path[i] != (char)('a' + m.bias % 26);
		bad_one |= m.end != SLOT + 0x1000 + (m.bias & 0xff) * 16;
		OK(!bad_one, "half of one module and half of another");
	}
	pthread_join(thread, NULL);
	OK(seen > 100, "only %llu times seen", X(seen));
}

int main(int argc, char **argv)
{
	int fd = memfd_create("memory", 0);

	if (argc > 1)
		for (const char *p = argv[1]; *p; p++)
			seed = seed * 10 + (uint64_t)(*p - '0');
	alarm(120);
	if (fd < 0 || ftruncate(fd, (long)PHYS_BYTES) ||
	    mmap((void *)PHYSMAP, PHYS_BYTES, 3, 0x100001, fd, 0) !=
		    (void *)PHYSMAP)
		die("no memory");
	/* The kernel's image is only its vDSO here. */
	make(&plain);
	memcpy(test_vdso, made, 0x1f00);
	memcpy((void *)(PHYSMAP + IMAGE_PHYS), made, 0x1f00);
	memcpy(test_note, made + 0x400, 36);
	slide = (uint64_t)test_vdso - KERNEL_LINK_BASE;
	world_init((uint64_t)test_vdso, 0x2000);
	set_gs(0);
	process();
	kernel();
	module_place();
	slots();
	files();
	damaged_files();
	damaged_tables();
	led_away();
	many();
	locks();
	swapped();
	printf("test-modmap: %lu checks, %lu failed\n", checks, bad);
	exit(bad != 0);
}

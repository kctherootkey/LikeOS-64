/*
 * Tests for a process's mappings.  See test-mm-regions.sh.
 *
 * Every step is a system call with random arguments, sensible ones and
 * absurd ones.  What it must answer and what must be mapped afterwards is
 * worked out by a model that is an array of pages; then the region table,
 * the search tree, the page tables and the contents are compared with it.
 * Some steps run with an allocator that fails at a random moment: they may
 * fail, but then nothing has changed.
 *
 * With TEST_CPUS this is the part of host/pti/test.c that runs on processors
 * with translation caches.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <kernel/dev/rand/random.h>
#include <kernel/fs/device.h>
#include <kernel/fs/devfs.h>
#include <kernel/fs/file.h>
#include <kernel/fs/icache.h>
#include <kernel/fs/pagecache.h>
#include <kernel/fs/vfs.h>
#include <kernel/ke/elf.h>
#include <kernel/ke/futex.h>
#include <kernel/ke/percpu.h>
#include <kernel/ke/pipe.h>
#include <kernel/ke/sched.h>
#include <kernel/ke/smp.h>
#include <kernel/ke/syscall.h>
#include <kernel/ke/task_path.h>
#include <kernel/ke/timer.h>
#include <kernel/ke/vdso.h>
#include <kernel/mm/layout.h>
#include <kernel/mm/memory.h>
#include <kernel/mm/regions.h>
#include <kernel/mm/rwsem.h>
#include <kernel/mm/shm.h>

/* The build host's library. */
int printf(const char *, ...);
int vprintf(const char *, __builtin_va_list);
int snprintf(char *, size_t, const char *, ...);
void *malloc(size_t);
void *calloc(size_t, size_t);
void free(void *);
void *memcpy(void *, const void *, size_t);
void *memset(void *, int, size_t);
int memcmp(const void *, const void *, size_t);
int strcmp(const char *, const char *);
int atoi(const char *);
void abort(void) __attribute__((noreturn));
void exit(int) __attribute__((noreturn));
void *mmap(void *, size_t, int, int, int, long);
struct host_timespec {
	long s, ns;
};
int clock_gettime(int, struct host_timespec *);

/* Calls under test that no header declares. */
int64_t sys_mmap(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
int64_t sys_munmap(uint64_t, uint64_t);
int64_t sys_mprotect(uint64_t, uint64_t, uint64_t);
int64_t sys_mremap(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
int64_t sys_madvise(uint64_t, uint64_t, uint64_t);
int64_t sys_brk(uint64_t);

/* The model's own loops look at a great many pages. */
#define FAST __attribute__((optimize("O2"), no_sanitize("address", "undefined")))

static unsigned long long checks;
static void show_log(void);
#define CHECK(cond, ...)                                            \
	do {                                                        \
		checks++;                                           \
		if (!(cond)) {                                      \
			printf("FAIL %s:%d: ", __FILE__, __LINE__); \
			printf(__VA_ARGS__);                        \
			printf("\n");                               \
			show_log();                                 \
			exit(1);                                    \
		}                                                   \
	} while (0)

static uint64_t seed = 1;
static uint64_t rnd64(void)
{
	uint64_t z = (seed += 0x9E3779B97F4A7C15ULL);

	z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
	z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
	return z ^ (z >> 31);
}
static uint64_t rnd(uint64_t n)
{
	return rnd64() % n;
}

/* The last calls, for a failure. */
static struct {
	const char *what;
	uint64_t a[5];
	int64_t ret;
	int pid, inject;
} logbuf[24];
static unsigned nlog;
static void show_log(void)
{
	for (unsigned i = nlog > 24 ? nlog - 24 : 0; i < nlog; i++)
		printf("  %u: [%d] %s(%llx, %llx, %llx, %llx, %llx)%s = %llx\n",
		       i, logbuf[i % 24].pid, logbuf[i % 24].what,
		       logbuf[i % 24].a[0], logbuf[i % 24].a[1],
		       logbuf[i % 24].a[2], logbuf[i % 24].a[3],
		       logbuf[i % 24].a[4],
		       logbuf[i % 24].inject ? " (short of memory)" : "",
		       (unsigned long long)logbuf[i % 24].ret);
}

/* ---- memory ---------------------------------------------------------- */
#define ARENA 0x200000000000ULL
#define ARENA_PAGES (1u << 18)
static uint32_t refs[ARENA_PAGES], stack_[ARENA_PAGES], nfree;
static long live_pages, live_allocs;
static int fail_in = -1; /* this many allocations go well */
static int failed; /* one did not */
struct proc;
#ifndef TEST_CPUS
bool pti_active, pti_pcid; /* (kernel/mm/pti.h) */
volatile uint64_t test_cr3;
static void leave(struct proc *p); /* nobody uses its page tables any more */
static void page_is_free(unsigned n);
#endif

static int alloc_fails(void)
{
	if (fail_in < 0)
		return 0;
	if (fail_in-- > 0)
		return 0;
	fail_in = 0;
	failed = 1;
	return 1;
}

static unsigned page_no(uint64_t phys)
{
	CHECK(phys >= ARENA && phys < ARENA + ARENA_PAGES * 4096ULL &&
		      !(phys & 4095),
	      "%llx is no page", phys);
	return (unsigned)((phys - ARENA) >> 12);
}

uint64_t mm_alloc_page_do(void *caller);
uint64_t mm_alloc_page_do(void *caller)
{
	unsigned n;

	(void)caller;
	if (alloc_fails())
		return 0;
	CHECK(nfree, "the test needs more memory");
	n = stack_[--nfree];
	CHECK(refs[n] == 0, "page in use given out");
	refs[n] = 1;
	live_pages++;
	memset((void *)(ARENA + n * 4096ULL), 0, 4096);
	return ARENA + n * 4096ULL;
}
uint64_t mm_allocate_physical_page(void)
{
	return mm_alloc_page_do(NULL);
}
void mm_put_page(uint64_t phys)
{
	unsigned n = page_no(phys);

	CHECK(refs[n] > 0, "page %llx released twice", phys);
	if (--refs[n])
		return;
	page_is_free(n);
	memset((void *)phys, 0xa5, 4096);
	stack_[nfree++] = n;
	live_pages--;
}
void mm_free_physical_page(uint64_t phys)
{
	CHECK(refs[page_no(phys)] == 1, "page %llx freed with %u references",
	      phys, refs[page_no(phys)]);
	mm_put_page(phys);
}
void mm_free_physical_pages_batch(const uint64_t *phys, unsigned n)
{
	while (n--)
		mm_free_physical_page(phys[n]);
}
void mm_put_pages_batch(const uint64_t *phys, unsigned n)
{
	while (n--)
		mm_put_page(phys[n]);
}
void mm_get_page(uint64_t phys)
{
	CHECK(refs[page_no(phys)] > 0, "reference to a free page");
	refs[page_no(phys)]++;
}
uint16_t mm_get_page_refcount(uint64_t phys)
{
	return (uint16_t)refs[page_no(phys)];
}
uint64_t mm_get_usable_pages(void)
{
	return 1ULL << 24;
}
uint64_t mm_get_avail_pages(void)
{
	return 1ULL << 24;
}
void *kalloc(size_t n)
{
	void *p;

	if (alloc_fails())
		return NULL;
	p = malloc(n);
	memset(p, 0xc3, n);
	live_allocs++;
	return p;
}
void *kcalloc(size_t n, size_t m)
{
	void *p = kalloc(n * m);

	return p ? memset(p, 0, n * m) : NULL;
}
void kfree(void *p)
{
	if (p)
		live_allocs--;
	free(p);
}

/* ---- files ------------------------------------------------------------- */
enum { FD_DATA = 3, FD_DATA2, FD_SHM, NFD };
static vfs_file_t files[NFD];
#define FILE_PAGES 4096
static uint64_t cached[NFD][FILE_PAGES];
static struct pc_page pcp[64];
static unsigned npcp;
#define SHM_PAGES 512
static shm_object_t shm;
static uint64_t shm_phys[SHM_PAGES];

static uint64_t file_word(int fd, uint64_t page)
{
	return ((uint64_t)fd << 56) ^ (page * 0x1000001ULL) ^ 0x5151;
}

/* Programs for exec: a file whose fs_private is its image. */
struct image {
	const uint8_t *bytes;
	size_t size;
	uint64_t cache[64];
};

static int fd_of(const vfs_file_t *f)
{
	return f >= files && f < files + NFD ? (int)(f - files) : -1;
}
vfs_file_t *fdget(task_t *t, int fd)
{
	(void)t;
	if (fd < FD_DATA || fd >= NFD)
		return NULL;
	files[fd].refcount++;
	return &files[fd];
}
void fdput(vfs_file_t *f)
{
	vfs_close(f);
}
void vfs_incref(vfs_file_t *f)
{
	CHECK(f->refcount > 0, "reference to a closed file");
	f->refcount++;
}
vfs_file_t *vfs_dup(vfs_file_t *f)
{
	vfs_incref(f);
	return f;
}
int vfs_close(vfs_file_t *f)
{
	CHECK(f->refcount > 0, "file closed twice");
	f->refcount--;
	return 0;
}
long vfs_pread(vfs_file_t *f, void *buf, long n, long off)
{
	const struct image *im = f->fs_private;

	if (im) {
		if (off >= (long)im->size)
			return 0;
		if (n > (long)im->size - off)
			n = (long)im->size - off;
		memcpy(buf, im->bytes + off, (size_t)n);
		return n;
	}
	CHECK(n == 4096 && !(off & 4095), "read of %ld at %lx", n, off);
	memset(buf, 0, 4096);
	*(uint64_t *)buf = file_word(fd_of(f), (uint64_t)off >> 12);
	return n;
}
long vfs_pwrite(vfs_file_t *f, const void *buf, long n, long off)
{
	(void)f, (void)buf, (void)n, (void)off;
	CHECK(0, "nothing here writes to files");
	return -1;
}
static long pos;
long vfs_seek(vfs_file_t *f, long off, int whence)
{
	(void)f;
	CHECK(whence == 0, "seek %d", whence);
	return pos = off;
}
long vfs_read(vfs_file_t *f, void *buf, long n)
{
	long got = vfs_pread(f, buf, n, pos);

	pos += got > 0 ? got : 0;
	return got;
}
size_t vfs_size(vfs_file_t *f)
{
	const struct image *im = f->fs_private;

	return im ? im->size : 1UL << 40;
}
int vfs_fstat(vfs_file_t *f, struct kstat *st)
{
	memset(st, 0, sizeof(*st));
	st->st_mode = 0100644;
	st->st_size = (long)vfs_size(f);
	return ST_OK;
}
int vfs_fstatfs(vfs_file_t *f, struct vfs_statfs *s)
{
	(void)f;
	memset(s, 0, sizeof(*s)); /* no filesystem that is written back to */
	return ST_OK;
}
/* Pages of the cache; what does not lie wholly in the file has none. */
struct pc_page *vfs_cache_page(vfs_file_t *f, unsigned long idx)
{
	struct image *im = f->fs_private;
	uint64_t *slot;
	struct pc_page *p;

	if (im) {
		if ((idx + 1) * 4096 > im->size || idx >= 64)
			return NULL;
		slot = &im->cache[idx];
	} else {
		if (idx >= FILE_PAGES)
			return NULL;
		slot = &cached[fd_of(f)][idx];
	}
	if (!*slot) {
		int was = fail_in;

		fail_in = -1;
		*slot = mm_allocate_physical_page();
		fail_in = was;
		vfs_pread(f, (void *)*slot, 4096, (long)idx * 4096);
	}
	p = &pcp[npcp++ % 64];
	memset(p, 0, sizeof(*p));
	p->phys_addr = *slot;
	mm_get_page(*slot);
	return p;
}
void pagecache_put(pc_page_t *p)
{
	mm_put_page(p->phys_addr);
}
struct shm_object *devfs_shm_object(vfs_file_t *f)
{
	return f == &files[FD_SHM] ? &shm : NULL;
}
uint64_t shm_fault_page(void *obj, uint64_t index)
{
	CHECK(obj == &shm && index < SHM_PAGES, "shm page %llu", index);
	if (!shm_phys[index]) {
		shm_phys[index] = mm_allocate_physical_page();
		if (shm_phys[index])
			*(uint64_t *)shm_phys[index] = file_word(FD_SHM, index);
	}
	return shm_phys[index];
}
int devfs_is_fb0(vfs_file_t *f)
{
	(void)f;
	return 0;
}
int devfs_is_zero(vfs_file_t *f)
{
	(void)f;
	return 0;
}
const struct device_ops *device_file_ops(vfs_file_t *f)
{
	(void)f;
	return NULL;
}
int fd_is_special(vfs_file_t *f)
{
	(void)f;
	return 0;
}

/* ---- the rest of the kernel -------------------------------------------- */
static task_t *cur;
static int locked, quiet;
#ifndef TEST_CPUS
volatile uint32_t g_smp_up_mode;
#endif
spinlock_t g_task_list_lock;
uint32_t g_cpu_features_ext;
#define STUB(sig, ret) \
	sig            \
	{              \
		ret;   \
	}
task_t *sched_current(void)
{
	return cur;
}
void mm_write_lock(mm_rwsem_t *s)
{
	CHECK(!locked, "locked twice");
	locked = 2;
	s->writer = 1;
}
void mm_write_unlock(mm_rwsem_t *s)
{
	CHECK(locked == 2, "not locked for writing");
	locked = 0;
	s->writer = 0;
	mm_close_deferred(cur);
}
void mm_read_lock(mm_rwsem_t *s)
{
	(void)s;
	CHECK(!locked, "locked twice");
	locked = 1;
}
void mm_read_unlock(mm_rwsem_t *s)
{
	(void)s;
	CHECK(locked == 1, "not locked for reading");
	locked = 0;
}
int kprintf(const char *fmt, ...)
{
	__builtin_va_list ap;

	if (quiet || failed)
		return 0;
	__builtin_va_start(ap, fmt);
	vprintf(fmt, ap);
	__builtin_va_end(ap);
	CHECK(0, "the kernel complains");
	return 0;
}
void spin_report_stall(spinlock_t *l)
{
	(void)l;
	CHECK(0, "a lock is taken twice");
}
static uint64_t fake_random = 7;
int random_get_bytes(void *buf, size_t n, int blocking)
{
	(void)blocking;
	for (size_t i = 0; i < n; i++)
		((uint8_t *)buf)[i] = (uint8_t)(rnd64() >> 13);
	fake_random++;
	return (int)n;
}
int vdso_map(struct task *t, uint64_t va)
{
	return task_register_lazy_region(t, va, 4096, PROT_READ, NULL, 0) &&
			       task_register_lazy_region(t, va + 4096, 8192,
							 PROT_READ | PROT_EXEC,
							 NULL, 0) ?
		       0 :
		       -1;
}
STUB(bool vdso_available(void), return true)
STUB(void bug_report_atomic_sleep(const char *a, int b, const char *c),
     (void)a; (void)b; (void)c; CHECK(0, "sleeps where it must not"))
STUB(int sched_oom_kill(void), return 0)
STUB(int signal_pending(struct task *t), (void)t; return 0)
#ifndef TEST_CPUS
STUB(int sched_is_smp(void), return 0)
STUB(bool smp_is_enabled(void), return false)
STUB(void smp_tlb_shootdown_sync(void), )
STUB(void smp_tlb_shootdown_mm_sync(uint64_t p), (void)p)
STUB(void smp_tlb_shootdown_pages_sync(uint64_t p, const uint64_t *v, uint32_t n),
     (void)p; (void)v; (void)n)
STUB(void sched_mmu_track_enter(uint64_t p), (void)p)
STUB(void sched_mmu_track_done(uint64_t p), (void)p)
STUB(uint32_t percpu_get_online_count(void), return 0)
STUB(int sched_exec_de_thread(uint32_t *p), (void)p; return 0)
static void leave(struct proc *p)
{
	(void)p;
}
static void page_is_free(unsigned n)
{
	(void)n;
}
#endif
STUB(uint64_t hrtimer_now_ns(void), return 0)
STUB(uint64_t timer_get_precise_us(void), return 0)
STUB(uint32_t timer_get_frequency(void), return 100)
STUB(int files_exec_unshare(task_t *t, struct files_struct *f),
     (void)t; (void)f; return 0)
STUB(int sighand_exec_unshare(task_t *t, sighand_struct_t *s),
     (void)t; (void)s; return 0)
STUB(int vfork_lender_exec(task_t *t), (void)t; return 0)

/* ---- the model ----------------------------------------------------------- */
enum kind { NONE, ANON, FILEMAP, SHARED, SHM };
struct mpage {
	uint8_t kind, prot, fd;
	uint8_t dirty; /* private: `val' was written */
	uint32_t idx; /* page of the file, or the cell of a shared one */
	uint64_t val;
};

/* The parts of the address space the test uses. */
#define PG 4096ULL
#define TOP (TASK_SIZE - (1ULL << 30))
#define LOW 0x40000000ULL
#define HEAP 0x555555000000ULL
#define NWIN 4
static const struct {
	uint64_t base, pages;
} win[NWIN] = {
	{ TOP, 1 << 18 }, { LOW, 1 << 18 }, { HEAP - (16 << 20), 1 << 16 },
	{ 0, 1 << 14 },
};
#define ALL_PAGES ((1 << 18) * 2 + (1 << 16) + (1 << 14))
#define STACK_TOP (TASK_SIZE - (8ULL << 20))
#define STACK_SIZE (8ULL << 20)
#define CEILING (TASK_SIZE - (128ULL << 20))
#define LOW_CEILING (LAYOUT_LOW_END - (3ULL << 20))

struct proc {
	task_t *t;
	struct mpage *pg;
	long mapped;
};
#define NPROC 4
static struct proc procs[NPROC];
static struct proc *me;
static uint64_t *cells;
#define MAX_CELLS (1u << 23)
static uint32_t ncells;
static uint64_t shm_val[SHM_PAGES];

static FAST struct mpage *mpage(const struct proc *p, uint64_t va)
{
	uint64_t at = 0;

	for (int w = 0; w < NWIN; at += win[w++].pages)
		if (va - win[w].base < win[w].pages * PG)
			return &p->pg[at + (va - win[w].base) / PG];
	return NULL;
}

static FAST int all_free(const struct proc *p, uint64_t va, uint64_t len)
{
	for (uint64_t o = 0; o < len; o += PG) {
		const struct mpage *m = mpage(p, va + o);

		if (m && m->kind)
			return 0;
	}
	return 1;
}

/* The highest free place, the slow way.  0: none in the window. */
static FAST uint64_t model_gap(const struct proc *p, uint64_t ceiling,
			       uint64_t floor, uint64_t len)
{
	const struct mpage *m = mpage(p, floor);
	uint64_t run = 0;

	for (uint64_t n = (ceiling - floor) / PG; n--;) {
		run = m[n].kind ? 0 : run + PG;
		if (run >= len)
			return floor + n * PG;
	}
	return 0;
}

static void model_unmap(struct proc *p, uint64_t va, uint64_t len)
{
	for (uint64_t o = 0; o < len; o += PG) {
		struct mpage *m = mpage(p, va + o);

		if (m && m->kind) {
			memset(m, 0, sizeof(*m));
			p->mapped--;
		}
	}
}

static uint64_t expect(const struct mpage *m)
{
	switch (m->kind) {
	case SHARED:
		return cells[m->idx];
	case SHM:
		return shm_val[m->idx];
	case FILEMAP:
		return m->dirty ? m->val : file_word(m->fd, m->idx);
	default:
		return m->dirty ? m->val : 0;
	}
}

/* ---- the processor --------------------------------------------------------- */
/* One access at `va'.  The word there, or NULL for a fault that stays one. */
#ifdef TEST_CPUS
static uint64_t *access_at(uint64_t va, int write);
#else
static uint64_t *access_at(uint64_t va, int write)
{
	for (int i = 0; i < 4; i++) {
		uint64_t *pte = mm_get_page_table_from_pml4(cur->pml4, va, false);

		if (!pte || !(*pte & PAGE_PRESENT)) {
			if (!mm_handle_demand_fault(va, 0))
				return NULL;
			continue;
		}
		if (!(*pte & PAGE_USER)) {
			CHECK(!write || !mm_handle_cow_fault(va),
			      "%llx: a write is allowed", va);
			return NULL;
		}
		if (write && !(*pte & PAGE_WRITABLE)) {
			if (!mm_handle_cow_fault(va))
				return NULL;
			continue;
		}
		*pte |= 0x20 | (write ? 0x40 : 0);
		return (uint64_t *)(*pte & PTE_ADDR_MASK);
	}
	CHECK(0, "%llx faults for ever", va);
	return NULL;
}
#endif

static void touch(uint64_t va, int write)
{
	struct mpage *m = mpage(me, va);
	int may = m && m->kind && (write ? m->prot & PROT_WRITE : m->prot != 0);
	uint64_t *w = access_at(va, write);

	if (!w && failed)
		return;
	CHECK(!!w == !!may, "%s of %llx: %s", write ? "write" : "read", va,
	      w ? "allowed" : "fault");
	if (!w)
		return;
	CHECK(*w == expect(m), "%llx (kind %d) holds %llx, not %llx", va,
	      m->kind, *w, expect(m));
	if (write) {
		uint64_t v = rnd64();

		*w = v;
		if (m->kind == SHARED)
			cells[m->idx] = v;
		else if (m->kind == SHM)
			shm_val[m->idx] = v;
		else
			m->val = v, m->dirty = 1;
	}
}

/* ---- comparing --------------------------------------------------------------- */
static unsigned check_node(const task_t *t, uint32_t ref, uint32_t parent,
			   uint64_t *lo, uint64_t *hi, uint64_t *gap, int *height)
{
	const mmap_region_t *r = mm_region_slot(t, ref);
	uint64_t l1, h1, g1, l2, h2, g2, best = 0;
	unsigned n = 1;
	int ha = 0, hb = 0;

	CHECK(r && r->in_use && r->length && r->t_parent == parent,
	      "tree: slot %u", ref);
	*lo = r->start;
	*hi = mm_region_end(r);
	if (r->t_left) {
		n += check_node(t, r->t_left, ref, &l1, &h1, &g1, &ha);
		CHECK(h1 <= r->start, "tree: order below %llx", r->start);
		*lo = l1;
		best = g1 > r->start - h1 ? g1 : r->start - h1;
	}
	if (r->t_right) {
		n += check_node(t, r->t_right, ref, &l2, &h2, &g2, &hb);
		CHECK(l2 >= mm_region_end(r), "tree: order above %llx", r->start);
		if (l2 - mm_region_end(r) > best)
			best = l2 - mm_region_end(r);
		if (g2 > best)
			best = g2;
		*hi = h2;
	}
	*gap = best;
	*height = (ha > hb ? ha : hb) + 1;
	CHECK(ha - hb <= 1 && hb - ha <= 1, "tree: balance at %llx", r->start);
	CHECK(r->t_lo == *lo && r->t_hi == *hi && r->t_gap == *gap &&
		      r->t_height == *height,
	      "tree: what %llx knows", r->start);
	return n;
}

static void check_tree(const task_t *t)
{
	const struct mmap_tree *tree = &t->mmap_tree;
	uint64_t lo, hi, gap, bytes = 0;
	unsigned n = 0, used = 0, unused = 0;
	int h;

	if (tree->root)
		n = check_node(t, tree->root, 0, &lo, &hi, &gap, &h);
	for (uint32_t i = 0; i < t->mmap_capacity; i++) {
		const mmap_region_t *r = &t->mmap_regions[i];

		if (r->in_use) {
			CHECK(i < t->mmap_hwm, "slot %u above the mark", i);
			used++;
			bytes += r->length;
		}
	}
	for (uint32_t f = tree->free; f; f = mm_region_slot(t, f)->t_right) {
		CHECK(!mm_region_slot(t, f)->in_use, "free slot in use");
		CHECK(++unused <= t->mmap_hwm, "free list runs in a circle");
	}
	CHECK(n == used, "%u in the tree, %u in use", n, used);
	CHECK(used + unused + (tree->claimed != 0) == t->mmap_hwm,
	      "slots lost: %u + %u of %u", used, unused, t->mmap_hwm);
	CHECK(bytes == tree->bytes, "bytes: %llx, not %llx", tree->bytes, bytes);
}

static FAST int same_page(const mmap_region_t *r, uint64_t va,
			  const struct mpage *m)
{
	uint64_t off = (r->offset + (va - r->start)) / PG;

	if (r->prot != m->prot)
		return 0;
	switch (m->kind) {
	case ANON:
		return !r->file && !r->device && !(r->flags & MAP_SHARED);
	case FILEMAP:
		return r->file == &files[m->fd] && off == m->idx && !r->device;
	case SHARED:
		return !r->file && !r->device && (r->flags & MAP_SHARED);
	case SHM:
		return r->file == &files[FD_SHM] && off == m->idx && r->device;
	}
	return 0;
}

/* The region table against the model: first page that differs. */
static FAST uint64_t compare(const struct proc *p, uint64_t from, uint64_t to)
{
	const mmap_region_t *r = mm_region_from(p->t, from);
	const struct mpage *m = mpage(p, from);

	for (uint64_t va = from; va < to; va += PG, m++) {
		while (r && mm_region_end(r) <= va)
			r = mm_region_next(p->t, r);
		if (r && r->start <= va) {
			if (!m->kind || !same_page(r, va, m))
				return va + 1;
		} else if (m->kind) {
			return va + 1;
		}
	}
	return 0;
}

static void check_proc(const struct proc *p)
{
	const mmap_region_t *r, *next;

	check_tree(p->t);
	for (int w = NWIN - 1; w >= 0; w--) {
		uint64_t bad = compare(p, win[w].base,
				       win[w].base + win[w].pages * PG);

		CHECK(!bad, "%llx is not mapped as it should", bad - 1);
	}
	for (r = mm_region_first(p->t); r; r = next) {
		next = mm_region_next(p->t, r);
		CHECK(mpage(p, r->start) && mpage(p, mm_region_end(r) - 1),
		      "%llx is mapped", r->start);
		CHECK(!next || mm_region_prev(p->t, next) == r, "prev");
		CHECK(!(next && next->start == mm_region_end(r) &&
			next->prot == r->prot && next->flags == r->flags &&
			next->lazy == r->lazy && next->file == r->file &&
			!r->device && !next->device &&
			(!r->file || r->offset + r->length == next->offset)),
		      "%llx and %llx could be one", r->start, next->start);
	}
}

/* Every page that is there holds what it should. */
static void check_contents(const struct proc *p)
{
	const mmap_region_t *r;

	for (r = mm_region_first(p->t); r; r = mm_region_next(p->t, r))
		for (uint64_t va = r->start; va < mm_region_end(r); va += PG) {
			uint64_t *pte = mm_get_page_table_from_pml4(p->t->pml4,
								    va, false);
			const struct mpage *m = mpage(p, va);

			if (!pte || !(*pte & PAGE_PRESENT))
				continue;
			CHECK(*(uint64_t *)(*pte & PTE_ADDR_MASK) == expect(m),
			      "%llx holds something else", va);
		}
}

/* ---- processes ---------------------------------------------------------------- */
static void switch_to(struct proc *p)
{
	me = p;
	cur = p->t;
	mm_switch_address_space(cur->pml4);
}

static void start(struct proc *p)
{
	task_t *t = calloc(1, sizeof(*t));
	uint64_t low = STACK_TOP - STACK_SIZE;

	p->t = t;
	p->pg = calloc(ALL_PAGES, sizeof(*p->pg));
	p->mapped = 0;
	t->id = (int)(p - procs) + 1;
	t->group_leader = t;
	t->privilege = TASK_USER;
	t->pml4 = mm_create_user_address_space();
	t->user_stack_top = STACK_TOP;
	t->user_stack_size = STACK_SIZE;
	t->mmap_base = t->mmap_ceiling = CEILING;
	t->mmap_low_offset = LAYOUT_LOW_END - LOW_CEILING;
	t->brk = t->brk_start = HEAP;
	CHECK(mm_regions_init(t) &&
		      task_register_lazy_region(t, low, STACK_SIZE,
						PROT_READ | PROT_WRITE, NULL, 0),
	      "start");
	for (uint64_t o = 0; o < STACK_SIZE; o += PG) {
		struct mpage *m = mpage(p, low + o);

		m->kind = ANON;
		m->prot = PROT_READ | PROT_WRITE;
		p->mapped++;
	}
	switch_to(p);
}

static void end(struct proc *p)
{
	uint64_t *pml4 = p->t->pml4;

	check_proc(p);
	check_contents(p);
	mm_regions_free(p->t);
	mm_close_deferred(cur);
	leave(p);
	p->t->pml4 = NULL;
	mm_destroy_address_space(pml4);
	free(p->t);
	free(p->pg);
	memset(p, 0, sizeof(*p));
}

/* As sched_fork_current() does it. */
static void do_fork(void)
{
	struct proc *c = NULL;
	uint64_t *pml4;
	task_t *t;

	for (int i = 0; i < NPROC; i++)
		if (!procs[i].t)
			c = &procs[i];
	if (!c)
		return;
	pml4 = mm_clone_address_space_with_shared(cur->pml4, cur);
	if (!pml4) {
		CHECK(failed, "fork: no page tables");
		return;
	}
	t = malloc(sizeof(*t));
	memcpy(t, cur, sizeof(*t));
	t->pml4 = pml4;
	t->group_leader = t;
	t->id = (int)(c - procs) + 1;
	if (!mm_regions_clone_ref_of(t, cur)) {
		CHECK(failed, "fork: no region table");
		mm_destroy_address_space(pml4);
		free(t);
		return;
	}
	c->t = t;
	c->pg = malloc(ALL_PAGES * sizeof(*c->pg));
	memcpy(c->pg, me->pg, ALL_PAGES * sizeof(*c->pg));
	c->mapped = me->mapped;
	fail_in = -1;
	check_proc(c);
	if (rnd(2))
		switch_to(c);
}

/* ---- the calls -------------------------------------------------------------------- */
#define CALL(what_, call, a0, a1, a2, a3, a4)                               \
	({                                                                  \
		int64_t r_;                                                 \
		unsigned l_ = nlog++ % 24;                                  \
		logbuf[l_].what = what_;                                    \
		logbuf[l_].a[0] = a0, logbuf[l_].a[1] = a1;                 \
		logbuf[l_].a[2] = a2, logbuf[l_].a[3] = a3;                 \
		logbuf[l_].a[4] = a4, logbuf[l_].ret = 0x9999;              \
		logbuf[l_].pid = cur->id, logbuf[l_].inject = fail_in >= 0; \
		r_ = call;                                                  \
		CHECK(!locked, "still locked");                             \
		logbuf[l_].ret = r_;                                        \
	})

static const uint64_t protv[] = { PROT_READ | PROT_WRITE, PROT_READ | PROT_WRITE,
				  PROT_READ, 0, PROT_READ | PROT_EXEC,
				  PROT_READ | PROT_WRITE | PROT_EXEC };

static int growing; /* many small mappings, and little is given back */

static uint64_t some_len(void)
{
	uint64_t k = rnd(growing ? 80 : 100);

	return (k < 70 ? 1 + rnd(4) : k < 95 ? 1 + rnd(32) : 1 + rnd(700)) * PG;
}

static mmap_region_t *some_region(void)
{
	for (int i = 0; i < 200; i++) {
		mmap_region_t *r = &cur->mmap_regions[rnd(cur->mmap_hwm)];

		if (r->in_use)
			return r;
	}
	return mm_region_first(cur);
}

/* An address in one of the windows, mostly where something is. */
static uint64_t some_place(void)
{
	const mmap_region_t *r = rnd(4) ? some_region() : NULL;
	uint64_t k = rnd(16), va;
	int w = (int)rnd(8) % NWIN;

	if (r) {
		va = r->start + rnd(r->length / PG) * PG;
		if (rnd(3) == 0)
			va = r->start;
		else if (rnd(8) == 0)
			va = mm_region_end(r);
		else if (rnd(8) == 0 && va > 8 * PG)
			va -= rnd(8) * PG;
		return va;
	}
	if (k == 0)
		return TASK_SIZE - rnd(4) * PG;
	if (k == 1)
		return rnd(20) * PG;
	return win[w].base + rnd(win[w].pages) * PG;
}

static const uint64_t absurd[] = {
	TASK_SIZE,	      TASK_SIZE + PG,	    0x800000000000ULL,
	0xffff800000000000ULL, 0xffff880000000000ULL, 0xffffffff80000000ULL,
	0xfffffffffffff000ULL, 0x7fffffffffffULL & ~4095ULL,
};
#define NABSURD (sizeof(absurd) / sizeof(absurd[0]))

/* Does [va, va + len) lie in one window?  (The model sees nothing else.) */
static int in_window(uint64_t va, uint64_t len)
{
	for (int w = 0; w < NWIN; w++)
		if (va - win[w].base < win[w].pages * PG &&
		    len <= win[w].pages * PG - (va - win[w].base))
			return 1;
	return 0;
}

static int meets_guard(uint64_t start, uint64_t end)
{
	return start < STACK_TOP - STACK_SIZE &&
	       end > STACK_TOP - STACK_SIZE - (1ULL << 20);
}

static void do_mmap(void)
{
	uint64_t len = some_len(), prot = protv[rnd(6)], off = 0;
	uint64_t flags, fd = ~0ULL, addr = 0, want, ulen, floor = TOP;
	int64_t want_err = 0, ret;
	enum kind kind = (enum kind)(ANON + (rnd(10) < 5 ? 0 : rnd(4)));
	uint64_t how = rnd(12);

	if (kind == SHARED && !prot)
		prot = PROT_READ;
	switch (kind) {
	case FILEMAP:
		fd = FD_DATA + rnd(2);
		off = rnd(FILE_PAGES + 50) * PG;
		flags = MAP_PRIVATE;
		break;
	case SHARED:
		flags = MAP_SHARED | MAP_ANONYMOUS;
		break;
	case SHM:
		fd = FD_SHM;
		flags = MAP_SHARED;
		len = len > 64 * PG ? 64 * PG : len;
		off = rnd(SHM_PAGES - 64) * PG;
		break;
	default:
		flags = MAP_PRIVATE | MAP_ANONYMOUS;
	}
	if (me->mapped > 60000)
		return;
	ulen = rnd(4) ? len : len - rnd(PG);
	if (how == 1 || how == 2) { /* a wish */
		addr = some_place() + (rnd(2) ? rnd(PG) : 0);
	} else if (how >= 3 && how <= 6) {
		addr = some_place();
		flags |= how == 6 ? MAP_FIXED_NOREPLACE | (rnd(2) ? MAP_FIXED : 0) :
				    MAP_FIXED;
		if (rnd(30) == 0)
			addr += 1 + rnd(PG - 1);
	} else if (how == 7) {
		flags |= MAP_32BIT;
		if (rnd(3) == 0)
			addr = some_place();
	}
	if (rnd(40) == 0)
		addr = absurd[rnd(NABSURD)];
	if (rnd(100) == 0)
		ulen = rnd(2) ? 0 : ~0ULL - rnd(3 * PG);

	/* What must come of it. */
	want = addr;
	if (!ulen) {
		want_err = -EINVAL;
	} else if (ulen > TASK_SIZE) {
		want_err = -ENOMEM;
	} else if (flags & (MAP_FIXED | MAP_FIXED_NOREPLACE)) {
		if (addr >= TASK_SIZE || len > TASK_SIZE - addr)
			want_err = -ENOMEM;
		else if (addr < 0x10000 || (addr & 4095))
			want_err = -EINVAL;
		else if (!in_window(addr, len))
			return;
		else if ((flags & MAP_FIXED_NOREPLACE) && !all_free(me, addr, len))
			want_err = -EEXIST;
	} else {
		want = addr & ~4095ULL;
		if (want && want < 0x10000)
			want = 0x10000;
		if (!want || want >= TASK_SIZE || len > TASK_SIZE - want ||
		    ((flags & MAP_32BIT) && want + len > 1ULL << 31) ||
		    !all_free(me, want, len) || meets_guard(want, want + len)) {
			uint64_t top = CEILING;

			if (flags & MAP_32BIT)
				floor = LOW, top = LOW_CEILING;
			want = model_gap(me, top, floor, len);
			if (!want && floor == TOP)
				return; /* would go where the test is blind */
			if (!want)
				want_err = -ENOMEM;
		} else if (!in_window(want, len)) {
			return;
		}
	}
	ret = CALL("mmap", sys_mmap(addr, ulen, prot, flags, fd, off), addr,
		   ulen, prot, flags, off);
	if (ret == -ENOMEM && failed) {
		/* A fixed one may have made its place already. */
		if ((flags & MAP_FIXED) && !want_err &&
		    mm_range_is_free(cur, addr, addr + len))
			model_unmap(me, addr, len);
		return;
	}
	if (want_err) {
		CHECK(ret == want_err, "mmap: %lld, not %lld", ret, want_err);
		return;
	}
	CHECK(ret == (int64_t)want, "mmap: %llx, not %llx", ret, want);
	model_unmap(me, want, len);
	for (uint64_t o = 0; o < len; o += PG) {
		struct mpage *m = mpage(me, want + o);

		m->kind = kind;
		m->prot = (uint8_t)prot;
		m->fd = (uint8_t)fd;
		m->idx = (uint32_t)((off + o) / PG);
		if (kind == SHARED) {
			CHECK(ncells < MAX_CELLS, "cells");
			m->idx = ncells;
			cells[ncells++] = 0;
		}
	}
	me->mapped += (long)(len / PG);
}

static void do_munmap(void)
{
	uint64_t addr = some_place(), len = growing ? PG : some_len();
	int64_t ret, want = 0;

	if (!growing && rnd(3) == 0) {
		const mmap_region_t *r = some_region();

		if (r->start != STACK_TOP - STACK_SIZE)
			addr = r->start, len = r->length;
	}
	if (rnd(50) == 0)
		addr = absurd[rnd(NABSURD)];
	if (rnd(80) == 0)
		len = rnd(2) ? 0 : ~0ULL - rnd(3 * PG);
	if (rnd(80) == 0)
		addr |= 8;
	if (!addr || !len || (addr & 4095) || addr >= TASK_SIZE ||
	    len > TASK_SIZE - addr)
		want = -EINVAL;
	else if (!in_window(addr, len))
		return;
	else if (all_free(me, addr, len))
		want = -EINVAL;
	ret = CALL("munmap", sys_munmap(addr, len), addr, len, 0, 0, 0);
	if (ret == -ENOMEM && failed)
		return;
	CHECK(ret == want, "munmap: %lld, not %lld", ret, want);
	if (!ret)
		model_unmap(me, addr, len);
}

static void do_mprotect(void)
{
	uint64_t addr = some_place(), len = some_len(), prot = protv[rnd(6)];
	int64_t ret, want = 0;

	if (rnd(50) == 0)
		addr = absurd[rnd(NABSURD)];
	if (rnd(80) == 0)
		len = rnd(2) ? 0 : ~0ULL - rnd(3 * PG);
	if (addr & 4095)
		want = -EINVAL;
	else if (!len)
		want = 0;
	else if (addr >= TASK_SIZE || len > TASK_SIZE - addr)
		want = -ENOMEM;
	else if (!in_window(addr, len))
		return;
	ret = CALL("mprotect", sys_mprotect(addr, len, prot), addr, len, prot, 0,
		   0);
	if (ret == -ENOMEM && failed)
		return;
	CHECK(ret == want, "mprotect: %lld, not %lld", ret, want);
	for (uint64_t o = 0; !ret && o < len; o += PG) {
		struct mpage *m = mpage(me, addr + o);

		if (m->kind)
			m->prot = (uint8_t)prot;
	}
}

static void do_dontneed(void)
{
	uint64_t addr = some_place(), len = some_len();

	if (rnd(50) == 0) {
		int64_t ret;

		addr = absurd[rnd(NABSURD - 1)];
		ret = CALL("madvise", sys_madvise(addr, len, MADV_DONTNEED), addr,
			   len, 0, 0, 0);
		CHECK(ret == -EINVAL, "madvise at %llx", addr);
		return;
	}
	if (!in_window(addr, len))
		return;
	for (uint64_t o = 0; o < len; o += PG)
		if (mpage(me, addr + o)->kind == SHARED)
			return; /* (not lazy: left alone here) */
	CHECK(!CALL("madvise", sys_madvise(addr, len, MADV_DONTNEED), addr, len,
		    MADV_DONTNEED, 0, 0),
	      "madvise");
	for (uint64_t o = 0; o < len; o += PG) {
		struct mpage *m = mpage(me, addr + o);

		if (m->kind == ANON)
			m->dirty = 0;
	}
}

static void do_mremap(void)
{
	static struct mpage moved[2048];
	const mmap_region_t *r = some_region();
	uint64_t rend = mm_region_end(r), rpages = r->length / PG;
	uint64_t first = rnd(3) ? 0 : rnd(rpages);
	uint64_t old = r->start + first * PG;
	uint64_t osz = (rnd(2) ? rpages - first : 1 + rnd(rpages - first)) * PG;
	uint64_t nsz = rnd(3) ? osz + some_len() : some_len();
	uint64_t flags = rnd(4) ? 1 : 0, to = 0, want = old;
	int device = r->device, file = r->file != NULL;
	int inside = old + osz == rend, want_err = 0, moves = 0;
	struct mpage first_page = *mpage(me, old);
	int64_t ret;

	if (first_page.kind == SHARED || osz > 1024 * PG || nsz > 2048 * PG ||
	    me->mapped > 60000)
		return;
	if (flags && rnd(4) == 0)
		flags |= 2, to = some_place();
	if (flags && rnd(6) == 0)
		flags |= 4;
	if (rnd(40) == 0)
		to = absurd[rnd(NABSURD)];
	if (rnd(60) == 0) {
		uint64_t bad = absurd[rnd(NABSURD - 1)];

		ret = CALL("mremap", sys_mremap(bad, PG, 2 * PG, 1, 0), bad, PG,
			   2 * PG, 1, 0);
		CHECK(ret == -EFAULT, "mremap from %llx", bad);
		return;
	}

	if (device) {
		want_err = -EINVAL;
	} else if ((flags & 4) && file) {
		want_err = -EINVAL;
	} else if (!(flags & 2) && nsz <= osz) {
		want = old;
	} else if (!(flags & 2) && inside && nsz <= TASK_SIZE - old &&
		   all_free(me, rend, nsz - osz) &&
		   !meets_guard(rend, old + nsz)) {
		if (!in_window(old, nsz))
			return;
		want = old;
	} else if (!(flags & 1)) {
		want_err = -ENOMEM;
	} else if (flags & 2) {
		want = to;
		moves = 1;
		if ((to & 4095) || to < 0x10000 || to >= TASK_SIZE ||
		    nsz > TASK_SIZE - to || (to < old + osz && old < to + nsz))
			want_err = -EINVAL;
		else if (!in_window(to, nsz))
			return;
	} else {
		moves = 1;
		want = model_gap(me, CEILING, TOP, nsz);
		if (!want)
			return;
	}
	ret = CALL("mremap", sys_mremap(old, osz, nsz, flags, to), old, osz, nsz,
		   flags, to);
	if (ret == -ENOMEM && failed) {
		if ((flags & 2) && !want_err &&
		    mm_range_is_free(cur, to, to + nsz))
			model_unmap(me, to, nsz);
		return;
	}
	if (want_err) {
		CHECK(ret == want_err, "mremap: %lld, not %d", ret, want_err);
		return;
	}
	CHECK(ret == (int64_t)want, "mremap: %llx, not %llx", ret, want);
	if (!moves && nsz <= osz) {
		model_unmap(me, old + nsz, osz - nsz);
		return;
	}
	for (uint64_t i = 0; i < nsz / PG; i++) {
		moved[i] = first_page;
		moved[i].dirty = 0;
		moved[i].idx = first_page.idx + (uint32_t)i;
		if (i < osz / PG)
			moved[i] = *mpage(me, old + i * PG);
	}
	if (moves) {
		model_unmap(me, want, nsz);
		if (flags & 4)
			for (uint64_t o = 0; o < osz && o < nsz; o += PG)
				mpage(me, old + o)->dirty = 0;
		else
			model_unmap(me, old, osz);
	} else {
		me->mapped -= (long)(osz / PG);
	}
	for (uint64_t i = 0; i < nsz / PG; i++)
		*mpage(me, want + i * PG) = moved[i];
	me->mapped += (long)(nsz / PG);
}

static void do_brk(void)
{
	uint64_t was = cur->brk, to = was, from, end;
	int64_t ret, want;

	switch (rnd(6)) {
	case 0:
		to = was - rnd(100 * PG);
		break;
	case 1:
		to = HEAP + rnd(30000 * PG);
		break;
	case 2:
		to = rnd(3) ? HEAP - 1 - rnd(1000) : 0;
		break;
	case 3:
		if (rnd(4) == 0) {
			to = absurd[rnd(NABSURD)];
			break;
		} /* fallthrough */
	default:
		to = was + rnd(20 * PG);
	}
	want = (int64_t)to;
	from = PAGE_ALIGN(was);
	end = PAGE_ALIGN(to);
	if (to < HEAP || to > TASK_SIZE - PG)
		want = (int64_t)was;
	else if (end > from && !all_free(me, from, end - from + PG))
		want = (int64_t)was;
	ret = CALL("brk", sys_brk(to), to, was, 0, 0, 0);
	if (failed && ret == (int64_t)was)
		return;
	CHECK(ret == want, "brk: %llx, not %llx", ret, want);
	CHECK(cur->brk == (uint64_t)want, "brk kept");
	if (want != (int64_t)to)
		return;
	if (end < from)
		model_unmap(me, end, from - end);
	for (; from < end; from += PG) {
		struct mpage *m = mpage(me, from);

		m->kind = ANON;
		m->prot = PROT_READ | PROT_WRITE;
		me->mapped++;
	}
}

static void do_touch(void)
{
	uint64_t va = some_place();
	int write = rnd(2);

	for (uint64_t n = 1 + rnd(12); n--; va += PG)
		if (in_window(va, PG))
			touch(va, write);
}

static void step(void)
{
	uint64_t k = rnd(1000);

	failed = 0;
	fail_in = rnd(8) ? -1 : (int)rnd(4);
	if (k < 330)
		do_mmap();
	else if (k < 330 + 120 + (me->mapped > 50000 ? 200 : 0))
		do_munmap();
	else if (k < 560)
		do_mprotect();
	else if (k < 600)
		do_dontneed();
	else if (k < 680)
		do_mremap();
	else if (k < 740)
		do_brk();
	else if (k < 997)
		do_touch();
	else
		do_fork();
	fail_in = -1;
	failed = 0;
	if (rnd(300) == 0) {
		int alive = 0, i;

		for (i = 0; i < NPROC; i++)
			alive += procs[i].t != NULL;
		i = (int)rnd(NPROC);
		if (!procs[i].t)
			return;
		if (alive > 2 && rnd(3) == 0 && &procs[i] != me)
			end(&procs[i]);
		else
			switch_to(&procs[i]);
	}
}

static void test_random(unsigned long steps)
{
	unsigned long most = 0;

	start(&procs[0]);
	for (unsigned long i = 0; i < steps; i++) {
		growing = i / 25000 % 2 == 0;
		step();
		if (i % 97 == 0)
			check_proc(me);
		if (cur->mmap_hwm > most)
			most = cur->mmap_hwm;
	}
	for (int i = 0; i < NPROC; i++)
		if (procs[i].t && &procs[i] != me)
			end(&procs[i]);
	end(me);
	me = NULL;
	printf("random: %lu calls, up to %lu mappings\n", steps, most);
}

/* ---- the search for a place, by itself ------------------------------------------- */
static void test_gap(void)
{
	enum { PAGES = 600 };
	static uint8_t map[PAGES];
	const uint64_t base = 0x100000;
	task_t *t = calloc(1, sizeof(*t));

	mm_regions_init(t);
	for (int i = 0; i < 300000; i++) {
		uint64_t at = rnd(PAGES), n = 1 + rnd(rnd(8) ? 4 : 60);
		mmap_region_t *r = mm_region_from(t, base + at * PG);
		uint64_t len, lo, hi, want = 0, run = 0, got;

		if (r && r->start <= base + at * PG) {
			memset(map + (r->start - base) / PG, 0, r->length / PG);
			mm_region_remove(t, r);
		} else if (at + n <= PAGES &&
			   mm_range_is_free(t, base + at * PG,
					    base + (at + n) * PG)) {
			r = mm_alloc_mmap_region(t);
			r->start = base + at * PG;
			r->length = n * PG;
			/* A copy of a record knows things already. */
			r->t_lo = r->start;
			r->t_hi = r->start + r->length;
			r->t_height = 1;
			mm_region_insert(t, r);
			memset(map + at, 1, n);
		}
		if (i % 64 == 0)
			check_tree(t);
		len = 1 + rnd(rnd(4) ? 6 : 80);
		lo = rnd(3) ? 0 : rnd(PAGES);
		hi = rnd(3) ? PAGES : rnd(PAGES + 1);
		for (uint64_t k = hi; k-- > lo && !want;) {
			run = map[k] ? 0 : run + 1;
			if (run == len)
				want = base + k * PG;
		}
		got = mm_region_gap_below(t, base + hi * PG, base + lo * PG,
					  len * PG);
		CHECK(got == want, "gap: %llx, not %llx (%llu pages in %llu-%llu)",
		      got, want, len, lo, hi);
	}
	CHECK(!mm_region_gap_below(t, base + PAGES * PG, base, ~0ULL) &&
		      !mm_region_gap_below(t, base, base + PG, PG) &&
		      !mm_region_gap_below(t, 0, 0, PG),
	      "gap: absurd questions");
	kfree(t->mmap_regions);
	free(t);
}

/* A library, and a scratch area mapped and given back for every frame of an
 * hour: always the same place, never on the library.  Then fifty that stay. */
static void test_frames(void)
{
	const uint64_t lib = 0x7f0000000000ULL, lib_size = 64ULL << 20;
	const uint64_t top = lib + (200ULL << 20), size = 0x641000;
	task_t *t = calloc(1, sizeof(*t));
	mmap_region_t *r;

	mm_regions_init(t);
	r = mm_alloc_mmap_region(t);
	r->start = lib;
	r->length = lib_size;
	mm_region_insert(t, r);
	for (int i = 0; i < 200000; i++) {
		uint64_t a = mm_region_gap_below(t, top, USER_ADDR_MIN, size);

		CHECK(a == top - size, "frame %d: %llx", i, a);
		r = mm_alloc_mmap_region(t);
		r->start = a;
		r->length = size;
		mm_region_insert(t, r);
		mm_region_remove(t, r);
	}
	for (int i = 0; i < 50; i++) {
		uint64_t a = mm_region_gap_below(t, top, USER_ADDR_MIN, size);

		CHECK(a && mm_range_is_free(t, a, a + size) &&
			      (a + size <= lib || a >= lib + lib_size),
		      "live %d: %llx", i, a);
		r = mm_alloc_mmap_region(t);
		r->start = a;
		r->length = size;
		mm_region_insert(t, r);
	}
	check_tree(t);
	kfree(t->mmap_regions);
	free(t);
}

/* ---- as many mappings as there can be ---------------------------------------------- */
static double now(void)
{
	struct host_timespec ts;

	clock_gettime(1, &ts);
	return (double)ts.s * 1e9 + (double)ts.ns;
}

static void test_many(void)
{
	double t0, few = 0, many = 0;
	unsigned n = 0;
	int64_t ret, a, b;

	start(&procs[0]);
	quiet = 1;
	for (;;) {
		if (n == 100)
			t0 = now();
		if (n == 60000)
			t0 = now();
		/* Neighbours that differ stay two. */
		ret = sys_mmap(0, PG, n & 1 ? PROT_READ : PROT_READ | PROT_WRITE,
			       MAP_PRIVATE | MAP_ANONYMOUS, ~0ULL, 0);
		if (ret < 0)
			break;
		n++;
		if (n == 1100)
			few = (now() - t0) / 1000;
		if (n == 61000)
			many = (now() - t0) / 1000;
	}
	CHECK(ret == -ENOMEM && n == TASK_MAX_MMAP - 1, "%u mappings, then %lld",
	      n, ret);
	check_tree(cur);
	/* Full: what needs a record more is refused and changes nothing. */
	CHECK(sys_munmap(STACK_TOP - PG * 9, PG) == -ENOMEM, "munmap, full");
	CHECK(sys_mprotect(STACK_TOP - PG * 9, PG, PROT_READ) == -ENOMEM,
	      "mprotect, full");
	CHECK(sys_mprotect(STACK_TOP - PG * 9, 9 * PG, PROT_READ) == -ENOMEM,
	      "mprotect at the end, full");
	CHECK(sys_brk(cur->brk + PG) == (int64_t)cur->brk, "brk, full");
	check_tree(cur);
	/* One record left: enough for the first of two cuts, not for both. */
	CHECK(!sys_munmap(CEILING - PG, PG), "munmap of one");
	CHECK(sys_mprotect(STACK_TOP - PG * 9, PG, PROT_READ) == -ENOMEM,
	      "mprotect, one left");
	CHECK(mm_find_mmap_region(cur, STACK_TOP - PG * 9)->length ==
			      STACK_SIZE &&
		      mm_find_mmap_region(cur, STACK_TOP - PG * 9)->prot ==
			      (PROT_READ | PROT_WRITE),
	      "mprotect, one left: the stack changed");
	CHECK(sys_mmap(0, PG, PROT_READ | PROT_WRITE,
		       MAP_PRIVATE | MAP_ANONYMOUS, ~0ULL, 0) == CEILING - PG,
	      "mmap of the last one");
	check_tree(cur);
	/* Changing a whole one and giving one back still work, and what is
	 * alike becomes one. */
	a = CEILING - PG;
	CHECK(!sys_mprotect((uint64_t)a - 3 * PG, 3 * PG, PROT_READ), "mprotect");
	b = sys_mmap(0, 2 * PG, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, ~0ULL, 0);
	CHECK(b > 0 && b < a, "mmap after a merge: %lld", b);
	CHECK(!sys_munmap(TOP, STACK_TOP - STACK_SIZE - TOP), "munmap of all");
	CHECK(cur->mmap_tree.bytes == STACK_SIZE, "all given back");
	/* A free address asked for is what comes back, but not one in the range
	 * kept clear below the stack. */
	b = STACK_TOP - STACK_SIZE - LAYOUT_GUARD;
	for (a = b - PG; a <= b + (int64_t)LAYOUT_GUARD - PG; a += PG) {
		ret = sys_mmap((uint64_t)a, PG, PROT_READ,
			       MAP_PRIVATE | MAP_ANONYMOUS, ~0ULL, 0);
		CHECK(ret == (a < b ? a : CEILING - PG), "hint %llx: %llx", a,
		      ret);
		CHECK(!sys_munmap((uint64_t)ret, PG), "munmap of the hint");
	}
	/* Nor does a mapping grow into it. */
	ret = sys_mmap((uint64_t)b - PG, PG, PROT_READ,
		       MAP_PRIVATE | MAP_ANONYMOUS, ~0ULL, 0);
	CHECK(ret == b - PG, "below the guard: %llx", ret);
	CHECK(sys_mremap((uint64_t)ret, PG, 2 * PG, 0, 0) == -ENOMEM,
	      "grown into the guard");
	CHECK(sys_mremap((uint64_t)ret, PG, LAYOUT_GUARD + PG, 0, 0) == -ENOMEM,
	      "grown through the guard");
	CHECK(!sys_munmap((uint64_t)ret, PG), "munmap below the guard");
	CHECK(!mm_region_gap_below(cur, CEILING, USER_ADDR_MIN, 0),
	      "a gap of no length");
	check_tree(cur);
	quiet = 0;
	end(&procs[0]);
	printf("many: %u mappings; mmap %.0f ns with a hundred, %.0f ns with sixty thousand\n",
	       n, few, many);
}

/* ---- exec ------------------------------------------------------------------------------ */
struct seg {
	uint32_t flags;
	uint64_t vaddr, filesz, memsz, align;
};
static uint8_t image_bytes[3][1 << 17];

/* A program file: every byte of a segment is a function of its address. */
static uint8_t seg_byte(uint64_t vaddr)
{
	return (uint8_t)(vaddr * 7 + (vaddr >> 12) + 1);
}
static void make_image(struct image *im, int which, uint16_t type,
		       const struct seg *s, int nseg, const char *interp)
{
	uint8_t *b = image_bytes[which];
	Elf64_Ehdr *eh = (Elf64_Ehdr *)b;
	Elf64_Phdr *ph = (Elf64_Phdr *)(b + sizeof(*eh));
	uint64_t at = 4096;

	memset(b, 0, sizeof(image_bytes[0]));
	memcpy(eh->e_ident, "\177ELF\2\1\1", 7);
	eh->e_type = type;
	eh->e_machine = 62;
	eh->e_version = 1;
	eh->e_ehsize = sizeof(*eh);
	eh->e_phoff = sizeof(*eh);
	eh->e_phentsize = sizeof(*ph);
	eh->e_entry = s[0].vaddr + 0x800;
	if (interp) {
		size_t n = 0;

		while (interp[n])
			n++;
		ph->p_type = PT_INTERP;
		ph->p_offset = 0x800;
		ph->p_filesz = ph->p_memsz = n + 1;
		memcpy(b + 0x800, interp, n + 1);
		ph++;
	}
	for (int i = 0; i < nseg; i++, ph++) {
		at = ((at + 4095) & ~4095ULL) + (s[i].vaddr & 4095);
		ph->p_type = PT_LOAD;
		ph->p_flags = s[i].flags;
		ph->p_offset = at;
		ph->p_vaddr = ph->p_paddr = s[i].vaddr;
		ph->p_filesz = s[i].filesz;
		ph->p_memsz = s[i].memsz;
		ph->p_align = s[i].align;
		for (uint64_t k = 0; k < s[i].filesz; k++)
			b[at + k] = seg_byte(s[i].vaddr + k);
		at += s[i].filesz;
	}
	eh->e_phnum = (uint16_t)(ph - (Elf64_Phdr *)(b + sizeof(*eh)));
	im->bytes = b;
	im->size = at;
	memset(im->cache, 0, sizeof(im->cache));
}
static void drop_image(struct image *im)
{
	for (int i = 0; i < 64; i++)
		if (im->cache[i])
			mm_put_page(im->cache[i]);
	memset(im->cache, 0, sizeof(im->cache));
}

static struct image prog, loader;
static vfs_file_t prog_file, loader_file;

int vfs_open(const char *path, int flags, vfs_file_t **out)
{
	(void)flags;
	CHECK(!strcmp(path, "/lib/ld"), "opens %s", path);
	if (alloc_fails())
		return ST_NOT_FOUND;
	loader_file.refcount++;
	*out = &loader_file;
	return ST_OK;
}

/* All segments lie at `bias' as they should. */
static void check_image(const struct seg *s, int nseg, uint64_t bias,
			const vfs_file_t *f)
{
	for (int i = 0; i < nseg; i++) {
		uint64_t end = (s[i].vaddr + s[i].memsz + 4095) & ~4095ULL;
		uint64_t prot = ((s[i].flags & PF_R) ? PROT_READ : 0) |
				((s[i].flags & PF_W) ? PROT_WRITE : 0) |
				((s[i].flags & PF_X) ? PROT_EXEC : 0);

		for (uint64_t va = s[i].vaddr & ~4095ULL; va < end; va += PG) {
			mmap_region_t *r = mm_find_mmap_region(cur, bias + va);
			uint64_t *w, first = va, stop = va + PG;
			int has_file = va < s[i].vaddr + s[i].filesz;

			CHECK(r && r->prot == prot, "%llx has no record", va);
			CHECK(r->file == (has_file ? f : NULL),
			      "%llx: wrong file", va);
			w = access_at(bias + va, 0);
			CHECK(w, "%llx cannot be read", va);
			CHECK(!!access_at(bias + va, 1) == !!(prot & PROT_WRITE),
			      "%llx: writing", va);
			w = access_at(bias + va, 0);
			if (first < s[i].vaddr)
				first = s[i].vaddr;
			if (stop > s[i].vaddr + s[i].memsz)
				stop = s[i].vaddr + s[i].memsz;
			for (uint64_t a = first; a < stop; a++) {
				uint8_t is = ((uint8_t *)w)[a & 4095];
				uint8_t want = a < s[i].vaddr + s[i].filesz ?
						       seg_byte(a) :
						       0;

				CHECK(is == want, "%llx: %x, not %x", a, is, want);
			}
		}
	}
}

static uint64_t word_at(uint64_t va)
{
	uint64_t *w = access_at(va, 0);

	CHECK(w, "%llx cannot be read", va);
	return *(uint64_t *)((uint8_t *)w + (va & 4095));
}

/* One exec, and everything that must hold for the process it makes. */
static void exec_once(const struct seg *ps, int np, int dyn, int with_loader,
		      const struct seg *ls, int nl, uint64_t limit,
		      uint32_t persona, struct user_layout *seen)
{
	static char a0[] = "prog", a1[] = "an argument", e0[] = "HOME=/root";
	char *const argv[] = { a0, a1, NULL }, *const envp[] = { e0, NULL };
	uint64_t sp = 0, entry, aux, bias, lbias = 0, low, prog_end, kinds = 0;
	const mmap_region_t *r;
	uint64_t at_base = 0, at_entry = 0, at_vdso = 0, at_phdr = 0;
	uint64_t draws = fake_random;
	uint64_t *old = cur->pml4;
	uint32_t old_slots = cur->mmap_hwm;
	uint64_t old_bytes = cur->mmap_tree.bytes;

	cur->rlim[RLIMIT_STACK].rlim_cur = limit;
	prog_file.refcount++;
	entry = CALL("exec",
		     (int64_t)elf_exec_replace_file(&prog_file, argv, envp, &sp,
						    NULL, persona),
		     limit, persona, 0, 0, 0);
	if (!entry) {
		CHECK(failed, "exec fails");
		CHECK(cur->pml4 == old && cur->mmap_hwm == old_slots &&
			      cur->mmap_tree.bytes == old_bytes,
		      "a failed exec changes the process");
		check_tree(cur);
		return;
	}
	fail_in = -1;
	check_tree(cur);
	if (cur->signals.pending.sig[0] >> 8 & 1) {
		CHECK(failed, "killed");
		cur->signals.pending.sig[0] = 0;
		return;
	}
	CHECK(fake_random == draws + 1, "%llu draws", fake_random - draws);
	CHECK(cur->personality == persona, "personality");

	/* The stack: argc, argv, envp, the auxiliary vector. */
	CHECK(!(sp & 15) && cur->image.start_stack == sp, "sp %llx", sp);
	CHECK(word_at(sp) == 2, "argc");
	CHECK(word_at(sp + 24) == 0 && word_at(sp + 40) == 0, "argv, envp");
	CHECK(word_at(sp + 8) == cur->image.arg_start, "argv[0]");
	CHECK(word_at(sp + 32) == cur->image.env_start, "envp[0]");
	aux = sp + 48;
	CHECK(cur->auxv_addr == aux, "auxv");
	for (uint64_t i = 0; i < 40; i++) {
		uint64_t id = word_at(aux + i * 16), v = word_at(aux + i * 16 + 8);

		if (id < 64)
			kinds |= 1ULL << id;
		if (id == 7)
			at_base = v;
		if (id == 9)
			at_entry = v;
		if (id == 33)
			at_vdso = v;
		if (id == 3)
			at_phdr = v;
		if (!id) {
			CHECK(cur->auxv_len == (i + 1) * 16, "auxv length");
			break;
		}
	}
	CHECK(kinds & (1 << 25), "no random bytes");
	bias = at_entry - (ps[0].vaddr + 0x800);
	CHECK(at_phdr && !(bias & (ps[0].align - 1)), "alignment of the program");
	if (!dyn)
		CHECK(bias == 0, "a fixed program at %llx", bias);
	check_image(ps, np, bias, &prog_file);
	if (with_loader) {
		lbias = entry - (ls[0].vaddr + 0x800);
		CHECK(at_base == lbias, "AT_BASE");
		check_image(ls, nl, lbias, &loader_file);
	} else {
		CHECK(entry == at_entry, "entry");
	}

	/* The stack is one record of the size of its limit, all of it can be
	 * used, and nothing is below. */
	low = cur->user_stack_top - cur->user_stack_size;
	r = mm_find_mmap_region(cur, sp);
	CHECK(r && r->start == low && r->length == cur->user_stack_size,
	      "the stack's record");
	CHECK(cur->user_stack_size ==
		      layout_stack_size(limit, limit == RLIM64_INFINITY),
	      "stack size");
	CHECK(access_at(low, 1) && access_at(low + 5 * PG, 1), "deep stack");
	CHECK(!access_at(low - 1, 1), "no guard");
	CHECK(mm_range_is_free(cur, low - LAYOUT_GUARD, low), "guard");
	CHECK(at_vdso == cur->mmap_ceiling + LAYOUT_GUARD +
				 (at_vdso - cur->mmap_ceiling - LAYOUT_GUARD) &&
		      mm_find_mmap_region(cur, at_vdso) &&
		      mm_find_mmap_region(cur, at_vdso - PG),
	      "vdso");
	CHECK(word_at(cur->fs_base) == cur->fs_base &&
		      word_at(cur->fs_base + 0x28) &&
		      !(word_at(cur->fs_base + 0x28) & 0xff),
	      "the first thread block");

	/* The heap works and is where it should. */
	prog_end = (bias + ps[np - 1].vaddr + ps[np - 1].memsz + 4095) & ~4095ULL;
	CHECK(cur->brk == cur->brk_start && !(cur->brk & 4095), "brk");
	if (dyn && !with_loader)
		CHECK(cur->brk >= LAYOUT_PIE_BASE &&
			      prog_end <= cur->mmap_ceiling,
		      "brk of a program in mmap's area");
	else
		CHECK(cur->brk >= prog_end &&
			      cur->brk - prog_end < LAYOUT_GB &&
			      (!(persona & ADDR_NO_RANDOMIZE) ||
			       cur->brk == prog_end),
		      "brk %llx, program end %llx", cur->brk, prog_end);
	low = cur->brk;
	CHECK(sys_brk(low + 3 * PG) == (int64_t)(low + 3 * PG) &&
		      access_at(low + 2 * PG, 1) && !access_at(low + 3 * PG, 0),
	      "heap");
	{
		int64_t a = sys_mmap(0, 5 * PG, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS,
				     ~0ULL, 0);

		CHECK(a > 0 && (uint64_t)a + 5 * PG <= cur->mmap_ceiling &&
			      cur->mmap_ceiling - (uint64_t)a < 32 << 20,
		      "mmap after exec: %llx", a);
	}
	check_tree(cur);
	seen->stack_top = sp;
	seen->mmap_ceiling = with_loader ? lbias : bias;
	seen->pie_base = bias;
	seen->vdso = at_vdso;
	seen->heap_offset = cur->brk_start - prog_end;
}

#ifndef EXECS
#define EXECS 3000
#endif
static void test_exec(void)
{
	/* As the linkers make them: text, constants, data that begins in the
	 * middle of a page and ends in one, a large BSS; one with a segment
	 * that is all BSS; one whose data shares its first page's addresses
	 * with nothing; and a 2 MB alignment. */
	static const struct seg usual[] = {
		{ PF_R, 0, 0x1234, 0x1234, 4096 },
		{ PF_R | PF_X, 0x2000, 0x3456, 0x3456, 4096 },
		{ PF_R, 0x6000, 0x1800, 0x1800, 4096 },
		{ PF_R | PF_W, 0x8d10, 0x1500, 0x19000, 4096 },
	};
	static const struct seg bss[] = {
		{ PF_R | PF_X, 0, 0x2100, 0x2100, 4096 },
		{ PF_R | PF_W, 0x3e00, 0x200, 0x200, 4096 },
		{ PF_R | PF_W, 0x4000, 0, 0x8800, 4096 },
	};
	static const struct seg big[] = {
		{ PF_R | PF_X, 0, 0x2100, 0x2100, 1 << 21 },
		{ PF_R | PF_W, 0x200c00, 0x900, 0x2000, 1 << 21 },
	};
	static const struct seg fixed[] = {
		{ PF_R | PF_X, 0x400000, 0x2100, 0x2100, 4096 },
		{ PF_R | PF_W, 0x403c00, 0x900, 0x2000, 4096 },
	};
	static const struct seg bad[] = {
		{ PF_R | PF_X, TASK_SIZE - 0x2000, 0x1000, 0x3000, 4096 },
	};
	static const struct {
		const struct seg *s;
		int n, dyn;
	} progs[] = {
		{ usual, 4, 1 }, { bss, 3, 1 }, { big, 2, 1 }, { fixed, 2, 0 },
	};
	static const uint64_t limits[] = { 8 << 20,   0,	   RLIM64_INFINITY,
					   1ULL << 40, 100 << 20, (8 << 20) + 5 };
	struct user_layout was, is;
	int ran = 0;

	start(&procs[0]);
	prog_file.fs_private = &prog;
	loader_file.fs_private = &loader;
	make_image(&loader, 1, ET_DYN, usual, 4, NULL);
	for (int i = 0; i < EXECS; i++) {
		int which = i % 4, ld = (i / 4) % 2, varies = 0;
		uint32_t persona = i % 5 == 0 ? ADDR_NO_RANDOMIZE : 0;

		quiet = 1;
		drop_image(&prog);
		make_image(&prog, 0, progs[which].dyn ? ET_DYN : ET_EXEC,
			   progs[which].s, progs[which].n, ld ? "/lib/ld" : NULL);
		memset(&was, 0, sizeof(was));
		memset(&is, 0, sizeof(is));
		failed = 0;
		fail_in = i % 3 == 2 ? (int)rnd(900) : -1;
		exec_once(progs[which].s, progs[which].n, progs[which].dyn, ld,
			  usual, 4, limits[i % 6], persona, &was);
		fail_in = -1;
		failed = 0;
		exec_once(progs[which].s, progs[which].n, progs[which].dyn, ld,
			  usual, 4, limits[i % 6], persona, &is);
		if (!was.vdso)
			continue;
		ran++;
		varies = (was.stack_top != is.stack_top) +
			 (was.mmap_ceiling != is.mmap_ceiling) +
			 (was.pie_base != is.pie_base) + (was.vdso != is.vdso) +
			 (was.heap_offset != is.heap_offset);
		CHECK(varies == (persona ? 0 :
				 progs[which].dyn ? 5 :
				 ld		  ? 4 :
						    3),
		      "program %d: %d parts vary", which, varies);
	}
	CHECK(ran > EXECS / 3 * 2, "a failing allocation is never survived: %d", ran);

	/* One that would lie past the end is refused, the process goes on. */
	drop_image(&prog);
	make_image(&prog, 0, ET_EXEC, bad, 1, NULL);
	{
		static char a0[] = "x";
		char *const av[] = { a0, NULL }, *const ev[] = { NULL };
		uint64_t sp, *old = cur->pml4;

		prog_file.refcount++;
		CHECK(!elf_exec_replace_file(&prog_file, av, ev, &sp, NULL, 0) &&
			      cur->pml4 == old,
		      "a program past the end runs");
	}
	quiet = 0;
	{
		task_t *t = cur;
		uint64_t *pml4 = t->pml4;

		mm_regions_free(t);
		mm_close_deferred(t);
		leave(&procs[0]);
		mm_destroy_address_space(pml4);
		free(t);
		free(procs[0].pg);
		memset(&procs[0], 0, sizeof(procs[0]));
	}
	drop_image(&prog);
	drop_image(&loader);
	CHECK(prog_file.refcount == 0 && loader_file.refcount == 0,
	      "files left open: %d, %d", prog_file.refcount,
	      loader_file.refcount);
	printf("exec: %d pairs\n", ran);
}

void test_mm_start(uint64_t kernel_pml4, uint64_t pool, uint64_t pages);

#ifndef TEST_CPUS
int main(int argc, char **argv)
{
	unsigned long steps = argc > 1 ? (unsigned long)atoi(argv[1]) : 200000;
	uint64_t kernel;

	if (argc > 2)
		seed = (uint64_t)atoi(argv[2]);
	CHECK(mmap((void *)ARENA, ARENA_PAGES * 4096UL, 3, 0x4000 | 0x100022, -1,
		   0) == (void *)ARENA,
	      "no memory at %llx", ARENA);
	for (unsigned i = 0; i < ARENA_PAGES; i++)
		stack_[nfree++] = ARENA_PAGES - 1 - i;
	kernel = mm_allocate_physical_page();
	test_mm_start(kernel, ARENA, ARENA_PAGES);
	test_cr3 = kernel;
	cells = mmap(NULL, MAX_CELLS * 8UL, 3, 0x4022, -1, 0);
	for (int i = 0; i < NFD; i++) {
		files[i].refcount = 1;
		files[i].flags = 2;
	}
	shm.size = SHM_PAGES * PG;
	shm.npages = SHM_PAGES;
	for (unsigned i = 0; i < SHM_PAGES; i++)
		shm_val[i] = file_word(FD_SHM, i);

	test_gap();
	test_frames();
	test_exec();
	test_many();
	test_random(steps);

	for (int f = 0; f < NFD; f++)
		for (unsigned i = 0; i < FILE_PAGES; i++)
			if (cached[f][i])
				mm_free_physical_page(cached[f][i]);
	for (unsigned i = 0; i < SHM_PAGES; i++)
		if (shm_phys[i])
			mm_free_physical_page(shm_phys[i]);
	CHECK(live_pages == 1, "%ld pages lost", live_pages - 1);
	CHECK(live_allocs == 0, "%ld allocations lost", live_allocs);
	for (int i = 0; i < NFD; i++)
		CHECK(files[i].refcount == 1, "file %d: %d references", i,
		      files[i].refcount);
	printf("mm-regions: %llu checks, 0 failed\n", checks);
	return 0;
}
#endif

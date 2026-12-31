/*
 * LikeOS - ext4 host tests: the fake kernel under the real driver
 *
 * Built like the kernel (freestanding, the kernel's headers), so the
 * driver's sources and the page, inode and name caches run unchanged:
 *
 *   - memory: kalloc() is the C library's malloc (filled with 0xA5, as
 *     the kernel's heap gives no zeroed memory either); a "physical page"
 *     is an aligned block whose direct-map address is itself, with its
 *     reference count kept behind it;
 *   - tasks: every thread that calls in is a task_t of its own; a task
 *     that parks on a wait channel spins (yielding) until a wake claims it
 *     BLOCKED -> READY, as the scheduler's wake does;
 *   - spinlocks are the kernel's own, in SMP mode (real compare-and-swap);
 *     the "cli" of spin_lock_irqsave is left out (prelude.h);
 *   - the device is a legacy block device whose read, write and flush go
 *     to the test program (host_dev_*), which keeps the image file;
 *   - a mount is set up and taken down the way kernel/fs/mount.c does it.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <kernel/fs/ext4/ext4_int.h>
#include <kernel/ke/uaccess.h>
#include <kernel/fs/sysfs.h>
#include <kernel/fs/pseudofs.h>
#include "kglue.h"

/* The build machine's C library (not visible through the kernel headers). */
extern void *malloc(unsigned long n);
extern void free(void *p);
extern int posix_memalign(void **p, unsigned long align, unsigned long n);
extern int vsnprintf(char *s, unsigned long n, const char *fmt,
		     __builtin_va_list ap);

extern const vfs_fstype_t ext4_fstype;

/* ---- globals the sources refer to ----------------------------------------- */

uint64_t g_direct_map_bytes = ~0ull;
/* The direct map lies at its fixed place here. */
__asm__(".globl __physmap_base\n"
	".set __physmap_base, 0xFFFF880000000000");
vfs_superblock_t *g_root_sb;
volatile uint32_t g_smp_up_mode;

static long s_warnings;
static int s_capable = 1;

static char *kg_strstr(const char *h, const char *n)
{
	for (; *h; h++) {
		const char *a = h, *b = n;

		while (*a && *b && *a == *b)
			a++, b++;
		if (!*b)
			return (char *)h;
	}
	return NULL;
}

/* kg_mark_allocs: the allocation count when a message is logged. */
static const char *s_mark_msg;
static long s_mark_at = -1;

void kg_mark_allocs(const char *msg)
{
	s_mark_at = -1;
	s_mark_msg = msg;
}

long kg_marked_allocs(void)
{
	return s_mark_at;
}

static long s_alloc_n;

int kprintf(const char *fmt, ...)
{
	char line[1024];
	__builtin_va_list ap;
	int n;

	__builtin_va_start(ap, fmt);
	n = vsnprintf(line, sizeof(line), fmt, ap);
	__builtin_va_end(ap);
	if (kg_strstr(line, "WARNING:") || kg_strstr(line, "BUG:"))
		__atomic_add_fetch(&s_warnings, 1, __ATOMIC_SEQ_CST);
	if (s_mark_msg && s_mark_at < 0 && kg_strstr(line, s_mark_msg))
		s_mark_at = __atomic_load_n(&s_alloc_n, __ATOMIC_SEQ_CST);
	host_log(line);
	return n;
}

int ksnprintf(char *buf, size_t n, const char *fmt, ...)
{
	__builtin_va_list ap;
	int r;

	__builtin_va_start(ap, fmt);
	r = vsnprintf(buf, n, fmt, ap);
	__builtin_va_end(ap);
	return r;
}

long pfs_printf(char *buf, long cap, long pos, const char *fmt, ...)
{
	__builtin_va_list ap;
	int r;

	if (pos >= cap)
		return pos;
	__builtin_va_start(ap, fmt);
	r = vsnprintf(buf + pos, (unsigned long)(cap - pos), fmt, ap);
	__builtin_va_end(ap);
	if (r < 0)
		return pos;
	return pos + r < cap ? pos + r : cap - 1;
}

int kstrcmp(const char *a, const char *b)
{
	while (*a && *a == *b)
		a++, b++;
	return (unsigned char)*a - (unsigned char)*b;
}

void spin_report_stall(spinlock_t *lock)
{
	(void)lock;
	kprintf("kglue: spinlock held for a long time\n");
}

void bug_report_atomic_sleep(const char *file, int line, const char *func)
{
	kprintf("BUG: sleeping function called from invalid context at %s:%d %s()\n",
		file, line, func);
}

/* ---- memory ------------------------------------------------------------- */

/* Allocation failures on purpose, during the requests of kg_ioctl: counted
 * from kg_fail_alloc on, the allocation numbered `at' fails, or every one
 * from it on (-1: none fails, -2: not counted). */
static long s_alloc_at = -2, s_alloc_failed;
static long s_alloc_want = -2; /* armed by the next kg_ioctl's request */
static int s_alloc_from_on;
/* Something to run at an allocation of a request (kg_alloc_hook). */
static long s_hook_at = -1;
static void (*s_hook_fn)(void *);
static void *s_hook_arg;

void kg_alloc_hook(long at, void (*fn)(void *), void *arg)
{
	s_hook_fn = fn;
	s_hook_arg = arg;
	__atomic_store_n(&s_hook_at, at, __ATOMIC_SEQ_CST);
}

void kg_fail_alloc(long at, int from_on)
{
	__atomic_store_n(&s_alloc_n, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n(&s_alloc_failed, 0, __ATOMIC_SEQ_CST);
	s_alloc_from_on = from_on;
	s_alloc_want = at;
}

long kg_allocs(void)
{
	return __atomic_load_n(&s_alloc_n, __ATOMIC_SEQ_CST);
}

long kg_allocs_failed(void)
{
	return __atomic_load_n(&s_alloc_failed, __ATOMIC_SEQ_CST);
}

void *kalloc(size_t n)
{
	long at = __atomic_load_n(&s_alloc_at, __ATOMIC_SEQ_CST);

	if (at != -2) {
		long k = __atomic_fetch_add(&s_alloc_n, 1, __ATOMIC_SEQ_CST);

		if (k == __atomic_load_n(&s_hook_at, __ATOMIC_SEQ_CST)) {
			__atomic_store_n(&s_hook_at, -1, __ATOMIC_SEQ_CST);
			s_hook_fn(s_hook_arg);
		}

		if (at >= 0 && (k == at || (s_alloc_from_on && k > at))) {
			__atomic_add_fetch(&s_alloc_failed, 1,
					   __ATOMIC_SEQ_CST);
			return NULL;
		}
	}
	void *p = malloc(n ? n : 1);

	if (p)
		__builtin_memset(p, 0xA5, n);
	return p;
}

void kfree(void *p)
{
	free(p);
}

void mm_memcpy(void *d, const void *s, size_t n)
{
	__builtin_memmove(d, s, n);
}

void mm_memset(void *d, int c, size_t n)
{
	__builtin_memset(d, c, n);
}

/* A page and, behind it, its reference count. */
struct kg_page_tail {
	volatile int refs;
};

static volatile long s_pages;

uint64_t mm_allocate_physical_page(void)
{
	void *p = NULL;

	if (posix_memalign(&p, PAGE_SIZE,
			   PAGE_SIZE + sizeof(struct kg_page_tail)))
		return 0;
	__builtin_memset(p, 0xA5, PAGE_SIZE);
	((struct kg_page_tail *)((char *)p + PAGE_SIZE))->refs = 1;
	__atomic_add_fetch(&s_pages, 1, __ATOMIC_SEQ_CST);
	return virt_to_phys(p);
}

static struct kg_page_tail *kg_tail(uint64_t phys)
{
	return (struct kg_page_tail *)((char *)phys_to_virt(phys) + PAGE_SIZE);
}

void mm_free_physical_page(uint64_t phys)
{
	if (!phys)
		return;
	__atomic_sub_fetch(&s_pages, 1, __ATOMIC_SEQ_CST);
	free(phys_to_virt(phys));
}

void mm_put_page(uint64_t phys)
{
	if (__atomic_sub_fetch(&kg_tail(phys)->refs, 1, __ATOMIC_SEQ_CST) == 0)
		mm_free_physical_page(phys);
}

uint16_t mm_get_page_refcount(uint64_t phys)
{
	return (uint16_t)__atomic_load_n(&kg_tail(phys)->refs,
					 __ATOMIC_SEQ_CST);
}

void mm_buffercache_account(long delta)
{
	(void)delta;
}

/* A 1 GiB machine: the page cache sizes its hash table from this. */
void mm_get_memory_stats(memory_stats_t *stats)
{
	*stats = (memory_stats_t){ 0 };
	stats->total_pages = (1UL << 30) / 4096;
	stats->total_memory = 1UL << 30;
}

uint64_t mm_get_free_pages(void)
{
	return 1ull << 20;
}

uint64_t mm_get_avail_pages(void)
{
	return mm_get_free_pages();
}

/* No table bigger than the boot one here. */
uint64_t mm_allocate_contiguous_pages_high(size_t page_count)
{
	(void)page_count;
	return 0;
}

uint64_t mm_get_usable_pages(void)
{
	return 1ull << 21;
}

uint64_t vm_wmark_low(void)
{
	return 1024;
}

uint64_t vm_wmark_min(void)
{
	return 512;
}

void vm_wake_reclaim(void)
{
}

void vm_register_shrinker(struct vm_shrinker *s)
{
	(void)s;
}

void vm_unregister_shrinker(struct vm_shrinker *s)
{
	(void)s;
}

/* ---- user memory and privilege --------------------------------------------- */

int copy_from_user(void *dst, const void *src, size_t n)
{
	if (!src)
		return -EFAULT;
	__builtin_memcpy(dst, src, n);
	return 0;
}

void smap_disable(void)
{
}

void smap_enable(void)
{
}

int capable(void)
{
	return __atomic_load_n(&s_capable, __ATOMIC_SEQ_CST);
}

void kg_set_capable(int yes)
{
	__atomic_store_n(&s_capable, yes, __ATOMIC_SEQ_CST);
}

int cred_in_group(const cred_t *c, uint32_t gid)
{
	if (c->egid == gid || c->fsgid == gid)
		return 1;
	for (uint32_t i = 0; i < c->ngroups && i < NGROUPS_MAX; i++)
		if (c->groups[i] == gid)
			return 1;
	return 0;
}

/* ---- tasks ------------------------------------------------------------------- */

#define KG_TASKS 64

static task_t *s_tasks[KG_TASKS];
static int s_next_id = 100;
static __thread task_t *s_current;

void kg_task_enter(void)
{
	task_t *t;

	if (s_current)
		return;
	t = (task_t *)kalloc(sizeof(*t));
	__builtin_memset(t, 0, sizeof(*t));
	t->id = __atomic_fetch_add(&s_next_id, 1, __ATOMIC_SEQ_CST);
	t->state = TASK_RUNNING;
	t->comm[0] = 't';
	for (int i = 0; i < KG_TASKS; i++) {
		task_t *none = NULL;

		if (__atomic_compare_exchange_n(&s_tasks[i], &none, t, 0,
						__ATOMIC_SEQ_CST,
						__ATOMIC_SEQ_CST))
			break;
	}
	s_current = t;
}

task_t *sched_current(void)
{
	return s_current;
}

void sched_schedule(void)
{
	task_t *t = s_current;

	while (t && __atomic_load_n(&t->state, __ATOMIC_SEQ_CST) ==
			    TASK_BLOCKED)
		host_yield();
	if (t) {
		__atomic_store_n(&t->state, TASK_RUNNING, __ATOMIC_SEQ_CST);
		t->wait_channel = NULL;
	}
}

void sched_yield_in_kernel(void)
{
	host_yield();
}

/* The kernel's wait-channel table: these wakes search by channel without it. */
void sched_wc_link(task_t *t)
{
	(void)t;
}

void sched_wake_channel(void *ch)
{
	for (int i = 0; i < KG_TASKS; i++) {
		task_t *t = __atomic_load_n(&s_tasks[i], __ATOMIC_SEQ_CST);
		int blocked = TASK_BLOCKED;

		if (!t || t->wait_channel != ch)
			continue;
		/* Nothing of the task is written after the claim: it may be
		 * asleep again already, and would lose its new channel. */
		__atomic_compare_exchange_n(&t->state, &blocked, TASK_READY, 0,
					    __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
	}
}

/* No kernel threads: the periodic commit is left to the operations that
 * commit (sync, unmount, the resize itself). */
task_t *sched_add_task(task_entry_t entry, void *arg, void *stack,
		       size_t stack_size)
{
	(void)entry;
	(void)arg;
	(void)stack;
	(void)stack_size;
	return NULL;
}

/* ---- time -------------------------------------------------------------------- */

uint64_t timer_ticks(void)
{
	static volatile uint64_t t;

	return __atomic_add_fetch(&t, 1, __ATOMIC_SEQ_CST);
}

uint32_t timer_get_frequency(void)
{
	return 100;
}

uint64_t timer_get_epoch(void)
{
	return host_time();
}

/* ---- the rest of the kernel ------------------------------------------------------ */

int blk_bdev_read_only(const block_device_t *b)
{
	return b && b->ro;
}

int vfs_link_hop(vfs_mount_t *m, const char *path, unsigned long a,
		 unsigned long b, const char *target)
{
	(void)m;
	(void)path;
	(void)a;
	(void)b;
	(void)target;
	return 0;
}

vfs_mount_t *vfs_mnt_root(void)
{
	return NULL;
}

int vfs_register_root(const vfs_ops_t *ops, void *fs_data,
		      struct vfs_superblock *sb, const vfs_fstype_t *type,
		      const char *source)
{
	(void)ops;
	(void)fs_data;
	(void)sb;
	(void)type;
	(void)source;
	return ST_UNSUPPORTED;
}

/* kernel/fs/mount.c's option parser: "a,b=c" one key at a time. */
int vfs_next_option(const char **cursor, char *tmp, unsigned cap,
		    const char **key, const char **val)
{
	const char *c = *cursor;
	unsigned n = 0;

	while (*c == ',')
		c++;
	if (!*c)
		return 0;
	while (*c && *c != ',' && n + 1 < cap)
		tmp[n++] = *c++;
	while (*c && *c != ',')
		c++;
	tmp[n] = 0;
	*cursor = c;
	*key = tmp;
	*val = NULL;
	for (unsigned i = 0; i < n; i++)
		if (tmp[i] == '=') {
			tmp[i] = 0;
			*val = tmp + i + 1;
			break;
		}
	return 1;
}

void vfs_sb_release_caches(struct vfs_superblock *sb)
{
	if (!sb)
		return;
	pagecache_invalidate_sb(sb);
	icache_invalidate_sb(sb);
	dcache_invalidate_owner(sb);
}

struct pfs_node *sysfs_mkdir(const char *path)
{
	(void)path;
	return NULL;
}

struct pfs_node *sysfs_add_attr(const char *base, const char *name,
				pfs_show_t show, pfs_store_t store, void *arg,
				uint64_t arg2)
{
	(void)base;
	(void)name;
	(void)show;
	(void)store;
	(void)arg;
	(void)arg2;
	return NULL;
}

/* ---- the device ----------------------------------------------------------------- */

struct kg_mount {
	vfs_mount_t m;
	block_device_t bdev;
	void *dev;
	char path[16];
};

static int kg_bread(block_device_t *b, unsigned long lba, unsigned long n,
		    void *buf)
{
	struct kg_mount *k = (struct kg_mount *)b->driver_data;

	if (lba + n > b->total_sectors)
		return ST_IO;
	return host_dev_read(k->dev, lba, n, buf) ? ST_IO : ST_OK;
}

static int kg_bwrite(block_device_t *b, unsigned long lba, unsigned long n,
		     const void *buf)
{
	struct kg_mount *k = (struct kg_mount *)b->driver_data;

	if (lba + n > b->total_sectors)
		return ST_IO;
	return host_dev_write(k->dev, lba, n, buf) ? ST_IO : ST_OK;
}

static int kg_bsync(block_device_t *b)
{
	struct kg_mount *k = (struct kg_mount *)b->driver_data;

	return host_dev_sync(k->dev) ? ST_IO : ST_OK;
}

/* ---- mounts ------------------------------------------------------------------- */

void kg_init(void)
{
	g_smp_up_mode = 0;
	kg_task_enter();
	/* What the storage bootstrap and vfs_init set up first. */
	pathbuf_init();
	pagecache_init();
	dcache_init();
	icache_init();
}

kg_mount *kg_mount_dev(void *dev, unsigned long sectors, int read_only,
		       const char *opts, int *err)
{
	struct kg_mount *k = (struct kg_mount *)kalloc(sizeof(*k));
	int r;

	__builtin_memset(k, 0, sizeof(*k));
	k->dev = dev;
	k->bdev.name = "fake0";
	k->bdev.sector_size = 512;
	k->bdev.total_sectors = sectors;
	k->bdev.read = kg_bread;
	k->bdev.write = kg_bwrite;
	k->bdev.sync = kg_bsync;
	k->bdev.driver_data = k;
	k->bdev.registry_index = -1;
	__builtin_memcpy(k->path, "/mnt", 5);
	k->m.path = k->path;
	k->m.path_len = 4;
	k->m.state = VFS_MNT_LIVE;
	k->m.type = &ext4_fstype;
	k->m.bdev = &k->bdev;
	r = ext4_fstype.mount(&k->m, &k->bdev,
			      read_only ? VFS_MS_RDONLY : 0, opts);
	if (r != ST_OK) {
		*err = r;
		kfree(k);
		return NULL;
	}
	*err = 0;
	return k;
}

void kg_set_sectors(kg_mount *k, unsigned long sectors)
{
	__atomic_store_n(&k->bdev.total_sectors, sectors, __ATOMIC_SEQ_CST);
}

int kg_unmount(kg_mount *k)
{
	vfs_mount_t *m = &k->m;
	int r;

	if (m->sb) {
		pagecache_flush_sb(m->sb);
		icache_flush_sb(m->sb);
	}
	if (m->ops && m->ops->sync)
		m->ops->sync(m);
	k->bdev.sync(&k->bdev);
	r = m->type->unmount(m);
	if (r != ST_OK)
		return r;
	kfree(k);
	return 0;
}

static kg_mount *s_abandoned[4096];
static volatile int s_n_abandoned;

void kg_abandon(kg_mount *k)
{
	int i = __atomic_fetch_add(&s_n_abandoned, 1, __ATOMIC_SEQ_CST);

	if (i < 4096)
		s_abandoned[i] = k;
}

/* ---- files -------------------------------------------------------------------- */

__attribute__((always_inline, no_sanitize("address", "undefined")))
static inline unsigned char kg_pat(unsigned seed, unsigned long off)
{
	unsigned long x = (off >> 9) * 2654435761ul + seed * 40503ul;

	return (unsigned char)(x ^ (x >> 13) ^ off);
}

/* The two loops over every byte of every file, inside `buf': built without
 * the sanitizers, they take a tenth of the time. */
#define KG_PLAIN \
	__attribute__((noinline, no_sanitize("address", "undefined"), \
		       optimize("O2")))

KG_PLAIN static void kg_pat_fill(unsigned char *buf, unsigned long n,
				 unsigned seed, unsigned long off)
{
	for (unsigned long i = 0; i < n; i++)
		buf[i] = kg_pat(seed, off + i);
}

KG_PLAIN static int kg_pat_same(const unsigned char *buf, unsigned long n,
				unsigned seed, unsigned long off)
{
	for (unsigned long i = 0; i < n; i++)
		if (buf[i] != kg_pat(seed, off + i))
			return 0;
	return 1;
}

int kg_write_file(kg_mount *k, const char *path, unsigned long size,
		  unsigned seed)
{
	vfs_mount_t *m = &k->m;
	vfs_file_t *f = NULL;
	unsigned char *buf = (unsigned char *)kalloc(65536);
	unsigned long done = 0;
	int r = m->ops->open_mode(m, path, O_CREAT | O_TRUNC | O_RDWR, 0644,
				  &f);

	if (r != ST_OK) {
		kfree(buf);
		return r;
	}
	while (done < size) {
		unsigned long n = size - done < 65536 ? size - done : 65536;
		long w;

		kg_pat_fill(buf, n, seed, done);
		w = m->ops->write(f, buf, (long)n);
		if (w <= 0) {
			r = w < 0 ? (int)w : ST_IO;
			break;
		}
		done += (unsigned long)w;
	}
	kfree(buf);
	{
		int c = m->ops->close(f);

		if (r == ST_OK)
			r = c;
	}
	return r;
}

int kg_check_file(kg_mount *k, const char *path, unsigned long size,
		  unsigned seed)
{
	vfs_mount_t *m = &k->m;
	vfs_file_t *f = NULL;
	unsigned char *buf = (unsigned char *)kalloc(65536);
	unsigned long done = 0;
	int r = m->ops->open_mode(m, path, O_RDONLY, 0, &f);

	if (r != ST_OK) {
		kfree(buf);
		return r;
	}
	for (;;) {
		long got = m->ops->read(f, buf, 65536);

		if (got < 0) {
			r = (int)got;
			break;
		}
		if (got == 0)
			break;
		if (!kg_pat_same(buf, (unsigned long)got, seed, done))
			r = ST_IO;
		done += (unsigned long)got;
		if (r != ST_OK || done > size)
			break;
	}
	if (r == ST_OK && done != size)
		r = ST_IO;
	kfree(buf);
	m->ops->close(f);
	return r;
}

int kg_mkdir(kg_mount *k, const char *path)
{
	return k->m.ops->mkdir(&k->m, path, 0755);
}

int kg_unlink(kg_mount *k, const char *path)
{
	return k->m.ops->unlink(&k->m, path);
}

int kg_sync(kg_mount *k)
{
	return k->m.ops->sync(&k->m);
}

/* kernel/fs/ioctl.c: a request no layer above handled goes to the
 * filesystem's ->ioctl, ENOTTY without one. */
long kg_ioctl(kg_mount *k, const char *path, unsigned long req, void *arg)
{
	vfs_mount_t *m = &k->m;
	vfs_file_t *f = NULL;
	long r;
	int o = m->ops->open(m, path, O_RDONLY, &f);

	if (o != ST_OK)
		return o;
	/* Allocation failures (kg_fail_alloc) apply to the request only. */
	__atomic_store_n(&s_alloc_at, s_alloc_want, __ATOMIC_SEQ_CST);
	if (f->ops && f->ops->ioctl)
		r = f->ops->ioctl(f, req, arg, sched_current());
	else if (m->ops->ioctl)
		r = m->ops->ioctl(f, req, arg, sched_current());
	else
		r = -ENOTTY;
	__atomic_store_n(&s_alloc_at, -2, __ATOMIC_SEQ_CST);
	m->ops->close(f);
	return r;
}

/* ---- inspection ------------------------------------------------------------------ */

unsigned long kg_blocks(kg_mount *k)
{
	return ext4_fs_of(&k->m)->blocks_count;
}

unsigned long kg_groups(kg_mount *k)
{
	return ext4_fs_of(&k->m)->groups_count;
}

unsigned long kg_block_size(kg_mount *k)
{
	return ext4_fs_of(&k->m)->block_size;
}

unsigned long kg_free_blocks(kg_mount *k)
{
	struct vfs_statfs s;

	__builtin_memset(&s, 0, sizeof(s));
	if (k->m.ops->statfs(&k->m, &s) != ST_OK)
		return 0;
	return s.f_bfree;
}

void kg_inject_error(kg_mount *k)
{
	ext4_fs_error(ext4_fs_of(&k->m), "injected by the test", 0);
}

int kg_fs_error(kg_mount *k)
{
	return (ext4_fs_of(&k->m)->sb_copy.s_state & EXT4_ERROR_FS) != 0;
}

int kg_read_only(kg_mount *k)
{
	return ext4_fs_of(&k->m)->read_only != 0;
}

int kg_resize_window(kg_mount *k)
{
	return __atomic_load_n(&ext4_fs_of(&k->m)->st->rs_window,
			       __ATOMIC_SEQ_CST) != 0;
}

long kg_journal_spare(kg_mount *k, unsigned running, unsigned batch)
{
	ext4_fs_t *fs = ext4_fs_of(&k->m);
	long n = 0;
	unsigned keep;

	keep = fs->st->txn.n > running ? fs->st->txn.n : running;
	for (unsigned i = keep; i < fs->st->txn.cap; i++)
		n += fs->st->txn.data[i] != NULL;
	keep = fs->st->ckpt.n > batch ? fs->st->ckpt.n : batch;
	for (unsigned i = keep; i < fs->st->ckpt.cap; i++)
		n += fs->st->ckpt.data[i] != NULL;
	return n;
}

void kg_hold_pool(kg_mount *k, int on)
{
	static void *held[EXT4_BPOOL];
	ext4_fs_t *fs = ext4_fs_of(&k->m);

	for (int i = 0; i < EXT4_BPOOL; i++) {
		if (on && !held[i])
			held[i] = ext4_bget(fs);
		else if (!on && held[i]) {
			ext4_bput(fs, held[i]);
			held[i] = NULL;
		}
	}
}

int kg_journal_aborted(kg_mount *k)
{
	return ext4_journal_aborted(ext4_fs_of(&k->m));
}

void kg_set_resizing(kg_mount *k, int on)
{
	__atomic_store_n(&ext4_fs_of(&k->m)->st->resizing, on,
			 __ATOMIC_SEQ_CST);
}

long kg_warnings(void)
{
	return __atomic_load_n(&s_warnings, __ATOMIC_SEQ_CST);
}

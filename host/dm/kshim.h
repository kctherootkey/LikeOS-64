// LikeOS - device-mapper host tests: the kernel interfaces, faked
//
// The device-mapper's sources (dm_core.c, dm_io.c, dm_table.c,
// dm_target.c, dm_ioctl.c) build on the build machine against this file
// instead of the kernel headers (DM_HOST_TEST).  The fakes are strict:
//   - spinlocks may not be taken twice, and nothing that sleeps (a mutex,
//     a wait) may run with one held;
//   - a mutex taken twice by the one test thread is a deadlock: the test
//     fails;
//   - a wait whose condition is false pumps the fake devices' deferred
//     completions and the kblockd work items (those due now first, then
//     those on their delay); when nothing is left to run and the
//     condition is still false the test fails (the wait would never end)
//     -- unless a fake signal is pending, which ends an interruptible
//     wait;
//   - one fake task (sched_current) carries the plug and the
//     device-mapper's submission frame; a fake interrupt context
//     (g_kshim_in_irq) has no task frame to use;
//   - work queued on the shared queues (system_wq, system_long_wq) runs
//     only when a test says so (kshim_run_system_work);
//   - every allocation is counted: a test ends with what it started with;
//   - the fake block layer (kshim.c) keeps devices with memory behind
//     them, records opens, claims and holder links, and checks that each
//     is undone exactly once.
//
// Copyright (C) 2026 The LikeOS Project

#ifndef LIKEOS_DM_TESTS_KSHIM_H
#define LIKEOS_DM_TESTS_KSHIM_H

#include <stdint.h>
#include <stddef.h>
#include <stdarg.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/ioctl.h>

#ifndef ERESTARTSYS
#define ERESTARTSYS 512
#endif

/* ---- failure reporting ---------------------------------------------------- */

void kshim_fail(const char *what, const char *file, int line);
extern int g_kshim_warns; /* WARN_ON()s that fired */

#define BUG_ON(c)                                                         \
	do {                                                              \
		if (c)                                                    \
			kshim_fail("BUG_ON(" #c ")", __FILE__, __LINE__); \
	} while (0)
#define WARN_ON(c)                                                  \
	({                                                          \
		int __w = !!(c);                                    \
		if (__w) {                                          \
			g_kshim_warns++;                            \
			fprintf(stderr, "WARN_ON(%s) at %s:%d\n", #c, \
				__FILE__, __LINE__);                \
		}                                                   \
		__w;                                                \
	})

#define container_of(p, type, member) \
	((type *)((char *)(p) - offsetof(type, member)))

/* ---- strings, memory, logging -------------------------------------------- */

int kprintf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
#define ksnprintf snprintf
#define kvsnprintf vsnprintf
#define kstrlen strlen
#define kstrcmp strcmp
#define mm_memset memset
#define mm_memcpy memcpy

void *kalloc(size_t n);
void *kcalloc(size_t count, size_t size);
void kfree(void *p);
extern long g_kshim_allocs; /* live allocations */

static inline void *phys_to_virt(uint64_t p)
{
	return (void *)(uintptr_t)p;
}

/* ---- locks ---------------------------------------------------------------- */

typedef struct {
	int held;
	const char *name;
} spinlock_t;

extern int g_kshim_spin_depth;

static inline void spinlock_init(spinlock_t *l, const char *name)
{
	l->held = 0;
	l->name = name;
}

static inline void spin_lock_irqsave(spinlock_t *l, uint64_t *fl)
{
	if (l->held)
		kshim_fail("spinlock taken twice", __FILE__, __LINE__);
	l->held = 1;
	*fl = (uint64_t)g_kshim_spin_depth++;
}

static inline void spin_unlock_irqrestore(spinlock_t *l, uint64_t fl)
{
	if (!l->held)
		kshim_fail("spinlock released unheld", __FILE__, __LINE__);
	l->held = 0;
	g_kshim_spin_depth--;
	if ((uint64_t)g_kshim_spin_depth != fl)
		kshim_fail("spinlocks released out of order", __FILE__,
			   __LINE__);
}

struct mutex {
	int held;
	const char *name;
};

#define DEFINE_MUTEX(n) struct mutex n = { 0, #n }

static inline void mutex_init(struct mutex *m, const char *name)
{
	m->held = 0;
	m->name = name;
}

static inline void kshim_may_sleep(const char *what)
{
	if (g_kshim_spin_depth)
		kshim_fail(what, __FILE__, __LINE__);
}

static inline void mutex_lock(struct mutex *m)
{
	kshim_may_sleep("mutex_lock under a spinlock");
	if (m->held)
		kshim_fail(m->name ? m->name : "mutex taken twice (deadlock)",
			   __FILE__, __LINE__);
	m->held = 1;
}

static inline void mutex_unlock(struct mutex *m)
{
	if (!m->held)
		kshim_fail("mutex released unheld", __FILE__, __LINE__);
	m->held = 0;
}

struct blk_mutex {
	struct mutex m;
};
extern struct blk_mutex g_disk_registry_mutex;
static inline void blk_mutex_lock(struct blk_mutex *m)
{
	mutex_lock(&m->m);
}
static inline void blk_mutex_unlock(struct blk_mutex *m)
{
	mutex_unlock(&m->m);
}

/* ---- work queues and waits ------------------------------------------------ */

struct work_struct;
typedef void (*work_func_t)(struct work_struct *);
struct work_struct {
	work_func_t fn;
	int pending;
	struct work_struct *next;
	struct workqueue_struct *wq;
};
struct workqueue_struct {
	const char *name;
	struct work_struct *head, *tail;
};

#define INIT_WORK(w, f)               \
	do {                          \
		(w)->fn = (f);        \
		(w)->pending = 0;     \
		(w)->next = NULL;     \
		(w)->wq = NULL;       \
	} while (0)
#define WQ_MEM_RECLAIM 1u
#define WQ_HIGHPRI 2u

extern struct workqueue_struct *system_wq;
extern struct workqueue_struct *system_long_wq;
int queue_work(struct workqueue_struct *wq, struct work_struct *w);
int cancel_work_sync(struct work_struct *w);

/* Run one deferred fake device completion, else one kblockd work item
 * due now, else one waiting on its delay: 1 if something ran. */
int kshim_pump(void);
/* Run everything on system_wq and system_long_wq (and what they queue). */
void kshim_run_system_work(void);
extern int g_kshim_signal; /* a signal is pending for the waiter */

struct wait_queue_head {
	const char *name;
	int wakes;
};
#define DECLARE_WAIT_QUEUE_HEAD(n) struct wait_queue_head n = { #n, 0 }
static inline void wq_head_init(struct wait_queue_head *h, const char *name)
{
	h->name = name;
	h->wakes = 0;
}
static inline void wq_wake_all(struct wait_queue_head *h)
{
	h->wakes++;
}
#define WQ_WAIT_INTERRUPTIBLE 1

#define __wait_event_core(wq, cond, tmo, fl)                                  \
	({                                                                   \
		long __r = 0;                                                \
		(void)(wq);                                                  \
		(void)(tmo);                                                 \
		kshim_may_sleep("wait under a spinlock");                    \
		while (!(cond)) {                                            \
			if (((fl) & WQ_WAIT_INTERRUPTIBLE) && g_kshim_signal) { \
				__r = -ERESTARTSYS;                          \
				break;                                       \
			}                                                    \
			if (!kshim_pump())                                   \
				kshim_fail("wait never ends: " #cond,        \
					   __FILE__, __LINE__);              \
		}                                                            \
		__r;                                                         \
	})
#define wait_event(wq, cond) ((void)__wait_event_core(wq, cond, 0, 0))

/* ---- minors --------------------------------------------------------------- */

#define KSHIM_IDA_MAX 4096
struct ida {
	unsigned char used[KSHIM_IDA_MAX];
};
#define DEFINE_IDA(n) struct ida n
int ida_alloc_range(struct ida *ida, unsigned lo, unsigned hi);
int ida_alloc_exact(struct ida *ida, unsigned id);
void ida_free(struct ida *ida, unsigned id);

/* ---- device numbers, user memory, credentials ------------------------------ */

static inline uint64_t kdev_encode(uint32_t major, uint32_t minor)
{
	return (((uint64_t)(major & 0xfffu)) << 8) |
	       (((uint64_t)(major & 0xfffff000u)) << 32) |
	       ((uint64_t)(minor & 0xffu)) |
	       (((uint64_t)(minor & 0xffffff00u)) << 12);
}
static inline uint32_t kdev_major(uint64_t dev)
{
	return (uint32_t)(((dev & 0x00000000000fff00ULL) >> 8) |
			  ((dev & 0xfffff00000000000ULL) >> 32));
}
static inline uint32_t kdev_minor(uint64_t dev)
{
	return (uint32_t)((dev & 0xffULL) | ((dev & 0x00000ffffff00000ULL) >> 12));
}

int copy_from_user(void *dst, const void *src, size_t n);
int copy_to_user(void *dst, const void *src, size_t n);
int capable(void);
extern int g_kshim_root;
extern int g_kshim_user_fault; /* copy_*_user fail after this many bytes
				  * (< 0: never) */

/* ---- the block layer, as far as the device-mapper uses it ----------------- */

#define DISK_NAME_LEN 32
#define BLK_DISK_DM 3
#define GENHD_FL_RO (1u << 2)
#define DEVICE_EVENT_CHANGE 3
#define HDIO_GETGEO 0x0301

struct hd_geometry {
	unsigned char heads;
	unsigned char sectors;
	unsigned short cylinders;
	unsigned long start;
};

enum blk_op {
	BLK_OP_READ = 0,
	BLK_OP_WRITE = 1,
	BLK_OP_FLUSH = 2,
	BLK_OP_DISCARD = 3,
	BLK_OP_SECURE_ERASE = 4,
	BLK_OP_WRITE_ZEROES = 5,
	BLK_OP_DRV_IN = 6,
	BLK_OP_DRV_OUT = 7,
};

static inline int blk_op_has_data(enum blk_op op)
{
	return op == BLK_OP_READ || op == BLK_OP_WRITE || op == BLK_OP_DRV_IN ||
	       op == BLK_OP_DRV_OUT;
}

#define BLK_REQ_FUA (1u << 0)
#define BLK_REQ_PREFLUSH (1u << 1)
#define BLK_REQ_SYNC (1u << 2)
#define BLK_REQ_META (1u << 3)
#define BLK_REQ_FAILFAST (1u << 5)
#define BLK_REQ_NOUNMAP (1u << 6)
#define BLK_REQ_RAHEAD (1u << 7)
#define BLK_REQ_QUIET (1u << 8)
#define BLK_REQ_NOWAIT (1u << 14)
#define BLK_REQ_FAILFAST_DEV (1u << 15)
#define BLK_REQ_FAILFAST_TRANSPORT (1u << 16)
#define BLK_REQ_FAILFAST_DRIVER (1u << 17)

#define BLK_FEAT_WRITE_CACHE (1u << 0)
#define BLK_FEAT_FUA (1u << 1)
#define BLK_FEAT_ROTATIONAL (1u << 2)
#define BLK_FEAT_ZONED (1u << 10)

struct blk_limits {
	uint32_t logical_block_size, physical_block_size, io_min, io_opt;
	uint32_t alignment_offset, max_hw_sectors, max_sectors, max_segments;
	uint32_t max_segment_size;
	uint64_t seg_boundary_mask;
	uint32_t dma_alignment, discard_granularity, discard_alignment;
	uint64_t max_discard_sectors;
	uint32_t max_discard_segments;
	uint64_t max_write_zeroes_sectors;
	uint32_t queue_depth;
	uint8_t rotational, write_cache, fua, discard_zeroes_data, secure_erase;
	uint32_t features;
	uint64_t virt_boundary_mask;
	uint32_t max_secure_erase_sectors;
	uint64_t max_hw_discard_sectors;
};

struct gendisk;
struct task;
typedef struct block_device {
	char name[DISK_NAME_LEN];
	struct gendisk *disk;
	void *part; /* non-NULL: a partition (unused here) */
	uint32_t major, minor;
	uint32_t sector_size;
	uint64_t total_sectors; /* in sector_size units */
	int open_count;
	void *holder;
	int refs; /* lookups (blk_lookup_devt) not yet put */
	int ro_opens, rw_opens;
} block_device_t;

struct blk_sg_entry {
	void *virt;
	uint64_t phys;
	uint32_t len;
	uint32_t flags;
};

struct blk_request;
typedef void (*blk_end_io_fn)(struct blk_request *req, int status);
#define KSHIM_SG_MAX 64
struct blk_request {
	enum blk_op op;
	uint32_t flags;
	block_device_t *bdev;
	uint64_t lba, sector;
	uint32_t count;
	struct blk_sg_entry *sg;
	uint32_t nsg;
	struct blk_sg_entry sg_store[KSHIM_SG_MAX];
	uint32_t timeout_ms;
	blk_end_io_fn end_io;
	void *private_data;
	uint32_t resid_bytes;
	struct blk_request *rq_next;
	struct blk_request *kshim_next; /* deferred completion list */
	int kshim_status;
};

struct blk_plug {
	int unused;
};

/* The one task the tests run on. */
struct task {
	struct blk_plug *plug;
	void *dm_submit_frame;
};
typedef struct task task_t;
extern task_t g_kshim_task;
extern int g_kshim_in_irq; /* "in an interrupt": no frame */
static inline task_t *sched_current(void)
{
	return &g_kshim_task;
}
static inline int blk_in_hardirq(void)
{
	return g_kshim_in_irq;
}
static inline int blk_in_softirq(void)
{
	return 0;
}
static inline int blk_this_cpu(void)
{
	return 0;
}

/* kblockd work items: pumped by kshim_pump (see above). */
#define BLK_WORK_PENDING 0x1u
struct blk_work {
	void (*fn)(void *arg);
	void *arg;
	volatile uint32_t flags; /* BLK_WORK_PENDING */
	int delayed; /* waits on its delay */
	int running;
	struct blk_work *next;
};
void blk_work_init(struct blk_work *w, void (*fn)(void *arg), void *arg);
int kblockd_mod_delayed_work_on(uint32_t cpu, struct blk_work *w,
				uint64_t delay_ns);
int blk_work_cancel_sync(struct blk_work *w, uint32_t timeout_ms);

struct blk_queue {
	struct gendisk *disk;
	char sched[16];
};

struct blk_ops {
	const char *name;
	int (*submit)(struct gendisk *disk, struct blk_request *rq);
	long (*ioctl)(block_device_t *bdev, unsigned long cmd, void *argp,
		      struct task *cur);
	void (*free_disk)(struct gendisk *disk);
	void (*last_close)(struct gendisk *disk);
};

struct gendisk {
	char disk_name[DISK_NAME_LEN];
	int kind;
	const struct blk_ops *ops;
	void *private_data;
	block_device_t bdev;
	struct blk_limits limits;
	struct blk_queue *queue;
	uint32_t flags;
	uint64_t capacity;
	char map_name[128];
	char map_uuid[129];
	uint8_t map_alias, map_suspended;
	int refs; /* the registry's while added + lookups */
	int up, prepared, deleted;
	int events_change, size_changes;
};

block_device_t *blk_lookup_devt(uint32_t major, uint32_t minor);
void blk_bdev_put(block_device_t *b);
int blk_bdev_open(block_device_t *b, int flags);
void blk_bdev_close(block_device_t *b);
int blk_bdev_claim(block_device_t *b, void *holder);
void blk_bdev_unclaim(block_device_t *b, void *holder);
int blk_holder_link_add(block_device_t *lower, struct gendisk *holder);
void blk_holder_link_del(block_device_t *lower, struct gendisk *holder);

struct blk_request *blk_request_alloc(block_device_t *b, enum blk_op op,
				      uint64_t lba, uint32_t count);
void blk_request_free(struct blk_request *rq);
int blk_request_add_buf(struct blk_request *rq, void *buf, uint32_t len);
int blk_request_add_phys(struct blk_request *rq, uint64_t phys, uint32_t len);
int blk_submit(struct blk_request *rq);
void blk_complete_request(struct blk_request *rq, int status, uint32_t resid);

struct gendisk *disk_alloc_devt(int kind, const struct blk_ops *ops,
				void *priv, const char *name, uint32_t major,
				uint32_t minor);
int disk_add(struct gendisk *d);
void disk_del(struct gendisk *d);
int disk_del_prepare(struct gendisk *d, int only_unused);
void disk_get(struct gendisk *d);
void disk_put(struct gendisk *d);
int disk_set_map_ids(struct gendisk *d, const char *name, const char *uuid,
		     int alias);
void disk_set_ro(struct gendisk *d, int ro);
int set_capacity_and_notify(struct gendisk *d, uint64_t cap);
void queue_limits_start_update(struct blk_queue *q, struct blk_limits *l);
int queue_limits_commit_update(struct blk_queue *q, struct blk_limits *l);
int blk_queue_set_scheduler(struct blk_queue *q, const char *name);
void genhd_refresh_identity(block_device_t *b);
void blk_devevent(block_device_t *b, uint32_t type);
int vfs_sync_bdev(block_device_t *b);

/* dm_table.c: "/dev/<name>" of a fake device -> its numbers. */
int dm_host_path_devt(const char *path, uint32_t *ma, uint32_t *mi);

#endif /* LIKEOS_DM_TESTS_KSHIM_H */

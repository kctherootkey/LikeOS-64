// LikeOS - device-mapper host tests: the fake kernel (see kshim.h)
//
// Fake block devices ("fake0".."fake7", major 8, minor 16 * n) keep their
// contents in memory; tests set how they behave: completion inline or
// deferred (pumped by waits), a synchronous refusal of every submission,
// a full queue (NOWAIT requests refused with -EAGAIN; one that would
// wait fails the test), NOWAIT requests ended with -EAGAIN, a failing
// sector range, discard support.  Mapped devices made by
// disk_alloc_devt() join the same registry, so tables can stack on them
// and requests to them go through their ->submit like any disk's.
//
// Copyright (C) 2026 The LikeOS Project

#include "kshim.h"
#include "kfake.h"

int g_kshim_warns;
long g_kshim_allocs;
int g_kshim_spin_depth;
int g_kshim_signal;
int g_kshim_root = 1;
int g_kshim_user_fault = -1;
int g_kshim_verbose;
char g_kshim_lastlog[512];
struct blk_mutex g_disk_registry_mutex = { { 0, "registry" } };
task_t g_kshim_task;
int g_kshim_in_irq;
int g_kfake_dm_depth, g_kfake_dm_depth_max;
long g_kfake_plugged_submits;
void (*g_kfake_open_hook)(void);

void kshim_fail(const char *what, const char *file, int line)
{
	fprintf(stderr, "FATAL: %s at %s:%d\n", what, file, line);
	abort();
}

int kprintf(const char *fmt, ...)
{
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vsnprintf(g_kshim_lastlog, sizeof(g_kshim_lastlog), fmt, ap);
	va_end(ap);
	if (g_kshim_verbose)
		fputs(g_kshim_lastlog, stderr);
	return n;
}

/* ---- memory ---------------------------------------------------------------- */

void *kalloc(size_t n)
{
	void *p = malloc(n ? n : 1);

	if (!p)
		return NULL;
	memset(p, 0xA5, n); /* uninitialised reads show */
	g_kshim_allocs++;
	return p;
}

void *kcalloc(size_t count, size_t size)
{
	void *p;

	if (size && count > (size_t)-1 / size)
		return NULL;
	p = calloc(count ? count : 1, size ? size : 1);
	if (p)
		g_kshim_allocs++;
	return p;
}

void kfree(void *p)
{
	if (!p)
		return;
	g_kshim_allocs--;
	free(p);
}

/* ---- work queues ------------------------------------------------------------ */

static struct workqueue_struct g_sys = { "events", NULL, NULL };
static struct workqueue_struct g_sys_long = { "events_long", NULL, NULL };
struct workqueue_struct *system_wq = &g_sys;
struct workqueue_struct *system_long_wq = &g_sys_long;

int queue_work(struct workqueue_struct *wq, struct work_struct *w)
{
	if (!wq || !w->fn)
		kshim_fail("queue_work without a queue or function", __FILE__,
			   __LINE__);
	if (w->pending)
		return 0;
	w->pending = 1;
	w->wq = wq;
	w->next = NULL;
	if (wq->tail)
		wq->tail->next = w;
	else
		wq->head = w;
	wq->tail = w;
	return 1;
}

static struct work_struct *wq_pop(struct workqueue_struct *wq)
{
	struct work_struct *w = wq->head;

	if (!w)
		return NULL;
	wq->head = w->next;
	if (!wq->head)
		wq->tail = NULL;
	w->next = NULL;
	w->pending = 0;
	return w;
}

int cancel_work_sync(struct work_struct *w)
{
	struct workqueue_struct *wq = w->wq;
	struct work_struct **pp;

	if (!w->pending || !wq)
		return 0;
	for (pp = &wq->head; *pp; pp = &(*pp)->next)
		if (*pp == w) {
			*pp = w->next;
			break;
		}
	wq->tail = NULL;
	for (struct work_struct *x = wq->head; x; x = x->next)
		wq->tail = x;
	w->pending = 0;
	w->next = NULL;
	return 1;
}

/* ---- kblockd ------------------------------------------------------------- */

static struct blk_work *g_kblockd; /* pending items, in queueing order */

void blk_work_init(struct blk_work *w, void (*fn)(void *arg), void *arg)
{
	memset(w, 0, sizeof(*w));
	w->fn = fn;
	w->arg = arg;
}

static void kblockd_unlink(struct blk_work *w)
{
	for (struct blk_work **pp = &g_kblockd; *pp; pp = &(*pp)->next)
		if (*pp == w) {
			*pp = w->next;
			w->next = NULL;
			return;
		}
	kshim_fail("pending work item not on the list", __FILE__, __LINE__);
}

int kblockd_mod_delayed_work_on(uint32_t cpu, struct blk_work *w,
				uint64_t delay_ns)
{
	struct blk_work **pp;

	(void)cpu;
	if (!w->fn)
		kshim_fail("work item without a function", __FILE__, __LINE__);
	if (w->flags & BLK_WORK_PENDING) {
		/* re-aimed */
		w->delayed = delay_ns != 0;
		return 1;
	}
	w->flags |= BLK_WORK_PENDING;
	w->delayed = delay_ns != 0;
	w->next = NULL;
	for (pp = &g_kblockd; *pp; pp = &(*pp)->next)
		;
	*pp = w;
	return 0;
}

int blk_work_cancel_sync(struct blk_work *w, uint32_t timeout_ms)
{
	(void)timeout_ms;
	if (w->running)
		kshim_fail("work item cancelled from its own run", __FILE__,
			   __LINE__);
	if (w->flags & BLK_WORK_PENDING) {
		kblockd_unlink(w);
		w->flags &= ~BLK_WORK_PENDING;
		w->delayed = 0;
	}
	return 0;
}

/* The first pending item due now, else the first waiting on its delay. */
static int kblockd_run_one(void)
{
	struct blk_work *w = NULL;

	for (struct blk_work *x = g_kblockd; x && !w; x = x->next)
		if (!x->delayed)
			w = x;
	if (!w)
		w = g_kblockd;
	if (!w)
		return 0;
	kblockd_unlink(w);
	w->flags &= ~BLK_WORK_PENDING;
	w->delayed = 0;
	w->running = 1;
	w->fn(w->arg);
	w->running = 0;
	if (g_kshim_task.dm_submit_frame || g_kshim_task.plug)
		kshim_fail("work item left a frame or a plug on the task",
			   __FILE__, __LINE__);
	return 1;
}

static struct blk_request *g_deferred_head, *g_deferred_tail;

int kshim_pump(void)
{
	struct blk_request *rq;

	if ((rq = g_deferred_head)) {
		g_deferred_head = rq->kshim_next;
		if (!g_deferred_head)
			g_deferred_tail = NULL;
		rq->kshim_next = NULL;
		blk_complete_request(rq, rq->kshim_status, rq->resid_bytes);
		return 1;
	}
	return kblockd_run_one();
}

void kshim_run_system_work(void)
{
	struct work_struct *w;

	for (;;) {
		if ((w = wq_pop(&g_sys)) || (w = wq_pop(&g_sys_long)))
			w->fn(w);
		else
			break;
	}
}

int kfake_deferred_count(void)
{
	int n = 0;

	for (struct blk_request *r = g_deferred_head; r; r = r->kshim_next)
		n++;
	return n;
}

void kfake_complete_all(void)
{
	while (kshim_pump())
		;
}

int kfake_system_work_pending(void)
{
	return g_sys.head || g_sys_long.head;
}

/* ---- ida ------------------------------------------------------------------------ */

int ida_alloc_range(struct ida *ida, unsigned lo, unsigned hi)
{
	for (unsigned i = lo; i <= hi && i < KSHIM_IDA_MAX; i++)
		if (!ida->used[i]) {
			ida->used[i] = 1;
			return (int)i;
		}
	return -ENOSPC;
}

int ida_alloc_exact(struct ida *ida, unsigned id)
{
	if (id >= KSHIM_IDA_MAX)
		return -ENOSPC;
	if (ida->used[id])
		return -EBUSY;
	ida->used[id] = 1;
	return (int)id;
}

void ida_free(struct ida *ida, unsigned id)
{
	if (id >= KSHIM_IDA_MAX || !ida->used[id])
		kshim_fail("ida_free of a free id", __FILE__, __LINE__);
	ida->used[id] = 0;
}

/* ---- user memory, credentials ---------------------------------------------------- */

static int user_copy(void *dst, const void *src, size_t n)
{
	if (g_kshim_user_fault >= 0) {
		if ((size_t)g_kshim_user_fault < n) {
			memcpy(dst, src, (size_t)g_kshim_user_fault);
			g_kshim_user_fault = 0;
			return 1;
		}
		g_kshim_user_fault -= (int)n;
	}
	memcpy(dst, src, n);
	return 0;
}

int copy_from_user(void *dst, const void *src, size_t n)
{
	kshim_may_sleep("copy_from_user under a spinlock");
	return user_copy(dst, src, n);
}

int copy_to_user(void *dst, const void *src, size_t n)
{
	kshim_may_sleep("copy_to_user under a spinlock");
	return user_copy(dst, src, n);
}

int capable(void)
{
	return g_kshim_root;
}

/* ---- the disk registry -------------------------------------------------------------- */

#define MAX_DISKS 64
static struct gendisk *g_disks[MAX_DISKS];
struct kfake_dev g_fake[KFAKE_NDEV];

static void registry_add(struct gendisk *d)
{
	for (int i = 0; i < MAX_DISKS; i++)
		if (!g_disks[i]) {
			g_disks[i] = d;
			return;
		}
	kshim_fail("fake registry full", __FILE__, __LINE__);
}

static void registry_del(struct gendisk *d)
{
	for (int i = 0; i < MAX_DISKS; i++)
		if (g_disks[i] == d) {
			g_disks[i] = NULL;
			return;
		}
}

static struct kfake_dev *fake_of(const struct gendisk *d)
{
	for (int i = 0; i < KFAKE_NDEV; i++)
		if (&g_fake[i].disk == d)
			return &g_fake[i];
	return NULL;
}

void kfake_setup(int i, uint32_t sector_size, uint64_t sectors)
{
	struct kfake_dev *f = &g_fake[i];

	if (f->data) {
		registry_del(&f->disk);
		free(f->data);
		free(f->disk.queue);
	}
	memset(f, 0, sizeof(*f));
	snprintf(f->disk.disk_name, sizeof(f->disk.disk_name), "fake%d", i);
	snprintf(f->disk.bdev.name, sizeof(f->disk.bdev.name), "fake%d", i);
	f->disk.bdev.disk = &f->disk;
	f->disk.bdev.major = 8;
	f->disk.bdev.minor = (uint32_t)(16 * i);
	f->disk.bdev.sector_size = sector_size;
	f->disk.bdev.total_sectors = sectors;
	f->disk.capacity = sectors;
	f->disk.refs = 1;
	f->disk.up = 1;
	f->disk.queue = calloc(1, sizeof(*f->disk.queue));
	f->disk.queue->disk = &f->disk;
	f->disk.limits.logical_block_size = sector_size;
	f->disk.limits.physical_block_size = sector_size;
	f->disk.limits.io_min = sector_size;
	f->disk.limits.max_hw_sectors = 256;
	f->disk.limits.max_sectors = 128;
	f->disk.limits.max_segments = 128;
	f->disk.limits.max_segment_size = 65536;
	f->disk.limits.seg_boundary_mask = 0xFFFFFFFFull;
	f->size = sectors * sector_size;
	f->data = calloc(1, (size_t)f->size);
	if (!f->data)
		kshim_fail("no memory for a fake device", __FILE__, __LINE__);
	registry_add(&f->disk);
}

void kfake_teardown(void)
{
	for (int i = 0; i < KFAKE_NDEV; i++) {
		struct kfake_dev *f = &g_fake[i];

		if (!f->data)
			continue;
		if (f->disk.bdev.open_count || f->disk.bdev.holder ||
		    f->disk.bdev.refs || f->links)
			kshim_fail("fake device left in use", __FILE__,
				   __LINE__);
		registry_del(&f->disk);
		free(f->data);
		free(f->disk.queue);
		memset(f, 0, sizeof(*f));
	}
}

block_device_t *blk_lookup_devt(uint32_t major, uint32_t minor)
{
	kshim_may_sleep("lookup under a spinlock");
	for (int i = 0; i < MAX_DISKS; i++) {
		struct gendisk *d = g_disks[i];

		if (d && d->up && !d->prepared && d->bdev.major == major &&
		    d->bdev.minor == minor) {
			d->bdev.refs++;
			d->refs++;
			return &d->bdev;
		}
	}
	return NULL;
}

void blk_bdev_put(block_device_t *b)
{
	if (b->refs <= 0)
		kshim_fail("blk_bdev_put without a reference", __FILE__,
			   __LINE__);
	b->refs--;
	disk_put(b->disk);
}

int blk_bdev_open(block_device_t *b, int flags)
{
	struct gendisk *d = b->disk;

	kshim_may_sleep("open under a spinlock");
	if (g_kfake_open_hook) {
		void (*hook)(void) = g_kfake_open_hook;

		g_kfake_open_hook = NULL;
		hook();
	}
	if (!d->up || d->prepared)
		return -ENXIO;
	if ((flags & O_ACCMODE) != O_RDONLY && (d->flags & GENHD_FL_RO))
		return -EROFS;
	b->open_count++;
	if ((flags & O_ACCMODE) == O_RDONLY)
		b->ro_opens++;
	else
		b->rw_opens++;
	d->refs++;
	return 0;
}

static void maybe_last_close(struct gendisk *d)
{
	if (!d->bdev.open_count && !d->bdev.holder && d->ops &&
	    d->ops->last_close) {
		disk_get(d);
		d->ops->last_close(d);
		disk_put(d);
	}
}

void blk_bdev_close(block_device_t *b)
{
	struct gendisk *d = b->disk;

	if (b->open_count <= 0)
		kshim_fail("close without an open", __FILE__, __LINE__);
	b->open_count--;
	maybe_last_close(d);
	disk_put(d);
}

int blk_bdev_claim(block_device_t *b, void *holder)
{
	if (b->holder && b->holder != holder)
		return -EBUSY;
	b->holder = holder;
	return 0;
}

void blk_bdev_unclaim(block_device_t *b, void *holder)
{
	if (b->holder != holder)
		kshim_fail("unclaim by another holder", __FILE__, __LINE__);
	b->holder = NULL;
	maybe_last_close(b->disk);
}

struct link {
	block_device_t *lower;
	struct gendisk *holder;
	int count;
};
static struct link g_links[64];

int blk_holder_link_add(block_device_t *lower, struct gendisk *holder)
{
	struct kfake_dev *f = fake_of(lower->disk);

	for (int i = 0; i < 64; i++)
		if (g_links[i].count && g_links[i].lower == lower &&
		    g_links[i].holder == holder) {
			g_links[i].count++;
			return 0;
		}
	for (int i = 0; i < 64; i++)
		if (!g_links[i].count) {
			g_links[i].lower = lower;
			g_links[i].holder = holder;
			g_links[i].count = 1;
			disk_get(holder);
			if (f)
				f->links++;
			else
				lower->disk->refs++;
			return 0;
		}
	return -ENOMEM;
}

void blk_holder_link_del(block_device_t *lower, struct gendisk *holder)
{
	struct kfake_dev *f = fake_of(lower->disk);

	for (int i = 0; i < 64; i++)
		if (g_links[i].count && g_links[i].lower == lower &&
		    g_links[i].holder == holder) {
			if (--g_links[i].count)
				return;
			if (f)
				f->links--;
			else
				disk_put(lower->disk);
			disk_put(holder);
			return;
		}
	kshim_fail("holder link not found", __FILE__, __LINE__);
}

int kfake_links(void)
{
	int n = 0;

	for (int i = 0; i < 64; i++)
		n += g_links[i].count;
	return n;
}

/* ---- requests ---------------------------------------------------------------------- */

static long g_live_requests;

struct blk_request *blk_request_alloc(block_device_t *b, enum blk_op op,
				      uint64_t lba, uint32_t count)
{
	struct blk_request *rq = calloc(1, sizeof(*rq));

	if (!rq)
		return NULL;
	rq->bdev = b;
	rq->op = op;
	rq->lba = lba;
	rq->sector = lba;
	rq->count = count;
	rq->sg = rq->sg_store;
	g_live_requests++;
	return rq;
}

void blk_request_free(struct blk_request *rq)
{
	if (!rq)
		return;
	g_live_requests--;
	free(rq);
}

long kfake_live_requests(void)
{
	return g_live_requests;
}

int blk_request_add_buf(struct blk_request *rq, void *buf, uint32_t len)
{
	if (rq->nsg >= KSHIM_SG_MAX)
		return -ENOMEM;
	rq->sg[rq->nsg].virt = buf;
	rq->sg[rq->nsg].phys = 0;
	rq->sg[rq->nsg].len = len;
	rq->nsg++;
	return 0;
}

int blk_request_add_phys(struct blk_request *rq, uint64_t phys, uint32_t len)
{
	if (rq->nsg >= KSHIM_SG_MAX)
		return -ENOMEM;
	rq->sg[rq->nsg].virt = phys_to_virt(phys);
	rq->sg[rq->nsg].phys = phys;
	rq->sg[rq->nsg].len = len;
	rq->nsg++;
	return 0;
}

void blk_complete_request(struct blk_request *rq, int status, uint32_t resid)
{
	rq->resid_bytes = resid;
	rq->end_io(rq, status);
}

static void sg_xfer(struct blk_request *rq, uint8_t *dev, int to_dev,
		    uint64_t bytes)
{
	uint64_t done = 0;

	for (uint32_t i = 0; i < rq->nsg && done < bytes; i++) {
		uint64_t n = rq->sg[i].len;
		uint8_t *p = rq->sg[i].phys ?
				     (uint8_t *)phys_to_virt(rq->sg[i].phys) :
				     (uint8_t *)rq->sg[i].virt;

		if (n > bytes - done)
			n = bytes - done;
		if (to_dev)
			memcpy(dev + done, p, n);
		else
			memcpy(p, dev + done, n);
		done += n;
	}
}

int blk_submit(struct blk_request *rq)
{
	struct gendisk *d = rq->bdev->disk;
	struct kfake_dev *f = fake_of(d);
	uint32_t ss = rq->bdev->sector_size;
	uint64_t bytes = (uint64_t)rq->count * ss, sg = 0;
	int status = 0;
	uint32_t resid = 0;

	if (g_kshim_task.plug && !g_kshim_in_irq)
		g_kfake_plugged_submits++;
	if (!f) {
		/* a mapped device: its driver, called right here (as an
		 * idle queue without a scheduler does) */
		int rc;

		if (!d->up || !d->ops || !d->ops->submit)
			return -ENODEV;
		if (++g_kfake_dm_depth > g_kfake_dm_depth_max)
			g_kfake_dm_depth_max = g_kfake_dm_depth;
		rc = d->ops->submit(d, rq);
		g_kfake_dm_depth--;
		return rc;
	}
	if (!rq->end_io)
		kshim_fail("request without end_io", __FILE__, __LINE__);
	if (!rq->bdev->open_count)
		kshim_fail("request to a device nobody opened", __FILE__,
			   __LINE__);
	if (!(rq->flags & BLK_REQ_NOWAIT))
		f->nowait_missing++;
	if (f->full) {
		if (!(rq->flags & BLK_REQ_NOWAIT))
			kshim_fail("a request would wait for room in a full queue",
				   __FILE__, __LINE__);
		f->refused++;
		return -EAGAIN;
	}
	f->submits[rq->op < 8 ? rq->op : 7]++;
	if (f->fail_sync)
		return f->fail_sync;
	if (f->again_end && (rq->flags & BLK_REQ_NOWAIT)) {
		/* ended with -EAGAIN, nothing done */
		f->again_end--;
		f->refused++;
		status = -EAGAIN;
		resid = blk_op_has_data(rq->op) ? (uint32_t)bytes : 0;
		goto out;
	}
	for (uint32_t i = 0; i < rq->nsg; i++)
		sg += rq->sg[i].len;
	if (blk_op_has_data(rq->op) && sg != bytes)
		kshim_fail("sg length differs from the request", __FILE__,
			   __LINE__);
	if (!blk_op_has_data(rq->op) && rq->nsg)
		kshim_fail("data on a no-data request", __FILE__, __LINE__);
	if (rq->op != BLK_OP_FLUSH &&
	    (rq->lba + rq->count > rq->bdev->total_sectors || !rq->count)) {
		status = -EIO;
		resid = (uint32_t)bytes;
	} else if (rq->op == BLK_OP_READ || rq->op == BLK_OP_WRITE) {
		uint64_t ok = bytes;

		if (f->fail_count && rq->lba < f->fail_lba + f->fail_count &&
		    rq->lba + rq->count > f->fail_lba) {
			uint64_t first = rq->lba > f->fail_lba ? rq->lba :
								 f->fail_lba;

			ok = (first - rq->lba) * ss;
			status = -EIO;
			resid = (uint32_t)(bytes - ok);
		}
		sg_xfer(rq, f->data + rq->lba * ss, rq->op == BLK_OP_WRITE, ok);
	} else if (rq->op == BLK_OP_DISCARD || rq->op == BLK_OP_WRITE_ZEROES ||
		   rq->op == BLK_OP_SECURE_ERASE) {
		memset(f->data + rq->lba * ss, 0, (size_t)bytes);
		for (uint64_t s = rq->lba; s < rq->lba + rq->count; s++)
			if (s < KFAKE_MARK)
				f->ranged[s]++;
	}
out:
	if (f->defer) {
		rq->kshim_status = status;
		rq->resid_bytes = resid;
		rq->kshim_next = NULL;
		if (g_deferred_tail)
			g_deferred_tail->kshim_next = rq;
		else
			g_deferred_head = rq;
		g_deferred_tail = rq;
		return 0;
	}
	blk_complete_request(rq, status, resid);
	return 0;
}

/* ---- disks ---------------------------------------------------------------------------- */

struct gendisk *disk_alloc_devt(int kind, const struct blk_ops *ops,
				void *priv, const char *name, uint32_t major,
				uint32_t minor)
{
	struct gendisk *d;

	kshim_may_sleep("disk_alloc_devt under a spinlock");
	for (int i = 0; i < MAX_DISKS; i++)
		if (g_disks[i] && g_disks[i]->bdev.major == major &&
		    g_disks[i]->bdev.minor == minor)
			return NULL;
	d = calloc(1, sizeof(*d));
	if (!d)
		return NULL;
	d->queue = calloc(1, sizeof(*d->queue));
	d->queue->disk = d;
	snprintf(d->disk_name, sizeof(d->disk_name), "%s", name);
	snprintf(d->bdev.name, sizeof(d->bdev.name), "%s", name);
	d->kind = kind;
	d->ops = ops;
	d->private_data = priv;
	d->bdev.disk = d;
	d->bdev.major = major;
	d->bdev.minor = minor;
	d->bdev.sector_size = 512;
	d->limits.logical_block_size = 512;
	d->refs = 1;
	registry_add(d);
	return d;
}

int disk_add(struct gendisk *d)
{
	d->up = 1;
	return 0;
}

int disk_del_prepare(struct gendisk *d, int only_unused)
{
	kshim_may_sleep("disk_del_prepare under a spinlock");
	if (!d->up || d->prepared)
		return -EINVAL;
	if (only_unused && (d->bdev.open_count || d->bdev.holder))
		return -EBUSY;
	d->prepared = 1;
	return 0;
}

void disk_del(struct gendisk *d)
{
	kshim_may_sleep("disk_del under a spinlock");
	if (d->deleted)
		kshim_fail("disk deleted twice", __FILE__, __LINE__);
	for (int i = 0; i < 64; i++)
		if (g_links[i].count && g_links[i].holder == d)
			kshim_fail("disk deleted with holder records left",
				   __FILE__, __LINE__);
	d->deleted = 1;
	d->up = 0;
	registry_del(d);
	disk_put(d);
}

void disk_get(struct gendisk *d)
{
	d->refs++;
}

void disk_put(struct gendisk *d)
{
	if (d->refs <= 0)
		kshim_fail("disk_put without a reference", __FILE__, __LINE__);
	if (--d->refs)
		return;
	if (fake_of(d))
		kshim_fail("fake device lost its last reference", __FILE__,
			   __LINE__);
	if (d->ops && d->ops->free_disk)
		d->ops->free_disk(d);
	free(d->queue);
	free(d);
}

int disk_set_map_ids(struct gendisk *d, const char *name, const char *uuid,
		     int alias)
{
	if (name)
		snprintf(d->map_name, sizeof(d->map_name), "%s", name);
	if (uuid)
		snprintf(d->map_uuid, sizeof(d->map_uuid), "%s", uuid);
	if (alias >= 0)
		d->map_alias = alias ? 1 : 0;
	return 0;
}

void disk_set_ro(struct gendisk *d, int ro)
{
	if (ro)
		d->flags |= GENHD_FL_RO;
	else
		d->flags &= ~GENHD_FL_RO;
}

int set_capacity_and_notify(struct gendisk *d, uint64_t cap)
{
	if (d->capacity != cap)
		d->size_changes++;
	d->capacity = cap;
	d->bdev.total_sectors = cap;
	return 0;
}

void queue_limits_start_update(struct blk_queue *q, struct blk_limits *l)
{
	*l = q->disk->limits;
}

int queue_limits_commit_update(struct blk_queue *q, struct blk_limits *l)
{
	uint32_t lbs = l->logical_block_size;

	if (lbs < 512 || lbs > 65536 || (lbs & (lbs - 1)))
		return -EINVAL;
	q->disk->limits = *l;
	q->disk->bdev.sector_size = lbs;
	return 0;
}

int blk_queue_set_scheduler(struct blk_queue *q, const char *name)
{
	snprintf(q->sched, sizeof(q->sched), "%s", name);
	return 0;
}

int g_kfake_identity, g_kfake_change_events, g_kfake_syncs;

void genhd_refresh_identity(block_device_t *b)
{
	(void)b;
	g_kfake_identity++;
}

void blk_devevent(block_device_t *b, uint32_t type)
{
	(void)b;
	if (type == DEVICE_EVENT_CHANGE)
		g_kfake_change_events++;
}

int vfs_sync_bdev(block_device_t *b)
{
	(void)b;
	kshim_may_sleep("sync under a spinlock");
	g_kfake_syncs++;
	return 0;
}

int dm_host_path_devt(const char *path, uint32_t *ma, uint32_t *mi)
{
	if (strncmp(path, "/dev/", 5) != 0)
		return -ENODEV;
	for (int i = 0; i < MAX_DISKS; i++)
		if (g_disks[i] && g_disks[i]->up &&
		    strcmp(g_disks[i]->bdev.name, path + 5) == 0) {
			*ma = g_disks[i]->bdev.major;
			*mi = g_disks[i]->bdev.minor;
			return 0;
		}
	return -ENODEV;
}

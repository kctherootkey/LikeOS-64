// LikeOS - device-mapper: the I/O path
//
// A mapped device is a single-queue disk whose ->submit (dm_submit) maps
// each request right there, in the submitting context, against the live
// table:
//
//   READ / WRITE      cut at target boundaries and, on striped targets,
//                     at chunk boundaries; each piece becomes a request
//                     (a "clone") to the device below, carrying the slice
//                     of the original's scatter/gather list.  zero
//                     targets fill reads with zeroes; error targets fail.
//   FLUSH             one FLUSH to every device of the table (none: done).
//   DISCARD, SECURE_ERASE, WRITE_ZEROES
//                     per target, the range on each leg (a striped target
//                     covers each stripe's part with one request).
//   anything else     -EOPNOTSUPP.
//
// The original completes when its last clone has: with the first error
// any clone reported, and -- for data -- with the bytes up to the first
// failed byte counted as done (the rest as residue), the accounting the
// block layer's own splitting uses.  A device below that went away fails
// its clone with -ENODEV, reported as -EIO.
//
// ->submit may not sleep, so neither does mapping: every clone is
// submitted with BLK_REQ_NOWAIT.  A device below without room for it
// refuses it (-EAGAIN, -EBUSY; -ENOMEM when no request could be had) or
// ends it so (a piece of a clone it split found no room).  The clone is
// then PARKED on its own mapped device's list (md->parked_head) and
// submitted again from that device's work item (md->io_work, on kblockd):
// at once when a clone of the device completes -- room came free below
// -- and after DM_BUSY_RETRY_MS otherwise.  Only the refused clone waits,
// not the original's other clones, and only on its own device: a full or
// slow device below holds up the mapped devices on it and nothing else.
// An original whose submitter asked for BLK_REQ_NOWAIT fails with the
// refusal instead (through a stack of mapped devices: the topmost
// original's choice, since every clone carries the flag for its queue).
//
// Stacked mapped devices: a clone to a mapped device enters that device's
// ->submit from inside the mapping of the one above.  To keep the stack
// of calls flat, a task that maps requests holds a submission frame
// (struct dm_submit_frame on its stack, task->dm_submit_frame): a request
// that reaches a mapped device while its task is inside a frame is
// counted as in flight and joins the frame's list, and the frame maps it
// once the mapping before it has returned.  However high the stack of
// mapped devices, one task nests at most one dm_submit inside another,
// and nothing waits in between.  While it maps, the task's own plug is
// set aside (restored at the end): a clone must go to its queue now, not
// sit on a plug that is being flushed or that the task is about to drop.
// Contexts that cannot hold a frame (an interrupt on some task's stack)
// leave the request on the device's incoming list for the work item.
//
// Suspension: while md->block_io is set, dm_submit leaves new requests
// on the incoming list (held back, mapped by the work item after the
// resume); dm_suspend_locked() sets it and waits until md->pending --
// requests taken for mapping and not yet completed, parked clones
// included -- is 0.  Parked clones are submitted while the device is
// suspended: they belong to requests already in flight.  The live table
// is only swapped in that state, so a table is never changed or
// destroyed under a request that uses it.  On removal (md->dead)
// everything held back and everything still arriving fails with -EIO;
// what is in flight completes first.
//
// Completion runs in the completing context of the device below (any
// context): it only takes spinlocks, frees, kicks the work item and
// completes the original with blk_complete_request().  md->pending is
// dropped BEFORE the original completes: until then the original keeps
// the mapped device's queue -- and so the device -- alive.
//
// Copyright (C) 2026 The LikeOS Project

#include "dm_int.h"

/* One original request being mapped. */
struct dm_io {
	struct mapped_device *md;
	struct blk_request *orig;
	spinlock_t lock;
	uint32_t pending; /* clones in flight + 1 while mapping */
	int status; /* the first error */
	uint64_t total; /* data bytes of the original, 0 for no-data ops */
	uint64_t done; /* bytes known good from the start */
	/* The submitter may not wait: a clone without room fails the
	 * original with the refusal instead of being parked.  Of the
	 * original -- or, for a clone of a mapped device above, of that
	 * device's original (every clone carries BLK_REQ_NOWAIT, which
	 * only says it may not wait in its queue). */
	int nowait;
};

/* One clone: where it goes and where its bytes sit in the original --
 * all it takes to build it again when it has to be submitted again. */
struct dm_clone_ctx {
	struct dm_io *io;
	struct dm_dev *dev;
	struct dm_leg *leg; /* NULL: a FLUSH */
	enum blk_op op;
	uint64_t sector, nsect; /* on dev, 512-byte sectors */
	uint64_t off; /* byte offset in the original's data */
	uint64_t bytes; /* data bytes it carries */
	struct dm_clone_ctx *next; /* md->parked_head */
};

/* A task mapping requests (see the top of the file). */
struct dm_submit_frame {
	struct blk_request *head, *tail; /* in flight, to be mapped here */
	struct blk_plug *saved_plug; /* the task's own, set aside */
};

/* The flags a clone inherits. */
#define DM_CLONE_FLAGS                                                    \
	(BLK_REQ_FUA | BLK_REQ_SYNC | BLK_REQ_META | BLK_REQ_FAILFAST |   \
	 BLK_REQ_NOUNMAP | BLK_REQ_RAHEAD | BLK_REQ_QUIET |               \
	 BLK_REQ_FAILFAST_DEV | BLK_REQ_FAILFAST_TRANSPORT |              \
	 BLK_REQ_FAILFAST_DRIVER)

/* The most sectors (of the device below) one range clone carries. */
#define DM_RANGE_MAX_COUNT (1u << 30)

/* A clone the device below had no room for is tried again after this
 * long -- or sooner, when a clone of the same mapped device completes. */
#define DM_BUSY_RETRY_MS 10u

static void dm_map_one(struct mapped_device *md, struct blk_request *rq);

static int dm_status_below(int status)
{
	/* A device below that is gone or has no medium: an I/O error of
	 * the mapped device. */
	if (status == -ENODEV || status == -ENXIO || status == -ENOMEDIUM)
		return -EIO;
	return status;
}

/* The original's bytes from `off' on are not known good. */
static void dm_io_error(struct dm_io *io, uint64_t off, int status)
{
	uint64_t fl;

	spin_lock_irqsave(&io->lock, &fl);
	if (!io->status)
		io->status = status;
	if (off < io->done)
		io->done = off;
	spin_unlock_irqrestore(&io->lock, fl);
}

/* The original leaves the mapped device's in-flight count and completes.
 * Any context. */
static void dm_end_orig(struct mapped_device *md, struct blk_request *rq,
			int status, uint32_t resid)
{
	uint64_t fl;
	int wake;

	spin_lock_irqsave(&md->lock, &fl);
	BUG_ON(md->pending == 0);
	md->pending--;
	wake = md->pending == 0;
	spin_unlock_irqrestore(&md->lock, fl);
	if (wake)
		wq_wake_all(&md->drain_wq);
	blk_complete_request(rq, status, resid);
}

static void dm_io_put(struct dm_io *io)
{
	struct mapped_device *md;
	struct blk_request *rq;
	uint64_t fl;
	uint64_t resid = 0;
	int last, status;

	spin_lock_irqsave(&io->lock, &fl);
	BUG_ON(io->pending == 0);
	last = --io->pending == 0;
	spin_unlock_irqrestore(&io->lock, fl);
	if (!last)
		return;
	md = io->md;
	rq = io->orig;
	status = io->status;
	if (status && io->total > io->done)
		resid = io->total - io->done;
	kfree(io);
	dm_end_orig(md, rq, status, (uint32_t)resid);
}

/* Copy `len' bytes of the original's sg list from byte `off' into the
 * clone.  0 or -ENOMEM / -EINVAL. */
static int dm_clone_sg(struct blk_request *clone, const struct blk_request *rq,
		       uint64_t off, uint64_t len)
{
	uint32_t i = 0;

	/* the element holding `off' */
	while (i < rq->nsg && off >= rq->sg[i].len) {
		off -= rq->sg[i].len;
		i++;
	}
	while (len) {
		const struct blk_sg_entry *e;
		uint32_t take;
		int rc;

		if (i >= rq->nsg)
			return -EINVAL; /* the list is shorter than the data */
		e = &rq->sg[i];
		take = e->len - (uint32_t)off;
		if (take > len)
			take = (uint32_t)len;
		if (e->phys)
			rc = blk_request_add_phys(clone, e->phys + off, take);
		else
			rc = blk_request_add_buf(clone,
						 (uint8_t *)e->virt + off, take);
		if (rc)
			return rc;
		len -= take;
		off = 0;
		i++;
	}
	return 0;
}

/* ==========================================================================
 * The work item: parked clones, held-back requests
 * ========================================================================== */

static uint32_t dm_work_cpu(void)
{
	int cpu = blk_this_cpu();

	return cpu < 0 ? 0u : (uint32_t)cpu;
}

void dm_io_kick(struct mapped_device *md)
{
	/* Now -- also when it waits on its timer. */
	(void)kblockd_mod_delayed_work_on(dm_work_cpu(), &md->io_work, 0);
}

static void dm_io_kick_later(struct mapped_device *md)
{
	/* Pending already (on its timer or due now): that run takes the
	 * parked clone along. */
	if (__atomic_load_n(&md->io_work.flags, __ATOMIC_ACQUIRE) &
	    BLK_WORK_PENDING)
		return;
	(void)kblockd_mod_delayed_work_on(dm_work_cpu(), &md->io_work,
					  (uint64_t)DM_BUSY_RETRY_MS *
						  1000000ull);
}

/* `c' waits for room below; its io stays in flight. */
static void dm_clone_park(struct dm_clone_ctx *c)
{
	struct mapped_device *md = c->io->md;
	uint64_t fl;

	c->next = NULL;
	spin_lock_irqsave(&md->lock, &fl);
	if (md->parked_tail)
		md->parked_tail->next = c;
	else
		md->parked_head = c;
	md->parked_tail = c;
	__atomic_add_fetch(&md->nr_parked, 1, __ATOMIC_RELEASE);
	spin_unlock_irqrestore(&md->lock, fl);
	dm_io_kick_later(md);
}

/* The clone is through: `status' (0, or the error for the original from
 * byte `ok' of the clone on). */
static void dm_clone_done(struct dm_clone_ctx *c, int status, uint64_t ok)
{
	struct dm_io *io = c->io;

	if (status) {
		dm_io_error(io, c->off + ok, status);
		if (c->leg)
			__atomic_add_fetch(&c->leg->errors, 1,
					   __ATOMIC_RELAXED);
	}
	kfree(c);
	dm_io_put(io);
}

static int dm_refusal_is_busy(int rc)
{
	return rc == -EAGAIN || rc == -EBUSY || rc == -ENOMEM;
}

static void dm_clone_end_io(struct blk_request *clone, int status)
{
	struct dm_clone_ctx *c = (struct dm_clone_ctx *)clone->private_data;
	struct mapped_device *md = c->io->md;
	uint64_t ok = 0;

	if ((status == -EAGAIN || status == -EBUSY) && !c->io->nowait) {
		/* Our own no-wait refusal on the way down (a piece of the
		 * clone found no room): not the submitter's business, the
		 * clone goes again -- rewriting or rereading what its other
		 * pieces did changes nothing. */
		blk_request_free(clone);
		dm_clone_park(c);
		return;
	}
	if (status && c->bytes && clone->resid_bytes &&
	    clone->resid_bytes < c->bytes)
		ok = c->bytes - clone->resid_bytes;
	blk_request_free(clone);
	/* Room came free below: what is parked goes now.  Before the put,
	 * which may let the mapped device go. */
	if (__atomic_load_n(&md->nr_parked, __ATOMIC_ACQUIRE))
		dm_io_kick(md);
	dm_clone_done(c, status ? dm_status_below(status) : 0, ok);
}

/* Build `c''s request and submit it; parked when there is no room. */
static void dm_clone_start(struct dm_clone_ctx *c)
{
	struct blk_request *rq = c->io->orig;
	struct blk_request *clone;
	uint32_t f = c->dev->lbs / DM_SECTOR;
	int rc;

	if (!f)
		f = 1;
	clone = blk_request_alloc(c->dev->bdev, c->op, c->sector / f,
				  (uint32_t)(c->nsect / f));
	if (!clone) {
		rc = -ENOMEM;
		goto refused;
	}
	/* Never waits for the queue below (this runs in ->submit). */
	clone->flags = (rq->flags & DM_CLONE_FLAGS) | BLK_REQ_NOWAIT;
	clone->timeout_ms = rq->timeout_ms;
	clone->end_io = dm_clone_end_io;
	clone->private_data = c;
	rc = c->bytes ? dm_clone_sg(clone, rq, c->off, c->bytes) : 0;
	if (!rc) {
		rc = blk_submit(clone);
		if (!rc)
			return; /* dm_clone_end_io finishes it */
	}
	/* Refused before it started: end_io will not run. */
	blk_request_free(clone);
refused:
	if (dm_refusal_is_busy(rc) && !c->io->nowait) {
		dm_clone_park(c);
		return;
	}
	dm_clone_done(c, dm_status_below(rc), 0);
}

/* Submit one clone to `dev'.  The io's mapping reference keeps it alive
 * throughout; the clone holds one of its own until it is through. */
static void dm_issue(struct dm_io *io, struct dm_dev *dev, struct dm_leg *leg,
		     enum blk_op op, uint64_t sector, uint64_t nsect,
		     uint64_t off, uint64_t bytes)
{
	struct dm_clone_ctx *c;
	uint32_t f = dev->lbs / DM_SECTOR;
	uint64_t fl;

	if (!f)
		f = 1;
	/* Aligned by construction (dm_table_complete): a request to the
	 * mapped device is in its logical blocks, which are multiples of
	 * every device's below; target boundaries, chunks and device
	 * starts are aligned to them. */
	if (WARN_ON(sector % f || nsect % f || nsect / f > 0xFFFFFFFFull)) {
		dm_io_error(io, off, -EIO);
		return;
	}
	c = (struct dm_clone_ctx *)kcalloc(1, sizeof(*c));
	if (!c) {
		dm_io_error(io, off, -ENOMEM);
		if (leg)
			__atomic_add_fetch(&leg->errors, 1, __ATOMIC_RELAXED);
		return;
	}
	c->io = io;
	c->dev = dev;
	c->leg = leg;
	c->op = op;
	c->sector = sector;
	c->nsect = nsect;
	c->off = off;
	c->bytes = bytes;
	spin_lock_irqsave(&io->lock, &fl);
	io->pending++;
	spin_unlock_irqrestore(&io->lock, fl);
	dm_clone_start(c);
}

/* Zero `len' bytes of the original's data from byte `off' (a read from a
 * zero target). */
static void dm_zero_fill(struct blk_request *rq, uint64_t off, uint64_t len)
{
	uint32_t i = 0;

	while (i < rq->nsg && off >= rq->sg[i].len) {
		off -= rq->sg[i].len;
		i++;
	}
	while (len && i < rq->nsg) {
		const struct blk_sg_entry *e = &rq->sg[i];
		uint8_t *p = e->virt ? (uint8_t *)e->virt :
				       (uint8_t *)phys_to_virt(e->phys);
		uint64_t take = e->len - off;

		if (take > len)
			take = len;
		mm_memset(p + off, 0, (size_t)take);
		len -= take;
		off = 0;
		i++;
	}
}

/* READ / WRITE: sectors [sector, sector + nr) of the mapped device. */
static void dm_map_data(struct dm_io *io, const struct dm_table *t,
			uint64_t sector, uint64_t nr)
{
	struct blk_request *rq = io->orig;
	uint64_t off = 0; /* bytes of the original done so far */

	while (nr) {
		struct dm_target *ti = dm_table_find_target(t, sector);
		uint64_t toff, tlen;

		if (!ti) {
			dm_io_error(io, off, -EIO);
			return;
		}
		toff = sector - ti->begin;
		tlen = ti->len - toff;
		if (tlen > nr)
			tlen = nr;
		switch (ti->type->io) {
		case DM_IO_ZERO:
			if (rq->op == BLK_OP_READ)
				dm_zero_fill(rq, off, tlen * DM_SECTOR);
			break;
		case DM_IO_ERROR:
			dm_io_error(io, off, -EIO);
			break;
		case DM_IO_MAP: {
			uint64_t done = 0;

			while (done < tlen) {
				struct dm_map_piece p;

				ti->type->map(ti, toff + done, tlen - done, &p);
				if (WARN_ON(!p.len || p.leg >= ti->nlegs)) {
					dm_io_error(io, off + done * DM_SECTOR,
						    -EIO);
					break;
				}
				dm_issue(io, ti->legs[p.leg].dev,
					 &ti->legs[p.leg], rq->op, p.sector,
					 p.len, off + done * DM_SECTOR,
					 p.len * DM_SECTOR);
				done += p.len;
			}
			break;
		}
		}
		sector += tlen;
		nr -= tlen;
		off += tlen * DM_SECTOR;
	}
}

/* DISCARD / SECURE_ERASE / WRITE_ZEROES: per target and leg. */
static void dm_map_range(struct dm_io *io, const struct dm_table *t,
			 uint64_t sector, uint64_t nr)
{
	enum blk_op op = io->orig->op;

	while (nr) {
		struct dm_target *ti = dm_table_find_target(t, sector);
		uint64_t toff, tlen;

		if (!ti) {
			dm_io_error(io, 0, -EIO);
			return;
		}
		toff = sector - ti->begin;
		tlen = ti->len - toff;
		if (tlen > nr)
			tlen = nr;
		if (ti->type->io == DM_IO_ERROR) {
			dm_io_error(io, 0, -EIO);
		} else if (ti->type->io == DM_IO_MAP) {
			for (uint32_t l = 0; l < ti->nlegs; l++) {
				struct dm_leg *leg = &ti->legs[l];
				uint32_t f = leg->dev->lbs / DM_SECTOR;
				uint64_t s, e, max;

				ti->type->map_range(ti, toff, tlen, l, &s, &e);
				max = (uint64_t)DM_RANGE_MAX_COUNT * (f ? f : 1);
				while (e > s) {
					uint64_t n = e - s;

					if (n > max)
						n = max;
					dm_issue(io, leg->dev, leg, op, s, n, 0,
						 0);
					s += n;
				}
			}
		}
		/* zero targets: nothing stored, nothing to drop */
		sector += tlen;
		nr -= tlen;
	}
}

static void dm_map_request(struct mapped_device *md, struct dm_table *t,
			   struct blk_request *rq)
{
	struct dm_io *io;
	uint32_t ss = rq->bdev && rq->bdev->sector_size ?
			      rq->bdev->sector_size :
			      DM_SECTOR;
	uint64_t f = ss / DM_SECTOR;
	uint64_t sector = rq->sector * f, nr = (uint64_t)rq->count * f;

	io = (struct dm_io *)kcalloc(1, sizeof(*io));
	if (!io) {
		dm_end_orig(md, rq, -ENOMEM,
			    blk_op_has_data(rq->op) ?
				    (uint32_t)(nr * DM_SECTOR) :
				    0);
		return;
	}
	io->md = md;
	io->orig = rq;
	spinlock_init(&io->lock, "dm_io");
	io->pending = 1; /* the mapping's own */
	io->total = blk_op_has_data(rq->op) ? nr * DM_SECTOR : 0;
	io->done = io->total;
	if (rq->end_io == dm_clone_end_io)
		io->nowait = ((struct dm_clone_ctx *)rq->private_data)->io->nowait;
	else
		io->nowait = (rq->flags & BLK_REQ_NOWAIT) != 0;

	switch (rq->op) {
	case BLK_OP_READ:
	case BLK_OP_WRITE:
		if (sector + nr < sector || sector + nr > t->size)
			dm_io_error(io, 0, -EIO);
		else
			dm_map_data(io, t, sector, nr);
		break;
	case BLK_OP_FLUSH:
		for (struct dm_dev *d = t->devices; d; d = d->next)
			dm_issue(io, d, NULL, BLK_OP_FLUSH, 0, 0, 0, 0);
		break;
	case BLK_OP_DISCARD:
	case BLK_OP_SECURE_ERASE:
	case BLK_OP_WRITE_ZEROES:
		if (sector + nr < sector || sector + nr > t->size)
			dm_io_error(io, 0, -EIO);
		else if ((rq->op == BLK_OP_DISCARD &&
			  !t->limits.max_discard_sectors) ||
			 (rq->op == BLK_OP_SECURE_ERASE &&
			  !t->limits.secure_erase) ||
			 (rq->op == BLK_OP_WRITE_ZEROES &&
			  !t->limits.max_write_zeroes_sectors))
			dm_io_error(io, 0, -EOPNOTSUPP);
		else
			dm_map_range(io, t, sector, nr);
		break;
	default:
		dm_io_error(io, 0, -EOPNOTSUPP);
		break;
	}
	dm_io_put(io);
}

/* ==========================================================================
 * Submission frames
 * ========================================================================== */

/* Can the caller hold a frame?  A task, and not an interrupt running on
 * the stack of whatever task it interrupted. */
static int dm_frame_possible(void)
{
	return sched_current() != NULL && !blk_in_hardirq() &&
	       !blk_in_softirq();
}

/* Open a frame on the current task.  0: one is open already (the caller
 * is inside it; what it maps nests one level, and the open frame takes
 * whatever arrives meanwhile). */
static int dm_frame_enter(struct dm_submit_frame *fr)
{
	task_t *cur = sched_current();

	if (cur->dm_submit_frame)
		return 0;
	fr->head = fr->tail = NULL;
	fr->saved_plug = cur->plug;
	cur->plug = NULL;
	cur->dm_submit_frame = fr;
	return 1;
}

/* Map what joined the frame (and what that brings along), then close it
 * and give the task its plug back. */
static void dm_frame_leave(struct dm_submit_frame *fr)
{
	task_t *cur = sched_current();
	struct blk_request *rq;

	while ((rq = fr->head) != NULL) {
		fr->head = rq->rq_next;
		if (!fr->head)
			fr->tail = NULL;
		rq->rq_next = NULL;
		dm_map_one((struct mapped_device *)rq->bdev->disk->private_data,
			   rq);
	}
	cur->dm_submit_frame = NULL;
	cur->plug = fr->saved_plug;
}

/* Map `rq', which counts in md->pending, against the live table. */
static void dm_map_one(struct mapped_device *md, struct blk_request *rq)
{
	struct dm_table *t;
	uint64_t fl;
	int dead;

	spin_lock_irqsave(&md->lock, &fl);
	t = md->map;
	dead = md->dead;
	spin_unlock_irqrestore(&md->lock, fl);
	if (dead || !t)
		/* Being removed, or no live table: an I/O error, as for any
		 * request to a device without a table. */
		dm_end_orig(md, rq, -EIO,
			    blk_op_has_data(rq->op) ?
				    (uint32_t)((uint64_t)rq->count *
					       rq->bdev->sector_size) :
				    0);
	else
		dm_map_request(md, t, rq);
}

int dm_submit(struct gendisk *disk, struct blk_request *rq)
{
	struct mapped_device *md = (struct mapped_device *)disk->private_data;
	struct dm_submit_frame fr, *outer;
	int framed = dm_frame_possible();
	uint64_t fl;
	int kick;

	if (!md || md->magic != DM_MD_MAGIC)
		return -ENODEV;
	spin_lock_irqsave(&md->lock, &fl);
	if (md->dead) {
		spin_unlock_irqrestore(&md->lock, fl);
		return -EIO;
	}
	if (md->block_io || !framed) {
		/* Suspended: held back until the resume.  An interrupt:
		 * for the work item. */
		rq->rq_next = NULL;
		if (md->in_tail)
			md->in_tail->rq_next = rq;
		else
			md->in_head = rq;
		md->in_tail = rq;
		kick = !md->block_io;
		spin_unlock_irqrestore(&md->lock, fl);
		if (kick)
			dm_io_kick(md);
		return 0;
	}
	/* In flight from here on: a suspend waits for it, the table stays. */
	md->pending++;
	spin_unlock_irqrestore(&md->lock, fl);

	outer = (struct dm_submit_frame *)sched_current()->dm_submit_frame;
	if (outer) {
		/* Inside a mapping further up: that frame maps it next. */
		rq->rq_next = NULL;
		if (outer->tail)
			outer->tail->rq_next = rq;
		else
			outer->head = rq;
		outer->tail = rq;
		return 0;
	}
	(void)dm_frame_enter(&fr);
	dm_map_one(md, rq);
	dm_frame_leave(&fr);
	return 0;
}

void dm_io_work(void *arg)
{
	struct mapped_device *md = (struct mapped_device *)arg;
	struct dm_clone_ctx *parked, *c;
	struct blk_request *held, *rq;
	struct dm_submit_frame fr;
	uint64_t fl;
	int opened;

	if (!dm_frame_possible()) {
		/* A poller running the lists inside an interrupt: no task
		 * to map on.  Later, from kblockd. */
		dm_io_kick_later(md);
		return;
	}
	spin_lock_irqsave(&md->lock, &fl);
	/* Parked clones always: their requests are in flight. */
	parked = md->parked_head;
	md->parked_head = md->parked_tail = NULL;
	__atomic_store_n(&md->nr_parked, 0, __ATOMIC_RELEASE);
	/* Held-back requests unless suspended (removal failed them). */
	held = NULL;
	if (!md->block_io && !md->dead) {
		held = md->in_head;
		md->in_head = md->in_tail = NULL;
		for (rq = held; rq; rq = rq->rq_next)
			md->pending++;
	}
	spin_unlock_irqrestore(&md->lock, fl);
	if (!parked && !held)
		return;

	opened = dm_frame_enter(&fr);
	while ((c = parked) != NULL) {
		parked = c->next;
		c->next = NULL;
		dm_clone_start(c);
	}
	while ((rq = held) != NULL) {
		held = rq->rq_next;
		rq->rq_next = NULL;
		dm_map_one(md, rq);
	}
	if (opened)
		dm_frame_leave(&fr);
}

void dm_io_kill(struct mapped_device *md)
{
	struct blk_request *list, *rq;
	uint64_t fl;

	spin_lock_irqsave(&md->lock, &fl);
	md->dead = 1;
	list = md->in_head;
	md->in_head = md->in_tail = NULL;
	spin_unlock_irqrestore(&md->lock, fl);
	/* What was held back fails here.  Nothing new joins the list
	 * (dm_submit refuses once dead is set).  Parked clones belong to
	 * requests in flight: they go on being tried (the removal waits
	 * for them) -- now, not after their delay. */
	dm_io_kick(md);
	while (list) {
		rq = list;
		list = rq->rq_next;
		rq->rq_next = NULL;
		blk_complete_request(rq, -EIO,
				     blk_op_has_data(rq->op) ?
					     (uint32_t)((uint64_t)rq->count *
							rq->bdev->sector_size) :
					     0);
	}
}

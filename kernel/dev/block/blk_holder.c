// LikeOS - holder records: which disks are stacked on which devices
//
// A stacking driver -- the device-mapper -- builds its disks out of other
// block devices.  Userland needs to see that relation: lsblk draws the
// tree from it, lvm and partitioning tools refuse to touch a device
// something is built on.  The established interface shows it in sysfs:
//
//   /sys/block/<lower>/holders/<upper>         -> ../../<upper>
//   /sys/block/<disk>/<part>/holders/<upper>   -> ../../../<upper>
//   /sys/block/<upper>/slaves/<lower>          -> ../../<lower>  or
//                                                 ../../<disk>/<part>
//
// This file keeps the records (one per lower device and upper disk pair,
// counted) and answers the listings for blk_sysfs.c.  A record pins both
// sides: a reference on the lower block device and one on the upper disk,
// so a listing never sees freed memory even when the lower device was
// hot-removed underneath (its name stays readable while referenced).
//
// Locking: the registry mutex (g_disk_registry_mutex) protects the list.
// References are dropped after the mutex is released (the last put of a
// device may need the mutex itself).
//
// Copyright (C) 2026 The LikeOS Project

#include <kernel/dev/block/blkdev.h>
#include <kernel/dev/block/blk_internal.h>
#include <kernel/mm/memory.h>
#include <kernel/io/console.h>
#include <kernel/uapi/bug.h>

struct blk_holder_rec {
	block_device_t *lower; /* referenced */
	struct gendisk *holder; /* referenced */
	unsigned count; /* adds not yet matched by a del */
	unsigned key; /* stable listing key, unique, increasing */
	struct blk_holder_rec *next; /* in key order */
};

/* Registry mutex. */
static struct blk_holder_rec *g_holder_recs;
static unsigned g_holder_next_key = 1;

/* The deepest stack the cycle check follows. */
#define BLK_HOLDER_MAX_DEPTH 16
/* Disks the cycle check keeps in its work list at once. */
#define BLK_HOLDER_WALK_MAX 64

static struct blk_holder_rec *holder_find_locked(const block_device_t *lower,
						 const struct gendisk *holder)
{
	for (struct blk_holder_rec *r = g_holder_recs; r; r = r->next)
		if (r->lower == lower && r->holder == holder)
			return r;
	return NULL;
}

/* Would `holder' using `lower' close a cycle, i.e. is `holder' already
 * (directly or further down) below lower's disk?  -ELOOP when it is or
 * when the stack is deeper than the walk follows.  Registry mutex.
 *
 * The walk is bounded, on the stack and without allocation: it follows
 * at most BLK_HOLDER_MAX_DEPTH (16) levels below `lower' and keeps at
 * most BLK_HOLDER_WALK_MAX (64) disks waiting to be looked at.  A stack
 * that goes past either bound is refused as if it looped (-ELOOP, which
 * a device-mapper table load reports as -EINVAL): 16 levels of stacking,
 * or 64 devices pending at one time (a device built on many devices that
 * are themselves built on others), are the most it accepts. */
static int holder_check_cycle_locked(const block_device_t *lower,
				     const struct gendisk *holder)
{
	const struct gendisk *work[BLK_HOLDER_WALK_MAX];
	int depth[BLK_HOLDER_WALK_MAX];
	int n = 0;

	if (lower->disk == holder)
		return -ELOOP;
	work[n] = lower->disk;
	depth[n++] = 0;
	while (n) {
		const struct gendisk *d = work[--n];
		int dd = depth[n];

		for (struct blk_holder_rec *r = g_holder_recs; r; r = r->next) {
			if (r->holder != d)
				continue;
			if (r->lower->disk == holder)
				return -ELOOP;
			if (dd + 1 >= BLK_HOLDER_MAX_DEPTH ||
			    n >= BLK_HOLDER_WALK_MAX)
				return -ELOOP;
			work[n] = r->lower->disk;
			depth[n++] = dd + 1;
		}
	}
	return 0;
}

int blk_holder_link_add(block_device_t *lower, struct gendisk *holder)
{
	struct blk_holder_rec *r, *nr, **pp;
	int rc = 0;

	if (!lower || !holder || !blk_bdev_is_extended(lower) ||
	    !lower->disk || holder->magic != GENDISK_MAGIC)
		return -EINVAL;
	blk_might_sleep();
	nr = (struct blk_holder_rec *)kcalloc(1, sizeof(*nr));
	if (!nr)
		return -ENOMEM;
	blk_mutex_lock(&g_disk_registry_mutex);
	r = holder_find_locked(lower, holder);
	if (r) {
		r->count++;
	} else if ((lower->flags & BDEV_F_DEAD) ||
		   (holder->flags & GENHD_FL_DEAD)) {
		rc = -ENODEV;
	} else {
		rc = holder_check_cycle_locked(lower, holder);
		if (!rc) {
			blk_bdev_get(lower);
			disk_get(holder);
			nr->lower = lower;
			nr->holder = holder;
			nr->count = 1;
			nr->key = g_holder_next_key++;
			for (pp = &g_holder_recs; *pp; pp = &(*pp)->next)
				;
			*pp = nr;
			nr = NULL;
		}
	}
	blk_mutex_unlock(&g_disk_registry_mutex);
	kfree(nr);
	return rc;
}

void blk_holder_link_del(block_device_t *lower, struct gendisk *holder)
{
	struct blk_holder_rec *r = NULL, **pp;

	if (!lower || !holder)
		return;
	blk_might_sleep();
	blk_mutex_lock(&g_disk_registry_mutex);
	for (pp = &g_holder_recs; *pp; pp = &(*pp)->next) {
		if ((*pp)->lower == lower && (*pp)->holder == holder) {
			r = *pp;
			break;
		}
	}
	if (WARN(!r, "holder record %s -> %s not found",
		 holder->disk_name, lower->name ? lower->name : "?")) {
		blk_mutex_unlock(&g_disk_registry_mutex);
		return;
	}
	if (--r->count) {
		blk_mutex_unlock(&g_disk_registry_mutex);
		return;
	}
	*pp = r->next;
	blk_mutex_unlock(&g_disk_registry_mutex);
	blk_bdev_put(r->lower);
	disk_put(r->holder);
	kfree(r);
}

int blk_holder_disk_has_slaves_locked(const struct gendisk *holder)
{
	for (struct blk_holder_rec *r = g_holder_recs; r; r = r->next)
		if (r->holder == holder)
			return 1;
	return 0;
}

/* Does record `r' belong to the listing of `bdev'? */
static int holder_rec_matches(const struct blk_holder_rec *r,
			      const block_device_t *bdev, int slaves)
{
	if (slaves)
		return !bdev->part && r->holder == bdev->disk;
	return r->lower == bdev;
}

/* The entry name and link target of record `r' in the listing. */
static void holder_rec_entry(const struct blk_holder_rec *r,
			     const block_device_t *bdev, int slaves, char *out,
			     size_t cap, char *link, size_t lcap)
{
	if (slaves) {
		const block_device_t *lo = r->lower;
		const char *nm = lo->name ? lo->name : "";

		ksnprintf(out, cap, "%s", nm);
		if (lo->part && lo->disk)
			ksnprintf(link, lcap, "../../%s/%s",
				  lo->disk->disk_name, nm);
		else
			ksnprintf(link, lcap, "../../%s", nm);
	} else {
		ksnprintf(out, cap, "%s", r->holder->disk_name);
		ksnprintf(link, lcap, "%s%s", bdev->part ? "../../../" : "../../",
			  r->holder->disk_name);
	}
}

int blk_holder_list_locked(const block_device_t *bdev, int slaves,
			   unsigned from, unsigned *next, char *out,
			   size_t cap, char *link, size_t lcap)
{
	if (!bdev)
		return 0;
	for (struct blk_holder_rec *r = g_holder_recs; r; r = r->next) {
		if (r->key < from || !holder_rec_matches(r, bdev, slaves))
			continue;
		holder_rec_entry(r, bdev, slaves, out, cap, link, lcap);
		*next = r->key + 1;
		return 1;
	}
	return 0;
}

int blk_holder_find_locked(const block_device_t *bdev, int slaves,
			   const char *name, char *link, size_t lcap)
{
	char nm[DISK_NAME_LEN + 8];

	if (!bdev || !name)
		return 0;
	for (struct blk_holder_rec *r = g_holder_recs; r; r = r->next) {
		if (!holder_rec_matches(r, bdev, slaves))
			continue;
		holder_rec_entry(r, bdev, slaves, nm, sizeof(nm), link, lcap);
		if (kstrcmp(nm, name) == 0)
			return 1;
	}
	return 0;
}

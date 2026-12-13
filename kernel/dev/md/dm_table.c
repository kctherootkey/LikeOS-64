// LikeOS - device-mapper: tables, the devices they use, stacked limits
//
// A table is built by DM_TABLE_LOAD: dm_table_create(), one
// dm_table_add_target() per target spec (the target's constructor parses
// its arguments and takes its devices with dm_get_device()), then
// dm_table_complete() checks the whole and computes the limits.  The
// finished table waits in the device's inactive slot until a resume makes
// it live; it is destroyed when replaced, cleared or when the device goes.
//
// Rules a table must follow (-EINVAL otherwise, the reason logged):
//   * targets start at sector 0 and follow each other without gaps or
//     overlaps; each has a length > 0; the device's size is the end of the
//     last one;
//   * every target boundary, and every striped chunk, is a multiple of the
//     table's logical block size -- the largest of its devices' -- so no
//     request to the mapped device ever splits a block of a device below;
//   * each device range lies inside its device, and starts on a boundary
//     of that device's logical block size;
//   * no device below is zoned, none is the mapped device itself, and no
//     device stack loops (blk_holder_link_add refuses a cycle when the
//     table is installed, dm_table_link).
//
// Devices below: a table opens each distinct device once (blk_bdev_open:
// it counts as an opener of that device), claims it exclusively for the
// device-mapper (dm_claim: one claim per device however many tables use
// it, so `mount /dev/sda1` fails with EBUSY while an LV on it exists).
// The holder relation (/sys/block/sda/sda1/holders/dm-0) is recorded when
// the table is installed in the device's inactive slot (dm_table_link,
// under md->ctl, where a removal is excluded): a table being built while
// its device is removed never leaves holder records on the deleted disk.
// All of it is released when the table is destroyed.
//
// Limits (dm_limits_*): logical/physical block size and io_min are the
// largest below, request and segment limits the smallest, discard only
// when every device below has it, write cache and FUA when any device
// has them, rotational when any device is; a striped target adds
// io_min = chunk and io_opt = chunk * stripes.  Sector-counted fields are
// kept in 512-byte units while stacking and converted to the table's
// logical block size at the end.
//
// Copyright (C) 2026 The LikeOS Project

#include "dm_int.h"
#ifndef DM_HOST_TEST
#include <kernel/fs/vfs.h>
#include <kernel/fs/kdev_t.h>
#include <kernel/uapi/stat.h>
#endif

/* ==========================================================================
 * Exclusive claims
 * ========================================================================== */

struct dm_claim_rec {
	block_device_t *bdev;
	unsigned count;
	struct dm_claim_rec *next;
};

static DEFINE_MUTEX(g_dm_claim_mutex);
static struct dm_claim_rec *g_dm_claims;
/* The holder every device-mapper claim is made with. */
static char g_dm_claim_token;

int dm_claim(block_device_t *bdev)
{
	struct dm_claim_rec *r, *nr;
	int rc = 0;

	nr = (struct dm_claim_rec *)kcalloc(1, sizeof(*nr));
	if (!nr)
		return -ENOMEM;
	mutex_lock(&g_dm_claim_mutex);
	for (r = g_dm_claims; r; r = r->next)
		if (r->bdev == bdev)
			break;
	if (r) {
		r->count++;
	} else {
		rc = blk_bdev_claim(bdev, &g_dm_claim_token);
		if (!rc) {
			nr->bdev = bdev;
			nr->count = 1;
			nr->next = g_dm_claims;
			g_dm_claims = nr;
			nr = NULL;
		}
	}
	mutex_unlock(&g_dm_claim_mutex);
	kfree(nr);
	return rc;
}

void dm_unclaim(block_device_t *bdev)
{
	struct dm_claim_rec *r = NULL, **pp;

	mutex_lock(&g_dm_claim_mutex);
	for (pp = &g_dm_claims; *pp; pp = &(*pp)->next)
		if ((*pp)->bdev == bdev) {
			r = *pp;
			break;
		}
	if (WARN_ON(!r)) {
		mutex_unlock(&g_dm_claim_mutex);
		return;
	}
	if (--r->count == 0) {
		*pp = r->next;
		blk_bdev_unclaim(bdev, &g_dm_claim_token);
	} else {
		r = NULL;
	}
	mutex_unlock(&g_dm_claim_mutex);
	kfree(r);
}

/* ==========================================================================
 * Argument splitting
 * ========================================================================== */

static int dm_isspace(char c)
{
	return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' ||
	       c == '\f';
}

int dm_split_args(char *s, int *argc, char **argv, int max)
{
	int n = 0;

	*argc = 0;
	if (!s)
		return 0;
	for (;;) {
		char *out;

		while (dm_isspace(*s))
			s++;
		if (!*s)
			break;
		if (n >= max)
			return -EINVAL;
		argv[n++] = s;
		/* the argument, unescaped in place */
		out = s;
		while (*s && !dm_isspace(*s)) {
			if (*s == '\\' && s[1])
				s++;
			*out++ = *s++;
		}
		if (*s)
			s++; /* past the separator (the NUL written below may
			      * overwrite it) */
		*out = 0;
	}
	*argc = n;
	return 0;
}

/* ==========================================================================
 * Devices
 * ========================================================================== */

/* "major:minor" or a path to a block device node. */
static int dm_dev_number(const char *name, uint32_t *ma, uint32_t *mi)
{
	int r = dm_parse_devt(name, ma, mi);

	if (r < 0)
		return -EINVAL;
	if (r > 0)
		return 0;
#ifdef DM_HOST_TEST
	return dm_host_path_devt(name, ma, mi);
#else
	{
		struct kstat st;
		int sr;

		if (name[0] != '/')
			return -ENODEV;
		mm_memset(&st, 0, sizeof(st));
		sr = vfs_stat(name, &st);
		if (sr != ST_OK)
			return -ENODEV;
		if (!S_ISBLK(st.st_mode))
			return -ENOTBLK;
		*ma = kdev_major(st.st_rdev);
		*mi = kdev_minor(st.st_rdev);
		return 0;
	}
#endif
}

/* Open and claim one device for table `t' (linked later, dm_table_link).
 * 0 with *out. */
static int dm_dev_open(struct dm_table *t, uint32_t ma, uint32_t mi,
		       struct dm_dev **out)
{
	struct mapped_device *md = t->md;
	block_device_t *bdev;
	struct dm_dev *d;
	int rc;

	bdev = blk_lookup_devt(ma, mi);
	if (!bdev)
		return -ENXIO;
	if (bdev->disk == md->disk) {
		blk_bdev_put(bdev);
		return -EINVAL;
	}
	if (bdev->disk && (bdev->disk->limits.features & BLK_FEAT_ZONED)) {
		blk_bdev_put(bdev);
		return -EINVAL;
	}
	d = (struct dm_dev *)kcalloc(1, sizeof(*d));
	if (!d) {
		blk_bdev_put(bdev);
		return -ENOMEM;
	}
	rc = blk_bdev_open(bdev, t->ro ? O_RDONLY : O_RDWR);
	if (rc)
		goto fail_ref;
	rc = dm_claim(bdev);
	if (rc)
		goto fail_open;
	blk_bdev_put(bdev); /* the open holds its own reference */
	d->bdev = bdev;
	d->major = ma;
	d->minor = mi;
	d->lbs = bdev->sector_size ? bdev->sector_size : DM_SECTOR;
	d->sectors = (uint64_t)bdev->total_sectors * (d->lbs / DM_SECTOR);
	d->ro = t->ro;
	*out = d;
	return 0;

fail_open:
	blk_bdev_close(bdev);
fail_ref:
	blk_bdev_put(bdev);
	kfree(d);
	return rc;
}

static void dm_dev_close(struct dm_table *t, struct dm_dev *d)
{
	if (d->linked)
		blk_holder_link_del(d->bdev, t->md->disk);
	dm_unclaim(d->bdev);
	blk_bdev_close(d->bdev);
	kfree(d);
}

int dm_get_device(struct dm_target *ti, const char *name, uint64_t start,
		  uint64_t len, struct dm_dev **out)
{
	struct dm_table *t = ti->table;
	struct dm_dev *d;
	uint32_t ma = 0, mi = 0;
	int rc;

	rc = dm_dev_number(name, &ma, &mi);
	if (rc) {
		ti->error = "Device lookup failed";
		return rc;
	}
	for (d = t->devices; d; d = d->next)
		if (d->major == ma && d->minor == mi)
			break;
	if (!d) {
		rc = dm_dev_open(t, ma, mi, &d);
		if (rc) {
			kprintf(DM_LOG "table: %s: %s: device %u:%u could not be used (%d)\n",
				t->md->disk->disk_name, ti->type->name, ma, mi,
				rc);
			ti->error = "Device lookup failed";
			return rc;
		}
		d->next = t->devices;
		t->devices = d;
	}
	/* The range must lie inside the device and start on one of its
	 * blocks. */
	if (start + len < start || start + len > d->sectors) {
		kprintf(DM_LOG "table: %s: %u:%u too small for target: start=%llu, len=%llu, dev_size=%llu\n",
			t->md->disk->disk_name, ma, mi,
			(unsigned long long)start, (unsigned long long)len,
			(unsigned long long)d->sectors);
		ti->error = "Device too small for target";
		rc = -EINVAL;
	} else if ((start * DM_SECTOR) % d->lbs) {
		kprintf(DM_LOG "table: %s: start=%llu not aligned to h/w logical block size %u of %u:%u\n",
			t->md->disk->disk_name, (unsigned long long)start,
			d->lbs, ma, mi);
		ti->error = "Device start not aligned";
		rc = -EINVAL;
	}
	d->users++;
	if (rc) {
		dm_put_device(ti, d);
		return rc;
	}
	*out = d;
	return 0;
}

void dm_put_device(struct dm_target *ti, struct dm_dev *d)
{
	struct dm_table *t = ti->table;
	struct dm_dev **pp;

	if (!d)
		return;
	if (WARN_ON(!d->users))
		return;
	if (--d->users)
		return;
	for (pp = &t->devices; *pp; pp = &(*pp)->next)
		if (*pp == d) {
			*pp = d->next;
			break;
		}
	dm_dev_close(t, d);
}

/* ==========================================================================
 * Tables
 * ========================================================================== */

struct dm_table *dm_table_create(struct mapped_device *md, int ro,
				 uint32_t num_targets)
{
	struct dm_table *t;

	if (!num_targets || num_targets > DM_MAX_TARGETS)
		return NULL;
	t = (struct dm_table *)kcalloc(1, sizeof(*t));
	if (!t)
		return NULL;
	t->targets = (struct dm_target *)kcalloc(num_targets,
						 sizeof(*t->targets));
	if (!t->targets) {
		kfree(t);
		return NULL;
	}
	t->md = md;
	t->ro = ro ? 1 : 0;
	t->cap_targets = num_targets;
	t->lbs = DM_SECTOR;
	return t;
}

int dm_table_add_target(struct dm_table *t, const char *type, uint64_t begin,
			uint64_t len, char *params)
{
	const struct dm_target_type *tt;
	struct dm_target *ti;
	char **argv;
	int argc = 0, rc;

	if (t->num_targets >= t->cap_targets)
		return -EINVAL;
	tt = dm_target_type_find(type);
	if (!tt) {
		kprintf(DM_LOG "table: %s: %s: unknown target type\n",
			t->md->disk->disk_name, type);
		return -EINVAL;
	}
	if (!len) {
		kprintf(DM_LOG "table: %s: zero-length target\n",
			t->md->disk->disk_name);
		return -EINVAL;
	}
	if (begin != t->size || begin + len < begin) {
		kprintf(DM_LOG "table: %s: Gap in table\n",
			t->md->disk->disk_name);
		return -EINVAL;
	}
	argv = (char **)kcalloc(DM_MAX_ARGS, sizeof(char *));
	if (!argv)
		return -ENOMEM;
	rc = dm_split_args(params, &argc, argv, DM_MAX_ARGS);
	if (rc) {
		kprintf(DM_LOG "table: %s: %s: too many arguments\n",
			t->md->disk->disk_name, type);
		kfree(argv);
		return rc;
	}
	ti = &t->targets[t->num_targets];
	mm_memset(ti, 0, sizeof(*ti));
	ti->table = t;
	ti->type = tt;
	ti->begin = begin;
	ti->len = len;
	rc = tt->ctr(ti, argc, argv);
	kfree(argv);
	if (rc) {
		kprintf(DM_LOG "table: %s: %s: %s (%d)\n",
			t->md->disk->disk_name, type,
			ti->error ? ti->error : "Constructor failed", rc);
		mm_memset(ti, 0, sizeof(*ti));
		return rc;
	}
	t->num_targets++;
	t->size = begin + len;
	return 0;
}

static void dm_target_destroy(struct dm_target *ti)
{
	for (uint32_t i = 0; i < ti->nlegs; i++)
		dm_put_device(ti, ti->legs[i].dev);
	kfree(ti->legs);
	ti->legs = NULL;
	ti->nlegs = 0;
}

int dm_table_link(struct dm_table *t)
{
	for (struct dm_dev *d = t->devices; d; d = d->next) {
		int rc;

		if (d->linked)
			continue;
		rc = blk_holder_link_add(d->bdev, t->md->disk);
		if (rc) {
			kprintf(DM_LOG "table: %s: device %u:%u could not be used (%d)\n",
				t->md->disk->disk_name, d->major, d->minor, rc);
			/* A loop, or a stack deeper than the check follows. */
			return rc == -ELOOP ? -EINVAL : rc;
		}
		d->linked = 1;
	}
	return 0;
}

void dm_table_destroy(struct dm_table *t)
{
	if (!t)
		return;
	for (uint32_t i = 0; i < t->num_targets; i++)
		dm_target_destroy(&t->targets[i]);
	WARN_ON(t->devices != NULL);
	kfree(t->targets);
	kfree(t);
}

struct dm_target *dm_table_find_target(const struct dm_table *t,
				       uint64_t sector)
{
	uint32_t lo = 0, hi;

	if (!t || !t->num_targets || sector >= t->size)
		return NULL;
	hi = t->num_targets - 1;
	while (lo < hi) {
		uint32_t mid = lo + (hi - lo + 1) / 2;

		if (t->targets[mid].begin <= sector)
			lo = mid;
		else
			hi = mid - 1;
	}
	return &t->targets[lo];
}

/* ==========================================================================
 * Limits
 * ========================================================================== */

#define DM_LIM_U32_MAX 0xFFFFFFFFu

static uint32_t dm_min_nz32(uint32_t a, uint32_t b)
{
	if (!a)
		return b;
	if (!b)
		return a;
	return a < b ? a : b;
}

static uint64_t dm_min_nz64(uint64_t a, uint64_t b)
{
	if (!a)
		return b;
	if (!b)
		return a;
	return a < b ? a : b;
}

static uint32_t dm_sat32(uint64_t v)
{
	return v > DM_LIM_U32_MAX ? DM_LIM_U32_MAX : (uint32_t)v;
}

void dm_limits_init(struct blk_limits *acc)
{
	mm_memset(acc, 0, sizeof(*acc));
	acc->logical_block_size = DM_SECTOR;
	acc->physical_block_size = DM_SECTOR;
	acc->io_min = DM_SECTOR;
}

void dm_limits_stack(struct blk_limits *acc, const struct blk_limits *lo,
		     uint32_t lower_lbs, int first)
{
	uint64_t f = lower_lbs / DM_SECTOR ? lower_lbs / DM_SECTOR : 1;

	if (lo->logical_block_size > acc->logical_block_size)
		acc->logical_block_size = lo->logical_block_size;
	if (lower_lbs > acc->logical_block_size)
		acc->logical_block_size = lower_lbs;
	if (lo->physical_block_size > acc->physical_block_size)
		acc->physical_block_size = lo->physical_block_size;
	if (lo->io_min > acc->io_min)
		acc->io_min = lo->io_min;
	if (lo->io_opt > acc->io_opt)
		acc->io_opt = lo->io_opt;

	/* request sizes, in 512-byte sectors while stacking */
	acc->max_hw_sectors = dm_min_nz32(acc->max_hw_sectors,
					  dm_sat32(lo->max_hw_sectors * f));
	acc->max_sectors =
		dm_min_nz32(acc->max_sectors,
			    dm_sat32((lo->max_sectors ? lo->max_sectors :
							lo->max_hw_sectors) *
				     f));
	acc->max_segments = dm_min_nz32(acc->max_segments, lo->max_segments);
	acc->max_segment_size =
		dm_min_nz32(acc->max_segment_size, lo->max_segment_size);
	acc->seg_boundary_mask =
		dm_min_nz64(acc->seg_boundary_mask, lo->seg_boundary_mask);
	acc->virt_boundary_mask |= lo->virt_boundary_mask;
	acc->dma_alignment |= lo->dma_alignment;

	/* discard: only what every device below has */
	if (first) {
		acc->max_discard_sectors = lo->max_discard_sectors * f;
		acc->max_hw_discard_sectors =
			(lo->max_hw_discard_sectors ?
				 lo->max_hw_discard_sectors :
				 lo->max_discard_sectors) *
			f;
		acc->discard_granularity = lo->discard_granularity;
		acc->max_write_zeroes_sectors = lo->max_write_zeroes_sectors * f;
		acc->secure_erase = lo->secure_erase;
		acc->max_secure_erase_sectors =
			dm_sat32((uint64_t)lo->max_secure_erase_sectors * f);
		acc->discard_zeroes_data = lo->discard_zeroes_data;
	} else {
		if (!lo->max_discard_sectors || !acc->max_discard_sectors) {
			acc->max_discard_sectors = 0;
			acc->max_hw_discard_sectors = 0;
			acc->discard_granularity = 0;
		} else {
			acc->max_discard_sectors =
				dm_min_nz64(acc->max_discard_sectors,
					    lo->max_discard_sectors * f);
			acc->max_hw_discard_sectors =
				dm_min_nz64(acc->max_hw_discard_sectors,
					    (lo->max_hw_discard_sectors ?
						     lo->max_hw_discard_sectors :
						     lo->max_discard_sectors) *
						    f);
			if (lo->discard_granularity > acc->discard_granularity)
				acc->discard_granularity =
					lo->discard_granularity;
		}
		if (!lo->max_write_zeroes_sectors ||
		    !acc->max_write_zeroes_sectors)
			acc->max_write_zeroes_sectors = 0;
		else
			acc->max_write_zeroes_sectors =
				dm_min_nz64(acc->max_write_zeroes_sectors,
					    lo->max_write_zeroes_sectors * f);
		if (!lo->secure_erase || !acc->secure_erase) {
			acc->secure_erase = 0;
			acc->max_secure_erase_sectors = 0;
		} else {
			acc->max_secure_erase_sectors = dm_sat32(dm_min_nz64(
				acc->max_secure_erase_sectors,
				(uint64_t)lo->max_secure_erase_sectors * f));
		}
		acc->discard_zeroes_data &= lo->discard_zeroes_data;
	}

	/* the cache: if any device below has one, FLUSH and FUA must reach
	 * it */
	if (lo->write_cache || (lo->features & BLK_FEAT_WRITE_CACHE)) {
		acc->write_cache = 1;
		acc->features |= BLK_FEAT_WRITE_CACHE;
	}
	if (lo->fua || (lo->features & BLK_FEAT_FUA)) {
		acc->fua = 1;
		acc->features |= BLK_FEAT_FUA;
	}
	if (lo->rotational || (lo->features & BLK_FEAT_ROTATIONAL)) {
		acc->rotational = 1;
		acc->features |= BLK_FEAT_ROTATIONAL;
	}
}

void dm_limits_finish(struct blk_limits *acc, int has_devices)
{
	uint32_t f = acc->logical_block_size / DM_SECTOR;

	if (!f)
		f = 1;
	if (!has_devices) {
		/* Only zero/error targets: nothing below limits the requests,
		 * discards and zeroing are answered by the targets. */
		acc->max_hw_sectors = 0;
		acc->max_sectors = 0;
		acc->max_discard_sectors = 0x7FFFFFFFu;
		acc->max_hw_discard_sectors = 0x7FFFFFFFu;
		acc->discard_granularity = DM_SECTOR;
		acc->max_write_zeroes_sectors = 0x7FFFFFFFu;
	}
	acc->max_hw_sectors /= f;
	acc->max_sectors /= f;
	if (has_devices && !acc->max_hw_sectors)
		acc->max_hw_sectors = 1;
	if (has_devices && !acc->max_sectors)
		acc->max_sectors = acc->max_hw_sectors;
	acc->max_discard_sectors /= f;
	acc->max_hw_discard_sectors /= f;
	acc->max_write_zeroes_sectors /= f;
	acc->max_secure_erase_sectors /= f;
	if (!acc->max_discard_sectors) {
		acc->max_hw_discard_sectors = 0;
		acc->discard_granularity = 0;
		acc->max_discard_segments = 0;
	} else {
		acc->max_discard_segments = 1;
		if (acc->discard_granularity < acc->logical_block_size)
			acc->discard_granularity = acc->logical_block_size;
	}
	if (!acc->max_secure_erase_sectors)
		acc->secure_erase = 0;
	if (acc->physical_block_size < acc->logical_block_size)
		acc->physical_block_size = acc->logical_block_size;
	if (acc->io_min < acc->physical_block_size)
		acc->io_min = acc->physical_block_size;
	if (acc->io_opt % acc->physical_block_size)
		acc->io_opt -= acc->io_opt % acc->physical_block_size;
	/* Gaps bounded by a virtual boundary (a device below wants it): a
	 * segment may then be of any length -- the rule the block layer
	 * checks; each device below splits by its own limits again. */
	if (acc->virt_boundary_mask)
		acc->max_segment_size = DM_LIM_U32_MAX;
	acc->alignment_offset = 0;
	acc->queue_depth = DM_QUEUE_DEPTH;
	/* A FUA write needs a cache to go past. */
	if (!acc->write_cache) {
		acc->fua = 0;
		acc->features &= ~BLK_FEAT_FUA;
	}
}

int dm_table_compute_limits(struct dm_table *t)
{
	struct blk_limits acc;
	int first = 1;
	uint32_t io_min = 0, io_opt = 0;

	dm_limits_init(&acc);
	for (struct dm_dev *d = t->devices; d; d = d->next) {
		const struct gendisk *disk = d->bdev->disk;

		if (!disk)
			return -ENODEV;
		dm_limits_stack(&acc, &disk->limits, d->lbs, first);
		first = 0;
	}
	/* the targets' own hints (striped) */
	for (uint32_t i = 0; i < t->num_targets; i++) {
		const struct dm_target *ti = &t->targets[i];
		uint32_t mn = 0, op = 0;

		if (!ti->type->io_hints)
			continue;
		ti->type->io_hints(ti, &mn, &op);
		if (mn > io_min)
			io_min = mn;
		if (op > io_opt)
			io_opt = op;
	}
	if (io_min > acc.io_min)
		acc.io_min = io_min;
	if (io_opt > acc.io_opt)
		acc.io_opt = io_opt;
	dm_limits_finish(&acc, t->devices != NULL);
	if (acc.logical_block_size != t->lbs)
		return -EINVAL;
	t->limits = acc;
	return 0;
}

int dm_table_complete(struct dm_table *t)
{
	uint32_t lbs = DM_SECTOR, f;
	const char *dn = t->md->disk->disk_name;
	int rc;

	if (!t->num_targets) {
		kprintf(DM_LOG "table: %s: no targets specified\n", dn);
		return -EINVAL;
	}
	for (struct dm_dev *d = t->devices; d; d = d->next)
		if (d->lbs > lbs)
			lbs = d->lbs;
	t->lbs = lbs;
	f = lbs / DM_SECTOR;
	for (uint32_t i = 0; i < t->num_targets; i++) {
		const struct dm_target *ti = &t->targets[i];

		if (ti->begin % f || ti->len % f ||
		    (ti->chunk && ti->chunk % f)) {
			kprintf(DM_LOG "table: %s: target %u (%s, start %llu, length %llu) not aligned to the logical block size %u\n",
				dn, i, ti->type->name,
				(unsigned long long)ti->begin,
				(unsigned long long)ti->len, lbs);
			return -EINVAL;
		}
	}
	rc = dm_table_compute_limits(t);
	if (rc) {
		kprintf(DM_LOG "table: %s: unable to stack the limits of the devices (%d)\n",
			dn, rc);
		return -EINVAL;
	}
	t->completed = 1;
	return 0;
}

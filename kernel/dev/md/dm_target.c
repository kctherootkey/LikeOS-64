// LikeOS - device-mapper: the target types linear, striped, error, zero
//
//   linear  <dev> <offset>
//           the target's sectors are the device's from <offset> on.
//   striped <stripes> <chunk> <dev1> <offset1> ... <devN> <offsetN>
//           the target is cut into chunks of <chunk> sectors, handed to
//           the stripes round-robin: chunk k lies on stripe k % N, at
//           (k / N) * chunk past that stripe's offset.  The target length
//           must be a multiple of N, and each stripe's share a multiple of
//           the chunk.
//   error   [ignored arguments]
//           every request fails with -EIO.
//   zero    (no arguments)
//           reads return zeroes, writes and discards succeed and store
//           nothing.
//
// Status lines (DM_TABLE_STATUS), the established formats:
//   linear  table "M:m offset",          info ""
//   striped table "N chunk M:m off ...", info "N M:m ... 1 AA..." (one
//           A for a stripe without errors, D for one that failed I/O)
//   error / zero: "" both.
//
// The arithmetic (dm_stripe_locate, dm_stripe_range) and the number
// parsers are pure and host-tested (host/dm/test_dm.c).
//
// Copyright (C) 2026 The LikeOS Project

#include "dm_int.h"

/* ==========================================================================
 * Parsing and formatting helpers
 * ========================================================================== */

int dm_parse_u64(const char *s, uint64_t *out)
{
	uint64_t v = 0;

	if (!s || !*s || !out)
		return -EINVAL;
	for (; *s; s++) {
		uint64_t d;

		if (*s < '0' || *s > '9')
			return -EINVAL;
		d = (uint64_t)(*s - '0');
		if (v > (DM_U64_MAX - d) / 10)
			return -EINVAL;
		v = v * 10 + d;
	}
	*out = v;
	return 0;
}

int dm_parse_devt(const char *s, uint32_t *major, uint32_t *minor)
{
	uint64_t ma = 0, mi = 0;
	const char *p = s;
	int nd = 0;

	if (!s)
		return 0;
	for (; *p >= '0' && *p <= '9'; p++, nd++)
		if ((ma = ma * 10 + (uint64_t)(*p - '0')) > 0xFFFFFFFFull)
			return -EINVAL;
	if (!nd || *p != ':')
		return 0;
	p++;
	nd = 0;
	for (; *p >= '0' && *p <= '9'; p++, nd++)
		if ((mi = mi * 10 + (uint64_t)(*p - '0')) > 0xFFFFFFFFull)
			return -EINVAL;
	if (!nd || *p)
		return 0;
	if (ma > 4095 || mi > DM_MAX_MINOR)
		return -EINVAL;
	*major = (uint32_t)ma;
	*minor = (uint32_t)mi;
	return 1;
}

void dm_emit(struct dm_emit *e, const char *fmt, ...)
{
	va_list ap;
	int n;

	if (!e || e->overflow)
		return;
	if (!e->buf || e->len + 1 >= e->cap) {
		e->overflow = 1;
		return;
	}
	__builtin_va_start(ap, fmt);
	n = kvsnprintf(e->buf + e->len, e->cap - e->len, fmt, ap);
	__builtin_va_end(ap);
	if (n < 0 || e->len + (size_t)n >= e->cap) {
		/* Cut: what fitted stays NUL terminated, the caller knows it
		 * is incomplete. */
		e->overflow = 1;
		e->len = e->cap - 1;
		e->buf[e->len] = 0;
		return;
	}
	e->len += (size_t)n;
}

/* ==========================================================================
 * Striped arithmetic
 * ========================================================================== */

void dm_stripe_locate(uint64_t off, uint64_t chunk, uint32_t stripes,
		      uint32_t *stripe, uint64_t *dev_off, uint64_t *left)
{
	uint64_t k = off / chunk; /* chunk number within the target */
	uint64_t within = off % chunk;

	*stripe = (uint32_t)(k % stripes);
	*dev_off = (k / stripes) * chunk + within;
	*left = chunk - within;
}

void dm_stripe_range(uint64_t off, uint64_t len, uint64_t chunk,
		     uint32_t stripes, uint32_t s, uint64_t *start,
		     uint64_t *end)
{
	uint64_t k, row, within;
	uint32_t st;

	/* The first sector of stripe s at or after `off'. */
	k = off / chunk;
	within = off % chunk;
	row = k / stripes;
	st = (uint32_t)(k % stripes);
	if (s == st)
		*start = row * chunk + within;
	else if (s < st) /* its chunk of this row lies before off */
		*start = (row + 1) * chunk;
	else /* its chunk of this row lies after off */
		*start = row * chunk;

	/* The first sector of stripe s at or after `off + len' (exclusive
	 * end of the range on the stripe). */
	k = (off + len) / chunk;
	within = (off + len) % chunk;
	row = k / stripes;
	st = (uint32_t)(k % stripes);
	if (s == st)
		*end = row * chunk + within;
	else if (s < st)
		*end = (row + 1) * chunk;
	else
		*end = row * chunk;
	if (*end < *start)
		*end = *start;
}

/* ==========================================================================
 * linear
 * ========================================================================== */

static int linear_ctr(struct dm_target *ti, int argc, char **argv)
{
	uint64_t start;
	struct dm_dev *d;
	int rc;

	if (argc != 2) {
		ti->error = "Invalid argument count";
		return -EINVAL;
	}
	if (dm_parse_u64(argv[1], &start)) {
		ti->error = "Invalid device sector";
		return -EINVAL;
	}
	ti->legs = (struct dm_leg *)kcalloc(1, sizeof(*ti->legs));
	if (!ti->legs) {
		ti->error = "Cannot allocate linear context";
		return -ENOMEM;
	}
	rc = dm_get_device(ti, argv[0], start, ti->len, &d);
	if (rc) {
		if (!ti->error)
			ti->error = "Device lookup failed";
		kfree(ti->legs);
		ti->legs = NULL;
		return rc;
	}
	ti->legs[0].dev = d;
	ti->legs[0].start = start;
	ti->nlegs = 1;
	return 0;
}

static void linear_map(const struct dm_target *ti, uint64_t off, uint64_t len,
		       struct dm_map_piece *out)
{
	out->leg = 0;
	out->sector = ti->legs[0].start + off;
	out->len = len;
}

static void linear_map_range(const struct dm_target *ti, uint64_t off,
			     uint64_t len, uint32_t leg, uint64_t *start,
			     uint64_t *end)
{
	(void)leg;
	*start = ti->legs[0].start + off;
	*end = *start + len;
}

static void linear_status(const struct dm_target *ti, enum dm_status_type type,
			  struct dm_emit *e)
{
	if (type == DM_STATUS_TABLE)
		dm_emit(e, "%u:%u %llu", ti->legs[0].dev->major,
			ti->legs[0].dev->minor,
			(unsigned long long)ti->legs[0].start);
}

/* ==========================================================================
 * striped
 * ========================================================================== */

static int stripe_ctr(struct dm_target *ti, int argc, char **argv)
{
	uint64_t stripes, chunk, width;
	int rc;

	if (argc < 2) {
		ti->error = "Not enough arguments";
		return -EINVAL;
	}
	if (dm_parse_u64(argv[0], &stripes) || !stripes ||
	    stripes > DM_MAX_STRIPES) {
		ti->error = "Invalid stripe count";
		return -EINVAL;
	}
	if (dm_parse_u64(argv[1], &chunk) || !chunk ||
	    chunk > (DM_U64_MAX >> 10)) {
		ti->error = "Invalid chunk_size";
		return -EINVAL;
	}
	if (ti->len % stripes) {
		ti->error = "Target length not divisible by number of stripes";
		return -EINVAL;
	}
	width = ti->len / stripes;
	if (width % chunk) {
		ti->error = "Target length not divisible by chunk size";
		return -EINVAL;
	}
	if ((uint64_t)argc != 2 + 2 * stripes) {
		ti->error = "Not enough destinations specified";
		return -EINVAL;
	}
	ti->legs = (struct dm_leg *)kcalloc((size_t)stripes,
					    sizeof(*ti->legs));
	if (!ti->legs) {
		ti->error = "Memory allocation for striped context failed";
		return -ENOMEM;
	}
	ti->chunk = chunk;
	for (uint32_t i = 0; i < (uint32_t)stripes; i++) {
		uint64_t start;
		struct dm_dev *d;

		if (dm_parse_u64(argv[3 + 2 * i], &start)) {
			ti->error = "Invalid device sector";
			rc = -EINVAL;
			goto fail;
		}
		rc = dm_get_device(ti, argv[2 + 2 * i], start, width, &d);
		if (rc) {
			if (!ti->error)
				ti->error = "Couldn't parse stripe destination";
			goto fail;
		}
		ti->legs[i].dev = d;
		ti->legs[i].start = start;
		ti->nlegs = i + 1;
		if ((chunk * DM_SECTOR) % d->lbs) {
			ti->error = "Chunk size is not a multiple of the device's logical block size";
			rc = -EINVAL;
			goto fail;
		}
	}
	return 0;

fail:
	for (uint32_t i = 0; i < ti->nlegs; i++)
		dm_put_device(ti, ti->legs[i].dev);
	kfree(ti->legs);
	ti->legs = NULL;
	ti->nlegs = 0;
	return rc;
}

static void stripe_map(const struct dm_target *ti, uint64_t off, uint64_t len,
		       struct dm_map_piece *out)
{
	uint32_t s;
	uint64_t dev_off, left;

	dm_stripe_locate(off, ti->chunk, ti->nlegs, &s, &dev_off, &left);
	out->leg = s;
	out->sector = ti->legs[s].start + dev_off;
	out->len = len < left ? len : left;
}

static void stripe_map_range(const struct dm_target *ti, uint64_t off,
			     uint64_t len, uint32_t leg, uint64_t *start,
			     uint64_t *end)
{
	dm_stripe_range(off, len, ti->chunk, ti->nlegs, leg, start, end);
	*start += ti->legs[leg].start;
	*end += ti->legs[leg].start;
}

static void stripe_status(const struct dm_target *ti, enum dm_status_type type,
			  struct dm_emit *e)
{
	if (type == DM_STATUS_INFO) {
		dm_emit(e, "%u ", ti->nlegs);
		for (uint32_t i = 0; i < ti->nlegs; i++)
			dm_emit(e, "%u:%u ", ti->legs[i].dev->major,
				ti->legs[i].dev->minor);
		dm_emit(e, "1 ");
		for (uint32_t i = 0; i < ti->nlegs; i++)
			dm_emit(e, "%c",
				__atomic_load_n(&ti->legs[i].errors,
						__ATOMIC_RELAXED) ?
					'D' :
					'A');
		return;
	}
	dm_emit(e, "%u %llu", ti->nlegs, (unsigned long long)ti->chunk);
	for (uint32_t i = 0; i < ti->nlegs; i++)
		dm_emit(e, " %u:%u %llu", ti->legs[i].dev->major,
			ti->legs[i].dev->minor,
			(unsigned long long)ti->legs[i].start);
}

static void stripe_io_hints(const struct dm_target *ti, uint32_t *io_min,
			    uint32_t *io_opt)
{
	uint64_t min = ti->chunk * DM_SECTOR;
	uint64_t opt = min * ti->nlegs;

	*io_min = min > 0xFFFFFFFFull ? 0 : (uint32_t)min;
	*io_opt = opt > 0xFFFFFFFFull ? 0 : (uint32_t)opt;
}

/* ==========================================================================
 * error and zero
 * ========================================================================== */

static int error_ctr(struct dm_target *ti, int argc, char **argv)
{
	(void)ti;
	(void)argc;
	(void)argv;
	return 0;
}

static int zero_ctr(struct dm_target *ti, int argc, char **argv)
{
	(void)argv;
	if (argc != 0) {
		ti->error = "No arguments required";
		return -EINVAL;
	}
	return 0;
}

static void nodev_status(const struct dm_target *ti, enum dm_status_type type,
			 struct dm_emit *e)
{
	(void)ti;
	(void)type;
	(void)e;
}

/* ==========================================================================
 * Registry
 * ========================================================================== */

static const struct dm_target_type g_dm_targets[] = {
	{
		.name = "linear",
		.version = { 1, 4, 0 },
		.io = DM_IO_MAP,
		.ctr = linear_ctr,
		.map = linear_map,
		.map_range = linear_map_range,
		.status = linear_status,
	},
	{
		.name = "striped",
		.version = { 1, 6, 0 },
		.io = DM_IO_MAP,
		.ctr = stripe_ctr,
		.map = stripe_map,
		.map_range = stripe_map_range,
		.status = stripe_status,
		.io_hints = stripe_io_hints,
	},
	{
		.name = "error",
		.version = { 1, 6, 0 },
		.io = DM_IO_ERROR,
		.ctr = error_ctr,
		.status = nodev_status,
	},
	{
		.name = "zero",
		.version = { 1, 2, 0 },
		.io = DM_IO_ZERO,
		.ctr = zero_ctr,
		.status = nodev_status,
	},
};

#define DM_NR_TARGET_TYPES \
	((int)(sizeof(g_dm_targets) / sizeof(g_dm_targets[0])))

const struct dm_target_type *dm_target_type_find(const char *name)
{
	if (!name)
		return NULL;
	for (int i = 0; i < DM_NR_TARGET_TYPES; i++)
		if (kstrcmp(g_dm_targets[i].name, name) == 0)
			return &g_dm_targets[i];
	return NULL;
}

int dm_target_type_count(void)
{
	return DM_NR_TARGET_TYPES;
}

const struct dm_target_type *dm_target_type_at(int i)
{
	if (i < 0 || i >= DM_NR_TARGET_TYPES)
		return NULL;
	return &g_dm_targets[i];
}

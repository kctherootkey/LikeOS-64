// LikeOS - device-mapper host tests
//
// The device-mapper's own sources against fake kernel interfaces (kshim.h,
// kshim.c): parsing, the striped arithmetic against a sector-by-sector
// model (odd chunks, 64-bit offsets), table validation, stacked limits,
// the I/O path (splitting, partial completion, held-back I/O, deferred and
// synchronous failures), the control interface through dm_ctl_ioctl()
// exactly as a caller builds its buffers (version rules, header-only
// copies, BUFFER_FULL for every listing command, secure data), names and
// uuids, and the suspend / resume / remove / deferred-remove state machine.
//
// Copyright (C) 2026 The LikeOS Project

#include <kernel/dev/md/dm_int.h>
#include "kfake.h"

static int g_checks, g_failed;

#define CHECK(c)                                                          \
	do {                                                              \
		g_checks++;                                               \
		if (!(c)) {                                               \
			g_failed++;                                       \
			fprintf(stderr, "%s:%d: CHECK(%s) failed\n",      \
				__FILE__, __LINE__, #c);                  \
		}                                                         \
	} while (0)
#define CHECK_EQ(a, b)                                                       \
	do {                                                                 \
		long long __a = (long long)(a), __b = (long long)(b);       \
		g_checks++;                                                  \
		if (__a != __b) {                                            \
			g_failed++;                                          \
			fprintf(stderr, "%s:%d: %s == %lld, expected %lld\n", \
				__FILE__, __LINE__, #a, __a, __b);           \
		}                                                            \
	} while (0)

/* ==========================================================================
 * Harness
 * ========================================================================== */

static uint8_t g_buf[1 << 16] __attribute__((aligned(8)));
#define H ((struct dm_ioctl *)g_buf)
static struct dm_ctl_file g_file;
static long g_base_allocs;
static size_t g_spec_off;

static void ioc_init(size_t size, const char *name, const char *uuid,
		     uint32_t flags)
{
	memset(g_buf, 0, sizeof(g_buf));
	H->version[0] = 4;
	H->version[1] = 0;
	H->version[2] = 0;
	H->data_size = (uint32_t)size;
	H->data_start = sizeof(struct dm_ioctl);
	H->flags = flags;
	if (name)
		snprintf(H->name, sizeof(H->name), "%s", name);
	if (uuid)
		snprintf(H->uuid, sizeof(H->uuid), "%s", uuid);
	g_spec_off = sizeof(struct dm_ioctl);
}

static long ioc(unsigned long cmd)
{
	return dm_ctl_ioctl(&g_file, cmd, g_buf);
}

/* Append a target spec as a caller lays them out. */
static void spec_add(uint64_t start, uint64_t len, const char *type,
		     const char *params)
{
	struct dm_target_spec *sp = (struct dm_target_spec *)(g_buf + g_spec_off);
	size_t n;

	memset(sp, 0, sizeof(*sp));
	sp->sector_start = start;
	sp->length = len;
	strncpy(sp->target_type, type, sizeof(sp->target_type));
	strcpy((char *)(sp + 1), params);
	n = sizeof(*sp) + strlen(params) + 1;
	n = (n + 7) & ~(size_t)7;
	sp->next = (uint32_t)n;
	g_spec_off += n;
	H->target_count++;
}

static long dev_create(const char *name, const char *uuid)
{
	ioc_init(16384, name, uuid, 0);
	return ioc(DM_DEV_CREATE);
}

static long dev_load(const char *name, uint32_t flags, int n, ...)
{
	va_list ap;

	ioc_init(16384, name, NULL, flags);
	va_start(ap, n);
	for (int i = 0; i < n; i++) {
		uint64_t s = va_arg(ap, uint64_t);
		uint64_t l = va_arg(ap, uint64_t);
		const char *t = va_arg(ap, const char *);
		const char *p = va_arg(ap, const char *);

		spec_add(s, l, t, p);
	}
	va_end(ap);
	return ioc(DM_TABLE_LOAD);
}

static long dev_simple(const char *name, unsigned long cmd, uint32_t flags)
{
	ioc_init(16384, name, NULL, flags);
	return ioc(cmd);
}

static long dev_resume(const char *name)
{
	return dev_simple(name, DM_DEV_SUSPEND, 0);
}

static long dev_suspend(const char *name)
{
	return dev_simple(name, DM_DEV_SUSPEND, DM_SUSPEND_FLAG);
}

static long dev_remove(const char *name, uint32_t flags)
{
	return dev_simple(name, DM_DEV_REMOVE, flags);
}

static struct mapped_device *md_of(const char *name)
{
	struct mapped_device *md = dm_find_name(name);

	if (md)
		dm_put(md); /* the device list keeps it while it exists */
	return md;
}

static void begin(const char *what)
{
	fprintf(stderr, "-- %s\n", what);
	g_base_allocs = g_kshim_allocs;
	g_kshim_warns = 0;
	g_kshim_signal = 0;
	g_kshim_root = 1;
	g_kshim_user_fault = -1;
	g_kshim_in_irq = 0;
	g_kfake_dm_depth_max = 0;
	g_kfake_plugged_submits = 0;
	for (int i = 0; i < 4; i++)
		kfake_setup(i, 512, 4096);
}

static void end(void)
{
	dm_remove_all(0);
	kfake_complete_all();
	kshim_run_system_work();
	CHECK_EQ(kfake_deferred_count(), 0);
	CHECK_EQ(kfake_links(), 0);
	CHECK_EQ(kfake_live_requests(), 0);
	CHECK_EQ(g_kshim_allocs, g_base_allocs);
	CHECK_EQ(g_kshim_warns, 0);
	CHECK_EQ(g_disk_registry_mutex.m.held, 0);
	CHECK(g_kshim_task.dm_submit_frame == NULL);
	CHECK(g_kshim_task.plug == NULL);
	CHECK_EQ(g_kfake_dm_depth, 0);
	CHECK_EQ(kshim_pump(), 0); /* no work item left pending */
	kfake_teardown();
}

/* I/O to a mapped device. */
struct io_res {
	int done;
	int status;
	uint32_t resid;
};

static void io_end(struct blk_request *rq, int st)
{
	struct io_res *r = (struct io_res *)rq->private_data;

	r->done++;
	r->status = st;
	r->resid = rq->resid_bytes;
}

/* Build a request on the mapped device with an irregular sg list (pieces
 * of 1536, 512, 3584 ... bytes) to exercise slicing. */
static struct blk_request *mk_io(struct mapped_device *md, enum blk_op op,
				 uint64_t sector, uint32_t count, uint8_t *buf,
				 struct io_res *r)
{
	struct blk_request *rq =
		blk_request_alloc(&md->disk->bdev, op, sector, count);
	static const uint32_t pieces[] = { 1536, 512, 3584, 1024, 2560 };
	uint64_t bytes = blk_op_has_data(op) ?
				 (uint64_t)count * md->disk->bdev.sector_size :
				 0;
	uint64_t off = 0;
	int k = 0;

	memset(r, 0, sizeof(*r));
	rq->end_io = io_end;
	rq->private_data = r;
	while (off < bytes) {
		uint64_t n = pieces[k++ % 5];

		if (n > bytes - off)
			n = bytes - off;
		if (blk_request_add_buf(rq, buf + off, (uint32_t)n))
			abort();
		off += n;
	}
	return rq;
}

static int run_io(struct mapped_device *md, enum blk_op op, uint64_t sector,
		  uint32_t count, uint8_t *buf, uint32_t *resid)
{
	struct io_res r;
	struct blk_request *rq = mk_io(md, op, sector, count, buf, &r);
	int st;

	st = dm_submit(md->disk, rq);
	if (st) {
		blk_request_free(rq);
		return st;
	}
	kfake_complete_all();
	CHECK_EQ(r.done, 1);
	st = r.status;
	if (resid)
		*resid = r.resid;
	blk_request_free(rq);
	return st;
}

/* I/O that must complete inside dm_submit: nothing is run for it. */
static int run_io_nopump(struct mapped_device *md, enum blk_op op,
			 uint64_t sector, uint32_t count, uint8_t *buf)
{
	struct io_res r;
	struct blk_request *rq = mk_io(md, op, sector, count, buf, &r);
	int st;

	st = dm_submit(md->disk, rq);
	if (!st) {
		CHECK_EQ(r.done, 1);
		st = r.status;
	}
	blk_request_free(rq);
	return st;
}

static void fill(uint8_t *p, size_t n, unsigned seed)
{
	for (size_t i = 0; i < n; i++)
		p[i] = (uint8_t)((i * 131u + seed * 7u + (i >> 9)) & 0xFF);
}

/* ==========================================================================
 * Pure parts
 * ========================================================================== */

static void test_parsers(void)
{
	uint64_t v;
	uint32_t ma, mi;
	char s[64], *argv[8];
	int argc;

	begin("parsers");
	CHECK_EQ(dm_parse_u64("0", &v), 0);
	CHECK_EQ(v, 0);
	CHECK_EQ(dm_parse_u64("18446744073709551615", &v), 0);
	CHECK(v == 0xFFFFFFFFFFFFFFFFull);
	CHECK_EQ(dm_parse_u64("18446744073709551616", &v), -EINVAL);
	CHECK_EQ(dm_parse_u64("", &v), -EINVAL);
	CHECK_EQ(dm_parse_u64("12a", &v), -EINVAL);
	CHECK_EQ(dm_parse_u64("-1", &v), -EINVAL);
	CHECK_EQ(dm_parse_u64(" 1", &v), -EINVAL);

	CHECK_EQ(dm_parse_devt("8:1", &ma, &mi), 1);
	CHECK(ma == 8 && mi == 1);
	CHECK_EQ(dm_parse_devt("4095:1048575", &ma, &mi), 1);
	CHECK_EQ(dm_parse_devt("4096:0", &ma, &mi), -EINVAL);
	CHECK_EQ(dm_parse_devt("8:1048576", &ma, &mi), -EINVAL);
	CHECK_EQ(dm_parse_devt("99999999999:1", &ma, &mi), -EINVAL);
	CHECK_EQ(dm_parse_devt("8:", &ma, &mi), 0);
	CHECK_EQ(dm_parse_devt(":1", &ma, &mi), 0);
	CHECK_EQ(dm_parse_devt("8:1x", &ma, &mi), 0);
	CHECK_EQ(dm_parse_devt("/dev/sda1", &ma, &mi), 0);

	strcpy(s, "  a b\\ c\t\\\\d  e\\");
	CHECK_EQ(dm_split_args(s, &argc, argv, 8), 0);
	CHECK_EQ(argc, 4);
	CHECK(!strcmp(argv[0], "a"));
	CHECK(!strcmp(argv[1], "b c"));
	CHECK(!strcmp(argv[2], "\\d"));
	CHECK(!strcmp(argv[3], "e\\"));
	strcpy(s, "   ");
	CHECK_EQ(dm_split_args(s, &argc, argv, 8), 0);
	CHECK_EQ(argc, 0);
	strcpy(s, "1 2 3");
	CHECK_EQ(dm_split_args(s, &argc, argv, 2), -EINVAL);

	{
		char b[8];
		struct dm_emit e = { b, sizeof(b), 0, 0 };

		dm_emit(&e, "%s", "abc");
		dm_emit(&e, "%d", 1234);
		CHECK(!e.overflow);
		CHECK(!strcmp(b, "abc1234"));
		dm_emit(&e, "x");
		CHECK(e.overflow);
		CHECK_EQ(strlen(b), 7);
	}

	CHECK(dm_name_valid("ubuntu--vg-ubuntu--lv", 0));
	CHECK(!dm_name_valid("", 0));
	CHECK(!dm_name_valid(".", 0));
	CHECK(!dm_name_valid("..", 0));
	CHECK(!dm_name_valid("control", 0));
	CHECK(!dm_name_valid("a/b", 0));
	CHECK(!dm_name_valid("a\nb", 0));
	CHECK(dm_name_valid("", 1));
	CHECK(dm_name_valid("LVM-a/b", 1));
	CHECK(!dm_name_valid("LVM-\x7f", 1));
	{
		char n[DM_NAME_LEN + 1];

		memset(n, 'a', sizeof(n));
		n[DM_NAME_LEN - 1] = 0;
		CHECK(dm_name_valid(n, 0)); /* 127 characters */
		n[DM_NAME_LEN - 1] = 'a';
		n[DM_NAME_LEN] = 0;
		CHECK(!dm_name_valid(n, 0)); /* 128 */
	}
	end();
}

/* The model: sector `off' of a striped target lives on stripe
 * (off / chunk) % N at (off / chunk / N) * chunk + off % chunk. */
static void model_locate(uint64_t off, uint64_t chunk, uint32_t n,
			 uint32_t *s, uint64_t *dev)
{
	*s = (uint32_t)((off / chunk) % n);
	*dev = (off / chunk / n) * chunk + off % chunk;
}

static void test_stripe_math(void)
{
	begin("striped arithmetic");
	for (uint32_t n = 1; n <= 5; n++)
		for (uint64_t chunk = 1; chunk <= 7; chunk++) {
			uint64_t total = chunk * n * 4;

			for (uint64_t off = 0; off < total; off++) {
				uint32_t s, ms;
				uint64_t dev, left, mdev;

				dm_stripe_locate(off, chunk, n, &s, &dev, &left);
				model_locate(off, chunk, n, &ms, &mdev);
				CHECK(s == ms && dev == mdev);
				CHECK(left == chunk - off % chunk);
			}
			for (uint64_t off = 0; off < total; off++)
				for (uint64_t len = 0; off + len <= total;
				     len++) {
					for (uint32_t st = 0; st < n; st++) {
						uint64_t a, b, lo = ~0ull, hi = 0;
						uint64_t cnt = 0;

						dm_stripe_range(off, len, chunk, n,
								st, &a, &b);
						for (uint64_t x = off;
						     x < off + len; x++) {
							uint32_t ms;
							uint64_t md;

							model_locate(x, chunk, n,
								     &ms, &md);
							if (ms != st)
								continue;
							cnt++;
							if (md < lo)
								lo = md;
							if (md + 1 > hi)
								hi = md + 1;
						}
						if (!cnt) {
							if (a != b)
								CHECK(a == b);
						} else if (a != lo || b != hi ||
							   b - a != cnt) {
							CHECK(a == lo && b == hi &&
							      b - a == cnt);
						}
					}
				}
		}
	/* 64-bit: offsets near the top, odd chunk and stripe count */
	{
		uint64_t chunk = 3, off = (1ull << 62) + 12345;
		uint32_t n = 7, s;
		uint64_t dev, left;
		unsigned __int128 k = off / chunk;

		dm_stripe_locate(off, chunk, n, &s, &dev, &left);
		CHECK(s == (uint32_t)(k % n));
		CHECK(dev == (uint64_t)((k / n) * chunk + off % chunk));
		CHECK(left == chunk - off % chunk);
	}
	end();
}

/* ==========================================================================
 * The control interface
 * ========================================================================== */

static void test_version_and_header(void)
{
	begin("version, header, copies");
	ioc_init(16384, NULL, NULL, 0);
	CHECK_EQ(ioc(DM_VERSION), 0);
	CHECK(H->version[0] == 4 && H->version[1] == DM_VERSION_MINOR &&
	      H->version[2] == DM_VERSION_PATCHLEVEL);
	/* newer minor than ours, other major: refused, ours written */
	ioc_init(16384, NULL, NULL, 0);
	H->version[1] = DM_VERSION_MINOR + 1;
	CHECK_EQ(ioc(DM_VERSION), -EINVAL);
	CHECK_EQ(H->version[1], DM_VERSION_MINOR);
	ioc_init(16384, NULL, NULL, 0);
	H->version[0] = 5;
	CHECK_EQ(ioc(DM_LIST_DEVICES), -EINVAL);
	CHECK_EQ(H->version[0], 4);
	/* exactly ours, and the minimums callers send */
	ioc_init(16384, NULL, NULL, 0);
	H->version[1] = DM_VERSION_MINOR;
	CHECK_EQ(ioc(DM_LIST_DEVICES), 0);
	/* not root */
	g_kshim_root = 0;
	ioc_init(16384, NULL, NULL, 0);
	CHECK_EQ(ioc(DM_VERSION), -EACCES);
	g_kshim_root = 1;
	/* another ioctl type, an unknown command */
	CHECK_EQ(dm_ctl_ioctl(&g_file, _IOWR('X', 0, struct dm_ioctl), g_buf),
		 -ENOTTY);
	ioc_init(16384, NULL, NULL, 0);
	CHECK_EQ(dm_ctl_ioctl(&g_file, _IOWR(DM_IOCTL, 40, struct dm_ioctl),
			      g_buf),
		 -ENOTTY);
	/* data_size below the header */
	ioc_init(304, NULL, NULL, 0);
	CHECK_EQ(ioc(DM_LIST_DEVICES), -EINVAL);
	ioc_init(DM_MAX_DATA_SIZE + 1u, NULL, NULL, 0);
	CHECK_EQ(ioc(DM_LIST_DEVICES), -ENOMEM);
	/* faulting user memory */
	ioc_init(16384, NULL, NULL, 0);
	g_kshim_user_fault = 100;
	CHECK_EQ(ioc(DM_LIST_DEVICES), -EFAULT);
	g_kshim_user_fault = -1;
	/* name and uuid both: refused except at create */
	ioc_init(16384, "a", "b", 0);
	CHECK_EQ(ioc(DM_DEV_STATUS), -EINVAL);
	CHECK_EQ(dev_create("", NULL), -EINVAL);
	/* a header-only command copies back the header only */
	CHECK_EQ(dev_create("vol", NULL), 0);
	ioc_init(16384, "vol", NULL, 0);
	memset(g_buf + 305, 0xEE, 1000);
	CHECK_EQ(ioc(DM_DEV_STATUS), 0);
	CHECK_EQ(g_buf[305], 0xEE);
	CHECK_EQ(g_buf[1304], 0xEE);
	CHECK_EQ(H->data_size, 305);
	/* output flags from the caller are not echoed */
	ioc_init(16384, "vol", NULL,
		 DM_BUFFER_FULL_FLAG | DM_UEVENT_GENERATED_FLAG |
			 DM_DATA_OUT_FLAG);
	CHECK_EQ(ioc(DM_DEV_STATUS), 0);
	CHECK(!(H->flags & (DM_BUFFER_FULL_FLAG | DM_UEVENT_GENERATED_FLAG |
			    DM_DATA_OUT_FLAG)));
	/* lookups: unknown name, by uuid, by dev; name with dev refused */
	CHECK_EQ(dev_simple("nope", DM_DEV_STATUS, 0), -ENXIO);
	ioc_init(16384, NULL, NULL, 0);
	H->dev = kdev_encode(DM_MAJOR, 0);
	CHECK_EQ(ioc(DM_DEV_STATUS), 0);
	CHECK(!strcmp(H->name, "vol"));
	ioc_init(16384, "vol", NULL, 0);
	H->dev = kdev_encode(DM_MAJOR, 0);
	CHECK_EQ(ioc(DM_DEV_STATUS), -ENXIO);
	ioc_init(16384, NULL, NULL, 0);
	H->dev = kdev_encode(8, 0);
	CHECK_EQ(ioc(DM_DEV_STATUS), -ENXIO);
	/* secure data: the caller's buffer is wiped */
	ioc_init(16384, "vol", NULL, DM_SECURE_DATA_FLAG);
	spec_add(0, 8, "linear", "/dev/fake0 0");
	CHECK_EQ(ioc(DM_TABLE_LOAD), 0);
	CHECK_EQ(g_buf[sizeof(struct dm_ioctl) + 40], 0);
	CHECK_EQ(g_buf[1000], 0);
	end();
}

static void test_create_list(void)
{
	struct dm_name_list *nl;
	uint32_t *ev;

	begin("create, names, list");
	/* empty list: one dev of 0 comes back even over garbage */
	ioc_init(16384, NULL, NULL, 0);
	memset(g_buf + 312, 0xFF, 64);
	CHECK_EQ(ioc(DM_LIST_DEVICES), 0);
	CHECK_EQ(H->data_size, 312 + 8);
	CHECK_EQ(((struct dm_name_list *)(g_buf + 312))->dev, 0);

	CHECK_EQ(dev_create("vg-lv", "LVM-abc"), 0);
	CHECK_EQ(kdev_major(H->dev), DM_MAJOR);
	CHECK_EQ(kdev_minor(H->dev), 0);
	CHECK_EQ(H->open_count, 0);
	CHECK(!(H->flags & (DM_ACTIVE_PRESENT_FLAG | DM_INACTIVE_PRESENT_FLAG)));
	CHECK_EQ(dev_create("vg-lv", NULL), -EBUSY);
	CHECK_EQ(dev_create("other", "LVM-abc"), -EBUSY);
	CHECK_EQ(dev_create("a/b", NULL), -EINVAL);
	CHECK_EQ(dev_create("control", NULL), -EINVAL);
	CHECK_EQ(dev_create("..", NULL), -EINVAL);
	CHECK_EQ(dev_create("tab\tname", NULL), -EINVAL);
	/* persistent minors */
	ioc_init(16384, "fixed", NULL, DM_PERSISTENT_DEV_FLAG);
	H->dev = kdev_encode(DM_MAJOR, 300);
	CHECK_EQ(ioc(DM_DEV_CREATE), 0);
	CHECK_EQ(kdev_minor(H->dev), 300);
	ioc_init(16384, "fixed2", NULL, DM_PERSISTENT_DEV_FLAG);
	H->dev = kdev_encode(DM_MAJOR, 300);
	CHECK_EQ(ioc(DM_DEV_CREATE), -EBUSY);
	ioc_init(16384, "fixed3", NULL, DM_PERSISTENT_DEV_FLAG);
	H->dev = kdev_encode(DM_MAJOR, DM_MAX_MINOR + 1);
	CHECK_EQ(ioc(DM_DEV_CREATE), -EINVAL);
	/* the lowest free minor */
	CHECK_EQ(dev_create("third", NULL), 0);
	CHECK_EQ(kdev_minor(H->dev), 1);
	CHECK(!strcmp(md_of("vg-lv")->disk->map_name, "vg-lv"));
	CHECK(!strcmp(md_of("vg-lv")->disk->map_uuid, "LVM-abc"));
	CHECK_EQ(md_of("vg-lv")->disk->map_alias, 1);

	/* BUFFER_FULL, then the whole list (by minor) with uuids */
	ioc_init(312 + 40, NULL, NULL, DM_UUID_FLAG);
	CHECK_EQ(ioc(DM_LIST_DEVICES), 0);
	CHECK(H->flags & DM_BUFFER_FULL_FLAG);
	ioc_init(16384, NULL, NULL, DM_UUID_FLAG);
	CHECK_EQ(ioc(DM_LIST_DEVICES), 0);
	CHECK(!(H->flags & DM_BUFFER_FULL_FLAG));
	nl = (struct dm_name_list *)(g_buf + H->data_start);
	CHECK_EQ(H->data_start, 312);
	CHECK(!strcmp(nl->name, "vg-lv"));
	CHECK_EQ(kdev_minor(nl->dev), 0);
	ev = (uint32_t *)((char *)nl +
			  ((offsetof(struct dm_name_list, name) +
			    strlen(nl->name) + 1 + 7) & ~7ul));
	CHECK_EQ(ev[0], 0);
	CHECK_EQ(ev[1], DM_NAME_LIST_FLAG_HAS_UUID);
	CHECK(!strcmp((char *)(ev + 2), "LVM-abc"));
	CHECK(nl->next != 0);
	nl = (struct dm_name_list *)((char *)nl + nl->next);
	CHECK(!strcmp(nl->name, "third"));
	ev = (uint32_t *)((char *)nl +
			  ((offsetof(struct dm_name_list, name) +
			    strlen(nl->name) + 1 + 7) & ~7ul));
	CHECK_EQ(ev[1], DM_NAME_LIST_FLAG_DOES_NOT_HAVE_UUID);
	nl = (struct dm_name_list *)((char *)nl + nl->next);
	CHECK(!strcmp(nl->name, "fixed"));
	CHECK_EQ(nl->next, 0);
	/* the last entry: name, event_nr/flags, no uuid -- the end */
	CHECK_EQ((char *)nl - (char *)g_buf + 24 + 8, (long)H->data_size);

	/* rename */
	ioc_init(16384, "third", NULL, 0);
	strcpy((char *)g_buf + 312, "vg-lv");
	CHECK_EQ(ioc(DM_DEV_RENAME), -EBUSY);
	ioc_init(16384, "third", NULL, 0);
	strcpy((char *)g_buf + 312, "x/y");
	CHECK_EQ(ioc(DM_DEV_RENAME), -EINVAL);
	ioc_init(16384, "third", NULL, 0);
	H->data_start = 200;
	CHECK_EQ(ioc(DM_DEV_RENAME), -EINVAL);
	ioc_init(400, "third", NULL, 0);
	memset(g_buf + 312, 'a', 400 - 312);
	CHECK_EQ(ioc(DM_DEV_RENAME), -EINVAL); /* no NUL in the buffer */
	ioc_init(16384, "third", NULL, 0);
	strcpy((char *)g_buf + 312, "renamed");
	CHECK_EQ(ioc(DM_DEV_RENAME), 0);
	CHECK(H->flags & DM_UEVENT_GENERATED_FLAG);
	CHECK(md_of("third") == NULL);
	CHECK(!strcmp(md_of("renamed")->disk->map_name, "renamed"));
	/* uuid: set once */
	ioc_init(16384, "renamed", NULL, DM_UUID_FLAG);
	strcpy((char *)g_buf + 312, "LVM-xyz");
	CHECK_EQ(ioc(DM_DEV_RENAME), 0);
	CHECK(!strcmp(md_of("renamed")->uuid, "LVM-xyz"));
	ioc_init(16384, "renamed", NULL, DM_UUID_FLAG);
	strcpy((char *)g_buf + 312, "LVM-other");
	CHECK_EQ(ioc(DM_DEV_RENAME), -EINVAL);
	ioc_init(16384, "fixed", NULL, DM_UUID_FLAG);
	strcpy((char *)g_buf + 312, "LVM-xyz");
	CHECK_EQ(ioc(DM_DEV_RENAME), -EBUSY);

	/* removal frees the minor for the next device */
	CHECK_EQ(dev_remove("vg-lv", 0), 0);
	CHECK(H->flags & DM_UEVENT_GENERATED_FLAG);
	CHECK_EQ(dev_remove("vg-lv", 0), -ENXIO);
	CHECK_EQ(dev_create("again", NULL), 0);
	CHECK_EQ(kdev_minor(H->dev), 0);
	end();
}

static void test_versions(void)
{
	struct dm_target_versions *v;
	const char *names[] = { "linear", "striped", "error", "zero" };
	const uint32_t vers[4][3] = {
		{ 1, 4, 0 }, { 1, 6, 0 }, { 1, 6, 0 }, { 1, 2, 0 }
	};

	begin("target versions");
	ioc_init(312 + 20, NULL, NULL, 0);
	CHECK_EQ(ioc(DM_LIST_VERSIONS), 0);
	CHECK(H->flags & DM_BUFFER_FULL_FLAG);
	ioc_init(16384, NULL, NULL, 0);
	CHECK_EQ(ioc(DM_LIST_VERSIONS), 0);
	v = (struct dm_target_versions *)(g_buf + H->data_start);
	for (int i = 0; i < 4; i++) {
		CHECK(!strcmp(v->name, names[i]));
		CHECK(!memcmp(v->version, vers[i], sizeof(vers[i])));
		CHECK_EQ((uintptr_t)v % 8, 0);
		if (i < 3) {
			CHECK(v->next != 0);
			v = (struct dm_target_versions *)((char *)v + v->next);
		} else {
			CHECK_EQ(v->next, 0);
		}
	}
	CHECK((char *)v - (char *)g_buf < (long)H->data_size);
	ioc_init(16384, "striped", NULL, 0);
	CHECK_EQ(ioc(DM_GET_TARGET_VERSION), 0);
	v = (struct dm_target_versions *)(g_buf + H->data_start);
	CHECK(!strcmp(v->name, "striped") && v->version[1] == 6 && !v->next);
	ioc_init(16384, "mirror", NULL, 0);
	CHECK_EQ(ioc(DM_GET_TARGET_VERSION), -EINVAL);
	end();
}

/* ==========================================================================
 * Tables
 * ========================================================================== */

static void test_table_validation(void)
{
	begin("table validation");
	CHECK_EQ(dev_create("t", NULL), 0);
	/* gaps, zero length, unknown types, bad arguments */
	CHECK_EQ(dev_load("t", 0, 2, 0ull, 10ull, "linear", "8:0 0", 20ull,
			  10ull, "linear", "8:0 0"),
		 -EINVAL);
	CHECK_EQ(dev_load("t", 0, 1, 0ull, 0ull, "zero", ""), -EINVAL);
	CHECK_EQ(dev_load("t", 0, 1, 0ull, 8ull, "mirror", ""), -EINVAL);
	CHECK_EQ(dev_load("t", 0, 1, 0ull, 8ull, "linear", "8:0"), -EINVAL);
	CHECK_EQ(dev_load("t", 0, 1, 0ull, 8ull, "linear", "8:0 x"), -EINVAL);
	CHECK_EQ(dev_load("t", 0, 1, 0ull, 8ull, "zero", "1"), -EINVAL);
	CHECK_EQ(dev_load("t", 0, 1, 0ull, 8ull, "linear", "9:0 0"), -ENXIO);
	CHECK_EQ(dev_load("t", 0, 1, 0ull, 8ull, "linear", "/dev/none 0"),
		 -ENODEV);
	/* too small, overflowing */
	CHECK_EQ(dev_load("t", 0, 1, 0ull, 8ull, "linear", "8:0 4090"),
		 -EINVAL);
	CHECK_EQ(dev_load("t", 0, 1, 0ull, 8ull, "linear",
			  "8:0 18446744073709551615"),
		 -EINVAL);
	/* striped: count, chunk, divisibility, destinations */
	CHECK_EQ(dev_load("t", 0, 1, 0ull, 12ull, "striped",
			  "0 4 8:0 0"), -EINVAL);
	CHECK_EQ(dev_load("t", 0, 1, 0ull, 12ull, "striped",
			  "2 0 8:0 0 8:16 0"), -EINVAL);
	CHECK_EQ(dev_load("t", 0, 1, 0ull, 13ull, "striped",
			  "2 3 8:0 0 8:16 0"), -EINVAL);
	CHECK_EQ(dev_load("t", 0, 1, 0ull, 12ull, "striped",
			  "2 4 8:0 0 8:16 0"), -EINVAL);
	CHECK_EQ(dev_load("t", 0, 1, 0ull, 12ull, "striped", "2 3 8:0 0"),
		 -EINVAL);
	/* a device that someone else has claimed */
	g_fake[2].disk.bdev.holder = (void *)&g_fake;
	CHECK_EQ(dev_load("t", 0, 1, 0ull, 8ull, "linear", "8:32 0"), -EBUSY);
	g_fake[2].disk.bdev.holder = NULL;
	/* 4096-byte blocks: device start and target edges aligned */
	kfake_setup(3, 4096, 512);
	CHECK_EQ(dev_load("t", 0, 1, 0ull, 8ull, "linear", "8:48 1"),
		 -EINVAL);
	CHECK_EQ(dev_load("t", 0, 1, 0ull, 12ull, "linear", "8:48 8"),
		 -EINVAL);
	CHECK_EQ(dev_load("t", 0, 2, 0ull, 4ull, "zero", "", 4ull, 8ull,
			  "linear", "8:48 8"),
		 -EINVAL);
	CHECK_EQ(dev_load("t", 0, 1, 0ull, 16ull, "linear", "8:48 8"), 0);
	CHECK_EQ(md_of("t")->inactive->lbs, 4096);
	/* striped chunk not a multiple of the block */
	CHECK_EQ(dev_load("t", 0, 1, 0ull, 24ull, "striped",
			  "2 4 8:48 0 8:48 64"),
		 -EINVAL);
	/* spec layout: next overlapping, out of the buffer, misaligned,
	 * parameters without a NUL, no targets, absurd counts */
	ioc_init(16384, "t", NULL, 0);
	spec_add(0, 8, "zero", "");
	H->data_start = 300;
	CHECK_EQ(ioc(DM_TABLE_LOAD), -EINVAL);
	ioc_init(16384, "t", NULL, 0);
	spec_add(0, 8, "zero", "");
	spec_add(8, 8, "zero", "");
	((struct dm_target_spec *)(g_buf + 312))->next = 8;
	CHECK_EQ(ioc(DM_TABLE_LOAD), -EINVAL);
	ioc_init(16384, "t", NULL, 0);
	spec_add(0, 8, "zero", "");
	spec_add(8, 8, "zero", "");
	((struct dm_target_spec *)(g_buf + 312))->next = 16380;
	CHECK_EQ(ioc(DM_TABLE_LOAD), -EINVAL);
	ioc_init(16384, "t", NULL, 0);
	spec_add(0, 8, "zero", "");
	spec_add(8, 8, "zero", "");
	((struct dm_target_spec *)(g_buf + 312))->next = 41;
	CHECK_EQ(ioc(DM_TABLE_LOAD), -EINVAL);
	ioc_init(312 + 48, "t", NULL, 0);
	spec_add(0, 8, "zero", "");
	memset(g_buf + 312 + 40, 'x', 8);
	CHECK_EQ(ioc(DM_TABLE_LOAD), -EINVAL);
	ioc_init(16384, "t", NULL, 0);
	CHECK_EQ(ioc(DM_TABLE_LOAD), -EINVAL);
	ioc_init(16384, "t", NULL, 0);
	spec_add(0, 8, "zero", "");
	H->target_count = 1000000;
	CHECK_EQ(ioc(DM_TABLE_LOAD), -EINVAL);
	/* a 16-character type name without a NUL */
	ioc_init(16384, "t", NULL, 0);
	spec_add(0, 8, "zero", "");
	memcpy(((struct dm_target_spec *)(g_buf + 312))->target_type,
	       "zerozerozerozero", 16);
	CHECK_EQ(ioc(DM_TABLE_LOAD), -EINVAL);
	/* failures left nothing behind: only the good table holds 8:48 */
	CHECK_EQ(g_fake[0].disk.bdev.open_count, 0);
	CHECK(g_fake[0].disk.bdev.holder == NULL);
	CHECK_EQ(g_fake[3].disk.bdev.open_count, 1);
	CHECK_EQ(dev_simple("t", DM_TABLE_CLEAR, 0), 0);
	CHECK(!(H->flags & DM_INACTIVE_PRESENT_FLAG));
	CHECK_EQ(g_fake[3].disk.bdev.open_count, 0);
	CHECK(g_fake[3].disk.bdev.holder == NULL);
	end();
}

static void test_limits(void)
{
	struct blk_limits *l;

	begin("stacked limits");
	g_fake[0].disk.limits.max_discard_sectors = 1000;
	g_fake[0].disk.limits.discard_granularity = 4096;
	g_fake[0].disk.limits.max_write_zeroes_sectors = 500;
	g_fake[0].disk.limits.write_cache = 1;
	g_fake[0].disk.limits.fua = 1;
	g_fake[1].disk.limits.max_discard_sectors = 600;
	g_fake[1].disk.limits.discard_granularity = 512;
	g_fake[1].disk.limits.max_hw_sectors = 64;
	g_fake[1].disk.limits.max_sectors = 0;
	g_fake[1].disk.limits.rotational = 1;
	CHECK_EQ(dev_create("s", NULL), 0);
	CHECK_EQ(dev_load("s", 0, 1, 0ull, 24ull, "striped",
			  "2 6 8:0 0 8:16 0"),
		 0);
	l = &md_of("s")->inactive->limits;
	CHECK_EQ(l->logical_block_size, 512);
	CHECK_EQ(l->max_hw_sectors, 64);
	CHECK_EQ(l->max_sectors, 64);
	CHECK_EQ(l->max_discard_sectors, 600);
	CHECK_EQ(l->discard_granularity, 4096);
	CHECK_EQ(l->max_write_zeroes_sectors, 0); /* not on both */
	CHECK_EQ(l->write_cache, 1);
	CHECK_EQ(l->fua, 1);
	CHECK_EQ(l->rotational, 1);
	CHECK_EQ(l->io_min, 6 * 512);
	CHECK_EQ(l->io_opt, 12 * 512);
	CHECK_EQ(l->queue_depth, DM_QUEUE_DEPTH);
	CHECK_EQ(dev_resume("s"), 0);
	CHECK_EQ(md_of("s")->disk->limits.max_hw_sectors, 64);
	CHECK_EQ(md_of("s")->disk->capacity, 24);
	/* a virtual boundary below: segments of any length */
	g_fake[2].disk.limits.virt_boundary_mask = 4095;
	g_fake[2].disk.limits.max_segment_size = 0xFFFFFFFFu;
	CHECK_EQ(dev_create("vb", NULL), 0);
	CHECK_EQ(dev_load("vb", 0, 2, 0ull, 8ull, "linear", "8:0 0", 8ull,
			  8ull, "linear", "8:32 0"),
		 0);
	CHECK_EQ(md_of("vb")->inactive->limits.virt_boundary_mask, 4095);
	CHECK_EQ(md_of("vb")->inactive->limits.max_segment_size, 0xFFFFFFFFu);
	/* only zero/error targets */
	CHECK_EQ(dev_create("z", NULL), 0);
	CHECK_EQ(dev_load("z", 0, 2, 0ull, 8ull, "zero", "", 8ull, 8ull,
			  "error", "ignored args"),
		 0);
	l = &md_of("z")->inactive->limits;
	CHECK(l->max_discard_sectors > 0);
	CHECK(l->max_write_zeroes_sectors > 0);
	/* 4096-byte device below: sector-counted limits in its blocks */
	kfake_setup(3, 4096, 512);
	g_fake[3].disk.limits.max_hw_sectors = 32; /* 4K blocks: 256 sectors */
	CHECK_EQ(dev_create("big", NULL), 0);
	CHECK_EQ(dev_load("big", 0, 1, 0ull, 64ull, "linear", "8:48 0"), 0);
	l = &md_of("big")->inactive->limits;
	CHECK_EQ(l->logical_block_size, 4096);
	CHECK_EQ(l->max_hw_sectors, 32);
	CHECK_EQ(dev_resume("big"), 0);
	CHECK_EQ(md_of("big")->disk->capacity, 8); /* in 4K blocks */
	CHECK_EQ(md_of("big")->disk->bdev.sector_size, 4096);
	end();
}

/* ==========================================================================
 * I/O
 * ========================================================================== */

static uint8_t g_io[1 << 16], g_io2[1 << 16];

static void test_linear_io(void)
{
	struct mapped_device *md;
	uint32_t resid;

	begin("linear I/O");
	CHECK_EQ(dev_create("lin", NULL), 0);
	CHECK_EQ(dev_load("lin", 0, 1, 0ull, 1024ull, "linear", "8:0 100"),
		 0);
	CHECK(H->flags & DM_INACTIVE_PRESENT_FLAG);
	CHECK(!(H->flags & DM_ACTIVE_PRESENT_FLAG));
	CHECK_EQ(g_fake[0].disk.bdev.open_count, 1);
	CHECK(g_fake[0].disk.bdev.holder != NULL);
	CHECK_EQ(g_fake[0].links, 1);
	md = md_of("lin");
	/* no table yet: I/O fails */
	CHECK_EQ(run_io(md, BLK_OP_READ, 0, 8, g_io, NULL), -EIO);
	CHECK_EQ(dev_resume("lin"), 0);
	CHECK(H->flags & DM_ACTIVE_PRESENT_FLAG);
	CHECK(!(H->flags & DM_INACTIVE_PRESENT_FLAG));
	CHECK(H->flags & DM_UEVENT_GENERATED_FLAG);
	CHECK_EQ(H->target_count, 1);
	CHECK_EQ(md->disk->capacity, 1024);
	CHECK(kfake_system_work_pending());
	kshim_run_system_work();
	CHECK_EQ(g_kfake_change_events >= 1, 1);
	CHECK_EQ(g_kfake_identity >= 1, 1);

	fill(g_io, 40 * 512, 1);
	CHECK_EQ(run_io(md, BLK_OP_WRITE, 13, 40, g_io, NULL), 0);
	CHECK(!memcmp(g_fake[0].data + (100 + 13) * 512, g_io, 40 * 512));
	memset(g_io2, 0, sizeof(g_io2));
	CHECK_EQ(run_io(md, BLK_OP_READ, 13, 40, g_io2, NULL), 0);
	CHECK(!memcmp(g_io, g_io2, 40 * 512));
	/* past the end */
	CHECK_EQ(run_io(md, BLK_OP_READ, 1020, 8, g_io2, &resid), -EIO);
	CHECK_EQ(resid, 8 * 512);
	/* a failing sector below: done up to it, the rest residue */
	g_fake[0].fail_lba = 100 + 20;
	g_fake[0].fail_count = 1;
	CHECK_EQ(run_io(md, BLK_OP_READ, 13, 40, g_io2, &resid), -EIO);
	CHECK_EQ(resid, (40 - 7) * 512);
	g_fake[0].fail_count = 0;
	/* a refused submission */
	g_fake[0].fail_sync = -ENODEV;
	CHECK_EQ(run_io(md, BLK_OP_WRITE, 0, 8, g_io, &resid), -EIO);
	CHECK_EQ(resid, 8 * 512);
	g_fake[0].fail_sync = 0;
	/* flush: to the one device */
	g_fake[0].submits[BLK_OP_FLUSH] = 0;
	CHECK_EQ(run_io(md, BLK_OP_FLUSH, 0, 0, NULL, NULL), 0);
	CHECK_EQ(g_fake[0].submits[BLK_OP_FLUSH], 1);
	/* discard without support below */
	CHECK_EQ(run_io(md, BLK_OP_DISCARD, 0, 8, NULL, NULL), -EOPNOTSUPP);
	/* table status */
	ioc_init(16384, "lin", NULL, DM_STATUS_TABLE_FLAG);
	CHECK_EQ(ioc(DM_TABLE_STATUS), 0);
	{
		struct dm_target_spec *sp =
			(struct dm_target_spec *)(g_buf + H->data_start);

		CHECK(!strcmp(sp->target_type, "linear"));
		CHECK_EQ(sp->length, 1024);
		CHECK(!strcmp((char *)(sp + 1), "8:0 100"));
	}
	/* deps */
	ioc_init(16384, "lin", NULL, 0);
	CHECK_EQ(ioc(DM_TABLE_DEPS), 0);
	{
		struct dm_target_deps *d =
			(struct dm_target_deps *)(g_buf + H->data_start);

		CHECK_EQ(d->count, 1);
		CHECK_EQ(d->dev[0], kdev_encode(8, 0));
		CHECK_EQ(H->data_size, 312 + 16);
	}
	ioc_init(312 + 8, "lin", NULL, 0);
	CHECK_EQ(ioc(DM_TABLE_DEPS), 0);
	CHECK(H->flags & DM_BUFFER_FULL_FLAG);
	/* read-only table: the disk goes read-only, the device opened so */
	CHECK_EQ(dev_load("lin", DM_READONLY_FLAG, 1, 0ull, 512ull, "linear",
			  "8:0 0"),
		 0);
	CHECK_EQ(dev_resume("lin"), 0);
	CHECK(H->flags & DM_READONLY_FLAG);
	CHECK_EQ(md->disk->capacity, 512);
	CHECK_EQ(g_fake[0].disk.bdev.open_count, 1);
	CHECK_EQ(g_fake[0].links, 1);
	end();
}

static void test_striped_io(void)
{
	struct mapped_device *md;
	const uint64_t chunk = 3, n = 3, len = 3 * 3 * 50, start[3] = { 0, 7,
									  64 };
	uint32_t resid;

	begin("striped I/O");
	CHECK_EQ(dev_create("str", NULL), 0);
	CHECK_EQ(dev_load("str", 0, 1, 0ull, len, "striped",
			  "3 3 8:0 0 /dev/fake1 7 8:32 64"),
		 0);
	CHECK_EQ(dev_resume("str"), 0);
	md = md_of("str");
	/* a write across many chunk edges, from an odd sector */
	fill(g_io, 101 * 512, 2);
	CHECK_EQ(run_io(md, BLK_OP_WRITE, 5, 101, g_io, NULL), 0);
	for (uint64_t x = 5; x < 5 + 101; x++) {
		uint32_t s;
		uint64_t dev;

		model_locate(x, chunk, (uint32_t)n, &s, &dev);
		CHECK(!memcmp(g_fake[s].data + (start[s] + dev) * 512,
			      g_io + (x - 5) * 512, 512));
	}
	memset(g_io2, 0, sizeof(g_io2));
	CHECK_EQ(run_io(md, BLK_OP_READ, 5, 101, g_io2, NULL), 0);
	CHECK(!memcmp(g_io, g_io2, 101 * 512));
	/* a failure on one stripe: residue from the first bad byte, and
	 * the stripe shows D */
	g_fake[1].fail_lba = 7 + 9;
	g_fake[1].fail_count = 1;
	CHECK_EQ(run_io(md, BLK_OP_READ, 0, 60, g_io2, &resid), -EIO);
	{
		uint64_t first = 60;

		for (uint64_t x = 0; x < 60; x++) {
			uint32_t s;
			uint64_t dev;

			model_locate(x, chunk, (uint32_t)n, &s, &dev);
			if (s == 1 && dev == 9) {
				first = x;
				break;
			}
		}
		CHECK_EQ(resid, (60 - first) * 512);
	}
	g_fake[1].fail_count = 0;
	ioc_init(16384, "str", NULL, 0);
	CHECK_EQ(ioc(DM_TABLE_STATUS), 0);
	CHECK(!strcmp((char *)(g_buf + H->data_start +
			       sizeof(struct dm_target_spec)),
		      "3 8:0 8:16 8:32 1 ADA"));
	ioc_init(16384, "str", NULL, DM_STATUS_TABLE_FLAG);
	CHECK_EQ(ioc(DM_TABLE_STATUS), 0);
	CHECK(!strcmp((char *)(g_buf + H->data_start +
			       sizeof(struct dm_target_spec)),
		      "3 3 8:0 0 8:16 7 8:32 64"));
	/* discard / write-zeroes: each stripe gets exactly its sectors */
	for (int i = 0; i < 3; i++) {
		g_fake[i].disk.limits.max_discard_sectors = 1u << 20;
		g_fake[i].disk.limits.max_write_zeroes_sectors = 1u << 20;
	}
	CHECK_EQ(dev_load("str", 0, 1, 0ull, len, "striped",
			  "3 3 8:0 0 /dev/fake1 7 8:32 64"),
		 0);
	CHECK_EQ(dev_resume("str"), 0);
	for (int i = 0; i < 3; i++)
		memset(g_fake[i].ranged, 0, sizeof(g_fake[i].ranged));
	CHECK_EQ(run_io(md, BLK_OP_DISCARD, 4, 77, NULL, NULL), 0);
	for (int i = 0; i < 3; i++)
		for (uint64_t s = 0; s < 400; s++) {
			int want = 0;

			if (s >= start[i])
				for (uint64_t x = 4; x < 4 + 77; x++) {
					uint32_t ms;
					uint64_t md2;

					model_locate(x, chunk, (uint32_t)n, &ms,
						     &md2);
					if (ms == (uint32_t)i &&
					    md2 == s - start[i])
						want = 1;
				}
			if (g_fake[i].ranged[s] != want) {
				CHECK_EQ(g_fake[i].ranged[s], want);
				i = 3;
				break;
			}
		}
	/* flush: one per device */
	for (int i = 0; i < 3; i++)
		g_fake[i].submits[BLK_OP_FLUSH] = 0;
	CHECK_EQ(run_io(md, BLK_OP_FLUSH, 0, 0, NULL, NULL), 0);
	for (int i = 0; i < 3; i++)
		CHECK_EQ(g_fake[i].submits[BLK_OP_FLUSH], 1);
	end();
}

static void test_zero_error_mixed(void)
{
	struct mapped_device *md;
	uint32_t resid;

	begin("zero and error targets");
	CHECK_EQ(dev_create("mix", NULL), 0);
	CHECK_EQ(dev_load("mix", 0, 3, 0ull, 16ull, "zero", "", 16ull, 16ull,
			  "linear", "8:0 0", 32ull, 16ull, "error", ""),
		 0);
	CHECK_EQ(dev_resume("mix"), 0);
	md = md_of("mix");
	fill(g_fake[0].data, 16 * 512, 3);
	memset(g_io2, 0x55, 32 * 512);
	CHECK_EQ(run_io(md, BLK_OP_READ, 8, 16, g_io2, NULL), 0);
	for (int i = 0; i < 8 * 512; i++)
		if (g_io2[i]) {
			CHECK_EQ(g_io2[i], 0);
			break;
		}
	CHECK(!memcmp(g_io2 + 8 * 512, g_fake[0].data, 8 * 512));
	/* into the error target: done up to it */
	CHECK_EQ(run_io(md, BLK_OP_READ, 24, 16, g_io2, &resid), -EIO);
	CHECK_EQ(resid, 8 * 512);
	CHECK_EQ(run_io(md, BLK_OP_WRITE, 0, 16, g_io, NULL), 0);
	end();
}

/* ==========================================================================
 * Suspend, resume, removal
 * ========================================================================== */

static void test_suspend_resume(void)
{
	struct mapped_device *md;
	struct io_res r, r2;
	struct blk_request *rq, *rq2;

	begin("suspend and resume");
	CHECK_EQ(dev_create("sr", NULL), 0);
	/* resume without any table: nothing to do; suspended without a
	 * table, a resume has nothing to go live with */
	CHECK_EQ(dev_resume("sr"), 0);
	CHECK_EQ(dev_suspend("sr"), 0);
	CHECK(H->flags & DM_SUSPEND_FLAG);
	CHECK_EQ(dev_resume("sr"), -EINVAL);
	CHECK_EQ(dev_load("sr", 0, 1, 0ull, 64ull, "linear", "8:0 0"), 0);
	CHECK_EQ(dev_resume("sr"), 0);
	CHECK(!(H->flags & DM_SUSPEND_FLAG));
	md = md_of("sr");
	g_fake[0].defer = 1;

	/* a request in flight: the suspend waits for it */
	fill(g_io, 8 * 512, 4);
	rq = mk_io(md, BLK_OP_WRITE, 0, 8, g_io, &r);
	CHECK_EQ(dm_submit(md->disk, rq), 0); /* mapped right here */
	CHECK_EQ(kfake_deferred_count(), 1);
	/* a signal ends the wait: not suspended, nothing lost */
	g_kshim_signal = 1;
	CHECK_EQ(dev_suspend("sr"), -EINTR);
	g_kshim_signal = 0;
	CHECK_EQ(md->suspended, 0);
	CHECK_EQ(md->block_io, 0);
	CHECK_EQ(r.done, 0);
	g_kfake_syncs = 0;
	CHECK_EQ(dev_suspend("sr"), 0);
	CHECK_EQ(g_kfake_syncs, 1);
	CHECK(H->flags & DM_SUSPEND_FLAG);
	CHECK_EQ(r.done, 1);
	CHECK_EQ(r.status, 0);
	CHECK_EQ(md->disk->map_suspended, 1);
	blk_request_free(rq);
	/* suspended twice: fine; skip-lockfs does not sync */
	CHECK_EQ(dev_simple("sr", DM_DEV_SUSPEND,
			    DM_SUSPEND_FLAG | DM_SKIP_LOCKFS_FLAG),
		 0);
	/* new I/O is held back */
	rq2 = mk_io(md, BLK_OP_READ, 0, 8, g_io2, &r2);
	CHECK_EQ(dm_submit(md->disk, rq2), 0);
	kfake_complete_all();
	CHECK_EQ(r2.done, 0);
	CHECK_EQ(g_fake[0].submits[BLK_OP_READ], 0);
	/* status says so */
	CHECK_EQ(dev_simple("sr", DM_DEV_STATUS, 0), 0);
	CHECK(H->flags & DM_SUSPEND_FLAG);
	/* a new table while suspended, the size grows */
	CHECK_EQ(dev_load("sr", 0, 1, 0ull, 128ull, "linear", "8:0 0"), 0);
	CHECK_EQ(dev_resume("sr"), 0);
	CHECK_EQ(md->disk->capacity, 128);
	CHECK_EQ(md->disk->map_suspended, 0);
	kfake_complete_all();
	CHECK_EQ(r2.done, 1);
	CHECK_EQ(r2.status, 0);
	CHECK(!memcmp(g_io, g_io2, 8 * 512));
	blk_request_free(rq2);
	/* resume of a live device with a new table suspends it first, with
	 * I/O in flight */
	rq = mk_io(md, BLK_OP_WRITE, 8, 8, g_io, &r);
	CHECK_EQ(dm_submit(md->disk, rq), 0);
	CHECK_EQ(kfake_deferred_count(), 1);
	CHECK_EQ(dev_load("sr", 0, 1, 0ull, 64ull, "linear", "8:16 0"), 0);
	CHECK_EQ(dev_resume("sr"), 0);
	CHECK_EQ(r.done, 1);
	blk_request_free(rq);
	CHECK_EQ(g_fake[0].disk.bdev.open_count, 0);
	CHECK_EQ(g_fake[1].disk.bdev.open_count, 1);
	/* a block size change refused while the device is open: the device
	 * stays suspended with what it had */
	kfake_setup(3, 4096, 512);
	CHECK_EQ(blk_bdev_open(&md->disk->bdev, O_RDWR), 0);
	CHECK_EQ(dev_load("sr", 0, 1, 0ull, 64ull, "linear", "8:48 0"), 0);
	CHECK_EQ(dev_resume("sr"), -EINVAL);
	CHECK_EQ(md->suspended, 1);
	CHECK(md->inactive == NULL);
	CHECK_EQ(g_fake[3].disk.bdev.open_count, 0);
	CHECK_EQ(dev_resume("sr"), 0);
	blk_bdev_close(&md->disk->bdev);
	g_fake[0].defer = 0;
	end();
}

static void test_wait_and_poll(void)
{
	uint32_t ev;

	begin("events, wait, poll");
	g_file.armed_event = dm_global_event();
	CHECK(!dm_ctl_event_pending(&g_file));
	CHECK_EQ(dev_create("w", NULL), 0);
	CHECK(dm_ctl_event_pending(&g_file));
	CHECK_EQ(dev_simple(NULL, DM_DEV_ARM_POLL, 0), 0);
	CHECK(!dm_ctl_event_pending(&g_file));
	CHECK_EQ(dev_load("w", 0, 1, 0ull, 8ull, "zero", ""), 0);
	CHECK_EQ(dev_resume("w"), 0);
	ev = H->event_nr;
	/* a different event number returns at once, with the status */
	ioc_init(16384, "w", NULL, 0);
	H->event_nr = ev + 5;
	CHECK_EQ(ioc(DM_DEV_WAIT), 0);
	CHECK_EQ(H->target_count, 1);
	/* the same one waits: a signal ends it */
	ioc_init(16384, "w", NULL, 0);
	H->event_nr = ev;
	g_kshim_signal = 1;
	CHECK_EQ(ioc(DM_DEV_WAIT), -ERESTARTSYS);
	g_kshim_signal = 0;
	/* a rename with a live table is an event */
	ioc_init(16384, "w", NULL, 0);
	strcpy((char *)g_buf + 312, "w2");
	CHECK_EQ(ioc(DM_DEV_RENAME), 0);
	CHECK_EQ(H->event_nr, ev + 1);
	CHECK(dm_ctl_event_pending(&g_file));
	/* udev flags in the event number of resume / remove / rename */
	ioc_init(16384, "w2", NULL, 0);
	H->event_nr = 0x0dcf0000u;
	CHECK_EQ(ioc(DM_DEV_SUSPEND), 0);
	ioc_init(16384, "w2", NULL, 0);
	H->event_nr = 0x0dcf0000u;
	strcpy((char *)g_buf + 312, "w3");
	CHECK_EQ(ioc(DM_DEV_RENAME), 0);
	ioc_init(16384, "w3", NULL, 0);
	H->event_nr = 0x0dcf0000u;
	CHECK_EQ(ioc(DM_DEV_REMOVE), 0);
	end();
}

static void test_remove_deferred(void)
{
	struct mapped_device *md;
	struct io_res r;
	struct blk_request *rq;

	begin("removal and deferred removal");
	CHECK_EQ(dev_create("rm", "LVM-rm"), 0);
	CHECK_EQ(dev_load("rm", 0, 1, 0ull, 64ull, "linear", "8:0 0"), 0);
	CHECK_EQ(dev_resume("rm"), 0);
	md = md_of("rm");
	/* open: refused, unless deferred */
	CHECK_EQ(blk_bdev_open(&md->disk->bdev, O_RDONLY), 0);
	CHECK_EQ(dev_remove("rm", 0), -EBUSY);
	CHECK_EQ(dev_simple("rm", DM_DEV_STATUS, 0), 0);
	CHECK_EQ(H->open_count, 1);
	CHECK_EQ(dev_remove("rm", DM_DEFERRED_REMOVE), 0);
	CHECK_EQ(md->disk->map_alias, 0);
	CHECK_EQ(dev_simple("rm", DM_DEV_STATUS, 0), 0);
	CHECK(H->flags & DM_DEFERRED_REMOVE);
	/* cancelled by message; bad messages refused */
	ioc_init(16384, "rm", NULL, 0);
	{
		struct dm_target_msg *m =
			(struct dm_target_msg *)(g_buf + 312);

		m->sector = 0;
		strcpy(m->message, "@cancel_deferred_remove");
	}
	CHECK_EQ(ioc(DM_TARGET_MSG), 0);
	CHECK_EQ(md->disk->map_alias, 1);
	CHECK(!(H->flags & DM_DEFERRED_REMOVE));
	ioc_init(16384, "rm", NULL, 0);
	strcpy((char *)g_buf + 312 + 8, "@cancel_deferred_remove extra");
	CHECK_EQ(ioc(DM_TARGET_MSG), -EINVAL);
	ioc_init(16384, "rm", NULL, 0);
	strcpy((char *)g_buf + 312 + 8, "@stats_list");
	CHECK_EQ(ioc(DM_TARGET_MSG), -EINVAL);
	ioc_init(16384, "rm", NULL, 0);
	strcpy((char *)g_buf + 312 + 8, "   ");
	CHECK_EQ(ioc(DM_TARGET_MSG), -EINVAL);
	ioc_init(16384, "rm", NULL, 0);
	strcpy((char *)g_buf + 312 + 8, "hello");
	CHECK_EQ(ioc(DM_TARGET_MSG), -EINVAL);
	ioc_init(16384, "rm", NULL, 0);
	*(uint64_t *)(g_buf + 312) = 64;
	strcpy((char *)g_buf + 312 + 8, "hello");
	CHECK_EQ(ioc(DM_TARGET_MSG), -EINVAL);
	ioc_init(312 + 12, "rm", NULL, 0);
	memset(g_buf + 312 + 8, 'x', 4);
	CHECK_EQ(ioc(DM_TARGET_MSG), -EINVAL);
	/* deferred again: the last close removes it (on a work item) */
	CHECK_EQ(dev_remove("rm", DM_DEFERRED_REMOVE), 0);
	blk_bdev_close(&md->disk->bdev);
	CHECK(kfake_system_work_pending());
	kshim_run_system_work();
	CHECK(dm_find_name("rm") == NULL);
	CHECK_EQ(g_fake[0].disk.bdev.open_count, 0);
	CHECK(g_fake[0].disk.bdev.holder == NULL);
	CHECK_EQ(g_fake[0].links, 0);

	/* deferred on a device that is not open: removed at once */
	CHECK_EQ(dev_create("rm2", NULL), 0);
	CHECK_EQ(dev_remove("rm2", DM_DEFERRED_REMOVE), 0);
	CHECK(!(H->flags & DM_DEFERRED_REMOVE));
	CHECK(dm_find_name("rm2") == NULL);

	/* removal with I/O in flight waits for it */
	CHECK_EQ(dev_create("rm3", NULL), 0);
	CHECK_EQ(dev_load("rm3", 0, 1, 0ull, 64ull, "linear", "8:0 0"), 0);
	CHECK_EQ(dev_resume("rm3"), 0);
	md = md_of("rm3");
	g_fake[0].defer = 1;
	rq = mk_io(md, BLK_OP_WRITE, 0, 8, g_io, &r);
	CHECK_EQ(dm_submit(md->disk, rq), 0);
	CHECK_EQ(kfake_deferred_count(), 1);
	CHECK_EQ(dev_remove("rm3", 0), 0);
	CHECK_EQ(r.done, 1);
	CHECK_EQ(r.status, 0);
	blk_request_free(rq);
	g_fake[0].defer = 0;

	/* held-back I/O fails on removal of a suspended device */
	CHECK_EQ(dev_create("rm4", NULL), 0);
	CHECK_EQ(dev_load("rm4", 0, 1, 0ull, 64ull, "linear", "8:0 0"), 0);
	CHECK_EQ(dev_resume("rm4"), 0);
	CHECK_EQ(dev_suspend("rm4"), 0);
	md = md_of("rm4");
	rq = mk_io(md, BLK_OP_READ, 0, 8, g_io2, &r);
	CHECK_EQ(dm_submit(md->disk, rq), 0);
	kfake_complete_all();
	CHECK_EQ(r.done, 0);
	CHECK_EQ(dev_remove("rm4", 0), 0);
	kfake_complete_all();
	CHECK_EQ(r.done, 1);
	CHECK_EQ(r.status, -EIO);
	blk_request_free(rq);
	end();
}

static void test_stacking_remove_all(void)
{
	struct mapped_device *top;

	begin("stacked devices, remove_all");
	CHECK_EQ(dev_create("base", NULL), 0);
	CHECK_EQ(dev_load("base", 0, 1, 0ull, 256ull, "linear", "8:0 16"), 0);
	CHECK_EQ(dev_resume("base"), 0);
	CHECK_EQ(dev_create("top", NULL), 0);
	CHECK_EQ(dev_load("top", 0, 1, 0ull, 128ull, "linear",
			  "/dev/dm-0 64"),
		 0);
	CHECK_EQ(dev_resume("top"), 0);
	top = md_of("top");
	/* a table on itself is refused */
	CHECK_EQ(dev_load("top", 0, 1, 0ull, 8ull, "linear", "253:1 0"),
		 -EINVAL);
	fill(g_io, 16 * 512, 5);
	CHECK_EQ(run_io(top, BLK_OP_WRITE, 3, 16, g_io, NULL), 0);
	CHECK(!memcmp(g_fake[0].data + (16 + 64 + 3) * 512, g_io, 16 * 512));
	/* the lower one is held: not removable */
	CHECK_EQ(dev_remove("base", 0), -EBUSY);
	ioc_init(16384, "base", NULL, 0);
	CHECK_EQ(ioc(DM_DEV_STATUS), 0);
	CHECK_EQ(H->open_count, 1); /* opened (and claimed) by "top" */
	/* remove_all: in passes */
	ioc_init(16384, NULL, NULL, 0);
	CHECK_EQ(ioc(DM_REMOVE_ALL), 0);
	CHECK(dm_find_name("top") == NULL);
	CHECK(dm_find_name("base") == NULL);
	/* deferred remove_all marks what stays open */
	CHECK_EQ(dev_create("open", NULL), 0);
	{
		struct mapped_device *md = md_of("open");

		CHECK_EQ(blk_bdev_open(&md->disk->bdev, O_RDONLY), 0);
		ioc_init(16384, NULL, NULL, DM_DEFERRED_REMOVE);
		CHECK_EQ(ioc(DM_REMOVE_ALL), 0);
		CHECK(md_of("open") == md);
		CHECK_EQ(md->deferred_remove, 1);
		blk_bdev_close(&md->disk->bdev);
		kshim_run_system_work();
		CHECK(dm_find_name("open") == NULL);
	}
	end();
}

static void test_geometry(void)
{
	struct mapped_device *md;
	struct hd_geometry g;

	begin("geometry");
	CHECK_EQ(dev_create("geo", NULL), 0);
	md = md_of("geo");
	CHECK_EQ(g_dm_blk_ops.ioctl(&md->disk->bdev, HDIO_GETGEO, &g, NULL),
		 -ENOTTY);
	ioc_init(16384, "geo", NULL, 0);
	strcpy((char *)g_buf + 312, "1024 255 63 0");
	CHECK_EQ(ioc(DM_DEV_SET_GEOMETRY), 0);
	CHECK_EQ(g_dm_blk_ops.ioctl(&md->disk->bdev, HDIO_GETGEO, &g, NULL),
		 0);
	CHECK(g.cylinders == 1024 && g.heads == 255 && g.sectors == 63 &&
	      g.start == 0);
	{
		const char *bad[] = { "1 2 3",	   "1 2 3 4 5", "70000 1 1 0",
				      "1 256 1 0", "1 2 3 x",	"10 1 1 11",
				      "",	   "1  2 3 4x", "-1 2 3 4" };

		for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
			ioc_init(16384, "geo", NULL, 0);
			strcpy((char *)g_buf + 312, bad[i]);
			CHECK_EQ(ioc(DM_DEV_SET_GEOMETRY), -EINVAL);
		}
	}
	ioc_init(16384, "geo", NULL, 0);
	strcpy((char *)g_buf + 312, " 10\t1  1 10");
	CHECK_EQ(ioc(DM_DEV_SET_GEOMETRY), 0);
	/* a new size forgets it */
	CHECK_EQ(dev_load("geo", 0, 1, 0ull, 8ull, "zero", ""), 0);
	CHECK_EQ(dev_resume("geo"), 0);
	CHECK_EQ(g_dm_blk_ops.ioctl(&md->disk->bdev, HDIO_GETGEO, &g, NULL),
		 -ENOTTY);
	end();
}

static void test_status_buffer_full(void)
{
	begin("table status BUFFER_FULL and layout");
	CHECK_EQ(dev_create("many", NULL), 0);
	ioc_init(16384, "many", NULL, 0);
	for (int i = 0; i < 20; i++)
		spec_add((uint64_t)i * 8, 8, "linear",
			 i % 2 ? "8:0 0" : "/dev/fake1 8");
	CHECK_EQ(ioc(DM_TABLE_LOAD), 0);
	CHECK_EQ(dev_resume("many"), 0);
	/* 20 specs of 40 bytes + "8:0 0" / "8:16 8", 48 bytes each: the
	 * last string needs 312 + 19 * 48 + 40 + 7 bytes of buffer */
	for (size_t sz = 312; sz < 1271; sz += 1) {
		ioc_init(sz, "many", NULL, DM_STATUS_TABLE_FLAG);
		CHECK_EQ(ioc(DM_TABLE_STATUS), 0);
		if (!(H->flags & DM_BUFFER_FULL_FLAG)) {
			CHECK(H->flags & DM_BUFFER_FULL_FLAG);
			fprintf(stderr, "  at size %zu\n", sz);
			break;
		}
		CHECK(H->data_size <= sz);
	}
	ioc_init(1271, "many", NULL, DM_STATUS_TABLE_FLAG);
	CHECK_EQ(ioc(DM_TABLE_STATUS), 0);
	CHECK(!(H->flags & DM_BUFFER_FULL_FLAG));
	CHECK_EQ(H->data_size, 1270); /* up to the last NUL */
	ioc_init(16384, "many", NULL, DM_STATUS_TABLE_FLAG);
	CHECK_EQ(ioc(DM_TABLE_STATUS), 0);
	CHECK(!(H->flags & DM_BUFFER_FULL_FLAG));
	CHECK_EQ(H->target_count, 20);
	{
		char *out = (char *)g_buf + H->data_start;
		struct dm_target_spec *sp = (struct dm_target_spec *)out;

		for (int i = 0; i < 20; i++) {
			CHECK_EQ(sp->sector_start, (uint64_t)i * 8);
			CHECK(!strcmp((char *)(sp + 1),
				      i % 2 ? "8:0 0" : "8:16 8"));
			CHECK_EQ(sp->next % 8, 0);
			sp = (struct dm_target_spec *)(out + sp->next);
		}
		CHECK((char *)sp - (char *)g_buf <= (long)H->data_size + 7);
	}
	/* the inactive table on request */
	CHECK_EQ(dev_load("many", 0, 1, 0ull, 8ull, "zero", ""), 0);
	ioc_init(16384, "many", NULL,
		 DM_STATUS_TABLE_FLAG | DM_QUERY_INACTIVE_TABLE_FLAG);
	CHECK_EQ(ioc(DM_TABLE_STATUS), 0);
	CHECK_EQ(H->target_count, 1);
	CHECK(!strcmp(((struct dm_target_spec *)(g_buf + H->data_start))
			      ->target_type,
		      "zero"));
	ioc_init(16384, "many", NULL, DM_QUERY_INACTIVE_TABLE_FLAG);
	CHECK_EQ(ioc(DM_TABLE_DEPS), 0);
	CHECK_EQ(((struct dm_target_deps *)(g_buf + H->data_start))->count,
		 0);
	end();
}

/* A full device below: its clones are parked and retried; every other
 * mapped device goes on as if nothing happened. */
static void test_busy_below(void)
{
	struct mapped_device *slow, *fast;
	struct io_res ra, rb;
	struct blk_request *qa, *qb;
	struct blk_plug plug;

	begin("a full device below: parked, retried, nothing else held up");
	CHECK_EQ(dev_create("slow", NULL), 0);
	CHECK_EQ(dev_load("slow", 0, 1, 0ull, 256ull, "striped",
			  "2 16 8:0 0 8:16 0"),
		 0);
	CHECK_EQ(dev_resume("slow"), 0);
	CHECK_EQ(dev_create("fast", NULL), 0);
	CHECK_EQ(dev_load("fast", 0, 1, 0ull, 256ull, "linear", "8:32 0"), 0);
	CHECK_EQ(dev_resume("fast"), 0);
	slow = md_of("slow");
	fast = md_of("fast");
	kfake_complete_all(); /* the resumes' runs of the work items */

	/* fake0 is full: the stripes on fake1 are written, those on fake0
	 * wait on slow's list */
	g_fake[0].full = 1;
	fill(g_io, 64 * 512, 11);
	qa = mk_io(slow, BLK_OP_WRITE, 0, 64, g_io, &ra);
	CHECK_EQ(dm_submit(slow->disk, qa), 0);
	CHECK_EQ(ra.done, 0);
	CHECK_EQ(g_fake[0].refused, 2);
	CHECK_EQ(g_fake[1].submits[BLK_OP_WRITE], 2);
	CHECK_EQ(slow->nr_parked, 2);
	CHECK_EQ(slow->pending, 1);

	/* fast completes at once, without anything being run for it */
	fill(g_io2, 8 * 512, 12);
	qb = mk_io(fast, BLK_OP_WRITE, 8, 8, g_io2, &rb);
	CHECK_EQ(dm_submit(fast->disk, qb), 0);
	CHECK_EQ(rb.done, 1);
	CHECK_EQ(rb.status, 0);
	CHECK(!memcmp(g_fake[2].data + 8 * 512, g_io2, 8 * 512));
	blk_request_free(qb);

	/* the retries find no room yet: still parked, fast still fine */
	for (int i = 0; i < 5; i++)
		CHECK_EQ(kshim_pump(), 1);
	CHECK_EQ(ra.done, 0);
	CHECK_EQ(slow->nr_parked, 2);
	CHECK_EQ(g_fake[0].refused, 12);
	CHECK_EQ(run_io_nopump(fast, BLK_OP_READ, 8, 8, g_io2), 0);

	/* a suspend of fast waits for fast's own I/O only */
	g_fake[2].defer = 1;
	qb = mk_io(fast, BLK_OP_WRITE, 16, 8, g_io2, &rb);
	CHECK_EQ(dm_submit(fast->disk, qb), 0);
	CHECK_EQ(rb.done, 0);
	CHECK_EQ(dev_suspend("fast"), 0);
	CHECK_EQ(rb.done, 1);
	CHECK_EQ(ra.done, 0);
	blk_request_free(qb);
	CHECK_EQ(dev_resume("fast"), 0);
	g_fake[2].defer = 0;

	/* room again: the parked stripes go, the write completes whole */
	g_fake[0].full = 0;
	kfake_complete_all();
	CHECK_EQ(ra.done, 1);
	CHECK_EQ(ra.status, 0);
	CHECK_EQ(slow->nr_parked, 0);
	CHECK_EQ(slow->pending, 0);
	blk_request_free(qa);
	memset(g_io2, 0, sizeof(g_io2));
	CHECK_EQ(run_io(slow, BLK_OP_READ, 0, 64, g_io2, NULL), 0);
	CHECK(!memcmp(g_io, g_io2, 64 * 512));

	/* clones ended with -EAGAIN on the way (a split piece without
	 * room) go again as well */
	g_fake[1].again_end = 2;
	fill(g_io, 64 * 512, 13);
	CHECK_EQ(run_io(slow, BLK_OP_WRITE, 0, 64, g_io, NULL), 0);
	CHECK_EQ(g_fake[1].again_end, 0);
	memset(g_io2, 0, sizeof(g_io2));
	CHECK_EQ(run_io(slow, BLK_OP_READ, 0, 64, g_io2, NULL), 0);
	CHECK(!memcmp(g_io, g_io2, 64 * 512));

	/* an original that may not wait: it fails with the refusal */
	g_fake[0].full = 1;
	qa = mk_io(slow, BLK_OP_READ, 0, 64, g_io2, &ra);
	qa->flags |= BLK_REQ_NOWAIT;
	CHECK_EQ(dm_submit(slow->disk, qa), 0);
	CHECK_EQ(ra.done, 1);
	CHECK_EQ(ra.status, -EAGAIN);
	CHECK_EQ(slow->nr_parked, 0);
	blk_request_free(qa);
	g_fake[0].full = 0;

	/* the submitter's plug is set aside while mapping and given back */
	g_kshim_task.plug = &plug;
	CHECK_EQ(run_io_nopump(fast, BLK_OP_WRITE, 0, 8, g_io), 0);
	CHECK(g_kshim_task.plug == &plug);
	CHECK_EQ(g_kfake_plugged_submits, 0);
	g_kshim_task.plug = NULL;

	/* from an interrupt: the work item maps it */
	g_kshim_in_irq = 1;
	qb = mk_io(fast, BLK_OP_READ, 0, 8, g_io2, &rb);
	CHECK_EQ(dm_submit(fast->disk, qb), 0);
	g_kshim_in_irq = 0;
	CHECK_EQ(rb.done, 0);
	kfake_complete_all();
	CHECK_EQ(rb.done, 1);
	CHECK_EQ(rb.status, 0);
	blk_request_free(qb);

	/* a removal waits for parked clones, which go once there is room */
	g_fake[0].full = 1;
	fill(g_io, 64 * 512, 14);
	qa = mk_io(slow, BLK_OP_WRITE, 0, 64, g_io, &ra);
	CHECK_EQ(dm_submit(slow->disk, qa), 0);
	CHECK_EQ(ra.done, 0);
	g_fake[0].full = 0;
	CHECK_EQ(dev_remove("slow", 0), 0);
	CHECK_EQ(ra.done, 1);
	CHECK_EQ(ra.status, 0);
	blk_request_free(qa);

	for (int i = 0; i < 3; i++)
		CHECK_EQ(g_fake[i].nowait_missing, 0);
	end();
}

/* Five mapped devices stacked on a full device: the requests reach the
 * bottom without the calls nesting, wait there, and complete once there
 * is room. */
static void test_deep_stack(void)
{
	char name[16], spec[32];
	struct mapped_device *md[5], *other;
	struct io_res r[3];
	struct blk_request *q[3];

	begin("a deep stack over a full device");
	for (int i = 0; i < 5; i++) {
		snprintf(name, sizeof(name), "s%d", i);
		CHECK_EQ(dev_create(name, NULL), 0);
		if (i == 0)
			snprintf(spec, sizeof(spec), "8:0 64");
		else
			snprintf(spec, sizeof(spec), "253:%u 8",
				 md[i - 1]->minor);
		CHECK_EQ(dev_load(name, 0, 1, 0ull, (uint64_t)(1024 - 8 * i),
				  "linear", spec),
			 0);
		CHECK_EQ(dev_resume(name), 0);
		md[i] = md_of(name);
	}
	CHECK_EQ(dev_create("other", NULL), 0);
	CHECK_EQ(dev_load("other", 0, 1, 0ull, 64ull, "linear", "8:16 0"), 0);
	CHECK_EQ(dev_resume("other"), 0);
	other = md_of("other");
	kfake_complete_all();

	g_fake[0].full = 1;
	for (int k = 0; k < 3; k++) {
		fill(g_io + k * 4096, 4096, 20 + (unsigned)k);
		q[k] = mk_io(md[4], BLK_OP_WRITE, (uint64_t)k * 100, 8,
			     g_io + k * 4096, &r[k]);
		CHECK_EQ(dm_submit(md[4]->disk, q[k]), 0);
		CHECK_EQ(r[k].done, 0);
	}
	/* one level of nesting, however high the stack */
	CHECK_EQ(g_kfake_dm_depth_max, 1);
	CHECK_EQ(md[0]->nr_parked, 3);
	for (int i = 1; i < 5; i++)
		CHECK_EQ(md[i]->nr_parked, 0);
	for (int i = 0; i < 5; i++)
		CHECK_EQ(md[i]->pending, 3);
	/* the stack waits; other I/O does not */
	CHECK_EQ(run_io_nopump(other, BLK_OP_WRITE, 0, 8, g_io2), 0);
	for (int i = 0; i < 4; i++)
		CHECK_EQ(kshim_pump(), 1);
	for (int k = 0; k < 3; k++)
		CHECK_EQ(r[k].done, 0);

	/* room: all of it goes down and completes up the stack */
	g_fake[0].full = 0;
	g_fake[0].again_end = 1; /* and one refusal on the way */
	kfake_complete_all();
	for (int k = 0; k < 3; k++) {
		CHECK_EQ(r[k].done, 1);
		CHECK_EQ(r[k].status, 0);
		/* 64 + 4 * 8 sectors of offsets down the stack */
		CHECK(!memcmp(g_fake[0].data + (64 + 32 + k * 100) * 512,
			      g_io + k * 4096, 4096));
		blk_request_free(q[k]);
	}
	for (int i = 0; i < 5; i++) {
		CHECK_EQ(md[i]->pending, 0);
		CHECK_EQ(md[i]->nr_parked, 0);
	}
	CHECK_EQ(g_fake[0].again_end, 0);
	CHECK_EQ(g_fake[0].nowait_missing, 0);
	CHECK_EQ(g_kfake_dm_depth_max, 1);
	/* a submitter that may not wait: refused at the bottom, failed all
	 * the way up, nothing parked anywhere */
	g_fake[0].full = 1;
	q[0] = mk_io(md[4], BLK_OP_READ, 0, 8, g_io2, &r[0]);
	q[0]->flags |= BLK_REQ_NOWAIT;
	CHECK_EQ(dm_submit(md[4]->disk, q[0]), 0);
	CHECK_EQ(r[0].done, 1);
	CHECK_EQ(r[0].status, -EAGAIN);
	blk_request_free(q[0]);
	for (int i = 0; i < 5; i++) {
		CHECK_EQ(md[i]->pending, 0);
		CHECK_EQ(md[i]->nr_parked, 0);
	}
	g_fake[0].full = 0;
	end();
}

/* A table load that a removal overtakes: no holder records on the
 * deleted disk, the load fails, nothing leaks. */
static struct mapped_device *g_race_md;
static int g_race_rc = 1;

static void race_remove(void)
{
	g_race_rc = dm_remove(g_race_md, 0, NULL);
}

static void test_load_remove_race(void)
{
	begin("table load overtaken by a removal");
	CHECK_EQ(dev_create("lr", NULL), 0);
	g_race_md = md_of("lr");
	/* the removal runs while the load opens its device */
	g_kfake_open_hook = race_remove;
	CHECK_EQ(dev_load("lr", 0, 1, 0ull, 64ull, "linear", "8:0 0"),
		 -ENXIO);
	CHECK(g_kfake_open_hook == NULL);
	CHECK_EQ(g_race_rc, 0);
	CHECK(dm_find_name("lr") == NULL);
	CHECK_EQ(kfake_links(), 0);
	CHECK_EQ(g_fake[0].disk.bdev.open_count, 0);
	CHECK(g_fake[0].disk.bdev.holder == NULL);
	/* the links of a table go in when it is installed */
	CHECK_EQ(dev_create("lr2", NULL), 0);
	CHECK_EQ(dev_load("lr2", 0, 1, 0ull, 64ull, "linear", "8:0 0"), 0);
	CHECK_EQ(g_fake[0].links, 1);
	/* open_count: the opens; a claim without an open (a mount) is one */
	{
		struct mapped_device *md2 = md_of("lr2");
		block_device_t *b = &md2->disk->bdev;

		CHECK_EQ(dev_simple("lr2", DM_DEV_STATUS, 0), 0);
		CHECK_EQ(H->open_count, 0);
		CHECK_EQ(blk_bdev_claim(b, &g_race_rc), 0);
		CHECK_EQ(dev_simple("lr2", DM_DEV_STATUS, 0), 0);
		CHECK_EQ(H->open_count, 1);
		CHECK_EQ(blk_bdev_open(b, O_RDONLY), 0);
		CHECK_EQ(dev_simple("lr2", DM_DEV_STATUS, 0), 0);
		CHECK_EQ(H->open_count, 1);
		CHECK_EQ(blk_bdev_open(b, O_RDONLY), 0);
		CHECK_EQ(dev_simple("lr2", DM_DEV_STATUS, 0), 0);
		CHECK_EQ(H->open_count, 2);
		blk_bdev_close(b);
		blk_bdev_close(b);
		blk_bdev_unclaim(b, &g_race_rc);
		CHECK_EQ(dev_simple("lr2", DM_DEV_STATUS, 0), 0);
		CHECK_EQ(H->open_count, 0);
	}
	CHECK_EQ(dev_simple("lr2", DM_TABLE_CLEAR, 0), 0);
	CHECK_EQ(g_fake[0].links, 0);
	CHECK_EQ(g_fake[0].disk.bdev.open_count, 0);
	end();
}

int main(void)
{
	test_parsers();
	test_stripe_math();
	test_version_and_header();
	test_create_list();
	test_versions();
	test_table_validation();
	test_limits();
	test_linear_io();
	test_striped_io();
	test_zero_error_mixed();
	test_suspend_resume();
	test_wait_and_poll();
	test_remove_deferred();
	test_stacking_remove_all();
	test_busy_below();
	test_deep_stack();
	test_load_remove_race();
	test_geometry();
	test_status_buffer_full();
	fprintf(stderr, "%d checks, %d failed\n", g_checks, g_failed);
	return g_failed ? 1 : 0;
}

// LikeOS - device-mapper: internal interfaces of kernel/dev/md
//
// The device-mapper makes block devices ("mapped devices", dm-0, dm-1 ...)
// whose sectors are ranges of other block devices.  A mapped device has a
// TABLE: an ordered list of TARGETS, each covering a contiguous range of
// the device's sectors (starting at 0, without gaps) and mapping it --
// linearly onto one device (linear), round-robin in chunks over several
// (striped), onto nothing (zero: reads zeroes, writes vanish) or into
// failure (error).
//
// Files:
//   dm_core.c    mapped devices: creation, lookup, names, the inactive and
//                live table slots, suspend/resume/swap, removal (also
//                deferred), events, the disk's block operations except I/O
//   dm_io.c      the I/O path: requests to a mapped device are split at
//                target and chunk boundaries and cloned onto the devices
//                below, in the submitting context; clones the devices
//                below have no room for are retried per mapped device;
//                completion accounting, suspend draining
//   dm_table.c   tables: parsing, the devices a table uses (opened,
//                claimed, linked as holders), validation, stacked limits
//   dm_target.c  the target types linear, striped, error and zero
//   dm_ioctl.c   the control interface (struct dm_ioctl commands)
//   dm_dev.c     kernel glue: /dev/mapper/control, the major and misc
//                registrations, /sys/block/dm-N/dm/, initialisation
//
// Sectors are 512 bytes throughout (DM_SECTOR); a table's target ranges and
// device offsets are in sectors whatever the devices' logical block size,
// which is converted at the edges.
//
// ---- Locking (outermost first) ----------------------------------------------
//   md->ctl            (sleeping mutex) one control operation at a time on
//                      a device: table install, suspend, resume, swap,
//                      rename's table-independent part, removal, status of
//                      the tables.  The table slots change only under it.
//   md->tbl            (sleeping mutex) the table slot pointers (inactive,
//                      and map as control code sees it): they change
//                      under ctl AND tbl; status readers hold only tbl for
//                      as long as they look at a table, so a suspend
//                      waiting for I/O under ctl does not stall them.
//   g_dm_mutex         (sleeping mutex) the device list, names, uuids,
//                      minors and deferred-remove marks.
//   g_dm_claim_mutex   (sleeping mutex) the exclusive claims the
//                      device-mapper holds on devices below it.
//   the block layer's registry mutex (disk_*, blk_bdev_*, holders).
//   md->lock           (spinlock, irqsave, leaf) the I/O state: incoming
//                      requests, parked clones, the live table pointer as
//                      I/O sees it, blocking, the in-flight count.
//   io->lock           (spinlock, irqsave, leaf) one request's completion
//                      accounting.
// Nothing sleeps with a spinlock held; nothing calls into the block layer
// with md->lock held except blk_complete_request()-free bookkeeping.
//
// Copyright (C) 2026 The LikeOS Project

#ifndef LIKEOS_DM_INT_H
#define LIKEOS_DM_INT_H

#ifdef DM_HOST_TEST
#include <host/dm/kshim.h>
#else
#include <kernel/dev/block/blkdev.h>
#include <kernel/ke/mutex.h>
#include <kernel/ke/workqueue.h>
#include <kernel/ke/waitq.h>
#include <kernel/ke/list.h>
#include <kernel/mm/memory.h>
#include <kernel/io/console.h>
#include <kernel/uapi/bug.h>
#endif
#include <kernel/uapi/dm_ioctl.h>

#define DM_LOG "device-mapper: "
#define DM_U64_MAX 0xFFFFFFFFFFFFFFFFull
#define DM_SECTOR 512u
#define DM_MAJOR 253 /* block major of the mapped devices */
#define DM_MISC_MAJOR 10
#define DM_CTL_MINOR 236 /* /dev/mapper/control */
/* Mapped device minors: 0 .. DM_MAX_MINOR. */
#define DM_MAX_MINOR ((1u << 20) - 1)
/* The largest ioctl buffer accepted. */
#define DM_MAX_DATA_SIZE (16u * 1024u * 1024u)
/* Targets per table. */
#define DM_MAX_TARGETS 1048576u
/* Arguments per target. */
#define DM_MAX_ARGS 1024
/* Stripes per striped target. */
#define DM_MAX_STRIPES 1024
/* The in-flight requests a mapped device's queue accepts. */
#define DM_QUEUE_DEPTH 64

#define DM_MD_MAGIC 0x444D4D44u /* "DMMD" */

struct mapped_device;
struct dm_table;
struct dm_target;
struct dm_clone_ctx;

/* ==========================================================================
 * Devices a table uses (dm_table.c)
 * ========================================================================== */

struct dm_dev {
	block_device_t *bdev; /* opened (blk_bdev_open), claimed */
	uint32_t major, minor; /* as named in the table */
	uint32_t lbs; /* its logical block size in bytes */
	uint64_t sectors; /* its size in 512-byte sectors */
	int ro; /* opened for reading only */
	int linked; /* holder link recorded (dm_table_link) */
	unsigned users; /* references from the table's targets */
	struct dm_dev *next;
};

/* ==========================================================================
 * Targets (dm_target.c)
 * ========================================================================== */

/* What the I/O path does with a target's sectors. */
enum dm_io_kind {
	DM_IO_MAP = 0, /* onto the target's devices (legs) */
	DM_IO_ZERO, /* reads zeroes, everything else succeeds */
	DM_IO_ERROR, /* everything fails with -EIO */
};

/* One device range a target uses: a linear target has one leg, a striped
 * target one per stripe. */
struct dm_leg {
	struct dm_dev *dev;
	uint64_t start; /* first sector on dev */
	volatile uint32_t errors; /* failed requests (status 'D') */
};

/* Where a piece of a target lands. */
struct dm_map_piece {
	uint32_t leg; /* index into ti->legs */
	uint64_t sector; /* on the leg's device, 512-byte sectors */
	uint64_t len; /* sectors of the piece (<= what was asked) */
};

enum dm_status_type { DM_STATUS_INFO = 0, DM_STATUS_TABLE = 1 };

/* An output buffer for status lines: what does not fit sets `overflow'. */
struct dm_emit {
	char *buf;
	size_t cap; /* bytes at buf, the NUL included */
	size_t len; /* characters written */
	int overflow;
};

struct dm_target_type {
	const char *name;
	uint32_t version[3];
	enum dm_io_kind io;
	/* Parse the arguments, take the devices (dm_get_device), fill the
	 * legs.  0 or -errno with ti->error set. */
	int (*ctr)(struct dm_target *ti, int argc, char **argv);
	/* Map `len' sectors at offset `off' of the target (data ops): the
	 * leg, its sector and how many sectors of them stay on that leg. */
	void (*map)(const struct dm_target *ti, uint64_t off, uint64_t len,
		    struct dm_map_piece *out);
	/* The part of the range [off, off + len) of the target that lands
	 * on leg `leg', as [*start, *end) on its device (end == start:
	 * nothing).  For discard and write-zeroes. */
	void (*map_range)(const struct dm_target *ti, uint64_t off,
			  uint64_t len, uint32_t leg, uint64_t *start,
			  uint64_t *end);
	void (*status)(const struct dm_target *ti, enum dm_status_type type,
		       struct dm_emit *e);
	/* The target's own limits on top of its devices' (striped: io_min /
	 * io_opt from the chunk).  Optional. */
	void (*io_hints)(const struct dm_target *ti, uint32_t *io_min,
			 uint32_t *io_opt);
};

struct dm_target {
	struct dm_table *table;
	const struct dm_target_type *type;
	uint64_t begin; /* first sector of the mapped device */
	uint64_t len; /* sectors */
	struct dm_leg *legs;
	uint32_t nlegs;
	uint64_t chunk; /* striped: chunk size in sectors */
	const char *error; /* why ctr failed (static text) */
};

/* The target type registry. */
const struct dm_target_type *dm_target_type_find(const char *name);
int dm_target_type_count(void);
const struct dm_target_type *dm_target_type_at(int i);

/* Pure helpers (host-tested). */
/* Parse a decimal unsigned 64-bit number, the whole string: 0, -EINVAL. */
int dm_parse_u64(const char *s, uint64_t *out);
/* "major:minor" (decimal): 1 parsed, 0 not of that form, -EINVAL out of
 * range. */
int dm_parse_devt(const char *s, uint32_t *major, uint32_t *minor);
/* Striped arithmetic: offset `off' within a target of `stripes' stripes of
 * `chunk' sectors -> stripe, offset on the stripe's device (from its
 * start), sectors left in the chunk. */
void dm_stripe_locate(uint64_t off, uint64_t chunk, uint32_t stripes,
		      uint32_t *stripe, uint64_t *dev_off, uint64_t *left);
/* The range on stripe `s' of [off, off+len): [*start, *end) relative to
 * the stripe's device start. */
void dm_stripe_range(uint64_t off, uint64_t len, uint64_t chunk,
		     uint32_t stripes, uint32_t s, uint64_t *start,
		     uint64_t *end);
void dm_emit(struct dm_emit *e, const char *fmt, ...);

/* ==========================================================================
 * Tables (dm_table.c)
 * ========================================================================== */

struct dm_table {
	struct mapped_device *md;
	int ro; /* loaded with DM_READONLY_FLAG */
	uint32_t num_targets;
	uint32_t cap_targets;
	struct dm_target *targets; /* sorted by begin, contiguous from 0 */
	struct dm_dev *devices;
	uint64_t size; /* sectors: the end of the last target */
	/* dm_table_complete(): */
	uint32_t lbs; /* logical block size: the largest of the devices' */
	struct blk_limits limits; /* stacked */
	int completed;
};

struct dm_table *dm_table_create(struct mapped_device *md, int ro,
				 uint32_t num_targets);
/* Add a target: `params' is the parameter string (modified in place).
 * 0 or -errno (the reason logged). */
int dm_table_add_target(struct dm_table *t, const char *type, uint64_t begin,
			uint64_t len, char *params);
/* Validate the whole table (contiguity, alignment to the logical block
 * size, devices within range) and compute the stacked limits.  0 or
 * -EINVAL. */
int dm_table_complete(struct dm_table *t);
/* Record the holder links of the table's devices (md->disk holds each).
 * Called with md->ctl held, the device not removed, when the table is
 * installed.  0, -EINVAL (the devices would loop, or stack deeper than
 * the cycle check follows), -ENOMEM; links made so far stay recorded
 * (dm_table_destroy releases them). */
int dm_table_link(struct dm_table *t);
/* Destroy: targets, devices closed, claims and holder links released.
 * May sleep. */
void dm_table_destroy(struct dm_table *t);
/* The target holding `sector' (< t->size), by binary search. */
struct dm_target *dm_table_find_target(const struct dm_table *t,
				       uint64_t sector);
/* Recompute the stacked limits from the devices as they are now. */
int dm_table_compute_limits(struct dm_table *t);
/* A device for a target of table `t': "major:minor" or a path to a
 * block device node; the range [start, start+len) must lie inside it and
 * `start' must be aligned to its logical block size.  0 or -errno. */
int dm_get_device(struct dm_target *ti, const char *name, uint64_t start,
		  uint64_t len, struct dm_dev **out);
void dm_put_device(struct dm_target *ti, struct dm_dev *d);
/* Split a parameter string into arguments (whitespace separated,
 * backslash escapes the next character), in place.  0, -EINVAL (too many
 * arguments). */
int dm_split_args(char *s, int *argc, char **argv, int max);
/* Stack the limits of one device below into `acc' (bytes-based fields
 * converted to `acc''s logical block size afterwards by
 * dm_limits_finish). */
void dm_limits_init(struct blk_limits *acc);
void dm_limits_stack(struct blk_limits *acc, const struct blk_limits *lower,
		     uint32_t lower_lbs, int first);
void dm_limits_finish(struct blk_limits *acc, int has_devices);

/* The exclusive claims (one per device, counted across tables). */
int dm_claim(block_device_t *bdev);
void dm_unclaim(block_device_t *bdev);

/* ==========================================================================
 * Mapped devices (dm_core.c)
 * ========================================================================== */

struct mapped_device {
	uint32_t magic;
	struct gendisk *disk;
	uint32_t minor;
	/* g_dm_mutex */
	char name[DM_NAME_LEN];
	char uuid[DM_UUID_LEN];
	struct mapped_device *next; /* g_dm_devices */
	int listed; /* on g_dm_devices */
	int deferred_remove; /* remove on the last close */

	/* md->ctl */
	struct mutex ctl;
	struct mutex tbl; /* see the lock order above */
	struct dm_table *inactive; /* ctl + tbl */
	int suspended;
	int removed;

	/* md->lock */
	uint32_t geo_cyl, geo_heads, geo_sectors;
	uint64_t geo_start;
	int geo_set;
	spinlock_t lock;
	struct dm_table *map; /* live; written under ctl, tbl and lock */
	int block_io; /* hold new I/O back (suspended) */
	int dead; /* being removed: fail everything */
	uint32_t pending; /* requests taken for mapping, not completed */
	struct blk_request *in_head, *in_tail; /* held back, via rq_next */
	/* clones waiting for room below (their requests are in flight) */
	struct dm_clone_ctx *parked_head, *parked_tail;
	uint32_t nr_parked; /* also read without the lock (a hint) */
	struct wait_queue_head drain_wq;
	/* kblockd: parked clones, then held-back requests (dm_io.c) */
	struct blk_work io_work;

	volatile uint32_t event_nr;
	struct wait_queue_head event_wq;
	struct work_struct remove_work; /* a deferred removal */
	struct work_struct change_work; /* identity probe + CHANGE */
};

extern struct mutex g_dm_mutex;
extern const struct blk_ops g_dm_blk_ops;

/* The global event counter (create, remove, rename, table changes) and
 * its waiters (DM_DEV_ARM_POLL, poll on the control node). */
uint32_t dm_global_event(void);
extern struct wait_queue_head g_dm_global_wq;

/* Create a device: name (validated by the caller), uuid ("" none), a
 * fixed minor (persistent) or -1.  The new device comes back referenced.
 * 0, -EBUSY (name/uuid/minor in use), -ENXIO (no minor), -ENOMEM. */
int dm_create(const char *name, const char *uuid, int minor,
	      struct mapped_device **out);
/* Lookups: the device with a reference (dm_put).  NULL: none. */
struct mapped_device *dm_find_name(const char *name);
struct mapped_device *dm_find_uuid(const char *uuid);
struct mapped_device *dm_find_devt(uint32_t major, uint32_t minor);
void dm_get(struct mapped_device *md);
void dm_put(struct mapped_device *md);
/* Removal: -EBUSY when open or held and `deferred' is 0 (with `deferred'
 * the device is marked and goes on its last close: 0 is returned and
 * *was_deferred set).  `force' is unused (reserved).  May sleep. */
int dm_remove(struct mapped_device *md, int deferred, int *was_deferred);
int dm_cancel_deferred_remove(struct mapped_device *md);
/* Remove every device not in use; with `deferred' mark the others. */
void dm_remove_all(int deferred);
/* Rename / set uuid.  0, -EBUSY (taken), -EINVAL (uuid already set). */
int dm_rename(struct mapped_device *md, const char *newname,
	      const char *newuuid);
/* Install a completed table as the inactive one (replacing and
 * destroying an earlier inactive one), recording its holder links.
 * Consumes `t' (destroyed on failure).  0, -ENXIO (the device has been
 * removed), or dm_table_link's error. */
int dm_set_inactive(struct mapped_device *md, struct dm_table *t);
int dm_clear_inactive(struct mapped_device *md);
/* Suspend (flags DM_SKIP_LOCKFS_FLAG / DM_NOFLUSH_FLAG).  ctl held.
 * 0, -EINTR (a signal ended the wait; nothing changed). */
int dm_suspend_locked(struct mapped_device *md, uint32_t flags);
/* Resume: swap in the inactive table if there is one (suspending first),
 * then let I/O run.  ctl held.  *changed: the device went live with a
 * new table or came out of suspension (an event and an identity probe
 * are due -- dm_after_resume() once ctl is released). */
int dm_resume_locked(struct mapped_device *md, uint32_t flags,
		     int *changed);
void dm_after_resume(struct mapped_device *md);
/* The device's state for DM_DEV_STATUS and friends (ctl held). */
int dm_open_count(struct mapped_device *md);
int dm_is_read_only(struct mapped_device *md);
void dm_event(struct mapped_device *md);
/* A snapshot of the device list for DM_LIST_DEVICES, ordered by minor:
 * *out (kfree) holds *n entries.  0, -ENOMEM. */
struct dm_list_ent {
	uint32_t minor;
	uint32_t event_nr;
	char name[DM_NAME_LEN];
	char uuid[DM_UUID_LEN];
};
int dm_snapshot_devices(struct dm_list_ent **out, int *n);
/* Valid names and uuids: length, no control characters; names also no
 * '/' and not "control", "." or "..".  1 valid. */
int dm_name_valid(const char *name, int is_uuid);

/* ==========================================================================
 * I/O (dm_io.c)
 * ========================================================================== */

/* blk_ops->submit: maps `rq' right here (any context, never sleeps). */
int dm_submit(struct gendisk *disk, struct blk_request *rq);
/* md->io_work's function (blk_work_init(&md->io_work, dm_io_work, md)). */
void dm_io_work(void *arg);
/* Run md->io_work now: what was held back during a suspension, and the
 * parked clones.  Any context. */
void dm_io_kick(struct mapped_device *md);
/* Fail every held-back request with -EIO and stop accepting (removal);
 * parked clones go on being tried. */
void dm_io_kill(struct mapped_device *md);

/* ==========================================================================
 * Control interface (dm_ioctl.c)
 * ========================================================================== */

/* Per open control file. */
struct dm_ctl_file {
	uint32_t armed_event; /* the global event DM_DEV_ARM_POLL saw */
};
long dm_ctl_ioctl(struct dm_ctl_file *f, unsigned long cmd, void *argp);
/* The pieces of dm_ctl_ioctl after and around the copying (host-tested). */
int dm_ctl_check_version(const uint32_t in[3], uint32_t out[3]);
int dm_ctl_cmd_params(unsigned nr);
int dm_ctl_dispatch(struct dm_ctl_file *f, unsigned nr, struct dm_ioctl *p,
		    size_t psize);
/* Poll on the control file: readable when a global event happened since
 * the last DM_DEV_ARM_POLL. */
int dm_ctl_event_pending(const struct dm_ctl_file *f);

#endif /* LIKEOS_DM_INT_H */

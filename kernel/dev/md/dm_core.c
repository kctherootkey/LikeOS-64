// LikeOS - device-mapper: mapped devices
//
// A mapped device is a gendisk of kind BLK_DISK_DM named dm-<minor>
// (major 253), with the map name and uuid userland gave it, two table
// slots (inactive: loaded, waiting; live: what I/O uses) and a suspend
// state.  Its lifetime is the disk's: the device list holds the disk's
// registry reference until removal, lookups take further disk references
// (dm_get/dm_put), and the last one frees the mapped device (free_disk).
//
// Life cycle, as the control interface drives it:
//   create    a disk of capacity 0, no table: /dev/dm-N and
//             /dev/mapper/<name> appear, an ADD event goes out
//   load      a table into the inactive slot (dm_set_inactive)
//   resume    suspend if a table is waiting and the device is live, swap
//             the waiting table in (limits, size, read-only state), let
//             I/O run; then -- outside the control lock, on a work item --
//             probe the filesystem identity and send CHANGE
//   suspend   hold new I/O back, wait for what is in flight (after writing
//             back the filesystems mounted from the device unless
//             DM_SKIP_LOCKFS_FLAG)
//   remove    refused while the device is open or mounted (a deferred
//             removal waits for the last close instead); otherwise the
//             disk is taken down for new users, held-back I/O fails, I/O
//             in flight is waited for, the tables are destroyed (devices
//             below released) and the disk deleted (REMOVE event).
//
// Events: md->event_nr counts the device's events (a rename while a table
// is live; none of the targets here raise events of their own), DM_DEV_WAIT
// waits on it; the global counter (any device created, removed or renamed,
// or a device event) is what DM_DEV_ARM_POLL and poll() on the control node
// watch.
//
// Copyright (C) 2026 The LikeOS Project

#include "dm_int.h"
#ifndef DM_HOST_TEST
#include <kernel/fs/devevent.h>
#include <kernel/fs/device.h>
#include <kernel/fs/vfs.h>
#include <kernel/ke/ida.h>
#include <kernel/ke/uaccess.h>
#include <kernel/uapi/hdreg.h>
#endif

DEFINE_MUTEX(g_dm_mutex);
DECLARE_WAIT_QUEUE_HEAD(g_dm_global_wq);

/* g_dm_mutex */
static struct mapped_device *g_dm_devices;
static DEFINE_IDA(g_dm_minor_ida);
static volatile uint32_t g_dm_event_seq;

static void dm_remove_work(struct work_struct *w);
static void dm_change_work(struct work_struct *w);

/* ==========================================================================
 * Events
 * ========================================================================== */

uint32_t dm_global_event(void)
{
	return __atomic_load_n(&g_dm_event_seq, __ATOMIC_ACQUIRE);
}

static void dm_global_event_raise(void)
{
	__atomic_add_fetch(&g_dm_event_seq, 1, __ATOMIC_SEQ_CST);
	wq_wake_all(&g_dm_global_wq);
#ifndef DM_HOST_TEST
	/* pollers of the control node */
	poll_notify_wq(&g_dm_global_wq);
#endif
}

void dm_event(struct mapped_device *md)
{
	__atomic_add_fetch(&md->event_nr, 1, __ATOMIC_SEQ_CST);
	wq_wake_all(&md->event_wq);
	dm_global_event_raise();
}

/* ==========================================================================
 * Names
 * ========================================================================== */

int dm_name_valid(const char *s, int is_uuid)
{
	size_t n = 0;
	size_t max = is_uuid ? DM_UUID_LEN : DM_NAME_LEN;

	if (!s)
		return 0;
	for (; s[n]; n++) {
		unsigned char c = (unsigned char)s[n];

		if (n + 1 >= max)
			return 0;
		/* '/' would make the /dev/mapper name a path; control
		 * characters have no business in a node or link name */
		if ((c == '/' && !is_uuid) || c < 0x20 || c == 0x7f)
			return 0;
	}
	if (is_uuid)
		return 1;
	if (!n || kstrcmp(s, ".") == 0 || kstrcmp(s, "..") == 0 ||
	    kstrcmp(s, DM_CONTROL_NODE) == 0)
		return 0;
	return 1;
}

/* ==========================================================================
 * References and lookup
 * ========================================================================== */

void dm_get(struct mapped_device *md)
{
	disk_get(md->disk);
}

void dm_put(struct mapped_device *md)
{
	disk_put(md->disk);
}

static struct mapped_device *dm_find_locked(const char *name, const char *uuid,
					    int by_devt, uint32_t minor)
{
	for (struct mapped_device *md = g_dm_devices; md; md = md->next) {
		if (name && kstrcmp(md->name, name) == 0)
			return md;
		if (uuid && uuid[0] && kstrcmp(md->uuid, uuid) == 0)
			return md;
		if (by_devt && md->minor == minor)
			return md;
	}
	return NULL;
}

static struct mapped_device *dm_find(const char *name, const char *uuid,
				     int by_devt, uint32_t minor)
{
	struct mapped_device *md;

	mutex_lock(&g_dm_mutex);
	md = dm_find_locked(name, uuid, by_devt, minor);
	if (md)
		dm_get(md);
	mutex_unlock(&g_dm_mutex);
	return md;
}

struct mapped_device *dm_find_name(const char *name)
{
	return dm_find(name, NULL, 0, 0);
}

struct mapped_device *dm_find_uuid(const char *uuid)
{
	if (!uuid || !uuid[0])
		return NULL;
	return dm_find(NULL, uuid, 0, 0);
}

struct mapped_device *dm_find_devt(uint32_t major, uint32_t minor)
{
	if (major != DM_MAJOR)
		return NULL;
	return dm_find(NULL, NULL, 1, minor);
}

int dm_snapshot_devices(struct dm_list_ent **out, int *count)
{
	struct dm_list_ent *e;
	int n = 0, i = 0;

	*out = NULL;
	*count = 0;
	mutex_lock(&g_dm_mutex);
	for (struct mapped_device *md = g_dm_devices; md; md = md->next)
		n++;
	if (!n) {
		mutex_unlock(&g_dm_mutex);
		return 0;
	}
	e = (struct dm_list_ent *)kcalloc((size_t)n, sizeof(*e));
	if (!e) {
		mutex_unlock(&g_dm_mutex);
		return -ENOMEM;
	}
	for (struct mapped_device *md = g_dm_devices; md && i < n;
	     md = md->next, i++) {
		int j = i;

		/* insertion by minor */
		while (j > 0 && e[j - 1].minor > md->minor) {
			e[j] = e[j - 1];
			j--;
		}
		e[j].minor = md->minor;
		e[j].event_nr = __atomic_load_n(&md->event_nr, __ATOMIC_ACQUIRE);
		ksnprintf(e[j].name, sizeof(e[j].name), "%s", md->name);
		ksnprintf(e[j].uuid, sizeof(e[j].uuid), "%s", md->uuid);
	}
	mutex_unlock(&g_dm_mutex);
	*out = e;
	*count = i;
	return 0;
}

/* ==========================================================================
 * The disk's operations
 * ========================================================================== */

static void dm_free_disk(struct gendisk *disk)
{
	struct mapped_device *md = (struct mapped_device *)disk->private_data;

	if (!md)
		return;
	WARN_ON(md->map || md->inactive || md->pending || md->in_head ||
		md->parked_head);
	md->magic = 0;
	disk->private_data = NULL;
	kfree(md);
}

static void dm_last_close(struct gendisk *disk)
{
	struct mapped_device *md = (struct mapped_device *)disk->private_data;

	if (!md || !__atomic_load_n(&md->deferred_remove, __ATOMIC_ACQUIRE))
		return;
	/* The removal sleeps (it waits for I/O): on a work item, which
	 * holds a reference until it ran. */
	dm_get(md);
	if (!queue_work(system_wq, &md->remove_work))
		dm_put(md);
}

static long dm_blk_ioctl(block_device_t *bdev, unsigned long cmd, void *argp,
			 struct task *cur)
{
	struct mapped_device *md;
	struct hd_geometry g;
	uint64_t fl;
	int set;

	(void)cur;
	if (cmd != HDIO_GETGEO || !bdev || !bdev->disk)
		return -ENOTTY;
	md = (struct mapped_device *)bdev->disk->private_data;
	if (!md)
		return -ENOTTY;
	mm_memset(&g, 0, sizeof(g));
	spin_lock_irqsave(&md->lock, &fl);
	set = md->geo_set;
	g.heads = (unsigned char)md->geo_heads;
	g.sectors = (unsigned char)md->geo_sectors;
	g.cylinders = (unsigned short)md->geo_cyl;
	g.start = md->geo_start;
	spin_unlock_irqrestore(&md->lock, fl);
	if (!set)
		return -ENOTTY; /* the generic answer from the size */
	if (!argp)
		return -EINVAL;
	return copy_to_user(argp, &g, sizeof(g)) ? -EFAULT : 0;
}

const struct blk_ops g_dm_blk_ops = {
	.name = "device-mapper",
	.submit = dm_submit,
	.ioctl = dm_blk_ioctl,
	.free_disk = dm_free_disk,
	.last_close = dm_last_close,
};

/* The opens of the device.  An exclusive claim is not counted on top:
 * whoever claims and opens (a table above, an O_EXCL open) is one user,
 * counted by its open.  A mount, though, claims the device without
 * opening it, and userland reads open_count 0 as "nobody uses it" without
 * looking further (lvm's in-use check, libdm's deactivation of a tree):
 * a device claimed but not opened counts as one open, as a mount does
 * where mounting opens the device. */
int dm_open_count(struct mapped_device *md)
{
	int n;

	blk_mutex_lock(&g_disk_registry_mutex);
	n = md->disk->bdev.open_count;
	if (!n && md->disk->bdev.holder)
		n = 1;
	blk_mutex_unlock(&g_disk_registry_mutex);
	return n;
}

int dm_is_read_only(struct mapped_device *md)
{
	return (md->disk->flags & GENHD_FL_RO) ? 1 : 0;
}

/* ==========================================================================
 * Creation
 * ========================================================================== */

int dm_create(const char *name, const char *uuid, int minor,
	      struct mapped_device **out)
{
	struct mapped_device *md;
	struct gendisk *disk;
	char dname[DISK_NAME_LEN];
	int id, rc;

	md = (struct mapped_device *)kcalloc(1, sizeof(*md));
	if (!md)
		return -ENOMEM;
	md->magic = DM_MD_MAGIC;
	mutex_init(&md->ctl, "dm_ctl");
	mutex_init(&md->tbl, "dm_tbl");
	spinlock_init(&md->lock, "dm_md");
	wq_head_init(&md->drain_wq, "dm_drain");
	wq_head_init(&md->event_wq, "dm_event");
	blk_work_init(&md->io_work, dm_io_work, md);
	INIT_WORK(&md->remove_work, dm_remove_work);
	INIT_WORK(&md->change_work, dm_change_work);
	ksnprintf(md->name, sizeof(md->name), "%s", name);
	ksnprintf(md->uuid, sizeof(md->uuid), "%s", uuid ? uuid : "");

	mutex_lock(&g_dm_mutex);
	if (dm_find_locked(md->name, md->uuid, 0, 0)) {
		mutex_unlock(&g_dm_mutex);
		kfree(md);
		return -EBUSY;
	}
	if (minor >= 0) {
		if ((uint32_t)minor > DM_MAX_MINOR) {
			id = -ENXIO;
		} else {
			id = ida_alloc_exact(&g_dm_minor_ida, (unsigned)minor);
			if (id < 0)
				id = -EBUSY;
		}
	} else {
		id = ida_alloc_range(&g_dm_minor_ida, 0, DM_MAX_MINOR);
		if (id < 0)
			id = -ENXIO;
	}
	if (id < 0) {
		mutex_unlock(&g_dm_mutex);
		kfree(md);
		return id;
	}
	md->minor = (uint32_t)id;
	ksnprintf(dname, sizeof(dname), "dm-%u", md->minor);
	disk = disk_alloc_devt(BLK_DISK_DM, &g_dm_blk_ops, md, dname, DM_MAJOR,
			       md->minor);
	if (!disk) {
		ida_free(&g_dm_minor_ida, md->minor);
		mutex_unlock(&g_dm_mutex);
		kfree(md);
		return -ENOMEM;
	}
	md->disk = disk;
	/* An empty device until a table goes live. */
	disk->capacity = 0;
	disk->limits.queue_depth = DM_QUEUE_DEPTH;
	disk->limits.rotational = 0;
	ksnprintf(disk->map_name, sizeof(disk->map_name), "%s", md->name);
	ksnprintf(disk->map_uuid, sizeof(disk->map_uuid), "%s", md->uuid);
	disk->map_alias = 1;
	rc = disk_add(disk);
	if (rc) {
		uint32_t m = md->minor;

		/* The disk's last reference frees md (dm_free_disk); the
		 * minor is free again only once the disk no longer holds
		 * 253:m in the block layer's list. */
		disk_del(disk);
		ida_free(&g_dm_minor_ida, m);
		mutex_unlock(&g_dm_mutex);
		return rc;
	}
	if (disk->queue)
		(void)blk_queue_set_scheduler(disk->queue, "none");
	md->next = g_dm_devices;
	g_dm_devices = md;
	md->listed = 1;
	dm_get(md); /* the caller's */
	mutex_unlock(&g_dm_mutex);
	dm_global_event_raise();
	*out = md;
	return 0;
}

/* ==========================================================================
 * Table slots
 * ========================================================================== */

int dm_set_inactive(struct mapped_device *md, struct dm_table *t)
{
	struct dm_table *old;
	int rc;

	mutex_lock(&md->ctl);
	if (md->removed) {
		mutex_unlock(&md->ctl);
		dm_table_destroy(t);
		return -ENXIO;
	}
	/* The holder links only now, under ctl: a removal (which marks the
	 * device removed under ctl, then deletes the disk) either came
	 * first -- refused above, the table never linked -- or comes after
	 * and destroys this table, links and all, before the disk goes. */
	rc = dm_table_link(t);
	if (rc) {
		mutex_unlock(&md->ctl);
		dm_table_destroy(t);
		return rc;
	}
	mutex_lock(&md->tbl);
	old = md->inactive;
	md->inactive = t;
	mutex_unlock(&md->tbl);
	mutex_unlock(&md->ctl);
	dm_table_destroy(old);
	return 0;
}

int dm_clear_inactive(struct mapped_device *md)
{
	struct dm_table *old;

	mutex_lock(&md->ctl);
	if (md->removed) {
		mutex_unlock(&md->ctl);
		return -ENXIO;
	}
	mutex_lock(&md->tbl);
	old = md->inactive;
	md->inactive = NULL;
	mutex_unlock(&md->tbl);
	mutex_unlock(&md->ctl);
	dm_table_destroy(old);
	return 0;
}

/* ==========================================================================
 * Suspend, resume, swap
 * ========================================================================== */

int dm_suspend_locked(struct mapped_device *md, uint32_t flags)
{
	uint64_t fl;
	long r;

	if (md->suspended)
		return 0;
	/* Write back the filesystems on the device first, while their I/O
	 * still flows. */
	if (!(flags & DM_SKIP_LOCKFS_FLAG) && md->map)
		(void)vfs_sync_bdev(&md->disk->bdev);
	spin_lock_irqsave(&md->lock, &fl);
	md->block_io = 1;
	spin_unlock_irqrestore(&md->lock, fl);
	/* Requests already taken for mapping complete (their parked clones
	 * go on being submitted); new ones wait on the incoming list.  NOFLUSH changes nothing here: no target keeps
	 * requests of its own that a flush would push out. */
	r = __wait_event_core(md->drain_wq,
			      __atomic_load_n(&md->pending, __ATOMIC_ACQUIRE) ==
				      0,
			      0, WQ_WAIT_INTERRUPTIBLE);
	if (r < 0) {
		spin_lock_irqsave(&md->lock, &fl);
		md->block_io = 0;
		spin_unlock_irqrestore(&md->lock, fl);
		dm_io_kick(md);
		return -EINTR;
	}
	md->suspended = 1;
	__atomic_store_n(&md->disk->map_suspended, 1, __ATOMIC_RELEASE);
	return 0;
}

/* Make table `t' live.  ctl held, device suspended.  On success *old is
 * the table that was live (or NULL). */
static int dm_swap_locked(struct mapped_device *md, struct dm_table *t,
			  struct dm_table **old)
{
	struct gendisk *disk = md->disk;
	struct blk_limits lim;
	uint32_t lbs, cur;
	uint64_t fl;
	int rc, busy;

	rc = dm_table_compute_limits(t);
	if (rc) {
		kprintf(DM_LOG "%s: the devices of the new table changed (%d)\n",
			disk->disk_name, rc);
		return -EINVAL;
	}
	lbs = t->limits.logical_block_size;
	cur = disk->limits.logical_block_size;
	if (lbs != cur) {
		blk_mutex_lock(&g_disk_registry_mutex);
		busy = disk->bdev.open_count || disk->bdev.holder;
		blk_mutex_unlock(&g_disk_registry_mutex);
		if (busy) {
			kprintf(DM_LOG "%s: logical block size change %u -> %u refused while the device is in use\n",
				disk->disk_name, cur, lbs);
			return -EINVAL;
		}
	}
	queue_limits_start_update(disk->queue, &lim);
	lim = t->limits;
	rc = queue_limits_commit_update(disk->queue, &lim);
	if (rc) {
		kprintf(DM_LOG "%s: the stacked limits were refused (%d)\n",
			disk->disk_name, rc);
		return rc;
	}
	mutex_lock(&md->tbl);
	spin_lock_irqsave(&md->lock, &fl);
	*old = md->map;
	md->map = t;
	if (!*old || (*old)->size != t->size) {
		/* a geometry set for the old size no longer describes it */
		md->geo_set = 0;
		md->geo_cyl = md->geo_heads = md->geo_sectors = 0;
		md->geo_start = 0;
	}
	spin_unlock_irqrestore(&md->lock, fl);
	mutex_unlock(&md->tbl);
	(void)set_capacity_and_notify(disk, t->size / (lbs / DM_SECTOR));
	disk_set_ro(disk, t->ro);
	return 0;
}

int dm_resume_locked(struct mapped_device *md, uint32_t flags, int *changed)
{
	struct dm_table *t = md->inactive, *old = NULL;
	uint64_t fl;
	int rc;

	*changed = 0;
	if (t) {
		if (!md->suspended) {
			rc = dm_suspend_locked(md, flags);
			if (rc)
				return rc;
		}
		mutex_lock(&md->tbl);
		md->inactive = NULL;
		mutex_unlock(&md->tbl);
		rc = dm_swap_locked(md, t, &old);
		if (rc) {
			/* The new table is dropped; the device stays
			 * suspended with what it had. */
			dm_table_destroy(t);
			return rc;
		}
		dm_table_destroy(old);
		*changed = 1;
	}
	if (md->suspended) {
		if (!md->map)
			return -EINVAL; /* nothing to resume to */
		spin_lock_irqsave(&md->lock, &fl);
		md->block_io = 0;
		spin_unlock_irqrestore(&md->lock, fl);
		md->suspended = 0;
		__atomic_store_n(&md->disk->map_suspended, 0,
				 __ATOMIC_RELEASE);
		/* what was held back */
		dm_io_kick(md);
		*changed = 1;
	}
	return 0;
}

static void dm_change_work(struct work_struct *w)
{
	struct mapped_device *md =
		container_of(w, struct mapped_device, change_work);

	/* The filesystem inside (logged, /dev/disk/by-uuid, by-label), then
	 * the CHANGE event, so a listener finds the links in place.  Not
	 * for a device removed meanwhile (its REMOVE went out). */
	if (!__atomic_load_n(&md->removed, __ATOMIC_ACQUIRE)) {
		genhd_refresh_identity(&md->disk->bdev);
		blk_devevent(&md->disk->bdev, DEVICE_EVENT_CHANGE);
	}
	dm_put(md);
}

void dm_after_resume(struct mapped_device *md)
{
	dm_get(md);
	if (!queue_work(system_long_wq, &md->change_work))
		dm_put(md); /* one is pending already: it covers this too */
}

/* ==========================================================================
 * Rename
 * ========================================================================== */

int dm_rename(struct mapped_device *md, const char *newname,
	      const char *newuuid)
{
	int rc = 0;

	mutex_lock(&md->ctl);
	if (md->removed) {
		mutex_unlock(&md->ctl);
		return -ENXIO;
	}
	mutex_lock(&g_dm_mutex);
	if (newuuid) {
		if (md->uuid[0]) {
			kprintf(DM_LOG "%s: unable to change uuid of a device whose uuid is set\n",
				md->name);
			rc = -EINVAL;
		} else if (dm_find_locked(NULL, newuuid, 0, 0)) {
			rc = -EBUSY;
		} else {
			ksnprintf(md->uuid, sizeof(md->uuid), "%s", newuuid);
		}
	} else if (dm_find_locked(newname, NULL, 0, 0)) {
		rc = -EBUSY;
	} else {
		ksnprintf(md->name, sizeof(md->name), "%s", newname);
	}
	mutex_unlock(&g_dm_mutex);
	if (!rc) {
		(void)disk_set_map_ids(md->disk, newuuid ? NULL : newname,
				       newuuid, -1);
		/* a device event only with a live table to report on;
		 * the global event always */
		if (__atomic_load_n(&md->map, __ATOMIC_ACQUIRE))
			dm_event(md);
		else
			dm_global_event_raise();
		blk_devevent(&md->disk->bdev, DEVICE_EVENT_CHANGE);
	}
	mutex_unlock(&md->ctl);
	return rc;
}

/* ==========================================================================
 * Removal
 * ========================================================================== */

/* dm_remove(); with `only_marked' (the deferred removal's work item) only
 * a device still marked for deferred removal goes: the mark is tested
 * under ctl, which @cancel_deferred_remove holds while it clears it. */
static int dm_remove_common(struct mapped_device *md, int deferred,
			    int *was_deferred, int only_marked)
{
	struct dm_table *live, *inactive;
	uint64_t fl;
	int rc;

	if (was_deferred)
		*was_deferred = 0;
	mutex_lock(&md->ctl);
	if (md->removed) {
		mutex_unlock(&md->ctl);
		return -ENXIO;
	}
	if (only_marked &&
	    !__atomic_load_n(&md->deferred_remove, __ATOMIC_ACQUIRE)) {
		mutex_unlock(&md->ctl);
		return -EBUSY;
	}
	rc = disk_del_prepare(md->disk, 1);
	if (rc == -EBUSY) {
		if (deferred) {
			mutex_lock(&g_dm_mutex);
			__atomic_store_n(&md->deferred_remove, 1,
					 __ATOMIC_RELEASE);
			mutex_unlock(&g_dm_mutex);
			/* What userland without udev does for a deferred
			 * removal (it unlinks /dev/mapper/<name> right after
			 * the ioctl): the name node goes now, the device on its
			 * last close.  Cancelling brings the node back. */
			(void)disk_set_map_ids(md->disk, NULL, NULL, 0);
			if (was_deferred)
				*was_deferred = 1;
			mutex_unlock(&md->ctl);
			/* It may have gone idle meanwhile. */
			if (!dm_open_count(md))
				dm_last_close(md->disk);
			return 0;
		}
		mutex_unlock(&md->ctl);
		return -EBUSY;
	}
	if (rc) {
		mutex_unlock(&md->ctl);
		return rc == -EINVAL ? -ENXIO : rc;
	}
	__atomic_store_n(&md->removed, 1, __ATOMIC_RELEASE);
	mutex_lock(&g_dm_mutex);
	for (struct mapped_device **pp = &g_dm_devices; *pp;
	     pp = &(*pp)->next)
		if (*pp == md) {
			*pp = md->next;
			break;
		}
	md->listed = 0;
	mutex_unlock(&g_dm_mutex);

	/* Held-back and arriving requests fail; wait for those in flight,
	 * after which no request uses a table any more. */
	dm_io_kill(md);
	wait_event(md->drain_wq,
		   __atomic_load_n(&md->pending, __ATOMIC_ACQUIRE) == 0);
	mutex_lock(&md->tbl);
	spin_lock_irqsave(&md->lock, &fl);
	live = md->map;
	md->map = NULL;
	spin_unlock_irqrestore(&md->lock, fl);
	inactive = md->inactive;
	md->inactive = NULL;
	mutex_unlock(&md->tbl);
	md->suspended = 0;
	/* The devices below are released (and unlinked as holders) before
	 * the disk goes. */
	dm_table_destroy(live);
	dm_table_destroy(inactive);
	mutex_unlock(&md->ctl);

	/* The disk: nodes, sysfs, REMOVE event; its queue drains (anything
	 * still queued reaches dm_submit and fails). */
	disk_del(md->disk);
	/* Idle by now (nothing in flight, nothing held back, so nothing
	 * parked); a run that is still finishing is waited for. */
	WARN_ON(blk_work_cancel_sync(&md->io_work, 5000) != 0);
	mutex_lock(&g_dm_mutex);
	ida_free(&g_dm_minor_ida, md->minor);
	mutex_unlock(&g_dm_mutex);
	dm_global_event_raise();
	return 0;
}

int dm_remove(struct mapped_device *md, int deferred, int *was_deferred)
{
	return dm_remove_common(md, deferred, was_deferred, 0);
}

static void dm_remove_work(struct work_struct *w)
{
	struct mapped_device *md =
		container_of(w, struct mapped_device, remove_work);

	/* Only while still marked (a cancel may have come in between).  In
	 * use again (opened meanwhile): it stays marked and goes on the next
	 * last close. */
	(void)dm_remove_common(md, 0, NULL, 1);
	dm_put(md);
}

int dm_cancel_deferred_remove(struct mapped_device *md)
{
	int was;

	mutex_lock(&md->ctl);
	if (md->removed) {
		mutex_unlock(&md->ctl);
		return -EBUSY;
	}
	mutex_lock(&g_dm_mutex);
	was = md->deferred_remove;
	__atomic_store_n(&md->deferred_remove, 0, __ATOMIC_RELEASE);
	mutex_unlock(&g_dm_mutex);
	if (was)
		(void)disk_set_map_ids(md->disk, NULL, NULL, 1);
	mutex_unlock(&md->ctl);
	return 0;
}

void dm_remove_all(int deferred)
{
	int progress, left;

	/* Devices stacked on others keep those open: remove in passes until
	 * a pass removes nothing. */
	do {
		struct mapped_device **list;
		int n = 0, i;

		progress = 0;
		left = 0;
		mutex_lock(&g_dm_mutex);
		for (struct mapped_device *md = g_dm_devices; md; md = md->next)
			n++;
		list = n ? (struct mapped_device **)kcalloc((size_t)n,
							    sizeof(*list)) :
			   NULL;
		if (n && !list) {
			mutex_unlock(&g_dm_mutex);
			return;
		}
		i = 0;
		for (struct mapped_device *md = g_dm_devices; md && i < n;
		     md = md->next) {
			dm_get(md);
			list[i++] = md;
		}
		mutex_unlock(&g_dm_mutex);
		for (i = 0; i < n; i++) {
			if (dm_remove(list[i], 0, NULL) == 0)
				progress = 1;
			else
				left++;
		}
		if (!progress && deferred)
			for (i = 0; i < n; i++)
				(void)dm_remove(list[i], 1, NULL);
		for (i = 0; i < n; i++)
			dm_put(list[i]);
		kfree(list);
	} while (progress && left);
	if (left)
		kprintf(DM_LOG "remove_all left %d open device(s)\n", left);
}

// LikeOS - device-mapper: the control interface
//
// Every command arrives as an ioctl on /dev/mapper/control with a struct
// dm_ioctl header (kernel/uapi/dm_ioctl.h, interface version 4) followed by
// a command-specific data area.  The header names the device (by name, by
// uuid or by its dev_t), the data area carries target specs, a new name, a
// message or a geometry; answers go back in the same buffer: the header
// with the device's state, results at data_start (8-byte aligned after the
// header).  When results do not fit, DM_BUFFER_FULL_FLAG asks the caller to
// retry with a bigger buffer.
//
// The handling, in order:
//   - only root; the ioctl type must be the device-mapper's
//   - the caller's interface version: major 4, minor not newer than ours;
//     our version is written back in every case
//   - DM_VERSION ends there
//   - the header and (for commands with a data area) the whole buffer are
//     copied in; DM_SECURE_DATA_FLAG wipes the caller's buffer at once and
//     the kernel copy when done
//   - name / uuid sanity: both given is refused (except at create), both
//     are NUL-terminated by force
//   - the command runs on the kernel copy; on success data_size bytes go
//     back (the header alone for commands without output)
//
// dm_ctl_dispatch() is the part after the copying, host-tested.
//
// Copyright (C) 2026 The LikeOS Project

#include "dm_int.h"
#ifndef DM_HOST_TEST
#include <kernel/ke/uaccess.h>
#include <kernel/ke/cred.h>
#include <kernel/fs/kdev_t.h>
#endif

/* Where the data area starts in the input: right after the header's
 * fixed fields. */
#define DM_HDR_SIZE ((size_t)__builtin_offsetof(struct dm_ioctl, data))
/* Where results start in the output. */
#define DM_OUT_START (((size_t)sizeof(struct dm_ioctl) + 7u) & ~(size_t)7u)

#define DM_ALIGN8(x) (((x) + 7u) & ~(size_t)7u)

/* Command properties: only the header is copied in.  (The global event
 * that create, remove and rename raise comes from dm_core.c.) */
#define DMC_NO_PARAMS 1u

typedef int (*dm_cmd_fn)(struct dm_ctl_file *f, struct dm_ioctl *p,
			 size_t psize);

/* ==========================================================================
 * Helpers
 * ========================================================================== */

/* A NUL inside [s, end): 0 yes, -EINVAL no. */
static int dm_str_bounded(const char *s, const char *end)
{
	while (s < end)
		if (!*s++)
			return 0;
	return -EINVAL;
}

/* The result area: from data_start (fixed at DM_OUT_START) to the end of the
 * caller's buffer. */
static char *dm_result_buffer(struct dm_ioctl *p, size_t psize, size_t *len)
{
	p->data_start = (uint32_t)DM_OUT_START;
	*len = psize > DM_OUT_START ? psize - DM_OUT_START : 0;
	return (char *)p + DM_OUT_START;
}

static void dm_copy_ids(struct mapped_device *md, struct dm_ioctl *p)
{
	mutex_lock(&g_dm_mutex);
	ksnprintf(p->name, sizeof(p->name), "%s", md->name);
	ksnprintf(p->uuid, sizeof(p->uuid), "%s", md->uuid);
	mutex_unlock(&g_dm_mutex);
}

/* The device the header names (uuid, else name, else dev), referenced.
 * Writes the device's name and uuid into the header and reports whether an
 * inactive table is loaded. */
static struct mapped_device *dm_find_param(struct dm_ioctl *p)
{
	struct mapped_device *md;

	if (p->uuid[0]) {
		if (p->name[0] || p->dev)
			return NULL;
		md = dm_find_uuid(p->uuid);
	} else if (p->name[0]) {
		if (p->dev)
			return NULL;
		md = dm_find_name(p->name);
	} else if (p->dev) {
		md = dm_find_devt(kdev_major(p->dev), kdev_minor(p->dev));
	} else {
		return NULL;
	}
	if (!md)
		return NULL;
	dm_copy_ids(md, p);
	mutex_lock(&md->tbl);
	if (md->inactive)
		p->flags |= DM_INACTIVE_PRESENT_FLAG;
	else
		p->flags &= ~(uint32_t)DM_INACTIVE_PRESENT_FLAG;
	mutex_unlock(&md->tbl);
	return md;
}

/* The device's state into the header.  md->tbl held. */
static void dm_status_tbl(struct mapped_device *md, struct dm_ioctl *p)
{
	struct dm_table *live = md->map, *in = md->inactive;

	p->flags &= ~(uint32_t)(DM_SUSPEND_FLAG | DM_READONLY_FLAG |
				DM_ACTIVE_PRESENT_FLAG |
				DM_INTERNAL_SUSPEND_FLAG);
	if (__atomic_load_n(&md->suspended, __ATOMIC_ACQUIRE))
		p->flags |= DM_SUSPEND_FLAG;
	if (__atomic_load_n(&md->deferred_remove, __ATOMIC_ACQUIRE))
		p->flags |= DM_DEFERRED_REMOVE;
	p->dev = kdev_encode(DM_MAJOR, md->minor);
	p->open_count = dm_open_count(md);
	p->event_nr = __atomic_load_n(&md->event_nr, __ATOMIC_ACQUIRE);
	p->target_count = 0;
	if (live) {
		if (!(p->flags & DM_QUERY_INACTIVE_TABLE_FLAG)) {
			if (dm_is_read_only(md))
				p->flags |= DM_READONLY_FLAG;
			p->target_count = live->num_targets;
		}
		p->flags |= DM_ACTIVE_PRESENT_FLAG;
	}
	if ((p->flags & DM_QUERY_INACTIVE_TABLE_FLAG) && in) {
		if (in->ro)
			p->flags |= DM_READONLY_FLAG;
		p->target_count = in->num_targets;
	}
}

static void dm_status(struct mapped_device *md, struct dm_ioctl *p)
{
	mutex_lock(&md->tbl);
	dm_status_tbl(md, p);
	mutex_unlock(&md->tbl);
}

/* The table a query is about (tbl held). */
static struct dm_table *dm_query_table(struct mapped_device *md,
				       const struct dm_ioctl *p)
{
	return (p->flags & DM_QUERY_INACTIVE_TABLE_FLAG) ? md->inactive :
							   md->map;
}

/* ==========================================================================
 * Device list and creation
 * ========================================================================== */

static int dm_cmd_remove_all(struct dm_ctl_file *f, struct dm_ioctl *p,
			     size_t psize)
{
	(void)f;
	(void)psize;
	dm_remove_all((p->flags & DM_DEFERRED_REMOVE) ? 1 : 0);
	p->data_size = 0; /* nothing goes back */
	return 0;
}

static int dm_cmd_list_devices(struct dm_ctl_file *f, struct dm_ioctl *p,
			       size_t psize)
{
	struct dm_list_ent *ents = NULL;
	int n = 0, rc, with_uuid = (p->flags & DM_UUID_FLAG) ? 1 : 0;
	size_t needed = 0, len, off;
	char *buf;
	struct dm_name_list *prev = NULL;

	(void)f;
	rc = dm_snapshot_devices(&ents, &n);
	if (rc)
		return rc;
	for (int i = 0; i < n; i++) {
		needed += DM_ALIGN8(__builtin_offsetof(struct dm_name_list,
						       name) +
				   kstrlen(ents[i].name) + 1);
		needed += DM_ALIGN8(2 * sizeof(uint32_t));
		if (with_uuid && ents[i].uuid[0])
			needed += DM_ALIGN8(kstrlen(ents[i].uuid) + 1);
	}
	buf = dm_result_buffer(p, psize, &len);
	if (len < needed || len < sizeof(uint64_t)) {
		p->flags |= DM_BUFFER_FULL_FLAG;
		kfree(ents);
		return 0;
	}
	/* An empty list is one dev of 0: it goes back too. */
	p->data_size = (uint32_t)(p->data_start +
				  (needed ? needed : sizeof(uint64_t)));
	mm_memset(buf, 0, needed ? needed : sizeof(uint64_t));
	off = 0;
	for (int i = 0; i < n; i++) {
		struct dm_name_list *nl = (struct dm_name_list *)(buf + off);
		size_t nlen = kstrlen(ents[i].name);
		uint32_t *ev;

		if (prev)
			prev->next = (uint32_t)((char *)nl - (char *)prev);
		nl->dev = kdev_encode(DM_MAJOR, ents[i].minor);
		nl->next = 0;
		mm_memcpy(nl->name, ents[i].name, nlen + 1);
		prev = nl;
		off = DM_ALIGN8(off + __builtin_offsetof(struct dm_name_list,
							 name) +
				nlen + 1);
		ev = (uint32_t *)(buf + off);
		ev[0] = ents[i].event_nr;
		ev[1] = 0;
		off = DM_ALIGN8(off + 2 * sizeof(uint32_t));
		if (with_uuid) {
			if (ents[i].uuid[0]) {
				size_t ulen = kstrlen(ents[i].uuid);

				ev[1] |= DM_NAME_LIST_FLAG_HAS_UUID;
				mm_memcpy(buf + off, ents[i].uuid, ulen + 1);
				off = DM_ALIGN8(off + ulen + 1);
			} else {
				ev[1] |= DM_NAME_LIST_FLAG_DOES_NOT_HAVE_UUID;
			}
		}
	}
	BUG_ON(off != needed);
	kfree(ents);
	return 0;
}

static int dm_cmd_dev_create(struct dm_ctl_file *f, struct dm_ioctl *p,
			     size_t psize)
{
	struct mapped_device *md;
	int minor = -1, rc;

	(void)f;
	(void)psize;
	if (!dm_name_valid(p->name, 0)) {
		kprintf(DM_LOG "invalid device name \"%s\"\n", p->name);
		return -EINVAL;
	}
	if (!dm_name_valid(p->uuid, 1)) {
		kprintf(DM_LOG "invalid device uuid\n");
		return -EINVAL;
	}
	if (p->flags & DM_PERSISTENT_DEV_FLAG) {
		uint32_t m = kdev_minor(p->dev);

		if (m > DM_MAX_MINOR)
			return -EINVAL;
		minor = (int)m;
	}
	rc = dm_create(p->name, p->uuid, minor, &md);
	if (rc) {
		if (rc == -EBUSY)
			kprintf(DM_LOG "device %s already exists\n", p->name);
		return rc;
	}
	p->flags &= ~(uint32_t)DM_INACTIVE_PRESENT_FLAG;
	dm_status(md, p);
	dm_put(md);
	return 0;
}

static int dm_cmd_dev_remove(struct dm_ctl_file *f, struct dm_ioctl *p,
			     size_t psize)
{
	struct mapped_device *md;
	int rc, deferred;

	(void)f;
	(void)psize;
	md = dm_find_param(p);
	if (!md)
		return -ENXIO;
	rc = dm_remove(md, (p->flags & DM_DEFERRED_REMOVE) ? 1 : 0, &deferred);
	dm_put(md);
	if (rc)
		return rc;
	if (!deferred) {
		p->flags &= ~(uint32_t)DM_DEFERRED_REMOVE;
		/* the disk's removal sent REMOVE */
		p->flags |= DM_UEVENT_GENERATED_FLAG;
	}
	return 0;
}

static int dm_cmd_dev_rename(struct dm_ctl_file *f, struct dm_ioctl *p,
			     size_t psize)
{
	struct mapped_device *md;
	int change_uuid = (p->flags & DM_UUID_FLAG) ? 1 : 0;
	const char *nd;
	size_t nlen;
	int rc;

	(void)f;
	if (p->data_start < DM_HDR_SIZE || p->data_start >= psize)
		goto bad;
	nd = (const char *)p + p->data_start;
	if (dm_str_bounded(nd, (const char *)p + psize) || !nd[0])
		goto bad;
	nlen = kstrlen(nd);
	if (nlen > (change_uuid ? DM_UUID_LEN - 1 : DM_NAME_LEN - 1))
		goto bad;
	if (!dm_name_valid(nd, change_uuid))
		goto bad;
	md = dm_find_param(p);
	if (!md)
		return -ENXIO;
	rc = dm_rename(md, change_uuid ? NULL : nd, change_uuid ? nd : NULL);
	if (rc) {
		if (rc == -EBUSY)
			kprintf(DM_LOG "unable to change %s on %s to one that already exists: %s\n",
				change_uuid ? "uuid" : "name", p->name, nd);
		dm_put(md);
		return rc;
	}
	/* the answer carries the new identity */
	dm_copy_ids(md, p);
	dm_status(md, p);
	p->flags |= DM_UEVENT_GENERATED_FLAG;
	dm_put(md);
	return 0;
bad:
	kprintf(DM_LOG "invalid new device name or uuid string supplied\n");
	return -EINVAL;
}

/* ==========================================================================
 * Suspend / resume / status / wait
 * ========================================================================== */

static int dm_cmd_dev_suspend(struct dm_ctl_file *f, struct dm_ioctl *p,
			      size_t psize)
{
	struct mapped_device *md;
	int rc, changed = 0;

	(void)f;
	(void)psize;
	md = dm_find_param(p);
	if (!md)
		return -ENXIO;
	mutex_lock(&md->ctl);
	if (md->removed) {
		mutex_unlock(&md->ctl);
		dm_put(md);
		return -ENXIO;
	}
	if (p->flags & DM_SUSPEND_FLAG) {
		rc = dm_suspend_locked(md, p->flags);
	} else {
		p->flags &= ~(uint32_t)DM_INACTIVE_PRESENT_FLAG;
		rc = dm_resume_locked(md, p->flags, &changed);
	}
	mutex_unlock(&md->ctl);
	if (changed) {
		dm_after_resume(md);
		p->flags |= DM_UEVENT_GENERATED_FLAG;
	}
	if (!rc)
		dm_status(md, p);
	dm_put(md);
	return rc;
}

static int dm_cmd_dev_status(struct dm_ctl_file *f, struct dm_ioctl *p,
			     size_t psize)
{
	struct mapped_device *md;

	(void)f;
	(void)psize;
	md = dm_find_param(p);
	if (!md)
		return -ENXIO;
	dm_status(md, p);
	dm_put(md);
	return 0;
}

/* Target lines of table `t' into the result area: for each target a
 * dm_target_spec followed by its status (or table) string; spec->next is
 * the offset of the following spec from the start of the result area.
 * tbl held. */
static void dm_retrieve_status(struct dm_table *t, struct dm_ioctl *p,
			       size_t psize)
{
	enum dm_status_type type = (p->flags & DM_STATUS_TABLE_FLAG) ?
					   DM_STATUS_TABLE :
					   DM_STATUS_INFO;
	size_t len, pos = 0, used = 0;
	char *out = dm_result_buffer(p, psize, &len);

	for (uint32_t i = 0; i < t->num_targets; i++) {
		struct dm_target *ti = &t->targets[i];
		struct dm_target_spec *spec;
		struct dm_emit e;
		size_t remaining = len - pos, l;

		if (remaining <= sizeof(struct dm_target_spec)) {
			p->flags |= DM_BUFFER_FULL_FLAG;
			break;
		}
		spec = (struct dm_target_spec *)(out + pos);
		mm_memset(spec, 0, sizeof(*spec));
		spec->sector_start = ti->begin;
		spec->length = ti->len;
		ksnprintf(spec->target_type, sizeof(spec->target_type), "%s",
			  ti->type->name);
		pos += sizeof(struct dm_target_spec);
		remaining = len - pos;
		e.buf = out + pos;
		e.cap = remaining;
		e.len = 0;
		e.overflow = 0;
		e.buf[0] = 0;
		if (ti->type->status)
			ti->type->status(ti, type, &e);
		l = kstrlen(e.buf) + 1;
		if (e.overflow || l >= remaining) {
			p->flags |= DM_BUFFER_FULL_FLAG;
			break;
		}
		pos += l;
		used = p->data_start + pos;
		pos = DM_ALIGN8(pos);
		spec->next = (uint32_t)pos;
		if (pos > len)
			pos = len; /* the next round reports it full */
	}
	if (used)
		p->data_size = (uint32_t)used;
	p->target_count = t->num_targets;
}

static int dm_cmd_dev_wait(struct dm_ctl_file *f, struct dm_ioctl *p,
			   size_t psize)
{
	struct mapped_device *md;
	uint32_t seen = p->event_nr;
	long r;

	(void)f;
	md = dm_find_param(p);
	if (!md)
		return -ENXIO;
	r = __wait_event_core(md->event_wq,
			      __atomic_load_n(&md->event_nr,
					      __ATOMIC_ACQUIRE) != seen,
			      0, WQ_WAIT_INTERRUPTIBLE);
	if (r < 0) {
		dm_put(md);
		return -ERESTARTSYS;
	}
	mutex_lock(&md->tbl);
	dm_status_tbl(md, p);
	{
		struct dm_table *t = dm_query_table(md, p);

		if (t)
			dm_retrieve_status(t, p, psize);
	}
	mutex_unlock(&md->tbl);
	dm_put(md);
	return 0;
}

static int dm_cmd_dev_arm_poll(struct dm_ctl_file *f, struct dm_ioctl *p,
			       size_t psize)
{
	(void)p;
	(void)psize;
	f->armed_event = dm_global_event();
	return 0;
}

int dm_ctl_event_pending(const struct dm_ctl_file *f)
{
	return dm_global_event() != f->armed_event;
}

/* ==========================================================================
 * Tables
 * ========================================================================== */

/* Target specs: the first at data_start (from the header), each following
 * one `next' bytes after its predecessor, past the predecessor's NUL-ended
 * parameter string. */
static int dm_populate_table(struct dm_table *t, struct dm_ioctl *p,
			     size_t psize)
{
	char *base = (char *)p;
	const char *end = base + psize;
	char *spec_at = base;
	size_t next = p->data_start;
	size_t min_next = sizeof(struct dm_ioctl);

	if (!p->target_count) {
		kprintf(DM_LOG "table load: no targets specified\n");
		return -EINVAL;
	}
	for (uint32_t i = 0; i < p->target_count; i++) {
		struct dm_target_spec *spec;
		char type[DM_MAX_TYPE_NAME + 1];
		char *params;
		const char *nul;
		size_t remaining = (size_t)(end - spec_at);
		int rc;

		if (next < min_next) {
			kprintf(DM_LOG "table load: target spec %u (offset %u) overlaps %s\n",
				i, (unsigned)next,
				i ? "the previous target" :
				    "the ioctl header");
			return -EINVAL;
		}
		if (remaining < sizeof(struct dm_target_spec) ||
		    next > remaining - sizeof(struct dm_target_spec) ||
		    (next & 7u)) {
			kprintf(DM_LOG "table load: target spec %u out of the buffer\n",
				i);
			return -EINVAL;
		}
		spec_at += next;
		spec = (struct dm_target_spec *)spec_at;
		params = spec_at + sizeof(*spec);
		nul = NULL;
		for (const char *c = params; c < end; c++)
			if (!*c) {
				nul = c;
				break;
			}
		if (!nul) {
			kprintf(DM_LOG "table load: target parameters not NUL-terminated\n");
			return -EINVAL;
		}
		min_next = (size_t)(nul - spec_at) + 1;
		mm_memcpy(type, spec->target_type, DM_MAX_TYPE_NAME);
		type[DM_MAX_TYPE_NAME] = 0;
		rc = dm_table_add_target(t, type, spec->sector_start,
					 spec->length, params);
		if (rc) {
			kprintf(DM_LOG "error adding target to table\n");
			return rc;
		}
		next = spec->next;
	}
	return dm_table_complete(t);
}

static int dm_cmd_table_load(struct dm_ctl_file *f, struct dm_ioctl *p,
			     size_t psize)
{
	struct mapped_device *md;
	struct dm_table *t;
	int rc;

	(void)f;
	md = dm_find_param(p);
	if (!md)
		return -ENXIO;
	/* every spec takes at least its header: a count beyond what the
	 * buffer can hold is refused before anything is allocated */
	if (!p->target_count ||
	    (uint64_t)p->target_count * sizeof(struct dm_target_spec) >
		    psize) {
		kprintf(DM_LOG "table load: bad target count %u\n",
			p->target_count);
		dm_put(md);
		return -EINVAL;
	}
	t = dm_table_create(md, (p->flags & DM_READONLY_FLAG) ? 1 : 0,
			    p->target_count);
	if (!t) {
		dm_put(md);
		return -ENOMEM;
	}
	rc = dm_populate_table(t, p, psize);
	if (rc) {
		dm_table_destroy(t);
		dm_put(md);
		return rc;
	}
	rc = dm_set_inactive(md, t); /* consumes t */
	if (rc) {
		if (rc == -ENXIO)
			kprintf(DM_LOG "table load: the device has been removed\n");
		dm_put(md);
		return rc;
	}
	p->flags |= DM_INACTIVE_PRESENT_FLAG;
	dm_status(md, p);
	dm_put(md);
	return 0;
}

static int dm_cmd_table_clear(struct dm_ctl_file *f, struct dm_ioctl *p,
			      size_t psize)
{
	struct mapped_device *md;
	int rc;

	(void)f;
	(void)psize;
	md = dm_find_param(p);
	if (!md)
		return -ENXIO;
	rc = dm_clear_inactive(md);
	if (!rc) {
		p->flags &= ~(uint32_t)DM_INACTIVE_PRESENT_FLAG;
		dm_status(md, p);
	}
	dm_put(md);
	return rc;
}

static int dm_cmd_table_deps(struct dm_ctl_file *f, struct dm_ioctl *p,
			     size_t psize)
{
	struct mapped_device *md;
	struct dm_table *t;

	(void)f;
	md = dm_find_param(p);
	if (!md)
		return -ENXIO;
	mutex_lock(&md->tbl);
	dm_status_tbl(md, p);
	t = dm_query_table(md, p);
	if (t) {
		struct dm_target_deps *deps;
		size_t len, needed;
		uint32_t count = 0;

		deps = (struct dm_target_deps *)dm_result_buffer(p, psize,
								  &len);
		for (struct dm_dev *d = t->devices; d; d = d->next)
			count++;
		needed = __builtin_offsetof(struct dm_target_deps, dev) +
			 (size_t)count * sizeof(uint64_t);
		if (len < needed) {
			p->flags |= DM_BUFFER_FULL_FLAG;
		} else {
			deps->count = count;
			deps->padding = 0;
			count = 0;
			for (struct dm_dev *d = t->devices; d; d = d->next)
				deps->dev[count++] =
					kdev_encode(d->major, d->minor);
			p->data_size = (uint32_t)(p->data_start + needed);
		}
	}
	mutex_unlock(&md->tbl);
	dm_put(md);
	return 0;
}

static int dm_cmd_table_status(struct dm_ctl_file *f, struct dm_ioctl *p,
			       size_t psize)
{
	struct mapped_device *md;
	struct dm_table *t;

	(void)f;
	md = dm_find_param(p);
	if (!md)
		return -ENXIO;
	mutex_lock(&md->tbl);
	dm_status_tbl(md, p);
	t = dm_query_table(md, p);
	if (t)
		dm_retrieve_status(t, p, psize);
	mutex_unlock(&md->tbl);
	dm_put(md);
	return 0;
}

/* ==========================================================================
 * Target types
 * ========================================================================== */

static size_t dm_version_need(const struct dm_target_type *tt)
{
	return sizeof(struct dm_target_versions) + kstrlen(tt->name) + 1 + 7;
}

static int dm_list_versions(struct dm_ioctl *p, size_t psize,
			    const char *only)
{
	const struct dm_target_type *one = NULL;
	struct dm_target_versions *prev = NULL;
	size_t needed = 0, len, off = 0;
	int n = dm_target_type_count();
	char *buf;

	if (only) {
		one = dm_target_type_find(only);
		if (!one)
			return -EINVAL;
		needed = dm_version_need(one);
	} else {
		for (int i = 0; i < n; i++)
			needed += dm_version_need(dm_target_type_at(i));
	}
	buf = dm_result_buffer(p, psize, &len);
	if (len < needed) {
		p->flags |= DM_BUFFER_FULL_FLAG;
		return 0;
	}
	p->data_size = (uint32_t)(p->data_start + needed);
	mm_memset(buf, 0, needed);
	for (int i = 0; i < (one ? 1 : n); i++) {
		const struct dm_target_type *tt = one ? one :
							dm_target_type_at(i);
		struct dm_target_versions *v =
			(struct dm_target_versions *)(buf + off);
		size_t nlen = kstrlen(tt->name);

		if (off + sizeof(*v) + nlen + 1 > needed) {
			p->flags |= DM_BUFFER_FULL_FLAG;
			break;
		}
		if (prev)
			prev->next = (uint32_t)((char *)v - (char *)prev);
		v->next = 0;
		v->version[0] = tt->version[0];
		v->version[1] = tt->version[1];
		v->version[2] = tt->version[2];
		mm_memcpy(v->name, tt->name, nlen + 1);
		prev = v;
		off = DM_ALIGN8(off + sizeof(*v) + nlen + 1);
	}
	return 0;
}

static int dm_cmd_list_versions(struct dm_ctl_file *f, struct dm_ioctl *p,
				size_t psize)
{
	(void)f;
	return dm_list_versions(p, psize, NULL);
}

static int dm_cmd_get_target_version(struct dm_ctl_file *f,
				     struct dm_ioctl *p, size_t psize)
{
	(void)f;
	return dm_list_versions(p, psize, p->name);
}

/* ==========================================================================
 * Messages and geometry
 * ========================================================================== */

static int dm_cmd_target_msg(struct dm_ctl_file *f, struct dm_ioctl *p,
			     size_t psize)
{
	struct mapped_device *md;
	struct dm_target_msg *msg;
	char **argv = NULL;
	int argc = 0, rc;

	(void)f;
	md = dm_find_param(p);
	if (!md)
		return -ENXIO;
	if (p->data_start < DM_HDR_SIZE ||
	    (size_t)p->data_start + sizeof(*msg) > psize ||
	    dm_str_bounded((const char *)p + p->data_start + sizeof(*msg),
			   (const char *)p + psize)) {
		kprintf(DM_LOG "invalid target message parameters\n");
		rc = -EINVAL;
		goto out;
	}
	msg = (struct dm_target_msg *)((char *)p + p->data_start);
	argv = (char **)kcalloc(DM_MAX_ARGS, sizeof(char *));
	if (!argv) {
		rc = -ENOMEM;
		goto out;
	}
	rc = dm_split_args(msg->message, &argc, argv, DM_MAX_ARGS);
	if (rc) {
		kprintf(DM_LOG "failed to split target message parameters\n");
		goto out;
	}
	if (!argc) {
		kprintf(DM_LOG "empty message received\n");
		rc = -EINVAL;
		goto out;
	}
	if (argv[0][0] == '@') {
		/* messages to the device-mapper core itself */
		if (kstrcmp(argv[0], "@cancel_deferred_remove") == 0) {
			if (argc != 1) {
				kprintf(DM_LOG "invalid arguments for @cancel_deferred_remove\n");
				rc = -EINVAL;
			} else {
				rc = dm_cancel_deferred_remove(md);
			}
		} else {
			kprintf(DM_LOG "unsupported message sent to the core: %s\n",
				argv[0]);
			rc = -EINVAL;
		}
		goto out;
	}
	/* For a target: none of the target types here takes messages. */
	mutex_lock(&md->tbl);
	if (!md->map) {
		rc = -EINVAL;
		kprintf(DM_LOG "target message to %s without a live table\n",
			p->name);
	} else if (msg->sector >= md->map->size) {
		kprintf(DM_LOG "target message sector outside device\n");
		rc = -EINVAL;
	} else {
		kprintf(DM_LOG "target type does not support messages\n");
		rc = -EINVAL;
	}
	mutex_unlock(&md->tbl);
out:
	kfree(argv);
	if (rc >= 0)
		dm_status(md, p);
	dm_put(md);
	return rc;
}

/* "cylinders heads sectors start": four decimal numbers separated by
 * whitespace, leading whitespace allowed, nothing after the last. */
static int dm_parse_geometry(const char *s, uint64_t v[4])
{
	for (int i = 0; i < 4; i++) {
		uint64_t x = 0;
		int digits = 0;

		while (*s == ' ' || *s == '\t' || *s == '\n')
			s++;
		while (*s >= '0' && *s <= '9') {
			uint64_t d = (uint64_t)(*s - '0');

			if (x > (DM_U64_MAX - d) / 10)
				return -EINVAL;
			x = x * 10 + d;
			s++;
			digits++;
		}
		if (!digits)
			return -EINVAL;
		if (i < 3 && *s != ' ' && *s != '\t' && *s != '\n')
			return -EINVAL;
		v[i] = x;
	}
	return *s ? -EINVAL : 0;
}

static int dm_cmd_set_geometry(struct dm_ctl_file *f, struct dm_ioctl *p,
			       size_t psize)
{
	struct mapped_device *md;
	const char *g;
	uint64_t v[4], fl;
	int rc = -EINVAL;

	(void)f;
	md = dm_find_param(p);
	if (!md)
		return -ENXIO;
	if (p->data_start < DM_HDR_SIZE || p->data_start >= psize ||
	    dm_str_bounded((const char *)p + p->data_start,
			   (const char *)p + psize)) {
		kprintf(DM_LOG "invalid geometry supplied\n");
		goto out;
	}
	g = (const char *)p + p->data_start;
	if (dm_parse_geometry(g, v)) {
		kprintf(DM_LOG "unable to interpret geometry settings\n");
		goto out;
	}
	if (v[0] > 65535 || v[1] > 255 || v[2] > 255) {
		kprintf(DM_LOG "geometry exceeds range limits\n");
		goto out;
	}
	if (v[3] > v[0] * v[1] * v[2]) {
		kprintf(DM_LOG "start sector is beyond the geometry limits\n");
		goto out;
	}
	spin_lock_irqsave(&md->lock, &fl);
	md->geo_cyl = (uint32_t)v[0];
	md->geo_heads = (uint32_t)v[1];
	md->geo_sectors = (uint32_t)v[2];
	md->geo_start = v[3];
	md->geo_set = 1;
	spin_unlock_irqrestore(&md->lock, fl);
	rc = 0;
	p->data_size = 0; /* nothing goes back */
out:
	dm_put(md);
	return rc;
}

/* ==========================================================================
 * Dispatch
 * ========================================================================== */

struct dm_cmd {
	dm_cmd_fn fn;
	uint32_t flags;
};

static const struct dm_cmd g_dm_cmds[] = {
	[DM_VERSION_CMD] = { NULL, DMC_NO_PARAMS },
	[DM_REMOVE_ALL_CMD] = { dm_cmd_remove_all,
				DMC_NO_PARAMS },
	[DM_LIST_DEVICES_CMD] = { dm_cmd_list_devices, 0 },
	[DM_DEV_CREATE_CMD] = { dm_cmd_dev_create,
				DMC_NO_PARAMS },
	[DM_DEV_REMOVE_CMD] = { dm_cmd_dev_remove,
				DMC_NO_PARAMS },
	[DM_DEV_RENAME_CMD] = { dm_cmd_dev_rename, 0 },
	[DM_DEV_SUSPEND_CMD] = { dm_cmd_dev_suspend, DMC_NO_PARAMS },
	[DM_DEV_STATUS_CMD] = { dm_cmd_dev_status, DMC_NO_PARAMS },
	[DM_DEV_WAIT_CMD] = { dm_cmd_dev_wait, 0 },
	[DM_TABLE_LOAD_CMD] = { dm_cmd_table_load, 0 },
	[DM_TABLE_CLEAR_CMD] = { dm_cmd_table_clear, DMC_NO_PARAMS },
	[DM_TABLE_DEPS_CMD] = { dm_cmd_table_deps, 0 },
	[DM_TABLE_STATUS_CMD] = { dm_cmd_table_status, 0 },
	[DM_LIST_VERSIONS_CMD] = { dm_cmd_list_versions, 0 },
	[DM_TARGET_MSG_CMD] = { dm_cmd_target_msg, 0 },
	[DM_DEV_SET_GEOMETRY_CMD] = { dm_cmd_set_geometry, 0 },
	[DM_DEV_ARM_POLL_CMD] = { dm_cmd_dev_arm_poll, DMC_NO_PARAMS },
	[DM_GET_TARGET_VERSION_CMD] = { dm_cmd_get_target_version, 0 },
};

#define DM_NCMDS (sizeof(g_dm_cmds) / sizeof(g_dm_cmds[0]))

/* The version check: 0 or -EINVAL; `out' gets ours. */
int dm_ctl_check_version(const uint32_t in[3], uint32_t out[3])
{
	out[0] = DM_VERSION_MAJOR;
	out[1] = DM_VERSION_MINOR;
	out[2] = DM_VERSION_PATCHLEVEL;
	if (in[0] != DM_VERSION_MAJOR || in[1] > DM_VERSION_MINOR) {
		kprintf(DM_LOG "ioctl interface mismatch: kernel(%u.%u.%u), user(%u.%u.%u)\n",
			out[0], out[1], out[2], in[0], in[1], in[2]);
		return -EINVAL;
	}
	return 0;
}

/* Whether a command takes the whole buffer (1) or the header only (0);
 * -ENOTTY unknown. */
int dm_ctl_cmd_params(unsigned nr)
{
	if (nr >= DM_NCMDS || (nr != DM_VERSION_CMD && !g_dm_cmds[nr].fn))
		return -ENOTTY;
	return (g_dm_cmds[nr].flags & DMC_NO_PARAMS) ? 0 : 1;
}

/* Run command `nr' on the kernel copy `p' of `psize' bytes (the caller's
 * data_size; for header-only commands the header size).  On return
 * p->data_size is the number of bytes to copy back on success. */
int dm_ctl_dispatch(struct dm_ctl_file *f, unsigned nr, struct dm_ioctl *p,
		    size_t psize)
{
	int rc;

	if (nr >= DM_NCMDS || !g_dm_cmds[nr].fn)
		return -ENOTTY;
	p->flags &= ~(uint32_t)(DM_BUFFER_FULL_FLAG | DM_UEVENT_GENERATED_FLAG |
				DM_SECURE_DATA_FLAG | DM_DATA_OUT_FLAG);
	/* Name and uuid. */
	if (nr != DM_REMOVE_ALL_CMD && nr != DM_LIST_DEVICES_CMD &&
	    nr != DM_LIST_VERSIONS_CMD) {
		if (nr == DM_DEV_CREATE_CMD) {
			if (!p->name[0]) {
				kprintf(DM_LOG "no name specified for create\n");
				return -EINVAL;
			}
		} else if (p->uuid[0] && p->name[0]) {
			kprintf(DM_LOG "only supply one of name or uuid, cmd(%u)\n",
				nr);
			return -EINVAL;
		}
		p->name[DM_NAME_LEN - 1] = 0;
		p->uuid[DM_UUID_LEN - 1] = 0;
	}
	p->data_size = (uint32_t)DM_HDR_SIZE;
	rc = g_dm_cmds[nr].fn(f, p, psize);
	return rc;
}

/* Wipe `len' bytes of a user buffer. */
static int dm_clear_user(char *u, size_t len)
{
	static const char zero[256];

	while (len) {
		size_t n = len < sizeof(zero) ? len : sizeof(zero);

		if (copy_to_user(u, zero, n))
			return -EFAULT;
		u += n;
		len -= n;
	}
	return 0;
}

long dm_ctl_ioctl(struct dm_ctl_file *f, unsigned long cmd, void *argp)
{
	struct dm_ioctl hdr;
	struct dm_ioctl *p;
	struct dm_ioctl *user = (struct dm_ioctl *)argp;
	uint32_t ver[3];
	unsigned nr;
	size_t psize, alloc;
	int rc, whole, secure;

	if (!capable())
		return -EACCES;
	if (_IOC_TYPE(cmd) != DM_IOCTL)
		return -ENOTTY;
	nr = (unsigned)_IOC_NR(cmd);
	if (!user)
		return -EFAULT;
	mm_memset(&hdr, 0, sizeof(hdr));
	if (copy_from_user(&hdr, user, DM_HDR_SIZE))
		return -EFAULT;
	rc = dm_ctl_check_version(hdr.version, ver);
	if (copy_to_user(user->version, ver, sizeof(ver)))
		return -EFAULT;
	if (rc)
		return rc;
	if (nr == DM_VERSION_CMD)
		return 0;
	whole = dm_ctl_cmd_params(nr);
	if (whole < 0) {
		kprintf(DM_LOG "control ioctl: unknown command 0x%lx\n", cmd);
		return -ENOTTY;
	}
	if (hdr.data_size < DM_HDR_SIZE) {
		kprintf(DM_LOG "invalid data size in the ioctl structure: %u\n",
			hdr.data_size);
		return -EINVAL;
	}
	if (hdr.data_size > DM_MAX_DATA_SIZE)
		return -ENOMEM;
	secure = (hdr.flags & DM_SECURE_DATA_FLAG) ? 1 : 0;
	psize = whole ? hdr.data_size : DM_HDR_SIZE;
	alloc = psize < sizeof(struct dm_ioctl) ? sizeof(struct dm_ioctl) :
						  psize;
	p = (struct dm_ioctl *)kcalloc(1, alloc);
	if (!p)
		return -ENOMEM;
	mm_memcpy(p, &hdr, DM_HDR_SIZE);
	if (whole && psize > DM_HDR_SIZE &&
	    copy_from_user((char *)p + DM_HDR_SIZE, (const char *)user +
							   DM_HDR_SIZE,
			   psize - DM_HDR_SIZE)) {
		rc = -EFAULT;
		goto out;
	}
	if (whole)
		p->data_size = (uint32_t)psize;
	/* the caller's copy of secrets goes at once */
	if (secure && dm_clear_user((char *)user, hdr.data_size)) {
		rc = -EFAULT;
		goto out;
	}
	rc = dm_ctl_dispatch(f, nr, p, psize);
	if (!rc && WARN_ON(p->data_size > psize))
		p->data_size = (uint32_t)psize;
	if (!rc && p->data_size && copy_to_user(user, p, p->data_size))
		rc = -EFAULT;
out:
	if (secure)
		mm_memset(p, 0, alloc);
	kfree(p);
	return rc;
}

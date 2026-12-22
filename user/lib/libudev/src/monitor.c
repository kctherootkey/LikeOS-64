// libudev - the hotplug monitor, on /dev/devevents.
//
// The kernel publishes a 128-byte record (struct device_event,
// <sys/devevent.h>) whenever a device appears, changes or goes away.  The
// monitor's descriptor is that device file, so it can be polled like any
// udev monitor socket, and udev_monitor_receive_device() turns each record
// into a device with an action ("add", "remove", "change"):
//
//   input event node "event6"  subsystem "input"   /sys<Sysfs>/event6
//   disk "sdb"                 subsystem "block"   devtype "disk"
//   partition "sdb1"           subsystem "block"   devtype "partition"
//   USB device "1-3"           subsystem "usb"     devtype "usb_device"
//   PCI function "0000:00:14.0" subsystem "pci"
//
// (A USB keyboard or mouse is announced as its input event node; the
// record about the USB interface itself has no device of its own.)  A
// device that is added is described as udev_device_new_from_syspath()
// would describe it.
//
// Two details make the result consistent with what an enumeration returned:
//
//   - A "remove" carries the syspath the device had when it was added, kept
//     in a table from the monitor's creation onward (the kernel's
//     description is gone by the time the record is read).
//   - When the kernel reports that records were lost (an overflow record),
//     the monitor compares its table with the devices that exist now and
//     delivers the difference as remove and add events.
//
// /dev/devevents is root's.  For anyone else the monitor is created on an
// idle descriptor that never becomes readable: enumeration still works, only
// hotplug notifications are not delivered.
//
// Copyright (C) 2026 The LikeOS Project

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/devevent.h>
#include <sys/eventfd.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#include "ludev.h"

// The kinds of device a record can be about.
enum mon_kind { MK_INPUT, MK_BLOCK, MK_USB, MK_PCI, MK_COUNT };

static const char *const kind_subsystem[MK_COUNT] = { "input", "block", "usb", "pci" };

// Where the devices of a kind are listed (their names), and how a name
// becomes a syspath to look up.
static const char *const kind_list[MK_COUNT] = { NULL, "/sys/class/block",
						 "/sys/bus/usb/devices",
						 "/sys/bus/pci/devices" };

#define MON_NAME_MAX 32

struct mon_node {
	struct mon_node *next;
	int kind;
	char name[MON_NAME_MAX]; // "event6", "sdb1", "1-3", "0000:00:14.0"
	char *syspath;
	char *devtype; // NULL when none
	dev_t devnum;
};

// A synthesized event, queued after an overflow.
struct mon_pending {
	struct mon_pending *next;
	bool add;
	int kind;
	char name[MON_NAME_MAX];
};

struct udev_monitor {
	int refcount;
	struct udev *udev;
	int fd;
	bool devevents; // fd is /dev/devevents (else an idle eventfd)
	bool receiving;
	struct ludev_list subsystems; // name = subsystem, value = devtype
	struct ludev_list tags;
	struct mon_node *known;
	struct mon_pending *pending, *pending_tail;
};

// A device name from a record or a /sys listing: one path component.
static bool valid_name(const char *name)
{
	return name[0] && strlen(name) < MON_NAME_MAX && !strchr(name, '/') &&
	       strcmp(name, ".") != 0 && strcmp(name, "..") != 0;
}

// ---------------------------------------------------------------------------
// The table of known devices
// ---------------------------------------------------------------------------

static struct mon_node *known_find(struct udev_monitor *m, int kind, const char *name)
{
	for (struct mon_node *n = m->known; n; n = n->next)
		if (n->kind == kind && strcmp(n->name, name) == 0)
			return n;
	return NULL;
}

static void node_free(struct mon_node *n)
{
	free(n->syspath);
	free(n->devtype);
	free(n);
}

static void known_remove(struct udev_monitor *m, int kind, const char *name)
{
	struct mon_node **pp = &m->known;

	while (*pp) {
		struct mon_node *n = *pp;

		if (n->kind == kind && strcmp(n->name, name) == 0) {
			*pp = n->next;
			node_free(n);
			return;
		}
		pp = &n->next;
	}
}

static int known_set(struct udev_monitor *m, int kind, const char *name,
		     const char *syspath, const char *devtype, dev_t devnum)
{
	struct mon_node *n = known_find(m, kind, name);
	char *s = ludev_strdup_bounded(syspath);
	char *t = devtype ? ludev_strdup_bounded(devtype) : NULL;

	if (!s || (devtype && !t)) {
		free(s);
		free(t);
		return -ENOMEM;
	}
	if (n) {
		free(n->syspath);
		free(n->devtype);
	} else {
		n = calloc(1, sizeof(*n));
		if (!n) {
			free(s);
			free(t);
			return -ENOMEM;
		}
		n->kind = kind;
		snprintf(n->name, sizeof(n->name), "%s", name);
		n->next = m->known;
		m->known = n;
	}
	n->syspath = s;
	n->devtype = t;
	n->devnum = devnum;
	return 0;
}

static void known_clear(struct udev_monitor *m)
{
	while (m->known) {
		struct mon_node *n = m->known;

		m->known = n->next;
		node_free(n);
	}
}

static void pending_clear(struct udev_monitor *m)
{
	while (m->pending) {
		struct mon_pending *p = m->pending;

		m->pending = p->next;
		free(p);
	}
	m->pending_tail = NULL;
}

static int pending_push(struct udev_monitor *m, bool add, int kind, const char *name)
{
	struct mon_pending *p = calloc(1, sizeof(*p));

	if (!p)
		return -ENOMEM;
	p->add = add;
	p->kind = kind;
	snprintf(p->name, sizeof(p->name), "%s", name);
	if (m->pending_tail)
		m->pending_tail->next = p;
	else
		m->pending = p;
	m->pending_tail = p;
	return 0;
}

// The canonical syspath of a /sys-listed device, with its devtype (block:
// by its depth below /sys/block; usb: usb_device) and numbers.  false when
// it is not there.
static bool sys_lookup(int kind, const char *name, char *path, size_t size,
		       const char **devtype, dev_t *devnum)
{
	char link[LUDEV_PATH_MAX];
	int n = snprintf(link, sizeof(link), "%s/%s", kind_list[kind], name);

	*devtype = NULL;
	*devnum = 0;
	if (n < 0 || (size_t)n >= sizeof(link) || ludev_sys_canonical(link, path, size))
		return false;
	if (kind == MK_BLOCK) {
		char *dev = NULL;
		unsigned int maj, min;
		int depth = 0;

		for (const char *p = path + strlen("/sys/block"); *p; p++)
			depth += *p == '/';
		*devtype = depth > 1 ? "partition" : "disk";
		if (ludev_read_sys_value(path, "dev", &dev) == 0 &&
		    sscanf(dev, "%u:%u", &maj, &min) == 2)
			*devnum = makedev(maj, min);
		free(dev);
	} else if (kind == MK_USB) {
		*devtype = "usb_device";
	}
	return true;
}

// The names listed for a /sys-listed kind, one callback each.  0, or what
// the callback returned.
static int list_names(int kind, int (*fn)(void *, const char *), void *arg)
{
	char fs[LUDEV_PATH_MAX];
	DIR *dir;
	struct dirent *de;
	int rc = 0;

	if (!ludev_sys_fs_path(kind_list[kind], NULL, fs, sizeof(fs)))
		return 0;
	dir = opendir(fs);
	if (!dir)
		return 0;
	while (!rc && (de = readdir(dir)) != NULL)
		if (de->d_name[0] != '.' && valid_name(de->d_name))
			rc = fn(arg, de->d_name);
	closedir(dir);
	return rc;
}

struct load_ctx {
	struct udev_monitor *m;
	int kind;
};

static int load_one(void *arg, const char *name)
{
	struct load_ctx *c = arg;
	char path[LUDEV_PATH_MAX];
	const char *devtype;
	dev_t devnum;

	if (!sys_lookup(c->kind, name, path, sizeof(path), &devtype, &devnum))
		return 0;
	return known_set(c->m, c->kind, name, path, devtype, devnum);
}

// Fill the table from the devices that exist now.
static int known_load(struct udev_monitor *m)
{
	struct ludev_input_table t;
	char path[LUDEV_PATH_MAX], name[MON_NAME_MAX];
	int rc = ludev_input_load(&t);

	if (rc == 0) {
		for (size_t i = 0; i < t.n && !rc; i++)
			if (ludev_event_syspath(&t.v[i], path, sizeof(path))) {
				snprintf(name, sizeof(name), "event%d", t.v[i].event);
				rc = known_set(m, MK_INPUT, name, path, NULL, 0);
			}
		ludev_input_table_free(&t);
		if (rc)
			return rc;
	} else if (rc == -ENOMEM) {
		return rc;
	}
	for (int k = MK_BLOCK; k < MK_COUNT; k++) {
		struct load_ctx c = { m, k };

		rc = list_names(k, load_one, &c);
		if (rc)
			return rc;
	}
	return 0;
}

struct resync_ctx {
	struct udev_monitor *m;
	int kind;
	char **names;
	size_t n, cap;
};

static int collect_one(void *arg, const char *name)
{
	struct resync_ctx *c = arg;
	char path[LUDEV_PATH_MAX];
	struct mon_node *k = known_find(c->m, c->kind, name);
	const char *devtype;
	dev_t devnum;

	if (c->n == c->cap) {
		size_t cap = c->cap ? c->cap * 2 : 16;
		char **v = realloc(c->names, cap * sizeof(*v));

		if (!v)
			return -ENOMEM;
		c->names = v;
		c->cap = cap;
	}
	c->names[c->n] = ludev_strdup_bounded(name);
	if (!c->names[c->n])
		return -ENOMEM;
	c->n++;
	// New, or the name now leads somewhere else: remove + add.
	if (!k)
		return pending_push(c->m, true, c->kind, name);
	if (sys_lookup(c->kind, name, path, sizeof(path), &devtype, &devnum) &&
	    strcmp(path, k->syspath) != 0)
		return pending_push(c->m, false, c->kind, name) ||
		       pending_push(c->m, true, c->kind, name);
	return 0;
}

// Records were lost: queue the difference between the table and what
// exists, removes first.
static void resync(struct udev_monitor *m)
{
	struct ludev_input_table t;
	char path[LUDEV_PATH_MAX], name[MON_NAME_MAX];

	if (ludev_input_load(&t) == 0) {
		for (struct mon_node *n = m->known; n; n = n->next) {
			const struct ludev_input *in;

			if (n->kind != MK_INPUT)
				continue;
			in = ludev_input_find_event(&t, ludev_parse_event_name(n->name));
			if (!in || !ludev_event_syspath(in, path, sizeof(path)) ||
			    strcmp(path, n->syspath) != 0)
				pending_push(m, false, MK_INPUT, n->name);
		}
		for (size_t i = 0; i < t.n; i++) {
			struct mon_node *n;

			if (!ludev_event_syspath(&t.v[i], path, sizeof(path)))
				continue;
			snprintf(name, sizeof(name), "event%d", t.v[i].event);
			n = known_find(m, MK_INPUT, name);
			if (!n || strcmp(n->syspath, path) != 0)
				pending_push(m, true, MK_INPUT, name);
		}
		ludev_input_table_free(&t);
	}
	for (int k = MK_BLOCK; k < MK_COUNT; k++) {
		struct resync_ctx c = { m, k, NULL, 0, 0 };

		if (list_names(k, collect_one, &c) == 0) {
			// Known but no longer listed: removed.
			for (struct mon_node *n = m->known; n; n = n->next) {
				bool listed = false;

				if (n->kind != k)
					continue;
				for (size_t i = 0; i < c.n && !listed; i++)
					listed = strcmp(c.names[i], n->name) == 0;
				if (!listed)
					pending_push(m, false, k, n->name);
			}
		}
		for (size_t i = 0; i < c.n; i++)
			free(c.names[i]);
		free(c.names);
	}
}

// ---------------------------------------------------------------------------
// Filters
// ---------------------------------------------------------------------------

// devtype NULL: whether anything of the subsystem can pass.
static bool passes_filters(struct udev_monitor *m, const char *subsystem,
			   const char *devtype, bool any_devtype)
{
	struct udev_list_entry *e;

	// No device here carries a tag.
	if (m->tags.head)
		return false;
	if (!m->subsystems.head)
		return true;
	for (e = m->subsystems.head; e; e = e->next) {
		if (strcmp(e->name, subsystem) != 0)
			continue;
		if (any_devtype || !e->value || (devtype && strcmp(e->value, devtype) == 0))
			return true;
	}
	return false;
}

static bool kind_wanted(struct udev_monitor *m, int kind)
{
	return passes_filters(m, kind_subsystem[kind], NULL, true);
}

// ---------------------------------------------------------------------------
// Turning a record into a device
// ---------------------------------------------------------------------------

static struct udev_device *make_added_input(struct udev_monitor *m, const char *name,
					    const char *action, unsigned long long seq)
{
	struct ludev_input_table t;
	const struct ludev_input *in;
	struct udev_device *d = NULL;
	char path[LUDEV_PATH_MAX];
	int event = ludev_parse_event_name(name);

	if (event < 0 || !passes_filters(m, "input", NULL, false) || ludev_input_load(&t))
		return NULL;
	in = ludev_input_find_event(&t, event);
	// Gone again before the record was read: a remove follows.
	if (in && ludev_event_syspath(in, path, sizeof(path))) {
		d = ludev_device_new_event(m->udev, in);
		if (d) {
			d->action = ludev_strdup_bounded(action);
			d->seqnum = seq;
			if (!d->action || known_set(m, MK_INPUT, name, path, NULL, 0)) {
				udev_device_unref(d);
				d = NULL;
			}
		}
	}
	ludev_input_table_free(&t);
	return d;
}

static struct udev_device *make_added(struct udev_monitor *m, int kind,
				      const char *name, const char *action,
				      unsigned long long seq)
{
	char link[LUDEV_PATH_MAX];
	struct udev_device *d;
	int n;

	if (kind == MK_INPUT)
		return make_added_input(m, name, action, seq);
	n = snprintf(link, sizeof(link), "%s/%s", kind_list[kind], name);
	if (n < 0 || (size_t)n >= sizeof(link))
		return NULL;
	d = ludev_device_new_sysfs(m->udev, link);
	if (!d)
		return NULL; // gone again: a remove follows
	if (!d->subsystem || strcmp(d->subsystem, kind_subsystem[kind]) != 0 ||
	    !passes_filters(m, d->subsystem, d->devtype, false)) {
		// Still remembered, so that its remove names it.
		known_set(m, kind, name, d->syspath, d->devtype, d->devnum);
		udev_device_unref(d);
		errno = 0;
		return NULL;
	}
	d->action = ludev_strdup_bounded(action);
	d->seqnum = seq;
	if (!d->action || known_set(m, kind, name, d->syspath, d->devtype, d->devnum)) {
		udev_device_unref(d);
		return NULL;
	}
	return d;
}

static struct udev_device *make_removed(struct udev_monitor *m, int kind,
					const char *name, const char *rec_devtype,
					dev_t devnum, unsigned long long seq)
{
	char fallback[LUDEV_PATH_MAX], node[MON_NAME_MAX + 8];
	struct mon_node *n = known_find(m, kind, name);
	const char *syspath, *devtype = rec_devtype;
	struct udev_device *d;

	if (n) {
		syspath = n->syspath;
		if (n->devtype)
			devtype = n->devtype;
		if (!devnum)
			devnum = n->devnum;
	} else {
		// Not seen being added: the name it is listed under.
		snprintf(fallback, sizeof(fallback), "%s/%s",
			 kind == MK_INPUT ? "/sys/class/input" : kind_list[kind], name);
		syspath = fallback;
	}
	if (kind == MK_USB)
		devtype = "usb_device";
	if (!passes_filters(m, kind_subsystem[kind], devtype, false)) {
		known_remove(m, kind, name);
		errno = 0;
		return NULL;
	}
	if (kind == MK_INPUT) {
		d = ludev_device_new_event_removed(m->udev, ludev_parse_event_name(name),
						   syspath, devnum);
	} else {
		snprintf(node, sizeof(node), "/dev/%s", name);
		d = ludev_device_new_removed(m->udev, syspath, kind_subsystem[kind], devtype,
					     kind == MK_BLOCK ? node : NULL, devnum);
	}
	if (d) {
		d->action = ludev_strdup_bounded("remove");
		d->seqnum = seq;
		if (!d->action) {
			udev_device_unref(d);
			d = NULL;
		}
	}
	known_remove(m, kind, name);
	return d;
}

// The kind of a record's device, -1 for one this library has no device for.
static int record_kind(const struct device_event *ev, const char **devtype)
{
	*devtype = NULL;
	switch (ev->device_class) {
	case DEVICE_CLASS_INPUT:
		return ludev_parse_event_name(ev->name) >= 0 ? MK_INPUT : -1;
	case DEVICE_CLASS_BLOCK_DISK:
		*devtype = "disk";
		return MK_BLOCK;
	case DEVICE_CLASS_BLOCK_PARTITION:
		*devtype = "partition";
		return MK_BLOCK;
	case DEVICE_CLASS_USB_DEVICE:
		*devtype = "usb_device";
		return MK_USB;
	case DEVICE_CLASS_PCI:
		return MK_PCI;
	default:
		return -1;
	}
}

LUDEV_EXPORT struct udev_device *udev_monitor_receive_device(struct udev_monitor *udev_monitor)
{
	struct udev_monitor *m = udev_monitor;
	bool any = false;

	if (!m) {
		errno = EINVAL;
		return NULL;
	}
	for (int k = 0; k < MK_COUNT; k++)
		any = any || kind_wanted(m, k);
	if (!any) {
		// Nothing this monitor can deliver is wanted; still drain
		// what is queued so the descriptor stops polling readable.
		pending_clear(m);
		if (m->devevents) {
			struct device_event ev;

			while (read(m->fd, &ev, sizeof(ev)) > 0)
				;
		}
		errno = EAGAIN;
		return NULL;
	}

	for (;;) {
		struct device_event ev;
		struct udev_device *d;
		const char *devtype;
		ssize_t n;
		int kind;

		while (m->pending) {
			struct mon_pending *p = m->pending;

			m->pending = p->next;
			if (!m->pending)
				m->pending_tail = NULL;
			d = NULL;
			if (kind_wanted(m, p->kind))
				d = p->add ? make_added(m, p->kind, p->name, "add", 0) :
					     make_removed(m, p->kind, p->name, NULL, 0, 0);
			else if (!p->add)
				known_remove(m, p->kind, p->name);
			free(p);
			if (d)
				return d;
		}

		if (!m->devevents) {
			errno = EAGAIN;
			return NULL;
		}
		n = read(m->fd, &ev, sizeof(ev));
		if (n < 0) {
			if (errno == EINTR)
				continue;
			return NULL;
		}
		if (n != (ssize_t)sizeof(ev) || ev.size != sizeof(ev) ||
		    ev.version != DEVEVENT_VERSION) {
			if (n == 0) {
				errno = EAGAIN;
				return NULL;
			}
			continue; // not a record this library understands
		}
		if (ev.type == DEVICE_EVENT_OVERFLOW) {
			resync(m);
			continue;
		}
		ev.name[sizeof(ev.name) - 1] = '\0';
		kind = record_kind(&ev, &devtype);
		if (kind < 0 || !valid_name(ev.name))
			continue;
		if (!kind_wanted(m, kind)) {
			// Kept current all the same, for a later filter change.
			if (ev.type == DEVICE_EVENT_REMOVE)
				known_remove(m, kind, ev.name);
			continue;
		}
		switch (ev.type) {
		case DEVICE_EVENT_ADD:
			d = make_added(m, kind, ev.name, "add", ev.seq);
			break;
		case DEVICE_EVENT_CHANGE:
			d = make_added(m, kind, ev.name, "change", ev.seq);
			break;
		case DEVICE_EVENT_REMOVE:
			d = make_removed(m, kind, ev.name, devtype,
					 ev.major ? makedev(ev.major, ev.minor) : 0, ev.seq);
			break;
		default:
			d = NULL;
			break;
		}
		if (d)
			return d;
	}
}

// ---------------------------------------------------------------------------
// The object
// ---------------------------------------------------------------------------

LUDEV_EXPORT struct udev_monitor *udev_monitor_new_from_netlink(struct udev *udev,
								 const char *name)
{
	struct udev_monitor *m;

	if (!udev || (name && strcmp(name, "udev") != 0 && strcmp(name, "kernel") != 0)) {
		errno = EINVAL;
		return NULL;
	}
	m = calloc(1, sizeof(*m));
	if (!m) {
		errno = ENOMEM;
		return NULL;
	}
	m->refcount = 1;
	m->fd = open(ludev_paths.devevents, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	if (m->fd >= 0) {
		m->devevents = true;
	} else {
		m->fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
		if (m->fd < 0) {
			int err = errno;

			free(m);
			errno = err;
			return NULL;
		}
	}
	// What exists already, so a later remove names the right device.  A
	// table that cannot be read starts empty.
	if (known_load(m) == -ENOMEM) {
		known_clear(m);
		close(m->fd);
		free(m);
		errno = ENOMEM;
		return NULL;
	}
	m->udev = udev_ref(udev);
	return m;
}

LUDEV_EXPORT struct udev_monitor *udev_monitor_ref(struct udev_monitor *udev_monitor)
{
	if (udev_monitor)
		udev_monitor->refcount++;
	return udev_monitor;
}

LUDEV_EXPORT struct udev_monitor *udev_monitor_unref(struct udev_monitor *udev_monitor)
{
	struct udev_monitor *m = udev_monitor;

	if (!m)
		return NULL;
	if (--m->refcount > 0)
		return NULL;
	if (m->fd >= 0)
		close(m->fd);
	ludev_list_clear(&m->subsystems);
	ludev_list_clear(&m->tags);
	known_clear(m);
	pending_clear(m);
	udev_unref(m->udev);
	free(m);
	return NULL;
}

LUDEV_EXPORT struct udev *udev_monitor_get_udev(struct udev_monitor *udev_monitor)
{
	return udev_monitor ? udev_monitor->udev : NULL;
}

LUDEV_EXPORT int udev_monitor_enable_receiving(struct udev_monitor *udev_monitor)
{
	if (!udev_monitor)
		return -EINVAL;
	udev_monitor->receiving = true;
	return 0;
}

// The kernel keeps its own queue of records; there is no buffer to size.
LUDEV_EXPORT int udev_monitor_set_receive_buffer_size(struct udev_monitor *udev_monitor,
						      int size)
{
	if (!udev_monitor || size <= 0)
		return -EINVAL;
	return 0;
}

LUDEV_EXPORT int udev_monitor_get_fd(struct udev_monitor *udev_monitor)
{
	if (!udev_monitor)
		return -EINVAL;
	return udev_monitor->fd;
}

LUDEV_EXPORT int udev_monitor_filter_add_match_subsystem_devtype(struct udev_monitor *udev_monitor,
								 const char *subsystem,
								 const char *devtype)
{
	if (!udev_monitor || !subsystem)
		return -EINVAL;
	return ludev_list_set(&udev_monitor->subsystems, subsystem, devtype, false);
}

LUDEV_EXPORT int udev_monitor_filter_add_match_tag(struct udev_monitor *udev_monitor,
						   const char *tag)
{
	if (!udev_monitor || !tag)
		return -EINVAL;
	return ludev_list_set(&udev_monitor->tags, tag, NULL, false);
}

// Filters are applied as records are read; nothing to install.
LUDEV_EXPORT int udev_monitor_filter_update(struct udev_monitor *udev_monitor)
{
	return udev_monitor ? 0 : -EINVAL;
}

LUDEV_EXPORT int udev_monitor_filter_remove(struct udev_monitor *udev_monitor)
{
	if (!udev_monitor)
		return -EINVAL;
	ludev_list_clear(&udev_monitor->subsystems);
	ludev_list_clear(&udev_monitor->tags);
	return 0;
}

// LikeOS - devfs (device filesystem)
//
// Copyright (C) 2026 The LikeOS Project

#include <kernel/fs/devfs.h>
#include <kernel/fs/kdev_t.h>
#include <kernel/mm/shm.h>
#include <kernel/mm/memory.h>
#include <kernel/io/console.h>
#include <kernel/io/tty.h>
#include <kernel/ke/cred.h>
#include <kernel/ke/syscall.h>
#include <kernel/uapi/dirent.h>
#include <kernel/ke/timer.h>
#include <kernel/dev/rand/random.h>
#include <kernel/dev/video/fbdev.h>
#include <kernel/dev/input/evdev.h>
#include <kernel/dev/input/keyboard.h>
#include <kernel/fs/device.h>
#include <kernel/fs/devevent.h>
#include <kernel/uapi/anonfd.h>
#include <kernel/ke/uaccess.h>
#include <kernel/fs/file.h>
#include <kernel/net/net.h>
#include <kernel/uapi/bug.h>
#include <kernel/ke/mutex.h>

#define DEVFS_TYPE_TTY 1
#define DEVFS_TYPE_PTY_MASTER 2
#define DEVFS_TYPE_PTY_SLAVE 3
#define DEVFS_TYPE_DIR 4
#define DEVFS_TYPE_PTS_DIR 5
#define DEVFS_TYPE_RANDOM 6
#define DEVFS_TYPE_URANDOM 7
#define DEVFS_TYPE_NULL 8
#define DEVFS_TYPE_ZERO 9
#define DEVFS_TYPE_FB0 10
#define DEVFS_TYPE_INPUT_DIR 11
#define DEVFS_TYPE_EVDEV 12 /* /dev/input/eventN; unit in evdev_id */
#define DEVFS_TYPE_FD_DIR 13 /* /dev/fd: the caller's own descriptors */
#define DEVFS_TYPE_SHM_DIR 14 /* /dev/shm: POSIX shared memory namespace  */
#define DEVFS_TYPE_SHM 15 /* /dev/shm/<name>; object in `shm`        */
#define DEVFS_TYPE_DEVICE 16 /* registered node; ops in `node->ops`     */
#define DEVFS_TYPE_DEVICE_DIR 17 /* registered directory                 */
#define DEVFS_TYPE_ANON 18 /* anonymous device file; ops in `aops`     */
#define DEVFS_TYPE_MAX DEVFS_TYPE_ANON

/* DEVFS_GID_TTY / _VIDEO / _INPUT / _RENDER come from <kernel/fs/device.h>,
 * shared with the drivers that register their own nodes. */

typedef struct {
	vfs_file_t vfs;
	int type;
	tty_t *tty;
	int pty_id;
	unsigned dir_pos;
	uint64_t fpos; // byte position (framebuffer device, DEVFS_TYPE_SHM)
	int evdev_id; // input device unit (DEVFS_TYPE_EVDEV)
	/* The descriptor's own event queue on that unit: every open of an
	 * event node is a separate client that receives every event. */
	struct evdev_client *evdev_client;
	shm_object_t *shm; // shared memory object (DEVFS_TYPE_SHM)
	/* Registered device nodes and anonymous device files: the node (NULL
	 * for anonymous), the operations, and the driver's per-open state. */
	struct devfs_node *node;
	const struct device_ops *aops;
	void *dev_priv;
	/* What devfs itself needs of a registered node, copied while the
	 * registry lock was held at open: the node's memory belongs to its
	 * driver and may be gone by the time this handle is used, so devfs
	 * never reads it again -- only the driver gets `node' back. */
	const struct device_ops *dops;
	uint32_t n_mode, n_uid, n_gid, n_major, n_minor;
	int n_is_blk;
	uint64_t n_ctime;
	char npath[DEVFS_NODE_PATH_MAX]; /* a registered directory's path */
	/* The name this handle was opened under.  Several device paths share
	 * one type (/dev/tty, /dev/console and /dev/tty0 are all DEVFS_TYPE_TTY),
	 * so the type alone cannot say which node a descriptor refers to — and
	 * that is exactly what a /dev/fd/N symlink has to report. */
	char path[32];
	/* DEVFS_TYPE_ANON: the file's own inode number (devfs_fstat). */
	uint64_t anon_ino;
	/* DEVFS_TYPE_TTY on the console: this open's token for the console's
	 * KD* modes (keyboard_console_file_token()), which are put back when
	 * the file that last changed them is closed.  0 for other terminals. */
	uint64_t kd_token;
} devfs_file_t;

static vfs_ops_t g_devfs_ops;

/* Inode numbers.  A /dev/shm object (and a memfd) carries its own, counted
 * from 1.  Every other name gets one derived from what it is, the same for
 * every stat and fstat of it: a device node from its device number (two
 * names share one only when they are the same device), a directory or link
 * from its path, an anonymous file from its own counter.  Each kind has a
 * range of its own above anything the shm counter reaches. */
#define DEVFS_INO_CHR (1ULL << 40)
#define DEVFS_INO_BLK (2ULL << 40)
#define DEVFS_INO_NAME (3ULL << 40)
#define DEVFS_INO_ANON (4ULL << 40)
#define DEVFS_INO_LOW_MASK ((1ULL << 40) - 1)

static uint64_t g_devfs_anon_ino;

/* ftruncate() on a shared memory object sets how much memory it holds; this is
 * how a process decides the size of a region before mapping it.  No other
 * device node has a length to set. */
static int devfs_truncate(vfs_file_t *f, unsigned long size);
/* unlink() removes a name from /dev/shm.  Anything already holding the object
 * keeps working — see shm_unlink_name(). */
static int devfs_unlink(const char *path);
/* mkdir(), rmdir() and symlink() of root's own names (see
 * devfs_user_create()). */
static int devfs_vop_mkdir(vfs_mount_t *m, const char *path, unsigned int mode);
static int devfs_vop_rmdir(vfs_mount_t *m, const char *path);
static int devfs_vop_symlink(vfs_mount_t *m, const char *target,
			     const char *linkpath);
static int devfs_vop_mknod(vfs_mount_t *m, const char *path, unsigned int mode,
			   uint64_t dev);

static int is_path(const char *path, const char *match)
{
	return (kstrcmp(path, match) == 0);
}

static int is_prefix(const char *path, const char *prefix)
{
	size_t i = 0;
	while (prefix[i]) {
		if (path[i] != prefix[i])
			return 0;
		i++;
	}
	return 1;
}

long devfs_readdir(vfs_file_t *f, void *buf, long bytes);

/* Virtual /dev/fd/N plus the /dev/stdin, /dev/stdout, /dev/stderr aliases:
 * opening one of these names duplicates the caller's own descriptor N, the
 * conventional Unix semantics.  This only classifies the path; the actual
 * duplication happens in the syscall layer, which owns the fd table (devfs
 * has no notion of the caller's descriptors).  Returns the descriptor
 * number the path names, or -1 if it is not one of these paths.  The
 * caller validates the descriptor itself (bad fd => EBADF), so the only
 * bound enforced here is against integer overflow. */
int devfs_fd_alias_target(const char *path)
{
	if (is_prefix(path, "/dev/fd/")) {
		const char *p = path + 8;
		if (*p < '0' || *p > '9')
			return -1;
		int n = 0;
		for (; *p >= '0' && *p <= '9'; p++) {
			n = n * 10 + (*p - '0');
			if (n > 65535)
				return -1;
		}
		return (*p == '\0') ? n : -1;
	}
	if (is_path(path, "/dev/stdin"))
		return 0;
	if (is_path(path, "/dev/stdout"))
		return 1;
	if (is_path(path, "/dev/stderr"))
		return 2;
	return -1;
}

static int devfs_permission(const char *path, unsigned long ino, int want);
static int devfs_resolve_link(const char *path, char *out, size_t cap);
static int devfs_link_target(const char *path, char *out, size_t cap);
static int devfs_lstat(const char *path, struct kstat *st);
static int devfs_readlink(const char *path, char *buf, unsigned long bufsz);
static int devfs_fsync(vfs_file_t *f);

/* The VFS calls carry the mount; devfs is mounted once, at /dev, and is
 * handed absolute paths, so it has no use for it.  These adapt its entry
 * points, which the syscall layer also calls directly. */
static int devfs_vop_open(vfs_mount_t *m, const char *path, int flags,
			  vfs_file_t **out)
{
	(void)m;
	return devfs_open(path, flags, out);
}

static int devfs_vop_stat(vfs_mount_t *m, const char *path, struct kstat *st)
{
	(void)m;
	return devfs_stat(path, st);
}

static int devfs_vop_unlink(vfs_mount_t *m, const char *path)
{
	(void)m;
	return devfs_unlink(path);
}

static int devfs_vop_chdir(vfs_mount_t *m, const char *path)
{
	(void)m;
	return devfs_chdir(path);
}

static int devfs_vop_permission(vfs_mount_t *m, const char *path,
				unsigned long ino, int want)
{
	(void)m;
	return devfs_permission(path, ino, want);
}

static int devfs_vop_lstat(vfs_mount_t *m, const char *path, struct kstat *st)
{
	(void)m;
	return devfs_lstat(path, st);
}

static int devfs_vop_readlink(vfs_mount_t *m, const char *path, char *buf,
			      unsigned long bufsz)
{
	(void)m;
	return devfs_readlink(path, buf, bufsz);
}

/* statfs(): /dev and the shared memory objects in /dev/shm are RAM, and
 * report the RAM filesystem's type (TMPFS_MAGIC), as programs that check
 * where /dev/shm lives expect. */
static int devfs_vop_statfs(vfs_mount_t *m, struct vfs_statfs *out)
{
	(void)m;
	mm_memset(out, 0, sizeof(*out));
	out->f_type = 0x01021994UL;
	out->f_bsize = PAGE_SIZE;
	out->f_frsize = PAGE_SIZE;
	out->f_namelen = VFS_NAME_MAX;
	return ST_OK;
}

static devfs_file_t *devfs_file_of(vfs_file_t *f);

int devfs_file_is_anon(vfs_file_t *f)
{
	devfs_file_t *df = devfs_file_of(f);

	return df && df->type == DEVFS_TYPE_ANON;
}

int devfs_init(void)
{
	g_devfs_ops.open = devfs_vop_open;
	g_devfs_ops.stat = devfs_vop_stat;
	g_devfs_ops.read = devfs_read;
	g_devfs_ops.write = devfs_write;
	g_devfs_ops.seek = devfs_seek;
	g_devfs_ops.readdir = devfs_readdir;
	g_devfs_ops.truncate = devfs_truncate;
	g_devfs_ops.unlink = devfs_vop_unlink;
	g_devfs_ops.rename = NULL;
	/* Root's directories, links and sockets (devfs_user_create). */
	g_devfs_ops.mkdir = devfs_vop_mkdir;
	g_devfs_ops.rmdir = devfs_vop_rmdir;
	g_devfs_ops.symlink = devfs_vop_symlink;
	g_devfs_ops.mknod = devfs_vop_mknod;
	g_devfs_ops.chdir = devfs_vop_chdir;
	g_devfs_ops.close = devfs_close;
	g_devfs_ops.permission = devfs_vop_permission;
	/* Registered symbolic links (/dev/disk/by-*) and block devices. */
	g_devfs_ops.lstat = devfs_vop_lstat;
	g_devfs_ops.readlink = devfs_vop_readlink;
	g_devfs_ops.fsync = devfs_fsync;
	g_devfs_ops.statfs = devfs_vop_statfs;
	/* /dev/kmsg (kernel/fs/kmsg.c). */
	kmsg_init();
	/* /dev/devevents (kernel/fs/devevent.c). */
	devevent_init();
	return 0;
}

const vfs_ops_t *devfs_get_ops(void)
{
	return &g_devfs_ops;
}

static devfs_file_t *devfs_alloc_file(void)
{
	might_sleep();
	devfs_file_t *df = (devfs_file_t *)kalloc(sizeof(devfs_file_t));
	if (!df)
		return NULL;
	mm_memset(df, 0, sizeof(devfs_file_t));
	df->vfs.ops = &g_devfs_ops;
	df->vfs.fs_private = df;
	WARN_ON(df->vfs.fs_private != df);
	return df;
}
static devfs_file_t *devfs_file_of(vfs_file_t *f)
{
	if (!f || f->ops != &g_devfs_ops)
		return NULL;
	return (devfs_file_t *)f->fs_private;
}

/* ---- Registered device nodes -------------------------------------------
 *
 * Drivers add nodes here at init; the path switches below consult this
 * table when none of the built-in names matched.  The table is small and
 * scanned linearly: a system has dozens of device nodes, not thousands. */
/* 512: a system with a few disks needs a node per disk and partition and
 * half a dozen /dev/disk links for each of them on top of the GPU, sound
 * and input nodes. */
#define DEVFS_MAX_NODES 512
static struct devfs_node *g_nodes[DEVFS_MAX_NODES];
static spinlock_t g_nodes_lock = SPINLOCK_INIT("devfs_nodes");

/* A registered node as devfs saw it under the registry lock.  Nothing in
 * devfs dereferences a node after that lock is dropped: its memory is the
 * driver's, and an unregistering driver may free it at any time once no
 * open is IN FLIGHT on it (see devfs_node_in_use()). */
struct devfs_node_snap {
	struct devfs_node *node;
	const struct device_ops *ops;
	uint32_t mode, uid, gid, major, minor;
	int is_dir, is_link, is_blk, is_sock;
	uint64_t ctime;
	char path[DEVFS_NODE_PATH_MAX];
};

/* Opens in flight -- between finding a node and its driver's ->open
 * having returned -- per node, keyed by the node's address and kept here
 * rather than in the node, so the count stays valid whatever the driver
 * does with the node's memory.  g_nodes_lock. */
static struct {
	struct devfs_node *node;
	unsigned count;
} g_busy[DEVFS_MAX_NODES];

static void devfs_snap_fill(struct devfs_node_snap *s, struct devfs_node *n)
{
	s->node = n;
	s->ops = n->ops;
	s->mode = n->mode;
	s->uid = n->uid;
	s->gid = n->gid;
	s->major = n->major;
	s->minor = n->minor;
	s->is_dir = n->is_dir;
	s->is_link = n->is_link;
	s->is_blk = n->is_blk;
	s->is_sock = n->is_sock;
	s->ctime = n->ctime;
	kstrncpy(s->path, n->path, sizeof(s->path));
	s->path[sizeof(s->path) - 1] = 0;
}

/* Copy the registered node at `path' into `s'.  With `hold', an open is
 * in flight on it until devfs_node_release(): the driver must not free the
 * node meanwhile.  1 when found, 0 when not (or no room to track it). */
static int devfs_node_get(const char *path, struct devfs_node_snap *s,
			  int hold)
{
	uint64_t fl;
	int found = 0;

	spin_lock_irqsave(&g_nodes_lock, &fl);
	for (int i = 0; i < DEVFS_MAX_NODES; i++) {
		struct devfs_node *n = g_nodes[i];
		if (n && kstrcmp(n->path, path) == 0) {
			devfs_snap_fill(s, n);
			found = 1;
			break;
		}
	}
	if (found && hold) {
		int slot = -1;

		for (int i = 0; i < DEVFS_MAX_NODES; i++) {
			if (g_busy[i].count && g_busy[i].node == s->node) {
				slot = i;
				break;
			}
			if (!g_busy[i].count && slot < 0)
				slot = i;
		}
		if (slot < 0) {
			WARN_RATELIMIT(1, "devfs: no room to track an open of %s",
				       path);
			found = 0;
		} else {
			g_busy[slot].node = s->node;
			g_busy[slot].count++;
		}
	}
	spin_unlock_irqrestore(&g_nodes_lock, fl);
	return found;
}

/* The open that devfs_node_get(.., 1) started is over. */
static void devfs_node_release(struct devfs_node *node)
{
	uint64_t fl;
	int done = 0;

	spin_lock_irqsave(&g_nodes_lock, &fl);
	for (int i = 0; i < DEVFS_MAX_NODES; i++)
		if (g_busy[i].count && g_busy[i].node == node) {
			g_busy[i].count--;
			done = 1;
			break;
		}
	spin_unlock_irqrestore(&g_nodes_lock, fl);
	BUG_ON(!done); /* releasing an open that was never started */
}

unsigned devfs_node_in_use(const struct devfs_node *node)
{
	uint64_t fl;
	unsigned c = 0;

	spin_lock_irqsave(&g_nodes_lock, &fl);
	for (int i = 0; i < DEVFS_MAX_NODES; i++)
		if (g_busy[i].count && g_busy[i].node == node) {
			c = g_busy[i].count;
			break;
		}
	spin_unlock_irqrestore(&g_nodes_lock, fl);
	return c;
}

/* The VFS asks this before the mode bits (vfs_permission_st()).  It only
 * ever grants: read and write on a uaccess node, for the user logged in on
 * the console (tty_console_uid()), when every id the check could use is that
 * user's -- so a set-id program run by that user gets no more than its ids
 * would.  A DEVFS_UACCESS_LOGIN node also wants the process to belong to
 * the login at the console (tty_console_session()).  Everything else,
 * including every refusal, is the ordinary mode-bit and ACL decision. */
static int devfs_permission(const char *path, unsigned long ino, int want)
{
	cred_t *c = current_cred();
	uint32_t owner, session;
	uint64_t fl;
	int uaccess = 0;
	char resolved[DEVFS_NODE_PATH_MAX];

	(void)ino;
	if (!c || !want || (want & ~(MAY_READ | MAY_WRITE)))
		return ST_UNSUPPORTED;
	if (devfs_resolve_link(path, resolved, sizeof(resolved)) == 1)
		path = resolved;
	spin_lock_irqsave(&g_nodes_lock, &fl);
	for (int i = 0; i < DEVFS_MAX_NODES; i++) {
		struct devfs_node *n = g_nodes[i];

		if (n && !n->is_dir && kstrcmp(n->path, path) == 0) {
			uaccess = n->uaccess;
			break;
		}
	}
	spin_unlock_irqrestore(&g_nodes_lock, fl);
	if (uaccess == DEVFS_UACCESS_LOGIN) {
		task_t *t = sched_current();

		if (!t || !tty_console_session(&owner, &session) ||
		    __atomic_load_n(&t->login_session, __ATOMIC_ACQUIRE) !=
			    session)
			return ST_UNSUPPORTED;
	} else if (!uaccess || !tty_console_uid(&owner)) {
		return ST_UNSUPPORTED;
	}
	if (owner == 0)
		return ST_UNSUPPORTED;
	if (c->uid != owner || c->euid != owner || c->fsuid != owner)
		return ST_UNSUPPORTED;
	return ST_OK;
}

/* Does `path' name a registered directory, with or without a trailing
 * slash?  Its snapshot goes to `s'. */
static int devfs_dir_lookup(const char *path, struct devfs_node_snap *s)
{
	char tmp[DEVFS_NODE_PATH_MAX];
	size_t n = 0;

	while (path[n] && n < sizeof(tmp) - 1) {
		tmp[n] = path[n];
		n++;
	}
	if (path[n])
		return 0; /* longer than any node's path: none */
	tmp[n] = 0;
	if (n > 1 && tmp[n - 1] == '/')
		tmp[n - 1] = 0;
	return devfs_node_get(tmp, s, 0) && s->is_dir;
}

static int devfs_register_common(struct devfs_node *node, int is_dir)
{
	uint64_t fl;

	if (!node || node->path[0] != '/' || !is_prefix(node->path, "/dev/"))
		return -EINVAL;
	if (!is_dir && !node->is_link && !node->is_sock && !node->ops)
		return -EINVAL;
	if (node->is_link && !node->link[0])
		return -EINVAL;
	node->is_dir = is_dir;
	node->ctime = timer_get_epoch();
	spin_lock_irqsave(&g_nodes_lock, &fl);
	for (int i = 0; i < DEVFS_MAX_NODES; i++) {
		if (g_nodes[i] && kstrcmp(g_nodes[i]->path, node->path) == 0) {
			spin_unlock_irqrestore(&g_nodes_lock, fl);
			return -EEXIST;
		}
	}
	for (int i = 0; i < DEVFS_MAX_NODES; i++) {
		if (!g_nodes[i]) {
			g_nodes[i] = node;
			node->registered = 1;
			spin_unlock_irqrestore(&g_nodes_lock, fl);
			return 0;
		}
	}
	spin_unlock_irqrestore(&g_nodes_lock, fl);
	return -ENOSPC;
}

int device_register(struct devfs_node *node)
{
	return devfs_register_common(node, 0);
}

int device_register_dir(struct devfs_node *node)
{
	return devfs_register_common(node, 1);
}

int device_register_link(struct devfs_node *node)
{
	if (!node)
		return -EINVAL;
	node->is_link = 1;
	node->is_blk = 0;
	return devfs_register_common(node, 0);
}

/* ---- Symbolic links among the registered nodes ---------------------------
 *
 * Resolve `path' when it names a registered link, following up to eight
 * links: a relative target is taken relative to the link's directory and
 * `.'/`..' are folded textually; the result must stay under /dev.  Writes
 * the final path to `out'.  Returns 1 when a link was followed, 0 when
 * `path' is not a link (out untouched), -1 for a loop or a target leaving
 * /dev or too long. */
#define DEVFS_LINK_HOPS 8

static void devfs_normalize(char *path)
{
	char *out = path;
	const char *p = path;

	/* absolute paths only: keep the leading slash */
	while (*p == '/')
		p++;
	*out++ = '/';
	while (*p) {
		const char *e = p;
		size_t len;

		while (*e && *e != '/')
			e++;
		len = (size_t)(e - p);
		if (len == 1 && p[0] == '.') {
			/* nothing */
		} else if (len == 2 && p[0] == '.' && p[1] == '.') {
			if (out > path + 1) {
				out--; /* the separator before the last part */
				while (out > path + 1 && out[-1] != '/')
					out--;
			}
		} else if (len) {
			for (size_t k = 0; k < len; k++)
				*out++ = p[k];
			*out++ = '/';
		}
		p = e;
		while (*p == '/')
			p++;
	}
	if (out > path + 1 && out[-1] == '/')
		out--;
	*out = 0;
}

static int devfs_resolve_link(const char *path, char *out, size_t cap)
{
	char cur[DEVFS_NODE_PATH_MAX + DEVFS_LINK_MAX + 2];
	int followed = 0;

	if (kstrlen(path) >= sizeof(cur))
		return 0;
	kstrncpy(cur, path, sizeof(cur));
	cur[sizeof(cur) - 1] = 0;
	for (int hop = 0; hop <= DEVFS_LINK_HOPS; hop++) {
		char target[DEVFS_LINK_MAX];
		char next[sizeof(cur)];
		struct devfs_node *n;
		uint64_t fl;
		size_t dl, tl;

		n = NULL;
		spin_lock_irqsave(&g_nodes_lock, &fl);
		for (int i = 0; i < DEVFS_MAX_NODES; i++) {
			struct devfs_node *c = g_nodes[i];
			if (c && c->is_link && kstrcmp(c->path, cur) == 0) {
				n = c;
				kstrncpy(target, c->link, sizeof(target));
				target[sizeof(target) - 1] = 0;
				break;
			}
		}
		spin_unlock_irqrestore(&g_nodes_lock, fl);
		if (!n) {
			if (!followed)
				return 0;
			if (kstrlen(cur) >= cap)
				return -1;
			kstrncpy(out, cur, cap);
			out[cap - 1] = 0;
			return 1;
		}
		if (hop == DEVFS_LINK_HOPS)
			return -1;
		tl = kstrlen(target);
		if (target[0] == '/') {
			if (tl >= sizeof(next))
				return -1;
			kstrncpy(next, target, sizeof(next));
		} else {
			/* relative to the directory that holds the link */
			dl = kstrlen(cur);
			while (dl > 0 && cur[dl - 1] != '/')
				dl--;
			if (dl + tl + 1 >= sizeof(next))
				return -1;
			for (size_t k = 0; k < dl; k++)
				next[k] = cur[k];
			for (size_t k = 0; k <= tl; k++)
				next[dl + k] = target[k];
		}
		next[sizeof(next) - 1] = 0;
		devfs_normalize(next);
		if (!is_prefix(next, "/dev/"))
			return -1;
		kstrncpy(cur, next, sizeof(cur));
		cur[sizeof(cur) - 1] = 0;
		followed = 1;
	}
	return -1;
}

/* The registered link node at exactly `path', or NULL. */
static int devfs_link_target(const char *path, char *out, size_t cap)
{
	uint64_t fl;
	int len = -1;

	spin_lock_irqsave(&g_nodes_lock, &fl);
	for (int i = 0; i < DEVFS_MAX_NODES; i++) {
		struct devfs_node *c = g_nodes[i];
		if (c && c->is_link && kstrcmp(c->path, path) == 0) {
			size_t k = 0;
			while (c->link[k] && k < cap) {
				out[k] = c->link[k];
				k++;
			}
			len = (int)k;
			break;
		}
	}
	spin_unlock_irqrestore(&g_nodes_lock, fl);
	return len;
}

/* Takes the node out of /dev: no new lookup finds it.  It does not wait
 * for opens already in flight -- the driver's ->open may be waiting for a
 * lock the caller holds -- so the driver keeps the node's memory until
 * devfs_node_in_use() says none is left (and, for its open handles, until
 * their ->release, as always). */
int device_unregister(struct devfs_node *node)
{
	uint64_t fl;

	spin_lock_irqsave(&g_nodes_lock, &fl);
	for (int i = 0; i < DEVFS_MAX_NODES; i++) {
		if (g_nodes[i] == node) {
			g_nodes[i] = NULL;
			node->registered = 0;
			spin_unlock_irqrestore(&g_nodes_lock, fl);
			return 0;
		}
	}
	spin_unlock_irqrestore(&g_nodes_lock, fl);
	return -ENOENT;
}

/* Directory listing of a registered directory: every registered node
 * whose path is `dir'/<one component>.  *dtype receives its DT_* type. */
static int devfs_node_child(const char *dir, unsigned index, char *name,
			    size_t cap, int *dtype)
{
	size_t dl = 0;
	unsigned seen = 0;
	uint64_t fl;
	int rc = 0;

	while (dir[dl])
		dl++;
	spin_lock_irqsave(&g_nodes_lock, &fl);
	for (int i = 0; i < DEVFS_MAX_NODES; i++) {
		struct devfs_node *n = g_nodes[i];
		if (!n)
			continue;
		if (!is_prefix(n->path, dir) || n->path[dl] != '/')
			continue;
		const char *rest = n->path + dl + 1;
		int one = 1;
		for (const char *q = rest; *q; q++)
			if (*q == '/')
				one = 0;
		if (!one || !*rest)
			continue;
		if (seen++ == index) {
			size_t k = 0;
			while (rest[k] && k < cap - 1) {
				name[k] = rest[k];
				k++;
			}
			name[k] = 0;
			*dtype = n->is_dir ? 4 /* DT_DIR */ :
				 n->is_link ? 10 /* DT_LNK */ :
				 n->is_blk ? 6 /* DT_BLK */ :
				 n->is_sock ? 12 /* DT_SOCK */ :
					     2 /* DT_CHR */;
			rc = 1;
			break;
		}
	}
	spin_unlock_irqrestore(&g_nodes_lock, fl);
	return rc;
}

static devfs_file_t *devfs_file_of(vfs_file_t *f);

void *device_file_priv(vfs_file_t *file)
{
	devfs_file_t *df = devfs_file_of(file);
	return df ? df->dev_priv : NULL;
}

void device_file_set_priv(vfs_file_t *file, void *priv)
{
	devfs_file_t *df = devfs_file_of(file);
	if (df)
		df->dev_priv = priv;
}

struct devfs_node *device_file_node(vfs_file_t *file)
{
	devfs_file_t *df = devfs_file_of(file);
	return (df && df->type == DEVFS_TYPE_DEVICE) ? df->node : NULL;
}

const struct device_ops *device_file_ops(vfs_file_t *file)
{
	devfs_file_t *df = devfs_file_of(file);
	if (!df)
		return NULL;
	if (df->type == DEVFS_TYPE_DEVICE)
		return df->dops;
	if (df->type == DEVFS_TYPE_ANON)
		return df->aops;
	return NULL;
}

vfs_file_t *device_anon_file(const struct device_ops *ops, void *priv,
			     const char *name, int flags)
{
	devfs_file_t *df;

	if (!ops)
		return NULL;
	df = devfs_alloc_file();
	if (!df)
		return NULL;
	df->type = DEVFS_TYPE_ANON;
	df->anon_ino = __atomic_add_fetch(&g_devfs_anon_ino, 1, __ATOMIC_RELAXED);
	df->aops = ops;
	df->dev_priv = priv;
	df->vfs.flags = flags;
	if (name) {
		size_t k = 0;
		while (name[k] && k < sizeof(df->path) - 1) {
			df->path[k] = name[k];
			k++;
		}
		df->path[k] = 0;
	}
	return &df->vfs;
}

/* poll() support for the generic kinds: returns -1 when `f' is not one. */
int devfs_device_poll(vfs_file_t *f, short events, struct poll_table *pt,
		      short *revents)
{
	const struct device_ops *ops = device_file_ops(f);

	if (!ops)
		return -1;
	if (!ops->poll) {
		/* No poll hook: always ready, like a regular file. */
		short rev = 0;
		if (events & (POLLIN | POLLRDNORM))
			rev |= POLLIN | POLLRDNORM;
		if (events & (POLLOUT | POLLWRNORM))
			rev |= POLLOUT | POLLWRNORM;
		*revents = rev;
		return 0;
	}
	*revents = ops->poll(f, events, pt);
	return 0;
}

/* Open a registered node found as `sn' (an open in flight on it, which
 * this ends).  The driver's ->open gets the node and decides whether it is
 * still there to be opened. */
static int devfs_open_device(const struct devfs_node_snap *sn, int flags,
			     vfs_file_t **out, task_t *cur)
{
	devfs_file_t *df = devfs_alloc_file();

	if (!df) {
		devfs_node_release(sn->node);
		return ST_NOMEM;
	}
	df->type = DEVFS_TYPE_DEVICE;
	df->node = sn->node;
	df->dops = sn->ops;
	df->n_mode = sn->mode;
	df->n_uid = sn->uid;
	df->n_gid = sn->gid;
	df->n_major = sn->major;
	df->n_minor = sn->minor;
	df->n_is_blk = sn->is_blk;
	df->n_ctime = sn->ctime;
	df->vfs.flags = flags;
	if (sn->ops->open) {
		int rc = sn->ops->open(sn->node, &df->vfs, flags, cur);
		devfs_node_release(sn->node);
		if (rc < 0) {
			kfree(df);
			/* A driver's refusal keeps its meaning: "in use" and "no
			 * such device" are answers a program acts on (another
			 * opener, a missing capture side), not I/O errors. */
			switch (rc) {
			case -ENOMEM:
				return ST_NOMEM;
			case -EACCES:
				return ST_ACCESS;
			case -EPERM:
				return ST_PERM;
			case -EBUSY:
				return ST_BUSY;
			case -EAGAIN:
				return ST_AGAIN;
			case -EINVAL:
				return ST_INVALID;
			case -ENODEV:
			case -ENXIO:
			case -ENOMEDIUM:
				return ST_NO_DEVICE;
			case -EROFS:
				return ST_ROFS;
			default:
				return ST_IO;
			}
		}
	} else {
		devfs_node_release(sn->node);
	}
	*out = &df->vfs;
	return ST_OK;
}


static int devfs_open_tty(tty_t *tty, vfs_file_t **out)
{
	BUG_ON(tty == NULL);
	BUG_ON(out == NULL);
	if (!tty || !out)
		return ST_INVALID;
	devfs_file_t *df = devfs_alloc_file();
	if (!df)
		return ST_NOMEM;
	df->type = DEVFS_TYPE_TTY;
	df->tty = tty;
	if (tty == tty_get_console())
		df->kd_token = keyboard_console_file_token();
	*out = &df->vfs;
	return ST_OK;
}

static int devfs_open_dir(int type, vfs_file_t **out)
{
	BUG_ON(out == NULL);
	if (!out)
		return ST_INVALID;
	devfs_file_t *df = devfs_alloc_file();
	if (!df)
		return ST_NOMEM;
	df->type = type;
	df->tty = NULL;
	df->pty_id = -1;
	*out = &df->vfs;
	return ST_OK;
}

static int devfs_open_pty_master(int *out_id, vfs_file_t **out)
{
	BUG_ON(out == NULL);
	if (!out)
		return ST_INVALID;
	int id = -1;
	if (tty_pty_allocate(&id) != 0) {
		return ST_BUSY;
	}
	WARN_ON(id <
		0); /* tty_pty_allocate succeeded but returned invalid id < 0 */
	devfs_file_t *df = devfs_alloc_file();
	if (!df)
		return ST_NOMEM;
	df->type = DEVFS_TYPE_PTY_MASTER;
	df->pty_id = id;
	*out = &df->vfs;
	if (out_id)
		*out_id = id;
	return ST_OK;
}

static int devfs_open_pty_slave(int id, vfs_file_t **out)
{
	tty_t *tty = tty_get_pty_slave(id);
	if (!tty)
		return ST_NOT_FOUND;
	tty_pty_slave_open(id);
	devfs_file_t *df = devfs_alloc_file();
	if (!df)
		return ST_NOMEM;
	df->type = DEVFS_TYPE_PTY_SLAVE;
	df->tty = tty;
	df->pty_id = id;
	*out = &df->vfs;
	tty_pty_slave_set_vf(id, &df->vfs); // diagnostic refcount visibility
	return ST_OK;
}

static int devfs_open_impl(const char *path, int flags, unsigned int cmode,
			   vfs_file_t **out,
			   task_t *cur)
{
	if (!path || !out)
		return ST_INVALID;

	if (is_path(path, "/dev") || is_path(path, "/dev/")) {
		return devfs_open_dir(DEVFS_TYPE_DIR, out);
	}
	if (is_path(path, "/dev/pts") || is_path(path, "/dev/pts/")) {
		return devfs_open_dir(DEVFS_TYPE_PTS_DIR, out);
	}
	/* /dev/fd itself is a directory listing the caller's descriptors; the
	 * individual /dev/fd/N entries never reach devfs (the syscall layer
	 * turns opening one into a dup - see devfs_fd_alias_target). */
	if (is_path(path, "/dev/fd") || is_path(path, "/dev/fd/")) {
		return devfs_open_dir(DEVFS_TYPE_FD_DIR, out);
	}

	/* POSIX shared memory lives under /dev/shm.  Routing it through devfs
	 * means a handle on an object is an ordinary vfs_file, so dup, fork,
	 * exec, close refcounting, fstat, ftruncate and descriptor passing all
	 * work already instead of each needing a special case. */
	if (is_path(path, "/dev/shm") || is_path(path, "/dev/shm/")) {
		return devfs_open_dir(DEVFS_TYPE_SHM_DIR, out);
	}
	if (is_prefix(path, "/dev/shm/")) {
		const char *nm = path + 9;
		shm_object_t *obj;
		devfs_file_t *df;

		if (!*nm)
			return ST_INVALID;
		/* A name is a single component: nothing here is a directory. */
		for (const char *q = nm; *q; q++)
			if (*q == '/')
				return ST_INVALID;

		obj = shm_lookup_get(nm);
		if (!obj) {
			if (!(flags & O_CREAT))
				return ST_NOT_FOUND;
			/* The mode the caller asked for, already umask-adjusted
			 * by the syscall layer.  It was a hardcoded 0600, so a
			 * segment meant to be shared between two users could
			 * never be opened by the second one. */
			obj = shm_create_get(nm, cmode & 0777);
			if (!obj)
				return ST_NOMEM;
		} else if ((flags & O_CREAT) && (flags & O_EXCL)) {
			shm_put(obj);
			return ST_EXISTS;
		}

		df = devfs_alloc_file();
		if (!df) {
			shm_put(obj);
			return ST_NOMEM;
		}
		df->type = DEVFS_TYPE_SHM;
		df->shm = obj;
		df->fpos = 0;
		*out = &df->vfs;
		return ST_OK;
	}

	/* Opening a terminal makes it this process's CONTROLLING terminal, when
	 * all of the conventional conditions hold: the caller leads its own
	 * session, has no controlling terminal yet, did not pass O_NOCTTY, and
	 * the terminal does not already belong to another session.
	 *
	 * Programs rely on this rather than on TIOCSCTTY, which is a BSD
	 * extension they only reach for on platforms known to need it.  xterm is
	 * one: its child calls setsid(), opens the pts slave, and expects the
	 * open to have done this.  Without it the child kept NO controlling
	 * terminal, so /dev/tty resolved to the fallback -- the console -- and
	 * anything that deliberately talks to the terminal rather than to stdout
	 * went to the wrong screen.  ssh's "Are you sure you want to continue
	 * connecting" prompt appeared on the system console while the user sat
	 * in front of an xterm waiting for it. */
	if (cur && !(flags & O_NOCTTY) && cur->ctty == NULL &&
	    cur->sid == (int)cur->id) {
		tty_t *cand = NULL;
		if (is_prefix(path, "/dev/pts/")) {
			int pid = 0;
			const char *q = path + 9;
			if (*q) {
				for (; *q >= '0' && *q <= '9'; q++)
					pid = pid * 10 + (*q - '0');
				if (!*q)
					cand = tty_get_pty_slave(pid);
			}
		} else if ((is_path(path, "/dev/console") ||
			    is_path(path, "/dev/tty0")) && capable()) {
			/* The console becomes a session's terminal only
			 * through getty (root): whose session it is decides
			 * who the console user is (tty_console_uid()). */
			cand = tty_get_console();
		}
		/* sid 0 means unclaimed; re-claiming our own session is a no-op. */
		if (cand && (cand->sid == 0 || cand->sid == cur->sid)) {
			cur->ctty = cand;
			cand->sid = cur->sid;
			if (cur->pgid > 0)
				cand->fg_pgid = cur->pgid;
		}
	}

	/* /dev/tty is the caller's controlling terminal.  A process without
	 * one -- root's included, e.g. right after setsid() -- has none to
	 * open (ENXIO).  It used to get the console instead: getpass() in a
	 * setsid()'d child then printed its prompt on the console, switched
	 * the console's echo off and read the keystrokes meant for whatever
	 * owned the console (a tmux client), and blocked there. */
	if (is_path(path, "/dev/tty") && cur) {
		tty_t *tty = cur->ctty;
		if (!tty)
			return ST_NXIO;
		if (tty->fg_pgid == 0) {
			tty->fg_pgid = cur->pgid;
		}
		return devfs_open_tty(tty, out);
	}
	if (is_path(path, "/dev/console") || is_path(path, "/dev/tty0")) {
		return devfs_open_tty(tty_get_console(), out);
	}
	if (is_path(path, "/dev/ptmx")) {
		return devfs_open_pty_master(NULL, out);
	}
	if (is_path(path, "/dev/random")) {
		devfs_file_t *df = devfs_alloc_file();
		if (!df)
			return ST_NOMEM;
		df->type = DEVFS_TYPE_RANDOM;
		*out = &df->vfs;
		return ST_OK;
	}
	if (is_path(path, "/dev/urandom")) {
		devfs_file_t *df = devfs_alloc_file();
		if (!df)
			return ST_NOMEM;
		df->type = DEVFS_TYPE_URANDOM;
		*out = &df->vfs;
		return ST_OK;
	}
	if (is_path(path, "/dev/null")) {
		devfs_file_t *df = devfs_alloc_file();
		if (!df)
			return ST_NOMEM;
		df->type = DEVFS_TYPE_NULL;
		*out = &df->vfs;
		return ST_OK;
	}
	if (is_path(path, "/dev/zero")) {
		devfs_file_t *df = devfs_alloc_file();
		if (!df)
			return ST_NOMEM;
		df->type = DEVFS_TYPE_ZERO;
		*out = &df->vfs;
		return ST_OK;
	}
	if (is_path(path, "/dev/fb0")) {
		devfs_file_t *df = devfs_alloc_file();
		if (!df)
			return ST_NOMEM;
		df->type = DEVFS_TYPE_FB0;
		fbdev_opened();
		*out = &df->vfs;
		return ST_OK;
	}
	if (is_path(path, "/dev/input") || is_path(path, "/dev/input/")) {
		return devfs_open_dir(DEVFS_TYPE_INPUT_DIR, out);
	}
	if (is_prefix(path, "/dev/input/event")) {
		const char *p = path + 16; // after "/dev/input/event"
		int id = 0;
		if (!*p)
			return ST_NOT_FOUND;
		while (*p) {
			if (*p < '0' || *p > '9')
				return ST_NOT_FOUND;
			id = id * 10 + (*p - '0');
			p++;
		}
		if (id >= EVDEV_MINORS)
			return ST_NOT_FOUND;
		devfs_file_t *df = devfs_alloc_file();
		if (!df)
			return ST_NOMEM;
		/* Only nodes of registered devices exist; one whose device is
		 * going away is gone as far as a new open is concerned. */
		int erc = evdev_open(id, &df->evdev_client);
		if (erc) {
			kfree(df);
			return erc == -ENOMEM ? ST_NOMEM : ST_NOT_FOUND;
		}
		df->type = DEVFS_TYPE_EVDEV;
		df->evdev_id = id;
		*out = &df->vfs;
		return ST_OK;
	}
	if (is_prefix(path, "/dev/pts/")) {
		int id = 0;
		const char *p = path + 9;
		if (!*p)
			return ST_NOT_FOUND;
		while (*p) {
			if (*p < '0' || *p > '9')
				return ST_NOT_FOUND;
			id = id * 10 + (*p - '0');
			p++;
		}
		WARN_ON_ONCE(
			id >=
			16); /* PTY id >= TTY_MAX_PTYS: parsed out-of-range slave index */
		if (cur) {
			tty_t *tty = tty_get_pty_slave(id);
			if (tty && tty->fg_pgid == 0) {
				tty->fg_pgid = cur->pgid;
			}
		}
		return devfs_open_pty_slave(id, out);
	}

	/* Registered nodes: a directory, or a device with its own ops. */
	{
		struct devfs_node_snap *sn =
			(struct devfs_node_snap *)kalloc(sizeof(*sn));
		int r = ST_NOT_FOUND;

		if (!sn)
			return ST_NOMEM;
		if (devfs_dir_lookup(path, sn)) {
			devfs_file_t *df = devfs_alloc_file();
			if (df) {
				df->type = DEVFS_TYPE_DEVICE_DIR;
				kstrncpy(df->npath, sn->path,
					 sizeof(df->npath));
				*out = &df->vfs;
				r = ST_OK;
			} else {
				r = ST_NOMEM;
			}
		} else if (devfs_node_get(path, sn, 1)) {
			/* (a link was resolved by devfs_open_for_task) */
			if (!sn->is_dir && !sn->is_link && sn->ops)
				r = devfs_open_device(sn, flags, out, cur);
			else
				devfs_node_release(sn->node);
			if (sn->is_sock)
				r = ST_NXIO;
		}
		kfree(sn);
		return r;
	}
}

int devfs_open_for_task(const char *path, int flags, unsigned int cmode,
			vfs_file_t **out, task_t *cur)
{
	char resolved[DEVFS_NODE_PATH_MAX];
	int lr = path ? devfs_resolve_link(path, resolved, sizeof(resolved)) : 0;

	/* A registered symbolic link opens what it points to. */
	if (lr < 0)
		return ST_NOT_FOUND;
	if (lr == 1)
		path = resolved;
	int r = devfs_open_impl(path, flags, cmode, out, cur);
	/* Remember the name so a /dev/fd/N symlink can report which node the
	 * descriptor refers to.  Trailing-slash forms ("/dev/pts/") normalise
	 * to the directory itself. */
	if (r == ST_OK && out && *out) {
		devfs_file_t *df = (devfs_file_t *)(*out)->fs_private;
		if (df && path) {
			size_t i = 0;
			while (path[i] && i < sizeof(df->path) - 1) {
				df->path[i] = path[i];
				i++;
			}
			while (i > 1 && df->path[i - 1] == '/')
				i--;
			df->path[i] = '\0';
		}
	}
	return r;
}

int devfs_open(const char *path, int flags, vfs_file_t **out)
{
	/* Fallback without task context (the vfs_ops entry point, which carries
	 * no mode): 0666 is the POSIX default for a creat-style open. */
	return devfs_open_for_task(path, flags, 0666, out, NULL);
}

/* The /dev path an open devfs handle was created from, for /dev/fd/N symlink
 * targets.  Returns the length written, or -1 if `f` is not a devfs handle. */
int devfs_fpath(vfs_file_t *f, char *out, size_t cap)
{
	if (!f || f->ops != &g_devfs_ops || !out || cap == 0)
		return -1;
	devfs_file_t *df = (devfs_file_t *)f->fs_private;
	if (!df || !df->path[0])
		return -1;
	size_t i = 0;
	while (df->path[i] && i < cap - 1) {
		out[i] = df->path[i];
		i++;
	}
	out[i] = '\0';
	return (int)i;
}

/* Decimal suffix of a device path (e.g. after "/dev/input/event"), or -1. */
static int devfs_parse_unit(const char *p)
{
	int id = 0;
	if (!*p)
		return -1;
	while (*p) {
		if (*p < '0' || *p > '9')
			return -1;
		id = id * 10 + (*p - '0');
		p++;
	}
	return id;
}

/* The owner (root), group and mode bits reported here are what the VFS
 * permission layer enforces device access against — i.e. device-node DAC is
 * driven entirely by this metadata.  Console and input/video nodes are
 * group-restricted (tty/input/video, conventional Unix modes and
 * major:minor numbers); the pseudo devices stay world-accessible and the
 * /dev directories world-searchable (0755). */
/* The times a device node or directory reports.
 *
 * They say when the node appeared and do not move after that: the built-in
 * nodes and directories exist from boot, a registered node from its
 * registration.  Reporting the current time instead made every node look
 * modified at every look, and anything that decides from timestamps
 * whether what it cached about a device is still valid -- the multimedia
 * framework's plugin registry checks /dev/dri this way -- concluded on
 * every start that it was not, and rebuilt it.  A node registered before
 * the clock was known carries 0 and is dated to the boot as well. */
static uint64_t devfs_node_time(uint64_t ctime)
{
	if (ctime)
		return ctime;
	return timer_get_boot_epoch();
}

/* A directory's or link's inode number: a 64-bit FNV-1a hash of its path,
 * without a trailing slash, folded into the name range. */
static uint64_t devfs_name_ino(const char *path)
{
	uint64_t h = 0xcbf29ce484222325ULL;
	size_t n = 0;

	while (path[n])
		n++;
	while (n > 1 && path[n - 1] == '/')
		n--;
	for (size_t i = 0; i < n; i++) {
		h ^= (uint8_t)path[i];
		h *= 0x100000001b3ULL;
	}
	return DEVFS_INO_NAME | ((h ^ (h >> 40)) & DEVFS_INO_LOW_MASK);
}

/* Fill in the inode number of what `path' names, `st' already filled. */
static void devfs_set_ino(struct kstat *st, const char *path)
{
	if (S_ISCHR(st->st_mode))
		st->st_ino = DEVFS_INO_CHR | (st->st_rdev & 0xffffffffULL);
	else if (S_ISBLK(st->st_mode))
		st->st_ino = DEVFS_INO_BLK | (st->st_rdev & 0xffffffffULL);
	else if (!st->st_ino)
		st->st_ino = devfs_name_ino(path);
}

void devfs_stat_ids(struct kstat *st, const char *path)
{
	st->st_dev = vfs_devfs_dev();
	st->st_ino = 0;
	if (S_ISLNK(st->st_mode))
		st->st_ino = devfs_name_ino(path);
	else
		devfs_set_ino(st, path);
}

static int devfs_stat_node(const char *path, struct kstat *st);

int devfs_stat(const char *path, struct kstat *st)
{
	char resolved[DEVFS_NODE_PATH_MAX];
	int r;

	if (!path || !st)
		return ST_INVALID;
	/* stat() follows a registered link; lstat() does not. */
	{
		int lr = devfs_resolve_link(path, resolved, sizeof(resolved));
		if (lr < 0)
			return ST_NOT_FOUND;
		if (lr == 1)
			path = resolved;
	}
	r = devfs_stat_node(path, st);
	if (r == ST_OK)
		devfs_set_ino(st, path);
	return r;
}

/* stat() of a name that is not a registered link. */
static int devfs_stat_node(const char *path, struct kstat *st)
{
	mm_memset(st, 0, sizeof(*st));
	/* Built-in nodes and directories: there since boot.  Registered
	 * nodes overwrite this with their own time below. */
	uint64_t t = devfs_node_time(0);
	uint64_t now = timer_get_epoch(); /* /dev/shm objects: no times of their own */
	/* The shared memory namespace: world-writable and sticky like /tmp, so
	 * any user can create an object but only its owner can remove it. */
	if (is_path(path, "/dev/shm") || is_path(path, "/dev/shm/")) {
		st->st_mode = S_IFDIR | 01777;
		st->st_nlink = 1;
		st->st_atime = t;
		st->st_mtime = t;
		st->st_ctime = t;
		return ST_OK;
	}
	/* An individual object: a regular file whose length is how much memory
	 * it holds.  Without this, stat() on the path failed outright and the
	 * objects were invisible to anything that looks before it opens. */
	if (is_prefix(path, "/dev/shm/")) {
		shm_object_t *o = shm_lookup_get(path + 9);
		if (!o)
			return ST_NOT_FOUND;
		st->st_mode = S_IFREG | (o->mode & 0777);
		st->st_uid = o->uid;
		st->st_gid = o->gid;
		st->st_ino = o->ino;
		st->st_nlink = 1;
		st->st_size = (long)o->size;
		st->st_blksize = 4096;
		st->st_blocks = (long)(o->npages * 8);
		st->st_atime = now;
		st->st_mtime = now;
		st->st_ctime = now;
		shm_put(o);
		return ST_OK;
	}

	if (is_path(path, "/dev") || is_path(path, "/dev/") ||
	    is_path(path, "/dev/pts") || is_path(path, "/dev/pts/") ||
	    is_path(path, "/dev/fd") || is_path(path, "/dev/fd/") ||
	    is_path(path, "/dev/input") || is_path(path, "/dev/input/")) {
		st->st_mode = S_IFDIR | (S_IRUSR | S_IWUSR | S_IXUSR | S_IRGRP |
					 S_IXGRP | S_IROTH | S_IXOTH);
		st->st_nlink = 1;
		st->st_atime = t;
		st->st_mtime = t;
		st->st_ctime = t;
		return ST_OK;
	}
	uint32_t perm, uid = 0, gid = 0, rmaj, rmin;
	if (is_path(path, "/dev/tty")) {
		perm = 0666, gid = DEVFS_GID_TTY, rmaj = 5, rmin = 0;
	} else if (is_path(path, "/dev/console")) {
		perm = 0620, gid = DEVFS_GID_TTY, rmaj = 5, rmin = 1;
	} else if (is_path(path, "/dev/tty0")) {
		perm = 0620, gid = DEVFS_GID_TTY, rmaj = 4, rmin = 0;
	} else if (is_path(path, "/dev/ptmx")) {
		perm = 0666, gid = DEVFS_GID_TTY, rmaj = 5, rmin = 2;
	} else if (is_path(path, "/dev/random")) {
		perm = 0666, rmaj = 1, rmin = 8;
	} else if (is_path(path, "/dev/urandom")) {
		perm = 0666, rmaj = 1, rmin = 9;
	} else if (is_path(path, "/dev/null")) {
		perm = 0666, rmaj = 1, rmin = 3;
	} else if (is_path(path, "/dev/zero")) {
		perm = 0666, rmaj = 1, rmin = 5;
	} else if (is_path(path, "/dev/fb0")) {
		perm = 0660, gid = DEVFS_GID_VIDEO, rmaj = 29, rmin = 0;
	} else if (is_prefix(path, "/dev/input/event")) {
		int id = devfs_parse_unit(path + 16);
		if (id < 0 || !evdev_unit_exists(id))
			return ST_NOT_FOUND;
		perm = 0660, gid = DEVFS_GID_INPUT, rmaj = EVDEV_MAJOR;
		rmin = EVDEV_MINOR_BASE + (uint32_t)id;
	} else if (is_prefix(path, "/dev/pts/")) {
		int id = devfs_parse_unit(path + 9);
		if (id < 0)
			return ST_NOT_FOUND;
		/* A session's own terminal: read/write for the user that
		 * allocated the pty, write for group tty so wall(1) and
		 * write(1) can reach it, nothing for anyone else.  The owner
		 * comes from the master's opener (tty_pty_owner_uid), which
		 * is what makes 0620 usable at all -- while the nodes were
		 * unconditionally root-owned it had to be 0666. */
		perm = 0620, uid = tty_pty_owner_uid(id), gid = DEVFS_GID_TTY;
		rmaj = 136;
		rmin = (uint32_t)id;
	} else {
		struct devfs_node_snap *sn =
			(struct devfs_node_snap *)kalloc(sizeof(*sn));

		if (!sn)
			return ST_NOMEM;
		if (devfs_dir_lookup(path, sn)) {
			st->st_mode = S_IFDIR | (sn->mode ? sn->mode : 0755);
			st->st_uid = sn->uid;
			st->st_gid = sn->gid;
			st->st_nlink = 1;
			st->st_atime = devfs_node_time(sn->ctime);
			st->st_mtime = st->st_atime;
			st->st_ctime = st->st_atime;
			kfree(sn);
			return ST_OK;
		}
		if (!devfs_node_get(path, sn, 0)) {
			kfree(sn);
			return ST_NOT_FOUND;
		}
		st->st_mode = (sn->is_blk  ? S_IFBLK :
			       sn->is_sock ? S_IFSOCK :
					     S_IFCHR) |
			      (sn->mode & 07777);
		st->st_blksize = 4096;
		st->st_uid = sn->uid;
		st->st_gid = sn->gid;
		st->st_rdev = kdev_encode(sn->major, sn->minor);
		st->st_nlink = 1;
		st->st_atime = devfs_node_time(sn->ctime);
		st->st_mtime = st->st_atime;
		st->st_ctime = st->st_atime;
		kfree(sn);
		return ST_OK;
	}
	st->st_mode = S_IFCHR | perm;
	st->st_uid = uid;
	st->st_gid = gid;
	st->st_rdev = kdev_encode(rmaj, rmin);
	st->st_nlink = 1;
	st->st_atime = t;
	st->st_mtime = t;
	st->st_ctime = t;
	return ST_OK;
}

/* The /dev name of the device numbered `rdev' (a block device when
 * `is_blk'), for opening a device node kept on an ordinary filesystem: the
 * node there carries only the number.  The built-in character devices are
 * matched by the numbers devfs_stat() reports for them, everything else
 * among the registered nodes.  ST_OK with the path in `out', or
 * ST_NOT_FOUND. */
int devfs_path_for_rdev(int is_blk, uint64_t rdev, char *out, size_t cap)
{
	uint32_t ma = kdev_major(rdev), mi = kdev_minor(rdev);
	const char *fixed = NULL;
	int found = 0;

	if (!out || cap < 8)
		return ST_INVALID;
	if (!is_blk) {
		static const struct {
			uint32_t ma, mi;
			const char *path;
		} b[] = {
			{ 5, 0, "/dev/tty" },	  { 5, 1, "/dev/console" },
			{ 4, 0, "/dev/tty0" },	  { 5, 2, "/dev/ptmx" },
			{ 1, 8, "/dev/random" },  { 1, 9, "/dev/urandom" },
			{ 1, 3, "/dev/null" },	  { 1, 5, "/dev/zero" },
			{ 29, 0, "/dev/fb0" },
		};
		for (unsigned i = 0; i < sizeof(b) / sizeof(b[0]); i++)
			if (b[i].ma == ma && b[i].mi == mi)
				fixed = b[i].path;
		if (fixed) {
			kstrncpy(out, fixed, cap);
			out[cap - 1] = 0;
			return ST_OK;
		}
		if (ma == EVDEV_MAJOR && mi >= EVDEV_MINOR_BASE &&
		    evdev_unit_exists((int)(mi - EVDEV_MINOR_BASE))) {
			ksnprintf(out, cap, "/dev/input/event%u",
				  mi - EVDEV_MINOR_BASE);
			return ST_OK;
		}
		if (ma == 136) {
			ksnprintf(out, cap, "/dev/pts/%u", mi);
			return ST_OK;
		}
	}
	uint64_t fl;
	spin_lock_irqsave(&g_nodes_lock, &fl);
	for (int i = 0; i < DEVFS_MAX_NODES; i++) {
		struct devfs_node *n = g_nodes[i];
		if (!n || n->is_dir || n->is_link || n->is_sock)
			continue;
		if (!!n->is_blk != !!is_blk || n->major != ma || n->minor != mi)
			continue;
		kstrncpy(out, n->path, cap);
		out[cap - 1] = 0;
		found = 1;
		break;
	}
	spin_unlock_irqrestore(&g_nodes_lock, fl);
	return found ? ST_OK : ST_NOT_FOUND;
}

int devfs_chdir(const char *path)
{
	if (!path)
		return ST_INVALID;
	if (is_path(path, "/dev") || is_path(path, "/dev/") ||
	    is_path(path, "/dev/pts") || is_path(path, "/dev/pts/") ||
	    is_path(path, "/dev/fd") || is_path(path, "/dev/fd/") ||
	    is_path(path, "/dev/input") || is_path(path, "/dev/input/") ||
	    is_path(path, "/dev/shm") || is_path(path, "/dev/shm/")) {
		return ST_OK;
	}
	{
		struct devfs_node_snap *sn =
			(struct devfs_node_snap *)kalloc(sizeof(*sn));
		int isdir;

		if (!sn)
			return ST_NOMEM;
		isdir = devfs_dir_lookup(path, sn);
		kfree(sn);
		if (isdir)
			return ST_OK;
	}
	return ST_NOT_FOUND;
}

/* read() and write() of a shared memory object (a memfd, a file in /dev/shm) at
 * `pos', which are a regular file's.  Bytes moved, or an error when none was.
 * `buf' is the program's memory, or the kernel's (splice). */
long devfs_shm_rw(vfs_file_t *f, void *buf, long bytes, uint64_t pos, int write)
{
	shm_object_t *o = devfs_shm_object(f);
	bool user = (uint64_t)buf < TASK_SIZE;
	uint64_t end;
	long done = 0;

	if (!o || bytes < 0)
		return -EINVAL;
	if (bytes == 0)
		return 0;
	if (write) {
		if (o->seals & (F_SEAL_WRITE | F_SEAL_FUTURE_WRITE))
			return -EPERM;
		if (pos >= SHM_MAX_BYTES)
			return -EFBIG;
		if ((uint64_t)bytes > SHM_MAX_BYTES - pos)
			bytes = (long)(SHM_MAX_BYTES - pos);
		end = pos + (uint64_t)bytes;
		if (end > o->size) {
			int r;

			if (o->seals & F_SEAL_GROW)
				return -EPERM;
			r = shm_reserve(o, end);
			if (r)
				return r == -ENOMEM ? -ENOSPC : r;
		}
	} else {
		end = __atomic_load_n(&o->size, __ATOMIC_ACQUIRE);
		if (pos >= end)
			return 0;
		if (end - pos > (uint64_t)bytes)
			end = pos + (uint64_t)bytes;
	}
	while (pos < end) {
		uint64_t off = pos % PAGE_SIZE, phys;
		size_t n = PAGE_SIZE - off;
		uint8_t *at, *with = (uint8_t *)buf + done;
		int r = 0;

		if (n > end - pos)
			n = (size_t)(end - pos);
		phys = shm_fault_page(o, pos / PAGE_SIZE);
		if (!phys)
			return done ? done : -ENOSPC;
		at = (uint8_t *)phys_to_virt(phys) + off;
		if (!user)
			mm_memcpy(write ? at : with, write ? with : at, n);
		else if (write)
			r = copy_from_user(at, with, n);
		else
			r = copy_to_user(with, at, n);
		if (r)
			return done ? done : -EFAULT;
		pos += n;
		done += (long)n;
		if (write)
			shm_written_to(o, pos);
	}
	return done;
}

long devfs_read(vfs_file_t *f, void *buf, long bytes)
{
	if (!f || !buf)
		return -EINVAL;
	devfs_file_t *df = (devfs_file_t *)f->fs_private;
	if (!df)
		return -EINVAL;
	WARN_ON(df->type < DEVFS_TYPE_TTY || df->type > DEVFS_TYPE_MAX);
	int nonblock = (f->flags & O_NONBLOCK) ? 1 : 0;
	if (df->type == DEVFS_TYPE_DEVICE || df->type == DEVFS_TYPE_ANON) {
		const struct device_ops *ops = device_file_ops(f);
		if (!ops || !ops->read)
			return -EINVAL;
		return ops->read(f, buf, bytes, nonblock);
	}
	if (df->type == DEVFS_TYPE_TTY) {
		WARN_ON(df->tty == NULL);
		return tty_read(df->tty, buf, bytes, nonblock);
	}
	if (df->type == DEVFS_TYPE_PTY_SLAVE) {
		WARN_ON(df->tty == NULL);
		WARN_ON(df->pty_id <
			0); /* PTY slave file with negative pty_id: state corruption */
		return tty_read(df->tty, buf, bytes, nonblock);
	}
	if (df->type == DEVFS_TYPE_PTY_MASTER) {
		WARN_ON(df->pty_id < 0);
		return tty_pty_master_read(df->pty_id, buf, bytes, nonblock);
	}
	if (df->type == DEVFS_TYPE_RANDOM) {
		smap_disable();
		int ret = random_get_bytes(buf, (size_t)bytes, 1);
		smap_enable();
		return ret < 0 ? -EIO : (long)ret;
	}
	if (df->type == DEVFS_TYPE_URANDOM) {
		smap_disable();
		int ret = random_get_bytes(buf, (size_t)bytes, 0);
		smap_enable();
		return ret < 0 ? -EIO : (long)ret;
	}
	if (df->type == DEVFS_TYPE_NULL) {
		return 0; /* always EOF */
	}
	if (df->type == DEVFS_TYPE_ZERO) {
		smap_disable();
		char *p = (char *)buf;
		for (long i = 0; i < bytes; i++)
			p[i] = 0;
		smap_enable();
		return bytes;
	}
	if (df->type == DEVFS_TYPE_FB0) {
		long r = fbdev_read(df->fpos, buf, bytes);
		if (r > 0)
			df->fpos += (uint64_t)r;
		return r;
	}
	if (df->type == DEVFS_TYPE_EVDEV) {
		return evdev_read(df->evdev_client, buf, bytes, nonblock);
	}
	if (df->type == DEVFS_TYPE_SHM) {
		long r = devfs_shm_rw(f, buf, bytes, df->fpos, 0);

		if (r > 0)
			df->fpos += (uint64_t)r;
		return r;
	}
	return -EINVAL;
}

long devfs_write(vfs_file_t *f, const void *buf, long bytes)
{
	if (!f || !buf)
		return -EINVAL;
	devfs_file_t *df = (devfs_file_t *)f->fs_private;
	if (!df)
		return -EINVAL;
	WARN_ON(df->type < DEVFS_TYPE_TTY || df->type > DEVFS_TYPE_MAX);
	if (df->type == DEVFS_TYPE_DEVICE || df->type == DEVFS_TYPE_ANON) {
		const struct device_ops *ops = device_file_ops(f);
		if (!ops || !ops->write)
			return -EINVAL;
		return ops->write(f, buf, bytes,
				  (f->flags & O_NONBLOCK) ? 1 : 0);
	}
	if (df->type == DEVFS_TYPE_TTY || df->type == DEVFS_TYPE_PTY_SLAVE) {
		WARN_ON(df->tty ==
			NULL); /* TTY/PTY-slave write with NULL tty pointer: state corruption */
		return tty_write(df->tty, buf, bytes);
	}
	if (df->type == DEVFS_TYPE_PTY_MASTER) {
		WARN_ON(df->pty_id < 0);
		return tty_pty_master_write(df->pty_id, buf, bytes,
					    (f->flags & O_NONBLOCK) ? 1 : 0);
	}
	if (df->type == DEVFS_TYPE_RANDOM || df->type == DEVFS_TYPE_URANDOM) {
		// Writing to /dev/random mixes data into the entropy pool and can
		// trigger a reseed, so it is restricted to the privileged caller.
		if (!capable())
			return -EPERM;
		smap_disable();
		random_add_entropy(buf, (size_t)bytes);
		smap_enable();
		return bytes;
	}
	if (df->type == DEVFS_TYPE_NULL || df->type == DEVFS_TYPE_ZERO) {
		/* /dev/null and /dev/zero discard all writes. */
		return bytes;
	}
	if (df->type == DEVFS_TYPE_FB0) {
		long r = fbdev_write(df->fpos, buf, bytes);
		if (r > 0)
			df->fpos += (uint64_t)r;
		return r;
	}
	if (df->type == DEVFS_TYPE_EVDEV)
		return evdev_write(df->evdev_client, buf, bytes);
	if (df->type == DEVFS_TYPE_SHM && df->shm) {
		uint64_t pos = (f->flags & O_APPEND) ? df->shm->size : df->fpos;
		long r = devfs_shm_rw(f, (void *)buf, bytes, pos, 1);

		if (r > 0)
			df->fpos = pos + (uint64_t)r;
		return r;
	}
	return -EINVAL;
}

// Seek support for the framebuffer device (needed for pread/pwrite-style
// access) and shared memory objects; all other device nodes are stream-like
// and reject seeking.
long devfs_seek(vfs_file_t *f, long offset, int whence)
{
	devfs_file_t *df;
	uint64_t size = 0;
	long newpos;

	if (!f)
		return -EINVAL;
	df = (devfs_file_t *)f->fs_private;
	if (df && (df->type == DEVFS_TYPE_DEVICE || df->type == DEVFS_TYPE_ANON)) {
		const struct device_ops *ops = device_file_ops(f);
		if (!ops || !ops->seek)
			return -ESPIPE;
		return ops->seek(f, offset, whence);
	}
	if (df && df->type == DEVFS_TYPE_SHM && df->shm)
		size = df->shm->size;
	else if (df && df->type == DEVFS_TYPE_FB0)
		fbdev_get_phys(&size);
	else
		return -EINVAL;
	switch (whence) {
	case 0: // SEEK_SET
		newpos = offset;
		break;
	case 1: // SEEK_CUR
		newpos = (long)df->fpos + offset;
		break;
	case 2: // SEEK_END
		newpos = (long)size + offset;
		break;
	default:
		return -EINVAL;
	}
	if (newpos < 0)
		return -EINVAL;
	df->fpos = (uint64_t)newpos;
	return newpos;
}

static unsigned devfs_write_dirent64(char *out, unsigned out_size,
				     unsigned *out_off, const char *name,
				     uint64_t ino, uint8_t type)
{
	if (!out || !out_off || !name)
		return 0;
	unsigned name_len = 0;
	while (name[name_len] && name_len < 255)
		name_len++;
	unsigned reclen =
		(unsigned)sizeof(struct dirent64) + name_len + 1;
	reclen = (reclen + 7u) & ~7u;
	WARN_ON(reclen % 8 != 0);
	if (*out_off + reclen > out_size)
		return 0;
	// SMAP-aware write to user buffer
	smap_disable();
	struct dirent64 *d = (struct dirent64 *)(out + *out_off);
	d->d_ino = ino;
	d->d_off = 0;
	d->d_reclen = (uint16_t)reclen;
	d->d_type = type;
	char *dn = (char *)d->d_name;
	for (unsigned i = 0; i < name_len; ++i)
		dn[i] = name[i];
	dn[name_len] = '\0';
	smap_enable();
	*out_off += reclen;
	return 1;
}

/* One directory entry of `dir', with the inode number lstat() reports for
 * it: a listing and a stat of the same name must agree (programs pair
 * d_ino with st_ino to recognise a file).  `fallback' is used only for a
 * name that cannot be looked up any more -- gone between the two steps. */
static unsigned devfs_dent(const char *dir, char *out, unsigned out_size,
			   unsigned *out_off, const char *name,
			   uint64_t fallback, uint8_t type)
{
	char path[DEVFS_NODE_PATH_MAX];
	struct kstat st;
	uint64_t ino = fallback;

	if (ksnprintf(path, sizeof(path), "%s/%s", dir, name) <
	    (int)sizeof(path)) {
		if (devfs_fd_alias_target(path) >= 0)
			ino = devfs_name_ino(path); /* as lstat of the link */
		else if (devfs_lstat(path, &st) == ST_OK && st.st_ino)
			ino = st.st_ino;
	}
	return devfs_write_dirent64(out, out_size, out_off, name, ino, type);
}

/* devfs_file_t.dir_pos: 0 not started, 1 finished, DEVFS_DIRPOS_REG + i
 * resume a listing of registered nodes at child i. */
#define DEVFS_DIRPOS_REG 0x1000u
/* A /dev/input listing resumed at unit dir_pos - DEVFS_DIRPOS_INPUT. */
#define DEVFS_DIRPOS_INPUT 0x2000u

long devfs_readdir(vfs_file_t *f, void *buf, long bytes)
{
	if (!f || !buf || bytes <= 0)
		return -EINVAL;
	devfs_file_t *df = (devfs_file_t *)f->fs_private;
	if (!df)
		return -EINVAL;
	/* DEVICE_DIR belongs here too: a registered directory (/dev/dri) has
	 * its own listing branch below, but this gate never admitted it, so
	 * readdir answered ENOTDIR and the branch was dead code.  libdrm's
	 * drmGetDevices2() -- the way Mesa enumerates GPUs -- begins with
	 * readdir of /dev/dri, so every EGL display found ZERO devices and
	 * eglInitialize failed, which is why glamor always fell back to
	 * llvmpipe while direct opens of the very same nodes worked. */
	if (df->type != DEVFS_TYPE_DIR && df->type != DEVFS_TYPE_PTS_DIR &&
	    df->type != DEVFS_TYPE_INPUT_DIR && df->type != DEVFS_TYPE_FD_DIR &&
	    df->type != DEVFS_TYPE_SHM_DIR &&
	    df->type != DEVFS_TYPE_DEVICE_DIR) {
		return -ENOTDIR;
	}
	if (df->dir_pos == 1) {
		return 0;
	}

	unsigned out_off = 0;
	const char *ddir = df->type == DEVFS_TYPE_PTS_DIR    ? "/dev/pts" :
			   df->type == DEVFS_TYPE_INPUT_DIR  ? "/dev/input" :
			   df->type == DEVFS_TYPE_FD_DIR     ? "/dev/fd" :
			   df->type == DEVFS_TYPE_SHM_DIR    ? "/dev/shm" :
			   df->type == DEVFS_TYPE_DEVICE_DIR ? df->npath :
							       "/dev";
	/* A /dev listing resumed in the registered nodes. */
	if (df->type == DEVFS_TYPE_DIR && df->dir_pos >= DEVFS_DIRPOS_REG) {
		char nm[DEVFS_NODE_PATH_MAX];
		int dt;
		unsigned i = df->dir_pos - DEVFS_DIRPOS_REG;

		for (; devfs_node_child("/dev", i, nm, sizeof(nm), &dt); i++) {
			if (!devfs_dent(ddir, (char *)buf, (unsigned)bytes,
						  &out_off, nm, 100 + i,
						  (uint8_t)dt)) {
				if (out_off == 0)
					return -EINVAL;
				df->dir_pos = DEVFS_DIRPOS_REG + i;
				return (long)out_off;
			}
		}
		df->dir_pos = 1;
		return (long)out_off;
	}
	if (df->type == DEVFS_TYPE_INPUT_DIR) {
		/* The event nodes of the registered input devices, resumable:
		 * dir_pos holds DEVFS_DIRPOS_INPUT + the next unit to look
		 * at, so a device that comes or goes between two calls moves
		 * nobody else. */
		int u = df->dir_pos >= DEVFS_DIRPOS_INPUT ?
				(int)(df->dir_pos - DEVFS_DIRPOS_INPUT) :
				0;
		char nm[16];

		while ((u = evdev_next_unit(u)) >= 0) {
			ksnprintf(nm, sizeof(nm), "event%d", u);
			if (!devfs_dent(ddir, (char *)buf, (unsigned)bytes,
						  &out_off, nm, 200 + (unsigned)u,
						  2)) {
				if (out_off == 0)
					return -EINVAL;
				df->dir_pos = DEVFS_DIRPOS_INPUT + (unsigned)u;
				return (long)out_off;
			}
			u++;
		}
		df->dir_pos = 1;
		return (long)out_off;
	}
	if (df->type == DEVFS_TYPE_DIR) {
		devfs_dent(ddir, (char *)buf, (unsigned)bytes, &out_off,
				     "tty", 1, 2);
		devfs_dent(ddir, (char *)buf, (unsigned)bytes, &out_off,
				     "console", 2, 2);
		devfs_dent(ddir, (char *)buf, (unsigned)bytes, &out_off,
				     "tty0", 3, 2);
		devfs_dent(ddir, (char *)buf, (unsigned)bytes, &out_off,
				     "ptmx", 4, 2);
		devfs_dent(ddir, (char *)buf, (unsigned)bytes, &out_off,
				     "pts", 5, 4);
		devfs_dent(ddir, (char *)buf, (unsigned)bytes, &out_off,
				     "random", 6, 2);
		devfs_dent(ddir, (char *)buf, (unsigned)bytes, &out_off,
				     "urandom", 7, 2);
		devfs_dent(ddir, (char *)buf, (unsigned)bytes, &out_off,
				     "null", 8, 2);
		devfs_dent(ddir, (char *)buf, (unsigned)bytes, &out_off,
				     "zero", 9, 2);
		devfs_dent(ddir, (char *)buf, (unsigned)bytes, &out_off,
				     "fb0", 10, 2);
		devfs_dent(ddir, (char *)buf, (unsigned)bytes, &out_off,
				     "input", 11, 4);
		/* Descriptor aliases: the /dev/fd directory (DT_DIR) and the
		 * three standard-stream names, which are symlinks to the
		 * descriptor they name (DT_LNK), as on every other Unix. */
		devfs_dent(ddir, (char *)buf, (unsigned)bytes, &out_off,
				     "fd", 12, 4);
		devfs_dent(ddir, (char *)buf, (unsigned)bytes, &out_off,
				     "stdin", 13, 10);
		devfs_dent(ddir, (char *)buf, (unsigned)bytes, &out_off,
				     "stdout", 14, 10);
		devfs_dent(ddir, (char *)buf, (unsigned)bytes, &out_off,
				     "stderr", 15, 10);
		devfs_dent(ddir, (char *)buf, (unsigned)bytes, &out_off,
				     "shm", 16, 4);
		/* Registered nodes directly under /dev, resumable: dir_pos
		 * holds DEVFS_DIRPOS_REG + the index of the next one. */
		{
			char nm[DEVFS_NODE_PATH_MAX];
			int dt;
			unsigned i = 0;

			for (i = 0;
			     devfs_node_child("/dev", i, nm, sizeof(nm), &dt);
			     i++) {
				if (!devfs_dent(ddir, (char *)buf,
							  (unsigned)bytes,
							  &out_off, nm, 100 + i,
							  (uint8_t)dt)) {
					/* the rest in the next call */
					df->dir_pos = DEVFS_DIRPOS_REG + i;
					return (long)out_off;
				}
			}
		}
		df->dir_pos = 1;
		return (long)out_off;
	}
	if (df->type == DEVFS_TYPE_DEVICE_DIR) {
		char nm[DEVFS_NODE_PATH_MAX];
		int dt;
		unsigned i = df->dir_pos >= DEVFS_DIRPOS_REG ?
				     df->dir_pos - DEVFS_DIRPOS_REG :
				     0;

		for (; df->npath[0] && devfs_node_child(df->npath, i, nm,
							 sizeof(nm), &dt);
		     i++) {
			if (!devfs_dent(ddir, (char *)buf, (unsigned)bytes,
						  &out_off, nm, 100 + i,
						  (uint8_t)dt)) {
				if (out_off == 0)
					return -EINVAL;
				df->dir_pos = DEVFS_DIRPOS_REG + i;
				return (long)out_off;
			}
		}
		df->dir_pos = 1;
		return (long)out_off;
	}
	/* /dev/shm: one entry per live shared memory object. */
	if (df->type == DEVFS_TYPE_SHM_DIR) {
		char nm[SHM_NAME_MAX];
		for (unsigned i = 0; shm_enumerate(i, nm, sizeof(nm)); i++)
			devfs_dent(ddir, (char *)buf, (unsigned)bytes,
					     &out_off, nm, 300 + i, 8 /*DT_REG*/);
		df->dir_pos = 1;
		return (long)out_off;
	}
	/* /dev/fd: one entry per descriptor the CALLING task has open. */
	if (df->type == DEVFS_TYPE_FD_DIR) {
		task_t *cur = sched_current();
		unsigned span = cur ? task_fd_span(cur) : 0;

		for (int i = 0; cur && (unsigned)i < span; i++) {
			/* 0/1/2 are always open (they may be console markers
			 * with a NULL slot); the rest need a live entry. */
			if (i > 2 && task_fd_get(cur, (unsigned)i) == NULL)
				continue;
			char name[8];
			int len = 0;
			int n = i;
			if (n == 0) {
				name[len++] = '0';
			} else {
				char tmp[8];
				int t = 0;
				while (n > 0 && t < 7) {
					tmp[t++] = (char)('0' + (n % 10));
					n /= 10;
				}
				while (t > 0)
					name[len++] = tmp[--t];
			}
			name[len] = '\0';
			/* DT_LNK: these entries are symlinks to whatever the
			 * descriptor refers to, the conventional Unix shape.
			 * DT_UNKNOWN forced ls to lstat every one of them. */
			if (!devfs_dent(ddir, (char *)buf, (unsigned)bytes,
						  &out_off, name,
						  (uint64_t)(300 + i), 10))
				break;
		}
		df->dir_pos = 1;
		return (long)out_off;
	}

	for (int i = 0; i < 16; ++i) {
		if (!tty_pty_is_allocated(i))
			continue;
		char name[8];
		int len = 0;
		int n = i;
		if (n == 0) {
			name[len++] = '0';
		} else {
			char tmp[8];
			int t = 0;
			while (n > 0 && t < 7) {
				tmp[t++] = (char)('0' + (n % 10));
				n /= 10;
			}
			while (t > 0) {
				name[len++] = tmp[--t];
			}
		}
		name[len] = '\0';
		if (!devfs_dent(ddir, (char *)buf, (unsigned)bytes,
					  &out_off, name, (uint64_t)(100 + i),
					  2)) {
			break;
		}
	}
	df->dir_pos = 1;
	return (long)out_off;
}

/* The shm layer speaks negative errnos internally; the VFS op contract is in
 * status_t.  The two overlap numerically without meaning the same thing —
 * -ENOENT is -2, which as a status_t is ST_UNSUPPORTED — so a value crossing
 * this boundary untranslated surfaces as a completely unrelated error. */
static int devfs_shm_status(int rc)
{
	switch (rc) {
	case 0:
		return ST_OK;
	case -ENOENT:
		return ST_NOT_FOUND;
	case -EEXIST:
		return ST_EXISTS;
	case -ENOMEM:
		return ST_NOMEM;
	case -EBUSY:
		return ST_BUSY;
	case -EINVAL:
	default:
		return ST_INVALID;
	}
}

static int devfs_truncate(vfs_file_t *f, unsigned long size)
{
	devfs_file_t *df;

	if (!f || f->ops != &g_devfs_ops)
		return ST_INVALID;
	df = (devfs_file_t *)f->fs_private;
	if (!df || df->type != DEVFS_TYPE_SHM || !df->shm)
		return ST_INVALID; /* no other device node has a settable length */
	/* Seals: a sealed memfd cannot change size in the sealed direction. */
	if ((df->shm->seals & F_SEAL_SHRINK) && size < df->shm->size)
		return ST_PERM;
	if ((df->shm->seals & F_SEAL_GROW) && size > df->shm->size)
		return ST_PERM;
	return devfs_shm_status(shm_set_size(df->shm, size));
}

/* memfd_create(2): an anonymous shared memory object behind a descriptor.
 * It is a /dev/shm object in every respect except that it has no name in
 * the namespace -- so ftruncate, fstat, mmap(MAP_SHARED) and descriptor
 * passing all work as they do for shm_open(), unchanged. */
int64_t sys_memfd_create(uint64_t name_ptr, uint64_t flags)
{
	task_t *cur = sched_current();
	char *name = NULL;
	size_t nlen = 0;
	static unsigned g_memfd_seq;

	if (!cur)
		return -EFAULT;
	if (flags & ~(MFD_CLOEXEC | MFD_ALLOW_SEALING | MFD_HUGETLB))
		return -EINVAL;
	if (copy_user_string((const char *)name_ptr, 250, &name, &nlen) < 0)
		return -EFAULT;
	/* Unique internal name, then drop it from the namespace at once:
	 * only the descriptor refers to the object. */
	char iname[SHM_NAME_MAX];
	unsigned seq = __atomic_fetch_add(&g_memfd_seq, 1, __ATOMIC_RELAXED);
	ksnprintf(iname, sizeof(iname), ".memfd.%u.%u", (unsigned)cur->id, seq);
	shm_object_t *obj = shm_create_get(iname, 0600);
	if (!obj) {
		kfree(name);
		return -ENOMEM;
	}
	obj->uid = cur->cred.fsuid;
	obj->gid = cur->cred.fsgid;
	obj->sealable = (flags & MFD_ALLOW_SEALING) != 0;
	obj->seals = obj->sealable ? 0 : F_SEAL_SEAL;
	shm_unlink_name(iname);

	devfs_file_t *df = devfs_alloc_file();
	if (!df) {
		shm_put(obj);
		kfree(name);
		return -ENOMEM;
	}
	df->type = DEVFS_TYPE_SHM;
	df->shm = obj;
	ksnprintf(df->path, sizeof(df->path), "memfd:%s", name);
	kfree(name);
	df->vfs.refcount = 1;
	df->vfs.flags = O_RDWR;
	int fd = fd_install(cur, &df->vfs);
	if (fd < 0) {
		vfs_close(&df->vfs);
		return fd;
	}
	if (flags & MFD_CLOEXEC)
		task_set_fd_flags(cur, (unsigned)fd, FD_CLOEXEC);
	return fd;
}

int devfs_shm_handle(shm_object_t *obj, int flags, vfs_file_t **out)
{
	devfs_file_t *df;

	if (!obj || !out)
		return -EINVAL;
	df = devfs_alloc_file();
	if (!df) {
		shm_put(obj);
		return -ENOMEM;
	}
	df->type = DEVFS_TYPE_SHM;
	df->shm = obj;
	ksnprintf(df->path, sizeof(df->path), "/SYSV%08x (deleted)",
		  (unsigned)obj->ino);
	df->vfs.refcount = 1;
	df->vfs.flags = flags;
	*out = &df->vfs;
	return 0;
}

int devfs_reopen(vfs_file_t *f, int flags, vfs_file_t **out)
{
	devfs_file_t *df = devfs_file_of(f);
	devfs_file_t *nf;
	shm_object_t *o;
	cred_t *c = current_cred();
	int acc = flags & 3; /* the access mode */
	int want = 0;

	if (!df || df->type != DEVFS_TYPE_SHM || !df->shm || !out)
		return ST_NXIO;
	o = df->shm;
	if (!(flags & O_PATH)) {
		if (acc == O_RDONLY || acc == O_RDWR || acc == 3)
			want |= MAY_READ;
		if (acc == O_WRONLY || acc == O_RDWR || acc == 3 ||
		    (flags & O_TRUNC))
			want |= MAY_WRITE;
	}
	if (c && want &&
	    cred_check_access(c, S_IFREG | (o->mode & 0777), o->uid, o->gid,
			      want) != 0)
		return ST_ACCESS;
	nf = devfs_alloc_file();
	if (!nf)
		return ST_NOMEM;
	shm_get(o);
	nf->type = DEVFS_TYPE_SHM;
	nf->shm = o;
	kstrncpy(nf->path, df->path, sizeof(nf->path));
	nf->vfs.refcount = 1;
	nf->vfs.flags = flags;
	if ((flags & O_TRUNC) && (want & MAY_WRITE)) {
		int r = devfs_truncate(&nf->vfs, 0);

		if (r != ST_OK) {
			vfs_close(&nf->vfs);
			return r;
		}
	}
	*out = &nf->vfs;
	return ST_OK;
}

/* fcntl(F_ADD_SEALS / F_GET_SEALS) on a memfd. */
int devfs_shm_seals(vfs_file_t *f, int add, unsigned seals, unsigned *out)
{
	devfs_file_t *df = devfs_file_of(f);

	if (!df || df->type != DEVFS_TYPE_SHM || !df->shm)
		return -EINVAL;
	shm_object_t *o = df->shm;
	if (!add) {
		*out = o->seals;
		return 0;
	}
	if (!o->sealable)
		return -EINVAL;
	if (o->seals & F_SEAL_SEAL)
		return -EPERM;
	if (seals & ~(F_SEAL_SEAL | F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE |
		      F_SEAL_FUTURE_WRITE))
		return -EINVAL;
	o->seals |= seals;
	return 0;
}

/* ---- Directories and symbolic links made by root ---------------------------
 *
 * Volume managers without a device manager daemon arrange /dev themselves:
 * a directory per volume group with a symbolic link per logical volume
 * (/dev/<vg>/<lv> -> /dev/mapper/<vg>-<lv>).  Root may therefore create
 * directories and symbolic links in /dev and in directories made that way
 * or registered by a driver, and remove what it created.  These nodes are
 * ordinary registered nodes whose memory devfs owns (g_user_nodes); every
 * driver-made node stays immune to unlink (EPERM), so a tool that unlinks a
 * name the kernel manages finds out that devfs owns it. */
struct devfs_user_node {
	struct devfs_node node;
	struct devfs_user_node *next;
};

static DEFINE_MUTEX(g_user_mutex); /* g_user_nodes; outside g_nodes_lock */
static struct devfs_user_node *g_user_nodes;

static struct devfs_user_node *devfs_user_find_locked(const char *path)
{
	for (struct devfs_user_node *u = g_user_nodes; u; u = u->next)
		if (kstrcmp(u->node.path, path) == 0)
			return u;
	return NULL;
}

/* Something by that name: a built-in name, a registered node or link. */
static int devfs_name_exists(const char *path)
{
	struct kstat *st = (struct kstat *)kalloc(sizeof(*st));
	int r;

	if (!st)
		return -1;
	r = devfs_lstat(path, st) == ST_OK;
	kfree(st);
	return r;
}

/* A new name in /dev: absolute, below /dev, no empty, "." or ".."
 * components, short enough, its directory /dev itself or a registered
 * directory.  The path is copied to `out' without a trailing slash. */
static int devfs_user_path(const char *path, char *out, size_t cap)
{
	struct devfs_node_snap *sn;
	size_t n = 0, last = 0;
	int ok;

	if (!path || !is_prefix(path, "/dev/"))
		return ST_INVALID;
	while (path[n]) {
		if (n + 1 >= cap)
			return ST_NAMETOOLONG;
		out[n] = path[n];
		n++;
	}
	out[n] = 0;
	while (n > 5 && out[n - 1] == '/')
		out[--n] = 0;
	if (n <= 5)
		return ST_EXISTS; /* /dev itself */
	for (size_t i = 4; i < n; i++) {
		if (out[i] != '/')
			continue;
		const char *c = out + i + 1;
		if (*c == '/' || *c == 0 || (c[0] == '.' && (c[1] == '/' ||
							      c[1] == 0)) ||
		    (c[0] == '.' && c[1] == '.' && (c[2] == '/' || c[2] == 0)))
			return ST_INVALID;
		last = i;
	}
	if (last == 4)
		return ST_OK; /* directly in /dev */
	out[last] = 0;
	sn = (struct devfs_node_snap *)kalloc(sizeof(*sn));
	if (!sn) {
		out[last] = '/';
		return ST_NOMEM;
	}
	ok = devfs_dir_lookup(out, sn) ? 1 :
	     /* a built-in directory (/dev/pts ...) or a device node: not
	      * root's to add names to */
	     devfs_name_exists(out) > 0 ? -1 :
					  0;
	kfree(sn);
	out[last] = '/';
	return ok > 0 ? ST_OK : ok < 0 ? ST_PERM : ST_NOT_FOUND;
}

/* A directory, a link to `target', or (neither) the name of a socket. */
static int devfs_user_create(const char *path, unsigned mode, int is_dir,
			     const char *target)
{
	struct devfs_user_node *u;
	cred_t *c = current_cred();
	int r;

	if (!capable())
		return ST_PERM;
	u = (struct devfs_user_node *)kcalloc(1, sizeof(*u));
	if (!u)
		return ST_NOMEM;
	r = devfs_user_path(path, u->node.path, sizeof(u->node.path));
	if (r != ST_OK) {
		kfree(u);
		return r;
	}
	if (target) {
		size_t tl = kstrlen(target);

		if (!tl) {
			kfree(u);
			return ST_NOT_FOUND;
		}
		if (tl >= sizeof(u->node.link)) {
			kfree(u);
			return ST_NAMETOOLONG;
		}
		mm_memcpy(u->node.link, target, tl + 1);
	}
	u->node.mode = target ? 0777 : (mode & 07777);
	u->node.is_sock = !is_dir && !target;
	u->node.uid = c ? c->fsuid : 0;
	u->node.gid = c ? c->fsgid : 0;
	mutex_lock(&g_user_mutex);
	r = devfs_name_exists(u->node.path);
	if (r) {
		mutex_unlock(&g_user_mutex);
		kfree(u);
		return r > 0 ? ST_EXISTS : ST_NOMEM;
	}
	if (is_dir)
		r = device_register_dir(&u->node);
	else if (target)
		r = device_register_link(&u->node);
	else
		r = device_register(&u->node);
	if (r) {
		mutex_unlock(&g_user_mutex);
		kfree(u);
		return r == -EEXIST ? ST_EXISTS : r == -ENOSPC ? ST_NOSPC :
							       ST_INVALID;
	}
	u->next = g_user_nodes;
	g_user_nodes = u;
	mutex_unlock(&g_user_mutex);
	return ST_OK;
}

static int devfs_vop_mkdir(vfs_mount_t *m, const char *path, unsigned int mode)
{
	(void)m;
	return devfs_user_create(path, mode, 1, NULL);
}

static int devfs_vop_symlink(vfs_mount_t *m, const char *target,
			     const char *linkpath)
{
	(void)m;
	if (!target)
		return ST_INVALID;
	return devfs_user_create(linkpath, 0, 0, target);
}

/* The name of a local socket.  Device nodes are the drivers' to make. */
static int devfs_vop_mknod(vfs_mount_t *m, const char *path, unsigned int mode,
			   uint64_t dev)
{
	(void)m;
	(void)dev;
	if (!S_ISSOCK(mode))
		return ST_UNSUPPORTED;
	return devfs_user_create(path, mode, 0, NULL);
}

/* Does a registered node live below directory `dir'? */
static int devfs_dir_has_children(const char *dir)
{
	char name[2];
	int dtype;

	return devfs_node_child(dir, 0, name, sizeof(name), &dtype);
}

/* Remove a node root made: a link (want_dir 0) or an empty directory. */
static int devfs_user_remove(const char *path, int want_dir)
{
	struct devfs_user_node *u, **pp;
	char *p;
	int r;

	p = (char *)kalloc(DEVFS_NODE_PATH_MAX);
	if (!p)
		return ST_NOMEM;
	r = devfs_user_path(path, p, DEVFS_NODE_PATH_MAX);
	if (r == ST_EXISTS)
		r = want_dir ? ST_BUSY : ST_ISDIR; /* /dev itself */
	if (r != ST_OK && r != ST_NOT_FOUND && r != ST_PERM) {
		kfree(p);
		return r;
	}
	mutex_lock(&g_user_mutex);
	u = devfs_user_find_locked(p);
	if (!u) {
		/* a driver's node, a built-in name, or nothing */
		r = devfs_name_exists(p) > 0 ? ST_PERM : ST_NOT_FOUND;
		goto out;
	}
	if (u->node.is_dir != want_dir) {
		r = want_dir ? ST_NOTDIR : ST_ISDIR;
		goto out;
	}
	if (!capable()) {
		r = ST_PERM;
		goto out;
	}
	if (want_dir && devfs_dir_has_children(p)) {
		r = ST_NOTEMPTY;
		goto out;
	}
	(void)device_unregister(&u->node);
	for (pp = &g_user_nodes; *pp; pp = &(*pp)->next)
		if (*pp == u) {
			*pp = u->next;
			break;
		}
	/* devfs never holds a directory or link node past its registry
	 * lock (no ->open), so the memory may go now */
	WARN_ON(devfs_node_in_use(&u->node));
	kfree(u);
	r = ST_OK;
out:
	mutex_unlock(&g_user_mutex);
	kfree(p);
	return r;
}

static int devfs_vop_rmdir(vfs_mount_t *m, const char *path)
{
	(void)m;
	return devfs_user_remove(path, 1);
}

static int devfs_unlink(const char *path)
{
	const char *nm;

	if (!path)
		return ST_INVALID;
	/* The shared memory namespace has removable names, and root's own
	 * links; every other /dev node is owned by a driver. */
	if (!is_prefix(path, "/dev/shm/"))
		return devfs_user_remove(path, 0);
	nm = path + 9;
	if (!*nm)
		return ST_INVALID;
	for (const char *q = nm; *q; q++)
		if (*q == '/')
			return ST_INVALID;
	return devfs_shm_status(shm_unlink_name(nm));
}

int devfs_close(vfs_file_t *f)
{
	if (!f)
		return ST_INVALID;
	devfs_file_t *df = (devfs_file_t *)f->fs_private;
	if (df) {
		if (df->type == DEVFS_TYPE_PTY_MASTER) {
			WARN_ON(df->pty_id < 0);
			tty_pty_master_close(df->pty_id);
		} else if (df->type == DEVFS_TYPE_PTY_SLAVE) {
			WARN_ON(df->pty_id <
				0); /* PTY slave close with negative pty_id: state corruption */
			tty_pty_slave_close(df->pty_id);
		} else if (df->type == DEVFS_TYPE_EVDEV) {
			/* The handle's queue goes, and with it an exclusive
			 * grab held through THIS handle -- whoever closes it:
			 * a descriptor is not always closed by the task that
			 * opened it, and a grab left in place suppressed every
			 * pointer event from then on. */
			evdev_release(df->evdev_client);
			df->evdev_client = NULL;
		} else if (df->type == DEVFS_TYPE_TTY) {
			/* A display server that dies with the console in
			 * KD_GRAPHICS / K_OFF must not leave it that way. */
			keyboard_console_file_closed(df->kd_token);
		} else if (df->type == DEVFS_TYPE_FB0) {
			/* On the last close, put the console back on screen:
			 * whoever had the framebuffer mapped may have drawn
			 * over it, and with no virtual terminals there is no
			 * other point at which the console would be redrawn
			 * (unless the display is owned -- KD_GRAPHICS or a DRM
			 * master -- whose release repaints instead). */
			fbdev_closed();
		} else if (df->type == DEVFS_TYPE_SHM) {
			/* Drops this handle's reference; an already-unlinked
			 * object releases its pages when the last one goes. */
			shm_put(df->shm);
			df->shm = NULL;
		} else if (df->type == DEVFS_TYPE_DEVICE ||
			   df->type == DEVFS_TYPE_ANON) {
			const struct device_ops *ops = device_file_ops(f);
			if (ops && ops->release)
				ops->release(f);
		}
		kfree(df);
	}
	return ST_OK;
}

/* FIONBIO: the ioctl spelling of fcntl(F_SETFL, O_NONBLOCK).
 *
 * It is a property of the DESCRIPTOR, not of the device behind it, so it is
 * handled here for every device rather than in each driver -- the tty layer
 * does not even receive the vfs_file_t whose flags it would have to change.
 *
 * Not optional: programs pick one spelling or the other by #ifdef and cannot
 * fall back at runtime.  xterm uses this one on its pty master, and without it
 * exits at startup with "Reason: main: ioctl() failed on FIONBIO" -- an error
 * about a call that simply was not implemented. */
#define DEVFS_FIONBIO 0x5421UL

int devfs_ioctl(vfs_file_t *f, unsigned long req, void *argp, task_t *cur)
{
	if (!f || f->ops != &g_devfs_ops)
		return -ENOTTY;
	devfs_file_t *df = (devfs_file_t *)f->fs_private;
	if (!df)
		return -ENOTTY;

	if (req == DEVFS_FIONBIO) {
		int on;

		if (!argp || copy_from_user(&on, argp, sizeof(on)))
			return -EFAULT;
		if (on)
			f->flags |= O_NONBLOCK;
		else
			f->flags &= ~O_NONBLOCK;
		return 0;
	}
	if (df->type == DEVFS_TYPE_DEVICE || df->type == DEVFS_TYPE_ANON) {
		const struct device_ops *ops = device_file_ops(f);
		if (!ops || !ops->ioctl)
			return -ENOTTY;
		return (int)ops->ioctl(f, req, argp, cur);
	}
	if (df->type == DEVFS_TYPE_TTY || df->type == DEVFS_TYPE_PTY_SLAVE) {
		return tty_ioctl_file(df->tty, req, argp, cur, df->kd_token);
	}
	if (df->type == DEVFS_TYPE_PTY_MASTER) {
		WARN_ON(df->pty_id <
			0); /* PTY master ioctl with negative pty_id: state corruption */
		if (req == TIOCGPTN && argp) {
			smap_disable();
			*(int *)argp = df->pty_id;
			smap_enable();
			return 0;
		}
		/* Forward all other ioctls to the slave tty (TIOCSWINSZ, TIOCGWINSZ,
         * TCGETS, TCSETS, TIOCGPGRP, TIOCSPGRP …).  tmux calls
         * ioctl(ptm_fd, TIOCSWINSZ, &ws) to resize each pane after a split;
         * without this the ioctl returns ENOTTY and the server exits. */
		tty_t *slave = tty_get_pty_slave(df->pty_id);
		/* tcflush() names the queues as the caller sees them: the
		 * master's input is the slave's output and the other way
		 * round. */
		if (slave && req == TCFLSH) {
			unsigned long sel = (unsigned long)argp;

			if (sel == TCIFLUSH)
				argp = (void *)(unsigned long)TCOFLUSH;
			else if (sel == TCOFLUSH)
				argp = (void *)(unsigned long)TCIFLUSH;
		}
		if (slave)
			return tty_ioctl(slave, req, argp, cur);
	}
	if (df->type == DEVFS_TYPE_FB0) {
		return fbdev_ioctl(req, argp, cur);
	}
	if (df->type == DEVFS_TYPE_EVDEV) {
		return evdev_ioctl(df->evdev_client, req, argp);
	}
	return -ENOTTY;
}

/* The event queue of an evdev handle, or NULL (poll dispatch helper). */
struct evdev_client *devfs_evdev_client(vfs_file_t *f)
{
	if (!f || f->ops != &g_devfs_ops)
		return NULL;
	devfs_file_t *df = (devfs_file_t *)f->fs_private;
	if (!df || df->type != DEVFS_TYPE_EVDEV)
		return NULL;
	return df->evdev_client;
}

static int devfs_fstat_file(devfs_file_t *df, vfs_file_t *f,
			    struct kstat *st);

/* The name a directory handle of `type' is open on, for its inode number. */
static const char *devfs_dir_name(const devfs_file_t *df)
{
	switch (df->type) {
	case DEVFS_TYPE_PTS_DIR:
		return "/dev/pts";
	case DEVFS_TYPE_INPUT_DIR:
		return "/dev/input";
	case DEVFS_TYPE_FD_DIR:
		return "/dev/fd";
	case DEVFS_TYPE_SHM_DIR:
		return "/dev/shm";
	case DEVFS_TYPE_DEVICE_DIR:
		return df->npath[0] ? df->npath : "/dev";
	default:
		return "/dev";
	}
}

/* fstat() of a devfs handle: what stat() of its name reports, device and
 * inode number included.  An anonymous file is on no filesystem: it reports
 * the anonymous files' device and an inode number of its own. */
int devfs_fstat(vfs_file_t *f, struct kstat *st)
{
	if (!f || f->ops != &g_devfs_ops || !st)
		return -EINVAL;
	devfs_file_t *df = (devfs_file_t *)f->fs_private;
	if (!df)
		return -EINVAL;
	int r = devfs_fstat_file(df, f, st);

	if (r != 0)
		return r;
	if (df->type == DEVFS_TYPE_ANON) {
		st->st_dev = VFS_DEV_ANON_FILES;
		st->st_ino = DEVFS_INO_ANON | (df->anon_ino & DEVFS_INO_LOW_MASK);
		return 0;
	}
	st->st_dev = vfs_devfs_dev();
	devfs_set_ino(st, devfs_dir_name(df));
	return 0;
}

static int devfs_fstat_file(devfs_file_t *df, vfs_file_t *f,
			    struct kstat *st)
{
	uint32_t perm, uid = 0, gid = 0, rmaj, rmin;

	/* Shared memory objects are not devices: they have an owner, a mode and
	 * a length of their own, and fstat() is how a caller learns the size
	 * after ftruncate() -- which is exactly what mmap sizing depends on.
	 * Handled before the device table because none of it applies. */
	if (df->type == DEVFS_TYPE_SHM && df->shm) {
		uint64_t now = timer_get_epoch(); /* real wall-clock seconds */
		mm_memset(st, 0, sizeof(*st));
		st->st_mode = S_IFREG | (df->shm->mode & 0777);
		st->st_uid = df->shm->uid;
		st->st_gid = df->shm->gid;
		st->st_ino = df->shm->ino;
		st->st_nlink = 1;
		st->st_size = (long)df->shm->size;
		st->st_blksize = 4096;
		st->st_blocks = (long)(df->shm->npages * 8);
		st->st_atime = now;
		st->st_mtime = now;
		st->st_ctime = now;
		return ST_OK;
	}

	if (df->type == DEVFS_TYPE_DEVICE && df->node) {
		const struct device_ops *ops = df->dops;
		mm_memset(st, 0, sizeof(*st));
		st->st_mode = (df->n_is_blk ? S_IFBLK : S_IFCHR) |
			      (df->n_mode & 07777);
		st->st_uid = df->n_uid;
		st->st_gid = df->n_gid;
		st->st_rdev = kdev_encode(df->n_major, df->n_minor);
		st->st_nlink = 1;
		st->st_blksize = 4096;
		st->st_atime = devfs_node_time(df->n_ctime);
		st->st_mtime = st->st_atime;
		st->st_ctime = st->st_atime;
		if (ops && ops->fstat)
			return ops->fstat(f, st);
		return 0;
	}
	if (df->type == DEVFS_TYPE_ANON) {
		/* An anonymous file: no device number, a regular-file-ish
		 * mode so callers that require S_ISCHR know it is not a
		 * device node, and whatever size the object reports. */
		const struct device_ops *ops = df->aops;
		mm_memset(st, 0, sizeof(*st));
		st->st_mode = S_IFREG | 0600;
		st->st_nlink = 1;
		st->st_blksize = 4096;
		if (ops && ops->fstat)
			return ops->fstat(f, st);
		return 0;
	}
	if (df->type == DEVFS_TYPE_DEVICE_DIR) {
		st->st_mode = S_IFDIR | 0755;
		st->st_nlink = 1;
		st->st_size = 0;
		return 0;
	}

	switch (df->type) {
	case DEVFS_TYPE_TTY:
		/* The identity of the name it was opened under, as
		 * devfs_stat() gives it: /dev/console 5:1, /dev/tty0 4:0,
		 * /dev/tty 5:0.  All three were 5:0, so a descriptor on the
		 * console did not match stat("/dev/console") and ttyname()
		 * could not name it. */
		if (is_path(df->path, "/dev/console"))
			perm = 0620, gid = DEVFS_GID_TTY, rmaj = 5, rmin = 1;
		else if (is_path(df->path, "/dev/tty0"))
			perm = 0620, gid = DEVFS_GID_TTY, rmaj = 4, rmin = 0;
		else
			perm = 0666, gid = DEVFS_GID_TTY, rmaj = 5, rmin = 0;
		break;
	case DEVFS_TYPE_PTY_MASTER:
		perm = 0666, gid = DEVFS_GID_TTY, rmaj = 5, rmin = 2;
		break;
	case DEVFS_TYPE_PTY_SLAVE: /* 0620 owner:tty -- see devfs_stat() */
		perm = 0620, gid = DEVFS_GID_TTY, rmaj = 136;
		uid = tty_pty_owner_uid(df->pty_id);
		rmin = (uint32_t)df->pty_id;
		break;
	case DEVFS_TYPE_RANDOM:
		perm = 0666, rmaj = 1, rmin = 8;
		break;
	case DEVFS_TYPE_URANDOM:
		perm = 0666, rmaj = 1, rmin = 9;
		break;
	case DEVFS_TYPE_NULL:
		perm = 0666, rmaj = 1, rmin = 3;
		break;
	case DEVFS_TYPE_ZERO:
		perm = 0666, rmaj = 1, rmin = 5;
		break;
	case DEVFS_TYPE_FB0:
		perm = 0660, gid = DEVFS_GID_VIDEO, rmaj = 29, rmin = 0;
		break;
	case DEVFS_TYPE_EVDEV:
		perm = 0660, gid = DEVFS_GID_INPUT, rmaj = EVDEV_MAJOR;
		rmin = EVDEV_MINOR_BASE + (uint32_t)df->evdev_id;
		break;
	/* The directory handles (/dev, /dev/pts, /dev/input, /dev/fd) are not
	 * character devices; without these cases fstat() fell through to the
	 * caller's "unknown - call it a regular file" default, so an open
	 * directory descriptor listed as -rw-r--r--. */
	case DEVFS_TYPE_DIR:
	case DEVFS_TYPE_PTS_DIR:
	case DEVFS_TYPE_INPUT_DIR:
	case DEVFS_TYPE_FD_DIR:
		st->st_mode = S_IFDIR | 0755;
		st->st_nlink = 1;
		st->st_size = 0;
		return 0;
	case DEVFS_TYPE_SHM_DIR:
		/* World-writable and sticky, like /tmp: any user may create an
		 * object, but only its owner may remove it. */
		st->st_mode = S_IFDIR | 01777;
		st->st_nlink = 1;
		st->st_size = 0;
		return 0;
	case DEVFS_TYPE_SHM:
		/* A shared memory object is a regular file as far as callers
		 * are concerned — ftruncate sets its length and fstat reports
		 * it, which is exactly how a client learns how much was
		 * shared with it. */
		if (!df->shm)
			return -EINVAL;
		st->st_mode = S_IFREG | (df->shm->mode & 0777);
		st->st_uid = df->shm->uid;
		st->st_gid = df->shm->gid;
		st->st_ino = df->shm->ino;
		st->st_nlink = 1;
		st->st_size = (long)df->shm->size;
		st->st_blksize = 4096;
		st->st_blocks = (long)(df->shm->npages * 8);
		return 0;
	default:
		return -EINVAL;
	}
	st->st_mode = S_IFCHR | perm;
	st->st_uid = uid;
	st->st_gid = gid;
	st->st_rdev = kdev_encode(rmaj, rmin);
	st->st_nlink = 1;
	st->st_size = 0;
	return 0;
}

/* Framebuffer-device test for the mmap path: /dev/fb0 handles map the
 * framebuffer BAR rather than file contents. */
int devfs_is_fb0(vfs_file_t *f)
{
	if (!f || f->ops != &g_devfs_ops)
		return 0;
	devfs_file_t *df = (devfs_file_t *)f->fs_private;
	return df && df->type == DEVFS_TYPE_FB0;
}

int devfs_is_zero(vfs_file_t *f)
{
	if (!f || f->ops != &g_devfs_ops)
		return 0;
	devfs_file_t *df = (devfs_file_t *)f->fs_private;
	return df && df->type == DEVFS_TYPE_ZERO;
}

/* The shared memory object behind a handle, or NULL.  mmap() uses this to map
 * the object's own physical pages rather than allocating fresh ones — which is
 * the entire point: two unrelated processes must end up looking at the same
 * memory. */
shm_object_t *devfs_shm_object(vfs_file_t *f)
{
	if (!f || f->ops != &g_devfs_ops)
		return NULL;
	devfs_file_t *df = (devfs_file_t *)f->fs_private;
	if (!df || df->type != DEVFS_TYPE_SHM)
		return NULL;
	return df->shm;
}

tty_t *devfs_get_tty(vfs_file_t *f)
{
	if (!f || f->ops != &g_devfs_ops)
		return NULL;
	devfs_file_t *df = (devfs_file_t *)f->fs_private;
	if (!df)
		return NULL;
	if (df->type == DEVFS_TYPE_TTY || df->type == DEVFS_TYPE_PTY_SLAVE) {
		return df->tty;
	}
	return NULL;
}

/* Returns the pty master id for a /dev/ptmx-opened vfs_file_t,
 * or -1 if the file is not a pty master. */
int devfs_get_pty_master_id(vfs_file_t *f)
{
	if (!f || f->ops != &g_devfs_ops)
		return -1;
	devfs_file_t *df = (devfs_file_t *)f->fs_private;
	if (!df || df->type != DEVFS_TYPE_PTY_MASTER)
		return -1;
	return df->pty_id;
}

int devfs_is_devfile(vfs_file_t *f)
{
	return (f && f->ops == &g_devfs_ops);
}

/* ---- Registered links and block devices: the VFS operations ------------- */

/* lstat(): a registered link is reported as itself. */
static int devfs_lstat(const char *path, struct kstat *st)
{
	char target[DEVFS_LINK_MAX];
	int len;

	if (!path || !st)
		return ST_INVALID;
	len = devfs_link_target(path, target, sizeof(target));
	if (len < 0)
		return devfs_stat(path, st);
	mm_memset(st, 0, sizeof(*st));
	st->st_mode = S_IFLNK | 0777;
	st->st_nlink = 1;
	st->st_ino = devfs_name_ino(path);
	st->st_size = (uint64_t)len;
	st->st_blksize = 4096;
	{
		struct devfs_node_snap *sn =
			(struct devfs_node_snap *)kalloc(sizeof(*sn));
		uint64_t t = devfs_node_time(
			(sn && devfs_node_get(path, sn, 0)) ? sn->ctime : 0);
		if (sn)
			kfree(sn);
		st->st_atime = t;
		st->st_mtime = t;
		st->st_ctime = t;
	}
	return ST_OK;
}

static int devfs_readlink(const char *path, char *buf, unsigned long bufsz)
{
	char target[DEVFS_LINK_MAX];
	int len;

	if (!path || !buf)
		return ST_INVALID;
	len = devfs_link_target(path, target, sizeof(target));
	if (len < 0)
		return ST_INVALID; /* not a symlink */
	if ((unsigned long)len > bufsz)
		len = (int)bufsz;
	for (int i = 0; i < len; i++)
		buf[i] = target[i];
	return len;
}

static int devfs_fsync(vfs_file_t *f)
{
	devfs_file_t *df = devfs_file_of(f);
	const struct device_ops *ops;

	if (!df)
		return -EINVAL;
	ops = device_file_ops(f);
	if (ops && ops->fsync)
		return ops->fsync(f);
	return 0;
}

int devfs_file_is_blk(vfs_file_t *f)
{
	devfs_file_t *df = devfs_file_of(f);

	return df && df->type == DEVFS_TYPE_DEVICE && df->node &&
	       df->n_is_blk;
}

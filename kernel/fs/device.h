// LikeOS -- character devices with driver-supplied operations.
//
// The original device nodes (ttys, /dev/fb0, /dev/input/event*, /dev/shm)
// are wired into devfs by name, with their ioctl, mmap and poll behaviour
// dispatched from type switches in the syscall layer.  That does not scale
// to a driver that brings its own node -- a GPU with two device files, a
// dozen ioctls, buffers to map and events to poll -- so this is the
// generic form: a driver REGISTERS a node with a table of operations, and
// devfs, mmap() and poll() call the table.
//
// The same table also backs ANONYMOUS device files: a file that has no
// name in /dev and exists only as a descriptor -- an exported buffer, a
// fence, an event counter, a timer.  Because it is an ordinary vfs_file_t
// from the descriptor layer's point of view, dup(), fork(), exec(),
// close() refcounting, fstat(), poll() and descriptor passing over AF_UNIX
// all work on it with no special cases.
//
// Block device nodes (S_IFBLK) and symbolic links (the /dev/disk/by-*
// names) are registered nodes as well; see is_blk and is_link below.
//
// Copyright (C) 2026 The LikeOS Project

#ifndef KERNEL_DEV_DEVICE_H
#define KERNEL_DEV_DEVICE_H

#include <kernel/uapi/types.h>
#include <kernel/fs/vfs.h>

struct task;
struct poll_table;
struct kstat;
struct devfs_node;

/* Group owners for device nodes.  The numbers must match /etc/group on the
 * root filesystem (res/etc/group).  They live here rather than next to each
 * user so devfs's built-in nodes and a driver's registered ones cannot drift
 * apart -- the DRM driver used to carry its own copy of DEVFS_GID_VIDEO. */
#define DEVFS_GID_TTY 5
/* Sound devices (/dev/audioN, /dev/dsp, /dev/mixer). */
#define DEVFS_GID_AUDIO 29
#define DEVFS_GID_VIDEO 44
#define DEVFS_GID_INPUT 104
/* Render nodes are a separate group from `video' by de-facto Unix convention:
 * membership grants the use of the GPU for computation and off-screen
 * rendering, but not access to a display's scanout -- which is what makes it
 * safe to give to an ordinary account. */
#define DEVFS_GID_RENDER 108

/* Describes what a driver's ->mmap wants mapped.  The driver fills it in;
 * the memory manager builds the page tables from it.  Pages named here are
 * OWNED BY THE DRIVER'S OBJECT: they are never handed to the physical
 * allocator by the address space, and fork shares rather than copies them.
 * The object is pinned for the life of the mapping through get/put. */
struct mm_dirty_ops;
struct device_mmap {
	/* In: what the caller asked for. */
	uint64_t offset; /* page-aligned file offset */
	uint64_t length; /* page-aligned */
	uint64_t prot; /* PROT_* */
	uint64_t flags; /* MAP_* */
	/* Out: the pages.  page_phys returns the physical address of page
	 * `index' of the mapping (index 0 = `offset'), or 0 for "no such
	 * page" which fails the mmap. */
	uint64_t (*page_phys)(void *obj, uint64_t index);
	void *obj;
	void (*get)(void *obj); /* one more mapping references obj */
	void (*put)(void *obj); /* a mapping went away */
	/* Extra PTE bits: PAGE_WRITE_THROUGH / PAGE_CACHE_DISABLE for device
	 * memory that must not be cached normally.  0 for ordinary RAM. */
	uint64_t pte_extra;
	/* Dirty tracking for the mapping, when the driver wants the
	 * processor's writes through it watched: stored on every region
	 * record made of the mapping and consulted by the write-fault and
	 * unmap paths.  NULL for the ordinary case.  See mm_dirty_ops. */
	const struct mm_dirty_ops *dirty_ops;
	/* A lazy mapping: no entry is made at mmap time; each page is asked
	 * for at its first touch through `fault' (the physical page, or 0 to
	 * fail the access).  For a driver that has to set something up on the
	 * device before the pages can be reached -- a graphics aperture whose
	 * pages exist only while the object is bound behind it. */
	int lazy;
	uint64_t (*fault)(void *obj, uint64_t index);
};

/* Every operation is optional; a NULL slot answers the conventional way
 * (read/write: -EINVAL, ioctl: -ENOTTY, mmap: -ENODEV, poll: always
 * ready, seek: -ESPIPE). */
struct device_ops {
	/* A descriptor is being opened on the node.  `file' is the new
	 * handle; set device_file_priv(file, ...) for per-open state.  The
	 * caller's credentials have already been checked against the node's
	 * mode.  Not called for anonymous files. */
	int (*open)(struct devfs_node *node, vfs_file_t *file, int flags,
		    struct task *cur);
	/* The last reference to the handle is gone. */
	void (*release)(vfs_file_t *file);
	long (*read)(vfs_file_t *file, void *buf, long bytes, int nonblock);
	long (*write)(vfs_file_t *file, const void *buf, long bytes,
		      int nonblock);
	long (*seek)(vfs_file_t *file, long offset, int whence);
	/* `argp' is the raw user pointer; the driver validates and copies. */
	long (*ioctl)(vfs_file_t *file, unsigned long req, void *argp,
		      struct task *cur);
	/* Fill `m' (offset/length/prot/flags are already set) or return a
	 * negative errno. */
	int (*mmap)(vfs_file_t *file, struct device_mmap *m);
	/* Register on the file's wait queue(s) with poll_wait(pt, file, wq)
	 * and return the ready POLL* bits. */
	short (*poll)(vfs_file_t *file, short events, struct poll_table *pt);
	/* Optional: refine the fstat answer (size, times) after the node's
	 * identity has been filled in. */
	int (*fstat)(vfs_file_t *file, struct kstat *st);
	/* fsync(2) on the handle: a block device node flushes the drive's
	 * write cache.  NULL: fsync succeeds without doing anything.
	 * Returns 0 or a negative errno. */
	int (*fsync)(vfs_file_t *file);
	/* Optional: read/write at an explicit byte offset without touching
	 * the handle's position (pread/pwrite on a block device node).  Many
	 * threads may call them on one handle at once; they must not
	 * serialise on it.  Return bytes moved or a negative errno. */
	long (*pread)(vfs_file_t *file, void *buf, long bytes, long off);
	long (*pwrite)(vfs_file_t *file, const void *buf, long bytes,
		       long off);
};

/* Longest path of a registered node: room for the /dev/disk/by-id names
 * of a disk ("/dev/disk/by-id/ata-<40-char model>_<20-char serial>-part15")
 * the escaped filesystem labels of /dev/disk/by-label, and the NVMe
 * fallback identity ("/dev/disk/by-id/nvme-nvme.<vid>-<serial hex>-<model
 * hex>-<nsid>-part15", up to about 170 characters). */
#define DEVFS_NODE_PATH_MAX 256
/* Longest target of a registered symbolic link. */
#define DEVFS_LINK_MAX 256

/* A registered node under /dev. */
struct devfs_node {
	char path[DEVFS_NODE_PATH_MAX]; /* full path, "/dev/dri/card0" */
	uint32_t mode; /* permission bits; the type is S_IFCHR unless is_blk
			* or is_link says otherwise */
	uint32_t uid, gid;
	uint32_t major, minor; /* st_rdev */
	const struct device_ops *ops;
	void *priv; /* driver's node context */
	int is_dir; /* a directory (ops unused) */
	/* Read and write for the user logged in on the console as well, the
	 * seat's user, while that login lasts -- in addition to the mode
	 * bits, never instead of them.  For a node meant for the person at
	 * the machine (the GPU's render node), which an ordinary account
	 * elsewhere -- over the network -- must not get.
	 * DEVFS_UACCESS_USER goes by the user alone; DEVFS_UACCESS_LOGIN
	 * only to the processes of the login at the console itself, not to
	 * the same user's login over the network (the microphone). */
	int uaccess;
#define DEVFS_UACCESS_USER 1
#define DEVFS_UACCESS_LOGIN 2
	int registered;
	/* When the node appeared, in epoch seconds: what stat() reports as
	 * its access, modification and change times.  Set at registration. */
	uint64_t ctime;
	/* A block device node: stat() reports S_IFBLK (with major:minor in
	 * st_rdev) instead of S_IFCHR.  Its operations are those of any
	 * registered node. */
	int is_blk;
	/* A symbolic link (registered with device_register_link()): `link'
	 * is its target, absolute or relative to the link's directory, and
	 * must stay inside /dev.  open() and stat() follow it, lstat() and
	 * readlink() report it, a listing shows it as DT_LNK.  ops unused. */
	int is_link;
	char link[DEVFS_LINK_MAX];
	/* The name of a local socket (/dev/log), made by bind().  ops
	 * unused; it cannot be opened. */
	int is_sock;
};

/* Register / unregister.  A path whose parent directory is not one of the
 * built-in ones must have been registered as a directory first.
 *
 * Lifetime: the node's memory is the driver's.  devfs copies what it needs
 * of a node while its registry lock is held and never reads the node again;
 * the only use after that is the node pointer handed to the driver's
 * ->open (and device_file_node()).  Between finding a node and its ->open
 * returning, an open is IN FLIGHT on it.  device_unregister() takes the
 * node out of /dev and returns without waiting for those (the ->open may
 * need a lock the caller holds); the driver frees the node's memory only
 * when devfs_node_in_use() is 0 -- and, for handles it opened, not before
 * their ->release, as always. */
int device_register(struct devfs_node *node);
int device_unregister(struct devfs_node *node);
/* Opens in flight on `node' (found, ->open not yet returned).  Any context
 * that may take a spinlock. */
unsigned devfs_node_in_use(const struct devfs_node *node);
int device_register_dir(struct devfs_node *node);
/* Register a symbolic link node (path and link filled in). */
int device_register_link(struct devfs_node *node);
/* Is this handle open on a block device node?  (For the read/write path:
 * a block device has a position, so pread/pwrite apply to it.) */
int devfs_file_is_blk(vfs_file_t *f);

/* Per-open private state. */
void *device_file_priv(vfs_file_t *file);
void device_file_set_priv(vfs_file_t *file, void *priv);
/* The node an open handle belongs to (NULL for an anonymous file). */
struct devfs_node *device_file_node(vfs_file_t *file);
/* The operations behind a handle, or NULL if it is not one of ours. */
const struct device_ops *device_file_ops(vfs_file_t *file);

/* Create an anonymous device file: no name, just a handle whose
 * behaviour is `ops' with `priv' as its per-open state.  `name' is what
 * /dev/fd/N reports and what shows in a listing ("anon_inode:[eventfd]").
 * Returns the file (refcount 1) or NULL.  The caller installs it with
 * fd_install(). */
vfs_file_t *device_anon_file(const struct device_ops *ops, void *priv,
			     const char *name, int flags);

/* For drivers' ->poll: register the calling task on `h', owned by `file',
 * so a later poll_notify_wq(h) wakes the poller.  (kernel/net/poll.c) */
struct wait_queue_head;
void poll_wait(struct poll_table *pt, void *owner, struct wait_queue_head *h);
void poll_notify_wq(struct wait_queue_head *h);

#endif

// LikeOS -- the stat family, readlink, statfs and utimensat.
//
// Copyright (C) 2026 The LikeOS Project

#include <kernel/ke/sched.h>
#include <kernel/ke/syscall.h>
#include <kernel/mm/memory.h>
#include <kernel/ke/pipe.h>
#include <kernel/fs/devfs.h>
#include <kernel/fs/icache.h>
#include <kernel/net/net.h>
#include <kernel/ke/uaccess.h>
#include <kernel/ke/syscalls.h>
#include <kernel/fs/file.h>
#include <kernel/fs/namei.h>
#include <kernel/fs/pathbuf.h>
#include <kernel/ke/task_path.h>

/* The inode number fstat() reports for a socket or a pipe end, which have no
 * filesystem: a socket's comes from its own id (UNIX sockets count up from 1,
 * IP sockets take their table index in a range of their own), a pipe's is
 * unique among the pipes made since boot.  /proc/<pid>/fd names them by the
 * same number.  0 for anything else. */
uint64_t vfs_special_file_ino(vfs_file_t *file)
{
	if (IS_SOCKET_FD(file))
		return (1ULL << 48) | (uint64_t)SOCKET_FD_IDX(file);
	if (IS_EPOLL_FD(file))
		return 0;
	if (unix_sock_is(file))
		return (unsigned long)((unix_socket_t *)file)->id;
	if (pipe_is_end(file))
		return ((pipe_end_t *)file)->pipe->ino;
	return 0;
}

/* The text a /dev/fd/N symlink resolves to.  A descriptor carries no pathname
 * here, so anything that is not a named file gets the conventional
 * "kind:[id]" form and a regular file is identified by inode.  Returns the
 * length written (never NUL-terminated in the caller's count), or -EBADF. */
static int fd_link_target(task_t *cur, int fd, char *out, size_t cap)
{
	if (fd < 0 || fd >= TASK_MAX_FDS)
		return -EBADF;
	if (cap < 2)
		return -EINVAL;
	/* Held: the arms below read the socket's id, ask devfs for the path it
	 * was opened under, and fstat it -- all dereferences. */
	vfs_file_t *entry = fdget(cur, fd);
	uint64_t marker = (uint64_t)entry;
	int n;
	/* 0/1/2 with an empty slot (and the explicit console markers dup'ed
	 * from them) are the caller's terminal. */
	if (!entry) {
		if (!task_fd_is_console(cur, fd))
			return -EBADF;
		n = ksnprintf(out, cap, "/dev/tty");
	} else if (marker >= 1 && marker <= 3) {
		n = ksnprintf(out, cap, "/dev/tty");
	} else if (IS_SOCKET_FD(entry)) {
		n = ksnprintf(out, cap, "socket:[%d]", SOCKET_FD_IDX(entry));
	} else if (unix_sock_is(entry)) {
		/* The socket's own small id, never its address: this string is
		 * handed to userspace, and the descriptor now holds a kernel
		 * pointer. */
		n = ksnprintf(out, cap, "socket:[%d]",
			      (int)((unix_socket_t *)entry)->id);
	} else if (IS_EPOLL_FD(entry)) {
		n = ksnprintf(out, cap, "anon_inode:[eventpoll]");
	} else if (pipe_is_end(entry)) {
		n = ksnprintf(out, cap, "pipe:[%d]", fd);
	} else {
		/* A device node reports the /dev path it was opened under —
		 * the handle's own type is not enough (/dev/tty, /dev/console
		 * and /dev/tty0 share one type), which is why this used to
		 * answer a bare "/dev" for every one of them. */
		n = devfs_fpath(entry, out, cap);
		if (n < 0) {
			struct kstat st;
			mm_memset(&st, 0, sizeof(st));
			if (vfs_fstat(entry, &st) == ST_OK)
				n = ksnprintf(out, cap, "file:[%lu]",
					      (unsigned long)st.st_ino);
			else
				n = ksnprintf(out, cap, "file:[0]");
		}
	}
	/* ksnprintf reports what the format WOULD have produced; clamp to what
	 * actually fits so the length never overruns the caller's buffer. */
	if (n < 0)
		n = 0;
	if ((size_t)n > cap - 1)
		n = (int)cap - 1;
	if (entry)
		fdput(entry);
	return n;
}

static int64_t sys_stat_common(const char *path, uint64_t stat_buf,
			       int validate_path)
{
	if (!path || !validate_user_ptr(stat_buf, sizeof(struct kstat))) {
		return -EFAULT;
	}
	if (validate_path && !validate_user_ptr((uint64_t)path, 1)) {
		return -EFAULT;
	}
	/* /dev/fd/N (and /dev/stdin|stdout|stderr) describe an open descriptor
	 * of the CALLER, so stat'ing one means fstat'ing that descriptor -
	 * programs handed such a path (process substitution) expect it to
	 * stat like the underlying object, not to be missing. */
	int devfd = devfs_fd_alias_target(path);
	if (devfd >= 0)
		return sys_fstat((uint64_t)devfd, stat_buf);
	// Security: Zero the struct to prevent leaking uninitialized kernel stack data
	struct kstat st;
	mm_memset(&st, 0, sizeof(st));
	/* vfs_stat runs the ancestor search itself, BEFORE resolving the target,
     * so an unsearchable prefix still yields EACCES (not ENOENT). */
	int ret = vfs_stat(path, &st);
	if (ret != ST_OK) {
		if (ret == ST_NOT_FOUND)
			return -ENOENT;
		if (ret == ST_IO)
			return -EIO; /* corrupt metadata, not absent */
		if (ret == ST_ACCESS || ret == ST_PERM || ret == ST_LOOP ||
		    ret == ST_NAMETOOLONG)
			return vfs_status_to_errno(ret);
		return -EINVAL;
	}
	// Security: Use SMAP-aware copy to user
	if (copy_to_user((void *)stat_buf, &st, sizeof(st)) != 0) {
		return -EFAULT;
	}
	return 0;
}

int64_t sys_stat(uint64_t pathname, uint64_t stat_buf)
{
	task_t *cur = sched_current();
	if (!cur)
		return -EFAULT;
	if (!validate_user_ptr(pathname, 1))
		return -EFAULT;

	// Copy user path to kernel buffer first
	char *kpath, *full = NULL;
	int64_t ret = user_path_get(pathname, &kpath);
	if (ret != 0)
		return ret;

	if (kpath[0] == '/' && task_in_chroot(cur) == '\0') {
		ret = sys_stat_common(kpath, stat_buf, 0);
		goto out;
	}
	full = pathbuf_get();
	if (!full) {
		ret = -ENOMEM;
		goto out;
	}
	ret = build_at_path(cur, AT_FDCWD, kpath, full, PATHBUF_SIZE);
	if (ret == 0)
		ret = sys_stat_common(full, stat_buf, 0);
out:
	pathbuf_put(full);
	pathbuf_put(kpath);
	return ret;
}

static int64_t lstat_kpath(task_t *cur, const char *p, uint64_t stat_buf);

int64_t sys_lstat(uint64_t pathname, uint64_t stat_buf)
{
	task_t *cur = sched_current();
	if (!cur)
		return -EFAULT;
	if (!validate_user_ptr(pathname, 1))
		return -EFAULT;

	// Copy user path to kernel buffer first
	char *kpath, *full = NULL;
	int64_t ret = user_path_get(pathname, &kpath);
	if (ret != 0)
		return ret;

	const char *p = kpath;
	if (kpath[0] != '/' || task_in_chroot(cur)) {
		full = pathbuf_get();
		if (!full) {
			ret = -ENOMEM;
			goto out;
		}
		ret = build_at_path(cur, AT_FDCWD, kpath, full, PATHBUF_SIZE);
		if (ret != 0)
			goto out;
		p = full;
	}
	ret = lstat_kpath(cur, p, stat_buf);
out:
	pathbuf_put(full);
	pathbuf_put(kpath);
	return ret;
}

/* lstat() of a resolved path. */
static int64_t lstat_kpath(task_t *cur, const char *p, uint64_t stat_buf)
{
	/* lstat must NOT follow a final symlink.  vfs_lstat dispatches to the
     * filesystem's no-follow stat; on a filesystem without symlinks it
     * transparently falls back to plain stat.  vfs_lstat runs the ancestor
     * search itself (before existence is revealed). */
	if (!validate_user_ptr(stat_buf, sizeof(struct kstat)))
		return -EFAULT;
	/* /dev/fd/N, /dev/stdin, /dev/stdout, /dev/stderr are SYMLINKS, as on
	 * every other Unix, and lstat reports the link itself rather than what
	 * it points at.  Reporting the target's type here instead made `ls -l
	 * /dev/fd` describe the descriptor a caller happened to hold — listing
	 * the directory made ls's own directory handle show up as a
	 * subdirectory of /dev/fd, which is nonsense.  stat() (sys_stat_common)
	 * still follows through to the descriptor. */
	int devfd = devfs_fd_alias_target(p);
	if (devfd >= 0) {
		char target[64];
		int tlen = fd_link_target(cur, devfd, target, sizeof(target));
		if (tlen < 0)
			return tlen;
		struct kstat lst;
		mm_memset(&lst, 0, sizeof(lst));
		lst.st_mode = S_IFLNK | 0777;
		lst.st_nlink = 1;
		lst.st_size = tlen;
		lst.st_blksize = 4096;
		devfs_stat_ids(&lst, p);
		if (copy_to_user((void *)stat_buf, &lst, sizeof(lst)) != 0)
			return -EFAULT;
		return 0;
	}
	struct kstat st;
	mm_memset(&st, 0, sizeof(st));
	int r = vfs_lstat(p, &st);
	if (r != ST_OK) {
		if (r == ST_ACCESS || r == ST_PERM || r == ST_LOOP ||
		    r == ST_NAMETOOLONG)
			return vfs_status_to_errno(r);
		return (r == ST_NOT_FOUND) ? -ENOENT : -EINVAL;
	}
	if (copy_to_user((void *)stat_buf, &st, sizeof(st)) != 0)
		return -EFAULT;
	return 0;
}

int64_t sys_fstat(uint64_t fd, uint64_t stat_buf)
{
	/* One exit, so the descriptor's hold is released on every path.  The
	 * arms that answer before any lookup leave `file' NULL and release
	 * nothing. */
	vfs_file_t *file = NULL;
	int64_t ret;
	task_t *cur = sched_current();
	if (!cur)
		return -EFAULT;
	if (!validate_user_ptr(stat_buf, sizeof(struct kstat))) {
		return -EFAULT;
	}
	// Security: Zero the struct to prevent leaking uninitialized kernel stack data
	struct kstat st;
	mm_memset(&st, 0, sizeof(st));
	st.st_dev = 0;
	st.st_ino = 0;
	st.st_rdev = 0;
	st.st_nlink = 1;
	st.st_uid = 0;
	st.st_gid = 0;
	st.st_blksize = 4096;
	st.st_blocks = 0;
	st.st_atime = 0;
	st.st_mtime = 0;
	st.st_ctime = 0;
	if (task_fd_is_console(cur, fd)) {
		st.st_mode = S_IFCHR | (S_IRUSR | S_IWUSR | S_IRGRP | S_IWGRP |
					S_IROTH | S_IWOTH);
		/* The console's device, as stat("/dev/console") reports it
		 * (5:1): ttyname() names a descriptor by matching the two. */
		st.st_rdev = ((uint64_t)5 << 8) | 1;
		st.st_size = 0;
		devfs_stat_ids(&st, "/dev/console");
		// Security: Use SMAP-aware copy to user
		ret = copy_to_user((void *)stat_buf, &st, sizeof(st));
		goto out;
	}
	/* Held for the whole classification below, which dereferences it. */
	file = fdget(cur, (int)fd);
	if (!file) {
		ret = -EBADF;
		goto out;
	}

	/* Classify the tagged fd-table MARKERS before anything dereferences
	 * `file'.  A socket, an AF_UNIX socket, an epoll instance and a dup'ed
	 * console descriptor are all stored as small integers, not pointers, so
	 * handing one to devfs_fstat() reads ->ops out of a bogus address and
	 * faults the KERNEL.  fstat() on an AF_UNIX socket did exactly that:
	 * 0x30009 is UNIX_SOCKET_FD_BASE + 9, and Claws Mail took the whole
	 * system down with it on an ordinary fstat of its own socket.
	 *
	 * fd_link_target() above already classifies in this order; this is the
	 * same set, and pipe_is_end() deliberately rejects every marker so it
	 * cannot be relied on to catch them. */
	uint64_t marker = (uint64_t)file;
	if (marker >= 1 && marker <= 3) {
		/* Console stdio marker planted by dup2. */
		st.st_mode = S_IFCHR | (S_IRUSR | S_IWUSR | S_IRGRP | S_IWGRP |
					S_IROTH | S_IWOTH);
		st.st_rdev = ((uint64_t)5 << 8) | (marker - 1);
		st.st_size = 0;
		devfs_stat_ids(&st, "/dev/console");
		ret = copy_to_user((void *)stat_buf, &st, sizeof(st));
		goto out;
	}
	if (IS_SOCKET_FD(file) || unix_sock_is(file)) {
		st.st_mode = S_IFSOCK | (S_IRUSR | S_IWUSR);
		/* A UNIX socket descriptor is a kernel pointer now, so the
		 * inode number comes from the socket's own id.  The value goes
		 * to userspace; the address must not.  An IP socket's is its
		 * table index in a range of its own, apart from the UNIX ids
		 * (which count up from 1). */
		st.st_dev = VFS_DEV_SOCKETS;
		st.st_ino = vfs_special_file_ino(file);
		st.st_size = 0;
		st.st_blksize = 4096;
		ret = copy_to_user((void *)stat_buf, &st, sizeof(st));
		goto out;
	}
	if (IS_EPOLL_FD(file)) {
		/* An anonymous inode: no type bits of its own, reported the way
		 * the conventional interface does -- a regular file the caller
		 * can neither read nor write through ordinary calls. */
		st.st_mode = S_IFREG | (S_IRUSR | S_IWUSR);
		st.st_dev = VFS_DEV_ANON_FILES;
		st.st_ino = marker;
		st.st_size = 0;
		ret = copy_to_user((void *)stat_buf, &st, sizeof(st));
		goto out;
	}

	if (pipe_is_end(file)) {
		st.st_mode = S_IFIFO | (S_IRUSR | S_IWUSR | S_IRGRP | S_IWGRP |
					S_IROTH | S_IWOTH);
		st.st_size = 0;
		st.st_dev = VFS_DEV_PIPES;
		st.st_ino = vfs_special_file_ino(file);
		// Security: Use SMAP-aware copy to user
		ret = copy_to_user((void *)stat_buf, &st, sizeof(st));
		goto out;
	}
	if (devfs_fstat(file, &st) == 0) {
		// Security: Use SMAP-aware copy to user
		ret = copy_to_user((void *)stat_buf, &st, sizeof(st));
		goto out;
	}
	/* Regular file: report the REAL inode metadata (mode/uid/gid/size/
	 * times) from the filesystem.  fstat() used to hardcode 0644 root:root,
	 * so a program that opens a file and enforces its permission bits via
	 * fstat — sshd rejecting a host key that is not 0600, for one — saw the
	 * wrong mode even though stat() on the path reported the truth. */
	if (vfs_fstat(file, &st) == ST_OK) {
		// Security: Use SMAP-aware copy to user
		ret = copy_to_user((void *)stat_buf, &st, sizeof(st));
		goto out;
	}
	/* Filesystem cannot report fd metadata: sane regular-file default. */
	st.st_mode = S_IFREG | (S_IRUSR | S_IWUSR | S_IRGRP | S_IROTH);
	st.st_dev = file->mnt ? file->mnt->dev : 0;
	st.st_size = vfs_size(file);
	// Security: Use SMAP-aware copy to user
	ret = copy_to_user((void *)stat_buf, &st, sizeof(st));
	goto out;

out:
	if (file)
		fdput(file);
	return ret;
}

int64_t sys_fstatat(uint64_t dirfd, uint64_t pathname, uint64_t stat_buf,
		    uint64_t flags)
{
	task_t *cur = sched_current();
	if (!cur)
		return -EFAULT;
	/* Flags other than these two have nothing to act on here and are
	 * accepted, as they always were. */
	if (!validate_user_ptr(pathname, 1) ||
	    !validate_user_ptr(stat_buf, sizeof(struct kstat))) {
		return -EFAULT;
	}

	// Copy user path to kernel buffer first
	char *kpath, *full = NULL;
	int64_t ret = user_path_get(pathname, &kpath);
	if (ret != 0)
		return ret;
	if (kpath[0] == '\0') {
		/* The file the descriptor itself is open on. */
		if (!(flags & AT_EMPTY_PATH)) {
			ret = -ENOENT;
			goto out;
		}
		if ((int)dirfd != AT_FDCWD) {
			ret = sys_fstat(dirfd, stat_buf);
			goto out;
		}
		kpath[0] = '.';
		kpath[1] = '\0';
	}

	const char *p = kpath;
	if (kpath[0] != '/' || task_in_chroot(cur)) {
		/* A jailed task's absolute paths must be canonicalised and
		 * prefixed with the jail root; build_at_path does both.  An
		 * absolute path otherwise stands as given. */
		full = pathbuf_get();
		if (!full) {
			ret = -ENOMEM;
			goto out;
		}
		ret = build_at_path(cur, (int)dirfd, kpath, full,
				    PATHBUF_SIZE);
		if (ret != 0)
			goto out;
		p = full;
	}
	if (flags & AT_SYMLINK_NOFOLLOW)
		ret = lstat_kpath(cur, p, stat_buf);
	else
		ret = sys_stat_common(p, stat_buf, 0);
out:
	pathbuf_put(full);
	pathbuf_put(kpath);
	return ret;
}

static int64_t readlink_kpath(const char *kpath, uint64_t buf,
			      uint64_t bufsiz);

int64_t sys_readlink(uint64_t pathname, uint64_t buf, uint64_t bufsiz)
{
	char *kpath;
	int64_t c = user_path_get_canon(pathname, &kpath);
	if (c)
		return c;
	c = readlink_kpath(kpath, buf, bufsiz);
	pathbuf_put(kpath);
	return c;
}

/* readlinkat(dirfd, path, buf, bufsiz): readlink() of a name relative to a
 * directory descriptor.  An empty path would name the link the descriptor
 * is open on, which needs descriptors that can be open on a link: ENOENT,
 * as for any empty path. */
int64_t sys_readlinkat(uint64_t dirfd, uint64_t pathname, uint64_t buf,
		       uint64_t bufsiz)
{
	task_t *cur = sched_current();
	char *kpath = NULL, *full = NULL;
	int64_t c;

	if (!cur)
		return -EFAULT;
	c = user_path_get(pathname, &kpath);
	if (c)
		return c;
	if (kpath[0] == '\0') {
		c = -ENOENT;
		goto out;
	}
	full = pathbuf_get();
	if (!full) {
		c = -ENOMEM;
		goto out;
	}
	c = build_at_path(cur, (int)dirfd, kpath, full, PATHBUF_SIZE);
	if (c == 0)
		c = readlink_kpath(full, buf, bufsiz);
out:
	pathbuf_put(full);
	pathbuf_put(kpath);
	return c;
}

static int64_t readlink_kpath(const char *kpath, uint64_t buf,
			      uint64_t bufsiz)
{
	int tr = perm_traverse(kpath); /* search on every ancestor dir */
	if (tr < 0)
		return tr;
	if (bufsiz == 0)
		return -EINVAL;
	if (!validate_user_ptr(buf, 1))
		return -EFAULT;
	/* /dev/fd/N and the standard-stream aliases are symlinks (see the
	 * lstat path); `ls -l` reads them to print the "-> target" and errors
	 * out if the read fails. */
	int devfd = devfs_fd_alias_target(kpath);
	if (devfd >= 0) {
		task_t *cur = sched_current();
		if (!cur)
			return -EFAULT;
		char target[64];
		int tlen = fd_link_target(cur, devfd, target, sizeof(target));
		if (tlen < 0)
			return tlen;
		if ((unsigned long)tlen > bufsiz)
			tlen = (int)bufsiz;
		if (copy_to_user((void *)buf, target, (size_t)tlen) != 0)
			return -EFAULT;
		return tlen;
	}
	/* A link's target is at most a path long (PATH_MAX, the NUL a
	 * C string would need included): the whole of it fits. */
	char *kbuf = pathbuf_get();
	if (!kbuf)
		return -ENOMEM;
	unsigned long n = bufsiz;
	if (n > PATHBUF_SIZE)
		n = PATHBUF_SIZE;
	int64_t ret;
	int r = vfs_readlink(kpath, kbuf,
			     n); /* <0 on error / not-a-symlink   */
	if (r < 0)
		ret = vfs_status_to_errno(r);
	else if ((unsigned long)r > n)
		ret = -EIO; /* a driver wrote past what it was given */
	else if (copy_to_user((void *)buf, kbuf, (size_t)r) != 0)
		ret = -EFAULT;
	else
		ret = r; /* byte count (no NUL)           */
	pathbuf_put(kbuf);
	return ret;
}

/* utimensat(dirfd, path, times, flags): set a file's access and
 * modification times (times[0], times[1]; NULL means both "now"), each to a
 * time with nanoseconds, to "now" (UTIME_NOW) or left as it is (UTIME_OMIT);
 * its change time becomes the current time.  AT_SYMLINK_NOFOLLOW sets a
 * final symlink's own times.  A NULL path -- or an empty one with
 * AT_EMPTY_PATH -- means the file `dirfd' is open on (futimens). */
int64_t sys_utimensat(uint64_t dirfd, uint64_t pathname, uint64_t times,
		      uint64_t flags)
{
	task_t *cur = sched_current();
	if (!cur)
		return -EFAULT;
	if (flags & ~((uint64_t)AT_SYMLINK_NOFOLLOW | AT_EMPTY_PATH))
		return -EINVAL;

	struct vfs_utimes t;
	t.atime_sec = t.mtime_sec = 0;
	t.atime_nsec = t.mtime_nsec = VFS_UTIME_NOW;
	if (times) {
		/* times points to struct timespec[2]: [0]=atime, [1]=mtime */
		struct k_timespec ts[2];
		if (!validate_user_ptr(times, sizeof(ts)))
			return -EFAULT;
		if (copy_from_user(ts, (const void *)times, sizeof(ts)))
			return -EFAULT;
		for (int i = 0; i < 2; i++) {
			long ns = (long)ts[i].tv_nsec;
			if (ns != VFS_UTIME_NOW && ns != VFS_UTIME_OMIT &&
			    (ns < 0 || ns > 999999999L))
				return -EINVAL;
		}
		t.atime_sec = ts[0].tv_sec;
		t.atime_nsec = (long)ts[0].tv_nsec;
		t.mtime_sec = ts[1].tv_sec;
		t.mtime_nsec = (long)ts[1].tv_nsec;
	}

	char *kpath = NULL, *full = NULL;
	int64_t ret;
	int r;

	if (pathname) {
		ret = user_path_get(pathname, &kpath);
		if (ret)
			return ret;
		if (kpath[0] == '\0' && !(flags & AT_EMPTY_PATH)) {
			ret = -ENOENT;
			goto out;
		}
	}
	if (!kpath || kpath[0] == '\0') {
		/* The descriptor's own file. */
		if ((int)dirfd == AT_FDCWD) {
			full = pathbuf_get();
			if (!full) {
				ret = -ENOMEM;
				goto out;
			}
			ret = build_at_path(cur, AT_FDCWD, ".", full,
					    PATHBUF_SIZE);
			if (ret != 0)
				goto out;
			r = vfs_utimens(full, 0, &t);
		} else {
			vfs_file_t *file = fdget(cur, (int)dirfd);
			if (!file) {
				ret = -EBADF;
				goto out;
			}
			if (fd_is_special(file) || devfs_is_devfile(file))
				r = ST_OK; /* nothing with times to set */
			else
				r = vfs_futimens(file, &t);
			fdput(file);
		}
	} else {
		/* Canonicalise against the task cwd / dirfd (and the jail) so
		 * the VFS gets an absolute path. */
		full = pathbuf_get();
		if (!full) {
			ret = -ENOMEM;
			goto out;
		}
		ret = build_at_path(cur, (int)dirfd, kpath, full,
				    PATHBUF_SIZE);
		if (ret != 0)
			goto out;
		/* vfs_utimens routes to the owning filesystem (devfs has no
		 * timestamps, so it succeeds silently). */
		r = vfs_utimens(full, (flags & AT_SYMLINK_NOFOLLOW) ? 1 : 0, &t);
	}
	if (r == ST_OK)
		ret = 0;
	else if (r == ST_INVALID)
		ret = -ENOENT;
	else
		ret = vfs_status_to_errno(r);
out:
	pathbuf_put(full);
	pathbuf_put(kpath);
	return ret;
}

// Userspace struct statfs layout (must match user/lib/libc/include/sys/vfs.h)
typedef struct {
	unsigned long f_type;
	unsigned long f_bsize;
	unsigned long f_blocks;
	unsigned long f_bfree;
	unsigned long f_bavail;
	unsigned long f_files;
	unsigned long f_ffree;
	unsigned long f_fsid;
	unsigned long f_namelen;
	unsigned long f_frsize;
	unsigned long f_flags;
	unsigned long f_spare[4];
} user_statfs_t;

// statfs: get filesystem statistics for the given path
int64_t sys_statfs(uint64_t u_path, uint64_t u_buf)
{
	if (!validate_user_ptr(u_buf, sizeof(user_statfs_t)))
		return -EFAULT;

	char *kpath;
	int err = user_path_get_canon(u_path, &kpath);
	if (err)
		return err;

	/* Route to the filesystem owning the path (devfs reports unsupported). */
	struct vfs_statfs vsf;
	mm_memset(&vsf, 0, sizeof(vsf));
	int r = vfs_statfs(kpath, &vsf);
	pathbuf_put(kpath);
	if (r == ST_UNSUPPORTED)
		return -ENOSYS;
	if (r == ST_NOT_FOUND || r == ST_NAMETOOLONG || r == ST_LOOP ||
	    r == ST_ACCESS || r == ST_NOMEM)
		return vfs_status_to_errno(r);
	if (r != ST_OK)
		return -EIO;

	// Translate the generic struct to userspace layout
	user_statfs_t uinfo;
	mm_memset(&uinfo, 0, sizeof(uinfo));
	uinfo.f_type = vsf.f_type;
	uinfo.f_bsize = vsf.f_bsize;
	uinfo.f_blocks = vsf.f_blocks;
	uinfo.f_bfree = vsf.f_bfree;
	uinfo.f_bavail = vsf.f_bavail;
	uinfo.f_files = vsf.f_files;
	uinfo.f_ffree = vsf.f_ffree;
	uinfo.f_fsid = vsf.f_fsid;
	uinfo.f_namelen = vsf.f_namelen;
	uinfo.f_frsize = vsf.f_frsize;
	uinfo.f_flags = vsf.f_flags;

	return copy_to_user((void *)u_buf, &uinfo, sizeof(uinfo));
}

// fstatfs: get filesystem statistics for an open file descriptor
int64_t sys_fstatfs(uint64_t fd, uint64_t u_buf)
{
	if (!validate_user_ptr(u_buf, sizeof(user_statfs_t)))
		return -EFAULT;
	if (fd >= MAX_FDS)
		return -EBADF;

	task_t *cur = sched_current();
	if (!cur)
		return -EBADF;

	/* Stats of the filesystem the descriptor's file lives on.  Descriptors not
     * backed by a real file (stdio/pipe/socket) have no filesystem of their
     * own, so report the root filesystem instead of dereferencing them. */
	struct vfs_statfs vsf;
	mm_memset(&vsf, 0, sizeof(vsf));
	vfs_file_t *file = fdget(cur, (int)fd);
	int r;

	if (!file)
		return -EBADF;
	/* The objects on no mounted filesystem report the type of the
	 * internal one they would live on elsewhere; a /dev handle, devfs's
	 * whether or not it was opened through a path. */
	uint64_t marker = (uint64_t)file;

	if (marker >= 1 && marker <= 3) {
		r = vfs_statfs("/dev", &vsf);
	} else if (IS_SOCKET_FD(file) || unix_sock_is(file) ||
		   IS_EPOLL_FD(file) || pipe_is_end(file) ||
		   devfs_file_is_anon(file)) {
		vsf.f_type = pipe_is_end(file) ? 0x50495045UL : /* PIPEFS_MAGIC */
			     IS_EPOLL_FD(file) || devfs_file_is_anon(file) ?
					     0x09041934UL : /* ANON_INODE_FS_MAGIC */
					     0x534f434bUL; /* SOCKFS_MAGIC */
		vsf.f_bsize = PAGE_SIZE;
		vsf.f_frsize = PAGE_SIZE;
		vsf.f_namelen = VFS_NAME_MAX;
		r = ST_OK;
	} else if (devfs_is_devfile(file)) {
		r = vfs_statfs("/dev", &vsf);
	} else {
		r = vfs_fstatfs(file, &vsf);
	}
	/* Nothing below touches the file, only the statistics copied out of
	 * it, so the hold ends here. */
	fdput(file);
	if (r == ST_UNSUPPORTED)
		return -ENOSYS;
	if (r != ST_OK)
		return -EIO;

	user_statfs_t uinfo;
	mm_memset(&uinfo, 0, sizeof(uinfo));
	uinfo.f_type = vsf.f_type;
	uinfo.f_bsize = vsf.f_bsize;
	uinfo.f_blocks = vsf.f_blocks;
	uinfo.f_bfree = vsf.f_bfree;
	uinfo.f_bavail = vsf.f_bavail;
	uinfo.f_files = vsf.f_files;
	uinfo.f_ffree = vsf.f_ffree;
	uinfo.f_fsid = vsf.f_fsid;
	uinfo.f_namelen = vsf.f_namelen;
	uinfo.f_frsize = vsf.f_frsize;
	uinfo.f_flags = vsf.f_flags;

	return copy_to_user((void *)u_buf, &uinfo, sizeof(uinfo));
}

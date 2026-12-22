// LikeOS -- open/close and file-attribute syscalls.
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
#include <kernel/fs/mount.h> /* vfs_canon */
#include <kernel/ke/task_path.h>

static int64_t ftruncate_held(task_t *cur, vfs_file_t *f, uint64_t length);
static int64_t fchmod_held(task_t *cur, vfs_file_t *f, uint64_t mode);
static int64_t fchown_held(task_t *cur, vfs_file_t *f, uint64_t owner, uint64_t group);

/* The open itself, on the absolute path `path' the caller has worked out:
 * shared by open() and openat(). */
static int64_t open_resolved_canon(task_t *cur, const char *path,
				   uint64_t flags, uint64_t mode);

static int64_t open_resolved(task_t *cur, const char *path, uint64_t flags,
			     uint64_t mode)
{
	/* Which name it is -- a /dev node, a /dev/fd alias -- is decided on
	 * the canonical path: "//dev/tty" and "/dev/./tty" are /dev/tty (and
	 * meet its rules), "/dev/../x" is not in /dev at all. */
	char *cbuf = NULL;
	const char *cp = path;
	int64_t ret;

	if (path[0] == '/') {
		cbuf = pathbuf_get();
		if (!cbuf)
			return -ENOMEM;
		cp = vfs_canon(path, cbuf);
	}
	ret = open_resolved_canon(cur, cp, flags, mode);
	pathbuf_put(cbuf);
	return ret;
}

static int64_t open_resolved_canon(task_t *cur, const char *path,
				   uint64_t flags, uint64_t mode)
{
	vfs_file_t *file = NULL;

	/* O_ASYNC is not kept: there is no SIGIO delivery, and F_SETFL does
	 * not take it either, so F_GETFL never reports it. */
	flags &= ~(uint64_t)O_ASYNC;

	/* O_PATH keeps only the flags about finding the file; a terminal
	 * opened this way never becomes the controlling one. */
	if (flags & O_PATH)
		flags = (flags & (O_PATH | O_CLOEXEC | 0x10000 /* O_DIRECTORY */ |
				  0x20000 /* O_NOFOLLOW */)) |
			O_NOCTTY;

	/* /dev/fd/N and friends: open == duplicate the caller's descriptor */
	int devfd = devfs_fd_alias_target(path);
	if (devfd >= 0)
		return sys_dup((uint64_t)devfd);

	/* No pre-flight permission screening here: vfs_open() enforces the whole
     * policy authoritatively (ancestor search, read/write mode on an existing
     * target, parent write+search for O_CREAT, immutable/append flags) and its
     * ST_ status maps to the same errno.  The duplicate screening made every
     * non-root open re-resolve the path several extra times. */
	int ret;
	if (path[0] == '/' && path[1] == 'd' && path[2] == 'e' &&
	    path[3] == 'v' && (path[4] == '/' || path[4] == '\0')) {
		int pr = devfs_open_perm(cur, path, flags);
		if (pr < 0)
			return pr;
		ret = devfs_open_for_task(path, (int)flags,
					  creat_mode(cur, mode), &file, cur);
		if (ret == ST_OK && file) {
			file->refcount = 1;
			file->flags = (int)flags;
		}
	} else {
		/* vfs_open_mode, not vfs_open: an O_CREAT open must create the
		 * file with the mode the caller asked for.  Discarding it made
		 * every created file 0644 -- so mkstemp(), which asks for 0600
		 * precisely so its temporary file is private, produced a
		 * world-readable one. */
		ret = vfs_open_mode(path, (int)flags, creat_mode(cur, mode),
				    &file);
	}
	if (ret != ST_OK || file == NULL) {
		return vfs_status_to_errno(ret);
	}

	/* Open FIRST, claim the descriptor after: the slot is claimed and
	 * filled in one locked step so two threads of the same process cannot
	 * be handed the same number (see fd_install_from). */
	int fd = fd_install(cur, file);
	if (fd < 0) {
		fd_release_entry(file);
		return fd;
	}
	/* O_CLOEXEC must be recorded: exec now honours FD_CLOEXEC instead of
	 * closing every descriptor, so a descriptor opened with O_CLOEXEC only
	 * disappears across exec if the flag is stored here. */
	if (flags & O_CLOEXEC)
		task_set_fd_flags(cur, (unsigned)fd, FD_CLOEXEC);
	/* O_TRUNC modifies contents → drop set-id bits for a non-root caller. */
	if ((flags & O_TRUNC) && cur->cred.euid != 0)
		strip_setid_file(file);
	return fd;
}

int64_t sys_open(uint64_t pathname, uint64_t flags, uint64_t mode)
{
	might_sleep();
	task_t *cur = sched_current();
	BUG_ON(cur == NULL);
	if (!cur)
		return -EFAULT;

	if (!validate_user_ptr(pathname, 1)) {
		return -EFAULT;
	}

	// Copy user path to kernel buffer first
	char *kpath, *full = NULL;
	int64_t ret = user_path_get(pathname, &kpath);
	if (ret != 0)
		return ret;

	const char *path = kpath;
	if (path[0] != '/' || task_in_chroot(cur)) {
		full = pathbuf_get();
		if (!full) {
			ret = -ENOMEM;
			goto out;
		}
		ret = build_at_path(cur, AT_FDCWD, path, full, PATHBUF_SIZE);
		if (ret != 0)
			goto out;
		path = full;
	}
	ret = open_resolved(cur, path, flags, mode);
out:
	pathbuf_put(full);
	pathbuf_put(kpath);
	return ret;
}

// SYS_OPENAT - open a file relative to dirfd
int64_t sys_openat(uint64_t dirfd, uint64_t pathname, uint64_t flags,
		   uint64_t mode)
{
	task_t *cur = sched_current();
	if (!cur)
		return -EFAULT;
	if (!validate_user_ptr(pathname, 1))
		return -EFAULT;

	// Copy user path string to kernel buffer first
	char *kpath, *full = NULL;
	int64_t ret = user_path_get(pathname, &kpath);
	if (ret != 0)
		return ret;

	const char *path = kpath;
	if (kpath[0] != '/' || task_in_chroot(cur)) {
		/* A jailed task's absolute paths must be canonicalised and
		 * prefixed with the jail root; build_at_path does both (the
		 * descriptor is ignored for an absolute path).  Otherwise an
		 * absolute path is used as it was given. */
		full = pathbuf_get();
		if (!full) {
			ret = -ENOMEM;
			goto out;
		}
		ret = build_at_path(cur, (int)dirfd, kpath, full,
				    PATHBUF_SIZE);
		if (ret != 0)
			goto out;
		path = full;
	}
	ret = open_resolved(cur, path, flags, mode);
out:
	pathbuf_put(full);
	pathbuf_put(kpath);
	return ret;
}

// SYS_CLOSE - close a file descriptor
int64_t sys_close(uint64_t fd)
{
	task_t *cur = sched_current();
	if (!cur)
		return -EFAULT;

	if (fd >= TASK_MAX_FDS)
		return -EBADF;

	/* Closing a standard descriptor is ordinary and portable: a program
	 * about to hand itself a terminal does close(0) and then opens or dups
	 * the one it wants onto the descriptor that frees up.  Refusing it here
	 * made close() fail and the following dup() land on 3 instead, so the
	 * program kept the stdio it inherited (xterm's shell talked to the
	 * console rather than to its pty).
	 *
	 * The console has no object to release -- it IS the empty slot -- so
	 * the close is recorded in the flag byte instead. */
	if (fd < 3 && task_fds(cur)[fd] == NULL) {
		uint64_t cflags = 0;
		fds_lock(cur, &cflags);
		/* Re-tested under the lock: two threads of one process closing
		 * the same descriptor must not both be told they succeeded. */
		int already =
			task_get_fd_flags(cur, (unsigned)fd) & FD_STDIO_CLOSED;
		if (!already)
			task_set_fd_flags(cur, (unsigned)fd, FD_STDIO_CLOSED);
		fds_unlock(cur, cflags);
		return already ? -EBADF : 0;
	}

	/* Detach the descriptor from the table FIRST, under the shared-table
	 * lock, and release the object afterwards.  Two threads of the same
	 * process closing the same fd must not both reach the release (a
	 * double free), and a slot must never be observable as free while the
	 * object behind it is still being torn down — releasing can sleep
	 * (vfs_close → pagecache flush), which is exactly the window in which
	 * another thread's open() would claim the slot. */
	/* Before detaching: POSIX releases this process's record locks on the
	 * file when it closes ANY descriptor for it, even if others remain
	 * open.  Done here, while the descriptor is still valid, because the
	 * file's identity (dev/ino) is what the locks are keyed on. */
	{
		/* Under the table lock, and holding a reference of our own.
		 *
		 * The descriptor was read straight out of the table and used
		 * without either.  frlock_release_for_file() calls vfs_fstat()
		 * to learn the file's identity, and another thread closing the
		 * same descriptor in that window releases the last reference --
		 * so the fstat read ->ops out of freed memory and the machine
		 * took a general protection fault inside vfs_fstat with the
		 * allocator's poison in hand.
		 *
		 * The reference cannot simply be held across the lock either:
		 * fstat can sleep, and this is a spinlock with interrupts off.
		 * So the lock covers taking the reference, and the reference
		 * covers the work. */
		vfs_file_t *lf = NULL;
		uint64_t glflags = 0;

		fds_lock(cur, &glflags);
		{
			vfs_file_t *e = task_fd_get(cur, (unsigned)fd);

			if (e && !IS_SOCKET_FD(e) && !unix_sock_is(e) &&
			    !IS_EPOLL_FD(e) && !pipe_is_end(e) &&
			    (uintptr_t)e > 3) {
				vfs_incref(e);
				lf = e;
			}
		}
		fds_unlock(cur, glflags);

		if (lf) {
			frlock_release_for_file(lf, (uint32_t)cur->tgid);
			vfs_close(lf);
		}
	}

	uint64_t lflags = 0;
	fds_lock(cur, &lflags);
	vfs_file_t **slot = task_fd_slot(cur, (unsigned)fd);
	vfs_file_t *file = slot ? *slot : NULL;
	if (file) {
		*slot = NULL;
		/* The slot is about to become free: drop its FD_CLOEXEC bit
		 * with it.  A stale bit left behind is inherited by whatever
		 * lands there next and makes that descriptor vanish across the
		 * next exec.
		 *
		 * For 0/1/2 the empty slot would otherwise read as the console
		 * again, silently reattaching a descriptor the process just
		 * closed (and one that had been redirected onto a pty at that,
		 * so the output would reappear on the terminal). */
		task_set_fd_flags(cur, (unsigned)fd,
				  fd < 3 ? FD_STDIO_CLOSED : 0);
	}
	fds_unlock(cur, lflags);

	if (!file)
		return -EBADF;

	/* Sockets report their own close status; everything else cannot fail
	 * in a way the caller could act on. */
	if (IS_SOCKET_FD(file))
		return sock_close(SOCKET_FD_IDX(file));
	if (unix_sock_is(file))
		return unix_close((unix_socket_t *)file);
	fd_release_entry(file);
	return 0;
}

/* access()/faccessat() on the absolute path `path'; `use_real': with the
 * real ids, else the effective ones (AT_EACCESS). */
static int64_t access_resolved(task_t *cur, const char *path, uint64_t mode,
			       int use_real)
{
	/* Ancestor search first (so an unsearchable prefix → EACCES, not
     * ENOENT, and F_OK requires reachability), then existence, then the mode.
     * access(2) checks the REAL uid/gid; R_OK/W_OK/X_OK (4/2/1) == MAY_*.
     * The prefix search uses the same ids as the final check. */
	int tr = perm_traverse_cred(path, use_real);
	if (tr < 0)
		return tr;
	struct kstat st;
	int ret = vfs_stat(path, &st);
	if (ret != ST_OK) {
		if (ret == ST_NOT_FOUND)
			return -ENOENT;
		if (ret == ST_IO)
			return -EIO; /* corrupt metadata, not absent */
		if (ret == ST_NAMETOOLONG || ret == ST_LOOP ||
		    ret == ST_NOMEM)
			return vfs_status_to_errno(ret);
		return -EINVAL;
	}
	int want = (int)(mode & 7); /* R_OK/W_OK/X_OK == MAY_READ/WRITE/EXEC */
	if (want == 0)
		return 0; /* F_OK: exists and reachable */
	return perm_access(cur, path, &st, want, use_real);
}

int64_t sys_access(uint64_t pathname, uint64_t mode)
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

	const char *path = kpath;
	if (path[0] != '/' || task_in_chroot(cur)) {
		full = pathbuf_get();
		if (!full) {
			ret = -ENOMEM;
			goto out;
		}
		ret = build_at_path(cur, AT_FDCWD, path, full, PATHBUF_SIZE);
		if (ret != 0)
			goto out;
		path = full;
	}
	ret = access_resolved(cur, path, mode, 1);
out:
	pathbuf_put(full);
	pathbuf_put(kpath);
	return ret;
}

int64_t sys_faccessat(uint64_t dirfd, uint64_t pathname, uint64_t mode,
		      uint64_t flags)
{
	task_t *cur = sched_current();
	if (!cur)
		return -EFAULT;
	if (!validate_user_ptr(pathname, 1)) {
		return -EFAULT;
	}

	// Copy user path to kernel buffer first
	char *kpath, *full = NULL;
	int64_t ret = user_path_get(pathname, &kpath);
	if (ret != 0)
		return ret;

	const char *path = kpath;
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
		path = full;
	}
	/* AT_EACCESS checks with the effective/fs IDs; otherwise the real IDs. */
	ret = access_resolved(cur, path, mode, (flags & AT_EACCESS) ? 0 : 1);
out:
	pathbuf_put(full);
	pathbuf_put(kpath);
	return ret;
}

int64_t sys_chdir(uint64_t pathname)
{
	task_t *cur = sched_current();
	if (!cur)
		return -EFAULT;
	if (!validate_user_ptr(pathname, 1)) {
		return -EFAULT;
	}

	// Copy user path to kernel buffer first
	char *kpath, *full = NULL, *real = NULL;
	int64_t ret = user_path_get(pathname, &kpath);
	if (ret != 0)
		return ret;

	full = pathbuf_get();
	real = pathbuf_get();
	if (!full || !real) {
		ret = -ENOMEM;
		goto out;
	}
	/* Two names for the new directory: the one the task keeps as its
	 * working directory (`full', inside its root, as every relative path
	 * is resolved: build_at_path), and the real one (`real', the root in
	 * front) that is looked at and checked -- in a chroot, `full' alone
	 * would name a directory outside the jail. */
	ret = build_at_path(cur, AT_FDCWD, kpath, real, PATHBUF_SIZE);
	if (ret != 0)
		goto out;
	{
		/* A working directory shared with other threads (CLONE_FS)
		 * may be changed by one of them meanwhile: held for the
		 * join. */
		struct task_path *cwd = task_path_ref(cur, TASK_PATH_CWD);

		ret = normalize_path(task_path_str(cwd, "/"), kpath, full,
				     PATHBUF_SIZE);
		task_path_put(cwd);
	}
	if (ret != 0)
		goto out;
	struct kstat st;
	int vret = vfs_stat(real, &st);
	if (vret == ST_NOT_FOUND)
		ret = -ENOENT;
	else if (vret == ST_IO)
		ret = -EIO; /* corrupt metadata, not "not a dir" */
	else if (vret == ST_NAMETOOLONG || vret == ST_LOOP ||
		 vret == ST_NOMEM)
		ret = vfs_status_to_errno(vret);
	else if (vret != ST_OK)
		ret = -ENOTDIR;
	else if ((st.st_mode & S_IFMT) != S_IFDIR)
		ret = -ENOTDIR;
	if (ret != 0)
		goto out;
	/* Entering a directory requires search on it and on every ancestor. */
	ret = perm_traverse(real);
	if (ret < 0)
		goto out;
	ret = perm_access(cur, real, &st, MAY_EXEC, 0);
	if (ret < 0)
		goto out;
	/* The new working directory's string first: without memory for it
	 * nothing changes (ENOMEM).  "/" is the default (NULL). */
	struct task_path *np = NULL;
	if (!(full[0] == '/' && full[1] == '\0')) {
		np = task_path_new(full);
		if (!np) {
			ret = -ENOMEM;
			goto out;
		}
	}
	// Update FAT32 layer's cwd cluster
	vfs_chdir(real);
	// Update task cwd string with canonical absolute path
	task_path_set(cur, TASK_PATH_CWD, np);
	ret = 0;
out:
	pathbuf_put(real);
	pathbuf_put(full);
	pathbuf_put(kpath);
	return ret;
}

/* SYS_CHROOT — confine the calling task (and its future children) to a
 * subtree.  Privileged operation.  The target is resolved through the normal
 * path machinery, so a chroot INSIDE an existing jail nests correctly, and the
 * stored root is the real, canonical, already-jail-prefixed absolute path.
 * Enforcement happens in build_at_path/apply_chroot for every later textual
 * path; the caller is expected to chdir("/") afterwards, exactly as on other
 * Unix systems. */

int64_t sys_chroot(uint64_t pathname)
{
	task_t *cur = sched_current();
	if (!cur)
		return -EFAULT;
	if (!validate_user_ptr(pathname, 1))
		return -EFAULT;
	if (!capable())
		return -EPERM;

	char *kpath, *full = NULL;
	int64_t ret = user_path_get(pathname, &kpath);
	if (ret != 0)
		return ret;

	/* Resolve to a canonical absolute path WITH any current jail applied. */
	full = pathbuf_get();
	if (!full) {
		ret = -ENOMEM;
		goto out;
	}
	ret = build_at_path(cur, AT_FDCWD, kpath, full, PATHBUF_SIZE);
	if (ret != 0)
		goto out;

	/* Target must exist and be a directory. */
	struct kstat st;
	int vret = vfs_stat(full, &st);
	if (vret == ST_NOT_FOUND)
		ret = -ENOENT;
	else if (vret == ST_IO)
		ret = -EIO;
	else if (vret == ST_NAMETOOLONG || vret == ST_LOOP ||
		 vret == ST_NOMEM)
		ret = vfs_status_to_errno(vret);
	else if (vret != ST_OK)
		ret = -ENOTDIR;
	else if ((st.st_mode & S_IFMT) != S_IFDIR)
		ret = -ENOTDIR;
	if (ret != 0)
		goto out;

	/* Store as the new jail root (drop a trailing slash; "/" clears it). */
	size_t n = 0;
	while (full[n])
		n++;
	while (n > 1 && full[n - 1] == '/')
		n--;
	full[n] = '\0';
	struct task_path *np = NULL;
	if (!(n == 1 && full[0] == '/')) {
		np = task_path_new(full);
		if (!np) {
			ret = -ENOMEM;
			goto out;
		}
	}
	task_path_set(cur, TASK_PATH_ROOT, np);
	ret = 0;
out:
	pathbuf_put(full);
	pathbuf_put(kpath);
	return ret;
}

int64_t sys_getcwd(uint64_t buf, uint64_t size)
{
	task_t *cur = sched_current();
	if (!cur)
		return -EFAULT;
	if (!validate_user_ptr(buf, size)) {
		return -EFAULT;
	}
	/* Held while it is copied out: another thread sharing it (CLONE_FS)
	 * may chdir meanwhile and drop the old one. */
	struct task_path *cwd = task_path_ref(cur, TASK_PATH_CWD);
	const char *src = task_path_str(cwd, "/");
	size_t len = 0;
	int64_t ret = (int64_t)buf;
	while (src[len])
		len++;
	/* POSIX: EINVAL when size is 0, ERANGE when the path does not fit.
	 * Callers retry with a bigger buffer on ERANGE and give up on EINVAL,
	 * so reporting EINVAL for both made a long cwd unreadable. */
	if (size == 0)
		ret = -EINVAL;
	else if (len + 1 > size)
		ret = -ERANGE;
	else if (copy_to_user((void *)buf, src, len + 1) < 0)
		ret = -EFAULT;
	task_path_put(cwd);
	return ret;
}

int64_t sys_umask(uint64_t mask)
{
	task_t *cur = sched_current();
	if (!cur)
		return -EFAULT;
	/* The mask is process-wide: set it through the accessor so every thread
	 * of this process sees the change. */
	return (int64_t)task_set_umask(cur, (uint32_t)mask);
}

int64_t sys_ftruncate(uint64_t fd, uint64_t length)
{
	task_t *cur = sched_current();
	vfs_file_t *f;
	int64_t ret;

	if (!cur)
		return -EFAULT;
	/* Held across the call: the body reads the inode behind it and
	 * can sleep doing so. */
	f = fdget(cur, (int)fd);
	if (!f)
		return -EBADF;
	ret = ftruncate_held(cur, f, length);
	fdput(f);
	return ret;
}

static int64_t ftruncate_held(task_t *cur, vfs_file_t *f, uint64_t length)
{
	/* Only a real file has a length to set; POSIX gives EINVAL for the
	 * rest, and dereferencing a marker here would fault the kernel. */
	if (fd_is_special(f))
		return -EINVAL;
	/* Truncating is writing: only through a descriptor opened for it.
	 * The open checked the file's permissions for the mode asked, and a
	 * descriptor opened for reading proves nothing about writing. */
	if (!file_may_write(f))
		return -EINVAL;
	int r = vfs_truncate(f, (unsigned long)length);
	/* Truncating contents drops set-id bits for a non-privileged caller,
     * same as write() (see strip_setid_file for the once-per-inode fast-path). */
	if (r >= 0 && cur->cred.euid != 0 && !vfs_setid_clean(f))
		strip_setid_file(f);
	return r;
}

/* chmod/chown persist on filesystems with UNIX perms; on one without them the
 * vfs layer succeeds silently (ST_OK) so legacy behavior is preserved. */
static int64_t chmod_path(task_t *cur, const char *kpath, uint64_t mode)
{
	unsigned new_mode = (unsigned)mode;
	/* Only the file's owner (or root) may change its mode; and a non-root
     * caller not in the file's group cannot set the set-group-ID bit. */
	if (cur && cur->cred.euid != 0) {
		int tr = perm_traverse(kpath);
		if (tr < 0)
			return tr;
		struct kstat st;
		if (vfs_stat(kpath, &st) == ST_OK) {
			if ((uint32_t)st.st_uid != cur->cred.fsuid)
				return -EPERM;
			if ((new_mode & S_ISGID) &&
			    !cred_in_group(&cur->cred, (uint32_t)st.st_gid))
				new_mode &= ~(unsigned)S_ISGID;
		}
	}
	int r = vfs_chmod(kpath, new_mode);
	return (r == ST_OK) ? 0 : vfs_status_to_errno(r);
}

int64_t sys_chmod(uint64_t pathname, uint64_t mode)
{
	char *kpath;
	int64_t c = user_path_get_canon(pathname, &kpath);
	if (c)
		return c;
	c = chmod_path(sched_current(), kpath, mode);
	pathbuf_put(kpath);
	return c;
}

/* fchmodat(dirfd, path, mode, flags).  A symbolic link has no mode of its
 * own to change: with AT_SYMLINK_NOFOLLOW on a link the answer is
 * EOPNOTSUPP, on anything else the call is chmod().  AT_EMPTY_PATH with an
 * empty path changes the file dirfd refers to. */
int64_t sys_fchmodat(uint64_t dirfd, uint64_t pathname, uint64_t mode,
		     uint64_t flags)
{
	task_t *cur = sched_current();
	char *kpath = NULL, *full = NULL;
	int64_t c;

	if (!cur)
		return -EFAULT;
	if (flags & ~((uint64_t)AT_SYMLINK_NOFOLLOW | AT_EMPTY_PATH))
		return -EINVAL;
	if (!pathname)
		return -EFAULT;
	c = user_path_get(pathname, &kpath);
	if (c)
		return c;
	if (kpath[0] == '\0' && (int)dirfd != AT_FDCWD &&
	    (flags & AT_EMPTY_PATH)) {
		c = sys_fchmod(dirfd, mode);
		goto out;
	}
	full = pathbuf_get();
	if (!full) {
		c = -ENOMEM;
		goto out;
	}
	if (kpath[0] == '\0') {
		if (!(flags & AT_EMPTY_PATH)) {
			c = -ENOENT;
			goto out;
		}
		/* (AT_FDCWD: the working directory itself.) */
		c = build_at_path(cur, AT_FDCWD, ".", full, PATHBUF_SIZE);
		if (c == 0)
			c = chmod_path(cur, full, mode);
		goto out;
	}
	c = build_at_path(cur, (int)dirfd, kpath, full, PATHBUF_SIZE);
	if (c)
		goto out;
	if (flags & AT_SYMLINK_NOFOLLOW) {
		struct kstat st;
		int r = vfs_lstat(full, &st);
		if (r != ST_OK) {
			c = vfs_status_to_errno(r);
			goto out;
		}
		if (S_ISLNK(st.st_mode)) {
			c = -EOPNOTSUPP;
			goto out;
		}
	}
	c = chmod_path(cur, full, mode);
out:
	pathbuf_put(full);
	pathbuf_put(kpath);
	return c;
}

int64_t sys_fchmod(uint64_t fd, uint64_t mode)
{
	task_t *cur = sched_current();
	vfs_file_t *f;
	int64_t ret;

	if (!cur)
		return -EFAULT;
	/* Held across the call: the body reads the inode behind it and
	 * can sleep doing so. */
	f = fdget(cur, (int)fd);
	if (!f)
		return -EBADF;
	ret = fchmod_held(cur, f, mode);
	fdput(f);
	return ret;
}

static int64_t fchmod_held(task_t *cur, vfs_file_t *f, uint64_t mode)
{
	if (fd_is_special(f))
		return 0; /* no perms to change */
	if (file_is_path_only(f))
		return -EBADF;
	unsigned new_mode = (unsigned)mode;
	/* Only the owner (or root) may chmod, and a non-root caller not in the
     * file's group cannot set the set-group-ID bit.  Permissive if the fs can't
     * report the owner (vfs_fstat unsupported, e.g. the perm-less FAT path). */
	if (cur->cred.euid != 0) {
		struct kstat st;
		if (vfs_fstat(f, &st) == ST_OK) {
			if ((uint32_t)st.st_uid != cur->cred.fsuid)
				return -EPERM;
			if ((new_mode & S_ISGID) &&
			    !cred_in_group(&cur->cred, (uint32_t)st.st_gid))
				new_mode &= ~(unsigned)S_ISGID;
		}
	}
	int r = vfs_fchmod(f, new_mode);
	return (r == ST_OK) ? 0 : vfs_status_to_errno(r);
}

/* chown on a canonical path: of a final symlink itself when `nofollow'. */
static int64_t chown_path(task_t *cur, const char *kpath, uint64_t owner,
			  uint64_t group, int nofollow)
{
	/* Changing the owner is root-only; a non-root owner may change the
     * group of their own file to one of their groups. */
	int new_uid = (int)owner, new_gid = (int)group;
	if (cur && cur->cred.euid != 0) {
		int tr = perm_traverse(kpath);
		if (tr < 0)
			return tr;
		struct kstat st;
		int sr = nofollow ? vfs_lstat(kpath, &st) :
				    vfs_stat(kpath, &st);
		if (sr == ST_OK) {
			if (new_uid != -1 &&
			    (uint32_t)new_uid != (uint32_t)st.st_uid)
				return -EPERM; /* owner change: root only */
			if (new_gid != -1 &&
			    (uint32_t)new_gid != (uint32_t)st.st_gid) {
				if ((uint32_t)st.st_uid != cur->cred.fsuid)
					return -EPERM;
				if (!cred_in_group(&cur->cred,
						   (uint32_t)new_gid))
					return -EPERM;
			}
		}
	}
	/* -1 => leave unchanged */
	int r = vfs_chown(kpath, new_uid, new_gid, nofollow);
	if (r == ST_OK && cur &&
	    cur->cred.euid != 0) { /* drop set-id on ownership change */
		struct kstat st;
		int sr = nofollow ? vfs_lstat(kpath, &st) :
				    vfs_stat(kpath, &st);
		/* A symbolic link has no set-id bits to drop. */
		if (sr == ST_OK && !S_ISLNK(st.st_mode)) {
			unsigned clr = setid_strip_bits((uint32_t)st.st_mode);
			if (clr)
				vfs_chmod(kpath, (unsigned)st.st_mode & ~clr);
		}
	}
	return (r == ST_OK) ? 0 : vfs_status_to_errno(r);
}

int64_t sys_chown(uint64_t pathname, uint64_t owner, uint64_t group)
{
	char *kpath;
	int64_t c = user_path_get_canon(pathname, &kpath);
	if (c)
		return c;
	c = chown_path(sched_current(), kpath, owner, group, 0);
	pathbuf_put(kpath);
	return c;
}

/* fchownat(dirfd, path, owner, group, flags): AT_SYMLINK_NOFOLLOW changes a
 * final symlink itself (lchown), AT_EMPTY_PATH with an empty path the file
 * dirfd refers to (fchown). */
int64_t sys_fchownat(uint64_t dirfd, uint64_t pathname, uint64_t owner,
		     uint64_t group, uint64_t flags)
{
	task_t *cur = sched_current();
	char *kpath = NULL, *full = NULL;
	int64_t c;

	if (!cur)
		return -EFAULT;
	if (flags & ~((uint64_t)AT_SYMLINK_NOFOLLOW | AT_EMPTY_PATH))
		return -EINVAL;
	if (!pathname)
		return -EFAULT;
	c = user_path_get(pathname, &kpath);
	if (c)
		return c;
	if (kpath[0] == '\0' && (int)dirfd != AT_FDCWD &&
	    (flags & AT_EMPTY_PATH)) {
		vfs_file_t *f = fdget(cur, (int)dirfd);
		if (!f) {
			c = -EBADF;
			goto out;
		}
		c = fchown_held(cur, f, owner, group);
		fdput(f);
		goto out;
	}
	full = pathbuf_get();
	if (!full) {
		c = -ENOMEM;
		goto out;
	}
	if (kpath[0] == '\0') {
		if (!(flags & AT_EMPTY_PATH)) {
			c = -ENOENT;
			goto out;
		}
		/* (AT_FDCWD: the working directory itself.) */
		c = build_at_path(cur, AT_FDCWD, ".", full, PATHBUF_SIZE);
		if (c == 0)
			c = chown_path(cur, full, owner, group, 0);
		goto out;
	}
	c = build_at_path(cur, (int)dirfd, kpath, full, PATHBUF_SIZE);
	if (c)
		goto out;
	c = chown_path(cur, full, owner, group,
		       (flags & AT_SYMLINK_NOFOLLOW) ? 1 : 0);
out:
	pathbuf_put(full);
	pathbuf_put(kpath);
	return c;
}

int64_t sys_fchown(uint64_t fd, uint64_t owner, uint64_t group)
{
	task_t *cur = sched_current();
	vfs_file_t *f;
	int64_t ret;

	if (!cur)
		return -EFAULT;
	/* Held across the call: the body reads the inode behind it and
	 * can sleep doing so. */
	f = fdget(cur, (int)fd);
	if (!f)
		return -EBADF;
	ret = fchown_held(cur, f, owner, group);
	fdput(f);
	return ret;
}

static int64_t fchown_held(task_t *cur, vfs_file_t *f, uint64_t owner, uint64_t group)
{
	if (fd_is_special(f))
		return 0; /* no ownership to change */
	if (file_is_path_only(f))
		return -EBADF;
	int new_uid = (int)owner, new_gid = (int)group;
	/* Owner change is root-only; a non-root owner may regroup to one of
     * their groups (same rule as path chown).  Permissive if owner unknown. */
	if (cur->cred.euid != 0) {
		struct kstat st;
		if (vfs_fstat(f, &st) == ST_OK) {
			if (new_uid != -1 &&
			    (uint32_t)new_uid != (uint32_t)st.st_uid)
				return -EPERM;
			if (new_gid != -1 &&
			    (uint32_t)new_gid != (uint32_t)st.st_gid) {
				if ((uint32_t)st.st_uid != cur->cred.fsuid)
					return -EPERM;
				if (!cred_in_group(&cur->cred,
						   (uint32_t)new_gid))
					return -EPERM;
			}
		}
	}
	int r = vfs_fchown(f, new_uid, new_gid);
	if (r == ST_OK &&
	    cur->cred.euid != 0) { /* drop set-id on ownership change */
		struct kstat st;
		if (vfs_fstat(f, &st) == ST_OK) {
			unsigned clr = setid_strip_bits((uint32_t)st.st_mode);
			if (clr)
				vfs_fchmod(f,
					   (unsigned)st.st_mode & ~clr);
		}
	}
	return (r == ST_OK) ? 0 : vfs_status_to_errno(r);
}

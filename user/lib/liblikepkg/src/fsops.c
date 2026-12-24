/*
 * fsops.c - the file system below the root
 *
 * The root may be a tree somebody else prepared (a staging tree, a mounted
 * disk), so no path below it is handed to the kernel as a whole: a link in
 * it could lead out.  lpf_at() walks a path one component at a time and
 * resolves links itself, inside the root.
 *
 * Descriptors of directories are opened anew for every operation and never
 * kept across a rename of the directory or of one above it: LikeOS resolves
 * a name relative to a descriptor through the path the directory had when
 * it was opened.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "lp_internal.h"

/* --- the calls that change something ----------------------------------------- */

#ifdef LP_TEST_HOOKS
int lp_test_crash_at, lp_test_fail_at, lp_test_fail_errno;
int lp_test_fail_sticky, lp_test_steps;
long long lp_test_free_bytes = -1;
void (*lp_test_hook)(int step);

/* Count a step; end the process, raise a signal or report an error when it is
 * the one asked for.  Set by the test driver, or by the environment for the
 * command. */
int lp_test_step(const char *what)
{
	static int once, signal_at, sig;

	if (!once) {
		const char *s;

		once = 1;
		if ((s = getenv("LIKEPKG_CRASH_AT")))
			lp_test_crash_at = atoi(s);
		if ((s = getenv("LIKEPKG_FAIL_AT")))
			lp_test_fail_at = atoi(s);
		if ((s = getenv("LIKEPKG_FAIL_ERRNO")))
			lp_test_fail_errno = atoi(s);
		if ((s = getenv("LIKEPKG_SIGNAL_AT")))
			signal_at = atoi(s);
		if ((s = getenv("LIKEPKG_SIGNAL")))
			sig = atoi(s);
	}
	lp_test_steps++;
	if (lp_test_hook)
		lp_test_hook(lp_test_steps);
	if (signal_at && lp_test_steps == signal_at)
		raise(sig);
	if (getenv("LIKEPKG_TRACE_STEPS"))
		fprintf(stderr, "step %d: %s\n", lp_test_steps, what);
	if (lp_test_crash_at && lp_test_steps == lp_test_crash_at)
		_exit(99);
	if (lp_test_fail_at &&
	    (lp_test_steps == lp_test_fail_at ||
	     (lp_test_fail_sticky && lp_test_steps > lp_test_fail_at))) {
		errno = lp_test_fail_errno ? lp_test_fail_errno : EIO;
		return -1;
	}
	return 0;
}

/*
 * SQLite's own writes are steps like the others.  Its fsync() and
 * fdatasync() find the definitions below instead of the C library's: a
 * test ends processes, not the machine, and needs no waiting for a disk.
 */
static ssize_t (*db_pwrite)(int, const void *, size_t, off_t);
static ssize_t (*db_write)(int, const void *, size_t);
static int (*db_unlink)(const char *);
static int (*db_ftruncate)(int, off_t);
static int g_db_hooked;

static ssize_t test_pwrite(int fd, const void *p, size_t n, off_t at)
{
	return lp_test_step("db write") ? -1 : db_pwrite(fd, p, n, at);
}

static ssize_t test_write(int fd, const void *p, size_t n)
{
	return lp_test_step("db write") ? -1 : db_write(fd, p, n);
}

static int test_unlink(const char *path)
{
	return lp_test_step("db unlink") ? -1 : db_unlink(path);
}

static int test_ftruncate(int fd, off_t n)
{
	return lp_test_step("db truncate") ? -1 : db_ftruncate(fd, n);
}

int fsync(int fd)
{
	(void)fd;
	return g_db_hooked ? lp_test_step("db fsync") : 0;
}

int fdatasync(int fd)
{
	return fsync(fd);
}

void lp_test_hook_sqlite(void)
{
	static const struct {
		const char *name;
		sqlite3_syscall_ptr fn, *old;
	} v[] = {
		{ "pwrite", (sqlite3_syscall_ptr)test_pwrite,
		  (sqlite3_syscall_ptr *)&db_pwrite },
		{ "pwrite64", (sqlite3_syscall_ptr)test_pwrite,
		  (sqlite3_syscall_ptr *)&db_pwrite },
		{ "write", (sqlite3_syscall_ptr)test_write,
		  (sqlite3_syscall_ptr *)&db_write },
		{ "unlink", (sqlite3_syscall_ptr)test_unlink,
		  (sqlite3_syscall_ptr *)&db_unlink },
		{ "ftruncate", (sqlite3_syscall_ptr)test_ftruncate,
		  (sqlite3_syscall_ptr *)&db_ftruncate },
	};
	sqlite3_vfs *vfs = sqlite3_vfs_find(NULL);

	if (g_db_hooked || !vfs || vfs->iVersion < 3)
		return;
	g_db_hooked = 1;
	for (size_t i = 0; i < LP_COUNT(v); i++) {
		sqlite3_syscall_ptr old = vfs->xGetSystemCall(vfs, v[i].name);

		if (!old)
			continue;
		*v[i].old = old;
		vfs->xSetSystemCall(vfs, v[i].name, v[i].fn);
	}
}
#endif

int lps_rename(int odir, const char *oname, int ndir, const char *nname)
{
	struct stat a, b;

	if (lp_test_step("rename"))
		return -1;
	/* Two names of one file: rename() leaves both, the caller wants the
	 * old one gone. */
	if (fstatat(odir, oname, &a, AT_SYMLINK_NOFOLLOW) == 0 &&
	    !S_ISDIR(a.st_mode) &&
	    fstatat(ndir, nname, &b, AT_SYMLINK_NOFOLLOW) == 0 &&
	    a.st_dev == b.st_dev && a.st_ino == b.st_ino)
		return unlinkat(odir, oname, 0);
	return renameat(odir, oname, ndir, nname);
}

int lps_link(int odir, const char *oname, int ndir, const char *nname)
{
	if (lp_test_step("link"))
		return -1;
	return linkat(odir, oname, ndir, nname, 0);
}

int lps_symlink(const char *text, int dir, const char *name)
{
	if (lp_test_step("symlink"))
		return -1;
	return symlinkat(text, dir, name);
}

int lps_unlink(int dir, const char *name, int flags)
{
	if (lp_test_step(flags & AT_REMOVEDIR ? "rmdir" : "unlink"))
		return -1;
	return unlinkat(dir, name, flags);
}

int lps_mkdir(int dir, const char *name, unsigned mode)
{
	if (lp_test_step("mkdir"))
		return -1;
	if (mkdirat(dir, name, mode))
		return -1;
	/* The mode asked for, whatever the umask. */
	return fchmodat(dir, name, mode, 0);
}

int lps_create(int dir, const char *name, unsigned mode)
{
	if (lp_test_step("create"))
		return -1;
	return openat(dir, name,
		      O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, mode);
}

int lps_write(int fd, const void *data, size_t n)
{
	const char *p = data;

	if (lp_test_step("write"))
		return -1;
	while (n) {
		ssize_t w = write(fd, p, n);

		if (w < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		if (!w) {
			errno = EIO;
			return -1;
		}
		p += w;
		n -= (size_t)w;
	}
	return 0;
}

int lps_fsync(int fd)
{
	if (lp_test_step("fsync"))
		return -1;
#ifdef LP_TEST_HOOKS
	/* The tests end the process, not the machine. */
	(void)fd;
	return 0;
#else
	return fsync(fd);
#endif
}

int lps_syncfs(int fd)
{
	if (lp_test_step("syncfs"))
		return -1;
#ifdef LP_TEST_HOOKS
	(void)fd;
	return 0;
#else
	return syncfs(fd);
#endif
}

int lps_chmod(int fd, unsigned mode)
{
	if (lp_test_step("chmod"))
		return -1;
	return fchmod(fd, mode);
}

int lps_chmod_dir(int dir, unsigned mode)
{
	if (lp_test_step("chmod"))
		return -1;
	return fchmodat(dir, ".", mode, 0);
}

/* --- walking a path ------------------------------------------------------------ */

#define DIR_FLAGS (O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)

/* Open a directory by its link-free path. */
static int open_canon(int rootfd, const char *canon)
{
	char comp[256];
	int fd = openat(rootfd, ".", O_PATH | O_DIRECTORY | O_CLOEXEC);

	while (fd >= 0 && *canon) {
		const char *e;
		size_t n;
		int next;

		while (*canon == '/')
			canon++;
		e = strchr(canon, '/');
		n = e ? (size_t)(e - canon) : strlen(canon);
		if (!n)
			break;
		memcpy(comp, canon, n);
		comp[n] = '\0';
		next = openat(fd, comp, DIR_FLAGS);
		close(fd);
		fd = next;
		canon += n;
	}
	return fd;
}

/*
 * Resolve path below rootfd.  With name set the last component is stored
 * there and not looked at; without it the whole path has to be a directory.
 * Uses no memory from the heap: also called in a forked child.
 */
static int walk(int rootfd, const char *path, char *canon, char *name)
{
	char rest[LP_PATH_MAX], text[LP_PATH_MAX];
	char *p = rest;
	size_t clen = 0;
	int links = 0, fd;

	if (path[0] != '/' || strlen(path) >= sizeof(rest)) {
		errno = path[0] == '/' ? ENAMETOOLONG : EINVAL;
		return -1;
	}
	strcpy(rest, path);
	canon[0] = '\0';
	fd = openat(rootfd, ".", O_PATH | O_DIRECTORY | O_CLOEXEC);
	if (fd < 0)
		return -1;
	for (;;) {
		char *comp, *end;
		size_t n;
		ssize_t tl;
		int next;

		while (*p == '/')
			p++;
		if (!*p)
			break;
		comp = p;
		end = p + strcspn(p, "/");
		n = (size_t)(end - comp);
		p = end;
		while (*p == '/')
			p++;
		if (n > 255) {
			errno = ENAMETOOLONG;
			goto fail;
		}
		if (*end)
			*end = '\0';
		if (name && !*p) {
			if (!strcmp(comp, ".") || !strcmp(comp, "..")) {
				errno = EINVAL;
				goto fail;
			}
			memcpy(name, comp, n + 1);
			return fd;
		}
		if (!strcmp(comp, "."))
			continue;
		if (!strcmp(comp, "..")) {
			while (clen && canon[clen - 1] != '/')
				clen--;
			if (clen)
				clen--;
			canon[clen] = '\0';
			close(fd);
			fd = open_canon(rootfd, canon);
			if (fd < 0)
				return -1;
			continue;
		}
		next = openat(fd, comp, DIR_FLAGS);
		if (next >= 0) {
			if (clen + n + 2 > LP_PATH_MAX) {
				close(next);
				errno = ENAMETOOLONG;
				goto fail;
			}
			canon[clen++] = '/';
			memcpy(canon + clen, comp, n + 1);
			clen += n;
			close(fd);
			fd = next;
			continue;
		}
		if (errno != ELOOP && errno != ENOTDIR)
			goto fail;
		tl = readlinkat(fd, comp, text, sizeof(text) - 1);
		if (tl < 0) {
			errno = ENOTDIR;	/* a file on the way */
			goto fail;
		}
		if (++links > 40) {
			errno = ELOOP;
			goto fail;
		}
		if ((size_t)tl + 1 + strlen(p) >= sizeof(rest)) {
			errno = ENAMETOOLONG;
			goto fail;
		}
		text[tl] = '\0';
		memmove(rest + tl + 1, p, strlen(p) + 1);
		memcpy(rest, text, (size_t)tl);
		rest[tl] = '/';
		p = rest;
		if (text[0] == '/') {
			clen = 0;
			canon[0] = '\0';
			close(fd);
			fd = openat(rootfd, ".",
				    O_PATH | O_DIRECTORY | O_CLOEXEC);
			if (fd < 0)
				return -1;
		}
	}
	if (!name)
		return fd;
	errno = EINVAL;		/* the root itself has no name */
fail:
	{
		int e = errno;

		close(fd);
		errno = e;
	}
	return -1;
}

int lpf_at(const lp_ctx *lp, const char *path, struct lp_at *at)
{
	at->dir = walk(lp->rootfd, path, at->canon, at->name);
	return at->dir < 0 ? -1 : 0;
}

void lpf_at_close(struct lp_at *at)
{
	int e = errno;

	if (at->dir >= 0)
		close(at->dir);
	at->dir = -1;
	errno = e;
}

int lpf_dir(int rootfd, const char *path, char canon[LP_PATH_MAX])
{
	char tmp[LP_PATH_MAX];

	return walk(rootfd, path, canon ? canon : tmp, NULL);
}

/* --- reading --------------------------------------------------------------------- */

int lpf_lstat(const lp_ctx *lp, const char *path, struct stat *st)
{
	struct lp_at at;
	int r;

	if (lpf_at(lp, path, &at))
		return -1;
	r = fstatat(at.dir, at.name, st, AT_SYMLINK_NOFOLLOW);
	lpf_at_close(&at);
	return r;
}

int lpf_exists(const lp_ctx *lp, const char *path)
{
	struct stat st;

	if (lpf_lstat(lp, path, &st) == 0)
		return 1;
	return errno == ENOENT ? 0 : -1;
}

long lpf_readlink(const lp_ctx *lp, const char *path, char *buf, size_t cap)
{
	struct lp_at at;
	ssize_t n;

	if (lpf_at(lp, path, &at))
		return -1;
	n = readlinkat(at.dir, at.name, buf, cap);
	lpf_at_close(&at);
	if (n < 0)
		return -1;
	if ((size_t)n >= cap) {
		errno = ENAMETOOLONG;
		return -1;
	}
	buf[n] = '\0';
	return n;
}

int lpf_open(const lp_ctx *lp, const char *path)
{
	struct lp_at at;
	struct stat st;
	int fd;

	if (lpf_at(lp, path, &at))
		return -1;
	/* O_NONBLOCK: a pipe in the place of a file must not hold us up. */
	fd = openat(at.dir, at.name,
		    O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
	lpf_at_close(&at);
	if (fd < 0)
		return -1;
	if (fstat(fd, &st) || !S_ISREG(st.st_mode)) {
		close(fd);
		errno = EINVAL;
		return -1;
	}
	return fd;
}

int lpf_sha(const lp_ctx *lp, const char *path, char hex[LP_SHA_HEX])
{
	unsigned char sum[LP_SHA_LEN], *buf;
	struct lp_sha h;
	ssize_t n;
	int fd = lpf_open(lp, path);

	if (fd < 0)
		return -1;
	buf = malloc(LP_COPY_BUF);
	if (!buf || lp_sha_begin(&h)) {
		free(buf);
		close(fd);
		errno = ENOMEM;
		return -1;
	}
	while ((n = read(fd, buf, LP_COPY_BUF)) != 0) {
		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0 || lp_sha_add(&h, buf, (size_t)n)) {
			int e = n < 0 ? errno : EIO;

			lp_sha_drop(&h);
			free(buf);
			close(fd);
			errno = e;
			return -1;
		}
	}
	free(buf);
	close(fd);
	if (lp_sha_end(&h, sum)) {
		errno = EIO;
		return -1;
	}
	lp_hex(hex, sum, LP_SHA_LEN);
	return 0;
}

int lpf_read(lp_ctx *lp, const char *path, size_t max, char **data, size_t *n)
{
	struct lp_buf b = { 0 };
	char *buf;
	int fd = lpf_open(lp, path);
	ssize_t r = 0;

	*data = NULL;
	*n = 0;
	if (fd < 0) {
		if (errno == ENOENT)
			return LP_ENOTFOUND;
		return lp_fail_sys(lp, "%s", path);
	}
	buf = malloc(LP_COPY_BUF);
	if (!buf) {
		close(fd);
		return lp_nomem(lp);
	}
	lp_buf_add(&b, "", 0);
	while (b.len <= max && (r = read(fd, buf, LP_COPY_BUF)) != 0) {
		if (r < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		lp_buf_add(&b, buf, (size_t)r);
	}
	free(buf);
	if (r < 0) {
		int st = lp_fail_sys(lp, "%s", path);

		close(fd);
		lp_buf_free(&b);
		return st;
	}
	close(fd);
	if (b.failed) {
		lp_buf_free(&b);
		return lp_nomem(lp);
	}
	if (b.len > max) {
		lp_buf_free(&b);
		return lp_fail(lp, LP_EFORMAT, "%s: too large", path);
	}
	*data = b.p;
	*n = b.len;
	return LP_OK;
}

static int list_fd(int dir, const char *name, struct lp_strings *out)
{
	int fd = openat(dir, name,
			O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
	struct dirent *d;
	DIR *dp;

	if (fd < 0)
		return -1;
	dp = fdopendir(fd);
	if (!dp) {
		close(fd);
		return -1;
	}
	for (;;) {
		errno = 0;
		d = readdir(dp);
		if (!d)
			break;
		if (!strcmp(d->d_name, ".") || !strcmp(d->d_name, ".."))
			continue;
		if (lp_strings_add(out, d->d_name)) {
			errno = ENOMEM;
			break;
		}
	}
	if (errno) {
		int e = errno;

		closedir(dp);
		lp_strings_free(out);
		errno = e;
		return -1;
	}
	closedir(dp);
	lp_strings_sort(out);
	return 0;
}

int lpf_list(const lp_ctx *lp, const char *path, struct lp_strings *out)
{
	int fd = lpf_dir(lp->rootfd, path, NULL), r;

	memset(out, 0, sizeof(*out));
	if (fd < 0)
		return -1;
	r = list_fd(fd, ".", out);
	close(fd);
	return r;
}

int lpf_dev(const lp_ctx *lp, const char *path, dev_t *dev,
	    char top[LP_PATH_MAX])
{
	char tmp[LP_PATH_MAX];
	int found = 0;

	if (path[0] != '/' || strlen(path) >= sizeof(tmp)) {
		errno = EINVAL;
		return -1;
	}
	strcpy(tmp, path);
	while (tmp[1]) {
		char *s = strrchr(tmp, '/');
		struct stat st;
		int fd, r;

		s[s == tmp] = '\0';	/* "/x" becomes "/" */
		fd = lpf_dir(lp->rootfd, tmp, NULL);
		if (fd < 0) {
			if (errno != ENOENT)
				return -1;
			continue;
		}
		r = fstat(fd, &st);
		close(fd);
		if (r)
			return -1;
		if (found && st.st_dev != *dev)
			break;
		found = 1;
		*dev = st.st_dev;
		if (!top)
			break;
		strcpy(top, tmp);
	}
	return found ? 0 : -1;
}

char *lpf_host_path(const lp_ctx *lp, const char *path)
{
	return lp_fmt("%s%s", lp->root, path);
}

/* --- changing --------------------------------------------------------------------- */

int lpf_rename(const lp_ctx *lp, const char *from, const char *to)
{
	struct lp_at a, b;
	int r = -1;

	if (lpf_at(lp, from, &a))
		return -1;
	if (lpf_at(lp, to, &b) == 0) {
		r = lps_rename(a.dir, a.name, b.dir, b.name);
		lpf_at_close(&b);
	}
	lpf_at_close(&a);
	return r;
}

int lpf_symlink(const lp_ctx *lp, const char *text, const char *path)
{
	struct lp_at at;
	int r;

	if (lpf_at(lp, path, &at))
		return -1;
	r = lps_symlink(text, at.dir, at.name);
	lpf_at_close(&at);
	return r;
}

int lpf_unlink(const lp_ctx *lp, const char *path)
{
	struct lp_at at;
	int r;

	if (lpf_at(lp, path, &at))
		return -1;
	r = lps_unlink(at.dir, at.name, 0);
	lpf_at_close(&at);
	return r;
}

int lpf_mkdir(const lp_ctx *lp, const char *path, unsigned mode)
{
	struct lp_at at;
	int r;

	if (lpf_at(lp, path, &at))
		return -1;
	r = lps_mkdir(at.dir, at.name, mode);
	lpf_at_close(&at);
	return r;
}

static int right_mode(int dir, unsigned mode)
{
	struct stat st;

	if (fstat(dir, &st))
		return -1;
	return (st.st_mode & 07777) == mode ? 0 : lps_chmod_dir(dir, mode);
}

int lpf_mkdirs(const lp_ctx *lp, const char *path, unsigned mode)
{
	char tmp[LP_PATH_MAX];
	char *p = tmp;

	if (strlen(path) >= sizeof(tmp)) {
		errno = ENAMETOOLONG;
		return -1;
	}
	strcpy(tmp, path);
	while (p) {
		int fd;

		p = strchr(p + 1, '/');
		if (p)
			*p = '\0';
		fd = lpf_dir(lp->rootfd, tmp, NULL);
		if (fd >= 0) {
			int bad = !p && right_mode(fd, mode), e = errno;

			close(fd);
			errno = e;
			if (bad)
				return -1;
		} else if (errno != ENOENT ||
			   (lpf_mkdir(lp, tmp, p ? 0755 : mode) &&
			    errno != EEXIST)) {
			return -1;
		}
		if (p)
			*p = '/';
	}
	return 0;
}

int lpf_rmdir(const lp_ctx *lp, const char *path)
{
	struct lp_at at;
	int r;

	if (lpf_at(lp, path, &at))
		return -1;
	r = lps_unlink(at.dir, at.name, AT_REMOVEDIR);
	lpf_at_close(&at);
	return r;
}

int lpf_sync_dir(const lp_ctx *lp, const char *path)
{
	int p = lpf_dir(lp->rootfd, path, NULL), fd, r;

	if (p < 0)
		return -1;
	fd = openat(p, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	close(p);
	if (fd < 0)
		return -1;
	r = lps_fsync(fd);
	close(fd);
	return r;
}

static int rmtree_at(int dir, const char *name)
{
	struct lp_strings names = { 0 };
	struct stat st;
	int fd, r = 0;

	if (fstatat(dir, name, &st, AT_SYMLINK_NOFOLLOW))
		return errno == ENOENT ? 0 : -1;
	if (!S_ISDIR(st.st_mode))
		return lps_unlink(dir, name, 0);
	if (list_fd(dir, name, &names))
		return -1;
	fd = openat(dir, name, DIR_FLAGS);
	if (fd < 0) {
		lp_strings_free(&names);
		return -1;
	}
	for (size_t i = 0; i < names.n && !r; i++)
		r = rmtree_at(fd, names.v[i]);
	close(fd);
	lp_strings_free(&names);
	return r ? r : lps_unlink(dir, name, AT_REMOVEDIR);
}

int lpf_rmtree(const lp_ctx *lp, const char *path)
{
	struct lp_at at;
	int r;

	if (lpf_at(lp, path, &at))
		return errno == ENOENT ? 0 : -1;
	r = rmtree_at(at.dir, at.name);
	lpf_at_close(&at);
	return r;
}

int lpf_replace(const lp_ctx *lp, const char *path, const void *data, size_t n,
		unsigned mode)
{
	char tmp[270];
	struct lp_at at;
	int fd, r = -1;

	if (lpf_at(lp, path, &at))
		return -1;
	snprintf(tmp, sizeof(tmp), "%.240s.lpkg-tmp", at.name);
	if (unlinkat(at.dir, tmp, 0) && errno != ENOENT) {
		lpf_at_close(&at);
		return -1;
	}
	fd = lps_create(at.dir, tmp, 0600);
	if (fd >= 0) {
		r = lps_write(fd, data, n);
		if (!r)
			r = lps_chmod(fd, mode);
		if (!r)
			r = lps_fsync(fd);
		if (close(fd))
			r = -1;
		if (!r)
			r = lps_rename(at.dir, tmp, at.dir, at.name);
		if (r) {
			int e = errno;

			unlinkat(at.dir, tmp, 0);
			errno = e;
		}
	}
	lpf_at_close(&at);
	if (!r) {
		char dir[LP_PATH_MAX];
		char *s;

		strcpy(dir, path);
		s = strrchr(dir, '/');
		s[s == dir] = '\0';
		r = lpf_sync_dir(lp, dir);
	}
	return r;
}

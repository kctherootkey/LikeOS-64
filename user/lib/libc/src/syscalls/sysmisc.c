/*
 * Smaller interfaces: exec variants, access checks with the effective IDs,
 * configuration strings, file and memory advice, the large-file names,
 * moving data through pipes, reading another process's memory, CPU sets of
 * any size, and the calls for facilities this system does not have.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <stdarg.h>
#include <stdint.h>
#include <limits.h>
#include <sched.h>
#include <sys/stat.h>
#include <sys/vfs.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <sys/mman.h>
#include <sys/fsuid.h>
#include <sys/personality.h>
#include <sys/quota.h>
#include <sys/fanotify.h>
#include "syscall.h"

/* ---- access with the effective IDs ------------------------------------ */

int eaccess(const char *path, int mode)
{
	return faccessat(AT_FDCWD, path, mode, AT_EACCESS);
}

int euidaccess(const char *path, int mode)
{
	return faccessat(AT_FDCWD, path, mode, AT_EACCESS);
}

/* ---- exec variants ---------------------------------------------------- */

int execle(const char *pathname, const char *arg, ...)
{
	va_list ap;
	int argc = 1;
	char *const *envp;

	va_start(ap, arg);
	while (va_arg(ap, const char *) != NULL)
		argc++;
	va_end(ap);

	char *argv[argc + 1];
	argv[0] = (char *)arg;
	va_start(ap, arg);
	for (int i = 1; i <= argc; i++)
		argv[i] = va_arg(ap, char *);
	envp = va_arg(ap, char *const *);
	va_end(ap);

	return execve(pathname, argv, envp);
}

/* The program open on `fd', reached through its /proc/self/fd entry. */
int fexecve(int fd, char *const argv[], char *const envp[])
{
	char path[40];

	if (fd < 0) {
		errno = EBADF;
		return -1;
	}
	snprintf(path, sizeof(path), "/proc/self/fd/%d", fd);
	execve(path, argv, envp);
	if (errno == ENOENT)
		errno = EBADF; /* no such descriptor */
	return -1;
}

/* ---- facilities this system does not have ----------------------------- */

/* No process accounting is kept. */
int acct(const char *filename)
{
	(void)filename;
	errno = ENOSYS;
	return -1;
}

/* No filesystem keeps quotas. */
int quotactl(int cmd, const char *special, int id, char *addr)
{
	(void)cmd;
	(void)special;
	(void)id;
	(void)addr;
	errno = ENOSYS;
	return -1;
}

/* No fanotify: inotify is the file-event interface here. */
int fanotify_init(unsigned int flags, unsigned int event_f_flags)
{
	(void)flags;
	(void)event_f_flags;
	errno = ENOSYS;
	return -1;
}

int fanotify_mark(int fanotify_fd, unsigned int flags, uint64_t mask,
		  int dirfd, const char *pathname)
{
	(void)fanotify_fd;
	(void)flags;
	(void)mask;
	(void)dirfd;
	(void)pathname;
	errno = ENOSYS;
	return -1;
}

/* A kernel without the call has one execution domain, the native one with no
 * flags: there it can be asked about and set to itself, nothing else. */
int personality(unsigned long persona)
{
	long ret = syscall1(SYS_PERSONALITY, (long)persona);

	if (ret >= 0)
		return (int)ret;
	if (ret != -ENOSYS) {
		errno = (int)-ret;
		return -1;
	}
	if (persona == 0xffffffffUL || persona == PER_LINUX)
		return PER_LINUX;
	errno = EINVAL;
	return -1;
}

/* Permission checks use the effective IDs; there is no separate
 * filesystem ID.  The return value is the previous filesystem ID, which is
 * the effective one, and stays so. */
int setfsuid(uid_t fsuid)
{
	(void)fsuid;
	return (int)geteuid();
}

int setfsgid(gid_t fsgid)
{
	(void)fsgid;
	return (int)getegid();
}

/* The scheduler has no nice levels (see getpriority()): the value stays 0.
 * Asking for a better one still needs privilege. */
int nice(int inc)
{
	if (inc < 0 && geteuid() != 0) {
		errno = EPERM;
		return -1;
	}
	return 0;
}

/* ---- configuration strings -------------------------------------------- */

size_t confstr(int name, char *buf, size_t len)
{
	const char *v;
	size_t n;

	switch (name) {
	case _CS_PATH:
		v = "/usr/bin:/bin";
		break;
	case _CS_POSIX_V5_WIDTH_RESTRICTED_ENVS:
		v = "XBS5_LP64_OFF64";
		break;
	case _CS_POSIX_V6_WIDTH_RESTRICTED_ENVS:
		v = "POSIX_V6_LP64_OFF64";
		break;
	case _CS_POSIX_V7_WIDTH_RESTRICTED_ENVS:
		v = "POSIX_V7_LP64_OFF64";
		break;
	case _CS_POSIX_V6_LP64_OFF64_CFLAGS:
	case _CS_POSIX_V6_LP64_OFF64_LDFLAGS:
	case _CS_POSIX_V7_LP64_OFF64_CFLAGS:
	case _CS_POSIX_V7_LP64_OFF64_LDFLAGS:
		v = "-m64";
		break;
	case _CS_POSIX_V6_LP64_OFF64_LIBS:
	case _CS_POSIX_V6_LP64_OFF64_LINTFLAGS:
	case _CS_POSIX_V7_LP64_OFF64_LIBS:
	case _CS_POSIX_V7_LP64_OFF64_LINTFLAGS:
	case _CS_V6_ENV:
	case _CS_V7_ENV:
		v = "";
		break;
	default:
		/* The 32-bit and big-offset environments are valid names
		 * for environments this system does not provide: empty. */
		if (name >= _CS_POSIX_V6_ILP32_OFF32_CFLAGS &&
		    name <= _CS_POSIX_V7_LPBIG_OFFBIG_LINTFLAGS) {
			v = "";
			break;
		}
		errno = EINVAL;
		return 0;
	}
	n = strlen(v) + 1;
	if (buf && len) {
		size_t c = n < len ? n : len;
		memcpy(buf, v, c - 1);
		buf[c - 1] = '\0';
	}
	return n;
}

/* ---- times ------------------------------------------------------------ */

static void tv_to_ts(const struct timeval tv[2], struct timespec ts[2])
{
	for (int i = 0; i < 2; i++) {
		if (!tv) {
			ts[i].tv_sec = 0;
			ts[i].tv_nsec = UTIME_NOW;
		} else {
			ts[i].tv_sec = tv[i].tv_sec;
			ts[i].tv_nsec = (long)tv[i].tv_usec * 1000;
		}
	}
}

int futimes(int fd, const struct timeval tv[2])
{
	struct timespec ts[2];

	tv_to_ts(tv, ts);
	return futimens(fd, ts);
}

/* utimes() on the link itself, not its target. */
int lutimes(const char *path, const struct timeval tv[2])
{
	struct timespec ts[2];

	tv_to_ts(tv, ts);
	return utimensat(AT_FDCWD, path, ts, AT_SYMLINK_NOFOLLOW);
}

/* ---- advice ------------------------------------------------------------ */

/* Checked as the interface requires, then not acted on: the page cache
 * reads ahead and evicts by its own rules. */
int posix_fadvise(int fd, off_t offset, off_t len, int advice)
{
	struct stat st;
	int saved = errno;
	int err = 0;

	(void)offset;
	if (advice < POSIX_FADV_NORMAL || advice > POSIX_FADV_NOREUSE ||
	    len < 0)
		return EINVAL;
	if (fstat(fd, &st) != 0)
		err = errno;
	else if (S_ISFIFO(st.st_mode))
		err = ESPIPE;
	errno = saved;
	return err;
}

/* POSIX_MADV_DONTNEED must keep the data, unlike MADV_DONTNEED, so no
 * advice changes anything here. */
int posix_madvise(void *addr, size_t len, int advice)
{
	(void)len;
	if (advice < POSIX_MADV_NORMAL || advice > POSIX_MADV_DONTNEED)
		return EINVAL;
	if ((uintptr_t)addr & 4095u)
		return EINVAL;
	return 0;
}

/* ---- large-file names: off_t is already 64 bits ----------------------- */

int stat64(const char *path, struct stat64 *st)
{
	return stat(path, (struct stat *)st);
}

int lstat64(const char *path, struct stat64 *st)
{
	return lstat(path, (struct stat *)st);
}

int fstat64(int fd, struct stat64 *st)
{
	return fstat(fd, (struct stat *)st);
}

int fstatat64(int dirfd, const char *path, struct stat64 *st, int flags)
{
	return fstatat(dirfd, path, (struct stat *)st, flags);
}

int statfs64(const char *path, struct statfs64 *buf)
{
	return statfs(path, (struct statfs *)buf);
}

int fstatfs64(int fd, struct statfs64 *buf)
{
	return fstatfs(fd, (struct statfs *)buf);
}

/* ---- pipes ------------------------------------------------------------- */

ssize_t splice(int fd_in, off_t *off_in, int fd_out, off_t *off_out,
	       size_t len, unsigned int flags)
{
	long ret = syscall6(SYS_SPLICE, fd_in, (long)off_in, fd_out,
			    (long)off_out, (long)len, (long)flags);
	if (ret < 0) {
		errno = (int)-ret;
		return -1;
	}
	return (ssize_t)ret;
}

ssize_t tee(int fd_in, int fd_out, size_t len, unsigned int flags)
{
	long ret = syscall4(SYS_TEE, fd_in, fd_out, (long)len, (long)flags);
	if (ret < 0) {
		errno = (int)-ret;
		return -1;
	}
	return (ssize_t)ret;
}

ssize_t vmsplice(int fd, const struct iovec *iov, size_t nr_segs,
		 unsigned int flags)
{
	long ret = syscall4(SYS_VMSPLICE, fd, (long)iov, (long)nr_segs,
			    (long)flags);
	if (ret < 0) {
		errno = (int)-ret;
		return -1;
	}
	return (ssize_t)ret;
}

/* ---- another process's memory ----------------------------------------- */

/* Read through /proc/<pid>/mem, which grants access by the same rule as
 * ptrace.  The remote ranges are read in order into the local ones; the
 * call returns what was read before the first unreadable byte, or fails
 * if not even the first could be read. */
ssize_t process_vm_readv(pid_t pid, const struct iovec *local_iov,
			 unsigned long liovcnt,
			 const struct iovec *remote_iov,
			 unsigned long riovcnt, unsigned long flags)
{
	char path[40];
	unsigned long li = 0, ri;
	size_t loff = 0;
	ssize_t total = 0;
	int fd;

	if (flags || liovcnt > UIO_MAXIOV || riovcnt > UIO_MAXIOV) {
		errno = EINVAL;
		return -1;
	}
	snprintf(path, sizeof(path), "/proc/%d/mem", (int)pid);
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		if (errno == ENOENT)
			errno = ESRCH;
		else if (errno == EACCES)
			errno = EPERM;
		return -1;
	}
	for (ri = 0; ri < riovcnt; ri++) {
		uintptr_t raddr = (uintptr_t)remote_iov[ri].iov_base;
		size_t rleft = remote_iov[ri].iov_len;

		while (rleft > 0) {
			size_t n;
			ssize_t r;

			while (li < liovcnt && loff == local_iov[li].iov_len) {
				li++;
				loff = 0;
			}
			if (li == liovcnt)
				goto out;
			n = local_iov[li].iov_len - loff;
			if (n > rleft)
				n = rleft;
			r = pread(fd, (char *)local_iov[li].iov_base + loff, n,
				  (off_t)raddr);
			if (r <= 0) {
				if (total == 0) {
					int e = r < 0 ? errno : EFAULT;
					if (e == EIO)
						e = EFAULT;
					else if (e == EACCES)
						e = EPERM;
					close(fd);
					errno = e;
					return -1;
				}
				goto out;
			}
			total += r;
			loff += (size_t)r;
			raddr += (uintptr_t)r;
			rleft -= (size_t)r;
		}
	}
out:
	close(fd);
	return total;
}

/* /proc/<pid>/mem has no write side here. */
ssize_t process_vm_writev(pid_t pid, const struct iovec *local_iov,
			  unsigned long liovcnt,
			  const struct iovec *remote_iov,
			  unsigned long riovcnt, unsigned long flags)
{
	(void)pid;
	(void)local_iov;
	(void)liovcnt;
	(void)remote_iov;
	(void)riovcnt;
	(void)flags;
	errno = ENOSYS;
	return -1;
}

/* ---- CPU sets of any size --------------------------------------------- */

cpu_set_t *__sched_cpualloc(size_t count)
{
	return malloc(CPU_ALLOC_SIZE(count));
}

void __sched_cpufree(cpu_set_t *set)
{
	free(set);
}

int __sched_cpucount(size_t setsize, const cpu_set_t *set)
{
	const unsigned char *p = (const unsigned char *)set;
	int n = 0;

	/* Counted by hand: the compiler's popcount is a libgcc call here. */
	for (size_t i = 0; i < setsize; i++)
		for (unsigned v = p[i]; v; v &= v - 1)
			n++;
	return n;
}

int __sched_cpuequal(size_t setsize, const cpu_set_t *a, const cpu_set_t *b)
{
	return memcmp(a, b, setsize) == 0;
}

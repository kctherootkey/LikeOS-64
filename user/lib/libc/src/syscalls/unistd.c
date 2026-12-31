/*
 * Copyright (C) 2026 The LikeOS Project
 */

#include <elf.h>
#include <sys/procinfo.h>
#include <unistd.h>
#include <stdio.h>    /* snprintf: fchdir builds a /dev/fd path */
#include <errno.h>
#include "../pthread/pthread_internal.h"
#include <limits.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/timeb.h>
#include <sys/utsname.h>
#include <time.h>
#include <sys/times.h>
#include <sched.h>
#include <stdarg.h>
#include <string.h>
#include <stdlib.h>
#include <fcntl.h>
#include <sys/resource.h>
#include <fcntl.h>
#include <stdarg.h>
#include <signal.h>
#include <sys/reboot.h>
#include <sys/vfs.h>
#include <sys/statvfs.h>
#include <termios.h>
#include <sys/ioctl.h>
#include <sys/sysinfo.h>
#include <sys/klog.h>
#include <sys/xattr.h>
#include <dirent.h>
#include "syscall.h"
#include "../misc/vdso.h"

static long nofile_limit(void);

/* Fallback errno for contexts with no thread control block: a statically
 * linked program whose loader reserved none, or anything running before
 * __pthread_init.  Named, not `errno', because <errno.h> now makes that an
 * expression rather than an object. */
int __errno_fallback = 0;

/* POSIX requires errno to be thread-local.  The thread control block the
 * loader installs at %fs holds this thread's copy; the self pointer at
 * offset 0 is what proves a block is actually there, since %fs may be
 * unset or point at unrelated memory before threading is initialised. */
int *__errno_location(void)
{
	struct __pthread *tcb;

	__asm__ volatile("mov %%fs:0, %0" : "=r"(tcb));
	if (!tcb || tcb->self != tcb)
		return &__errno_fallback;
	return &tcb->errno_val;
}

int open(const char *pathname, int flags, ...)
{
	/* The creation mode has to be forwarded.  It was hardcoded to 0 with a
	 * comment about there being no create support -- but O_CREAT does work,
	 * so every file created through open() ignored the mode the caller
	 * asked for.  mkstemp() passes 0600 for privacy and got none of it. */
	long mode = 0;
	if (flags & O_CREAT) {
		va_list ap;
		va_start(ap, flags);
		mode = va_arg(ap, long);
		va_end(ap);
	}
	long ret = syscall3(SYS_OPEN, (long)pathname, flags, mode);
	if (ret < 0) {
		errno = -ret;
		return -1;
	}
	return ret;
}

int openat(int dirfd, const char *pathname, int flags, ...)
{
	long mode = 0;
	if (flags & O_CREAT) {
		va_list ap;
		va_start(ap, flags);
		mode = va_arg(ap, long);
		va_end(ap);
	}
	long ret = syscall4(SYS_OPENAT, dirfd, (long)pathname, flags, mode);
	if (ret < 0) {
		errno = -ret;
		return -1;
	}
	return ret;
}

ssize_t read(int fd, void *buf, size_t count)
{
	long ret = syscall3(SYS_READ, fd, (long)buf, count);
	if (ret < 0) {
		errno = -ret;
		return -1;
	}
	return ret;
}

ssize_t write(int fd, const void *buf, size_t count)
{
	long ret = syscall3(SYS_WRITE, fd, (long)buf, count);
	if (ret < 0) {
		errno = -ret;
		return -1;
	}
	return ret;
}

int close(int fd)
{
	long ret = syscall1(SYS_CLOSE, fd);
	if (ret < 0) {
		errno = -ret;
		return -1;
	}
	return ret;
}

int pipe(int pipefd[2])
{
	long ret = syscall1(SYS_PIPE, (long)pipefd);
	if (ret < 0) {
		errno = -ret;
		return -1;
	}
	return ret;
}

int access(const char *path, int mode)
{
	return faccessat(AT_FDCWD, path, mode, 0);
}

int faccessat(int dirfd, const char *path, int mode, int flags)
{
	long ret = syscall4(SYS_FACCESSAT, dirfd, (long)path, mode, flags);
	if (ret < 0) {
		errno = -ret;
		return -1;
	}
	return 0;
}

int chdir(const char *path)
{
	long ret = syscall1(SYS_CHDIR, (long)path);
	if (ret < 0) {
		errno = -ret;
		return -1;
	}
	return 0;
}

int chroot(const char *path)
{
	long ret = syscall1(SYS_CHROOT, (long)path);
	if (ret < 0) {
		errno = -ret;
		return -1;
	}
	return 0;
}

char *getcwd(char *buf, size_t size)
{
	/* buf == NULL asks us to allocate (the widely-used extension, and what
	 * a shell calls: bash uses getcwd(0, 0) for every prompt and after
	 * every cd).  Passing the NULL straight to the kernel made it fail
	 * with EFAULT, which surfaced as
	 *   "shell-init: error retrieving current directory: getcwd: cannot
	 *    access parent directories: Bad address".
	 * size == 0 with a buffer means "how big?" and is EINVAL, as specified;
	 * size == 0 with no buffer means "as large as needed". */
	if (!buf) {
		char tmp[PATH_MAX];
		long r = syscall2(SYS_GETCWD, (long)tmp, sizeof(tmp));
		if (r < 0) {
			errno = -r;
			return NULL;
		}
		size_t need = strlen(tmp) + 1;
		if (size != 0 && need > size) {
			errno = ERANGE;
			return NULL;
		}
		char *out = malloc(size != 0 ? size : need);
		if (!out) {
			errno = ENOMEM;
			return NULL;
		}
		memcpy(out, tmp, need);
		return out;
	}
	if (size == 0) {
		errno = EINVAL;
		return NULL;
	}
	long ret = syscall2(SYS_GETCWD, (long)buf, size);
	if (ret < 0) {
		errno = -ret;
		return NULL;
	}
	return (char *)ret;
}

int stat(const char *path, struct stat *st)
{
	long ret = syscall2(SYS_STAT, (long)path, (long)st);
	if (ret < 0) {
		errno = -ret;
		return -1;
	}
	return 0;
}

int lstat(const char *path, struct stat *st)
{
	long ret = syscall2(SYS_LSTAT, (long)path, (long)st);
	if (ret < 0) {
		errno = -ret;
		return -1;
	}
	return 0;
}

int fstat(int fd, struct stat *st)
{
	long ret = syscall2(SYS_FSTAT, fd, (long)st);
	if (ret < 0) {
		errno = -ret;
		return -1;
	}
	return 0;
}

int fstatat(int dirfd, const char *path, struct stat *st, int flags)
{
	long ret = syscall4(SYS_FSTATAT, dirfd, (long)path, (long)st, flags);
	if (ret < 0) {
		errno = -ret;
		return -1;
	}
	return 0;
}

int statfs(const char *path, struct statfs *buf)
{
	long ret = syscall2(SYS_STATFS, (long)path, (long)buf);
	if (ret < 0) {
		errno = -ret;
		return -1;
	}
	return 0;
}

int fstatfs(int fd, struct statfs *buf)
{
	long ret = syscall2(SYS_FSTATFS, fd, (long)buf);
	if (ret < 0) {
		errno = -ret;
		return -1;
	}
	return 0;
}

/* statvfs/fstatvfs: the POSIX filesystem-statistics interface.  The kernel
 * only exposes the BSD statfs layout, so translate it into the statvfs one
 * that callers (df, sftp-server) expect.  f_frsize falls back to the block
 * size, and f_favail mirrors f_ffree (no root reservation on inodes). */
static void statfs_to_statvfs(const struct statfs *s, struct statvfs *v)
{
	v->f_bsize = s->f_bsize;
	v->f_frsize = s->f_frsize ? s->f_frsize : s->f_bsize;
	v->f_blocks = s->f_blocks;
	v->f_bfree = s->f_bfree;
	v->f_bavail = s->f_bavail;
	v->f_files = s->f_files;
	v->f_ffree = s->f_ffree;
	v->f_favail = s->f_ffree;
	v->f_fsid = 0;
	v->f_flag = s->f_flags;
	v->f_namemax = s->f_namelen;
}

int statvfs(const char *path, struct statvfs *buf)
{
	struct statfs sf;
	if (statfs(path, &sf) != 0)
		return -1;
	statfs_to_statvfs(&sf, buf);
	return 0;
}

int fstatvfs(int fd, struct statvfs *buf)
{
	struct statfs sf;
	if (fstatfs(fd, &sf) != 0)
		return -1;
	statfs_to_statvfs(&sf, buf);
	return 0;
}

off_t lseek(int fd, off_t offset, int whence)
{
	long ret = syscall3(SYS_LSEEK, fd, offset, whence);
	if (ret < 0) {
		errno = -ret;
		return -1;
	}
	return ret;
}

pid_t getpid(void)
{
	return syscall0(SYS_GETPID);
}

pid_t getppid(void)
{
	return syscall0(SYS_GETPPID);
}

uid_t getuid(void)
{
	return (uid_t)syscall0(SYS_GETUID);
}
uid_t geteuid(void)
{
	return (uid_t)syscall0(SYS_GETEUID);
}
gid_t getgid(void)
{
	return (gid_t)syscall0(SYS_GETGID);
}
gid_t getegid(void)
{
	return (gid_t)syscall0(SYS_GETEGID);
}

/* A uid_t or gid_t argument goes to the kernel as the int it always was:
 * (uid_t)-1 ("leave unchanged") arrives sign-extended, exactly as before
 * the parameters were typed uid_t/gid_t. */
#define ID_ARG(x) ((long)(int)(x))

int setuid(uid_t uid)
{
	long ret = syscall1(SYS_SETUID, ID_ARG(uid));
	if (ret < 0) {
		errno = -ret;
		return -1;
	}
	return 0;
}

int seteuid(uid_t uid)
{
	long ret = syscall1(SYS_SETEUID, ID_ARG(uid));
	if (ret < 0) {
		errno = -ret;
		return -1;
	}
	return 0;
}

int setgid(gid_t gid)
{
	long ret = syscall1(SYS_SETGID, ID_ARG(gid));
	if (ret < 0) {
		errno = -ret;
		return -1;
	}
	return 0;
}

int setegid(gid_t gid)
{
	long ret = syscall1(SYS_SETEGID, ID_ARG(gid));
	if (ret < 0) {
		errno = -ret;
		return -1;
	}
	return 0;
}

int setresuid(uid_t ruid, uid_t euid, uid_t suid)
{
	long ret = syscall3(SYS_SETRESUID, ID_ARG(ruid), ID_ARG(euid),
			    ID_ARG(suid));
	if (ret < 0) {
		errno = -ret;
		return -1;
	}
	return 0;
}

int setresgid(gid_t rgid, gid_t egid, gid_t sgid)
{
	long ret = syscall3(SYS_SETRESGID, ID_ARG(rgid), ID_ARG(egid),
			    ID_ARG(sgid));
	if (ret < 0) {
		errno = -ret;
		return -1;
	}
	return 0;
}

int getresuid(uid_t *ruid, uid_t *euid, uid_t *suid)
{
	long ret = syscall3(SYS_GETRESUID, (long)ruid, (long)euid, (long)suid);
	if (ret < 0) {
		errno = -ret;
		return -1;
	}
	return 0;
}

int getresgid(gid_t *rgid, gid_t *egid, gid_t *sgid)
{
	long ret = syscall3(SYS_GETRESGID, (long)rgid, (long)egid, (long)sgid);
	if (ret < 0) {
		errno = -ret;
		return -1;
	}
	return 0;
}

int getgroups(int size, gid_t list[])
{
	long ret = syscall2(SYS_GETGROUPS, size, (long)list);
	if (ret < 0) {
		errno = -ret;
		return -1;
	}
	return (int)ret;
}

int setgroups(int size, const gid_t *list)
{
	long ret = syscall2(SYS_SETGROUPS, size, (long)list);
	if (ret < 0) {
		errno = -ret;
		return -1;
	}
	return 0;
}

/* Allocator fork hooks (src/malloc/malloc.c).  The allocator's locks must be
 * held across fork so the child never inherits a lock left locked by another
 * thread mid-allocation. */
extern void __malloc_fork_prepare(void);
extern void __malloc_fork_parent(void);
extern void __malloc_fork_child(void);
/* Pthread fork hooks (src/pthread/pthread.c) — same protocol for the thread
 * list / TSD / zombie-stack locks, plus child-side reinitialisation to a
 * single-threaded state.  Without these, a child forked while another thread
 * held __thread_list_lock (e.g. inside pthread_exit's detached cleanup)
 * inherited the lock in the held state and spun forever in its own
 * pthread_exit. */
extern void __pthread_fork_prepare(void);
extern void __pthread_fork_parent(void);
extern void __pthread_fork_child(void);

/* Environment fork hooks (src/stdlib/env.c): its lock is taken outermost of
 * the libc's own, since setenv allocates while holding it. */
extern void __env_fork_prepare(void);
extern void __env_fork_parent(void);
extern void __env_fork_child(void);

extern void __atfork_run_prepare(void);
extern void __atfork_run_parent(void);
extern void __atfork_run_child(void);

/* The dynamic loader's own state in the child (absent in a static
 * program). */
extern void _rtld_fork_child(int parent_tid) __attribute__((weak));

pid_t fork(void)
{
	/* Application atfork handlers outermost, then the libc's own.
	 * Lock order: environment, then pthread, then malloc inside (setenv
	 * and pthread code allocate; the allocator never calls into either).
	 * Released in reverse. */
	__atfork_run_prepare();
	__env_fork_prepare();
	__pthread_fork_prepare();
	__malloc_fork_prepare();
	pid_t parent_tid = (pid_t)syscall0(SYS_GETTID);
	long ret = syscall0(SYS_FORK);
	if (ret == 0) {
		if (_rtld_fork_child)
			_rtld_fork_child(parent_tid);
		__malloc_fork_child();
		__pthread_fork_child();
		__env_fork_child();
		__atfork_run_child();
	} else {
		__malloc_fork_parent();
		__pthread_fork_parent();
		__env_fork_parent();
		__atfork_run_parent();
	}
	if (ret < 0) {
		errno = -ret;
		return -1;
	}
	return ret;
}

int execve(const char *pathname, char *const argv[], char *const envp[])
{
	long ret = syscall3(SYS_EXECVE, (long)pathname, (long)argv, (long)envp);
	if (ret < 0) {
		errno = -ret;
		return -1;
	}
	return ret;
}

int execv(const char *pathname, char *const argv[])
{
	/* The child inherits the environment: environ is the whole of it (see
	 * stdlib/env.c), handed to the kernel as it stands. */
	extern char **environ;
	return execve(pathname, argv, environ);
}

/* A file with neither a binary format nor an interpreter line is a shell
 * script to the PATH-searching exec calls. */
static void exec_as_script(const char *path, char *const argv[],
			   char *const envp[])
{
	int argc = 0;

	while (argv[argc])
		argc++;
	char *nargv[argc + 3];
	nargv[0] = (char *)"sh";
	nargv[1] = (char *)path;
	for (int i = 1; i < argc; i++)
		nargv[i + 1] = argv[i];
	nargv[argc > 0 ? argc + 1 : 2] = NULL;
	execve("/bin/sh", nargv, envp);
}

/* execvp() with the caller's environment.  A name with a slash is run as
 * it is; otherwise each PATH directory is tried in turn (an empty entry is
 * the current directory).  A directory where the file exists but cannot be
 * run makes the final error EACCES rather than ENOENT; any error other than
 * "not here" ends the search. */
int execvpe(const char *file, char *const argv[], char *const envp[])
{
	const char *path, *p;
	size_t flen;
	int seen_eacces = 0;
	char full[PATH_MAX];

	if (!file || !*file) {
		errno = ENOENT;
		return -1;
	}
	if (strchr(file, '/')) {
		execve(file, argv, envp);
		if (errno == ENOEXEC)
			exec_as_script(file, argv, envp);
		return -1;
	}
	path = getenv("PATH");
	if (!path)
		path = "/bin:/usr/local/bin";
	flen = strlen(file);
	if (flen > NAME_MAX) {
		errno = ENAMETOOLONG;
		return -1;
	}
	p = path;
	for (;;) {
		const char *end = p;
		size_t len;

		while (*end && *end != ':')
			end++;
		len = (size_t)(end - p);
		if (len + 1 + flen + 1 <= sizeof(full)) {
			if (len == 0) {
				memcpy(full, file, flen + 1);
			} else {
				memcpy(full, p, len);
				full[len] = '/';
				memcpy(full + len + 1, file, flen + 1);
			}
			execve(full, argv, envp);
			switch (errno) {
			case EACCES:
				seen_eacces = 1;
				break;
			case ENOEXEC:
				exec_as_script(full, argv, envp);
				return -1;
			case ENOENT:
			case ENOTDIR:
			case ESTALE:
			case ENODEV:
			case ETIMEDOUT:
				break;
			default:
				return -1;
			}
		}
		if (!*end)
			break;
		p = end + 1;
	}
	errno = seen_eacces ? EACCES : ENOENT;
	return -1;
}

int execvp(const char *file, char *const argv[])
{
	extern char **environ;
	return execvpe(file, argv, environ);
}

/*
 * End the whole PROCESS -- every thread of it.
 *
 * SYS_EXIT ends only the calling thread; SYS_EXIT_GROUP ends the thread group.
 * exit(), _exit() and _Exit() are all defined to terminate the process, and
 * this used to issue SYS_EXIT: in a threaded program the main thread became an
 * unreapable zombie while its siblings carried on, several of them parked in
 * futex_wait() on a lock the departed thread would never release again.  Claws
 * Mail closing its window left exactly that behind -- a dead leader, three live
 * threads, and a lock file that stopped it ever being started again.
 *
 * A single THREAD exits through __thread_exit() (joinable) or the SYS_EXIT in
 * clone.S's trampoline (detached).  Those are the only two callers that mean
 * one thread, and neither goes through here.
 */
void _exit(int status)
{
	syscall1(SYS_EXIT_GROUP, status);
	__builtin_unreachable();
}

/*
 * End THIS thread only, leaving the rest of the process running.  The counter-
 * part of _exit() above, and the reason that one could not simply be left as
 * SYS_EXIT: pthread_exit() on a joinable thread has to return to the joiner,
 * not take the process down with it.
 */
void __thread_exit(int status)
{
	syscall1(SYS_EXIT, status);
	__builtin_unreachable();
}

int dup(int oldfd)
{
	long ret = syscall1(SYS_DUP, oldfd);
	if (ret < 0) {
		errno = -ret;
		return -1;
	}
	return ret;
}

int dup2(int oldfd, int newfd)
{
	long ret = syscall2(SYS_DUP2, oldfd, newfd);
	if (ret < 0) {
		errno = -ret;
		return -1;
	}
	return ret;
}

int fsync(int fd)
{
	long ret = syscall1(SYS_FSYNC, fd);
	if (ret < 0) {
		errno = -ret;
		return -1;
	}
	return 0;
}

void sync(void)
{
	syscall0(SYS_SYNC);
}

int ftruncate(int fd, off_t length)
{
	long ret = syscall2(SYS_FTRUNCATE, fd, length);
	if (ret < 0) {
		errno = -ret;
		return -1;
	}
	return 0;
}

/* truncate(): there is no path-based truncate syscall, so open the file for
 * writing and use ftruncate().  The permission and existence errors surface
 * from open() exactly as a direct syscall would report them. */
/* creat(): the original way to make a file, kept because POSIX requires it and
 * plenty of code still uses it.  It is exactly open() with the three flags
 * that spell "create it, empty, for writing". */
/* remove(): the C-standard way to delete a name, without the caller having to
 * know whether it is a file or a directory.  unlink() refuses directories, so
 * fall back to rmdir() for those. */
int remove(const char *pathname)
{
	if (!pathname) {
		errno = EINVAL;
		return -1;
	}
	if (unlink(pathname) == 0)
		return 0;
	if (errno == EISDIR || errno == EPERM)
		return rmdir(pathname);
	return -1;
}

int creat(const char *pathname, mode_t mode)
{
	return open(pathname, O_WRONLY | O_CREAT | O_TRUNC, mode);
}

int truncate(const char *path, off_t length)
{
	int fd, rc, saved;

	if (!path) {
		errno = EINVAL;
		return -1;
	}
	fd = open(path, O_WRONLY);
	if (fd < 0)
		return -1;
	rc = ftruncate(fd, length);
	saved = errno;
	close(fd);
	if (rc < 0)
		errno = saved;
	return rc;
}

/* getpriority/setpriority: the scheduler has no nice level, so every process
 * runs at the default priority 0.  Report that honestly and accept a request
 * to change it without pretending to have applied one, rather than failing —
 * callers that lower their own priority treat an error as fatal. */
int getpriority(int which, id_t who)
{
	if (which != PRIO_PROCESS && which != PRIO_PGRP &&
	    which != PRIO_USER) {
		errno = EINVAL;
		return -1;
	}
	(void)who;
	errno = 0;
	return 0;
}

int setpriority(int which, id_t who, int prio)
{
	if (which != PRIO_PROCESS && which != PRIO_PGRP &&
	    which != PRIO_USER) {
		errno = EINVAL;
		return -1;
	}
	if (prio < -20 || prio > 19) {
		errno = EINVAL;
		return -1;
	}
	(void)who;
	return 0;
}

int fcntl(int fd, int cmd, ...)
{
	long arg;
	va_list ap;

	/* The third argument is fetched for EVERY command, not for a list of
	 * the ones known to take one.
	 *
	 * That list is a trap: it silently passes zero for any command missing
	 * from it, so a command whose argument is a POINTER gets NULL and the
	 * call fails with EFAULT -- which looks like a bad address from the
	 * caller rather than a libc that dropped the argument.  The record
	 * locking commands (F_GETLK/F_SETLK/F_SETLKW) were exactly that case.
	 *
	 * Reading an argument a caller did not pass is harmless in this ABI --
	 * va_arg just reads the next register slot, and commands that take none
	 * ignore the value -- and it is what a production libc does. */
	va_start(ap, cmd);
	arg = va_arg(ap, long);
	va_end(ap);

	long ret = syscall3(SYS_FCNTL, fd, cmd, arg);
	if (ret < 0) {
		errno = -ret;
		return -1;
	}
	return (int)ret;
}

int daemon(int nochdir, int noclose)
{
	int fd;

	/* Fork and let the parent go.  Two things come of it: whoever started
	 * us sees the process finish, and the child is guaranteed not to be a
	 * process-group leader -- which setsid() below requires, since a
	 * leader cannot leave the group it leads. */
	switch (fork()) {
	case -1:
		return -1;
	case 0:
		break;
	default:
		/* _exit, not exit: the parent must not run atexit handlers or
		 * flush stdio buffers that the child now also holds a copy of,
		 * or every buffered byte is written twice. */
		_exit(0);
	}

	/* A session of our own, with no controlling terminal.  This is what
	 * "detached" actually means: no SIGHUP when the terminal goes away,
	 * and no SIGINT from somebody else's Ctrl-C. */
	if (setsid() == -1)
		return -1;

	if (!nochdir) {
		/* Leave whatever directory we were started from.  A daemon
		 * holding one open keeps its filesystem busy for as long as it
		 * runs, which is how an unmountable filesystem happens. */
		if (chdir("/") != 0)
			return -1;
	}

	if (!noclose) {
		fd = open("/dev/null", O_RDWR);
		if (fd < 0)
			return -1;
		dup2(fd, STDIN_FILENO);
		dup2(fd, STDOUT_FILENO);
		dup2(fd, STDERR_FILENO);
		/* Only if it is not already one of the three: closing it then
		 * would close the descriptor just installed. */
		if (fd > STDERR_FILENO)
			close(fd);
	}
	return 0;
}

int ioctl(int fd, unsigned long request, ...)
{
	/* One argument is read unconditionally, even for the requests that
	 * take none.  That is what every implementation of this does and it is
	 * safe: on this ABI the value comes out of a register the caller has
	 * either set or left alone, and a request that takes no argument never
	 * looks at what was passed.  Reading it is how the ones that DO take
	 * an argument get it, and the function cannot tell the two apart. */
	va_list ap;
	void *argp;
	long ret;

	va_start(ap, request);
	argp = va_arg(ap, void *);
	va_end(ap);

	ret = syscall3(SYS_IOCTL, fd, request, (long)argp);
	if (ret < 0) {
		errno = -ret;
		return -1;
	}
	return (int)ret;
}

int setpgid(pid_t pid, pid_t pgid)
{
	long ret = syscall2(SYS_SETPGID, pid, pgid);
	if (ret < 0) {
		errno = -ret;
		return -1;
	}
	return 0;
}

pid_t getpgrp(void)
{
	return (pid_t)syscall0(SYS_GETPGRP);
}

pid_t tcgetpgrp(int fd)
{
	long ret = syscall1(SYS_TCGETPGRP, fd);
	if (ret < 0) {
		errno = -ret;
		return -1;
	}
	return (pid_t)ret;
}

int tcsetpgrp(int fd, pid_t pgrp)
{
	long ret = syscall2(SYS_TCSETPGRP, fd, pgrp);
	if (ret < 0) {
		errno = -ret;
		return -1;
	}
	return 0;
}

pid_t setsid(void)
{
	long ret = syscall0(SYS_SETSID);
	if (ret < 0) {
		errno = -ret;
		return (pid_t)-1;
	}
	return (pid_t)ret;
}

pid_t getsid(pid_t pid)
{
	long ret = syscall1(SYS_GETSID, pid);
	if (ret < 0) {
		errno = -ret;
		return (pid_t)-1;
	}
	return (pid_t)ret;
}

pid_t getpgid(pid_t pid)
{
	long ret = syscall1(SYS_GETPGID, pid);
	if (ret < 0) {
		errno = -ret;
		return (pid_t)-1;
	}
	return (pid_t)ret;
}

// Note: kill() is defined in signal.c

pid_t wait(int *status)
{
	return waitpid(-1, status, 0);
}

pid_t wait4(pid_t pid, int *status, int options, struct rusage *rusage)
{
	long ret =
		syscall4(SYS_WAIT4, pid, (long)status, options, (long)rusage);
	if (ret < 0) {
		errno = -ret;
		return -1;
	}
	return ret;
}

pid_t waitpid(pid_t pid, int *status, int options)
{
	// Kernel handles blocking when WNOHANG is not set
	// No need for userspace busy-loop - preemptive kernel blocks until child exits
	// The 4th argument MUST be passed explicitly: SYS_WAIT4 treats it as a
	// `struct rusage *` and writes through it when non-NULL.
	long ret = syscall4(SYS_WAIT4, pid, (long)status, options, 0);
	if (ret >= 0) {
		return ret;
	}
	errno = -ret;
	return -1;
}

/* The break as brk() and sbrk() left it; NULL before the first of them. */
static void *current_brk;

void *sbrk(intptr_t increment)
{
	if (current_brk == NULL) {
		// Get initial brk
		current_brk = (void *)syscall1(SYS_BRK, 0);
	}

	if (increment == 0) {
		return current_brk;
	}

	void *new_brk = (void *)((char *)current_brk + increment);
	void *result = (void *)syscall1(SYS_BRK, (long)new_brk);

	if (result != new_brk) {
		errno = ENOMEM;
		return (void *)-1;
	}

	void *old_brk = current_brk;
	current_brk = result;
	return old_brk;
}

int brk(void *addr)
{
	void *result = (void *)syscall1(SYS_BRK, (long)addr);
	if (result != addr) {
		errno = ENOMEM;
		return -1;
	}
	current_brk = result;
	return 0;
}

// sched_yield moved to sched.c

int gethostname(char *name, size_t len)
{
	long ret = syscall2(SYS_GETHOSTNAME, (long)name, len);
	if (ret < 0) {
		errno = -ret;
		return -1;
	}
	return 0;
}

/* getlogin()/getlogin_r()/setlogin() live in src/pwd/creds.c so they can share
 * the stored login-name state with setlogin(). */

int uname(struct utsname *buf)
{
	long ret = syscall1(SYS_UNAME, (long)buf);
	if (ret < 0) {
		errno = -ret;
		return -1;
	}
	return 0;
}

int gettimeofday(struct timeval *tv, void *tz)
{
	vdso_gettimeofday_t v =
		(vdso_gettimeofday_t)__libc_vdso_sym(VDSO_GETTIMEOFDAY);
	long ret = v ? v(tv, tz) :
		       syscall2(SYS_GETTIMEOFDAY, (long)tv, (long)tz);
	if (ret < 0) {
		errno = -ret;
		return -1;
	}
	return 0;
}

int settimeofday(const struct timeval *tv, const void *tz)
{
	long ret = syscall2(SYS_SETTIMEOFDAY, (long)tv, (long)tz);
	if (ret < 0) {
		errno = -ret;
		return -1;
	}
	return 0;
}

time_t time(time_t *tloc)
{
	vdso_time_t v = (vdso_time_t)__libc_vdso_sym(VDSO_TIME);
	long ret = v ? v((long *)tloc) : syscall1(SYS_TIME, (long)tloc);
	if (ret < 0) {
		errno = -ret;
		return (time_t)-1;
	}
	return (time_t)ret;
}

int ftime(struct timeb *tp)
{
	struct timeval tv;

	if (gettimeofday(&tv, NULL) < 0)
		return -1;
	tp->time = tv.tv_sec;
	tp->millitm = (unsigned short)(tv.tv_usec / 1000);
	tp->timezone = 0;
	tp->dstflag = 0;
	return 0;
}

// Note: alarm() and sleep() are defined in signal.c

int isatty(int fd)
{
	struct termios t;
	/* Try TCGETS ioctl — succeeds only on tty devices */
	int saved_errno = errno;
	int ret = ioctl(fd, TCGETS, &t);
	errno = saved_errno; /* isatty must not clobber errno on success */
	return ret == 0 ? 1 : 0;
}

int unlink(const char *path)
{
	long ret = syscall1(SYS_UNLINK, (long)path);
	if (ret < 0) {
		errno = -ret;
		return -1;
	}
	return 0;
}

/* unlinkat(): remove a name relative to a directory descriptor.
 *
 * With AT_REMOVEDIR it removes a directory, which is how POSIX folds rmdir()
 * into the same call.  One syscall serves both; the kernel applies the same
 * parent write+search and sticky-bit rules as unlink() and rmdir(), so the two
 * spellings cannot drift apart about what is permitted. */
int unlinkat(int dirfd, const char *pathname, int flags)
{
	long ret = syscall3(SYS_UNLINKAT, dirfd, (long)pathname, flags);
	if (ret < 0) {
		errno = -ret;
		return -1;
	}
	return (int)ret;
}

int rename(const char *oldpath, const char *newpath)
{
	long ret = syscall2(SYS_RENAME, (long)oldpath, (long)newpath);
	if (ret < 0) {
		errno = -ret;
		return -1;
	}
	return 0;
}

int mkdir(const char *path, mode_t mode)
{
	long ret = syscall2(SYS_MKDIR, (long)path, mode);
	if (ret < 0) {
		errno = -ret;
		return -1;
	}
	return 0;
}

int rmdir(const char *path)
{
	long ret = syscall1(SYS_RMDIR, (long)path);
	if (ret < 0) {
		errno = -ret;
		return -1;
	}
	return 0;
}

/* Special files: FIFOs, sockets, and (for root) character and block device
 * nodes, kept on the filesystem with their device number. */
int mknodat(int dirfd, const char *path, mode_t mode, dev_t dev)
{
	long ret = syscall4(SYS_MKNODAT, dirfd, (long)path, (long)mode,
			    (long)dev);
	if (ret < 0) {
		errno = -ret;
		return -1;
	}
	return 0;
}

int mknod(const char *path, mode_t mode, dev_t dev)
{
	return mknodat(AT_FDCWD, path, mode, dev);
}

int mkfifo(const char *path, mode_t mode)
{
	return mknod(path, (mode & 07777) | S_IFIFO, 0);
}

int mkfifoat(int dirfd, const char *path, mode_t mode)
{
	return mknodat(dirfd, path, (mode & 07777) | S_IFIFO, 0);
}

static int at_result(long ret)
{
	if (ret < 0) {
		errno = (int)-ret;
		return -1;
	}
	return 0;
}

int fchownat(int dirfd, const char *path, uid_t owner, gid_t group, int flags)
{
	return at_result(syscall5(SYS_FCHOWNAT, dirfd, (long)path,
				  (long)(int)owner, (long)(int)group, flags));
}

int lchown(const char *path, uid_t owner, gid_t group)
{
	return fchownat(AT_FDCWD, path, owner, group, AT_SYMLINK_NOFOLLOW);
}

int linkat(int olddirfd, const char *oldpath, int newdirfd,
	   const char *newpath, int flags)
{
	return at_result(syscall5(SYS_LINKAT, olddirfd, (long)oldpath,
				  newdirfd, (long)newpath, flags));
}

int symlinkat(const char *target, int newdirfd, const char *linkpath)
{
	return at_result(syscall3(SYS_SYMLINKAT, (long)target, newdirfd,
				  (long)linkpath));
}

int mkdirat(int dirfd, const char *path, mode_t mode)
{
	return at_result(syscall3(SYS_MKDIRAT, dirfd, (long)path, (long)mode));
}

int renameat2(int olddirfd, const char *oldpath, int newdirfd,
	      const char *newpath, unsigned int flags)
{
	return at_result(syscall5(SYS_RENAMEAT2, olddirfd, (long)oldpath,
				  newdirfd, (long)newpath, (long)flags));
}

int renameat(int olddirfd, const char *oldpath, int newdirfd,
	     const char *newpath)
{
	return renameat2(olddirfd, oldpath, newdirfd, newpath, 0);
}

int fchmodat(int dirfd, const char *path, mode_t mode, int flags)
{
	return at_result(syscall4(SYS_FCHMODAT, dirfd, (long)path, (long)mode,
				  flags));
}

int syncfs(int fd)
{
	return at_result(syscall1(SYS_SYNCFS, fd));
}

#include <sys/mount.h>

int mount(const char *source, const char *target, const char *fstype,
	  unsigned long flags, const void *data)
{
	return at_result(syscall5(SYS_MOUNT, (long)source, (long)target,
				  (long)fstype, (long)flags, (long)data));
}

int umount2(const char *target, int flags)
{
	return at_result(syscall2(SYS_UMOUNT2, (long)target, flags));
}

int umount(const char *target)
{
	return umount2(target, 0);
}

int link(const char *oldpath, const char *newpath)
{
	long ret = syscall2(SYS_LINK, (long)oldpath, (long)newpath);
	if (ret < 0) {
		errno = -ret;
		return -1;
	}
	return 0;
}

int symlink(const char *target, const char *linkpath)
{
	long ret = syscall2(SYS_SYMLINK, (long)target, (long)linkpath);
	if (ret < 0) {
		errno = -ret;
		return -1;
	}
	return 0;
}

ssize_t readlink(const char *path, char *buf, size_t bufsiz)
{
	long ret = syscall3(SYS_READLINK, (long)path, (long)buf, bufsiz);
	if (ret < 0) {
		errno = -ret;
		return -1;
	}
	return (ssize_t)ret;
}

int getdents64(int fd, void *dirp, unsigned int count)
{
	long ret = syscall3(SYS_GETDENTS64, fd, (long)dirp, count);
	if (ret < 0) {
		errno = -ret;
		return -1;
	}
	return (int)ret;
}

int getdents(int fd, struct dirent *dirp, unsigned int count)
{
	long ret = syscall3(SYS_GETDENTS, fd, (long)dirp, count);
	if (ret < 0) {
		errno = -ret;
		return -1;
	}
	return (int)ret;
}

int chown(const char *path, uid_t owner, gid_t group)
{
	long ret = syscall3(SYS_CHOWN, (long)path, ID_ARG(owner), ID_ARG(group));
	if (ret < 0) {
		errno = -ret;
		return -1;
	}
	return 0;
}

int fchown(int fd, uid_t owner, gid_t group)
{
	long ret = syscall3(SYS_FCHOWN, fd, ID_ARG(owner), ID_ARG(group));
	if (ret < 0) {
		errno = -ret;
		return -1;
	}
	return 0;
}

int chmod(const char *path, mode_t mode)
{
	long ret = syscall2(SYS_CHMOD, (long)path, mode);
	if (ret < 0) {
		errno = -ret;
		return -1;
	}
	return 0;
}

int fchmod(int fd, mode_t mode)
{
	long ret = syscall2(SYS_FCHMOD, fd, mode);
	if (ret < 0) {
		errno = -ret;
		return -1;
	}
	return 0;
}

int utimensat(int dirfd, const char *pathname, const struct timespec times[2],
	      int flags)
{
	long ret = syscall4(SYS_UTIMENSAT, dirfd, (long)pathname, (long)times,
			    flags);
	if (ret < 0) {
		errno = -ret;
		return -1;
	}
	return 0;
}

#include <utime.h>

int utime(const char *path, const struct utimbuf *times)
{
	struct timespec ts[2];
	if (!times) {
		ts[0].tv_sec = 0;
		ts[0].tv_nsec = UTIME_NOW;
		ts[1].tv_sec = 0;
		ts[1].tv_nsec = UTIME_NOW;
	} else {
		ts[0].tv_sec = times->actime;
		ts[0].tv_nsec = 0;
		ts[1].tv_sec = times->modtime;
		ts[1].tv_nsec = 0;
	}
	return utimensat(AT_FDCWD, path, ts, 0);
}

int utimes(const char *path, const struct timeval tv[2])
{
	struct timespec ts[2];
	if (!tv) {
		ts[0].tv_sec = 0;
		ts[0].tv_nsec = UTIME_NOW;
		ts[1].tv_sec = 0;
		ts[1].tv_nsec = UTIME_NOW;
	} else {
		ts[0].tv_sec = tv[0].tv_sec;
		ts[0].tv_nsec = (long)tv[0].tv_usec * 1000;
		ts[1].tv_sec = tv[1].tv_sec;
		ts[1].tv_nsec = (long)tv[1].tv_usec * 1000;
	}
	return utimensat(AT_FDCWD, path, ts, 0);
}

int reboot(int cmd)
{
	// The conventional reboot magic numbers
	long ret = syscall4(SYS_REBOOT, 0xfee1dead, 672274793, cmd, 0);
	if (ret < 0) {
		errno = -ret;
		return -1;
	}
	return 0;
}

int getprocmaps(int pid, procmapinfo_t *info, procmap_t *buf, int max)
{
	long ret = syscall4(SYS_GETPROCMAPS, (long)pid, (long)info, (long)buf,
			    (long)max);
	if (ret < 0) {
		errno = (int)-ret;
		return -1;
	}
	return (int)ret;
}

int getprocinfo(procinfo_t *buf, int max_count)
{
	long ret = syscall2(SYS_GETPROCINFO, (long)buf, (long)max_count);
	if (ret < 0) {
		errno = -ret;
		return -1;
	}
	return (int)ret;
}

/* Fold the threads of a getprocinfo() listing into their processes.
 *
 * The kernel schedules threads, not processes, and reports one record per
 * task: a browser with forty threads comes back as forty records that share
 * a tgid and differ only in pid, state and CPU time.  A process listing
 * wants one row per process, which on any conventional Unix means the
 * thread-group leader -- the task whose pid equals its tgid -- carrying the
 * sum of the group's CPU time.  This does that in place and returns the new
 * count; records are moved, never reallocated.
 *
 * A group whose leader is missing from the listing (the leader can be gone
 * while its threads finish) is represented by its first member instead, so
 * the process still shows up exactly once.  Per-task fields that are not
 * additive -- the state -- take the "most alive" value: a process with any
 * runnable thread is running, whatever its leader is doing. */
int procinfo_fold_threads(procinfo_t *buf, int n)
{
	int out = 0;

	for (int i = 0; i < n; i++) {
		procinfo_t *t = &buf[i];

		if (t->pid == t->tgid) {
			/* Leader: it stays.  Everything already folded into
			 * a stand-in representative for this group (a member
			 * that came before it) is moved over. */
			for (int j = 0; j < out; j++) {
				if (buf[j].tgid == t->tgid) {
					t->utime_ticks += buf[j].utime_ticks;
					t->stime_ticks += buf[j].stime_ticks;
					if (buf[j].state <= 1 && t->state > 1)
						t->state = buf[j].state;
					buf[j] = *t;
					t = &buf[j];
					goto folded;
				}
			}
			if (out != i)
				buf[out] = *t;
			out++;
			continue;
		}

		/* Thread: add to its group's row if one exists ... */
		for (int j = 0; j < out; j++) {
			procinfo_t *r = &buf[j];
			if (r->tgid != t->tgid)
				continue;
			r->utime_ticks += t->utime_ticks;
			r->stime_ticks += t->stime_ticks;
			if (t->state <= 1 && r->state > 1)
				r->state = t->state;
			goto folded;
		}
		/* ... otherwise it becomes the stand-in. */
		if (out != i)
			buf[out] = *t;
		out++;
folded:
		;
	}
	return out;
}

int sysinfo(struct sysinfo *info)
{
	long ret = syscall1(SYS_SYSINFO, (long)info);
	if (ret < 0) {
		errno = -ret;
		return -1;
	}
	return 0;
}

int klogctl(int type, char *bufp, int len)
{
	long ret = syscall3(SYS_KLOGCTL, type, (long)bufp, len);
	if (ret < 0) {
		errno = -ret;
		return -1;
	}
	return (int)ret;
}

long fpathconf(int fd, int name)
{
	(void)fd;
	switch (name) {
	case _PC_PIPE_BUF:
		return PIPE_BUF;
	case _PC_PATH_MAX:
		return 4096;
	case _PC_NAME_MAX:
		return 255;
	case _PC_LINK_MAX:
		return 127;
	case _PC_MAX_CANON:
	case _PC_MAX_INPUT:
		return 255;
	case _PC_VDISABLE:
		return (unsigned char)_POSIX_VDISABLE;
	case _PC_FILESIZEBITS:
		return 64;
	case _PC_2_SYMLINKS:
		return 1;
	case _PC_REC_XFER_ALIGN:
	case _PC_ALLOC_SIZE_MIN:
		return 4096;
	case _PC_SYNC_IO:
	case _PC_ASYNC_IO:
	case _PC_PRIO_IO:
	case _PC_REC_INCR_XFER_SIZE:
	case _PC_REC_MAX_XFER_SIZE:
	case _PC_REC_MIN_XFER_SIZE:
	case _PC_SYMLINK_MAX:
		/* Not supported, or no fixed limit: -1, errno untouched. */
		return -1;
	default:
		errno = EINVAL;
		return -1;
	}
}

long pathconf(const char *path, int name)
{
	(void)path;
	return fpathconf(-1, name);
}

long sysconf(int name)
{
	switch (name) {
	case _SC_PAGESIZE:
		return 4096;
	case _SC_OPEN_MAX:
		/* The process's descriptor limit, which setrlimit() moves. */
		return nofile_limit();
	case _SC_CLK_TCK:
		return 100;
	case _SC_NPROCESSORS_CONF:
	case _SC_NPROCESSORS_ONLN: {
		/* Derived from the default scheduling affinity mask, which the
		 * kernel fills with one bit per online CPU when a task has set
		 * no affinity of its own.  That is how this is done without a
		 * dedicated syscall, and malloc() already counts arenas the
		 * same way.
		 *
		 * CONF and ONLN answer the same here: CPUs are never taken
		 * offline at runtime, so "configured" and "online" cannot
		 * differ. */
		cpu_set_t set;
		int n;
		memset(&set, 0, sizeof(set));
		if (sched_getaffinity(0, sizeof(set), &set) != 0)
			return 1; /* never report 0: callers size arrays by this */
		n = CPU_COUNT(&set);
		return n > 0 ? n : 1;
	}
	case _SC_GETPW_R_SIZE_MAX:
	case _SC_GETGR_R_SIZE_MAX:
		/* A SUGGESTION, not a limit: the caller is expected to grow
		 * its buffer on ERANGE.  1024 holds every entry this system's
		 * /etc/passwd and /etc/group will realistically contain, so
		 * the common case is one call. */
		return 1024;
	case _SC_ARG_MAX:
		return ARG_MAX;
	case _SC_CHILD_MAX:
		/* No per-user process limit is enforced; the ceiling is the
		 * kernel's task table, which this does not know.  -1 with
		 * errno untouched is how the standard says to report a limit
		 * that is indeterminate, as opposed to an unrecognised name. */
		return -1;
	case _SC_NGROUPS_MAX:
		return NGROUPS_MAX;
	case _SC_JOB_CONTROL:
	case _SC_SAVED_IDS:
		/* Both supported: setpgid/tcsetpgrp and the saved set-user-ID
		 * are implemented. */
		return 1;
	case _SC_VERSION:
		return 200809L;
	case _SC_LINE_MAX:
		return 2048;
	case _SC_HOST_NAME_MAX:
		return HOST_NAME_MAX;
	case _SC_SYMLOOP_MAX:
		return SYMLOOP_MAX;
	case _SC_PHYS_PAGES:
	case _SC_AVPHYS_PAGES: {
		/* From sysinfo(), which is where the numbers actually live.
		 * Reported in PAGES, which is what the name says, while
		 * sysinfo reports bytes scaled by mem_unit. */
		struct sysinfo si;

		if (sysinfo(&si) != 0)
			return -1;
		{
			unsigned long bytes = (name == _SC_PHYS_PAGES)
						      ? si.totalram
						      : si.freeram;

			return (long)((bytes * (unsigned long)si.mem_unit) /
				      4096UL);
		}
	}
	/* Options this system has: the values <unistd.h> announces. */
	case _SC_REALTIME_SIGNALS:
	case _SC_TIMERS:
	case _SC_ASYNCHRONOUS_IO:
	case _SC_FSYNC:
	case _SC_MAPPED_FILES:
	case _SC_MEMORY_PROTECTION:
	case _SC_MESSAGE_PASSING:
	case _SC_SHARED_MEMORY_OBJECTS:
	case _SC_THREADS:
	case _SC_THREAD_SAFE_FUNCTIONS:
	case _SC_THREAD_ATTR_STACKADDR:
	case _SC_THREAD_ATTR_STACKSIZE:
	case _SC_ADVISORY_INFO:
	case _SC_BARRIERS:
	case _SC_CLOCK_SELECTION:
	case _SC_CPUTIME:
	case _SC_THREAD_CPUTIME:
	case _SC_MONOTONIC_CLOCK:
	case _SC_READER_WRITER_LOCKS:
	case _SC_SPIN_LOCKS:
	case _SC_SPAWN:
	case _SC_TIMEOUTS:
	case _SC_2_VERSION:
	case _SC_2_C_BIND:
		return 200809L;
	case _SC_REGEXP:
	case _SC_SHELL:
	case _SC_V6_LP64_OFF64:
	case _SC_V7_LP64_OFF64:
		return 1;
	/* Limits. */
	case _SC_STREAM_MAX:
		return nofile_limit();
	case _SC_TZNAME_MAX:
		return TZNAME_MAX;
	case _SC_DELAYTIMER_MAX:
		return DELAYTIMER_MAX;
	case _SC_MQ_PRIO_MAX:
		return MQ_PRIO_MAX;
	case _SC_RTSIG_MAX:
		return RTSIG_MAX;
	case _SC_SIGQUEUE_MAX:
		return SIGQUEUE_MAX;
	case _SC_TIMER_MAX:
		return TIMER_MAX;
	case _SC_SEM_VALUE_MAX:
		return 2147483647L;
	case _SC_BC_BASE_MAX:
		return BC_BASE_MAX;
	case _SC_BC_DIM_MAX:
		return BC_DIM_MAX;
	case _SC_BC_SCALE_MAX:
		return BC_SCALE_MAX;
	case _SC_BC_STRING_MAX:
		return BC_STRING_MAX;
	case _SC_COLL_WEIGHTS_MAX:
		return COLL_WEIGHTS_MAX;
	case _SC_EXPR_NEST_MAX:
		return EXPR_NEST_MAX;
	case _SC_RE_DUP_MAX:
		return RE_DUP_MAX;
	case _SC_IOV_MAX:
		return IOV_MAX;
	case _SC_LOGIN_NAME_MAX:
		return LOGIN_NAME_MAX;
	case _SC_TTY_NAME_MAX:
		return TTY_NAME_MAX;
	case _SC_THREAD_DESTRUCTOR_ITERATIONS:
		return PTHREAD_DESTRUCTOR_ITERATIONS;
	case _SC_THREAD_KEYS_MAX:
		return PTHREAD_KEYS_MAX;
	case _SC_THREAD_STACK_MIN:
		return PTHREAD_STACK_MIN;
	case _SC_AIO_PRIO_DELTA_MAX:
		return 0; /* request priorities are not supported */
	/* Options this system does not have, and limits with no fixed value:
	 * -1 with errno untouched. */
	case _SC_PRIORITY_SCHEDULING:
	case _SC_PRIORITIZED_IO:
	case _SC_SYNCHRONIZED_IO:
	case _SC_MEMLOCK:
	case _SC_MEMLOCK_RANGE:
	case _SC_SEMAPHORES:
	case _SC_AIO_LISTIO_MAX:
	case _SC_AIO_MAX:
	case _SC_MQ_OPEN_MAX:
	case _SC_SEM_NSEMS_MAX:
	case _SC_2_C_DEV:
	case _SC_2_FORT_DEV:
	case _SC_2_FORT_RUN:
	case _SC_2_SW_DEV:
	case _SC_2_LOCALEDEF:
	case _SC_2_CHAR_TERM:
	case _SC_2_UPE:
	case _SC_THREAD_THREADS_MAX:
	case _SC_THREAD_PRIORITY_SCHEDULING:
	case _SC_THREAD_PRIO_INHERIT:
	case _SC_THREAD_PRIO_PROTECT:
	case _SC_THREAD_PROCESS_SHARED:
	case _SC_ATEXIT_MAX:
	case _SC_XOPEN_VERSION:
	case _SC_XOPEN_UNIX:
	case _SC_XOPEN_CRYPT:
	case _SC_XOPEN_ENH_I18N:
	case _SC_XOPEN_SHM:
	case _SC_XOPEN_LEGACY:
	case _SC_XOPEN_REALTIME:
	case _SC_XOPEN_REALTIME_THREADS:
	case _SC_XOPEN_STREAMS:
	case _SC_SPORADIC_SERVER:
	case _SC_THREAD_SPORADIC_SERVER:
	case _SC_TYPED_MEMORY_OBJECTS:
	case _SC_2_PBS:
	case _SC_2_PBS_ACCOUNTING:
	case _SC_2_PBS_LOCATE:
	case _SC_2_PBS_MESSAGE:
	case _SC_2_PBS_TRACK:
	case _SC_2_PBS_CHECKPOINT:
	case _SC_V6_ILP32_OFF32:
	case _SC_V6_ILP32_OFFBIG:
	case _SC_V6_LPBIG_OFFBIG:
	case _SC_V7_ILP32_OFF32:
	case _SC_V7_ILP32_OFFBIG:
	case _SC_V7_LPBIG_OFFBIG:
	case _SC_TRACE:
	case _SC_TRACE_EVENT_FILTER:
	case _SC_TRACE_INHERIT:
	case _SC_TRACE_LOG:
	case _SC_TRACE_EVENT_NAME_MAX:
	case _SC_TRACE_NAME_MAX:
	case _SC_TRACE_SYS_MAX:
	case _SC_TRACE_USER_EVENT_MAX:
	case _SC_SS_REPL_MAX:
	case _SC_IPV6:
	case _SC_RAW_SOCKETS:
	case _SC_THREAD_ROBUST_PRIO_INHERIT:
	case _SC_THREAD_ROBUST_PRIO_PROTECT:
		return -1;
	default:
		errno = EINVAL;
		return -1;
	}
}

#include <stdarg.h>

int execl(const char *pathname, const char *arg, ...)
{
	/* Count args */
	va_list ap;
	int argc = 1;
	va_start(ap, arg);
	while (va_arg(ap, const char *) != NULL)
		argc++;
	va_end(ap);

	/* Build argv array */
	char *argv[argc + 1];
	argv[0] = (char *)arg;
	va_start(ap, arg);
	for (int i = 1; i <= argc; i++)
		argv[i] = va_arg(ap, char *);
	va_end(ap);

	return execv(pathname, argv);
}

int execlp(const char *file, const char *arg, ...)
{
	/* Count args */
	va_list ap;
	int argc = 1;
	va_start(ap, arg);
	while (va_arg(ap, const char *) != NULL)
		argc++;
	va_end(ap);

	/* Build argv array */
	char *argv[argc + 1];
	argv[0] = (char *)arg;
	va_start(ap, arg);
	for (int i = 1; i <= argc; i++)
		argv[i] = va_arg(ap, char *);
	va_end(ap);

	return execvp(file, argv);
}

/* The times of the file a descriptor is open on: utimensat() with a NULL
 * path, which the kernel takes as "the descriptor itself". */
int futimens(int fd, const struct timespec times[2])
{
	if (fd < 0) {
		errno = EBADF;
		return -1;
	}
	long ret = syscall4(SYS_UTIMENSAT, fd, 0, (long)times, 0);
	if (ret < 0) {
		errno = -ret;
		return -1;
	}
	return 0;
}

/* Advisory whole-file lock, held by the open file description. */
int flock(int fd, int op)
{
	long ret = syscall2(SYS_FLOCK, fd, op);
	if (ret < 0) {
		errno = -ret;
		return -1;
	}
	return 0;
}

/* pipe2: both descriptors created with O_CLOEXEC / O_NONBLOCK already set,
 * in one call -- no window in which another thread's fork+exec inherits
 * them.  On a kernel without SYS_PIPE2 (ENOSYS) the flags are applied
 * afterwards with fcntl(), as this library used to. */
int pipe2(int pipefd[2], int flags)
{
	long ret = syscall2(SYS_PIPE2, (long)pipefd, (long)flags);
	if (ret != -ENOSYS) {
		if (ret < 0) {
			errno = (int)-ret;
			return -1;
		}
		return 0;
	}
	if (flags & ~(O_CLOEXEC | O_NONBLOCK)) {
		errno = EINVAL;
		return -1;
	}
	if (pipe(pipefd) < 0)
		return -1;
	if (flags & O_CLOEXEC) {
		fcntl(pipefd[0], F_SETFD, FD_CLOEXEC);
		fcntl(pipefd[1], F_SETFD, FD_CLOEXEC);
	}
	if (flags & O_NONBLOCK) {
		int fl0 = fcntl(pipefd[0], F_GETFL, 0);
		int fl1 = fcntl(pipefd[1], F_GETFL, 0);
		fcntl(pipefd[0], F_SETFL, fl0 | O_NONBLOCK);
		fcntl(pipefd[1], F_SETFL, fl1 | O_NONBLOCK);
	}
	return 0;
}

int getpagesize(void)
{
	return 4096;
}

/* The descriptor limit is the process's RLIMIT_NOFILE soft limit. */
static long nofile_limit(void)
{
	struct rlimit rl;
	if (getrlimit(RLIMIT_NOFILE, &rl) != 0)
		return OPEN_MAX;
	if (rl.rlim_cur == RLIM_INFINITY || rl.rlim_cur > (rlim_t)INT_MAX)
		return INT_MAX;
	return (long)rl.rlim_cur;
}

int getdtablesize(void)
{
	return (int)nofile_limit();
}

/* umask: file-mode creation mask.
 *
 * This used to be a libc-private variable that nothing ever read, so umask()
 * changed no file's mode: the mask has to be the KERNEL's, because the kernel
 * is what applies it when a file is created.  It is per-process there and
 * inherited across fork, so the value also survives into children. */
mode_t umask(mode_t mask)
{
	return (mode_t)syscall1(SYS_UMASK, mask & 0777);
}

/* ttyname: the name of the terminal `fd' refers to -- /dev/pts/N in a
 * terminal window, an ssh session or a tmux pane, /dev/console on the
 * console. */
char *ttyname(int fd)
{
	static char buf[64];
	if (ttyname_r(fd, buf, sizeof(buf)) != 0)
		return 0;
	return buf;
}

static int ttyname_copy(const char *name, char *buf, size_t len)
{
	size_t n = strlen(name);

	if (n + 1 > len) {
		errno = ERANGE;
		return ERANGE;
	}
	memcpy(buf, name, n + 1);
	return 0;
}

/* A character device in `dir' with device number `rdev'. */
static int ttyname_scan(const char *dir, dev_t rdev, char *buf, size_t len)
{
	char path[256];
	struct stat st;
	struct dirent *d;
	DIR *dp = opendir(dir);
	int rc = -1;

	if (!dp)
		return -1;
	while ((d = readdir(dp)) != NULL) {
		if (d->d_name[0] == '.')
			continue;
		if ((size_t)snprintf(path, sizeof(path), "%s/%s", dir,
				     d->d_name) >= sizeof(path))
			continue;
		if (stat(path, &st) == 0 && S_ISCHR(st.st_mode) &&
		    st.st_rdev == rdev) {
			rc = ttyname_copy(path, buf, len);
			break;
		}
	}
	closedir(dp);
	return rc;
}

/* The descriptor's own name first (/proc/self/fd/N), taken only when the
 * device under that name is the one the descriptor is open on; failing
 * that, the terminal with the descriptor's device number among /dev/pts
 * and /dev.  The answer was "/dev/console" for every terminal, so an ssh
 * session or a terminal window named the machine's console as its own. */
int ttyname_r(int fd, char *buf, size_t len)
{
	char link[32], name[256];
	struct stat fst, st;
	ssize_t n;
	int rc;

	if (!isatty(fd)) {
		errno = ENOTTY;
		return ENOTTY;
	}
	if (fstat(fd, &fst) != 0)
		return errno;
	snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
	n = readlink(link, name, sizeof(name) - 1);
	if (n > 0) {
		name[n] = '\0';
		if (strncmp(name, "/dev/", 5) == 0 && stat(name, &st) == 0 &&
		    S_ISCHR(st.st_mode) && st.st_rdev == fst.st_rdev)
			return ttyname_copy(name, buf, len);
	}
	rc = ttyname_scan("/dev/pts", fst.st_rdev, buf, len);
	if (rc < 0)
		rc = ttyname_scan("/dev", fst.st_rdev, buf, len);
	if (rc < 0) {
		errno = ENODEV;
		return ENODEV;
	}
	return rc;
}

/* getrandom: fill buf with up to buflen cryptographically secure random
 * bytes from the kernel entropy pool.  flags may include:
 *   GRND_NONBLOCK (0x1) - return EAGAIN instead of blocking
 *   GRND_RANDOM   (0x2) - draw from the blocking /dev/random pool */
ssize_t getrandom(void *buf, size_t buflen, unsigned int flags)
{
	long ret =
		syscall3(SYS_GETRANDOM, (long)buf, (long)buflen, (long)flags);
	if (ret < 0) {
		errno = (int)(-ret);
		return -1;
	}
	return (ssize_t)ret;
}

/* getentropy(3): the small-buffer entropy call OpenBSD introduced and POSIX
 * adopted.  Semantics differ from getrandom() in exactly two ways -- the
 * request is capped at 256 bytes (EIO above that), and the call either fills
 * the WHOLE buffer or fails -- so it is a loop over getrandom() rather than
 * an alias for it.  libgcrypt's random gatherer is the first consumer. */
int getentropy(void *buf, size_t buflen)
{
	if (buflen > 256) {
		errno = EIO;
		return -1;
	}
	unsigned char *p = (unsigned char *)buf;
	size_t got = 0;
	while (got < buflen) {
		ssize_t r = getrandom(p + got, buflen - got, 0);
		if (r < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		got += (size_t)r;
	}
	return 0;
}

/* getauxval: look an entry up in the ELF auxiliary vector.  The vector's
 * address is recorded by __libc_init_environ() at start-up (it sits right
 * after the environment's terminating NULL); until then, or in a process
 * that had no vector at all, every lookup fails with ENOENT. */
extern Elf64_auxv_t *__libc_auxv;

unsigned long getauxval(unsigned long type)
{
	if (__libc_auxv && type != AT_NULL) {
		for (Elf64_auxv_t *a = __libc_auxv; a->a_type != AT_NULL; a++)
			if (a->a_type == type)
				return a->a_un.a_val;
	}
	errno = ENOENT;
	return 0UL;
}

/* setpgrp: put this process into its own process group.
 *
 * Equivalent to setpgid(0, 0), which is how POSIX defines it.  It exists as a
 * separate name for historical reasons: BSD once had a two-argument
 * setpgrp(pid, pgid), System V had this no-argument form, and POSIX settled on
 * the System V one.  Code still reaches for it -- xterm calls it when handing
 * a pty slave to a child -- and it costs one line to provide.
 *
 * Returns the new process-group ID (which is this process's own PID) on
 * success, so callers do not need a second call to find out what it became. */
pid_t setpgrp(void)
{
	if (setpgid(0, 0) != 0)
		return -1;
	return getpgrp();
}

/* fchdir: change the working directory to the one an open descriptor refers to.
 *
 * There is no fchdir syscall, so this goes through /dev/fd/N, which devfs
 * publishes as a symlink to the descriptor's path.  Resolving that symlink and
 * chdir()ing to its target is precisely what fchdir means, and it is the
 * reason /dev/fd exists.
 *
 * The one way this differs from a real fchdir is that it re-resolves by NAME:
 * if the directory has been renamed or replaced since the descriptor was
 * opened, this follows the name to wherever it leads now, whereas a kernel
 * fchdir would follow the descriptor to the original directory.  Programs use
 * fchdir to return to a directory they are holding open, and the name is
 * almost always still correct; the alternative -- not providing it at all --
 * is worse.
 *
 * EBADF for a descriptor that is not open, ENOTDIR for one that is not a
 * directory, both from the chdir() underneath. */
int fchdir(int fd)
{
	char path[32];

	if (fd < 0) {
		errno = EBADF;
		return -1;
	}
	snprintf(path, sizeof(path), "/dev/fd/%d", fd);
	return chdir(path);
}

/* times: process CPU-time accounting, in clock ticks.
 *
 * The unit here is sysconf(_SC_CLK_TCK) ticks -- NOT the CLOCKS_PER_SEC that
 * clock() counts in.  The two interfaces measure the same thing in different
 * units, and mixing them up is the classic way to be off by a factor of ten
 * thousand.
 *
 * The process's own times cover all of its threads; the child fields are the
 * children it has waited for (with theirs), which is RUSAGE_CHILDREN.
 *
 * The return value is elapsed real time since an arbitrary point in the past,
 * as POSIX specifies -- callers use differences of it, never its absolute
 * value. */
clock_t times(struct tms *buf)
{
	struct rusage ru;
	long hz = sysconf(_SC_CLK_TCK);
	struct timespec now;

	if (hz <= 0)
		hz = 100;

	if (buf) {
		if (getrusage(RUSAGE_SELF, &ru) != 0)
			return (clock_t)-1;
		buf->tms_utime = (clock_t)(ru.ru_utime.tv_sec * hz +
					   ru.ru_utime.tv_usec * hz / 1000000);
		buf->tms_stime = (clock_t)(ru.ru_stime.tv_sec * hz +
					   ru.ru_stime.tv_usec * hz / 1000000);
		if (getrusage(RUSAGE_CHILDREN, &ru) != 0)
			return (clock_t)-1;
		buf->tms_cutime = (clock_t)(ru.ru_utime.tv_sec * hz +
					    ru.ru_utime.tv_usec * hz / 1000000);
		buf->tms_cstime = (clock_t)(ru.ru_stime.tv_sec * hz +
					    ru.ru_stime.tv_usec * hz / 1000000);
	}

	if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
		return (clock_t)-1;
	return (clock_t)(now.tv_sec * hz + now.tv_nsec / (1000000000L / hz));
}

/* clock: processor time consumed by this process, in CLOCKS_PER_SEC units.
 *
 * Built on CLOCK_PROCESS_CPUTIME_ID, which the kernel serves from the per-task
 * user+system tick counters, so this really is CPU time and not elapsed time.
 * Resolution is one timer tick, so a process that has run for less than a tick
 * reads zero -- that is the sampling rate, not a failure, and callers that need
 * finer granularity should measure a longer interval. */
clock_t clock(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts) != 0)
		return (clock_t)-1;

	/* Scale to CLOCKS_PER_SEC (10^6): seconds up, nanoseconds down.  Doing
	 * it in this order keeps the whole computation in integers without
	 * overflowing until the process has used ~292,000 years of CPU. */
	return (clock_t)(ts.tv_sec * (time_t)CLOCKS_PER_SEC +
			 ts.tv_nsec / 1000);
}

/* syscall: variadic generic syscall entry point.
 * Reads up to 6 long arguments from the va_list and dispatches via
 * the inline syscall6 helper. */
long syscall(long number, ...)
{
	va_list ap;
	long a1, a2, a3, a4, a5, a6, r;
	va_start(ap, number);
	a1 = va_arg(ap, long);
	a2 = va_arg(ap, long);
	a3 = va_arg(ap, long);
	a4 = va_arg(ap, long);
	a5 = va_arg(ap, long);
	a6 = va_arg(ap, long);
	va_end(ap);
	r = syscall6(number, a1, a2, a3, a4, a5, a6);
	/* The contract callers are written against: -1 with errno set, not
	 * the kernel's raw negative errno.  Returning the raw value left
	 * errno untouched, so a caller that checked it read whatever the
	 * previous call had left there.  Kernel error returns occupy
	 * [-4095, -1]; anything below is a value in its own right -- a large
	 * offset, an address -- and is passed through. */
	if (r < 0 && r > -4096) {
		errno = (int)-r;
		return -1;
	}
	return r;
}

/* ---- extended attributes (sys/xattr.h) ---- */
int setxattr(const char *path, const char *name, const void *value, size_t size,
	     int flags)
{
	long r = syscall5(SYS_SETXATTR, (long)path, (long)name, (long)value,
			  (long)size, (long)flags);
	if (r < 0) {
		errno = -r;
		return -1;
	}
	return 0;
}
int lsetxattr(const char *path, const char *name, const void *value,
	      size_t size, int flags)
{
	long r = syscall5(SYS_SETXATTR, (long)path, (long)name, (long)value,
			  (long)size, (long)(flags | XATTR_SYS_NOFOLLOW));
	if (r < 0) {
		errno = -r;
		return -1;
	}
	return 0;
}
int fsetxattr(int fd, const char *name, const void *value, size_t size,
	      int flags)
{
	long r = syscall5(SYS_FSETXATTR, fd, (long)name, (long)value,
			  (long)size, (long)flags);
	if (r < 0) {
		errno = -r;
		return -1;
	}
	return 0;
}
ssize_t getxattr(const char *path, const char *name, void *value, size_t size)
{
	long r = syscall5(SYS_GETXATTR, (long)path, (long)name, (long)value,
			  (long)size, 0);
	if (r < 0) {
		errno = -r;
		return -1;
	}
	return r;
}
ssize_t lgetxattr(const char *path, const char *name, void *value, size_t size)
{
	long r = syscall5(SYS_GETXATTR, (long)path, (long)name, (long)value,
			  (long)size, 1);
	if (r < 0) {
		errno = -r;
		return -1;
	}
	return r;
}
ssize_t fgetxattr(int fd, const char *name, void *value, size_t size)
{
	long r = syscall4(SYS_FGETXATTR, fd, (long)name, (long)value,
			  (long)size);
	if (r < 0) {
		errno = -r;
		return -1;
	}
	return r;
}
ssize_t listxattr(const char *path, char *list, size_t size)
{
	long r = syscall4(SYS_LISTXATTR, (long)path, (long)list, (long)size, 0);
	if (r < 0) {
		errno = -r;
		return -1;
	}
	return r;
}
ssize_t llistxattr(const char *path, char *list, size_t size)
{
	long r = syscall4(SYS_LISTXATTR, (long)path, (long)list, (long)size, 1);
	if (r < 0) {
		errno = -r;
		return -1;
	}
	return r;
}
ssize_t flistxattr(int fd, char *list, size_t size)
{
	long r = syscall3(SYS_FLISTXATTR, fd, (long)list, (long)size);
	if (r < 0) {
		errno = -r;
		return -1;
	}
	return r;
}
int removexattr(const char *path, const char *name)
{
	long r = syscall3(SYS_REMOVEXATTR, (long)path, (long)name, 0);
	if (r < 0) {
		errno = -r;
		return -1;
	}
	return 0;
}
int lremovexattr(const char *path, const char *name)
{
	long r = syscall3(SYS_REMOVEXATTR, (long)path, (long)name, 1);
	if (r < 0) {
		errno = -r;
		return -1;
	}
	return 0;
}
int fremovexattr(int fd, const char *name)
{
	long r = syscall2(SYS_FREMOVEXATTR, fd, (long)name);
	if (r < 0) {
		errno = -r;
		return -1;
	}
	return 0;
}

/*
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef _FCNTL_H
#define _FCNTL_H

#ifdef __cplusplus
extern "C" {
#endif

#include <sys/types.h>  /* mode_t, off_t */

/* The file mode bits for open()'s and creat()'s mode argument, which POSIX
 * has <fcntl.h> provide as <sys/stat.h> does (the same definitions, token
 * for token, so including both is fine). */
#ifndef S_IRUSR
#define S_IFMT   0170000
#define S_IFSOCK 0140000
#define S_IFLNK  0120000
#define S_IFREG  0100000
#define S_IFBLK  0060000
#define S_IFDIR  0040000
#define S_IFCHR  0020000
#define S_IFIFO  0010000
#define S_ISUID  04000
#define S_ISGID  02000
#define S_ISVTX  01000
#define S_IRUSR  0400
#define S_IWUSR  0200
#define S_IXUSR  0100
#define S_IRGRP  0040
#define S_IWGRP  0020
#define S_IXGRP  0010
#define S_IROTH  0004
#define S_IWOTH  0002
#define S_IXOTH  0001
#define S_IRWXU  (S_IRUSR|S_IWUSR|S_IXUSR)
#define S_IRWXG  (S_IRGRP|S_IWGRP|S_IXGRP)
#define S_IRWXO  (S_IROTH|S_IWOTH|S_IXOTH)
#endif

/* The whence values of lseek(2) and of struct flock's l_whence (POSIX
 * puts them in this header too). */
#ifndef SEEK_SET
#define SEEK_SET 0
#define SEEK_CUR 1
#define SEEK_END 2
#endif

// File open flags
#define O_RDONLY    0x0000
#define O_WRONLY    0x0001
#define O_RDWR      0x0002
#define O_ACCMODE   0x0003
#define O_CREAT     0x0040
#define O_EXCL      0x0080
#define O_NOCTTY    0x0100
#define O_TRUNC     0x0200
#define O_APPEND    0x0400
#define O_NONBLOCK  0x0800
#define O_NDELAY    O_NONBLOCK
#define O_DIRECTORY 0x10000
#define O_NOFOLLOW  0x20000
#define O_CLOEXEC   0x80000
/* O_SYNC/O_DSYNC: writes reach storage before returning.  The kernel does not
 * distinguish these yet, but software (ssh, sqlite) passes them; accept the
 * standard bits so open() flag handling is source-compatible. */
#define O_DSYNC     0x1000
#define O_SYNC      0x101000
#define O_RSYNC     O_SYNC
#define O_LARGEFILE 0 /* 64-bit off_t already; no separate large-file mode */
/* O_DIRECT: the kernel accepts it on open() and reports it back through
 * F_GETFL, but I/O still goes through the page cache -- there are no
 * alignment requirements to meet and none are enforced.  pipe2() rejects it
 * (no packet-mode pipes) with EINVAL. */
#define O_DIRECT    0x4000
/* O_PATH: a descriptor that names a file without opening it for I/O -- for
 * fstat(), fchdir() and as the directory of the *at() calls.  No read or
 * write permission is needed on the file itself; read(), write(), ioctl(),
 * mmap() and getdents() on such a descriptor fail with EBADF.  O_SEARCH and
 * O_EXEC are the POSIX names this system gives the same meaning. */
#define O_PATH      0x200000
#define O_SEARCH    O_PATH
#define O_EXEC      O_PATH
/* O_ASYNC: signal-driven I/O.  LikeOS sends no SIGIO: open() accepts the
 * flag and drops it, F_SETFL does not take it, and F_GETFL never reports
 * it.  FASYNC is its older name. */
#define O_ASYNC     0x2000
#define FASYNC      O_ASYNC
/* O_NOATIME: do not update the access time on reads.  Accepted and ignored;
 * reads here never write an access time back for the caller to avoid. */
#define O_NOATIME   0x40000

// Special dirfd for *at() syscalls
#define AT_FDCWD    -100
/* unlinkat(): remove a directory instead of a file.  Shares its value with
 * AT_EACCESS, as on the reference system -- the two are used by different
 * syscalls and never appear together. */
#define AT_REMOVEDIR 0x200
/* faccessat(): check with the effective user and group IDs rather than the
 * real ones.  The kernel has always honoured this flag (see sys_faccessat);
 * only the name was missing here, so a caller had to write 0x200 to get the
 * behaviour, and one that spelled it AT_EACCESS did not compile. */
#define AT_EACCESS 0x200
/* Operate on the symbolic link itself rather than what it points at, and its
 * counterpart for linkat().  The values are the conventional ones.  Not every
 * *at() call here acts on them yet -- fstatat currently follows links either
 * way -- but the names are what software passes, and a constant that does not
 * exist stops a build where one that is not yet honoured does not. */
#define AT_SYMLINK_NOFOLLOW 0x100
#define AT_SYMLINK_FOLLOW   0x400
#define AT_NO_AUTOMOUNT     0x800
#define AT_EMPTY_PATH       0x1000

// fcntl commands
#define F_DUPFD         0
#define F_GETFD         1
#define F_SETFD         2
#define F_GETFL         3
#define F_SETFL         4
#define F_DUPFD_CLOEXEC 1030
#define F_DUPFD_QUERY   1027
/* memfd seals. */
#define F_ADD_SEALS 1033
#define F_GET_SEALS 1034
#define F_SEAL_SEAL         0x0001
#define F_SEAL_SHRINK       0x0002
#define F_SEAL_GROW         0x0004
#define F_SEAL_WRITE        0x0008
#define F_SEAL_FUTURE_WRITE 0x0010
/* fallocate(): allocate [offset, offset+len) (mode 0, growing the file
 * unless FALLOC_FL_KEEP_SIZE), punch a hole (FALLOC_FL_PUNCH_HOLE |
 * FALLOC_FL_KEEP_SIZE) or zero a range (FALLOC_FL_ZERO_RANGE).  The mode
 * values come from <linux/falloc.h>. */
#include <linux/falloc.h>
int fallocate(int fd, int mode, off_t offset, off_t len);
int posix_fallocate(int fd, off_t offset, off_t len);
/* POSIX advisory record locking.  Values are the conventional x86-64 ones so
 * the ABI matches what software expects to find. */
#define F_GETLK         5
#define F_SETLK         6
#define F_SETLKW        7
/* Locks owned by the open file description rather than the process.  Not
 * provided here: fcntl() rejects these commands with EINVAL, which is how
 * callers learn to fall back to F_SETLK. */
#define F_OFD_GETLK     36
#define F_OFD_SETLK     37
#define F_OFD_SETLKW    38
/* A pipe's capacity in bytes: F_GETPIPE_SZ reads it, F_SETPIPE_SZ asks for
 * at least `arg' bytes and returns the capacity actually set. */
#define F_SETPIPE_SZ    1031
#define F_GETPIPE_SZ    1032

#define F_RDLCK         0       /* shared read lock */
#define F_WRLCK         1       /* exclusive write lock */
#define F_UNLCK         2       /* release */

/* l_len of 0 means "to end of file", which is how a whole-file lock is spelled
 * (l_start 0, l_len 0).  Locks are ADVISORY: they do not stop a process that
 * never asks, they coordinate ones that do. */
struct flock {
        short l_type;           /* F_RDLCK / F_WRLCK / F_UNLCK */
        short l_whence;         /* SEEK_SET / SEEK_CUR / SEEK_END */
        off_t l_start;
        off_t l_len;
        pid_t l_pid;            /* F_GETLK: pid holding the conflicting lock */
};


// File descriptor flags
#define FD_CLOEXEC      1

// File access
int open(const char* pathname, int flags, ...);
int openat(int dirfd, const char* pathname, int flags, ...);
int creat(const char* pathname, mode_t mode);

/*
 * Operations on an open descriptor: the F_* commands above, and record locking
 * through struct flock.
 *
 * POSIX puts this declaration in <fcntl.h>, which is where software looks for
 * it -- Cairo includes this header specifically to set FD_CLOEXEC and found the
 * constants but not the function.  It was declared only in <unistd.h>, so the
 * call compiled as an implicit declaration wherever <fcntl.h> alone was
 * included, which is an error under any recent C standard and is worse than it
 * looks even where it is allowed: an implicitly declared function takes its
 * arguments with no prototype in scope, and this one is variadic.
 *
 * <unistd.h> keeps its copy.  The two are identical, which C permits, and
 * removing it would break code that includes only that header today.
 */
int fcntl(int fd, int cmd, ...);

/* The whence values of lseek(2) that find data and holes in a sparse file.
 * Every filesystem here reports a file as data up to its size, with the one
 * implicit hole at the end. */
#ifndef SEEK_DATA
#define SEEK_DATA 3
#define SEEK_HOLE 4
#endif

/* posix_fadvise(): how the caller means to access [offset, offset+len).
 * Advice only; the return value is an error NUMBER, not -1/errno. */
#define POSIX_FADV_NORMAL     0
#define POSIX_FADV_RANDOM     1
#define POSIX_FADV_SEQUENTIAL 2
#define POSIX_FADV_WILLNEED   3
#define POSIX_FADV_DONTNEED   4
#define POSIX_FADV_NOREUSE    5
int posix_fadvise(int fd, off_t offset, off_t len, int advice);
#define posix_fadvise64 posix_fadvise

/* splice(), tee(), vmsplice(): moving data to and from pipes inside the
 * kernel.  splice() moves up to len bytes between a pipe and another
 * descriptor (or two pipes), tee() copies them from one pipe to another
 * without consuming them, vmsplice() moves them between a pipe and user
 * memory.  The flags are hints except SPLICE_F_NONBLOCK, which makes the
 * pipe side non-blocking. */
#define SPLICE_F_MOVE     1
#define SPLICE_F_NONBLOCK 2
#define SPLICE_F_MORE     4
#define SPLICE_F_GIFT     8
struct iovec;
ssize_t splice(int fd_in, off_t *off_in, int fd_out, off_t *off_out,
	       size_t len, unsigned int flags);
ssize_t tee(int fd_in, int fd_out, size_t len, unsigned int flags);
ssize_t vmsplice(int fd, const struct iovec *iov, size_t nr_segs,
		 unsigned int flags);

#ifdef __cplusplus
}
#endif

#endif

/*
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef _SYS_STAT_H
#define _SYS_STAT_H

#ifdef __cplusplus
extern "C" {
#endif

#include <sys/types.h>
#include <time.h>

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
/* The old names of the owner permission bits. */
#define S_IREAD  S_IRUSR
#define S_IWRITE S_IWUSR
#define S_IEXEC  S_IXUSR
#define S_IRWXG  (S_IRGRP|S_IWGRP|S_IXGRP)
#define S_IRWXO  (S_IROTH|S_IWOTH|S_IXOTH)

#define S_ISREG(m)  (((m) & S_IFMT) == S_IFREG)
#define S_ISDIR(m)  (((m) & S_IFMT) == S_IFDIR)
#define S_ISCHR(m)  (((m) & S_IFMT) == S_IFCHR)
#define S_ISBLK(m)  (((m) & S_IFMT) == S_IFBLK)
#define S_ISFIFO(m) (((m) & S_IFMT) == S_IFIFO)
#define S_ISLNK(m)  (((m) & S_IFMT) == S_IFLNK)
#define S_ISSOCK(m) (((m) & S_IFMT) == S_IFSOCK)

/* The POSIX member types, each the width of the kernel's field (struct
 * kstat): 64-bit dev_t/ino_t/off_t/blksize_t/blkcnt_t, 32-bit
 * mode_t/nlink_t/uid_t/gid_t.  st_size and st_blocks are signed. */
struct stat {
    dev_t     st_dev;
    ino_t     st_ino;
    mode_t    st_mode;
    nlink_t   st_nlink;
    uid_t     st_uid;
    gid_t     st_gid;
    dev_t     st_rdev;
    off_t     st_size;
    blksize_t st_blksize;
    blkcnt_t  st_blocks;
    struct timespec st_atim;
    struct timespec st_mtim;
    struct timespec st_ctim;
};

/* POSIX compatibility macros */
#define st_atime st_atim.tv_sec
#define st_mtime st_mtim.tv_sec
#define st_ctime st_ctim.tv_sec

int stat(const char* path, struct stat* st);
int lstat(const char* path, struct stat* st);
int fstat(int fd, struct stat* st);
int fstatat(int dirfd, const char* path, struct stat* st, int flags);

/* The large-file names.  Every file offset, size and inode number here is
 * 64 bits already, so struct stat64 is struct stat under another name --
 * the same members at the same offsets -- and the *64 calls are the plain
 * ones. */
struct stat64 {
    dev_t     st_dev;
    ino_t     st_ino;
    mode_t    st_mode;
    nlink_t   st_nlink;
    uid_t     st_uid;
    gid_t     st_gid;
    dev_t     st_rdev;
    off_t     st_size;
    blksize_t st_blksize;
    blkcnt_t  st_blocks;
    struct timespec st_atim;
    struct timespec st_mtim;
    struct timespec st_ctim;
};
int stat64(const char* path, struct stat64* st);
int lstat64(const char* path, struct stat64* st);
int fstat64(int fd, struct stat64* st);
int fstatat64(int dirfd, const char* path, struct stat64* st, int flags);
#define AT_SYMLINK_NOFOLLOW 0x100
int chmod(const char* path, mode_t mode);
int fchmod(int fd, mode_t mode);
mode_t umask(mode_t mask);
int mknod(const char* path, mode_t mode, dev_t dev);
int mkfifo(const char* path, mode_t mode);
int mknodat(int dirfd, const char* path, mode_t mode, dev_t dev);
int mkfifoat(int dirfd, const char* path, mode_t mode);
/* POSIX puts mkdir HERE, in <sys/stat.h> -- the mode argument's S_ macros
 * are this header's.  unistd.h has carried a duplicate declaration since the
 * early ports and keeps it for the code written against it; a program that
 * includes only <sys/stat.h> (ICU's tools were the first) must find the
 * function where the standard says it lives. */
int mkdir(const char* path, mode_t mode);
int mkdirat(int dirfd, const char* path, mode_t mode);
int fchmodat(int dirfd, const char* path, mode_t mode, int flags);

/* POSIX also puts utimensat/futimens and their two special tv_nsec values
 * here.  <utime.h> and <unistd.h> carry the same definitions for the code
 * written against them; the values are the kernel's (see utime.h). */
#ifndef UTIME_NOW
#define UTIME_NOW  ((long)1073741823)   /* (1<<30) - 1: set to the current time */
#endif
#ifndef UTIME_OMIT
#define UTIME_OMIT ((long)1073741822)   /* (1<<30) - 2: leave unchanged */
#endif
int utimensat(int dirfd, const char* pathname, const struct timespec times[2], int flags);
int futimens(int fd, const struct timespec times[2]);

#ifdef __cplusplus
}
#endif

#endif

/*
 * sys/vfs.h - filesystem statistics
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef _SYS_VFS_H
#define _SYS_VFS_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stddef.h>

typedef unsigned long fsblkcnt_t;
typedef unsigned long fsfilcnt_t;
/* The filesystem id as two ints, the conventional layout programs read
 * through f_fsid.__val[0] / __val[1]; the same 8 bytes as the kernel's
 * field. */
typedef struct {
    int __val[2];
} fsid_t;

struct statfs {
    unsigned long f_type;     /* filesystem type magic */
    unsigned long f_bsize;    /* optimal transfer block size */
    unsigned long f_blocks;   /* total data blocks */
    unsigned long f_bfree;    /* free blocks */
    unsigned long f_bavail;   /* free blocks available to unprivileged users */
    unsigned long f_files;    /* total file nodes */
    unsigned long f_ffree;    /* free file nodes */
    fsid_t        f_fsid;     /* filesystem ID */
    unsigned long f_namelen;  /* maximum filename length */
    unsigned long f_frsize;   /* fragment size */
    unsigned long f_flags;    /* mount flags */
    unsigned long f_spare[4]; /* padding for future use */
};

int statfs(const char *path, struct statfs *buf);
int fstatfs(int fd, struct statfs *buf);

/* The large-file names: every count above is 64 bits already, so struct
 * statfs64 has struct statfs's members at the same offsets and the calls
 * are the plain ones. */
typedef unsigned long long fsblkcnt64_t;
typedef unsigned long long fsfilcnt64_t;
struct statfs64 {
    unsigned long f_type;
    unsigned long f_bsize;
    fsblkcnt64_t  f_blocks;
    fsblkcnt64_t  f_bfree;
    fsblkcnt64_t  f_bavail;
    fsfilcnt64_t  f_files;
    fsfilcnt64_t  f_ffree;
    fsid_t        f_fsid;
    unsigned long f_namelen;
    unsigned long f_frsize;
    unsigned long f_flags;
    unsigned long f_spare[4];
};
int statfs64(const char *path, struct statfs64 *buf);
int fstatfs64(int fd, struct statfs64 *buf);

#ifdef __cplusplus
}
#endif

#endif /* _SYS_VFS_H */

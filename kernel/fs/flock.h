/*
 * Advisory whole-file locks: flock(2), kernel/fs/flock.c.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef _KERNEL_FS_FLOCK_H
#define _KERNEL_FS_FLOCK_H

#ifndef FLOCK_HOST_TEST
#include <kernel/uapi/types.h>
#endif

/* The operation word of flock(2) (the values of <sys/file.h>). */
#define LOCK_SH 1 /* shared */
#define LOCK_EX 2 /* exclusive */
#define LOCK_NB 4 /* do not wait: EWOULDBLOCK instead */
#define LOCK_UN 8 /* release */
/* The obsolete "mandatory share mode" requests (LOCK_MAND with LOCK_READ /
 * LOCK_WRITE).  They never locked anything and are accepted and ignored. */
#define LOCK_MAND 32
#define LOCK_READ 64
#define LOCK_WRITE 128
#define LOCK_RW 192

/* What a record holds. */
#define FLOCK_SH 1
#define FLOCK_EX 2

/* Turn flock()'s operation word into a request: 0 with *type set (FLOCK_SH,
 * FLOCK_EX, or 0 for LOCK_UN) and *nonblock set, 1 for a request that is
 * accepted and ignored (LOCK_MAND), -EINVAL for anything else. */
int flock_parse_cmd(unsigned int cmd, int *type, int *nonblock);

/* Take, convert or drop the lock that `owner' -- an open file description --
 * holds on the file (dev, ino).  type: FLOCK_SH, FLOCK_EX, or 0 to release.
 * Returns 0, -EAGAIN (nonblock and a conflicting lock is held), -ERESTARTSYS
 * (a signal ended the wait), or -ENOLCK (no memory for the lock).  May sleep;
 * call with no spinlock held and interrupts on. */
int flock_set(const void *owner, uint64_t dev, uint64_t ino, int type,
	      int nonblock);

/* Drop every lock `owner' holds and wake whoever waits for them.  Called by
 * vfs_close() when the last reference to the open file description goes. */
void flock_release_owner(const void *owner);

#ifdef FLOCK_HOST_TEST
/* Test only: the mode `owner' holds on (dev, ino), 0 for none; the number
 * of records held system-wide; is any record held at all. */
int flock_query(const void *owner, uint64_t dev, uint64_t ino);
long flock_count(void);
int flock_any(void);
#endif

#endif /* _KERNEL_FS_FLOCK_H */

/*
 * <linux/openat2.h> -- the extensible open request of openat2().
 *
 * This system has no openat2() call (its number is absent from
 * <sys/syscall.h>); openat() is the way to open a file here.  The request
 * record and the RESOLVE_* names are defined for software that tries the
 * newer call first.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef _LINUX_OPENAT2_H
#define _LINUX_OPENAT2_H

#include <stdint.h>

struct open_how {
	uint64_t flags;
	uint64_t mode;
	uint64_t resolve;
};

#define RESOLVE_NO_XDEV       0x01
#define RESOLVE_NO_MAGICLINKS 0x02
#define RESOLVE_NO_SYMLINKS   0x04
#define RESOLVE_BENEATH       0x08
#define RESOLVE_IN_ROOT       0x10
#define RESOLVE_CACHED        0x20

#endif /* _LINUX_OPENAT2_H */

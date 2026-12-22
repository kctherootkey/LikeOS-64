/*
 * <linux/mman.h> -- the memory mapping flags, at the include path of the
 * kernel interface: those of <sys/mman.h> (MAP_*, MREMAP_*, MAP_HUGE_*),
 * plus the names of the overcommit policies (OVERCOMMIT_*).  LikeOS has one
 * policy and no setting to choose another.
 *
 * There are no memory protection keys (PKEY_*) and no MAP_SHARED_VALIDATE:
 * the kernel has neither.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef _LIKEOS_UAPI_MMAN_H
#define _LIKEOS_UAPI_MMAN_H

#include <sys/mman.h>

#define OVERCOMMIT_GUESS 0
#define OVERCOMMIT_ALWAYS 1
#define OVERCOMMIT_NEVER 2

#endif /* _LIKEOS_UAPI_MMAN_H */

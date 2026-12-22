/*
 * <linux/memfd.h> -- the memfd_create() flags, for code that includes the
 * kernel interface header instead of <sys/mman.h>.  Same values.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef _LIKEOS_UAPI_MEMFD_H
#define _LIKEOS_UAPI_MEMFD_H

#ifndef MFD_CLOEXEC
#define MFD_CLOEXEC       1U
#endif
#ifndef MFD_ALLOW_SEALING
#define MFD_ALLOW_SEALING 2U
#endif
#ifndef MFD_HUGETLB
#define MFD_HUGETLB       4U
#endif

#endif /* _LIKEOS_UAPI_MEMFD_H */

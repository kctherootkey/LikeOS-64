/*
 * <linux/limits.h> -- the kernel's fixed limits under the kernel interface
 * header's name.  The values are the ones <limits.h> states; the extended
 * attribute ones are what the kernel accepts (a value or a name list is at
 * most one 4096-byte block).
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef _LIKEOS_UAPI_LIMITS_H
#define _LIKEOS_UAPI_LIMITS_H

#ifndef NGROUPS_MAX
#define NGROUPS_MAX 32
#endif
#ifndef ARG_MAX
#define ARG_MAX 131072
#endif
#ifndef NAME_MAX
#define NAME_MAX 255
#endif
#ifndef PATH_MAX
#define PATH_MAX 4096
#endif
#ifndef PIPE_BUF
#define PIPE_BUF 4096
#endif
#ifndef XATTR_NAME_MAX
#define XATTR_NAME_MAX 255
#endif
#ifndef XATTR_SIZE_MAX
#define XATTR_SIZE_MAX 4096
#endif
#ifndef XATTR_LIST_MAX
#define XATTR_LIST_MAX 4096
#endif

#endif /* _LIKEOS_UAPI_LIMITS_H */

/*
 * <sys/fsuid.h> -- the filesystem user and group IDs.
 *
 * Here the IDs a file access is checked against are always the effective
 * ones; there is no separate filesystem ID to set.  setfsuid() and
 * setfsgid() therefore change nothing and return the current effective ID,
 * which is how these calls report a request they did not carry out: a
 * caller that needs to know calls them again and compares.  Asking for the
 * effective ID itself (or passing -1 to query) is the case that succeeds.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef _SYS_FSUID_H
#define _SYS_FSUID_H

#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

int setfsuid(uid_t fsuid);
int setfsgid(gid_t fsgid);

#ifdef __cplusplus
}
#endif

#endif /* _SYS_FSUID_H */

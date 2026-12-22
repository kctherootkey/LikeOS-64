/*
 * <sys/fanotify.h> -- fanotify_init() and fanotify_mark().
 *
 * Not provided by this system: both fail with ENOSYS.  The constants and
 * record layouts are in <linux/fanotify.h>.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef _SYS_FANOTIFY_H
#define _SYS_FANOTIFY_H

#include <stdint.h>
#include <linux/fanotify.h>

#ifdef __cplusplus
extern "C" {
#endif

int fanotify_init(unsigned int flags, unsigned int event_f_flags);
int fanotify_mark(int fanotify_fd, unsigned int flags, uint64_t mask,
		  int dirfd, const char *pathname);

#ifdef __cplusplus
}
#endif

#endif /* _SYS_FANOTIFY_H */

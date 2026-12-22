/*
 * <sys/sendfile.h> -- sendfile(), copying between two descriptors inside the
 * kernel.  Declared with the socket calls in <sys/socket.h>; this is the
 * header portable code includes it from.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef _SYS_SENDFILE_H
#define _SYS_SENDFILE_H

#include <sys/types.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

ssize_t sendfile(int out_fd, int in_fd, int64_t *offset, size_t count);

#ifdef __cplusplus
}
#endif

#endif /* _SYS_SENDFILE_H */

/* <linux/version.h> -- the interface level the user-space API headers of
 * this C library describe, in the numbering programs compare against to
 * decide whether a header provides a structure or request (for example
 * <linux/dma-buf.h> with the sync_file export and import requests) or
 * whether they must declare it themselves.  It states what the headers
 * offer, not which kernel runs: that is uname()'s business.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef _LIKEOS_UAPI_VERSION_H
#define _LIKEOS_UAPI_VERSION_H

#define KERNEL_VERSION(a, b, c) \
	(((a) << 16) + ((b) << 8) + ((c) > 255 ? 255 : (c)))
#define LINUX_VERSION_CODE KERNEL_VERSION(6, 0, 0)
#define LINUX_VERSION_MAJOR 6
#define LINUX_VERSION_PATCHLEVEL 0
#define LINUX_VERSION_SUBLEVEL 0

#endif

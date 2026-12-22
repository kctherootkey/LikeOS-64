/*
 * <linux/kcmp.h> -- the kcmp() comparison types.
 *
 * LikeOS has no kcmp() system call (there is no __NR_kcmp).  The types are
 * defined for code that names them, a system call filter for example.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef _LIKEOS_UAPI_KCMP_H
#define _LIKEOS_UAPI_KCMP_H

#include <linux/types.h>

enum kcmp_type {
	KCMP_FILE,
	KCMP_VM,
	KCMP_FILES,
	KCMP_FS,
	KCMP_SIGHAND,
	KCMP_IO,
	KCMP_SYSVSEM,
	KCMP_EPOLL_TFD,

	KCMP_TYPES,
};

/* The slot KCMP_EPOLL_TFD compares. */
struct kcmp_epoll_slot {
	__u32 efd;
	__u32 tfd;
	__u32 toff;
};

#endif /* _LIKEOS_UAPI_KCMP_H */

/*
 * Private: the vDSO functions the C library routes calls through
 * (src/misc/vdso.c).  __libc_vdso_sym() gives the function, or NULL when the
 * system call has to be made instead.  Each function returns what the system
 * call would: 0 or a negative errno (__vdso_time: the time or a negative
 * errno).
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef _LIBC_VDSO_H
#define _LIBC_VDSO_H

#include <time.h>
#include <sys/time.h>

enum {
	VDSO_CLOCK_GETTIME,
	VDSO_GETTIMEOFDAY,
	VDSO_TIME,
	VDSO_GETCPU,
	VDSO_CLOCK_GETRES,
	VDSO_NSYMS
};

typedef int (*vdso_clock_gettime_t)(clockid_t, struct timespec *);
typedef int (*vdso_gettimeofday_t)(struct timeval *, void *);
typedef long (*vdso_time_t)(long *);
typedef int (*vdso_getcpu_t)(unsigned *, unsigned *, void *);
typedef int (*vdso_clock_getres_t)(clockid_t, struct timespec *);

void *__libc_vdso_sym(int which) __attribute__((visibility("hidden")));

#endif /* _LIBC_VDSO_H */

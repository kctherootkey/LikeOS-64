/*
 * LikeOS -- the time of day in milliseconds, for programs from before
 * gettimeofday() and clock_gettime().
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef _SYS_TIMEB_H
#define _SYS_TIMEB_H

#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

struct timeb {
	time_t time;		/* seconds since 1970, UTC */
	unsigned short millitm;	/* and milliseconds */
	short timezone;		/* minutes west of Greenwich: always 0 */
	short dstflag;		/* always 0 */
};

int ftime(struct timeb *tp);

#ifdef __cplusplus
}
#endif

#endif /* _SYS_TIMEB_H */

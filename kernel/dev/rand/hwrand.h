/*
 * The processor's random number instructions, RDSEED and RDRAND.
 *
 * Not every processor has them, they may have nothing to give at the moment
 * (the carry flag says so), and on some they are broken: they report success
 * and return the same value for ever, all ones mostly.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef _KERNEL_HWRAND_H_
#define _KERNEL_HWRAND_H_

#include <kernel/uapi/types.h>

enum hw_random { HW_RDSEED, HW_RDRAND };

static inline bool hw_random_present(enum hw_random which)
{
	uint32_t a, b, c, d;

	__asm__ volatile("cpuid"
			 : "=a"(a), "=b"(b), "=c"(c), "=d"(d)
			 : "a"(0), "c"(0));
	if (which == HW_RDSEED && a < 7)
		return false;
	__asm__ volatile("cpuid"
			 : "=a"(a), "=b"(b), "=c"(c), "=d"(d)
			 : "a"(which == HW_RDSEED ? 7 : 1), "c"(0));
	return which == HW_RDSEED ? (b >> 18) & 1 : (c >> 30) & 1;
}

/* One attempt; false when there was nothing. */
static inline bool hw_random_try(enum hw_random which, uint64_t *v)
{
	bool ok;

	if (which == HW_RDSEED)
		__asm__ volatile("rdseed %0" : "=r"(*v), "=@ccc"(ok) : : "cc");
	else
		__asm__ volatile("rdrand %0" : "=r"(*v), "=@ccc"(ok) : : "cc");
	return ok;
}

/* For timing: varies with everything else the machine does, and more so in a
 * virtual one, where CPUID leaves the guest. */
static inline uint64_t hw_jitter_sample(void)
{
	uint32_t a, b, c, d, lo, hi;

	__asm__ volatile("cpuid"
			 : "=a"(a), "=b"(b), "=c"(c), "=d"(d)
			 : "a"(0), "c"(0));
	__asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
	return ((uint64_t)hi << 32) | lo;
}

#endif /* _KERNEL_HWRAND_H_ */

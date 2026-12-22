/*
 * resource.c - getrusage and the resource limits.
 *
 * The limits are the kernel's, per process (SYS_PRLIMIT64): getrlimit,
 * setrlimit and prlimit all go there.  rlim_t is 64 bits, so struct rlimit
 * and the kernel's struct rlimit64 are the same layout.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <sys/resource.h>
#include <string.h>
#include <errno.h>
#include <limits.h>
#include "syscall.h"

_Static_assert(sizeof(struct rlimit) == sizeof(struct rlimit64),
	       "struct rlimit must be the kernel's struct rlimit64");

int getrusage(int who, struct rusage *usage)
{
	if (!usage) {
		errno = EFAULT;
		return -1;
	}
	long ret = syscall2(SYS_GETRUSAGE, who, (long)usage);
	if (ret < 0) {
		errno = (int)-ret;
		return -1;
	}
	return 0;
}

/* A kernel without SYS_PRLIMIT64 (ENOSYS): what this library used to
 * report -- the descriptor table's size for RLIMIT_NOFILE, unlimited for the
 * rest -- and setting changes nothing. */
static int prlimit_legacy(int resource, const struct rlimit64 *new_limit,
			  struct rlimit64 *old_limit)
{
	if (resource < 0 || resource >= RLIMIT_NLIMITS) {
		errno = EINVAL;
		return -1;
	}
	if (old_limit) {
		old_limit->rlim_cur = resource == RLIMIT_NOFILE ?
					      OPEN_MAX :
					      RLIM64_INFINITY;
		old_limit->rlim_max = old_limit->rlim_cur;
	}
	(void)new_limit;
	return 0;
}

int prlimit64(pid_t pid, int resource, const struct rlimit64 *new_limit,
	      struct rlimit64 *old_limit)
{
	long ret = syscall4(SYS_PRLIMIT64, (long)pid, (long)resource,
			    (long)new_limit, (long)old_limit);
	if (ret == -ENOSYS && pid == 0)
		return prlimit_legacy(resource, new_limit, old_limit);
	if (ret < 0) {
		errno = (int)-ret;
		return -1;
	}
	return 0;
}

int prlimit(pid_t pid, int resource, const struct rlimit *new_limit,
	    struct rlimit *old_limit)
{
	return prlimit64(pid, resource, (const struct rlimit64 *)new_limit,
			 (struct rlimit64 *)old_limit);
}

int getrlimit(int resource, struct rlimit *rlim)
{
	if (!rlim) {
		errno = EFAULT;
		return -1;
	}
	return prlimit64(0, resource, NULL, (struct rlimit64 *)rlim);
}

int setrlimit(int resource, const struct rlimit *rlim)
{
	if (!rlim) {
		errno = EFAULT;
		return -1;
	}
	return prlimit64(0, resource, (const struct rlimit64 *)rlim, NULL);
}

int getrlimit64(int resource, struct rlimit64 *rlim)
{
	return getrlimit(resource, (struct rlimit *)rlim);
}

int setrlimit64(int resource, const struct rlimit64 *rlim)
{
	return setrlimit(resource, (const struct rlimit *)rlim);
}

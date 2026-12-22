/*
 * sys/resource.h - resource limits and usage (POSIX subset).
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef _SYS_RESOURCE_H
#define _SYS_RESOURCE_H

#include <sys/types.h>
#include <sys/time.h>
#include <sys/wait.h>   /* struct rusage and RUSAGE_* live there */

/* Resource limits */
typedef unsigned long rlim_t;

struct rlimit {
    rlim_t rlim_cur;
    rlim_t rlim_max;
};

#define RLIM_INFINITY   (~(rlim_t)0)
#define RLIM_SAVED_MAX  RLIM_INFINITY
#define RLIM_SAVED_CUR  RLIM_INFINITY

#define RLIMIT_CPU      0
#define RLIMIT_FSIZE    1
#define RLIMIT_DATA     2
#define RLIMIT_STACK    3
#define RLIMIT_CORE     4
#define RLIMIT_RSS      5
#define RLIMIT_NPROC    6
#define RLIMIT_NOFILE   7
#define RLIMIT_MEMLOCK  8
#define RLIMIT_AS       9
#define RLIMIT_LOCKS    10
#define RLIMIT_SIGPENDING 11
#define RLIMIT_MSGQUEUE 12
#define RLIMIT_NICE     13
#define RLIMIT_RTPRIO   14
#define RLIMIT_RTTIME   15
#define RLIMIT_NLIMITS  16
#define RLIM_NLIMITS    RLIMIT_NLIMITS

/* The kernel's own form of a limit (SYS_PRLIMIT64).  rlim_t is 64 bits
 * already, so struct rlimit is the same thing under another name. */
typedef unsigned long long rlim64_t;
struct rlimit64 {
    rlim64_t rlim_cur;
    rlim64_t rlim_max;
};
#define RLIM64_INFINITY (~(rlim64_t)0)

#ifdef __cplusplus
extern "C" {
#endif

/* setpriority()/getpriority() target selector */
#define PRIO_PROCESS 0
#define PRIO_PGRP    1
#define PRIO_USER    2

int getpriority(int which, id_t who);
int setpriority(int which, id_t who, int prio);
int getrusage(int who, struct rusage* usage);
int getrlimit(int resource, struct rlimit* rlim);
int setrlimit(int resource, const struct rlimit* rlim);
int getrlimit64(int resource, struct rlimit64* rlim);
int setrlimit64(int resource, const struct rlimit64* rlim);
/* Read and/or set a limit of process `pid' (0: the caller). */
int prlimit(pid_t pid, int resource, const struct rlimit* new_limit,
            struct rlimit* old_limit);
int prlimit64(pid_t pid, int resource, const struct rlimit64* new_limit,
              struct rlimit64* old_limit);

#ifdef __cplusplus
}
#endif

#endif /* _SYS_RESOURCE_H */

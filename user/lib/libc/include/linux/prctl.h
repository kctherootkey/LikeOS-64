/* <linux/prctl.h> -- the option numbers of prctl(), which <sys/prctl.h>
 * declares.  The ones the kernel acts on are listed first; for the rest
 * prctl() fails with EINVAL, the answer a caller probing for them expects
 * from a kernel without them.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef _LIKEOS_UAPI_PRCTL_H
#define _LIKEOS_UAPI_PRCTL_H

#define PR_SET_PDEATHSIG 1
#define PR_GET_PDEATHSIG 2
#define PR_GET_DUMPABLE 3
#define PR_SET_DUMPABLE 4
#define PR_SET_NAME 15
#define PR_GET_NAME 16
#define PR_SET_NO_NEW_PRIVS 38
#define PR_GET_NO_NEW_PRIVS 39
#define PR_SET_CHILD_SUBREAPER 36
#define PR_GET_CHILD_SUBREAPER 37
/* Options this system does not implement: prctl() fails with EINVAL, which
 * is the answer a caller probing for them expects from a kernel without
 * them. */
#define PR_GET_KEEPCAPS        7
#define PR_SET_KEEPCAPS        8
#define PR_SET_TIMERSLACK      29
#define PR_GET_TIMERSLACK      30
#define PR_TASK_PERF_EVENTS_DISABLE 31
#define PR_TASK_PERF_EVENTS_ENABLE  32
#define PR_MCE_KILL            33
#define PR_MCE_KILL_CLEAR      0
#define PR_MCE_KILL_SET        1
#define PR_MCE_KILL_GET        34
#define PR_SET_MM              35
#define PR_GET_TID_ADDRESS     40
#define PR_SET_THP_DISABLE     41
#define PR_GET_THP_DISABLE     42
#define PR_SET_SPECULATION_CTRL 53
#define PR_GET_SPECULATION_CTRL 52
#define PR_SET_VMA             0x53564d41
#define PR_SET_VMA_ANON_NAME   0
#define PR_GET_SECCOMP         21
#define PR_SET_SECCOMP         22
#define PR_CAPBSET_READ        23
#define PR_CAPBSET_DROP        24
#define PR_CAP_AMBIENT         47
#define PR_CAP_AMBIENT_IS_SET     1
#define PR_CAP_AMBIENT_RAISE      2
#define PR_CAP_AMBIENT_LOWER      3
#define PR_CAP_AMBIENT_CLEAR_ALL  4
#define PR_SET_PTRACER         0x59616d61
#define PR_SET_PTRACER_ANY     ((unsigned long)-1)

#endif

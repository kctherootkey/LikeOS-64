/* <sys/prctl.h> -- process control knobs.
 *
 * The subset that has meaning here: the thread name (PR_SET_NAME /
 * PR_GET_NAME) and the dumpable state (PR_GET_DUMPABLE / PR_SET_DUMPABLE,
 * kept by the kernel: it decides who may trace the process).  The other
 * well-known options are accepted and answered with their conventional
 * defaults so that portable start-up code (hardening, child-subreaper) runs
 * unchanged.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef _SYS_PRCTL_H
#define _SYS_PRCTL_H

#ifdef __cplusplus
extern "C" {
#endif

/* The option numbers live in <linux/prctl.h>, as elsewhere. */
#include <linux/prctl.h>

int prctl(int option, ...);

#ifdef __cplusplus
}
#endif

#endif /* _SYS_PRCTL_H */

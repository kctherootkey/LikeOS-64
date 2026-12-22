/*
 * <linux/sysctl.h> -- the top-level names of the old binary sysctl tree.
 *
 * There is no sysctl() system call here (the settings live under /proc/sys
 * where they exist).  The names are defined for software that still spells
 * them.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef _LINUX_SYSCTL_H
#define _LINUX_SYSCTL_H

#define CTL_MAXNAME 10

#define CTL_KERN    1
#define CTL_VM      2
#define CTL_NET     3
#define CTL_PROC    4
#define CTL_FS      5
#define CTL_DEBUG   6
#define CTL_DEV     7
#define CTL_BUS     8
#define CTL_ABI     9
#define CTL_CPU     10
#define CTL_ARLAN   254
#define CTL_S390DBF 5677
#define CTL_SUNRPC  7249
#define CTL_PM      9899
#define CTL_FRV     9898

#endif /* _LINUX_SYSCTL_H */

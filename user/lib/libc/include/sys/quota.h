/*
 * <sys/quota.h> -- disk quotas.
 *
 * No filesystem here keeps quotas: quotactl() fails with ENOSYS, which is
 * what a system built without quota support answers.  The command numbers
 * and the record layout are defined for software that handles quotas when
 * they exist.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef _SYS_QUOTA_H
#define _SYS_QUOTA_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define USRQUOTA  0
#define GRPQUOTA  1
#define PRJQUOTA  2
#define MAXQUOTAS 3

#define SUBCMDMASK  0x00ff
#define SUBCMDSHIFT 8
#define QCMD(cmd, type) (((cmd) << SUBCMDSHIFT) | ((type) & SUBCMDMASK))

#define Q_SYNC     0x800001
#define Q_QUOTAON  0x800002
#define Q_QUOTAOFF 0x800003
#define Q_GETFMT   0x800004
#define Q_GETINFO  0x800005
#define Q_SETINFO  0x800006
#define Q_GETQUOTA 0x800007
#define Q_SETQUOTA 0x800008

#define QIF_BLIMITS 1
#define QIF_SPACE   2
#define QIF_ILIMITS 4
#define QIF_INODES  8
#define QIF_BTIME   16
#define QIF_ITIME   32
#define QIF_LIMITS  (QIF_BLIMITS | QIF_ILIMITS)
#define QIF_USAGE   (QIF_SPACE | QIF_INODES)
#define QIF_TIMES   (QIF_BTIME | QIF_ITIME)
#define QIF_ALL     (QIF_LIMITS | QIF_USAGE | QIF_TIMES)

/* One user's or group's limits and usage (Q_GETQUOTA / Q_SETQUOTA). */
struct dqblk {
	uint64_t dqb_bhardlimit;
	uint64_t dqb_bsoftlimit;
	uint64_t dqb_curspace;
	uint64_t dqb_ihardlimit;
	uint64_t dqb_isoftlimit;
	uint64_t dqb_curinodes;
	uint64_t dqb_btime;
	uint64_t dqb_itime;
	uint32_t dqb_valid;
};

int quotactl(int cmd, const char *special, int id, char *addr);

#ifdef __cplusplus
}
#endif

#endif /* _SYS_QUOTA_H */

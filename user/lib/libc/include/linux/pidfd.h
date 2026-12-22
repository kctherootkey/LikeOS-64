/*
 * <linux/pidfd.h> -- process file descriptor flags, ioctls and the
 * pidfd_info record.
 *
 * This system has no process descriptors: pidfd_open(), pidfd_send_signal()
 * and P_PIDFD do not exist (waitid() answers P_PIDFD with EINVAL).  The
 * names are here for software that probes for the interface.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef _LINUX_PIDFD_H
#define _LINUX_PIDFD_H

#include <stdint.h>
#include <fcntl.h>
#include <sys/ioctl.h>

#define PIDFD_NONBLOCK O_NONBLOCK
#define PIDFD_THREAD   O_EXCL

#define PIDFD_SIGNAL_THREAD        (1U << 0)
#define PIDFD_SIGNAL_THREAD_GROUP  (1U << 1)
#define PIDFD_SIGNAL_PROCESS_GROUP (1U << 2)

#define PIDFD_INFO_PID      (1U << 0)
#define PIDFD_INFO_CREDS    (1U << 1)
#define PIDFD_INFO_CGROUPID (1U << 2)
#define PIDFD_INFO_EXIT     (1U << 3)
#define PIDFD_INFO_SIZE_VER0 64

struct pidfd_info {
	uint64_t mask;
	uint64_t cgroupid;
	uint32_t pid;
	uint32_t tgid;
	uint32_t ppid;
	uint32_t ruid;
	uint32_t rgid;
	uint32_t euid;
	uint32_t egid;
	uint32_t suid;
	uint32_t sgid;
	uint32_t fsuid;
	uint32_t fsgid;
	int32_t exit_code;
};

#define PIDFS_IOCTL_MAGIC 0xFF
#define PIDFD_GET_INFO _IOWR(PIDFS_IOCTL_MAGIC, 11, struct pidfd_info)

#endif /* _LINUX_PIDFD_H */

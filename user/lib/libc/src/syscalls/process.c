/*
 * Process and thread calls: waitid, close_range, unshare, setns, getcpu,
 * sched_getcpu, tgkill.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <sys/wait.h>
#include <sched.h>
#include <signal.h>
#include <unistd.h>
#include <errno.h>
#include "syscall.h"
#include "../misc/vdso.h"

static int ret_errno(long ret)
{
	if (ret < 0) {
		errno = (int)-ret;
		return -1;
	}
	return (int)ret;
}

int waitid(idtype_t idtype, id_t id, siginfo_t *info, int options)
{
	return ret_errno(syscall5(SYS_WAITID, (long)idtype, (long)id,
				  (long)info, (long)options, 0));
}

int close_range(unsigned int first, unsigned int last, int flags)
{
	return ret_errno(syscall3(SYS_CLOSE_RANGE, (long)first, (long)last,
				  (long)(unsigned int)flags));
}

ssize_t copy_file_range(int fd_in, off_t *off_in, int fd_out, off_t *off_out,
			size_t len, unsigned int flags)
{
	long ret = syscall6(SYS_COPY_FILE_RANGE, (long)fd_in, (long)off_in,
			    (long)fd_out, (long)off_out, (long)len,
			    (long)flags);

	if (ret < 0) {
		errno = (int)-ret;
		return -1;
	}
	return (ssize_t)ret;
}

int unshare(int flags)
{
	return ret_errno(syscall1(SYS_UNSHARE, (long)flags));
}

int setns(int fd, int nstype)
{
	return ret_errno(syscall2(SYS_SETNS, (long)fd, (long)nstype));
}

int getcpu(unsigned int *cpu, unsigned int *node)
{
	vdso_getcpu_t v = (vdso_getcpu_t)__libc_vdso_sym(VDSO_GETCPU);
	long ret = v ? v(cpu, node, (void *)0) :
		       syscall3(SYS_GETCPU, (long)cpu, (long)node, 0);
	return ret_errno(ret);
}

int sched_getcpu(void)
{
	unsigned int cpu;
	if (getcpu(&cpu, (unsigned int *)0) != 0)
		return -1;
	return (int)cpu;
}

int tgkill(pid_t tgid, pid_t tid, int sig)
{
	return ret_errno(syscall3(SYS_TGKILL, (long)tgid, (long)tid,
				  (long)sig));
}

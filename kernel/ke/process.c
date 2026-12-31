// LikeOS -- process identity, sessions, process groups and rusage.
//
// Copyright (C) 2026 The LikeOS Project

#include <kernel/fs/file.h>
#include <kernel/ke/sched.h>
#include <kernel/uapi/bug.h>
#include <kernel/ke/syscall.h>
#include <kernel/mm/memory.h>
#include <kernel/ke/timer.h>
#include <kernel/fs/devfs.h>
#include <kernel/fs/icache.h>
#include <kernel/ke/uaccess.h>
#include <kernel/uapi/rusage.h>
#include <kernel/ke/signal.h>
#include <kernel/ke/task_path.h>
#include <kernel/ke/percpu.h>

int64_t sys_setpgid(uint64_t pid, uint64_t pgid)
{
	task_t *cur = sched_current();
	if (!cur)
		return -EFAULT;
	if (pid == 0) {
		pid = (uint64_t)cur->id;
	}
	if (pgid == 0) {
		pgid = pid;
	}
	task_t *t = sched_find_task_by_id((uint32_t)pid);
	if (!t) {
		return -ESRCH;
	}
	t->pgid = (int)pgid;
	return 0;
}

int64_t sys_getpgrp(void)
{
	task_t *cur = sched_current();
	if (!cur)
		return -EFAULT;
	return cur->pgid;
}

int64_t sys_tcgetpgrp(uint64_t fd)
{
	task_t *cur = sched_current();
	if (!cur)
		return -EFAULT;
	/* Held only while the terminal behind it is resolved: devfs_get_tty()
	 * reads the file, and the terminal it returns is owned by the device
	 * layer, not by this descriptor, so it outlives the hold. */
	vfs_file_t *file = fdget(cur, (int)fd);
	tty_t *tty = NULL;
	if (task_fd_is_console(cur, fd)) {
		tty = cur->ctty ? cur->ctty : tty_get_console();
	}
	if (file) {
		uintptr_t mk = (uintptr_t)file;
		if (mk >= 1 && mk <= 3) {
			tty = cur->ctty ? cur->ctty : tty_get_console();
		} else {
			tty = devfs_get_tty(file);
		}
		fdput(file);
	}
	if (!tty) {
		return -ENOTTY;
	}
	return tty->fg_pgid;
}

int64_t sys_tcsetpgrp(uint64_t fd, uint64_t pgrp)
{
	task_t *cur = sched_current();
	if (!cur)
		return -EFAULT;
	/* Held only while the terminal behind it is resolved: devfs_get_tty()
	 * reads the file, and the terminal it returns is owned by the device
	 * layer, not by this descriptor, so it outlives the hold. */
	vfs_file_t *file = fdget(cur, (int)fd);
	tty_t *tty = NULL;
	if (task_fd_is_console(cur, fd)) {
		tty = cur->ctty ? cur->ctty : tty_get_console();
	}
	if (file) {
		uintptr_t mk = (uintptr_t)file;
		if (mk >= 1 && mk <= 3) {
			tty = cur->ctty ? cur->ctty : tty_get_console();
		} else {
			tty = devfs_get_tty(file);
		}
		fdput(file);
	}
	if (!tty) {
		return -ENOTTY;
	}
	/* The rules of TIOCSPGRP (tty.c): the caller's own controlling
	 * terminal, still its session's, and a group of that session. */
	if (!capable() && (cur->ctty != tty || tty->sid != cur->sid))
		return -EPERM;
	if ((int64_t)pgrp < 0)
		return -EINVAL;
	if (pgrp > 0 && tty->sid > 0 &&
	    sched_pgrp_in_session((int)pgrp, tty->sid) < 0)
		return -EPERM;
	tty->fg_pgid = (int)pgrp;
	return 0;
}

// POSIX setsid(2) - create a new session.
// On success the calling process becomes session leader, gets a new
// process group, and is detached from any controlling tty.  Returns
// the new session ID (the pid).  Returns -EPERM if the caller is
// already a process-group leader.
int64_t sys_setsid(void)
{
	task_t *cur = sched_current();
	if (!cur)
		return -EFAULT;
	if (cur->pgid == (int)cur->id) {
		return -EPERM;
	}
	cur->sid = (int)cur->id;
	cur->pgid = (int)cur->id;
	cur->ctty = NULL;
	/* A privileged process starting a session starts something that is
	 * not the login it ran in -- getty taking a terminal for the next
	 * login, a server's per-connection child (sshd) -- so it leaves that
	 * login, until a login sets one (/proc/self/loginuid).  A user's own
	 * setsid() -- every terminal window does it -- stays in the login. */
	if (capable()) {
		cur->login_uid = TASK_LOGIN_UNSET;
		cur->login_session = TASK_LOGIN_UNSET;
	}
	return cur->id;
}

// POSIX getsid(2) - return session ID of process pid (0 = self).
int64_t sys_getsid(uint64_t pid)
{
	task_t *cur = sched_current();
	if (!cur)
		return -EFAULT;
	if (pid == 0)
		return cur->sid;
	task_t *t = sched_find_task_by_id((uint32_t)pid);
	if (!t)
		return -ESRCH;
	return t->sid;
}

// POSIX getpgid(2) - return process-group ID of process pid (0 = self).
int64_t sys_getpgid(uint64_t pid)
{
	task_t *cur = sched_current();
	if (!cur)
		return -EFAULT;
	if (pid == 0)
		return cur->pgid;
	task_t *t = sched_find_task_by_id((uint32_t)pid);
	if (!t)
		return -ESRCH;
	return t->pgid;
}

// POSIX getrusage(2) - resource usage.
//
// The CPU times are real: every timer interrupt charges the time since the
// previous one on that CPU to utime_us or stime_us of the task it interrupted,
// by the privilege level it interrupted (see timer_irq_handler), so the
// accounting already exists and only needs reporting.  wait4() has been reporting a dead child's times from the same
// counters all along; this is the same conversion for a live process.
//
// Resolution is one timer tick, so a process that has run for less than a tick
// reads as zero.  That is the honest answer at this sampling rate, not a bug.
//
// The remaining fields stay zero because nothing counts them yet: there is no
// per-task page-fault or resident-set accounting to report.
/*
 * struct rusage, in the layout every other Unix uses on x86-64 and exactly as
 * userspace declares it in <sys/wait.h>: two timevals then fourteen longs.
 *
 * THE FIELDS AND THE SIZE HERE ARE AN ABI CONTRACT WITH THAT HEADER, because
 * neither getrusage(2) nor wait4(2) carries a length -- the kernel copies a
 * fixed-size structure and the two declarations have to agree exactly.  They
 * did not: this was 144 bytes of `ru_pad' against a header declaring 72, and
 * sys_getrusage copied its own sizeof() to the caller, so every getrusage()
 * wrote 72 bytes PAST the end of the caller's structure.
 *
 * That is a kernel buffer overflow into userspace, and it is as bad as it
 * sounds.  It survived so long because the damage lands on whatever the caller
 * keeps after the structure: harmless padding in one program, a saved return
 * address in the next.  gdb was the second kind -- get_run_time() puts its
 * rusage in an 88-byte frame with the return address just past it, so the
 * overflow replaced that return address with a zeroed pad word and the process
 * jumped to 0 on return, with no instruction bytes at RIP and nothing on the
 * stack to say where it came from.
 *
 * The named fields the kernel does not account for yet are reported as zero.
 * They are declared rather than padded so this and the header can be read
 * against each other.
 */

#define K_RUSAGE_SELF 0
#define K_RUSAGE_CHILDREN (-1)
#define K_RUSAGE_THREAD 1

int64_t sys_getrusage(uint64_t who, uint64_t uptr)
{
	if (!uptr)
		return -EFAULT;
	if (!validate_user_ptr(uptr, sizeof(struct k_rusage_compat)))
		return -EFAULT;

	struct k_rusage_compat ru;
	for (size_t i = 0; i < sizeof(ru); i++)
		((uint8_t *)&ru)[i] = 0;

	task_t *cur = sched_current();
	uint64_t utime = 0, stime = 0;

	switch ((int)(int32_t)who) {
	case K_RUSAGE_SELF:
		/* The whole process: every thread, those that have exited
		 * included -- not the calling thread's share of it. */
		task_proc_cputime(cur, &utime, &stime);
		break;
	case K_RUSAGE_CHILDREN:
		/* The children this process has waited for, each with the
		 * children IT waited for (added as waitpid() reaps them). */
		task_proc_child_cputime(cur, &utime, &stime);
		break;
	case K_RUSAGE_THREAD:
		/* The calling thread alone: its own counters, which the
		 * timer interrupt charges while it runs (hence the atomic
		 * reads), the same figure CLOCK_THREAD_CPUTIME_ID adds up. */
		if (cur) {
			utime = __atomic_load_n(&cur->utime_us,
						__ATOMIC_RELAXED);
			stime = __atomic_load_n(&cur->stime_us,
						__ATOMIC_RELAXED);
		}
		break;
	default:
		return -EINVAL;
	}
	cputime_to_timeval(utime, &ru.ru_utime_sec, &ru.ru_utime_usec);
	cputime_to_timeval(stime, &ru.ru_stime_sec, &ru.ru_stime_usec);

	if (copy_to_user((void *)uptr, &ru, sizeof(ru)) != 0)
		return -EFAULT;
	return 0;
}

// SYS_GETPPID - get parent process ID
int64_t sys_getppid(void)
{
	task_t *cur = sched_current();
	if (!cur)
		return 0;
	return sched_get_ppid(cur);
}

// SYS_GETPID - get process ID (thread group ID)
// With thread groups, getpid() returns the tgid (thread group leader's ID)
// which is the same for all threads in the process.
int64_t sys_getpid(void)
{
	task_t *cur = sched_current();
	if (!cur)
		return -1;
	// Return tgid (thread group ID) which equals id for single-threaded processes
	return cur->tgid;
}

// SYS_GETTID - get thread ID (unique per thread)
int64_t sys_gettid(void)
{
	task_t *cur = sched_current();
	if (!cur)
		return -ESRCH;
	return cur->id; // TID is always the unique task ID
}

// SYS_SET_TID_ADDRESS - set address for clear-on-exit notification
int64_t sys_set_tid_address(uint64_t tidptr)
{
	task_t *cur = sched_current();
	if (!cur)
		return -ESRCH;

	if (tidptr && validate_user_ptr(tidptr, sizeof(int))) {
		cur->clear_child_tid = (uint64_t *)tidptr;
	} else {
		cur->clear_child_tid = NULL;
	}

	return cur->id;
}

// prctl options handled by the kernel
#define PR_SET_PDEATHSIG 1
#define PR_GET_PDEATHSIG 2
#define PR_GET_DUMPABLE 3
#define PR_SET_DUMPABLE 4

/* SYS_PERSONALITY - set what the caller's later programs are executed with
 * (ADDR_NO_RANDOMIZE; the other flags are kept and have no effect), and
 * return the value before.  0xffffffff only asks. */
int64_t sys_personality(uint64_t persona)
{
	task_t *cur = sched_current();
	uint32_t old;

	if (!cur)
		return -ESRCH;
	old = cur->personality;
	if ((uint32_t)persona != 0xffffffffU)
		cur->personality = (uint32_t)persona;
	return (int64_t)old;
}

/* SYS_PRCTL - process control.  The kernel side covers the dumpable state:
 * a process that dropped privileges with setuid() is not dumpable
 * (cred_drop_dumpable_on_change), and asks to be traceable by its new owner
 * again with PR_SET_DUMPABLE 1 -- or, holding secrets, makes itself
 * untraceable with PR_SET_DUMPABLE 0.  Only 0 and 1 may be set.  Options the
 * kernel does not know are EINVAL; the C library answers the ones that need
 * no kernel state itself. */
int64_t sys_prctl(uint64_t option, uint64_t arg2, uint64_t arg3,
		  uint64_t arg4, uint64_t arg5)
{
	task_t *cur = sched_current();

	(void)arg3;
	(void)arg4;
	(void)arg5;
	if (!cur)
		return -ESRCH;
	switch (option) {
	case PR_SET_PDEATHSIG:
		/* The signal this thread gets when the thread that created
		 * it exits (task_pdeath_notify()); 0 turns it off. */
		if (arg2 >= NSIG)
			return -EINVAL;
		__atomic_store_n(&cur->pdeath_signal, (int)arg2,
				 __ATOMIC_SEQ_CST);
		return 0;
	case PR_GET_PDEATHSIG: {
		int sig = __atomic_load_n(&cur->pdeath_signal, __ATOMIC_SEQ_CST);

		if (copy_to_user((void *)arg2, &sig, sizeof(sig)) != 0)
			return -EFAULT;
		return 0;
	}
	case PR_GET_DUMPABLE:
		return task_dumpable(cur) ? 1 : 0;
	case PR_SET_DUMPABLE:
		if (arg2 > 1)
			return -EINVAL;
		task_set_dumpable(cur, (int)arg2);
		return 0;
	default:
		return -EINVAL;
	}
}

// arch_prctl codes
#define ARCH_SET_GS 0x1001
#define ARCH_SET_FS 0x1002
#define ARCH_GET_FS 0x1003
#define ARCH_GET_GS 0x1004

// SYS_ARCH_PRCTL - architecture-specific thread state
int64_t sys_arch_prctl(uint64_t code, uint64_t addr)
{
	task_t *cur = sched_current();
	if (!cur)
		return -ESRCH;

	switch (code) {
	case ARCH_SET_FS: {
		/* Reject any address whose top bit (bit 47) is 1.  A user
             * task may only set FS to USER-space addresses.  Canonical
             * checking alone (allowing top == 0x1FFFF, i.e. kernel half)
             * would let user code point FS at an arbitrary kernel VA,
             * which then poisons every libc stack-canary read
             * (`mov %fs:0x28, %rax`) and any other FS-relative TLS
             * access.  The resulting #PF can land in kernel mode if
             * triggered while the kernel is between SWAPGS / sysret —
             * a wild fault that is almost impossible to reproduce. */
		if (addr != 0 && (addr >> 47) != 0)
			return -EINVAL;
		task_set_fs_base(cur, addr);
		// Apply immediately
		task_load_tls(cur);
		return 0;
	}

	case ARCH_GET_FS:
		/* copy_to_user(): no write into a PROT_NONE page. */
		if (copy_to_user((void *)addr, &cur->fs_base,
				 sizeof(uint64_t)) != 0)
			return -EFAULT;
		return 0;

	case ARCH_SET_GS: {
		/* Reject kernel addresses (top bit set) — same rationale as
             * ARCH_SET_FS above. */
		if (addr != 0 && (addr >> 47) != 0)
			return -EINVAL;
		task_user_gs_set(cur, addr);
		return 0;
	}

	case ARCH_GET_GS:
		task_user_gs_sync(cur);
		/* copy_to_user(): no write into a PROT_NONE page. */
		if (copy_to_user((void *)addr, &cur->gs_base,
				 sizeof(uint64_t)) != 0)
			return -EFAULT;
		return 0;

	default:
		return -EINVAL;
	}
}

/* ---- Resource limits --------------------------------------------------
 *
 * Per process, inherited across fork and kept across exec: every thread
 * carries a copy (the task-struct copy of fork and clone hands it on), and
 * a change is written into all of them together, under the task-list lock,
 * so whichever thread asks reads the same.  Enforced where the kernel has
 * the mechanism: RLIMIT_NOFILE by the descriptor allocator, RLIMIT_STACK by
 * the size exec gives the main thread's stack.  The others are kept and
 * reported. */

void task_rlimit_defaults(task_t *t)
{
	for (int i = 0; i < RLIM_NLIMITS; i++) {
		t->rlim[i].rlim_cur = RLIM64_INFINITY;
		t->rlim[i].rlim_max = RLIM64_INFINITY;
	}
	t->rlim[RLIMIT_NOFILE].rlim_cur = TASK_NOFILE_DEFAULT;
	t->rlim[RLIMIT_NOFILE].rlim_max = TASK_MAX_FDS;
	t->rlim[RLIMIT_STACK].rlim_cur = USER_STACK_SIZE;
	t->rlim[RLIMIT_CORE].rlim_cur = 0;
	t->rlim[RLIMIT_MEMLOCK].rlim_cur = 8ULL << 20;
	t->rlim[RLIMIT_MEMLOCK].rlim_max = 8ULL << 20;
	t->rlim[RLIMIT_MSGQUEUE].rlim_cur = 819200;
	t->rlim[RLIMIT_MSGQUEUE].rlim_max = 819200;
	t->rlim[RLIMIT_NICE].rlim_cur = 0;
	t->rlim[RLIMIT_NICE].rlim_max = 0;
	t->rlim[RLIMIT_RTPRIO].rlim_cur = 0;
	t->rlim[RLIMIT_RTPRIO].rlim_max = 0;
}

/* May `cur' read and change `t's limits?  Its own process, a process of
 * the same user (all three ids of each kind alike), or root. */
static bool rlimit_may_access(task_t *cur, task_t *t)
{
	const cred_t *a = &cur->cred, *b = &t->cred;

	if ((cur->tgid ? cur->tgid : cur->id) == (t->tgid ? t->tgid : t->id))
		return true;
	if (capable())
		return true;
	return a->uid == b->uid && a->uid == b->euid && a->uid == b->suid &&
	       a->gid == b->gid && a->gid == b->egid && a->gid == b->sgid;
}

/* SYS_PRLIMIT64 (pid, resource, new, old): read and/or set one limit of a
 * process.  pid 0 is the caller's own.  0, or -EINVAL (unknown resource,
 * soft above hard), -EPERM (another user's process, a hard limit raised
 * without privilege, a descriptor limit past the table), -ESRCH, -EFAULT. */
int64_t sys_prlimit64(uint64_t pid, uint64_t resource, uint64_t new_ptr,
		      uint64_t old_ptr)
{
	task_t *cur = sched_current();
	struct k_rlimit64 nl, ol;
	bool privileged = capable() != 0;
	int64_t ret = 0;
	uint64_t fl;

	if (!cur)
		return -ESRCH;
	if (resource >= RLIM_NLIMITS)
		return -EINVAL;
	if (new_ptr) {
		if (copy_from_user(&nl, (const void *)new_ptr, sizeof(nl)) != 0)
			return -EFAULT;
		if (nl.rlim_cur > nl.rlim_max)
			return -EINVAL;
		if (resource == RLIMIT_NOFILE && nl.rlim_max > TASK_MAX_FDS)
			return -EPERM;
	}

	spin_lock_irqsave(&g_task_list_lock, &fl);
	task_t *t = (pid == 0) ? cur :
				 sched_find_task_by_id_locked((uint32_t)pid);
	task_t *leader, *src = NULL, *w;

	if (!t || (int64_t)(int32_t)pid < 0) {
		ret = -ESRCH;
		goto out;
	}
	/* The limits are the process's: read from a thread of it that still
	 * runs -- the leader may have left with its threads still going (the
	 * process is alive under its pid then). */
	leader = t->group_leader ? t->group_leader : t;
	if (!task_ptr_ok(leader))
		leader = t;
	if (!t->has_exited) {
		src = t;
	} else {
		for_each_thread(leader, w) {
			if (!w->has_exited) {
				src = w;
				break;
			}
		}
	}
	if (!src) {
		ret = -ESRCH;
		goto out;
	}
	if (!rlimit_may_access(cur, src)) {
		ret = -EPERM;
		goto out;
	}
	ol = src->rlim[resource];
	if (new_ptr) {
		if (nl.rlim_max > ol.rlim_max && !privileged) {
			ret = -EPERM;
			goto out;
		}
		/* Every thread of the process; a thread created meanwhile
		 * copies them under this same lock (thread_group_link_locked).
		 * The leader and `t' too, which a walk past an exited leader
		 * does not reach. */
		for_each_thread(leader, w)
			w->rlim[resource] = nl;
		leader->rlim[resource] = nl;
		t->rlim[resource] = nl;
	}
out:
	spin_unlock_irqrestore(&g_task_list_lock, fl);
	if (ret == 0 && old_ptr &&
	    copy_to_user((void *)old_ptr, &ol, sizeof(ol)) != 0)
		ret = -EFAULT;
	return ret;
}

/* fork and clone: the new task is created with no parent-death signal of
 * its own (it asks with PR_SET_PDEATHSIG) and records the thread that made
 * it -- a thread made with CLONE_THREAD keeps its creator's record, since
 * its parent is its process's. */
void task_pdeath_fork(task_t *child, task_t *creator, bool is_thread)
{
	child->pdeath_signal = 0;
	child->pdeath_pending = false;
	if (!is_thread) {
		child->pdeath_creator_id = creator->id;
		child->pdeath_creator_inc = creator->incarnation;
	}
}

/* SYS_GETCPU (cpu, node, unused): the processor the caller is running on
 * (it may have moved by the time it looks), node 0. */
int64_t sys_getcpu(uint64_t cpu_ptr, uint64_t node_ptr, uint64_t unused)
{
	unsigned cpu = this_cpu_id();
	unsigned node = 0;

	(void)unused;
	if (cpu_ptr && copy_to_user((void *)cpu_ptr, &cpu, sizeof(cpu)) != 0)
		return -EFAULT;
	if (node_ptr && copy_to_user((void *)node_ptr, &node, sizeof(node)) != 0)
		return -EFAULT;
	return 0;
}

#define UNSHARE_CLONE_FS 0x00000200
#define UNSHARE_CLONE_FILES 0x00000400

/* SYS_UNSHARE (flags): give the calling thread its own copy of what it
 * shares.  CLONE_FILES (its own descriptor table) and CLONE_FS (its own
 * working directory, root and umask) are done.  Every namespace flag is
 * -EINVAL -- there are no namespaces, and a caller asking for one must hear
 * so rather than believe it got one -- and so is anything else.  0 does
 * nothing. */
int64_t sys_unshare(uint64_t flags)
{
	task_t *cur = sched_current();

	if (!cur)
		return -ESRCH;
	if (flags & ~(uint64_t)(UNSHARE_CLONE_FS | UNSHARE_CLONE_FILES))
		return -EINVAL;
	if (flags & UNSHARE_CLONE_FILES) {
		int rc = files_exec_unshare(cur, NULL);

		if (rc < 0)
			return rc;
	}
	if (flags & UNSHARE_CLONE_FS)
		task_fs_unshare(cur);
	return 0;
}

/* SYS_SETNS (fd, nstype): there are no namespaces to join. */
int64_t sys_setns(uint64_t fd, uint64_t nstype)
{
	(void)fd;
	(void)nstype;
	return -ENOSYS;
}

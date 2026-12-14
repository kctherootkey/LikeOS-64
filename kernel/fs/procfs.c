// LikeOS -- /proc: processes and a few system facts, as files.
//
// The process listing itself lives behind SYS_GETPROCINFO; this tree
// carries the per-process paths programs open by name -- /proc/self/exe,
// /proc/self/fd/N, /proc/<pid>/maps, cmdline -- and the classic system
// files (uptime, meminfo, version, cpuinfo).
//
// Copyright (C) 2026 The LikeOS Project

#include <kernel/ke/rcu.h>
#include <kernel/fs/pseudofs.h>
#include <kernel/fs/pathbuf.h>
#include <kernel/ke/task_path.h>
#include <kernel/fs/chrdev.h>
#include <kernel/mm/rwsem.h>
#include <kernel/fs/vfs.h>
#include <kernel/fs/file.h>
#include <kernel/fs/devfs.h>
#include <kernel/ke/sched.h>
#include <kernel/ke/syscall.h>
#include <kernel/ke/timer.h>
#include <kernel/ke/cred.h>
#include <kernel/mm/memory.h>
#include <kernel/fs/icache.h>
#include <kernel/fs/dcache.h>
#include <kernel/net/net.h>
#include <kernel/ke/pipe.h>
#include <kernel/ke/smp.h>
#include <kernel/hal/lapic.h>
#include <kernel/io/console.h>
#include <kernel/ke/userinit.h>
#include <kernel/uapi/dirent.h>
#include <kernel/ke/storage.h> /* the root device for /proc/mounts */
#include <kernel/dev/input/input.h>
#include <kernel/dev/i2c/i2c.h>

/* /proc/partitions and /proc/diskstats (kernel/dev/block/blk_sysfs.c) */
long blk_proc_partitions_show(struct pfs_node *n, char *buf, long cap);
long blk_proc_diskstats_show(struct pfs_node *n, char *buf, long cap);

static struct pfs g_procfs;

static int parse_pid(const char *s, int *out)
{
	int v = 0;

	if (!*s)
		return 0;
	for (; *s; s++) {
		if (*s < '0' || *s > '9')
			return 0;
		v = v * 10 + (*s - '0');
		if (v > 1000000)
			return 0;
	}
	*out = v;
	return 1;
}

/* A process is listed when it is a thread-group leader the caller may see. */
/* The task with id `pid', pinned (sched_task_pin()) so that it stays
 * allocated while the caller reads it -- it can exit and be reaped the
 * moment the task list's lock is let go of.  NULL when there is none or it
 * is hidden.  Every caller declares its pointer with PROC_TASK, which unpins
 * it however the caller returns. */
static task_t *proc_task(int pid)
{
	uint64_t fl;
	task_t *t;

	spin_lock_irqsave(&g_task_list_lock, &fl);
	t = sched_find_task_by_id_locked((uint32_t)pid);
	if (t && (sched_task_hidden(t) || sched_task_released(t) ||
		  !sched_task_pin(t)))
		t = NULL;
	spin_unlock_irqrestore(&g_task_list_lock, fl);
	return t;
}

static void proc_task_release(task_t **tp)
{
	if (*tp)
		sched_task_unpin(*tp);
}

#define PROC_TASK(v) task_t *v __attribute__((cleanup(proc_task_release)))

/* task_may_access() for a task from proc_task(), under the task list's
 * lock: it walks the task's thread group, and the pin keeps the task and
 * its leader, not the other threads. */
static int proc_may_access(task_t *t, int mode)
{
	uint64_t fl;
	int r;

	spin_lock_irqsave(&g_task_list_lock, &fl);
	r = task_may_access(t, mode);
	spin_unlock_irqrestore(&g_task_list_lock, fl);
	return r;
}

/* The image generation of t's address space, read before the access check
 * (exec_gen, sched.h). */
static uint64_t proc_exec_gen(task_t *t)
{
	return __atomic_load_n(&task_mm_owner(t)->exec_gen, __ATOMIC_SEQ_CST);
}

/* ---- /proc/<pid>/... files ---- */

static long show_cmdline(struct pfs_node *n, char *buf, long cap)
{
	PROC_TASK(t) = proc_task((int)n->arg2);
	long p = 0;

	if (!t || proc_may_access(t, ACCESS_READ) != 0)
		return 0;
	/* argv joined by spaces in the kernel; the file wants NUL
	 * separators. */
	for (const char *q = t->cmdline; *q; q++) {
		if (p < cap)
			buf[p] = (*q == ' ') ? 0 : *q;
		p++;
	}
	if (p < cap)
		buf[p] = 0;
	return p + 1;
}

static long show_comm(struct pfs_node *n, char *buf, long cap)
{
	PROC_TASK(t) = proc_task((int)n->arg2);

	if (!t)
		return 0;
	return pfs_printf(buf, cap, 0, "%s\n", t->comm);
}

static const char *state_letter(task_t *t)
{
	switch (t->state) {
	case TASK_READY:
	case TASK_RUNNING:
		return "R";
	case TASK_BLOCKED:
		return "S";
	case TASK_STOPPED:
		return "T";
	case TASK_ZOMBIE:
		return "Z";
	default:
		return "?";
	}
}

static long show_stat(struct pfs_node *n, char *buf, long cap)
{
	PROC_TASK(t) = proc_task((int)n->arg2);
	uint64_t utime, stime, cutime, cstime;

	if (!t)
		return 0;
	/* The PROCESS's times, as this file reports them: every thread, live
	 * or gone, and (cutime, cstime) the children it has waited for. */
	task_proc_cputime(t, &utime, &stime);
	task_proc_child_cputime(t, &cutime, &cstime);
	/* utime, stime and starttime in clock ticks of sysconf(_SC_CLK_TCK),
	 * as the format specifies -- not the timer's calibrated ticks. */
	return pfs_printf(buf, cap, 0,
			  "%d (%s) %s %d %d %d 0 -1 0 0 0 0 0 %llu %llu %llu %llu 20 0 %d 0 %llu 0 0\n",
			  t->id, t->comm, state_letter(t), sched_get_ppid(t),
			  t->pgid, t->sid,
			  (unsigned long long)timer_us_to_user_hz(utime),
			  (unsigned long long)timer_us_to_user_hz(stime),
			  (unsigned long long)timer_us_to_user_hz(cutime),
			  (unsigned long long)timer_us_to_user_hz(cstime),
			  t->group_leader ? t->group_leader->nr_threads : 1,
			  (unsigned long long)timer_ticks_to_user_hz(t->start_tick));
}

static long show_status(struct pfs_node *n, char *buf, long cap)
{
	PROC_TASK(t) = proc_task((int)n->arg2);
	long p = 0;

	if (!t)
		return 0;
	p = pfs_printf(buf, cap, p, "Name:\t%s\n", t->comm);
	p = pfs_printf(buf, cap, p, "State:\t%s\n", state_letter(t));
	p = pfs_printf(buf, cap, p, "Tgid:\t%d\n", t->tgid);
	p = pfs_printf(buf, cap, p, "Pid:\t%d\n", t->id);
	p = pfs_printf(buf, cap, p, "PPid:\t%d\n", sched_get_ppid(t));
	p = pfs_printf(buf, cap, p, "Uid:\t%u\t%u\t%u\t%u\n", t->cred.uid,
		       t->cred.euid, t->cred.suid, t->cred.fsuid);
	p = pfs_printf(buf, cap, p, "Gid:\t%u\t%u\t%u\t%u\n", t->cred.gid,
		       t->cred.egid, t->cred.sgid, t->cred.fsgid);
	p = pfs_printf(buf, cap, p, "Threads:\t%d\n",
		       t->group_leader ? t->group_leader->nr_threads : 1);
	{
		/* Pending: the thread's own (SigPnd) and its process's
		 * (ShdPnd); SigBlk the thread's mask. */
		kernel_sigset_t shd;

		signal_shared_pending_get(t, &shd);
		p = pfs_printf(buf, cap, p, "SigPnd:\t%016llx\n",
			       (unsigned long long)t->signals.pending.sig[0]);
		p = pfs_printf(buf, cap, p, "ShdPnd:\t%016llx\n",
			       (unsigned long long)shd.sig[0]);
		p = pfs_printf(buf, cap, p, "SigBlk:\t%016llx\n",
			       (unsigned long long)t->signals.blocked.sig[0]);
	}
	return p;
}

/* /proc/<pid>/loginuid and sessionid: the login the process belongs to
 * (task_t::login_uid), 4294967295 for none.  Anyone may read them, as they
 * may read the uids in status. */
static long show_loginuid(struct pfs_node *n, char *buf, long cap)
{
	PROC_TASK(t) = proc_task((int)n->arg2);

	if (!t)
		return 0;
	return pfs_printf(buf, cap, 0, "%u",
			  __atomic_load_n(&t->login_uid, __ATOMIC_ACQUIRE));
}

static long show_sessionid(struct pfs_node *n, char *buf, long cap)
{
	PROC_TASK(t) = proc_task((int)n->arg2);

	if (!t)
		return 0;
	return pfs_printf(buf, cap, 0, "%u",
			  __atomic_load_n(&t->login_session,
					  __ATOMIC_ACQUIRE));
}

/* A login records itself: writing a uid to /proc/self/loginuid makes the
 * writer that user's login, with a session id never used before, and every
 * process it starts from then on belongs to it.  Only root may, and only
 * for itself -- a login runs as root until it becomes the user.  Writing
 * 4294967295 leaves the login. */
static long store_loginuid(struct pfs_node *n, const char *buf, long len)
{
	task_t *cur = sched_current();
	uint64_t v = 0;
	long i = 0;

	if (!cur || !capable())
		return -EPERM;
	{
		PROC_TASK(t) = proc_task((int)n->arg2);

		if (t != cur)
			return -EPERM;
	}
	if (len <= 0)
		return -EINVAL;
	for (; i < len && buf[i] >= '0' && buf[i] <= '9'; i++) {
		v = v * 10 + (uint64_t)(buf[i] - '0');
		if (v > TASK_LOGIN_UNSET)
			return -EINVAL;
	}
	if (i == 0 || (i < len && !(buf[i] == '\n' && i + 1 == len)))
		return -EINVAL;
	if (v == TASK_LOGIN_UNSET) {
		__atomic_store_n(&cur->login_session, TASK_LOGIN_UNSET,
				 __ATOMIC_RELEASE);
		__atomic_store_n(&cur->login_uid, TASK_LOGIN_UNSET,
				 __ATOMIC_RELEASE);
	} else {
		__atomic_store_n(&cur->login_uid, (uint32_t)v,
				 __ATOMIC_RELEASE);
		__atomic_store_n(&cur->login_session,
				 sched_new_login_session(), __ATOMIC_RELEASE);
	}
	return len;
}

static long show_maps(struct pfs_node *n, char *buf, long cap)
{
	PROC_TASK(t) = proc_task((int)n->arg2);
	long p = 0;
	uint64_t gen;

	if (!t)
		return 0;
	gen = proc_exec_gen(t);
	if (proc_may_access(t, ACCESS_READ_MEM) != 0)
		return 0;
	task_t *mm = task_mm_owner(t);
	if (!mm)
		return 0;
	/* Under the address space's lock: the table is reallocated -- moved
	 * -- when it grows, and its records change, under the write side. */
	mm_owner_relock(t, &mm, false);
	if (!mm->mmap_regions) {
		mm_read_unlock(&mm->mmap_lock);
		return 0;
	}
	for (uint32_t i = 0; i < mm->mmap_capacity; i++) {
		mmap_region_t *r = &mm->mmap_regions[i];

		if (!r->in_use)
			continue;
		char path[160] = "";
		if (r->file && r->file->at_path)
			ksnprintf(path, sizeof(path), "%s", r->file->at_path);
		p = pfs_printf(buf, cap, p, "%012llx-%012llx %c%c%c%c %08llx 00:00 0 %s\n",
			       (unsigned long long)r->start,
			       (unsigned long long)(r->start + r->length),
			       (r->prot & PROT_READ) ? 'r' : '-',
			       (r->prot & PROT_WRITE) ? 'w' : '-',
			       (r->prot & PROT_EXEC) ? 'x' : '-',
			       (r->flags & MAP_SHARED) ? 's' : 'p',
			       (unsigned long long)r->offset, path);
	}
	mm_read_unlock(&mm->mmap_lock);
	/* The layout of an image the check was not about: none of it. */
	if (proc_exec_gen(t) != gen)
		return 0;
	return p;
}

/* /proc/<pid>/statm: "size resident shared text lib data dt", in pages.
 * Resident is counted from the page tables the way ps does it (system.c),
 * and size is the estimate ps reports as VSZ.  The other five are not
 * tracked here and read as zero, as lib and dt do on the reference system
 * too.  WebKit's memoryFootprint() is what this was added for: it takes the
 * second field, and its relief logger subtracts the third. */
static long show_statm(struct pfs_node *n, char *buf, long cap)
{
	PROC_TASK(t) = proc_task((int)n->arg2);
	uint64_t size = 0, resident;

	if (!t || proc_may_access(t, ACCESS_READ) != 0)
		return 0;
	task_t *mm = task_mm_owner(t);
	if (!mm)
		return 0;
	if (mm->brk > mm->brk_start)
		size += mm->brk - mm->brk_start;
	size += 2 * 1024 * 1024; /* user stack, the figure system.c assumes */
	if (mm->mmap_regions) {
		for (uint32_t i = 0; i < mm->mmap_capacity; i++) {
			if (mm->mmap_regions[i].in_use)
				size += mm->mmap_regions[i].length;
		}
	}
	/* The walk reads page-table pages, and the write side of mmap_lock
	 * is what frees those (munmap, exit): hold the read side across it. */
	mm_owner_relock(t, &mm, false);
	resident = mm_count_resident_pages(mm->pml4);
	mm_read_unlock(&mm->mmap_lock);
	return pfs_printf(buf, cap, 0, "%llu %llu 0 0 0 0 0\n",
			  (unsigned long long)(size / PAGE_SIZE),
			  (unsigned long long)resident);
}

/* /proc/<pid>/mem: the process's address space, read at the offset asked for.
 *
 * The same thing PTRACE_PEEKDATA gives one word at a time, as a file -- which
 * is the only practical way to read a whole mapping, and why the reference has
 * both.  A hundred megabytes of library text is twelve million PEEKs; here it
 * is a read().
 *
 * Read-only on purpose, and behind the same permission check every other file
 * in this directory uses: the contents of another process's memory are exactly
 * as private as the map that says where they are.
 *
 * No ptrace-stop is required.  A running process gives a torn answer, which is
 * the caller's problem to solve (by stopping it) and not a reason to refuse
 * the read -- the reference does not refuse it either. */
extern int64_t ptrace_xfer_mem(task_t *mm, uint64_t addr, void *kbuf,
			       size_t len, bool write);

/* /proc/<pid>/auxv -- the auxiliary vector the kernel pushed onto this
 * image's stack at exec.
 *
 * A debugger needs it before it can say anything useful about a
 * position-independent program.  It compares AT_ENTRY against e_entry in the
 * file on disk to work out the bias the image was loaded at, and follows
 * AT_PHDR to the program headers, PT_DYNAMIC and the dynamic linker's list of
 * shared objects.  Without it every address it computes is an offset from
 * nowhere: gdb assumes a bias of zero, resolves a libc symbol to its
 * unrelocated value, and fails to plant a breakpoint on an address no mapping
 * covers ("Cannot access memory at address 0x600").
 *
 * The kernel already recorded where the vector landed (task->auxv_addr /
 * auxv_len, set by elf_setup_stack) and already exposes it to PTRACE_GETAUXV.
 * This is the same data by the name a debugger actually looks for. */
static long show_auxv(struct pfs_node *n, uint64_t off, char *buf, long cap)
{
	PROC_TASK(t) = proc_task((int)n->arg2);
	uint64_t gen;

	if (!t)
		return -EACCES;
	gen = proc_exec_gen(t);
	if (proc_may_access(t, ACCESS_READ_MEM) != 0)
		return -EACCES;
	task_t *mm = task_mm_owner(t);

	if (!mm || !mm->pml4)
		return -ESRCH;
	/* The leader's fields, not the named thread's: only the task that
	 * exec'd carries the vector.  See the same fix in PT_GETAUXV. */
	if (!mm->auxv_addr || !mm->auxv_len)
		return 0; /* never exec'd: an empty vector, not an error */
	if (cap <= 0 || off >= mm->auxv_len)
		return 0;

	uint64_t avail = mm->auxv_len - off;
	long want = (avail < (uint64_t)cap) ? (long)avail : cap;
	/* Through a kernel bounce, so that what was read can still be thrown
	 * away when the image changed under the read (exec_gen). */
	char vec[512];

	if (want > (long)sizeof(vec))
		want = (long)sizeof(vec);
	mm_owner_relock(t, &mm, false);
	int64_t r = ptrace_xfer_mem(mm, mm->auxv_addr + off, vec, (size_t)want,
				    false);
	mm_read_unlock(&mm->mmap_lock);
	if (r != 0)
		return -EIO;
	if (proc_exec_gen(t) != gen)
		return -EACCES;
	smap_disable();
	mm_memcpy(buf, vec, (size_t)want);
	smap_enable();
	return want;
}

static long show_mem(struct pfs_node *n, uint64_t off, char *buf, long cap)
{
	PROC_TASK(t) = proc_task((int)n->arg2);
	uint64_t gen;

	if (!t)
		return -EACCES;
	gen = proc_exec_gen(t);
	if (proc_may_access(t, ACCESS_READ_MEM) != 0)
		return -EACCES;
	task_t *mm = task_mm_owner(t);

	if (!mm || !mm->pml4)
		return -ESRCH;
	if (cap <= 0)
		return 0;

	/* One page at a time into a kernel bounce, so a caller asking for a
	 * megabyte cannot pin a megabyte here, and so a hole in the middle of
	 * the request ends the read at the hole rather than failing all of
	 * it -- short reads are how a mapping's end is discovered. */
	char page[PAGE_SIZE];
	long done = 0;

	while (done < cap) {
		long chunk = cap - done;

		if (chunk > (long)sizeof(page))
			chunk = (long)sizeof(page);
		mm_owner_relock(t, &mm, false);
		int64_t r = ptrace_xfer_mem(mm, off + (uint64_t)done, page,
					    (size_t)chunk, false);
		mm_read_unlock(&mm->mmap_lock);
		if (r != 0)
			break;
		/* Read across an exec: an image the check was not about --
		 * a set-id program's, perhaps.  Thrown away unseen, and the
		 * read ends here. */
		if (proc_exec_gen(t) != gen)
			break;
		smap_disable();
		mm_memcpy(buf + done, page, (size_t)chunk);
		smap_enable();
		done += chunk;
	}
	return done ? done : -EIO;
}

/* /proc/<pid>/fd/<n>: symlink to what the descriptor refers to.  False when
 * the descriptor is not open: the file is looked at only through the
 * hold taken on it here, so a descriptor closed since it was listed -- by
 * another thread, or by the process's exit -- is simply not there. */
static bool fd_target(task_t *t, int fd, char *out, size_t cap)
{
	vfs_file_t *f = fdget(t, fd);

	if (!f) {
		if (!task_fd_is_console(t, fd))
			return false;
		ksnprintf(out, cap, "/dev/console");
		return true;
	}
	uintptr_t mk = (uintptr_t)f;
	if (mk >= 1 && mk <= 3) {
		ksnprintf(out, cap, "/dev/console");
	} else if (IS_SOCKET_FD(f) || unix_sock_is(f)) {
		ksnprintf(out, cap, "socket:[%d]", fd);
	} else if (IS_EPOLL_FD(f)) {
		ksnprintf(out, cap, "anon_inode:[eventpoll]");
	} else if (pipe_is_end(f)) {
		ksnprintf(out, cap, "pipe:[%d]", fd);
	} else if (devfs_fpath(f, out, cap) >= 0) {
		/* a /dev node or an anonymous device file */
	} else if (f->at_path) {
		ksnprintf(out, cap, "%s", f->at_path);
	} else {
		ksnprintf(out, cap, "anon_inode:[unknown]");
	}
	fdput(f);
	return true;
}

static int fd_list(struct pfs_node *dir, unsigned *cursor, char *name,
		   long cap, int *type)
{
	PROC_TASK(t) = proc_task((int)dir->arg2);

	/* What a process has open is its private state, as its memory is. */
	if (!t || proc_may_access(t, ACCESS_READ_MEM) != 0)
		return 0;
	/* Keyed by the descriptor number. */
	for (int fd = (int)*cursor; fd < TASK_MAX_FDS; fd++) {
		bool open_fd;

		/* Another task's table, read without its lock: it may be let
		 * go meanwhile, and is freed only after a grace period. */
		rcu_read_lock();
		open_fd = task_fds(t)[fd] || task_fd_is_console(t, fd);
		rcu_read_unlock();
		if (!open_fd)
			continue;
		ksnprintf(name, (size_t)cap, "%d", fd);
		*type = DT_LNK;
		*cursor = (unsigned)fd + 1;
		return 1;
	}
	return 0;
}

static struct pfs_node *fd_lookup(struct pfs_node *dir, const char *name)
{
	PROC_TASK(t) = proc_task((int)dir->arg2);
	int fd;

	if (!t || !parse_pid(name, &fd) || fd < 0 || fd >= TASK_MAX_FDS)
		return NULL;
	if (proc_may_access(t, ACCESS_READ_MEM) != 0)
		return NULL;
	/* The path a file was opened by is up to a whole path long. */
	char *target = pathbuf_get();
	if (!target)
		return NULL;
	/* Whether the descriptor is open is what the hold on its file says,
	 * taken once: a separate look at the table beforehand could
	 * find it open and the file gone by the time it was read, and the
	 * link then pointed nowhere (an empty target). */
	if (!fd_target(t, fd, target, PATHBUF_SIZE)) {
		pathbuf_put(target);
		return NULL;
	}
	struct pfs_node *n = pfs_node_new(dir->fs, dir, name, PFS_LINK);
	if (!n) {
		pathbuf_put(target);
		return NULL;
	}
	if (pfs_set_link(n, target) != ST_OK) {
		pfs_node_put(n);
		n = NULL;
	}
	pathbuf_put(target);
	return n;
}

static long show_mounts(struct pfs_node *n, char *buf, long cap);
static long show_mountinfo(struct pfs_node *n, char *buf, long cap);

/* /proc/<pid>: a transient directory with static-looking children made
 * on lookup. */
static int pid_list(struct pfs_node *dir, unsigned *cursor, char *name,
		    long cap, int *type)
{
	static const char *const names[] = { "cmdline",	  "comm",  "stat",
					     "status",	  "maps",  "mem",
					     "auxv",	  "exe",   "cwd",
					     "fd",	  "statm", "loginuid",
					     "sessionid", "mounts", "mountinfo" };
	unsigned index = *cursor; /* a fixed set: its place is its key */

	(void)dir;
	if (index >= sizeof(names) / sizeof(names[0]))
		return 0;
	ksnprintf(name, (size_t)cap, "%s", names[index]);
	*type = index == 9 ? DT_DIR :
			     (index >= 7 && index <= 8 ? DT_LNK : DT_REG);
	*cursor = index + 1;
	return 1;
}

static struct pfs_node *pid_lookup(struct pfs_node *dir, const char *name)
{
	int pid = (int)dir->arg2;
	PROC_TASK(t) = proc_task(pid);

	if (!t)
		return NULL;
	struct pfs_node *n;
	if (kstrcmp(name, "mounts") == 0 || kstrcmp(name, "mountinfo") == 0) {
		/* one mount namespace: every process sees the same table */
		n = pfs_node_new(dir->fs, dir, name, PFS_FILE);
		if (n)
			n->show = name[5] ? show_mountinfo : show_mounts;
		return n;
	}
	if (kstrcmp(name, "fd") == 0) {
		n = pfs_node_new(dir->fs, dir, name, PFS_DIR);
		if (n)
			pfs_set_dynamic(n, fd_list, fd_lookup);
	} else if (kstrcmp(name, "exe") == 0 || kstrcmp(name, "cwd") == 0) {
		/* Where a process runs from and what it runs: private, like
		 * its memory, and only for those who may read that. */
		if (proc_may_access(t, ACCESS_READ_MEM) != 0)
			return NULL;
		n = pfs_node_new(dir->fs, dir, name, PFS_LINK);
		/* Either is up to a whole path long: built in a path buffer
		 * (the cwd copied out first -- the task may change it). */
		char *target = n ? pathbuf_get() : NULL;
		if (n && !target) {
			pfs_node_put(n);
			return NULL;
		}
		if (n && kstrcmp(name, "cwd") == 0) {
			/* Another task's: a counted reference, so a chdir
			 * or exit meanwhile cannot free it under us. */
			struct task_path *cp = task_path_ref(t, TASK_PATH_CWD);
			ksnprintf(target, PATHBUF_SIZE, "%s", cp ? cp->s : "/");
			task_path_put(cp);
		} else if (n) {
			/* argv[0] is the best record of the image there is. */
			size_t k = 0;
			while (t->cmdline[k] && t->cmdline[k] != ' ' &&
			       k < PATHBUF_SIZE - 1) {
				target[k] = t->cmdline[k];
				k++;
			}
			target[k] = 0;
		}
		if (n && pfs_set_link(n, target) != ST_OK) {
			pfs_node_put(n);
			n = NULL;
		}
		pathbuf_put(target);
	} else if (kstrcmp(name, "cmdline") == 0) {
		n = pfs_node_new(dir->fs, dir, name, PFS_FILE);
		if (n)
			n->show = show_cmdline;
	} else if (kstrcmp(name, "comm") == 0) {
		n = pfs_node_new(dir->fs, dir, name, PFS_FILE);
		if (n)
			n->show = show_comm;
	} else if (kstrcmp(name, "stat") == 0) {
		n = pfs_node_new(dir->fs, dir, name, PFS_FILE);
		if (n)
			n->show = show_stat;
	} else if (kstrcmp(name, "status") == 0) {
		n = pfs_node_new(dir->fs, dir, name, PFS_FILE);
		if (n)
			n->show = show_status;
	} else if (kstrcmp(name, "maps") == 0) {
		n = pfs_node_new(dir->fs, dir, name, PFS_FILE);
		if (n)
			n->show = show_maps;
	} else if (kstrcmp(name, "statm") == 0) {
		n = pfs_node_new(dir->fs, dir, name, PFS_FILE);
		if (n)
			n->show = show_statm;
	} else if (kstrcmp(name, "loginuid") == 0) {
		n = pfs_node_new(dir->fs, dir, name, PFS_FILE);
		if (n) {
			n->show = show_loginuid;
			n->store = store_loginuid;
			n->mode = 0644;
		}
	} else if (kstrcmp(name, "sessionid") == 0) {
		n = pfs_node_new(dir->fs, dir, name, PFS_FILE);
		if (n)
			n->show = show_sessionid;
	} else if (kstrcmp(name, "mem") == 0) {
		n = pfs_node_new(dir->fs, dir, name, PFS_FILE);
		if (n) {
			n->read_at = show_mem;
			/* 0600, the conventional mode for this file: it is
			 * the read/write window onto an inferior's address
			 * space.  Only the read half is implemented here
			 * (pseudofs has no write path at all), so a write
			 * fails -- but the mode describes the file, and
			 * show_mem() gates every access on task_may_access()
			 * regardless of it. */
			n->mode = 0600;
		}
	} else if (kstrcmp(name, "auxv") == 0) {
		n = pfs_node_new(dir->fs, dir, name, PFS_FILE);
		if (n) {
			n->read_at = show_auxv;
			n->mode = 0400;
		}
	} else {
		return NULL;
	}
	if (n)
		n->arg2 = (uint64_t)pid;
	return n;
}

/* /proc root: dynamic pid directories + "self". */
static int root_list(struct pfs_node *dir, unsigned *cursor, char *name,
		     long cap, int *type)
{
	unsigned from = *cursor > 1 ? *cursor : 1;
	int pid = 0;
	uint64_t fl;

	(void)dir;

	/* Keyed by the pid: a process that exits between two getdents calls
	 * moves nobody else.  The next entry is the lowest process pid at or
	 * past the cursor, found in one walk of the task list.  Pids are never
	 * handed out twice, so stepping through the pid NUMBERS instead costs
	 * every pid ever allocated -- a locked walk of the task list each --
	 * which after a long uptime held the list lock away from the rest of
	 * the machine for seconds per listing.  Read under the lock: a task
	 * can be freed once it is let go of. */
	spin_lock_irqsave(&g_task_list_lock, &fl);
	task_t *t = sched_find_next_process_by_id_locked(from);

	if (t)
		pid = t->id;
	spin_unlock_irqrestore(&g_task_list_lock, fl);
	if (pid <= 0)
		return 0;
	ksnprintf(name, (size_t)cap, "%d", pid);
	*type = DT_DIR;
	*cursor = (unsigned)pid + 1;
	return 1;
}

static struct pfs_node *root_lookup(struct pfs_node *dir, const char *name)
{
	int pid;

	if (kstrcmp(name, "self") == 0 || kstrcmp(name, "thread-self") == 0) {
		task_t *cur = sched_current();
		struct pfs_node *n = pfs_node_new(dir->fs, dir, name, PFS_LINK);
		if (n && cur)
			ksnprintf(n->link, sizeof(n->link), "%d",
				  kstrcmp(name, "self") == 0 ? cur->tgid : cur->id);
		return n;
	}
	if (!parse_pid(name, &pid))
		return NULL;
	{
		PROC_TASK(t) = proc_task(pid);

		if (!t)
			return NULL;
	}
	struct pfs_node *n = pfs_node_new(dir->fs, dir, name, PFS_DIR);
	if (!n)
		return NULL;
	n->arg2 = (uint64_t)pid;
	pfs_set_dynamic(n, pid_list, pid_lookup);
	return n;
}

/* ---- system files ---- */

static long show_uptime(struct pfs_node *n, char *buf, long cap)
{
	uint64_t us = timer_get_precise_us();
	(void)n;
	return pfs_printf(buf, cap, 0, "%llu.%02llu %llu.%02llu\n",
			  (unsigned long long)(us / 1000000),
			  (unsigned long long)((us / 10000) % 100),
			  (unsigned long long)(us / 1000000),
			  (unsigned long long)((us / 10000) % 100));
}

static long show_version(struct pfs_node *n, char *buf, long cap)
{
	(void)n;
	return pfs_printf(buf, cap, 0, "LikeOS version %s (%s)\n",
			  LIKEOS_VERSION, BUILD_DATE);
}

static long show_meminfo(struct pfs_node *n, char *buf, long cap)
{
	memory_stats_t ms;
	long p = 0;
	(void)n;

	mm_get_memory_stats(&ms);
	/* Available is what an allocation can still get: the free pages plus
	 * the page cache, which the fault path drops on demand
	 * (mm_alloc_page_for_fault).  It used to equal MemFree, which with a
	 * warm cache made most of RAM look spoken for to anyone deciding when
	 * to shed memory -- WebKit's pressure monitor reads this line. */
	/* Cached is the file data held in memory: the page cache, plus files
	 * and shared memory that live only in memory (tmpfs, /dev/shm,
	 * memfd, System V segments), which are also listed on their own as
	 * Shmem.  Available counts what can actually be given back -- the
	 * page cache, the filesystems' metadata buffers and the reclaimable
	 * inode and directory caches -- but not Shmem, which only its owner
	 * can free. */
	uint64_t filecache = ms.pagecache_pages * PAGE_SIZE;
	uint64_t shmem = mm_shmem_pages() * PAGE_SIZE;
	uint64_t buffers = mm_buffercache_bytes();
	uint64_t sreclaim = icache_mem_bytes() + dcache_mem_bytes();
	uint64_t cached = filecache + shmem;
	uint64_t avail = ms.free_memory + filecache + buffers + sreclaim;
	if (avail > ms.total_memory)
		avail = ms.total_memory;
	p = pfs_printf(buf, cap, p, "MemTotal:       %10llu kB\n",
		       (unsigned long long)(ms.total_memory / 1024));
	p = pfs_printf(buf, cap, p, "MemFree:        %10llu kB\n",
		       (unsigned long long)(ms.free_memory / 1024));
	p = pfs_printf(buf, cap, p, "MemAvailable:   %10llu kB\n",
		       (unsigned long long)(avail / 1024));
	p = pfs_printf(buf, cap, p, "Buffers:        %10llu kB\n",
		       (unsigned long long)(buffers / 1024));
	p = pfs_printf(buf, cap, p, "Cached:         %10llu kB\n",
		       (unsigned long long)(cached / 1024));
	p = pfs_printf(buf, cap, p, "Shmem:          %10llu kB\n",
		       (unsigned long long)(shmem / 1024));
	p = pfs_printf(buf, cap, p, "SReclaimable:   %10llu kB\n",
		       (unsigned long long)(sreclaim / 1024));
	p = pfs_printf(buf, cap, p, "SwapTotal:               0 kB\n");
	p = pfs_printf(buf, cap, p, "SwapFree:                0 kB\n");
	return p;
}

static long show_cpuinfo(struct pfs_node *n, char *buf, long cap)
{
	long p = 0;
	uint32_t a, b, c, d;
	char vendor[13];
	(void)n;

	__asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0), "c"(0));
	mm_memcpy(vendor, &b, 4);
	mm_memcpy(vendor + 4, &d, 4);
	mm_memcpy(vendor + 8, &c, 4);
	vendor[12] = 0;
	int ncpu = (int)smp_get_cpu_count();
	if (ncpu < 1)
		ncpu = 1;
	for (int i = 0; i < ncpu; i++) {
		p = pfs_printf(buf, cap, p, "processor\t: %d\n", i);
		p = pfs_printf(buf, cap, p, "vendor_id\t: %s\n", vendor);
		p = pfs_printf(buf, cap, p, "cpu MHz\t\t: %llu\n",
			       (unsigned long long)(lapic_get_tsc_freq() / 1000000ULL));
		p = pfs_printf(buf, cap, p, "\n");
	}
	return p;
}

/* 1 once the late boot work (firmware loads, device bring-up) is done:
 * getty holds the first login prompt back until then. */
static long show_boot_settled(struct pfs_node *n, char *buf, long cap)
{
	(void)n;
	return pfs_printf(buf, cap, 0, "%d\n", boot_settled() ? 1 : 0);
}

/* /proc/mounts and /proc/<pid>/mounts: the mount table, root first, one
 * "source target fstype options 0 0" line per mount (kernel/fs/mount.c).
 * One mount name space: every process sees the same table. */
static long show_mounts(struct pfs_node *n, char *buf, long cap)
{
	(void)n;
	return vfs_mounts_show(buf, cap, 0, 0);
}

/* /proc/<pid>/mountinfo: the same mounts with their ids, device numbers
 * and options, in the form tools that map a mount to its block device
 * (findmnt, lsblk) parse. */
static long show_mountinfo(struct pfs_node *n, char *buf, long cap)
{
	(void)n;
	return vfs_mounts_show(buf, cap, 0, 1);
}

/* /proc/cmdline: the command line the system was booted with, as the
 * bootloader passed it, newline-terminated. */
static long show_boot_cmdline(struct pfs_node *n, char *buf, long cap)
{
	const char *c = storage_boot_cmdline();
	long p = 0;

	(void)n;
	for (; c && *c; c++, p++)
		if (p < cap)
			buf[p] = *c;
	if (p < cap)
		buf[p] = '\n';
	return p + 1;
}

void procfs_init(void)
{
	pfs_init(&g_procfs, "/proc");
	pfs_set_dynamic(&g_procfs.root, root_list, root_lookup);
	pfs_add_file(&g_procfs, "uptime", show_uptime, NULL, 0);
	pfs_add_file(&g_procfs, "version", show_version, NULL, 0);
	pfs_add_file(&g_procfs, "meminfo", show_meminfo, NULL, 0);
	pfs_add_file(&g_procfs, "cpuinfo", show_cpuinfo, NULL, 0);
	pfs_add_file(&g_procfs, "mounts", show_mounts, NULL, 0);
	pfs_add_file(&g_procfs, "cmdline", show_boot_cmdline, NULL, 0);
	pfs_add_file(&g_procfs, "boot_settled", show_boot_settled, NULL, 0);
	/* The block layer's tables (kernel/dev/block/blk_sysfs.c). */
	pfs_add_file(&g_procfs, "partitions", blk_proc_partitions_show, NULL, 0);
	pfs_add_file(&g_procfs, "diskstats", blk_proc_diskstats_show, NULL, 0);
	/* The major registry (kernel/fs/chrdev.c): built-in and dynamic. */
	pfs_add_file(&g_procfs, "devices", chrdev_proc_devices_show, NULL, 0);
	/* The misc major's minors by name (kernel/fs/chrdev.c). */
	pfs_add_file(&g_procfs, "misc", chrdev_proc_misc_show, NULL, 0);
	/* The input core's devices (kernel/dev/input/input.c). */
	pfs_add_file(&g_procfs, "bus/input/devices", input_proc_devices_show,
		     NULL, 0);
	/* I2C adapters and clients (kernel/dev/i2c), and the bus list in the
	 * form bus listing tools read. */
	{
		/* Written by root to run the suspend test ("suspend-test
		 * [ms]"); read by everyone. */
		struct pfs_node t;

		kmemset(&t, 0, sizeof(t));
		t.show = i2c_proc_show;
		t.store = i2c_proc_store;
		t.mode = 0644;
		pfs_add_node(&g_procfs, "i2c", PFS_FILE, &t);
	}
	pfs_add_file(&g_procfs, "bus/i2c", i2c_proc_bus_show, NULL, 0);
	vfs_register_mount("/proc", pfs_ops(&g_procfs), "proc", &g_procfs,
			   /* Shown as the conventional options, but not
			    * enforced: a program re-executes itself through
			    * /proc/self/exe, which lexically is below here. */
			   0, "ro,nosuid,nodev,noexec", 1);
}

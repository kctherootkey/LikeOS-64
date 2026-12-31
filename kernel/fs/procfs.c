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
#include <kernel/fs/fsnotify.h>
#include <kernel/fs/chrdev.h>
#include <kernel/mm/rwsem.h>
#include <kernel/fs/vfs.h>
#include <kernel/fs/file.h>
#include <kernel/fs/devfs.h>
#include <kernel/fs/kdev_t.h>
#include <kernel/ke/vdso.h>
#include <kernel/ke/elf.h>
#include <kernel/ke/kallsyms.h>
#include <kernel/ke/sched.h>
#include <kernel/ke/syscall.h>
#include <kernel/ke/timer.h>
#include <kernel/ke/cred.h>
#include <kernel/ke/uaccess.h>
#include <kernel/mm/memory.h>
#include <kernel/mm/regions.h>
#include <kernel/mm/reserve.h>
#include <kernel/fs/icache.h>
#include <kernel/fs/dcache.h>
#include <kernel/net/net.h>
#include <kernel/ke/pipe.h>
#include <kernel/ke/smp.h>
#include <kernel/hal/lapic.h>
#include <kernel/hal/cpu_pstate.h>
#include <kernel/io/console.h>
#include <kernel/io/pointer.h>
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

/* Fields 25 to 52 of a stat line.  Those that tell addresses -- where the
 * code, the data, the stack, the heap, the arguments and the environment lie --
 * and the exit code are for those who may read the process's memory; for
 * anyone else, and for what is not tracked, they are 0, and the code's two 1,
 * as the format has them. */
static long stat_layout(task_t *t, char *buf, long cap, long p)
{
	struct user_image im = { 0 };
	uint64_t start_brk = 0, gen;
	int code = 0;
	bool allowed;
	task_t *mm = task_mm_owner(t);

	if (!mm)
		return p;
	gen = proc_exec_gen(t);
	allowed = proc_may_access(t, ACCESS_READ_MEM) == 0;
	/* Whoever lists the processes does not wait for one that is changing
	 * its mappings: then these are 0. */
	if (t->privilege == TASK_USER && allowed &&
	    mm_read_trylock(&mm->mmap_lock)) {
		if (task_mm_owner(t) == mm) {
			im = mm->image;
			start_brk = mm->brk_start;
		}
		mm_read_unlock(&mm->mmap_lock);
	}
	if (allowed) {
		int sig;

		task_exit_status(t, &sig, &code); /* as wait() reports it */
		code = sig ? sig & 0x7f : (code & 0xff) << 8;
	}
	/* An exec in between: an image the check was not about. */
	if (proc_exec_gen(t) != gen) {
		im = (struct user_image){ 0 };
		start_brk = 0;
		allowed = false;
	}
	if (t->privilege == TASK_USER && !allowed)
		im.start_code = im.end_code = 1;
	return pfs_printf(
		buf, cap, p,
		" 0 %llu %llu %llu 0 0 0 0 0 0 %d 0 0 17 %u 0 0 0 0 0 %llu %llu %llu %llu %llu %llu %llu %d\n",
		(unsigned long long)im.start_code,
		(unsigned long long)im.end_code,
		(unsigned long long)im.start_stack,
		allowed && t->state == TASK_BLOCKED, (unsigned)t->on_cpu,
		(unsigned long long)im.start_data,
		(unsigned long long)im.end_data, (unsigned long long)start_brk,
		(unsigned long long)im.arg_start,
		(unsigned long long)im.arg_end,
		(unsigned long long)im.env_start,
		(unsigned long long)im.env_end, code);
}

static long show_stat(struct pfs_node *n, char *buf, long cap)
{
	PROC_TASK(t) = proc_task((int)n->arg2);
	uint64_t utime, stime, cutime, cstime;
	long p;

	if (!t)
		return 0;
	/* The PROCESS's times, as this file reports them: every thread, live
	 * or gone, and (cutime, cstime) the children it has waited for. */
	task_proc_cputime(t, &utime, &stime);
	task_proc_child_cputime(t, &cutime, &cstime);
	/* utime, stime and starttime in clock ticks of sysconf(_SC_CLK_TCK),
	 * as the format specifies -- not the timer's calibrated ticks. */
	p = pfs_printf(buf, cap, 0,
			  "%d (%s) %s %d %d %d 0 -1 0 0 0 0 0 %llu %llu %llu %llu 20 0 %d 0 %llu 0 0",
			  t->id, t->comm, state_letter(t), sched_get_ppid(t),
			  t->pgid, t->sid,
			  (unsigned long long)timer_us_to_user_hz(utime),
			  (unsigned long long)timer_us_to_user_hz(stime),
			  (unsigned long long)timer_us_to_user_hz(cutime),
			  (unsigned long long)timer_us_to_user_hz(cstime),
			  t->group_leader ? t->group_leader->nr_threads : 1,
			  (unsigned long long)timer_ticks_to_user_hz(t->start_tick));
	return stat_layout(t, buf, cap, p);
}

/* /proc/<pid>/wchan: where in the kernel the process sleeps, by name; "0"
 * when it does not, or for those who may not read its memory. */
static long show_wchan(struct pfs_node *n, char *buf, long cap)
{
	PROC_TASK(t) = proc_task((int)n->arg2);
	char name[KSYM_NAME_LEN];
	uint64_t at;

	if (!t)
		return 0;
	at = t->state == TASK_BLOCKED ? t->wchan_rip : 0;
	if (at && proc_may_access(t, ACCESS_READ_MEM) == 0 &&
	    kallsyms_lookup(at, NULL, NULL, name))
		return pfs_printf(buf, cap, 0, "%s", name);
	return pfs_printf(buf, cap, 0, "0");
}

/* /proc/<pid>/personality: what personality(2) set. */
static long show_personality(struct pfs_node *n, char *buf, long cap)
{
	PROC_TASK(t) = proc_task((int)n->arg2);

	if (!t || proc_may_access(t, ACCESS_READ_MEM) != 0)
		return 0;
	return pfs_printf(buf, cap, 0, "%08x\n", t->personality);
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

/* A file mapped into an address space, with the device and inode number its
 * fstat reports.  Looked up once per file and outside the address-space
 * lock: fstat may wait on its filesystem, which must never happen with that
 * lock held.  The hold taken on it keeps the file -- and so its address, the
 * key -- alive until the listing is done. */
struct maps_file_id {
	vfs_file_t *f;
	uint64_t dev, ino;
};
#define MAPS_FILES_MAX 512

static void maps_file_identify(struct maps_file_id *id)
{
	struct kstat st;
	int ok;

	mm_memset(&st, 0, sizeof(st));
	if (devfs_is_devfile(id->f))
		ok = devfs_fstat(id->f, &st) == 0;
	else
		ok = vfs_fstat(id->f, &st) == ST_OK;
	id->dev = ok ? st.st_dev : 0;
	id->ino = ok ? st.st_ino : 0;
}

/* The mapped files of `mm', each once, each held.  Returns how
 * many (at most MAPS_FILES_MAX; any beyond show no device or inode). */
static int maps_collect_files(task_t *t, struct maps_file_id *ids)
{
	task_t *mm = task_mm_owner(t);
	int n = 0;

	if (!mm)
		return 0;
	mm_owner_relock(t, &mm, false);
	for (mmap_region_t *r = mm_region_first(mm); r;
	     r = mm_region_next(mm, r)) {
		int k;

		if (!r->in_use || !r->file)
			continue;
		for (k = 0; k < n && ids[k].f != r->file; k++)
			;
		if (k < n || n == MAPS_FILES_MAX)
			continue;
		vfs_incref(r->file);
		ids[n].f = r->file;
		n++;
	}
	mm_read_unlock(&mm->mmap_lock);
	for (int k = 0; k < n; k++)
		maps_file_identify(&ids[k]);
	return n;
}

static long show_maps(struct pfs_node *n, char *buf, long cap)
{
	PROC_TASK(t) = proc_task((int)n->arg2);
	long p = 0;
	uint64_t gen;
	struct maps_file_id *ids;
	int nids;

	if (!t)
		return 0;
	gen = proc_exec_gen(t);
	if (proc_may_access(t, ACCESS_READ_MEM) != 0)
		return 0;
	ids = kalloc(sizeof(*ids) * MAPS_FILES_MAX);
	nids = ids ? maps_collect_files(t, ids) : 0;
	task_t *mm = task_mm_owner(t);
	if (!mm)
		goto out;
	/* Under the address space's lock: the table is reallocated -- moved
	 * -- when it grows, and its records change, under the write side. */
	mm_owner_relock(t, &mm, false);
	for (mmap_region_t *r = mm_region_first(mm); r;
	     r = mm_region_next(mm, r)) {
		uint64_t dev = 0, ino = 0;

		if (!r->in_use)
			continue;
		char path[160] = "";
		const char *special =
			r->device ? vdso_region_name(r->dev_obj, r->offset) : NULL;
		if (r->file && r->file->at_path)
			ksnprintf(path, sizeof(path), "%s", r->file->at_path);
		else if (special)
			ksnprintf(path, sizeof(path), "%s", special);
		else if (!r->file && r->start < mm->brk &&
			 mm_region_end(r) > mm->brk_start)
			ksnprintf(path, sizeof(path), "[heap]");
		else if (!r->file && r->start <= mm->image.start_stack &&
			 mm_region_end(r) > mm->image.start_stack)
			ksnprintf(path, sizeof(path), "[stack]");
		for (int k = 0; r->file && k < nids; k++) {
			if (ids[k].f == r->file) {
				dev = ids[k].dev;
				ino = ids[k].ino;
				break;
			}
		}
		p = pfs_printf(buf, cap, p, "%012llx-%012llx %c%c%c%c %08llx %02x:%02x %llu %s\n",
			       (unsigned long long)r->start,
			       (unsigned long long)(r->start + r->length),
			       (r->prot & PROT_READ) ? 'r' : '-',
			       (r->prot & PROT_WRITE) ? 'w' : '-',
			       (r->prot & PROT_EXEC) ? 'x' : '-',
			       (r->flags & MAP_SHARED) ? 's' : 'p',
			       special ? 0ULL : (unsigned long long)r->offset,
			       kdev_major(dev), kdev_minor(dev),
			       (unsigned long long)ino, path);
	}
	mm_read_unlock(&mm->mmap_lock);
	/* The layout of an image the check was not about: none of it. */
	if (proc_exec_gen(t) != gen)
		p = 0;
out:
	for (int k = 0; k < nids; k++)
		vfs_close(ids[k].f);
	kfree(ids);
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
	uint64_t size, resident;

	if (!t || proc_may_access(t, ACCESS_READ) != 0)
		return 0;
	task_t *mm = task_mm_owner(t);
	if (!mm)
		return 0;
	/* The walk reads page-table pages, and the write side of mmap_lock
	 * is what frees those (munmap, exit): hold the read side across it. */
	mm_owner_relock(t, &mm, false);
	size = mm->mmap_tree.bytes;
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
 * auxv_len, set at exec) and already exposes it to PTRACE_GETAUXV.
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

/* A process's files under /proc/<pid> belong to its effective user and
 * group, so the process's owner may write those meant for it (oom_score_adj)
 * and read those private to it by their mode (mem, auxv) -- each still gated
 * on its own check besides.  A process that is not dumpable (it changed
 * credentials, or asked not to be) keeps them root's, as they were for every
 * process: no one but root reaches them by their mode. */
static void proc_set_owner(struct pfs_node *n, task_t *t)
{
	if (!n || !t || !task_dumpable(t))
		return;
	n->uid = t->cred.euid;
	n->gid = t->cred.egid;
}

/* A node made inside a process's directory: owned as the directory is. */
static void proc_inherit_owner(struct pfs_node *n, const struct pfs_node *dir)
{
	if (!n || !dir)
		return;
	n->uid = dir->uid;
	n->gid = dir->gid;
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
		ksnprintf(out, cap, "socket:[%llu]",
			  (unsigned long long)vfs_special_file_ino(f));
	} else if (IS_EPOLL_FD(f)) {
		ksnprintf(out, cap, "anon_inode:[eventpoll]");
	} else if (pipe_is_end(f)) {
		ksnprintf(out, cap, "pipe:[%llu]",
			  (unsigned long long)vfs_special_file_ino(f));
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
		bool open_fd, past_end;

		/* Another task's table, read without its lock: it may be let
		 * go meanwhile, and is freed only after a grace period (its
		 * extra chunks with it). */
		rcu_read_lock();
		past_end = (unsigned)fd >= task_fd_span(t);
		open_fd = !past_end && (task_fd_get(t, (unsigned)fd) ||
					task_fd_is_console(t, fd));
		rcu_read_unlock();
		if (past_end)
			break;
		if (!open_fd)
			continue;
		ksnprintf(name, (size_t)cap, "%d", fd);
		*type = DT_LNK;
		*cursor = (unsigned)fd + 1;
		return 1;
	}
	return 0;
}

/* open() of /proc/<pid>/fd/<n> whose link names no path (a memfd, a shared
 * memory object whose name is gone, a pipe, a socket): a new open of the
 * object the descriptor refers to, where the object allows one (devfs_reopen).
 * The descriptor is looked up again here, as at the lookup: it may have been
 * closed in between. */
static int fd_open_target(struct pfs_node *n, int flags, vfs_file_t **out)
{
	PROC_TASK(t) = proc_task((int)n->arg2);
	vfs_file_t *f;
	int r;

	if (!t || proc_may_access(t, ACCESS_READ_MEM) != 0)
		return ST_NOT_FOUND;
	f = fdget(t, (int)(uintptr_t)n->arg);
	if (!f)
		return ST_NOT_FOUND;
	r = (uintptr_t)f <= 3 ? ST_NXIO : devfs_reopen(f, flags, out);
	fdput(f);
	return r;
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
	} else {
		n->arg2 = dir->arg2;
		n->arg = (void *)(uintptr_t)fd;
		n->open_target = fd_open_target;
		proc_inherit_owner(n, dir);
	}
	pathbuf_put(target);
	return n;
}

static long show_mounts(struct pfs_node *n, char *buf, long cap);
static long show_mountinfo(struct pfs_node *n, char *buf, long cap);

/* /proc/<pid>/oom_score_adj: how much more (or less) the process is to be
 * preferred when memory runs out, -1000..1000.  Stored for the process and
 * reported back; readable by anyone, as status is.  Its owner (or root) may
 * write it -- a browser raises its tabs' values, so that running out of
 * memory costs a tab and not the browser.  Below the floor a privileged
 * writer left (oom_score_adj_min, 0 until one does) only privilege goes;
 * a privileged write sets that floor to the value written. */
static long show_oom_score_adj(struct pfs_node *n, char *buf, long cap)
{
	PROC_TASK(t) = proc_task((int)n->arg2);

	if (!t)
		return 0;
	return pfs_printf(buf, cap, 0, "%d\n",
			  __atomic_load_n(&t->oom_score_adj, __ATOMIC_RELAXED));
}

static long store_oom_score_adj(struct pfs_node *n, const char *buf, long len)
{
	task_t *cur = sched_current();
	PROC_TASK(t) = proc_task((int)n->arg2);
	int64_t v = 0;
	int neg = 0;
	long i = 0;
	bool priv = capable();
	uint64_t fl;
	task_t *w, *leader;

	if (!cur || !t)
		return -ESRCH;
	if (len <= 0)
		return -EINVAL;
	if (buf[0] == '-' || buf[0] == '+') {
		neg = buf[0] == '-';
		i = 1;
	}
	if (i >= len || buf[i] < '0' || buf[i] > '9')
		return -EINVAL;
	for (; i < len && buf[i] >= '0' && buf[i] <= '9'; i++) {
		v = v * 10 + (buf[i] - '0');
		if (v > 1000)
			return -EINVAL;
	}
	for (; i < len; i++)
		if (buf[i] != '\n' && buf[i] != ' ')
			return -EINVAL;
	if (neg)
		v = -v;
	if (!priv && t->cred.uid != cur->cred.euid &&
	    t->cred.euid != cur->cred.euid)
		return -EPERM;
	if (!priv &&
	    v < __atomic_load_n(&t->oom_score_adj_min, __ATOMIC_RELAXED))
		return -EACCES;
	/* The process's value: every thread of it. */
	spin_lock_irqsave(&g_task_list_lock, &fl);
	leader = t->group_leader ? t->group_leader : t;
	if (task_ptr_ok(leader)) {
		for_each_thread(leader, w) {
			__atomic_store_n(&w->oom_score_adj, (int)v,
					 __ATOMIC_RELAXED);
			if (priv)
				__atomic_store_n(&w->oom_score_adj_min,
						 (int16_t)v, __ATOMIC_RELAXED);
		}
	}
	__atomic_store_n(&t->oom_score_adj, (int)v, __ATOMIC_RELAXED);
	if (priv)
		__atomic_store_n(&t->oom_score_adj_min, (int16_t)v,
				 __ATOMIC_RELAXED);
	spin_unlock_irqrestore(&g_task_list_lock, fl);
	return len;
}

/* /proc/<pid>/smaps_rollup: the process's memory summed over all its
 * mappings, counted from its page tables (see mm_rollup_count): shared or
 * private by how many hold each frame, clean or dirty by the entries' dirty
 * bits, anonymous or file by the mapping.  There is no swap, no huge-page
 * accounting and no locking of pages; those read as zero. */
static long show_smaps_rollup(struct pfs_node *n, char *buf, long cap)
{
	PROC_TASK(t) = proc_task((int)n->arg2);
	struct mm_rollup ro;
	uint64_t lo = ~0ULL, hi = 0;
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
	mm_owner_relock(t, &mm, false);
	{
		const mmap_region_t *top =
			mm_region_slot(mm, mm->mmap_tree.root);

		if (top) {
			lo = top->t_lo;
			hi = top->t_hi;
		}
	}
	mm_rollup_count(mm, &ro);
	mm_read_unlock(&mm->mmap_lock);
	if (proc_exec_gen(t) != gen)
		return 0;
	if (lo > hi)
		lo = hi = 0;
#define ROLLUP_KB(b) ((unsigned long long)((b) / 1024))
#define ROLLUP_PSS_KB(b) ((unsigned long long)(((b) >> MM_PSS_SHIFT) / 1024))
	p = pfs_printf(buf, cap, p,
		       "%012llx-%012llx ---p 00000000 00:00 0                          [rollup]\n",
		       (unsigned long long)lo, (unsigned long long)hi);
	p = pfs_printf(buf, cap, p, "Rss:            %8llu kB\n",
		       ROLLUP_KB(ro.rss));
	p = pfs_printf(buf, cap, p, "Pss:            %8llu kB\n",
		       ROLLUP_PSS_KB(ro.pss));
	p = pfs_printf(buf, cap, p, "Pss_Dirty:      %8llu kB\n",
		       ROLLUP_PSS_KB(ro.pss_dirty));
	p = pfs_printf(buf, cap, p, "Pss_Anon:       %8llu kB\n",
		       ROLLUP_PSS_KB(ro.pss_anon));
	p = pfs_printf(buf, cap, p, "Pss_File:       %8llu kB\n",
		       ROLLUP_PSS_KB(ro.pss_file));
	p = pfs_printf(buf, cap, p, "Pss_Shmem:             0 kB\n");
	p = pfs_printf(buf, cap, p, "Shared_Clean:   %8llu kB\n",
		       ROLLUP_KB(ro.shared_clean));
	p = pfs_printf(buf, cap, p, "Shared_Dirty:   %8llu kB\n",
		       ROLLUP_KB(ro.shared_dirty));
	p = pfs_printf(buf, cap, p, "Private_Clean:  %8llu kB\n",
		       ROLLUP_KB(ro.private_clean));
	p = pfs_printf(buf, cap, p, "Private_Dirty:  %8llu kB\n",
		       ROLLUP_KB(ro.private_dirty));
	p = pfs_printf(buf, cap, p, "Referenced:     %8llu kB\n",
		       ROLLUP_KB(ro.accessed));
	p = pfs_printf(buf, cap, p, "Anonymous:      %8llu kB\n",
		       ROLLUP_KB(ro.anonymous));
#undef ROLLUP_KB
#undef ROLLUP_PSS_KB
	p = pfs_printf(buf, cap, p, "LazyFree:              0 kB\n");
	p = pfs_printf(buf, cap, p, "AnonHugePages:         0 kB\n");
	p = pfs_printf(buf, cap, p, "ShmemPmdMapped:        0 kB\n");
	p = pfs_printf(buf, cap, p, "FilePmdMapped:         0 kB\n");
	p = pfs_printf(buf, cap, p, "Shared_Hugetlb:        0 kB\n");
	p = pfs_printf(buf, cap, p, "Private_Hugetlb:       0 kB\n");
	p = pfs_printf(buf, cap, p, "Swap:                  0 kB\n");
	p = pfs_printf(buf, cap, p, "SwapPss:               0 kB\n");
	p = pfs_printf(buf, cap, p, "Locked:                0 kB\n");
	return p;
}

/* /proc/<pid>/task/<tid>/stat: the thread's own line -- its own times, and
 * its own id in the first field. */
static long show_tid_stat(struct pfs_node *n, char *buf, long cap)
{
	PROC_TASK(t) = proc_task((int)n->arg2);
	long p;

	if (!t)
		return 0;
	p = pfs_printf(buf, cap, 0,
			  "%d (%s) %s %d %d %d 0 -1 0 0 0 0 0 %llu %llu 0 0 20 0 %d 0 %llu 0 0",
			  t->id, t->comm, state_letter(t), sched_get_ppid(t),
			  t->pgid, t->sid,
			  (unsigned long long)timer_us_to_user_hz(t->utime_us),
			  (unsigned long long)timer_us_to_user_hz(t->stime_us),
			  t->group_leader ? t->group_leader->nr_threads : 1,
			  (unsigned long long)timer_ticks_to_user_hz(t->start_tick));
	return stat_layout(t, buf, cap, p);
}

/* The thread `tid' if it belongs to process `pid' (which is the id of its
 * group leader), pinned like proc_task()'s. */
static task_t *proc_thread(int pid, int tid)
{
	task_t *t = proc_task(tid);

	if (t && t->tgid != pid) {
		sched_task_unpin(t);
		t = NULL;
	}
	return t;
}

/* /proc/<pid>/task/<tid>: what a thread has of its own. */
static int tid_list(struct pfs_node *dir, unsigned *cursor, char *name,
		    long cap, int *type)
{
	static const char *const names[] = { "comm", "stat", "status" };
	unsigned index = *cursor;

	(void)dir;
	if (index >= sizeof(names) / sizeof(names[0]))
		return 0;
	ksnprintf(name, (size_t)cap, "%s", names[index]);
	*type = DT_REG;
	*cursor = index + 1;
	return 1;
}

static struct pfs_node *tid_lookup(struct pfs_node *dir, const char *name)
{
	struct pfs_node *n;
	pfs_show_t show;

	if (kstrcmp(name, "comm") == 0)
		show = show_comm;
	else if (kstrcmp(name, "stat") == 0)
		show = show_tid_stat;
	else if (kstrcmp(name, "status") == 0)
		show = show_status;
	else
		return NULL;
	n = pfs_node_new(dir->fs, dir, name, PFS_FILE);
	if (n) {
		n->show = show;
		n->arg2 = dir->arg2; /* the thread's id */
		proc_inherit_owner(n, dir);
	}
	return n;
}

/* /proc/<pid>/task: one directory per thread of the process, keyed by the
 * thread id -- the lowest id at or past the cursor, found in one walk of
 * the thread group under the task list's lock. */
static int task_dir_list(struct pfs_node *dir, unsigned *cursor, char *name,
			 long cap, int *type)
{
	PROC_TASK(t) = proc_task((int)dir->arg2);
	unsigned best = 0;
	uint64_t fl;
	task_t *w, *leader;

	if (!t)
		return 0;
	spin_lock_irqsave(&g_task_list_lock, &fl);
	leader = t->group_leader ? t->group_leader : t;
	if (task_ptr_ok(leader)) {
		for_each_thread(leader, w) {
			unsigned id = (unsigned)w->id;

			if (id >= *cursor && (!best || id < best) &&
			    !sched_task_released(w))
				best = id;
		}
	}
	spin_unlock_irqrestore(&g_task_list_lock, fl);
	if (!best)
		return 0;
	ksnprintf(name, (size_t)cap, "%u", best);
	*type = DT_DIR;
	*cursor = best + 1;
	return 1;
}

/* /proc/<pid>/task's link count: two (itself and "."), and one for the ".."
 * of each thread's directory -- the count a program reads to learn how many
 * threads it has without listing them (a process host making sure it is
 * single-threaded before it forks). */
static unsigned long task_dir_nlink(struct pfs_node *dir)
{
	PROC_TASK(t) = proc_task((int)dir->arg2);
	unsigned long n = 2;
	uint64_t fl;
	task_t *w, *leader;

	if (!t)
		return n;
	spin_lock_irqsave(&g_task_list_lock, &fl);
	leader = t->group_leader ? t->group_leader : t;
	if (task_ptr_ok(leader)) {
		for_each_thread(leader, w) {
			if (!sched_task_released(w))
				n++;
		}
	}
	spin_unlock_irqrestore(&g_task_list_lock, fl);
	return n;
}

static struct pfs_node *task_dir_lookup(struct pfs_node *dir, const char *name)
{
	int tid;
	struct pfs_node *n;

	if (!parse_pid(name, &tid))
		return NULL;
	{
		PROC_TASK(t) = proc_thread((int)dir->arg2, tid);

		if (!t)
			return NULL;
	}
	n = pfs_node_new(dir->fs, dir, name, PFS_DIR);
	if (!n)
		return NULL;
	n->arg2 = (uint64_t)tid;
	pfs_set_dynamic(n, tid_list, tid_lookup);
	proc_inherit_owner(n, dir);
	return n;
}

/* /proc/<pid>: a transient directory with static-looking children made
 * on lookup. */
static int pid_list(struct pfs_node *dir, unsigned *cursor, char *name,
		    long cap, int *type)
{
	static const char *const names[] = { "cmdline",	  "comm",  "stat",
					     "status",	  "maps",  "mem",
					     "auxv",	  "exe",   "cwd",
					     "fd",	  "statm", "loginuid",
					     "sessionid", "mounts", "mountinfo",
					     "task", "oom_score_adj",
					     "smaps_rollup", "wchan",
					     "personality" };
	unsigned index = *cursor; /* a fixed set: its place is its key */

	(void)dir;
	if (index >= sizeof(names) / sizeof(names[0]))
		return 0;
	ksnprintf(name, (size_t)cap, "%s", names[index]);
	*type = (index == 9 || index == 15) ?
			DT_DIR :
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
		proc_set_owner(n, t);
		return n;
	}
	if (kstrcmp(name, "fd") == 0) {
		n = pfs_node_new(dir->fs, dir, name, PFS_DIR);
		if (n)
			pfs_set_dynamic(n, fd_list, fd_lookup);
	} else if (kstrcmp(name, "task") == 0) {
		n = pfs_node_new(dir->fs, dir, name, PFS_DIR);
		if (n) {
			pfs_set_dynamic(n, task_dir_list, task_dir_lookup);
			n->nlink = task_dir_nlink;
		}
	} else if (kstrcmp(name, "oom_score_adj") == 0) {
		n = pfs_node_new(dir->fs, dir, name, PFS_FILE);
		if (n) {
			n->show = show_oom_score_adj;
			n->store = store_oom_score_adj;
			n->mode = 0644;
		}
	} else if (kstrcmp(name, "smaps_rollup") == 0) {
		n = pfs_node_new(dir->fs, dir, name, PFS_FILE);
		if (n) {
			n->show = show_smaps_rollup;
			n->mode = 0444;
		}
	} else if (kstrcmp(name, "wchan") == 0) {
		n = pfs_node_new(dir->fs, dir, name, PFS_FILE);
		if (n)
			n->show = show_wchan;
	} else if (kstrcmp(name, "personality") == 0) {
		n = pfs_node_new(dir->fs, dir, name, PFS_FILE);
		if (n) {
			n->show = show_personality;
			n->mode = 0400;
		}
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
			/* The program exec opened, as it recorded it: absolute,
			 * every link on the way followed.  argv[0] -- which
			 * the caller chose, and may be anything -- only for a
			 * task that has no such record (the first process). */
			struct task_path *ep = task_path_ref(t, TASK_PATH_EXE);

			if (ep && ep->s[0]) {
				ksnprintf(target, PATHBUF_SIZE, "%s", ep->s);
			} else {
				size_t k = 0;

				while (t->cmdline[k] && t->cmdline[k] != ' ' &&
				       k < PATHBUF_SIZE - 1) {
					target[k] = t->cmdline[k];
					k++;
				}
				target[k] = 0;
			}
			task_path_put(ep);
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
	proc_set_owner(n, t);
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
	PROC_TASK(t) = proc_task(pid);

	if (!t)
		return NULL;
	struct pfs_node *n = pfs_node_new(dir->fs, dir, name, PFS_DIR);
	if (!n)
		return NULL;
	n->arg2 = (uint64_t)pid;
	pfs_set_dynamic(n, pid_list, pid_lookup);
	proc_set_owner(n, t);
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

/* A read-only number: one of the limits under /proc/sys (arg2). */
static long show_sys_limit(struct pfs_node *n, char *buf, long cap)
{
	return pfs_printf(buf, cap, 0, "%llu\n", (unsigned long long)n->arg2);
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
		uint64_t khz = cpu_clock_khz((uint32_t)i,
					     lapic_get_tsc_freq() / 1000ULL);
		p = pfs_printf(buf, cap, p, "cpu MHz\t\t: %llu.%03u\n",
			       (unsigned long long)(khz / 1000),
			       (unsigned)(khz % 1000));
		p = pfs_printf(buf, cap, p, "\n");
	}
	return p;
}

/* One line of /proc/stat: user, nice, system and idle time in 100ths of a
 * second, then what is not told apart here (iowait, irq, softirq, steal,
 * guest, guest_nice). */
static long stat_cpu_line(char *buf, long cap, long p, const char *name,
			  uint64_t user, uint64_t system, uint64_t idle)
{
	return pfs_printf(buf, cap, p, "%s %llu 0 %llu %llu 0 0 0 0 0 0\n", name,
			  (unsigned long long)timer_us_to_user_hz(user),
			  (unsigned long long)timer_us_to_user_hz(system),
			  (unsigned long long)timer_us_to_user_hz(idle));
}

/* /proc/stat: what the processors have spent their time on since boot, all
 * together and each.  A reader takes the difference of two readings; the
 * times are those the tasks are charged, so both agree. */
static long show_cpu_times(struct pfs_node *n, char *buf, long cap)
{
	uint64_t user = 0, system = 0, idle = 0, switches = 0;
	uint32_t ncpu = smp_get_cpu_count();
	long p = 0;
	(void)n;

	/* The sum is the first line, so the totals are read twice.  They may
	 * have moved on in between, which no reader compares. */
	for (uint32_t i = 0; i < ncpu; i++) {
		percpu_t *cpu = percpu_get(i);

		if (!cpu)
			continue;
		user += __atomic_load_n(&cpu->acct_user_us, __ATOMIC_RELAXED);
		system += __atomic_load_n(&cpu->acct_system_us,
					  __ATOMIC_RELAXED);
		idle += __atomic_load_n(&cpu->acct_idle_us, __ATOMIC_RELAXED);
		switches += __atomic_load_n(&cpu->context_switches,
					    __ATOMIC_RELAXED);
	}
	p = stat_cpu_line(buf, cap, p, "cpu ", user, system, idle);
	for (uint32_t i = 0; i < ncpu; i++) {
		percpu_t *cpu = percpu_get(i);
		char name[16];

		if (!cpu)
			continue;
		ksnprintf(name, sizeof(name), "cpu%u", i);
		p = stat_cpu_line(
			buf, cap, p, name,
			__atomic_load_n(&cpu->acct_user_us, __ATOMIC_RELAXED),
			__atomic_load_n(&cpu->acct_system_us, __ATOMIC_RELAXED),
			__atomic_load_n(&cpu->acct_idle_us, __ATOMIC_RELAXED));
	}
	p = pfs_printf(buf, cap, p, "ctxt %llu\n",
		       (unsigned long long)switches);
	return pfs_printf(buf, cap, p, "btime %llu\n",
			  (unsigned long long)timer_get_boot_epoch());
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

/* A number under /proc/sys that root may set: `arg' is the variable, `arg2'
 * its lowest value and, 32 bits up, its highest. */
static long show_sys_int(struct pfs_node *n, char *buf, long cap)
{
	return pfs_printf(buf, cap, 0, "%d\n", __atomic_load_n((int *)n->arg, __ATOMIC_RELAXED));
}

static long store_sys_int(struct pfs_node *n, const char *buf, long len)
{
	int64_t lo = (int64_t)(n->arg2 & 0xffffffffU);
	int64_t hi = (int64_t)(n->arg2 >> 32), v = 0;
	long i = 0, digits;

	/* The mode let root open it; the one who writes has to be root too. */
	if (!capable())
		return -EPERM;
	while (i < len && (buf[i] == ' ' || buf[i] == '\t'))
		i++;
	for (digits = i; i < len && buf[i] >= '0' && buf[i] <= '9'; i++) {
		v = v * 10 + (buf[i] - '0');
		if (v > hi)
			return -EINVAL;
	}
	if (i == digits || v < lo)
		return -EINVAL;
	for (; i < len; i++)
		if (buf[i] != '\n' && buf[i] != ' ' && buf[i] != '\t' && buf[i])
			return -EINVAL;
	__atomic_store_n((int *)n->arg, (int)v, __ATOMIC_RELAXED);
	return len;
}

static void add_sys_int(const char *path, int *var, uint32_t lo, uint32_t hi,
			unsigned mode)
{
	struct pfs_node t;

	kmemset(&t, 0, sizeof(t));
	t.show = show_sys_int;
	t.store = store_sys_int;
	t.arg = var;
	t.arg2 = (uint64_t)hi << 32 | lo;
	t.mode = mode;
	pfs_add_node(&g_procfs, path, PFS_FILE, &t);
}

/* /proc/kallsyms.  Everybody may read the names; the addresses are zeros for
 * all but root (kernel_addresses_shown), and what counts is who opened it. */
static long read_kallsyms(struct pfs_node *n, struct pfs_reader *r,
			  uint64_t off, char *buf, long cap)
{
	int show = kernel_addresses_shown(r->root);
	char part[512];
	long done = 0;

	(void)n;
	while (done < cap) {
		long want = cap - done;
		long got = kallsyms_read(&r->place, off + (uint64_t)done, part,
					 want < (long)sizeof(part) ?
						 want :
						 (long)sizeof(part),
					 show);

		if (!got)
			break;
		/* (the kernel's own buffer when it comes from sendfile) */
		smap_disable();
		mm_memcpy(buf + done, part, (size_t)got);
		smap_enable();
		done += got;
	}
	return done;
}

void procfs_init(void)
{
	struct pfs_node kallsyms;

	pfs_init(&g_procfs, "/proc");
	g_procfs.magic = 0x9fa0UL; /* PROC_SUPER_MAGIC */
	pfs_set_dynamic(&g_procfs.root, root_list, root_lookup);
	pfs_add_file(&g_procfs, "uptime", show_uptime, NULL, 0);
	pfs_add_file(&g_procfs, "version", show_version, NULL, 0);
	/* inotify's limits, for the programs that size their watching by
	 * them.  Per instance, as the limits here are kept. */
	pfs_add_file(&g_procfs, "sys/fs/inotify/max_user_watches",
		     show_sys_limit, NULL, INOTIFY_MAX_WATCHES);
	pfs_add_file(&g_procfs, "sys/fs/inotify/max_user_instances",
		     show_sys_limit, NULL, INOTIFY_MAX_INSTANCES);
	pfs_add_file(&g_procfs, "sys/fs/inotify/max_queued_events",
		     show_sys_limit, NULL, INOTIFY_MAX_QUEUED);
	/* Address randomisation (kernel/ke/elf_loader.c).  How much of it there
	 * is, is for root alone to know. */
	add_sys_int("sys/kernel/randomize_va_space", &g_randomize_va_space, 0,
		    2, 0644);
	add_sys_int("sys/vm/mmap_rnd_bits", &g_mmap_rnd_bits,
		    LAYOUT_RND_BITS_MIN, LAYOUT_RND_BITS_MAX, 0600);
	/* Who may see the kernel's addresses, and who may read its log. */
	add_sys_int("sys/kernel/kptr_restrict", &g_kptr_restrict, 0, 2, 0644);
	add_sys_int("sys/kernel/dmesg_restrict", &g_dmesg_restrict, 0, 1, 0644);
	kmemset(&kallsyms, 0, sizeof(kallsyms));
	kallsyms.read_from = read_kallsyms;
	pfs_add_node(&g_procfs, "kallsyms", PFS_FILE, &kallsyms);
	pfs_add_file(&g_procfs, "meminfo", show_meminfo, NULL, 0);
	pfs_add_file(&g_procfs, "cpuinfo", show_cpuinfo, NULL, 0);
	pfs_add_file(&g_procfs, "stat", show_cpu_times, NULL, 0);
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

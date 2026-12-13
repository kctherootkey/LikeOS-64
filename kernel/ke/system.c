// LikeOS -- system-wide information and control.
//
// Copyright (C) 2026 The LikeOS Project

/* The storage contract headers first: they must come before any direct
 * include of <kernel/ke/syscall.h>. */
#include <kernel/dev/ata/ahci.h>
#include <kernel/dev/nvme/nvme.h>
#include <kernel/dev/block/blkdev.h>
#include <kernel/ke/sched.h>
#include <kernel/hal/serial.h>
#include <kernel/ke/syscall.h>
#include <kernel/mm/memory.h>
#include <kernel/mm/rwsem.h>
#include <kernel/ke/timer.h>
#include <kernel/io/tty.h>
#include <kernel/ke/smp.h>
#include <kernel/hal/acpi.h>
#include <kernel/fs/icache.h>
#include <kernel/fs/dcache.h>
#include <kernel/net/net.h>
#include <kernel/ke/uaccess.h>
#include <kernel/ke/syscalls.h>
#include <kernel/ke/task_path.h>

// Minimal uname struct (kernel-side)
typedef struct {
	char sysname[65];
	char nodename[65];
	char release[65];
	char version[65];
	char machine[65];
} k_utsname_t;

int64_t sys_gethostname(uint64_t name, uint64_t len)
{
	const char *host = net_get_hostname();
	size_t hlen = 0;
	while (host[hlen])
		hlen++;
	if (!validate_user_ptr(name, len))
		return -EFAULT;
	if (len < hlen + 1)
		return -EINVAL;
	if (copy_to_user((void *)name, host, hlen + 1) < 0) {
		return -EFAULT;
	}
	return 0;
}

int64_t sys_uname(uint64_t buf)
{
	if (!validate_user_ptr(buf, sizeof(k_utsname_t)))
		return -EFAULT;
	k_utsname_t u;
	mm_memset(&u, 0, sizeof(u));
	const char *sys = "LikeOS";
	const char *node = net_get_hostname();
#ifdef LIKEOS_VERSION
	const char *rel = LIKEOS_VERSION;
#else
	const char *rel = "0.2";
#endif
#ifdef BUILD_DATE
	const char *ver = "preempt-smp " BUILD_DATE;
#else
	const char *ver = "preempt-smp";
#endif
	const char *mach = "x86_64";
	// Copy strings (including null terminators), capped to field size
	for (int i = 0; sys[i] && i < 64; i++)
		u.sysname[i] = sys[i];
	for (int i = 0; node[i] && i < 64; i++)
		u.nodename[i] = node[i];
	for (int i = 0; rel[i] && i < 64; i++)
		u.release[i] = rel[i];
	for (int i = 0; ver[i] && i < 64; i++)
		u.version[i] = ver[i];
	for (int i = 0; mach[i] && i < 64; i++)
		u.machine[i] = mach[i];
	if (copy_to_user((void *)buf, &u, sizeof(u)) < 0) {
		return -EFAULT;
	}
	return 0;
}

// reboot() magic numbers and commands
#define LINUX_REBOOT_MAGIC1 0xfee1dead
#define LINUX_REBOOT_MAGIC2 672274793 // 0x28121969
#define LINUX_REBOOT_MAGIC2A 85072278
#define LINUX_REBOOT_MAGIC2B 369367448
#define LINUX_REBOOT_MAGIC2C 537993216

#define LINUX_REBOOT_CMD_RESTART 0x01234567
#define LINUX_REBOOT_CMD_HALT 0xCDEF0123
#define LINUX_REBOOT_CMD_CAD_ON 0x89ABCDEF
#define LINUX_REBOOT_CMD_CAD_OFF 0x00000000
#define LINUX_REBOOT_CMD_POWER_OFF 0x4321FEDC
#define LINUX_REBOOT_CMD_RESTART2 0xA1B2C3D4

static int g_cad_enabled = 0; // Ctrl-Alt-Del behaviour

/* Bring the disks down before the machine goes: drain every disk's queue,
 * flush its write cache and -- for power-off and halt -- park it with
 * STANDBY IMMEDIATE (blk_shutdown_all), then stop the AHCI controllers
 * (ahci_shutdown_all) and shut the NVMe controllers down with CC.SHN
 * (nvme_shutdown_all).  Exactly once per boot: sys_reboot() does it while
 * interrupts and the scheduler still work; the ACPI power-off path calls
 * it as well for any other way of getting there, and then finds it done.
 * `mode' is an enum blk_shutdown_mode. */
/* The disk shutdown mode of a reboot() command: power-off (0x4321FEDC)
 * and halt (0xCDEF0123) park the drives, a restart leaves them spinning. */
static int reboot_storage_mode(uint32_t cmd)
{
	if (cmd == 0x4321FEDCu)
		return BLK_SHUTDOWN_POWEROFF;
	if (cmd == 0xCDEF0123u)
		return BLK_SHUTDOWN_HALT;
	return BLK_SHUTDOWN_REBOOT;
}

void system_storage_shutdown(int mode)
{
	static volatile int done;

	if (__atomic_exchange_n(&done, 1, __ATOMIC_SEQ_CST))
		return;
	blk_shutdown_all((enum blk_shutdown_mode)mode);
	ahci_shutdown_all();
	nvme_shutdown_all();
}

int64_t sys_reboot(uint64_t magic1, uint64_t magic2, uint64_t cmd,
		   uint64_t arg)
{
	// Validate magic numbers
	if ((uint32_t)magic1 != LINUX_REBOOT_MAGIC1)
		return -EINVAL;

	uint32_t m2 = (uint32_t)magic2;
	if (m2 != LINUX_REBOOT_MAGIC2 && m2 != LINUX_REBOOT_MAGIC2A &&
	    m2 != LINUX_REBOOT_MAGIC2B && m2 != LINUX_REBOOT_MAGIC2C)
		return -EINVAL;

	// Halting, powering off or rebooting the machine is privileged: only a
	// process with an effective uid of 0 (root) may do it.
	if (!capable())
		return -EPERM;

	// Flush filesystems (pagecache + journal) before going down so a journalled
	// root isn't left dirty (which would force a replay on the next boot).
	switch ((uint32_t)cmd) {
	case LINUX_REBOOT_CMD_RESTART:
	case LINUX_REBOOT_CMD_HALT:
	case LINUX_REBOOT_CMD_POWER_OFF:
	case LINUX_REBOOT_CMD_RESTART2:
		sys_sync();
		/* Then the disks themselves: their write caches flushed (and
		 * parked for power-off/halt) while interrupts still work. */
		system_storage_shutdown(reboot_storage_mode((uint32_t)cmd));
		break;
	default:
		break;
	}

	switch ((uint32_t)cmd) {
	case LINUX_REBOOT_CMD_RESTART:
		serial_set_sync();
		kprintf("[REBOOT] System is going down for reboot NOW!\n");
		__asm__ volatile("cli");
		smp_halt_others();
		acpi_reset();
		for (;;)
			__asm__ volatile("hlt");

	case LINUX_REBOOT_CMD_HALT:
		serial_set_sync();
		kprintf("[HALT] System halted.\n");
		__asm__ volatile("cli");
		smp_halt_others();
		for (;;)
			__asm__ volatile("hlt");

	case LINUX_REBOOT_CMD_POWER_OFF:
		serial_set_sync();
		kprintf("[POWEROFF] Power down.\n");
		__asm__ volatile("cli");
		smp_halt_others();
		acpi_poweroff();
		for (;;)
			__asm__ volatile("hlt");

	case LINUX_REBOOT_CMD_CAD_ON:
		g_cad_enabled = 1;
		return 0;

	case LINUX_REBOOT_CMD_CAD_OFF:
		g_cad_enabled = 0;
		return 0;

	case LINUX_REBOOT_CMD_RESTART2: {
		// arg is a pointer to a command string (ignored in our impl)
		serial_set_sync();
		kprintf("[REBOOT] System is going down for reboot NOW!\n");
		__asm__ volatile("cli");
		smp_halt_others();
		acpi_reset();
		for (;;)
			__asm__ volatile("hlt");
	}

	default:
		return -EINVAL;
	}
}

int64_t sys_getprocmaps(uint64_t pid, uint64_t info_ptr,
			uint64_t buf_ptr, uint64_t max_count)
{
	procmapinfo_t kinfo;
	procmap_t *kbuf = NULL;
	size_t buf_size = 0;
	uint64_t flags;
	int count = 0;
	int64_t ret;

	if (!validate_user_ptr(info_ptr, sizeof(procmapinfo_t)))
		return -EFAULT;
	if (max_count > 65536)
		max_count = 65536;
	if (max_count) {
		if (!validate_user_ptr(buf_ptr, max_count * sizeof(procmap_t)))
			return -EFAULT;
		buf_size = (size_t)max_count * sizeof(procmap_t);
		kbuf = (procmap_t *)kalloc(buf_size);
		if (!kbuf)
			return -ENOMEM;
		mm_memset(kbuf, 0, buf_size);
	}
	mm_memset(&kinfo, 0, sizeof(kinfo));

	spin_lock_irqsave(&g_task_list_lock, &flags);
	{
		task_t *t = sched_find_task_by_id_locked((uint32_t)pid);
		task_t *mm = t ? task_mm_owner(t) : NULL;
		uint64_t gen;
		int perm;

		/* Pinned, so it stays allocated once the lock is let go of
		 * for the walk below. */
		if (!t || !mm || !sched_task_pin(t)) {
			spin_unlock_irqrestore(&g_task_list_lock, flags);
			if (kbuf)
				kfree(kbuf);
			return -ESRCH;
		}
		/* The image the decision below is about (exec_gen, sched.h). */
		gen = __atomic_load_n(&mm->exec_gen, __ATOMIC_SEQ_CST);
		/* Evaluated across the whole thread group rather than the one
		 * thread named.  What is being handed out is the layout of an
		 * address space every thread of the group shares, so the
		 * weakest thread must not be the way in -- credentials here are
		 * per-task, so they can differ between siblings (see cred.h). */
		perm = task_may_access(t, ACCESS_READ_MEM);
		spin_unlock_irqrestore(&g_task_list_lock, flags);
		if (perm != 0) {
			sched_task_unpin(t);
			if (kbuf)
				kfree(kbuf);
			return perm;
		}
		/* The walk under the address space's own lock: the region
		 * table is reallocated -- moved -- when it grows, and its
		 * records change, under the write side of it. */
		mm_owner_relock(t, &mm, false);
		kinfo.pid = (int)t->id;
		kinfo.tgid = t->tgid;
		kinfo.brk_start = mm->brk_start;
		kinfo.brk = mm->brk;
		kinfo.mmap_base = mm->mmap_base;
		kinfo.capacity = mm->mmap_capacity;
		/* The main stack is mapped straight into the page tables at
		 * exec, not through the region table below, so it is reported
		 * here or nowhere.  pthread_getattr_np() builds the main
		 * thread's stack extent from exactly these two fields. */
		kinfo.stack_top = mm->user_stack_top;
		kinfo.stack_size = mm->user_stack_size;

		for (uint32_t i = 0; i < mm->mmap_capacity; i++) {
			mmap_region_t *r = &mm->mmap_regions[i];

			if (!r->in_use)
				continue;
			kinfo.n_regions++;
			kinfo.total_bytes += r->length;
			if (kbuf && count < (int)max_count) {
				kbuf[count].start = r->start;
				kbuf[count].length = r->length;
				kbuf[count].prot = r->prot;
				kbuf[count].flags = r->flags;
				kbuf[count].offset = r->offset;
				kbuf[count].file_backed = r->file ? 1 : 0;
				kbuf[count].lazy = r->lazy ? 1 : 0;
				kbuf[count].device = r->device ? 1 : 0;
				count++;
			}
		}
		mm_read_unlock(&mm->mmap_lock);
		/* An exec in between: the layout of an image the check was not
		 * about.  None of it. */
		perm = __atomic_load_n(&mm->exec_gen, __ATOMIC_SEQ_CST) != gen ?
			       -EACCES :
			       0;
		sched_task_unpin(t);
		if (perm != 0) {
			if (kbuf)
				kfree(kbuf);
			return perm;
		}
	}

	ret = count;
	if (copy_to_user((void *)info_ptr, &kinfo, sizeof(kinfo)) < 0)
		ret = -EFAULT;
	else if (kbuf && count &&
		 copy_to_user((void *)buf_ptr, kbuf,
			      (size_t)count * sizeof(procmap_t)) < 0)
		ret = -EFAULT;
	if (kbuf)
		kfree(kbuf);
	return ret;
}

int64_t sys_getprocinfo(uint64_t buf_ptr, uint64_t max_count)
{
	if (max_count == 0)
		return 0;
	/* The byte count must not wrap before it is checked. */
	if (max_count > (uint64_t)-1 / sizeof(procinfo_t) ||
	    !validate_user_ptr(buf_ptr, max_count * sizeof(procinfo_t)))
		return -EFAULT;

	/* At most this many entries per call.  Each one is filled in a kernel
	 * record of its own and copied out once the task-list lock is let go,
	 * so the call never needs more than the one record: a buffer for the
	 * whole listing was 15 MB of physically contiguous memory per call. */
	if (max_count > 4096)
		max_count = 4096;
	procinfo_t *kbuf = (procinfo_t *)kalloc(sizeof(procinfo_t));
	if (!kbuf)
		return -ENOMEM;

	uint64_t freq = timer_get_frequency();
	if (freq == 0)
		freq = 100;

	uint64_t flags;
	int count = 0;

	/* Walk the live tasks in id order, one task per lock hold.
	 *
	 * This used to try every id from 0 to g_next_id, taking and dropping
	 * g_task_list_lock for each and scanning the whole task list inside.
	 * Ids are never reused, so after hours of a browser creating threads
	 * that was tens of thousands of holds, each with interrupts off and
	 * the lock re-taken within a few instructions of its release.  A CPU
	 * already spinning for the lock (every wake goes through it) never won
	 * that race and sat with interrupts off for the whole listing: it
	 * could not acknowledge TLB shootdowns, so every unmap on the machine
	 * waited out the one-second timeout, and `top' itself took seconds per
	 * refresh.  Now the number of holds is the number of tasks, whatever
	 * ids have been issued. */

	/* Resident-set counts belong to an address space, not a thread:
	 * remembered for the duration of the call so a 30-thread process has
	 * its page tables walked once, not 30 times.  Keyed by owner id as
	 * well as root, so a root recycled by a new process between two holds
	 * cannot be served the old count. */
	struct {
		uint64_t *pml4;
		int owner_id;
		uint64_t rss;
	} rss_cache[64];
	int nrss = 0;

	uint32_t next_id = 0;
	for (;;) {
		if (count >= (int)max_count)
			break;
		spin_lock_irqsave(&g_task_list_lock, &flags);
		task_t *t = sched_find_next_task_by_id_locked(next_id);
		if (!t) {
			spin_unlock_irqrestore(&g_task_list_lock, flags);
			break;
		}
		next_id = (uint32_t)t->id + 1;
		if (sched_task_hidden(t) || sched_task_released(t)) {
			/* The kernel's swapper-class tasks (bootstrap + idle)
			 * are not real processes. */
			spin_unlock_irqrestore(&g_task_list_lock, flags);
			continue;
		}

		/* Two tiers of visibility.
		 *
		 * Everything a process listing needs -- pid, parentage, state,
		 * the program name, sizes -- is world-readable, because ps
		 * showing every user's processes is how a shared machine is
		 * meant to work, and none of it is private.
		 *
		 * The command line, the environment, the working directory and
		 * the kernel address a task is blocked at are NOT.  An
		 * environment routinely carries passwords, tokens and session
		 * keys; a command line carries arguments meant for one user;
		 * wchan is a kernel text address, which is an oracle for the
		 * kernel's layout.  Those follow the same rule as the address
		 * space itself (sys_getprocmaps), so one user cannot take them
		 * from another. */
		int may_read = (task_may_access(t, ACCESS_READ) == 0);
		struct task_path *cwd_ref = NULL; /* dropped after the lock */
		task_t *rss_task = NULL; /* pinned: its RSS is walked after the lock */

		procinfo_t *p = kbuf;
		mm_memset(p, 0, sizeof(*p));
		p->pid = t->id;
		p->ppid = sched_get_ppid(t);
		p->tgid = t->tgid;
		p->pgid = t->pgid;
		p->sid = t->sid;
		p->state = (int)t->state;
		p->nice = 0;
		p->nr_threads =
			t->group_leader ? t->group_leader->nr_threads : 1;
		p->on_cpu = t->on_cpu;
		p->exit_code = t->exit_code;
		/* Encode tty_nr consistently with ps/top:
         *   0        = no controlling terminal
         *   1        = console (g_console_tty.id == 1, is_pty == 0)
         *   2+       = pts/(tty_nr - 2)  (PTY slave id is 0-based, +2 avoids
         *              collision with 0="none" and 1="console") */
		if (!t->ctty)
			p->tty_nr = 0;
		else if (t->ctty->is_pty)
			p->tty_nr = t->ctty->id + 2;
		else
			p->tty_nr = t->ctty->id;
		p->is_kernel = (t->privilege == TASK_KERNEL) ? 1 : 0;
		/* In sysconf(_SC_CLK_TCK) units -- 100 Hz -- not the timer's
		 * own ticks.  The timer is calibrated to whatever rate the
		 * machine really delivers (several hundred Hz on a VM), and a
		 * listing that divided raw ticks by 100 showed a process at
		 * many times its real CPU share: 6000% on six processors. */
		p->start_tick = timer_ticks_to_user_hz(t->start_tick);
		p->utime_ticks = timer_us_to_user_hz(t->utime_us);
		p->stime_ticks = timer_us_to_user_hz(t->stime_us);
		/* Only meaningful while the task is actually asleep; a running
		 * task's last blocking site would be a stale answer.  Withheld
		 * from callers who may not read the process: it is a kernel
		 * text address. */
		p->wchan = (may_read && t->state == TASK_BLOCKED) ? t->wchan_rip :
								    0;

		// Real and effective credentials of the process.
		p->uid = (int)t->cred.uid;
		p->gid = (int)t->cred.gid;
		p->euid = (int)t->cred.euid;
		p->egid = (int)t->cred.egid;

		// VSZ: count pages mapped in user space (rough estimate)
		p->vsz = 0;
		p->rss = 0;
		if (t->privilege == TASK_USER) {
			/* Read through the mm owner, not the thread.  The
			 * bookkeeping lives on the thread-group leader and a
			 * thread's own copy is left empty, so asking the thread
			 * reported every non-leader as having no address space
			 * at all -- which is also what sys_getprocmaps does,
			 * and the two disagreed. */
			task_t *mm = task_mm_owner(t);

			// Estimate from brk and mmap
			if (mm->brk > mm->brk_start)
				p->vsz += (mm->brk - mm->brk_start);
			// User stack (assume 2MB)
			p->vsz += 2 * 1024 * 1024;
			// mmap regions
			for (uint32_t i = 0; i < mm->mmap_capacity; i++) {
				if (mm->mmap_regions[i].in_use)
					p->vsz += mm->mmap_regions[i].length;
			}
			/* RSS: the pages actually resident, counted from the
			 * page tables -- not VSZ restated, which is what this
			 * used to report.  A process that returns physical
			 * memory but keeps its address space looked like an
			 * unbounded leak under the old number.
			 *
			 * The walk itself is done after the task-list lock is
			 * let go, under the address space's own lock for
			 * reading, which is what keeps the tables from being
			 * freed (munmap and exit free them under the write
			 * side), the same as /proc/<pid>/statm.  Walked under
			 * the task-list lock it held that lock, with interrupts
			 * off, for the whole walk of a browser's address space,
			 * once per process per refresh -- and every wake on the
			 * machine takes that lock. */
			{
				int hit = -1;
				for (int c = 0; c < nrss; c++) {
					if (rss_cache[c].pml4 == mm->pml4 &&
					    rss_cache[c].owner_id == mm->id) {
						hit = c;
						break;
					}
				}
				if (hit >= 0)
					p->rss = rss_cache[hit].rss;
				else if (sched_task_pin(t))
					rss_task = t;
			}
		}

		// Copy comm
		for (int i = 0; i < 255 && t->comm[i]; i++)
			p->comm[i] = t->comm[i];
		p->comm[255] = '\0';

		/* Copy cmdline / environ / cwd only for a caller entitled to
		 * read this process.  Left as the empty string otherwise, which
		 * is what ps already shows for a task that has none -- no new
		 * failure mode, and nothing leaks by omission. */
		if (may_read) {
			// Copy cmdline
			for (int i = 0; i < 1023 && t->cmdline[i]; i++)
				p->cmdline[i] = t->cmdline[i];
			p->cmdline[1023] = '\0';

			// Copy environ
			for (int i = 0; i < 2047 && t->environ[i]; i++)
				p->environ[i] = t->environ[i];
			p->environ[2047] = '\0';

			// Copy cwd (a reference: the task may chdir meanwhile)
			struct task_path *cp = task_path_ref(t, TASK_PATH_CWD);
			const char *cs = cp ? cp->s : "/";
			int i = 0;
			for (; i < 255 && cs[i]; i++)
				p->cwd[i] = cs[i];
			p->cwd[i] = '\0';
			p->cwd[255] = '\0';
			cwd_ref = cp;
		}

		spin_unlock_irqrestore(&g_task_list_lock, flags);
		/* Dropped with the lock and the interrupt flag given back:
		 * the last reference frees the string (kfree). */
		task_path_put(cwd_ref);
		if (rss_task) {
			task_t *mm = task_mm_owner(rss_task);

			if (mm) {
				mm_owner_relock(rss_task, &mm, false);
				p->rss = mm->pml4 ? mm_count_resident_pages(
							    mm->pml4) :
						    0;
				if (nrss < 64 && mm->pml4) {
					rss_cache[nrss].pml4 = mm->pml4;
					rss_cache[nrss].owner_id = mm->id;
					rss_cache[nrss].rss = p->rss;
					nrss++;
				}
				mm_read_unlock(&mm->mmap_lock);
			}
			sched_task_unpin(rss_task);
		}
		if (copy_to_user((void *)(buf_ptr +
					  (uint64_t)count * sizeof(procinfo_t)),
				 p, sizeof(*p)) != 0) {
			kfree(kbuf);
			return -EFAULT;
		}
		count++;
	}

	kfree(kbuf);
	return count;
}

// ============================================================================
// SYS_SYSINFO - Return system information (memory, uptime, load averages)
// ============================================================================
int64_t sys_sysinfo(uint64_t info_ptr)
{
	if (!validate_user_ptr(info_ptr, sizeof(k_sysinfo_t)))
		return -EFAULT;

	k_sysinfo_t info;
	kmemset(&info, 0, sizeof(info));

	// Uptime
	info.uptime = (long)timer_get_uptime();

	// Load averages
	sched_get_loadavg(info.loads);

	// Memory stats
	memory_stats_t mstats;
	mm_get_memory_stats(&mstats);
	info.totalram = mstats.total_memory;
	info.freeram = mstats.free_memory;
	info.sharedram = mm_shmem_pages() * PAGE_SIZE; // tmpfs, shm, memfd
	/* buff/cache, matching what free(1)/top expect the fields to mean:
	 *   bufferram — block/metadata buffers filesystem drivers reported
	 *               via mm_buffercache_account()
	 *   cached    — page cache plus the reclaimable entry caches
	 *               (inode + dentry caches, both LRU-evictable) */
	info.bufferram = mm_buffercache_bytes();
	info.totalswap = 0;
	info.freeswap = 0;
	info.procs = (unsigned short)sched_get_nr_procs();
	info.totalhigh = 0;
	info.freehigh = 0;
	info.mem_unit = 1; // byte granularity
	/* Shared memory is cache to the eye (as in /proc/meminfo) but not
	 * available: nothing can drop it. */
	info.cached = mstats.pagecache_pages * PAGE_SIZE + icache_mem_bytes() +
		      dcache_mem_bytes() + info.sharedram;
	info.available = info.freeram + info.bufferram + info.cached -
			 info.sharedram;

	if (copy_to_user((void *)info_ptr, &info, sizeof(info)) != 0)
		return -EFAULT;
	return 0;
}

// ============================================================================
// SYS_KLOGCTL - Kernel ring buffer operations (for dmesg)
// ============================================================================
int64_t sys_klogctl(uint64_t type, uint64_t bufp, uint64_t len)
{
	/* Reading or clearing the kernel log is privileged (dmesg is root-only). */
	if (!capable())
		return -EPERM;
	switch ((int)type) {
	case SYSLOG_ACTION_READ:
	case SYSLOG_ACTION_READ_ALL: {
		if (len == 0)
			return 0;
		if (!bufp || !validate_user_ptr(bufp, (size_t)len))
			return -EFAULT;
		int ksize = klog_size();
		int rlen = (int)len;
		if (rlen > ksize)
			rlen = ksize;
		// Allocate kernel temp buffer
		char *tmp = (char *)kalloc(rlen + 1);
		if (!tmp)
			return -ENOMEM;
		int got = klog_read(tmp, rlen);
		if (copy_to_user((void *)bufp, tmp, got) != 0) {
			kfree(tmp);
			return -EFAULT;
		}
		kfree(tmp);
		return got;
	}
	case SYSLOG_ACTION_READ_CLEAR: {
		if (len == 0)
			return 0;
		if (!bufp || !validate_user_ptr(bufp, (size_t)len))
			return -EFAULT;
		int ksize = klog_size();
		int rlen = (int)len;
		if (rlen > ksize)
			rlen = ksize;
		char *tmp = (char *)kalloc(rlen + 1);
		if (!tmp)
			return -ENOMEM;
		int got = klog_read_clear(tmp, rlen);
		if (copy_to_user((void *)bufp, tmp, got) != 0) {
			kfree(tmp);
			return -EFAULT;
		}
		kfree(tmp);
		return got;
	}
	case SYSLOG_ACTION_CLEAR:
		klog_clear();
		return 0;
	case SYSLOG_ACTION_SIZE_BUFFER:
		return klog_size();
	default:
		return -EINVAL;
	}
}

/* SYS_DEBUG_DUMP: root-only.  Emit the same diagnostic tables as the Ctrl+N /
 * Ctrl+D debug hotkeys (TCP connection table, AF_UNIX socket table, PTY table,
 * and the scheduler task list) to the active tty.  Lets userspace capture the
 * kernel state at a chosen moment — e.g. a watchdog that fires when an accept()
 * has hung — without needing a physical keypress.  All four dumps are lock-free
 * best-effort reads with no side effects. */
int64_t sys_debug_dump(void)
{
	if (!capable())
		return -EPERM;
	extern void tcp_dump_table(struct tty * tty);
	extern void unix_dump_sockets(struct tty * tty);
	extern void tty_dump_ptys(struct tty * tty);
	extern void sched_dump_tasks(struct tty * tty);
	tty_t *t = tty_get_active();
	tcp_dump_table(t);
	unix_dump_sockets(t);
	tty_dump_ptys(t);
	sched_dump_tasks(t);
	return 0;
}

int64_t sys_memstats(uint64_t a1, uint64_t a2)
{
	if (!a1)
		return -EFAULT;
	memory_stats_t stats;
	/* a2: also print who owns the allocated pages, to the kernel
	 * log.  It goes there rather than to the caller because it is
	 * a variable-length report meant to be read next to the rest
	 * of the boot output.
	 *
	 * Privileged, and checked before anything is reported: the
	 * page-owner report names the call sites and the address
	 * spaces of every process on the machine, and it lands in the
	 * kernel log, which is itself root-only to read (sys_klogctl).
	 * Handing an unprivileged caller the ability to write to it
	 * would also let anyone push the log's older contents out of
	 * the ring.  The plain statistics above stay open to everyone
	 * -- they are a system-wide total, the same thing free(1)
	 * prints. */
	if (a2 && !capable())
		return -EPERM;
	mm_get_memory_stats(&stats);
	if (copy_to_user((void *)a1, &stats, sizeof(stats)) != 0)
		return -EFAULT;
	if (a2) {
		mm_dump_page_owners();
		sched_dump_task_leaks();
	}
	return 0;
}

int64_t sys_sethostname(uint64_t a1, uint64_t a2)
{
	/* Setting the hostname is a system-wide change: privileged only. */
	if (!capable())
		return -EPERM;
	if (!validate_user_ptr(a1, 1))
		return -EFAULT;
	size_t len = (size_t)a2;
	if (len == 0 || len > 63)
		return -EINVAL;
	char khost[64];
	if (copy_from_user(khost, (const void *)a1, len) < 0)
		return -EFAULT;
	khost[len] = '\0';
	net_set_hostname(khost);
	return 0;
}

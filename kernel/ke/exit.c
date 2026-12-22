// LikeOS -- exit, exit_group and waitpid.
//
// Copyright (C) 2026 The LikeOS Project

#include <kernel/ke/sched.h>
#include <kernel/ke/syscall.h>
#include <kernel/mm/memory.h>
#include <kernel/ke/timer.h>
#include <kernel/fs/icache.h>
#include <kernel/net/net.h>
#include <kernel/ke/uaccess.h>
#include <kernel/uapi/rusage.h>

// SYS_EXIT - exit task
__attribute__((noreturn)) void sys_exit(uint64_t status)
{
	task_t *cur = sched_current();

	/* Stop for the tracer BEFORE dying, if it asked.
	 *
	 * A thread is the one thing a debugger cannot notice on its own.  Its
	 * creation is announced (PTRACE_EVENT_CLONE); its death was not, and
	 * nothing else reports it either -- a thread is not its tracer's child,
	 * so no waitpid ever names it, and the tracer's thread list only
	 * refreshes when the process next stops.  A program whose threads come
	 * and go therefore showed a list of threads that had been alive at some
	 * point, with the dead ones only disappearing at the next breakpoint or
	 * ^C.
	 *
	 * The stop is here, at the top of _exit, because this is the last point
	 * at which the thread still exists: registers readable, memory mapped,
	 * id valid.  Its exit status travels as the event's value, which is
	 * what PTRACE_GETEVENTMSG returns.  The tracer resumes it with
	 * PTRACE_CONT and it dies below.
	 *
	 * Opt-in like every other event, and this one matters: a tracer that
	 * does not ask must never be stopped for, or a thread would park here
	 * with nobody to release it.  A tracer that dies while it is parked
	 * detaches it, which resumes it (see task_ptrace_detach). */
	if (cur && cur->tracer_pid != 0 &&
	    (cur->ptrace_options & PTRACE_O_TRACEEXIT)) {
		/* Set BEFORE the stop, not after.  The flag is what stops
		 * anything else being reported for this task, and the window it
		 * has to cover starts the moment the tracer can see the event
		 * -- the tracer resumes us from inside task_ptrace_stop, and
		 * from then on we are a thread it has already dropped. */
		cur->ptrace_exiting = 1;
		task_ptrace_stop(cur, SIGTRAP, PTRACE_EVENT_EXIT,
				 (unsigned long)(status & 0xFF));
	}

	if (cur) {
		sched_mark_task_exited(cur, (int)status);
	}
	/* Switch away for good.  sched_schedule() normally never returns for an
     * exited task — it switches to another task (or idle) and this frame is
     * abandoned.  But it CAN return in rare scheduler edge cases (e.g. the
     * idle task was momentarily unselectable on this CPU, so the zombie is
     * left as current_task).  In that case we must NOT park in `cli; hlt`:
     * a CPU halted with interrupts disabled can no longer ack TLB-shootdown
     * IPIs, which permanently wedges every other CPU spinning in
     * smp_tlb_shootdown_sync() — observed as endless
     * "TLB shootdown sync timeout (gen=...)" with this CPU's gen frozen and
     * a diagnostic NMI sampling it stuck at this very loop.
     *
     * Keep interrupts ENABLED and retry: with IRQs on, the TLB-shootdown IPI
     * is serviced (unblocking the rest of the system) and the timer's
     * sched_preempt() evacuates this zombie to the idle task via its own
     * idle fallback, so we are switched off this CPU at the next tick. */
	sched_exit_park();
}

// SYS_WAIT4/SYS_WAITPID - wait for child process
// In a preemptive kernel, this BLOCKS until a child exits (unless WNOHANG)
/* Does child `c' answer this waitpid()'s pid argument?  Under g_wait_lock.
 * A child already claimed by another waiter (reaped) answers nobody. */
static bool wait_pid_matches(const task_t *c, int64_t pid, const task_t *cur)
{
	if (c->reaped)
		return false;
	return wait_sel_matches(pid, c->id, c->pgid, cur->pgid);
}

/* Has child `c' finished, as far as its parent is concerned?  A group
 * leader that exited while its other threads still run is a zombie, but the
 * process is not over: it is reported when the last thread leaves (which is
 * also when the parent is notified). */
static bool wait_child_finished(const task_t *c)
{
	if (!c->has_exited)
		return false;
	if ((!c->group_leader || c->group_leader == c) && c->nr_threads > 0)
		return false;
	return true;
}

#define WAIT_NOHANG 0x1
#define WAIT_STOPPED 0x2 /* WUNTRACED for waitpid */
#define WAIT_EXITED 0x4
#define WAIT_CONTINUED 0x8
#define WAIT_NOWAIT 0x01000000

/* What one wait reports, for waitpid()'s status word and waitid()'s
 * siginfo alike. */
struct wait_res {
	int pid;
	int code; /* CLD_* */
	int info_status; /* exit code or signal */
	uint32_t uid; /* the child's real uid */
	bool uid_unknown; /* a trace stop: looked up afterwards */
	int wstatus; /* the waitpid() status word */
};

/* `res' for finished child `c': listed, or claimed by the caller. */
static void wait_res_exited(struct wait_res *res, const task_t *c)
{
	int csig, ccode;

	/* The process's status: the group's, when it ended as a group
	 * (task_exit_status()). */
	task_exit_status(c, &csig, &ccode);
	res->pid = (int)c->id;
	res->uid = c->cred.uid;
	res->uid_unknown = false;
	if (csig != 0) {
		/* Killed by a signal: WIFSIGNALED, low 7 bits = signal number.
		 * Distinguished from exit(128+N) by the explicit term_sig flag
		 * -- exit_code alone is ambiguous (a program exiting with a
		 * status >= 128, e.g. ssh's 255, is NOT a signal death). */
		res->code = CLD_KILLED;
		res->info_status = csig & 0x7F;
		res->wstatus = csig & 0x7F;
	} else {
		/* Normal exit: exit_code << 8 (WIFEXITED) */
		res->code = CLD_EXITED;
		res->info_status = ccode & 0xFF;
		res->wstatus = (ccode & 0xFF) << 8;
	}
}

static int64_t do_wait(int64_t pid, uint64_t options, struct wait_res *res,
		       uint64_t rusage_ptr)
{
	bool nowait = (options & WAIT_NOWAIT) != 0;

	task_t *cur = sched_current();
	if (!cur)
		return -EFAULT;

	// Check if there are any children at all
	/* Children hang off the thread-group leader: they belong to the process,
	 * so any thread of it may wait for them.  Only the child list is read
	 * through the leader -- everything else here, above all the blocking,
	 * belongs to the thread that actually called. */
	task_t *owner = cur->group_leader ? cur->group_leader : cur;

	/* A tracer waits for its tracees as well as for its children, and a
	 * debugger's tracees are usually neither: it attaches to processes it
	 * did not create.  So "no children" is only ECHILD if there are no
	 * tracees either. */
	if (!owner->first_child && !task_has_tracees(owner, pid))
		return -ECHILD;

	// Loop until we find a reportable child or get interrupted
	while (1) {
		/* Sampled BEFORE the scans below, so that any trace stop
		 * recorded from here on is either found by them or shows up as
		 * a changed counter at the point where sleeping is decided.
		 * Sampling it later would leave the gap it exists to close. */
		uint64_t trace_seq = owner->ptrace_notify_seq;

		task_t *child = NULL; /* zombie to reap */
		bool peeked = false; /* WNOWAIT: `res' filled from a zombie */
		task_t *stopped = NULL; /* WUNTRACED: freshly stopped child */
		task_t *continued = NULL; /* WCONTINUED: freshly continued */
		int matched_any = 0;

		/* One scan of the child list handles every pid form:
		 *   pid > 0   that child only
		 *   pid == -1 any child
		 *   pid == 0  any child in the caller's process group
		 *   pid < -1  any child in process group -pid
		 * (and the waitid() group form, see wait_sel_matches) */
		/* Under g_wait_lock: the list is edited from other CPUs (a
		 * child exiting, a dying ancestor reparenting a whole list into
		 * ours) and walking it unlocked both reads half-spliced links
		 * and can miss the very child we are about to sleep for.  Only
		 * the walk is inside -- the copy_to_user()s below must not run
		 * with a spinlock held. */
		uint64_t scan_flags;

		spin_lock_irqsave(&g_wait_lock, &scan_flags);
		for (task_t *c = owner->first_child; c; c = c->next_sibling) {
			if (!wait_pid_matches(c, pid, cur))
				continue;
			matched_any = 1;
			if ((options & WAIT_EXITED) && wait_child_finished(c)) {
				if (nowait) {
					/* Left for a later wait: everything
					 * reported is read now, while the
					 * lock keeps the child listed. */
					wait_res_exited(res, c);
					peeked = true;
					break;
				}
				/* Claimed here, under the lock: another thread
				 * of this process waiting at the same time
				 * must not report (and queue for freeing) the
				 * same child a second time. */
				c->reaped = true;
				child = c;
				break;
			}
			if ((options & WAIT_STOPPED) && c->jc_stop_signo &&
			    !stopped)
				stopped = c;
			if ((options & WAIT_CONTINUED) && c->jc_continued &&
			    !continued)
				continued = c;
		}
		spin_unlock_irqrestore(&g_wait_lock, scan_flags);
		if (peeked) {
			if (rusage_ptr &&
			    validate_user_ptr(rusage_ptr,
					      sizeof(struct k_rusage_compat))) {
				struct k_rusage_compat ru;

				for (size_t i = 0; i < sizeof(ru); i++)
					((uint8_t *)&ru)[i] = 0;
				copy_to_user((void *)rusage_ptr, &ru,
					     sizeof(ru));
			}
			return res->pid;
		}

		/* Trace stops, before the ECHILD decision: a tracer's tracees
		 * are usually not its children, so `matched_any' says nothing
		 * about them.  Reported ahead of a stopped CHILD because a
		 * traced child produces both kinds of record and the tracer is
		 * the one that has to see the trace stop -- consuming it as a
		 * job-control stop would leave the tracee parked with its
		 * tracer still waiting.
		 *
		 * Taken outside g_wait_lock: this takes the task-list lock, and
		 * nesting the two would invent a lock order nothing else here
		 * uses. */
		/* A wait that leaves what it reports in place has no way to
		 * leave a trace stop in place: those are only reported by
		 * consuming them. */
		if (!nowait) {
			int tstatus = 0;
			int tpid = task_reap_trace_stop(owner, pid, &tstatus);

			if (tpid) {
				res->pid = tpid;
				/* A stop, or the death of a tracee that is not
				 * our child, in the status word's own terms. */
				if ((tstatus & 0x7F) == 0x7F) {
					res->code = CLD_TRAPPED;
					res->info_status = (tstatus >> 8) & 0xFF;
				} else if ((tstatus & 0x7F) == 0) {
					res->code = CLD_EXITED;
					res->info_status = (tstatus >> 8) & 0xFF;
				} else {
					res->code = CLD_KILLED;
					res->info_status = tstatus & 0x7F;
				}
				res->uid = 0;
				res->wstatus = tstatus;
				res->uid_unknown = true;
				return tpid;
			}
		}

		/* Does this caller have TRACEES to wait for?  Sampled here,
		 * outside g_wait_lock, because task_has_tracees() takes the
		 * task-list lock and the two are never nested -- and it is
		 * needed twice: once for the ECHILD decision and once when
		 * deciding to sleep.  Only asked when the child scan found
		 * nothing, which is also the only case where it can change
		 * either answer (a caller with a matching child has a child
		 * list, so it is going to wait either way). */
		bool has_tracees = matched_any ? false :
						 task_has_tracees(owner, pid) != 0;

		if (!matched_any && !has_tracees)
			return -ECHILD;

		/* Job-control events: report without reaping.  A report is
		 * claimed like a zombie, under g_wait_lock and only while the
		 * child is still on the list: it is reported once, to whichever
		 * thread of this process takes it first.  Taken by exchange,
		 * since it is recorded under another lock (the task-list
		 * lock).  When a concurrent waiter took it first, the loop goes
		 * round again. */
		int stop_signo = 0, jc_pid = 0;

		if (!child && (stopped || continued)) {
			bool listed_stopped = false, listed_continued = false;

			spin_lock_irqsave(&g_wait_lock, &scan_flags);
			for (task_t *c = owner->first_child; c;
			     c = c->next_sibling) {
				if (c == stopped)
					listed_stopped = true;
				if (c == continued)
					listed_continued = true;
			}
			if (listed_stopped)
				stop_signo =
					nowait ? __atomic_load_n(
							 &stopped->jc_stop_signo,
							 __ATOMIC_SEQ_CST) :
						 __atomic_exchange_n(
							 &stopped->jc_stop_signo,
							 0, __ATOMIC_SEQ_CST);
			if (!stop_signo)
				stopped = NULL;
			if (stopped || !listed_continued ||
			    !(nowait ? __atomic_load_n(&continued->jc_continued,
						       __ATOMIC_SEQ_CST) :
				       __atomic_exchange_n(
					       &continued->jc_continued, 0,
					       __ATOMIC_SEQ_CST)))
				continued = NULL;
			/* Read while it is still listed: once the lock goes, a
			 * sibling waiter may reap it. */
			if (stopped) {
				jc_pid = stopped->id;
				res->uid = stopped->cred.uid;
			} else if (continued) {
				jc_pid = continued->id;
				res->uid = continued->cred.uid;
			}
			spin_unlock_irqrestore(&g_wait_lock, scan_flags);
			if (!stopped && !continued)
				continue;
		}
		if (!child && stopped) {
			res->pid = jc_pid;
			res->code = CLD_STOPPED;
			res->info_status = stop_signo & 0xFF;
			res->wstatus = ((stop_signo & 0xFF) << 8) | 0x7F;
			return jc_pid;
		}
		if (!child && continued) {
			res->pid = jc_pid;
			res->code = CLD_CONTINUED;
			res->info_status = SIGCONT;
			res->wstatus = 0xFFFF; /* conventional "continued" code */
			return jc_pid;
		}

		if (child) {
			// Found a zombie child - reap it
			wait_res_exited(res, child);

			/* Fill in resource usage from the child's accounting data */
			/* The same struct sys_getrusage reports, and the same
			 * size: this wrote a 56-byte local of its own, which
			 * left the caller's last two fields holding whatever
			 * was in that memory beforehand.  Reporting stale
			 * stack as a context-switch count is its own small
			 * bug; sharing one definition is what stops the two
			 * paths drifting again. */
			/* What the child's process used -- every thread of
			 * it, and the children it waited for in turn -- is
			 * this process's children's time from now on
			 * (RUSAGE_CHILDREN), and what wait4() reports. */
			uint64_t cutime, cstime;

			task_proc_reaped_child(owner, child, &cutime, &cstime);
			if (rusage_ptr &&
			    validate_user_ptr(rusage_ptr,
					      sizeof(struct k_rusage_compat))) {
				struct k_rusage_compat ru;
				for (size_t i = 0; i < sizeof(ru); i++)
					((uint8_t *)&ru)[i] = 0;
				cputime_to_timeval(cutime, &ru.ru_utime_sec,
						   &ru.ru_utime_usec);
				cputime_to_timeval(cstime, &ru.ru_stime_sec,
						   &ru.ru_stime_usec);
				copy_to_user((void *)rusage_ptr, &ru,
					     sizeof(ru));
			}

			int child_pid = child->id;
			/* Heavy destruction (address space, kernel stack, TLB
			 * shootdown, still-running spin) is deferred to the
			 * dead-thread reaper; running it synchronously here
			 * cost 7-9 ms per reaped child. */
			sched_defer_reap(child);
			return child_pid;
		}

		// No zombie child yet
		if (options & WAIT_NOHANG) {
			return 0; // No child exited yet, return immediately
		}

		// Check for pending signal BEFORE blocking - avoids race condition
		if (signal_pending(cur)) {
			return -EINTR;
		}

		/* Block until a child exits or we get a signal.
		 *
		 * The re-check and the transition to BLOCKED happen under
		 * g_wait_lock, which is the same lock a child takes to look at
		 * whether its parent is asleep here.  That is what makes the
		 * decision safe: if a child exits during this window it either
		 * gets the lock first — and we see has_exited below and never
		 * sleep — or it gets it after us, and finds us already BLOCKED
		 * with wait_channel set, so it wakes us.
		 *
		 * Interrupts-off alone (what this used to do) excludes a timer
		 * on THIS cpu and nothing at all on the others, so on SMP the
		 * wake could fall in the gap.  Nothing recovers from that: a
		 * waitpid sleeper arms no timeout, and SIGCHLD's default action
		 * is ignore so it is never left pending — the periodic sweep
		 * that re-wakes blocked tasks has no reason to touch it, and it
		 * sleeps for good.
		 *
		 * Also caught here: a child that vanished entirely (a parent
		 * ignoring SIGCHLD has its children reaped as they exit).  The
		 * list can go empty while we are in this loop, and the scan at
		 * the top of it turns that into the ECHILD it should be. */
		uint64_t irq_flags;
		spin_lock_irqsave(&g_wait_lock, &irq_flags);

		/* The same children the scan above looks at, and only those:
		 * a zombie this call is not asking for (another child, one
		 * outside the requested process group) is no reason to stay
		 * awake.  Counting it sent a waitpid() for one running child
		 * round this loop at full speed for as long as that child ran,
		 * whenever a sibling sat unreaped -- which is every GLib
		 * program between a child's exit and its child watch. */
		bool found_zombie = false, any_match = false;
		task_t *zombie_check = owner->first_child;
		while (zombie_check) {
			if (wait_pid_matches(zombie_check, pid, cur)) {
				any_match = true;
				if (((options & WAIT_EXITED) &&
				     wait_child_finished(zombie_check)) ||
				    ((options & WAIT_STOPPED) &&
				     zombie_check->jc_stop_signo) ||
				    ((options & WAIT_CONTINUED) &&
				     zombie_check->jc_continued)) {
					found_zombie = true;
					break;
				}
			}
			zombie_check = zombie_check->next_sibling;
		}

		/* `any_match': another thread of this process may have
		 * claimed the last child we were waiting for since the scan;
		 * then the top of the loop answers ECHILD rather than this
		 * thread sleeping for a child that is no longer ours. */
		if (found_zombie || (!any_match && !has_tracees)) {
			/* Something to report, or nothing left to wait for:
			 * either way the top of the loop decides, not us.
			 *
			 * `has_tracees' is what keeps a TRACER out of this arm.
			 * A debugger that attached to a process it did not
			 * create has no children at all, so "no child list"
			 * described it perfectly and sent it back round the
			 * loop -- for ever, at full speed, taking the task-list
			 * lock with interrupts off twice per turn.  That is not
			 * a slow debugger, it is a CPU pinned in the kernel
			 * starving every other CPU that wants the same lock.
			 * It has something to wait for; it belongs asleep. */
			spin_unlock_irqrestore(&g_wait_lock, irq_flags);
			continue;
		}

		/* Same re-check for tracees, via the notification counter.
		 *
		 * A trace stop recorded between the scan above and this point
		 * would otherwise be slept through: task_ptrace_stop() records
		 * the event and bumps the counter before waking the tracer, so
		 * a tracer that has not yet marked itself BLOCKED gets a wake
		 * that lands on a task which was not asleep, and nothing
		 * re-sends it.  Comparing the counter catches exactly that
		 * window -- and it is a single field read, so it does not need
		 * the task-list lock inside this one. */
		if (owner->ptrace_notify_seq != trace_seq) {
			spin_unlock_irqrestore(&g_wait_lock, irq_flags);
			continue;
		}

		/* wait_channel before state: a reader that sees BLOCKED must
		 * also see the channel it is blocked on.  (Both stores are
		 * under the lock, so this only matters for the lock-free
		 * glances other wakers take.) */
		cur->wait_channel = cur; // Waiting for our own children
		task_set_blocked(cur);
		spin_unlock_irqrestore(&g_wait_lock, irq_flags);

		sched_schedule();
		// NOTE: Do NOT set cur->state = TASK_READY here!
		// When sched_schedule() returns, the scheduler has already set us
		// to TASK_RUNNING.  Overwriting with TASK_READY causes a race on SMP
		// where sched_wake_expired_sleepers sees READY + !on_rq and enqueues
		// us on another CPU while we're still running → double scheduling.
		cur->wait_channel = 0;

		/* No signal check here: back to the scan first.  A child that
		 * finished while we slept is reported even if a signal arrived
		 * meanwhile -- often the very wake that ended the sleep (the
		 * exit and a timer, say, landing together).  Returning EINTR
		 * straight from the wake handed the caller an interrupted call
		 * with its child already reapable and the status unwritten.
		 * With nothing to report, the check before blocking above
		 * returns EINTR as before. */

		// Check if we were terminated
		if (cur->has_exited) {
			return -EINTR;
		}

		// Loop back to check for zombie children again
	}
}


int64_t sys_waitpid(int64_t pid, uint64_t status_ptr, uint64_t options,
		    uint64_t rusage_ptr)
{
	struct wait_res res = { 0 };
	int64_t r;

	/* The argument is an int: whatever the upper half of the register
	 * holds is not part of it. */
	pid = (int64_t)(int32_t)pid;
	/* waitpid() always reports children that finished; WUNTRACED and
	 * WCONTINUED add the others.  WNOWAIT is waitid()'s alone. */
	r = do_wait(pid,
		    (options & (WAIT_NOHANG | WAIT_STOPPED | WAIT_CONTINUED)) |
			    WAIT_EXITED,
		    &res, rusage_ptr);
	if (r > 0 && status_ptr && validate_user_ptr(status_ptr, sizeof(int)))
		copy_to_user((void *)status_ptr, &res.wstatus, sizeof(int));
	return r;
}

#define P_ALL 0
#define P_PID 1
#define P_PGID 2
#define P_PIDFD 3
/* Accepted and without effect: every child is waited for alike. */
#define WAIT_KIND_FLAGS 0xE0000000U

/* The real uid of task `pid', for a report taken from a record that does
 * not carry it; 0 when it is gone. */
static uint32_t task_uid_of(int pid)
{
	uint64_t fl;
	uint32_t uid = 0;
	task_t *t;

	spin_lock_irqsave(&g_task_list_lock, &fl);
	t = sched_find_task_by_id_locked((uint32_t)pid);
	if (t)
		uid = t->cred.uid;
	spin_unlock_irqrestore(&g_task_list_lock, fl);
	return uid;
}

int64_t sys_waitid(uint64_t idtype, uint64_t id, uint64_t infop,
		   uint64_t options, uint64_t rusage_ptr)
{
	struct wait_res res = { 0 };
	siginfo_t si;
	int64_t pid, r;

	if (options & ~(uint64_t)(WAIT_NOHANG | WAIT_STOPPED | WAIT_EXITED |
				  WAIT_CONTINUED | WAIT_NOWAIT |
				  WAIT_KIND_FLAGS))
		return -EINVAL;
	if (!(options & (WAIT_STOPPED | WAIT_EXITED | WAIT_CONTINUED)))
		return -EINVAL;
	switch (idtype) {
	case P_ALL:
		pid = -1;
		break;
	case P_PID:
		if ((int32_t)id <= 0)
			return -EINVAL;
		pid = (int32_t)id;
		break;
	case P_PGID:
		/* 0: the caller's own process group. */
		if ((int32_t)id < 0)
			return -EINVAL;
		pid = id ? wait_sel_pgid((int32_t)id) : 0;
		break;
	default:
		return -EINVAL; /* P_PIDFD included: there are no pidfds */
	}
	if (infop && !validate_user_ptr(infop, sizeof(si)))
		return -EFAULT;

	r = do_wait(pid, options & ~(uint64_t)WAIT_KIND_FLAGS, &res,
		    rusage_ptr);
	if (r < 0)
		return r;

	for (size_t i = 0; i < sizeof(si); i++)
		((uint8_t *)&si)[i] = 0;
	if (r > 0) {
		si.si_signo = SIGCHLD;
		si.si_code = res.code;
		si.si_pid = res.pid;
		si.si_uid = res.uid_unknown ? task_uid_of(res.pid) : res.uid;
		si.si_status = res.info_status;
	}
	/* WNOHANG with nothing to report: zeroed, si_pid 0 saying so. */
	if (infop && copy_to_user((void *)infop, &si, sizeof(si)) != 0)
		return -EFAULT;
	return 0;
}

// SYS_EXIT_GROUP - terminate all threads in the process
void sys_exit_group(uint64_t status)
{
	task_t *cur = sched_current();
	if (!cur) {
		while (1) {
			__asm__ volatile("hlt");
		}
	}

	task_t *leader = cur->group_leader;
	if (!leader)
		leader = cur;

	/* Same check, and for the same reason, as sched_kill_thread_group():
	 * group_leader is a bare pointer that nothing clears in the surviving
	 * threads, and the group state is written into it below.  A leader
	 * that has already been freed is written into poisoned memory, which
	 * faults non-recoverably with the task-list lock held.  Fall back to
	 * this thread's own group of one. */
	if (leader != cur && !task_ptr_ok(leader)) {
		WARN_ON_ONCE(1);
		kprintf("BUG: pid %d group_leader is unusable (%p) - exiting this thread only\n",
			cur->id, (void *)leader);
		leader = cur;
	}

	/*
	 * Signal every other thread in the group to exit.
	 *
	 * COLLECT under g_task_list_lock, SIGNAL after releasing it.
	 *
	 * The list is maintained by thread_group_remove(), which unlinks a
	 * dying thread under that lock -- and the task_t is freed and poisoned
	 * shortly afterwards.  Walking it unlocked therefore races a thread
	 * exiting on another CPU and follows `thread_group_next' straight into
	 * freed memory: observed as a general protection fault in here with
	 * t == 0xdeadbeefdeadbeef, taking the whole system down.  It went
	 * unnoticed for as long as it did because nothing routed an ordinary
	 * process exit through exit_group; now that _exit() does, every exit
	 * of a threaded program runs this loop.
	 *
	 * Signalling cannot happen under the lock -- sched_signal_task() takes
	 * scheduler locks and may queue a siginfo -- hence the two passes.
	 */
	/* The batch has to hold the WHOLE group.
	 *
	 * A fixed array used to cap it, and the threads past the cap were
	 * dropped with a warning -- nothing ever came back for them.  That
	 * leaves live threads running in a process whose parent has already
	 * been told it finished, still holding its descriptors and its
	 * address space.  Size the batch from the group instead, and fall
	 * back to the on-stack array only when it fits, so the common case
	 * allocates nothing on the exit path. */
	task_t *stack_targets[TASK_GROUP_KILL_MAX];
	task_t **targets = stack_targets;
	int capacity = TASK_GROUP_KILL_MAX;
	int ntargets = 0;
	int overflow = 0;
	uint64_t tg_flags;

	if (leader->nr_threads >= TASK_GROUP_KILL_MAX) {
		/* +2: one for the leader, one for a thread that appeared
		 * between reading the count and taking the lock. */
		int want = leader->nr_threads + 2;
		task_t **big = kalloc((size_t)want * sizeof(task_t *));

		if (big) {
			targets = big;
			capacity = want;
		}
	}

	spin_lock_irqsave(&g_task_list_lock, &tg_flags);
	/* Another thread has already claimed the process to exec, killing
	 * every other thread: this one is among them, and goes alone -- the
	 * process carries on in the new image. */
	if (leader->group_exec_task && leader->group_exec_task != cur &&
	    !leader->group_exiting) {
		spin_unlock_irqrestore(&g_task_list_lock, tg_flags);
		if (targets != stack_targets)
			kfree(targets);
		sched_mark_task_exited(cur, (int)status);
		sched_exit_park();
	}
	/* Mark the group as exiting -- which also stops new threads being
	 * added to it -- unless something else got there first: then that
	 * is the status the process ends with. */
	if (!leader->group_exiting) {
		leader->group_exit_code = (int)status;
		leader->group_term_sig = 0;
		__atomic_store_n(&leader->group_exiting, true,
				 __ATOMIC_SEQ_CST);
	}
	{
		/* From this thread, not from the leader: a leader that has
		 * already exited is out of the ring, and a walk from it would
		 * find nobody. */
		task_t *t = cur;
		int guard = 0;

		do {
			if (t != cur && !t->has_exited) {
				/* Pinned while the task-list lock still proves
				 * the pointer names a live task -- see
				 * sched_task_pin().  One that refuses the pin
				 * is already being destroyed and needs no
				 * signal. */
				if (ntargets < capacity) {
					if (sched_task_pin(t))
						targets[ntargets++] = t;
				} else {
					overflow++;
				}
			}
			t = t->thread_group_next;
			/* Same guard as sched_kill_thread_group: a broken ring
			 * followed with this lock held and interrupts off
			 * wedges the processor rather than the process. */
			if (!task_ptr_ok(t) ||
			    ++guard > capacity + TASK_GROUP_KILL_MAX) {
				WARN_ON_ONCE(1);
				kprintf("BUG: thread group ring of tgid %d broken at %p (guard %d)\n",
					leader->id, (void *)t, guard);
				break;
			}
		} while (t != cur);
	}
	spin_unlock_irqrestore(&g_task_list_lock, tg_flags);

	/* Only reachable if the group grew past the count we sized against,
	 * which group_exiting is supposed to prevent. */
	WARN_ON(overflow != 0);

	/* These pointers were collected under g_task_list_lock and are used
	 * after it is dropped, which is the only way they can be used at all
	 * -- sched_signal_task takes locks of its own.  A sibling reaped in
	 * that window used to leave a freed task_t here, and signal_send()
	 * walked straight into it: the crash was a `lock cmpxchg' on
	 * 0xfeedfacefeedfad6 -- the page-poison pattern plus the offset of the
	 * lock inside the signalfd wait queue it read out of dead memory.  A
	 * general protection fault in the kernel, so the machine rather than
	 * the process.
	 *
	 * A task_ptr_ok() test immediately before the call, which is what
	 * stood here, cannot fix that: it is a check, and the task can still
	 * be freed between it and the dereference inside signal_send().  Each
	 * target now carries a PIN taken during the collection above, so the
	 * task_t cannot be freed until the matching unpin below. */
	for (int i = 0; i < ntargets; i++) {
		sched_signal_task(targets[i], SIGKILL);
		sched_task_unpin(targets[i]);
	}

	if (targets != stack_targets)
		kfree(targets);

	// Now exit ourselves
	sched_mark_task_exited(cur, (int)status);

	/* Same hardened park as sys_exit: sched_schedule() can return in the
	 * rare zombie edge case, and a bare `hlt` here (without STI and without
	 * retrying the switch) parks the CPU for a full timer tick per exit —
	 * and with IRQs off would wedge TLB shootdowns (see sys_exit). */
	sched_exit_park();
}

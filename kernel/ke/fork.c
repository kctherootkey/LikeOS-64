// LikeOS -- fork, clone and vfork.
//
// Copyright (C) 2026 The LikeOS Project

#include <kernel/ke/task_path.h>
#include <kernel/ke/sched.h>
#include <kernel/ke/timer.h>
#include <kernel/ke/syscall.h>
#include <kernel/mm/memory.h>
#include <kernel/mm/regions.h>
#include <kernel/mm/rwsem.h>
#include <kernel/uapi/bug.h>
#include <kernel/fs/icache.h>
#include <kernel/dev/rand/random.h>
#include <kernel/ke/uaccess.h>
#include <kernel/fs/file.h>

// DEPRECATED: These global externs are no longer used directly.
// Syscall context is now stored per-CPU in percpu_t and copied to task->syscall_*.
// Kept for backward compatibility but should not be referenced in new code.
extern uint64_t syscall_saved_user_rip;
extern uint64_t syscall_saved_user_rsp;
extern uint64_t syscall_saved_user_rflags;
extern uint64_t syscall_saved_user_rbp;
extern uint64_t syscall_saved_user_rbx;
extern uint64_t syscall_saved_user_r12;
extern uint64_t syscall_saved_user_r13;
extern uint64_t syscall_saved_user_r14;
extern uint64_t syscall_saved_user_r15;

// External: user_mode_iret_trampoline from syscall.asm
extern void user_mode_iret_trampoline(void);
extern void fork_child_return(void);

// SYS_FORK - fork current process
int64_t sys_fork(void)
{
	task_t *cur = sched_current();
	if (!cur || cur->privilege != TASK_USER) {
		return -1;
	}

	// Use task-local copies of user context, not globals!
	// Globals can be overwritten if preemption switches to another task.
	uint64_t user_rip = cur->syscall_rip; // Where to resume execution
	uint64_t user_rsp = cur->syscall_rsp; // User stack pointer
	uint64_t user_rflags = cur->syscall_rflags; // Saved RFLAGS

	// Create child with cloned address space and file descriptors
	task_t *child = sched_fork_current();
	if (!child) {
		return -1; // Fork failed
	}

	// Set up child's kernel stack to return to userspace
	// When the child is scheduled, it will resume at user_rip with fork() returning 0
	//
	// Stack layout (from top to bottom):
	// 1. Saved user callee-saved registers (RBP, RBX, R12-R15)
	// 2. IRET frame: SS, RSP, RFLAGS, CS, RIP (to return to userspace)
	// 3. RAX value (0 for child's fork return value)
	// 4. Saved callee-saved registers for ctx_switch_asm (r15-rbp)
	// 5. Return address (fork_child_return trampoline)

	uint64_t *k_sp = (uint64_t *)child->kernel_stack_top;
	k_sp = (uint64_t *)((uint64_t)k_sp & ~0xFUL); // Align to 16 bytes

	// Push user callee-saved registers (fork_child_return will restore these)
	// IMPORTANT: Use task-local copies (cur->syscall_*) not globals!
	// Globals can be overwritten by preemption switching to another task.
	*(--k_sp) = cur->syscall_r15;
	*(--k_sp) = cur->syscall_r14;
	*(--k_sp) = cur->syscall_r13;
	*(--k_sp) = cur->syscall_r12;
	*(--k_sp) = cur->syscall_rbx;
	*(--k_sp) = cur->syscall_rbp;

	// Push IRET frame (used by fork_child_return to return to userspace)
	*(--k_sp) = 0x1B; // SS: user data segment
	*(--k_sp) = user_rsp; // User stack pointer
	*(--k_sp) = user_rflags | 0x200; // RFLAGS with interrupts enabled
	*(--k_sp) = 0x23; // CS: user code segment
	*(--k_sp) = user_rip; // Resume at parent's fork() call site

	// Push fork return value for child (0)
	*(--k_sp) = 0; // RAX = 0 (child sees fork() return 0)

	// Push callee-saved registers (ctx_switch_asm will restore these)
	*(--k_sp) = (uint64_t)
		fork_child_return; // Return address: sets RAX=0 and does IRET
	// RFLAGS restored by ctx_switch_asm's popfq.  IF set, matching the state a
	// fresh child used to inherit from the switching path's sti (sched_schedule
	// / sched_run_ready both sti *before* ctx_switch_asm).  fork_child_return
	// only requires that sched_after_fork_child run before its iretq, not that
	// interrupts be off.
	*(--k_sp) = 0x202; // RFLAGS (kernel): reserved bit 1 + IF
	*(--k_sp) = 0; // RBP (kernel)
	*(--k_sp) = 0; // RBX (kernel)
	*(--k_sp) = 0; // R12 (kernel)
	*(--k_sp) = 0; // R13 (kernel)
	*(--k_sp) = 0; // R14 (kernel)
	*(--k_sp) = 0; // R15 (kernel)

	child->sp = k_sp;

	// CRITICAL: Save child PID BEFORE enqueueing!
	// On SMP, another CPU might run the child, it exits, and dead_thread_reap
	// frees it before we return from sched_enqueue_ready. Accessing child->id
	// after enqueue would be use-after-free.
	int32_t child_pid = child->id;

	/* Hand the child to the same tracer, if it asked for that.
	 *
	 * Done BEFORE the child is made runnable, so it cannot reach user code
	 * untraced -- the whole point of following a fork is to be attached
	 * before the child's first instruction, and a child that gets a head
	 * start is a child whose early breakpoints are missed.  The child stops
	 * itself at the next opportunity, in its own context.
	 *
	 * The tracer is recorded as the process, matching every other place a
	 * tracer is named (see ptrace_lock_tracee). */
	bool follow_child = (cur->tracer_pid != 0 &&
			     (cur->ptrace_options & PTRACE_O_TRACEFORK));

	if (follow_child) {
		child->tracer_pid = cur->tracer_pid;
		child->tracer_incarnation = cur->tracer_incarnation;
		child->ptrace_options = cur->ptrace_options;

		/* Parked instead of enqueued, so it cannot reach user code
		 * before the tracer has seen it.  Following a fork exists to
		 * let a debugger attach to the child BEFORE its first
		 * instruction; a child given a head start is a child whose
		 * early breakpoints are missed.  PTRACE_CONT on it is what
		 * releases it, and that enqueues. */
		task_ptrace_stop(child, SIGTRAP, PTRACE_EVENT_FORK, 0);
	} else {
		sched_enqueue_ready(child);
	}

	// Set need_resched so the parent yields at the next opportunity,
	// giving the new child process a chance to start promptly.
	cur->need_resched = 1;

	/* And tell the tracer about the parent's side of the fork, carrying the
	 * new pid for PTRACE_GETEVENTMSG -- otherwise a tracer has no way to
	 * learn which process the child stop it is about to see belongs to.
	 * `child' is deliberately not touched here: it may already have been
	 * reaped, so only the saved pid is used. */
	if (follow_child)
		task_ptrace_stop(cur, SIGTRAP, PTRACE_EVENT_FORK,
				 (unsigned long)child_pid);

	// Parent returns child's PID (saved before enqueue to avoid use-after-free)
	return child_pid;
}

// ============================================================================
// SMP/THREADING SYSCALLS - FULL IMPLEMENTATION
// ============================================================================

// Clone flags (conventional Unix ABI values)
#define CLONE_VM 0x00000100 // Share memory space
#define CLONE_FS 0x00000200 // Share filesystem info
#define CLONE_FILES 0x00000400 // Share file descriptors
#define CLONE_SIGHAND 0x00000800 // Share signal handlers
#define CLONE_PTRACE 0x00002000 // Allow tracing child
#define CLONE_VFORK 0x00004000 // vfork() semantics
#define CLONE_PARENT 0x00008000 // Same parent as cloner
#define CLONE_THREAD 0x00010000 // Same thread group
#define CLONE_NEWNS 0x00020000 // New mount namespace
#define CLONE_SYSVSEM 0x00040000 // Share SysV semaphore undo
#define CLONE_SETTLS 0x00080000 // Set TLS
#define CLONE_PARENT_SETTID 0x00100000 // Set parent's TID
#define CLONE_CHILD_CLEARTID 0x00200000 // Clear child's TID on exit
#define CLONE_DETACHED 0x00400000 // Unused
#define CLONE_UNTRACED 0x00800000 // Cannot force trace
#define CLONE_CHILD_SETTID 0x01000000 // Set child's TID
#define CLONE_STOPPED 0x02000000 // Start in TASK_STOPPED
#define CLONE_NEWUTS 0x04000000 // New UTS namespace
#define CLONE_NEWIPC 0x08000000 // New IPC namespace
#define CLONE_NEWCGROUP 0x02000000 // New cgroup namespace
#define CLONE_NEWUSER 0x10000000 // New user namespace
#define CLONE_NEWPID 0x20000000 // New PID namespace
#define CLONE_NEWNET 0x40000000 // New network namespace
/* Every namespace clone() can ask for.  (CLONE_NEWTIME shares its bit with
 * the exit signal in clone()'s flags and is only reachable through
 * unshare(), which refuses it as well.) */
#define CLONE_NEW_ANY                                                       \
	(CLONE_NEWNS | CLONE_NEWCGROUP | CLONE_NEWUTS | CLONE_NEWIPC |      \
	 CLONE_NEWUSER | CLONE_NEWPID | CLONE_NEWNET)

// Forward declare from sched.c
extern void thread_group_init(task_t *leader);
extern mm_struct_t *mm_struct_create(uint64_t *pml4);
extern void mm_struct_get(mm_struct_t *mm);
extern files_struct_t *files_struct_create(void);
extern void files_struct_get(files_struct_t *files);
extern sighand_struct_t *sighand_struct_create(void);
extern void sighand_struct_get(sighand_struct_t *sighand);
extern void task_set_fs_base(task_t *task, uint64_t base);

// PID allocator (from sched.c)
extern int g_next_id;
extern spinlock_t g_task_list_lock;

/* ============================================================================
 * vfork
 *
 * A CLONE_VM child that is not a thread borrows the caller's address space,
 * bookkeeping included (task_mm_owner() routes it to the lender's leader),
 * and the calling thread is parked until the child execs or exits.  That is
 * all vfork ever promised, and it is what makes it cheap: no page table is
 * walked, no page is marked copy-on-write, no invalidation is broadcast --
 * the whole of which a fork of a large threaded program pays for, only to
 * throw the copy away at exec a few microseconds later.
 *
 * Nothing the parked thread could do meanwhile would be safe, so the park is
 * interruptible by nothing but its own death: a SIGKILL -- a fatal signal to
 * its process, or an exec in another of its threads -- ends the wait at once
 * and the thread exits without running user code again, while the child
 * keeps the address space and its bookkeeping for as long as it uses them
 * (see "The borrowed bookkeeping" below).  Any other signal waits for the
 * child and is acted on on the way out to user mode like in any other
 * syscall.
 *
 * The child lets go in vfork_release(), from three places: exec's point of no
 * return (after the CPU has switched to the new tables), exit_mm_self() (after
 * it has switched to the kernel's), and sched_remove_task() as a backstop for
 * an exit that never ran the former.  All three are the child's own context or
 * a reaper acting after it has stopped running -- never while it might still
 * be executing on the borrowed tables.
 * ========================================================================== */

static spinlock_t g_vfork_lock = SPINLOCK_INIT("vfork");

/* The test and the transition to BLOCKED are one step under g_vfork_lock,
 * which is the lock the child raises the flag under, so a wake cannot fall
 * between them -- the pattern mm_rwsem_park() uses. */
static void vfork_wait(task_t *cur, bool have_slot, uint64_t slot)
{
	bool killed = false;

	for (;;) {
		uint64_t fl;

		spin_lock_irqsave(&g_vfork_lock, &fl);
		if (cur->vfork_done) {
			cur->vfork_done = 0;
			spin_unlock_irqrestore(&g_vfork_lock, fl);
			break;
		}
		/* Killable, and only that: a thread that is to die goes now
		 * -- the child keeps the address space, and its bookkeeping,
		 * for as long as it borrows them (vfork_borrow_end()) -- while
		 * any other signal waits for the child.  (Its SIGKILL is
		 * acted on on the way out.) */
		if (sigismember_k(&cur->signals.pending, SIGKILL)) {
			spin_unlock_irqrestore(&g_vfork_lock, fl);
			killed = true;
			break;
		}
		cur->wait_channel = (void *)&cur->vfork_done;
		task_set_blocked(cur);
		spin_unlock_irqrestore(&g_vfork_lock, fl);
		sched_schedule();
	}
	/* A wake by signal leaves the channel set (only a channel wake clears
	 * it); do not carry it into the next thing this thread blocks on. */
	cur->wait_channel = NULL;

	/* Leaving early, the child may still be running on this thread's
	 * stack: nothing of it is touched (and nothing of this thread runs in
	 * user mode again). */
	if (killed)
		return;

	/* A vfork() child returns from the very call that made it, into the
	 * frame it shares with the caller, and the first call it makes after
	 * that reuses the stack slot holding vfork's own return address.  Put
	 * back what was there when this thread entered the kernel, so its own
	 * return lands where it came from.  (glibc keeps the address in a
	 * caller-saved register across the syscall instead; that needs the
	 * child to inherit such a register, which fork_child_return does not
	 * do.)  A caller with a stack frame of its own gets the same eight
	 * bytes it had -- the child could not have used that frame validly
	 * anyway. */
	if (have_slot)
		(void)copy_to_user((void *)cur->syscall_rsp, &slot,
				   sizeof(slot));
}

void vfork_release(task_t *child)
{
	uint64_t fl, fl2;
	uint32_t pid;
	uint64_t inc;
	task_t *parent = NULL;

	if (!child)
		return;
	/* Not a vfork child, or already released.  Unlocked read: only the
	 * child itself, or the reaper after it, ever writes these.  (The
	 * bookkeeping route is not this: it lasts as long as the child's
	 * process uses the space -- vfork_borrow_end().) */
	if (!child->vfork_parent_id)
		return;

	spin_lock_irqsave(&g_vfork_lock, &fl);
	pid = child->vfork_parent_id;
	inc = child->vfork_parent_incarnation;
	child->vfork_parent_id = 0;
	child->vfork_parent_incarnation = 0;
	spin_unlock_irqrestore(&g_vfork_lock, fl);
	if (!pid)
		return;

	/* The parent is looked up, not dereferenced from a saved pointer: it
	 * is parked and cannot go away, but an id plus incarnation costs
	 * nothing and can never follow a stale pointer.  The flag goes up
	 * under g_vfork_lock, inside the task-list lock (that order is the
	 * only one anybody uses); the wake goes outside both, because
	 * sched_wake_channel() takes the task-list lock itself.  The address
	 * handed to it is only ever compared, never dereferenced. */
	spin_lock_irqsave(&g_task_list_lock, &fl);
	parent = sched_find_task_by_id_locked(pid);
	if (parent && parent->incarnation == inc) {
		spin_lock_irqsave(&g_vfork_lock, &fl2);
		parent->vfork_done = 1;
		spin_unlock_irqrestore(&g_vfork_lock, fl2);
	} else {
		parent = NULL;
	}
	spin_unlock_irqrestore(&g_task_list_lock, fl);

	if (parent)
		sched_wake_channel((void *)&parent->vfork_done);
}

/* ============================================================================
 * The borrowed bookkeeping
 *
 * A vfork child runs on its lender's address space for as long as its process
 * uses it -- until it execs, or until the last of its threads is gone -- and
 * the lender's thread that called vfork may be gone long before: killed by a
 * fatal signal (the whole lender process ends), or by an exec in another of
 * its threads.  So the space and its bookkeeping are counted, not assumed:
 *
 *  - Every borrower is counted on the owner it is routed to
 *    (vfork_borrowers, under g_vfork_lock), and pins that owner's task_t
 *    until its own task_t is freed (vfork_hold): a lock taken through the
 *    route must always find the owner alive, even one read just before the
 *    route was cut.
 *
 *  - An owner whose process ends while it has borrowers keeps the address
 *    space (exit_mm_self()) and leaves the release of its region records --
 *    shared mappings written back, files closed -- to the last borrower
 *    (vfork_release_owed).
 *
 *  - An owner that execs while it has borrowers moves the old image's
 *    bookkeeping to a husk: a copy of its record that is never run or
 *    listed, carries the old tables (and a reference on them) for the
 *    borrowers, and is freed by the last of them (vfork_lender_exec()).  An
 *    exec by another thread of the owner's process leaves the bookkeeping
 *    where it is instead -- on the old leader, which does not run again
 *    either (dethread_take_leader()).
 *
 * Lock order: the owner's mmap_lock, then g_task_list_lock, then
 * g_vfork_lock; g_dead_thread_lock (pins) is never taken inside g_vfork_lock.
 * ========================================================================== */

/* Caller holds g_task_list_lock (vfork_lender_exec() moves routes under it). */
void vfork_borrow_begin(task_t *child, task_t *cur)
{
	task_t *owner;
	uint64_t fl;

	spin_lock_irqsave(&g_vfork_lock, &fl);
	owner = task_mm_owner(cur);
	child->vfork_mm_owner = owner;
	child->vfork_hold = NULL;
	child->vfork_husk_hold = NULL;
	owner->vfork_borrowers++;
	if (owner->vfork_husk) {
		/* A borrower borrowing on: the husk is all its route ever
		 * names. */
		__atomic_add_fetch(&owner->pin_count, 1, __ATOMIC_SEQ_CST);
		child->vfork_husk_hold = owner;
	}
	spin_unlock_irqrestore(&g_vfork_lock, fl);

	/* Cannot be condemned: `cur' is its thread, or a borrower pinning
	 * it. */
	if (!owner->vfork_husk) {
		if (sched_task_pin(owner))
			child->vfork_hold = owner;
		else
			WARN_ON_ONCE(1);
	}
}

/* A husk's references on the old image's address space, dropped by the last
 * borrower: nothing runs on it any more. */
static void vfork_husk_drop_mm(task_t *h)
{
	mm_struct_t *mm;
	uint64_t *pml4;
	uint64_t fl;

	spin_lock_irqsave(&g_task_list_lock, &fl);
	mm = h->mm;
	pml4 = h->pml4;
	h->mm = NULL;
	h->pml4 = NULL;
	spin_unlock_irqrestore(&g_task_list_lock, fl);
	if (mm) {
		uint64_t *shared = mm->pml4;

		mm_struct_put(mm);
		if (pml4 && pml4 != shared)
			mm_destroy_address_space(pml4);
	} else if (pml4) {
		mm_destroy_address_space(pml4);
	}
}

static void vfork_husk_free(task_t *h)
{
	/* Normally gone with the last borrower already. */
	vfork_husk_drop_mm(h);
	/* What the records still hold, if the release was never done. */
	mm_regions_free(h);
	h->alive_magic = TASK_MAGIC_DEAD;
	kfree(h);
}

void vfork_borrow_end(task_t *t, uint64_t *pml4)
{
	if (!t)
		return;
	for (;;) {
		task_t *owner;
		bool last = false, release = false, locked = false;
		uint64_t fl;

		spin_lock_irqsave(&g_vfork_lock, &fl);
		owner = t->vfork_mm_owner;
		if (!owner) {
			spin_unlock_irqrestore(&g_vfork_lock, fl);
			return;
		}
		/* The common case -- a spawned child's exec, or its exit, while
		 * the lender lives on -- leaves the owner's records where they
		 * are: a reader still in them through the route reads records
		 * that stay valid, and the next one finds the route gone
		 * (mm_owner_lock() looks again under the lock).  So the route is
		 * cut in this one step, without the owner's lock: taken for
		 * writing, it held up every fault of the lender's other threads
		 * behind its slowest reader, and the lender's spawning thread
		 * with them.  Decided under g_vfork_lock, which the husk move
		 * and the release mark are made under. */
		if (!owner->vfork_husk &&
		    !(owner->vfork_borrowers == 1 && owner->vfork_release_owed)) {
			t->vfork_mm_owner = NULL;
			if (owner->vfork_borrowers > 0 &&
			    --owner->vfork_borrowers == 0)
				last = true;
			spin_unlock_irqrestore(&g_vfork_lock, fl);
			if (last)
				exit_mm_drop_deferred(owner);
			return;
		}
		spin_unlock_irqrestore(&g_vfork_lock, fl);

		/* Otherwise the records are released or the husk goes: cut
		 * under the owner's lock, so that a reader that took it through
		 * the route is out of the records first; the reader that takes
		 * it next finds the route moved and follows it.  The owner is
		 * alive: this task pins it, or holds the husk.  Only the
		 * reaper's backstop (sched_remove_task()) can come here unable
		 * to sleep, and nothing runs on the space then. */
		if (!irqs_disabled()) {
			mm_write_lock(&owner->mmap_lock);
			locked = true;
		}
		spin_lock_irqsave(&g_vfork_lock, &fl);
		if (t->vfork_mm_owner != owner) {
			/* Moved to a husk meanwhile: cut that route. */
			spin_unlock_irqrestore(&g_vfork_lock, fl);
			if (locked)
				mm_write_unlock(&owner->mmap_lock);
			continue;
		}
		t->vfork_mm_owner = NULL;
		if (owner->vfork_borrowers > 0 &&
		    --owner->vfork_borrowers == 0) {
			last = true;
			release = owner->vfork_release_owed;
			owner->vfork_release_owed = false;
		}
		spin_unlock_irqrestore(&g_vfork_lock, fl);
		if (locked)
			mm_write_unlock(&owner->mmap_lock);

		/* The lender went (or exec'd) first and left its records'
		 * release to the last borrower: from the tables the caller
		 * still holds. */
		if (release)
			task_mm_regions_release_exit(t, owner, pml4);
		if (last) {
			if (owner->vfork_husk)
				vfork_husk_drop_mm(owner);
			else
				exit_mm_drop_deferred(owner);
		}
		return;
	}
}

void vfork_hold_drop(task_t *t)
{
	task_t *o, *h;

	if (!t)
		return;
	o = t->vfork_hold;
	h = t->vfork_husk_hold;
	t->vfork_hold = NULL;
	t->vfork_husk_hold = NULL;
	if (h && __atomic_sub_fetch(&h->pin_count, 1, __ATOMIC_SEQ_CST) == 0)
		vfork_husk_free(h);
	if (o)
		sched_task_unpin(o);
}

bool vfork_owner_owes_release(task_t *owner)
{
	uint64_t fl;
	bool owed;

	spin_lock_irqsave(&g_vfork_lock, &fl);
	owed = owner->vfork_borrowers > 0;
	if (owed)
		owner->vfork_release_owed = true;
	spin_unlock_irqrestore(&g_vfork_lock, fl);
	return owed;
}

bool vfork_owner_borrowed(task_t *owner)
{
	uint64_t fl;
	bool b;

	spin_lock_irqsave(&g_vfork_lock, &fl);
	b = owner->vfork_borrowers > 0;
	spin_unlock_irqrestore(&g_vfork_lock, fl);
	return b;
}

/* An exec by a thread of a vfork child's process: the borrowing is the
 * process's, and the caller becomes the process.  Caller holds
 * g_task_list_lock.  `to' gets the route (the count is the process's, not
 * moved) and holds of its own on what `from' holds -- `from' keeps its own
 * until it is freed; vfork_route_cut() then takes the route off `from'. */
void vfork_route_share_locked(task_t *from, task_t *to)
{
	task_t *o, *h;
	uint64_t fl;

	spin_lock_irqsave(&g_vfork_lock, &fl);
	if (!from->vfork_mm_owner || to->vfork_mm_owner) {
		spin_unlock_irqrestore(&g_vfork_lock, fl);
		return;
	}
	to->vfork_mm_owner = from->vfork_mm_owner;
	o = from->vfork_hold;
	h = from->vfork_husk_hold;
	if (h) {
		__atomic_add_fetch(&h->pin_count, 1, __ATOMIC_SEQ_CST);
		to->vfork_husk_hold = h;
	}
	spin_unlock_irqrestore(&g_vfork_lock, fl);
	/* `from' pins it: cannot be condemned. */
	if (o && sched_task_pin(o))
		to->vfork_hold = o;
}

void vfork_route_cut(task_t *from)
{
	uint64_t fl;

	spin_lock_irqsave(&g_vfork_lock, &fl);
	from->vfork_mm_owner = NULL;
	spin_unlock_irqrestore(&g_vfork_lock, fl);
}

/* An exec of a lender (the process's only thread by now) with borrowers: the
 * old image's records, break and tables go on to a husk for them, and the
 * caller starts from an empty table.  Before the caller gives up its address
 * space (elf_exec_replace_file()); -ENOMEM if the husk cannot be made. */
int vfork_lender_exec(task_t *cur)
{
	task_t *h;
	mmap_region_t *tbl;
	uint32_t cap;
	int routed;
	uint64_t fl, vfl;

	if (!cur || cur->group_leader != cur ||
	    !__atomic_load_n(&cur->vfork_borrowers, __ATOMIC_SEQ_CST))
		return 0;

	h = (task_t *)kalloc(sizeof(task_t));
	if (!h)
		return -ENOMEM;
	/* The caller's new, empty table, made here where it may sleep. */
	if (!mm_regions_init(h)) {
		kfree(h);
		return -ENOMEM;
	}
	tbl = h->mmap_regions;
	cap = h->mmap_capacity;

	mm_write_lock(&cur->mmap_lock);
	spin_lock_irqsave(&g_task_list_lock, &fl);
	spin_lock_irqsave(&g_vfork_lock, &vfl);
	/* Every counted borrower is listed: publication and the count are one
	 * step under the task-list lock, and so is the end of a reaped one
	 * (sched_remove_task()). */
	routed = 0;
	for (task_t *t = sched_task_list_first_locked(); t; t = t->next)
		if (t->vfork_mm_owner == cur)
			routed++;
	WARN_ON(routed != cur->vfork_borrowers);
	if (routed == 0 || !cur->mm) {
		/* Gone meanwhile (or, never seen, no shared record). */
		WARN_ON(routed && !cur->mm);
		spin_unlock_irqrestore(&g_vfork_lock, vfl);
		spin_unlock_irqrestore(&g_task_list_lock, fl);
		mm_write_unlock(&cur->mmap_lock);
		kfree(tbl);
		kfree(h);
		return 0;
	}

	mm_memcpy(h, cur, sizeof(task_t));
	/* Ready to be locked before any route can name it. */
	mm_rwsem_init(&h->mmap_lock, "mmap_lock");
	h->mm_rdepth = 0;
	h->mm_close_later = NULL;
	h->vfork_husk = true;
	h->group_leader = h;
	h->thread_group_next = h;
	h->thread_group_prev = h;
	h->nr_threads = 0;
	h->vfork_mm_owner = NULL;
	h->vfork_hold = NULL;
	h->vfork_husk_hold = NULL;
	h->vfork_parent_id = 0;
	h->vfork_release_owed = true;
	h->pin_count = 0;
	h->files = NULL;
	/* The descriptor chunks are the caller's: the husk owns none. */
	for (int i = 0; i < TASK_FD_CHUNKS; i++)
		h->fd_ext[i] = NULL;
	h->sighand = NULL;
	h->fs = NULL;
	/* The old tables, held for the borrowers (their own references are
	 * theirs to drop). */
	mm_struct_get(cur->mm);
	h->mm = cur->mm;
	h->pml4 = cur->mm->pml4;

	h->vfork_borrowers = routed;
	for (task_t *t = sched_task_list_first_locked(); t; t = t->next) {
		if (t->vfork_mm_owner != cur)
			continue;
		t->vfork_mm_owner = h;
		/* Moved once only: a husk never execs.  Every routed task
		 * holds the husk, so the last of them frees it. */
		WARN_ON_ONCE(t->vfork_husk_hold);
		h->pin_count++;
		if (t->vfork_husk_hold)
			__atomic_sub_fetch(&t->vfork_husk_hold->pin_count, 1,
					   __ATOMIC_SEQ_CST);
		t->vfork_husk_hold = h;
	}

	cur->vfork_borrowers = 0;
	cur->vfork_release_owed = false;
	cur->mmap_regions = tbl;
	cur->mmap_capacity = cap;
	mm_regions_reset(cur);
	/* Past anything a reader noted (see dethread_take_leader()). */
	__atomic_add_fetch(&cur->exec_gen, 1, __ATOMIC_SEQ_CST);
	spin_unlock_irqrestore(&g_vfork_lock, vfl);
	spin_unlock_irqrestore(&g_task_list_lock, fl);
	mm_write_unlock(&cur->mmap_lock);
	return 0;
}

// SYS_CLONE - create a new thread or process
// Full implementation with all CLONE_* flags
/* Give back the descriptors a clone child was given: its share of the creator's
 * table, or its own copies. */
static void clone_drop_files(task_t *child, bool share_files)
{
	if (share_files && child->files) {
		files_struct_put(child->files);
		child->files = NULL;
	} else if (!share_files) {
		fd_ext_release(child->fd_ext);
		for (int i = 0; i < TASK_FDS_INLINE; i++) {
			vfs_file_t *e = child->fd_table[i];

			child->fd_table[i] = NULL;
			if (e)
				fd_release_entry(e);
		}
	}
}

static void clone_unwind_unlisted(task_t *child, bool share_files);

/* Undo a child that failed while its shared records were being set up, before
 * it holds anything but its address space, its region table, its kernel
 * stack and -- possibly -- its descriptors. */
static void clone_unwind_early(task_t *child, bool share_vm, bool share_files)
{
	/* A fork child's own copy of the address space (a sharer's is a
	 * reference on the creator's mm, which the unwind below drops). */
	if (!share_vm && child->pml4) {
		mm_destroy_address_space(child->pml4);
		child->pml4 = NULL;
	}
	child->sighand = NULL; /* the creator's, copied: never taken */
	clone_unwind_unlisted(child, share_files);
}

/* Undo a CLONE_THREAD child that was fully built but never published (no task
 * list, no ring, never run): everything it holds is a reference of its own. */
static void clone_unwind_unlisted(task_t *child, bool share_files)
{
	clone_drop_files(child, share_files);
	if (child->sighand) {
		sighand_struct_put(child->sighand);
		child->sighand = NULL;
	}
	if (child->mm) {
		/* Never the last reference: the creator holds its own. */
		mm_struct_put(child->mm);
		child->mm = NULL;
		child->pml4 = NULL;
	}
	task_paths_release(child);
	mm_regions_free(child);
	mm_free_guarded_kstack(child->kernel_stack_base, KERNEL_STACK_SIZE);
	kfree(child);
}

int64_t sys_clone(uint64_t flags, uint64_t child_stack,
		  uint64_t parent_tidptr, uint64_t child_tidptr,
		  uint64_t tls)
{
	task_t *cur = sched_current();
	if (!cur || cur->privilege != TASK_USER) {
		return -EPERM;
	}

	/* There are no namespaces.  A caller asking for one is refused
	 * rather than handed a child that shares everything while believing
	 * it is isolated (a sandbox that thinks it is in effect). */
	if (flags & CLONE_NEW_ANY)
		return -EINVAL;

	// Validate flag combinations
	// CLONE_THREAD requires CLONE_SIGHAND which requires CLONE_VM
	if ((flags & CLONE_THREAD) && !(flags & CLONE_SIGHAND)) {
		return -EINVAL;
	}
	if ((flags & CLONE_SIGHAND) && !(flags & CLONE_VM)) {
		return -EINVAL;
	}
	/* CLONE_VM without CLONE_THREAD is vfork or nothing.  A separate
	 * process sharing an address space for good would have nobody to own
	 * the bookkeeping once the lender exits; a vfork child borrows it only
	 * for as long as the lender is parked in here. */
	if ((flags & CLONE_VM) && !(flags & CLONE_THREAD) &&
	    !(flags & CLONE_VFORK)) {
		return -EINVAL;
	}

	// Extract flag meanings
	bool share_vm = (flags & CLONE_VM) != 0;
	bool share_files = (flags & CLONE_FILES) != 0;
	bool share_sighand = (flags & CLONE_SIGHAND) != 0;
	/* One working directory, root and umask for both (every thread
	 * pthread_create() makes); without it the child gets a copy. */
	bool share_fs = (flags & CLONE_FS) != 0;
	bool is_thread = (flags & CLONE_THREAD) != 0;
	/* Park the caller until the child execs or exits.  Meaningful for a
	 * process; a thread made with the flag is simply a thread. */
	bool is_vfork = (flags & CLONE_VFORK) != 0 && !is_thread;
	bool set_tls = (flags & CLONE_SETTLS) != 0;
	bool set_parent_tid = (flags & CLONE_PARENT_SETTID) != 0;
	bool set_child_tid = (flags & CLONE_CHILD_SETTID) != 0;
	bool clear_child_tid = (flags & CLONE_CHILD_CLEARTID) != 0;

	// For threads, child_stack is required
	if (is_thread && child_stack == 0) {
		return -EINVAL;
	}

	/* Killed already -- by an exec in another thread, by its process's
	 * exit, or by a kill: nothing it creates now could be anything but an
	 * orphan of a process that is going.  The SIGKILL is acted on as this
	 * call returns. */
	if (sigismember_k(&cur->signals.pending, SIGKILL))
		return -EINTR;

	/* A context to share needs a shared record: the caller's first
	 * CLONE_FS turns its own working directory, root and umask into one.
	 * Done first, while failing is still simple; it changes nothing the
	 * caller can see, so a clone failing later leaves it as it is. */
	if (share_fs && !cur->fs) {
		struct fs_struct *spare =
			(struct fs_struct *)kalloc(sizeof(struct fs_struct));

		if (spare)
			mm_memset(spare, 0, sizeof(*spare));
		if (task_fs_prepare(cur, spare) != 0)
			return -ENOMEM;
	}

	// Allocate child task structure
	task_t *child = (task_t *)kalloc(sizeof(task_t));
	if (!child) {
		return -ENOMEM;
	}

	// Allocate kernel stack for child (guarded: not-present guard page below)
	uint8_t *k_stack_mem =
		(uint8_t *)mm_alloc_guarded_kstack(KERNEL_STACK_SIZE);
	if (!k_stack_mem) {
		kfree(child);
		return -ENOMEM;
	}
	uint64_t k_stack_top =
		((uint64_t)(k_stack_mem + KERNEL_STACK_SIZE)) & ~0xFUL;

	// Initialize child from parent
	task_user_gs_sync(cur);
	mm_memcpy(child, cur, sizeof(task_t));
	sched_wc_reset(child);
	/* The creator's descriptor chunks are the creator's: a child with a
	 * table of its own gets its own chunks (fd_table_clone()). */
	for (int i = 0; i < TASK_FD_CHUNKS; i++)
		child->fd_ext[i] = NULL;
	task_pdeath_fork(child, cur, (flags & CLONE_THREAD) != 0);
	/* The working directory, root and executable path are references:
	 * none is taken yet, so a failure before the child is listed has
	 * nothing to give back (task_paths_fork below takes them). */
	task_paths_clear(child);
	/* Its own lifetime, not the creator's.  The copy took the creator's
	 * pin count with it -- pins other code holds on the CREATOR, owned by
	 * nobody here -- and a task created while its creator was pinned (a
	 * live vfork child pins its lender for its whole life) could never be
	 * freed: sched_remove_task() deferred it for a pin no unpin would ever
	 * drop, and it held its leader's group_ref with it.  Thousands of
	 * them collected on the task list, which every wake walks. */
	child->pin_count = 0;
	child->condemned = false;
	child->reaped = false;
	child->on_dead_queue = false;
	child->destroy_deferred = false;
	child->dead_next = NULL;

	/* Per-task state the copy must not leave pointing at the parent, for
	 * EVERY kind of clone -- a thread needs its own FPU register file just
	 * as much as a forked process does: the registers belong to the
	 * execution context, not to the address space it shares. */
	child->in_exit_teardown = false;
	child->in_exit_path = false;
	child->blk_cpl_ctx = NULL; /* the creator's stack, not ours */
	child->plug = NULL; /* likewise */
	child->dm_submit_frame = NULL; /* likewise */
	child->vfs_walk = NULL; /* likewise */
	mm_memset(child->mnt_held, 0, sizeof(child->mnt_held)); /* the creator's */
	task_fpu_fork(child, cur);

	/* A new occupant of a pid, and not traced by whoever traces the parent.
	 * Both for the same reasons as in sched_fork_current(): a stale tracer
	 * link would park the new task in a stop nobody collects, and a reused
	 * pid must be distinguishable from the task that held it before.
	 * Tracing a new thread or child is opt-in (PTRACE_O_TRACECLONE /
	 * TRACEFORK), never inherited by the copy. */
	child->incarnation = task_next_incarnation();
	child->tracer_pid = 0;
	child->tracer_incarnation = 0;

	/* A new THREAD of a traced process is traced too.
	 *
	 * A thread is not a separate program: it shares the address space, the
	 * file descriptors and the identity of the process a debugger attached
	 * to, and a debugger that cannot see it cannot debug that process --
	 * it shows one stack for a program doing its work on five threads, and
	 * a fault on any other thread arrives with nobody to report it to.
	 *
	 * So the tracer follows the thread group.  A forked CHILD is a
	 * different matter and keeps the clearing above: it is its own
	 * process, and tracing it is opt-in through PTRACE_O_TRACEFORK,
	 * because a debugger that suddenly owned every descendant would stop
	 * processes it never asked about.
	 *
	 * The clone flags are what distinguishes them: CLONE_THREAD means this
	 * is another thread of the same process. */
	child->ptrace_options = 0;
	if ((flags & CLONE_THREAD) && cur->tracer_pid != 0) {
		child->tracer_pid = cur->tracer_pid;
		child->tracer_incarnation = cur->tracer_incarnation;

		/* And it is traced on the same TERMS.
		 *
		 * The options say which events stop the tracee, and they are
		 * asked for once, against the process, before any of its
		 * threads exist.  Leaving them at zero here meant only the
		 * thread the debugger had spoken to ever announced anything:
		 * a thread created by the main thread was reported, and a
		 * thread created by THAT thread was not, so a program whose
		 * threads spawn their own workers -- which is most of them --
		 * grew threads the debugger never heard about until something
		 * else happened to stop the process.  Inherited here, so every
		 * thread of a traced process reports what the tracer asked
		 * for, whichever thread it was born from. */
		child->ptrace_options = cur->ptrace_options;
	}

	child->ptrace_syscall_trace = 0;
	child->ptrace_in_syscall = 0;
	child->ptrace_stopped = 0;
	child->ptrace_stop_signo = 0;
	child->ptrace_event = 0;
	child->ptrace_msg = 0;
	child->ptrace_exiting = 0;
	child->ptrace_notify_seq = 0;
	/* The copy duplicated a pointer into the PARENT's kernel stack.  The
	 * child has its own and returns through a different path entirely, so
	 * that frame is not merely stale, it belongs to somebody else -- a
	 * tracer writing registers through it would corrupt the parent's
	 * in-progress syscall. */
	child->syscall_frame = NULL;
	child->syscall_regs_valid = 0;
	/* Same for the fault frame, and nothing the parent holds is the
	 * child's: fork runs with the parent's mmap_lock held for writing. */
	child->user_fault_frame = NULL;
	child->sleep_locks_held = 0;
	child->ptrace_stop_has_siginfo = 0;
	child->ptrace_stop_is_group = 0;
	child->ptrace_group_stop = 0;

	/* vfork state, per child: cleared for every kind of clone -- the copy
	 * duplicated the creator's, and a child of a vfork child must not
	 * inherit its creator's borrowing -- and set further down for a vfork
	 * child of its own. */
	child->vfork_mm_owner = NULL;
	child->vfork_parent_id = 0;
	child->vfork_parent_incarnation = 0;
	child->vfork_done = 0;
	child->vfork_hold = NULL;
	child->vfork_husk_hold = NULL;
	child->vfork_borrowers = 0;
	child->vfork_release_owed = false;
	child->vfork_husk = false;

	/* The copy above duplicated the POINTER to the parent's region table,
	 * not the table.  A CLONE_VM thread gets an empty one of its own --
	 * its bookkeeping is owner-routed to the group leader and it must hold
	 * no references of its own -- while a fork child gets a copy of the
	 * parent's.  Sharing the pointer would have the two free one
	 * allocation twice.
	 *
	 * Clone from the OWNER, not from the calling thread.  Because a
	 * CLONE_VM thread keeps an empty table on purpose, forking FROM one
	 * copied nothing: the child came up with no regions at all and died on
	 * its first write to a lazy page, with no region to explain the
	 * address.  Only a threaded program could hit it -- forking from a
	 * single-threaded one, the caller IS the owner. */
	task_t *mm_src = task_mm_owner(cur);
	bool got_regions;

	if (share_vm) {
		/* A CLONE_VM thread gets an empty table and takes no
		 * references: its bookkeeping is owner-routed to the group
		 * leader, and the leader-only release at exit would not
		 * balance them. */
		got_regions = mm_regions_init(child);
	} else {
		/* The copy and the references it implies are ONE locked step;
		 * see mm_regions_clone_ref(). */
		got_regions = mm_regions_clone_ref_of(child, cur);
	}
	if (!got_regions) {
		mm_free_guarded_kstack(k_stack_mem, KERNEL_STACK_SIZE);
		kfree(child);
		return -ENOMEM;
	}

	/* The rest of the leader-only address-space state, for the same reason
	 * and from the same place.  A thread's own copies of these are stale by
	 * design; a fork child becomes its own owner and must start from the
	 * values that were actually in use. */
	if (!share_vm) {
		child->brk_start = mm_src->brk_start;
		child->brk = mm_src->brk;
		child->mmap_base = mm_src->mmap_base;
		child->mmap_ceiling = mm_src->mmap_ceiling;
		child->mmap_low_offset = mm_src->mmap_low_offset;
	}

	/* A fresh address space needs a fresh lock.  The wholesale copy took
	 * the parent's, which another thread in the group may have been
	 * holding at that instant -- inherited locked, it would wedge the
	 * child on its first fault.  (A thread's own copy is never used, so
	 * resetting it unconditionally costs nothing.) */
	mm_rwsem_init(&child->mmap_lock, "mmap_lock");
	child->mm_rdepth = 0;
	child->mm_close_later = NULL;

	/* Fresh kernel-stack canary — same rationale as sched_fork_current:
	 * the wholesale copy duplicated the parent's canary; the child's only
	 * kernel context is the hand-built fork_child_return frame, so no live
	 * frame carries the old value and regenerating is safe. */
	child->stack_canary = generate_stack_canary();

	// Assign unique ID (atomic; no lock needed just for the counter)
	uint64_t irq_flags;
	child->id = sched_alloc_task_id();

	// Basic child setup
	/* No unreported stop/continue of its own: the wholesale copy above
	 * duplicated the parent's, which would make the parent's next
	 * waitpid(WUNTRACED/WCONTINUED) report this running child as stopped. */
	child->jc_stop_signo = 0;
	child->term_sig = 0;
	child->sigmask_restore_pending = 0;
	child->jc_continued = 0;
	/* Nor any part in its creator's group stop: a new process has none,
	 * and a new thread is born stopped by its creator if the process is
	 * in one (sched_jc_born_stopped()). */
	child->jc_gstop_signo = 0;
	child->jc_gstop_seq = 0;
	child->jc_gstop_left = 0;
	child->jc_gstop_done = false;
	child->jc_stop_pending = 0;
	child->jc_stop_dequeued = 0;
	child->state = TASK_READY;
	child->kernel_stack_top = k_stack_top;
	child->kernel_stack_base = k_stack_mem;
	child->rq_next = NULL;
	child->on_rq = false;
	child->wait_next = NULL;
	child->wait_channel = NULL;
	child->wakeup_tick = 0;
	child->need_resched = 0;
	child->remaining_ticks = SCHED_TIME_SLICE;
	child->preempt_frame = NULL;
	/* CPU time is per task and starts at zero.  The copy above handed the
	 * child its creator's lifetime utime/stime, and for a thread that is
	 * not merely wrong for the thread itself: everything that shows a
	 * PROCESS sums its threads, so each pthread_create appeared as a
	 * burst of CPU equal to the creator's whole history, in one sample.
	 * The web process creates threads continually with a main thread
	 * carrying seconds of CPU, and top reported it at 8000% on six
	 * processors for one refresh -- more CPU than the machine has.
	 * Same for the start time: a thread starts now, not when its creator
	 * did. */
	child->start_tick = timer_ticks();
	child->utime_us = 0;
	child->stime_us = 0;
	child->exit_code = 0;
	child->has_exited = false;
	child->exit_lock = 0;
	child->is_fork_child = true;
	child->first_child = NULL;
	child->next_sibling = NULL;

	// Handle CLONE_VM (share address space)
	if (share_vm) {
		// Share parent's address space with reference counting
		if (cur->mm) {
			// Parent already uses mm_struct
			mm_struct_get(cur->mm);
			child->mm = cur->mm;
			child->pml4 = cur->mm->pml4;
		} else {
			// First time: create mm_struct from parent's legacy pml4
			cur->mm = mm_struct_create(cur->pml4);
			if (!cur->mm) {
				mm_free_guarded_kstack(k_stack_mem,
						       KERNEL_STACK_SIZE);
				/* The child already owns a region table (and, past the
				 * clone, references on every file-backed region);
				 * abandoning it here without this leaked that
				 * allocation on every failed fork. */
				mm_regions_free(child);
				kfree(child);
				return -ENOMEM;
			}
			cur->mm->brk = cur->brk;
			cur->mm->brk_start = cur->brk_start;
			cur->mm->mmap_base = cur->mmap_base;

			mm_struct_get(cur->mm);
			child->mm = cur->mm;
			child->pml4 = cur->pml4;
		}
	} else {
		/* COW clone of address space.  Held for writing for the same
		 * reason as the fork path in the scheduler: marking the parent
		 * copy-on-write and taking the child's reference must not be
		 * interleaved with a fault in another thread resolving the very
		 * page being marked. */
		task_t *mm_owner = mm_owner_lock(cur, true);
		uint64_t *child_pml4;

		child_pml4 = mm_clone_address_space(cur->pml4);
		mm_owner_unlock(mm_owner, true);
		if (!child_pml4) {
			mm_free_guarded_kstack(k_stack_mem, KERNEL_STACK_SIZE);
			mm_regions_free(child);
			kfree(child);
			return -ENOMEM;
		}
		child->pml4 = child_pml4;
		child->mm = NULL; // Use legacy fields
		/* Never inherited: the parent is executing fork, not exiting. */
		child->in_exit_teardown = false;
	}

	/* A vfork child: the address space it now shares belongs, bookkeeping
	 * and all, to the lender's leader.  Set before the child can run, so
	 * that its very first fault is routed right; cleared by the child in
	 * vfork_release().  (A thread also shares, but a thread's route is its
	 * group leader and needs no field.) */
	if (share_vm && !is_thread) {
		child->vfork_mm_owner = mm_src; /* settled at publication */
		child->vfork_parent_id = cur->id;
		child->vfork_parent_incarnation = cur->incarnation;
	}

	// Handle CLONE_FILES (share file descriptors)
	if (share_files) {
		if (cur->files) {
			files_struct_get(cur->files);
			child->files = cur->files;
		} else {
			/* First CLONE_FILES in this process: promote the
			 * caller's private table to a shared one.  The
			 * descriptors are MOVED, not duplicated — the shared
			 * table becomes the single owner of each reference, so
			 * a close() by any thread really closes the object and
			 * the reader on the other end of a pipe sees EOF.  (The
			 * previous code duplicated every reference into a table
			 * no lookup ever consulted; those copies were only
			 * released when the last thread exited, so nothing a
			 * threaded process closed was ever truly closed.) */
			cur->files = files_struct_create();
			if (!cur->files) {
				/* Nothing of the descriptors is the child's
				 * yet (its table is the creator's, copied
				 * without references). */
				clone_unwind_early(child, share_vm, true);
				return -ENOMEM;
			}
			for (int i = 0; i < TASK_FD_CHUNKS; i++) {
				/* The chunks move as they are: the shared
				 * table owns them from here on. */
				cur->files->fd_ext[i] = cur->fd_ext[i];
				cur->fd_ext[i] = NULL;
			}
			for (int i = 0; i < TASK_FDS_INLINE; i++) {
				cur->files->fd_table[i] = cur->fd_table[i];
				/* Carry the close-on-exec bits over with the
				 * descriptors: task_get/set_fd_flags switch to
				 * the shared array the moment ->files is set,
				 * so without this every FD_CLOEXEC bit in the
				 * process silently vanished at the first
				 * pthread_create. */
				cur->files->fd_flags[i] = cur->fd_flags[i];
				cur->fd_table[i] = NULL;
				cur->fd_flags[i] = 0;
			}

			files_struct_get(cur->files);
			child->files = cur->files;
		}
		/* The wholesale task copy above duplicated the caller's private
		 * table into the child; it is not the child's to own — the
		 * shared files_struct holds every reference now. */
		for (int i = 0; i < TASK_FDS_INLINE; i++) {
			child->fd_table[i] = NULL;
			child->fd_flags[i] = 0;
		}
		for (int i = 0; i < TASK_FD_CHUNKS; i++)
			child->fd_ext[i] = NULL;
	} else {
		/* A private table of the caller's descriptors, with a reference
		 * taken for each.  See fd_table_clone(): the read and the
		 * reference must be one locked step, and the pipe ends have to
		 * be duplicated after the lock is dropped. */
		child->files = NULL;
		fd_table_clone(child, cur);
	}

	// Handle CLONE_SIGHAND (share signal handlers)
	if (share_sighand) {
		if (!cur->sighand) {
			/* The first CLONE_SIGHAND in this process: its own
			 * table becomes a shared one -- the dispositions MOVE
			 * there, in one step under the disposition lock (a
			 * sender elsewhere reads them through this task), and
			 * the copy in the task_t is not used again. */
			sighand_struct_t *sh = sighand_struct_create();
			uint64_t sfl;

			if (!sh) {
				/* The child's descriptors -- its share of the
				 * table, or its own copies and their console
				 * descriptors -- go back with the rest. */
				clone_unwind_early(child, share_vm, share_files);
				return -ENOMEM;
			}
			sigactions_lock(&sfl);
			for (int i = 0; i < NSIG; i++)
				sh->action[i] = cur->signals.action[i];
			cur->sighand = sh;
			sigactions_unlock(sfl);
		}
		/* Only the caller itself changes its table pointer (here, or
		 * at its exec or exit), so it holds still for this. */
		sighand_struct_get(cur->sighand);
		child->sighand = cur->sighand;
		/* Sharing the DISPOSITIONS does not mean sharing the rest of
		 * the signal state, and this arm used to do nothing at all --
		 * so a new thread carried away the creator's signalfd wait
		 * queue and its pending-siginfo list, and whichever of the two
		 * was reaped first freed them both.  See signal_thread_copy(). */
		signal_thread_copy(child, cur);
	} else {
		// Copy signal handlers (already done by memcpy)
		child->sighand = NULL;
		signal_fork_copy(child, cur);
	}

	// Handle CLONE_THREAD (same thread group)
	if (is_thread) {
		/* A member of the creator's group from here on, but linked
		 * into the ring only at the very end, together with the task
		 * list: a ring walk (a group kill, an exec killing the other
		 * threads) must never meet a thread that cannot yet run. */
		thread_group_prepare(cur->group_leader, child);
		child->exit_signal = 0; // Threads don't send exit signal
		/* A thread is nobody's child: the PROCESS is, and the process
		 * is the group leader.
		 *
		 * This used to copy cur->parent, which gave every thread a
		 * pointer to a task it was never linked under -- nothing ever
		 * added it to that parent's child list.  Two things follow, and
		 * both are fatal:
		 *
		 *   - sched_reparent_children() repoints children by walking
		 *     the child LIST, so it never saw these.  When the parent
		 *     was freed, every thread of every child process was left
		 *     holding a dangling pointer to it.
		 *   - sched_remove_task() then did
		 *     sched_remove_child(task->parent, task) on the way out,
		 *     which walks that parent's sibling list looking for a
		 *     thread that was never on it -- straight through the freed
		 *     task's poison.  RAX = 0xfeedfacefeedface in
		 *     sched_remove_child, under a spinlock with interrupts off,
		 *     so the processor wedges holding the lock and the whole
		 *     machine halts.  Seen on every session teardown, where
		 *     parents die while other processes still have live threads.
		 *
		 * NULL is the honest value.  Anything that wants the process's
		 * parent asks the group leader (see sched_get_ppid). */
		child->parent = NULL;
	} else {
		/* New process (new thread group).
		 *
		 * The child belongs to the forking PROCESS, not to the thread
		 * that happened to call fork().  Hanging it off `cur' put a
		 * child forked by a worker thread on that thread's own child
		 * list, while sys_waitpid() looks for children on the thread
		 * group LEADER's list -- so nothing in the process could ever
		 * wait for it: waitpid() answered ECHILD and the child stayed a
		 * zombie for good.  It also made getppid() in the child report
		 * the forking thread's tid instead of the parent's pid.
		 *
		 * Any threaded program that spawns from a worker thread hits
		 * this, which is most of them -- GLib's g_spawn family forks
		 * and then waits for the intermediate child. */
		task_t *proc = cur->group_leader ? cur->group_leader : cur;

		thread_group_init(child);
		child->exit_signal = SIGCHLD;
		child->parent = proc;
		sched_add_child(proc, child);

		/* The rest of what sched_fork_current() clears for a new
		 * process and a thread inherits: watchpoints armed on behalf
		 * of a tracer that does not know this process exists (a debug
		 * register left set would trap a process nobody is watching --
		 * a SIGTRAP whose default action kills it), and in-flight
		 * per-syscall state that belongs to the creator's syscall. */
		child->dr_addr[0] = 0;
		child->dr_addr[1] = 0;
		child->dr_addr[2] = 0;
		child->dr_addr[3] = 0;
		child->dr_status = 0;
		child->ptrace_step = false;
		child->dr_control = 0;
		child->dr_active = 0;
		child->ptrace_sig_delivery = 0;
		child->ptrace_signal_injected = 0;
		child->syscall_unix_ref = NULL;
		child->fs_rdepth = 0;
		child->fs_held = 0;
	}

	// Handle CLONE_SETTLS
	if (set_tls) {
		task_set_fs_base(child, tls);
	}
	/* Otherwise the copy's fs_base stands: a child made without
	 * CLONE_SETTLS keeps its creator's thread pointer, exactly as fork
	 * does (see the TLS note in sched_fork_current).  Zeroing it here left
	 * a vfork child with no TLS at all, and its first errno store faulted
	 * at a small absolute address. */

	// Handle CLONE_CHILD_CLEARTID
	if (clear_child_tid && child_tidptr) {
		if (validate_user_ptr(child_tidptr, sizeof(int))) {
			child->clear_child_tid = (uint64_t *)child_tidptr;
		}
	} else {
		child->clear_child_tid = NULL;
	}

	// Handle CLONE_CHILD_SETTID
	if (set_child_tid && child_tidptr) {
		if (validate_user_ptr(child_tidptr, sizeof(int))) {
			child->set_child_tid = (uint64_t *)child_tidptr;
			// This will be written when child starts
		}
	} else {
		child->set_child_tid = NULL;
	}

	// Handle CLONE_PARENT_SETTID
	if (set_parent_tid && parent_tidptr) {
		/* Only into memory the process could write itself (never a
		 * PROT_NONE page). */
		if (user_access_ok(parent_tidptr, sizeof(int))) {
			smap_disable();
			*(int *)parent_tidptr = child->id;
			smap_enable();
		}
	}

	// Clear robust list (not inherited)
	child->robust_list = NULL;
	child->robust_list_len = 0;

	/* The region table was given to the child by mm_regions_clone() right
	 * after the task_t copy, which is the only place it can be done. */

	// Assign child to parent's CPU (same rationale as sched_fork_current)
	child->on_cpu = cur->on_cpu;

	// Set up child's kernel stack to return to userspace
	uint64_t user_rip = cur->syscall_rip;
	uint64_t user_rsp = child_stack ? child_stack : cur->syscall_rsp;
	uint64_t user_rflags = cur->syscall_rflags;

	uint64_t *k_sp = (uint64_t *)child->kernel_stack_top;
	k_sp = (uint64_t *)((uint64_t)k_sp & ~0xFUL);

	// Push user callee-saved registers
	*(--k_sp) = cur->syscall_r15;
	*(--k_sp) = cur->syscall_r14;
	*(--k_sp) = cur->syscall_r13;
	*(--k_sp) = cur->syscall_r12;
	*(--k_sp) = cur->syscall_rbx;
	*(--k_sp) = cur->syscall_rbp;

	// IRET frame
	*(--k_sp) = 0x1B; // SS
	*(--k_sp) = user_rsp; // RSP
	*(--k_sp) = user_rflags | 0x200; // RFLAGS with IF
	*(--k_sp) = 0x23; // CS
	*(--k_sp) = user_rip; // RIP

	// Return value for child (0 or TID depending on CLONE_CHILD_SETTID)
	*(--k_sp) = 0; // RAX = 0 for child

	// Kernel callee-saved for context switch
	*(--k_sp) = (uint64_t)fork_child_return;
	// RFLAGS restored by ctx_switch_asm's popfq; IF set (see sys_fork).
	*(--k_sp) = 0x202; // RFLAGS (kernel): reserved bit 1 + IF
	*(--k_sp) = 0; // RBP
	*(--k_sp) = 0; // RBX
	*(--k_sp) = 0; // R12
	*(--k_sp) = 0; // R13
	*(--k_sp) = 0; // R14
	*(--k_sp) = 0; // R15

	child->sp = k_sp;

	/* Nothing can fail the child from here: its own references to the
	 * parent's working directory, root and executable path. */
	task_paths_fork(child, cur, share_fs);

	// Add to global task list
	spin_lock_irqsave(&g_task_list_lock, &irq_flags);
	if (is_thread) {
		/* Refused while the process is ending or an exec in another of
		 * its threads is killing the rest, and when the creator itself
		 * has been killed meanwhile: decided in the same step that
		 * publishes the thread, so a group kill either sees it or it
		 * never exists. */
		int lrc = thread_group_link_locked(cur->group_leader, child,
						   cur);

		if (lrc) {
			spin_unlock_irqrestore(&g_task_list_lock, irq_flags);
			clone_unwind_unlisted(child, share_files);
			return lrc;
		}
	}
	/* A vfork child becomes a borrower of the bookkeeping the caller uses
	 * now -- counted on it, and its task_t held -- in the step that
	 * publishes it: a lender's exec hands the bookkeeping on to the
	 * borrowers it finds on the list (vfork_lender_exec()). */
	if (share_vm && !is_thread)
		vfork_borrow_begin(child, cur);
	extern void task_list_add(task_t * t);
	task_list_add(child);
	spin_unlock_irqrestore(&g_task_list_lock, irq_flags);

	/* CLONE_CHILD_SETTID: the TID goes into the CHILD's memory.  A thread
	 * shares this address space, so it is stored here, before the child
	 * can run.  A child with its own address space stores it itself on
	 * its way to user mode (sched_after_fork_child): written from here it
	 * would land in the caller's memory, not the child's copy. */
	if (set_child_tid && child->set_child_tid && share_vm) {
		if (user_access_ok((uint64_t)child->set_child_tid,
				   sizeof(int))) {
			smap_disable();
			*(int *)(child->set_child_tid) = child->id;
			smap_enable();
		}
		child->set_child_tid = NULL;
	}

	// IMPORTANT: Save child->id BEFORE enqueueing!
	// Once enqueued, another CPU might run and free the child before we read it.
	int64_t child_pid = child->id;

	/* vfork: everything the park needs, gathered BEFORE the child can
	 * run.  The flag must be down before the child could raise it, and the
	 * eight bytes at the caller's stack pointer -- vfork's return address
	 * when the child runs on the caller's own stack -- must be read before
	 * the child's first call overwrites them.  See vfork_wait(). */
	uint64_t slot = 0;
	bool have_slot = false;

	if (is_vfork) {
		cur->vfork_done = 0;
		if (share_vm && child_stack == 0)
			have_slot = copy_from_user(&slot,
						   (const void *)cur->syscall_rsp,
						   sizeof(slot)) == 0;
	}

	/* Tell the tracer a thread appeared, if it asked.
	 *
	 * A debugger that is not told has to notice by polling the thread list,
	 * so a thread that is created and does something interesting between
	 * two stops is never announced -- and a breakpoint it hits before the
	 * next refresh is reported against a thread nothing knows about.  The
	 * new thread's id travels as the event's value, which is what
	 * PTRACE_GETEVENTMSG returns.
	 *
	 * Reported before the thread is released, so a tracer that wants to set
	 * something up on it can do so before it runs.  Opt-in, like every
	 * other event: PTRACE_O_TRACECLONE. */
	bool report_clone = (cur->tracer_pid != 0 &&
			     (cur->ptrace_options & PTRACE_O_TRACECLONE));
	uint64_t child_incarnation = child->incarnation;

	/* A traced thread must not outrun its own announcement.
	 *
	 * Enqueueing first let the new thread run, finish, and raise its EXIT
	 * event on another CPU before the tracer had collected the CLONE event
	 * that names it -- the two events were then pending at once, and when
	 * the exit surfaced first, the tracer met a thread id it had never
	 * been told about and the exit report was effectively lost.  A
	 * short-lived thread under a debugger hit this about once in a hundred
	 * runs.
	 *
	 * So a REPORTED thread is born parked, in the same silent state the
	 * group stop uses (stopped, no event of its own -- the CLONE event on
	 * its creator is what names it), and the machinery that already exists
	 * releases it: the tracer's resume of the process runs
	 * task_ptrace_group_resume(), which frees silent parks and only them.
	 * The tracer therefore always learns the id before the thread has
	 * executed an instruction, which is also what lets it plant
	 * breakpoints in the thread before it starts.  An unreported thread is
	 * released immediately, as before. */
	if (report_clone) {
		child->ptrace_stopped = 1;
		child->ptrace_stop_signo = 0;
		child->state = TASK_STOPPED;
	} else if (!(is_thread &&
		     sched_jc_born_stopped(cur->group_leader, child))) {
		/* (A thread of a process in a group stop is born stopped,
		 * and the continue that ends the stop releases it.) */
		sched_enqueue_ready(child);
	}

	if (report_clone) {
		task_ptrace_stop(cur, SIGTRAP, PTRACE_EVENT_CLONE,
				 (unsigned long)child_pid);

		/* The stop can be REFUSED -- the tracer vanished between the
		 * report_clone check and the stop's own tracer resolution,
		 * which lazily clears our link.  Then nobody will ever
		 * group-resume the parked child: release it here.
		 *
		 * Through a fresh lookup, never through the pointer: in the
		 * NORMAL path the child was released while we were parked and
		 * may have run, exited and been freed already.  Id plus
		 * incarnation says whether the task in the slot is still the
		 * one we made; still silently parked says nobody released it. */
		if (cur->tracer_pid == 0) {
			uint64_t lf;
			task_t *c;

			spin_lock_irqsave(&g_task_list_lock, &lf);
			c = sched_find_task_by_id_locked((uint32_t)child_pid);
			if (c && c->incarnation == child_incarnation &&
			    c->ptrace_stopped && c->ptrace_stop_signo == 0 &&
			    c->state == TASK_STOPPED) {
				c->ptrace_stopped = 0;
				c->tracer_pid = 0;
			} else {
				c = NULL;
			}
			spin_unlock_irqrestore(&g_task_list_lock, lf);
			if (c && sched_claim_wake(c, TASK_STOPPED))
				sched_enqueue_ready(c);
		}
	}

	// Set need_resched so the parent yields at the next opportunity,
	// giving the newly created thread a chance to start promptly.
	// This is the standard behavior: thread creation is a reschedule point.
	cur->need_resched = 1;

	/* The child has the address space -- and, for vfork() proper, this
	 * thread's user stack -- until it execs or exits.  Nothing to do but
	 * wait for it. */
	if (is_vfork)
		vfork_wait(cur, have_slot, slot);

	return child_pid;
}

// SYS_VFORK - create child that shares parent's memory until exec/exit
int64_t sys_vfork(void)
{
	/* What every vfork(2) is: a clone that shares the address space and
	 * parks the caller.  No child stack -- the child runs on the caller's
	 * own, which is why libc's vfork() is a frameless stub and why
	 * vfork_wait() restores the return slot when the child is done. */
	return sys_clone(CLONE_VM | CLONE_VFORK | SIGCHLD, 0, 0, 0, 0);
}

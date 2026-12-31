/*
 * LikeOS per-CPU preemptive scheduler
 *
 * Fair scheduling over per-CPU run queues: every task is charged for the
 * processor time it uses (task->vruntime), each queue is kept in that order,
 * and the task that has run least runs next.  A task waking from sleep is
 * placed just ahead of the runnable ones; a task that used its
 * SCHED_TIME_SLICE ticks is requeued behind them.  There are no priorities.
 * (Until 2026-09-29 the queues were first-in first-out, and a woken task
 * waited behind every runnable one.)
 * task->rq_next links a task into one run queue; task->next links it into the
 * global task list, which is for lookup, signals and ps -- never scheduling.
 * The rule the whole file rests on: task->on_rq is protected by the run queue
 * lock of the processor named by task->on_cpu, and on_cpu changes only under
 * that lock -- so re-read on_cpu after locking, because the task may have
 * migrated in the window between reading it and taking its lock.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <kernel/ke/rcu.h>
#include <kernel/ke/task_path.h>
#include <kernel/fs/file.h>
#include <kernel/ke/sched.h>
#include <kernel/ke/posix_timers.h>
#include <kernel/io/console.h>
#include <kernel/mm/memory.h>
#include <kernel/mm/rwsem.h>
#include <kernel/ke/interrupt.h>
#include <kernel/uapi/types.h>
#include <kernel/fs/vfs.h>
#include <kernel/ke/pipe.h>
#include <kernel/io/tty.h>
#include <kernel/ke/signal.h>
#include <kernel/ke/timer.h>
#include <kernel/ke/syscall.h>
#include <kernel/mm/regions.h>
#include <kernel/mm/reserve.h> // OOM badness
#include <kernel/ke/percpu.h>
#include <kernel/ke/smp.h>
#include <kernel/hal/lapic.h> // lapic_get_tsc_freq: the fair scheduler's clock
#include <kernel/ke/futex.h>
#include <kernel/net/net.h>
#include <kernel/mm/slab.h>
#include <kernel/mm/sysv_sem.h>
#include <kernel/dev/rand/random.h>
#include <kernel/uapi/bug.h>
#include <kernel/dev/usb/usb_msd.h>
#include <kernel/ke/uaccess_range.h>

extern void user_mode_iret_trampoline(void);
extern void ctx_switch_asm(uint64_t **old_sp, uint64_t *new_sp);

/* Point `fpu_state` at the 16-byte-aligned start of the task's own area and
 * put the register file into the state a fresh thread expects: FXSAVE's
 * default control word, and every SSE exception masked.  A zeroed area would
 * mean FCW = 0 and MXCSR = 0, i.e. an invalid control word and every SSE
 * exception UNMASKED -- the first inexact result would trap. */
static void task_fpu_init(task_t *t)
{
	t->fpu_state = (uint8_t *)(((uintptr_t)t->fpu_area +
				    (FPU_STATE_ALIGN - 1)) &
				   ~(uintptr_t)(FPU_STATE_ALIGN - 1));
	t->fpu_saved = 0;
	t->fpu_kdepth = 0;
	fpu_init_state(t->fpu_state);
}

static inline void task_fpu_save(task_t *t)
{
	/* Not while a kernel_fpu_begin() section owns the registers: the save
	 * area already holds this task's real values and the CPU holds the
	 * kernel's scratch. */
	if (t && t->fpu_state && !t->fpu_saved)
		fpu_save(t->fpu_state);
}

/* ---- Hardware debug registers ----------------------------------------- *
 *
 * DR0-DR3 hold watchpoint addresses, DR7 says which are enabled and what each
 * one watches, DR6 records which fired.  They are part of a task's context in
 * the same way the FPU is, and are handed over at the same three switch points.
 *
 * Every access is guarded by dr_active because these are not ordinary moves:
 * reading or writing a debug register is microcoded and costs on the order of a
 * hundred cycles, and the overwhelming majority of tasks never set a watchpoint
 * at all.  A switch between two such tasks must not touch them.
 */

static inline void task_debugreg_load(const task_t *t)
{
	__asm__ volatile("mov %0, %%dr0" : : "r"(t->dr_addr[0]));
	__asm__ volatile("mov %0, %%dr1" : : "r"(t->dr_addr[1]));
	__asm__ volatile("mov %0, %%dr2" : : "r"(t->dr_addr[2]));
	__asm__ volatile("mov %0, %%dr3" : : "r"(t->dr_addr[3]));
	/* DR6 is cleared, not restored: it says what fired most recently, and
	 * the stale bits of a task resuming would be read as a fresh hit.  The
	 * value the debugger wants is already saved in t->dr_status. */
	__asm__ volatile("mov %0, %%dr6" : : "r"(0UL));
	/* DR7 last -- it is the enable, so nothing is armed until the
	 * addresses are in place. */
	__asm__ volatile("mov %0, %%dr7" : : "r"(t->dr_control));
}

static inline void task_debugreg_disable(void)
{
	__asm__ volatile("mov %0, %%dr7" : : "r"(0UL));
}

void task_debugreg_switch(task_t *prev, task_t *next)
{
	int prev_on = (prev && prev->dr_active);
	int next_on = (next && next->dr_active);

	if (!prev_on && !next_on)
		return; /* The common case, and it must stay free. */

	if (next_on)
		task_debugreg_load(next);
	else
		task_debugreg_disable();
}

void task_debugreg_clear(task_t *t)
{
	if (!t)
		return;

	t->dr_addr[0] = 0;
	t->dr_addr[1] = 0;
	t->dr_addr[2] = 0;
	t->dr_addr[3] = 0;
	t->dr_status = 0;
	t->ptrace_step = false;
	t->dr_control = 0;

	if (!t->dr_active)
		return;
	t->dr_active = 0;

	/* If this is the task on this CPU right now, the hardware is still
	 * armed and clearing the saved copy alone would leave it that way. */
	if (t == sched_current())
		task_debugreg_disable();
}

/* Kernel FPU sections.
 *
 * A CPU is either inside one kernel FPU section or not; the state is per
 * CPU (g_kfpu[]), not per task, because what it guards is the register file
 * of the CPU.  The rules:
 *
 *   - Sections do not nest across contexts.  Code that can run in interrupt
 *     context (the framebuffer blits, the cipher library) asks
 *     kernel_fpu_usable() first and takes its integer path when the answer is
 *     no: the code it interrupted keeps live values in the vector registers
 *     that nothing would save.  That is also why interrupt entry from kernel
 *     mode saves no vector registers -- no interrupt handler touches them
 *     unless this CPU is outside a section, and then they hold only the
 *     task's image, which begin() saves.
 *   - Entering and leaving are atomic against interrupts (interrupts off
 *     while the state, the depth and the save area change), and the CPU is
 *     marked busy before the registers are saved and free only after they
 *     are restored, so even an NMI in between sees a consistent answer.
 *   - The preemption gate is raised for the whole section: the kernel's
 *     vector registers are not part of any saved context, so the section
 *     must not lose the CPU.  Nothing inside a section may sleep.
 *   - Where the owner's registers go: the current task's save area, marked
 *     authoritative (fpu_saved) so the context switch and fork leave it
 *     alone; or, for a section that begins inside a context switch (between
 *     publishing `next' as current and handing the registers over, when the
 *     CPU still holds prev's registers while sched_current() answers next),
 *     a per-CPU area, so that neither task's image is touched.
 *
 * A nested begin() in the same context (a section calling something that
 * opens its own) only counts; the inner code must not keep values across
 * the outer section's use, and the outer must not keep values across the
 * call.  Before the boot CPU's per-CPU area exists (early boot: no GS, one
 * CPU, interrupts off) slot 0 is used without the gate. */
enum { KFPU_NONE = 0, KFPU_TASK, KFPU_AREA };

static struct kfpu_cpu {
	volatile int depth; /* > 0: this CPU is inside a section */
	int kind;	    /* where the owner's registers went (KFPU_*) */
	int gated;	    /* the preemption gate was raised by begin() */
	task_t *owner;	    /* KFPU_TASK: whose save area */
} g_kfpu[MAX_CPUS];
static uint8_t g_kfpu_area[MAX_CPUS][FPU_STATE_MAX]
	__attribute__((aligned(FPU_STATE_ALIGN)));

/* The per-CPU area only once it exists: before that GS is whatever the
 * firmware left in it (on a ThinkPad P50 a pointer to nothing -- the first
 * framebuffer copy of the boot console faulted on it). */
static inline percpu_t *kfpu_this_cpu(void)
{
	return this_cpu_early();
}

int kernel_fpu_usable(void)
{
	percpu_t *c = kfpu_this_cpu();

	return __atomic_load_n(&g_kfpu[c ? c->cpu_id : 0].depth,
			       __ATOMIC_ACQUIRE) == 0;
}

void kernel_fpu_begin(void)
{
	uint64_t f = local_irq_save();
	percpu_t *c = kfpu_this_cpu();
	struct kfpu_cpu *k = &g_kfpu[c ? c->cpu_id : 0];
	task_t *t;
	int nested_irq = 0;

	if (k->depth) {
		/* Same context only (see above); from an interrupt it means a
		 * caller skipped kernel_fpu_usable(). */
		k->depth++;
		nested_irq = c && c->interrupt_nesting > 0;
		local_irq_restore(f);
		WARN_ON_ONCE(nested_irq);
		return;
	}
	if (c) {
		percpu_preempt_disable();
		k->gated = 1;
	}
	/* Busy before the save: an NMI from here on keeps its hands off. */
	__atomic_store_n(&k->depth, 1, __ATOMIC_RELEASE);
	t = sched_current();
	if (c && !c->in_context_switch && t && t->fpu_state && !t->fpu_saved) {
		fpu_save(t->fpu_state);
		t->fpu_saved = 1;
		t->fpu_kdepth = 1;
		k->owner = t;
		k->kind = KFPU_TASK;
	} else if (c || t) {
		fpu_save(g_kfpu_area[c ? c->cpu_id : 0]);
		k->owner = NULL;
		k->kind = KFPU_AREA;
	} else {
		/* Early boot: no task owns the registers yet. */
		k->owner = NULL;
		k->kind = KFPU_NONE;
	}
	local_irq_restore(f);
}

void kernel_fpu_end(void)
{
	uint64_t f = local_irq_save();
	percpu_t *c = kfpu_this_cpu();
	struct kfpu_cpu *k = &g_kfpu[c ? c->cpu_id : 0];
	int unbalanced = 0, gated;

	if (k->depth == 0) {
		unbalanced = 1;
	} else if (k->depth > 1) {
		k->depth--;
	} else {
		if (k->kind == KFPU_TASK) {
			task_t *t = k->owner;

			fpu_restore(t->fpu_state);
			t->fpu_kdepth = 0;
			t->fpu_saved = 0;
		} else if (k->kind == KFPU_AREA) {
			fpu_restore(g_kfpu_area[c ? c->cpu_id : 0]);
		}
		k->owner = NULL;
		k->kind = KFPU_NONE;
		gated = k->gated;
		k->gated = 0;
		/* Free only after the registers are back. */
		__atomic_store_n(&k->depth, 0, __ATOMIC_RELEASE);
		if (gated)
			percpu_preempt_enable();
	}
	local_irq_restore(f);
	WARN_ON_ONCE(unbalanced);
}

/* Put the calling task's FPU, SSE and AVX state back to what a fresh thread
 * starts with -- control words, MXCSR, every register -- in its save area
 * and in the CPU.  For exec: the new program must not start with the
 * rounding mode, the denormal flags, the exception masks or the dirty upper
 * halves of the program it replaces.  Interrupts are off so that a switch
 * cannot save the old live registers over the fresh image in between. */
void task_fpu_reset_current(void)
{
	task_t *t = sched_current();
	uint64_t f;

	if (!t || !t->fpu_state || t->fpu_kdepth)
		return;
	f = local_irq_save();
	fpu_init_state(t->fpu_state);
	fpu_restore(t->fpu_state);
	t->fpu_saved = 0;
	local_irq_restore(f);
}

/* Give `child` its own copy of `parent`'s live FPU state.
 *
 * The wholesale task copy in both fork paths duplicates the POINTER, which
 * would leave the child saving its registers into its parent's task_t -- so it
 * is re-aimed at the child's own area here.  The parent's registers are pushed
 * out first because the live values are in the CPU, not in memory. */
void task_fpu_fork(task_t *child, task_t *parent)
{
	if (!child || !parent)
		return;
	child->fpu_state = (uint8_t *)(((uintptr_t)child->fpu_area +
					(FPU_STATE_ALIGN - 1)) &
				       ~(uintptr_t)(FPU_STATE_ALIGN - 1));
	child->fpu_saved = 0;
	child->fpu_kdepth = 0;
	/* Push the parent's live registers out first -- unless a
	 * kernel_fpu_begin() section already did, in which case the CPU holds
	 * kernel scratch and the save area is the good copy. */
	if (!parent->fpu_saved)
		fpu_save(parent->fpu_state);
	mm_memcpy(child->fpu_state, parent->fpu_state, g_fpu_state_size);
}

static inline void task_fpu_restore(task_t *t)
{
	if (t && t->fpu_state)
		fpu_restore(t->fpu_state);
}

// ============================================================================
// GLOBAL STATE
// ============================================================================

// Global all-tasks linked list (linear, via task->next)
static task_t *g_task_list_head = NULL;
static void wc_unlink(task_t *t);
spinlock_t g_task_list_lock = SPINLOCK_INIT("task_list");
// Approximate task count maintained atomically alongside the list.
// Updated under g_task_list_lock but readable lock-free for pre-allocation.
static int g_task_list_count = 0;

/* Serialises a waitpid() sleeper against the children it is waiting for.
 *
 * waitpid() has to decide "nothing to report yet, go to sleep" and a child has
 * to decide "something to report, wake the parent" — and if those two run at
 * the same time on different CPUs, the wake can land in the gap and be lost:
 *
 *   parent CPU                       child CPU
 *   scan children: none exited
 *                                    has_exited = true
 *                                    parent->state? RUNNING → no wake
 *   state = TASK_BLOCKED
 *   sched_schedule()                 ← asleep, with nothing left to wake it
 *
 * The old code disabled interrupts around the parent's scan, which excludes a
 * timer on the SAME cpu and nothing whatsoever on another one; the child's
 * side moved out of its own IRQ-off section long ago.  And nothing recovers
 * from a lost wakeup here: sched_wake_expired_sleepers() only re-wakes tasks
 * with a timeout armed or a signal pending, and waitpid has neither — SIGCHLD
 * defaults to ignore, so signal_send() drops it without touching the parent.
 * The result is a permanent hang, and the program it hangs is whichever one
 * happened to fork: every g_spawn()/system()/popen() reaps a child this way,
 * which is why "click a link" could wedge a whole GUI with no message.
 *
 * Both sides take this lock around their decision, so one of them always sees
 * the other's: either the parent sees the exit and does not sleep, or it is
 * already marked BLOCKED when the child looks.  Held for a handful of field
 * accesses only — the wake itself happens after the release. */
spinlock_t g_wait_lock = SPINLOCK_INIT("waitpid");

// SMP mode flag – when true, use per-CPU current task and run queues
int g_smp_initialized = 0;

// Legacy global current (pre-SMP only; post-SMP uses percpu->current_task)
static task_t *g_current = 0;

// PID allocator (non-static for sys_clone in syscall.c).
// id 1 is reserved for /sbin/init (PID 1); every other task is numbered from
// 2 upward.  There is no PID 0.
int g_next_id = 2;

/* Allocate the next task id.
 *
 * MUST be atomic: `g_next_id++` is a read-modify-write, so two CPUs creating
 * tasks at the same moment (two parallel fork()s) can both read N and both
 * write N+1 — handing the SAME pid to two live tasks.  That breaks everything
 * keyed on pid: kill() and waitpid() hit the wrong process, and userspace that
 * derives per-process state from getpid() (a scratch dir, a lock file) has two
 * processes silently sharing one namespace.
 *
 * Overflow: pid_t is signed, so a wrap would hand out <= 0. Report it rather
 * than silently issue an invalid pid. */
int sched_alloc_task_id(void)
{
	int id = __sync_fetch_and_add(&g_next_id, 1);
	WARN_ON_ONCE(id <= 0); /* pid counter wrapped: too many tasks created */
	return id;
}

/* exec in a threaded process: see sched_exec_de_thread(). */
static void task_group_exec_fields_reset(task_t *t);
static void exit_release_done(task_t *t);
static void task_finish_deferred_close(task_t *t);
static void task_pdeath_notify(task_t *dying);
static void task_put_leader_ref(task_t *ldr);
static void sched_kill_wake(task_t *task);
static void task_ptrace_notify_tracer_of_exit(task_t *t);

/* Incarnation numbers, for links that outlive the task they point at.
 *
 * A pid on its own is not a safe way to name a task across time: it identifies
 * a slot, not an occupant.  Pairing it with one of these makes a stale
 * reference detectable -- the pid still resolves, but to something whose
 * incarnation does not match, which is a definite "gone" rather than a silent
 * wrong answer.  64-bit and monotonic, so it does not wrap in any real
 * runtime; unlike the pid counter there is nothing to reclaim. */
static uint64_t g_next_incarnation = 1;

uint64_t task_next_incarnation(void)
{
	return __sync_fetch_and_add(&g_next_incarnation, 1);
}

// The /sbin/init task (PID 1).  Recorded when init is spawned; used to protect
// it from ordinary signals and to panic if it ever exits.
task_t *g_init_task = NULL;

void sched_set_init_task(task_t *t)
{
	g_init_task = t;
}

// Kernel page table and default kernel stack
static uint64_t *g_kernel_pml4 = 0;
static uint64_t g_default_kernel_stack = 0;

/* Pristine per-CPU kernel-task syscall stack (the CPU's dedicated static
 * interrupt stack, captured at scheduler init BEFORE any user task mutates
 * TSS RSP0).  switch_address_space must use THIS for kernel tasks — reading
 * the value back from the TSS returns whatever the LAST USER TASK set RSP0
 * to, leaving gs:syscall_kernel_rsp and RSP0 pointing at that task's kernel
 * stack (possibly freed, possibly in live use on another CPU) for as long
 * as a kernel task is current. */
static uint64_t g_kernel_task_krsp[MAX_CPUS];

// Current kernel stack for syscall handler is now per-CPU: percpu_t::syscall_kernel_rsp
// (set in switch_address_space, read by syscall_entry via GS:8)

// Debug/statistics
static volatile uint64_t g_total_schedules = 0;
static uint64_t g_preempt_count_total = 0;

// ============================================================================
// LOAD AVERAGE TRACKING
// ============================================================================
// Fixed-point arithmetic (shifted by 16 bits)
// Exponential decay coefficients for 5-second sampling:
//   1 min:  exp(-5/60)  * 65536 ≈ 60350
//   5 min:  exp(-5/300) * 65536 ≈ 64462
//  15 min:  exp(-5/900) * 65536 ≈ 65173
#define LOADAVG_FSHIFT 16
#define LOADAVG_FIXED_1 (1UL << LOADAVG_FSHIFT)
#define LOADAVG_EXP_1 60350UL // 1 minute
#define LOADAVG_EXP_5 64462UL // 5 minutes
#define LOADAVG_EXP_15 65173UL // 15 minutes

static unsigned long g_loadavg[3] = { 0, 0, 0 };
static spinlock_t g_loadavg_lock = SPINLOCK_INIT("loadavg");

// ============================================================================
// DEAD THREAD REAPING
// ============================================================================
// Threads (exit_signal == 0) can never be waited on via waitpid, so they must
// be freed automatically.  We can't free them inside sched_mark_task_exited
// because the thread is still running on its own kernel stack.  Instead, after
// every context switch we check if the previous task was a zombie thread and
// free it — by that point we've switched to a different stack and it's safe.
#if MM_LEAK_INSTRUMENTATION
/* Tasks the kernel gave up on rather than risk corruption.  Counted because
 * every one of them keeps a whole address space alive, and the warning that
 * accompanies it scrolls off a busy console long before anyone looks. */
static volatile unsigned long g_leak_still_running;
#endif

static task_t *g_dead_head; /* intrusive LIFO, linked by task->dead_next */
static volatile int g_dead_thread_count = 0; /* fast-path hint + diagnostics */
static spinlock_t g_dead_thread_lock = SPINLOCK_INIT("dead_threads");

// Bootstrap and BSP idle tasks (statically allocated)
static task_t g_bootstrap_task;
static task_t g_idle_task;
/* The idle task runs in ring 0, and because the IRQ entry stub does NOT
 * switch stacks when it interrupts CPL==0 code, every interrupt taken while a
 * CPU sits in its idle hlt loop runs its ENTIRE handler chain on this stack:
 * timer_irq_handler → sched_wake_expired_sleepers → sched_load_balance →
 * sched_preempt → ctx_switch, plus softirq_drain() (the full network RX path —
 * exactly what a long download generates), plus a possibly-nested reschedule
 * IPI.  The old 4 KB was far too small for that chain and had no guard page,
 * so an overflow silently corrupted adjacent heap (manifesting as a context
 * switch resuming through a clobbered pointer with current_task still == the
 * idle task).  Match the real per-task kernel-stack size. */
static uint8_t g_idle_stack[KERNEL_STACK_SIZE] __attribute__((aligned(16)));

// Per-AP idle tasks (dynamically allocated in sched_init_ap)
#define MAX_AP_IDLE 64
static task_t *g_ap_idle_tasks[MAX_AP_IDLE] = { 0 };
static uint8_t *g_ap_idle_stacks[MAX_AP_IDLE] = { 0 };

// Load balance interval (every N timer ticks per CPU)
#define LOAD_BALANCE_INTERVAL 50

// ============================================================================
// FORWARD DECLARATIONS
// ============================================================================

static void task_trampoline(void);
static void idle_entry(void *arg);

// ============================================================================
// HELPER FUNCTIONS
// ============================================================================

// Validate user pointer is in user space
static inline bool validate_user_ptr(uint64_t ptr, size_t len)
{
	/* The whole range, overflow-safe (uaccess_range.h). */
	return user_range_ok(ptr, (uint64_t)len);
}

static inline int is_idle_task(const task_t *t)
{
	if (t == &g_idle_task)
		return 1;
	for (int i = 0; i < MAX_AP_IDLE; i++) {
		if (g_ap_idle_tasks[i] == t)
			return 1;
	}
	return 0;
}

static inline int is_bootstrap_task(const task_t *t)
{
	return t == &g_bootstrap_task;
}

/* The bootstrap (primordial kernel) task and the per-CPU idle tasks are the
 * kernel's own swapper-class contexts, not real processes.  Hide them from
 * process listings so tools like ps don't show them. */
int sched_task_hidden(const task_t *t)
{
	return t && (is_bootstrap_task(t) || is_idle_task(t));
}

/* Gone as far as anyone can observe: reaped by its parent's wait, or handed
 * to the reaper (a thread that exited, a zombie whose parent did not wait).
 * Only its memory is left to free, and that is the reaper's business -- it
 * runs later, and under load much later.  Process listings and lookups do
 * not show it: listed until the reaper got round to it, a child collected
 * by waitpid() stayed visible as a zombie for seconds, and an orphan that
 * init had long since reaped was "still there". */
int sched_task_released(const task_t *t)
{
	return t && (t->reaped || t->on_dead_queue);
}

/* Close every open fd on `task`.  Extracted from sched_mark_task_exited so
 * the same code can be re-used by dead_thread_reap() when the exit-path
 * was entered from IRQ context and had to defer the close (see the
 * fds_pending_close flag in struct task).  Callers MUST be in process
 * context — vfs_close → fat32_close → pagecache_flush_file may sleep on
 * the FAT32 sleeping mutex. */
static void task_close_open_files(task_t *task)
{
	if (!task)
		return;
	if (task->files) {
		/* The descriptors are owned by the SHARED files_struct, and the
		 * last thread to let go of it releases them.  The task's own
		 * fd_table[] was emptied when the table was promoted to shared
		 * (the CLONE_FILES path in sys_clone), so anything still in it
		 * is a stale duplicate of an entry the shared table already
		 * owns -- not a reference this task holds.
		 *
		 * What stood here RELEASED those entries and then called
		 * files_struct_put() as well, so every leftover was let go of
		 * twice: once here and once by the shared table.  With several
		 * threads of one process dying together -- which is what a
		 * fatal signal to a threaded program is -- that frees objects
		 * other threads are still using, and eventually the slab page
		 * itself goes back.  Observed as a kernel page fault in here
		 * reading an unmapped slab address while tearing down the
		 * second of three claws-mail threads.
		 *
		 * Clear them, do not release them.  Dropping a reference this
		 * task never owned cannot be made safe by ordering. */
		for (int i = 0; i < TASK_FDS_INLINE; i++) {
			if (task->fd_table[i]) {
				WARN_ON_ONCE(1); /* stale fd in a shared table */
				task->fd_table[i] = NULL;
			}
		}
		for (int i = 0; i < TASK_FD_CHUNKS; i++) {
			if (task->fd_ext[i]) {
				WARN_ON_ONCE(1); /* stale chunk, likewise */
				task->fd_ext[i] = NULL;
			}
		}
		{
			/* Dropped under its lock, so that somebody else
			 * holding this task's table (fds_lock() on it) is done
			 * with it first -- see fds_lock(). */
			files_struct_t *f = task->files;
			uint64_t ffl;

			spin_lock_irqsave(&f->lock, &ffl);
			__atomic_store_n(&task->files, NULL, __ATOMIC_RELEASE);
			spin_unlock_irqrestore(&f->lock, ffl);
			files_struct_put(f);
		}
	} else {
		fd_ext_release(task->fd_ext);
		for (int i = 0; i < TASK_FDS_INLINE; i++) {
			if (task->fd_table[i]) {
				uint64_t marker = (uint64_t)task->fd_table[i];
				if (marker >= 1 && marker <= 3) {
					task->fd_table[i] = NULL;
				} else if (IS_SOCKET_FD(task->fd_table[i])) {
					int idx = SOCKET_FD_IDX(
						task->fd_table[i]);
					task->fd_table[i] = NULL;
					sock_close(idx);
				} else if (unix_sock_is(task->fd_table[i])) {
					unix_socket_t *ufd =
						(unix_socket_t *)
							task->fd_table[i];
					task->fd_table[i] = NULL;
					unix_close(ufd);
				} else if (IS_EPOLL_FD(task->fd_table[i])) {
					int idx =
						EPOLL_FD_IDX(task->fd_table[i]);
					task->fd_table[i] = NULL;
					epoll_put(idx);
				} else if (pipe_is_end(task->fd_table[i])) {
					pipe_close_end((pipe_end_t *)task
							       ->fd_table[i]);
					task->fd_table[i] = NULL;
				} else {
					vfs_close(task->fd_table[i]);
					task->fd_table[i] = NULL;
				}
			}
		}
	}

	/* Demand paging: release the file references pinned by lazy
	 * file-backed regions.  The table belongs to the group leader --
	 * threads carry a stale copy of it without their own references (only
	 * fork adds a reference per copy), and task_mm_owner() routes every
	 * thread's lookups back to the leader's.
	 *
	 * So it can only be cleared once the LAST thread has gone, not merely
	 * when the leader has.  exit_group() makes the difference routine: the
	 * leader marks itself exited while the threads it just killed are
	 * still on their way out, and emptying the shared table there pulls
	 * the mappings out from under them.  Every fault they take afterwards
	 * finds no region covering the address and becomes a fatal signal --
	 * so each surviving thread paid a fault storm, a crash report and a
	 * park, on every exit of every threaded program. */
	{
		task_t *owner = task->group_leader ? task->group_leader : task;

		/* leader->group_ref is what keeps this pointer alive across the
		 * whole teardown; the check is belt and braces, so that a
		 * lifetime bug elsewhere leaks the table's file references
		 * instead of faulting on the free poison with a non-canonical
		 * address (which is unrecoverable, not a killable fault). */
		if (!task_ptr_ok(owner)) {
			WARN_ON_ONCE(1);
			kprintf("BUG: pid %d group_leader is unusable (%p) - mmap file refs leaked\n",
				task->id, (void *)owner);
			return;
		}

		if (owner->nr_threads != 0)
			return;

		/* A vfork child still running on this address space uses these
		 * records (task_mm_owner() routes it here): the last of the
		 * borrowers does the release instead (vfork_borrow_end()). */
		if (vfork_owner_owes_release(owner))
			return;

		/* The page tables these records describe.  Still in place: the
		 * address space is released later, in exit_mm_self() -- and for
		 * a thread the tables are the group's shared ones, the same the
		 * leader's records name, whichever task_t still holds the root
		 * (a leader that exited first has dropped its own by now). */
		uint64_t *pml4 = task->pml4;

		if (!pml4 && task->mm)
			pml4 = task->mm->pml4;
		if (!pml4)
			pml4 = owner->pml4;

		task_mm_regions_release_exit(task, owner, pml4);
	}
}

/* The release a process's region records owe at its end (see
 * task_close_open_files()): the last thread out does it, or -- when a vfork
 * child was still running on the address space then -- the last borrower
 * (vfork_borrow_end()). */
void task_mm_regions_release_exit(task_t *task, task_t *owner, uint64_t *pml4)
{
	for (uint32_t i = 0; i < owner->mmap_capacity; i++) {
		mmap_region_t *r = &owner->mmap_regions[i];
		vfs_file_t *f = NULL;
		/* asked while the record still names its file */
		bool wb = r->in_use && mm_region_writes_back(r);

		/* Take the reference OUT of the slot, atomically, and
		 * close only what this thread actually took.
		 *
		 * The table belongs to the leader and is shared, but
		 * the test above is `owner->nr_threads != 0' -- and
		 * several threads of one group exit at once, which is
		 * exactly what a fatal signal or exit_group() does.
		 * More than one of them observes the count at zero and
		 * every one of those runs this loop over the SAME
		 * table, with no lock.  Reading `r->file' and clearing
		 * it as two separate steps let two threads both see the
		 * same pointer and both release it: one reference,
		 * closed twice.  Seen as "vfs_close refcount underflow"
		 * on a file-backed mapping while a threaded program was
		 * exiting.
		 *
		 * An exchange makes the slot the arbiter: whoever swaps
		 * the pointer out owns it, everyone else gets NULL and
		 * skips.  No new lock, and it does not matter how many
		 * threads run this. */
		if (r->in_use)
			f = __atomic_exchange_n(&r->file, NULL,
						__ATOMIC_ACQ_REL);
		if (f) {
			/* Crash-abandon safety: if this task died
			 * holding the file's page-in flag (its exit was
			 * abandoned mid fault, e.g. a kernel oops), the
			 * fork-family faulters sharing the handle would
			 * spin forever.  Clear it while the file is
			 * still pinned by our reference. */
			if (f->pagein_busy &&
			    (f->pagein_owner == (int64_t)task->id ||
			     f->pagein_owner == (int64_t)owner->id)) {
				f->pagein_owner = -1;
				__atomic_clear(&f->pagein_busy,
					       __ATOMIC_RELEASE);
			}
			/* A shared file mapping: what the process
			 * stored into it goes to the file now, while
			 * its pages are still mapped -- by the one
			 * thread that took the file. */
			if (wb)
				mm_region_writeback_exit(pml4, r, f);
			vfs_close(f);
		}
		/* The file is not all a record holds.  A device
		 * mapping's record also pins the driver object behind
		 * it (mm_region_ref_hold/drop), and this loop, which
		 * took the file by hand, left that reference in the
		 * slot -- then cleared in_use, so mm_regions_free() at
		 * reap skipped the slot and nothing ever dropped it.
		 * Every GPU buffer a process still had mapped when it
		 * died stayed allocated for good: its pages, handles
		 * and descriptors correctly released, the object itself
		 * pinned by a record nobody would look at again.  A
		 * browser lost hundreds of megabytes of buffers per
		 * session that way (gem_stats: objects-live climbing
		 * with handles-held flat).
		 *
		 * The canonical drop takes the object out of the slot
		 * with the same exchange the file got above, so the
		 * threads racing this loop still release it once.
		 *
		 * With the page tables: the entries are about to go
		 * wholesale with the address space, never through
		 * munmap, so this is the last chance to read the dirty
		 * bits a watched mapping's writes left in them.  The
		 * harvest that used to sit in exit_mm_self() for this
		 * ran after this loop had emptied the records and never
		 * read anything. */
		if (r->in_use)
			mm_region_retire(r, pml4);
		r->in_use = false;
		r->lazy = false;
	}
	owner->mmap_tree.bytes = 0;
}

// Queue a dead thread for deferred reaping (called from sched_mark_task_exited)
static void dead_thread_queue(task_t *task)
{
	if (!task)
		return;
	/* on its way to being freed: gone for every pid lookup */
	task->reaped = true;
	uint64_t flags;
	spin_lock_irqsave(&g_dead_thread_lock, &flags);
	/* Reject duplicate insertions.  Two paths can both try to queue the
     * same zombie thread: (1) the deferred_zombie hand-off in
     * sched_schedule/sched_run_ready/sched_preempt when the thread exits
     * on its own CPU, and (2) sched_reparent_children when the thread's
     * parent is being torn down before dead_thread_reap got around to
     * processing the first queue entry.  Without this guard the second
     * reap pass would kfree() then dereference an already-freed task_t. */
	if (task->on_dead_queue) {
		spin_unlock_irqrestore(&g_dead_thread_lock, flags);
		return;
	}
	/* The list is threaded through the tasks themselves, so there is no
	 * capacity to exceed.  This was a 64-entry array that DROPPED anything
	 * past the end -- and a dropped task never reached sched_remove_task,
	 * so it never dropped its leader's group_ref, so that leader stayed
	 * "destroy_deferred" with its entire address space intact for the rest
	 * of the boot.  Two stress runs exiting threads in parallel overflowed
	 * it steadily; the memory went out in whole processes at a time. */
	task->dead_next = g_dead_head;
	g_dead_head = task;
	g_dead_thread_count++;
	task->on_dead_queue = true;
	spin_unlock_irqrestore(&g_dead_thread_lock, flags);
}

/* Deferred reap for waitpid: unlink the zombie from its parent (so a second
 * waitpid cannot return it again) and queue it for destruction on the
 * scheduling tail.  The synchronous sched_remove_task in waitpid cost 7-9 ms
 * per child: the exit path wakes the parent BEFORE the child has switched off
 * its CPU, so the parent's reap always entered the still-running spin (IPI +
 * pause loop), then paid a full TLB shootdown, the address-space destroy and
 * the kernel-stack free — all inside the wait.  All of that now runs in
 * dead_thread_reap (scheduling-tail context, IRQs on), where the child has
 * long since left its CPU. */
/* See the declaration in sched.h.  Both halves run under g_dead_thread_lock,
 * which is also where sched_remove_task() decides whether it may destroy a
 * task -- that shared lock is what makes the decision indivisible. */
bool sched_task_pin(task_t *t)
{
	uint64_t flags;
	bool ok;

	if (!t || !task_ptr_ok(t))
		return false;
	spin_lock_irqsave(&g_dead_thread_lock, &flags);
	ok = !t->condemned;
	if (ok)
		t->pin_count++;
	spin_unlock_irqrestore(&g_dead_thread_lock, flags);
	return ok;
}

void sched_task_unpin(task_t *t)
{
	uint64_t flags;
	bool hand_back = false;

	if (!t)
		return;
	spin_lock_irqsave(&g_dead_thread_lock, &flags);
	if (t->pin_count > 0 && --t->pin_count == 0 && t->destroy_deferred &&
	    !(t->group_leader == t && t->group_ref > 0)) {
		/* The destroy path gave up on it while we held it, and we are
		 * the last holder: hand it back, exactly as the group_ref drop
		 * in sched_remove_task() does. */
		t->destroy_deferred = false;
		if (!t->on_dead_queue) {
			t->dead_next = g_dead_head;
			g_dead_head = t;
			g_dead_thread_count++;
			t->on_dead_queue = true;
		}
		hand_back = true;
	}
	spin_unlock_irqrestore(&g_dead_thread_lock, flags);
	(void)hand_back;
}

void sched_defer_reap(task_t *child)
{
	if (!child)
		return;
	child->reaped = true;
	if (child->parent) {
		sched_remove_child(child->parent, child);
		child->parent = NULL;
	}
	dead_thread_queue(child);
}

#if MM_LEAK_INSTRUMENTATION
/* What is holding address spaces that should be gone.
 *
 * A leader whose destruction is postponed keeps EVERYTHING -- its address
 * space, its stacks, its page tables -- until the last thread releases its
 * group_ref.  If a thread never reaches destruction that wait never ends, and
 * the memory is unreachable but never freed.  Nothing distinguishes that from
 * a healthy idle system except these numbers.
 */
void sched_dump_task_leaks(void)
{
	unsigned long tasks = 0, zombies = 0, deferred = 0, deferred_refs = 0;
	unsigned long exited = 0;
	uint64_t flags;

	spin_lock_irqsave(&g_task_list_lock, &flags);
	for (task_t *t = g_task_list_head; t; t = t->next) {
		tasks++;
		if (t->state == TASK_ZOMBIE)
			zombies++;
		if (t->has_exited)
			exited++;
		if (t->destroy_deferred) {
			deferred++;
			deferred_refs += (unsigned long)t->group_ref;
		}
	}
	spin_unlock_irqrestore(&g_task_list_lock, flags);

	kprintf("=== task teardown ===\n");
	kprintf("  tasks on the list: %lu (%lu zombie, %lu exited)\n", tasks,
		zombies, exited);
	kprintf("  leaders waiting on threads (destroy_deferred): %lu, holding %lu group refs\n",
		deferred, deferred_refs);
	kprintf("  tasks abandoned as still-running: %lu\n",
		g_leak_still_running);
	kprintf("  dead-task queue depth: %d\n", g_dead_thread_count);
}
#endif /* MM_LEAK_INSTRUMENTATION */

// Reap all dead threads.  Called AFTER ctx_switch_asm when we are safely on a
// different kernel stack and can free the previous thread's stack.
static void dead_thread_reap(void)
{
	if (g_dead_thread_count == 0)
		return; // Fast path – no lock needed

	/* Not from inside another operation.  This runs on whatever task
	 * resumes from a switch, and that task may have gone to sleep in the
	 * middle of a filesystem or address-space operation, holding its
	 * locks.  A dead task's deferred close and mapping write-back would
	 * then enter the filesystem as that task -- the locks granted as its
	 * own nested holds, half-way through its own update.  The queue keeps:
	 * the next switch from a task holding nothing, or the idle loop, reaps
	 * it. */
	{
		task_t *cur = sched_current();

		if (cur && (__atomic_load_n(&cur->fs_held, __ATOMIC_RELAXED) > 0 ||
			    __atomic_load_n(&cur->fs_rdepth, __ATOMIC_RELAXED) > 0 ||
			    __atomic_load_n(&cur->sleep_locks_held, __ATOMIC_RELAXED) > 0 ||
			    __atomic_load_n(&cur->mm_rdepth, __ATOMIC_RELAXED) > 0))
			return;
	}

	task_t *list;

	uint64_t flags;
	spin_lock_irqsave(&g_dead_thread_lock, &flags);
	list = g_dead_head;
	g_dead_head = NULL;
		/* on_dead_queue stays TRUE for the whole destruction.  It used
         * to be cleared here, which reopened the exact double-free the
         * flag exists to prevent: between this unlock and the kfree in
         * sched_remove_task below (a window containing a TLB shootdown
         * and the address-space teardown), a concurrent
         * dead_thread_queue() for the same task — waitpid's
         * sched_defer_reap finding the child still linked, or
         * sched_reparent_children on a dying ancestor — saw the flag
         * clear, re-queued the task, and a later reap pass ran
         * sched_remove_task on the already-freed, page-poisoned task_t
         * (observed as a GPF on mm_struct_put(0xfeedface...) during the
         * pthread teststress).  Destruction is guaranteed from here, so
         * every later queue attempt must be a no-op; the flag is never
         * cleared again — the task_t is about to cease to exist. */
	g_dead_thread_count = 0;
	spin_unlock_irqrestore(&g_dead_thread_lock, flags);

	while (list) {
		task_t *dead = list;

		/* Read the link BEFORE destruction: sched_remove_task frees the
		 * task_t this points into. */
		list = dead->dead_next;
		dead->dead_next = NULL;
		/* If sched_mark_task_exited had to defer fd-closing because it
         * was called from IRQ context (signal_deliver_irq dispatching
         * SIG_DFL_TERM from the timer ISR — pagecache_flush_file would
         * otherwise sleep on the FAT32 mutex with IRQs disabled), do it
         * now.  dead_thread_reap is called from the scheduling-tail
         * paths in sched_schedule / sched_run_ready / sched_preempt
         * after ctx_switch_asm, when we're back on a normal task's
         * stack with IRQs enabled — sleeping is legal here. */
		if (dead) {
			/* If the task was killed while holding a filesystem-private
             * sleeping lock (e.g. SIGINT on curl while it was sleeping
             * inside fat32_write_impl, waiting on a USB MSD completion —
             * confirmed via the debug dump showing
             * "FAT32 io_lock: held=1 owner=<dead-tid>"), force-release it
             * BEFORE the deferred fd-close tries to reacquire it.  The
             * dead owner can never run fat32_io_unlock, so without this
             * the next fat32_close → pagecache_flush_file blocks forever
             * and every subsequent FS op (including execve reading
             * /bin/<cmd>) hangs.
             *
             * Only for a task that will not run again.  One that is
             * still executing its exit path -- reapable since its
             * has_exited, e.g. by its parent's waitpid() -- holds the
             * locks of the work it is doing there (the write-back of a
             * shared file mapping, a close) and gives them back itself:
             * taking them from it let another task into the filesystem
             * beside it and discarded its running transaction, which
             * left block bitmaps not matching their checksums.  It is
             * put back on the queue below (sched_remove_task()), and
             * its locks are seen to once it has parked. */
			if (!task_still_exiting(dead))
				vfs_release_locks_for_task(dead->id);

			/* The process's semaphore undo is not this task's to
			 * run: sched_mark_task_exited() ran it when the last
			 * thread of the process left.  Running it here as
			 * well undid the adjustments of a process that was
			 * still alive whenever one of its threads had died
			 * from interrupt context. */
			task_finish_deferred_close(dead);
		}
		sched_remove_task(dead);
	}
}

// ============================================================================
// ADDRESS SPACE SWITCHING
// ============================================================================

static void task_user_gs_switch(task_t *prev, task_t *next);

static inline void switch_address_space(task_t *prev, task_t *next)
{
	BUG_ON(next == NULL);
	WARN_ON_ONCE(
		next->privilege == TASK_USER &&
		next->kernel_stack_top ==
			0); /* user task has no kernel stack: syscall/interrupt would overwrite user stack */
	uint64_t *next_pml4 = next->pml4 ? next->pml4 : g_kernel_pml4;

	if (next->privilege == TASK_USER && next->kernel_stack_top != 0) {
		tss_set_kernel_stack(next->kernel_stack_top);
		this_cpu()->syscall_kernel_rsp = next->kernel_stack_top;
	} else {
		// Kernel task: use this CPU's pristine dedicated kernel stack
		// (captured at sched init).  The old code read the value BACK
		// from the TSS — i.e. whatever the last USER task set RSP0 to —
		// so a kernel task's gs:syscall_kernel_rsp and RSP0 pointed at
		// that user task's kernel stack: freed when it exits, and in
		// concurrent use when it runs on another CPU.
		uint64_t cpu_kernel_stack = g_kernel_task_krsp[this_cpu_id()];
		if (!cpu_kernel_stack)
			cpu_kernel_stack =
				tss_get_kernel_stack(); /* pre-init */
		tss_set_kernel_stack(cpu_kernel_stack);
		this_cpu()->syscall_kernel_rsp = cpu_kernel_stack;
	}

	// Compare against the ACTUAL hardware CR3, not prev->pml4.
	// After sched_mark_task_exited or cross-CPU SIGKILL, prev->pml4 may
	// be NULL while the real CR3 still holds the user PML4.  The old
	// comparison wrongly concluded "already on kernel PML4" and skipped
	// the switch, leaving a freed/stale PML4 in CR3.  When that page is
	// later recycled and zeroed, PML4[511] (kernel mapping) is wiped and
	// the next kernel instruction fetch causes a triple fault.
	uint64_t actual_cr3;
	__asm__ volatile("mov %%cr3, %0" : "=r"(actual_cr3));
	uint64_t next_phys = virt_to_phys(next_pml4);

	if ((actual_cr3 & ~0xFFFULL) != next_phys) {
		/* mm_switch_address_space() records which address space this
		 * CPU holds as part of loading it; see sched_mmu_track_enter. */
		mm_switch_address_space(next_pml4);
	} else {
		/* Already loaded.  Still record it: on this CPU's first pass
		 * the slot is zero, and an address space nobody admits to
		 * holding is one that gets invalidated nowhere. */
		sched_mmu_track_done(next_phys);
	}

	// Load TLS (FS base) for the next task
	if (next->privilege == TASK_USER) {
		task_load_tls(next);
	}
	task_user_gs_switch(prev, next);
}

/* ============================================================================
 * Which address space is this CPU using?
 *
 * Recorded so that invalidating one process's mappings can interrupt only the
 * CPUs that actually hold them -- usually none, once its last thread has left.
 * See the two slots in percpu.h for why there are two rather than one.
 *
 * Called around every CR3 load that changes address space, from
 * mm_switch_address_space(), which is the single point all of them go through.
 * Both are no-ops until SMP is up: the slots are only ever read by a shootdown,
 * and a shootdown on one CPU has nothing to do.
 * ========================================================================== */

void sched_mmu_track_enter(uint64_t pml4_phys)
{
	if (!sched_is_smp())
		return;
	/* Join the incoming set BEFORE the load: from here until the CR3 write
	 * retires this CPU is counted as holding both address spaces, which is
	 * the safe direction to be wrong in. */
	__atomic_store_n(&this_cpu()->mmu_incoming_pml4, pml4_phys,
			 __ATOMIC_SEQ_CST);
	__asm__ volatile("mfence" ::: "memory");
}

void sched_mmu_track_done(uint64_t pml4_phys)
{
	if (!sched_is_smp())
		return;
	/* Leave the outgoing set only AFTER the load has retired. */
	__atomic_store_n(&this_cpu()->mmu_active_pml4, pml4_phys,
			 __ATOMIC_SEQ_CST);
	__asm__ volatile("mfence" ::: "memory");
	__atomic_store_n(&this_cpu()->mmu_incoming_pml4, 0, __ATOMIC_SEQ_CST);
}

// ============================================================================
// GLOBAL TASK LIST MANAGEMENT
// ============================================================================
// The global list links every task (regardless of state) via task->next.
// Protected by g_task_list_lock.  Used for admin operations only.

void task_list_add(task_t *t)
{
	t->next = g_task_list_head;
	g_task_list_head = t;
	__atomic_fetch_add(&g_task_list_count, 1, __ATOMIC_RELAXED);
}

static void task_list_remove(task_t *t)
{
	if (!t)
		return;
	if (g_task_list_head == t) {
		g_task_list_head = t->next;
		t->next = NULL;
		__atomic_fetch_sub(&g_task_list_count, 1, __ATOMIC_RELAXED);
		return;
	}
	for (task_t *prev = g_task_list_head; prev; prev = prev->next) {
		if (prev->next == t) {
			prev->next = t->next;
			t->next = NULL;
			__atomic_fetch_sub(&g_task_list_count, 1,
					   __ATOMIC_RELAXED);
			return;
		}
	}
}

/* Crash-handler diagnostic: find the live task owning a given stack canary.
 * Called from __stack_chk_fail (IRQs off, possibly mid-crash) — must NOT take
 * g_task_list_lock.  The lock-free walk is bounded and pointer-validated so a
 * torn list at worst misses a match; it must never fault (a #PF here would
 * turn a parked false positive into a real crash).  no_stack_protector: this
 * runs while GS:104 is in a known-inconsistent state. */
__attribute__((no_stack_protector)) task_t *
sched_task_by_canary(uint64_t canary)
{
	int depth = 0;
	for (task_t *t = g_task_list_head; t && depth < 4096;
	     t = t->next, depth++) {
		if ((uint64_t)t < 0xffff800000000000ULL)
			break; /* dangling/torn pointer — stop, don't fault */
		if (t->stack_canary == canary)
			return t;
	}
	return NULL;
}

// ============================================================================
// PER-CPU RUN QUEUE MANAGEMENT
// ============================================================================
// Per-CPU run queues use task->rq_next for linkage.
// Only READY tasks live in a run queue.
// Caller MUST hold the target CPU's runqueue_lock.

/* ---- fair scheduling ------------------------------------------------------
 *
 * Fair scheduling on this kernel's linked-list run queues: every
 * task carries the processor time it has consumed (vruntime, in TSC ticks),
 * the queue is kept ordered by it, and the next task to run is the one that
 * has had the least.  A task that wakes from sleep has a stale, small
 * vruntime; it is placed at the queue's floor minus half a scheduling
 * latency, so it runs almost at once but cannot then hold the processor
 * against the tasks that were runnable all along.  A task that ran is
 * requeued with its time charged and lands behind them.
 *
 * What this replaced: first-in first-out queues with a fixed slice, where a
 * woken task went to the tail and nothing ran it before every task ahead of
 * it had used its slice.  With a handful of processor-bound threads on one
 * queue -- a browser decoding several videos in software -- each wake of a
 * thread that does short request/reply work cost the whole queue's worth of
 * slices, and a thread doing many such exchanges a second stopped for
 * seconds at a time while the machine was nowhere near saturated. */

#define SCHED_WAKEUP_GRAN_US 1000 /* how far ahead a runner may be before a wake preempts it */
#define SCHED_SLEEPER_BONUS_US 3000 /* how far ahead of the floor a waking task is placed */

static inline uint64_t sched_clock(void)
{
	return timer_rdtsc();
}

/* Microseconds in TSC ticks; the frequency is asked for once it is known. */
static uint64_t sched_us_to_ticks(uint64_t us)
{
	static uint64_t per_us;

	if (!per_us) {
		uint64_t hz = lapic_get_tsc_freq();

		per_us = hz ? hz / 1000000ULL : 1000ULL;
		if (!per_us)
			per_us = 1;
	}
	return per_us * us;
}

/* The queue's floor: the least vruntime among what competes for this
 * processor -- the running task and the first one queued -- and never
 * lower than it already was.  A floor that followed the running task alone
 * ran ahead of everything waiting, so a task waking under load was placed
 * behind all of them and waited out their slices as if the queue were
 * first-in first-out.
 *
 * The running task counts only while its vruntime is measured against this
 * queue: a wakeup on another processor may already have moved it to that
 * queue (and onto that queue's scale) in the moment between its blocking and
 * its switching away, and its value then says nothing about this floor.
 * Caller holds the run queue lock. */
static void sched_update_min_vruntime_locked(percpu_t *cpu, task_t *cur)
{
	uint64_t floor = cpu->min_vruntime;
	uint64_t v = floor;
	task_t *head = cpu->runqueue_head;
	int have_cur = cur && !is_idle_task(cur) && cur->on_cpu == cpu->cpu_id;

	lockdep_assert_held(&cpu->runqueue_lock);
	if (have_cur)
		v = cur->vruntime;
	if (head) {
		if (!have_cur || (int64_t)(head->vruntime - v) < 0)
			v = head->vruntime;
	} else if (!have_cur) {
		return;
	}
	/* never back: a floor that moved down would let a waking task in
	 * ahead of time it has not waited for */
	if ((int64_t)(v - floor) > 0)
		__atomic_store_n(&cpu->min_vruntime, v, __ATOMIC_RELAXED);
}

/* Load weights of the nice levels -20..19.  Each level is about 10 % of
 * processor time apart from the next (a factor of 1.25 between the
 * weights); nice 0 weighs SCHED_NICE_0_LOAD. */
static const uint32_t sched_prio_to_weight[40] = {
	/* -20 */ 88761, 71755, 56483, 46273, 36291,
	/* -15 */ 29154, 23254, 18705, 14949, 11916,
	/* -10 */ 9548,	 7620,	6100,  4904,  3906,
	/*  -5 */ 3121,	 2501,	1991,  1586,  1277,
	/*   0 */ 1024,	 820,	655,   526,   423,
	/*   5 */ 335,	 272,	215,   172,   137,
	/*  10 */ 110,	 87,	70,    56,    45,
	/*  15 */ 36,	 29,	23,    18,    15,
};

/* The vruntime a run of `delta' costs `t': delta * NICE_0_LOAD / weight.
 * Nice 0 (and an unset weight) costs exactly delta. */
static inline uint64_t sched_calc_delta_fair(uint64_t delta, const task_t *t)
{
	uint32_t w = t->sched_weight;

	if (w == 0 || w == SCHED_NICE_0_LOAD)
		return delta;
	/* 2^53 TSC ticks is weeks; the product cannot overflow below it. */
	if (delta < (1ULL << 53))
		return delta * SCHED_NICE_0_LOAD / w;
	return delta / w * SCHED_NICE_0_LOAD;
}

void sched_set_user_nice(task_t *t, int nice)
{
	if (!t)
		return;
	if (nice < SCHED_MIN_NICE)
		nice = SCHED_MIN_NICE;
	if (nice > SCHED_MAX_NICE)
		nice = SCHED_MAX_NICE;
	/* Charged at the old weight up to here, at the new one from the
	 * next charge on (the running task is charged by the processor it
	 * runs on; a single store each). */
	__atomic_store_n(&t->sched_nice, nice, __ATOMIC_RELAXED);
	__atomic_store_n(&t->sched_weight,
			 sched_prio_to_weight[nice - SCHED_MIN_NICE],
			 __ATOMIC_RELAXED);
}

/* Charge `cur' for the time since it was last charged.  Only the processor
 * running a task touches its vruntime while it runs, so no lock is needed
 * for that; the floor follows under the run queue lock, which the caller
 * holds. */
static void sched_update_curr(percpu_t *cpu, task_t *cur, uint64_t now)
{
	if (!cur || is_idle_task(cur))
		return;
	if (cur->exec_start && (int64_t)(now - cur->exec_start) > 0)
		cur->vruntime +=
			sched_calc_delta_fair(now - cur->exec_start, cur);
	cur->exec_start = now;
	sched_update_min_vruntime_locked(cpu, cur);
}

/* From the timer interrupt.  The run queue lock is only tried: this
 * processor may have been interrupted holding it, and a tick whose floor
 * update is skipped loses nothing the next one does not make up. */
void sched_tick_account(task_t *t)
{
	percpu_t *cpu = this_cpu();
	uint64_t flags;

	if (!cpu || !t || cpu->current_task != t || is_idle_task(t))
		return;
	flags = local_irq_save();
	if (spin_trylock(&cpu->runqueue_lock)) {
		sched_update_curr(cpu, t, sched_clock());
		spin_unlock(&cpu->runqueue_lock);
	} else {
		uint64_t now = sched_clock();

		if (t->exec_start && (int64_t)(now - t->exec_start) > 0)
			t->vruntime +=
				sched_calc_delta_fair(now - t->exec_start, t);
		t->exec_start = now;
	}
	/* A worker of a worker pool running one item for long without
	 * blocking stops counting as running (blk_work.c). */
	if (t->wq_worker)
		kblockd_worker_tick(t);
	local_irq_restore(flags);
}

/* Should the task just queued on `cpu' take the processor from what runs
 * there now?  Yes when the processor is
 * idle or its task is due off anyway, or when that task has had more than
 * a wakeup granularity of processor time beyond the newcomer's.  Otherwise
 * the newcomer waits for the slice to end, which is what keeps two tasks
 * handing each other work from switching on every exchange. */
static int sched_wakeup_preempts(percpu_t *cpu, task_t *task)
{
	task_t *cur;
	uint64_t now, cur_v;

	if (!cpu)
		return 1;
	cur = cpu->current_task;
	if (!cur || is_idle_task(cur))
		return 1;
	if (cur == task)
		return 0;
	if (cur->remaining_ticks == 0 || cur->need_resched)
		return 1;
	now = sched_clock();
	cur_v = cur->vruntime;
	if (cur->exec_start && (int64_t)(now - cur->exec_start) > 0)
		cur_v += sched_calc_delta_fair(now - cur->exec_start, cur);
	/* The granularity is processor time; on the newcomer's virtual
	 * clock it is that time scaled by the newcomer's weight (a heavier
	 * task's vruntime moves more slowly, so the same time is less of
	 * it).  Nice 0: unchanged. */
	return (int64_t)(cur_v - task->vruntime) >
	       (int64_t)sched_calc_delta_fair(
		       sched_us_to_ticks(SCHED_WAKEUP_GRAN_US), task);
}

/* The run queue is ordered by vruntime (see above). */
static void rq_enqueue_locked(percpu_t *cpu, task_t *task)
{
	lockdep_assert_held(&cpu->runqueue_lock);
	BUG_ON(cpu == NULL);
	BUG_ON(task == NULL);
	/* Diagnostic id: percpu structs are separately allocated, so pointer
	 * arithmetic against percpu_get(0) printed garbage; use the real id. */
	uint32_t cpu_id = cpu->cpu_id;

	/* A task whose task_t has been freed must never enter a queue: picking
	 * it later means restoring context (FPU state pointer included) from
	 * freed, reused memory -- a GPF at best, silent register corruption of
	 * an innocent process at worst.  The WARN names the enqueue that held
	 * the stale pointer; the refusal keeps the system alive. */
	if (task->alive_magic != TASK_MAGIC_ALIVE) {
		WARN_RATELIMIT(1,
			       "rq_enqueue: refusing task %p with magic %x (freed task_t?)",
			       (void *)task, task->alive_magic);
		return;
	}

	/* Already queued.  Refusing is right -- it is queued, so it will run --
	 * but only if it is REALLY queued.  If `on_rq' is set while the task is
	 * in no queue at all, refusing here throws the wakeup away and the task
	 * sleeps until something unrelated happens to kick it.  For a thread
	 * doing request/reply work that is a timer tick per exchange instead of
	 * microseconds, which is indistinguishable from "the network is slow".
	 *
	 * So say which case it is.  Walking the queues costs nothing on a path
	 * that is already broken and about to print, and it is the difference
	 * between a report that names the defect and one that only proves a
	 * defect exists: `linked=' 0 means a lost wakeup and a stranded task,
	 * non-zero means a genuine concurrent enqueue.  `owner=' says which
	 * lock actually protects on_rq, which is the field this whole scheme
	 * turns on -- if it is not cpu_id, the caller tested it under the wrong
	 * lock and that is the bug. */
	if (task->on_rq) {
		int linked = 0;
		uint32_t where = (uint32_t)-1;

		for (uint32_t i = 0; i < MAX_CPUS; i++) {
			percpu_t *p = percpu_get(i);

			if (!p)
				continue;
			/* Best effort, and bounded: this holds only THIS
			 * processor's lock (taking another here, while the
			 * caller holds ours, is a deadlock), and it is walking
			 * lists that are known to be inconsistent.  Validate
			 * every link and cap the walk so a corrupted list
			 * cannot fault or spin with interrupts off. */
			task_t *t = p->runqueue_head;

			for (int n = 0; task_ptr_ok(t) && n < 4096; n++) {
				if (t == task) {
					linked++;
					where = i;
					break;
				}
				t = t->rq_next;
			}
		}
		WARN_ON(task->on_rq); /* double-enqueue detected */
		kprintf("BUG: double-enqueue pid %d into cpu %u: owner=%u state=%d linked=%d on=%d len=%u\n",
			task->id, cpu_id, task->on_cpu, (int)task->state, linked,
			(int)where, cpu->runqueue_length);
		return;
	}
	if (cpu->runqueue_head == task || cpu->runqueue_tail == task) {
		/* The task says it is not queued, yet this queue still points
		 * at it: the flag and the list disagree.
		 *
		 * Refusing the enqueue -- which is what this did -- leaves the
		 * task in neither state.  It is not on a run queue, so nothing
		 * will run it, and the flag says it is not queued, so nothing
		 * will try again: it is stranded for the rest of the boot.
		 * For a kernel service thread that is one processor's softirq
		 * work stopping permanently, reported once and then silent.
		 *
		 * Repair the stale reference and queue it properly.  The list
		 * ends up consistent either way, and the task runs.  Whatever
		 * left the two out of step is a separate defect; the detail
		 * below is what identifies it, since the two cases have quite
		 * different causes -- a head reference means a dequeue that
		 * did not finish, a tail-only reference means an unlink that
		 * did not fix up the end of the list.
		 */
		WARN_ON_ONCE(1);
		kprintf("BUG: pid %d stale in cpu %u queue (head=%d tail=%d len=%u state=%d on_cpu=%u) - repairing\n",
			task->id, cpu_id, cpu->runqueue_head == task,
			cpu->runqueue_tail == task, cpu->runqueue_length,
			(int)task->state, task->on_cpu);

		/* Agree with the QUEUE, and touch nothing else.
		 *
		 * The queue already holds this task, so the cheapest correct
		 * thing is to mark it queued and let the next dequeue take it.
		 *
		 * What stood here spliced the task out and re-inserted it,
		 * which meant trusting rq_next on a list already known to be
		 * inconsistent -- and walking that list to find its end, with
		 * the runqueue lock held and interrupts off.  A stale link
		 * there is a walk through freed memory or a loop that never
		 * terminates, on the one code path whose whole purpose is to
		 * cope with the list being wrong.  Repairing a structure by
		 * reading the parts of it that are suspect is no repair. */
		task->on_rq = true;
		return;
	}
	if (task->state == TASK_RUNNING) {
		WARN_ON(task->state ==
			TASK_RUNNING); /* enqueuing RUNNING task: CPU accounting bug */
		kprintf("BUG: enqueue RUNNING pid %d cpu %u\n", task->id,
			cpu_id);
		return;
	}

	/* Make the ownership rule true by construction, here, at the one place
	 * every enqueue passes through.
	 *
	 * Everything that touches a queued task -- rq_remove(),
	 * sched_enqueue_ready(), the balancer -- finds it by way of `on_cpu',
	 * and reads or writes `on_rq' under the lock of the processor `on_cpu'
	 * names.  If a task is ever linked into one queue while `on_cpu' names
	 * another, that lock protects nothing: the field is then read with no
	 * synchronisation at all, and the task can be linked twice or unlinked
	 * from a list it was never on.
	 *
	 * Every caller already sets this correctly before calling, so this is a
	 * no-op for all of them -- which is the point.  It costs one store, it
	 * cannot be forgotten by a caller added later, and it repairs the state
	 * instead of leaving a queue and a flag disagreeing.
	 *
	 * It must come AFTER the checks above: those diagnose a task that is
	 * already queued somewhere, and repointing `on_cpu' first would hide
	 * which queue that was. */
	uint32_t prev_owner = task->on_cpu;

	task->on_cpu = cpu_id;

	/* Provenance, for rq_report_running_on_queue().  A handful of stores
	 * and a TSC read; "was it running" is asked of the processor it was
	 * recorded on and of this one only -- the two a task can be current
	 * on here -- not of every processor, which on a hot path would be a
	 * remote cache miss per CPU per enqueue. */
	{
		percpu_t *po = percpu_get(prev_owner);

		task->sched_enq_site =
			(uint64_t)(uintptr_t)__builtin_return_address(0);
		task->sched_enq_wake_site = task->sched_wake_site;
		task->sched_wake_site = 0;
		task->sched_enq_tsc = timer_rdtsc();
		task->sched_enq_cpu = (int32_t)cpu_id;
		task->sched_enq_state = (uint8_t)task->state;
		task->sched_enq_sp_zero = task->sp == 0;
		if (po && po->current_task == task)
			task->sched_enq_running_on = (int32_t)prev_owner;
		else if (cpu->current_task == task)
			task->sched_enq_running_on = (int32_t)cpu_id;
		else
			task->sched_enq_running_on = -1;
	}

	task->on_rq = true;
	/* Placement: a task that has been off the processor comes back with
	 * whatever vruntime it left with, which after a sleep is far below
	 * the floor.  It is brought up to the floor minus the sleeper bonus:
	 * ahead of everything runnable, but only by that much.  A task that
	 * ran until now is already above the floor and is left alone. */
	{
		uint64_t floor = cpu->min_vruntime -
				 sched_us_to_ticks(SCHED_SLEEPER_BONUS_US);

		if ((int64_t)(task->vruntime - floor) < 0)
			task->vruntime = floor;
	}
	/* In vruntime order; equal keys go behind those already queued. */
	{
		task_t **pp = &cpu->runqueue_head;

		while (*pp && (int64_t)((*pp)->vruntime - task->vruntime) <= 0)
			pp = &(*pp)->rq_next;
		task->rq_next = *pp;
		*pp = task;
		if (!task->rq_next)
			cpu->runqueue_tail = task;
	}
	cpu->runqueue_length++;
}

static task_t *rq_dequeue_locked(percpu_t *cpu)
{
	lockdep_assert_held(&cpu->runqueue_lock);
	BUG_ON(cpu == NULL);
	task_t *task = cpu->runqueue_head;
	if (task) {
		cpu->runqueue_head = task->rq_next;
		if (!cpu->runqueue_head) {
			cpu->runqueue_tail = NULL;
		}
		task->rq_next = NULL;
		task->on_rq = false;
		cpu->runqueue_length--;
		/* The least-run runnable task is leaving to run: the floor for
		 * everything that wakes from here on is its time. */
		if ((int64_t)(task->vruntime - cpu->min_vruntime) > 0)
			cpu->min_vruntime = task->vruntime;
		WARN_ON((long)cpu->runqueue_length <
			0); /* runqueue underflow */

		if (cpu->runqueue_head == task) {
			WARN_ON_ONCE(
				cpu->runqueue_head ==
				task); /* dequeued task still at runqueue_head: circular rq_next self-link */
			kprintf("BUG: circular list detected after dequeue pid %d!\n",
				task->id);
		}
	}
	return task;
}

/* A task whose sp == 0 is committed to a CPU (see the note above
 * ctx_switch_asm): every other CPU must refuse to resume it, and the refusal
 * puts it back on the queue so its owner can finish and hand it back.
 *
 * That is right while the condition is transient -- a switch in flight lasts
 * microseconds.  When it is not, the queue holds a task that can never be
 * picked, the CPU re-queues it on every tick, and the machine ends up with a
 * processor scheduling busily while running nothing but its idle task, for the
 * rest of the boot, without printing a thing.  Observed as a run queue stuck
 * at length 1 with an unchanging head while its CPU stays on idle.
 *
 * Count consecutive refusals and name the task once the count is far past
 * anything a switch in flight could explain.  This repairs nothing on purpose:
 * resuming a task whose stack another processor may still be using is the
 * corruption the sp == 0 rule exists to prevent.  It reports which task is
 * stuck and which CPU it is committed to -- what a fix needs, and what the
 * silent version never gave anyone.
 */
#define SCHED_SP0_REFUSAL_WARN 1000u

/* A task that is RUNNING was found on `cpu''s run queue, which nothing may
 * do: something queued it while it was executing.  Print what identifies
 * that enqueue -- who made it, from where, on which CPU and when, what the
 * task was doing then -- and where the task really is now.  Called with
 * `cpu''s run-queue lock held; printing from here is safe (a print with
 * interrupts off defers its console wake).  The first 16 in full, then
 * every 1000th. */
static void rq_report_running_on_queue(percpu_t *cpu, task_t *t)
{
	static int reports;
	int n = __atomic_fetch_add(&reports, 1, __ATOMIC_RELAXED);
	uint64_t now, per_us;
	int running_on = -1;
	uint32_t ncpus = smp_get_cpu_count();

	if (n >= 16 && (n % 1000) != 0)
		return;
	now = timer_rdtsc();
	per_us = lapic_get_tsc_freq() / 1000000;
	if (per_us == 0)
		per_us = 1;
	for (uint32_t i = 0; i < ncpus && i < MAX_CPUS; i++) {
		percpu_t *p = percpu_get(i);

		if (p && p->current_task == t) {
			running_on = (int)i;
			break;
		}
	}
	kprintf("BUG: running task on a run queue (report %d): pid %d tgid %d '%s', dequeued by cpu %u; recorded on_cpu %u, current on cpu %d; state %d sp %s need_resched %d affinity %llx exiting %d\n",
		n + 1, t->id, t->tgid, t->comm, cpu->cpu_id, t->on_cpu,
		running_on, (int)t->state, t->sp ? "saved" : "0",
		t->need_resched, (unsigned long long)t->cpu_affinity,
		(int)t->has_exited);
	kprintf("  enqueued %llu us ago onto cpu %d by %pS, woken via %pS; its state then %d, stack %s, current on cpu %d at that moment (-1: not on its recorded cpu or this one)\n",
		(unsigned long long)((now - t->sched_enq_tsc) / per_us),
		t->sched_enq_cpu, (void *)t->sched_enq_site,
		(void *)t->sched_enq_wake_site,
		(int)t->sched_enq_state,
		t->sched_enq_sp_zero ? "in use" : "saved",
		t->sched_enq_running_on);
	kprintf("  last dispatched %llu us ago on cpu %d; last switched out %llu us ago\n",
		(unsigned long long)((now - t->sched_run_tsc) / per_us),
		t->sched_run_cpu,
		(unsigned long long)((now - t->sched_off_tsc) / per_us));
}

static void rq_note_sp0_refusal(task_t *task)
{
	if (++task->sp0_refusals != SCHED_SP0_REFUSAL_WARN)
		return;
	WARN_ON_ONCE(1);
	kprintf("BUG: pid %d stuck unrunnable (sp=0) after %u refusals - committed to cpu %u, state %d, wchan %pS\n",
		task->id, task->sp0_refusals, task->on_cpu, (int)task->state,
		(void *)task->wchan_rip);
}

/* Unlink `task` from one CPU's run queue if it is linked there.  Returns 1
 * and clears the task's queue linkage on success, 0 if the task is not on
 * this queue.  The task's rq_next/on_rq must ONLY be touched when the task
 * was actually unlinked: clearing rq_next while the task is still chained in
 * some queue cuts that chain and permanently strands every task behind it. */
static int rq_try_unlink_locked(percpu_t *cpu, task_t *task)
{
	lockdep_assert_held(&cpu->runqueue_lock);
	int found = 0;
	if (cpu->runqueue_head == task) {
		cpu->runqueue_head = task->rq_next;
		if (!cpu->runqueue_head)
			cpu->runqueue_tail = NULL;
		found = 1;
	} else {
		for (task_t *prev = cpu->runqueue_head; prev;
		     prev = prev->rq_next) {
			if (prev->rq_next == task) {
				prev->rq_next = task->rq_next;
				if (cpu->runqueue_tail == task)
					cpu->runqueue_tail = prev;
				found = 1;
				break;
			}
		}
	}
	if (found) {
		task->rq_next = NULL;
		task->on_rq = false;
		cpu->runqueue_length--;
		WARN_ON((long)cpu->runqueue_length <
			0); /* rq_remove: runqueue length underflow */
	}
	return found;
}

// Remove a specific task from any run queue it might be on.
// Acquires the appropriate CPU's runqueue_lock.
/* Unlink `task` from every run queue, whatever on_rq claims.
 *
 * rq_remove() trusts on_rq and returns immediately when it is clear -- fine for
 * the ordinary paths, wrong for destruction.  A CPU that has just dequeued a
 * task has already cleared on_rq while still holding the pointer, and may put
 * it back (see the sp == 0 refusal).  Freeing on the strength of on_rq alone
 * therefore freed a task that was, or was about to be, linked.  Destruction
 * pays the full scan instead: it happens once per task and it is the only
 * moment where being wrong is unrecoverable. */
static void rq_remove_force(task_t *task)
{
	if (!task)
		return;
	for (uint32_t i = 0; i < MAX_CPUS; i++) {
		percpu_t *p = percpu_get(i);
		uint64_t flags;

		if (!p)
			continue;
		spin_lock_irqsave(&p->runqueue_lock, &flags);
		(void)rq_try_unlink_locked(p, task);
		spin_unlock_irqrestore(&p->runqueue_lock, flags);
	}
}

static void rq_remove(task_t *task)
{
	if (!task->on_rq)
		return;

	// Fast path: the queue named by on_cpu (the invariant case).
	percpu_t *cpu = percpu_get(task->on_cpu);
	if (cpu) {
		uint64_t flags;
		spin_lock_irqsave(&cpu->runqueue_lock, &flags);
		if (!task->on_rq) {
			// Race: already removed
			spin_unlock_irqrestore(&cpu->runqueue_lock, flags);
			return;
		}
		int found = rq_try_unlink_locked(cpu, task);
		spin_unlock_irqrestore(&cpu->runqueue_lock, flags);
		if (found)
			return;
	}

	/* on_rq is set but the task is not on on_cpu's queue — on_cpu is out
	 * of sync with the queue the task actually sits on.  Search all CPUs
	 * and unlink from wherever the task really is.  Do NOT blindly clear
	 * rq_next/on_rq: doing so on a still-chained task truncates that
	 * queue and strands the tasks linked behind it. */
	for (uint32_t i = 0; i < MAX_CPUS; i++) {
		percpu_t *p = percpu_get(i);
		if (!p)
			continue;
		uint64_t flags;
		spin_lock_irqsave(&p->runqueue_lock, &flags);
		int found = task->on_rq ? rq_try_unlink_locked(p, task) : 1;
		spin_unlock_irqrestore(&p->runqueue_lock, flags);
		if (found)
			return;
	}

	/* Not linked anywhere despite on_rq — stale flag (e.g. a concurrent
	 * dequeue finished after our first check).  Nothing to unlink. */
}

/* Does `t''s affinity mask bar it from processor `cpu'?  (0 = all allowed.) */
static inline int sched_cpu_excluded(const task_t *t, uint32_t cpu)
{
	return t->cpu_affinity && !(t->cpu_affinity & (1ULL << cpu));
}

/* The least loaded processor `t' may run on, other than `not_cpu', or NULL.
 * Queue lengths are read unlocked: a stale one costs a worse placement. */
static percpu_t *sched_allowed_cpu(const task_t *t, uint32_t not_cpu,
				   uint32_t *cpu_out)
{
	uint32_t ncpus = smp_get_cpu_count();
	percpu_t *best = NULL;

	for (uint32_t i = 0; i < ncpus && i < 64; i++) {
		percpu_t *p;

		if (i == not_cpu || sched_cpu_excluded(t, i))
			continue;
		p = percpu_get(i);
		if (!p || !p->idle_task)
			continue;
		if (!best || p->runqueue_length < best->runqueue_length) {
			best = p;
			*cpu_out = i;
		}
	}
	return best;
}

/* A task running where its affinity no longer allows it must leave at its
 * next switch, even with nothing else to run here: the idle task takes the
 * processor and rq_requeue_current_locked() hands the task on.  Not a task
 * inside its exit path -- that one is finished where it is. */
static inline int sched_must_leave(const task_t *t, uint32_t cpu)
{
	return sched_cpu_excluded(t, cpu) && !t->in_exit_path &&
	       !t->in_exit_teardown && !is_idle_task(t);
}

// Enqueue a READY task to its assigned CPU's run queue.
// If the target CPU is remote, send a reschedule IPI.
void sched_enqueue_ready(task_t *task)
{
	if (!task || is_idle_task(task))
		return;
	/* Who asked: recorded with the enqueue (rq_enqueue_locked). */
	task->sched_wake_site = (uint64_t)(uintptr_t)__builtin_return_address(0);

	/* THE OWNERSHIP RULE, which everything below exists to obey:
	 *
	 *   `on_rq' belongs to the run queue lock of the processor named by
	 *   `on_cpu', and `on_cpu' itself may only change while that same lock
	 *   is held (the migration below, and sched_balance_pull(), are the
	 *   only writers once a task is live -- both hold it).
	 *
	 * The consequence is easy to get wrong: `on_cpu' has to be READ before
	 * its lock can be taken, and the task can migrate in that window.  The
	 * lock then guards a different queue than the one the task is on, and
	 * `on_rq' is tested with nothing holding it still -- so two processors
	 * both read "not queued" and both link the task, or one of them finds
	 * `on_rq' already set once inside rq_enqueue_locked().  That is exactly
	 * what "BUG: double-enqueue pid N cpu M" was reporting: not a bad
	 * caller, but this function testing a field it did not own.
	 *
	 * Re-reading `on_cpu' after the lock is held closes it.  If it still
	 * names the processor whose lock we took, the task cannot move (moving
	 * it needs that lock), so the test-and-set of `on_rq' is atomic with
	 * respect to every other run queue operation.  If it does not, we
	 * locked the wrong processor: drop it and start again. */
	uint32_t target_cpu = task->on_cpu;

	for (int attempt = 0;; attempt++) {
		uint32_t owner_cpu = task->on_cpu;
		percpu_t *owner = percpu_get(owner_cpu);

		if (!owner) {
			/* No per-processor area to queue on: there is nothing
			 * safe to do here, and every line below dereferences
			 * it.  Reading through it anyway faults at a small
			 * address with interrupts off, which is reported as a
			 * stray user access from the kernel rather than as
			 * what it is. */
			owner_cpu = 0;
			owner = percpu_get(0);
			if (WARN_ON(owner == NULL))
				return;
			task->on_cpu = owner_cpu;
		}

		/* Put it where it can run NOW, not where it ran last.
		 *
		 * Waking a task onto the processor it last used is right when
		 * that processor is free -- its data is still in that cache.
		 * It is wrong when that processor is busy and others are idle:
		 * the task then waits behind whatever is running, which for two
		 * threads passing work back and forth means they share one
		 * processor and take turns by timeslice while the rest of the
		 * machine does nothing.  A request and its reply then cost
		 * timer ticks instead of microseconds.
		 *
		 * Decided before the locks are taken, deliberately.  It reads
		 * other processors' queue lengths, which nothing here can hold
		 * still anyway; a stale answer costs a worse placement, never
		 * correctness, because the decision is re-validated under the
		 * locks below before anything is written.  After too many
		 * retries, stop trying to move it -- a placement is not worth
		 * spinning for, and staying put always has a valid lock order. */
		uint32_t dest_cpu = owner_cpu;
		percpu_t *dest = owner;

		/* A task woken while it is still on its processor -- between
		 * publishing its blocked state and switching away -- stays
		 * there.  It has not left: queued on its own processor it is
		 * found again by the very switch it is about to make and keeps
		 * running, with nothing to migrate.  Moved elsewhere, it would
		 * be queued on another processor while still executing here,
		 * its vruntime carried onto that queue's scale while this
		 * processor still charges it, and every processor that picked
		 * it before the switch finished would have to refuse it. */
		int still_on_cpu = owner->current_task == task || task->sp == 0;

		if (g_smp_initialized && !task->on_rq && !still_on_cpu && attempt < 16) {
			/* "Free" means nothing queued AND nothing running but
			 * the idle task.  A running task is not on its own run
			 * queue, so queue length alone calls a fully occupied
			 * processor free -- which is how a thread waking the
			 * thread it is talking to kept landing on top of
			 * itself. */
			task_t *src_cur = owner->current_task;
			int src_busy = owner->runqueue_length > 0 ||
				       (src_cur && !is_idle_task(src_cur));
			/* Its affinity bars it from where it last ran (the
			 * mask changed while it slept): it has to go, busy
			 * or not. */
			int barred = sched_cpu_excluded(task, owner_cpu);

			if (src_busy || barred) {
				uint32_t ncpus = smp_get_cpu_count();

				for (uint32_t i = 0; i < ncpus; i++) {
					percpu_t *cand;
					task_t *cand_cur;

					if (i == owner_cpu)
						continue;
					/* A task pinned to a set of processors
					 * may only go to one of them. */
					if (task->cpu_affinity &&
					    !(task->cpu_affinity & (1ULL << i)))
						continue;
					cand = percpu_get(i);
					if (!cand || cand->runqueue_length != 0)
						continue;
					cand_cur = cand->current_task;
					if (cand_cur && !is_idle_task(cand_cur))
						continue; /* busy running */
					dest_cpu = i;
					dest = cand;
					break;
				}
				if (barred && dest == owner) {
					/* No free allowed processor: the
					 * least loaded allowed one. */
					uint32_t c = owner_cpu;
					percpu_t *p = sched_allowed_cpu(
						task, owner_cpu, &c);

					if (p) {
						dest_cpu = c;
						dest = p;
					}
				}
			}
		}

		/* Lock the owner, and the destination too when they differ.
		 * Always lowest processor number first, so two wakeups moving
		 * tasks in opposite directions cannot each hold what the other
		 * wants. */
		percpu_t *lo = owner, *hi = NULL;
		uint64_t flags, flags2 = 0;

		if (dest != owner) {
			lo = (owner_cpu < dest_cpu) ? owner : dest;
			hi = (owner_cpu < dest_cpu) ? dest : owner;
		}

		spin_lock_irqsave(&lo->runqueue_lock, &flags);
		if (hi)
			spin_lock_irqsave(&hi->runqueue_lock, &flags2);

		/* The window is closed here: if the task moved while we were
		 * taking these, we hold the wrong queue and know nothing about
		 * `on_rq'.  Drop everything and start over rather than write
		 * through a lock that does not cover the field. */
		if (task->on_cpu != owner_cpu) {
			if (hi)
				spin_unlock_irqrestore(&hi->runqueue_lock,
						       flags2);
			spin_unlock_irqrestore(&lo->runqueue_lock, flags);
			if (attempt > 1000) {
				WARN_ON_ONCE(1);
				kprintf("BUG: pid %d migrates faster than it can be queued - giving up\n",
					task->id);
				return;
			}
			continue;
		}

		if (!task->on_rq && task->state == TASK_READY) {
			if (dest != owner) {
				/* vruntime is relative to a queue's floor:
				 * carry the distance from one floor to the
				 * other when a task changes queues. */
				task->vruntime += dest->min_vruntime -
						  owner->min_vruntime;
				task->on_cpu = dest_cpu;
			}
			rq_enqueue_locked(dest, task);
			target_cpu = dest_cpu;
		} else {
			/* Already queued, or no longer runnable.  Either way
			 * there is nothing to do, and it is NOT an error: a
			 * task can be woken by two paths at once, and the
			 * second one arriving to find the first has done its
			 * work
			 * is the ordinary case. */
			target_cpu = owner_cpu;
		}

		if (hi)
			spin_unlock_irqrestore(&hi->runqueue_lock, flags2);
		spin_unlock_irqrestore(&lo->runqueue_lock, flags);
		break;
	}

	/* Take the processor from the running task only when the newcomer
	 * has earned it (sched_wakeup_preempts); otherwise it sits at the
	 * front of the queue and runs when the slice ends. */
	if (!sched_wakeup_preempts(percpu_get(target_cpu), task))
		return;
	// If enqueued to a remote CPU, send IPI to wake it from HLT
	if (g_smp_initialized && target_cpu != this_cpu_id()) {
		smp_send_reschedule(target_cpu);
		return;
	}

	/* Woken onto the processor we are running on: ask for a switch rather
	 * than letting it wait for the next timer interrupt.
	 *
	 * Without this a task woken locally sits on the runqueue until the
	 * running task's slice expires -- tens of milliseconds for what should
	 * take microseconds.  The waker is usually about to block anyway (it
	 * just handed over the data), so this mostly costs nothing; when the
	 * waker keeps running, it gives up the processor at the next
	 * opportunity instead of holding it to the end of its slice. */
	{
		task_t *cur = sched_current();

		/* Including when `cur' is the idle task -- especially then.
		 *
		 * This used to skip it, which is exactly backwards: a
		 * processor running its idle task is the one with nothing
		 * better to do.  The wake that matters is the LOCAL one, where
		 * no IPI is sent because the target processor is this one: the
		 * idle task wakes somebody (the reaper in its own loop does),
		 * the flag is suppressed, and the idle loop goes back to hlt
		 * with a runnable task sitting on its queue.  Nothing rescues
		 * it -- the queue head never moves and that processor stays on
		 * idle indefinitely.  Seen as a run queue stuck at length 1
		 * with an unchanging head while its CPU accumulates context
		 * switches, and, when the stranded task was ksoftirqd, as the
		 * network quietly stopping: NET_RX raised, nothing left to
		 * service it, and a page load that halts part-way.
		 *
		 * The reference does the same thing without the exception --
		 * the idle scheduling class asks for a reschedule
		 * unconditionally when anything becomes runnable. */
		if (cur && cur != task)
			cur->need_resched = 1;
	}
}

/* Put the outgoing task back on a run queue -- which is not always this one.
 *
 * Called by all three switch paths with this processor's run queue lock held,
 * just before they switch away from `cur'.  Returns NULL when it is done, or
 * the task when the caller must finish the job by handing it to
 * sched_enqueue_ready() AFTER dropping the lock.
 *
 * `on_rq' is protected by the run queue lock of the processor named in
 * `on_cpu'.  While this task was running here it could have been woken by
 * another processor -- the "mark myself BLOCKED, then call the scheduler"
 * window that every kernel service thread has -- and that wakeup claims it
 * READY and queues it on the processor `on_cpu' names, which need not be this
 * one.  Linking it into this queue as well is the double-enqueue that
 * rq_enqueue_locked() reports: "owner=0 linked=1", owned by and already linked
 * on processor 0, being queued a second time by processor 4.
 *
 * Doing nothing in that case is NOT safe, and assuming it was is what stopped
 * the network: `on_cpu' naming another processor proves that processor OWNS the
 * task, not that it has it queued.  A task pinned to a processor it is not
 * currently queued on -- which is how a service thread looks between being
 * created and first being woken -- was then dropped from every run queue at its
 * first preemption, with nothing left to enqueue it and nothing to wake, since
 * a wakeup only ever finds a task through its channel or its queue.  ksoftirqd
 * went that way, and with it the only context that drains the network receive
 * softirq, so a DHCP reply sat in the receive queue and no address was ever
 * configured.
 *
 * sched_enqueue_ready() is the one path that can queue a task onto a processor
 * that is not this one: it takes the OWNER's lock, re-reads `on_cpu' under it,
 * and enqueues only if the task really is on no queue.  A no-op when a waker
 * got there first, and the recovery when nobody did.  It is called after the
 * lock is dropped because it takes another run queue lock of its own, and this
 * one is already held. */
static task_t *rq_requeue_current_locked(percpu_t *cpu, task_t *cur)
{
	lockdep_assert_held(&cpu->runqueue_lock);
	BUG_ON(cpu == NULL);
	BUG_ON(cur == NULL);

	/* Still inside its own exit path: it MUST run again, whatever its exit
	 * state says.  READY rather than left as ZOMBIE because rq_enqueue
	 * refuses anything else -- and waitpid() looks at has_exited, not the
	 * state, so the parent can still find it.  sched_exit_park() puts the
	 * state back once the task is genuinely finished. */
	if (cur->in_exit_path || cur->in_exit_teardown) {
		if (cur->on_rq || is_idle_task(cur))
			return NULL;
		cur->state = TASK_READY;
		if (cur->on_cpu == cpu->cpu_id) {
			rq_enqueue_locked(cpu, cur);
			return NULL;
		}
		return cur;
	}
	if (cur->has_exited || is_idle_task(cur) || cur->on_rq)
		return NULL;
	if (cur->state != TASK_READY && cur->state != TASK_RUNNING)
		return NULL;

	cur->state = TASK_READY;
	if (cur->on_cpu == cpu->cpu_id && sched_must_leave(cur, cpu->cpu_id)) {
		/* Its affinity bars it from this processor: hand it to one it
		 * may use.  `on_cpu' may change here -- the lock it names is
		 * held (see the ownership rule at sched_enqueue_ready) -- and
		 * the vruntime moves from this queue's scale to that one's.
		 * Its stack pointer is still 0 until the switch below saves
		 * it, so the destination refuses it until then. */
		uint32_t dest_cpu = cpu->cpu_id;
		percpu_t *dest = sched_allowed_cpu(cur, cpu->cpu_id, &dest_cpu);

		if (dest) {
			cur->vruntime +=
				__atomic_load_n(&dest->min_vruntime,
						__ATOMIC_RELAXED) -
				cpu->min_vruntime;
			cur->on_cpu = dest_cpu;
			return cur;
		}
	}
	if (cur->on_cpu == cpu->cpu_id) {
		rq_enqueue_locked(cpu, cur);
		return NULL;
	}
	return cur;
}

/* Can the task that is switching away keep running?  One that is ready or
 * running can, an exited one cannot.  For a preemption also a task finishing
 * its exit path (rq_requeue_current_locked puts it back whatever its state
 * says), and one that has published a blocked state but not yet switched
 * away: being preempted is not its going to sleep -- it is still on its way
 * to the scheduler, and the wait it is entering re-checks its condition when
 * it gets there. */
static int sched_prev_runnable(const task_t *cur, int preempt)
{
	if (!cur || is_idle_task(cur))
		return 0;
	if (preempt && (cur->in_exit_path || cur->in_exit_teardown))
		return 1;
	if (cur->has_exited)
		return 0;
	if (cur->state == TASK_READY || cur->state == TASK_RUNNING)
		return 1;
	return preempt && cur->state == TASK_BLOCKED;
}

// ============================================================================
// TASK INITIALIZER HELPER
// ============================================================================

static uint32_t g_next_login_session = 1;

uint32_t sched_new_login_session(void)
{
	uint32_t id;

	do
		id = __atomic_fetch_add(&g_next_login_session, 1,
					__ATOMIC_RELAXED);
	while (id == TASK_LOGIN_UNSET || id == 0);
	return id;
}

static void task_init_common(task_t *t)
{
	BUG_ON(t == NULL);
	/* No descriptor past the built-in slots, the default limits, and
	 * no parent-death signal. */
	for (int i = 0; i < TASK_FD_CHUNKS; i++)
		t->fd_ext[i] = NULL;
	task_rlimit_defaults(t);
	t->pdeath_signal = 0;
	t->oom_score_adj = 0;
	t->oom_score_adj_min = 0;
	t->pdeath_creator_id = 0;
	t->pdeath_creator_inc = 0;
	t->pdeath_pending = false;
	t->next = NULL;
	t->rq_next = NULL;
	t->on_rq = false;
	t->syscall_unix_ref = NULL;
	t->on_cpu = 0;
	t->cpu_affinity = 0; // 0 = allowed on all CPUs
	t->user_stack_top = 0;
	t->kernel_stack_top = 0;
	t->kernel_stack_base = NULL;
	t->kthread_stack = 0;
	t->kthread_stack_size = 0;
	t->pgid = 0;
	t->sid = 0;
	t->ctty = NULL;
	t->login_uid = TASK_LOGIN_UNSET;
	t->login_session = TASK_LOGIN_UNSET;
	t->wait_next = NULL;
	t->wait_channel = NULL;
	t->wakeup_tick = 0;
	t->fs_rdepth = 0;
	t->fs_held = 0;
	t->sleep_locks_held = 0;
	t->user_fault_frame = NULL;
	t->ptrace_stop_has_siginfo = 0;
	t->ptrace_stop_is_group = 0;
	t->need_resched = 0;
	t->remaining_ticks = SCHED_TIME_SLICE;
	t->vruntime = 0;
	t->exec_start = 0;
	t->preempt_frame = NULL;
	t->parent = NULL;
	t->first_child = NULL;
	t->next_sibling = NULL;
	t->exit_code = 0;
	t->has_exited = false;
	t->exit_lock = 0;
	t->is_fork_child = false;
	signal_init_task(t);
	t->comm[0] = '\0';
	t->cmdline[0] = '\0';
	t->environ[0] = '\0';
	t->start_tick = timer_ticks();
	t->utime_us = 0;
	t->stime_us = 0;
	t->fs_cwd = NULL; /* "/" (task_path.h) */
	t->fs_root = NULL;
	t->fs = NULL; /* its own context, in the fields above */
	// Credentials policy (mirrors the conventional inheritance model):
	//   - kernel tasks (bootstrap/idle/kernel threads) run with privileged
	//     (root) credentials — they execute kernel code with full access;
	//   - a fresh USER task inherits the credentials of the task that spawned
	//     it (so it is NEVER silently born privileged).
	// The primordial boot task (no creator yet) is the sole root origin.
	// fork()/clone() do not pass through here — they copy the parent task
	// wholesale (cred included), which is the inheritance path for normal
	// process creation.
	if (t->privilege == TASK_USER) {
		task_t *creator = sched_current();
		if (creator) {
			t->cred = creator->cred; // inherit the spawning task
			t->umask = task_umask(creator);
		} else {
			cred_init_root(&t->cred); // no creator yet (early boot)
			t->umask = 0022;
		}
	} else {
		cred_init_root(&t->cred); // privileged kernel context
		t->umask = 0022;
	}
	/* Dumpable until an execve raises this task's privileges through a
	 * set-id bit.  A fresh task has executed nothing, so nothing has. */
	t->dumpable = 1;

	/* Untraced, and stamped with an incarnation so a later tracer link to
	 * this pid can tell this task from whatever reuses the number. */
	t->tracer_pid = 0;
	t->tracer_incarnation = 0;
	t->ptrace_options = 0;
	t->ptrace_syscall_trace = 0;
	t->ptrace_in_syscall = 0;
	t->ptrace_stopped = 0;
	t->ptrace_stop_signo = 0;
	t->ptrace_event = 0;
	t->ptrace_msg = 0;
	t->ptrace_exiting = 0;
	t->ptrace_notify_seq = 0;
	/* No executable yet: a task that has not exec'd has no path to report,
	 * and an uninitialised one would be handed to a debugger as a filename
	 * to open. */
	t->fs_exe = NULL;
	t->syscall_regs_valid = 0;
	t->syscall_frame = NULL;
	t->incarnation = task_next_incarnation();
	for (int i = 0; i < TASK_FDS_INLINE; i++)
		t->fd_table[i] = NULL;
	t->brk_start = 0;
	t->brk = 0;
	t->mmap_base = 0;
	t->mmap_ceiling = 0;
	t->mmap_low_offset = 0;
	/* The table is allocated, not inlined, so it starts empty by
	 * construction.  A task that cannot get one still runs: the first
	 * mmap() retries the allocation and fails with ENOMEM if it cannot. */
	t->mmap_regions = NULL;
	t->mmap_capacity = 0;
	mm_regions_reset(t);
	mm_regions_init(t);
	/* One address-space lock per task_t; only the group leader's is ever
	 * taken (see task_mm_owner), but every task_t carries an initialised
	 * one so a thread that is later promoted to leader has a valid lock. */
	mm_rwsem_init(&t->mmap_lock, "mmap_lock");
	t->mm_rdepth = 0;
	t->mm_close_later = NULL;

	// Thread group support
	t->tgid = t->id; // Will be set properly after id is assigned
	t->group_leader = t; // Initially points to self
	t->thread_group_next = t; // Circular list of one
	t->thread_group_prev = t;
	t->nr_threads = 1;
	t->group_ref = 0;
	t->dead_next = NULL;
	t->in_exit_teardown = false;
	t->in_exit_path = false;
	task_fpu_init(t);
	t->destroy_deferred = false;
	t->group_exit_code = 0;
	t->group_exiting = false;
	task_group_exec_fields_reset(t);
	t->exit_signal = SIGCHLD; // Default for processes

	// CLONE_CHILD_CLEARTID support
	t->clear_child_tid = NULL;
	t->set_child_tid = NULL;

	// Per-task stack canary: unique per task, loaded into GS:104 on every
	// context switch so the task sees its own canary on any CPU.
	t->stack_canary = generate_stack_canary();

	// TLS support
	t->fs_base = 0;
	t->gs_base = 0;

	// Robust futex support
	t->robust_list = NULL;
	t->robust_list_len = 0;

	// Shared structures (NULL = use legacy per-task fields)
	t->mm = NULL;
	t->files = NULL;
	t->sighand = NULL;
}

// ============================================================================
// SCHEDULER INITIALISATION
// ============================================================================

void sched_init(void)
{
	g_kernel_pml4 = mm_get_current_address_space();
	g_default_kernel_stack = tss_get_kernel_stack();

	// Bootstrap task (kernel main loop, always CPU 0)
	mm_memset(&g_bootstrap_task, 0, sizeof(task_t));
	g_bootstrap_task.alive_magic = TASK_MAGIC_ALIVE;
	g_bootstrap_task.sp = 0;
	g_bootstrap_task.pml4 = NULL;
	g_bootstrap_task.entry = 0;
	g_bootstrap_task.arg = 0;
	g_bootstrap_task.state = TASK_RUNNING;
	g_bootstrap_task.privilege = TASK_KERNEL;
	g_bootstrap_task.id =
		sched_alloc_task_id(); /* kernel bootstrap task; never PID 0 */
	task_init_common(&g_bootstrap_task);
	// The bootstrap task is already running: stack frames already contain the
	// current per-CPU canary.  Inherit it so epilogue checks keep passing.
	g_bootstrap_task.stack_canary = this_cpu()->stack_canary;
	g_bootstrap_task.on_cpu = 0;
	// Name the bootstrap/kernel task
	mm_memcpy(g_bootstrap_task.comm, "kernel", 7);

	// Legacy pre-SMP current
	g_current = &g_bootstrap_task;

	// Add bootstrap to global task list
	task_list_add(&g_bootstrap_task);

	// Create BSP idle task
	sched_add_task(idle_entry, 0, g_idle_stack, sizeof(g_idle_stack));
	// Name the BSP idle task (conventional Unix naming)
	mm_memcpy(g_idle_task.comm, "kernel idle/0", 14);

	kprintf("Preemptive scheduler initialized (time slice=%d ticks)\n",
		SCHED_TIME_SLICE);
}

/* pin_cpu < 0 places the thread wherever there is room; otherwise it is bound
 * to that processor.  The binding is established HERE, before the thread is
 * queued, because `on_cpu' names the run queue that owns the task: writing it
 * afterwards leaves it naming one processor while the task is linked on
 * another, and every rule in this file then protects the wrong queue.  There is
 * no window in which a caller could do it itself -- the task is runnable and
 * another processor may already be running it by the time this returns. */
static task_t *sched_add_kthread(task_entry_t entry, void *arg, void *stack_mem,
				 size_t stack_size, int pin_cpu)
{
	BUG_ON(entry == NULL);
	BUG_ON(stack_mem == NULL);
	BUG_ON(stack_size < 128);
	if (!entry || !stack_mem || stack_size < 128)
		return NULL;

	int is_idle = (entry == idle_entry);
	task_t *t = is_idle ? &g_idle_task : (task_t *)kalloc(sizeof(task_t));
	if (!t)
		return NULL;

	// Set up kernel stack with return to task_trampoline.  The zero slot
	// stands for the return address a `call' would have pushed: the
	// trampoline is a C function and is entered by ctx_switch_asm's `ret',
	// so without it the thread would run every function 8 bytes off the
	// 16-byte stack alignment the calling convention guarantees (aligned
	// vector spills in the SIMD code then fault).  It also ends stack walks.
	uint64_t *sp = (uint64_t *)((uint8_t *)stack_mem + stack_size);
	sp = (uint64_t *)((uint64_t)sp & ~0xFUL);
	*(--sp) = 0; // the trampoline's return address (never used)
	*(--sp) = (uint64_t)task_trampoline;
	// RFLAGS for ctx_switch_asm's popfq.  IF MUST be set: task_trampoline
	// never returns to the scheduling function, so it never reaches the
	// post-switch sti — it calls the task body directly.  With IF clear a
	// fresh kernel thread would run (and hlt) with interrupts off forever.
	*(--sp) = 0x202; // RFLAGS: reserved bit 1 + IF
	*(--sp) = 0; // rbp
	*(--sp) = 0; // rbx
	*(--sp) = 0; // r12
	*(--sp) = 0; // r13
	*(--sp) = 0; // r14
	*(--sp) = 0; // r15

	mm_memset(t, 0, sizeof(task_t));
	/* Stamp AFTER the zeroing wipes the struct -- stamping at kalloc time
	 * was erased right here, and every new task was then refused by the
	 * enqueue liveness gate (boot hung with "magic 0" warnings). */
	t->alive_magic = TASK_MAGIC_ALIVE;
	t->sp = sp;
	t->pml4 = NULL;
	t->entry = entry;
	t->arg = arg;
	t->state = TASK_READY;
	t->privilege = TASK_KERNEL;
	t->id = sched_alloc_task_id();
	task_init_common(t);
	t->kthread_stack = (uint64_t)stack_mem;
	t->kthread_stack_size = stack_size;
	t->on_cpu = 0; // Default to BSP
	if (pin_cpu >= 0 && pin_cpu < MAX_CPUS) {
		t->on_cpu = (uint32_t)pin_cpu;
		t->cpu_affinity = (1ULL << pin_cpu);
	}

	// Add to global task list
	task_list_add(t);

	// For idle task: don't add to run queue (it's the fallback)
	// For normal tasks: enqueue to run queue if SMP is ready
	if (!is_idle && g_smp_initialized) {
		if (pin_cpu < 0)
			t->on_cpu = percpu_find_least_loaded_cpu();
		t->state = TASK_READY;
		/* Honours cpu_affinity, so a pinned thread is queued on the
		 * processor it is pinned to and stays there. */
		sched_enqueue_ready(t);
	}
	return t;
}

task_t *sched_add_task(task_entry_t entry, void *arg, void *stack_mem,
		       size_t stack_size)
{
	return sched_add_kthread(entry, arg, stack_mem, stack_size, -1);
}

task_t *sched_add_task_on_cpu(task_entry_t entry, void *arg, void *stack_mem,
			      size_t stack_size, uint32_t cpu)
{
	WARN_ON_ONCE(cpu >= MAX_CPUS);
	if (cpu >= MAX_CPUS)
		return NULL;
	return sched_add_kthread(entry, arg, stack_mem, stack_size, (int)cpu);
}

task_t *sched_add_user_task(task_entry_t entry, void *arg, uint64_t *pml4,
			    uint64_t user_stack, uint64_t kernel_stack)
{
	BUG_ON(entry == NULL || pml4 == NULL);
	(void)kernel_stack;
	if (!entry || !pml4)
		return NULL;

	task_t *t = (task_t *)kalloc(sizeof(task_t));
	if (!t)
		return NULL;

	uint8_t *k_stack_mem =
		(uint8_t *)mm_alloc_guarded_kstack(KERNEL_STACK_SIZE);
	if (!k_stack_mem) {
		kfree(t);
		return NULL;
	}

	uint64_t k_stack_top =
		((uint64_t)(k_stack_mem + KERNEL_STACK_SIZE)) & ~0xFUL;
	uint64_t *k_sp = (uint64_t *)k_stack_top;

	// IRET frame
	*(--k_sp) = 0x1B; // SS
	*(--k_sp) = user_stack; // RSP
	*(--k_sp) = 0x202; // RFLAGS (IF)
	*(--k_sp) = 0x23; // CS
	*(--k_sp) = (uint64_t)entry; // RIP
	// Callee-saved registers
	*(--k_sp) = (uint64_t)user_mode_iret_trampoline;
	// RFLAGS for ctx_switch_asm's popfq; matches the IF=1 a fresh task used to
	// inherit from the switching path's sti.  The iretq below then loads the
	// user RFLAGS pushed above, so this only covers the trampoline itself.
	*(--k_sp) = 0x202; // RFLAGS: reserved bit 1 + IF
	*(--k_sp) = 0; // rbp
	*(--k_sp) = 0; // rbx
	*(--k_sp) = 0; // r12
	*(--k_sp) = 0; // r13
	*(--k_sp) = 0; // r14
	*(--k_sp) = 0; // r15

	mm_memset(t, 0, sizeof(task_t));
	/* Stamp AFTER the zeroing wipes the struct -- stamping at kalloc time
	 * was erased right here, and every new task was then refused by the
	 * enqueue liveness gate (boot hung with "magic 0" warnings). */
	t->alive_magic = TASK_MAGIC_ALIVE;
	t->sp = k_sp;
	t->pml4 = pml4;
	t->entry = entry;
	t->arg = arg;
	t->state = TASK_READY;
	t->privilege = TASK_USER;
	t->id = sched_alloc_task_id();
	task_init_common(t);
	t->user_stack_top = user_stack;
	t->kernel_stack_top = k_stack_top;
	t->kernel_stack_base = k_stack_mem;
	t->pgid = t->id;
	t->sid = t->id;
	t->ctty = tty_get_console();
	t->brk_start = 0x500000;
	t->brk = t->brk_start;
	t->mmap_base = user_stack - (4 * 1024 * 1024);
	t->mmap_ceiling = t->mmap_base;

	// Assign to least-loaded CPU
	if (g_smp_initialized) {
		t->on_cpu = percpu_find_least_loaded_cpu();
	} else {
		t->on_cpu = 0;
	}

	// Add to global task list
	uint64_t flags;
	spin_lock_irqsave(&g_task_list_lock, &flags);
	task_list_add(t);
	spin_unlock_irqrestore(&g_task_list_lock, flags);

	// NOTE: Do NOT enqueue here.  The caller (elf_exec) must call
	// sched_enqueue_ready(t) AFTER completing all per-task setup (e.g.
	// setup_user_tls_canary).  Enqueueing before setup_user_tls_canary
	// creates an SMP race: an AP can pick up the task immediately, run
	// arch_prctl to set fs_base = &_bootstrap_tls, and then the BSP
	// overwrites fs_base with the first TLS page, corrupting TLS on the
	// next context switch and causing a false stack-protector mismatch.

	return t;
}

// ============================================================================
// CORE SCHEDULING (PER-CPU HOT PATH)
// ============================================================================

void sched_tick(void)
{
	// Statistics only – time slice management is in timer_irq_handler
}

// In-kernel cooperative yield.  Mirrors sys_yield() but callable directly
// from kernel-mode busy-wait loops (e.g. loopback recv loops) where waiting
// only on timer preemption can starve a peer task pinned to the same CPU.
void sched_yield_in_kernel(void)
{
	task_t *cur = sched_current();
	if (!cur)
		return;
	cur->remaining_ticks = 0;
	cur->state = TASK_READY;
	sched_schedule();
}

// Core scheduling function – select next task from local run queue and switch.
// Caller must set current task's state before calling (TASK_BLOCKED, TASK_ZOMBIE,
// TASK_READY, etc.).
//
// no_stack_protector: this function is the ONE place that reassigns GS:104 (the
// per-CPU stack-canary slot the compiler reads at prologue and epilogue) to a
// different task's canary mid-body — that is precisely what a context switch
// does.  A stack-protected build therefore saves the OLD task's canary in the
// prologue and, on any path that reaches the epilogue after GS:104 has moved to
// another task (the switch-away/idle/zombie handoffs under SMP load), compares
// it against a different value and calls __stack_chk_fail on a frame that was
// never actually smashed — halting the box on a self-diagnosed false positive.
// The function has no local buffers to protect, so excluding it loses nothing.
static __attribute__((no_stack_protector)) void __sched_schedule(void);

/* The scheduling call every voluntary switch goes through.  A worker of a
 * worker pool (kblockd) that blocks tells its pool first -- the pool then
 * hands its pending items to another worker instead of waiting for this
 * one -- and tells it again once it runs.  A yield or a preemption does
 * not: the worker stays runnable and keeps counting as running. */
/* A voluntary switch with the preemption gate (percpu.h) raised: the task
 * went to sleep inside a section that must not sleep (a driver spinlock, an
 * RCU read section, a kernel FPU section), or an earlier section on this CPU
 * was left unbalanced (count below zero).  Left alone, the count would keep
 * this CPU from ever being preempted again -- whatever runs here next
 * inherits it -- and the section's own release would land on the CPU the
 * task resumes on.  Report it with the task and the call chain and close the
 * gate, so the bug costs a message and not the machine. */
/* ke/stack_guard.c: the message's call chain (bug.h declares it for DEBUG
 * builds only) */
extern void bug_report_atomic_sleep(const char *file, int line,
				    const char *func);

static void sched_gate_check(task_t *me)
{
	static int reports;
	int gate = percpu_preempt_count();

	if (__builtin_expect(gate == 0, 1))
		return;
	if (__atomic_fetch_add(&reports, 1, __ATOMIC_RELAXED) < 10) {
		kprintf("BUG: scheduling while atomic: %s pid=%d, preempt gate %d\n",
			me && me->comm[0] ? me->comm : "(anon)",
			me ? me->id : -1, gate);
		bug_report_atomic_sleep(__FILE__, __LINE__, __func__);
	}
	percpu_preempt_reset();
}

__attribute__((no_stack_protector)) void sched_schedule(void)
{
	task_t *me = sched_current();
	void *worker = me ? me->wq_worker : NULL;

	if (g_smp_initialized)
		sched_gate_check(me);

	if (worker && me->state != TASK_RUNNING && me->state != TASK_READY)
		kblockd_worker_sleeping(me);
	/* About to sleep with storage requests held on a plug: they go to
	 * their queues first (run by kblockd), or the sleep may wait for
	 * them. */
	if (me && me->plug && me->state != TASK_RUNNING &&
	    me->state != TASK_READY)
		blk_flush_plug(me->plug, 1);
	__sched_schedule();
	/* The sleep is over, and what it was for with it: a deadline left
	 * behind would end the next sleep at once, a channel left behind may
	 * be a dead stack frame.  Cleared here, by the task itself, and never
	 * by a waker: see sched_claim_wake(). */
	if (me) {
		me->wait_channel = NULL;
		me->wakeup_tick = 0;
	}
	if (worker)
		kblockd_worker_running(me);
}

static __attribute__((no_stack_protector)) void __sched_schedule(void)
{
	if (!g_smp_initialized) {
		// Pre-SMP: nothing to schedule yet (timer hasn't started)
		return;
	}

	/* Disable IRQs BEFORE reading this_cpu()/current_task.  The old order
	 * (read both, THEN spin_lock_irqsave) left a preemptible window: a
	 * timer preempt in those few instructions makes this task READY, the
	 * load balancer can pull it to another CPU, and it resumes HERE with
	 * `cpu` and `cur` still pointing at the OLD CPU's percpu and current
	 * task.  It then runs the whole switch against the wrong CPU:
	 * `cpu->current_task = next` stomps the old CPU's current-task pointer
	 * while that CPU is running something else entirely.  From that moment
	 * the old CPU misattributes its running task — its next voluntary
	 * block saves the RUNNING task's stack pointer into the WRONG task's
	 * ->sp, and dispatching that task later resumes it in the middle of a
	 * foreign kernel stack (observed: bootstrap task "resumed" inside a
	 * user task's sys_execve frames → canary mismatch, found == the
	 * fork-parent's canary live on another CPU). */
	/* Whoever is about to sleep records where it went to sleep.  Level 0 is
	 * this function's own return address, which is the blocking call site --
	 * exactly what is wanted, and it costs one store on a path that is
	 * about to context-switch anyway.  Taken before the IRQ save so it is
	 * the caller's address and not something from the switch itself. */
	void *blocked_at = __builtin_return_address(0);

	/* A thread whose process is in a trace stop, going to sleep in the
	 * kernel: the sleep becomes its stop (task_ptrace_group_park_sleeping).
	 * Before the run-queue lock -- it takes the task-list lock, which
	 * nests outside it. */
	{
		task_t *me = sched_current();

		/* The barrier pairs with the one where the mark is set
		 * (task_ptrace_group_stop_siblings, sched_signal_task_from):
		 * the state was published BEFORE this reads the mark. */
		if (me && me->state == TASK_BLOCKED) {
			__atomic_thread_fence(__ATOMIC_SEQ_CST);
			if (me->ptrace_group_stop)
				task_ptrace_group_park_sleeping(me);
			/* The same for a group stop (job control) it has
			 * still to join (sched_jc_park_sleeping()). */
			if (me->jc_stop_pending && me->state == TASK_BLOCKED)
				sched_jc_park_sleeping(me);
		}
	}

	uint64_t flags = local_irq_save();
	percpu_t *cpu = this_cpu();
	task_t *cur = cpu->current_task;
	if (!cur) {
		local_irq_restore(flags);
		return;
	}

	/* Only a task that is actually going to sleep has a WCHAN; a voluntary
	 * yield or a preemption is still runnable and keeps whatever it had. */
	if (cur->state == TASK_BLOCKED)
		cur->wchan_rip = (uint64_t)blocked_at;

	spin_lock(&cpu->runqueue_lock);

	g_total_schedules++;

	// Dequeue next ready task from local queue FIRST
	task_t *next = rq_dequeue_locked(cpu);

	// If we dequeued ourselves, it means we were blocked but got woken
	// before we reached sched_schedule().  This is a normal race between
	// the blocking path (set BLOCKED, release lock, call schedule) and
	// the wakeup path (set READY, enqueue).  Just keep running.
	if (next == cur) {
		cur->state = TASK_RUNNING;
		cur->remaining_ticks = SCHED_TIME_SLICE;
		cur->need_resched = 0;
		spin_unlock_irqrestore(&cpu->runqueue_lock, flags);
		return;
	}

	// Check sp BEFORE enqueueing cur — if next is unusable, fall through
	// to the idle task instead of bailing out entirely.  The old code
	// returned immediately, which left zombie/exited tasks stuck as
	// current_task because the only alternative (e.g. bootstrap, sp=0)
	// was always rejected.
	if (next && (next->sp == 0 ||
		     (next->state == TASK_ZOMBIE && !next->in_exit_path))) {
		WARN_ON(next->state == TASK_ZOMBIE &&
			!is_idle_task(next)); /* zombie dequeued onto CPU */
		/* Never put a DYING task back on the queue.
		 *
		 * This path dequeues a task, finds it committed to another CPU
		 * (sp == 0) and re-queues it so its owner can finish.  But
		 * dequeuing cleared on_rq, and sched_remove_task only unlinks
		 * `if (task->on_rq)` -- so a destruction landing in that window
		 * skipped the unlink, freed the task_t, and this line then
		 * linked the freed, poisoned struct back into the run queue.
		 * The next switch to it loaded the poison into CR3:
		 *   set_cr3(0xfeedface...) -> #GP in mm_switch_address_space.
		 * It is also what leaves a queue holding something that can
		 * never be resumed -- the "pid N stuck unrunnable (sp=0)"
		 * report, printed against a task_t that no longer exists.
		 *
		 * Only `on_dead_queue` may be refused: that task has been handed
		 * to the reaper and will never run again.  A task that has
		 * merely set has_exited is NOT finished -- it still has to run
		 * sched_notify_parent_of_exit and reach the scheduling tail.
		 * Refusing those stranded them mid-exit: a leader sat ZOMBIE
		 * with nr_threads 0 and its parent blocked in waitpid for
		 * ever. */
		if (!is_idle_task(next) &&
		    (next->in_exit_teardown ||
		     (next->state != TASK_ZOMBIE && !next->on_dead_queue)) &&
		    /* Not one that is RUNNING: it has finished switching on
		     * its own processor and is executing there, and it
		     * queues itself again at its next switch.  Put back here
		     * it was a running task on a run queue. */
		    next->state != TASK_RUNNING) {
			rq_note_sp0_refusal(next);
			rq_enqueue_locked(cpu, next);
		} else if (next->state == TASK_RUNNING) {
			/* A running task was on this queue: an enqueue that
			 * should not have happened.  Report where it came
			 * from. */
			rq_report_running_on_queue(cpu, next);
		}
		next = NULL;
	}

	/* Nothing else can run here.  A task that is still runnable -- one
	 * that yielded -- keeps the processor: the idle task is what runs
	 * when nothing else can, not an alternative to a runnable task, and
	 * switching to it would leave this one queued behind a halt until the
	 * next tick. */
	if (!next) {
		if (sched_prev_runnable(cur, 0) &&
		    !sched_must_leave(cur, cpu->cpu_id)) {
			cur->state = TASK_RUNNING;
			cur->remaining_ticks = SCHED_TIME_SLICE;
			cur->need_resched = 0;
			spin_unlock_irqrestore(&cpu->runqueue_lock, flags);
			return;
		}
		next = cpu->idle_task;
	}

	// Final sanity: if next is still cur or NULL or invalid, stay on current
	if (!next || next == cur || next->sp == 0) {
		if (cur && !cur->has_exited) {
			cur->state = TASK_RUNNING;
			cur->remaining_ticks = SCHED_TIME_SLICE;
		}
		spin_unlock_irqrestore(&cpu->runqueue_lock, flags);
		return;
	}

	// We have a valid different task to switch to
	// Now enqueue current if it's runnable (voluntary yield).
	// See rq_requeue_current_locked(): it may hand the task back for a
	// remote enqueue that cannot be done under this lock.
	/* Charge the outgoing task for its run, stamp the incoming one. */
	{
		uint64_t now = sched_clock();

		sched_update_curr(cpu, cur, now);
		next->exec_start = now;
	}
	task_t *requeue_remote = rq_requeue_current_locked(cpu, cur);

	task_t *prev = cur;

	/* For rq_report_running_on_queue(). */
	prev->sched_off_tsc = timer_rdtsc();
	next->sched_run_tsc = prev->sched_off_tsc;
	next->sched_run_cpu = (int32_t)cpu->cpu_id;

	next->state = TASK_RUNNING;
	next->remaining_ticks = SCHED_TIME_SLICE;
	next->need_resched = 0;
	cpu->context_switches++;

	// Release lock but keep interrupts DISABLED through the context switch.
	spin_unlock(&cpu->runqueue_lock);

	/* Safe here and not earlier: this takes the owning processor's run
	 * queue lock, and safe at all because a task that is running has
	 * sp == 0 (see the double-run guard below), so a processor that
	 * dequeues it before ctx_switch_asm has published its stack pointer
	 * refuses it and puts it back. */
	if (requeue_remote)
		sched_enqueue_ready(requeue_remote);

	// Switch address space BEFORE updating current_task.  sched_remove_task
	// on another CPU spins on (p->current_task == task) to decide when it is
	// safe to free the task's PML4.  If we update current_task first, the
	// remote CPU can free prev's PML4 while CR3 still holds it on this CPU,
	// leading to a stale PML4 kernel-text page fault when the freed page is
	// recycled and PML4[511] is zeroed.
	switch_address_space(prev, next);

	// CR3 no longer holds prev's PML4 — now safe to hand off current_task.
	cpu->current_task = next;
	set_current(next);

	/* Install the incoming task's canary into GS:104 BEFORE re-enabling
     * interrupts.  If we did this after `sti`, the post-`sti` window
     * would have current_task == next but GS:104 still holding prev's
     * canary.  Any IRQ handler or nested stack-protected callee entered
     * in that window would save prev's canary in its prologue, then see
     * next's canary in its epilogue once we get around to updating
     * GS:104, triggering a spurious __stack_chk_fail. */
	this_cpu()->stack_canary = next->stack_canary;

	// The timer-driven preempt handler must NOT preempt us between here and
	// ctx_switch_asm: it would see current_task == next and save the wrong
	// RSP into next->sp.  The in_context_switch flag tells sched_preempt
	// to skip this CPU.
	this_cpu()->in_context_switch = 1;
	__asm__ volatile(
		"" ::
			: "memory"); // Compiler barrier — same-CPU store ordering is guaranteed on x86
	__asm__ volatile("sti");

	// Save zombie pointer BEFORE the switch — we are still on prev's stack.
	// Queue it AFTER ctx_switch_asm when we are on a safe stack.
	// If there is already an unprocessed deferred_zombie (e.g. because
	// fork_child_return skipped the post-switch check), queue it now
	// to prevent overwriting and leaking it.
	/* Not while it is still executing its exit path: it is a ZOMBIE from the
	 * first line of that path, but handing it to the reaper here would queue
	 * a task that still has work to do.  The next switch-away after it parks
	 * queues it, which is the same place minus the race. */
	if (prev->state == TASK_ZOMBIE && prev->exit_signal == 0 &&
	    !prev->in_exit_path) {
		if (this_cpu()->deferred_zombie) {
			dead_thread_queue(this_cpu()->deferred_zombie);
		}
		this_cpu()->deferred_zombie = prev;
	}

	/* SMP double-run guard.  Zero next->sp BEFORE switching to it.  A task
     * whose sp == 0 is "committed to a CPU" and the sp==0 checks above make
     * every other CPU refuse to resume it.  ctx_switch_asm restores a valid
     * sp for `prev` at the instant it saves prev's frame, so a task only
     * becomes resumable again once it is fully off its kernel stack.
     *
     * Without this, a task T that blocks on CPU B is woken on CPU A during
     * the window between sched_schedule releasing runqueue_lock and
     * ctx_switch_asm saving T's context — A reads T's STALE saved sp and
     * resumes T while B is still executing on T's kernel stack.  Both CPUs
     * write the same stack; the saved trap frame near kernel_stack_top is
     * corrupted and the next return-to-user iretq consumes garbage
     * (observed as a userspace crash with RIP=0 and kernel register/RSP
     * values leaked into user mode). */
	next->sp0_refusals = 0; /* it is running: the refusal run ends here */
	uint64_t *next_sp = next->sp;
	next->sp = 0;
	/* Hand the FPU and the debug registers over with the rest of the
	 * context.  A watchpoint belongs to the program being debugged, not to
	 * the core it happens to be on. */
	task_fpu_save(prev);
	task_fpu_restore(next);
	task_debugreg_switch(prev, next);
	spin_debug_switch(prev, next);
	ctx_switch_asm(&prev->sp, next_sp);

	// Resumed on the new task's stack.  Process the deferred zombie BEFORE
	// clearing in_context_switch: while the flag is set, sched_preempt
	// refuses to preempt this CPU, so we cannot be migrated between the
	// this_cpu() reads below.  (With the flag already cleared and IRQs on,
	// a preempt+migration between the reads would queue CPU A's zombie and
	// then NULL CPU B's slot — losing B's pending zombie.)
	if (this_cpu()->deferred_zombie) {
		dead_thread_queue(this_cpu()->deferred_zombie);
		this_cpu()->deferred_zombie = NULL;
	}

	// Always clear the guard — the task we just resumed could have been
	// suspended from any scheduling path.  The barrier keeps the plain
	// store above ahead of the (volatile) clear, as the order requires.
	__asm__ volatile("" ::: "memory");
	this_cpu()->in_context_switch = 0;
	__asm__ volatile("sti");

	dead_thread_reap();

	// CRITICAL: if we resumed as a task that has since been zombied (e.g.
	// SIGKILL'd from another CPU while we were blocked mid-syscall, or
	// sched_mark_task_exited ran on our behalf), DO NOT return to the
	// caller — the caller is a syscall handler that still holds user
	// pointers from before the kill, and our pml4 has been freed.
	// switch_address_space() on the next scheduler entry will set CR3 to
	// g_kernel_pml4 (NULL pml4 fallback), and any copy_to_user attempt
	// would fault with cr2 in user space and current_task being us —
	// an unrecoverable kernel-mode #PF.  Re-enter the scheduler; with
	// state==ZOMBIE we will be skipped and another task picked.
	task_t *me = this_cpu()->current_task;
	/* ...unless it is still EXECUTING that exit path.  This park exists for
	 * a task that has nothing left to do, and it relies on TASK_ZOMBIE
	 * making the task unpickable -- which stops being true while
	 * in_exit_path is set, precisely so the task can finish exiting.  Park
	 * it here and two things go wrong: it never returns to the exit path it
	 * was in the middle of, and the loop re-picks the very task it just
	 * parked, so sched_schedule() calls itself until the kernel stack runs
	 * into its guard page (#DF with CR2 one word below RSP). */
	if (me && (me->has_exited || me->state == TASK_ZOMBIE) &&
	    !me->in_exit_path) {
		for (;;) {
			sched_schedule(); /* should never return */
			/* Interrupts ON across the halt.  A CPU halted with IF
			 * clear has nothing left that can wake it -- no timer,
			 * no IPI -- so it stops here permanently, and while it
			 * is stopped it cannot acknowledge a TLB shootdown,
			 * which wedges every other CPU waiting on one.  Every
			 * other park site in the kernel already halts with
			 * interrupts enabled for exactly this reason; this one
			 * was missed. */
			__asm__ volatile("sti; hlt");
		}
	}
}

// Called from BSP main loop to check if reschedule is needed.
// no_stack_protector for the same reason as sched_schedule(): it hands GS:104
// to the next task mid-body via its context switch.
__attribute__((no_stack_protector)) void sched_run_ready(void)
{
	if (!g_smp_initialized)
		return;

	/* IRQs off BEFORE reading this_cpu()/current_task — same stale-percpu
	 * migration hazard as sched_schedule (see the comment there). */
	uint64_t flags = local_irq_save();
	percpu_t *cpu = this_cpu();
	task_t *cur = cpu->current_task;
	if (!cur || !cur->need_resched) {
		local_irq_restore(flags);
		return;
	}

	spin_lock(&cpu->runqueue_lock);

	cur->need_resched = 0;

	// Check if there's anything to switch to
	if (!cpu->runqueue_head) {
		spin_unlock_irqrestore(&cpu->runqueue_lock, flags);
		return;
	}

	// Dequeue next task FIRST
	task_t *next = rq_dequeue_locked(cpu);

	// If we got nothing or ourselves back, try idle task
	if (!next || next == cur) {
		if (next == cur) {
			kprintf("BUG: run_ready dequeued cur (pid %d)!\n",
				cur->id);
		}
		next = cpu->idle_task;
	}

	// If still nothing or same as cur, stay on current
	if (!next || next == cur) {
		if (cur && !cur->has_exited) {
			cur->state = TASK_RUNNING;
			cur->remaining_ticks = SCHED_TIME_SLICE;
		}
		spin_unlock_irqrestore(&cpu->runqueue_lock, flags);
		return;
	}

	// Check sp BEFORE enqueueing cur — fall through to idle if next is bad
	if (next->sp == 0 ||
	    (next->state == TASK_ZOMBIE && !next->in_exit_path)) {
		if (!is_idle_task(next) &&
		    (next->in_exit_teardown ||
		     (next->state != TASK_ZOMBIE && !next->on_dead_queue)) &&
		    /* Not one that is RUNNING: it has finished switching on
		     * its own processor and is executing there, and it
		     * queues itself again at its next switch.  Put back here
		     * it was a running task on a run queue. */
		    next->state != TASK_RUNNING) {
			rq_note_sp0_refusal(next);
			rq_enqueue_locked(cpu, next);
		} else if (next->state == TASK_RUNNING) {
			/* A running task was on this queue: an enqueue that
			 * should not have happened.  Report where it came
			 * from. */
			rq_report_running_on_queue(cpu, next);
		}
		next = cpu->idle_task;
	}

	if (!next || next == cur || next->sp == 0) {
		if (cur && !cur->has_exited) {
			cur->state = TASK_RUNNING;
		}
		spin_unlock_irqrestore(&cpu->runqueue_lock, flags);
		return;
	}

	/* We have a valid different task - now enqueue current if runnable.
	 * The on_rq test this path was missing entirely, and the remote case
	 * it implies, are both in rq_requeue_current_locked(). */
	/* Charge the outgoing task for its run, stamp the incoming one. */
	{
		uint64_t now = sched_clock();

		sched_update_curr(cpu, cur, now);
		next->exec_start = now;
	}
	task_t *requeue_remote = rq_requeue_current_locked(cpu, cur);

	task_t *prev = cur;

	/* For rq_report_running_on_queue(). */
	prev->sched_off_tsc = timer_rdtsc();
	next->sched_run_tsc = prev->sched_off_tsc;
	next->sched_run_cpu = (int32_t)cpu->cpu_id;

	if (prev->state == TASK_RUNNING)
		prev->state = TASK_READY;
	next->state = TASK_RUNNING;
	next->remaining_ticks = SCHED_TIME_SLICE;
	next->need_resched = 0;
	cpu->context_switches++;

	// Release lock but keep interrupts DISABLED through the context switch
	// (same race prevention as in sched_schedule).
	spin_unlock(&cpu->runqueue_lock);

	if (requeue_remote)
		sched_enqueue_ready(requeue_remote);

	// Switch address space before updating current_task (same rationale as
	// sched_schedule — see the detailed comment there).
	switch_address_space(prev, next);

	// CR3 no longer holds prev's PML4 — now safe to hand off current_task.
	cpu->current_task = next;
	set_current(next);

	/* Install the incoming task's canary into GS:104 BEFORE re-enabling
     * interrupts.  Same rationale as sched_schedule() — preventing a
     * post-`sti` window where current_task == next but GS:104 still
     * has prev's canary, which would cause any IRQ-context stack-
     * protected callee to save prev's canary and then later mismatch. */
	this_cpu()->stack_canary = next->stack_canary;

	// Same in_context_switch guard as sched_schedule (see comment there).
	this_cpu()->in_context_switch = 1;
	__asm__ volatile("" ::: "memory");
	__asm__ volatile("sti");

	// Save zombie pointer BEFORE the switch.
	// Flush any leftover deferred_zombie first (see sched_schedule comment).
	/* Not while it is still executing its exit path: it is a ZOMBIE from the
	 * first line of that path, but handing it to the reaper here would queue
	 * a task that still has work to do.  The next switch-away after it parks
	 * queues it, which is the same place minus the race. */
	if (prev->state == TASK_ZOMBIE && prev->exit_signal == 0 &&
	    !prev->in_exit_path) {
		if (this_cpu()->deferred_zombie) {
			dead_thread_queue(this_cpu()->deferred_zombie);
		}
		this_cpu()->deferred_zombie = prev;
	}

	/* SMP double-run guard — zero next->sp before switching; see the
     * detailed comment in sched_schedule().  Prevents another CPU from
     * resuming a task while this CPU is still on its kernel stack. */
	next->sp0_refusals = 0; /* it is running: the refusal run ends here */
	uint64_t *next_sp = next->sp;
	next->sp = 0;
	/* Hand the FPU and the debug registers over with the rest of the
	 * context.  A watchpoint belongs to the program being debugged, not to
	 * the core it happens to be on. */
	task_fpu_save(prev);
	task_fpu_restore(next);
	task_debugreg_switch(prev, next);
	spin_debug_switch(prev, next);
	ctx_switch_asm(&prev->sp, next_sp);

	// Resumed on the new task's stack.  Process the deferred zombie BEFORE
	// clearing in_context_switch — see the comment in sched_schedule: the
	// set flag blocks preemption, keeping this_cpu() stable across the
	// reads below.
	if (this_cpu()->deferred_zombie) {
		dead_thread_queue(this_cpu()->deferred_zombie);
		this_cpu()->deferred_zombie = NULL;
	}

	// Always clear the guard -- after the zombie slot (see above).
	__asm__ volatile("" ::: "memory");
	this_cpu()->in_context_switch = 0;
	__asm__ volatile("sti");
	dead_thread_reap();
}

task_t *sched_current(void)
{
	if (g_smp_initialized) {
		return current(); // percpu.h – reads GS:offset
	}
	return g_current;
}

int sched_has_user_tasks(void)
{
	uint64_t flags;
	spin_lock_irqsave(&g_task_list_lock, &flags);
	for (task_t *t = g_task_list_head; t; t = t->next) {
		/* One read: a running task changes its state under us, and
		 * three reads of it can match none of three live states. */
		task_state_t st = __atomic_load_n(&t->state, __ATOMIC_ACQUIRE);

		if (t->privilege == TASK_USER &&
		    (st == TASK_READY || st == TASK_RUNNING ||
		     st == TASK_BLOCKED) &&
		    !t->has_exited && !is_idle_task(t)) {
			spin_unlock_irqrestore(&g_task_list_lock, flags);
			return 1;
		}
	}
	spin_unlock_irqrestore(&g_task_list_lock, flags);
	return 0;
}

static void task_trampoline(void)
{
	// We arrived here from ctx_switch_asm → ret (fresh task, never scheduled
	// before).  The scheduling function (sched_schedule / sched_run_ready) set
	// in_context_switch = 1 before ctx_switch_asm but the normal post-switch
	// cleanup (in_context_switch = 0, deferred zombie reap) was never executed
	// because we diverged to this trampoline instead of returning to the
	// scheduling function.  Clear the flag now, otherwise sched_preempt will
	// bail out on every timer tick and this CPU can never do preemptive
	// scheduling again.
	this_cpu()->in_context_switch = 0;

	// Process any deferred zombie from the previous task on this CPU.
	if (this_cpu()->deferred_zombie) {
		dead_thread_queue(this_cpu()->deferred_zombie);
		this_cpu()->deferred_zombie = NULL;
	}
	dead_thread_reap();

	task_t *cur = sched_current();
	if (cur && cur->entry) {
		cur->entry(cur->arg);
	}
	cur = sched_current();
	if (cur) {
		/* A kernel thread that returns from its function is released
		 * as it exits: nobody waits for a kernel thread, so it must not
		 * stay behind as a zombie (in the task list, in /proc, its
		 * creator's stack never free).  No exit signal makes the switch
		 * away from it below hand it to the reaper, as for any thread
		 * nobody waits for (see the deferred_zombie hand-off in
		 * __sched_schedule). */
		cur->exit_signal = 0;
		cur->state = TASK_ZOMBIE;
		cur->has_exited = true;
		cur->in_exit_path = true;
	}
	/* Shared park: releases anything this task still owns, and halts with
	 * interrupts enabled.  The bare `hlt` this replaces could stop the CPU
	 * for good if it was reached with them off. */
	sched_exit_park();
}

// Called from fork_child_return (assembly) to perform the same post-switch
// cleanup that sched_schedule / sched_run_ready / sched_preempt do after
// ctx_switch_asm.  Fresh tasks (fork/clone children) diverge to
// fork_child_return instead of returning to the scheduling function, so
// without this call in_context_switch stays permanently set to 1 on the
// CPU, blocking all future preemptive scheduling.
void sched_after_fork_child(void)
{
	this_cpu()->in_context_switch = 0;

	// Load TLS for the child before returning to userspace.
	// The normal context-switch path calls task_load_tls() after
	// ctx_switch_asm, but fork_child_return bypasses that path.
	// Without this, FS_BASE MSR is stale/zero and the dynamic linker
	// crashes on the first lazy PLT resolution (%fs-relative access).
	task_t *child = sched_current();
	if (child && child->privilege == TASK_USER) {
		task_load_tls(child);
	}

	// Queue deferred zombie but do NOT reap here — fork_child_return calls
	// us before iretq with IRQs disabled.  Same deadlock risk as
	// sched_preempt: dead_thread_reap → sched_remove_task →
	// smp_tlb_shootdown_sync cannot safely run with IRQs off.
	if (this_cpu()->deferred_zombie) {
		dead_thread_queue(this_cpu()->deferred_zombie);
		this_cpu()->deferred_zombie = NULL;
	}

	/* CLONE_CHILD_SETTID for a child with its own address space: the TID
	 * is stored into the child's own memory, as the child, before its
	 * first user instruction.  The store may fault (a copy-on-write page,
	 * a page not yet present), and the fault path can sleep, so it runs
	 * with interrupts on; fork_child_return expects them off again. */
	if (child && child->privilege == TASK_USER && child->set_child_tid) {
		int *tidp = (int *)child->set_child_tid;
		int tid = (int)child->id;

		extern int copy_to_user(void *user_dst, const void *kernel_src,
					size_t len);

		child->set_child_tid = NULL;
		__asm__ volatile("sti" ::: "memory");
		(void)copy_to_user(tidp, &tid, sizeof(tid));
		__asm__ volatile("cli" ::: "memory");
	}
}

/*
 * A processor with nothing to run takes work from the busiest one.
 *
 * Choosing where a task runs when it wakes is not enough on its own: it only
 * decides for a task that was asleep.  Two threads that stay runnable -- passing
 * work back and forth, say -- are placed once and then never reconsidered, so
 * they can share one processor by timeslice while the rest of the machine sits
 * idle.  Nothing moves them, because nothing ever asks again.
 *
 * So the question is asked from the other side: a processor about to have
 * nothing to do looks at the others and takes some of their backlog.
 *
 * Two properties keep it stable rather than thrashing:
 *
 *   - It only takes from a queue holding more than one task, and never takes
 *     the last one.  Moving a lone task back and forth between two processors
 *     costs its cache and gains nothing.
 *   - It takes exactly one task per attempt.  If more remain, the next
 *     processor to run out asks again.
 *
 * Both runqueue locks are held for the move, lowest processor number first, so
 * a task is never in two queues and two balancers in opposite directions cannot
 * each hold what the other needs.  The task actually running on the source is
 * not on its runqueue, so it is never a candidate.
 *
 * Returns 1 if a task was taken.
 */
/* Retire the boot thread and hand its processor to the scheduler.
 *
 * Everything the boot thread still did after init -- polling the USB, input and
 * storage controllers -- is a task now, so the context that ran it has nothing
 * left to do.  It must not stay as what the boot processor runs when nothing
 * else is ready: it is exempt from preemption, so a task queued there would
 * wait for it to call into the scheduler rather than be run when it is woken,
 * and a reschedule asked for meanwhile would be dropped.  That made the boot
 * processor the one place where runnable work could pile up, and it is also
 * where every task starts, since on_cpu is zero until something moves it.
 *
 * Blocked with nothing that can wake it, the task is simply never chosen again;
 * the processor picks its idle task and behaves like every other one.  The boot
 * stack is abandoned along with it, which is what makes this one-way.
 *
 * Never returns. */
void sched_bsp_park(void)
{
	task_t *self = sched_current();

	BUG_ON(self == NULL);
	BUG_ON(!is_bootstrap_task(self));

	for (;;) {
		self->wait_channel = NULL;
		self->wakeup_tick = 0;
		task_set_blocked(self);
		sched_schedule();
		/* Nothing holds a reference with which to wake this, so getting
		 * here at all means something enqueued it by mistake.  Halting
		 * would take the processor down with it; go back to sleep. */
		WARN_ON_ONCE(1);
		__asm__ volatile("sti");
		__asm__ volatile("hlt");
	}
}

static void idle_entry(void *arg)
{
	(void)arg;
	for (;;) {
		/* Reap here as well as on the scheduler's voluntary paths.
		 *
		 * dead_thread_reap() is deliberately kept out of sched_preempt()
		 * -- it runs in interrupt context, where the TLB shootdown its
		 * callee performs cannot wait for acknowledgements.  That left
		 * the voluntary paths as the only ones that reap, and this loop
		 * never enters the scheduler at all, so a CPU with nothing to
		 * run made no teardown progress whatsoever.  Exactly the state a
		 * machine is in just after the last window closes: the work that
		 * frees a departing process was waiting on some unrelated task
		 * deciding to block.
		 *
		 * Here it is process context on the idle task's own stack with
		 * interrupts enabled, which is what the reaper asks for. */
		dead_thread_reap();

		/* Look before halting: this loop never entered the scheduler at
		 * all, so a task made runnable on this processor without an
		 * interrupt -- a local wake, which sends no IPI because the
		 * target is here -- waited for something unrelated to happen.
		 *
		 * ONLY the flag, and only one attempt, then halt regardless.
		 *
		 * Consulting the run queue as well, and looping while it was
		 * non-empty, is what the first version of this did, and it was
		 * a serious mistake: a queued task that CANNOT be picked keeps
		 * the queue non-empty for ever.  There is one such case by
		 * design -- a task with sp == 0 is committed to another
		 * processor and every other one must refuse it (see
		 * rq_note_sp0_refusal) -- and where that used to cost one
		 * futile retry per timer tick, the loop turned it into a
		 * processor spinning at full speed, refusing the same task
		 * millions of times, running nothing else.  Anything pinned to
		 * that processor -- ksoftirqd, for one -- then starves, which
		 * is worse than the strand this was written to cure.
		 *
		 * The flag cannot do that: it is cleared before the call, so a
		 * pass that resolves nothing falls through to the halt and
		 * waits for a real event rather than asking again immediately.
		 * That is the reference's idle loop exactly -- test the flag,
		 * schedule once, otherwise halt. */
		{
			task_t *me = sched_current();

			if (me && me->need_resched) {
				me->need_resched = 0;
				sched_schedule();
			}
		}

		/* sti and hlt as a pair: the interrupt-enable takes effect one
		 * instruction late, so an interrupt arriving here is taken
		 * after the halt has begun and wakes it, rather than being
		 * delivered before it and leaving the processor asleep with
		 * work pending. */
		__asm__ volatile("sti");
		__asm__ volatile("hlt");
	}
}

// ============================================================================
// PROCESS HIERARCHY MANAGEMENT
// ============================================================================

task_t *sched_find_task_by_id(uint32_t id)
{
	// Walk global task list
	uint64_t flags;
	spin_lock_irqsave(&g_task_list_lock, &flags);
	for (task_t *t = g_task_list_head; t; t = t->next) {
		if ((uint32_t)t->id == id) {
			spin_unlock_irqrestore(&g_task_list_lock, flags);
			return t;
		}
	}
	spin_unlock_irqrestore(&g_task_list_lock, flags);
	return NULL;
}

// Same but caller must hold g_task_list_lock
void sched_session_drop_tty_locked(int sid, struct tty *tty)
{
	for (task_t *t = g_task_list_head; t; t = t->next)
		if (t->sid == sid && t->ctty == tty)
			t->ctty = NULL;
}

task_t *sched_find_task_by_id_locked(uint32_t id)
{
	for (task_t *t = g_task_list_head; t; t = t->next) {
		if ((uint32_t)t->id == id)
			return t;
	}
	return NULL;
}

/* ---- out of memory -------------------------------------------------------- */

/* The one victim at a time.  While it is still exiting its memory is on its
 * way back, and killing a second process for the same shortage would lose
 * two processes to it. */
static uint32_t g_oom_victim_id;

int sched_oom_kill(void)
{
	task_t *victim = NULL, *dying = NULL;
	uint64_t victim_pages = 0, victim_points = 0;
	uint64_t total = mm_get_usable_pages();
	uint64_t fl;

	spin_lock_irqsave(&g_task_list_lock, &fl);
	for (task_t *t = g_task_list_head; t; t = t->next) {
		if (t->id <= 1 || t->privilege != TASK_USER)
			continue; /* never init, never a kernel thread */
		if (t->group_leader && t->group_leader != t)
			continue; /* one entry per process: its leader */
		if (t->has_exited || t->state == TASK_ZOMBIE || !t->pml4)
			continue;
		if ((uint32_t)t->id == g_oom_victim_id) {
			dying = t;
			continue;
		}
		/* The measure of a candidate is what it has resident, moved
		 * by its oom_score_adj (mm_oom_badness): -1000 is never
		 * chosen, +1000 ahead of everything else.  Read under the
		 * task-list lock, which is what keeps the tables from being
		 * torn down under the walk. */
		uint64_t pages = mm_count_resident_pages(t->pml4);
		uint64_t points = mm_oom_badness(
			pages,
			__atomic_load_n(&t->oom_score_adj, __ATOMIC_RELAXED),
			total);

		if (points > victim_points) {
			victim = t;
			victim_pages = pages;
			victim_points = points;
		}
	}
	if (dying) {
		spin_unlock_irqrestore(&g_task_list_lock, fl);
		return 1; /* the last victim is still exiting: wait for it */
	}
	if (!victim || !sched_task_pin(victim)) {
		spin_unlock_irqrestore(&g_task_list_lock, fl);
		return 0;
	}
	g_oom_victim_id = (uint32_t)victim->id;
	spin_unlock_irqrestore(&g_task_list_lock, fl);

	kprintf("Out of memory: killed process %u (%s), %llu MB resident\n",
		(unsigned)victim->id, victim->comm[0] ? victim->comm : "?",
		(unsigned long long)(victim_pages * PAGE_SIZE / (1024 * 1024)));
	signal_send(victim, SIGKILL, NULL);
	sched_task_unpin(victim);
	return 1;
}

/* The live task with the smallest id >= min_id, or NULL.  Lets a caller
 * walk the list in id order while dropping g_task_list_lock between steps:
 * a task's `next' pointer is worthless once the lock is gone, an id is not.
 * Caller holds g_task_list_lock. */
task_t *sched_find_next_task_by_id_locked(uint32_t min_id)
{
	task_t *best = NULL;
	for (task_t *t = g_task_list_head; t; t = t->next) {
		if ((uint32_t)t->id < min_id)
			continue;
		if (!best || (uint32_t)t->id < (uint32_t)best->id)
			best = t;
	}
	return best;
}

/* The same for processes as /proc lists them: the lowest thread-group leader
 * at or past `min_id', the idle and bootstrap tasks left out.  One walk of the
 * list whatever the threads in between.  Caller holds g_task_list_lock. */
task_t *sched_find_next_process_by_id_locked(uint32_t min_id)
{
	task_t *best = NULL;
	for (task_t *t = g_task_list_head; t; t = t->next) {
		if ((uint32_t)t->id < min_id || t->tgid != t->id ||
		    sched_task_hidden(t) || sched_task_released(t))
			continue;
		if (!best || (uint32_t)t->id < (uint32_t)best->id)
			best = t;
	}
	return best;
}

/* Parent/child lists are protected by g_wait_lock.
 *
 * They used to be maintained with no lock whatsoever, while sys_waitpid() read
 * them under g_wait_lock -- so the reader was serialised against nothing.  Two
 * failures came out of that, and a session teardown (the window manager exiting
 * and every client dying at once) produces both:
 *
 *  - Splices raced each other.  `child->next_sibling = parent->first_child;
 *    parent->first_child = child;' on two CPUs at once loses one update, and a
 *    concurrent unlink can re-publish a node that the other CPU has just taken
 *    out and is about to kfree().  init's list then held a freed task_t, and
 *    the walk below faulted on the page poison: RAX = 0xfeedfacefeedface in
 *    sched_remove_child, non-canonical, so a GPF that takes the machine down
 *    rather than one process.
 *
 *  - waitpid() missed exits.  Its pre-sleep re-check walks this list to decide
 *    whether to park; walking it while another CPU re-links it can miss the
 *    child that has just exited.  The parent then parks with the wake already
 *    delivered and nothing left to deliver another: a waitpid sleeper arms no
 *    timeout and SIGCHLD's default action is ignore, so it sleeps for good.
 *    Seen as PCManFM parked in sys_waitpid forever after spawning menu-cached,
 *    with menu-cached up and running.
 *
 * The _locked forms are for callers already holding g_wait_lock. */
void sched_add_child_locked(task_t *parent, task_t *child)
{
	if (!parent || !child)
		return;
	child->parent = parent;
	child->next_sibling = parent->first_child;
	parent->first_child = child;
}

void sched_add_child(task_t *parent, task_t *child)
{
	uint64_t flags;

	if (!parent || !child)
		return;
	spin_lock_irqsave(&g_wait_lock, &flags);
	sched_add_child_locked(parent, child);
	spin_unlock_irqrestore(&g_wait_lock, flags);
}

void sched_remove_child_locked(task_t *parent, task_t *child)
{
	if (!parent || !child || child->parent != parent)
		return;
	/* The walk below runs under g_wait_lock with interrupts off, where a
	 * fault cannot be recovered from: the processor wedges still holding
	 * the lock and takes the machine with it, rather than one process
	 * dying.  So a parent pointer that is no longer a plausible task is
	 * dropped here instead of being followed.  Reaching this means some
	 * lifetime is wrong elsewhere -- say so, and leak the link. */
	if (!task_ptr_ok(parent)) {
		WARN_ON_ONCE(1);
		kprintf("BUG: pid %d has an unusable parent (%p) - link leaked\n",
			child->id, (void *)parent);
		child->parent = NULL;
		return;
	}
	if (parent->first_child == child) {
		parent->first_child = child->next_sibling;
	} else {
		task_t *prev = parent->first_child;
		while (prev && prev->next_sibling != child)
			prev = prev->next_sibling;
		if (prev)
			prev->next_sibling = child->next_sibling;
	}
	child->parent = NULL;
	child->next_sibling = NULL;
}

void sched_remove_child(task_t *parent, task_t *child)
{
	uint64_t flags;

	if (!parent || !child)
		return;
	spin_lock_irqsave(&g_wait_lock, &flags);
	sched_remove_child_locked(parent, child);
	spin_unlock_irqrestore(&g_wait_lock, flags);
}

#define REPARENT_ZOMBIE_MAX 64
void sched_reparent_children(task_t *task)
{
	if (!task)
		return;
	/*
	 * Orphans go to INIT, which reaps them -- not to the bootstrap task,
	 * which does not.
	 *
	 * That is the whole point of reparenting to pid 1: a live child handed
	 * to a parent that never calls waitpid() becomes a permanent zombie the
	 * moment it exits, because nobody is left to collect its status.  This
	 * used to hand them to g_bootstrap_task, and the comment here even said
	 * bootstrap never waits -- but only the ZOMBIE case was given a way out.
	 * A LIVE child was simply parked there to become one later.
	 *
	 * `claws-mail &' from the window manager's menu is the shape of it: the
	 * shell that backgrounded it exits at once, the program is reparented,
	 * and its eventual exit leaves a zombie for good.  One per launch.
	 *
	 * Zombies keep the deferred-reap path: their status has no one waiting
	 * for it, and destroying them here avoids having to wake an init that
	 * is already blocked in waitpid().
	 */
	task_t *reaper = g_init_task;

	/* No init yet (early boot), or init itself is what is dying: bootstrap
	 * is all that is left.  Deferred reap still catches the zombies. */
	if (!reaper || reaper == task || reaper->state == TASK_ZOMBIE)
		reaper = &g_bootstrap_task;

	/* Under g_wait_lock, like every other edit to these lists -- this one
	 * splices a whole list into the reaper's and is what a mass teardown
	 * runs on several CPUs at once.  The zombies are collected rather than
	 * queued here, so dead_thread_queue()'s lock is never taken inside
	 * g_wait_lock. */
	task_t *zombies[REPARENT_ZOMBIE_MAX];
	int nz = 0;
	uint64_t flags;

	spin_lock_irqsave(&g_wait_lock, &flags);
	task_t *child = task->first_child;
	while (child) {
		task_t *nxt = child->next_sibling;

		/* A zombie LEADER whose threads still run is not a finished
		 * process: it is handed on like a live child, to be reported
		 * when its last thread leaves -- or to be taken over by one of
		 * them that execs. */
		if (child->state == TASK_ZOMBIE &&
		    !(child->group_leader == child && child->nr_threads > 0)) {
			child->parent = reaper; /* keep the field consistent */
			child->next_sibling = NULL;
			if (nz < REPARENT_ZOMBIE_MAX)
				zombies[nz++] = child;
			/* Over the batch size the zombie simply stays where it
			 * is: it is off this list and off the reaper's, so it
			 * leaks rather than being freed twice. */
		} else {
			child->parent = reaper;
			child->next_sibling = reaper->first_child;
			reaper->first_child = child;
		}
		child = nxt;
	}
	task->first_child = NULL;
	spin_unlock_irqrestore(&g_wait_lock, flags);

	for (int i = 0; i < nz; i++)
		dead_thread_queue(zombies[i]);
}

/* ============================================================================
 * Release the exiting thread's address space, in its own context
 *
 * A dying process used to keep every page it had until some *other* task
 * happened to enter the scheduler voluntarily, because that is the only place
 * the reaper runs.  For a mail client that meant holding on to the better part
 * of a gigabyte after the window had already closed, and the release itself
 * then ran on the scheduling tail of whatever unrelated task was picked next.
 *
 * The thread that is leaving is the right one to do this, and now is the right
 * time: it has nothing left to do, it is not on any run queue, and it is
 * running with interrupts on where the work can be interrupted like any other.
 *
 * Idempotent, so the park loop below can call it without checking.
 * ========================================================================== */
void exit_mm_self(task_t *task)
{
	mm_struct_t *mm;
	uint64_t *pml4;

	if (!task)
		return;

	/* This has to be the running task -- it switches CR3 -- and it must
	 * already be unrunnable, which is what makes "no other CPU can pick
	 * it up mid-teardown" true rather than hopeful. */
	BUG_ON(task != sched_current());
	BUG_ON(task->on_rq);
	might_sleep();

	mm = task->mm;
	pml4 = task->pml4;
	if (!mm && !pml4) {
		vfork_release(task); /* nothing left to leave: let the lender go */
		return; /* already done */
	}

	/* A leader whose threads live on: their faults and their bookkeeping
	 * go through it (task_mm_owner()), its root included, so it keeps the
	 * address space for them -- off it, on the kernel's tables -- and the
	 * last of them lets it go (exit_mm_drop_deferred()).  The same for the
	 * vfork children still running on it: they are routed here too, and
	 * the last of them lets it go (vfork_borrow_end()).  Decided under the
	 * task-list lock, which their leaving the group is counted under, and
	 * the borrowers under vfork_owner_owes_release()'s lock: either one is
	 * still counted and will see the mark, or none is and the leader goes
	 * on below. */
	if (task->group_leader == task) {
		uint64_t lflags;
		bool keep;

		spin_lock_irqsave(&g_task_list_lock, &lflags);
		keep = task->nr_threads > 0 ||
		       vfork_owner_borrowed(task);
		if (keep)
			task->exit_mm_deferred = true;
		spin_unlock_irqrestore(&g_task_list_lock, lflags);
		if (keep) {
			mm_switch_address_space(g_kernel_pml4);
			vfork_release(task);
			return;
		}
	}

	/* An address space reached through a shared record must be the same
	 * one the task points at, or the wrong tables get taken apart. */
	WARN_ON(mm && mm->pml4 && mm->pml4 != pml4);

	/* A vfork child (the last of its process here): done with the
	 * borrowed bookkeeping, while it still holds the tables a release left
	 * to it writes back from. */
	vfork_borrow_end(task, pml4);

	/* The tables are about to be freed wholesale rather than unmapped
	 * range by range.  A watched device mapping's dirty bits were read
	 * when its record was retired -- task_close_open_files(), on the last
	 * thread out -- which ran before this and is therefore where the
	 * harvest lives; by now the records are empty and there is nothing
	 * left here to read. */

	/* Stop advertising ownership of user memory BEFORE giving it up.
	 * copy_to_user/copy_from_user test exactly this, so a preemption in
	 * this window finds a task that says it cannot reach user addresses --
	 * which by the next line is true.  Reversed, the same window has the
	 * kernel faulting on a user address for a task that no longer has
	 * one mapped. */
	/* Under g_task_list_lock: sys_getprocinfo reads a task's page-table
	 * root under that lock and walks the tables while still holding it,
	 * so the root must not be withdrawn -- and the tables freed below --
	 * while a walker that found it is inside them.  exec publishes its
	 * new root the same way. */
	{
		uint64_t lflags;
		spin_lock_irqsave(&g_task_list_lock, &lflags);
		task->pml4 = NULL;
		task->mm = NULL;
		spin_unlock_irqrestore(&g_task_list_lock, lflags);
	}
	__atomic_thread_fence(__ATOMIC_SEQ_CST);

	/* Leave the address space before destroying it.  The kernel's own
	 * tables carry this stack and the direct map -- both live in entries
	 * every address space shares -- so there is solid ground to stand on
	 * while the walk below frees the rest. */
	mm_switch_address_space(g_kernel_pml4);

	/* From here to the end of the walk the scheduler must keep handing
	 * this task the CPU, or the teardown stops half-done. */
	task->in_exit_teardown = true;

	if (mm) {
		/* The shared record owns ONE address space.  This task's own
		 * root is normally the same tables -- but if it is not, this is
		 * the last reference to them in existence: both fields were
		 * cleared above, so nothing downstream (not even
		 * sched_remove_task, which makes the same check) can ever see
		 * it again.  Dropping it here silently loses the whole address
		 * space: its pages, its stacks and its page tables. */
		uint64_t *shared = mm->pml4;

		MM_LEAK_INC(g_as_destroy_exit_self);
		MM_LEAK_INC(g_as_exit_self_mm);
		mm_struct_put(mm);
		if (pml4 && pml4 != shared) {
			WARN(1, "task %d: pml4 %p is not the mm_struct's %p - freeing it here or it is lost",
			     task->id, (void *)pml4, (void *)shared);
			mm_destroy_address_space(pml4);
		}
	} else {
		MM_LEAK_INC(g_as_destroy_exit_self);
		MM_LEAK_INC(g_as_exit_self_own);
		mm_destroy_address_space(pml4);
	}

	task->in_exit_teardown = false;

	/* The last thread of a process whose leader went first: the
	 * leader's hold on the address space goes with it. */
	if (task->group_leader && task->group_leader != task)
		exit_mm_drop_deferred(task->group_leader);

	/* Off the borrowed address space now -- CR3 is the kernel's and the
	 * reference is dropped -- so the thread parked in vfork can have it
	 * back.  A no-op for anything but a vfork child. */
	vfork_release(task);
}

/* Drop the address space a leader kept for its threads (exit_mm_self()), once
 * none is left -- by whichever gets here first after that: the last thread,
 * or an exec that took the process over.  Process context. */
void exit_mm_drop_deferred(task_t *ldr)
{
	mm_struct_t *lmm = NULL;
	uint64_t *lpml4 = NULL;
	uint64_t lflags;

	if (!task_ptr_ok(ldr))
		return;
	spin_lock_irqsave(&g_task_list_lock, &lflags);
	if (ldr->exit_mm_deferred && ldr->nr_threads == 0 &&
	    !vfork_owner_borrowed(ldr)) {
		ldr->exit_mm_deferred = false;
		lmm = ldr->mm;
		lpml4 = ldr->pml4;
		ldr->mm = NULL;
		ldr->pml4 = NULL;
	}
	spin_unlock_irqrestore(&g_task_list_lock, lflags);
	/* A leader that was a vfork child: its process is done with the
	 * borrowed space now (still held, by the references below). */
	if (lmm || lpml4)
		vfork_borrow_end(ldr, lpml4 ? lpml4 : lmm->pml4);
	if (lmm) {
		uint64_t *shared = lmm->pml4;

		mm_struct_put(lmm);
		if (lpml4 && lpml4 != shared)
			mm_destroy_address_space(lpml4);
	} else if (lpml4) {
		mm_destroy_address_space(lpml4);
	}
}

/*
 * Where a thread that is finished goes.
 *
 * Gives back its address space first, then waits to be taken off the books.
 * Interrupts stay ON across the halt: a CPU halted with them off has nothing
 * that can wake it and cannot acknowledge an address-space invalidation, which
 * takes every other CPU down with it.
 */
__attribute__((noreturn)) void sched_exit_park(void)
{
	task_t *me = sched_current();

	/* A task parking that was never marked exited: name it and the path
	 * that sent it here. */
	if (me && !me->has_exited && me->state != TASK_ZOMBIE) {
		task_t *l = me->group_leader;

		WARN_RATELIMIT(1, "pid %d tgid %d '%s' parks unexited from %pS: state %d exit_lock %d exit_code %d term_sig %d dethread_victim %d leader %d group_exiting %d group_exec %p in_exit_path %d",
			       me->id, me->tgid, me->comm,
			       __builtin_return_address(0), (int)me->state,
			       (int)me->exit_lock, me->exit_code,
			       me->term_sig, (int)me->dethread_victim,
			       task_ptr_ok(l) ? l->id : -1,
			       task_ptr_ok(l) ? (int)l->group_exiting : -1,
			       task_ptr_ok(l) ? (void *)l->group_exec_task :
						NULL,
			       (int)me->in_exit_path);
	}

	/* Interrupts on before anything else.  One of the ways in here is the
	 * tail of an interrupt that was about to return to user code, so they
	 * may still be off -- and releasing an address space is far too much
	 * work to do in that state: it would hold off the timer, the
	 * invalidation acknowledgements other CPUs wait on, and every device.
	 * Nothing here returns to the interrupted context, and the loop below
	 * runs with them on regardless, so there is nothing to preserve. */
	__asm__ volatile("sti");

	exit_mm_self(me);

	/* Off its process's address space now; off its descriptor table too,
	 * unless closing it had to wait for process context (the reaper does
	 * it then, see task_finish_deferred_close()). */
	if (me) {
		__atomic_store_n(&me->exit_parked, true, __ATOMIC_SEQ_CST);
		/* A close left over from an exit marked with interrupts off
		 * is done here, by the task itself, now that they are on:
		 * the reaper would otherwise run it -- device releases,
		 * buffer frees, socket teardown -- inside whatever task
		 * switches in next, a network worker or a shell's fork
		 * included, and that task would stall for as long as the
		 * close takes.  Not while this task still holds a lock of
		 * its own (a fatal fault inside a system call parks it
		 * mid-operation): the close could need that same lock. */
		if (__atomic_load_n(&me->fds_pending_close, __ATOMIC_SEQ_CST) &&
		    __atomic_load_n(&me->fs_held, __ATOMIC_RELAXED) == 0 &&
		    __atomic_load_n(&me->fs_rdepth, __ATOMIC_RELAXED) == 0 &&
		    __atomic_load_n(&me->sleep_locks_held, __ATOMIC_RELAXED) == 0 &&
		    __atomic_load_n(&me->mm_rdepth, __ATOMIC_RELAXED) == 0)
			task_finish_deferred_close(me);
		if (!__atomic_load_n(&me->fds_pending_close, __ATOMIC_SEQ_CST)) {
			exit_release_done(me);
		} else {
			/* The close is left to whoever comes first; an exec
			 * waiting for this thread may be the one, and it
			 * looks at exit_parked only when woken. */
			task_t *ldr = me->group_leader ? me->group_leader : me;

			if (__atomic_load_n(&ldr->group_exec_task,
					    __ATOMIC_SEQ_CST))
				sched_wake_channel(
					(void *)&ldr->group_exit_inflight);
		}
	}

	/* Genuinely finished: restore the state the exit path borrowed and let
	 * the scheduler retire it.  Nothing of this task's own runs again. */
	if (me) {
		me->state = TASK_ZOMBIE;
		me->in_exit_path = false;
	}

	for (;;) {
		sched_schedule(); /* should not return */
		__asm__ volatile("sti; hlt");
	}
}

/* A task that left its group's ring (thread_group_remove()) has now given
 * back everything an exec in its process waits for: its address space and its
 * share of the descriptor table.  Lets go of its filesystem context too --
 * nothing of it resolves a path any more, and an exec deciding whether that
 * context is shared with another process (task_fs_shared_outside()) must not
 * count the dead.  Counts it out of group_exit_inflight, once, and wakes the
 * exec if one is waiting (sched_exec_de_thread()). */
static void exit_release_done(task_t *t)
{
	task_t *ldr;
	int counted = 1;

	if (!t || !__atomic_compare_exchange_n(&t->exit_counted, &counted, 2,
					       false, __ATOMIC_SEQ_CST,
					       __ATOMIC_SEQ_CST))
		return;
	task_fs_exit(t);
	/* Valid: this task holds its leader's group_ref until it is freed,
	 * and it is not freed before this. */
	ldr = t->group_leader ? t->group_leader : t;
	__atomic_sub_fetch(&ldr->group_exit_inflight, 1, __ATOMIC_SEQ_CST);
	if (__atomic_load_n(&ldr->group_exec_task, __ATOMIC_SEQ_CST))
		sched_wake_channel((void *)&ldr->group_exit_inflight);
}

/* The descriptor close sched_mark_task_exited() had to leave for process
 * context (it ran with interrupts off), done once -- whoever gets here first:
 * the reaper, or an exec waiting for this task.  Then the task counts as
 * released if it has also given its address space back. */
static void task_finish_deferred_close(task_t *t)
{
	if (__atomic_exchange_n(&t->pdeath_pending, false, __ATOMIC_SEQ_CST))
		task_pdeath_notify(t);
	if (__atomic_exchange_n(&t->fds_pending_close, false,
				__ATOMIC_SEQ_CST))
		task_close_open_files(t);
	if (__atomic_load_n(&t->exit_parked, __ATOMIC_SEQ_CST))
		exit_release_done(t);
}

void sched_remove_task(task_t *task)
{
	if (!task || task == &g_bootstrap_task || task == &g_idle_task)
		return;
	if (is_idle_task(task))
		return;

	/* A thread group leader outlives its own exit: its threads keep bare
	 * pointers to it and follow them all the way through their teardown
	 * (task_close_open_files releases the file references pinned by the
	 * LEADER's mmap table).  waitpid() reaps a zombie on has_exited alone,
	 * so without this the parent frees the leader while the last thread is
	 * still walking it -- the thread then read the freed block's poison as
	 * a vfs_file_t and faulted on 0xdeadbeefdeadbeef.
	 *
	 * Postpone; the thread that drops the last group_ref below puts the
	 * leader back on the dead queue.  Nothing has been torn down at this
	 * point, so the leader is left completely intact -- it must be, since
	 * those threads are about to read it.
	 *
	 * Under g_dead_thread_lock, not the task-list lock: this decision and
	 * the ref drop that reverses it have to be indivisible with respect to
	 * the queue they hand the leader through, or both sides can conclude
	 * they own it -- one frees it while the other is still queuing it. */
	{
		uint64_t gflags;
		spin_lock_irqsave(&g_dead_thread_lock, &gflags);
		if ((task->group_leader == task && task->group_ref > 0) ||
		    task->pin_count > 0) {
			task->destroy_deferred = true;
			/* Re-arm the queue guard: this task_t is NOT being
			 * destroyed after all, so the last thread out must be
			 * able to queue it again. */
			task->on_dead_queue = false;
			spin_unlock_irqrestore(&g_dead_thread_lock, gflags);
			return;
		}
		/* Committed, under the same lock a pin is taken with: from
		 * here nobody may take a new reference to this task_t, and
		 * every would-be pinner is told so rather than being left to
		 * dereference it after it is gone. */
		task->condemned = true;
		spin_unlock_irqrestore(&g_dead_thread_lock, gflags);
	}

	/* Still inside its own address-space teardown.
	 *
	 * The "is it running" test below only asks whether the task is
	 * current_task on some CPU -- and a task PREEMPTED in the middle of
	 * mm_destroy_address_space() is not: it sits on a run queue waiting to
	 * finish the walk.  Freeing it here takes its kernel stack out from
	 * under that walk and abandons whatever it had not yet released, which
	 * is the same leak as before, just through a narrower window.
	 *
	 * Put it back on the dead list instead; the walk is guaranteed to
	 * finish, because in_exit_teardown also keeps the scheduler handing it
	 * the CPU.  on_dead_queue stays set (it is never cleared), so this
	 * requeues without letting anything else queue it twice. */
	if (task_still_exiting(task)) {
		uint64_t tflags;

		spin_lock_irqsave(&g_dead_thread_lock, &tflags);
		task->dead_next = g_dead_head;
		g_dead_head = task;
		g_dead_thread_count++;
		spin_unlock_irqrestore(&g_dead_thread_lock, tflags);
		return;
	}

	// SMP SAFETY: If the task is currently executing on another CPU, we must
	// wait for it to stop before freeing its resources (especially kernel stack).
	// This can happen when killing a task that's running on a different CPU.
	if (sched_is_smp()) {
		// Check if any CPU has this task as current_task
		uint32_t online = percpu_get_online_count();
		int retries = 0;
		const int max_retries = 10000;

		while (retries < max_retries) {
			uint32_t running_on = (uint32_t)-1;
			for (uint32_t cpu = 0; cpu < online; cpu++) {
				percpu_t *p = percpu_get(cpu);
				if (p && p->current_task == task) {
					running_on = cpu;
					break;
				}
			}

			/* `current_task' alone is not enough.  sched_schedule()
			 * re-points it at the NEXT task, then keeps running on
			 * the old task's stack with interrupts enabled -- FPU
			 * save, debug registers, any IRQ that lands -- until
			 * ctx_switch_asm finally moves RSP.  A dying task in
			 * that window is nobody's current_task, and this used
			 * to free its stack out from under it: the exiting
			 * task's parent had already put it on the dead list
			 * (sched_defer_reap from waitpid), in_exit_path had
			 * just been cleared, and the reaper on an idle CPU
			 * released the stack while CPU0 was still on it.  The
			 * fault was a double fault at RIP=0 with RSP inside a
			 * zeroed kernel-stack page and current == idle/0,
			 * "ps aux" exiting while a browser was busy.
			 *
			 * `sp' is the reliable signal: the dispatcher zeroes it
			 * when a task starts running and ctx_switch_asm
			 * publishes it only once RSP has left that stack.
			 * sp == 0 means "on a stack somewhere, or still
			 * switching off one" -- wait for it either way. */
			if (running_on == (uint32_t)-1 &&
			    __atomic_load_n(&task->sp, __ATOMIC_ACQUIRE) != 0) {
				break; // Off every CPU and off its stack
			}

			// Task is still running — nudge ONLY the CPU it is on.
			// The previous smp_send_reschedule_all() here IPI'd every
			// CPU on every retry, an IPI storm that dominated the
			// spin's cost (each IPI to a HLT-parked vCPU is
			// expensive under virtualization).
			if (running_on != (uint32_t)-1)
				smp_send_reschedule(running_on);

			// Brief pause to let the other CPU context switch
			for (volatile int i = 0; i < 1000; i++) {
				__asm__ volatile("pause" ::: "memory");
			}

			retries++;
		}

		if (retries >= max_retries) {
			MM_LEAK_INC(g_leak_still_running);
			kprintf("sched_remove_task: WARNING: task %d still running after %d retries\n",
				task->id, max_retries);
			// SAFETY: Do NOT proceed with destruction!  The task's PML4 may
			// still be loaded in a CPU's CR3.  Destroying the address space
			// would free the PML4 page, which gets zeroed on reuse, wiping
			// PML4[511] (kernel mapping) and causing a triple fault.
			// Leak the task rather than crash the system.
			return;
		}
	}

	// Remove from parent's child list
	if (task->parent)
		sched_remove_child(task->parent, task);

	// Reparent children to init
	sched_reparent_children(task);

	/* Remove from every per-CPU run queue.  Unconditional on purpose --
	 * see rq_remove_force(): on_rq is a hint that a concurrent dequeue can
	 * have cleared while the task is still reachable. */
	rq_remove_force(task);

	/* If sched_mark_task_exited deferred fd-closing because it was called
     * from IRQ context (signal_deliver_irq dispatching SIG_DFL_TERM from
     * the keyboard ISR), do it now.  Without this, the FDs leak forever:
     * dead_thread_reap only handles thread zombies (exit_signal == 0); a
     * normal process like curl never goes through it, so its
     * fds_pending_close flag would be ignored.  Also force-release any
     * filesystem locks the dying task was holding (e.g. fat32_io_lock
     * mid-write while sleeping on a USB MSD completion) — otherwise
     * every subsequent FS op blocks forever on the orphaned mutex. */
	vfs_release_locks_for_task(task->id);
	/* Then the mounts it held for an operation it never finished: after
	 * its filesystem locks, so an unmount waiting for these finds the
	 * instance unlocked. */
	vfs_mnt_release_task(task);
	if (__atomic_exchange_n(&task->pdeath_pending, false, __ATOMIC_SEQ_CST))
		task_pdeath_notify(task);
	if (__atomic_exchange_n(&task->fds_pending_close, false,
				__ATOMIC_SEQ_CST))
		task_close_open_files(task);

	/* A vfork child whose process never ran exit_mm_self() still borrows:
	 * its borrowing ends here, while it is still listed (a lender's exec
	 * moves the routes it finds on the list) and still holds the tables a
	 * release left to it writes back from. */
	vfork_borrow_end(task, task->pml4 ? task->pml4 :
			       (task->mm ? task->mm->pml4 : NULL));

	// Remove from global task list
	uint64_t flags;
	spin_lock_irqsave(&g_task_list_lock, &flags);
	task_list_remove(task);
	spin_unlock_irqrestore(&g_task_list_lock, flags);

	// NOTE: File descriptors are NOT re-closed below.  sched_mark_task_exited()
	// already closed all FDs in the non-deferred path (or this function did
	// the deferred close just above).  Closing them again here would
	// double-free pipe ends / vfs_file_t objects whose memory may have been
	// reallocated.  The redundant close was the root cause of SLAB double-free
	// crashes observed on VMware SMP.

	// SMP barrier: Before destroying address space, ensure no other CPU has
	// TLB entries pointing to pages we're about to free. This prevents races
	// where another CPU uses stale TLB entries to access freed/reallocated pages.
	/* Aimed at this task's address space rather than broadcast: nobody else
	 * can hold its translations, and the spin above has already established
	 * that the task is not running anywhere, so this is normally free. */
	if (smp_is_enabled()) {
		if (task->pml4)
			smp_tlb_shootdown_mm_sync(virt_to_phys(task->pml4));
		else
			smp_tlb_shootdown_sync();
	}

	/* A vfork child that died without ever running exit_mm_self() (an
	 * exit marked from interrupt context) still holds its lender parked:
	 * the spin above has established it runs nowhere, so let go here.
	 * The reference it holds on the shared record is dropped just below
	 * like any other thread's (its borrowing was ended above). */
	vfork_release(task);

	// Release mm_struct (deferred from sched_mark_task_exited).
	// The spin-wait above guarantees the task is no longer running on any
	// CPU, so no CR3 register still references this PML4.
	if (task->mm) {
		/* The shared record owns ONE address space.  If this task's own
		 * root is a different one, dropping the pointer here is the
		 * last chance anybody had to free it -- and this branch used to
		 * drop it unconditionally, on the assumption that ->pml4 and
		 * ->mm->pml4 always name the same tables.  Where they did not,
		 * a whole address space -- its pages, its stacks, its page
		 * tables -- was left with nothing pointing at it and no way to
		 * reach it.  Assert the assumption rather than trust it. */
		uint64_t *own = task->pml4;
		uint64_t *shared = task->mm->pml4;

		mm_struct_put(task->mm);
		task->mm = NULL;
		task->pml4 = NULL; // the shared record owned `shared`
		if (own && own != shared) {
			WARN(1, "task %d: pml4 %p was not the mm_struct's %p - freeing it here or it is lost",
			     task->id, (void *)own, (void *)shared);
			mm_destroy_address_space(own);
		}
	}

	// Destroy address space (legacy path — tasks without mm_struct)
	if (task->pml4) {
		MM_LEAK_INC(g_as_destroy_remove_task);
		mm_destroy_address_space(task->pml4);
		task->pml4 = NULL;
	}

	// Free kernel stack - no CPU is on it any more: the wait for task->sp
	// above ended only after the switch away from it.
	if (task->kernel_stack_base && task->privilege == TASK_USER) {
		mm_free_guarded_kstack(task->kernel_stack_base,
				       KERNEL_STACK_SIZE);
	}

	/* Off every CPU, address space and descriptors gone: released, if
	 * the park never said so (it normally has; this is idempotent). */
	exit_release_done(task);

	/* Release this thread's hold on its leader's task_t.  Done HERE, at the
	 * last possible moment, because everything above may still follow
	 * task->group_leader (the deferred fd close does).  If we are the last
	 * structure referring to a leader whose destruction was postponed, put
	 * it back on the dead queue -- the next scheduling tail frees it for
	 * real, this time finding group_ref at zero.
	 *
	 * The leader cannot be freed underneath this: the only path that frees
	 * one consults group_ref under this same lock, and ours is still
	 * counted until the decrement below.
	 *
	 * The queuing is done inline rather than through dead_thread_queue()
	 * because it must happen under the SAME acquisition as the decrement.
	 * Released in between, the postponing side could re-enter, find
	 * group_ref already at zero, and destroy the leader while this call was
	 * still on its way to queuing it. */
	{
		task_t *ldr = task->group_leader;

		if (ldr && ldr != task && task_ptr_ok(ldr))
			task_put_leader_ref(ldr);
	}
	/* And a vfork child's on the lender it borrowed from (and the husk it
	 * was moved to), kept to this point for the same reason. */
	vfork_hold_drop(task);

	/* The region table is a separate allocation now, and every task owns
	 * one -- including a thread's empty one.  Released here, with the
	 * task_t it belongs to. */
	mm_regions_free(task);
	/* Its working directory, root and executable path (references:
	 * readers elsewhere may hold their own). */
	task_paths_release(task);
	/* What was still queued for it: nothing can queue more now. */
	signal_cleanup_task(task);
	if (task->signals.sigfd_wq) {
		/* epoll sets watching a signalfd registered on this queue
		 * (kernel/net/eventpoll.c) leave it before it goes. */
		extern void eventpoll_wq_free(struct wait_queue_head *h);

		eventpoll_wq_free(task->signals.sigfd_wq);
		kfree(task->signals.sigfd_wq);
		task->signals.sigfd_wq = NULL;
	}
	if (task->signals.sigfd_proc_wq) {
		/* The process's queue, on a leader that still has it (an exec
		 * that made another thread the leader took it along). */
		extern void eventpoll_wq_free(struct wait_queue_head *h);

		eventpoll_wq_free(task->signals.sigfd_proc_wq);
		kfree(task->signals.sigfd_proc_wq);
		task->signals.sigfd_proc_wq = NULL;
	}
	/* Off the wait-channel table, where a waker would otherwise still
	 * find it. */
	wc_unlink(task);
	/* From this instant, any pointer to this task_t is stale; the enqueue
	 * check keys on this. */
	task->alive_magic = TASK_MAGIC_DEAD;
	kfree(task);
}

// ============================================================================
// Demand-paged region registration (used by the ELF loader for BSS)
// ============================================================================

mmap_region_t *task_register_lazy_region(task_t *task, uint64_t start,
					 uint64_t length, uint64_t prot,
					 struct vfs_file *file, uint64_t offset)
{
	mmap_region_t *r;

	if (!task || !length)
		return NULL;
	r = mm_alloc_mmap_region(task);
	if (!r)
		return NULL;
	r->start = start;
	r->length = length;
	r->prot = prot;
	r->flags = 0;
	r->fd = -1;
	r->offset = offset;
	r->lazy = true;
	r->file = file ? vfs_dup(file) : NULL;
	mm_region_insert(task, r);
	return r;
}

// ============================================================================
// FORK
// ============================================================================

task_t *sched_fork_current(void)
{
	task_t *cur = sched_current();
	if (!cur || cur->privilege != TASK_USER)
		return NULL;

	task_t *child = (task_t *)kalloc(sizeof(task_t));
	if (child)
		child->alive_magic = TASK_MAGIC_ALIVE;
	if (!child)
		return NULL;

	/* Cloning write-protects every page of the PARENT as it goes, and takes
	 * a reference on each.  A page fault in another thread of this process
	 * must not run in the middle of that: it holds the address-space
	 * semaphore for reading, and would otherwise be free to resolve a
	 * copy-on-write page -- deciding the page is unshared and making it
	 * writable again -- between our marking it and our taking the
	 * reference.  Parent and child would then share a writable page. */
	task_t *mm_owner = mm_owner_lock(cur, true);
	uint64_t *child_pml4;

	/* MAP_SHARED regions must be shared outright rather than COW'd. */
	bool has_shared = false;
	for (uint32_t i = 0; mm_owner && i < mm_owner->mmap_hwm; i++) {
		if (mm_owner->mmap_regions[i].in_use &&
		    (mm_owner->mmap_regions[i].flags & MAP_SHARED)) {
			has_shared = true;
			break;
		}
	}

	if (has_shared) {
		child_pml4 = mm_clone_address_space_with_shared(cur->pml4,
								mm_owner);
	} else {
		child_pml4 = mm_clone_address_space(cur->pml4);
	}
	mm_owner_unlock(mm_owner, true);
	if (!child_pml4) {
		kfree(child);
		return NULL;
	}

	uint8_t *k_stack_mem =
		(uint8_t *)mm_alloc_guarded_kstack(KERNEL_STACK_SIZE);
	if (!k_stack_mem) {
		mm_destroy_address_space(child_pml4);
		kfree(child);
		return NULL;
	}
	uint64_t k_stack_top =
		((uint64_t)(k_stack_mem + KERNEL_STACK_SIZE)) & ~0xFUL;

	// Copy parent
	task_user_gs_sync(cur);
	mm_memcpy(child, cur, sizeof(task_t));
	sched_wc_reset(child);
	/* The creator's descriptor chunks are the creator's: a child with a
	 * table of its own gets its own chunks (fd_table_clone()). */
	for (int i = 0; i < TASK_FD_CHUNKS; i++)
		child->fd_ext[i] = NULL;
	task_pdeath_fork(child, cur, false);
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
	child->blk_cpl_ctx = NULL; /* the creator's stack, not ours */
	child->plug = NULL; /* likewise */
	child->dm_submit_frame = NULL; /* likewise */
	child->vfs_walk = NULL; /* likewise */
	mm_memset(child->mnt_held, 0, sizeof(child->mnt_held)); /* the parent's */
	child->wq_worker = NULL; /* a pool's worker, the child is not */

	/* The copy above duplicated the POINTER to the parent's region table,
	 * not the table.  Give the child its own with the parent's contents --
	 * otherwise the two share one allocation and both free it.
	 *
	 * Take it from the OWNER: a CLONE_VM thread holds an empty table by
	 * design (its lookups route to the group leader), so forking from one
	 * copied nothing and the child died on its first lazy page. */
	if (!mm_regions_clone_ref_of(child, cur)) {
		mm_free_guarded_kstack(k_stack_mem, KERNEL_STACK_SIZE);
		mm_destroy_address_space(child_pml4);
		kfree(child);
		return NULL;
	}

	/* The rest of the leader-only address-space state, from the same
	 * place: a thread's own copies are stale by design, and the child is
	 * about to become an owner in its own right. */
	{
		task_t *mm_src = task_mm_owner(cur);

		child->brk_start = mm_src->brk_start;
		child->brk = mm_src->brk;
		child->mmap_base = mm_src->mmap_base;
		child->mmap_ceiling = mm_src->mmap_ceiling;
		child->mmap_low_offset = mm_src->mmap_low_offset;
	}

	/* Fresh address space, fresh lock -- the copy took the parent's, which
	 * another thread in the group may have held at that instant. */
	mm_rwsem_init(&child->mmap_lock, "mmap_lock");
	child->mm_rdepth = 0;
	child->mm_close_later = NULL;

	/* A new task, and a new occupant of its pid: stamp it so a tracer link
	 * naming the parent cannot be mistaken for one naming the child. */
	child->incarnation = task_next_incarnation();

	/* The child of a traced process is NOT itself traced.  The copy above
	 * duplicated the parent's tracer link, which would have handed the
	 * debugger a second tracee it never asked for and never stops for --
	 * the child would park in a trace stop that nobody collects.  Tracing
	 * a fork is opt-in (PTRACE_O_TRACEFORK) and is arranged deliberately by
	 * whoever set the option, not inherited by accident. */
	child->tracer_pid = 0;
	child->tracer_incarnation = 0;
	/* Nor the parent's watchpoints.  They are armed on behalf of a tracer
	 * that does not know this child exists, and a debug register left set
	 * here would trap a process nobody is watching -- a SIGTRAP whose
	 * default action kills it. */
	child->dr_addr[0] = 0;
	child->dr_addr[1] = 0;
	child->dr_addr[2] = 0;
	child->dr_addr[3] = 0;
	child->dr_status = 0;
	child->ptrace_step = false;
	child->dr_control = 0;
	child->dr_active = 0;
	child->ptrace_options = 0;
	child->ptrace_syscall_trace = 0;
	child->ptrace_in_syscall = 0;
	child->ptrace_stopped = 0;
	child->ptrace_stop_signo = 0;
	child->ptrace_sig_delivery = 0;
	child->ptrace_signal_injected = 0;
	child->ptrace_stop_has_siginfo = 0;
	child->ptrace_stop_is_group = 0;
	child->ptrace_group_stop = 0;
	child->user_fault_frame = NULL;
	child->sleep_locks_held = 0;
	child->ptrace_event = 0;
	child->ptrace_msg = 0;
	child->ptrace_exiting = 0;
	child->ptrace_notify_seq = 0;
	child->syscall_regs_valid = 0;
	child->syscall_frame = NULL;

	/* Not a borrower, whatever the parent is.  A vfork child that forks
	 * gets a copy of the address space it was borrowing -- cloned from
	 * the lender's tables and region list above -- and owns it outright.
	 * The copy of the task_t brought the lender's route along. */
	child->vfork_mm_owner = NULL;
	child->vfork_parent_id = 0;
	child->vfork_parent_incarnation = 0;
	child->vfork_done = 0;
	child->vfork_hold = NULL;
	child->vfork_husk_hold = NULL;
	child->vfork_borrowers = 0;
	child->vfork_release_owed = false;
	child->vfork_husk = false;

	/* Fresh kernel-stack canary: the wholesale copy above duplicated the
	 * parent's.  The child's kernel context is only the hand-built
	 * fork_child_return frame (no live C frames carry the old value), so
	 * regenerating is safe — and per-task-unique canaries keep the stack-
	 * smash detector's "which task's canary is this" diagnostics honest. */
	child->stack_canary = generate_stack_canary();

	/* Demand paging: the reference each file-backed region owes its backing
	 * file was taken by mm_regions_clone_ref() above, together with the
	 * copy.  It cannot be done here: between the copy and this point a
	 * sibling thread's munmap can release the last reference, and the
	 * child would reference a file that is already gone. */

	// Child-specific fields
	/* A newly forked child has no unreported stop/continue of its own; the
	 * wholesale copy above duplicated the parent's, which would make the
	 * parent's next waitpid(WUNTRACED/WCONTINUED) report a freshly forked,
	 * running child as stopped. */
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
	child->id = sched_alloc_task_id();
	child->pml4 = child_pml4;
	child->state = TASK_READY;
	child->kernel_stack_top = k_stack_top;
	child->kernel_stack_base = k_stack_mem;
	child->rq_next = NULL;
	child->on_rq = false;
	/* The whole task struct was copied, so the child would otherwise
	 * inherit the reference the PARENT is holding for the syscall it is
	 * inside right now -- and release it on the way out of fork, giving
	 * back a reference it never took. */
	child->syscall_unix_ref = NULL;
	/* A child belongs to the PROCESS that forked it, never to the thread
	 * inside it that made the call.
	 *
	 * Recording the calling thread means no other thread can reap the child
	 * -- waitpid() walks its own child list and reports ECHILD -- and
	 * getppid() in the child answers with a thread id that names no process.
	 * A program that runs a thread per connection and forks a helper from it
	 * hits both at once, and neither reports anything: the helper is never
	 * collected, and the code that asked about its parent is quietly told
	 * something untrue. */
	child->parent = cur->group_leader ? cur->group_leader : cur;
	child->first_child = NULL;
	child->next_sibling = NULL;
	child->exit_code = 0;
	child->has_exited = false;
	child->exit_lock = 0;
	child->is_fork_child = true;
	child->wait_next = NULL;
	child->wait_channel = NULL;
	child->wakeup_tick = 0;
	child->fs_rdepth = 0; /* parent holds no fs lock during fork */
	child->fs_held = 0;
	child->need_resched = 0;
	child->remaining_ticks = SCHED_TIME_SLICE;
	/* The child starts where the parent stands: neither ahead of
	 * everything runnable nor behind it. */
	{
		task_t *fp = sched_current();

		child->vruntime = fp ? fp->vruntime : 0;
		child->exec_start = 0;
	}
	child->preempt_frame = NULL;
	child->start_tick = timer_ticks();
	child->utime_us = 0;
	child->stime_us = 0;

	// Thread group: fork creates a new process (new thread group)
	thread_group_init(child);

	// Clear clone-related fields (not inherited)
	child->clear_child_tid = NULL;
	child->set_child_tid = NULL;
	child->robust_list = NULL;
	child->robust_list_len = 0;

	// TLS: fork preserves parent's TLS (fs_base/gs_base are already
	// copied by the mm_memcpy above).  The dynamic linker uses %fs for
	// lazy PLT resolution; zeroing fs_base leaves the child with a stale
	// FS_BASE MSR from whatever task previously ran on its CPU, causing
	// wrong symbol resolution or crashes on the first unresolved PLT call.

	// Shared structures: fork creates independent copies
	child->mm = NULL; // We're using legacy pml4 field
	/* Never inherited: the parent is executing fork, not exiting. */
	child->in_exit_teardown = false;
	child->in_exit_path = false;
	task_fpu_fork(child, cur);
	child->files = NULL; // We're using legacy fd_table
	child->sighand = NULL; // We're using legacy signals.action

	// Assign child to PARENT's CPU.  This serialises parent and child
	// during the critical fork-to-exec window: the parent blocks in
	// waitpid almost immediately, so the child gets the CPU and can
	// complete setpgid → getpid → tcsetpgrp → execvp without any
	// cross-CPU races on COW pages or scheduler state.  The load
	// balancer will redistribute the child later if needed.
	// (Using percpu_find_least_loaded_cpu() here sent the child to a
	// remote CPU on systems with many cores—e.g. Dell 14-CPU—causing
	// races that never triggered on VMs or 4-CPU Lenovo hardware.)
	child->on_cpu = cur->on_cpu;

	// Copy signal handlers
	signal_fork_copy(child, cur);

	// Add to parent's child list
	/* The process adopts the child, not the thread that called fork().
	 * sched_add_child() assigns ->parent itself, so this is the assignment
	 * that decides it -- see the note above where the field is first set. */
	sched_add_child(cur->group_leader ? cur->group_leader : cur, child);

	/* Duplicate file descriptors: one reference per inherited entry, taken
	 * under the table lock.  See fd_table_clone(). */
	fd_table_clone(child, cur);

	/* The region table was copied by mm_regions_clone() above, which had to
	 * run immediately after the task_t copy; nothing to do here. */

	/* Nothing can fail the child from here: its own references to the
	 * parent's working directory, root and executable path. */
	task_paths_fork(child, cur, 0);

	// Add to global task list
	uint64_t flags;
	spin_lock_irqsave(&g_task_list_lock, &flags);
	task_list_add(child);
	spin_unlock_irqrestore(&g_task_list_lock, flags);

	// NOTE: Do NOT enqueue child here.  The caller (sys_fork) must first
	// set up child->sp (kernel stack with IRET frame) before the child
	// can be scheduled.  On SMP, enqueueing here races: another CPU picks
	// up the child and does ctx_switch_asm before sp is initialised,
	// reading garbage and crashing.

	return child;
}

// ============================================================================
// WAIT / WAKE / SLEEP
// ============================================================================

uint32_t sched_get_ppid(task_t *task)
{
	/* Through the group leader: parenthood belongs to the PROCESS, and a
	 * thread's own ->parent is NULL (see the CLONE_THREAD branch of
	 * sys_clone).  Asking a thread directly used to answer 0. */
	task_t *proc;

	if (!task)
		return 0;
	proc = task->group_leader ? task->group_leader : task;
	if (!task_ptr_ok(proc) || !proc->parent)
		return 0;
	/* The parent's tgid, not its task id: the two differ only for the
	 * moment an exec in one of the parent's threads takes over the
	 * parent's identity (sched_exec_de_thread()), and the tgid is the
	 * one that does not move. */
	return proc->parent->tgid ? (uint32_t)proc->parent->tgid :
				    (uint32_t)proc->parent->id;
}

void sched_reap_zombies(task_t *parent)
{
	if (!parent)
		return;

#define MAX_ZOMBIES 32
	task_t *zombies[MAX_ZOMBIES];
	int zombie_count = 0;

	task_t *child = parent->first_child;
	while (child && zombie_count < MAX_ZOMBIES) {
		task_t *nxt = child->next_sibling;
		if (child->has_exited && child->state == TASK_ZOMBIE) {
			zombies[zombie_count++] = child;
		}
		child = nxt;
	}

	for (int i = 0; i < zombie_count; i++) {
		sched_remove_task(zombies[i]);
	}
}

/* Atomically claim a task's `from`->READY wake transition.  Wakers run under
 * UNRELATED locks — the futex bucket lock, g_task_list_lock, and the signal
 * paths — so a plain "if (state == BLOCKED) state = READY" lets two wakers
 * claim the same task and BOTH enqueue it.  The second enqueue races the
 * task's first run: it can find the task re-BLOCKED (would enqueue a waiting
 * task), RUNNING, or already exited — observed as the rq_enqueue_locked
 * "double-enqueue" warnings under parallel teststress.  CAS makes exactly one
 * waker win; only the winner may enqueue. */
/* Claim a sleeping task: the CAS every waker in this kernel goes through.
 *
 * Which imposes a rule on the other side, on every site that parks a task.
 * TASK_BLOCKED is what makes a task claimable, and a waker finds its target
 * by one of two fields: sched_wake_channel() and sched_wake_channel_once()
 * match `wait_channel', sched_wake_expired_sleepers() matches `wakeup_tick'
 * -- and the latter has no channel to qualify it, so ANY non-zero deadline
 * already in the past matches.  Neither takes the lock the parking site
 * holds; nothing about that lock holds them off.
 *
 * So a parking site must write its identity FIRST and the state LAST:
 *
 *	cur->wait_channel = <what it waits on>;
 *	cur->wakeup_tick  = <deadline, or 0>;
 *	cur->state        = TASK_BLOCKED;
 *	sched_schedule();
 *
 * The other order publishes the task as claimable while both fields still
 * describe its PREVIOUS sleep, and a stale deadline is claimed by the very
 * next tick on any processor.  The task is then enqueued while it is still
 * executing at the parking site -- which is safe only by way of the sp == 0
 * double-run guard -- and comes straight back out of sched_schedule() having
 * never slept.  Nothing returns a wrong answer, because every caller here
 * re-checks its condition in a loop; it is paid for in syscalls, and in
 * threaded processes it is paid continuously.
 *
 * And a rule on the waker: after the claim it enqueues the task and writes
 * nothing of it.  A task claimed before it has switched away needs no enqueue
 * to go on -- it finds itself READY, returns from sched_schedule() and may be
 * asleep again, on something else, before the waker's next instruction (which
 * an interrupt can put off for as long as it likes).  A waker that cleared
 * the two fields then cleared the NEW sleep's: a task parked on a lock with
 * no channel to find it by and no deadline, asleep for good, and everything
 * behind that lock with it.  sched_schedule() clears them when it returns.
 *
 * (Publishing BLOCKED before arming a comparator or re-checking a condition
 * is a separate and also-necessary ordering; the two nest, identity first.
 * kernel/ke/hrtimer.c does both.) */
int sched_claim_wake(task_t *t, task_state_t from)
{
	task_state_t expected = from;
	return __atomic_compare_exchange_n(&t->state, &expected, TASK_READY,
					   false, __ATOMIC_ACQ_REL,
					   __ATOMIC_ACQUIRE);
}

// Wake a single blocked task and enqueue it to its CPU's run queue
static void sched_wake_task(task_t *task)
{
	if (task && sched_claim_wake(task, TASK_BLOCKED)) {
		sched_enqueue_ready(task);
	}
}

/* The wait-channel table.
 *
 * A wake used to walk every task in the system -- the whole global list,
 * under its one lock, interrupts off -- to find the few parked on its
 * channel.  Every socket message, pipe write, poll wake and sleeping-lock
 * release in the system paid for that walk, and they all queued for the same
 * lock to do it: a browser at work keeps eight processors busy with hundreds
 * of threads passing messages, and the walks alone took most of each
 * processor, the rest of the system stalling behind them.
 *
 * So a task that parks on a channel is first linked onto the bucket of a
 * hash table that channel maps to (task_set_blocked -> sched_wc_link), and
 * a wake looks only there.  Every task BLOCKED on a channel is on that
 * channel's bucket: it is linked before it publishes BLOCKED, and the only
 * ones that leave a bucket are those a waker claimed (they are no longer
 * BLOCKED) and those being freed.  A task woken any other way -- a deadline,
 * a signal, a direct wake -- stays linked until it parks again; the claim
 * below never takes one that is not BLOCKED on this channel, which is the
 * same test the walk made.  Each bucket's lock is a leaf: nothing is taken
 * under it. */
#define WC_BUCKETS 1024
static struct {
	spinlock_t lock;
	task_t *head;
} g_wc[WC_BUCKETS] = { [0 ... WC_BUCKETS - 1] = {
			       .lock = SPINLOCK_INIT("wchan"),
			       .head = NULL,
		       } };

static inline uint32_t wc_hash(const void *channel)
{
	uint64_t x = (uint64_t)channel;

	x ^= x >> 33;
	x *= 0xff51afd7ed558ccdULL;
	x ^= x >> 33;
	return (uint32_t)(x & (WC_BUCKETS - 1));
}

/* Take `t' off bucket `b' (whose lock is held, and which `t' is on). */
static void wc_unlink_locked(uint32_t b, task_t *t)
{
	if (t->wc_prev)
		t->wc_prev->wc_next = t->wc_next;
	else
		g_wc[b].head = t->wc_next;
	if (t->wc_next)
		t->wc_next->wc_prev = t->wc_prev;
	t->wc_next = NULL;
	t->wc_prev = NULL;
	t->wc_bucket = 0;
}

/* Take `t' off whatever bucket it is on.  Every change of wc_bucket is made
 * under the lock of the bucket it names, so the value is checked again
 * under that lock. */
static void wc_unlink(task_t *t)
{
	uint32_t old = __atomic_load_n(&t->wc_bucket, __ATOMIC_ACQUIRE);
	uint64_t fl;

	if (!old || old > WC_BUCKETS)
		return;
	spin_lock_irqsave(&g_wc[old - 1].lock, &fl);
	if (t->wc_bucket == old)
		wc_unlink_locked(old - 1, t);
	spin_unlock_irqrestore(&g_wc[old - 1].lock, fl);
}

/* The calling task is about to park on t->wait_channel: be on its bucket.
 * Only the task itself links itself, so once off its old bucket it can be on
 * no other but this one. */
void sched_wc_link(task_t *t)
{
	uint32_t b = wc_hash(t->wait_channel);
	uint64_t fl;

	if (__atomic_load_n(&t->wc_bucket, __ATOMIC_ACQUIRE) != b + 1)
		wc_unlink(t);
	spin_lock_irqsave(&g_wc[b].lock, &fl);
	if (t->wc_bucket != b + 1) {
		t->wc_prev = NULL;
		t->wc_next = g_wc[b].head;
		if (t->wc_next)
			t->wc_next->wc_prev = t;
		g_wc[b].head = t;
		t->wc_bucket = b + 1;
	}
	spin_unlock_irqrestore(&g_wc[b].lock, fl);
}

/* A task_t made by copying another one: the copy is on no bucket. */
void sched_wc_reset(task_t *t)
{
	t->wc_next = NULL;
	t->wc_prev = NULL;
	t->wc_bucket = 0;
}

// Wake all tasks blocked on a channel
void sched_wake_channel(void *channel)
{
	if (!channel)
		return;

	/* Wake EVERY task blocked on this channel, in batches sized to the
	 * on-stack array (lock ordering: collect under g_task_list_lock, then
	 * enqueue under rq locks).
	 *
	 * CRITICAL: a waiter may be CLAIMED (state CAS'd BLOCKED->READY and
	 * wait_channel cleared) ONLY if it is also enqueued in the same pass.
	 * The previous loop scanned UNBOUNDED and claimed every match but
	 * enqueued only the first 16 — waiter #17+ was left READY with
	 * wait_channel==NULL and on no runqueue.  Being neither BLOCKED nor
	 * chained, no later wake could ever find it again: it was permanently
	 * stranded (alive but never scheduled).  This is reachable whenever
	 * more than 16 tasks wait on one channel — e.g. the single global
	 * USB-MSD I/O lock (&msd->io_locked), onto which every process's disk
	 * I/O piles under parallel load; the stranded waiter was the TLS test
	 * child hanging in a libcrypto demand page-in.
	 *
	 * Bounding the claim to the batch (nwake < 16 in the scan condition)
	 * and looping until a partial batch wakes them all with none dropped.
	 * Terminates: a woken task is off the bucket and no longer BLOCKED, and
	 * comes back only by running and going to sleep on this channel
	 * again. */
	uint32_t b = wc_hash(channel);

	for (;;) {
		task_t *to_wake[16];
		int nwake = 0;

		uint64_t flags;
		spin_lock_irqsave(&g_wc[b].lock, &flags);
		for (task_t *t = g_wc[b].head, *nx; t && nwake < 16; t = nx) {
			nx = t->wc_next;
			if (t->wait_channel == channel &&
			    sched_claim_wake(t, TASK_BLOCKED)) {
				wc_unlink_locked(b, t);
				to_wake[nwake++] = t;
			}
		}
		spin_unlock_irqrestore(&g_wc[b].lock, flags);

		for (int i = 0; i < nwake; i++)
			sched_enqueue_ready(to_wake[i]);

		if (nwake < 16)
			break; /* batch not full => every waiter has been woken */
	}
}

/* Single-pass, bounded variant -- see the note in <kernel/ke/sched.h>.
 *
 * Same claim rule as sched_wake_channel(): a waiter may be claimed only if it
 * is also enqueued in this pass, or it would be left READY, off every run
 * queue and matching no channel -- stranded for good. */
int sched_wake_channel_once(void *channel, int max)
{
	task_t *to_wake[16];
	int nwake = 0;

	if (!channel || max <= 0)
		return 0;
	if (max > (int)(sizeof(to_wake) / sizeof(to_wake[0])))
		max = (int)(sizeof(to_wake) / sizeof(to_wake[0]));

	uint32_t b = wc_hash(channel);
	uint64_t flags;
	spin_lock_irqsave(&g_wc[b].lock, &flags);
	for (task_t *t = g_wc[b].head, *nx; t && nwake < max; t = nx) {
		nx = t->wc_next;
		if (t->wait_channel == channel &&
		    sched_claim_wake(t, TASK_BLOCKED)) {
			wc_unlink_locked(b, t);
			to_wake[nwake++] = t;
		}
	}
	spin_unlock_irqrestore(&g_wc[b].lock, flags);

	for (int i = 0; i < nwake; i++)
		sched_enqueue_ready(to_wake[i]);

	return nwake;
}

/* Wake every task whose deadline has passed.
 *
 * THE ONE RULE: this is the only thing in the system that makes a TIMEOUT
 * happen.  A futex with a deadline, a poll() with a timeout, nanosleep(),
 * sem_timedwait() -- none of them are woken by an event, because the event is
 * that no event came.  A task this scan does not reach does not wait longer;
 * it waits FOR EVER.
 *
 * That is what the previous version did.  It claimed at most 16 tasks per
 * tick, in one pass, always walking from the head of the list, and its comment
 * argued the overflow was harmless because "the next tick wakes them".  That
 * holds only if the set of expired tasks drains.  It did not: every task
 * parked in poll()/select()/epoll_wait() used to re-arm `wakeup_tick = now +
 * 1' on every iteration (poll now sleeps until notified or until its real
 * deadline, but a timed poll still expires here), so each was expired again
 * on the very next tick, and each sat at the same place in the list.  Past roughly sixteen multiplexing
 * threads -- one browser tab is thirty-five -- the budget is spent before the
 * walk ever reaches the tail, every tick, for ever.  Everything after the
 * cutoff keeps its armed deadline and is never woken by it again.
 *
 * The symptom was not a slow timeout, it was a dead process: a WebKit thread
 * blocked in pthread_cond_timedwait past the cutoff never got its ETIMEDOUT,
 * so its main loop stopped iterating, so nothing drained its IPC socket, and
 * a page load stopped at 49% with 8 KB sitting readable in a socket nobody
 * was left to read.  Nothing looked broken anywhere else: the futex word was
 * exactly what the waiter slept on (no wake was owed), the network stack was
 * idle and clean, and every other thread was legitimately asleep.
 *
 * So: loop until a pass comes back short, exactly as sched_wake_channel()
 * does, and for the same reason.  The claim stays gated on batch space -- a
 * task may be claimed only if it is also enqueued in the same pass, or it is
 * left READY on no run queue and stranded -- and the loop is what turns
 * "skipped this tick" back into "woken this tick".
 *
 * Terminates: a woken task is CAS'd out of TASK_BLOCKED, so it cannot match a
 * later pass until it has run and gone to sleep again.  Each
 * full pass therefore strictly reduces the number of matches, so there are at
 * most ceil(N / SLEEPER_WAKE_BATCH) of them.
 */
#define SLEEPER_WAKE_BATCH 32

/* An exec waiting for its siblings to die (sched_exec_de_thread()) whose
 * process was sent a fatal signal meanwhile.  signal_send() only notes that
 * (group_fatal_sig): it can be called with the task-list lock held -- this
 * very sweep sends SIGALRM that way -- and waking the exec needs that lock.
 * Under g_task_list_lock. */
static bool dethread_wait_cancelled(task_t *t)
{
	task_t *ldr = t->group_leader;

	if (!ldr || !task_ptr_ok(ldr))
		return false;
	return ldr->group_exec_task == t &&
	       t->wait_channel == (void *)&ldr->group_exit_inflight &&
	       (ldr->group_fatal_sig != 0 || ldr->group_exiting);
}

/* Numbers the sweep's passes (sched_signal_shared_due_locked()).  Under
 * g_task_list_lock. */
static uint64_t g_sleeper_sweep_seq;

void sched_wake_expired_sleepers(uint64_t current_tick)
{
	int first_pass = 1;

	for (;;) {
		task_t *to_wake[SLEEPER_WAKE_BATCH];
		task_t *alarm[SLEEPER_WAKE_BATCH];
		int nwake = 0, nalarm = 0;
		uint64_t flags, sweep;

		spin_lock_irqsave(&g_task_list_lock, &flags);
		sweep = ++g_sleeper_sweep_seq;
		for (task_t *t = g_task_list_head; t; t = t->next) {
			/* Once per tick per task, whatever the batch is doing:
			 * these are the POSIX interval timers.  A process owed
			 * its SIGALRM is pinned and sent it once the lock is
			 * let go (sending takes it); one this pass has no room
			 * for is looked at again at the next tick, its timer
			 * not yet expired.  Pinned BEFORE the expiry is taken:
			 * an expiry consumed for a task that then cannot be
			 * pinned would be a SIGALRM never sent. */
			if (first_pass && nalarm < SLEEPER_WAKE_BATCH &&
			    signal_timers_due(t) && sched_task_pin(t)) {
				if (signal_check_timers(t, current_tick))
					alarm[nalarm++] = t;
				else
					sched_task_unpin(t);
			}

			if (nwake >= SLEEPER_WAKE_BATCH) {
				/* The first pass keeps walking anyway -- it
				 * still owes every remaining task the timer
				 * check above.  Later passes have nothing left
				 * to do here and stop. */
				if (first_pass)
					continue;
				break;
			}

			/* SIGKILL ends any stop.  A stop taken in the task's
			 * own context can be committed just after a kill
			 * looked for it and found it still running -- an exec
			 * killing the other threads of its process kicks each
			 * of them once -- and would then hold until something
			 * else ended it.  Caught here within a tick, claimed
			 * as the kill path claims a stop. */
			if (t->state == TASK_STOPPED) {
				if (t->has_exited ||
				    !sigismember_k(&t->signals.pending,
						   SIGKILL) ||
				    !sched_claim_wake(t, TASK_STOPPED))
					continue;
				t->ptrace_stopped = 0;
				t->ptrace_stop_signo = 0;
				t->ptrace_stop_is_group = 0;
				to_wake[nwake++] = t;
				continue;
			}
			if (t->state != TASK_BLOCKED)
				continue;
			/* A deadline that has passed, or a signal that must be
			 * delivered -- both mean "stop waiting". */
			if (!((t->wakeup_tick != 0 &&
			       current_tick >= t->wakeup_tick) ||
			      signal_pending_private(t) ||
			      sched_signal_shared_due_locked(t, sweep) ||
			      dethread_wait_cancelled(t)))
				continue;
			if (!sched_claim_wake(t, TASK_BLOCKED))
				continue;
			to_wake[nwake++] = t;
		}
		spin_unlock_irqrestore(&g_task_list_lock, flags);

		/* Outside the list lock: enqueueing takes run-queue locks, and
		 * taking those beneath this one would fix an ordering between
		 * them that every other caller would have to honour. */
		for (int i = 0; i < nwake; i++)
			sched_enqueue_ready(to_wake[i]);
		/* The SIGALRMs, with no description: nothing may be allocated
		 * here, in the timer interrupt. */
		for (int i = 0; i < nalarm; i++) {
			sched_signal_process_info(alarm[i], 0, SIGALRM, NULL);
			sched_task_unpin(alarm[i]);
		}

		first_pass = 0;
		if (nwake < SLEEPER_WAKE_BATCH)
			break; /* pass came back short => nothing is left due */
	}
}

/*
 * Tell a task's parent that it has finished: wake a waitpid() sleeper, queue
 * the SIGCHLD, and -- if the parent does not want zombies -- reap it instead.
 *
 * Shared by the two moments a process can actually become reapable: when it
 * exits with no threads outstanding, and when the LAST thread of a group goes
 * after the leader has already exited.  The second one had no notification at
 * all, so a threaded program's leader stayed a zombie for good.
 *
 * Safe to call more than once: the first call clears exit_signal (either by
 * reaping or by sending), and every later one sees zero and does nothing.
 */
/*
 * Terminate every OTHER thread of a task's group.
 *
 * A signal whose default action is Term or Core ends the PROCESS, not the
 * thread that happened to receive it -- POSIX is explicit, and it is what every
 * program assumes: abort() from a corrupted heap, or a SIGSEGV in one worker,
 * must take the whole thing down.  Killing only the receiving thread leaves the
 * rest running, so the program does not die, it HANGS: Claws Mail's malloc
 * detected heap corruption, called abort(), and the process sat there with its
 * remaining threads still scheduled.
 *
 * Same shape as sys_exit_group(): collect under g_task_list_lock, signal after
 * releasing it.  The list is maintained under that lock and a dying thread's
 * task_t is freed shortly after it is unlinked, so walking it unlocked follows
 * a stale pointer into freed memory.
 */
/* A task pointer that came out of a list which may have been corrupted,
 * checked before anything dereferences it.
 *
 * The guards in the ring walks below used to test for NULL alone, which cannot
 * catch what actually goes wrong: a task_t freed while something still refers
 * to it reads back as the slab's free poison, and 0xfeedfacefeedface is not
 * NULL -- it is a non-canonical address, so touching it is a general
 * protection fault rather than a page fault.  Taken with the task-list lock
 * held and interrupts off, that fault cannot be recovered from at all: the
 * processor wedges still holding the lock and the whole machine halts, instead
 * of one process dying.  Observed exactly so, with RAX = 0xfeedfacefeedface,
 * under two testlibc runs in parallel.
 *
 * kptr_plausible() rejects the poison and every other value that is not a
 * kernel address, before the read that would fault. */
task_t *sched_task_list_first_locked(void)
{
	return g_task_list_head;
}

bool task_ptr_ok(const task_t *t)
{
	return t && kptr_plausible((uint64_t)(uintptr_t)t);
}

/* Start the end of `ldr's process with this status (exit_group()'s code, or
 * 128 + the fatal signal), unless it has already started -- the first one
 * fixes what the parent is told.  Caller holds g_task_list_lock. */
static bool group_exit_start_locked(task_t *ldr, int code, int sig)
{
	if (ldr->group_exiting)
		return false;
	ldr->group_exit_code = code;
	ldr->group_term_sig = sig;
	__atomic_store_n(&ldr->group_exiting, true, __ATOMIC_SEQ_CST);
	return true;
}

/* Does `task', taking a fatal signal while one of its siblings is killing the
 * group to exec, die alone?  Caller holds g_task_list_lock.
 *
 * The exec's own kill does: that is what it is for.  It set SIGKILL pending on
 * every sibling under this lock when it claimed the group, and nothing sets it
 * again, so a thread dying of SIGKILL with the bit clear took THAT one.  With
 * the bit set again, the SIGKILL it took was an earlier one, sent before the
 * claim -- a kill of the process, which the exec must not swallow.
 *
 * A core-dumping signal ends only its thread during an exec, as a fault in a
 * thread that is being killed anyway should.  Any other fatal signal ends the
 * process, and the exec with it. */
static bool group_dies_alone_locked(task_t *task, int sig)
{
	if (sig == SIGKILL)
		return task->dethread_victim &&
		       !sigismember_k(&task->signals.pending, SIGKILL);
	return sig > 0 && sig < NSIG &&
	       sig_default_action(sig) == SIG_DFL_CORE;
}

void sched_kill_thread_group(task_t *task, int exit_code)
{
	if (!task)
		return;

	task_t *leader = task->group_leader ? task->group_leader : task;
	int sig = (exit_code > 128 && exit_code < 128 + NSIG) ?
			  exit_code - 128 :
			  0;

	/* group_leader is a bare pointer and nothing clears it in the
	 * surviving threads, so a leader that has already been reaped would
	 * be written straight into freed memory -- and then walked from. */
	if (!task_ptr_ok(leader)) {
		WARN_ON_ONCE(1);
		kprintf("BUG: pid %d group_leader is unusable (%p) - group not killed\n",
			task->id, (void *)leader);
		return;
	}

	/* EVERY other thread of the group is killed, in batches of the
	 * on-stack array.  A single batch used to be all there was: the
	 * threads past TASK_GROUP_KILL_MAX were never signalled, and went on
	 * running in a process that had already started to end -- the
	 * descriptors, the address space and every device object of the
	 * process held by them, and its parent never told.  No allocation
	 * here: this runs on the fatal-signal paths, interrupts possibly off.
	 *
	 * A later pass leaves out the threads that already have SIGKILL
	 * pending or have started their exit -- the earlier passes reached
	 * them -- so each pass reaches new ones; the pass count is bounded all
	 * the same, from the size of the group when the kill began. */
	int passes = 0;
	int max_passes = 2;

	for (;;) {
		task_t *targets[TASK_GROUP_KILL_MAX];
		int n = 0;
		bool more = false;
		uint64_t flags;

		spin_lock_irqsave(&g_task_list_lock, &flags);
		if (passes == 0) {
			/* Another thread is killing the group to exec: see
			 * group_dies_alone_locked().  Otherwise the process
			 * ends, and an exec in progress ends with it -- its
			 * thread is in the ring and is signalled below like
			 * every other. */
			if (leader->group_exec_task &&
			    leader->group_exec_task != task &&
			    !leader->group_exiting &&
			    group_dies_alone_locked(task, sig)) {
				spin_unlock_irqrestore(&g_task_list_lock,
						       flags);
				return;
			}
			group_exit_start_locked(leader, exit_code, sig);
			/* group_exiting (just set, or already) admits no new
			 * thread, so the group can only shrink from here. */
			max_passes = leader->nr_threads / TASK_GROUP_KILL_MAX +
				     2;
		}
		{
			/* From this thread, not from the leader: a leader that
			 * has already exited is out of the ring, and a walk from
			 * it finds nobody.  The guard is sized from the group,
			 * as in exit_group(): a fixed one broke off the walk of
			 * a large group half-way round. */
			task_t *t = task;
			int guard = 0;
			int guard_max = leader->nr_threads + TASK_GROUP_KILL_MAX * 4;

			do {
				/* Pinned HERE, while the task-list lock still
				 * proves this pointer names a live task.  A
				 * target that cannot be pinned is already being
				 * destroyed and is skipped: it needs no signal,
				 * it is leaving anyway. */
				if (t != task && !t->has_exited &&
				    (passes == 0 ||
				     (!sigismember_k(&t->signals.pending,
						     SIGKILL) &&
				      !__atomic_load_n(&t->exit_lock,
						       __ATOMIC_ACQUIRE)))) {
					if (n == TASK_GROUP_KILL_MAX) {
						more = true;
						break;
					}
					if (sched_task_pin(t))
						targets[n++] = t;
				}
				t = t->thread_group_next;
				/* A ring that does not lead back to where it
				 * started is broken, and following it
				 * dereferences whatever it happens to point at
				 * -- with the task-list lock held and interrupts
				 * off, where a fault wedges the processor still
				 * holding the lock.  Stop and say so; whatever
				 * broke the ring must not cost the system. */
				if (!task_ptr_ok(t) || ++guard > guard_max) {
					WARN_ON_ONCE(1);
					kprintf("BUG: thread group ring of tgid %d broken at %p (guard %d)\n",
						leader->id, (void *)t, guard);
					break;
				}
			} while (t != task);
		}
		spin_unlock_irqrestore(&g_task_list_lock, flags);

		/* Collected under the task-list lock and used after it is
		 * dropped.  Each one carries a pin taken during the walk, so
		 * the task_t cannot be freed underneath signal_send() -- which
		 * is what took a GPF here, reading a wait-queue pointer out of
		 * a page-poisoned task_t. */
		for (int i = 0; i < n; i++) {
			sched_signal_task(targets[i], SIGKILL);
			sched_task_unpin(targets[i]);
		}
		if (!more || ++passes >= max_passes)
			break;
	}
}

/* ============================================================================
 * exec in a threaded process
 *
 * An exec replaces the whole process, so before anything of the old image is
 * given up every other thread has to be gone: not running, and off the address
 * space and the descriptor table the exec is about to take apart.
 *
 *   claim   Under g_task_list_lock the exec'ing thread names itself in its
 *           leader's group_exec_task -- refused if the process is already
 *           ending, or another exec got there first -- and sets SIGKILL
 *           pending on every other thread of the ring.  From then on no
 *           thread can be added (thread_group_link_locked()), and a thread
 *           that takes a fatal signal dies alone (group_dies_alone_locked()),
 *           except for a signal that would have ended the process anyway.
 *   kick    Each of them is woken, in batches, the way a SIGKILL wakes a task.
 *   wait    Killable, on the leader's group_exit_inflight: until the ring is
 *           the caller alone and every task that left it has given back its
 *           address space and descriptors (exit_release_done()).  A group
 *           exit, a fatal signal to the process or a SIGKILL to the caller
 *           ends it with -EINTR.
 *   switch  A caller that is not the leader becomes it (dethread_take_leader).
 * ========================================================================== */

/* A signal that ends the process, pending on `t' or on its process: SIGKILL
 * (its own), or one whose action is the default terminate and that `t'
 * neither blocks nor has a tracer to intercept.  Core-dumping ones do not
 * count during an exec (see group_dies_alone_locked()).  The signal, or 0.
 * Under g_task_list_lock. */
static int dethread_fatal_pending(task_t *t)
{
	kernel_sigset_t all;

	if (sigismember_k(&t->signals.pending, SIGKILL))
		return SIGKILL;
	if (t->tracer_pid != 0)
		return 0;
	signal_pending_union(t, &all);
	for (int s = 1; s < NSIG; s++) {
		if (!sigismember_k(&all, s) ||
		    sigismember_k(&t->signals.blocked, s))
			continue;
		if (sig_default_action(s) == SIG_DFL_TERM &&
		    task_sighandler(t, s) == SIG_DFL)
			return s;
	}
	return 0;
}

void sched_exec_note_signal(task_t *task, int sig)
{
	task_t *ldr;
	int none = 0;

	if (!task || sig <= 0 || sig >= NSIG)
		return;
	if (sig != SIGKILL &&
	    (sig_default_action(sig) != SIG_DFL_TERM || task->tracer_pid != 0 ||
	     sigismember_k(&task->signals.blocked, sig) ||
	     task_sighandler(task, sig) != SIG_DFL))
		return;
	ldr = task->group_leader ? task->group_leader : task;
	if (!task_ptr_ok(ldr))
		return;
	/* Paired with the claim in sched_exec_de_thread(), which publishes
	 * group_exec_task and then reads the pending bits: the caller set its
	 * bit before this, so one side or the other sees the signal. */
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	if (!__atomic_load_n(&ldr->group_exec_task, __ATOMIC_SEQ_CST))
		return;
	/* Noted only.  The exec notices it at its next wake -- the next
	 * sibling to finish dying, or within a tick (dethread_wait_cancelled()):
	 * this may run with the task-list lock held. */
	__atomic_compare_exchange_n(&ldr->group_fatal_sig, &none, sig, false,
				    __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
}

/* A signal that reaches a leader which has already exited while an exec in
 * another of its threads waits for the rest of the process to go: the
 * exec'ing thread takes the leader's place and its thread id, so what is
 * sent to that id now is meant for it.  Returned pinned, NULL for anything
 * else -- in particular for a leader that has exited with no exec under way.
 *
 * Read under g_dead_thread_lock, which a task is condemned under before it
 * can be freed: the exec'ing thread clears group_exec_task before it can
 * exit, so a pointer still seen here is one that has not been condemned yet.
 * The caller may hold g_task_list_lock (the sleeper sweep sends SIGALRM that
 * way), which comes before g_dead_thread_lock. */
task_t *sched_exec_forward_pinned(task_t *task)
{
	task_t *e;
	uint64_t fl;

	if (!task || task->group_leader != task)
		return NULL;
	spin_lock_irqsave(&g_dead_thread_lock, &fl);
	e = __atomic_load_n(&task->group_exec_task, __ATOMIC_SEQ_CST);
	/* Only for an exec.  A leader that has simply gone while its threads
	 * live on keeps what is sent to it as a thread -- a tgkill() naming it
	 * is queued on it and never acted on -- and a signal to the process
	 * finds a live thread by itself (sched_signal_process_info()). */
	if (e == task || (e && (!task_ptr_ok(e) || e->condemned)))
		e = NULL;
	if (e)
		e->pin_count++;
	spin_unlock_irqrestore(&g_dead_thread_lock, fl);
	return e;
}

task_t *sched_signal_process_target_locked(task_t *t)
{
	task_t *exec;

	if (!t || t->group_leader != t)
		return t;
	exec = t->group_exec_task;
	/* A leader that has exited while its threads live on: one of them. */
	if (!exec)
		exec = t->group_live_thread;
	return (exec && exec != t) ? exec : t;
}

/* Would `x' take a signal `sig' sent to its process, now?  Not when it is on
 * its way out (exited, out of the ring, being destroyed, or killed: SIGKILL
 * pending on it), when it blocks the signal, or when it is stopped.  A stopped
 * thread takes nothing, not even a signal whose default action ends the
 * process: that one waits, pending, until a continue -- only SIGKILL ends a
 * stop (it takes its own path).  Caller holds g_task_list_lock. */
static bool sig_proc_takes(task_t *x, int sig)
{
	if (!task_ptr_ok(x) || x->has_exited || x->exit_counted ||
	    x->condemned || x->state == TASK_ZOMBIE)
		return false;
	if (sigismember_k(&x->signals.pending, SIGKILL) ||
	    sigismember_k(&x->signals.blocked, sig))
		return false;
	return x->state != TASK_STOPPED;
}

task_t *sched_signal_process_pick_locked(task_t *ldr, int sig)
{
	task_t *first, *start, *x;
	int guard = 0;

	if (!task_ptr_ok(ldr) || sig <= 0 || sig >= NSIG)
		return NULL;
	first = sched_signal_process_target_locked(ldr);
	/* The named thread (the leader, or the thread that stands in for it)
	 * when it will take the signal.  While an exec kills the other
	 * threads, only the exec'ing one: it is the process now. */
	if (sig_proc_takes(first, sig))
		return first;
	if (ldr->group_exec_task)
		return NULL;
	start = ldr->exit_counted ? ldr->group_live_thread : ldr;
	if (!task_ptr_ok(start))
		return NULL;
	x = start;
	do {
		if (x != first && sig_proc_takes(x, sig))
			return x;
		x = x->thread_group_next;
	} while (task_ptr_ok(x) && x != start && ++guard < 1000000);
	return NULL;
}

/* Does `sig', as `t's process has it disposed, end the process when nothing
 * intercepts it (default action Term or Core, untraced)? */
static bool sig_proc_fatal(task_t *t, int sig, const struct k_sigaction *act)
{
	int da = sig_default_action(sig);

	return act->sa_handler == SIG_DFL &&
	       (da == SIG_DFL_TERM || da == SIG_DFL_CORE) &&
	       t->tracer_pid == 0;
}

bool sched_signal_shared_due_locked(task_t *t, uint64_t sweep)
{
	kernel_sigset_t sh;
	task_t *ldr;

	if (!task_ptr_ok(t))
		return false;
	signal_shared_pending_get(t, &sh);
	signandset_k(&sh, &sh, &t->signals.blocked);
	if (sigisemptyset_k(&sh))
		return false;
	ldr = t->group_leader ? t->group_leader : t;
	if (!task_ptr_ok(ldr))
		return false;
	/* The first of its threads to ask in this pass works out, for every
	 * signal pending on the process, the thread that takes it, and marks
	 * those; the others only read their mark.  Asked per thread and per
	 * signal, each answer was a walk over all the threads: quadratic in
	 * their number, every tick, for as long as the signal waited. */
	if (ldr->sig_due_sweep != sweep) {
		kernel_sigset_t all;

		ldr->sig_due_sweep = sweep;
		signal_shared_pending_get(ldr, &all);
		for (int s = 1; s < NSIG; s++) {
			task_t *x;

			if (!sigismember_k(&all, s))
				continue;
			x = sched_signal_process_pick_locked(ldr, s);
			if (x)
				x->sig_due_mark = sweep;
		}
	}
	return t->sig_due_mark == sweep;
}

/* Give up a thread's hold on its leader's task_t (see group_ref in struct
 * task), handing a leader whose destruction was postponed for it back to the
 * reaper when this was the last hold. */
static void task_put_leader_ref(task_t *ldr)
{
	uint64_t gflags;

	spin_lock_irqsave(&g_dead_thread_lock, &gflags);
	if (ldr->group_ref > 0 && --ldr->group_ref == 0 &&
	    ldr->destroy_deferred) {
		ldr->destroy_deferred = false;
		if (ldr->on_dead_queue) {
			/* Already held by a reap pass that has yet to call
			 * sched_remove_task on it.  That call now finds
			 * group_ref at zero and destroys it; queuing it a
			 * second time here would destroy it twice. */
		} else {
			/* Same list, same reason it can no longer overflow:
			 * dropping a leader here leaked its whole address
			 * space. */
			ldr->dead_next = g_dead_head;
			g_dead_head = ldr;
			g_dead_thread_count++;
			ldr->on_dead_queue = true;
		}
	}
	spin_unlock_irqrestore(&g_dead_thread_lock, gflags);
}

/* Wake every thread the claim marked, in pinned batches: the wake takes run
 * queue locks and may interrupt another CPU, so it cannot be done under the
 * task-list lock.  A thread is woken once (dethread_kicked); one that goes back
 * to sleep before acting on its SIGKILL is woken again by the periodic sweep,
 * like any blocked task with a signal pending. */
static void dethread_kick(task_t *cur)
{
	for (;;) {
		task_t *batch[TASK_GROUP_KILL_MAX];
		int n = 0, guard = 0;
		bool more = false;
		uint64_t fl;

		spin_lock_irqsave(&g_task_list_lock, &fl);
		for (task_t *t = cur->thread_group_next; t != cur;
		     t = t->thread_group_next) {
			if (!task_ptr_ok(t) || ++guard > 1000000) {
				WARN_ON_ONCE(1);
				break;
			}
			if (!t->dethread_victim || t->dethread_kicked)
				continue;
			if (n == TASK_GROUP_KILL_MAX) {
				more = true;
				break;
			}
			t->dethread_kicked = true;
			if (sched_task_pin(t))
				batch[n++] = t;
		}
		spin_unlock_irqrestore(&g_task_list_lock, fl);

		for (int i = 0; i < n; i++) {
			sched_kill_wake(batch[i]);
			sched_task_unpin(batch[i]);
		}
		if (!more)
			break;
	}
}

/* The caller becomes the leader of its process: it takes the pid, the place
 * among its parent's children, the children, the session and process group,
 * the timers and the address-space bookkeeping, and the old leader -- dead, and
 * released -- is handed to the reaper without its parent ever hearing of it.
 * The caller is alone in the ring, nothing of the group is in flight, and
 * group_exec_task still names it.  Sleeps (the address-space locks). */
static void dethread_take_leader(task_t *cur, task_t *ldr)
{
	uint64_t fl, wfl;
	uint32_t pid = ldr->id, tid = cur->id;

	/* Identity, parenthood and the group, in one step for every observer:
	 * a pid lookup (under the task-list lock) and a parent's waitpid (under
	 * g_wait_lock) see either the old leader or the caller under the pid,
	 * never neither.  g_wait_lock nests inside g_task_list_lock here and
	 * in sched_wake_wait_sleepers(); only the latter takes a lock inside
	 * it (g_dead_thread_lock, for its pins). */
	spin_lock_irqsave(&g_task_list_lock, &fl);
	/* Borrowing a vfork lender's address space is the process's state:
	 * the caller gets the route now -- unused while it is not the leader
	 * (task_mm_owner() asks the leader) -- and the old leader loses it
	 * once the caller is, below, in this same section of the task-list
	 * lock that a lender's exec moves routes under. */
	vfork_route_share_locked(ldr, cur);
	/* The signals sent to the process and still pending go with it.
	 * Moved in this section of the task-list lock, which every signal to
	 * a process is queued under (and found by pid under), so each one is
	 * queued on the old leader before or on the caller after; ahead of
	 * g_wait_lock, which nests nothing.  The old leader's own pending
	 * signals die with it, as any killed thread's do. */
	signal_shared_move_locked(cur, ldr);
	spin_lock_irqsave(&g_wait_lock, &wfl);

	cur->id = pid;
	cur->tgid = (int)pid;
	ldr->id = tid;
	if (g_init_task == ldr)
		g_init_task = cur;

	{
		task_t *par = ldr->parent;

		cur->parent = par;
		cur->next_sibling = NULL;
		if (par && task_ptr_ok(par)) {
			bool found = false;

			if (par->first_child == ldr) {
				par->first_child = cur;
				found = true;
			} else {
				for (task_t *c = par->first_child; c;
				     c = c->next_sibling) {
					if (c->next_sibling == ldr) {
						c->next_sibling = cur;
						found = true;
						break;
					}
				}
			}
			if (found)
				cur->next_sibling = ldr->next_sibling;
			else
				sched_add_child_locked(par, cur);
		}
		ldr->parent = NULL;
		ldr->next_sibling = NULL;
	}
	cur->first_child = ldr->first_child;
	ldr->first_child = NULL;
	for (task_t *c = cur->first_child; c; c = c->next_sibling)
		c->parent = cur;

	cur->exit_signal = ldr->exit_signal;
	ldr->exit_signal = 0;
	cur->pgid = ldr->pgid;
	cur->sid = ldr->sid;
	cur->ctty = ldr->ctty;
	cur->dumpable = ldr->dumpable;
	cur->login_uid = ldr->login_uid;
	cur->login_session = ldr->login_session;
	cur->start_tick = ldr->start_tick;
	/* The job-control state is the process's: an unread report, and a
	 * group stop under way -- the caller's own request to join it stays
	 * valid, as the sequence number goes with it. */
	cur->jc_stop_signo = ldr->jc_stop_signo;
	cur->jc_continued = ldr->jc_continued;
	cur->jc_gstop_signo = ldr->jc_gstop_signo;
	cur->jc_gstop_seq = ldr->jc_gstop_seq;
	cur->jc_gstop_left = ldr->jc_gstop_left;
	cur->jc_gstop_done = ldr->jc_gstop_done;
	ldr->jc_stop_signo = 0;
	ldr->jc_continued = 0;
	ldr->jc_gstop_signo = 0;
	ldr->jc_gstop_left = 0;
	ldr->jc_gstop_done = false;

	/* alarm() and the interval timers are the process's and survive the
	 * exec; they are kept on the leader, which is now this task. */
	signal_itimers_move(cur, ldr);

	/* And so is the vfork parent waiting for it. */
	if (ldr->vfork_parent_id && !cur->vfork_parent_id) {
		cur->vfork_parent_id = ldr->vfork_parent_id;
		cur->vfork_parent_incarnation = ldr->vfork_parent_incarnation;
	}
	ldr->vfork_parent_id = 0;
	ldr->vfork_parent_incarnation = 0;

	/* What the caller traces now names it by its new pid; the old leader's
	 * own tracer link goes with it (its exit has already detached what
	 * IT traced). */
	for (task_t *t = g_task_list_head; t; t = t->next) {
		if (t->tracer_pid == (int)tid &&
		    t->tracer_incarnation == cur->incarnation)
			t->tracer_pid = (int)pid;
	}
	ldr->tracer_pid = 0;
	ldr->tracer_incarnation = 0;

	/* The group: the caller is its leader and only member. */
	cur->group_leader = cur;
	cur->thread_group_next = cur;
	cur->thread_group_prev = cur;
	cur->nr_threads = 1;
	cur->group_ref = 0;
	cur->destroy_deferred = false;
	cur->group_exiting = false;
	cur->group_exit_code = 0;
	cur->group_term_sig = 0;
	cur->group_exec_task = NULL;
	cur->group_fatal_sig = 0;
	cur->group_exit_inflight = 0;

	/* The process's processor time stays the process's: what its gone
	 * threads used (the victims were folded in as they left the ring),
	 * what the waited-for children used, and the old leader's own, which
	 * nothing else counts from here on.  The caller's own stays its own:
	 * as the leader it is counted directly.  One step under the task-list
	 * lock, as every reader adds it up (task_proc_cputime()). */
	cur->proc_dead_utime_us = ldr->proc_dead_utime_us + ldr->utime_us;
	cur->proc_dead_stime_us = ldr->proc_dead_stime_us + ldr->stime_us;
	cur->proc_child_utime_us = ldr->proc_child_utime_us;
	cur->proc_child_stime_us = ldr->proc_child_stime_us;
	ldr->proc_dead_utime_us = 0;
	ldr->proc_dead_stime_us = 0;
	ldr->proc_child_utime_us = 0;
	ldr->proc_child_stime_us = 0;
	ldr->nr_threads = 0;
	__atomic_store_n(&ldr->group_exec_task, NULL, __ATOMIC_SEQ_CST);
	ldr->reaped = true;

	spin_unlock_irqrestore(&g_wait_lock, wfl);
	vfork_route_cut(ldr);
	spin_unlock_irqrestore(&g_task_list_lock, fl);
	/* A signal queued on the old leader just before the move was
	 * announced (or is about to be) on a queue the old leader no longer
	 * has: announce what is pending once more on the queue that moved, a
	 * spurious wake costing nothing. */
	signal_proc_notify(cur);

	{
		/* The old leader's stand-in for the process (the caller, or
		 * nobody) is not needed any more: the process is the caller's
		 * now, and the caller is its leader and in no ring but its
		 * own.  Outside g_wait_lock, which nests nothing. */
		uint64_t gfl;

		spin_lock_irqsave(&g_dead_thread_lock, &gfl);
		ldr->group_live_thread = NULL;
		cur->group_live_thread = NULL;
		spin_unlock_irqrestore(&g_dead_thread_lock, gfl);
	}
	/* An old leader that exited before the exec kept the address space for
	 * its threads; the only one left is the caller, which holds its own. */
	exit_mm_drop_deferred(ldr);

	/* The address-space bookkeeping moves to the new owner.  Both locks,
	 * taken as the new pid: a reader that resolved the owner before the
	 * switch holds the old leader's, one that resolved it after holds the
	 * caller's, and each finds a consistent table under it.  Nothing else
	 * of the process runs: the caller is its only thread.
	 *
	 * Unless vfork children still run on the old image: then the old
	 * leader keeps it all for them -- its records, its break, the address
	 * space (exit_mm_drop_deferred() waits for them) -- and the last of
	 * them does the release the process's end owes (vfork_borrow_end()).
	 * The caller starts from its own empty table; the new image's state is
	 * set by the exec. */
	bool lent_on = vfork_owner_owes_release(ldr);

	mm_write_lock(&ldr->mmap_lock);
	mm_write_lock(&cur->mmap_lock);
	if (!lent_on) {
		mmap_region_t *regions = cur->mmap_regions;
		uint32_t capacity = cur->mmap_capacity;
		uint32_t hwm = cur->mmap_hwm;
		struct mmap_tree tree = cur->mmap_tree;

		cur->mmap_regions = ldr->mmap_regions;
		cur->mmap_capacity = ldr->mmap_capacity;
		cur->mmap_hwm = ldr->mmap_hwm;
		cur->mmap_hint = ldr->mmap_hint;
		cur->mmap_tree = ldr->mmap_tree;
		ldr->mmap_regions = regions;
		ldr->mmap_capacity = capacity;
		ldr->mmap_hwm = hwm;
		ldr->mmap_hint = 0;
		ldr->mmap_tree = tree;
		cur->brk_start = ldr->brk_start;
		cur->brk = ldr->brk;
		cur->mmap_base = ldr->mmap_base;
		cur->mmap_ceiling = ldr->mmap_ceiling;
		cur->mmap_low_offset = ldr->mmap_low_offset;
	}
	/* (Where the auxiliary vector and the image's parts are, exec records
	 * once this has returned.)
	 *
	 * Moved on, on both, past anything a reader noted: one that noted
	 * the old leader's value and re-reads through the new owner sees a
	 * different one. */
	__atomic_store_n(&cur->exec_gen,
			 __atomic_add_fetch(&ldr->exec_gen, 1,
					    __ATOMIC_SEQ_CST),
			 __ATOMIC_SEQ_CST);
	mm_write_unlock(&cur->mmap_lock);
	mm_write_unlock(&ldr->mmap_lock);

	/* The caller held the old leader's task_t as a thread of its group;
	 * it no longer is one.  Then the old leader goes to the reaper -- it is
	 * nobody's child, so nothing else would ever free it. */
	task_put_leader_ref(ldr);
	dead_thread_queue(ldr);
}

int sched_exec_de_thread(uint32_t *old_tid)
{
	task_t *cur = sched_current();
	task_t *ldr;
	uint64_t fl;
	int fsig = 0, guard = 0;

	if (!cur)
		return -EINTR;
	ldr = cur->group_leader ? cur->group_leader : cur;
	if (old_tid)
		*old_tid = cur->id;

	spin_lock_irqsave(&g_task_list_lock, &fl);
	/* Lost before it started: the process is ending, or another thread's
	 * exec already claimed it (and so killed this one). */
	if (ldr->group_exiting || ldr->group_exec_task ||
	    sigismember_k(&cur->signals.pending, SIGKILL)) {
		sigaddset_k_atomic(&cur->signals.pending, SIGKILL);
		spin_unlock_irqrestore(&g_task_list_lock, fl);
		return -EINTR;
	}
	if (ldr == cur && cur->thread_group_next == cur &&
	    __atomic_load_n(&ldr->group_exit_inflight, __ATOMIC_SEQ_CST) == 0) {
		spin_unlock_irqrestore(&g_task_list_lock, fl);
		goto single;
	}

	/* Announce the exec, then look at what is already pending: a signal
	 * sent meanwhile is either seen here or sees the announcement
	 * (sched_exec_note_signal()). */
	ldr->group_fatal_sig = 0;
	__atomic_store_n(&ldr->group_exec_task, cur, __ATOMIC_SEQ_CST);
	for (task_t *t = cur->thread_group_next; t != cur;
	     t = t->thread_group_next) {
		if (!task_ptr_ok(t) || ++guard > 1000000) {
			WARN_ON_ONCE(1);
			break;
		}
		fsig = dethread_fatal_pending(t);
		if (fsig)
			break;
	}
	if (fsig) {
		/* A signal that ends the process was already on its way to
		 * one of its threads: the process ends, as it would have had
		 * this exec come a moment later. */
		__atomic_store_n(&ldr->group_exec_task, NULL, __ATOMIC_SEQ_CST);
		group_exit_start_locked(ldr, 128 + fsig, fsig);
		sigaddset_k_atomic(&cur->signals.pending, SIGKILL);
		spin_unlock_irqrestore(&g_task_list_lock, fl);
		sched_kill_thread_group(cur, 128 + fsig);
		return -EINTR;
	}
	guard = 0;
	for (task_t *t = cur->thread_group_next; t != cur;
	     t = t->thread_group_next) {
		if (!task_ptr_ok(t) || ++guard > 1000000)
			break;
		t->dethread_victim = true;
		t->dethread_kicked = false;
		t->jc_stop_pending = 0;
		sigaddset_k_atomic(&t->signals.pending, SIGKILL);
	}
	/* A trace stop of the process asked this thread to join it before
	 * the claim: that stop ends with the threads being killed, and the
	 * exec reports a stop of its own.  Left set, the mark would park this
	 * thread silently on its way out of the exec, with nothing left to
	 * release it.  No new mark comes while the exec runs
	 * (task_ptrace_group_stop_siblings). */
	if (cur->ptrace_group_stop == PTRACE_GSTOP_SILENT)
		cur->ptrace_group_stop = 0;
	/* A group stop on its way when the exec began loses every thread but
	 * this one: the share this thread owes is all that is left of it, and
	 * it pays it on its return to user mode, in the new image.  One it
	 * does not owe ends here -- left waiting for threads that are being
	 * killed, it would never complete, and a thread created after the
	 * exec would be born stopped by it. */
	if (ldr->jc_gstop_signo && !ldr->jc_gstop_done) {
		if (cur->jc_stop_pending &&
		    cur->jc_stop_pending == ldr->jc_gstop_seq) {
			ldr->jc_gstop_left = 1;
		} else {
			uint32_t seq = ldr->jc_gstop_seq + 1;

			ldr->jc_gstop_seq = seq ? seq : 1;
			ldr->jc_gstop_signo = 0;
			ldr->jc_gstop_left = 0;
			cur->jc_stop_pending = 0;
		}
	}
	spin_unlock_irqrestore(&g_task_list_lock, fl);

	dethread_kick(cur);

	for (;;) {
		spin_lock_irqsave(&g_task_list_lock, &fl);
		if (sigismember_k(&cur->signals.pending, SIGKILL) ||
		    ldr->group_exiting || ldr->group_fatal_sig)
			break;
		if (cur->thread_group_next == cur &&
		    __atomic_load_n(&ldr->group_exit_inflight,
				    __ATOMIC_SEQ_CST) == 0)
			break;
		/* An old leader that exited from interrupt context has its
		 * descriptor close still to do, and as nobody's thread and
		 * nobody's finished child nothing would ever do it.  The
		 * other threads are reaped like any dead thread. */
		if (ldr != cur && ldr->exit_parked &&
		    ldr->fds_pending_close) {
			spin_unlock_irqrestore(&g_task_list_lock, fl);
			task_finish_deferred_close(ldr);
			continue;
		}
		cur->wait_channel = (void *)&ldr->group_exit_inflight;
		cur->wakeup_tick = 0;
		task_set_blocked(cur);
		spin_unlock_irqrestore(&g_task_list_lock, fl);
		sched_schedule();
		cur->wait_channel = NULL;
	}

	if (sigismember_k(&cur->signals.pending, SIGKILL) ||
	    ldr->group_exiting || ldr->group_fatal_sig) {
		/* Aborted: the process ends instead, with the signal that
		 * ended it. */
		fsig = ldr->group_fatal_sig ? ldr->group_fatal_sig : SIGKILL;
		group_exit_start_locked(ldr, 128 + fsig, fsig);
		__atomic_store_n(&ldr->group_exec_task, NULL, __ATOMIC_SEQ_CST);
		/* The old leader is the process's leader again, whose death
		 * its parent is told of. */
		if (ldr != cur)
			__atomic_store_n(&ldr->dethread_victim, false,
					 __ATOMIC_SEQ_CST);
		sigaddset_k_atomic(&cur->signals.pending, SIGKILL);
		spin_unlock_irqrestore(&g_task_list_lock, fl);
		/* init's leader killed for an exec that did not happen: PID 1
		 * is ending, which the check in sched_mark_task_exited() let
		 * pass for the exec's sake. */
		if (ldr != cur && ldr == g_init_task && ldr->has_exited)
			panic("init (PID 1) terminated by signal %d - system halted",
			      fsig);
		/* Its tracer, if its death went unreported for the exec. */
		if (ldr != cur &&
		    __atomic_exchange_n(&ldr->dethread_unreported, false,
					__ATOMIC_SEQ_CST))
			task_ptrace_notify_tracer_of_exit(ldr);
		return -EINTR;
	}

	if (ldr == cur) {
		/* (The killed threads' processor time is already the
		 * process's: folded in as each left the ring.) */
		__atomic_store_n(&ldr->group_exec_task, NULL, __ATOMIC_SEQ_CST);
		spin_unlock_irqrestore(&g_task_list_lock, fl);
	} else {
		spin_unlock_irqrestore(&g_task_list_lock, fl);
		/* The robust futexes it holds name it by the thread id it is
		 * about to give up: released first, under that id. */
		exit_robust_list(cur);
		cur->robust_list = NULL;
		dethread_take_leader(cur, ldr);
	}

single:
	/* A robust futex held by the old image is held by nothing now, and
	 * the list lived in memory that is about to go. */
	exit_robust_list(cur);
	cur->robust_list = NULL;
	cur->robust_list_len = 0;
	return 0;
}

/* Wake every thread of `proc`'s process that is parked in waitpid().
 *
 * The park is `wait_channel == self` (see sys_waitpid), so each thread is its
 * own channel and there is no one object to wake through.  The ring is
 * collected under the task-list lock and the wakes are issued outside both
 * locks: sched_wake_task() takes runqueue locks, and its claim CAS makes a
 * redundant wake a no-op. */
#define WAIT_WAKE_MAX 64
void sched_wake_wait_sleepers(task_t *proc)
{
	task_t *leader;
	task_t *cand[WAIT_WAKE_MAX];
	int n = 0;
	uint64_t flags;

	if (!task_ptr_ok(proc))
		return;
	leader = proc->group_leader ? proc->group_leader : proc;
	if (!task_ptr_ok(leader))
		return;

	/* Every thread of the process, found by its leader on the task list
	 * rather than around the ring: a leader that has exited is out of the
	 * ring while its threads live on (and wait for children), and the ring
	 * is entered from the leader.  Only threads that are asleep in a wait
	 * are taken -- the check is repeated under g_wait_lock below, where
	 * the sleeper decided to sleep -- so the batch holds the waiters, not
	 * the whole process. */
	/* The state is read under g_wait_lock as well -- the lock the waiter
	 * rescans its children and goes to sleep under (sys_waitpid).  Read
	 * under the task-list lock alone, a waiter that had rescanned before
	 * the child finished but not yet published its sleep was passed over,
	 * and slept on with nothing left to wake it.  g_wait_lock nests inside
	 * g_task_list_lock, as in dethread_take_leader(); the pin below takes
	 * g_dead_thread_lock inside it, which nothing holds when it takes
	 * g_wait_lock. */
	uint64_t wl;

	spin_lock_irqsave(&g_task_list_lock, &flags);
	spin_lock_irqsave(&g_wait_lock, &wl);
	for (task_t *t = g_task_list_head; t && n < WAIT_WAKE_MAX;
	     t = t->next) {
		if (t != leader && t->group_leader != leader)
			continue;
		if (t->state != TASK_BLOCKED || t->wait_channel != t)
			continue;
		/* Pinned during the walk for the same reason the kill path
		 * pins: every dereference below happens with the task-list
		 * lock dropped, and a thread reaped in that window would be
		 * read out of a page-poisoned task_t. */
		if (sched_task_pin(t))
			cand[n++] = t;
	}
	spin_unlock_irqrestore(&g_wait_lock, wl);
	spin_unlock_irqrestore(&g_task_list_lock, flags);

	for (int i = 0; i < n; i++) {
		int wake;
		uint64_t wflags;

		spin_lock_irqsave(&g_wait_lock, &wflags);
		wake = (cand[i]->state == TASK_BLOCKED &&
			cand[i]->wait_channel == cand[i]);
		spin_unlock_irqrestore(&g_wait_lock, wflags);

		if (wake)
			sched_wake_task(cand[i]);
		sched_task_unpin(cand[i]);
	}
}

/* ---- Tracing (ptrace) ------------------------------------------------------
 *
 * A tracee stores its tracer as (pid, incarnation) rather than as a pointer;
 * see the fields in struct task.  Everything below resolves that pair afresh,
 * which is what keeps a tracer that exited from being followed into freed
 * memory -- and this is followed from the signal paths, where a fault cannot
 * be recovered from. */

task_t *task_tracer_locked(task_t *t)
{
	if (!t || t->tracer_pid == 0)
		return NULL;

	task_t *tracer = sched_find_task_by_id_locked((uint32_t)t->tracer_pid);

	/* The pid resolving is not enough: it names a slot, and the task in it
	 * may be a different one from the tracer that attached.  The
	 * incarnation is what tells those apart. */
	if (!tracer || tracer->incarnation != t->tracer_incarnation ||
	    tracer->has_exited) {
		/* Tracer is gone.  Drop the link so the tracee stops being
		 * treated as traced -- otherwise it would keep stopping for a
		 * tracer that will never collect the event, which is a hang
		 * with no way out. */
		t->tracer_pid = 0;
		t->tracer_incarnation = 0;
		return NULL;
	}
	return tracer;
}

bool task_traced_by_unprivileged(task_t *t)
{
	uint64_t flags;
	bool unpriv = false;

	if (!t || t->tracer_pid == 0)
		return false;

	spin_lock_irqsave(&g_task_list_lock, &flags);
	{
		task_t *tracer = task_tracer_locked(t);
		/* Privilege is the TRACER's, not the tracee's: the question is
		 * whose hands the new identity would end up in. */
		if (tracer && tracer->cred.euid != 0)
			unpriv = true;
	}
	spin_unlock_irqrestore(&g_task_list_lock, flags);

	return unpriv;
}

/*
 * Park `t' in a signal-delivery-stop and return what the tracer decided.
 *
 * This is the hinge a debugger hangs on.  A signal that a traced process is
 * about to act on stops it first and tells the tracer, which then chooses: pass
 * the signal through, replace it with another, or drop it.  Without this step a
 * SIGSEGV runs its default action and the process is gone before the debugger
 * hears anything -- which is exactly what a debugger exists to prevent.
 *
 * SIGKILL is excluded because it cannot be stopped for, held, or refused by
 * anything, a tracer included; that is what makes it the signal of last resort.
 *
 * The caller is parked here, so this belongs only where sleeping is allowed.
 */
/*
 * Stop every OTHER thread of this task's process.
 *
 * A debugger stops a process, not a thread.  Leaving the siblings running
 * means `continue' restarts one thread while the others never stopped, a
 * backtrace of a sibling reads a stack that is moving under it, and a
 * watchpoint armed on one thread's behalf trips on another's write with no
 * stop to report it against.  Every other system stops the whole process here;
 * some do it in the kernel and some in the debugger, and doing it in the
 * kernel is both simpler and race-free.
 *
 * A sibling ASLEEP in the kernel is stopped where it sleeps: it is off its
 * processor (or committed to leaving it), its registers are in the frame it
 * entered the kernel with, and the claim that turns its sleep into a stop is
 * the same compare-and-swap a waker uses, so the two cannot both win.  Its
 * wait re-checks its condition when the stop ends, as after any wake.
 *
 * A sibling that is RUNNING, or runnable, is not touched: it is marked and
 * stops itself, in its own context -- at its next return to user mode
 * (task_ptrace_group_park), or, if it goes to sleep in the kernel first, at
 * that sleep (task_ptrace_group_park_sleeping).  A running one is interrupted
 * so that it gets there now.  Marking it stopped in place instead let it run
 * on until its next switch with every observer believing it stopped: it
 * could finish its syscall under a tracer reading its registers, or go to
 * sleep and have the stop overwritten by its own blocked state -- and a later
 * wake then ran it in the middle of the "stopped" process.
 *
 * Only the thread that hit the event carries a stop signal, so waitpid reports
 * the stop once rather than once per thread.
 */
/* May a trace stop freeze this sleeping task where it sleeps?  Not while it
 * holds a sleeping lock -- an mmap_lock, a filesystem lock, the disk I/O
 * lock: it would keep it for as long as the stop lasts, and a tracer reading
 * the binary, /proc or the tracee's memory waits on that lock while the
 * tracee waits on the tracer.  Such a sleep is the uninterruptible kind; the
 * task stops at its next return to user instead, once it has let go. */
static inline int ptrace_may_freeze(const task_t *t)
{
	return !t->mm_rdepth && !t->fs_held && !t->sleep_locks_held;
}

/* Is the process of `t' in the middle of an exec that kills its other
 * threads?  No trace stop may freeze a thread of it meanwhile: the thread
 * that execs waits for the others to die, and a victim's stop would park
 * it with nothing left to release it once that victim is gone. */
static inline int ptrace_exec_dethreading(const task_t *t)
{
	const task_t *l = t->group_leader ? t->group_leader : t;

	return __atomic_load_n(&l->group_exec_task, __ATOMIC_SEQ_CST) != NULL;
}

/* Is the process tracing `t' its own parent (PTRACE_TRACEME, or a parent
 * that attached)?  Tracers are recorded by their process -- the group
 * leader's id. */
static inline int ptrace_tracer_is_parent(const task_t *t)
{
	const task_t *p = t->parent;

	if (!p)
		return 0;
	if (p->group_leader)
		p = p->group_leader;
	return t->tracer_pid != 0 && (int)p->id == t->tracer_pid;
}

/* sched_do_signal_stop: does this job-control stop become a trace stop? */
static inline int current_traced_stop_allowed(task_t *t)
{
	return t->tracer_pid != 0 && !t->ptrace_exiting &&
	       !signal_is_pending(t, SIGCONT);
}

/* Tell the tracer of a recorded trace stop of `t'.  CLD_TRAPPED is what
 * distinguishes it from the job-control stop a shell would see.  No locks
 * held. */
static void ptrace_notify_tracer(task_t *tracer, task_t *t, int signo)
{
	siginfo_t ci;

	mm_memset(&ci, 0, sizeof(ci));
	ci.si_signo = SIGCHLD;
	ci.si_code = CLD_TRAPPED;
	ci.si_pid = t->id;
	ci.si_status = signo;
	/* To the tracer's PROCESS, for any of its threads to take. */
	signal_send_process(tracer, SIGCHLD, &ci);
	sched_wake_wait_sleepers(tracer);
}

/* A sibling stopped where it is joins the trace stop.  Silently, with no
 * event and no siginfo -- unless it owes a SIGSTOP report (attach or kill
 * while it was running): then this stop IS that report, recorded here, and
 * the tracer is returned for the caller to tell once the lock is dropped.
 * Caller holds g_task_list_lock and has set TASK_STOPPED. */
static task_t *ptrace_group_join_locked(task_t *w)
{
	task_t *tracer = NULL;

	w->ptrace_stopped = 1;
	w->ptrace_event = 0;
	w->ptrace_msg = 0;
	w->ptrace_stop_is_group = 0;
	if (w->ptrace_group_stop == PTRACE_GSTOP_SIGSTOP &&
	    (tracer = task_tracer_locked(w)) != NULL) {
		w->ptrace_stop_signo = SIGSTOP;
		mm_memcpy(&w->ptrace_siginfo, &w->ptrace_owed_siginfo,
			  sizeof(w->ptrace_siginfo));
		w->ptrace_stop_has_siginfo = 1;
		tracer->ptrace_notify_seq++;
	} else {
		w->ptrace_stop_signo = 0;
		w->ptrace_stop_has_siginfo = 0;
	}
	w->ptrace_group_stop = 0;
	return tracer;
}

void task_ptrace_group_stop_siblings(task_t *t)
{
	task_t *leader;
	task_t *w, *start;
	int guard = 0;

	if (!t || t->tracer_pid == 0)
		return;

	/* A thread that is being killed does not stop, so nor does its
	 * process for it. */
	if (signal_is_pending(t, SIGKILL))
		return;

	leader = t->group_leader ? t->group_leader : t;
	if (!task_ptr_ok(leader))
		return;

	/* Under the task-list lock, like every other change to the trace
	 * state: a register request, a resume and a thread parking itself all
	 * decide under it, so each sees a sibling either before or after this,
	 * never half-way. */
	uint64_t flags;
	task_t *notify = NULL, *notify_t = NULL;

	spin_lock_irqsave(&g_task_list_lock, &flags);
	/* Nobody is frozen while an exec kills the other threads: the thread
	 * that execs sleeps until they are gone, and frozen in that sleep it
	 * would stay so once the stop's own thread has died -- no event of
	 * its own to report, and no thread left for a resume to name.  The
	 * claim of the exec is made under this lock, so the stop either
	 * comes first (and the exec'ing thread, not yet asleep for the exec,
	 * drops its mark at the claim) or sees it here. */
	if (leader->group_exec_task) {
		spin_unlock_irqrestore(&g_task_list_lock, flags);
		return;
	}
	/* Entered where the live threads are: through the thread standing in
	 * for a leader that has exited while the others run on. */
	w = thread_group_walk_start(leader);
	if (!w) {
		spin_unlock_irqrestore(&g_task_list_lock, flags);
		return;
	}
	start = w;
	do {
		/* One being killed is not stopped either: it is on its way
		 * out, and its SIGKILL would only end the stop again. */
		if (w != t && !w->has_exited && w->privilege != TASK_KERNEL &&
		    !w->ptrace_exiting && !w->ptrace_stopped &&
		    !signal_is_pending(w, SIGKILL)) {
			task_state_t asleep = TASK_BLOCKED;
			task_t *tr = NULL;
			/* The state is read ONCE and decided on.  A thread
			 * that is running changes it under us without any
			 * lock -- one spinning on sched_yield() flips READY
			 * and RUNNING a million times a second -- so testing
			 * "RUNNING or READY or BLOCKED" with three reads could
			 * see READY when it asked for RUNNING and RUNNING when
			 * it asked for READY, match none of them, and leave the
			 * thread neither stopped nor marked: running on in a
			 * process its tracer had been told was stopped, its
			 * registers "No such process". */
			task_state_t st =
				__atomic_load_n(&w->state, __ATOMIC_ACQUIRE);

			/* ptrace_stop_signo stays 0 throughout, unless the
			 * thread owes a SIGSTOP report: it has no event of its
			 * own, so waitpid reports the stop once, for the
			 * thread that caused it. */
			if (st == TASK_BLOCKED && ptrace_may_freeze(w) &&
			    __atomic_compare_exchange_n(&w->state, &asleep,
							TASK_STOPPED, false,
							__ATOMIC_ACQ_REL,
							__ATOMIC_ACQUIRE)) {
				/* Asleep in the kernel -- the thread blocked
				 * in futex_wait that never reaches user mode
				 * on its own: stopped where it sleeps. */
				tr = ptrace_group_join_locked(w);
			} else if (st == TASK_STOPPED) {
				/* Already stopped by job control: off its
				 * processor and going nowhere, so it joins
				 * the trace stop as it stands. */
				tr = ptrace_group_join_locked(w);
			} else if (st != TASK_ZOMBIE) {
				/* Running or runnable: it stops itself.  The
				 * mark is published, with a full barrier,
				 * BEFORE its state is looked at again: a
				 * thread going to sleep publishes its state
				 * and then reads the mark (sched_schedule), so
				 * one of the two sees the other -- either it
				 * parks itself, or the claim below finds it
				 * asleep.  Either way it is not left asleep
				 * with a mark it never read. */
				int none = 0;

				(void)__atomic_compare_exchange_n(
					&w->ptrace_group_stop, &none,
					PTRACE_GSTOP_SILENT, false,
					__ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
				asleep = TASK_BLOCKED;
				if (ptrace_may_freeze(w) &&
				    __atomic_compare_exchange_n(
					    &w->state, &asleep, TASK_STOPPED,
					    false, __ATOMIC_SEQ_CST,
					    __ATOMIC_SEQ_CST))
					tr = ptrace_group_join_locked(w);
				else if (w->on_cpu != this_cpu_id())
					/* Running, or about to: interrupt its
					 * processor so it gets to a park point
					 * now (harmless if it is not there). */
					smp_send_reschedule(w->on_cpu);
			}
			if (tr && !notify) {
				notify = tr;
				notify_t = w;
			}
		}
		w = w->thread_group_next;
		if (!task_ptr_ok(w) || ++guard > TASK_GROUP_KILL_MAX * 4) {
			WARN_ON_ONCE(1);
			break;
		}
	} while (w != start);
	spin_unlock_irqrestore(&g_task_list_lock, flags);

	/* A sibling that owed a SIGSTOP report made it by joining: tell the
	 * tracer (once -- its waitpid scans every tracee it has). */
	if (notify)
		ptrace_notify_tracer(notify, notify_t, SIGSTOP);
}


/*
 * Release every thread of this task's process from a trace stop.
 *
 * The counterpart of the above: a resume applies to the process.  Resuming
 * only the thread the debugger named would leave the rest parked with nothing
 * to release them -- they carry no event, so no waitpid reports them and no
 * PTRACE_CONT is ever aimed at them.
 */
void task_ptrace_group_resume(task_t *t)
{
	task_t *leader;
	task_t *w, *start;
	int guard = 0;

	if (!t)
		return;

	leader = t->group_leader ? t->group_leader : t;
	if (!task_ptr_ok(leader))
		return;

	/* The live threads, entered as the stop above enters them. */
	w = thread_group_walk_start(leader);
	if (!w)
		return;
	start = w;
	do {
		if (w != t && !w->has_exited) {
			/* The quiet mark ends with the stop; an owed SIGSTOP
			 * report is still owed. */
			if (w->ptrace_group_stop == PTRACE_GSTOP_SILENT)
				w->ptrace_group_stop = 0;
			if (w->ptrace_stopped && w->ptrace_stop_signo == 0) {
				/* Parked silently by the group stop, so it has
				 * no event of its own to collect: just let it
				 * go.  A sibling holding a real event keeps it
				 * -- the debugger has not been told yet. */
				w->ptrace_stopped = 0;
				if (sched_claim_wake(w, TASK_STOPPED)) {
					/* As any waker: the sleep a stop was
					 * claimed from is over. */
					sched_enqueue_ready(w);
				}
			}
		}
		w = w->thread_group_next;
		if (!task_ptr_ok(w) || ++guard > TASK_GROUP_KILL_MAX * 4) {
			WARN_ON_ONCE(1);
			break;
		}
	} while (w != start);
}

/*
 * Park here if this task's process is in a trace stop.
 *
 * Called on the way back to user mode, which is the only place a task can be
 * parked safely.  Silent: no event is recorded, so the debugger's waitpid
 * still reports exactly one stop for the process -- the one that caused it.
 */
/*
 * The other place a marked thread stops itself: on its way to sleep in the
 * kernel, before it reaches user mode -- the thread that was running a
 * syscall when its process stopped and then blocks in it.  Its sleep becomes
 * the stop, claimed from TASK_BLOCKED exactly as the group stop claims a
 * sibling that was already asleep, and its wait re-checks its condition when
 * the stop ends.  Called by sched_schedule() for the task going to sleep,
 * which then switches away from it as from any task that cannot run.  A
 * waker that claimed it first wins: it stays runnable and parks at its next
 * return to user instead.
 */
static int task_ptrace_stop_common(task_t *t, int signo, int event,
				   unsigned long msg, int other,
				   const siginfo_t *si);

void task_ptrace_group_park_sleeping(task_t *t)
{
	uint64_t flags;
	task_state_t asleep = TASK_BLOCKED;

	if (!t || !t->ptrace_group_stop || t->tracer_pid == 0 ||
	    t->privilege == TASK_KERNEL || t->has_exited || t->ptrace_exiting)
		return;

	/* An owed SIGSTOP is a REPORTED stop: recorded and announced to the
	 * tracer, claimed from this sleep. */
	if (t->ptrace_group_stop == PTRACE_GSTOP_SIGSTOP) {
		(void)task_ptrace_stop_common(t, SIGSTOP, 0, 0, 2, NULL);
		return;
	}

	/* Not while it holds a sleeping lock: see ptrace_may_freeze. */
	if (!ptrace_may_freeze(t))
		return;

	spin_lock_irqsave(&g_task_list_lock, &flags);
	/* Nor while it is being killed, or while an exec kills the other
	 * threads of its process (task_ptrace_group_stop_siblings): the stop
	 * it was asked to join is over for it. */
	if (t->ptrace_group_stop == PTRACE_GSTOP_SILENT &&
	    (signal_is_pending(t, SIGKILL) || ptrace_exec_dethreading(t))) {
		t->ptrace_group_stop = 0;
		spin_unlock_irqrestore(&g_task_list_lock, flags);
		return;
	}
	if (t->ptrace_group_stop == PTRACE_GSTOP_SILENT && t->tracer_pid != 0 &&
	    __atomic_compare_exchange_n(&t->state, &asleep, TASK_STOPPED, false,
					__ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
		t->ptrace_group_stop = 0;
		t->ptrace_stopped = 1;
		t->ptrace_stop_signo = 0;
		t->ptrace_stop_has_siginfo = 0;
		t->ptrace_stop_is_group = 0;
	}
	spin_unlock_irqrestore(&g_task_list_lock, flags);
}

void task_ptrace_group_park(task_t *t)
{
	uint64_t flags;

	if (!t || !t->ptrace_group_stop || t->tracer_pid == 0)
		return;

	/* Owed a SIGSTOP report (attach or kill while it ran): the stop the
	 * tracer is waiting for, taken here in its own context. */
	if (t->ptrace_group_stop == PTRACE_GSTOP_SIGSTOP) {
		task_ptrace_stop(t, SIGSTOP, 0, 0);
		return;
	}

	spin_lock_irqsave(&g_task_list_lock, &flags);
	if (t->ptrace_group_stop != PTRACE_GSTOP_SILENT || t->tracer_pid == 0) {
		spin_unlock_irqrestore(&g_task_list_lock, flags);
		return;
	}
	/* Being killed, or its process in an exec that kills the other
	 * threads: no longer part of the stop it was asked to join (see
	 * task_ptrace_group_park_sleeping). */
	if (signal_is_pending(t, SIGKILL) || ptrace_exec_dethreading(t)) {
		t->ptrace_group_stop = 0;
		spin_unlock_irqrestore(&g_task_list_lock, flags);
		return;
	}
	t->ptrace_group_stop = 0;
	t->ptrace_stopped = 1;
	t->ptrace_stop_signo = 0; /* nothing to report: not this thread's event */
	t->ptrace_stop_has_siginfo = 0;
	t->ptrace_stop_is_group = 0;
	if (t->on_rq)
		rq_remove(t);
	t->state = TASK_STOPPED;
	spin_unlock_irqrestore(&g_task_list_lock, flags);

	if (t == sched_current())
		sched_schedule();
}

int task_ptrace_signal_stop(task_t *t, int signo, const siginfo_t *info)
{
	if (!t || t->tracer_pid == 0 || signo <= 0)
		return signo;
	if (signo == SIGKILL)
		return signo;

	/* Already reported gone.  The tracer has dropped this thread; a stop
	 * now would be attributed to something it no longer has. */
	if (t->ptrace_exiting)
		return signo;

	/* A signal the tracer asked for itself goes straight through.
	 *
	 * This is the loop-breaker.  PTRACE_CONT's signal argument is sent as
	 * an ordinary signal -- the same path that worked before any of this
	 * existed -- so without this flag the tracee would arrive here holding
	 * the very signal its tracer just asked to deliver, stop to ask about
	 * it, be told to deliver it again, and never get anywhere. */
	/* Only the signal that was injected: another one reaching this point
	 * first still stops, and the mark waits for its own signal. */
	if (t->ptrace_signal_injected && t->ptrace_signal_injected == signo) {
		t->ptrace_signal_injected = 0;
		return signo;
	}

	/* Recorded with the stop, under its lock, so a tracer that reads it
	 * the moment it is told about the stop sees this signal's siginfo and
	 * not the previous one's. */
	siginfo_t local;
	const siginfo_t *si = info;

	if (!si) {
		mm_memset(&local, 0, sizeof(local));
		local.si_signo = signo;
		local.si_code = SI_KERNEL;
		si = &local;
	}

	/* The process stops, not just this thread. */
	task_ptrace_group_stop_siblings(t);

	t->ptrace_sig_delivery = 1;
	task_ptrace_stop_info(t, signo, 0, 0, si);
	t->ptrace_sig_delivery = 0;


	/* The signal that caused the stop is dropped.  A tracer that wanted it
	 * delivered said so with PTRACE_CONT's signal argument, and that
	 * arrives separately, queued afresh and marked as injected above --
	 * which is why nothing needs to be carried back out of the stop. */
	return 0;
}

/* The stop itself.  `other' is 0 for the caller stopping itself, 1 for
 * another task, 2 for the caller on its way to sleep (sched_schedule, which
 * switches away afterwards).  For 1 and 2 the task is only stopped where it is
 * if it is not running -- asleep, or already stopped -- and the claim on its
 * state is the same compare-and-swap a waker uses.  Returns 0 when it was not
 * stopped (untraced, or a task that is running or runnable and has to stop
 * itself). */
static int task_ptrace_stop_common(task_t *t, int signo, int event,
				   unsigned long msg, int other,
				   const siginfo_t *si);

/* The siginfo a stop without one of its own reports, from the tracee
 * itself: SIGTRAP, with the event in si_code the way waitpid() carries it
 * in the status (signo | event << 8) -- except a syscall stop, which is
 * plain SIGTRAP: the event it is reported with is this system's own, and
 * si_code is not where a debugger looks for it. */
static void ptrace_event_siginfo(task_t *t, int signo, int event)
{
	mm_memset(&t->ptrace_siginfo, 0, sizeof(t->ptrace_siginfo));
	t->ptrace_siginfo.si_signo = SIGTRAP;
	if (event == PTRACE_EVENT_SYSCALL_ENTRY ||
	    event == PTRACE_EVENT_SYSCALL_EXIT)
		t->ptrace_siginfo.si_code = SIGTRAP;
	else
		t->ptrace_siginfo.si_code = signo | (event << 8);
	t->ptrace_siginfo.si_pid = t->id;
	t->ptrace_siginfo.si_uid = t->cred.uid;
}

void task_ptrace_stop(task_t *t, int signo, int event, unsigned long msg)
{
	(void)task_ptrace_stop_common(t, signo, event, msg, 0, NULL);
}

/* As task_ptrace_stop, reporting `si' for PTRACE_GETSIGINFO --
 * PTRACE_STOP_NO_SIGINFO for a stop that has none (a group stop). */
void task_ptrace_stop_info(task_t *t, int signo, int event, unsigned long msg,
			   const siginfo_t *si)
{
	(void)task_ptrace_stop_common(t, signo, event, msg, 0, si);
}

/* Stop ANOTHER task for its tracer, if it can be stopped where it is: one
 * asleep in the kernel, or already stopped.  Returns 0 -- and changes
 * nothing -- for one that is running or runnable. */
int task_ptrace_stop_other(task_t *t, int signo)
{
	return task_ptrace_stop_common(t, signo, 0, 0, 1, NULL);
}

static int task_ptrace_stop_common(task_t *t, int signo, int event,
				   unsigned long msg, int other,
				   const siginfo_t *si)
{
	int kept = 0;

	uint64_t flags;
	task_t *tracer_proc = NULL;

	if (!t)
		return 0;

	/* Once the exit event has been reported this task is on its way out and
	 * has nothing left to stop for -- see ptrace_exiting in struct task.
	 * The exit event itself is what sets the flag, so it is the one event
	 * allowed through. */
	if (t->ptrace_exiting && event != PTRACE_EVENT_EXIT)
		return 0;

	/* Interrupts stay off from before the park until the tracer has been
	 * woken.  The park below runs under the task-list lock, but the
	 * notifications after it -- the SIGCHLD, the wake -- cannot: they take
	 * that same lock themselves.  With interrupts on in between, the timer
	 * could land there, and preemption treats a task already marked
	 * TASK_STOPPED as voluntarily parked: it is switched away and the rest
	 * of this function simply never runs.  The event was recorded, but the
	 * wake was not sent -- so a tracer already asleep in waitpid() slept
	 * for ever next to a perfectly reapable stop.  (Observed exactly
	 * there: the stopped tracee's preempt frame pointed at the wake call.)
	 *
	 * Everything inside the window is spinlock-only and short.  The
	 * restore comes before the yield at the bottom, where a preemption is
	 * harmless: by then the stop is recorded AND announced, so the tracer
	 * reaps it and the resume finds TASK_STOPPED, whichever path parks the
	 * task first. */
	uint64_t irqf = local_irq_save();

	spin_lock_irqsave(&g_task_list_lock, &flags);
	{
		task_t *tracer = task_tracer_locked(t);
		task_state_t asleep = TASK_BLOCKED;
		/* This stop pays an owed SIGSTOP report. */
		int owed = t->ptrace_group_stop == PTRACE_GSTOP_SIGSTOP &&
			   signo == SIGSTOP && event == 0;

		/* Modes 1 and 2 take an owed SIGSTOP and nothing else, and
		 * only once: decided here, under the lock every other payer
		 * takes, so two of them cannot both record it.  A task is
		 * stopped this way only if it is not running -- claimed from a
		 * sleep it may be frozen in (mode 2: its own, which it must
		 * win), or already stopped by job control (mode 1).  One that
		 * is in a trace stop already keeps the SIGSTOP owed: it is
		 * reported when that stop ends, as a queued signal would be.
		 * Anything else stops itself (see the callers). */
		if (tracer && other) {
			if (!owed) {
				tracer = NULL;
			} else if (t->ptrace_stopped) {
				tracer = NULL;
				kept = 1;
			} else if (!ptrace_may_freeze(t)) {
				tracer = NULL;
			} else if ((other == 2 || t->state != TASK_STOPPED) &&
				   !__atomic_compare_exchange_n(
					   &t->state, &asleep, TASK_STOPPED,
					   false, __ATOMIC_ACQ_REL,
					   __ATOMIC_ACQUIRE)) {
				tracer = NULL;
			}
		}
		if (tracer) {
			/* Recorded before the task is parked so a tracer that
			 * is deciding whether to sleep right now either sees
			 * the event and stays awake, or is already asleep and
			 * gets the wake below -- the same ordering the exit and
			 * job-control notifications rely on, and for the same
			 * reason: neither has anything to fall back on if the
			 * wake is lost. */
			t->ptrace_stop_signo = signo;
			t->ptrace_event = event;
			t->ptrace_msg = msg;
			t->ptrace_stopped = 1;

			/* A job-control stop of a traced task (the caller
			 * passes no siginfo for those, and nothing else does). */
			t->ptrace_stop_is_group =
				!owed && si == PTRACE_STOP_NO_SIGINFO;

			/* What PTRACE_GETSIGINFO reports for this stop. */
			if (owed) {
				mm_memcpy(&t->ptrace_siginfo,
					  &t->ptrace_owed_siginfo,
					  sizeof(t->ptrace_siginfo));
				t->ptrace_stop_has_siginfo = 1;
			} else if (si == PTRACE_STOP_NO_SIGINFO) {
				t->ptrace_stop_has_siginfo = 0;
			} else if (si) {
				mm_memcpy(&t->ptrace_siginfo, si,
					  sizeof(t->ptrace_siginfo));
				t->ptrace_stop_has_siginfo = 1;
			} else {
				ptrace_event_siginfo(t, signo, event);
				t->ptrace_stop_has_siginfo = 1;
			}

			/* A thread asked to stop with its process that stops
			 * for an event of its own first has done what was
			 * asked: left set, the mark said it was still on its
			 * way, and every request on it waited for a park that
			 * had already happened.  An owed SIGSTOP report is
			 * different: only the stop that pays it clears it --
			 * the tracer that attached is waiting for exactly that
			 * one, and gets it after this stop, as a queued signal
			 * would be reported after the event that came first. */
			if (owed || t->ptrace_group_stop == PTRACE_GSTOP_SILENT)
				t->ptrace_group_stop = 0;

			/* Parked HERE, in the same breath as the event that
			 * announces it, and not after the tracer has been told.
			 *
			 * A resume takes this lock, clears ptrace_stopped, and
			 * then wakes the tracee with a claim that has to see
			 * TASK_STOPPED to do anything.  Announcing the stop
			 * before entering it let the tracer win that race: it
			 * reaped the event and issued PTRACE_CONT while this
			 * task was still RUNNING, the claim found the wrong
			 * state and enqueued nothing, and this task then parked
			 * itself with ptrace_stopped already cleared -- no
			 * trace event left for waitpid to report, no
			 * job-control event either, and nothing anywhere that
			 * would ever wake it.  A stopped tracee and a tracer
			 * blocked in waitpid for ever: the hang after
			 * PTRACE_SINGLESTEP, whose next act is the PTRACE_CONT
			 * that arrives fastest.
			 *
			 * With both under one lock the two orders are the only
			 * two possible: the resume gets here first and finds
			 * ptrace_stopped clear, so it reports ESRCH rather than
			 * losing a wake; or the stop lands first and every
			 * observer of ptrace_stopped also sees TASK_STOPPED.
			 * task_ptrace_group_park() parks under this lock for
			 * the same reason. */
			if (t->on_rq)
				rq_remove(t);
			t->state = TASK_STOPPED;

			/* Bumped before the wake below, so a tracer that is
			 * deciding whether to sleep sees that something
			 * happened even if it has not marked itself blocked
			 * yet.  See ptrace_notify_seq in struct task. */
			tracer->ptrace_notify_seq++;
			tracer_proc = tracer;
		}
	}
	spin_unlock_irqrestore(&g_task_list_lock, flags);

	if (!tracer_proc) {
		/* Untraced, or the tracer vanished between the caller's check
		 * and here, or a task that is running, or nothing owed.
		 * Nothing stopped -- unless it was in a trace stop already. */
		local_irq_restore(irqf);
		return kept;
	}

	/* Every trace stop stops the process, not just this thread -- a
	 * breakpoint, a completed step and an exec event all mean "the program
	 * has stopped" to a debugger.  Harmless when called twice: the mark is
	 * only set on siblings that are still running. */
	task_ptrace_group_stop_siblings(t);


	/* Tell the tracer. */
	ptrace_notify_tracer(tracer_proc, t, signo);

	/* Announced -- from here a preemption parks the task no worse than the
	 * yield below would. */
	local_irq_restore(irqf);

	/* Already marked TASK_STOPPED above -- the same state job control uses,
	 * because a tracee that is stopped is stopped regardless of who stopped
	 * it, and ptrace_stopped is what says which kind of event it is, so a
	 * tracer and a shell cannot consume each other's.  All that is left is
	 * to give up the CPU; a resume that arrived while the notifications
	 * above were running has already claimed this task and put it back on a
	 * run queue, so it simply gets picked up again. */
	if (other != 2 && t == sched_current())
		sched_schedule();
	return 1;
}

void task_ptrace_detach(task_t *t)
{
	bool resume = false;
	bool owed = false;

	if (!t)
		return;

	uint64_t flags;
	spin_lock_irqsave(&g_task_list_lock, &flags);
	{
		t->tracer_pid = 0;
		t->tracer_incarnation = 0;
		t->ptrace_options = 0;
		t->ptrace_syscall_trace = 0;
		t->ptrace_in_syscall = 0;
		t->ptrace_event = 0;
		t->ptrace_msg = 0;
		/* A stop asked of it by a group stop that it never reached is
		 * void with the tracer gone; left set, a later attach would
		 * park it silently in place of the stop that attach reports.
		 * The same for a signal the tracer injected. */
		/* An owed SIGSTOP report stood for a SIGSTOP that was sent;
		 * with nobody left to report it to it is that signal again --
		 * an attach's stop not yet taken stays pending past a detach,
		 * as it does on every system with this interface. */
		owed = t->ptrace_group_stop == PTRACE_GSTOP_SIGSTOP;
		t->ptrace_group_stop = 0;
		t->ptrace_signal_injected = 0;
		if (t->ptrace_stopped) {
			t->ptrace_stopped = 0;
			t->ptrace_stop_signo = 0;
			resume = true;
		}
	}
	spin_unlock_irqrestore(&g_task_list_lock, flags);

	/* A tracee parked in a trace stop has nobody left to resume it, so
	 * detaching has to.  Leaving it stopped would be a process that can
	 * never run again and that no shell knows to continue. */
	if (resume && sched_claim_wake(t, TASK_STOPPED))
		sched_enqueue_ready(t);
	if (owed)
		sched_signal_task(t, SIGSTOP); /* untraced now: job control */

	/* And the REST of its process, unconditionally.
	 *
	 * Every trace stop stops the whole thread group, and the siblings are
	 * parked silently -- no event, no stop signal -- so the only thing that
	 * ever releases them is a resume aimed at the group.  A detach that
	 * released just the thread it named left the others in TASK_STOPPED
	 * with the tracer gone: threads that can never run again, in a process
	 * that looks alive.  Seen directly in `ps' as a detached process with
	 * one thread S and the next T.
	 *
	 * Done whether or not THIS thread was the one parked, because it is the
	 * group's state that matters and the caller may have detached from any
	 * member of it. */
	/* Under the task-list lock, like the resume a PTRACE_CONT does
	 * (ptrace_resume): a sibling parking itself decides under it, so it
	 * either is parked already and is released here, or sees its mark
	 * cleared and never parks -- not marked, missed, then parked. */
	{
		uint64_t gflags;

		spin_lock_irqsave(&g_task_list_lock, &gflags);
		task_ptrace_group_resume(t);
		spin_unlock_irqrestore(&g_task_list_lock, gflags);
	}
}

/*
 * Tell a tracer that one of its tracees has died.
 *
 * The parent of a dying task is told by sched_notify_parent_of_exit(); a
 * tracer that ATTACHED is not the parent, and nothing told it anything.  So a
 * debugger waiting on a process it attached to slept through that process
 * exiting: the event it was waiting for had happened, the task was a zombie
 * on the list, and the wake went to somebody else.
 *
 * Skipped when the tracer IS the parent -- that is the fork+TRACEME case, and
 * the parent notification already covers it; doing both would wake it twice
 * for one death.
 */
static void task_ptrace_notify_tracer_of_exit(task_t *t)
{
	uint64_t flags;
	task_t *tracer_proc = NULL;

	if (!t || t->tracer_pid == 0)
		return;

	spin_lock_irqsave(&g_task_list_lock, &flags);
	{
		task_t *tracer = task_tracer_locked(t);

		if (tracer && tracer != t->parent) {
			/* Bumped before the wake, exactly as a trace stop does
			 * it and for the same reason: a tracer that has not yet
			 * marked itself BLOCKED must still see that something
			 * happened when it decides whether to sleep. */
			tracer->ptrace_notify_seq++;
			tracer_proc = tracer;
		}
	}
	spin_unlock_irqrestore(&g_task_list_lock, flags);

	if (!tracer_proc)
		return;

	{
		siginfo_t ci;

		mm_memset(&ci, 0, sizeof(ci));
		int tsig, tcode;

		task_exit_status(t, &tsig, &tcode);
		ci.si_signo = SIGCHLD;
		ci.si_code = tsig != 0 ? CLD_KILLED : CLD_EXITED;
		ci.si_pid = t->id;
		ci.si_status = tsig != 0 ? tsig : tcode;
		signal_send_process(tracer_proc, SIGCHLD, &ci);
	}
	sched_wake_wait_sleepers(tracer_proc);
}

/* Does `tracer' have any tracee matching the selector?  A pure question: it
 * consumes nothing.  waitpid needs it to tell "nothing ready yet" (sleep) from
 * "nothing to wait for" (ECHILD), and answering that by attempting a reap
 * would throw away the very event it was asking about. */
static int task_tracee_matches(task_t *tracer, task_t *t, int64_t pid_sel)
{
	if (t->tracer_pid != (int)tracer->id ||
	    t->tracer_incarnation != tracer->incarnation)
		return 0;

	/* Same pid selector waitpid() applies to children. */
	return wait_sel_matches(pid_sel, (uint32_t)t->id, t->pgid,
				tracer->pgid) ? 1 : 0;
}

int task_has_tracees(task_t *tracer, int64_t pid_sel)
{
	uint64_t flags;
	int found = 0;

	if (!tracer)
		return 0;

	spin_lock_irqsave(&g_task_list_lock, &flags);
	for (task_t *t = g_task_list_head; t; t = t->next) {
		if (task_tracee_matches(tracer, t, pid_sel)) {
			found = 1;
			break;
		}
	}
	spin_unlock_irqrestore(&g_task_list_lock, flags);

	return found;
}

int task_reap_trace_stop(task_t *tracer, int64_t pid_sel, int *status)
{
	uint64_t flags;
	int found_pid = 0;

	if (!tracer)
		return 0;

	/* The whole job is done under the lock and only plain values come back
	 * out.  Returning the task_t instead would hand the caller a pointer
	 * whose target can be reaped before it is read -- the same trap
	 * sched_find_task_by_id() sets, and there is no reason to set it
	 * again here. */
	spin_lock_irqsave(&g_task_list_lock, &flags);
	for (task_t *t = g_task_list_head; t; t = t->next) {
		if (!task_tracee_matches(tracer, t, pid_sel))
			continue;

		/* A tracee that has DIED, and is not this tracer's child.
		 *
		 * A debugger that ATTACHED is not the parent of what it traces,
		 * so nothing on the child list ever describes it: the tracee
		 * ran to completion and the tracer sat in waitpid for an event
		 * that could not arrive, with no prompt, for ever.  Reported
		 * here, in the conventional encoding, because this scan is the
		 * only one that knows about tracees at all.
		 *
		 * NOT reaped -- the zombie belongs to the real parent and only
		 * it may collect the status.  The trace link is dropped instead
		 * so the death is reported exactly once and the tracer then
		 * gets the honest ECHILD.
		 *
		 * A traced CHILD is skipped: the child-list scan owns that one
		 * and actually reaps it, and reporting it from both places
		 * would leave a zombie nobody collects. */
		if (t->has_exited) {
			if (t->parent == tracer)
				continue;
			/* A leader killed by an exec in one of its threads is
			 * not a death to report: that thread goes on as the
			 * process, under the same pid. */
			if (t->dethread_victim && t->group_leader == t)
				continue;
			if (status) {
				int tsig, tcode;

				task_exit_status(t, &tsig, &tcode);
				if (tsig != 0)
					*status = tsig & 0x7F;
				else
					*status = (tcode & 0xFF) << 8;
			}
			t->tracer_pid = 0;
			t->tracer_incarnation = 0;
			found_pid = (int)t->id;
			break;
		}

		if (!t->ptrace_stopped || t->ptrace_stop_signo == 0)
			continue;

		/* Conventional stopped encoding, with the event code in the
		 * high bits so a tracer can tell a plain signal-delivery stop
		 * from an exec/fork/exit event. */
		if (status)
			*status = ((t->ptrace_event & 0xFF) << 16) |
				  ((t->ptrace_stop_signo & 0xFF) << 8) | 0x7F;

		/* Cleared as it is collected, exactly like jc_stop_signo: the
		 * event has been reported once and must not be reported twice.
		 * ptrace_stopped stays set -- the tracee is still parked, and
		 * only a resume request clears that. */
		t->ptrace_stop_signo = 0;
		found_pid = (int)t->id;
		break;
	}
	spin_unlock_irqrestore(&g_task_list_lock, flags);

	return found_pid;
}

/* How `t' ended, as its parent and its tracer are told.  A process that ended
 * as a group -- exit_group(), or a fatal signal -- reports the group's status
 * through its leader, whichever thread took the signal or made the call: the
 * leader itself may have been killed by the group exit, or have left with
 * pthread_exit() long before. */
void task_exit_status(const task_t *t, int *term_sig, int *code)
{
	if (t->group_leader == t && t->group_exiting) {
		*term_sig = t->group_term_sig;
		*code = t->group_exit_code;
	} else {
		*term_sig = t->term_sig;
		*code = t->exit_code;
	}
}

task_t *sched_parent_process_pin(task_t *child, task_t **rep)
{
	task_t *parent, *pl, *r;
	uint64_t fl;

	*rep = NULL;
	if (!child)
		return NULL;
	spin_lock_irqsave(&g_task_list_lock, &fl);
	parent = child->parent;
	if (!parent || !task_ptr_ok(parent) || parent == &g_bootstrap_task) {
		spin_unlock_irqrestore(&g_task_list_lock, fl);
		return NULL;
	}
	/* Alive is the PROCESS being alive, not the task recorded as the
	 * parent: a leader that has exited while its threads run on keeps the
	 * process's children, and those threads wait for them and take the
	 * process's SIGCHLD.  The thread answering for the process is the
	 * leader, or the thread standing in for it once it has gone. */
	pl = parent->group_leader && task_ptr_ok(parent->group_leader) ?
		     parent->group_leader :
		     parent;
	r = sched_signal_process_target_locked(pl);
	if (pl->reaped || pl->condemned || pl->group_exiting ||
	    !task_ptr_ok(r) || r->has_exited || r->state == TASK_ZOMBIE ||
	    !sched_task_pin(parent)) {
		spin_unlock_irqrestore(&g_task_list_lock, fl);
		return NULL;
	}
	if (!sched_task_pin(r)) {
		spin_unlock_irqrestore(&g_task_list_lock, fl);
		sched_task_unpin(parent);
		return NULL;
	}
	spin_unlock_irqrestore(&g_task_list_lock, fl);
	*rep = r;
	return parent;
}

void sched_notify_parent_of_exit(task_t *task)
{
	task_t *parent, *prep;

	if (!task || task->exit_signal == 0)
		return;

	/* The parent process as long as any of its threads lives: its leader
	 * having exited is no reason to keep the news from the threads that
	 * wait for its children.  Pinned, with the thread that answers for
	 * the process (whose disposition table is the live one -- an exited
	 * leader has given its table up), for everything below. */
	parent = sched_parent_process_pin(task, &prep);
	if (!parent)
		return;

	/*
	 * A parent that IGNORES SIGCHLD gets no zombies.
	 *
	 * POSIX: with SIGCHLD set to SIG_IGN, or a handler carrying
	 * SA_NOCLDWAIT, a child's status is discarded and it is reaped as it
	 * exits.  Programs lean on this instead of writing a reaper -- ctwm
	 * does `signal(SIGCHLD, SIG_IGN)' and then launches everything from its
	 * root menu without ever calling wait().  Reparenting cannot help: the
	 * parent is alive and simply never asks.
	 */
	{
		/* The parent PROCESS's disposition, whichever table it is
		 * in.  (Only a process whose threads shared a table used to
		 * be looked at, so a single-threaded parent ignoring SIGCHLD
		 * was left with a zombie for every child.) */
		struct k_sigaction sa;

		task_sigaction_get(prep, SIGCHLD, &sa);
		if (sa.sa_handler == SIG_IGN ||
		    (sa.sa_flags & SA_NOCLDWAIT)) {
			/* Unlink first: waitpid() must not be able to find a
			 * task that is about to be freed.  Clearing exit_signal
			 * routes it to dead_thread_queue at the next switch,
			 * which is the only safe place to free it. */
			uint64_t wflags;

			spin_lock_irqsave(&g_wait_lock, &wflags);
			sched_remove_child_locked(parent, task);
			task->parent = &g_bootstrap_task;
			task->exit_signal = 0;
			spin_unlock_irqrestore(&g_wait_lock, wflags);

			/* A parent that ignores SIGCHLD *and* calls waitpid()
			 * anyway still has to be let go: POSIX says the wait
			 * blocks until every child is gone and then fails with
			 * ECHILD, and we have just taken away the last thing it
			 * could have been waiting for.  Leaving it asleep here
			 * hangs it forever — the reaping it is waiting for has
			 * already happened.  Any thread of it may be the one
			 * waiting, so this goes through the whole group. */
			sched_wake_wait_sleepers(parent);
			sched_task_unpin(prep);
			sched_task_unpin(parent);
			return;
		}
	}

	/* The SIGCHLD's description, made before anybody is woken: the wake can
	 * have a waitpid() on another processor reap `task' -- a leader whose
	 * last thread is telling its parent here is not running this path
	 * itself, so nothing keeps its task_t once it is reaped. */
	siginfo_t ci;
	int csig = task->exit_signal;

	mm_memset(&ci, 0, sizeof(ci));
	{
		int tsig, tcode;

		task_exit_status(task, &tsig, &tcode);
		ci.si_signo = csig;
		ci.si_pid = (int32_t)task->id;
		ci.si_uid = task->cred.uid;
		if (tsig != 0) {
			ci.si_code = CLD_KILLED;
			ci.si_status = tsig;
		} else {
			ci.si_code = CLD_EXITED;
			ci.si_status = tcode & 0xFF;
		}
	}

	/* Wake a parent parked in waitpid...
	 *
	 * Under g_wait_lock, so that a parent deciding to sleep at this exact
	 * moment either sees our has_exited (set before we got here) and stays
	 * awake, or is already marked BLOCKED when we look.  The wake goes
	 * outside the lock: sched_wake_task() enqueues, which takes runqueue
	 * locks, and the claim CAS inside it makes a redundant wake a no-op.
	 *
	 * EVERY thread of the parent process, not just the task recorded as our
	 * parent.  A wait belongs to the process: children hang off the group
	 * leader and sys_waitpid() lets any thread of the group reap them, so
	 * the sleeper is very often not the leader -- and waking only the
	 * leader left that thread parked with nothing to wake it, for good.
	 * Waking all of them is safe: a woken thread that finds no reportable
	 * child simply parks again. */
	sched_wake_wait_sleepers(parent);

	/* ...and signal one that instead polls and relies on a SIGCHLD handler.
	 * Both are needed; see the note at the other call site.  To the parent
	 * PROCESS, for any of its threads to take. */
	signal_send_process(parent, csig, &ci);
	sched_task_unpin(prep);
	sched_task_unpin(parent);
}

/* PR_SET_PDEATHSIG: the thread `dying' is exiting; every task it created
 * that asked for a signal on its creator's death gets it now.  Each such
 * task names its creator by id and incarnation (task_pdeath_fork()); the
 * mark is cleared as the task is collected, so it is signalled once.
 * Collected under the task-list lock and pinned, signalled after it is
 * dropped -- the signal path takes locks of its own.  Process context. */
static void task_pdeath_notify(task_t *dying)
{
	int more;

	might_sleep();
	do {
		task_t *batch[32];
		int sigs[32];
		int n = 0;
		uint64_t fl;

		more = 0;
		spin_lock_irqsave(&g_task_list_lock, &fl);
		for (task_t *t = g_task_list_head; t; t = t->next) {
			if (!t->pdeath_signal || t == dying ||
			    t->pdeath_creator_id != dying->id ||
			    t->pdeath_creator_inc != dying->incarnation ||
			    t->has_exited)
				continue;
			if (n == 32) {
				more = 1;
				break;
			}
			if (!sched_task_pin(t))
				continue;
			t->pdeath_creator_inc = 0;
			sigs[n] = t->pdeath_signal;
			batch[n++] = t;
		}
		spin_unlock_irqrestore(&g_task_list_lock, fl);
		for (int i = 0; i < n; i++) {
			sched_signal_task(batch[i], sigs[i]);
			sched_task_unpin(batch[i]);
		}
	} while (more);
}

void sched_mark_task_exited(task_t *task, int status)
{
	if (!task)
		return;

	// PID 1 must never die.  If /sbin/init exits, returns from main, or is
	// killed by a fatal fault, the system has lost its fundamental process
	// manager; halt loudly rather than continue.
	// (A leader killed by an exec in another of its threads is not init
	// ending: that thread carries PID 1 on, see dethread_take_leader().)
	if (g_init_task && task == g_init_task &&
	    !__atomic_load_n(&task->dethread_victim, __ATOMIC_SEQ_CST)) {
		panic("init (PID 1) terminated with status %d - system halted",
		      status);
	}

	// Atomic guard against concurrent calls from multiple CPUs.
	// Scenario: CPU 0 sends SIGKILL → sched_signal_task → sched_mark_task_exited.
	// Meanwhile CPU 1's timer fires → signal_deliver_irq dequeues the same SIGKILL
	// → sched_mark_task_exited.  Without an atomic guard, both CPUs enter the body,
	// close FDs twice → SLAB double-free.
	// Use atomic test-and-set on exit_lock (NOT has_exited) so that waitpid does
	// not see the task as "exited" until cleanup is fully complete.
	if (__sync_lock_test_and_set(&task->exit_lock, 1)) {
		return; // Another CPU already started exit processing
	}

	/* A stop asked of it (with its process, or an owed SIGSTOP report)
	 * will never be taken now: an exiting thread parks nowhere. */
	task->ptrace_group_stop = 0;

	/* A thread killed by an exec in another thread leaves as a thread
	 * that called _exit(0) would: that is how its death is reported to a
	 * tracer, and it is no signal death of the process -- which goes on
	 * in the new image.  Unless the process is ending after all. */
	{
		task_t *ldr = task->group_leader ? task->group_leader : task;

		if (task->dethread_victim && task_ptr_ok(ldr) &&
		    !ldr->group_exiting) {
			status = 0;
			task->term_sig = 0;
		}
	}

	task->exit_code = status;

	// ========================================================================
	// THREAD GROUP EXIT HANDLING
	// ========================================================================

	// Process robust futex list before anything else
	exit_robust_list(task);

	// Handle clear_child_tid (CLONE_CHILD_CLEARTID)
	// This writes 0 to the address and wakes any futex waiters.
	if (task->clear_child_tid) {
		/* The write is to a USER-SPACE address in the dying task's
         * address space.  sched_mark_task_exited can be called
         * cross-CPU (e.g. SIGINT from the keyboard IRQ on CPU 0
         * killing a curl thread that lives in a different mm on
         * CPU 5).  In that case the current CPU's CR3 is the
         * sender's (or the kernel) PML4 and the user address is
         * not mapped — writing it page-faults the kernel.
         * mm_user_addr_mapped uses current CR3, so it correctly
         * reports false in the cross-CPU case and we skip the write.
         * pthread_join still wakes via futex_wake_for_task below
         * (which uses the dying task's PML4 to compute the key). */
		uint64_t ctid = (uint64_t)task->clear_child_tid;

		if (mm_user_addr_mapped(ctid, sizeof(int))) {
			/* Only when the write cannot fault (see
			 * mm_user_write_ready()). */
			if (mm_user_write_ready(ctid, sizeof(int))) {
				smap_disable();
				*(volatile int *)ctid = 0;
				smap_enable();
			}
		} else if (task->pml4 && (ctid & 3) == 0) {
			/* Not in THIS CPU's address space, so reach the word
			 * through the dying task's own page table and write it
			 * via the direct map.
			 *
			 * Skipping it, which is what happened before, is not
			 * harmless: this word is the thread's liveness flag.
			 * pthread_detach() frees an already-exited thread's
			 * stack only when it reads zero here, and pthread_join
			 * waits on it.  Left non-zero, every thread that exits
			 * on a CPU running somebody else's address space leaks
			 * its whole stack -- 2 MB plus a guard page each.  Seen
			 * as a file manager whose mapped total climbed by one
			 * stack every couple of seconds while its thread count
			 * never moved off four.
			 *
			 * The alignment test is what makes the single write
			 * safe: a 4-byte aligned int cannot straddle two pages,
			 * so one translation covers it. */
			uint64_t phys = mm_virt_to_phys_in(task->pml4, ctid);

			if (phys)
				*(volatile int *)phys_to_virt(phys) = 0;
		}

		// Wake any threads waiting on this futex (pthread_join uses this).
		// Use futex_wake_for_task with the dying task's PML4, because
		// sched_mark_task_exited can be called cross-CPU (e.g. SIGKILL
		// from exit_group) where sched_current() is the sender, not the
		// victim.  Using the wrong PML4 produces a wrong futex key and
		// the wake silently fails to find the waiter.
		futex_wake_for_task((uint64_t)task->clear_child_tid, 1, task);
		task->clear_child_tid = NULL;
	}

	// Clean up any futex waiter entries belonging to this task.
	// If the task was killed (e.g. SIGKILL from exit_group) while BLOCKED
	// in futex_wait, its waiter entry is still in the hash bucket.  The
	// normal cleanup (run by the task after sched_schedule returns) will
	// never execute.  Stale entries silently consume wake slots in later
	// futex_wake calls and cause deadlocks.
	futex_cleanup_task(task);

	/* Release anything this task was tracing.
	 *
	 * A tracee parked in a trace stop is waiting for a resume that is now
	 * never coming: it is off every run queue, and no shell knows to
	 * continue it, so without this it is a process that can never run
	 * again.  task_tracer_locked() clears a dead tracer's link lazily, but
	 * that only helps a tracee that still runs -- a parked one never
	 * reaches any code that would call it.
	 *
	 * Collected under the lock and detached outside it: task_ptrace_detach
	 * takes the same lock. */
	if (task->privilege == TASK_USER) {
		task_t *tracees[TASK_GROUP_KILL_MAX];
		int nt = 0;
		uint64_t tflags;

		spin_lock_irqsave(&g_task_list_lock, &tflags);
		for (task_t *t = g_task_list_head; t; t = t->next) {
			if (t->tracer_pid == (int)task->id &&
			    t->tracer_incarnation == task->incarnation &&
			    nt < TASK_GROUP_KILL_MAX)
				tracees[nt++] = t;
		}
		spin_unlock_irqrestore(&g_task_list_lock, tflags);

		for (int i = 0; i < nt; i++)
			task_ptrace_detach(tracees[i]);
	}

	/* The tasks this thread created that asked to be told of its death
	 * (PR_SET_PDEATHSIG).  Signalling may allocate: with interrupts off
	 * it is left to process context (sched_remove_task() at the latest). */
	if (task->privilege == TASK_USER) {
		if (irqs_disabled())
			__atomic_store_n(&task->pdeath_pending, true,
					 __ATOMIC_SEQ_CST);
		else
			task_pdeath_notify(task);
	}

	// Remove from thread group
	bool group_dead = thread_group_remove(task);

	/* POSIX hangup: when a session leader with a controlling terminal
	 * exits -- the PROCESS, so with its last thread, and never when an
	 * exec in one of its threads takes the others away -- the terminal's
	 * foreground process group receives SIGHUP —
	 * this is what cleans up a dead login/pane session's leftover
	 * processes instead of leaving them pinned to the tty. */
	/* The session and terminal are the process's, kept on its leader:
	 * the last thread out may be another thread, whose own copies are
	 * whatever they were when it was created. */
	task_t *sess = (task->group_leader && task_ptr_ok(task->group_leader)) ?
			       task->group_leader :
			       task;

	if (group_dead && sess->privilege == TASK_USER && sess->ctty &&
	    sess->sid == sess->id) {
		if (sess->ctty->fg_pgid > 0)
			sched_signal_pgrp(sess->ctty->fg_pgid, SIGHUP);
		/* Release the terminal along with the session that owned it.
		 * A terminal belongs to one session at a time, so leaving the
		 * dead session's id on it would stop the NEXT session from
		 * acquiring it -- after a logout, the getty that replaces the
		 * shell could never take the console back. */
		if (sess->ctty->sid == sess->sid) {
			sess->ctty->sid = 0;
			sess->ctty->fg_pgid = 0;
		}
		/* ...and the session's other members lose it as their
		 * controlling terminal.  A process left behind by a login
		 * must not go on reaching the terminal through /dev/tty, nor
		 * make itself its foreground -- the next login's keystrokes,
		 * its password first, would be read there. */
		{
			tty_t *tty = sess->ctty;
			int sid = sess->sid;
			uint64_t tfl;

			spin_lock_irqsave(&g_task_list_lock, &tfl);
			for (task_t *t = g_task_list_head; t; t = t->next) {
				if (t != sess && t->sid == sid && t->ctty == tty)
					t->ctty = NULL;
			}
			spin_unlock_irqrestore(&g_task_list_lock, tfl);
		}
	}

	/* Advisory record locks belong to the PROCESS, so they must be gone the
	 * moment it terminates -- NOT when its zombie is finally reaped.
	 * waitpid() returns as soon as the child is a zombie, while reaping
	 * happens later and asynchronously, so a parent that takes the lock
	 * immediately after waitpid() was being refused by a lock whose owner
	 * no longer existed.
	 *
	 * Keyed on tgid, and only once the LAST thread of the group has gone:
	 * one thread exiting does not end the process that owns the locks.
	 * (sched_remove_task still calls vfs_release_locks_for_task at reap for
	 * the filesystem-level locks; releasing here is idempotent.) */
	{
		if (group_dead) {
			frlock_release_for_task((uint32_t)task->tgid);
			/* timer_create()'s timers are the process's: they end
			 * with it (left, they kept their slots for good). */
			posix_timers_drop((int)task->tgid);
			/* the semaphore adjustments the process asked to have
			 * undone: now, before its parent can see it gone */
			sysv_sem_exit(task);
		}
	}

	// CRITICAL: Do NOT release mm_struct here!  The PML4 owned by the
	// mm_struct may still be loaded in this CPU's (or another CPU's) CR3.
	// If mm_struct_put freed the address space now, the PML4 page would
	// return to the PT-pool freelist, and a later allocate_pt_page would
	// zero it — wiping PML4[511] (kernel-code mapping) and causing a
	// triple fault.  Defer mm_struct_put to sched_remove_task, which
	// first waits for the task to stop running on ALL CPUs.
	// (task->mm and task->pml4 are intentionally kept alive here.)

	/*
	 * The last thread of a group has gone, and the leader already exited:
	 * only NOW is the process really over, so only now can its parent be
	 * told.
	 *
	 * sched_mark_task_exited() on the leader suppresses the notification
	 * while nr_threads > 0 -- correctly, the process is not finished -- but
	 * nothing ever came back to it afterwards.  exit_group() makes that the
	 * normal case: the leader marks itself exited while the threads it just
	 * SIGKILLed are still on their way out, so the parent was never told at
	 * all and the leader stayed a zombie for the life of the session.  One
	 * per run of any threaded program; single-threaded ones were never
	 * affected, which is why xterm was fine and Claws Mail was not.
	 *
	 * thread_group_remove() above has already decremented nr_threads, so
	 * this sees the true count.
	 */
	{
		task_t *ldr = task->group_leader;

		/* The leader's children too, which it kept while its threads
		 * ran: they belong to the process, and any of its threads
		 * could wait for them.  has_exited is read after the count
		 * went down (under the task-list lock), and the leader reads
		 * the count after setting it (below): one of the two hands
		 * them on, possibly both -- which moves an empty list. */
		if (ldr && ldr != task && group_dead &&
		    __atomic_load_n(&ldr->has_exited, __ATOMIC_SEQ_CST)) {
			sched_reparent_children(ldr);
			if (ldr->exit_signal != 0)
				sched_notify_parent_of_exit(ldr);
		}
	}

	/* Close all open fds.  CRITICAL: vfs_close on a regular file calls
     * fat32_close → pagecache_flush_file, which takes the FAT32 sleeping
     * mutex.  Sleeping is illegal with IRQs disabled — and one of the
     * paths into this function is signal_deliver_irq dispatching
     * SIG_DFL_TERM from the timer ISR, where IRQs are off.  Detect that
     * case by checking the IF flag and defer the close to
     * dead_thread_reap() (which runs in process context after the next
     * context switch).  Without this guard, Ctrl+C'ing curl mid-download
     * deadlocks the kernel with
     *   "WARNING: might_sleep() called with IRQs disabled at
     *    kernel/fs/pagecache.c:830 pagecache_flush_file()". */
	if (irqs_disabled()) {
		task->fds_pending_close = true;
	} else {
		task_close_open_files(task);
	}

	if (task->sighand) {
		/* Off the table under the disposition lock first: a sender
		 * on another CPU may be reading it through this task. */
		sighand_struct_t *sh;
		uint64_t sfl;

		sigactions_lock(&sfl);
		sh = task->sighand;
		task->sighand = NULL;
		sigactions_unlock(sfl);
		sighand_struct_put(sh);
	}

	/* A thread has no children of its own (they hang off the leader).  A
	 * leader whose threads still run keeps its children for the process:
	 * the last thread out hands them on (above), or an exec in one of the
	 * threads inherits them along with the process's identity. */
	if (task != task->group_leader)
		sched_reparent_children(task);

	// Disable interrupts for the critical section of state changes
	uint64_t irq_flags = local_irq_save();

	// Remove from run queue if it's on one
	if (task->on_rq)
		rq_remove(task);

	/* Still executing the rest of this path -- see task->in_exit_path.
	 * Published BEFORE has_exited: whoever finds the task exited (a
	 * waitpid() on another processor, which hands it to the reaper) must
	 * also find it still exiting, or it takes the locks of the work left
	 * here from it (task_still_exiting()). */
	__atomic_store_n(&task->in_exit_path, true, __ATOMIC_RELEASE);
	// Signal to waitpid and other observers that exit processing is complete.
	__atomic_store_n(&task->has_exited, true, __ATOMIC_RELEASE);
	task->state = TASK_ZOMBIE;
	// NOTE: Do NOT set task->sp = 0 here! The task might still be running
	// on another CPU and will crash when trying to save context. The zombie
	// state check in scheduler functions prevents it from being scheduled.

	// Only send exit_signal (SIGCHLD) if:
	// 1. This is the thread group leader (or a normal process)
	// 2. All threads in the group have exited
	// Threads (exit_signal == 0) don't notify parent
	bool should_notify_parent = (task->exit_signal != 0);

	// For thread group leader, only notify when all threads have exited
	if (task == task->group_leader && task->nr_threads > 0) {
		should_notify_parent = false; // Still have threads running
	}

	/* Orphan reaping: if this task's parent is bootstrap (PID 0), no one
     * will ever waitpid() on it.  Mark it the same way thread zombies are
     * marked so that the next context switch defers it for reaping.  We
     * cannot free it here because we are still running on its stack. */
	if (task->parent == &g_bootstrap_task && task->exit_signal != 0 &&
	    (task != task->group_leader || task->nr_threads == 0)) {
		/* Reuse the thread-zombie path: clearing exit_signal makes
         * sched_switch_to() route this task to dead_thread_queue. */
		task->exit_signal = 0;
		should_notify_parent = false;
	}

	local_irq_restore(irq_flags);

	/* The leader of a process that has ended with it: its children go to
	 * the reaper now.  Decided after has_exited is visible, paired with
	 * the last-thread-out check above. */
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	if (task == task->group_leader &&
	    __atomic_load_n(&task->nr_threads, __ATOMIC_SEQ_CST) == 0)
		sched_reparent_children(task);

	/* Tell the parent, through the one function that knows the policy:
	 * wake a waitpid() sleeper, queue the SIGCHLD for a parent that polls
	 * and relies on a handler instead (an sshd session stayed open after
	 * its shell exited for want of exactly that), or reap the task outright
	 * when the parent ignores SIGCHLD.
	 *
	 * Deliberately outside the IRQ-disabled section: queuing a siginfo
	 * allocates, which may sleep.
	 *
	 * A thread-group LEADER whose threads have not all gone yet is not
	 * finished, so should_notify_parent is false here; the last thread to
	 * leave calls this for it. */
	/* The TRACER first, when that is somebody other than the parent.
	 *
	 * Told unconditionally, not only when the parent is: a thread's death
	 * is not a process exit and notifies no parent at all, but it is
	 * exactly what a debugger is waiting to hear.
	 *
	 * Before the parent, because telling the parent can wake a waitpid()
	 * that reaps this very task on another CPU -- and everything below
	 * reads it. */
	/* Not for a leader killed by an exec in one of its threads: that
	 * thread carries the process -- and its pid -- on, and the old leader
	 * simply disappears. */
	if (!(__atomic_load_n(&task->dethread_victim, __ATOMIC_SEQ_CST) &&
	      task == task->group_leader)) {
		task_ptrace_notify_tracer_of_exit(task);
	} else {
		/* Unless the exec aborts after all, which clears the mark and
		 * then claims this; whichever side comes second reports. */
		__atomic_store_n(&task->dethread_unreported, true,
				 __ATOMIC_SEQ_CST);
		if (!__atomic_load_n(&task->dethread_victim,
				     __ATOMIC_SEQ_CST) &&
		    __atomic_exchange_n(&task->dethread_unreported, false,
					__ATOMIC_SEQ_CST))
			task_ptrace_notify_tracer_of_exit(task);
	}

	if (should_notify_parent)
		sched_notify_parent_of_exit(task);
}

// ============================================================================
// SIGNAL DELIVERY
// ============================================================================

static void sig_proc_cancel_opposite_locked(task_t *ldr, int sig,
					    pending_signal_t **dead);
static bool sig_proc_resume(task_t *ldr);

/* ---- Group stop -------------------------------------------------------------
 *
 * A stop signal stops the whole PROCESS.  The thread that takes the signal
 * starts the stop (sched_do_signal_stop()); every other thread of the process
 * is asked to join it (jc_stop_pending) and joins by itself, in its own
 * context -- at its next return to user mode (sched_jc_park()) or, if it goes
 * to sleep in the kernel first, at that sleep (sched_jc_park_sleeping()).  A
 * thread already asleep where it may be frozen (holding no sleeping lock) is
 * stopped where it sleeps by the thread that starts the stop: the claim that
 * turns its sleep into the stop is the compare-and-swap a waker uses, so the
 * two cannot both win, and its wait re-checks its condition when the stop
 * ends, as after any wake.  The signaller never writes another task's state
 * any other way -- see the note at sched_signal_stop_request().
 *
 * The process counts as stopped when the last thread has joined (or left the
 * group instead), and only then is its parent told: the stop is recorded for
 * waitpid(WUNTRACED) on the leader and SIGCHLD (CLD_STOPPED) is sent, once.
 * A continue (sched_jc_continue()) ends the stop, joined or not: it raises
 * the stop's sequence number, which turns every outstanding request to join
 * into a stale one, and resumes every thread in a job-control stop.
 *
 * Joining is one step under g_task_list_lock with interrupts off: the count,
 * the state and the record go together, and the parent is told before
 * interrupts come back on.  A preemption landing between a TASK_STOPPED that
 * is already written and the notification would park the task with the
 * notification never made -- and a parent nobody tells never continues it. */

/* The task whose record holds `t's process state (the group stop, the
 * job-control reports): its leader, which outlives every thread. */
static task_t *jc_leader(task_t *t)
{
	task_t *l = t->group_leader;

	return (l && task_ptr_ok(l)) ? l : t;
}

/* Does `t' take part in a group stop of its process?  A user thread still in
 * the ring that has not begun to exit.  One that has begun leaves the ring
 * soon, and thread_group_remove() counts it then if it had been asked. */
static bool jc_member(task_t *t)
{
	return task_ptr_ok(t) && t->privilege == TASK_USER && !t->has_exited &&
	       !t->exit_counted && t->state != TASK_ZOMBIE &&
	       !__atomic_load_n(&t->exit_lock, __ATOMIC_ACQUIRE);
}

/* Is the stop `t' was asked to join still the one in force (and the process
 * not ending)?  A request that is not -- a continue came, or the process is
 * exiting -- is dropped.  Caller holds g_task_list_lock. */
static bool jc_owes_locked(task_t *t, task_t *ldr)
{
	uint32_t seq = t->jc_stop_pending;
	task_t *exec = ldr->group_exec_task;

	if (!seq)
		return false;
	/* While one thread's exec is killing the others nobody stops: the
	 * others are dying, and the exec'ing thread is not frozen in the
	 * middle of the exec -- it keeps its share of a stop already under
	 * way and stops once it returns to user mode in the new image
	 * (sched_exec_de_thread() left that share as the only one owed). */
	if (exec) {
		if (t != exec)
			t->jc_stop_pending = 0;
		return false;
	}
	if (ldr->jc_gstop_signo && ldr->jc_gstop_seq == seq &&
	    !ldr->group_exiting && !t->has_exited)
		return true;
	t->jc_stop_pending = 0;
	return false;
}

/* `t' is stopped as far as the group stop is concerned (or has left the
 * group): one thread fewer to wait for.  True when it was the last -- the
 * process is stopped now, recorded here for waitpid(), and the caller tells
 * the parent (jc_tell_parent()) once the lock is let go.  Caller holds
 * g_task_list_lock. */
static bool jc_count_locked(task_t *t, task_t *ldr)
{
	t->jc_stop_pending = 0;
	if (ldr->jc_gstop_left > 0 && --ldr->jc_gstop_left == 0 &&
	    !ldr->jc_gstop_done) {
		ldr->jc_gstop_done = true;
		/* The new report replaces an unread continue: the process is
		 * stopped now, which is all a parent asking can be told. */
		ldr->jc_stop_signo = ldr->jc_gstop_signo;
		ldr->jc_continued = 0;
		return true;
	}
	return false;
}

/* Tell the parent of the process `ldr' leads of a job-control change already
 * recorded on it: SIGCHLD with CLD_STOPPED (`stopped') or CLD_CONTINUED, and
 * a wake for a waitpid() asleep in any of its threads.  Safe with interrupts
 * off and from interrupt context; no lock held. */
static void jc_tell_parent(task_t *ldr, int signo, int stopped)
{
	signal_jobctl_tell_parent(ldr, signo, stopped);
}

/* Park the calling task in its job-control stop, the state already written:
 * the interrupts the caller turned off come back on and the processor is
 * given up.  A continue that has already claimed the task back simply has it
 * picked again. */
static void jc_park_commit(task_t *t, uint64_t irqf)
{
	local_irq_restore(irqf);
	if (t == sched_current())
		sched_schedule();
}

/* Join, as the thread `t' itself, the group stop it was asked to join: the
 * caller is on its way back to user mode, where parking is safe.  A traced
 * thread's share is a stop its tracer is told about -- the group stop as the
 * trace machinery models it (sched_do_signal_stop()). */
void sched_jc_park(task_t *t)
{
	task_t *ldr;
	uint64_t irqf;
	bool joined = false, last = false, traced = false;
	int signo = 0;

	if (!t || !__atomic_load_n(&t->jc_stop_pending, __ATOMIC_ACQUIRE) ||
	    t->privilege != TASK_USER)
		return;

	irqf = local_irq_save();
	spin_lock(&g_task_list_lock);
	ldr = jc_leader(t);
	if (jc_owes_locked(t, ldr)) {
		signo = ldr->jc_gstop_signo;
		traced = current_traced_stop_allowed(t);
		joined = true;
		last = jc_count_locked(t, ldr);
		if (!traced) {
			if (t->on_rq)
				rq_remove(t);
			t->state = TASK_STOPPED;
		}
	}
	spin_unlock(&g_task_list_lock);
	/* The parent learns of the stop only from the thread that completes
	 * it; a parent that also traces the thread hears it from the trace
	 * stop instead (as sched_do_signal_stop()). */
	if (last && !(traced && ptrace_tracer_is_parent(t)))
		jc_tell_parent(ldr, signo, 1);
	if (!joined) {
		local_irq_restore(irqf);
		return;
	}
	if (traced) {
		local_irq_restore(irqf);
		task_ptrace_stop_info(t, signo, 0, 0, PTRACE_STOP_NO_SIGINFO);
		return;
	}
	jc_park_commit(t, irqf);
}

/* The same for a thread going to sleep in the kernel (sched_schedule(), which
 * switches away afterwards): the sleep becomes its stop, claimed from
 * TASK_BLOCKED exactly as the thread starting the stop claims a sibling that
 * is already asleep.  Not while it holds a sleeping lock (it would keep it for
 * the whole stop), and not when traced: those stop at their next return to
 * user.  A waker that claimed it first wins, and it stops there too. */
void sched_jc_park_sleeping(task_t *t)
{
	task_state_t asleep = TASK_BLOCKED;
	task_t *ldr;
	uint64_t irqf;
	bool last = false;
	int signo = 0;

	if (!t || !__atomic_load_n(&t->jc_stop_pending, __ATOMIC_ACQUIRE) ||
	    t->privilege != TASK_USER || t->tracer_pid != 0 ||
	    !ptrace_may_freeze(t))
		return;

	irqf = local_irq_save();
	spin_lock(&g_task_list_lock);
	ldr = jc_leader(t);
	if (jc_owes_locked(t, ldr) &&
	    __atomic_compare_exchange_n(&t->state, &asleep, TASK_STOPPED,
					false, __ATOMIC_ACQ_REL,
					__ATOMIC_ACQUIRE)) {
		signo = ldr->jc_gstop_signo;
		last = jc_count_locked(t, ldr);
	}
	spin_unlock(&g_task_list_lock);
	if (last)
		jc_tell_parent(ldr, signo, 1);
	local_irq_restore(irqf);
}

/* Enter a job-control stop: the thread `t', in its own context at its
 * signal-delivery point, has just taken a stop signal whose action is the
 * default.  It starts the group stop of its process -- or joins the one
 * already under way -- and parks.  Returns once continued, or at once when
 * there is nothing to stop for: a continue sent since the signal was taken
 * (it cleared jc_stop_dequeued, which is what makes the two orders the only
 * two), or a process that is ending. */
void sched_do_signal_stop(task_t *t, int signo)
{
	task_t *ldr;
	uint64_t irqf;
	bool joined = false, last = false;

	if (!t)
		return;

	/* Nothing to stop for in a process that is ending -- as a whole, or
	 * every thread but one of it, killed by an exec (which no stop may
	 * freeze half-way) -- or in a thread that is being killed.  Decided
	 * before the traced case, which would otherwise freeze the exec'ing
	 * thread through the trace machinery.  Checked again under the lock
	 * below for the untraced stop; a traced one that races with the
	 * exec's claim is refused by the trace stop itself (the claim kills
	 * the thread first). */
	ldr = jc_leader(t);
	if (__atomic_load_n(&ldr->group_exiting, __ATOMIC_SEQ_CST) ||
	    __atomic_load_n(&ldr->group_exec_task, __ATOMIC_SEQ_CST) ||
	    t->has_exited || signal_is_pending(t, SIGKILL)) {
		__atomic_store_n(&t->jc_stop_dequeued, 0, __ATOMIC_SEQ_CST);
		return;
	}

	/* A traced task's job-control stop is a stop its TRACER is told
	 * about and releases -- a group stop, with no siginfo (GETSIGINFO
	 * answers EINVAL, which is how a tracer tells it from a signal stop)
	 * -- and the whole process stops with it, through the trace
	 * machinery.  The parent hears of it here unless it is the tracer
	 * too: a parent that is also the tracer is told by the trace stop,
	 * and was shown the one stop twice.  A continue already pending
	 * cancels it (current_traced_stop_allowed()). */
	if (current_traced_stop_allowed(t)) {
		__atomic_store_n(&t->jc_stop_dequeued, 0, __ATOMIC_SEQ_CST);
		if (!ptrace_tracer_is_parent(t))
			signal_notify_jobctl(t, signo, 1);
		task_ptrace_stop_info(t, signo, 0, 0, PTRACE_STOP_NO_SIGINFO);
		return;
	}

	irqf = local_irq_save();
	spin_lock(&g_task_list_lock);
	ldr = jc_leader(t);
	if (!__atomic_exchange_n(&t->jc_stop_dequeued, 0, __ATOMIC_SEQ_CST) ||
	    ldr->group_exiting || ldr->group_exec_task || t->has_exited) {
		/* Continued since the signal was taken, or ending -- the
		 * process as a whole, or every thread but one of it, killed
		 * by an exec (which no stop may freeze half-way). */
		spin_unlock(&g_task_list_lock);
		local_irq_restore(irqf);
		return;
	}
	if (!jc_owes_locked(t, ldr)) {
		/* A new stop.  Every other thread of the process is asked to
		 * join it -- except one already in a job-control stop, which
		 * has nothing left to do -- and one asleep where it may be
		 * frozen is stopped where it sleeps.  The request is published,
		 * with a full barrier, BEFORE its state is looked at: a thread
		 * going to sleep publishes its state and then reads the request
		 * (sched_schedule()), so either it stops itself or the claim
		 * here finds it asleep. */
		task_t *start, *x;
		uint32_t seq;
		int left = 1, guard = 0;

		seq = ldr->jc_gstop_seq + 1;
		if (seq == 0)
			seq = 1;
		ldr->jc_gstop_seq = seq;
		ldr->jc_gstop_signo = signo;
		ldr->jc_gstop_done = false;
		t->jc_stop_pending = seq;
		start = ldr->exit_counted ? ldr->group_live_thread : ldr;
		x = start;
		while (task_ptr_ok(x)) {
			if (x != t && jc_member(x) && !x->dethread_victim &&
			    !(x->state == TASK_STOPPED && !x->ptrace_stopped)) {
				task_state_t asleep = TASK_BLOCKED;

				__atomic_store_n(&x->jc_stop_pending, seq,
						 __ATOMIC_SEQ_CST);
				if (x->tracer_pid == 0 && ptrace_may_freeze(x) &&
				    __atomic_compare_exchange_n(
					    &x->state, &asleep, TASK_STOPPED,
					    false, __ATOMIC_SEQ_CST,
					    __ATOMIC_SEQ_CST)) {
					/* Asleep in the kernel: stopped
					 * where it sleeps. */
					x->jc_stop_pending = 0;
				} else {
					left++;
					/* Running elsewhere: interrupted, so
					 * it reaches its return to user now
					 * (harmless if it is not there). */
					if (g_smp_initialized &&
					    x->state == TASK_RUNNING &&
					    x->on_cpu != this_cpu_id())
						smp_send_reschedule(x->on_cpu);
				}
			}
			x = x->thread_group_next;
			if (x == start || ++guard > 1000000)
				break;
		}
		ldr->jc_gstop_left = left;
	} else {
		/* Asked to join a stop already under way: the signal taken
		 * now is one more reason for the same stop. */
	}
	if (jc_owes_locked(t, ldr)) {
		signo = ldr->jc_gstop_signo;
		joined = true;
		last = jc_count_locked(t, ldr);
		if (t->on_rq)
			rq_remove(t);
		t->state = TASK_STOPPED;
	}
	spin_unlock(&g_task_list_lock);
	if (last)
		jc_tell_parent(ldr, signo, 1);
	if (!joined) {
		local_irq_restore(irqf);
		return;
	}
	/* Giving up the CPU is not optional: returning through the delivery
	 * path reaches the IRETQ, and a "stopped" task would carry on
	 * executing user code. */
	jc_park_commit(t, irqf);
}

void sched_jc_continue(task_t *t)
{
	pending_signal_t *dead = NULL;
	task_t *ldr;
	bool was = false, partial = false, any;
	uint64_t fl;

	if (!t)
		return;
	spin_lock_irqsave(&g_task_list_lock, &fl);
	ldr = jc_leader(t);
	if (!sched_task_pin(ldr)) {
		spin_unlock_irqrestore(&g_task_list_lock, fl);
		return;
	}
	/* The stops pending anywhere in the process go, and so does a stop
	 * taken and not yet entered (jc_stop_dequeued). */
	sig_proc_cancel_opposite_locked(ldr, SIGCONT, &dead);
	if (ldr->jc_gstop_signo) {
		uint32_t seq = ldr->jc_gstop_seq + 1;

		ldr->jc_gstop_seq = seq ? seq : 1;
		if (ldr->jc_gstop_done) {
			/* Stopped: the parent hears of the continue, and an
			 * unread stop report is void -- the process is not
			 * stopped any more. */
			ldr->jc_continued = 1;
			ldr->jc_stop_signo = 0;
			was = true;
		} else {
			/* Still on its way: the process never counted as
			 * stopped, so there is nothing to report -- neither
			 * the stop nor its end.  The threads that had joined
			 * are resumed all the same. */
			partial = true;
		}
		ldr->jc_gstop_signo = 0;
		ldr->jc_gstop_left = 0;
		ldr->jc_gstop_done = false;
	}
	spin_unlock_irqrestore(&g_task_list_lock, fl);

	any = sig_proc_resume(ldr);
	if (partial)
		any = false;
	if (any && !was) {
		/* A thread that stopped outside a group stop of the process
		 * (a traced one, released to a job-control stop by its tracer
		 * going) is continued all the same. */
		spin_lock_irqsave(&g_task_list_lock, &fl);
		ldr->jc_continued = 1;
		ldr->jc_stop_signo = 0;
		spin_unlock_irqrestore(&g_task_list_lock, fl);
	}
	if (was || any)
		jc_tell_parent(ldr, SIGCONT, 0);
	sched_task_unpin(ldr);
	signal_free_nodes(dead);
}

bool sched_jc_born_stopped(task_t *leader, task_t *child)
{
	bool stopped = false, last = false;
	int signo = 0;
	uint64_t fl;

	if (!leader || !child)
		return false;
	spin_lock_irqsave(&g_task_list_lock, &fl);
	/* Under the lock a continue ends the stop under: either the stop is
	 * over and the caller queues the thread, or the thread is in the ring
	 * as stopped and the continue resumes it with the rest.  A stop begun
	 * since the thread joined the ring counted it among the threads to
	 * wait for: it is stopped now, which is its share. */
	if (leader->jc_gstop_signo && !leader->group_exiting &&
	    !child->has_exited) {
		signo = leader->jc_gstop_signo;
		if (jc_owes_locked(child, leader))
			last = jc_count_locked(child, leader);
		child->jc_stop_pending = 0;
		child->state = TASK_STOPPED;
		stopped = true;
	}
	spin_unlock_irqrestore(&g_task_list_lock, fl);
	if (last)
		jc_tell_parent(leader, signo, 1);
	return stopped;
}

/* Ask `task' to stop.  It stops ITSELF; this only makes it go and look.
 *
 * The signaller does not touch the target's scheduler state.  It used to --
 * rq_remove() plus a straight store of TASK_STOPPED from whichever CPU called
 * kill() -- and that is a cross-CPU write to another task's state with no
 * claim and no lock, racing every place the target parks itself.  The target
 * loses:
 *
 *	cur->wakeup_tick = end;
 *	cur->state = TASK_BLOCKED;	<-- overwrites the stop
 *	sched_schedule();
 *
 * A task asleep in nanosleep, or anywhere else that blocks, was marked
 * TASK_STOPPED by the signaller and then wrote TASK_BLOCKED over it at its
 * next park.  The stop was gone, but jc_stop_signo -- recorded by the same
 * signaller -- still said it had stopped, so waitpid(WUNTRACED) reported a
 * stop for a process that was still running.  The next SIGCONT then found it
 * not TASK_STOPPED, so the claim that resumes a stopped task did nothing at
 * all, and what happened afterwards depended on which of the two writes
 * landed last.
 *
 * So the stop is performed by the target, in its own context, at its next
 * signal-delivery point: the SIG_DFL_STOP case in signal_select() sets
 * TASK_STOPPED and records the job-control event there.  That is the only
 * place that can do it without racing, because it is the only place that is
 * the task itself.  All that is owed from here is what any signal is owed --
 * queue it, and make the target runnable so it reaches that point.
 *
 * Deliberately no job-control notification here either.  The event belongs to
 * an actual stop, and the actual stop has not happened yet; announcing it now
 * is what let a parent be told about a stop that never took place.  A
 * waitpid(WUNTRACED) simply waits, which is what it is for, and the target
 * notifies it on the way down.
 *
 * The wake mirrors the SIGKILL path below: claim it out of a sleep, re-enqueue
 * it if it is READY but has fallen off a run queue, or poke the CPU it is
 * running on so it reaches its return-to-user quickly.  A signal the target
 * has blocked does not wake it -- signal_send() decides that -- and it stops
 * when it unblocks the signal, which is the conventional behaviour. */
/* SIGKILL ends any stop, a trace stop included -- and a thread released
 * from a trace stop is no longer in one.  Claimed and marked under the lock
 * trace stops are recorded under: left marked, it ran to its exit with
 * every tracer request treating it as stopped. */
static int sched_kill_claim_stopped(task_t *task)
{
	uint64_t lf;
	int woke;

	spin_lock_irqsave(&g_task_list_lock, &lf);
	woke = sched_claim_wake(task, TASK_STOPPED);
	if (woke) {
		task->ptrace_stopped = 0;
		task->ptrace_stop_signo = 0;
		task->ptrace_stop_is_group = 0;
	}
	spin_unlock_irqrestore(&g_task_list_lock, lf);
	return woke;
}

/* Any other signal wakes a stopped task only out of a job-control stop: a
 * trace stop is the tracer's to end, and the signal waits, pending, until
 * it does -- then it is reported like any other.  Woken here instead, the
 * tracee ran on while its tracer believed it stopped. */
static int sched_claim_stopped_not_traced(task_t *task)
{
	uint64_t lf;
	int woke;

	spin_lock_irqsave(&g_task_list_lock, &lf);
	woke = !task->ptrace_stopped && sched_claim_wake(task, TASK_STOPPED);
	spin_unlock_irqrestore(&g_task_list_lock, lf);
	return woke;
}

static void sched_signal_stop_request(task_t *task, int sig, siginfo_t *info)
{
	signal_send(task, sig, info);

	if (sched_claim_wake(task, TASK_BLOCKED)) {
		sched_enqueue_ready(task);
	} else if (task->state == TASK_READY) {
		sched_enqueue_ready(task);
	} else if (g_smp_initialized && task->state == TASK_RUNNING &&
		   task->on_cpu != this_cpu_id()) {
		smp_send_reschedule(task->on_cpu);
	}
}

/* Get a task that has SIGKILL pending to act on it: out of any sleep or stop,
 * onto a run queue, or -- running on another CPU -- interrupted, so that it
 * takes the signal at its next return towards user mode. */
static void sched_kill_wake(task_t *task)
{
	if (sched_claim_wake(task, TASK_BLOCKED) ||
	    sched_kill_claim_stopped(task)) {
		sched_enqueue_ready(task);
	} else if (task->state == TASK_READY) {
		/* READY but not on a CPU right now.  Unlike a BLOCKED
		 * task it holds no sleeping-context kernel locks (those
		 * are only held while sleeping) — there is nothing to
		 * orphan, it just has to get SCHEDULED so it can dequeue
		 * and dispatch the already-pending SIGKILL at its next
		 * return-to-user (irqentry_exit).  Re-enqueue it: a
		 * harmless no-op when it is already on its runqueue, but
		 * this RECOVERS a task that has fallen off every runqueue
		 * — exactly how a CPU-bound child could otherwise ignore
		 * SIGKILL forever.  sched_enqueue_ready() also kicks the
		 * target's CPU with a reschedule IPI when that CPU is
		 * remote, so delivery is prompt, not load-dependent. */
		sched_enqueue_ready(task);
	} else if (g_smp_initialized && task->state == TASK_RUNNING &&
		   task->on_cpu != this_cpu_id()) {
		/* RUNNING on another CPU: nudge it so the pending SIGKILL
		 * is delivered at its next return-to-user (irqentry_exit)
		 * rather than waiting for its next timer tick.  The IPI
		 * lands on the target itself; the fatal path schedules it
		 * away directly, so no unrelated task is disturbed. */
		smp_send_reschedule(task->on_cpu);
	}
}

void sched_signal_task(task_t *task, int sig)
{
	/* No named sender: the kernel's own signals -- ^C from the terminal,
	 * SIGPIPE on a closed pipe, a hangup.  There is no pid to record and
	 * the task that happens to be current when the tty driver runs is not
	 * one; see sched_signal_task_from(). */
	sched_signal_task_from(task, sig, NULL);
}

/* As above, but `sender' is the process that ASKED for the signal -- kill(2)
 * and its group forms.  POSIX requires an SI_USER siginfo to name it, and
 * nothing can reconstruct it afterwards: a signalfd or sigwaitinfo() reader is
 * handed whatever was recorded here, which is why every such record used to
 * report ssi_pid == 0.  A sender is only ever passed from the syscall that is
 * running in that process's own context. */
/* kill()'s siginfo: SI_USER, naming `sender' (NULL: the kernel). */
static void sig_user_info(siginfo_t *info, int sig, task_t *sender)
{
	mm_memset(info, 0, sizeof(*info));
	info->si_signo = sig;
	info->si_code = SI_USER;
	if (sender && sender->privilege == TASK_USER) {
		/* The PROCESS, not the thread: si_pid is what the receiver
		 * would kill() back, and the real uid is what POSIX names. */
		info->si_pid = sender->tgid ? sender->tgid : sender->id;
		info->si_uid = sender->cred.uid;
	}
}

void sched_signal_task_from(task_t *task, int sig, task_t *sender)
{
	siginfo_t info;

	sig_user_info(&info, sig, sender);
	sched_signal_task_info(task, sig, &info);
}

void sched_signal_task_info(task_t *task, int sig, const siginfo_t *infop)
{
	if (!task || !infop)
		return;

	// Skip already-exited/zombie tasks.  A cross-CPU kill or exception
	// may have already marked this task as exited.
	if (task->has_exited || task->state == TASK_ZOMBIE)
		return;

	// PID 1 protection: /sbin/init cannot be terminated or stopped by an
	// ordinary signal.  A signal whose disposition is the default TERM or
	// STOP action (this includes the uncatchable SIGKILL and SIGSTOP) is
	// ignored for init; a signal with an installed handler (e.g. init's
	// SIGTERM/SIGINT) is delivered normally so init can act on it.  Fatal
	// fault signals (CORE, e.g. SIGSEGV) are allowed through so a genuine
	// init crash still reaches sched_mark_task_exited and panics.
	if (g_init_task && task == g_init_task) {
		if (task_sighandler(task, sig) == SIG_DFL) {
			int da = sig_default_action(sig);
			if (da == SIG_DFL_TERM || da == SIG_DFL_STOP)
				return;
		}
	}

	siginfo_t info = *infop;

	info.si_signo = sig;

	if (sig == SIGKILL) {
		signal_send(task, sig, &info);
		if (task == sched_current()) {
			// Own context at a safe point (syscall level or the
			// crash handler's abandoned frame): exit in place.
			task->exit_code = 128 + sig;
			task->term_sig = sig;
			/* The whole process, not just this thread.  A fatal
			 * signal ends a PROCESS; ending only the thread that
			 * took it leaves a zombie leader with live threads
			 * behind it, and a zombie leader whose nr_threads
			 * never reaches zero is never reported to its parent
			 * -- so the shell that started it waits for ever.
			 * See the note in signal_select(), which is where the
			 * same thing is done for a signal that arrives through
			 * the delivery loop rather than through here. */
			sched_kill_thread_group(task, 128 + sig);
			sched_mark_task_exited(task, 128 + sig);
			// On SMP, do NOT call sched_schedule() here - the exception handler will
			// loop with 'sti; hlt' and the timer will safely preempt us. Calling
			// sched_schedule() while on this task's kernel stack creates a race:
			// another CPU can free the stack via waitpid before ctx_switch.
			// On single-CPU, this race can't happen, so schedule immediately.
			if (!smp_is_enabled())
				sched_schedule();
			return;
		}
		/* NEVER force-exit another task in place (same rationale as the
		 * SIG_DFL_TERM case below): if it is blocked inside a kernel
		 * path it may hold sleeping-context exclusions (ext4/fat32/msd
		 * io locks, the demand-paging page-in flag) that would be
		 * orphaned forever, wedging every later exec/page-in.  SIGKILL
		 * is unblockable and already pending: wake the task; the
		 * interruptible wait loops return -EINTR, the timer sweep
		 * re-wakes it while blocked, and it exits at its own next
		 * delivery point with all locks released. */
		sched_kill_wake(task);
		return;
	}

	/* A blocked signal is recorded, never acted on.  It stays pending
	 * until the task unblocks it or reads it through a signalfd -- which
	 * is the entire point of having blocked it.
	 *
	 * This path is the one a task takes when it signals ITSELF, and it
	 * decided the default action without ever consulting the mask: a
	 * process that blocked SIGUSR1 and then did kill(getpid(), SIGUSR1)
	 * -- the standard way to hand a signal to a signalfd -- was killed by
	 * it instead of queueing it.  The same shortcut stopped a process on
	 * a blocked SIGTSTP.
	 *
	 * SIGKILL returned above and SIGSTOP cannot be blocked at all, so
	 * neither can be swallowed here.  SIGCONT is excluded because a
	 * continue resumes a stopped process whether or not the signal is
	 * blocked; its own branch below queues it correctly. */
	if (sig != SIGSTOP && sig != SIGCONT &&
	    sigismember_k(&task->signals.blocked, sig)) {
		signal_send(task, sig, &info);
		return;
	}

	if (sig == SIGSTOP) {
		/* A traced task stops for its TRACER, not for job control.
		 *
		 * Both end in TASK_STOPPED -- deliberately, because a stopped
		 * task is stopped whoever stopped it, and the job-control path
		 * is proven.  What differs is who is told and who may resume:
		 * a trace stop reports through waitpid with CLD_TRAPPED to the
		 * tracer and is released by PTRACE_CONT, a job-control stop
		 * reports to the parent's shell and is released by SIGCONT.
		 * Routing an attach's SIGSTOP into the job-control path instead
		 * would leave the tracer waiting for an event that was handed
		 * to somebody else. */
		if (task->tracer_pid != 0 &&
		    task->ptrace_signal_injected == SIGSTOP) {
			/* The tracer passing a SIGSTOP on (PTRACE_CONT with
			 * it): that is the signal delivered, a job-control
			 * stop -- reported to the tracer as a group stop
			 * (sched_do_signal_stop).  Taken as a trace stop again
			 * instead, the tracee never stopped and the tracer was
			 * shown the same SIGSTOP for ever. */
			sched_signal_stop_request(task, sig, &info);
			return;
		}
		if (task->tracer_pid != 0) {
			if (task == sched_current()) {
				task_ptrace_stop_info(task, SIGSTOP, 0, 0, &info);
				return;
			}
			/* Another task -- PTRACE_ATTACH's stop, or a kill().
			 * A task that is running, or about to, is not parked
			 * from here: it would run on in the "stopped" state
			 * until its next switch.  It is told it owes a SIGSTOP
			 * stop and takes it itself -- at its next return to
			 * user mode, or at its next sleep, which becomes the
			 * stop with nothing interrupted (a queued SIGSTOP would
			 * have cut that sleep short with EINTR).  An interrupt
			 * gets a running one there now.
			 *
			 * The mark first, with a full barrier, then the claim:
			 * paired with sched_schedule()'s, so a task going to
			 * sleep meanwhile is either claimed here or parks
			 * itself (see task_ptrace_group_stop_siblings). */
			uint64_t lf;
			int traced;

			/* Owed only while it is traced: under the lock a
			 * detach takes, so a detach either comes first (and
			 * this is an ordinary SIGSTOP below) or finds the owed
			 * stop and turns it back into the signal it stood for
			 * (task_ptrace_detach). */
			spin_lock_irqsave(&g_task_list_lock, &lf);
			traced = task->tracer_pid != 0;
			if (traced) {
				mm_memcpy(&task->ptrace_owed_siginfo, &info,
					  sizeof(info));
				__atomic_store_n(&task->ptrace_group_stop,
						 PTRACE_GSTOP_SIGSTOP,
						 __ATOMIC_SEQ_CST);
			}
			spin_unlock_irqrestore(&g_task_list_lock, lf);
			if (traced) {
				if (task_ptrace_stop_other(task, SIGSTOP))
					return; /* stopped now, or owed */
				if (g_smp_initialized &&
				    task->state == TASK_RUNNING &&
				    task->on_cpu != this_cpu_id())
					smp_send_reschedule(task->on_cpu);
				return;
			}
		}
		sched_signal_stop_request(task, sig, &info);
		return;
	}

	if (sig == SIGCONT) {
		/* A continue sent to one thread continues its whole PROCESS,
		 * as one sent to the process does: the stop is the process's
		 * (sched_jc_continue()).  It ends a job-control stop, never a
		 * trace stop -- the tracer releases those. */
		sched_jc_continue(task);
		signal_send(task, sig, &info);
		return;
	}

	if (sig == SIGTSTP || sig == SIGTTIN || sig == SIGTTOU) {
		sched_signal_stop_request(task, sig, &info);
		return;
	}

	sighandler_t handler = task_sighandler(task, sig);

	if (handler == SIG_IGN)
		return;

	if (handler != SIG_DFL) {
		signal_send(task, sig, &info);
		if (sched_claim_wake(task, TASK_BLOCKED))
			sched_enqueue_ready(task);
		return;
	}

	// SIG_DFL
	int def_action = sig_default_action(sig);
	signal_send(task, sig, &info);

	switch (def_action) {
	case SIG_DFL_TERM:
	case SIG_DFL_CORE:
		/* A traced task does not die here.
		 *
		 * This branch is the fast path for a task signalling ITSELF --
		 * raise(), abort(), kill(getpid(), ...) -- and it exits in
		 * place without going anywhere near the delivery path.  For a
		 * tracee that is the one thing that must not happen: a
		 * debugger is entitled to see the signal and decide, and a
		 * process that dies inside kill() is gone before its tracer
		 * hears anything.  abort() under a debugger is the case that
		 * matters, and it took this path.
		 *
		 * The signal is already queued (signal_send, above), so
		 * leaving it alone is the whole fix: the task is running, so
		 * its next return to user is immediate, and the delivery loop
		 * there stops for the tracer first.  Signals from anywhere
		 * else already queue and wake, and were never affected. */
		if (task->tracer_pid != 0 && task == sched_current())
			break;

		if (task == sched_current()) {
			// Own context at a safe delivery point: no kernel
			// locks are held here, immediate exit is safe.
			task->exit_code = 128 + sig;
			task->term_sig = sig;
			/* The whole process.  This is the path abort() and
			 * raise() take -- kill(getpid(), SIGABRT) with the
			 * default disposition -- and it was ending one thread
			 * of the group.  A threaded program that aborted was
			 * therefore not a program that died: its leader became
			 * a zombie, its other threads went on sleeping in
			 * whatever they were blocked in, and because the
			 * leader is only reported to its parent once the last
			 * thread has gone, the waitpid() that started it never
			 * returned.  gdb did exactly this and took its own
			 * terminal with it -- eight DWARF worker threads left
			 * parked in futex_wait, no message, no prompt. */
			sched_kill_thread_group(task, 128 + sig);
			sched_mark_task_exited(task, 128 + sig);
			// On SMP, let timer preemption switch us off this
			// stack.  On single-CPU, schedule immediately.
			if (!smp_is_enabled())
				sched_schedule();
			break;
		}
		/* NEVER force-exit another task in place.  If it is blocked
		 * inside a kernel path it may hold sleeping-context exclusions
		 * (ext4/fat32 io locks, the usb-msd io mutex, the demand-paging
		 * page-in flag).  Marking it exited there orphans those forever
		 * — observed as a system-wide wedge where every new exec /
		 * page-in hangs after a parallel-teststress kill landed mid
		 * page-in.  The fatal signal is already pending (signal_send
		 * above): wake the task so it finishes or re-checks its wait,
		 * releases its locks, and dies at its own next delivery point
		 * (syscall exit / IRQ return).  The timer sweep re-wakes
		 * BLOCKED tasks with pending signals until that happens. */
		/* Not out of a stop: a fatal signal other than SIGKILL waits,
		 * pending, until the process is continued. */
		if (sched_claim_wake(task, TASK_BLOCKED)) {
			sched_enqueue_ready(task);
		} else if (task->state == TASK_READY) {
			/* READY: holds no sleeping-context kernel locks, so
			 * nothing to orphan — it only has to get scheduled to
			 * dispatch the already-pending fatal signal.  Re-enqueue
			 * it (no-op if already queued) to recover a task stranded
			 * off every runqueue; also kicks its CPU when remote.
			 * See the SIGKILL branch above. */
			sched_enqueue_ready(task);
		} else if (g_smp_initialized && task->state == TASK_RUNNING &&
			   task->on_cpu != this_cpu_id()) {
			/* RUNNING on another CPU: nudge it so the fatal signal is
			 * delivered at its next return-to-user rather than its
			 * next timer tick. */
			smp_send_reschedule(task->on_cpu);
		}
		break;
	case SIG_DFL_STOP:
		/* Not stopped from here -- the target stops itself, in
		 * sched_do_signal_stop(), at its delivery point.  Unreachable
		 * today, since the four signals whose default action is STOP
		 * are all routed through sched_signal_stop_request() above,
		 * and kept in that shape so it cannot quietly reintroduce a
		 * cross-CPU stop if that ever changes.  The signal is already
		 * queued by the signal_send() above, so all that is owed is
		 * the wake that gets the target to its delivery point. */
		if (sched_claim_wake(task, TASK_BLOCKED))
			sched_enqueue_ready(task);
		break;
	case SIG_DFL_IGN:
		break;
	case SIG_DFL_CONT:
		if (sched_claim_stopped_not_traced(task))
			sched_enqueue_ready(task);
		break;
	}
}

/* ============================================================================
 * Signals to a process (sched_signal_process_info(), described in sched.h)
 * ========================================================================== */

/* What the thread chosen to take a signal to its process is woken for. */
enum sig_proc_wake {
	SIGP_NONE, /* nothing to act on (ignored, or a default continue) */
	SIGP_HANDLER, /* a handler to run */
	SIGP_FATAL, /* the default action ends the process */
	SIGP_STOP, /* the default action stops it */
};

/* The leader of the process a signal is for: `member's, or that of the task
 * `pid' names.  NULL when there is no such process any more.  Caller holds
 * g_task_list_lock. */
static task_t *sig_proc_find_locked(task_t *member, int pid)
{
	task_t *t = member, *ldr;

	if (!t) {
		if (pid <= 0)
			return NULL;
		t = sched_find_task_by_id_locked((uint32_t)pid);
		if (!t || t->reaped || t->condemned)
			return NULL;
	}
	if (!task_ptr_ok(t))
		return NULL;
	ldr = t->group_leader ? t->group_leader : t;
	/* A leader that is reaped is a process that is gone -- or one whose
	 * pid an exec in another thread has handed to that thread, which
	 * leaves only threads that are being killed in its group. */
	if (!task_ptr_ok(ldr) || ldr->reaped || ldr->condemned)
		return NULL;
	return ldr;
}

/* Cancel the stops (for a SIGCONT) or the SIGCONT (for a stop) pending on the
 * process `ldr' leads and on every one of its threads, the descriptions onto
 * *dead.  A SIGCONT also cancels a stop signal already taken by a thread that
 * has not entered the stop yet (jc_stop_dequeued, set as the signal is taken,
 * cleared here after the flush: either the stop signal was still queued and
 * is gone, or it was taken and its stop is called off).  Caller holds
 * g_task_list_lock. */
static void sig_proc_cancel_opposite_locked(task_t *ldr, int sig,
					    pending_signal_t **dead)
{
	kernel_sigset_t flush;
	task_t *start, *x;
	int guard = 0;

	if (!signal_opposite_set(sig, &flush))
		return;
	signal_flush_locked(ldr, 1, &flush, dead);
	signal_flush_locked(ldr, 0, &flush, dead);
	if (sig == SIGCONT)
		__atomic_store_n(&ldr->jc_stop_dequeued, 0, __ATOMIC_SEQ_CST);
	start = ldr->exit_counted ? ldr->group_live_thread : ldr;
	if (!task_ptr_ok(start))
		return;
	x = start;
	do {
		if (x != ldr) {
			signal_flush_locked(x, 0, &flush, dead);
			if (sig == SIGCONT)
				__atomic_store_n(&x->jc_stop_dequeued, 0,
						 __ATOMIC_SEQ_CST);
		}
		x = x->thread_group_next;
	} while (task_ptr_ok(x) && x != start && ++guard < 1000000);
}

/* SIGCONT to the process `ldr' leads (pinned by the caller): every thread of
 * it in a job-control stop is resumed -- a trace stop is its tracer's to end.
 * Claimed under the lock trace stops are recorded under, in pinned batches
 * woken outside it.  Whether any thread was resumed. */
static bool sig_proc_resume(task_t *ldr)
{
	bool any = false;

	for (;;) {
		task_t *batch[TASK_GROUP_KILL_MAX];
		task_t *start, *x;
		int n = 0, guard = 0;
		bool more = false;
		uint64_t fl;

		spin_lock_irqsave(&g_task_list_lock, &fl);
		start = ldr->exit_counted ? ldr->group_live_thread : ldr;
		x = start;
		while (task_ptr_ok(x)) {
			if (x->state == TASK_STOPPED && !x->ptrace_stopped &&
			    !x->has_exited) {
				if (n == TASK_GROUP_KILL_MAX) {
					more = true;
					break;
				}
				if (sched_task_pin(x)) {
					if (sched_claim_wake(x, TASK_STOPPED))
						batch[n++] = x;
					else
						sched_task_unpin(x);
				}
			}
			x = x->thread_group_next;
			if (x == start || ++guard > 1000000)
				break;
		}
		spin_unlock_irqrestore(&g_task_list_lock, fl);

		for (int i = 0; i < n; i++) {
			sched_enqueue_ready(batch[i]);
			sched_task_unpin(batch[i]);
		}
		if (n)
			any = true;
		if (!more)
			break;
	}
	return any;
}

/* Get the thread chosen for a signal to its process going, for `what': out
 * of a sleep (never out of a stop: the signal waits for the continue), back
 * onto a run queue, or -- running on another processor --
 * interrupted, so that it takes the signal at its next return towards user
 * mode.  The current thread takes it on its own way out. */
static void sig_proc_wake(task_t *t, enum sig_proc_wake what)
{
	if (what == SIGP_NONE)
		return;
	/* The running task acts on the signal on its way out of the kernel.
	 * Not one caught between task_set_blocked() and the switch (a send
	 * from an interrupt that came in just then): it would go to sleep
	 * with the signal pending, until the next tick's sweep. */
	if (t == sched_current() && t->state == TASK_RUNNING)
		return;
	if (sched_claim_wake(t, TASK_BLOCKED)) {
		sched_enqueue_ready(t);
	} else if (what != SIGP_HANDLER && t->state == TASK_READY) {
		/* READY: it only has to get scheduled -- re-enqueued, a no-op
		 * when it is on its run queue, and the recovery of one that
		 * has fallen off every queue (see sched_kill_wake()). */
		sched_enqueue_ready(t);
	} else if (g_smp_initialized && t->state == TASK_RUNNING &&
		   t->on_cpu != this_cpu_id()) {
		smp_send_reschedule(t->on_cpu);
	}
}

/* With `own', the signal is queued with that entry, and *own is NULL then. */
static int sig_proc_send(task_t *member, int pid, int sig,
			 const siginfo_t *infop, pending_signal_t **own)
{
	pending_signal_t *node = NULL, *dead = NULL;
	task_t *ldr, *rep, *taker = NULL;
	enum sig_proc_wake what = SIGP_NONE;
	struct k_sigaction act;
	siginfo_t info;
	bool resume = false;
	uint64_t fl;
	int ret = 0;

	if (sig <= 0 || sig >= NSIG)
		return -EINVAL;
	if (infop)
		info = *infop;
	else
		sig_user_info(&info, sig, NULL);
	info.si_signo = sig;
	/* Every signal to the process that comes with a description keeps
	 * it: a realtime one is queued once per send, and any blocked one may
	 * be read with sigwaitinfo() or from a signalfd by any thread.
	 * Allocated before the lock; a standard signal already pending does
	 * not need it. */
	if (own)
		node = *own;
	else if (sig != SIGKILL && sig != SIGSTOP && infop)
		node = signal_node_alloc(sig, &info);

	spin_lock_irqsave(&g_task_list_lock, &fl);
	ldr = sig_proc_find_locked(member, pid);
	if (!ldr) {
		spin_unlock_irqrestore(&g_task_list_lock, fl);
		if (!own)
			signal_free_nodes(node);
		return -ESRCH;
	}
	rep = sched_signal_process_target_locked(ldr);
	/* A process that is ending, or whose threads have all gone, takes the
	 * signal and discards it -- the sender cannot know, and is entitled
	 * to success. */
	if (ldr->group_exiting || !task_ptr_ok(rep) || rep->has_exited ||
	    rep->state == TASK_ZOMBIE || !sched_task_pin(ldr)) {
		spin_unlock_irqrestore(&g_task_list_lock, fl);
		if (!own)
			signal_free_nodes(node);
		return 0;
	}

	if (sig == SIGKILL || sig == SIGSTOP) {
		/* At once, on the thread the process is represented by: the
		 * kill ends the whole process from there, and the stop is the
		 * one job control has always acted on. */
		bool pinned = sched_task_pin(rep);

		spin_unlock_irqrestore(&g_task_list_lock, fl);
		if (pinned) {
			sched_signal_task_info(rep, sig, &info);
			sched_task_unpin(rep);
		}
		sched_task_unpin(ldr);
		return 0;
	}

	/* The process's disposition, as it stands now (a copy). */
	task_sigaction_get(rep, sig, &act);

	/* init cannot be ended or stopped by a signal it has no handler for
	 * (see sched_signal_task_info()); a fault-class one still gets
	 * through. */
	if (ldr == g_init_task && act.sa_handler == SIG_DFL &&
	    (sig_default_action(sig) == SIG_DFL_TERM ||
	     sig_default_action(sig) == SIG_DFL_STOP))
		goto unlock;

	/* Ahead of the ignore check, deliberately: the disposition decides
	 * whether the ARRIVING signal is delivered, not whether the one it
	 * supersedes stays queued.  A program that ignores SIGCONT still has
	 * its pending stops cancelled by one, and is still resumed. */
	sig_proc_cancel_opposite_locked(ldr, sig, &dead);
	resume = sig == SIGCONT;

	{
		bool fatal = sig_proc_fatal(rep, sig, &act);
		int da = sig_default_action(sig);
		bool ignored = act.sa_handler == SIG_IGN ||
			       (act.sa_handler == SIG_DFL &&
				(da == SIG_DFL_IGN || da == SIG_DFL_CONT));

		taker = sched_signal_process_pick_locked(ldr, sig);
		/* An ignored signal a thread would take now is discarded.
		 * One that every thread blocks is kept: the disposition that
		 * counts is the one in force when it is finally taken, and a
		 * blocked signal is one somebody may mean to read --
		 * sigwait(), a signalfd. */
		if (ignored && taker)
			goto unlock;
		signal_queue_shared_locked(ldr, sig, &node);
		if (taker) {
			/* An exec waiting for the other threads to go is
			 * aborted by a signal that ends the process. */
			sched_exec_note_signal(taker, sig);
			if (act.sa_handler != SIG_DFL && act.sa_handler != SIG_IGN)
				what = SIGP_HANDLER;
			else if (fatal)
				what = SIGP_FATAL;
			else if (da == SIG_DFL_STOP)
				what = SIGP_STOP;
			else if (taker->tracer_pid != 0)
				/* Traced: whatever its default action, the
				 * signal is a delivery stop its tracer is to
				 * see now, not at the next tick. */
				what = SIGP_HANDLER;
			if (what == SIGP_NONE || !sched_task_pin(taker))
				taker = NULL;
		}
	}
unlock:
	spin_unlock_irqrestore(&g_task_list_lock, fl);

	/* A continue resumes the process even when it is ignored. */
	if (resume)
		sched_jc_continue(ldr);
	if (taker) {
		sig_proc_wake(taker, what);
		sched_task_unpin(taker);
	}
	/* sigwait()ers and signalfd readers and pollers of the process. */
	signal_proc_notify(ldr);
	sched_task_unpin(ldr);
	if (own)
		*own = node;
	else
		signal_free_nodes(node);
	signal_free_nodes(dead);
	return ret;
}

int sched_signal_process_info(task_t *member, int pid, int sig,
			      const siginfo_t *infop)
{
	return sig_proc_send(member, pid, sig, infop, NULL);
}

int sched_signal_process_node(int pid, int sig, pending_signal_t **node)
{
	return sig_proc_send(NULL, pid, sig, &(*node)->info, node);
}

int sched_signal_process_from(task_t *member, int pid, int sig,
			      task_t *sender)
{
	siginfo_t info;

	sig_user_info(&info, sig, sender);
	return sched_signal_process_info(member, pid, sig, &info);
}

/* kill()'s checks for the process `pid', then the signal (sig 0: the checks
 * alone).  0, -ESRCH or -EPERM. */
static int sig_pid_checked(int pid, int sig, task_t *sender)
{
	task_t *t;
	uint64_t fl;
	int r;

	spin_lock_irqsave(&g_task_list_lock, &fl);
	t = sched_find_task_by_id_locked((uint32_t)pid);
	if (t && (t->reaped || t->condemned || !sched_task_pin(t)))
		t = NULL;
	spin_unlock_irqrestore(&g_task_list_lock, fl);
	if (!t)
		return -ESRCH;
	r = t->privilege == TASK_KERNEL ? -EPERM : signal_permission(t, sig);
	if (r == 0 && sig != 0)
		sched_signal_process_from(NULL, pid, sig, sender);
	sched_task_unpin(t);
	return r;
}

/* kill(-1, sig): every process the caller is allowed to signal, except its
 * own, init and the kernel's own threads -- each PROCESS once, whatever
 * number of threads it has.  Returns 0 if at least one target was signalled,
 * -ESRCH if there were none. */
int sched_signal_all(task_t *sender, int sig)
{
#define MAX_BROADCAST_TARGETS 64
	int targets[MAX_BROADCAST_TARGETS];
	int count = 0, delivered = 0;
	int self = sender ? (sender->tgid ? sender->tgid : sender->id) : 0;
	uint64_t flags;

	spin_lock_irqsave(&g_task_list_lock, &flags);
	for (task_t *t = g_task_list_head; t && count < MAX_BROADCAST_TARGETS;
	     t = t->next) {
		int tgid = t->tgid ? t->tgid : t->id;
		int dup = 0;

		if (tgid == self || t == g_init_task ||
		    (g_init_task && t->group_leader == g_init_task))
			continue;
		if (t->state == TASK_ZOMBIE || t->privilege == TASK_KERNEL ||
		    t->reaped || t->condemned)
			continue;
		for (int i = 0; i < count && !dup; i++)
			dup = targets[i] == tgid;
		if (!dup)
			targets[count++] = tgid;
	}
	spin_unlock_irqrestore(&g_task_list_lock, flags);
	for (int i = 0; i < count; i++) {
		/* Same credential rule as a targeted kill; a process we may not
		 * signal is skipped rather than failing the whole call. */
		if (sig_pid_checked(targets[i], sig, sender) == 0)
			delivered++;
	}
	return delivered ? 0 : -ESRCH;
}

// Collect targets first to avoid holding task_list_lock during signal delivery
#define MAX_PGRP_TARGETS 32

/* Snapshot the processes in `pgid` (zombies and kernel threads are not
 * members for signalling purposes), by pid.  Delivery takes other locks, so it
 * runs with the task-list lock dropped, against this snapshot -- of pids, not
 * of task pointers, which nothing would keep valid meanwhile.
 *
 * ONE entry per process, not one per thread.  Every thread of a process
 * carries the same pgid, so taking every match sent ^C to each thread
 * separately: a program with four threads got four SIGINTs, and under a
 * debugger, four stops in a row.  A signal sent to a process group is sent to
 * each PROCESS once; which of its threads takes it is decided where it is
 * queued (sched_signal_process_info()).  A process whose leader has exited
 * while its threads live on is still found through them. */
static int pgrp_collect_targets(int pgid, int *out, int max)
{
	uint64_t flags;
	int count = 0;

	spin_lock_irqsave(&g_task_list_lock, &flags);
	for (task_t *t = g_task_list_head; t && count < max; t = t->next) {
		int tgid = t->tgid ? t->tgid : t->id;
		int dup = 0;

		if (t->pgid != pgid || t->state == TASK_ZOMBIE ||
		    t->privilege == TASK_KERNEL || t->reaped || t->condemned)
			continue;
		for (int i = 0; i < count && !dup; i++)
			dup = out[i] == tgid;
		if (!dup)
			out[count++] = tgid;
	}
	spin_unlock_irqrestore(&g_task_list_lock, flags);
	return count;
}

/*
 * Does process group `pgid' belong to session `sid'?
 *
 * The question tcsetpgrp(3) has to ask.  A terminal's foreground group must be
 * a group in the terminal's OWN session; pointing it at a group from another
 * session hands the terminal to processes that cannot use it and takes it away
 * from the ones that can -- Ctrl-C then goes to a program on a different
 * terminal, and everything still on this one is a background job that stops
 * the moment it reads.
 *
 * Three answers rather than two, deliberately.  A caller must be able to
 * distinguish "wrong session" -- which is an error -- from "no such group",
 * which this kernel cannot always tell apart from bookkeeping it has not
 * finished (a group whose members have all exited, a session id not yet
 * recorded).  Refusing on the second would break job control everywhere for
 * the sake of a check that is only meant to catch the first.
 *
 *    1  the group exists and has a member in this session
 *    0  no live member of that group was found at all
 *   -1  the group exists, and every member of it is in another session
 */
int sched_pgrp_in_session(int pgid, int sid)
{
	uint64_t flags;
	int found_any = 0;
	int found_here = 0;

	if (pgid <= 0 || sid <= 0)
		return 0;

	spin_lock_irqsave(&g_task_list_lock, &flags);
	for (task_t *t = g_task_list_head; t; t = t->next) {
		if (t->has_exited || t->pgid != pgid)
			continue;
		found_any = 1;
		if (t->sid == sid) {
			found_here = 1;
			break;
		}
	}
	spin_unlock_irqrestore(&g_task_list_lock, flags);

	if (found_here)
		return 1;
	return found_any ? -1 : 0;
}

/* Kernel-originated group signal: ^C/^Z on the tty, SIGTTIN/SIGTTOU on a
 * background tty access, SIGHUP on hangup.  These are the kernel's own signals
 * and are delivered unconditionally — the task that happens to be current when
 * the tty driver runs is not the sender, so a credential check here would be
 * meaningless as well as wrong.  A signal a user process asked for goes through
 * sched_signal_pgrp_checked() instead. */
void sched_signal_pgrp(int pgid, int sig)
{
	if (pgid <= 0)
		return;
	int targets[MAX_PGRP_TARGETS];
	int count = pgrp_collect_targets(pgid, targets, MAX_PGRP_TARGETS);
	/* Sent with no description: nothing may be allocated in the
	 * terminal's interrupt. */
	for (int i = 0; i < count; i++)
		sched_signal_process_info(NULL, targets[i], sig, NULL);
}

/* kill(2)'s group forms (pid == 0 and pid < -1).  Same credential rule as a
 * targeted kill, applied per member: a member we may not signal is skipped
 * rather than failing the whole call.  sig == 0 runs the checks and delivers
 * nothing, which is the existence/permission probe.
 * Returns 0 if at least one member was signalled, -EPERM if the group has
 * members but none of them were ours to signal, -ESRCH if it has none. */
int sched_signal_pgrp_checked(int pgid, int sig)
{
	if (pgid <= 0)
		return -ESRCH;
	int targets[MAX_PGRP_TARGETS];
	int count = pgrp_collect_targets(pgid, targets, MAX_PGRP_TARGETS);
	if (count == 0)
		return -ESRCH;
	int delivered = 0;
	for (int i = 0; i < count; i++) {
		if (sig_pid_checked(targets[i], sig, sched_current()) == 0)
			delivered++;
	}
	return delivered ? 0 : -EPERM;
}

int sched_pgid_exists(int pgid)
{
	if (pgid <= 0)
		return 0;
	uint64_t flags;
	spin_lock_irqsave(&g_task_list_lock, &flags);
	for (task_t *t = g_task_list_head; t; t = t->next) {
		if (t->pgid == pgid && t->state != TASK_ZOMBIE) {
			spin_unlock_irqrestore(&g_task_list_lock, flags);
			return 1;
		}
	}
	spin_unlock_irqrestore(&g_task_list_lock, flags);
	return 0;
}

// ============================================================================
// DEBUG DUMP
// ============================================================================

extern volatile uint64_t g_irq0_count;
extern volatile uint64_t g_total_irq_count;
extern uint64_t timer_ticks(void);

void sched_dump_tasks(struct tty *tty)
{
	static const char *state_names[] = { "READY", "RUN", "BLOCK", "STOP",
					     "ZOMBIE" };
	tty_printf(tty, "\n=== Debug Dump (Ctrl+D) ===\n");
	tty_printf(tty,
		   "Ticks: %llu  IRQ0: %llu  TotalIRQ: %llu  Schedules: %llu\n",
		   timer_ticks(), g_irq0_count, g_total_irq_count,
		   g_total_schedules);
	tty_printf(tty, "FreeMem: %llu KB  CPUs: %u\n", mm_get_free_pages() * 4,
		   percpu_get_online_count());

	// Per-CPU run queue stats - take locks to get consistent snapshot
	uint32_t online = percpu_get_online_count();
	for (uint32_t c = 0; c < online; c++) {
		percpu_t *cpu = percpu_get(c);
		if (cpu) {
			spin_lock(&cpu->runqueue_lock);
			int head_pid =
				cpu->runqueue_head ?
					((task_t *)cpu->runqueue_head)->id :
					-1;
			uint32_t rq_len = cpu->runqueue_length;
			uint64_t ctx_sw = cpu->context_switches;
			spin_unlock(&cpu->runqueue_lock);
			/* current task + why it may not be yielding to a queued
			 * READY head: in_ctx_sw stuck set makes sched_preempt bail
			 * on its first guard; need_resched=0 on a busy current
			 * means the timer hasn't asked to preempt it yet;
			 * rem_ticks is its remaining slice. */
			task_t *ct = cpu->current_task;
			tty_printf(
				tty,
				"  CPU%u: rq_len=%u ctx_sw=%llu head_pid=%d cur=%d in_ctxsw=%d nr=%d rem=%d\n",
				c, rq_len, ctx_sw, head_pid, ct ? ct->id : -1,
				cpu->in_context_switch,
				ct ? ct->need_resched : 0,
				ct ? ct->remaining_ticks : 0);
		}
	}

	tty_printf(
		tty,
		" TID  TGID PPID  CPU  State   onRQ  #Th  Ldr  lastRIP           userRIP           sp                waitCh\n");
	tty_printf(
		tty,
		"----  ---- ----  ---  ------  ----  ---  ---  ----------------  ----------------  ----------------  ----------------\n");

	/* Snapshot the task list while holding g_task_list_lock, then release
     * before calling tty_printf.  tty_write on a PTY slave calls
     * tty_wake_readers → sched_wake_channel which re-acquires
     * g_task_list_lock — holding it here would deadlock the system. */
	/* Allocate snapshot buffer sized to the current task count + slack for
     * any tasks created between the count read and the lock acquisition. */
	int snap_cap =
		__atomic_load_n(&g_task_list_count, __ATOMIC_RELAXED) + 16;
	struct {
		int id, tgid, ppid, on_cpu, on_rq, nr_threads;
		uint64_t last_rip, user_rip;
		void *wait_channel;
		void *sp; /* saved kernel sp: 0 == "committed to a CPU" — a READY
			   * task with sp==0 is the classic un-dispatchable strand */
		/* Job-control forensics: an un-reaped stop/continue event and
		 * the low pending-signal bits.  A STOPPED task with jc=0/0 and
		 * a parent asleep in waitpid is the exact fingerprint of a
		 * stop whose event went missing -- these three fields are what
		 * decide whether the child never recorded it or the parent
		 * lost the wake. */
		int jc_stop, jc_cont;
		uint32_t pend;
		/* Why a READY task at the head of a queue is not being run.
		 * `refus` counts consecutive times the pick refused it (see
		 * rq_note_sp0_refusal); `aff` is its CPU mask, 0 meaning any.
		 * A strand with refus climbing is being dequeued and put back;
		 * one with refus stuck at zero is never reaching the pick at
		 * all, and those are different bugs. */
		unsigned refus;
		uint64_t aff;
		uint8_t state;
		char is_leader, marker;
	} *snaps = slab_alloc((size_t)snap_cap * sizeof(*snaps));
	if (!snaps) {
		tty_printf(tty, "[sched_dump: out of memory]\n");
		return;
	}
	int nsnaps = 0;

	uint64_t flags;
	spin_lock_irqsave(&g_task_list_lock, &flags);
	task_t *cur = sched_current();
	for (task_t *t = g_task_list_head; t && nsnaps < snap_cap;
	     t = t->next) {
		snaps[nsnaps].id = t->id;
		snaps[nsnaps].tgid = t->tgid;
		snaps[nsnaps].ppid = sched_get_ppid(t);
		snaps[nsnaps].on_cpu = t->on_cpu;
		snaps[nsnaps].on_rq = t->on_rq;
		snaps[nsnaps].nr_threads =
			t->group_leader ? t->group_leader->nr_threads : 1;
		snaps[nsnaps].last_rip =
			t->preempt_frame ? t->preempt_frame->rip : 0;
		snaps[nsnaps].user_rip = t->syscall_rip;
		snaps[nsnaps].state = (uint8_t)t->state;
		snaps[nsnaps].wait_channel = t->wait_channel;
		snaps[nsnaps].sp = t->sp;
		snaps[nsnaps].is_leader = (t == t->group_leader) ? 'L' : '-';
		snaps[nsnaps].marker = (t == cur) ? '*' : ' ';
		snaps[nsnaps].jc_stop = t->jc_stop_signo;
		snaps[nsnaps].jc_cont = t->jc_continued;
		snaps[nsnaps].refus = t->sp0_refusals;
		snaps[nsnaps].aff = t->cpu_affinity;
		{
			kernel_sigset_t pend;

			signal_pending_union(t, &pend);
			snaps[nsnaps].pend = (uint32_t)pend.sig[0];
		}
		nsnaps++;
	}
	spin_unlock_irqrestore(&g_task_list_lock, flags);

	for (int i = 0; i < nsnaps; i++) {
		const char *sn = (snaps[i].state <= TASK_ZOMBIE) ?
					 state_names[snaps[i].state] :
					 "???";
		/* Of a user address, which may be of any user's program, only
		 * the offset in its page. */
		char rip[96];
		if ((int64_t)snaps[i].last_rip < 0)
			ksnprintf(rip, sizeof(rip), "%pS",
				  (void *)snaps[i].last_rip);
		else
			ksnprintf(rip, sizeof(rip), "%03llx",
				  snaps[i].last_rip & (PAGE_SIZE - 1));
		tty_printf(
			tty,
			"%c%3d  %4d %4d  %3u  %-6s  %4d  %3d   %c   %s  %03llx  %p  %p\n",
			snaps[i].marker, snaps[i].id, snaps[i].tgid,
			snaps[i].ppid, snaps[i].on_cpu, sn, snaps[i].on_rq,
			snaps[i].nr_threads, snaps[i].is_leader,
			rip, snaps[i].user_rip & (PAGE_SIZE - 1),
			(void *)snaps[i].sp, (void *)snaps[i].wait_channel);
		if (snaps[i].refus || snaps[i].aff)
			tty_printf(tty, "      refus=%u aff=%llx\n",
				   snaps[i].refus,
				   (unsigned long long)snaps[i].aff);
		if (snaps[i].jc_stop || snaps[i].jc_cont || snaps[i].pend)
			tty_printf(
				tty,
				"      jc_stop=%d jc_cont=%d pending=%08x\n",
				snaps[i].jc_stop, snaps[i].jc_cont,
				snaps[i].pend);
	}
	tty_printf(
		tty,
		"=======================================================================\n");
	/* Show ext4 I/O lock state — useful to detect orphaned-lock hangs
     * (e.g., a task killed while holding the mutex). */
	{
		extern volatile int ext4_io_locked;
		extern volatile int ext4_io_depth;
		extern volatile uint64_t ext4_io_owner;
		tty_printf(tty, "ext4 io_lock: held=%d depth=%d owner=%lld\n",
			   ext4_io_locked, ext4_io_depth,
			   (long long)ext4_io_owner);
	}
	/* Show USB MSD per-host lock states — ext4_io_lock is nested over
     * the host's io_locked; if a task dies mid-write both can orphan. */
	{
		for (int mi = 0; mi < USB_MSD_MAX_HOSTS; mi++) {
			usb_msd_host_t *m = &g_msd_hosts[mi];
			if (m->state != USB_MSD_HOST_FREE) {
				tty_printf(
					tty,
					"MSD[%d] io_lock: held=%d owner=%lld\n",
					mi, m->io_locked,
					(long long)m->io_owner);
			}
		}
	}
	slab_free(snaps);

	// Dump futex trace ring buffer for debugging missed wakeups
	// (only compiled in when FUTEX_TRACE_DEBUG is defined in futex.c)
	extern void futex_dump_trace(void);
	futex_dump_trace();
}

/* sched_print_tasks - lock-free task list dump to kprintf.
 * Called from kernel_oops/panic where locks may be broken.
 * Walks g_task_list_head without acquiring g_task_list_lock. */
void sched_print_tasks(void)
{
	static const char *snames[] = { "READY", "RUN", "BLOCK", "STOP",
					"ZOMBIE" };
	kprintf("Scheduler state (no lock):\n");
	int total = 0, running = 0, blocked = 0;
	task_t *t = g_task_list_head;
	while (t && total < 256) {
		const char *s = (t->state < 5) ? snames[t->state] : "?";
		if (t->state == TASK_RUNNING)
			running++;
		else if (t->state == TASK_BLOCKED)
			blocked++;
		kprintf("  [%d] tgid=%d %-12s %-8s cpu=%u rip=%pS\n", t->id,
			t->tgid, t->comm[0] ? t->comm : "(anon)", s, t->on_cpu,
			(void *)(t->preempt_frame ? t->preempt_frame->rip :
						    t->syscall_rip));
		t = t->next;
		total++;
	}
	kprintf("  total=%d running=%d blocked=%d\n", total, running, blocked);
}

// ============================================================================
// PREEMPTIVE SCHEDULING
// ============================================================================

int sched_need_resched(void)
{
	task_t *cur = sched_current();
	if (!cur)
		return 0;
	return cur->need_resched;
}

void sched_set_need_resched(task_t *t)
{
	if (t)
		t->need_resched = 1;
}

// Called from timer IRQ with interrupts disabled.
// no_stack_protector for the same reason as sched_schedule(): its context
// switch reassigns GS:104 to the preempted-in task mid-body.
__attribute__((no_stack_protector)) void sched_preempt(interrupt_frame_t *frame)
{
	if (!g_smp_initialized)
		return;

	percpu_t *cpu = this_cpu();

	// CRITICAL: If this CPU is between current_task update and ctx_switch_asm,
	// current_task already points to "next" but we are still on "prev"'s
	// kernel stack.  Preempting here would save the wrong RSP into next->sp,
	// permanently corrupting its saved stack pointer → triple fault later.
	if (cpu->in_context_switch)
		return;

	/* The preemption gate (percpu.h): the code this interrupt came out of
	 * must not lose the CPU now -- a firmware call running on a page
	 * table that is not any task's.  need_resched is left set, so the
	 * first interrupt exit after the gate opens switches. */
	if (cpu->preempt_count > 0)
		return;

	task_t *cur = cpu->current_task;
	if (!cur)
		return;

	/* Don't preempt the bootstrap task - it's handling critical init code.
	 *
	 * This cannot be relaxed: the bootstrap task is not a schedulable
	 * context.  It has no entry point and no stack of its own (sp = 0), and
	 * its canary belongs to the boot processor, so switching away from it
	 * puts it on a runqueue where it can be resumed -- or migrated -- as
	 * though it could run.
	 *
	 * It only has to hold until boot finishes: sched_bsp_park() then retires
	 * it and the boot processor becomes an ordinary one. */
	if (is_bootstrap_task(cur))
		return;

	// Try-lock to avoid deadlock if lock is already held
	uint64_t flags = local_irq_save();
	if (!spin_trylock(&cpu->runqueue_lock)) {
		local_irq_restore(flags);
		return;
	}

	cur->need_resched = 0;
	cur->preempt_frame = frame;

	// First, dequeue the next task to see what we're switching to
	task_t *next = rq_dequeue_locked(cpu);

	// If we dequeued ourselves (wake_channel enqueued cur while it was
	// still running), just stay on current — this is a normal race.
	if (next == cur) {
		cur->state = TASK_RUNNING;
		cur->remaining_ticks = SCHED_TIME_SLICE;
		cur->preempt_frame = NULL;
		spin_unlock(&cpu->runqueue_lock);
		local_irq_restore(flags);
		return;
	}

	// Check sp BEFORE enqueueing cur — fall through to idle if next is bad
	if (next && (next->sp == 0 ||
		     (next->state == TASK_ZOMBIE && !next->in_exit_path))) {
		if (!is_idle_task(next) &&
		    (next->in_exit_teardown ||
		     (next->state != TASK_ZOMBIE && !next->on_dead_queue)) &&
		    /* Not one that is RUNNING: it has finished switching on
		     * its own processor and is executing there, and it
		     * queues itself again at its next switch.  Put back here
		     * it was a running task on a run queue. */
		    next->state != TASK_RUNNING) {
			rq_note_sp0_refusal(next);
			rq_enqueue_locked(cpu, next);
		} else if (next->state == TASK_RUNNING) {
			/* A running task was on this queue: an enqueue that
			 * should not have happened.  Report where it came
			 * from. */
			rq_report_running_on_queue(cpu, next);
		}
		next = NULL;
	}

	/* Nothing else to run: the running task carries on with a fresh slice,
	 * whatever it was doing -- including publishing a blocked state on its
	 * way to the scheduler, which it then reaches by itself.  The idle task
	 * runs only when nothing else can. */
	if (!next) {
		if (sched_prev_runnable(cur, 1) &&
		    !sched_must_leave(cur, cpu->cpu_id)) {
			if (cur->state == TASK_READY)
				cur->state = TASK_RUNNING;
			cur->remaining_ticks = SCHED_TIME_SLICE;
			cur->preempt_frame = NULL;
			spin_unlock(&cpu->runqueue_lock);
			local_irq_restore(flags);
			return;
		}
		next = cpu->idle_task;
	}

	// If next is still cur (idle == cur??) or no next, stay on current
	if (!next || next == cur) {
		if (cur && !cur->has_exited) {
			cur->state = TASK_RUNNING;
			cur->remaining_ticks = SCHED_TIME_SLICE;
		}
		cur->preempt_frame = NULL;
		spin_unlock(&cpu->runqueue_lock);
		local_irq_restore(flags);
		return;
	}

	/* Preempted between publishing a blocked state and switching away:
	 * the task is still runnable -- a preemption takes the processor, it
	 * does not put the task to sleep -- so it goes back on the queue like
	 * any preempted task and finishes entering its wait when it next runs.
	 * Left off the queue it slept with nothing guaranteed to wake it: the
	 * event its wait re-checks for may already have come and gone while it
	 * was still publishing.  A waker that claimed it first has made it
	 * ready already. */
	if (cur->state == TASK_BLOCKED && sched_prev_runnable(cur, 1)) {
		task_state_t expected = TASK_BLOCKED;

		(void)__atomic_compare_exchange_n(&cur->state, &expected, TASK_READY, false,
						  __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
	}

	if (!next || next == cur || next->sp == 0) {
		if (cur && !cur->has_exited) {
			cur->remaining_ticks = SCHED_TIME_SLICE;
		}
		cur->preempt_frame = NULL;
		spin_unlock(&cpu->runqueue_lock);
		local_irq_restore(flags);
		return;
	}

	// We have a valid different task to switch to
	// Now enqueue current if it's runnable (not idle, not exited).
	// See rq_requeue_current_locked(): it may hand the task back for a
	// remote enqueue that cannot be done under this lock.
	/* Charge the outgoing task for its run, stamp the incoming one. */
	{
		uint64_t now = sched_clock();

		sched_update_curr(cpu, cur, now);
		next->exec_start = now;
	}
	task_t *requeue_remote = rq_requeue_current_locked(cpu, cur);

	next->remaining_ticks = SCHED_TIME_SLICE;
	/* A request for a switch is about the task that was running when it
	 * was made.  A task that asked for one on its way to sleep (a local
	 * wake, then blocking) still carries it; resumed here with it, it
	 * lost the processor at the very next interrupt, and every wakeup
	 * aimed at it meanwhile counted it as due off (sched_wakeup_preempts)
	 * and interrupted it again.  sched_schedule() and sched_run_ready()
	 * clear it for the task they switch to; so does this. */
	next->need_resched = 0;

	task_t *prev = cur;

	/* For rq_report_running_on_queue(). */
	prev->sched_off_tsc = timer_rdtsc();
	next->sched_run_tsc = prev->sched_off_tsc;
	next->sched_run_cpu = (int32_t)cpu->cpu_id;

	if (prev->state == TASK_RUNNING)
		prev->state = TASK_READY;
	next->state = TASK_RUNNING;
	g_preempt_count_total++;
	cpu->context_switches++;

	// Release lock but keep interrupts disabled through the switch
	spin_unlock(&cpu->runqueue_lock);

	if (requeue_remote)
		sched_enqueue_ready(requeue_remote);

	// Switch address space before updating current_task (same rationale as
	// sched_schedule — see the detailed comment there).
	switch_address_space(prev, next);

	// CR3 no longer holds prev's PML4 — now safe to hand off current_task.
	cpu->current_task = next;
	set_current(next);

	/* Install the incoming task's canary into GS:104 IMMEDIATELY after
     * publishing current_task = next, so there is no window where
     * current_task and GS:104 disagree.  IRQs are still off here
     * (sched_preempt was entered from a hardware interrupt), so the
     * window only matters if any code between this point and
     * ctx_switch_asm reads the canary — but keeping them in lockstep
     * is the simplest invariant. */
	this_cpu()->stack_canary = next->stack_canary;

	// CRITICAL SMP FIX: Save zombie pointer in per-CPU data BEFORE the switch.
	// Do NOT queue yet — we are still on prev's kernel stack.
	// Flush any leftover deferred_zombie first (see sched_schedule comment).
	/* Not while it is still executing its exit path: it is a ZOMBIE from the
	 * first line of that path, but handing it to the reaper here would queue
	 * a task that still has work to do.  The next switch-away after it parks
	 * queues it, which is the same place minus the race. */
	if (prev->state == TASK_ZOMBIE && prev->exit_signal == 0 &&
	    !prev->in_exit_path) {
		if (this_cpu()->deferred_zombie) {
			dead_thread_queue(this_cpu()->deferred_zombie);
		}
		this_cpu()->deferred_zombie = prev;
	}

	/* SMP double-run guard — zero next->sp before switching; see the
     * detailed comment in sched_schedule().  Prevents another CPU from
     * resuming a task while this CPU is still on its kernel stack. */
	next->sp0_refusals = 0; /* it is running: the refusal run ends here */
	uint64_t *next_sp = next->sp;
	next->sp = 0;
	/* Hand the FPU and the debug registers over with the rest of the
	 * context.  A watchpoint belongs to the program being debugged, not to
	 * the core it happens to be on. */
	task_fpu_save(prev);
	task_fpu_restore(next);
	task_debugreg_switch(prev, next);
	spin_debug_switch(prev, next);
	ctx_switch_asm(&prev->sp, next_sp);

	// Resumed from timer preemption. IF is left at 0 — the interrupt
	// epilogue (iretq in irq_common_stub) restores the correct RFLAGS
	// for this task when it exits the interrupt frame.
	//
	// CRITICAL: Always clear in_context_switch.  We don't know which
	// scheduling function originally suspended the task we just resumed;
	// if it was sched_schedule or sched_run_ready, they set the flag on
	// this CPU before ctx_switch_asm.  Leaving it set would permanently
	// block all future preemptions on this CPU.
	this_cpu()->in_context_switch = 0;
	task_t *resumed = sched_current();
	if (resumed)
		resumed->preempt_frame = NULL;

	// Queue deferred zombie now that we are on a safe stack.
	// NOTE: Do NOT call dead_thread_reap() here!  sched_preempt runs in
	// interrupt context (IRQs disabled by hardware on entry to the timer/IPI
	// handler).  dead_thread_reap → sched_remove_task → smp_tlb_shootdown_sync
	// sends IPIs and waits for remote acks.  If another CPU already holds
	// g_tlb_shootdown_lock and is waiting for *us* to ack its TLB shootdown,
	// we deadlock: we can't ack (IRQs off) and it can't release the lock
	// (waiting for our ack).  Reaping is deferred to the next voluntary
	// sched_schedule / sched_run_ready which runs with IRQs enabled.
	if (this_cpu()->deferred_zombie) {
		dead_thread_queue(this_cpu()->deferred_zombie);
		this_cpu()->deferred_zombie = NULL;
	}
}

// ============================================================================
// SMP INTEGRATION
// ============================================================================

// Called by smp_init() after per-CPU data is set up on BSP.
// Migrates existing tasks from the pre-SMP global state to per-CPU structures.
void sched_enable_smp(void)
{
	percpu_t *bsp = this_cpu();

	// Set BSP's current_task
	bsp->current_task = g_current;
	set_current(g_current);

	// Set BSP's idle task
	bsp->idle_task = &g_idle_task;
	g_idle_task.on_cpu = 0;

	// Initialize syscall_kernel_rsp for BSP
	// This is critical for syscall handling in SMP mode
	bsp->syscall_kernel_rsp = tss_get_kernel_stack();
	// Capture the pristine value while TSS RSP0 is still the BSP's own
	// static interrupt stack (no user task has run yet).
	g_kernel_task_krsp[bsp->cpu_id] = bsp->syscall_kernel_rsp;

	// Enqueue all READY tasks (except idle and bootstrap) to CPU 0's run queue
	for (task_t *t = g_task_list_head; t; t = t->next) {
		if (t->state == TASK_READY && !is_idle_task(t) &&
		    !is_bootstrap_task(t)) {
			t->on_cpu = 0;
			uint64_t flags;
			spin_lock_irqsave(&bsp->runqueue_lock, &flags);
			rq_enqueue_locked(bsp, t);
			spin_unlock_irqrestore(&bsp->runqueue_lock, flags);
		}
	}

	g_smp_initialized = 1;
	kprintf("Scheduler: SMP mode enabled (per-CPU run queues active)\n");
}

int sched_is_smp(void)
{
	return g_smp_initialized;
}

// Initialize per-CPU scheduler for an AP.
// Creates idle task, sets current_task, enables scheduling on that CPU.
void sched_init_ap(uint32_t cpu_id)
{
	if (cpu_id == 0 || cpu_id >= MAX_AP_IDLE)
		return;

	percpu_t *cpu = this_cpu();

	// Allocate idle task + stack for this AP.  The AP idle loop runs IRQ +
	// softirq (network RX) + scheduler chains on this stack in ring 0 (the IRQ
	// stub does not switch stacks for CPL==0), so it needs the same size and
	// guard page as a real task kernel stack — a 4 KB unguarded stack
	// silently overflowed under load (see g_idle_stack comment).
	g_ap_idle_stacks[cpu_id] =
		(uint8_t *)mm_alloc_guarded_kstack(KERNEL_STACK_SIZE);
	if (!g_ap_idle_stacks[cpu_id]) {
		kprintf("sched_init_ap: failed to allocate idle stack for CPU %u\n",
			cpu_id);
		return;
	}

	task_t *idle = (task_t *)kalloc(sizeof(task_t));
	if (!idle) {
		mm_free_guarded_kstack(g_ap_idle_stacks[cpu_id],
				       KERNEL_STACK_SIZE);
		g_ap_idle_stacks[cpu_id] = NULL;
		kprintf("sched_init_ap: failed to allocate idle task for CPU %u\n",
			cpu_id);
		return;
	}

	// Set up idle task kernel stack
	uint64_t *sp =
		(uint64_t *)(g_ap_idle_stacks[cpu_id] + KERNEL_STACK_SIZE);
	sp = (uint64_t *)((uint64_t)sp & ~0xFUL);
	*(--sp) = 0; // the trampoline's return address: see sched_add_kthread
	*(--sp) = (uint64_t)task_trampoline;
	// RFLAGS for ctx_switch_asm's popfq.  IF MUST be set — this is the AP idle
	// task: task_trampoline calls idle_entry directly (no post-switch sti), and
	// idle_entry hlt's.  With IF clear the AP would hlt forever and never wake.
	*(--sp) = 0x202; // RFLAGS: reserved bit 1 + IF
	*(--sp) = 0; // rbp
	*(--sp) = 0; // rbx
	*(--sp) = 0; // r12
	*(--sp) = 0; // r13
	*(--sp) = 0; // r14
	*(--sp) = 0; // r15

	mm_memset(idle, 0, sizeof(task_t));
	/* Stamp AFTER the zeroing wipes the struct -- stamping at kalloc time
	 * was erased right here, and every new task was then refused by the
	 * enqueue liveness gate (boot hung with "magic 0" warnings). */
	idle->alive_magic = TASK_MAGIC_ALIVE;
	idle->sp = sp;
	idle->pml4 = NULL;
	idle->entry = idle_entry;
	idle->arg = NULL;
	idle->state = TASK_RUNNING; // Start as running (AP's initial task)
	idle->privilege = TASK_KERNEL;
	idle->id = sched_alloc_task_id();
	task_init_common(idle);
	/* The AP idle task is "already running": we set it current just below and
     * the AP falls straight into the idle loop on its own kernel stack.  Those
     * initial frames are therefore built with %gs:104 == this CPU's PER-CPU
     * canary, NOT the fresh random canary task_init_common() just assigned.
     * Inherit the per-CPU canary so that when the idle task is later resumed
     * through a normal context switch — which installs idle->stack_canary into
     * %gs:104 — the bringup frames' epilogue checks still match.  This mirrors
     * the bootstrap-task handling in sched_init().  Without it the first
     * preempt of an AP idle task trips a spurious __stack_chk_fail, seen as a
     * rare "KERNEL STACK SMASH" on a kernel idle/N task under heavy SMP load
     * (two different but valid canaries: frame holds the per-CPU value, GS:104
     * holds the random per-task value). */
	idle->stack_canary = cpu->stack_canary;
	/* The stack it runs on is the one the processor started with. */
	idle->kthread_stack = smp_ap_stack(cpu_id, &idle->kthread_stack_size);
	idle->on_cpu = cpu_id;
	// Name the AP idle task (conventional Unix naming: kernel idle/N)
	{
		char name[32] = "kernel idle/";
		int pos = 12; /* length of "kernel idle/" */
		if (cpu_id >= 10)
			name[pos++] = '0' + (cpu_id / 10);
		name[pos++] = '0' + (cpu_id % 10);
		name[pos] = '\0';
		for (int i = 0; i <= pos; i++)
			idle->comm[i] = name[i];
	}

	g_ap_idle_tasks[cpu_id] = idle;

	// Add idle task to global list
	uint64_t flags;
	spin_lock_irqsave(&g_task_list_lock, &flags);
	task_list_add(idle);
	spin_unlock_irqrestore(&g_task_list_lock, flags);

	// Set as this CPU's idle task and current task
	cpu->idle_task = idle;
	cpu->current_task = idle;
	set_current(idle);

	// Initialize syscall_kernel_rsp for this AP's kernel task
	// This is critical: without this, syscalls on this CPU before any
	// context switch would use an invalid (zero) kernel stack pointer
	cpu->syscall_kernel_rsp = tss_get_kernel_stack();
	// Capture the pristine value while TSS RSP0 is still this AP's own
	// static interrupt stack (no user task has run on this CPU yet).
	g_kernel_task_krsp[cpu->cpu_id] = cpu->syscall_kernel_rsp;

	kprintf("Scheduler: CPU %u initialized (idle task PID %d)\n", cpu_id,
		idle->id);
}

// ============================================================================
// LOAD BALANCING
// ============================================================================

// Pull-based load balancer.
// Called periodically from the timer on each CPU (or just BSP).
// Finds the busiest CPU and pulls one task from it to the calling CPU.
void sched_load_balance(void)
{
	if (!g_smp_initialized)
		return;

	uint32_t online = percpu_get_online_count();
	if (online <= 1)
		return;

	uint32_t my_cpu = this_cpu_id();
	percpu_t *me = this_cpu();
	uint32_t my_len = me->runqueue_length;

	// Find busiest CPU
	uint32_t busiest_cpu = my_cpu;
	uint32_t busiest_len = my_len;
	for (uint32_t c = 0; c < online; c++) {
		if (c == my_cpu)
			continue;
		percpu_t *cpu = percpu_get(c);
		if (cpu && cpu->runqueue_length > busiest_len) {
			busiest_len = cpu->runqueue_length;
			busiest_cpu = c;
		}
	}

	// Pull if busiest has at least 1 more task than us
	if (busiest_cpu == my_cpu || busiest_len < my_len + 1)
		return;

	// Pull one task from the busiest CPU
	percpu_t *src = percpu_get(busiest_cpu);
	if (!src)
		return;

	// Lock ordering: always lock lower CPU ID first to prevent deadlock
	uint64_t flags;
	percpu_t *first = (my_cpu < busiest_cpu) ? me : src;
	percpu_t *second = (my_cpu < busiest_cpu) ? src : me;

	spin_lock_irqsave(&first->runqueue_lock, &flags);
	spin_lock(&second->runqueue_lock);

	// Re-check imbalance under locks (might have changed)
	if (src->runqueue_length < me->runqueue_length + 1) {
		spin_unlock(&second->runqueue_lock);
		spin_unlock_irqrestore(&first->runqueue_lock, flags);
		return;
	}

	// Find a migratable task:
	// - Must be READY state (not RUNNING - could be current on source CPU)
	// - Not idle or bootstrap
	// - User task (kernel tasks may have CPU affinity)
	// - Must be allowed to run on destination CPU (check cpu_affinity)
	task_t *prev_rq = NULL;
	task_t *migrate = NULL;
	for (task_t *t = src->runqueue_head; t; t = t->rq_next) {
		// Check affinity: 0 means all CPUs allowed, otherwise check bitmask
		bool affinity_ok = (t->cpu_affinity == 0) ||
				   (t->cpu_affinity & (1ULL << my_cpu));

		/* Never one still on its processor.  READY does not mean off
		 * the CPU: a task woken while it is still on its processor --
		 * between publishing a sleep and switching away -- is queued
		 * there READY and is found again by the switch it is in the
		 * middle of (sched_enqueue_ready).  Stolen from that queue it
		 * was handed to this processor while still running on the
		 * other one: its owner rewritten under it, a running task on
		 * a foreign run queue, refused and requeued there until its
		 * own processor set it RUNNING -- the "running task on a run
		 * queue" report.  Current on the source, or its stack still in
		 * use (sp == 0: running, or still switching off it), it stays
		 * where it is. */
		bool on_its_cpu = src->current_task == t ||
				  __atomic_load_n(&t->sp, __ATOMIC_ACQUIRE) == 0;

		if (!is_idle_task(t) && !is_bootstrap_task(t) &&
		    t->privilege == TASK_USER && t->state == TASK_READY &&
		    affinity_ok && !on_its_cpu) {
			migrate = t;
			break;
		}
		prev_rq = t;
	}

	if (!migrate) {
		spin_unlock(&second->runqueue_lock);
		spin_unlock_irqrestore(&first->runqueue_lock, flags);
		return;
	}

	// Remove from source run queue
	if (prev_rq) {
		prev_rq->rq_next = migrate->rq_next;
	} else {
		src->runqueue_head = migrate->rq_next;
	}
	if (src->runqueue_tail == migrate) {
		src->runqueue_tail = prev_rq;
	}
	migrate->rq_next = NULL;
	migrate->on_rq = false;
	src->runqueue_length--;

	// Update on_cpu BEFORE adding to destination queue
	// Both locks are held, so no race with scheduler
	migrate->on_cpu = my_cpu;
	migrate->vruntime += me->min_vruntime - src->min_vruntime;

	// Add to our run queue
	rq_enqueue_locked(me, migrate);

	spin_unlock(&second->runqueue_lock);
	spin_unlock_irqrestore(&first->runqueue_lock, flags);
}

// ============================================================================
// CPU FEATURE DETECTION
// ============================================================================

// Global CPU extended features (detected at boot)
uint32_t g_cpu_features_ext = 0;

// Detect extended CPU features (CPUID leaf 7)
void detect_cpu_features_ext(void)
{
	uint32_t eax, ebx, ecx, edx;

	// Check if CPUID leaf 7 is supported
	eax = 0;
	__asm__ volatile("cpuid"
			 : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx)
			 : "a"(eax));
	if (eax < 7) {
		return; // Leaf 7 not supported
	}

	// Query CPUID leaf 7, subleaf 0
	eax = 7;
	ecx = 0;
	__asm__ volatile("cpuid"
			 : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx)
			 : "a"(eax), "c"(ecx));

	// FSGSBASE: bit 0 of EBX
	if (ebx & (1 << 0)) {
		g_cpu_features_ext |= CPU_FEATURE_FSGSBASE;
	}
}

// Check if FSGSBASE instructions are supported
bool cpu_has_fsgsbase(void)
{
	return (g_cpu_features_ext & CPU_FEATURE_FSGSBASE) != 0;
}

// Enable FSGSBASE if supported (must be called on each CPU)
void enable_fsgsbase(void)
{
	if (!cpu_has_fsgsbase())
		return;

	// Set CR4.FSGSBASE (bit 16)
	uint64_t cr4;
	__asm__ volatile("mov %%cr4, %0" : "=r"(cr4));
	cr4 |= (1ULL << 16);
	__asm__ volatile("mov %0, %%cr4" : : "r"(cr4));
}

// ============================================================================
// THREAD GROUP MANAGEMENT
// ============================================================================

// Initialize a task as a thread group leader (its own group of 1)
void thread_group_init(task_t *leader)
{
	if (!leader)
		return;

	leader->tgid = leader->id;
	leader->group_leader = leader;
	leader->thread_group_next = leader; // Circular list: points to self
	leader->thread_group_prev = leader;
	leader->nr_threads = 1;
	leader->group_ref = 0;
	leader->destroy_deferred = false;
	leader->exit_signal = SIGCHLD; // Process exit sends SIGCHLD to parent
	leader->group_exiting = false;
	leader->group_exit_code = 0;
	task_group_exec_fields_reset(leader);
}

/* The exec and exit-accounting fields of a task that is just being made, or
 * just being made a leader: nothing in flight, nothing killed, no exec. */
static void task_group_exec_fields_reset(task_t *t)
{
	t->group_term_sig = 0;
	t->group_exec_task = NULL;
	t->group_live_thread = NULL;
	t->group_fatal_sig = 0;
	t->group_exit_inflight = 0;
	t->exit_counted = 0;
	t->exit_parked = false;
	t->dethread_victim = false;
	t->dethread_kicked = false;
	t->dethread_unreported = false;
	t->proc_dead_utime_us = 0;
	t->proc_dead_stime_us = 0;
	t->proc_child_utime_us = 0;
	t->proc_child_stime_us = 0;
}

/* Make `thread' a member of `leader's group, without linking it into the ring
 * yet: the fields every new thread needs before anything may follow its
 * group_leader pointer.  thread_group_link_locked() publishes it. */
void thread_group_prepare(task_t *leader, task_t *thread)
{
	if (!leader || !thread)
		return;

	// Thread inherits leader's tgid
	thread->tgid = leader->tgid;
	thread->group_leader = leader;
	/* A new thread's task_t is memcpy'd from the caller's, so it arrives
	 * carrying the caller's group bookkeeping.  A thread holds no group
	 * references of its own and is never a leader, so clear both rather
	 * than leave a leader's counters on a non-leader. */
	thread->group_ref = 0;
	thread->destroy_deferred = false;
	thread->exit_signal = 0; // Threads don't send signals on exit
	thread->group_exiting = false;
	thread->group_exit_code = 0;
	thread->nr_threads = 0;
	task_group_exec_fields_reset(thread);
	thread->thread_group_next = thread;
	thread->thread_group_prev = thread;
}

/* Link a prepared thread into its leader's ring.  Caller holds
 * g_task_list_lock.  Refused (-EINTR) while the process is ending or one of
 * its threads is killing the others to exec, and when the creating thread has
 * itself been killed: a thread added then would outlive the kill that was
 * meant to take every thread, or run on in an address space that is about to
 * be replaced. */
int thread_group_link_locked(task_t *leader, task_t *thread, task_t *creator)
{
	if (!leader || !thread)
		return -EINVAL;
	if (leader->group_exiting || leader->group_exec_task ||
	    (creator && sigismember_k(&creator->signals.pending, SIGKILL)))
		return -EINTR;

	/* Inserted after a member of the live ring.  That is the leader while
	 * it is one; a leader that has exited while its threads live on is
	 * out of the ring and linked to itself, and a thread put next to it
	 * would make a second ring of the two that no walk over the live
	 * threads (a kill, a group stop, an exec) ever reaches.  The creator
	 * is in the middle of clone, so it is still a member; failing that,
	 * the thread standing in for the leader.  The counts stay on the
	 * leader either way. */
	task_t *at = leader;

	if (leader->exit_counted) {
		at = creator;
		if (!at || at->exit_counted || at->group_leader != leader) {
			WARN_ON_ONCE(creator != NULL);
			at = leader->group_live_thread;
		}
		if (!at)
			return -EINTR;
	}
	/* The process-wide values a setter changes for every thread under
	 * this lock: taken from a live member in the same step, so a change
	 * made between the clone's copy of its creator and now is not lost
	 * on the new thread. */
	mm_memcpy(thread->rlim, at->rlim, sizeof(thread->rlim));
	thread->oom_score_adj =
		__atomic_load_n(&at->oom_score_adj, __ATOMIC_RELAXED);
	thread->oom_score_adj_min =
		__atomic_load_n(&at->oom_score_adj_min, __ATOMIC_RELAXED);
	thread->thread_group_next = at->thread_group_next;
	thread->thread_group_prev = at;
	at->thread_group_next->thread_group_prev = thread;
	at->thread_group_next = thread;
	leader->nr_threads++;
	/* The structure reference, held until this thread's task_t is freed —
	 * see the group_ref comment in struct task. */
	leader->group_ref++;
	return 0;
}

/* Remove a thread from its thread group.  True if it was the last one: the
 * process has ended with it.
 *
 * From here until exit_release_done() the thread is counted in its leader's
 * group_exit_inflight: out of the ring, but still able to touch the address
 * space and the descriptor table, which an exec waiting for the group to empty
 * has to know about (sched_exec_de_thread()). */
bool thread_group_remove(task_t *thread)
{
	bool group_dead, jc_last = false;
	int jc_signo = 0;

	if (!thread || !thread->group_leader)
		return false;

	task_t *leader = thread->group_leader;

	uint64_t flags;
	spin_lock_irqsave(&g_task_list_lock, &flags);

	/* Once only: a second removal would count the group down twice. */
	if (thread->exit_counted) {
		spin_unlock_irqrestore(&g_task_list_lock, flags);
		return false;
	}
	thread->exit_counted = 1;
	__atomic_add_fetch(&leader->group_exit_inflight, 1, __ATOMIC_SEQ_CST);

	/* A thread asked to join a group stop that leaves instead is one
	 * fewer to wait for: the stop may be complete now, and its parent
	 * told (below, without the lock) -- left waiting for it, the process
	 * would never count as stopped. */
	if (jc_owes_locked(thread, leader)) {
		jc_signo = leader->jc_gstop_signo;
		jc_last = jc_count_locked(thread, leader);
	}
	thread->jc_stop_pending = 0;

	/* The thread a signal to the process goes to once the leader is gone
	 * from the ring: the leader's neighbour when the leader leaves first,
	 * the next one along when that one leaves, nobody when the last does.
	 * Updated under g_dead_thread_lock as well, which is what a reader
	 * that cannot take this lock pins it under (see group_live_thread). */
	{
		task_t *next = thread->thread_group_next;
		uint64_t gfl;

		spin_lock_irqsave(&g_dead_thread_lock, &gfl);
		if (thread == leader)
			leader->group_live_thread = next != thread ? next : NULL;
		else if (leader->group_live_thread == thread)
			leader->group_live_thread =
				(next != thread && next != leader) ? next :
								     NULL;
		spin_unlock_irqrestore(&g_dead_thread_lock, gfl);
	}

	/* Its processor time becomes the process's dead time in the same step
	 * that takes it out of the ring the live threads are summed over, so
	 * the process's total never goes back (task_proc_cputime()).  Not the
	 * leader's: its task_t stays for as long as the process does, and is
	 * counted directly. */
	if (thread != leader) {
		leader->proc_dead_utime_us += thread->utime_us;
		leader->proc_dead_stime_us += thread->stime_us;
	}

	// Remove from circular list
	thread->thread_group_prev->thread_group_next =
		thread->thread_group_next;
	thread->thread_group_next->thread_group_prev =
		thread->thread_group_prev;

	// Decrement thread count in leader
	if (leader->nr_threads > 0) {
		leader->nr_threads--;
	}
	group_dead = leader->nr_threads == 0;

	/* The leader is NOT replaced when it leaves first, and must not be.
	 *
	 * A group leader that exits while its threads run stays a zombie: it
	 * is the task carrying the tgid, the task ps shows as the process, and
	 * the task the parent reaps.  sched_mark_task_exited() is built around
	 * that -- a leader with threads left sets should_notify_parent = false,
	 * and the LAST thread to leave calls sched_notify_parent_of_exit() on
	 * the leader's behalf.
	 *
	 * Promoting a successor here (which this briefly did, to stop a freed
	 * leader being dereferenced) repointed every thread's group_leader at
	 * the new task while the zombie the parent had to reap was still the
	 * old one.  Nothing then notified anybody about it, and every run of a
	 * threaded program left a permanent zombie behind.
	 *
	 * The freed-leader problem it was trying to solve is a LIFETIME
	 * problem: the leader's task_t must not be freed while any thread
	 * still refers to it.  Repointing the references away is not a fix for
	 * that, and it breaks the exit protocol.  That lifetime is now held by
	 * leader->group_ref (see struct task and sched_remove_task): the
	 * structure survives until the last thread's task_t is freed, which is
	 * why nr_threads may safely fall to zero here while threads are still
	 * mid-teardown and still reading the leader. */

	// Clear thread's group links
	thread->thread_group_next = thread;
	thread->thread_group_prev = thread;

	spin_unlock_irqrestore(&g_task_list_lock, flags);
	/* (Not for a process that has just ended with it: its exit is the
	 * news.) */
	if (jc_last && !group_dead)
		jc_tell_parent(leader, jc_signo, 1);
	return group_dead;
}

void task_proc_cputime(task_t *t, uint64_t *utime_us, uint64_t *stime_us)
{
	uint64_t u = 0, st = 0, fl;
	task_t *ldr, *start;
	int guard = 0;

	if (t) {
		spin_lock_irqsave(&g_task_list_lock, &fl);
		ldr = t->group_leader ? t->group_leader : t;
		/* The leader's own, live or gone, and the threads that have
		 * gone; then every thread still in the ring.  The ring is
		 * entered from the leader while it is a member, from the
		 * thread that stands in for it once it has left (a leader
		 * that exited while its threads live on). */
		u = ldr->proc_dead_utime_us + ldr->utime_us;
		st = ldr->proc_dead_stime_us + ldr->stime_us;
		start = ldr->exit_counted ? ldr->group_live_thread : ldr;
		if (start) {
			task_t *x = start;

			do {
				if (x != ldr) {
					u += x->utime_us;
					st += x->stime_us;
				}
				x = x->thread_group_next;
			} while (x && x != start && ++guard < 1000000);
		}
		spin_unlock_irqrestore(&g_task_list_lock, fl);
	}
	if (utime_us)
		*utime_us = u;
	if (stime_us)
		*stime_us = st;
}

void task_proc_child_cputime(task_t *t, uint64_t *utime_us,
			     uint64_t *stime_us)
{
	uint64_t u = 0, st = 0, fl;

	if (t) {
		task_t *ldr = t->group_leader ? t->group_leader : t;

		spin_lock_irqsave(&g_task_list_lock, &fl);
		u = ldr->proc_child_utime_us;
		st = ldr->proc_child_stime_us;
		spin_unlock_irqrestore(&g_task_list_lock, fl);
	}
	if (utime_us)
		*utime_us = u;
	if (stime_us)
		*stime_us = st;
}

void task_proc_reaped_child(task_t *parent, task_t *child, uint64_t *utime_us,
			    uint64_t *stime_us)
{
	uint64_t cu, cs, gu, gs, fl;

	/* The child's process has ended: every thread of it has left the
	 * ring and been folded in, so this is its final total. */
	task_proc_cputime(child, &cu, &cs);
	task_proc_child_cputime(child, &gu, &gs);
	cu += gu;
	cs += gs;
	if (parent) {
		task_t *ldr = parent->group_leader ? parent->group_leader :
						     parent;

		spin_lock_irqsave(&g_task_list_lock, &fl);
		ldr->proc_child_utime_us += cu;
		ldr->proc_child_stime_us += cs;
		spin_unlock_irqrestore(&g_task_list_lock, fl);
	}
	if (utime_us)
		*utime_us = cu;
	if (stime_us)
		*stime_us = cs;
}

// Get number of threads in a thread group
int thread_group_count(task_t *task)
{
	if (!task || !task->group_leader)
		return 1;
	return task->group_leader->nr_threads;
}

// ============================================================================
// SHARED STRUCTURE MANAGEMENT: mm_struct
// ============================================================================

// Create a new mm_struct with an existing PML4
mm_struct_t *mm_struct_create(uint64_t *pml4)
{
	mm_struct_t *mm = (mm_struct_t *)kalloc(sizeof(mm_struct_t));
	if (!mm)
		return NULL;

	MM_LEAK_INC(g_mm_created);
	mm->pml4 = pml4;
	mm->refcount = 1;
	spinlock_init(&mm->lock, "mm");
	mm->brk_start = 0;
	mm->brk = 0;
	mm->mmap_base = 0;
	mm->mmap_regions = NULL;
	mm->mmap_count = 0;
	mm->mmap_capacity = 0;

	return mm;
}

// Clone an mm_struct (for fork - creates COW copy of address space)
mm_struct_t *mm_struct_clone(mm_struct_t *src)
{
	if (!src)
		return NULL;

	uint64_t flags;
	spin_lock_irqsave(&src->lock, &flags);

	// Clone the address space with COW
	uint64_t *new_pml4 = mm_clone_address_space(src->pml4);
	if (!new_pml4) {
		spin_unlock_irqrestore(&src->lock, flags);
		return NULL;
	}

	mm_struct_t *mm = (mm_struct_t *)kalloc(sizeof(mm_struct_t));
	if (!mm) {
		mm_destroy_address_space(new_pml4);
		spin_unlock_irqrestore(&src->lock, flags);
		return NULL;
	}

	mm->pml4 = new_pml4;
	mm->refcount = 1;
	spinlock_init(&mm->lock, "mm");
	mm->brk_start = src->brk_start;
	mm->brk = src->brk;
	mm->mmap_base = src->mmap_base;

	// Clone mmap regions array if present
	if (src->mmap_regions && src->mmap_count > 0) {
		mm->mmap_regions = (mmap_region_t *)kalloc(
			src->mmap_capacity * sizeof(mmap_region_t));
		if (mm->mmap_regions) {
			mm_memcpy(mm->mmap_regions, src->mmap_regions,
				  src->mmap_count * sizeof(mmap_region_t));
			mm->mmap_count = src->mmap_count;
			mm->mmap_capacity = src->mmap_capacity;
		}
	} else {
		mm->mmap_regions = NULL;
		mm->mmap_count = 0;
		mm->mmap_capacity = 0;
	}

	spin_unlock_irqrestore(&src->lock, flags);
	return mm;
}

// Increment mm_struct reference count
void mm_struct_get(mm_struct_t *mm)
{
	if (!mm)
		return;
	__atomic_fetch_add(&mm->refcount, 1, __ATOMIC_SEQ_CST);
}

// Decrement mm_struct reference count, free if it reaches 0
void mm_struct_put(mm_struct_t *mm)
{
	if (!mm)
		return;

	int old = __atomic_fetch_sub(&mm->refcount, 1, __ATOMIC_SEQ_CST);
	if (old == 1) {
		// Last reference - free the address space
		// CRITICAL: TLB shootdown BEFORE destroying address space!
		// Other CPUs may still have stale TLB entries pointing to pages
		// we're about to free. Without this, those CPUs could access
		// freed/reallocated memory causing corruption or triple faults.
		//
		/* Only the CPUs actually running a thread of this address space
		 * can hold its translations, and by the time its last reference
		 * goes there are no such threads left -- so this normally sends
		 * no interrupts at all, where the broadcast form interrupted
		 * every CPU and waited for each to answer. */
		if (smp_is_enabled() && mm->pml4) {
			smp_tlb_shootdown_mm_sync(virt_to_phys(mm->pml4));
		} else if (smp_is_enabled()) {
			smp_tlb_shootdown_sync();
		}
		if (mm->pml4) {
			mm_destroy_address_space(mm->pml4);
		}
		if (mm->mmap_regions) {
			kfree(mm->mmap_regions);
		}
		MM_LEAK_INC(g_mm_freed);
		kfree(mm);
	}
}

// ============================================================================
// SHARED STRUCTURE MANAGEMENT: files_struct
// ============================================================================

// Create a new files_struct
files_struct_t *files_struct_create(void)
{
	files_struct_t *files =
		(files_struct_t *)kalloc(sizeof(files_struct_t));
	if (!files)
		return NULL;

	files->refcount = 1;
	spinlock_init(&files->lock, "files");

	for (int i = 0; i < TASK_FD_CHUNKS; i++)
		files->fd_ext[i] = NULL;
	for (int i = 0; i < TASK_FDS_INLINE; i++) {
		files->fd_table[i] = NULL;
		/* kalloc does not guarantee zeroed memory (the slab's large
		 * path poisons instead of zeroing in DEBUG builds), and these
		 * bytes become the process's close-on-exec state the instant
		 * ->files is installed — uninitialised here meant exec closed
		 * an arbitrary subset of the caller's descriptors. */
		files->fd_flags[i] = 0;
	}

	return files;
}

// Increment files_struct reference count
void files_struct_get(files_struct_t *files)
{
	if (!files)
		return;
	__atomic_add_fetch(&files->refcount, 1, __ATOMIC_SEQ_CST);
}

// Decrement files_struct reference count, close all files and free if it reaches 0
void files_struct_put(files_struct_t *files)
{
	if (!files)
		return;

	int old = __atomic_fetch_sub(&files->refcount, 1, __ATOMIC_SEQ_CST);
	if (old == 1) {
		// Last reference - close all files
		fd_ext_release(files->fd_ext);
		for (int i = 0; i < TASK_FDS_INLINE; i++) {
			if (files->fd_table[i]) {
				uint64_t marker = (uint64_t)files->fd_table[i];
				if (marker >= 1 && marker <= 3) {
					files->fd_table[i] = NULL;
				} else if (IS_SOCKET_FD(files->fd_table[i])) {
					int idx = SOCKET_FD_IDX(
						files->fd_table[i]);
					files->fd_table[i] = NULL;
					sock_close(idx);
				} else if (unix_sock_is(files->fd_table[i])) {
					unix_socket_t *ufd =
						(unix_socket_t *)
							files->fd_table[i];
					files->fd_table[i] = NULL;
					unix_close(ufd);
				} else if (IS_EPOLL_FD(files->fd_table[i])) {
					int idx = EPOLL_FD_IDX(
						files->fd_table[i]);
					files->fd_table[i] = NULL;
					epoll_put(idx);
				} else if (pipe_is_end(files->fd_table[i])) {
					pipe_close_end((pipe_end_t *)files
							       ->fd_table[i]);
				} else {
					vfs_close(files->fd_table[i]);
				}
				files->fd_table[i] = NULL;
			}
		}
		/* After a grace period: see the rcu field. */
		kfree_rcu(files, rcu);
	}
}

// ============================================================================
// SHARED STRUCTURE MANAGEMENT: sighand_struct
// ============================================================================

// Create a new sighand_struct
sighand_struct_t *sighand_struct_create(void)
{
	sighand_struct_t *sighand =
		(sighand_struct_t *)kalloc(sizeof(sighand_struct_t));
	if (!sighand)
		return NULL;

	sighand->refcount = 1;
	spinlock_init(&sighand->lock, "sighand");

	// Initialize all handlers to default
	for (int i = 0; i < 65; i++) {
		sighand->action[i].sa_handler = SIG_DFL;
		sighand->action[i].sa_flags = 0;
		sighand->action[i].sa_restorer = NULL;
		sighand->action[i].sa_mask.sig[0] = 0;
	}

	return sighand;
}

// Increment sighand_struct reference count
void sighand_struct_get(sighand_struct_t *sighand)
{
	if (!sighand)
		return;
	__atomic_add_fetch(&sighand->refcount, 1, __ATOMIC_SEQ_CST);
}

// Decrement sighand_struct reference count, free if it reaches 0
void sighand_struct_put(sighand_struct_t *sighand)
{
	if (!sighand)
		return;

	int old = __atomic_fetch_sub(&sighand->refcount, 1, __ATOMIC_SEQ_CST);
	if (old == 1) {
		kfree(sighand);
	}
}

int sighand_exec_unshare(task_t *cur, sighand_struct_t *spare)
{
	sighand_struct_t *old = cur->sighand;
	uint64_t fl;

	/* Still shared after the other threads are gone: with another process
	 * (a CLONE_SIGHAND vfork child), or with dead threads not reaped yet.
	 * A table of its own, so the dispositions exec resets are not the
	 * other process's.  `spare', made before the point of no return, is
	 * used or freed. */
	if (!old || __atomic_load_n(&old->refcount, __ATOMIC_SEQ_CST) <= 1) {
		if (spare)
			kfree(spare); /* never published */
		return 0;
	}
	sighand_struct_t *sh = spare ? spare : sighand_struct_create();

	if (!sh)
		return -ENOMEM;
	/* A copy of what is in force, put in place in one step: a sender on
	 * another CPU reads the dispositions through this task. */
	sigactions_lock(&fl);
	for (int i = 0; i < NSIG; i++)
		sh->action[i] = old->action[i];
	cur->sighand = sh;
	sigactions_unlock(fl);
	sighand_struct_put(old);
	return 0;
}

// ============================================================================
// TLS (THREAD LOCAL STORAGE) SUPPORT
// ============================================================================

// MSR addresses for FS/GS base
#define MSR_FS_BASE 0xC0000100
#define MSR_GS_BASE 0xC0000101

static inline void wrmsr(uint32_t msr, uint64_t value)
{
	uint32_t low = (uint32_t)value;
	uint32_t high = (uint32_t)(value >> 32);
	__asm__ volatile("wrmsr" : : "c"(msr), "a"(low), "d"(high));
}

static inline uint64_t rdmsr(uint32_t msr)
{
	uint32_t low, high;
	__asm__ volatile("rdmsr" : "=a"(low), "=d"(high) : "c"(msr));
	return ((uint64_t)high << 32) | low;
}

// Set FS base for a task
void task_set_fs_base(task_t *task, uint64_t base)
{
	if (!task)
		return;
	task->fs_base = base;
}

// Get FS base for a task
uint64_t task_get_fs_base(task_t *task)
{
	if (!task)
		return 0;
	return task->fs_base;
}

// Load TLS (FS base) on context switch
// Called when switching to a user task
void task_load_tls(task_t *task)
{
	if (!task || task->fs_base == 0)
		return;

	if (cpu_has_fsgsbase()) {
		// Use WRFSBASE instruction (faster)
		__asm__ volatile("wrfsbase %0" : : "r"(task->fs_base));
	} else {
		// Fall back to MSR write
		wrmsr(MSR_FS_BASE, task->fs_base);
	}
}

/* The program's GS base, seen from the kernel: SWAPGS put it aside on the way
 * in (interrupt.asm), and it is read or written there.  With the FSGSBASE
 * instructions the two are swapped back for the length of one instruction,
 * which costs a fraction of an MSR access.  Interrupts must be off: %gs is
 * the program's in between. */
static inline uint64_t user_gs_read(void)
{
	uint64_t base;

	__asm__ volatile("swapgs\n\t"
			 "rdgsbase %0\n\t"
			 "swapgs"
			 : "=r"(base)
			 :
			 : "memory");
	return base;
}

static inline void user_gs_write(uint64_t base)
{
	if (cpu_has_fsgsbase())
		__asm__ volatile("swapgs\n\t"
				 "wrgsbase %0\n\t"
				 "swapgs"
				 :
				 : "r"(base)
				 : "memory");
	else
		write_kernel_gs_base(base);
}

void task_user_gs_sync(task_t *cur)
{
	uint64_t flags;

	/* Without the instructions a program can only ask for a base through
	 * arch_prctl, and gs_base is what it asked for. */
	if (!cpu_has_fsgsbase())
		return;
	flags = local_irq_save();
	cur->gs_base = user_gs_read();
	local_irq_restore(flags);
}

void task_user_gs_set(task_t *cur, uint64_t base)
{
	uint64_t flags = local_irq_save();

	cur->gs_base = base;
	user_gs_write(base);
	local_irq_restore(flags);
}

/* Hand the register over at a task switch, interrupts off.  Kernel threads
 * take part with a base of 0.  Hardly any program uses it, so the usual case
 * is one read and one comparison. */
static void task_user_gs_switch(task_t *prev, task_t *next)
{
	if (cpu_has_fsgsbase()) {
		uint64_t live = user_gs_read();

		prev->gs_base = live;
		if (live != next->gs_base)
			user_gs_write(next->gs_base);
	} else if (prev->gs_base || next->gs_base) {
		/* Not compared with each other: loading the selector sets the
		 * base to 0 behind the kernel's back. */
		user_gs_write(next->gs_base);
	}
}

// ============================================================================
// LOAD AVERAGE AND SYSTEM STATISTICS
// ============================================================================

// Helper: compute exponentially weighted moving average
static unsigned long calc_load(unsigned long load, unsigned long exp,
			       unsigned long active)
{
	unsigned long newload;
	newload =
		load * exp + active * LOADAVG_FIXED_1 * (LOADAVG_FIXED_1 - exp);
	// Both exp and the factor are in <<16 space, so we shift back once
	return newload / LOADAVG_FIXED_1;
}

// Called periodically from timer IRQ (every 5 seconds = 500 ticks at 100Hz)
void sched_calc_load(void)
{
	// Count runnable tasks (TASK_READY or TASK_RUNNING, excluding idle/pid0)
	//
	// MUST use spin_lock_irqsave: g_task_list_lock is taken from the timer IRQ
	// (sched_wake_expired_sleepers) and from process context elsewhere.  Holding
	// it with IRQs enabled lets the timer fire on this CPU and self-deadlock when
	// the handler tries to re-acquire it.  Although sched_calc_load currently
	// runs only from the timer (IRQs already off), use irqsave for consistency
	// and to stay correct if it is ever called from process context.
	int nr_active = 0;
	uint64_t tl_flags;
	spin_lock_irqsave(&g_task_list_lock, &tl_flags);
	task_t *t = g_task_list_head;
	while (t) {
		if (!is_bootstrap_task(t) && !t->has_exited &&
		    (t->state == TASK_READY || t->state == TASK_RUNNING)) {
			/* Skip idle tasks, by POINTER IDENTITY.
			 *
			 * This used to compare comm against "idle", but the
			 * idle tasks are named "kernel idle/N" -- so the test
			 * never matched and every CPU's idle task, which is
			 * permanently TASK_RUNNING, counted as load.  On an
			 * 8-CPU machine that pinned the load average near 8
			 * while the system was doing nothing, which is what
			 * xload drew.  The comm test was also skipped entirely
			 * before SMP came up, counting idle even then. */
			if (!is_idle_task(t))
				nr_active++;
		}
		t = t->next;
	}
	spin_unlock_irqrestore(&g_task_list_lock, tl_flags);

	uint64_t flags;
	spin_lock_irqsave(&g_loadavg_lock, &flags);
	g_loadavg[0] = calc_load(g_loadavg[0], LOADAVG_EXP_1,
				 (unsigned long)nr_active);
	g_loadavg[1] = calc_load(g_loadavg[1], LOADAVG_EXP_5,
				 (unsigned long)nr_active);
	g_loadavg[2] = calc_load(g_loadavg[2], LOADAVG_EXP_15,
				 (unsigned long)nr_active);
	spin_unlock_irqrestore(&g_loadavg_lock, flags);
}

/* What belongs to the PROCESS rather than to one of its threads is kept on
 * the thread-group leader.  A task with no leader yet (the earliest boot
 * tasks) answers for itself.  (The umask is not among them: it is part of the
 * filesystem context, task_path.c.) */
static inline task_t *task_proc_owner(task_t *t)
{
	if (!t)
		return NULL;
	return t->group_leader ? t->group_leader : t;
}

/* Dumpability belongs to the PROCESS: what it protects is the address space,
 * and every thread of a process shares that.  A per-thread answer would let a caller pick the
 * thread that says yes.  Resolved through the leader lookup above. */
int task_dumpable(task_t *t)
{
	task_t *o = task_proc_owner(t);
	/* Default to dumpable: a task with no leader yet is early boot, and
	 * nothing has raised its privileges. */
	return o ? (o->dumpable != 0) : 1;
}

void task_set_dumpable(task_t *t, int dumpable)
{
	task_t *o = task_proc_owner(t);

	if (o)
		o->dumpable = dumpable ? 1u : 0u;
}

void sched_get_loadavg(unsigned long loads[3])
{
	uint64_t flags;
	spin_lock_irqsave(&g_loadavg_lock, &flags);
	loads[0] = g_loadavg[0];
	loads[1] = g_loadavg[1];
	loads[2] = g_loadavg[2];
	spin_unlock_irqrestore(&g_loadavg_lock, flags);
}

int sched_get_nr_running(void)
{
	int count = 0;
	// MUST use spin_lock_irqsave: this runs in process context (e.g. via the
	// sysinfo path) with IRQs enabled.  g_task_list_lock is also taken from the
	// timer IRQ (sched_wake_expired_sleepers / sched_calc_load).  Holding it
	// with IRQs on lets the timer fire on this CPU and self-deadlock when the
	// handler spins to re-acquire it — a wedged CPU stops scheduling entirely.
	uint64_t flags;
	spin_lock_irqsave(&g_task_list_lock, &flags);
	task_t *t = g_task_list_head;
	while (t) {
		if (!t->has_exited &&
		    (t->state == TASK_READY || t->state == TASK_RUNNING))
			count++;
		t = t->next;
	}
	spin_unlock_irqrestore(&g_task_list_lock, flags);
	return count;
}

int sched_get_nr_procs(void)
{
	int count = 0;
	// MUST use spin_lock_irqsave — same reason as sched_get_nr_running above.
	// Reachable from the sysinfo() syscall in process context with IRQs on,
	// while the timer IRQ also acquires g_task_list_lock.
	uint64_t flags;
	spin_lock_irqsave(&g_task_list_lock, &flags);
	task_t *t = g_task_list_head;
	while (t) {
		if (!t->has_exited)
			count++;
		t = t->next;
	}
	spin_unlock_irqrestore(&g_task_list_lock, flags);
	return count;
}

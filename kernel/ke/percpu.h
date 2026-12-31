// LikeOS - Per-CPU Data Infrastructure for SMP
// Provides per-CPU variables accessed via GS segment
//
// Copyright (C) 2026 The LikeOS Project

#ifndef _KERNEL_PERCPU_H_
#define _KERNEL_PERCPU_H_

#include <kernel/uapi/types.h>
#include <kernel/ke/sched.h>
#include <kernel/ke/interrupt.h>
#include <kernel/ke/preempt.h>

// Maximum CPUs supported
#define MAX_CPUS 64

// Per-CPU data area size: whole pages, made in kernel/ke/cpu_area.c
#define PERCPU_SIZE 8192

// ============================================================================
// Per-CPU Data Structure
// ============================================================================

struct percpu {
	// Self-pointer for quick access (GS:0 == &this_percpu)
	struct percpu *self; // GS:0

	/* Each system call begins its part of the kernel stack some bytes
	 * lower than the last one: a random number that changes with every
	 * call, and which of its bits are used (none: switched off with
	 * "randomize_kstack_offset=off"). */
	uint64_t syscall_stack_random; // GS:8
	uint64_t syscall_stack_mask; // GS:16

	// Per-CPU syscall context (for signal delivery, fork, etc.)
	// These replace the global syscall_saved_user_* variables.
	uint64_t syscall_saved_user_rip; // GS:24  — user RIP for sysret
	uint64_t syscall_saved_user_rflags; // GS:32  — user RFLAGS for sysret
	uint64_t syscall_saved_user_rbp; // GS:40  — callee-saved
	uint64_t syscall_saved_user_rbx; // GS:48  — callee-saved
	uint64_t syscall_saved_user_r12; // GS:56  — callee-saved
	uint64_t syscall_saved_user_r13; // GS:64  — callee-saved
	uint64_t syscall_saved_user_r14; // GS:72  — callee-saved
	uint64_t syscall_saved_user_r15; // GS:80  — callee-saved
	uint64_t syscall_saved_user_rax; // GS:88  — syscall return value
	uint64_t
		syscall_signal_pending; // GS:96  — signal number if pending, 0 otherwise

	// Per-CPU stack canary — GCC reads this as gs:104 when compiled with
	// -mstack-protector-guard=tls -mstack-protector-guard-reg=gs
	// -mstack-protector-guard-offset=104
	// Must stay at offset 104; seeded uniquely per CPU in percpu_init*().
	uint64_t stack_canary; // GS:104

	/* The rest of the user's register set, saved for sigreturn.
	 *
	 * A syscall return does not need these -- the ABI lets a syscall clobber
	 * them -- which is why only the callee-saved ones are above.  A SIGNAL
	 * return does: a signal can interrupt user code at any instruction, where
	 * every register is live.  Returning without them corrupts the
	 * interrupted program silently and at random; xterm crashed calling
	 * VTRun(NULL) because RDI was wiped between the compare and the call.
	 *
	 * Placed after stack_canary so that everything the assembly addresses by
	 * a fixed offset (all of it at GS:0..104) keeps its offset. */
	uint64_t syscall_saved_user_rdi; // GS:112
	uint64_t syscall_saved_user_rsi; // GS:120
	uint64_t syscall_saved_user_rdx; // GS:128
	uint64_t syscall_saved_user_rcx; // GS:136
	uint64_t syscall_saved_user_r8; // GS:144
	uint64_t syscall_saved_user_r9; // GS:152
	uint64_t syscall_saved_user_r10; // GS:160
	uint64_t syscall_saved_user_r11; // GS:168

	/* Where syscall_entry parked the user's register set on the kernel
	 * stack, i.e. its RBP frame pointer.  GS:176.
	 *
	 * The slots above hold only what a syscall RETURN needs (the ABI lets a
	 * syscall clobber the rest) plus what a SIGNAL return needs, and the
	 * latter are written at delivery, not at entry.  So neither describes
	 * the argument registers of a syscall currently in progress -- and
	 * those are exactly what a debugger inspecting a stopped tracee, or
	 * reporting a syscall entry, has to show.  They are on the kernel stack
	 * the whole time; this is the pointer to them.
	 *
	 * Per-CPU and therefore only valid until this CPU runs something else,
	 * which is why syscall_handler copies through it into the task while
	 * interrupts are still off. */
	uint64_t syscall_user_frame; // GS:176

	uint64_t syscall_kernel_rsp; // GS:184 — stack of the current user task
	uint64_t entry_user_cr3; // GS:192 — for a CPU whose programs run on page
				 // tables of their own

	// CPU identification
	uint32_t cpu_id; // Logical CPU index (0 = BSP)
	uint32_t apic_id; // LAPIC APIC ID

	// Current task (replaces global g_current)
	task_t *current_task;

	// Idle task for this CPU
	task_t *idle_task;

	// Preemption gate (percpu_preempt_disable/enable, below): while it is
	// non-zero, an interrupt's exit never switches this CPU to another task.
	volatile int preempt_count;

	// Nested interrupt count; an NMI adds NMI_NESTING.  The two are read
	// as one 64-bit word (kernel/ke/preempt.h).
	volatile int interrupt_nesting;

	// When this CPU's timer last charged CPU time (timer_get_precise_us);
	// 0 until the first tick.  See timer_irq_handler().
	uint64_t acct_last_us;
	// The time this CPU spent since boot, in microseconds, as charged there:
	// in user mode, in the kernel for a task, and with nothing to run.
	// Written by this CPU alone; /proc/stat reads them.
	uint64_t acct_user_us;
	uint64_t acct_system_us;
	uint64_t acct_idle_us;

	// Need reschedule flag
	volatile int need_resched;

	// Per-CPU run queue for scheduler
	task_t *runqueue_head; // Head of ready task list
	task_t *runqueue_tail; // Tail for O(1) enqueue
	uint32_t runqueue_length; // Number of tasks in queue
	/* The smallest vruntime of anything runnable here, never decreasing:
	 * the floor a waking task is placed against (see rq_enqueue_locked). */
	uint64_t min_vruntime;
	spinlock_t runqueue_lock; // Lock for this CPU's run queue

	// Per-CPU statistics
	uint64_t context_switches;
	uint64_t interrupts;
	uint64_t timer_ticks;

	// Per-CPU kernel stack, for a CPU that runs no user task
	uint64_t kernel_stack_top;

	// Deferred zombie: task to queue for reaping AFTER ctx_switch_asm.
	// We must not queue the zombie before the context switch because another
	// CPU could reap it (freeing the kernel stack) while we are still using it.
	task_t *deferred_zombie;

	// Guard flag: set to 1 between current_task update and ctx_switch_asm
	// completion.  While set, sched_preempt() must NOT preempt this CPU
	// because current_task already points to "next" but we are still running
	// on "prev"'s kernel stack — a preemption here would save the wrong RSP
	// into next->sp, permanently corrupting its saved stack pointer.
	volatile int in_context_switch;

	// Currently executing syscall number (-1 = not in syscall)
	int current_syscall_nr;

	/* Which address space this CPU is using, by physical page-table root --
	 * what CR3 actually holds, not which task or thread group it belongs
	 * to.  Keyed that way because most processes here have no shared
	 * mm_struct at all (a forked child runs on task->pml4 alone), and a
	 * record hung off the shared structure would describe none of them.
	 *
	 * TWO slots, because one cannot answer the question correctly.
	 * Entering an address space has to be published BEFORE the CR3 load,
	 * or an invalidation for it skips a CPU that has already begun caching
	 * its translations.  Leaving one has to be published AFTER, or an
	 * invalidation skips a CPU that still holds them.  A single field
	 * cannot do both, and the window it gets wrong is precisely the one
	 * that matters: an address space being torn down.
	 *
	 * With two, a CPU counts as holding BOTH across the switch.  Naming
	 * one CPU too many costs a redundant interrupt; naming one too few
	 * lets a CPU keep reaching a page that has been handed to somebody
	 * else.
	 */
	volatile uint64_t mmu_active_pml4; /* in this CPU's CR3 now      */
	volatile uint64_t mmu_incoming_pml4; /* about to be loaded, or 0   */

	/* Spinlocks the running task holds, counted with DEBUG=1 only. */
	int debug_spins_held;

	/* The second page: all that is used on the way in from user mode
	 * before anything else of the kernel.  The processor reads the task
	 * state segment there, through a read-only mapping of its own
	 * (cpu_area.h).
	 *
	 * On some CPUs a program can find out what is in this page: nothing
	 * else belongs here. */
	uint64_t syscall_user_rsp
		__attribute__((aligned(4096))); // GS:4096 — scratch
	uint64_t entry_scratch; // GS:4104 — one register, on the way in or out
	struct tss_entry tss __attribute__((aligned(16)));
} __attribute__((aligned(4096)));

typedef struct percpu percpu_t;

// Static assertions to verify structure layout matches assembly constants
// These MUST match the %define constants in syscall.asm
_Static_assert(__builtin_offsetof(percpu_t, self) == 0,
	       "percpu: self must be at offset 0");
_Static_assert(__builtin_offsetof(percpu_t, syscall_stack_random) == 8,
	       "percpu: syscall_stack_random must be at offset 8");
_Static_assert(__builtin_offsetof(percpu_t, syscall_stack_mask) == 16,
	       "percpu: syscall_stack_mask must be at offset 16");
_Static_assert(__builtin_offsetof(percpu_t, syscall_user_rsp) == 4096,
	       "percpu: syscall_user_rsp must be at offset 4096");
_Static_assert(__builtin_offsetof(percpu_t, entry_scratch) == 4104,
	       "percpu: entry_scratch must be at offset 4104");
_Static_assert(__builtin_offsetof(percpu_t, tss) +
			       __builtin_offsetof(struct tss_entry, rsp0) ==
		       4116,
	       "percpu: tss.rsp0 must be at offset 4116");
_Static_assert(__builtin_offsetof(percpu_t, syscall_kernel_rsp) == 184,
	       "percpu: syscall_kernel_rsp must be at offset 184");
_Static_assert(__builtin_offsetof(percpu_t, entry_user_cr3) == 192,
	       "percpu: entry_user_cr3 must be at offset 192");
_Static_assert(sizeof(percpu_t) == PERCPU_SIZE,
	       "percpu: only two pages are mapped");
_Static_assert(__builtin_offsetof(percpu_t, syscall_saved_user_rip) == 24,
	       "percpu: syscall_saved_user_rip must be at offset 24");
_Static_assert(__builtin_offsetof(percpu_t, syscall_saved_user_rflags) == 32,
	       "percpu: syscall_saved_user_rflags must be at offset 32");
_Static_assert(__builtin_offsetof(percpu_t, syscall_saved_user_rbp) == 40,
	       "percpu: syscall_saved_user_rbp must be at offset 40");
_Static_assert(__builtin_offsetof(percpu_t, syscall_saved_user_rbx) == 48,
	       "percpu: syscall_saved_user_rbx must be at offset 48");
_Static_assert(__builtin_offsetof(percpu_t, syscall_saved_user_r12) == 56,
	       "percpu: syscall_saved_user_r12 must be at offset 56");
_Static_assert(__builtin_offsetof(percpu_t, syscall_saved_user_r13) == 64,
	       "percpu: syscall_saved_user_r13 must be at offset 64");
_Static_assert(__builtin_offsetof(percpu_t, syscall_saved_user_r14) == 72,
	       "percpu: syscall_saved_user_r14 must be at offset 72");
_Static_assert(__builtin_offsetof(percpu_t, syscall_saved_user_r15) == 80,
	       "percpu: syscall_saved_user_r15 must be at offset 80");
_Static_assert(__builtin_offsetof(percpu_t, syscall_saved_user_rax) == 88,
	       "percpu: syscall_saved_user_rax must be at offset 88");
_Static_assert(__builtin_offsetof(percpu_t, syscall_signal_pending) == 96,
	       "percpu: syscall_signal_pending must be at offset 96");
_Static_assert(
	__builtin_offsetof(percpu_t, stack_canary) == 104,
	"percpu: stack_canary must be at GS:104 for -mstack-protector-guard-offset=104");

/* preempt.h reads the two counters as one word. */
_Static_assert(__builtin_offsetof(percpu_t, preempt_count) ==
		       PERCPU_PREEMPT_COUNT_OFFSET,
	       "percpu: preempt_count is not where preempt.h expects it");
_Static_assert(__builtin_offsetof(percpu_t, interrupt_nesting) ==
		       PERCPU_IRQ_NESTING_OFFSET,
	       "percpu: interrupt_nesting is not where preempt.h expects it");

/* The sigreturn register block.  The assembly addresses these by offset, so a
 * field inserted above would silently restore the wrong register. */
_Static_assert(__builtin_offsetof(percpu_t, syscall_saved_user_rdi) == 112,
	       "percpu: syscall_saved_user_rdi must be at GS:112");
_Static_assert(__builtin_offsetof(percpu_t, syscall_saved_user_rsi) == 120,
	       "percpu: syscall_saved_user_rsi must be at GS:120");
_Static_assert(__builtin_offsetof(percpu_t, syscall_saved_user_rdx) == 128,
	       "percpu: syscall_saved_user_rdx must be at GS:128");
_Static_assert(__builtin_offsetof(percpu_t, syscall_saved_user_rcx) == 136,
	       "percpu: syscall_saved_user_rcx must be at GS:136");
_Static_assert(__builtin_offsetof(percpu_t, syscall_saved_user_r8) == 144,
	       "percpu: syscall_saved_user_r8 must be at GS:144");
_Static_assert(__builtin_offsetof(percpu_t, syscall_saved_user_r9) == 152,
	       "percpu: syscall_saved_user_r9 must be at GS:152");
_Static_assert(__builtin_offsetof(percpu_t, syscall_saved_user_r10) == 160,
	       "percpu: syscall_saved_user_r10 must be at GS:160");
_Static_assert(__builtin_offsetof(percpu_t, syscall_user_frame) == 176,
	       "percpu: syscall_user_frame must be at offset 176");
_Static_assert(__builtin_offsetof(percpu_t, syscall_saved_user_r11) == 168,
	       "percpu: syscall_saved_user_r11 must be at GS:168");

// ============================================================================
// Per-CPU Access Macros
// ============================================================================

// Read GS base (returns pointer to current CPU's percpu structure)
static inline percpu_t *get_gs_base(void)
{
	percpu_t *base;
	__asm__ volatile("movq %%gs:0, %0" : "=r"(base));
	return base;
}

// Get current CPU's percpu data
static inline percpu_t *this_cpu(void)
{
	return get_gs_base();
}

/* this_cpu() for code that can run before percpu_init(): NULL until the boot
 * CPU's per-CPU area is in place (GS is whatever the firmware left before
 * that).  Every other CPU sets its own area up before it runs anything that
 * could get here (smp.c ap_entry). */
extern int g_percpu_ready;
static inline percpu_t *this_cpu_early(void)
{
	return __atomic_load_n(&g_percpu_ready, __ATOMIC_ACQUIRE) ? this_cpu() :
								    NULL;
}

// Get current CPU ID
static inline uint32_t this_cpu_id(void)
{
	uint32_t id;
	__asm__ volatile("movl %%gs:%c1, %0"
			 : "=r"(id)
			 : "i"(__builtin_offsetof(percpu_t, cpu_id)));
	return id;
}

// Get current task (replaces sched_current())
static inline task_t *current(void)
{
	task_t *task;
	__asm__ volatile("movq %%gs:%c1, %0"
			 : "=r"(task)
			 : "i"(__builtin_offsetof(percpu_t, current_task)));
	return task;
}

// Set current task
static inline void set_current(task_t *task)
{
	__asm__ volatile("movq %0, %%gs:%c1"
			 :
			 : "r"(task),
			   "i"(__builtin_offsetof(percpu_t, current_task))
			 : "memory");
}

// ============================================================================
// Preemption Control (Per-CPU)
// ============================================================================
//
// The preemption gate.  While this CPU's count is non-zero, sched_preempt() --
// the one place a task is switched away from without asking, at the exit of an
// interrupt or IPI -- leaves the running task where it is: need_resched stays
// set and the switch happens at the first interrupt exit after the count is
// back to zero.  Interrupts themselves are not held off: handlers run, they
// just return to the code they interrupted.
//
// The count belongs to the CPU, not the task, so a gated section must not
// sleep, block or yield: a task that left the CPU with the count raised would
// leave it gating whatever runs there next, and its own enable would land on
// whatever CPU it resumed on.  Nothing in a gated section may call the
// scheduler.  Sections nest.
//
// Users: the UEFI runtime-service call (kernel/hal/efi.c), which must not be
// switched away from while CR3 holds the firmware's page table; the read side
// of RCU (kernel/ke/rcu.h); the spinlocks of the wireless drivers.  What code
// may ask about the count is in kernel/ke/preempt.h.

// Disable preemption on this CPU
static inline void percpu_preempt_disable(void)
{
	__asm__ volatile("" ::: "memory");
	__asm__ volatile("incl %%gs:%c0"
			 :
			 : "i"(__builtin_offsetof(percpu_t, preempt_count))
			 : "memory");
	__asm__ volatile("" ::: "memory");
}

// Enable preemption on this CPU
static inline void percpu_preempt_enable(void)
{
	__asm__ volatile("" ::: "memory");
	__asm__ volatile("decl %%gs:%c0"
			 :
			 : "i"(__builtin_offsetof(percpu_t, preempt_count))
			 : "memory");
	__asm__ volatile("" ::: "memory");
}

// Get preemption count
static inline int percpu_preempt_count(void)
{
	int count;
	__asm__ volatile("movl %%gs:%c1, %0"
			 : "=r"(count)
			 : "i"(__builtin_offsetof(percpu_t, preempt_count)));
	return count;
}

// Close the gate whatever its count (the scheduler's repair after a section
// slept or was left unbalanced; see sched_gate_check in sched.c)
static inline void percpu_preempt_reset(void)
{
	__asm__ volatile("movl $0, %%gs:%c0"
			 :
			 : "i"(__builtin_offsetof(percpu_t, preempt_count))
			 : "memory");
}

// Check if preemption is enabled
static inline int percpu_preemption_enabled(void)
{
	return percpu_preempt_count() == 0;
}

// ============================================================================
// MSR Definitions for GS Base
// ============================================================================

#define MSR_GS_BASE 0xC0000101
#define MSR_KERNEL_GS_BASE 0xC0000102

// Write GS base via MSR
static inline void write_gs_base(uint64_t base)
{
	uint32_t low = base & 0xFFFFFFFF;
	uint32_t high = base >> 32;
	__asm__ volatile("wrmsr" : : "c"(MSR_GS_BASE), "a"(low), "d"(high));
}

// Read GS base via MSR
static inline uint64_t read_gs_base_msr(void)
{
	uint32_t low, high;
	__asm__ volatile("rdmsr" : "=a"(low), "=d"(high) : "c"(MSR_GS_BASE));
	return ((uint64_t)high << 32) | low;
}

// Write the GS base SWAPGS exchanges with: in kernel mode, the program's
static inline void write_kernel_gs_base(uint64_t base)
{
	uint32_t low = base & 0xFFFFFFFF;
	uint32_t high = base >> 32;
	__asm__ volatile("wrmsr"
			 :
			 : "c"(MSR_KERNEL_GS_BASE), "a"(low), "d"(high));
}

// SWAPGS instruction wrapper
static inline void swapgs(void)
{
	__asm__ volatile("swapgs" ::: "memory");
}

// ============================================================================
// Per-CPU Initialization Functions
// ============================================================================

// Initialize per-CPU infrastructure (called once by BSP)
void percpu_init(void);

// Initialize per-CPU data for the current CPU (called by each CPU)
void percpu_init_cpu(uint32_t cpu_id, uint32_t apic_id);

// Get percpu data for a specific CPU
percpu_t *percpu_get(uint32_t cpu_id);

// Get number of online CPUs
uint32_t percpu_get_online_count(void);

// ============================================================================
// Per-CPU Run Queue Functions
// ============================================================================

// Get run queue length for a CPU
uint32_t percpu_runqueue_length(uint32_t cpu_id);

// Find CPU with shortest run queue (for load balancing)
uint32_t percpu_find_least_loaded_cpu(void);

#endif // _KERNEL_PERCPU_H_

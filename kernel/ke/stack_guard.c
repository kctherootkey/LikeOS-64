// LikeOS Stack Canary Support — kernel smash reporter
//
// Copyright (C) 2026 The LikeOS Project

#include <kernel/io/console.h>
#include <kernel/mm/memory.h>
#include <kernel/ke/percpu.h>
#include <kernel/ke/sched.h>
#include <kernel/ke/unwind.h>
#include <kernel/uapi/bug.h>

// Fallback guard symbol for any kernel object compiled with =global guard mode.
// Active kernel code uses GS:104 (per-CPU) via -mstack-protector-guard=tls.
uint64_t __stack_chk_guard = 0xDEADBEEFCAFEBABEULL;

/* ---- helpers (all no_stack_protector to stay re-entrant) ---- */

static int __attribute__((no_stack_protector)) _ksc_is_kern(uint64_t a)
{
	return a >= 0xffff800000000000ULL && a < 0xfffffffffffff000ULL;
}

static void __attribute__((no_stack_protector)) _ksc_dump(uint64_t rsp)
{
	kprintf("Stack dump:\n");
	if (!_ksc_is_kern(rsp))
		return;
	uint8_t *p = (uint8_t *)rsp;
	for (int row = 0; row < 8; row++) {
		if (!_ksc_is_kern((uint64_t)(p + row * 8)))
			break;
		kprintf("  %016llx: %02x %02x %02x %02x %02x %02x %02x %02x\n",
			(uint64_t)(p + row * 8), p[row * 8 + 0], p[row * 8 + 1],
			p[row * 8 + 2], p[row * 8 + 3], p[row * 8 + 4],
			p[row * 8 + 5], p[row * 8 + 6], p[row * 8 + 7]);
	}
}

static const char *__attribute__((no_stack_protector)) _ksc_pattern(uint64_t c)
{
	uint32_t lo = (uint32_t)c;
	if (lo == 0x41414141U)
		return "ASCII overwrite ('A')";
	if (lo == 0x42424242U)
		return "ASCII overwrite ('B')";
	if (lo == 0xCCCCCCCCU)
		return "debug poison / uninit fill";
	if (c == 0)
		return "zero write (memset or string terminator)";
	return NULL;
}

/* ---- might_sleep() reporter ----
 *
 * might_sleep() fires deep inside whatever sleeping primitive was reached, and
 * that name is never the useful one: every filesystem semaphore looks the same
 * from there, and the question is always which entry point took a spinlock (or
 * arrived from an interrupt) and then called into the filesystem.  So report
 * the callers as well.  Rate-limited: a path that does this once normally does
 * it on every iteration of a loop. */
/* Set once the boot CPU enabled interrupts for the first time.  Before
 * that the boot thread runs everything with interrupts off and nothing can
 * sleep anyway (every wait polls): a might_sleep() there is not a bug. */
volatile int g_might_sleep_armed;

static void __attribute__((no_stack_protector))
report_context(const char *what, const char *file, int line, const char *func)
{
	static int count;
	int gs_ok, n;
	task_t *cur;
	uint64_t word;

	if (!__atomic_load_n(&g_might_sleep_armed, __ATOMIC_RELAXED) ||
	    __atomic_load_n(&count, __ATOMIC_RELAXED) >= 10)
		return;
	n = __atomic_add_fetch(&count, 1, __ATOMIC_RELAXED);
	if (n > 10)
		return;

	gs_ok = read_gs_base_msr() != 0;
	cur = gs_ok ? sched_current() : NULL;
	word = gs_ok ? preempt_word() : 0;
	kprintf("BUG: %s at %s:%d %s()\n", what, file, line, func);
	kprintf("preempt_count: %d, interrupt nesting: %x, interrupts %s, "
		"pid: %d, name: %s\n",
		(int)(uint32_t)word, (unsigned)(word >> 32),
		irqs_disabled() ? "off" : "on", cur ? cur->id : -1,
		cur ? (cur->comm[0] ? cur->comm : "(anon)") : "(no task)");
	dump_stack();
	if (n == 10)
		kprintf("Further reports of this kind are not shown\n");
}

void __attribute__((no_stack_protector))
bug_report_atomic_sleep(const char *file, int line, const char *func)
{
	report_context("sleeping function called from invalid context", file,
		       line, func);
}

void __attribute__((no_stack_protector))
bug_report_cant_sleep(const char *file, int line, const char *func)
{
	report_context("assuming atomic context", file, line, func);
}

#ifdef DEBUG
/* ---- held spinlocks (DEBUG=1) ----
 *
 * No protection against interrupts is needed for the count: a handler gives
 * back what it takes.  Before the per-CPU area exists nothing is counted, and
 * nothing is held across its creation. */
void __attribute__((no_stack_protector)) spin_debug_taken(spinlock_t *lock)
{
	percpu_t *cpu = this_cpu_early();

	if (!cpu)
		return;
	lock->owner = cpu->current_task ? (uint32_t)cpu->current_task->id :
					  SPIN_NO_OWNER - 1;
	__asm__ volatile("incl %%gs:%c0"
			 :
			 : "i"(__builtin_offsetof(percpu_t, debug_spins_held))
			 : "memory", "cc");
}

void __attribute__((no_stack_protector)) spin_debug_dropping(spinlock_t *lock)
{
	if (!this_cpu_early() || lock->owner == SPIN_NO_OWNER)
		return;
	__asm__ volatile("decl %%gs:%c0"
			 :
			 : "i"(__builtin_offsetof(percpu_t, debug_spins_held))
			 : "memory", "cc");
}

void __attribute__((no_stack_protector)) spin_debug_switch(task_t *prev,
							   task_t *next)
{
	uint64_t flags = local_irq_save();
	percpu_t *cpu = this_cpu();

	prev->debug_spins_held = cpu->debug_spins_held;
	cpu->debug_spins_held = next->debug_spins_held;
	local_irq_restore(flags);
}

int spin_debug_held_by_me(const volatile spinlock_t *lock)
{
	task_t *cur;

	if (!lock->locked)
		return 0;
	/* An owner is known only of a lock taken since there are tasks. */
	if (!this_cpu_early() || lock->owner >= SPIN_NO_OWNER - 1)
		return 1;
	cur = sched_current();
	return !cur || lock->owner == (uint32_t)cur->id;
}

int debug_sleep_forbidden(void)
{
	percpu_t *cpu = this_cpu_early();
	task_t *cur = cpu ? cpu->current_task : NULL;

	return cpu && (cpu->debug_spins_held > 0 ||
		       (cur && cur->debug_non_block > 0));
}

void non_block_start(void)
{
	task_t *cur = sched_current();

	if (cur)
		cur->debug_non_block++;
}

void non_block_end(void)
{
	task_t *cur = sched_current();

	if (cur)
		WARN_ON(cur->debug_non_block-- <= 0);
}
#endif /* DEBUG */

/* ---- spinlock stall reporter ----
 *
 * spin_lock() calls this when a lock has not come free after SPIN_STALL_PAUSES
 * PAUSE instructions -- seconds, where every real hold in this kernel is
 * microseconds.  By then the waiting processor has had interrupts disabled for
 * that whole time, so it is not being preempted, is not taking timer ticks and
 * is not going to recover on its own: from the outside the machine has stopped.
 *
 * What is worth printing is the lock's NAME and the chain that reached it.  The
 * name identifies the subsystem, and the two ends of a deadlock report
 * separately (each processor is stuck on its own lock), so the pair of messages
 * names the cycle.  A single message with no counterpart means the holder is
 * not spinning at all -- it is a lock leaked by a path that returned or died
 * without releasing.
 *
 * Not re-entrant, deliberately.  kprintf() takes locks of its own (the console,
 * the serial port), so a report issued from inside the console's own lock would
 * come straight back here; the flag makes the nested call return and the outer
 * one do the printing.  It also keeps the two ends of a deadlock from
 * interleaving their traces into one unreadable block.
 *
 * Rate-limited like the might_sleep() reporter above: a stalled lock keeps
 * stalling, and the first few reports are the whole story.
 */
void __attribute__((no_stack_protector)) spin_report_stall(spinlock_t *lock)
{
	static volatile unsigned char reporting;
	static int count;

	if (count >= 8)
		return;
	if (__atomic_test_and_set(&reporting, __ATOMIC_ACQUIRE))
		return;
	count++;

	int gs_ok = (int)read_gs_base_msr();
	task_t *cur = gs_ok ? sched_current() : NULL;

	/* Address and state FIRST, and as plain integers.
	 *
	 * The name is printed separately and last, because a stalled lock is
	 * quite likely to be one that no longer exists: a lock in freed memory
	 * is never released, which is exactly how a wait ends up unbounded.
	 * Its `name' is then whatever the allocator left in that slot, and
	 * printing it faults inside kprintf -- which is what happened the first
	 * time this fired, cutting the message off at "spinlock '" and taking
	 * the useful half of the report with it.  The address alone identifies
	 * the object, and `locked=1' with a name that does not resolve is
	 * itself the diagnosis. */
	kprintf("WARNING: spinlock %p (locked=%u) not acquired after "
		"%u million spins; cpu %d [%s pid=%d]\n",
		(void *)lock, (unsigned)lock->locked,
		(unsigned)(SPIN_STALL_PAUSES / 1000000u),
		gs_ok ? (int)this_cpu_id() : -1,
		cur ? (cur->comm[0] ? cur->comm : "(anon)") : "(no task)",
		cur ? (int)cur->id : -1);

	/* Same readability test the frame walk uses: a kernel address that the
	 * current page tables actually map.  It does not prove the bytes are a
	 * string, so the print is bounded as well. */
	const char *nm = lock->name;
	if (nm && _ksc_is_kern((uint64_t)nm) &&
	    mm_user_addr_mapped((uint64_t)nm, 1)) {
		char buf[33];
		int i = 0;
		while (i < 32 && mm_user_addr_mapped((uint64_t)(nm + i), 1) &&
		       nm[i] >= 0x20 && nm[i] < 0x7f)
			buf[i] = nm[i], i++;
		buf[i] = '\0';
		kprintf("  name '%s'%s\n", buf,
			i == 32 ? " (truncated)" : "");
	} else {
		kprintf("  name pointer %p is not readable -- this lock is "
			"very likely in freed memory\n",
			(const void *)nm);
	}

	dump_stack();
	if (count == 8)
		kprintf("WARNING: further spinlock stall reports suppressed\n");

	__atomic_clear(&reporting, __ATOMIC_RELEASE);
}

/* ---- main handler ---- */

__attribute__((noreturn, no_stack_protector)) void __stack_chk_fail(void)
{
	__asm__ volatile("cli" ::: "memory");
	console_break_lock();

	/* Capture registers before touching anything else. */
	uint64_t rip = (uint64_t)__builtin_return_address(0);
	uint64_t rsp, rbp;
	__asm__ volatile("mov %%rsp, %0" : "=r"(rsp));
	__asm__ volatile("mov %%rbp, %0" : "=r"(rbp));

	/* Expected canary: current per-CPU value at GS:104. */
	uint64_t expected = 0;
	int gs_ok = (int)read_gs_base_msr();
	if (gs_ok)
		__asm__ volatile("mov %%gs:104, %0" : "=r"(expected));

	/* Found (possibly corrupted) canary: GCC stores it at [caller_rbp - 8]. */
	uint64_t found = 0;
	uint64_t caller_frame = *(uint64_t *)__builtin_frame_address(0);
	if (!(caller_frame & 7) && _ksc_is_kern(caller_frame) &&
	    mm_user_addr_mapped(caller_frame - 8, 8))
		found = *(uint64_t *)(caller_frame - 8);

	/* CPU / task identification. */
	uint32_t cpu_id = 0;
	task_t *cur = NULL;
	percpu_t *pcpu = NULL;
	if (gs_ok) {
		cpu_id = this_cpu_id();
		cur = sched_current();
		pcpu = this_cpu();
	}

	/* Interrupt state from RFLAGS. */
	uint64_t rflags = arch_save_flags();

	console_set_color(VGA_COLOR_WHITE, VGA_COLOR_BLACK);
	kprintf("\n========================================\n");
	kprintf("KERNEL STACK SMASH DETECTED\n\n");

	kprintf("CPU:    %u\n", cpu_id);
	if (cur) {
		kprintf("TASK:   %s\n", cur->comm[0] ? cur->comm : "(anon)");
		kprintf("PID:    %d\n", cur->tgid);
		kprintf("THREAD: %p\n", (void *)cur);
	} else {
		kprintf("TASK:   (none — early boot)\n");
	}

	kprintf("\nRIP:    %pB\n", (void *)rip);

	const char *pat = _ksc_pattern(found);
	if (pat)
		kprintf("\nOverflow pattern: %s\n", pat);

	/* ------------------------------------------------------------------ *
     * DIAGNOSIS: distinguish a real stack overflow from a scheduler race. *
     *                                                                      *
     * generate_stack_canary() always zeroes the low byte.  A genuine      *
     * overflow almost never produces a value with a null low byte (unless  *
     * it happens to be a null-terminated string write).  If 'found' has    *
     * a non-zero low byte it cannot be a valid kernel canary → real bug.   *
     *                                                                      *
     * If 'found' does look like a valid canary we scan all online CPUs:    *
     * if any CPU's current GS:104 equals 'found' it means the function     *
     * saved that canary at its prologue, but the scheduler changed GS:104   *
     * to a different task's canary before the epilogue ran → false positive. *
     * ------------------------------------------------------------------ */
	int is_sched_race = 0;
	{
		int found_null_term = (found != 0) && ((found & 0xFF) == 0);
		int expect_null_term =
			(expected != 0) && ((expected & 0xFF) == 0);

		int race_cpu = -1;
		if (gs_ok && found_null_term) {
			uint32_t ncpus = percpu_get_online_count();
			for (uint32_t i = 0; i < ncpus && i < MAX_CPUS; i++) {
				percpu_t *c = percpu_get(i);
				if (c && c->stack_canary == found) {
					race_cpu = (int)i;
					break;
				}
			}
		}
		is_sched_race = (race_cpu >= 0);

		kprintf("\n--- DIAGNOSIS ---\n");
		if (!found_null_term) {
			kprintf("*** REAL BUG: 'found' canary has a non-zero low byte and cannot\n");
			kprintf("    be a valid kernel canary (generate_stack_canary zeros byte 0).\n");
			kprintf("    This is almost certainly a genuine stack buffer overflow.\n");
		} else if (race_cpu >= 0) {
			kprintf("*** SCHEDULER RACE (likely false positive):\n");
			kprintf("    'found' matches CPU %d's current active canary.\n",
				race_cpu);
			kprintf("    GS:104 was updated by a context switch between this function's\n");
			kprintf("    prologue (saved 'found') and epilogue (read 'expected').\n");
			kprintf("    No actual stack smash occurred.\n");
			/* Name the owning tasks: 'found' belongs to the task whose
			 * canary sat in GS:104 at this function's PROLOGUE — i.e.
			 * the task some switch-in path failed to replace.  Together
			 * with the current task this pinpoints which switch path
			 * skipped the canary install. */
			{
				task_t *ft = sched_task_by_canary(found);
				task_t *et = sched_task_by_canary(expected);
				kprintf("    'found' canary owner:    tid=%d comm=%s\n",
					ft ? (int)ft->id : -1,
					ft ? ft->comm : "(no live task)");
				kprintf("    'expected' canary owner: tid=%d comm=%s\n",
					et ? (int)et->id : -1,
					et ? et->comm : "(no live task)");
			}
		} else if (found_null_term && expect_null_term && pat == NULL) {
			kprintf("??? AMBIGUOUS: both canaries have valid format (null low byte,\n");
			kprintf("    no recognizable pattern).  Possible scheduler race where the\n");
			kprintf("    CPU has already moved on (canary no longer active on any CPU),\n");
			kprintf("    or a genuine overflow with a well-formatted value.\n");
			kprintf("    Check the call trace: a syscall path interrupted by a timer\n");
			kprintf("    preempt points to a scheduler race; a buffer-heavy function\n");
			kprintf("    at the top of the trace points to a real overflow.\n");
		} else {
			kprintf("*** LIKELY REAL BUG: pattern or format analysis suggests genuine\n");
			kprintf("    stack corruption.  Inspect the call trace for the offending\n");
			kprintf("    buffer write.\n");
		}
	}

	/* Where the stack is, and the canaries: not when the kernel goes on. */
	if (!is_sched_race) {
		kprintf("\nRSP:    %016llx\n", rsp);
		kprintf("RBP:    %016llx\n", rbp);
		kprintf("\nEXPECTED CANARY:\n  %016llx\n", expected);
		kprintf("\nFOUND CANARY:\n  %016llx\n", found);
	}

	kprintf("\nInterrupt state:\n");
	kprintf("  interrupts=%-8s  in_irq=%-3s  preempt_count=%d\n",
		(rflags >> 9) & 1 ? "enabled" : "disabled",
		(pcpu && pcpu->interrupt_nesting > 0) ? "yes" : "no",
		pcpu ? pcpu->preempt_count : 0);

	kprintf("\n");
	dump_stack();
	/* (nothing about where the kernel is when it goes on) */
	report_kernel(!is_sched_race);
	kprintf("\n");
	if (!is_sched_race)
		_ksc_dump(rsp);

	if (is_sched_race) {
		/* Confirmed scheduler-race false positive: 'found' matches
		 * another CPU's live canary, so GS:104 merely moved under this
		 * frame — no memory was actually smashed.  Do NOT wedge the CPU
		 * with cli;hlt: a halted-with-IRQs-off CPU stops acknowledging
		 * TLB-shootdown IPIs, which times out every other CPU doing a
		 * slab_free/address-space teardown and stalls the whole machine
		 * (observed as "SMP: TLB shootdown sync timeout", then cascading
		 * loopback / fork-child hangs).
		 *
		 * An sti;hlt loop is NOT enough either: kernel-mode frames are
		 * never involuntarily preempted in this design (cooperative
		 * only), so hlt keeps the CPU pinned on this dead task forever.
		 * When the victim is a real task rather than an idle task, every
		 * READY task on this CPU's runqueue is stranded behind it —
		 * observed as PID 2 parking CPU 0 (NET_RX_CPU) and starving
		 * ksoftirqd/0: rx_q grew unbounded and all networking hung
		 * system-wide.
		 *
		 * So in process context, surrender the CPU through the scheduler
		 * forever: the task stays parked in this loop (acceptable), but
		 * the runqueue keeps draining.  From IRQ context or with
		 * preemption disabled, scheduling is impossible — fall back to
		 * the interruptible halt (IPIs still serviced). */
		if (pcpu && pcpu->interrupt_nesting == 0 &&
		    pcpu->preempt_count == 0) {
			kprintf("\nFALSE POSITIVE — task parked, CPU yields (runqueue keeps draining)\n");
			kprintf("========================================\n");
			for (;;) {
				__asm__ volatile("sti" ::: "memory");
				sched_yield_in_kernel();
			}
		}
		kprintf("\nFALSE POSITIVE — CPU parked INTERRUPTIBLY (system continues, TLB/IPI serviced)\n");
		kprintf("========================================\n");
		for (;;)
			__asm__ volatile("sti; hlt");
	}

	kprintf("\nSYSTEM HALTED\n");
	kprintf("========================================\n");

	report_stop_others();
	report_halt();
}

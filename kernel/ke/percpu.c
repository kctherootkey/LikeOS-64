// LikeOS - Per-CPU Data Implementation
// Per-CPU variable management and GS segment setup
//
// Copyright (C) 2026 The LikeOS Project

#include <kernel/ke/vdso.h>
#include <kernel/ke/cpu_area.h>
#include <kernel/ke/percpu.h>
#include <kernel/ke/interrupt.h>
#include <kernel/io/console.h>
#include <kernel/mm/memory.h>
#include <kernel/hal/acpi.h>
#include <kernel/ke/smp.h>
#include <kernel/ke/storage.h>
#include <kernel/mm/vmalloc.h>
#include <kernel/dev/rand/random.h>
#include <kernel/uapi/bug.h>

// ============================================================================
// Global Per-CPU Data
// ============================================================================

// Array of pointers to per-CPU data structures
static percpu_t *g_percpu_ptrs[MAX_CPUS] = { 0 };

// Number of CPUs online
static volatile uint32_t g_cpus_online = 0;
/* Non-zero once the boot CPU's GS points at its per-CPU area (percpu.h). */
int g_percpu_ready;

/* By how much the stack offset of a system call may grow, in steps of 16. */
#define SYSCALL_STACK_MASK 0x3F0

/* `randomize_kstack_offset=off' (or =0, =n) on the command line. */
static int stack_offset_off(void)
{
	static const char name[] = "randomize_kstack_offset=";
	const size_t n = sizeof(name) - 1;
	const char *s = storage_boot_cmdline();
	int off = 0;

	while (s && *s) {
		if (!kstrncmp(s, name, n))
			off = s[n] == '0' || s[n] == 'n' || s[n] == 'N' ||
			      (s[n] == 'o' && s[n + 1] == 'f');
		while (*s && *s != ' ')
			s++;
		while (*s == ' ')
			s++;
	}
	return off;
}

static void stack_offset_init(percpu_t *percpu)
{
	percpu->syscall_stack_random = vmalloc_random();
	percpu->syscall_stack_mask = stack_offset_off() ? 0 :
							  SYSCALL_STACK_MASK;
}

// ============================================================================
// Per-CPU Initialization
// ============================================================================

__no_stack_protector void percpu_init(void)
{
	smp_dbg("PERCPU: Initializing per-CPU infrastructure\n");

	// Initialize BSP's per-CPU data, which cpu_area_load() made the GS base
	percpu_t *bsp = cpu_area_percpu(0);
	// Seed the per-CPU canary (RDRAND/RDTSC fallback — CSPRNG not yet ready)
	bsp->stack_canary = generate_stack_canary();
	stack_offset_init(bsp);
	bsp->cpu_id = 0;
	bsp->apic_id = 0; // Will be updated from LAPIC
	bsp->current_task = NULL;
	bsp->idle_task = NULL;
	bsp->preempt_count = 0;
	bsp->interrupt_nesting = 0;
	bsp->need_resched = 0;
	bsp->runqueue_head = NULL;
	bsp->runqueue_tail = NULL;
	bsp->runqueue_length = 0;
	spinlock_init(&bsp->runqueue_lock, "cpu0_runqueue");
	bsp->context_switches = 0;
	bsp->interrupts = 0;
	bsp->timer_ticks = 0;

	g_percpu_ptrs[0] = bsp;
	g_cpus_online = 1;
	/* The processor number the vDSO's getcpu() reads. */
	vdso_cpu_init(0);
	__atomic_store_n(&g_percpu_ready, 1, __ATOMIC_RELEASE);

	smp_dbg("PERCPU: BSP per-CPU data at %p\n", (void *)bsp);
}

__no_stack_protector void percpu_init_cpu(uint32_t cpu_id, uint32_t apic_id)
{
	BUG_ON(cpu_id >= MAX_CPUS);
	percpu_t *percpu = cpu_area_percpu(cpu_id);

	// Initialize per-CPU fields
	// Seed a unique CSPRNG-backed canary
	percpu->stack_canary = generate_stack_canary();
	stack_offset_init(percpu);
	percpu->cpu_id = cpu_id;
	percpu->apic_id = apic_id;
	/* The processor number the vDSO's getcpu() reads. */
	vdso_cpu_init(cpu_id);
	percpu->current_task = NULL;
	percpu->idle_task = NULL;
	percpu->preempt_count = 0;
	percpu->interrupt_nesting = 0;
	percpu->need_resched = 0;
	percpu->runqueue_head = NULL;
	percpu->runqueue_tail = NULL;
	percpu->runqueue_length = 0;

	char lock_name[32];
	// Simple string formatting without snprintf
	lock_name[0] = 'c';
	lock_name[1] = 'p';
	lock_name[2] = 'u';
	lock_name[3] = '0' + (cpu_id % 10);
	lock_name[4] = '_';
	lock_name[5] = 'r';
	lock_name[6] = 'q';
	lock_name[7] = '\0';
	spinlock_init(&percpu->runqueue_lock, lock_name);

	percpu->context_switches = 0;
	percpu->interrupts = 0;
	percpu->timer_ticks = 0;

	// Store in global array.  Other CPUs read the fields above through
	// this pointer: release, so an optimising compiler cannot publish the
	// pointer before them (it did).
	__atomic_store_n(&g_percpu_ptrs[cpu_id], percpu, __ATOMIC_RELEASE);

	// Increment online CPU count atomically
	__atomic_fetch_add(&g_cpus_online, 1, __ATOMIC_SEQ_CST);

	smp_dbg("PERCPU: CPU %u initialized (APIC ID %u, percpu at %p)\n",
		cpu_id, apic_id, (void *)percpu);
}

percpu_t *percpu_get(uint32_t cpu_id)
{
	if (cpu_id >= MAX_CPUS) {
		return NULL;
	}
	return g_percpu_ptrs[cpu_id];
}

uint32_t percpu_get_online_count(void)
{
	return g_cpus_online;
}

// ============================================================================
// Per-CPU Run Queue Functions
// ============================================================================

/* percpu_runqueue_enqueue/_dequeue/_enqueue_cpu used to live here, and they
 * were a second implementation of the run queue over the SAME
 * runqueue_head/tail/length fields the scheduler uses -- linked through
 * `task->next', which is the GLOBAL TASK LIST pointer, not `task->rq_next'.
 *
 * Anything calling them would have corrupted the global task list, built a
 * queue the scheduler cannot walk, and left on_rq false on a task the queue
 * still points at -- which is exactly the state rq_enqueue_locked() reports as
 * "already in queue".  Nothing did call them; they were dead, and deleted
 * rather than left as a trap for whoever wired them up next.  The run queue
 * has one implementation, in sched.c.
 */

uint32_t percpu_runqueue_length(uint32_t cpu_id)
{
	if (cpu_id >= MAX_CPUS || !g_percpu_ptrs[cpu_id]) {
		return 0;
	}
	return g_percpu_ptrs[cpu_id]->runqueue_length;
}

uint32_t percpu_find_least_loaded_cpu(void)
{
	uint32_t min_length = 0xFFFFFFFF;
	uint32_t min_cpu = 0;

	for (uint32_t i = 0; i < g_cpus_online; i++) {
		if (g_percpu_ptrs[i]) {
			uint32_t length = g_percpu_ptrs[i]->runqueue_length;
			if (length < min_length) {
				min_length = length;
				min_cpu = i;
			}
		}
	}

	return min_cpu;
}

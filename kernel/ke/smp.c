// LikeOS - SMP (Symmetric Multi-Processing) Implementation
// AP startup, CPU synchronization, and SMP management
//
// Copyright (C) 2026 The LikeOS Project

#include <kernel/ke/fpu.h>
#include <kernel/ke/smp.h>
#include <kernel/hal/acpi.h>
#include <kernel/hal/lapic.h>
#include <kernel/hal/cpu_pstate.h>
#include <kernel/dev/video/fb.h> // fb_pat_program_wc_this_cpu (per-CPU PAT)
#include <kernel/ke/cpu_area.h>
#include <kernel/ke/percpu.h>
#include <kernel/io/console.h>
#include <kernel/mm/memory.h>
#include <kernel/mm/pti.h>
#include <kernel/ke/interrupt.h>
#include <kernel/ke/sched.h> // For sched_enable_smp()
#include <kernel/ke/timer.h> // For timer_rdtsc()
#include <kernel/uapi/bug.h>

// ============================================================================
// External Trampoline Symbols
// ============================================================================

extern uint8_t ap_trampoline_start[];
extern uint8_t ap_trampoline_end[];

// Offsets within trampoline (must match ap_trampoline.S)
#define AP_TRAMPOLINE_PML4_OFFSET 0x108
#define AP_TRAMPOLINE_STACK_OFFSET 0x110
#define AP_TRAMPOLINE_CPU_OFFSET 0x118
#define AP_TRAMPOLINE_ENTRY_OFFSET 0x120

// ============================================================================
// SMP State
// ============================================================================

static smp_state_t g_smp_state = SMP_STATE_BSP_ONLY;
static volatile uint32_t g_aps_started = 0;
static uint32_t g_cpu_count = 1; // At least BSP
static smp_barrier_t g_startup_barrier;

// UP (Uniprocessor) mode flag - when set to 1, spinlocks skip spinning
// since there's only one CPU and spinning would cause deadlocks.
// This is global so spinlock inline functions in sched.h can access it.
volatile uint32_t g_smp_up_mode =
	1; // Default to UP mode until SMP is initialized

// AP trampoline address (set from boot_info or fallback to default)
static uint64_t g_ap_trampoline_addr = 0;

// Per-AP stacks
static uint8_t *g_ap_stacks[MAX_CPUS] = { 0 };

uint64_t smp_ap_stack(uint32_t cpu_id, uint64_t *size)
{
	*size = AP_STACK_SIZE;
	return cpu_id < MAX_CPUS ? (uint64_t)g_ap_stacks[cpu_id] : 0;
}

// Volatile flag for AP startup synchronization
static volatile int g_ap_ready = 0;

// ============================================================================
// AP Entry Point
// ============================================================================

// Enable SSE/FPU on this CPU
static inline void ap_enable_sse(void)
{
	uint64_t cr0, cr4;

	// Read CR0
	__asm__ volatile("mov %%cr0, %0" : "=r"(cr0));

	// Match BSP CR0 settings (0x80010033):
	// Clear CD (bit 30) - enable caching (INIT sets CD=1)
	// Clear NW (bit 29) - enable write-through (INIT sets NW=1)
	// Clear EM (bit 2)  - disable x87 emulation
	// Set   NE (bit 5)  - native FPU error reporting
	// Set   MP (bit 1)  - enable FPU monitoring
	cr0 &= ~((1ULL << 30) | (1ULL << 29) | (1ULL << 2)); // Clear CD, NW, EM
	cr0 |= (1ULL << 5) | (1ULL << 1); // Set NE, MP

	__asm__ volatile("mov %0, %%cr0" : : "r"(cr0));

	// Read CR4
	__asm__ volatile("mov %%cr4, %0" : "=r"(cr4));

	// Match BSP CR4 settings (0x6e8):
	// Set OSFXSR (bit 9)    - enable FXSAVE/FXRSTOR
	// Set OSXMMEXCPT (bit 10) - enable SIMD exceptions
	// Set MCE (bit 6)       - Machine Check Enable
	// Set DE  (bit 3)       - Debugging Extensions (DR4/DR5 trapping)
	cr4 |= (1ULL << 10) | (1ULL << 9) | (1ULL << 6) | (1ULL << 3);

	__asm__ volatile("mov %0, %%cr4" : : "r"(cr4));

	// Initialize FPU
	__asm__ volatile("fninit");
}

__no_stack_protector void ap_entry(void)
{
	// CRITICAL: Enable SSE/FPU first, before any code that might use SSE
	// (such as optimized memcpy in kernel functions)
	ap_enable_sse();

	// CRITICAL: Load kernel's GDT and IDT first thing!
	// The AP is currently using the trampoline's minimal GDT but with
	// KERNEL-COMPATIBLE selectors (CS=0x08, DS/SS=0x10) so no far jump needed.
	// Just load the kernel GDT/IDT and we're good to go.

	// Load kernel GDT
	void *gdt_desc = gdt_get_descriptor();
	__asm__ volatile("lgdt (%0)" : : "r"(gdt_desc) : "memory");

	// No far jump needed! The trampoline uses CS=0x08 and DS/SS=0x10
	// which are exactly the same selectors as the kernel GDT.
	// The selectors point to equivalent descriptors, so loading the
	// kernel GDT seamlessly replaces the trampoline GDT.

	// Load kernel IDT
	void *idt_desc = interrupts_get_idt_descriptor();
	__asm__ volatile("lidt (%0)" : : "r"(idt_desc) : "memory");

	// Now we can safely use the kernel's exception handlers

	// We're now running on an AP in long mode with kernel GDT/IDT
	// Get our CPU ID from the trampoline data
	uint32_t cpu_id = *(volatile uint32_t *)(phys_to_virt(
		g_ap_trampoline_addr + AP_TRAMPOLINE_CPU_OFFSET));

	/* percpu_init_cpu() must not see a wrong number: with 0 it would write
	 * over the boot processor's data.  But a report needs per-CPU data (the
	 * stack protector's value for a start), so there is a blank one for as
	 * long as this processor has none.  They start one at a time. */
	static percpu_t blank;

	blank.self = &blank;
	write_gs_base((uint64_t)&blank);
	BUG_ON(cpu_id == 0); /* AP with cpu_id==0 would alias the BSP */
	BUG_ON(cpu_id >= MAX_CPUS); /* AP cpu_id out of percpu array bounds */

	// Get our APIC ID via CPUID (safe before lapic_init)
	// We use CPUID because LAPIC MMIO access may not be safe until lapic_init()
	uint32_t apic_id = lapic_get_id_cpuid();

	// Its own per-CPU data, GDT, IDT and TSS
	cpu_area_load(cpu_id);

	// Initialize per-CPU data for this AP
	percpu_init_cpu(cpu_id, apic_id);
	pti_init_cpu();

	// Enable NX bit in EFER (per-CPU MSR)
	mm_enable_nx();

	// Enable SMEP/SMAP (per-CPU CR4 bits)
	mm_enable_smep_smap();
	/* Same XCR0 as the BSP: a task's XSAVE image must mean the same
	 * thing on whichever CPU restores it. */
	fpu_init_cpu();

	// Program IA32_PAT entry 1 = WC (per-CPU MSR; must match the BSP or the
	// framebuffer runs effective-UC on this AP -- ~90x slower flushes).
	fb_pat_program_wc_this_cpu();

	// Request max-performance frequency behavior on this AP (per-CPU HWP MSR).
	cpu_pstate_init(0);

	// Initialize SYSCALL/SYSRET MSRs (STAR, LSTAR, SFMASK, EFER.SCE are per-CPU)
	// Without this, any 'syscall' instruction on this AP would cause #UD
	mm_initialize_syscall();

	// Initialize LAPIC for this CPU
	lapic_init();

	// Initialize per-CPU scheduler (creates idle task, sets current_task)
	sched_init_ap(cpu_id);

	// Signal that we're ready
	__atomic_fetch_add(&g_aps_started, 1, __ATOMIC_SEQ_CST);
	__atomic_store_n(&g_ap_ready, 1, __ATOMIC_SEQ_CST);

	smp_dbg("SMP: AP %u started (APIC ID %u)\n", cpu_id, apic_id);

	// Enable interrupts
	__asm__ volatile("sti");

	/* This CPU's tick, at the boot CPU's rate.  A time slice is counted
	 * in ticks, so at the 100 Hz these processors used to run while the
	 * boot CPU ran 200 Hz, a task woken behind another here waited up to
	 * 20 ms for its turn instead of 10. */
	lapic_timer_start(200);

	// Enter idle loop - the scheduler/timer will preempt us when work arrives.
	// When a task is enqueued to our run queue (by fork, wake, or load balance),
	// the enqueuer sends a reschedule IPI which wakes us from HLT, and the
	// next timer tick will call sched_preempt() to switch to the new task.
	while (1) {
		__asm__ volatile("sti; hlt");
	}
}

// ============================================================================
// SMP Initialization
// ============================================================================

void smp_init(uint64_t trampoline_addr)
{
	smp_dbg("SMP: Initializing...\n");

	// Set AP trampoline address (from bootloader or fallback to default)
	if (trampoline_addr != 0 && trampoline_addr < 0x100000 &&
	    (trampoline_addr & 0xFFF) == 0) {
		g_ap_trampoline_addr = trampoline_addr;
		smp_dbg("SMP: Using bootloader-provided trampoline at 0x%lx\n",
			trampoline_addr);
	} else {
		g_ap_trampoline_addr = AP_TRAMPOLINE_ADDR_DEFAULT;
		if (trampoline_addr != 0) {
			smp_dbg("SMP: Invalid trampoline address 0x%lx, using default 0x%lx\n",
				trampoline_addr, g_ap_trampoline_addr);
		} else {
			smp_dbg("SMP: Using default trampoline address 0x%lx\n",
				g_ap_trampoline_addr);
		}
	}

	// Get CPU count from ACPI
	g_cpu_count = acpi_get_cpu_count();
	if (g_cpu_count == 0) {
		g_cpu_count = 1; // At least BSP
	}

	if (g_cpu_count > MAX_CPUS) {
		smp_dbg("SMP: Limiting CPU count from %u to %u\n", g_cpu_count,
			MAX_CPUS);
		g_cpu_count = MAX_CPUS;
	}

	smp_dbg("SMP: %u CPU(s) detected\n", g_cpu_count);

	// Set UP mode flag based on CPU count
	// When only one CPU is present, spinlocks should not spin
	g_smp_up_mode = (g_cpu_count == 1) ? 1 : 0;

	// Initialize BSP's LAPIC
	lapic_init();

	// Calibrate LAPIC timer on BSP before starting any APs.
	// This populates the global lapic_timer_freq so that APs simply
	// reuse the cached value — no per-AP calibration, no CMOS/PIT
	// contention, no races.
	lapic_timer_calibrate();

	// Update BSP's per-CPU data with APIC ID
	percpu_t *bsp = this_cpu();
	bsp->apic_id = lapic_get_id();

	// Enable SMP mode in scheduler (use per-CPU current task)
	sched_enable_smp();

	if (g_cpu_count == 1) {
		smp_dbg("SMP: Single CPU system, no APs to start\n");
		g_smp_state = SMP_STATE_RUNNING;
		return;
	}

	// Initialize startup barrier
	smp_barrier_init(&g_startup_barrier, g_cpu_count);

	g_smp_state = SMP_STATE_STARTING_APS;
}

void smp_boot_aps(void)
{
	if (g_cpu_count <= 1) {
		return;
	}

	smp_dbg("SMP: Starting %u Application Processor(s)...\n",
		g_cpu_count - 1);

	// Copy trampoline code to low memory (at bootloader-reserved address)
	size_t trampoline_size =
		(size_t)(ap_trampoline_end - ap_trampoline_start);
	void *trampoline_dest = phys_to_virt(g_ap_trampoline_addr);
	mm_memcpy(trampoline_dest, ap_trampoline_start, trampoline_size);

	// CRITICAL: Identity-map the trampoline page so APs can execute after enabling paging
	// The kernel removed identity mapping earlier, but APs need it to complete the mode switch
	if (!mm_identity_map_for_smp(g_ap_trampoline_addr,
				     trampoline_size + 0x200)) {
		kprintf("SMP: ERROR: Failed to identity-map trampoline!\n");
		return;
	}

	smp_dbg("SMP: Trampoline copied to 0x%lx, size=%u bytes\n",
		g_ap_trampoline_addr, (uint32_t)trampoline_size);

	// Get PML4 physical address for APs (same as BSP)
	uint64_t pml4_phys;
	__asm__ volatile("mov %%cr3, %0" : "=r"(pml4_phys));
	pml4_phys &= 0x000FFFFFFFFFF000ULL;
	BUG_ON(pml4_phys == 0);
	BUG_ON(pml4_phys & (PAGE_SIZE - 1)); /* PML4 must be page-aligned */

	smp_dbg("SMP: BSP PML4 physical address = %p\n",
		(void *)pml4_phys);

	// Store PML4 address in trampoline
	volatile uint64_t *pml4_ptr = (volatile uint64_t *)(phys_to_virt(
		g_ap_trampoline_addr + AP_TRAMPOLINE_PML4_OFFSET));
	*pml4_ptr = pml4_phys;

	// Memory barrier to ensure write is visible
	__asm__ volatile("mfence" ::: "memory");

	// Verify the write
	uint64_t verify = *pml4_ptr;
	smp_dbg("SMP: PML4 written to 0x%lx, readback = %p\n",
		g_ap_trampoline_addr + AP_TRAMPOLINE_PML4_OFFSET,
		(void *)verify);

	if (verify != pml4_phys) {
		kprintf("SMP: ERROR: PML4 write verification failed!\n");
		return;
	}

	// Store entry point address
	*(volatile uint64_t *)(phys_to_virt(g_ap_trampoline_addr +
					    AP_TRAMPOLINE_ENTRY_OFFSET)) =
		(uint64_t)ap_entry;
	__asm__ volatile("mfence" ::: "memory");

	// Start each AP
	acpi_info_t *acpi_info = acpi_get_info();
	BUG_ON(acpi_info == NULL);
	uint32_t ap_index = 1; // Skip BSP (index 0)

	for (uint32_t i = 0; i < acpi_info->cpu_count && ap_index < g_cpu_count;
	     i++) {
		cpu_info_t *cpu = &acpi_info->cpus[i];

		// Skip BSP
		if (cpu->bsp || cpu->apic_id == this_cpu()->apic_id) {
			continue;
		}

		// Skip disabled CPUs
		if (!cpu->enabled && !cpu->online_capable) {
			continue;
		}

		smp_dbg("SMP: Starting AP %u (APIC ID %u)...\n", ap_index,
			cpu->apic_id);

		// Allocate stack for this AP.  Use a GUARDED kstack (guard page
		// below the usable region) rather than a plain kalloc: this is
		// the stack the AP runs its bringup AND its idle loop on (the
		// idle task's sp is overwritten with this stack on its first
		// context switch, so the separately-allocated guarded idle
		// stack in sched_init_ap goes unused).  Without a guard page an
		// idle-stack overflow — the idle task services interrupts and
		// nested IRQs on this stack — would SILENTLY corrupt adjacent
		// kalloc memory (a task_t->sp, a malloc chunk, ...) instead of
		// faulting, surfacing much later as unrelated corruption.  The
		// AP shares the BSP's kernel PML4 (CR3 set in the trampoline
		// before RSP), so this guarded-region address is mapped for it.
		g_ap_stacks[ap_index] =
			(uint8_t *)mm_alloc_guarded_kstack(AP_STACK_SIZE);
		if (!g_ap_stacks[ap_index]) {
			kprintf("SMP: Failed to allocate stack for AP %u\n",
				ap_index);
			continue;
		}

		if (!cpu_area_create(ap_index) || !pti_map_cpu(ap_index)) {
			mm_free_guarded_kstack(g_ap_stacks[ap_index],
					       AP_STACK_SIZE);
			g_ap_stacks[ap_index] = NULL;
			continue;
		}

		// Store stack pointer (stack grows down, so point to top)
		uint64_t stack_top =
			(uint64_t)(g_ap_stacks[ap_index] + AP_STACK_SIZE);
		stack_top &= ~0xFULL; // 16-byte align
		*(volatile uint64_t *)(phys_to_virt(
			g_ap_trampoline_addr + AP_TRAMPOLINE_STACK_OFFSET)) =
			stack_top;

		// Store CPU ID
		*(volatile uint32_t *)(phys_to_virt(g_ap_trampoline_addr +
						    AP_TRAMPOLINE_CPU_OFFSET)) =
			ap_index;

		// Reset ready flag
		__atomic_store_n(&g_ap_ready, 0, __ATOMIC_SEQ_CST);

		// Send INIT IPI
		lapic_send_init(cpu->apic_id);

		// Wait 10ms (use TSC-based delay — PIT is unreliable on some hardware)
		lapic_delay_ms(10);

		// Send first SIPI (vector = page number)
		lapic_send_sipi(cpu->apic_id, g_ap_trampoline_addr >> 12);

		// Wait 200us
		lapic_delay_us(200);

		// If AP hasn't started, send second SIPI
		if (!__atomic_load_n(&g_ap_ready, __ATOMIC_SEQ_CST)) {
			lapic_send_sipi(cpu->apic_id,
					g_ap_trampoline_addr >> 12);

			// Wait for AP to start (with timeout)
			uint32_t timeout = AP_STARTUP_TIMEOUT_MS;
			while (!__atomic_load_n(&g_ap_ready,
						__ATOMIC_SEQ_CST) &&
			       timeout > 0) {
				lapic_delay_ms(1);
				timeout--;
			}
		}

		if (__atomic_load_n(&g_ap_ready, __ATOMIC_SEQ_CST)) {
			cpu->started = true;
			ap_index++;
		} else {
			// Give it a bit more time - there's a race between AP setting g_ap_ready
			// and BSP checking it
			lapic_delay_ms(50);
			if (__atomic_load_n(&g_ap_ready, __ATOMIC_SEQ_CST)) {
				cpu->started = true;
				ap_index++;
			} else {
				kprintf("SMP: AP %u (APIC ID %u) failed to start\n",
					ap_index, cpu->apic_id);
				// IMPORTANT: Still increment ap_index so the next AP gets a unique ID
				// Otherwise two APs could get the same cpu_id, corrupting per-CPU data
				ap_index++;
			}
		}
	}

	// All APs have started (or timed out), remove trampoline identity mapping
	mm_remove_smp_identity_map(g_ap_trampoline_addr,
				   trampoline_size + 0x200);

	g_smp_state = SMP_STATE_RUNNING;
	smp_dbg("SMP: %u AP(s) started successfully\n", g_aps_started);
}

void smp_wait_for_aps(void)
{
	// Wait for all expected APs to start
	while (__atomic_load_n(&g_aps_started, __ATOMIC_SEQ_CST) <
	       g_cpu_count - 1) {
		__asm__ volatile("pause" ::: "memory");
	}
}

uint32_t smp_get_cpu_count(void)
{
	return g_cpu_count;
}

uint32_t smp_get_aps_started(void)
{
	return g_aps_started;
}

bool smp_is_enabled(void)
{
	return g_cpu_count > 1;
}

smp_state_t smp_get_state(void)
{
	return g_smp_state;
}

// ============================================================================
// CPU Synchronization Barriers
// ============================================================================

void smp_barrier_init(smp_barrier_t *barrier, uint32_t count)
{
	barrier->count = count;
	barrier->waiting = 0;
	barrier->sense = 0;
}

void smp_barrier_wait(smp_barrier_t *barrier)
{
	uint32_t local_sense = !barrier->sense;

	if (__atomic_add_fetch(&barrier->waiting, 1, __ATOMIC_SEQ_CST) ==
	    barrier->count) {
		// Last one to arrive - reset and release
		barrier->waiting = 0;
		__atomic_store_n(&barrier->sense, local_sense,
				 __ATOMIC_SEQ_CST);
	} else {
		// Wait for sense to change
		while (__atomic_load_n(&barrier->sense, __ATOMIC_SEQ_CST) !=
		       local_sense) {
			__asm__ volatile("pause" ::: "memory");
		}
	}
}

// ============================================================================
// Cross-CPU Function Calls (IPIs)
// ============================================================================

void smp_send_reschedule(uint32_t cpu_id)
{
	WARN_ON(cpu_id >= g_cpu_count);
	if (cpu_id >= g_cpu_count) {
		return;
	}

	percpu_t *target = percpu_get(cpu_id);
	if (target) {
		lapic_send_ipi(target->apic_id, IPI_RESCHEDULE_VECTOR);
	}
}

/* The block softirq's IPI: like the reschedule IPI, one fixed interrupt
 * to the named CPU, sent by the block layer when it puts completions on a
 * done list that was empty (so a burst costs one). */
void smp_send_block_softirq(uint32_t cpu_id)
{
	percpu_t *target;

	if (WARN_ON_ONCE(cpu_id >= g_cpu_count))
		return;
	target = percpu_get(cpu_id);
	if (target)
		lapic_send_ipi(target->apic_id, IPI_BLOCK_SOFTIRQ_VECTOR);
}

void smp_send_reschedule_all(void)
{
	lapic_send_ipi_all_excl_self(IPI_RESCHEDULE_VECTOR);
}

void smp_tlb_shootdown(void)
{
	lapic_send_ipi_all_excl_self(IPI_TLB_SHOOTDOWN);
}

// Monotonic generation counter for TLB shootdowns.  Each new shootdown
// increments this counter.  The per-CPU array records the last generation
// each CPU has processed.  The sender waits until all remote CPUs' recorded
// generation >= the new generation.
//
// Compared to a reset-to-zero count:
//  - Late acks from a timed-out previous shootdown read the CURRENT
//    (newer) generation and store it, so they can only help the current
//    or future shootdown — never corrupt a stale count.
//  - If two IPIs are coalesced (edge-triggered LAPIC drops the second
//    because the first is still pending in the IRR), the single delivery
//    reads the current gen (which may already be the newer one) and
//    records it.  Because the handler performs a full CR3 reload, all PTE
//    modifications visible at that point are flushed regardless.
static volatile uint64_t g_tlb_gen = 0;
static volatile uint64_t g_tlb_cpu_gen[MAX_CPUS]; // zero-initialised by BSS
/* The newest generation that asked for the kernel's own, global translations
 * to go.  Loading CR3 leaves those alone, so a CPU that has not answered it
 * yet has to flush everything, whatever the request it is looking at asks
 * for.  Written under g_tlb_shootdown_lock, before the generation itself. */
static volatile uint64_t g_tlb_kernel_gen = 0;

// Spinlock to serialize TLB shootdowns so only one sender is active at a
// time (required: the sender iterates g_tlb_cpu_gen while holding the lock).
static spinlock_t g_tlb_shootdown_lock = SPINLOCK_INIT("tlb_shootdown");

// Set once the BSP has parked the other CPUs via smp_halt_others().
// After this point, remote CPUs will never ACK IPIs again, so any further
// TLB-shootdown sync would always time out.  We short-circuit it: a local
// invlpg/CR3 reload by the caller is sufficient since the BSP is the only
// CPU still executing.
static volatile int g_smp_others_halted = 0;

// ============================================================================
// NMI-based "where is that CPU stuck?" diagnostic
//
// When smp_tlb_shootdown_sync() times out waiting for a CPU to ACK, that CPU
// is almost certainly spinning in a cli'd kernel section and cannot service
// fixed-delivery IPIs.  NMIs ignore the IF flag, so we can still get a
// snapshot of where the CPU actually is by sending an NMI and having the
// receiving CPU's INT 2 handler record its RIP, RSP, syscall_nr, and
// current task into a per-CPU buffer.  The sender then prints what it
// captured.  No locks: the handler writes to its own slot only, the sender
// only reads after the armed→captured handshake completes.
// ============================================================================

typedef struct {
	volatile int armed; /* 0=idle, 1=sender armed, 2=handler captured */
	uint64_t rip;
	uint64_t rsp;
	uint64_t rflags;
	int syscall_nr;
	int preempt_count;
	int interrupt_nesting;
	int tid;
	char comm[16];
} smp_nmi_capture_t;

static smp_nmi_capture_t g_nmi_capture[MAX_CPUS];

/* Match interrupt.c's REGS_* layout.  These are file-local constants so
 * smp.c doesn't have to include the private header. */
#define SMP_REGS_RIP 17
#define SMP_REGS_RSP 20 /* iret frame: rip,cs,rflags,rsp,ss */
#define SMP_REGS_RFLAGS 19
#define SMP_REGS_CS 18

int smp_nmi_capture_record(uint64_t *regs)
{
	/* If CS in the iret frame is user (CPL=3), just absorb the NMI: a
     * CPU that was running user code is not stuck in the kernel, and there
     * is nothing to capture.
     *
     * Similarly: even in kernel mode, if armed != 1 (no probe pending
     * for this CPU, or already captured by a previous NMI), absorb
     * rather than fall through to kernel_oops.  Spurious platform NMIs
     * (VMware snapshot signals, perfctr overflow, watchdogs) would
     * otherwise convert into a silent system kill via smp_halt_others. */

	uint64_t cs = regs[SMP_REGS_CS];
	if ((cs & 3) == 3) {
		/* NMI interrupted user mode: absorb. */
		return 1;
	}

	/* Kernel mode.  Use the per-CPU armed flag as the "this NMI is mine"
     * signal. */
	uint32_t cpu = this_cpu_id();
	if (cpu >= MAX_CPUS)
		return 1; /* absorb rather than oops on garbage */

	smp_nmi_capture_t *c = &g_nmi_capture[cpu];
	int armed = __atomic_load_n(&c->armed, __ATOMIC_ACQUIRE);

	if (armed == 1) {
		c->rip = regs[SMP_REGS_RIP];
		c->rsp = regs[SMP_REGS_RSP];
		c->rflags = regs[SMP_REGS_RFLAGS];

		percpu_t *p = this_cpu();
		c->preempt_count = p ? p->preempt_count : 0;
		/* without this NMI itself */
		c->interrupt_nesting =
			p ? p->interrupt_nesting & HARDIRQ_NESTING_MASK : 0;
		c->syscall_nr = p ? p->current_syscall_nr : -1;

		task_t *t = p ? p->current_task : NULL;
		c->tid = t ? t->id : -1;
		if (t) {
			int i;
			for (i = 0; i < 15 && t->comm[i]; i++)
				c->comm[i] = t->comm[i];
			c->comm[i] = 0;
		} else {
			c->comm[0] = 0;
		}
		__atomic_store_n(&c->armed, 2, __ATOMIC_RELEASE);
	}
	/* For armed==0 (no probe pending) or armed==2 (already captured by a
     * prior NMI in this probe round), silently absorb.  We trade the
     * ability to oops on a "real" platform NMI for not converting
     * spurious NMIs into smp_halt_others. */
	return 1;
}

/* Sender side: probe one lagging CPU.  Returns 1 if capture succeeded and
 * fills *out; 0 if the NMI never landed (CPU is wedged so badly even NMI
 * doesn't deliver — e.g. SHUTDOWN/INIT or stuck in a triple-fault loop). */
static int smp_nmi_probe(uint32_t cpu, smp_nmi_capture_t *out)
{
	if (cpu >= MAX_CPUS)
		return 0;
	smp_nmi_capture_t *c = &g_nmi_capture[cpu];

	/* Reset and arm. */
	c->armed = 0;
	__atomic_store_n(&c->armed, 1, __ATOMIC_RELEASE);

	percpu_t *p = percpu_get(cpu);
	if (!p) {
		c->armed = 0;
		return 0;
	}
	lapic_send_nmi(p->apic_id);

	/* NMI delivery is essentially synchronous, but be generous: spin
     * ~50 ms before giving up.  We poll with pause; this thread is not
     * holding any lock at this point (sync's main lock was released
     * before the wait loop). */
	uint64_t tsc_freq = lapic_get_tsc_freq();
	uint64_t tsc_50ms = (tsc_freq ? tsc_freq : 1000000000ULL) / 20;
	uint64_t deadline = timer_rdtsc() + tsc_50ms;
	while (timer_rdtsc() < deadline) {
		if (__atomic_load_n(&c->armed, __ATOMIC_ACQUIRE) == 2) {
			*out = *c;
			return 1;
		}
		__asm__ volatile("pause" ::: "memory");
	}
	return 0;
}

int smp_others_halted(void)
{
	return g_smp_others_halted;
}

/* What the current shootdown generation asks each receiver to invalidate.
 *
 * The request travels beside the IPI, not in it: written under
 * g_tlb_shootdown_lock immediately before the generation is published, read by
 * the handler.  One slot is enough because senders serialize on that lock --
 * but a receiver can still be LATE, handling generation N's interrupt after
 * generation N+1 has overwritten this.  That is why the receiver only honours
 * the request when three things line up (see the handler): the stamp here
 * matches the generation it read, that generation is exactly one past its own
 * last ack, and there is a page list at all.  Any other combination -- a
 * coalesced pair of IPIs, a stamp from a newer request, a request with no
 * list -- falls back to the full reload, which invalidates everything and so
 * covers every request it might have missed.  The stamp is written BEFORE the
 * fields and the fields before the generation, so on this architecture's
 * ordered stores a receiver that sees newer fields necessarily sees the newer
 * stamp and rejects the mixture. */
static struct {
	volatile uint64_t gen; /* generation this request belongs to */
	volatile uint64_t pml4_phys; /* 0 = every address space */
	volatile uint32_t naddr; /* 0 = flush everything */
	volatile uint64_t change; /* number of the change (mm/pti.h) */
	volatile uint64_t addr[TLB_SHOOTDOWN_PAGE_CEILING];
} g_tlb_flush_req;

/* Who has to answer a request. */
struct tlb_request {
	uint64_t gen;
	uint64_t mask; /* ~0: everybody */
	uint32_t self; /* but the CPU that has sent it */
	uint32_t online; /* and those that came later */
};

/* Tell the other CPUs.  False: there is nobody to wait for. */
static bool tlb_shootdown_send(uint64_t pml4_phys, const uint64_t *vaddrs,
			       uint32_t naddr, bool kernel, uint64_t change,
			       struct tlb_request *req)
{
	if (g_smp_others_halted)
		return false;

	uint32_t online = percpu_get_online_count();
	if (online <= 1)
		return false;

	// The lock serializes the gen-increment + IPI-send pair so each sender
	// gets a unique, monotonically increasing generation number.  The lock
	// is held only for those two operations; it is released BEFORE the
	// ack-wait loop so the sender can receive TLB IPIs from other CPUs
	// while waiting (see the unlock below).
	//
	// We must keep IRQs disabled while holding the lock to prevent the
	// timer IRQ from preempting and abandoning the lock (lock-holder
	// preemption deadlock).  The lock hold time is tiny (~10 ns: one
	// atomic add + mfence + LAPIC write), so this is safe.
	//
	// While spinning on the trylock we open brief IRQ windows so this CPU
	// can respond to TLB IPIs from the current lock holder.
	uint64_t irq_flags = local_irq_save();
	while (!spin_trylock(&g_tlb_shootdown_lock)) {
		local_irq_restore(irq_flags);
		// Brief window: IRQs enabled — respond to pending TLB IPIs etc.
		__asm__ volatile("pause" ::: "memory");
		irq_flags = local_irq_save();
	}
	// Lock acquired with IRQs disabled.

	/* Describe this request before publishing its generation.  g_tlb_gen
	 * is stable here -- only senders advance it and they all hold this
	 * lock -- so the stamp can name the generation before the atomic add
	 * makes it visible.  Order matters and is stated above the struct:
	 * stamp, then fields, then the generation itself. */
	g_tlb_flush_req.gen = g_tlb_gen + 1;
	g_tlb_flush_req.pml4_phys = pml4_phys;
	if (naddr > TLB_SHOOTDOWN_PAGE_CEILING)
		naddr = 0; /* too many to name: ask for everything */
	g_tlb_flush_req.naddr = naddr;
	g_tlb_flush_req.change = change;
	for (uint32_t i = 0; i < naddr; i++)
		g_tlb_flush_req.addr[i] = vaddrs[i];
	if (kernel)
		__atomic_store_n(&g_tlb_kernel_gen, g_tlb_gen + 1,
				 __ATOMIC_RELEASE);

	// Advance the global generation.  The handler on each remote CPU reads
	// this value BEFORE its CR3 reload and stores it in g_tlb_cpu_gen.
	// Using __ATOMIC_SEQ_CST ensures the store is globally ordered — in
	// particular, all preceding PTE writes (done by the caller before
	// invoking us) are visible to any CPU that subsequently reads gen and
	// then reloads CR3.
	uint64_t new_gen = __atomic_add_fetch(&g_tlb_gen, 1, __ATOMIC_SEQ_CST);

	// Belt-and-suspenders mfence: guarantees all non-atomic PTE writes by
	// the caller are flushed from the store buffer before the IPI is sent.
	__asm__ volatile("mfence" ::: "memory");

	/* Which CPUs the wait below must hear from.
	 *
	 * For a request against ONE address space: only the CPUs that hold it
	 * loaded -- active or incoming -- right now.  A CPU that does not is
	 * provably clean (no address-space identifiers in the TLB, no global
	 * user mappings: its last CR3 load discarded every translation of this
	 * space), and one that LOADS it after this snapshot walks the page
	 * tables as the caller has already rewritten them -- the same argument
	 * the skip-entirely gate rests on, taken per CPU instead of
	 * all-or-nothing.  The mfence above orders those PTE writes before
	 * this scan.  (Where there are such identifiers, smp_tlb_flush_here() has
	 * seen to it that the load discards them.)
	 *
	 * What this buys is not the interrupt cost -- the broadcast still goes
	 * everywhere, and a non-holder answers with one cheap acknowledge --
	 * it is the WAIT: an idle CPU is by definition not a holder, and on a
	 * loaded host the hypervisor can leave a halted virtual CPU unscheduled
	 * for tens of milliseconds.  Waiting on those made every resolved
	 * copy-on-write fault and small unmap pay an idle CPU's wake-up
	 * latency; the measured stalls were 50-190 ms with the lagging CPU
	 * always an idle one.
	 *
	 * A request with no particular address space (pml4 0: kernel mappings,
	 * which every CPU can hold) still waits for everyone. */
	uint64_t wait_mask = ~0ULL;
	if (pml4_phys) {
		wait_mask = 0;
		for (uint32_t c = 0; c < online && c < 64; c++) {
			percpu_t *p = percpu_get(c);

			if (!p)
				continue;
			if (__atomic_load_n(&p->mmu_active_pml4,
					    __ATOMIC_ACQUIRE) == pml4_phys ||
			    __atomic_load_n(&p->mmu_incoming_pml4,
					    __ATOMIC_ACQUIRE) == pml4_phys)
				wait_mask |= 1ULL << c;
		}
	}

	/* Interrupt only the CPUs that have to answer.  The argument above
	 * that makes a non-holder provably clean makes interrupting it
	 * pointless too, and on a hypervisor every interrupt to a halted
	 * virtual CPU is a wake-up the host has to schedule: a multi-threaded
	 * process unmapping memory woke every idle CPU of the machine each
	 * time.  A request with no particular address space still goes to
	 * everyone. */
	if (wait_mask == ~0ULL) {
		lapic_send_ipi_all_excl_self(IPI_TLB_SHOOTDOWN);
	} else {
		uint32_t self = this_cpu_id();

		for (uint32_t c = 0; c < online && c < 64; c++) {
			percpu_t *p;

			if (c == self || !(wait_mask & (1ULL << c)))
				continue;
			p = percpu_get(c);
			if (p)
				lapic_send_ipi(p->apic_id, IPI_TLB_SHOOTDOWN);
		}
	}

	req->gen = new_gen;
	req->mask = wait_mask;
	req->self = this_cpu_id();
	req->online = online;

	// CRITICAL FIX: Release the lock and re-enable IRQs BEFORE the wait loop.
	//
	// Previously the wait held IRQs disabled for up to ~3 ms (10 M pauses).
	// During that window the SENDER could not receive TLB IPIs sent by other
	// CPUs.  Those IPIs accumulated in the LAPIC IRR (coalesced to one), the
	// other senders timed out, and the lagging CPU's per-CPU gen never
	// advanced — producing the repeating "CPU3 gen=786 (expected>=795)"
	// timeout messages.
	//
	// Why this is safe:
	//  • smp_tlb_shootdown_sync() is never called from interrupt handlers
	//    (confirmed: e1000e_remap_dma_region is init-time, not IRQ path;
	//     slab_free is process context only).
	//  • sched_preempt() explicitly does NOT call dead_thread_reap()
	//    (see sched.c comment), so the timer-IRQ re-entrancy concern that
	//    motivated holding the lock through the wait is not a real risk.
	//  • With per-CPU gen tracking, concurrent senders are correct: each
	//    gets a unique monotone gen from the atomic add; the handler stores
	//    the g_tlb_gen it read before its CR3 reload, which satisfies all
	//    senders whose gen <= the stored value.
	//  • Task migration during the wait is safe: IPI handlers update
	//    g_tlb_cpu_gen[cpu] on the hardware CPU, independent of which task
	//    is scheduled there.  The wait loop's cpu_gen[c] reads are correct
	//    regardless of where the waiting task runs.
	spin_unlock(&g_tlb_shootdown_lock);
	local_irq_restore(irq_flags); // IRQs re-enabled for the wait loop
	return true;
}

/* Until they have done it.  Who waits may be moved to another CPU meanwhile:
 * what counts is where the request came from.  False: not every CPU has
 * answered. */
static bool tlb_shootdown_wait(const struct tlb_request *req)
{
	uint64_t new_gen = req->gen, wait_mask = req->mask;
	uint32_t my_cpu = req->self, online = req->online;

	// Wait for every remote CPU to record gen >= new_gen in its per-CPU
	// slot.  A CPU records new_gen (or higher) only after completing a full
	// CR3 reload, so seeing the value here proves the TLB was flushed.
	//
	// Correctness under IPI coalescing: if two IPI deliveries to a CPU are
	// merged into one (edge-triggered LAPIC), the single handler fires,
	// reads g_tlb_gen (which may already be >= new_gen by then), reloads
	// CR3, and records that value.  The single CR3 reload covers all PTE
	// modifications through the recorded generation, so coherence holds.
	//
	// With IRQs now enabled, this CPU can receive and ACK TLB IPIs from
	// other senders while waiting — eliminating the starvation that caused
	// the timeouts.
	// Time-based deadline: 200 ms expressed in TSC cycles.
	//
	// Each lagging CPU is re-IPIed every ~10 ms so that a vCPU that was
	// descheduled (or whose initial IPI was coalesced by the edge-triggered
	// LAPIC) receives a fresh IPI as soon as it is rescheduled.  Without
	// retries, a vCPU that was simply off-CPU when the broadcast arrived
	// would never get another chance to ACK within the deadline.
	uint64_t tsc_freq = lapic_get_tsc_freq();
	// Fall back to a conservative 1 GHz estimate if not calibrated yet.
	uint64_t tsc_1ms = (tsc_freq != 0) ? (tsc_freq / 1000) : 1000000ULL;
	uint64_t tsc_10ms = tsc_1ms * 10;
	uint64_t tsc_1000ms =
		tsc_1ms *
		1000; /* VirtualBox can deschedule a vCPU for >200 ms under load */
	uint64_t start_tsc = timer_rdtsc();
	uint64_t next_retry_tsc = start_tsc + tsc_10ms;

	/* No warning for a slow-but-successful round, deliberately.  The wait
	 * set is already only the CPUs running this address space, and an
	 * acknowledgement is one interrupt away -- so the only thing left that
	 * can make one take tens of milliseconds is a hypervisor host too busy
	 * to run that virtual CPU.  Measured under two parallel stress suites:
	 * a dozen 50-300 ms waits in seventy thousand rounds, every laggard a
	 * descheduled-but-runnable vCPU.  That is the host's scheduler, not a
	 * kernel defect, and no guest code can hurry it; a paravirtual flush
	 * channel could, but none is offered here.  The 1000 ms timeout below
	 * still reports the pathological case. */
	for (;;) {
		bool all_acked = true;
		for (uint32_t c = 0; c < online; c++) {
			if (c == my_cpu)
				continue;
			if (!(wait_mask & (1ULL << c)))
				continue; /* holds nothing of this space */
			if (__atomic_load_n(&g_tlb_cpu_gen[c],
					    __ATOMIC_ACQUIRE) < new_gen) {
				all_acked = false;
				break;
			}
		}
		if (all_acked)
			return true;

		uint64_t now = timer_rdtsc();
		if (now - start_tsc >= tsc_1000ms)
			break;

		// Every ~10 ms, re-send the IPI unicast to each CPU that is still
		// lagging.  This recovers from two failure modes:
		//   (a) The initial broadcast was received while the vCPU had IRQs
		//       disabled (e.g. holding a spinlock) — the LAPIC may have
		//       dropped or coalesced it.
		//   (b) The vCPU was descheduled by the hypervisor when the IPI
		//       arrived and the pending-bit was lost on context-switch.
		// A unicast re-IPI is cheap (~200 ns) and harmless: if the CPU has
		// already ACKed, the extra IPI fires the handler which re-records
		// the current gen (already >= new_gen), so no harm done.
		if (now >= next_retry_tsc) {
			for (uint32_t c = 0; c < online; c++) {
				if (c == my_cpu)
					continue;
				if (!(wait_mask & (1ULL << c)))
					continue;
				if (__atomic_load_n(&g_tlb_cpu_gen[c],
						    __ATOMIC_ACQUIRE) <
				    new_gen) {
					percpu_t *cp = percpu_get(c);
					if (cp)
						lapic_send_ipi(
							cp->apic_id,
							IPI_TLB_SHOOTDOWN);
				}
			}
			next_retry_tsc = now + tsc_10ms;
		}

		__asm__ volatile("pause" ::: "memory");
	}

	// Timed out — log which CPUs are lagging and NMI-probe each one so we
	// see WHERE it is stuck (RIP/RSP/task/syscall_nr).  NMIs ignore the
	// target's IF flag, so even a CPU spinning in a cli'd section will
	// service the INT 2 handler and record its state into g_nmi_capture.
	kprintf("SMP: TLB shootdown sync timeout (gen=%llu)\n",
		(unsigned long long)new_gen);
	for (uint32_t c = 0; c < online; c++) {
		if (c == my_cpu)
			continue;
		if (!(wait_mask & (1ULL << c)))
			continue;
		uint64_t cgen =
			__atomic_load_n(&g_tlb_cpu_gen[c], __ATOMIC_ACQUIRE);
		if (cgen < new_gen) {
			kprintf("  CPU%u gen=%llu (expected>=%llu)\n", c,
				(unsigned long long)cgen,
				(unsigned long long)new_gen);

			smp_nmi_capture_t cap;
			if (smp_nmi_probe(c, &cap)) {
				kprintf("    NMI: RIP=%pS RSP=%p RFLAGS=%016llx\n",
					(void *)cap.rip, (void *)cap.rsp,
					(unsigned long long)cap.rflags);
				kprintf("    NMI: task=%s tid=%d syscall_nr=%d "
					"preempt=%d in_irq_nest=%d\n",
					cap.comm[0] ? cap.comm : "?", cap.tid,
					cap.syscall_nr, cap.preempt_count,
					cap.interrupt_nesting);
			} else {
				kprintf("    NMI: probe failed (no capture within 50 ms)\n");
			}
		}
	}
	return false;
}

static bool tlb_shootdown_send_and_wait(uint64_t pml4_phys,
					const uint64_t *vaddrs, uint32_t naddr,
					bool kernel, uint64_t change)
{
	struct tlb_request req;

	return !tlb_shootdown_send(pml4_phys, vaddrs, naddr, kernel, change,
				   &req) ||
	       tlb_shootdown_wait(&req);
}

void smp_tlb_shootdown_sync(void)
{
	/* What is kept of the address spaces not in use now (mm/pti.h) would
	 * survive that: the kernel's form drops it, here as well. */
	if (pti_tagged()) {
		smp_tlb_shootdown_kernel_sync();
		return;
	}
	/* No particular address space and no page list: every receiver does
	 * the full reload, exactly as before the targeted form existed. */
	tlb_shootdown_send_and_wait(0, NULL, 0, false, 0);
}

/* This CPU too: who changed the entry may have been moved here since, from the
 * one it flushed.  Then the CPU must stay the same until the others, which
 * are all but this one, have been told. */
bool smp_tlb_shootdown_kernel_sync(void)
{
	bool done;

	percpu_preempt_disable();
	mm_flush_all_tlb();
	done = tlb_shootdown_send_and_wait(0, NULL, 0, true, 0);
	percpu_preempt_enable();
	return done;
}

/* The receiver's half of the shootdown: invalidate what the current request
 * asks for, then acknowledge.  Runs in the IPI handler with interrupts off.
 *
 * The cheap path is taken only when this interrupt can be PROVEN to describe
 * exactly one request and this CPU has missed none:
 *
 *   the generation is one past this CPU's own last ack (two or more means
 *   coalesced interrupts whose earlier requests were overwritten), AND the
 *   request's stamp equals that generation read twice, around the fields (a
 *   mismatch means a newer sender is overwriting the slot), AND the request
 *   names pages at all.
 *
 * Then: a request against an address space this CPU does not have loaded --
 * active or incoming -- needs no invalidation at all, because without address-
 * space identifiers in the TLB every CR3 load already discarded every
 * non-global translation, and user mappings are never global here.  (With
 * them pti_flush_mm() decides, by the number of the change.)  Otherwise
 * each named page is invalidated singly.  EVERY other combination falls back
 * to the full reload, which subsumes any request this CPU may have missed.
 *
 * The cheap path must acknowledge the generation it DECIDED on, not a fresh
 * read: a fresh read could name a newer request whose pages were never
 * invalidated here, and the sender of that request would then free them while
 * this CPU still holds their translations. */
void smp_tlb_shootdown_flush_and_ack(void)
{
	uint32_t me = this_cpu_id();

	/* See all PTE writes published before the generation we are about to
	 * read. */
	__asm__ volatile("mfence" ::: "memory");

	uint64_t cur = __atomic_load_n(&g_tlb_gen, __ATOMIC_ACQUIRE);
	uint64_t prev = __atomic_load_n(&g_tlb_cpu_gen[me], __ATOMIC_RELAXED);
	bool kernel = __atomic_load_n(&g_tlb_kernel_gen, __ATOMIC_ACQUIRE) >
		      prev;

	if (!kernel && g_tlb_flush_req.gen == cur && cur == prev + 1) {
		uint64_t pml4 = g_tlb_flush_req.pml4_phys;
		uint32_t n = g_tlb_flush_req.naddr;
		uint64_t change = g_tlb_flush_req.change;
		uint64_t addrs[TLB_SHOOTDOWN_PAGE_CEILING];

		if (n > 0 && n <= TLB_SHOOTDOWN_PAGE_CEILING) {
			for (uint32_t i = 0; i < n; i++)
				addrs[i] = g_tlb_flush_req.addr[i];
			/* Fields torn by a newer sender carry its newer stamp
			 * (stores are ordered, the stamp is written first), so
			 * re-reading it validates the copy just taken. */
			if (g_tlb_flush_req.gen == cur) {
				percpu_t *p = this_cpu();
				bool mine =
					pml4 == 0 ||
					__atomic_load_n(&p->mmu_active_pml4,
							__ATOMIC_ACQUIRE) ==
						pml4 ||
					__atomic_load_n(&p->mmu_incoming_pml4,
							__ATOMIC_ACQUIRE) ==
						pml4;

				if (pti_tagged()) {
					pti_flush_mm(pml4, change, addrs, n);
				} else if (mine) {
					for (uint32_t i = 0; i < n; i++)
						__asm__ volatile(
							"invlpg (%0)"
							:
							: "r"(addrs[i])
							: "memory");
				}
				__atomic_store_n(&g_tlb_cpu_gen[me], cur,
						 __ATOMIC_RELEASE);
				return;
			}
		}
	}

	/* Full reload: covers every request up to the generation read above.
	 * A newer one has its own interrupt on the way here, and may be about
	 * global translations, which this does not touch. */
	if (kernel) {
		mm_flush_all_tlb();
	} else {
		mm_flush_user_tlb();
	}
	__atomic_store_n(&g_tlb_cpu_gen[me], cur, __ATOMIC_RELEASE);
}

/*
 * Does any CPU other than this one have the address space rooted at
 * `pml4_phys` loaded?
 *
 * Two relaxed loads per CPU and no lock, against roughly a microsecond for an
 * interrupt round trip to each of them.
 */
static bool tlb_mm_loaded_elsewhere(uint64_t pml4_phys)
{
	uint32_t online = percpu_get_online_count();
	uint32_t my_cpu = this_cpu_id();

	/* Publish this CPU's page-table writes BEFORE concluding that nobody
	 * needs to hear about them.  A CPU that joins the address space after
	 * this point cannot be holding anything stale: it publishes its own
	 * arrival before loading CR3, and the load itself is serializing, so
	 * it walks the tables as they are now. */
	__asm__ volatile("mfence" ::: "memory");

	for (uint32_t c = 0; c < online; c++) {
		percpu_t *p;

		if (c == my_cpu)
			continue;
		p = percpu_get(c);
		if (!p)
			continue;
		/* Both slots: a CPU mid-switch counts as holding the address
		 * space it is leaving AND the one it is entering. */
		if (__atomic_load_n(&p->mmu_active_pml4, __ATOMIC_ACQUIRE) ==
			    pml4_phys ||
		    __atomic_load_n(&p->mmu_incoming_pml4, __ATOMIC_ACQUIRE) ==
			    pml4_phys)
			return true;
	}
	return false;
}

/* Processors that keep translations of address spaces they are not using
 * (mm/pti.h) are told by a count, before anybody looks who is using this one:
 * what is returned is the number of the change.  `naddr' 0: every page. */
static inline __attribute__((always_inline)) uint64_t
flush_here(uint64_t pml4_phys, const uint64_t *vaddrs, uint32_t naddr)
{
	if (unlikely(pti_tagged())) {
		uint64_t change;

		if (!pml4_phys) {
			mm_flush_all_tlb();
			return 0;
		}
		change = pti_mm_changed(pml4_phys);
		pti_flush_mm(pml4_phys, change, vaddrs, naddr);
		return change;
	}
	if (pml4_phys) {
		uint64_t cr3;

		__asm__ volatile("mov %%cr3, %0" : "=r"(cr3));
		if ((cr3 & PTE_ADDR_MASK) != pml4_phys)
			return 0;
	}
	if (!naddr)
		mm_flush_user_tlb();
	for (uint32_t i = 0; i < naddr; i++)
		__asm__ volatile("invlpg (%0)" : : "r"(vaddrs[i]) : "memory");
	return 0;
}

void smp_tlb_flush_here(uint64_t pml4_phys, const uint64_t *vaddrs,
			uint32_t naddr)
{
	if (!vaddrs || naddr > TLB_SHOOTDOWN_PAGE_CEILING)
		naddr = 0;
	flush_here(pml4_phys, vaddrs, naddr);
}

/*
 * Invalidate translations for ONE address space.
 *
 * The broadcast version has to interrupt every CPU, because the mappings it is
 * usually called for -- kernel text, the direct map, slab pages -- are shared
 * by every address space in the system.  The mappings of a single process are
 * not: only a CPU actually running one of its threads can hold them.
 *
 * So this asks first.  When no other CPU has the address space loaded there is
 * nothing to invalidate anywhere, and the right number of interrupts is none.
 * That is the normal case for the one that matters most -- an address space
 * being torn down, whose last thread has already left it -- where the broadcast
 * version instead interrupted every CPU on the machine several times per dying
 * thread and waited for each to answer.
 *
 * When somebody does hold it, fall through to the broadcast: a CPU that has the
 * address space loaded has to be told, and telling the others as well is a
 * wasted interrupt rather than a wrong answer.
 */
void smp_tlb_shootdown_mm_sync(uint64_t pml4_phys)
{
	smp_tlb_shootdown_pages_sync(pml4_phys, NULL, 0);
}

/* The rest of the call below when others have to be told: apart, so that the
 * usual case, a program with one thread, does not pay for its variables.  Once
 * they are told the caller may be moved. */
static __attribute__((noinline)) void tell_and_enable(uint64_t pml4_phys,
						      const uint64_t *vaddrs,
						      uint32_t naddr,
						      uint64_t change)
{
	struct tlb_request req;
	bool wait = tlb_shootdown_send(pml4_phys, vaddrs, naddr, false, change,
				       &req);

	percpu_preempt_enable();
	if (wait)
		tlb_shootdown_wait(&req);
}

/* Invalidate NAMED pages of one address space everywhere.
 *
 * The conventional finish for a single-page mapping change -- a resolved
 * copy-on-write fault, a debugger poking a text page: the CPUs running the
 * address space invalidate just those translations, every other CPU merely
 * acknowledges, and nobody's whole TLB is destroyed for one page.  Above the
 * ceiling the request degrades to the whole-space form, which is cheaper than
 * a long invalidation loop on every receiver. */
void smp_tlb_shootdown_pages_sync(uint64_t pml4_phys, const uint64_t *vaddrs,
				  uint32_t naddr)
{
	uint64_t change;

	if (!vaddrs || naddr > TLB_SHOOTDOWN_PAGE_CEILING)
		naddr = 0;
	/* Nobody's address space, and the others may have kept it too: only
	 * the kernel's form reaches that. */
	if (unlikely(!pml4_phys) && pti_tagged()) {
		smp_tlb_shootdown_kernel_sync();
		return;
	}

	/* "The others" are all but one CPU until they have been told: the one
	 * whose own part is done.  Moved in between, the caller would leave
	 * out a CPU that has done nothing. */
	percpu_preempt_disable();
	change = flush_here(pml4_phys, vaddrs, naddr);
	/* A root of zero means "no particular address space" -- be safe.  A
	 * named one without a page list: holders reload fully. */
	if (!g_smp_others_halted && percpu_get_online_count() > 1 &&
	    (!pml4_phys || tlb_mm_loaded_elsewhere(pml4_phys))) {
		tell_and_enable(pml4_phys, vaddrs, naddr, change);
		return;
	}
	percpu_preempt_enable();
}

void smp_halt_others(void)
{
	lapic_send_ipi_all_excl_self(IPI_HALT_VECTOR);
	g_smp_others_halted = 1;
}

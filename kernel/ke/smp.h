// LikeOS - SMP (Symmetric Multi-Processing) Support
// AP startup, CPU synchronization, and SMP management
//
// Copyright (C) 2026 The LikeOS Project

#ifndef _KERNEL_SMP_H_
#define _KERNEL_SMP_H_

#include <kernel/uapi/types.h>
#include <kernel/ke/percpu.h>

// ============================================================================
// SMP Debug
// ============================================================================

// Set to 1 to enable verbose ACPI/PERCPU/SMP/LAPIC boot messages
#define SMP_DEBUG 0

#if SMP_DEBUG
#define smp_dbg(fmt, ...) kprintf(fmt, ##__VA_ARGS__)
#else
#define smp_dbg(fmt, ...) \
	do {              \
	} while (0)
#endif

// ============================================================================
// SMP Constants
// ============================================================================

// Default AP trampoline location (must be in low memory, below 1MB)
// The actual address is provided by bootloader via boot_info.smp_trampoline_addr
// Fallback to 0x8000 if bootloader doesn't provide one
#define AP_TRAMPOLINE_ADDR_DEFAULT 0x8000

// AP stack size
#define AP_STACK_SIZE 16384

// Timeout for AP startup (in milliseconds)
#define AP_STARTUP_TIMEOUT_MS 200

// ============================================================================
// SMP State
// ============================================================================

typedef enum {
	SMP_STATE_BSP_ONLY = 0, // Only BSP running
	SMP_STATE_STARTING_APS, // APs being started
	SMP_STATE_RUNNING // All CPUs running
} smp_state_t;

// ============================================================================
// SMP Functions
// ============================================================================

// Initialize SMP: detect CPUs, prepare for AP startup
// trampoline_addr: Physical address for AP trampoline (from bootloader), or 0 for default
void smp_init(uint64_t trampoline_addr);

/* The stack a processor was started on (and idles on), and its size. */
uint64_t smp_ap_stack(uint32_t cpu_id, uint64_t *size);

// Start all Application Processors
void smp_boot_aps(void);

// Wait for all APs to start
void smp_wait_for_aps(void);

// Get number of CPUs (total, including BSP)
uint32_t smp_get_cpu_count(void);

// Get number of APs started
uint32_t smp_get_aps_started(void);

// Check if SMP is enabled (more than one CPU)
bool smp_is_enabled(void);

// Get current SMP state
smp_state_t smp_get_state(void);

// ============================================================================
// AP Entry Point
// ============================================================================

// C entry point for APs (called from trampoline)
void ap_entry(void);

// ============================================================================
// CPU Synchronization Barriers
// ============================================================================

// Simple barrier for CPU synchronization
typedef struct {
	volatile uint32_t count;
	volatile uint32_t waiting;
	volatile uint32_t sense;
} smp_barrier_t;

// Initialize barrier for given number of CPUs
void smp_barrier_init(smp_barrier_t *barrier, uint32_t count);

// Wait at barrier (all CPUs must reach before any can proceed)
void smp_barrier_wait(smp_barrier_t *barrier);

// ============================================================================
// Cross-CPU Function Calls (IPIs)
// ============================================================================

// Send reschedule IPI to a specific CPU
void smp_send_reschedule(uint32_t cpu_id);

// Send reschedule IPI to all other CPUs
void smp_send_reschedule_all(void);

// Send the block-softirq IPI to one CPU (blk_softirq.c: completions were
// put on that CPU's done list)
void smp_send_block_softirq(uint32_t cpu_id);

// Send TLB shootdown IPI to all other CPUs (asynchronous)
void smp_tlb_shootdown(void);

// Send TLB shootdown IPI and wait for all CPUs to acknowledge (synchronous).
// Use this when virtual addresses are about to be recycled after unmapping.
void smp_tlb_shootdown_sync(void);

/* The same for a changed or removed mapping of the kernel itself.  Those are
 * global, and every CPU has to drop its global translations: the form above
 * leaves them where they are.  False: a CPU did not answer in time. */
bool smp_tlb_shootdown_kernel_sync(void);

/* The same, for mappings belonging to ONE address space, named by the physical
 * address of its page-table root.  This CPU is included: the caller flushes
 * nothing himself, and gives a page back only after the call.
 *
 * Only a CPU running a thread of that address space can hold its translations,
 * so when none does there is nothing to invalidate and no interrupt is sent.
 * That is the ordinary case while tearing a process down.  Use the kernel
 * form above for anything in the kernel's own mappings -- text, the direct map,
 * slab pages -- which every address space shares.
 */
void smp_tlb_shootdown_mm_sync(uint64_t pml4_phys);

/* Above this many pages a request is not worth naming singly: receivers do one
 * full reload instead of a long invalidation loop.  The conventional ceiling,
 * measured where single-page invalidation stops paying for itself. */
#define TLB_SHOOTDOWN_PAGE_CEILING 33

/* The same again, but naming the PAGES that changed: CPUs holding the address
 * space invalidate exactly those translations, all others only acknowledge.
 * The right form whenever the caller knows the addresses -- one resolved
 * copy-on-write page must not cost every other CPU its whole TLB. */
void smp_tlb_shootdown_pages_sync(uint64_t pml4_phys, const uint64_t *vaddrs,
				  uint32_t naddr);

/* This CPU's part of it alone, for who cannot wait for others (interrupts are
 * off).  Not to be moved to another CPU meanwhile. */
void smp_tlb_flush_here(uint64_t pml4_phys, const uint64_t *vaddrs,
			uint32_t naddr);

/* The IPI handler's whole job: apply the pending invalidation request --
 * named pages when it can be proven current, a full reload otherwise -- and
 * acknowledge it.  Interrupts must be off. */
void smp_tlb_shootdown_flush_and_ack(void);

// Halt all other CPUs (for panic)
void smp_halt_others(void);
int smp_others_halted(void);

/* NMI-based "where is that CPU stuck?" diagnostic.
 *
 * Called from the NMI handler (exception_handler INT 2) on every CPU.
 * Returns 1 if this NMI was a probe armed by another CPU via
 * smp_tlb_shootdown_sync's timeout path — the handler should record the
 * captured state into the per-CPU buffer and iretq.  Returns 0 if it's
 * a real NMI (caller should fall through to kernel_oops). */
int smp_nmi_capture_record(uint64_t *regs);

#endif // _KERNEL_SMP_H_

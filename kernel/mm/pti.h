/*
 * Page tables of their own for programs (kernel page-table isolation).
 *
 * On processors with the Meltdown fault a program can read whatever its page
 * tables map, the kernel's memory included.  There every address space gets
 * two topmost tables, in two pages next to each other:
 *
 *   the first    is loaded while the kernel runs.  It maps everything; the
 *                program's memory cannot be executed through it.
 *   the second   is loaded while the program runs.  It maps the program's
 *                memory, through the same lower tables, and of the kernel only
 *                what the way into it needs before the first is loaded.
 *
 * Bit 12 of CR3 says which one it is.  With process-context identifiers
 * (PCID) the two halves have a number each and the change between them drops
 * no translation; a processor then keeps those of the last few address spaces
 * as well, and what has to be dropped is found out by counting (pti_load).
 *
 * On other processors nothing of this exists: pti_on() is false, an address
 * space has one table as ever.  Nor does asking cost anything there: each
 * pti_on() is an instruction that does nothing, and pti_init() replaces it by
 * a jump when the answer is yes; so are the places in the entry code
 * (interrupt.asm, syscall.asm) where more has to be done.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef KERNEL_MM_PTI_H
#define KERNEL_MM_PTI_H

#include <kernel/uapi/types.h>

#define PTI_CR3_USER_TABLE (1ULL << 12)
#define PTI_CR3_USER_PCID (1ULL << 11)
#define PTI_CR3_NO_FLUSH (1ULL << 63) /* with PCID only: else reserved */

/* Entry i of the second table is entry PTI_USER + i of the first. */
#define PTI_USER 512

extern bool pti_active; /* programs have tables of their own */
extern bool pti_pcid; /* and the processor numbers its translations */

/* A place in the code that does nothing, or a jump to `label'. */
#define PTI_SITE(section, label)                                      \
	__asm__ goto("1: .byte 0x0F, 0x1F, 0x44, 0x00, 0x00\n\t"      \
		     ".pushsection " section ", \"a\", @progbits\n\t" \
		     ".long 1b - ., %l[" #label "] - .\n\t"           \
		     ".popsection"                                    \
		     :                                                \
		     :                                                \
		     :                                                \
		     : label)

static inline __attribute__((always_inline)) bool pti_on(void)
{
#ifdef __LIKEOS_KERNEL_IMAGE__
	PTI_SITE(".pti_sites", yes);
	return false;
yes:
	__attribute__((cold));
	return true;
#else
	return pti_active;
#endif
}

/* A translation can outlive the next load of CR3. */
static inline __attribute__((always_inline)) bool pti_tagged(void)
{
#ifdef __LIKEOS_KERNEL_IMAGE__
	PTI_SITE(".pti_pcid_sites", yes);
	return false;
yes:
	__attribute__((cold));
	return true;
#else
	return pti_pcid;
#endif
}

/* ---- the start ------------------------------------------------------- */

/* What a processor says about itself. */
struct pti_cpu_facts {
	char vendor[12];
	char hypervisor[12]; /* what it runs under; zeros: nothing */
	unsigned int family, model, stepping;
	uint32_t leaf7_ecx, leaf7_edx; /* of CPUID leaf 7 */
	uint64_t caps; /* IA32_ARCH_CAPABILITIES, 0 without that register */
};

/* Does a processor have the fault?  NULL: yes, or nothing shows that it does
 * not.  Otherwise what shows it. */
const char *pti_cpu_safe(const struct pti_cpu_facts *cpu);

/* Decide, on the boot processor, by the processor and the command line
 * ("pti=on", "pti=off", "pti=auto", "nopti"); "nopcid" and "noinvpcid" do
 * without these two.  With the page allocator there, before the first address
 * space and any other processor. */
void pti_init(const char *cmdline, const char *acpi_oem);

/* On each processor, interrupts off, once it has its per-CPU data. */
void pti_init_cpu(void);

/* Processor `cpu' has its data (cpu_area_create): put what the way in from
 * user mode needs of them into the tables of the programs.  False: no memory.
 * Before the first address space. */
bool pti_map_cpu(uint32_t cpu);

/* The same for [start, end) of the kernel, with the rights `flags'. */
bool pti_map_shared(uint64_t start, uint64_t end, uint64_t flags);

/* The processors have SMAP: from now on interrupts and exceptions clear
 * RFLAGS.AC on the way in.  A program can set that bit, and with it the kernel
 * could reach the program's memory at any time.  (SYSCALL clears it by itself.)
 * On the boot processor first, before any other runs. */
void pti_entry_clac(void);

/* What /sys/devices/system/cpu/vulnerabilities/meltdown says. */
const char *pti_meltdown_text(void);

/* ---- address spaces (with pti_on() only) ------------------------------ */

/* The two tables of a new address space, the first one's physical address:
 * the first empty, the second with the kernel's part filled in. */
uint64_t pti_tables_alloc(void);
void pti_tables_free(uint64_t pml4_phys);

/* Entry `i' for the program's half of an address space. */
void pti_set_user_entry(uint64_t *pml4, unsigned int i, uint64_t entry);

/* Use the address space `pml4_phys' on this processor from now on. */
void pti_load(uint64_t pml4_phys);

/* ---- translations to drop (with pti_on() only) ------------------------ */

/* On this processor: those of one page, of the program or the kernel; */
void pti_flush_page(uint64_t va);
/* all of the program that runs here; */
void pti_flush_current(void);
/* everything. */
void pti_flush_everything(void);

/* Entries of the address space have changed (with pti_tagged() only).  A
 * processor that has used it before drops what it has kept when it uses it
 * again.  Before the look at which processors are using it now.  The number
 * is for pti_flush_mm(). */
uint64_t pti_mm_changed(uint64_t pml4_phys);

/* If this processor is using the address space: drop the `n' pages at `va'
 * (0: all), the change numbered `change'.  With pti_tagged() only. */
void pti_flush_mm(uint64_t pml4_phys, uint64_t change, const uint64_t *va,
		  uint32_t n);

#endif

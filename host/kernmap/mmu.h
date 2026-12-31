/*
 * A processor's view of memory for code that runs in an ordinary process: two
 * translation buffers, control registers, a walk through real page tables.
 * See mmu.c.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef HOST_KERNMAP_MMU_H
#define HOST_KERNMAP_MMU_H

#include "start.h"

/* A process owns only the lower half of the address space: the kernel's
 * addresses have their upper 17 bits taken off. */
#define ALIAS_MASK 0x7FFFFFFFFFFFULL
#define ALIAS_FIRST 0x080000000000ULL /* that of the first kernel address used */

static inline u64 to_alias(u64 real)
{
	return real & ALIAS_MASK;
}
static inline u64 to_real(u64 alias)
{
	return alias >= ALIAS_FIRST && alias <= ALIAS_MASK ?
		       alias | ~ALIAS_MASK :
		       alias;
}

struct walk {
	u64 base, size; /* the page */
	u64 phys;
	u64 leaf; /* the entry that maps it */
	int writable, user, noexec, global;
};

extern struct mmu_cpu {
	u64 cr0, cr3, cr4, efer;
	u64 full_flushes, faults;
} mmu;
/* Another processor that has used every translation this one has. */
extern int mmu_other_cpu;

void mmu_start(const struct start_state *s);
/* The bytes at a physical address, seen past all page tables. */
unsigned char *mmu_phys(u64 phys);
/* 0: nothing is mapped at this (real) address. */
int mmu_walk(u64 cr3, u64 real, struct walk *w);
/* Device memory at these addresses may be touched. */
void mmu_device(u64 start, u64 bytes);
/* The other processor drops what it holds: all, or all but global pages. */
void mmu_other_flush(int global_too);
/* Looks for translations that a changed page table no longer allows. */
void mmu_check_stale(const char *when);
void mmu_set_gs(void *base);
/* Is there still a translation to this page, other than the direct map's? */
int mmu_still_used(u64 phys, u64 direct, u64 direct_bytes);
/* May one that is not in the page tables any more be left at this address? */
extern int (*mmu_may_stay)(u64 real, u64 phys);
/* The registers of the memory types: capabilities, default, ranges. */
extern u64 mmu_mtrr_cap, mmu_mtrr_def, mmu_mtrr[32];
/* IA32_ARCH_CAPABILITIES, and whether there is one. */
extern u64 mmu_arch_caps;
extern int mmu_has_arch_caps;
/* A translation that stays when CR3 is loaded: with none of them the kernel's
 * memory is out of reach as soon as a program's tables are in use. */
int mmu_any_global(void);

void die(const char *fmt, ...) __attribute__((format(printf, 1, 2), noreturn));

#endif

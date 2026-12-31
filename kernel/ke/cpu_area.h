/*
 * What each processor has for itself: its per-CPU data (percpu.h), and the
 * tables and stacks the processor uses on its own when it takes an interrupt.
 *
 * The per-CPU data are mapped somewhere in the vmalloc area.  The tables and
 * stacks lie in a part of the address space of their own, in a place drawn
 * for each processor at every start.  Programs can ask the processor where its
 * tables are (unless it has UMIP), so nothing else can be found from there,
 * and what is there cannot be written:
 *
 *   page 0       not mapped
 *        1       the interrupt descriptor table, read-only
 *        2       the segment descriptor table, read-only
 *        3       the task state segment, read-only: the second page of the
 *                per-CPU data
 *        4       not mapped, below the stack for a double fault
 *        5, 6    that stack
 *        7       not mapped
 *        8, 9    the stack for an NMI
 *        10      not mapped
 *        11, 12  the stack for a machine check
 *        13      not mapped
 *        14, 15  the stack for a debug exception
 *        16      not mapped
 *        17      the stack on which a program that runs on page tables of its
 *                own is left; not used otherwise
 *        18..31  not mapped
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef KERNEL_KE_CPU_AREA_H
#define KERNEL_KE_CPU_AREA_H

#include <kernel/ke/percpu.h>
#include <kernel/mm/memory.h>

#define CPU_ENTRY_BASE 0xFFFFFE0000000000ULL
#define CPU_ENTRY_BYTES (1ULL << 39) /* one entry of the topmost table */
#define CPU_ENTRY_SIZE (32 * PAGE_SIZE) /* of one processor */

#define CPU_ENTRY_IDT (1 * PAGE_SIZE)
#define CPU_ENTRY_GDT (2 * PAGE_SIZE)
#define CPU_ENTRY_TSS (3 * PAGE_SIZE)
/* The lowest byte of stack 0..3: IST 1..4. */
#define CPU_ENTRY_IST(i) ((5 + 3 * (i)) * PAGE_SIZE)
#define CPU_ENTRY_ISTS 4
#define CPU_ENTRY_STACK (17 * PAGE_SIZE) /* one page */

/* The memory of processor `cpu', before it runs: NULL if there is none left.
 * Asked again, the same.  With the memory manager there; from one processor at
 * a time. */
percpu_t *cpu_area_create(uint32_t cpu);

/* On processor `cpu' itself, interrupts off: use all of it from now on. */
void cpu_area_load(uint32_t cpu);

/* The per-CPU data made for `cpu', NULL: none yet.  percpu_get() has them only
 * once the processor runs. */
percpu_t *cpu_area_percpu(uint32_t cpu);

/* Where the pages above begin for `cpu', 0: none yet. */
uint64_t cpu_area_entry(uint32_t cpu);

/* The stack in one of these areas, or of a processor without a task, that `sp'
 * belongs to; 0: none. */
int cpu_area_stack_bounds(uint64_t sp, uint64_t *lo, uint64_t *hi);

#endif

/*
 * What each processor has for itself.  See cpu_area.h.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <kernel/dev/rand/random.h>
#include <kernel/ke/cpu_area.h>
#include <kernel/ke/interrupt.h>
#include <kernel/mm/pti.h>
#include <kernel/mm/vmalloc.h>
#include <kernel/uapi/bug.h>

_Static_assert(CPU_ENTRY_IST(CPU_ENTRY_ISTS - 1) + IST_STACK_SIZE <
			       CPU_ENTRY_STACK &&
		       CPU_ENTRY_STACK + PAGE_SIZE < CPU_ENTRY_SIZE,
	       "an entry area is too small");
_Static_assert(IST_STACK_SIZE == 2 * PAGE_SIZE,
	       "the page below an IST stack is not free");

/* isr_ist_stub in interrupt.asm looks up `percpu'. */
struct cpu_area {
	percpu_t *percpu;
	uint64_t entry; /* its place at CPU_ENTRY_BASE */
	void *gdt; /* where it can be written */
};
struct cpu_area cpu_areas[MAX_CPUS];
_Static_assert(__builtin_offsetof(struct cpu_area, percpu) == 0 &&
		       sizeof(struct cpu_area) == 24,
	       "struct cpu_area does not match interrupt.asm");

percpu_t *cpu_area_percpu(uint32_t cpu)
{
	return cpu < MAX_CPUS ? cpu_areas[cpu].percpu : NULL;
}

uint64_t cpu_area_entry(uint32_t cpu)
{
	return cpu < MAX_CPUS ? cpu_areas[cpu].entry : 0;
}

/* A place no other processor has. */
static uint64_t entry_place(void)
{
	const uint64_t places = CPU_ENTRY_BYTES / CPU_ENTRY_SIZE;
	uint64_t at, n = vmalloc_random();
	uint32_t cpu;

	do {
		at = CPU_ENTRY_BASE + n++ % places * CPU_ENTRY_SIZE;
		for (cpu = 0; cpu < MAX_CPUS && cpu_areas[cpu].entry != at;
		     cpu++)
			;
	} while (cpu < MAX_CPUS);
	return at;
}

static bool entry_map(uint64_t at, uint64_t phys, uint64_t flags)
{
	uint64_t *e = phys ? mm_kernel_entry(at, false) : NULL;

	if (!e)
		return false;
	__atomic_store_n(e, phys | PAGE_PRESENT | PAGE_GLOBAL |
				    PAGE_NO_EXECUTE | flags,
			 __ATOMIC_RELAXED);
	return true;
}

percpu_t *cpu_area_create(uint32_t cpu)
{
	struct cpu_area *a;
	percpu_t *p;
	uint64_t entry, gdt;
	uint8_t *stack;
	bool ok;

	BUILD_BUG_ON(sizeof(percpu_t) != PERCPU_SIZE);
	BUG_ON(cpu >= MAX_CPUS);
	a = &cpu_areas[cpu];
	if (a->percpu)
		return a->percpu;

	p = vzalloc(sizeof(*p));
	stack = mm_alloc_guarded_kstack(KERNEL_STACK_SIZE);
	gdt = mm_allocate_physical_page();
	entry = entry_place();
	ok = p && stack && gdt &&
	     entry_map(entry + CPU_ENTRY_IDT,
		       mm_get_physical_address((uint64_t)interrupts_idt()) &
			       PTE_ADDR_MASK,
		       0) &&
	     entry_map(entry + CPU_ENTRY_GDT, gdt, 0) &&
	     entry_map(entry + CPU_ENTRY_TSS,
		       mm_get_physical_address((uint64_t)&p->tss) &
			       PTE_ADDR_MASK,
		       0) &&
	     entry_map(entry + CPU_ENTRY_STACK, mm_allocate_physical_page(),
		       PAGE_WRITABLE);
	for (int i = 0; ok && i < CPU_ENTRY_ISTS; i++)
		for (uint64_t at = 0; ok && at < IST_STACK_SIZE;
		     at += PAGE_SIZE)
			ok = entry_map(entry + CPU_ENTRY_IST(i) + at,
				       mm_allocate_physical_page(),
				       PAGE_WRITABLE);
	if (!ok) {
		/* (some pages stay behind: the machine does not start with so
		 * little memory) */
		kprintf("CPU %u: no memory for its own data\n", cpu);
		return NULL;
	}

	p->self = p;
	p->cpu_id = cpu;
	p->kernel_stack_top = (uint64_t)stack + KERNEL_STACK_SIZE;
	p->syscall_kernel_rsp = p->kernel_stack_top;
	/* With page tables of their own for programs the processor begins on
	 * the entry stack, always: the program's do not have the task's, and
	 * the program must not find out where that is.  The entry code goes on
	 * to the other one (tss_set_kernel_stack). */
	p->tss.rsp0 = pti_on() ? entry + CPU_ENTRY_STACK + PAGE_SIZE :
				 p->kernel_stack_top;
	p->tss.ist1 = entry + CPU_ENTRY_IST(0) + IST_STACK_START;
	p->tss.ist2 = entry + CPU_ENTRY_IST(1) + IST_STACK_START;
	p->tss.ist3 = entry + CPU_ENTRY_IST(2) + IST_STACK_START;
	p->tss.ist4 = entry + CPU_ENTRY_IST(3) + IST_STACK_START;
	p->tss.iopb_offset = sizeof(p->tss);
	/* These events can strike while the program's GS base is loaded
	 * in kernel mode, and then nothing in a register names the CPU -- but
	 * the stack they run on belongs to exactly one (isr_ist_stub in
	 * interrupt.asm).  The number, counted from 1, and not the address:
	 * on some CPUs a program can read these stacks. */
	for (int i = 0; i < CPU_ENTRY_ISTS; i++)
		*(uint64_t *)(entry + CPU_ENTRY_IST(i) + IST_STACK_START) =
			cpu + 1ULL;
	a->gdt = phys_to_virt(gdt);
	gdt_copy(a->gdt, entry + CPU_ENTRY_TSS + (uint64_t)&p->tss % PAGE_SIZE);
	a->entry = entry;
	a->percpu = p;
	return p;
}

__no_stack_protector void cpu_area_load(uint32_t cpu)
{
	const struct cpu_area *a = &cpu_areas[cpu];
	struct idt_descriptor d = { GDT_BYTES - 1, (uint64_t)a->gdt };

	/* The per-CPU data first: the stacks of the new task state segment
	 * name them as well. */
	write_gs_base((uint64_t)a->percpu);
	write_kernel_gs_base(0);
	/* Loading the task register writes to the table (the segment is in use
	 * from then on), nothing does so later. */
	__asm__ volatile("lgdt %0" : : "m"(d));
	__asm__ volatile("ltr %w0" : : "r"(GDT_TSS));
	d.base = a->entry + CPU_ENTRY_GDT;
	__asm__ volatile("lgdt %0" : : "m"(d));
	d.limit = IDT_ENTRIES * sizeof(struct idt_entry) - 1;
	d.base = a->entry + CPU_ENTRY_IDT;
	__asm__ volatile("lidt %0" : : "m"(d));
}

__no_stack_protector int cpu_area_stack_bounds(uint64_t sp, uint64_t *lo,
					       uint64_t *hi)
{
	uint64_t entry = sp & ~(CPU_ENTRY_SIZE - 1ULL);

	for (uint32_t cpu = 0; cpu < MAX_CPUS; cpu++) {
		const percpu_t *p = cpu_areas[cpu].percpu;
		uint64_t base;

		if (!p)
			continue;
		base = p->kernel_stack_top - KERNEL_STACK_SIZE;
		if (sp > base && sp <= base + KERNEL_STACK_SIZE) {
			*lo = base;
			*hi = base + KERNEL_STACK_SIZE;
			return 1;
		}
		if (entry != cpu_areas[cpu].entry)
			continue;
		for (int i = 0; i < CPU_ENTRY_ISTS; i++) {
			base = entry + CPU_ENTRY_IST(i);
			if (sp <= base || sp > base + IST_STACK_SIZE)
				continue;
			*lo = base;
			*hi = base + IST_STACK_SIZE;
			return 1;
		}
		base = entry + CPU_ENTRY_STACK;
		if (sp > base && sp <= base + PAGE_SIZE) {
			*lo = base;
			*hi = base + PAGE_SIZE;
			return 1;
		}
	}
	return 0;
}

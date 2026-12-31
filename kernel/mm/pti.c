/*
 * Page tables of their own for programs.  See pti.h.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <kernel/io/console.h>
#include <kernel/ke/cpu_area.h>
#include <kernel/ke/percpu.h>
#include <kernel/ke/sched.h>
#include <kernel/ke/smp.h>
#include <kernel/mm/layout.h>
#include <kernel/mm/memory.h>
#include <kernel/mm/pti.h>
#include <kernel/uapi/bug.h>

#define CR0_WP (1ULL << 16)
#define CR4_PGE (1ULL << 7)
#define CR4_PCIDE (1ULL << 17)
#define MSR_ARCH_CAPABILITIES 0x10A
#define ARCH_CAP_RDCL_NO (1ULL << 0)

bool pti_active;
bool pti_pcid;

static enum {
	PTI_UNKNOWN, /* pti_init() has not run */
	PTI_NOT_AFFECTED,
	PTI_MITIGATED,
	PTI_VULNERABLE,
} pti_meltdown;

static bool use_pcid; /* what pti_pcid becomes, once the boot CPU is set up */
static bool use_invpcid;

/* The kernel's part of every program's table. */
static uint64_t *user_part;
/* An address space has been made: a new entry of user_part would be missing
 * there. */
static bool user_part_fixed;

/* Pairs of pages of address spaces that are gone, linked through the first
 * word. */
static uint64_t free_pairs;
static spinlock_t free_pairs_lock = SPINLOCK_INIT("pti_pairs");

/* ---- what is kept of the address spaces used last ---------------------
 *
 * Each processor has a number (PCID) for each of the last SLOTS address
 * spaces it has used, and leaves their translations where they are when it
 * goes on to another.  They can be used again as they are if no entry of the
 * address space has changed since.  For that, every change of an entry is
 * counted, and a slot remembers how far it had been counted when its last
 * complete flush began.
 *
 * The counters are found by the address of the first table.  Two address
 * spaces can share one: then a change of one costs a flush of the other.  An
 * address space that ends counts as a change, so what was kept of it cannot
 * be taken for the next one that gets its pages.
 *
 * All of it belongs to one processor and is used there with interrupts off.
 */
#define SLOTS 6
#define SLOT_KERNEL SLOTS /* the kernel's own table, without a program */

/* 0 is for the start and for the firmware (efi.c), whose loads of CR3 always
 * flush. */
#define SLOT_PCID(slot) ((uint64_t)(slot) + 1)

struct slot {
	uint64_t pml4; /* 0: free */
	uint64_t changes; /* flushed since this count */
	bool user_stale; /* the program's half has not been flushed yet */
};

static struct pti_cpu {
	struct slot slot[SLOTS];
	uint32_t current; /* the one in CR3 */
	uint32_t next; /* the one to be given away next */
	bool kernel_stale; /* flush at the next use of SLOT_KERNEL */
} __attribute__((aligned(64))) pti_cpus[MAX_CPUS];

#define COUNTERS 1024
static uint64_t change_count[COUNTERS];

static inline uint64_t *counter_of(uint64_t pml4_phys)
{
	return &change_count[(pml4_phys >> 13) % COUNTERS];
}

/* ---- instructions ---------------------------------------------------- */

static inline uint64_t read_cr3(void)
{
	uint64_t v;

	__asm__ volatile("mov %%cr3, %0" : "=r"(v));
	return v;
}

static inline void write_cr3(uint64_t v)
{
	__asm__ volatile("mov %0, %%cr3" : : "r"(v) : "memory");
}

static inline uint64_t read_cr0(void)
{
	uint64_t v;

	__asm__ volatile("mov %%cr0, %0" : "=r"(v));
	return v;
}

static inline void write_cr0(uint64_t v)
{
	__asm__ volatile("mov %0, %%cr0" : : "r"(v) : "memory");
}

static inline uint64_t read_cr4(void)
{
	uint64_t v;

	__asm__ volatile("mov %%cr4, %0" : "=r"(v));
	return v;
}

static inline void write_cr4(uint64_t v)
{
	__asm__ volatile("mov %0, %%cr4" : : "r"(v) : "memory");
}

static inline void invlpg(uint64_t va)
{
	__asm__ volatile("invlpg (%0)" : : "r"(va) : "memory");
}

#define INVPCID_ADDRESS 0UL
#define INVPCID_EVERYTHING 2UL

static inline void invpcid(uint64_t type, uint64_t pcid, uint64_t va)
{
	uint64_t desc[2] = { pcid, va };

	__asm__ volatile("invpcid (%0), %1"
			 :
			 : "r"(desc), "r"(type)
			 : "memory");
}

static inline void cpuid(uint32_t leaf, uint32_t *a, uint32_t *b, uint32_t *c,
			 uint32_t *d)
{
	__asm__ volatile("cpuid"
			 : "=a"(*a), "=b"(*b), "=c"(*c), "=d"(*d)
			 : "a"(leaf), "c"(0));
}

/* ---- what is written into the code ------------------------------------- */

/* A place of five bytes that do nothing, and where the jump is to lead that
 * replaces them.  Both count from where they stand here. */
struct pti_site {
	int32_t at;
	int32_t to;
};
extern const struct pti_site __pti_sites_start[], __pti_sites_end[];
extern const struct pti_site __pti_pcid_sites_start[], __pti_pcid_sites_end[];

/* An instruction for processors with PCID only, or a place for one that only
 * those with SMAP have. */
struct pti_insn {
	int32_t at;
	uint32_t length;
};
extern const struct pti_insn __pti_nopcid_start[], __pti_nopcid_end[];
extern const struct pti_insn __pti_clac_start[], __pti_clac_end[];

/* The code of the ways in and out (interrupt.asm, syscall.asm). */
extern const uint8_t __entry_text_start[], __entry_text_end[];

/* In one piece: an NMI may come right before or after.  (The bytes behind the
 * instruction are written as they are.) */
static __no_stack_protector void put_code(uint8_t *at, const uint8_t *code,
					  size_t n)
{
	uint64_t eight;

	for (size_t i = 0; i < 8; i++)
		((uint8_t *)&eight)[i] = i < n ? code[i] : at[i];
	__asm__ volatile("movq %1, (%0)" : : "r"(at), "r"(eight) : "memory");
}

static __no_stack_protector void write_jumps(const struct pti_site *s,
					     const struct pti_site *end)
{
	for (; s < end; s++) {
		uint8_t *at = (uint8_t *)&s->at + s->at;
		int32_t by = (int32_t)((uint8_t *)&s->to + s->to - (at + 5));
		uint8_t jump[5] = { 0xE9, by, by >> 8, by >> 16, by >> 24 };

		BUG_ON(*at != 0x0F && *at != 0xE9);
		put_code(at, jump, sizeof(jump));
	}
}

static __no_stack_protector void write_nops(const struct pti_insn *s,
					    const struct pti_insn *end)
{
	static const uint8_t nop5[] = { 0x0F, 0x1F, 0x44, 0, 0 };
	static const uint8_t nop3[] = { 0x0F, 0x1F, 0 };

	/* BTS with a register is 5 bytes long, with memory 11.  (That one is
	 * on the way out to user mode only, where nobody has been yet.) */
	for (; s < end; s++) {
		uint8_t *at = (uint8_t *)&s->at + s->at;

		BUG_ON(s->length != 5 && s->length != 11);
		put_code(at, nop5, 5);
		if (s->length == 11) {
			put_code(at + 5, nop3, 3);
			put_code(at + 8, nop3, 3);
		}
	}
}

static __no_stack_protector void write_clacs(const struct pti_insn *s,
					     const struct pti_insn *end)
{
	static const uint8_t clac[] = { 0x0F, 0x01, 0xCA };

	for (; s < end; s++) {
		uint8_t *at = (uint8_t *)&s->at + s->at;

		BUG_ON(s->length != 3 || at[0] != 0x0F || at[1] != 0x1F);
		put_code(at, clac, 3);
	}
}

/* Between the two the kernel's code can be written to, by this processor. */
static __no_stack_protector uint64_t code_open(void)
{
	uint64_t flags = local_irq_save();

	write_cr0(read_cr0() & ~CR0_WP);
	return flags;
}

static __no_stack_protector void code_close(uint64_t flags)
{
	/* (this also makes the processor forget what it has read ahead) */
	write_cr0(read_cr0() | CR0_WP);
	local_irq_restore(flags);
}

__no_stack_protector void pti_entry_clac(void)
{
	static bool done;
	uint64_t flags;

	if (done)
		return;
	done = true;
	flags = code_open();
	write_clacs(__pti_clac_start, __pti_clac_end);
	code_close(flags);
}

/* ---- the start ------------------------------------------------------- */

/* Instructions that came with the first processors without the fault, or later:
 * an Intel processor that has one of them does not have the fault.  This is
 * true in a virtual machine as well.  Its host may hide the register that says
 * so outright (many do), and it may hide instructions, but it cannot give a
 * program instructions the real processor does not have. */
#define LEAF7_ECX_FIXED                                                      \
	(1U << 8 /* GFNI */ | 1U << 9 /* VAES */ | 1U << 10 /* VPCLMULQDQ */ | \
	 1U << 11 /* AVX512_VNNI */)
#define LEAF7_EDX_FIXED (1U << 14 /* SERIALIZE */)

/* The models without the fault, from the stepping on. */
static const struct {
	uint8_t model, stepping;
} fixed_models[] = {
	{ 0x55, 7 }, /* Cascade Lake, Cooper Lake; before: Skylake */
	{ 0x8E, 11 }, /* Whiskey Lake, Comet Lake; before: Kaby Lake */
	{ 0x9E, 12 }, /* Coffee Lake Refresh; before: Coffee Lake */
	{ 0xA5, 0 }, { 0xA6, 0 }, /* Comet Lake */
	{ 0xA7, 0 }, /* Rocket Lake */
	{ 0x6A, 0 }, { 0x6C, 0 }, { 0x7D, 0 }, { 0x7E, 0 }, { 0x9D, 0 },
	/* Ice Lake */
	{ 0x8C, 0 }, { 0x8D, 0 }, /* Tiger Lake */
	{ 0x8A, 0 }, /* Lakefield */
	{ 0x86, 0 }, { 0x96, 0 }, { 0x9C, 0 }, /* Tremont */
	{ 0x97, 0 }, { 0x9A, 0 }, { 0xBE, 0 }, /* Alder Lake */
	{ 0xB7, 0 }, { 0xBA, 0 }, { 0xBF, 0 }, /* Raptor Lake */
	{ 0xAA, 0 }, { 0xAC, 0 }, /* Meteor Lake */
	{ 0xB5, 0 }, { 0xC5, 0 }, { 0xC6, 0 }, /* Arrow Lake */
	{ 0xBD, 0 }, /* Lunar Lake */
	{ 0xCC, 0 }, { 0xD5, 0 }, /* Panther Lake, Wildcat Lake */
	{ 0x8F, 0 }, { 0xCF, 0 }, /* Sapphire, Emerald Rapids */
	{ 0xAD, 0 }, { 0xAE, 0 }, /* Granite Rapids */
	{ 0xAF, 0 }, { 0xB6, 0 }, { 0xDD, 0 }, /* Crestmont, Darkmont */
};

/* Is the model the real one?  Some hypervisors let the administrator choose
 * the model a virtual machine sees, whatever the real processor is; these pass
 * on the real one. */
static bool model_is_real(const char hypervisor[12])
{
	static const char honest[][13] = { "VMwareVMware", "VBoxVBoxVBox" };

	if (!hypervisor[0])
		return true;
	for (size_t i = 0; i < sizeof(honest) / sizeof(honest[0]); i++)
		if (!kstrncmp(hypervisor, honest[i], 12))
			return true;
	return false;
}

const char *pti_cpu_safe(const struct pti_cpu_facts *cpu)
{
	/* The first Atoms: they execute in order, nothing runs ahead. */
	static const uint8_t in_order[] = { 0x1C, 0x26, 0x27, 0x35, 0x36 };

	if (!kstrncmp(cpu->vendor, "AuthenticAMD", 12) ||
	    !kstrncmp(cpu->vendor, "HygonGenuine", 12))
		return "vendor";
	if (cpu->caps & ARCH_CAP_RDCL_NO)
		return "RDCL_NO";
	/* Everybody else is taken to have it unless he says otherwise. */
	if (kstrncmp(cpu->vendor, "GenuineIntel", 12))
		return NULL;
	if (cpu->leaf7_ecx & LEAF7_ECX_FIXED ||
	    cpu->leaf7_edx & LEAF7_EDX_FIXED)
		return "instructions";
	if (cpu->family == 6)
		for (size_t i = 0; i < sizeof(in_order); i++)
			if (cpu->model == in_order[i])
				return "in-order model";
	if (!model_is_real(cpu->hypervisor))
		return NULL;
	if (cpu->family > 15) /* the families after 6 and 15 are newer */
		return "model";
	if (cpu->family == 6)
		for (size_t i = 0;
		     i < sizeof(fixed_models) / sizeof(fixed_models[0]); i++)
			if (cpu->model == fixed_models[i].model &&
			    cpu->stepping >= fixed_models[i].stepping)
				return "model";
	return NULL;
}

static const char *safe_here(const char *acpi_oem)
{
	uint32_t a, b, c, d, top;
	uint32_t vendor[3], host[3];
	struct pti_cpu_facts cpu = { 0 };

	cpuid(0, &top, &vendor[0], &vendor[2], &vendor[1]);
	mm_memcpy(cpu.vendor, vendor, 12);
	cpuid(1, &a, &b, &c, &d);
	cpu.family = a >> 8 & 15;
	cpu.model = a >> 4 & 15;
	cpu.stepping = a & 15;
	if (cpu.family == 6 || cpu.family == 15)
		cpu.model |= (a >> 16 & 15) << 4;
	if (cpu.family == 15)
		cpu.family += a >> 20 & 255;
	if (c & (1U << 31)) {
		cpuid(0x40000000, &a, &host[0], &host[1], &host[2]);
		mm_memcpy(cpu.hypervisor, host, 12);
		if (!cpu.hypervisor[0])
			cpu.hypervisor[0] = '?';
		/* This one answers with the name of another as a rule. */
		if (acpi_oem && !kstrncmp(acpi_oem, "VBOX  ", 6))
			mm_memcpy(cpu.hypervisor, "VBoxVBoxVBox", 12);
	}
	if (top >= 7) {
		cpuid(7, &a, &b, &c, &d);
		cpu.leaf7_ecx = c;
		cpu.leaf7_edx = d;
		if (d & (1U << 29)) {
			uint32_t lo, hi;

			__asm__ volatile("rdmsr"
					 : "=a"(lo), "=d"(hi)
					 : "c"(MSR_ARCH_CAPABILITIES));
			cpu.caps = (uint64_t)hi << 32 | lo;
		}
	}
	return pti_cpu_safe(&cpu);
}

/* Is this word of the command line `word'? */
static bool word_is(const char *s, const char *word)
{
	size_t n = kstrlen(word);

	return !kstrncmp(s, word, n) && (!s[n] || s[n] == ' ');
}

__no_stack_protector void pti_init(const char *cmdline,
				      const char *acpi_oem)
{
	enum { AUTO, ON, OFF } want = AUTO;
	bool pcid_ok = true, invpcid_ok = true;
	const char *safe = safe_here(acpi_oem);
	bool affected = !safe;
	uint32_t a, b, c, d, top;
	uint64_t pair, part, flags;

	for (const char *s = cmdline ? cmdline : ""; *s;) {
		if (word_is(s, "pti=on"))
			want = ON;
		else if (word_is(s, "pti=auto"))
			want = AUTO;
		else if (word_is(s, "pti=off") || word_is(s, "nopti") ||
			 word_is(s, "mitigations=off"))
			want = OFF;
		else if (word_is(s, "nopcid"))
			pcid_ok = false;
		else if (word_is(s, "noinvpcid"))
			invpcid_ok = false;
		while (*s && *s != ' ')
			s++;
		while (*s == ' ')
			s++;
	}
	pti_meltdown = affected ? PTI_VULNERABLE : PTI_NOT_AFFECTED;
	if (want == OFF || (want == AUTO && !affected)) {
		if (want == OFF)
			kprintf("Kernel/User page tables isolation: disabled on command line.\n");
		else
			kprintf("Kernel/User page tables isolation: not needed by this processor (%s)\n",
				safe);
		return;
	}

	/* The kernel's own table takes part in the rule about bit 12 of CR3,
	 * so it moves to the first page of a pair.  Below 4 GB: the other
	 * processors load it before they can hold a larger address. */
	pair = mm_allocate_contiguous_pages_below(2, 2, 0xFFFFFFFFULL);
	part = mm_allocate_physical_page();
	if (!pair || pair & PTI_CR3_USER_TABLE || !part) {
		kprintf("Kernel/User page tables isolation: no memory, disabled\n");
		return;
	}
	user_part = phys_to_virt(part);
	mm_memset(user_part, 0, PAGE_SIZE);
	mm_memset((uint8_t *)phys_to_virt(pair) + PAGE_SIZE, 0, PAGE_SIZE);
	mm_memcpy(phys_to_virt(pair), phys_to_virt(mm_kernel_pml4()),
		  PAGE_SIZE);
	mm_set_kernel_pml4(pair);
	write_cr3(pair);

	/* What all processors share: the tables below are the kernel's, so
	 * every area that is made there is in the programs' tables too. */
	user_part[(CPU_ENTRY_BASE >> 39) & 511] =
		((uint64_t *)phys_to_virt(pair))[(CPU_ENTRY_BASE >> 39) & 511];
	if (!pti_map_shared((uint64_t)__entry_text_start,
			    (uint64_t)__entry_text_end, 0)) {
		kprintf("Kernel/User page tables isolation: no memory, disabled\n");
		return;
	}

	cpuid(0, &top, &b, &c, &d);
	cpuid(1, &a, &b, &c, &d);
	use_pcid = pcid_ok && (c & (1U << 17));
	if (top >= 7) {
		cpuid(7, &a, &b, &c, &d);
		use_invpcid = invpcid_ok && (b & (1U << 10));
	}
	if (affected)
		pti_meltdown = PTI_MITIGATED;
	flags = code_open();
	write_jumps(__pti_sites_start, __pti_sites_end);
	if (!use_pcid)
		write_nops(__pti_nopcid_start, __pti_nopcid_end);
	pti_active = true;
	code_close(flags);
	kprintf("Kernel/User page tables isolation: %s (%s%s)\n",
		want == ON ? "force enabled on command line." : "enabled",
		use_pcid ? "PCID" : "without PCID",
		use_pcid && use_invpcid ? ", INVPCID" : "");
}

const char *pti_meltdown_text(void)
{
	switch (pti_meltdown) {
	case PTI_NOT_AFFECTED:
		return "Not affected";
	case PTI_MITIGATED:
		return "Mitigation: PTI";
	case PTI_VULNERABLE:
		return "Vulnerable";
	default:
		return "Unknown";
	}
}

__no_stack_protector void pti_init_cpu(void)
{
	uint64_t cr4 = read_cr4();

	if (!pti_on())
		return;
	/* A global translation would stay when the program's table is loaded,
	 * and that is what must not happen to the kernel's.  None is global
	 * without this bit, whatever the entries say; and changing it drops
	 * all there are. */
	if (cr4 & CR4_PGE) {
		cr4 &= ~CR4_PGE;
		write_cr4(cr4);
	}
	pti_cpus[this_cpu_id()].current = SLOT_KERNEL;
	if (use_pcid) {
		/* (only while the number in CR3 is 0) */
		write_cr3(mm_kernel_pml4());
		write_cr4(cr4 | CR4_PCIDE);
		pti_cpus[this_cpu_id()].kernel_stale = true;
		if (!pti_pcid) {
			/* The boot processor.  Not before: numbers other than
			 * 0 are refused until the bit above is set. */
			uint64_t flags = code_open();

			write_jumps(__pti_pcid_sites_start,
				    __pti_pcid_sites_end);
			pti_pcid = true;
			code_close(flags);
		}
	}
	pti_load(mm_kernel_pml4());
}

bool pti_map_shared(uint64_t start, uint64_t end, uint64_t flags)
{
	for (uint64_t va = start & ~(PAGE_SIZE - 1); va < end;
	     va += PAGE_SIZE) {
		uint64_t phys = mm_get_physical_address(va) & PTE_ADDR_MASK;
		uint64_t *table = user_part;

		if (!phys)
			return false;
		for (int shift = 39; shift > 12; shift -= 9) {
			uint64_t *e = &table[(va >> shift) & 511], page;

			if (!(*e & PAGE_PRESENT)) {
				if (shift == 39 && WARN_ON(user_part_fixed))
					return false;
				page = mm_allocate_physical_page();
				if (!page)
					return false;
				mm_memset(phys_to_virt(page), 0, PAGE_SIZE);
				__atomic_store_n(e,
						 page | PAGE_PRESENT |
							 PAGE_WRITABLE,
						 __ATOMIC_RELEASE);
			}
			table = phys_to_virt(*e & PTE_ADDR_MASK);
		}
		__atomic_store_n(&table[(va >> 12) & 511],
				 phys | PAGE_PRESENT | flags, __ATOMIC_RELEASE);
	}
	return true;
}

bool pti_map_cpu(uint32_t cpu)
{
	percpu_t *p = cpu_area_percpu(cpu);

	if (!pti_on())
		return true;
	/* Their second page: what is used before CR3 is changed. */
	return p && pti_map_shared((uint64_t)&p->syscall_user_rsp,
				   (uint64_t)(p + 1),
				   PAGE_WRITABLE | PAGE_NO_EXECUTE);
}

/* ---- address spaces --------------------------------------------------- */

uint64_t pti_tables_alloc(void)
{
	uint64_t flags, phys;
	uint64_t *t;

	user_part_fixed = true;
	spin_lock_irqsave(&free_pairs_lock, &flags);
	phys = free_pairs;
	if (phys)
		free_pairs = *(uint64_t *)phys_to_virt(phys);
	spin_unlock_irqrestore(&free_pairs_lock, flags);
	if (!phys) {
		phys = mm_allocate_contiguous_pages_aligned(2, 2);
		if (!phys)
			return 0;
		BUG_ON(phys & PTI_CR3_USER_TABLE);
	}
	t = phys_to_virt(phys);
	mm_memset(t, 0, PAGE_SIZE + PAGE_SIZE / 2);
	mm_memcpy(&t[PTI_USER + 256], &user_part[256], PAGE_SIZE / 2);
	return phys;
}

void pti_tables_free(uint64_t pml4_phys)
{
	uint64_t flags;

	if (pti_tagged())
		pti_mm_changed(pml4_phys);
	/* They stay pairs: two pages next to each other are hard to find when
	 * memory has been in use for long. */
	spin_lock_irqsave(&free_pairs_lock, &flags);
	*(uint64_t *)phys_to_virt(pml4_phys) = free_pairs;
	free_pairs = pml4_phys;
	spin_unlock_irqrestore(&free_pairs_lock, flags);
}

void pti_set_user_entry(uint64_t *pml4, unsigned int i, uint64_t entry)
{
	entry &= ~PAGE_NO_EXECUTE;
	/* The program's first: whoever finds the kernel's there takes the
	 * mapping for complete.  No execution through the kernel's: neither
	 * by mistake in the kernel, nor of a program that was started without
	 * changing the tables. */
	__atomic_store_n(&pml4[PTI_USER + i], entry, __ATOMIC_RELEASE);
	__atomic_store_n(&pml4[i],
			 entry & PAGE_PRESENT ? entry | PAGE_NO_EXECUTE : entry,
			 __ATOMIC_RELEASE);
}

/* The program's half of the current address space is to be flushed before the
 * program runs again. */
static inline void user_half_stale(percpu_t *p)
{
	p->entry_user_cr3 &= ~PTI_CR3_NO_FLUSH;
}

void pti_load(uint64_t pml4_phys)
{
	uint64_t flags = local_irq_save();
	bool kernel = pml4_phys == mm_kernel_pml4();
	percpu_t *p = this_cpu();
	struct pti_cpu *c = &pti_cpus[p->cpu_id];
	uint64_t cr3 = pml4_phys, changes;
	bool flush, user_flush;
	uint32_t i;

	VM_BUG_ON(pml4_phys & PTI_CR3_USER_TABLE);
	if (!pti_tagged()) {
		p->entry_user_cr3 = kernel ? cr3 : cr3 | PTI_CR3_USER_TABLE;
		write_cr3(cr3);
		local_irq_restore(flags);
		return;
	}

	if (c->current != SLOT_KERNEL)
		c->slot[c->current].user_stale =
			!(p->entry_user_cr3 & PTI_CR3_NO_FLUSH);

	if (kernel) {
		i = SLOT_KERNEL;
		flush = c->kernel_stale;
		c->kernel_stale = false;
		cr3 |= SLOT_PCID(i);
		p->entry_user_cr3 = cr3; /* there is no program */
	} else {
		/* Read before the flush: a change that is counted later has
		 * found this processor among those using the address space
		 * (mmu_incoming_pml4) and interrupts it. */
		changes = __atomic_load_n(counter_of(pml4_phys),
					  __ATOMIC_ACQUIRE);
		for (i = 0; i < SLOTS && c->slot[i].pml4 != pml4_phys; i++)
			;
		/* (without the record of who uses what, nothing is counted
		 * reliably) */
		flush = i == SLOTS || c->slot[i].changes != changes ||
			!sched_is_smp();
		if (i == SLOTS) {
			i = c->next;
			c->next = (i + 1) % SLOTS;
			c->slot[i].pml4 = pml4_phys;
		}
		c->slot[i].changes = changes;
		user_flush = flush || c->slot[i].user_stale;
		cr3 |= SLOT_PCID(i);
		p->entry_user_cr3 = cr3 | PTI_CR3_USER_TABLE |
				    PTI_CR3_USER_PCID |
				    (user_flush ? 0 : PTI_CR3_NO_FLUSH);
	}
	c->current = i;
	write_cr3(flush ? cr3 : cr3 | PTI_CR3_NO_FLUSH);
	local_irq_restore(flags);
}

/* ---- translations to drop ---------------------------------------------- */

/* A page of the kernel: every address space has it. */
static void other_slots_stale(struct pti_cpu *c)
{
	for (uint32_t i = 0; i < SLOTS; i++)
		if (i != c->current)
			c->slot[i].pml4 = 0;
	if (c->current != SLOT_KERNEL)
		c->kernel_stale = true;
}

static void flush_page_here(percpu_t *p, struct pti_cpu *c, uint64_t va)
{
	invlpg(va);
	if (va >= TASK_SIZE) {
		other_slots_stale(c);
	} else if (c->current != SLOT_KERNEL) {
		if (use_invpcid)
			invpcid(INVPCID_ADDRESS,
				SLOT_PCID(c->current) | PTI_CR3_USER_PCID, va);
		else
			user_half_stale(p);
	}
}

void pti_flush_page(uint64_t va)
{
	uint64_t flags;
	percpu_t *p;

	if (!pti_tagged()) {
		invlpg(va);
		return;
	}
	flags = local_irq_save();
	p = this_cpu();
	flush_page_here(p, &pti_cpus[p->cpu_id], va);
	local_irq_restore(flags);
}

static void flush_current_here(percpu_t *p, struct pti_cpu *c)
{
	struct slot *s = c->current == SLOT_KERNEL ? NULL :
						     &c->slot[c->current];

	if (s) {
		s->changes = __atomic_load_n(counter_of(s->pml4),
					     __ATOMIC_ACQUIRE);
		user_half_stale(p);
	}
	write_cr3(read_cr3());
}

void pti_flush_current(void)
{
	uint64_t flags = local_irq_save();

	if (pti_tagged()) {
		percpu_t *p = this_cpu();

		flush_current_here(p, &pti_cpus[p->cpu_id]);
	} else {
		write_cr3(read_cr3());
	}
	local_irq_restore(flags);
}

__no_stack_protector void pti_flush_everything(void)
{
	uint64_t cr4, flags = local_irq_save();

	if (pti_tagged() && use_invpcid) {
		invpcid(INVPCID_EVERYTHING, 0, 0);
	} else {
		/* a change of this bit, in either direction, does the same */
		cr4 = read_cr4();
		write_cr4(cr4 ^ CR4_PGE);
		write_cr4(cr4);
	}
	local_irq_restore(flags);
}

uint64_t pti_mm_changed(uint64_t pml4_phys)
{
	return __atomic_add_fetch(counter_of(pml4_phys), 1, __ATOMIC_SEQ_CST);
}

void pti_flush_mm(uint64_t pml4_phys, uint64_t change, const uint64_t *va,
		  uint32_t n)
{
	uint64_t flags = local_irq_save();
	percpu_t *p = this_cpu();
	struct pti_cpu *c = &pti_cpus[p->cpu_id];
	struct slot *s = &c->slot[c->current];

	/* Not the one in use, or flushed since. */
	if (c->current == SLOT_KERNEL || s->pml4 != pml4_phys ||
	    s->changes >= change)
		goto out;
	if (n && s->changes + 1 == change) {
		for (uint32_t i = 0; i < n; i++)
			flush_page_here(p, c, va[i]);
		s->changes = change;
	} else {
		flush_current_here(p, c);
	}
out:
	local_irq_restore(flags);
}

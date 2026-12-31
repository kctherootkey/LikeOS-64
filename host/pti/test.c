/*
 * Tests for the page tables of programs on processors with the Meltdown
 * fault.  See test-pti.sh.
 *
 * The system calls of host/aslr/mm.c run here on processors that keep
 * translations, as the real ones do: with a number (PCID) or without, single
 * ones and whole tables, and looked up whenever they like.  The kernel's code
 * under test is interrupted after any store: then another processor goes on,
 * takes an interrupt, changes to another program or reads the program's
 * memory with whatever it has kept, and the caller itself may continue on
 * another processor.
 *
 * What must hold at every moment: a page that is given back is in no
 * translation a processor can still use, and the table of a program maps
 * nothing of the kernel but what it is meant to.  Between two calls: every
 * translation that can be used is what the page tables say.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#define TEST_CPUS
#define EXECS 60
struct proc;
static void leave(struct proc *p);
static void page_is_free(unsigned n);
#include "../aslr/mm.c"

#include <kernel/hal/lapic.h>
#include <kernel/ke/cpu_area.h>
#include <kernel/mm/pti.h>

int fork(void);
int waitpid(int, int *, int);
void _exit(int) __attribute__((noreturn));
long syscall(long, ...);
char *strstr(const char *, const char *);

/* ---- how the test is run ----------------------------------------------- */
static int ncpu = 4;
static int smp = 1;
static const char *cmdline = "";
/* The processor that CPUID describes. */
static struct {
	char vendor[13];
	uint32_t fms; /* leaf 1, EAX */
	uint64_t caps;
	int has_caps, pcid, invpcid;
	uint32_t leaf7_ecx;
	const char *host; /* the hypervisor; NULL: none */
	const char *oem; /* of the ACPI tables */
} chip = { "GenuineIntel", 0x506e3, 0, 0, 1, 1, 0, NULL, NULL };

/* ---- the processors ----------------------------------------------------- */
#define NCPU 4
#define CR4_PGE (1ULL << 7)
#define CR4_PCIDE (1ULL << 17)
#define NO_FLUSH (1ULL << 63)
#define USER_BITS 0x1800ULL
#define PHYS PTE_ADDR_MASK

struct entry { /* level 0: a page; else: the table for that level's index */
	uint8_t valid, level, w, u, x, global;
	uint16_t pcid;
	uint64_t va, phys;
};
#define TLB 96
struct hw {
	uint64_t cr3, cr4, flags;
	struct entry tlb[TLB];
	int ipi; /* an interrupt is on its way */
	int user; /* a program runs, not the kernel */
	int within; /* its loop was left in the middle of the kernel's code */
};
static struct hw hw[NCPU];
static percpu_t areas[NCPU];
static int here; /* the processor whose code is running */
/* Its registers; the kernel's code uses them by name (test-pti.sh). */
uint64_t sim_cr3, sim_cr4, sim_flags;
uint64_t sim_cr0 = 0x80010033;
uint64_t sim_tsc;
int hook_left = 1 << 30;
static int no_hooks = 1;
static unsigned long long events, uses, fills, ipis, moves, audits, stale_seen;

/* The caller of the system calls: where it runs, or nowhere just now. */
static int caller_cpu, parked;
static int slow; /* much happens while a processor changes its tables */
static int in_kernel; /* a call of its is being interrupted */
static uint64_t avoid; /* a program that is ending: nobody goes there */
static task_t no_task;

void *pti_test_state(uint64_t *bytes); /* appended to pti.c */
void test_smp_cpus(uint32_t n); /* and to smp.c */
static void change_of_kernel_page(void);
static int kernel_changes; /* going on */

static const char *where(void)
{
	static char s[64];

	snprintf(s, sizeof(s), "cpu %d, caller on %d%s%s", here, caller_cpu,
		 parked ? " (parked)" : "", in_kernel ? ", in a call" : "");
	return s;
}

static int is_page(uint64_t phys)
{
	return phys >= ARENA && phys < ARENA + ARENA_PAGES * PG;
}

/* ---- what of the kernel a program's table may have ------------------------ */
#define AREA(c) (0xFFFFC90000100000ULL + (uint64_t)(c) * 0x10000)
#define KVA 0xFFFFC90000800000ULL
#define KPAGES 24
#define TEXT 0xFFFFFFFF80000000ULL
#define DIRECT 0xFFFF888000000000ULL
/* The code of the ways in and out; the linker script has these symbols. */
#define ENTRY_TEXT (TEXT + 0x200000)
#define ENTRY_PAGES 2
#define ABS(name, value) ".globl " name "\n.set " name ", " #value "\n"
__asm__(ABS("__entry_text_start", 0xFFFFFFFF80200000)
	ABS("__entry_text_end", 0xFFFFFFFF80202000));
static uint64_t entry_text[ENTRY_PAGES];
/* And places in it: two where a jump is to go, one for processors with
 * numbered translations only, two instructions that are to go without, and one
 * for CLAC. */
#define SITE(section, at, second)                      \
	".pushsection " section ", \"a\"\n"            \
	".long " at " - .\n.long " second "\n.popsection\n"
#define RANGE(name, section)                                        \
	".pushsection " section ", \"a\"\n.globl " name "_start, "  \
	name "_end\n" name "_start:\n.popsection\n"
__asm__(RANGE("__pti_sites", ".sites1") RANGE("__pti_pcid_sites", ".sites2")
	RANGE("__pti_nopcid", ".sites3") RANGE("__pti_clac", ".sites4")
	SITE(".sites1", "site_code + 3", "site_code + 40 - .")
	SITE(".sites1", "site_code + 60", "site_code + 11 - .")
	SITE(".sites2", "site_code + 20", "site_code + 4090 - .")
	SITE(".sites3", "site_code + 100", "5")
	SITE(".sites3", "site_code + 110", "11")
	SITE(".sites4", "site_code + 200", "3")
	".pushsection .sites4, \"a\"\n__pti_clac_end:\n.popsection\n"
	".pushsection .sites1, \"a\"\n__pti_sites_end:\n.popsection\n"
	".pushsection .sites2, \"a\"\n__pti_pcid_sites_end:\n.popsection\n"
	".pushsection .sites3, \"a\"\n__pti_nopcid_end:\n.popsection\n");
uint8_t site_code[4096] __attribute__((aligned(4096)));
#define NOP5 "\x0f\x1f\x44\0\0"
#define BTS_REG "\x48\x0f\xba\xe8\x3f"
#define BTS_MEM "\x65\x48\x0f\xba\x2c\x25\xc0\0\0\0\x3f"
static uint64_t kernel_table; /* the topmost table, physical */
static uint64_t kpage[KPAGES];

percpu_t *cpu_area_percpu(uint32_t cpu)
{
	return (percpu_t *)AREA(cpu);
}

static uint64_t *kernel_pte(uint64_t va)
{
	uint64_t *t = (uint64_t *)kernel_table;

	for (int shift = 39; shift > 12; shift -= 9) {
		uint64_t *e = &t[va >> shift & 511];

		if (!(*e & 1))
			*e = mm_allocate_physical_page() | 3;
		t = (uint64_t *)(*e & PHYS);
	}
	return &t[va >> 12 & 511];
}

/* The page at `va', the kernel's, may a program's table map it? */
static int allowed(uint64_t va)
{
	if (va >= CPU_ENTRY_BASE && va < CPU_ENTRY_BASE + CPU_ENTRY_BYTES)
		return 1;
	for (int c = 0; c < ncpu; c++)
		if ((va & ~4095ULL) == AREA(c) + 4096)
			return 1;
	return 0;
}

/* ---- translations ---------------------------------------------------------- */
struct result {
	uint64_t phys;
	int ok, w, u, x, global;
	uint64_t table[4]; /* the one each level was looked up in */
};

static FAST struct result walk(uint64_t top, uint64_t va)
{
	struct result r = { .w = 1, .u = 1, .x = 1 };
	uint64_t t = top;

	for (int l = 3; l >= 0; l--) {
		uint64_t e;

		r.table[l] = t;
		e = ((uint64_t *)t)[va >> (12 + 9 * l) & 511];
		if (!(e & PAGE_PRESENT))
			return r;
		r.w &= !!(e & PAGE_WRITABLE);
		r.u &= !!(e & PAGE_USER);
		r.x &= !(e >> 63);
		t = e & PHYS;
		if (!l)
			r.global = !!(e & PAGE_GLOBAL);
	}
	r.phys = t;
	r.ok = 1;
	return r;
}

static uint64_t top_of(uint64_t cr3)
{
	return cr3 & PHYS;
}
/* The address space, whichever of its tables is loaded. */
static uint64_t space_of(uint64_t cr3)
{
	return top_of(cr3) & ~(pti_active ? PTI_CR3_USER_TABLE : 0);
}

static struct hw *regs_out(void)
{
	struct hw *h = &hw[here];

	h->cr3 = sim_cr3;
	h->cr4 = sim_cr4;
	h->flags = sim_flags;
	return h;
}

static void regs_in(int c)
{
	here = c;
	sim_cr3 = hw[c].cr3;
	sim_cr4 = hw[c].cr4;
	sim_flags = hw[c].flags;
	syscall(158, 0x1001, &areas[c]); /* the base of GS */
}

/* A processor looks a translation up, because it needs it or because it
 * thinks it might: any that its tables have. */
static FAST struct entry *fill(int c, uint64_t va)
{
	struct hw *h = &hw[c];
	uint16_t pcid = h->cr3 & 0xfff;
	uint64_t t = top_of(h->cr3);
	int l = 3, w = 1, u = 1, x = 1;
	struct entry *n = &h->tlb[rnd(TLB)];

	/* From a table it remembers. */
	if (rnd(2))
		for (int i = 0; i < TLB; i++) {
			struct entry *e = &h->tlb[i];

			if (e->valid && e->level && e->level <= l &&
			    e->pcid == pcid &&
			    e->va >> (12 + 9 * e->level) ==
				    va >> (12 + 9 * e->level)) {
				t = e->phys;
				l = e->level - 1;
				w = e->w, u = e->u, x = e->x;
			}
		}
	for (;; l--) {
		uint64_t e = ((uint64_t *)t)[va >> (12 + 9 * l) & 511];

		CHECK(!is_page(t) || refs[(t - ARENA) >> 12],
		      "cpu %d walks through a table that is gone (%s)", c,
		      where());
		if (!(e & PAGE_PRESENT))
			return NULL;
		w &= !!(e & PAGE_WRITABLE);
		u &= !!(e & PAGE_USER);
		x &= !(e >> 63);
		t = e & PHYS;
		if (l && rnd(4))
			continue;
		*n = (struct entry){ 1, (uint8_t)l, (uint8_t)w, (uint8_t)u,
				     (uint8_t)x,
				     !l && (e & PAGE_GLOBAL) &&
					     (h->cr4 & CR4_PGE),
				     pcid, va & ~4095ULL, t };
		fills++;
		if (!l)
			break;
		n = &h->tlb[rnd(TLB)];
	}
	if (h->cr3 & PTI_CR3_USER_TABLE && pti_active)
		CHECK(va < TASK_SIZE || allowed(va),
		      "the program's table maps %llx", va);
	return n;
}

static FAST struct entry *find(int c, uint64_t va)
{
	struct hw *h = &hw[c];

	va &= ~4095ULL;
	for (int i = 0; i < TLB; i++) {
		struct entry *e = &h->tlb[i];

		if (e->valid && !e->level && e->va == va &&
		    (e->global || e->pcid == (h->cr3 & 0xfff)))
			return e;
	}
	return NULL;
}

/* A program that writes through an old entry to a page that only it has does
 * no harm: a fork that failed leaves such.  0: as the tables say. */
static FAST int is_stale(uint64_t top, const struct entry *e)
{
	struct result r = walk(top, e->va);

	if (e->level)
		return r.table[e->level - 1] != e->phys;
	if (!r.ok || r.phys != e->phys || (e->u && !r.u) || (e->x && !r.x))
		return 1;
	return e->w && !r.w &&
	       !(is_page(e->phys) && refs[(e->phys - ARENA) >> 12] == 1 &&
		 e->va < TASK_SIZE);
}

/* The entry is used: is it right?  While a call changes the program's memory
 * another processor may be a moment behind. */
static void use(int c, const struct entry *e)
{
	uint64_t top = top_of(hw[c].cr3);

	uses++;
	if (!is_stale(top, e))
		return;
	if (e->va < TASK_SIZE && in_kernel && cur->pml4 &&
	    space_of(top) == (uint64_t)cur->pml4) {
		stale_seen++;
		return;
	}
	CHECK(0, "cpu %d uses an old translation of %llx (%s)", c, e->va,
	      where());
}

static FAST void drop(int c, int pcid, int globals)
{
	for (int i = 0; i < TLB; i++) {
		struct entry *e = &hw[c].tlb[i];

		if ((pcid < 0 || e->pcid == pcid) && (globals || !e->global))
			e->valid = 0;
	}
}

/* ---- privileged instructions ------------------------------------------------- */
#define GP(cond, ...) CHECK(!(cond), "general protection: " __VA_ARGS__)

void sim_write_cr3(uint64_t v);
void sim_write_cr3(uint64_t v)
{
	int keep = v >> 63;

	GP(keep && !(sim_cr4 & CR4_PCIDE), "bit 63 of cr3");
	GP(v >> 52 & 0x7ff, "cr3 %llx", v);
	v &= ~NO_FLUSH;
	CHECK(is_page(v & PHYS) && refs[((v & PHYS) - ARENA) >> 12],
	      "cr3 %llx: no such table", v);
	if (!pti_active)
		CHECK(!(v & 0xfff), "cr3 %llx", v);
	else
		CHECK(!(v & 0x1000) == !(v & 0x800) || !(sim_cr4 & CR4_PCIDE),
		      "cr3 %llx: the one's table, the other's number", v);
	sim_cr3 = v;
	if (!keep)
		drop(here, sim_cr4 & CR4_PCIDE ? (int)(v & 0xfff) : -1, 0);
	regs_out();
}

void sim_write_cr4(uint64_t v);
void sim_write_cr4(uint64_t v)
{
	uint64_t diff = v ^ sim_cr4;

	GP((diff & v & CR4_PCIDE) && (sim_cr3 & 0xfff), "cr4.pcide");
	GP((v & CR4_PCIDE) && !chip.pcid, "cr4.pcide");
	if (diff & (CR4_PGE | CR4_PCIDE))
		drop(here, -1, 1);
	sim_cr4 = v;
	regs_out();
}

void sim_invlpg(uint64_t va);
void sim_invlpg(uint64_t va)
{
	uint16_t pcid = sim_cr3 & 0xfff;

	for (int i = 0; i < TLB; i++) {
		struct entry *e = &hw[here].tlb[i];

		if (e->level ? e->pcid == pcid :
			       e->va == (va & ~4095ULL) &&
				       (e->global || e->pcid == pcid))
			e->valid = 0;
	}
}

void sim_invpcid(uint64_t type, const uint64_t *desc);
void sim_invpcid(uint64_t type, const uint64_t *desc)
{
	CHECK(chip.invpcid, "invpcid is an invalid opcode");
	GP(type > 3 || desc[0] >> 12 || (type < 2 && desc[0] &&
	   !(sim_cr4 & CR4_PCIDE)), "invpcid %llu %llx", type, desc[0]);
	if (type)
		drop(here, type == 1 ? (int)desc[0] : -1, type == 2);
	else
		for (int i = 0; i < TLB; i++) {
			struct entry *e = &hw[here].tlb[i];

			if (!e->global && e->pcid == desc[0] &&
			    e->va >> (12 + 9 * e->level) ==
				    desc[1] >> (12 + 9 * e->level))
				e->valid = 0;
		}
}

void sim_cpuid(uint32_t *r); /* a, b, c, d */
void sim_cpuid(uint32_t *r)
{
	uint32_t leaf = r[0];
	const uint32_t *v = (const uint32_t *)chip.vendor;

	memset(r, 0, 16);
	switch (leaf) {
	case 0:
		r[0] = 0xd, r[1] = v[0], r[3] = v[1], r[2] = v[2];
		break;
	case 1:
		r[0] = chip.fms;
		r[2] = (uint32_t)chip.pcid << 17 | (chip.host ? 1U << 31 : 0);
		break;
	case 0x40000000:
		CHECK(chip.host != NULL, "nobody answers there");
		r[0] = 0x40000010;
		if (*chip.host)
			memcpy(r + 1, chip.host, 12);
		break;
	case 7:
		r[1] = (uint32_t)chip.invpcid << 10;
		r[2] = chip.leaf7_ecx;
		r[3] = (uint32_t)chip.has_caps << 29;
	}
}

uint64_t sim_rdmsr(uint32_t n);
uint64_t sim_rdmsr(uint32_t n)
{
	GP(n != 0x10a || !chip.has_caps, "rdmsr %x", n);
	return chip.caps;
}

/* ---- to the program and back --------------------------------------------------- */
/* As the way out does it. */
static void to_user(void)
{
	percpu_t *p = &areas[here];

	hw[here].user = 1;
	if (!pti_active)
		return;
	CHECK(top_of(p->entry_user_cr3) ==
		      (top_of(sim_cr3) | PTI_CR3_USER_TABLE),
	      "cpu %d would run on another table", here);
	if (!(p->entry_user_cr3 & NO_FLUSH)) {
		uint64_t v = p->entry_user_cr3;

		if (sim_cr4 & CR4_PCIDE)
			p->entry_user_cr3 |= NO_FLUSH;
		sim_write_cr3(v);
	} else {
		sim_write_cr3(p->entry_user_cr3);
	}
}

static void to_kernel(void)
{
	hw[here].user = 0;
	if (pti_active)
		sim_write_cr3((sim_cr3 & ~USER_BITS) |
			      (sim_cr4 & CR4_PCIDE ? NO_FLUSH : 0));
}

/* The program reads or writes.  Its page, or 0: a fault. */
static uint64_t user_access(uint64_t va, int write)
{
	struct entry *e = find(here, va), seen;

	if (!e)
		e = fill(here, va);
	if (!e || !e->u || (write && !e->w)) {
		/* A fault: the entry is gone after it. */
		sim_invlpg(va);
		return 0;
	}
	seen = *e;
	use(here, &seen);
	return seen.phys;
}

/* ---- everything a processor could still use ------------------------------------- */
static int usable(int c, const struct entry *e)
{
	uint64_t cr3 = c == here ? sim_cr3 : hw[c].cr3;
	uint64_t out = areas[c].entry_user_cr3;

	if (!e->valid)
		return 0;
	if (e->global || e->pcid == (cr3 & 0xfff))
		return 1;
	if (!pti_pcid)
		return 0;
	if (cr3 & PTI_CR3_USER_TABLE)
		return e->pcid == (cr3 & 0xfff & ~USER_BITS);
	return (out & NO_FLUSH) && (out & PTI_CR3_USER_TABLE) &&
	       e->pcid == (out & 0xfff);
}

static FAST void page_is_free(unsigned n)
{
	uint64_t phys = ARENA + n * PG;

	for (int c = 0; c < ncpu; c++)
		for (int i = 0; i < TLB; i++) {
			const struct entry *e = &hw[c].tlb[i];

			if (e->phys == phys && usable(c, e))
				CHECK(0,
				      "a page is given back, but cpu %d still has it at %llx, level %d, number %x (%s)",
				      c, e->va, e->level, e->pcid, where());
		}
}

/* The pages below a table of a program that maps the entry code: there may be
 * nothing else.  How many there are. */
static unsigned entry_code_pages(const uint64_t *t, int shift, uint64_t base)
{
	unsigned n = 0;

	for (uint64_t i = 0; i < 512; i++) {
		uint64_t va = base | i << shift, k = (va - ENTRY_TEXT) / PG;

		if (!(t[i] & 1))
			continue;
		CHECK(!(t[i] & (PAGE_USER | PAGE_NO_EXECUTE)), "%llx: %llx", va,
		      t[i]);
		if (shift > 12) {
			CHECK(!(t[i] & PAGE_SIZE_FLAG), "a large page");
			n += entry_code_pages((uint64_t *)(t[i] & PHYS),
					      shift - 9, va);
			continue;
		}
		CHECK(k < ENTRY_PAGES, "a program sees %llx", va);
		CHECK((t[i] & PHYS) == entry_text[k] && !(t[i] & PAGE_WRITABLE),
		      "the entry code at %llx: %llx", va, t[i]);
		n++;
	}
	return n;
}

/* The two tables of a program. */
static void check_tables(const uint64_t *pml4)
{
	const uint64_t *user = pml4 + PTI_USER;
	const uint64_t *kernel = (const uint64_t *)kernel_table;
	unsigned n = 0, text = 0, slot = CPU_ENTRY_BASE >> 39 & 511;

	CHECK(!memcmp(pml4 + 256, kernel + 256, 2048), "the kernel's half");
	if (!pti_active)
		return;
	CHECK(!((uint64_t)pml4 & 0x1000), "no pair");
	for (int i = 0; i < 256; i++) {
		CHECK((pml4[i] & ~PAGE_NO_EXECUTE) == user[i],
		      "entry %d: %llx and %llx", i, pml4[i], user[i]);
		CHECK(!(user[i] & 1) || (pml4[i] & PAGE_NO_EXECUTE),
		      "entry %d can be executed", i);
	}
	CHECK(user[slot] == kernel[slot], "the entry areas");
	for (uint64_t i = 256; i < 512; i++) {
		uint64_t base = 0xffff000000000000ULL | i << 39;

		if (!(user[i] & 1) || i == slot)
			continue;
		if (i == (ENTRY_TEXT >> 39 & 511)) {
			text += entry_code_pages((uint64_t *)(user[i] & PHYS),
						 30, base);
			continue;
		}
		CHECK(i == (AREA(0) >> 39 & 511), "a program sees %llx", base);
		for (uint64_t va = base; va < base + (1ULL << 24); va += PG) {
			struct result r = walk((uint64_t)user, va);

			if (!r.ok)
				continue;
			CHECK(allowed(va), "a program sees %llx", va);
			CHECK(r.phys == ((uint64_t)&areas[(va - AREA(0)) >> 16]) +
						 4096 &&
				      !r.u && !r.x && r.w,
			      "%llx is something else", va);
			n++;
		}
	}
	CHECK(n == (unsigned)ncpu, "%u of the processors' pages", n);
	CHECK(text == ENTRY_PAGES, "%u pages of the entry code", text);
}

/* Every processor, whatever it does next: it goes to each program in turn,
 * on trial, and then all it could use must be right. */
static void audit(void)
{
	static struct hw keep_hw;
	static percpu_t keep_area;
	static uint8_t keep_pti[64 * 1024];
	int me_ = here, hooks = no_hooks;
	uint64_t bytes;
	void *pti;

	no_hooks = 1;
	pti = pti_test_state(&bytes);
	CHECK(bytes <= sizeof(keep_pti), "size");
	for (int c = 0; c < ncpu; c++) {
		uint64_t is = space_of(c == here ? sim_cr3 : hw[c].cr3);
		int known = is == kernel_table;

		for (int i = 0; i < NPROC; i++)
			known |= procs[i].t && (uint64_t)procs[i].t->pml4 == is;
		CHECK(known, "cpu %d uses the tables of nobody", c);
	}
	audits++;
	regs_out();
	for (int c = 0; c < ncpu; c++)
		for (int i = -1; i < NPROC; i++) {
			uint64_t *space = (uint64_t *)kernel_table;

			if (i >= 0) {
				if (!procs[i].t || !procs[i].t->pml4)
					continue;
				space = procs[i].t->pml4;
				if (!c)
					check_tables(space);
			}
			keep_hw = hw[c];
			keep_area = areas[c];
			memcpy(keep_pti, pti, bytes);
			regs_in(c);
			if (!hw[c].ipi && !hw[c].within) { /* (else it has that to do first) */
				if (sim_cr3 & PTI_CR3_USER_TABLE && pti_active)
					to_kernel();
				sim_flags &= ~512ULL;
				if (top_of(sim_cr3) != (uint64_t)space)
					mm_switch_address_space(space);
				for (int half = 0; half < 1 + (i >= 0); half++) {
					if (half)
						to_user();
					for (int k = 0; k < TLB; k++) {
						struct entry *e = &hw[c].tlb[k];

						if (!e->valid ||
						    !(e->global ||
						      e->pcid ==
							      (sim_cr3 & 0xfff)))
							continue;
						CHECK((kernel_changes &&
						       e->va >= TASK_SIZE) ||
							      !is_stale(top_of(sim_cr3),
									e),
						      "cpu %d could use an old translation of %llx (level %d, number %x) in process %d",
						      c, e->va, e->level,
						      e->pcid, i + 1);
						CHECK(!half || !pti_active ||
							      e->level ||
							      e->va < TASK_SIZE ||
							      allowed(e->va),
						      "a program could read %llx",
						      e->va);
					}
				}
			}
			memcpy(pti, keep_pti, bytes);
			areas[c] = keep_area;
			hw[c] = keep_hw;
		}
	regs_in(me_);
	no_hooks = hooks;
}

/* ---- who runs where ---------------------------------------------------------------- */
/* Each processor has a loop of its own; the caller of the system calls runs
 * in the place of one. */
struct ctx {
	void *sp;
};
static struct ctx loops[NCPU], caller;
void ctx_switch(void **save, void *to);
__asm__(".globl ctx_switch\n"
	"ctx_switch:\n"
	"	push %rbx\n	push %rbp\n	push %r12\n	push %r13\n"
	"	push %r14\n	push %r15\n"
	"	mov %rsp, (%rdi)\n	mov %rsi, %rsp\n"
	"	pop %r15\n	pop %r14\n	pop %r13\n	pop %r12\n"
	"	pop %rbp\n	pop %rbx\n	ret\n");

static struct ctx *running_on(int c)
{
	return !parked && c == caller_cpu ? &caller : &loops[c];
}

/* Another processor goes on for a while. */
static void go_to(int c)
{
	struct ctx *from = running_on(here), *to = running_on(c);

	if (c == here)
		return;
	regs_out();
	regs_in(c);
	ctx_switch(&from->sp, to->sp);
}

static int elsewhere(void)
{
	if (!parked && here != caller_cpu && rnd(2))
		return caller_cpu;
	return ncpu > 1 ? (here + 1 + (int)rnd((uint64_t)ncpu - 1)) % ncpu : here;
}

/* Addresses where something happened lately, or happens now. */
static uint64_t lately[32];
static uint64_t program_va(void)
{
	if (nlog && rnd(2)) {
		uint64_t va = logbuf[(nlog - 1) % 24].a[0] + rnd(4) * PG;

		if (va < TASK_SIZE)
			return va & ~4095ULL;
	}
	return lately[rnd(32)];
}
static uint64_t some_va(void)
{
	uint64_t k = rnd(40);

	if (k < 32)
		return program_va();
	if (k < 38)
		return KVA + rnd(KPAGES) * PG;
	return k == 38 ? AREA(rnd((uint64_t)ncpu)) + rnd(2) * PG :
			 CPU_ENTRY_BASE;
}

/* One that this processor has kept: those can be old. */
static uint64_t kept_va(void)
{
	for (int i = 0; i < 12; i++) {
		const struct entry *e = &hw[here].tlb[rnd(TLB)];

		if (e->valid && !e->level && e->va < TASK_SIZE &&
		    e->pcid == (sim_cr3 & 0xfff))
			return e->va;
	}
	return program_va();
}

static void take_ipi(void)
{
	int user = hw[here].user;

	if (!hw[here].ipi || !(sim_flags & 512))
		return;
	hw[here].ipi = 0;
	ipis++;
	if (user)
		to_kernel();
	sim_flags &= ~512ULL;
	areas[here].interrupt_nesting++;
	smp_tlb_shootdown_flush_and_ack();
	areas[here].interrupt_nesting--;
	sim_flags |= 512;
	if (user)
		to_user();
}

/* The kernel's code has done something others can see. */
void hook_event(int waiting);
void hook_event(int waiting)
{
	hook_left = (int)rnd(rnd(3) ? 40 : 3);
	if (no_hooks)
		return;
	events++;
	sim_tsc += 1000;
	regs_out();
	for (int n = (int)rnd(3); n--;)
		fill((int)rnd((uint64_t)ncpu), some_va());
	/* What a processor has just forgotten it looks up again at once. */
	if (waiting == 2)
		for (int n = 6; n--;)
			fill(here, program_va());
	take_ipi();
	if (running_on(here) == &caller) {
		int was = in_kernel;

		in_kernel = 1;
		if (ncpu > 1 && (sim_flags & 512) &&
		    !areas[here].preempt_count &&
		    !areas[here].interrupt_nesting &&
		    rnd(waiting == 2 ? 2 : 4) == 0) {
			/* Something else runs here now. */
			regs_out();
			parked = 1;
			moves++;
			ctx_switch(&caller.sp, loops[here].sp);
		} else if (waiting || rnd(2)) {
			go_to(elsewhere());
		}
		take_ipi();
		in_kernel = was;
	} else if (waiting || rnd(3) == 0) {
		int cpu = here; /* (a loop stays where it is) */

		hw[cpu].within++;
		for (int n = waiting == 2 && slow ? 1 + (int)rnd(8) : 1; n--;)
			go_to(elsewhere());
		hw[cpu].within--;
		take_ipi();
	}
}

static void change_to(uint64_t *space)
{
	uint64_t was = sim_flags;

	sim_flags &= ~512ULL;
	if (top_of(sim_cr3) != (uint64_t)space)
		mm_switch_address_space(space);
	else
		sched_mmu_track_done((uint64_t)space);
	sim_flags = was;
}

static uint64_t *space_of_caller(void)
{
	return cur && cur->pml4 ? cur->pml4 : (uint64_t *)kernel_table;
}

static void loop(void)
{
	for (;;) {
		uint64_t k = rnd(24);
		struct proc *p = &procs[rnd(NPROC)];

		take_ipi();
		if (top_of(sim_cr3) == avoid && avoid)
			change_to((uint64_t *)kernel_table);
		if (k < 10) {
			go_to(elsewhere());
			if (parked == 1 &&
			    (top_of(sim_cr3) == (uint64_t)space_of_caller() ||
			     rnd(8) == 0))
				k = 20;
		}
		take_ipi();
		if (k >= 10 && k < 16) {
			if (top_of(sim_cr3) == kernel_table)
				continue;
			if (rnd(3))
				to_user();
			for (int n = 1 + (int)rnd(6); n--;) {
				user_access(rnd(4) ? kept_va() : program_va(),
					    (int)rnd(2));
				if (rnd(3) == 0) {
					go_to(elsewhere());
					take_ipi();
				}
			}
			if (hw[here].user)
				to_kernel();
		} else if (k < 19 && k >= 16) {
			if (rnd(4) == 0)
				change_to((uint64_t *)kernel_table);
			else if (p->t && p->t->pml4 &&
				 (uint64_t)p->t->pml4 != avoid)
				change_to(p->t->pml4);
		} else if (k == 19) {
			change_of_kernel_page();
		} else if (k >= 20 && parked == 1) {
			parked = 2; /* nobody else takes him */
			change_to(space_of_caller());
			parked = 0;
			caller_cpu = here;
			regs_out();
			ctx_switch(&loops[here].sp, caller.sp);
		}
	}
}

/* Between two calls: the others go on, and then everything is looked at. */
static void rest(void)
{
	avoid = 0;
	for (int n = (int)rnd(4); n--;)
		go_to(elsewhere());
	take_ipi();
	if (ncpu == 1) {
		if (rnd(8) == 0)
			change_to((uint64_t *)kernel_table);
		if (rnd(8) == 0)
			change_of_kernel_page();
		if (rnd(8) == 0)
			fill(0, some_va());
		change_to(space_of_caller());
	}
	if (rnd(8) == 0)
		audit();
}

/* ---- what the kernel's code calls ------------------------------------------------- */
#define PAIRS 512u
static unsigned npairs;
static long kept; /* pages that never come back */

static uint64_t pair(size_t n, size_t align)
{
	uint64_t phys;

	CHECK(n == 2 && align == 2, "%zu pages at %zu", n, align);
	if (alloc_fails())
		return 0;
	CHECK(npairs < PAIRS, "pairs are lost");
	phys = ARENA + (ARENA_PAGES - 2 * PAIRS + 2 * npairs++) * PG;
	refs[page_no(phys)] = refs[page_no(phys) + 1] = 1;
	live_pages += 2;
	kept += 2;
	memset((void *)phys, 0xa5, 8192);
	return phys;
}
uint64_t mm_allocate_contiguous_pages_aligned(size_t n, size_t align)
{
	return pair(n, align);
}
uint64_t mm_allocate_contiguous_pages_below(size_t n, size_t align, uint64_t max)
{
	CHECK(max == 0xFFFFFFFFULL, "below %llx", max);
	return pair(n, align);
}
int sched_is_smp(void)
{
	return smp;
}
uint32_t percpu_get_online_count(void)
{
	return (uint32_t)ncpu;
}
percpu_t *percpu_get(uint32_t c)
{
	return &areas[c];
}
void lapic_send_ipi(uint32_t apic_id, uint32_t vector)
{
	CHECK(vector == IPI_TLB_SHOOTDOWN && (int)apic_id != here, "ipi");
	hw[apic_id].ipi = 1;
}
void lapic_send_ipi_all_excl_self(uint32_t vector)
{
	CHECK(vector == IPI_TLB_SHOOTDOWN, "ipi");
	for (int c = 0; c < ncpu; c++)
		if (c != here)
			hw[c].ipi = 1;
}
uint64_t lapic_get_tsc_freq(void)
{
	return 1000000000;
}

/* A page of the kernel is mapped anew, as vmalloc does it. */
static void change_of_kernel_page(void)
{
	static int busy[KPAGES];
	unsigned i = (unsigned)rnd(KPAGES);
	uint64_t was = kpage[i], *pte = kernel_pte(KVA + i * PG);
	int fail = fail_in;

	if (busy[i])
		return;
	busy[i] = 1;
	kernel_changes++;
	*pte = 0;
	hw[here].within++;
	go_to(elsewhere());
	hw[here].within--;
	if (ncpu == 1) {
		mm_flush_tlb(KVA + i * PG);
	} else if (pti_active && rnd(2)) {
		mm_flush_tlb(KVA + i * PG);
		smp_tlb_shootdown_sync();
	} else {
		CHECK(smp_tlb_shootdown_kernel_sync(), "no answer");
	}
	mm_put_page(was);
	fail = fail_in;
	fail_in = -1;
	kpage[i] = mm_allocate_physical_page();
	fail_in = fail;
	*pte = kpage[i] | PAGE_PRESENT | PAGE_WRITABLE | PAGE_GLOBAL |
	       PAGE_NO_EXECUTE;
	kernel_changes--;
	busy[i] = 0;
}

/* No other processor runs a thread of it any more. */
static void others_leave(uint64_t pml4)
{
	int again;

	avoid = pml4;
	do {
		again = 0;
		for (int c = 0; c < ncpu; c++)
			if (c != here && (space_of(hw[c].cr3) == pml4 ||
					  areas[c].mmu_active_pml4 == pml4 ||
					  areas[c].mmu_incoming_pml4 == pml4)) {
				again = 1;
				go_to(c);
				take_ipi();
				break;
			}
	} while (again);
}
int sched_exec_de_thread(uint32_t *p)
{
	(void)p;
	others_leave((uint64_t)cur->pml4);
	return 0;
}
static void leave(struct proc *p)
{
	uint64_t pml4 = (uint64_t)p->t->pml4;

	others_leave(pml4);
	if (cur == p->t) {
		cur = &no_task;
		change_to((uint64_t *)kernel_table);
	}
}

bool mm_read_trylock(mm_rwsem_t *s)
{
	mm_read_lock(s);
	return true;
}

/* Copy-on-write; now and then of a page that is not the page allocator's (a
 * device's), which every processor with this program has just read. */
static unsigned long long odd_pages;
static int copy_on_write(uint64_t va, uint64_t *pte)
{
	static uint8_t odd[4096] __attribute__((aligned(4096)));
	uint64_t was = *pte, phys = was & PHYS;
	int ok;

	va &= ~4095ULL;
	if (rnd(8) || !(was & PAGE_COW) || !is_page(phys))
		return mm_handle_cow_fault(va);
	odd_pages++;
	memcpy(odd, (void *)phys, PG);
	*pte = (was & ~PHYS) | (uint64_t)odd;
	for (int c = 0; c < ncpu; c++) {
		for (int i = 0; i < TLB; i++)
			if (hw[c].tlb[i].va == va && hw[c].tlb[i].phys == phys)
				hw[c].tlb[i].valid = 0;
		if (space_of(c == here ? sim_cr3 : hw[c].cr3) ==
		    (uint64_t)cur->pml4)
			fill(c, va);
	}
	ok = mm_handle_cow_fault(va);
	for (int c = 0; c < ncpu; c++)
		for (int i = 0; i < TLB; i++) {
			struct entry *e = &hw[c].tlb[i];

			if (!e->valid || e->phys != (uint64_t)odd)
				continue;
			CHECK(!ok || !usable(c, e),
			      "cpu %d goes on reading what was copied at %llx",
			      c, va);
			e->valid = 0;
		}
	if (ok)
		mm_put_page(phys);
	else
		*pte = was;
	return ok;
}

/* ---- the caller's own accesses -------------------------------------------------------- */
static uint64_t *access_at(uint64_t va, int write)
{
	CHECK(sim_flags & 512, "interrupts off after a call");
	rest();
	lately[rnd(32)] = va & ~4095ULL;
	lately[rnd(32)] = (va & ~4095ULL) + PG;
	for (int i = 0; i < 8; i++) {
		int copy = rnd(4) == 0; /* the kernel does it for him */
		uint64_t phys, *pte;

		if (!copy)
			to_user();
		phys = va < TASK_SIZE ? user_access(va, write) : 0;
		if (!copy)
			to_kernel();
		if (phys)
			return (uint64_t *)phys;
		pte = mm_get_page_table_from_pml4(cur->pml4, va, false);
		if (!pte || !(*pte & PAGE_PRESENT)) {
			if (!mm_handle_demand_fault(va, 0))
				return NULL;
		} else if (!(*pte & PAGE_USER)) {
			CHECK(!write || !mm_handle_cow_fault(va),
			      "%llx: a write is allowed", va);
			return NULL;
		} else if (write && !(*pte & PAGE_WRITABLE)) {
			int off = rnd(4) == 0, ok;

			/* A signal frame may be written with interrupts off:
			 * nobody can be told then. */
			if (off) {
				others_leave((uint64_t)cur->pml4);
				sim_flags &= ~512ULL;
			}
			ok = copy_on_write(va, pte);
			if (off)
				sim_flags |= 512;
			if (!ok)
				return NULL;
		} /* else what was kept is older: again */
	}
	CHECK(0, "%llx faults for ever", va);
	return NULL;
}

/* ---- the decision ------------------------------------------------------------------------ */
static void test_table(void)
{
	static const char I[] = "GenuineIntel", VM[] = "VMwareVMware",
			  VB[] = "VBoxVBoxVBox", KVM[] = "KVMKVMKVM\0\0",
			  HV[] = "Microsoft Hv";
	enum { GFNI = 1 << 8, VAES = 1 << 9, CLMUL = 1 << 10, VNNI = 1 << 11,
	       OTHERS = ~(GFNI | VAES | CLMUL | VNNI), SERIALIZE = 1 << 14 };
	static const struct {
		const char *vendor;
		const char *hypervisor;
		unsigned int family, model, stepping;
		uint32_t ecx, edx;
		uint64_t caps;
		int affected;
	} t[] = {
		{ "AuthenticAMD", "", 0x17, 0x71, 0, 0, 0, 0, 0 },
		{ "AuthenticAMD", KVM, 6, 0x5e, 3, 0, 0, 0, 0 },
		{ "HygonGenuine", "", 0x18, 1, 0, 0, 0, 0, 0 },
		/* Skylake, by itself and as a guest, with all it can have. */
		{ I, "", 6, 0x5e, 3, 0, 0, 0, 1 },
		{ I, "", 6, 0x5e, 3, OTHERS, ~SERIALIZE, 1ULL << 3, 1 },
		{ I, VM, 6, 0x5e, 3, OTHERS, ~SERIALIZE, ~1ULL, 1 },
		{ I, VB, 6, 0x5e, 3, 0, 0, 0, 1 },
		{ I, KVM, 6, 0x5e, 3, 0, 0, 0, 1 },
		{ I, "", 6, 0x4e, 3, 0, 0, 0, 1 },
		{ I, "", 6, 0x66, 3, 0, 0, 0, 1 }, /* Cannon Lake */
		/* The same model with and without the fault. */
		{ I, VM, 6, 0x8e, 9, 0, 0, 0, 1 },
		{ I, VM, 6, 0x8e, 10, 0, 0, 0, 1 },
		{ I, VM, 6, 0x8e, 11, 0, 0, 0, 0 },
		{ I, "", 6, 0x8e, 12, 0, 0, 0, 0 },
		{ I, KVM, 6, 0x8e, 12, 0, 0, 0, 1 },
		{ I, "", 6, 0x9e, 10, 0, 0, 0, 1 },
		{ I, "", 6, 0x9e, 11, 0, 0, 0, 1 },
		{ I, "", 6, 0x9e, 12, 0, 0, 0, 0 },
		{ I, "", 6, 0x9e, 13, 0, 0, 0, 0 },
		{ I, "", 6, 0x55, 4, 0, 0, 0, 1 },
		{ I, KVM, 6, 0x55, 4, VNNI, 0, 0, 0 },
		{ I, "", 6, 0x55, 6, 0, 0, 0, 1 },
		{ I, "", 6, 0x55, 7, 0, 0, 0, 0 },
		{ I, "", 6, 0xa5, 2, 0, 0, 0, 0 },
		{ I, "", 6, 0xa6, 0, 0, 0, 0, 0 },
		/* New ones whose host hides the register, the instructions,
		 * both. */
		{ I, "", 6, 0x8c, 1, 0, 0, 1, 0 },
		{ I, "", 6, 0xb5, 0, 0, 0, 0x1d, 0 },
		{ I, VM, 6, 0xb5, 0, GFNI | VAES | CLMUL, 0, 0, 0 },
		{ I, VM, 6, 0xc5, 2, 0, 0, 0, 0 },
		{ I, VM, 6, 0xc6, 2, 0, 0, 0x2c, 0 },
		{ I, VB, 6, 0xba, 2, 0, 0, 0, 0 },
		{ I, KVM, 6, 0xba, 2, GFNI, 0, 0, 0 },
		{ I, HV, 6, 0xba, 2, VAES, 0, 0, 0 },
		{ I, "?", 6, 0x9a, 3, CLMUL, 0, 0, 0 },
		{ I, KVM, 6, 0x9a, 3, 0, SERIALIZE, 0, 0 },
		{ I, VM, 18, 1, 0, 0, 0, 0, 0 },
		/* A name an old processor may have been given. */
		{ I, KVM, 6, 0x6a, 6, OTHERS, ~SERIALIZE, 0, 1 },
		{ I, HV, 6, 0x6a, 6, 0, 0, 0, 1 },
		{ I, "?", 6, 0x8f, 6, 0, 0, 0, 1 },
		{ I, KVM, 18, 1, 0, 0, 0, 0, 1 },
		{ I, "", 6, 0x1c, 0, 0, 0, 0, 0 }, /* in order */
		{ I, "", 6, 0x26, 0, 0, 0, 0, 0 },
		{ I, "", 6, 0x27, 0, 0, 0, 0, 0 },
		{ I, "", 6, 0x35, 0, 0, 0, 0, 0 },
		{ I, "", 6, 0x36, 0, 0, 0, 0, 0 },
		{ I, "", 6, 0x37, 0, 0, 0, 0, 1 },
		{ I, "", 15, 0x1c, 0, 0, 0, 0, 1 },
		{ I, "", 6, 0x0f, 0, 0, 0, 0, 1 },
		{ "CentaurHauls", "", 7, 0x3b, 0, GFNI, 0, 0, 1 },
	};

	for (unsigned i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
		struct pti_cpu_facts c = { .family = t[i].family,
				     .model = t[i].model,
				     .stepping = t[i].stepping,
				     .leaf7_ecx = t[i].ecx,
				     .leaf7_edx = t[i].edx,
				     .caps = t[i].caps };

		memcpy(c.vendor, t[i].vendor, 12);
		for (int k = 0; k < 12 && t[i].hypervisor[k]; k++)
			c.hypervisor[k] = t[i].hypervisor[k];
		CHECK(!pti_cpu_safe(&c) == !!t[i].affected,
		      "line %u: %s \"%s\" %x/%x/%x %x %x %llx", i,
		      t[i].vendor, t[i].hypervisor, t[i].family, t[i].model,
		      t[i].stepping, t[i].ecx, t[i].edx, t[i].caps);
	}
}

int mprotect(void *at, size_t bytes, int rights);
/* The code can be written to only while bit 16 of CR0 is off. */
void sim_write_cr0(uint64_t v);
void sim_write_cr0(uint64_t v)
{
	CHECK(!((v ^ sim_cr0) & ~0x10000ULL), "cr0 %llx", v);
	CHECK(v & 0x10000 || !(sim_flags & 512),
	      "the code is open with interrupts on");
	sim_cr0 = v;
	CHECK(!mprotect(site_code, sizeof(site_code), v & 0x10000 ? 1 : 3),
	      "mprotect");
}

/* What the code looks like: one place after the other, all else untouched. */
static void check_sites(int on, int numbers, int smap)
{
	static uint8_t want[4096];

	memset(want, 0xCC, sizeof(want));
	memcpy(want + 3, on ? "\xe9\x20\0\0\0" : NOP5, 5);
	memcpy(want + 60, on ? "\xe9\xca\xff\xff\xff" : NOP5, 5);
	memcpy(want + 20, on && numbers ? "\xe9\xe1\x0f\0\0" : NOP5, 5);
	memcpy(want + 100, on && !numbers ? NOP5 : BTS_REG, 5);
	memcpy(want + 110,
	       on && !numbers ? NOP5 "\x0f\x1f\0\x0f\x1f\0" : BTS_MEM, 11);
	memcpy(want + 200, smap ? "\x0f\x01\xca" : "\x0f\x1f\0", 3);
	for (int i = 0; i < 4096; i++)
		CHECK(site_code[i] == want[i], "byte %d of the code: %x", i,
		      site_code[i]);
	CHECK(sim_cr0 == 0x80010033, "cr0 afterwards");
}

static void boot(void)
{
	uint64_t old = mm_allocate_physical_page();

	test_mm_start(old, ARENA, ARENA_PAGES);
	kernel_table = old;
	for (int c = 0; c < NCPU; c++) {
		areas[c].self = &areas[c];
		areas[c].cpu_id = areas[c].apic_id = (uint32_t)c;
		hw[c].flags = 0;
		hw[c].cr4 = CR4_PGE | 0x20;
		*kernel_pte(AREA(c)) = (uint64_t)&areas[c] | 0x103;
		*kernel_pte(AREA(c) + PG) = ((uint64_t)&areas[c] + PG) | 0x103;
		*kernel_pte(CPU_ENTRY_BASE + (uint64_t)c * CPU_ENTRY_SIZE) =
			mm_allocate_physical_page() | 0x103;
	}
	for (int i = 0; i < KPAGES; i++) {
		kpage[i] = mm_allocate_physical_page();
		*kernel_pte(KVA + (uint64_t)i * PG) = kpage[i] | 0x103;
	}
	*kernel_pte(TEXT) = mm_allocate_physical_page() | 0x103;
	*kernel_pte(DIRECT) = ARENA | 0x103;
	for (int i = 0; i < ENTRY_PAGES; i++) {
		entry_text[i] = mm_allocate_physical_page();
		*kernel_pte(ENTRY_TEXT + (uint64_t)i * PG) = entry_text[i] |
							     0x103;
	}
	memset(site_code, 0xCC, sizeof(site_code));
	memcpy(site_code + 3, NOP5, 5);
	memcpy(site_code + 60, NOP5, 5);
	memcpy(site_code + 20, NOP5, 5);
	memcpy(site_code + 100, BTS_REG, 5);
	memcpy(site_code + 110, BTS_MEM, 11);
	memcpy(site_code + 200, "\x0f\x1f\0", 3);
	sim_write_cr0(sim_cr0);
	hw[0].cr3 = old;
	regs_in(0);
	quiet = 1;
	pti_init(cmdline, chip.oem);
	quiet = 0;
	kernel_table = mm_kernel_pml4();
	CHECK(kernel_table == sim_cr3, "the table in use");
}

/* What comes of a processor and a command line. */
static void decide(const char *vendor, uint32_t fms, int has_caps, uint64_t caps,
		   const char *line, int on, const char *text)
{
	int status = 0, pid = fork();

	if (!pid) {
		memcpy(chip.vendor, vendor, 12);
		chip.fms = fms;
		chip.has_caps = has_caps;
		chip.caps = caps;
		cmdline = line;
		boot();
		CHECK(!strcmp(pti_meltdown_text(), text), "\"%s\" with \"%s\"",
		      pti_meltdown_text(), line ? line : "(none)");
		CHECK(pti_active == !!on, "\"%s\": %d", line, pti_active);
		_exit(0);
	}
	waitpid(pid, &status, 0);
	CHECK(!status, "%s %x \"%s\"", vendor, fms, line ? line : "(none)");
}

static void test_decision(void)
{
	static const char I[] = "GenuineIntel", A[] = "AuthenticAMD";
	static const char no[] = "Not affected", yes[] = "Mitigation: PTI";
	static const char bad[] = "Vulnerable";

	CHECK(!strcmp(pti_meltdown_text(), "Unknown"), "before the start");
	decide(I, 0x506e3, 0, 0, NULL, 1, yes);
	decide(I, 0x506e3, 0, 0, "", 1, yes);
	decide(I, 0x506e3, 1, 0, "root=UUID=1 quiet", 1, yes);
	decide(I, 0x506e3, 1, 1, "", 0, no);
	decide(I, 0x806c1, 1, 0x2b, "", 0, no);
	decide(I, 0xb06f2, 1, 0x2b, "pti=on", 1, no);
	decide(I, 0x106ca, 0, 0, "", 0, no);
	decide(A, 0x870f10, 0, 0, "", 0, no);
	decide(A, 0x870f10, 0, 0, "x pti=on y", 1, no);
	decide(I, 0x506e3, 0, 0, "pti=off", 0, bad);
	decide(I, 0x506e3, 0, 0, "a  nopti", 0, bad);
	decide(I, 0x506e3, 0, 0, "mitigations=off", 0, bad);
	decide(I, 0x506e3, 0, 0, "pti=auto", 1, yes);
	decide(I, 0x506e3, 0, 0, "pti=off pti=on", 1, yes);
	decide(I, 0x506e3, 0, 0, "pti=on pti=off", 0, bad);
	/* What the boot menu's safe mode adds. */
	decide(I, 0x506e3, 0, 0,
	       "root=UUID=1 nokaslr norandmaps pti=off randomize_kstack_offset=off",
	       0, bad);
	/* Guests: the register is hidden, or says nothing. */
	chip.host = "VMwareVMware";
	decide(I, 0x506e3, 0, 0, "", 1, yes);
	decide(I, 0xb0650, 0, 0, "", 0, no);
	decide(I, 0xb0650, 1, 0, "", 0, no);
	chip.host = "KVMKVMKVM\0\0";
	decide(I, 0xb06a2, 0, 0, "", 1, yes);
	chip.leaf7_ecx = 1 << 8;
	decide(I, 0xb06a2, 0, 0, "", 0, no);
	chip.leaf7_ecx = 0;
	chip.oem = "BOCHS ";
	decide(I, 0xb06a2, 0, 0, "", 1, yes);
	chip.oem = "VBOX  ";
	decide(I, 0xb06a2, 0, 0, "", 0, no);
	decide(I, 0x506e3, 0, 0, "", 1, yes);
	chip.oem = NULL;
	chip.host = "";
	decide(I, 0xb06a2, 0, 0, "", 1, yes);
	chip.host = NULL;
	/* Not the word, only its letters. */
	decide(I, 0x506e3, 0, 0, "xpti=off noptimism pti=offline", 1, yes);
}

int main(int argc, char **argv)
{
	unsigned long steps = argc > 2 ? (unsigned long)atoi(argv[2]) : 30000;
	const char *mode = argc > 1 ? argv[1] : "invpcid";
	long first;

	if (argc > 3)
		seed = (uint64_t)atoi(argv[3]);
	slow = seed & 1;
	CHECK(mmap((void *)ARENA, ARENA_PAGES * 4096UL, 3, 0x4000 | 0x100022, -1,
		   0) == (void *)ARENA,
	      "no memory at %llx", ARENA);
	for (unsigned i = 0; i < ARENA_PAGES - 2 * PAIRS; i++)
		stack_[nfree++] = ARENA_PAGES - 2 * PAIRS - 1 - i;
	cells = mmap(NULL, MAX_CELLS * 8UL, 3, 0x4022, -1, 0);
	for (int i = 0; i < NFD; i++) {
		files[i].refcount = 1;
		files[i].flags = 2;
	}
	shm.size = SHM_PAGES * PG;
	shm.npages = SHM_PAGES;
	for (unsigned i = 0; i < SHM_PAGES; i++)
		shm_val[i] = file_word(FD_SHM, i);

	if (!strcmp(mode, "decision")) {
		test_table();
		test_decision();
		printf("pti decision: %llu checks, 0 failed\n", checks);
		return 0;
	}
	if (strstr(mode, "noinvpcid"))
		cmdline = "noinvpcid";
	if (strstr(mode, "nopcid"))
		cmdline = "nopcid";
	if (strstr(mode, "off"))
		cmdline = "pti=off";
	if (strstr(mode, "one"))
		ncpu = 1, smp = 0;

	boot();
	CHECK(pti_active == !strstr(mode, "off"), "on or off");
	test_smp_cpus((uint32_t)ncpu);
	g_smp_up_mode = 0;
	for (int c = 0; c < ncpu; c++) {
		uint64_t *sp = (uint64_t *)((char *)malloc(1 << 18) + (1 << 18));

		hw[c].cr3 = kernel_table;
		regs_in(c);
		pti_init_cpu();
		CHECK(pti_map_cpu((uint32_t)c), "map");
		areas[c].mmu_active_pml4 = kernel_table;
		sim_flags |= 512;
		regs_out();
		sp = (uint64_t *)(((uint64_t)sp & ~15ULL) - 64);
		sp[6] = (uint64_t)loop;
		loops[c].sp = sp;
	}
	CHECK(pti_pcid == (pti_active && !strstr(mode, "nopcid")), "numbers");
	CHECK(!pti_active || !(sim_cr4 & CR4_PGE), "global translations");
	check_sites(pti_active, pti_pcid, 0);
	for (int i = 0; i < 2; i++) { /* each processor asks for it */
		pti_entry_clac();
		check_sites(pti_active, pti_pcid, 1);
	}
	first = live_pages - kept;
	regs_in(0);
	no_hooks = 0;
	hook_left = 1;

	test_exec();
	rest();
	test_random(steps);
	rest();
	audit();
	no_hooks = 1;
	{
		/* What was put off with interrupts off is given back now. */
		struct mm_tlb_gather g;

		mm_tlb_gather_init(&g, (uint64_t *)kernel_table);
		mm_tlb_gather_flush(&g);
	}

	for (int f = 0; f < NFD; f++)
		for (unsigned i = 0; i < FILE_PAGES; i++)
			if (cached[f][i])
				mm_free_physical_page(cached[f][i]);
	for (unsigned i = 0; i < SHM_PAGES; i++)
		if (shm_phys[i])
			mm_free_physical_page(shm_phys[i]);
	CHECK(live_pages - kept == first || kernel_changes,
	      "%ld pages lost", live_pages - kept - first);
	CHECK(live_allocs == 0, "%ld allocations lost", live_allocs);
	CHECK(npairs <= NPROC + 3, "%u pairs", npairs);
	CHECK(pti_active || !npairs, "tables for programs without need");
	CHECK(steps < 6000 || odd_pages > 5, "%llu odd pages", odd_pages);
	printf("pti %s: %llu checks, 0 failed (%llu events, %llu uses, %llu fills, %llu interrupts, %llu moves, %llu audits, %llu a moment behind)\n",
	       mode, checks, events, uses, fills, ipis, moves, audits,
	       stale_seen);
	return 0;
}

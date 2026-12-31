/*
 * Runs the kernel's entry code (interrupt.asm, syscall.asm) as an ordinary
 * program and checks that %gs is right wherever it matters.
 *
 * The stubs are the real ones.  What they may not do outside a kernel --
 * SWAPGS, CLI, RDMSR, SYSRET ... -- traps, and the signal handler here plays
 * the processor: it keeps the privilege level, the interrupt flag and the GS
 * base SWAPGS exchanges with, and it delivers interrupts and exceptions the
 * way the processor does.  Only IRETQ would run by itself, so the assembler is
 * told to emit HLT for it.
 *
 * Every way in and out is walked instruction by instruction, once for each
 * instruction with a non-maskable event (NMI, machine check, double fault,
 * debug exception) delivered exactly there, and with an ordinary interrupt
 * wherever they are enabled.  For that one run goes from instruction to
 * instruction, and at each of them a copy of the process gets the event.
 *
 * For programs with page tables of their own there is a CR3 as well.  While it
 * holds the program's, what the program's tables do not map (the first page of
 * the per-CPU data, the task's stack ...) cannot be reached here either, and
 * no code outside of .entry.text may run.  The jumps to the additional code
 * are written by the kernel's own function (kernel/mm/pti.c).  Three modes:
 *
 *   off     as on most processors: CR3 must not even be looked at
 *   pcid    on, and no load of CR3 but the one asked for drops translations
 *   nopcid  on, where bit 63 of CR3 must be 0
 *
 * With one of the GS bases (and not in the last mode, where the code is the
 * same) every instruction is stopped at, in the handlers too, and there a
 * stack trace is made (kernel/ke/unwind.c with a table from
 * host/orcgen.py) and compared with the calls and interruptions that really
 * led there.
 *
 * RFLAGS.AC, which lets the kernel reach the program's memory on processors
 * with SMAP, is set in the program and has to be clear in every handler: all
 * modes but the last are such processors.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#define _GNU_SOURCE
#include <asm/prctl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <ucontext.h>
#include <unistd.h>

#include "shadow.h"

#define F_IF 0x200ULL
#define F_TF 0x100ULL
#define F_AC 0x40000ULL
#define F_RESULT 0xCD5ULL /* CF PF AF ZF SF DF OF */
#define UCS 0x23
#define KCS 0x08

/* percpu_t, by the offsets the assembly uses */
#define PC_SELF 0
#define PC_STACK_RANDOM 1
#define PC_STACK_MASK 2
#define PC_RIP 3
#define PC_RFLAGS 4
#define PC_RBP 5
#define PC_RBX 6
#define PC_R12 7
#define PC_R13 8
#define PC_R14 9
#define PC_R15 10
#define PC_RAX 11
#define PC_SIGNAL 12
#define PC_RDI 14
#define PC_RSI 15
#define PC_RDX 16
#define PC_RCX 17
#define PC_R8 18
#define PC_R9 19
#define PC_R10 20
#define PC_R11 21
#define PC_FRAME 22
#define PC_URSP 512
#define PC_KRSP 23
#define PC_UCR3 24
#define PC_RSP0_BYTES 4116

extern char isr0[], isr1[], isr2[], isr6[], isr8[], isr13[], isr14[], isr18[];
extern char irq0[];
extern char ipi_vector_0xFC[], syscall_entry[], syscall_entry_pti[];
extern char user_mode_iret_trampoline[], fork_child_return[];
extern char __entry_text_start[], __entry_text_end[];

static uint64_t percpu[1024] __attribute__((aligned(4096)));
static uint8_t kstack[65536] __attribute__((aligned(4096)));
#define IST_BYTES 8192
static uint8_t ist[4][IST_BYTES] __attribute__((aligned(4096)));
static uint8_t entry_stack[4096] __attribute__((aligned(4096)));
/* struct cpu_area of processor 0, with nothing else on its page */
uint64_t cpu_areas[512] __attribute__((aligned(4096)));
static uint8_t ustack[4096] __attribute__((aligned(4096)));
static uint8_t altstack[262144] __attribute__((aligned(4096)));

/* the emulated processor */
static int cpl;
static int iflag;
static uint64_t kgs; /* what SWAPGS exchanges with */
static uint64_t cr3;
static uint64_t dr6;
static int ac; /* RFLAGS.AC: never in the real register, where it means more */
static int smap; /* there is a CLAC instruction, and somebody has to use it */

/* Programs have page tables of their own; there is PCID. */
static int pti, pcid;
#define CR3_USER_TABLE 0x1000ULL
#define CR3_USER_PCID 0x800ULL
#define CR3_NO_FLUSH (1ULL << 63)
static uint64_t kernel_cr3, user_cr3;
static int user_flushes;
/* what is visible to the program is in one of these; `hide' takes one away */
static const struct region {
	const char *name;
	void *at;
	size_t bytes;
	int hidden; /* the program's tables do not have it */
} regions[] = {
	{ "per-CPU data, first page", percpu, 4096, 1 },
	{ "task's stack", kstack, sizeof(kstack), 1 },
	{ "cpu_areas", cpu_areas, sizeof(cpu_areas), 1 },
	{ "per-CPU data, second page", percpu + 512, 4096, 0 },
	{ "entry stack", entry_stack, sizeof(entry_stack), 0 },
	{ "double fault stack", ist[0], IST_BYTES, 0 },
	{ "NMI stack", ist[1], IST_BYTES, 0 },
	{ "machine check stack", ist[2], IST_BYTES, 0 },
	{ "debug exception stack", ist[3], IST_BYTES, 0 },
};
#define REGIONS (int)(sizeof(regions) / sizeof(regions[0]))
static int hide = -1;

/* the run */
enum { EV_VEC, EV_SYSCALL, EV_FRESH, EV_FORK };
struct run {
	int ev;
	int vec;
	int how; /* syscall: 0 normal, 1 odd address, 2 signal, 3 signal at an
		    odd address, 4 sigreturn */
	uint64_t ugs;
	uint64_t newgs; /* the kernel gives the program another base */
	int bad_iret; /* the first IRETQ to user mode faults */
	int inject; /* vector to deliver, once at every instruction */
	int flush; /* the program's translations are to be dropped */
	int in_nmi; /* an NMI has come before everything else */
	uint64_t ursp; /* the program's stack pointer, a place of the kernel's */
};
static struct run R;
static ucontext_t home;
static struct _libc_fpstate home_fp;
static greg_t ureg[NGREG];
static long steps;
static int injected, n_inj_seen, bad_seen, handler_seen;
static int in_run;
/* common to all copies of the process */
static struct { long checks, walks; int runs, bad_runs; } *total;
#define checks total->checks
#define walks total->walks
#define runs total->runs
#define bad_runs total->bad_runs
static int copy; /* this is one */
/* where in calls the interruption by the event is, while it is being handled */
static int inject_depth;
static char err[256];

/* the bytes a system call leaves out of its stack */
static uint64_t stack_random = 0x123456789ABCDEFULL, stack_mask = 0x3F0;
static long stack_left[64];

static struct shadow calls;
/* CR3 and the GS bases each interruption found (by its place in calls) */
static struct { uint64_t cr3, gs, kgs, fl; int ac, vec; } found[128];
static uint64_t last_ip;
static int walking; /* compare stack traces in this run */
static int replaced; /* the outermost frame is of an IRETQ that failed: the
			handler puts the program's in its place */
int walk(uint64_t ip, uint64_t sp, uint64_t bp, uint64_t (*out)[3], int max,
	 int *error); /* walk.c */
int in_text(uint64_t ip);

#define UADDR 0x0000123456789000ULL
#define UADDR2 0x0000234567890000ULL
#define ODD 0x8000123456789000ULL
#define UFLAGS (F_IF | 0x2)

static void fail(const char *what)
{
	if (!err[0])
		snprintf(err, sizeof(err), "%s (step %ld)", what, steps);
}
#define OK(c, what)                 \
	do {                        \
		checks++;           \
		if (!(c))           \
			fail(what); \
	} while (0)

static uint64_t gs_get(void)
{
	uint64_t v = 0;

	syscall(SYS_arch_prctl, ARCH_GET_GS, &v);
	return v;
}
static void gs_set(uint64_t v)
{
	syscall(SYS_arch_prctl, ARCH_SET_GS, v);
}

/* ---- page tables ---- */
static int in_entry_text(uint64_t ip)
{
	return ip >= (uint64_t)__entry_text_start &&
	       ip < (uint64_t)__entry_text_end;
}

static int is_hidden(const struct region *r)
{
	return r->hidden || r - regions == hide;
}

/* As the program's tables have it, or (for the test itself) all. */
static void show_all(int all)
{
	for (int i = 0; i < REGIONS; i++)
		if (is_hidden(&regions[i]) &&
		    mprotect(regions[i].at, regions[i].bytes,
			     all ? PROT_READ | PROT_WRITE : PROT_NONE))
			abort();
}

static int reachable(uint64_t at)
{
	for (int i = 0; i < REGIONS && cr3 & CR3_USER_TABLE; i++)
		if (at - (uint64_t)regions[i].at < regions[i].bytes)
			return !is_hidden(&regions[i]);
	return 1;
}

static void write_cr3(uint64_t v)
{
	OK(pti, "CR3 is written although nothing has to be done");
	OK(pcid || !(v & CR3_NO_FLUSH), "bit 63 of CR3 without PCID");
	OK((v & ~CR3_NO_FLUSH) == kernel_cr3 || (v & ~CR3_NO_FLUSH) == user_cr3,
	   "a value in CR3 that is neither the kernel's nor the program's");
	OK(!iflag, "CR3 changed with interrupts on");
	if (pcid && !(v & CR3_NO_FLUSH)) {
		OK(v & CR3_USER_TABLE,
		   "the kernel's translations are dropped for nothing");
		user_flushes++;
	}
	cr3 = v & ~CR3_NO_FLUSH;
}

/* ---- the kernel's C side ---- */
static inline uint64_t kernel_gs(void)
{
	uint64_t v;

	__asm__ volatile("rdgsbase %0" : "=r"(v));
	return v;
}
static void smash_xmm(void)
{
	__asm__ volatile("pcmpeqd %%xmm0, %%xmm0\n\tpcmpeqd %%xmm7, %%xmm7\n\t"
			 "pcmpeqd %%xmm15, %%xmm15"
			 ::: "xmm0", "xmm7", "xmm15");
}
static void in_kernel(void)
{
	OK(kernel_gs() == (uint64_t)percpu, "%gs is not the per-CPU data");
	OK(cpl == 0, "handler outside kernel mode");
	OK(cr3 == kernel_cr3, "handler without the kernel's page tables");
	OK(!smap || !ac, "handler with the program's RFLAGS.AC");
}
/* From user mode every event ends up where it would lie had the processor
 * begun on the task's stack. */
static void on_task_stack(const uint64_t *regs)
{
	/* (a return that failed: from there the processor has begun below) */
	if ((regs[18] & 3) == 3 && (pti || !bad_seen))
		OK((uint64_t)regs == (uint64_t)kstack + sizeof(kstack) - 176,
		   "the program's registers are at another place");
}
static void body(uint64_t *regs)
{
	in_kernel();
	on_task_stack(regs);
	if ((regs[18] & 3) != 3)
		return;
	handler_seen++;
	smash_xmm();
	OK(kgs == R.ugs || kgs == R.newgs, "the program's GS base is lost");
	if (R.newgs)
		kgs = R.newgs;
	/* handlers let interrupts in for a while */
	in_kernel();
	ac = 1; /* and reach the program's memory */
	__asm__ volatile("sti\n\tnop\n\tnop\n\tcli" ::: "memory");
	ac = 0;
	in_kernel();
}
/* What decides how to go back is the kernel's own (exception_handler() in
 * interrupt.c), see test-kernel-entry.sh.  The rest of it is here. */
int test_in_nmi(void);
void test_nmi_done(void);
void test_current(void)
{
	in_kernel();
	if (injected && R.inject == 1)
		n_inj_seen = 1;
}
int handle_bug_trap(uint64_t *regs)
{
	(void)regs;
	in_kernel();
	n_inj_seen = 1;
	return 1;
}
void exception_handler_body(uint64_t *regs)
{
	if (regs[15] == 2 || regs[15] == 8 || regs[15] == 18) {
		if (injected && !n_inj_seen)
			n_inj_seen = 1;
		in_kernel();
		on_task_stack(regs);
		if ((regs[18] & 3) == 3) {
			handler_seen++;
			smash_xmm();
		}
		if (R.ursp && (regs[18] & 3) != 3 && regs[20] == R.ursp) {
			/* the stack is not the kernel's, wherever it is */
			uint64_t got[4][3];
			int error, k = walk(regs[17], regs[20], regs[8], got, 4,
					    &error);

			OK(!k && !error, "a stack trace of the program's stack");
		}
		return;
	}
	if (R.bad_iret && regs[15] == 13 && !bad_seen) {
		bad_seen = 1;
		OK(regs[18] == UCS, "bad return: not shown as the program's");
		OK(regs[17] == UADDR || regs[17] == ODD,
		   "bad return: wrong address");
		OK((regs[20] & ~0xfffULL) == (uint64_t)ustack ||
			   regs[20] == (uint64_t)ustack + sizeof(ustack),
		   "bad return: wrong stack");
		body(regs);
		regs[17] = UADDR2;
		return;
	}
	if (injected && regs[15] == (uint64_t)R.inject)
		n_inj_seen = 1;
	body(regs);
}
void irq_handler(uint64_t *regs)
{
	if (injected && (regs[18] & 3) != 3)
		n_inj_seen = 1;
	body(regs);
}
void ipi_handler(uint64_t *regs)
{
	body(regs);
}
void sched_after_fork_child(void)
{
	in_kernel();
	handler_seen++;
}
int64_t syscall_handler(uint64_t n, uint64_t a1, uint64_t a2, uint64_t a3,
			uint64_t a4, uint64_t a5, uint64_t a6)
{
	uint64_t left;

	in_kernel();
	handler_seen++;
	OK(n == (uint64_t)ureg[REG_RAX] && a1 == (uint64_t)ureg[REG_RDI] &&
		   a2 == (uint64_t)ureg[REG_RSI] &&
		   a3 == (uint64_t)ureg[REG_RDX] &&
		   a4 == (uint64_t)ureg[REG_R10] &&
		   a5 == (uint64_t)ureg[REG_R8] && a6 == (uint64_t)ureg[REG_R9],
	   "system call arguments");
	OK(kgs == R.ugs, "the program's GS base is lost");
	left = (percpu[PC_FRAME] & ~15ULL) - 16 -
	       ((uint64_t)__builtin_frame_address(0) + 16);
	OK(left <= stack_mask && !(left & 15), "place on the kernel stack");
	stack_left[left / 16 % 64]++;
	stack_random = percpu[PC_STACK_RANDOM];
	if (R.newgs)
		kgs = R.newgs;
	__asm__ volatile("sti\n\tnop\n\tnop\n\tcli" ::: "memory");
	in_kernel();
	if (R.how >= 2) {
		percpu[PC_SIGNAL] = R.how == 4 ? (uint64_t)-1 : 11;
		percpu[PC_RIP] = R.how == 3 ? ODD : UADDR2;
		percpu[PC_RSI] = 0x51;
		percpu[PC_RDX] = 0xD1;
		percpu[PC_RAX] = 0xA1;
		percpu[PC_RDI] = 0xD0;
		percpu[PC_RCX] = 0xC0;
		percpu[PC_R8] = 0x8;
		percpu[PC_R9] = 0x9;
		percpu[PC_R10] = 0x10;
		percpu[PC_R11] = 0x11;
	}
	return 0x7777;
}

/* ---- stack traces ---- */
int kentry_stack(uint64_t sp, uint64_t *lo, uint64_t *hi)
{
	*lo = (uint64_t)kstack;
	*hi = *lo + sizeof(kstack);
	for (int i = 0; i < 4 && !(sp > *lo && sp <= *hi); i++) {
		*lo = (uint64_t)ist[i];
		*hi = *lo + sizeof(ist[i]);
	}
	if (!(sp > *lo && sp <= *hi)) {
		*lo = (uint64_t)entry_stack;
		*hi = *lo + sizeof(entry_stack);
	}
	return sp > *lo && sp <= *hi;
}

static void walk_check(const greg_t *g)
{
	uint64_t got[80][3];
	char msg[240];
	int n, error;

	if (cpl != 0 || !in_text(g[REG_RIP]))
		return;
	walks++;
	n = walk(g[REG_RIP], g[REG_RSP], g[REG_RBP], got, 80, &error);
	if (!shadow_compare(&calls, g[REG_RIP], got, n, error, replaced, msg,
			    sizeof(msg)))
		fail(msg);
}

/* ---- the processor ---- */
static void push(ucontext_t *uc, uint64_t v)
{
	uc->uc_mcontext.gregs[REG_RSP] -= 8;
	*(uint64_t *)uc->uc_mcontext.gregs[REG_RSP] = v;
}

static void deliver(ucontext_t *uc, int vec)
{
	greg_t *g = uc->uc_mcontext.gregs;
	uint64_t rsp = g[REG_RSP];
	uint64_t fl = (g[REG_EFL] & ~(F_TF | F_IF)) | (iflag ? F_IF : 0) |
		      (ac ? F_AC : 0);
	int isv = vec == 8 ? 0 : vec == 2 ? 1 : vec == 18 ? 2 : vec == 1 ? 3 :
									   -1;
	char *stub = NULL;

	if (cpl == 0) {
		shadow_push(&calls, g[REG_RIP], rsp, g[REG_RBP], 1);
		found[calls.depth - 1].cr3 = cr3;
		found[calls.depth - 1].gs = gs_get();
		found[calls.depth - 1].kgs = kgs;
		found[calls.depth - 1].fl = fl & F_RESULT;
		found[calls.depth - 1].ac = ac;
		found[calls.depth - 1].vec = vec;
	}
	calls.at_call = 0;
	if (isv >= 0) {
		g[REG_RSP] = (greg_t)(ist[isv] + sizeof(ist[isv]) - 16);
	} else if (cpl == 3) {
		OK(reachable((uint64_t)percpu + PC_RSP0_BYTES),
		   "the task state segment is not mapped");
		memcpy(&g[REG_RSP], (char *)percpu + PC_RSP0_BYTES, 8);
	} else {
		g[REG_RSP] = rsp & ~15ULL;
	}
	OK(reachable((uint64_t)g[REG_RSP] - 8),
	   "the stack of an event is not mapped");
	if (vec == 1)
		dr6 = 0xFFFF0FF1;
	push(uc, cpl == 3 ? 0x1B : 0x10);
	push(uc, rsp);
	push(uc, fl);
	push(uc, cpl == 3 ? UCS : KCS);
	push(uc, g[REG_RIP]);
	switch (vec) {
	case 0: stub = isr0; break;
	case 1: stub = isr1; break;
	case 2: stub = isr2; break;
	case 6: stub = isr6; break;
	case 8: stub = isr8; push(uc, 0); break;
	case 13: stub = isr13; push(uc, 0); break;
	case 14: stub = isr14; push(uc, 4); break;
	case 18: stub = isr18; break;
	case 32: stub = irq0; break;
	case 0xFC: stub = ipi_vector_0xFC; break;
	}
	g[REG_RIP] = (greg_t)stub;
	cpl = 0;
	iflag = 0;
}

static void stop(ucontext_t *uc)
{
	in_run = 0;
	cr3 = kernel_cr3;
	gs_set(0);
	memcpy(uc->uc_mcontext.gregs, home.uc_mcontext.gregs, sizeof(gregset_t));
	memcpy(uc->uc_mcontext.fpregs, &home_fp, sizeof(home_fp));
}

/* An instruction is done: is this where the event was to arrive? */
static void boundary(ucontext_t *uc)
{
	int maskable = R.inject == 32;

	if (cpl != 0 || injected || !R.inject)
		return;
	if (maskable && !iflag)
		return;
	/* only where the stack pointer is the program's */
	if (R.ursp && (uint64_t)uc->uc_mcontext.gregs[REG_RSP] != R.ursp)
		return;
	/* A debug exception needs an access to the program's memory: there is
	 * none before the handler of an NMI counts itself. */
	if (R.inject == 1 && !test_in_nmi() &&
	    (uint64_t)uc->uc_mcontext.gregs[REG_RSP] - (uint64_t)ist[1] <=
		    IST_BYTES && !R.ursp)
		return;
	/* a WARN() stands in C code only */
	if (R.inject == 6 && in_entry_text(uc->uc_mcontext.gregs[REG_RIP]))
		return;
	steps++;
	if (bad_runs > (hide < 0 ? 200 : 0))
		return;
	fflush(stdout);
	switch (fork()) {
	case -1:
		fail("fork");
		return;
	default:
		wait(NULL);
		return;
	case 0:
		copy = 1;
	}
	runs++;
	/* Every trace costs an instruction's worth of signals: all of an NMI's,
	 * and those of the others from every seventh place. */
	if (R.inject != 2 && steps % 7)
		walking = 0;
	injected = 1;
	deliver(uc, R.inject);
	inject_depth = calls.depth;
}

/* Back in user mode: everything as the program must find it. */
static void arrived(ucontext_t *uc)
{
	greg_t *g = uc->uc_mcontext.gregs;
	uint64_t want = R.newgs ? R.newgs : R.ugs;
	static const int all[] = { REG_RAX, REG_RBX, REG_RCX, REG_RDX, REG_RSI,
				   REG_RDI, REG_RBP, REG_R8, REG_R9, REG_R10,
				   REG_R11, REG_R12, REG_R13, REG_R14,
				   REG_R15 };
	static const int saved[] = { REG_RBX, REG_RBP, REG_R12, REG_R13,
				     REG_R14, REG_R15 };
	int sys = R.ev == EV_SYSCALL;
	unsigned i;

	OK(gs_get() == want, "the program's GS base after the return");
	OK(kgs == (uint64_t)percpu, "the per-CPU base after the return");
	OK(iflag == 1, "interrupts off in user mode");
	OK(cr3 == user_cr3, "the program's page tables after the return");
	if (pcid) {
		OK(R.flush ? user_flushes > 0 : !user_flushes,
		   R.flush ? "the program's translations are kept" :
				  "the program's translations are dropped");
		OK(percpu[PC_UCR3] == (user_cr3 | CR3_NO_FLUSH),
		   "what is loaded next time");
	} else if (pti) {
		OK(percpu[PC_UCR3] == user_cr3, "what is loaded next time");
	}
	OK((uint64_t)g[REG_RSP] == (uint64_t)ureg[REG_RSP], "user stack");
	OK(ac == (R.ev == EV_VEC), "RFLAGS.AC of the program");
	if (!sys && R.ev == EV_VEC) {
		for (i = 0; i < sizeof(all) / sizeof(all[0]); i++)
			OK(g[all[i]] == ureg[all[i]], "a register changed");
		for (i = 0; i < 16; i++)
			OK(uc->uc_mcontext.fpregs->_xmm[i].element[0] ==
				   0x1000 + i,
			   "an XMM register changed");
		OK((uint64_t)g[REG_RIP] == (R.bad_iret ? UADDR2 : UADDR),
		   "return address");
	} else if (R.ev != EV_FRESH) {
		for (i = 0; i < sizeof(saved) / sizeof(saved[0]); i++)
			OK(g[saved[i]] == ureg[saved[i]], "a register changed");
	}
	if (sys && R.how < 2) {
		OK(g[REG_RAX] == 0x7777, "system call result");
		OK(g[REG_RDI] == ureg[REG_RDI] && g[REG_RSI] == ureg[REG_RSI] &&
			   g[REG_RDX] == ureg[REG_RDX] &&
			   g[REG_R8] == ureg[REG_R8] &&
			   g[REG_R9] == ureg[REG_R9] &&
			   g[REG_R10] == ureg[REG_R10],
		   "a register changed");
	}
	if (sys && (R.how == 2 || R.how == 3))
		OK(g[REG_RDI] == 11 && g[REG_RSI] == 0x51 &&
			   g[REG_RDX] == 0xD1 && !g[REG_RAX] &&
			   !g[REG_R8] && !g[REG_R9] && !g[REG_R10],
		   "signal handler arguments");
	if (sys && R.how == 4)
		OK(g[REG_RAX] == 0xA1 && g[REG_RDI] == 0xD0 &&
			   g[REG_RCX] == 0xC0 && g[REG_R11] == 0x11,
		   "registers after sigreturn");
	if (R.ev == EV_FORK)
		OK(g[REG_RAX] == 0, "fork result");
	OK(handler_seen > 0, "no handler ran");
	OK(!R.bad_iret || bad_seen, "the bad return went unnoticed");
	OK(!injected || n_inj_seen, "the event got lost");
	stop(uc);
}

static void to_user(ucontext_t *uc, uint64_t rip, uint64_t fl, uint64_t rsp)
{
	greg_t *g = uc->uc_mcontext.gregs;

	g[REG_RIP] = (greg_t)rip;
	g[REG_RSP] = (greg_t)rsp;
	iflag = !!(fl & F_IF);
	ac = !!(fl & F_AC);
	cpl = 3;
	arrived(uc);
}

static void begin(ucontext_t *uc)
{
	greg_t *g = uc->uc_mcontext.gregs;
	static const int all[] = { REG_RAX, REG_RBX, REG_RCX, REG_RDX, REG_RSI,
				   REG_RDI, REG_RBP, REG_R8, REG_R9, REG_R10,
				   REG_R11, REG_R12, REG_R13, REG_R14,
				   REG_R15 };
	uint64_t rip = UADDR, t;

	g[REG_RIP] += 2;
	memcpy(&home.uc_mcontext.gregs, g, sizeof(gregset_t));
	memcpy(&home_fp, uc->uc_mcontext.fpregs, sizeof(home_fp));
	for (unsigned i = 0; i < 15; i++)
		g[all[i]] = 0x1111111111111111ULL * (i + 1);
	for (unsigned i = 0; i < 16; i++)
		uc->uc_mcontext.fpregs->_xmm[i].element[0] = 0x1000 + i;
	g[REG_RSP] = (greg_t)(R.ursp ? R.ursp :
				       (uint64_t)ustack + sizeof(ustack));
	g[REG_RIP] = (greg_t)rip;
	memcpy(ureg, g, sizeof(ureg));

	memset(percpu, 0, sizeof(percpu));
	percpu[PC_SELF] = (uint64_t)percpu;
	percpu[PC_KRSP] = (uint64_t)kstack + sizeof(kstack);
	percpu[PC_STACK_RANDOM] = stack_random;
	percpu[PC_STACK_MASK] = stack_mask;
	kernel_cr3 = 0x12344000 | (pcid ? 3 : 0);
	user_cr3 = !pti ? kernel_cr3 :
			  kernel_cr3 | CR3_USER_TABLE |
				  (pcid ? CR3_USER_PCID : 0);
	cr3 = user_cr3;
	user_flushes = 0;
	percpu[PC_UCR3] = user_cr3 |
			  (pcid && !R.flush ? CR3_NO_FLUSH : 0);
	t = pti ? (uint64_t)entry_stack + sizeof(entry_stack) :
		  percpu[PC_KRSP];
	memcpy((char *)percpu + PC_RSP0_BYTES, &t, 8);
	cpu_areas[0] = (uint64_t)percpu;
	for (int i = 0; i < 4; i++)
		*(uint64_t *)(ist[i] + sizeof(ist[i]) - 16) = 1;
	steps = injected = n_inj_seen = bad_seen = handler_seen = 0;
	inject_depth = 0;
	last_ip = 0;
	err[0] = 0;
	in_run = 1;
	calls.depth = calls.at_call = replaced = 0;
	cpl = 3;
	iflag = 1;
	ac = 1;
	test_nmi_done();
	gs_set(R.ugs);
	kgs = (uint64_t)percpu;

	switch (R.ev) {
	case EV_VEC:
		deliver(uc, R.vec);
		break;
	case EV_SYSCALL:
		g[REG_RCX] = (greg_t)(R.how == 1 ? ODD : rip);
		g[REG_R11] = UFLAGS;
		g[REG_RIP] = (greg_t)(pti ? syscall_entry_pti : syscall_entry);
		cpl = 0;
		iflag = 0;
		ac = 0; /* SYSCALL does that (mm_initialize_syscall) */
		if (R.in_nmi)
			deliver(uc, 2);
		break;
	case EV_FRESH:
	case EV_FORK:
		/* a task's first way out: already in the kernel, and entered
		 * with interrupts on */
		cpl = 0;
		iflag = 1;
		ac = 0;
		cr3 = kernel_cr3;
		gs_set((uint64_t)percpu);
		kgs = R.ugs;
		handler_seen = R.ev == EV_FRESH;
		g[REG_RSP] = (greg_t)(kstack + sizeof(kstack));
		if (R.ev == EV_FORK) {
			push(uc, ureg[REG_R15]);
			push(uc, ureg[REG_R14]);
			push(uc, ureg[REG_R13]);
			push(uc, ureg[REG_R12]);
			push(uc, ureg[REG_RBX]);
			push(uc, ureg[REG_RBP]);
		}
		push(uc, 0x1B);
		push(uc, (uint64_t)ustack + sizeof(ustack));
		push(uc, UFLAGS);
		push(uc, UCS);
		push(uc, UADDR);
		if (R.ev == EV_FORK)
			push(uc, 0);
		g[REG_RIP] = (greg_t)(R.ev == EV_FORK ?
					      fork_child_return :
					      user_mode_iret_trampoline);
		break;
	}
	boundary(uc);
}

/* The interrupted kernel code goes on: with everything as it was. */
static void resumed(const greg_t *g)
{
	const struct frame *f;

	while (calls.depth && !calls.f[calls.depth - 1].interrupted)
		calls.depth--;
	if (!calls.depth) {
		fail("a return to the kernel, and nothing was interrupted");
		return;
	}
	f = &calls.f[--calls.depth];
	OK(f->ip == (uint64_t)g[REG_RIP] && f->sp == (uint64_t)g[REG_RSP] &&
		   f->bp == (uint64_t)g[REG_RBP],
	   "a return to another place than was interrupted");
	OK(cr3 == found[calls.depth].cr3, "CR3 after an event");
	OK((g[REG_EFL] & F_RESULT) == found[calls.depth].fl,
	   "flags after an event");
	OK(gs_get() == found[calls.depth].gs && kgs == found[calls.depth].kgs,
	   "GS bases after an event");
	OK(ac == found[calls.depth].ac, "RFLAGS.AC after an event");
	OK(found[calls.depth].vec != 1 || !dr6, "DR6 is left as it was");
	for (int i = 0; i < 4; i++)
		OK(*(uint64_t *)(ist[i] + IST_BYTES - 16) == 1,
		   "the number of the processor on a stack is gone");
}

static void on_signal_mapped(int sig, ucontext_t *uc);
static void on_signal(int sig, siginfo_t *si, void *ctx)
{
	uint64_t ip = (uint64_t)((ucontext_t *)ctx)->uc_mcontext.gregs[REG_RIP];

	(void)si;
	if (in_run && cr3 & CR3_USER_TABLE) {
		OK(in_entry_text(ip),
		   "code that the program's page tables do not map");
		show_all(1);
	}
	on_signal_mapped(sig, ctx);
	if (in_run && cr3 & CR3_USER_TABLE)
		show_all(0);
}

static void on_signal_mapped(int sig, ucontext_t *uc)
{
	greg_t *g = uc->uc_mcontext.gregs;
	uint8_t *ip = (uint8_t *)g[REG_RIP];
	uint64_t t;
	/* the registers by the numbers instructions use */
	static const int regno[16] = { REG_RAX, REG_RCX, REG_RDX, REG_RBX,
				       REG_RSP, REG_RBP, REG_RSI, REG_RDI,
				       REG_R8,	REG_R9,	 REG_R10, REG_R11,
				       REG_R12, REG_R13, REG_R14, REG_R15 };
	int rex = 0;

	if (!in_run) {
		if (sig == SIGILL)
			goto start;
		signal(sig, SIG_DFL);
		return;
	}
	shadow_step(&calls, g);
	/* return_in_nmi: out of an event by RET */
	if (last_ip && in_text(last_ip) && *(uint8_t *)last_ip == 0xC3 &&
	    calls.depth && calls.f[calls.depth - 1].interrupted &&
	    calls.f[calls.depth - 1].sp == (uint64_t)g[REG_RSP]) {
		OK((uint64_t)g[REG_RSP] != R.ursp,
		   "the way back is written below the program's stack pointer");
		resumed(g);
	}
	last_ip = 0;
	if (g[REG_EFL] & F_AC) { /* POPFQ */
		ac = 1;
		g[REG_EFL] &= ~F_AC;
	}
	if (sig == SIGTRAP) {
		boundary(uc);
		goto out;
	}
	if (sig == SIGILL && smap && cpl == 0 && ip[0] == 0x0F &&
	    ip[1] == 0x01 && ip[2] == 0xCA) { /* clac */
		ac = 0;
		g[REG_RIP] += 3;
		goto next;
	}
	if (sig != SIGSEGV || cpl != 0 || (uint64_t)ip > 0x7fffffffffffULL)
		goto lost;
	if (ip[0] == 0x41 && ip[1] == 0x0F)
		rex = 1;
	if (ip[rex] == 0x0F && (ip[rex + 1] == 0x20 || ip[rex + 1] == 0x22) &&
	    (ip[rex + 2] & 0xF8) == 0xD8) { /* mov cr3 */
		greg_t *r = &g[regno[(ip[rex + 2] & 7) | rex << 3]];

		if (ip[rex + 1] == 0x22) {
			write_cr3((uint64_t)*r);
		} else {
			OK(pti, "CR3 is read although nothing has to be done");
			*r = (greg_t)cr3;
		}
		g[REG_RIP] += rex + 3;
	} else if (ip[rex] == 0x0F &&
		   (ip[rex + 1] == 0x21 || ip[rex + 1] == 0x23) &&
		   (ip[rex + 2] & 0xF8) == 0xF0) { /* mov dr6 */
		greg_t *r = &g[regno[(ip[rex + 2] & 7) | rex << 3]];

		if (ip[rex + 1] == 0x23)
			dr6 = (uint64_t)*r;
		else
			*r = (greg_t)dr6;
		g[REG_RIP] += rex + 3;
	} else if (ip[0] == 0x0F && ip[1] == 0x01 && ip[2] == 0xF8) { /* swapgs */
		OK(!iflag, "SWAPGS with interrupts on");
		t = gs_get();
		gs_set(kgs);
		kgs = t;
		g[REG_RIP] += 3;
	} else if (ip[0] == 0xFA || ip[0] == 0xFB) { /* cli, sti */
		iflag = ip[0] == 0xFB;
		g[REG_RIP] += 1;
	} else if (ip[0] == 0x0F && ip[1] == 0x32) { /* rdmsr */
		OK((uint32_t)g[REG_RCX] == 0xC0000101, "RDMSR of another MSR");
		t = gs_get();
		g[REG_RAX] = (uint32_t)t;
		g[REG_RDX] = t >> 32;
		g[REG_RIP] += 2;
	} else if (ip[0] == 0x0F && ip[1] == 0x30) { /* wrmsr */
		OK((uint32_t)g[REG_RCX] == 0xC0000101, "WRMSR of another MSR");
		gs_set((uint32_t)g[REG_RAX] | (uint64_t)g[REG_RDX] << 32);
		g[REG_RIP] += 2;
	} else if (ip[0] == 0x48 && ip[1] == 0x0F && ip[2] == 0x07) { /* sysret */
		OK(!iflag, "SYSRET with interrupts on");
		t = g[REG_RCX];
		OK((int64_t)(t << 16) >> 16 == (int64_t)t,
		   "SYSRET to an address it cannot take");
		to_user(uc, t, g[REG_R11], g[REG_RSP]);
		return;
	} else if (ip[0] == 0xF4) { /* iretq */
		uint64_t *f = (uint64_t *)g[REG_RSP];

		if ((f[1] & 3) == 3) {
			OK(!iflag, "IRETQ to user mode with interrupts on");
			if (R.bad_iret && !bad_seen) {
				replaced = 1;
				deliver(uc, 13);
				goto next;
			}
			to_user(uc, f[0], f[2], f[3]);
			return;
		}
		OK(f[3] - (uint64_t)ist[1] > sizeof(ist[1]) || f[3] == R.ursp,
		   "IRETQ inside the handler of an NMI lets in the next");
		g[REG_RIP] = f[0];
		g[REG_RSP] = f[3];
		g[REG_EFL] = f[2] & ~(F_IF | F_AC);
		ac = !!(f[2] & F_AC);
		iflag = !!(f[2] & F_IF);
		resumed(g);
		/* back where the event struck; no new one here */
		goto out;
	} else {
		goto lost;
	}
next:
	boundary(uc);
	goto out;
start:
	begin(uc);
out:
	if (in_run && walking) {
		walk_check(g);
		shadow_next(&calls, g);
	}
	last_ip = (uint64_t)g[REG_RIP];
	if (calls.depth < inject_depth)
		inject_depth = 0;
	/* What comes behind the event is traced in the run without one.  Not
	 * traced it goes on to its end all the same if that can be a RET, which
	 * is not seen otherwise. */
	if (injected && !inject_depth)
		walking = 0;
	if (in_run && ((R.inject && !injected) || walking ||
		       (inject_depth && (R.in_nmi || R.ursp))))
		g[REG_EFL] |= F_TF;
	else
		g[REG_EFL] &= ~F_TF;
	return;
lost:
	fail("a fault the entry code should not take");
	stop(uc);
}

static const char *mode = "off";
static void go(const char *name)
{
	runs++;
	/* an ordinary base: with the others only %gs is different */
	walking = R.ugs == (uint64_t)ustack && !R.newgs && (!pti || pcid) &&
		  !R.ursp;
	__asm__ volatile("ud2" ::: "memory", "cc");
	if (err[0]) {
		if (bad_runs++ < 25)
			printf("FAIL %s, %s, GS %llx, event %d: %s\n", name,
			       mode, (unsigned long long)R.ugs, R.inject, err);
	}
	if (copy) {
		fflush(stdout);
		_exit(0);
	}
}

/* The functions of kernel/mm/pti.c, on the places in this program. */
void test_write_jumps(void);
void test_write_nops(void);
void test_write_clacs(void);
void test_nmi_stack(uint64_t start);
static void patch(void)
{
	size_t n = (size_t)(__entry_text_end - __entry_text_start);

	if (((uint64_t)__entry_text_start | n) & 4095)
		abort(); /* .entry.text is on pages of its own */
	if (mprotect(__entry_text_start, n, PROT_READ | PROT_WRITE | PROT_EXEC))
		abort();
	if (pti)
		test_write_jumps();
	if (pti && !pcid)
		test_write_nops();
	if (smap)
		test_write_clacs();
	mprotect(__entry_text_start, n, PROT_READ | PROT_EXEC);
}

/* First the mode; "hide=N" takes region N from the program's page tables, and
 * then something has to go wrong.  With numbers behind: only those of the ways
 * below. */
int main(int argc, char **argv)
{
	static const struct {
		const char *name;
		int ev, vec, how, bad, in_nmi;
	} ways[] = {
		{ "exception", EV_VEC, 0, 0, 0, 0 },
		{ "page fault", EV_VEC, 14, 0, 0, 0 },
		{ "interrupt", EV_VEC, 32, 0, 0, 0 },
		{ "IPI", EV_VEC, 0xFC, 0, 0, 0 },
		{ "NMI", EV_VEC, 2, 0, 0, 0 },
		{ "double fault", EV_VEC, 8, 0, 0, 0 },
		{ "machine check", EV_VEC, 18, 0, 0, 0 },
		{ "debug exception", EV_VEC, 1, 0, 0, 0 },
		{ "system call", EV_SYSCALL, 0, 0, 0, 0 },
		{ "system call, odd address", EV_SYSCALL, 0, 1, 0, 0 },
		{ "signal", EV_SYSCALL, 0, 2, 0, 0 },
		{ "signal, odd address", EV_SYSCALL, 0, 3, 0, 0 },
		{ "sigreturn", EV_SYSCALL, 0, 4, 0, 0 },
		{ "new program", EV_FRESH, 0, 0, 0, 0 },
		{ "fork child", EV_FORK, 0, 0, 0, 0 },
		{ "interrupt, bad return", EV_VEC, 32, 0, 1, 0 },
		{ "exception, bad return", EV_VEC, 0, 0, 1, 0 },
		{ "system call, NMI", EV_SYSCALL, 0, 0, 0, 1 },
	};
	uint64_t gsv[] = { 0, (uint64_t)ustack, (uint64_t)percpu,
			   0x00007fffffffd000ULL };
	static const int inj[] = { 2, 18, 8, 32, 1, 6 };
	stack_t ss = { .ss_sp = altstack, .ss_size = sizeof(altstack) };
	struct sigaction sa = { .sa_sigaction = on_signal,
				.sa_flags = SA_SIGINFO | SA_ONSTACK };

	int places;

	while (argc > 1 && (argv[1][0] < '0' || argv[1][0] > '9')) {
		if (!strncmp(argv[1], "hide=", 5)) {
			hide = atoi(argv[1] + 5);
			if (hide >= REGIONS || regions[hide].hidden)
				return 0; /* no more of them */
			printf("without the %s:\n", regions[hide].name);
		} else {
			mode = argv[1];
			pti = strcmp(mode, "off") != 0;
			pcid = !strcmp(mode, "pcid");
		}
		argv++;
		argc--;
	}
	smap = !pti || pcid;
	places = argc < 2;
	total = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
		     MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (total == MAP_FAILED)
		return 2;
	patch();
	test_nmi_stack((uint64_t)ist[1] + IST_BYTES - 16);
	if (!(getauxval(AT_HWCAP2) & 2)) {
		printf("SKIP: this processor lacks RDGSBASE\n");
		return 77;
	}
	/* A mistake can crash thousands of copies: no crash report of each. */
	prctl(PR_SET_DUMPABLE, 0);
	sigaltstack(&ss, NULL);
	sigaction(SIGSEGV, &sa, NULL);
	sigaction(SIGILL, &sa, NULL);
	sigaction(SIGTRAP, &sa, NULL);
	sigaction(SIGBUS, &sa, NULL);

	for (unsigned w = 0; w < sizeof(ways) / sizeof(ways[0]); w++) {
		int before = bad_runs, first = runs, wanted = argc < 2;

		for (int a = 1; a < argc; a++)
			wanted |= (unsigned)atoi(argv[a]) == w;
		if (!wanted)
			continue;

		for (unsigned v = 0; v < 4; v++) {
			for (int n = 0; n < 2; n++) {
				/* an event of its own stack changes nothing */
				if (n && (ways[w].ev > EV_SYSCALL ||
					  ways[w].vec == 2 ||
					  ways[w].vec == 1 ||
					  ways[w].vec == 8 ||
					  ways[w].vec == 18))
					continue;
				R = (struct run){ .ev = ways[w].ev,
						  .vec = ways[w].vec,
						  .how = ways[w].how,
						  .bad_iret = ways[w].bad,
						  .in_nmi = ways[w].in_nmi,
						  .ugs = gsv[v],
						  .newgs = n ? 0x5000 : 0,
						  .flush = v & 1 };
				go(ways[w].name);
				if (hide >= 0 && bad_runs)
					return 1;
				/* Events everywhere: with an ordinary base, and
				 * with one that equals the kernel's own. */
				if (v != 2 && (v != 1 || n))
					continue;
				for (unsigned i = 0; i < 6; i++) {
					/* a warning: in an NMI's handler */
					if (inj[i] == 6 && ways[w].vec != 2 &&
					    !ways[w].in_nmi)
						continue;
					if (ways[w].in_nmi && inj[i] != 1 &&
					    inj[i] != 6)
						continue;
					/* they share the NMI's code */
					if ((inj[i] == 8 || inj[i] == 18) &&
					    ways[w].vec != 0)
						continue;
					/* the others have shown it with PCID */
					if (pti && !pcid && inj[i] != 1 &&
					    inj[i] != 2 && inj[i] != 6)
						continue;
					/* one kind at a time on its stack */
					if (ways[w].ev == EV_VEC &&
					    ways[w].vec == inj[i] &&
					    inj[i] != 32)
						continue;
					R.inject = inj[i];
					/* the state of the translations makes
					 * no difference to the traces */
					for (R.flush = 0;
					     R.flush <= (pcid && v == 2 &&
							 inj[i] < 6);
					     R.flush++)
						go(ways[w].name);
				}
			}
		}
		printf("%-26s %5d runs, %d failed\n", ways[w].name,
		       runs - first, bad_runs - before);
	}
	/* Number 18: a system call of a program whose stack pointer is some
	 * place of the kernel's.  Until the kernel has loaded its own, and again
	 * right before the return, events that come regardless of everything
	 * find that value and must not take it for theirs. */
	{
		int before = bad_runs, first = runs, wanted = argc < 2;
		void *const at[] = { ist[0], ist[1], ist[2], ist[3],
				     entry_stack, percpu, percpu + 512, kstack };
		const size_t bytes[] = { IST_BYTES, IST_BYTES, IST_BYTES,
					 IST_BYTES, 4096, 4096, 4096,
					 sizeof(kstack) };

		for (int a = 1; a < argc; a++)
			wanted |= atoi(argv[a]) == 18;
		for (int i = 0; i < 8 * 4 * 2 * 4 && wanted; i++) {
			static const int event[] = { 0, 1, 2, 18 };
			uint64_t top = (uint64_t)at[i / 32] + bytes[i / 32];
			/* the number of the processor, and around it */
			uint64_t sp[] = { top - 16, top - 8, top,
					  top - bytes[i / 32] / 2 };

			R = (struct run){ .ev = EV_SYSCALL,
					  .ugs = gsv[1 + (i >> 2 & 1)],
					  .inject = event[i & 3],
					  .ursp = sp[i >> 3 & 3] };
			go("stack pointer in the kernel");
		}
		if (wanted)
			printf("%-26s %5d runs, %d failed\n",
			       "stack pointer in the kernel", runs - first,
			       bad_runs - before);
	}
	/* number 19: where the stack of a system call begins */
	for (int a = 1; a < argc; a++)
		places |= atoi(argv[a]) == 19;
	for (int i = 0; i < 2 && places; i++) {
		int n = 0;

		memset(stack_left, 0, sizeof(stack_left));
		R = (struct run){ .ev = EV_SYSCALL, .ugs = gsv[1] + 8 };
		for (int k = 0; k < 6400; k++)
			go("system call");
		for (int k = 0; k < 64; k++)
			n += stack_left[k] > 40 && stack_left[k] < 180;
		if (n != (stack_mask ? 64 : 0) ||
		    (!stack_mask && stack_left[0] != 6400)) {
			printf("FAIL %d of 64 places on the stack, mask %#llx\n",
			       n, (unsigned long long)stack_mask);
			bad_runs++;
		}
		stack_mask = 0; /* switched off */
	}
	printf("%26s %ld checks, %ld stack traces, %d runs, %d failed\n", "",
	       checks, walks, runs, bad_runs);
	return bad_runs != 0;
}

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
 * instruction with a non-maskable event (NMI, machine check, double fault)
 * delivered exactly there, and with an ordinary interrupt wherever they are
 * enabled.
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
#include <sys/syscall.h>
#include <ucontext.h>
#include <unistd.h>

#define F_IF 0x200ULL
#define F_TF 0x100ULL
#define UCS 0x23
#define KCS 0x08

/* percpu_t, by the offsets the assembly uses */
#define PC_SELF 0
#define PC_KRSP 1
#define PC_URSP 2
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

extern char isr0[], isr2[], isr8[], isr13[], isr14[], isr18[], irq0[];
extern char ipi_vector_0xFC[], syscall_entry[];
extern char user_mode_iret_trampoline[], fork_child_return[];

static uint64_t percpu[512] __attribute__((aligned(4096)));
static uint8_t kstack[65536] __attribute__((aligned(4096)));
static uint8_t ist[3][16384] __attribute__((aligned(4096)));
static uint8_t ustack[4096] __attribute__((aligned(4096)));
static uint8_t altstack[262144] __attribute__((aligned(4096)));

/* the emulated processor */
static int cpl;
static int iflag;
static uint64_t kgs; /* what SWAPGS exchanges with */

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
	int inject; /* vector to deliver ... */
	long at; /* ... after this many instructions */
};
static struct run R;
static ucontext_t home;
static struct _libc_fpstate home_fp;
static greg_t ureg[NGREG];
static long steps;
static int injected, n_inj_seen, bad_seen, handler_seen;
static int in_run;
static char err[256];
static long checks;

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
}
static void body(uint64_t *regs)
{
	in_kernel();
	if ((regs[18] & 3) != 3)
		return;
	handler_seen++;
	smash_xmm();
	OK(kgs == R.ugs || kgs == R.newgs, "the program's GS base is lost");
	if (R.newgs)
		kgs = R.newgs;
	/* handlers let interrupts in for a while */
	__asm__ volatile("sti\n\tnop\n\tnop\n\tcli" ::: "memory");
	in_kernel();
}
void exception_handler(uint64_t *regs)
{
	if (regs[15] == 2 || regs[15] == 8 || regs[15] == 18) {
		if (injected && !n_inj_seen)
			n_inj_seen = 1;
		in_kernel();
		if ((regs[18] & 3) == 3) {
			handler_seen++;
			smash_xmm();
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
	in_kernel();
	handler_seen++;
	OK(n == (uint64_t)ureg[REG_RAX] && a1 == (uint64_t)ureg[REG_RDI] &&
		   a2 == (uint64_t)ureg[REG_RSI] &&
		   a3 == (uint64_t)ureg[REG_RDX] &&
		   a4 == (uint64_t)ureg[REG_R10] &&
		   a5 == (uint64_t)ureg[REG_R8] && a6 == (uint64_t)ureg[REG_R9],
	   "system call arguments");
	OK(kgs == R.ugs, "the program's GS base is lost");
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
	uint64_t fl = (g[REG_EFL] & ~(F_TF | F_IF)) | (iflag ? F_IF : 0);
	int isv = vec == 8 ? 0 : vec == 2 ? 1 : vec == 18 ? 2 : -1;
	char *stub = NULL;

	if (isv >= 0)
		g[REG_RSP] = (greg_t)(ist[isv] + sizeof(ist[isv]) - 16);
	else if (cpl == 3)
		g[REG_RSP] = (greg_t)(kstack + sizeof(kstack));
	else
		g[REG_RSP] = rsp & ~15ULL;
	push(uc, cpl == 3 ? 0x1B : 0x10);
	push(uc, rsp);
	push(uc, fl);
	push(uc, cpl == 3 ? UCS : KCS);
	push(uc, g[REG_RIP]);
	switch (vec) {
	case 0: stub = isr0; break;
	case 2: stub = isr2; break;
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
	if (steps++ != R.at)
		return;
	injected = 1;
	deliver(uc, R.inject);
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
	OK((uint64_t)g[REG_RSP] == (uint64_t)ustack + sizeof(ustack),
	   "user stack");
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
			   g[REG_RDX] == 0xD1,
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
	uint64_t rip = UADDR;

	g[REG_RIP] += 2;
	memcpy(&home.uc_mcontext.gregs, g, sizeof(gregset_t));
	memcpy(&home_fp, uc->uc_mcontext.fpregs, sizeof(home_fp));
	for (unsigned i = 0; i < 15; i++)
		g[all[i]] = 0x1111111111111111ULL * (i + 1);
	for (unsigned i = 0; i < 16; i++)
		uc->uc_mcontext.fpregs->_xmm[i].element[0] = 0x1000 + i;
	g[REG_RSP] = (greg_t)(ustack + sizeof(ustack));
	g[REG_RIP] = (greg_t)rip;
	memcpy(ureg, g, sizeof(ureg));

	memset(percpu, 0, sizeof(percpu));
	percpu[PC_SELF] = (uint64_t)percpu;
	percpu[PC_KRSP] = (uint64_t)kstack + sizeof(kstack);
	for (int i = 0; i < 3; i++)
		*(uint64_t *)(ist[i] + sizeof(ist[i]) - 16) = (uint64_t)percpu;
	steps = injected = n_inj_seen = bad_seen = handler_seen = 0;
	err[0] = 0;
	in_run = 1;
	cpl = 3;
	iflag = 1;
	gs_set(R.ugs);
	kgs = (uint64_t)percpu;

	switch (R.ev) {
	case EV_VEC:
		deliver(uc, R.vec);
		break;
	case EV_SYSCALL:
		g[REG_RCX] = (greg_t)(R.how == 1 ? ODD : rip);
		g[REG_R11] = UFLAGS;
		g[REG_RIP] = (greg_t)syscall_entry;
		cpl = 0;
		iflag = 0;
		break;
	case EV_FRESH:
	case EV_FORK:
		/* a task's first way out: already in the kernel, and entered
		 * with interrupts on */
		cpl = 0;
		iflag = 1;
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

static void on_signal(int sig, siginfo_t *si, void *ctx)
{
	ucontext_t *uc = ctx;
	greg_t *g = uc->uc_mcontext.gregs;
	uint8_t *ip = (uint8_t *)g[REG_RIP];
	uint64_t t;

	(void)si;
	if (!in_run) {
		if (sig == SIGILL)
			goto start;
		signal(sig, SIG_DFL);
		return;
	}
	if (sig == SIGTRAP) {
		boundary(uc);
		goto out;
	}
	if (sig != SIGSEGV || cpl != 0 || (uint64_t)ip > 0x7fffffffffffULL)
		goto lost;
	if (ip[0] == 0x0F && ip[1] == 0x01 && ip[2] == 0xF8) { /* swapgs */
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
				deliver(uc, 13);
				goto next;
			}
			to_user(uc, f[0], f[2], f[3]);
			return;
		}
		g[REG_RIP] = f[0];
		g[REG_RSP] = f[3];
		g[REG_EFL] = f[2] & ~F_IF;
		iflag = !!(f[2] & F_IF);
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
	if (in_run && R.inject && !injected)
		g[REG_EFL] |= F_TF;
	else
		g[REG_EFL] &= ~F_TF;
	return;
lost:
	fail("a fault the entry code should not take");
	stop(uc);
}

static int runs, bad_runs;
static void go(const char *name)
{
	runs++;
	__asm__ volatile("ud2" ::: "memory", "cc");
	if (err[0]) {
		if (bad_runs++ < 25)
			printf("FAIL %s, GS %llx, event %d at %ld: %s\n", name,
			       (unsigned long long)R.ugs, R.inject, R.at, err);
	}
}

/* With numbers as arguments: only those of the ways below. */
int main(int argc, char **argv)
{
	static const struct {
		const char *name;
		int ev, vec, how, bad;
	} ways[] = {
		{ "exception", EV_VEC, 0, 0, 0 },
		{ "page fault", EV_VEC, 14, 0, 0 },
		{ "interrupt", EV_VEC, 32, 0, 0 },
		{ "IPI", EV_VEC, 0xFC, 0, 0 },
		{ "NMI", EV_VEC, 2, 0, 0 },
		{ "double fault", EV_VEC, 8, 0, 0 },
		{ "machine check", EV_VEC, 18, 0, 0 },
		{ "system call", EV_SYSCALL, 0, 0, 0 },
		{ "system call, odd address", EV_SYSCALL, 0, 1, 0 },
		{ "signal", EV_SYSCALL, 0, 2, 0 },
		{ "signal, odd address", EV_SYSCALL, 0, 3, 0 },
		{ "sigreturn", EV_SYSCALL, 0, 4, 0 },
		{ "new program", EV_FRESH, 0, 0, 0 },
		{ "fork child", EV_FORK, 0, 0, 0 },
		{ "interrupt, bad return", EV_VEC, 32, 0, 1 },
		{ "exception, bad return", EV_VEC, 0, 0, 1 },
	};
	uint64_t gsv[] = { 0, (uint64_t)ustack, (uint64_t)percpu,
			   0x00007fffffffd000ULL };
	static const int inj[] = { 2, 18, 8, 32 };
	stack_t ss = { .ss_sp = altstack, .ss_size = sizeof(altstack) };
	struct sigaction sa = { .sa_sigaction = on_signal,
				.sa_flags = SA_SIGINFO | SA_ONSTACK };

	if (!(getauxval(AT_HWCAP2) & 2)) {
		printf("SKIP: this processor lacks RDGSBASE\n");
		return 77;
	}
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
					  ways[w].vec == 8 ||
					  ways[w].vec == 18))
					continue;
				R = (struct run){ .ev = ways[w].ev,
						  .vec = ways[w].vec,
						  .how = ways[w].how,
						  .bad_iret = ways[w].bad,
						  .ugs = gsv[v],
						  .newgs = n ? 0x5000 : 0 };
				go(ways[w].name);
				/* Events everywhere: with an ordinary base, and
				 * with one that equals the kernel's own. */
				if (v != 2 && (v != 1 || n))
					continue;
				for (unsigned i = 0; i < 4; i++) {
					/* one kind at a time on its stack */
					if (ways[w].ev == EV_VEC &&
					    ways[w].vec == inj[i] &&
					    inj[i] != 32)
						continue;
					R.inject = inj[i];
					for (R.at = 0;; R.at++) {
						go(ways[w].name);
						if (!injected ||
						    bad_runs > 200)
							break;
					}
				}
			}
		}
		printf("%-26s %5d runs, %d failed\n", ways[w].name,
		       runs - first, bad_runs - before);
	}
	printf("%26s %ld checks, %d runs, %d failed\n", "", checks, runs,
	       bad_runs);
	return bad_runs != 0;
}

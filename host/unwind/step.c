/*
 * Runs the small kernel of calls.c one instruction at a time.  At each one
 * the stack trace that kernel/ke/unwind.c finds has to be the chain of calls
 * that really happened (host/kentry/shadow.h), with RSP and RBP of every
 * caller.  Then come traces of a sleeping task, printed ones, and walks that
 * start from nonsense: they may find what they like, but must end and must
 * not touch anything outside the stack.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#define _GNU_SOURCE
#include <asm/prctl.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <ucontext.h>
#include <unistd.h>

#include "../kentry/shadow.h"
#include "../ksyms/runimage.h"
#include "ops.h"

#define TF 0x100

static struct unwind_ops ops;
static struct shadow a, b, *now = &a;
static ucontext_t home;
static struct _libc_fpstate home_fp;
static int running;
static long stops, bad, deepest;
static uint8_t *seen; /* code that was stopped at */
static uint64_t percpu[512] __attribute__((aligned(4096)));
static char printed[8192];

static void failed(const char *msg)
{
	if (bad++ < 20)
		printf("FAIL %s\n", msg);
}

static int on(const unsigned char *stack, uint64_t sp)
{
	return sp > (uint64_t)stack && sp <= (uint64_t)stack + STACK_BYTES;
}

static void check(const greg_t *g)
{
	static const int order[] = { REG_R15, REG_R14, REG_R13, REG_R12,
				     REG_R11, REG_R10, REG_R9,  REG_R8,
				     REG_RBP, REG_RDI, REG_RSI, REG_RDX,
				     REG_RCX, REG_RBX, REG_RAX };
	uint64_t ip = (uint64_t)g[REG_RIP], got[140][3], regs[22];
	char msg[240];
	int n, error;

	if (!ops.in_text(ip)) /* in print() */
		return;
	stops++;
	seen[ip - ops.text_start] = 1;
	for (int i = 0; i < 15; i++)
		regs[i] = (uint64_t)g[order[i]];
	regs[17] = ip;
	regs[18] = 8;
	regs[20] = (uint64_t)g[REG_RSP];
	n = ops.walk(regs, got, 140, &error);
	if (!shadow_compare(now, ip, got, n, error, 0, msg, sizeof(msg)))
		failed(msg);
	if (n > deepest)
		deepest = n;
}

static void on_signal(int sig, siginfo_t *si, void *ctx)
{
	ucontext_t *uc = ctx;
	greg_t *g = uc->uc_mcontext.gregs;
	const uint8_t *ip = (const uint8_t *)g[REG_RIP];

	(void)si;
	if (sig == SIGSEGV && ip[0] == 0x0F && ip[1] == 0x32) { /* rdmsr */
		g[REG_RAX] = (uint32_t)(uint64_t)percpu;
		g[REG_RDX] = (greg_t)((uint64_t)percpu >> 32);
		g[REG_RIP] += 2;
		return;
	}
	if (sig == SIGILL && !running) {
		g[REG_RIP] += 2;
		memcpy(home.uc_mcontext.gregs, g, sizeof(gregset_t));
		memcpy(&home_fp, uc->uc_mcontext.fpregs, sizeof(home_fp));
		running = 1;
		g[REG_RSP] = (greg_t)(ops.stack_a + STACK_BYTES - 16);
		*(uint64_t *)g[REG_RSP] = 0;
		g[REG_RIP] = (greg_t)ops.entry;
		g[REG_RBP] = 0;
	} else if (sig == SIGTRAP && running) {
		uint64_t sp = (uint64_t)g[REG_RSP];

		if (!on(now == &a ? ops.stack_a : ops.stack_b, sp)) {
			now->at_call = 0;
			now = now == &a ? &b : &a;
		}
		shadow_step(now, g);
	} else if (sig == SIGSEGV && running && *ip == 0xF4) {
		running = 0;
		memcpy(g, home.uc_mcontext.gregs, sizeof(gregset_t));
		memcpy(uc->uc_mcontext.fpregs, &home_fp, sizeof(home_fp));
		g[REG_EFL] &= ~TF;
		return;
	} else {
		static const char text[] = "FAIL: a fault\n";

		if (write(1, text, sizeof(text) - 1) < 0)
			_exit(3);
		signal(sig, SIG_DFL);
		return;
	}
	check(g);
	shadow_next(now, g);
	g[REG_EFL] |= TF;
}

static void print(const char *text)
{
	strncat(printed, text, sizeof(printed) - strlen(printed) - 1);
}

/* The trace just printed must name these, one after the other. */
static void expect(const char *what, const char *const *names)
{
	char msg[200], *line = strtok(printed, "\n");

	if (!line || strcmp(line, "Call Trace:"))
		failed("a trace without a title");
	line = strtok(NULL, "\n");
	for (; *names; names++, line = strtok(NULL, "\n")) {
		const char *p = line && line[0] == ' ' ? line + 1 : NULL;
		size_t n = strlen(*names);

		if (!p || strncmp(p, *names, n) || p[n] != '+') {
			snprintf(msg, sizeof(msg), "%s: %s instead of %s",
				 what, line ? line : "nothing", *names);
			failed(msg);
			break;
		}
	}
	if (!*names && line)
		failed("more callers than there are");
	printed[0] = 0;
}

static unsigned char *new_stack(void)
{
	/* with nothing around it */
	unsigned char *p = mmap(NULL, STACK_BYTES + 2 * 65536, PROT_NONE,
				MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

	if (p == MAP_FAILED ||
	    mprotect(p + 65536, STACK_BYTES, PROT_READ | PROT_WRITE))
		exit(2);
	return p + 65536;
}

static uint64_t rnd(void)
{
	static uint64_t x = 0x9E3779B97F4A7C15ULL;

	x ^= x << 13;
	x ^= x >> 7;
	x ^= x << 17;
	return x * 0x2545F4914F6CDD1DULL;
}

int main(int argc, char **argv)
{
	static const char *const sleeper[] = { "go_to", "b_waits", "b_works",
					       "task_b_main", NULL };
	static const char *const here[] = { "deepest", "middle", "everything",
					    "thread_main", NULL };
	static unsigned char altstack[1 << 18];
	stack_t ss = { .ss_sp = altstack, .ss_size = sizeof(altstack) };
	struct sigaction sa = { .sa_sigaction = on_signal,
				.sa_flags = SA_SIGINFO | SA_ONSTACK };
	void (*start)(struct unwind_ops *);
	uint64_t got[140][3], regs[22];
	long covered = 0, instructions, frames = 0;
	void *entry;
	int error;

	if (argc != 3)
		return 2;
	setvbuf(stdout, NULL, _IOLBF, 0);
	instructions = atol(argv[2]);
	entry = runimage_load(argv[1]);
	sigaltstack(&ss, NULL);
	sigaction(SIGSEGV, &sa, NULL);
	sigaction(SIGILL, &sa, NULL);
	sigaction(SIGTRAP, &sa, NULL);
	percpu[13] = 0x5AFEC0DE12345600ULL;
	syscall(SYS_arch_prctl, ARCH_SET_GS, percpu);

	ops.stack_a = new_stack();
	ops.stack_b = new_stack();
	ops.print = print;
	*(void **)&start = entry;
	start(&ops);
	seen = calloc(1, ops.text_end - ops.text_start);
	if (!seen)
		return 2;
	/* the second task: started by the return of the task switch */
	shadow_push(&b, 0, (uint64_t)ops.stack_b + STACK_BYTES - 8, 0, 0);
	memcpy(&b.f[0].ip, ops.stack_b + STACK_BYTES - 16, 8);

	__asm__ volatile("ud2" ::: "memory", "cc");
	if (running || !ops.result)
		failed("the code did not come to its end");
	for (uint64_t i = 0; i < ops.text_end - ops.text_start; i++)
		covered += seen[i];
	printf("%ld stops in %ld of %ld instructions, up to %ld callers\n",
	       stops, covered, instructions, deepest);
	if (stops < 3000 || deepest < 10)
		failed("too little was run");

	expect("dump_stack()", here);
	if (ops.saved_n != 4)
		failed("stack_trace_save()");
	ops.sleeping();
	expect("a sleeping task", sleeper);

	/* from nonsense, on a stack full of plausible values */
	for (int round = 0; round < 400; round++) {
		uint64_t *w = (uint64_t *)ops.stack_a;
		uint64_t base = (uint64_t)w;

		for (int i = 0; i < STACK_BYTES / 8; i++)
			switch (rnd() & 3) {
			case 0: w[i] = rnd(); break;
			case 1: w[i] = base + (rnd() % STACK_BYTES & ~7ULL);
				break;
			case 2: w[i] = ops.text_start +
				       rnd() % (ops.text_end -
						ops.text_start);
				break;
			default: w[i] = rnd() & 0x33; break;
			}
		for (int i = 0; i < 2000; i++) {
			for (int k = 0; k < 17; k++)
				regs[k] = rnd() & 1 ?
						  base + rnd() % STACK_BYTES :
						  rnd();
			regs[17] = rnd() & 15 ? ops.text_start +
				rnd() % (ops.text_end - ops.text_start) :
				rnd();
			regs[18] = 8;
			regs[20] = base + rnd() % (STACK_BYTES + 16);
			frames += ops.walk(regs, got, 140, &error);
		}
		for (int i = 0; i < 22; i++)
			regs[i] = w[rnd() % (STACK_BYTES / 8)];
		regs[18] = 8;
		regs[20] = base + (rnd() % STACK_BYTES & ~7ULL);
		printed[0] = 0;
		ops.broken(regs);
		if (strncmp(printed, "Call Trace:\n", 12))
			failed("a trace without a title");
	}
	printf("%d walks from nonsense, %ld frames\n", 400 * 2000, frames);
	printf("%ld failed\n", bad);
	return bad != 0;
}

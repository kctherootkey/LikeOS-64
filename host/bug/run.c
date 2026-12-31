/*
 * Runs the BUG and WARN sites of sites.c.  Their UD2 is a real one: the
 * signal it raises plays the processor's exception, stores the registers the
 * way interrupt.asm does and calls the kernel's handler.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#define _GNU_SOURCE
#include <asm/prctl.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdarg.h>
#include <string.h>
#include <sys/syscall.h>
#include <ucontext.h>

#include "../ksyms/runimage.h"
#include "ops.h"

#define F_TF 0x100ULL
#define F_IF 0x200ULL
#define THREADS 6
#define STACK (1 << 20)

static struct bug_ops ops;
static unsigned char areas[THREADS + 1][16384] __attribute__((aligned(4096)));
static pthread_mutex_t text_lock = PTHREAD_MUTEX_INITIALIZER;
static char text[65536];
static long checks, bad;

static __thread uint64_t gs_base; /* what RDMSR says */
static __thread int iflag = 1; /* interrupts are on */
static __thread int sti_seen, cli_seen;
static __thread int stepping; /* PUSHF shall show iflag */
static __thread int fatal; /* the handler did not take it */
static __thread sigjmp_buf after_bug;

static const int order[] = { REG_R15, REG_R14, REG_R13, REG_R12, REG_R11,
			     REG_R10, REG_R9,  REG_R8,	REG_RBP, REG_RDI,
			     REG_RSI, REG_RDX, REG_RCX, REG_RBX, REG_RAX };

#define OK(c, ...)                                           \
	do {                                                 \
		checks++;                                    \
		if (!(c)) {                                  \
			bad++;                               \
			printf("FAIL line %d: ", __LINE__);  \
			printf(__VA_ARGS__);                 \
			printf("\n---\n%s---\n", text);      \
		}                                            \
	} while (0)

static void print(const char *line)
{
	pthread_mutex_lock(&text_lock);
	strncat(text, line, sizeof(text) - strlen(text) - 1);
	pthread_mutex_unlock(&text_lock);
}

static int count(const char *what)
{
	int n = 0;

	for (const char *p = text; (p = strstr(p, what)); p += strlen(what))
		n++;
	return n;
}

static void on_signal(int sig, siginfo_t *si, void *ctx)
{
	ucontext_t *uc = ctx;
	greg_t *g = uc->uc_mcontext.gregs;
	const uint8_t *ip = (const uint8_t *)g[REG_RIP];
	uint64_t regs[22];

	(void)si;
	if (sig == SIGSEGV && ip[0] == 0x0F && ip[1] == 0x32) { /* rdmsr */
		g[REG_RAX] = (uint32_t)gs_base;
		g[REG_RDX] = (greg_t)(gs_base >> 32);
		g[REG_RIP] += 2;
		return;
	}
	if (sig == SIGSEGV && ip[*ip == 0x41] == 0x0F &&
	    ip[1 + (*ip == 0x41)] == 0x20) { /* mov %crN, %reg */
		static const int low[] = { REG_RAX, REG_RCX, REG_RDX, REG_RBX,
					   REG_RSP, REG_RBP, REG_RSI,
					   REG_RDI };
		int rex = *ip == 0x41, reg = ip[2 + rex] & 7;

		/* 0x...c002 for CR2 */
		g[rex ? REG_R8 + reg : low[reg]] =
			0xc000 + (ip[2 + rex] >> 3 & 7);
		g[REG_RIP] += 3 + rex;
		return;
	}
	if (sig == SIGSEGV && (*ip == 0xFA || *ip == 0xFB)) { /* cli, sti */
		iflag = *ip == 0xFB;
		if (iflag)
			sti_seen++;
		else
			cli_seen++;
		g[REG_RIP]++;
		return;
	}
	if (sig == SIGTRAP && !stepping) {
		g[REG_EFL] &= ~(greg_t)F_TF;
		return;
	}
	if (sig == SIGTRAP) {
		if (*ip == 0x9C) { /* pushf */
			g[REG_RSP] -= 8;
			*(uint64_t *)g[REG_RSP] =
				((uint64_t)g[REG_EFL] & ~(F_IF | F_TF)) |
				(iflag ? F_IF : 0);
			g[REG_RIP]++;
		} else if (*ip == 0x9D) { /* popf */
			g[REG_RSP] += 8;
			g[REG_RIP]++;
		}
		g[REG_EFL] |= F_TF;
		return;
	}
	if (sig != SIGILL) {
		static const char lost[] = "FAIL: a fault\n";

		if (write(1, lost, sizeof(lost) - 1) < 0)
			_exit(3);
		signal(sig, SIG_DFL);
		return;
	}

	for (int i = 0; i < 15; i++)
		regs[i] = (uint64_t)g[order[i]];
	regs[15] = 6;
	regs[16] = 0;
	regs[17] = (uint64_t)g[REG_RIP];
	regs[18] = 8;
	regs[19] = ((uint64_t)g[REG_EFL] & ~(F_IF | F_TF)) |
		   (iflag ? F_IF : 0);
	regs[20] = (uint64_t)g[REG_RSP];
	regs[21] = 0x10;
	int before = iflag;

	iflag = 0; /* the processor turns them off */
	if (!ops.trap(regs)) {
		fatal = regs[17] == (uint64_t)g[REG_RIP] ? 1 : 2;
		iflag = before;
		siglongjmp(after_bug, 1);
	}
	if (iflag)
		print("BROKEN: interrupts on after the report\n");
	iflag = before;
	for (int i = 0; i < 15; i++)
		g[order[i]] = (greg_t)regs[i];
	g[REG_RIP] = (greg_t)regs[17];
	g[REG_RSP] = (greg_t)regs[20];
}

static int run(int which, int arg)
{
	volatile int r = -2;

	pthread_mutex_lock(&text_lock);
	text[0] = 0;
	pthread_mutex_unlock(&text_lock);
	fatal = sti_seen = cli_seen = ops.drawn = 0;
	if (!sigsetjmp(after_bug, 1))
		r = ops.site(which, arg);
	OK(!strstr(text, "BROKEN"), "the interrupt flag");
	OK(ops.counters(areas[0]) == 0, "the counters did not come back");
	OK(!ops.held, "the screen waits for ever");
	return r;
}

/* The same with every PUSHF showing the flag as it is. */
static int run_stepped(int which, int arg)
{
	int r;

	stepping = 1;
	__asm__ volatile("int3");
	r = run(which, arg);
	stepping = 0;
	return r;
}

static int tainted; /* there was a warning */

/* One report, whole and in order: the title with this condition or message,
 * where it is, who, the registers, the calls, and which kernel it is.  It
 * does not say where the kernel is: this one goes on. */
static void report(const char *func, const char *message, const char *cond,
		   const char *who, int line)
{
	char want[200], file[100], source[400];
	const char *p = text, *taint = tainted ? " Tainted: W\n" :
						 " Not tainted\n";
	int at = 0, found = 0, n = 0;
	FILE *f;

	checks++;
	tainted = 1;
	OK(ops.drawn == 1, "drawn %d times for one report", ops.drawn);
	if (count("[ cut here ]") != 1 || count("[ end trace ]") != 1)
		goto wrong;
	p = strstr(p, "------------[ cut here ]------------\n");
	if (!p || p != text)
		goto wrong;
	p = strchr(p, '\n') + 1;
	if (message) {
		if (strncmp(p, message, strlen(message)) ||
		    p[strlen(message)] != '\n')
			goto wrong;
		p = strchr(p, '\n') + 1;
	}
	if (sscanf(p, "WARNING: %99[^:]:%d at ", file, &at) != 2)
		goto wrong;
	/* a site with a message stands in the part for rare cases */
	snprintf(want, sizeof(want), " at %s%s+0x", func,
		 strstr(p, ".cold+") ? ".cold" : "");
	if (!strstr(p, want) || strstr(p, want) > strchr(p, '\n'))
		goto wrong;
	p = strchr(p, '\n');
	if (cond) {
		snprintf(want, sizeof(want), ": %s\n", cond);
		if (strncmp(p + 1 - strlen(want), want, strlen(want)))
			goto wrong;
	}
	p++;
	if (strncmp(p, who, strlen(who)) ||
	    strncmp(p + strlen(who), taint, strlen(taint)))
		goto wrong;
	p = strchr(p, '\n') + 1;
	snprintf(want, sizeof(want), "RIP: 0008:%s%s+0x", func,
		 strstr(p, ".cold+") ? ".cold" : "");
	if (strncmp(p, want, strlen(want)))
		goto wrong;
	p = strchr(p, '\n') + 1;
	if (sscanf(p, "RSP: 0010:%*16x EFLAGS: %*8x\nRAX: %*16x RBX: %*16x "
		      "RCX: %*16x\nRDX: %*x RSI: %*x RDI: %*x\nRBP: %*x R8 : "
		      "%*x R9 : %*x\nR10: %*x R11: %*x R12: %*x\nR13: %*x "
		      "R14: %*x R15: %*x\nCR2: 000000000000c002 CR3: "
		      "000000000000c003 CR4: 000000000000c004\nCall Trace:%n",
		   &n) < 0 || !n)
		goto wrong;
	p += n;
	snprintf(want, sizeof(want), "\n %s%s+0x", func,
		 strstr(p, ".cold+") ? ".cold" : "");
	/* (without a task nobody knows how far the stack reaches here) */
	if (!strstr(p, want) ||
	    (!strstr(who, "no task") && !strstr(p, "\n site+0x")))
		goto wrong;
	n = 0;
	p = strstr(p, "\nBuild ID: ");
	if (!p || sscanf(p, "\nBuild ID: %*40[0-9a-f]\n---[ end trace ]---%n",
			 &n) < 0 || n != 71 || strcmp(p + n, "\n") ||
	    count("Offset") || count("[<"))
		goto wrong;
	/* the line of the source is one with a check in it */
	f = fopen(file, "r");
	for (int n = 1; f && fgets(source, sizeof(source), f); n++)
		if (n == at)
			found = strstr(source, "WARN") != NULL ||
				strstr(source, "might") != NULL;
	if (f)
		fclose(f);
	if (!found && strcmp(file, "by-hand") &&
	    !strstr(file, "bug.h"))
		goto wrong;
	return;
wrong:
	bad++;
	printf("FAIL line %d: the report of %s, wanted %s %s\n---\n%s---\n",
	       line, func, message ? message : "", cond ? cond : "", text);
}
#define REPORT(func, message, cond) \
	report(func, message, cond, "CPU: 0 PID: 40 Comm: tester", __LINE__)
#define SILENT() OK(!text[0], "something was printed")

/* ---- once, on several processors at the same time ---- */
static pthread_barrier_t start;
static int thread_site;
static void *thread(void *arg)
{
	static unsigned char alt[THREADS + 1][65536];
	int cpu = (int)(intptr_t)arg;
	stack_t ss = { .ss_sp = alt[cpu], .ss_size = sizeof(alt[0]) };
	intptr_t wrong = 0;

	sigaltstack(&ss, NULL);
	ops.cpu_init(areas[cpu], cpu, NULL, 0);
	gs_base = (uint64_t)areas[cpu];
	syscall(SYS_arch_prctl, ARCH_SET_GS, gs_base);
	pthread_barrier_wait(&start);
	for (int i = 0; i < 2000; i++)
		wrong += ops.site(thread_site, 6) != 1;
	wrong += ops.counters(areas[cpu]) != 0;
	return (void *)wrong;
}
static void in_threads(int which)
{
	pthread_t t[THREADS];
	void *r;

	text[0] = 0;
	thread_site = which;
	pthread_barrier_init(&start, NULL, THREADS);
	for (int i = 0; i < THREADS; i++)
		pthread_create(&t[i], NULL, thread, (void *)(intptr_t)(i + 1));
	for (int i = 0; i < THREADS; i++) {
		pthread_join(t[i], &r);
		OK(!r, "wrong values in a thread");
	}
	pthread_barrier_destroy(&start);
}

static void registers(uint64_t flags)
{
	for (int i = 0; i < 15; i++)
		ops.regs_in[i] = 0x0101010101010101ULL * (uint64_t)(i + 1) ^
				 flags;
	ops.regs_in[15] = flags;
	memset(ops.regs_out, 0, 16 * 8);
	OK(run(T_REGISTERS, 0) == 1, "did not come back");
	for (int i = 0; i < 15; i++)
		OK(ops.regs_out[i] == ops.regs_in[i], "register %d changed",
		   i);
	OK((ops.regs_out[15] & 0xCD5) == (flags & 0xCD5), "flags changed");
	REPORT("registers", NULL, NULL);
}

/* ---- too many of them ---- */
static void rate(int which, const char *cond, const char *message)
{
	int full = 0;

	usleep(1100000);
	ops.tsc_hz = 1000000000;
	for (int i = 0; i < 40; i++) {
		int lines = 0;

		OK(run(which, 6) == 1, "value");
		OK(count("WARNING: ") == 1 && (!cond || count(cond) == 1) &&
			   (!message || count(message) == 1) &&
			   ops.drawn == 1,
		   "a warning without its line");
		for (const char *p = text; (p = strchr(p, '\n')); p++)
			lines++;
		if (count("cut here"))
			full++;
		else
			OK(lines == 1 + !!message, "%d lines", lines);
		OK(count("cut here") == count("end trace"), "half of one");
	}
	/* (it takes less than a second, but one can begin in between) */
	OK(full >= 5 && full <= 10, "%d full reports in a second", full);
	usleep(1100000);
	run(which, 6);
	OK(count("cut here") == 1 && count("end trace") == 1,
	   "no report in the next second");
	ops.tsc_hz = 1000;
}

static int debug;
static void *tests(void *stack)
{
	static unsigned char alt[1 << 17];
	stack_t ss = { .ss_sp = alt, .ss_size = sizeof(alt) };

	sigaltstack(&ss, NULL);
	gs_base = (uint64_t)areas[0];
	syscall(SYS_arch_prctl, ARCH_SET_GS, gs_base);
	ops.cpu_init(areas[0], 0, stack, STACK);

	/* what each prints, and its value */
	OK(run(T_WARN_ON, 5) == 0, "value");
	SILENT();
	OK(run(T_WARN_ON, 6) == 1, "value");
	REPORT("warn_on", NULL, "x > 5");
	OK(sti_seen == 1 && cli_seen >= 1, "interrupts stay off in a report");
	OK(run(T_WARN_ON, 6) == 1, "value");
	REPORT("warn_on", NULL, "x > 5");
	OK(run(T_WARN, 5) == 0, "value");
	SILENT();
	OK(run(T_WARN, 6) == 1, "value");
	REPORT("warn_format", "x is 6, not five, at 0x12345678f", NULL);
	OK(run(T_WARN_NEWLINE, 6) == 1, "value");
	REPORT("warn_newline", "with its own newline 6", NULL);
	OK(run(T_WARN_TAINT, 6) == 1, "value");
	REPORT("warn_taint", "tainted 6", NULL);
	OK(run(T_WARN_TAINT, 7) == 2 && count("cut here") == 2, "value");
	OK(run(T_WARN_TAINT, 7) == 2 && count("cut here") == 1, "once");
	OK(run(T_VALUES, 0) == 16, "values %d", run(T_VALUES, 0));
	OK(run(T_VALUES, 6) == 31, "values %d", run(T_VALUES, 6));
	OK(run(T_REFCOUNT, 1) == 2, "refcount");
	SILENT();
	OK(run(T_REFCOUNT, 0) == 1, "refcount");
	REPORT("refcounts",
	       "refcount_inc on zero/negative counter (use-after-free?)",
	       NULL);

	rate(T_WARN_ON, ": x > 5\n", NULL);
	rate(T_WARN, NULL, "x is 6, not five");

	/* no more than ten, with a word about it */
	{
		int n = 0;

		for (int i = 0; i < 30; i++) {
			OK(run(T_WARN_RATELIMIT, 6) == 1, "value");
			n += count("limited 6");
			OK(count("the last one") == (i == 9), "the word");
		}
		OK(n == 10, "%d reports of a limited warning", n);
	}

	/* once, whoever comes first */
	in_threads(T_WARN_ON_ONCE);
	OK(count("cut here") == 1 && count("x > 5") == 1, "WARN_ON_ONCE");
	OK(run(T_WARN_ON_ONCE, 6) == 1, "value");
	SILENT();
	OK(run(T_WARN_ON_ONCE, 5) == 0, "value");
	in_threads(T_WARN_ONCE);
	OK(count("cut here") == 1 && count("only once: 6") == 1, "WARN_ONCE");
	OK(run(T_WARN_ONCE, 6) == 1, "value");
	SILENT();

	/* every register and flag as before */
	registers(0x2);
	registers(0x2 | 0x1 | 0x40 | 0x800);
	registers(0x2 | 0x4 | 0x10 | 0x80 | 0x400);

	/* the end of the machine */
	OK(run(T_BUG, 0) == 1, "BUG not reached");
	SILENT();
	OK(run(T_BUG, 1) == -2 && fatal == 1, "BUG went on");
	OK(count("kernel BUG at host/bug/sites.c:") == 1 &&
		   count("in bug+0x") == 1 && count("cut here") == 1,
	   "BUG");
	OK(run(T_BUG_ON, 6) == 1, "BUG_ON of something false");
	SILENT();
	OK(run(T_BUG_ON, 7) == -2 && fatal == 1, "BUG_ON went on");
	OK(count("kernel BUG at host/bug/sites.c:") == 1 &&
		   count(": x == 7\n") == 1,
	   "BUG_ON");
	OK(run(T_STRAY, 0) == -2 && fatal == 1, "an instruction of nobody's");
	SILENT();

	/* a warning inside the report of a warning, and no further */
	OK(run(T_NESTED, 1) == 1, "nested");
	OK(count("WARNING:") >= 2 && count("WARNING:") < 200 &&
		   count(": nested\n") >= 1 && count(": x\n") == 1,
	   "nested");
	OK(run(T_WARN_ON, 6) == 1, "after a nested one");
	REPORT("warn_on", NULL, "x > 5");

	/* with interrupts off, in an interrupt, in an NMI */
	iflag = 0;
	OK(run(T_WARN_ON, 6) == 1 && !sti_seen, "interrupts were let in");
	REPORT("warn_on", NULL, "x > 5");
	iflag = 1;
	OK(run(T_IN_IRQ, 6) == 1, "in an interrupt");
	REPORT("warn_on", NULL, "x > 5");
	OK(run(T_IN_NMI, 6) == 1 && !sti_seen, "in an NMI");
	REPORT("warn_on", NULL, "x > 5");

	/* before there is a per-CPU area: nothing may be read through GS but
	 * the canary, which is mapped then */
	gs_base = 0;
	OK(run(T_WARN_ON, 6) == 1 && !sti_seen, "early");
	report("warn_on", NULL, "x > 5", "CPU: 0, no task,", __LINE__);
	OK(run(T_BUG_ON, 7) == -2, "early");
	OK(count("kernel BUG at") == 1, "early");
	gs_base = (uint64_t)areas[0];

	/* the context: atomic, interrupt, hardirq, nmi, task, preemptible,
	 * interrupts off */
	OK(run(T_CONTEXT, 0) == 0x30, "task: %#x", run(T_CONTEXT, 0));
	OK(run(T_CONTEXT, 1) == 0x11, "gate: %#x", run(T_CONTEXT, 1));
	OK(run(T_IN_IRQ, 9) == 0x07, "interrupt: %#x", run(T_IN_IRQ, 9));
	OK(run(T_IN_NMI, 9) == 0x0b, "NMI: %#x", run(T_IN_NMI, 9));
	iflag = 0;
	OK(run_stepped(T_CONTEXT, 0) == 0x50, "interrupts off: %#x",
	   run_stepped(T_CONTEXT, 0));
	iflag = 1;
	OK(run_stepped(T_CONTEXT, 0) == 0x30, "interrupts on");

	/* might_sleep() and the others; nothing before interrupts were on */
	iflag = 0;
	*ops.armed = 0;
	OK(run_stepped(T_MIGHT_SLEEP, 0) == 1, "might_sleep");
	SILENT();
	*ops.armed = 1;
	OK(run_stepped(T_MIGHT_SLEEP, 0) == 1, "might_sleep");
	OK(count("BUG: sleeping function called from invalid context at "
		 "host/bug/sites.c:") == 1 &&
		   count("interrupts off, pid: 40, name: tester") == 1 &&
		   count("Call Trace:") == 1 && count("\n sleeps") == 1,
	   "might_sleep");
	OK(run_stepped(T_MIGHT_SLEEP_IF, 5) == 1, "might_sleep_if");
	SILENT();
	OK(run_stepped(T_MIGHT_SLEEP_IF, 6) == 1, "might_sleep_if");
	OK(count("invalid context") == 1, "might_sleep_if");
	OK(run_stepped(T_CANT_SLEEP, 0) == 1, "cant_sleep");
	SILENT();
	iflag = 1;
	OK(run(T_MIGHT_SLEEP, 0) == 1, "might_sleep");
	SILENT();
	OK(run(T_CANT_SLEEP, 0) == 1, "cant_sleep");
	OK(count("assuming atomic context") == 1, "cant_sleep");

	/* these are looked at in a build with DEBUG=1 */
	OK(run(T_NON_BLOCK, 0) == 1, "non_block_start");
	OK(count("invalid context") == debug, "non_block_start");
	OK(run(T_SPIN_SLEEP, 0) == 1, "with a spinlock");
	OK(count("invalid context") == debug, "with a spinlock");
	OK(run(T_HELD, 0) == 1, "held");
	SILENT();
	OK(run(T_NOT_HELD, 0) == 1, "not held");
	OK(count("&lock is not held") == debug, "not held");
	OK(run(T_OTHERS_LOCK, 0) == 1, "somebody else's");
	OK(count("&lock is not held") == debug, "somebody else's");

	/* ten of these reports at most */
	{
		int n = 0;

		for (int i = 0; i < 20; i++) {
			run(T_CANT_SLEEP, 0);
			n += count("assuming atomic");
		}
		OK(n < 10, "%d reports", n);
	}

	return NULL;
}

int main(int argc, char **argv)
{
	static unsigned char stack[STACK] __attribute__((aligned(4096)));
	struct sigaction sa = { .sa_sigaction = on_signal,
				.sa_flags = SA_SIGINFO | SA_ONSTACK |
					    SA_NODEFER };
	void (*entry)(struct bug_ops *);
	pthread_attr_t attr;
	pthread_t t;

	if (argc < 2)
		return 2;
	debug = argc > 2;
	setvbuf(stdout, NULL, _IOLBF, 0);
	*(void **)&entry = runimage_load(argv[1]);
	sigaction(SIGSEGV, &sa, NULL);
	sigaction(SIGILL, &sa, NULL);
	sigaction(SIGTRAP, &sa, NULL);
	ops.print = print;
	ops.tsc_hz = 1000; /* each warning is in a second of its own */
	entry(&ops);
	/* on a stack whose bounds the kernel can be told */
	pthread_attr_init(&attr);
	pthread_attr_setstack(&attr, stack, STACK);
	if (pthread_create(&t, &attr, tests, stack))
		return 2;
	pthread_join(t, NULL);

	printf("%s%ld checks, %ld failed\n", debug ? "DEBUG=1: " : "", checks,
	       bad);
	return bad != 0;
}

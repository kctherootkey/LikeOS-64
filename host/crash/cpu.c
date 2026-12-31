/*
 * Crashes the real kernel, as an ordinary program.
 *
 * The finished kernel file is loaded at a random address below 2 GB and moved
 * there by the boot loader's own code.  Its memory is a file that is mapped
 * twice: at the image's address, and as the direct map; world.c fills it with
 * page tables, tasks and processes.  What a program may not do -- CLI, RDMSR,
 * MOV CR3, IRETQ ... -- traps, and the signal handler here plays the
 * processor.  Real faults are delivered the way the processor does it: a
 * frame on the right stack, then the kernel's own entry code.  So everything
 * from the entry of an exception to the last character of the report is the
 * code that is on the image.
 *
 * Only what is behind the report is replaced: the screen, the serial line,
 * the terminal and the interrupt controller.
 *
 *   crash KERNEL SYMBOLS PATCHES OUT SEED SCENARIO [PATH=FILE...]
 *
 * SYMBOLS is nm's output for KERNEL, PATCHES the addresses of its PUSHF and
 * POPF, which do not trap.  OUT/log, OUT/tty and OUT/truth are written: the
 * kernel log, the terminal, and what check.py compares with.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#define _GNU_SOURCE
#include <asm/prctl.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#include "world.h"

#define LINKED 0xFFFFFFFF80000000ULL
#define F_IF 0x200ULL
#define F_TF 0x100ULL

/* loader.c */
void image_load(const char *path, unsigned char *to, uint64_t base,
		    uint64_t *bytes);
uint64_t image_size(const char *path);

/* ---- the emulated processors ---- */
enum why { NOTHING, RETURNED, HALTED, TO_USER, EXITED };
static const char *const why_names[] = { "nothing", "returned", "halted",
					 "to-user", "exited" };
struct vcpu {
	int id;
	int cpl;
	int iflag;
	uint64_t gs, hidden_gs;
	uint64_t cr2, cr3;
	uint64_t ret_sp; /* here the first function returns to 0 */
	uint64_t result; /* what it returned */
	volatile int pending_ipi, pending_nmi, in_nmi;
	volatile int running;
	pthread_t thread;
	int exceptions;
	uint64_t last_rip; /* of the last exception */
	sigjmp_buf out;
	/* what the next UD2 of start() begins */
	int start; /* 1 a call, 2 an exception from user mode */
	uint64_t regs[NGREG];
	int vec;
	uint64_t err;
};
static struct vcpu cpus[CPUS];
static __thread struct vcpu *me;
static uint64_t early_gs[512] __attribute__((aligned(4096)));

uint64_t slide;
static uint64_t image, image_bytes;
static const char *out_dir;
static FILE *truth;
static uint64_t seed;

void die(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	fprintf(stderr, "BROKEN: ");
	vfprintf(stderr, fmt, ap);
	fprintf(stderr, "\n");
	va_end(ap);
	_exit(3);
}

static uint64_t rnd(void)
{
	uint64_t z = (seed += 0x9E3779B97F4A7C15ULL);

	z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
	z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
	return z ^ (z >> 31);
}

unsigned char *slurp(const char *path, uint64_t *size)
{
	FILE *f = fopen(path, "rb");
	struct stat st;
	unsigned char *p;

	if (!f || fstat(fileno(f), &st))
		die("cannot open %s", path);
	*size = (uint64_t)st.st_size;
	p = malloc(*size + 1);
	if (fread(p, 1, *size, f) != *size)
		die("cannot read %s", path);
	p[*size] = 0;
	fclose(f);
	return p;
}

/* ---- symbols ---- */
static struct symbol {
	uint64_t at;
	const char *name;
	char type;
} *symbols;
static unsigned int n_symbols;

static void read_symbols(const char *path)
{
	uint64_t size;
	char *p = (char *)slurp(path, &size), *line;
	unsigned int room = 0;

	while ((line = strsep(&p, "\n"))) {
		if (strlen(line) < 20)
			continue;
		if (n_symbols == room) {
			room = room ? 2 * room : 65536;
			symbols = realloc(symbols, room * sizeof(*symbols));
		}
		symbols[n_symbols].at = strtoull(line, NULL, 16);
		symbols[n_symbols].type = line[17];
		symbols[n_symbols++].name = line + 19;
	}
}

static uint64_t find_symbol(const char *name)
{
	size_t n = strlen(name);

	for (unsigned int i = 0; i < n_symbols; i++)
		if (!strcmp(symbols[i].name, name))
			return symbols[i].at + slide;
	/* a copy the compiler made of it */
	for (unsigned int i = 0; i < n_symbols; i++)
		if (!strncmp(symbols[i].name, name, n) &&
		    symbols[i].name[n] == '.' &&
		    !strstr(symbols[i].name, ".cold"))
			return symbols[i].at + slide;
	return 0;
}

uint64_t sym(const char *name)
{
	uint64_t at = find_symbol(name);

	if (!at)
		die("the kernel has no %s", name);
	return at;
}

/* ---- what is replaced ---- */
#define HOOK __attribute__((force_align_arg_pointer))

static char tty_text[1 << 20];
static size_t tty_len;
static void (*on_print)(int n);
static int prints;

/* The end of each kprintf(), with the console's lock held. */
HOOK static int h_flush(void)
{
	int n = __atomic_fetch_add(&prints, 1, __ATOMIC_RELAXED);

	if (on_print)
		on_print(n);
	return 0;
}
HOOK static long h_tty_write(void *tty, const char *buf, long n)
{
	(void)tty;
	if (tty_len + (size_t)n < sizeof(tty_text))
		memcpy(tty_text + tty_len, buf, (size_t)n);
	tty_len += (size_t)n;
	return n;
}
HOOK static int h_nothing(void)
{
	return 0;
}
static void leave(enum why why)
{
	me->running = 0;
	siglongjmp(me->out, why);
}
HOOK static void h_exit(void)
{
	leave(EXITED);
}
static void kick(struct vcpu *v)
{
	if (v->running && v != me)
		pthread_kill(v->thread, SIGUSR1);
}
static int ipis, nmis;
HOOK static void h_ipi_others(uint32_t vector)
{
	ipis++;
	for (int i = 0; i < CPUS; i++)
		if (&cpus[i] != me) {
			cpus[i].pending_ipi = (int)vector;
			kick(&cpus[i]);
		}
}
HOOK static void h_nmi(uint32_t apic_id)
{
	nmis++;
	cpus[apic_id / 2].pending_nmi = 1;
	kick(&cpus[apic_id / 2]);
}
static void *kicker(void *arg)
{
	(void)arg;
	for (;;) {
		usleep(1000);
		for (int i = 0; i < CPUS; i++)
			if (cpus[i].pending_ipi || cpus[i].pending_nmi)
				kick(&cpus[i]);
	}
	return NULL;
}

static void patch_at(unsigned char *p, void *with)
{
	p[0] = 0xFF; /* jmp *0(%rip) */
	p[1] = 0x25;
	memset(p + 2, 0, 4);
	memcpy(p + 6, &with, 8);
}
static void patch(const char *name, void *with)
{
	patch_at((void *)sym(name), with);
}

/* ---- the processor ---- */
static void gs_load(uint64_t v)
{
	me->gs = v;
	/* low memory is mapped as long as there is no per-CPU area */
	syscall(SYS_arch_prctl, ARCH_SET_GS, v ? v : (uint64_t)early_gs);
}

static int kernel_page(uint64_t va)
{
	uint64_t *e = page_entry(kernel_root, va);

	return e && (*e & P_PRESENT);
}

static uint64_t ist_top(int cpu, int which)
{
	/* the third page of three each; the last 16 bytes are taken */
	return entry_of[cpu] + (uint64_t)(4 + 3 * which) * 4096 - 16;
}

static void deliver(greg_t *g, int vec, uint64_t err, const char *stub)
{
	int has_err = vec == 8 || (vec >= 10 && vec <= 14) || vec == 17;
	int ist = vec == 8 ? 1 : vec == 2 ? 2 : vec == 18 ? 3 :
		  vec == 1 ? 4 : 0;
	uint64_t sp = (uint64_t)g[REG_RSP], top, *p;
	char name[32];

	if (ist)
		top = ist_top(me->id, ist);
	else if (me->cpl)
		top = kstack_of[me->id] + STACK_BYTES;
	else
		top = sp;
	top &= ~15ULL;
	if (!kernel_page(top - 48) || !kernel_page(top - 1)) {
		if (vec == 8)
			die("triple fault at %llx",
			    (unsigned long long)g[REG_RIP]);
		me->last_rip = (uint64_t)g[REG_RIP];
		deliver(g, 8, 0, NULL);
		return;
	}
	if (vec < 32 && vec != 2) {
		me->exceptions++;
		if (vec != 8)
			me->last_rip = (uint64_t)g[REG_RIP];
	}
	p = (uint64_t *)top;
	*--p = me->cpl ? 0x1B : 0x10;
	*--p = sp;
	*--p = ((uint64_t)g[REG_EFL] & ~(F_IF | F_TF)) |
	       (me->iflag ? F_IF : 0);
	*--p = me->cpl ? 0x23 : 0x08;
	*--p = (uint64_t)g[REG_RIP];
	if (has_err)
		*--p = err;
	if (!stub) {
		snprintf(name, sizeof(name), "isr%d", vec);
		stub = name;
	}
	g[REG_RSP] = (greg_t)p;
	g[REG_RIP] = (greg_t)sym(stub);
	me->iflag = 0;
	me->cpl = 0;
	if (vec == 2)
		me->in_nmi = 1;
}

static const int by_number[16] = { REG_RAX, REG_RCX, REG_RDX, REG_RBX,
				   REG_RSP, REG_RBP, REG_RSI, REG_RDI,
				   REG_R8,  REG_R9,  REG_R10, REG_R11,
				   REG_R12, REG_R13, REG_R14, REG_R15 };

/* An address of the kernel's half, where a program has no memory, and where
 * what the kernel shall read there is. */
static uint64_t far_page, far_seen;
static int from_far(greg_t *g)
{
	int n = 0;

	if (!far_page || (uint64_t)g[REG_CR2] - far_page >= 4096)
		return 0;
	for (int i = 0; i < 16; i++)
		if ((uint64_t)g[by_number[i]] - far_page <= 4096) {
			g[by_number[i]] += (greg_t)(far_seen - far_page);
			n++;
		}
	return n;
}

static int in_image(uint64_t ip)
{
	return ip >= image && ip < image + image_bytes;
}

/* What waits for this processor, if it can be interrupted. */
static void interrupts(greg_t *g)
{
	char name[32];

	if (me->cpl || !in_image((uint64_t)g[REG_RIP]))
		return;
	if (me->pending_nmi && !me->in_nmi) {
		me->pending_nmi = 0;
		deliver(g, 2, 0, NULL);
	} else if (me->pending_ipi && me->iflag) {
		snprintf(name, sizeof(name), "ipi_vector_0x%02X",
			 (unsigned)me->pending_ipi);
		me->pending_ipi = 0;
		deliver(g, 256, 0, name);
	}
}

static void iretq(greg_t *g)
{
	uint64_t *p = (uint64_t *)g[REG_RSP];

	if (me->in_nmi)
		me->in_nmi = 0;
	g[REG_RIP] = (greg_t)p[0];
	me->cpl = p[1] & 3;
	me->iflag = (p[2] & F_IF) != 0;
	g[REG_EFL] = (greg_t)((p[2] & 0xCD5) | F_IF | 2);
	g[REG_RSP] = (greg_t)p[3];
	if (me->cpl)
		leave(TO_USER);
}

static void hlt(greg_t *g)
{
	if (!me->iflag) {
		if (me->pending_nmi && !me->in_nmi) {
			interrupts(g);
			return;
		}
		leave(HALTED);
	}
	g[REG_RIP]++;
	usleep(100);
}

/* 1: it was one of the instructions only a kernel may use. */
static int privileged(greg_t *g)
{
	const uint8_t *p = (const uint8_t *)g[REG_RIP];
	uint32_t msr = (uint32_t)g[REG_RCX];
	uint64_t v;
	int rex = 0, n = 0;

	if (!in_image((uint64_t)p))
		return 0;
	switch (p[0]) {
	case 0xFA:
	case 0xFB:
		me->iflag = p[0] == 0xFB;
		g[REG_RIP]++;
		interrupts(g);
		return 1;
	case 0xF4:
		hlt(g);
		return 1;
	case 0xEC:
	case 0xED: /* a serial line that is always ready */
		g[REG_RAX] = (g[REG_RAX] & ~0xFFLL) | 0x60;
		/* fall through */
	case 0xEE:
	case 0xEF:
		g[REG_RIP]++;
		return 1;
	case 0xE4:
		g[REG_RAX] = (g[REG_RAX] & ~0xFFLL) | 0x60;
		/* fall through */
	case 0xE6:
		g[REG_RIP] += 2;
		return 1;
	}
	if ((p[0] & 0xF0) == 0x40)
		rex = p[n++];
	if (p[n] == 0xCF) {
		iretq(g);
		return 1;
	}
	if (p[n] != 0x0F)
		return 0;
	n++;
	if (p[n] == 0x01 && p[n + 1] == 0xF8) { /* swapgs */
		v = me->hidden_gs;
		me->hidden_gs = me->gs;
		gs_load(v);
		n += 2;
	} else if (p[n] == 0x01 && (p[n + 1] == 0xCA || p[n + 1] == 0xCB)) {
		n += 2;
	} else if (p[n] == 0x32) {
		v = msr == 0xC0000101 ? me->gs :
		    msr == 0xC0000102 ? me->hidden_gs :
					0;
		g[REG_RAX] = (uint32_t)v;
		g[REG_RDX] = (greg_t)(v >> 32);
		n++;
	} else if (p[n] == 0x30) {
		v = (uint64_t)(uint32_t)g[REG_RDX] << 32 |
		    (uint32_t)g[REG_RAX];
		if (msr == 0xC0000101)
			gs_load(v);
		else if (msr == 0xC0000102)
			me->hidden_gs = v;
		n++;
	} else if (p[n] >= 0x20 && p[n] <= 0x23) {
		int cr = p[n + 1] >> 3 & 7;
		greg_t *r = &g[by_number[(p[n + 1] & 7) | (rex & 1) << 3]];

		if (p[n] == 0x20)
			*r = (greg_t)(cr == 2 ? me->cr2 :
				      cr == 3 ? me->cr3 :
				      cr == 4 ? 0x3006F0ULL :
						0);
		else if (p[n] == 0x21)
			*r = 0;
		else if (p[n] == 0x22 && cr == 3)
			me->cr3 = (uint64_t)*r;
		n += 2;
	} else {
		return 0;
	}
	g[REG_RIP] += n;
	return 1;
}

static uint8_t *patched; /* the byte that was there, for each of the image */

static void on_signal(int sig, siginfo_t *si, void *ctx)
{
	greg_t *g = ((ucontext_t *)ctx)->uc_mcontext.gregs;
	uint64_t ip = (uint64_t)g[REG_RIP];

	(void)si;
	if (sig == SIGUSR1) {
		if (me && me->running)
			interrupts(g);
		return;
	}
	if (sig == SIGILL && me && me->start) {
		int kind = me->start;

		me->start = 0;
		memcpy(g, me->regs, 17 * sizeof(*g)); /* R8 ... RIP */
		g[REG_EFL] = (greg_t)(F_IF | 2);
		me->running = 1;
		if (kind == 2)
			deliver(g, me->vec, me->err, NULL);
		return;
	}
	if (!me || !me->running)
		die("signal %d in the test itself at %llx (%llx)", sig,
		    (unsigned long long)ip,
		    (unsigned long long)g[REG_CR2]);
	if (sig == SIGTRAP && in_image(ip - 1) && patched[ip - 1 - image]) {
		uint64_t *sp = (uint64_t *)g[REG_RSP];

		if (patched[ip - 1 - image] == 0x9C) {
			*--sp = ((uint64_t)g[REG_EFL] & ~(F_IF | F_TF)) |
				(me->iflag ? F_IF : 0);
		} else {
			me->iflag = (*sp & F_IF) != 0;
			g[REG_EFL] = (greg_t)((*sp++ & 0xCD5) | F_IF | 2);
		}
		g[REG_RSP] = (greg_t)sp;
		interrupts(g);
		return;
	}
	if (sig == SIGSEGV && !ip && (uint64_t)g[REG_RSP] == me->ret_sp) {
		me->result = (uint64_t)g[REG_RAX];
		leave(RETURNED);
	}
	if (sig == SIGSEGV && g[REG_TRAPNO] == 13 && privileged(g))
		return;
	if (sig == SIGILL && privileged(g))
		return;
	/* the test's own code, below the kernel's */
	if (ip >= 0x400000 && ip < 0x1000000)
		die("fault in the test at %llx (%llx)", (unsigned long long)ip,
		    (unsigned long long)g[REG_CR2]);
	if (sig == SIGSEGV && g[REG_TRAPNO] == 14 && from_far(g))
		return;
	if (sig == SIGSEGV && g[REG_TRAPNO] == 14) {
		me->cr2 = (uint64_t)g[REG_CR2];
		deliver(g, 14, (uint64_t)g[REG_ERR] & ~4ULL, NULL);
	} else {
		deliver(g, (int)g[REG_TRAPNO], 0, NULL);
	}
	if (me->exceptions > 50)
		die("faults without an end");
}

static void __attribute__((noinline)) begin(void)
{
	__asm__ volatile("ud2" ::: "memory");
}

static enum why start(int kind)
{
	int why = sigsetjmp(me->out, 1);

	if (why)
		return (enum why)why;
	me->start = kind;
	begin();
	die("the kernel came back in a way it cannot");
}

/* Calls a function of the kernel on the task's stack. */
static uint64_t call_sp; /* how much of the stack is used up, or 0 */
static uint64_t call_bp;
static enum why call(uint64_t function, uint64_t a, uint64_t b, uint64_t c)
{
	uint64_t top = kstack_of[me->id] + STACK_BYTES - 64;

	if (call_sp)
		top = kstack_of[me->id] + call_sp;
	*(uint64_t *)top = 0;
	if (!call_sp)
		*(uint64_t *)(top - 8) = 0;
	memset(me->regs, 0, sizeof(me->regs));
	me->regs[REG_RIP] = function;
	me->regs[REG_RSP] = top - 8 * !call_sp;
	me->ret_sp = me->regs[REG_RSP] + 8;
	me->regs[REG_RDI] = a;
	me->regs[REG_RSI] = b;
	me->regs[REG_RDX] = c;
	me->regs[REG_RBP] = call_bp;
	me->cpl = 0;
	return start(1);
}

/* The same as a kernel thread's function, called by its real beginning. */
static enum why run_thread(uint64_t function, uint64_t arg)
{
	task_entry(me->id, function, arg);
	return call(sym("task_trampoline"), 0, 0, 0);
}

static void cpu_begin(int id)
{
	static unsigned char alt[CPUS][1 << 18] __attribute__((aligned(16)));
	stack_t ss = { .ss_sp = alt[id], .ss_size = sizeof(alt[0]) };

	sigaltstack(&ss, NULL);
	me = &cpus[id];
	me->id = id;
	me->thread = pthread_self();
	me->iflag = 1;
	me->cr3 = process_root(id);
	gs_load(percpu_of[id]);
}

/* ---- processes that crash ---- */
#define USTACK 0x7ffd1230a000ULL
#define UHEAP 0x555588000000ULL

static char **files;
static int n_files;

/* What the report has to say about an address of the process. */
static void tell(const char *what, const struct module *m, uint64_t at)
{
	fprintf(truth, "%s\t%s\t%s\t%llx\t%llx\n", what, m->path, m->file,
		(unsigned long long)m->bias, (unsigned long long)at);
}

static void load_all(int cpu, unsigned int present)
{
	uint64_t at = 0x7f0000000000ULL + (rnd() & 0xFFFFFF000ULL);

	for (int i = 0; i < n_files; i++) {
		char *file = strchr(files[i], '=');
		struct module *m;

		*file = 0;
		m = process_load(cpu, strdup(files[i]), file + 1,
				 i ? at :
				     0x555500000000ULL + (rnd() & 0x3FFFF000),
				 present);
		*file = '=';
		if (i)
			at = m->end + (rnd() % 3) * 4096;
	}
	process_vdso(cpu, 0x7ffd80000000ULL + (rnd() & 0xFFFF000));
}

/* RIP somewhere behind a call, and a stack with return addresses among all
 * kinds of values that are none.  `what': the kind of the crash. */
static uint64_t crash_rip; /* another one than that, or 0 */
static enum why crash_user(int vec, uint64_t err, uint64_t cr2, uint64_t bad_sp)
{
	uint64_t rip, sp = USTACK + 0x9000 + (rnd() & 0x7F8);
	struct module *m = &modules[rnd() % n_modules];
	uint64_t at = m->calls[rnd() % m->n_calls];

	rip = m->bias + at;
	tell("rip", m, at);
	if (!bad_sp) {
		int shown = 0;

		for (uint64_t p = sp; p < sp + 2048; p += 8) {
			uint64_t v = rnd(), code[1];
			struct module *k = &modules[rnd() % n_modules];
			uint64_t c = k->calls[rnd() % k->n_calls], *e;

			switch (rnd() % 8) {
			case 0:
			case 1:
				v = k->bias + c;
				e = page_entry(me->cr3, v - 7);
				if (shown < 24 && e && (*e & P_PRESENT) &&
				    ((v & 0xFFF) >= 7 ||
				     ((e = page_entry(me->cr3, v)) &&
				      (*e & P_PRESENT)))) {
					tell("chain", k, c);
					shown++;
				}
				break;
			case 2: /* a pointer to data */
				v = USTACK + (v & 0xFFF8);
				break;
			case 3:
				v &= 0xFFFF;
				break;
			case 4:
				v = UHEAP + (v & 0xFFFF);
				break;
			case 5: /* an instruction, but behind no call */
				v = k->bias + c;
				e = page_entry(me->cr3, v);
				if (!e || !(*e & P_PRESENT) ||
				    (v & 0xFFF) > 0xFF0) {
					v = 0;
					break;
				}
				memcpy(code, (void *)(PHYSMAP +
						      (*e & 0xFFFFFFFFF000ULL) +
						      (v & 0xFFF)),
				       8);
				v = (code[0] & 0xFF) == 0x48 ? v + 1 : 0;
				if (v)
					fprintf(truth, "never\t%016llx\n",
						(unsigned long long)v);
				break;
			case 6:
				v = k->start; /* the header of a file */
				break;
			}
			process_write(me->id, p, &v, 8);
		}
	} else {
		sp = bad_sp;
	}
	memset(me->regs, 0, sizeof(me->regs));
	for (int i = 0; i < 15; i++)
		me->regs[i] = rnd() >> 20;
	if (crash_rip)
		rip = crash_rip;
	me->regs[REG_RIP] = rip;
	me->regs[REG_RSP] = sp;
	me->cr2 = cr2;
	me->vec = vec;
	me->err = err;
	me->cpl = 3;
	me->hidden_gs = percpu_of[me->id];
	gs_load(0x7f0000001000ULL);
	fprintf(truth, "value\trip\t%016llx\nvalue\tsp\t%016llx\n"
		       "value\tcr2\t%016llx\n",
		(unsigned long long)rip, (unsigned long long)sp,
		(unsigned long long)cr2);
	return start(2);
}

/* ---- tests ---- */
#define KERNEL(name, ...) \
	(((uint64_t(*)(uint64_t, ...))sym(name))(__VA_ARGS__))
#define BAD 0xDEAD000000000000ULL

static int fault_at = -1, fault_again;
/* A fault of the kernel's own code while it prints. */
static void print_faults(int n)
{
	if (n == fault_at || (fault_again && n > fault_at)) {
		if (!fault_again)
			fault_at = -1;
		KERNEL("kstrlen", BAD);
	}
}

static pthread_barrier_t together;
struct job {
	int id;
	void (*what)(int id);
	enum why why;
};
static struct job jobs[CPUS];
static void *other_cpu(void *arg)
{
	struct job *j = arg;

	cpu_begin(j->id);
	pthread_barrier_wait(&together);
	j->what(j->id);
	return NULL;
}
static void on_cpus(int n, void (*what)(int))
{
	pthread_t t[CPUS];

	pthread_barrier_init(&together, NULL, (unsigned)n);
	for (int i = 1; i < n; i++) {
		jobs[i] = (struct job){ .id = i, .what = what };
		pthread_create(&t[i], NULL, other_cpu, &jobs[i]);
	}
	jobs[0].id = 0;
	pthread_barrier_wait(&together);
	what(0);
	for (int i = 1; i < n; i++)
		pthread_join(t[i], NULL);
}

static uint64_t oops_function, oops_args[1];
static void do_oops(int id)
{
	jobs[id].why = run_thread(oops_function, oops_args[0]);
}
static void do_warn(int id)
{
	for (int i = 0; i < 40; i++) {
		/* a count of 0 that is counted up */
		memset((void *)(oops_args[0] + (uint64_t)id * 4096), 0, 4096);
		jobs[id].why = call(oops_function,
				    oops_args[0] + (uint64_t)id * 4096, 0, 0);
	}
}
static uint64_t now_us(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000 + (uint64_t)t.tv_nsec / 1000;
}

/* A function of the kernel faults, the first time it is called. */
static unsigned char once_was[14];
static const char *once_name;
HOOK static void h_once(void)
{
	memcpy((void *)sym(once_name), once_was, sizeof(once_was));
	KERNEL("kstrlen", BAD);
}
static void fault_once(const char *name)
{
	once_name = name;
	memcpy(once_was, (void *)sym(name), sizeof(once_was));
	patch(name, h_once);
}

/* The page of the kernel's half where the image would be if this were not a
 * program: the process's page tables have it, as every process's do. */
static uint64_t kernel_alias(uint64_t at)
{
	uint64_t page = (at - image) & ~0xFFFULL;
	uint64_t to = LINKED + 0x14000000ULL + page;

	map_page(process_root(0), to,
		 (IMAGE_PHYS + page) | P_PRESENT | P_WRITE);
	return to + (at & 0xFFF);
}

/* The library's header says that its notes are at `at'. */
static void lead_away(struct module *m, uint64_t at, uint64_t len)
{
	uint64_t size;
	unsigned char *h = slurp(m->file, &size);
	uint64_t phoff = *(uint64_t *)(h + 32), to = at - m->bias;
	int n = *(uint16_t *)(h + 56), done = 0;

	for (int i = 0; i < n; i++) {
		if (*(uint32_t *)(h + phoff + (unsigned)i * 56) != 4)
			continue;
		process_write(0, m->start + phoff + (unsigned)i * 56 + 16, &to,
			      8);
		process_write(0, m->start + phoff + (unsigned)i * 56 + 32,
			      &len, 8);
		done++;
	}
	if (!done)
		die("%s has no notes", m->file);
	free(h);
	fprintf(truth, "led\t%s\n", m->path);
}

/* The first crashes, the second spins with interrupts on, the third with
 * interrupts off. */
static void do_mixed(int id)
{
	if (id == 0) {
		usleep(20000);
		do_oops(0);
	} else if (id == 1) {
		uint8_t *loop = (uint8_t *)sym("drm_analog_tv_mode");

		loop[0] = 0xEB; /* jmp to itself */
		loop[1] = 0xFE;
		jobs[id].why = call((uint64_t)loop, 0, 0, 0);
	} else {
		*(uint32_t *)sym("modmap_slot_lock") = 1;
		jobs[id].why = call(sym("modmap_remove"), 1, 0, 0);
	}
}

/* A function of the kernel crashes at once: its argument is no address. */
static void patch_crash(const char *name)
{
	unsigned char *p = (void *)sym(name);
	uint64_t bad = BAD;

	p[0] = 0x48; /* mov $BAD, %rdi */
	p[1] = 0xBF;
	memcpy(p + 2, &bad, 8);
	patch_at(p + 10, (void *)sym("kstrlen"));
}
static void print_nmi(int n)
{
	if (!n)
		me->pending_nmi = 1;
}

/* Random code addresses, printed the way a trace prints them. */
static void round_trip(int n)
{
	uint64_t text = sym("kernel_text_start"), end = sym("kernel_text_end");
	int (*after_call)(uint64_t) = (void *)sym("unwind_after_call");

	me->running = 1; /* these calls come straight from here */
	while (n) {
		uint64_t at = text + rnd() % (end - text);

		if (!after_call(at))
			continue;
		fprintf(truth, "kernel\t%llx\n",
			(unsigned long long)(at - slide));
		KERNEL("kprintf", (uint64_t)" %pB\n", at);
		n--;
	}
	me->running = 0;
}

/* Damaged stacks: whatever is on them and in the registers, a trace ends and
 * reads nothing that is not there. */
static void damaged(int rounds)
{
	uint64_t lo = kstack_of[me->id], hi = lo + STACK_BYTES;
	uint64_t text = sym("kernel_text_start"), end = sym("kernel_text_end");
	/* (a name takes long to find) */
	int (*after_call)(uint64_t) = (void *)sym("unwind_after_call");
	uint64_t trace = sym("show_trace_regs");
	uint64_t where = lo + 4096; /* the frame; the trace runs above it */
	uint64_t *regs = (uint64_t *)where;

	for (int i = 0; i < rounds; i++) {
		int before = me->exceptions;

		for (uint64_t p = where + 176; p < hi; p += 8) {
			uint64_t v = rnd();

			switch (rnd() % 6) {
			case 0:
				v = text + v % (end - text);
				break;
			case 1:
				do
					v = text + rnd() % (end - text);
				while (!after_call(v));
				break;
			case 2: /* up and down the stack: rings of frames */
				v = lo + (v & (STACK_BYTES - 8));
				break;
			case 3:
				v &= 0xFF;
				break;
			}
			*(uint64_t *)p = v;
		}
		for (int k = 0; k < 22; k++)
			regs[k] = rnd() & 1 ? lo + (rnd() & (STACK_BYTES - 1)) :
					      rnd();
		regs[17] = rnd() & 3 ? text + rnd() % (end - text) : rnd();
		regs[18] = 8;
		if (rnd() & 3)
			regs[20] = where + 176 + (rnd() & 0x1FF8);
		if (!(rnd() & 7)) /* into the page below, or out of it all */
			regs[20] = rnd() & 1 ? lo - (rnd() & 0x1FFF) :
					       PHYSMAP + PHYS_BYTES - 8;
		call_sp = 4000;
		if (call(trace, where, 0, 0) != RETURNED ||
		    me->exceptions != before)
			die("a trace of a damaged stack faulted, round %d", i);
		call_sp = 0;
	}
	fprintf(truth, "damaged\t%d\n", rounds);
}

/* A function that ends with a call that does not come back: the address behind
 * it belongs to the next function. */
static void last_call(void)
{
	uint64_t *regs = (uint64_t *)(kstack_of[me->id] + 8192);
	int (*after_call)(uint64_t) = (void *)sym("unwind_after_call");
	uint64_t at = 0;

	for (unsigned int i = 0; i < n_symbols && !at; i++)
		if ((symbols[i].type | 32) == 't' &&
		    after_call(symbols[i].at + slide) &&
		    ((uint8_t *)(symbols[i].at + slide))[-5] == 0xe8)
			at = symbols[i].at + slide;
	if (!at)
		die("there is no such function");
	memset(regs, 0, 23 * 8);
	regs[17] = sym("vfs_mkdir");
	regs[18] = 8;
	regs[20] = (uint64_t)&regs[22];
	regs[22] = at;
	call_sp = 4000;
	if (call(sym("show_trace_regs"), (uint64_t)regs, 0, 0) != RETURNED)
		die("no trace");
	call_sp = 0;
}

/* A program that tries an address of the kernel's half: code of the kernel
 * with a module's name for it, or nothing at all. */
static enum why crash_kernel(const char *name)
{
	uint64_t at = kernel_alias(sym("vfs_mkdir")), id[3] = { 7 };
	int there = !strstr(name, "-none");

	me->running = 1;
	if (KERNEL("modmap_add", (uint64_t)"secret", at & ~0xFFFULL, 4096ULL,
		   at & ~0xFFFULL, (uint64_t)id, 20ULL))
		die("no slot");
	me->running = 0;
	if (!there)
		at = 0xFFFFFFFFBEEF0123ULL;
	if (strstr(name, "-rip"))
		crash_rip = at;
	return crash_user(14, (crash_rip ? 0x14U : 4U) | (unsigned)there, at,
			  0);
}

/* ---- what programs may read ---- */
#define ROOT 0
#define USER 1000

static uint64_t heap_at, heap_end;
HOOK static void *h_alloc(uint64_t bytes)
{
	uint64_t at = heap_at;

	heap_at += (bytes + 63) & ~63ULL;
	if (heap_at > heap_end)
		die("the kernel wants more memory than the test has");
	memset((void *)at, 0xA5, bytes); /* what was there before */
	return (void *)at;
}
HOOK static void *h_calloc(uint64_t n, uint64_t bytes)
{
	return memset(h_alloc(n * bytes), 0, n * bytes);
}

HOOK static int h_copy_to_user(void *to, const void *from, uint64_t n)
{
	memcpy(to, from, n);
	return 0;
}

static void rule(const char *what, long got, long want)
{
	fprintf(truth, "rule\t%s\t%ld\t%ld\n", what, got, want);
}

/* Who may do what with the kernel's log, and set the two numbers. */
static void rules(struct shown *files, unsigned int n)
{
	static const struct {
		const char *who;
		uint32_t uid, euid, gid, egid;
		int root;
	} people[] = {
		{ "root", 0, 0, 0, 0, 1 },
		{ "a user", USER, USER, USER, USER, 0 },
		{ "a set-uid program", USER, 0, USER, USER, 1 },
		{ "root as a user", 0, USER, 0, 0, 0 },
	};
	static const struct {
		const char *path, *text;
		int good;
	} writes[] = {
		{ "kptr_restrict", "0\n", 1 },	 { "kptr_restrict", "1", 1 },
		{ "kptr_restrict", "2\n", 1 },	 { "kptr_restrict", "3\n", 0 },
		{ "kptr_restrict", "-1\n", 0 },	 { "kptr_restrict", "", 0 },
		{ "kptr_restrict", "1x\n", 0 },	 { "dmesg_restrict", "0\n", 1 },
		{ "dmesg_restrict", "1\n", 1 },	 { "dmesg_restrict", "2\n", 0 },
		{ "dmesg_restrict", "99999999999999999999\n", 0 },
	};
	int *kptr = (int *)sym("g_kptr_restrict");
	int *dmesg = (int *)sym("g_dmesg_restrict");
	static char text[4096];
	char what[200];

	rule("kptr_restrict at first", *kptr, 1);
	rule("dmesg_restrict at first", *dmesg, 1);
	for (unsigned int p = 0; p < 4; p++) {
		task_ids(0, people[p].uid, people[p].euid, people[p].gid,
			 people[p].egid);
		for (*dmesg = 0; *dmesg < 2; ++*dmesg)
			for (int op = 2; op <= 10; op++) {
				int open = people[p].root ||
					   (!*dmesg && (op == 3 || op == 10));
				long r = (int)KERNEL("sys_klogctl",
						     (uint64_t)op,
						     (uint64_t)text, 64ULL);

				/* (after 3 other operations there is
				 * nothing more that could be refused) */
				snprintf(what, sizeof(what),
					 "syslog %d by %s, dmesg_restrict %d",
					 op, people[p].who, *dmesg);
				rule(what, r == -1, !open);
			}
		*dmesg = 1;
		for (unsigned int w = 0; w < sizeof(writes) / sizeof(*writes);
		     w++)
			for (unsigned int i = 0; i < n; i++) {
				int *v = writes[w].path[0] == 'k' ? kptr : dmesg;
				long len = (long)strlen(writes[w].text), r;

				if (!strstr(files[i].path, writes[w].path))
					continue;
				*v = 1;
				r = (long)((uint64_t(*)(uint64_t, uint64_t,
							long))files[i]
						   .store)(
					files[i].node,
					(uint64_t)writes[w].text, len);
				snprintf(what, sizeof(what),
					 "\"%.*s\" to %.80s by %s",
					 (int)strcspn(writes[w].text, "\n"),
					 writes[w].text, files[i].path,
					 people[p].who);
				rule(what, r,
				     !people[p].root ? -1 :
				     writes[w].good  ? len :
						       -22);
				rule(what, *v,
				     people[p].root && writes[w].good ?
					     writes[w].text[0] - '0' :
					     1);
				rule("the file's mode", files[i].mode, 0644);
			}
		*kptr = *dmesg = 1;
	}
}

static void show_file(const struct shown *f, const char *who)
{
	static char text[1 << 18];
	enum why why;
	long n;

	memset(text, 0, sizeof(text));
	why = call(f->show, f->node, (uint64_t)text, sizeof(text));
	n = why == RETURNED ? (long)me->result : 0;
	fprintf(truth, "file\t%s\t%s\t%o\t%s\t", f->path, who, f->mode,
		why_names[why]);
	for (long i = 0; i < n && i < (long)sizeof(text); i++)
		if (text[i] == '\n' || text[i] == '\t' || text[i] == '\\')
			fprintf(truth, "\\%c",
				text[i] == '\n' ? 'n' :
				text[i] == '\t' ? 't' :
						  '\\');
		else
			fputc(text[i], truth);
	fprintf(truth, "\n");
	if (why != RETURNED)
		die("%s cannot be read", f->path);
}

/* The files of /proc and /sys, the list of the processes and the rules. */
static void readers(void)
{
	static const char *const own[] = {
		"stat", "status", "wchan", "maps", "statm", "comm", "cmdline",
		"oom_score_adj", "smaps_rollup", "personality", "loginuid",
		"sessionid", "mounts", "mountinfo",
	};
	static struct shown files[512], one;
	static unsigned char info[1 << 20];
	unsigned int n;
	char path[64];

	heap_at = PHYSMAP + phys_pages(4096);
	heap_end = heap_at + (4096ULL << 12);
	patch("kalloc", h_alloc);
	patch("kcalloc", h_calloc);
	patch("kfree", h_nothing);
	patch("copy_to_user", h_copy_to_user);
	process_init(1, "sleeper", NULL);
	load_all(1, 100);
	process_memory(1, USTACK, 0x10000, 1);
	process_memory(1, UHEAP, 0x10000, 2);
	task_ids(1, USER, USER, USER, USER);
	task_blocked(1, sym("vfs_mkdir") + 5);
	process_init(0, "reader", NULL);
	if (call(sym("procfs_init"), 0, 0, 0) != RETURNED ||
	    call(sym("sysfs_init"), 0, 0, 0) != RETURNED)
		die("no files: %.3000s", (char *)sym("g_klog_buffer"));
	n = files_of("g_procfs", files, 512);
	me->running = 1; /* these calls come straight from here */
	rules(files, n);
	me->running = 0;
	n += files_of("g_sysfs", files + n, 512 - n);
	for (int root = 0; root < 2; root++) {
		const char *who = root ? "root" : "user";
		uint32_t id = root ? ROOT : USER;
		long got;

		task_ids(0, id, id, id, id);
		for (unsigned int i = 0; i < n; i++)
			show_file(&files[i], who);
		for (unsigned int i = 0; i < sizeof(own) / sizeof(*own); i++) {
			snprintf(path, sizeof(path), "41/%s", own[i]);
			if (call(sym("pfs_lookup"), sym("g_procfs"),
				 (uint64_t)path, 0) != RETURNED ||
			    !me->result)
				die("no /proc/%s", path);
			file_of(me->result, &one);
			show_file(&one, who);
		}
		for (int level = 0; level < 3; level++) {
			*(int *)sym("g_kptr_restrict") = level;
			if (call(sym("sys_getprocinfo"), (uint64_t)info, 100,
				 0) != RETURNED)
				die("no list of the processes");
			got = (long)me->result;
			fprintf(truth, "processes\t%s\t%d\t%ld\t", who, level,
				got);
			for (size_t i = 0; i < sizeof(info) / 8; i++)
				if (((uint64_t *)info)[i])
					fprintf(truth, "%llx ",
						(unsigned long long)((
							uint64_t *)info)[i]);
			fprintf(truth, "\n");
		}
		*(int *)sym("g_kptr_restrict") = 1;
	}
	fprintf(truth, "sleeps\t%llx\n",
		(unsigned long long)sym("vfs_mkdir") + 5);
}

static void scenario(const char *name)
{
	uint64_t from = now_us();
	enum why why = NOTHING;

	oops_function = sym("vfs_mkdir");
	oops_args[0] = BAD;
	if (!strcmp(name, "roundtrip")) {
		round_trip(400);
	} else if (!strcmp(name, "damaged")) {
		damaged(400);
	} else if (!strcmp(name, "last-call")) {
		last_call();
	} else if (!strcmp(name, "readers")) {
		readers();
	} else if (!strcmp(name, "warn")) {
		why = call(sym("vm_register_shrinker"), 0, 0, 0);
	} else if (!strcmp(name, "warn-message")) {
		why = call(sym("input_get_device"), PHYSMAP + phys_pages(1), 0,
			   0);
	} else if (!strncmp(name, "warn-held", 9)) {
		/* another processor's report does not come to an end */
		*(uint32_t *)sym("report_owner") = 2;
		me->iflag = !strstr(name, "-off");
		why = call(sym("input_get_device"), PHYSMAP + phys_pages(1), 0,
			   0);
		fprintf(truth, "owner\t%u\n", *(uint32_t *)sym("report_owner"));
	} else if (!strcmp(name, "warn-oops")) {
		fault_once("report_kernel");
		why = call(sym("vm_register_shrinker"), 0, 0, 0);
	} else if (!strcmp(name, "smash")) {
		why = run_thread(sym("__stack_chk_fail"), 0);
	} else if (!strcmp(name, "smash-not")) {
		/* what is found there is what processor 0 has now */
		uint64_t page = phys_pages(1);

		far_page = 0xFFFF900000005000ULL;
		far_seen = PHYSMAP + page;
		map_page(kernel_root, far_page, page | P_PRESENT | P_WRITE);
		*(uint64_t *)(far_seen + 0x7F8) = 0x5AFE00;
		call_bp = far_page + 0x800;
		patch("sched_yield_in_kernel", h_exit);
		why = call(sym("__stack_chk_fail"), 0, 0, 0);
	} else if (!strcmp(name, "bug")) {
		why = run_thread(sym("mm_rwsem_init"), 0);
	} else if (!strcmp(name, "panic")) {
		char *text = (char *)(PHYSMAP + phys_pages(1));

		strcpy(text, "no root file system on %s\n");
		strcpy(text + 100, "sda2");
		why = call(sym("panic"), (uint64_t)text, (uint64_t)text + 100,
			   0);
	} else if (!strcmp(name, "oops")) {
		why = run_thread(oops_function, BAD);
	} else if (!strncmp(name, "oops:", 5)) {
		why = run_thread(sym(name + 5), BAD);
	} else if (!strcmp(name, "null")) { /* a call through no pointer */
		why = run_thread(0x10, 0);
	} else if (!strcmp(name, "syscall")) {
		task_syscall(0, 17);
		why = run_thread(oops_function, BAD);
	} else if (!strcmp(name, "again")) {
		/* a fault in the report, not in its list of tasks */
		on_print = print_faults;
		fault_at = CPUS + 6;
		why = run_thread(oops_function, BAD);
	} else if (!strcmp(name, "again-and-again")) {
		on_print = print_faults;
		fault_at = CPUS + 6;
		fault_again = 1;
		why = run_thread(oops_function, BAD);
	} else if (!strcmp(name, "panic-again")) {
		on_print = print_faults;
		fault_at = 3;
		why = call(sym("panic"), (uint64_t)"%s", (uint64_t)"first", 0);
	} else if (!strcmp(name, "tasks")) {
		break_task_list();
		why = run_thread(oops_function, BAD);
	} else if (!strcmp(name, "early")) {
		/* no per-CPU data yet, one processor */
		gs_load(0);
		*(uint32_t *)sym("g_smp_initialized") = 0;
		*(uint32_t *)sym("g_percpu_ready") = 0;
		why = call(oops_function, BAD, 0, 0);
	} else if (!strcmp(name, "overflow")) {
		call_sp = 32; /* no room for a function's registers */
		why = call(sym("vfs_open"), PHYSMAP + phys_pages(1), 0, 0);
	} else if (!strcmp(name, "nmi")) {
		patch_crash("smp_nmi_capture_record");
		on_print = print_nmi;
		why = run_thread(sym("sched_print_tasks"), 0);
	} else if (!strcmp(name, "two")) {
		on_cpus(CPUS, do_oops);
		why = jobs[0].why;
	} else if (!strcmp(name, "mixed")) {
		*(uint32_t *)sym("report_owner") = CPUS; /* the third's */
		on_cpus(CPUS, do_mixed);
		why = jobs[0].why;
	} else if (!strcmp(name, "warnings")) {
		/* reports of three processors at once, 40 each */
		oops_function = sym("input_get_device");
		oops_args[0] = PHYSMAP + phys_pages(CPUS);
		on_cpus(CPUS, do_warn);
		why = jobs[0].why;
	} else if (!strncmp(name, "user", 4)) {
		void *tty = strstr(name, "-console") ?
				    NULL :
				    (void *)(PHYSMAP + phys_pages(1));
		unsigned int present = strstr(name, "-absent") ? 40 : 100;

		if (strstr(name, "-many"))
			process_slots = 3000;
		process_init(0, "crasher", tty);
		load_all(0, present);
		if (strstr(name, "-many"))
			process_many(0, 0x100000000ULL, 1500, 1);
		if (strstr(name, "-private"))
			process_private(0);
		process_memory(0, USTACK, 0x10000, 1);
		process_memory(0, UHEAP, 0x10000, 2);
		me->cr3 = process_root(0);
		if (strstr(name, "-locked"))
			process_lock(0, 1);
		if (strstr(name, "-thread")) {
			process_thread(0, 1);
			cpu_begin(1);
		}
		if (strstr(name, "-broken"))
			for (uint64_t i = rnd() % 4 + 1; i; i--)
				break_regions(0, rnd());
		if (strstr(name, "-tables"))
			break_tables(0, 0x10);
		if (strstr(name, "-attack"))
			lead_away(&modules[1],
				  kernel_alias(sym("__notes_start")),
				  sym("__notes_end") - sym("__notes_start"));
		from = now_us();
		if (strstr(name, "-often"))
			for (int i = 0; i < 4; i++)
				crash_user(14, 4, 0x10, 0);
		why = strstr(name, "-kernel") ? crash_kernel(name) :
		      strstr(name, "-gp") ? crash_user(13, 0, 0, 0) :
		      strstr(name, "-sp") ?
			      crash_user(14, 6, 0x10, 0x7ffd00000000ULL) :
		      strstr(name, "-lib") ?
			      crash_user(14, 7, modules[1].start + 16, 0) :
			      crash_user(14, 4, 0x10, 0);
	} else {
		die("no test %s", name);
	}
	fprintf(truth, "end\t%s\ntook\t%llu\ndrawn\t%d\n", why_names[why],
		(unsigned long long)(now_us() - from), prints);
	for (int i = 0; i < CPUS; i++)
		fprintf(truth, "cpu\t%d\t%s\t%d\t%llx\t%d\n", i,
			why_names[jobs[i].why], cpus[i].exceptions,
			(unsigned long long)(cpus[i].last_rip - slide),
			preempt_count_of(i));
	fprintf(truth, "sent\t%d\t%d\n", ipis, nmis);
}

static void write_out(const char *name, const char *text, size_t n)
{
	char path[512];
	FILE *f;

	snprintf(path, sizeof(path), "%s/%s", out_dir, name);
	f = fopen(path, "w");
	if (!f || fwrite(text, 1, n, f) != n)
		die("cannot write %s", path);
	fclose(f);
}

#define LIMIT 40 /* seconds */

static void on_alarm(int sig, siginfo_t *si, void *ctx)
{
	greg_t *g = ((ucontext_t *)ctx)->uc_mcontext.gregs;

	(void)si;
	die("signal %d, no end: at %llx, stack %llx, %d exceptions", sig,
	    (unsigned long long)g[REG_RIP] - slide,
	    (unsigned long long)g[REG_RSP], me ? me->exceptions : -1);
}

int main(int argc, char **argv)
{
	struct sigaction sa = { .sa_sigaction = on_signal,
				.sa_flags = SA_SIGINFO | SA_ONSTACK |
					    SA_NODEFER };
	static const int signals[] = { SIGSEGV, SIGILL, SIGTRAP, SIGFPE,
				       SIGBUS };
	char path[512], *text, *line;
	uint64_t n;
	pthread_t t;
	int fd;

	if (argc < 7)
		return 2;
	out_dir = argv[4];
	seed = strtoull(argv[5], NULL, 0);
	srand((unsigned)seed);
	files = argv + 7;
	n_files = argc - 7;
	setvbuf(stdout, NULL, _IOLBF, 0);

	image_bytes = (image_size(argv[1]) + 4095) & ~4095ULL;
	image = 0x10000000ULL +
		rnd() % ((0x70000000ULL - image_bytes) >> 21) * 0x200000ULL;
	slide = image - LINKED;
	fd = memfd_create("memory", 0);
	if (fd < 0 || ftruncate(fd, (off_t)PHYS_BYTES) ||
	    mmap((void *)PHYSMAP, PHYS_BYTES, PROT_READ | PROT_WRITE,
		 MAP_SHARED | MAP_FIXED_NOREPLACE, fd,
		 0) != (void *)PHYSMAP ||
	    mmap((void *)image, image_bytes, PROT_READ | PROT_WRITE | PROT_EXEC,
		 MAP_SHARED | MAP_FIXED_NOREPLACE, fd,
		 (off_t)IMAGE_PHYS) != (void *)image)
		die("no memory");
	image_load(argv[1], (void *)image, image, &n);
	read_symbols(argv[2]);

	patched = calloc(1, image_bytes);
	for (text = (char *)slurp(argv[3], &n); (line = strsep(&text, "\n"));)
		if (*line) {
			uint64_t at = strtoull(line, NULL, 16) + slide;

			patched[at - image] = *(uint8_t *)at;
			*(uint8_t *)at = 0xCC;
		}

	world_init(image, image_bytes);
	*(uint64_t *)sym("tsc_freq_hz") = 2000000000ULL;
	patch("tty_write", h_tty_write);
	patch("fb_flush_dirty_regions", h_flush);
	patch("console_set_color", h_nothing);
	patch("serial_set_sync", h_nothing);
	patch("usbserial_log_write", h_nothing);
	patch("tty_get_console", h_nothing);
	patch("mm_handle_demand_fault", h_nothing);
	patch("mm_handle_cow_fault", h_nothing);
	patch("lapic_eoi", h_nothing);
	patch("signal_force_fault", h_exit);
	patch("sched_exit_park", h_exit);
	patch("lapic_send_ipi_all_excl_self", h_ipi_others);
	patch("lapic_send_nmi", h_nmi);

	sigemptyset(&sa.sa_mask);
	sigaddset(&sa.sa_mask, SIGUSR1);
	for (unsigned int i = 0; i < sizeof(signals) / sizeof(*signals); i++)
		sigaction(signals[i], &sa, NULL);
	sigaction(SIGUSR1, &sa, NULL);
	sa.sa_sigaction = on_alarm;
	sigaction(SIGALRM, &sa, NULL);
	alarm(LIMIT);
	/* (the alarm is for the thread that does the work) */
	sigemptyset(&sa.sa_mask);
	sigaddset(&sa.sa_mask, SIGALRM);
	pthread_sigmask(SIG_BLOCK, &sa.sa_mask, NULL);
	pthread_create(&t, NULL, kicker, NULL);
	pthread_sigmask(SIG_UNBLOCK, &sa.sa_mask, NULL);

	snprintf(path, sizeof(path), "%s/truth", out_dir);
	truth = fopen(path, "w");
	if (!truth)
		die("cannot write %s", path);
	fprintf(truth, "slide\t%llx\nregion\t%llx\t%llx\n",
		(unsigned long long)slide, (unsigned long long)image,
		(unsigned long long)(image + image_bytes));
	fprintf(truth, "region\t%llx\t%llx\n", PHYSMAP, PHYSMAP + PHYS_BYTES);
	cpu_begin(0);
	scenario(argv[6]);
	fclose(truth);
	write_out("log", (char *)sym("g_klog_buffer"),
		  *(uint32_t *)sym("g_klog_count"));
	write_out("tty", tty_text, tty_len);
	_exit(0);
}

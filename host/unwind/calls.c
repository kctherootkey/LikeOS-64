/*
 * A small kernel for test-unwind.sh: all kinds of functions the compiler
 * makes frames for in its own ways, compiled with the kernel's flags, linked
 * by the kernel's linker script and with the kernel's own stack traces,
 * symbols and task switch.  step.c runs it one instruction at a time.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include <kernel/uapi/types.h>
#define OPS_KERNEL
#include "ops.h"

#include <kernel/io/console.h>
#include <kernel/ke/interrupt.h>
#include <kernel/ke/kallsyms.h>
#include <kernel/ke/percpu.h>
#include <kernel/ke/sched.h>
#include <kernel/ke/unwind.h>
#include <kernel/mm/memory.h>

#define NOINLINE __attribute__((noinline, noclone))

static struct unwind_ops *ops;
static task_t task_a, task_b;
static task_t *running_task;
volatile int sink;

/* ---- what the kernel's files need ---- */
task_t *sched_current(void)
{
	return running_task;
}
int interrupt_stack_bounds(uint64_t sp, uint64_t *lo, uint64_t *hi)
{
	(void)sp;
	(void)lo;
	(void)hi;
	return 0;
}
void mm_init_stack_bounds(uint64_t *base, uint64_t *size)
{
	*base = *size = 0;
}
bool mm_user_addr_mapped(uint64_t addr, size_t len)
{
	(void)addr;
	(void)len;
	return false;
}
void __attribute__((noreturn)) __stack_chk_fail(void)
{
	for (;;)
		__asm__ volatile("hlt");
}
int64_t syscall_handler(void)
{
	return 0;
}
void sched_after_fork_child(void)
{
}
void return_to_user(void)
{
}
int g_percpu_ready = 1;
/* the format is one of stacktrace.c's */
int kprintf(const char *format, ...)
{
	char line[KSYM_SYMBOL_LEN + 64], *p = line;
	va_list args;

	__builtin_va_start(args, format);
	for (; *format; format++) {
		if (*format != '%') {
			*p++ = *format;
			continue;
		}
		format++;
		if (*format == 's') {
			const char *s = __builtin_va_arg(args, const char *);

			while (*s)
				*p++ = *s++;
		} else if (*format == 'p') {
			uint64_t v = __builtin_va_arg(args, uint64_t);

			p += *++format == 'B' ? sprint_backtrace(p, v) :
						sprint_symbol(p, v);
		} else { /* %016llx */
			uint64_t v = __builtin_va_arg(args, uint64_t);

			format += 5;
			for (int i = 60; i >= 0; i -= 4)
				*p++ = "0123456789abcdef"[v >> i & 15];
		}
	}
	__builtin_va_end(args);
	*p = 0;
	ops->print(line);
	return 0;
}

/* ---- functions of all kinds ---- */
static NOINLINE int leaf(int a)
{
	return a * 3 + 1;
}
static NOINLINE int saves_all(int a, int b, int c, int d)
{
	int e = leaf(a), f = leaf(b), g = leaf(c), h = leaf(d);

	/* every register a call preserves, RBP too, is in use */
	for (int i = 0; i < 3; i++) {
		e += leaf(f + i);
		f ^= leaf(g);
		g += leaf(h) + e;
		h ^= leaf(a) + f;
		a += b;
	}
	return e + f + g + h + a;
}
static NOINLINE int recursion(int n)
{
	int r = n ? recursion(n - 1) + leaf(n) : 0;

	sink = r; /* or it becomes a loop */
	return r;
}
static NOINLINE int variable_size(int n)
{
	volatile char buf[n];

	for (int i = 0; i < n; i++)
		buf[i] = (char)i;
	return leaf(buf[n - 1]);
}
static NOINLINE int allocates(int n)
{
	int r = 0;

	for (int i = 1; i <= n; i++) {
		volatile char *p = __builtin_alloca(16 * i);

		p[0] = (char)i;
		r += leaf(p[0]);
	}
	return r;
}
static NOINLINE int aligned_locals(int n)
{
	volatile long v[8] __attribute__((aligned(64)));

	v[n & 7] = n;
	return leaf((int)v[n & 7]) + (((uint64_t)v & 63) != 0);
}
static NOINLINE int big_frame(int n)
{
	volatile char buf[9000];

	buf[n] = 1;
	buf[8999] = 2;
	return leaf(buf[n]) + buf[8999];
}
static NOINLINE long many_arguments(long a, long b, long c, long d, long e,
				    long f, long g, long h, long i, long j)
{
	return leaf((int)(a + b + c + d + e)) + f + g + h + i + j;
}
static NOINLINE int pushes_arguments(int n)
{
	return (int)many_arguments(1, 2, 3, 4, 5, 6, 7, n, n + 1, n + 2) +
	       (int)many_arguments(n, 2, 3, 4, 5, 6, 7, n, 1, 2);
}
static NOINLINE int tail_called(int n)
{
	return leaf(n) + 5;
}
static NOINLINE int calls_last(int n)
{
	if (leaf(n) & 1)
		return tail_called(n);
	return saves_all(n, 1, 2, 3);
}
static NOINLINE int by_case(int n)
{
	switch (n) {
	case 0: return leaf(4);
	case 1: return saves_all(n, n, 1, 2);
	case 2: sink++; return calls_last(n);
	case 3: return recursion(3);
	case 4: return leaf(9) - 2;
	case 5: return variable_size(20);
	default: return -1;
	}
}
static NOINLINE int by_pointer(int (*const *f)(int), int n)
{
	int r = 0;

	for (int i = 0; i < n; i++)
		r += f[i](i + 1);
	return r;
}
static NOINLINE int with_varargs(int n, ...)
{
	va_list args;
	int r = 0;

	__builtin_va_start(args, n);
	while (n--)
		r += leaf(__builtin_va_arg(args, int));
	__builtin_va_end(args);
	return r;
}
struct big {
	long v[12];
};
static NOINLINE struct big by_value(struct big b, int n)
{
	b.v[n] += leaf(n);
	return b;
}
static NOINLINE int pushes_flags(int n)
{
	unsigned long long flags = arch_save_flags();

	n += leaf(n);
	arch_restore_flags(flags);
	return n + (flags & 1 ? 0 : 1);
}
static NOINLINE __attribute__((cold)) int unlikely_path(int n)
{
	return leaf(n) - 7;
}
static NOINLINE int has_cold_part(int n)
{
	if (__builtin_expect(n == 3, 0)) {
		sink = n;
		return unlikely_path(n) + unlikely_path(n + 1);
	}
	return leaf(n);
}
static NOINLINE int guarded(int n)
{
	char text[40];

	for (int i = 0; i < 39; i++)
		text[i] = (char)('a' + n);
	__asm__ volatile("" ::: "memory");
	return leaf(text[n]);
}
static NOINLINE int realigned_and_variable(int n)
{
	volatile long v[4] __attribute__((aligned(128)));
	volatile char buf[n + 8];

	v[n & 3] = n;
	buf[n] = 3;
	return leaf((int)v[n & 3]) + buf[n];
}

/* ---- another task ---- */
extern void ctx_switch_asm(uint64_t *save_sp, uint64_t new_sp);

static NOINLINE void go_to(task_t *to)
{
	task_t *from = running_task;

	running_task = to;
	ctx_switch_asm((uint64_t *)&from->sp, (uint64_t)to->sp);
	sink++; /* no tail call: this function is in the trace */
}
static NOINLINE int b_waits(int n)
{
	go_to(&task_a);
	return n + 1;
}
static NOINLINE int b_works(int n)
{
	volatile char buf[n];

	buf[0] = 1;
	return b_waits(n) + buf[0];
}
/* With filling before it, which code compiled for speed nearly always has:
 * right behind a call that does not return, its address would look like the
 * return address of that call. */
static NOINLINE __attribute__((patchable_function_entry(2, 2)))
void task_b_main(void)
{
	for (;;)
		sink += b_works(24);
}

static NOINLINE void deepest(void)
{
	dump_stack();
	ops->saved_n = (int)stack_trace_save(ops->saved, 16, 0);
}
static NOINLINE void middle(int n)
{
	volatile char buf[n];

	buf[0] = 0;
	deepest();
	sink += buf[0];
}

static NOINLINE int everything(void)
{
	static int (*const f[])(int) = {
		leaf,	       recursion,     variable_size,
		allocates,     aligned_locals, big_frame,
		pushes_arguments, calls_last,  pushes_flags,
		has_cold_part, guarded,	       realigned_and_variable,
	};
	struct big b = { .v = { 1, 2, 3 } };
	int r = saves_all(1, 2, 3, 4);

	r += by_pointer(f, sizeof(f) / sizeof(f[0]));
	for (int i = 0; i < 7; i++)
		r += by_case(i);
	r += recursion(20);
	middle(40);
	r += has_cold_part(3) + with_varargs(5, 1, 2, 3, 4, 5);
	b = by_value(b, 5);
	r += (int)b.v[5];
	go_to(&task_b);
	r += leaf(r);
	go_to(&task_b);
	return r;
}

/* The first function of a thread: nobody called it, and it does not return. */
static void NOINLINE thread_main(void)
{
	ops->result = everything();
	for (;;)
		__asm__ volatile("hlt");
}

static NOINLINE int walk(const uint64_t *regs, uint64_t (*out)[3], int max,
			 int *error)
{
	struct unwind_state s;
	uint64_t sp = regs[20];
	int n = 0;

	/* the other task while the switch is between the two */
	unwind_start_regs(&s,
			  sp > (uint64_t)ops->stack_b &&
					  sp <= (uint64_t)ops->stack_b +
							STACK_BYTES ?
				  &task_b :
				  &task_a,
			  regs);
	while (n < max && unwind_next(&s)) {
		out[n][0] = s.ip;
		out[n][1] = s.sp;
		out[n][2] = s.bp;
		n++;
	}
	*error = !s.done || s.error;
	return n;
}
static void show_sleeping(void)
{
	show_trace_task(&task_b);
}

void kernel_main(struct unwind_ops *o)
{
	uint64_t *sp = (uint64_t *)(o->stack_b + STACK_BYTES);

	ops = o;
	task_a.kthread_stack = (uint64_t)o->stack_a;
	task_a.kthread_stack_size = STACK_BYTES;
	task_b.kthread_stack = (uint64_t)o->stack_b;
	task_b.kthread_stack_size = STACK_BYTES;
	running_task = &task_a;
	/* as sched_add_task() builds it; the trap flag is on in RFLAGS */
	*--sp = 0;
	*--sp = (uint64_t)task_b_main;
	*--sp = 0x302;
	for (int i = 0; i < 6; i++)
		*--sp = 0;
	task_b.sp = (void *)sp;
	o->entry = thread_main;
	o->walk = walk;
	o->in_text = kernel_text_address;
	o->sleeping = show_sleeping;
	o->broken = show_trace_regs;
	o->text_start = (uint64_t)kernel_text_start;
	o->text_end = (uint64_t)kernel_text_end;
}

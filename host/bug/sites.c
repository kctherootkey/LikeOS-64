/*
 * A small kernel for test-bug.sh: every kind of BUG and WARN and the checks
 * of the context, compiled with the kernel's flags and linked by its linker
 * script, with the kernel's own handler for them.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include <kernel/uapi/types.h>
#define OPS_KERNEL
#include "ops.h"

#include <kernel/dev/rand/random.h>
#include <kernel/hal/lapic.h>
#include <kernel/io/console.h>
#include <kernel/io/pointer.h>
#include <kernel/ke/interrupt.h>
#include <kernel/ke/percpu.h>
#include <kernel/ke/sched.h>
#include <kernel/ke/smp.h>
#include <kernel/ke/unwind.h>
#include <kernel/ke/vdso.h>
#include <kernel/mm/memory.h>
#include <kernel/mm/rwsem.h>
#include <kernel/uapi/bug.h>

#define NOINLINE __attribute__((noinline, noclone))

static struct bug_ops *ops;
extern volatile int g_might_sleep_armed; /* stack_guard.c */
static volatile int nested;
static volatile int sink;

/* ---- what the kernel's files need ---- */
int g_percpu_ready = 1;
volatile uint32_t g_smp_up_mode;
uint32_t percpu_get_online_count(void)
{
	return 0;
}
percpu_t *percpu_get(uint32_t cpu)
{
	(void)cpu;
	return NULL;
}
task_t *sched_task_by_canary(uint64_t canary)
{
	(void)canary;
	return NULL;
}
void sched_yield_in_kernel(void)
{
}
task_t *sched_current(void)
{
	return this_cpu()->current_task;
}
cred_t *current_cred(void)
{
	return &sched_current()->cred;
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
/* Nobody else is stopped here, and no process asked about. */
void report_no_more(void);
void report_no_more(void)
{
	__builtin_trap();
}
#define NEVER(name) \
	__asm__(".globl " #name "\n" #name " = report_no_more")
NEVER(sched_is_smp);
NEVER(smp_halt_others);
NEVER(lapic_send_nmi);
NEVER(vdso_region_name);
NEVER(mm_read_trylock);
NEVER(mm_read_unlock);
const uint8_t vdso_image_start[1], vdso_image_end[1];
uint64_t g_direct_map_bytes;
void mm_memset(void *to, int v, size_t n)
{
	for (size_t i = 0; i < n; i++)
		((volatile uint8_t *)to)[i] = (uint8_t)v;
}
uint64_t lapic_get_tsc_freq(void)
{
	return ops->tsc_hz;
}
void console_break_lock(void)
{
}
void console_hold_flush(void)
{
	__atomic_fetch_add(&ops->held, 1, __ATOMIC_RELAXED);
}
void console_release_flush(void)
{
	if (__atomic_sub_fetch(&ops->held, 1, __ATOMIC_RELAXED) <= 0)
		__atomic_fetch_add(&ops->drawn, 1, __ATOMIC_RELAXED);
}
void console_set_color(uint8_t fg, uint8_t bg)
{
	(void)fg;
	(void)bg;
}
int random_get_bytes(void *buf, size_t len, int blocking)
{
	(void)blocking;
	for (size_t i = 0; i < len; i++)
		((uint8_t *)buf)[i] = (uint8_t)(i * 7);
	return 0;
}
uint64_t vmalloc_random(void);
uint64_t vmalloc_random(void)
{
	return 0;
}
uint64_t siphash_2_4(const uint8_t key[16], const void *data, size_t len)
{
	return *(const uint64_t *)data * 0x9E3779B97F4A7C15ULL + key[1] + len;
}

static NOINLINE int warn_while_printing(void)
{
	return WARN_ON(nested);
}

int kvprintf_log(const char *format, va_list args)
{
	char line[1024];
	int n = kvsnprintf(line, sizeof(line), format, args);

	/* the console itself has something to complain about */
	if (nested)
		warn_while_printing();
	ops->print(line);
	if (ops->held <= 0)
		__atomic_fetch_add(&ops->drawn, 1, __ATOMIC_RELAXED);
	return n;
}
int kprintf(const char *format, ...)
{
	va_list args;
	int n;

	__builtin_va_start(args, format);
	n = kvprintf_log(format, args);
	__builtin_va_end(args);
	return n;
}

/* ---- the sites ---- */
static NOINLINE int warn_on(int x)
{
	return WARN_ON(x > 5);
}
static NOINLINE int warn_on_once(int x)
{
	return WARN_ON_ONCE(x > 5);
}
static NOINLINE int warn_format(int x)
{
	return WARN(x > 5, "x is %d, not %s, at %#llx", x, "five",
		    0x123456789ULL + (unsigned)x);
}
static NOINLINE int warn_once(int x)
{
	return WARN_ONCE(x > 5, "only once: %d", x);
}
static NOINLINE int warn_newline(int x)
{
	return WARN(x > 5, "with its own newline %d\n", x);
}
static NOINLINE int warn_ratelimit(int x)
{
	return WARN_RATELIMIT(x > 5, "limited %d", x);
}
static NOINLINE int warn_taint(int x)
{
	return WARN_TAINT(x > 5, 1, "tainted %d", x) +
	       WARN_TAINT_ONCE(x > 6, 1, "tainted once %d", x);
}
/* The condition is evaluated once, and its value can be used anywhere. */
static NOINLINE int values(int x)
{
	int calls = 0, r = 0;

	if (WARN_ON(calls++ == 0 && x > 5))
		r |= 1;
	r |= WARN_ON_ONCE(calls++ == 1 && x > 5) << 1;
	r |= WARN(calls++ == 2 && x > 5, "third") ? 4 : 0;
	r |= WARN_ON((uint64_t)x << 40) ? 8 : 0; /* not cut to an int */
	r |= WARN_ON(ops) ? 16 : 0; /* a pointer */
	return calls == 3 ? r : -1;
}
static NOINLINE int refcounts(int x)
{
	refcount_t r = REFCOUNT_INIT(x);

	refcount_inc(&r);
	return refcount_read(&r);
}
static NOINLINE int bug(int x)
{
	if (x)
		BUG();
	return 1;
}
static NOINLINE int bug_on(int x)
{
	BUG_ON(x == 7);
	return 1;
}
/* An invalid instruction that is nobody's site. */
static NOINLINE int stray(void)
{
	__asm__ volatile("ud2");
	return 1;
}
static NOINLINE int nested_warning(int x)
{
	int r;

	nested = 1;
	r = WARN_ON(x);
	nested = 0;
	return r;
}

/* All registers are loaded before the UD2 and stored behind it. */
uint64_t regs_in[16], regs_out[16];
int registers(void);
#define EACH(op)                                                           \
	op("rax", 0) op("rbx", 1) op("rcx", 2) op("rdx", 3) op("rsi", 4)   \
	op("rdi", 5) op("rbp", 6) op("r8", 7) op("r9", 8) op("r10", 9)     \
	op("r11", 10) op("r12", 11) op("r13", 12) op("r14", 13)            \
	op("r15", 14)
#define LOAD(reg, n) "movq regs_in+8*" #n "(%rip), %" reg "\n\t"
#define STORE(reg, n) "movq %" reg ", regs_out+8*" #n "(%rip)\n\t"
#define PUSH(reg)                                                          \
	"pushq %" reg "\n\t.cfi_adjust_cfa_offset 8\n\t"                   \
	".cfi_rel_offset %" reg ", 0\n\t"
#define POP(reg)                                                           \
	"popq %" reg "\n\t.cfi_adjust_cfa_offset -8\n\t"                   \
	".cfi_restore %" reg "\n\t"
__asm__(".text\n\t.type registers, @function\nregisters:\n\t.cfi_startproc\n\t"
	PUSH("rbx") PUSH("rbp") PUSH("r12") PUSH("r13") PUSH("r14") PUSH("r15")
	"pushq regs_in+8*15(%rip)\n\t.cfi_adjust_cfa_offset 8\n\t"
	"popfq\n\t.cfi_adjust_cfa_offset -8\n\t"
	EACH(LOAD)
	"1:\tud2\n\t"
	EACH(STORE)
	"pushfq\n\t.cfi_adjust_cfa_offset 8\n\t"
	"popq regs_out+8*15(%rip)\n\t.cfi_adjust_cfa_offset -8\n\t"
	"cld\n\t"
	POP("r15") POP("r14") POP("r13") POP("r12") POP("rbp") POP("rbx")
	"movl $1, %eax\n\tret\n\t.cfi_endproc\n\t"
	".size registers, . - registers\n\t"
	".pushsection __bug_table, \"aw\"\n\t"
	".long 1b - ., registers_file - ., registers_none - .\n\t"
	".short 77, 1\n\t.popsection\n\t"
	".pushsection .rodata\nregisters_file:\t.asciz \"by-hand\"\n"
	"registers_none:\t.asciz \"\"\n\t.popsection\n");

/* ---- the context ---- */
static NOINLINE int sleeps(void)
{
	might_sleep();
	return 1;
}
static NOINLINE int sleeps_if(int x)
{
	might_sleep_if(x > 5);
	return 1;
}
static NOINLINE int does_not_sleep(void)
{
	cant_sleep();
	return 1;
}
static NOINLINE int non_block(void)
{
	non_block_start();
	sleeps();
	non_block_end();
	return 1;
}
static spinlock_t lock = SPINLOCK_INIT("test");
static NOINLINE int held(void)
{
	spin_lock(&lock);
	lockdep_assert_held(&lock);
	spin_unlock(&lock);
	return 1;
}
static NOINLINE int not_held(void)
{
	lockdep_assert_held(&lock);
	return 1;
}
static NOINLINE int sleeps_with_lock(void)
{
	spin_lock(&lock);
	sleeps();
	spin_unlock(&lock);
	sleeps();
	return 1;
}
static NOINLINE int others_lock(void)
{
	percpu_t *cpu = this_cpu();
	task_t *me = cpu->current_task;

	spin_lock(&lock);
	cpu->current_task = (task_t *)ops->tasks + 7;
	lockdep_assert_held(&lock);
	cpu->current_task = me;
	spin_unlock(&lock);
	return 1;
}
/* What the predicates say, one bit for each. */
static NOINLINE int context(void)
{
	return in_atomic() << 0 | in_interrupt() << 1 | in_hardirq() << 2 |
	       in_nmi() << 3 | in_task() << 4 | preemptible() << 5 |
	       irqs_disabled() << 6;
}
static NOINLINE int in_an_irq(int which)
{
	percpu_t *cpu = this_cpu();
	int r;

	cpu->interrupt_nesting += 1;
	r = which == 9 ? context() : warn_on(which);
	cpu->interrupt_nesting -= 1;
	return r;
}
static NOINLINE int in_an_nmi(int which)
{
	percpu_t *cpu = this_cpu();
	int r;

	cpu->interrupt_nesting += NMI_NESTING;
	r = which == 9 ? context() : warn_on(which);
	cpu->interrupt_nesting -= NMI_NESTING;
	return r;
}

static NOINLINE int go_to_site(int which, int x)
{
	switch (which) {
	case T_WARN_ON: return warn_on(x);
	case T_WARN_ON_ONCE: return warn_on_once(x);
	case T_WARN: return warn_format(x);
	case T_WARN_ONCE: return warn_once(x);
	case T_WARN_NEWLINE: return warn_newline(x);
	case T_WARN_RATELIMIT: return warn_ratelimit(x);
	case T_WARN_TAINT: return warn_taint(x);
	case T_VALUES: return values(x);
	case T_REFCOUNT: return refcounts(x);
	case T_BUG: return bug(x);
	case T_BUG_ON: return bug_on(x);
	case T_STRAY: return stray();
	case T_NESTED: return nested_warning(x);
	case T_REGISTERS: return registers();
	case T_MIGHT_SLEEP: return sleeps();
	case T_MIGHT_SLEEP_IF: return sleeps_if(x);
	case T_CANT_SLEEP: return does_not_sleep();
	case T_NON_BLOCK: return non_block();
	case T_HELD: return held();
	case T_NOT_HELD: return not_held();
	case T_SPIN_SLEEP: return sleeps_with_lock();
	case T_OTHERS_LOCK: return others_lock();
	case T_CONTEXT:
		if (x & 1)
			percpu_preempt_disable();
		x = x & 1 ? context() : context() | 0x100;
		if (!(x & 0x100))
			percpu_preempt_enable();
		return x & 0xff;
	case T_IN_IRQ: return in_an_irq(x);
	case T_IN_NMI: return in_an_nmi(x);
	}
	return -1;
}

static NOINLINE int site(int which, int x)
{
	int r = go_to_site(which, x);

	sink = r; /* no tail call: this function is in every trace */
	return r;
}

static void cpu_init(void *area, int cpu, void *stack, unsigned long size)
{
	percpu_t *p = area;
	task_t *t = (task_t *)ops->tasks + cpu;

	p->self = p;
	p->stack_canary = 0x5AFE00 + (uint64_t)cpu;
	p->cpu_id = (uint32_t)cpu;
	p->current_task = t;
	t->id = t->tgid = 40 + cpu;
	t->kthread_stack = (uint64_t)stack;
	t->kthread_stack_size = size;
	kstrcpy(t->comm, "tester");
}
static int counters(void *area)
{
	percpu_t *p = area;

	return p->preempt_count + p->interrupt_nesting;
}

void kernel_main(struct bug_ops *o)
{
	static task_t tasks[8];

	ops = o;
	o->tasks = tasks;
	o->trap = handle_bug_trap;
	o->site = site;
	o->cpu_init = cpu_init;
	o->counters = counters;
	o->armed = &g_might_sleep_armed;
	o->regs_in = regs_in;
	o->regs_out = regs_out;
	pointer_hash_init();
}

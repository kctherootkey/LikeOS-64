// LikeOS -- stack traces: which stacks there are, and printing
//
// See unwind.h.  Called from crash reports, from an NMI, and before most of
// the kernel is there: no locks besides the console's own, no allocation.
//
// Copyright (C) 2026 The LikeOS Project

#include <kernel/io/console.h>
#include <kernel/ke/interrupt.h>
#include <kernel/ke/kallsyms.h>
#include <kernel/ke/percpu.h>
#include <kernel/ke/sched.h>
#include <kernel/ke/unwind.h>
#include <kernel/mm/memory.h>

/* A trace longer than this is a recursion. */
#define TRACE_MAX 64
/* So many possible return addresses are shown where the walk gave up. */
#define TRACE_MAX_GUESSES 16
/* How far a stack that is not one of ours is followed. */
#define TRACE_MAPPED_MAX (64 * 1024ULL)

static __no_stack_protector int within(uint64_t sp, uint64_t base,
				       uint64_t size, uint64_t *lo,
				       uint64_t *hi)
{
	if (!base || sp <= base || sp > base + size)
		return 0;
	*lo = base;
	*hi = base + size;
	return 1;
}

/* A task's own stack, and the page below it, which is there to be hit when
 * the stack is full: a trace from inside it can still read the callers. */
static __no_stack_protector int within_task(uint64_t sp, uint64_t base,
					    uint64_t size, uint64_t *lo,
					    uint64_t *hi)
{
	if (base && sp <= base && base - sp < PAGE_SIZE) {
		*lo = base;
		*hi = base + size;
		return 1;
	}
	return within(sp, base, size, lo, hi);
}

__no_stack_protector int stack_bounds(uint64_t sp, struct task *task,
				      uint64_t *lo, uint64_t *hi)
{
	uint64_t base, size, page;

	if (task &&
	    (within_task(sp, (uint64_t)task->kernel_stack_base,
			 KERNEL_STACK_SIZE, lo, hi) ||
	     within_task(sp, task->kthread_stack, task->kthread_stack_size,
			 lo, hi)))
		return STACK_KNOWN;
	if (interrupt_stack_bounds(sp, lo, hi))
		return STACK_KNOWN;
	mm_init_stack_bounds(&base, &size);
	if (within(sp, base, size, lo, hi))
		return STACK_KNOWN;

	/* The boot loader's stack, or one a processor starts on.  Low
	 * addresses belong to the kernel only while everything is still
	 * mapped at its physical address. */
	if (sp < 0x1000 || (sp & 7))
		return STACK_NONE;
	if (sp < 0xffff800000000000ULL &&
	    (this_cpu_early() || sp >= 0x0000800000000000ULL))
		return STACK_NONE;
	page = (sp - 1) & ~0xfffULL;
	*lo = page;
	*hi = page;
	while (*hi - page < TRACE_MAPPED_MAX && mm_user_addr_mapped(*hi, 1))
		*hi += 0x1000;
	return *hi > page ? STACK_MAPPED : STACK_NONE;
}

__no_stack_protector void unwind_start_sleeping(struct unwind_state *s,
						struct task *task)
{
	/* What ctx_switch_asm left there: R15, R14, R13, R12, RBX, RBP,
	 * RFLAGS and the return address. */
	const uint64_t *sp = (const uint64_t *)task->sp;

	unwind_start_at(s, task, 0, (uint64_t)sp, 0);
	s->exact = 0;
	if (s->known != STACK_KNOWN || s->stack_hi - (uint64_t)sp < 64) {
		s->done = s->error = 1;
		return;
	}
	s->ip = sp[7];
	s->bp = sp[5];
	s->sp = (uint64_t)(sp + 8);
	s->exact = !unwind_after_call(s->ip); /* it has not run yet */
	if (!kernel_text_address(s->ip))
		s->done = s->error = 1;
}

static __no_stack_protector struct task *trace_current(void)
{
	return read_gs_base_msr() ? sched_current() : NULL;
}

/* No plain number, unless the address is nobody's: a trace is printed by a
 * kernel that goes on as well, and those numbers say where it is. */
static __no_stack_protector void trace_line(uint64_t ip, int exact,
					    const char *mark)
{
	if (exact)
		kprintf(" %s%pS\n", mark, (void *)ip);
	else
		kprintf(" %s%pB\n", mark, (void *)ip);
}

/* The walk came to an end it should not have: what else on this stack looks
 * like the return address of a call.  Some are left over from calls that
 * returned long ago, hence the question mark. */
static __no_stack_protector void trace_guess(const struct unwind_state *s)
{
	unsigned int shown = 0;
	uint64_t from = s->sp > s->stack_lo ? s->sp : s->stack_lo;

	for (uint64_t at = (from + 7) & ~7ULL;
	     at + 8 <= s->stack_hi && shown < TRACE_MAX_GUESSES; at += 8) {
		uint64_t v = *(const volatile uint64_t *)at;

		if (!unwind_after_call(v))
			continue;
		trace_line(v, 0, "? ");
		shown++;
	}
}

__no_stack_protector void show_trace(struct unwind_state *s)
{
	unsigned int n = 0;

	kprintf("Call Trace:\n");
	if (s->known == STACK_KNOWN && s->sp <= s->stack_lo)
		kprintf(" (stack overflow)\n");
	if (s->done && s->user_regs)
		return;
	if (!s->done) {
		do {
			trace_line(s->ip, s->exact, "");
		} while (++n < TRACE_MAX && unwind_next(s));
	}
	if (!s->done)
		kprintf(" ...\n");
	else if (s->error && s->known == STACK_KNOWN)
		trace_guess(s);
}

__no_stack_protector void dump_stack(void)
{
	struct unwind_state s;

	unwind_start_here(&s, trace_current());
	unwind_next(&s);
	show_trace(&s);
}

__no_stack_protector void show_trace_regs(const uint64_t *regs)
{
	struct unwind_state s;

	unwind_start_regs(&s, trace_current(), regs);
	show_trace(&s);
}

__no_stack_protector void show_trace_task(struct task *task)
{
	struct unwind_state s;

	unwind_start_sleeping(&s, task);
	show_trace(&s);
}

__no_stack_protector unsigned int
stack_trace_save(uint64_t *out, unsigned int max, unsigned int skip)
{
	struct unwind_state s;
	unsigned int n = 0;

	unwind_start_here(&s, trace_current());
	while (n < max && unwind_next(&s)) {
		if (skip) {
			skip--;
			continue;
		}
		out[n++] = s.ip;
	}
	return n;
}

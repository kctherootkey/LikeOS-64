// LikeOS -- stack traces: the walk from a function to its caller
//
// See unwind.h.  Everything here must work in an NMI and on a broken stack:
// no locks, no allocation, and no stack protector, whose reference value may
// not be there yet (before the per-CPU area) or may be what is broken.
//
// Copyright (C) 2026 The LikeOS Project

#include <kernel/ke/kallsyms.h>
#include <kernel/ke/unwind.h>

extern const uint8_t __orc_unwind_ip_start[], __orc_unwind_ip_end[];
extern const uint8_t __orc_unwind_start[], __orc_unwind_end[];
extern const uint8_t kernel_text_start[];

/* The frame the interrupt entry stores (interrupt.asm): 15 registers, the
 * vector, the error code, and what the processor pushed. */
enum {
	FRAME_RBP = 8,
	FRAME_RIP = 17,
	FRAME_CS = 18,
	FRAME_RSP = 20,
};

/* From one kernel stack to another at most so often: a task's, an NMI's and
 * the machine check's or double fault's on top. */
#define UNWIND_MAX_SWITCHES 4

/* What holds at the first instruction of any function. */
static const struct orc_rule orc_entry_rule = {
	.sp_off = 8,
	.sp_reg = 7,
	.type = ORC_TYPE_CALL,
};

__no_stack_protector const struct orc_rule *orc_find(uint64_t ip)
{
	const struct orc_header *h = (const void *)__orc_unwind_ip_start;
	const struct orc_rule *rules = (const void *)__orc_unwind_start;
	const uint16_t *ips, *index;
	const uint32_t *first;
	uint32_t lo, hi, low;

	if ((uint64_t)__orc_unwind_ip_end - (uint64_t)h < sizeof(*h) ||
	    h->magic != ORC_MAGIC)
		return NULL;
	ip -= (uint64_t)kernel_text_start;
	if (ip >= h->text_size)
		return NULL;
	first = (const uint32_t *)(h + 1);
	ips = (const uint16_t *)(first + h->blocks + 1);
	index = (const uint16_t *)(rules + h->rules);

	/* every block has an entry at its first byte */
	lo = first[ip >> ORC_BLOCK_SHIFT];
	hi = first[(ip >> ORC_BLOCK_SHIFT) + 1];
	low = ip & ((1u << ORC_BLOCK_SHIFT) - 1);
	while (hi - lo > 1) {
		uint32_t mid = lo + (hi - lo) / 2;

		if (ips[mid] <= low)
			lo = mid;
		else
			hi = mid;
	}
	return &rules[index[lo]];
}

/* One word of the stack the walk is on. */
static __no_stack_protector int stack_read(const struct unwind_state *s,
					   uint64_t addr, uint64_t *value)
{
	if ((addr & 7) || addr < s->stack_lo || addr >= s->stack_hi ||
	    s->stack_hi - addr < 8)
		return 0;
	*value = *(const volatile uint64_t *)addr;
	return 1;
}

static __no_stack_protector int unwind_end(struct unwind_state *s, int error)
{
	s->done = 1;
	s->error = (uint8_t)error;
	return 0;
}

/* The place of a register, by its DWARF number, in a stored frame. */
static const uint8_t frame_slot[16] = {
	14, 11, 12, 13, 10, 9, 8, FRAME_RSP, 7, 6, 5, 4, 3, 2, 1, 0,
};

static __no_stack_protector void unwind_find_stack(struct unwind_state *s)
{
	s->known = (uint8_t)stack_bounds(s->sp, s->task, &s->stack_lo,
					 &s->stack_hi);
	if (!s->known)
		s->stack_lo = s->stack_hi = 0;
}

__no_stack_protector void unwind_start_at(struct unwind_state *s,
					  struct task *task, uint64_t ip,
					  uint64_t sp, uint64_t bp)
{
	s->ip = ip;
	s->sp = sp;
	s->bp = bp;
	s->task = task;
	s->regs = NULL;
	s->user_regs = NULL;
	s->exact = 1;
	s->done = s->error = 0;
	s->stack_switches = 0;
	unwind_find_stack(s);
}

__no_stack_protector void unwind_start_regs(struct unwind_state *s,
					    struct task *task,
					    const uint64_t *regs)
{
	unwind_start_at(s, task, regs[FRAME_RIP], regs[FRAME_RSP],
			regs[FRAME_RBP]);
	s->regs = regs;
	if (regs[FRAME_CS] & 3) {
		s->user_regs = regs;
		s->done = 1;
	}
}

__no_stack_protector int unwind_next(struct unwind_state *s)
{
	const struct orc_rule *r;
	uint64_t base, ip, sp, bp = s->bp;
	const uint64_t *regs = NULL;

	if (s->done)
		return 0;

	/* A call can be the last instruction of a function: the rule that
	 * counts is the one that held while it ran. */
	r = orc_find(s->exact ? s->ip : s->ip - 1);
	if (!r) {
		/* Interrupted outside of the kernel's code: a call through a
		 * bad pointer.  Nothing has been pushed since. */
		if (!s->exact)
			return unwind_end(s, 1);
		r = &orc_entry_rule;
	}
	if (r->type == ORC_TYPE_END)
		return unwind_end(s, 0);
	if (r->type == ORC_TYPE_NONE)
		return unwind_end(s, 1);

	if (r->sp_reg == 7)
		base = s->sp;
	else if (r->sp_reg == 6)
		base = s->bp;
	else if (s->regs && r->sp_reg < 16)
		base = s->regs[frame_slot[(unsigned)r->sp_reg]];
	else
		return unwind_end(s, 1);
	base += (int64_t)r->sp_off;
	if ((r->flags & ORC_FLAG_INDIRECT) && !stack_read(s, base, &base))
		return unwind_end(s, 1);

	if (r->bp_rule == ORC_BP_CFA) {
		if (!stack_read(s, base + (int64_t)r->bp_off, &bp))
			return unwind_end(s, 1);
	} else if (r->bp_rule == ORC_BP_BP) {
		if (!stack_read(s, s->bp + (int64_t)r->bp_off, &bp))
			return unwind_end(s, 1);
	}

	if (r->type == ORC_TYPE_CALL) {
		sp = base;
		if (!stack_read(s, sp - 8, &ip))
			return unwind_end(s, 1);
		/* A thread's first function has a 0 there. */
		if (!ip)
			return unwind_end(s, 0);
		if (!kernel_text_address(ip - 1))
			return unwind_end(s, 1);
	} else {
		uint64_t cs;

		if (!stack_read(s, base, &ip) ||
		    !stack_read(s, base + 8, &cs) ||
		    !stack_read(s, base + 24, &sp))
			return unwind_end(s, 1);
		if (r->type == ORC_TYPE_REGS) {
			if (!stack_read(s, base - 8 * (FRAME_RIP - FRAME_RBP),
					&bp) ||
			    !stack_read(s, base - 8 * FRAME_RIP, &cs) ||
			    !stack_read(s, base + 8, &cs))
				return unwind_end(s, 1);
			regs = (const uint64_t *)base - FRAME_RIP;
		}
		if (cs & 3) {
			s->user_regs = regs;
			return unwind_end(s, 0);
		}
	}

	/* The caller stands higher on the same stack, or on another one. */
	if (sp > s->stack_lo && sp <= s->stack_hi) {
		if (sp <= s->sp)
			return unwind_end(s, 1);
	} else {
		if (r->type == ORC_TYPE_CALL ||
		    ++s->stack_switches > UNWIND_MAX_SWITCHES)
			return unwind_end(s, 1);
		s->sp = sp;
		/* With no stack to be found nothing more can be read, but the
		 * interrupted code itself is still worth a line. */
		unwind_find_stack(s);
	}
	s->ip = ip;
	s->sp = sp;
	s->bp = bp;
	s->regs = regs;
	/* A return address with no call before it was put there by hand: a
	 * task that has not run yet begins at it. */
	s->exact = r->type != ORC_TYPE_CALL || !unwind_after_call(ip);
	return 1;
}

__no_stack_protector int unwind_after_call(uint64_t addr)
{
	const uint8_t *p = (const uint8_t *)addr;

	if (!kernel_text_address(addr - 8) || !kernel_text_address(addr))
		return 0;
	if (p[-5] == 0xe8)
		return 1;
	/* call through a register or memory: FF /2 with 0 to 5 bytes behind */
	for (int n = 2; n <= 7; n++)
		if (p[-n] == 0xff && (p[-n + 1] & 0x38) == 0x10)
			return 1;
	return 0;
}

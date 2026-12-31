// LikeOS -- stack traces
//
// The walk itself (unwind.c) needs no frame pointers: for every instruction
// of the kernel a table says where the return address is and where the
// caller's RBP was saved.  host/orcgen.py makes the table when the kernel is
// linked.  A trace goes through interrupts, exceptions, NMIs and from one
// stack to the next, up to the entry from user mode or the thread's start.
//
// Usable from any context.  Nothing is read that is not on a known stack, or
// at least mapped, so a trace never faults, whatever state the stack is in.
//
// Copyright (C) 2026 The LikeOS Project

#ifndef _KERNEL_UNWIND_H_
#define _KERNEL_UNWIND_H_

#include <kernel/uapi/types.h>

struct task;

/* ---- the table (the same numbers are in host/orcgen.py, orc.inc and
 *      orc_hint.h) ---- */

#define ORC_MAGIC 0x43524F4Cu
#define ORC_BLOCK_SHIFT 16

struct orc_header {
	uint32_t magic;
	uint32_t text_size;
	uint32_t blocks;
	uint32_t entries;
	uint32_t rules;
	/* followed by u32 first[blocks + 1], u16 ip[entries] */
};

struct orc_rule {
	int16_t sp_off;
	int16_t bp_off;
	uint8_t sp_reg; /* the register's DWARF number: 6 RBP, 7 RSP */
	uint8_t bp_rule;
	uint8_t type;
	uint8_t flags;
};

enum orc_type {
	/* nothing is known */
	ORC_TYPE_NONE = 0,
	/* the caller's RSP is sp_reg + sp_off, the return address below it */
	ORC_TYPE_CALL = 1,
	/* interrupted code: its RIP lies at sp_reg + sp_off, the end of a
	 * full register frame */
	ORC_TYPE_REGS = 2,
	/* the same, but only what IRETQ takes is there */
	ORC_TYPE_IRET = 3,
	/* nobody called this */
	ORC_TYPE_END = 4,
};

enum orc_bp_rule {
	ORC_BP_SAME = 0, /* RBP is still the caller's */
	ORC_BP_CFA = 1, /* saved at (what sp_reg + sp_off says) + bp_off */
	ORC_BP_BP = 2, /* saved at RBP + bp_off */
};

/* sp_reg + sp_off is where the value is stored, not the value */
#define ORC_FLAG_INDIRECT 1

/* ---- the walk ---- */

struct unwind_state {
	uint64_t ip;
	uint64_t sp;
	uint64_t bp;
	/* the stack sp is on, and the task whose stacks are looked at */
	uint64_t stack_lo;
	uint64_t stack_hi;
	struct task *task;
	/* the full registers of the current function, when it was interrupted;
	 * NULL otherwise */
	const uint64_t *regs;
	/* ip is the instruction itself, not the one a call returns to */
	uint8_t exact;
	/* the walk ended; error: not where a stack begins */
	uint8_t done;
	uint8_t error;
	/* it ended at the entry from user mode; this is the register frame */
	const uint64_t *user_regs;
	/* what stack_bounds() said about the stack */
	uint8_t known;
	uint8_t stack_switches;
};

/* What the state is before the first frame.  `regs' is a frame as the
 * interrupt entry stores it (kernel mode). */
void unwind_start_regs(struct unwind_state *s, struct task *task,
		       const uint64_t *regs);
/* A task that is not running. */
void unwind_start_sleeping(struct unwind_state *s, struct task *task);
void unwind_start_at(struct unwind_state *s, struct task *task, uint64_t ip,
		     uint64_t sp, uint64_t bp);

/* The current function itself, from where this stands. */
#define unwind_start_here(s, task)                                         \
	do {                                                               \
		uint64_t __ip, __sp, __bp;                                 \
		__asm__ volatile("movq %%rsp, %1\n\t"                      \
				 "movq %%rbp, %2\n\t"                      \
				 "leaq 1f(%%rip), %0\n"                    \
				 "1:"                                      \
				 : "=&r"(__ip), "=&r"(__sp), "=&r"(__bp)); \
		unwind_start_at(s, task, __ip, __sp, __bp);                \
	} while (0)

/* Goes to the caller.  0 when there is none (s->done). */
int unwind_next(struct unwind_state *s);

/* The table's rule for an address, or NULL. */
const struct orc_rule *orc_find(uint64_t ip);

/* Could the instruction before this one be a call?  For guessing. */
int unwind_after_call(uint64_t addr);

/* ---- the stacks (stacktrace.c) ---- */

/* The bounds of the stack the stack pointer `sp' belongs to (it equals *hi
 * when the stack is empty). */
enum { STACK_NONE = 0, /* not to be read */
       STACK_KNOWN = 1,
       STACK_MAPPED = 2, /* mapped memory, but no stack this kernel made */
};
int stack_bounds(uint64_t sp, struct task *task, uint64_t *lo, uint64_t *hi);

/* ---- printing ---- */

/* The calls that led to here. */
void dump_stack(void);
/* The calls that led to an interrupted instruction. */
void show_trace_regs(const uint64_t *regs);
/* The calls a sleeping task waits in. */
void show_trace_task(struct task *task);
void show_trace(struct unwind_state *s);

/* The return addresses only; returns their number. */
unsigned int stack_trace_save(uint64_t *out, unsigned int max,
			      unsigned int skip);

#endif /* _KERNEL_UNWIND_H_ */

/*
 * What the small kernel of test-unwind.sh and the program that runs it know
 * of each other.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef UNWIND_OPS_H
#define UNWIND_OPS_H

#ifndef OPS_KERNEL
#include <stdint.h>
#endif

#define STACK_BYTES 65536

struct unwind_ops {
	/* given by the program */
	unsigned char *stack_a, *stack_b;
	void (*print)(const char *text);
	/* given by the kernel */
	void (*entry)(void); /* stepped; ends at a HLT */
	/* from a register frame as interrupt.asm stores it */
	int (*walk)(const uint64_t *regs, uint64_t (*out)[3], int max,
		    int *error);
	int (*in_text)(uint64_t ip);
	void (*sleeping)(void); /* show_trace_task() of the task on stack_b */
	void (*broken)(const uint64_t *regs); /* show_trace_regs() */
	uint64_t saved[16]; /* what stack_trace_save() found */
	int saved_n;
	uint64_t text_start, text_end;
	int result; /* what the stepped code computed */
};

#endif

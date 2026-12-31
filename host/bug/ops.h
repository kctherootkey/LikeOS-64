/*
 * What the small kernel of test-bug.sh and the program that runs it know of
 * each other.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef BUG_OPS_H
#define BUG_OPS_H

#ifndef OPS_KERNEL
#include <stdint.h>
#endif

enum site {
	T_WARN_ON, T_WARN_ON_ONCE, T_WARN, T_WARN_ONCE, T_WARN_NEWLINE,
	T_WARN_RATELIMIT, T_WARN_TAINT, T_VALUES, T_REFCOUNT,
	T_BUG, T_BUG_ON, T_STRAY,
	T_NESTED, T_REGISTERS,
	T_MIGHT_SLEEP, T_MIGHT_SLEEP_IF, T_CANT_SLEEP, T_NON_BLOCK,
	T_HELD, T_NOT_HELD, T_SPIN_SLEEP, T_OTHERS_LOCK,
	T_CONTEXT, T_IN_IRQ, T_IN_NMI,
	T_COUNT
};

struct bug_ops {
	/* given by the program */
	void (*print)(const char *text);
	unsigned long tsc_hz; /* the clock, as the kernel is told */
	void *tasks; /* room for eight tasks */
	/* given by the kernel */
	int (*trap)(uint64_t *regs);
	int (*site)(int which, int arg);
	/* GS points to the area */
	void (*cpu_init)(void *area, int cpu, void *stack, unsigned long size);
	int (*counters)(void *area); /* all of them, added up */
	volatile int *armed; /* might_sleep() reports */
	uint64_t *regs_in, *regs_out; /* T_REGISTERS: rax rbx rcx rdx rsi rdi
					 rbp r8 ... r15, flags */
	int held; /* the screen waits for the end of a report */
	int drawn; /* how often it was drawn */
};

#endif

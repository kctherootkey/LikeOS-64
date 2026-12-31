/*
 * The kernel's side of kentry.c's stack traces: this file sees the kernel's
 * headers, that one the C library's.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include <kernel/ke/kallsyms.h>
#include <kernel/ke/unwind.h>

int kentry_stack(uint64_t sp, uint64_t *lo, uint64_t *hi);
int in_text(uint64_t ip);
int walk(uint64_t ip, uint64_t sp, uint64_t bp, uint64_t (*out)[3], int max,
	 int *error);

/* the test has no symbols of the kernel's */
const uint8_t __kallsyms_start[1], __kallsyms_end[1], kernel_end[1];

int stack_bounds(uint64_t sp, struct task *task, uint64_t *lo, uint64_t *hi)
{
	(void)task;
	return kentry_stack(sp, lo, hi) ? STACK_KNOWN : STACK_NONE;
}

int in_text(uint64_t ip)
{
	return kernel_text_address(ip);
}

int walk(uint64_t ip, uint64_t sp, uint64_t bp, uint64_t (*out)[3], int max,
	 int *error)
{
	struct unwind_state s;
	int n = 0;

	unwind_start_at(&s, NULL, ip, sp, bp);
	while (n < max && unwind_next(&s)) {
		out[n][0] = s.ip;
		out[n][1] = s.sp;
		out[n][2] = s.bp;
		n++;
	}
	*error = !s.done || s.error;
	return n;
}

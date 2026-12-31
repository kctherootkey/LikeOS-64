/*
 * The true chain of calls, for the tests of kernel/ke/unwind.c: kept by the
 * handler of the single steps, which sees every CALL and every RET.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef SHADOW_H
#define SHADOW_H

#include <stdint.h>
#include <stdio.h>
#include <sys/ucontext.h>

/* What led to the current instruction, the latest last: where it goes on
 * after each call and each interruption, with the RSP and RBP it had. */
struct frame {
	uint64_t ip, sp, bp;
	int interrupted;
};
struct shadow {
	struct frame f[128];
	int depth;
	int at_call; /* the instruction being executed is a call */
};

static void shadow_push(struct shadow *s, uint64_t ip, uint64_t sp,
			uint64_t bp, int interrupted)
{
	if (s->depth < 128)
		s->f[s->depth++] = (struct frame){ ip, sp, bp, interrupted };
}

/* The instruction announced by shadow_next() has run. */
static void shadow_step(struct shadow *s, const greg_t *g)
{
	uint64_t sp = (uint64_t)g[REG_RSP];

	if (s->at_call)
		shadow_push(s, *(uint64_t *)sp, sp + 8, (uint64_t)g[REG_RBP],
			    0);
	s->at_call = 0;
	while (s->depth && !s->f[s->depth - 1].interrupted &&
	       s->f[s->depth - 1].sp <= sp)
		s->depth--;
}

static void shadow_next(struct shadow *s, const greg_t *g)
{
	const uint8_t *ip = (const uint8_t *)g[REG_RIP];

	if (*ip == 0x3E)
		ip++;
	if (*ip == 0x41)
		ip++;
	s->at_call = *ip == 0xE8 || (*ip == 0xFF && (ip[1] & 0x38) == 0x10);
}

/* Compares a walk with the truth: 1 when it is right, else why not in msg.
 * `missing': so many of the outermost may have been left out. */
static int shadow_compare(const struct shadow *s, uint64_t ip,
			  uint64_t (*got)[3], int n, int error, int missing,
			  char *msg, size_t size)
{
	if ((n != s->depth && n != s->depth - missing) || error) {
		snprintf(msg, size,
			 "trace from %#llx: %d callers%s instead of %d",
			 (unsigned long long)ip, n,
			 error ? " and an error" : "", s->depth);
		return 0;
	}
	for (int i = 0; i < n; i++) {
		const struct frame *f = &s->f[s->depth - 1 - i];

		if (got[i][0] == f->ip && got[i][1] == f->sp &&
		    got[i][2] == f->bp)
			continue;
		snprintf(msg, size,
			 "trace from %#llx: caller %d is %#llx/%#llx/%#llx instead of %#llx/%#llx/%#llx",
			 (unsigned long long)ip, i + 1,
			 (unsigned long long)got[i][0],
			 (unsigned long long)got[i][1],
			 (unsigned long long)got[i][2],
			 (unsigned long long)f->ip, (unsigned long long)f->sp,
			 (unsigned long long)f->bp);
		return 0;
	}
	return 1;
}

#endif

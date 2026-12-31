/*
 * Goes through the disassembly of the whole kernel and compares the unwind
 * table with what the instructions do to the stack pointer:
 *
 *   - every instruction has a rule;
 *   - PUSH, POP, SUB and ADD change the distance to the return address by
 *     just so much, and nothing else changes it;
 *   - both ends of a jump have the same distance;
 *   - at a RET the return address is on top.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "../ksyms/kimage.h"

#include <ctype.h>
#include <string.h>

#include <kernel/ke/unwind.h>

static long bad, unknown, instructions, rets, jumps, steps, noreturns;

/* the test only looks at rules */
int stack_bounds(uint64_t sp, struct task *task, uint64_t *lo, uint64_t *hi)
{
	(void)sp;
	(void)task;
	(void)lo;
	(void)hi;
	return STACK_NONE;
}

static void fail(uint64_t at, const char *text, const char *why)
{
	if (bad++ < 25)
		printf("FAIL %llx %s: %s\n",
		       (unsigned long long)(at + KIMAGE_MOVE), text, why);
}

static int call_rule(const struct orc_rule *r)
{
	return r->type == ORC_TYPE_CALL && !r->flags;
}

/* What the instruction adds to the distance, or -1: not to be told. */
static int effect(const char *op, const char *arg)
{
	const char *sp = strstr(arg, ",%rsp");
	int at_sp = sp && !sp[5];

	if (!strncmp(op, "push", 4))
		return 8;
	if (!strncmp(op, "pop", 3) && strncmp(op, "popcnt", 6))
		return strcmp(arg, "%rsp") ? -8 : -1;
	if (!strncmp(op, "lret", 4))
		return -16;
	if (!strcmp(op, "leave"))
		return -1;
	if (!at_sp || !strncmp(op, "cmp", 3) || !strncmp(op, "test", 4))
		return 0;
	if (!strcmp(op, "sub") && *arg == '$')
		return (int)strtoull(arg + 1, NULL, 0);
	if (!strcmp(op, "add") && *arg == '$')
		return -(int)strtoull(arg + 1, NULL, 0);
	if (!strcmp(op, "lea") && strstr(arg, "(%rsp),%rsp"))
		return -(int)strtoull(arg, NULL, 0);
	return -1;
}

int main(int argc, char **argv)
{
	static char line[4096], text[256];
	const struct orc_rule *before = NULL, *r;
	int change = 0, ends = 0, called = 0;
	uint64_t last = 0;
	FILE *f;

	if (argc != 3 || !(f = fopen(argv[2], "r")))
		return 2;
	kimage_map(argv[1]);
	while (fgets(line, sizeof(line), f)) {
		char *p, *op, *arg, *end;
		uint64_t at;

		if (strncmp(line, "ffffffff", 8)) {
			continue;
		}
		at = strtoull(line, &end, 16) - KIMAGE_MOVE;
		if (*end != ':') { /* a function begins */
			before = NULL;
			continue;
		}
		/* the address, a tab, the instruction */
		op = strchr(end, '\t');
		if (!op)
			continue;
		op++;
		op[strcspn(op, "\n")] = 0;
		snprintf(text, sizeof(text), "%s", op);
		p = strchr(op, '#');
		if (p)
			*p = 0;
		for (size_t n = strlen(op); n && isspace((unsigned char)
							 op[n - 1]);)
			op[--n] = 0;
		for (;;) { /* prefixes */
			size_t n = strcspn(op, " ");

			if (op[n] && (!strncmp(op, "lock ", 5) ||
				      !strncmp(op, "rep", 3) ||
				      !strncmp(op, "notrack ", 8) ||
				      !strncmp(op, "bnd ", 4) ||
				      !strncmp(op, "data16 ", 7) ||
				      !strncmp(op, "cs ", 3)))
				op += n + 1 + strspn(op + n + 1, " ");
			else
				break;
		}
		arg = op + strcspn(op, " ");
		if (*arg) {
			*arg++ = 0;
			arg += strspn(arg, " ");
		}

		instructions++;
		r = orc_find(at);
		if (!r) {
			fail(at, text, "no rule");
			before = NULL;
			continue;
		}
		if (r->type == ORC_TYPE_NONE)
			unknown++;

		if (before && !ends && call_rule(before) && call_rule(r)) {
			int same_reg = before->sp_reg == r->sp_reg;

			if (before->sp_reg == 7 && same_reg && change != -1) {
				steps++;
				if (r->sp_off != before->sp_off + change) {
					/* behind a call that does not return
					 * something else begins */
					if (called)
						noreturns++;
					else
						fail(last, text,
						     "the distance changes in a way the instruction before does not explain");
				}
			} else if (same_reg && change != -1) {
				steps++;
				if (r->sp_off != before->sp_off && !called)
					fail(last, text,
					     "the frame changes");
			} else if (before->sp_reg == 7 && r->sp_reg == 6 &&
				   r->sp_off != before->sp_off) {
				if (called)
					noreturns++;
				else
					fail(last, text,
					     "RBP becomes the frame, but at another distance");
			}
		}
		if (!strncmp(op, "ret", 3)) {
			rets++;
			if (r->type == ORC_TYPE_CALL &&
			    (r->sp_reg != 7 || r->sp_off != 8 ||
			     r->bp_rule != ORC_BP_SAME))
				fail(at, text, "the return address is not on top");
		}
		if (*op == 'j' && isxdigit((unsigned char)*arg)) {
			const struct orc_rule *to = orc_find(
				strtoull(arg, NULL, 16) - KIMAGE_MOVE);

			jumps++;
			if (!to)
				fail(at, text, "a jump out of the code");
			else if (call_rule(r) && call_rule(to) &&
				 (r->sp_reg != to->sp_reg ||
				  r->sp_off != to->sp_off ||
				  r->bp_rule != to->bp_rule ||
				  r->bp_off != to->bp_off))
				fail(at, text,
				     "the other end of the jump has another frame");
		}
		/* filling: what follows is still behind the jump or the call */
		if (!strncmp(op, "nop", 3) ||
		    (!strcmp(op, "xchg") && !strcmp(arg, "%ax,%ax"))) {
			change = 0;
			if (ends || called)
				continue;
		}
		ends = !strncmp(op, "ret", 3) || !strncmp(op, "jmp", 3) ||
		       !strcmp(op, "ud2") || !strcmp(op, "hlt");
		called = !strncmp(op, "call", 4);
		change = effect(op, arg);
		before = r;
		last = at;
	}
	printf("%ld instructions, %ld steps and %ld jumps compared, %ld returns\n",
	       instructions, steps, jumps, rets);
	printf("%ld without a caller to find, %ld calls that do not return, %ld failed\n",
	       unknown, noreturns, bad);
	if (instructions < 1000000 || rets < 10000 || unknown > 400)
		bad++;
	return bad != 0;
}

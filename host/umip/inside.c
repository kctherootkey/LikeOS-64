/*
 * The kernel's side of test-umip.sh: kernel/ke/umip.c as it is, and what only
 * the kernel's headers can say.  The instructions of its own that a program
 * may not use trap into test.c.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "../../kernel/ke/umip.c"

int test_decode(const uint8_t *b, unsigned int n, const uint64_t *regs,
		uint64_t out[6]);
void test_gs(uint64_t base);
extern const uint64_t test_task_size;
const uint64_t test_task_size = TASK_SIZE;

static task_t task = { .id = 7, .comm = "prog" };
static uint64_t gs_now;

task_t *sched_current(void)
{
	return &task;
}

/* The base is in the processor until somebody asks. */
void task_user_gs_sync(task_t *t)
{
	t->gs_base = gs_now;
}

void test_gs(uint64_t base)
{
	gs_now = base;
	task.gs_base = ~base;
}

int test_decode(const uint8_t *b, unsigned int n, const uint64_t *regs,
		uint64_t out[6])
{
	struct umip_insn in;

	if (!umip_decode(b, n, regs, &in))
		return 0;
	out[0] = in.what;
	out[1] = in.len;
	out[2] = in.size;
	out[3] = in.seg;
	out[4] = (uint64_t)(int64_t)in.reg;
	out[5] = in.addr;
	return 1;
}

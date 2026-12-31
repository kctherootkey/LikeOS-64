/*
 * The instructions a processor with UMIP refuses to a program.  See umip.h.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <kernel/io/console.h>
#include <kernel/ke/interrupt.h>
#include <kernel/ke/sched.h>
#include <kernel/ke/timer.h>
#include <kernel/ke/uaccess.h>
#include <kernel/ke/umip.h>
#include <kernel/mm/memory.h>

#define CR4_UMIP (1ULL << 11)
#define RFLAGS_TF (1ULL << 8)
#define RFLAGS_RF (1ULL << 16)
#define DR6_STEP 0xFFFF4FF0ULL /* BS, and the bits that are always set */
#define INSN_MAX 15

/* The answers.  No memory of the kernel is ever mapped at these addresses. */
#define UMIP_GDT_BASE 0xFFFFFFFFFFFE0000ULL
#define UMIP_IDT_BASE 0xFFFFFFFFFFFF0000ULL
#define UMIP_CR0 0x80050033ULL /* PG AM WP NE ET MP PE */

enum umip_what { SGDT, SIDT, SLDT, SMSW, STR };

struct umip_insn {
	enum umip_what what;
	uint8_t len;
	uint8_t size; /* of the operand, in bytes */
	uint8_t seg; /* the prefix for FS or GS, 0: none */
	int reg; /* number of the register, -1: memory at addr */
	uint64_t addr; /* without the base of the segment */
};

/* Where the registers are in the frame, by the numbers instructions use. */
#define SLOT(name) (__builtin_offsetof(interrupt_frame_t, name) / 8)
static const uint8_t reg_slot[16] = {
	SLOT(rax), SLOT(rcx), SLOT(rdx), SLOT(rbx), SLOT(rsp), SLOT(rbp),
	SLOT(rsi), SLOT(rdi), SLOT(r8),	 SLOT(r9),  SLOT(r10), SLOT(r11),
	SLOT(r12), SLOT(r13), SLOT(r14), SLOT(r15)
};

/* The instruction in the `n' bytes at `b', in 64-bit mode.  False when it is
 * none of these, or does not end there. */
static bool umip_decode(const uint8_t *b, unsigned int n, const uint64_t *regs,
			struct umip_insn *in)
{
	unsigned int at = 0, rex = 0, disp = 0, mod, rm, group;
	bool opsize = false, addrsize = false, rip = false;

	in->seg = 0;
	in->reg = -1;
	in->addr = 0;
	for (; at < n && b[at] != 0x0F; at++) {
		/* (a REX prefix counts only right before the opcode) */
		rex = 0;
		switch (b[at]) {
		case 0x40 ... 0x4F:
			rex = b[at];
			break;
		case 0x64:
		case 0x65:
			in->seg = b[at];
			break;
		case 0x66:
			opsize = true;
			break;
		case 0x67:
			addrsize = true;
			break;
		case 0x26:
		case 0x2E:
		case 0x36:
		case 0x3E:
		case 0xF2:
		case 0xF3:
			break; /* without a meaning here */
		default:
			return false;
		}
	}
	if (at + 3 > n)
		return false;
	mod = b[at + 2] >> 6;
	group = b[at + 2] >> 3 & 7;
	rm = b[at + 2] & 7;
	if (b[at + 1] == 0x00 && group <= 1)
		in->what = group ? STR : SLDT;
	else if (b[at + 1] == 0x01 && group == 4)
		in->what = SMSW;
	else if (b[at + 1] == 0x01 && group <= 1 && mod != 3)
		in->what = group ? SIDT : SGDT;
	else
		return false;
	at += 3;

	if (mod == 3) {
		in->reg = (int)(rm | (rex & 1) << 3);
		in->size = rex & 8 ? 8 : opsize ? 2 : 4;
		in->len = (uint8_t)at;
		return true;
	}
	in->size = in->what <= SIDT ? 10 : 2;
	if (rm == 4) {
		unsigned int sib, index;

		if (at >= n)
			return false;
		sib = b[at++];
		index = (sib >> 3 & 7) | (rex & 2) << 2;
		if (index != 4)
			in->addr = regs[reg_slot[index]] << (sib >> 6);
		if ((sib & 7) == 5 && !mod)
			disp = 4;
		else
			in->addr += regs[reg_slot[(sib & 7) | (rex & 1) << 3]];
	} else if (rm == 5 && !mod) {
		rip = true;
		disp = 4;
	} else {
		in->addr = regs[reg_slot[rm | (rex & 1) << 3]];
	}
	if (mod)
		disp = mod == 1 ? 1 : 4;
	if (at + disp > n)
		return false;
	if (disp == 1)
		in->addr += (uint64_t)(int8_t)b[at];
	else if (disp == 4)
		in->addr += (uint64_t)(int32_t)(b[at] | b[at + 1] << 8 |
						b[at + 2] << 16 |
						(uint32_t)b[at + 3] << 24);
	at += disp;
	if (rip)
		in->addr += regs[SLOT(rip)] + at;
	if (addrsize)
		in->addr = (uint32_t)in->addr;
	in->len = (uint8_t)at;
	return true;
}

static uint64_t segment_base(uint8_t seg)
{
	uint32_t lo, hi;

	if (!seg)
		return 0;
	if (seg == 0x65) {
		task_t *cur = sched_current();

		task_user_gs_sync(cur);
		return cur->gs_base;
	}
	/* (a program can have changed it without a system call) */
	__asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(0xC0000100u));
	return (uint64_t)hi << 32 | lo;
}

static inline bool canonical(uint64_t addr)
{
	return (uint64_t)((int64_t)(addr << 16) >> 16) == addr;
}

/* The first of these bytes that the program cannot write, and why, as in the
 * error code of a page fault. */
static uint64_t refused_at(uint64_t addr, uint64_t len, uint64_t *why)
{
	uint64_t n = mm_user_access_prefix(addr, len, 1);

	if (n == len) {
		/* all there: one of the two pages is read-only */
		n = PAGE_SIZE - addr % PAGE_SIZE;
		if (n >= len || !mm_user_make_writable(addr, 1))
			n = 0;
	}
	addr += n;
	*why = addr >= TASK_SIZE || mm_user_addr_mapped(addr, 1) ? 0x7 : 0x6;
	return addr;
}

/* One line a minute: a program can do this as often as it likes. */
static void umip_say(const struct umip_insn *in)
{
	static const char *const name[] = { "SGDT", "SIDT", "SLDT", "SMSW",
					    "STR" };
	static uint64_t next;
	uint64_t now = timer_ticks();
	const task_t *cur = sched_current();

	if (now < next)
		return;
	next = now + timer_s_to_ticks(60);
	kprintf("%s[%d] uses %s: the answer is made up\n", cur->comm, cur->id,
		name[in->what]);
}

static bool umip_answer(uint64_t *regs, uint64_t *int_no, uint64_t *err_code,
			uint64_t *cr2)
{
	uint64_t rip = regs[SLOT(rip)], value = 0, n;
	uint8_t code[INSN_MAX], table[10] = { 0 };
	struct umip_insn in;

	n = mm_user_access_prefix(rip, sizeof(code), 1);
	if (!n || copy_from_user(code, (const void *)rip, n) ||
	    !umip_decode(code, (unsigned int)n, regs, &in))
		return false;

	switch (in.what) {
	case SGDT:
		value = UMIP_GDT_BASE;
		break;
	case SIDT:
		value = UMIP_IDT_BASE;
		break;
	case SLDT:
		break; /* there is none */
	case SMSW:
		value = UMIP_CR0;
		break;
	case STR:
		value = GDT_TSS;
		break;
	}
	if (in.reg >= 0) {
		uint64_t *r = &regs[reg_slot[in.reg]];

		if (in.size == 2)
			value = (*r & ~0xFFFFULL) | (value & 0xFFFF);
		*r = value;
	} else {
		uint64_t addr = in.addr + segment_base(in.seg);
		const void *from = &value;

		if (!canonical(addr) || !canonical(addr + in.size - 1))
			return false; /* that is this same exception */
		if (in.size == sizeof(table)) {
			/* a limit of 0, and the base */
			mm_memcpy(table + 2, &value, sizeof(value));
			from = table;
		}
		if (addr >= TASK_SIZE ||
		    copy_to_user((void *)addr, from, in.size)) {
			*int_no = 14;
			*cr2 = refused_at(addr, in.size, err_code);
			regs[SLOT(int_no)] = *int_no;
			regs[SLOT(err_code)] = *err_code;
			return false;
		}
	}
	regs[SLOT(rip)] = rip + in.len;
	regs[SLOT(rflags)] &= ~RFLAGS_RF;
	umip_say(&in);
	if (regs[SLOT(rflags)] & RFLAGS_TF) {
		/* The program is stepped through, and this was a step. */
		*int_no = 1;
		regs[SLOT(int_no)] = 1;
		return false;
	}
	return true;
}

bool umip_fixup(uint64_t *regs, uint64_t *int_no, uint64_t *err_code,
		uint64_t *cr2)
{
	uint64_t cr4;
	bool done;

	if (*int_no != 13 || *err_code)
		return false;
	__asm__ volatile("mov %%cr4, %0" : "=r"(cr4));
	if (!(cr4 & CR4_UMIP))
		return false;
	/* The program's memory may have to be read from a file first. */
	__asm__ volatile("sti" ::: "memory");
	done = umip_answer(regs, int_no, err_code, cr2);
	__asm__ volatile("cli" ::: "memory");
	if (*int_no == 1)
		__asm__ volatile("mov %0, %%dr6" : : "r"(DR6_STEP));
	return done;
}

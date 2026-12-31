/*
 * Host test for kernel/ke/umip.c: the answers to SGDT, SIDT, SLDT, SMSW and
 * STR.  See test-umip.sh.
 *
 * The processor judges.  Every made-up instruction runs twice on it, with the
 * same registers and segment bases: once as MOVZX with the same prefixes and
 * operand, for the address, and once as it is, for its length and for what it
 * changes.  (With UMIP the system below answers in the processor's place; its
 * code has nothing in common with ours.)
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#define _GNU_SOURCE
#include <errno.h>
#include <immintrin.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <ucontext.h>
#include <unistd.h>

typedef uint64_t u64;
typedef uint8_t u8;

bool umip_fixup(u64 *regs, u64 *int_no, u64 *err_code, u64 *cr2);
int test_decode(const u8 *b, unsigned int n, const u64 *regs, u64 out[6]);
void test_gs(u64 base);
extern const u64 test_task_size;

#define PG 4096UL
#define INT_NO 15 /* places in the frame, in 64-bit words */
#define ERR 16
#define RIP 17
#define FLAGS 19
#define RSP 20
#define WORDS 22
static const int slot[16] = { 14, 12, 11, 13, RSP, 8, 10, 9,
			      7,  6,  5,  4,  3,   2, 1,  0 };

static int failed;
static u64 rng = 88172645463325252ULL, checks;
static u8 code_now[16];

#define CHECK(ok, ...)                                                        \
	do {                                                                  \
		checks++;                                                     \
		if (!(ok)) {                                                  \
			printf("FAIL line %d: ", __LINE__);                   \
			printf(__VA_ARGS__);                                  \
			printf("; code");                                     \
			for (int i_ = 0; i_ < 16; i_++)                       \
				printf(" %02x", code_now[i_]);                \
			printf("\n");                                         \
			if (++failed > 20)                                    \
				exit(1);                                      \
		}                                                             \
	} while (0)

static u64 rnd(u64 n)
{
	rng ^= rng << 13;
	rng ^= rng >> 7;
	rng ^= rng << 17;
	return n ? rng % n : rng;
}

/* ---- the program's memory, as the kernel sees it ---- */

enum { NONE, RO, COW, RW };
static struct {
	u64 page;
	int kind;
} map[8];
static int n_map;

static int kind(u64 addr)
{
	for (int i = 0; i < n_map; i++)
		if (map[i].page == addr / PG)
			return map[i].kind;
	return NONE;
}

static bool irqs, cr4_umip = true, cr4_read;
static int lines;
static u64 ticks, fs_kernel, dr6;

u64 mm_user_access_prefix(u64 addr, u64 len, int resolve)
{
	u64 n = 0;

	CHECK(irqs && resolve, "memory looked at with interrupts off");
	while (n < len && kind(addr + n) != NONE)
		n++;
	return n;
}

bool mm_user_make_writable(u64 addr, u64 len)
{
	for (u64 i = 0; i < len; i++)
		if (kind(addr + i) == RO)
			return false;
	return true;
}

bool mm_user_addr_mapped(u64 addr, size_t len)
{
	CHECK(addr < test_task_size, "asked about %lx", addr);
	for (u64 i = 0; i < len; i++)
		if (kind(addr + i) == NONE)
			return false;
	return true;
}

int copy_from_user(void *to, const void *from, size_t len)
{
	if (mm_user_access_prefix((u64)from, len, 1) != len)
		return -EFAULT;
	memcpy(to, from, len);
	return 0;
}

int copy_to_user(void *to, const void *from, size_t len)
{
	CHECK((u64)to < test_task_size, "written to %p", to);
	if (mm_user_access_prefix((u64)to, len, 1) != len ||
	    !mm_user_make_writable((u64)to, len))
		return -EFAULT;
	memcpy(to, from, len);
	return 0;
}

void *mm_memcpy(void *to, const void *from, size_t n);
void *mm_memcpy(void *to, const void *from, size_t n)
{
	return memcpy(to, from, n);
}

int kprintf(const char *format, ...);
int kprintf(const char *format, ...)
{
	char line[200];
	va_list ap;

	va_start(ap, format);
	vsnprintf(line, sizeof(line), format, ap);
	va_end(ap);
	CHECK(!strncmp(line, "prog[7] uses S", 14) &&
		      line[strlen(line) - 1] == '\n',
	      "the line is \"%s\"", line);
	lines++;
	return 0;
}

u64 timer_ticks(void)
{
	return ticks;
}

u64 timer_s_to_ticks(u64 s)
{
	return s * 100;
}

/* ---- running one instruction on the processor ---- */

static enum { IDLE, START, RUN } state;
static ucontext_t before;
static u64 run_regs[WORDS], run_fs, run_gs, own_fs, own_gs;
static int run_signal, run_code;
static u64 run_addr;
static bool bases; /* a program can set FS and GS */

static const int greg[WORDS] = { REG_R15, REG_R14, REG_R13, REG_R12, REG_R11,
				 REG_R10, REG_R9,  REG_R8,  REG_RBP, REG_RDI,
				 REG_RSI, REG_RDX, REG_RCX, REG_RBX, REG_RAX,
				 -1,	  -1,	   REG_RIP, -1,	     REG_EFL,
				 REG_RSP, -1 };

__attribute__((target("fsgsbase"))) static void set_bases(u64 fs, u64 gs)
{
	_writegsbase_u64(gs);
	_writefsbase_u64(fs);
}

/* An instruction of umip.c that belongs to the kernel. */
static bool privileged(greg_t *g)
{
	const u8 *b = (const u8 *)g[REG_RIP];
	int rex = 0, len = 0;

	if ((*b & 0xF0) == 0x40)
		rex = b[len++];
	if (b[len] == 0xFA || b[len] == 0xFB) {
		irqs = b[len++] == 0xFB;
	} else if (b[len] == 0x0F && b[len + 1] == 0x32) {
		if ((uint32_t)g[REG_RCX] != 0xC0000100)
			return false;
		g[REG_RAX] = (uint32_t)fs_kernel;
		g[REG_RDX] = (greg_t)(fs_kernel >> 32);
		len += 2;
	} else if (b[len] == 0x0F && b[len + 1] == 0x20 &&
		   (b[len + 2] & 0xF8) == 0xE0 && !(rex & 4)) {
		g[greg[slot[(b[len + 2] & 7) | (rex & 1) << 3]]] =
			cr4_umip ? 0x370EF0 : 0x3706F0;
		cr4_read = true;
		len += 3;
	} else if (b[len] == 0x0F && b[len + 1] == 0x23 &&
		   (b[len + 2] & 0xF8) == 0xF0 && !(rex & 4)) {
		CHECK(!irqs, "DR6 written with interrupts on");
		dr6 = (u64)g[greg[slot[(b[len + 2] & 7) | (rex & 1) << 3]]];
		len += 3;
	} else {
		return false;
	}
	g[REG_RIP] += len;
	return true;
}

/* (without stack protector: the thread's own data are at the FS base) */
static void trap(int sig, siginfo_t *si, void *ctx)
{
	ucontext_t *uc = ctx;
	greg_t *g = uc->uc_mcontext.gregs;

	if (state == RUN) {
		if (bases)
			set_bases(own_fs, own_gs);
		for (int i = 0; i < WORDS; i++)
			if (greg[i] >= 0)
				run_regs[i] = (u64)g[greg[i]];
		run_signal = sig;
		run_code = si->si_code;
		run_addr = (u64)si->si_addr;
		memcpy(g, before.uc_mcontext.gregs, sizeof(gregset_t));
		state = IDLE;
	} else if (state == START && sig == SIGTRAP) {
		memcpy(before.uc_mcontext.gregs, g, sizeof(gregset_t));
		for (int i = 0; i < WORDS; i++)
			if (greg[i] >= 0)
				g[greg[i]] = (greg_t)run_regs[i];
		state = RUN;
		if (bases)
			set_bases(run_fs, run_gs);
	} else if (state != IDLE || sig != SIGSEGV || !privileged(g)) {
		static const char msg[] = "FAIL: the test itself crashed\n";

		if (write(1, msg, sizeof(msg) - 1) < 0)
			_exit(3);
		_exit(2);
	}
}

/* The code at regs[RIP], up to the breakpoint behind it. */
static void run(const u64 *regs, u64 fs, u64 gs)
{
	memcpy(run_regs, regs, sizeof(run_regs));
	run_fs = fs;
	run_gs = gs;
	state = START;
	__asm__ volatile("int3" ::: "memory");
	__asm__ volatile("" ::: "memory");
}

/* ---- made-up instructions ---- */

struct insn {
	u8 b[16];
	unsigned int len, op; /* where the opcode is */
};

static unsigned int operand(u8 *b, int group, int mod)
{
	unsigned int n = 0, rm = (unsigned int)rnd(8), disp;

	b[n++] = (u8)(mod << 6 | group << 3 | (int)rm);
	disp = mod == 1 ? 1 : mod == 2 ? 4 : 0;
	if (mod != 3 && rm == 4) {
		b[n] = (u8)rnd(256);
		if (!mod && (b[n] & 7) == 5)
			disp = 4;
		n++;
	} else if (!mod && rm == 5) {
		disp = 4;
	}
	for (unsigned int i = 0; i < disp; i++)
		b[n++] = (u8)rnd(256);
	if (disp == 4 && rnd(4)) { /* a small one */
		b[n - 1] = b[n - 2] = rnd(2) ? 0xFF : 0;
		b[n - 3] &= 0x7F;
	}
	return n;
}

static void make(struct insn *in, int what, int mod, bool odd)
{
	static const u8 pre[] = { 0x66, 0x67, 0x64, 0x65, 0x2E,
				  0x3E, 0x26, 0x36, 0xF2, 0xF3 };
	unsigned int n, room = 15 - 8; /* before 0F xx, ModRM, SIB, disp32 */

	do {
		n = 0;
		memset(in->b, 0xCC, sizeof(in->b));
		if (odd) {
			/* anything, a REX in the middle too */
			for (u64 k = rnd(room + 1); k; k--)
				in->b[n++] = rnd(5) ? pre[rnd(sizeof(pre))] :
						      (u8)(0x40 + rnd(16));
		} else {
			if (!rnd(3))
				in->b[n++] = pre[rnd(2)];
			if (!rnd(3))
				in->b[n++] = pre[2 + rnd(2)];
		}
		if (rnd(2) && n < room)
			in->b[n++] = (u8)(0x40 + rnd(16));
		in->op = n;
		in->b[n++] = 0x0F;
		in->b[n++] = what == 2 || what == 4 ? 0 : 1;
		n += operand(in->b + n, (int[]){ 0, 1, 0, 4, 1 }[what], mod);
	} while (n > 15);
	in->len = n;
	memset(in->b + n, 0xCC, sizeof(in->b) - n);
	memcpy(code_now, in->b, 16);
}

static void make_regs(u64 *regs)
{
	for (int i = 0; i < WORDS; i++) {
		u64 v = rnd(0);

		switch (rnd(6)) {
		case 0:
			v &= 0xFFFF;
			break;
		case 1:
			v = -(v & 0xFFFF);
			break;
		case 2:
			v &= 0xFFFFFFFF;
			break;
		case 3:
		case 4:
			v &= 0x7FFFFFFFFFFF;
			break;
		}
		regs[i] = v;
	}
	regs[INT_NO] = 13;
	regs[ERR] = 0;
	regs[FLAGS] = 0x202;
}

static bool canonical(u64 addr)
{
	return addr + (1ULL << 47) < 1ULL << 48;
}

static u64 answer(int what)
{
	return (u64[]){ 0xFFFFFFFFFFFE0000, 0xFFFFFFFFFFFF0000, 0, 0x80050033,
			0x28 }[what];
}

static u8 *code[2];
static u64 seen_mem, seen_reg, seen_addr, seen_odd, refused_native;
static bool native; /* these instructions work in a program here */

static void one(int what, int mod, bool odd)
{
	struct insn in;
	u64 regs[WORDS], mine[WORDS], want[WORDS], out[6], fs = 0, gs = 0;
	u64 int_no = 13, err = 0, cr2 = 0x1234, addr = 0;
	u8 *at = code[rnd(2)] + rnd(2 * PG - 40), *b;
	int size, seg = 0;
	bool ok, step;

	make(&in, what, mod, odd);
	make_regs(regs);
	regs[RIP] = (u64)at;
	if (bases) {
		fs = rnd(3) ? rnd(0) & 0x7FFFFFFFFFFF : rnd(1 << 20);
		gs = rnd(3) ? rnd(0) & 0x7FFFFFFFFFFF : rnd(1 << 20);
	}
	fs_kernel = fs;
	test_gs(gs);

	ok = test_decode(in.b, 15, regs, out);
	CHECK(ok, "not understood");
	if (!ok)
		return;
	CHECK((int)out[0] == what && out[1] == in.len, "kind %d, length %d",
	      (int)out[0], (int)out[1]);
	for (unsigned int n = 0; n < in.len; n++)
		CHECK(!test_decode(in.b, n, regs, out), "%u bytes are enough",
		      n);
	test_decode(in.b, in.len, regs, out);
	memset(at, 0xCC, 32);
	size = what <= 1 ? 10 : 2;
	if (mod != 3) {
		CHECK((int)out[2] == size && (int64_t)out[4] == -1,
		      "a memory operand");
		seg = (int)out[3];
		addr = out[5] + (seg == 0x64 ? fs : seg == 0x65 ? gs : 0);
		if (!bases && seg)
			return;

		/* where the processor thinks the operand is */
		memcpy(at, in.b, 16);
		at[in.op + 1] = 0xB6;
		at[in.op + 2] &= 0xC7;
		run(regs, fs, gs);
		if (run_signal != SIGTRAP) {
			/* (SIGBUS: the same for an operand by RSP or RBP) */
			u64 is = run_signal == SIGBUS || run_code == SI_KERNEL ?
					 ~0ULL :
					 run_addr;

			CHECK(is == (canonical(addr) ? addr : ~0ULL),
			      "operand at %lx, for the processor %lx", addr, is);
			seen_addr++;
		} else {
			CHECK(run_regs[RIP] == (u64)at + in.len + 1,
			      "%lu bytes long for the processor",
			      run_regs[RIP] - (u64)at - 1);
		}
	}

	/* now for real */
	memcpy(at, in.b, 16);
	n_map = 0;
	for (int i = 0; i < 2; i++)
		for (u64 p = 0; p < 2; p++) {
			map[n_map].page = (u64)code[i] / PG + p;
			map[n_map++].kind = RO;
		}
	b = NULL;
	if (mod != 3) {
		u64 page = addr & ~(PG - 1);

		if (addr < 1 << 20 || addr >= test_task_size - 2 * PG)
			return;
		b = mmap((void *)page, 2 * PG, PROT_READ | PROT_WRITE,
			 MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1,
			 0);
		if (b != (u8 *)page) {
			if (b != MAP_FAILED)
				munmap(b, 2 * PG);
			return;
		}
		for (u64 p = 0; p < 2; p++) {
			map[n_map].page = page / PG + p;
			map[n_map++].kind = rnd(2) ? RW : COW;
		}
		memset(b, 0x5A, 2 * PG);
	}
	memcpy(want, regs, sizeof(want));
	want[RIP] += in.len;
	if (mod == 3) {
		int rex = in.op && (in.b[in.op - 1] & 0xF0) == 0x40 ?
				  in.b[in.op - 1] :
				  0;
		int r = slot[(in.b[in.op + 2] & 7) | (rex & 1) << 3];
		bool small = false;

		for (unsigned int i = 0; i < in.op; i++)
			small |= in.b[i] == 0x66;
		want[r] = answer(what);
		if (small && !(rex & 8))
			want[r] = (regs[r] & ~0xFFFFULL) |
				  (answer(what) & 0xFFFF);
	}

	memcpy(mine, regs, sizeof(mine));
	mine[FLAGS] |= 1 << 16;
	ticks += rnd(4000);
	irqs = false;
	dr6 = 0;
	/* stepped through: behind the instruction there is a trap */
	step = !rnd(4);
	if (step) {
		mine[FLAGS] |= 1 << 8;
		want[FLAGS] |= 1 << 8;
		want[INT_NO] = 1;
	}
	ok = umip_fixup(mine, &int_no, &err, &cr2);
	CHECK(ok == !step && !irqs && int_no == (step ? 1 : 13) && !err &&
		      cr2 == 0x1234 && dr6 == (step ? 0xFFFF4FF0 : 0),
	      "not answered: %d, exception %lu, DR6 %lx", ok, int_no, dr6);
	for (int i = 0; i < WORDS; i++)
		CHECK(mine[i] == want[i], "word %d of the frame: %lx, not %lx",
		      i, mine[i], want[i]);
	if (b) {
		u8 bytes[10] = { 0 };
		u64 v = answer(what);

		memcpy(bytes + (size == 10 ? 2 : 0), &v, size == 10 ? 8 : 2);
		CHECK(!memcmp((void *)addr, bytes, (size_t)size), "the answer");
		memset((void *)addr, 0x5A, (size_t)size);
		for (u64 i = 0; i < 2 * PG; i++)
			if (b[i] != 0x5A) {
				CHECK(0, "written beside, %ld",
				      (long)(b + i - (u8 *)addr));
				break;
			}
	}

	/* and the processor, or the system below, with the same */
	if (native) {
		u8 other[10];

		run(regs, fs, gs);
		if (run_signal != SIGTRAP) {
			/* (that system knows fewer prefixes) */
			CHECK(odd, "refused here, signal %d", run_signal);
			refused_native++;
			at[in.op + 1] = 0xB6;
			at[in.op + 2] &= 0xC7;
			run(regs, fs, gs);
			CHECK(run_signal == SIGTRAP &&
				      run_regs[RIP] == want[RIP] + 1,
			      "%lu bytes long for the processor",
			      run_regs[RIP] - (u64)at - 1);
		} else {
			CHECK(run_regs[RIP] == want[RIP] + 1,
			      "%lu bytes long here",
			      run_regs[RIP] - (u64)at - 1);
			if (mod != 3)
				for (int i = 0; i < 16; i++)
					CHECK(run_regs[slot[i]] ==
						      regs[slot[i]],
					      "register %d changed", i);
			else
				for (int i = 0; i < 16; i++)
					CHECK((run_regs[slot[i]] ==
					       regs[slot[i]]) ==
						      (want[slot[i]] ==
						       regs[slot[i]]),
					      "register %d here", i);
			if (b) {
				memcpy(other, (void *)addr, (size_t)size);
				CHECK(memcmp(other,
					     "\x5A\x5A\x5A\x5A\x5A\x5A\x5A\x5A\x5A",
					     (size_t)size),
				      "written elsewhere here");
				memset((void *)addr, 0x5A, (size_t)size);
				for (u64 i = 0; i < 2 * PG; i++)
					if (b[i] != 0x5A) {
						CHECK(0, "here %ld, too",
						      (long)(b + i -
							     (u8 *)addr));
						break;
					}
			}
		}
	}
	if (b)
		munmap(b, 2 * PG);
	seen_mem += mod != 3;
	seen_reg += mod == 3;
	seen_odd += odd;
}

/* The program's memory is missing, read-only, or no memory at all. */
static void refused(void)
{
	u8 *b = mmap(NULL, 2 * PG, PROT_READ | PROT_WRITE,
		     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

	memset(code_now, 0, sizeof(code_now));
	for (int k = 0; k < 20000; k++) {
		int what = (int)rnd(5), size = what <= 1 ? 10 : 2;
		int first = (int)rnd(4), second = (int)rnd(4);
		u64 off = PG - rnd(14), regs[WORDS], mine[WORDS];
		u64 int_no = 13, err = 0, cr2 = 0x1234, bad = 0;
		u8 *at = code[0] + 2 * PG - 3;
		int why = 0;
		bool ok;

		make_regs(regs);
		at[0] = 0x0F;
		at[1] = what == 2 || what == 4 ? 0 : 1;
		at[2] = (u8)((int[]){ 0, 1, 0, 4, 1 }[what] << 3 | 3); /* (%rbx) */
		regs[RIP] = (u64)at;
		regs[slot[3]] = (u64)b + off;
		if (!rnd(8)) {
			/* in the kernel's half, or across its edge */
			const u64 half = 0xFFFF800000000000;

			regs[slot[3]] = (u64[]){
				rnd(0) | half, test_task_size + rnd(PG),
				half - 1 - rnd((u64)size - 1)
			}[rnd(3)];
			if (canonical(regs[slot[3]]) &&
			    canonical(regs[slot[3]] + (u64)size - 1)) {
				bad = regs[slot[3]];
				why = 7;
			}
		} else if (!rnd(20)) {
			regs[slot[3]] = 0x7FFFFFFFFFFF - rnd((u64)size - 1);
			first = -1; /* no operand: it ends in the middle */
		}
		n_map = 0;
		map[n_map].page = (u64)at / PG;
		map[n_map++].kind = RO;
		map[n_map].page = (u64)b / PG;
		map[n_map++].kind = first;
		map[n_map].page = (u64)b / PG + 1;
		map[n_map++].kind = second;
		memset(b, 0x5A, 2 * PG);
		if (regs[slot[3]] == (u64)b + off) {
			for (int i = 0; i < size && !why; i++) {
				int kd = kind((u64)b + off + (u64)i);

				if (kd == NONE)
					why = 6;
				bad = (u64)b + off + (u64)i;
			}
			for (int i = 0; i < size && !why; i++) {
				bad = (u64)b + off + (u64)i;
				if (kind(bad) == RO)
					why = 7;
			}
		}
		memcpy(mine, regs, sizeof(mine));
		irqs = false;
		ok = umip_fixup(mine, &int_no, &err, &cr2);
		CHECK(!irqs, "interrupts left on");
		if (regs[slot[3]] == (u64)b + off && !why) {
			CHECK(ok, "refused");
			continue;
		}
		CHECK(!ok, "done, with memory of kind %d and %d", first, second);
		if (why) {
			CHECK(int_no == 14 && (int)err == why && cr2 == bad &&
				      mine[INT_NO] == 14 && mine[ERR] == err,
			      "exception %lu, code %lx at %lx, not %d at %lx",
			      int_no, err, cr2, why, bad);
			mine[INT_NO] = 13;
			mine[ERR] = 0;
		} else {
			CHECK(int_no == 13 && !err && cr2 == 0x1234,
			      "exception %lu at %lx", int_no, cr2);
		}
		CHECK(!memcmp(mine, regs, sizeof(mine)), "the frame changed");
		for (u64 i = 0; i < 2 * PG; i++)
			if (b[i] != 0x5A) {
				CHECK(0, "part of the answer was written");
				break;
			}
	}
	munmap(b, 2 * PG);
}

/* The end of the program's code; and what is none of ours. */
static void others(void)
{
	u64 regs[WORDS], mine[WORDS], out[6];
	struct insn in;

	for (int k = 0; k < 20000; k++) {
		u64 int_no = 13, err = 0, cr2 = 0;
		unsigned int there;
		u8 *at;
		bool ok;

		make(&in, 2 + (int)rnd(3), 3, true);
		make_regs(regs);
		there = 1 + (unsigned int)rnd(in.len);
		at = code[1] + 2 * PG - there;
		memcpy(at, in.b, there);
		regs[RIP] = (u64)at;
		n_map = 0;
		map[n_map].page = (u64)code[1] / PG + 1;
		map[n_map++].kind = RO;
		if (!rnd(50)) { /* no code at all */
			n_map = 0;
			there = 0;
		}
		memcpy(mine, regs, sizeof(mine));
		ok = umip_fixup(mine, &int_no, &err, &cr2);
		CHECK(ok == (there == in.len), "%d with %u of %u bytes", ok,
		      there, in.len);
		CHECK(ok || (!memcmp(mine, regs, sizeof(mine)) &&
			     int_no == 13 && !err && !cr2),
		      "refused, but changed");

		/* the same with another exception, or a processor without */
		memcpy(mine, regs, sizeof(mine));
		int_no = rnd(2) ? 13 : rnd(32);
		err = int_no == 13 ? rnd(2) : 0;
		cr4_umip = int_no != 13 || err;
		irqs = false;
		CHECK(!umip_fixup(mine, &int_no, &err, &cr2) || int_no == 13,
		      "exception %lu", int_no);
		if (!cr4_umip || err)
			CHECK(!memcmp(mine, regs, sizeof(mine)),
			      "changed, UMIP %d, code %lx", cr4_umip, err);
		cr4_umip = true;
	}
	CHECK(cr4_read, "nobody asked whether UMIP is on");

	memset(regs, 0, sizeof(regs));
	for (int a = 0; a < 256; a++)
		for (int op = 0; op < 256; op++)
			for (int rm = 0; rm < 256; rm++) {
				int g = rm >> 3 & 7;
				bool is = a == 0x0F &&
					  (op == 0 ? g <= 1 :
					   op == 1 ? g == 4 ||
						     (g <= 1 && rm < 0xC0) :
						     false);
				u8 b[15];

				/* (what follows a prefix is none, either) */
				memset(b, 0xFF, sizeof(b));
				b[0] = (u8)a;
				b[1] = (u8)op;
				b[2] = (u8)rm;
				memcpy(code_now, b, 15);
				CHECK(!!test_decode(b, 15, regs, out) == is,
				      "%s", is ? "one of ours" :
						 "none of ours");
			}
}

/* For the disassembler: 32 bytes for each, and what it is. */
static void write_forms(const char *bin, const char *txt)
{
	static const char *const name[] = { "sgdt", "sidt", "sldt", "smsw",
					    "str" };
	FILE *f = fopen(bin, "w"), *t = fopen(txt, "w");
	u64 regs[WORDS], out[6];

	if (!f || !t)
		exit(2);
	for (unsigned int k = 0; k < 60000; k++) {
		int what = (int)rnd(5);
		struct insn in;
		u8 b[32];

		make(&in, what, (int)rnd(what <= 1 ? 3 : 4), false);
		make_regs(regs);
		memset(b, 0x90, sizeof(b));
		memcpy(b, in.b, in.len);
		fwrite(b, 1, sizeof(b), f);
		if (!test_decode(b, 15, regs, out)) {
			CHECK(0, "not understood");
			continue;
		}
		fprintf(t, "%x %s %x\n", k * 32, name[out[0]],
			k * 32 + (unsigned int)out[1]);
	}
	if (fclose(f) || fclose(t))
		exit(2);
}

int main(int argc, char **argv)
{
	static u8 stack[65536];
	stack_t ss = { .ss_sp = stack, .ss_size = sizeof(stack) };
	struct sigaction sa = { .sa_sigaction = trap,
				.sa_flags = SA_SIGINFO | SA_ONSTACK };
	static const u64 where[2] = { 0x41230000, 0x7A1234560000 };
	u64 n = argc > 3 ? strtoull(argv[3], NULL, 0) : 1;

	if (argc < 3)
		return 2;
	sigaltstack(&ss, NULL);
	sigaction(SIGSEGV, &sa, NULL);
	sigaction(SIGTRAP, &sa, NULL);
	sigaction(SIGILL, &sa, NULL);
	sigaction(SIGBUS, &sa, NULL);
	bases = getauxval(AT_HWCAP2) & 2;
	if (bases)
		__asm__ volatile("rdfsbase %0; rdgsbase %1"
				 : "=r"(own_fs), "=r"(own_gs));
	for (int i = 0; i < 2; i++) {
		code[i] = mmap((void *)where[i], 2 * PG,
			       PROT_READ | PROT_WRITE | PROT_EXEC,
			       MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE,
			       -1, 0);
		if (code[i] != (u8 *)where[i])
			return 2;
	}
	{
		u64 regs[WORDS] = { 0 };

		/* smsw %eax */
		memcpy(code[0], "\x0F\x01\xE0\xCC", 4);
		regs[RIP] = (u64)code[0];
		regs[FLAGS] = 0x202;
		run(regs, own_fs, own_gs);
		native = run_signal == SIGTRAP;
	}
	for (u64 k = 0; k < 60000 * n; k++) {
		int what = (int)rnd(5), mod = (int)rnd(what <= 1 ? 3 : 4);

		one(what, mod, k % 3 == 0);
	}
	CHECK(lines > 100 && (u64)lines <= ticks / 6000 + 1,
	      "%d lines in %lu minutes", lines, ticks / 6000);
	refused();
	others();
	write_forms(argv[1], argv[2]);
	CHECK(seen_mem > 5000 && seen_reg > 5000 && seen_addr > 20000 &&
		      seen_odd > 5000,
	      "too little seen");
	printf("%lu in memory, %lu in registers, %lu addresses checked by the processor; "
	       "run here: %s, %lu refused; FS and GS: %s\n",
	       seen_mem, seen_reg, seen_addr, native ? "yes" : "no",
	       refused_native, bases ? "yes" : "no");
	printf("%lu checks, %d failed\n", checks, failed);
	return !!failed;
}

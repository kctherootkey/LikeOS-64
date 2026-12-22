/*
 * <sys/user.h> -- the register sets a debugger reads with ptrace(2), under
 * the structure names portable debugging and crash-reporting code uses, and
 * the page-size constants that are conventionally found here.
 *
 * user_regs_struct is laid out exactly as PTRACE_GETREGS fills it (the LikeOS
 * struct ptrace_regs in <sys/ptrace.h>): there is no orig_rax slot, the flags
 * register is `eflags' and the segment selectors follow the FS/GS bases.
 * user_fpregs_struct is the 512-byte FXSAVE area PTRACE_GETFPREGS returns.
 * PTRACE_GETREGSET moves the same two sets as NT_PRSTATUS and NT_PRFPREG.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef _SYS_USER_H
#define _SYS_USER_H

#ifdef __cplusplus
extern "C" {
#endif

struct user_regs_struct {
	unsigned long long r15, r14, r13, r12;
	unsigned long long rbp, rbx;
	unsigned long long r11, r10, r9, r8;
	unsigned long long rax, rcx, rdx, rsi, rdi;
	unsigned long long rip, cs, eflags, rsp, ss;
	unsigned long long fs_base, gs_base;
	unsigned long long ds, es, fs, gs;
};

struct user_fpregs_struct {
	unsigned short cwd;
	unsigned short swd;
	unsigned short ftw;
	unsigned short fop;
	unsigned long long rip;
	unsigned long long rdp;
	unsigned int mxcsr;
	unsigned int mxcr_mask;
	unsigned int st_space[32];  /* 8 registers, 16 bytes each */
	unsigned int xmm_space[64]; /* 16 registers, 16 bytes each */
	unsigned int padding[24];
};

/* The "user area" of the traditional core-file and PTRACE_PEEKUSER layout,
 * for code that names its fields.  The register sets are the two above. */
struct user {
	struct user_regs_struct regs;
	int u_fpvalid;
	struct user_fpregs_struct i387;
	unsigned long u_tsize;
	unsigned long u_dsize;
	unsigned long u_ssize;
	unsigned long start_code;
	unsigned long start_stack;
	long signal;
	int reserved;
	struct user_regs_struct *u_ar0;
	struct user_fpregs_struct *u_fpstate;
	unsigned long magic;
	char u_comm[32];
	unsigned long u_debugreg[8];
};

#ifdef __cplusplus
static_assert(sizeof(struct user_regs_struct) == 26 * 8,
	      "user_regs_struct must match the ptrace register layout");
static_assert(sizeof(struct user_fpregs_struct) == 512,
	      "user_fpregs_struct must be the FXSAVE area");
#else
_Static_assert(sizeof(struct user_regs_struct) == 26 * 8,
	       "user_regs_struct must match the ptrace register layout");
_Static_assert(sizeof(struct user_fpregs_struct) == 512,
	       "user_fpregs_struct must be the FXSAVE area");
#endif

#ifndef PAGE_SHIFT
#define PAGE_SHIFT 12
#endif
#ifndef PAGE_SIZE
#define PAGE_SIZE 4096
#endif
#ifndef PAGE_MASK
#define PAGE_MASK (~(PAGE_SIZE - 1))
#endif

#ifdef __cplusplus
}
#endif

#endif /* _SYS_USER_H */

/*
 * <asm/ptrace-abi.h> -- the x86-64 ptrace() requests that <sys/ptrace.h>
 * does not list.
 *
 * x86-64 programs keep their thread pointer in the FS base, which
 * PTRACE_GETREGS reports (struct ptrace_regs); there are no thread-area
 * descriptors to read or write.  The two requests are numbered outside the
 * kernel's requests, so the kernel refuses them with EINVAL.  Their numbers
 * elsewhere (25 and 26) are LikeOS's PTRACE_GETEVENT and PTRACE_GETEXECPATH.
 *
 * PTRACE_PEEKUSER here addresses the debug registers only (PTRACE_DR0 ...
 * in <sys/ptrace.h>), so there are no general-register offsets either.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef _ASM_PTRACE_ABI_H
#define _ASM_PTRACE_ABI_H

#define PTRACE_GET_THREAD_AREA 0x7f00
#define PTRACE_SET_THREAD_AREA 0x7f01

#endif /* _ASM_PTRACE_ABI_H */

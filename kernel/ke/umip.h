/*
 * The instructions a processor with UMIP refuses to a program.
 *
 * SGDT, SIDT, SLDT, SMSW and STR are no privileged instructions, but they tell
 * where the kernel's tables are, or what is in its registers.  With UMIP on,
 * the processor raises a general protection fault instead.  Some programs use
 * them all the same, so the kernel gives an answer in its place: always the
 * same one, which says nothing about this kernel.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef KERNEL_KE_UMIP_H
#define KERNEL_KE_UMIP_H

#include <kernel/uapi/types.h>

/* For an exception from user mode, by its frame (exception_handler_body).
 * True: it was one of these, and the program can go on behind it.  When only
 * the program's memory for the answer could not be written, the exception
 * becomes the page fault it would have been without UMIP; and when the program
 * is stepped through, the debug exception that follows the instruction. */
bool umip_fixup(uint64_t *regs, uint64_t *int_no, uint64_t *err_code,
		uint64_t *cr2);

#endif

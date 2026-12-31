/*
 * What test-pti.sh puts in the place of instructions only a kernel may use:
 * no register changes that the instruction does not change, nor the flags.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
.macro SAVE
	pushfq
	push %rax
	push %rcx
	push %rdx
	push %rsi
	push %rdi
	push %r8
	push %r9
	push %r10
	push %r11
	push %rbx
	mov %rsp, %rbx
	and $-16, %rsp
	cld
.endm
.macro RESTORE
	mov %rbx, %rsp
	pop %rbx
	pop %r11
	pop %r10
	pop %r9
	pop %r8
	pop %rdi
	pop %rsi
	pop %rdx
	pop %rcx
	pop %rax
	popfq
.endm
#define ARG(n) (12 + (n)) * 8(%rbx) /* above the return address */

	.text
	.globl t_hook, t_pause, t_write_cr0, t_write_cr3, t_write_cr4, t_invlpg, t_invpcid
	.globl t_cpuid, t_rdmsr, t_rdtsc
t_hook:
	pushfq
	decl hook_left(%rip)
	js 1f
	popfq
	ret
1:	popfq
	SAVE
	xor %edi, %edi
	call hook_event
	RESTORE
	ret
t_pause:
	SAVE
	mov $1, %edi
	call hook_event
	RESTORE
	ret
/* These take their operands from the stack and remove them. */
t_write_cr3:
	SAVE
	mov ARG(0), %rdi
	call sim_write_cr3
	mov $2, %edi
	call hook_event
	RESTORE
	ret $8
t_write_cr0:
	SAVE
	mov ARG(0), %rdi
	call sim_write_cr0
	RESTORE
	ret $8
t_write_cr4:
	SAVE
	mov ARG(0), %rdi
	call sim_write_cr4
	RESTORE
	ret $8
t_invlpg:
	SAVE
	mov ARG(0), %rdi
	call sim_invlpg
	RESTORE
	ret $8
t_invpcid:
	SAVE
	mov ARG(0), %rdi
	mov ARG(1), %rsi
	call sim_invpcid
	RESTORE
	ret $16
t_cpuid:
	sub $16, %rsp
	mov %eax, (%rsp)
	mov %rsp, %rax
	SAVE
	mov %rax, %rdi
	call sim_cpuid
	RESTORE
	mov (%rsp), %eax
	mov 4(%rsp), %ebx
	mov 8(%rsp), %ecx
	mov 12(%rsp), %edx
	add $16, %rsp
	ret
t_rdmsr:
	push %rax
	SAVE
	mov %ecx, %edi
	call sim_rdmsr
	mov %rax, 11 * 8(%rbx)
	RESTORE
	pop %rax
	mov %rax, %rdx
	shr $32, %rdx
	mov %eax, %eax
	ret
t_rdtsc:
	mov sim_tsc(%rip), %rax
	mov %rax, %rdx
	shr $32, %rdx
	mov %eax, %eax
	ret
	.section .note.GNU-stack, "", @progbits

/*
 * Entry point and a raw thread start for the loader test programs.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
	.text
	.globl	_start
	.type	_start, @function
_start:
	xorl	%ebp, %ebp
	movq	(%rsp), %rdi		/* argc */
	leaq	8(%rsp), %rsi		/* argv */
	leaq	8(%rsi,%rdi,8), %rdx	/* envp */
	andq	$-16, %rsp
	call	tmain
	movl	%eax, %edi
	movl	$231, %eax		/* exit_group */
	syscall
	hlt
	.size	_start, .-_start

/* long t_clone(unsigned long flags, void *stack, int *ctid, void *tls,
 *              void (*fn)(void *), void *arg)
 * The child runs fn(arg) on `stack' and then exits (its thread only). */
	.globl	t_clone
	.type	t_clone, @function
t_clone:
	movq	%r8, -8(%rsi)		/* fn and arg on the child's stack */
	movq	%r9, -16(%rsi)
	subq	$16, %rsi
	movq	%rdx, %r10		/* ctid */
	movq	%rcx, %r8		/* tls */
	xorl	%edx, %edx		/* ptid */
	movl	$56, %eax		/* clone(flags, stack, ptid, ctid, tls) */
	syscall
	testq	%rax, %rax
	jnz	1f
	xorl	%ebp, %ebp
	popq	%rdi			/* arg */
	popq	%rax			/* fn */
	andq	$-16, %rsp
	call	*%rax
	xorl	%edi, %edi
	movl	$60, %eax		/* exit (this thread) */
	syscall
	hlt
1:	ret
	.size	t_clone, .-t_clone
	.section .note.GNU-stack,"",@progbits

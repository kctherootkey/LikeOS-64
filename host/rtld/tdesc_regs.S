/*
 * int <PFX>regcheck(long *off_out)
 * Loads known values into every register a TLS descriptor call must keep,
 * makes the call for <PFX>dvx, and returns 0 if all of them came back
 * unchanged (else the number of the first one that did not); the offset it
 * returned is stored at *off_out.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#define CAT2(a, b) a##b
#define CAT(a, b) CAT2(a, b)
#define NAME(x) CAT(PFX, x)

	.text
	.globl	NAME(regcheck)
	.type	NAME(regcheck), @function
NAME(regcheck):
	pushq	%rbx
	pushq	%rbp
	pushq	%r12
	movq	%rsp, %rbp
	subq	$256, %rsp
	andq	$-16, %rsp
	movq	%rdi, %r12			/* off_out */
	/* xmm0..15 = pattern(i) */
	leaq	.Lpat(%rip), %rax
	movdqu	0(%rax), %xmm0
	movdqu	16(%rax), %xmm1
	movdqu	32(%rax), %xmm2
	movdqu	48(%rax), %xmm3
	movdqu	64(%rax), %xmm4
	movdqu	80(%rax), %xmm5
	movdqu	96(%rax), %xmm6
	movdqu	112(%rax), %xmm7
	movdqu	128(%rax), %xmm8
	movdqu	144(%rax), %xmm9
	movdqu	160(%rax), %xmm10
	movdqu	176(%rax), %xmm11
	movdqu	192(%rax), %xmm12
	movdqu	208(%rax), %xmm13
	movdqu	224(%rax), %xmm14
	movdqu	240(%rax), %xmm15
	movq	$0x1111, %rcx
	movq	$0x2222, %rdx
	movq	$0x3333, %rsi
	movq	$0x4444, %rdi
	movq	$0x5555, %r8
	movq	$0x6666, %r9
	movq	$0x7777, %r10
	movq	$0x8888, %r11
	leaq	NAME(dvx)@TLSDESC(%rip), %rax
	call	*NAME(dvx)@TLSCALL(%rax)
	movq	%rax, (%r12)
	movl	$1, %eax
	cmpq	$0x1111, %rcx
	jne	9f
	incl	%eax
	cmpq	$0x2222, %rdx
	jne	9f
	incl	%eax
	cmpq	$0x3333, %rsi
	jne	9f
	incl	%eax
	cmpq	$0x4444, %rdi
	jne	9f
	incl	%eax
	cmpq	$0x5555, %r8
	jne	9f
	incl	%eax
	cmpq	$0x6666, %r9
	jne	9f
	incl	%eax
	cmpq	$0x7777, %r10
	jne	9f
	incl	%eax
	cmpq	$0x8888, %r11
	jne	9f
	movdqu	%xmm0, 0(%rsp)
	movdqu	%xmm1, 16(%rsp)
	movdqu	%xmm2, 32(%rsp)
	movdqu	%xmm3, 48(%rsp)
	movdqu	%xmm4, 64(%rsp)
	movdqu	%xmm5, 80(%rsp)
	movdqu	%xmm6, 96(%rsp)
	movdqu	%xmm7, 112(%rsp)
	movdqu	%xmm8, 128(%rsp)
	movdqu	%xmm9, 144(%rsp)
	movdqu	%xmm10, 160(%rsp)
	movdqu	%xmm11, 176(%rsp)
	movdqu	%xmm12, 192(%rsp)
	movdqu	%xmm13, 208(%rsp)
	movdqu	%xmm14, 224(%rsp)
	movdqu	%xmm15, 240(%rsp)
	leaq	.Lpat(%rip), %rcx
	xorl	%edx, %edx
1:	movq	(%rsp,%rdx,8), %rsi
	cmpq	(%rcx,%rdx,8), %rsi
	jne	8f
	incl	%edx
	cmpl	$32, %edx
	jne	1b
	xorl	%eax, %eax
	jmp	9f
8:	movl	$100, %eax
	addl	%edx, %eax
9:	movq	%rbp, %rsp
	popq	%r12
	popq	%rbp
	popq	%rbx
	ret
	.size	NAME(regcheck), .-NAME(regcheck)

	.section .rodata
	.align	16
.Lpat:
	.quad 0x0101010101010101, 0x1010101010101010
	.quad 0x0202020202020202, 0x2020202020202020
	.quad 0x0303030303030303, 0x3030303030303030
	.quad 0x0404040404040404, 0x4040404040404040
	.quad 0x0505050505050505, 0x5050505050505050
	.quad 0x0606060606060606, 0x6060606060606060
	.quad 0x0707070707070707, 0x7070707070707070
	.quad 0x0808080808080808, 0x8080808080808080
	.quad 0x0909090909090909, 0x9090909090909090
	.quad 0x0a0a0a0a0a0a0a0a, 0xa0a0a0a0a0a0a0a0
	.quad 0x0b0b0b0b0b0b0b0b, 0xb0b0b0b0b0b0b0b0
	.quad 0x0c0c0c0c0c0c0c0c, 0xc0c0c0c0c0c0c0c0
	.quad 0x0d0d0d0d0d0d0d0d, 0xd0d0d0d0d0d0d0d0
	.quad 0x0e0e0e0e0e0e0e0e, 0xe0e0e0e0e0e0e0e0
	.quad 0x0f0f0f0f0f0f0f0f, 0xf0f0f0f0f0f0f0f0
	.quad 0x1212121212121212, 0x2121212121212121
	.section .note.GNU-stack,"",@progbits

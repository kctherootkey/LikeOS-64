/*
 * The vDSO image (built from kernel/ke/vdso_image.c with vdso.lds),
 * embedded in the kernel.  kernel/ke/vdso.c copies it into pages of its
 * own at boot.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

	.section .rodata
	.balign 4096
	.globl vdso_image_start
vdso_image_start:
	.incbin "vdso.so"
	.globl vdso_image_end
vdso_image_end:

	.section .note.GNU-stack,"",@progbits

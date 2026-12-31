/*
 * Layout of the vDSO image (kernel/ke/vdso_image.c): one read-only,
 * executable segment holding the dynamic symbol table and the code, at
 * address 0, with the vvar page one page below it.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

OUTPUT_FORMAT("elf64-x86-64")
OUTPUT_ARCH(i386:x86-64)

SECTIONS
{
	PROVIDE_HIDDEN(vdso_vvar = . - 4096);
	. = SIZEOF_HEADERS;

	/* The build ID, by which the debug information of the image is found. */
	.note		: { *(.note.gnu.build-id) }	:text	:note

	.hash		: { *(.hash) }			:text
	.gnu.hash	: { *(.gnu.hash) }
	.dynsym		: { *(.dynsym) }
	.dynstr		: { *(.dynstr) }
	.gnu.version	: { *(.gnu.version) }
	.gnu.version_d	: { *(.gnu.version_d) }
	.gnu.version_r	: { *(.gnu.version_r) }

	.dynamic	: { *(.dynamic) }		:text	:dynamic

	.rodata		: { *(.rodata*) }		:text
	.data		: {
		*(.data*)
		*(.got.plt) *(.got)
		*(.bss*)
	}

	.eh_frame_hdr	: { *(.eh_frame_hdr) }		:text	:eh_frame_hdr
	.eh_frame	: { KEEP (*(.eh_frame)) }	:text

	.text		: { *(.text*) }			:text	=0x90909090

	/DISCARD/ : {
		*(.discard)
		*(.comment)
		*(.note.GNU-stack)
		*(.note.gnu.property)
	}
}

PHDRS
{
	text		PT_LOAD		FLAGS(5) FILEHDR PHDRS;	/* R_X */
	dynamic		PT_DYNAMIC	FLAGS(4);		/* R__ */
	note		PT_NOTE		FLAGS(4);		/* R__ */
	eh_frame_hdr	PT_GNU_EH_FRAME;
}

VERSION
{
	LIKEOS_1 {
	global:
		__vdso_clock_gettime;
		__vdso_gettimeofday;
		__vdso_time;
		__vdso_getcpu;
		__vdso_clock_getres;
	local: *;
	};
}

/*
 * ld-likeos.so linker script
 *
 * Copyright (C) 2026 The LikeOS Project
 */

OUTPUT_FORMAT("elf64-x86-64")
OUTPUT_ARCH(i386:x86-64)
ENTRY(_start)

SECTIONS
{
    . = SIZEOF_HEADERS;

    /* The build ID (ld --build-id=sha1): a hash of this exact link, which a
     * crash report prints and by which the debug information of the program is
     * found again (host/install-debug.sh, host/symbolize.py).  In front of the
     * code, so that it lies in the first loaded segment and can be read from
     * the running program through its PT_NOTE. */
    .note.gnu.build-id : { *(.note.gnu.build-id) }

    .hash           : { *(.hash) }
    .gnu.hash       : { *(.gnu.hash) }
    .dynsym         : { *(.dynsym) }
    .dynstr         : { *(.dynstr) }

    .rela.dyn       : { *(.rela.dyn) *(.rela.plt) }

    .plt            : { *(.plt) *(.plt.*) }
    .plt.got        : { *(.plt.got) }

    .text           : { *(.text .text.*) }
    .rodata         : { *(.rodata .rodata.*) }

    /* Written while the loader relocates itself and never again: from here to
     * DATA_SEGMENT_RELRO_END is PT_GNU_RELRO, which _dl_main makes read-only
     * together with that of every other object. */
    . = DATA_SEGMENT_ALIGN (CONSTANT (MAXPAGESIZE), CONSTANT (COMMONPAGESIZE));

    .data.rel.ro    : { *(.data.rel.ro .data.rel.ro.*) }
    .dynamic        : { *(.dynamic) }
    .got            : { *(.got) }
    .got.plt        : { *(.got.plt) }

    . = DATA_SEGMENT_RELRO_END (0, .);

    .data           : { *(.data .data.*) }
    .bss            : { *(.bss .bss.*) *(COMMON) }

    . = DATA_SEGMENT_END (.);

    /DISCARD/ : {
        *(.note*)
        *(.comment)
        *(.eh_frame*)
    }
}

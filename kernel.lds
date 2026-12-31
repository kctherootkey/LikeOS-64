/*
 * The kernel image: one contiguous block, one PT_LOAD.
 *
 * The boot loader allocates a single physical block for the image and maps
 * a window of 128 MB from the base; the early heap (8 MB) and the
 * page bitmap follow directly behind kernel_end inside that window.  So the
 * image must stay one segment, and must not grow without looking at what is
 * left behind it (the ASSERT at the end).
 *
 * Code, read-only data and data begin on 2 MB boundaries, so that no page,
 * not even a large one, has to serve two of them.  The boot loader maps the
 * window with 2 MB pages when it can, else with 4 KB pages.
 *
 * Every input section must be named here: the kernel is linked with
 * --orphan-handling=error.  A section nobody placed used to land behind
 * kernel_text_end, outside the range that is made read-only.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

ENTRY(kernel_main)

PHDRS
{
    text PT_LOAD FLAGS(5);  /* the kernel sets the real protection itself */
    note PT_NOTE FLAGS(4);
}

KERNEL_BASE   = 0xFFFFFFFF80000000;
SECTION_ALIGN = 0x200000;

/* The regions whose place the boot loader draws (boot/kaslr.h).  Code reads
 * these with "movabsq $__physmap_base, %reg"; host/kreloc.py finds each. */
__physmap_base = 0xFFFF880000000000;
__vmalloc_base = 0xFFFFC90000000000;
__pageref_base = 0xFFFFEA0000000000;

/* What this kernel can take: KASLR_F_* in boot/kaslr.h.
 *   1  image at another virtual address
 *   2  image anywhere in physical memory
 *   4  direct map
 *   8  vmalloc area
 *  16  page reference counts
 *  32  image in 2 MB pages
 *  64  page-table pool from the boot loader
 * 128  direct map no-execute */
__kaslr_flags = 1 + 2 + 4 + 8 + 16 + 32 + 64 + 128;

SECTIONS
{
    . = KERNEL_BASE;

    kernel_text_start = .;
    .text : {
        *(.text.hot .text.hot.*)
        *(.text)
        *(.text.startup .text.startup.*)
        *(.text.exit .text.exit.*)
        /* Cold code last: error paths, reports of warnings. */
        *(.text.unlikely .text.unlikely.*)
        /* The ways in from user mode and back.  On pages of their own: they
         * are all of the code that is mapped while a program runs on page
         * tables of its own (kernel/mm/pti.c). */
        FILL(0xCCCCCCCC)
        . = ALIGN(0x1000);
        __entry_text_start = .;
        *(.entry.text)
        . = ALIGN(0x1000);
        __entry_text_end = .;
    } :text
    kernel_text_end = .;

    . = ALIGN(SECTION_ALIGN);

    kernel_rodata_start = .;
    .rodata : {
        *(.rodata)
        *(.rodata.*)
        *(.data.rel.ro .data.rel.ro.*)
        /* Wireless driver parameters (wl/module.h module_param). */
        . = ALIGN(8);
        __wl_params_start = .;
        KEEP(*(wl_params))
        __wl_params_end = .;
        /* The places pti_init() writes to (kernel/mm/pti.h, interrupt.asm). */
        . = ALIGN(4);
        __pti_sites_start = .;
        KEEP(*(.pti_sites))
        __pti_sites_end = .;
        __pti_pcid_sites_start = .;
        KEEP(*(.pti_pcid_sites))
        __pti_pcid_sites_end = .;
        __pti_nopcid_start = .;
        KEEP(*(.pti_nopcid))
        __pti_nopcid_end = .;
        __pti_clac_start = .;
        KEEP(*(.pti_clac))
        __pti_clac_end = .;
    } :text

    /* The build ID. */
    .notes : ALIGN(4) {
        __notes_start = .;
        KEEP(*(.note.gnu.build-id))
        __notes_end = .;
    } :text :note

    /* The tables for stack traces (host/orcgen.py, host/kallsyms.py), made
     * from the kernel linked without them.  They stand behind the rest of
     * the read-only data: no code moves when they are added. */
    .orc_unwind_ip : ALIGN(64) {
        __orc_unwind_ip_start = .;
        KEEP(*(.orc_unwind_ip))
        __orc_unwind_ip_end = .;
    } :text
    .orc_unwind : ALIGN(64) {
        __orc_unwind_start = .;
        KEEP(*(.orc_unwind))
        __orc_unwind_end = .;
    } :text
    .kallsyms : ALIGN(64) {
        __kallsyms_start = .;
        KEEP(*(.kallsyms))
        __kallsyms_end = .;
    } :text
    kernel_rodata_end = .;

    . = ALIGN(SECTION_ALIGN);

    kernel_data_start = .;
    .data : {
        *(.data)
        *(.data.*)
    } :text
    /* BUG() and WARN() sites.  Writable: a warning that is given only once
     * marks its entry. */
    __bug_table : ALIGN(8) {
        __bug_table_start = .;
        KEEP(*(__bug_table))
        __bug_table_end = .;
    } :text
    kernel_data_end = .;

    /* Page-align to prevent .data/.bss sharing pages */
    . = ALIGN(0x1000);

    kernel_bss_start = .;
    .bss : {
        *(.bss)
        *(.bss.*)
        *(COMMON)
    } :text
    kernel_bss_end = .;

    kernel_end = .;

    /* Not loaded.  .eh_frame is read by host/orcgen.py; it needs an address
     * within reach of the 32-bit distances in it. */
    . = ALIGN(0x1000);
    .eh_frame . (INFO) : { KEEP(*(.eh_frame)) }
    .orc_hints . (INFO) : { KEEP(*(.orc_hints)) }

    .debug_aranges  0 : { *(.debug_aranges) }
    .debug_info     0 : { *(.debug_info) }
    .debug_abbrev   0 : { *(.debug_abbrev) }
    .debug_line     0 : { *(.debug_line) }
    .debug_frame    0 : { *(.debug_frame) }
    .debug_str      0 : { *(.debug_str) }
    .debug_line_str 0 : { *(.debug_line_str) }
    .debug_loc      0 : { *(.debug_loc) }
    .debug_loclists 0 : { *(.debug_loclists) }
    .debug_ranges   0 : { *(.debug_ranges) }
    .debug_rnglists 0 : { *(.debug_rnglists) }
    .debug_macro    0 : { *(.debug_macro) }
    .debug_addr     0 : { *(.debug_addr) }
    .debug_str_offsets 0 : { *(.debug_str_offsets) }
    .symtab   0 : { *(.symtab) }
    .strtab   0 : { *(.strtab) }
    .shstrtab 0 : { *(.shstrtab) }

    /* What a position-dependent kernel must not contain. */
    .got       : { *(.got) *(.got.plt) *(.igot) *(.igot.plt) }
    .plt       : { *(.plt) *(.plt.*) *(.iplt) }
    .rela.dyn  : { *(.rela.*) *(.rela_*) }

    /DISCARD/ : {
        *(.note.gnu.property)
        *(.note.GNU-stack)
        *(.comment)
    }
}

ASSERT(SIZEOF(.got) == 0, "the kernel must not need a GOT")
ASSERT(SIZEOF(.plt) == 0, "the kernel must not need a PLT")
ASSERT(SIZEOF(.rela.dyn) == 0, "the kernel must not need run-time relocations")

/* 128 MB are mapped at boot: the image, 8 MB of heap, and the page bitmap
 * with its index, 33 KB for each GB of memory.  24 MB of bitmap serve 700 GB. */
ASSERT(kernel_end - KERNEL_BASE <= 96 * 1024 * 1024,
       "the kernel image leaves too little of the 128 MB mapped at boot")

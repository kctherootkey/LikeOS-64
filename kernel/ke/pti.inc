; The change between the program's page tables and the kernel's on the way in
; and out (kernel/mm/pti.h says what they are).
;
; The first table of an address space, the kernel's, begins on a boundary of
; 8 KB, and the program's is the page behind it: one bit of CR3 leads from one
; to the other, and another from one's number (PCID) to the other's.  Nothing
; has to be read from memory for the way in.
;
; Most processors have no need of this.  Where the entry code has to do more
; for it there is a place of five bytes that do nothing (PTI_SITE), and only
; when pti_init() has decided for page tables of their own it writes a jump
; there, to code that stands behind the usual one and jumps back.
;
; Copyright (C) 2026 The LikeOS Project

%ifndef PTI_INC
%define PTI_INC

%define PTI_CR3_USER            0x1800      ; PTI_CR3_USER_TABLE | _USER_PCID
%define PERCPU_ENTRY_USER_CR3   192         ; percpu_t::entry_user_cr3
%define PERCPU_KERNEL_RSP       184         ; percpu_t::syscall_kernel_rsp
; These two on the second page, which the program's tables map as well.
%define PERCPU_ENTRY_SCRATCH    4104        ; percpu_t::entry_scratch
%define PERCPU_TSS_RSP0         4116        ; percpu_t::tss.rsp0

; Nothing, or a jump to %1.
%macro PTI_SITE 1
%%site:
    db 0x0F, 0x1F, 0x44, 0x00, 0x00
[section .pti_sites progbits alloc noexec nowrite align=4]
    dd %%site - $
    dd %1 - $
__SECT__
%endmacro

; An instruction that sets bit 63, "keep the translations", of what goes into
; CR3.  Without PCID that bit has to be 0: pti_init() removes the instruction.
%macro PTI_NO_FLUSH 1
%%insn:
    bts %1, 63
%%end:
[section .pti_nopcid progbits alloc noexec nowrite align=4]
    dd %%insn - $
    dd %%end - %%insn
__SECT__
%endmacro

; Nothing, or CLAC where the processors have SMAP (pti_entry_clac): RFLAGS.AC
; is the program's until here.
%macro CLEAR_AC 0
%%insn:
    db 0x0F, 0x1F, 0x00
%%end:
[section .pti_clac progbits alloc noexec nowrite align=4]
    dd %%insn - $
    dd %%end - %%insn
__SECT__
%endmacro

; Loads the kernel's page tables, whichever are loaded.  Only what they and the
; program's have in common may be touched before.  Changes %1 and the flags.
%macro TO_KERNEL_CR3 1
    mov %1, cr3
    PTI_NO_FLUSH %1
    and %1, ~PTI_CR3_USER
    mov cr3, %1
%endmacro

; What the program's page tables are loaded with, into %1.  pti_load() has
; left it, without bit 63 when translations have to go: once.
%macro GET_USER_CR3 1
    mov %1, [gs:PERCPU_ENTRY_USER_CR3]
    test %1, %1
    js %%keep
    PTI_NO_FLUSH qword [gs:PERCPU_ENTRY_USER_CR3]
%%keep:
%endmacro

%endif

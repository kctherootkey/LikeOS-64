; GDT Assembly functions for LikeOS
; 64-bit GDT loading functions
;
; Copyright (C) 2026 The LikeOS Project

%include "kernel/ke/orc.inc"

[BITS 64]

section .text

global gdt_flush

; Load GDT
gdt_flush:
    ORC_CALL 8
    lgdt [rdi]          ; Load GDT from pointer in RDI

    ; Reload segment registers
    mov ax, 0x10        ; Data segment selector
    mov ds, ax
    mov es, ax
    mov fs, ax
    mov gs, ax
    mov ss, ax

    ; Far return to reload CS
    ORC_CALL_PUSH 0x08  ; Code segment selector
    lea rax, [rel .reload_cs]
    ORC_CALL_PUSH rax
    retfq               ; Far return

.reload_cs:
    ORC_CALL 8
    ret

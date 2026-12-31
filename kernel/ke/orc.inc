; Unwind hints for assembly code
;
; kernel/ke/unwind.c finds the caller of any instruction in a table that
; host/orcgen.py makes when the kernel is linked: from .eh_frame for C code,
; and for the code in these files from the hints below.  A hint says what holds
; from the place it stands at until the next one.  They go into a section that
; is not loaded; no instruction is added.
;
; Every place where the stack pointer moves needs one, or the trace of an NMI
; that strikes there goes wrong.  Code without any hint does not link.
;
; The numbers are those of kernel/ke/unwind.h.
;
; Copyright (C) 2026 The LikeOS Project

%ifndef ORC_INC
%define ORC_INC

%define ORC_REG_BP      6
%define ORC_REG_SP      7

%define ORC_T_CALL      1
%define ORC_T_REGS      2
%define ORC_T_IRET      3
%define ORC_T_END       4

%define ORC_BP_SAME     0
%define ORC_BP_CFA      1

; %1 sp_off, %2 bp_off, %3 sp_reg, %4 bp_rule, %5 type
%macro ORC_HINT 5
%push orc
[section .orc_hints noalloc noexec nowrite align=1]
    dq %$here
    dw %1, %2
    db %3, %4, %5, 0
__SECT__
%$here:
%pop
%endmacro

; Nobody called this: entered from user mode, or the first code on a stack.
%macro ORC_END 0
    ORC_HINT 0, 0, ORC_REG_SP, ORC_BP_SAME, ORC_T_END
%endmacro

; A function: the return address lies %1 - 8 bytes above RSP (8 at entry).
%macro ORC_CALL 1
%assign orc_off %1
    ORC_HINT orc_off, 0, ORC_REG_SP, ORC_BP_SAME, ORC_T_CALL
%endmacro

; The same when the caller's RBP is saved %2 bytes below the caller's RSP.
%macro ORC_CALL_BP 2
%assign orc_off %1
    ORC_HINT orc_off, -(%2), ORC_REG_SP, ORC_BP_CFA, ORC_T_CALL
%endmacro

; Interrupted code: the frame IRETQ will take lies %1 bytes above RSP, and
; RBP is still (or again) that of the interrupted code.
%macro ORC_IRET 1
%assign orc_off %1
    ORC_HINT orc_off, 0, ORC_REG_SP, ORC_BP_SAME, ORC_T_IRET
%endmacro

; push and pop that keep the current ORC_CALL or ORC_IRET right
%macro ORC_IRET_PUSH 1
    push %1
    ORC_IRET orc_off + 8
%endmacro
%macro ORC_IRET_POP 1
    pop %1
    ORC_IRET orc_off - 8
%endmacro
%macro ORC_CALL_PUSH 1
    push %1
    ORC_CALL orc_off + 8
%endmacro

; The full register frame (15 registers, vector, error code, IRETQ frame) lies
; %1 bytes above RBP / RSP; the frame's RIP is 136 bytes into it.
%macro ORC_REGS_BP 0
    ORC_HINT 136, 0, ORC_REG_BP, ORC_BP_SAME, ORC_T_REGS
%endmacro
; The same where RSP is what points to it, and RBP is anything.
%macro ORC_REGS_SP 0
    ORC_HINT 136, 0, ORC_REG_SP, ORC_BP_SAME, ORC_T_REGS
%endmacro
; RSP moves, but RBP still points to the frame, and RBP's own place in it
; (64 bytes into the frame) has not been popped.
%macro ORC_REGS_POPPING 0
    ORC_HINT 136, 64 - 136, ORC_REG_BP, ORC_BP_CFA, ORC_T_IRET
%endmacro

%endif

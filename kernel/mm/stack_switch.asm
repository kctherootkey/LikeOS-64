; LikeOS Stack Switch Assembly
; Switches to a new stack and calls a function on it
;
; Copyright (C) 2026 The LikeOS Project

%include "kernel/ke/orc.inc"

section .text
global switch_stack_and_call

; void switch_stack_and_call(uint64_t new_rsp, void (*func)(void))
; Parameters:
;   rdi = new_rsp (new stack pointer)
;   rsi = func (function to call on new stack)
;
; This function switches to the new stack and calls the function.
; It does NOT return - the called function must continue execution.
switch_stack_and_call:
    ORC_END                 ; the first code on the new stack
    ; Switch to the new stack
    mov rsp, rdi

    ; Clear rbp to mark stack bottom
    xor rbp, rbp

    ; The calling convention wants RSP 16-byte aligned AT the call, so the
    ; callee starts with RSP = 8 mod 16 once the return address is pushed.
    and rsp, ~0xF

    ; Call the function (address is in rsi)
    call rsi

    ; The function should not return, but if it does, halt
.hang:
    hlt
    jmp .hang

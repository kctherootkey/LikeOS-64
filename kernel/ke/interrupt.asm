; LikeOS Interrupt Handlers
; Assembly stubs for 64-bit interrupt handling
;
; Copyright (C) 2026 The LikeOS Project

[BITS 64]

section .text

; External C functions
extern exception_handler
extern irq_handler

; Export symbols
global idt_flush

; Load IDT descriptor
idt_flush:
    mov rax, rdi    ; Get IDT descriptor pointer (first parameter in RDI)
    lidt [rax]      ; Load IDT
    ret

; Common interrupt handler macro
%macro ISR_NOERRCODE 1
global isr%1
isr%1:
    cli                 ; Disable interrupts
    push 0              ; Push dummy error code
    push %1             ; Push interrupt number
    jmp isr_common_stub
%endmacro

%macro ISR_ERRCODE 1
global isr%1
isr%1:
    cli                 ; Disable interrupts
    push %1             ; Push interrupt number
    jmp isr_common_stub
%endmacro

; The vectors with a stack of their own (IST): see isr_ist_stub
%macro ISR_IST_NOERRCODE 1
global isr%1
isr%1:
    cli
    push 0
    push %1
    jmp isr_ist_stub
%endmacro

%macro ISR_IST_ERRCODE 1
global isr%1
isr%1:
    cli
    push %1
    jmp isr_ist_stub
%endmacro

%macro IRQ 2
global irq%1
irq%1:
    cli
    push 0              ; Push dummy error code
    push %2             ; Push IRQ number
    jmp irq_common_stub
%endmacro

extern exception_handler
extern irq_handler

; ----------------------------------------------------------------------------
; Which GS base is loaded
;
; In kernel mode %gs addresses the per-CPU data, in user mode it belongs to
; the program, which may give it any value (arch_prctl, or the wrgsbase
; instruction, of which the kernel hears nothing).  SWAPGS exchanges the two:
; exactly once on every way in from user mode, exactly once on every way back
; out.  The only thing that says which of the two is loaded is the privilege
; level that was interrupted -- never the value itself.
;
; Interrupts are off wherever the program's base is loaded in kernel mode, so
; an interrupt can rely on that rule.  Three events come regardless of it and
; have stubs of their own below (isr_ist_stub); a fault of the final IRETQ is
; told by its address (isr_common_stub).
; ----------------------------------------------------------------------------
%define FRAME_RIP       136         ; past 15 registers, vector, error code
%define FRAME_CS        144
%define FRAME_RSP       160
%define FRAME_PERCPU    176         ; isr_ist_stub: see ist_set_percpu()
%define MSR_GS_BASE     0xC0000101

; The way out to user mode: RSP points to the IRETQ frame, and every other
; register already holds the user's value.
global return_to_user
return_to_user:
    cli
    swapgs
user_iretq:
    iretq

; Common ISR stub for exceptions
isr_common_stub:
    ; Save all integer registers
    push rax
    push rbx
    push rcx
    push rdx
    push rsi
    push rdi
    push rbp
    push r8
    push r9
    push r10
    push r11
    push r12
    push r13
    push r14
    push r15

    ; rdi = GPR frame pointer for C handler
    mov rdi, rsp

    ; The ABI the C handlers are compiled against requires DF=0, and the CPU
    ; does NOT clear it on exception delivery: an interrupted user `rep movs`
    ; running downward (memmove copying backward sets DF) hands the kernel
    ; DF=1, and every kernel `rep stos`/`rep movs` from then until the iretq
    ; runs BACKWARD -- writing below its buffer instead of into it.  That was
    ; a page-in's neighbouring frame being shredded by an ordinary memset:
    ; program text corrupted by a copy that never overflowed anything.  The
    ; user's own DF comes back with RFLAGS on the iretq.
    cld

    ; Check if we came from user mode: CS is at [rsp + 144]
    ; Stack layout after 15 GPR pushes + 2 macro pushes:
    ;   [rsp+0]=r15 ... [rsp+112]=rax [rsp+120]=int# [rsp+128]=err [rsp+136]=RIP [rsp+144]=CS
    xor r15, r15
    mov rax, [rsp + FRAME_CS]
    test rax, 3
    jz .isr_from_kernel     ; CPL=0 → kernel mode, skip XMM save
    swapgs

.isr_from_user:
    ; User mode: save XMM0-15 on kernel stack (256 bytes, movdqu = no alignment needed)
    sub rsp, 256
    movdqu [rsp +   0], xmm0
    movdqu [rsp +  16], xmm1
    movdqu [rsp +  32], xmm2
    movdqu [rsp +  48], xmm3
    movdqu [rsp +  64], xmm4
    movdqu [rsp +  80], xmm5
    movdqu [rsp +  96], xmm6
    movdqu [rsp + 112], xmm7
    movdqu [rsp + 128], xmm8
    movdqu [rsp + 144], xmm9
    movdqu [rsp + 160], xmm10
    movdqu [rsp + 176], xmm11
    movdqu [rsp + 192], xmm12
    movdqu [rsp + 208], xmm13
    movdqu [rsp + 224], xmm14
    movdqu [rsp + 240], xmm15
    mov r15, 1              ; flag: XMM state saved

    jmp .isr_call

.isr_from_kernel:
    ; The IRETQ of return_to_user can fault: the address it is to return to
    ; may be one no program can run at (a signal handler set to nonsense, a
    ; register written by a debugger).  The processor reports that in kernel
    ; mode although the program's GS base is loaded already.  It is the
    ; program's fault, so make it look like one: the frame that could not be
    ; loaded replaces the one of the IRETQ itself.
    lea rax, [rel user_iretq]
    cmp [rsp + FRAME_RIP], rax
    jne .isr_call
    swapgs
    mov rax, [rsp + FRAME_RSP]      ; where IRETQ read its frame
%assign i 0
%rep 5
    mov rcx, [rax + i]
    mov [rsp + FRAME_RIP + i], rcx
%assign i i+8
%endrep
    jmp .isr_from_user

.isr_call:
    ; rdi still points to GPR frame (set before XMM save)
    call exception_handler

    ; Restore XMM if we saved them
    test r15, r15
    jz .isr_no_xmm
    movdqu xmm0,  [rsp +   0]
    movdqu xmm1,  [rsp +  16]
    movdqu xmm2,  [rsp +  32]
    movdqu xmm3,  [rsp +  48]
    movdqu xmm4,  [rsp +  64]
    movdqu xmm5,  [rsp +  80]
    movdqu xmm6,  [rsp +  96]
    movdqu xmm7,  [rsp + 112]
    movdqu xmm8,  [rsp + 128]
    movdqu xmm9,  [rsp + 144]
    movdqu xmm10, [rsp + 160]
    movdqu xmm11, [rsp + 176]
    movdqu xmm12, [rsp + 192]
    movdqu xmm13, [rsp + 208]
    movdqu xmm14, [rsp + 224]
    movdqu xmm15, [rsp + 240]
    add rsp, 256

.isr_no_xmm:
    ; Restore all integer registers
    pop r15
    pop r14
    pop r13
    pop r12
    pop r11
    pop r10
    pop r9
    pop r8
    pop rbp
    pop rdi
    pop rsi
    pop rdx
    pop rcx
    pop rbx
    pop rax

    ; Clean up error code and interrupt number
    add rsp, 16

    ; Return from interrupt
    ; NOTE: iretq restores RFLAGS (including IF) from the stack frame,
    ; so interrupts are automatically re-enabled when returning to code
    ; that had them enabled.  Do NOT use 'sti' here — it opens a window
    ; where a timer IRQ can fire between sti and iretq, potentially
    ; causing a context switch that corrupts the IRET frame.
    test byte [rsp + 8], 3
    jnz return_to_user
    iretq

; NMI, double fault and machine check: they strike at any instruction,
; including those between a SWAPGS and the change of privilege it belongs to,
; where the interrupted privilege level does not tell which GS base is loaded.
; Each runs on a stack of its own CPU, and the per-CPU pointer lies at the top
; of that stack: from kernel mode it is loaded whatever was there before, and
; what was there comes back afterwards.
isr_ist_stub:
    push rax
    push rbx
    push rcx
    push rdx
    push rsi
    push rdi
    push rbp
    push r8
    push r9
    push r10
    push r11
    push r12
    push r13
    push r14
    push r15

    mov rdi, rsp
    cld

    xor r15, r15                    ; flag: XMM state saved
    xor r14, r14                    ; flag: GS base to be put back (r12)
    test qword [rsp + FRAME_CS], 3
    jnz .ist_from_user

    mov ecx, MSR_GS_BASE
    rdmsr
    shl rdx, 32
    or rax, rdx
    mov r12, rax
    mov rdx, [rsp + FRAME_PERCPU]
    test rdx, rdx                   ; before the per-CPU data exists
    jz .ist_call
    cmp rdx, rax
    je .ist_call
    mov rax, rdx
    shr rdx, 32
    wrmsr
    mov r14, 1
    jmp .ist_call

.ist_from_user:
    swapgs
    sub rsp, 256
%assign i 0
%rep 16
    movdqu [rsp + i*16], xmm%+i
%assign i i+1
%endrep
    mov r15, 1

.ist_call:
    call exception_handler

    test r15, r15
    jz .ist_no_xmm
%assign i 0
%rep 16
    movdqu xmm%+i, [rsp + i*16]
%assign i i+1
%endrep
    add rsp, 256
.ist_no_xmm:
    test r14, r14
    jz .ist_gs_done
    mov ecx, MSR_GS_BASE
    mov rax, r12
    mov rdx, r12
    shr rdx, 32
    wrmsr
.ist_gs_done:
    pop r15
    pop r14
    pop r13
    pop r12
    pop r11
    pop r10
    pop r9
    pop r8
    pop rbp
    pop rdi
    pop rsi
    pop rdx
    pop rcx
    pop rbx
    pop rax
    add rsp, 16
    test byte [rsp + 8], 3
    jnz return_to_user
    iretq

; Common IRQ stub
irq_common_stub:
    ; Save all integer registers
    push rax
    push rbx
    push rcx
    push rdx
    push rsi
    push rdi
    push rbp
    push r8
    push r9
    push r10
    push r11
    push r12
    push r13
    push r14
    push r15

    ; rdi = GPR frame pointer for C handler
    mov rdi, rsp
    cld                        ; ABI: DF=0 for C code; the CPU does not clear it on interrupt entry

    ; Check if we came from user mode: CS is at [rsp + 144]
    xor r15, r15
    mov rax, [rsp + FRAME_CS]
    test rax, 3
    jz .irq_call            ; CPL=0 → kernel mode, skip XMM save
    swapgs

    ; User mode: save XMM0-15 on kernel stack (256 bytes, movdqu = no alignment needed)
    sub rsp, 256
    movdqu [rsp +   0], xmm0
    movdqu [rsp +  16], xmm1
    movdqu [rsp +  32], xmm2
    movdqu [rsp +  48], xmm3
    movdqu [rsp +  64], xmm4
    movdqu [rsp +  80], xmm5
    movdqu [rsp +  96], xmm6
    movdqu [rsp + 112], xmm7
    movdqu [rsp + 128], xmm8
    movdqu [rsp + 144], xmm9
    movdqu [rsp + 160], xmm10
    movdqu [rsp + 176], xmm11
    movdqu [rsp + 192], xmm12
    movdqu [rsp + 208], xmm13
    movdqu [rsp + 224], xmm14
    movdqu [rsp + 240], xmm15
    mov r15, 1              ; flag: XMM state saved

.irq_call:
    ; rdi still points to GPR frame (set before XMM save)
    call irq_handler

    ; Restore XMM if we saved them
    test r15, r15
    jz .irq_no_xmm
    movdqu xmm0,  [rsp +   0]
    movdqu xmm1,  [rsp +  16]
    movdqu xmm2,  [rsp +  32]
    movdqu xmm3,  [rsp +  48]
    movdqu xmm4,  [rsp +  64]
    movdqu xmm5,  [rsp +  80]
    movdqu xmm6,  [rsp +  96]
    movdqu xmm7,  [rsp + 112]
    movdqu xmm8,  [rsp + 128]
    movdqu xmm9,  [rsp + 144]
    movdqu xmm10, [rsp + 160]
    movdqu xmm11, [rsp + 176]
    movdqu xmm12, [rsp + 192]
    movdqu xmm13, [rsp + 208]
    movdqu xmm14, [rsp + 224]
    movdqu xmm15, [rsp + 240]
    add rsp, 256

.irq_no_xmm:
    ; Restore all integer registers
    pop r15
    pop r14
    pop r13
    pop r12
    pop r11
    pop r10
    pop r9
    pop r8
    pop rbp
    pop rdi
    pop rsi
    pop rdx
    pop rcx
    pop rbx
    pop rax

    ; Clean up error code and interrupt number
    add rsp, 16

    ; Return from interrupt (interrupts automatically re-enabled)
    test byte [rsp + 8], 3
    jnz return_to_user
    iretq

; CPU Exception handlers
ISR_NOERRCODE 0         ; Division by zero
ISR_NOERRCODE 1         ; Debug exception
ISR_IST_NOERRCODE 2         ; Non-maskable interrupt
ISR_NOERRCODE 3         ; Breakpoint exception
ISR_NOERRCODE 4         ; Into detected overflow
ISR_NOERRCODE 5         ; Out of bounds exception
ISR_NOERRCODE 6         ; Invalid opcode exception
ISR_NOERRCODE 7         ; No coprocessor exception
ISR_IST_ERRCODE 8         ; Double fault
ISR_NOERRCODE 9         ; Coprocessor segment overrun
ISR_ERRCODE   10        ; Bad TSS
ISR_ERRCODE   11        ; Segment not present
ISR_ERRCODE   12        ; Stack fault
ISR_ERRCODE   13        ; General protection fault
ISR_ERRCODE   14        ; Page fault
ISR_NOERRCODE 15        ; Unknown interrupt exception
ISR_NOERRCODE 16        ; Coprocessor fault
ISR_ERRCODE   17        ; Alignment check exception
ISR_IST_NOERRCODE 18        ; Machine check exception
ISR_NOERRCODE 19        ; Reserved
ISR_NOERRCODE 20        ; Reserved
ISR_NOERRCODE 21        ; Reserved
ISR_NOERRCODE 22        ; Reserved
ISR_NOERRCODE 23        ; Reserved
ISR_NOERRCODE 24        ; Reserved
ISR_NOERRCODE 25        ; Reserved
ISR_NOERRCODE 26        ; Reserved
ISR_NOERRCODE 27        ; Reserved
ISR_NOERRCODE 28        ; Reserved
ISR_NOERRCODE 29        ; Reserved
ISR_NOERRCODE 30        ; Reserved
ISR_NOERRCODE 31        ; Reserved

; IRQ handlers (32-47)
IRQ 0, 32              ; Timer
IRQ 1, 33              ; Keyboard
IRQ 2, 34              ; Cascade
IRQ 3, 35              ; COM2
IRQ 4, 36              ; COM1
IRQ 5, 37              ; LPT2
IRQ 6, 38              ; Floppy disk
IRQ 7, 39              ; LPT1
IRQ 8, 40              ; CMOS clock
IRQ 9, 41              ; Free
IRQ 10, 42              ; Free
IRQ 11, 43              ; Free
IRQ 12, 44              ; PS/2 mouse
IRQ 13, 45              ; FPU
IRQ 14, 46              ; Primary ATA
IRQ 15, 47              ; Secondary ATA
IRQ 16, 48              ; MSI: xHCI USB controller 0 (vector 0x30)
IRQ 17, 49              ; MSI: xHCI USB controller 1 (vector 0x31)

; IOAPIC GSI 18-25 (vectors 50-57)
IRQ 18, 50              ; IOAPIC GSI 18
IRQ 19, 51              ; IOAPIC GSI 19
IRQ 20, 52              ; IOAPIC GSI 20
IRQ 21, 53              ; IOAPIC GSI 21
IRQ 22, 54              ; IOAPIC GSI 22
IRQ 23, 55              ; IOAPIC GSI 23
IRQ 24, 56              ; IOAPIC GSI 24
IRQ 25, 57              ; IOAPIC GSI 25

; ACPI SCI interrupt vector (58)
IRQ 26, 58              ; ACPI SCI (System Control Interrupt)

; E1000 NIC MSI vector (59)
IRQ 27, 59              ; MSI: E1000 NIC

; e1000e NIC (82574L/82583V) MSI vector (60)
IRQ 28, 60              ; MSI: e1000e NIC

; vmxnet3 paravirt NIC MSI vector (61)
IRQ 29, 61              ; MSI: vmxnet3 NIC

; HPET comparator interrupt for the high-resolution timer queue
IRQ 30, 62              ; hrtimer (HPET one-shot comparator)

; ----------------------------------------------------------------------------
; Vectors 63..239: handed out at run time.  63..127 by irq_alloc_vector()
; (MSI/MSI-X lines for drivers that register through kernel/ke/irq.c),
; 128..239 from the per-CPU vector matrix (kernel/ke/irq_matrix.c) for
; request_irq().  One stub each, and a table of their addresses so the IDT
; can be filled in a loop.
; ----------------------------------------------------------------------------
%macro IRQ_VEC 1
global irq_vec%1
irq_vec%1:
    cli
    push 0
    push %1
    jmp irq_common_stub
%endmacro

%assign vec 63
%rep 177
IRQ_VEC vec
%assign vec vec+1
%endrep

section .data
global irq_dyn_stub_table
irq_dyn_stub_table:
%assign vec 63
%rep 177
    dq irq_vec%+vec
%assign vec vec+1
%endrep
section .text

; ============================================================================
; IPI (Inter-Processor Interrupt) Handlers for SMP
; These are high-vector interrupts sent between CPUs via LAPIC
; ============================================================================

extern ipi_handler

; Common IPI stub - same register save/restore as IRQ but calls ipi_handler
ipi_common_stub:
    push rax
    push rbx
    push rcx
    push rdx
    push rsi
    push rdi
    push rbp
    push r8
    push r9
    push r10
    push r11
    push r12
    push r13
    push r14
    push r15

    mov rdi, rsp               ; Pass pointer to register structure
    cld                        ; ABI: DF=0 for C code; the CPU does not clear it on interrupt entry

    ; Check if we came from user mode: CS is at [rsp + 144]
    ; Stack layout after 15 GPR pushes + 2 macro pushes (vector, dummy):
    ;   [rsp+0]=r15 ... [rsp+112]=rax [rsp+120]=vec [rsp+128]=dummy [rsp+136]=RIP [rsp+144]=CS
    xor r15, r15
    mov rax, [rsp + FRAME_CS]
    test rax, 3
    jz .ipi_call            ; CPL=0 → kernel mode, skip XMM save
    swapgs

    ; User mode: save XMM0-15 on kernel stack (256 bytes, movdqu = no alignment needed)
    sub rsp, 256
    movdqu [rsp +   0], xmm0
    movdqu [rsp +  16], xmm1
    movdqu [rsp +  32], xmm2
    movdqu [rsp +  48], xmm3
    movdqu [rsp +  64], xmm4
    movdqu [rsp +  80], xmm5
    movdqu [rsp +  96], xmm6
    movdqu [rsp + 112], xmm7
    movdqu [rsp + 128], xmm8
    movdqu [rsp + 144], xmm9
    movdqu [rsp + 160], xmm10
    movdqu [rsp + 176], xmm11
    movdqu [rsp + 192], xmm12
    movdqu [rsp + 208], xmm13
    movdqu [rsp + 224], xmm14
    movdqu [rsp + 240], xmm15
    mov r15, 1              ; flag: XMM state saved

.ipi_call:
    ; rdi still points to GPR frame (set before XMM save)
    call ipi_handler

    ; Restore XMM if we saved them
    test r15, r15
    jz .ipi_no_xmm
    movdqu xmm0,  [rsp +   0]
    movdqu xmm1,  [rsp +  16]
    movdqu xmm2,  [rsp +  32]
    movdqu xmm3,  [rsp +  48]
    movdqu xmm4,  [rsp +  64]
    movdqu xmm5,  [rsp +  80]
    movdqu xmm6,  [rsp +  96]
    movdqu xmm7,  [rsp + 112]
    movdqu xmm8,  [rsp + 128]
    movdqu xmm9,  [rsp + 144]
    movdqu xmm10, [rsp + 160]
    movdqu xmm11, [rsp + 176]
    movdqu xmm12, [rsp + 192]
    movdqu xmm13, [rsp + 208]
    movdqu xmm14, [rsp + 224]
    movdqu xmm15, [rsp + 240]
    add rsp, 256

.ipi_no_xmm:
    pop r15
    pop r14
    pop r13
    pop r12
    pop r11
    pop r10
    pop r9
    pop r8
    pop rbp
    pop rdi
    pop rsi
    pop rdx
    pop rcx
    pop rbx
    pop rax

    add rsp, 16                ; Clean up vector number + dummy error code
    test byte [rsp + 8], 3
    jnz return_to_user
    iretq

; Macro for IPI vector stubs (no error code, push vector number)
%macro IPI_STUB 1
global ipi_vector_%1
ipi_vector_%1:
    cli
    push 0              ; Dummy error code
    push %1             ; Push vector number
    jmp ipi_common_stub
%endmacro

; IPI vector stubs
IPI_STUB 0xFB           ; Block softirq (completions from another CPU)
IPI_STUB 0xFC           ; Reschedule
IPI_STUB 0xFD           ; Halt CPU
IPI_STUB 0xFE           ; TLB shootdown
IPI_STUB 0xFF           ; LAPIC spurious interrupt
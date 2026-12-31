; LikeOS Interrupt Handlers
; Assembly stubs for 64-bit interrupt handling
;
; Copyright (C) 2026 The LikeOS Project

%include "kernel/ke/orc.inc"
%include "kernel/ke/pti.inc"

[BITS 64]

section .text

; External C functions
extern exception_handler
extern irq_handler

; Export symbols
global idt_flush

; Load IDT descriptor
idt_flush:
    ORC_CALL 8
    mov rax, rdi    ; Get IDT descriptor pointer (first parameter in RDI)
    lidt [rax]      ; Load IDT
    ret

; From here on, all that runs before the kernel's page tables are loaded or
; after the program's are (kernel.lds).
section .entry.text progbits alloc exec nowrite align=16

; Common interrupt handler macro
%macro ISR_NOERRCODE 1
global isr%1
isr%1:
    ORC_IRET 0
    cli                 ; Disable interrupts
    ORC_IRET_PUSH 0     ; Push dummy error code
    ORC_IRET_PUSH %1    ; Push interrupt number
    jmp isr_common_stub
%endmacro

%macro ISR_ERRCODE 1
global isr%1
isr%1:
    ORC_IRET 8
    cli                 ; Disable interrupts
    ORC_IRET_PUSH %1    ; Push interrupt number
    jmp isr_common_stub
%endmacro

; The vectors with a stack of their own (IST): see isr_ist_stub
%macro ISR_IST_NOERRCODE 1
global isr%1
isr%1:
    ORC_IRET 0
    cli
    ORC_IRET_PUSH 0
    ORC_IRET_PUSH %1
    jmp isr_ist_stub
%endmacro

%macro ISR_IST_ERRCODE 1
global isr%1
isr%1:
    ORC_IRET 8
    cli
    ORC_IRET_PUSH %1
    jmp isr_ist_stub
%endmacro

%macro IRQ 2
global irq%1
irq%1:
    ORC_IRET 0
    cli
    ORC_IRET_PUSH 0     ; Push dummy error code
    ORC_IRET_PUSH %2    ; Push IRQ number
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
; an interrupt can rely on that rule.  Four events come regardless of it and
; have stubs of their own below (isr_ist_stub); a fault of the final IRETQ is
; told by its address (isr_common_stub).
; ----------------------------------------------------------------------------
%define FRAME_RIP       136         ; past 15 registers, vector, error code
%define FRAME_ERROR     128
%define FRAME_CS        144
%define FRAME_RSP       160
%define FRAME_SIZE      176
%define FRAME_CPU       176         ; isr_ist_stub: see cpu_area_create()
%define CPU_AREA_SIZE   24          ; struct cpu_area, percpu comes first
%define MSR_GS_BASE     0xC0000101

; The registers of the interrupted code, between the vector and error code the
; stub pushed and the frame the processor pushed.  RBP then points to them for
; as long as C code runs: it is how a stack trace finds them (user mode has 256
; bytes of vector registers below them, kernel mode has not).
%macro PUSH_REGS 0
    ORC_IRET 16
    ORC_IRET_PUSH rax
    ORC_IRET_PUSH rbx
    ORC_IRET_PUSH rcx
    ORC_IRET_PUSH rdx
    ORC_IRET_PUSH rsi
    ORC_IRET_PUSH rdi
    ORC_IRET_PUSH rbp
    ORC_IRET_PUSH r8
    ORC_IRET_PUSH r9
    ORC_IRET_PUSH r10
    ORC_IRET_PUSH r11
    ORC_IRET_PUSH r12
    ORC_IRET_PUSH r13
    ORC_IRET_PUSH r14
    ORC_IRET_PUSH r15
    mov rbp, rsp
    ORC_REGS_BP
%endmacro

%macro POP_REGS 0
    pop r15
    ORC_REGS_POPPING
    pop r14
    pop r13
    pop r12
    pop r11
    pop r10
    pop r9
    pop r8
    pop rbp
    ORC_IRET 64
    ORC_IRET_POP rdi
    ORC_IRET_POP rsi
    ORC_IRET_POP rdx
    ORC_IRET_POP rcx
    ORC_IRET_POP rbx
    ORC_IRET_POP rax
%endmacro

; RSP points to the registers of a program (PUSH_REGS), on the stack of an
; event or on the one a program is left on when it has page tables of its own:
; move them to the task's stack, to where they would lie had the processor
; begun there.  The kernel's GS base and page tables are loaded.
%macro TO_TASK_STACK 0
    ORC_REGS_SP
    mov rax, [gs:PERCPU_KERNEL_RSP]
    sub rax, FRAME_SIZE
%assign i 0
%rep FRAME_SIZE / 8
    mov rcx, [rsp + i]
    mov [rax + i], rcx
%assign i i+8
%endrep
    mov rsp, rax
    mov rbp, rax
    ORC_REGS_BP
    mov rdi, rax
%endmacro

; The registers at RSP belong to a fault of the IRETQ to user mode: the frame
; that could not be loaded replaces the one of the IRETQ itself.
%macro FRAME_OF_PROGRAM 0
    mov rax, [rsp + FRAME_RSP]      ; where IRETQ read its frame
    ; CS first: with the rest half copied a stack trace (of an NMI that
    ; strikes here) must already take it for the program's.
    mov rcx, [rax + 8]
    mov [rsp + FRAME_CS], rcx
%assign i 0
%rep 5
    mov rcx, [rax + i]
    mov [rsp + FRAME_RIP + i], rcx
%assign i i+8
%endrep
%endmacro

; Back to code of the kernel without IRETQ, which tells the processor that an
; NMI has been dealt with.  An exception inside the handler of one must not say
; so: the next NMI would start at the top of the same stack, over what the
; first has there.  RIP goes to where a RET finds it, below what the
; interrupted code has on its stack; that may be inside this frame, but then it
; is above RIP, CS, RFLAGS and RSP or in place of SS.
%macro PREPARE_RETURN_IN_NMI 0
    mov rax, [rsp + FRAME_RSP]
    mov rcx, [rsp + FRAME_RIP]
    sub rax, 8
    mov [rax], rcx
    mov [rsp + FRAME_ERROR], rax
%endmacro

; The way out to user mode: RSP points to the IRETQ frame, and every other
; register already holds the user's value.
global return_to_user
return_to_user:
    ORC_IRET 0
    PTI_SITE pti_return_to_user
    cli
    swapgs
user_iretq:
    iretq

; Common ISR stub for exceptions
isr_common_stub:
    ; Save all integer registers
    PUSH_REGS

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
    CLEAR_AC

    ; Check if we came from user mode: CS is at [rsp + 144]
    ; Stack layout after 15 GPR pushes + 2 macro pushes:
    ;   [rsp+0]=r15 ... [rsp+112]=rax [rsp+120]=int# [rsp+128]=err [rsp+136]=RIP [rsp+144]=CS
    xor r15, r15
    mov rax, [rsp + FRAME_CS]
    test rax, 3
    jz .isr_from_kernel     ; CPL=0 → kernel mode, skip XMM save
    swapgs
    PTI_SITE pti_isr_from_user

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
    ; program's fault, so make it look like one.
    PTI_SITE pti_isr_from_kernel
    lea rax, [rel user_iretq]
    cmp [rsp + FRAME_RIP], rax
    jne .isr_call
    swapgs
    FRAME_OF_PROGRAM
    jmp .isr_from_user

.isr_call:
    ; rdi still points to GPR frame (set before XMM save)
    call exception_handler

    ; Restore XMM if we saved them
    test r15, r15
    jz .isr_to_kernel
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
    POP_REGS

    ; Clean up error code and interrupt number
    add rsp, 16
    ORC_IRET 0

    ; Return from interrupt
    ; NOTE: iretq restores RFLAGS (including IF) from the stack frame,
    ; so interrupts are automatically re-enabled when returning to code
    ; that had them enabled.  Do NOT use 'sti' here — it opens a window
    ; where a timer IRQ can fire between sti and iretq, potentially
    ; causing a context switch that corrupts the IRET frame.
    test byte [rsp + 8], 3
    jnz return_to_user
    iretq

.isr_to_kernel:
    ORC_REGS_BP
    test eax, eax
    jz .isr_no_xmm
    PREPARE_RETURN_IN_NMI
    jmp return_in_nmi

; See PREPARE_RETURN_IN_NMI.
return_in_nmi:
    ORC_REGS_BP
    POP_REGS
    ORC_IRET_PUSH qword [rsp + 32]  ; RFLAGS
    popfq
    ORC_IRET 16
    mov rsp, [rsp + 8]              ; left in the place of the error code
    ORC_CALL 8
    ret

; NMI, double fault, machine check and debug exception: they strike at any
; instruction, including those between a SWAPGS and the change of privilege it
; belongs to, where the interrupted privilege level does not tell which GS base
; is loaded, nor which page tables.  (A debug exception does so when a program
; loads SS from memory it watches: the processor holds the exception back for
; one instruction, and if that is SYSCALL it comes at the first one of the
; kernel, with the program's stack pointer.)
;
; Each runs on a stack of its own CPU, and the number of the CPU lies at the
; top of that stack: from kernel mode the per-CPU pointer is loaded whatever was
; there before, and what was there comes back afterwards.  From user mode there
; is nothing special about them, and they go on on the task's stack.
extern cpu_areas
isr_ist_stub:
    PUSH_REGS

    mov rdi, rsp
    cld
    CLEAR_AC

    xor r13d, r13d                  ; CR3 to be put back, 0: none
    PTI_SITE pti_ist_in
.ist_tables_in:
    test qword [rsp + FRAME_CS], 3
    jnz .ist_from_user

    xor r14d, r14d                  ; flag: GS base to be put back (r12)
    mov ecx, MSR_GS_BASE
    rdmsr
    shl rdx, 32
    or rax, rdx
    mov r12, rax
    mov rdx, [rsp + FRAME_CPU]
    test rdx, rdx                   ; before the per-CPU data exists
    jz .ist_call
    lea r15, [rel cpu_areas]
    imul rdx, rdx, CPU_AREA_SIZE    ; (they are counted from 1)
    mov rdx, [r15 + rdx - CPU_AREA_SIZE]
    cmp rdx, rax
    je .ist_call
    mov rax, rdx
    shr rdx, 32
    wrmsr
    mov r14, 1
    jmp .ist_call

.ist_from_user:
    swapgs
    TO_TASK_STACK
    jmp isr_common_stub.isr_from_user

.ist_call:
    call exception_handler
    mov r15d, eax
    test eax, eax
    jz .ist_gs
    PREPARE_RETURN_IN_NMI
.ist_gs:
    test r14, r14
    jz .ist_gs_done
    mov ecx, MSR_GS_BASE
    mov rax, r12
    mov rdx, r12
    shr rdx, 32
    wrmsr
.ist_gs_done:
    PTI_SITE pti_ist_out
.ist_tables_out:
    test r15d, r15d
    jnz return_in_nmi
    POP_REGS
    add rsp, 16
    ORC_IRET 0
    iretq

; Common IRQ stub
irq_common_stub:
    ; Save all integer registers
    PUSH_REGS

    ; rdi = GPR frame pointer for C handler
    mov rdi, rsp
    cld                        ; ABI: DF=0 for C code; the CPU does not clear it on interrupt entry
    CLEAR_AC

    ; Check if we came from user mode: CS is at [rsp + 144]
    xor r15, r15
    mov rax, [rsp + FRAME_CS]
    test rax, 3
    jz .irq_call            ; CPL=0 → kernel mode, skip XMM save
    swapgs
    PTI_SITE pti_irq_from_user
.irq_from_user:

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
    POP_REGS

    ; Clean up error code and interrupt number
    add rsp, 16
    ORC_IRET 0

    ; Return from interrupt (interrupts automatically re-enabled)
    test byte [rsp + 8], 3
    jnz return_to_user
    iretq

; CPU Exception handlers
ISR_NOERRCODE 0         ; Division by zero
ISR_IST_NOERRCODE 1         ; Debug exception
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
    ORC_IRET 0
    cli
    ORC_IRET_PUSH 0
    ORC_IRET_PUSH %1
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
section .entry.text

; ============================================================================
; IPI (Inter-Processor Interrupt) Handlers for SMP
; These are high-vector interrupts sent between CPUs via LAPIC
; ============================================================================

extern ipi_handler

; Common IPI stub - same register save/restore as IRQ but calls ipi_handler
ipi_common_stub:
    PUSH_REGS

    mov rdi, rsp               ; Pass pointer to register structure
    cld                        ; ABI: DF=0 for C code; the CPU does not clear it on interrupt entry
    CLEAR_AC

    ; Check if we came from user mode: CS is at [rsp + 144]
    ; Stack layout after 15 GPR pushes + 2 macro pushes (vector, dummy):
    ;   [rsp+0]=r15 ... [rsp+112]=rax [rsp+120]=vec [rsp+128]=dummy [rsp+136]=RIP [rsp+144]=CS
    xor r15, r15
    mov rax, [rsp + FRAME_CS]
    test rax, 3
    jz .ipi_call            ; CPL=0 → kernel mode, skip XMM save
    swapgs
    PTI_SITE pti_ipi_from_user
.ipi_from_user:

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
    POP_REGS

    add rsp, 16                ; Clean up vector number + dummy error code
    ORC_IRET 0
    test byte [rsp + 8], 3
    jnz return_to_user
    iretq

; Macro for IPI vector stubs (no error code, push vector number)
%macro IPI_STUB 1
global ipi_vector_%1
ipi_vector_%1:
    ORC_IRET 0
    cli
    ORC_IRET_PUSH 0     ; Dummy error code
    ORC_IRET_PUSH %1    ; Push vector number
    jmp ipi_common_stub
%endmacro

; IPI vector stubs
IPI_STUB 0xFB           ; Block softirq (completions from another CPU)
IPI_STUB 0xFC           ; Reschedule
IPI_STUB 0xFD           ; Halt CPU
IPI_STUB 0xFE           ; TLB shootdown
IPI_STUB 0xFF           ; LAPIC spurious interrupt

; ============================================================================
; With page tables of their own for programs: where the places above lead to
; ============================================================================

; An exception or interrupt from user mode.  It came on the CPU's entry stack,
; which the program's page tables map; the task's stack they do not.
%macro PTI_FROM_USER 2
%1:
    ORC_REGS_BP
    TO_KERNEL_CR3 rax
    TO_TASK_STACK
    jmp %2
%endmacro

PTI_FROM_USER pti_isr_from_user, isr_common_stub.isr_from_user
PTI_FROM_USER pti_irq_from_user, irq_common_stub.irq_from_user
PTI_FROM_USER pti_ipi_from_user, ipi_common_stub.ipi_from_user

; From kernel mode: only the fault of the IRETQ below needs anything.
pti_isr_from_kernel:
    ORC_REGS_BP
    lea rax, [rel pti_iretq]
    cmp [rsp + FRAME_RIP], rax
    jne isr_common_stub.isr_call
    swapgs
    TO_KERNEL_CR3 rax
    FRAME_OF_PROGRAM
    TO_TASK_STACK
    jmp isr_common_stub.isr_from_user

; Events that strike anywhere: which page tables are loaded says CR3 itself.
pti_ist_in:
    ORC_REGS_BP
    mov rax, cr3
    test eax, 0x1000
    jz isr_ist_stub.ist_tables_in
    mov r13, rax
    TO_KERNEL_CR3 rax
    jmp isr_ist_stub.ist_tables_in

pti_ist_out:
    ORC_REGS_BP
    test r13, r13
    jz isr_ist_stub.ist_tables_out
    PTI_NO_FLUSH r13
    mov cr3, r13
    jmp isr_ist_stub.ist_tables_out

; IRETQ reads its frame with the program's page tables loaded: from the entry
; stack.  The program's RDI goes there too.
pti_return_to_user:
    ORC_IRET 0
    cli
    ORC_IRET_PUSH rdi
    ORC_IRET_PUSH rax
    mov rdi, [gs:PERCPU_TSS_RSP0]
%assign i 0
%rep 5
    mov rax, [rsp + 16 + i]
    mov [rdi - 40 + i], rax
%assign i i+8
%endrep
    mov rax, [rsp + 8]
    mov [rdi - 48], rax
    ORC_IRET_POP rax
    lea rsp, [rdi - 48]
    GET_USER_CR3 rdi
    mov cr3, rdi
    ORC_IRET_POP rdi
    swapgs
pti_iretq:
    iretq

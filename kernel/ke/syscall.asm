; LikeOS SYSCALL/SYSRET Entry Point
;
; Copyright (C) 2026 The LikeOS Project

%include "kernel/ke/orc.inc"
%include "kernel/ke/pti.inc"

BITS 64
SECTION .text

extern syscall_handler
extern return_to_user
global syscall_entry

; Per-CPU offsets into percpu_t (must match struct percpu in percpu.h)
%define PERCPU_STACK_RANDOM         8    ; percpu_t::syscall_stack_random
%define PERCPU_STACK_MASK           16   ; percpu_t::syscall_stack_mask
%define PERCPU_SAVED_USER_RIP       24   ; percpu_t::syscall_saved_user_rip
%define PERCPU_SAVED_USER_RFLAGS    32   ; percpu_t::syscall_saved_user_rflags
%define PERCPU_SAVED_USER_RBP       40   ; percpu_t::syscall_saved_user_rbp
%define PERCPU_SAVED_USER_RBX       48   ; percpu_t::syscall_saved_user_rbx
%define PERCPU_SAVED_USER_R12       56   ; percpu_t::syscall_saved_user_r12
%define PERCPU_SAVED_USER_R13       64   ; percpu_t::syscall_saved_user_r13
%define PERCPU_SAVED_USER_R14       72   ; percpu_t::syscall_saved_user_r14
%define PERCPU_SAVED_USER_R15       80   ; percpu_t::syscall_saved_user_r15
%define PERCPU_SAVED_USER_RAX       88   ; percpu_t::syscall_saved_user_rax
%define PERCPU_SIGNAL_PENDING       96   ; percpu_t::syscall_signal_pending
; The rest of the user register file, saved only for sigreturn.  A syscall
; return may clobber these; a signal return may not.  See percpu.h.
%define PERCPU_SAVED_USER_RDI       112
%define PERCPU_SAVED_USER_RSI       120
%define PERCPU_SAVED_USER_RDX       128
%define PERCPU_SAVED_USER_RCX       136
%define PERCPU_SAVED_USER_R8        144
%define PERCPU_SAVED_USER_R9        152
%define PERCPU_SAVED_USER_R10       160
%define PERCPU_SAVED_USER_R11       168
%define PERCPU_SYSCALL_FRAME        176  ; percpu_t::syscall_user_frame
%define PERCPU_SYSCALL_KRSP         184  ; percpu_t::syscall_kernel_rsp
; The second page: all that is touched before anything else of the kernel.
%define PERCPU_SYSCALL_URSP         4096 ; percpu_t::syscall_user_rsp
; Selectors for the IRETQ frame, matching the ones sched.c builds for a new
; task (CS 0x23, SS 0x1B).
%define USER_CS_SEL                 0x23
%define USER_SS_SEL                 0x1B

SECTION .bss
align 16
kernel_syscall_stack:
    resb 8192
kernel_syscall_stack_top:

SECTION .data
; Saved kernel RSP before syscall_handler call (for restoring after context switch)
syscall_saved_ksp:
    dq 0

; NOTE: The following global variables are DEPRECATED and kept only for backward
; compatibility with C code that hasn't been updated yet. The assembly code now
; uses per-CPU storage via GS: prefix for SMP safety.
global syscall_saved_user_rip
global syscall_saved_user_rsp
global syscall_saved_user_rflags
global syscall_saved_user_rbp
global syscall_saved_user_rbx
global syscall_saved_user_r12
global syscall_saved_user_r13
global syscall_saved_user_r14
global syscall_saved_user_r15
global syscall_saved_user_rax
syscall_saved_user_rip:
    dq 0
syscall_saved_user_rsp:
    dq 0
syscall_saved_user_rflags:
    dq 0
syscall_saved_user_rbp:
    dq 0
syscall_saved_user_rbx:
    dq 0
syscall_saved_user_r12:
    dq 0
syscall_saved_user_r13:
    dq 0
syscall_saved_user_r14:
    dq 0
syscall_saved_user_r15:
    dq 0
syscall_saved_user_rax:
    dq 0

; Signal delivery: per-CPU via GS:PERCPU_SIGNAL_PENDING (global kept for compat)
global syscall_signal_pending
syscall_signal_pending:
    dq 0

SECTION .entry.text progbits alloc exec nowrite align=16

; The same for programs with page tables of their own: the task's stack is
; there only once the kernel's are loaded.
global syscall_entry_pti
syscall_entry_pti:
    ORC_END
    swapgs
    mov [gs:PERCPU_SYSCALL_URSP], rsp
    TO_KERNEL_CR3 rsp
    mov rsp, [gs:PERCPU_SYSCALL_KRSP]
    jmp syscall_entry.on_stack

syscall_entry:
    ORC_END                                     ; the caller is the program
    ; The program's GS base out, the per-CPU data in; undone right before each
    ; return to user mode (the rule is explained in interrupt.asm).
    swapgs
    mov [gs:PERCPU_SYSCALL_URSP], rsp
    ; Use per-CPU kernel stack (set by context switch on this CPU)
    mov rsp, [gs:PERCPU_SYSCALL_KRSP]
.on_stack:
    ; DF=0 for kernel C code.  SYSCALL clears only the RFLAGS bits named in
    ; the FMASK MSR, and DF is not among them -- so a syscall issued while the
    ; caller had DF=1 (mid-`std`, e.g. a backward memmove) would run the whole
    ; kernel with backward string ops.  The user's DF returns via R11/sysret.
    cld

    push qword [gs:PERCPU_SYSCALL_URSP]
    push r11
    push rcx

    ; Save user context to PER-CPU storage for fork() and signal handling
    ; At this point: RCX = user RIP, R11 = user RFLAGS
    ; Using GS-relative addressing for SMP safety (each CPU has its own copy)
    mov [gs:PERCPU_SAVED_USER_RIP], rcx        ; RCX = user RIP
    mov [gs:PERCPU_SAVED_USER_RFLAGS], r11     ; R11 = user RFLAGS
    push rax                                    ; Temporarily save syscall number
    mov rax, [gs:PERCPU_SYSCALL_URSP]
    ; Note: user RSP is already in PERCPU_SYSCALL_URSP, no need to duplicate
    pop rax                                     ; Restore syscall number

    ; Save callee-saved registers to per-CPU storage for fork()
    mov [gs:PERCPU_SAVED_USER_RBP], rbp
    mov [gs:PERCPU_SAVED_USER_RBX], rbx
    mov [gs:PERCPU_SAVED_USER_R12], r12
    mov [gs:PERCPU_SAVED_USER_R13], r13
    mov [gs:PERCPU_SAVED_USER_R14], r14
    mov [gs:PERCPU_SAVED_USER_R15], r15

    push rax
    push rbx
    push rdx
    push rsi
    push rdi
    push rbp
    push r8
    push r9
    push r10
    push r12
    push r13
    push r14
    push r15

    mov r9, r8
    mov r8, r10
    mov rcx, rdx
    mov rdx, rsi
    mov rsi, rdi
    mov rdi, rax

    ; Use RBP as frame pointer to remember where our saved registers are
    ; This way we can find them even after sched_yield context switches
    mov rbp, rsp                               ; RBP = top of our saved register area

    ; Publish that frame so C can read the user's ARGUMENT registers, which
    ; nothing else preserves: the per-CPU slots above keep only what a syscall
    ; or a signal return needs.  A debugger inspecting a tracee stopped inside
    ; a syscall has to see rdi/rsi/rdx/r8/r9/r10, and they live only here.
    ; Consumed by syscall_handler while interrupts are still off, because this
    ; slot belongs to the CPU and not to the task.
    mov [gs:PERCPU_SYSCALL_FRAME], rbp

    and rsp, ~0xF
    ; What the call puts on the stack lies elsewhere each time.  The number
    ; goes on from call to call, and every tick adds to it (timer.c).
    imul rax, [gs:PERCPU_STACK_RANDOM], 0x5851F42D
    add rax, 0x14057B7F
    mov [gs:PERCPU_STACK_RANDOM], rax
    shr rax, 32
    and rax, [gs:PERCPU_STACK_MASK]
    sub rsp, rax
    ; Pass the user's 6th syscall argument (original r9, saved at [rbp+40] per
    ; the stack layout documented in the return path) as the 7th C argument on
    ; the stack.  Needed for mmap's `offset`; the register shuffle above only
    ; delivers a1..a5 in registers.  Keep 16-byte alignment: after `sub 8`
    ; then `push`, rsp is 16-aligned at the `call`.  The pushed value is
    ; discarded by the `mov rsp, rbp` on every return path.
    mov rax, [rbp + 40]                        ; user arg6 (saved r9)
    sub rsp, 8
    push rax                                   ; C 7th arg (a6) at [rsp]
    ; NOTE: Interrupts remain DISABLED here. syscall_handler will enable them
    ; AFTER copying per-CPU values to task-local storage (to prevent race condition
    ; where another task overwrites our per-CPU data before we read it).
    call syscall_handler
    cli                                        ; Disable interrupts for return path

    ; Check if signal delivery modified the return context
    ; If per-CPU syscall_signal_pending is non-zero, use modified context for signal handler
    mov rdi, [gs:PERCPU_SIGNAL_PENDING]
    test rdi, rdi
    jnz .signal_return

    ; Normal syscall return path
    ; Restore RSP from RBP (which was preserved through any context switches
    ; since it's a callee-saved register)
    mov rsp, rbp

    ; Store return value where rax will be popped from
    ; Stack layout (from rsp):
    ;   0: r15, 8: r14, 16: r13, 24: r12, 32: r10, 40: r9, 48: r8
    ;   56: rbp, 64: rdi, 72: rsi, 80: rdx, 88: rbx, 96: rax
    ;   104: rcx, 112: r11, 120: user_rsp
    mov [rsp + 12*8], rax

    ; SYSRET can only return to a CANONICAL address, and it takes that
    ; address from RCX.  Handed a non-canonical one it raises #GP with CPL
    ; still 0 and the USER stack already loaded: a kernel-mode fault on a
    ; user-controlled stack, which is the worst shape a fault can have.
    ;
    ; The address is reachable from user mode.  sigreturn restores RIP from a
    ; frame on the process's own stack, and a tracer can set a tracee's RIP to
    ; anything at all -- neither has to be an address SYSRET will take.
    ;
    ; So test it, and return through IRETQ where it will not do.  IRETQ takes
    ; any address; a bad one faults in USER mode and becomes a signal for the
    ; process, which is what it should have been.  The reference makes the
    ; same test at the same point and falls back the same way.
    mov rax, [rsp + 13*8]      ; the RCX slot: the RIP SYSRET would load
    shl rax, 16
    sar rax, 16                ; sign-extend from bit 47
    cmp rax, [rsp + 13*8]
    jne .return_via_iret

    pop r15
    pop r14
    pop r13
    pop r12
    pop r10
    pop r9
    pop r8
    pop rbp
    pop rdi
    pop rsi
    pop rdx
    pop rbx
    pop rax

    PTI_SITE pti_sysret
    pop rcx
    pop r11
    pop rsp

    swapgs
    o64 sysret

.return_via_iret:
    ; The same return, built as an IRET frame.  RCX and R11 are the two
    ; registers SYSCALL destroys, so they are free to use as scratch here.
    pop r15
    pop r14
    pop r13
    pop r12
    pop r10
    pop r9
    pop r8
    pop rbp
    pop rdi
    pop rsi
    pop rdx
    pop rbx
    pop rax
    ; [rsp] = user RIP, [rsp+8] = user RFLAGS, [rsp+16] = user RSP.  The
    ; frame is pushed BELOW them, into the space the pops just freed.
    mov r11, [rsp + 8]
    mov rcx, [rsp + 16]
    push qword USER_SS_SEL
    push rcx                   ; user RSP
    push r11                   ; user RFLAGS
    push qword USER_CS_SEL
    mov rcx, [rsp + 4*8]       ; user RIP, four pushes higher now
    push rcx
    jmp return_to_user

.signal_return:
    ; Signal handler or sigreturn path
    ; RDI has value from per-CPU syscall_signal_pending
    ; If RDI == -1 (0xFFFFFFFFFFFFFFFF), this is sigreturn - don't set RDI to signal
    ; Otherwise, RDI is the signal number for the handler

    ; Clear the per-CPU pending flag
    xor rax, rax
    mov [gs:PERCPU_SIGNAL_PENDING], rax

    ; Check if this is sigreturn (RDI == -1) or signal delivery
    cmp rdi, -1
    je .sigreturn_restore

    ; Signal handler call - RDI already has signal number
    ; Load modified context from per-CPU saved variables
    mov rcx, [gs:PERCPU_SAVED_USER_RIP]       ; Handler address -> RCX for SYSRET
    mov r11, [gs:PERCPU_SAVED_USER_RFLAGS]    ; RFLAGS -> R11 for SYSRET

    ; The handler address came straight from the process's own sigaction, so
    ; it is whatever the program said -- including an address SYSRET cannot
    ; return to.  Same test and same fallback as the normal return above;
    ; here it matters more, because nothing else checks this value at all.
    ; Tested while still on the KERNEL stack: past the switch below there is
    ; nowhere left to build a frame.
    mov rax, rcx
    shl rax, 16
    sar rax, 16
    cmp rax, rcx
    jne .signal_return_iret

    mov rsp, [gs:PERCPU_SYSCALL_URSP]         ; Signal frame on stack (stored in user_rsp)

    ; Restore callee-saved registers (handler expects these)
    mov rbp, [gs:PERCPU_SAVED_USER_RBP]
    mov rbx, [gs:PERCPU_SAVED_USER_RBX]
    mov r12, [gs:PERCPU_SAVED_USER_R12]
    mov r13, [gs:PERCPU_SAVED_USER_R13]
    mov r14, [gs:PERCPU_SAVED_USER_R14]
    mov r15, [gs:PERCPU_SAVED_USER_R15]

    ; Handler arguments: RDI is the signal number (loaded above); RSI and
    ; RDX carry the siginfo pointer and (NULL) ucontext that signal_setup_frame
    ; left in the saved-RSI/RDX slots.  Everything else is cleared.
    mov rsi, [gs:PERCPU_SAVED_USER_RSI]
    mov rdx, [gs:PERCPU_SAVED_USER_RDX]
    xor rax, rax
    xor r8, r8
    xor r9, r9
    xor r10, r10

    PTI_SITE pti_signal_sysret
    swapgs
    o64 sysret

.signal_return_iret:
    ; The handler entered through IRETQ instead.  RDI already holds the
    ; signal number and must survive; everything else is set up exactly as
    ; the SYSRET path above sets it.
    mov rax, [gs:PERCPU_SYSCALL_URSP]
    push qword USER_SS_SEL
    push rax                                  ; user RSP (the signal frame)
    push r11                                  ; RFLAGS
    push qword USER_CS_SEL
    push rcx                                  ; handler address
    mov rbp, [gs:PERCPU_SAVED_USER_RBP]
    mov rbx, [gs:PERCPU_SAVED_USER_RBX]
    mov r12, [gs:PERCPU_SAVED_USER_R12]
    mov r13, [gs:PERCPU_SAVED_USER_R13]
    mov r14, [gs:PERCPU_SAVED_USER_R14]
    mov r15, [gs:PERCPU_SAVED_USER_R15]
    mov rsi, [gs:PERCPU_SAVED_USER_RSI]
    mov rdx, [gs:PERCPU_SAVED_USER_RDX]
    xor rax, rax
    xor r8, r8
    xor r9, r9
    xor r10, r10
    xor r11, r11
    xor rcx, rcx
    jmp return_to_user

.sigreturn_restore:
    ; Sigreturn: restore the COMPLETE user context, via IRETQ.
    ;
    ; SYSRET cannot be used here.  It takes the return RIP from RCX and RFLAGS
    ; from R11, so those two registers are destroyed by the return itself --
    ; and the code that was interrupted is not at a syscall boundary, so every
    ; register is live.  The previous version went further and zeroed
    ; RDI/RSI/RDX/R8/R9/R10 on the way out, which silently corrupted whatever
    ; the program was doing: a signal arriving between a register load and its
    ; use handed the interrupted function a zero.  xterm died calling
    ; VTRun(NULL) because RDI was wiped between the compare and the call, and
    ; the window for it is every instruction that is not a syscall.
    ;
    ; IRETQ reads RIP, CS, RFLAGS, RSP and SS from the stack and leaves the
    ; general-purpose registers alone, so all of them can be restored first.
    ;
    ; Still on the kernel stack here; the frame pushed below is consumed by the
    ; IRETQ, and the next syscall reloads RSP from PERCPU_SYSCALL_KRSP anyway.

    mov rax, [gs:PERCPU_SYSCALL_URSP]         ; user RSP for the IRET frame
    push qword USER_SS_SEL
    push rax
    push qword [gs:PERCPU_SAVED_USER_RFLAGS]
    push qword USER_CS_SEL
    push qword [gs:PERCPU_SAVED_USER_RIP]

    ; With the frame built, no GPR is needed any more: restore them all.
    mov rdi, [gs:PERCPU_SAVED_USER_RDI]
    mov rsi, [gs:PERCPU_SAVED_USER_RSI]
    mov rdx, [gs:PERCPU_SAVED_USER_RDX]
    mov rcx, [gs:PERCPU_SAVED_USER_RCX]
    mov r8,  [gs:PERCPU_SAVED_USER_R8]
    mov r9,  [gs:PERCPU_SAVED_USER_R9]
    mov r10, [gs:PERCPU_SAVED_USER_R10]
    mov r11, [gs:PERCPU_SAVED_USER_R11]
    mov rbp, [gs:PERCPU_SAVED_USER_RBP]
    mov rbx, [gs:PERCPU_SAVED_USER_RBX]
    mov r12, [gs:PERCPU_SAVED_USER_R12]
    mov r13, [gs:PERCPU_SAVED_USER_R13]
    mov r14, [gs:PERCPU_SAVED_USER_R14]
    mov r15, [gs:PERCPU_SAVED_USER_R15]
    mov rax, [gs:PERCPU_SAVED_USER_RAX]

    jmp return_to_user

; IRET trampoline for user mode entry
global user_mode_iret_trampoline
user_mode_iret_trampoline:
    ; what the switch to this task left in the registers is the kernel's
    xor eax, eax
    xor ecx, ecx
    xor edx, edx
    xor esi, esi
    xor edi, edi
    xor r8d, r8d
    xor r9d, r9d
    xor r10d, r10d
    xor r11d, r11d
    jmp return_to_user

; With page tables of their own for programs, the end of the two ways out by
; SYSRET.  RIP, RFLAGS and RSP of the program are still on the stack here, and
; RCX and R11 are free, but not after the last of them is loaded: RIP waits on
; the page that both have.
pti_sysret:
    ORC_END
    GET_USER_CR3 rcx
    pop r11
    mov [gs:PERCPU_ENTRY_SCRATCH], r11
    pop r11
    pop rsp
    mov cr3, rcx
    mov rcx, [gs:PERCPU_ENTRY_SCRATCH]
    swapgs
    o64 sysret

pti_signal_sysret:
    ORC_END
    GET_USER_CR3 rax
    mov cr3, rax
    xor eax, eax
    swapgs
    o64 sysret

SECTION .text

; Fork child return trampoline
; Stack layout when we get here (from RSP upward):
;   RAX value (0)
;   IRET frame: RIP, CS, RFLAGS, RSP, SS
;   User callee-saved: RBP, RBX, R12, R13, R14, R15
; We need to pop RAX, then load the callee-saved regs (after IRET frame), then iretq
global fork_child_return
extern sched_after_fork_child
fork_child_return:
    ORC_END
    ; We just arrived from ctx_switch_asm (fresh fork/clone child, never
    ; scheduled before).  The scheduling function set in_context_switch = 1
    ; before ctx_switch_asm but the normal post-switch cleanup was never
    ; executed because we diverged here.  Call the C helper to clear the
    ; flag and process deferred zombies before entering user mode.
    ; This must happen before iretq enables interrupts (IF in RFLAGS),
    ; otherwise the first timer tick on this CPU would see
    ; in_context_switch == 1 and skip preemption forever.
    call sched_after_fork_child

    pop rax        ; Get fork return value (0)

    ; IRET frame starts at RSP (5 qwords: RIP, CS, RFLAGS, RSP, SS)
    ; User callee-saved regs are at RSP + 40 (after the 5 qwords)
    ; Order on stack: RBP, RBX, R12, R13, R14, R15 (pushed in reverse, so RBP is first)
    mov rbp, [rsp + 40]
    mov rbx, [rsp + 48]
    mov r12, [rsp + 56]
    mov r13, [rsp + 64]
    mov r14, [rsp + 72]
    mov r15, [rsp + 80]

    ; Clear volatile registers to prevent leaking kernel addresses to userspace.
    ; These regs are caller-saved so user code doesn't depend on their values,
    ; but leaving kernel pointers in them is an information leak.
    xor ecx, ecx
    xor edx, edx
    xor esi, esi
    xor edi, edi
    xor r8d, r8d
    xor r9d, r9d
    xor r10d, r10d
    xor r11d, r11d

    jmp return_to_user

; Context switch between tasks
;
; RFLAGS is saved/restored along with the callee-saved GPRs because it holds
; per-task kernel state that the SysV ABI does not preserve across a call --
; specifically EFLAGS.AC, the SMAP override set by smap_disable()/stac.  Kernel
; code holds AC=1 across sleeping work (ext4/pagecache/USB read+write wrap their
; whole copy loop in smap_disable), and every sleep lands here.  Without saving
; it, AC leaks into the next task (silently disabling SMAP for unrelated kernel
; code) and, worse, is LOST on resume -- the interrupted copy then takes a SMAP
; #PF on a present user page and the process is killed with SIGSEGV.  A voluntary
; sleep has no IRET to restore RFLAGS for it, so it has to be saved here.
;
; IF is saved/restored with it, which is safe because each task now restores the
; IF *it* switched away with instead of inheriting whatever the previous task
; left.  Note the call sites differ: sched_schedule and sched_run_ready sti
; BEFORE ctx_switch_asm (IF=1), while sched_preempt switches from a hardware
; interrupt (IF=0) and lets its iretq epilogue restore RFLAGS.  Both resume
; correctly under popfq because the value is per-task.
;
; Hand-built frames for fresh tasks must push a matching RFLAGS slot between the
; return address and RBP -- see sched_add_task, sched_add_user_task,
; sched_init_ap, sys_fork and sys_clone.  They use 0x202 (reserved bit 1 + IF):
; a fresh task diverges to a trampoline and never reaches a post-switch sti, so
; IF has to be live in the frame or the task runs with interrupts off forever.
; This also makes the start-up IF deterministic -- previously a fresh task
; inherited IF=0 when it happened to be started from sched_preempt.
global ctx_switch_asm
ctx_switch_asm:
    ORC_CALL 8
    pushfq
    ORC_CALL 16
    push rbp
    ORC_CALL_BP 24, 24
    push rbx
    ORC_CALL_BP 32, 24
    push r12
    ORC_CALL_BP 40, 24
    push r13
    ORC_CALL_BP 48, 24
    push r14
    ORC_CALL_BP 56, 24
    push r15
    ORC_CALL_BP 64, 24

    ; Leave the old stack BEFORE publishing where it was left.  The
    ; reaper (sched_remove_task) treats a published sp as "this task is
    ; off its stack and may be freed"; with the store first there was one
    ; instruction -- with interrupts enabled -- during which the stack was
    ; both published and still in use, and an IRQ taken there ran on a
    ; stack another CPU was free to release.  Seen as a double fault with
    ; RIP=0 on a freshly zeroed stack page.  rax is caller-saved.
    mov rax, rsp
    mov rsp, rsi
    mov [rdi], rax

    pop r15
    ORC_CALL_BP 56, 24
    pop r14
    ORC_CALL_BP 48, 24
    pop r13
    ORC_CALL_BP 40, 24
    pop r12
    ORC_CALL_BP 32, 24
    pop rbx
    ORC_CALL_BP 24, 24
    pop rbp
    ORC_CALL 16
    popfq
    ORC_CALL 8

    ret

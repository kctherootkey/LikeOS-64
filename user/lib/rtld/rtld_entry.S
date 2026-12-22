/* ============================================================================
 * rtld_entry.S — LikeOS Dynamic Linker entry & PLT trampoline
 *
 *   _start               — initial entry from kernel
 *   _dl_runtime_resolve  — lazy PLT resolution trampoline
 * =========================================================================
 *
 * Copyright (C) 2026 The LikeOS Project
 */

    .text

/* ====================================================================
 * _start — Dynamic linker entry point
 *
 * Kernel stack layout on entry:
 *     [rsp+0]    argc
 *     [rsp+8..]  argv[], NULL, envp[], NULL, auxv[]
 *
 * Steps:
 *   1. Find our load base (scan backward for ELF magic)
 *   2. Self-relocate (apply R_X86_64_RELATIVE from our .rela.dyn)
 *   3. Call _dl_main(original_sp, own_base)  →  returns app entry
 *   4. Restore original stack, jump to application
 * ==================================================================== */

    .align 16
    .global _start
    .type   _start, @function
_start:
    movq    %rsp, %rbx              /* save original sp */
    xorq    %rbp, %rbp              /* clean frame pointer */

    /* ---- Find our load base (page-aligned scan for ELF magic) ---- */
    leaq    _start(%rip), %r12
    andq    $~0xFFF, %r12
.Lscan:
    cmpl    $0x464C457F, (%r12)     /* "\x7FELF" little-endian */
    je      .Lfound
    subq    $0x1000, %r12
    jmp     .Lscan
.Lfound:
    /* r12 = base address of ld-likeos.so */

    /* ---- Self-relocate: find PT_DYNAMIC ---- */
    movzwl  56(%r12), %ecx          /* e_phnum */
    movq    32(%r12), %rsi          /* e_phoff */
    addq    %r12, %rsi              /* rsi = first Elf64_Phdr */
.Lph_loop:
    testl   %ecx, %ecx
    jz      .Lno_dynamic
    cmpl    $2, (%rsi)              /* p_type == PT_DYNAMIC? */
    je      .Lgot_dynamic
    addq    $56, %rsi               /* next phdr */
    decl    %ecx
    jmp     .Lph_loop

.Lgot_dynamic:
    movq    16(%rsi), %rdi          /* p_vaddr of PT_DYNAMIC */
    addq    %r12, %rdi              /* runtime address of _DYNAMIC */

    /* Walk _DYNAMIC for DT_RELA(7) and DT_RELASZ(8) */
    xorq    %r13, %r13              /* rela ptr */
    xorq    %r14, %r14              /* rela size */
.Ldyn_loop:
    movq    (%rdi), %rax
    testq   %rax, %rax
    jz      .Ldyn_done
    cmpq    $7, %rax
    jne     1f
    movq    8(%rdi), %r13
    addq    %r12, %r13
    jmp     2f
1:  cmpq    $8, %rax
    jne     2f
    movq    8(%rdi), %r14
2:  addq    $16, %rdi
    jmp     .Ldyn_loop

.Ldyn_done:
    /* Apply R_X86_64_RELATIVE (type 8) relocations */
    testq   %r13, %r13
    jz      .Lno_dynamic
    testq   %r14, %r14
    jz      .Lno_dynamic

    xorq    %rcx, %rcx
.Lreloc_loop:
    cmpq    %r14, %rcx
    jge     .Lno_dynamic
    movq    8(%r13,%rcx), %rax      /* r_info */
    andl    $0xFFFFFFFF, %eax       /* R_TYPE = lower 32 bits */
    cmpl    $8, %eax                /* R_X86_64_RELATIVE? */
    jne     .Lreloc_next
    movq    (%r13,%rcx), %rdi       /* r_offset */
    movq    16(%r13,%rcx), %rax     /* r_addend */
    addq    %r12, %rax              /* base + addend */
    movq    %rax, (%r12,%rdi)       /* *(base + offset) = base + addend */
.Lreloc_next:
    addq    $24, %rcx
    jmp     .Lreloc_loop

.Lno_dynamic:
    /* ---- Bootstrap TLS (before any C code touches %fs:0x28) -----------
     * rtld is compiled with -fstack-protector-strong.  Every C function
     * prologue reads %fs:0x28.  With FS base = 0 that faults at VA 0x28.
     * Point FS at a small static block with a self-pointer and a canary
     * before calling _dl_main.  rtld_init_tls() will later switch FS to
     * the real TLS and will copy this canary so pending epilogues pass. */
    leaq    _bootstrap_tls(%rip), %rdi   /* rdi = &_bootstrap_tls        */
    movq    %rdi, (%rdi)                 /* fs:0  = self-pointer          */
    rdtsc                                /* edx:eax = TSC                 */
    shlq    $32, %rdx
    orq     %rdx, %rax
    orq     %rbx, %rax                   /* guaranteed non-zero (rbx=SP)  */
    movq    %rax, 0x28(%rdi)             /* fs:0x28 = bootstrap canary    */
    movq    %rdi, %rsi                   /* rsi = TLS block address       */
    movq    $0x1002, %rdi                /* rdi = ARCH_SET_FS             */
    movq    $318, %rax                   /* rax = SYS_ARCH_PRCTL          */
    syscall
    /* ---- Call _dl_main(original_sp, own_base) ---- */
    movq    %rbx, %rdi              /* arg1: original sp */
    movq    %r12, %rsi              /* arg2: own_base */
    andq    $~0xF, %rsp             /* 16-byte align */
    call    _dl_main
    /* rax = application entry point */

    /* ---- Jump to app with original stack ---- */
    movq    %rbx, %rsp              /* restore original sp */
    xorq    %rbp, %rbp
    xorq    %rdx, %rdx              /* clear rdx (fini, unused) */
    jmp     *%rax

    .size _start, .-_start


/* ====================================================================
 * _dl_runtime_resolve — Lazy PLT resolution trampoline
 *
 * The standard x86-64 PLT convention:
 *   PLTn:  jmp  *GOT[n]          ; first time: falls through
 *          push $reloc_index     ; pushed SECOND
 *          jmp  PLT0
 *   PLT0:  push *GOT[1]          ; pushed FIRST (on top)
 *          jmp  *GOT[2]          ; → here
 *
 * Stack on entry to _dl_runtime_resolve:
 *   [rsp+ 0] = GOT[1] value   (dso_t *)   — pushed by PLT0
 *   [rsp+ 8] = reloc_index                — pushed by PLTn
 *   [rsp+16] = return address             — pushed by original 'call'
 *
 * We must:
 *   1. Save all argument/scratch registers
 *   2. Call _dl_fixup(dso_t *, reloc_index) → resolved addr in rax
 *   3. Restore registers
 *   4. Remove GOT[1] and reloc_index from stack
 *   5. Jump to resolved function (return addr still on stack)
 * ==================================================================== */

    .align 16
    .global _dl_runtime_resolve
    .type   _dl_runtime_resolve, @function
_dl_runtime_resolve:
    /*
     * Stack right now:
     *   [rsp+ 0] = GOT[1]        (dso_t *)
     *   [rsp+ 8] = reloc_index
     *   [rsp+16] = return address
     *
     * We'll use the GOT[1] slot to store the resolved address later.
     */

    /* Save argument registers (9 × 8 = 72 bytes) */
    pushq   %rax
    pushq   %rcx
    pushq   %rdx
    pushq   %rsi
    pushq   %rdi
    pushq   %r8
    pushq   %r9
    pushq   %r10
    pushq   %r11
    /* Stack offsets from rsp:
     *   +0..+71 = saved regs
     *   +72     = GOT[1] (dso_t *)
     *   +80     = reloc_index
     *   +88     = return address
     */

    movq    72(%rsp), %rdi          /* arg1: dso_t *    */
    movq    80(%rsp), %rsi          /* arg2: reloc_index */
    call    _dl_fixup               /* rax = resolved address */

    /* Stash the resolved address where GOT[1] was.
     * After we restore regs and pop, we'll pop this into a register. */
    movq    %rax, 72(%rsp)

    /* Restore registers */
    popq    %r11
    popq    %r10
    popq    %r9
    popq    %r8
    popq    %rdi
    popq    %rsi
    popq    %rdx
    popq    %rcx
    popq    %rax

    /*
     * Stack now:
     *   [rsp+ 0] = resolved_addr  (was GOT[1])
     *   [rsp+ 8] = reloc_index
     *   [rsp+16] = return address
     *
     * Pop resolved_addr into r11, skip reloc_index, jump to r11.
     * Return address stays on stack for the target function.
     */
    popq    %r11                    /* resolved address */
    addq    $8, %rsp                /* skip reloc_index */
    jmp     *%r11                   /* enter resolved function; return addr on stack */

    .size _dl_runtime_resolve, .-_dl_runtime_resolve

/* ====================================================================
 * TLS descriptor functions (see "TLS descriptors" in rtld.c)
 *
 * Called as `call *(%rax)' with %rax = the descriptor {function, argument};
 * return the variable's offset from the thread pointer in %rax.  Every other
 * register -- vector and x87 state included -- must come back unchanged, and
 * the flags may not: that is the whole contract the compiler relies on.
 * ==================================================================== */

    .align 16
    .globl  _dl_tlsdesc_return
    .hidden _dl_tlsdesc_return
    .type   _dl_tlsdesc_return, @function
_dl_tlsdesc_return:
    /* Static slice: the argument is the offset. */
    movq    8(%rax), %rax
    ret
    .size _dl_tlsdesc_return, .-_dl_tlsdesc_return

    .align 16
    .globl  _dl_tlsdesc_undefweak
    .hidden _dl_tlsdesc_undefweak
    .type   _dl_tlsdesc_undefweak, @function
_dl_tlsdesc_undefweak:
    /* Undefined weak: tp + result must equal the addend. */
    movq    8(%rax), %rax
    subq    %fs:0, %rax
    ret
    .size _dl_tlsdesc_undefweak, .-_dl_tlsdesc_undefweak

/* Dynamic: the argument points at {module id, offset}.  Fast path when this
 * thread's DTV is current and already has the module's block:
 *   dtv = *(tp - rtld_g_tls_reserved);  dtv->gen == rtld_g_tls_gen;
 *   module < dtv->cap;  ptr = dtv->slot[module].ptr != 0
 * (struct rtld_dtv: gen at 0, cap at 8, slot[m].ptr at 24 + 16*m).
 * Otherwise the C slow path, with every caller-saved register preserved:
 * the general ones by push, the vector/x87 state by fxsave -- the C code is
 * built without AVX, so the upper halves of the vector registers are never
 * touched and fxsave covers all it can change. */
    .align 16
    .globl  _dl_tlsdesc_dynamic
    .hidden _dl_tlsdesc_dynamic
    .type   _dl_tlsdesc_dynamic, @function
_dl_tlsdesc_dynamic:
    movq    8(%rax), %rax              /* rax = &{module, offset} */
    pushq   %rdi
    pushq   %rsi
    pushq   %rdx
    movq    %fs:0, %rdi                /* tp */
    movq    %rdi, %rsi
    subq    rtld_g_tls_reserved(%rip), %rsi
    movq    (%rsi), %rsi               /* dtv */
    movq    (%rsi), %rdx               /* dtv->gen */
    cmpq    rtld_g_tls_gen(%rip), %rdx
    jne     .Ltlsdesc_slow
    movq    (%rax), %rdx               /* module */
    cmpq    8(%rsi), %rdx              /* < dtv->cap ? */
    jae     .Ltlsdesc_slow
    shlq    $4, %rdx
    movq    24(%rsi,%rdx), %rdx        /* slot[module].ptr */
    testq   %rdx, %rdx
    jz      .Ltlsdesc_slow
    addq    8(%rax), %rdx              /* + offset */
    subq    %rdi, %rdx                 /* - tp */
    movq    %rdx, %rax
    popq    %rdx
    popq    %rsi
    popq    %rdi
    ret
.Ltlsdesc_slow:
    pushq   %rcx
    pushq   %r8
    pushq   %r9
    pushq   %r10
    pushq   %r11
    pushq   %rbp
    movq    %rsp, %rbp
    subq    $512, %rsp
    andq    $-64, %rsp                 /* fxsave wants 16; call wants 16 */
    fxsave64 (%rsp)
    movq    %rax, %rdi
    call    rtld_tlsdesc_slow          /* rax = offset from tp */
    fxrstor64 (%rsp)
    movq    %rbp, %rsp
    popq    %rbp
    popq    %r11
    popq    %r10
    popq    %r9
    popq    %r8
    popq    %rcx
    popq    %rdx
    popq    %rsi
    popq    %rdi
    ret
    .size _dl_tlsdesc_dynamic, .-_dl_tlsdesc_dynamic

/* ---- Bootstrap TLS block: used by _start before rtld_init_tls() ----
 * Must be at least 0x30 bytes: offset 0 = self-pointer, 0x28 = canary. */
    .section .bss
    .align  64
    .local  _bootstrap_tls
    .type   _bootstrap_tls, @object
    .size   _bootstrap_tls, 64
_bootstrap_tls:
    .space  64

/* Mark stack as non-executable */
    .section .note.GNU-stack,"",@progbits

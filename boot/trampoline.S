# Trampoline code for transitioning to higher half kernel
# This code runs in low memory (identity-mapped) and:
# 1. Loads the new page tables into CR3
# 2. Jumps to the kernel's higher half virtual address
#
# NX is enabled here only when the page tables use it (enable_nx): a set NX
# bit is a reserved bit, and faults, until EFER.NXE is on. Otherwise the
# kernel enables it later.
#
# Function signature:
# void trampoline_jump(uint64_t kernel_entry, void* boot_info, uint64_t pml4_addr,
#                      uint64_t enable_nx);
#
# Arguments:
#   RDI = kernel_entry (virtual address)
#   RSI = boot_info (pointer)
#   RDX = pml4_addr (physical address of page tables)
#   RCX = enable_nx (not 0: the page tables have NX bits, the CPU knows them)
#
# Copyright (C) 2026 The LikeOS Project

.section .text
.global trampoline_jump
.type trampoline_jump, @function

trampoline_jump:
    cli                     # The firmware's handlers are not in the new tables

    # Save arguments to callee-saved registers
    mov %rcx, %r8           # Save enable_nx in R8
    mov %rdi, %rax          # Save kernel_entry in RAX
    mov %rsi, %rbx          # Save boot_info in RBX
    mov %rdx, %rcx          # Save pml4_addr in RCX
    
    # Enable PGE (Page Global Enable) in CR4
    # SMEP/SMAP are deferred to kernel initialization where we can safely
    # check CPUID and have a proper execution environment
    mov %cr4, %rdx
    or $0x80, %rdx          # Set bit 7 (PGE - Page Global Enable)
    mov %rdx, %cr4
    
    # EFER.NXE before the page tables that need it
    test %r8, %r8
    jz 1f
    mov %rax, %r9           # RDMSR/WRMSR take ECX, EDX:EAX
    mov %rcx, %r10
    mov $0xC0000080, %ecx   # EFER
    rdmsr
    or $0x800, %eax         # Set bit 11 (NXE - No-Execute Enable)
    wrmsr
    mov %r9, %rax
    mov %r10, %rcx
1:

    # Load new page tables into CR3
    mov %rcx, %cr3          # Load PML4 address into CR3

    # Flush TLB by reloading CR3
    mov %cr3, %rdx
    mov %rdx, %cr3
    
    # Set up function call for kernel
    # Kernel expects: void kernel_main(boot_info_t* boot_info)
    mov %rbx, %rdi          # Move boot_info to first argument register
    
    # Jump to kernel entry point (higher half virtual address)
    jmp *%rax               # Indirect jump to kernel_entry
    
    # Should never reach here
    hlt

.size trampoline_jump, . - trampoline_jump

.global trampoline_jump_end
trampoline_jump_end:

.section .note.GNU-stack, "", @progbits

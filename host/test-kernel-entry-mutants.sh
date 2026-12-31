#!/bin/sh
# Does host/test-kernel-entry.sh find mistakes?  Each is built into a copy of
# the entry code and has to make the ways in and out named there fail.  With
# numbers as arguments: only those.
#
# Copyright (C) 2026 The LikeOS Project
set -e
cd "$(dirname "$0")/.."
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
only=" $* "
n=0

# mutant FILE WHAT SED-SCRIPT DESCRIPTION
mutant() {
	n=$((n + 1))
	case "$only" in "  " | *" $n "*) ;; *) return 0 ;; esac
	d=$tmp/$n
	mkdir "$d"
	cp kernel/ke/interrupt.asm kernel/ke/syscall.asm kernel/ke/pti.inc \
		kernel/ke/interrupt.c kernel/mm/pti.c "$d"
	sed -z -E "$3" "$d/$1" > "$d/new"
	if cmp -s "$d/$1" "$d/new"; then
		echo "FAIL: mutant $n changes nothing: $4" > "$d.log"
		return 0
	fi
	mv "$d/new" "$d/$1"
	echo "$n $2" >> "$tmp/list"
	echo "$4" > "$d/what"
}

mutant interrupt.asm pcid:0 's/swapgs\n    PTI_SITE pti_isr_from_user/swapgs/' \
	"an exception stays on the program's page tables"
mutant interrupt.asm pcid:2 's/PTI_SITE pti_irq_from_user//' \
	"an interrupt does"
mutant interrupt.asm pcid:3 's/PTI_SITE pti_ipi_from_user//' \
	"an IPI does"
mutant interrupt.asm pcid:0 's/(    TO_KERNEL_CR3 rax\n)    TO_TASK_STACK\n(    jmp %2)/\1\2/' \
	"the program's registers stay on the entry stack"
mutant interrupt.asm pcid:16 's/PTI_SITE pti_isr_from_kernel//' \
	"the fault of the last IRETQ is taken for the kernel's"
mutant interrupt.asm pcid:16 's/(    swapgs\n)    TO_KERNEL_CR3 rax\n(    FRAME_OF)/\1\2/' \
	"it is handled on the program's page tables"
mutant interrupt.asm pcid:8 's/PTI_SITE pti_ist_in//' \
	"an NMI right behind SYSCALL runs on the program's page tables"
mutant interrupt.asm pcid:8 's/PTI_SITE pti_ist_out//' \
	"it leaves the kernel's loaded"
mutant interrupt.asm pcid:8 's/    PTI_NO_FLUSH r13\n//' \
	"it drops the program's translations"
mutant interrupt.asm pcid:0 's/    lea rsp, \[rdi - 48\]\n/    push rdi\n    mov rdi, [rdi - 48]\n    mov [rsp], rdi\n/' \
	"IRETQ reads its frame from the task's stack"
mutant interrupt.asm pcid:0 's/(    GET_USER_CR3 rdi\n)(    mov cr3, rdi\n)/    swapgs\n\1    swapgs\n\2/' \
	"the value for CR3 is looked for with the program's GS base"
mutant pti.inc pcid:0 's/    PTI_NO_FLUSH qword [^\n]*\n//' \
	"the program's translations are dropped each time"
mutant pti.inc pcid:0 's/    js %%keep\n/    jmp %%keep\n/' \
	"the same with a wrong jump"
mutant pti.inc nopcid:0 's/(    dd %%end - %%insn\n)/\1/; s/    dd %%insn - \$\n    dd %%end - %%insn\n//' \
	"bit 63 of CR3 is set without PCID"
mutant pti.c nopcid:8 's/			put_code\(at \+ 5, nop3, 3\);\n//' \
	"a part of a removed instruction is left"
mutant syscall.asm pcid:8 's/    mov rcx, \[gs:PERCPU_ENTRY_SCRATCH\]\n//' \
	"SYSRET returns to an address the program does not have"
mutant syscall.asm pcid:10 's/(    mov cr3, rax\n)    xor eax, eax\n/\1/' \
	"a signal handler sees the value of CR3"
mutant syscall.asm pcid:10 's/PTI_SITE pti_signal_sysret//' \
	"a signal handler starts on the kernel's page tables"
mutant syscall.asm pcid:8 's/PTI_SITE pti_sysret//' \
	"so does a program behind its system call"
mutant syscall.asm pcid:8 's/(    TO_KERNEL_CR3 rsp\n)(    mov rsp, \[gs:PERCPU_SYSCALL_KRSP\]\n)/\2\1/' \
	"the task's stack is looked up on the program's page tables"
mutant interrupt.asm off:0 's/(isr_common_stub:\n)/\1    ORC_IRET 16\n    push rax\n    mov rax, cr3\n    pop rax\n/' \
	"CR3 is read where nothing has to be done"
mutant interrupt.asm off:8 's/dx - CPU_AREA_SIZE\]/dx]/' \
	"an NMI looks up the per-CPU data of another processor"
mutant interrupt.asm off:8 's/    test r14, r14\n    jz .ist_gs_done\n/    jmp .ist_gs_done\n/' \
	"it leaves the kernel's GS base in the program"
mutant interrupt.asm off:8 's/ISR_IST_NOERRCODE 1  /ISR_NOERRCODE 1  /' \
	"a debug exception right behind SYSCALL trusts the privilege level"
mutant interrupt.asm off:7 's/(    swapgs\n)    TO_TASK_STACK\n(    jmp isr_common_stub.isr_from_user\n\n.ist)/\1\2/' \
	"a debug exception is handled on a stack that the next one overwrites"
mutant interrupt.c off:17 's/return !\(regs\[REGS_CS\] \& 0x3\) \&\& sp - base <= IST_STACK_SIZE;/return sp < base \&\& sp > base;/' \
	"a warning in the handler of an NMI lets in the next one"
mutant interrupt.asm off:17 's/    sub rax, 8\n    mov \[rax\], rcx/    mov [rax], rcx/' \
	"the way back from it is written over the stack of what it interrupted"
mutant interrupt.asm off:17 's/    popfq\n    ORC_IRET 16\n/    lea rsp, [rsp + 8]\n    ORC_IRET 16\n/' \
	"the flags are lost there"
mutant interrupt.c off:0 's/	__asm__ volatile\("mov %0, %%dr6" : : "r"\(0UL\)\);\n	if \(cur \&\& cur->dr_active\)/	if (cur \&\& cur->dr_active)/' \
	"the reason of a debug exception is left in DR6"
mutant interrupt.asm pcid:0 's/(%macro TO_TASK_STACK 0\n)    ORC_REGS_SP\n/\1/' \
	"a stack trace goes wrong on the way to the task's stack"
mutant interrupt.asm pcid:0 's/(pti_return_to_user:\n)    ORC_IRET 0\n    cli\n    ORC_IRET_PUSH rdi\n/\1    ORC_IRET 0\n    cli\n    push rdi\n/' \
	"a stack trace goes wrong on the way out"
mutant interrupt.c off:18 's/ \&\& \(!read_gs_base_msr\(\) \|\| in_nmi\(\)\)//' \
	"a program's stack pointer makes a debug exception one inside an NMI"
mutant interrupt.c pcid:18 's/ \&\& \(!read_gs_base_msr\(\) \|\| in_nmi\(\)\)//' \
	"the same with page tables of its own"
mutant interrupt.c off:17 's/return on_nmi_stack\(regs\) \&\& [^;]*;/return false;/' \
	"a debug exception in the handler of an NMI lets in the next one"
mutant interrupt.asm off:0 's/(iretq\.\n    cld\n)    CLEAR_AC\n/\1/' \
	"an exception is handled with the program's RFLAGS.AC"
mutant interrupt.asm off:4 's/    CLEAR_AC\n(\n    xor r13d)/\1/' \
	"an NMI is"
mutant interrupt.asm off:2 's/    CLEAR_AC\n(\n[^\n]*\n    xor r15)/\1/' \
	"an interrupt is"
mutant interrupt.asm off:3 's/(interrupt entry\n)    CLEAR_AC\n(\n[^\n]*\n[^\n]*\n[^\n]*\n    xor r15)/\1\2/' \
	"an IPI is"
mutant pti.c off:0 's/0x0F, 0x01, 0xCA/0x0F, 0x01, 0xCB/' \
	"STAC is written instead of CLAC"

[ ! -f "$tmp/list" ] || xargs -P "$(nproc)" -L 1 sh -c \
	'if host/test-kernel-entry.sh "$0/$1" "$2" > "$0/$1.out" 2>&1; then
		echo "FAIL: mutant $1 is not found: $(cat "$0/$1/what")"
	elif ! grep -q "FAIL .*GS\|^Segmentation" "$0/$1.out"; then
		echo "FAIL: mutant $1 does not run: $(cat "$0/$1/what")"
		tail -5 "$0/$1.out"
	else
		echo "found: $(cat "$0/$1/what")"
	fi > "$0/$1.log"' "$tmp" < "$tmp/list"
rc=0
for i in $(seq "$n"); do
	[ -f "$tmp/$i.log" ] || continue
	cat "$tmp/$i.log"
	! grep -q ^FAIL "$tmp/$i.log" || rc=1
done
exit $rc

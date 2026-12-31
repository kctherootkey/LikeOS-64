#!/bin/sh
# The kernel's entry code, run instruction by instruction on this machine:
# see host/kentry/kentry.c.
#
#	test-kernel-entry.sh [DIR [WHAT ...]]
#
# With a directory as argument, the entry code (interrupt.asm, syscall.asm,
# pti.inc, and interrupt.c and pti.c for some functions) is taken from there
# instead of kernel/ke.  WHAT is a mode and ways in, "pcid:4,7"; else all are
# tried, and then that everything the program's page tables map is needed.
# host/test-kernel-entry-mutants.sh shows that mistakes are found.
#
# Copyright (C) 2026 The LikeOS Project
set -e
cd "$(dirname "$0")/.."
src=${1:-kernel/ke}
[ $# = 0 ] || shift
pti_c=kernel/mm/pti.c
[ ! -f "$src/pti.c" ] || pti_c=$src/pti.c
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
cat > "$out/iret.inc" <<'EOF'
%macro iretq 0
    hlt
%endmacro
EOF
for f in interrupt syscall; do
	sed "s|\"kernel/ke/pti.inc\"|\"$src/pti.inc\"|" "$src/$f.asm" > "$out/$f.asm"
	nasm -f elf64 -P"$out/iret.inc" "$out/$f.asm" -o "$out/$f.o"
done
gcc -c -O1 -g -Wall -Wextra -Werror -std=gnu11 -fno-pie -mfsgsbase \
	-fno-stack-protector -fcf-protection=none -mno-red-zone \
	-o "$out/kentry.o" host/kentry/kentry.c
for f in host/kentry/walk.c kernel/ke/unwind.c kernel/ke/kallsyms.c; do
	gcc -c -O2 -g -Wall -Wextra -Werror -ffreestanding -fno-pie \
		-fno-stack-protector -I. -D__LIKEOS_KERNEL__ \
		-o "$out/$(basename "$f" .c).o" "$f"
done

# What decides about an exception from kernel mode, and what writes the jumps to
# the code for page tables of their own.
{
	cat <<'EOF'
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#define __no_stack_protector
#define BUG_ON(c) do { if (c) abort(); } while (0)
typedef uint64_t interrupt_frame_t;
typedef struct {
	uint8_t dr_active;
	uint64_t dr_status;
	interrupt_frame_t *user_fault_frame;
} task_t;
void test_current(void);
static task_t *sched_current(void)
{
	static task_t task;

	test_current();
	return &task;
}
typedef struct {
	int interrupt_nesting;
	struct { uint64_t ist2; } tss;
} percpu_t;
static percpu_t cpu0;
#define this_cpu() (&cpu0)
#define in_nmi() (cpu0.interrupt_nesting >= NMI_NESTING)
#define report_stopping() 0
#define report_halt() abort()
int handle_bug_trap(uint64_t *regs);
void exception_handler_body(uint64_t *regs);
int exception_handler(uint64_t *regs);
static uint8_t early_ist_stacks[4][1];
static uint64_t read_gs_base_msr(void)
{
	uint64_t v;

	__asm__ volatile("rdgsbase %0" : "=r"(v));
	return v;
}
void test_nmi_stack(uint64_t start);
void test_nmi_stack(uint64_t start)
{
	cpu0.tss.ist2 = start;
}
EOF
	grep -E '^#define NMI_NESTING ' kernel/ke/preempt.h
	grep -E '^#define (REGS_(INTNO|CS|RSP|RFLAGS)) ' "$src/interrupt.c"
	grep -E '^#define IST_STACK_' kernel/ke/interrupt.h
	for f in 'static void nmi_handler' \
		'static __no_stack_protector bool on_nmi_stack' \
		'static __no_stack_protector bool kernel_debug_trap' \
		'__no_stack_protector int exception_handler'; do
		sed -n "/^$f(/,/^}\$/p" "$src/interrupt.c"
	done
	sed -n '/^struct pti_site {$/,/^\/\* Between the two/{/^\/\* Between/!p}' \
		"$pti_c" | sed '/__entry_text_start/d'
	cat <<'EOF'
int test_in_nmi(void);
int test_in_nmi(void)
{
	return in_nmi();
}
void test_nmi_done(void);
void test_nmi_done(void)
{
	cpu0.interrupt_nesting = 0;
}
void test_write_jumps(void);
void test_write_jumps(void)
{
	write_jumps(__pti_sites_start, __pti_sites_end);
}
void test_write_nops(void);
void test_write_nops(void)
{
	write_nops(__pti_nopcid_start, __pti_nopcid_end);
}
void test_write_clacs(void);
void test_write_clacs(void)
{
	write_clacs(__pti_clac_start, __pti_clac_end);
}
EOF
} > "$out/part.c"
gcc -c -O2 -g -Wall -Wextra -Werror -std=gnu11 -fno-pie -mfsgsbase \
	-fno-strict-aliasing -fno-stack-protector -fcf-protection=none \
	-mno-red-zone -mgeneral-regs-only -o "$out/part.o" "$out/part.c"

# As in kernel.lds.  The table for the stack traces covers the entry
# code and the handlers it calls.
cat > "$out/entry.lds" <<'EOF'
SECTIONS
{
	.kernel_text : ALIGN(4096) {
		kernel_text_start = .;
		*kentry.o(.text .text.*) *part.o(.text)
		*interrupt.o(.text) *syscall.o(.text)
		FILL(0xCCCCCCCC)
		. = ALIGN(4096);
		__entry_text_start = .;
		*(.entry.text)
		. = ALIGN(4096);
		__entry_text_end = .;
		kernel_text_end = .;
	}
}
INSERT AFTER .fini;
SECTIONS
{
	.pti_places : {
		__pti_sites_start = .;
		*(.pti_sites)
		__pti_sites_end = .;
		__pti_nopcid_start = .;
		*(.pti_nopcid)
		__pti_nopcid_end = .;
		__pti_clac_start = .;
		*(.pti_clac)
		__pti_clac_end = .;
	}
}
INSERT AFTER .rodata;
EOF
# tables: the two parts of it as an object file, and the program with them
tables() {
	gcc -c -x assembler -o "$out/tables.o" - <<EOF
	.section .orc_unwind_ip, "a"
	.globl __orc_unwind_ip_start, __orc_unwind_ip_end
	.balign 8
__orc_unwind_ip_start:
	.incbin "$out/orc_ip"
__orc_unwind_ip_end:
	.section .orc_unwind, "a"
	.globl __orc_unwind_start, __orc_unwind_end
	.balign 8
__orc_unwind_start:
	.incbin "$out/orc"
__orc_unwind_end:
	.section .note.GNU-stack, "", @progbits
EOF
	gcc -no-pie -Wl,-z,noexecstack,-z,now -Wl,-T,"$out/entry.lds" \
		-o "$out/kentry" "$out/kentry.o" "$out/part.o" \
		"$out/interrupt.o" "$out/syscall.o" "$out/walk.o" \
		"$out/unwind.o" "$out/kallsyms.o" "$out/tables.o"
}
: > "$out/orc_ip"
: > "$out/orc"
tables
host/orcgen.py --part "$out/kentry" "$out/orc_ip" "$out/orc"
tables

# The option that switches the random places on the stack off.
{
	printf '#include <stdio.h>\n#include <string.h>\n'
	printf 'static const char *line;\n#define storage_boot_cmdline() line\n'
	printf '#define kstrncmp strncmp\n'
	sed -n '/^static int stack_offset_off(void)$/,/^}$/p' kernel/ke/percpu.c
	cat <<'EOF'
int main(void)
{
	static const struct { const char *line; int off; } t[] = {
		{ NULL, 0 }, { "", 0 }, { "quiet", 0 }, { " ", 0 },
		{ "randomize_kstack_offset", 0 },
		{ "randomize_kstack_offset=", 0 },
		{ "randomize_kstack_offset=on", 0 },
		{ "randomize_kstack_offset=1", 0 },
		{ "randomize_kstack_offset=off", 1 },
		{ "a=b  randomize_kstack_offset=0 quiet", 1 },
		{ "x randomize_kstack_offset=no", 1 },
		{ "xrandomize_kstack_offset=off", 0 },
		{ "randomize_kstack_offset=off randomize_kstack_offset=on", 0 },
		{ "randomize_kstack_offset=on randomize_kstack_offset=off", 1 },
	};
	int bad = 0;

	for (unsigned i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
		line = t[i].line;
		if (stack_offset_off() != t[i].off) {
			printf("FAIL: \"%s\" is understood wrong\n", line);
			bad = 1;
		}
	}
	return bad;
}
EOF
} > "$out/option.c"
gcc -O1 -Wall -Wextra -Werror -fsanitize=address,undefined -o "$out/option" \
	"$out/option.c"
"$out/option"

# Every way in and out for itself, as many at once as there are processors.
rc=0
all=0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18
[ $# != 0 ] || set -- "off:$all,19" "pcid:$all" "nopcid:$all"
for what; do
	echo "${what#*:}" | tr ',' '\n' | sed "s/^/${what%%:*} /"
done > "$out/list"
xargs -P "$(nproc)" -L 1 sh -c \
	'"$0/kentry" "$1" "$2" > "$0/$1-$2.log" 2>&1 || exit 1' "$out" \
	< "$out/list" || rc=1
while read -r mode n; do
	cat "$out/$mode-$n.log"
done < "$out/list" | awk '
	/^ .* checks, / { c += $1; t += $3; r += $6; f += $8; next }
	$NF == "failed" && / runs, / {
		n = $0; sub(/ +[0-9]+ runs, .*/, "", n)
		if (!(n in runs)) order[++k] = n
		runs[n] += $(NF - 3); bad[n] += $(NF - 1); next
	}
	{ print }
	END {
		for (i = 1; i <= k; i++)
			printf "%-26s %6d runs, %d failed\n", order[i],
			       runs[order[i]], bad[order[i]]
		printf "%26s %d checks, %d stack traces, %d runs, %d failed\n",
		       "", c, t, r, f
	}'

# What the program's page tables map has to be needed: without any one of the
# regions some way in or out must fail.
if [ $(wc -l < "$out/list") = 58 ]; then
	n=0
	for i in 0 1 2 3 4 5 6 7 8 9; do
		"$out/kentry" "hide=$i" pcid 0 4 5 6 7 8 > "$out/hide.log" 2>&1 && gone=0 || gone=1
		grep -q '^without' "$out/hide.log" || continue
		n=$((n + 1))
		[ $gone = 1 ] && continue
		echo "FAIL: nothing notices the program's page tables are" \
			"$(sed -n 's/^\(without.*\):$/\1/p' "$out/hide.log")"
		rc=1
	done
	[ $n = 6 ] || { echo "FAIL: $n regions instead of 6"; rc=1; }
	[ $rc != 0 ] || echo "each of the $n regions the program's page tables map is needed"
fi
exit $rc

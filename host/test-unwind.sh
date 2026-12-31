#!/bin/sh
# Stack traces: the unwind table of the linked kernel against its code, and
# the walk itself in compiled code that is run one instruction at a time.
# Needs a kernel: build/kernel.elf, or the file given as argument.
#
# Copyright (C) 2026 The LikeOS Project
set -e
cd "$(dirname "$0")/.."
. host/ksyms/runimage.sh
. host/ksyms/kimage.sh

# The whole kernel, in the background: it is long to disassemble.
(
	kimage_link "$out/text" host/unwind/text.c kernel/ke/unwind.c \
		kernel/ke/kallsyms.c
	mkfifo "$out/dis"
	objdump -d --no-show-raw-insn "$kernel" > "$out/dis" &
	"$out/text" "$kernel" "$out/dis"
) > "$out/text.log" 2>&1 &
text=$!

# The small kernel, with the flags of the big one: compiled as it is, and
# without optimisation, where every function has RBP as its frame.
rc=0
for opt in -O2 -O1 -O0 -Os; do
	o=$out/$opt
	mkdir "$o"
	nasm -f elf64 kernel/ke/syscall.asm -o "$o/syscall.o"
	objcopy -w -N '..@*' "$o/syscall.o"
	runimage "$o" "$opt" host/unwind/calls.c kernel/ke/unwind.c \
		kernel/ke/stacktrace.c kernel/ke/kallsyms.c
	[ -x "$out/step" ] ||
		gcc -O1 -g -Wall -Wextra -Werror -o "$out/step" \
			host/unwind/step.c
	echo "$opt:"
	"$out/step" "$o/kernel" "$(objdump -d "$o/kernel" |
		grep -c '^ *[0-9a-f]*:	')" || rc=1
done
wait "$text" || rc=1
cat "$out/text.log"
exit $rc

#!/bin/sh
# Host test for the kernel's answers to SGDT, SIDT, SLDT, SMSW and STR
# (kernel/ke/umip.c): made-up instructions with all kinds of prefixes and
# operands, against the processor of this machine and against objdump; code
# that ends too early; memory that cannot be written.  See host/umip/test.c.
# SCALE multiplies the length.  Run from the repository root.
#
# Copyright (C) 2026 The LikeOS Project
set -eu
cd "$(dirname "$0")/.."
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT

gcc -std=gnu11 -Wall -Wextra -Werror -O2 -g -ffreestanding -fno-stack-protector \
	-fno-pie -mno-red-zone -fno-strict-aliasing -mno-sse -mgeneral-regs-only \
	-fcf-protection=none -D__LIKEOS_KERNEL__ -I. \
	-Ikernel/hal/acpica/include -c -o "$out/umip.o" host/umip/inside.c
gcc -std=gnu11 -Wall -Wextra -Werror -O2 -g -fno-pie -no-pie \
	-fno-stack-protector -fcf-protection=none -Wl,-z,noexecstack \
	-o "$out/test" host/umip/test.c "$out/umip.o"
"$out/test" "$out/forms.bin" "$out/forms.txt" "${SCALE:-1}"

# The disassembler: which instruction starts a piece, and where the next one is.
objdump -D -z -b binary -m i386:x86-64 --insn-width=16 "$out/forms.bin" | awk -F'\t' '
	function flush() {
		if (what != "")
			print start, what, at
		what = ""
	}
	/^ *[0-9a-f]+:\t/ {
		at = $1
		gsub(/[ :]/, "", at)
		flush()
		if (match($3, /(sgdt|sidt|sldt|smsw|str)[wlq]? /)) {
			what = substr($3, RSTART, RLENGTH - 1)
			if (length(what) > 3)
				what = what ~ /^str/ ? "str" : substr(what, 1, 4)
			start = at
		}
	}' > "$out/objdump.txt"
if ! diff "$out/forms.txt" "$out/objdump.txt" > "$out/diff"; then
	head -20 "$out/diff"
	echo "FAIL: objdump sees something else" >&2
	exit 1
fi
echo "$(wc -l < "$out/forms.txt") instructions as objdump sees them"
echo "test-umip: passed"

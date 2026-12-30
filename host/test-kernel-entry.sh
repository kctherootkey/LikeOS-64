#!/bin/sh
# The kernel's entry code, run instruction by instruction on this machine:
# see host/kentry/kentry.c.  With a directory as argument, the entry code is
# taken from there instead of kernel/ke.
#
# Copyright (C) 2026 The LikeOS Project
set -e
cd "$(dirname "$0")/.."
src=${1:-kernel/ke}
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
cat > "$out/iret.inc" <<'EOF'
%macro iretq 0
    hlt
%endmacro
EOF
for f in interrupt syscall; do
	nasm -f elf64 -P"$out/iret.inc" "$src/$f.asm" -o "$out/$f.o"
done
gcc -O1 -g -Wall -Wextra -Werror -std=gnu11 -no-pie -mfsgsbase \
	-fno-stack-protector -fcf-protection=none -mno-red-zone \
	-Wl,-z,noexecstack -o "$out/kentry" host/kentry/kentry.c \
	"$out/interrupt.o" "$out/syscall.o"

# Four parts at once, every way in and out in one of them.
rc=0
pids=
n=0
for part in "0 4 8 12" "1 5 9 13" "2 6 10 14" "3 7 11 15"; do
	n=$((n + 1))
	"$out/kentry" $part > "$out/$n.log" 2>&1 &
	pids="$pids $!"
done
for p in $pids; do
	wait "$p" || rc=$?
done
cat "$out"/[1-4].log
exit $rc

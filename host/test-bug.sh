#!/bin/sh
# BUG, WARN and the checks of the context (kernel/uapi/bug.h, kernel/ke/bug.c,
# kernel/ke/preempt.h, kernel/ke/stack_guard.c): every macro through a real
# UD2, in a small kernel made with the kernel's flags.  See host/bug/run.c.
#
# Copyright (C) 2026 The LikeOS Project
set -e
cd "$(dirname "$0")/.."
. host/ksyms/runimage.sh

kformat_source > "$out/kfmt.c"
gcc -O1 -g -Wall -Wextra -Werror -pthread -o "$out/run" host/bug/run.c
rc=0
for debug in "" "-DDEBUG=1"; do
	runimage "$out/k$debug" "$debug" host/bug/sites.c "$out/kfmt.c" \
		kernel/ke/bug.c kernel/ke/stack_guard.c kernel/ke/unwind.c \
		kernel/ke/stacktrace.c kernel/ke/kallsyms.c kernel/ke/modmap.c \
		kernel/io/pointer.c
	"$out/run" "$out/k$debug/kernel" $debug || rc=1
done
exit $rc

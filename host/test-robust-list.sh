#!/bin/sh
# Host test of the kernel's walk over the robust mutexes of an ending thread
# (kernel/ke/futex.c).  Run from the repository root; ROBUSTLIST_DIR names the
# folder to build in.
#
# Copyright (C) 2026 The LikeOS Project
set -e
T=${ROBUSTLIST_DIR:-${TMPDIR:-/tmp}/likeos-robustlist-test.$$}
[ -n "$ROBUSTLIST_DIR" ] || trap 'rm -rf "$T"' EXIT
mkdir -p "$T"
# From the first helper of the section to the end of the file.
sed -n '/^\/\* A robust mutex the ending thread names/,$p' kernel/ke/futex.c > "$T/robust_list_kernel.h"
grep -q '^void exit_robust_list' "$T/robust_list_kernel.h"
gcc -g -O2 -Wall -Wextra -Werror -fsanitize=address,undefined \
	-fno-sanitize-recover=all -I"$T" -pthread \
	-o "$T/test_robust_list" host/robustlist/test_robust_list.c
timeout 60 "$T/test_robust_list"

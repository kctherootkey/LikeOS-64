#!/bin/sh
# A message printed from an NMI, at every instruction of another print on the
# same processor: the console's locks, cut out of kernel/io/console.c.
#
#   host/test-console-nmi.sh       from the repository root, a few seconds
#
# Copyright (C) 2026 The LikeOS Project

set -eu
cd "$(dirname "$0")/.."
T=$(mktemp -d "${TMPDIR:-/tmp}/likeos-console-nmi.XXXXXX")
trap 'rm -rf "$T"' EXIT
src=kernel/io/console.c
{
	sed -n '/^\/\/ Console lock for thread-safe output/,/^\/\/ String buffer for/p' $src
	sed -n '/^static char g_klog_buffer/,/^int klog_read(/p' $src | sed '$d'
	sed -n '/^int kvprintf_log(/,/^}/p' $src
} > "$T/cut.h"
gcc -O2 -g -Wall -Wextra -Werror -fsanitize=undefined \
	-fno-sanitize-recover=all -I"$T" -o "$T/t" host/console/nmi.c
timeout 120 "$T/t"

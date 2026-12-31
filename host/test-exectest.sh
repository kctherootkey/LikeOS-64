#!/bin/sh
# Builds user/bin/tests/exectest.c (execve() from a multi-threaded process)
# with the build machine's compiler and runs it there.  It turns address space
# randomisation off for itself, so its clear_child_tid check must not be
# skipped.  The same program runs on LikeOS as /usr/local/bin/exectest; on the
# build machine it shows what the checks expect.
#
#   host/test-exectest.sh
#
# Environment:
#   TESTEXEC_DIR   build directory (default $TMPDIR/likeos-test-exectest)
# Run it boxed (tmp/boxed.sh), from anywhere.
#
# Copyright (C) 2026 The LikeOS Project

set -e
cd "$(dirname "$0")/.."
OUT=${TESTEXEC_DIR:-${TMPDIR:-/tmp}/likeos-test-exectest}
mkdir -p "$OUT"
${CC:-cc} -O2 -g -Wall -Wextra -Werror -pthread \
	-o "$OUT/exectest" user/bin/tests/exectest.c
r=0
"$OUT/exectest" > "$OUT/exectest.out" || r=$?
cat "$OUT/exectest.out"
if grep -q 'skipped (layout differs)' "$OUT/exectest.out"; then
	echo "FAILED: the program did not turn randomisation off"
	r=1
fi
exit $r

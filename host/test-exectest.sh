#!/bin/sh
# Builds user/bin/tests/exectest.c (execve() from a multi-threaded process)
# with the build machine's compiler and runs it there, address space
# randomisation off so that its clear_child_tid check is not skipped.  The
# same program runs on LikeOS as /usr/local/bin/exectest; on the build
# machine it shows what the checks expect.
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
if command -v setarch >/dev/null 2>&1; then
	exec setarch "$(uname -m)" -R "$OUT/exectest"
fi
exec "$OUT/exectest"

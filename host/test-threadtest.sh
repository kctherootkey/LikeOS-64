#!/bin/sh
# Builds user/bin/tests/threadtest.c (what the threads of a process share,
# and how they end) with the build machine's compiler and runs it there.
# The same program runs on LikeOS as /usr/local/bin/threadtest; on the build
# machine it shows what the checks expect.
#
#   host/test-threadtest.sh
#
# Environment:
#   TESTTHREAD_DIR   build directory (default $TMPDIR/likeos-test-threadtest)
# Run it boxed (tmp/boxed.sh), from anywhere.
#
# Copyright (C) 2026 The LikeOS Project

set -e
cd "$(dirname "$0")/.."
OUT=${TESTTHREAD_DIR:-${TMPDIR:-/tmp}/likeos-test-threadtest}
mkdir -p "$OUT"
${CC:-cc} -O2 -g -Wall -Wextra -Werror -pthread \
	-o "$OUT/threadtest" user/bin/tests/threadtest.c
exec "$OUT/threadtest"

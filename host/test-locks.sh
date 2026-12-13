#!/bin/sh
# Host unit tests for the flock(2) lock table (kernel/fs/flock.c).  Its
# system call glue is left out; the table is built with the build machine's
# compiler against the strict fakes in host/locks (kshim.h, kshim.c: real
# threads, a lost wake-up or a sleep under a spinlock fails the test).
#
#   host/test-locks.sh          AddressSanitizer + UndefinedBehaviorSanitizer
#   host/test-locks.sh tsan     ThreadSanitizer
#   host/test-locks.sh all      both
#
# Environment:
#   TESTLOCKS_DIR   build directory (default $TMPDIR/likeos-test-locks)
# Run it boxed (tmp/boxed.sh), from anywhere.
#
# Copyright (C) 2026 The LikeOS Project

set -e
cd "$(dirname "$0")/.."
OUT=${TESTLOCKS_DIR:-${TMPDIR:-/tmp}/likeos-test-locks}
mkdir -p "$OUT"
case "${1:-asan}" in
asan) exec make -s -C host/locks OUT="$OUT" run ;;
tsan) exec make -s -C host/locks OUT="$OUT" run-tsan ;;
all) exec make -s -C host/locks OUT="$OUT" run run-tsan ;;
*)
	echo "usage: $0 [asan|tsan|all]" >&2
	exit 2
	;;
esac

#!/bin/sh
# Host unit tests for the device-mapper (kernel/dev/md): its sources, all
# but the kernel glue in dm_dev.c, built with the build machine's compiler
# against the strict fakes in host/dm (kshim.h, kshim.c, kfake.h), under
# AddressSanitizer and UndefinedBehaviorSanitizer.
#
#   host/test-dm.sh          build and run
#
# Environment:
#   TESTDM_DIR   build directory (default $TMPDIR/likeos-test-dm)
# Run it boxed (tmp/boxed.sh), from anywhere.
#
# Copyright (C) 2026 The LikeOS Project

set -e
cd "$(dirname "$0")/.."
OUT=${TESTDM_DIR:-${TMPDIR:-/tmp}/likeos-test-dm}
mkdir -p "$OUT"
exec make -s -C host/dm OUT="$OUT" run

#!/bin/sh
# Build and run the archiver engine's host test (host/archiver/test-engine.c)
# against host builds of the ports' libarchive and 7-Zip releases.  Run from
# the repository root, through tmp/boxed.sh.
#
#   host/archiver/test-engine.sh
#
# AR_TEST_VERBOSE=1 prints the failures each job reported.
#
# Copyright (C) 2026 The LikeOS Project

set -e

OUT=${HOST_ARCHIVER_DIR:-$PWD/build/host-archiver}
host/archiver/build-host-tools.sh

EX=user/bin/shell/likeos-explorer/src
WORK=$(mktemp -d "${TMPDIR:-/tmp}/likeos-archiver-test.XXXXXX")
trap 'chmod -R u+w "$WORK" 2>/dev/null; rm -rf "$WORK"' EXIT

cc -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter \
	-Wno-missing-field-initializers \
	-fsanitize=address,undefined -fno-omit-frame-pointer \
	-I"$EX" -I"$OUT/la/include" $(pkg-config --cflags gio-2.0) \
	-Wl,--wrap=write,--wrap=rename,--wrap=opendir \
	-o "$WORK/test-engine" host/archiver/test-engine.c \
	"$EX/backend/ex-archive.c" "$EX/archiver/ar-engine.c" \
	"$EX/archiver/ar-la.c" "$EX/archiver/ar-7z.c" \
	"$OUT/la/lib/libarchive.a" $(pkg-config --libs gio-2.0) \
	-lcrypto -lzstd -lbz2 -lz -llzma -lpthread

export ASAN_OPTIONS=${ASAN_OPTIONS:-detect_leaks=0:exitcode=4}
export UBSAN_OPTIONS=${UBSAN_OPTIONS:-print_stacktrace=1:halt_on_error=1:exitcode=5}
export AR_7ZIP=${AR_7ZIP:-$OUT/7zz}
mkdir -p "$WORK/sandbox"
"$WORK/test-engine" "$WORK/sandbox" "$OUT/samples"

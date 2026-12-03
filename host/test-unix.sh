#!/bin/sh
# Host test of the local socket family (kernel/net/unix_socket.c, compiled
# unchanged) with AddressSanitizer (leaks included) and
# UndefinedBehaviorSanitizer: datagram sockets end to end, a threaded stress
# run, and the stream and socketpair() behaviour that must not change
# (host/unix/test_unix.c).  The kernel pieces the family uses are
# host/unix/uk_shim.c; threads and the C library are host/unix/uh.c.
#
#   host/test-unix.sh
#
# The interrupt-disable instruction of the spinlock helpers cannot run in a
# user process: the family is compiled from its preprocessed form with that
# one instruction removed (threads still contend for the real spinlocks).
# Run from the repository root, through tmp/boxed.sh.
#
# Copyright (C) 2026 The LikeOS Project

set -e
cd "$(dirname "$0")/.."
TMP=${TMPDIR:-/tmp}/likeos-test-unix.$$
trap 'rm -rf "$TMP"' EXIT
mkdir -p "$TMP"
SAN="-fsanitize=address,undefined -fno-sanitize=alignment -fno-sanitize-recover=undefined -fno-omit-frame-pointer"
KFLAGS="-std=gnu11 -O1 -g -ffreestanding -nostdinc -fno-builtin -I.
	-Ikernel/hal/acpica/include -D__LIKEOS__ -D__LIKEOS_KERNEL__
	-DACPI_USE_BUILTIN_STDARG -DCRASH_VERBOSE=1 -Wall -Wextra -Werror
	-Wno-unused-function -Wno-unused-parameter -Wno-sign-compare"

for f in kernel/net/unix_socket.c host/unix/uk_shim.c host/unix/test_unix.c; do
	b=$(basename "$f" .c)
	timeout 300 nice -n 10 cc $KFLAGS -E "$f" -o "$TMP/$b.i"
	# pushfq; popq; cli -> pushfq; popq (user mode may not clear IF)
	sed -i 's/"cli"/""/g' "$TMP/$b.i"
	timeout 300 nice -n 10 cc $KFLAGS -Wno-unused-macros $SAN -c "$TMP/$b.i" \
		-o "$TMP/k_$b.o"
done
timeout 300 nice -n 10 cc -std=gnu11 -O1 -g -Wall -Wextra -Werror $SAN \
	-c host/unix/uh.c -o "$TMP/h_uh.o"
timeout 300 cc $SAN -pthread -o "$TMP/test-unix" "$TMP"/k_*.o "$TMP/h_uh.o"
export ASAN_OPTIONS=${ASAN_OPTIONS:-detect_leaks=1:abort_on_error=1}
export UBSAN_OPTIONS=${UBSAN_OPTIONS:-print_stacktrace=1:halt_on_error=1}
timeout 600 nice -n 10 "$TMP/test-unix"

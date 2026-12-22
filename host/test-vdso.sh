#!/bin/sh
# Host test for the vDSO: its arithmetic, its sequence-counter reader
# against a racing writer, and its own code (kernel/ke/vdso_image.c) run
# against a page the test publishes.  When the kernel has been built, the
# built image (build/vdso.so) is also checked: no relocations, one
# loadable segment, the LIKEOS_1 symbols.  Run from the repository root.
#
# Copyright (C) 2026 The LikeOS Project

set -e
TMP=${TMPDIR:-/tmp}/likeos-vdso-test.$$
trap 'rm -rf "$TMP"' EXIT
mkdir -p "$TMP"
NCPU=$(nproc)
CORES=$((NCPU / 4))
[ "$CORES" -ge 2 ] || CORES=2
LAST=$((CORES - 1))

timeout 300 nice -n 19 cc -std=gnu11 -Wall -Wextra -Werror -O1 -g \
	-fsanitize=address,undefined -fno-sanitize-recover=all -pthread \
	-I. -o "$TMP/test" host/vdso/test.c kernel/ke/vdso_image.c
ASAN_OPTIONS=detect_leaks=1 timeout 300 nice -n 19 \
	taskset -c 0-"$LAST" "$TMP/test"

SO=build/vdso.so
if [ -f "$SO" ]; then
	fail=0
	if LANG=C readelf -rW "$SO" | grep -q R_X86_64; then
		echo "test-vdso: $SO has relocations" >&2
		fail=1
	fi
	n=$(LANG=C readelf -lW "$SO" | grep -c '^  LOAD')
	if [ "$n" != 1 ]; then
		echo "test-vdso: $SO has $n loadable segments" >&2
		fail=1
	fi
	for s in __vdso_clock_gettime __vdso_gettimeofday __vdso_time \
		 __vdso_getcpu __vdso_clock_getres; do
		if ! LANG=C readelf -W --dyn-syms "$SO" | grep -q " $s@@LIKEOS_1\$"; then
			echo "test-vdso: $SO lacks $s@@LIKEOS_1" >&2
			fail=1
		fi
	done
	for t in HASH GNU_HASH SYMTAB STRTAB VERSYM VERDEF; do
		if ! LANG=C readelf -dW "$SO" | grep -q "($t)"; then
			echo "test-vdso: $SO lacks DT_$t" >&2
			fail=1
		fi
	done
	size=$(stat -c %s "$SO")
	if [ "$size" -gt 32768 ]; then
		echo "test-vdso: $SO is $size bytes, over the 8 pages mapped" >&2
		fail=1
	fi
	[ "$fail" = 0 ] || exit 1
	echo "test-vdso: $SO: no relocations, one segment, LIKEOS_1 symbols"
else
	echo "test-vdso: $SO not built, image checks not run"
fi

#!/bin/sh
# Host test for the address-space reservation rules (kernel/mm/reserve.h):
# mmap bounds, the check mprotect makes when it opens a reservation, the
# entry bits of a PROT_NONE page, the walk that steps over absent page
# tables, the PROT_NONE prefix of a range, what smaps_rollup counts a page
# as, and the out-of-memory badness score.  The header under test is the kernel's own; its constants are cut
# out of the kernel headers.  Run from the repository root.
#
# Copyright (C) 2026 The LikeOS Project

set -e
TMP=${TMPDIR:-/tmp}/likeos-mmreserve-test.$$
trap 'rm -rf "$TMP"' EXIT
mkdir -p "$TMP"
{
	grep -E '^#define (PAGE_(SIZE|PRESENT|WRITABLE|USER|ACCESSED|DIRTY|SIZE_FLAG|COW|DEVICE|DIRTY_TRACKED|NO_EXECUTE)|PTE_ADDR_MASK) ' \
		kernel/mm/memory.h
	grep -E '^#define (PROT_(NONE|READ|WRITE|EXEC)|MAP_(SHARED|PRIVATE|ANONYMOUS|NORESERVE)) ' \
		kernel/ke/syscall.h
} > "$TMP/consts.h"
grep -q PAGE_PRESENT "$TMP/consts.h" && grep -q MAP_NORESERVE "$TMP/consts.h" || {
	echo "test-mmreserve: could not cut the constants out of the kernel headers" >&2
	exit 1
}
timeout 300 nice -n 19 cc -std=gnu11 -Wall -Wextra -Werror -O1 -g \
	-fsanitize=address,undefined -fno-sanitize-recover=all \
	-I. -I"$TMP" -o "$TMP/test" host/mmreserve/test.c
ASAN_OPTIONS=detect_leaks=1 timeout 300 nice -n 19 "$TMP/test"

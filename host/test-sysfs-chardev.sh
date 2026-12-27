#!/bin/sh
# Host test for the /sys entries of character devices, with the kernel's own
# code.
#
#   host/test-sysfs-chardev.sh     (from the top of the tree)
#
# Copyright (C) 2026 The LikeOS Project

set -e
TMP=${TMPDIR:-/tmp}/likeos-sysfs-chardev-test.$$
trap 'rm -rf "$TMP"' EXIT
mkdir -p "$TMP"
CC=${CC:-cc}
SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined"
K="-std=gnu11 -g -O1 -Wall -Wextra -ffreestanding -fno-builtin -nostdinc
   -I. -D__LIKEOS__ -D__LIKEOS_KERNEL__ -U__linux__ -U_LINUX -Ulinux
   -include host/hda-mic/prelude.h $SAN"
$CC $K -c kernel/fs/pseudofs.c -o "$TMP/pseudofs.o"
$CC $K -c host/sysfs-chardev/test.c -o "$TMP/test.o"
$CC -g -O1 -Wall -Wextra -fno-builtin $SAN -c host/sof-dmic/shim.c -o "$TMP/shim.o"
# what the test never reaches stays open
$CC $SAN -no-pie -Wl,--unresolved-symbols=ignore-all -o "$TMP/test" \
	"$TMP/test.o" "$TMP/pseudofs.o" "$TMP/shim.o"
ASAN_OPTIONS=detect_leaks=0 "$TMP/test"

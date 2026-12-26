#!/bin/sh
# Host test for the microphones of analog HD-audio codecs, against register
# dumps of real machines (the text files "alsa-info" and /proc/asound print).
#
#   host/test-hda-mic.sh [-l|-v] DUMP...     (from the top of the tree)
#
# DUMP is a file or a directory; without one, tmp/hda-dumps is used.
#
# Copyright (C) 2026 The LikeOS Project

set -e
TMP=${TMPDIR:-/tmp}/likeos-hda-mic-test.$$
trap 'rm -rf "$TMP"' EXIT
mkdir -p "$TMP"
CC=${CC:-cc}
SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined"
K="-std=gnu11 -g -O1 -Wall -Wextra -ffreestanding -fno-builtin -nostdinc
   -I. -D__LIKEOS__ -D__LIKEOS_KERNEL__ -U__linux__ -U_LINUX -Ulinux
   -include host/hda-mic/prelude.h $SAN"
SRC=${HDA_SRC:-kernel/dev/sound}
OBJ=
for f in codec parse generic group realtek conexant idt analog cirrus via ca0132 vm; do
	$CC $K -c "$SRC/hda_$f.c" -o "$TMP/$f.o" &
	OBJ="$OBJ $TMP/$f.o"
done
$CC $K -c host/hda-mic/test.c -o "$TMP/test.o" &
$CC -g -O1 -Wall -Wextra -fno-builtin $SAN -c host/hda-mic/dump.c -o "$TMP/dump.o" &
wait
$CC $SAN -o "$TMP/test" $OBJ "$TMP/test.o" "$TMP/dump.o"
FLAG=
case "$1" in -l | -v) FLAG=$1; shift ;; esac
[ $# -gt 0 ] || set -- tmp/hda-dumps
# a quarter of the files in each of four runs
for n in 0 1 2 3; do
	timeout 100 "$TMP/test" $FLAG -p $n "$@" >"$TMP/out.$n" 2>&1 || echo x >"$TMP/bad" &
done
wait
cat "$TMP"/out.?
[ ! -e "$TMP/bad" ]

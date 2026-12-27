#!/bin/sh
# Host test for recording from end to end: audiod's capture code on the
# kernel's sound core on simulated cards, real and virtual ones.
#
#   host/test-capture-path.sh [-v]      (from the top of the tree)
#
# Copyright (C) 2026 The LikeOS Project

set -e
TMP=${TMPDIR:-/tmp}/likeos-capture-path-test.$$
trap 'rm -rf "$TMP"' EXIT
mkdir -p "$TMP/shim/sys"
echo "#include \"$PWD/kernel/uapi/sound.h\"" >"$TMP/shim/sys/audio.h"
CC=${CC:-cc}
SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined"
K="-std=gnu11 -g -O1 -Wall -Wextra -ffreestanding -fno-builtin -nostdinc
   -I. -D__LIKEOS__ -D__LIKEOS_KERNEL__ -U__linux__ -U_LINUX -Ulinux
   -include host/hda-mic/prelude.h $SAN"
U="-std=gnu11 -g -O1 -Wall -Wextra -D_GNU_SOURCE -I$TMP/shim
   -Iuser/lib/libaudio/include -Iuser/sbin/audiod $SAN"
D=${AUDIOD_SRC:-user/sbin/audiod}
$CC $K -c kernel/dev/sound/snd_pcm.c -o "$TMP/pcm.o" &
$CC $K -c host/capture-path/card.c -o "$TMP/card.o" &
# (no checked variants of the calls that are replaced)
$CC $U -U_FORTIFY_SOURCE -Dopen=t_open -Dclose=t_close -Dread=t_read -Dioctl=t_ioctl \
	-c "$D/capture.c" -o "$TMP/capture.o" &
for f in cappipe convert resample stream mixer proto config access; do
	$CC $U -c "user/sbin/audiod/$f.c" -o "$TMP/$f.o" &
done
$CC $U -c host/capture-path/test.c -o "$TMP/test.o" &
wait
$CC $SAN -o "$TMP/test" "$TMP"/*.o -lm
timeout 100 "$TMP/test" "$@"

#!/bin/sh
# Host test for the built-in microphones behind the audio DSP: the shipped
# topologies and firmware images through the kernel's topology code, and the
# DSP's start against a model of its boot ROM and DMA engines.
#
#   host/test-sof-dmic.sh [-v]     (from the top of the tree)
#
# Copyright (C) 2026 The LikeOS Project

set -e
TMP=${TMPDIR:-/tmp}/likeos-sof-dmic-test.$$
trap 'rm -rf "$TMP"' EXIT
mkdir -p "$TMP"
CC=${CC:-cc}
SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined"
K="-std=gnu11 -g -O1 -Wall -Wextra -ffreestanding -fno-builtin -nostdinc
   -I. -D__LIKEOS__ -D__LIKEOS_KERNEL__ -U__linux__ -U_LINUX -Ulinux
   -DSOF_TPLG_HOST_TEST $SAN"
$CC $K -c kernel/dev/sound/sof_topology.c -o "$TMP/tplg.o"
$CC $K -c host/sof-dmic/test.c -o "$TMP/test.o"
$CC -g -O1 -Wall -Wextra -fno-builtin $SAN -c host/sof-dmic/shim.c -o "$TMP/shim.o"
$CC $SAN -o "$TMP/test" "$TMP/tplg.o" "$TMP/test.o" "$TMP/shim.o"

# the driver's register access goes to the model: only the accessors change
cp kernel/dev/sound/sof_loader.c kernel/dev/sound/sof_dsp.c \
   kernel/dev/sound/*.h host/sof-dmic/boot.c "$TMP/"
for bar in hda:0 dsp:1; do for size in 32:4 16:2 8:1; do
	f="(volatile uint${size%:*}_t \*)(h->s\.${bar%:*} + off)"
	sed -i -e "s/return \*$f;/(void)h; return (uint${size%:*}_t)fake_read(${bar#*:}, off, ${size#*:});/" \
	       -e "s/^\t\*$f = v;/\t(void)h; fake_write(${bar#*:}, off, v, ${size#*:});/" "$TMP/sof_regs.h"
done; done
! grep -n "volatile uint[0-9]*_t \*)(h->s\." "$TMP/sof_regs.h"
for f in sof_loader sof_dsp boot; do
	$CC $K -include host/hda-mic/prelude.h -include host/sof-dmic/boot-regs.h -c "$TMP/$f.c" -o "$TMP/$f.o" &
done
wait
$CC $SAN -o "$TMP/boot" "$TMP/sof_loader.o" "$TMP/sof_dsp.o" "$TMP/boot.o" "$TMP/shim.o"

# the card's part calls all over the sound core: what the test never reaches
# stays open
$CC $K -Ikernel/dev/sound -c host/sof-dmic/order.c -o "$TMP/order.o"
$CC $SAN -Wl,--unresolved-symbols=ignore-all -o "$TMP/order" "$TMP/order.o" "$TMP/shim.o"
"$TMP/order"

timeout 100 "$TMP/boot" "$@" >"$TMP/boot.out" 2>&1 || echo x >"$TMP/bad" &
timeout 100 "$TMP/test" "$@" || echo x >"$TMP/bad"
wait
cat "$TMP/boot.out"
[ ! -e "$TMP/bad" ]

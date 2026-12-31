#!/bin/bash
# Host harness for growing a mounted ext2/3/4 filesystem (the online resize
# requests of kernel/fs/ext4/resize.c).  The driver's real sources
# (kernel/fs/ext4) with the page, inode and name caches are built like the
# kernel -- freestanding, the kernel's own headers -- on the fake kernel of
# host/ext4-resize/kglue.c, under a test program built against the build
# machine's C library (host/ext4-resize/test_resize.c), all of it with
# AddressSanitizer and UndefinedBehaviorSanitizer.  The images are made,
# checked and compared by the build machine's e2fsprogs (mke2fs, e2fsck,
# dumpe2fs, resize2fs); see test_resize.c for the cases.
#
#   host/test-ext4-resize.sh [-q] [-v] [-k] [case...]
#                                  -q  without the crash sweep
#                                  -v  the kernel log to stderr
#                                  -k  keep the images of a failed case
#                                  -j N  processes at a time (default three
#                                  quarters of the processors)
#                                  -n N  the crash sweep only at write N
#                                  case: run only the cases whose names
#                                  contain one of these words
#   host/test-ext4-resize.sh --build    build only, print the binary
#
# Environment:
#   TESTEXT4RESIZE_DIR   build and image directory (default
#                        $TMPDIR/likeos-test-ext4-resize); the images are
#                        sparse and removed as each case ends
# Run it boxed (tmp/boxed.sh), from anywhere.
#
# Copyright (C) 2026 The LikeOS Project

set -u
cd "$(dirname "$0")/.." || exit 2

D=${TESTEXT4RESIZE_DIR:-${TMPDIR:-/tmp}/likeos-test-ext4-resize}
BIN="$D/test-ext4-resize"
mkdir -p "$D/k" "$D/work" || exit 2

CC=${HOSTCC:-cc}
SAN="-fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer"
KFLAGS="-std=gnu11 -O1 -g -fno-strict-aliasing -m64 -ffreestanding
	-nostdlib -nostdinc -fno-builtin -isystem $($CC -print-file-name=include)
	-I. -include host/ext4-resize/prelude.h
	-Ikernel/hal/acpica/include -D__LIKEOS__ -D__LIKEOS_KERNEL__
	-U__linux__ -mno-red-zone -Wall -Wextra -Werror -Wno-unused-parameter
	-Wno-sign-compare -Wno-discarded-qualifiers
	-Wno-missing-field-initializers $SAN"
HFLAGS="-std=gnu11 -O1 -g -D_GNU_SOURCE -Wall -Wextra -Werror
	-Wno-missing-field-initializers -pthread $SAN"

KSRCS="$(ls kernel/fs/ext4/*.c) kernel/fs/pagecache.c kernel/fs/icache.c
       kernel/fs/dcache.c kernel/fs/pathbuf.c host/ext4-resize/kglue.c"
HDRS="$(ls kernel/fs/ext4/*.h kernel/*/*.h kernel/dev/block/*.h)
      host/ext4-resize/kglue.h host/ext4-resize/prelude.h"

# Rebuild an object when its source or any header the kernel shares is
# newer: objects that disagree about a structure hang or crash.
newest_hdr=$(ls -t $HDRS | head -1)
objs=""
todo=""
for s in $KSRCS; do
	case $s in
	kernel/fs/ext4/*) o="$D/k/ext4_$(basename "$s" .c).o" ;;
	*) o="$D/k/$(basename "$s" .c).o" ;;
	esac
	objs="$objs $o"
	if [ ! -f "$o" ] || [ "$s" -nt "$o" ] || [ "$newest_hdr" -nt "$o" ]; then
		todo="$todo $s:$o"
	fi
done
if [ -n "$todo" ]; then
	# shellcheck disable=SC2086
	printf '%s\n' $todo | xargs -P 4 -I{} sh -c '
		s=${1%%:*}; o=${1#*:}
		'"$CC"' '"$(echo $KFLAGS)"' -c "$s" -o "$o" || { rm -f "$o"; exit 1; }' _ {} ||
		exit 1
fi
# shellcheck disable=SC2086
$CC $HFLAGS host/ext4-resize/test_resize.c $objs -o "$BIN" || exit 1

$CC -O2 -Wall -Wextra -Werror -shared -fPIC host/ext4-resize/nosync.c \
	-o "$D/nosync.so" || exit 1

if [ "${1:-}" = "--build" ]; then
	echo "$BIN"
	exit 0
fi

# Two of eight processors stay free; the priority is the box's.
jobs=$(($(nproc) * 3 / 4))
[ "$jobs" -ge 1 ] || jobs=1
NOSYNC_LIB="$D/nosync.so" "$BIN" -j "$jobs" -w "$D/work" "$@"
rc=$?
# -k keeps the images of a failed case for a look; nothing else is left.
case " $* " in
*" -k "*) ;;
*) rm -f "$D"/work/*.img ;;
esac
rm -f "$D"/work/tool.*.log
exit $rc

#!/bin/sh
# Builds LikeOS Explorer's meson project (with LikeOS Archiver) for the
# build host, against the host GTK and the static libarchive that
# build-host-tools.sh made, with every warning an error.  The programs land
# in build/host-archiver/ui (likeos-archiver, likeos-explorer).
#
#   tmp/boxed.sh -- host/archiver/build-ui.sh
#
# Copyright (C) 2026 The LikeOS Project
set -eu
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
OUT="$ROOT/build/host-archiver"
SRC="$ROOT/user/bin/shell/likeos-explorer"
BLD="$OUT/ui"

[ -f "$OUT/la/lib/libarchive.a" ] || {
	echo "no host libarchive: run host/archiver/build-host-tools.sh first" >&2
	exit 1
}
if [ ! -f "$BLD/build.ninja" ]; then
	rm -rf "$BLD"
	meson setup "$BLD" "$SRC" --buildtype=debugoptimized --werror \
		-Dgstreamer=disabled -Dtests=false \
		-Dlibarchive_include="$OUT/la/include" \
		-Dlibarchive_static="$OUT/la/lib/libarchive.a,-lzstd,-lbz2,-llzma"
fi
ninja -C "$BLD" -j4

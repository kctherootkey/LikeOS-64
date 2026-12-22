#!/bin/sh
# Unpack the Chromium tree and apply patches/chromium/*.patch, then unpack the
# test fonts into third_party/test_fonts/test_fonts (see fetch.sh).
#
# The X.Org port's unpack.sh does the work for the source tree; this only says
# which manifest to read.  See ../build.sh for why the ports share one set of
# scripts.
#
# Copyright (C) 2026 The LikeOS Project

here=$(cd "$(dirname "$0")" && pwd)
LIKEOS_PORT_DIR="$here" "$here/../unpack.sh" "$@" || exit

version=$(awk '$2 == "chromium" { print $3 }' "$here/packages.list")
dest="$here/chromium-$version/third_party/test_fonts/test_fonts"
fonts=$(ls "$here"/test-fonts-*.tar.gz 2>/dev/null | head -1)
if [ -z "$fonts" ]; then
	echo "  MISS test fonts (run fetch.sh first)" >&2
	exit 1
fi
if [ -f "$dest/Ahem.ttf" ]; then
	echo "  have test fonts"
	exit 0
fi
mkdir -p "$dest" && tar xzf "$fonts" -C "$dest" || {
	echo "  FAIL test fonts (cannot unpack $(basename "$fonts"))" >&2
	exit 1
}
echo "  unpacked test fonts"

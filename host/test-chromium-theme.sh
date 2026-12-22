#!/bin/sh
# Host check of the colours Chromium takes from the LikeOS desktop themes:
# ui/color/likeos/likeos_palette.h of the Chromium tree, compiled natively
# and run for LikeOS Classic and every CDE palette of res/xorg/themes/cde.
# Every text pair must reach 4.5:1 and every mark or outline 3:1; see
# host/chromium-theme/test_chromium_theme.cc.  Prints a table line per theme.
#
#   host/test-chromium-theme.sh [-v]     (from the top of the tree)
#
# The header is taken from the unpacked tree when it is there (and must then
# equal the one in the patch), else from the patch itself.
#
# Copyright (C) 2026 The LikeOS Project

set -e
PORT=ports/xorg/chromium
VERSION=$(awk '$2 == "chromium" { print $3 }' "$PORT/packages.list")
TREE=$PORT/chromium-$VERSION
HDR=ui/color/likeos/likeos_palette.h
PATCH=$PORT/patches/chromium/0051-likeos-desktop-theme.patch

TMP=${TMPDIR:-/tmp}/likeos-chromium-theme-test.$$
trap 'rm -rf "$TMP"' EXIT
mkdir -p "$TMP/inc/ui/color/likeos"

# The new file as the patch adds it.
from_patch() {
	awk -v f="+++ b/$HDR" '
		$0 == f { on = 1; next }
		on && /^(diff |--- |\+\+\+ )/ { exit }
		on && /^@@/ { next }
		on && /^\+/ { print substr($0, 2) }
	' "$PATCH"
}

if [ -f "$PATCH" ]; then
	from_patch >"$TMP/patch.h"
fi
if [ -f "$TREE/$HDR" ]; then
	cp "$TREE/$HDR" "$TMP/inc/$HDR"
	if [ -s "$TMP/patch.h" ] && ! cmp -s "$TMP/patch.h" "$TREE/$HDR"; then
		echo "FAIL $HDR in the tree differs from $PATCH (run patchwork.sh mkpatch)"
		exit 1
	fi
elif [ -s "$TMP/patch.h" ]; then
	cp "$TMP/patch.h" "$TMP/inc/$HDR"
else
	echo "test-chromium-theme: neither $TREE/$HDR nor $PATCH found" >&2
	exit 1
fi

CXX=${CXX:-c++}
$CXX -std=c++20 -O1 -g -Wall -Wextra -Werror -Wshadow \
	-fsanitize=address,undefined -fno-sanitize-recover=undefined \
	-I "$TMP/inc" -o "$TMP/test" host/chromium-theme/test_chromium_theme.cc
timeout 120 "$TMP/test" res/xorg/themes/cde res/xorg/gtk3/luakit-theme.lua \
	res/xorg/gtk3/theme/cde "$@"

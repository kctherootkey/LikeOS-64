#!/bin/sh
#
# Publish liblikepkg-client -- the client library of the package service,
# likepkgd -- into the X sysroot: the headers (<likepkg/client.h>,
# <likepkg/likepkg.h>, <likepkg/proto.h>), liblikepkg-client.so and its .pc,
# so that the Package Installer and the Application Manager can find it with
# pkg-config and link it.
#
# The library is built by the top-level Makefile (user/lib/liblikepkg/client)
# and copied to build/; when build/ has no copy yet the one in the source
# directory is used.  Nothing is built here.
#
# Every file is copied only when its bytes changed: a fresh mtime on an
# unchanged header would rebuild everything that includes it.  The .pc says
# prefix=/usr like every other in the sysroot; likeos-pkg-config rewrites it to
# the sysroot when it is asked.
#
# Re-runnable.
#
# Copyright (C) 2026 The LikeOS Project

set -e

here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
SYSROOT="${LIKEOS_SYSROOT:-$root/build/xorg-sysroot}"
BUILD="$root/build"
SRC="$root/user/lib/liblikepkg"

inc="$SYSROOT/usr/include/likepkg"
lib="$SYSROOT/usr/lib"
pc="$lib/pkgconfig"

# The library version, from the public header.
version_part() {
	sed -n "s/^#define LPC_VERSION_$1[[:space:]]*\([0-9][0-9]*\).*/\1/p" \
		"$SRC/client/include/likepkg/client.h"
}
major=$(version_part MAJOR)
minor=$(version_part MINOR)
VERSION="${major:-1}.${minor:-0}"

# install_if_changed SRC DST [cp-flags]
install_if_changed() {
	cmp -s "$1" "$2" 2>/dev/null || cp -f $3 "$1" "$2"
}

# The .so: build/ first (what the image carries), else the source tree.
so=""
for f in "$BUILD/liblikepkg-client.so" "$SRC/client/liblikepkg-client.so"; do
	if [ -f "$f" ]; then
		so="$f"
		break
	fi
done
if [ -z "$so" ]; then
	echo "import-liblikepkg: liblikepkg-client.so not built yet (make userland-liblikepkg-client)" >&2
	exit 1
fi

mkdir -p "$inc" "$lib" "$pc"

install_if_changed "$SRC/client/include/likepkg/client.h" "$inc/client.h"
for h in likepkg.h proto.h; do
	install_if_changed "$SRC/include/likepkg/$h" "$inc/$h"
done

# cp -a keeps the build's mtime: a library that really was rebuilt still
# relinks what uses it, an identical one is not touched at all.
install_if_changed "$so" "$lib/liblikepkg-client.so" -a

tmp="$pc/.liblikepkg-client.pc.$$"
sed "s/@VERSION@/$VERSION/g" "$SRC/client/liblikepkg-client.pc.in" >"$tmp"
if cmp -s "$tmp" "$pc/liblikepkg-client.pc" 2>/dev/null; then
	rm -f "$tmp"
else
	mv -f "$tmp" "$pc/liblikepkg-client.pc"
fi

echo "liblikepkg-client $VERSION imported into $SYSROOT"

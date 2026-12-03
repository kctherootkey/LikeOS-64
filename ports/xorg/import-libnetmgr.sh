#!/bin/sh
#
# Publish libnetmgr -- the LikeOS network manager client library -- into the X sysroot:
# the headers (<netmgr/netmgr.h>, <netmgr/proto.h>), libnetmgr.so and a
# libnetmgr.pc, so programs built against the sysroot -- the taskbar's
# network flyout and the network settings -- can find it with
# pkg-config and link it.
#
# The library is built by the top-level Makefile (user/lib/libnetmgr) and
# copied to build/; when build/ has no copy yet the one in the source
# directory is used.  Nothing is built here.
#
# Every file is copied only when its bytes changed.  A fresh mtime on an
# unchanged header makes ninja rebuild everything that includes it, and an
# unchanged library would needlessly relink its users.  The .pc is written
# with prefix=/usr like every other .pc in the sysroot: likeos-pkg-config
# sets PKG_CONFIG_SYSROOT_DIR, so /usr is rewritten to the sysroot at query
# time and the recorded paths stay right for the target.
#
# Re-runnable.
#
# Copyright (C) 2026 The LikeOS Project

set -e

here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
SYSROOT="${LIKEOS_SYSROOT:-$root/build/xorg-sysroot}"
BUILD="$root/build"
SRC="$root/user/lib/libnetmgr"

inc="$SYSROOT/usr/include/netmgr"
lib="$SYSROOT/usr/lib"
pc="$lib/pkgconfig"

# The library version, from the public header.
ver_major=$(sed -n 's/^#define NM_VERSION_MAJOR[[:space:]]*\([0-9][0-9]*\).*/\1/p' \
	"$SRC/include/netmgr/netmgr.h")
ver_minor=$(sed -n 's/^#define NM_VERSION_MINOR[[:space:]]*\([0-9][0-9]*\).*/\1/p' \
	"$SRC/include/netmgr/netmgr.h")
VERSION="${ver_major:-1}.${ver_minor:-0}"

# install_if_changed SRC DST [cp-flags]
install_if_changed() {
	if ! cmp -s "$1" "$2" 2>/dev/null; then
		cp -f $3 "$1" "$2"
		return 0
	fi
	return 1
}

# The .so: build/ first (what the image carries), else the source tree.
so=""
for f in "$BUILD/libnetmgr.so" "$SRC/libnetmgr.so"; do
	if [ -f "$f" ]; then
		so="$f"
		break
	fi
done
if [ -z "$so" ]; then
	echo "import-libnetmgr: libnetmgr.so not built yet (make userland-libnetmgr)" >&2
	exit 1
fi

mkdir -p "$inc" "$lib" "$pc"

for h in netmgr.h proto.h; do
	install_if_changed "$SRC/include/netmgr/$h" "$inc/$h" || true
done

# cp -a keeps the build's mtime: a library that really was rebuilt still
# relinks what uses it, an identical one is not touched at all.
install_if_changed "$so" "$lib/libnetmgr.so" -a || true

# write_pc: generated from libnetmgr.pc.in into a temporary file, installed
# only when it differs.
write_pc() {
	tmp="$pc/.libnetmgr.pc.$$"
	sed "s/@VERSION@/$VERSION/g" "$SRC/libnetmgr.pc.in" >"$tmp"
	if cmp -s "$tmp" "$pc/libnetmgr.pc" 2>/dev/null; then
		rm -f "$tmp"
	else
		mv -f "$tmp" "$pc/libnetmgr.pc"
	fi
}
write_pc

echo "  libnetmgr $VERSION"
echo "libnetmgr imported into $SYSROOT"

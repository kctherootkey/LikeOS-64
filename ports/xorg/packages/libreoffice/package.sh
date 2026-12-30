#!/bin/sh
# Put the tree of LibreOffice's package together.
#
#   package.sh SOURCE TREE     SOURCE: LibreOffice's tree, compiled
#                              TREE:   the package's tree, made anew
#
# Copyright (C) 2026 The LikeOS Project
set -eu

here=$(cd "$(dirname "$0")/.." && pwd)
root=$(cd "$here/../../.." && pwd)
source=$1
tree=$2
made=$source/instdir

[ -x "$made/program/soffice.bin" ] ||
	{ echo "libreoffice: $made is not complete" >&2; exit 1; }
rm -rf "$tree"
mkdir -p "$tree/bin"
for part in program share presets help readmes LICENSE LICENSE.html CREDITS.fodt \
	NOTICE; do
	cp -a "$made/$part" "$tree/"
done

# For a debugger, and the pages for programmers.
find "$tree" -name '*-gdb.py' -delete
rm -rf "$tree/program/gdbtrace" "$tree"/share/gdb

# How Python was compiled, for programs that ask it: without this machine's
# directories.
for file in "$tree"/program/python-core-*/lib/_sysconfigdata_*.py; do
	sed -i -e "s|$source|/usr/src/libreoffice|g" -e "s|$root|/usr/src|g" \
		"$file"
done

# ---- what LikeOS adds --------------------------------------------------------
cp "$here/libreoffice/bin/libreoffice" "$tree/bin/libreoffice"
chmod 755 "$tree/bin/libreoffice"
for name in soffice lowriter localc loimpress lodraw lobase lomath; do
	ln -s libreoffice "$tree/bin/$name"
done
cp "$here/libreoffice/likeos.xcd" "$tree/share/registry/likeos.xcd"

# ---- checks ------------------------------------------------------------------
# Every library something in the tree asks for is in the tree or LikeOS's.
sysroot=${LIKEOS_SYSROOT:-$root/build/xorg-sysroot}
find "$tree" -type f \( -name '*.so*' -o -perm -u+x \) \
	-exec readelf -d {} + 2>/dev/null |
	sed -n 's/.*(NEEDED).*\[\(.*\)\]/\1/p' | sort -u |
	while read -r so; do
		[ -e "$tree/program/$so" ] || [ -e "$sysroot/usr/lib/$so" ] ||
			[ -e "$sysroot/lib/$so" ] ||
			[ -e "$root/user/lib/libc/$so" ] ||
			[ -e "$root/user/lib/rtld/$so" ] || echo "$so"
	done >"$source/.likeos-missing"
if [ -s "$source/.likeos-missing" ]; then
	echo "libreoffice: these libraries are nowhere:" >&2
	cat "$source/.likeos-missing" >&2
	exit 1
fi
# Nothing may name a directory of the machine it was built on.  Programs and
# libraries do; lpkg-build.py takes that out when it packs them.
grep -rlIF "$root" "$tree" >"$source/.likeos-paths" || :
if [ -s "$source/.likeos-paths" ]; then
	echo "libreoffice: these name a directory of this machine:" >&2
	cat "$source/.likeos-paths" >&2
	exit 1
fi

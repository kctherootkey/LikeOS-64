#!/bin/sh
# Put the tree of Thunderbird's package together.
#
#   package.sh SOURCE TREE     SOURCE: Thunderbird's tree, compiled
#                              TREE:   the package's tree, made anew
#
# Copyright (C) 2026 The LikeOS Project
set -eu

here=$(cd "$(dirname "$0")/.." && pwd)
root=$(cd "$here/../../.." && pwd)
source=$1
tree=$2
object=$source/.likeos-build

# Thunderbird's own list of what belongs to the program; it also puts the
# scripts and pictures together in two archives.
rm -rf "$object/dist/thunderbird"
# about:buildconfig and a list made by a script name the directories of the
# machine it was built on.
grep -RlIF "$root" "$object/dist/bin/chrome" "$object/dist/bin/modules" |
	while read -r file; do
		sed -i --follow-symlinks "s,$root,/usr/src/likeos,g" "$file"
	done
make -s -C "$object/comm/mail/installer" stage-package
made=$object/dist/thunderbird
[ -x "$made/thunderbird" ] && [ -f "$made/libxul.so" ] ||
	{ echo "thunderbird: $made is not complete" >&2; exit 1; }

rm -rf "$tree"
mkdir -p "$tree/bin"
cp -a "$made" "$tree/thunderbird"
# The same program a second time, for old scripts.
rm -f "$tree/thunderbird/thunderbird-bin"
# Sends reports about the user when Thunderbird has ended; there are none.
rm -f "$tree/thunderbird/pingsender"

# For encrypted chats; build.sh has made it.
cp "$here/.sysroot/thunderbird-tools/libotr/libotr.so" "$tree/thunderbird/"

# ---- what LikeOS adds --------------------------------------------------------
cp "$here/thunderbird/bin/thunderbird" "$tree/bin/thunderbird"
chmod 755 "$tree/bin/thunderbird"
cp "$source/LICENSE" "$tree/LICENSE"

# ---- checks ------------------------------------------------------------------
# Every library something in the tree asks for is in the tree or LikeOS's.
sysroot=${LIKEOS_SYSROOT:-$root/build/xorg-sysroot}
find "$tree" -type f \( -name '*.so*' -o -perm -u+x \) \
	-exec readelf -d {} + 2>/dev/null |
	sed -n 's/.*(NEEDED).*\[\(.*\)\]/\1/p' | sort -u |
	while read -r so; do
		[ -e "$tree/thunderbird/$so" ] ||
			[ -e "$sysroot/usr/lib/$so" ] ||
			[ -e "$sysroot/lib/$so" ] ||
			[ -e "$root/user/lib/libc/$so" ] ||
			[ -e "$root/user/lib/rtld/$so" ] || echo "$so"
	done >"$source/.likeos-missing"
if [ -s "$source/.likeos-missing" ]; then
	echo "thunderbird: these libraries are nowhere:" >&2
	cat "$source/.likeos-missing" >&2
	exit 1
fi
# Nothing may name a directory of the machine it was built on.  Programs and
# libraries do; lpkg-build.py takes that out when it packs them.
{
	grep -rlIF "$root" "$tree"
	find "$tree" -name '*.ja' -exec grep -laF "$root" {} +
} >"$source/.likeos-paths" || :
if [ -s "$source/.likeos-paths" ]; then
	echo "thunderbird: these name a directory of this machine:" >&2
	cat "$source/.likeos-paths" >&2
	exit 1
fi

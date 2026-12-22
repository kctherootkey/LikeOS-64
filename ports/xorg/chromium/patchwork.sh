#!/bin/sh
# Patch workflow for the Chromium tree, which is far too large to keep in git.
#
#   ./patchwork.sh edit <path>...       save the pristine copy of each file
#                                        (once) BEFORE changing it; a path that
#                                        does not exist yet is recorded as new
#   ./patchwork.sh diff <path>...       show the changes of those files
#   ./patchwork.sh mkpatch NNNN-name "<one-line description>" <path>...
#                                        write patches/chromium/NNNN-name.patch
#                                        (unified, -p1, a/ and b/ prefixes)
#   ./patchwork.sh list                 every file saved so far, and whether it
#                                        is in a patch already
#
# Paths are relative to the tree's top (chromium-<version>/).  Pristine copies
# live in .pristine/ beside the tree; a new file is marked by an empty
# .pristine/<path>.new.  unpack.sh applies patches/chromium/*.patch in name
# order on a fresh unpack, so every change must end up in exactly one patch.
#
# Copyright (C) 2026 The LikeOS Project

set -u
here=$(cd "$(dirname "$0")" && pwd)
version=$(awk '$2 == "chromium" { print $3 }' "$here/packages.list")
tree="$here/chromium-$version"
pristine="$here/.pristine"
patches="$here/patches/chromium"

cmd=${1:-}
[ $# -gt 0 ] && shift

pdiff() {
	f=$1
	if [ -e "$pristine/$f.new" ]; then
		diff -uN --label /dev/null --label "b/$f" /dev/null "$tree/$f"
	else
		diff -u --label "a/$f" --label "b/$f" "$pristine/$f" "$tree/$f"
	fi
}

case "$cmd" in
edit)
	for f in "$@"; do
		[ -e "$pristine/$f" ] || [ -e "$pristine/$f.new" ] && continue
		mkdir -p "$pristine/$(dirname "$f")"
		if [ -e "$tree/$f" ]; then
			cp -p "$tree/$f" "$pristine/$f"
		else
			: >"$pristine/$f.new"
		fi
	done
	;;
diff)
	for f in "$@"; do pdiff "$f"; done
	;;
mkpatch)
	name=$1
	desc=$2
	shift 2
	out="$patches/$name.patch"
	mkdir -p "$patches"
	{
		echo "$desc"
		echo
		echo "Copyright (C) 2026 The LikeOS Project"
		echo
		for f in "$@"; do pdiff "$f"; done
	} >"$out"
	echo "wrote $out"
	;;
list)
	(cd "$pristine" 2>/dev/null && find . -type f | sed 's|^\./||; s|\.new$||') |
		while read -r f; do
			if grep -lq "^+++ b/$f\$" "$patches"/*.patch 2>/dev/null; then
				echo "in patch  $f"
			else
				echo "UNPATCHED $f"
			fi
		done
	;;
*)
	sed -n '2,18p' "$0" | sed 's/^# \{0,1\}//'
	exit 2
	;;
esac

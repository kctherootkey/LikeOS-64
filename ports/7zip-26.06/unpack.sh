#!/bin/sh
# unpack.sh — unpack the vendored 7-Zip source tarball and apply the LikeOS
# patches.
#
# The tarball stays pristine and every deviation from upstream is one
# reviewable file under patches/.  Editing src/ by hand works right up until
# the next re-unpack throws the change away with nothing to say it ever
# existed, so changes belong in a patch or they do not belong at all.
#
# Unpacks to src/: 7-Zip's tarball has no top-level directory (Asm/, C/,
# CPP/ and DOC/ are at its top), so it is unpacked into src/ itself.  src/
# is generated and ignored by git.
#
# Used by Makefile.likeos.
#
# Idempotent: an existing src/ is left alone.  Use ./unpack.sh --force to
# discard it and start from the tarball again, which is how you pick up an
# edited patch.
#
# Usage:  ./unpack.sh [--force] [DIR]     (DIR: where src/ goes, default here)
#
# Copyright (C) 2026 The LikeOS Project

set -eu

here=$(cd "$(dirname "$0")" && pwd)
cd "$here"

tarball="7z2606-src.tar.xz"

force=0
if [ "${1:-}" = "--force" ]; then
	force=1
	shift
fi
dest=${1:-$here}
src="$dest/src"

if [ ! -f "$tarball" ]; then
	echo "unpack.sh: $tarball is missing" >&2
	exit 1
fi

if [ -d "$src" ]; then
	if [ "$force" = 0 ]; then
		echo "  have $src/  (./unpack.sh --force to re-unpack)"
		exit 0
	fi
	echo "  rm   $src/"
	rm -rf "$src"
fi

tmp="$dest/.unpack.$$"
rm -rf "$tmp"
mkdir -p "$tmp"

echo "  tar  $tarball"
if ! tar xf "$tarball" -C "$tmp"; then
	echo "unpack.sh: cannot unpack $tarball" >&2
	rm -rf "$tmp"
	exit 1
fi

# The tarball's top holds the source directories themselves.
if [ ! -d "$tmp/CPP/7zip" ]; then
	echo "unpack.sh: no CPP/7zip inside $tarball" >&2
	rm -rf "$tmp"
	exit 1
fi
mv "$tmp" "$src"
# Some of its files are read-only, which patch(1) complains about.
chmod -R u+w "$src"

# Patches apply in name order; number them so the order is visible.
if [ -d patches ]; then
	n=0
	for p in patches/*.patch; do
		[ -f "$p" ] || continue
		if ! (cd "$src" && patch -p1 --forward --silent <"$here/$p"); then
			echo "unpack.sh: FAILED to apply $(basename "$p")" >&2
			exit 1
		fi
		echo "  patch $(basename "$p")"
		n=$((n + 1))
	done
	[ "$n" = 0 ] && echo "  (no patches yet)"
fi

echo "unpack.sh: 7zip-26.06 ready in $src/"

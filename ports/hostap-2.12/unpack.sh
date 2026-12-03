#!/bin/sh
# unpack.sh — unpack the vendored wpa_supplicant and hostapd tarballs and
# apply the LikeOS patches.
#
# The tarballs stay pristine and every deviation from the release is one
# reviewable file under patches/.  Editing src/ by hand works right up until
# the next re-unpack throws the change away with nothing to say it ever
# existed, so changes belong in a patch or they do not belong at all.
#
# Both releases carry the same src/ tree (drivers, crypto, common code) next
# to their own program directory, so they unpack side by side:
#   src/wpa_supplicant/   (wpa_supplicant-2.12.tar.gz)
#   src/hostapd/          (hostapd-2.12.tar.gz)
# src/ is generated and ignored by git.
#
# Patches, applied with `patch -p1` from inside each tree, in name order:
#   patches/common/*.patch          to both trees (changes to the shared src/)
#   patches/wpa_supplicant/*.patch  to src/wpa_supplicant only
#   patches/hostapd/*.patch         to src/hostapd only
#
# Used by Makefile.likeos.
#
# Idempotent: an existing src/ is left alone.  Use ./unpack.sh --force to
# discard it and start from the tarballs again, which is how you pick up an
# edited patch.
#
# Usage:  ./unpack.sh [--force]
#
# Copyright (C) 2026 The LikeOS Project

set -eu

here=$(cd "$(dirname "$0")" && pwd)
cd "$here"

version=2.12

force=0
if [ "${1:-}" = "--force" ]; then
	force=1
	shift
fi
src="$here/src"

for pkg in wpa_supplicant hostapd; do
	if [ ! -f "$pkg-$version.tar.gz" ]; then
		echo "unpack.sh: $pkg-$version.tar.gz is missing" >&2
		exit 1
	fi
done

if [ -d "$src" ]; then
	if [ "$force" = 0 ]; then
		echo "  have $src/  (./unpack.sh --force to re-unpack)"
		exit 0
	fi
	echo "  rm   $src/"
	rm -rf "$src"
fi

tmp="$here/.unpack.$$"
rm -rf "$tmp"
mkdir -p "$tmp" "$src"
trap 'rm -rf "$tmp"' EXIT

apply() {
	# apply TREE DIR: every patch of DIR to TREE
	[ -d "$2" ] || return 0
	for p in "$2"/*.patch; do
		[ -f "$p" ] || continue
		if ! (cd "$1" && patch -p1 --forward --silent <"$here/$p"); then
			echo "unpack.sh: FAILED to apply $p to $(basename "$1")" >&2
			exit 1
		fi
		echo "  patch $p -> $(basename "$1")"
	done
}

for pkg in wpa_supplicant hostapd; do
	tarball="$pkg-$version.tar.gz"
	echo "  tar  $tarball"
	if ! tar xf "$tarball" -C "$tmp"; then
		echo "unpack.sh: cannot unpack $tarball" >&2
		exit 1
	fi
	if [ ! -d "$tmp/$pkg-$version" ]; then
		echo "unpack.sh: no $pkg-$version/ inside $tarball" >&2
		exit 1
	fi
	mv "$tmp/$pkg-$version" "$src/$pkg"
	apply "$src/$pkg" patches/common
	apply "$src/$pkg" "patches/$pkg"
done

echo "unpack.sh: wpa_supplicant-$version and hostapd-$version ready in $src/"

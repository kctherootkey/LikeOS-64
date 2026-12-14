#!/bin/sh
# fetch.sh - download the XZ Utils release tarball and check it against
# checksums.sha256.
#
# The tarball is kept in this directory (it is what unpack.sh unpacks), so
# this is only needed to recreate it.  The source is the project's GitHub
# release area, where 5.8.5 is the latest stable release (2026-12-14); the
# recorded checksum is that of the tarball whose detached signature
# (xz-5.8.5.tar.xz.sig, by Lasse Collin's key from tukaani.org) verified on
# 2026-12-14.  A mismatch fails and keeps nothing.
#
# Usage:  ./fetch.sh
#
# Copyright (C) 2026 The LikeOS Project

set -eu

here=$(cd "$(dirname "$0")" && pwd)
cd "$here"

file="xz-5.8.5.tar.xz"
url="https://github.com/tukaani-project/xz/releases/download/v5.8.5/xz-5.8.5.tar.xz"

if [ ! -f "$file" ]; then
	echo "  get  $url"
	if ! curl -fsSL --connect-timeout 20 -o "$file.part" "$url"; then
		rm -f "$file.part"
		echo "fetch.sh: download failed: $url" >&2
		exit 1
	fi
	mv "$file.part" "$file"
fi

if ! sha256sum -c --quiet checksums.sha256; then
	echo "fetch.sh: $file does not match checksums.sha256" >&2
	mv "$file" "$file.bad"
	exit 1
fi
echo "fetch.sh: $file ok"

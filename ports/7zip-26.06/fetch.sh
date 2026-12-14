#!/bin/sh
# fetch.sh - download the 7-Zip source tarball and check it against
# checksums.sha256.
#
# The tarball is kept in this directory (it is what unpack.sh unpacks), so
# this is only needed to recreate it.  The source is the release area of
# Igor Pavlov's 7-Zip repository on GitHub, where 26.06 (2026-11-06) is the
# latest stable release (checked against https://www.7-zip.org/ on
# 2026-12-14).  7-Zip publishes no signatures: the recorded checksum is that
# of the GitHub release file, which was byte for byte the same as the
# 7z2606-src.tar.xz of 7-Zip's SourceForge download area (compared
# 2026-12-14).  A mismatch fails and keeps nothing.
#
# Usage:  ./fetch.sh
#
# Copyright (C) 2026 The LikeOS Project

set -eu

here=$(cd "$(dirname "$0")" && pwd)
cd "$here"

file="7z2606-src.tar.xz"
url="https://github.com/ip7z/7zip/releases/download/26.06/7z2606-src.tar.xz"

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

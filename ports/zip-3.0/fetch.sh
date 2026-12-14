#!/bin/sh
# fetch.sh - download the Info-ZIP Zip 3.0 source tarball and check it
# against checksums.sha256.
#
# The tarball is kept in this directory (it is what unpack.sh unpacks), so
# this is only needed to recreate it.  The source is Info-ZIP's SourceForge
# area; Zip 3.0 (2008) is the last release and still the current one
# (checked 2026-12-14).  Info-ZIP signs nothing: the recorded checksum is
# the one Debian's zip_3.0-16.dsc lists for zip_3.0.orig.tar.gz, which is
# this file byte for byte (compared 2026-12-14).  The patches in patches/
# are Debian's series of that version.  A mismatch fails and keeps nothing.
#
# Usage:  ./fetch.sh
#
# Copyright (C) 2026 The LikeOS Project

set -eu

here=$(cd "$(dirname "$0")" && pwd)
cd "$here"

file="zip30.tar.gz"
url="https://downloads.sourceforge.net/infozip/zip30.tar.gz"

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

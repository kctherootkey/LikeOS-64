#!/bin/sh
# fetch.sh - download the LVM2 release tarball and check it against
# checksums.sha256.
#
# The tarball is kept in this directory (it is what unpack.sh unpacks), so
# this is only needed to recreate it.  The source is the project's release
# area on sourceware.org.  The recorded checksum was taken from the tarball
# after its detached signature (LVM2.2.03.44.tgz.asc, key D501 A478 440A
# E2FD 130A 1BE8 B911 2431 E509 039F, the release manager's key published
# beside the releases as mcsontos.pubkey.asc) verified, and agrees with the
# release area's sha512.sum (checked 2026-12-12).  A mismatch fails and
# keeps nothing.
#
# Usage:  ./fetch.sh
#
# Copyright (C) 2026 The LikeOS Project

set -eu

here=$(cd "$(dirname "$0")" && pwd)
cd "$here"

version=2.03.44
file="LVM2.$version.tgz"
url="https://sourceware.org/pub/lvm2/$file"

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

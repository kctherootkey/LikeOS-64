#!/bin/sh
# fetch.sh - download the wpa_supplicant and hostapd release tarballs and
# check them against checksums.sha256.
#
# The tarballs are kept in this directory (they are what unpack.sh unpacks),
# so this is only needed to recreate them.  The source is the project's
# release directory (the url below); the recorded checksums are those of the
# 2.12 tarballs downloaded on 2026-11-30.  A mismatch fails and keeps nothing.
#
# Usage:  ./fetch.sh
#
# Copyright (C) 2026 The LikeOS Project

set -eu

here=$(cd "$(dirname "$0")" && pwd)
cd "$here"

version=2.12

for pkg in wpa_supplicant hostapd; do
	file="$pkg-$version.tar.gz"
	url="https://w1.fi/releases/$file"
	if [ ! -f "$file" ]; then
		echo "  get  $url"
		if ! curl -fsSL --connect-timeout 20 -o "$file.part" "$url"; then
			rm -f "$file.part"
			echo "fetch.sh: download failed: $url" >&2
			exit 1
		fi
		mv "$file.part" "$file"
	fi
done

if ! sha256sum -c --quiet checksums.sha256; then
	echo "fetch.sh: a tarball does not match checksums.sha256" >&2
	for pkg in wpa_supplicant hostapd; do
		file="$pkg-$version.tar.gz"
		grep " $file\$" checksums.sha256 | sha256sum -c --quiet - 2>/dev/null ||
			mv "$file" "$file.bad"
	done
	exit 1
fi
echo "fetch.sh: wpa_supplicant-$version.tar.gz hostapd-$version.tar.gz ok"

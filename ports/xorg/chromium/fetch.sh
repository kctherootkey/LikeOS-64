#!/bin/sh
# Fetch the Chromium source tarball (and record/verify its checksum), plus the
# test fonts the test programs (base_unittests and others) need.
#
# The X.Org port's fetch.sh does the work for the source tarball; this only
# says which manifest to read.  See ../build.sh for why the ports share one set
# of scripts.
#
# The official source tarball leaves out third_party/test_fonts/test_fonts,
# which a checkout takes from a Google Cloud Storage object named in DEPS.
# The object and its sha256 are pinned here exactly as DEPS pins them; the
# archive is kept as test-fonts-<object>.tar.gz and unpack.sh unpacks it into
# the tree.
#
# Copyright (C) 2026 The LikeOS Project

here=$(cd "$(dirname "$0")" && pwd)
LIKEOS_PORT_DIR="$here" "$here/../fetch.sh" "$@" || exit

fonts_object=9c07d19d9c5ee1ff94f717e6fb17e0c8c354e6f9
fonts_sha256=f0e9628f9e43e3f3476cde06a1849058de460e0e037b7449ce0d42b9a73c37d5
fonts="$here/test-fonts-$fonts_object.tar.gz"

if [ ! -f "$fonts" ]; then
	if ! curl -fsSL --connect-timeout 25 -o "$fonts.part" \
		"https://storage.googleapis.com/chromium-fonts/$fonts_object"; then
		rm -f "$fonts.part"
		echo "  FAIL test fonts ($fonts_object)" >&2
		exit 1
	fi
	mv "$fonts.part" "$fonts"
	echo "  got  $(basename "$fonts")"
fi
have=$(sha256sum "$fonts" | cut -d' ' -f1)
if [ "$have" != "$fonts_sha256" ]; then
	echo "  BAD  $(basename "$fonts")" >&2
	echo "         pinned  $fonts_sha256" >&2
	echo "         on disk $have" >&2
	exit 1
fi
echo "  have $(basename "$fonts") (checksum verified)"

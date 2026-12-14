#!/bin/sh
# Build the host copies of libarchive and 7-Zip the archiver's host tests
# run against: the same releases as the ports, from the ports' own
# tarballs, into build/host-archiver (kept between runs).  Run from the
# repository root; prints nothing when everything is built already.
#
#   host/archiver/build-host-tools.sh
#
# Environment: LA_TARBALL / SEVENZIP_TARBALL name other tarballs (the
# ports' are used when present).
#
# Copyright (C) 2026 The LikeOS Project

set -e

OUT=${HOST_ARCHIVER_DIR:-$PWD/build/host-archiver}
mkdir -p "$OUT"

la_tar=${LA_TARBALL:-$(ls ports/libarchive-*/libarchive-*.tar.* 2>/dev/null | head -n 1)}
sz_tar=${SEVENZIP_TARBALL:-$(ls ports/7zip-*/7z*-src.tar.* 2>/dev/null | head -n 1)}

# libarchive: static, with zlib, liblzma, libbz2, libzstd and OpenSSL (zip
# AES) from the host, as the port has them.
if [ ! -f "$OUT/la/lib/libarchive.a" ]; then
	[ -n "$la_tar" ] || { echo "no libarchive tarball (LA_TARBALL)" >&2; exit 1; }
	rm -rf "$OUT/la-src"
	mkdir -p "$OUT/la-src"
	tar xf "$la_tar" -C "$OUT/la-src" --strip-components=1
	( cd "$OUT/la-src" &&
	  ./configure --prefix="$OUT/la" --disable-shared --enable-static \
		--without-xml2 --without-expat --without-lz4 --without-libb2 \
		--without-iconv --with-openssl --with-zstd --with-lzma \
		--with-bz2lib --with-zlib --disable-bsdtar --disable-bsdcpio \
		--disable-bsdcat --disable-bsdunzip --disable-acl --disable-xattr \
		--without-nettle --without-mbedtls --without-cng \
		> "$OUT/la-configure.log" 2>&1 &&
	  make -j4 > "$OUT/la-make.log" 2>&1 &&
	  make install > "$OUT/la-install.log" 2>&1 )
fi

# 7-Zip: the console program 7zz, with RAR.
if [ ! -x "$OUT/7zz" ]; then
	[ -n "$sz_tar" ] || { echo "no 7-Zip tarball (SEVENZIP_TARBALL)" >&2; exit 1; }
	rm -rf "$OUT/7z-src"
	mkdir -p "$OUT/7z-src"
	tar xf "$sz_tar" -C "$OUT/7z-src"
	( cd "$OUT/7z-src/CPP/7zip/Bundles/Alone2" &&
	  make -j4 -f makefile.gcc > "$OUT/7z-make.log" 2>&1 )
	cp "$OUT/7z-src/CPP/7zip/Bundles/Alone2/_o/7zz" "$OUT/7zz"
fi

# The encrypted RAR samples of libarchive's own test suite.
if [ ! -f "$OUT/samples/rar4_encrypted.rar" ]; then
	mkdir -p "$OUT/samples"
	for n in rar4_encrypted.rar rar5_encrypted_filenames.rar \
		rar5_solid_encrypted.rar; do
		python3 -I -c '
import binascii, sys
out = bytearray()
on = False
for l in open(sys.argv[1]).read().splitlines():
    if l.startswith("begin"):
        on = True
        continue
    if l == "end":
        break
    if on and l:
        out += binascii.a2b_uu(l)
open(sys.argv[2], "wb").write(out)
' "$OUT/la-src/libarchive/test/test_read_format_$n.uu" "$OUT/samples/$n"
	done
fi

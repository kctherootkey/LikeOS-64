#!/bin/sh
# likeos-survey.sh - record what libarchive's configure decides for the
# LikeOS libc and the compression ports.  A maintenance tool, not part of
# the build.
#
# The port is built without running configure (see Makefile.likeos): what
# configure would decide is kept in this directory as config.h, a reviewed
# file.  This script produces it afresh, for a new libarchive release or
# after the libc gained or lost a function.  It runs libarchive's configure
# once, cross, against the LikeOS libc headers and libc.so and the
# libraries the port links (the compiler wrapper below compiles and links
# exactly as Makefile.likeos does), in a scratch directory.  What configure
# cannot test without running a program on LikeOS it takes from
# likeos-survey.cache (each answer is explained there).
#
# The libraries: zlib (ports/lib/zlib-1.3.1), liblzma (ports/xz-5.8.5),
# libbz2 (ports/bzip2-1.0.8), libzstd (ports/zstd-1.5.7) and libcrypto
# (ports/openssl-3.5.6: the hashes of mtree/xar/7z/rar, and the AES, HMAC
# and PBKDF2 of encrypted zip archives).  Not used: lz4, lzo2, libb2 (the
# bundled BLAKE2 is taken), libxml2/expat (no xar reading or writing),
# ACLs (the library does not read or restore them), the bsdtar/bsdcpio/
# bsdcat/bsdunzip programs (GNU tar is /bin/tar).
#
# The result lands in OUTDIR (default ./survey); compare it with config.h in
# this directory and take it over by hand (config.h keeps its LikeOS header
# comment).
#
# Needs: src/ unpacked (./unpack.sh), the libc, zlib, openssl, xz, bzip2
# and zstd ports built.
#
# Usage:  ./likeos-survey.sh [OUTDIR]
#
# Copyright (C) 2026 The LikeOS Project

set -eu

here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
out=${1:-$here/survey}
case "$out" in /*) ;; *) out=$(pwd)/$out ;; esac

libc="$root/user/lib/libc"
rtld="$root/user/lib/rtld"
zlib="$root/ports/lib/zlib-1.3.1"
zlibso="$root/build"
ssl="$root/ports/openssl-3.5.6"
xz="$root/ports/xz-5.8.5/build"
bz2="$root/ports/bzip2-1.0.8/build"
zstd="$root/ports/zstd-1.5.7/build"
configsub="$root/ports/xorg/toolchain/config.sub"

[ -d "$here/src" ] || { echo "likeos-survey.sh: run ./unpack.sh first" >&2; exit 1; }
[ -f "$libc/libc.so" ] || { echo "likeos-survey.sh: build the libc first" >&2; exit 1; }
for f in "$zlibso/libz.so" "$ssl/libcrypto.so" "$xz/lib/liblzma.a" \
		"$bz2/lib/libbz2.a" "$zstd/lib/libzstd.a"; do
	[ -f "$f" ] || { echo "likeos-survey.sh: $f is missing (build its port)" >&2; exit 1; }
done

work=$(mktemp -d "${TMPDIR:-/tmp}/libarchive-survey.XXXXXX")
trap 'rm -rf "$work"' EXIT

# A copy of the (patched) sources, with a config.sub that knows the
# x86_64-unknown-likeos triple.
cp -a "$here/src" "$work/src"
cp "$configsub" "$work/src/build/autoconf/config.sub"

# The compiler: the host gcc with only the LikeOS libc headers and those of
# the libraries, linking a PIE against crt1.o, libc.so and ld-likeos.so, as
# Makefile.likeos does.
mkdir -p "$work/bin"
cat >"$work/bin/likeos-gcc" <<EOF
#!/bin/sh
gccinc=\$(gcc -print-file-name=include)
inc="-nostdinc -isystem $libc/include -isystem \$gccinc -I$zlib -I$ssl/include -I$xz/include -I$bz2/include -I$zstd/include"
fl="-mno-red-zone -fstack-protector-strong -fPIE -pthread -D__LIKEOS__ -U__linux__ -U__linux -Ulinux -U__gnu_linux__"
link=1
for a in "\$@"; do case "\$a" in -c|-E|-S|-M|-MM) link=0 ;; esac; done
[ \$link = 0 ] && exec gcc \$inc \$fl "\$@"
exec gcc \$inc \$fl -nostdlib -nostartfiles -pie \\
	-Wl,-T,$root/user/bin/user_dyn.lds -Wl,--hash-style=gnu -Wl,--build-id=none \\
	-Wl,-z,now -Wl,-dynamic-linker,/lib/ld-likeos.so \\
	-L$libc -L$rtld -L$zlibso -L$ssl -L$xz/lib -L$bz2/lib -L$zstd/lib \\
	$libc/crt1.o "\$@" \\
	-lc -l:ld-likeos.so \$(gcc -print-libgcc-file-name)
EOF
chmod 755 "$work/bin/likeos-gcc"

mkdir -p "$work/build"
cp "$here/likeos-survey.cache" "$work/build/config.cache"
cd "$work/build"
"$work/src/configure" -C \
	--host=x86_64-unknown-likeos --build="$(gcc -dumpmachine)" \
	--prefix=/usr --disable-shared --enable-static \
	--disable-bsdtar --disable-bsdcat --disable-bsdcpio --disable-bsdunzip \
	--disable-acl --enable-xattr --disable-rpath \
	--with-zlib --with-bz2lib --with-lzma --with-zstd --with-openssl \
	--without-lz4 --without-lzo2 --without-libb2 --without-xml2 \
	--without-expat --without-mbedtls --without-nettle --without-cng \
	--with-iconv \
	CC="$work/bin/likeos-gcc" CFLAGS="-O2" >"$work/configure.log" 2>&1 || {
	tail -30 "$work/configure.log" >&2
	echo "likeos-survey.sh: configure failed" >&2
	exit 1
}

mkdir -p "$out"
cp "$work/configure.log" "$out/configure.log"
cp config.h "$out/config.h"
echo "likeos-survey.sh: results in $out (config.h, configure.log)"

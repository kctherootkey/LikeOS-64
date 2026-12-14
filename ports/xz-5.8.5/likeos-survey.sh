#!/bin/sh
# likeos-survey.sh - record what XZ Utils' configure decides for the LikeOS
# libc.  A maintenance tool, not part of the build.
#
# The port is built without running configure (see Makefile.likeos): what
# configure would decide is kept in this directory as config.h, a reviewed
# file.  This script produces it afresh, for a new xz release or after the
# libc gained or lost a function.  It runs xz's configure once, cross,
# against the LikeOS libc headers and libc.so (the compiler wrapper below
# compiles and links exactly as Makefile.likeos does), in a scratch
# directory.  What configure cannot test without running a program on
# LikeOS it takes from likeos-survey.cache (each answer is explained there).
#
# The result lands in OUTDIR (default ./survey); compare it with config.h
# in this directory and take it over by hand (config.h keeps its LikeOS
# header comment).
#
# The configuration: every filter, encoder and decoder (configure's
# default), POSIX threads, the internal SHA-256, no NLS, no sandbox (the
# Landlock and Capsicum sandboxes are interfaces of other systems), no
# symbol versioning (the library is only built static).
#
# Needs: src/ unpacked (./unpack.sh), the libc built.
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
configsub="$root/ports/xorg/toolchain/config.sub"

[ -d "$here/src" ] || { echo "likeos-survey.sh: run ./unpack.sh first" >&2; exit 1; }
[ -f "$libc/libc.so" ] || { echo "likeos-survey.sh: build the libc first" >&2; exit 1; }

work=$(mktemp -d "${TMPDIR:-/tmp}/xz-survey.XXXXXX")
trap 'rm -rf "$work"' EXIT

# A copy of the (patched) sources, with a config.sub that knows the
# x86_64-unknown-likeos triple.
cp -a "$here/src" "$work/src"
cp "$configsub" "$work/src/build-aux/config.sub"

# The compiler: the host gcc with only the LikeOS libc headers, linking a PIE
# against crt1.o, libc.so and ld-likeos.so, as Makefile.likeos does.
mkdir -p "$work/bin"
cat >"$work/bin/likeos-gcc" <<EOF
#!/bin/sh
gccinc=\$(gcc -print-file-name=include)
inc="-nostdinc -isystem $libc/include -isystem \$gccinc"
fl="-ffreestanding -mno-red-zone -fstack-protector-strong -fPIE -pthread -D__LIKEOS__ -U__linux__ -U__linux -Ulinux -U__gnu_linux__"
link=1
for a in "\$@"; do case "\$a" in -c|-E|-S|-M|-MM) link=0 ;; esac; done
[ \$link = 0 ] && exec gcc \$inc \$fl "\$@"
exec gcc \$inc \$fl -nostdlib -nostartfiles -pie \\
	-Wl,-T,$root/user/bin/user_dyn.lds -Wl,--hash-style=gnu -Wl,--build-id=none \\
	-Wl,-z,now -Wl,-dynamic-linker,/lib/ld-likeos.so \\
	-L$libc -L$rtld $libc/crt1.o "\$@" \\
	-lc -l:ld-likeos.so \$(gcc -print-libgcc-file-name)
EOF
chmod 755 "$work/bin/likeos-gcc"

mkdir -p "$work/build"
cp "$here/likeos-survey.cache" "$work/build/config.cache"
cd "$work/build"
"$work/src/configure" -C \
	--host=x86_64-unknown-likeos --build="$(gcc -dumpmachine)" \
	--prefix=/usr --disable-nls --disable-shared --enable-static \
	--enable-threads=posix --disable-sandbox --disable-symbol-versions \
	--disable-doc --disable-rpath \
	CC="$work/bin/likeos-gcc" CFLAGS="-O2" >"$work/configure.log" 2>&1 || {
	tail -30 "$work/configure.log" >&2
	echo "likeos-survey.sh: configure failed" >&2
	exit 1
}

mkdir -p "$out"
cp "$work/configure.log" "$out/configure.log"
cp config.h "$out/config.h"
echo "likeos-survey.sh: results in $out (config.h, configure.log)"

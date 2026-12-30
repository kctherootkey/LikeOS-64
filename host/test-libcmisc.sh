#!/bin/sh
# Host unit tests for parts of the C library that run unchanged on the build
# machine: the message-catalog reader (src/misc/nl_catalog.c) and glob()
# (src/string/glob.c: GLOB_TILDE, missing directories, sorting, wildcards in
# directory components, GLOB_MARK/ONLYDIR/APPEND/DOOFFS and the other
# flags) and strtof(), strtod() and strtold() (src/stdlib/strtod.c), strtol(),
# wcstol(), wcstod() and their families (src/stdlib/strtol.c,
# src/locale/wcsto.c) and the scanf family for bytes and wide characters
# (src/stdio/vfscanf.c) and wprintf() and its family (src/stdio/wprintf.c) and
# ether_ntoa() and ether_aton() (src/net/ether.c) and regexec() with
# REG_STARTEND (src/regex/regex.c), alone and in sed (user/bin/sed.c), with
# AddressSanitizer and UndefinedBehaviorSanitizer; the control-message functions of <sys/socket.h>; the C++ meaning of __THROW in
# <sys/cdefs.h> (noexcept, throw() before C++11); and the headers as
# Chromium's C++ sees them (host/libcmisc/headers.cc: NULL, the allocator
# family's __THROW, no upper-case SYS_* names, the sandbox's kernel-interface
# headers, <linux/wireless.h>, <linux/unistd.h>, <linux/random.h>, CMSG_*
# under -Wunsafe-buffer-usage).
#
# Environment:
#   TESTLIBCMISC_DIR   build directory (default $TMPDIR/likeos-test-libcmisc)
# Run it boxed (tmp/boxed.sh), from anywhere.
#
# Copyright (C) 2026 The LikeOS Project

set -e
cd "$(dirname "$0")/.."
OUT=${TESTLIBCMISC_DIR:-${TMPDIR:-/tmp}/likeos-test-libcmisc}
mkdir -p "$OUT"
CC=${HOSTCC:-cc}
CXX=${HOSTCXX:-c++}
# clang for -Wunsafe-buffer-usage: the build machine's, else Chromium's own.
CLANGXX=${HOSTCLANGXX:-$(command -v clang++ ||
	ls ports/xorg/chromium/chromium-*/third_party/llvm-build/Release+Asserts/bin/clang++ 2>/dev/null |
	head -1)}
SAN="-fsanitize=address,undefined -fno-sanitize-recover=all -g -O1"

$CC $SAN -Wall -Wextra -Werror -Wno-nonnull-compare \
	-Dcatopen=lk_catopen -Dcatgets=lk_catgets -Dcatclose=lk_catclose \
	host/libcmisc/test_catalog.c user/lib/libc/src/misc/nl_catalog.c \
	-o "$OUT/test_catalog"
TMPDIR="$OUT" "$OUT/test_catalog"

# Ethernet addresses as text.
$CC $SAN -Wall -Wextra -Werror \
	-Dether_ntoa=lk_ether_ntoa -Dether_ntoa_r=lk_ether_ntoa_r \
	-Dether_aton=lk_ether_aton -Dether_aton_r=lk_ether_aton_r \
	host/libcmisc/test_ether.c user/lib/libc/src/net/ether.c \
	-o "$OUT/test_ether"
"$OUT/test_ether"

# Searching a part of a text, and sed, which goes through a line with it.
RE="-Dregcomp=lk_regcomp -Dregexec=lk_regexec -Dregfree=lk_regfree -Dregerror=lk_regerror"
$CC $SAN $RE -c user/lib/libc/src/regex/regex.c -o "$OUT/regex.o"
$CC $SAN -Wall -Wextra -Werror host/libcmisc/test_regex.c "$OUT/regex.o" \
	-o "$OUT/test_regex"
"$OUT/test_regex"
$CC $SAN $RE user/bin/sed.c "$OUT/regex.o" -o "$OUT/sed"
sed_is() { # expected, text, arguments
	want=$1 text=$2
	shift 2
	got=$(printf '%s\n' "$text" | ASAN_OPTIONS=detect_leaks=0 "$OUT/sed" "$@")
	[ "$got" = "$want" ] || {
		echo "FAIL sed $*: \"$got\", expected \"$want\""
		exit 1
	}
}
sed_is 'bb b bb' 'a b a' 's/a/bb/g'
sed_is 'a%20b%2C%20c%25' 'a b, c%' -e 's/%/%25/g' -e 's/ /%20/g' -e 's/,/%2C/g'
sed_is 'a b X' 'a b a' 's/a/X/2'
sed_is '-a-b-' 'ab' 's/x*/-/g'
sed_is 'Xaa' 'aaa' 's/^a/X/g'
sed_is '[a][b]' 'ab' 's/\(.\)/[\1]/g'
sed_is '' 'aaa' 's/a//g'
echo "sed: passed"

# __THROW: the header alone, as C++ sees it.
for std in c++17:1 c++03:0; do
	s=${std%:*}
	want=${std#*:}
	printf '#include <sys/cdefs.h>\nvoid f(void) __THROW;\n%s\n' \
		"$([ "$want" = 1 ] && echo 'static_assert(noexcept(f()), "__THROW is noexcept");' ||
			echo 'void g(void) throw(); void f(void) throw();')" |
		$CXX -std=$s -fsyntax-only -nostdinc -isystem user/lib/libc/include \
			-x c++ - || {
		echo "FAIL __THROW under -std=$s"
		exit 1
	}
done
echo "__THROW: noexcept in C++11 and later, throw() before"

# glob(): patterns and flags.  The C library's <glob.h> alone in an include
# directory, the build machine's headers for the rest.
mkdir -p "$OUT/globinc"
cp user/lib/libc/include/glob.h "$OUT/globinc/glob.h"
$CC $SAN -Wall -Wextra -Werror -I"$OUT/globinc" \
	-Dglob=lk_glob -Dglobfree=lk_globfree \
	host/libcmisc/test_glob.c user/lib/libc/src/string/glob.c \
	-o "$OUT/test_glob"
TMPDIR="$OUT" "$OUT/test_glob"

# Numbers from text, bit for bit.
$CC $SAN -Wall -Wextra -Werror \
	-c -Dstrtof=lk_strtof -Dstrtod=lk_strtod -Dstrtold=lk_strtold \
	user/lib/libc/src/stdlib/strtod.c -o "$OUT/strtod.o"
$CC $SAN -Wall -Wextra -Werror host/libcmisc/test_strtod.c "$OUT/strtod.o" \
	-lm -o "$OUT/test_strtod"
"$OUT/test_strtod"

# Integers from text, numbers from wide text, scanf and wide printf.  rename.h gives the
# C library's functions names of their own.
RENAME="-DLIBCMISC_RENAME -include host/libcmisc/rename.h"
for src in stdlib/strtol locale/wcsto stdio/vfscanf stdio/wprintf; do
	$CC $SAN -Wall -Wextra -Werror $RENAME -c user/lib/libc/src/$src.c \
		-o "$OUT/${src##*/}.o"
done
$CC $SAN -Wall -Wextra -Werror host/libcmisc/test_strtol.c "$OUT/strtol.o" \
	"$OUT/wcsto.o" -o "$OUT/test_strtol"
"$OUT/test_strtol"
$CC $SAN -Wall -Wextra -Werror host/libcmisc/test_scanf.c "$OUT/vfscanf.o" \
	-ldl -o "$OUT/test_scanf"
"$OUT/test_scanf" "$OUT"
$CC $SAN -Wall -Wextra -Werror host/libcmisc/test_wprintf.c "$OUT/wprintf.o" \
	-o "$OUT/test_wprintf"
"$OUT/test_wprintf" "$OUT"

# CMSG_FIRSTHDR / CMSG_NXTHDR / CMSG_DATA: inline in the header, built
# against the C library's headers only.
$CC $SAN -Wall -Wextra -Werror -nostdinc -isystem user/lib/libc/include \
	host/libcmisc/test_cmsg.c -o "$OUT/test_cmsg"
"$OUT/test_cmsg"

# The headers as C++20 with clang sees them, warnings as errors.
if [ -z "$CLANGXX" ] || ! [ -x "$CLANGXX" ]; then
	echo "FAIL headers: no clang++ (set HOSTCLANGXX)"
	exit 1
fi
"$CLANGXX" -std=c++20 -fsyntax-only -Wall -Wextra -Werror \
	-Wunsafe-buffer-usage -Wcast-qual -nostdinc -isystem user/lib/libc/include \
	host/libcmisc/headers.cc
echo "headers: C++20, -Wunsafe-buffer-usage clean"
echo "PASS libcmisc"

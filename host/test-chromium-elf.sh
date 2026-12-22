#!/bin/sh
# Host test: ELF files of the Chromium port are LikeOS programs and libraries
# (host/chromium-elf/check.py: PIE, interpreter /lib/ld-likeos.so, NEEDED
# only LikeOS libraries, every strong undefined symbol exported by them,
# relocation types ld-likeos.so applies, symbol versions the needed libraries
# define, constructors reachable through the dynamic section).
#
#   host/test-chromium-elf.sh               self-test of the checker, then
#                                           every port test program that is
#                                           built (base_unittests, ...)
#   host/test-chromium-elf.sh FILE...       self-test, then FILE...
#
# The self-test links a small program with the Chromium toolchain's clang and
# lld and the LikeOS start files, C library and program layout (as
# //build/config/likeos does), and checks that it passes; then that a host
# program and a LikeOS program with an undefined symbol fail, and that a
# program linked without the LikeOS layout (no exported constructor bounds)
# still passes: its constructors are found through its dynamic section.  Run from the repository
# root; needs libc.so and ld-likeos.so built.
#
# Copyright (C) 2026 The LikeOS Project

set -u
export LC_ALL=C
ROOT=$(pwd)
CH=$ROOT/ports/xorg/chromium/chromium-159.0.8154.112
OUT=$CH/.likeos-build
CLANG=$CH/third_party/llvm-build/Release+Asserts/bin/clang
RT=$CH/third_party/llvm-build/Release+Asserts/lib/clang/24/lib/x86_64-unknown-linux-gnu
LIBC=$ROOT/user/lib/libc
RTLD=$ROOT/user/lib/rtld
LDS=$ROOT/user/bin/user_dyn.lds
CHECK="python3 $ROOT/host/chromium-elf/check.py --repo $ROOT"
WORK=${CHROMIUM_ELF_WORK:-${TMPDIR:-/tmp}/likeos-chromium-elf}

for f in "$LIBC/libc.so" "$RTLD/ld-likeos.so" "$LIBC/crt1.o" "$CLANG"; do
	if [ ! -f "$f" ]; then
		echo "chromium-elf: $f is missing"
		exit 1
	fi
done
rm -rf "$WORK"
mkdir -p "$WORK"
fail=0

cat >"$WORK/hello.c" <<'EOF'
#include <stdio.h>
#include <stdlib.h>
static int ready;
__attribute__((constructor)) static void init(void) { ready = 1; }
#ifdef UNDEFINED_SYMBOL
extern int likeos_no_such_function(void);
#endif
int main(void) {
	printf("hello %d\n", ready);
#ifdef UNDEFINED_SYMBOL
	return likeos_no_such_function();
#else
	return 0;
#endif
}
EOF

# $1 output, $2 extra compile flags, $3 "layout" (the program layout as
# the port links it), "split" (the layout with a separate read-only
# segment) or "nolayout", $4 extra link flags
link_likeos() {
	"$CLANG" --target=x86_64-unknown-linux -fPIE -O2 -D__LIKEOS__ \
		-isystem "$LIBC/include" $2 -c "$WORK/hello.c" -o "$1.o" || return 1
	lay=""
	[ "$3" = layout ] && lay="-Wl,-T,$LDS -Wl,--no-rosegment"
	[ "$3" = split ] && lay="-Wl,-T,$LDS"
	"$CLANG" --target=x86_64-unknown-linux -fuse-ld=lld -nostdlib -pie \
		$lay -Wl,--dynamic-linker=/lib/ld-likeos.so -Wl,-z,now \
		-Wl,--pack-dyn-relocs=relr $4 \
		"$LIBC/crt1.o" "$LIBC/crti.o" "$RT/clang_rt.crtbegin.o" "$1.o" \
		-L"$LIBC" -L"$RTLD" -lc -l:ld-likeos.so \
		"$RT/clang_rt.crtend.o" "$LIBC/crtn.o" -o "$1"
}

# expect pass|fail FILE [REASON]: REASON must appear in a FAIL line.
expect() {
	want=$1
	file=$2
	reason=${3:-}
	if $CHECK "$file" >"$WORK/out" 2>&1; then got=pass; else got=fail; fi
	if [ "$got" = "$want" ] && { [ -z "$reason" ] ||
	    grep "FAIL:" "$WORK/out" | grep -qF -- "$reason"; }; then
		echo "ok   self-test: $(basename "$file"): $want, as expected"
	else
		echo "FAIL self-test: $(basename "$file") should ${want}${reason:+ ($reason)} but did ${got}:"
		sed 's/^/     /' "$WORK/out"
		fail=1
	fi
}

if link_likeos "$WORK/good" "" layout ""; then
	expect pass "$WORK/good"
else
	echo "FAIL self-test: the LikeOS test program does not link"
	fail=1
fi
if link_likeos "$WORK/undef" -DUNDEFINED_SYMBOL layout \
	"-Wl,--unresolved-symbols=ignore-all"; then
	expect fail "$WORK/undef" "likeos_no_such_function"
	grep -q "undefined symbol likeos_no_such_function" "$WORK/out" || {
		echo "FAIL self-test: the undefined symbol was not named"
		fail=1
	}
else
	echo "FAIL self-test: the undefined-symbol program does not link"
	fail=1
fi
if link_likeos "$WORK/nolayout" "" nolayout ""; then
	expect pass "$WORK/nolayout"
else
	echo "FAIL self-test: the program without the layout does not link"
	fail=1
fi
if link_likeos "$WORK/split" "" split ""; then
	expect fail "$WORK/split" "share the page"
else
	echo "FAIL self-test: the program with a split layout does not link"
	fail=1
fi
# A host program must be told apart from a LikeOS one.
for host in /usr/bin/true /bin/true; do
	if [ -f "$host" ]; then
		expect fail "$host" "not /lib/ld-likeos.so"
		break
	fi
done

if [ $# -eq 0 ]; then
	for t in base_unittests partition_alloc_unittests content_shell chrome; do
		[ -f "$OUT/$t" ] && set -- "$@" "$OUT/$t"
	done
fi
if [ $# -gt 0 ]; then
	$CHECK "$@" || fail=1
fi

[ "$fail" -eq 0 ] && echo "chromium-elf: all PASS" || echo "chromium-elf: FAILED"
exit "$fail"

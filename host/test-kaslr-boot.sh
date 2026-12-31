#!/bin/sh
# The boot loader from its first line to the jump into the kernel, on a
# made-up firmware: thousands of machines with ordinary, tiny, fragmented and
# very large memory, with and without random generators, with every firmware
# call failing (host/kaslr/boot.c).
#
#   test-kaslr-boot.sh [KERNEL]
#
# KERNEL: a finished kernel file with its relocation table; without the
# argument build/kernel.elf, if it has one.  OLD (a git revision, default
# HEAD) is the loader old kernels, and "nokaslr", must be started like.
#
# Copyright (C) 2026 The LikeOS Project
set -eu
cd "$(dirname "$0")/.."
kernel=${1:-build/kernel.elf}
scale=${SCALE:-1}
# without address randomisation of its own: low addresses must be free
run="setarch -R"
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT

fail() {
	echo "FAIL: $*" >&2
	exit 1
}

# prepare FILE: no port I/O, and the kernel file comes from the test
prepare() {
	sed -e 's|__asm__ volatile ("outb %0, %1".*|(void)port; (void)val;|' \
		-e 's|__asm__ volatile ("inb %1, %0".*|(void)port; ret = 0x20;|' \
		-e 's|^static EFI_STATUS try_load_file_ext4(|static EFI_STATUS __attribute__((unused)) not_used_load(|' \
		-e "s,#include \"\(bootcommon\|kaslr\)\.h\",#include \"$PWD/boot/\\1.h\"," \
		-e "s|#include \"../kernel/|#include \"$PWD/kernel/|" \
		"$1" > "$2"
	[ "$(grep -c 'ret = 0x20\|(void)val;\|not_used_load(' "$2")" = 3 ] ||
		fail "$1 has changed, this test does not know it"
}

# build OUT LOADER TRAMPOLINE [OPTION...]
build() {
	o=$1
	loader=$2
	tramp=$3
	shift 3
	gcc -g -O2 -fshort-wchar -fno-builtin -fno-stack-protector -Wall -Wextra \
		-Wno-sign-compare -Wno-unused-variable -Wno-int-to-pointer-cast \
		-Wno-pointer-to-int-cast -Wno-unused-function \
		-Wno-unused-parameter -Wno-address-of-packed-member \
		-fsanitize=undefined -fno-sanitize=alignment \
		-fno-sanitize-recover=undefined -fcf-protection=none \
		-no-pie -fno-pie -Wl,-Ttext-segment=0x60000000 \
		-Wl,-z,noexecstack \
		-I/usr/include/efi -I/usr/include/efi/x86_64 "$@" \
		-DLOADER="\"$loader\"" -o "$o" host/kaslr/boot.c "$tramp"
}

prepare boot/bootloader.c "$out/new.c"
build "$out/new" "$out/new.c" boot/trampoline.S
if git cat-file -e "${OLD:-HEAD}:boot/kaslr.c" 2> /dev/null; then
	old=$(git log --format=%H --diff-filter=A -- boot/kaslr.c | tail -1)^
else
	old=${OLD:-HEAD}
fi
git show "$old:boot/bootloader.c" > "$out/old-loader.c"
git show "$old:boot/trampoline.S" > "$out/old-trampoline.S"
prepare "$out/old-loader.c" "$out/old.c"
build "$out/old" "$out/old.c" "$out/old-trampoline.S" -DOLD_LOADER

echo "old kernels and nokaslr: the same tables, boot_info and registers as from $old"
n=$((50 * scale))
$run "$out/old" digest 0 $n > "$out/digest.old" || { tail -3 "$out/digest.old"; exit 1; }
$run "$out/new" digest 0 $n > "$out/digest.new" || { tail -3 "$out/digest.new"; exit 1; }
cmp "$out/digest.old" "$out/digest.new" ||
	fail "$(diff "$out/digest.old" "$out/digest.new" | grep -c '^<') of $n differ"
echo "  $n starts, $(grep -c ' [13] ' "$out/digest.new") reached the kernel, all the same"

echo "a machine that could be started can still be"
n=$((50 * scale))
$run "$out/old" outcome 5000 $n > "$out/up.old"
$run "$out/old" outcome 9000 6 >> "$out/up.old"
$run "$out/new" outcome 5000 $n > "$out/up.new" || { grep FAIL "$out/up.new"; exit 1; }
$run "$out/new" outcome 9000 6 >> "$out/up.new" || { grep FAIL "$out/up.new"; exit 1; }
# only one piece of memory takes the image, and the page-table pool fits there too
for id in 5135 5193 5266; do
	$run "$out/old" outcome $id 1 >> "$out/up.old"
	$run "$out/new" outcome $id 1 >> "$out/up.new" || { grep FAIL "$out/up.new"; exit 1; }
done
paste -d' ' "$out/up.old" "$out/up.new" | awk '
	$1 != $3 { exit 1 }
	$2 && !$4 { print "machine " $1 " does not start any more"; bad = 1 }
	{ o += $2; n += $4 }
	END { print "  " NR " machines, " o " before, " n " now"; exit bad }' ||
	fail "machines were lost"

echo "with randomisation"
$run "$out/new" check 100000 $((150 * scale))
echo "every firmware call fails once"
$run "$out/new" fail 200001 $((1 * scale))
echo "how the places are spread"
$run "$out/new" even

if [ -f "$kernel" ] && readelf -lW "$kernel" 2> /dev/null | grep -q c6b0001; then
	echo "the real kernel"
	$run "$out/new" real "$kernel" 40
else
	echo "SKIP: $kernel has no relocation table"
fi
echo "test-kaslr-boot: passed"

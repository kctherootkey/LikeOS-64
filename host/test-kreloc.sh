#!/bin/sh
# The relocation table of the kernel (host/kreloc.py) and the boot loader's
# code that uses it (boot/kaslr.c): a kernel moved by the loader is, byte for
# byte, the kernel the linker makes for the new addresses.
#
#   test-kreloc.sh [BUILD-DIRECTORY]
#
# Needs the kernel's object files for the main part (build/ or the argument);
# without them a small kernel has to do.
#
# Copyright (C) 2026 The LikeOS Project
set -eu
cd "$(dirname "$0")/.."
build=${1:-build}
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT

fail() {
	echo "FAIL: $*" >&2
	exit 1
}

cflags="-g -fshort-wchar -fno-builtin -Wall -Wextra -Wno-unused-function
	-I/usr/include/efi -I/usr/include/efi/x86_64"
# shellcheck disable=SC2086
gcc -O1 $cflags -fsanitize=address,undefined -fno-sanitize-recover=undefined \
	-o "$out/reloc" host/kaslr/reloc.c
# shellcheck disable=SC2086
gcc -O2 $cflags -o "$out/fast" host/kaslr/reloc.c

echo "functions without a kernel"
"$out/reloc" pure > "$out/pure" || { cat "$out/pure"; exit 1; }
grep -v '^blake2s' "$out/pure"
python3 - "$(sed -n 's/^blake2s //p' "$out/pure")" <<'END' || fail "BLAKE2s is wrong"
import hashlib, sys
data = bytes((i * 7 + 1) & 255 for i in range(300))
key = bytes((200 - i) & 255 for i in range(32))
every = bytes(32)
for n in range(301):
    one = hashlib.blake2s(data[:n], key=key[:n % 33]).digest()
    every = hashlib.blake2s(every + one).digest()
sys.exit(every.hex() != sys.argv[1])
END

ldflags="-nostdlib -static --build-id=sha1 --orphan-handling=error
	-z max-page-size=0x1000 -z noexecstack -S"

# script FILE IMAGE PHYSMAP VMALLOC PAGEREF [FLAGS]: kernel.lds with other bases
script() {
	flags=
	[ -z "${6:-}" ] || flags="__kaslr_flags = $6;"
	sed -e "s/^KERNEL_BASE *=.*/KERNEL_BASE = $2;\\
__physmap_base = $3;\\
__vmalloc_base = $4;\\
__pageref_base = $5;\\
$flags/" \
		-e '/^ *__\(physmap\|vmalloc\|pageref\)_base *=/d' \
		-e "${6:+/^ *__kaslr_flags *=/d}" kernel.lds > "$1"
	[ "$(grep -c "^KERNEL_BASE = $2;" "$1")" = 1 ] ||
		fail "kernel.lds has changed, this test does not know it"
}

pm=0xFFFF880000000000
vm=0xFFFFC90000000000
pr=0xFFFFEA0000000000

# finish LINKED: stripped, with the table, as the kernel is on the disk
finish() {
	host/kreloc.py "$1" "$1.table"
	cp "$1" "$1.done"
	strip --remove-section='.rela*' --remove-section=.eh_frame \
		--remove-section=.orc_hints "$1.done"
	host/kreloc.py --attach "$1.done" "$1.table"
	[ -z "$(readelf -SW "$1.done" 2>&1 | grep -i 'rela\|warn')" ] ||
		fail "relocations left in the finished kernel"
	readelf -lW "$1.done" > "$out/lw" 2> "$out/lw.err"
	[ ! -s "$out/lw.err" ] || { cat "$out/lw.err"; fail "readelf complains"; }
	grep -q 'c6b0001' "$out/lw" || fail "no table in $1.done"
}

# move FILE OBJECTS-FILE FLAGS IMAGE PHYSMAP VMALLOC PAGEREF
move() {
	script "$out/lds.other" "$4" "$5" "$6" "$7" "$3"
	# shellcheck disable=SC2086,SC2046
	ld $ldflags $extra -T "$out/lds.other" -o "$out/other" $(cat "$2")
	"$out/reloc" same "$1" "$out/other" "$4" "$5" "$6" "$7"
}

echo "a small kernel with every kind of place"
kflags="-O2 -m64 -ffreestanding -fno-builtin -mno-sse -mno-red-zone
	-mcmodel=kernel -fno-pic -fno-stack-protector
	-fasynchronous-unwind-tables -Wall -Wextra"
# shellcheck disable=SC2086
gcc $kflags -c -o "$out/small.o" host/kaslr/small.c
echo "$out/small.o" > "$out/small.objs"
extra="--defsym fixed_function=0xffffffff70001000 --defsym fixed_number=0x118"
script "$out/lds" 0xFFFFFFFF80000000 $pm $vm $pr 0xff
# shellcheck disable=SC2086
ld $ldflags $extra --emit-relocs -T "$out/lds" -o "$out/small" "$out/small.o"
finish "$out/small"
"$out/reloc" time "$out/small.done" | tee "$out/counts"
head -1 "$out/counts" | grep -q '[ ]0[ ,]\|[ ]0$' &&
	fail "a kind of place does not occur in the small kernel"
for at in "80200000 FFFF880000000000 FFFFC90000000000 FFFFEA0000000000" \
	"80000000 FFFF88C040000000 FFFFC90000000000 FFFFEA0000000000" \
	"80000000 FFFF880000000000 FFFFA12340000000 FFFFFBFFC0000000" \
	"A0000000 FFFF9ABC80000000 FFFFC123C0000000 FFFFF00000000000" \
	"B8000000 FFFFCBFF40000000 FFFFD9C000000000 FFFFFB4340000000"; do
	# shellcheck disable=SC2086
	set -- $at
	move "$out/small.done" "$out/small.objs" 0xff "0xFFFFFFFF$1" "0x$2" \
		"0x$3" "0x$4"
done
"$out/reloc" damage "$out/small.done"

echo "what host/kreloc.py must refuse"
# refuse TEXT WHY [LD-OPTION...]: assembler text added to the small kernel
refuse() {
	printf '%s\n' "$1" | gcc -c -x assembler -o "$out/bad.o" -
	why=$2
	shift 2
	# shellcheck disable=SC2086
	ld $ldflags $extra "$@" --emit-relocs --noinhibit-exec -T "$out/lds" \
		-o "$out/bad" "$out/small.o" "$out/bad.o" 2> /dev/null
	rm -f "$out/bad.table"
	if host/kreloc.py "$out/bad" "$out/bad.table" 2> "$out/err"; then
		fail "accepted, but should not be: $why"
	fi
	[ ! -e "$out/bad.table" ] || fail "a table in spite of the error: $why"
	grep -q -- "$why" "$out/err" || {
		cat "$out/err"
		fail "not refused for: $why"
	}
	echo "  $(cut -c1-110 "$out/err")"
}
refuse 'mov $kernel_main, %eax' 'expected\|zero-extended'
refuse 'mov $__physmap_base, %rax; .long __physmap_base' 'needs a 64-bit place'
refuse 'mov $__vmalloc_base, %eax' 'needs a 64-bit place'
refuse 'call __pageref_base' 'needs a 64-bit place'
refuse '.word words' 'relocation type 12 '
refuse '.byte words' 'relocation type 14 '
refuse '.quad words@GOTOFF' 'relocation type 25 '
refuse '.quad words@SIZE' 'relocation type 33 '
refuse '.quad inside_abs' 'does it move or not' --defsym \
	inside_abs=0xFFFFFFFF80000100
refuse '.quad words + 0x7f000000' 'too high to move'
refuse '.quad words - 0x7f000000' 'not in the top 2 GB'
refuse '.section .orc_hints,"",@progbits
h: .long 0
.text
.quad h' 'outside of the image'

if [ ! -f "$build/memory.o" ]; then
	echo "SKIP: no kernel objects in $build"
	exit 0
fi
echo "the kernel"
extra=
host/kaslr/objects.py "$build" > "$out/kernel.objs"
script "$out/lds" 0xFFFFFFFF80000000 $pm $vm $pr
# shellcheck disable=SC2046,SC2086
ld $ldflags --emit-relocs -T "$out/lds" -o "$out/kernel" \
	$(cat "$out/kernel.objs")
finish "$out/kernel"
rm "$out/kernel"
"$out/fast" time "$out/kernel.done"
for at in "80200000 FFFF880040000000 FFFFC90000000000 FFFFEA0000000000" \
	"9A600000 FFFF9ABC80000000 FFFFC123C0000000 FFFFF00000000000" \
	"B8000000 FFFFCBFF40000000 FFFFD9C000000000 FFFFFB4340000000"; do
	# shellcheck disable=SC2086
	set -- $at
	move "$out/kernel.done" "$out/kernel.objs" "" "0xFFFFFFFF$1" "0x$2" \
		"0x$3" "0x$4"
done
"$out/reloc" damage "$out/kernel.done"
echo "test-kreloc: passed"

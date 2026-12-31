# Sourced by the tests that read the tables of the linked kernel (kimage.h).
#
#   kernel	the kernel's file: the first argument, or build/kernel.elf
#   debug	the file with its symbols
#   out		a directory for the test
#   kimage_link PROGRAM SOURCE...	compiles the test and gives it the
#					addresses of the kernel's tables
#
# Copyright (C) 2026 The LikeOS Project
kernel=${1:-build/kernel.elf}
if [ ! -f "$kernel" ]; then
	echo "SKIP: there is no $kernel"
	exit 77
fi
if [ -z "${out:-}" ]; then
	out=$(mktemp -d)
	trap 'rm -rf "$out"' EXIT
fi

debug=$kernel
if ! readelf -SW "$kernel" | grep -q ' \.symtab '; then
	id=$(readelf -n "$kernel" | sed -n 's/.*Build.ID: *//p')
	debug=${LIKEOS_SYMBOLS:-symbols}/.build-id/$(printf %s "$id" | sed 's/^../&\//').debug
	if [ -z "$id" ] || [ ! -f "$debug" ]; then
		echo "SKIP: $kernel is stripped and its symbols were not kept"
		exit 77
	fi
fi
nm -n --defined-only "$debug" > "$out/nm"

kimage_link() {
	program=$1
	shift
	defs=
	for s in kernel_text_start kernel_text_end kernel_end \
		__kallsyms_start __kallsyms_end __orc_unwind_ip_start \
		__orc_unwind_ip_end __orc_unwind_start __orc_unwind_end; do
		a=$(sed -n "s/^ffffffff\([0-9a-f]*\) . $s\$/\1/p" "$out/nm")
		defs="$defs -Wl,--defsym,$s=$((0x$a - 0x80000000 + 0x60000000))"
	done
	# shellcheck disable=SC2086
	gcc -O2 -g -Wall -Wextra -Werror -std=gnu11 -no-pie -fno-pie -I. \
		-fno-stack-protector -D__LIKEOS_KERNEL__ -o "$program" "$@" $defs
}

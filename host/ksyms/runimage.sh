# Sourced by the tests that run a small kernel (runimage.h).
#
#   out		a directory for the test
#   runimage DIR FLAGS SOURCE...	compiles the sources with the flags
#	of the kernel and FLAGS, links them by the kernel's linker script and
#	link step for an address below 2 GB, and leaves DIR/kernel.  Objects
#	that are in DIR already are linked too.
#
# Copyright (C) 2026 The LikeOS Project
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
kernel_flags=$(sed -n '/^KERNEL_CFLAGS = /,/-Werror=misleading/p' Makefile |
	sed 's/.*KERNEL_CFLAGS = .*//; s/\\$//')
sed 's/^KERNEL_BASE .*/KERNEL_BASE = 0x20000000;/
	/^__kaslr_flags/d
	s/^ *\*(.comment)$/& *(__patchable_function_entries)/' \
	kernel.lds > "$out/lds"

runimage() {
	dir=$1
	extra=$2
	shift 2
	mkdir -p "$dir"
	for f; do
		# shellcheck disable=SC2086
		gcc $kernel_flags -Werror $extra -I. -D__LIKEOS__ \
			-D__LIKEOS_KERNEL__ -D__LIKEOS_KERNEL_IMAGE__ -c "$f" \
			-o "$dir/$(basename "$f" .c).o"
	done
	LIKEOS_SYMBOLS=$out/symbols NO_STRIP=1 LDFLAGS="-nostdlib -static \
		--build-id=sha1 --orphan-handling=error -z noexecstack \
		-z max-page-size=4096" \
		host/link-kernel.sh "$dir/kernel" "$out/lds" "$dir"/*.o
}

# The kernel's string formatter by itself, taken out of console.c.
kformat_source() {
	echo '#include <kernel/io/console.h>'
	echo '#include <kernel/io/pointer.h>'
	echo '#define SIZE_MAX ((size_t)-1)'
	echo 'static void console_putchar_unlocked(char c) { (void)c; }'
	echo '#define va_start(ap, last) __builtin_va_start(ap, last)'
	echo '#define va_arg(ap, type) __builtin_va_arg(ap, type)'
	echo '#define va_end(ap) __builtin_va_end(ap)'
	awk -f host/fsimg/kfmt.awk kernel/io/console.c
}

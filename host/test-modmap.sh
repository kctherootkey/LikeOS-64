#!/bin/sh
# Host test for the question "which module does this address belong to"
# (kernel/ke/modmap.c, with the region table of kernel/mm/regions.c and its
# lock, kernel/mm/rwsem.c): see host/crash/modmap.c.  Takes a number for other
# random numbers.  Run from the repository root.
#
# Copyright (C) 2026 The LikeOS Project

set -e
TMP=${TMPDIR:-/tmp}/likeos-modmap-test.$$
trap 'rm -rf "$TMP"' EXIT
mkdir -p "$TMP"

# (an address the sanitizer leaves alone)
MAP=0x200000000000
CFLAGS="-std=gnu11 -Wall -Werror -O1 -g -ffreestanding -fno-stack-protector
	-fno-pie -mno-red-zone -fno-strict-aliasing -D__LIKEOS_KERNEL__
	-D__LIKEOS_KERNEL_IMAGE__ -I.
	-DPHYSMAP=${MAP}ULL -Wno-array-bounds
	-fsanitize=address,undefined -fno-sanitize-recover=all
	-fno-sanitize=alignment"
OBJS=
for src in ${MODMAP:-kernel/ke/modmap.c} kernel/mm/regions.c \
	kernel/mm/rwsem.c host/crash/world.c host/crash/modmap.c; do
	o="$TMP/$(echo "$src" | tr / _)"
	gcc $CFLAGS -S -o "$o.s" "$src"
	# What only the kernel may do.
	sed -i -E \
		-e 's/^([ \t]*)(cli|sti|hlt|stac|clac)[ \t]*$/\1nop/' \
		-e 's/^([ \t]*)pushfq?[ \t]*(;|$)/\1pushq test_flags(%rip)\2/' \
		-e 's/%cr3/test_cr3(%rip)/' "$o.s"
	gcc -c -o "$o.o" "$o.s"
	OBJS="$OBJS $o.o"
done
gcc -no-pie -pthread -fsanitize=address,undefined \
	-Wl,--wrap=mm_read_trylock \
	-Wl,--defsym,__physmap_base=$MAP \
	-Wl,--defsym,__vmalloc_base=0xFFFFC90000000000 -o "$TMP/test" $OBJS
"$TMP/test" "$@"

#!/bin/sh
# The kernel's kprintf formats, %p and its relatives included.  Needs a
# kernel for the symbols: build/kernel.elf, or the file given as argument.
#
# Copyright (C) 2026 The LikeOS Project
set -e
cd "$(dirname "$0")/.."
. host/ksyms/runimage.sh
. host/ksyms/kimage.sh

kformat_source > "$out/kfmt.c"
{
	echo '#include <kernel/dev/rand/random.h>'
	sed -n '/^static inline uint64_t sip_rotl/,/^uint64_t siphash_2_4/p' \
		kernel/dev/rand/random.c | sed '$d'
	sed -n '/^uint64_t siphash_2_4/,/^}/p' kernel/dev/rand/random.c
} > "$out/siphash.c"
# the test says whether it is an interrupt
cat > "$out/context.h" <<'END'
extern unsigned long long interrupted;
#define preempt_word() (interrupted << 32)
END
for f in "$out/kfmt.c" "$out/siphash.c" kernel/io/pointer.c \
	kernel/ke/kallsyms.c; do
	gcc -c -O2 -g -Wall -Wextra -Werror -ffreestanding -fno-pie \
		-fno-stack-protector -I. -D__LIKEOS_KERNEL__ \
		-include "$out/context.h" \
		-o "$out/$(basename "$f" .c).o" "$f"
done
kimage_link "$out/kprintf" host/kprintf/kprintf.c "$out"/*.o
"$out/kprintf" "$kernel"

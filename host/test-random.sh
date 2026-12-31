#!/bin/sh
# Host test for the kernel's random numbers (kernel/dev/rand/random.c): how
# they are seeded with and without the processor's instructions, and with
# ones that are broken.  The processor is played by host/aslr/random.c.  Run
# from the repository root.
#
# Copyright (C) 2026 The LikeOS Project

set -e
TMP=${TMPDIR:-/tmp}/likeos-random-test.$$
trap 'rm -rf "$TMP"' EXIT
mkdir -p "$TMP/kernel/dev/rand"
# The test's own processor in place of the real one.
cat > "$TMP/kernel/dev/rand/hwrand.h" <<'END'
#ifndef _KERNEL_HWRAND_H_
#define _KERNEL_HWRAND_H_
#include <kernel/uapi/types.h>
enum hw_random { HW_RDSEED, HW_RDRAND };
bool hw_random_present(enum hw_random which);
bool hw_random_try(enum hw_random which, uint64_t *v);
uint64_t hw_jitter_sample(void);
#endif
END
{
	echo '#include "kernel/dev/rand/random.c"'
	echo 'int random_entropy_bits(void);'
	echo 'int random_entropy_bits(void) { return g_pool.entropy_bits; }'
} > "$TMP/random.c"
# Interrupts cannot be turned off here; everything else is the kernel's code.
cc -std=gnu11 -Wall -Wextra -Werror -O1 -g -ffreestanding -fno-stack-protector \
	-fno-pie \
	-D__LIKEOS_KERNEL__ -I"$TMP" -I. -Ikernel/hal/acpica/include \
	-fsanitize=address,undefined -fno-sanitize-recover=all \
	-S -o "$TMP/random.s" "$TMP/random.c"
sed -i -E 's/^\t(cli|sti)[ \t]*$/\tnop/' "$TMP/random.s"
cc -c -o "$TMP/random.o" "$TMP/random.s"
cc -std=gnu11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined \
	-fno-sanitize-recover=all -no-pie -I"$TMP" -I. -o "$TMP/test" \
	host/aslr/random.c "$TMP/random.o"
# The real instructions, if this machine has them.
cc -std=gnu11 -Wall -Wextra -Werror -O2 -g -DREAL_PROCESSOR -I. \
	-o "$TMP/real" host/aslr/random.c
timeout 120 "$TMP/test"
timeout 60 "$TMP/real"

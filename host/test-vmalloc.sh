#!/bin/sh
# Host test for the kernel's vmalloc area and its stacks (kernel/mm/vmalloc.c):
# the kernel's own code against a model of the page tables, of every page and
# of two translation buffers, with failing allocations, and with threads.  See
# host/vmalloc/test.c.  SCALE multiplies the length.  Run from the repository
# root.
#
# Copyright (C) 2026 The LikeOS Project
set -eu
cd "$(dirname "$0")/.."
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT

mkdir -p "$out/kernel/mm"
# The bases of the regions are the test's.
sed -E 's/^(#define )(PHYS_MAP|VMALLOC|PAGEREF)(_BASE ).*/extern uint64_t test_\2;\n\1\2\3test_\2/' \
	kernel/mm/memory.h > "$out/kernel/mm/memory.h"
[ "$(grep -c '^#define .*_BASE test_' "$out/kernel/mm/memory.h")" = 3 ] || {
	echo "FAIL: memory.h has other regions" >&2
	exit 1
}
{
	echo '#include <kernel/uapi/types.h>'
	echo 'uint64_t test_rdmsr(uint32_t msr);'
	# The real preemptible(): the counters are at the GS base, the flags
	# are the test's.
	echo '#include <kernel/ke/orc_hint.h>'
	echo 'uint64_t test_flags(void);'
	echo '#define arch_save_flags() test_flags()'
	echo '#define __LIKEOS_KERNEL_IMAGE__'
	echo '#include <kernel/ke/preempt.h>'
	echo '#undef __LIKEOS_KERNEL_IMAGE__'
	sed -e 's/^static inline uint64_t rdmsr(/static inline __attribute__((unused)) uint64_t rdmsr_here(/' \
		-e 's/\([^_a-z]\)rdmsr(\([^"]\)/\1test_rdmsr(\2/g' kernel/mm/vmalloc.c
	cat host/vmalloc/inside.c
} > "$out/vmalloc.c"
[ "$(grep -c 'test_rdmsr(MSR' "$out/vmalloc.c")" = 4 ] || {
	echo "FAIL: vmalloc.c has changed, this test does not know it" >&2
	exit 1
}
gcc -std=gnu11 -Wall -Wextra -Werror -O2 -g -ffreestanding -fno-stack-protector \
	-fno-pie -mno-red-zone -fno-strict-aliasing -mno-sse -mgeneral-regs-only \
	-fcf-protection=none -D__LIKEOS_KERNEL__ -I"$out" -I. \
	-Ikernel/hal/acpica/include -S -o "$out/vmalloc.s" "$out/vmalloc.c"
# interrupts do not exist here
sed -i -E 's/^([ \t]*)(cli|sti)[ \t]*$/\1nop/' "$out/vmalloc.s"
gcc -c -o "$out/vmalloc.o" "$out/vmalloc.s"
gcc -std=gnu11 -Wall -Wextra -Werror -O2 -g -fno-pie -no-pie -pthread \
	-Wl,-z,noexecstack -o "$out/test" host/vmalloc/test.c "$out/vmalloc.o"
if [ -n "${KEEP:-}" ]; then
	cp "$out/test" "$KEEP/"
	exit
fi
"$out/test" "${SCALE:-1}"
echo "test-vmalloc: passed"

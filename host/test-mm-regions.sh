#!/bin/sh
# Host test for a process's mappings: mmap, munmap, mprotect, mremap, brk,
# madvise, page faults, fork and exec, all of it the kernel's own code
# (kernel/mm, kernel/ke/elf_loader.c) on page tables in host memory, compared
# step by step with a model that only knows pages.  The memory, the files and
# the processor are played by host/aslr/mm.c.  Run from the repository root.
#
# Copyright (C) 2026 The LikeOS Project

set -e
TMP=${TMPDIR:-/tmp}/likeos-mm-regions-test.$$
trap 'rm -rf "$TMP"' EXIT
mkdir -p "$TMP/kernel/mm"

# Physical addresses are host addresses here.
sed -E 's/^(#define PHYS_MAP_BASE ).*/\10x0ULL/' kernel/mm/memory.h \
	> "$TMP/kernel/mm/memory.h"
grep -q '^#define PHYS_MAP_BASE 0x0ULL' "$TMP/kernel/mm/memory.h"

# The page allocator and the kernel heap are the test's: their definitions get
# another name, the calls stay.
cp kernel/mm/memory.c "$TMP/memory.c"
for f in mm_alloc_page_do mm_free_physical_page mm_free_physical_pages_batch \
	mm_put_pages_batch mm_get_page mm_put_page mm_get_page_refcount \
	mm_get_usable_pages mm_get_avail_pages mm_allocate_physical_page \
	kalloc kfree krealloc kcalloc; do
	sed -i -E "s/^((static )?[a-z_0-9]+ \*?)$f\(([^;]*)\$/__attribute__((unused)) \1orig_$f(\3/" \
		"$TMP/memory.c"
	grep -q "orig_$f(" "$TMP/memory.c" || {
		echo "test-mm-regions: no $f() in kernel/mm/memory.c" >&2
		exit 1
	}
done
sed -i '1i #include <kernel/uapi/types.h>\nuint64_t mm_alloc_page_do(void *caller);' \
	"$TMP/memory.c"
cat >> "$TMP/memory.c" <<'END'
void test_mm_start(uint64_t kernel_pml4, uint64_t pool, uint64_t pages);
void test_mm_start(uint64_t kernel_pml4, uint64_t pool, uint64_t pages)
{
	g_kernel_pml4_phys = kernel_pml4;
	pt_pool_phys_start = pool;
	pt_pool_next = pt_pool_size = 0;
	pt_pool_initialized = true;
	g_direct_map_limit = ~0ULL;
	mm_state.memory_start = pool;
	mm_state.memory_end = pool + pages * PAGE_SIZE;
}
END
# The one function of the scheduler that is needed.
{
	echo '#include <kernel/mm/regions.h>'
	echo '#include <kernel/mm/memory.h>'
	echo '#include <kernel/fs/vfs.h>'
	sed -n '/^mmap_region_t \*task_register_lazy_region(/,/^}/p' \
		kernel/ke/sched.c
} > "$TMP/lazy.c"
grep -q mm_region_insert "$TMP/lazy.c"

CFLAGS="-std=gnu11 -Wall -Werror -O1 -g -ffreestanding -fno-stack-protector
	-fno-pie -mno-red-zone -fno-strict-aliasing -D__LIKEOS_KERNEL__
	-I$TMP -I. -Ikernel/hal/acpica/include
	-fsanitize=address,undefined -fno-sanitize-recover=all
	-fno-sanitize=alignment"
OBJS=
for src in "$TMP/memory.c" "$TMP/lazy.c" kernel/mm/regions.c kernel/mm/mmap.c \
	kernel/mm/mprotect.c kernel/mm/mremap.c kernel/mm/madvise.c \
	kernel/ke/elf_loader.c; do
	o="$TMP/$(basename "$src" .c)"
	cc $CFLAGS -S -o "$o.s" "$src"
	# What only the kernel may do.
	sed -i -E \
		-e 's/^([ \t]*)(cli|sti|hlt|stac|clac)[ \t]*$/\1nop/' \
		-e 's/^([ \t]*)invlpg[ \t].*/\1nop/' \
		-e 's/%cr3/test_cr3(%rip)/' "$o.s"
	if grep -nE '%gs|%cr3|^[ \t]*(cli|sti|hlt)' \
		"$o.s"; then
		echo "test-mm-regions: $src has instructions this cannot run" >&2
		exit 1
	fi
	cc -c -o "$o.o" "$o.s"
	OBJS="$OBJS $o.o"
done
cc $CFLAGS -c -o "$TMP/test.o" host/aslr/mm.c
# (What the calls under test never reach stays unresolved.)
cc -no-pie -fsanitize=address,undefined \
	-Wl,--unresolved-symbols=ignore-all -o "$TMP/test" "$TMP/test.o" $OBJS
timeout ${LIMIT:-300} "$TMP/test" "$@"

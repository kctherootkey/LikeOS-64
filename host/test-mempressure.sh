#!/bin/sh
# Host test: files far bigger than the machine's memory go through the page
# cache, and nothing in the kernel may run out of memory over it.
#
# Compiles the real page allocator (cut out of kernel/mm/memory.c), slab.c,
# vmscan.c and pagecache.c against a simulated machine and streams files
# through the cache as unpacking big archives does.  Run from the repository
# root, inside tmp/boxed.sh (the largest machine needs about 1.5 GB).
#
#   host/test-mempressure.sh [GB...]   machines of these sizes (default: 1, 2, 4,
#                                      16, 64 and 512 GB), at the same time
#
# Copyright (C) 2026 The LikeOS Project

set -e
cd "$(dirname "$0")/.."
TMP=${TMPDIR:-/tmp}/likeos-mempressure.$$
trap '[ -n "$KEEP" ] || rm -rf "$TMP"' EXIT
mkdir -p "$TMP/kernel/mm"
# the direct map starts where the test's own memory does
sed -e 's/^#define PHYS_MAP_BASE .*/extern uint64_t test_map_base;\n#define PHYS_MAP_BASE test_map_base/' \
	-e 's/^#define PAGEREF_BASE .*/extern uint64_t test_pageref_base;\n#define PAGEREF_BASE test_pageref_base/' \
	kernel/mm/memory.h > "$TMP/kernel/mm/memory.h"
# the page allocator, whole
{
	echo '#include <kernel/mm/memory.h>'
	echo '#include <kernel/mm/vmscan.h>'
	echo '#include <kernel/io/console.h>'
	echo '#include <kernel/fs/pagecache.h>'
	echo 'typedef struct heap_block heap_block_t;'
	awk '/^static struct \{$/ { b = ""; on = 1 }
	     on { b = b $0 "\n" }
	     /^\}/ && on { on = 0; if (/mm_state/) printf "%s", b }' \
		kernel/mm/memory.c
	grep '^#define PAGE_REFS ' kernel/mm/memory.c
	echo '#define PAGE_OWNER_SET(pg, ra) do { } while (0)'
	echo 'static inline uint64_t page_to_index(uint64_t phys_addr);'
	echo 'static bool is_page_allocated(uint64_t page);'
	echo 'static spinlock_t mm_phys_lock = SPINLOCK_INIT("mm_phys");'
	sed -n '/^static uint64_t g_alloc_hint/,/^\/\* The kernel still runs on/{/^\/\* The kernel still/!p}' kernel/mm/memory.c
	sed -n '/^\/\* The allocator proper/,/^\/\/ VIRTUAL MEMORY MANAGER IMPL/p' kernel/mm/memory.c
	sed -n '/^\/\/ Get page index from physical address/,/^}/p; /^void mm_get_page(/,/^}/p; /^void mm_put_page(/,/^}/p; /^uint16_t mm_get_page_refcount(/,/^}/p' kernel/mm/memory.c
	cat host/mempressure/machine.c
} > "$TMP/alloc.c"
CF="-std=gnu11 -Wall -Wextra -Wno-unused-function -Wno-sign-compare -O2 -g
	-fno-strict-aliasing -fno-builtin -DDEBUG=0 -Wno-discarded-qualifiers
	-Wno-incompatible-pointer-types -include host/mempressure/prelude.h
	-I$TMP -I."
for f in "$TMP/alloc.c" kernel/mm/slab.c kernel/fs/pagecache.c \
	host/mempressure/test.c; do
	cc $CF -c "$f" -o "$TMP/$(basename "$f" .c).o" &
	pids="$pids $!"
done
for p in $pids; do wait "$p"; done
cc -o "$TMP/test" "$TMP"/*.o
rc=0
pids=
for m in ${*:-1 2 4 16 64 512}; do
	timeout 300 "$TMP/test" "$m" > "$TMP/out.$m" 2>&1 &
	pids="$pids $!:$m"
done
for p in $pids; do
	wait "${p%%:*}" || rc=1
	cat "$TMP/out.${p##*:}"
done
[ $rc = 0 ] && echo "test-mempressure: passed" || echo "test-mempressure: FAILED"
exit $rc

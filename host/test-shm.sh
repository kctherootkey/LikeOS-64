#!/bin/sh
# Host test for the shared memory object table (kernel/mm/shm.c) and the
# sealed-size check of ftruncate (kernel/fs/devfs.c): a descriptor slot that
# held a sealed memfd must come back clean for whoever gets it next.  The
# kernel's own functions are cut out and compiled on the host.  Run from the
# repository root.
#
# Copyright (C) 2026 The LikeOS Project

set -e
TMP=${TMPDIR:-/tmp}/likeos-shm-test.$$
trap 'rm -rf "$TMP"' EXIT
mkdir -p "$TMP"
{
	sed -n '/^#define SHM_MAX_OBJECTS/,/^} shm_object_t;/p' kernel/mm/shm.h
	grep -E '^#define F_SEAL_' kernel/uapi/anonfd.h
} > "$TMP/defs.h"
# The table: from its declaration to the end of shm_fault_page().
sed -n '/^static shm_object_t \*g_shm_chunks/,/^int shm_enumerate/p' \
	kernel/mm/shm.c | sed '$d' > "$TMP/table.inc"
sed -n '/^static int devfs_shm_status/,/^}$/p' kernel/fs/devfs.c \
	> "$TMP/truncate.inc"
awk '/^static int devfs_truncate\(.*\)$/ { on = 1 } on { print } on && /^}/ { exit }' \
	kernel/fs/devfs.c >> "$TMP/truncate.inc"
awk '/^long devfs_shm_rw\(.*\)$/ { on = 1 } on { print } on && /^}/ { exit }' \
	kernel/fs/devfs.c >> "$TMP/truncate.inc"
grep -q '^int shm_set_size' "$TMP/table.inc" &&
	grep -q '^long devfs_shm_rw' "$TMP/truncate.inc" &&
	grep -q 'F_SEAL_GROW' "$TMP/truncate.inc" || {
	echo "test-shm: could not cut the functions out of the kernel sources" >&2
	exit 1
}
cc -std=gnu11 -Wall -Wextra -O1 -g -fsanitize=address,undefined \
	-fno-sanitize-recover=all -I"$TMP" -o "$TMP/test" host/test-shm.c
"$TMP/test"

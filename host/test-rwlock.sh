#!/bin/sh
# The libc's read-write lock on the build machine: without waiters it must not
# enter the kernel, and with them nobody may be left asleep.
#
#   host/test-rwlock.sh
#
# Environment:
#   SYNC_C   the source to test instead of the libc's own
# Run it boxed (tmp/boxed.sh); it takes about a minute.
#
# Copyright (C) 2026 The LikeOS Project

set -eu
cd "$(dirname "$0")/.."
OUT=$(mktemp -d "${TMPDIR:-/tmp}/likeos-rwlock.XXXXXX")
trap 'rm -rf "$OUT"' EXIT
D=user/lib/libc/src/pthread
SRC=${SYNC_C:-$D/pthread_sync.c}
# The libc's names get a prefix, so that they do not meet the machine's own.
for y in "" -DYIELD; do
	cat > "$OUT/unit.c" <<EOF
#ifdef YIELD /* let another thread in around every atomic operation */
void test_yield(void);
#define __sync_val_compare_and_swap(p, o, n) ({ test_yield(); \\
	__typeof__(*(p)) r_ = (__sync_val_compare_and_swap)(p, o, n); \\
	test_yield(); r_; })
#endif
#include "$PWD/$SRC"
EOF
	${CC:-cc} -O2 -g -w -ffreestanding -fno-builtin -fno-stack-protector -nostdinc \
		-isystem user/lib/libc/include -I"$D" $y \
		-D__LIKEOS__ -c "$OUT/unit.c" -o "$OUT/raw.o"
	objcopy --prefix-symbols=lk_ "$OUT/raw.o" "$OUT/sync.o"
	${CC:-cc} -O2 -g -Wall -Wextra -Werror -pthread -o "$OUT/t$y" \
		host/rwlock/test_rwlock.c "$OUT/sync.o"
	"$OUT/t$y"
done

#!/bin/sh
# Host test for malloc interposition in the C library (user/lib/libc): a
# program defining the allocator functions runs, under the loader built for
# the build host, against the built libc.so and checks that the library's own
# allocations (strdup, asprintf, stdio streams, getline) all go to the
# program's allocator, also for a library opened with dlopen() (which is then
# closed and unloaded, with its exit handler), and that __libc_malloc and
# friends still reach the library's.  Needs user/lib/libc/libc.so (make CRASH_VERBOSE=1
# userland-libc).  Run from the repository root.
#
# Copyright (C) 2026 The LikeOS Project

set -e
ulimit -v 2000000
export LC_ALL=C
TMP=${TMPDIR:-/tmp}/likeos-mallocinterpose-test.$$
trap 'rm -rf "$TMP"' EXIT
mkdir -p "$TMP/rtld"
R=user/lib/rtld
T=$TMP
LIBC=user/lib/libc/libc.so
run() { timeout 120 nice -n 19 "$@"; }

if [ ! -f $LIBC ]; then
	echo "$LIBC not built (make CRASH_VERBOSE=1 userland-libc)"
	exit 1
fi
# The library's own calls to the allocator must be preemptible (PLT).
for f in malloc free calloc realloc; do
	if ! readelf -rW $LIBC | grep -q "JUMP_SLOT.* $f + 0"; then
		echo "libc.so binds its own calls to $f directly"
		exit 1
	fi
done

# ---- the loader, for the host (as in host/test-rtld.sh) ----
cp $R/rtld.c $R/rtld_stack_chk.c $R/rtld.lds $T/rtld/
sed -e 's/^#define __NR_mprotect .*/#define __NR_mprotect 10/' \
    -e 's/^#define __NR_gettid .*/#define __NR_gettid 186/' \
    -e 's/^#define __NR_futex .*/#define __NR_futex 202/' \
    -e 's/^#define __NR_arch_prctl .*/#define __NR_arch_prctl 158/' \
    -e 's/^#define __NR_getcwd .*/#define __NR_getcwd 79/' \
    -e 's/^#define __NR_readlink .*/#define __NR_readlink 89/' \
    -e 's/^#define __NR_fstat .*/#define __NR_fstat 5/' \
    -e 's/^#define __NR_rt_sigprocmask .*/#define __NR_rt_sigprocmask 14/' \
    $R/rtld_syscall.h > $T/rtld/rtld_syscall.h
sed -e 's/movq    \$318, %rax/movq    $158, %rax/' $R/rtld_entry.S \
    > $T/rtld/rtld_entry.S
RCF="-Wall -Wextra -Werror -O2 -fPIC -fno-builtin -fstack-protector-strong \
 -nostdlib -nostdinc -ffreestanding -mno-red-zone -mcmodel=small \
 -fvisibility=hidden -DRTLD_LIB_BASE=0x200000000000ULL"
(cd $T/rtld &&
 run cc $RCF -c -o rtld.o rtld.c &&
 run cc $RCF -c -o rtld_stack_chk.o rtld_stack_chk.c &&
 run cc -c -o rtld_entry.o rtld_entry.S &&
 run ld -shared -nostdlib -T rtld.lds -Bsymbolic --no-undefined -z now \
	--hash-style=gnu -o ../ld-likeos.so rtld.o rtld_entry.o rtld_stack_chk.o)

# ---- the program ----
mkdir -p $T/lib
cp $LIBC $T/lib/libc.so
run cc -O1 -Wall -Werror -fno-stack-protector -ffreestanding -fno-builtin \
	-fno-asynchronous-unwind-tables -fPIC -shared -nostdlib \
	-Wl,--no-as-needed -Wl,-soname,libplugin.so \
	-o $T/lib/libplugin.so host/mallocinterpose/plugin.c \
	-L$T/lib -l:libc.so
run cc -O1 -Wall -Werror -fno-stack-protector -ffreestanding -fno-builtin \
	-fno-asynchronous-unwind-tables -Ihost/rtld -fPIE -pie -nostdlib \
	-Wl,--no-as-needed -Wl,--export-dynamic \
	-Wl,--dynamic-linker=$T/ld-likeos.so \
	-Wl,--enable-new-dtags,-rpath,'$ORIGIN/lib' \
	-o $T/t_interpose host/rtld/start.S host/mallocinterpose/t_interpose.c \
	-L$T/lib -l:libc.so -L$T -l:ld-likeos.so

if (cd $T && run taskset -c 0 $T/t_interpose); then
	echo "malloc interposition host tests: all passed"
else
	echo "FAILED: t_interpose"
	exit 1
fi

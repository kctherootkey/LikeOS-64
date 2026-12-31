#!/bin/sh
# Crash reports, made by the finished kernel: its file is loaded at random
# addresses in an ordinary program and crashed in every way there is, its
# reports are checked, and host/symbolize.py has to find in them what
# addr2line says of the true addresses.  See host/crash/cpu.c.
#
#   test-crash-report.sh [KERNEL]		(default build/kernel.elf)
#
# About a minute.  SEED chooses other random numbers, KEEP=DIR leaves the logs
# there.  Programs with debug files are taken from build/ext4_staging.
#
# Copyright (C) 2026 The LikeOS Project
set -eu
cd "$(dirname "$0")/.."
. host/ksyms/kimage.sh

CF="-g -O1 -Wall -Wextra -Werror -std=gnu11 -fno-pie -fcf-protection=none"
gcc $CF -pthread -c -o "$out/cpu.o" host/crash/cpu.c
gcc $CF -fno-builtin -fno-strict-aliasing -D__LIKEOS_KERNEL__ -I. -Wno-array-bounds \
	-c -o "$out/world.o" host/crash/world.c
gcc $CF -fshort-wchar -fno-builtin -Wno-unused-function -I/usr/include/efi \
	-I/usr/include/efi/x86_64 -c -o "$out/loader.o" host/crash/loader.c
gcc -no-pie -pthread -Wl,--defsym,__physmap_base=0x100000000000 \
	-o "$out/crash" "$out/cpu.o" "$out/world.o" "$out/loader.o"
# PUSHF and POPF do not trap: the program puts something there that does.
objdump -d --no-show-raw-insn "$kernel" |
	sed -n 's/^ *\([0-9a-f]*\):	\(pushf\|popf\)q* *$/\1/p' > "$out/patches"
[ -s "$out/patches" ] || { echo "FAIL: no PUSHF in $kernel"; exit 1; }
python3 -I host/crash/check.py "$PWD" "$kernel" "$debug" "$out" \
	"${SEED:-1}" "${KEEP:-}"

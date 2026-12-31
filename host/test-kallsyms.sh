#!/bin/sh
# The symbol table inside the linked kernel against what nm says about it.
# Needs a kernel: build/kernel.elf, or the file given as argument.
#
# Copyright (C) 2026 The LikeOS Project
set -e
cd "$(dirname "$0")/.."
. host/ksyms/kimage.sh
if [ "$debug" = "$kernel" ]; then
	host/kallsyms.py --check "$kernel"
fi
kimage_link "$out/syms" host/ksyms/syms.c kernel/ke/kallsyms.c
"$out/syms" "$kernel" "$out/nm"

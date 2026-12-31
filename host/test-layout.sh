#!/bin/sh
# Host test for the layout of a program's address space
# (kernel/mm/layout.h): millions of random draws with every kind of stack
# limit and every setting, checked for order, distance, alignment and for how
# much of each address really varies.  Run from the repository root.
#
# Copyright (C) 2026 The LikeOS Project

set -e
TMP=${TMPDIR:-/tmp}/likeos-layout-test.$$
trap 'rm -rf "$TMP"' EXIT
mkdir -p "$TMP"
cc -std=gnu11 -Wall -Wextra -Werror -O2 -g -fsanitize=address,undefined \
	-fno-sanitize-recover=all -I. -o "$TMP/test" host/aslr/layout.c
timeout 300 "$TMP/test"

#!/bin/sh
# The request for the highest clock (kernel/hal/cpu_pstate.c) on made-up
# processors of every generation.  An MSR that the processor does not have
# ends the test, as it would end the kernel.
#
#   host/test-cpu-pstate.sh       from the repository root, a few seconds
#
# Copyright (C) 2026 The LikeOS Project

set -eu
T=$(mktemp -d "${TMPDIR:-/tmp}/likeos-pstate.XXXXXX")
trap 'rm -rf "$T"' EXIT
gcc -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined \
	-fno-sanitize-recover=all -I. -o "$T/t" host/cpu-pstate/test_cpu_pstate.c
"$T/t"

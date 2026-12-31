#!/bin/sh
# Host test for the timers of timer_create() (kernel/ke/posix_timers.c): the
# kernel's own file, on a clock and with a signal queue that the test owns.
# With --mutants also: does the test find planted mistakes?  Run from the
# repository root.
#
# Copyright (C) 2026 The LikeOS Project

set -e
TMP=${TMPDIR:-/tmp}/likeos-ptimer-test.$$
trap 'rm -rf "$TMP"' EXIT
mkdir -p "$TMP"

build() { # source, program
	grep -v '^#include' "$1" > "$TMP/timers.inc"
	cc -std=gnu11 -Wall -Wextra -O1 -g -fsanitize=address,undefined \
		-fno-sanitize-recover=all -I"$TMP" -o "$2" \
		host/test-posix-timers.c
}

build kernel/ke/posix_timers.c "$TMP/test"
timeout 100 "$TMP/test"

[ "$1" = --mutants ] || exit 0
n=0 missed=0
while IFS='|' read -r from to; do
	n=$((n + 1))
	FROM=$from TO=$to python3 - "$TMP/mutant.c" <<-'P'
	import os, sys
	s = open('kernel/ke/posix_timers.c').read()
	f = os.environ['FROM']
	assert f in s, f
	open(sys.argv[1], 'w').write(s.replace(f, os.environ['TO'], 1))
	P
	build "$TMP/mutant.c" "$TMP/mutant"
	if timeout 100 "$TMP/mutant" > /dev/null 2>&1; then
		echo "NOT FOUND: '$from' -> '$to'"
		missed=1
	fi
done <<'M'
/ pt->interval + 1;|/ pt->interval;
missed = forward_locked(pt, now) - 1;|missed = forward_locked(pt, now);
if (pt->id == id && pt->tgid == tgid)|if (pt->id == id)
pt->deleted = true;|;
	pt->overrun_last = 0;|;
	pt->generation++;|;
	if (hrtimer_cancel(&pt->timer))|if (!hrtimer_cancel(&pt->timer))
	if (r == -ESRCH)|if (0)
	if (at < earliest)|if (0)
	pt->queued = false;|;
pt->overrun = add_time(pt->overrun,|(void)add_time(pt->overrun,
at -= (int64_t)timer_realtime_offset_ns(now);|(void)now;
pt->kind == PT_THREAD && pt->clock_tid != (int)cur->id|0
if (n >= PROCESS_MAX)|if (0)
M
echo "$n planted mistakes"
exit $missed

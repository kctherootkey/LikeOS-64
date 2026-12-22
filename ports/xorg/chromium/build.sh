#!/bin/sh
# Build Chromium for LikeOS.
#
# Chromium does not go through ../build.sh: it brings its own pinned
# toolchain (clang/lld, Rust with rust-src, gn and node are all inside the
# official source tarball), its own build system (gn + ninja) and builds its
# C++ runtime (libc++, libc++abi, libunwind) and Rust std from source.  What
# this script adds is the LikeOS configuration (args.gn) and a build that
# cannot take the machine down with it.
#
# The compile runs in a transient systemd user service,
# likeos-chromium-build.service, with:
#   - MemoryMax (default 6000M, about 60% of a 10 GB host), no swap, and
#     OOMPolicy=continue, so a translation unit that blows the cap kills
#     only that compiler process and ninja reports it;
#   - idle I/O priority, nice 15 and a CPU quota (default 8 of the cores),
#     so the desktop stays responsive for the hours the build takes;
#   - few compile jobs (default 3) and one link at a time
#     (concurrent_links=1): heavy Blink and V8 units take 1.5-2 GB each,
#     lld's chrome link 2-4 GB;
#   - one grit run at a time with two worker processes (grit_pool_depth,
#     grit_max_workers): grit forks one worker per CPU otherwise, up to 16,
#     and on the largest .grd files each grows to about 1 GB.
# The low-memory watchdog (tmp/lowmem-watchdog.sh) knows the unit's name.
# Nothing else heavy (agent builds, tests) may run while it builds.
#
# Usage:
#   ./build.sh gen                      write args.gn and run gn gen
#   ./build.sh [target ...]             build (default: chrome), in the background
#   ./build.sh --wait [target ...]      the same, but stay until the build has
#                                        ended and exit with ninja's status
#                                        (the Makefile's ports-chromium uses
#                                        this); interrupting it stops the build
#   ./build.sh status                   show the unit state and the log tail
#   ./build.sh stop                     stop a running build
# Environment:
#   LIKEOS_CHROMIUM_JOBS (3), LIKEOS_CHROMIUM_MEM (6000M),
#   LIKEOS_CHROMIUM_CPU (800%)
#
# Result: .logs/chromium-build.log ends with one line
#   "RESULT: ok <targets>", "RESULT: FAILED (<code>) <targets>" or, after
#   ./build.sh stop, "RESULT: stopped <targets>".
# After a successful build, .stamps/<target> exists for every named target
# (chrome, content_shell, ...; not for single files such as obj/.../x.o),
# with the time the build STARTED: a file changed while ninja was running is
# newer than the stamp, so the Makefile builds again.  .stamps/ is beside the
# tree, outside build/, so `make clean' keeps it together with the build;
# `make distclean' removes both.
#
# Copyright (C) 2026 The LikeOS Project

set -u

here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../../.." && pwd)
version=$(awk '$2 == "chromium" { print $3 }' "$here/packages.list")
src="$here/chromium-$version"
out="$src/.likeos-build"
logs="$here/.logs"
stamps="$here/.stamps"
log="$logs/chromium-build.log"
unit=likeos-chromium-build
SYSROOT="${LIKEOS_SYSROOT:-$root/build/xorg-sysroot}"

jobs=${LIKEOS_CHROMIUM_JOBS:-3}
mem=${LIKEOS_CHROMIUM_MEM:-6000M}
cpu=${LIKEOS_CHROMIUM_CPU:-800%}
# ninja -k: failures tolerated before it stops; 0 (the default) keeps going
# and builds everything that does not depend on a failed step, so one
# unattended run reports every broken file instead of only the first.
keep=${LIKEOS_CHROMIUM_KEEP_GOING:-0}

[ -d "$src" ] || {
	echo "chromium: no source tree; run ./fetch.sh and ./unpack.sh" >&2
	exit 1
}
mkdir -p "$logs"

PATH="$src/third_party/llvm-build/Release+Asserts/bin:$src/buildtools/linux64:$src/third_party/node/linux/node-linux-x64/bin:$PATH"
export PATH

write_args() {
	mkdir -p "$out"
	cat >"$out/args.gn" <<EOF
# Written by ports/xorg/chromium/build.sh; edit there, not here.
target_os = "linux"
target_cpu = "x64"
is_likeos = true
likeos_root = "$root"
likeos_sysroot = "$SYSROOT"

is_debug = false
is_component_build = false
symbol_level = 0
blink_symbol_level = 0
v8_symbol_level = 0
dcheck_always_on = false
treat_warnings_as_errors = true
concurrent_links = 1
grit_pool_depth = 1
grit_max_workers = 2

use_gtk = true
use_glib = true
use_gio = true
use_dbus = true
use_ozone = true
ozone_platform = "x11"
ozone_platform_x11 = true
ozone_platform_wayland = false
use_xkbcommon = true
use_qt5 = false
use_qt6 = false

proprietary_codecs = true
ffmpeg_branding = "Chrome"
use_vaapi = true
use_pulseaudio = false
use_alsa = false
use_cups = false
use_kerberos = false
enable_widevine = false

# No PipeWire on LikeOS: WebRTC captures the X11 screen directly, and the
# Chrome Remote Desktop host (which needs it) is not built.
rtc_use_pipewire = false
enable_remoting = false

# No libudev on LikeOS (devices come from devd, /dev/devevents and sysfs).
# Without it the gamepad, USB/HID/serial device, camera/audio hot-plug and
# removable storage monitors are not built.
use_udev = false

use_partition_alloc_as_malloc = true
# No memory protection keys (pkey_* system calls) on LikeOS.
enable_pkeys = false
v8_enable_sandbox = true
use_thin_lto = false
is_official_build = false
is_cfi = false
use_cfi_icall = false

use_custom_libcxx = true
use_sysroot = true
enable_rust = true

# Google API keys are not part of this build.
google_api_key = ""
google_default_client_id = ""
google_default_client_secret = ""
EOF
}

# One writer at a time in $out: gn gen rewrites the ninja files that a running
# ninja reads, and two gn gens at once leave a half-written mix.  Both take
# this lock (gen without waiting, the build unit waiting up to 10 minutes for
# a gen to finish).
lock="$logs/tree.lock"

case "${1:-}" in
gen)
	if systemctl --user is-active --quiet "$unit"; then
		echo "chromium: a build is running ($unit); gen would rewrite its ninja files" >&2
		exit 1
	fi
	write_args
	cd "$src" || exit 1
	flock -n -E 75 "$lock" gn gen "$out"
	rc=$?
	[ "$rc" = 75 ] && echo "chromium: another gen holds $lock" >&2
	exit "$rc"
	;;
status)
	systemctl --user status "$unit" --no-pager 2>/dev/null | head -5
	[ -f "$log" ] && tail -5 "$log"
	exit 0
	;;
stop)
	exec systemctl --user stop "$unit"
	;;
esac

wait=0
if [ "${1:-}" = "--wait" ]; then
	wait=1
	shift
fi
targets=${*:-chrome}
[ -f "$out/build.ninja" ] || {
	echo "chromium: not configured; run ./build.sh gen first" >&2
	exit 1
}
if systemctl --user is-active --quiet "$unit"; then
	echo "chromium: a build is already running ($unit)" >&2
	exit 1
fi
systemctl --user reset-failed "$unit" 2>/dev/null
mkdir -p "$stamps"

echo "chromium: building '$targets' with $jobs job(s), MemoryMax $mem, CPUQuota $cpu" >&2
echo "chromium: log $log" >&2

# The unit's script.  Its exit status is ninja's, which systemd-run --wait
# passes on.  The start time is taken before ninja runs and given to the
# stamps on success (see the header).
script='start=$(mktemp "$5/.start.XXXXXX") || exit 1
	trap '"'"'rm -f "$start"; echo "RESULT: stopped $3" >>"$2"; exit 143'"'"' TERM INT HUP
	echo "=== $(date "+%F %T") ninja -j$1 -k $4 $3" >>"$2"
	ninja -C .likeos-build -j"$1" -k "$4" $3 >>"$2" 2>&1
	rc=$?
	if [ "$rc" = 0 ]; then
		for t in $3; do
			case "$t" in
			*/*) ;;
			*) touch -r "$start" "$5/$t" ;;
			esac
		done
		echo "RESULT: ok $3" >>"$2"
	else
		echo "RESULT: FAILED ($rc) $3" >>"$2"
	fi
	rm -f "$start"
	exit "$rc"'

run() {
	systemd-run --user --unit="$unit" --collect --quiet "$@" \
		--working-directory="$src" \
		-p MemoryMax="$mem" -p MemorySwapMax=0 -p OOMPolicy=continue \
		-p CPUQuota="$cpu" -p IOSchedulingClass=idle -p Nice=15 \
		-E PATH="$PATH" \
		-- flock -w 600 "$lock" sh -c "$script" chromium-build \
		"$jobs" "$log" "$targets" "$keep" "$stamps"
}

[ "$wait" = 1 ] || { run; exit; }

# --wait: systemd-run stays until the unit has ended and exits with its
# status.  An interrupt (Ctrl-C in make) stops the build rather than leaving
# it running unseen; ninja resumes where it stopped on the next run.
trap 'systemctl --user stop "$unit" 2>/dev/null; exit 130' INT TERM HUP
echo "chromium: waiting for the build (follow it with: tail -f $log)" >&2
run --wait
rc=$?
trap - INT TERM HUP
if [ "$rc" = 0 ]; then
	echo "chromium: build of '$targets' finished" >&2
else
	echo "chromium: build of '$targets' FAILED ($rc); the end of the log:" >&2
	tail -n 30 "$log" >&2
fi
exit "$rc"

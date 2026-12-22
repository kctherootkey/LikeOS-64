#!/bin/sh
# Host test: the Rust libc crate for the LikeOS Rust target
# (ports/xorg/chromium/rust/x86_64-unknown-linux-likeos.json) against the
# LikeOS C headers and libc.so.  host/rustconf/gen.py builds a C probe with
# likeos-cc and a Rust probe with the bundled Rust toolchain over the same
# items (every constant, type, struct, function and macro function the crate
# offers that has a C counterpart; the ones std and the vendored crates use
# must all match) and compares them.  Both copies of the crate (the vendored
# one and the one in the toolchain's rust-src) must be identical, and so must
# the target spec and the copy GN uses.  Run from the repository root; needs
# libc.so and ld-likeos.so built.
#
# Copyright (C) 2026 The LikeOS Project

set -e
export LC_ALL=C
CH=ports/xorg/chromium/chromium-159.0.8154.112
A=$CH/third_party/rust/chromium_crates_io/vendor/libc-v0_2
B=$CH/third_party/rust-toolchain/lib/rustlib/src/rust/library/vendor/libc-0.2.191
WORK=${RUSTCONF_WORK:-${TMPDIR:-/tmp}/likeos-rustconf}

for f in user/lib/libc/libc.so user/lib/rtld/ld-likeos.so user/lib/libc/crt1.o; do
	if [ ! -f "$f" ]; then
		echo "rustconf: $f is not built"
		exit 1
	fi
done
if ! diff -r "$A/src" "$B/src" >/dev/null || ! cmp -s "$A/build.rs" "$B/build.rs"; then
	echo "FAIL rustconf: the two libc crate copies differ"
	diff -rq "$A/src" "$B/src" || true
	exit 1
fi
if ! cmp -s ports/xorg/chromium/rust/x86_64-unknown-linux-likeos.json \
	"$CH/build/rust/likeos/x86_64-unknown-linux-likeos.json"; then
	echo "FAIL rustconf: the target spec and the copy in the Chromium tree differ"
	exit 1
fi
mkdir -p "$WORK"
exec timeout 1800 nice -n 19 python3 host/rustconf/gen.py --repo . --work "$WORK" "$@"

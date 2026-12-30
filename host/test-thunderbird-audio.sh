#!/bin/sh
# Host test for Thunderbird's sound on LikeOS: cubeb with cubeb_likeos.c from
# the Thunderbird tree and the real libaudio, natively, against a fake audio
# service.  Runs once under ASan and UBSan and once under TSan; see
# host/thunderbird-audio/test_thunderbird_audio.c for what is tested.
#
#   host/test-thunderbird-audio.sh     (from the top of the tree)
#
# THUNDERBIRD_SRC=dir/ names another Thunderbird tree.
#
# Copyright (C) 2026 The LikeOS Project

set -e
TB=${THUNDERBIRD_SRC:-$(ls -d ports/xorg/packages/thunderbird-*/ 2>/dev/null |
	head -1)}
CUBEB=${TB}media/libcubeb
LA=user/lib/libaudio
HERE=host/thunderbird-audio
if [ ! -f "$CUBEB/src/cubeb_likeos.c" ]; then
	echo "test-thunderbird-audio: no patched Thunderbird tree in ports/xorg/packages" >&2
	exit 1
fi
TMP=$(mktemp -d "${TMPDIR:-/tmp}/likeos-tb-audio.XXXXXX")
trap 'rm -rf "$TMP"' EXIT
CC=${CC:-cc}
CXX=${CXX:-c++}

build() { # name, sanitizer flags
	d=$TMP/$1
	mkdir "$d"
	flags="-g -O1 -fno-omit-frame-pointer -DUSE_LIKEOS -DCUBEB_GECKO_BUILD
		-I$HERE/stubs -I$CUBEB/include -I$CUBEB/src -I$LA/include
		-I$LA/src $2"
	# The files under test, warnings being errors.
	for f in "$CUBEB/src/cubeb_likeos.c" "$HERE/fake_audiod.c" \
		"$HERE/test_thunderbird_audio.c"; do
		$CC -std=gnu17 -Wall -Wextra -Werror $flags -c "$f" \
			-o "$d/$(basename "$f" .c).o"
	done
	for f in stream control event capture; do
		$CC -std=gnu11 $flags -c "$LA/src/$f.c" -o "$d/$f.o"
	done
	# The test brings its own lai_connect(), for a socket of its own.
	$CC -std=gnu11 $flags -Dlai_connect=lai_connect_path \
		-c "$LA/src/common.c" -o "$d/common.o"
	$CC -std=gnu17 $flags -c "$CUBEB/src/cubeb.c" -o "$d/cubeb.o"
	for f in cubeb_log cubeb_mixer cubeb_utils; do
		$CXX -std=gnu++17 $flags -c "$CUBEB/src/$f.cpp" -o "$d/$f.o"
	done
	$CXX $2 -o "$d/test" "$d"/*.o -lpthread -lm
}

build asan "-fsanitize=address,undefined -fno-sanitize-recover=undefined"
build tsan "-fsanitize=thread"

# TSan needs its addresses free; random ones can be in its way.
fixed=
setarch -R true 2>/dev/null && fixed="setarch -R"

# Mostly waiting for sound to play, so the parts run side by side.
pids=
for san in asan tsan; do
	for part in 1 2; do
		(
			TSAN_OPTIONS=halt_on_error=1 timeout 120 $fixed \
				"$TMP/$san/test" "$TMP/$san$part" $part \
				>"$TMP/$san$part.log" 2>&1 ||
				echo "exit status $?" >>"$TMP/$san$part.failed"
		) &
		pids="$pids $!"
	done
done
wait $pids
bad=0
for san in asan tsan; do
	for part in 1 2; do
		echo "== $san, part $part"
		cat "$TMP/$san$part.log"
		if [ -f "$TMP/$san$part.failed" ]; then
			cat "$TMP/$san$part.failed"
			bad=1
		fi
	done
done
exit $bad

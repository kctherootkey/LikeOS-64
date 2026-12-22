#!/bin/sh
# Host test for the engine of Chromium's LikeOS audio backend
# (media/audio/likeos/likeos_audio_core.c in the Chromium tree): the engine
# and the real libaudio, natively, against a fake audiod over socketpairs.
# See host/chromium-audio/test_chromium_audio.c for the scenarios.
#
#   host/test-chromium-audio.sh [-v]     (from the top of the tree)
#
# Copyright (C) 2026 The LikeOS Project

set -e
CR=ports/xorg/chromium/chromium-159.0.8154.112
LA=user/lib/libaudio
CORE=$CR/media/audio/likeos/likeos_audio_core.c
if [ ! -f "$CORE" ]; then
	echo "test-chromium-audio: $CORE not found (Chromium tree unpacked?)" >&2
	exit 1
fi
TMP=${TMPDIR:-/tmp}/likeos-chromium-audio-test.$$
trap 'rm -rf "$TMP"' EXIT
mkdir -p "$TMP"

CC=${CC:-cc}
$CC -std=gnu11 -g -O1 -Wall -Wextra -Werror -fno-omit-frame-pointer \
	-fsanitize=address,undefined -fno-sanitize-recover=undefined \
	-I "$LA/include" -I "$LA/src" -I "$CR" \
	-o "$TMP/test" host/chromium-audio/test_chromium_audio.c "$CORE" \
	$LA/src/common.c $LA/src/stream.c $LA/src/control.c \
	$LA/src/event.c $LA/src/capture.c -lpthread -lm
timeout 300 "$TMP/test" "$@"

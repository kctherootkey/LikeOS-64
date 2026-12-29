#!/bin/sh
# The processor's share the taskbar shows (user/bin/shell/panel.c), on the
# build host.  Needs GTK 3's development files.
#
# Copyright (C) 2026 The LikeOS Project

set -eu
cd "$(dirname "$0")/.."
if ! pkg-config --exists gtk+-3.0; then
	echo "SKIP  no GTK 3 to compile with here"
	exit 0
fi
work=$(mktemp -d /tmp/panel-load-test.XXXXXX)
trap 'rm -rf "$work"' EXIT
# The memory still available is a field only LikeOS's sysinfo() has.
sed 's/si\.available ? si\.available : si\.freeram/si.freeram/' \
	user/bin/shell/panel.c >"$work/panel.c"
# shellcheck disable=SC2046
${CC:-cc} -Wall -Wextra -Werror -g -fsanitize=address,undefined \
	-Iuser/bin/shell $(pkg-config --cflags gtk+-3.0) \
	-o "$work/test" host/panel/test-panel-load.c "$work/panel.c" \
	$(pkg-config --libs gtk+-3.0) -lm
ASAN_OPTIONS=detect_leaks=0 "$work/test"

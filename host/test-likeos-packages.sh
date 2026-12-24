#!/bin/sh
# Host tests of the LikeOS Package Installer and the LikeOS Application
# Manager (user/bin/shell/likeos-packages), built for this machine with
# AddressSanitizer and UndefinedBehaviorSanitizer:
#
#   text   what the windows say: sizes, dates, plans, errors
#   mock   the queue of requests, with the made-up service
#   window the windows, with the made-up service: a package list that comes
#          late or not at all, requests that fail at once
#   real   the connections and the installer's window, with likepkgd
#          (user/sbin/likepkgd) on a tree of its own
#   mime   what a package file is taken for, with the image's MIME database
#
#   host/test-likeos-packages.sh       from the repository root
#
# The programs themselves can be tried in the build directory it leaves with
# PK_KEEP=1: likeos-package-installer --mock fast.
#
# Needs meson, the development files of GTK 3, broadwayd (libgtk-3-bin), what
# host/test-likepkg.sh needs, and python3-gi.  Takes about a minute.
#
# Copyright (C) 2026 The LikeOS Project

set -e
if [ -z "$PK_BOXED" ]; then
	export PK_BOXED=1
	if systemd-run --user --scope -q true >/dev/null 2>&1; then
		exec systemd-run --user --scope -q --collect \
			-p MemoryMax=1200M -p MemorySwapMax=0 -- nice -n 15 \
			timeout -k 10 300 sh "$0" "$@"
	fi
	exec nice -n 15 timeout -k 10 300 sh "$0" "$@"
fi

mkdir -p tmp
T=$(mktemp -d "$PWD/tmp/likeos-packages-test.XXXXXX")
if [ -n "$PK_KEEP" ]; then echo "in $T"; else trap 'rm -rf "$T"' EXIT; fi
export PYTHONDONTWRITEBYTECODE=1 LC_ALL=C.UTF-8
src=user/bin/shell/likeos-packages

# ---- text, mock ----
meson setup "$T/build" $src -Dtests=true -Dbuildtype=debugoptimized \
	-Db_sanitize=address,undefined -Db_lundef=false >"$T/log" 2>&1 &&
	ninja -j3 -C "$T/build" >>"$T/log" 2>&1 || { tail -40 "$T/log"; exit 1; }
# Leaks: GLib keeps what it needs once.
ASAN_OPTIONS=detect_leaks=0 meson test -C "$T/build" --print-errorlogs |
	grep -E "OK|FAIL|ERROR|TIMEOUT|assert|Sanitizer" || true
ASAN_OPTIONS=detect_leaks=0 meson test -C "$T/build" >/dev/null 2>&1 ||
	{ echo "likeos-packages: FAILED"; exit 1; }

# ---- window ----
for t in installer manager; do
	if ASAN_OPTIONS=detect_leaks=0 python3 host/likeos-packages/display.py \
			"$T/build/tests/test-$t" >"$T/log" 2>&1; then
		echo "$t: $(grep -c '^ok' "$T/log") windows OK"
	else
		tail -40 "$T/log"
		echo "likeos-packages: FAILED"
		exit 1
	fi
done

# ---- real ----
if ! gcc -E -include curl/curl.h -x c /dev/null >/dev/null 2>&1; then
	HOST_CURL_INC=-I$(echo "$PWD"/ports/curl-*/include)
	HOST_CURL_LIB=-l:libcurl.so.4
	export HOST_CURL_INC HOST_CURL_LIB
fi
for d in bin/likepkg sbin/likepkgd; do
	make -s -j3 -C user/$d host HOST_OUT="$T/likepkg" HOST_CFLAGS="-O1 -g \
		-fsanitize=address,undefined -fno-sanitize-recover=undefined \
		-DLP_TEST_HOOKS -DLPC_TEST"
done
mkdir "$T/work" "$T/sock"
LIKEPKG_BIN=$T/likepkg/likepkg LIKEPKG_DAEMON=$T/likepkg/likepkgd \
LIKEPKG_WORK=$T/work LIKEPKG_SOCKETS=$T/sock \
PK_TEST_REAL=$T/build/tests/test-real \
PK_TEST_INSTALLER=$T/build/tests/test-installer \
ASAN_OPTIONS=detect_leaks=1 \
	python3 host/likeos-packages/real.py

# ---- mime ----
mkdir -p "$T/share/mime/packages" "$T/files" "$T/home"
for f in ports/xorg/gtk3/shared-mime-info-*/data/freedesktop.org.xml.in \
	build/xorg-sysroot/usr/share/mime/packages/freedesktop.org.xml \
	/usr/share/mime/packages/freedesktop.org.xml; do
	[ -f "$f" ] && break
done
cp "$f" "$T/share/mime/packages/freedesktop.org.xml"
cp $src/data/likeos-package.xml "$T/share/mime/packages/"
export XDG_DATA_DIRS="$T/share" XDG_DATA_HOME="$T/home"
PKGSYSTEM_ENABLE_FSYNC=0 update-mime-database "$T/share/mime"
python3 host/likeos-packages/mime.py "$T/files"
echo "likeos-packages: all passed"

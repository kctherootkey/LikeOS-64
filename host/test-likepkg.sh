#!/bin/sh
# Host tests of the package engine (user/lib/liblikepkg), the command likepkg
# (user/bin/likepkg), the package service (user/sbin/likepkgd) and its client
# library, built for this machine with AddressSanitizer and
# UndefinedBehaviorSanitizer and run on trees of their own:
#
#   unit       versions, constraints, JSON, protocol, paths below a root
#   fuzz       spoiled archives, packages, manifests, lists, journals
#   scenarios  dependencies, updates, configuration files, shortcuts, ...
#   hostile    packages that must be refused
#   model      random packages and operations against a simple model
#   crash      the process ends at every step of an installation, update,
#              removal and rollback; recovery gives the old or new system
#   again      recovery itself is ended, too
#   error      every step fails with "no space" or an I/O error
#   edited     a file is edited or added between the crash and recovery
#   late       the same at every step while the operation goes on
#   https      downloads from good, bad and slow servers
#   service    likepkgd: requests, passwords, limits, hostile callers; the
#              client library; the command as an ordinary user has it
#
#   host/test-likepkg.sh [NAME...]     these only; from the repository root
#   LIKEPKG_TEST_ALL=1                 every combination; takes hours
#   LIKEPKG_TEST_SEED=N                other random numbers
#   LIKEPKG_TEST_KEEP=1                leave the trees in tmp/ (and the
#                                      log of likepkgd in them)
#   LIKEPKG_BOXED=1                    the caller limits memory and time
#
# Runs in a memory box of its own when systemd-run works, four parts at a
# time, and takes about five minutes.  Needs gcc, python3 with "cryptography",
# the headers of SQLite, OpenSSL and zlib, and libcurl.so.4, whose headers
# are taken from ports/ when there are no others.
#
# Copyright (C) 2026 The LikeOS Project

set -e
if [ -z "$LIKEPKG_BOXED" ]; then
	export LIKEPKG_BOXED=1
	limit=600
	[ -z "$LIKEPKG_TEST_ALL" ] || limit=36000
	if systemd-run --user --scope -q true >/dev/null 2>&1; then
		exec systemd-run --user --scope -q --collect \
			-p MemoryMax=2000M -p MemorySwapMax=0 -- nice -n 15 \
			timeout -k 10 $limit sh "$0" "$@"
	fi
	exec nice -n 15 timeout -k 10 $limit sh "$0" "$@"
fi

mkdir -p tmp
T=$(mktemp -d "$PWD/tmp/likepkg-test.XXXXXX")
[ -n "$LIKEPKG_TEST_KEEP" ] || trap 'rm -rf "$T"' EXIT
export PYTHONDONTWRITEBYTECODE=1 LC_ALL=C.UTF-8
unset SOURCE_DATE_EPOCH
seed=${LIKEPKG_TEST_SEED:-1}
names=${*:-unit fuzz scenarios hostile model crash again error edited late https service}
if ! gcc -E -include curl/curl.h -x c /dev/null >/dev/null 2>&1; then
	HOST_CURL_INC=-I$(echo "$PWD"/ports/curl-*/include)
	HOST_CURL_LIB=-l:libcurl.so.4
	export HOST_CURL_INC HOST_CURL_LIB
fi

# ---- build ----
# asan: everything that runs once.  ubsan: what forks thousands of times or
# runs below fakeroot.
UB="-O1 -g -fsanitize=undefined -fno-sanitize-recover=undefined"
UB="$UB -DLP_TEST_HOOKS -DLPC_TEST"
AS="$UB -fsanitize=address -fno-omit-frame-pointer"
build() { # build DIR CFLAGS PROGRAM...
	out=$T/$1; flags=$2; shift 2
	for d in bin/likepkg sbin/likepkgd; do
		make -s -j4 -C user/$d host HOST_OUT="$out" \
			HOST_CFLAGS="$flags"
	done
	for p in "$@"; do
		more=
		[ $p != fuzz ] || more=user/sbin/likepkgd/request.c
		gcc -Wall -Wextra -Werror -std=gnu11 -D_GNU_SOURCE $flags \
			-Iuser/lib/liblikepkg/include -Iuser/lib/liblikepkg/src \
			-Iuser/lib/liblikepkg/client/include \
			-Iuser/sbin/likepkgd -o "$out/$p" "host/likepkg/$p.c" \
			$more "$out/liblikepkg.a" "$out/liblikepkg-client.a" \
			$(make -s -C user/lib/liblikepkg host-libs)
	done
}
build asan "$AS" unit fuzz client
build ubsan "$UB" crash
export LIKEPKG_BIN=$T/asan/likepkg LIKEPKG_PLAIN=$T/ubsan/likepkg
export LIKEPKG_CRASH=$T/ubsan/crash LIKEPKG_WORK=$T/work
export LIKEPKG_DAEMON=$T/asan/likepkgd LIKEPKG_CLIENT=$T/asan/client
export LIKEPKG_SOCKETS=$T/sock
export ASAN_OPTIONS=detect_leaks=1 UBSAN_OPTIONS=print_stacktrace=1
mkdir "$T/work" "$T/log" "$T/root" "$T/sock"

# ---- the parts, one a line ----
list() {
	py="python3 host/likepkg"
	for n in $names; do
		case $n in
		unit) echo "$T/asan/unit $T/root" ;;
		fuzz)
			for t in zip pkg json manifest sums sign proto \
				 version journal request; do
				cp -r "$T/seeds/root" "$T/fuzz-$t"
				runs=20000
				[ $t != journal ] || runs=6000
				echo "$T/asan/fuzz $t $T/fuzz-$t $seed $runs" \
					"$T/seeds/$t"/*
			done ;;
		scenarios|hostile|service)
			for i in 1 2 3; do echo "$py/$n.py $i/3"; done ;;
		https) echo "$py/$n.py" ;;
		model)
			for i in 0 1 2 3; do
				echo "$py/model.py $((seed * 1000 + i * 8)) 8"
			done ;;
		crash|again|error|edited|late)
			for i in 1 2 3 4; do echo "$py/crash.py $n $i/4"; done ;;
		*) echo "false no test named $n" ;;
		esac
	done
}
python3 host/likepkg/seeds.py "$T/seeds"
list | awk -v log_="$T/log" '{ printf "%s/%03d %s\n", log_, NR, $0 }' \
	>"$T/parts"
# Each part writes its own log; what it says is shown when it is done.
cat >"$T/part.sh" <<'PART'
log=$1; shift
if "$@" >"$log" 2>&1; then cat "$log"; exit 0; fi
echo "FAILED: $*"; tail -60 "$log"; echo "$*" >>"$log.failed"
PART
xargs -P 4 -L 1 sh "$T/part.sh" <"$T/parts"
if ls "$T"/log/*.failed >/dev/null 2>&1; then
	echo "likepkg: FAILED"
	cat "$T"/log/*.failed
	exit 1
fi
echo "likepkg: all $(wc -l <"$T/parts") parts passed"

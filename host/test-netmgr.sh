#!/bin/sh
# Host tests of the network manager: netmgrd's pure parts (the DHCP client
# against a scripted server plus 200k mutated/garbage packets, the
# supplicant reply/event parsers with 100k fuzz rounds, the saved-network
# files in a scratch directory, the primary-connection/DNS policy, the
# passphrase -> PMK derivation, the protocol helpers, the request parser
# and authorization), the daemon's flows against a scripted kernel and
# supplicant (boot with and without the cable, the cable pulled, link
# table overruns, failed connection attempts -- what the desktop is told)
# and libnetmgr (the API against a fake daemon, events split across
# writes, protocol violations, record parser fuzz), with AddressSanitizer
# and UndefinedBehaviorSanitizer.
#
#   host/test-netmgr.sh [all|daemon|flow|lib]
# ("daemon" includes "flow".)
# Run from the repository root, through tmp/boxed.sh.
#
# Copyright (C) 2026 The LikeOS Project

set -e
cd "$(dirname "$0")/.."
what=${1:-all}
TMP=${TMPDIR:-/tmp}/likeos-test-netmgr.$$
trap 'rm -rf "$TMP"' EXIT
mkdir -p "$TMP/daemon" "$TMP/lib"

daemon() {
	make -s -C user/sbin/netmgrd/tests run OUT="$TMP/daemon"
}

flow() {
	make -s -C user/sbin/netmgrd/tests run-flow OUT="$TMP/daemon"
}

lib() {
	make -s -C user/lib/libnetmgr host-test HOST_TEST_DIR="$TMP/lib"
}

case "$what" in
daemon) daemon ;;
flow) flow ;;
lib) lib ;;
all)
	daemon
	lib
	;;
*)
	echo "usage: $0 [all|daemon|flow|lib]" >&2
	exit 2
	;;
esac

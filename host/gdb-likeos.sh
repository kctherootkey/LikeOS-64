#!/bin/sh
# gdb on the build host for a program that runs on LikeOS, through gdbserver.
#
#   on LikeOS:	gdbserver :2345 /usr/bin/taskbar	(or --attach :2345 PID)
#   here:	host/gdb-likeos.sh taskbar ADDRESS:2345
#
#   gdb-likeos.sh [PROGRAM [HOST:PORT]] [-- GDB-ARGUMENT...]
#
# PROGRAM is a path on LikeOS or a name; it is taken from the staging tree of
# the image (build/ext4_staging, or the directory LIKEOS_TREE names).  With
# HOST:PORT gdb connects at once.  "kernel" is the kernel, to look at only:
#
#	host/gdb-likeos.sh kernel
#	(gdb) list *(ext4_read+0x54)
#	(gdb) info line *0xffffffff80a01234
#
# The kernel lies at another address at every start.  With the crash log
# behind it, or with the number from its line "Kernel Offset:", the addresses
# of that start can be used as they are in the log:
#
#	host/gdb-likeos.sh kernel crash.log
#	(gdb) x/8i 0xffffffff9aa01234 - 16
#
# (for whole crash logs there is host/symbolize.py).
#
# What it sets: the programs and libraries come from the tree and not over the
# network, and their debug information from symbols/ by build ID, so it is
# that of the very link on the image or none at all.  Addresses that are
# different at every start need nothing here: gdb asks the program where it
# is.  "set osabi" is what makes a stock gdb read the loader's list of
# libraries, which has the usual layout.
#
# GDB names another gdb, LIKEOS_SYMBOLS another store than symbols/,
# LIKEOS_KERNEL another kernel than build/kernel.elf.
#
# Copyright (C) 2026 The LikeOS Project

set -eu
root=$(cd "$(dirname "$0")/.." && pwd)
tree=${LIKEOS_TREE:-$root/build/ext4_staging}
symbols=${LIKEOS_SYMBOLS:-$root/symbols}
GDB=${GDB:-gdb}

die() {
	echo "gdb-likeos.sh: $*" >&2
	exit 1
}

program= remote=
while [ $# -gt 0 ]; do
	case $1 in
	--)
		shift
		break
		;;
	-h | --help)
		sed -n '2,/^# Copyright/s/^# \{0,1\}//p' "$0"
		exit 0
		;;
	-*) die "gdb's own arguments go behind --" ;;
	esac
	if [ -z "$program" ]; then
		program=$1
	elif [ -z "$remote" ]; then
		remote=$1
	else
		die "more than a program and an address (--help shows how)"
	fi
	shift
done
[ -d "$tree" ] || die "no staging tree $tree: build the image first"

file=
case $program in
'') ;;
kernel) file=${LIKEOS_KERNEL:-$root/build/kernel.elf} ;;
/*) file=$tree$program ;;
*)
	for d in bin sbin usr/bin usr/sbin usr/local/bin usr/libexec; do
		[ -f "$tree/$d/$program" ] || continue
		file=$tree/$d/$program
		break
	done
	;;
esac
[ -z "$program" ] || [ -f "$file" ] || die "no program $program in $tree"
[ -d "$symbols/.build-id" ] ||
	echo "gdb-likeos.sh: $symbols is empty: no function names" >&2

build_id() {
	LC_ALL=C readelf -nW "$1" 2>/dev/null |
		sed -n 's/.*Build ID: *\([0-9a-f]*\)$/\1/p' | head -n 1
}

# The kernel of a log, moved to where it was.  Its code is read from the file
# itself, its symbols and lines come from the file with the debug information.
if [ "$program" = kernel ] && [ -n "$remote" ]; then
	offset=$remote id=
	if [ -f "$remote" ]; then
		offset=$(sed -n 's/.*Kernel Offset: \(0x[0-9a-f]*\).*/\1/p' \
			"$remote" | tail -n 1)
		id=$(sed -n 's/.*Build ID: *\([0-9a-f]\{40\}\).*/\1/p' \
			"$remote" | tail -n 1)
		[ -n "$offset" ] || die "no line \"Kernel Offset:\" in $remote"
		[ -n "$id" ] ||
			echo "gdb-likeos.sh: no build ID in $remote: this may be another kernel" >&2
	fi
	case $offset in
	0x*[!0-9a-f]* | 0x) die "no kernel offset: $offset" ;;
	0x*) ;;
	*) die "no crash log and no offset (0x...): $offset" ;;
	esac
	if [ -n "$id" ] && [ "$id" != "$(build_id "$file")" ]; then
		file=$symbols/.build-id/$(echo "$id" | sed 's/^../&\//').debug
		[ -f "$file" ] || die "no kernel with the build ID $id is here"
		echo "gdb-likeos.sh: $remote is of another build: symbols only, no code" >&2
	else
		set -- -ex "exec-file $file" "$@"
	fi
	set -- -iex "set confirm off" -ex "add-symbol-file $file -o $offset" \
		-ex "set confirm on" "$@"
	remote= file=
fi

if [ -n "$remote" ]; then
	set -- -ex "target remote $remote" "$@"
fi
if [ -n "$file" ]; then
	set -- "$file" "$@"
fi
exec "$GDB" -q -iex "set debug-file-directory $symbols" \
	-iex "set sysroot $tree" -iex "set osabi GNU/Linux" \
	-iex "set debuginfod enabled off" -iex "directory $root" "$@"

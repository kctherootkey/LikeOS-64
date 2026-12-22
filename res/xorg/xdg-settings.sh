#!/bin/sh
#
# xdg-settings - ask for or change the default web browser and the
# programs that open a kind of link (URL scheme).
#
# The settings are the desktop's own, the ones xdg-open follows:
# mimeapps.list as GIO reads it -- the system's in /usr/share/applications,
# the user's in ~/.config/mimeapps.list, which "set" writes (through
# "gio mime", so the file is written the way every other GIO program
# writes it).  A browser calls this to show whether it is the default and
# to make itself the default; Chromium does both.
#
#   xdg-settings get default-web-browser
#   xdg-settings check default-web-browser <name>.desktop
#   xdg-settings set default-web-browser <name>.desktop
#   xdg-settings get default-url-scheme-handler <scheme>
#   xdg-settings check default-url-scheme-handler <scheme> <name>.desktop
#   xdg-settings set default-url-scheme-handler <scheme> <name>.desktop
#
# The default web browser is the program for http and https links; making
# a browser the default gives it web pages (text/html, XHTML) as well.
#
# Exit status: 0 done, 1 wrong arguments, 2 no such desktop entry,
# 3 gio missing, 4 the setting could not be read or written.
#
# Copyright (C) 2026 The LikeOS Project

usage() {
	cat <<'EOF'
Usage: xdg-settings get default-web-browser
       xdg-settings check default-web-browser <name>.desktop
       xdg-settings set default-web-browser <name>.desktop
       xdg-settings get default-url-scheme-handler <scheme>
       xdg-settings check default-url-scheme-handler <scheme> <name>.desktop
       xdg-settings set default-url-scheme-handler <scheme> <name>.desktop
       xdg-settings --list
EOF
}

fail() {
	echo "xdg-settings: $2" >&2
	exit "$1"
}

command -v gio >/dev/null 2>&1 || fail 3 "gio is not installed"

# The desktop entry that opens <type> by default, or nothing.
default_for() {
	LC_ALL=C gio mime "$1" 2>/dev/null |
		sed -n 's/^Default application for .*: //p' | head -n 1
}

# Make <entry> the default for each <type> that follows.
set_default() {
	entry=$1
	shift
	for t in "$@"; do
		LC_ALL=C gio mime "$t" "$entry" >/dev/null 2>&1 ||
			fail 4 "cannot make $entry the default for $t"
	done
}

# The named entry must be installed: "gio mime" would refuse it anyway, but
# with a message that does not say what is missing.
need_entry() {
	# A file name in an applications directory: no directory part, and no
	# leading "-" that gio would take for an option.
	case "$1" in
	*/* | -*) fail 1 "$1 is not a desktop entry name (<name>.desktop)" ;;
	?*.desktop) ;;
	*) fail 1 "$1 is not a desktop entry name (<name>.desktop)" ;;
	esac
	for d in "${XDG_DATA_HOME:-$HOME/.local/share}" \
		$(printf '%s' "${XDG_DATA_DIRS:-/usr/local/share:/usr/share}" | tr ':' ' '); do
		[ -f "$d/applications/$1" ] && return 0
	done
	fail 2 "no desktop entry $1"
}

case "${1:-}" in
--help | -h)
	usage
	exit 0
	;;
--version)
	echo "xdg-settings (LikeOS)"
	exit 0
	;;
--list)
	echo "Known properties:"
	echo "  default-web-browser           Default web browser"
	echo "  default-url-scheme-handler    Default handler for URL scheme"
	exit 0
	;;
esac

[ $# -ge 2 ] || {
	usage >&2
	exit 1
}
action=$1
prop=$2
shift 2

case "$prop" in
default-web-browser)
	case "$action:$#" in
	get:0)
		cur=$(default_for x-scheme-handler/http)
		[ -n "$cur" ] || fail 4 "no default web browser is set"
		echo "$cur"
		;;
	check:1)
		if [ "$(default_for x-scheme-handler/http)" = "$1" ] &&
			[ "$(default_for x-scheme-handler/https)" = "$1" ]; then
			echo yes
		else
			echo no
		fi
		;;
	set:1)
		need_entry "$1"
		set_default "$1" x-scheme-handler/http x-scheme-handler/https \
			text/html application/xhtml+xml
		;;
	*)
		usage >&2
		exit 1
		;;
	esac
	;;
default-url-scheme-handler)
	[ $# -ge 1 ] || {
		usage >&2
		exit 1
	}
	scheme=$1
	shift
	case "$scheme" in
	'' | */* | *' '*) fail 1 "'$scheme' is not a URL scheme" ;;
	esac
	case "$action:$#" in
	get:0)
		cur=$(default_for "x-scheme-handler/$scheme")
		[ -n "$cur" ] || fail 4 "no default handler for $scheme"
		echo "$cur"
		;;
	check:1)
		if [ "$(default_for "x-scheme-handler/$scheme")" = "$1" ]; then
			echo yes
		else
			echo no
		fi
		;;
	set:1)
		need_entry "$1"
		set_default "$1" "x-scheme-handler/$scheme"
		;;
	*)
		usage >&2
		exit 1
		;;
	esac
	;;
*)
	fail 1 "unknown property $prop (xdg-settings --list)"
	;;
esac
exit 0

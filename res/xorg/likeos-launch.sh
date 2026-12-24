#!/bin/sh
# likeos-launch - start an application that may have been uninstalled
#
# Usage: likeos-launch PACKAGE PROGRAM [ARGUMENTS...]
#
# For menus with fixed entries (the window manager's): starts PROGRAM when it
# is installed, and shows PACKAGE in the package installer when it is not, so
# that the entry never does nothing.
#
# Copyright (C) 2026 The LikeOS Project

[ $# -ge 2 ] || {
	echo "Usage: likeos-launch PACKAGE PROGRAM [ARGUMENTS...]" >&2
	exit 2
}
package=$1
shift
if command -v "$1" >/dev/null 2>&1; then
	exec "$@"
fi
exec likeos-package-installer --package "$package"

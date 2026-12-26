#!/bin/sh
# Install packages into a staging tree of the image.
#
# The tree gets what the package manager needs on a running system (its
# directories, the repository list, the trusted key, the list of what LikeOS
# provides itself) and then the packages, with the package manager itself: its
# build for this machine installs into the tree as it would into /, so the
# image starts with a true database, and every program of these packages can be
# removed, updated and installed again like one the user chose.
#
# Usage:
#   stage-packages.sh -l LIKEPKG -c GLIB-COMPILE-SCHEMAS -r DIR -k KEY.pub \
#           -s SYSTEM.json STAGING-ROOT NAME...
#
#   -r  the directory with the packages and their index (packages/out/CODENAME)
#   -s  written by "lpkg-build.py system"
#
# NAME is the file name of a package without .lpkg.  The named packages are
# recorded as chosen by the user, the libraries they need as needed by them.
# One that is not there is left out with a message: an image without a browser
# is a working image.
#
# The tree has its etc/likeos-release already: the codename in there is the
# directory of the repository this release takes its packages from.
#
# SOURCE_DATE_EPOCH, when set, is the time the database records.  Can be
# repeated on the same tree.
#
# Copyright (C) 2026 The LikeOS Project

set -eu
umask 022

here=$(cd "$(dirname "$0")" && pwd)
conf=$here/../res/etc/likeos/packages/repositories.conf
likepkg= compile= out= key= system=
while getopts l:c:r:k:s: o; do
	case $o in
	l) likepkg=$OPTARG ;;
	c) compile=$OPTARG ;;
	r) out=$(cd "$OPTARG" && pwd) ;;
	k) key=$OPTARG ;;
	s) system=$OPTARG ;;
	*) exit 2 ;;
	esac
done
shift $((OPTIND - 1))
[ $# -ge 1 ] && [ -n "$likepkg" ] && [ -n "$compile" ] && [ -n "$out" ] &&
	[ -n "$key" ] && [ -n "$system" ] || {
	echo "usage: stage-packages.sh -l LIKEPKG -c GLIB-COMPILE-SCHEMAS" \
		"-r DIR -k KEY.pub -s SYSTEM.json STAGING-ROOT NAME..." >&2
	exit 2
}
root=$1
shift

# The library directory of the packages is there from the start: the program
# loader looks into it, installed packages or not.
etc=$root/etc/likeos/packages
install -d -m 0755 "$root/etc/likeos" "$etc" "$etc/keys" \
	"$root/usr/share/likeos" "$root/usr/share/likeos/packages" \
	"$root/usr/lib/likeos" "$root/usr/lib/likeos/lib" \
	"$root/Applications" "$root/var/lib" "$root/etc/skel/Desktop" \
	"$root/root/Desktop"
install -m 0644 "$key" "$etc/keys/"
install -m 0644 "$system" "$root/usr/share/likeos/packages/system.json"

codename=$(sed -n 's/^VERSION_CODENAME=//p' "$root/etc/likeos-release")
case $codename in
'' | *[!a-z0-9-]*)
	echo "stage-packages.sh: $root/etc/likeos-release: the codename" \
		"\"$codename\" cannot be a directory of the repository" >&2
	exit 1
	;;
esac
# The repository list of this release.
repositories() {
	sed "s/@VERSION_CODENAME@/$codename/" "$conf" >"$etc/repositories.conf"
	chmod 0644 "$etc/repositories.conf"
}

# The package's id, from the index beside it.
id_of() {
	python3 -c 'import json, sys
for p in json.load(open(sys.argv[1]))["packages"]:
    if p["file"] == sys.argv[2]:
        print(p["manifest"]["id"])
        break
else:
    sys.exit("stage-packages.sh: %s is not in the index" % sys.argv[2])
' "$out/index.json" "$1.lpkg"
}

ids=
for name in "$@"; do
	if [ -f "$out/$name.lpkg" ]; then
		ids="$ids $(id_of "$name")"
	else
		echo "stage-packages.sh: no $out/$name.lpkg:" \
			"the image is made without it" >&2
	fi
done

run() {
	"$likepkg" --root "$root" --tool "glib-compile-schemas=$compile" "$@"
}

if [ -n "$ids" ]; then
	# The directory serves as the repository, so that the libraries are
	# found, and recorded, as what the programs need.
	trap repositories EXIT
	echo "url = file://$out/" >"$etc/repositories.conf"
	run refresh
	run install -y $ids
	run verify
	# What was fetched came from that directory, not from the repository
	# of a running system.
	find "$root/var/lib/likepkg/cache" -type f -exec rm -f {} +
else
	repositories
fi

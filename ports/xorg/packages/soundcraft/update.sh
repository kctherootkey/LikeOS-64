#!/bin/sh
# Take SoundCraft's newest stable release into the port and the package.
#
#   ports/xorg/packages/soundcraft/update.sh             the newest release
#   ports/xorg/packages/soundcraft/update.sh 0.22.0      this one
#   ports/xorg/packages/soundcraft/update.sh --check     only say what there is
#   ... --build    afterwards compile it and make the package, soundcraft.lpkg
#
# Changes ports/xorg/packages/packages.list and checksums.sha256 and the version
# in packages/soundcraft/recipe.json; fetches the archive, removes the old one,
# and tries whether everything LikeOS changes in SoundCraft still finds its place.  When nothing is newer it changes nothing.
#
# Nightly builds and other pre-releases are never taken by themselves.
#
# Copyright (C) 2026 The LikeOS Project

set -eu

here=$(cd "$(dirname "$0")" && pwd)
port=$(cd "$here/.." && pwd)
root=$(cd "$here/../../../.." && pwd)
list="$port/packages.list"
sums="$port/checksums.sha256"
recipe="$root/packages/soundcraft/recipe.json"
api=https://api.github.com/repos/storytold/soundcraft/releases/latest

check=0
build=0
want=
for a in "$@"; do
	case $a in
	--check) check=1 ;;
	--build) build=1 ;;
	-* | *[!0-9.]*) sed -n '2,20s/^# \{0,1\}//p' "$0" >&2; exit 2 ;;
	*) want=$a ;;
	esac
done

have=$(awk '$1 !~ /^#/ && $2 == "soundcraft" { print $3 }' "$list")

if [ -z "$want" ]; then
	# "latest" is the newest release that is neither a draft nor marked as
	# a pre-release; the tag is looked at as well.
	want=$(curl -fsSL --connect-timeout 20 "$api" | python3 -I -c '
import json, re, sys
release = json.load(sys.stdin)
tag = release["tag_name"]
if release["prerelease"] or release["draft"] or not re.fullmatch(r"v\d+(\.\d+)+", tag):
    sys.exit("the newest release is no stable one: " + tag)
print(tag[1:])')
fi
echo "SoundCraft: the port has $have, the release is $want"
[ "$check" = 0 ] || exit 0

if [ "$want" != "$have" ]; then
	work=$(mktemp -d)
	trap 'rm -rf "$work"' EXIT
	archive="soundcraft-$want.tar.gz"
	echo "  fetching $archive"
	curl -fsSL --connect-timeout 20 -o "$work/$archive" \
		"https://github.com/storytold/soundcraft/archive/refs/tags/v$want.tar.gz"
	mkdir "$work/tree"
	tar -xzf "$work/$archive" -C "$work/tree" --strip-components=1
	# Before anything here changes: does what LikeOS adds still fit?
	python3 "$here/adapt.py" --check "$work/tree"

	# Everything is here: now change the port, all of it.
	rm -f "$port/soundcraft-$have.tar.gz"
	rm -rf "${port:?}/soundcraft-$have"
	sed -i "/^- *soundcraft  */s/$have/$want/" "$list"
	sed -i "/  soundcraft-/d" "$sums"
	mv "$work/$archive" "$port/"
	python3 -I - "$recipe" "$want" <<-'EOF'
	import re, sys
	path, version = sys.argv[1:]
	text = open(path).read()
	text, n = re.subn(r'("version": ")[^"]*(")', rf'\g<1>{version}-1\2', text, count=1)
	assert n == 1
	open(path, "w").write(text)
	EOF
fi
kept=$(cat "$sums")
"$port/fetch.sh" soundcraft
# fetch.sh writes down only what is on this disk: put back the checksums of the
# other ports' archives.
printf '%s\n' "$kept" | awk 'NR == FNR { have[$2] = 1; next }
	NF == 2 && !($2 in have)' "$sums" - >"$sums.new"
cat "$sums" >>"$sums.new"
sort -k2 "$sums.new" -o "$sums.new"
mv "$sums.new" "$sums"
[ "$want" = "$have" ] ||
	echo "SoundCraft $want is in the port.  Look at the changes with git diff."

if [ "$build" = 0 ]; then
	echo "To compile it and make the package:" \
		"ports/xorg/packages/soundcraft/update.sh --build"
	exit 0
fi

# The port, unless this very state of it is already compiled ...
"$port/unpack.sh" soundcraft
"$port/build.sh"
# ... and what `make packages' does for one package.
cd "$root"
key=res/etc/likeos/packages/keys/likeos.pub
version=$(sed -n 's/^LIKEOS_VERSION *[:?]*= *//p' Makefile | head -1)
out=packages/out/$(sed -n 's/^CODENAME *= *//p' Makefile)
python3 host/lpkg-build.py build packages/soundcraft --out "$out" \
	--work packages/.work --recipes packages --public-key $key \
	--likeos-version "$version" \
	--system-libs build/xorg-sysroot/usr/lib build
env -u SOURCE_DATE_EPOCH python3 host/lpkg-build.py index "$out" \
	--public-key $key
python3 host/lpkg-build.py verify "$out/soundcraft.lpkg"
echo "$out is ready to be uploaded."

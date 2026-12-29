#!/bin/sh
# Take VectorCraft's newest stable release into the port and the package.
#
#   ports/xorg/packages/vectorcraft/update.sh             the newest release
#   ports/xorg/packages/vectorcraft/update.sh 0.22.0      this one
#   ports/xorg/packages/vectorcraft/update.sh --check     only say what there is
#   ... --build    afterwards compile it and make the package, vectorcraft.lpkg
#
# Changes ports/xorg/packages/packages.list and checksums.sha256 (the release,
# and the fonts upstream builds that release with) and the
# version in packages/vectorcraft/recipe.json; fetches the archives, removes the
# old ones, and tries whether everything LikeOS changes in VectorCraft still
# finds its place.  When nothing is newer it changes nothing.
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
recipe="$root/packages/vectorcraft/recipe.json"
api=https://api.github.com/repos/storytold/vectorcraft/releases/latest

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

version_of() {
	awk -v n="$1" '$1 !~ /^#/ && $2 == n { print $3 }' "$list"
}
have=$(version_of vectorcraft)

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
echo "VectorCraft: the port has $have, the release is $want"
[ "$check" = 0 ] || exit 0

if [ "$want" != "$have" ]; then
	work=$(mktemp -d)
	trap 'rm -rf "$work"' EXIT
	archive="vectorcraft-$want.tar.gz"
	echo "  fetching $archive"
	curl -fsSL --connect-timeout 20 -o "$work/$archive" \
		"https://github.com/storytold/vectorcraft/archive/refs/tags/v$want.tar.gz"
	mkdir "$work/tree"
	tar -xzf "$work/$archive" -C "$work/tree" --strip-components=1
	# Before anything here changes: does what LikeOS adds still fit?
	python3 "$here/adapt.py" --check "$work/tree"
	fonts=$(sed -n 's/^ *craft-fonts-ref: *\([0-9a-f]\{40\}\) *$/\1/p' \
		"$work/tree/.github/workflows/release.yml" | sort -u)
	case $fonts in
	*[!0-9a-f]* | '') echo "VectorCraft $want does not say which fonts it" \
		"is built with" >&2; exit 1 ;;
	esac
	if [ ! -f "$port/fonts-vectorcraft-$fonts.tar.gz" ]; then
		echo "  fetching fonts-vectorcraft-$fonts.tar.gz"
		curl -fsSL --connect-timeout 20 \
			-o "$work/fonts-vectorcraft-$fonts.tar.gz" \
			"https://github.com/storytold/craft-fonts/archive/$fonts.tar.gz"
	fi

	# Everything is here: now change the port, all of it.
	for part in "vectorcraft $want" "fonts-vectorcraft $fonts"; do
		name=${part% *} version=${part#* }
		old=$(version_of "$name")
		if [ "$old" != "$version" ]; then
			rm -f "$port/$name-$old.tar.gz"
			rm -rf "${port:?}/$name-$old"
			sed -i "/^- *$name  */s/$old/$version/" "$list"
			sed -i "/  $name-/d" "$sums"
		fi
		[ ! -f "$work/$name-$version.tar.gz" ] ||
			mv "$work/$name-$version.tar.gz" "$port/"
	done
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
"$port/fetch.sh" vectorcraft fonts-vectorcraft
# fetch.sh writes down only what is on this disk: put back the checksums of the
# other ports' archives.
printf '%s\n' "$kept" | awk 'NR == FNR { have[$2] = 1; next }
	NF == 2 && !($2 in have)' "$sums" - >"$sums.new"
cat "$sums" >>"$sums.new"
sort -k2 "$sums.new" -o "$sums.new"
mv "$sums.new" "$sums"
[ "$want" = "$have" ] ||
	echo "VectorCraft $want is in the port.  Look at the changes with git diff."

if [ "$build" = 0 ]; then
	echo "To compile it and make the package:" \
		"ports/xorg/packages/vectorcraft/update.sh --build"
	exit 0
fi

# The port, unless this very state of it is already compiled ...
"$port/unpack.sh" fonts-vectorcraft vectorcraft
"$port/build.sh"
# ... and what `make packages' does for one package.
cd "$root"
key=res/etc/likeos/packages/keys/likeos.pub
version=$(sed -n 's/^LIKEOS_VERSION *[:?]*= *//p' Makefile | head -1)
out=packages/out/$(sed -n 's/^CODENAME *= *//p' Makefile)
python3 host/lpkg-build.py build packages/vectorcraft --out "$out" \
	--work packages/.work --recipes packages --public-key $key \
	--likeos-version "$version" \
	--system-libs build/xorg-sysroot/usr/lib build
env -u SOURCE_DATE_EPOCH python3 host/lpkg-build.py index "$out" \
	--public-key $key
python3 host/lpkg-build.py verify "$out/vectorcraft.lpkg"
echo "$out is ready to be uploaded."

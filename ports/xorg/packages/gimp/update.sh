#!/bin/sh
# Take GIMP's newest stable release into the port and the package.
#
#   ports/xorg/packages/gimp/update.sh             the newest release
#   ports/xorg/packages/gimp/update.sh --check     only say what there is
#   ... --build    afterwards compile it and make the package, gimp.lpkg
#
# Changes ports/xorg/packages/packages.list and checksums.sha256 (GIMP, and the
# newest babl and GEGL, which come out together with it), the splash, which is
# only in upstream's own builds, and the version in packages/gimp/recipe.json;
# fetches the archives, removes the old ones, and tries whether LikeOS's patches
# still fit.  When nothing is newer it changes nothing.
#
# Development versions and release candidates are never taken.  The other
# libraries of GIMP are raised by hand, in packages.list: GIMP does not always
# take the newest of them.
#
# Copyright (C) 2026 The LikeOS Project

set -eu

here=$(cd "$(dirname "$0")" && pwd)
port=$(cd "$here/.." && pwd)
root=$(cd "$here/../../../.." && pwd)
list="$port/packages.list"
sums="$port/checksums.sha256"
recipe="$root/packages/gimp/recipe.json"
site=https://download.gimp.org

check=0
build=0
for a in "$@"; do
	case $a in
	--check) check=1 ;;
	--build) build=1 ;;
	*) sed -n '2,20s/^# \{0,1\}//p' "$0" >&2; exit 2 ;;
	esac
done

version_of() {
	awk -v n="$1" '$1 !~ /^#/ && $2 == n { print $3 }' "$list"
}
get() {
	curl -fsSL --connect-timeout 20 "$@"
}
newest() {
	get "$site/$2/" | grep -o "$1-[0-9][0-9.]*[0-9]\.tar\.xz" | sort -uV |
		tail -1 | sed "s/^$1-//; s/\.tar\.xz\$//"
}

work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

# Version, and name and checksum of the source and of the AppImage.
get https://www.gimp.org/gimp_versions.json | python3 -I -c '
import json, re, sys
release = json.load(sys.stdin)["STABLE"][0]
version = release["version"]
if not re.fullmatch(r"\d+\.\d+\.\d+", version):
    sys.exit("the newest release is no stable one: " + version)
image = [i for i in release["appimage"] if "x86_64" in i["filename"]][0]
for item in release["source"][0], image:
    if not re.fullmatch(r"[\w.+-]+", item["filename"] + item["sha256"]):
        sys.exit("unexpected name")
print(version)
for item in release["source"][0], image:
    print(item["filename"], item["sha256"])' >"$work/release"
want=$(sed -n 1p "$work/release")
babl=$(newest babl babl/0.1)
gegl=$(newest gegl gegl/0.4)
changed=
for part in "babl $babl" "gegl $gegl" "gimp $want"; do
	name=${part% *} version=${part#* }
	echo "$name: the port has $(version_of "$name"), the release is $version"
	[ "$(version_of "$name")" = "$version" ] || changed="$changed $name"
done
[ "$check" = 0 ] || exit 0

if [ -n "$changed" ]; then
	series=${want%.*}
	for name in $changed; do
		case $name in
		babl) version=$babl from=babl/0.1 ;;
		gegl) version=$gegl from=gegl/0.4 ;;
		gimp) version=$want from=gimp/v$series ;;
		esac
		echo "  fetching $name-$version.tar.xz"
		get -o "$work/$name-$version.tar.xz" \
			"$site/$from/$name-$version.tar.xz"
		if [ "$name" = gimp ]; then
			(cd "$work" && sed -n '2s/\(.*\) \(.*\)/\2  \1/p' release |
				sha256sum -c --quiet -)
		fi
		# Before anything here changes: does what LikeOS changes still fit?
		mkdir "$work/$name"
		tar -xJf "$work/$name-$version.tar.xz" -C "$work/$name" \
			--strip-components=1
		for p in "$port/patches/$name"/*.patch; do
			[ -f "$p" ] || continue
			patch -d "$work/$name" -p1 -s --no-backup-if-mismatch \
				<"$p" || { echo "$name $version: $p does not" \
				"fit any more" >&2; exit 1; }
		done
	done
	case $changed in *gimp*)
		# Its source has another picture there, or none.
		image=$(sed -n '3s/ .*//p' "$work/release")
		echo "  fetching $image, for the splash"
		get -o "$work/$image" "$site/gimp/v$series/linux/$image"
		(cd "$work" && sed -n '3s/\(.*\) \(.*\)/\2  \1/p' release |
			sha256sum -c --quiet -)
		at=$(python3 -I -c '
import struct, sys
head = open(sys.argv[1], "rb").read(64)
print(struct.unpack_from("<Q", head, 40)[0]
      + struct.unpack_from("<H", head, 58)[0]
      * struct.unpack_from("<H", head, 60)[0])' "$work/$image")
		unsquashfs -q -n -o "$at" -d "$work/image" "$work/$image" \
			'usr/share/gimp/*/images/gimp-splash.png' >/dev/null
		cp "$work"/image/usr/share/gimp/*/images/gimp-splash.png \
			"$work/gimp-splash.png"
		;;
	esac

	# Everything is here: now change the port, all of it.
	for name in $changed; do
		old=$(version_of "$name")
		case $name in
		babl) version=$babl ;;
		gegl) version=$gegl ;;
		gimp) version=$want ;;
		esac
		rm -f "$port/$name-$old.tar.xz"
		rm -rf "${port:?}/$name-$old"
		sed -i "/^- *$name  */{s/$old/$version/;s,/v[0-9.]*/$name-,/v$series/$name-,}" \
			"$list"
		sed -i "/  $name-/d" "$sums"
		mv "$work/$name-$version.tar.xz" "$port/"
	done
	[ ! -f "$work/gimp-splash.png" ] ||
		mv "$work/gimp-splash.png" "$here/gimp-splash.png"
	# A new GIMP is revision 1; a new library in the same GIMP the next one.
	python3 -I - "$recipe" "$want" <<-'EOF'
	import re, sys
	path, version = sys.argv[1:]
	text = open(path).read()
	old = re.search(r'"version": "([^"-]*)-(\d+)"', text)
	revision = int(old[2]) + 1 if old[1] == version else 1
	text = text.replace(old[0], f'"version": "{version}-{revision}"', 1)
	open(path, "w").write(text)
	EOF
fi
kept=$(cat "$sums")
"$port/fetch.sh" babl gegl gimp
# fetch.sh writes down only what is on this disk: put back the checksums of the
# other ports' archives.
printf '%s\n' "$kept" | awk 'NR == FNR { have[$2] = 1; next }
	NF == 2 && !($2 in have)' "$sums" - >"$sums.new"
cat "$sums" >>"$sums.new"
sort -k2 "$sums.new" -o "$sums.new"
mv "$sums.new" "$sums"
[ -z "$changed" ] ||
	echo "In the port now:$changed.  Look at the changes with git diff."

if [ "$build" = 0 ]; then
	echo "To compile it and make the package:" \
		"ports/xorg/packages/gimp/update.sh --build"
	exit 0
fi

# The port, unless this very state of it is already compiled ...
"$port/fetch.sh"
"$port/unpack.sh"
"$port/build.sh"
# ... and what `make packages' does for one package.
cd "$root"
key=res/etc/likeos/packages/keys/likeos.pub
version=$(sed -n 's/^LIKEOS_VERSION *[:?]*= *//p' Makefile | head -1)
out=packages/out/$(sed -n 's/^CODENAME *= *//p' Makefile)
python3 host/lpkg-build.py build packages/gimp --out "$out" \
	--work packages/.work --recipes packages --public-key $key \
	--likeos-version "$version" \
	--system-libs build/xorg-sysroot/usr/lib build
python3 host/lpkg-build.py sources "$out" --recipes packages
env -u SOURCE_DATE_EPOCH python3 host/lpkg-build.py index "$out" \
	--public-key $key
python3 host/lpkg-build.py verify "$out/gimp.lpkg"
echo "$out is ready to be uploaded."

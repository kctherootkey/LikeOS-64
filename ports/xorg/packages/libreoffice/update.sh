#!/bin/sh
# Take LibreOffice's newest stable release into the port and the package.
#
#   ports/xorg/packages/libreoffice/update.sh             the newest release
#   ports/xorg/packages/libreoffice/update.sh --check     only say what there is
#   ... --build    afterwards compile it and make the package, libreoffice.lpkg
#
# Changes ports/xorg/packages/packages.list and checksums.sha256 (LibreOffice,
# its dictionaries and its translations, which are one release), the version in
# packages/libreoffice/recipe.json and, when LibreOffice has new icons, the ones
# of the package; fetches the archives, removes the old ones, and tries whether
# LikeOS's patches still fit.  When nothing is newer it changes nothing.
#
# A release is what the server has in the directory of the stable ones; the
# directory of the sources has versions that are still being tested too, and
# those are never taken.  The archives are compared with the checksums on the
# server and, when GnuPG and the key of the LibreOffice Build Team are on this
# machine, their signatures are checked.
#
# Copyright (C) 2026 The LikeOS Project

set -eu

here=$(cd "$(dirname "$0")" && pwd)
port=$(cd "$here/.." && pwd)
root=$(cd "$here/../../../.." && pwd)
list="$port/packages.list"
sums="$port/checksums.sha256"
package="$root/packages/libreoffice"
site=https://download.documentfoundation.org/libreoffice
signer=C2839ECAD9408FBE9531C3E9F434A1EFAFEEAEA3
parts="libreoffice-dictionaries libreoffice-translations libreoffice"

check=0
build=0
for a in "$@"; do
	case $a in
	--check) check=1 ;;
	--build) build=1 ;;
	*) sed -n '2,21s/^# \{0,1\}//p' "$0" >&2; exit 2 ;;
	esac
done

version_of() {
	awk -v n="$1" '$1 !~ /^#/ && $2 == n { print $3 }' "$list"
}
get() {
	curl -fsSL --connect-timeout 20 "$@"
}

work=$(mktemp -d "$port/.update-libreoffice.XXXXXX")
trap 'rm -rf "$work"' EXIT
trap 'exit 1' HUP INT TERM

# 26.8.4 is the release, 26.8.4.1 the candidate that became it: the last one
# in the directory of its sources.
get "$site/stable/" >"$work/stable"
release=$(grep -oE 'href="[0-9]+\.[0-9]+\.[0-9]+/"' "$work/stable" |
	grep -oE '[0-9]+\.[0-9]+\.[0-9]+' | sort -V | tail -1)
[ -n "$release" ] || { echo "no release in $site/stable/" >&2; exit 1; }
get "$site/src/$release/" >"$work/src"
want=$(grep -oE "libreoffice-$release\.[0-9]+\.tar\.xz\"" "$work/src" |
	grep -oE "$release\.[0-9]+" | sort -V | tail -1)
[ -n "$want" ] || { echo "no source in $site/src/$release/" >&2; exit 1; }

old=$(version_of libreoffice)
echo "libreoffice: the port has $old, the release is $want"
changed=
if [ "$old" != "$want" ]; then
	if [ "$(printf '%s\n' "$old" "$want" | sort -V | tail -1)" != "$want" ]
	then
		echo "The port has a newer one than the newest stable release." >&2
		exit 1
	fi
	changed=1
fi
[ "$check" = 0 ] || exit 0

fetch() {
	name=$1-$want.tar.xz
	echo "  fetching $name"
	get -o "$work/$name" "$site/src/$release/$name"
	# The archive comes from a mirror, the checksum from the server itself.
	get "$site/src/$release/$name.sha256" >"$work/sum"
	grep -qxE "[0-9a-f]{64}  $name" "$work/sum" ||
		{ echo "$name: no checksum on the server" >&2; exit 1; }
	(cd "$work" && sha256sum -c --quiet sum)
	if [ "$signed" = 1 ]; then
		get -o "$work/$name.asc" "$site/src/$release/$name.asc"
		gpg --batch --status-fd 3 --verify "$work/$name.asc" \
			"$work/$name" 3>"$work/status" 2>"$work/gpg" || {
			cat "$work/gpg" >&2
			exit 1
		}
		grep -q "^\[GNUPG:\] VALIDSIG .*$signer" "$work/status" || {
			echo "$name: not signed by the LibreOffice Build Team" >&2
			exit 1
		}
	fi
}

if [ -n "$changed" ]; then
	signed=0
	if command -v gpg >/dev/null &&
		gpg --batch --list-keys $signer >/dev/null 2>&1; then
		signed=1
	else
		echo "  the signatures are not checked, only the checksums:" \
			"GnuPG or the key $signer is not here"
	fi
	for name in $parts; do
		fetch "$name"
	done

	# Before anything here changes: does what LikeOS changes still fit?  Of
	# the source only what that needs is unpacked; all of it is 3 GB.
	echo "  trying the patches"
	top=libreoffice-$want
	{
		for p in "$port/patches/libreoffice"/*.patch; do
			[ -f "$p" ] || continue
			sed -n 's,^--- a/\([^	]*\).*,\1,p' "$p"
		done
		echo sysui/desktop/icons/hicolor
		echo sysui/desktop/menus
	} | sort -u | sed "s,^,$top/," >"$work/files"
	# A file that is gone is told by the patch that wants to change it.
	tar -xJf "$work/$top.tar.xz" -C "$work" -T "$work/files" 2>"$work/tar" ||
		[ -d "$work/$top/sysui/desktop/icons/hicolor" ] ||
		{ cat "$work/tar" >&2; exit 1; }
	for p in "$port/patches/libreoffice"/*.patch; do
		[ -f "$p" ] || continue
		patch -d "$work/$top" -p1 -s --no-backup-if-mismatch <"$p" || {
			echo "LibreOffice $want: $p does not fit any more" >&2
			exit 1
		}
	done

	# The icons, drawn again from the new ones: beside the old ones first.
	icons="$work/$top/sysui/desktop/icons/hicolor"
	cp -R "$package" "$root/packages/.libreoffice-new"
	new="$root/packages/.libreoffice-new"
	trap 'rm -rf "$work" "$new"' EXIT
	for app in startcenter writer calc impress draw base math; do
		cp "$icons/scalable/apps/$app.svg" "$new/logo/$app.svg"
		cp "$icons/24x24/apps/$app.svg" "$new/logo/$app-24.svg"
		cp "$icons/16x16/apps/$app.svg" "$new/logo/$app-16.svg"
	done
	redraw=
	if ! diff -r "$package/logo" "$new/logo" >/dev/null; then
		echo "  LibreOffice has new icons: drawing the package's again"
		"$new/draw-icons.py"
		redraw=1
	fi

	# What LibreOffice says it opens and LikeOS does not know: for a person
	# to add, in the package's entries, mimeapps.list and mailcap.  Second
	# names of a type are only in mailcap, and text is the editor's.
	for app in startcenter writer calc impress draw base math; do
		types=$(sed -n 's/^MimeType=//p' \
			"$package/libreoffice-$app.desktop")
		for type in $(sed -n 's/^MimeType=//p' \
			"$work/$top/sysui/desktop/menus/$app.desktop" |
			tr ';' ' '); do
			case "$type;$types" in
			text/* | x-scheme-handler/*) ;;
			"$type;$type;"* | *";$type;"*) ;;
			*)
				grep -qF "$type; " "$root/res/etc/mailcap" ||
					echo "  note: LibreOffice's $app" \
						"now names $type"
				;;
			esac
		done
	done

	# Everything is here: now change the port, all of it.
	for name in $parts; do
		rm -f "$port/$name-$old.tar.xz"
		rm -rf "${port:?}/$name-$old"
		sed -i "/^- *$name  */{s,/src/[0-9.]*/,/src/$release/,;s/$old/$want/;}" \
			"$list"
		sed -i "/  $name-[0-9]/d" "$sums"
		mv "$work/$name-$want.tar.xz" "$port/"
	done
	if [ -n "$redraw" ]; then
		rm -rf "$package/icons" "$package/logo"
		mv "$new/icons" "$new/logo" "$new/icon.png" \
			"$new/icon-cde.png" "$package/"
	fi
	python3 -I - "$package/recipe.json" "$want" <<-'EOF'
	import re, sys
	path, version = sys.argv[1:]
	text = open(path, encoding="utf-8").read()
	old = re.search(r'"version": "([^"-]*)-(\d+)"', text)
	text = text.replace(old[0], f'"version": "{version}-1"', 1)
	open(path, "w", encoding="utf-8").write(text)
	EOF
fi
kept=$(cat "$sums")
# shellcheck disable=SC2086 # three names
"$port/fetch.sh" $parts
# fetch.sh writes down only what is on this disk: put back the checksums of the
# other ports' archives.
printf '%s\n' "$kept" | awk 'NR == FNR { have[$2] = 1; next }
	NF == 2 && !($2 in have)' "$sums" - >"$sums.new"
cat "$sums" >>"$sums.new"
sort -k2 "$sums.new" -o "$sums.new"
mv "$sums.new" "$sums"
[ -z "$changed" ] ||
	echo "In the port now: LibreOffice $want.  Look at the changes with git diff."

if [ "$build" = 0 ]; then
	echo "To compile it and make the package:" \
		"ports/xorg/packages/libreoffice/update.sh --build"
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
python3 host/lpkg-build.py build packages/libreoffice --out "$out" \
	--work packages/.work --recipes packages --public-key $key \
	--likeos-version "$version" \
	--system-libs build/xorg-sysroot/usr/lib build
python3 host/lpkg-build.py sources "$out" --recipes packages
env -u SOURCE_DATE_EPOCH python3 host/lpkg-build.py index "$out" \
	--public-key $key
python3 host/lpkg-build.py verify "$out/libreoffice.lpkg"
echo "$out is ready to be uploaded."

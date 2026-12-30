#!/bin/sh
# Tests of the LibreOffice port on the build host.
#
#   patches  LikeOS's patches fit the LibreOffice of packages.list, without
#            moving them to another place;
#   files    documents open in WordCraft, GridCraft, DeckCraft and VectorCraft
#            when those are installed, else in LibreOffice, in every combination
#            and also on an image from before LibreOffice; text, web pages,
#            pictures and PDF keep their programs;
#   mail     the same for attachments in Claws Mail;
#   desktop  the desktop entries and shortcuts are valid and belong together;
#   icons    every icon is there, in both looks and all sizes, and is what
#            draw-icons.py draws;
#   install  the package, with small files in the place of LibreOffice itself:
#            seven shortcuts come to every desktop and go with the package;
#   tree     the tree the package is made of: every library is there, every
#            program of the desktop entries too, and nothing names a directory
#            of this machine.
#
# What is not there is skipped and said so.
#
#   host/test-libreoffice.sh [patches] [files] [mail] [desktop] [icons]
#                            [install] [tree]
#
# Copyright (C) 2026 The LikeOS Project

set -u

cd "$(dirname "$0")/.." || exit 1
root=$(pwd)
port="$root/ports/xorg/packages"
package=packages/libreoffice
tree="$port/.sysroot/libreoffice-package"
apps="startcenter writer calc impress draw base math"
want=${*:-patches files mail desktop icons install tree}
export PYTHONDONTWRITEBYTECODE=1
mkdir -p tmp
work=$(mktemp -d "$root/tmp/libreoffice-test.XXXXXX")
trap 'rm -rf "$work"' EXIT
trap 'exit 1' HUP INT TERM
failed=0

part() {
	name=$1
	shift
	if "$@" >"$work/log" 2>&1; then
		echo "ok    $name"
	else
		echo "FAIL  $name"
		sed 's/^/      /' "$work/log" | tail -60
		failed=1
	fi
}

wanted() {
	case " $want " in *" $1 "*) return 0 ;; esac
	return 1
}

version=$(awk '$1 !~ /^#/ && $2 == "libreoffice" { print $3 }' \
	"$port/packages.list")
patches() {
	top=libreoffice-$version
	# Only the files the patches change: the whole source is 3 GB.
	sed -n 's,^--- a/\([^	]*\).*,'"$top"'/\1,p' \
		"$port/patches/libreoffice"/*.patch | sort -u >"$work/files"
	mkdir "$work/source"
	tar -xJf "$port/$top.tar.xz" -C "$work/source" -T "$work/files" ||
		return 1
	for p in "$port/patches/libreoffice"/*.patch; do
		patch -d "$work/source/$top" -p1 -F0 \
			--no-backup-if-mismatch <"$p" || return 1
	done
}
if wanted patches; then
	if ! ls "$port/patches/libreoffice"/*.patch >/dev/null 2>&1; then
		echo "SKIP  patches of LibreOffice: there are none"
	elif [ ! -f "$port/libreoffice-$version.tar.xz" ]; then
		echo "SKIP  patches of LibreOffice: no archive (ports/xorg/packages/fetch.sh)"
	else
		part "patches of LibreOffice $version" patches
	fi
fi

if wanted files; then
	if [ ! -f build/xorg-sysroot/usr/share/mime/mime.cache ]; then
		echo "SKIP  documents on the desktop: no MIME database in build/"
	elif python3 -c 'import gi; gi.require_version("Gio", "2.0")
from gi.repository import Gio' 2>/dev/null; then
		part "documents on the desktop" \
			python3 host/libreoffice/openers.py "$work/openers"
	else
		echo "SKIP  documents on the desktop: no gi for Python"
	fi
fi

# A rule for every type of the entries, after the one of the Craft program.
# Not for text, which Claws gives to its editor, nor for what LibreOffice has
# under "Open With" only.
mail() {
	bad=0
	for app in $apps; do
		entry=$package/libreoffice-$app.desktop
		program=$(sed -n 's/^TryExec=//p' "$entry")
		for type in $(sed -n 's/^MimeType=//p' "$entry" | tr ';' ' '); do
			case $type in
			text/* | x-scheme-handler/* | application/pdf | \
				application/xhtml+xml | image/png | image/jpeg | \
				image/gif | image/bmp | image/tiff | image/webp)
				continue ;;
			esac
			case $(grep -F "$type; " res/etc/mailcap |
				sed -n 's/.*test=test -x //p' | tr '\n' ' ') in
			/usr/bin/lo*\ | /usr/bin/libreoffice\ ) ;;
			/usr/bin/*craft\ /usr/bin/lo*\ ) ;;
			*) echo "no rule, or another order, for $type"; bad=1 ;;
			esac
			grep -qF "$type; $program '%s'; test=test -x /usr/bin/$program" \
				res/etc/mailcap ||
				grep -qF "$type; lo" res/etc/mailcap ||
				{ echo "$type: no $program"; bad=1; }
		done
	done
	for craft in wordcraft gridcraft deckcraft; do
		for type in $(sed -n 's/^MimeType=//p' \
			packages/$craft/ai.storyteller.$craft.desktop |
			tr ';' ' '); do
			case $type in text/*) continue ;; esac
			[ "$(grep -F "$type; " res/etc/mailcap | head -1)" = \
				"$type; $craft '%s'; test=test -x /usr/bin/$craft" ] ||
				{ echo "$type: not $craft first"; bad=1; }
		done
	done
	return $bad
}
wanted mail && part "attachments in Claws Mail" mail

desktop() {
	for app in $apps; do
		entry=$package/libreoffice-$app.desktop
		short=$package/shortcuts/libreoffice-$app.desktop
		if command -v desktop-file-validate >/dev/null; then
			desktop-file-validate "$entry" || return 1
		fi
		for line in "Icon=libreoffice-$app" \
			"StartupWMClass=libreoffice-$app"; do
			grep -qxF "$line" "$entry" ||
				{ echo "$entry: no $line"; return 1; }
		done
		grep -qxF "$(grep '^Name=' "$entry")" "$short" &&
			grep -qxF "Icon=libreoffice-$app" "$short" &&
			grep -qxF "URL=/usr/share/applications/libreoffice-$app.desktop" \
				"$short" || { echo "$short: another program"; return 1; }
		grep -q '^GenericName\[de\]=.' "$entry" &&
			grep -q '^Comment\[de\]=.' "$entry" ||
			{ echo "$entry: no German"; return 1; }
	done
	[ "$(ls $package/shortcuts | wc -l)" = 7 ]
}
wanted desktop && part "desktop entries and shortcuts" desktop

icons() {
	python3 "$package/draw-icons.py" --out "$work/drawn" || return 1
	diff -r "$work/drawn/icons" "$package/icons" &&
		cmp "$work/drawn/icon.png" "$package/icon.png" &&
		cmp "$work/drawn/icon-cde.png" "$package/icon-cde.png" || return 1
	for look in hicolor LikeOS-CDE; do
		for size in 16 22 24 32 48 64 96 128 256; do
			for app in $apps; do
				f=$package/icons/$look/${size}x$size/apps/libreoffice-$app.png
				file "$f" | grep -q "PNG image data, $size x $size," ||
					{ echo "$f"; return 1; }
			done
		done
	done
	# No two of a size are the same picture.
	for d in "$package"/icons/*/*/apps; do
		[ "$(sha256sum "$d"/*.png | cut -d' ' -f1 | sort -u | wc -l)" = 7 ] ||
			{ echo "$d: two alike"; return 1; }
	done
}
if wanted icons; then
	if python3 -c 'import cairo, gi; gi.require_version("Rsvg", "2.0")' \
		2>/dev/null; then
		part "icons" icons
	else
		echo "SKIP  icons: no pycairo or librsvg for Python"
	fi
fi

install() {
	make -s -C user/bin/likepkg host HOST_OUT="$work/likepkg" || return 1
	fakeroot python3 host/libreoffice/install.py "$work/install" \
		"$work/likepkg/likepkg"
}
if wanted install; then
	if command -v fakeroot >/dev/null &&
		command -v update-mime-database >/dev/null &&
		[ -d build/xorg-sysroot/usr/share/mime/packages ]; then
		mkdir "$work/install"
		part "installing, updating and removing it" install
	else
		echo "SKIP  installing it: no fakeroot, update-mime-database or build/xorg-sysroot"
	fi
fi

whole() {
	bad=0
	for f in program/soffice program/soffice.bin share/registry \
		LICENSE LICENSE.html CREDITS.fodt NOTICE; do
		[ -e "$tree/$f" ] || { echo "$f is missing"; bad=1; }
	done
	for f in libreoffice soffice lowriter localc loimpress lodraw lobase \
		lomath; do
		[ -x "$tree/bin/$f" ] || { echo "bin/$f is missing"; bad=1; }
	done
	# Every library is in the package, or in LikeOS.
	find "$tree" -type f \( -name '*.so*' -o -perm -u+x \) \
		-exec readelf -d {} + 2>/dev/null >"$work/dynamic"
	for so in $(sed -n 's/.*(NEEDED).*\[\(.*\)\]/\1/p' "$work/dynamic" |
		sort -u); do
		[ -e "$tree/program/$so" ] ||
			[ -n "$(find "$tree" -name "$so" | head -1)" ] ||
			[ -e "build/xorg-sysroot/usr/lib/$so" ] ||
			[ -e "build/$so" ] || { echo "$so is missing"; bad=1; }
	done
	# All of it goes into the package.
	for f in "$tree"/*; do
		grep -q "\"overlay:libreoffice-package/${f##*/}\"" \
			"$package/recipe.json" ||
			{ echo "${f##*/} is not in the recipe"; bad=1; }
	done
	# Links lead somewhere, and not out of the package.
	find "$tree" -xtype l | grep . && bad=1
	find "$tree" -type l -lname '/*' | grep . && bad=1
	# LikeOS's compiler gives every program /lib, the libraries' own place.
	if grep -E '\((RPATH|RUNPATH)\)' "$work/dynamic" |
		grep -vE '\[(/lib:)?\$ORIGIN[^:]*(:\$ORIGIN[^:]*)*\]'; then
		echo "a library is looked for in a fixed place"
		bad=1
	fi
	# Programs and libraries do; lpkg-build.py takes that out.
	if grep -rlIF "$root" "$tree"; then
		echo "these name a directory of this machine"
		bad=1
	fi
	return $bad
}
if wanted tree; then
	if [ -d "$tree/program" ]; then
		part "the tree of the package" whole
	else
		echo "SKIP  the tree of the package: LibreOffice is not built"
	fi
fi

[ "$failed" = 0 ] && echo "host/test-libreoffice.sh: all passed"
exit "$failed"

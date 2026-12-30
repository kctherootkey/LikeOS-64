#!/bin/sh
# Tests of the Thunderbird port on the build host.
#
#   patches  LikeOS's patches fit the Thunderbird of packages.list, exactly
#   files    mail, dates and contacts open in Claws Mail, Thunderbird or the
#            editor, whatever of them is installed
#   desktop  desktop entry, shortcut, and the rules for Claws Mail's attachments
#   attach   the start script gives files of any name to a new message
#   icons    drawing them again gives the icons of the package
#   tree     the compiled package's tree is complete, when there is one
#
#   host/test-thunderbird.sh [patches] [files] [desktop] [attach] [icons] [tree]
#
# The sound is tested by host/test-thunderbird-audio.sh.
#
# Copyright (C) 2026 The LikeOS Project

set -u

cd "$(dirname "$0")/.." || exit 1
root=$(pwd)
port="$root/ports/xorg/packages"
package=packages/thunderbird
entry=$package/thunderbird.desktop
tree="$port/.sysroot/thunderbird-package"
want=${*:-patches files desktop attach icons tree}
export PYTHONDONTWRITEBYTECODE=1
mkdir -p tmp
work=$(mktemp -d "$root/tmp/thunderbird-test.XXXXXX")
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

version=$(awk '$1 !~ /^#/ && $2 == "thunderbird" { print $3 }' \
	"$port/packages.list")
patches() {
	top=thunderbird-$version
	# Only the files the patches change: the whole source is 5 GB.
	sed -n 's,^--- a/\([^	]*\).*,'"$top"'/\1,p' \
		"$port/patches/thunderbird"/*.patch | sort -u >"$work/changed"
	mkdir "$work/source"
	tar -xJf "$port/$top.tar.xz" -C "$work/source" -T "$work/changed" ||
		return 1
	for p in "$port/patches/thunderbird"/*.patch; do
		patch -d "$work/source/$top" -p1 -F0 \
			--no-backup-if-mismatch <"$p" || return 1
	done
}
if wanted patches; then
	if [ ! -f "$port/thunderbird-$version.tar.xz" ]; then
		echo "SKIP  patches of Thunderbird: no archive (ports/xorg/packages/fetch.sh)"
	else
		part "patches of Thunderbird $version" patches
	fi
fi

if wanted files; then
	if python3 -c 'import gi; gi.require_version("Gio", "2.0")
from gi.repository import Gio' 2>/dev/null &&
		[ -f build/xorg-sysroot/usr/share/mime/mime.cache ]; then
		part "mail, dates and contacts on the desktop" \
			python3 host/thunderbird/openers.py "$work/openers"
	else
		echo "SKIP  files on the desktop: no gi for Python or no MIME database in build/"
	fi
fi

desktop() {
	short=$package/shortcut.desktop
	if command -v desktop-file-validate >/dev/null; then
		desktop-file-validate "$entry" || return 1
	fi
	for line in Icon=thunderbird StartupWMClass=thunderbird \
		TryExec=thunderbird 'Exec=thunderbird %u' \
		'X-LikeOS-Attach=thunderbird --attach %F'; do
		grep -qxF "$line" "$entry" ||
			{ echo "$entry: no $line"; return 1; }
	done
	for line in Name=Thunderbird Icon=thunderbird Type=Link \
		URL=/usr/share/applications/thunderbird.desktop; do
		grep -qxF "$line" "$short" ||
			{ echo "$short: no $line"; return 1; }
	done
	for type in text/calendar text/vcard text/x-vcard; do
		grep -qxF "$type; thunderbird '%s'; test=test -x /usr/bin/thunderbird" \
			res/etc/mailcap || { echo "mailcap: no $type"; return 1; }
	done
}
wanted desktop && part "desktop entry, shortcut and mailcap" desktop

attach() {
	mkdir -p "$work/app/bin" "$work/app/thunderbird" "$work/files"
	cp "$port/thunderbird/bin/thunderbird" "$work/app/bin/"
	cat >"$work/app/thunderbird/thunderbird" <<-'EOF'
	#!/bin/sh
	echo "$MOZ_APP_LAUNCHER"
	[ $# = 0 ] || printf '%s\n' "$@"
	EOF
	chmod 755 "$work/app/thunderbird/thunderbird"
	ln -s ../app/bin/thunderbird "$work/files/link"
	python3 host/thunderbird/attach.py "$work/files"
}
wanted attach && part "files for a new message" attach

icons() {
	python3 "$package/draw-icons.py" --out "$work/drawn" || return 1
	diff -r "$work/drawn/icons" "$package/icons" &&
		cmp "$work/drawn/icon.png" "$package/icon.png" &&
		cmp "$work/drawn/icon-cde.png" "$package/icon-cde.png" || return 1
	for look in hicolor LikeOS-CDE; do
		for size in 16 22 24 32 48 64 96 128 256; do
			f=$package/icons/$look/${size}x$size/apps/thunderbird.png
			file "$f" | grep -q "PNG image data, $size x $size," ||
				{ echo "$f"; return 1; }
		done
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

whole() {
	bad=0
	for f in bin/thunderbird thunderbird/thunderbird thunderbird/libxul.so \
		thunderbird/librnp.so thunderbird/libnss3.so \
		thunderbird/libsoftokn3.so thunderbird/libfreeblpriv3.so \
		thunderbird/libotr.so thunderbird/omni.ja \
		thunderbird/dependentlibs.list LICENSE; do
		[ -e "$tree/$f" ] || { echo "$f is missing"; bad=1; }
	done
	# The certificates of the authorities are in the big library.
	grep -qa 'ISRG Root X1' "$tree/thunderbird/libxul.so" ||
		{ echo "no certificates of authorities"; bad=1; }
	# All of it goes into the package.
	for f in "$tree"/*; do
		grep -q "\"overlay:thunderbird-package/${f##*/}\"" \
			"$package/recipe.json" ||
			{ echo "${f##*/} is not in the recipe"; bad=1; }
	done
	# What the package manager does is not left to Thunderbird.
	for f in updater updater.ini update-settings.ini crashreporter \
		pingsender; do
		[ ! -e "$tree/thunderbird/$f" ] ||
			{ echo "$f does not belong there"; bad=1; }
	done
	find "$tree" -xtype l | grep . && bad=1
	find "$tree" -type l -lname '/*' | grep . && bad=1
	if grep -rlIF "$root" "$tree" ||
		find "$tree" -name '*.ja' -exec grep -laF "$root" {} + |
			grep .; then
		echo "these name a directory of this machine"
		bad=1
	fi
	return $bad
}
if wanted tree; then
	if [ -d "$tree/thunderbird" ]; then
		part "the tree of the package" whole
	else
		echo "SKIP  the tree of the package: Thunderbird is not built"
	fi
fi

[ "$failed" = 0 ] && echo "host/test-thunderbird.sh: all passed"
exit "$failed"

#!/bin/sh
# Tests of the GIMP port on the build host.
#
#   1. LikeOS's patches fit the GIMP, babl and others of packages.list, without
#      moving them to another place;
#   2. the script that writes where a program finds the package's libraries;
#   3. files: XCF files open in GIMP from the desktop, and photos still in the
#      program they had;
#   4. the tree the package is made of: every library is there, the icons are,
#      in both looks, every program loads libgimp-libc.so first, and nothing
#      names a directory of this machine.
#
# What is not there is skipped and said so.
#
#   host/test-gimp.sh [patches] [runpath] [files] [tree]
#
# Copyright (C) 2026 The LikeOS Project

set -u

cd "$(dirname "$0")/.." || exit 1
root=$(pwd)
port="$root/ports/xorg/packages"
tree="$port/.sysroot/gimp-package"
want=${*:-patches runpath files tree}
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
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

patches() {
	version=$(awk -v n="$1" '$1 !~ /^#/ && $2 == n { print $3 }' \
		"$port/packages.list")
	mkdir "$work/$1"
	tar -xf "$(ls "$port/$1-$version".tar.*)" -C "$work/$1" || return 1
	set -- "$1" "$work/$1"/*/
	[ $# = 2 ] || return 1
	for p in "$port/patches/$1"/*.patch; do
		patch -d "$2" -p1 -F0 --no-backup-if-mismatch <"$p" ||
			return 1
	done
}
if wanted patches; then
	for name in appstream babl libfyaml gimp; do
		if ls "$port/$name"-[0-9]*.tar.* >/dev/null 2>&1; then
			part "patches of $name" patches $name
		else
			echo "SKIP  patches of $name: no archive (ports/xorg/packages/fetch.sh)"
		fi
	done
fi

runpath() {
	t="$work/tree"
	room=-Wl,-rpath,/likeos-runpath-of-the-package
	mkdir -p "$t/bin" "$t/lib/deep/er/still/here" || return 1
	echo 'int seven(void) { return 7; }' >"$work/lib.c"
	echo 'int seven(void); int main(void) { return seven() - 7; }' \
		>"$work/main.c"
	cc -shared -fPIC -Wl,-soname,libseven.so $room \
		-o "$t/lib/libseven.so" "$work/lib.c" &&
		cc -Wl,-rpath,/lib $room -o "$t/bin/seven" "$work/main.c" \
			-L"$t/lib" -lseven &&
		cp "$t/bin/seven" "$t/lib/deep/er/still/here/" &&
		ln -s seven "$t/bin/link" && echo text >"$t/bin/text" || return 1
	! "$t/bin/seven" 2>/dev/null || return 1
	python3 -I "$port/gimp/set_runpath.py" "$t" &&
		"$t/bin/seven" && "$t/lib/deep/er/still/here/seven" || return 1
	readelf -d "$t/lib/libseven.so" | grep -q 'runpath: \[$ORIGIN\]' || return 1
	# Once more finds no room, and says so.
	! python3 -I "$port/gimp/set_runpath.py" "$t"
}
wanted runpath && part "the place of the libraries" runpath

opens() {
	env PATH="$work/bin:$PATH" LC_ALL=C HOME="$work/user" \
		XDG_CONFIG_HOME="$work/user" XDG_CONFIG_DIRS="$work/none" \
		XDG_DATA_HOME="$work/user" XDG_DATA_DIRS="$work/share" \
		XDG_CURRENT_DESKTOP= gio mime "$1" |
		sed -n '1s/^Default .*: //p'
}
files() {
	viewer=likeos-imageviewer.desktop
	photocraft=ai.storyteller.photocraft.desktop
	pdf=ai.storyteller.pdfcraft.desktop
	apps="$work/share/applications"
	mkdir -p "$apps" "$work/bin" "$work/user"
	for program in imageviewer gimp photocraft pdfcraft; do
		printf '#!/bin/sh\n' >"$work/bin/$program"
		chmod +x "$work/bin/$program"
	done
	cp res/xorg/applications/mimeapps.list \
		"$tree/share/applications/gimp.desktop" \
		"packages/photocraft/$photocraft" "packages/pdfcraft/$pdf" \
		"user/bin/shell/likeos-imageviewer/data/$viewer" "$apps/"
	sed -i -e 's/^Exec=.*/Exec=imageviewer %F/' -e '/^TryExec=/d' "$apps/$viewer"
	update-desktop-database "$apps" || return 1
	for pair in image/x-xcf=gimp.desktop application/pdf=$pdf \
		image/png=$viewer image/jpeg=$viewer image/gif=$viewer \
		image/webp=$viewer image/tiff=$viewer image/bmp=$viewer; do
		[ "$(opens "${pair%%=*}")" = "${pair#*=}" ] || {
			echo "${pair%%=*} opens in $(opens "${pair%%=*}")"
			return 1
		}
	done
	# Without GIMP the next one that knows them.
	rm "$work/bin/gimp" "$apps/gimp.desktop"
	update-desktop-database "$apps"
	[ "$(opens image/x-xcf)" = $photocraft ]
}
if wanted files; then
	if [ ! -d "$tree" ]; then
		echo "SKIP  files on the desktop: GIMP is not built"
	elif command -v gio >/dev/null &&
		command -v update-desktop-database >/dev/null; then
		part "files on the desktop" files
	else
		echo "SKIP  files on the desktop: no gio or update-desktop-database"
	fi
fi

whole() {
	bad=0
	for so in $(find "$tree" -type f \( -name '*.so*' -o -perm -u+x \) \
		-exec readelf -d {} + 2>/dev/null |
		sed -n 's/.*(NEEDED).*\[\(.*\)\]/\1/p' | sort -u); do
		[ -e "$tree/lib/$so" ] || [ -e "build/xorg-sysroot/usr/lib/$so" ] ||
			[ -e "build/$so" ] || { echo "$so is missing"; bad=1; }
	done
	if find "$tree" -type f -exec readelf -d {} + 2>/dev/null |
		grep 'likeos-runpath-of-the-package'; then
		bad=1
	fi
	# The loader is to find what gimp/libc.c is about there, not in the C
	# library: every program names that library first.
	for f in $(find "$tree" -type f -perm -u+x); do
		readelf -lW "$f" 2>/dev/null | grep -q INTERP || continue
		[ "$(readelf -dW "$f" | sed -n 's/.*(NEEDED).*\[\(.*\)\]/\1/p' |
			head -1)" = libgimp-libc.so ] ||
			{ echo "$f: libgimp-libc.so is not first"; bad=1; }
	done
	for look in hicolor LikeOS-CDE; do
		for size in 16 24 32 48 64 128 256; do
			f="$tree/share/icons/$look/${size}x$size/apps/gimp.png"
			[ -f "$f" ] || { echo "$f is missing"; bad=1; }
		done
	done
	# Programs and libraries do; lpkg-build.py takes that out.
	if grep -rlIF "$root" "$tree"; then
		bad=1
	fi
	return $bad
}
if wanted tree; then
	if [ -d "$tree" ]; then
		part "the tree of the package" whole
	else
		echo "SKIP  the tree of the package: GIMP is not built"
	fi
fi

[ "$failed" = 0 ] && echo "host/test-gimp.sh: all passed"
exit "$failed"

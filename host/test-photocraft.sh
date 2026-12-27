#!/bin/sh
# Tests of the PhotoCraft port on the build host.
#
#   1. every place LikeOS changes in the PhotoCraft of packages.list is there,
#      and one that is missing stops the build;
#   2. the program that shows the desktop's dialogs, without a screen;
#   3. files: what the Image Viewer cannot show opens in it from the desktop,
#      and pictures still in the Image Viewer;
#   4. pictures: opened, changed and saved by a PhotoCraft that runs on this
#      machine: one compiled for it from the same tree with PHOTOCRAFT_HOST=1
#      (ports/xorg/packages/photocraft/build.sh), or the one PHOTOCRAFT_CLI
#      names;
#   5. what LikeOS adds to the window: its colours are readable, by the tests
#      PhotoCraft has for its own.  Needs the compiled one as well.  Takes some
#      minutes the first time: the tests of PhotoCraft's window are compiled.
#
# What is not there is skipped and said so.
#
#   host/test-photocraft.sh [places] [helper] [files] [pictures] [window]
#
# Copyright (C) 2026 The LikeOS Project

set -u

cd "$(dirname "$0")/.." || exit 1
root=$(pwd)
port="$root/ports/xorg/packages"
version=$(awk '$1 !~ /^#/ && $2 == "photocraft" { print $3 }' "$port/packages.list")
tree=${PHOTOCRAFT_TREE:-$port/photocraft-$version}
want=${*:-places helper files pictures window}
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

places() {
	mkdir "$work/tree"
	tar -xzf "$port/photocraft-$version.tar.gz" -C "$work/tree" \
		--strip-components=1 &&
		python3 "$port/photocraft/adapt.py" --check "$work/tree" || return 1
	sed -i 's/fn from(palette: Palette)/fn made_from(palette: Palette)/' \
		"$work/tree/crates/ui-egui/src/theme.rs"
	! python3 "$port/photocraft/adapt.py" --check "$work/tree"
}
if wanted places; then
	if [ -f "$port/photocraft-$version.tar.gz" ]; then
		part "places in PhotoCraft $version" places
	else
		echo "SKIP  places in PhotoCraft: no archive (ports/xorg/packages/fetch.sh)"
	fi
fi

helper() {
	cc -O1 -g -Wall -Wextra -Werror -o "$work/helper" \
		"$port/photocraft/desktop-helper.c" \
		$(pkg-config --cflags --libs gtk+-3.0 x11) || return 1
	# No screen for a dialog: an error, not a choice (0) or none (1).
	env -u DISPLAY GDK_BACKEND=x11 HOME="$work" "$work/helper" \
		--file-selection --file-filter "Pictures | *.psd"
	[ $? = 2 ]
}
if wanted helper; then
	if pkg-config --exists gtk+-3.0 x11 2>/dev/null; then
		part "the desktop helper" helper
	else
		echo "SKIP  the desktop helper: no GTK 3 for this machine"
	fi
fi

opens() {
	env PATH="$work/bin:$PATH" LC_ALL=C HOME="$work/user" \
		XDG_CONFIG_HOME="$work/user" XDG_CONFIG_DIRS="$work/none" \
		XDG_DATA_HOME="$work/user" XDG_DATA_DIRS="$work/share" \
		XDG_CURRENT_DESKTOP= gio mime "$1" |
		sed -n '1s/^Default .*: //p'
}
files() {
	entry=ai.storyteller.photocraft.desktop
	apps="$work/share/applications"
	viewer=$(sed -n 's/^image\/jpeg=\([^;]*\).*/\1/p' \
		res/xorg/applications/mimeapps.list | head -1)
	[ -n "$viewer" ] || return 1
	mkdir -p "$apps" "$work/bin" "$work/user"
	for program in viewer photocraft; do
		printf '#!/bin/sh\n' >"$work/bin/$program"
		chmod +x "$work/bin/$program"
	done
	cp res/xorg/applications/mimeapps.list "packages/photocraft/$entry" \
		"$apps/"
	printf '[Desktop Entry]\nType=Application\nName=V\nExec=viewer %%F\n' \
		>"$apps/$viewer"
	update-desktop-database "$apps" || return 1
	for type in $(sed -n 's/^MimeType=//p' "$apps/$entry" | tr ';' ' '); do
		program=$entry
		! grep -q "^$type=" res/xorg/applications/mimeapps.list ||
			program=$viewer
		[ "$(opens "$type")" = "$program" ] ||
			{ echo "$type opens in $(opens "$type")"; return 1; }
	done
}
if wanted files; then
	if command -v gio >/dev/null &&
		command -v update-desktop-database >/dev/null; then
		part "files on the desktop" files
	else
		echo "SKIP  files on the desktop: no gio or update-desktop-database"
	fi
fi

cli=${PHOTOCRAFT_CLI:-$tree/.likeos-host/release/photocraft-cli}
if wanted pictures; then
	if [ -x "$cli" ]; then
		part "pictures" python3 -I host/photocraft/pictures_test.py "$cli"
	else
		echo "SKIP  pictures: no PhotoCraft for this machine"
	fi
fi

toolchain=$(ls -d "$root"/ports/xorg/chromium/chromium-*/third_party/rust-toolchain 2>/dev/null | head -1)
# PhotoCraft's tests of its window take more memory to compile than this machine
# may have.  Those of the colours are all that is wanted: the others are left
# out of a copy of the sources, which takes their place for this build alone.
window() (
	fonts=$(ls -d "$port"/fonts-photocraft-*/ | head -1)
	i18n=$(ls -d "$port"/i18n-photocraft-*/ | head -1)
	src="$tree/crates/ui-egui/src"
	cp -a "$src" "$work/src" &&
		grep -rlE '\[test\]|cfg\(((not|all)\()?test\b' "$work/src" |
		grep -vE '/src/((likeos_)?theme|theme/tests)\.rs$' |
		xargs -d '\n' sed -i -e 's/#\[cfg(test)\]/#[cfg(any())]/' \
			-e 's/#\[test\]/#[cfg(any())]/' \
			-e 's/#\[cfg(all(test,/#[cfg(all(any(),/' \
			-e 's/#\[cfg(not(test))\]/#[cfg(all())]/' || return 1
	cd "$tree" && RUSTC_BOOTSTRAP=1 PATH="$toolchain/bin:$PATH" \
		CARGO_HOME="$port/.cargo" CARGO_TARGET_DIR="$tree/.likeos-host" \
		CRAFT_FONTS_DIR="${fonts%/}" CRAFT_FONTS_REQUIRED=1 \
		CRAFT_I18N_DIR="${i18n%/}" CRAFT_I18N_REQUIRED=1 \
		CARGO_PROFILE_RELEASE_LTO=off CARGO_PROFILE_RELEASE_OPT_LEVEL=1 \
		bwrap --dev-bind / / --bind "$work/src" "$src" --chdir "$tree" \
		cargo --config .cargo/likeos.toml test --locked --release \
			-j "${PHOTOCRAFT_JOBS:-1}" -p photocraft-ui-egui --lib -- \
			theme::
)
if wanted window; then
	if [ -d "$tree/.likeos-host" ] && [ -x "$toolchain/bin/cargo" ] &&
		command -v bwrap >/dev/null; then
		part "LikeOS in the window" window
	else
		echo "SKIP  LikeOS in the window: no PhotoCraft for this machine, or no bwrap"
	fi
fi

[ "$failed" = 0 ] && echo "host/test-photocraft.sh: all passed"
exit "$failed"

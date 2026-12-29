#!/bin/sh
# Tests of the EffectCraft port on the build host.
#
#   1. every place LikeOS changes in the EffectCraft of packages.list is there,
#      and one that is missing stops the build;
#   2. the program that shows the desktop's dialogs, without a screen;
#   3. files: projects open in it from the desktop, videos still in the Media
#      Player and pictures in the Image Viewer;
#   4. effects: put together and exported by an EffectCraft that runs on this
#      machine: one compiled for it from the same tree with EFFECTCRAFT_HOST=1
#      (ports/xorg/packages/effectcraft/build.sh), or the one EFFECTCRAFT_CLI
#      names;
#   5. what LikeOS adds to the window: its colours are readable, by the tests
#      EffectCraft has for its own.  Needs the compiled one as well.  Takes some
#      minutes the first time: the tests of EffectCraft's window are compiled.
#
# What is not there is skipped and said so.
#
#   host/test-effectcraft.sh [places] [helper] [files] [effects] [window]
#
# Copyright (C) 2026 The LikeOS Project

set -u

cd "$(dirname "$0")/.." || exit 1
root=$(pwd)
port="$root/ports/xorg/packages"
version=$(awk '$1 !~ /^#/ && $2 == "effectcraft" { print $3 }' "$port/packages.list")
tree=${EFFECTCRAFT_TREE:-$port/effectcraft-$version}
want=${*:-places helper files effects window}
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
	tar -xzf "$port/effectcraft-$version.tar.gz" -C "$work/tree" \
		--strip-components=1 &&
		python3 "$port/effectcraft/adapt.py" --check "$work/tree" || return 1
	sed -i 's/ThemeKind::Light => Tokens/ThemeKind::Light => dark/' \
		"$work/tree/crates/ui-egui/src/theme.rs"
	! python3 "$port/effectcraft/adapt.py" --check "$work/tree"
}
if wanted places; then
	if [ -f "$port/effectcraft-$version.tar.gz" ]; then
		part "places in EffectCraft $version" places
	else
		echo "SKIP  places in EffectCraft: no archive (ports/xorg/packages/fetch.sh)"
	fi
fi

helper() {
	cc -O1 -g -Wall -Wextra -Werror -o "$work/helper" \
		"$port/effectcraft/desktop-helper.c" \
		$(pkg-config --cflags --libs gtk+-3.0 x11) || return 1
	# No screen for a dialog: an error, not a choice (0) or none (1).
	env -u DISPLAY GDK_BACKEND=x11 HOME="$work" "$work/helper" \
		--file-selection --file-filter "EffectCraft Project | *.ecproj *.ecprojx"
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
	entry=ai.storyteller.effectcraft.desktop
	apps="$work/share/applications"
	mkdir -p "$apps" "$work/share/mime/packages" "$work/bin" "$work/user"
	for program in mediaplayer imageviewer effectcraft; do
		printf '#!/bin/sh\n' >"$work/bin/$program"
		chmod +x "$work/bin/$program"
	done
	cp res/xorg/applications/mimeapps.list "packages/effectcraft/$entry" \
		user/bin/shell/likeos-mediaplayer/data/mediaplayer.desktop \
		user/bin/shell/likeos-imageviewer/data/likeos-imageviewer.desktop \
		"$apps/"
	sed -i -e 's/^Exec=.*/Exec=mediaplayer %F/' -e '/^TryExec=/d' \
		"$apps/mediaplayer.desktop"
	sed -i -e 's/^Exec=.*/Exec=imageviewer %F/' -e '/^TryExec=/d' \
		"$apps/likeos-imageviewer.desktop"
	update-desktop-database "$apps" || return 1
	for type in $(sed -n 's/^MimeType=//p' "$apps/$entry" | tr ';' ' '); do
		case $type in
		video/*) program=mediaplayer.desktop ;;
		image/*) program=likeos-imageviewer.desktop ;;
		*) program=$entry ;;
		esac
		[ "$(opens "$type")" = "$program" ] ||
			{ echo "$type opens in $(opens "$type")"; return 1; }
	done
	command -v update-mime-database >/dev/null || return 0
	cp packages/effectcraft/effectcraft.xml "$work/share/mime/packages/"
	XDG_DATA_HOME="$work/user" update-mime-database "$work/share/mime" &&
		grep -q '^50:application/x-effectcraft:\*\.ecproj$' \
			"$work/share/mime/globs2" &&
		grep -q '^50:application/x-effectcraft+xml:\*\.ecprojx$' \
			"$work/share/mime/globs2"
}
if wanted files; then
	if command -v gio >/dev/null &&
		command -v update-desktop-database >/dev/null; then
		part "files on the desktop" files
	else
		echo "SKIP  files on the desktop: no gio or update-desktop-database"
	fi
fi

cli=${EFFECTCRAFT_CLI:-$tree/.likeos-host/release/effectcraft-cli}
if wanted effects; then
	if [ -x "$cli" ]; then
		part "effects" python3 -I host/effectcraft/effects_test.py "$cli"
	else
		echo "SKIP  effects: no EffectCraft for this machine"
	fi
fi

toolchain=$(ls -d "$root"/ports/xorg/chromium/chromium-*/third_party/rust-toolchain 2>/dev/null | head -1)
# EffectCraft's tests of its window take more memory to compile than this machine
# may have.  Those of the colours are all that is wanted: the others are left
# out of a copy of the sources, which takes their place for this build alone.
window() (
	src="$tree/crates/ui-egui/src"
	cp -a "$src" "$work/src" &&
		grep -rlE '\[test\]|cfg\(((not|all)\()?test\b' "$work/src" |
		grep -vE '/src/((likeos_)?theme)\.rs$' |
		xargs -d '\n' sed -i -e 's/#\[cfg(test)\]/#[cfg(any())]/' \
			-e 's/#\[test\]/#[cfg(any())]/' \
			-e 's/#\[cfg(all(test,/#[cfg(all(any(),/' \
			-e 's/#\[cfg(not(test))\]/#[cfg(all())]/' || return 1
	# The window is linked with this machine's sound library, which may be
	# here without the files that programs are compiled with.
	if ! pkg-config --exists alsa; then
		lib=$(/sbin/ldconfig -p | sed -n 's/.*libasound\.so\.2 (.*x86-64.*=> //p' | head -1)
		[ -n "$lib" ] || { echo "no libasound.so.2 here"; return 1; }
		mkdir "$work/alsa" && ln -s "$lib" "$work/alsa/libasound.so" || return 1
		printf 'Name: alsa\nDescription: sound library\nVersion: 1.2\nLibs: -L%s -lasound\n' \
			"$work/alsa" >"$work/alsa/alsa.pc"
		export PKG_CONFIG_PATH="$work/alsa"
	fi
	cd "$tree" && RUSTC_BOOTSTRAP=1 PATH="$toolchain/bin:$PATH" \
		CARGO_HOME="$port/.cargo" CARGO_TARGET_DIR="$tree/.likeos-host" \
		CARGO_PROFILE_RELEASE_LTO=off CARGO_PROFILE_RELEASE_OPT_LEVEL=1 \
		bwrap --dev-bind / / --bind "$work/src" "$src" --chdir "$tree" \
		cargo --config .cargo/likeos.toml test --locked --release \
			-j "${EFFECTCRAFT_JOBS:-1}" -p effectcraft-ui-egui --lib -- \
			theme::
)
if wanted window; then
	if [ -d "$tree/.likeos-host" ] && [ -x "$toolchain/bin/cargo" ] &&
		command -v bwrap >/dev/null; then
		part "LikeOS in the window" window
	else
		echo "SKIP  LikeOS in the window: no EffectCraft for this machine, or no bwrap"
	fi
fi

[ "$failed" = 0 ] && echo "host/test-effectcraft.sh: all passed"
exit "$failed"

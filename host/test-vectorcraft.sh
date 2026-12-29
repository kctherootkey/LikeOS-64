#!/bin/sh
# Tests of the VectorCraft port on the build host.
#
#   1. every place LikeOS changes in the VectorCraft of packages.list is there,
#      and one that is missing stops the build;
#   2. the program that shows the desktop's dialogs, without a screen;
#   3. files: drawings open in it from the desktop, and photos and PDF files
#      still in the programs they had;
#   4. colours: what LikeOS adds is readable, by the pairs of colours
#      VectorCraft checks its own themes with.  Compiles only the library of
#      themes, in less than a minute;
#   5. drawings: made, saved, opened and exported by a VectorCraft that runs on
#      this machine: one compiled for it from the same tree with
#      VECTORCRAFT_HOST=1 (ports/xorg/packages/vectorcraft/build.sh), or the one
#      VECTORCRAFT_CLI names.
#
# What is not there is skipped and said so.
#
#   host/test-vectorcraft.sh [places] [helper] [files] [colours] [drawings]
#
# Copyright (C) 2026 The LikeOS Project

set -u

cd "$(dirname "$0")/.." || exit 1
root=$(pwd)
port="$root/ports/xorg/packages"
version=$(awk '$1 !~ /^#/ && $2 == "vectorcraft" { print $3 }' "$port/packages.list")
tree=${VECTORCRAFT_TREE:-$port/vectorcraft-$version}
want=${*:-places helper files colours drawings}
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
	tar -xzf "$port/vectorcraft-$version.tar.gz" -C "$work/tree" \
		--strip-components=1 &&
		python3 "$port/vectorcraft/adapt.py" --check "$work/tree" || return 1
	sed -i 's/RootEnv::new()\.theme(/RootEnv::of(/' \
		"$work/tree/crates/ui-egui/src/app.rs"
	! python3 "$port/vectorcraft/adapt.py" --check "$work/tree"
}
if wanted places; then
	if [ -f "$port/vectorcraft-$version.tar.gz" ]; then
		part "places in VectorCraft $version" places
	else
		echo "SKIP  places in VectorCraft: no archive (ports/xorg/packages/fetch.sh)"
	fi
fi

helper() {
	cc -O1 -g -Wall -Wextra -Werror -o "$work/helper" \
		"$port/vectorcraft/desktop-helper.c" \
		$(pkg-config --cflags --libs gtk+-3.0 x11) || return 1
	# No screen for a dialog: an error, not a choice (0) or none (1).
	env -u DISPLAY GDK_BACKEND=x11 HOME="$work" "$work/helper" \
		--file-selection --file-filter "Drawings | *.svg"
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
	entry=ai.storyteller.vectorcraft.desktop
	viewer=likeos-imageviewer.desktop
	pdf=ai.storyteller.pdfcraft.desktop
	apps="$work/share/applications"
	mkdir -p "$apps" "$work/share/mime/packages" "$work/bin" "$work/user"
	for program in imageviewer pdfcraft vectorcraft; do
		printf '#!/bin/sh\n' >"$work/bin/$program"
		chmod +x "$work/bin/$program"
	done
	cp res/xorg/applications/mimeapps.list "packages/vectorcraft/$entry" \
		"packages/pdfcraft/$pdf" \
		"user/bin/shell/likeos-imageviewer/data/$viewer" "$apps/"
	sed -i -e 's/^Exec=.*/Exec=imageviewer %F/' -e '/^TryExec=/d' "$apps/$viewer"
	update-desktop-database "$apps" || return 1
	for type in $(sed -n 's/^MimeType=//p' "$apps/$entry" | tr ';' ' '); do
		case $type in
		application/pdf) program=$pdf ;;
		*) program=$entry
			! grep -q "^MimeType.*[=;]$type;" "$apps/$viewer" ||
				program=$viewer ;;
		esac
		[ "$(opens "$type")" = "$program" ] ||
			{ echo "$type opens in $(opens "$type")"; return 1; }
	done
	for type in image/png image/jpeg image/gif image/webp; do
		[ "$(opens "$type")" = "$viewer" ] ||
			{ echo "$type opens in $(opens "$type")"; return 1; }
	done
	[ "$(opens image/svg+xml)" = "$entry" ] || return 1
	command -v update-mime-database >/dev/null || return 0
	cp packages/vectorcraft/vectorcraft.xml "$work/share/mime/packages/"
	XDG_DATA_HOME="$work/user" update-mime-database "$work/share/mime" &&
		grep -q '^50:application/x-vectorcraft:\*\.vectorcraft$' \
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

toolchain=$(ls -d "$root"/ports/xorg/chromium/chromium-*/third_party/rust-toolchain 2>/dev/null | head -1)
vendor="$tree/.likeos-vendor"
# The file with the colours needs nothing of VectorCraft but the library of
# themes, so it is compiled with that alone.
colours() (
	theme=$(sed -n 's/^craft-theme = //p' "$tree/Cargo.toml")
	mkdir -p "$work/colours/src" "$work/colours/.cargo" "$work/colours/craft/src"
	cd "$work/colours" || return 1
	cp "$port/vectorcraft/likeos_theme.rs" src/
	cp "$tree/Cargo.lock" .
	echo 'pub mod likeos_theme;' >src/lib.rs
	echo 'pub use craft_theme as theme;' >craft/src/lib.rs
	for package in colours craft; do
		printf '[package]\nname = "%s"\nversion = "1.0.0"\nedition = "2024"\n\n[dependencies]\n' \
			$package >"$package.toml"
	done
	{
		cat colours.toml
		printf 'craft = { path = "craft" }\nlog = "0.4"\nserde_json = "1"\n'
	} >Cargo.toml
	{ cat craft.toml; echo "craft-theme = $theme"; } >craft/Cargo.toml
	sed "s|^directory = .*|directory = \"$vendor\"|" "$tree/.likeos-vendor.toml" \
		>.cargo/config.toml
	RUSTC_BOOTSTRAP=1 PATH="$toolchain/bin:$PATH" CARGO_HOME="$work/colours/home" \
		CARGO_TARGET_DIR="$tree/.likeos-colours" \
		cargo test --offline -j "${VECTORCRAFT_JOBS:-2}" --lib
)
if wanted colours; then
	if [ -f "$vendor/.vectorcraft-adapted" ] && [ -x "$toolchain/bin/cargo" ]; then
		part "the colours of LikeOS" colours
	else
		echo "SKIP  the colours of LikeOS: VectorCraft's crates are not here"
	fi
fi

cli=${VECTORCRAFT_CLI:-$tree/.likeos-host/release/vectorcraft-cli}
if wanted drawings; then
	if [ -x "$cli" ]; then
		part "drawings" python3 -I host/vectorcraft/drawings_test.py "$cli"
	else
		echo "SKIP  drawings: no VectorCraft for this machine"
	fi
fi

[ "$failed" = 0 ] && echo "host/test-vectorcraft.sh: all passed"
exit "$failed"

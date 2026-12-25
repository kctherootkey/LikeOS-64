#!/bin/sh
# Tests of the PdfCraft port on the build host.
#
#   1. the script that fits PdfCraft into LikeOS: every place it changes in the
#      PdfCraft of packages.list is there, one that is missing stops the
#      build, and of the crate that is there twice one is left;
#   2. the colours of LikeOS: every pair of text and background PdfCraft cares
#      about is readable.  Needs the port's crates (build.sh pdfcraft);
#   3. the program that shows the desktop's dialogs, without a screen;
#   4. which program opens a PDF, with the package and without it;
#   5. documents: shown, searched, changed, filled in, signed, protected, saved
#      and read again, by a PdfCraft that runs on this machine: one compiled
#      for it from the same tree with PDFCRAFT_HOST=1
#      (ports/xorg/packages/pdfcraft/build.sh), or the one PDFCRAFT_CLI names.
#
# What is not there is skipped and said so.
#
#   host/test-pdfcraft.sh [places] [colours] [helper] [default] [documents]
#
# Copyright (C) 2026 The LikeOS Project

set -u

cd "$(dirname "$0")/.." || exit 1
root=$(pwd)
port="$root/ports/xorg/packages"
version=$(awk '$1 !~ /^#/ && $2 == "pdfcraft" { print $3 }' "$port/packages.list")
tree=${PDFCRAFT_TREE:-$port/pdfcraft-$version}
vendor=${PDFCRAFT_VENDOR:-$tree/.likeos-vendor}
entry=ai.storyteller.pdfcraft.desktop
want=${*:-places colours helper default documents}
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
		sed 's/^/      /' "$work/log" | tail -40
		failed=1
	fi
}

wanted() {
	case " $want " in *" $1 "*) return 0 ;; esac
	return 1
}

places() {
	mkdir "$work/tree"
	tar -xzf "$port/pdfcraft-$version.tar.gz" -C "$work/tree" \
		--strip-components=1 &&
		python3 "$port/pdfcraft/adapt.py" --check "$work/tree" &&
		python3 "$port/pdfcraft/adapt.py" --one-of-each "$work/tree" ||
		return 1
	[ "$(grep -c '^name = "winprint"$' "$work/tree/Cargo.lock")" -le 1 ] ||
		return 1
	commit=$(grep -A2 '^name = "winprint"$' "$work/tree/Cargo.lock" |
		sed -n 's/^source = .*#\(.*\)"$/\1/p')
	! grep -h '^winprint = ' "$work/tree"/crates/*/Cargo.toml |
		grep -v "$commit" || return 1
	sed -i 's/fn app_icon_png/fn picture/' \
		"$work/tree/apps/pdfcraft/src/main.rs"
	! python3 "$port/pdfcraft/adapt.py" --check "$work/tree"
}
if wanted places; then
	if [ -f "$port/pdfcraft-$version.tar.gz" ]; then
		part "places in PdfCraft $version" places
	else
		echo "SKIP  places in PdfCraft: no archive (ports/xorg/packages/fetch.sh)"
	fi
fi

toolchain=$(ls -d "$root"/ports/xorg/chromium/chromium-*/third_party/rust-toolchain 2>/dev/null | head -1)
colours() (
	git=$(grep -A2 '^name = "craft-theme"$' "$tree/Cargo.lock" | grep -m1 -oE \
		'https://github.com/storytold/craft-libs\?rev=[0-9a-f]+')
	cp -R host/wordcraft/colours "$work/" &&
		cp "$tree/Cargo.lock" "$work/colours/" &&
		sed -i "s|@CRAFT@|git = \"${git%%\?*}\", rev = \"${git##*=}\"|" \
			"$work/colours/craft/Cargo.toml" &&
		mkdir "$work/colours/.cargo" &&
		sed "s|^directory = .*|directory = \"$vendor\"|" \
			"$tree/.likeos-vendor.toml" >"$work/colours/.cargo/config.toml" &&
		cd "$work/colours" &&
		RUSTC_BOOTSTRAP=1 PATH="$toolchain/bin:$PATH" \
		CARGO_HOME="$work/cargo" CARGO_TARGET_DIR="$work/target" \
		LIKEOS_THEME_RS="$port/pdfcraft/likeos_theme.rs" \
			cargo test --offline
)
if wanted colours; then
	if [ -d "$vendor" ] && [ -x "$toolchain/bin/cargo" ]; then
		part "the colours of LikeOS" colours
	else
		echo "SKIP  the colours of LikeOS: no crates (ports/xorg/packages/build.sh pdfcraft)"
	fi
fi

helper() {
	cc -O1 -g -Wall -Wextra -Werror -o "$work/helper" \
		"$port/pdfcraft/desktop-helper.c" \
		$(pkg-config --cflags --libs gtk+-3.0 x11) || return 1
	# No screen for a dialog: an error, not a choice (0) or none (1).
	env -u DISPLAY GDK_BACKEND=x11 HOME="$work" "$work/helper" \
		--file-selection --file-filter "PDF | *.pdf"
	[ $? = 2 ]
}
if wanted helper; then
	if pkg-config --exists gtk+-3.0 x11 2>/dev/null; then
		part "the desktop helper" helper
	else
		echo "SKIP  the desktop helper: no GTK 3 for this machine"
	fi
fi

opens_pdf() {
	env PATH="$work/bin:$PATH" LC_ALL=C HOME="$work/user" \
		XDG_CONFIG_HOME="$work/user" XDG_CONFIG_DIRS="$work/none" \
		XDG_DATA_HOME="$work/user" XDG_DATA_DIRS="$work/share" \
		XDG_CURRENT_DESKTOP= gio mime application/pdf |
		sed -n '1s/^Default .*: //p'
}
default() {
	apps="$work/share/applications"
	mkdir -p "$apps" "$work/bin" "$work/user"
	for program in chromium pdfcraft; do
		printf '#!/bin/sh\n' >"$work/bin/$program"
		chmod +x "$work/bin/$program"
	done
	cp res/xorg/applications/mimeapps.list "$apps/"
	printf '[Desktop Entry]\nType=Application\nName=C\nExec=chromium %%U\n' \
		>"$apps/chromium.desktop"
	[ "$(opens_pdf)" = chromium.desktop ] || return 1
	cp "packages/pdfcraft/$entry" "$apps/"
	[ "$(opens_pdf)" = "$entry" ] || return 1
	rm "$apps/$entry"
	[ "$(opens_pdf)" = chromium.desktop ] || return 1
	# And for attachments in Claws Mail, where the first line whose test
	# succeeds counts.
	for type in application/pdf application/x-pdf; do
		grep "^$type;" res/etc/mailcap | head -1 | grep -q \
			"; pdfcraft '%s'; test=test -x /usr/bin/pdfcraft\$" || return 1
		grep "^$type;" res/etc/mailcap | sed -n 2p |
			grep -q "; chromium '%s';" || return 1
	done
}
if wanted default; then
	if command -v gio >/dev/null 2>&1; then
		part "the program for PDF files" default
	else
		echo "SKIP  the program for PDF files: no gio on this machine"
	fi
fi

cli=${PDFCRAFT_CLI:-$tree/.likeos-host/release/pdfcraft-cli}
if wanted documents; then
	if [ -x "$cli" ]; then
		part "documents" python3 -I host/pdfcraft/documents_test.py "$cli"
	else
		echo "SKIP  documents: no PdfCraft for this machine"
	fi
fi

[ "$failed" = 0 ] && echo "host/test-pdfcraft.sh: all passed"
exit "$failed"

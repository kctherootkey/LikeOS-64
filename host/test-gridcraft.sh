#!/bin/sh
# Tests of the GridCraft port on the build host.
#
#   1. every place LikeOS changes in the GridCraft of packages.list is there,
#      and one that is missing stops the build;
#   2. the program that shows the desktop's dialogs, without a screen;
#   3. workbooks: made, calculated, changed, saved and read again as .xlsx and
#      other formats by a GridCraft compiled for this machine from the same
#      tree.  Needs GRIDCRAFT_HOST=1 (ports/xorg/packages/gridcraft/build.sh);
#   4. what LikeOS adds to the window: every pair of text and background
#      GridCraft cares about is readable in the colours of LikeOS, and nothing
#      typed is lost.  Needs the same.  Takes some minutes the first time: the
#      tests of GridCraft's window are compiled for it;
#   5. attachments of its types open in it from Claws Mail.
#
# What is not there is skipped and said so.
#
#   host/test-gridcraft.sh [places] [helper] [attachments] [workbooks] [window]
#
# Copyright (C) 2026 The LikeOS Project

set -u

cd "$(dirname "$0")/.." || exit 1
root=$(pwd)
port="$root/ports/xorg/packages"
version=$(awk '$1 !~ /^#/ && $2 == "gridcraft" { print $3 }' "$port/packages.list")
tree=${GRIDCRAFT_TREE:-$port/gridcraft-$version}
want=${*:-places helper attachments workbooks window}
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
	tar -xzf "$port/gridcraft-$version.tar.gz" -C "$work/tree" \
		--strip-components=1 &&
		python3 "$port/gridcraft/adapt.py" --check "$work/tree" || return 1
	sed -i 's/pub fn light() -> Tokens/pub fn bright() -> Tokens/' \
		"$work/tree/crates/ui-egui/src/theme.rs"
	! python3 "$port/gridcraft/adapt.py" --check "$work/tree"
}
if wanted places; then
	if [ -f "$port/gridcraft-$version.tar.gz" ]; then
		part "places in GridCraft $version" places
	else
		echo "SKIP  places in GridCraft: no archive (ports/xorg/packages/fetch.sh)"
	fi
fi

helper() {
	cc -O1 -g -Wall -Wextra -Werror -o "$work/helper" \
		"$port/gridcraft/desktop-helper.c" \
		$(pkg-config --cflags --libs gtk+-3.0 x11) || return 1
	# No screen for a dialog: an error, not a choice (0) or none (1).
	env -u DISPLAY GDK_BACKEND=x11 HOME="$work" "$work/helper" \
		--file-selection --file-filter "Workbooks | *.xlsx"
	[ $? = 2 ]
}
if wanted helper; then
	if pkg-config --exists gtk+-3.0 x11 2>/dev/null; then
		part "the desktop helper" helper
	else
		echo "SKIP  the desktop helper: no GTK 3 for this machine"
	fi
fi

# An attachment in Claws Mail opens in the program: a rule for every type of
# its desktop entry, except text, which Claws gives to its editor.
attachments() {
	types=$(sed -n 's/^MimeType=//p' \
		packages/gridcraft/ai.storyteller.gridcraft.desktop | tr ';' '\n' |
		grep -v '^text/' | grep .) || return 1
	for type in $types; do
		grep -qxF "$type; gridcraft '%s'; test=test -x /usr/bin/gridcraft" \
			res/etc/mailcap || { echo "no rule for $type"; return 1; }
	done
}
if wanted attachments; then
	part "attachments in Claws Mail" attachments
fi

cli=${GRIDCRAFT_CLI:-$tree/.likeos-host/release/gridcraft-cli}
if wanted workbooks; then
	if [ -x "$cli" ]; then
		part "workbooks" python3 -I host/gridcraft/workbooks_test.py "$cli"
	else
		echo "SKIP  workbooks: no GridCraft for this machine"
	fi
fi

toolchain=$(ls -d "$root"/ports/xorg/chromium/chromium-*/third_party/rust-toolchain 2>/dev/null | head -1)
window() (
	fonts=$(ls -d "$port"/fonts-gridcraft-*/ | head -1)
	cd "$tree" && RUSTC_BOOTSTRAP=1 PATH="$toolchain/bin:$PATH" \
		CARGO_HOME="$port/.cargo" CARGO_TARGET_DIR="$tree/.likeos-host" \
		CRAFT_FONTS_DIR="${fonts%/}" CRAFT_FONTS_REQUIRED=1 \
		CARGO_PROFILE_RELEASE_LTO=off CARGO_PROFILE_RELEASE_OPT_LEVEL=1 \
		cargo --config .cargo/likeos.toml test --locked --release \
			-j "${GRIDCRAFT_JOBS:-1}" -p gridcraft-ui-egui --lib -- \
			likeos_ contrast_tests
)
if wanted window; then
	if [ -d "$tree/.likeos-host" ] && [ -x "$toolchain/bin/cargo" ]; then
		part "LikeOS in the window" window
	else
		echo "SKIP  LikeOS in the window: no GridCraft for this machine"
	fi
fi

[ "$failed" = 0 ] && echo "host/test-gridcraft.sh: all passed"
exit "$failed"

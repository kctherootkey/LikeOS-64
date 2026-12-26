#!/bin/sh
# Tests of the DeckCraft port on the build host.
#
#   1. every place LikeOS changes in the DeckCraft of packages.list is there,
#      and one that is missing stops the build;
#   2. the program that shows the desktop's dialogs, without a screen;
#   3. attachments of its types open in it from Claws Mail;
#   4. sound: the crate for LikeOS's audio service matches the header of the
#      library it calls;
#   5. presentations: made, shown, changed, saved and read again as .pptx and
#      other formats by a DeckCraft that runs on this machine: one compiled
#      for it from the same tree with DECKCRAFT_HOST=1
#      (ports/xorg/packages/deckcraft/build.sh), or the one DECKCRAFT_CLI
#      names;
#   6. what LikeOS adds to the window: its colours are readable, and it moves
#      by its title row.  Needs the
#      compiled one as well.  Takes some minutes the first time: the tests of
#      DeckCraft's window are compiled for it.
#
# What is not there is skipped and said so.
#
#   host/test-deckcraft.sh [places] [helper] [attachments] [sound]
#                             [presentations] [window]
#
# Copyright (C) 2026 The LikeOS Project

set -u

cd "$(dirname "$0")/.." || exit 1
root=$(pwd)
port="$root/ports/xorg/packages"
version=$(awk '$1 !~ /^#/ && $2 == "deckcraft" { print $3 }' "$port/packages.list")
tree=${DECKCRAFT_TREE:-$port/deckcraft-$version}
want=${*:-places helper attachments sound presentations window}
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
	tar -xzf "$port/deckcraft-$version.tar.gz" -C "$work/tree" \
		--strip-components=1 &&
		python3 "$port/deckcraft/adapt.py" --check "$work/tree" || return 1
	sed -i 's/pub fn light() -> Self/pub fn bright() -> Self/' \
		"$work/tree/crates/ui-egui/src/theme.rs"
	! python3 "$port/deckcraft/adapt.py" --check "$work/tree"
}
if wanted places; then
	if [ -f "$port/deckcraft-$version.tar.gz" ]; then
		part "places in DeckCraft $version" places
	else
		echo "SKIP  places in DeckCraft: no archive (ports/xorg/packages/fetch.sh)"
	fi
fi

helper() {
	cc -O1 -g -Wall -Wextra -Werror -o "$work/helper" \
		"$port/deckcraft/desktop-helper.c" \
		$(pkg-config --cflags --libs gtk+-3.0 x11) || return 1
	# No screen for a dialog: an error, not a choice (0) or none (1).
	env -u DISPLAY GDK_BACKEND=x11 HOME="$work" "$work/helper" \
		--file-selection --file-filter "Presentations | *.pptx"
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
		packages/deckcraft/ai.storyteller.deckcraft.desktop | tr ';' '\n' |
		grep -v '^text/' | grep .) || return 1
	for type in $types; do
		grep -qxF "$type; deckcraft '%s'; test=test -x /usr/bin/deckcraft" \
			res/etc/mailcap || { echo "no rule for $type"; return 1; }
	done
}
if wanted attachments; then
	part "attachments in Claws Mail" attachments
fi

# The numbers and structures in the crate are written down by hand: compare
# them with what the C compiler reads in the header.
sound() {
	crate=ports/xorg/packages/deckcraft/likeos-audio/src/lib.rs
	number() {
		sed -n "s/^const $1: u32 = \([0-9]*\);\$/\1/p" "$crate"
	}
	fields() {
		sed -n "/^struct $1 {/,/^}/s/^ *\([a-z_]*\): .*/\1/p" "$crate" |
			tr '\n' ' '
	}
	{
		echo '#include <audio/audio.h>'
		echo '#define SAME(a, b) _Static_assert((a) == (b), #a)'
		echo "SAME(AUD_FMT_F32_LE, $(number AUD_FMT_F32_LE));"
		echo "SAME(AUD_ROLE_VIDEO, $(number AUD_ROLE_VIDEO));"
		at=0
		for f in $(fields Format); do
			echo "SAME(offsetof(la_format, $f), $at);"
			at=$((at + 4))
		done
		echo "SAME(sizeof(la_format), $at);"
		at=0
		for f in $(fields Options); do
			echo "SAME(offsetof(la_stream_options, $f), $at);"
			case $f in *_name) at=$((at + 8)) ;; *) at=$((at + 4)) ;; esac
		done
		echo "SAME(sizeof(la_stream_options), $at);"
	} >"$work/sound.c"
	grep -c SAME "$work/sound.c"
	cc -Wall -Werror -fsyntax-only -Iuser/lib/libaudio/include "$work/sound.c"
}
if wanted sound; then
	part "the calls for sound" sound
fi

cli=${DECKCRAFT_CLI:-$tree/.likeos-host/release/deckcraft-cli}
if wanted presentations; then
	if [ -x "$cli" ]; then
		part "presentations" python3 -I host/deckcraft/presentations_test.py "$cli"
	else
		echo "SKIP  presentations: no DeckCraft for this machine"
	fi
fi

toolchain=$(ls -d "$root"/ports/xorg/chromium/chromium-*/third_party/rust-toolchain 2>/dev/null | head -1)
window() (
	fonts=$(ls -d "$port"/fonts-deckcraft-*/ | head -1)
	cd "$tree" && RUSTC_BOOTSTRAP=1 PATH="$toolchain/bin:$PATH" \
		CARGO_HOME="$port/.cargo" CARGO_TARGET_DIR="$tree/.likeos-host" \
		CRAFT_FONTS_DIR="${fonts%/}" CRAFT_FONTS_REQUIRED=1 \
		CARGO_PROFILE_RELEASE_LTO=off CARGO_PROFILE_RELEASE_OPT_LEVEL=1 \
		cargo --config .cargo/likeos.toml test --locked --release \
			-j "${DECKCRAFT_JOBS:-1}" -p deckcraft-ui-egui --lib -- \
			likeos_theme likeos_window
)
if wanted window; then
	if [ -d "$tree/.likeos-host" ] && [ -x "$toolchain/bin/cargo" ]; then
		part "LikeOS in the window" window
	else
		echo "SKIP  LikeOS in the window: no DeckCraft for this machine"
	fi
fi

[ "$failed" = 0 ] && echo "host/test-deckcraft.sh: all passed"
exit "$failed"

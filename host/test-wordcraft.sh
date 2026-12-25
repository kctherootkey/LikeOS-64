#!/bin/sh
# Tests of the WordCraft port on the build host.
#
#   1. the scripts that fit WordCraft and its crates into LikeOS;
#   2. every place LikeOS changes in the WordCraft of packages.list is there;
#   3. the colours of LikeOS: every pair of text and background WordCraft
#      cares about is readable.  Needs the port's crates (build.sh wordcraft);
#   4. documents: made, changed, saved and read again as .docx and other
#      formats by a WordCraft compiled for this machine from the same tree.
#      Needs WORDCRAFT_HOST=1 (ports/xorg/packages/wordcraft/build.sh).
#   5. attachments of its types open in it from Claws Mail.
#
# What is not there is skipped and said so.
#
# Copyright (C) 2026 The LikeOS Project

set -u

cd "$(dirname "$0")/.." || exit 1
root=$(pwd)
port="$root/ports/xorg/packages"
version=$(awk '$1 !~ /^#/ && $2 == "wordcraft" { print $3 }' "$port/packages.list")
tree=${WORDCRAFT_TREE:-$port/wordcraft-$version}
vendor=${WORDCRAFT_VENDOR:-$tree/.likeos-vendor}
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

part "adapting crates" python3 host/wordcraft/adapt_test.py

if [ -f "$port/wordcraft-$version.tar.gz" ]; then
	mkdir "$work/tree"
	tar -xzf "$port/wordcraft-$version.tar.gz" -C "$work/tree" --strip-components=1
	part "places in WordCraft $version" \
		python3 "$port/wordcraft/adapt.py" --check "$work/tree"
else
	echo "SKIP  places in WordCraft: no archive (ports/xorg/packages/fetch.sh)"
fi

toolchain=$(ls -d "$root"/ports/xorg/chromium/chromium-*/third_party/rust-toolchain 2>/dev/null | head -1)
colours() (
	git=$(grep -m1 -oE 'https://github.com/storytold/craft-libs\?rev=[0-9a-f]+' \
		"$tree/Cargo.lock")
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
		LIKEOS_THEME_RS="$port/wordcraft/likeos_theme.rs" \
			cargo test --offline
)
if [ -d "$vendor" ] && [ -x "$toolchain/bin/cargo" ]; then
	part "the colours of LikeOS" colours
else
	echo "SKIP  the colours of LikeOS: no crates (ports/xorg/packages/build.sh wordcraft)"
fi

# The helper that shows the desktop's dialogs: compiled here, its part without
# a window tried.
helper() {
	cc -O1 -g -Wall -Wextra -Werror -o "$work/helper" \
		"$port/wordcraft/desktop-helper.c" \
		$(pkg-config --cflags --libs gtk+-3.0 gio-unix-2.0 x11) || return 1
	home="$work/home"
	mkdir -p "$home/share/applications"
	cp packages/wordcraft/ai.storyteller.wordcraft.desktop \
		"$home/share/applications/"
	# An entry counts only when its program is there.
	sed -i 's|^Exec=wordcraft|Exec=true|; s|^TryExec=.*|TryExec=true|' \
		"$home/share/applications/ai.storyteller.wordcraft.desktop"
	try() {
		env -u DISPLAY GDK_BACKEND=x11 HOME="$home" \
			XDG_DATA_HOME="$home/share" XDG_CONFIG_HOME="$home/config" \
			"$work/helper" "$@"
	}
	docx=application/vnd.openxmlformats-officedocument.wordprocessingml.document
	try --make-default ai.storyteller.wordcraft.desktop "$docx" application/rtf || return 1
	cat "$home/config/mimeapps.list"
	grep -q "^$docx=ai.storyteller.wordcraft.desktop" "$home/config/mimeapps.list" || return 1
	grep -q "^application/rtf=ai.storyteller.wordcraft.desktop" "$home/config/mimeapps.list" || return 1
	# One that is not installed, and no screen for a dialog: errors, not 0 or 1.
	try --make-default nothing.desktop "$docx"
	[ $? = 2 ] || return 1
	try --question --text Q
	[ $? = 2 ]
}
if pkg-config --exists gtk+-3.0 gio-unix-2.0 x11 2>/dev/null; then
	part "the desktop helper" helper
else
	echo "SKIP  the desktop helper: no GTK 3 for this machine"
fi

# An attachment in Claws Mail opens in the program: a rule for every type of
# its desktop entry, except text, which Claws gives to its editor.
attachments() {
	types=$(sed -n 's/^MimeType=//p' \
		packages/wordcraft/ai.storyteller.wordcraft.desktop | tr ';' '\n' |
		grep -v '^text/' | grep .) || return 1
	for type in $types; do
		grep -qxF "$type; wordcraft '%s'; test=test -x /usr/bin/wordcraft" \
			res/etc/mailcap || { echo "no rule for $type"; return 1; }
	done
}
part "attachments in Claws Mail" attachments

cli=${WORDCRAFT_CLI:-$tree/.likeos-host/release/wordcraft-cli}
if [ -x "$cli" ]; then
	part "documents" python3 -I host/wordcraft/documents_test.py "$cli"
else
	echo "SKIP  documents: no WordCraft for this machine"
fi

[ "$failed" = 0 ] && echo "host/test-wordcraft.sh: all passed"
exit "$failed"

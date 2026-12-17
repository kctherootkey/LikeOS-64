#!/bin/sh
# Host test of the login and lock screens' theme: the [likeos] section that
# likeos-theme-save keeps in the greeter's settings (user/bin/
# likeos-theme-save.c, built with its paths pointed at a test directory),
# and the page's reading of it (res/lightdm/theme/likeos/js/greeter.js, run
# in gjs by host/test-greeter-theme.js).  Run from the repository root.
#
# Copyright (C) 2026 The LikeOS Project

set -e

OUT=${TMPDIR:-/tmp}/likeos-greeter-test.$$
mkdir -p "$OUT/etc" "$OUT/cde"
trap 'rm -rf "$OUT"' EXIT
cp -r res/xorg/themes/cde/palettes res/xorg/themes/cde/backdrops \
	res/xorg/themes/cde/palettes.list res/xorg/themes/cde/backdrops.list \
	"$OUT/cde/"
SHIPPED=res/lightdm/lightdm-webkit2-greeter.conf
GCONF="$OUT/etc/greeter.conf"

cc -O2 -g -Wall -Wextra -Werror \
	-DTHEME_CONF_PATH=\""$OUT/etc/theme.conf"\" -DTHEME_CDE_DIR=\""$OUT/cde"\" \
	-DCONF_DIR=\""$OUT/etc"\" -DGREETER_CONF=\""$GCONF"\" -Iuser/bin/shell \
	-o "$OUT/theme-save" user/bin/likeos-theme-save.c user/bin/shell/theme-conf.c

fail=0
ok() { echo "PASS $1"; }
bad() { echo "FAIL $1"; fail=1; }

pal=$(grep -v '^#' "$OUT/cde/palettes.list" | sed -n 1p)
pal2=$(grep -v '^#' "$OUT/cde/palettes.list" | sed -n 4p)
sky=$(grep -v '^#' "$OUT/cde/backdrops.list" | sed -n 1p)
tile=$(grep -v '^#' "$OUT/cde/backdrops.list" | sed -n 2p)

# --- the greeter's settings ----------------------------------------------
"$OUT/theme-save" sync && [ ! -e "$GCONF" ] &&
	ok "sync without the greeter's file: nothing made" ||
	bad "sync without the greeter's file"

cp "$SHIPPED" "$GCONF"
chmod 0640 "$GCONF"
"$OUT/theme-save" sync && cmp -s "$SHIPPED" "$GCONF" &&
	ok "sync, no theme.conf: the shipped file unchanged (Classic)" ||
	bad "sync, no theme.conf"

"$OUT/theme-save" cde "$pal" "$sky"
sec() { sed -n '/^\[likeos\]/,/^\[/p' "$GCONF"; }
if sec | grep -qx "theme = cde" && sec | grep -qx "palette = $pal" &&
   sec | grep -qx "backdrop = $sky" &&
   sec | grep -qx "backdrop_image = $OUT/cde/backdrops/$sky-$pal.png" &&
   sec | grep -qx "backdrop_tile = false" &&
   [ "$(sec | grep -c '^[a-z0-9]*_[bft][gs] = #[0-9a-f]\{6\}$')" = 40 ]; then
	ok "cde $pal $sky: the section names the theme, 40 colours, the picture"
else
	bad "cde $pal $sky: the section"
	sec
fi
for k in active_bg window_fg text_bs select_ts; do
	want=$(sed -n "s/^$k=//p" "$OUT/cde/palettes/$pal.conf")
	sec | grep -qx "$k = $want" && ok "cde: $k is the palette's $want" ||
		bad "cde: $k"
done
sed '/^\[likeos\]/,$d' "$GCONF" > "$OUT/head.now"
sed '/^\[likeos\]/,$d' "$SHIPPED" > "$OUT/head.shipped"
cmp -s "$OUT/head.now" "$OUT/head.shipped" &&
	ok "cde: nothing else of the file changed" ||
	bad "cde: the rest of the file changed"
[ "$(stat -c %a "$GCONF")" = 640 ] && ok "cde: the file keeps its mode" ||
	bad "cde: mode $(stat -c %a "$GCONF")"
[ ! -e "$GCONF.likeos-tmp" ] && ok "no temporary file left" ||
	bad "temporary file left"

"$OUT/theme-save" cde "$pal2" "$tile"
sec | grep -qx "backdrop_tile = true" && sec | grep -qx "palette = $pal2" &&
	ok "cde $pal2 $tile: a tile, the new palette" || bad "cde $pal2 $tile"
"$OUT/theme-save" classic && cmp -s "$SHIPPED" "$GCONF" &&
	ok "classic again: the shipped file, byte for byte" ||
	bad "classic again"

# A file without the section gets it at the end; a section followed by
# another is replaced where it is; a second sync changes nothing.
sed '/^\[likeos\]/,$d' "$SHIPPED" > "$GCONF"
"$OUT/theme-save" sync && cmp -s "$SHIPPED" "$GCONF" &&
	ok "sync adds the section to a file without one" ||
	bad "sync adds the section"
printf '[greeter]\nwebkit_theme = likeos\n\n[likeos]\ntheme = classic\n\n[other]\nkey = v\n' > "$GCONF"
"$OUT/theme-save" cde "$pal" "$sky"
"$OUT/theme-save" sync
cp "$GCONF" "$OUT/mid"
"$OUT/theme-save" sync
if cmp -s "$GCONF" "$OUT/mid" && tail -n 3 "$GCONF" | head -n 1 | grep -qx '' &&
   tail -n 2 "$GCONF" | head -n 1 | grep -qx '\[other\]' &&
   head -n 3 "$GCONF" | tail -n 1 | grep -qx ''; then
	ok "a section in the middle: replaced there, the next one kept, stable"
else
	bad "a section in the middle"
	cat "$GCONF"
fi

# --- the page --------------------------------------------------------------
if ! command -v gjs >/dev/null 2>&1; then
	echo "SKIP the page: no gjs on this host"
	exit $fail
fi
JS=res/lightdm/theme/likeos/js/greeter.js
page() {
	if gjs -m host/test-greeter-theme.js "$JS" "$@" > "$OUT/page.out" 2>&1; then
		sed "s/^/  /" "$OUT/page.out"
	else
		sed "s/^/  /" "$OUT/page.out"
		echo "FAIL page $*"
		fail=1
	fi
}
cp "$SHIPPED" "$GCONF"
echo "page: Classic (shipped settings)"
page "$GCONF" classic
sed '/^\[likeos\]/,$d' "$SHIPPED" > "$OUT/nosection.conf"
echo "page: settings without the section"
page "$OUT/nosection.conf" classic
"$OUT/theme-save" cde "$pal" "$sky"
echo "page: CDE, $pal, $sky"
page "$GCONF" "cde:$OUT/cde/palettes/$pal.conf:stretch"
echo "page: CDE, settings found late"
page "$GCONF" "cde:$OUT/cde/palettes/$pal.conf:stretch" late
echo "page: CDE, stylesheet slow"
page "$GCONF" "cde:$OUT/cde/palettes/$pal.conf:stretch" noload
echo "page: CDE, stylesheet missing"
page "$GCONF" "cde:$OUT/cde/palettes/$pal.conf:stretch" error
"$OUT/theme-save" cde "$pal2" "$tile"
echo "page: CDE, $pal2, $tile"
page "$GCONF" "cde:$OUT/cde/palettes/$pal2.conf:tile"
sed 's/^window_fg = .*/window_fg = red/' "$GCONF" > "$OUT/badcolour.conf"
echo "page: CDE with a colour that is not one"
page "$OUT/badcolour.conf" classic
sed 's|^backdrop_image = .*|backdrop_image = /x/../etc/shadow.png|' "$GCONF" > "$OUT/badpath.conf"
echo "page: CDE with a picture path that climbs"
page "$OUT/badpath.conf" classic

# --- the files Classic shows ----------------------------------------------
if git diff --quiet HEAD -- res/lightdm/theme/likeos/index.html \
	res/lightdm/theme/likeos/css/likeos.css 2>/dev/null; then
	ok "Classic's page and stylesheet unchanged"
else
	bad "Classic's page or stylesheet changed"
fi
if grep -v '^[[:space:]]' res/lightdm/theme/likeos/css/cde.css |
   grep '{' | grep -v '^html\.cde' | grep -v '^@media' | grep -q .; then
	bad "a rule of cde.css outside html.cde"
else
	ok "every rule of cde.css under html.cde"
fi

[ $fail = 0 ] && echo "all passed" || echo "FAILURES"
exit $fail

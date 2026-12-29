#!/bin/sh
# Host test of the desktop theme setting: user/bin/shell/theme-conf.c
# (host/test-theme-conf.c) and the helper user/bin/likeos-theme-save.c,
# both built with their paths pointed at a test directory holding a copy of
# the CDE theme's data (res/xorg/themes/cde).  Run from the repository root.
#
# Copyright (C) 2026 The LikeOS Project

set -e

OUT=${TMPDIR:-/tmp}/likeos-theme-test.$$
mkdir -p "$OUT/etc" "$OUT/cde"
trap 'rm -rf "$OUT"' EXIT
cp -r res/xorg/themes/cde/palettes res/xorg/themes/cde/backdrops \
	res/xorg/themes/cde/palettes.list res/xorg/themes/cde/backdrops.list \
	"$OUT/cde/"

DEFS="-DTHEME_CONF_PATH=\"$OUT/etc/theme.conf\" -DTHEME_CDE_DIR=\"$OUT/cde\""
cc -O2 -g -Wall -Wextra -Werror $DEFS -Iuser/bin/shell \
	-o "$OUT/test-theme-conf" host/test-theme-conf.c user/bin/shell/theme-conf.c
cc -O2 -g -Wall -Wextra -Werror $DEFS -DCONF_DIR=\""$OUT/etc"\" \
	-DGREETER_CONF=\""$OUT/etc/greeter.conf"\" -Iuser/bin/shell \
	-o "$OUT/theme-save" user/bin/likeos-theme-save.c user/bin/shell/theme-conf.c

fail=0
"$OUT/test-theme-conf" "$OUT/etc/theme.conf" || fail=1

ok() { echo "PASS $1"; }
bad() { echo "FAIL $1"; fail=1; }

pal=$(grep -v '^#' "$OUT/cde/palettes.list" | sed -n 2p)
bd=$(grep -v '^#' "$OUT/cde/backdrops.list" | sed -n 2p)
rm -f "$OUT/etc/theme.conf"
if "$OUT/theme-save" cde "$pal" "$bd" &&
   grep -qx "theme=cde" "$OUT/etc/theme.conf" &&
   grep -qx "palette=$pal" "$OUT/etc/theme.conf" &&
   grep -qx "backdrop=$bd" "$OUT/etc/theme.conf"; then
	ok "theme-save: cde $pal $bd"
else
	bad "theme-save: cde"
fi
if "$OUT/theme-save" classic && grep -qx "theme=classic" "$OUT/etc/theme.conf" &&
   grep -qx "palette=$pal" "$OUT/etc/theme.conf"; then
	ok "theme-save: classic keeps the palette and backdrop"
else
	bad "theme-save: classic"
fi
cp "$OUT/etc/theme.conf" "$OUT/before"
for args in "cde nosuch $bd" "cde $pal nosuch" "cde ../x $bd" "cde" "neon" \
	"cde $pal $bd extra"; do
	# shellcheck disable=SC2086
	if "$OUT/theme-save" $args 2>/dev/null; then
		bad "theme-save refuses: $args"
	elif cmp -s "$OUT/before" "$OUT/etc/theme.conf"; then
		ok "theme-save refuses, file unchanged: $args"
	else
		bad "theme-save changed the file on: $args"
	fi
done
[ ! -e "$OUT/etc/theme.conf.tmp" ] && ok "theme-save: no temporary file left" ||
	bad "theme-save: temporary file left"

# likeos-themed --prepare: the window manager's rc and the X resources for
# Classic (the system's files as they are) and for CDE (the template with
# every token replaced by the palette's colours, the CDE xterm resources).
cp res/xorg/themes/cde/ctwmrc.in "$OUT/cde/"
cc -O2 -g -Wall -Wextra -Werror $DEFS \
	-DSYSTEM_CTWMRC=\""$PWD/res/xorg/system.ctwmrc"\" \
	-DSYSTEM_XRESOURCES=\""$PWD/res/xorg/Xresources"\" \
	-DXFCONF_QUERY=\""$OUT/xfconf-query"\" -DTHEME_SAVE=\""$OUT/theme-save"\" \
	-DGTK_DATA_SETTINGS=\""$OUT/none.ini"\" \
	-DGTK_SYSCONF_SETTINGS=\""$PWD/res/xorg/gtk3/settings.ini"\" -Iuser/bin/shell \
	-o "$OUT/themed" user/bin/shell/themed.c user/bin/shell/theme-conf.c -lX11 -lm
mkdir -p "$OUT/home"
"$OUT/theme-save" classic
if HOME="$OUT/home" "$OUT/themed" --prepare &&
   cmp -s res/xorg/system.ctwmrc "$OUT/home/.cache/likeos/ctwmrc" &&
   cmp -s res/xorg/Xresources "$OUT/home/.cache/likeos/Xresources"; then
	ok "themed --prepare, Classic: the system's rc and resources unchanged"
else
	bad "themed --prepare, Classic"
fi
"$OUT/theme-save" cde "$pal" "$bd"
abg=$(sed -n 's/^active_bg=//p' "$OUT/cde/palettes/$pal.conf")
rc=$OUT/home/.cache/likeos/ctwmrc
if HOME="$OUT/home" "$OUT/themed" --prepare && ! grep -q '@[A-Z0-9_]*@' "$rc" &&
   grep -qi "TitleFocusBackground.*\"$abg\"" "$rc" &&
   grep -q "DejaVu Serif" "$rc" && ! grep -q "^[[:space:]]*ModernTitles" "$rc"; then
	ok "themed --prepare, CDE: every token replaced, the active colour $abg"
else
	bad "themed --prepare, CDE ctwmrc"
	grep -n '@[A-Z0-9_]*@' "$rc" | head -5
fi
xr=$OUT/home/.cache/likeos/Xresources
if head -c "$(wc -c < res/xorg/Xresources)" "$xr" | cmp -s - res/xorg/Xresources &&
   grep -q "faceName:[[:space:]]*DejaVu Sans Mono" "$xr" && grep -q "XTerm.*background" "$xr" &&
   [ "$(sed -n 's/^Xcursor\.theme:[[:space:]]*//p' "$xr" | tail -1)" = LikeOS-CDE-Cursors ]; then
	ok "themed --prepare, CDE: the system's resources, then the CDE xterm ones and cursors"
else
	bad "themed --prepare, CDE Xresources"
fi

# The login and lock screens' copy: likeos-themed --prepare (as at every
# session start) brings the greeter's [likeos] section in step with
# theme.conf, also when theme.conf was written by other means, so the lock
# screen of a startx session never shows a stale theme.
cp res/lightdm/lightdm-webkit2-greeter.conf "$OUT/etc/greeter.conf"
gsec() { sed -n '/^\[likeos\]/,/^\[/p' "$OUT/etc/greeter.conf"; }
printf 'theme=cde\npalette=%s\nbackdrop=%s\n' "$pal" "$bd" > "$OUT/etc/theme.conf"
if HOME="$OUT/home" "$OUT/themed" --prepare && gsec | grep -qx "theme = cde" &&
   gsec | grep -qx "palette = $pal" && gsec | grep -qx "backdrop = $bd"; then
	ok "themed --prepare: the login screen's [likeos] section in step"
else
	bad "themed --prepare: login screen sync"; gsec
fi
cp "$OUT/etc/greeter.conf" "$OUT/greeter.before"
HOME="$OUT/home" "$OUT/themed" --prepare &&
	cmp -s "$OUT/greeter.before" "$OUT/etc/greeter.conf" &&
	ok "themed --prepare again: the login screen's file untouched" ||
	bad "themed --prepare again: login screen file changed"
printf 'theme=classic\npalette=%s\nbackdrop=%s\n' "$pal" "$bd" > "$OUT/etc/theme.conf"
HOME="$OUT/home" "$OUT/themed" --prepare && gsec | grep -qx "theme = classic" &&
	! gsec | grep -q "^palette" &&
	ok "themed --prepare, Classic: the login screen back to Classic" ||
	{ bad "themed --prepare, Classic: login screen"; gsec; }
grep -q '^\[greeter\]' "$OUT/etc/greeter.conf" &&
	grep -q '^webkit_theme' "$OUT/etc/greeter.conf" &&
	ok "login screen sync: the rest of the greeter's file kept" ||
	bad "login screen sync: greeter file damaged"

# likeos-themed --programs: galculator's and Claws Mail's own files, only
# while the program is not running, the user's own colours kept, Classic
# giving back the programs' defaults.
H="$OUT/progs"
mkdir -p "$H"
run_progs() { HOME="$H" XDG_CONFIG_HOME= "$OUT/themed" --programs; }
GC="$H/.config/galculator/galculator.conf"
CR="$H/.claws-mail/clawsrc"
"$OUT/theme-save" classic
run_progs && [ ! -e "$GC" ] && [ -e "$H/.config/likeos/theme-applied-galculator" ] &&
	ok "programs, Classic, never themed: nothing made, stamps written" ||
	bad "programs, Classic, never themed"

dpal=deepwater
grep -qx "$dpal" "$OUT/cde/palettes.list" || dpal=$pal
tbg=$(sed -n 's/^text_bg=//p' "$OUT/cde/palettes/$dpal.conf")
tfg=$(sed -n 's/^text_fg=//p' "$OUT/cde/palettes/$dpal.conf")
"$OUT/theme-save" cde "$dpal" "$bd"
st=0; run_progs || st=$?
if [ $st = 3 ] && grep -qx "display_bkg_color=\"$tbg\"" "$GC" &&
   grep -qx "display_result_color=\"$tfg\"" "$GC" &&
   grep -qx 'display_result_font="DejaVu Serif Bold 26"' "$GC" &&
   grep -qx '\[general\]' "$GC" && [ ! -e "$CR" ] &&
   [ ! -e "$H/.config/likeos/theme-applied-claws-mail" ] ||
   ! grep -q cde "$H/.config/likeos/theme-applied-claws-mail"; then
	ok "programs, CDE $dpal: galculator's display in the text colours; Claws Mail waits for its file"
else
	bad "programs, CDE $dpal (exit $st)"
	cat "$GC"
fi

# Claws Mail's file appears: the colours follow, the user's own stays.
mkdir -p "$H/.claws-mail"
printf '[Common]\nenable_color=1\nquote_level1_color=#0000b3\nuri_color=#123456\n\n[CommonWin32]\nquote_level1_color=#0000b3\n' > "$CR"
chmod 0600 "$CR"
st=0; run_progs || st=$?
q1=$(sed -n '/^\[Common\]/,/^\[/s/^quote_level1_color=//p' "$CR")
if [ $st = 0 ] && [ "$q1" != "#0000b3" ] &&
   grep -qx 'uri_color=#123456' "$CR" && grep -qx 'enable_color=1' "$CR" &&
   [ "$(sed -n '/^\[CommonWin32\]/,$p' "$CR" | grep -c quote_level1_color=#0000b3)" = 1 ] &&
   sed -n '/^\[Common\]/,/^\[/p' "$CR" | grep -q '^log_in_color=' &&
   [ "$(stat -c %a "$CR")" = 600 ]; then
	ok "programs, CDE: Claws Mail's colours ($q1), the user's link colour and other groups kept, mode kept"
else
	bad "programs, CDE, Claws Mail (exit $st)"
	cat "$CR"
fi
if python3 - "$CR" "$tbg" <<'PY'
import sys, re
def lum(h):
    r, g, b = (int(h[i:i+2], 16) / 255 for i in (1, 3, 5))
    return 0.2126*r*r + 0.7152*g*g + 0.0722*b*b
bg = lum(sys.argv[2]); bad = []
sec = open(sys.argv[1]).read().split('[CommonWin32]')[0]
for k in ('quote_level1_color', 'color_new', 'log_in_color', 'log_out_color', 'signature_color'):
    v = re.search('^' + k + '=(#[0-9a-f]{6})$', sec, re.M).group(1)
    l = lum(v); c = (max(l, bg) + .05) / (min(l, bg) + .05)
    if c < 3.0: bad.append((k, v, c))
sys.exit(1 if bad else 0)
PY
then ok "programs, CDE: Claws Mail's text colours read on the palette's text ground"
else bad "programs, CDE: Claws Mail's colours not readable"; fi

# A running galculator is left alone until it has ended.
cp "$(command -v sleep)" "$OUT/galculator"
"$OUT/galculator" 30 &
gpid=$!
cp "$GC" "$OUT/gc.before"
"$OUT/theme-save" classic
st=0; run_progs || st=$?
if [ $st = 3 ] && cmp -s "$OUT/gc.before" "$GC"; then
	ok "programs: galculator running, its file untouched, still waiting"
else
	bad "programs: galculator running (exit $st)"
fi
kill $gpid 2>/dev/null; wait $gpid 2>/dev/null || true
st=0; run_progs || st=$?
if [ $st = 0 ] && grep -qx 'display_bkg_color="#ffffff"' "$GC" &&
   grep -qx 'display_module_inactive_color="grey"' "$GC" &&
   grep -qx 'display_result_font="Sans Bold 26"' "$GC" &&
   [ "$(sed -n '/^\[Common\]/,/^\[/s/^quote_level1_color=//p' "$CR")" = "#0000b3" ] &&
   grep -qx 'uri_color=#123456' "$CR"; then
	ok "programs, Classic: galculator's and Claws Mail's defaults back, the user's colour kept"
else
	bad "programs, Classic (exit $st)"
	cat "$GC" "$CR"
fi

# likeos-themed --xsettings: what the session's GTK programs are given.
# Classic: what GTK takes from the settings files by itself, the user's own
# over the system's; CDE: its theme and icons, the user's own font.
X="$OUT/xs"
mkdir -p "$X"
xs() { HOME="$X" XDG_CONFIG_HOME= XDG_CONFIG_DIRS="$OUT/nodir" "$OUT/themed" --xsettings; }
"$OUT/theme-save" classic
if xs | grep -qx "Net/ThemeName=LikeOS" && xs | grep -qx "Net/IconThemeName=LikeOS" &&
   xs | grep -qx "Gtk/FontName=Selawik 9" && xs | grep -qx "Gtk/OverlayScrolling=1" &&
   xs | grep -qx "Gtk/CursorThemeName=LikeOS" &&
   [ "$(HOME="$X" "$OUT/themed" --cursor-theme)" = LikeOS ]; then
	ok "xsettings, Classic: the system's settings.ini, the LikeOS cursors"
else
	bad "xsettings, Classic"; xs
fi
mkdir -p "$X/.config/gtk-3.0"
printf '[Settings]\ngtk-theme-name = Adwaita\ngtk-font-name=Cantarell 11\ngtk-cursor-theme-name=Mine\n' \
	> "$X/.config/gtk-3.0/settings.ini"
if xs | grep -qx "Net/ThemeName=Adwaita" && xs | grep -qx "Net/IconThemeName=LikeOS" &&
   xs | grep -qx "Gtk/FontName=Cantarell 11" && xs | grep -qx "Gtk/CursorThemeName=Mine"; then
	ok "xsettings, Classic: the user's own settings.ini over the system's"
else
	bad "xsettings, Classic, the user's file"; xs
fi
"$OUT/theme-save" cde "$pal" "$bd"
if xs | grep -qx "Net/ThemeName=LikeOS-CDE-$pal" &&
   xs | grep -qx "Net/IconThemeName=LikeOS-CDE" &&
   xs | grep -qx "Gtk/FontName=Cantarell 11" && xs | grep -qx "Gtk/OverlayScrolling=0" &&
   xs | grep -qx "Gtk/CursorThemeName=Mine"; then
	ok "xsettings, CDE: its theme and icons, the user's own font and cursors"
else
	bad "xsettings, CDE, the user's file"; xs
fi
rm -r "$X/.config/gtk-3.0"
if xs | grep -qx "Gtk/FontName=DejaVu Serif 10" &&
   xs | grep -qx "Gtk/MonospaceFontName=DejaVu Sans Mono 10" &&
   xs | grep -qx "Gtk/CursorThemeName=LikeOS-CDE-Cursors" &&
   [ "$(HOME="$X" "$OUT/themed" --cursor-theme)" = LikeOS-CDE-Cursors ]; then
	ok "xsettings, CDE: DejaVu Serif and the CDE cursors without the user's own"
else
	bad "xsettings, CDE"; xs
fi

# likeos-themed --terminal: xfce4-terminal's settings through xfconf (a
# stand-in xfconf-query keeping each property in a file), the user's own
# values kept, Classic giving back what was there before.
cat > "$OUT/xfconf-query" <<'SH'
#!/bin/sh
p= set= reset= v=
while [ $# -gt 0 ]; do
	case $1 in
	-c | -t) shift ;;
	-p) p=$2; shift ;;
	-s) set=1; v=$2; shift ;;
	-r) reset=1 ;;
	esac
	shift
done
f=$FAKE_XFCONF/$(printf '%s' "$p" | tr / _)
if [ -n "$set" ]; then printf '%s\n' "$v" > "$f"; exit 0; fi
if [ -n "$reset" ]; then rm -f "$f"; exit 0; fi
[ -e "$f" ] && { cat "$f"; exit 0; }
[ -e "$FAKE_XFCONF/sys$(printf '%s' "$p" | tr / _)" ] &&
	{ cat "$FAKE_XFCONF/sys$(printf '%s' "$p" | tr / _)"; exit 0; }
echo "Property \"$p\" does not exist on channel" >&2
exit 1
SH
chmod +x "$OUT/xfconf-query"
T="$OUT/term"
FX="$OUT/xfconf"
mkdir -p "$T" "$FX"
echo "DejaVu Sans Mono 9" > "$FX/sys_font-name"
echo "#123456" > "$FX/_color-background"
term() { HOME="$T" FAKE_XFCONF="$FX" "$OUT/themed" --terminal; }
"$OUT/theme-save" cde "$pal" "$bd"
term
fg1=$(cat "$FX/_color-foreground" 2>/dev/null || true)
if [ "$(cat "$FX/_color-background")" = "#123456" ] &&
   echo "$fg1" | grep -q '^#[0-9a-f]\{6\}$' &&
   [ "$(cat "$FX/_font-name" 2>/dev/null)" = "DejaVu Sans Mono 10" ] &&
   [ "$(cat "$FX/_color-use-theme" 2>/dev/null)" = "false" ] &&
   grep -qx "/font-name==DejaVu Sans Mono 9" "$T/.config/likeos/theme-xfce4-terminal" &&
   ! grep -q "^/color-background=" "$T/.config/likeos/theme-xfce4-terminal"; then
	ok "terminal, CDE: its colours and font, the user's background kept"
else
	bad "terminal, CDE"; ls "$FX"; cat "$T/.config/likeos/theme-xfce4-terminal"
fi
cp "$T/.config/likeos/theme-xfce4-terminal" "$OUT/term.rec"
term
cmp -s "$OUT/term.rec" "$T/.config/likeos/theme-xfce4-terminal" &&
	[ "$(cat "$FX/_color-foreground")" = "$fg1" ] &&
	ok "terminal, CDE again: nothing changes" || bad "terminal, CDE again"
echo "#abcdef" > "$FX/_color-foreground"
"$OUT/theme-save" classic
term
if [ "$(cat "$FX/_color-background")" = "#123456" ] &&
   [ "$(cat "$FX/_color-foreground")" = "#abcdef" ] &&
   [ ! -e "$FX/_font-name" ] && [ ! -e "$FX/_color-cursor" ] &&
   [ ! -e "$FX/_color-use-theme" ] && [ ! -e "$FX/_color-cursor-use-default" ] &&
   [ ! -e "$FX/_color-palette" ] &&
   ! grep -q "^/" "$T/.config/likeos/theme-xfce4-terminal"; then
	ok "terminal, Classic: the defaults back, the user's own colours kept"
else
	bad "terminal, Classic"; ls "$FX"; cat "$T/.config/likeos/theme-xfce4-terminal"
fi

# A theme applied while the terminal is not installed: made up for when it is.
MISSED="$T/.config/likeos/theme-xfce4-terminal-missed"
term_progs() { HOME="$T" XDG_CONFIG_HOME= FAKE_XFCONF="$FX" "$OUT/themed" --programs; }
rm -f "$FX"/_*
"$OUT/theme-save" cde "$pal" "$bd"
mv "$OUT/xfconf-query" "$OUT/xfconf-query.away"
term
st=0; term_progs || st=$?
[ $st = 3 ] && [ -e "$MISSED" ] && [ ! -e "$FX/_font-name" ] &&
	ok "terminal not installed: the theme waits for it" ||
	bad "terminal not installed (exit $st)"
mv "$OUT/xfconf-query.away" "$OUT/xfconf-query"
term_progs || true
# It is brought in step by a child in the background.
n=0
while ! grep -q "^/font-name=" "$T/.config/likeos/theme-xfce4-terminal" &&
      [ $n -lt 50 ]; do sleep 0.1; n=$((n + 1)); done
[ "$(cat "$FX/_font-name" 2>/dev/null)" = "DejaVu Sans Mono 10" ] &&
	[ "$(cat "$FX/_color-foreground" 2>/dev/null)" = "$fg1" ] &&
	[ ! -e "$MISSED" ] &&
	ok "terminal installed again: it has the theme's colours and font" ||
	bad "terminal installed again"

# The terminal under every palette: xterm's resources and xfce4-terminal's
# settings the same colours, and every ANSI colour readable on the ground.
# ls draws directories in bold blue, and bold takes the bright colours
# (xfce4-terminal's bold-is-bright, xterm's boldColors), so 9..14 count as
# much as 1..6.  Asked: the text 7:1, the colours 1..15 4.5:1 (0, black,
# is the one that is not text on a dark ground), each still of its hue;
# and the colour pairs ls draws on a coloured background (37;41 setuid,
# 30;43 setgid, 37;44 sticky, 34;42 world-writable) 3:1.
for p in $(grep -v '^#' "$OUT/cde/palettes.list"); do
	"$OUT/theme-save" cde "$p" "$bd"
	HOME="$OUT/home" "$OUT/themed" --prepare
	rm -rf "$OUT/tp"; mkdir -p "$OUT/tp/home" "$OUT/tp/x"
	HOME="$OUT/tp/home" FAKE_XFCONF="$OUT/tp/x" "$OUT/themed" --terminal
	if python3 - "$p" "$OUT/home/.cache/likeos/Xresources" "$OUT/tp/x" <<'PY'
import math, re, sys
name, xres, fx = sys.argv[1:4]
def lin(v):
    v /= 255
    return v / 12.92 if v <= 0.04045 else ((v + 0.055) / 1.055) ** 2.4
def rgb(h): return [int(h[i:i+2], 16) for i in (1, 3, 5)]
def lum(h):
    r, g, b = map(lin, rgb(h))
    return 0.2126*r + 0.7152*g + 0.0722*b
def cr(a, b):
    x, y = lum(a), lum(b)
    return (max(x, y) + .05) / (min(x, y) + .05)
def hue(h):
    r, g, b = map(lin, rgb(h))
    l = (0.4122214708*r + 0.5363325363*g + 0.0514459929*b) ** (1/3)
    m = (0.2119034982*r + 0.6806995451*g + 0.1073969566*b) ** (1/3)
    s = (0.0883024619*r + 0.2817188376*g + 0.6299787005*b) ** (1/3)
    A = 1.9779984951*l - 2.4285922050*m + 0.4505937099*s
    B = 0.0259040371*l + 0.7827717662*m - 0.8086757660*s
    return math.degrees(math.atan2(B, A)) % 360, math.hypot(A, B)
x = dict(re.findall(r'^XTerm\*VT100\*(\w+):\s*(#[0-9a-f]{6})$', open(xres).read(), re.M))
col = [x['color%d' % i] for i in range(16)]
bg, fg = x['background'], x['foreground']
bad = []
xf = open(fx + '/_color-palette').read().strip().split(';')
if xf != col or open(fx + '/_color-background').read().strip() != bg:
    bad.append('xfce4-terminal and xterm differ')
if cr(fg, bg) < 7: bad.append('text %.2f' % cr(fg, bg))
for i in range(1, 16):
    if cr(col[i], bg) < 4.5: bad.append('color%d %s %.2f' % (i, col[i], cr(col[i], bg)))
want = {1: 27, 2: 142, 3: 100, 4: 265, 5: 330, 6: 200}
for i in range(1, 7):
    for j in (i, i + 8):
        h, c = hue(col[j])
        d = abs((h - want[i] + 180) % 360 - 180)
        if d > 20 or c < 0.08: bad.append('color%d %s hue %.0f chroma %.2f' % (j, col[j], h, c))
for f, b in ((7, 1), (0, 3), (7, 4), (4, 2)):
    if cr(col[f], col[b]) < 3: bad.append('3%d;4%d %.2f' % (f, b, cr(col[f], col[b])))
if lum(x['cursorColor']) and cr(x['cursorColor'], bg) < 3: bad.append('cursor')
print('  %-10s ground %s, blue %.1f, bold blue %.1f, lowest %.1f' % (name, bg, cr(col[4], bg), cr(col[12], bg), min(cr(col[i], bg) for i in range(1, 16))))
for b in bad: print('   ', b)
sys.exit(1 if bad else 0)
PY
	then ok "terminal, CDE $p: every ANSI colour readable on its ground"
	else bad "terminal, CDE $p: colours"; fi
done

# The cursor themes (host/gen-cursors.c): LikeOS CDE's has the two busy
# cursors -- under each of their names, the same shapes as Classic's in
# other colours -- and inherits LikeOS for every other cursor.
cc -O2 -Wall -Wextra -Werror -o "$OUT/gen-cursors" host/gen-cursors.c -lm
mkdir -p "$OUT/cur/LikeOS/cursors" "$OUT/cur/cde/cursors"
"$OUT/gen-cursors" "$OUT/cur/LikeOS" >/dev/null
"$OUT/gen-cursors" --cde "$OUT/cur/cde" >/dev/null
cde_ok=1
[ "$(ls "$OUT/cur/cde/cursors" | tr '\n' ' ')" = "half-busy left_ptr_watch progress wait watch " ] ||
	cde_ok=0
for c in watch wait left_ptr_watch progress half-busy; do
	[ "$(wc -c < "$OUT/cur/cde/cursors/$c")" = "$(wc -c < "$OUT/cur/LikeOS/cursors/$c")" ] &&
		! cmp -s "$OUT/cur/cde/cursors/$c" "$OUT/cur/LikeOS/cursors/$c" || cde_ok=0
done
if [ $cde_ok = 1 ] && grep -qx "Inherits=LikeOS" "$OUT/cur/cde/index.theme" &&
   grep -qx "Name=LikeOS-CDE-Cursors" "$OUT/cur/cde/index.theme"; then
	ok "cursors, CDE: the busy cursors in its colours, LikeOS for the rest"
else
	bad "cursors, CDE"; ls "$OUT/cur/cde/cursors"; cat "$OUT/cur/cde/index.theme"
fi

# The hands of LikeOS's cursor theme: an open and a closed one of the same size
# and hot spot (so the hand closes where it is), in black and white alone, each
# under both of its names, and found from the CDE theme too.
if python3 - "$OUT/cur/LikeOS/cursors" <<'PY'
import struct, sys
def image(name):
    d = open(sys.argv[1] + "/" + name, "rb").read()
    magic, _, _, count = struct.unpack_from("<4sIII", d)
    assert magic == b"Xcur" and count == 1, name
    _, _, at = struct.unpack_from("<3I", d, 16)
    w, h, xhot, yhot, delay = struct.unpack_from("<5I", d, at + 16)
    px = struct.unpack_from("<%dI" % (w * h), d, at + 36)
    assert len(d) == at + 36 + 4 * w * h and delay == 0, name
    assert set(px) == {0, 0xff000000, 0xffffffff}, name
    assert px[yhot * w + xhot] == 0xffffffff, name + ": hot spot outside the palm"
    return (w, h, xhot, yhot), px
opened, closed = image("grab"), image("grabbing")
assert opened == image("openhand") and closed == image("closedhand")
assert opened[0] == closed[0] and opened[1] != closed[1]
PY
then ok "cursors: the open and the closed hand"
else bad "cursors: the hands"; fi

# The desktop's wallpaper follows the theme, live: likeos-themed and a real
# PCManFM desktop (the port's, patched, built for this machine) on a
# virtual X server.  Only when they are given, as
#   LIKEOS_TEST_XVFB=/path/to/Xvfb LIKEOS_TEST_PCMANFM=/path/to/pcmanfm
# with xwd and ImageMagick's convert on the PATH.  Each change of theme,
# palette or backdrop must restart the desktop (a new process) and show
# the theme's wallpaper -- a tile repeated over the screen, a picture
# stretched to it -- and every monitor's configuration file must follow.
if [ -x "${LIKEOS_TEST_XVFB:-}" ] && [ -x "${LIKEOS_TEST_PCMANFM:-}" ] &&
   command -v xwd >/dev/null && command -v convert >/dev/null; then
	D="$OUT/desk"
	mkdir -p "$D/xdg/pcmanfm/default" "$D/home/.config/pcmanfm/default" "$D/run"
	chmod 700 "$D/run"
	sed "s|^wallpaper=.*|wallpaper=$PWD/res/LikeOS.png|" res/xorg/gtk3/pcmanfm.conf \
		> "$D/xdg/pcmanfm/default/pcmanfm.conf"
	cc -O2 -g -Wall -Wextra -Werror $DEFS \
		-DSYSTEM_CTWMRC=\""$PWD/res/xorg/system.ctwmrc"\" \
		-DSYSTEM_XRESOURCES=\""$PWD/res/xorg/Xresources"\" \
		-DXFCONF_QUERY=\"/bin/false\" -DTHEME_SAVE=\""$OUT/theme-save"\" \
		-DGTK_DATA_SETTINGS=\""$OUT/none.ini"\" \
		-DGTK_SYSCONF_SETTINGS=\""$PWD/res/xorg/gtk3/settings.ini"\" \
		-DSYSTEM_PCMANFM_CONF=\""$D/xdg/pcmanfm/default/pcmanfm.conf"\" \
		-DPCMANFM=\""$LIKEOS_TEST_PCMANFM"\" -Iuser/bin/shell \
		-o "$D/themed" user/bin/shell/themed.c user/bin/shell/theme-conf.c -lX11 -lm
	W=1024 H=640
	"$LIKEOS_TEST_XVFB" :91 -screen 0 ${W}x${H}x24 -nolisten tcp >"$D/xvfb.log" 2>&1 &
	xpid=$!
	sleep 1
	(
		set +e
		export DISPLAY=:91 HOME="$D/home" XDG_CONFIG_HOME="$D/home/.config" \
			XDG_CONFIG_DIRS="$D/xdg" XDG_RUNTIME_DIR="$D/run"
		unset DBUS_SESSION_BUS_ADDRESS SESSION_MANAGER
		pcm() { pgrep -f -x "$LIKEOS_TEST_PCMANFM --desktop" | head -1; }
		# The mean colour of a part of the screen away from the icons,
		# and of the same part of what the wallpaper should look like.
		mean() { convert "$1" -crop 400x300+560+260 -resize '1x1!' \
			-format '%[fx:int(255*r)] %[fx:int(255*g)] %[fx:int(255*b)]' info:; }
		check() { # what, wallpaper image, tile|stretch, previous pid
			xwd -root -silent | convert xwd:- "$D/$1.png"
			if [ "$3" = tile ]; then
				convert -size ${W}x$H "tile:$2" "$D/$1.want.png"
			else
				convert "$2" -resize "${W}x$H!" "$D/$1.want.png"
			fi
			p=$(pcm)
			set -- "$1" "$p" "$4" $(mean "$D/$1.png") $(mean "$D/$1.want.png")
			if [ -n "$2" ] && [ "$2" != "$3" ] &&
			   [ $(( ($4-$7)*($4-$7) + ($5-$8)*($5-$8) + ($6-$9)*($6-$9) )) -le 48 ]; then
				echo "PASS desktop, $1: the wallpaper shown, the desktop restarted"
			else
				echo "FAIL desktop, $1: pid $2 (was $3), shown $4 $5 $6, wanted $7 $8 $9"
			fi
		}
		"$OUT/theme-save" classic
		"$D/themed" --foreground >"$D/themed.log" 2>&1 &
		tpid=$!
		sleep 1
		"$LIKEOS_TEST_PCMANFM" --desktop >"$D/pcmanfm.log" 2>&1 &
		sleep 3
		check classic "$PWD/res/LikeOS.png" stretch 0
		# A second monitor's file, as PCManFM leaves it.
		cp "$D/home/.config/pcmanfm/default/desktop-items-0.conf" \
			"$D/home/.config/pcmanfm/default/desktop-items-1.conf"
		last=$(pcm)
		for step in "$pal sky" "$pal brick" "$dpal brick" "$dpal damask"; do
			set -- $step
			"$OUT/theme-save" cde "$1" "$2"
			sleep 5
			mode=stretch
			[ "$2" = sky ] || mode=tile
			check "cde-$1-$2" "$OUT/cde/backdrops/$2-$1.png" $mode "$last"
			last=$(pcm)
		done
		grep -q "^wallpaper=.*/damask-$dpal.png" \
			"$D/home/.config/pcmanfm/default/desktop-items-1.conf" &&
			echo "PASS desktop: the second monitor's file follows" ||
			echo "FAIL desktop: the second monitor's file"
		"$OUT/theme-save" classic
		sleep 5
		check classic-again "$PWD/res/LikeOS.png" stretch "$last"
		grep -q "X Window System error" "$D"/*.log &&
			echo "FAIL desktop: an X error in $(grep -l "X Window System error" "$D"/*.log)" ||
			echo "PASS desktop: no X errors"
		kill $tpid 2>/dev/null
		p=$(pcm); [ -n "$p" ] && kill "$p"
		wait $tpid 2>/dev/null
		true
	) > "$D/result" 2>&1
	kill $xpid 2>/dev/null
	wait $xpid 2>/dev/null || true
	cat "$D/result" | grep -E "^(PASS|FAIL)"
	grep -q "^FAIL" "$D/result" && fail=1
	grep -q "^PASS" "$D/result" || { echo "FAIL desktop: nothing ran"; fail=1; }
else
	echo "SKIP desktop wallpaper (LIKEOS_TEST_XVFB and LIKEOS_TEST_PCMANFM not given)"
fi

[ $fail -eq 0 ] && echo "all passed" || echo "FAILED"
exit $fail

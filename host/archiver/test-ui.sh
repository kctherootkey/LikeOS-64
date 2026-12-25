#!/bin/bash
# LikeOS Archiver's windows, driven on a private X display: the viewer
# (zip, tar.gz, 7z with encrypted names, rar, a damaged archive; folders,
# opening a file, an archive inside an archive, Unpack selected, Test,
# Properties, a wrong password), the Unpack and Add dialogs, the progress
# window (Pause, Cancel), the questions (a password while unpacking, a
# name taken) and Explorer's Archive menu.  Every window is photographed
# into $AR_SHOTS (default build/host-archiver/shots) for a look.
#
# Needs: host/archiver/build-host-tools.sh and host/archiver/build-ui.sh
# run first; Xvfb, ctwm and xdotool are fetched with apt-get download
# into build/host-archiver/xtools when not there (no root needed).
#
#   tmp/boxed.sh -t 1200 -- host/archiver/test-ui.sh
#
# Copyright (C) 2026 The LikeOS Project
set -u
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
OUT="$ROOT/build/host-archiver"
BIN="$OUT/ui"
AR="$BIN/likeos-archiver"
SEVENZ="$OUT/7zz"
SAMPLES="$OUT/samples"
SHOTS="${AR_SHOTS:-$OUT/shots}"
XT="$OUT/xtools"

for f in "$AR" "$SEVENZ"; do
	[ -x "$f" ] || { echo "missing $f (build-host-tools.sh, build-ui.sh)" >&2; exit 1; }
done
if [ ! -x "$XT/root/usr/bin/Xvfb" ]; then
	mkdir -p "$XT/debs"
	(cd "$XT/debs" && apt-get download xvfb xdotool libxdo3 ctwm xserver-common) || exit 1
	for d in "$XT"/debs/*.deb; do dpkg-deb -x "$d" "$XT/root"; done
fi
# The host's multiarch library folder (where libxdo landed).
XLIB=$(dirname "$(find "$XT/root/usr/lib" -name 'libxdo.so*' | head -1)")
export LD_LIBRARY_PATH="$XLIB${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
XVFB="$XT/root/usr/bin/Xvfb"
XDO="$XT/root/usr/bin/xdotool"
CTWM="$XT/root/usr/bin/ctwm"

W=$(mktemp -d "${TMPDIR:-/tmp}/ar-ui.XXXXXX")
mkdir -p "$SHOTS"
rm -f "$SHOTS"/*.png
LOG="$W/trace.log"
OPENED="$W/opened.log"
PIDS=()
pass=0
fail=0

cleanup() {
	for p in "${PIDS[@]}"; do
		kill "$p" 2>/dev/null
	done
	for p in "${PIDS[@]}"; do
		wait "$p" 2>/dev/null
	done
	rm -rf "$W"
}
trap cleanup EXIT

ok() {
	pass=$((pass + 1))
	echo "  ok   $1"
}
bad() {
	fail=$((fail + 1))
	echo "  FAIL $1"
}
check() { # CONDITION-STATUS MESSAGE
	if [ "$1" = 0 ]; then ok "$2"; else bad "$2"; fi
}

# ---- the session ------------------------------------------------------------------

export HOME="$W/home" XDG_CONFIG_HOME="$W/home/.config" XDG_DATA_HOME="$W/home/.local/share"
export XDG_CACHE_HOME="$W/home/.cache" XDG_RUNTIME_DIR="$W/run"
export NO_AT_BRIDGE=1 GTK_A11Y=none GDK_BACKEND=x11 AR_TRACE=1 AR_7ZIP="$SEVENZ"
export LC_ALL=C.UTF-8 PATH="$BIN:$PATH"
mkdir -p "$XDG_CONFIG_HOME/gtk-3.0" "$XDG_DATA_HOME/themes" "$XDG_DATA_HOME/icons" \
	"$XDG_DATA_HOME/applications" "$XDG_RUNTIME_DIR" "$W/schemas"
chmod 700 "$XDG_RUNTIME_DIR"
ln -s "$ROOT/res/xorg/gtk3/theme" "$XDG_DATA_HOME/themes/LikeOS"
ln -s "$ROOT/res/xorg/icons/LikeOS" "$XDG_DATA_HOME/icons/LikeOS"
[ -d "$ROOT/ports/xorg/gtk3/Selawik-1.01" ] &&
	ln -s "$ROOT/ports/xorg/gtk3/Selawik-1.01" "$XDG_DATA_HOME/fonts"
cat > "$XDG_CONFIG_HOME/gtk-3.0/settings.ini" <<EOF
[Settings]
gtk-theme-name = LikeOS
gtk-icon-theme-name = LikeOS
gtk-font-name = Selawik 9
gtk-enable-animations = false
EOF
# A file opened from the viewer is noted, not shown in a real program.
cat > "$XDG_DATA_HOME/applications/ar-test-open.desktop" <<EOF
[Desktop Entry]
Type=Application
Name=Test opener
Exec=sh -c 'echo "\$1" >> $OPENED' opener %f
MimeType=text/plain;image/png;
EOF
cat > "$XDG_CONFIG_HOME/mimeapps.list" <<EOF
[Default Applications]
text/plain=ar-test-open.desktop
image/png=ar-test-open.desktop
EOF
cp "$ROOT/user/bin/shell/likeos-explorer/data/net.likeos.Explorer.gschema.xml" "$W/schemas/"
glib-compile-schemas "$W/schemas" && export GSETTINGS_SCHEMA_DIR="$W/schemas"
export GSETTINGS_BACKEND=memory

D=$((90 + RANDOM % 400))
"$XVFB" ":$D" -screen 0 1280x800x24 -nolisten tcp >"$W/xvfb.log" 2>&1 &
PIDS+=($!)
for _ in $(seq 50); do
	[ -S "/tmp/.X11-unix/X$D" ] && break
	sleep 0.1
done
export DISPLAY=":$D"
printf 'NoGrabServer\nRandomPlacement\nUsePPosition "on"\nDecorateTransients\nAutoFocusToTransients\nClickToFocus\n' >"$W/ctwmrc"
"$CTWM" -f "$W/ctwmrc" >"$W/ctwm.log" 2>&1 &
PIDS+=($!)
sleep 0.5

# ---- helpers -----------------------------------------------------------------------

# The window named so (a pattern), once it is shown; empty after `t' seconds.
win() { # NAME [SECONDS]
	timeout "${2:-15}" "$XDO" search --sync --onlyvisible --name "$1" 2>/dev/null | tail -1
}
focus() { # WINDOW
	"$XDO" windowactivate --sync "$1" >/dev/null 2>&1 || "$XDO" windowfocus --sync "$1"
	sleep 0.3
}
keys() { "$XDO" key --clearmodifiers --delay 60 "$@"; sleep 0.3; }
typ() { "$XDO" type --delay 25 "$1"; sleep 0.2; }
shot() { # NAME
	sleep 0.4
	import -window root "$SHOTS/$1.png" 2>/dev/null
}
# The trace has a line matching `pattern' after the latest mark (within `t'
# seconds); what an earlier scene traced does not count.
traced() { # PATTERN [SECONDS]
	local n=$(( ${2:-15} * 5 )) from
	for _ in $(seq "$n"); do
		from=$(grep -n '^---- ' "$LOG" | tail -1 | cut -d: -f1)
		tail -n "+${from:-1}" "$LOG" | grep -q -- "$1" && return 0
		sleep 0.2
	done
	return 1
}
gone() { # PID [SECONDS]: the process ended
	local n=$(( ${2:-20} * 5 ))
	for _ in $(seq "$n"); do
		kill -0 "$1" 2>/dev/null || return 0
		sleep 0.2
	done
	return 1
}
run() { # ARGS... : likeos-archiver in the background; $LAST its pid
	"$AR" "$@" 2>>"$LOG" &
	LAST=$!
	PIDS+=($LAST)
}
mark() { echo "---- $1" >>"$LOG"; }
# Where the drags start, within the windows placed for them: the viewer's
# second row, Explorer's first.
DND_VX=${DND_VX:-40} DND_VY2=${DND_VY2:-172}
DND_EX=${DND_EX:-220} DND_EY=${DND_EY:-168}

# ---- the archives ------------------------------------------------------------------

F="$W/files"
mkdir -p "$F/tree/docs/sub" "$F/tree/pics" "$F/inner"
echo "the top file" >"$F/tree/top.txt"
echo "notes" >"$F/tree/docs/notes.txt"
echo "deep" >"$F/tree/docs/sub/deep.txt"
printf '\x89PNG\r\n\x1a\n' >"$F/tree/pics/dot.png"
echo "inside the inner archive" >"$F/inner/hello.txt"
python3 - "$F" <<'EOF'
import os, sys, tarfile, zipfile
f = sys.argv[1]
with zipfile.ZipFile(os.path.join(f, 'tree/docs/inner.zip'), 'w') as z:
    z.write(os.path.join(f, 'inner/hello.txt'), 'hello.txt')
with zipfile.ZipFile(os.path.join(f, 'sample.zip'), 'w', zipfile.ZIP_DEFLATED) as z:
    for d, dirs, files in os.walk(os.path.join(f, 'tree')):
        dirs.sort()
        rel = os.path.relpath(d, os.path.join(f, 'tree'))
        if rel != '.':
            z.write(d, rel + '/')
        for n in sorted(files):
            z.write(os.path.join(d, n), os.path.normpath(os.path.join(rel, n)))
with tarfile.open(os.path.join(f, 'sample.tar.gz'), 'w:gz') as t:
    t.add(os.path.join(f, 'tree'), 'sample')
with open(os.path.join(f, 'damaged.zip'), 'wb') as o:
    o.write(b'PK\x03\x04' + os.urandom(4000))
EOF
(cd "$F/tree" && "$SEVENZ" a -bso0 -bsp0 -t7z -pSECRET -mhe=on "$F/secret.7z" . >/dev/null)
(cd "$F/tree" && "$SEVENZ" a -bso0 -bsp0 -tzip -mem=AES256 -pSECRET "$F/locked.zip" top.txt docs >/dev/null)
cp "$SAMPLES/rar5_encrypted_filenames.rar" "$F/names.rar"

echo "LikeOS Archiver UI tests on :$D, screenshots in $SHOTS"

# ---- the viewer: zip ---------------------------------------------------------------

mark viewer-zip
run --open "$F/sample.zip"
VPID=$LAST
V=$(win "sample.zip - LikeOS Archiver")
[ -n "$V" ]; check $? "viewer window for sample.zip"
traced "listed" ; check $? "zip listing read"
focus "$V"
shot 01-viewer-zip-top
keys Return
traced "folder /docs "; check $? "Enter opens the folder docs"
shot 02-viewer-zip-docs
# docs holds: sub/, inner.zip, notes.txt (folders first, then by name).
keys End Return
traced "open .*notes.txt"; check $? "a double-clicked file is unpacked and opened"
for _ in $(seq 25); do [ -s "$OPENED" ] && break; sleep 0.2; done
grep -q "notes.txt" "$OPENED" 2>/dev/null; check $? "the opener got the unpacked file"
f=$(grep -m1 notes.txt "$OPENED" 2>/dev/null)
[ -n "$f" ] && [ "$(cat "$f" 2>/dev/null)" = "notes" ]; check $? "the opened copy holds the entry"
case "$f" in "$XDG_RUNTIME_DIR"/likeos-archiver/view-*) ok "opened from the private folder";;
*) bad "opened from the private folder ($f)";; esac
focus "$V"
keys Home Down Return
traced "nested .*inner.zip"; check $? "an archive inside opens in a viewer of its own"
N=$(win "inner.zip - LikeOS Archiver")
[ -n "$N" ]; check $? "nested viewer window"
traced "listed 1 entries"; check $? "nested listing"
shot 03-viewer-nested
focus "$N"
keys ctrl+w
sleep 0.5
focus "$V"
# Unpack selected: notes.txt into a folder of our choosing.
keys End alt+s
U=$(win "^Unpack selected$")
[ -n "$U" ]; check $? "Unpack selected dialog"
shot 04-unpack-selected-dialog
focus "$U"
keys alt+t ctrl+a
typ "$W/out-selected"
keys Return
traced "job Unpacking sample.zip: ok"; check $? "selected item unpacked"
[ -f "$W/out-selected/notes.txt" ] && [ ! -e "$W/out-selected/docs" ]
check $? "the selected file lands without its folder"
focus "$V"
keys BackSpace
traced "folder / (3 items)"; check $? "Backspace goes up"
keys alt+t
traced "job Testing sample.zip: ok"; check $? "Test archive"
T=$(win "There are no errors")
[ -n "$T" ]; check $? "test result shown"
shot 05-test-result
[ -n "$T" ] && { focus "$T"; keys Return; }
focus "$V"
keys alt+p
P=$(win "^Properties$")
[ -n "$P" ]; check $? "Properties"
shot 06-properties
[ -n "$P" ] && { focus "$P"; keys Escape; }
priv=$(ls -d "$XDG_RUNTIME_DIR"/likeos-archiver/view-* 2>/dev/null | head -1)
focus "$V"
keys ctrl+w
gone "$VPID"; check $? "viewer closes"
[ -n "$priv" ] && [ ! -e "$priv" ]; check $? "its private folder is removed"

# ---- the viewer: encrypted names, rar, damaged ------------------------------------

mark viewer-7z
run --open "$F/secret.7z"
VPID=$LAST
Q=$(win "^Enter password$")
[ -n "$Q" ]; check $? "7z with encrypted names asks for the password"
shot 07-password
focus "$Q"
typ "wrong"
keys Return
sleep 1.5
Q=$(win "^Enter password$" 10)
[ -n "$Q" ]; check $? "a wrong password is asked again"
shot 08-password-wrong
focus "$Q"
typ "SECRET"
keys Return
traced "listed"; check $? "the right password lists the archive"
V=$(win "secret.7z - LikeOS Archiver")
shot 09-viewer-7z
focus "$V"
keys ctrl+w
gone "$VPID"; check $? "7z viewer closes"

mark viewer-rar
run --open "$F/names.rar"
VPID=$LAST
Q=$(win "^Enter password$")
[ -n "$Q" ]; check $? "rar with encrypted names asks for the password"
focus "$Q"
typ "password"
keys Return
traced "listed" 20; check $? "rar listed through 7-Zip"
V=$(win "names.rar - LikeOS Archiver")
shot 10-viewer-rar
focus "$V"
keys ctrl+w
gone "$VPID"; check $? "rar viewer closes"

mark viewer-damaged
run --open "$F/damaged.zip"
VPID=$LAST
traced "cannot open"; check $? "a damaged archive says it cannot be opened"
V=$(win "damaged.zip - LikeOS Archiver")
[ -n "$V" ]; check $? "and keeps its window, with the reason"
shot 11-viewer-damaged
focus "$V"
keys ctrl+w
gone "$VPID"; check $? "damaged viewer closes"

mark viewer-cancel-password
run --open "$F/secret.7z"
VPID=$LAST
Q=$(win "^Enter password$")
focus "$Q"
keys Escape
traced "listing needs a password"; check $? "cancelling the password leaves the window with a button"
V=$(win "secret.7z - LikeOS Archiver")
shot 12-viewer-password-cancelled
focus "$V"
keys ctrl+w
gone "$VPID"; check $? "viewer closes"

# ---- the Unpack dialog -------------------------------------------------------------

mark extract-dialog
mkdir -p "$W/x1" && cp "$F/sample.tar.gz" "$W/x1/"
run --extract-dialog "$W/x1/sample.tar.gz"
XPID=$LAST
U=$(win "^Unpack$")
[ -n "$U" ]; check $? "Unpack dialog"
shot 13-unpack-dialog
focus "$U"
keys Return
gone "$XPID" 30; check $? "unpacked and ended"
[ -f "$W/x1/sample/docs/notes.txt" ] && [ ! -e "$W/x1/sample/sample" ]
check $? "into sample/ without nesting twice"

mark extract-password
mkdir -p "$W/x2" && cp "$F/locked.zip" "$W/x2/"
run --extract-here "$W/x2/locked.zip"
XPID=$LAST
Q=$(win "^Enter password$")
[ -n "$Q" ]; check $? "an encrypted zip asks for the password while unpacking"
focus "$Q"
typ "nope"
keys Return
sleep 1.5
Q=$(win "^Enter password$" 10)
[ -n "$Q" ]; check $? "and again after a wrong one"
traced "password for locked.zip: \\(top\\.txt\\|docs/[a-z]\\)"
check $? "the question names the item in the archive"
! grep -q "password for .*\.lkpart-" "$LOG"; check $? "never a temporary name"
shot 14-unpack-password-wrong
focus "$Q"
typ "SECRET"
keys Return
gone "$XPID" 30; check $? "unpacked with the right password"
[ "$(cat "$W/x2/top.txt" 2>/dev/null)" = "the top file" ]; check $? "the encrypted file's content"

mark extract-conflict
mkdir -p "$W/x3" && cp "$F/sample.zip" "$W/x3/" && echo "older" >"$W/x3/top.txt"
run --extract-here "$W/x3/sample.zip"
XPID=$LAST
C=$(win "^Confirm file replace$")
[ -n "$C" ]; check $? "a name taken asks"
shot 15-conflict
focus "$C"
keys Return
gone "$XPID" 30; check $? "Yes replaces and the job ends"
[ "$(cat "$W/x3/top.txt" 2>/dev/null)" = "the top file" ]; check $? "the file was replaced"

# ---- the Add dialog ----------------------------------------------------------------

mark add-dialog
mkdir -p "$W/a1" && cp -r "$F/tree" "$W/a1/project"
run --add-dialog "$W/a1/project"
APID=$LAST
A=$(win "^Add to archive$")
[ -n "$A" ]; check $? "Add dialog"
shot 16-add-dialog
focus "$A"
keys alt+p
typ "pw"
keys alt+r
typ "pw"
shot 17-add-dialog-password
keys Return
gone "$APID" 30; check $? "packed and ended"
[ -f "$W/a1/project.zip" ]; check $? "project.zip made"
"$SEVENZ" t -ppw "$W/a1/project.zip" >/dev/null 2>&1; check $? "it tests whole with the password"
"$SEVENZ" t -pwrong "$W/a1/project.zip" >/dev/null 2>&1; [ $? != 0 ]; check $? "and is encrypted"

mark add-7z
run --add-dialog "$W/a1/project"
APID=$LAST
A=$(win "^Add to archive$")
focus "$A"
keys alt+f Down
shot 18-add-dialog-7z
keys Escape     # closes the list
keys Escape     # and then the dialog
gone "$APID" 10
check $? "Cancel closes the Add dialog"

mark add-quick
run --add xz "$W/a1/project/top.txt"
gone "$LAST" 20
[ -f "$W/a1/project/top.txt.xz" ]; check $? "Add to top.txt.xz packs the one file"
run --add xz "$W/a1/project/docs"
gone "$LAST" 20
[ -f "$W/a1/project/docs.tar.xz" ]; check $? "Add to docs.tar.xz packs a folder as tar.xz"

# ---- the progress window: Pause, Cancel --------------------------------------------

mark progress
mkdir -p "$W/big/data"
head -c 160M /dev/urandom >"$W/big/data/blob.bin"
run --add tar.bz2 "$W/big/data"
PPID_=$LAST
G=$(win "Packing data.tar.bz2")
[ -n "$G" ]; check $? "progress window"
sleep 2
shot 19-progress
focus "$G"
keys alt+p
sleep 1
shot 20-progress-paused
keys Escape
sleep 0.5
S=$(win "^Stop packing$" 10)
[ -n "$S" ]; check $? "Cancel asks first"
shot 21-progress-cancel-question
focus "$S"
keys Return
gone "$PPID_" 30; check $? "stopped"
[ ! -e "$W/big/data.tar.bz2" ] && [ -z "$(ls -A "$W/big" | grep -v '^data$')" ]
check $? "nothing left behind"
grep -q "job Packing data.tar.bz2: cancelled" "$LOG"; check $? "reported as cancelled"

# ---- Explorer's Archive menu -------------------------------------------------------

if [ -x "$BIN/likeos-explorer" ]; then
	mark explorer
	mkdir -p "$W/e" && cp "$F/sample.zip" "$W/e/"
	"$BIN/likeos-explorer" "$W/e/sample.zip" >>"$LOG" 2>&1 &
	EPID=$!
	PIDS+=($EPID)
	E=$(timeout 20 "$XDO" search --sync --onlyvisible --pid "$EPID" 2>/dev/null | tail -1)
	[ -n "$E" ]; check $? "Explorer window"
	sleep 1.5
	focus "$E"
	# A right click on the archive's row (the first row of the list).
	"$XDO" mousemove --window "$E" 270 171 click 3
	sleep 0.3
	sleep 0.8
	shot 22-explorer-menu
	"$XDO" type --delay 60 "a" 2>/dev/null
	sleep 0.8
	shot 23-explorer-archive-submenu
	keys h
	traced "job Unpacking sample.zip: ok" 20
	check $? "Explorer's Archive > Unpack here ran the archiver"
	[ -f "$W/e/top.txt" ]; check $? "the files are beside the archive"
	sleep 1.5
	shot 24-explorer-after-unpack
	kill "$EPID" 2>/dev/null

	# ---- drag and drop between Explorer and the viewer -------------------------

	# A drag with the mouse, from one point of the screen to another, in
	# steps (the places see the pointer move over them).
	drag() { # X1 Y1 X2 Y2
		local i
		"$XDO" mousemove "$1" "$2"
		sleep 0.3
		"$XDO" mousedown 1
		sleep 0.2
		for i in 1 2 3 4 5 6; do
			"$XDO" mousemove $(($1 + i * 4)) $(($2 + i * 2))
			sleep 0.05
		done
		for i in $(seq 1 20); do
			"$XDO" mousemove $(($1 + ($3 - $1) * i / 20)) $(($2 + ($4 - $2) * i / 20))
			sleep 0.05
		done
		sleep 0.5
		"$XDO" mouseup 1
		sleep 0.5
	}
	place() { # WINDOW X Y W H
		"$XDO" windowsize --sync "$1" "$4" "$5" 2>/dev/null
		"$XDO" windowmove --sync "$1" "$2" "$3" 2>/dev/null
		sleep 0.5
	}

	mark dnd-out
	mkdir -p "$W/d/out" "$W/d/in"
	cp "$F/locked.zip" "$W/d/"
	echo "dropped in" >"$W/d/in/dropped.txt"
	run --open "$W/d/locked.zip"
	VPID=$LAST
	V=$(win "locked.zip - LikeOS Archiver")
	traced "listed"
	place "$V" 0 0 620 560
	"$BIN/likeos-explorer" "$W/d/out" >>"$LOG" 2>&1 &
	EPID=$!
	PIDS+=($EPID)
	E=$(timeout 20 "$XDO" search --sync --onlyvisible --pid "$EPID" 2>/dev/null | tail -1)
	place "$E" 640 0 620 560
	shot 25-dnd-windows
	# top.txt: the list's second row (the folder docs comes first),
	# selected with a click, then dragged.
	"$XDO" mousemove $((0 + DND_VX)) $((0 + DND_VY2)) click 1
	sleep 0.5
	drag $((0 + DND_VX)) $((0 + DND_VY2)) 950 300
	Q=$(win "^Enter password$" 10)
	[ -n "$Q" ]; check $? "items dragged out of an encrypted archive ask for the password at the drop"
	shot 26-dnd-out-password
	focus "$Q"
	typ "SECRET"
	keys Return
	for _ in $(seq 50); do [ -f "$W/d/out/top.txt" ] && break; sleep 0.2; done
	[ "$(cat "$W/d/out/top.txt" 2>/dev/null)" = "the top file" ]
	check $? "and are unpacked where they were dropped"
	traced "dropped out to $W/d/out"; check $? "into the folder the drop named"

	mark dnd-in
	kill "$EPID" 2>/dev/null
	"$BIN/likeos-explorer" "$W/d/in" >>"$LOG" 2>&1 &
	EPID=$!
	PIDS+=($EPID)
	E=$(timeout 20 "$XDO" search --sync --onlyvisible --pid "$EPID" 2>/dev/null | tail -1)
	place "$E" 640 0 620 560
	# A new viewer: the password of the one before is not known to it.
	focus "$V"
	keys ctrl+w
	gone "$VPID" 10
	run --open "$W/d/locked.zip"
	VPID=$LAST
	V=$(win "locked.zip - LikeOS Archiver")
	traced "listed"
	place "$V" 0 0 620 560
	shot 27-dnd-in-windows
	drag $((640 + DND_EX)) $((0 + DND_EY)) 300 400
	A=$(win "^Add to archive$" 10)
	[ -n "$A" ]; check $? "files dropped on the viewer ask before they are added"
	shot 28-dnd-in-confirm
	focus "$A"
	keys Return
	Q=$(win "^Enter password$" 10)
	[ -n "$Q" ]; check $? "an encrypted archive asks for its password first"
	focus "$Q"
	typ "wrong"
	keys Return
	sleep 1.5
	Q=$(win "^Enter password$" 10)
	[ -n "$Q" ]; check $? "a wrong one is asked again, nothing added with it"
	traced "password does not fit"; check $? "the wrong password was tried"
	shot 29-dnd-in-password-wrong
	focus "$Q"
	typ "SECRET"
	keys Return
	traced "job Packing locked.zip: ok" 30; check $? "the dropped file is added"
	"$SEVENZ" l -pSECRET "$W/d/locked.zip" 2>/dev/null | grep -q " dropped.txt$"
	check $? "at the top of the archive"
	"$SEVENZ" t -pSECRET "$W/d/locked.zip" >/dev/null 2>&1; check $? "the archive tests whole with its password"
	! "$SEVENZ" t -pnope "$W/d/locked.zip" >/dev/null 2>&1; check $? "and the added file is encrypted too"
	sleep 1
	shot 30-dnd-in-added
	focus "$V"
	keys ctrl+w
	gone "$VPID" 10
	kill "$EPID" 2>/dev/null
fi

echo
echo "$pass passed, $fail failed"
[ "$fail" = 0 ]

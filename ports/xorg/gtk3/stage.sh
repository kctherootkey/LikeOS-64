#!/bin/sh
# Copy the shipped subset of the GTK3 stack into an image staging tree.
#
# The counterpart of ../stage.sh, and the same reasoning: the sysroot is a BUILD
# artifact holding static archives, headers, pkg-config descriptions and host
# tooling, none of which belong on the image.  This picks out what the running
# system needs -- about 55MB of a sysroot that is several hundred.
#
# Every item is guarded, so the script is correct at any point in the port: what
# has been built is staged and what has not is skipped.  An image without GTK3
# is a working image; one that silently half-contains it is not.
#
# Usage:  stage.sh <staging-root>
#
# Copyright (C) 2026 The LikeOS Project

set -eu

here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../../.." && pwd)
SYSROOT="${LIKEOS_SYSROOT:-$root/build/xorg-sysroot}"
HOSTTOOLS="$here/../.hosttools"
DEST=${1:?usage: stage.sh <staging-root>}

[ -d "$SYSROOT/usr/lib" ] || exit 0

mkdir -p "$DEST/lib" "$DEST/usr/bin" "$DEST/usr/local/bin"

staged=0

# ---------------------------------------------------------------------------
# Shared libraries.
#
# To /lib, where this system keeps them and where every binary looks
# (-rpath /lib).  Only the real files and their SONAME links: the unversioned
# .so names exist for the linker at build time and nothing loads them.
#
# Named one by one rather than copied wholesale.  ../stage.sh already takes
# everything matching usr/lib/*.so.*, which is how the X libraries get there;
# repeating that here would copy each of them a second time, and would also
# sweep up the static archives' companions and the -gdb.py scripts.  A list is
# longer but says exactly what the image is expected to contain.
# ---------------------------------------------------------------------------
stage_lib() {
	for f in "$SYSROOT"/usr/lib/"$1".so.*; do
		[ -e "$f" ] || continue
		case "$f" in
		*-gdb.py) continue ;;
		esac
		base=$(basename "$f")
		if [ -L "$f" ]; then
			cp -a "$f" "$DEST/lib/$base"
		else
			cp "$f" "$DEST/lib/$base"
		fi
		staged=$((staged + 1))
	done
}

# The C++ runtime.  Needed by HarfBuzz -- which Pango cannot do without -- so
# by every GTK program whether or not it is itself C++.
stage_lib libstdc++
# ...and the half of it GCC keeps in a separate library: the outlined atomic
# operations.  WebKit's lock-free structures do 128-bit compare-and-swap,
# which GCC compiles to __atomic_*_16 calls that only this library answers.
stage_lib libatomic

# GLib, and the object and I/O layers above it.
for l in libglib-2.0 libgobject-2.0 libgio-2.0 libgmodule-2.0 libgthread-2.0; do
	stage_lib "$l"
done

# What GLib itself needs: closures for GObject signals, and GRegex.
stage_lib libffi
stage_lib libpcre2-8

# Character sets and translations.  libiconv is the reason a mail client can
# read a message in an encoding it has never heard of; libintl is what every
# package above links for its own strings.
stage_lib libcharset
stage_lib libiconv
stage_lib libintl

# Text: shaping, bidirectional ordering, layout.
stage_lib libharfbuzz
stage_lib libharfbuzz-gobject
stage_lib libharfbuzz-subset
stage_lib libfribidi
for l in libpango-1.0 libpangocairo-1.0 libpangoft2-1.0; do stage_lib "$l"; done

# Drawing and images.
stage_lib libcairo
stage_lib libcairo-gobject
stage_lib libgdk_pixbuf-2.0
stage_lib libtiff

# The toolkit.
stage_lib libatk-1.0
stage_lib libepoxy

# The stub libEGL (ports/xorg/egl-stub/, installed by import-egl-headers.sh).
# It has to be ON THE IMAGE, not just in the sysroot: epoxy dlopen's
# libEGL.so.1 at run time -- it is not a DT_NEEDED of anything, so no
# dependency walk brings it along -- and epoxy abort()s the process when the
# file is missing rather than reporting that EGL is unavailable.  Every entry
# point returns 0 so a caller that probes for EGL is answered "no" instead of
# being killed.
stage_lib libEGL
stage_lib libgdk-3
stage_lib libgtk-3

# Mesa: real OpenGL over llvmpipe.  libEGL above is now Mesa's own (the stub
# stepped aside the moment Mesa installed -- see import-egl-headers.sh).
# libGL/libGLESv2 for the APIs, libglapi as their shared dispatch,
# libgallium as the driver megalibrary, and libLLVM because llvmpipe JITs
# its rasterizers at run time.  The DRI driver directory is dlopen'd by
# Mesa's loader with its own search path, so it is copied as a tree.
for l in libGL libGLESv2 libLLVM libGLU; do stage_lib "$l"; done
# The gallium megalibrary carries the version INSIDE the name
# (libgallium-25.3.6.so, no .so.N chain), so stage_lib's pattern misses it.
for f in "$SYSROOT"/usr/lib/libgallium-*.so; do
	[ -e "$f" ] || continue
	cp "$f" "$DEST/lib/$(basename "$f")"
	staged=$((staged + 1))
done
# The DRI driver directory: dril's swrast_dri.so, the legacy-ABI shim the
# X server's GLX dlopen()s at the path baked in from dri.pc (/usr/lib/dri).
# Mesa's own client loaders do not use it -- they open libgallium directly.
if [ -d "$SYSROOT/usr/lib/dri" ]; then
	mkdir -p "$DEST/usr/lib/dri"
	for f in "$SYSROOT"/usr/lib/dri/*; do
		[ -e "$f" ] || continue
		cp -a "$f" "$DEST/usr/lib/dri/"
		staged=$((staged + 1))
	done
fi
# The GBM backend directory, next door to it and just as dlopen'd: libgbm
# loads its DRI backend from a path baked in at build time (/usr/lib/gbm),
# and without dri_gbm.so there the loader reports "failed to open dri" and
# gbm_create_device() fails.  That is what the display manager builds its
# EGL display on, so glamor gets no device and the server falls back to
# software rendering with every accelerated driver on the image unused.
if [ -d "$SYSROOT/usr/lib/gbm" ]; then
	mkdir -p "$DEST/usr/lib/gbm"
	for f in "$SYSROOT"/usr/lib/gbm/*; do
		[ -e "$f" ] || continue
		cp -a "$f" "$DEST/usr/lib/gbm/"
		staged=$((staged + 1))
	done
fi
if [ -d "$SYSROOT/usr/share/drirc.d" ]; then
	mkdir -p "$DEST/usr/share/drirc.d"
	cp -a "$SYSROOT"/usr/share/drirc.d/* "$DEST/usr/share/drirc.d/" 2>/dev/null || true
fi
# The GL demo clients: the standard first question on a new GL stack is
# "does glxinfo run", so they belong on the image.  anglecheck is the port's
# own (user/bin/tests/anglecheck.cpp, built against the WebKit tree's ANGLE
# archives): it replays WebKit's WebGL context creation step by step and
# prints the first EGL error, which the browser's release build never does.
for b in glxinfo glxgears glxgears_fbconfig eglinfo eglgears_x11 \
	es2_info es2gears_x11 es2tri anglecheck gltile cpucheck; do
	if [ -x "$SYSROOT/usr/bin/$b" ]; then
		cp "$SYSROOT/usr/bin/$b" "$DEST/usr/bin/$b"
		staged=$((staged + 1))
	fi
done

# Claws Mail's own dependencies: TLS, the mail protocols, spell checking, and
# the protocol that tells the window manager an application is starting.
for l in libgmp libnettle libhogweed libtasn1 libgnutls; do stage_lib "$l"; done

# MPFR, for gdb.  Not a Claws dependency and not staged with the TLS chain
# above for that reason -- it is here because this is the script that puts
# sysroot libraries on the image, and gdb records a NEEDED on it.  Without this
# gdb is copied onto the image and then refuses to start, naming a library
# nothing else on the system uses.
stage_lib libmpfr
stage_lib libetpan
stage_lib libenchant-2
stage_lib libhunspell-1.7
stage_lib libstartup-notification-1

# Mousepad: the editing widget and the XML parser it reads its syntax
# definitions with.  libmousepad is the program itself -- the binary in
# /usr/bin is a main() and nothing else, with every line of the editor in this
# library beside it.
stage_lib libxml2
stage_lib libgtksourceview-4
stage_lib libmousepad
# Mousepad scans its plugin directory at start and says so when it is
# missing; no plugin is built (see build.sh), so it is there and empty.
mkdir -p "$DEST/usr/lib/mousepad/plugins"

# PCManFM: the file-management library, its GTK half, the XML/string helpers
# shared with menu-cache, and menu-cache itself.
stage_lib libfm
stage_lib libfm-gtk3
stage_lib libfm-extra
stage_lib libmenu-cache

# GTK 2, for HexChat -- whose stable line is a GTK+ 2 program and has been for
# its whole life.  Only the two toolkit libraries are new: everything below
# them (GLib, Pango, Cairo, ATK, gdk-pixbuf) is shared with GTK 3 and is
# already staged above.
stage_lib libgtk-x11-2.0
stage_lib libgdk-x11-2.0

# xfce4-terminal, from the bottom up.
#
# VTE is the terminal emulator proper -- the escape-sequence parser, the screen
# model, the selection and the scrollback -- and the three below it are its
# own dependencies: lz4 compresses the scrollback in memory, simdutf validates
# every byte arriving from the child, and fmt is the C++ formatting library
# its code is written against.
stage_lib liblz4
stage_lib libsimdutf
stage_lib libfmt
stage_lib libvte-2.91

# The Xfce libraries above VTE: helpers, the settings client, the shared
# widgets, and the accelerator handling the terminal binds its keys with.
stage_lib libxfce4util
stage_lib libxfconf-0
stage_lib libxfce4ui-2
stage_lib libxfce4kbd-private-3

# The session bus.  xfconf is a daemon and a client library that find each
# other over it; with no bus the terminal warns once and forgets every
# preference it is given.
stage_lib libdbus-1

# The WebKit platform, bottom up: Unicode, storage, image and font
# decompression, crypto, HTTP -- then the engine's own two libraries.
for l in libicuuc libicui18n libicudata; do stage_lib "$l"; done
stage_lib libsqlite3
stage_lib libbrotlicommon
stage_lib libbrotlidec
stage_lib libwoff2common
stage_lib libwoff2dec
for l in libsharpyuv libwebp libwebpdemux libwebpmux; do stage_lib "$l"; done
stage_lib libgpg-error
stage_lib libgcrypt
stage_lib libpsl
stage_lib libnghttp2
stage_lib libxslt
stage_lib libsoup-3.0
# The libraries behind WebKit's distribution-default options: colour
# management, hyphenation, credential storage, gamepads, and GStreamer --
# the media stack under <video>, <audio>, Web Audio, Media Source and
# WebCodecs.
stage_lib liblcms2
stage_lib libhyphen
stage_lib libsecret-1
stage_lib libmanette-0.2
for l in libgstreamer-1.0 libgstbase-1.0 libgstcontroller-1.0 libgstnet-1.0 \
	libgstallocators-1.0 libgstapp-1.0 libgstaudio-1.0 libgstfft-1.0 \
	libgstgl-1.0 libgstpbutils-1.0 libgstriff-1.0 libgstrtp-1.0 \
	libgstrtsp-1.0 libgstsdp-1.0 libgsttag-1.0 libgstvideo-1.0 \
	libgstcodecparsers-1.0 libgstcodecs-1.0 libgstva-1.0; do
	stage_lib "$l"
done
# FFmpeg, whose decoders gst-libav's plugin wraps (H.264, H.265, VP8, VP9).
# the scaler and resampler are what the ffmpeg/ffprobe programs link
for l in libavutil libavcodec libavformat libavfilter libswscale libswresample; do stage_lib "$l"; done
stage_lib libjavascriptcoregtk-4.1
stage_lib libwebkit2gtk-4.1

# The graphical login: the library a greeter talks to LightDM through, and
# the keyboard-layout registry it links.
stage_lib libxklavier
stage_lib liblightdm-gobject-1

# Chromium's system libraries.
#
# Accessibility: the AT-SPI client library and the bridge that publishes an
# ATK tree on the accessibility bus (ATK itself is staged with the toolkit
# above).
stage_lib libatspi
stage_lib libatk-bridge-2.0
#
# NSPR and NSS: the certificate database and client certificates.  Both
# projects name their libraries without a version (SONAME libnss3.so, and so
# on), so stage_lib's .so.* pattern does not match them and each is copied by
# its plain name.  Three of them are never a DT_NEEDED of anything and are
# loaded by NSS itself, from the directory libnss3.so was loaded from:
# libsoftokn3.so (the software token -- the keys and the database),
# libfreeblpriv3.so (the cryptography under it; libfreebl3.so is the older
# name's loader) and libnssckbi.so (the built-in root certificates, which
# Chromium loads as the "Root Certs" module).  libnsssysinit.so is the module
# that points NSS at a system-wide database when a program asks for one.
for l in libnspr4 libplc4 libplds4 libnss3 libnssutil3 libsmime3 libssl3 \
	libsoftokn3 libfreebl3 libfreeblpriv3 libnssckbi libnsssysinit; do
	[ -f "$SYSROOT/usr/lib/$l.so" ] || continue
	cp "$SYSROOT/usr/lib/$l.so" "$DEST/lib/$l.so"
	staged=$((staged + 1))
done

# ---------------------------------------------------------------------------
# Programs.
# ---------------------------------------------------------------------------
if [ -f "$SYSROOT/usr/bin/claws-mail" ]; then
	cp "$SYSROOT/usr/bin/claws-mail" "$DEST/usr/bin/claws-mail"
	staged=$((staged + 1))
fi

# The file manager, the editor, and the two small programs libfm installs
# beside itself: libfm-pref-apps sets which application opens which kind of
# file, and lxshortcut edits a .desktop entry -- both are reachable from
# PCManFM's own menus, so leaving either out turns a menu item into nothing
# happening.
for b in pcmanfm mousepad libfm-pref-apps lxshortcut; do
	[ -f "$SYSROOT/usr/bin/$b" ] || continue
	cp "$SYSROOT/usr/bin/$b" "$DEST/usr/bin/$b"
	staged=$((staged + 1))
done

# The desktop applications this port exists for beside Claws: a
# calculator, a terminal emulator and an IRC client; and the shell's media
# player and image viewer (user/bin/shell, which the top-level Makefile builds
# and installs into this sysroot after the port).
#
# xfconf-query is the settings store's command-line face -- the only way to
# read or set a preference without the dialog that owns it, and the first
# thing to reach for when a setting does not stick.
for b in galculator xfce4-terminal hexchat xfconf-query mediaplayer \
	imageviewer; do
	[ -f "$SYSROOT/usr/bin/$b" ] || continue
	cp "$SYSROOT/usr/bin/$b" "$DEST/usr/bin/$b"
	staged=$((staged + 1))
done

# The file manager (user/bin/shell/likeos-explorer, installed into the sysroot
# like the media player above), and the test program for its
# file-management backend -- run on the system itself it checks the real
# filesystems, inotify and the Trash, not the build host's -- and LikeOS
# Archiver, built in the same project (the Archive menu's commands and the
# archive viewer).  Their schema and desktop entries arrive with everyone
# else's below.
for b in likeos-explorer explorer-backend-test likeos-archiver; do
	[ -f "$SYSROOT/usr/bin/$b" ] || continue
	cp "$SYSROOT/usr/bin/$b" "$DEST/usr/bin/$b"
	staged=$((staged + 1))
done

# Task Viewer (user/bin/shell/likeos-taskviewer, installed into the sysroot
# like Explorer): the running apps and processes, performance, users,
# services and startup programs.  Its desktop entry arrives with everyone
# else's below, its icon with the hicolor theme.
if [ -f "$SYSROOT/usr/bin/likeos-taskviewer" ]; then
	cp "$SYSROOT/usr/bin/likeos-taskviewer" "$DEST/usr/bin/likeos-taskviewer"
	staged=$((staged + 1))
fi

# Device Viewer (user/bin/shell/likeos-deviceviewer, installed into the
# sysroot like Task Viewer): all the hardware and whether a driver runs each
# device; Settings opens it.  Its desktop entry and icon arrive like Task
# Viewer's; the hardware databases it names devices from (/usr/share/hwdata)
# are staged by the top-level Makefile from res/hwdata.
if [ -f "$SYSROOT/usr/bin/likeos-deviceviewer" ]; then
	cp "$SYSROOT/usr/bin/likeos-deviceviewer" "$DEST/usr/bin/likeos-deviceviewer"
	staged=$((staged + 1))
fi

# The web browser, the language it embeds (interpreter and compiler both --
# luakit's configuration IS Lua, so the tools belong beside it), and the
# database shell for the storage everything above keeps in SQLite.
for b in luakit lua luac sqlite3; do
	[ -f "$SYSROOT/usr/bin/$b" ] || continue
	cp "$SYSROOT/usr/bin/$b" "$DEST/usr/bin/$b"
	staged=$((staged + 1))
done

# The session bus: the daemon, and the tools that start it and look inside it.
#
# dbus-launch is what xinitrc starts the bus with; dbus-run-session is the
# same thing scoped to one command.  dbus-send and dbus-monitor are how a bus
# problem is diagnosed from a shell -- without them a service that fails to
# activate gives no way at all to ask why.  dbus-uuidgen writes the machine
# id, which the daemon refuses to start without.
#
# NOT dbus-daemon-launch-helper: it is the setuid helper that starts SYSTEM
# services on demand as another user.  The system bus runs (init starts it
# for the graphical login), but nothing on the image is started by it: its
# one service, LightDM, is started by likeos-dm and only owns its name.
for b in dbus-daemon dbus-launch dbus-run-session dbus-send dbus-monitor \
	dbus-uuidgen dbus-cleanup-sockets dbus-update-activation-environment; do
	[ -f "$SYSROOT/usr/bin/$b" ] || continue
	cp "$SYSROOT/usr/bin/$b" "$DEST/usr/bin/$b"
	staged=$((staged + 1))
done

# The GLib and fontconfig command-line tools.  Small, and each answers a
# question that is otherwise unanswerable on a running system: what settings a
# schema holds, what a font name resolves to, what a URI scheme maps to.
# vainfo asks the VA-API driver what it decodes; ffmpeg and ffprobe are the
# command-line way to run a decode (ffmpeg -hwaccel vaapi -i x.mp4 -f null -)
# and to read what a file holds.
for b in gio gsettings gdbus gapplication fc-list fc-match fc-cache \
	gst-launch-1.0 gst-inspect-1.0 gst-discoverer-1.0 gst-typefind-1.0 \
	gst-device-monitor-1.0 gst-play-1.0 vainfo ffmpeg ffprobe; do
	[ -f "$SYSROOT/usr/bin/$b" ] || continue
	cp "$SYSROOT/usr/bin/$b" "$DEST/usr/bin/$b"
	staged=$((staged + 1))
done

# The C++ runtime's own test program -- the first thing to run when a C++
# program misbehaves in a way that looks like the language rather than the
# program.  Alongside the other diagnostics in /usr/local/bin.
if [ -f "$root/build/testcxx" ]; then
	cp "$root/build/testcxx" "$DEST/usr/local/bin/testcxx"
	staged=$((staged + 1))
fi

# ---------------------------------------------------------------------------
# Programs that other programs RUN, by a path compiled into the caller.
#
# None of these is ever typed at a prompt, and each one's absence is a feature
# that silently does not work -- or worse:
#
#   menu-cached        the menu server.  libmenu-cache forks it the first time
#                      anything asks for the application menu, and it does not
#                      cope with it being missing: the call is
#                      g_error("failed to find menu-cached"), and g_error
#                      ABORTS.  So a PCManFM on an image without this does not
#                      show an empty menu, it dies opening one.
#   menu-cache-gen     what menu-cached runs in turn to parse the .menu file
#                      and the .desktop files it names.
#   gio-launch-desktop GLib's own launcher.  Every "open this file with that
#                      application" in the system goes through it --
#                      g_desktop_app_info_launch_uris() spawns this rather
#                      than the target program directly, so that the child is
#                      reparented away from the caller.
#
# The paths are the ones compiled in (MENUCACHE_LIBEXECDIR, GLib's LIBEXECDIR),
# so these keep the layout they were built with rather than moving to /usr/bin.
# ---------------------------------------------------------------------------
if [ -d "$SYSROOT/usr/libexec" ]; then
	# gst-plugin-scanner: GStreamer forks it to load each plugin once and
	# record what it provides in the registry cache; without it every
	# plugin is loaded into the calling process instead.
	for h in menu-cache/menu-cached menu-cache/menu-cache-gen \
		gio-launch-desktop gstreamer-1.0/gst-plugin-scanner; do
		[ -f "$SYSROOT/usr/libexec/$h" ] || continue
		mkdir -p "$DEST/usr/libexec/$(dirname "$h")"
		cp "$SYSROOT/usr/libexec/$h" "$DEST/usr/libexec/$h"
		staged=$((staged + 1))
	done
fi

# The settings daemon, at the path its D-Bus service file names.
#
# Nothing on the image starts xfconfd.  The bus does, the first time anything
# asks for org.xfce.Xfconf -- which is what xfce4-terminal does as it starts.
# The path in org.xfce.Xfconf.service is absolute and compiled in, so this
# keeps the layout it was built with rather than moving to /usr/bin.
if [ -f "$SYSROOT/usr/lib/xfce4/xfconf/xfconfd" ]; then
	mkdir -p "$DEST/usr/lib/xfce4/xfconf"
	cp "$SYSROOT/usr/lib/xfce4/xfconf/xfconfd" \
		"$DEST/usr/lib/xfce4/xfconf/xfconfd"
	staged=$((staged + 1))
fi

# The accessibility bus, at the paths compiled into its service files.
#
# Nothing on the image starts these.  A program that turns accessibility on
# (Chromium does when asked to) calls org.a11y.Bus.GetAddress on the session
# bus, and the session bus starts at-spi-bus-launcher from
# org.a11y.Bus.service (staged with the other session services below).  The
# launcher runs a private dbus-daemon with accessibility.conf, and that bus in
# turn starts at-spi2-registryd from its own service directory,
# accessibility-services.  Without the launcher the address request fails and
# the program carries on without an accessibility tree, which is the state
# before this was here.
if [ -f "$SYSROOT/usr/libexec/at-spi-bus-launcher" ]; then
	mkdir -p "$DEST/usr/libexec" "$DEST/usr/share/defaults/at-spi2" \
		"$DEST/usr/share/dbus-1/accessibility-services"
	for h in at-spi-bus-launcher at-spi2-registryd; do
		[ -f "$SYSROOT/usr/libexec/$h" ] || continue
		cp "$SYSROOT/usr/libexec/$h" "$DEST/usr/libexec/$h"
		staged=$((staged + 1))
	done
	cp "$SYSROOT/usr/share/defaults/at-spi2/accessibility.conf" \
		"$DEST/usr/share/defaults/at-spi2/accessibility.conf"
	for f in "$SYSROOT"/usr/share/dbus-1/accessibility-services/*.service; do
		[ -f "$f" ] || continue
		cp "$f" "$DEST/usr/share/dbus-1/accessibility-services/"
	done
	staged=$((staged + 1))
fi

# WebKit's auxiliary processes, at the paths compiled into the library: every
# web view is really these two processes reached over sockets, so a missing
# WebKitWebProcess is not a degraded browser, it is a blank one.  MiniBrowser
# ships beside them as the engine's reference client -- the first thing to
# run when a page misbehaves in luakit, to see whose bug it is.
if [ -d "$SYSROOT/usr/libexec/webkit2gtk-4.1" ]; then
	mkdir -p "$DEST/usr/libexec/webkit2gtk-4.1"
	for h in "$SYSROOT"/usr/libexec/webkit2gtk-4.1/*; do
		[ -f "$h" ] || continue
		cp "$h" "$DEST/usr/libexec/webkit2gtk-4.1/"
		staged=$((staged + 1))
	done
fi

# The injected bundle: the library WebKit loads INTO every web process.
if [ -d "$SYSROOT/usr/lib/webkit2gtk-4.1" ]; then
	mkdir -p "$DEST/usr/lib"
	cp -a "$SYSROOT/usr/lib/webkit2gtk-4.1" "$DEST/usr/lib/"
	staged=$((staged + 1))
fi

# GIO modules -- above all glib-networking's TLS backend.  Loaded by scanning
# this directory; without it libsoup answers every https:// request with
# "TLS support is not available", which surfaces in luakit as a blank page
# and in Claws as mail that cannot be fetched.
#
# No giomodule.cache goes with them, and none is needed.  The cache is an
# index gio-querymodules writes by DLOPENING each module and asking what
# extension points it implements -- a target program, so it cannot run on the
# build host, and glib-networking's own install step says as much ("skipping
# custom install script because DESTDIR is set").  Absent a cache, GIO's
# directory scan falls back to loading and initialising every module it finds
# (giomodule.c, the else arm of the cache lookup), which registers the same
# extension points; the cache only lets it defer that work until something
# asks.  The cost is one dlopen of one module at first use.
if [ -d "$SYSROOT/usr/lib/gio/modules" ]; then
	mkdir -p "$DEST/usr/lib/gio/modules"
	for m in "$SYSROOT"/usr/lib/gio/modules/*.so; do
		[ -f "$m" ] || continue
		cp "$m" "$DEST/usr/lib/gio/modules/"
		staged=$((staged + 1))
	done
fi

# GStreamer's plugins: every element (playbin, decodebin, appsrc, the
# converters, the GL upload) is one of these, found by scanning this path.
if [ -d "$SYSROOT/usr/lib/gstreamer-1.0" ]; then
	mkdir -p "$DEST/usr/lib/gstreamer-1.0"
	for m in "$SYSROOT"/usr/lib/gstreamer-1.0/*.so; do
		[ -f "$m" ] || continue
		cp "$m" "$DEST/usr/lib/gstreamer-1.0/"
		staged=$((staged + 1))
	done

	# ...and where GStreamer actually LOOKS for them.  It does not use the
	# compiled-in /usr/lib/gstreamer-1.0: it asks dladdr() where
	# libgstreamer-1.0 itself was loaded from and takes that directory --
	# /lib here, like every library -- so it scans /lib/gstreamer-1.0 and
	# runs /lib/../libexec/gstreamer-1.0/gst-plugin-scanner.  The compiled-in
	# paths are only its fallback for when dladdr() fails, which it does not
	# on this system.  Without these two links every element is "not found"
	# and WebKit's player gets no audio sink.  Relative targets, like the
	# xkb link the X.Org port ships.
	ln -sfn ../usr/lib/gstreamer-1.0 "$DEST/lib/gstreamer-1.0"
	mkdir -p "$DEST/libexec"
	ln -sfn ../usr/libexec/gstreamer-1.0 "$DEST/libexec/gstreamer-1.0"
fi

# Hyphenation patterns for WebKit's `hyphens: auto`, read from the path
# libhyphen's users look in.
if [ -d "$SYSROOT/usr/share/hyphen" ]; then
	mkdir -p "$DEST/usr/share/hyphen"
	cp "$SYSROOT"/usr/share/hyphen/*.dic "$DEST/usr/share/hyphen/" 2>/dev/null || true
	staged=$((staged + 1))
fi

# Claws Mail's plugins -- fancy (the WebKit HTML viewer) is why the directory
# exists.  Loaded by the path recorded in the user's clawsrc; the skeleton
# configuration below names fancy.so, so a fresh account starts with HTML
# mail rendering.
if [ -d "$SYSROOT/usr/lib/claws-mail/plugins" ]; then
	mkdir -p "$DEST/usr/lib/claws-mail/plugins"
	for m in "$SYSROOT"/usr/lib/claws-mail/plugins/*.so; do
		[ -f "$m" ] || continue
		cp "$m" "$DEST/usr/lib/claws-mail/plugins/"
		staged=$((staged + 1))
	done
fi

# ...and fancy's OTHER half.  The plugin above runs in the claws process; this
# runs inside the WebKit web process, which is a separate program, and fancy
# refuses to load without it:
#
#   Error: Failed to find the companion WebKit extension
#   /usr/lib/claws-mail/web_extensions/fancywebextension.so
#   Plugin is not functional.
#
# Staging the plugins directory alone is not enough, because the two halves
# live in different directories and only one of them is a "plugin" by claws'
# own naming.  Nothing else in this tree uses web_extensions, so the loop is
# written the same way rather than folded into the one above -- the message
# claws prints names this exact path, and a reader who greps for it should
# land here.
if [ -d "$SYSROOT/usr/lib/claws-mail/web_extensions" ]; then
	mkdir -p "$DEST/usr/lib/claws-mail/web_extensions"
	for m in "$SYSROOT"/usr/lib/claws-mail/web_extensions/*.so; do
		[ -f "$m" ] || continue
		cp "$m" "$DEST/usr/lib/claws-mail/web_extensions/"
		staged=$((staged + 1))
	done
fi

# Lua's C modules: LuaFileSystem, which luakit require()s at startup.  The
# path is the one compiled into Lua 5.1's package.cpath.
if [ -d "$SYSROOT/usr/lib/lua" ]; then
	mkdir -p "$DEST/usr/lib"
	cp -a "$SYSROOT/usr/lib/lua" "$DEST/usr/lib/"
	staged=$((staged + 1))
fi

# luakit's web-process extension: the library WebKit loads into every web
# process ON LUAKIT'S BEHALF (its userscript and page-scraping half).  The
# path is compiled into the browser (LUAKIT_LIB_PATH); without the file every
# page loads but nothing that runs in page context -- follow-mode hints,
# formfiller -- works, with only a warning on stderr nobody sees.
if [ -d "$SYSROOT/usr/lib/luakit" ]; then
	mkdir -p "$DEST/usr/lib"
	cp -a "$SYSROOT/usr/lib/luakit" "$DEST/usr/lib/"
	staged=$((staged + 1))
fi

# ---------------------------------------------------------------------------
# D-Bus: the configuration, and the services the bus can start.
#
# All three parts are needed and each one's absence is silent:
#
#   /etc/dbus-1/session.conf   what the daemon reads at startup.  Without it
#                              dbus-daemon --session exits immediately.
#   .../session.d              the drop-in directory session.conf includes;
#                              an <includedir> that does not exist is an
#                              error, so it is created even when empty.
#   .../dbus-1/services        one file per activatable service, naming the
#                              program to run.  org.xfce.Xfconf.service is
#                              what makes the settings daemon appear.
#
# The same for the system bus (dbus-daemon --system, which init starts for
# the graphical login): /usr/share/dbus-1/system.conf is its configuration
# (/etc/dbus-1/system.conf only a place for local additions) and both
# system.d directories it includes are made; the login's policy goes into
# /etc/dbus-1/system.d below.  It listens on /run/dbus/system_bus_socket,
# whose directory the image ships (the top-level Makefile).
# ---------------------------------------------------------------------------
if [ -f "$SYSROOT/etc/dbus-1/session.conf" ]; then
	mkdir -p "$DEST/etc/dbus-1/session.d" "$DEST/etc/dbus-1/system.d"
	cp "$SYSROOT/etc/dbus-1/session.conf" "$DEST/etc/dbus-1/session.conf"
	[ -f "$SYSROOT/etc/dbus-1/system.conf" ] &&
		cp "$SYSROOT/etc/dbus-1/system.conf" \
			"$DEST/etc/dbus-1/system.conf"
	staged=$((staged + 1))
fi
if [ -d "$SYSROOT/usr/share/dbus-1" ]; then
	mkdir -p "$DEST/usr/share/dbus-1/services" \
		"$DEST/usr/share/dbus-1/session.d" \
		"$DEST/usr/share/dbus-1/system.d"
	for f in "$SYSROOT"/usr/share/dbus-1/services/*.service; do
		[ -f "$f" ] || continue
		cp "$f" "$DEST/usr/share/dbus-1/services/"
	done
	for f in "$SYSROOT"/usr/share/dbus-1/session.conf \
		"$SYSROOT"/usr/share/dbus-1/system.conf; do
		[ -f "$f" ] && cp "$f" "$DEST/usr/share/dbus-1/"
	done
	staged=$((staged + 1))
fi

# ---------------------------------------------------------------------------
# libfm's modules.
#
# dlopen'd from /usr/lib/libfm/modules, and not optional decoration: this is
# where several of the file manager's visible features actually live --
# vfs-menu is the applications menu as a browsable folder, vfs-search is the
# search results view, gtk-menu-trash the trash entries in a file's context
# menu, gtk-menu-actions the custom actions, and the two fileprop modules the
# extra Properties pages for .desktop files and shortcuts.
# ---------------------------------------------------------------------------
if [ -d "$SYSROOT/usr/lib/libfm/modules" ]; then
	mkdir -p "$DEST/usr/lib/libfm/modules"
	for m in "$SYSROOT"/usr/lib/libfm/modules/*.so; do
		[ -e "$m" ] || continue
		cp "$m" "$DEST/usr/lib/libfm/modules/"
		staged=$((staged + 1))
	done
fi
# PCManFM's own module directory.  pcmanfm registers /usr/lib/pcmanfm with
# libfm at start-up and its install creates it, empty; libfm warns "modules
# directory is not accessible" for every registered directory it cannot open.
if [ -f "$SYSROOT/usr/bin/pcmanfm" ]; then
	mkdir -p "$DEST/usr/lib/pcmanfm"
	for m in "$SYSROOT"/usr/lib/pcmanfm/*.so; do
		[ -e "$m" ] || continue
		cp "$m" "$DEST/usr/lib/pcmanfm/"
		staged=$((staged + 1))
	done
fi

# ---------------------------------------------------------------------------
# GTK's input modules.
#
# dlopen'd by name from a fixed path, so unlike the libraries above they stay
# where they were built.  These are the input methods for scripts a keyboard
# cannot type directly; without them GTK still accepts ordinary typing.
# ---------------------------------------------------------------------------
if [ -d "$SYSROOT/usr/lib/gtk-3.0" ]; then
	(cd "$SYSROOT/usr/lib" && find gtk-3.0 -name '*.so' -print) |
		while read -r m; do
			mkdir -p "$DEST/usr/lib/$(dirname "$m")"
			cp "$SYSROOT/usr/lib/$m" "$DEST/usr/lib/$m"
		done
fi

# ---------------------------------------------------------------------------
# Spell checking.
#
# Two pieces, and both have to be present or neither does anything.
#
# The Enchant PROVIDER is dlopen'd from /usr/lib/enchant-2 by name, so like the
# GTK input modules it stays where it was built rather than moving to /lib.
#
# The DICTIONARY goes to /usr/share/hunspell because that is the only place the
# provider looks: it builds its search list from g_get_system_data_dirs() with
# its own name appended.  Claws asks Enchant for an en_US speller as soon as a
# compose window opens and reports a refusal as an error, so a missing
# dictionary is not a quietly absent feature -- it is a dialog box every time.
# ---------------------------------------------------------------------------
if [ -d "$SYSROOT/usr/lib/enchant-2" ]; then
	mkdir -p "$DEST/usr/lib/enchant-2"
	for m in "$SYSROOT"/usr/lib/enchant-2/*.so; do
		[ -e "$m" ] || continue
		cp "$m" "$DEST/usr/lib/enchant-2/"
		staged=$((staged + 1))
	done
fi
if [ -d "$SYSROOT/usr/share/hunspell" ]; then
	mkdir -p "$DEST/usr/share/hunspell"
	cp "$SYSROOT"/usr/share/hunspell/* "$DEST/usr/share/hunspell/" 2>/dev/null
	staged=$((staged + 1))
fi

# ---------------------------------------------------------------------------
# GSettings schemas.
#
# NOT optional: GTK reads org.gtk.Settings.* at start-up and aborts if the
# compiled database is missing, so a GTK program on an image without this does
# not start at all.
#
# Compiled HERE with the host's glib-compile-schemas -- the port's own, built
# from the same GLib tarball as the target library -- because the compiled form
# is what GTK reads and nothing on the image can produce it.  The XML sources
# are shipped alongside so that a schema can be inspected on the running
# system.
# ---------------------------------------------------------------------------
if [ -d "$SYSROOT/usr/share/glib-2.0/schemas" ]; then
	mkdir -p "$DEST/usr/share/glib-2.0/schemas"
	cp "$SYSROOT"/usr/share/glib-2.0/schemas/*.xml \
		"$DEST/usr/share/glib-2.0/schemas/" 2>/dev/null || true
	if [ -x "$HOSTTOOLS/bin/glib-compile-schemas" ]; then
		"$HOSTTOOLS/bin/glib-compile-schemas" \
			"$DEST/usr/share/glib-2.0/schemas" >/dev/null
		staged=$((staged + 1))
	else
		echo "gtk3/stage.sh: no host glib-compile-schemas;" \
		     "GTK programs will abort at start-up" >&2
	fi
fi

# ---------------------------------------------------------------------------
# Fonts.
#
# Also not optional.  The image otherwise carries bitmap PCF fonts only, and
# Pango renders through FreeType: with no scalable font installed, every GTK
# program comes up with blank or boxed text and reports nothing.
#
# The fontconfig rules that come with them are already in the sysroot's
# /etc/fonts/conf.d, which ../stage.sh copies wholesale.
# ---------------------------------------------------------------------------
if [ -d "$SYSROOT/usr/share/fonts/truetype" ]; then
	mkdir -p "$DEST/usr/share/fonts"
	cp -a "$SYSROOT/usr/share/fonts/truetype" "$DEST/usr/share/fonts/"
	staged=$((staged + 1))
fi
# Selawik's licence travels with it, as the OFL requires; its release archive
# carries none, so the text is kept in this repository.
if [ -d "$DEST/usr/share/fonts/truetype/selawik" ] &&
	[ -f "$root/res/xorg/gtk3/fonts/Selawik-LICENSE.txt" ]; then
	cp "$root/res/xorg/gtk3/fonts/Selawik-LICENSE.txt" \
		"$DEST/usr/share/fonts/truetype/selawik/LICENSE.txt"
fi
# The system's own fontconfig rules for the Noto script faces: which face
# answers for which language, and the CJK family names pages ask for (each
# file explains itself).  Real files in conf.d, like the upstream rules
# ../stage.sh puts there, since a link into conf.avail is only as good as the
# copy it points at.
for c in "$root"/res/xorg/gtk3/fonts/*.conf; do
	[ -f "$c" ] || continue
	mkdir -p "$DEST/etc/fonts/conf.d"
	cp "$c" "$DEST/etc/fonts/conf.d/"
done

# ---------------------------------------------------------------------------
# Icon themes.
#
# hicolor is the fallback every icon lookup ends at, and is tiny.  Adwaita is
# where the icons actually come from, and is 42MB shipped whole -- so it is
# not shipped whole:
#
#   cursors/          12MB.  A complete X cursor theme in Adwaita's style.
#                     The pointers come from the X core cursor font instead,
#                     and the ones that font lacks -- the busy, resize and
#                     link pointers GTK asks for by name -- from the small
#                     LikeOS theme host/gen-cursors.c generates.
#   scalable/         SVG, which needs librsvg to render.  That is not ported
#                     (it would bring a Rust toolchain with it), so gdk-pixbuf
#                     cannot load a single one of these files.
#
# What stays is every PNG size, 8 through 512.  8 to 48 are the sizes
# GtkIconSize maps to (MENU and BUTTON 16, LARGE_TOOLBAR 24, DND 32, DIALOG
# 48); the larger ones are what the file manager's large icons and tiles, its
# panes and Home, and the media player's cover placeholder draw at.  Without
# them GTK answered a 128-pixel request by scaling a 48-pixel image up, and
# every large icon was blurred and blocky.  64 and 96 carry the symbolic
# icons as well; 256 and 512 are declared scalable from 56 pixels, so an
# icon between 56 and 512 is drawn from the large artwork, scaled down.
# (About 11.6 MB.)
# ---------------------------------------------------------------------------
if [ -d "$SYSROOT/usr/share/icons/hicolor" ]; then
	mkdir -p "$DEST/usr/share/icons"
	cp -a "$SYSROOT/usr/share/icons/hicolor" "$DEST/usr/share/icons/"
	staged=$((staged + 1))
fi
if [ -d "$SYSROOT/usr/share/icons/Adwaita" ]; then
	mkdir -p "$DEST/usr/share/icons/Adwaita"
	cp "$SYSROOT/usr/share/icons/Adwaita/index.theme" \
		"$DEST/usr/share/icons/Adwaita/" 2>/dev/null || true
	for sz in 8x8 16x16 22x22 24x24 32x32 48x48 64x64 96x96 256x256 \
		512x512; do
		[ -d "$SYSROOT/usr/share/icons/Adwaita/$sz" ] || continue
		cp -a "$SYSROOT/usr/share/icons/Adwaita/$sz" \
			"$DEST/usr/share/icons/Adwaita/"
	done
	staged=$((staged + 1))
fi
# The LikeOS icon theme settings.ini names: the LikeOS folders, drives, file
# types, application icons and command glyphs, rasterized to PNG on the build
# host by res/xorg/icons/gen-icons.py and committed (there is no SVG loader
# here to draw them at run time).  Anything it does not define falls through
# to Adwaita and then hicolor, which its index.theme inherits.  The licence
# of the line icons (LICENSE.fluentui-system-icons) is in the directory and
# is copied with it.
#
# The directory is shared with the LikeOS X cursor theme the top-level
# Makefile generates into icons/LikeOS/cursors before this script runs.
# Copying the contents rather than replacing the directory keeps those
# cursors; this index.theme overwrites the cursor generator's, and serves
# both, since libXcursor reads only its Inherits line.  The aliases are
# relative symbolic links within each size directory, which cp -a keeps.
if [ -f "$root/res/xorg/icons/LikeOS/index.theme" ]; then
	mkdir -p "$DEST/usr/share/icons/LikeOS"
	cp -a "$root"/res/xorg/icons/LikeOS/. "$DEST/usr/share/icons/LikeOS/"
	staged=$((staged + 1))
fi

# The LikeOS CDE icon theme: bevelled workstation-style pictures for every
# icon the LikeOS theme has, drawn by res/xorg/icons/gen-cde-icons.py and
# committed.  The desktop names it (Net/IconThemeName) while the CDE look is
# chosen; it inherits LikeOS, Adwaita and hicolor.
if [ -f "$root/res/xorg/icons/LikeOS-CDE/index.theme" ]; then
	rm -rf "$DEST/usr/share/icons/LikeOS-CDE"
	mkdir -p "$DEST/usr/share/icons"
	cp -a "$root/res/xorg/icons/LikeOS-CDE" "$DEST/usr/share/icons/"
	staged=$((staged + 1))
fi

# ---------------------------------------------------------------------------
# Themes and other shared data a GTK program looks for by absolute path.
# ---------------------------------------------------------------------------
if [ -d "$SYSROOT/usr/share/themes" ]; then
	mkdir -p "$DEST/usr/share"
	cp -a "$SYSROOT/usr/share/themes" "$DEST/usr/share/"
fi

# ---------------------------------------------------------------------------
# What a file IS: the shared MIME database.
#
# Both the XML source and the binary forms produced from it, because they are
# read by different things -- GLib's g_content_type_guess() (and so every icon,
# description and default application in the file manager) reads mime.cache and
# the glob/magic tables, while the XML is what anyone regenerating the database
# would start from.  Copied whole: it is 2MB and picking through it would mean
# knowing which of the eleven files each reader opens.
# ---------------------------------------------------------------------------
if [ -d "$SYSROOT/usr/share/mime" ]; then
	mkdir -p "$DEST/usr/share"
	cp -a "$SYSROOT/usr/share/mime" "$DEST/usr/share/"
	staged=$((staged + 1))
fi

# ---------------------------------------------------------------------------
# The time zone database (the tzdata package).
#
# GLib's local time comes from these files alone: it looks up the zone that $TZ
# or /etc/timezone names in /usr/share/zoneinfo, and without the file every
# clock and date drawn through GLib -- the panel clock, the file manager's
# dates, GTK's file chooser -- is UTC.  libc and ICU carry their own rules and
# do not need it.
# ---------------------------------------------------------------------------
if [ -d "$SYSROOT/usr/share/zoneinfo" ]; then
	mkdir -p "$DEST/usr/share"
	rm -rf "$DEST/usr/share/zoneinfo"
	cp -a "$SYSROOT/usr/share/zoneinfo" "$DEST/usr/share/"
	staged=$((staged + 1))
fi

# ---------------------------------------------------------------------------
# Data the three new applications read at run time.
#
# Each of these is a program that starts and then does nothing useful without
# its own files:
#
#   galculator/ui       the whole interface.  Galculator builds its window
#                       from GtkBuilder .ui files at startup rather than in
#                       code; with the directory missing it exits with
#                       "couldn't load ui file".
#   xfce4/terminal      the colour schemes offered in the preferences dialog.
#   hexchat/plugins     the two plugins built here -- checksum for DCC
#                       transfers, fishlim for encrypted channels.  Loaded by
#                       path at startup.
# ---------------------------------------------------------------------------
for d in galculator xfce4/terminal; do
	[ -d "$SYSROOT/usr/share/$d" ] || continue
	mkdir -p "$DEST/usr/share/$(dirname "$d")"
	cp -a "$SYSROOT/usr/share/$d" "$DEST/usr/share/$(dirname "$d")/"
	staged=$((staged + 1))
done

if [ -d "$SYSROOT/usr/lib/hexchat/plugins" ]; then
	mkdir -p "$DEST/usr/lib/hexchat/plugins"
	for m in "$SYSROOT"/usr/lib/hexchat/plugins/*.so; do
		[ -f "$m" ] || continue
		cp "$m" "$DEST/usr/lib/hexchat/plugins/"
	done
	staged=$((staged + 1))
fi

# ---------------------------------------------------------------------------
# What can OPEN it: the desktop entries.
#
# One file per installed application, and the only place the system records
# that a program exists, what it is called, which icon it uses and which MIME
# types it handles.  Everything user-visible about "open with" is built from
# this directory: the Open With list, the default application for a type, the
# applications menu, and the entries PCManFM's desktop shows.
#
# Not staged before this port, because until there was a file manager nothing
# read them.
# ---------------------------------------------------------------------------
if [ -d "$SYSROOT/usr/share/applications" ]; then
	mkdir -p "$DEST/usr/share/applications"
	cp "$SYSROOT"/usr/share/applications/*.desktop \
		"$DEST/usr/share/applications/" 2>/dev/null || true
	staged=$((staged + 1))
fi

# Entries for programs this image does not install.
#
# libxfce4ui installs an "About Xfce" launcher along with the widget library
# xfce4-terminal links.  The program behind it is a dialog describing the Xfce
# desktop -- its version, its components, its licence -- and this is not an
# Xfce desktop: the terminal is here, the desktop it came from is not.  Left
# in, the applications menu offers to tell the user about a desktop
# environment they are not running.
#
# Removed rather than not built: it comes out of the same `make install' as
# the library, and a configure switch to leave it behind does not exist.
rm -f "$DEST/usr/share/applications/xfce4-about.desktop"

# Give the entries that came from a package the names this desktop uses.
#
# Has to run HERE: the entries written for this image are copied by the X.Org
# port's staging script, the ones above come from the sysroot, and this is the
# first moment both are in one directory.  See res/xorg/applications/renames
# for why they are renamed rather than replaced.
#
# Only the unlocalised Name= is touched, and only the first one -- a .desktop
# file can hold several groups (Desktop Action blocks each have their own
# Name), and rewriting all of them would rename the actions too.
renames="$root/res/xorg/applications/renames"
if [ -f "$renames" ] && [ -d "$DEST/usr/share/applications" ]; then
	while read -r df newname; do
		case "$df" in '' | '#'*) continue ;; esac
		[ -n "$newname" ] || continue
		target="$DEST/usr/share/applications/$df"
		[ -f "$target" ] || continue
		awk -v want="$newname" '
			!done && /^Name[ \t]*=/ { print "Name=" want; done = 1; next }
			{ print }
		' "$target" >"$target.new" && mv "$target.new" "$target"
	done <"$renames"
	staged=$((staged + 1))
fi

# How the mail program takes attachments, for LikeOS Explorer's Share (the
# X-LikeOS-Attach key; %F stands for the files).  Added to the package's own
# entry, in its [Desktop Entry] group, rather than replacing the entry --
# for the reason renames gives.  Explorer reads the key from whichever
# program is the default for mailto:, so it names no mail program itself.
mailer="$DEST/usr/share/applications/claws-mail.desktop"
if [ -f "$mailer" ] && ! grep -q '^X-LikeOS-Attach=' "$mailer"; then
	awk '
		{ print }
		/^\[Desktop Entry\]/ && !done { print "X-LikeOS-Attach=claws-mail --attach %F"; done = 1 }
	' "$mailer" >"$mailer.new" && mv "$mailer.new" "$mailer"
fi

# ---------------------------------------------------------------------------
# Chromium (ports/xorg/chromium), from its build directory: gn and ninja
# build it in the tree and install nothing into the sysroot.  Staged only
# when the browser is built, and then all of it: the program and what it
# loads from its own directory --
#
#   chrome                     the browser (every process runs it)
#   *.pak, locales/*.pak       its resources and the translations of its UI
#   icudtl.dat                 the Unicode and locale data
#   v8_context_snapshot.bin    the JavaScript engine's start-up snapshot
#   libEGL.so, libGLESv2.so    the names programs built against Chromium's
#                              OpenGL ES expect beside it (the drawing code
#                              itself is linked into chrome)
#   libvk_swiftshader.so and vk_swiftshader_icd.json
#                              the CPU Vulkan driver of the build; LikeOS has
#                              no Vulkan loader, and nothing starts it unless
#                              --enable-unsafe-swiftshader is given
#   MEIPreload/                the sites allowed to play sound on their own
#                              from the first visit
#   chrome_crashpad_handler    the crash reporter, if the build has one
#
# -- into /usr/lib/chromium, the launcher (res/xorg/chromium/chromium.sh) as
# /usr/bin/chromium and its desktop entry, before the index below is made:
# the entry's MimeType line is what offers Chromium for web pages and links.
#
# Stripped of its symbol table too, as Chromium's own packages are: the
# build has no debug information (symbol_level 0), so --strip-debug would
# leave chrome at 530MB, and the static symbol table is 200MB of it.  The
# dynamic symbols stay.  NO_STRIP=1 or NO_STRIP_USER=1 keeps everything.
# ---------------------------------------------------------------------------
chromium_port="$here/../chromium"
chromium_version=$(awk '$2 == "chromium" { print $3 }' \
	"$chromium_port/packages.list" 2>/dev/null)
chromium_out="$chromium_port/chromium-$chromium_version/.likeos-build"
if [ -n "$chromium_version" ] && [ -x "$chromium_out/chrome" ]; then
	lib="$DEST/usr/lib/chromium"
	rm -rf "$lib"
	mkdir -p "$lib/locales"
	strip_all=1
	if [ "${NO_STRIP:-0}" = 1 ] || [ -n "${NO_STRIP_USER:-}" ]; then
		strip_all=0
	fi
	for f in chrome chrome_crashpad_handler libEGL.so libGLESv2.so \
		libvk_swiftshader.so; do
		[ -f "$chromium_out/$f" ] || continue
		if [ "$strip_all" = 1 ]; then
			strip --strip-all -o "$lib/$f" "$chromium_out/$f"
		else
			cp "$chromium_out/$f" "$lib/$f"
		fi
		chmod 0755 "$lib/$f"
	done
	for f in "$chromium_out"/*.pak icudtl.dat v8_context_snapshot.bin \
		vk_swiftshader_icd.json; do
		case "$f" in /*) ;; *) f="$chromium_out/$f" ;; esac
		[ -f "$f" ] || continue
		install -m 0644 "$f" "$lib/"
	done
	for f in "$chromium_out"/locales/*.pak; do
		[ -f "$f" ] && install -m 0644 "$f" "$lib/locales/"
	done
	if [ -d "$chromium_out/MEIPreload" ]; then
		mkdir -p "$lib/MEIPreload"
		install -m 0644 "$chromium_out"/MEIPreload/* "$lib/MEIPreload/"
	fi
	for f in chrome icudtl.dat v8_context_snapshot.bin resources.pak \
		locales/en-US.pak; do
		[ -f "$lib/$f" ] || {
			echo "stage.sh: Chromium is built but $f is missing" >&2
			exit 1
		}
	done
	find "$lib" -type d -exec chmod 0755 {} +
	install -m 0755 "$root/res/xorg/chromium/chromium.sh" \
		"$DEST/usr/bin/chromium"
	mkdir -p "$DEST/usr/share/applications"
	install -m 0644 "$root/res/xorg/chromium/chromium.desktop" \
		"$DEST/usr/share/applications/chromium.desktop"
	staged=$((staged + 1))
fi

# The index of that directory, WITHOUT which none of it has any effect.
#
# GLib does not read the MimeType= lines of the desktop files when it is asked
# what can open a file -- it reads mimeinfo.cache, which its own source
# describes as "just a cached copy of what we would find in the MimeTypes=
# lines of all of the desktop files".  With no cache the answer is nothing:
# double-clicking a text file offers no application and the Open With list is
# empty, with every desktop file present and correct.
#
# Generated here rather than by update-desktop-database, which is a build-host
# program this tree would otherwise have to require.  The format is one line
# per MIME type naming the desktop files that claim it, and the output of this
# is compared against that tool's byte for byte in the repository's own
# checks.  Only Type=Application entries count, which is what the tool does.
if [ -d "$DEST/usr/share/applications" ]; then
	(
		cd "$DEST/usr/share/applications" || exit 0
		set -- *.desktop
		[ "$1" = '*.desktop' ] && exit 0

		# One awk per file and a sort between the halves, rather than
		# one clever pass: ENDFILE and asorti are gawk's, and the awk
		# on the next machine to build this may be mawk.
		for f in *.desktop; do
			awk -v fn="$f" '
			/^\[/ { entry = ($0 == "[Desktop Entry]"); next }
			!entry { next }
			/^Type[ \t]*=/ {
				sub(/^Type[ \t]*=[ \t]*/, ""); type = $0; next
			}
			/^MimeType[ \t]*=/ {
				sub(/^MimeType[ \t]*=[ \t]*/, ""); mime = $0; next
			}
			END {
				if (type != "Application" || mime == "") exit
				n = split(mime, t, ";")
				for (i = 1; i <= n; i++)
					if (t[i] != "") print t[i], fn
			}' "$f"
		done | LC_ALL=C sort -u | awk '
			BEGIN { print "[MIME Cache]" }
			{
				if ($1 != cur) {
					if (cur != "") printf "\n"
					cur = $1
					printf "%s=", cur
				}
				printf "%s;", $2
			}
			END { if (cur != "") printf "\n" }' > mimeinfo.cache
	)
	staged=$((staged + 1))
fi

# ---------------------------------------------------------------------------
# How they are ARRANGED: the menu layout and the category names.
#
# The .menu file is an XML description of which categories exist and in what
# order; the .directory files give each category its display name and icon.
# menu-cache reads the first and menu-cache-gen resolves the second.  With
# neither, the application list is not merely unsorted -- it is empty, because
# there is no menu to walk.
# ---------------------------------------------------------------------------
if [ -d "$SYSROOT/usr/share/desktop-directories" ]; then
	mkdir -p "$DEST/usr/share/desktop-directories"
	cp "$SYSROOT"/usr/share/desktop-directories/*.directory \
		"$DEST/usr/share/desktop-directories/" 2>/dev/null || true
	staged=$((staged + 1))
fi
if [ -d "$SYSROOT/etc/xdg/menus" ]; then
	mkdir -p "$DEST/etc/xdg/menus"
	cp "$SYSROOT"/etc/xdg/menus/*.menu "$DEST/etc/xdg/menus/" 2>/dev/null || true
	staged=$((staged + 1))
fi

# ---------------------------------------------------------------------------
# Each program's own resources.
#
#   libfm/       the GtkBuilder .ui files for every dialog libfm opens, the
#                images it draws its own placeholders from, and the two lists
#                that tell it how to run an archiver and how to run a terminal.
#   pcmanfm/     the same for PCManFM's windows.
#   gtksourceview-4/  the syntax definitions and colour schemes -- 172 language
#                files, and the reason Mousepad can highlight anything.
#
# All three are looked for under the compiled-in datadir, so they keep their
# names; a GTK program whose .ui file is missing fails when the menu item that
# opens that dialog is clicked, not at start-up.
# ---------------------------------------------------------------------------
for d in libfm pcmanfm gtksourceview-4; do
	[ -d "$SYSROOT/usr/share/$d" ] || continue
	mkdir -p "$DEST/usr/share"
	cp -a "$SYSROOT/usr/share/$d" "$DEST/usr/share/"
	staged=$((staged + 1))
done

# luakit is mostly Lua: the binary is a runtime around /usr/share/luakit,
# and /etc/xdg/luakit is the system configuration it loads (rc.lua and the
# defaults).  Without either it prints "cannot find lib directory" and exits.
if [ -d "$SYSROOT/usr/share/luakit" ]; then
	mkdir -p "$DEST/usr/share"
	cp -a "$SYSROOT/usr/share/luakit" "$DEST/usr/share/"
	staged=$((staged + 1))
fi
# Our own userconf.lua, which rc.lua loads if it finds one on the config path
# (`lousy.util.find_config("userconf.lua")` at the end of rc.lua).  It turns
# accelerated compositing off, which is the difference between luakit showing a
# blank page and rendering it -- see the file itself for why.  Order against the
# upstream directory below does not matter: `cp -a dir target/' MERGES into an
# existing target/dir rather than nesting a copy inside it, so both orders end
# with rc.lua, theme.lua and userconf.lua side by side (checked, not assumed).
if [ -f "$root/res/xorg/gtk3/luakit-userconf.lua" ]; then
	mkdir -p "$DEST/etc/xdg/luakit"
	cp "$root/res/xorg/gtk3/luakit-userconf.lua" \
		"$DEST/etc/xdg/luakit/userconf.lua"
	staged=$((staged + 1))
fi

if [ -d "$SYSROOT/etc/xdg/luakit" ]; then
	mkdir -p "$DEST/etc/xdg"
	cp -a "$SYSROOT/etc/xdg/luakit" "$DEST/etc/xdg/"
	staged=$((staged + 1))
fi
# The LikeOS theme (Windows 11 light) over the upstream default theme.lua
# copied just above -- so it has to come after it.
if [ -f "$root/res/xorg/gtk3/luakit-theme.lua" ]; then
	mkdir -p "$DEST/etc/xdg/luakit"
	cp "$root/res/xorg/gtk3/luakit-theme.lua" "$DEST/etc/xdg/luakit/theme.lua"
fi
# The PNG only: the SVG beside it would need librsvg, which is not ported,
# and the icon lookup falls back to /usr/share/pixmaps by exactly this name.
if [ -f "$SYSROOT/usr/share/pixmaps/luakit.png" ]; then
	mkdir -p "$DEST/usr/share/pixmaps"
	cp "$SYSROOT/usr/share/pixmaps/luakit.png" "$DEST/usr/share/pixmaps/"
	staged=$((staged + 1))
fi

# ---------------------------------------------------------------------------
# Their system-wide defaults, from the sysroot rather than this repository:
# these are upstream's own files and there is nothing about this system to
# change in them.  The two that DO need changing are copied over them further
# down (see the res/xorg section below).
# ---------------------------------------------------------------------------
for c in libfm/libfm.conf pcmanfm/default/pcmanfm.conf; do
	[ -f "$SYSROOT/etc/xdg/$c" ] || continue
	mkdir -p "$DEST/etc/xdg/$(dirname "$c")"
	cp "$SYSROOT/etc/xdg/$c" "$DEST/etc/xdg/$c"
	staged=$((staged + 1))
done

# ---------------------------------------------------------------------------
# Configuration, from this repository rather than from the build.
# ---------------------------------------------------------------------------
if [ -f "$root/res/xorg/gtk3/settings.ini" ]; then
	mkdir -p "$DEST/etc/gtk-3.0"
	cp "$root/res/xorg/gtk3/settings.ini" "$DEST/etc/gtk-3.0/settings.ini"
fi
# The theme settings.ini names: the Windows 11 look, compiled from
# res/xorg/gtk3/theme/src by res/xorg/gtk3/theme/build.py.
if [ -f "$root/res/xorg/gtk3/theme/gtk-3.0/gtk.css" ]; then
	mkdir -p "$DEST/usr/share/themes/LikeOS/gtk-3.0"
	cp "$root/res/xorg/gtk3/theme/gtk-3.0/gtk.css" \
		"$DEST/usr/share/themes/LikeOS/gtk-3.0/gtk.css"
	# The glyph images gtk.css names by relative URL (check marks; drawn
	# by build.py).
	mkdir -p "$DEST/usr/share/themes/LikeOS/gtk-3.0/assets"
	cp "$root"/res/xorg/gtk3/theme/gtk-3.0/assets/*.png \
		"$DEST/usr/share/themes/LikeOS/gtk-3.0/assets/"
fi
# The same look for GTK 2 programs (HexChat): a gtkrc for GTK 2's own
# engine, written by build.py.
if [ -f "$root/res/xorg/gtk3/theme/gtk-2.0/gtkrc" ]; then
	mkdir -p "$DEST/usr/share/themes/LikeOS/gtk-2.0"
	cp "$root/res/xorg/gtk3/theme/gtk-2.0/gtkrc" \
		"$DEST/usr/share/themes/LikeOS/gtk-2.0/gtkrc"
fi
# The LikeOS CDE themes, one per palette (LikeOS-CDE-<palette>): gtk.css
# with its images, a GTK 2 gtkrc and webkit/scrollbars.css (the scroll bars
# of web pages in luakit and Claws Mail's HTML view), all generated by
# build.py into res/xorg/gtk3/theme/cde.
for t in "$root"/res/xorg/gtk3/theme/cde/LikeOS-CDE-*; do
	[ -f "$t/gtk-3.0/gtk.css" ] || continue
	rm -rf "$DEST/usr/share/themes/$(basename "$t")"
	mkdir -p "$DEST/usr/share/themes"
	cp -a "$t" "$DEST/usr/share/themes/"
	staged=$((staged + 1))
done
# The CDE desktop's data (res/xorg/themes/cde, generated by gen.py there):
# the palettes, the backdrops and their lists, and the preview images
# Settings and the installer show.  The login screen (its own user) reads
# the backdrops too: everything world-readable, whatever the checkout's
# umask was.
if [ -f "$root/res/xorg/themes/cde/palettes.list" ]; then
	cde="$DEST/usr/share/likeos/themes/cde"
	rm -rf "$cde/palettes" "$cde/backdrops" "$cde/thumbs"
	mkdir -p "$cde"
	for d in palettes backdrops thumbs; do
		cp -a "$root/res/xorg/themes/cde/$d" "$cde/"
	done
	cp "$root/res/xorg/themes/cde/palettes.list" \
		"$root/res/xorg/themes/cde/backdrops.list" "$cde/"
	chmod 0755 "$DEST/usr/share/likeos" "$DEST/usr/share/likeos/themes" "$cde"
	for d in palettes backdrops thumbs; do
		find "$cde/$d" -type d -exec chmod 0755 {} +
		find "$cde/$d" -type f -exec chmod 0644 {} +
	done
	chmod 0644 "$cde/palettes.list" "$cde/backdrops.list"
	staged=$((staged + 1))
fi
if [ -f "$root/res/xorg/gtk3/local.conf" ]; then
	mkdir -p "$DEST/etc/fonts"
	cp "$root/res/xorg/gtk3/local.conf" "$DEST/etc/fonts/local.conf"
fi

# The file manager's two configuration files, over the upstream copies staged
# further up: which terminal to run and what colour the desktop is are answers
# about THIS system, and the files say so in their own comments.
if [ -f "$root/res/xorg/gtk3/libfm.conf" ]; then
	mkdir -p "$DEST/etc/xdg/libfm"
	cp "$root/res/xorg/gtk3/libfm.conf" "$DEST/etc/xdg/libfm/libfm.conf"
fi
if [ -f "$root/res/xorg/gtk3/pcmanfm.conf" ]; then
	mkdir -p "$DEST/etc/xdg/pcmanfm/default"
	cp "$root/res/xorg/gtk3/pcmanfm.conf" \
		"$DEST/etc/xdg/pcmanfm/default/pcmanfm.conf"
fi

# System defaults for the terminal.
#
# xfconfd merges every channel file along XDG_CONFIG_DIRS with the user's own
# last, so this sets the defaults without taking the preferences dialog away:
# anything changed there is written under ~/.config and wins.  /etc/xdg is the
# last entry of libxfce4util's built-in search path, so no environment
# variable has to be set for it to be found.
if [ -f "$root/res/xorg/gtk3/xfce4-terminal.xml" ]; then
	mkdir -p "$DEST/etc/xdg/xfce4/xfconf/xfce-perchannel-xml"
	cp "$root/res/xorg/gtk3/xfce4-terminal.xml" \
		"$DEST/etc/xdg/xfce4/xfconf/xfce-perchannel-xml/xfce4-terminal.xml"
fi

# The desktop wallpaper the file above names.
#
# Staged here rather than with the other res/ files in the top-level Makefile
# because PCManFM is what draws it: on an image built without the GTK3 port
# there is no desktop to put a wallpaper on, and this whole script is skipped.
#
# 0644 and owned by root like every other shipped data file -- the desktop
# reads it as the logged-in user.
if [ -f "$root/res/LikeOS.png" ]; then
	mkdir -p "$DEST/usr/share/wallpapers"
	cp "$root/res/LikeOS.png" "$DEST/usr/share/wallpapers/LikeOS.png"
	chmod 0644 "$DEST/usr/share/wallpapers/LikeOS.png"
	staged=$((staged + 1))
fi

# Claws Mail's skeleton configuration.
#
# Copied to ~/.claws-mail on a user's first run (copy_dir of SYSCONFDIR/skel/
# .claws-mail in src/main.c).  Claws survives its absence -- it falls back to
# creating an empty directory -- but then complains about it on every first
# start, and takes upstream's font defaults, which name fontconfig aliases
# rather than the one scalable family this image actually carries.
if [ -d "$root/res/xorg/gtk3/skel-claws-mail" ]; then
	mkdir -p "$DEST/etc/skel/.claws-mail"
	cp "$root"/res/xorg/gtk3/skel-claws-mail/* \
		"$DEST/etc/skel/.claws-mail/"
fi

# ---------------------------------------------------------------------------
# The graphical login: LightDM and its WebKit greeter with LikeOS's theme.
#
# likeos-dm (init's inittab) runs /usr/sbin/lightdm, which re-runs itself as
# each session's helper (lightdm --session-child, found by that path).  It
# reads /etc/lightdm/lightdm.conf; the greeter is named there and found
# through /usr/share/xgreeters, the desktop through /usr/share/xsessions.
# The X server command, the greeter's and the desktop's wrappers are
# LikeOS's own (res/lightdm; see each file), as are both configuration
# files.  The D-Bus policy that lets LightDM own its name on the system bus
# comes from the package.  The greeter's web extension is loaded from the
# directory compiled into it, and the theme goes to the theme directory
# compiled in (build.sh, web-greeter) -- the theme alone: the two the
# package installs into the sysroot are not shipped, nor is the theme's
# generator (res/lightdm/tools).
# ---------------------------------------------------------------------------
if [ -f "$SYSROOT/usr/sbin/lightdm" ] &&
	[ -f "$SYSROOT/usr/bin/lightdm-webkit2-greeter" ]; then
	lres="$root/res/lightdm"
	themes=/usr/share/lightdm-webkit2-greeter/themes
	mkdir -p "$DEST/usr/bin" "$DEST/usr/sbin" "$DEST/usr/libexec" \
		"$DEST/etc/lightdm" \
		"$DEST/usr/share/xgreeters" "$DEST/usr/share/xsessions" \
		"$DEST/usr/lib/lightdm-webkit2-greeter" "$DEST$themes" \
		"$DEST/etc/dbus-1/system.d" "$DEST/usr/share/dbus-1/system.d"
	install -m 0755 "$SYSROOT/usr/sbin/lightdm" "$DEST/usr/sbin/lightdm"
	install -m 0755 "$SYSROOT/usr/bin/dm-tool" "$DEST/usr/bin/dm-tool"
	install -m 0755 "$SYSROOT/usr/bin/lightdm-webkit2-greeter" \
		"$DEST/usr/bin/lightdm-webkit2-greeter"
	install -m 0755 \
		"$SYSROOT/usr/lib/lightdm-webkit2-greeter/liblightdm-webkit2-greeter-webext.so" \
		"$DEST/usr/lib/lightdm-webkit2-greeter/"
	install -m 0644 \
		"$SYSROOT/usr/share/xgreeters/lightdm-webkit2-greeter.desktop" \
		"$DEST/usr/share/xgreeters/"
	install -m 0644 \
		"$SYSROOT/usr/share/dbus-1/system.d/org.freedesktop.DisplayManager.conf" \
		"$DEST/etc/dbus-1/system.d/"
	install -m 0644 "$lres/lightdm.conf" "$DEST/etc/lightdm/lightdm.conf"
	install -m 0644 "$lres/lightdm-webkit2-greeter.conf" \
		"$DEST/etc/lightdm/lightdm-webkit2-greeter.conf"
	install -m 0755 "$lres/Xsession" "$DEST/etc/lightdm/Xsession"
	install -m 0644 "$lres/likeos.desktop" \
		"$DEST/usr/share/xsessions/likeos.desktop"
	for f in likeos-session likeos-xserver likeos-greeter-session \
		likeos-display-setup; do
		install -m 0755 "$lres/$f" "$DEST/usr/libexec/$f"
	done
	if [ -f "$lres/theme/likeos/index.html" ]; then
		rm -rf "$DEST$themes/likeos"
		cp -R "$lres/theme/likeos" "$DEST$themes/likeos"
		find "$DEST$themes/likeos" -type d -exec chmod 0755 {} +
		find "$DEST$themes/likeos" -type f -exec chmod 0644 {} +
	else
		echo "stage.sh: no login screen theme in $lres/theme/likeos" >&2
		exit 1
	fi
	# The greeter's own minimal theme, kept as the emergency fallback its
	# recovery dialog loads when the LikeOS theme fails (patch 0005).
	if [ -f "$SYSROOT$themes/simple/index.html" ]; then
		rm -rf "$DEST$themes/simple"
		cp -R "$SYSROOT$themes/simple" "$DEST$themes/simple"
		find "$DEST$themes/simple" -type d -exec chmod 0755 {} +
		find "$DEST$themes/simple" -type f -exec chmod 0644 {} +
	else
		echo "stage.sh: no fallback greeter theme in $SYSROOT$themes/simple" >&2
		exit 1
	fi
	staged=$((staged + 1))
fi

# ---------------------------------------------------------------------------
# Drop debug information.
#
# The single largest saving here: these libraries are 172MB with it and 31MB
# without, and it is unusable on a system with no debugger to read it.  The
# Mesa and VA-API drivers (usr/lib/dri, usr/lib/gbm) are the biggest of all --
# the Intel media driver alone is 433MB with it and 42MB without.
#
# --strip-debug, not a full strip, for the reason ../stage.sh gives: it never
# touches .dynsym, which is what the loader resolves against.  Set NO_STRIP=1
# to keep it, matching the kernel build.
# ---------------------------------------------------------------------------
if [ "${NO_STRIP:-0}" != "1" ] && [ "$staged" -gt 0 ]; then
	find "$DEST/lib" "$DEST/usr/bin" "$DEST/usr/local/bin" \
		"$DEST/usr/lib/gtk-3.0" "$DEST/usr/lib/enchant-2" \
		"$DEST/usr/lib/libfm" "$DEST/usr/libexec" \
		"$DEST/usr/lib/webkit2gtk-4.1" "$DEST/usr/lib/gio" \
		"$DEST/usr/lib/claws-mail" "$DEST/usr/lib/lua" \
		"$DEST/usr/lib/luakit" "$DEST/usr/lib/gstreamer-1.0" \
		"$DEST/usr/lib/dri" "$DEST/usr/lib/gbm" "$DEST/usr/lib/xfce4" \
		"$DEST/usr/lib/hexchat" "$DEST/usr/lib/lightdm-webkit2-greeter" \
		-type f \
		\( -name '*.so*' -o -perm -u+x \) \
		-exec strip --strip-debug {} + 2>/dev/null || true
	# LightDM is the one program here that lives in /usr/sbin, with the
	# base system's own programs; only it is stripped there.
	[ -f "$DEST/usr/sbin/lightdm" ] &&
		strip --strip-debug "$DEST/usr/sbin/lightdm" 2>/dev/null || true
fi

exit 0

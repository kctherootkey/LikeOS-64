#!/bin/sh
# Build X.Org packages into the port sysroot, in dependency order.
#
# One driver rather than 46 near-identical Makefile.likeos files: the packages
# differ only in which configure options they need, so those live in the table
# below and everything else is shared.  A per-package file would mean copying
# the same cross-build arrangement 46 times and fixing it 46 times.
#
# Each package gets a stamp under .stamps/, so a re-run continues where it left
# off instead of rebuilding the world.
#
# Usage:
#   ./build.sh                 build everything not yet built
#   ./build.sh libX11 libXext  build just these (and rebuild them)
#   ./build.sh -f              force: ignore stamps
#
# Copyright (C) 2026 The LikeOS Project

set -u

here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)

# Which package set this run drives.
#
# The X.Org manifest is the default.  A sub-port -- ports/xorg/gtk3 -- points
# LIKEOS_PORT_DIR at its own directory and reuses this driver unchanged, so
# there is one cross-build arrangement for two package sets rather than a second
# copy of it that has to be fixed twice.
#
# Only the package set moves.  $here stays ports/xorg throughout, because the
# toolchain wrappers, the host-tool directory and the sysroot are SHARED: a GTK
# program links against the same libX11 the X port built, with the same compiler
# driver, so there is nothing to separate.
port=$(cd "${LIKEOS_PORT_DIR:-$here}" && pwd)
list="$port/packages.list"
stamps="$port/.stamps"
logs="$port/.logs"
SYSROOT="${LIKEOS_SYSROOT:-$root/build/xorg-sysroot}"
export LIKEOS_SYSROOT="$SYSROOT"

# Where BUILD-time tools go.
#
# NOT the sysroot: that describes the target, and a binary compiled for this
# machine sitting in it would be one careless copy away from the image.
#
# NOT under build/ either, which was the first attempt: `make clean` deletes
# everything in build/ except xorg-sysroot, so the tools vanished while
# .stamps still said they were built -- and the next build that needed one
# of them failed with "<tool>: not found".  This lives beside .stamps and .logs, which are the
# port's own build state and which the top-level clean does not touch, so the
# three cannot get out of step with each other -- and clean.sh removes all
# three together, keeping only the meson venv `make deps` installs here.
HOSTTOOLS="$here/.hosttools"

# $HOSTTOOLS/share/aclocal is made here rather than left to whichever
# build-host package first installs an m4 file: likeos-autogen.sh points
# aclocal at it, and automake 1.16 (Ubuntu 22.04) treats an -I on a directory
# that does not exist as a fatal error rather than a warning.  Made
# unconditionally so the search path is the same whether or not the GTK stack
# -- the only thing that builds intltool -- is part of this build.
mkdir -p "$stamps" "$logs" \
	"$SYSROOT/usr/include" "$SYSROOT/usr/lib/pkgconfig" \
	"$SYSROOT/usr/share/aclocal" "$SYSROOT/usr/share/pkgconfig" \
	"$SYSROOT/usr/bin" "$HOSTTOOLS/share/aclocal"

# Descriptions for things LikeOS satisfies natively, so a package's dependency
# check succeeds for the right reason instead of being switched off.
for pc in "$here"/toolchain/sysroot-pc/*.pc; do
	[ -f "$pc" ] || continue
	cp -n "$pc" "$SYSROOT/usr/lib/pkgconfig/" 2>/dev/null || true
done

# Publish the system's own curses into the sysroot.
#
# It is not an X.Org package and is not built here -- it lives in
# ports/lib/ncurses-likeos and ships on the image already -- but xterm needs it
# and looks for it the ordinary way, with <curses.h> and -lncurses.  Neither
# spelling resolves to a library called ncurses.so, so the header is published
# and a conventional libncurses.so name is pointed at the real file.
#
# The SONAME recorded in that file is "ncurses.so", so linking through the
# alias still produces a NEEDED of ncurses.so -- which is exactly what is on
# the image.  The alias exists for the build only.
ncurses_dir="$root/ports/lib/ncurses-likeos"
if [ -f "$ncurses_dir/curses.h" ]; then
	for h in curses.h ncurses.h term.h; do
		[ -f "$ncurses_dir/$h" ] &&
			cp -u "$ncurses_dir/$h" "$SYSROOT/usr/include/$h"
	done
	[ -f "$root/build/ncurses.so" ] &&
		ln -sfn "$root/build/ncurses.so" "$SYSROOT/usr/lib/libncurses.so"
fi

force=0
case "${1:-}" in
-f)
	force=1
	shift
	;;
esac
want=$*

# ---------------------------------------------------------------------------
# Per-package configure options.
#
# The recurring themes:
#   --disable-specs/--without-xmlto/--without-fop  documentation needs a
#       toolchain (xmlto, fop, xsltproc) that produces nothing we ship.
#   --disable-malloc0returnsnull  a cross build cannot run the test program
#       that decides this, and guessing wrong corrupts every zero-size alloc.
#   --disable-static  we link everything dynamically; static archives just
#       double the build time.
# ---------------------------------------------------------------------------
# Build the helper programs a package RUNS during its own build.
#
# A package that generates source with a tool it builds itself has a problem
# under cross compilation: configure hands that tool the cross compiler, so the
# result cannot execute on the build host.  It fails as "cannot execute:
# required file not found" -- the target's dynamic loader is missing, not the
# tool.
#
# The tool has to be built for the HOST instead.  Both the object and the
# executable are produced here so make finds them newer than the source and does
# not relink them with the cross compiler.
host_tools() {
	case "$1" in
	# No package in the manifests needs one at present.
	esac
	return 0
}

pkg_opts() {
	case "$1" in
	xorgproto) echo "--disable-specs" ;;
	# The older Intel VA-API driver (Gen4 to Gen9.5): its DRI2 output
	# path through X, no Wayland, no tests.
	intel-vaapi-driver) echo "--enable-x11 --disable-wayland --disable-tests --disable-hybrid-codec" ;;
	# vainfo and the sample programs, on the DRM and X11 back ends.
	libva-utils) echo "--enable-drm --enable-x11 --disable-wayland --disable-tests" ;;
	xvinfo) echo "" ;;
	xtrans) echo "--disable-docs" ;;
	libXau | libXdmcp) echo "--disable-docs --without-xmlto --without-fop" ;;
	libxcb) echo "--disable-docs --without-doxygen --enable-xinput --enable-xkb" ;;
	libX11)
		echo "--disable-specs --without-xmlto --without-fop \
		      --disable-xf86bigfont --enable-xthreads \
		      --disable-malloc0returnsnull"
		;;
	libXext | libXrender | libXfixes | libXdamage | libXcomposite | \
		libXrandr | libXcursor | libXi | libXtst | libXmu | \
		libXScrnSaver)
		echo "--disable-specs --without-xmlto --without-fop \
		      --disable-malloc0returnsnull"
		;;
	libICE | libSM) echo "--disable-specs --without-xmlto --without-fop --disable-docs" ;;
	libXt) echo "--disable-specs --without-xmlto --without-fop --disable-malloc0returnsnull" ;;
	libxkbfile) echo "--disable-docs" ;;
	libdrm)
		# The test tools (modetest, vbltest, proptest) publish no manual
		# pages -- upstream treats them as developer programs and
		# documents them through their own -h output.  Here they are the
		# first thing anyone reaches for when a display does not come up,
		# so the port carries pages for them, written from their option
		# tables; drminfo's page rides along, since it belongs to the
		# same set of tools even though the program is this system's own.
		# Installed into the sysroot's man1 so that the repository's
		# xorg-manpages target renders them exactly like the pages that
		# did come from a source tree.
		if [ -d "$here/man" ]; then
			mkdir -p "$SYSROOT/usr/share/man/man1" || return 1
			for m in "$here/man"/*.1; do
				[ -f "$m" ] || continue
				cp -f "$m" "$SYSROOT/usr/share/man/man1/" || return 1
			done
		fi
		;;
	libXpm) echo "--disable-docs --without-xmlto --without-fop --disable-open-zfile" ;;
	libXaw) echo "--disable-specs --without-xmlto --without-fop --disable-docs" ;;
	libfontenc) echo "--disable-docs" ;;
	libXfont2) echo "--disable-docs --disable-devel-docs --without-xmlto --without-fop" ;;
	libpciaccess) echo "--disable-docs" ;;
	libxcvt) echo "" ;;
	xkeyboard-config) echo "--disable-runtime-deps --with-xkb-rules-symlink=xorg" ;;
	xkbcomp) echo "--disable-docs" ;;
	# The rules directory is stated rather than left to the default:
	# setxkbmap looks its rules (evdev) up there, and it has to be the
	# directory the server compiles its keymaps from, which is where
	# xkeyboard-config installs on the image.
	setxkbmap) echo "--with-xkb-config-root=/usr/share/X11/xkb" ;;
	font-util) echo "--with-fontrootdir=/usr/share/fonts/X11" ;;
	font-misc-misc | font-cursor-misc | font-daewoo-misc | font-isas-misc)
		# Uncompressed .pcf, because libXfont2 here is built without zlib
		# ("checking for zlib... no") and cannot read a .pcf.gz.  The
		# failure that causes is not obvious from the other end: the
		# server finds the font directory, then dies with "could not
		# open default font 'fixed'" as though the file were missing.
		echo "--with-compression=no --with-fontrootdir=/usr/share/fonts/X11"
		;;
	xorg-server)
		# Two shapes of server, decided by what the sysroot holds.
		#
		# GLX is on when Mesa is in the sysroot, and only then: its
		# configure needs gl.pc, and Mesa is built by the GTK3 port,
		# which comes AFTER this one -- a fresh build in manifest order
		# gets a server without GLX, and `./build.sh xorg-server` after
		# gtk3/build.sh mesa gets one with it.  The driver path is given
		# explicitly (patches/xorg-server/0006): asked of pkg-config it
		# comes back with the host sysroot prefixed.
		#
		# The display-manager path (libdrm, DRI2, DRI3, Present, glamor,
		# the modesetting driver) is on when libdrm AND Mesa's libgbm
		# are there.  glamor is the GL-backed acceleration the
		# modesetting driver draws with, through EGL on a GBM device;
		# DRI3 hands clients a render node and takes their buffers as
		# descriptors, which needs xtrans fd passing (configure only
		# knows the systems it can assume that on, so it is stated) and
		# libxshmfence.  Without them the server is the fbdev + software
		# GLX one, which is also what /etc/X11/xorg.conf selects on a
		# machine without /dev/dri/card0 (res/xorg/xserverrc).
		if [ -f "$SYSROOT/usr/lib/pkgconfig/gl.pc" ]; then
			glx="--enable-glx --with-dri-driver-path=/usr/lib/dri"
		else
			glx="--disable-glx"
		fi
		if [ -f "$SYSROOT/usr/lib/pkgconfig/libdrm.pc" ] && \
		   [ -f "$SYSROOT/usr/lib/pkgconfig/gbm.pc" ]; then
			drm="--enable-libdrm --enable-dri2 --enable-dri3 \
			     --enable-present --enable-glamor \
			     --enable-xshmfence --enable-xtrans-send-fds"
		else
			drm="--disable-libdrm --disable-dri2 --disable-dri3 \
			     --disable-glamor"
		fi
		#
		# Also off: DRI1 (the pre-DRI2 protocol, needs the drivers
		# nothing here has), pciaccess (the library is built for its
		# header, but nothing here can reach the bus -- the modesetting
		# driver opens the node it is told in xorg.conf), vgahw (VGA
		# registers through port I/O, which userspace cannot do here),
		# int10 (real-mode BIOS calls), and the input thread (errno
		# is thread-local now, but the thread has not been revalidated).
		echo "$glx $drm --disable-dri \
		      --disable-xvfb --disable-xnest --disable-xwayland \
		      --disable-xephyr --disable-dmx --disable-docs \
		      --disable-devel-docs --disable-selective-werror \
		      --disable-systemd-logind --disable-suid-wrapper \
		      --without-dtrace --disable-config-udev --disable-config-hal \
		      --enable-xorg --with-fontrootdir=/usr/share/fonts/X11 \
		      --disable-input-thread \
		      --disable-pciaccess --disable-int10-module \
		      --with-int10=stub \
		      --with-sha1=libcrypto --with-default-xkb-rules=evdev \
		      --disable-vgahw"
		;;
	xf86-input-evdev | xf86-input-libinput | xf86-video-fbdev)
		# Install directories must be given as TARGET paths.  Left to
		# themselves these packages read them back with
		# `pkg-config --variable=sdkdir xorg-server`, and pkg-config --
		# correctly, for compiler flags -- prefixes every path it
		# reports with PKG_CONFIG_SYSROOT_DIR.  Adding DESTDIR on top of
		# that installs into $SYSROOT/$SYSROOT/usr/... , which succeeds
		# silently and puts the files somewhere nothing will look.
		echo "--with-sdkdir=/usr/include/xorg \
		      --with-xorg-module-dir=/usr/lib/xorg/modules"
		;;
	xinit) echo "--with-xinitdir=/etc/X11/xinit" ;;
	xauth | xsetroot | xset | xrandr | twm) echo "" ;;
	xclock)
		# Without Xft, which would mean porting fontconfig and expat
		# first -- a lot of machinery for a clock.  configure defaults
		# it to "try", but the try is fatal: PKG_CHECK_MODULES aborts
		# rather than falling back, so it has to be said explicitly.
		#
		# The analogue clock face is unaffected; only the digital mode's
		# antialiased text falls back to a core bitmap font.
		#
		# (fontconfig and expat ARE built now, for libXft; this could be
		# revisited, but it changes how the clock renders and the current
		# rendering is what is wanted.)
		#
		# --with-appdefaultdir because xclock otherwise asks pkg-config
		# for libXt's appdefaultdir and installs to
		# $(DESTDIR)$(appdefaultdir).  pkg-config prefixes
		# PKG_CONFIG_SYSROOT_DIR when reporting a .pc VARIABLE, so the
		# answer already contains the sysroot and DESTDIR then doubles
		# it: the file landed in <sysroot>/<sysroot>/usr/share/X11/
		# app-defaults and never reached the image.  Nothing complained,
		# because an app-defaults file that is not there is not an error
		# -- the program starts with its built-in defaults.  Stating the
		# path removes the guess; xterm below does the same thing.
		echo "--without-xft \
		      --with-appdefaultdir=/usr/share/X11/app-defaults"
		;;
	xterm)
		echo "--disable-imake --enable-256-color --disable-desktop \
		      --with-app-defaults=/usr/share/X11/app-defaults"
		;;
	fontconfig)
		# Docs need docbook and python; --disable-docs covers both.
		#
		# The default font path is stated because fontconfig's guess is a
		# list of directories this system does not have, and a font path
		# that points nowhere means every fontconfig client falls back to
		# whatever the X core protocol offers.
		#
		# Its install step wants to run fc-cache, which is a TARGET
		# binary and could not run on the build host -- but upstream
		# already guards that with `test -z "$(DESTDIR)"` and we always
		# install with a DESTDIR, so no flag is needed for it.
		echo "--disable-docs --disable-docbook \
		      --with-default-fonts=/usr/share/fonts/X11/misc"
		;;
	libXft)
		echo "--disable-specs --without-xmlto --without-fop"
		;;
	# ---- the TLS chain, for Claws Mail ---------------------------------
	#
	# --disable-doc throughout, for the reason every X.Org package here has
	# its documentation off: the manual is Texinfo, building it needs
	# makeinfo on the BUILD host, and what it produces is a .info file that
	# nothing on the image can read -- this system's manual is a flat
	# directory of preformatted man pages.  libtasn1 is where that first
	# stopped a build, and only at `make install', after everything real had
	# already compiled.
	libtasn1) echo "--disable-doc --disable-gtk-doc" ;;
	mpfr)
		# GMP is named explicitly rather than left to the include path:
		# MPFR's configure links a probe against it, and if it resolves
		# gmp.h from the sysroot while the link picks up the BUILD host's
		# library the probe passes and the resulting library is subtly
		# the wrong one.  --disable-doc for the reason libtasn1 has it.
		echo "--disable-doc --with-gmp=$SYSROOT/usr"
		;;
	gnutls)
		# p11-kit is smart-card and PKCS#11 support: another library, a
		# module directory and a daemon, for hardware nothing here can
		# reach.  The included unistring avoids porting libunistring for
		# the handful of Unicode routines GnuTLS uses.  The tools
		# (certtool, gnutls-cli) are diagnostics for a machine with a
		# terminal and time to spend; Claws links the library.
		# The trust store is named at build time because that is the
		# only moment GnuTLS accepts one: its verification API asks
		# for "the system trust", and with no default configured that
		# answer is empty -- glib-networking (WebKit's TLS) then fails
		# every https:// certificate, and Claws can only trust servers
		# the user has clicked through.  The path is where the image
		# has always shipped its CA bundle.
		echo "--disable-doc --disable-tests --disable-tools \
		      --without-p11-kit --with-included-unistring \
		      --without-tpm --without-tpm2 --disable-libdane \
		      --disable-guile \
		      --with-default-trust-store-file=/etc/ssl/certs/ca-certificates.crt"
		;;
	enchant)
		# hunspell is the backend, and the only one: aspell, nuspell,
		# hspell, voikko and zemberek are not ported, and Enchant tries
		# every provider it was built with before giving up.  Claws asks
		# for an en_US speller the moment a compose window opens and
		# treats a refusal as an error, so "no backend" is not a quiet
		# degradation -- it is a dialog box every time.
		echo "--enable-hunspell --disable-aspell --disable-nuspell \
		      --disable-applespell --disable-hspell --disable-voikko \
		      --disable-zemberek"
		;;
	hunspell)
		# The tools (hunspell, munch, unmunch, hzip) are not staged, but
		# their build is cheap and turning it off is not an option the
		# package offers.  ncurses and readline are, and neither is
		# wanted for a library nothing types at interactively.
		echo "--without-ui --disable-static"
		;;
	libetpan)
		# The mail protocols.  OpenSSL is already on the image and is
		# what libetpan uses for its own TLS; GnuTLS is what Claws uses
		# for its.  Both are built, so both are enabled and the two
		# halves of the application agree about which connections are
		# encrypted.
		echo "--with-openssl --with-gnutls --without-sasl \
		      --disable-db --disable-dependency-tracking"
		;;
	libwebp)
		# The demux component is what WebKit asks pkg-config for; mux
		# costs nothing beside it.  Everything else is the tools'
		# optional image I/O -- the LIBRARY needs none of it, and each
		# would drag a host-side dependency probe into the build.
		echo "--enable-libwebpdemux --enable-libwebpmux \
		      --disable-gl --disable-sdl --disable-png --disable-jpeg \
		      --disable-tiff --disable-gif --disable-wic"
		;;
	libgpg-error)
		echo "--disable-doc --disable-tests --disable-nls \
		      --enable-install-gpg-error-config"
		;;
	libgcrypt)
		# --disable-asm: the assembler modules probe the platform by
		# OS name and this system is on nobody's list; the C fallbacks
		# are what every port here would get anyway, and WebCrypto is
		# not a throughput path.
		#
		# --enable-random=getentropy names the one entropy gatherer
		# this system has.  Auto-detection builds the whole museum --
		# including the legacy device-polling module, which includes
		# <sys/syscall.h> and stops the build on a header this libc
		# does not carry.  getentropy(3) is in this libc precisely for
		# this consumer.
		echo "--disable-doc --disable-asm \
		      --enable-random=getentropy \
		      --with-libgpg-error-prefix=$SYSROOT/usr"
		;;
	nghttp2)
		# Only libnghttp2: the bundled tools (nghttpx, h2load) are
		# C++23 programs nothing here ships, and --enable-lib-only is
		# upstream's switch for exactly this case.
		echo "--enable-lib-only --disable-examples"
		;;
	libxslt)
		echo "--without-python --without-debug --without-profiler \
		      --with-crypto"
		;;
	libxml2)
		# GtkSourceView reads its syntax definitions with the tree and
		# reader APIs; nothing here wants the rest.  Python needs an
		# interpreter on the target, lzma a compression library that is
		# not ported, and modules the dynamic-extension machinery for
		# XSLT plugins.  zlib IS ported, so compressed documents work.
		echo "--without-python --without-lzma --without-modules \
		      --with-zlib --without-debug"
		;;
	libfm-extra | libfm)
		# The same tarball twice; the difference is the first option.
		#
		# --with-extra-only builds libfm-extra alone -- the XML parser
		# and string helpers menu-cache links -- and nothing that needs
		# menu-cache, which is what breaks the circle between them.
		# See the manifest.
		#
		# Off in both halves:
		#   udisks   a system service reached over a session bus, for
		#            mounting removable media.  Neither exists here, and
		#            GIO's own mount monitoring covers what does.
		#   exif     libexif, for reading a JPEG's embedded thumbnail
		#            instead of scaling the image.  Not ported; the
		#            thumbnails are produced through gdk-pixbuf either
		#            way, just without that shortcut.
		#   gtk-doc  the reference manual, as everywhere else.
		#   demo     libfm's own toy file manager, which exists to
		#            exercise the library.  PCManFM is the real one.
		#   old-actions
		#            the SUPERSEDED implementation of custom file-menu
		#            actions, written in Vala.  The feature is not lost
		#            with it: 1.4 carries a C implementation
		#            (src/base/fm-action.c) that is built
		#            unconditionally, and the menu module that shows
		#            those actions uses that one.  What the option
		#            controls is whether the old Vala copy is compiled
		#            as well -- and a tag export ships the .vala
		#            sources without the generated C a release tarball
		#            would have, so keeping it would mean a Vala
		#            compiler in the build-host requirements for code
		#            that duplicates code already built.
		opts="--disable-udisks --disable-exif --disable-gtk-doc \
		      --disable-demo --disable-old-actions"
		case "$1" in
		libfm-extra) echo "$opts --with-extra-only" ;;
		*) echo "$opts --with-gtk=3" ;;
		esac
		;;
	pcmanfm)
		# GTK3, to match the libfm-gtk3 built above: libfm installs one
		# library per toolkit version and pcmanfm has to ask for the
		# same one, or its configure finds no libfm-gtk at all.
		echo "--with-gtk=3"
		;;
	gtk+)
		# GTK 2, for HexChat.  (GTK 3 is the meson package `gtk'; this
		# is the one whose tarball is still called gtk+.)
		#
		# X11 and nothing else: the other gdktargets are quartz, win32
		# and directfb.
		#
		# Off: Xinerama, because libXinerama is not in the X port and a
		# single-head desktop is what this is; CUPS and PAPI, which are
		# printing systems reached over a network; libjasper, a JPEG2000
		# decoder with a long history of its own; and gtk-doc, whose
		# toolchain produces nothing shipped here.
		#
		# --disable-rebuilds is what keeps a cross build honest.  GTK 2
		# regenerates several sources with tools it has just built --
		# gdk-pixbuf-csource over the stock icons, the marshaller
		# tables -- and those binaries are compiled for the TARGET, so
		# running them here fails.  The tarball ships the generated
		# copies for exactly this case; the option says to use them.
		#
		# --enable-explicit-deps=no keeps the .pc file to the libraries
		# a caller actually links.  With it on, gtk+-2.0.pc lists every
		# transitive X library by absolute build-host path.
		echo "--with-gdktarget=x11 --disable-xinerama \
		      --disable-cups --disable-papi --without-libjasper \
		      --disable-gtk-doc --disable-gtk-doc-html \
		      --disable-glibtest --disable-introspection \
		      --disable-rebuilds --enable-explicit-deps=no \
		      --disable-static"
		;;
	claws-mail)
		# Off: everything needing a desktop session bus, a system
		# service or a toolchain this system does not have.  --disable-svg
		# in particular keeps librsvg -- and with it a Rust toolchain --
		# out of the dependency graph, for the same reason the Adwaita
		# icon theme is pinned to its last PNG release.
		# --enable-fancy-plugin is stated rather than left to its
		# auto-detection: the plugin is the HTML mail viewer and the
		# reason claws-mail sits BELOW webkitgtk in the manifest, and
		# an auto probe that quietly found nothing would ship a mail
		# client that renders HTML as a wall of tags with no error
		# anywhere.  Stated, a missing WebKit stops the build at
		# configure, which is where a broken order should surface.
		echo "--disable-dbus --disable-gnome --disable-libnotify \
		      --disable-gpgme --disable-compface --disable-ldap \
		      --disable-jpilot --disable-networkmanager-support \
		      --disable-svg --disable-valgrind --disable-manual \
		      --enable-gnutls --enable-enchant --enable-libetpan \
		      --enable-fancy-plugin"
		;;
	libxklavier)
		# The keyboard-layout registry liblightdm-gobject links.  XKB
		# only: the xmodmap backend reads /usr/share/xmodmap, which this
		# system does not have.  The XKB data and xkbcomp are where the
		# X port installs them on the target -- stated, because the
		# defaults are asked of the build host (its xkbcomp) or of the
		# sysroot's pkg-config.  Introspection, Vala bindings and the
		# reference manual need generators that would have to run here.
		echo "--disable-introspection --disable-vala --disable-gtk-doc \
		      --disable-xmodmap-support \
		      --with-xkb-base=/usr/share/X11/xkb --with-xkb-bin-base=/usr/bin"
		;;
	lightdm)
		# The display manager.  PAM is the system's own libpam (published
		# into the sysroot by ../import-libpam.sh before this port runs).
		# The greeter is the WebKit one built after it, the default
		# session is LikeOS's desktop (/usr/share/xsessions/likeos.desktop)
		# and the greeter runs as the system account `lightdm'.
		#
		# Off: the regression tests (they build a fake X server and
		# a fake logind for the build host), introspection and Vala
		# (generators that run the target library), the Qt5 client
		# library (no Qt here), libaudit (no audit subsystem) and the
		# reference manual.
		echo "--disable-tests --disable-introspection --disable-vala \
		      --disable-liblightdm-qt5 --disable-libaudit \
		      --disable-gtk-doc \
		      --with-greeter-session=lightdm-webkit2-greeter \
		      --with-user-session=likeos --with-greeter-user=lightdm"
		;;
	pcre2)
		# The JIT on, as distributions ship it: GRegex and VTE compile
		# their patterns to machine code, and VTE reports a library
		# without it ("PCRE2 library was built without JIT support")
		# every time a terminal starts.  It needs nothing but anonymous
		# executable mappings, which JavaScriptCore's JIT already uses.
		echo "--enable-jit"
		;;
	gettext)
		# The bindings for languages this system has no runtime for, and
		# the pieces of the tools that would otherwise be configured.
		# --without-emacs: the Lisp mode is for editing .po files on the
		# build host.  --disable-openmp: it would link the host's libgomp
		# and with it the host libc, which then collides with ours over
		# errno -- the same reason pixman has it off.
		#
		# NOT --disable-nls, which is the obvious-looking flag and is
		# exactly wrong here.  For an ordinary package it means "do not
		# translate this program"; for gettext itself it means "do not
		# build libintl", and the build then completes, reports success
		# and installs nothing -- USE_NLS=no leaves libintl.la as a
		# noinst convenience library that never reaches the sysroot.
		# The next package to want -lintl is where that surfaces.
		echo "--disable-java --disable-csharp --disable-d \
		      --disable-modula2 --disable-openmp --disable-curses \
		      --disable-rpath --without-emacs --disable-acl"
		;;
	*) echo "" ;;
	esac
}

# Options for the NATIVE half of a needs_host_build() package.  Everything the
# generators do not need is switched off: this build exists to produce five
# small programs, not a second copy of the library to develop against.
meson_host_opts() {
	case "$1" in
	mesa)
		# Only the two build-host programs the Intel driver's own build
		# runs (mesa_clc, vtn_bindgen2), against the HOST's LLVM and
		# clang: no drivers, no platforms, nothing for the image.
		echo "-Dmesa-clc=enabled -Dinstall-mesa-clc=true \
		      -Dprecomp-compiler=enabled -Dinstall-precomp-compiler=true \
		      -Dgallium-drivers=[] -Dvulkan-drivers=[] -Dplatforms=[] \
		      -Dglx=disabled -Degl=disabled -Dgbm=disabled \
		      -Dopengl=false -Dgles1=disabled -Dgles2=disabled \
		      -Dllvm=enabled -Dshared-llvm=enabled \
		      -Dbuild-tests=false -Dtools=[] -Dvideo-codecs=[] \
		      -Dzstd=disabled -Dlmsensors=disabled -Dlibunwind=disabled \
		      -Dvalgrind=disabled"
		;;
	glib)
		echo "-Dtests=false -Dinstalled_tests=false -Dnls=disabled \
		      -Dman-pages=disabled -Dintrospection=disabled \
		      -Dselinux=disabled -Dlibmount=disabled -Ddtrace=false \
		      -Dsystemtap=false -Dsysprof=disabled -Dglib_debug=disabled \
		      -Ddefault_library=static"
		;;
	*) echo "" ;;
	esac
}

# Per-package environment for the configure run.
#
# Almost always empty.  This is for the case where a package decides something
# about the platform from a hardcoded list of operating-system names rather than
# by testing for it -- a list this system will never be on.  Autoconf caches
# such answers in a gt_cv_/ac_cv_ variable, and a cache variable already set in
# the environment is taken as given and the test skipped, so the answer can be
# supplied without patching a generated configure script.
#
# Only for answers that are TRUE here.  Setting one of these to defeat a test
# that is telling the truth would hide a real gap rather than fill it.
#
# The other use, one entry below: naming a program configure must take from the
# SYSROOT, where the package looks for it on $PATH or under its own --prefix and
# so finds the build host's copy instead.
pkg_env() {
	# Answers that hold for EVERY package, because they are facts about this
	# system rather than about any one of them.  A cache variable a package
	# does not use is simply ignored, so stating them once is safe and keeps
	# the next gnulib-bearing package from failing the same way.
	#
	# gt_cv_locale_fake: gnulib calls a locale_t "fake" when it is a token
	# rather than a description -- when newlocale() cannot produce distinct
	# locales and the object carries no per-category names.  That is exactly
	# what this libc has: one locale, one singleton object, and newlocale()
	# returns it whatever it is asked for.
	#
	# gnulib decides this from a list of OS names (OpenBSD, Android) and
	# answers "no" for anything it does not recognise, which then selects
	# code that reads names out of the locale object.  There are none to
	# read, so the build stops at "#error Please port gnulib
	# getlocalename_l-unsafe.c to your platform".  Saying yes selects
	# gnulib's own name-tracking path, written for precisely this situation.
	# gettext hit it first; GnuTLS, carrying its own copy of gnulib, hit the
	# identical wall three packages later.
	common="gt_cv_locale_fake=yes"

	case "$1" in
	intel-vaapi-driver)
		# Where the driver installs: configure asks libva's pkg-config
		# file, which the port's pkg-config answers with the sysroot
		# already prefixed, and `make install DESTDIR=' would then
		# prefix it AGAIN.  The path on the image is what is wanted.
		echo "$common LIBVA_DRIVERS_PATH=/usr/lib/dri"
		;;
	libgcrypt | claws-mail)
		# Which gpgrt-config answers for libgpg-error.
		#
		# Both carry AM_PATH_GPG_ERROR, and it looks for the tool in
		# "$prefix/bin:$PATH" -- where $prefix is the package's own
		# INSTALL prefix, /usr, so the first hit is the build host's
		# /usr/bin/gpgrt-config.  Being found, it wins: the macro
		# prefers gpgrt-config over the gpg-error-config that
		# --with-libgpg-error-prefix correctly pointed into the sysroot,
		# derives a libdir from `$CC -print-search-dirs' (host paths),
		# and then reports the HOST's libgpg-error version:
		#
		#   checking for gpgrt-config... /usr/bin/gpgrt-config
		#   configure: Use gpgrt-config with /usr/lib/x86_64-linux-gnu
		#   checking for GPG Error - version >= 1.56... no
		#   configure: error: libgpg-error is needed.
		#
		# jammy's is 1.43, so libgcrypt stops -- on a machine where the
		# sysroot holds the 1.61 this port just built, and on a machine
		# with no libgpg-error-dev installed the same tree configures
		# fine.  An absolute path in this variable is what the macro
		# documents as the override ("Let the user override the test
		# with a path"), and from it the macro derives the sysroot
		# prefix and finds the gpg-error.pc beside it.
		#
		# claws-mail for the same macro, where it decides gpgme rather
		# than gpg-error: asking the host about a library that is not
		# in this sysroot can only produce a wrong yes.
		echo "$common GPGRT_CONFIG=$SYSROOT/usr/bin/gpgrt-config"
		;;
	lightdm)
		# The user guide (help/) is a yelp document, and configure's
		# YELP_HELP_INIT insists on finding xmllint for it even though
		# only that directory's rules run it -- and help/ is not built
		# here (make_dirs).  Naming a tool that does nothing answers the
		# check without pretending the guide could be built: nothing in
		# the directories that ARE built calls it.
		echo "$common XMLLINT=true"
		;;
	startup-notification)
		# "Does realloc(NULL, n) behave as malloc(n)?"  Answered by
		# RUNNING a test program, which a cross build cannot do, and
		# with no cached fallback -- so configure stops rather than
		# guessing.
		#
		# It does: realloc() in this libc opens with
		# `if (!oldmem) return malloc(bytes);`, which is what C89
		# required and every standard since has repeated.
		echo "$common lf_cv_sane_realloc=yes"
		;;
	*) echo "$common" ;;
	esac
}

# Per-package meson options, the counterpart of pkg_opts() above.
meson_opts() {
	case "$1" in
	glu)
		# The default provider is glvnd; this system's GL is Mesa's
		# classic libGL, whose pkg-config name is plain "gl".
		echo "-Dgl_provider=gl"
		;;
	mesa)
		# GL for the desktop.  svga is the driver for the VMware SVGA3D
		# device behind /dev/dri (the kernel's vmwgfx interface);
		# llvmpipe is the renderer wherever there is no such device
		# (and the fallback the loader picks when the device has no 3D),
		# softpipe the no-JIT fallback a debug session can force with
		# GALLIUM_DRIVER=softpipe.  system 'likeos' counts as a KMS/DRM
		# system (patches/mesa/0003), so libdrm, DRI3 and GBM are in.
		# The llvm dependency is answered by toolchain/llvm-config (a
		# wrapper; the sysroot's real llvm-config is a target binary the
		# host cannot run).
		#
		# iris is the driver for Intel integrated graphics behind the
		# kernel's i915 interface.  Its build compiles helper kernels
		# with mesa_clc/vtn_bindgen2 from the native half of this
		# package (meson_host_opts), found on PATH in $HOSTTOOLS/bin:
		# hence -Dmesa-clc=system.  Ray tracing (intel-rt) needs more
		# than that and nothing here uses it; intel-elk keeps the Gen8
		# (Broadwell) compiler in, which the kernel driver supports.
		if mesa_iris_wanted 2>/dev/null; then
			drivers="svga,llvmpipe,softpipe,iris"
			iris="-Dmesa-clc=system -Dprecomp-compiler=system \
			      -Dintel-rt=disabled -Dintel-elk=true"
		else
			drivers="svga,llvmpipe,softpipe"
			iris=""
		fi
		#
		# b_ndebug=true: assert() compiled out, as in the distribution
		# builds (Debian/Ubuntu configure Mesa with -Db_ndebug=true).
		# Mesa's own default (debugoptimized, b_ndebug=if-release) keeps
		# the debug-only checks, and several of them abort a web process
		# over state its release code paths handle -- the svga surface
		# cache, for one, when GL contexts are torn down on two threads
		# at once during shutdown.
		echo "-Db_ndebug=true \
		      -Dgallium-drivers=$drivers -Dvulkan-drivers=[] $iris \
		      -Dplatforms=x11 -Dglx=dri -Degl=enabled -Dgbm=enabled \
		      -Dgles1=disabled -Dgles2=enabled -Dopengl=true \
		      -Dllvm=enabled -Dshared-llvm=enabled -Ddraw-use-llvm=true \
		      -Dglvnd=disabled -Dzstd=disabled -Dlmsensors=disabled \
		      -Dlibunwind=disabled -Dvalgrind=disabled \
		      -Dbuild-tests=false -Dtools=[] -Dvideo-codecs=[]"
		;;
	pixman)
		# OpenMP drags in the host's libgomp, and with it the host libc,
		# which then collides with ours over errno.  The tests are the
		# only thing that used it.
		echo "-Dopenmp=disabled -Dtests=disabled -Ddemos=disabled \
		      -Dgtk=disabled -Dlibpng=disabled"
		;;
	libxkbcommon)
		echo "-Denable-docs=false -Denable-wayland=false \
		      -Denable-xkbregistry=false -Denable-tools=false \
		      -Denable-bash-completion=false"
		;;
	libpciaccess) echo "-Dzlib=disabled" ;;
	libinput)
		# The library, its quirks database (model-specific fixes for
		# Elan, Synaptics, Dell, HP, ... touchpads, installed to
		# /usr/share/libinput) and the command-line tools that work
		# without a GUI -- `libinput list-devices' and `libinput
		# debug-events' are how a touchpad is diagnosed on the machine.
		#
		# Off: libwacom (tablet database; no tablets supported here),
		# the GTK debug viewer, the test suite (target programs; needs
		# the check framework), documentation (Doxygen and Sphinx),
		# zsh completion and Lua plugins.  mtdev stays on, for
		# multitouch devices of the older protocol.
		echo "-Dlibwacom=false -Ddebug-gui=false -Dtests=false \
		      -Dinstall-tests=false -Ddocumentation=false \
		      -Dzshcompletiondir=no -Dlua-plugins=disabled \
		      -Dmtdev=true"
		;;
	# libxshmfence: futexes through this libc (patches/libxshmfence), the
	# fence files in /dev/shm.
	libxshmfence) echo "--enable-futex --with-shared-memory-dir=/dev/shm" ;;
	xkeyboard-config) echo "-Dcompat-rules=true -Dxorg-rules-symlinks=true" ;;
	# libdrm: the drivers this kernel has (vmwgfx, and the Intel buffer
	# manager the older VA-API driver is written against); the test
	# programs (modetest, vbltest, proptest) are installed as the display
	# driver's diagnostics; no udev here.
	libdrm) echo "-Dvmwgfx=enabled -Dintel=enabled -Dradeon=disabled \
		      -Damdgpu=disabled -Dnouveau=disabled -Domap=disabled \
		      -Dexynos=disabled -Dfreedreno=disabled -Dtegra=disabled \
		      -Detnaviv=disabled -Dudev=false -Dvalgrind=disabled \
		      -Dcairo-tests=disabled -Dman-pages=disabled \
		      -Dtests=true -Dinstall-test-programs=true" ;;

	# ---- the GTK3 stack ------------------------------------------------
	#
	# Two themes run through all of these.  Tests and benchmarks are off
	# everywhere: they are built for the TARGET and so cannot be run here,
	# and they reach for interfaces the libraries themselves do not (it was
	# HarfBuzz's GPU test, not HarfBuzz, that first wanted std::nan).
	# Introspection and documentation are off for the same reason
	# throughout the X port -- both need a toolchain whose output nothing
	# on the image consumes.
	glib)
		echo "-Dlibmount=disabled -Dselinux=disabled -Dxattr=false \
		      -Dintrospection=disabled -Ddtrace=false -Dsystemtap=false \
		      -Dsysprof=disabled -Dtests=false -Dinstalled_tests=false \
		      -Dman-pages=disabled -Dglib_debug=disabled -Dnls=enabled"
		;;
	fribidi) echo "-Ddocs=false -Dbin=false -Dtests=false" ;;
	harfbuzz)
		# cairo is disabled deliberately: HarfBuzz uses it only for its
		# own view/trace utilities, and enabling it would make HarfBuzz
		# and Cairo mutually dependent -- Cairo wants HarfBuzz for
		# cairo-ft.  The utilities go with it, which is no loss; nothing
		# on the image runs hb-view.
		# icu=enabled, for WebKit: its cmake requires HarfBuzz WITH
		# the ICU integration (find_package(HarfBuzz REQUIRED
		# COMPONENTS ICU)), which is a separate small library
		# (libharfbuzz-icu) built only when ICU is in the sysroot --
		# and ICU is, because the manifest builds it above this.
		echo "-Dglib=enabled -Dgobject=enabled -Dfreetype=enabled \
		      -Dcairo=disabled -Dicu=enabled -Dchafa=disabled \
		      -Dtests=disabled -Ddocs=disabled -Dbenchmark=disabled \
		      -Dutilities=disabled -Dintrospection=disabled"
		;;
	cairo)
		# symbol-lookup wants libbfd, which is a build-host debugging
		# convenience; tee and the platform backends are for systems
		# this is not.
		echo "-Dxlib=enabled -Dxcb=enabled -Dfreetype=enabled \
		      -Dfontconfig=enabled -Dpng=enabled -Dzlib=enabled \
		      -Dglib=enabled -Dtests=disabled -Dgtk_doc=false \
		      -Dspectre=disabled -Dsymbol-lookup=disabled \
		      -Dquartz=disabled -Dtee=disabled -Dxlib-xcb=disabled"
		;;
	pango)
		echo "-Dintrospection=disabled -Dgtk_doc=false \
		      -Dbuild-testsuite=false -Dcairo=enabled \
		      -Dfreetype=enabled -Dfontconfig=enabled \
		      -Dlibthai=disabled -Dsysprof=disabled"
		;;
	gdk-pixbuf)
		# builtin_loaders=all is the important one: it compiles the
		# image loaders INTO the library, so no loaders.cache has to be
		# produced by running a target binary -- neither at build time,
		# where it could not run, nor on first boot, where it would need
		# a writable cache directory and a program to write it.
		#
		# legacy_xpm and others BOTH default to disabled, and a mail
		# client built around XPM icons needs both.  Claws Mail compiles
		# its icon set in as XPM data arrays and builds every one of
		# them through gdk_pixbuf_new_from_xpm_data(), which is served
		# by the `legacy-xpm' loader and nothing else -- without it the
		# program starts with no icons at all, several hundred
		# "Image type \"legacy-xpm\" is not supported" warnings, and a
		# NULL pixbuf handed to every GTK call that expected one.
		# `others' covers the loaders for .xpm and .xbm FILES (and pnm,
		# tga, icns, qtif), which are what a theme or a user-supplied
		# icon arrives as.
		echo "-Dbuiltin_loaders=all -Dpng=enabled -Djpeg=enabled \
		      -Dtiff=enabled -Dlegacy_xpm=enabled -Dothers=enabled \
		      -Dintrospection=disabled -Dman=false \
		      -Dtests=false -Dinstalled_tests=false \
		      -Dgio_sniffing=false -Ddocumentation=false"
		;;
	atk)
		# ATK alone, out of the at-spi2-core release (see the atk line
		# in gtk3/packages.list).  X11 only matters to the AT-SPI half,
		# which this build leaves out.
		echo "-Datk_only=true -Dx11=disabled -Dintrospection=disabled \
		      -Ddocs=false"
		;;
	at-spi2-core)
		# The rest of the release: libatspi, the ATK bridge
		# (libatk-bridge-2.0, which Chromium initialises when
		# accessibility is turned on), and the accessibility bus --
		# at-spi-bus-launcher, started by the session bus through
		# org.a11y.Bus.service, which runs a private dbus-daemon with
		# accessibility.conf, and at-spi2-registryd on that bus.
		#
		# The bus is dbus-daemon at the path the image has it; the
		# launcher would otherwise compile in whatever the BUILD HOST's
		# search turned up.  dbus-broker and systemd user units have
		# nothing to run under here.  The GTK 2 module is for GTK 2
		# programs loading the bridge as a GTK module, which nothing
		# here does.  X11 stays on: the launcher publishes the bus
		# address on the root window, and registryd's device events
		# come from the X input and XTEST extensions.
		echo "-Dx11=enabled -Duse_systemd=false \
		      -Ddefault_bus=dbus-daemon -Ddbus_daemon=/usr/bin/dbus-daemon \
		      -Dgtk2_atk_adaptor=false -Ddbus_glib=disabled \
		      -Dintrospection=disabled -Ddocs=false"
		;;
	libepoxy)
		# GLX stays ON even though there is no OpenGL on this system.
		#
		# It is tempting to switch it off, and wrong: -Dglx=no omits
		# epoxy/glx.h and the GLX entry points altogether, and GTK's X11
		# backend includes that header unconditionally
		# (gdkglcontext-x11.h) -- so GTK then does not compile at all.
		#
		# Leaving it on costs nothing at runtime.  Epoxy is a DISPATCH
		# library: it resolves GL entry points lazily through dlopen, so
		# a build with GLX support does not require libGL to exist.
		# Where there is none, epoxy_has_glx() answers no, GDK reports
		# that it cannot create a GL context, and GTK draws through
		# cairo -- which is what happens here.
		#
		# EGL is ON for the same reason GLX is, and it was previously
		# off on a wrong premise: that EGL is only the Wayland
		# backend's business.  WebKitGTK needs <epoxy/egl.h> --
		# PlatformDisplay.cpp and the six platform/graphics/egl/*.cpp
		# files include it unconditionally, find_package(Epoxy) is
		# REQUIRED in OptionsGTK.cmake, and SourcesGTK.txt lists those
		# sources behind no feature flag.  Without this the engine does
		# not compile at all.
		#
		# It costs nothing to enable and needs no EGL to exist:
		#   - meson.build asks for `dependency('egl', required: false)`,
		#     so no EGL package has to be found;
		#   - the entry points are generated from the registry/egl.xml
		#     that epoxy SHIPS, so no Khronos headers are needed;
		#   - <epoxy/egl.h> is self-contained -- it pulls in only
		#     epoxy/common.h and the generated header, and it #defines
		#     __egl_h_ / __eglext_h_ specifically to keep the system's
		#     <EGL/egl.h> OUT.
		#
		# At run time epoxy dlopens libEGL.so.1 lazily, exactly as it
		# does libGL for GLX.  Nothing here calls an EGL entry point:
		# the display is created only by
		# initializePlatformDisplayIfNeeded(), whose two call sites are
		# DrawingAreaCoordinatedGraphics (guarded by
		# acceleratedCompositingEnabled, which is false because
		# ENABLE_WEBGL=OFF turns canUseHardwareAcceleration off) and
		# WebChromeClient (inside ENABLE(WEBGL), not compiled).  The
		# WebProcessGLib call sites are inside PLATFORM(WPE).
		#
		# If that ever stops holding, the symptom is loud and specific:
		# "Couldn't open libEGL.so.1" from epoxy, or WebKit's "Could
		# not create default EGL display ... Aborting".  Either means
		# real EGL is needed and Mesa swrast is the next step -- a stub
		# libEGL does NOT help, because PlatformDisplayDefault::create()
		# turns a null display into CRASH().
		echo "-Dglx=yes -Degl=yes -Dx11=true -Dtests=false -Ddocs=false"
		;;
	gtksourceview)
		# The editing widget.  gir and vapi generate bindings for
		# language runtimes this system does not have, and both need a
		# generator that would have to RUN here while being built for
		# the target.  The Glade catalog describes the widget to an
		# interface designer, which is a development-machine program.
		echo "-Dgir=false -Dvapi=false -Dgtk_doc=false \
		      -Dinstall_tests=false -Dglade_catalog=false"
		;;
	mousepad)
		# GtkSourceView 4 explicitly rather than by detection: the
		# fallback is version 3, which is not built here, and `auto`
		# would silently take it if the 4 lookup ever failed.
		#
		# Off: polkit (a privileged helper reached over a system bus,
		# for editing root-owned files), gspell (a second spell-checking
		# stack beside the Enchant one already built, and one Mousepad
		# only uses through a plugin), the shortcuts editor (it needs
		# libxfce4ui, i.e. the rest of the Xfce desktop) and the test
		# plugin, which is for Mousepad's own developers.
		#
		# keyfile-settings is ON, and it is what makes the program
		# remember anything.  GSettings normally writes through dconf,
		# which is a daemon reached over a session bus -- neither is
		# ported -- and with no dconf GLib falls back to the memory
		# backend: every setting works for the length of one run and is
		# gone at the next start, with one warning on stderr that
		# nobody running under X ever sees.  This option is upstream's
		# answer for exactly that situation: the settings go to
		# ~/.config/Mousepad/settings.conf through GLib's keyfile
		# backend instead.
		echo "-Dgtksourceview4=enabled -Dpolkit=disabled \
		      -Dgspell-plugin=disabled -Dshortcuts-plugin=disabled \
		      -Dtest-plugin=disabled -Dkeyfile-settings=true"
		;;
	dbus)
		# The session bus.
		#
		# On: the daemon itself, the command-line tools (dbus-send,
		# dbus-monitor, dbus-launch, dbus-uuidgen -- each of which is
		# how a bus problem is diagnosed from a shell), traditional
		# activation (starting a service from its .service file, which
		# is exactly how xfconfd is reached), and X11 autolaunch, so
		# dbus-launch can publish the bus address on the root window
		# for anything started later in the session.
		#
		# Off: the system bus's init integration and every access
		# control framework -- systemd units, launchd, SELinux,
		# AppArmor and libaudit have nothing to attach to here.  epoll
		# and inotify likewise: this kernel has neither, and dbus falls
		# back to poll() and to not watching its configuration for
		# changes, both of which are correct, just less efficient.
		# The documentation needs Doxygen and ducktype; the test suites
		# are for dbus's own developers.
		#
		# The session socket goes in /tmp, which is where the default
		# address `unix:tmpdir=/tmp' looks for it.
		echo "-Dmessage_bus=true -Dtools=true \
		      -Dtraditional_activation=true -Dx11_autolaunch=enabled \
		      -Dsystemd=disabled -Dlaunchd=disabled \
		      -Dselinux=disabled -Dapparmor=disabled \
		      -Dlibaudit=disabled -Depoll=disabled -Dinotify=disabled \
		      -Ddoxygen_docs=disabled -Dducktype_docs=disabled \
		      -Dqt_help=disabled -Dxml_docs=disabled \
		      -Dmodular_tests=disabled -Dintrusive_tests=false \
		      -Dinstalled_tests=false -Dstats=false \
		      -Dsession_socket_dir=/tmp \
		      -Drelocation=disabled"
		;;
	vte)
		# The terminal widget, for xfce4-terminal.
		#
		# GTK 3 only.  The same tree builds a GTK 4 widget by default
		# and there is no GTK 4 here; asking for it produces a
		# configure failure rather than a skipped target.
		#
		# On, and each one is a feature the terminal would visibly
		# lose: a11y is the accessible text interface, fribidi is
		# bidirectional text (already built for Pango), and terminfo
		# installs the xterm-256color description VTE sets TERM to --
		# without it every curses program inside the terminal starts by
		# failing to find its terminal type.
		#
		# Off: the GTK 4 widget; `app`, which is VTE's own demo
		# terminal and not something to ship beside a real one; gir and
		# vapi, which generate bindings for language runtimes this
		# system does not have; glade, a catalog describing the widget
		# to an interface designer; docs, needing gi-docgen; ICU, which
		# is only used to decode the legacy non-UTF-8 encodings and is
		# a very large dependency for that; and systemd, for scope
		# registration on a system with no service manager.
		#
		# gnutls is ON, and it is not optional in any useful sense.
		# VTE does not keep the scrollback in memory -- it writes it to
		# a file in /tmp and encrypts it on the way out, and GnuTLS is
		# the cipher.  Built without it, every line that scrolls off
		# the top of a terminal is left in cleartext in a temporary
		# file, and VTE says so by printing
		#
		#   WARNING: GnuTLS not enabled; data will be written to disk
		#   unencrypted!
		#
		# into the terminal at startup.  GnuTLS is already in this
		# sysroot for Claws Mail, so it costs nothing to link.
		echo "-Dgtk3=true -Dgtk4=false -Da11y=true -Dfribidi=true \
		      -Dterminfo=true -Dapp=false -Dgir=false -Dvapi=false \
		      -Dglade=false -Ddocs=false -Dicu=false \
		      -D_systemd=false -Dgnutls=true"
		;;
	hexchat)
		# The IRC client.  Everything that can be built here is on.
		#
		# TLS is OpenSSL, which the X.Org port already imports into this
		# sysroot, and it is what makes the client usable at all: the
		# networks it ships in its server list are TLS-only now.  The
		# checksum and fishlim plugins are C and need nothing else, so
		# they are built.
		#
		# Off, and each for a missing runtime rather than a choice:
		# the Lua, Perl and Python plugins are bindings to language
		# runtimes that are not ported, so there is nothing for them to
		# bind to; sysinfo reads the PCI ID database through pciutils,
		# which is a different library from the libpciaccess the X
		# server uses; libcanberra plays sound through an audio stack
		# this system does not have; and the D-Bus interface is
		# single-instance signalling and remote scripting, which needs
		# dbus-glib -- the old bindings, not GDBus.
		#
		# The exec, upd and winamp plugins are Windows-only and their
		# options exist so a Windows build can turn them on.
		echo "-Dgtk-frontend=true -Dtext-frontend=false \
		      -Dtheme-manager=false -Dtls=enabled -Dplugin=true \
		      -Ddbus=disabled -Dlibcanberra=disabled \
		      -Dwith-checksum=true -Dwith-fishlim=true \
		      -Dwith-lua=false -Dwith-perl=false -Dwith-python=false \
		      -Dwith-sysinfo=false -Dinstall-appdata=true"
		;;
	gtk)
		echo "-Dx11_backend=true -Dwayland_backend=false \
		      -Dbroadway_backend=false -Dprint_backends=file \
		      -Dintrospection=false -Dgtk_doc=false -Dman=true \
		      -Ddemos=false -Dexamples=false -Dtests=false \
		      -Dinstalled_tests=false -Dcolord=no \
		      -Dcloudproviders=false -Dprofiler=false -Dtracker3=false"
		;;

	# ---- the WebKit chain ----------------------------------------------
	libpsl)
		# IDNA through the ICU built at the head of this manifest --
		# the alternative runtime is libidn2, which is not ported.
		echo "-Druntime=libicu -Dtests=false -Ddocs=false"
		;;
	libsoup)
		# tls_check=false because the check RUNS a target program to
		# see whether GIO has a TLS backend; the backend is
		# glib-networking, built right after this, and the check
		# cannot run under cross-compilation anyway.
		echo "-Dtests=false -Ddocs=disabled -Dintrospection=disabled \
		      -Dvapi=disabled -Dsysprof=disabled -Dtls_check=false \
		      -Dbrotli=enabled -Dntlm=disabled -Dgssapi=disabled \
		      -Dautobahn=disabled -Dpkcs11_tests=disabled"
		;;
	glib-networking)
		# The GnuTLS backend and nothing else.  This is the TLS that
		# every GIO user -- WebKitGTK/libsoup (luakit, MiniBrowser),
		# anything speaking https through GLib -- runs on.  GnuTLS is
		# upstream's default and the backend libsoup is developed and
		# tested against; glib-networking's own meson_options.txt keeps
		# OpenSSL off and says so ("General-purpose Linux distros
		# should leave it disabled").  The port ran the OpenSSL backend
		# between 2026-08-27 and 2026-09-05 and is back on GnuTLS.
		# Exactly ONE backend may be installed: both modules register
		# the same GTlsBackend extension point at equal priority and
		# GIO would pick whichever it loaded first -- so a switch must
		# also delete the other module from the sysroot, because
		# `meson install' only adds, and stage.sh copies every .so it
		# finds in /usr/lib/gio/modules.  GnuTLS is already in the
		# manifest ahead of this (over GMP, nettle and libtasn1);
		# Claws Mail links it directly.  libproxy and the desktop
		# proxy portal are services this system does not run.
		echo "-Dgnutls=enabled -Dopenssl=disabled -Dlibproxy=disabled \
		      -Dgnome_proxy=disabled -Dinstalled_tests=false"
		;;
	gstreamer)
		# WebKit's media stack (ENABLE_VIDEO, ENABLE_WEB_AUDIO,
		# MEDIA_SOURCE, MEDIA_STREAM, MEDIA_RECORDER, WEB_CODECS) is
		# built on GStreamer, and is on in every distribution's WebKit.
		# The tools (gst-launch-1.0, gst-inspect-1.0) are kept: they
		# are how a pipeline is debugged on the target.  The PTP helper
		# is Rust in this release and a network-clock daemon besides.
		echo "-Dptp-helper=disabled -Dcheck=disabled \
		      -Dlibunwind=disabled -Dlibdw=disabled -Ddbghelp=disabled \
		      -Dbash-completion=disabled -Dexamples=disabled \
		      -Dtests=disabled -Dbenchmarks=disabled -Dtools=enabled \
		      -Dintrospection=disabled -Dnls=disabled -Ddoc=disabled"
		;;
	gst-plugins-base)
		# WebKit needs the app, pbutils, video, tag, gl, audio and fft
		# libraries from here.  GL on EGL (what WebKit hands it) with
		# the X11 window system.  No codec libraries are ported, so the
		# ogg/vorbis/theora/opus plugins are off by name rather than
		# left to auto-detection.
		echo "-Dgl=enabled -Dgl_api=opengl,gles2 -Dgl_platform=egl,glx \
		      -Dgl_winsys=x11,egl -Dgl-graphene=disabled \
		      -Dalsa=disabled -Dcdparanoia=disabled -Dlibvisual=disabled \
		      -Dogg=disabled -Dopus=disabled -Dtheora=disabled \
		      -Dtremor=disabled -Dvorbis=disabled -Diso-codes=disabled \
		      -Dorc=disabled -Dqt5=disabled -Dexamples=disabled \
		      -Dtests=disabled -Dtools=enabled -Dintrospection=disabled \
		      -Dnls=disabled -Ddoc=disabled"
		;;
	libmanette)
		# WebKit's ENABLE_GAMEPAD.  Devices come from evdev; gudev
		# (udev hotplug) does not exist here.
		echo "-Ddemos=false -Dbuild-tests=false -Dinstall-tests=false \
		      -Ddoc=false -Dintrospection=false -Dvapi=false \
		      -Dgudev=disabled"
		;;
	web-greeter)
		# LightDM's WebKit greeter (lightdm-webkit2-greeter).  Its themes
		# live under /usr/share/lightdm-webkit2-greeter/themes; the image
		# ships LikeOS's own there (stage.sh), not the two this tree
		# installs into the sysroot.
		echo "-Dwith-theme-dir=/usr/share/lightdm-webkit2-greeter/themes"
		;;
	libsecret)
		# WebKit's USE_LIBSECRET (persistent HTTP credential storage).
		echo "-Dmanpage=false -Dcrypto=libgcrypt -Dvapi=false \
		      -Dgtk_doc=false -Dintrospection=false \
		      -Dbash_completion=disabled"
		;;
	gst-plugins-good)
		# Every plugin whose dependencies are in the sysroot, as a
		# distribution ships it; WebKit asks for elements from all over
		# this set (scaletempo, for one).  The ones WebKit's video path
		# cannot do without are named so a missing dependency fails the
		# build instead of silently dropping them:
		#   isomp4    qtdemux -- MP4/MOV, what most sites serve
		#   matroska  matroskademux -- WebM, what YouTube serves
		#   autodetect  autoaudiosink, which picks likeosaudiosink (the
		#             audio service) first.  When the service is not
		#             running it falls back to a fakesink, so a video
		#             with a soundtrack plays silently instead of taking
		#             the web process down (WebKit's player
		#             RELEASE_ASSERTs that it got an audio sink).
		#   audiofx   scaletempo, which WebKit's player asks for.
		#   oss       osssink/osssrc on /dev/dsp (<sys/soundcard.h>), for
		#             gst-launch pipelines that want the device itself.
		echo "-Disomp4=enabled -Dmatroska=enabled -Dautodetect=enabled \
		      -Daudiofx=enabled -Doss=enabled -Dexamples=disabled -Dtests=disabled \
		      -Ddoc=disabled -Dnls=disabled -Dorc=disabled \
		      -Dqt5=disabled -Dqt6=disabled"
		;;
	# libva: the video acceleration interface.  The DRM back end is what
	# GStreamer and FFmpeg open (a render node, no display needed); the
	# X11 back end is what vainfo and the older driver's DRI2 output
	# path use.  Drivers are looked up in /usr/lib/dri next to Mesa's.
	libva)
		echo "-Dwith_x11=yes -Dwith_glx=no -Dwith_wayland=no \
		      -Dwith_win32=no -Ddriverdir=/usr/lib/dri \
		      -Denable_docs=false"
		;;
	gst-plugins-bad)
		# Every plugin whose dependencies are in the sysroot.  Named:
		#   videoparsers  h264parse, h265parse, vp9parse... -- WebKit's
		#             Media Source path (how YouTube plays) advertises
		#             H.264/H.265 only when a parser exists
		#   debugutils    fakevideosink, which WebKit's player asks for
		#   subenc        webvttenc, WebKit's subtitle handling
		#   va            the VA-API decoders (vah264dec, vah265dec,
		#             vavp8dec, vavp9dec, vaav1dec, vajpegdec) and the
		#             post-processor, on libva -- hardware decoding on
		#             Intel graphics.  The plugin's build only knows
		#             one Unix by name; patch 0001 lets it recognise
		#             this one.
		#   kms           kmssink, video straight to a display manager
		#             plane without X -- the test sink for the decoders
		echo "-Dvideoparsers=enabled -Ddebugutils=enabled \
		      -Dsubenc=enabled -Dva=enabled -Dkms=enabled \
		      -Dexamples=disabled -Dtests=disabled \
		      -Ddoc=disabled -Dnls=disabled -Dorc=disabled \
		      -Dintrospection=disabled"
		;;
	gst-libav)
		echo "-Ddoc=disabled -Dtests=disabled"
		;;
	*) echo "" ;;
	esac
}

# Per-package CMake options.
cmake_opts() {
	case "$1" in
	gmmlib)
		# Only the library: the test suite would have to run on the
		# target.
		echo "-DRUN_TEST_SUITE=OFF"
		;;
	intel-media-driver)
		# The shaders (kernels) the codecs run on the execution units,
		# including the ones under Intel's own licence, without which
		# most codecs are missing.  Off: the C for Media runtime, the
		# test suite (target-only), the driver's system configuration
		# file and the newer kernel interface (the driver here is i915).
		# Every GPU generation the kernel drives is built in -- Gen8/9,
		# Ice Lake, Tiger/Alder/Raptor Lake, DG1/DG2, Meteor/Arrow Lake,
		# Lunar Lake, Battlemage -- and named ON explicitly, so a build
		# directory configured earlier with them off is corrected too.
		# The driver directory is libva's, /usr/lib/dri, as for i965.
		echo "-DENABLE_KERNELS=ON -DENABLE_NONFREE_KERNELS=ON \
		      -DBUILD_CMRTLIB=OFF -DMEDIA_RUN_TEST_SUITE=OFF \
		      -DINSTALL_DRIVER_SYSCONF=OFF \
		      -DLIBVA_DRIVERS_PATH=/usr/lib/dri \
		      -DENABLE_XE_KMD=OFF \
		      -DGEN8=ON -DGEN9=ON -DGEN11=ON -DGEN12=ON -DMTL=ON -DARL=ON \
		      -DLNL=ON -DBMG=ON -DXE_LPG=ON -DXE2_HPG=ON \
		      -DXE_LPM_PLUS_SUPPORT=ON -DXE2_HPM_SUPPORT=ON \
		      -DXE2_LPM_SUPPORT=ON"
		;;
	libjpeg-turbo)
		# The version-8 API and soname: that is what everything here
		# links against (see packages.list).  The TurboJPEG wrapper is
		# a second, simpler API that nothing here uses, and the static
		# library has no consumer either.  SIMD stays on -- it is the
		# whole point of this library and the build host has the
		# assembler for it.
		echo "-DWITH_JPEG8=ON -DENABLE_STATIC=OFF -DENABLE_SHARED=ON \
		      -DWITH_TURBOJPEG=OFF -DWITH_SIMD=ON -DWITH_JAVA=OFF \
		      -DCMAKE_INSTALL_LIBDIR=/usr/lib"
		;;
	ctwm)
		# Off: the m4 preprocessor for config files (needs m4 on the
		# target), session management (no session manager here), and
		# rplay (a sound daemon that does not exist).  The XPM and
		# regex support stay on -- both libraries are built here.
		# Off: m4 (the config-file preprocessor would have to exist on
		# the TARGET), XSMP session management (no session manager
		# here), rplay (a network sound daemon), and libjpeg (not
		# ported -- it is only used for JPEG desktop backgrounds).
		#
		# On: XPM, which ctwm needs for icons and which is built here;
		# EWMH, so the window manager advertises itself the way modern
		# clients expect; and the libc regex, which is a real POSIX
		# implementation here rather than the bundled copy.
		#
		# ETCDIR is where ctwm looks for system.ctwmrc, and it defaults
		# to ${prefix}/etc -- /usr/etc, which is not a directory this
		# system has.  Missing that file is not an error to ctwm: it
		# falls back to a configuration COMPILED INTO the binary, so it
		# starts and works and silently ignores everything in ours.
		#
		# MANDIR is pinned for the same reason the font packages pin
		# their directories: left alone, ctwm does find_file(MANDIR man
		# ...), which searches the SYSROOT and returns an absolute path
		# into it -- and DESTDIR then prefixes that a second time, so
		# the page lands in $SYSROOT/$SYSROOT/usr/share/man.  Install
		# directories have to be given as target paths.
		echo "-DUSE_M4=OFF -DUSE_SESSION=OFF -DUSE_RPLAY=OFF \
		      -DUSE_JPEG=OFF -DUSE_XPM=ON -DUSE_EWMH=ON \
		      -DUSE_SREGEX=ON -DUSE_XRANDR=ON \
		      -DMANDIR=/usr/share/man \
		      -DETCDIR=/etc/X11/ctwm"
		;;
	fmt)
		# The C++ formatting library, for VTE.  Shared, because VTE is
		# not the only thing that will want it and a static libfmt
		# would be copied into every user of it.
		#
		# FMT_TEST builds a test suite that downloads and builds
		# googletest; FMT_DOC needs Doxygen and Python.  Neither
		# produces anything shipped.
		echo "-DBUILD_SHARED_LIBS=ON -DFMT_TEST=OFF -DFMT_DOC=OFF \
		      -DFMT_INSTALL=ON"
		;;
	brotli)
		echo "-DBUILD_SHARED_LIBS=ON -DBROTLI_DISABLE_TESTS=ON"
		;;
	woff2)
		# NO_CXX_FLAGS keeps woff2's hand-rolled -fno-exceptions set
		# from fighting the wrapper's; brotli is found through the
		# sysroot like everything else.
		echo "-DBUILD_SHARED_LIBS=ON -DWOFF2_BUILD_NO_CXX_FLAGS=ON"
		;;
	simdutf)
		# UTF-8 validation and transcoding, for VTE.
		#
		# The benchmarks pull in several comparison libraries and the
		# tools are development programs.  Neither is shipped, and the
		# benchmarks do not cross-compile: they RUN during the build to
		# choose an implementation.
		echo "-DBUILD_SHARED_LIBS=ON -DSIMDUTF_TESTS=OFF \
		      -DSIMDUTF_BENCHMARKS=OFF -DSIMDUTF_TOOLS=OFF \
		      -DSIMDUTF_CXX_STANDARD=17"
		;;
	*) echo "" ;;
	esac
}

# Some packages build a demo or test program we do not want and cannot switch
# off through configure.  Naming the subdirectories to build skips them without
# patching the package.
make_dirs() {
	case "$1" in
	# sxpm is a viewer demo; only the library is wanted, and its link drags
	# in host libraries through the toolkit.
	# include/ has the public header, src/ the library; only sxpm (the
	# viewer demo) is skipped.
	libXpm) echo "-C include -C src" ;;
	# libtasn1: the library, not the tools and not the tests.
	#
	# `SUBDIRS += fuzz tests' is unconditional -- there is no configure flag
	# for it -- and tests/ generates its fixtures by RUNNING asn1Parser,
	# which has just been cross-compiled.  It fails as "cannot execute:
	# required file not found", which names the program rather than the
	# reason: what is missing is this system's dynamic loader, on the build
	# host, where it was never going to be.
	#
	# lib/ alone is what GnuTLS links, and it installs libtasn1.pc with it.
	# src/ is the three command-line ASN.1 tools, which nothing here runs.
	libtasn1) echo "-C lib" ;;
	# gettext: libintl and nothing else.
	#
	# The tarball is four projects.  gettext-runtime holds libintl -- the
	# library every package above links for its translations, and the only
	# part of this that belongs on the target.  gettext-tools (msgfmt,
	# msgmerge, xgettext) are BUILD-host programs: they turn .po files into
	# .mo at build time, the build host already has them, and a copy
	# compiled for the target could not be run by the thing that needs it.
	# libtextstyle exists only to make those tools' output colourful.
	gettext) echo "-C gettext-runtime" ;;
	# libxklavier: the library.  doc/ is the API manual (gtk-doc)
	# and tests/ a program for the library's own developers; the .pc file
	# is generated at the top level and installed by post_install().
	libxklavier) echo "-C libxklavier" ;;
	# LightDM: the daemon and its helper (src), the greeter library
	# (liblightdm-gobject) and what both are built from (common), the
	# D-Bus policy and the default configuration (data) and the
	# translations (po).  Not the Qt library, the tests, the API manual
	# (doc) nor the user guide (help), whose build wants yelp's
	# tools.
	lightdm) echo "-C common -C liblightdm-gobject -C data -C po -C src" ;;
	*) echo "" ;;
	esac
}

# Build and install, either the whole tree or just the named subdirectories.
# Anything that has to exist in the sysroot BEFORE a package installs into it.
#
# The counterpart of post_install(), and needed for the same kind of reason: a
# package's own install rules can assume a directory that only exists because
# something was installed there, and with a feature switched off nothing is.
pre_install() {
	case "$1" in
	enchant)
		# providers/Makefile ends its install with
		# `cd $(pkglibdir) && rm -f *.a', tidying away static copies of
		# the spell-checking backends.  Creating the directory first
		# keeps that cd from failing after the library itself has been
		# installed correctly -- it used to fail outright, when no
		# backend was built and nothing ever created the directory.
		#
		# It is also where Enchant looks for provider modules at run
		# time, so it has to exist either way.
		mkdir -p "$SYSROOT/usr/lib/enchant-2" || return 1
		;;
	esac
	return 0
}

build_subdirs() {
	dirs=$(make_dirs "$1" | sed 's/-C //g')
	pre_install "$1" || return 1
	if [ -z "$dirs" ]; then
		make -j"$(nproc)" && make install DESTDIR="$SYSROOT"
		return $?
	fi
	for d in $dirs; do
		make -C "$d" -j"$(nproc)" || return 1
		make -C "$d" install DESTDIR="$SYSROOT" || return 1
	done
	return 0
}

# Anything a restricted build (see make_dirs) would otherwise leave behind.
post_install() {
	case "$1" in
	libva-utils)
		# vainfo publishes no manual page of its own; the port carries
		# one (ports/xorg/gtk3/man/vainfo.1), installed into the
		# sysroot's man1 so the repository's gtk3-manpages target
		# renders it like the pages that came from a source tree.
		if [ -f "$port/man/vainfo.1" ]; then
			mkdir -p "$SYSROOT/usr/share/man/man1" || return 1
			cp -f "$port/man/vainfo.1" "$SYSROOT/usr/share/man/man1/" || return 1
		fi
		;;
	mesa)
		# Mesa's libEGL/libGL are real now.  The marker tells
		# import-egl-headers.sh to stop installing the stub libEGL the
		# port carried while there was no GL at all -- reinstalling the
		# stub over Mesa would put every GL program back on the
		# "Couldn't open libEGL" path the stub existed to silence.
		touch "$SYSROOT/usr/lib/.mesa-egl" || return 1
		;;
	glib-networking)
		# Only ONE GIO TLS module may end up on the image.  Both
		# backends register the GTlsBackend extension point at the same
		# priority, so with two present GIO picks whichever it loaded
		# first -- and stage.sh copies every .so out of this directory.
		# `meson install' only ever adds files, so the module left over
		# from the other backend has to go explicitly; without this,
		# flipping -Dgnutls/-Dopenssl leaves the old one behind and the
		# backend actually used is decided by readdir order.  Deleting
		# the one we did not build keeps the choice in meson_opts().
		if [ -d "$SYSROOT/usr/lib/gio/modules" ]; then
			case "$(meson_opts glib-networking)" in
			*-Dgnutls=enabled*) other=libgioopenssl.so ;;
			*-Dopenssl=enabled*) other=libgiognutls.so ;;
			*) other= ;;
			esac
			if [ -n "$other" ]; then
				rm -f "$SYSROOT/usr/lib/gio/modules/$other" \
				      "$SYSROOT/usr/lib/gio/modules/${other%.so}.la"
			fi
		fi
		;;
	atk | at-spi2-core)
		# One ATK in the sysroot.  ATK's library file carries its
		# version in the name (libatk-1.0.so.0.<age>.<n>), so an ATK of
		# another release -- the standalone atk 2.38 this replaced --
		# stays behind beside the new one, and stage.sh copies every
		# *.so.* it finds.  Whatever libatk-1.0.so.0 no longer points
		# at goes, and so do the standalone release's translations
		# (atk10.mo), which nothing reads any more.
		cur=$(readlink "$SYSROOT/usr/lib/libatk-1.0.so.0") || return 1
		for f in "$SYSROOT"/usr/lib/libatk-1.0.so.0.*; do
			[ -e "$f" ] || continue
			[ "$(basename "$f")" = "$cur" ] || rm -f "$f"
		done
		rm -f "$SYSROOT"/usr/share/locale/*/LC_MESSAGES/atk10.mo
		;;
	libxklavier)
		# The .pc file is generated at the top level, as for libXpm
		# below: liblightdm-gobject finds the library through it.
		make install-pkgconfigDATA DESTDIR="$SYSROOT" || return 1
		;;
	libXpm)
		# The .pc file is generated at the top level, so building only
		# src/ installs the library but not the description of it — and
		# the next package's configure then cannot find xpm.
		make install-pkgconfigDATA DESTDIR="$SYSROOT" || return 1
		;;
	mousepad)
		# Mousepad publishes no manual page at all -- upstream documents
		# the program through its Help menu -- so the port carries one,
		# written from the program's own option table.  Installed into
		# the sysroot's man1 here so that the repository's gtk3-manpages
		# target renders it exactly like the pages that did come from a
		# source tree, rather than needing a case of its own.
		if [ -f "$here/gtk3/man/mousepad.1" ]; then
			mkdir -p "$SYSROOT/usr/share/man/man1" || return 1
			cp -f "$here/gtk3/man/mousepad.1" \
				"$SYSROOT/usr/share/man/man1/mousepad.1" || return 1
		fi
		;;
	esac
	return 0
}

# Which build system a package uses is DETECTED, not listed.  Upstream moves
# packages from autotools to meson between releases, so a hand-kept list goes
# stale silently — and the failure it produces ("./configure: not found") does
# not obviously say why.
# Header directories whose unchanged files keep their old modification time
# across a reinstall of the package, so a rebuild of a library low in the
# stack does not make everything above it recompile.  GLib is the case that
# matters: every GTK program and WebKit include it, and a GLib rebuild that
# only changes the library (a new file-monitor backend, say) would otherwise
# stamp all its headers -- including the generated glibconfig.h, rewritten
# with identical contents on every build -- as new.  GTK is the same one
# level up: a patch to its widgets must not recompile WebKit.
#
# Paths are relative to the sysroot.  Empty for every other package.
kept_header_dirs() {
	case "$1" in
	glib) echo "usr/include/glib-2.0 usr/include/gio-unix-2.0 usr/lib/glib-2.0/include" ;;
	gtk) echo "usr/include/gtk-3.0 usr/include/gail-3.0" ;;
	esac
}

# Before the install: note size, checksum and modification time of every
# file under the package's kept header directories.
snapshot_header_mtimes() {
	local name="$1" snap="$2" d
	: >"$snap"
	for d in $(kept_header_dirs "$name"); do
		[ -d "$SYSROOT/$d" ] || continue
		find "$SYSROOT/$d" -type f -exec sh -c \
			'for f; do printf "%s %s %s\n" "$(stat -c %.9Y "$f")" "$(sha256sum <"$f" | cut -d" " -f1)" "$f"; done' \
			sh {} + >>"$snap"
	done
}

# After the install: a file whose contents are what they were gets its old
# modification time back.  Changed and new files keep the install's.
restore_header_mtimes() {
	local snap="$1" mtime sum f
	[ -s "$snap" ] || return 0
	while read -r mtime sum f; do
		[ -f "$f" ] || continue
		[ "$(sha256sum <"$f" | cut -d" " -f1)" = "$sum" ] || continue
		touch -m -d "@$mtime" "$f"
	done <"$snap"
}

is_meson() {
	[ -f "$2/meson.build" ] && [ ! -f "$2/configure" ] && [ ! -f "$2/autogen.sh" ]
}

# ...with one exception, by name: a package that ships BOTH and whose meson
# build is the one upstream maintains.  is_meson() answers "autotools" for all
# of these, because a generated `configure` is present and it cannot know that
# the autotools side is the deprecated one.  GTK's in particular is a stub that
# no longer builds several of its own subdirectories.
prefers_meson() {
	case "$1" in
	gtk | harfbuzz | fribidi | libva) return 0 ;;
	esac
	return 1
}

is_cmake() {
	[ -f "$2/CMakeLists.txt" ] && [ ! -f "$2/meson.build" ] &&
		[ ! -f "$2/configure" ] && [ ! -f "$2/autogen.sh" ]
}

# How many compilers a cmake package may run at once.  The default is one
# per processor; a package whose translation units are large enough that
# several of them together would exhaust the host's memory gets fewer.
cmake_jobs() {
	case "$1" in
	gmmlib) echo 2 ;;
	intel-media-driver) echo 2 ;;
	*) nproc ;;
	esac
}

# Packages whose build produces programs that packages ABOVE them have to RUN.
#
# A cross-built generator is a target binary and cannot execute here.  GLib is
# the only such package left -- glib-compile-resources, glib-genmarshal,
# glib-mkenums, glib-compile-schemas and gdbus-codegen generate source for
# nearly everything above it, and GTK's build alone invokes the first of those
# hundreds of times.
#
# So GLib is built TWICE from one tree: natively into $HOSTTOOLS for the
# generators, then cross for the library.  Both from the same tarball, which is
# what keeps the generator and the library in step -- the build host's own GLib
# is a different version, and on this machine is not installed at all.
#
# One manifest line and one stamp: the two builds are two halves of porting
# GLib, not two packages, and nothing else can use half of it.
# Can this machine build Mesa's OpenCL-C compiler (mesa_clc) and the SPIR-V
# binding generator (vtn_bindgen2)?  The Intel driver (iris) compiles its
# own helper kernels at build time with them, and they need the build
# host's clang libraries, libclc and the SPIR-V tools.  `make deps'
# installs those; without them the port still builds, minus iris, and says
# so loudly.  LIKEOS_MESA_IRIS=1 turns the shortfall into an error,
# LIKEOS_MESA_IRIS=0 leaves iris out even when the tools are there.
# The host's llvm-config: the unversioned name, or the newest versioned
# one (a distribution that installs llvm-NN-dev alone ships only
# llvm-config-NN; meson looks for both, this check has to as well).
host_llvm_config() {
	if command -v llvm-config >/dev/null 2>&1; then
		command -v llvm-config
		return 0
	fi
	for v in 21 20 19 18 17 16 15; do
		if command -v "llvm-config-$v" >/dev/null 2>&1; then
			command -v "llvm-config-$v"
			return 0
		fi
	done
	return 1
}

mesa_iris_wanted() {
	[ "${LIKEOS_MESA_IRIS:-auto}" = 0 ] && return 1
	# Present is not enough: Mesa's CLC needs LLVM >= 15 and an
	# LLVMSPIRVLib of the same major version, and meson stops the whole
	# Mesa build when they are not -- so an old pair (Ubuntu 22.04's
	# unversioned llvm-dev 14 + libllvmspirvlib-dev 13) has to count as
	# "not there", not as "there".  meson takes the first llvm-config
	# in this order that satisfies >= 15, so that one is what to compare.
	spirv_major=$(pkg-config --modversion LLVMSPIRVLib 2>/dev/null | cut -d. -f1)
	llvm_ok=0
	for c in llvm-config llvm-config-21 llvm-config-20 llvm-config-19 \
		llvm-config-18 llvm-config-17 llvm-config-16 llvm-config-15; do
		command -v "$c" >/dev/null 2>&1 || continue
		m=$("$c" --version 2>/dev/null | cut -d. -f1)
		[ -n "$m" ] && [ "$m" -ge 15 ] || continue
		# The first one >= 15 is meson's pick; it alone has to match.
		[ "$m" = "$spirv_major" ] && llvm_ok=1
		break
	done
	# SPIRV-Tools is not checked here: an old or missing one is built by
	# host_spirv_tools_for_mesa() below, right before it is needed.
	if [ "$llvm_ok" = 1 ] &&
	   { pkg-config --exists libclc 2>/dev/null || [ -d /usr/lib/clc ]; }; then
		return 0
	fi
	if [ "${LIKEOS_MESA_IRIS:-auto}" = 1 ]; then
		echo "mesa: LIKEOS_MESA_IRIS=1 but the host lacks clang/libclc/SPIRV-Tools/LLVMSPIRVLib (run: make deps)" >&2
		exit 1
	fi
	echo "mesa: NOTE: the Intel driver (iris) is LEFT OUT -- the host lacks LLVM >= 15 with a matching LLVMSPIRVLib, clang or libclc; run 'make deps' and rebuild mesa (ports/xorg/gtk3/build.sh -f mesa)" >&2
	return 1
}

# SPIRV-Tools for the native half of Mesa, built here ONLY when the build
# host's is too old.
#
# Mesa's CLC (mesa_clc, vtn_bindgen2 -- what the Intel driver's build runs)
# asks for SPIRV-Tools >= 2024.1, and meson stops the whole Mesa build when
# the host's is older.  Ubuntu 24.04's is new enough and this does nothing
# there.  Ubuntu 22.04 has 2022.1 and nothing newer, so on such a host the
# library is built from source, for THIS machine, into $HOSTTOOLS -- the same
# place GLib's code generators go and for the same reason: it is a build tool
# of the port, never a candidate for the image.
#
# Static and position-independent: mesa_clc links it in and runs straight out
# of $HOSTTOOLS/bin during the cross build, so there is no shared library to
# go looking for at run time.
#
# The tarballs sit beside the manifest like every other source here (so this
# needs no network), and are checked against the hashes below either way.
# SPIRV-Headers is only what SPIRV-Tools compiles against; it is not
# installed.  Both are Khronos' vulkan-sdk-1.4.309.0 tag, a matched pair --
# SPIRV-Tools v2025.1.
#
# Prints the pkg-config directory to put in front for the native meson run,
# or nothing when the host's own SPIRV-Tools will do.
SPIRV_SDK=1.4.309.0
SPIRV_HEADERS_SHA256=a96f8b4f2dfb18f7432e5c523e220ab0075372a9509e0c25fbff21c76af0de7c
SPIRV_TOOLS_SHA256=6b8577054c575573ead3ad71cb6a2c0b3397b64c746cc3c99e48cc5e324c1b55
SPIRV_TOOLS_MIN=2024.1

spirv_new_enough() {
	[ -n "$1" ] &&
		[ "$(printf '%s\n%s\n' "$SPIRV_TOOLS_MIN" "$1" | sort -V | head -1)" = "$SPIRV_TOOLS_MIN" ]
}

host_spirv_tools_for_mesa() {
	# The host's own, when it is new enough: nothing to do.
	if spirv_new_enough "$(pkg-config --modversion SPIRV-Tools 2>/dev/null)"; then
		echo "mesa: host SPIRV-Tools $(pkg-config --modversion SPIRV-Tools) is new enough" >&2
		return 0
	fi
	# Built by an earlier run: reuse it.
	pcdir="$HOSTTOOLS/lib/pkgconfig"
	if spirv_new_enough "$(PKG_CONFIG_PATH="$pcdir" pkg-config --modversion SPIRV-Tools 2>/dev/null)"; then
		echo "$pcdir"
		return 0
	fi

	echo "mesa: host SPIRV-Tools is $(pkg-config --modversion SPIRV-Tools 2>/dev/null || echo absent)," \
		"Mesa needs >= $SPIRV_TOOLS_MIN -- building $SPIRV_SDK into $HOSTTOOLS" >&2
	src="$HOSTTOOLS/src"
	mkdir -p "$src" || return 1
	for pkg in headers tools; do
		tb="$port/spirv-$pkg-$SPIRV_SDK.tar.gz"
		case $pkg in
		headers) repo=SPIRV-Headers sum=$SPIRV_HEADERS_SHA256 ;;
		tools) repo=SPIRV-Tools sum=$SPIRV_TOOLS_SHA256 ;;
		esac
		if [ ! -f "$tb" ]; then
			curl -fL --retry 3 -o "$tb.part" \
				"https://github.com/KhronosGroup/$repo/archive/refs/tags/vulkan-sdk-$SPIRV_SDK.tar.gz" &&
				mv "$tb.part" "$tb" || { rm -f "$tb.part"; return 1; }
		fi
		echo "$sum  $tb" | sha256sum -c --quiet - || {
			echo "mesa: checksum mismatch on $tb" >&2
			return 1
		}
		rm -rf "$src/$repo-vulkan-sdk-$SPIRV_SDK"
		tar xzf "$tb" -C "$src" || return 1
	done

	hdrs="$src/SPIRV-Headers-vulkan-sdk-$SPIRV_SDK"
	tsrc="$src/SPIRV-Tools-vulkan-sdk-$SPIRV_SDK"
	cmake -S "$tsrc" -B "$tsrc/build" -G Ninja \
		-DCMAKE_BUILD_TYPE=Release \
		-DCMAKE_INSTALL_PREFIX="$HOSTTOOLS" \
		-DCMAKE_INSTALL_LIBDIR=lib \
		-DCMAKE_POSITION_INDEPENDENT_CODE=ON \
		-DBUILD_SHARED_LIBS=OFF \
		-DSPIRV-Headers_SOURCE_DIR="$hdrs" \
		-DSPIRV_SKIP_TESTS=ON -DSPIRV_SKIP_EXECUTABLES=ON \
		-DSPIRV_WERROR=OFF >&2 &&
		ninja -C "$tsrc/build" >&2 &&
		ninja -C "$tsrc/build" install >&2 || return 1

	spirv_new_enough "$(PKG_CONFIG_PATH="$pcdir" pkg-config --modversion SPIRV-Tools 2>/dev/null)" || {
		echo "mesa: SPIRV-Tools built but $pcdir does not report >= $SPIRV_TOOLS_MIN" >&2
		return 1
	}
	echo "$pcdir"
}

needs_host_build() {
	case "$1" in
	glib) return 0 ;;
	mesa) mesa_iris_wanted; return $? ;;
	esac
	return 1
}

# Packages that build nothing at all: a tarball of finished files, where
# "installing" means copying the ones that are wanted into the sysroot.
#
# By name, because there is nothing to detect: an absent configure script means
# a data package here and a git export needing autoreconf three lines below.
is_dataonly() {
	case "$1" in
	dejavu-fonts-ttf) return 0 ;;
	liberation-fonts-ttf) return 0 ;;
	NotoSans) return 0 ;;
	# The per-script Noto families and the CJK collections (see
	# gtk3/packages.list): font files only, like Noto Sans.
	Noto*) return 0 ;;
	Selawik) return 0 ;;
	hunspell-en_US) return 0 ;;
	shared-mime-info) return 0 ;;
	tzdata) return 0 ;;
	esac
	return 1
}

# Packages built for the BUILD machine, into $HOSTTOOLS rather than the
# sysroot: tools the packages ABOVE them run during their own build.
#
# What comes out must never be a candidate for the image -- it
# is compiled for this machine -- so the prefix is $HOSTTOOLS and the cross
# wrappers are not used at all.
is_hosttool() {
	case "$1" in
	intltool) return 0 ;;
	esac
	return 1
}

# What such a package contributes.  Run with the source tree as the working
# directory; $SYSROOT is where it goes.
install_data() {
	case "$1" in
	dejavu-fonts-ttf)
		# Twelve faces of the twenty-two shipped: the regular, bold,
		# oblique and bold-oblique of each of the three families a user
		# interface asks for by generic name -- sans-serif, monospace
		# and serif.
		#
		# The rest are left out deliberately.  Condensed and ExtraLight
		# are design variants nothing here selects, and MathTeXGyre is
		# for typesetting mathematics; carrying all of them would put
		# 9.8MB on the image to make 4MB of difference to what can be
		# displayed.
		mkdir -p "$SYSROOT/usr/share/fonts/truetype/dejavu" || return 1
		for face in DejaVuSans DejaVuSansMono DejaVuSerif; do
			for style in "" -Bold -Oblique -BoldOblique; do
				f="ttf/$face$style.ttf"
				[ -f "$f" ] || continue
				cp -f "$f" \
					"$SYSROOT/usr/share/fonts/truetype/dejavu/" ||
					return 1
			done
		done
		;;
	liberation-fonts-ttf)
		# All twelve faces: the regular, bold, italic and bold-italic of
		# Sans, Serif and Mono.  Unlike DejaVu there is nothing here to
		# leave out -- each one is the metric substitute for a face the
		# web asks for by name (Arial, Times New Roman, Courier New),
		# and a missing italic is a page that falls back to a synthetic
		# slant with different widths, which is the problem this font
		# was added to solve.
		mkdir -p "$SYSROOT/usr/share/fonts/truetype/liberation" || return 1
		for f in *.ttf; do
			[ -f "$f" ] || continue
			cp -f "$f" \
				"$SYSROOT/usr/share/fonts/truetype/liberation/" ||
				return 1
		done
		;;
	NotoSans)
		# Four faces of the several hundred in the archive: regular,
		# bold, italic and bold-italic at normal width.  The condensed
		# and semi-condensed widths and the nine weights are variable-
		# font source material that no CSS here selects, and the OTF
		# copies duplicate the TTFs.
		#
		# HINTED, because everything else on this image is: the display
		# is a virtual framebuffer at 96dpi where unhinted small text
		# smears.  The nested NotoSans/ level is the zip's own layout.
		mkdir -p "$SYSROOT/usr/share/fonts/truetype/noto" || return 1
		for face in Regular Bold Italic BoldItalic; do
			f="NotoSans/hinted/ttf/NotoSans-$face.ttf"
			[ -f "$f" ] || continue
			cp -f "$f" \
				"$SYSROOT/usr/share/fonts/truetype/noto/" ||
				return 1
		done
		# The licence travels with the faces, as the OFL asks.  Named
		# after the family because every Noto family in this directory
		# brings its own copy, each with its own copyright line.
		if [ -f OFL.txt ]; then
			cp -f OFL.txt \
				"$SYSROOT/usr/share/fonts/truetype/noto/NotoSans-OFL.txt" ||
				return 1
		fi
		;;
	NotoSansCJK)
		# Two of the seven weights: Regular and Bold.  Each file is an
		# OpenType collection holding every regional form of the design
		# (SC, TC, HK, JP, KR and the monospaced cuts), which fontconfig
		# lists as separate families -- one file, ten faces.  The other
		# weights are 18 MB apiece and nothing here selects them; a bold
		# request finds the Bold, anything lighter or heavier lands on
		# the nearer of the two.
		#
		# Their own directory, apart from noto/: they are four fifths
		# of the bytes of all the Noto faces together, and keeping them
		# separate makes that obvious to anyone wondering where the
		# image's size went.
		mkdir -p "$SYSROOT/usr/share/fonts/truetype/noto-cjk" || return 1
		for face in Regular Bold; do
			f="NotoSansCJK-$face.ttc"
			[ -f "$f" ] || {
				echo "install_data: $f missing" >&2
				return 1
			}
			cp -f "$f" \
				"$SYSROOT/usr/share/fonts/truetype/noto-cjk/" ||
				return 1
		done
		cp -f LICENSE \
			"$SYSROOT/usr/share/fonts/truetype/noto-cjk/LICENSE.txt" ||
			return 1
		;;
	Noto*)
		# One script's Noto family: the hinted Regular and Bold
		# TrueType faces, for the reason given for Noto Sans above, and
		# none of the other weights, widths, variable masters or OTF
		# copies the archive carries.  Every one of these archives has
		# the same layout -- <family>/hinted/ttf/<family>-<style>.ttf
		# with the licence at the top -- so one rule serves them all.
		#
		# Bold is taken when there is one.  Some families are published
		# in a single weight (Mongolian, N'Ko, Tifinagh and others);
		# a bold request for those is emboldened from the Regular.  A
		# family with no Regular at all is a broken archive, not a
		# design decision, and fails the install.
		mkdir -p "$SYSROOT/usr/share/fonts/truetype/noto" || return 1
		f="$1/hinted/ttf/$1-Regular.ttf"
		[ -f "$f" ] || {
			echo "install_data: $f missing" >&2
			return 1
		}
		cp -f "$f" "$SYSROOT/usr/share/fonts/truetype/noto/" || return 1
		f="$1/hinted/ttf/$1-Bold.ttf"
		if [ -f "$f" ]; then
			cp -f "$f" "$SYSROOT/usr/share/fonts/truetype/noto/" ||
				return 1
		fi
		cp -f OFL.txt "$SYSROOT/usr/share/fonts/truetype/noto/$1-OFL.txt" ||
			return 1
		;;
	Selawik)
		# The five weights as TrueType: regular, bold, light, semibold
		# and semilight.  The archive's EOT, WOFF and SVG copies are web
		# formats of the same faces and are left out.
		mkdir -p "$SYSROOT/usr/share/fonts/truetype/selawik" || return 1
		for f in selawk.ttf selawkb.ttf selawkl.ttf selawksb.ttf \
			 selawksl.ttf; do
			cp -f "$f" "$SYSROOT/usr/share/fonts/truetype/selawik/" ||
				return 1
		done
		;;
	shared-mime-info)
		# The MIME database, which is data and stays data: nothing in
		# this package is compiled for the target.
		#
		# What ships is the XML source and the binary form the readers
		# actually use.  Two programs read it here, both through the
		# same code: GLib's g_content_type_guess(), which is how libfm
		# decides an icon, a description and a default application, and
		# GTK's own file chooser.  Neither has a built-in table --
		# without this database every file is application/octet-stream.
		#
		# The binary form is produced by update-mime-database, which
		# scans the XML and writes mime.cache, globs2, magic and the
		# rest beside it.  Run from the BUILD host: the output is
		# ordinary data with no architecture to it (the format fixes its
		# own byte order), and a copy compiled for the target could not
		# be run by the thing that needs it, exactly as with
		# glib-compile-schemas.
		#
		# The untranslated XML is used deliberately.  Upstream merges
		# 90-odd languages of <comment> into it with itstool; this image
		# has one locale, and the merge would add 6MB of comments no
		# code path can select.
		mkdir -p "$SYSROOT/usr/share/mime/packages" || return 1
		cp -f data/freedesktop.org.xml.in \
			"$SYSROOT/usr/share/mime/packages/freedesktop.org.xml" ||
			return 1

		if ! command -v update-mime-database >/dev/null 2>&1; then
			echo "install_data: no update-mime-database on the build host." >&2
			echo "  It writes the binary form every reader of this" >&2
			echo "  database uses; without it the XML alone does" >&2
			echo "  nothing.  Install it with:  make deps" >&2
			return 1
		fi
		# Exits non-zero on any malformed entry, which is what makes it
		# worth checking: a half-written cache reads as an empty one.
		update-mime-database "$SYSROOT/usr/share/mime" || return 1
		[ -s "$SYSROOT/usr/share/mime/mime.cache" ] || {
			echo "install_data: mime.cache was not produced" >&2
			return 1
		}
		;;
	tzdata)
		# The zone rules as compiled TZif files, one per zone name, in
		# /usr/share/zoneinfo -- where GLib looks the zone up.  Compiled
		# by zic on the BUILD host, for the same reason mime.cache is
		# made there: the output is architecture-free data.
		#
		# "fat" files, with every transition written out instead of
		# only the ones the rule string at the end cannot produce: a
		# reader that ignores that string still gets the right offsets
		# through 2037.  backward is the old names ("US/Eastern",
		# "Europe/Kiev") as links to the current ones.
		#
		# zic makes those links hard links; they are copied into
		# separate files here so that nothing between the sysroot and
		# the image has to preserve link counts (600 small files, under
		# a megabyte of data).
		if ! command -v zic >/dev/null 2>&1; then
			echo "install_data: no zic on the build host." >&2
			echo "  It compiles the time zone source into the files" >&2
			echo "  GLib reads.  It comes with the build host's C" >&2
			echo "  library utilities (libc-bin on Debian and Ubuntu)." >&2
			return 1
		fi
		rm -rf .zoneinfo "$SYSROOT/usr/share/zoneinfo" || return 1
		zic -b fat -d .zoneinfo africa antarctica asia australasia \
			europe northamerica southamerica etcetera backward ||
			return 1
		[ -s .zoneinfo/Europe/Berlin ] || {
			echo "install_data: zic produced no Europe/Berlin" >&2
			return 1
		}
		mkdir -p "$SYSROOT/usr/share" || return 1
		cp -r .zoneinfo "$SYSROOT/usr/share/zoneinfo" || return 1
		rm -rf .zoneinfo
		# The tables that name the zones, for anything that offers a
		# list to choose from.
		for f in zone.tab zone1970.tab iso3166.tab; do
			cp -f "$f" "$SYSROOT/usr/share/zoneinfo/" || return 1
		done
		;;
	hunspell-en_US)
		# /usr/share/hunspell is not a choice: Enchant's hunspell
		# provider builds its search list from g_get_system_data_dirs()
		# with the provider's own name appended, so it looks in
		# <datadir>/hunspell and nowhere else.  A dictionary installed
		# anywhere more imaginative is a dictionary hunspell never finds.
		#
		# The pair is what a dictionary IS: the .dic holds the words and
		# the .aff the affix rules that generate the rest of the forms
		# from them.  Either one alone is useless.
		mkdir -p "$SYSROOT/usr/share/hunspell" || return 1
		for f in en_US.aff en_US.dic; do
			[ -f "$f" ] || {
				echo "install_data: $f missing" >&2
				return 1
			}
			cp -f "$f" "$SYSROOT/usr/share/hunspell/" || return 1
		done

		# The matching rules that come with the fonts: the 57-* files
		# make DejaVu what the generic family names resolve to, which is
		# what a toolkit asking for "Sans" ends up with, and the 20-*
		# ones turn hinting off at the sizes where it hurts.
		#
		# Into conf.d rather than conf.avail: that split exists so a
		# package manager can enable a rule by symlinking it, and there
		# is no package manager here -- a rule in conf.avail alone would
		# simply never take effect.
		mkdir -p "$SYSROOT/etc/fonts/conf.d" || return 1
		for c in fontconfig/*.conf; do
			[ -f "$c" ] || continue
			cp -f "$c" "$SYSROOT/etc/fonts/conf.d/" || return 1
		done
		;;
	esac
	return 0
}

# Packages whose tree must NOT be distcleaned between builds, because their
# sources are generated and the generator is not installed here.
#
# Enchant is written in Vala.  Its tarball ships both the .vala originals and
# the .c files valac produced from them, exactly so that building it does not
# require valac -- and `make distclean' deletes the .c files, because upstream
# assumes anyone running it has the compiler to regenerate them.  The result is
# a tree that built once and cannot build again: "cc1: fatal error: ./pwl.c: No
# such file or directory", naming a file that was there an hour ago.
#
# (This also corrects an assumption in the port's plan, which had Enchant down
# as a C++ package needing the STL.  It is C++ only in the sense that valac
# emits C; nothing in it uses the standard C++ library.)
keeps_generated_sources() {
	case "$1" in
	enchant) return 0 ;;
	# The Intel VA-API driver ships its media kernels as assembled
	# include files; its distclean deletes them, and the assembler that
	# makes them is not here.
	intel-vaapi-driver) return 0 ;;
	esac
	return 1
}

# Packages with no configure at all: a hand-written Makefile per platform, built
# by naming the platform as a target.  There is nothing to detect from the tree
# (a Makefile is present in almost every package), so this is by name.
is_plainmake() {
	case "$1" in
	lz4) return 0 ;;
	esac
	return 1
}

# The make target a plain-Makefile package is built with, and the variables it
# needs on the command line.
#
# On the command line rather than in the environment: a make variable set that
# way overrides any assignment inside the Makefile, and is inherited by every
# sub-make.  Set in the environment instead, the package's own `CC = gcc' wins
# and the whole tree is built for the build host.
plainmake_args() {
	case "$1" in
	lz4)
		# Only the library: the default target also builds the lz4,
		# lz4c and unlz4 programs, and nothing here is a compression
		# tool -- VTE links liblz4 to compress its scrollback and that
		# is the whole of why this is in the tree.
		#
		# BUILD_STATIC=no because everything here links dynamically,
		# and a static archive doubles the build for nobody.
		#
		# PREFIX on the BUILD line as well as the install one, which is
		# not redundant: liblz4.pc is generated during the build, from
		# whatever PREFIX is set then.  Given only at install time, the
		# library lands in /usr/lib and its .pc says prefix=/usr/local
		# -- so every later package is told to look for the headers in
		# a directory that does not exist, and VTE stopped on exactly
		# that.
		echo "-C lib PREFIX=/usr CC=$here/toolchain/likeos-cc \
		      BUILD_STATIC=no"
		;;
	esac
}

# ...and the arguments its `make install' needs, beyond DESTDIR and PREFIX.
plainmake_install_args() {
	case "$1" in
	lz4) echo "-C lib BUILD_STATIC=no" ;;
	esac
}


# Packages that compile nothing and so need no cross toolchain: building them
# with the host compiler avoids a pointless cross-configure.
is_noarch() {
	case "$1" in
	util-macros | xorgproto | xtrans | xcb-proto)
		return 0
		;;
	esac
	return 1
}

# Turn absolute symlinks in the staging tree into equivalent relative ones.
#
# A package that installs a symlink to an absolute target is describing where
# the file will be ON THE TARGET, so inside the staging tree it dangles -- and
# a dangling symlink in a path component makes `mkdir -p` fail outright.  That
# is how xkeyboard-config's /usr/share/X11/xkb link broke xorg-server's install
# rather than its own, which is why this runs BEFORE each build as well as
# after: the package that leaves the link is never the one that trips over it.
#
# The relative form resolves correctly in both places, so nothing is lost: the
# link still points where it should once the tree is copied onto the image.
relativise_sysroot_symlinks() {
	find "$SYSROOT" -type l | while read -r link; do
		target=$(readlink "$link")
		case "$target" in
		/*) ;;
		*) continue ;;
		esac
		# Only links that point INSIDE the staging tree.  A link to a
		# file elsewhere on the build host is naming a real path on this
		# machine, and rewriting it relative to the sysroot root turns it
		# into a path that does not exist -- which is how the alias for
		# the system's curses came to dangle, and -lncurses then found
		# the build host's copy instead.
		case "$target" in
		"$SYSROOT"/*) continue ;;
		esac
		[ -e "$SYSROOT$target" ] || continue
		# How deep the link sits below the sysroot decides how many
		# levels to climb before following the target.
		reldir=${link#"$SYSROOT"/}
		reldir=$(dirname "$reldir")
		up=""
		IFS=/
		for _ in $reldir; do up="../$up"; done
		unset IFS
		ln -sfn "$up${target#/}" "$link"
	done
}

# The sysroot's headers, before and after a package installs.
#
# Every port's build tracks its dependencies by mtime.  A package that
# reinstalls its headers rewrites every one of them, changed or not, and
# every object in every tree above it that includes one is stale from then
# on: rebuilding libdrm for one option cost a two-hour WebKit rebuild for
# nothing.  So the headers are copied aside before a package builds, and
# afterwards every header whose bytes did not change gets its old mtime
# back.  A header that really changed keeps the new one, as it must.
headers_save() {
	rm -rf "$SYSROOT/.headers-before"
	[ -d "$SYSROOT/usr/include" ] || return 0
	cp -a "$SYSROOT/usr/include" "$SYSROOT/.headers-before" 2>/dev/null || true
}

headers_restore_mtimes() {
	[ -d "$SYSROOT/.headers-before" ] || return 0
	kept=0
	(cd "$SYSROOT/.headers-before" && find . -type f) | while read -r f; do
		old="$SYSROOT/.headers-before/$f"
		new="$SYSROOT/usr/include/$f"
		[ -f "$new" ] || continue
		[ "$new" -nt "$old" ] || continue
		if cmp -s "$old" "$new"; then
			touch -r "$old" "$new"
		fi
	done
	rm -rf "$SYSROOT/.headers-before"
}

build_one() {
	name=$1
	dir=$2
	log="$logs/$name.log"

	printf '%-22s ' "$name"
	relativise_sysroot_symlinks
	headers_save

	# meson install builds only what installation needs.  Running
	# `meson compile` first would also build the test programs, which
	# several packages link against host-only helpers — failing the build
	# over binaries that are never shipped.
	if [ "$name" = webkitgtk ]; then
		# The engine.  CMake with ninja, the port's cross toolchain
		# file, and both tool sources on PATH: the port's native GLib
		# tools (glib-compile-resources runs hundreds of times) and
		# the port's own ruby, which the JavaScriptCore generators are
		# written in.
		#
		# The option block reads long because WebKit defaults to a
		# desktop this is not.  The shape of the port:
		#   - the GTK3 API line (webkit2gtk-4.1), which is what both
		#     consumers (luakit, Claws fancy) link;
		#   - Skia rendering (USE_SKIA=ON): the engine's own renderer,
		#     with its GPU backend on the GL that Mesa's svga driver
		#     now provides through the kernel's display manager.  Where
		#     there is no GPU it falls back to its CPU backend and
		#     draws in software, so the same build is correct on both
		#     machines;
		#   - the GPU process, GBM and libdrm: rendered frames are
		#     handed between processes as buffer descriptors rather
		#     than copied through shared memory, which is what
		#     webkit://gpu calls the DMABuf renderer;
		#   - the JavaScriptCore JIT, all four tiers, with WebAssembly
		#     and the sampling profiler.  It needs an executable
		#     mapping, a real ucontext_t in the signal frame and
		#     XSAVE-preserved vector state across a context switch --
		#     all of which this kernel now has (see the WTF patches,
		#     which is where OS(LIKEOS) is declared);
		#   - system malloc: bmalloc's virtual-memory gymnastics
		#     (gigacage reservations in the terabytes) assume address
		#     space this kernel does not hand out;
		#   - every other feature option at the value Ubuntu's
		#     WebKitGTK 2.52.6 is built with (its debian/rules and the
		#     amd64 build log of 2.52.6-0ubuntu0.24.04.1): the
		#     GStreamer media stack (VIDEO, WEB_AUDIO, MEDIA_SOURCE,
		#     MEDIA_STREAM, MEDIA_RECORDER, WEB_CODECS, GSTREAMER_GL),
		#     GAMEPAD, WEBDRIVER, LCMS, LIBHYPHEN, LIBSECRET,
		#     SYSPROF_CAPTURE and MEMORY_SAMPLER on; AVIF, JPEGXL,
		#     SPEECH_SYNTHESIS and LIBBACKTRACE off.  Everything not
		#     named below is WebKit's own default, as it is there.
		#     Sysprof's capture library is the copy WebKit bundles
		#     rather than a system one;
		#   - what still differs from Ubuntu, each for a reason on
		#     this system: journald wants a logging daemon, bubblewrap
		#     a sandbox built on namespaces and seccomp, introspection
		#     a g-ir-scanner that RUNS the target library, Wayland a
		#     compositor -- none of which exists here; RESOURCE_USAGE's
		#     only implementation is OS(LINUX)-guarded; and system
		#     malloc stays, for the reason above.
		#
		# Accessibility (USE_ATSPI) is LEFT ON, upstream's setting, and
		# the "Could NOT find ATSPI" line in the configure output is
		# expected -- do not "fix" it by making USE_ATSPI conditional
		# on that find, which is where this port spent a build.  The
		# GTK port has no working accessibility-off configuration:
		# AXCoreObject declares m_wrapper only for Cocoa, Windows,
		# PlayStation/Haiku and ATSPI, while wrapper(), setWrapper()
		# and detachWrapper() are unguarded, so WebCore does not
		# compile without one of them -- and a dozen AXObjectCache
		# platform hooks live only in the atspi sources.
		#
		# Leaving it on costs nothing, because nothing in the build
		# actually consumes the library: ATSPI_LIBRARIES and
		# ATSPI_INCLUDE_DIRS are referenced only inside
		# Source/cmake/FindATSPI.cmake, and no source includes
		# <atspi/...>.  WebKit speaks the AT-SPI D-Bus protocol
		# directly over GDBus, from an interface description it
		# generates with gdbus-codegen (the port's host GLib tools
		# provide it, and PATH below finds them).
		#
		# At run time it is dormant: AccessibilityAtspi::connect()
		# returns immediately when the bus address is empty, which is
		# what it is with no accessibility bus on the session -- the
		# same state a conventional desktop is in when a11y is off.
		# MiniBrowser is kept: it is the reference client, and the
		# first thing to run when a page misbehaves in luakit.
		#
		# The last four options are all about fitting the build on a
		# machine rather than about the engine:
		#   -O2 rather than the Release default of -O3.  The peak
		#     memory of a WebCore unified compile is dominated by the
		#     optimiser, -O3 buys inlining decisions that matter to a
		#     JIT-less interpreter build very little, and it is what
		#     the distributions ship WebKit as.
		#   --no-keep-memory tells GNU ld to re-read input sections
		#     instead of holding every one in memory.  libWebKit.so
		#     is linked from something over half a gigabyte of
		#     objects; without it that link alone is the high-water
		#     mark of the entire build.
		#   the link job pool holds link steps to one at a time, so
		#     the linker never has to share the machine with another
		#     copy of itself.
		#
		# The job count comes from MEMORY, not from the core count.
		#
		# WebCore's unified sources are the largest translation units
		# in this whole tree -- each bundles eight .cpp files behind a
		# header graph reaching most of the engine -- and a compiler
		# on one of them peaks past two gigabytes.  A job count taken
		# from nproc ignores that entirely: eight compilers on a box
		# with eight gigabytes do not get a clean OOM kill, they get a
		# swap storm, and the machine stops answering long before the
		# kernel picks a victim.  This port lost a machine that way
		# twice.
		#
		# So the count is MemTotal divided by three gigabytes per job,
		# clamped to at least one and never above the core count --
		# two jobs on the 8-core/7.9 GB machine this was ported on,
		# which is what fits there alongside a desktop session.
		# LIKEOS_WEBKIT_JOBS overrides it when the arithmetic is known
		# to be wrong for a particular machine.
		#
		# A memory-capped cgroup is worth having either way, and is
		# the only thing that keeps a misjudged count from taking the
		# session down with it:
		#
		#   systemd-run --user --scope -p MemoryHigh=4000M \
		#       -p MemoryMax=5000M ./gtk3/build.sh webkitgtk
		#
		# Note what it does and does not do.  MemoryHigh throttles and
		# reclaims INSIDE the build, which protects the desktop -- but
		# only if the cap leaves the desktop room.  Set too close to
		# total memory it simply pins the cgroup at its limit while
		# the host swaps anyway, which is what 5500M did here.
		(
			cd "$dir" || exit 1
			PATH="$here/toolchain:$HOSTTOOLS/bin:$PATH"
			export PATH
			if ! command -v ruby >/dev/null 2>&1; then
				echo "webkitgtk: no ruby on the build host." >&2
				echo "  JavaScriptCore's generators are ruby;" >&2
				echo "  install it with:  make deps" >&2
				exit 1
			fi
			# unifdef, which the header generation runs ON THE BUILD
			# HOST.  The tree bundles its source but would compile it
			# with the cross compiler -- a binary this machine cannot
			# execute -- so the port compiles that same source
			# natively into .hosttools, where configure finds it
			# on PATH.
			if ! command -v unifdef >/dev/null 2>&1; then
				cc -O2 -std=gnu99 -D_XOPEN_SOURCE=700 \
					-o "$HOSTTOOLS/bin/unifdef" \
					Source/ThirdParty/unifdef/unifdef.c ||
					exit 1
			fi
			# MemTotal is in kB; 3 GB per job.  Clamped to at
			# least one, and never more than there are cores.
			memkb=$(awk '/^MemTotal:/{print $2}' /proc/meminfo)
			jobs=$((memkb / (3 * 1024 * 1024)))
			[ "$jobs" -lt 1 ] && jobs=1
			[ "$jobs" -gt "$(nproc)" ] && jobs=$(nproc)

			# ...and then half of it, on purpose.
			#
			# This is the one package whose build owns the machine
			# for hours, and the two limits above only bound what it
			# takes at once -- they say nothing about what is left
			# for whoever is using the machine meanwhile.  Half
			# leaves cores and, more to the point, memory headroom:
			# the 3 GB-per-job figure is an average, and WebKit has
			# translation units well above it, so a full set of jobs
			# hitting their peak together is what pushes a laptop
			# into swap (or into the OOM killer, which reads as a
			# mysterious "ninja: build stopped").
			#
			# Rounded UP, so a machine that was already down to one
			# job still gets one.
			#
			# LIKEOS_WEBKIT_JOBS is taken literally, after the
			# halving rather than before it: it is how to ask for an
			# exact number, in either direction --
			# LIKEOS_WEBKIT_JOBS=$(nproc) builds the old way.
			jobs=$(((jobs + 1) / 2))

			[ -n "${LIKEOS_WEBKIT_JOBS:-}" ] &&
				jobs=$LIKEOS_WEBKIT_JOBS
			echo "webkitgtk: $jobs compile job(s)" >&2

			# Configure only when there is nothing to continue.
			#
			# Every other package here is rebuilt from scratch on a
			# re-run, which costs seconds and buys certainty.  This
			# one is hours, and an interrupted build -- a hang, a
			# reboot, a Ctrl-C -- would otherwise start again at
			# object one.  ninja already decides what is stale from
			# the graph it wrote, so a build directory that carries
			# a finished configure is worth continuing.  `-f`
			# means "build this again from nothing" and so
			# reconfigures, which is also how a changed option
			# block above takes effect.
			[ "$force" = "1" ] && rm -rf .likeos-build
			if [ ! -f .likeos-build/build.ninja ]; then
			rm -rf .likeos-build
			LIKEOS_TOOLCHAIN="$here/toolchain" \
			cmake -S . -B .likeos-build -G Ninja \
				-DCMAKE_TOOLCHAIN_FILE="$here/toolchain/likeos-toolchain.cmake" \
				-DCMAKE_INSTALL_PREFIX=/usr \
				-DCMAKE_INSTALL_LIBDIR=lib \
				-DCMAKE_BUILD_TYPE=Release \
				-DPORT=GTK -DUSE_GTK4=OFF \
				-DENABLE_X11_TARGET=ON \
				-DENABLE_WAYLAND_TARGET=OFF \
				-DENABLE_QUARTZ_TARGET=OFF \
				-DUSE_SYSTEM_MALLOC=ON \
				-DENABLE_MINIBROWSER=ON \
				-DENABLE_WEBDRIVER=ON \
				-DENABLE_INTROSPECTION=OFF \
				-DENABLE_DOCUMENTATION=OFF \
				-DENABLE_JOURNALD_LOG=OFF \
				-DENABLE_BUBBLEWRAP_SANDBOX=OFF \
				-DENABLE_MEMORY_SAMPLER=ON \
				-DENABLE_SPEECH_SYNTHESIS=OFF \
				-DUSE_AVIF=OFF -DUSE_JPEGXL=OFF \
				-DUSE_LIBBACKTRACE=OFF \
				-DUSE_SYSPROF_CAPTURE=ON \
				-DUSE_SYSTEM_SYSPROF_CAPTURE=OFF \
				-DCMAKE_C_FLAGS_RELEASE="-O2 -DNDEBUG" \
				-DCMAKE_CXX_FLAGS_RELEASE="-O2 -DNDEBUG" \
				-DCMAKE_SHARED_LINKER_FLAGS="-Wl,--no-keep-memory" \
				-DCMAKE_JOB_POOLS="link=1" \
				-DCMAKE_JOB_POOL_LINK=link || exit 1
			fi

			cmake --build .likeos-build -j"$jobs" &&
			DESTDIR="$SYSROOT" cmake --install .likeos-build &&
			post_install "$name"
		) >"$log" 2>&1
	elif [ "$name" = intel-media-driver ]; then
		# The largest C++ build here after WebKit, and configured and
		# driven the same way: Ninja, a build directory that survives
		# between runs so an interrupted build continues where it
		# stopped (-f starts over), few compilers at once, one link at
		# a time.
		(
			cd "$dir" || exit 1
			[ "$force" = "1" ] && rm -rf .likeos-build
			if [ ! -f .likeos-build/build.ninja ]; then
				rm -rf .likeos-build
				LIKEOS_TOOLCHAIN="$here/toolchain" \
					PATH="$here/toolchain:$PATH" \
					cmake -S . -B .likeos-build -G Ninja \
					-DCMAKE_TOOLCHAIN_FILE="$here/toolchain/likeos-toolchain.cmake" \
					-DCMAKE_INSTALL_PREFIX=/usr \
					-DCMAKE_INSTALL_LIBDIR=lib \
					-DCMAKE_BUILD_TYPE=Release \
					-DCMAKE_JOB_POOLS="link=1" \
					-DCMAKE_JOB_POOL_LINK=link \
					$(cmake_opts "$name") || exit 1
			fi
			PATH="$here/toolchain:$PATH" \
				cmake --build .likeos-build -j"$(cmake_jobs "$name")" &&
				DESTDIR="$SYSROOT" cmake --install .likeos-build &&
				post_install "$name"
		) >"$log" 2>&1
	elif is_cmake "$name" "$dir"; then
		(
			cd "$dir" || exit 1
			rm -rf .likeos-build
			LIKEOS_TOOLCHAIN="$here/toolchain" \
				PATH="$here/toolchain:$PATH" \
				cmake -S . -B .likeos-build \
				-DCMAKE_TOOLCHAIN_FILE="$here/toolchain/likeos-toolchain.cmake" \
				-DCMAKE_INSTALL_PREFIX=/usr \
				-DCMAKE_BUILD_TYPE=Release \
				$(cmake_opts "$name") &&
				cmake --build .likeos-build -j"$(cmake_jobs "$name")" &&
				DESTDIR="$SYSROOT" cmake --install .likeos-build &&
				post_install "$name"
		) >"$log" 2>&1
	elif [ "$name" = gcc ]; then
		# Not GCC: only libstdc++-v3 out of its tree, which is an
		# autotools project of its own and configures standalone.
		#
		# The compiler stays the build host's.  What is needed here is
		# the LIBRARY built for this system -- against this libc, with
		# this libc's headers -- and the host g++ produces that
		# perfectly well through the wrappers.  Building a whole cross
		# GCC would produce a second compiler that generates the same
		# code as the one already installed.
		#
		# --enable-clocale=generic matters more than it looks.  The
		# glibc locale model wants the entire *_l family (strtod_l,
		# isalpha_l, per-category newlocale ...), which this libc does
		# not have; `generic' uses the C locale only and drops the
		# dependency.  The counterpart for the ctype table is a patch to
		# configure.host, since that choice has no configure flag.
		#
		# The host triple names this system in the VENDOR field --
		# x86_64-likeos-gnu -- for two reasons.  It differs from the
		# build triple, so configure treats this as a cross build and
		# never tries to run a test program; and libstdc++'s
		# crossconfig.m4 has no arm for an unknown system, so the OS
		# field has to be one it recognises.
		(
			cd "$dir" || exit 1
			rm -rf .likeos-build
			mkdir -p .likeos-build

			# The PREVIOUS libstdc++'s installed headers, out of
			# the way before this one is built against them.
			#
			# likeos-c++ puts $SYSROOT/usr/include/c++/<ver> on the
			# include path whenever it exists, which is right for
			# every other package and wrong for this one: the build
			# tree has its own copy of the same headers, and two
			# copies of a header that guards itself is one copy too
			# many.  libstdc++ ships compatibility wrappers -- its
			# fenv.h, complex.h and several more -- that exist only
			# to `#include_next` the C library's header of that
			# name.  Reached twice, the second one is silenced by
			# its own include guard, the #include_next never
			# happens, and the C header is never read at all.  That
			# is how a rebuild meant to pick up a newly added
			# <fenv.h> failed on the very names it was adding.
			#
			# Safe to delete: this build compiles against its own
			# source tree and the headers it generates (the comment
			# in likeos-c++ says as much), and `make install' below
			# puts a complete set back.
			rm -rf "$SYSROOT/usr/include/c++"

			cd .likeos-build || exit 1

			cfg="../libstdc++-v3/configure"
			args="--host=x86_64-likeos-gnu
			      --build=$(../config.guess)
			      --prefix=/usr
			      --disable-multilib --disable-nls
			      --disable-libstdcxx-pch
			      --enable-clocale=generic"

			# Configure runs TWICE, and the second run is not
			# belt-and-braces.
			#
			# The gthreads probe compiles a program that includes
			# gthr-default.h -- the threading layer, generated from
			# libgcc/gthr-posix.h by config.status at the END of a
			# configure run.  On a first run it does not exist yet,
			# the probe fails to compile, and libstdc++ concludes the
			# system has no threads: no std::mutex, no std::thread,
			# and tzdb.cc then fails to build because it uses them.
			#
			# In a full GCC build the top level supplies that header
			# from the libgcc build directory, which is configured
			# first.  Standalone there is nothing to supply it, so
			# the first run generates it and the second is told where
			# it is.  Both levels are needed: bits/ so the probe's
			# own #include "gthr.h" finds the generated one, and its
			# parent so that file's #include <bits/gthr-default.h>
			# resolves.
			CC="$here/toolchain/likeos-cc" \
			CXX="$here/toolchain/likeos-c++" \
			AR=ar RANLIB=ranlib \
				$cfg $args >/dev/null || exit 1

			g="$PWD/include/x86_64-likeos-gnu"
			[ -f "$g/bits/gthr-default.h" ] || {
				echo "no gthr-default.h after configure" >&2
				exit 1
			}
			CC="$here/toolchain/likeos-cc" \
			CXX="$here/toolchain/likeos-c++" \
			AR=ar RANLIB=ranlib \
			CXXFLAGS="-O2 -I$g/bits -I$g" \
				$cfg $args || exit 1

			grep -q '^#define _GLIBCXX_HAS_GTHREADS' config.h || {
				echo "gthreads still off; std::mutex would be missing" >&2
				exit 1
			}

			make -j"$(nproc)" &&
				make install DESTDIR="$SYSROOT" ||
				exit 1

			# libatomic, from the same tree and for the same reason
			# libstdc++ is here: it is the piece of the C++ runtime
			# that carries the 16-byte atomic operations
			# (__atomic_load_16 and friends).  GCC outlines those
			# into calls, WebKit's lock-free machinery does 128-bit
			# compare-and-swap throughout, and its configure stops
			# outright when neither the builtins nor -latomic can
			# satisfy them.  A standalone autotools project like
			# libstdc++-v3, and a far simpler one.
			cd "$dir" || exit 1
			rm -rf .likeos-atomic
			mkdir -p .likeos-atomic
			cd .likeos-atomic || exit 1
			CC="$here/toolchain/likeos-cc" \
				../libatomic/configure \
				--host=x86_64-likeos-gnu \
				--build="$(../config.guess)" \
				--prefix=/usr --disable-multilib \
				>/dev/null &&
				make -j"$(nproc)" &&
				make install DESTDIR="$SYSROOT" &&
				post_install "$name"
		) >"$log" 2>&1
	elif [ "$name" = sqlite-autoconf ]; then
		# SQLite's amalgamation moved from autoconf to autosetup, which
		# looks like a configure script and is not one: it REFUSES any
		# option it does not know (--cache-file was the first casualty),
		# so likeos-autogen.sh's arrangement cannot drive it.  What it
		# does share with autoconf is config.sub validation, under its
		# own name in autosetup/ -- replaced here exactly as the autogen
		# script replaces the autoconf copies.  The shared-object flags
		# need no help: autosetup's defaults are the ELF/GNU ones and
		# the platform switch only overrides them for systems this is
		# not.
		#
		# --soname=legacy is NOT optional here, whatever the name
		# suggests.  SQLite defaults to --soname=none on purpose
		# (autosetup/sqlite-config.tcl: "this project has no direct use
		# for soname"), and a shared library with no DT_SONAME poisons
		# everything that links it: with no soname to record, the
		# linker writes into DT_NEEDED whatever string it used to find
		# the file.  For anything located by absolute path -- which is
		# how CMake and meson pass libraries -- that is the BUILD HOST's
		# path, baked into a target binary:
		#
		#   libwebkit2gtk-4.1.so.0: NEEDED /home/.../xorg-sysroot/usr/lib/libsqlite3.so
		#
		# On the target that path does not exist, the library cannot be
		# loaded, and every symbol in it comes out undefined -- which is
		# how luakit came to start with a hundred lines of "undefined
		# symbol: webkit_*" and then jump to a null slot.  libsoup was
		# hit the same way.  Consumers found through -lsqlite3 instead
		# record the bare "libsqlite3.so", the unversioned development
		# symlink, which is not staged onto the image either.
		#
		# "legacy" is upstream's name for libsqlite3.so.0, the soname
		# every distribution ships and the one the sysroot's own
		# symlink already points at.
		(
			cd "$dir" || exit 1
			[ -f Makefile ] && make distclean >/dev/null 2>&1
			cp -f "$here/toolchain/config.sub" \
				autosetup/autosetup-config.sub
			cp -f "$here/toolchain/config.guess" \
				autosetup/autosetup-config.guess
			CC="$here/toolchain/likeos-cc" \
			CXX="$here/toolchain/likeos-c++" \
			./configure --host=x86_64-unknown-likeos \
				--build="$(gcc -dumpmachine)" \
				--prefix=/usr --libdir=/usr/lib \
				--soname=legacy \
				--disable-static-shell &&
			make -j"$(nproc)" &&
			make install DESTDIR="$SYSROOT" &&
			post_install "$name"
		) >"$log" 2>&1
	elif [ "$name" = ffmpeg ]; then
		# The video decoders behind gst-libav: H.264, H.265, VP8, VP9 --
		# and the audio decoders the sound system plays through audiod
		# (likeosaudiosink): AAC, MP3, Vorbis, Opus, FLAC, ALAC and the
		# plain PCM variants, with the parsers and the Ogg, MP3, FLAC,
		# WAV and ADTS demuxers a music file needs.  Sites like YouTube
		# only start a video when the browser also claims the
		# soundtrack's codec; WebKit's Media Source path claims each one
		# as soon as its decoder exists.
		# FFmpeg's configure is its own, not autoconf -- it refuses
		# --host and every other option it does not know -- so it gets
		# an arm of its own, the way sqlite's autosetup does.
		#
		# --disable-everything, then only what WebKit's video path
		# asks for, plus the ffmpeg and ffprobe programs with the
		# little a command line needs to play a file through them:
		# the MP4/Matroska/transport-stream demuxers, a handful of
		# muxers, the scaler and resampler the programs link, and the
		# filters that move frames between the processor and the
		# graphics device.  Decoding can go to the graphics device
		# through VA-API (the hwaccels), which is how hardware decode
		# is checked from a shell: ffmpeg -hwaccel vaapi -i x.mp4 -f
		# null -.  No network, no devices.  --target-os=none is
		# configure's generic POSIX target; the compiler it is given
		# is the port's own driver.  nasm (a build-host tool) assembles
		# the SIMD decoding loops, without which H.264 decodes several
		# times slower.  The two manual pages are written by the
		# build host's pod2man from the tree's own texinfo.
		(
			cd "$dir" || exit 1
			[ -f ffbuild/config.mak ] && make distclean >/dev/null 2>&1
			PATH="$HOSTTOOLS/bin:$PATH"
			export PATH
			./configure --prefix=/usr --libdir=/usr/lib \
				--shlibdir=/usr/lib --mandir=/usr/share/man \
				--enable-cross-compile --target-os=none --arch=x86_64 \
				--cc="$here/toolchain/likeos-cc" \
				--cxx="$here/toolchain/likeos-c++" \
				--ld="$here/toolchain/likeos-cc" \
				--pkg-config="$here/toolchain/likeos-pkg-config" \
				--enable-shared --disable-static --enable-pic \
				--enable-ffmpeg --enable-ffprobe --disable-ffplay \
				--enable-manpages --disable-htmlpages \
				--disable-podpages --disable-txtpages \
				--disable-network \
				--disable-autodetect --disable-everything \
				--disable-avdevice --enable-swscale \
				--enable-swresample --disable-postproc \
				--enable-vaapi --enable-libdrm \
				--enable-hwaccel=h264_vaapi,hevc_vaapi,vp8_vaapi,vp9_vaapi \
				--enable-decoder=h264,hevc,vp8,vp9,aac,rawvideo \
				--enable-decoder=mp3float,mp3,mp2float,vorbis,opus,flac,alac \
				--enable-decoder=pcm_s16le,pcm_s16be,pcm_s24le,pcm_s32le,pcm_f32le,pcm_u8,pcm_alaw,pcm_mulaw \
				--enable-parser=h264,hevc,vp8,vp9,aac \
				--enable-parser=mpegaudio,vorbis,opus,flac \
				--enable-encoder=rawvideo,wrapped_avframe,pcm_s16le \
				--enable-demuxer=mov,matroska,mpegts,rawvideo \
				--enable-demuxer=ogg,mp3,flac,wav,aac \
				--enable-muxer=null,rawvideo,mp4,matroska \
				--enable-protocol=file,pipe \
				--enable-filter=scale,format,hwupload,hwdownload,hwmap,null,anull,aformat,aresample,copy \
				--x86asmexe=nasm &&
				make -j"$(nproc)" &&
				make install DESTDIR="$SYSROOT" &&
				post_install "$name"
		) >"$log" 2>&1
	elif [ "$name" = icu ]; then
		# ICU builds twice from one tree, exactly like GLib: the cross
		# build packages its data library by RUNNING genrb/pkgdata, so
		# a native copy of the tools is built first and named with
		# --with-cross-build.  Its configure is autoconf but lives in
		# source/, and the platform makefile fragment is chosen from a
		# fixed list of host_os names -- an autoconf cache variable, so
		# the answer is supplied rather than the list patched: mh-linux
		# is upstream's fragment for a GNU toolchain producing ELF
		# shared objects, which is exactly what the wrapper drives.
		(
			cd "$dir" || exit 1
			if [ ! -x .likeos-host/bin/pkgdata ]; then
				rm -rf .likeos-host
				mkdir -p .likeos-host
				( cd .likeos-host &&
				  ../source/configure --prefix="$HOSTTOOLS" \
					--disable-samples --disable-tests \
					--enable-static --disable-shared \
					>/dev/null &&
				  make -j"$(nproc)" ) || exit 1
			fi

			# The tree's config.sub predates this system; the
			# toolchain's copy knows the triple.  likeos-autogen.sh
			# does the same for the ordinary autotools packages.
			cp -f "$here/toolchain/config.sub" source/config.sub
			cp -f "$here/toolchain/config.guess" source/config.guess

			rm -rf .likeos-build
			mkdir -p .likeos-build
			cd .likeos-build || exit 1
			CC="$here/toolchain/likeos-cc" \
			CXX="$here/toolchain/likeos-c++" \
			AR=ar RANLIB=ranlib \
			icu_cv_host_frag=mh-linux \
			../source/configure \
				--host=x86_64-unknown-likeos \
				--build="$(gcc -dumpmachine)" \
				--prefix=/usr --libdir=/usr/lib \
				--with-cross-build="$dir/.likeos-host" \
				--disable-samples --disable-tests \
				--disable-extras --disable-icuio \
				--disable-layoutex \
				--enable-shared --disable-static &&
			make -j"$(nproc)" &&
			make install DESTDIR="$SYSROOT" &&
			post_install "$name"
		) >"$log" 2>&1
	elif [ "$name" = nspr ]; then
		# NSPR, the runtime NSS is written against.  Mozilla's own
		# configure, one level down in nspr/, and not libtool.
		#
		# It picks its platform layer from the TARGET triple, from a
		# fixed list of system names.  The one for this system is the
		# layer it selects for the x86_64-pc-*-gnu triple below: POSIX
		# threads, poll(), dlopen and an ELF/GNU toolchain, with its
		# headers already covering a C library that is not glibc
		# (__GLIBC__ undefined selects the same code a musl system
		# builds).  So the target is named that way while the HOST
		# stays this system's triple, which is what makes configure
		# treat the build as a cross build:
		# its two build-time helpers (nsinstall, now) are compiled with
		# HOST_CC, and nothing compiled for the target is run.
		#
		# --enable-64bit selects the x86-64 code (the atomic operations
		# are assembler).  The headers go to /usr/include/nspr, where
		# nspr.pc says they are.  HAVE_SOCKLEN_T is the one answer
		# configure does not work out itself: with it the socket calls
		# are passed socklen_t lengths, which this C library has, rather
		# than ints.  Name resolution and IPv6: patches/nspr/0001.
		(
			cd "$dir/nspr" || exit 1
			[ -f config.status ] && make distclean >/dev/null 2>&1
			cp -f "$here/toolchain/config.sub" build/autoconf/config.sub
			cp -f "$here/toolchain/config.guess" build/autoconf/config.guess
			CC="$here/toolchain/likeos-cc" \
			CXX="$here/toolchain/likeos-c++" \
			HOST_CC=gcc AR=ar RANLIB=ranlib STRIP=strip \
			CFLAGS="-DHAVE_SOCKLEN_T" \
			./configure \
				--build="$(gcc -dumpmachine)" \
				--host=x86_64-unknown-likeos \
				--target=x86_64-pc-linux-gnu \
				--prefix=/usr --libdir=/usr/lib \
				--includedir=/usr/include/nspr \
				--enable-64bit --enable-optimize=-O2 \
				--disable-debug &&
			make -j"$(nproc)" &&
			make install DESTDIR="$SYSROOT" &&
			post_install "$name"
		) >"$log" 2>&1
	elif [ "$name" = nss ]; then
		# NSS, Chromium's certificate store and client-certificate
		# library.  Built with its make-based build ("coreconf"), the
		# one distributions use: no gyp or ninja on the build host, and
		# every setting is a make variable on the command line.
		#
		# coreconf describes the BUILD host (uname), so it selects the
		# configuration it keeps for that system type: a GNU toolchain
		# producing ELF shared objects, POSIX threads, /dev/urandom,
		# which is what this system is too.  CROSS_COMPILE=1 is what keeps it from running
		# anything it builds: the one program it would run is shlibsign,
		# which writes the .chk files that softoken verifies only in
		# FIPS mode -- they are not produced, and FIPS mode is not used.
		# The one host-side helper, nsinstall, is compiled with
		# NATIVE_CC.
		#
		# NSPR, SQLite and zlib are the sysroot's.  The legacy Berkeley
		# DB store (libnssdbm3) is left out: Chromium opens its
		# databases as sql:, the format NSS has defaulted to for years.
		# The unit tests (gtests) are C++ test programs for the target
		# and are not run here.  Warnings are not errors (NSS's own
		# default for a release build); the log is read for them.
		#
		# __USE_SYSTEM_ENDIAN_H__ is the switch the bundled verified-
		# crypto headers (HACL*, libcrux) offer for taking the byte-
		# order macros from the C library's <endian.h>, which this one
		# has in full.  Without it they recognise only a list of
		# systems, and their generic fallback has no 16-bit macros, so
		# le16toh() is used undeclared.
		#
		# There is no install target.  The build lands in ../dist, and
		# what Chromium links against is copied from there: the public
		# headers to /usr/include/nss, the libraries, and an nss.pc
		# made from NSS's own template, as distributions do.
		(
			cd "$dir/nss" || exit 1
			rm -rf ../dist
			find . -type d -name '*.OBJ' -prune -exec rm -rf {} +
			# The compilers through the ENVIRONMENT, not the
			# command line: nsinstall's makefile sets CC to
			# NATIVE_CC, and a command-line CC would override that
			# and build the host helper for the target.
			CC="$here/toolchain/likeos-cc"
			CCC="$here/toolchain/likeos-c++"
			export CC CCC
			set -- BUILD_OPT=1 USE_64=1 CROSS_COMPILE=1 \
				NATIVE_CC=gcc \
				NSPR_INCLUDE_DIR="$SYSROOT/usr/include/nspr" \
				NSPR_LIB_DIR="$SYSROOT/usr/lib" \
				NSS_USE_SYSTEM_SQLITE=1 \
				USE_SYSTEM_ZLIB=1 ZLIB_LIBS=-lz \
				NSS_DISABLE_DBM=1 NSS_DISABLE_GTESTS=1 \
				NSS_ENABLE_WERROR=0 NSDISTMODE=copy \
				XCFLAGS=-D__USE_SYSTEM_ENDIAN_H__
			# One job: the shared libraries collect their objects
			# from sibling directories through $(shell $(MAKE)
			# get_objs), and under a parallel make that sub-make's
			# output is mixed into the object list ("multiple target
			# patterns").
			make -j1 "$@" all || exit 1

			obj=$(find ../dist -maxdepth 1 -type d -name '*.OBJ' |
				head -1)
			[ -n "$obj" ] || exit 1
			mkdir -p "$SYSROOT/usr/include/nss" \
				"$SYSROOT/usr/lib/pkgconfig" || exit 1
			cp -f ../dist/public/nss/*.h "$SYSROOT/usr/include/nss/" ||
				exit 1
			for l in nss3 nssutil3 smime3 ssl3 softokn3 freebl3 \
				freeblpriv3 nssckbi nsssysinit; do
				cp -f "$obj/lib/lib$l.so" "$SYSROOT/usr/lib/" ||
					exit 1
			done

			nssver=$(sed -n 's/^#define NSS_VERSION "\([0-9.]*\).*/\1/p' \
				lib/nss/nss.h)
			nsprver=$("$here/toolchain/likeos-pkg-config" \
				--modversion nspr)
			[ -n "$nssver" ] && [ -n "$nsprver" ] || exit 1
			sed -e 's|%prefix%|/usr|' \
				-e 's|%exec_prefix%|${prefix}|' \
				-e 's|%libdir%|${exec_prefix}/lib|' \
				-e 's|%includedir%|${prefix}/include/nss|' \
				-e "s|%NSS_VERSION%|$nssver|" \
				-e "s|%NSPR_VERSION%|$nsprver|" \
				pkg/pkg-config/nss.pc.in \
				>"$SYSROOT/usr/lib/pkgconfig/nss.pc" &&
			post_install "$name"
		) >"$log" 2>&1
	elif [ "$name" = lua ]; then
		# Lua 5.1, twice from one tree like GLib and ICU: the HOST
		# interpreter runs luakit's code generators (gentokens.lua),
		# the TARGET library is what luakit links -- plus the
		# interpreter itself for the image, since a scriptable system
		# might as well ship the language its browser embeds.
		#
		# `generic` with the POSIX and dlopen features named
		# explicitly, because the platform targets are a hardcoded OS
		# list this system is not on.  LUA_USE_DLOPEN is what lets
		# require() load a C module -- LuaFileSystem below is one --
		# and needs no -ldl here: dlopen lives in this libc.
		(
			cd "$dir" || exit 1
			make clean >/dev/null 2>&1 || true
			make -j"$(nproc)" generic \
				MYCFLAGS="-DLUA_USE_POSIX -DLUA_USE_DLOPEN" &&
			make install INSTALL_TOP="$HOSTTOOLS" || exit 1
			make clean >/dev/null 2>&1 || true
			# `all' in src/, NOT the `generic' target, and the
			# reason is not style: src/Makefile's platform targets
			# are all of the form
			#
			#     generic:
			#             $(MAKE) all MYCFLAGS=
			#
			# so `generic' CLEARS MYCFLAGS in its recursive make.
			# Every flag named here was silently discarded -- the
			# interpreter was built with none of them, and said so
			# only when a C module was finally required:
			#
			#     dynamic libraries not enabled; check your Lua
			#     installation
			#
			# LUA_ROOT has to agree with INSTALL_TOP below.
			# luaconf.h derives package.path and package.cpath from
			# it and this port installs under /usr, so with
			# upstream's /usr/local/ default require() searched
			# /usr/local/lib/lua/5.1/ while LuaFileSystem sat in
			# /usr/lib/lua/5.1/.  luakit stopped on its first line
			# with "module 'lfs' not found" and a list of a dozen
			# candidates, none of them where the file is.  The
			# definition needs patch 0001 to be overridable at all:
			# luaconf.h defines it unconditionally, so a -D on the
			# command line loses to the header.
			#
			# The .lua list looks longer than the .so list only
			# because luakit appends its own directories to
			# package.path.  Nothing appends to cpath, so a C
			# module is found through this default or not at all.
			#
			# -Wl,-E is what upstream's own `linux' target passes:
			# it exports the interpreter's symbols so a dlopen'd C
			# module can resolve lua_* against the binary that
			# loaded it.  luakit does not rely on this (it links
			# liblua itself and already passes --export-dynamic),
			# but the standalone interpreter does.  No -ldl: dlopen
			# is in this libc.
			make -j"$(nproc)" -C src all \
				CC="$here/toolchain/likeos-cc" \
				AR="ar rcu" RANLIB=ranlib \
				MYCFLAGS="-DLUA_USE_POSIX -DLUA_USE_DLOPEN -DLUA_ROOT='\"/usr/\"'" \
				MYLIBS="-Wl,-E" &&
			make install INSTALL_TOP="$SYSROOT/usr" \
				INSTALL_MAN="$SYSROOT/usr/share/man/man1" || \
				exit 1
			# The package predates pkg-config manifests; luakit
			# finds Lua through one, so it is written here.  The
			# paths are target paths -- likeos-pkg-config prefixes
			# the sysroot when answering.
			mkdir -p "$SYSROOT/usr/lib/pkgconfig"
			cat >"$SYSROOT/usr/lib/pkgconfig/lua-5.1.pc" <<'LUAPC'
prefix=/usr
exec_prefix=${prefix}
libdir=${exec_prefix}/lib
includedir=${prefix}/include

Name: Lua
Description: An extensible embeddable scripting language
Version: 5.1.5
Libs: -L${libdir} -llua -lm
Cflags: -I${includedir}
LUAPC
		) >"$log" 2>&1
	elif [ "$name" = luafilesystem ]; then
		# One C file compiled into the module directory Lua 5.1's
		# require() searches (/usr/lib/lua/5.1).  Its references to the
		# Lua API stay undefined in the .so and resolve from the
		# embedding program, which is why luakit links with
		# --export-dynamic -- the arrangement every Lua C module uses.
		(
			cd "$dir" || exit 1
			"$here/toolchain/likeos-cc" -O2 -fPIC -shared \
				-o lfs.so src/lfs.c &&
			mkdir -p "$SYSROOT/usr/lib/lua/5.1" &&
			cp -f lfs.so "$SYSROOT/usr/lib/lua/5.1/lfs.so" &&
			post_install "$name"
		) >"$log" 2>&1
	elif [ "$name" = luakit ]; then
		# Plain make, with everything its config.mk would otherwise
		# probe stated on the command line: the cross compiler, the
		# confined pkg-config, the port's host Lua for the generators,
		# and USE_LUAJIT=0 so nothing goes looking for a JIT.
		#
		# VERSION is stated for the same reason.  config.mk derives it
		# by asking git, and falls back to a commit hash that `git
		# archive' substituted into build-utils/getversion.sh -- which
		# is what a tag export like this tarball carries.  The version
		# goes into -DVERSION, into `luakit --version', and into the
		# manual page; a hash there says nothing a reader can match
		# against the manifest, which names the release.  Taken from
		# the source directory's own suffix, which unpack.sh named
		# from that manifest line.
		(
			cd "$dir" || exit 1
			PATH="$HOSTTOOLS/bin:$PATH"
			export PATH
			ver=${dir##*-}

			# `make clean' needs the SAME variables as the build,
			# and it has to run after PATH is set.  config.mk
			# probes for the Lua binary before it will do anything
			# at all -- clean included -- and with none of this
			# stated it stops with
			#
			#   config.mk:91: *** Cannot find the Lua binary name.
			#
			# which `|| true' then swallowed.  Nothing was cleaned,
			# make found the binary newer than its prerequisites
			# and relinked nothing, and `install' shipped a stale
			# luakit.  That is how a rebuilt libsqlite3 left luakit
			# still naming the old unversioned soname while every
			# other consumer had been corrected.
			make clean \
				CC="$here/toolchain/likeos-cc" \
				PKG_CONFIG="$here/toolchain/likeos-pkg-config" \
				LUA_PKG_NAME=lua-5.1 LUA_BIN_NAME=lua \
				USE_LUAJIT=0 DEVELOPMENT_PATHS=0 \
				VERSION="$ver" \
				PREFIX=/usr XDGPREFIX=/etc/xdg \
				>/dev/null 2>&1 || true
			make -j"$(nproc)" \
				CC="$here/toolchain/likeos-cc" \
				PKG_CONFIG="$here/toolchain/likeos-pkg-config" \
				LUA_PKG_NAME=lua-5.1 LUA_BIN_NAME=lua \
				USE_LUAJIT=0 DEVELOPMENT_PATHS=0 \
				VERSION="$ver" \
				PREFIX=/usr XDGPREFIX=/etc/xdg &&
			make install DESTDIR="$SYSROOT" \
				CC="$here/toolchain/likeos-cc" \
				PKG_CONFIG="$here/toolchain/likeos-pkg-config" \
				LUA_PKG_NAME=lua-5.1 LUA_BIN_NAME=lua \
				USE_LUAJIT=0 DEVELOPMENT_PATHS=0 \
				VERSION="$ver" \
				PREFIX=/usr XDGPREFIX=/etc/xdg &&
			post_install "$name"
		) >"$log" 2>&1
	elif is_hosttool "$name"; then
		# For THIS machine: the host compiler, the host's own headers,
		# and no cross wrappers anywhere near it.
		(
			cd "$dir" || exit 1
			[ -f Makefile ] && make distclean >/dev/null 2>&1
			./configure --prefix="$HOSTTOOLS" &&
				make -j"$(nproc)" &&
				make install &&
				post_install "$name"
		) >"$log" 2>&1
	elif is_dataonly "$name"; then
		(
			cd "$dir" || exit 1
			install_data "$name" && post_install "$name"
		) >"$log" 2>&1
	elif is_plainmake "$name"; then
		(
			cd "$dir" || exit 1
			# Never build on top of the last build, for the same
			# reason the autotools arm distcleans: generated files
			# carry the settings they were generated WITH.  lz4
			# makes liblz4.pc from a template with the prefix baked
			# in, as an ordinary file target -- so a rebuild with a
			# corrected prefix found the old one up to date, left
			# it alone, and reported success while shipping a .pc
			# pointing at /usr/local.
			#
			# Failure ignored: a tree that has never been built has
			# nothing to clean, and some of these have no clean
			# target until their platform target has run.
			make clean >/dev/null 2>&1 || true
			make -j"$(nproc)" $(plainmake_args "$name") &&
				make install DESTDIR="$SYSROOT" PREFIX=/usr \
					$(plainmake_install_args "$name") &&
				post_install "$name"
		) >"$log" 2>&1
	elif [ "$name" = llvm ]; then
		# LLVM for llvmpipe: the JIT runs inside TARGET processes, so
		# the library is cross-compiled like everything else.  Two
		# stages: a native tree that exists only to provide runnable
		# tblgen (and a native llvm-config for the mesa wrapper to
		# delegate to), then the target build -- LLVM only, X86
		# backend only, one shared libLLVM, RTTI on because mesa
		# subclasses LLVM types.  Link jobs pinned to 1: the dylib
		# link peaks at several GB.
		(
			cd "$dir" || exit 1
			if [ ! -x .likeos-native/bin/llvm-tblgen ] ||
				[ ! -x .likeos-native/bin/llvm-config ]; then
				cmake -S llvm -B .likeos-native -G Ninja \
					-DCMAKE_BUILD_TYPE=Release \
					-DLLVM_TARGETS_TO_BUILD=X86 \
					-DLLVM_INCLUDE_TESTS=OFF \
					-DLLVM_INCLUDE_BENCHMARKS=OFF \
					-DLLVM_INCLUDE_EXAMPLES=OFF \
					-DLLVM_INCLUDE_DOCS=OFF &&
					ninja -C .likeos-native \
						llvm-tblgen llvm-min-tblgen \
						llvm-config || exit 1
			fi
			memkb=$(awk '/^MemTotal:/{print $2}' /proc/meminfo)
			jobs=$((memkb / (1536 * 1024)))
			[ "$jobs" -lt 1 ] && jobs=1
			[ "$jobs" -gt "$(nproc)" ] && jobs=$(nproc)
			echo "llvm: $jobs compile job(s)" >&2
			if [ ! -f .likeos-build/build.ninja ]; then
				rm -rf .likeos-build
				LIKEOS_TOOLCHAIN="$here/toolchain" \
				cmake -S llvm -B .likeos-build -G Ninja \
					-DCMAKE_TOOLCHAIN_FILE="$here/toolchain/likeos-toolchain.cmake" \
					-DCMAKE_INSTALL_PREFIX=/usr \
					-DCMAKE_BUILD_TYPE=Release \
					-DLLVM_TARGETS_TO_BUILD=X86 \
					-DLLVM_HOST_TRIPLE=x86_64-likeos-gnu \
					-DLLVM_TABLEGEN="$PWD/.likeos-native/bin/llvm-tblgen" \
					-DLLVM_NATIVE_TOOL_DIR="$PWD/.likeos-native/bin" \
					-DLLVM_BUILD_LLVM_DYLIB=ON \
					-DLLVM_LINK_LLVM_DYLIB=ON \
					-DLLVM_ENABLE_RTTI=ON \
					-DLLVM_ENABLE_THREADS=ON \
					-DLLVM_ENABLE_ZLIB=OFF \
					-DLLVM_ENABLE_ZSTD=OFF \
					-DLLVM_ENABLE_LIBXML2=OFF \
					-DLLVM_ENABLE_LIBEDIT=OFF \
					-DLLVM_ENABLE_LIBPFM=OFF \
					-DLLVM_ENABLE_OCAMLDOC=OFF \
					-DLLVM_ENABLE_BINDINGS=OFF \
					-DLLVM_INCLUDE_TESTS=OFF \
					-DLLVM_INCLUDE_BENCHMARKS=OFF \
					-DLLVM_INCLUDE_EXAMPLES=OFF \
					-DLLVM_INCLUDE_DOCS=OFF \
					-DLLVM_INCLUDE_UTILS=OFF \
					-DLLVM_BUILD_TOOLS=OFF \
					-DLLVM_PARALLEL_LINK_JOBS=1 || exit 1
			fi
			ninja -C .likeos-build -j"$jobs" &&
				DESTDIR="$SYSROOT" ninja -C .likeos-build install &&
				post_install "$name"
		) >"$log" 2>&1
	elif prefers_meson "$name" || is_meson "$name" "$dir"; then
		(
			cd "$dir" || exit 1

			# The native half first, for packages whose generators
			# the rest of the stack runs.  Its prefix is $HOSTTOOLS,
			# NOT the sysroot: what comes out is built for this
			# machine and must never be a candidate for the image.
			if needs_host_build "$name"; then
				rm -rf .likeos-host
				# Mesa's CLC needs a newer SPIRV-Tools than some
				# hosts have; this builds one only then, and
				# names its pkg-config directory when it did.
				hostpc=""
				if [ "$name" = mesa ]; then
					hostpc=$(host_spirv_tools_for_mesa) || exit 1
				fi
				# Same PATH as the cross half below: it is
				# what finds the port's own meson, which on a
				# distribution that refuses a system-wide pip
				# install is the only one new enough.
				PKG_CONFIG_PATH="${hostpc:+$hostpc:}${PKG_CONFIG_PATH:-}" \
				PATH="$HOSTTOOLS/bin:$PATH" \
					meson setup .likeos-host \
					--prefix="$HOSTTOOLS" \
					--libdir="$HOSTTOOLS/lib" \
					$(meson_host_opts "$name") &&
					PATH="$HOSTTOOLS/bin:$PATH" \
						meson install -C .likeos-host ||
					exit 1
			fi

			rm -rf .likeos-build
			PATH="$here/toolchain:$HOSTTOOLS/bin:$PATH" \
				meson setup .likeos-build \
				--cross-file "$here/toolchain/likeos-cross.ini" \
				--prefix=/usr --libdir=/usr/lib \
				-Ddefault_library=shared \
				$(meson_opts "$name") &&
				snapshot_header_mtimes "$name" .likeos-hdr-snap &&
				DESTDIR="$SYSROOT" PATH="$here/toolchain:$HOSTTOOLS/bin:$PATH" \
					meson install -C .likeos-build &&
					restore_header_mtimes .likeos-hdr-snap &&
					post_install "$name"
		) >"$log" 2>&1
	elif is_noarch "$name"; then
		(
			cd "$dir" || exit 1
			if [ ! -f configure ] && [ -f autogen.sh ]; then
				NOCONFIGURE=1 ./autogen.sh || exit 1
			fi
			ACLOCAL_PATH="$SYSROOT/usr/share/aclocal" \
				PKG_CONFIG_LIBDIR="$SYSROOT/usr/lib/pkgconfig:$SYSROOT/usr/share/pkgconfig" \
				./configure --prefix=/usr --datarootdir=/usr/share \
				$(pkg_opts "$name") &&
				make -j"$(nproc)" &&
				make install DESTDIR="$SYSROOT"
		) >"$log" 2>&1
	else
		(
			cd "$dir" || exit 1
			# Never build on top of a previous configuration.
			#
			# libtool records per-object decisions in the .lo files,
			# including whether a PIC object exists at all.  Objects
			# compiled while libtool believed this platform could not
			# build shared libraries carry pic_object=none, and a
			# later run -- after that was fixed -- reuses the .lo and
			# links the non-PIC object into the shared library, where
			# it contributes NOTHING.  libXt came out that way with
			# XtStrings undefined: the library built, installed, and
			# only failed when a program finally referenced the
			# symbol, several packages later.
			#
			# Reconfiguring is cheap; finding that class of bug is
			# not.
			#
			# ...except where distclean removes SOURCE.  A package
			# whose sources are generated from something else ships
			# the generated copies in its release tarball so the
			# generator is not a build dependency -- and its
			# distclean deletes them, on the assumption that
			# whoever runs it can make them again.  Here nobody
			# can.  See keeps_generated_sources().
			if ! keeps_generated_sources "$name"; then
				[ -f Makefile ] && make distclean >/dev/null 2>&1
			fi
			# $HOSTTOOLS/bin ahead of the rest, as in the meson arm:
			# it is where the tools built FOR THIS MACHINE live, and a
			# package that runs one during its own build has to find
			# that copy rather than a target binary or nothing at all.
			# intltool is why this is here -- the LXDE packages'
			# configure stops outright when intltool-update is not on
			# the path, and their Makefiles then run it again to build
			# the .desktop and .menu files themselves.
			#
			# Exported for the whole subshell rather than prefixed to
			# the configure line: the build below has to see it too,
			# and it is a function call, which is not a command a
			# variable assignment can be prefixed to portably.
			PATH="$HOSTTOOLS/bin:$PATH"
			export PATH

			env $(pkg_env "$name") \
				"$here/toolchain/likeos-autogen.sh" $(pkg_opts "$name") &&
				host_tools "$name" &&
				build_subdirs "$name" &&
				post_install "$name"
		) >"$log" 2>&1
	fi

	if [ $? -eq 0 ]; then
		# Drop libtool's .la files.  Each records libdir='/usr/lib',
		# which is where the library will live ON THE TARGET — but
		# libtool reads that literally and goes looking on the build
		# host, where it finds either nothing or the host's own copy.
		# Nothing needs them: linking goes through pkg-config and -l.
		rm -f "$SYSROOT"/usr/lib/*.la

		relativise_sysroot_symlinks
		headers_restore_mtimes
		echo "ok"
		: >"$stamps/$name"
		return 0
	fi
	headers_restore_mtimes
	echo "FAILED  (see .logs/$name.log)"
	return 1
}

built=0
failed=0
skipped=0

while read -r section name version deb repo rest; do
	case "$section" in
	'' | '#'*) continue ;;
	esac
	[ -n "$want" ] && case " $want " in *" $name "*) ;; *) continue ;; esac

	if [ "$force" = "0" ] && [ -z "$want" ] && [ -f "$stamps/$name" ]; then
		skipped=$((skipped + 1))
		continue
	fi

	# Resolve this package's source tree.
	#
	# `$name-*` on its own is ambiguous: xcb-util also matches
	# xcb-util-image, xcb-util-keysyms and xcb-util-wm.  find returns
	# directory order -- whatever the filesystem hands back, which differs
	# between machines -- so `head -1` was picking xcb-util-image on a fresh
	# clone and configuring the wrong tree, which then failed looking for
	# the xcb-util it had just been asked to build.
	#
	# Take the manifest's version when that tree is present.  It is not
	# always: fetch.sh falls back to Debian and X.Org GitLab, whose versions
	# differ from the manifest's.  So the fallback accepts only a suffix
	# that looks like a version (starts with a digit), which is what rules
	# out the sibling packages, and sorts so the pick is the same
	# everywhere.
	if [ -d "$port/$name-$version" ]; then
		dir="$port/$name-$version"
	else
		dir=$(find "$port" -maxdepth 1 -type d -name "$name-[0-9]*" |
			sort -V | tail -1)
	fi
	if [ -z "$dir" ]; then
		printf '%-22s no source tree (run unpack.sh)\n' "$name"
		failed=$((failed + 1))
		continue
	fi

	if build_one "$name" "$dir"; then
		built=$((built + 1))
	else
		failed=$((failed + 1))
		# Stop at the first failure: these are dependency-ordered, so
		# everything after it would fail for a reason that is not its own.
		break
	fi
done <"$list"

echo "built: $built   already done: $skipped   failed: $failed"
[ "$failed" -eq 0 ]

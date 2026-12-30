#!/bin/sh
# Build the package-only ports into this directory's own sysroot.
#
# The other ports share ../build.sh, whose results go into the shared sysroot
# and from there into the image.  These must not: a library that belongs to a
# package would otherwise be found, linked and staged like one of the system's
# own.  So this driver treats build/xorg-sysroot as read-only and installs into
# .sysroot/ here, which the toolchain wrappers search beside the shared one
# (LIKEOS_OVERLAY_SYSROOT, see ../toolchain/likeos-cc).
#
# Each port gets a stamp under .stamps/, holding what it was built from (the
# manifest's version and the patches), so a re-run continues where the last
# one ended and a changed patch rebuilds that port from a fresh tree.
#
# Usage:
#   ./build.sh                 build everything not yet built
#   ./build.sh fzssh ...       build just these (and rebuild them)
#   ./build.sh -f              force: ignore stamps
#   ./build.sh -n              say what would be built, build nothing
# Environment:
#   LIKEOS_PACKAGES_JOBS       compile jobs (default: from the memory size)
#
# Copyright (C) 2026 The LikeOS Project

set -u

here=$(cd "$(dirname "$0")" && pwd)
xorg=$(cd "$here/.." && pwd)
root=$(cd "$here/../../.." && pwd)
list="$here/packages.list"
stamps="$here/.stamps"
logs="$here/.logs"
toolchain="$xorg/toolchain"
hosttools="$xorg/.hosttools"
overlay="$here/.sysroot"

LIKEOS_SYSROOT="${LIKEOS_SYSROOT:-$root/build/xorg-sysroot}"
LIKEOS_OVERLAY_SYSROOT="$overlay"
LIKEOS_TOOLCHAIN="$toolchain"
export LIKEOS_SYSROOT LIKEOS_OVERLAY_SYSROOT LIKEOS_TOOLCHAIN

if [ ! -f "$LIKEOS_SYSROOT/usr/lib/pkgconfig/gtk+-3.0.pc" ]; then
	echo "ports/xorg/packages: no GTK 3 in $LIKEOS_SYSROOT;" \
		"build the X.Org and GTK3 ports first" >&2
	exit 1
fi

force=0
dry=0
while [ $# -gt 0 ]; do
	case $1 in
	-f) force=1 ;;
	-n) dry=1 ;;
	*) break ;;
	esac
	shift
done
want=$*

# wxWidgets and FileZilla are C++ with heavy headers: a compiler on one of
# their files takes up to a gigabyte.  The count comes from the memory, not
# from the cores, and half of what fits is left to whoever uses the machine.
jobs=${LIKEOS_PACKAGES_JOBS:-}
if [ -z "$jobs" ]; then
	memkb=$(awk '/^MemTotal:/{print $2}' /proc/meminfo)
	jobs=$(((memkb / (1024 * 1024) + 1) / 2))
	[ "$jobs" -gt "$(nproc)" ] && jobs=$(nproc)
	[ "$jobs" -lt 1 ] && jobs=1
fi

mkdir -p "$stamps" "$logs" "$overlay/usr/include" "$overlay/usr/lib/pkgconfig"

# Paths of the build machine in the binaries (assertions name their source
# file) would make two builds of the same source differ by where they ran.
prefix_map() {
	printf '%s' "-ffile-prefix-map=$1=/usr/src/$2"
}

# std::wstring (wide-string.h says why it takes help here).  The header goes in
# front of every C++ source, the library behind every link; its symbols are
# kept out of what the libraries export.  --no-undefined: a function that
# neither the C library nor a named library has is an error here and not when
# the program starts.
wide_cxxflags="-include $here/wide-string.h"
# The sysroots have the same say in assertions as a port's own tree.
wide_cxxflags="$wide_cxxflags -ffile-prefix-map=$LIKEOS_SYSROOT/usr=/usr"
wide_cxxflags="$wide_cxxflags -ffile-prefix-map=$overlay=/usr/src/overlay"
wide_ldflags="-Wl,--exclude-libs,libwide-string.a -Wl,--no-undefined"
wide_libs="-L$overlay/build/lib -lwide-string"

build_wide_string() {
	mkdir -p "$overlay/build/lib" &&
		"$toolchain/likeos-c++" -std=gnu++11 $wide_cxxflags -c \
			"$(prefix_map "$here" packages)" \
			-o "$overlay/build/lib/wide-string.o" \
			"$here/wide-string.cpp" &&
		rm -f "$overlay/build/lib/libwide-string.a" &&
		ar rcsD "$overlay/build/lib/libwide-string.a" \
			"$overlay/build/lib/wide-string.o"
}

# The files of a port with a directory here, without the script that takes a new
# release: nothing is compiled from that one.
sources_of() {
	find "$here/$1" -type f ! -name update.sh | LC_ALL=C sort
}

# What a port is made from, as one hash.
inputs_of() {
	{
		echo "$1 $2"
		for p in "$here/patches/$1"/*; do
			[ -f "$p" ] && cat "$p"
		done
		if [ "$1" = wordcraft ]; then
			cat $(sources_of wordcraft) "$here/rust"/*.py \
				"$root/packages/wordcraft/icons"/*/*/apps/*.png
			grep ' craft-' "$list"
		fi
		if [ "$1" = gridcraft ]; then
			cat $(sources_of gridcraft) "$here/rust"/*.py \
				"$root/packages/gridcraft/icons"/*/*/apps/*.png
			grep ' fonts-gridcraft ' "$list"
		fi
		if [ "$1" = pdfcraft ]; then
			cat $(sources_of pdfcraft) "$here/rust"/*.py \
				"$root/packages/pdfcraft/icons"/*/*/apps/*.png
			grep -E ' (fonts|i18n)-pdfcraft ' "$list"
		fi
		if [ "$1" = deckcraft ]; then
			cat $(sources_of deckcraft) "$here/rust"/*.py \
				"$root/packages/deckcraft/icons"/*/*/apps/*.png
			grep ' fonts-deckcraft ' "$list"
		fi
		if [ "$1" = lightcraft ]; then
			cat $(sources_of lightcraft) "$here/rust"/*.py \
				"$root/packages/lightcraft/icons"/*/*/apps/*.png
			grep ' fonts-lightcraft ' "$list"
		fi
		if [ "$1" = photocraft ]; then
			cat $(sources_of photocraft) "$here/rust"/*.py \
				"$root/packages/photocraft/icons"/*/*/apps/*.png
			grep -E ' (fonts|i18n)-photocraft ' "$list"
		fi
		if [ "$1" = filmcraft ]; then
			cat $(sources_of filmcraft) "$here/rust"/*.py \
				"$root/packages/filmcraft/icons"/*/*/apps/*.png
			grep ' fonts-filmcraft ' "$list"
		fi
		if [ "$1" = soundcraft ]; then
			cat $(sources_of soundcraft) "$here/rust"/*.py \
				"$root/packages/soundcraft/icons"/*/*/apps/*.png
		fi
		if [ "$1" = effectcraft ]; then
			cat $(sources_of effectcraft) "$here/rust"/*.py \
				"$root/packages/effectcraft/icons"/*/*/apps/*.png
		fi
		if [ "$1" = vectorcraft ]; then
			cat $(sources_of vectorcraft) "$here/rust"/*.py \
				"$root/packages/vectorcraft/icons"/*/*/apps/*.png
			grep ' fonts-vectorcraft ' "$list"
		fi
		if [ "$1" = librsvg ]; then
			cat "$here/gimp/librsvg.sh" "$here/rust"/*.py
		fi
		if [ "$1" = gimp ]; then
			cat "$here/gimp"/*.sh "$here/gimp"/*.c "$here/gimp"/*.py \
				"$root/user/lib/libc/src/stdlib/strtod.c" \
				"$here/gimp/gimp-splash.png" \
				"$root/packages/gimp/icons"/*/*/apps/*.png
		fi
		if [ "$1" = libreoffice ]; then
			cat $(sources_of libreoffice)
			grep ' libreoffice-' "$list"
		fi
		if [ "$1" = thunderbird ]; then
			cat $(sources_of thunderbird) "$here/rust"/*.py \
				"$root/ports/xorg/chromium/rust"/*
		fi
		cat "$here/wide-string.h" "$here/wide-string.cpp"
	} | sha256sum | cut -d' ' -f1
}

build_wxWidgets() {
	# GTK 3, X11, shared, and of the libraries what a desktop program
	# with windows, lists, dialogs and XRC needs.
	#
	# Off, because nothing here uses them and each is a library or a
	# dependency of its own: the web view, the media control, OpenGL, the
	# text editor (stc), property grid, ribbon, rich text, the HTML
	# window and the crash reporter; the web
	# request class (libcurl), the secret store (libsecret), the spell
	# checker (gspell), libnotify, GNOME VFS, MS cabinet files, SDL,
	# joystick, and the input simulator, which exists for tests (XTest).
	#
	# --without-gtkprint: GTK's print dialog wants a print system.
	#
	# --with-regex=builtin: wxString is UTF-32 here and needs the 32-bit
	# flavour of PCRE2; the system's library has the 8-bit one.
	#
	# --disable-debug_flag: assertions compiled out.  With them, a detail
	# wrong in a program is a dialog box in the face of its user.
	#
	# --disable-xlocale: the C library has one locale and no wcstod_l();
	# without the option wx converts numbers in the C locale by itself.
	#
	# The image libraries, zlib and Expat are the system's.
	#
	# --disable-option-checking: its configure stops at the libtool
	# options likeos-autogen.sh gives every package.
	CFLAGS="$(prefix_map "$dir" wxWidgets)" \
	CXXFLAGS="$wide_cxxflags $(prefix_map "$dir" wxWidgets)" \
	LDFLAGS="$wide_ldflags" LIBS="$wide_libs" \
	"$toolchain/likeos-autogen.sh" --disable-option-checking \
		--with-gtk=3 --with-cxx=17 --without-subdirs --disable-tests \
		--enable-repro-build --disable-debug_flag --disable-rpath \
		--with-libpng=sys --with-libjpeg=sys --with-libtiff=sys \
		--with-zlib=sys --with-expat=sys --with-regex=builtin \
		--with-libiconv \
		--without-libjbig --without-liblzma --without-libcurl \
		--without-libmspack --without-gnomevfs --without-libnotify \
		--without-sdl --without-opengl --without-xtest \
		--without-gtkprint --without-libxpm \
		--disable-mediactrl --disable-webview --disable-stc \
		--disable-propgrid --disable-ribbon --disable-richtext \
		--disable-webrequest --disable-secretstore \
		--disable-spellcheck --disable-uiactionsim \
		--disable-joystick --disable-sound --disable-html \
		--disable-htmlhelp --disable-debugreport \
		--disable-xlocale || return 1
	make -j"$jobs" || return 1
	make install DESTDIR="$overlay" || return 1

	# wx-config carries the target's prefix.  Programs built here have to
	# find the overlay, so what they are given is this wrapper: the paths
	# of the overlay for the compiler, everything else as installed.
	#
	# The script itself names its library directory whatever prefix it is
	# told, and adds the system's name to the libraries in a cross build,
	# where the libraries built here have none: both are put right first.
	mkdir -p "$overlay/build" || return 1
	config=$(ls "$overlay/usr/lib/wx/config/"*gtk3-unicode-3.2 | head -1)
	[ -f "$config" ] || return 1
	sed -i -e 's|^libdir="/usr/lib"$|libdir="${exec_prefix}/lib"|' \
		-e 's|is_cross && _target="-${target}"|_target=|' "$config" &&
		grep -q '^libdir="${exec_prefix}/lib"$' "$config" &&
		! grep -q '_target="-' "$config" || return 1
	cat >"$overlay/build/wx-config" <<-EOF
	#!/bin/sh
	# Made by ports/xorg/packages/build.sh.
	exec "$config" --prefix="$overlay/usr" --exec-prefix="$overlay/usr" "\$@"
	EOF
	chmod 755 "$overlay/build/wx-config"
}

build_libfilezilla() {
	CXXFLAGS="$wide_cxxflags $(prefix_map "$dir" libfilezilla)" \
	LDFLAGS="$wide_ldflags" LIBS="$wide_libs" \
	"$toolchain/likeos-autogen.sh" &&
		make -j"$jobs" -C lib &&
		make -C lib install DESTDIR="$overlay" &&
		make -C locales install DESTDIR="$overlay"
}

build_argon2() {
	# The optimised variant needs only SSE2, which every x86-64 has.  The
	# library's makefile picks flags by the name of the system it runs on,
	# so the few files are compiled here with the flags it would use.
	srcs="src/argon2.c src/core.c src/blake2/blake2b.c src/thread.c
	      src/encoding.c src/opt.c"
	"$toolchain/likeos-cc" -std=c89 -O3 -Wall \
		"$(prefix_map "$dir" argon2)" -Iinclude -Isrc -pthread \
		-fvisibility=hidden -DA2_VISCTL=1 \
		-shared -Wl,-soname,libargon2.so.1 \
		-o libargon2.so.1 $srcs || return 1
	install -m 755 libargon2.so.1 "$overlay/usr/lib/" &&
		ln -sfn libargon2.so.1 "$overlay/usr/lib/libargon2.so" &&
		install -m 644 include/argon2.h "$overlay/usr/include/" &&
		sed -e "s|@PREFIX@|/usr|; s|@INCLUDE@|include|" \
			-e "s|@HOST_MULTIARCH@|lib|; s|@EXTRA_LIBS@||" \
			-e "s|@UPSTREAM_VER@|20190702|" libargon2.pc.in \
			>"$overlay/usr/lib/pkgconfig/libargon2.pc"
}

build_fzssh() {
	rm -rf .likeos-build
	PATH="$toolchain:$hosttools/bin:$PATH" \
		meson setup .likeos-build \
		--cross-file "$toolchain/likeos-cross.ini" \
		--prefix=/usr --libdir=/usr/lib \
		--buildtype=plain -Ddefault_library=shared \
		-Dcpp_args="$wide_cxxflags $(prefix_map "$dir" fzssh)" \
		-Dcpp_link_args="$wide_ldflags $wide_libs" &&
		PATH="$toolchain:$hosttools/bin:$PATH" \
			meson compile -C .likeos-build -j "$jobs" \
			fzssh-crypt fzssh fzssh-client &&
		DESTDIR="$overlay" PATH="$toolchain:$hosttools/bin:$PATH" \
			meson install -C .likeos-build --no-rebuild
}

build_boost_regex() {
	# Headers, beside the other build-only things: they are never packaged.
	rm -rf "$overlay/build/include/boost"
	mkdir -p "$overlay/build/include" &&
		cp -R include/boost "$overlay/build/include/"
}

build_filezilla() {
	# --with-pugixml=builtin: the one file FileZilla brings along, instead
	# of another library package for one program.
	#
	# The update check is off entirely, manual and automatic: likepkg
	# updates this program, and FileZilla's own updater would fetch a
	# program for another system.
	#
	# Boost's headers are given with -isystem in CPPFLAGS because the
	# configure test and the compile must see the same ones.
	# BOOST_REGEX_USE_C_LOCALE: classes and case of characters from the C
	# library; the C++ way needs locale facets for wchar_t.
	#
	# PUGIXML_NO_STL: without its functions for C++ streams, which want wide
	# ones and which nothing here calls.
	#
	# ac_cv_defined_AI_IDN_netdb_h: names of hosts with letters beyond
	# ASCII are converted by GLib (patches/filezilla), there is no libidn to
	# look for.
	#
	# "-static" is for libtool and means the libraries of this tree only:
	# the engine is a library just for the program's build, and as a part
	# of the program it need not be found at its start.
	#
	# src/fzshellext is an extension for another system's file manager.  It
	# is not built, but configured nevertheless, as if for this machine.
	printf '#!/bin/sh\nexit 0\n' >src/fzshellext/configure
	glib_cflags=$("$toolchain/likeos-pkg-config" --cflags glib-2.0) || return 1
	ac_cv_defined_AI_IDN_netdb_h=yes \
	CPPFLAGS="-isystem $overlay/build/include -DBOOST_REGEX_USE_C_LOCALE -DPUGIXML_NO_STL $glib_cflags" \
	CFLAGS="$(prefix_map "$dir" filezilla)" \
	CXXFLAGS="$wide_cxxflags $(prefix_map "$dir" filezilla)" \
	LDFLAGS="$wide_ldflags" LIBS="$wide_libs -lglib-2.0" \
	"$toolchain/likeos-autogen.sh" --enable-static \
		--with-pugixml=builtin --with-dbus \
		--disable-manualupdatecheck --disable-autoupdatecheck \
		--disable-storj --disable-precomp \
		--with-wx-config="$overlay/build/wx-config" || return 1

	# The About dialog shows the compiler's flags, which here are paths of
	# the build machine; without the line it leaves them out.
	sed -i '/^#define USED_CXXFLAGS /d' config/config.h &&
		make -j"$jobs" LDFLAGS="$wide_ldflags -static" &&
		make install LDFLAGS="$wide_ldflags -static" DESTDIR="$overlay"
}

# Only unpacked: WordCraft's build takes its fonts and translations from there.
build_craft_fonts() {
	[ -d fonts ]
}
build_craft_i18n() {
	[ -n "$(ls)" ]
}

build_wordcraft() {
	sh "$here/wordcraft/build.sh"
}

# Only unpacked, as WordCraft's.
build_fonts_gridcraft() {
	[ -d fonts ]
}

build_gridcraft() {
	sh "$here/gridcraft/build.sh"
}

# And PdfCraft's.
build_fonts_pdfcraft() {
	[ -d fonts ]
}
build_i18n_pdfcraft() {
	[ -n "$(ls)" ]
}

build_pdfcraft() {
	sh "$here/pdfcraft/build.sh"
}

# And DeckCraft's.
build_fonts_deckcraft() {
	[ -d fonts ]
}

build_deckcraft() {
	sh "$here/deckcraft/build.sh"
}

# And LightCraft's.
build_fonts_lightcraft() {
	[ -d fonts ]
}

build_lightcraft() {
	sh "$here/lightcraft/build.sh"
}

# And PhotoCraft's.
build_fonts_photocraft() {
	[ -d fonts ]
}
build_i18n_photocraft() {
	[ -n "$(ls)" ]
}

build_photocraft() {
	sh "$here/photocraft/build.sh"
}

# And FilmCraft's.
build_fonts_filmcraft() {
	[ -d fonts ]
}

build_filmcraft() {
	sh "$here/filmcraft/build.sh"
}

build_soundcraft() {
	sh "$here/soundcraft/build.sh"
}

build_effectcraft() {
	sh "$here/effectcraft/build.sh"
}

# And VectorCraft's.
build_fonts_vectorcraft() {
	[ -d fonts ]
}

build_vectorcraft() {
	sh "$here/vectorcraft/build.sh"
}

. "$here/gimp/common.sh"
. "$here/gimp/libraries.sh"

build_librsvg() {
	. "$here/gimp/librsvg.sh"
}

build_gimp() {
	. "$here/gimp/build.sh"
}

build_libreoffice() {
	LIKEOS_PACKAGES_JOBS="$jobs" sh "$here/libreoffice/build.sh"
}

build_thunderbird() {
	LIKEOS_PACKAGES_JOBS="${LIKEOS_PACKAGES_JOBS:-}" \
		sh "$here/thunderbird/build.sh"
}

if [ "$dry" = 0 ] && ! build_wide_string; then
	echo "ports/xorg/packages: wide-string.cpp does not compile" >&2
	exit 1
fi

fail=0
built=0
skipped=0
while read -r section name version rest; do
	case "$section" in '' | '#'*) continue ;; esac
	# LibreOffice's build unpacks what it needs of these itself.
	case "$name" in libreoffice-*) continue ;; esac
	if [ -n "$want" ]; then
		case " $want " in *" $name "*) ;; *) continue ;; esac
	fi
	inputs=$(inputs_of "$name" "$version")
	if [ "$force" = 0 ] && [ -z "$want" ] &&
		[ "$(cat "$stamps/$name" 2>/dev/null)" = "$inputs" ]; then
		skipped=$((skipped + 1))
		continue
	fi
	if [ "$dry" = 1 ]; then
		echo "$name $version"
		continue
	fi

	# Always from a fresh tree: patches are applied when a tree is
	# unpacked, and a tree somebody edited is not what the stamp says.
	dir="$here/$name-$version"
	if [ -z "${LIKEOS_KEEP_TREE:-}" ]; then
		rm -rf "$dir"
	fi
	"$here/unpack.sh" "$name" >"$logs/$name.log" 2>&1
	if [ ! -d "$dir" ] || grep -q FAIL "$logs/$name.log"; then
		cat "$logs/$name.log" >&2
		fail=1
		break
	fi

	printf '%-22s ' "$name"
	rm -f "$stamps/$name"
	if (
		cd "$dir" || exit 1
		PATH="$hosttools/bin:$PATH"
		export PATH
		"build_$(printf %s "$name" | tr - _)"
	) >>"$logs/$name.log" 2>&1; then
		# As in ../build.sh: libtool's .la files name the target's
		# /usr/lib, which on this machine is the wrong place to look.
		rm -f "$overlay"/usr/lib/*.la
		echo "$inputs" >"$stamps/$name"
		echo ok
		built=$((built + 1))
	else
		echo "FAILED  (see .logs/$name.log)"
		fail=1
		break
	fi
done <"$list"

[ "$dry" = 1 ] || echo "built: $built   already done: $skipped   failed: $fail"
[ "$fail" = 0 ]

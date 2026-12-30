#!/bin/sh
# Compile LibreOffice for LikeOS and put its package's tree together in
# .sysroot/libreoffice-package.  Called by ../build.sh in LibreOffice's tree.
#
#   LIKEOS_KEEP_TREE=1  continue a build that stopped, instead of configuring
#                       anew
#
# LibreOffice first makes itself a set of programs for the PC (compilers for
# its interfaces, dialogs, translations...), then everything for LikeOS.
#
# Copyright (C) 2026 The LikeOS Project
set -eu

here=$(cd "$(dirname "$0")/.." && pwd)
root=$(cd "$here/../../.." && pwd)
toolchain=$root/ports/xorg/toolchain
overlay=$here/.sysroot
tools=$overlay/libreoffice-tools
tree=$overlay/libreoffice-package
externals=$here/libreoffice-externals
source=$(pwd)
jobs=${LIKEOS_PACKAGES_JOBS:-$(nproc)}
version=$(sed -n 's/^lo_sources_ver=//p' sources.ver)
[ -n "$version" ] || { echo "not LibreOffice's tree: $source" >&2; exit 1; }

export LIKEOS_SYSROOT="${LIKEOS_SYSROOT:-$root/build/xorg-sysroot}"
export LIKEOS_TOOLCHAIN="$toolchain"
export PATH="$tools/bin:$toolchain:$root/ports/xorg/.hosttools/bin:$PATH"
export PYTHON_NATIVE="$overlay/libreoffice-python/bin/python3.13"
# LibreOffice writes the commit it was made from into the program and would
# find LikeOS's.
export GIT_CEILING_DIRECTORIES="$here"

. "$here/libreoffice/configure.sh"

# ---- the parts with archives of their own ------------------------------------
mkdir -p "$externals"
for part in dictionaries translations; do
	[ -f "$here/libreoffice-$part-$version.tar.xz" ]
	ln -sf "../libreoffice-$part-$version.tar.xz" "$externals/"
	# An empty directory tells LibreOffice's makefile that it has it.
	mkdir -p "src/libreoffice-$part-$version"
done
[ -d dictionaries ] ||
	tar -xf "$here/libreoffice-dictionaries-$version.tar.xz" \
		--strip-components=1 "libreoffice-$version/dictionaries"
if [ ! -d translations ]; then
	set --
	for l in $lo_languages; do
		[ "$l" = en-US ] ||
			set -- "$@" "libreoffice-$version/translations/source/$l"
	done
	tar -xf "$here/libreoffice-translations-$version.tar.xz" \
		--strip-components=1 "$@"
fi

# ---- programs for the PC -----------------------------------------------------
mkdir -p "$tools/bin"
native() {
	env -u CC -u CXX -u CFLAGS -u CXXFLAGS -u LDFLAGS "$@"
}
if [ ! -x "$tools/bin/xmllint" ]; then
	work=$(mktemp -d "$overlay/xmllint.XXXXXX")
	tar -xf "$(ls "$root"/ports/xorg/gtk3/libxml2-*.tar.xz | tail -1)" \
		-C "$work" --strip-components=1
	(cd "$work" && native ./configure -q --disable-shared --without-python \
		--without-lzma --without-zlib && make -s -j"$jobs" xmllint)
	install -m 755 "$work/xmllint" "$tools/bin/xmllint"
	rm -rf "$work"
fi

# ---- LibreOffice -------------------------------------------------------------
[ -n "${LIKEOS_KEEP_TREE:-}" ] && [ -f config_host.mk ] || lo_configure
make fetch
if [ ! -x "$PYTHON_NATIVE" ]; then
	# Python for LikeOS is compiled with the help of the same Python here.
	# Not in $tools: LibreOffice is to use the one of the PC.
	work=$(mktemp -d "$overlay/python.XXXXXX")
	tar -xf "$(ls "$externals"/Python-3.13.*.tar.xz | tail -1)" \
		-C "$work" --strip-components=1
	(cd "$work" && native ./configure -q --prefix="$overlay/libreoffice-python" \
		--without-ensurepip --disable-test-modules &&
		make -s -j"$jobs" && make -s install)
	rm -rf "$work"
fi
make build

# ---- the package's tree ------------------------------------------------------
sh "$here/libreoffice/package.sh" "$source" "$tree"

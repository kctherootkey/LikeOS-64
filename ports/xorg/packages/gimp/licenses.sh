#!/bin/sh
# Put the licences of everything in GIMP's package into its share/licenses.
#
#   licenses.sh PORT TREE       PORT: ports/xorg/packages, with the sources
#                               TREE: the package's tree
#
# Copyright (C) 2026 The LikeOS Project
set -eu

port=$1
out="$2/share/licenses"

# Which libraries are in there; their data and what is compiled into them too.
names='xz bzip2 libarchive json-c json-glib libfyaml libxmlb appstream
	libmypaint mypaint-brushes exiv2 gexiv2 librsvg openjpeg poppler
	poppler-data libaom libde265 x265 libheif highway libjxl imath openexr
	qoi ghostscript iso-codes babl gegl gimp'

for name in $names; do
	from=$(ls -d "$port/$name"-[0-9a-f]*/ | head -1)
	mkdir -p "$out/$name"
	found=0
	for f in "$from"COPYING* "$from"LICEN[CS]E* "$from"PATENTS* \
		"$from"AUTHORS; do
		[ -e "$f" ] || continue
		cp -r "$f" "$out/$name/"
		found=1
	done
	if [ "$found" = 0 ]; then
		echo "gimp: no licence found in $from" >&2
		exit 1
	fi
done

# Parts with terms of their own.
tree_of() { ls -d "$port/$1"-[0-9a-f]*/ | head -1; }
cp "$(tree_of exiv2)doc/COPYING-XMPSDK" "$out/exiv2/"
cp "$(tree_of gimp)gimp-data/LICENSE" "$out/gimp/LICENSE-data"
cp "$(tree_of gimp)libgimp/COPYING" "$out/gimp/COPYING-libgimp"
cp "$(tree_of librsvg)COPYING.LIB" "$out/librsvg/"
cp "$(tree_of librsvg).likeos-licenses.txt" "$out/librsvg/crates.txt"
for part in libnsgif poly2tri-c; do
	f=$(ls "$(tree_of gegl)subprojects/$part"/COPYING* \
		"$(tree_of gegl)subprojects/$part"/LICENSE* 2>/dev/null | head -1)
	cp "$f" "$out/gegl/$(basename "$f")-$part"
done
for part in deflate OpenJPH zstd; do
	for f in "$(tree_of openexr)external/$part"/COPYING "$(tree_of openexr)external/$part"/LICENSE; do
		[ ! -f "$f" ] || cp "$f" "$out/openexr/$(basename "$f")-$part"
	done
done
for part in cups jbig2dec lcms2mt extract; do
	for f in "$(tree_of ghostscript)$part"/COPYING "$(tree_of ghostscript)$part"/LICENSE*; do
		[ ! -f "$f" ] || cp "$f" "$out/ghostscript/$(basename "$f")-$part"
	done
done

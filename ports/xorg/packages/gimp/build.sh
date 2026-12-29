# GIMP, and the tree its package is made of.  Read by ../build.sh in GIMP's tree.
#
# The tree is .sysroot/gimp-package: GIMP itself, the libraries it needs that
# LikeOS does not have, and their data.  GIMP finds all of it relative to its
# own program (relocatable-bundle), as in upstream's AppImage.
#
# Copyright (C) 2026 The LikeOS Project

# Pictures are made from SVG files during the build.
if ! python3 -c 'import gi; gi.require_version("Rsvg", "2.0"); from gi.repository import Rsvg' 2>/dev/null; then
	echo "gimp: this needs the packages python3-gi and gir1.2-rsvg-2.0" >&2
	return 1
fi

# Functions of the C library, found before those of the C library: every program
# names this library first.
gimp_begin || return 1
own_libc="$gimp_root/usr/lib/libgimp-libc.so"
likeos-cc -O2 $gimp_cflags $gimp_ldflags -Wall -fPIC -shared \
	-Wl,-soname,libgimp-libc.so -o "$own_libc" "$here/gimp/libc.c" \
	"$root/user/lib/libc/src/stdlib/strtod.c" -lm ||
	return 1
gimp_libc="-Wl,--push-state,--no-as-needed $own_libc -Wl,--pop-state"

cp "$here/gimp/gimp-splash.png" gimp-data/images/gimp-splash.png &&
	gimp_meson --sysconfdir=/usr/etc -Drelocatable-bundle=yes \
	-Dcheck-update=no \
	-Denable-default-bin=enabled -Dgi-docgen=disabled -Dvala=disabled \
	-Djavascript=disabled -Dlua=false -Dlibunwind=false \
	-Dlibbacktrace=false -Dbash-completion=disabled -Daa=disabled \
	-Dalsa=disabled -Dappdata-test=disabled -Dheadless-tests=disabled \
	-Dfits=disabled -Dgudev=disabled -Dlinux-input=disabled \
	-Dmng=disabled -Dopenmp=disabled -Dwmf=disabled \
	-Dcairo-pdf=enabled -Dghostscript=enabled -Dheif=enabled \
	-Djpeg2000=enabled -Djpeg-xl=enabled -Dopenexr=enabled \
	-Dwebp=enabled -Dxcursor=enabled -Dxpm=enabled \
	-Dvector-icons=true || return 1
gimp_libc=

tree="$overlay/gimp-package"
from="$gimp_root/usr"
rm -rf "$tree"
mkdir -p "$tree/bin" "$tree/lib" "$tree/share/licenses" || return 1

# ---- GIMP ------------------------------------------------------------------------
cp -a "$from"/bin/gimp* "$tree/bin/" &&
	cp -a "$from/lib/gimp" "$from/lib/babl-0.1" "$from/lib/gegl-0.4" \
		"$tree/lib/" || return 1
[ ! -d "$from/libexec" ] || cp -a "$from/libexec" "$tree/"
[ ! -d "$from/etc/gimp" ] || { mkdir -p "$tree/etc" &&
	cp -a "$from/etc/gimp" "$tree/etc/"; }
cp -a "$from/share/gimp" "$from/share/mypaint-data" "$from/share/poppler" \
	"$from/share/locale" "$from/share/metainfo" "$tree/share/" &&
	mkdir -p "$tree/share/man/man1" &&
	cp -a "$from"/share/man/man1/gimp*.1 "$tree/share/man/man1/" || return 1
# For programs written against GIMP's libraries, which are not in the package.
rm -f "$tree"/bin/gimptool* "$tree"/bin/gimp-test-clipboard* \
	"$tree"/share/man/man1/gimptool*
# The short names are the programs, the ones with a version links to them.
for name_of in gimp gimp-console; do
	real=$(readlink -f "$tree/bin/$name_of") &&
		mv -f "$real" "$tree/bin/$name_of" &&
		ln -s "$name_of" "$real" || return 1
	for link in "$tree/bin/$name_of"-[0-9]*; do
		ln -sfn "$name_of" "$link" || return 1
	done
done
# GIMP under its short name, with the program's name as people know it.
mkdir -p "$tree/share/applications" &&
	sed -e '/^Name\[/d' -e 's/^Name=.*/Name=GIMP/' \
		-e 's/^Exec=gimp-[0-9.]*/Exec=gimp/' \
		-e 's/^TryExec=.*/TryExec=gimp/' \
		"$from/share/applications/gimp.desktop" \
		>"$tree/share/applications/gimp.desktop" || return 1
# The windows' icons, in the two looks of the desktop.
for look in hicolor LikeOS-CDE; do
	mkdir -p "$tree/share/icons/$look" &&
		cp -r "$root/packages/gimp/icons/$look/." \
			"$tree/share/icons/$look/" || return 1
done
# The translations of the libraries say nothing GIMP shows, but for two.
find "$tree/share/locale" -name '*.mo' ! -name 'gimp30*' ! -name 'gegl-0.4.mo' \
	! -name 'iso_639_3.mo' -delete
find "$tree/share/locale" -depth -type d -empty -delete
# As in the AppImage: the name an input has in the MyPaint library of today.
sed -i 's/surfacemap_\([xy]\)/gridmap_\1/g' \
	"$tree"/share/mypaint-data/2.0/brushes/Dieterle/*.myb || return 1

# ---- SVG icons --------------------------------------------------------------------
# GdkPixbuf reads the list of its modules, with whole paths.
mkdir -p "$tree/lib/gdk-pixbuf" &&
	cp "$from/lib/gdk-pixbuf/libpixbufloader_svg.so" "$tree/lib/gdk-pixbuf/" &&
	cat >"$tree/lib/gdk-pixbuf/loaders.cache" <<-EOF
	"$gimp_place/lib/gdk-pixbuf/libpixbufloader_svg.so"
	"svg" 6 "gdk-pixbuf" "Scalable Vector Graphics" "LGPL"
	"image/svg+xml" "image/svg" "image/svg-xml" "image/vnd.adobe.svg+xml" "text/xml-svg" "image/svg+xml-compressed" ""
	"svg" "svgz" "svg.gz" ""
	" <svg" "*    " 100
	" <!DOCTYPE svg" "*             " 100

	EOF

# ---- the libraries ----------------------------------------------------------------
# Whatever something in the tree asks for and this port has.
again=1
while [ "$again" = 1 ]; do
	again=0
	for so in $(find "$tree" -type f \( -name '*.so*' -o -perm -u+x \) \
		-exec readelf -d {} + 2>/dev/null |
		sed -n 's/.*(NEEDED).*\[\(.*\)\]/\1/p' | sort -u); do
		[ ! -e "$tree/lib/$so" ] && [ -e "$from/lib/$so" ] || continue
		cp -L "$from/lib/$so" "$tree/lib/$so" || return 1
		again=1
	done
done
python3 -I "$here/gimp/set_runpath.py" "$tree" || return 1

# ---- licences ---------------------------------------------------------------------
sh "$here/gimp/licenses.sh" "$here" "$tree" || return 1

# Nothing may name a directory of the machine it was built on.  Programs and
# libraries do; lpkg-build.py takes that out when it packs them.
find "$tree" -type f | while read -r f; do
	[ "$(head -c 4 "$f" | tail -c 3)" = ELF ] ||
		! grep -qF "$root" "$f" || echo "$f"
done >"$dir/.likeos-paths"
if [ -s "$dir/.likeos-paths" ]; then
	echo "gimp: these name a directory of this machine:" >&2
	cat "$dir/.likeos-paths" >&2
	return 1
fi

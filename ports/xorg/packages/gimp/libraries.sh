# The libraries GIMP needs and LikeOS does not have, one function each.  Read by
# ../build.sh; the order they are built in is the one of ../packages.list.
#
# Of every library what GIMP uses: no command-line tools, tests, documentation
# or descriptions for other languages.
#
# Copyright (C) 2026 The LikeOS Project

# ---- compression and archives --------------------------------------------------

build_xz() {
	gimp_cmake -DXZ_TOOL_XZ=OFF -DXZ_TOOL_XZDEC=OFF -DXZ_TOOL_LZMADEC=OFF \
		-DXZ_TOOL_LZMAINFO=OFF -DXZ_TOOL_SCRIPTS=OFF -DXZ_NLS=OFF \
		-DXZ_DOC=OFF
}

build_bzip2() {
	# It has a makefile for its programs and one for a library of one system.
	gimp_begin &&
		likeos-cc $gimp_cflags $gimp_ldflags -D_FILE_OFFSET_BITS=64 \
			-shared -Wl,-soname,libbz2.so.1.0 -o libbz2.so.1.0 \
			blocksort.c huffman.c crctable.c randtable.c compress.c \
			decompress.c bzlib.c || return 1
	mkdir -p "$gimp_root/usr/lib" "$gimp_root/usr/include" &&
		install -m 755 libbz2.so.1.0 "$gimp_root/usr/lib/" &&
		ln -sfn libbz2.so.1.0 "$gimp_root/usr/lib/libbz2.so" &&
		install -m 644 bzlib.h "$gimp_root/usr/include/" && gimp_end
}

build_libarchive() {
	# GIMP packs and unpacks extensions with it, which are zip files.
	gimp_autotools --disable-bsdtar --disable-bsdcat --disable-bsdcpio \
		--disable-bsdunzip --disable-xattr --disable-acl \
		--without-libb2 --without-lz4 --without-zstd --without-openssl \
		--without-expat --with-xml2 --with-zlib --with-bz2lib --with-lzma
}

# ---- data ----------------------------------------------------------------------

build_json_c() {
	gimp_cmake -DBUILD_STATIC_LIBS=OFF -DBUILD_APPS=OFF \
		-DDISABLE_WERROR=ON -DENABLE_RDRAND=OFF
}

build_json_glib() {
	gimp_meson -Dintrospection=disabled -Ddocumentation=disabled \
		-Dtests=false -Dconformance=false -Dinstalled_tests=false \
		-Dnls=disabled
}

build_libfyaml() {
	gimp_cmake -DENABLE_NETWORK=OFF -DENABLE_LIBCLANG=OFF
}

build_libxmlb() {
	gimp_meson -Dgtkdoc=false -Dintrospection=false -Dtests=false \
		-Dcli=false -Dlzma=disabled -Dzstd=disabled
}

build_appstream() {
	# The library only.  What is in the others is about appstreamcli, and
	# making it needs one that runs on this machine.
	sed -i -E "/^subdir\('(data|contrib|docs|tests)\/'\)/d" meson.build
	gimp_meson -Dstemming=false -Dsystemd=false -Dgir=false \
		-Dzstd-support=false -Dblake3-support=false \
		-Ddisplay-detection=none -Dbash-completion=false \
		-Dapidocs=false -Dinstall-docs=false -Dman=false -Dtools=false
}

build_libmypaint() {
	gimp_autotools --disable-introspection --disable-openmp \
		--disable-i18n --without-glib
}

build_mypaint_brushes() {
	gimp_begin &&
		"$toolchain/likeos-autogen.sh" &&
		make && make install DESTDIR="$gimp_root" >/dev/null && gimp_end
}

# ---- what is written into photos -----------------------------------------------

build_exiv2() {
	gimp_cmake -DEXIV2_ENABLE_INIH=OFF -DEXIV2_BUILD_EXIV2_COMMAND=OFF \
		-DBUILD_WITH_STACK_PROTECTOR=OFF -DEXIV2_ENABLE_NLS=OFF
}

build_gexiv2() {
	gimp_meson -Dintrospection=false -Dvapi=false -Dtools=false \
		-Dpython3=false
}

# ---- kinds of pictures ---------------------------------------------------------

build_openjpeg() {
	gimp_cmake -DBUILD_CODEC=OFF -DBUILD_STATIC_LIBS=OFF
}

build_poppler() {
	# Only the library for GLib programs.  Signatures in PDF files, which NSS
	# and GPGME are for, play no part in importing pages as pictures.  The
	# directory is where the package keeps poppler-data.
	gimp_cmake -DPOPPLER_DATADIR=$gimp_place/share/poppler \
		-DENABLE_UNSTABLE_API_ABI_HEADERS=OFF \
		-DBUILD_MANUAL_TESTS=OFF -DBUILD_GTK_TESTS=OFF \
		-DBUILD_QT5_TESTS=OFF -DBUILD_QT6_TESTS=OFF \
		-DBUILD_CPP_TESTS=OFF -DENABLE_BOOST=OFF -DENABLE_UTILS=OFF \
		-DENABLE_CPP=OFF -DENABLE_QT5=OFF -DENABLE_QT6=OFF \
		-DENABLE_GLIB=ON -DENABLE_GOBJECT_INTROSPECTION=OFF \
		-DENABLE_LIBCURL=OFF -DENABLE_NSS3=OFF -DENABLE_GPGME=OFF \
		-DRUN_GPERF_IF_PRESENT=OFF -DFONT_CONFIGURATION=fontconfig
}

build_poppler_data() {
	gimp_begin &&
		make install prefix=/usr DESTDIR="$gimp_root" >/dev/null &&
		sed -i "s,^poppler_datadir=.*,poppler_datadir=$gimp_place/share/poppler," \
			"$gimp_root/usr/share/pkgconfig/poppler-data.pc" &&
		gimp_end
}

build_libaom() {
	gimp_cmake -DENABLE_TESTS=OFF -DENABLE_DOCS=OFF -DENABLE_EXAMPLES=OFF \
		-DENABLE_TOOLS=OFF -DCONFIG_WEBM_IO=0 -DCONFIG_LIBYUV=0 \
		-DAOM_TARGET_CPU=x86_64
}

build_libde265() {
	gimp_cmake -DENABLE_SDL=OFF -DENABLE_ENCODER=OFF
}

build_x265() {
	# Pictures of 8, 10 and 12 bits per colour need one library each; the last
	# one contains the other two.
	tree=$dir
	for depth in 12 10; do
		main12=OFF
		[ "$depth" = 12 ] && main12=ON
		gimp_begin || return 1
		rm -rf ".likeos-$depth"
		CFLAGS="$gimp_cflags" CXXFLAGS="$gimp_cxxflags" \
		cmake -S source -B ".likeos-$depth" -G Ninja \
			-DCMAKE_TOOLCHAIN_FILE="$toolchain/likeos-toolchain.cmake" \
			-DCMAKE_BUILD_TYPE=Release -DCMAKE_C_FLAGS_RELEASE=-DNDEBUG \
			-DCMAKE_CXX_FLAGS_RELEASE=-DNDEBUG \
			-DCMAKE_CXX_STANDARD_LIBRARIES="$wide_libs" \
			-DCMAKE_POLICY_VERSION_MINIMUM=3.5 \
			-DHIGH_BIT_DEPTH=ON -DMAIN12=$main12 -DEXPORT_C_API=OFF \
			-DENABLE_SHARED=OFF -DENABLE_CLI=OFF -DENABLE_LIBNUMA=OFF &&
			cmake --build ".likeos-$depth" -j "$jobs" || return 1
	done
	gimp_cmake -S source -DCMAKE_POLICY_VERSION_MINIMUM=3.5 \
		-DENABLE_SHARED=ON -DENABLE_CLI=OFF -DENABLE_LIBNUMA=OFF \
		-DLINKED_10BIT=ON -DLINKED_12BIT=ON \
		-DEXTRA_LIB="$tree/.likeos-10/libx265.a;$tree/.likeos-12/libx265.a"
}

build_libheif() {
	gimp_cmake -DENABLE_PLUGIN_LOADING=OFF -DWITH_EXAMPLES=OFF \
		-DWITH_GDK_PIXBUF=OFF -DBUILD_DOCUMENTATION=OFF \
		-DWITH_LIBDE265=ON -DWITH_X265=ON -DWITH_AOM_DECODER=ON \
		-DWITH_AOM_ENCODER=ON -DWITH_OpenJPEG_DECODER=ON \
		-DWITH_OpenJPEG_ENCODER=ON -DWITH_DAV1D=OFF -DWITH_SvtEnc=OFF \
		-DWITH_RAV1E=OFF -DWITH_KVAZAAR=OFF -DWITH_UVG266=OFF \
		-DWITH_VVDEC=OFF -DWITH_VVENC=OFF -DWITH_X264=OFF \
		-DWITH_OpenH264_DECODER=OFF -DWITH_FFMPEG_DECODER=OFF \
		-DWITH_JPEG_DECODER=OFF -DWITH_JPEG_ENCODER=OFF \
		-DWITH_OPENJPH_ENCODER=OFF
}

build_highway() {
	gimp_cmake -DHWY_ENABLE_EXAMPLES=OFF -DHWY_ENABLE_TESTS=OFF \
		-DHWY_ENABLE_CONTRIB=OFF
}

build_libjxl() {
	gimp_cmake -DJPEGXL_ENABLE_TOOLS=OFF -DJPEGXL_ENABLE_DOXYGEN=OFF \
		-DJPEGXL_ENABLE_MANPAGES=OFF -DJPEGXL_ENABLE_BENCHMARK=OFF \
		-DJPEGXL_ENABLE_EXAMPLES=OFF -DJPEGXL_ENABLE_JNI=OFF \
		-DJPEGXL_ENABLE_SJPEG=OFF -DJPEGXL_ENABLE_OPENEXR=OFF \
		-DJPEGXL_ENABLE_SKCMS=OFF -DJPEGXL_ENABLE_TCMALLOC=OFF \
		-DJPEGXL_BUNDLE_LIBPNG=OFF -DJPEGXL_FORCE_SYSTEM_BROTLI=ON \
		-DJPEGXL_FORCE_SYSTEM_LCMS2=ON -DJPEGXL_FORCE_SYSTEM_HWY=ON
}

build_imath() {
	gimp_cmake
}

build_openexr() {
	# The old name of the same flag.
	sed -i 's/SA_NOMASK/SA_NODEFER/' src/lib/Iex/IexMathFpu.cpp
	# File names in wide characters, which only Windows has a use for.
	sed -i -e 's/^std::wstring$/#ifdef _WIN32\n&/' \
		-e '/from_bytes (filename);/{n;s/$/\n#endif/}' \
		src/lib/OpenEXR/ImfMisc.cpp
	gimp_cmake -DOPENEXR_BUILD_TOOLS=OFF -DOPENEXR_INSTALL_TOOLS=OFF \
		-DOPENEXR_BUILD_EXAMPLES=OFF -DOPENEXR_INSTALL_DOCS=OFF \
		-DOPENEXR_FORCE_INTERNAL_DEFLATE=ON \
		-DOPENEXR_FORCE_INTERNAL_OPENJPH=ON \
		-DOPENEXR_FORCE_INTERNAL_ZSTD=ON
}

# One header with all of it.  Its author makes no releases.
build_qoi() {
	gimp_begin && mkdir -p "$gimp_root/usr/include" &&
		cp qoi.h "$gimp_root/usr/include/" && gimp_end
}

# PostScript, as a library.  Fonts and start-up files are inside it.
build_ghostscript() {
	# The system's copies of these are used.
	rm -rf freetype jpeg libpng zlib openjpeg tiff brotli tesseract \
		leptonica cups/libs &&
		sed -i 's/\*-linux\*|\*-gnu)/*-linux*|*-gnu|*-likeos*)/' configure &&
		gimp_begin || return 1
	CCAUX=gcc CFLAGSAUX=-O1 CFLAGS="$gimp_cflags" LDFLAGS="$gimp_ldflags" \
	PKGCONFIG="$toolchain/likeos-pkg-config" \
	"$toolchain/likeos-autogen.sh" \
		--disable-cups --disable-dbus --disable-gtk --disable-contrib \
		--without-x --without-tesseract --without-libidn \
		--without-libpaper --without-pdftoraster --without-urf \
		--without-pcl --without-xps --without-gpdl --with-drivers=FILES &&
		make -j"$jobs" so-only &&
		cp -P sobin/libgs.so* "$gimp_root/usr/lib/" &&
		mkdir -p "$gimp_root/usr/include/ghostscript" &&
		cp psi/iapi.h psi/ierrors.h base/gserrors.h devices/gdevdsp.h \
			"$gimp_root/usr/include/ghostscript/" && gimp_end
}

# Only the names of languages and only in those GIMP speaks.  GIMP asks for them
# under the older spelling, iso_639_3.
build_iso_codes() {
	gimp_begin || return 1
	share="$gimp_root/usr/share"
	mkdir -p "$share/iso-codes/json" "$gimp_root/usr/lib/pkgconfig" &&
		cp data/iso_639-2.json data/iso_639-3.json \
			"$share/iso-codes/json/" || return 1
	for po in $(sed 's/#.*//' "$here"/gimp-[0-9]*/po/LINGUAS); do
		[ -f "iso_639-3/$po.po" ] || continue
		mkdir -p "$share/locale/$po/LC_MESSAGES" &&
			msgfmt -o "$share/locale/$po/LC_MESSAGES/iso_639_3.mo" \
				"iso_639-3/$po.po" || return 1
	done
	cat >"$gimp_root/usr/lib/pkgconfig/iso-codes.pc" <<-EOF
	prefix=/usr

	Name: iso-codes
	Description: names of languages
	Version: $version
	EOF
	gimp_end
}

# ---- GIMP's own ----------------------------------------------------------------

build_babl() {
	gimp_meson -Dwith-docs=false -Denable-gir=false -Denable-vapi=false \
		-Dgi-docgen=disabled -Drelocatable-bundle=yes -Dwith-lcms=enabled
}

build_gegl() {
	# These two come with GEGL.
	gimp_meson --force-fallback-for=libnsgif,poly2tri-c \
		-Ddocs=false -Dgtk-doc=false -Dgi-docgen=disabled \
		-Dworkshop=false -Dintrospection=false -Dvapigen=disabled \
		-Drelocatable-bundle=yes -Dparallel-tests=false \
		-Dgdk-pixbuf=enabled -Dgexiv2=enabled -Dgraphviz=disabled \
		-Djasper=disabled -Dlcms=enabled -Dlensfun=disabled \
		-Dlibraw=disabled -Dlibrsvg=enabled -Dlibspiro=disabled \
		-Dlibtiff=enabled -Dlibv4l=disabled -Dlibv4l2=disabled \
		-Dlua=disabled -Dmrg=disabled -Dmaxflow=disabled \
		-Dopenexr=enabled -Dopenmp=disabled -Dcairo=enabled \
		-Dpango=enabled -Dpangocairo=enabled -Dpoppler=enabled \
		-Dpygobject=disabled -Dsdl2=disabled -Dsdl3=disabled \
		-Dumfpack=disabled -Dwebp=enabled
}

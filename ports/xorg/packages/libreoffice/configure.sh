# LibreOffice's options.  Read by build.sh in LibreOffice's tree.
#
# Copyright (C) 2026 The LikeOS Project

# The languages of the user interface and, where there are any, the
# dictionaries.  English is what it starts in, see build.sh; the others are
# under Tools, Options, Languages and Locales.
lo_languages="en-US ar bg ca cs da de el es et fa fi fr he hi hr hu id it ja
	ko lt lv nb nl pl pt pt-BR ro ru sk sl sr sv th tr uk vi zh-CN zh-TW"

lo_configure() {
	CC="$here/libreoffice/likeos-lo-cc"
	CXX="$here/libreoffice/likeos-lo-c++"
	PKG_CONFIG="$here/libreoffice/likeos-lo-pkg-config"
	CC_FOR_BUILD=gcc CXX_FOR_BUILD=g++ PKG_CONFIG_FOR_BUILD=pkg-config
	export CC CXX PKG_CONFIG CC_FOR_BUILD CXX_FOR_BUILD PKG_CONFIG_FOR_BUILD
	unset LIKEOS_OVERLAY_SYSROOT

	# Not there, because LikeOS has nothing for it: Java, CUPS, LDAP, GnuPG,
	# Bluetooth, dconf, OpenCL, Avahi.  Updates come from likepkg.
	#
	# HarfBuzz is LibreOffice's own copy: it wants one with Graphite.
	./autogen.sh --build=x86_64-pc-linux-gnu --host=x86_64-likeos-linux-gnu \
		--prefix=/usr \
		--with-parallelism="$jobs" \
		--with-external-tar="$here/libreoffice-externals" \
		--with-vendor="The LikeOS Project" \
		--with-lang="$(echo $lo_languages)" \
		--enable-release-build --disable-symbols \
		--enable-mergelibs --disable-lto --disable-pch \
		--disable-ccache --disable-werror --disable-odk \
		--without-java --without-junit --without-doxygen \
		--without-help --without-helppack-integration \
		--disable-online-update --disable-breakpad --disable-epm \
		--enable-python=internal --enable-firebird-sdbc \
		--enable-gtk3 --disable-gtk4 --disable-qt5 --disable-qt6 \
		--disable-kf5 --disable-kf6 --disable-skia --disable-opencl \
		--enable-gstreamer-1-0 --disable-dconf --disable-cups \
		--disable-ldap --disable-gpgmepp --disable-sdremote-bluetooth \
		--disable-cve-tests --disable-atspi-tests \
		--with-myspell-dicts --without-system-dicts \
		--with-fonts --with-galleries=build --with-templates=yes \
		--without-krb5 --without-gssapi \
		--with-build-platform-configure-options=--disable-gui \
		--with-system-zlib --with-system-jpeg --with-system-libpng \
		--with-system-libtiff --with-system-libwebp \
		--with-system-lcms2 --with-system-libxml \
		--with-system-expat --with-system-icu --with-system-curl \
		--with-system-nss --with-system-openssl --with-system-cairo \
		--with-system-epoxy --with-tls=nss "$@"
}

# What the builds of GIMP and of its libraries share.  Read by ../build.sh.
#
# GIMP's libraries are for GIMP alone.  They are installed into .sysroot/gimp,
# where the other ports here do not see them, and end up inside GIMP's package.
#
# Everything is compiled against .sysroot/gimp-sysroot: the system's sysroot and
# .sysroot/gimp seen as one, made of links.  With two of them, headers that
# pkg-config names by path (-I/usr/include/gegl-0.4) would be looked for in the
# system's only.
#
# Copyright (C) 2026 The LikeOS Project

gimp_root="$overlay/gimp"
gimp_view="$overlay/gimp-sysroot"
# Where the package is on LikeOS, for the few files that need a whole path.
gimp_place=/Applications/org.gimp.gimp/current

# Links in the view to every file of a tree; the directories are real ones.
gimp_show() {
	mkdir -p "$gimp_view/usr" &&
		cp -rs --remove-destination "$1/usr/." "$gimp_view/usr/"
}

# Called at the start of each of these builds.
gimp_begin() {
	unset LIKEOS_OVERLAY_SYSROOT
	if [ ! -f "$gimp_view/.complete" ]; then
		rm -rf "$gimp_view"
		gimp_show "$LIKEOS_SYSROOT" || return 1
		[ ! -d "$gimp_root/usr" ] || gimp_show "$gimp_root" || return 1
		: >"$gimp_view/.complete"
	fi
	LIKEOS_SYSROOT="$gimp_view"
	PATH="$toolchain:$PATH"
	export LIKEOS_SYSROOT PATH

	# These libraries work through pictures: the compiler may know what
	# floorf() or memcpy() is, and use the vector unit.  The toolchain's own
	# flags, made for the C library's sake, say no to both.
	gimp_cxxflags="-fbuiltin -ftree-vectorize $(prefix_map "$dir" "$name")"
	gimp_cxxflags="$gimp_cxxflags -ffile-prefix-map=$gimp_view/usr=/usr"
	gimp_cflags="-fhosted $gimp_cxxflags"
	gimp_cxxflags="$gimp_cxxflags -include $here/wide-string.h"
	# Where the loader finds the package's own libraries depends on where a
	# file ends up in the package.  This keeps the room for it, and
	# set_runpath.py writes the directory when everything is put together.
	gimp_ldflags="-Wl,-rpath,/likeos-runpath-of-the-package -Wl,--no-undefined"
	# GIMP itself has something to put before everything else, see build.sh.
	gimp_ldflags="$gimp_ldflags ${gimp_libc:-}"
	gimp_cxxldflags="$gimp_ldflags -Wl,--exclude-libs,libwide-string.a"
}

gimp_end() {
	rm -f "$gimp_root"/usr/lib/*.la
	gimp_show "$gimp_root"
}

# gimp_meson OPTION...: configure, compile and install the tree in $dir.
gimp_meson() {
	gimp_begin || return 1
	rm -rf .likeos-build
	meson setup .likeos-build --cross-file "$toolchain/likeos-cross.ini" \
		--prefix=/usr --libdir=/usr/lib --buildtype=plain \
		--wrap-mode=nofallback -Ddefault_library=shared \
		-Dc_args="$gimp_cflags" -Dcpp_args="$gimp_cxxflags" \
		-Dc_link_args="$gimp_ldflags" \
		-Dcpp_link_args="$gimp_cxxldflags $wide_libs" "$@" &&
		meson compile -C .likeos-build -j "$jobs" &&
		DESTDIR="$gimp_root" meson install -C .likeos-build --no-rebuild \
			>/dev/null && gimp_end
}

# gimp_cmake [-S DIRECTORY] OPTION...
gimp_cmake() {
	source=.
	if [ "${1:-}" = -S ]; then
		source=$2
		shift 2
	fi
	gimp_begin || return 1
	rm -rf .likeos-build
	CFLAGS="$gimp_cflags" CXXFLAGS="$gimp_cxxflags" \
	LDFLAGS="$gimp_ldflags" \
	cmake -S "$source" -B .likeos-build -G Ninja \
		-DCMAKE_TOOLCHAIN_FILE="$toolchain/likeos-toolchain.cmake" \
		-DPKG_CONFIG_EXECUTABLE="$toolchain/likeos-pkg-config" \
		-DCMAKE_BUILD_TYPE=Release -DCMAKE_C_FLAGS_RELEASE=-DNDEBUG \
		-DCMAKE_CXX_FLAGS_RELEASE=-DNDEBUG \
		-DCMAKE_CXX_STANDARD_LIBRARIES="$wide_libs" \
		-DCMAKE_INSTALL_PREFIX=/usr -DCMAKE_INSTALL_LIBDIR=lib \
		-DCMAKE_SKIP_RPATH=ON -DBUILD_SHARED_LIBS=ON \
		-DBUILD_TESTING=OFF "$@" &&
		cmake --build .likeos-build -j "$jobs" &&
		DESTDIR="$gimp_root" cmake --install .likeos-build >/dev/null &&
		gimp_end
}

# gimp_autotools OPTION...
gimp_autotools() {
	gimp_begin || return 1
	CFLAGS="$gimp_cflags" CXXFLAGS="$gimp_cxxflags" \
	LDFLAGS="$gimp_ldflags" \
	"$toolchain/likeos-autogen.sh" "$@" &&
		make -j"$jobs" &&
		make install DESTDIR="$gimp_root" >/dev/null && gimp_end
}

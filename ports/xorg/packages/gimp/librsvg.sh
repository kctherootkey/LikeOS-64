# librsvg, and the module that lets GTK show SVG icons with it.  Read by
# ../build.sh in librsvg's tree.
#
# It is written in Rust.  Upstream's build wants cargo-c, a program that does
# three things: compile the library's C interface to an archive, link that to a
# shared library, and write a .pc file.  They are done here.
#
# The compiler is the one the Chromium port has; it is only read (see
# ../vectorcraft/build.sh, which works the same way).
#
# Copyright (C) 2026 The LikeOS Project

target=x86_64-unknown-linux-likeos
rust="$xorg/chromium/rust"
tools=$(ls -d "$xorg"/chromium/chromium-*/third_party/rust-toolchain 2>/dev/null | head -1)
if [ ! -x "$tools/bin/cargo" ]; then
	echo "librsvg: no Rust compiler for LikeOS; it comes with the" \
		"Chromium port (ports/xorg/chromium)" >&2
	return 1
fi
LIKEOS_CHROMIUM_SRC=$(dirname "$(dirname "$tools")")
CARGO_HOME="$here/.cargo"
RUSTC_BOOTSTRAP=1
export LIKEOS_CHROMIUM_SRC CARGO_HOME RUSTC_BOOTSTRAP
gimp_begin || return 1
PATH="$tools/bin:$PATH"

vendor="$dir/.likeos-vendor"
if [ ! -f "$vendor/.adapted" ]; then
	rm -rf "$vendor"
	mkdir -p "$CARGO_HOME"
	rm -f "$CARGO_HOME/config.toml"
	cargo vendor --locked --versioned-dirs "$vendor" \
		>"$dir/.likeos-vendor.toml" &&
		python3 "$here/rust/adapt_crates.py" "$vendor" \
			"$tools/lib/rustlib/src/rust/library/vendor" \
			"$CARGO_HOME" &&
		python3 -I - "$vendor" <<-'EOF' &&
		# A crate that asks its own list of systems which libraries the
		# target has, and LikeOS is not in it.
		import glob, hashlib, json, sys
		for crate in glob.glob(sys.argv[1] + "/system-deps-*"):
		    path = crate + "/src/lib.rs"
		    text = open(path).read()
		    old = "get_builtin_target_by_triple(&target)"
		    assert text.count(old) == 1
		    text = text.replace(old, "get_builtin_target_by_triple("
		                        '&target.replace("-likeos", "-musl"))')
		    open(path, "w").write(text)
		    listing = crate + "/.cargo-checksum.json"
		    sums = json.load(open(listing))
		    sums["files"]["src/lib.rs"] = hashlib.sha256(
		        text.encode()).hexdigest()
		    json.dump(sums, open(listing, "w"))
		EOF
		: >"$vendor/.adapted" || return 1
fi
mkdir -p .cargo &&
	{
		cat "$dir/.likeos-vendor.toml"
		printf '\n[net]\noffline = true\n'
	} >.cargo/likeos.toml || return 1

remap="--remap-path-prefix=$dir=/usr/src/librsvg"
remap="$remap --remap-path-prefix=$tools=/usr/src/rust"
CARGO_TARGET_DIR="$dir/.likeos-target"
CARGO_TARGET_X86_64_UNKNOWN_LINUX_LIKEOS_LINKER="$rust/likeos-rust-link"
CARGO_TARGET_X86_64_UNKNOWN_LINUX_LIKEOS_RUSTFLAGS="--cfg rustix_use_libc -L native=$LIKEOS_SYSROOT/usr/lib $remap"
CC_x86_64_unknown_linux_likeos="$toolchain/likeos-cc"
AR_x86_64_unknown_linux_likeos=ar
PKG_CONFIG_x86_64_unknown_linux_likeos="$toolchain/likeos-pkg-config"
PKG_CONFIG_ALLOW_CROSS=1
export CARGO_TARGET_DIR CARGO_TARGET_X86_64_UNKNOWN_LINUX_LIKEOS_LINKER \
	CARGO_TARGET_X86_64_UNKNOWN_LINUX_LIKEOS_RUSTFLAGS \
	CC_x86_64_unknown_linux_likeos AR_x86_64_unknown_linux_likeos \
	PKG_CONFIG_x86_64_unknown_linux_likeos PKG_CONFIG_ALLOW_CROSS
cargo --config .cargo/likeos.toml rustc --locked --release -j "$jobs" \
	-Zjson-target-spec -Zbuild-std=std,panic_unwind \
	--target "$rust/$target.json" -p librsvg-c --lib \
	--features capi,pixbuf --crate-type staticlib || return 1

# ---- the shared library ----------------------------------------------------------
major=${version%%.*}
minor=${version#*.}
minor=${minor%%.*}
headers="$gimp_root/usr/include/librsvg-2.0/librsvg"
libs="glib-2.0 gobject-2.0 gio-2.0 gdk-pixbuf-2.0 cairo cairo-gobject cairo-png
	freetype2 harfbuzz libxml-2.0 pango pangocairo pangoft2 gmodule-2.0"
mkdir -p "$headers" "$gimp_root/usr/lib/pkgconfig" \
	"$gimp_root/usr/lib/gdk-pixbuf" &&
	cp include/librsvg/rsvg.h include/librsvg/rsvg-cairo.h \
		include/librsvg/rsvg-pixbuf.h "$headers/" &&
	sed 's/@LIBRSVG_HAVE_PIXBUF@/1/' include/librsvg/rsvg-features.h.in \
		>"$headers/rsvg-features.h" &&
	sed -e "s/@LIBRSVG_MAJOR_VERSION@/$major/" \
		-e "s/@LIBRSVG_MINOR_VERSION@/$minor/" \
		-e "s/@LIBRSVG_MICRO_VERSION@/${version##*.}/" \
		-e "s/@PACKAGE_VERSION@/$version/" \
		include/librsvg/rsvg-version.h.in >"$headers/rsvg-version.h" &&
	echo '{ global: rsvg_*; librsvg_*; local: *; };' >.likeos-exports &&
	likeos-cc -shared $gimp_ldflags -Wl,-soname,librsvg-2.so.2 \
		-Wl,--gc-sections -Wl,--version-script,.likeos-exports \
		-o "$gimp_root/usr/lib/librsvg-2.so.2" -Wl,--whole-archive \
		"$CARGO_TARGET_DIR/$target/release/liblibrsvg_c.a" \
		-Wl,--no-whole-archive \
		$("$toolchain/likeos-pkg-config" --libs $libs) \
		-L"$(dirname "$(gcc -print-libgcc-file-name)")" -lgcc_eh &&
	ln -sfn librsvg-2.so.2 "$gimp_root/usr/lib/librsvg-2.so" || return 1
python3 "$here/rust/neutral_paths.py" "$gimp_root/usr/lib/librsvg-2.so.2" \
	"$root" "$dir=/usr/src/librsvg" "$CARGO_HOME=/usr/src/crates" \
	"$tools=/usr/src/rust" "$root=/usr/src" || return 1
cat >"$gimp_root/usr/lib/pkgconfig/librsvg-2.0.pc" <<EOF
prefix=/usr
includedir=\${prefix}/include
libdir=\${prefix}/lib

Name: librsvg
Description: library that renders svg files
Version: $version
Requires: glib-2.0, gio-2.0, gdk-pixbuf-2.0, cairo
Libs: -L\${libdir} -lrsvg-2
Cflags: -I\${includedir}/librsvg-2.0
EOF
gimp_end || return 1

# ---- the module of GdkPixbuf -------------------------------------------------------
# Upstream keeps the one in C beside the one in Rust, which would bring all of
# the Rust runtime along a second time.
likeos-cc $gimp_cflags $gimp_ldflags -shared -DGDK_PIXBUF_ENABLE_BACKEND \
	$("$toolchain/likeos-pkg-config" --cflags librsvg-2.0 gmodule-2.0) \
	-o "$gimp_root/usr/lib/gdk-pixbuf/libpixbufloader_svg.so" \
	gdk-pixbuf-loader/io-svg.c \
	$("$toolchain/likeos-pkg-config" --libs librsvg-2.0) || return 1

python3 "$here/rust/licenses.py" "$vendor" "$dir/.likeos-licenses.txt" \
	--tree "$dir" --target "$rust/$target.json" --package librsvg-c &&
	gimp_end

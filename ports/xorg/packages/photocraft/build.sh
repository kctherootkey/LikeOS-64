#!/bin/sh
# Compile PhotoCraft for LikeOS and install it into the overlay sysroot.
#
# Called by ../build.sh in PhotoCraft's unpacked tree; not meant to be run by
# hand.  PhotoCraft is a Rust program with several hundred crates.  Which ones,
# to the byte, its Cargo.lock says, so they are not in packages.list: cargo
# fetches them once into .cargo here and checks them against that file.
#
# The compiler is the one the Chromium port has for its own Rust parts.  It is
# only read: the crates, the changes to them and everything compiled are here.
#
# Environment, from ../build.sh: LIKEOS_SYSROOT, LIKEOS_OVERLAY_SYSROOT,
# LIKEOS_TOOLCHAIN.  And:
#   PHOTOCRAFT_LTO     link-time optimisation: thin (across all crates, as in
#                     upstream's releases; for a machine with 12 GB), false
#                     (within each crate: for one with less), fat, off
#   PHOTOCRAFT_JOBS    compile jobs
#   PHOTOCRAFT_HOST=1  compile for this machine instead, for the tests
#                     (host/test-photocraft.sh); installs nothing
#
# Copyright (C) 2026 The LikeOS Project

set -eu

here=$(cd "$(dirname "$0")" && pwd)
port=$(cd "$here/.." && pwd)
root=$(cd "$here/../../../.." && pwd)
tree=$(pwd)
target=x86_64-unknown-linux-likeos
rust="$root/ports/xorg/chromium/rust"

toolchain=$(ls -d "$root"/ports/xorg/chromium/chromium-*/third_party/rust-toolchain 2>/dev/null | head -1)
if [ ! -x "$toolchain/bin/cargo" ]; then
	echo "photocraft: no Rust compiler for LikeOS; it comes with the" \
		"Chromium port (ports/xorg/chromium)" >&2
	exit 1
fi
LIKEOS_CHROMIUM_SRC=$(dirname "$(dirname "$toolchain")")
export LIKEOS_CHROMIUM_SRC

# What upstream's own release is built with.
fonts=$(ls -d "$port"/fonts-photocraft-*/ | head -1)
i18n=$(ls -d "$port"/i18n-photocraft-*/ | head -1)
export CRAFT_FONTS_DIR="${fonts%/}" CRAFT_FONTS_REQUIRED=1
export CRAFT_I18N_DIR="${i18n%/}" CRAFT_I18N_REQUIRED=1
# The commit the release was made from, for About.
PHOTOCRAFT_BUILD_SHA=$(gzip -dc "$port/$(basename "$tree").tar.gz" |
	git get-tar-commit-id) || PHOTOCRAFT_BUILD_SHA=
[ -z "$PHOTOCRAFT_BUILD_SHA" ] || export PHOTOCRAFT_BUILD_SHA

export PATH="$toolchain/bin:$PATH"
export CARGO_HOME="$port/.cargo"
# -Zbuild-std and a target from a file are for the nightly compiler only.
export RUSTC_BOOTSTRAP=1

# ---- the crates --------------------------------------------------------------
vendor="$tree/.likeos-vendor"
if [ ! -f "$vendor/.photocraft-adapted" ]; then
	rm -rf "$vendor"
	mkdir -p "$CARGO_HOME"
	rm -f "$CARGO_HOME/config.toml"
	python3 "$here/adapt.py" --one-of-each "$tree"
	cargo vendor --locked --versioned-dirs "$vendor" >"$tree/.likeos-vendor.toml"
	python3 "$port/rust/adapt_crates.py" "$vendor" \
		"$toolchain/lib/rustlib/src/rust/library/vendor" "$CARGO_HOME"
	python3 "$here/adapt.py" "$tree" "$vendor"
fi
mkdir -p .cargo
{
	cat "$tree/.likeos-vendor.toml"
	printf '\n[net]\noffline = true\n'
	# In one piece, as upstream compiles it, the user interface alone takes more
	# than seven gigabytes, and in the sixteen its sisters have still too much for
	# a machine with twelve.  Link-time optimisation joins the pieces again.
	printf '\n[profile.release.package.photocraft-ui-egui]\ncodegen-units = 64\n'
} >.cargo/likeos.toml

# ---- compile -----------------------------------------------------------------
jobs=${PHOTOCRAFT_JOBS:-}
if [ -z "$jobs" ]; then
	# A compiler on one of the large crates takes up to four gigabytes, cargo
	# itself almost one.  Memory that runs out costs far more than a job less.
	memkb=$(awk '/^MemAvailable:/{print $2}' /proc/meminfo)
	jobs=$(((memkb / 1024 - 1000) / 4000))
	[ "$jobs" -gt "$(nproc)" ] && jobs=$(nproc)
	[ "$jobs" -lt 1 ] && jobs=1
fi
export CARGO_PROFILE_RELEASE_LTO="${PHOTOCRAFT_LTO:-thin}"
# No paths of the build machine in the programs.
remap="--remap-path-prefix=$tree=/usr/src/photocraft --remap-path-prefix=$toolchain=/usr/src/rust"

if [ "${PHOTOCRAFT_HOST:-0}" = 1 ]; then
	export CARGO_TARGET_DIR="$tree/.likeos-host"
	exec cargo --config .cargo/likeos.toml build --locked --release \
		-j "$jobs" -p photocraft -p photocraft-cli
fi

export CARGO_TARGET_DIR="$tree/.likeos-target"
export CARGO_TARGET_X86_64_UNKNOWN_LINUX_LIKEOS_LINKER="$rust/likeos-rust-link"
export CARGO_TARGET_X86_64_UNKNOWN_LINUX_LIKEOS_RUSTFLAGS="--cfg rustix_use_libc $remap"
export CC_x86_64_unknown_linux_likeos="$LIKEOS_TOOLCHAIN/likeos-cc"
export CXX_x86_64_unknown_linux_likeos="$LIKEOS_TOOLCHAIN/likeos-c++"
export AR_x86_64_unknown_linux_likeos=ar
export PKG_CONFIG_x86_64_unknown_linux_likeos="$LIKEOS_TOOLCHAIN/likeos-pkg-config"
export PKG_CONFIG_ALLOW_CROSS=1
cargo --config .cargo/likeos.toml build --locked --release \
	-Zjson-target-spec -Zbuild-std=std,panic_unwind \
	--target "$rust/$target.json" -j "$jobs" -p photocraft -p photocraft-cli
out="$CARGO_TARGET_DIR/$target/release"

flags=$("$LIKEOS_TOOLCHAIN/likeos-pkg-config" --cflags --libs \
	gtk+-3.0 gio-unix-2.0 x11)
"$LIKEOS_TOOLCHAIN/likeos-cc" -O2 -Wall -Wextra -Werror \
	-ffile-prefix-map="$here=/usr/src/photocraft" \
	-o "$out/photocraft-desktop" "$here/desktop-helper.c" $flags

# ---- install -----------------------------------------------------------------
dest="$LIKEOS_OVERLAY_SYSROOT/usr"
doc="$dest/share/doc/photocraft"
mkdir -p "$dest/bin"
for program in photocraft photocraft-cli photocraft-desktop; do
	install -m 755 "$out/$program" "$dest/bin/"
	python3 "$port/rust/neutral_paths.py" "$dest/bin/$program" "$root" \
		"$tree=/usr/src/photocraft" "$CARGO_HOME=/usr/src/crates" \
		"$toolchain=/usr/src/rust" "$root=/usr/src"
	python3 "$port/rust/join_segments.py" "$dest/bin/$program"
done
rm -rf "$doc"
mkdir -p "$doc"
cp LICENSE-MIT LICENSE-APACHE NOTICE ATTRIBUTION.md "$doc/"
cp -R licenses "$doc/"
for f in "$CRAFT_FONTS_DIR"/fonts/*/OFL.txt; do
	cp "$f" "$doc/OFL-$(basename "$(dirname "$f")").txt"
done
cp assets/fonts/OFL-*.txt "$doc/"
python3 "$port/rust/licenses.py" "$vendor" "$doc/THIRD-PARTY.txt" \
	--tree "$tree" --target "$rust/$target.json" --package photocraft \
	--package photocraft-cli

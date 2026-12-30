#!/bin/sh
# Make what Thunderbird's build needs and this machine may not have, in
# .sysroot/thunderbird-tools: cbindgen, a Rust compiler that knows LikeOS, and
# the C library for the parts that are compiled to WebAssembly first.
# Called by build.sh.
#
# Copyright (C) 2026 The LikeOS Project
set -eu

here=$(cd "$(dirname "$0")" && pwd)
port=$(cd "$here/.." && pwd)
root=$(cd "$port/../../.." && pwd)
tools=$port/.sysroot/thunderbird-tools
target=x86_64-unknown-linux-likeos
rust=$root/ports/xorg/chromium/rust
toolchain=$LIKEOS_CHROMIUM_SRC/third_party/rust-toolchain
llvm=$LIKEOS_CHROMIUM_SRC/third_party/llvm-build/Release+Asserts
jobs=${LIKEOS_PACKAGES_JOBS:-4}

cbindgen=0.29.4
wasi=34

export CARGO_HOME="$port/.cargo"
mkdir -p "$tools/bin" "$tools/dl"

# ---- cbindgen ----------------------------------------------------------------
case $("$tools/bin/cbindgen" --version 2>/dev/null) in
"cbindgen $cbindgen") ;;
*)
	PATH="$toolchain/bin:$PATH" cargo install cbindgen --version $cbindgen \
		--locked --force -j "$jobs" --root "$tools"
	;;
esac

# ---- Rust --------------------------------------------------------------------
# The compiler of the Chromium port, which is only read, with the standard
# library compiled for LikeOS beside the one for this machine.  A directory of
# links, and in it the target's description where the compiler looks for it.
made=$tools/rust
stamp=$({
	cat "$rust/$target.json" "$rust/likeos-rust-link" "$here/tools.sh"
	"$toolchain/bin/rustc" --version --verbose
} | sha256sum)
if [ "$(cat "$made/.made" 2>/dev/null)" != "$stamp" ]; then
	rm -rf "$made" "$tools/std"
	mkdir -p "$made/bin" "$made/lib/rustlib/$target/lib" "$tools/std/src"
	for f in "$toolchain"/lib/*; do
		[ "${f##*/}" = rustlib ] || ln -s "$f" "$made/lib/"
	done
	for f in "$toolchain"/lib/rustlib/*; do
		ln -s "$f" "$made/lib/rustlib/"
	done
	cp "$rust/$target.json" "$made/lib/rustlib/$target/target.json"
	# The compiler finds its directory by its own name: say it instead.
	for program in rustc rustdoc; do
		cat >"$made/bin/$program" <<-SH
		#!/bin/sh
		# Made by ports/xorg/packages/thunderbird/tools.sh.
		export RUSTC_BOOTSTRAP=1
		for a; do
			case \$a in
			$target | --target=$target)
				set -- "\$@" -Zunstable-options; break ;;
			esac
		done
		exec "$toolchain/bin/$program" --sysroot "$made" "\$@"
		SH
		chmod 755 "$made/bin/$program"
	done
	ln -s "$toolchain/bin/cargo" "$made/bin/cargo"
	cat >"$tools/std/Cargo.toml" <<-'TOML'
	[package]
	name = "std-for-likeos"
	version = "0.0.0"
	edition = "2021"
	[lib]
	path = "src/lib.rs"
	[profile.release]
	opt-level = 3
	codegen-units = 1
	TOML
	: >"$tools/std/src/lib.rs"
	(
		cd "$tools/std"
		PATH="$made/bin:$PATH" RUSTC_BOOTSTRAP=1 RUSTC="$made/bin/rustc" \
		RUSTFLAGS="-Cembed-bitcode=yes --remap-path-prefix=$toolchain=/usr/src/rust --remap-path-prefix=$CARGO_HOME=/usr/src/crates" \
			cargo build --release -j "$jobs" \
			-Zbuild-std=std,panic_abort,panic_unwind,proc_macro \
			--config 'source.crates-io.replace-with="toolchain"' \
			--config "source.toolchain.directory=\"$toolchain/lib/rustlib/src/rust/library/vendor\"" \
			--target $target
	)
	find "$tools/std/target/$target/release" -name 'lib*-*.r*' \
		-exec cp {} "$made/lib/rustlib/$target/lib/" \;
	rm -f "$made/lib/rustlib/$target/lib"/libstd_for_likeos*
	rm -rf "$tools/std"
	printf '%s\n' "$stamp" >"$made/.made"
fi

# ---- WebAssembly -------------------------------------------------------------
if [ ! -f "$tools/wasi-$wasi/.made" ]; then
	site=https://github.com/WebAssembly/wasi-sdk/releases/download
	for file in wasi-sysroot-$wasi.0.tar.gz libclang_rt-$wasi.0.tar.gz; do
		[ -f "$tools/dl/$file" ] || {
			curl -fsSL -o "$tools/dl/$file.part" \
				"$site/wasi-sdk-$wasi/$file"
			mv "$tools/dl/$file.part" "$tools/dl/$file"
		}
	done
	(cd "$tools/dl" && sha256sum -c --quiet "$here/wasi.sha256")
	rm -rf "$tools/wasi-$wasi"
	mkdir -p "$tools/wasi-$wasi/sysroot"
	tar -xzf "$tools/dl/wasi-sysroot-$wasi.0.tar.gz" --strip-components=1 \
		-C "$tools/wasi-$wasi/sysroot" --wildcards '*/wasm32-wasip1' \
		'*/include/c++*' --exclude '*/experimental-*'
	tar -xzf "$tools/dl/libclang_rt-$wasi.0.tar.gz" --strip-components=1 \
		-C "$tools/wasi-$wasi" --wildcards '*/wasm32-unknown-wasi*'
	touch "$tools/wasi-$wasi/.made"
fi

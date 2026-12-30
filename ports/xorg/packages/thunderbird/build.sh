#!/bin/sh
# Compile Thunderbird for LikeOS and put its package's tree together in
# .sysroot/thunderbird-package.  Called by ../build.sh in Thunderbird's tree.
#
#   LIKEOS_KEEP_TREE=1  continue a build that stopped
#   TB_STEP=configure   stop after configuring
#   TB_STEP=TARGET      make only this in the build directory
#   TB_KEEP_GOING=1     do not stop at the first error
#
# The compilers are those of the Chromium port (ports/xorg/chromium), which
# has to be unpacked: clang and lld, Rust, and Node.js, which runs scripts of
# the build.  They are only read.
#
# Copyright (C) 2026 The LikeOS Project
set -eu

here=$(cd "$(dirname "$0")" && pwd)
port=$(cd "$here/.." && pwd)
root=$(cd "$port/../../.." && pwd)
source=$(pwd)
[ -d "$source/comm/mail" ] ||
	{ echo "not Thunderbird's tree: $source" >&2; exit 1; }

LIKEOS_CHROMIUM_SRC=$(ls -d "$root"/ports/xorg/chromium/chromium-*/third_party/rust-toolchain 2>/dev/null | head -1)
LIKEOS_CHROMIUM_SRC=${LIKEOS_CHROMIUM_SRC%/third_party/rust-toolchain}
[ -n "$LIKEOS_CHROMIUM_SRC" ] || {
	echo "thunderbird: the compilers come with the Chromium port" \
		"(ports/xorg/chromium)" >&2
	exit 1
}
export LIKEOS_CHROMIUM_SRC
export LIKEOS_SYSROOT="${LIKEOS_SYSROOT:-$root/build/xorg-sysroot}"
unset LIKEOS_OVERLAY_SYSROOT
llvm=$LIKEOS_CHROMIUM_SRC/third_party/llvm-build/Release+Asserts
node=$LIKEOS_CHROMIUM_SRC/third_party/node/linux/node-linux-x64/bin

# One compiler on one of the large files takes up to a gigabyte and a half.
jobs=${LIKEOS_PACKAGES_JOBS:-}
if [ -z "$jobs" ]; then
	memkb=$(awk '/^MemAvailable:/{print $2}' /proc/meminfo)
	jobs=$(((memkb / 1024 - 1500) / 1000))
	[ "$jobs" -gt "$(nproc)" ] && jobs=$(nproc)
	[ "$jobs" -lt 1 ] && jobs=1
fi

TB_TOOLS=$port/.sysroot/thunderbird-tools
TB_OBJ=$source/.likeos-build
export TB_TOOLS TB_OBJ
LIKEOS_PACKAGES_JOBS=$jobs "$here/tools.sh"
python3 "$here/adapt.py" "$source" \
	"$LIKEOS_CHROMIUM_SRC/third_party/rust-toolchain/lib/rustlib/src/rust/library/vendor"

# ---- the compilers -----------------------------------------------------------
export PATH="$TB_TOOLS/bin:$TB_TOOLS/rust/bin:$node:$PATH"
export CC="$here/likeos-tb-cc" CXX="$here/likeos-tb-c++"
export HOST_CC="$llvm/bin/clang" HOST_CXX="$llvm/bin/clang++"
export AR="$llvm/bin/llvm-ar" NM="$llvm/bin/llvm-nm"
export RANLIB=true STRIP="$llvm/bin/llvm-strip"
export OBJCOPY="$llvm/bin/llvm-objcopy" READELF="$llvm/bin/llvm-readelf"
export LLVM_PROFDATA=true
export PKG_CONFIG="$root/ports/xorg/toolchain/likeos-pkg-config"
export RUSTC="$TB_TOOLS/rust/bin/rustc" CARGO="$TB_TOOLS/rust/bin/cargo"
export RUSTDOC="$TB_TOOLS/rust/bin/rustdoc"
export LIKEOS_RUST_TARGET=x86_64-unknown-linux-likeos
export CBINDGEN="$TB_TOOLS/bin/cbindgen" NODEJS="$node/node"
# The parts that become WebAssembly first; the compiler's own helpers for that
# are not where this clang looks.
export WASM_CC="$here/likeos-tb-wasm-cc" WASM_CXX="$here/likeos-tb-wasm-c++"

# bindgen reads the headers with libclang, without the wrapper's help.
export TB_LIBCLANG="$LIKEOS_CHROMIUM_SRC/third_party/rust-toolchain/lib"
resource=$(ls -d "$llvm"/lib/clang/*/)
cxx=$(ls -d "$LIKEOS_SYSROOT"/usr/include/c++/*/ | tail -1)
config=$(dirname "$(dirname "$(ls "$cxx"*/bits/c++config.h)")")
BINDGEN_CFLAGS="--target=x86_64-unknown-linux --sysroot=$LIKEOS_SYSROOT"
BINDGEN_CFLAGS="$BINDGEN_CFLAGS -nostdlibinc -D__LIKEOS__"
for dir in "${resource}include" "${cxx%/}" "$config" \
	"$LIKEOS_SYSROOT/usr/include" "$root/user/lib/libc/include"; do
	BINDGEN_CFLAGS="$BINDGEN_CFLAGS -isystem $dir"
done
export BINDGEN_CFLAGS

# ---- mach --------------------------------------------------------------------
export MOZCONFIG="$here/mozconfig"
export MOZBUILD_STATE_PATH="$TB_TOOLS/mozbuild"
export MACH_BUILD_PYTHON_NATIVE_PACKAGE_SOURCE=none
export MOZ_NOSPAM=1 MOZ_OBJDIR="$TB_OBJ"
# The day of the release: the same in every build.
MOZ_BUILD_DATE=$(date -u -r comm/mail/config/version.txt +%Y%m%d%H%M%S)
export MOZ_BUILD_DATE
export CARGO_HOME="$port/.cargo"
# The tree is not a checkout; do not find LikeOS's.
export GIT_CEILING_DIRECTORIES="$port"
mkdir -p "$MOZBUILD_STATE_PATH"

[ -n "${LIKEOS_KEEP_TREE:-}" ] && [ -f "$TB_OBJ/config.status" ] &&
	[ ! "$here/mozconfig" -nt "$TB_OBJ/config.status" ] ||
	./mach configure
case ${TB_STEP:-} in
configure) exit 0 ;;
'')
	# The parts in Rust first and with fewer of them at once: the largest take
	# four gigabytes each, where a file in C++ takes less than one.
	./mach build -j"$jobs" pre-export
	./mach build -j"$jobs" export
	rust=$(($(awk '/^MemTotal/ { print $2 }' /proc/meminfo) / 1024 / 6000))
	[ "$rust" -gt "$jobs" ] && rust=$jobs
	[ "$rust" -lt 1 ] && rust=1
	./mach build -j"$rust" ${TB_KEEP_GOING:+--keep-going} \
		comm/rust/gkrust/target-objects || [ -n "${TB_KEEP_GOING:-}" ]
	./mach build -j"$jobs" ${TB_KEEP_GOING:+--keep-going}
	;;
*) exec ./mach build -j"$jobs" "$TB_STEP" ;;
esac

LIKEOS_PACKAGES_JOBS=$jobs "$here/libotr.sh" "$source" "$TB_TOOLS/libotr"
sh "$here/package.sh" "$source" "$port/.sysroot/thunderbird-package"

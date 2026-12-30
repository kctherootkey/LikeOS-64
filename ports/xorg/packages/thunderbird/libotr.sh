#!/bin/sh
# Compile libotr, for encrypted chats, with the libraries it needs inside.
# Mozilla makes it apart from Thunderbird too; the sources are in its tree.
#
#   libotr.sh SOURCE OUT     OUT/libotr.so is made unless it is there already
#
# Environment: CC and the others of build.sh
#
# Copyright (C) 2026 The LikeOS Project
set -eu

here=$(cd "$(dirname "$0")" && pwd)
source=$1/comm/third_party
out=$2
jobs=${LIKEOS_PACKAGES_JOBS:-4}

stamp=$(cat "$0" "$here/likeos-tb-cc" "$source"/README.libotr \
	"$source"/README.libgcrypt "$source"/README.libgpg-error | sha256sum)
[ "$(cat "$out/.made" 2>/dev/null)" != "$stamp" ] || exit 0

rm -rf "$out"
mkdir -p "$out/build"
prefix=$out/prefix
cd "$out/build"
cp -a "$source/libgpg-error" "$source/libgcrypt" "$source/libotr" .
# Nothing is newer than anything else: the generated files are kept.
find . -type f -exec touch -r "$source/README.libotr" {} +

flags="--build=x86_64-pc-linux-gnu --host=x86_64-unknown-linux-gnu --prefix=$prefix"
export CFLAGS="-O2 -fPIC -ffile-prefix-map=$out=/usr/src"
export CC_FOR_BUILD="$HOST_CC" CPPFLAGS="-I$prefix/include"
unset GPG_ERROR_CONFIG || :

cd "$out/build/libgpg-error"
# shellcheck disable=SC2086 # a list
./configure $flags --enable-static --disable-shared --disable-tests \
	--disable-doc --disable-nls --with-pic
# configure has measured LikeOS's mutex; the file that is there is another one's.
cp src/lock-obj-pub.native.h src/syscfg/lock-obj-pub.x86_64-unknown-linux-gnu.h
make -j"$jobs" -C src code-to-errno.h code-from-errno.h gpg-error.h
make -j"$jobs" -C src libgpg-error.la
make -C src install-nodist_includeHEADERS install-pkgconfigDATA \
	install-m4dataDATA install-binSCRIPTS install-libLTLIBRARIES

cd "$out/build/libgcrypt"
# shellcheck disable=SC2086 # a list
./configure $flags --enable-static --disable-shared --disable-doc --with-pic \
	--with-libgpg-error-prefix="$prefix"
for part in cipher/libcipher random/librandom mpi/libmpi compat/libcompat \
	src/libgcrypt; do
	make -j"$jobs" -C "${part%/*}" "${part#*/}.la"
done
make -C src install-nodist_includeHEADERS install-m4dataDATA \
	install-binSCRIPTS install-libLTLIBRARIES

cd "$out/build/libotr"
# shellcheck disable=SC2086 # a list
./configure $flags --enable-shared --with-pic --with-libgcrypt-prefix="$prefix"
make -j"$jobs" -C src
"$CC" -shared -Wl,-soname,libotr.so -Wl,-z,defs -o "$out/libotr.so" \
	src/.libs/*.o "$prefix/lib/libgcrypt.a" "$prefix/lib/libgpg-error.a"
"$STRIP" "$out/libotr.so"

rm -rf "$out/build" "$prefix"
printf '%s\n' "$stamp" >"$out/.made"

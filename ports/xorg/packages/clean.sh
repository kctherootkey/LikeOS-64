#!/bin/sh
# Return ports/xorg/packages/ to its checked-in state.
#
# The X.Org port's clean.sh removes the source trees, stamps and logs; the
# overlay sysroot is this port's own, so it goes here.
#
# Usage:  ./clean.sh [-a]               (-a also removes the downloaded tarballs)
#
# Copyright (C) 2026 The LikeOS Project

here=$(cd "$(dirname "$0")" && pwd)
rm -rf "$here/.sysroot"
# The Rust crates cargo fetched and LibreOffice's archives are downloads like
# the tarballs.
case " $* " in
*" -a "*) rm -rf "$here/.cargo" "$here/libreoffice-externals" ;;
esac
exec env LIKEOS_PORT_DIR="$here" "$here/../clean.sh" "$@"

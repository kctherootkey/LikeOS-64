#!/bin/sh
# Return ports/xorg/ to its checked-in state.
#
# Unlike the other ports, the source trees here are NOT in the repository: they
# are unpacked from tarballs by unpack.sh, so cleaning means deleting them
# outright rather than running each package's own clean rule.  Forty-seven
# `make distclean` invocations would also be slower and less thorough -- a
# half-configured tree that no longer has a Makefile cannot clean itself.
#
# The TARBALLS are kept.  They are the sources for this port, in the same sense
# that the checked-in trees are the sources for the others, and re-downloading
# forty-seven of them to rebuild would make `make distclean && make` need a
# network connection.  Pass -a to remove those too.
#
# packages/ is left alone: what is built there is not on the image, and `make
# packages clean' runs its own clean.sh.
#
# Usage:
#   clean.sh      remove unpacked trees, stamps, logs, sysroot and host tools
#   clean.sh -a   also remove the downloaded tarballs
#
# Copyright (C) 2026 The LikeOS Project

set -u

here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
SYSROOT="${LIKEOS_SYSROOT:-$root/build/xorg-sysroot}"
HOSTTOOLS="$here/.hosttools"

# Which package set to clean; see the comment in build.sh.  A sub-port cleans
# its own trees and leaves the sysroot alone: the two share it, and removing it
# from under the X.Org port would turn "rebuild GTK" into "rebuild everything".
port=$(cd "${LIKEOS_PORT_DIR:-$here}" && pwd)
sub=0
[ "$port" = "$here" ] || sub=1

all=0
aflag=""
if [ "${1:-}" = "-a" ]; then
	all=1
	aflag="-a"
fi

# Clean the sub-ports first, while this directory still exists to find them in.
# Each is invoked through its own wrapper, which knows which directory it is.
if [ "$sub" = 0 ]; then
	for c in "$here"/*/clean.sh; do
		[ -x "$c" ] || continue
		case $c in */packages/clean.sh) continue ;; esac
		"$c" $aflag
	done
fi

# Every directory here is an unpacked tarball EXCEPT the ones that are part of
# the port itself.  Listing what to keep rather than what to delete is the safe
# direction: a package added later is cleaned without anyone remembering to
# update this, whereas a new port file left off a delete-list is destroyed.
#
# A directory holding a packages.list is a sub-port, not an unpacked tarball --
# it was just cleaned by its own script above, and deleting it here would take
# its manifest, patches and tarballs with it.
n=0
for d in "$port"/*/; do
	[ -d "$d" ] || continue
	case "$(basename "$d")" in
	toolchain | patches | .stamps | .logs) continue ;;
	# egl-headers/ and egl-stub/ are ours too, and neither is recoverable
	# from a tarball in this directory: the headers are Khronos files
	# vendored out of WebKitGTK's bundled ANGLE and the stub is generated
	# from libepoxy's EGL registry (import-egl-headers.sh records both).
	# Left off this list they were deleted by `make distclean', and the
	# next build stopped in import-egl-headers.sh with
	#
	#     cp: cannot stat '.../egl-headers/EGL/eglplatform.h'
	#
	# which names a missing file and not the clean that removed it.
	egl-headers | egl-stub) continue ;;
	# man/ holds manual pages the port WRITES, for programs that publish
	# none of their own (Mousepad).  Like patches/ it is ours and no tarball
	# can put it back -- and losing it is quiet: the next build simply
	# produces an image with one page missing.
	man) continue ;;
	# rust/ (Chromium) holds the Rust target definition for LikeOS and its
	# linker wrapper: checked in, written here, in no tarball.
	rust) continue ;;
	# The archives LibreOffice's build downloads (packages/): sources like
	# the tarballs.
	libreoffice-externals) continue ;;
	esac
	[ -f "$d/packages.list" ] && continue
	# A directory with the name of a package and no version is what the port
	# has of its own for it (packages/gimp): checked in, in no tarball.
	if [ -f "$port/packages.list" ] &&
		awk -v d="$(basename "$d")" '$1 !~ /^#/ && $2 == d { f = 1 }
			END { exit !f }' "$port/packages.list"; then
		continue
	fi
	# In-tree packages ("in-tree" as the source in packages.list) are
	# checked-in source: keep the tree, remove only the build directories
	# build.sh made inside it.
	if [ -f "$port/packages.list" ] &&
		awk -v d="$(basename "$d")" '$1 !~ /^#/ && $4 == "in-tree" &&
			$2 "-" $3 == d { f = 1 } END { exit !f }' \
			"$port/packages.list"; then
		rm -rf "$d.likeos-build" "$d.likeos-host"
		continue
	fi
	rm -rf "$d"
	n=$((n + 1))
done

# .rust-work/ (Chromium) is the scratch area of the Rust target work: a
# cargo home and proof crates, all of it rebuilt on demand.  .pristine/ stays:
# it holds the unpatched originals patchwork.sh diffs against, and a fresh
# unpack is already patched, so they could not be taken from it again.
rm -rf "$port/.stamps" "$port/.logs" "$port/.rust-work"

# The sysroot and the host-tool prefix are shared by both package sets, so only
# the top-level clean removes them.
#
# $HOSTTOOLS is a dot-directory, so the loop above never saw it and it outlived
# every clean: 200MB of build-machine binaries still sitting there after the
# .stamps recording what is in them are gone.  It holds two different things,
# though, and only one of them is this port's to delete:
#
#   built HERE, by ports-xorg and ports-gtk3 -- the native GLib and intltool
#   that packages above them run during their own build.  Derived,
#   rebuilt by the next `make`, and removed with the stamps that describe them.
#
#   installed by `make deps` -- venv/, holding a meson newer than the apt one
#   on distributions that ship below MESON_MIN_VERSION, and bin/meson pointing
#   into it.  A build DEPENDENCY, in the same class as the apt packages deps
#   installs, which distclean does not uninstall either.  Kept, because
#   ports-gtk3 only checks meson and stops with "run make deps" if it is too
#   old -- deleting the venv would make `make distclean && make` fail there,
#   after rebuilding the whole X.Org port, on exactly the machines that needed
#   the venv in the first place.
#
# Where deps never ran, nothing is kept and the prefix goes with everything
# else: the rmdirs below take it once it is empty.
if [ "$sub" = 0 ]; then
	rm -rf "$SYSROOT"
	for e in "$HOSTTOOLS"/*; do
		[ -e "$e" ] || [ -L "$e" ] || continue
		case "${e##*/}" in
		venv) continue ;;
		bin) continue ;;
		esac
		rm -rf "$e"
	done
	# bin/ is the one directory holding both halves: the programs the ports
	# installed, beside the meson symlink deps put there.
	for e in "$HOSTTOOLS"/bin/*; do
		[ -e "$e" ] || [ -L "$e" ] || continue
		[ "${e##*/}" = meson ] && continue
		rm -rf "$e"
	done
	rmdir "$HOSTTOOLS/bin" "$HOSTTOOLS" 2>/dev/null
fi

label="ports/${port#"$root"/ports/}"
also="the sysroot and host tools"
[ "$sub" = 1 ] && also="stamps (the shared sysroot is kept)"
if [ "$all" = 1 ]; then
	rm -f "$port"/*.tar.* "$port/checksums.sha256"
	echo "$label: removed $n source trees, $also, and the tarballs"
else
	echo "$label: removed $n source trees, $also (tarballs kept)"
fi

exit 0

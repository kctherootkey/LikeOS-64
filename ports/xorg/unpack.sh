#!/bin/sh
# Unpack the fetched tarballs into predictable directory names.
#
# The three sources fetch.sh uses do not agree on what a tarball unpacks to:
#
#   x.org / Debian   ->  <name>-<version>/          (what everything expects)
#   GitLab tag       ->  <project>-<name>-<version>/  e.g. macros-util-macros-1.20.2
#
# and the project name is not derivable from the package name (util-macros
# lives in a repo called "macros", font-misc-misc in "misc-misc").  Rather than
# teach every package's build about that, normalise here: after this runs,
# ports/xorg/<name>-<version>/ exists no matter where the bytes came from.
#
# A GitLab export also has no configure script; likeos-autogen.sh notices that
# and runs autogen.sh first, so nothing downstream has to care.
#
# Usage:  ./unpack.sh [package ...]      (no arguments = everything)
#
# Copyright (C) 2026 The LikeOS Project

set -u

here=$(cd "$(dirname "$0")" && pwd)
# Which package set to unpack; see the comment in build.sh.  Tarballs, source
# trees and patches all live beside the manifest that names them.
port=$(cd "${LIKEOS_PORT_DIR:-$here}" && pwd)
list="$port/packages.list"

want=$*
done_n=0
fail_n=0

while read -r section name version deb repo rest; do
	case "$section" in
	'' | '#'*) continue ;;
	esac
	[ -n "${want}" ] && case " $want " in *" $name "*) ;; *) continue ;; esac

	# An in-tree package (see fetch.sh) is already a source tree, and never
	# patched: it is our own code, changed in place.
	if [ "${deb:-}" = "in-tree" ]; then
		if [ -d "$port/$name-$version" ]; then
			echo "  have $name-$version/  (in-tree)"
			done_n=$((done_n + 1))
		else
			echo "  FAIL $name-$version (in-tree source missing)" >&2
			fail_n=$((fail_n + 1))
		fi
		continue
	fi

	# Take whatever version is actually on disk rather than insisting on the
	# pinned one: when the x.org archive is unreachable the Debian fallback
	# often supplies an older release, and the tree should still be
	# unpacked and built.  fetch.sh reports which version it took.
	tarball=""
	for cand in "$port/$name-"*.tar.xz "$port/$name-"*.tar.gz \
		"$port/$name-"*.tar.bz2 "$port/$name-"*.zip \
		"$port/$name-"*.ttf; do
		[ -f "$cand" ] || continue
		tarball="$cand"
		break
	done
	if [ -z "$tarball" ]; then
		echo "  MISS $name (no tarball; run fetch.sh first)" >&2
		fail_n=$((fail_n + 1))
		continue
	fi

	# Recover the version from the filename so the directory matches the
	# tarball rather than the pin.
	base=$(basename "$tarball")
	have_ver=$(printf '%s' "$base" |
		sed "s/^$name-//; s/\.tar\..*$//; s/\.zip$//; s/\.ttf$//")
	dest="$port/$name-$have_ver"
	if [ -d "$dest" ]; then
		echo "  have $name-$have_ver/"
		done_n=$((done_n + 1))
		continue
	fi

	tmp="$port/.unpack.$$"
	rm -rf "$tmp"
	mkdir -p "$tmp"
	case "$base" in
	*.zip)
		# A zip, for the one upstream that publishes nothing else: the
		# SCOWL hunspell dictionaries.  Its members sit at the archive
		# root rather than under a directory, so the directory that every
		# other source arrives with is created here and the members are
		# extracted straight into it.
		if ! command -v unzip >/dev/null 2>&1; then
			echo "  FAIL $name-$have_ver (unzip missing; run make deps)" >&2
			rm -rf "$tmp"
			fail_n=$((fail_n + 1))
			continue
		fi
		mkdir -p "$tmp/$name-$have_ver"
		if ! unzip -q "$tarball" -d "$tmp/$name-$have_ver" 2>/dev/null; then
			echo "  FAIL $name-$have_ver (cannot unpack $base)" >&2
			rm -rf "$tmp"
			fail_n=$((fail_n + 1))
			continue
		fi
		;;
	*.ttf)
		# A font that comes as itself: a directory with that one file.
		mkdir -p "$tmp/$name-$have_ver"
		if ! cp "$tarball" "$tmp/$name-$have_ver/$name.ttf"; then
			echo "  FAIL $name-$have_ver (cannot copy $base)" >&2
			rm -rf "$tmp"
			fail_n=$((fail_n + 1))
			continue
		fi
		;;
	*)
		if ! tar xf "$tarball" -C "$tmp" 2>/dev/null; then
			echo "  FAIL $name-$have_ver (cannot unpack $base)" >&2
			rm -rf "$tmp"
			fail_n=$((fail_n + 1))
			continue
		fi
		;;
	esac

	# Exactly one top-level directory is expected; take it whatever it is
	# called, which is what absorbs the GitLab naming difference.
	inner=$(find "$tmp" -mindepth 1 -maxdepth 1 -type d | head -1)
	# A tarball with its members at the archive root and no directory at
	# all (the time zone database) gets the directory every other source
	# arrives with, as a zip does above.
	if [ -z "$inner" ] &&
		[ -n "$(find "$tmp" -mindepth 1 -maxdepth 1 | head -1)" ]; then
		mkdir "$tmp/.$name-$have_ver" &&
			find "$tmp" -mindepth 1 -maxdepth 1 \
				! -name ".$name-$have_ver" \
				-exec mv {} "$tmp/.$name-$have_ver/" \; &&
			mv "$tmp/.$name-$have_ver" "$tmp/$name-$have_ver" &&
			inner="$tmp/$name-$have_ver"
	fi
	if [ -z "$inner" ]; then
		echo "  FAIL $name-$have_ver (no directory inside the tarball)" >&2
		rm -rf "$tmp"
		fail_n=$((fail_n + 1))
		continue
	fi
	mv "$inner" "$dest"
	rm -rf "$tmp"

	# Port changes to upstream source live in patches/<name>/ and are applied
	# here, never edited into the tree by hand.  The tarball stays pristine
	# and every deviation from upstream is one reviewable file that survives
	# a re-unpack -- an in-place edit would be silently lost by the next one.
	if [ -d "$port/patches/$name" ]; then
		patched_ac=0

		# Which patches apply.  Everything directly in patches/<name>/,
		# always -- that is the normal case and the one to use.
		#
		# A patches/<name>/gxx-lt-13/ beside it is for the other kind:
		# a patch that works around something the BUILD HOST's compiler
		# cannot do, and that a newer one does not need.  It is applied
		# only when the C++ compiler this port will actually use -- the
		# one toolchain/likeos-c++ selects, which is not necessarily the
		# default g++ -- is older than GCC 13.
		#
		# That directory exists for exactly one thing so far: WebKit
		# relies on C++23 relaxing the rule against a constexpr function
		# containing a call that is never constant-evaluated (P2448R2),
		# which GCC implements from 13 on.  Below that the source has to
		# spell three <cmath> calls as GCC builtins instead, and above
		# it the upstream spelling is the one to compile -- so the
		# machine with the newer compiler builds untouched upstream
		# source.  See patches/webkitgtk/gxx-lt-13/ for the details.
		#
		# Decided at UNPACK time, which is the only honest moment: the
		# tree keeps whatever was applied when it was unpacked, and
		# installing a different compiler afterwards changes nothing
		# until the tree is unpacked again.
		patches="$port/patches/$name/*.patch"
		gxx_lt_13="$port/patches/$name/gxx-lt-13"
		if [ -d "$gxx_lt_13" ]; then
			cxxver=$("$here/toolchain/likeos-c++" \
				-dumpfullversion -dumpversion 2>/dev/null |
				head -1)
			if [ -z "$cxxver" ]; then
				# No answer from the wrapper: apply them.  The
				# workaround compiles on every version, so the
				# unknown case takes the one that always builds.
				echo "  note $name: cannot tell the C++" \
					"compiler's version -- applying" \
					"patches/$name/gxx-lt-13"
				patches="$patches $gxx_lt_13/*.patch"
			elif [ "$(printf '%s\n%s\n' 13 "$cxxver" |
				sort -V | head -1)" = 13 ]; then
				echo "  note $name: g++ $cxxver, so" \
					"patches/$name/gxx-lt-13 is not applied"
			else
				patches="$patches $gxx_lt_13/*.patch"
			fi
		fi

		for p in $patches; do
			[ -f "$p" ] || continue
			if ! (cd "$dest" && patch -p1 --forward --silent <"$p"); then
				echo "  FAIL $name-$have_ver (patch $(basename "$p"))" >&2
				fail_n=$((fail_n + 1))
			fi
			grep -q '^+++ b/configure\.ac$' "$p" && patched_ac=1
		done

		# A patch to configure.ac does nothing on its own: release
		# tarballs ship a generated `configure`, and that is what runs.
		# Removing it makes likeos-autogen.sh regenerate from the
		# patched source.  Without this the patch applies cleanly,
		# the build fails anyway, and nothing says why.
		if [ "$patched_ac" = 1 ]; then
			rm -f "$dest/configure"
		fi
	fi

	if [ -f "$dest/configure" ]; then
		echo "  ok   $name-$have_ver/"
	else
		echo "  ok   $name-$have_ver/  (git export: will be autoreconf'd)"
	fi
	done_n=$((done_n + 1))
done <"$list"

echo "unpacked/present: $done_n   failed: $fail_n"
[ "$fail_n" -eq 0 ]

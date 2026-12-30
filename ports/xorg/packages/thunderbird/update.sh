#!/bin/sh
# Take Thunderbird's newest stable release into the port and the package.
#
#   ports/xorg/packages/thunderbird/update.sh             the newest release
#   ports/xorg/packages/thunderbird/update.sh --check     only say what there is
#   ... --build    afterwards compile it and make the package, thunderbird.lpkg
#
# Changes ports/xorg/packages/packages.list and checksums.sha256, the version in
# packages/thunderbird/recipe.json and, when Thunderbird has a new logo, the
# icons of the package; fetches the archive, removes the old one, and tries
# whether LikeOS's patches still fit.  When nothing is newer it changes nothing.
#
# A release is what Mozilla's own list says is the latest one, never a beta and
# not the slower "ESR".  The archive is compared with the checksums on the
# server and, when GnuPG and Mozilla's key for releases are on this machine,
# their signature is checked.
#
# Copyright (C) 2026 The LikeOS Project

set -eu

here=$(cd "$(dirname "$0")" && pwd)
port=$(cd "$here/.." && pwd)
root=$(cd "$here/../../../.." && pwd)
list="$port/packages.list"
sums="$port/checksums.sha256"
package="$root/packages/thunderbird"
versions=https://product-details.mozilla.org/1.0/thunderbird_versions.json
site=https://archive.mozilla.org/pub/thunderbird/releases
signer=14F26682D0916CDD81E37B6D61B7B526D98F0353

check=0
build=0
for a in "$@"; do
	case $a in
	--check) check=1 ;;
	--build) build=1 ;;
	*) sed -n '2,20s/^# \{0,1\}//p' "$0" >&2; exit 2 ;;
	esac
done

get() {
	curl -fsSL --connect-timeout 20 "$@"
}

work=$(mktemp -d "$port/.update-thunderbird.XXXXXX")
trap 'rm -rf "$work"' EXIT
trap 'exit 1' HUP INT TERM

get "$versions" >"$work/versions"
want=$(sed -n 's/.*"LATEST_THUNDERBIRD_VERSION": *"\([0-9.]*\)".*/\1/p' \
	"$work/versions")
[ -n "$want" ] || { echo "no release in $versions" >&2; exit 1; }

old=$(awk '$1 !~ /^#/ && $2 == "thunderbird" { print $3 }' "$list")
echo "thunderbird: the port has $old, the release is $want"
changed=
if [ "$old" != "$want" ]; then
	if [ "$(printf '%s\n' "$old" "$want" | sort -V | tail -1)" != "$want" ]
	then
		echo "The port has a newer one than the newest stable release." >&2
		exit 1
	fi
	changed=1
fi
[ "$check" = 0 ] || exit 0

if [ -n "$changed" ]; then
	name=thunderbird-$want.source.tar.xz
	echo "  fetching $name"
	mkdir "$work/source"
	get -o "$work/source/$name" "$site/$want/source/$name"
	get "$site/$want/SHA512SUMS" >"$work/SHA512SUMS"
	grep "  source/$name\$" "$work/SHA512SUMS" >"$work/sum" ||
		{ echo "$name: no checksum on the server" >&2; exit 1; }
	(cd "$work" && sha512sum -c --quiet sum)
	if command -v gpg >/dev/null &&
		gpg --batch --list-keys $signer >/dev/null 2>&1; then
		get -o "$work/SHA512SUMS.asc" "$site/$want/SHA512SUMS.asc"
		gpg --batch --status-fd 3 --verify "$work/SHA512SUMS.asc" \
			"$work/SHA512SUMS" 3>"$work/status" 2>"$work/gpg" || {
			cat "$work/gpg" >&2
			exit 1
		}
		grep -q "^\[GNUPG:\] VALIDSIG .*$signer" "$work/status" || {
			echo "$name: not signed by Mozilla" >&2
			exit 1
		}
	else
		echo "  the signature is not checked, only the checksum:" \
			"GnuPG or the key $signer is not here"
	fi

	# Before anything here changes: does what LikeOS changes still fit?  Of
	# the source only what that needs is unpacked; all of it is 5 GB.
	echo "  trying the patches"
	top=thunderbird-$want
	logo=comm/mail/branding/thunderbird/content/about-logo.svg
	{
		for p in "$port/patches/thunderbird"/*.patch; do
			sed -n 's,^--- a/\([^	]*\).*,\1,p' "$p"
		done
		echo $logo
	} | sort -u | sed "s,^,$top/," >"$work/files"
	# A file that is gone is told by the patch that wants to change it.
	tar -xJf "$work/source/$name" -C "$work" -T "$work/files" \
		2>"$work/tar" || [ -f "$work/$top/$logo" ] ||
		{ cat "$work/tar" >&2; exit 1; }
	for p in "$port/patches/thunderbird"/*.patch; do
		patch -d "$work/$top" -p1 -s --no-backup-if-mismatch <"$p" || {
			echo "Thunderbird $want: $p does not fit any more" >&2
			exit 1
		}
	done

	# Everything is here: now change the port, all of it.
	if ! cmp -s "$work/$top/$logo" "$package/logo/thunderbird.svg"; then
		echo "  Thunderbird has a new logo: drawing the icons again"
		cp "$work/$top/$logo" "$package/logo/thunderbird.svg"
		"$package/draw-icons.py"
	fi
	rm -f "$port/thunderbird-$old.tar.xz"
	rm -rf "${port:?}/thunderbird-$old"
	sed -i "/^- *thunderbird  */s/$old/$want/" "$list"
	sed -i "/  thunderbird-[0-9]/d" "$sums"
	mv "$work/source/$name" "$port/thunderbird-$want.tar.xz"
	python3 -I - "$package/recipe.json" "$want" <<-'EOF'
	import re, sys
	path, version = sys.argv[1:]
	text = open(path, encoding="utf-8").read()
	old = re.search(r'"version": "([^"-]*)-(\d+)"', text)
	text = text.replace(old[0], f'"version": "{version}-1"', 1)
	open(path, "w", encoding="utf-8").write(text)
	EOF
fi
kept=$(cat "$sums")
"$port/fetch.sh" thunderbird
# fetch.sh writes down only what is on this disk: put back the checksums of the
# other ports' archives.
printf '%s\n' "$kept" | awk 'NR == FNR { have[$2] = 1; next }
	NF == 2 && !($2 in have)' "$sums" - >"$sums.new"
cat "$sums" >>"$sums.new"
sort -k2 "$sums.new" -o "$sums.new"
mv "$sums.new" "$sums"
[ -z "$changed" ] ||
	echo "In the port now: Thunderbird $want.  Look at the changes with git diff."

if [ "$build" = 0 ]; then
	echo "To compile it and make the package:" \
		"ports/xorg/packages/thunderbird/update.sh --build"
	exit 0
fi

# The port, unless this very state of it is already compiled ...
"$port/fetch.sh"
"$port/unpack.sh"
"$port/build.sh"
# ... and what `make packages' does for one package.
cd "$root"
key=res/etc/likeos/packages/keys/likeos.pub
version=$(sed -n 's/^LIKEOS_VERSION *[:?]*= *//p' Makefile | head -1)
out=packages/out/$(sed -n 's/^CODENAME *= *//p' Makefile)
python3 host/lpkg-build.py build packages/thunderbird --out "$out" \
	--work packages/.work --recipes packages --public-key $key \
	--likeos-version "$version" \
	--system-libs build/xorg-sysroot/usr/lib build
python3 host/lpkg-build.py sources "$out" --recipes packages
env -u SOURCE_DATE_EPOCH python3 host/lpkg-build.py index "$out" \
	--public-key $key
python3 host/lpkg-build.py verify "$out/thunderbird.lpkg"
echo "$out is ready to be uploaded."

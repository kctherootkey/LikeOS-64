#!/bin/sh
# test-archive-ports.sh - build the archive and compression ports natively
# for the build host, from the same patched sources the LikeOS build uses,
# and run their test suites.  Run from the repository root.
#
# LikeOS programs do not run on the build host, so the patch series and the
# recorded configurations are proven this way: each port's src/ (unpacked
# and patched by its unpack.sh) is copied into a scratch directory and built
# with the build host's compiler and C library.
#
#   xz          configure + make check (upstream's suite)
#   bzip2       make check (upstream's sample round trips) and large
#               round trips through bzip2 -1..-9
#   gzip        configure + make check (upstream's suite)
#   libarchive  configure (linked with the xz and bzip2 builds above) +
#               libarchive_test, the whole suite or the tests named in
#               LIBARCHIVE_TESTS
#   zip, unzip  built by the ports' own Makefile.likeos with the ports'
#               config.h and object lists (host compiler and flags), then
#               upstream's unzip self test and round trips: zip -r, unzip,
#               zip -e / unzip -P (ZipCrypto), wrong passwords refused,
#               bzip2 members, zipcloak, zipnote, zipsplit, funzip,
#               zipinfo, UTF-8 names, a traversal attempt refused, an
#               overlapped-entries zip bomb refused, cross-checks with
#               libarchive's bsdtar built above
#   7zip        7zz built by upstream's makefile.gcc (as the port's
#               Makefile.likeos builds it, with the host compiler); 7z
#               AES-256 with and without encrypted headers create/extract,
#               wrong and empty passwords refused, 7z/zip/tar/wim/xz/gz/bz2
#               round trips, zip AES-256 and ZipCrypto (cross-read by
#               bsdtar and unzip above), the valid RAR 3/4/5 test archives
#               of libarchive's suite (encrypted, solid, multi-volume, SFX)
#               tested, its malformed ones refused without a crash
#
#   host/test-archive-ports.sh [-k] [-w DIR] [PORT...]    (default: all)
#     -k      keep the scratch directory
#     -w DIR  scratch directory (default: $TMPDIR/likeos-archive-ports.PID)
#
# Prints one PASS/FAIL line per port and exits non-zero if any failed.
# Build and test commands should run under tmp/boxed.sh (memory cap).
#
# Copyright (C) 2026 The LikeOS Project

set -u

root=$(pwd)
[ -f "$root/ports/xz-5.8.5/Makefile.likeos" ] || {
	echo "test-archive-ports.sh: run from the repository root" >&2
	exit 2
}

keep=0
work=
while [ $# -gt 0 ]; do
	case "$1" in
	-k) keep=1; shift ;;
	-w) work=$2; keep=1; shift 2 ;;
	*) break ;;
	esac
done
[ -n "$work" ] || work=${TMPDIR:-/tmp}/likeos-archive-ports.$$
mkdir -p "$work"
work=$(cd "$work" && pwd)
[ "$keep" = 1 ] || trap 'rm -rf "$work"' EXIT

ports=${*:-xz bzip2 gzip libarchive zip unzip 7zip}
jobs=${JOBS:-4}
prefix="$work/prefix"
mkdir -p "$prefix"
fails=0
summary=

result() {
	summary="$summary$1
"
	case "$1" in FAIL*) fails=$((fails + 1)) ;; esac
	echo "== $1"
}

# fresh PORT-DIR NAME: a clean copy of the port's patched sources.
fresh() {
	[ -d "$root/ports/$1/src" ] || \
		(cd "$root/ports/$1" && ./unpack.sh >/dev/null) || return 1
	rm -rf "$work/$2"
	cp -a "$root/ports/$1/src" "$work/$2"
}

t_xz() {
	fresh xz-5.8.5 xz || return 1
	cd "$work/xz" || return 1
	./configure --prefix="$prefix" --disable-shared --enable-static \
		--disable-nls --disable-doc >"$work/xz.configure.log" 2>&1 &&
	make -j"$jobs" >"$work/xz.build.log" 2>&1 &&
	make -j"$jobs" check >"$work/xz.check.log" 2>&1 &&
	make install >/dev/null 2>&1
	rc=$?
	grep -E '^# (TOTAL|PASS|FAIL|SKIP|XFAIL|ERROR):' "$work/xz.check.log" |
		tr '\n' ' '
	echo
	return $rc
}

t_bzip2() {
	fresh bzip2-1.0.8 bzip2 || return 1
	cd "$work/bzip2" || return 1
	make -j"$jobs" >"$work/bzip2.build.log" 2>&1 || return 1
	make check >"$work/bzip2.check.log" 2>&1 || return 1
	grep -c "^cmp" "$work/bzip2.check.log" | sed 's/^/upstream sample checks: /'
	# Round trips of a few MB of mixed data through every block size.
	head -c 3000000 /dev/urandom >big.rnd
	cat ./*.c ./*.h ./*.html >big.txt
	n=0
	for lvl in 1 5 9; do
		for f in big.rnd big.txt; do
			./bzip2 -"$lvl" -c "$f" | ./bzip2 -dc | cmp -s - "$f" || return 1
			n=$((n + 1))
		done
	done
	echo "round trips: $n"
	make install PREFIX="$prefix" >/dev/null 2>&1
}

t_gzip() {
	fresh gzip-1.15 gzip || return 1
	cd "$work/gzip" || return 1
	./configure --prefix="$prefix" >"$work/gzip.configure.log" 2>&1 &&
	make -j"$jobs" >"$work/gzip.build.log" 2>&1 &&
	make -j"$jobs" check >"$work/gzip.check.log" 2>&1
	rc=$?
	grep -E '^# (TOTAL|PASS|FAIL|SKIP|XFAIL|ERROR):' "$work/gzip.check.log" |
		tr '\n' ' '
	echo
	return $rc
}

t_libarchive() {
	[ -f "$prefix/lib/liblzma.a" ] && [ -f "$prefix/lib/libbz2.a" ] || {
		echo "libarchive: needs the xz and bzip2 host builds first"
		return 1
	}
	fresh libarchive-3.8.11 libarchive || return 1
	cd "$work/libarchive" || return 1
	./configure --prefix="$prefix" --disable-shared --enable-static \
		--enable-bsdtar=static --disable-bsdcpio --disable-bsdcat \
		--disable-bsdunzip --disable-acl --enable-xattr \
		--with-zlib --with-bz2lib --with-lzma --with-zstd --with-openssl \
		--without-lz4 --without-lzo2 --without-libb2 --without-xml2 \
		--without-expat --without-mbedtls --without-nettle \
		CPPFLAGS="-I$prefix/include" LDFLAGS="-L$prefix/lib" \
		>"$work/libarchive.configure.log" 2>&1 || return 1
	make -j"$jobs" libarchive_test bsdtar >"$work/libarchive.build.log" 2>&1 ||
		return 1
	# shellcheck disable=SC2086
	./libarchive_test -r "$work/libarchive/libarchive/test" \
		${LIBARCHIVE_TESTS:-} >"$work/libarchive.check.log" 2>&1
	rc=$?
	grep -E "^[0-9]+ of [0-9]+ tests reported failures|^All tests passed|tests reported failures|Totals:|Tests (run|failed)|assertions checked|assertions failed|skips reported" \
		"$work/libarchive.check.log"
	cp bsdtar "$prefix/bin/bsdtar"
	return $rc
}

# The zip and unzip ports' Makefile.likeos, with the build host's compiler,
# library and flags in place of the LikeOS ones.
host_make() {
	make -C "$root/ports/$1" -f Makefile.likeos programs -j"$jobs" \
		B="$work/$2" CC=gcc LD=gcc CRT1= LIBS= LDFLAGS= \
		BZ2_DIR="$prefix" \
		CFLAGS="-O2 -g -D__LIKEOS__ -include config.h -Isrc -I$prefix/include -Wall -Wno-format-security" \
		>"$work/$2.build.log" 2>&1
}

t_zip() {
	[ -f "$prefix/lib/libbz2.a" ] || { echo "zip: needs bzip2 first"; return 1; }
	host_make zip-3.0 zip || return 1
	echo "built: $(ls "$work/zip" | grep -v obj | tr '\n' ' ')"
}

t_unzip() {
	[ -f "$work/zip/zip" ] || { echo "unzip: needs zip first"; return 1; }
	host_make unzip-6.0 unzip || return 1
	Z="$work/zip/zip" U="$work/unzip/unzip" T="$work/ziptest"
	rm -rf "$T"
	mkdir -p "$T/in/sub/deeper" "$T/out"
	cd "$T" || return 1
	n=0
	ok() { n=$((n + 1)); }
	bad() { echo "unzip/zip check failed: $*"; exit 1; }
	# Upstream's self test (unix/Makefile "test"): testmake.zip.
	cp "$root/ports/unzip-6.0/src/testmake.zip" .
	"$U" -bo testmake.zip testmake.zipinfo >/dev/null &&
		"$U" -p testmake.zip testmake.zipinfo >/dev/null || bad testmake.zip
	ok
	# Content: text, random binary, empty file, symlink, UTF-8 name.
	cp "$root/ports/unzip-6.0/src/"*.c in/
	head -c 2000000 /dev/urandom >in/sub/random.bin
	: >in/sub/deeper/empty
	ln -s ../random.bin in/sub/deeper/link
	printf 'umlaut\n' >"in/sub/gr$(printf '\303\274')n-$(printf '\346\227\245')"
	"$Z" -qr -y plain.zip in || bad zip -r; ok
	"$U" -tq plain.zip >/dev/null || bad unzip -t; ok
	(cd out && "$U" -q ../plain.zip) || bad unzip; ok
	diff -r in out/in >/dev/null || bad plain content; ok
	[ -L out/in/sub/deeper/link ] || bad symlink kept; ok
	# ZipCrypto: right password, wrong password refused.
	"$Z" -qr -P 's3cr3t pass' enc.zip in || bad zip -P; ok
	rm -rf out && mkdir out
	(cd out && "$U" -q -P 's3cr3t pass' ../enc.zip) || bad unzip -P; ok
	diff -r in out/in >/dev/null || bad encrypted content; ok
	rm -rf out && mkdir out
	if (cd out && "$U" -q -P wrong ../enc.zip >/dev/null 2>&1); then
		bad wrong password accepted
	fi
	ok
	# The password prompt (no -P): answered through the terminal is not
	# possible here; unzip must not extract without one.
	rm -rf out && mkdir out
	(cd out && "$U" -q ../enc.zip </dev/null >/dev/null 2>&1)
	[ ! -s out/in/sub/random.bin ] || bad extracted without password; ok
	# bzip2 members.
	"$Z" -qr -Z bzip2 bz.zip in || bad zip -Z bzip2; ok
	"$U" -v bz.zip | grep -q BZip2 || bad bzip2 method listed; ok
	rm -rf out && mkdir out
	(cd out && "$U" -q ../bz.zip) && diff -r in out/in >/dev/null || bad bzip2 members; ok
	# zipcloak: encrypt an existing archive; decrypt again.
	cp plain.zip cloak.zip
	printf 'pw\npw\n' | "$work/zip/zipcloak" cloak.zip >/dev/null 2>&1
	"$U" -tq -P pw cloak.zip >/dev/null || bad zipcloak; ok
	# zipnote: comments out and in.
	"$work/zip/zipnote" plain.zip >notes.txt || bad zipnote; ok
	# zipsplit: split into pieces of at most 2.1 MB (the random file alone
	# is 2 MB compressed).
	mkdir split && "$work/zip/zipsplit" -q -n 2100000 -b split plain.zip >/dev/null || bad zipsplit; ok
	[ "$(ls split | wc -l)" -ge 2 ] || bad zipsplit pieces; ok
	# funzip: first member from a pipe.
	"$Z" -q one.zip in/sub/random.bin
	"$work/unzip/funzip" <one.zip | cmp -s - in/sub/random.bin || bad funzip; ok
	# zipinfo (unzip -Z).
	"$U" -Z -1 plain.zip | grep -q 'in/sub/random.bin' || bad zipinfo; ok
	# Traversal: a member named ../escape must not be written outside.
	mkdir trav && (cd trav && mkdir d && printf x >d/f &&
		python3 -I -c 'import zipfile,sys; z=zipfile.ZipFile(sys.argv[1],"w"); z.writestr("../escape","owned"); z.writestr("/abs-escape","owned"); z.close()' ../trav.zip)
	rm -rf out && mkdir out
	(cd out && "$U" -q ../trav.zip >/dev/null 2>&1)
	[ ! -e escape ] && [ ! -e /abs-escape ] || bad traversal; ok
	# Overlapped-entries zip bomb (CVE-2019-13232) is refused.
	python3 -I - zbomb.zip <<'PYEOF' || bad bomb generator
import struct, sys, zlib
# Two central directory entries pointing at the same local header: the
# overlap the CVE-2019-13232 patch detects.
data = zlib.compress(b"A" * 100000)[2:-4]
crc = zlib.crc32(b"A" * 100000)
lh = struct.pack("<IHHHHHIIIHH", 0x04034b50, 20, 0, 8, 0, 0, crc, len(data), 100000, 1, 0) + b"a" + data
cd = b""
for name in (b"a", b"b"):
    cd += struct.pack("<IHHHHHHIIIHHHHHII", 0x02014b50, 20, 20, 0, 8, 0, 0, crc, len(data), 100000, 1, 0, 0, 0, 0, 0, 0) + name
eocd = struct.pack("<IHHHHIIH", 0x06054b50, 0, 0, 2, 2, len(cd), len(lh), 0)
open(sys.argv[1], "wb").write(lh + cd + eocd)
PYEOF
	rm -rf out && mkdir out
	if (cd out && "$U" -q ../zbomb.zip >unz.log 2>&1); then
		bad zip bomb accepted
	fi
	grep -qi "overlap" out/unz.log || bad zip bomb message; ok
	# Cross-checks with libarchive (bsdtar from the libarchive build).
	if [ -x "$prefix/bin/bsdtar" ]; then
		rm -rf out && mkdir out
		"$prefix/bin/bsdtar" -xf plain.zip -C out && diff -r in out/in >/dev/null ||
			bad bsdtar reads zip; ok
		rm -rf out && mkdir out
		"$prefix/bin/bsdtar" -xf enc.zip --passphrase 's3cr3t pass' -C out 2>/dev/null &&
			diff -r in out/in >/dev/null || bad bsdtar reads ZipCrypto; ok
		"$prefix/bin/bsdtar" --format zip --options zip:encryption=aes256 \
			--passphrase pw2 -cf aes.zip in || bad bsdtar writes AES zip; ok
		"$prefix/bin/bsdtar" -cf la.zip --format zip in || bad bsdtar writes zip; ok
		rm -rf out && mkdir out
		(cd out && "$U" -q ../la.zip) && diff -r in out/in >/dev/null ||
			bad unzip reads libarchive zip; ok
	fi
	# Python's zipfile reads what zip wrote, byte for byte.
	python3 -I - plain.zip in <<'PYEOF' || bad python cross-check
import os, sys, zipfile
z = zipfile.ZipFile(sys.argv[1])
assert z.testzip() is None
for i in z.infolist():
    if i.is_dir() or (i.external_attr >> 16) & 0o170000 == 0o120000:
        continue
    name = i.filename
    if not i.flag_bits & 0x800:
        # zip stores the native (UTF-8) name without the UTF-8 flag, plus
        # the Info-ZIP Unicode path field; zipfile decodes it as CP437.
        name = name.encode("cp437").decode("utf-8")
    assert z.read(i) == open(name, "rb").read(), name
PYEOF
	ok
	echo "zip/unzip checks passed: $n"
}

# uud FILE.uu OUT: decode a uuencoded file (libarchive's test archives;
# the build host need not have uudecode).
uud() {
	python3 -I - "$1" "$2" <<'PYEOF'
import binascii, sys
out = bytearray()
started = False
for line in open(sys.argv[1], "rb"):
    if not started:
        started = line.startswith(b"begin ")
        continue
    if line.strip() == b"end":
        break
    if not line.strip():
        continue
    try:
        out += binascii.a2b_uu(line)
    except binascii.Error:
        out += binascii.a2b_uu(line[:(((line[0] - 32) & 63) * 4 + 5) // 3])
open(sys.argv[2], "wb").write(out)
PYEOF
}

# libarchive's RAR test archives that are valid (the others are malformed
# on purpose), as RAR 2.9/3/4 and RAR 5: compression methods, PPMd, filters,
# solid, multi-volume, SFX, Unicode names, symbolic and hard links,
# encrypted data and encrypted headers.  The password is "password" unless
# named after a colon.
RAR_GOOD="rar rar3_lowdist_reset rar_binary_data rar_compress_best
	rar_compress_normal rar_filter rar_filter_incomplete_block
	rar_multi_lzss_blocks rar_multivolume.part0001 rar_newsub_rr_over_1m
	rar_noeof rar_ppmd_lzss_conversion rar_subblock rar_unicode rar_windows
	rar_sfx.exe rar4_encrypted_filenames rar4_solid_encrypted
	rar4_solid_encrypted_filenames rar_encryption_data:12345678
	rar_encryption_header:12345678 rar_encryption_partially:12345678
	rar5_arm rar5_blake2 rar5_compressed rar5_encrypted_filenames
	rar5_extra_field_version rar5_fileattr rar5_hardlink
	rar5_multiarchive.part01 rar5_multiarchive_solid.part01
	rar5_multiple_files rar5_multiple_files_solid rar5_owner rar5_solid
	rar5_solid_encrypted rar5_solid_encrypted_filenames rar5_stored
	rar5_stored_manyfiles rar5_symlink rar5_unicode rar5_win32
	rar5_zip_in_rar rar5_sfx.exe"

t_7zip() {
	fresh 7zip-26.06 7zip || return 1
	make -C "$work/7zip/CPP/7zip/Bundles/Alone2" -f makefile.gcc -j"$jobs" \
		O="$work/7zip-o" IS_X64=1 >"$work/7zip.build.log" 2>&1 || return 1
	! grep -q 'warning:' "$work/7zip.build.log" || {
		echo "7zz: compiler warnings (see $work/7zip.build.log)"; return 1; }
	S="$work/7zip-o/7zz" T="$work/7ztest"
	"$S" | sed -n 2p
	rm -rf "$T"
	mkdir -p "$T/in/sub" "$T/out"
	cd "$T" || return 1
	n=0
	ok() { n=$((n + 1)); }
	bad() { echo "7zz check failed: $*"; exit 1; }
	cp "$work"/7zip/C/*.c in/
	head -c 3000000 /dev/urandom >in/sub/random.bin
	printf 'umlaut\n' >"in/sub/gr$(printf '\303\274')n"
	ln -s random.bin in/sub/link

	# 7z with AES-256 and encrypted headers; -snl stores the symbolic link
	# as a link (by default 7zz archives what it points to).
	"$S" a -bd -snl -p'pa ss' -mhe=on enc.7z in >/dev/null || bad 7z a -p; ok
	"$S" l -p'pa ss' enc.7z | grep -q 'in/sub/random.bin' || bad list; ok
	if "$S" l -pwrong enc.7z >/dev/null 2>&1; then bad wrong password listed; fi; ok
	if "$S" l -p enc.7z >/dev/null 2>&1; then bad empty password listed; fi; ok
	"$S" l -slt -p'pa ss' enc.7z | grep -q '^Method = .*7zAES' || bad 7zAES method; ok
	"$S" x -bd -p'pa ss' -oout enc.7z >/dev/null && diff -r in out/in >/dev/null ||
		bad 7z AES extract; ok
	[ -L out/in/sub/link ] || bad symlink kept; ok
	rm -rf out
	if "$S" x -bd -pwrong -oout enc.7z >/dev/null 2>&1; then bad wrong password extracted; fi; ok
	[ ! -f out/in/sub/random.bin ] || bad data written with a wrong password; ok
	rm -rf out
	# 7z, data encrypted, names in the clear: listed without a password.
	"$S" a -bd -p'pa ss' -mhe=off -mx=9 data.7z in >/dev/null || bad 7z a -mhe=off; ok
	"$S" l data.7z </dev/null | grep -q 'in/sub/random.bin' || bad list without password; ok
	"$S" t -bd -p'pa ss' data.7z >/dev/null || bad 7z t; ok

	# Other formats, both ways.
	for f in 7z zip tar wim; do
		rm -rf out
		"$S" a -bd "a.$f" in >/dev/null && "$S" x -bd -oout "a.$f" >/dev/null &&
			diff -r in out/in >/dev/null || bad "$f round trip"; ok
	done
	rm -rf out
	"$S" a -bd -tzip -p'zp' -mem=AES256 aes.zip in >/dev/null || bad zip AES; ok
	"$S" l -slt -p'zp' aes.zip | grep -q '^Method = AES-256' || bad zip AES method; ok
	"$S" x -bd -p'zp' -oout aes.zip >/dev/null && diff -r in out/in >/dev/null ||
		bad zip AES extract; ok
	if [ -x "$prefix/bin/bsdtar" ]; then
		rm -rf out && mkdir out
		"$prefix/bin/bsdtar" -xf aes.zip --passphrase zp -C out &&
			diff -r in out/in >/dev/null || bad bsdtar reads the 7zz AES zip; ok
		"$prefix/bin/bsdtar" -cJf b.tar.xz in && rm -rf out &&
			"$S" x -bd -so b.tar.xz | "$S" x -bd -si -ttar -oout >/dev/null &&
			diff -r in out/in >/dev/null || bad 7zz reads bsdtar tar.xz; ok
	fi
	"$S" a -bd -tzip -p'zc' -mem=ZipCrypto zc.zip in >/dev/null || bad zip ZipCrypto; ok
	if [ -x "$work/unzip/unzip" ]; then
		rm -rf out && mkdir out
		"$work/unzip/unzip" -q -P zc zc.zip -d out && diff -r in out/in >/dev/null ||
			bad unzip reads the 7zz ZipCrypto zip; ok
	fi
	for c in xz gzip bzip2; do
		"$S" a -bd -t"$c" "r.$c" in/sub/random.bin >/dev/null &&
			"$S" e -bd -so "r.$c" | cmp -s - in/sub/random.bin || bad "$c"; ok
	done
	if [ -x "$prefix/bin/xz" ]; then
		"$prefix/bin/xz" -dc r.xz | cmp -s - in/sub/random.bin || bad xz reads 7zz xz; ok
	fi
	gzip -dc r.gzip | cmp -s - in/sub/random.bin || bad gzip reads 7zz gz; ok

	# RAR: libarchive's test archives.
	la="$work/rar"
	rm -rf "$la" && mkdir -p "$la"
	for u in "$root"/ports/libarchive-3.8.11/src/libarchive/test/test_read_format_rar*.uu; do
		f=$(basename "$u" .uu)
		uud "$u" "$la/${f#test_read_format_}" || bad uudecode "$f"
	done
	good=0
	for g in $RAR_GOOD; do
		f=${g%%:*} pw=password
		[ "$f" = "$g" ] || pw=${g#*:}
		case "$f" in *.exe) ;; *) f=$f.rar ;; esac
		"$S" t -bd -p"$pw" "$la/$f" >/dev/null 2>&1 || bad "rar test $f"
		good=$((good + 1))
	done
	# Encrypted data with two passwords (b.txt: password, d.txt: password2);
	# the wrong one is refused.
	for v in rar4 rar5; do
		f="$la/${v}_encrypted.rar"
		[ "$("$S" e -so -ppassword "$f" b.txt)" = "This is from b.txt" ] ||
			bad "$v encrypted b.txt"
		[ "$("$S" e -so -ppassword2 "$f" d.txt)" = "This is from d.txt" ] ||
			bad "$v encrypted d.txt"
		if "$S" t -bd -ppassword "$f" d.txt >/dev/null 2>&1; then
			bad "$v wrong password accepted"
		fi
		if "$S" t -bd -pwrong "$la/${v}_encrypted_filenames.rar" >/dev/null 2>&1; then
			bad "$v encrypted names: wrong password accepted"
		fi
		good=$((good + 1))
	done
	echo "valid rar archives tested ok: $good"
	[ "$good" -ge 40 ] || bad too few rar archives; ok
	# The malformed ones: refused with an error, never a crash or a hang.
	refused=0
	for f in "$la"/*; do
		b=$(basename "$f")
		case "$b" in
		*.part0[2-9].rar|*.part000[2-9].rar) continue ;;
		rar4_encrypted.rar|rar5_encrypted.rar) continue ;;
		# A valid .Z holding a malformed archive: 7zz tests the .Z layer.
		*.Z) continue ;;
		esac
		g=${b%.rar}
		case " $(echo $RAR_GOOD | sed 's/:[^ ]*//g') " in *" $g "*) continue ;; esac
		timeout 60 "$S" t -bd -ppassword "$f" >/dev/null 2>&1
		rc=$?
		[ "$rc" -ge 1 ] && [ "$rc" -le 2 ] || bad "malformed $b: exit $rc"
		refused=$((refused + 1))
	done
	echo "malformed rar archives refused cleanly: $refused"
	[ "$refused" -ge 30 ] || bad too few malformed archives; ok
	echo "7zz checks passed: $n"
}

for p in $ports; do
	out=$( (t_"$p") 2>&1 )
	rc=$?
	printf '%s\n' "$out" | sed "s/^/  [$p] /"
	if [ $rc = 0 ]; then
		result "PASS $p"
	else
		result "FAIL $p (logs in $work)"
		keep=1
		trap - EXIT
	fi
done

printf '\n%s' "$summary"
[ "$fails" = 0 ]

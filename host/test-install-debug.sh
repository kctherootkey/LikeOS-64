#!/bin/sh
# Tests host/install-debug.sh with small programs made on the fly: what is
# stored and under which name, that it is complete and usable, the stripping
# mode, the tree mode, rotation, and many calls at the same time.
#
# Usage: host/test-install-debug.sh
#
# Copyright (C) 2026 The LikeOS Project

set -eu
cd "$(dirname "$0")/.."
root=$PWD
ID=$root/host/install-debug.sh
mkdir -p "${TMPDIR:-$root/tmp}"
T=$(mktemp -d "${TMPDIR:-$root/tmp}/test-install-debug.XXXXXX")
done=0
trap 'rm -rf "$T"; [ $done = 1 ] || echo "test-install-debug: FAILED: stopped early"' EXIT
LIKEOS_SYMBOLS=$T/symbols
LC_ALL=C
export LIKEOS_SYMBOLS LC_ALL
fail=0
checks=0

bad() { echo "FAIL: $*"; fail=$((fail + 1)); }
# is WHAT GOT WANTED
is() { checks=$((checks + 1)); [ "$2" = "$3" ] || bad "$1: got '$2', wanted '$3'"; }
ok() { checks=$((checks + 1)); what=$1; shift; "$@" || bad "$what"; }
no() { checks=$((checks + 1)); what=$1; shift; ! "$@" || bad "$what"; }
id_of() { readelf -n "$1" 2> /dev/null | sed -n 's/^ *Build ID: //p'; }
debug_of() { # build ID -> stored file
	r=${1#??}; echo "$LIKEOS_SYMBOLS/.build-id/${1%"$r"}/$r.debug"; }
lines() { grep -c "$1" "$LIKEOS_SYMBOLS/index" || true; }
stored() { find "$LIKEOS_SYMBOLS/.build-id" -type f -name '*.debug' | wc -l; }
fresh() { rm -rf "$LIKEOS_SYMBOLS"; }

cat > "$T/prog.c" <<'C'
int V;
static int inner(int x)
{
	return x * NUMBER;
}
int outer(int x)
{
	return inner(x) + V;
}
int main(void) { return outer(2); }
C
prog() { # output number [flags]
	o=$1; n=$2; shift 2
	gcc -Wall -Werror -O1 -g -Wl,--build-id=sha1 -DNUMBER="$n" "$@" \
		"$T/prog.c" -o "$o"
}

# ---- one file ----------------------------------------------------------------
mkdir "$T/d"
prog "$T/d/one" 11
i=$(id_of "$T/d/one")
"$ID" "$T/d/one" user > "$T/out" 2>&1
is "output of a normal call" "$(cat "$T/out")" ""
f=$(debug_of "$i")
ok "the debug file exists" test -f "$f"
is "its build ID" "$(id_of "$f")" "$i"
addr=$(nm "$T/d/one" | awk '$3 == "outer" { print $1 }')
is "addr2line on it" \
	"$(addr2line -e "$f" "0x$addr" | sed 's|.*/||')" "prog.c:7"
ok "it is compressed or small" sh -c \
	"readelf -SW '$f' 2> /dev/null | grep -q ' \.debug_info '"
is "index: fields" "$(awk -F '\t' '{ print NF, $2, $3 }' "$LIKEOS_SYMBOLS/index")" \
	"4 user $i"
is "index: name" "$(cut -f 4 "$LIKEOS_SYMBOLS/index")" "${T#"$root"/}/d/one"
ok "index: date" grep -Eq '^20[0-9]{2}-[0-9]{2}-[0-9]{2} [0-9:]{8}	' \
	"$LIKEOS_SYMBOLS/index"

# Again: nothing changes, not even the date.
cp "$LIKEOS_SYMBOLS/index" "$T/before"
"$ID" "$T/d/one" user
ok "a second call changes nothing" cmp -s "$T/before" "$LIKEOS_SYMBOLS/index"
rm "$f"
"$ID" "$T/d/one" user
ok "a lost debug file is made again" test -f "$f"
(cd "$T/d" && "$ID" one user ../d/./other)
is "name of a relative path" "$(tail -n 1 "$LIKEOS_SYMBOLS/index" | cut -f 4)" \
	"${T#"$root"/}/d/other"
"$ID" "$T/d/one" user "$T/d/with blank"
is "a name with a blank" "$(tail -n 1 "$LIKEOS_SYMBOLS/index" | cut -f 4)" \
	"${T#"$root"/}/d/with blank"
cp "$T/d/one" "$T/d/one.tmp"
fresh
"$ID" "$T/d/one.tmp" user
is "no .tmp in the index" "$(cut -f 4 "$LIKEOS_SYMBOLS/index")" "${T#"$root"/}/d/one"

# ---- nothing to store --------------------------------------------------------
fresh
prog "$T/d/noid" 12 -Wl,--build-id=none
"$ID" "$T/d/noid" user > "$T/out" 2>&1 || bad "no build ID: failed"
"$ID" "$T/prog.c" user >> "$T/out" 2>&1 || bad "not an ELF file: failed"
prog "$T/d/bare" 13 -s
"$ID" "$T/d/bare" user >> "$T/out" 2>&1 || bad "stripped: failed"
: > "$T/d/empty"
"$ID" "$T/d/empty" user >> "$T/out" 2>&1 || bad "empty file: failed"
is "silent when there is nothing to store" "$(cat "$T/out")" ""
no "nothing stored" test -e "$LIKEOS_SYMBOLS"
no "a missing file is an error" "$ID" "$T/d/missing" user 2> /dev/null
no "no arguments is an error" "$ID" 2> /dev/null

# The stripped copy came first, then the one with more.
prog "$T/d/full" 14
i=$(id_of "$T/d/full")
strip --strip-debug -o "$T/d/syms" "$T/d/full"
"$ID" "$T/d/syms" user "$T/d/full"
no "symbol table alone" sh -c "readelf -SW '$(debug_of "$i")' 2> /dev/null | grep -q debug_info"
"$ID" "$T/d/full" user
ok "replaced by the full one" \
	sh -c "readelf -SW '$(debug_of "$i")' 2> /dev/null | grep -q debug_info"
"$ID" "$T/d/syms" user "$T/d/full"
ok "and not put back" sh -c "readelf -SW '$(debug_of "$i")' 2> /dev/null | grep -q debug_info"

# ---- --strip and --keep ------------------------------------------------------
fresh
prog "$T/d/s1" 15
prog "$T/d/s2" 16
cp "$T/d/s1" "$T/s1.ref"
strip --strip-unneeded "$T/s1.ref"
"$ID" --strip --strip-unneeded "$T/d/s1" "$T/d/s2"
ok "--strip gives what strip gives" cmp -s "$T/d/s1" "$T/s1.ref"
is "--strip stores both" "$(stored)" 2
prog "$T/d/s1" 17
prog "$T/d/s1.2" 19
cp "$T/d/s1" "$T/s1.ref"
strip --strip-debug "$T/s1.ref"
"$ID" --keep --strip-unneeded "$T/d/s1" "$T/d/s1.2"
ok "--keep takes the debug information only" cmp -s "$T/d/s1" "$T/s1.ref"
ok "from every file" sh -c "! readelf -SW '$T/d/s1.2' | grep -q ' \.debug_info '"
ok "and leaves the symbols" sh -c "nm '$T/d/s1' | grep -q ' outer\$'"
is "--keep stores" "$(stored)" 4
ok "all of it" sh -c \
	"readelf -SW '$(debug_of "$(id_of "$T/d/s1")")' 2> /dev/null | grep -q ' \.debug_info '"
: > "$T/nodir"
prog "$T/d/s1" 18
LIKEOS_SYMBOLS=$T/nodir/x "$ID" --strip --strip-unneeded "$T/d/s1" 2> "$T/out" ||
	bad "--strip must not fail for a store that cannot be written"
ok "but warns" grep -q warning "$T/out"
no "and strips" sh -c "readelf -SW '$T/d/s1' | grep -q ' \.symtab '"
no "strip's own failure is passed on" "$ID" --strip "$T/prog.c" 2> /dev/null

# ---- rotation ----------------------------------------------------------------
fresh
prog "$T/keep" 99
"$ID" "$T/keep" user
"$ID" "$T/keep" user "$T/alias"
for n in 1 2 3 4 5 6 7 8; do
	prog "$T/p" 10$n
	id_of "$T/p" >> "$T/ids"
	"$ID" "$T/p" user
	prog "$T/k" 20$n
	id_of "$T/k" >> "$T/kids"
	"$ID" "$T/k" kernel "$T/kernel-$n"		# under changing names
done
is "5 builds of a name are kept" "$(lines '/p$')" 5
is "5 kernels are kept" "$(lines '	kernel	')" 5
is "others are not touched" "$(lines "$(id_of "$T/keep")")" 2
is "files" "$(stored)" 11
for n in 1 2 3; do
	no "old build $n is gone" test -f "$(debug_of "$(sed -n ${n}p "$T/ids")")"
	no "old kernel $n is gone" test -f "$(debug_of "$(sed -n ${n}p "$T/kids")")"
done
for n in 4 5 6 7 8; do
	ok "build $n is there" test -f "$(debug_of "$(sed -n ${n}p "$T/ids")")"
	ok "kernel $n is there" test -f "$(debug_of "$(sed -n ${n}p "$T/kids")")"
done
# A build ID two names share goes only with the last of them.
for n in 1 2 3 4 5; do
	prog "$T/other" 30$n
	"$ID" "$T/other" user "$T/keep"
done
is "a shared build under its second name" "$(lines "$(id_of "$T/keep")")" 1
ok "keeps its file" test -f "$(debug_of "$(id_of "$T/keep")")"
# An old build that is made again is the newest again.
prog "$T/p" 104
"$ID" "$T/p" user
is "made again: no double line" "$(lines "$(id_of "$T/p")")" 1
is "made again: newest" "$(tail -n 1 "$LIKEOS_SYMBOLS/index" | cut -f 3)" \
	"$(id_of "$T/p")"

# ---- --tree ------------------------------------------------------------------
fresh
mkdir -p "$T/tree/bin" "$T/tree/lib/deep dir"
prog "$T/tree/bin/prog" 41
prog "$T/tree/lib/libx.so.1" 42 -shared -fPIC
prog "$T/tree/lib/deep dir/liby.so" 43 -shared -fPIC
chmod 644 "$T/tree/lib/libx.so.1" "$T/tree/lib/deep dir/liby.so"
prog "$T/tree/bin/none" 44 -Wl,--build-id=none
ln -s prog "$T/tree/bin/link"
echo '#!/bin/sh' > "$T/tree/bin/script"
chmod 755 "$T/tree/bin/script"
"$ID" --tree "$T/tree" > "$T/out" 2>&1 || bad "--tree failed"
is "--tree is silent" "$(cat "$T/out")" ""
is "--tree stores" "$(cut -f 2,4 "$LIKEOS_SYMBOLS/index" | sed "s|${T#"$root"/}/||" | sort | tr '\t\n' ' ;')" \
	"port tree/bin/prog;port tree/lib/deep dir/liby.so;port tree/lib/libx.so.1;"
cp "$LIKEOS_SYMBOLS/index" "$T/before"
"$ID" --tree "$T/tree" || bad "--tree failed"
ok "--tree again changes nothing" cmp -s "$T/before" "$LIKEOS_SYMBOLS/index"
prog "$T/tree/bin/prog" 45
"$ID" --tree "$T/tree" || bad "--tree failed"
is "--tree stores a new build" "$(lines '/prog$')" 2

# ---- at the same time --------------------------------------------------------
fresh
mkdir "$T/many"
gcc -Wall -Werror -g -c -DNUMBER=1 "$T/prog.c" -o "$T/many.o"
n=0
while [ $n -lt 60 ]; do
	printf 'int number_%d;\n' $n | gcc -g -x c -c - -o "$T/n.o"
	gcc -Wl,--build-id=sha1 "$T/many.o" "$T/n.o" -o "$T/many/m$n"
	n=$((n + 1))
done
# 12 at a time; every file under 2 names, 20 names with 6 builds each.
(cd "$T/many" && n=0; while [ $n -lt 60 ]; do
	echo "m$n shared$((n % 20))"
	echo "m$n shared$(((n + 7) % 20))"
	n=$((n + 1))
done) | (cd "$T/many" && xargs -n 2 -P 12 sh -c '"$0" "$1" user "$2"' "$ID") ||
	bad "parallel calls failed"
is "parallel: names" "$(cut -f 4 "$LIKEOS_SYMBOLS/index" | sort -u | wc -l)" 20
is "parallel: 5 of each" "$(cut -f 4 "$LIKEOS_SYMBOLS/index" | sort | uniq -c |
	awk '{ print $1 }' | sort -u)" 5
is "parallel: damaged lines" "$(awk -F '\t' 'NF != 4' "$LIKEOS_SYMBOLS/index" | wc -l)" 0
cut -f 3 "$LIKEOS_SYMBOLS/index" | sort -u > "$T/want"
find "$LIKEOS_SYMBOLS/.build-id" -type f | sed 's|.*/\(..\)/|\1|; s|\.debug$||' |
	sort > "$T/have"
ok "parallel: the files are exactly those of the index" cmp "$T/want" "$T/have"
while read -r i; do
	readelf -SW "$(debug_of "$i")" 2> /dev/null | grep -q debug_info ||
		bad "parallel: damaged file $i"
done < "$T/want"
# The same file 12 times.
fresh
n=0; while [ $n -lt 24 ]; do echo "$T/many/m1"; n=$((n + 1)); done |
	xargs -n 1 -P 12 sh -c '"$0" "$1" user' "$ID" || bad "parallel, one file"
is "parallel, one file: lines" "$(lines .)" 1
is "parallel, one file: files" "$(find "$LIKEOS_SYMBOLS/.build-id" -type f | wc -l)" 1

done=1
if [ $fail -ne 0 ]; then
	echo "test-install-debug: $fail of $checks checks FAILED"
	exit 1
fi
echo "test-install-debug: all $checks checks passed"

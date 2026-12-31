#!/bin/sh
# Links the kernel together with the two tables its stack traces need, which
# can only be made from the linked kernel itself.
#
#   link-kernel.sh OUT SCRIPT OBJECT...
#
# LD, LDFLAGS, STRIP, OBJCOPY and CC come from the environment.  With
# NO_STRIP=1 the symbols and the debug information stay in OUT.
#
#   1. Linked without the tables.  The code is in its final place: they come
#      behind the read-only data (kernel.lds).  From this the unwind table
#      (host/orcgen.py) and a first symbol table (host/kallsyms.py) are made.
#   2. Linked with both.  That can have moved the data; the symbol table made
#      from this nearly always has the same size, so nothing moves any more.
#      If not, once more: now only addresses in it are different.
#   3. Linked with the final tables and the debug information, and compared
#      once more with what the tables say.
#
# The debug information is kept in symbols/ under the build ID
# (host/install-debug.sh).
#
# Copyright (C) 2026 The LikeOS Project

set -eu
out=$1
script=$2
shift 2
host=$(dirname "$0")
tmp=$out.link
LD=${LD:-ld}
STRIP=${STRIP:-strip}
OBJCOPY=${OBJCOPY:-objcopy}
CC=${CC:-gcc}
trap 'rm -rf "$tmp"' EXIT
rm -rf "$tmp"
mkdir -p "$tmp"

fail() {
	echo "link-kernel.sh: $*" >&2
	exit 1
}

# tables OBJECT: the tables in $tmp as an object file
tables() {
	$CC -c -x assembler -o "$1" - <<END
	.section .orc_unwind_ip, "a"
	.incbin "$tmp/orc_ip"
	.section .orc_unwind, "a"
	.incbin "$tmp/orc"
	.section .kallsyms, "a"
	.incbin "$tmp/kallsyms"
	.section .note.GNU-stack, "", @progbits
END
}

# shellcheck disable=SC2086
link() {
	$LD $LDFLAGS -T "$script" "$@"
}

link -S -o "$tmp/1" "$@"
"$host/orcgen.py" "$tmp/1" "$tmp/orc_ip" "$tmp/orc"
"$host/kallsyms.py" "$tmp/1" "$tmp/kallsyms"
tables "$tmp/tables1.o"

cp "$tmp/tables1.o" "$tmp/tables2.o"
size=
for pass in 2 3 4; do
	[ "$size" != "$(wc -c < "$tmp/kallsyms")" ] || break
	size=$(wc -c < "$tmp/kallsyms")
	link -S -o "$tmp/2" "$@" "$tmp/tables2.o"
	"$host/kallsyms.py" "$tmp/2" "$tmp/kallsyms"
	tables "$tmp/tables2.o"
done

link --emit-relocs -o "$tmp/3" "$@" "$tmp/tables2.o"
"$host/kallsyms.py" --check "$tmp/3" ||
	fail "the symbol table does not settle"
"$host/orcgen.py" "$tmp/3" "$tmp/orc_ip3" "$tmp/orc3"
cmp -s "$tmp/orc_ip" "$tmp/orc_ip3" && cmp -s "$tmp/orc" "$tmp/orc3" ||
	fail "the unwind table does not settle"

# What the boot loader needs to move the kernel (host/kreloc.py), and then the
# relocations themselves go: neither the debug file nor the kernel needs them.
# So do the labels of strings, which the linker keeps only for their sake.
# A linker script without __kaslr_flags is that of a test, for other addresses.
if grep -q '^__kaslr_flags' "$script"; then
	"$host/kreloc.py" "$tmp/3" "$tmp/relocs"
fi
$OBJCOPY --remove-section='.rela*' "$tmp/3"
$OBJCOPY --wildcard --strip-symbol='.LC*' "$tmp/3"

if [ -x "$host/install-debug.sh" ]; then
	"$host/install-debug.sh" "$tmp/3" kernel "$out" ||
		echo "link-kernel.sh: warning: the debug information was not kept" >&2
fi

# What only the tools above read does not go into the kernel file.
$OBJCOPY --remove-section=.eh_frame --remove-section=.orc_hints "$tmp/3"
[ -n "${NO_STRIP:-}" ] || $STRIP "$tmp/3"
# Last: strip would leave the program header of the table pointing nowhere.
[ ! -f "$tmp/relocs" ] || "$host/kreloc.py" --attach "$tmp/3" "$tmp/relocs"
mv -f "$tmp/3" "$out"

#!/bin/sh
# Host test for host/check-image-elf.py: makes one good program and library
# and one bad file for each rule, and looks that exactly the bad ones are
# reported, each for its own fault.  Run from the repository root; seconds.
#
# Copyright (C) 2026 The LikeOS Project

set -eu
export LC_ALL=C
T=$(mktemp -d "${TMPDIR:-/tmp}/check-image-elf-test.XXXXXX")
trap 'rm -rf "$T"' EXIT
trap 'exit 1' HUP INT TERM
CHECK=host/check-image-elf.py
checks=0 failed=0

good() { # good WHAT TREE [TEXT]: no fault, and the output holds TEXT
	checks=$((checks + 1))
	if ! $CHECK -v "$2" >"$T/out" 2>&1; then
		failed=$((failed + 1))
		echo "FAIL: $1: reported"
		cat "$T/out"
	elif ! grep -qF -- "${3:-fine}" "$T/out"; then
		failed=$((failed + 1))
		echo "FAIL: $1: no \"$3\" in"
		cat "$T/out"
	fi
}

bad() { # bad WHAT FILE TEXT: the tree with FILE as bin/x has this one fault
	checks=$((checks + 1))
	rm -rf "$T/tree"
	mkdir -p "$T/tree/bin"
	cp "$2" "$T/tree/bin/${4:-x}"
	status=0
	$CHECK "$T/tree" >"$T/out" 2>&1 || status=$?
	if [ $status != 1 ] ||
		! grep -qF -- "ERROR: /bin/${4:-x} $3" "$T/out" ||
		[ "$(grep -c '^ERROR' "$T/out")" != "${5:-1}" ]; then
		failed=$((failed + 1))
		echo "FAIL: $1: exit $status, expected \"$3\" and got"
		cat "$T/out"
	fi
}

# ---- files made by the linker ----
cat >"$T/p.c" <<END
extern int other(void);
int data = 1;
int (*table[])(void) __attribute__((section(".data.rel.ro"))) = { other };
void _start(void) { data = table[0](); }
int other(void) { return data; }
END
link() { # link OUT OPTION...
	out=$1
	shift
	cc -O1 -fPIC -nostdlib -Wl,--build-id=sha1 -Wl,-z,relro \
		-Wl,-z,noexecstack "$@" -o "$T/$out" "$T/p.c"
}
link prog -pie
link lib.so -shared
link fixed -no-pie -static
link stack -pie -Wl,-z,execstack
link norelro -pie -Wl,-z,norelro
link noid -pie -Wl,--build-id=none
cc -c -O1 -o "$T/p.o" "$T/p.c"

# An address in the code itself, which the loader would have to write there.
cc -nostdlib -pie -Wl,--build-id=sha1 -Wl,-z,notext -Wl,-z,relro \
	-o "$T/textrel" "$T/p.c" -x assembler - \
	2>/dev/null <<END
	.text
	movabs \$_start, %rax
	.section .note.GNU-stack,"",@progbits
END

# ---- files the linker does not make: header fields changed afterwards ----
cat >"$T/patch.py" <<'END'
"""patch.py IN OUT WHAT"""
import struct, sys
source, target, what = sys.argv[1:]
d = bytearray(open(source, 'rb').read())
phoff, = struct.unpack_from('<Q', d, 32)
phnum, = struct.unpack_from('<H', d, 56)
LOAD, NOTE, STACK = 1, 4, 0x6474e551
def headers(kind):
    return [phoff + 56 * i for i in range(phnum)
            if struct.unpack_from('<I', d, phoff + 56 * i)[0] == kind]
def field(at, off, form, change):
    struct.pack_into(form, d, at + off,
                     change(struct.unpack_from(form, d, at + off)[0]))
load = headers(LOAD)
writable = [h for h in load if d[h + 4] & 2][0]
if what == 'nostack':
    field(headers(STACK)[0], 0, '<I', lambda v: 0)
elif what == 'rwx':
    field(writable, 4, '<I', lambda v: v | 1)
elif what == 'align':
    field(writable, 48, '<Q', lambda v: 0x1800)
elif what == 'congruent':
    field(writable, 8, '<Q', lambda v: v - 16)
elif what == 'cut':
    del d[struct.unpack_from('<Q', d, load[-1] + 8)[0]:]
elif what == 'memsz':
    field(load[0], 40, '<Q', lambda v: 1)
elif what == 'notloaded':
    # the build ID is in the file, but not in what is loaded
    for h in headers(NOTE):
        field(h, 16, '<Q', lambda v: v + 0x1000000)
elif what == 'phnum':
    struct.pack_into('<H', d, 56, 60000)
elif what == 'noload':
    for h in load:
        field(h, 0, '<I', lambda v: 0)
elif what == 'head':
    del d[40:]
elif what == 'machine':
    struct.pack_into('<H', d, 18, 183)
elif what == 'core':
    struct.pack_into('<H', d, 16, 4)
else:
    sys.exit('patch.py: ' + what)
open(target, 'wb').write(d)
END
for what in nostack rwx align congruent cut memsz notloaded phnum noload \
	head machine core; do
	python3 -I "$T/patch.py" "$T/prog" "$T/$what" $what
done

# ---- what is right is not reported ----
G=$T/good
mkdir -p "$G/bin" "$G/lib/firmware/x" "$G/boot" "$G/usr/lib"
cp "$T/prog" "$G/bin/prog"
cp "$T/prog" "$G/bin/ls"
cp "$T/lib.so" "$G/usr/lib/lib.so"
good "good files" "$G" "3 programs and libraries checked"
cp "$T/fixed" "$G/boot/kernel.elf"
cp "$T/fixed" "$G/lib/firmware/x/fw.elf"
cp "$T/p.o" "$G/usr/lib/crt1.o"
echo "#!/bin/sh" >"$G/bin/script"
: >"$G/bin/empty"
ln -s /nowhere "$G/bin/dangling"
ln -s ../boot/kernel.elf "$G/bin/link"
good "kernel, firmware, objects, scripts, links" "$G" \
	"3 programs and libraries checked"
cp "$T/noid" "$G/bin/port"
good "a port without a build ID is a note" "$G" "1 of 4 programs"
good "... which -v names" "$G" "  /bin/port"

# ---- each fault ----
bad "a fixed address" "$T/fixed" "has a fixed address (ET_EXEC)"
bad "the kernel's name elsewhere" "$T/fixed" \
	"has a fixed address (ET_EXEC)" kernel.elf
bad "an executable stack" "$T/stack" "asks for an executable stack"
bad "no stack header" "$T/nostack" "does not say whether it needs"
# Libraries of a port that was changed for it: what to do is said, too.
# (no such versions, so that the build tree has nothing to do with it)
hint() { # hint FILE NAME TEXT
	bad "$2 of an old build" "$1" "" "$2"
	grep -qxE -- "  rm -rf $3" "$T/out" &&
		grep -qx "  make ports-gtk3" "$T/out" || {
		echo "FAIL: $2: no hint in"; cat "$T/out"; failed=$((failed + 1)); }
}
S=ports/xorg/gtk3
hint "$T/stack" libffi.so.0.0 "$S/\.stamps/libffi( $S/libffi-[0-9.]+)?"
hint "$T/stack" libgallium-0.so "$S/\.stamps/mesa( $S/mesa-[0-9.]+)?"
hint "$T/nostack" libicudata.so.0 "$S/\.stamps/icu"
bad "another library" "$T/stack" "asks for" libother.so
grep -q "rm -rf" "$T/out" && {
	echo "FAIL: a hint for a library it is not for"; failed=$((failed + 1)); }
bad "no RELRO" "$T/norelro" "has no RELRO segment"
bad "text relocations" "$T/textrel" "has text relocations"
bad "a writable and executable segment" "$T/rwx" "the segment at 0x"
grep -q "is writable and executable" "$T/out" || {
	echo "FAIL: rwx: another reason"; failed=$((failed + 1)); }
bad "an odd alignment" "$T/align" "the segment at 0x"
grep -q "has the alignment 0x1800" "$T/out" || {
	echo "FAIL: align: another reason"; failed=$((failed + 1)); }
bad "an address that does not fit" "$T/congruent" "the segment at 0x"
grep -q "does not fit its file offset" "$T/out" || {
	echo "FAIL: congruent: another reason"; failed=$((failed + 1)); }
bad "memory smaller than the file" "$T/memsz" "the segment at 0x"
grep -q "is smaller in memory" "$T/out" || {
	echo "FAIL: memsz: another reason"; failed=$((failed + 1)); }
bad "a file cut off" "$T/cut" "the segment at 0x"
grep -q "lies past the end of the file" "$T/out" || {
	echo "FAIL: cut: another reason"; failed=$((failed + 1)); }
bad "an own program without a build ID" "$T/noid" \
	"has no build ID that is loaded with it" ls
bad "an own library without one" "$T/noid" \
	"has no build ID that is loaded with it" libc.so
bad "a build ID outside of the segments" "$T/notloaded" \
	"has no build ID that is loaded with it" ls
bad "damaged headers" "$T/phnum" "damaged program headers"
bad "nothing to load" "$T/noload" "has nothing to load"
bad "a header cut off" "$T/head" "the ELF header is cut off"
bad "another machine" "$T/machine" "not a program for this machine"
bad "a core file" "$T/core" "is neither a program nor a library"

# ---- several, no tree, an empty one ----
cp "$T/fixed" "$T/tree/bin/a b"
cp "$T/stack" "$T/tree/bin/c"
checks=$((checks + 1))
status=0
$CHECK "$T/tree" >"$T/out" || status=$?
[ $status = 1 ] && [ "$(grep -c '^ERROR' "$T/out")" = 3 ] &&
	grep -qF 'ERROR: /bin/a b has' "$T/out" || {
	echo "FAIL: not all faults of a tree are reported"
	cat "$T/out"
	failed=$((failed + 1))
}
mkdir "$T/empty"
for tree in "$T/empty:1" "$T/nothing:2"; do
	checks=$((checks + 1))
	status=0
	$CHECK "${tree%:*}" >"$T/out" 2>&1 || status=$?
	[ $status = "${tree##*:}" ] || {
		echo "FAIL: ${tree%:*}: exit $status"
		failed=$((failed + 1))
	}
done

if [ $failed != 0 ]; then
	echo "check-image-elf: $failed of $checks checks FAILED"
	exit 1
fi
echo "check-image-elf: all $checks checks passed"

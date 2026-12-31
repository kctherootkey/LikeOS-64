#!/bin/sh
# Host test for the package builder (host/lpkg-build.py): the release key is
# made once and never replaced, packages come out the same every time and
# pass the independent check, missing and superfluous library dependencies
# are refused, a package changed in any way is refused, the index keeps its
# serial and raises it, and both Ed25519 implementations agree.  Uses keys
# of its own.  Run from the repository root.
#
# Copyright (C) 2026 The LikeOS Project

set -e
ulimit -v 4000000
export LC_ALL=C
T=$(mktemp -d "${TMPDIR:-/tmp}/lpkg-build-test.XXXXXX")
[ -n "$LPKG_TEST_KEEP" ] || trap 'rm -rf "$T"' EXIT
LPKG="python3 host/lpkg-build.py"
# Never the real key: everything below uses this directory.
export LIKEPKG_SIGNING_DIR="$T/key"
# Nor the store of debug information of what is really built.
export LIKEOS_SYMBOLS="$T/symbols"
export SOURCE_DATE_EPOCH=1700000000
unset NO_STRIP NO_STRIP_USER LPKG_BUILD_CRYPTO
PUB=$T/likeos.pub
passed=0

ok() { passed=$((passed + 1)); }
die() { echo "FAIL: $*"; exit 1; }
good() {
	what=$1; shift
	"$@" >"$T/out" 2>&1 || { cat "$T/out"; die "$what"; }
	ok
}
# bad WHAT TEXT CMD: the command fails with a message holding TEXT, not with
# a Python traceback
bad() {
	what=$1; text=$2; shift 2
	if "$@" >"$T/out" 2>&1; then cat "$T/out"; die "$what: accepted"; fi
	if grep -q Traceback "$T/out"; then cat "$T/out"; die "$what: crashed"; fi
	grep -qF -- "$text" "$T/out" || { cat "$T/out"; die "$what: message"; }
	ok
}
same() { cmp "$1" "$2" || die "$3"; ok; }

# ---- the key ----
good "keygen" $LPKG keygen "$PUB"
[ "$(stat -c %a "$T/key")" = 700 ] || die "mode of the key directory"
[ "$(stat -c %a "$T/key/likeos.key")" = 600 ] || die "mode of the key"
if grep -q PRIVATE "$T/out" "$PUB"; then die "the private key was shown"; fi
sha256sum "$T/key/likeos.key" "$PUB" >"$T/sums"
good "keygen again" $LPKG keygen "$PUB"
sha256sum --quiet -c "$T/sums" || die "keygen replaced a key"
bad "public key without its private key" "backup" \
	env LIKEPKG_SIGNING_DIR="$T/none" $LPKG keygen "$PUB"
[ ! -e "$T/none/likeos.key" ] || die "made a second key"
good "a second key" env LIKEPKG_SIGNING_DIR="$T/key2" $LPKG keygen "$T/2.pub"
bad "the wrong private key" "is not the one LikeOS trusts" \
	env LIKEPKG_SIGNING_DIR="$T/key2" $LPKG keygen "$PUB"
rm "$T/2.pub"
good "public key written again" \
	env LIKEPKG_SIGNING_DIR="$T/key2" $LPKG keygen "$T/2.pub"
chmod 644 "$T/key2/likeos.key"
bad "a key others can read" "can be read by others" \
	env LIKEPKG_SIGNING_DIR="$T/key2" $LPKG keygen "$T/2.pub"
chmod 600 "$T/key2/likeos.key"

# ---- something to pack: a system, two library packages, a program ----
mkdir -p "$T/sys" "$T/src/lib" "$T/src/bin" "$T/r"
so() { # so FILE SONAME SOURCE LIBS...
	f=$1; n=$2; s=$3; shift 3
	echo "$s" | cc -g -shared -fPIC -nostdlib -Wl,-soname,"$n" \
		-Wl,-z,defs -o "$f" -x c - -x none "$@"
}
so "$T/sys/libc.so" libc.so 'int sys_c(void){return 1;}'
so "$T/sys/libpng16.so.16" libpng16.so.16 'int png_f(void){return 1;}'
so "$T/src/lib/libone.so.1.2" libone.so.1 \
	'int sys_c(void); int one(void){return sys_c();}' "$T/sys/libc.so"
ln -s libone.so.1.2 "$T/src/lib/libone.so.1"
# a second library of the same package, which needs the first by its soname
so "$T/src/lib/libonex.so.1.2" libonex.so.1 \
	'int one(void); int onex(void){return one();}' "$T/src/lib/libone.so.1.2"
ln -s libonex.so.1.2 "$T/src/lib/libonex.so.1"
so "$T/src/lib/libtwo.so.2" libtwo.so.2 'int two(void){return 2;}'
so "$T/src/lib/libhid.so.1" libhid.so.1 'int hid(void){return 2;}'
prog() { # prog FILE SOURCE LIBS...
	f=$1; s=$2; shift 2
	echo "$s" | cc -g -nostdlib -o "$f" -x c - -x none "$@" \
		-Wl,--allow-shlib-undefined
}
prog "$T/src/bin/app" 'int one(void), png_f(void), sys_c(void);
	void _start(void){one(); png_f(); sys_c();}' \
	"$T/src/lib/libone.so.1.2" "$T/sys/libpng16.so.16" "$T/sys/libc.so"
prog "$T/src/bin/hidden" 'int hid(void); void _start(void){hid();}' \
	"$T/src/lib/libhid.so.1"
prog "$T/src/bin/lost" 'int two(void); void _start(void){two();}' \
	"$T/src/lib/libtwo.so.2"
so "$T/src/lib/libold.so.1" libone.so.1 'int one(void){return 1;}
	int gone(void){return 1;}'
prog "$T/src/bin/gone" 'int gone(void); void _start(void){gone();}' \
	"$T/src/lib/libold.so.1"

cat >"$T/recipes.py" <<'PY'
# Writes the recipes: recipes.py DIR
import copy, json, os, struct, sys, zlib
top = sys.argv[1]

def png(path, n):
    def chunk(t, d):
        return struct.pack('>I', len(d)) + t + d + \
            struct.pack('>I', zlib.crc32(t + d))
    with open(path, 'wb') as f:
        f.write(b'\x89PNG\r\n\x1a\n' +
                chunk(b'IHDR', struct.pack('>IIBBBBB', n, n, 8, 0, 0, 0, 0)) +
                chunk(b'IDAT', zlib.compress(b'\0' * (n + 1) * n)) +
                chunk(b'IEND', b''))

def put(group, name, recipe):
    d = os.path.join(top, group, name)
    os.makedirs(d, exist_ok=True)
    with open(d + '/recipe.json', 'w') as f:
        json.dump(recipe, f)
    with open(d + '/COPYING', 'w') as f:
        f.write('Do as you like.\n')
    with open(d + '/app.desktop', 'w') as f:
        f.write('[Desktop Entry]\nType=Application\nName=App\n'
                'Exec=@BIN@\n')
    png(d + '/icon.png', 128)
    png(d + '/small.png', 64)

def lib(name, files, version='1.2-1'):
    return {'id': 'net.likeos.lib.' + name, 'name': name,
            'version': version, 'type': 'library', 'summary': 'A library',
            'description': 'Text.', 'license': 'MIT', 'files': files,
            'license_files': ['COPYING'], 'category': 'Libraries'}

one = lib('one', [{'from': 'overlay:lib/libone.so.*', 'to': 'lib/',
                   'links': 'keep'}])
two = lib('two', [{'from': 'overlay:lib/libtwo.so.2', 'to': 'lib/'}])
app = {
    'id': 'net.likeos.app', 'name': 'App', 'version': '1.0-1',
    'type': 'application', 'summary': 'A program',
    'description': ['First.', 'Second.'], 'license': 'MIT',
    'category': 'Utilities', 'license_files': ['COPYING'],
    'metadata': {'icon': 'icon.png'}, 'entrypoint': 'bin/app',
    'desktop_entry': 'app.desktop',
    'dependencies': [
        {'name': 'net.likeos.lib.one', 'version': '>=1.2 <2'},
        {'name': 'org.libpng.libpng', 'version': '>=1.6'}],
    'files': [
        {'from': 'overlay:bin/app', 'to': 'bin/'},
        {'from': 'app.desktop', 'to': 'share/applications/',
         'replace': [['@BIN@', '/usr/bin/app']]}],
    'install': [
        {'kind': 'link', 'path': '/usr/bin/app', 'source': 'bin/app'},
        {'kind': 'copy', 'path': '/usr/share/applications/',
         'source': 'share/applications/*.desktop'}]}

for group in ('good', 'more', 'change'):
    put(group, 'lib-one', one)
    put(group, 'app', app)
put('more', 'lib-two', two)

def variant(name, change, extra=()):
    r = copy.deepcopy(app)
    change(r)
    put(name, 'app', r)
    put(name, 'lib-one', one)
    put(name, 'lib-two', two)

def setter(k, v):
    return lambda r: r.__setitem__(k, v)

onex = lib('one', [{'from': 'overlay:lib/libone*.so.*', 'to': 'lib/',
                    'links': 'keep'}])
put('family', 'lib-one', onex)

variant('undeclared', lambda r: r['dependencies'].pop(0))
variant('undeclared-system', lambda r: r['dependencies'].pop(1))
variant('unused', lambda r: r['dependencies'].append(
    {'name': 'net.likeos.lib.two'}))
variant('unused-reason', lambda r: r['dependencies'].append(
    {'name': 'net.likeos.lib.two', 'reason': 'loaded at run time'}))
variant('version', lambda r: r['dependencies'][0].update(version='>=9'))
variant('unknown-dep', lambda r: r['dependencies'].append(
    {'name': 'net.likeos.nothing'}))
variant('nowhere', lambda r: r['files'].append(
    {'from': 'overlay:bin/hidden', 'to': 'bin/'}))
variant('not-reachable', lambda r: r['files'].extend(
    [{'from': 'overlay:bin/hidden', 'to': 'bin/'},
     {'from': 'overlay:lib/libhid.so.1', 'to': 'lib/'}]))
variant('symbol', lambda r: r['files'].append(
    {'from': 'overlay:bin/gone', 'to': 'bin/'}))
variant('typo', setter('licence', 'MIT'))
variant('escape', lambda r: r['files'].append(
    {'link': 'share/x', 'target': '../../etc'}))
variant('outside', lambda r: r['files'].append(
    {'from': '../lib-one/COPYING', 'to': 'share/'}))
variant('nothing', lambda r: r['files'].append(
    {'from': 'overlay:none/*', 'to': 'share/'}))
variant('place', lambda r: r['install'].append(
    {'kind': 'config', 'path': '/etc/passwd', 'source': 'bin/app'}))
variant('system-dir', lambda r: r['install'].append(
    {'kind': 'link', 'path': '/usr/share/icons', 'source': 'share'}))
variant('no-source', lambda r: r['install'].append(
    {'kind': 'link', 'path': '/usr/bin/b', 'source': 'bin/b'}))
variant('icon-size', setter('metadata', {'icon': 'small.png'}))
variant('no-icon', setter('metadata', {}))
variant('bad-version', setter('version', '1.0 beta'))
variant('noarch', setter('architecture', 'noarch'))
variant('twice', lambda r: r['files'].append(
    {'from': 'overlay:bin/app', 'to': 'bin/'}))
PY
python3 "$T/recipes.py" "$T/r"

build() { # build GROUP OUT NAME...
	g=$1; o=$2; shift 2
	list=
	for n in "$@"; do list="$list $T/r/$g/$n"; done
	$LPKG build $list --out "$o" --work "$T/work" --public-key "$PUB" \
		--source overlay="$T/src" --system-libs "$T/sys" \
		--likeos-version 0.2.9-HEAD
}

# ---- good packages ----
good "build" build good "$T/a" app lib-one
good "verify" $LPKG verify --keys "$PUB" "$T"/a/*.lpkg
[ -f "$T/a/app.lpkg" ] && [ -f "$T/a/lib-one.lpkg" ] || die "file names"
good "build again" build good "$T/b" app lib-one
same "$T/a/app.lpkg" "$T/b/app.lpkg" "not reproducible"
same "$T/a/lib-one.lpkg" "$T/b/lib-one.lpkg" "not reproducible"
touch "$T"/src/bin/* "$T"/src/lib/*
good "build in another time zone, umask and with other times" \
	sh -c 'umask 077; TZ=Asia/Tokyo; export TZ; '"$LPKG"' build "$1/r/good/app" \
	--out "$1/c" --work "$1/work" --public-key "$1/likeos.pub" \
	--source overlay="$1/src" --system-libs "$1/sys"' - "$T"
same "$T/a/app.lpkg" "$T/c/app.lpkg" "depends on the environment"
good "build with the openssl command" \
	env LPKG_BUILD_CRYPTO=openssl $LPKG build "$T/r/good/app" --out "$T/c" \
	--work "$T/work" --public-key "$PUB" --source overlay="$T/src" \
	--system-libs "$T/sys"
same "$T/a/app.lpkg" "$T/c/app.lpkg" "the two implementations differ"
good "verify with the openssl command" \
	env LPKG_BUILD_CRYPTO=openssl $LPKG verify --keys "$PUB" "$T/a/app.lpkg"
[ -z "$(ls -A "$T/work")" ] || die "files left in the work directory"

# Other programs read it too, and find what the recipe says.
good "python's zipfile" python3 -I - "$T/a" "$T/src" <<'PY'
import json, os, subprocess, sys, tempfile, zipfile
z = zipfile.ZipFile(sys.argv[1] + '/lib-one.lpkg')
assert z.testzip() is None
names = z.namelist()
assert names[:3] == ['manifest.json', 'checksums', 'signature'], names
assert names[3:] == ['metadata/icon.png', 'metadata/LICENSE',
                     'files/lib/libone.so.1', 'files/lib/libone.so.1.2'] or \
    names[3:] == ['metadata/LICENSE', 'files/lib/libone.so.1',
                  'files/lib/libone.so.1.2'], names
assert z.read('files/lib/libone.so.1') == b'libone.so.1.2'
m = json.loads(z.read('manifest.json'))
assert m['install'] == [{'kind': 'link',
                         'path': '/usr/lib/likeos/lib/libone.so.1',
                         'source': 'lib/libone.so.1.2'}] or \
    m['install'][0]['source'] == 'lib/libone.so.1', m['install']
assert m['built'] == 1700000000
assert m['installed_size'] == sum(i.file_size for i in z.infolist()
                                  if i.filename.startswith('files/'))
with tempfile.NamedTemporaryFile(dir=sys.argv[1], suffix='.so') as f:
    f.write(z.read('files/lib/libone.so.1.2'))
    f.flush()
    s = subprocess.run(['readelf', '-SW', f.name], stdout=subprocess.PIPE,
                       check=True).stdout
    assert b'.symtab' not in s and b'.debug' not in s, 'not stripped'
z = zipfile.ZipFile(sys.argv[1] + '/app.lpkg')
assert b'Exec=/usr/bin/app\n' in \
    z.read('files/share/applications/app.desktop')
assert z.getinfo('files/bin/app').external_attr >> 16 == 0o100755
assert json.loads(z.read('manifest.json'))['description'] == \
    'First.\n\nSecond.'
PY
# What was stripped is kept, and is found by the build ID of the library in the
# package (which has the names of directories taken out, but the same ID).
good "the debug information" python3 -I - "$T/a/lib-one.lpkg" \
	"$T/symbols" <<'PY'
import re, subprocess, sys, tempfile, zipfile
z = zipfile.ZipFile(sys.argv[1])
def readelf(*args):
    return subprocess.run(['readelf', '-W'] + list(args), check=True,
                          stdout=subprocess.PIPE).stdout.decode()
with tempfile.NamedTemporaryFile(dir=sys.argv[2], suffix='.so') as f:
    f.write(z.read('files/lib/libone.so.1.2'))
    f.flush()
    i = re.search(r'Build ID: ([0-9a-f]{40})', readelf('-n', f.name))[1]
assert '.debug_info' in readelf('-S', '%s/.build-id/%s/%s.debug' %
                                (sys.argv[2], i[:2], i[2:]))
lines = [l.split('\t') for l in open(sys.argv[2] + '/index')]
assert ['package', i, 'packages/lib-one/lib/libone.so.1.2\n'] in \
    [l[1:] for l in lines], lines
PY
good "NO_STRIP" env NO_STRIP=1 $LPKG build "$T/r/good/lib-one" \
	--out "$T/sym" --work "$T/work" --public-key "$PUB" \
	--source overlay="$T/src" --system-libs "$T/sys"
[ "$(stat -c %s "$T/sym/lib-one.lpkg")" -gt \
	"$(stat -c %s "$T/a/lib-one.lpkg")" ] || die "NO_STRIP has no effect"

# A program part of which would not be loaded, or not with its rights.
python3 - "$T" <<'PY'
import importlib.util, struct, sys
spec = importlib.util.spec_from_file_location('b', 'host/lpkg-build.py')
b = importlib.util.module_from_spec(spec)
sys.dont_write_bytecode = True
spec.loader.exec_module(b)
p = sys.argv[1] + '/segments'


def program(segments, sections):
    data = b'\x7fELF\x02\x01'.ljust(32, b'\0')
    data += struct.pack('<QQIHHHHHH', 64, 64 + 56 * len(segments), 0, 64, 56,
                        len(segments), 64, len(sections), 0)
    for flags, addr, size in segments:
        data += struct.pack('<IIQQQQQQ', 1, flags, addr, addr, addr, size,
                            size, 0x1000)
    for kind, flags, addr, size in sections:
        data += struct.pack('<IIQQQQIIQQ', 0, kind, flags, addr, addr, size,
                            0, 0, 0, 0)
    open(p, 'wb').write(data)


def refused(text):
    try:
        b.check_segments(p, 'files/bin/a')
    except b.Fail as x:
        assert text in str(x), x
        return
    raise SystemExit('accepted: ' + text)


code = [(4, 0, 0x1000), (5, 0x1000, 0x800), (6, 0x2000, 0x100)]
parts = [(4, 2, 0x200, 0x900), (1, 6, 0x1000, 0x800), (8, 0x403, 0x9000, 64),
         (1, 0, 0, 0x5000)]
program(code, parts)
b.check_segments(p, 'files/bin/a')
program([(4, 0, 0x1a48), (5, 0x1a50, 0x800)], [])
refused('share the page at 0x1000')
program([(4, 0, 0x200), (5, 0x1000, 0x800)], parts)
refused('0x200 is in no segment')
PY
ok

# The path of this tree, as a compiler leaves it in a message, is hidden in
# programs and refused in every other file.
cp "$T/src/lib/libone.so.1.2" "$T/hidden.so"
python3 - "$T" "$PWD" <<'PY'
import importlib.util, sys
spec = importlib.util.spec_from_file_location('b', 'host/lpkg-build.py')
b = importlib.util.module_from_spec(spec)
sys.dont_write_bytecode = True
spec.loader.exec_module(b)
p = sys.argv[1] + '/hidden.so'
data = open(p, 'rb').read() + b'x\0' + sys.argv[2].encode() + b'/ports/a.c\0'
open(p, 'wb').write(data)
b.hide_root(p)
new = open(p, 'rb').read()
assert len(new) == len(data) and sys.argv[2].encode() not in new
assert b'x\0/usr/src/likeos/' in new and new.endswith(b'/ports/a.c\0')
try:
    b.check_tree_path(b.Entry(0o100644, data=data), 'files/a')
except b.Fail:
    pass
else:
    raise SystemExit('a path of this tree was not refused')
PY
ok

good "libraries of one package that need each other" \
	build family "$T/y" lib-one

# ---- recipes that must be refused ----
refuse() { bad "$1" "$2" build "$1" "$T/x" app; }
refuse undeclared "libone.so.1 of the package net.likeos.lib.one"
refuse undeclared-system "libpng16.so.16 of org.libpng.libpng"
refuse unused "net.likeos.lib.two is not used"
good "a dependency with a reason" build unused-reason "$T/y" app
refuse version "does not accept"
refuse unknown-dep "neither a package nor a part"
refuse nowhere "nothing provides"
refuse not-reachable "where the loader does not look"
refuse symbol "uses gone"
refuse typo 'unknown member "licence"'
refuse escape "leaves the package"
refuse outside "bad path"
refuse nothing "nothing matches"
refuse place "not a place"
refuse system-dir "a directory of LikeOS"
refuse no-source 'no '
refuse icon-size "128x128"
refuse no-icon "metadata/icon.png"
refuse bad-version "bad version"
refuse noarch "noarch"
refuse twice "is there already"
[ -z "$(ls -A "$T/x" 2>/dev/null)" ] || die "a refused package left files"
bad "the key is missing" "is missing" env LIKEPKG_SIGNING_DIR="$T/none" \
	$LPKG build "$T/r/good/lib-one" --out "$T/x" --work "$T/work" \
	--public-key "$PUB" --source overlay="$T/src" --system-libs "$T/sys"
bad "the key is another one" "does not belong" \
	env LIKEPKG_SIGNING_DIR="$T/key2" \
	$LPKG build "$T/r/good/lib-one" --out "$T/x" --work "$T/work" \
	--public-key "$PUB" --source overlay="$T/src" --system-libs "$T/sys"

# ---- packages that were changed ----
bad "signed with an unknown key" "unknown key" \
	$LPKG verify --keys "$T/2.pub" "$T/a/app.lpkg"
good "changed packages" python3 -I - "$T/a/app.lpkg" "$T/bad" "$PUB" <<'PY'
import os, subprocess, struct, sys, zipfile, zlib
src, out, pub = sys.argv[1:]
os.mkdir(out)
data = open(src, 'rb').read()
cases = {}

def flip(at):
    b = bytearray(data)
    b[at] ^= 1
    return bytes(b)

# One bit in every part of the file: headers, contents, directory, end.
# Not the bits after a file's compressed data, up to the end of its last byte:
# they mean nothing, and what is unpacked and signed is the same with them.
def padding(at):
    for i in zipfile.ZipFile(src).infolist():
        name, extra = struct.unpack('<HH', data[i.header_offset + 26:
                                                i.header_offset + 30])
        start = i.header_offset + 30 + name + extra
        if i.compress_type and at == start + i.compress_size - 1:
            good = zlib.decompress(data[start:at + 1], -15)
            z = zlib.decompressobj(-15)
            try:
                got = z.decompress(flip(at)[start:at + 1])
            except zlib.error:
                return False
            return z.eof and got == good
    return False

step = max(1, len(data) // 400)
for at in list(range(0, len(data), step)) + [len(data) - 1]:
    if not padding(at):
        cases['flip-%d' % at] = flip(at)
# And every bit of what describes a file: its two headers and the end.
z = zipfile.ZipFile(src)
first = z.infolist()[0]
central = z.start_dir
for at in list(range(first.header_offset, first.header_offset + 30)) + \
        list(range(central, central + 46)) + \
        list(range(len(data) - 22, len(data))):
    for bit in range(8):
        b = bytearray(data)
        b[at] ^= 1 << bit
        cases['bit-%d-%d' % (at, bit)] = bytes(b)
for n in (0, 1, 21, 22, 100, len(data) // 2, len(data) - 1):
    cases['short-%d' % n] = data[:n]
cases['tail'] = data + b'x'
cases['head'] = b'x' + data
cases['twice'] = data + data

z = zipfile.ZipFile(src)
items = [(i, z.read(i)) for i in z.infolist()]

def rewrite(name, change):
    path = os.path.join(out, 'w')
    with zipfile.ZipFile(path, 'w') as w:
        for i, content in change(list(items)):
            n = zipfile.ZipInfo(i if isinstance(i, str) else i.filename,
                                (1980, 1, 1, 0, 0, 0))
            n.create_system = 3
            n.external_attr = (0o100644 << 16) if isinstance(i, str) \
                else i.external_attr
            w.writestr(n, content)
    cases[name] = open(path, 'rb').read()
    os.unlink(path)

def replaced(name, content):
    return lambda l: [(i, content if i.filename == name else c)
                      for i, c in l]

rewrite('content', replaced('files/bin/app', b'other'))
rewrite('manifest', replaced('manifest.json', b'{}'))
rewrite('added', lambda l: l + [('files/bin/zz', b'x')])
rewrite('added-metadata', lambda l: l + [('metadata/zz', b'x')])
rewrite('dotdot', lambda l: l + [('files/../../etc/x', b'x')])
rewrite('absolute', lambda l: l + [('/etc/x', b'x')])
rewrite('removed', lambda l: l[:-1])
rewrite('order', lambda l: [l[1], l[0]] + l[2:])
rewrite('files-first', lambda l: l[-1:] + l[:-1])
rewrite('no-signature', lambda l: [x for x in l
                                   if x[0].filename != 'signature'])
import warnings
warnings.simplefilter('ignore')
rewrite('double', lambda l: l + [(l[-1][0].filename, l[-1][1])])

def setuid(l):
    for i, c in l:
        if i.filename == 'files/bin/app':
            i.external_attr = 0o104755 << 16
    return l
rewrite('setuid', setuid)

names = []
for name, content in cases.items():
    p = os.path.join(out, name + '.lpkg')
    with open(p, 'wb') as f:
        f.write(content)
    names.append(p)
r = subprocess.run([sys.executable, 'host/lpkg-build.py', 'verify', '--keys',
                    pub] + names, stdout=subprocess.PIPE,
                   stderr=subprocess.PIPE, text=True)
assert 'Traceback' not in r.stderr, r.stderr
assert ': good' not in r.stdout, r.stdout
assert r.stderr.count(': BAD: ') == len(names), r.stderr[-2000:]
assert r.returncode == 1
print(len(names), 'changed packages refused')
PY
cat "$T/out"

# ---- the index ----
good "index" $LPKG index "$T/a" --public-key "$PUB"
[ -f "$T/a/icons/net.likeos.app.png" ] || die "no icon beside the index"
cp "$T/a/index.json" "$T/1.json"
good "index again" env SOURCE_DATE_EPOCH=1700009999 \
	$LPKG index "$T/a" --public-key "$PUB"
same "$T/a/index.json" "$T/1.json" "the index of the same packages changed"
good "another package" build more "$T/a" lib-two
good "index with it" $LPKG index "$T/a" --public-key "$PUB"
good "the index's content" python3 -I - "$T/1.json" "$T/a" "$PUB" <<'PY'
import base64, hashlib, json, re, sys
old = json.load(open(sys.argv[1]))
raw = open(sys.argv[2] + '/index.json', 'rb').read()
new = json.loads(raw)
assert new['serial'] > old['serial'], 'serial'
assert [p['file'] for p in new['packages']] == \
    ['app.lpkg', 'lib-one.lpkg', 'lib-two.lpkg']
for p in new['packages']:
    d = open(sys.argv[2] + '/' + p['file'], 'rb').read()
    assert len(d) == p['size'] and \
        hashlib.sha256(d).hexdigest() == p['sha256']
    assert 'install' not in p['manifest']
key = re.search('^key (.*)$', open(sys.argv[3]).read(), re.M).group(1)
sig = re.search('^sig (.*)$', open(sys.argv[2] + '/index.json.sig').read(),
                re.M).group(1)
try:
    from cryptography.hazmat.primitives.asymmetric.ed25519 import \
        Ed25519PublicKey
except ImportError:
    sys.exit(0)
Ed25519PublicKey.from_public_bytes(base64.b64decode(key)).verify(
    base64.b64decode(sig), b'LIKEOS-INDEX-1\n' + raw)
PY
cp "$T/a/app.lpkg" "$T/a/other.lpkg"
bad "an id twice in the index" "are both" \
	$LPKG index "$T/a" --public-key "$PUB"
rm "$T/a/other.lpkg"
cp "$T/bad/content.lpkg" "$T/a/app.lpkg"
bad "a bad package in the index" "app.lpkg" \
	$LPKG index "$T/a" --public-key "$PUB"

# ---- what LikeOS provides, and the recipes of the tree ----
good "system.json" $LPKG system "$T/system.json" --likeos-version 0.2.9-HEAD
good "system.json's content" python3 -I - "$T/system.json" <<'PY'
import json, sys
d = json.load(open(sys.argv[1]))
assert d['format'] == 1 and d['version'] == '0.2.9~HEAD'
names = [p['name'] for p in d['provides']]
assert names == sorted(set(names)) and 'org.gtk.gtk3' in names
PY

echo "lpkg-build: $passed checks passed"

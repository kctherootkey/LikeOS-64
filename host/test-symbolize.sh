#!/bin/sh
# Host test for host/symbolize.py: crash logs made up from programs whose
# addresses, functions and lines are known, first of a small source tree made
# here, then of the real one as far as it is built (build/kernel.elf and
# build/xorg-sysroot).  Run from the repository root; about a minute.
#
# Copyright (C) 2026 The LikeOS Project

set -eu
export LC_ALL=C PYTHONDONTWRITEBYTECODE=1
T=$(mktemp -d "${TMPDIR:-/tmp}/symbolize-test.XXXXXX")
trap 'rm -rf "$T"' EXIT
trap 'exit 1' HUP INT TERM
export LIKEOS_SYMBOLS="$T/tree/symbols"
R=$T/tree
mkdir -p "$R/build/ext4_staging/lib" "$R/build/ext4_staging/bin" \
	"$R/build/ext4_staging/boot" "$R/build/xorg-sysroot/usr/lib" \
	"$R/packages/out/test" "$R/src" "$T/pkg"
STAGING=$R/build/ext4_staging

# A library: a call from an inlined function, one through a pointer.
cat >"$R/src/foo.c" <<'END'
int bar(int);
extern int (*volatile hook)(int);
int (*volatile hook)(int);
static inline __attribute__((always_inline)) int step(int x)
{
	return bar(x + 1) + 1;	/* INLINE */
}
int foo_entry(int x)
{
	x = step(x);		/* OUTER */
	return hook(x) + 1;	/* POINTER */
}
static __attribute__((noinline)) int foo_hidden(int x)
{
	return bar(x) * 2;	/* HIDDEN */
}
int foo_other(int x)
{
	return foo_hidden(x) + 3;
}
END
sed 's/foo/baz/g' "$R/src/foo.c" >"$R/src/baz.c"
# more code than the other, by which the two are told apart
echo '__asm__(".text; .skip 8192, 0x90");' >>"$R/src/baz.c"
cat >"$R/src/prog.c" <<'END'
int foo_entry(int);
int bar(int x) { return x; }
void _start(void)
{
	foo_entry(1);		/* PROG */
	for (;;);
}
END
lib() { # lib OUT SOURCE OPTION...
	out=$1 src=$2
	shift 2
	(cd "$R" && cc -g -O2 -fPIC -shared -nostdlib -fcf-protection=none \
		-fno-optimize-sibling-calls \
		-Wl,-z,noexecstack "$@" -o "$out" "src/$src")
}
sys=$R/build/xorg-sysroot/usr/lib
lib "$sys/libfoo.so.1.2" foo.c -Wl,--build-id=sha1 -Wl,-soname,libfoo.so.1
lib "$sys/libbaz.so.1" baz.c -Wl,--build-id=none -Wl,-soname,libbaz.so.1
lib "$T/other.so" foo.c -Wl,--build-id=sha1 -DOTHER -Wl,-soname,libother
cp "$sys/libfoo.so.1.2" "$sys/libbaz.so.1" "$STAGING/lib/"
strip --strip-debug "$STAGING/lib/libfoo.so.1.2"
strip --strip-unneeded "$STAGING/lib/libbaz.so.1"
ln -s libfoo.so.1.2 "$STAGING/lib/libfoo.so.1"
(cd "$R" && cc -g -O2 -fPIE -pie -nostdlib -fcf-protection=none \
	-Wl,--build-id=sha1 -Wl,-z,noexecstack -o build/prog src/prog.c \
	build/xorg-sysroot/usr/lib/libfoo.so.1.2)
cp "$R/build/prog" "$STAGING/bin/prog"
# the way the build does it
(cd "$R" && "$OLDPWD/host/install-debug.sh" build/prog user)
strip "$STAGING/bin/prog"

# Two kernels of slightly different source, where the older one's debug
# information is in the store and only the newer is in build/.
cat >"$R/src/kernel.c" <<'END'
void outw(int);
#ifdef NEWER
void newer(int x) { outw(x); outw(x + 1); outw(x + 2); }
#endif
static inline __attribute__((always_inline)) void lock(int x)
{
	outw(x);		/* LOCK */
}
void fs_read(int x)
{
	lock(x + 1);		/* READ */
	outw(3);
}
static __attribute__((noinline)) void twice(int x) { outw(x); outw(1); }
void sys_read(int x) { fs_read(x); twice(x); outw(2); }	/* SYS */
void _start(void) { sys_read(1); outw(4); }		/* START */
void outw(int x) { __asm__ volatile("ud2" : : "a"(x)); }
END
cat >"$R/src/more.c" <<'END'
void outw(int);
static __attribute__((noinline)) void twice(int x)
{
	outw(x); outw(1); outw(7);	/* TWICE */
}
void again(int x) { twice(x); outw(1); }
END
kernel() { # kernel OUT OPTION...
	out=$1
	shift
	(cd "$R" && cc -g -O2 -ffreestanding -fno-pie -no-pie -nostdlib \
		-static -mcmodel=kernel -fcf-protection=none \
		-fno-optimize-sibling-calls -fno-inline-functions \
		-fno-inline-small-functions -fno-inline-functions-called-once \
		-fno-ipa-cp -fno-ipa-sra "$@" \
		-Wl,--build-id=sha1 -Wl,-Ttext=0xffffffff80001000 \
		-Wl,-z,noexecstack -o "$out" src/kernel.c src/more.c)
}
kernel "$T/old.elf"
host/install-debug.sh "$T/old.elf" kernel
kernel "$R/build/kernel.elf" -DNEWER
cp "$R/build/kernel.elf" "$STAGING/boot/kernel.elf"
strip "$STAGING/boot/kernel.elf"

python3 -I - "$PWD" "$T" <<'END'
import importlib.util, json, os, random, re, subprocess, sys, time, zipfile

root, T = sys.argv[1:]
R = T + '/tree'
SCRIPT = root + '/host/symbolize.py'
sys.dont_write_bytecode = True
spec = importlib.util.spec_from_file_location('symbolize', SCRIPT)
S = importlib.util.module_from_spec(spec)
spec.loader.exec_module(S)
checks = failed = 0


def run(log, *options, tree=R):
    if isinstance(log, str):
        log = log.encode()
    p = subprocess.run([sys.executable, SCRIPT, '-t', tree, *options, '-'],
                       input=log, stdout=subprocess.PIPE,
                       stderr=subprocess.PIPE)
    out = p.stdout.decode()
    if p.stderr:
        out += '\nSTDERR: ' + p.stderr.decode()
    return p.returncode, out


def check(what, log, *want, no=(), status=0, options=(), tree=R):
    """The output has each of `want' in this order, and none of `no'."""
    global checks, failed
    checks += 1
    code, out = run(log, *options, tree=tree)
    at, missing = 0, []
    for w in want:
        i = out.find(w, at)
        if i < 0:
            missing.append(w)
        else:
            at = i + len(w)
    extra = [n for n in no if n in out]
    if missing or extra or code != status or 'STDERR' in out:
        failed += 1
        print('FAIL: %s\n  exit %d, missing %r, not wanted %r\n%s' % (
            what, code, missing, extra, out))
    return out


def output(*args):
    return subprocess.run(args, stdout=subprocess.PIPE, check=True,
                          encoding='utf-8').stdout


def symbols(path):
    return {f[2]: int(f[0], 16) for f in
            (l.split() for l in output('nm', path).splitlines())
            if len(f) == 3}


def line_of(source, mark):
    for n, line in enumerate(open(R + '/src/' + source), 1):
        if '/* %s */' % mark in line:
            return '%s:%d' % ('src/' + source, n)
    raise KeyError(mark)


def calls(path, function):
    """The return addresses of the calls in a function, in order."""
    found, inside, after = [], False, False
    for l in output('objdump', '-d', '--no-show-raw-insn', path).splitlines():
        m = re.match(r'[0-9a-f]+ <(.*)>:', l)
        if m:
            inside, after = m[1] == function, False
            continue
        m = re.match(r'\s*([0-9a-f]+):\s+(\S+)', l)
        if m and inside:
            if after:
                found.append(int(m[1], 16))
            after = m[2].startswith('call')
    return found


def build_id(path):
    return re.search(r'Build ID: ([0-9a-f]+)', output('readelf', '-nW', path))[1]


# ---- the kernel ----
SLIDE = 0x1a200000
old, new = T + '/old.elf', R + '/build/kernel.elf'
def kframes(path, slide=SLIDE, names=True):
    s = symbols(path)
    order = sorted(set(s.values()))
    out = []
    for f, n in (('fs_read', 0), ('sys_read', 0), ('_start', 0)):
        r = calls(path, f)[n]
        size = min(a for a in order if a > s[f]) - s[f]
        out.append(' [<%016x>]' % (r + slide) + names * (
            ' %s+0x%x/0x%x' % (f, r - s[f], size)))
    return '\n'.join(out) + '\n'


RIP = symbols(old)['outw'] + SLIDE + 2
answers = ('=> lock  ' + line_of('kernel.c', 'LOCK') + '  (inlined)',
           'fs_read  ' + line_of('kernel.c', 'READ'),
           '=> sys_read  ' + line_of('kernel.c', 'SYS'),
           '=> _start  ' + line_of('kernel.c', 'START'))
OOPS = '''
============================================================
Oops: Page Fault
============================================================
Exception : INT 14  (Page Fault)
Process   : pid=12 tgid=12 comm="cat"

--- Fault Location ---
RIP       : 0x%016x
RSP       : 0xffffc90000003e50

--- Registers ---
RAX: 0x%016x  RBX: 0x0000000000000000  RCX: 0x0000000000000001

Call Trace:
''' % (RIP, RIP)
offset = 'Kernel Offset: 0x%x from 0xffffffff80000000\n' % SLIDE
ident = 'Build ID: %s\n' % build_id(old)
check('kernel, by build ID, from the store', OOPS + kframes(old) + offset +
      ident, 'RIP       :', '=> outw', *answers, 'kernel: symbols/.build-id/',
      'certain: build ID', no=['not certain', 'NOT CERTAIN'])
check('... of the kernel in build/', kframes(new) + offset +
      'Kernel Build ID: %s\n' % build_id(new), *answers,
      'kernel: build/kernel.elf', 'certain')
check('without names', kframes(old, names=False) + offset + ident, *answers)
check('without an offset in the log', kframes(old) + ident, *answers)
check('the offset before the trace', offset + ident + kframes(old), *answers)
check('no build ID: the names tell which kernel', kframes(old) + offset,
      *answers, 'kernel: symbols/', 'likely: no build ID in the log')
check('... the newer', kframes(new), *answers, 'kernel: build/kernel.elf',
      'likely')
check('neither build ID nor names', kframes(new, names=False) + offset,
      '(not certain', 'NOT CERTAIN', 'no names to check')
check('not moved, an old log', re.sub(
      r'\[<.*?>\]', lambda m: m[0], kframes(new, slide=0, names=False)),
      'NOT CERTAIN')
check('an unknown kernel', kframes(old) + 'Build ID: ' + 'ab' * 20,
      'NOT RESOLVED', 'no kernel with the build ID abab', status=1,
      no=['=>'])
check('... used all the same', kframes(old) + 'Build ID: ' + 'ab' * 20,
      '=> lock', 'no kernel with the build ID', options=['-f'])
wrong = kframes(old).replace('fs_read+', 'gone+').replace('_start+', 'away+') \
    .replace('sys_read+', 'nowhere+')
check('a kernel with other functions', wrong + ident,
      'it is not the kernel of this log', status=1, no=['=>'])
check('-k', kframes(old) + ident, *answers, 'given with -k',
      options=['-k', old])
check('-k with another build', kframes(old) + ident, 'another build',
      options=['-k', new], status=1)
s, o = symbols(old), sorted(set(symbols(old).values()))
# Two static functions of one name: the size tells which.
two = [int(l.split()[0], 16) for l in output('nm', old).splitlines()
       if l.endswith(' twice')]
sizes = {a: min(x for x in o + two if x > a) - a for a in two}
assert len(two) == 2 and len(set(sizes.values())) == 2, sizes
longer = max(two, key=sizes.get)
at = [r for r in calls(old, 'twice') if longer <= r < longer + sizes[longer]]
check('a function without an address, one of two of its name',
      'WARNING: a.c:3 at twice+0x%x/0x%x: x\n' % (
          at[0] - longer, sizes[longer]) + ident,
      '=> twice  ' + line_of('more.c', 'TWICE'))
check('a warning', '------------[ cut here ]------------\n'
      'WARNING: a.c:3 at outw+0x%x/0x%x: x > 1\nCPU: 1 PID: 2 Comm: cat\n'
      'Call Trace:\n%s---[ end trace ]---\n' % (
          RIP - SLIDE - s['outw'], 16, kframes(old)) + ident,
      '=> outw', *answers)
check('a guess in a trace', 'Call Trace:\n' + kframes(old).replace(
    '>] ', '>] ? ') + ident, '? fs_read', *answers)

# ---- programs ----
foo, baz, prog = R + '/build/xorg-sysroot/usr/lib/libfoo.so.1.2', \
    R + '/build/xorg-sysroot/usr/lib/libbaz.so.1', R + '/build/prog'
BIAS, PBIAS, BBIAS = 0x7f1234560000, 0x562200000000, 0x7f2234560000
inl, ptr = calls(foo, 'foo_entry')
hid = calls(foo, 'foo_hidden')[0]
main = calls(prog, '_start')[0]
user = ('=> step  ' + line_of('foo.c', 'INLINE') + '  (inlined)',
        'foo_entry  ' + line_of('foo.c', 'OUTER'),
        '=> foo_entry  ' + line_of('foo.c', 'POINTER'),
        '=> foo_hidden  ' + line_of('foo.c', 'HIDDEN'),
        '=> _start  ' + line_of('prog.c', 'PROG'))
HEAD = '''========================================
USERSPACE CRASH

Process:   prog
PID:       44
RIP:       %016x
RSP:       00007ffc00001000

''' % (BIAS + symbols(foo)['foo_entry'])
def new_format(ids=True, modules=True, name='/lib/libfoo.so.1'):
    base = os.path.basename(name)
    i = lambda p: ' (build ID %s)' % build_id(p) if ids else ''
    out = HEAD + 'Call chain:\n'
    for r in (inl, ptr, hid):
        out += '  %016x  %s+0x%x%s\n' % (BIAS + r, base, r, i(foo))
    out += '  %016x  prog+0x%x%s\n' % (PBIAS + main, main, i(prog))
    if modules:
        out += '\nLoaded files:\n'
        for b, n, p in (PBIAS, '/bin/prog', prog), (BIAS, name, foo):
            out += '  %016x-%016x %s (load bias 0x%x, build ID %s)\n' % (
                b, b + 0x5000, n, b, build_id(p))
    return out


entry = '=> foo_entry  src/foo.c:'
check('a program, by build ID', new_format(), 'RIP:', entry, *user,
      'libfoo.so.1: ', 'certain',
      no=['NOT CERTAIN', 'no answer'])
check('build IDs only in the list', new_format(ids=False), entry, *user,
      no=['NOT CERTAIN'])
check('no list', new_format(modules=False), *user)
check('neither', new_format(ids=False, modules=False), user[0],
      '(not certain', *user[2:], 'NOT CERTAIN',
      'the log has no build ID for it')
check('no names, only addresses', re.sub(r'  \S+\+0x.*', '', new_format()),
      entry, *user)
other = new_format().replace(build_id(foo), build_id(T + '/other.so'))
check('another build of the library', other, 'libfoo.so.1: NOT RESOLVED',
      'the log is of another build', build_id(foo)[:12],
      no=['=> step', '=> foo_'])
check('... used all the same', other, *user, 'another build',
      options=['-f'])
check('a library that is not here', new_format(name='/lib/libgone.so.3')
      .replace(build_id(foo), 'cd' * 20), '=> _start',
      'libgone.so.3: NOT RESOLVED', 'no file with the build ID cdcdcd')
b = calls(baz, 'baz_hidden')[0]
none = '  %016x-%016x /lib/libbaz.so.1 (load bias 0x%x, build ID none)\n' % (
    BBIAS, BBIAS + 0x4000, BBIAS)
hidden = line_of('baz.c', 'HIDDEN')
check('a library without a build ID: found by its code',
      HEAD + 'Call chain:\n  libbaz.so.1+0x%x\n\n' % b + none,
      '=> baz_hidden  ' + hidden, 'libbaz.so.1: build/xorg-sysroot',
      'NOT CERTAIN', 'has no build ID')

# Values from the stack that are no return addresses are left out.
noise = '  %016x  libfoo.so.1+0x%x (build ID %s)\n'
junk = [symbols(foo)['foo_entry'], inl + 1, inl - 2, hid + 1, 0x10]
bad = new_format().replace('Call chain:\n', 'Probable call chain:\n' + ''.join(
    noise % (BIAS + j, j, build_id(foo)) for j in junk))
out = check('stack values', bad, *user, '5 values from the stack left out')
for j in junk:
    checks += 1
    if 'libfoo.so.1+0x%x (' % j in out:
        failed += 1
        print('FAIL: +0x%x is no return address and is shown' % j)
check('a frame outside of the chain is not dropped',
      HEAD + 'fault at libfoo.so.1+0x%x (build ID %s)\n' % (
          symbols(foo)['foo_entry'], build_id(foo)), 'fault at', entry)

# ---- the older format: no names ----
def regions(path, bias, mark=False):
    out = ''
    for v, _, filesz, memsz, flags in S.Elf(path).loads:
        prot = ('r', '-')[not flags & 4] + ('-w'[bool(flags & 2)]) + \
            ('-x'[flags & 1]) + '-'
        a, e = v & ~0xfff, v + memsz + 0xfff & ~0xfff
        out += '  %016x-%016x %s%s%s\n' % (
            bias + a, bias + e, prot, '' if flags & 2 else ' file',
            '  <== RIP' if mark and flags & 1 else '')
    return out


def text_page(path):
    return next(v & ~0xfff for v, _, _, _, f in S.Elf(path).loads if f & 1)


old_log = HEAD + 'Memory map (mmap regions tracked by syscall layer):\n' + \
    '  00007f3333330000-00007f3333370000 rw--\n' + regions(
        foo, BIAS, True) + \
    '      RIP is at +0x10 in this mapping\n' + regions(baz, BBIAS) + \
    '\nProbable call chain (executable addresses found on the stack):\n'
for p, bias, r in ((foo, BIAS, inl), (foo, BIAS, inl + 1), (foo, BIAS, ptr),
                   (foo, BIAS, hid), (baz, BBIAS, b)):
    old_log += '  %016x  = %016x + 0x%x\n' % (
        bias + r, bias + text_page(p), r - text_page(p))
check('the older format, files known by their segments', old_log, entry,
      *user[:4], '=> baz_hidden', 'by the sizes of its segments',
      '1 values from the stack left out')
check('the program itself at its old place',
      HEAD.replace('%016x' % (BIAS + symbols(foo)['foo_entry']),
                   '%016x' % (0x400000 + main)) +
      '\nStack (16 qwords at RSP):\n  00007ffc00001000: %016x %016x\n' % (
          0x400000 + main, 0x400000 + main + 2),
      'RIP:', '=> _start', 'Stack (16', '=> _start  ' + line_of(
          'prog.c', 'PROG'))

# ---- packages: not on the image, only in packages/out ----
app = '/Applications/org.test.app/versions/1.2-3/lib/libfoo.so.1.2'
data = open(R + '/build/ext4_staging/lib/libbaz.so.1', 'rb').read()
with zipfile.ZipFile(R + '/packages/out/test/app.lpkg', 'w') as z:
    z.writestr('files/lib/libbaz.so.1', data)
json.dump({'packages': [{'file': 'app.lpkg', 'manifest': {
    'id': 'org.test.app', 'version': '1.2-3'}}]},
    open(R + '/packages/out/test/index.json', 'w'))
def packaged(version):
    n = '/Applications/org.test.app/versions/%s/lib/libbaz.so.1' % version
    return HEAD + 'Call chain:\n  libbaz.so.1+0x%x\n\n' % b + none.replace(
        '/lib/libbaz.so.1', n)
check('a package', packaged('1.2-3'), '=> baz_hidden  ' + hidden,
      'package org.test.app 1.2-3')
check('another version of the package', packaged('1.2-4'),
      'NOT RESOLVED', 'the log is of version 1.2-4', status=1,
      no=['=> baz'])
# A name in the log is no way out of the scratch directory, whether the
# package has such a file or not.
os.mkdir(T + '/scratch')
victim = T + '/scratch/victim'
outside = ['../../victim', '/' + victim[1:], 'lib/../../../victim',
           './../../victim', 'lib//../../../victim', 'lib/..', '..', 'lib/',
           'lib/gone.so']
os.environ['TMPDIR'] = T + '/scratch'
for there in (0, 1):
    with zipfile.ZipFile(R + '/packages/out/test/app.lpkg', 'w') as z:
        z.writestr('files/lib/libbaz.so.1', data)
        for name in outside[:5] * there:
            z.writestr('files/' + name, data)
    for name in outside:
        open(victim, 'w').write('do not touch')
        out = check('the path ' + name, packaged('1.2-3').replace(
            'lib/libbaz.so.1 (', name + ' (').replace(
                '  libbaz.so.1+', '  %s+' % (os.path.basename(name) or 'lib')),
                    status=1)
        checks += 1
        if open(victim, 'rb').read() != b'do not touch' or \
                os.listdir(T + '/scratch') != ['victim']:
            failed += 1
            print('FAIL: %s: the victim was changed' % name)
check('the package itself, still', packaged('1.2-3'), '=> baz_hidden')
del os.environ['TMPDIR']

# A long line without an end to its words is over soon.
start = time.monotonic()
for text in ('a' * 80000, 'f' * 16 + '+0x' * 27000, '(' * 80000,
             '/lib/x@' * 11000, '0' * 80000, 'at a.b' * 13000):
    check('a long line', text + '\n' + packaged('1.2-3'),
          ' [cut]\n', '=> baz_hidden')
checks += 1
if time.monotonic() - start > 30:
    failed += 1
    print('FAIL: long lines: %d s' % (time.monotonic() - start))

# ---- what the kernel writes since its addresses are random ----
def place(name, path=None, n=2, exact=False):
    """name+off/size: behind the first call in it, or its first bytes"""
    t = symbols(path or old)
    size = min(a for a in set(t.values()) if a > t[name]) - t[name]
    at = n if exact else calls(path or old, name)[0] - t[name]
    return '%s+0x%x/0x%x' % (name, at, size)


REPORT = '''CPU: 0 PID: 40 Comm: cat Not tainted
RIP: 0008:%s
RSP: 0010:%016x EFLAGS: 00010246
RAX: %016x RBX: 0000000000000000 RCX: 0000000000000001
CR2: %016x CR3: 0000000001000000 CR4: 00000000003006f0
Call Trace:
 %s
 %s
 ? %s
%s---[ end %s ]---
'''
def report(title, end, offset):
    at = place('outw', n=0, exact=True)
    return title + REPORT % (at, RIP, RIP, RIP, place('fs_read'),
                             place('sys_read'), place('_start'),
                             offset + ident, end.replace('%s', at))


moved = ('Kernel Offset: 0x%x from 0xffffffff80000000 (relocation range: '
         '0xffffffff80000000-0xffffffffbfffffff)\n' % SLIDE)
outw = '=> outw  src/kernel.c:'
new_oops = report('Oops: Page Fault (INT 14)\n',
                  'Oops: Page Fault (INT 14) at %s', moved)
check('an oops', new_oops, 'RIP: 0008:', outw, 'EFLAGS: 00010246\nRAX: ',
      'CR2: ', 'CR4: 00000000003006f0\nCall Trace:', *answers, 'end Oops',
      outw, 'certain: build ID', no=['NOT CERTAIN', 'not certain'])
check('... its last line alone', '---[ end Oops: Page Fault (INT 14) at '
      '%s ]---\n' % place('sys_read') + ident, '=> sys_read  ')
check('a warning, with nothing that says where the kernel is', report(
    '------------[ cut here ]------------\nWARNING: a.c:3 at %s: x > 1\n' %
    place('outw', n=0, exact=True), 'trace', ''), 'WARNING: ', outw,
    'RIP: 0008:', outw, *answers, 'certain', no=['NOT CERTAIN'])
check('a BUG', 'kernel BUG at a.c:3 in %s: x > 1\n' % place(
    'outw', n=0, exact=True) + ident, 'kernel BUG', outw)
check('a panic', 'KERNEL PANIC: no disk\nCall Trace:\n %s\n' % place(
    'fs_read') + moved + ident + '---[ end KERNEL PANIC: no disk ]---\n',
      answers[0], 'certain')

ID, PID, digits = build_id(foo), build_id(prog), 12
first = symbols(foo)['foo_entry']
def crash(ids=(ID, PID), list_ids=(ID, PID), mark='+', bias='0x%x' % BIAS):
    """A report as signal_print_fault() makes it."""
    return '''USERSPACE CRASH
Loaded files (address - load bias = address in the file):
  %016x-%016x /bin/prog (load bias 0x%x, build ID %s)
  %016x-%016x /lib/libfoo.so.1 (load bias %s)
Process:   prog
PID:       44   Thread: 44   CPU: 0
Signal:    SIGSEGV
Fault VA:  %016x
RIP:       %016x  libfoo.so.1%s0x%x (build ID %s)
RSP:       %016x  [stack] 00007ffc00000000-00007ffc00010000
Probable call chain (from the stack):
  %016x  libfoo.so.1%s0x%x (build ID %s)
  %016x  prog+0x%x (build ID %s)
prog[44]: segfault at 10 ip %016x sp 00007ffc00001000 error 4 (read, \
page not present) in libfoo.so.1[%x,%x+5000] (build ID %s)
''' % (PBIAS, PBIAS + 0x5000, PBIAS, list_ids[1], BIAS, BIAS + 0x5000,
       bias if bias == 'unknown' else bias + ', build ID ' + list_ids[0],
       BIAS + first, BIAS + first, mark, first, ids[0], BIAS + first,
       BIAS + inl, mark, inl, ids[0], PBIAS + main, main, ids[1],
       BIAS + first, first, BIAS, ids[0])


short = (ID[:digits], PID[:digits])
whole = ('SIGSEGV\nFault VA:  %016x\nRIP:' % (BIAS + first), entry,
         '\nRSP:', '[stack] 00007ffc00000000-00007ffc00010000\nProbable',
         *user[:2], '=> _start', 'segfault at 10', entry)
check('a program', crash(short), *whole, 'libfoo.so.1: ', 'certain',
      no=['NOT CERTAIN', 'not certain'])
check('... from the terminal of somebody with little room',
      crash(short).split('Process:')[1], entry, *user[:2], entry,
      'certain', no=['NOT CERTAIN'])
check('... its last line alone', crash(short).splitlines()[-1] + '\n', entry,
      'certain', no=['NOT CERTAIN'])
gone = ('%012x' % 0xabcdef012345, PID[:digits])
check('... of another build', crash(gone, (gone[0] * 3 + 'abcd', PID)),
      'libfoo.so.1: NOT RESOLVED', 'the log is of another build',
      no=['=> step', '=> foo_'])
check('... of another build, the last line alone', crash(gone).splitlines()[
    -1] + '\n', 'the log is of another build', status=1, no=['=> foo'])
check('... whose build ID was not in memory', crash(
    ('unknown', 'unknown'), ('unknown', 'unknown')), entry, *user[:1],
      '(not certain', 'NOT CERTAIN')
# In these libraries an address is the distance from the beginning, so
# a file whose segments were moved against each other shows the difference.
subprocess.run(['cc', '-g', '-O2', '-fPIC', '-shared', '-nostdlib',
                '-fcf-protection=none', '-fno-optimize-sibling-calls',
                '-Wl,-z,noexecstack', '-Wl,--build-id=sha1',
                '-Wl,-Ttext-segment=0x40000', '-Wl,-soname,libfar.so.1',
                '-o', R + '/build/xorg-sysroot/usr/lib/libfar.so.1',
                'src/foo.c'], cwd=R, check=True)
far = R + '/build/xorg-sysroot/usr/lib/libfar.so.1'
v = calls(far, 'foo_entry')[0]
load = next(l for l in S.Elf(far).loads if l[0] <= v < l[0] + l[2])
check('the distance from the beginning of a file', HEAD +
      'Probable call chain (from the stack):\n  %016x  libfar.so.1@0x%x '
      '(build ID %s)\n\n' % (BIAS, v - load[0] + load[1],
                             build_id(far)[:digits]), *user[:2], 'certain')
check('a file without a known load bias', crash(short, bias='unknown'),
      '=> _start')

# The unstripped library was built again since the image was made.
os.rename(baz, T + '/baz.saved')
subprocess.run(['cc', '-g', '-O1', '-fPIC', '-shared', '-nostdlib', '-DX',
                '-Wl,--build-id=none', '-o', baz, 'src/baz.c'], cwd=R,
               check=True)
check('code that was built again is not used',
      HEAD + 'Call chain:\n  libbaz.so.1+0x%x\n  libbaz.so.1+0x%x\n\n' % (
          b, calls(T + '/baz.saved', 'baz_entry')[1]) + none,
      '=> ?', '=> baz_entry', 'built again since', 'only exported functions',
      no=['baz_hidden'])
os.rename(T + '/baz.saved', baz)

# ---- how a log gets here ----
full = new_format() + OOPS + kframes(old) + offset + ident
both = (entry,) + user + answers
check('both kinds in one log', full, *both)
check('the kernel first', OOPS + kframes(old) + offset + ident +
      new_format(), *(answers + (entry,) + user))
check('CR LF', full.replace('\n', '\r\n'), *both)
check('time stamps', re.sub('(?m)^', '[  123.456789] ', full), *both)
check('another kind', re.sub('(?m)^', 'Dec 30 12:00:01 likeos kernel: ',
                             full), *both)
check('colours', re.sub('(?m)^(.*)$', '\x1b[1;37m\\1\x1b[0m\x1b[K', full),
      *both, no=['\x1b'])
check('noise of the line', b'\xff\xfe\x00' + full.encode().replace(
    b'\n', b'\x00\n\x80'), *both)
check('brief', full, *both, options=['-b'], no=['Registers', 'PID:'])
check('nothing in it', 'hello\n', 'no address was found', status=1)
check('empty', '', 'no address was found', status=1)
check('a damaged list', new_format().replace(', build ID', ', bui'), '=>')
check('cut in the middle', full[:len(full) // 3], entry)
for bad, want in (([], 2), (['-x', '-'], 2), (['/nonexistent/log'], 2),
                  (['--help'], 0)):
    checks += 1
    if subprocess.run([sys.executable, SCRIPT] + bad, stdout=-3,
                      stderr=-3).returncode != want:
        failed += 1
        print('FAIL: exit status of', bad)

# Any damage at all: no exception, and every address stays harmless.
random.seed(1)
S.run_addr2line = lambda path, a: {x: [('f', 'g.c:1')] for x in a}
real_print, S.print = print, lambda *a, **k: None
Symbols, known = S.Symbols, {}
S.Symbols = lambda *a, **k: known.setdefault(a, None) or known.update(
    {a: Symbols(*a, **k)}) or known[a]
tree = S.Tree(R, False)
S.Tree = lambda *a: tree
data = (full + old_log + packaged('1.2-3')).encode()
for i in range(400):
    d = bytearray(data)
    for _ in range(random.choice((1, 5, 50, 500))):
        n = random.randrange(len(d))
        kind = random.randrange(4)
        if kind == 0:
            d[n] = random.randrange(256)
        elif kind == 1:
            del d[n:n + random.randrange(30)]
        elif kind == 2:
            d[n:n] = d[(m := random.randrange(len(d))):m + 40]
        else:
            d[n:n] = random.choice((b'f' * 16, b'+0x', b'-', b'(', b'\r',
                                    b'\n', b'0' * 40, b'[<', b'>] '))
        d = d or bytearray(b'x')
    open(T + '/fuzz.log', 'wb').write(d)
    checks += 1
    try:
        S.main(['-t', R, T + '/fuzz.log'])
    except Exception as e:
        failed += 1
        os.rename(T + '/fuzz.log', T + '/fuzz.failed')
        real_print('FAIL: damaged log %d: %r' % (i, e))
        break

# ---- the real tree ----
os.environ.pop('LIKEOS_SYMBOLS')
kernel = root + '/build/kernel.elf'
def nm(path):
    rows = []
    for l in output('nm', '-n', '-S', path).splitlines():
        f = l.split()
        if len(f) == 4 and f[2] in 'tT' and int(f[1], 16) > 16:
            rows.append((int(f[0], 16), int(f[1], 16), f[3]))
    return rows


def expected(path, addresses):
    text = subprocess.run(['addr2line', '-f', '-i', '-a', '-e', path],
                          input=''.join('0x%x\n' % a for a in addresses),
                          stdout=subprocess.PIPE, encoding='utf-8').stdout
    parts = re.split(r'(?m)^0x[0-9a-f]{16}\n', text)[1:]
    return [p.splitlines()[-1].split(' (')[0].rsplit('/', 1)[-1]
            for p in parts]


def lines_match(what, out, want):
    """The last line below each address is the function that is there."""
    global checks, failed
    blocks = re.findall(r'(?m)^.*\+0x[0-9a-f]+.*\n((?: +(?:=>)? .*\n)+)', out)
    checks += 1
    if len(blocks) != len(want):
        failed += 1
        print('FAIL: %s: %d of %d addresses resolved' % (
            what, len(blocks), len(want)))
        return
    for block, (name, where) in zip(blocks, want):
        last = block.splitlines()[-1]
        checks += 1
        if name.split('.')[0] not in last or not where.startswith('??') and \
                where not in last:
            failed += 1
            print('FAIL: %s: %s %s, got\n%s' % (what, name, where, block))


e = S.elf(kernel)
debug = e if e and e.has_lines() else None
if e and e.build_id and not debug:      # stripped, as the image has it
    debug = S.elf('%s/symbols/.build-id/%s/%s.debug' % (
        root, e.build_id[:2], e.build_id[2:]))
if debug:
    rows = nm(debug.path)
    picks = random.sample([r for r in rows if '.' not in r[2]], 25)
    log = 'Call Trace:\n' + ''.join(
        ' [<%016x>] %s+0x%x/0x%x\n' % (a + n // 2 + SLIDE, f, n // 2, n)
        for a, n, f in picks) + offset
    if build_id(kernel):
        log += 'Build ID: %s\n' % build_id(kernel)
    code, out = run(log, tree=root)
    # Whether it is one behind a call cannot be told by the test: both.
    lines_match('the real kernel', out, list(zip(
        [p[2] for p in picks],
        expected(debug.path, [a + n // 2 - e.after_call(a + n // 2)
                          for a, n, _ in picks]))))
    checks += 1
    if 'certain: build ID' not in out:
        failed += 1
        print('FAIL: the real kernel:', out[-300:])
else:
    print('note: no kernel with debug information, left out')
lib = root + '/build/xorg-sysroot/usr/lib/libpng16.so.16'
if os.path.exists(lib) and '.symtab' in S.Elf(lib).sections:
    picks = random.sample([r for r in nm(lib) if r[2].startswith('png_')], 20)
    e = S.Elf(lib)
    log = ''.join('at libpng16.so.16+0x%x (build ID %s)\n' % (
        a + 1, build_id(lib)) for a, n, _ in picks)
    code, out = run(log, tree=root)
    lines_match('the real libpng', out, list(zip(
        [p[2] for p in picks], expected(
            lib, [a + 1 - e.after_call(a + 1) for a, _, _ in picks]))))
else:
    print('note: no libpng in build/xorg-sysroot, left out')

if failed:
    print('symbolize: %d of %d checks FAILED' % (failed, checks))
    sys.exit(1)
print('symbolize: all %d checks passed' % checks)
END

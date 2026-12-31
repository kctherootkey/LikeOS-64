#!/usr/bin/env python3
"""Checks every program and library of an image staging tree.

usage: check-image-elf.py [-v] [STAGING-TREE]	(default build/ext4_staging)

What must hold for address space randomisation and memory protection to work:

  - position independent (ET_DYN): a program with a fixed address cannot be
    moved
  - PT_GNU_STACK is there and not executable
  - PT_GNU_RELRO is there: the tables the loader fills in become read-only
  - no text relocations: code is never written to
  - no segment is both writable and executable
  - the alignment of a segment is a power of two, and its place in the file
    fits its address
  - LikeOS's own programs have a build ID that is loaded with them, by which a
    crash log finds their debug information (host/symbolize.py)

Ports and packages get their build ID when they are built the next time;
those without one are counted (-v lists them) and are no error.

Exempt are the kernel, which the boot loader places, and the firmware in
/lib/firmware, which runs on other processors.

Exit status: 0 all is well, 1 something is not, 2 usage.

Copyright (C) 2026 The LikeOS Project
"""

import glob
import os
import re
import stat
import struct
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

ET_REL, ET_EXEC, ET_DYN = 1, 2, 3
EM_X86_64 = 62
PT_LOAD, PT_DYNAMIC, PT_NOTE = 1, 2, 4
PT_GNU_STACK, PT_GNU_RELRO = 0x6474e551, 0x6474e552
PF_X, PF_W = 1, 2
DT_NULL, DT_TEXTREL, DT_FLAGS = 0, 22, 30
DF_TEXTREL = 4
NT_GNU_BUILD_ID = 3
PAGE = 4096

EXEMPT = ('boot/kernel.elf',)
EXEMPT_DIRS = ('lib/firmware', 'usr/lib/firmware')

# Own programs whose name on the image is not that of a source file.
OWN = {
    'testlibc', 'cxxprobe', 'addgroup', 'delgroup', 'reboot', 'halt',
    'devctl', 'mediaplayer', 'imageviewer', 'explorer-backend-test',
    'ld-likeos.so', 'libc.so', 'libtestlib.so', 'libdlbase.so',
    'libdlchain.so', 'libgstlikeosaudio.so', 'liblikepkg-client.so',
    'tests',
}
# Libraries that need a patch or an option of the port against an executable
# stack, which a tree built before does not have: the package, and whether its
# sources have to be unpacked again for it (patches are applied then).
REBUILD = {'libffi.so': ('libffi', True), 'libgallium': ('mesa', True),
           'libicudata.so': ('icu', False)}
GTK3 = 'ports/xorg/gtk3'
# Built together with the WebKit port and as seldom as it.
WITH_PORT = {'anglecheck', 'gltile', 'cpucheck'}


def own_names():
    """The names LikeOS's own programs and libraries have on the image."""
    names = set(OWN)
    for pattern in ('user/bin/*.c', 'user/bin/tests/*.c',
                    'user/bin/tests/*.cpp', 'user/bin/shell/*.c'):
        for path in glob.glob(os.path.join(ROOT, pattern)):
            names.add(os.path.splitext(os.path.basename(path))[0])
    for path in glob.glob(os.path.join(ROOT, 'user/sbin/*/')) + \
            glob.glob(os.path.join(ROOT, 'user/bin/likepkg/')):
        names.add(os.path.basename(path.rstrip('/')))
    for path in glob.glob(os.path.join(ROOT, 'user/lib/lib*/')):
        names.add(os.path.basename(path.rstrip('/')) + '.so')
    return names - WITH_PORT


def is_own(path, names):
    base = os.path.basename(path)
    if path.startswith('Applications/'):
        return False
    return base in names or base.startswith('likeos-') or \
        re.sub(r'(\.so)\.[0-9.]+$', r'\1', base) in names


def old_build(name):
    """The entries of REBUILD for a library, unless the port has built it anew
    since the tree was made: then making the tree again is enough."""
    path = os.path.join(ROOT, 'build/xorg-sysroot/usr/lib', name)
    if os.path.isfile(path):
        with open(path, 'rb') as f:
            bad = (check(f, os.path.getsize(path)) or [[]])[0]
        if not any('executable stack' in what for what in bad):
            return []
    return [package for start, package in REBUILD.items()
            if name.startswith(start)]


def rebuild_hint(packages):
    """What to do about libraries of an older build."""
    gone = []
    for name, sources in sorted(packages):
        gone.append('%s/.stamps/%s' % (GTK3, name))
        if sources:
            gone += sorted(
                os.path.relpath(path.rstrip('/'), ROOT) for path in glob.glob(
                    os.path.join(ROOT, GTK3, name + '-[0-9]*/')))
    return ('build/xorg-sysroot has %s from before the port was changed.  To '
            'build it again:\n  rm -rf %s\n  make ports-gtk3\n'
            'and then the image.' % (
                ', '.join(name for name, _ in sorted(packages)),
                ' '.join(gone)))


def notes(data):
    """(name, type, description) of each note in the segment."""
    at = 0
    while at + 12 <= len(data):
        namesz, descsz, kind = struct.unpack_from('<III', data, at)
        at += 12
        name = data[at:at + namesz]
        at += (namesz + 3) & ~3
        desc = data[at:at + descsz]
        at += (descsz + 3) & ~3
        yield name, kind, desc


def check(f, size):
    """(problems, build ID or None) of an open ELF file; None when it is not
    one that is loaded into a process."""
    head = f.read(64)
    if len(head) < 64:
        return ['the ELF header is cut off'], None
    if head[4] != 2 or head[5] != 1 or \
            struct.unpack_from('<H', head, 18)[0] != EM_X86_64:
        return ['not a program for this machine (x86-64)'], None
    kind = struct.unpack_from('<H', head, 16)[0]
    if kind == ET_REL:
        return None
    phoff, = struct.unpack_from('<Q', head, 32)
    phentsize, phnum = struct.unpack_from('<HH', head, 54)
    bad = []
    if kind == ET_EXEC:
        bad.append('has a fixed address (ET_EXEC): link it with -pie')
    elif kind != ET_DYN:
        bad.append('is neither a program nor a library (e_type %d)' % kind)
    if phentsize != 56 or not phnum or phoff + 56 * phnum > size:
        return bad + ['damaged program headers'], None
    f.seek(phoff)
    table = f.read(56 * phnum)
    headers = [struct.unpack_from('<IIQQQQQQ', table, 56 * i)
               for i in range(phnum)]

    stack = [h for h in headers if h[0] == PT_GNU_STACK]
    if not stack:
        bad.append('does not say whether it needs an executable stack '
                   '(no PT_GNU_STACK)')
    elif stack[0][1] & PF_X:
        bad.append('asks for an executable stack')
    if not any(h[0] == PT_GNU_RELRO for h in headers):
        bad.append('has no RELRO segment: link it with -z relro')

    loaded = []
    for kind, flags, offset, vaddr, _, filesz, memsz, align in headers:
        if kind != PT_LOAD:
            continue
        where = 'the segment at 0x%x ' % vaddr
        loaded.append((vaddr, vaddr + filesz))
        if flags & PF_W and flags & PF_X:
            bad.append(where + 'is writable and executable')
        if align & (align - 1):
            bad.append(where + 'has the alignment 0x%x, not a power of two'
                       % align)
        elif (vaddr - offset) % max(align, PAGE):
            bad.append(where + 'does not fit its file offset 0x%x' % offset)
        if offset + filesz > size:
            bad.append(where + 'lies past the end of the file')
        if memsz < filesz:
            bad.append(where + 'is smaller in memory than in the file')
    if not loaded:
        bad.append('has nothing to load')

    build_id = None
    for kind, _, offset, vaddr, _, filesz, _, _ in headers:
        if kind not in (PT_DYNAMIC, PT_NOTE) or filesz > 1 << 20:
            continue
        f.seek(offset)
        data = f.read(filesz)
        if kind == PT_DYNAMIC:
            for tag, value in struct.iter_unpack(
                    '<QQ', data[:len(data) & ~15]):
                if tag == DT_NULL:
                    break
                if tag == DT_TEXTREL or \
                        tag == DT_FLAGS and value & DF_TEXTREL:
                    bad.append('has text relocations: compile it with -fPIC')
                    break
        elif any(a <= vaddr and vaddr + filesz <= b for a, b in loaded):
            for name, note, desc in notes(data):
                if name == b'GNU\0' and note == NT_GNU_BUILD_ID and desc:
                    build_id = desc.hex()
    return bad, build_id


def elf_files(tree):
    todo = ['']
    while todo:
        directory = todo.pop()
        with os.scandir(os.path.join(tree, directory)) as entries:
            for e in sorted(entries, key=lambda e: e.name):
                path = os.path.join(directory, e.name)
                if e.is_dir(follow_symlinks=False):
                    if path not in EXEMPT_DIRS:
                        todo.append(path)
                elif e.is_file(follow_symlinks=False) and \
                        path not in EXEMPT:
                    with open(e.path, 'rb') as f:
                        if f.read(4) == b'\x7fELF':
                            f.seek(0)
                            st = os.fstat(f.fileno())
                            assert stat.S_ISREG(st.st_mode)
                            yield path, f, st.st_size


def main(argv):
    verbose = '-v' in argv
    args = [a for a in argv if a != '-v']
    if len(args) > 1 or any(a.startswith('-') for a in args):
        print(__doc__.split('\n\n')[1], file=sys.stderr)
        return 2
    tree = args[0] if args else os.path.join(ROOT, 'build/ext4_staging')
    if not os.path.isdir(tree):
        print('check-image-elf.py: no directory ' + tree, file=sys.stderr)
        return 2
    names = own_names()
    count = errors = 0
    without = []
    rebuild = set()
    for path, f, size in elf_files(tree):
        result = check(f, size)
        if result is None:
            continue
        count += 1
        bad, build_id = result
        if not build_id:
            if is_own(path, names):
                bad.append('has no build ID that is loaded with it: link it '
                           'with --build-id=sha1')
            else:
                without.append(path)
        for what in bad:
            errors += 1
            print('ERROR: /%s %s' % (path, what))
            if 'executable stack' in what:
                rebuild.update(old_build(os.path.basename(path)))
    if not count:
        print('ERROR: %s holds no program at all' % tree)
        return 1
    if without:
        print('note: %d of %d programs and libraries, all of ports and '
              'packages, have no build ID yet%s' % (
                  len(without), count, ':' if verbose else ' (-v lists them)'))
        if verbose:
            for path in sorted(without):
                print('  /' + path)
    if rebuild:
        print(rebuild_hint(rebuild))
    if errors:
        print('%s: %d errors in %d programs and libraries '
              '(host/check-image-elf.py says what they mean)' % (
                  tree, errors, count))
        return 1
    print('%s: %d programs and libraries checked: position independent, '
          'protected, fine' % (tree, count))
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))

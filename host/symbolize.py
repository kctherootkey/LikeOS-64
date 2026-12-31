#!/usr/bin/env python3
"""Turns a LikeOS crash log into functions, source files and lines.

usage: symbolize.py [-b] [-f] [-k KERNEL] [-t TREE] LOG|-

  LOG         the log as it was copied from the console, the serial line, dmesg
              or a terminal; - reads standard input
  -b          brief: only the lines that have an address in them
  -f          when the log names a build that is not here, use the file of the
              same name all the same.  The answers may then be plainly wrong
  -k KERNEL   an unstripped kernel to use, whatever the log says
  -t TREE     another source tree than the one this script is in

How to:  save the log to a file (on LikeOS "dmesg > /root/crash.log", or copy
it from the terminal, or type off a photo the lines from "RIP" to "Build ID"),
bring it to this computer and run

    host/symbolize.py crash.log

The kernel and the programs may lie at other addresses at every start: how far
each was moved is in the log, nothing has to be given.  Look at the last lines
of the answer: "certain" means that the build ID in the log is that of the
file used here.

The log is printed again, and below each line with an address follows what is
there, an inlined function first and then the ones it was inlined into:

     [<ffffffff80a01234>] ext4_read+0x54/0x120
        => page_wait  kernel/mm/pagecache.c:88  (inlined)
           ext4_read  kernel/fs/ext4/file.c:310

The end says which files were used, and how certain it is that they are what
was running.  Nothing leaves this computer.  Exit status: 0 something was
found, 1 nothing was, 2 usage.


What is understood
------------------

Numbers are hexadecimal, with or without 0x and leading zeros where a line
below shows either.  Colours, carriage returns, time stamps and other text
in front of a line do no harm, and lines may come in any order inside of one
report.

Kernel:

    Kernel Offset: 0x1a000000 from 0xffffffff80000000
        How far the kernel was moved from the address it was linked for.
    Build ID: 0123...			(or "Kernel Build ID:")
        Alone on its line: that of the kernel.
    [<ffffffff9a001234>] name+0x12/0x80
        An address of a trace, the function, the offset in it and its size.
        "? " before the name marks a guess.  The name may be missing.
    name+0x12/0x80
        The same without the address, anywhere in a line: what the kernel
        prints now.  When several functions have the name and the size, all
        are shown.
    RIP       : 0xffffffff9a001234	RIP: name+0x12/0x80	RIP %016llx
    RIP: 0008:name+0x12/0x80
        Where it happened.

Programs (from "USERSPACE CRASH" to the next report):

    00007f0012340000-00007f0012350000 /lib/libfoo.so.1 (load bias 0x7f0012340000, build ID 0123...)
        A loaded file.  Run-time address = load bias + address in the file as
        readelf and addr2line use it.  "build ID none" when it has none.
        [vdso] is the kernel's own library.  Instead of both it may say
        "(load bias unknown)".
    libfoo.so.1+0x1234 (build ID 0123...)
        An address in a file, load bias already taken off.  A name or a whole
        path; the build ID may be missing when the file is in the list above,
        and its first digits are enough.
    libfoo.so.1@0x1234
        The distance from the beginning of the file, when nothing else is
        known.
    cat[44]: segfault at 10 ip ... in libfoo.so.1[1234,7f0012340000+5000] (build ID 0123...)
        The whole crash in one line; 1234 is the address in the file.
    Process:   name
    RIP:       00007f0012341234
    000000700000a000-000000700000b000 r-x- file  <== RIP
        An older kernel's list, which names no file: the files are found by
        the sizes of their segments.
    000000700000a123  = 000000700000a000 + 0x123
        An older kernel's value from the stack.

Below a heading with "call chain" in it, and in a dump of the stack, are values
that may be return addresses.  One that does not stand behind a call
instruction is not, and is left out.


How a file is found
-------------------

By the build ID: in symbols/ (host/install-debug.sh), in build/ and in the
trees of the ports.  Without one in the log by the name: the file as the image
or the package in packages/out has it, and then the unstripped file with the
very same code.  That is right only if the system in question runs this build,
which the output says.

addr2line and nm are started once for each file.

Copyright (C) 2026 The LikeOS Project
"""

import bisect
import collections
import getopt
import glob
import hashlib
import importlib.util
import json
import os
import re
import struct
import subprocess
import sys
import tempfile
import zipfile
import zlib

KERNEL_LINK_BASE = 0xffffffff80000000
KERNEL_LOW = 0xffff800000000000
# Where programs and the loader were before their addresses were random.
OLD_PROGRAM_BASE, OLD_LOADER_BASE = 0x400000, 0x7f0000000000
PT_LOAD, PT_NOTE = 1, 4
LINE_MAX = 4000
SHT_SYMTAB, SHT_NOBITS, SHT_DYNSYM = 2, 8, 11


def fail(text):
    print('symbolize.py: ' + text, file=sys.stderr)
    sys.exit(2)


def tool(args, text=''):
    env = dict(os.environ, LC_ALL='C')
    try:
        return subprocess.run(args, input=text, stdout=subprocess.PIPE,
                              stderr=subprocess.DEVNULL, env=env,
                              encoding='utf-8', errors='replace').stdout
    except OSError as e:
        fail('%s: %s' % (args[0], e.strerror))


# ---- ELF files -------------------------------------------------------------

class NotElf(Exception):
    pass


class Elf:
    """What is needed of an ELF file, read when it is asked for."""

    def __init__(self, path):
        self.path = path
        self._sections = None
        try:
            with open(path, 'rb') as f:
                head = f.read(4096)
                self.size = os.fstat(f.fileno()).st_size
                if len(head) < 64 or head[:6] != b'\x7fELF\x02\x01':
                    raise NotElf(path)
                phoff, self.shoff = struct.unpack_from('<QQ', head, 32)
                phentsize, phnum, _, self.shnum, self.shstr = \
                    struct.unpack_from('<HHHHH', head, 54)
                end = phoff + 56 * phnum
                if phnum and (phentsize != 56 or end > self.size):
                    raise NotElf(path)
                if end > len(head):
                    f.seek(phoff)
                    table = f.read(56 * phnum)
                else:
                    table = head[phoff:end]
                self.loads = []         # (vaddr, offset, filesz, memsz, flags)
                self.build_id = None
                for kind, flags, off, vaddr, _, filesz, memsz, _ in \
                        struct.iter_unpack('<IIQQQQQQ', table):
                    if kind == PT_LOAD:
                        self.loads.append((vaddr, off, filesz, memsz, flags))
                    elif kind == PT_NOTE and filesz < 65536 and \
                            not self.build_id:
                        if off + filesz <= len(head):
                            data = head[off:off + filesz]
                        else:
                            f.seek(off)
                            data = f.read(filesz)
                        self.build_id = note_build_id(data)
        except (OSError, struct.error):
            raise NotElf(path)

    @property
    def sections(self):
        """name -> (type, address, offset, size)"""
        if self._sections is None:
            self._sections = {}
            try:
                with open(self.path, 'rb') as f:
                    f.seek(self.shoff)
                    raw = f.read(64 * self.shnum)
                    table = list(struct.iter_unpack('<IIQQQQIIQQ', raw))
                    f.seek(table[self.shstr][4])
                    names = f.read(table[self.shstr][5])
            except (OSError, struct.error, IndexError):
                return self._sections
            for name, kind, _, addr, off, size, _, _, _, _ in table:
                name = names[name:names.find(b'\0', name)]
                self._sections[name.decode('latin-1')] = kind, addr, off, size
            if not self.build_id and '.note.gnu.build-id' in self._sections:
                _, _, off, size = self._sections['.note.gnu.build-id']
                with open(self.path, 'rb') as f:
                    f.seek(off)
                    self.build_id = note_build_id(f.read(size))
        return self._sections

    def has_lines(self):
        return '.debug_info' in self.sections or \
            '.zdebug_info' in self.sections

    def has_symbols(self):
        return '.symtab' in self.sections

    def quality(self):
        return 2 * self.has_lines() + self.has_symbols()

    def has_code(self):
        text = self.sections.get('.text')
        return bool(text) and text[0] != SHT_NOBITS

    def code(self):
        """The same for two files made of the same link, stripped or not."""
        if not self.has_code():
            return None
        _, addr, off, size = self.sections['.text']
        with open(self.path, 'rb') as f:
            f.seek(off)
            return addr, size, hashlib.sha1(f.read(size)).digest()

    def in_code(self, addr):
        return any(flags & 1 and v <= addr < v + memsz
                   for v, _, _, memsz, flags in self.loads)

    def at_offset(self, offset):
        """The address of a byte of the file."""
        for v, off, filesz, _, _ in self.loads:
            if off & ~0xfff <= offset < off + filesz:
                return offset - off + v
        return None

    def read(self, addr, length):
        for v, off, filesz, _, _ in self.loads:
            if v <= addr and addr + length <= v + filesz:
                with open(self.path, 'rb') as f:
                    f.seek(off + addr - v)
                    return f.read(length)
        return b''

    def after_call(self, addr):
        """Does a call instruction end at this address?"""
        code = self.read(addr - 7, 7)
        if len(code) < 7:
            return False
        if code[2] == 0xe8:
            return self.in_code(
                addr + struct.unpack('<i', code[3:])[0] & (1 << 64) - 1)
        # FF /2, a call through a register or memory
        for n in range(2, 8):
            if code[-n] != 0xff or code[1 - n] >> 3 & 7 != 2:
                continue
            mod, rm = code[1 - n] >> 6, code[1 - n] & 7
            length = 2 + (0, 1, 4, 0)[mod]
            if mod != 3 and rm == 4:
                length += 1
                if n >= 3 and mod == 0 and code[2 - n] & 7 == 5:
                    length += 4
            elif mod == 0 and rm == 5:
                length += 4
            if length == n:
                return True
        return False


def note_build_id(data):
    at = 0
    while at + 12 <= len(data):
        namesz, descsz, kind = struct.unpack_from('<III', data, at)
        at += 12
        name = data[at:at + namesz]
        at += (namesz + 3) & ~3
        if name == b'GNU\0' and kind == 3:
            return data[at:at + descsz].hex() or None
        at += (descsz + 3) & ~3
    return None


def elf(path):
    try:
        return Elf(path)
    except NotElf:
        return None


class Symbols:
    """The functions of a file, by name and by address."""

    def __init__(self, path, dynamic=False):
        self.addresses, self.names, self.sizes = [], [], []
        self.by_name = collections.defaultdict(list)
        args = ['nm', '-n', '-S', '--defined-only']
        for line in tool(args + ['-D'] * dynamic + [path]).splitlines():
            f = line.split()
            if len(f) == 3:
                f.insert(1, '0')
            if len(f) != 4 or f[2] not in 'tTwWi':
                continue
            addr = int(f[0], 16)
            name = f[3].split('@')[0] if dynamic else f[3]
            self.addresses.append(addr)
            self.names.append(name)
            self.sizes.append(int(f[1], 16))
            self.by_name[name].append(addr)

    def lookup(self, addr):
        """(name, offset, size) of the last symbol that begins before."""
        i = bisect.bisect_right(self.addresses, addr) - 1
        if i < 0:
            return None
        return self.names[i], addr - self.addresses[i], self.sizes[i]

    def room(self, addr):
        """From this symbol to the next, which is what the kernel prints as
        the size of a function."""
        i = bisect.bisect_right(self.addresses, addr)
        return self.addresses[i] - addr if i < len(self.addresses) else 0


# ---- where files are -------------------------------------------------------

class Match:
    """A file of the log, and what stands for it here."""

    def __init__(self, name):
        self.name = name
        self.debug = None       # Elf with symbols or line numbers
        self.binary = None      # Elf with the code
        self.sure = False       # it is what was running
        self.likely = False     # nothing speaks against it, and much for it
        self.how = []           # how it was found, or why not
        self.wanted = {}        # address -> frames, filled in by resolve()

    def ok(self):
        return self.debug is not None


class Tree:
    def __init__(self, root, force):
        self.root = root
        self.force = force
        self.symbols = os.environ.get('LIKEOS_SYMBOLS') or \
            os.path.join(root, 'symbols')
        self.staging = os.path.join(root, 'build/ext4_staging')
        self._index = self._files = self._ids = None
        self._image = None
        self._packages = None
        self._matches = {}
        self.scratch = None

    def rel(self, path):
        if path.startswith(self.root + '/'):
            return path[len(self.root) + 1:]
        if self.scratch and path.startswith(self.scratch.name + '/'):
            return path[len(self.scratch.name) + 1:]
        return path

    # -- symbols/

    def index(self):
        """(kind, build ID, name) of what is stored, the newest first."""
        if self._index is None:
            self._index = []
            try:
                with open(os.path.join(self.symbols, 'index'),
                          errors='replace') as f:
                    for line in f:
                        p = line.rstrip('\n').split('\t', 3)
                        if len(p) == 4:
                            self._index.append(tuple(p[1:]))
            except OSError:
                pass
            self._index.reverse()
        return self._index

    def stored(self, build_id):
        return elf(os.path.join(self.symbols, '.build-id', build_id[:2],
                                build_id[2:] + '.debug'))

    def full_id(self, digits):
        """A build ID of which the log has only the first digits."""
        if len(digits) >= 40:
            return digits
        found = {digits[:2] + os.path.basename(p)[:-len('.debug')]
                 for p in glob.glob(os.path.join(
                     self.symbols, '.build-id', digits[:2],
                     digits[2:] + '*.debug'))}
        found |= {i for _, i, _ in self.index() if i.startswith(digits)}
        if not found:
            self.with_id(digits)
            found = {i for i in self._ids if i.startswith(digits)}
        return found.pop() if len(found) == 1 else digits

    # -- files of the image, of the build and of the ports

    @staticmethod
    def walk(top):
        for directory, dirs, names in os.walk(top):
            dirs.sort()
            for name in sorted(names):
                path = os.path.join(directory, name)
                if os.path.islink(path):
                    continue
                try:
                    with open(path, 'rb') as f:
                        if f.read(4) != b'\x7fELF':
                            continue
                except OSError:
                    continue
                e = elf(path)
                if e:
                    yield e

    def image(self):
        """The programs and libraries of the image."""
        if self._image is None:
            self._image = list(self.walk(self.staging))
        return self._image

    def files(self):
        """Those that may have their symbols still."""
        if self._files is None:
            build = os.path.join(self.root, 'build')
            self._files = []
            try:
                for name in sorted(os.listdir(build)):
                    path = os.path.join(build, name)
                    if os.path.isfile(path) and not os.path.islink(path) and \
                            not name.endswith(('.img', '.iso', '.o')):
                        e = elf(path)
                        if e and e.loads:
                            self._files.append(e)
            except OSError:
                pass
            for top in ('build/xorg-sysroot/usr',
                        'ports/xorg/packages/.sysroot/usr'):
                for sub in ('lib', 'bin', 'sbin', 'libexec'):
                    self._files += self.walk(
                        os.path.join(self.root, top, sub))
        return self._files

    def with_id(self, build_id):
        if self._ids is None:
            self._ids = collections.defaultdict(list)
            for e in self.files() + self.image():
                if e.build_id:
                    self._ids[e.build_id].append(e)
        return self._ids.get(build_id, [])

    # -- by build ID

    def by_id(self, m, build_id):
        found = []
        stored = self.stored(build_id)
        if stored:
            found.append(stored)
        for _, i, name in self.index():
            if i == build_id:
                e = elf(os.path.join(self.root, name))
                if e and e.build_id == i:
                    found.append(e)
        if not any(e.has_code() for e in found):
            found += self.with_id(build_id)
        if not found:
            return False
        m.debug = max(found, key=Elf.quality)
        m.binary = next((e for e in found if e.has_code()), None)
        m.sure = True
        m.how.append('build ID %s' % build_id[:12])
        return True

    # -- by name

    def in_image(self, name):
        """The path in the staging tree that a path of the system leads to."""
        path, hops = name.strip('/'), 0
        done = ''
        todo = path.split('/')
        while todo:
            part = todo.pop(0)
            if part in ('', '.'):
                continue
            if part == '..':
                done = os.path.dirname(done)
                continue
            at = os.path.join(self.staging, done, part)
            if os.path.islink(at) and hops < 20:
                hops += 1
                target = os.readlink(at)
                if target.startswith('/'):
                    done = ''
                todo = target.split('/') + todo
                continue
            done = os.path.join(done, part)
        at = os.path.join(self.staging, done)
        return at if done and os.path.isfile(at) else None

    def packages(self):
        """package id -> (archive, version) of packages/out"""
        if self._packages is None:
            self._packages = {}
            for path in sorted(glob.glob(os.path.join(
                    self.root, 'packages/out/*/index.json'))):
                try:
                    with open(path) as f:
                        for p in json.load(f)['packages']:
                            self._packages[p['manifest']['id']] = (
                                os.path.join(os.path.dirname(path),
                                             p['file']),
                                p['manifest']['version'])
                except (OSError, ValueError, KeyError, TypeError):
                    continue
        return self._packages

    def from_package(self, m, name):
        """The file of a package that is not on the image; None when the log's
        version of the package is not the one here, False when it is not in a
        package at all."""
        p = re.match(r'/(?:Applications|usr/lib/likeos)/([^/]+\.[^/]+)/'
                     r'versions/([^/]+)/(.+)', name)
        if not p or p[1] not in self.packages():
            return False
        archive, version = self.packages()[p[1]]
        if version != p[2] and not self.force:
            m.how.append('the log is of version %s of the package %s, here '
                         'is %s' % (p[2], p[1], version))
            return None
        # The name is whatever somebody has put into the log.
        parts = p[3].split('/')
        if not all(parts) or '.' in parts or '..' in parts or '\0' in p[3]:
            return False
        try:
            with zipfile.ZipFile(archive) as z:
                data = z.read('files/' + p[3])
            if not self.scratch:
                self.scratch = tempfile.TemporaryDirectory(
                    prefix='symbolize-')
            top = os.path.realpath(self.scratch.name)
            out = os.path.realpath(os.path.join(
                top, os.path.basename(archive), p[3]))
            if os.path.commonpath((top, out)) != top:
                return False
            os.makedirs(os.path.dirname(out), exist_ok=True)
            with open(out, 'wb') as f:
                f.write(data)
        except (OSError, KeyError, ValueError, zipfile.BadZipFile,
                RuntimeError, NotImplementedError, zlib.error):
            return False
        m.how.append('package %s %s' % (p[1], version))
        return elf(out) or False

    def package_source(self, name):
        """The unstripped file a package's file is made of, as the builder of
        the packages finds it."""
        p = re.match(r'/(?:Applications|usr/lib/likeos)/([^/]+)/'
                     r'versions/[^/]+/(.+)', name)
        tool_path = os.path.join(self.root, 'host/lpkg-build.py')
        if not p or p[1] not in self.packages() or \
                not os.path.isfile(tool_path):
            return None
        recipe = os.path.join(self.root, 'packages', os.path.basename(
            self.packages()[p[1]][0])[:-len('.lpkg')])
        try:
            spec = importlib.util.spec_from_file_location('lpkg', tool_path)
            lpkg = importlib.util.module_from_spec(spec)
            sys.dont_write_bytecode = True
            spec.loader.exec_module(lpkg)
            entry = lpkg.Recipe(recipe, lpkg.Sources([])).files[p[2]]
            return elf(entry.src) if entry.src else None
        except Exception:       # not built here, or a recipe with an error
            return None

    def by_name(self, m, name):
        base = os.path.basename(name)
        if base == '[vdso]':
            base = name = 'vdso.so'
        ref = None
        if name.startswith('/'):
            path = self.in_image(name)
            ref = elf(path) if path else None
            if not ref:
                ref = self.from_package(m, name)
                if ref is None:
                    return False
        if not ref:
            named = [e for e in self.image()
                     if os.path.basename(e.path) == base]
            if not named:
                # a soname is a link to the file
                named = self.linked(base)
            if len({e.code() for e in named}) > 1:
                m.how.append('several files on the image have this name; '
                             'this is the first of %s' % ', '.join(
                                 self.rel(e.path) for e in named))
            ref = named[0] if named else None

        candidates = []
        if ref and ref.build_id:
            stored = self.stored(ref.build_id)
            if stored:
                candidates.append(stored)
            candidates += self.with_id(ref.build_id)
        else:
            source = self.package_source(name) if ref else None
            if source:
                candidates.append(source)
            real = os.path.basename(ref.path) if ref else base
            for e in self.files():
                if os.path.basename(e.path) in (real, base):
                    candidates.append(e)
            if ref:
                code = ref.code()
                same = [e for e in candidates if e.code() == code]
                if candidates and not same:
                    m.how.append('the unstripped %s has been built again '
                                 'since' % self.rel(candidates[0].path))
                candidates = same
        if ref:
            candidates.append(ref)
            m.binary = ref
        if not candidates:
            return False
        m.debug = max(candidates, key=Elf.quality)
        if not m.binary and m.debug.has_code():
            m.binary = m.debug
        return True

    def linked(self, base):
        found = []
        for sub in ('lib', 'usr/lib', 'usr/lib/likeos/lib', 'bin', 'sbin',
                    'usr/bin', 'usr/sbin', 'usr/local/bin'):
            path = self.in_image(os.path.join(sub, base))
            e = elf(path) if path else None
            if e:
                found.append(e)
        return found

    # -- both

    def find(self, name, build_id):
        key = name, build_id
        if key in self._matches:
            return self._matches[key]
        m = self._matches[key] = Match(name)
        if build_id and self.by_id(m, self.full_id(build_id)):
            return m
        if build_id:
            here = Match(name)
            found = self.by_name(here, name)
            other = here.binary or here.debug
            if found and other.build_id:
                m.how.append('the log is of another build: its build ID is '
                             '%s, that of %s here is %s' % (
                                 build_id[:12], self.rel(other.path),
                                 other.build_id[:12]))
            elif found:
                m.how.append('the log is of another build: its file has the '
                             'build ID %s, %s here has none' % (
                                 build_id[:12], self.rel(other.path)))
            else:
                m.how.append('no file with the build ID %s, nor one of this '
                             'name' % build_id[:12])
            if found and self.force:
                m.debug, m.binary = here.debug, here.binary
                m.how += here.how + ['used all the same (-f)']
            return m
        if self.by_name(m, name):
            m.how.append('the log has no build ID for it: right only if that '
                         'system runs what is built here')
        elif not m.how:
            m.how.append('there is no file of this name here')
        return m


# ---- the kernel ------------------------------------------------------------

class Kernel:
    """Which kernel it was, and how far it was moved."""

    def __init__(self, tree, given, log):
        self.tree = tree
        self.offsets = log.offsets          # [(line number, offset)]
        self.match = Match('kernel')
        self.symbols = None
        self.derived = None
        named = [(a.addr, a.symbol, a.offset, a.size)
                 for a in log.addresses if a.kernel and a.symbol]
        wanted = [a for a in log.addresses if a.kernel]
        if not wanted:
            return
        m = self.match
        ids = log.kernel_ids
        if given:
            m.debug = elf(given)
            if not m.debug:
                fail(given + ': no ELF file')
            m.sure = bool(ids) and m.debug.build_id in ids
            m.how.append('given with -k')
            if ids and not m.sure:
                m.how.append('the log is of another build, %s' % ids[-1][:12])
        elif ids:
            # Several boots in one log: the last is the one of interest.
            tree.by_id(m, ids[-1])
            if len(set(ids)) > 1:
                m.how.append('the log has %d kernels in it, this is the last'
                             % len(set(ids)))
            if not m.ok():
                m.how.append('no kernel with the build ID %s in symbols/ or '
                             'build/' % ids[-1][:12])
                if not tree.force:
                    return
        if not m.ok():
            self.choose(named)
            if not m.ok():
                m.how.append('no unstripped kernel in build/ or symbols/')
                return
        elif m.debug:
            self.symbols = Symbols(m.debug.path)
        good, total = self.check(self.symbols, named)
        if good < total:
            m.how.append('%d of %d functions named in the log are not at that '
                         'place in it' % (total - good, total))
            m.sure = False
            if good * 2 < total:
                m.how.append('it is not the kernel of this log')
                if not tree.force:
                    m.debug = None
        elif total and not m.sure and not given:
            m.likely = total > 2
            m.how.append('no build ID in the log, but all %d functions it '
                         'names are where it says' % total)
        elif not m.sure and not given:
            m.how.append('no build ID in the log, and no names to check it '
                         'by: right only if that system runs this kernel')
        if not m.ok() or m.debug.has_code():
            m.binary = m.debug
        elif not m.binary and m.debug.build_id:
            m.binary = next((e for e in tree.with_id(m.debug.build_id)
                             if e.has_code()), None)

    def candidates(self):
        e = elf(os.path.join(self.tree.root, 'build/kernel.elf'))
        if e and e.has_symbols():
            yield e
        for kind, build_id, _ in self.tree.index():
            if kind == 'kernel' and not (e and build_id == e.build_id):
                stored = self.tree.stored(build_id)
                if stored:
                    yield stored

    def choose(self, named):
        """Without a build ID: the one that has the functions where the log
        says, or else the last that was built."""
        best = None
        for e in self.candidates():
            symbols = Symbols(e.path)
            good, total = self.check(symbols, named)
            if best is None or good > best[0]:
                best = good, e, symbols, self.derived
            if good == total:
                break
        if best:
            _, self.match.debug, self.symbols, self.derived = best

    def check(self, symbols, named):
        """(how many of the named addresses fit, of how many)"""
        votes = collections.Counter()
        good = 0
        pairs = [n for n in named if n[0]]
        for addr, name, offset, _ in pairs:
            for value in set(symbols.by_name.get(name, ())):
                slide = addr - offset - value
                if not slide & 0xfff:
                    votes[slide] += 1
        self.derived = None
        if votes:
            self.derived, good = votes.most_common(1)[0]
            # Two boots in one log have two: every line counts that fits one.
            known = {o for _, o in self.offsets}
            good = sum(any(addr - offset - value == s
                           for value in symbols.by_name.get(name, ())
                           for s in known | {self.derived})
                       for addr, name, offset, _ in pairs)
        rest = [n for n in named if not n[0]]
        good += sum(1 for _, name, _, _ in rest if name in symbols.by_name)
        return good, len(named)

    def file_address(self, a):
        """The address in the kernel file, or None."""
        if not self.match.ok():
            return None
        s = self.symbols
        if a.symbol:
            values = s.by_name.get(a.symbol, ())
            if a.addr:
                slides = [o for _, o in self.offsets]
                if self.derived is not None:
                    slides.append(self.derived)
                for v in values:
                    if a.addr - a.offset - v in slides:
                        return v + a.offset
                return None
            # Functions of the same name: the size tells them apart.
            fit = sorted({v for v in values if s.room(v) == a.size})
            if not fit and len(set(values)) == 1:
                fit = values[:1]
            a.others = [v + a.offset for v in fit[1:]]
            return fit[0] + a.offset if fit else None
        slide = 0
        later = [o for n, o in self.offsets if n >= a.line]
        if later:
            slide = later[0]
        elif self.offsets:
            slide = self.offsets[-1][1]
        elif self.derived is not None:
            slide = self.derived
        addr = a.addr - slide
        return addr if self.match.debug.in_code(addr) else None


# ---- the log ---------------------------------------------------------------

CONTROL = re.compile(
    r'\x1b\][^\x07\x1b]*(?:\x07|\x1b\\)|\x1b\[[0-?]*[ -/]*[@-~]|\x1b[@-_]|'
    r'[\x00-\x08\x0b-\x1f\x7f\ufffd]')
HEX = r'(?:0x)?([0-9a-f]+)'
ADDR = r'(?<![0-9a-zA-Z_])(?:0x)?([0-9a-f]{16})(?![0-9a-zA-Z_])'
RE_OFFSET = re.compile(r'Kernel Offset:\s*(-?)(?:0x)?([0-9a-f]+)', re.I)
RE_KERNEL_ID = re.compile(
    r'(?:^|[\]:]\s*|\s)(?:Kernel )?Build ID:\s*([0-9a-f]{16,})\s*$', re.I)
RE_MODULE = re.compile(
    r'(?<![0-9a-zA-Z_])(?:0x)?([0-9a-f]{5,16})-(?:0x)?([0-9a-f]{5,16})\s+'
    r'(\S.*?)\s*\(load bias (?:' + HEX +
    r'(?:,\s*build ID ([0-9a-f]{8,}|none|unknown))?|unknown)\)')
RE_REGION = re.compile(
    r'(?<![0-9a-zA-Z_])([0-9a-f]{16})-([0-9a-f]{16}) ([r-][w-][x-])-?'
    r'( file)?(?!\S)')
RE_CHAIN = re.compile(ADDR + r'\s+= ([0-9a-f]{16}) \+ 0x([0-9a-f]+)')
RE_TRACE = re.compile(r'\[<([0-9a-f]{16})>\](?:\s+(?:\? )?([A-Za-z_.$][\w.$]*)'
                      r'\+0x([0-9a-f]+)/0x([0-9a-f]+))?')
RE_SYMBOL = re.compile(r'(?<![\w.$/])([A-Za-z_.$][\w.$]*)\+0x([0-9a-f]+)/'
                       r'0x([0-9a-f]+)')
RE_IN_FILE = re.compile(
    r'([^\s()=@]+)([+@])0x([0-9a-f]+)(?![0-9a-f/])'
    r'(?:\s*\(build ID ([0-9a-f]{8,}|none|unknown)\))?')
RE_SEGFAULT = re.compile(
    r' ip [0-9a-f]+ .* in (\S+)\[([0-9a-f]+),[0-9a-f]+\+[0-9a-f]+\]'
    r'(?:\s*\(build ID ([0-9a-f]{8,}|none|unknown)\))?')
# Lines about data: no function is at these addresses.
RE_DATA = re.compile(r'\b(?:Fault VA|RSP):\s')
RE_RIP = re.compile(r'\bRIP\b[^0-9a-zA-Z<]{0,14}(?:0x)?([0-9a-f]{16})(?!\w)')
RE_DUMP = re.compile(r'(?<![0-9a-zA-Z_])[0-9a-f]{16}: ([0-9a-f]{16})'
                     r' ([0-9a-f]{16})\s*$')
RE_PROCESS = re.compile(r'\bProcess:\s+(\S.*?)\s*$')

Region = collections.namedtuple('Region', 'start end prot file')
Module = collections.namedtuple('Module', 'start end name bias build_id')


class Address:
    """Something in a line to look up."""

    def __init__(self, line, report, addr=None, kernel=False, symbol=None,
                 offset=0, size=0, exact=False, guess=False, module=None,
                 build_id=None, in_file=False):
        self.line, self.report, self.addr = line, report, addr
        self.kernel, self.symbol = kernel, symbol
        self.offset, self.size = offset, size
        self.exact = exact      # an instruction, not a return address
        self.guess = guess      # a value from the stack
        self.module, self.build_id = module, build_id
        self.in_file = in_file  # offset is that in the file
        self.others = []        # where else it may be
        self.exact_at = self.looks = None       # at each of these places
        self.match = self.at = None
        self.drop = False


class Report:
    """One crash of a program, or what is around it."""

    def __init__(self):
        self.process = None
        self.modules = []
        self.regions = []
        self.values = []        # from the stack


def none_id(text):
    return None if text in (None, 'none', 'unknown') else text


class Log:
    def __init__(self, text):
        self.lines = []
        self.addresses = []
        self.offsets = []
        self.kernel_ids = []
        self.rips = set()
        self.rip_symbols = set()
        report = Report()
        chain = False
        for n, raw in enumerate(re.split(r'\r*\n', text)):
            if len(raw) > LINE_MAX:     # no report has such a line
                raw = raw[:LINE_MAX] + ' [cut]'
            # What a carriage return in the line has written over is shown.
            line = CONTROL.sub('', raw.replace('\r', ' ')).rstrip()
            self.lines.append(line)
            if 'USERSPACE CRASH' in line:
                report = Report()
            low = line.lower()
            if 'call chain' in low:
                chain = True
                continue
            if not line.strip() or re.search(r':\s*$', line) and \
                    not re.search(r'[0-9a-f]{16}', line):
                chain = False
            self.parse(n, line, report, chain)
        for a in self.addresses:
            if not a.guess and (a.addr in self.rips or a.symbol and
                                (a.symbol, a.offset) in self.rip_symbols):
                a.exact = True

    def add(self, *args, **kw):
        self.addresses.append(Address(*args, **kw))

    def parse(self, n, line, report, chain):
        m = RE_OFFSET.search(line)
        if m:
            value = int(m[2], 16)
            self.offsets.append((n, -value if m[1] else value))
            return
        m = RE_KERNEL_ID.search(line)
        if m:
            self.kernel_ids.append(m[1].lower())
            return
        m = RE_MODULE.search(line)
        if m:
            report.modules.append(Module(int(m[1], 16), int(m[2], 16), m[3],
                                         int(m[4], 16) if m[4] else None,
                                         none_id(m[5])))
            return
        m = RE_SEGFAULT.search(line)
        if m:
            self.add(n, report, module=m[1], offset=int(m[2], 16),
                     build_id=none_id(m[3]), exact=True)
            return
        if RE_DATA.search(line):
            return
        m = RE_REGION.search(line)
        if m:
            report.regions.append(Region(int(m[1], 16), int(m[2], 16), m[3],
                                         bool(m[4])))
            return
        m = RE_CHAIN.search(line)
        if m:
            self.add(n, report, int(m[1], 16), guess=True)
            return
        m = RE_PROCESS.search(line)
        if m and 'pid=' not in line:
            report.process = m[1]
            return

        rip = 'RIP' in line
        m = RE_TRACE.search(line)
        if m:
            self.add(n, report, int(m[1], 16), kernel=True, symbol=m[2],
                     offset=int(m[3] or '0', 16), size=int(m[4] or '0', 16))
            return
        found = False
        for m in RE_SYMBOL.finditer(line):
            # The place of a warning or a BUG is that of the instruction.
            exact = rip or bool(re.search(
                r'(?:WARNING|BUG|Oops)\b.* (?:at|in) $', line[:m.start()]))
            if rip:
                self.rip_symbols.add((m[1], int(m[2], 16)))
            full = re.search(ADDR + r'\W*$', line[:m.start()])
            self.add(n, report, int(full[1], 16) if full else None,
                     kernel=True, symbol=m[1], offset=int(m[2], 16),
                     size=int(m[3], 16), exact=exact)
            found = True
        if found:
            return
        for m in RE_IN_FILE.finditer(line):
            self.add(n, report, module=m[1], offset=int(m[3], 16),
                     build_id=none_id(m[4]), exact=rip, guess=chain,
                     in_file=m[2] == '@')
            found = True
        if found:
            return
        m = RE_RIP.search(line)
        if m:
            addr = int(m[1], 16)
            self.rips.add(addr)
            self.add(n, report, addr, kernel=addr >= KERNEL_LOW, exact=True)
            return
        m = RE_DUMP.search(line)
        if m:
            for v in m.groups():
                if int(v, 16) < KERNEL_LOW:
                    self.add(n, report, int(v, 16), guess=True)
            return
        if chain:
            for m in re.finditer(ADDR, line):
                self.add(n, report, int(m[1], 16), guess=True)


# ---- programs --------------------------------------------------------------

def shape(e):
    """The parts of a file that are mapped from it as they are: for each that
    is not writable (distance to the first with code, length, protection)."""
    parts = []
    for v, _, filesz, _, flags in e.loads:
        if filesz and not flags & 2:
            start = v & ~0xfff
            parts.append((start, (v + filesz + 0xfff & ~0xfff) - start,
                          'r-x' if flags & 1 else 'r--'))
    code = next((p[0] for p in parts if p[2] == 'r-x'), None)
    if code is None:
        return None, []
    return code, [(s - code, length, prot) for s, length, prot in parts]


class Programs:
    def __init__(self, tree):
        self.tree = tree
        self.shapes = None
        self.old = {}

    def by_shape(self, report, region):
        """An older kernel's list has no names: which file has segments of
        these sizes?"""
        key = id(report), region.start
        if key in self.old:
            return self.old[key]
        if self.shapes is None:
            self.shapes = collections.defaultdict(list)
            for e in self.tree.image():
                code, parts = shape(e)
                for distance, length, prot in parts:
                    if not distance:
                        self.shapes[length].append((e, code, parts))
        have = {(r.start, r.end - r.start, r.prot) for r in report.regions}
        found = []
        for e, code, parts in self.shapes.get(region.end - region.start, ()):
            if all((region.start + d, length, prot) in have
                   for d, length, prot in parts):
                found.append((e, code))
        result = None
        if found:
            # More than one: that with the most calls before the values.
            values = [a for a in report.values
                      if region.start <= a < region.end]
            scored = [(sum(e.after_call(a - region.start + code)
                           for a in values), e, code) for e, code in found]
            best = max(n for n, _, _ in scored)
            scored = [(e, code) for n, e, code in scored if n == best]
            e, code = scored[0]
            others = {os.path.basename(x.path) for x, _ in scored[1:]
                      if x.code() != e.code()}
            name = '/' + os.path.relpath(e.path, self.tree.staging)
            m = self.tree.find(name, None)
            how = 'known only by the sizes of its segments'
            if m.ok() and how not in m.how:
                m.how.append(how)
                if others:
                    m.how.append('may as well be ' + ', '.join(sorted(others)))
            result = m, region.start - code
        self.old[key] = result
        return result

    def locate(self, a):
        """Sets the file and the address in it."""
        r = a.report
        if a.module:
            build_id, name = a.build_id, a.module
            listed = False
            for mod in r.modules:
                if mod.name == name or \
                        os.path.basename(mod.name) == name:
                    name = mod.name
                    if mod.build_id and mod.build_id.startswith(
                            build_id or ''):
                        build_id = mod.build_id
                    listed = True
                    break
            m = self.tree.find(name, build_id)
            # A sum in some message that is no file and an address in it.
            if m.ok() or build_id or listed:
                a.match, a.at = m, a.offset
                if a.in_file:
                    image = m.binary or m.debug
                    a.at = image.at_offset(a.offset) if image else None
            return
        for mod in r.modules:
            if mod.start <= a.addr < mod.end and mod.bias is not None:
                a.match = self.tree.find(mod.name, mod.build_id)
                a.at = a.addr - mod.bias
                return
        if r.modules:
            return
        for region in r.regions:
            if region.start <= a.addr < region.end:
                if 'x' in region.prot:
                    hit = self.by_shape(r, region)
                    if hit:
                        a.match, a.at = hit[0], a.addr - hit[1]
                return
        for name, base in ((r.process, OLD_PROGRAM_BASE),
                           ('ld-likeos.so', OLD_LOADER_BASE)):
            if not name or a.addr < base or a.addr >= base + (1 << 32):
                continue
            m = self.tree.find(name, None)
            image = m.binary or m.debug
            if image and image.in_code(a.addr - base):
                a.match, a.at = m, a.addr - base
                return


# ---- addresses to functions and lines --------------------------------------

def run_addr2line(path, addresses):
    """address -> [(function, file:line)], the innermost first"""
    text = tool(['addr2line', '-a', '-i', '-f', '-C', '-e', path],
                ''.join('0x%x\n' % a for a in addresses))
    result = {}
    lines = text.splitlines()
    at = None
    i = 0
    while i < len(lines):
        if re.fullmatch(r'0x[0-9a-f]{16}', lines[i]):
            at = result.setdefault(int(lines[i], 16), [])
            i += 1
            continue
        where = lines[i + 1] if i + 1 < len(lines) else '??:0'
        if at is not None:
            at.append((lines[i], re.sub(r' \(discriminator \d+\)$', '',
                                        where)))
        i += 2
    return result


def resolve(tree, addresses):
    """Fills in a.match.wanted for all of them, with one call per file."""
    jobs = collections.defaultdict(set)
    matches = {}
    for a in addresses:
        if a.match and a.match.ok() and a.at is not None and not a.drop:
            exact = a.exact_at or [a.exact] * (1 + len(a.others))
            a.looks = [at if e else at - 1
                       for at, e in zip([a.at] + a.others, exact)]
            jobs[id(a.match)].update(a.looks)
            matches[id(a.match)] = a.match
    for key, wanted in jobs.items():
        m = matches[key]
        if m.debug.quality():
            m.wanted = run_addr2line(m.debug.path, sorted(wanted))
            continue
        # Only the functions it offers to others are known: the last of them
        # before an address need not be the one the address is in.
        symbols = Symbols(m.debug.path, dynamic=True)
        for addr in wanted:
            s = symbols.lookup(addr)
            if s and s[1] < s[2]:
                m.wanted[addr] = [(s[0], '??:0')]
        m.how.append('no symbols: only exported functions have a name')


def describe(tree, a):
    """The lines that go below the log's."""
    if a.match is None or a.at is None:
        return []
    m = a.match
    label = '' if a.kernel else '  [%s+0x%x]' % (os.path.basename(m.name), a.at)
    if not m.ok():
        return [] if a.kernel else ['?' + label + '  no matching file']
    out = []
    for look in a.looks:
        out += describe_one(tree, m, look, label)
    if a.others:
        out[0] += '  (one of %d of this name and size)' % (len(a.others) + 1)
    return out if m.sure or m.likely or out[0].startswith('?') else \
        [out[0] + '  (not certain, see below)'] + out[1:]


def describe_one(tree, m, look, label):
    frames = [f for f in m.wanted.get(look, ()) if f != ('??', '??:0')]
    if not frames:
        return ['?' + label + '  no function known here']
    out = []
    for i, (function, where) in enumerate(frames):
        path, _, number = where.rpartition(':')
        text = function
        if path != '??':
            text += '  ' + tree.rel(os.path.normpath(path))
            if number not in ('0', '?'):
                text += ':' + number
        if i < len(frames) - 1:
            text += '  (inlined)'
        else:
            text += label
        out.append(text)
    return out


def main(argv):
    try:
        opts, args = getopt.getopt(argv, 'bfk:t:h', ['help'])
    except getopt.GetoptError as e:
        fail('%s; --help shows how it is used' % e)
    opts = dict(opts)
    if '-h' in opts or '--help' in opts:
        print(__doc__)
        return 0
    if len(args) != 1:
        fail('one log file, or - for standard input; --help shows more')
    root = os.path.abspath(opts.get('-t') or os.path.join(
        os.path.dirname(os.path.abspath(__file__)), '..'))
    try:
        if args[0] == '-':
            data = sys.stdin.buffer.read()
        else:
            with open(args[0], 'rb') as f:
                data = f.read()
    except OSError as e:
        fail('%s: %s' % (args[0], e.strerror))
    log = Log(data.decode('utf-8', 'replace'))
    tree = Tree(root, '-f' in opts)
    kernel = Kernel(tree, opts.get('-k'), log)
    programs = Programs(tree)

    for a in log.addresses:
        if a.guess and a.addr:
            a.report.values.append(a.addr)
    for a in log.addresses:
        if a.kernel:
            a.match, a.at = kernel.match, kernel.file_address(a)
        else:
            programs.locate(a)
        binary = a.match.binary if a.match else None
        if a.at is None or not binary:
            # A value from the stack that points nowhere says nothing.
            a.drop = a.guess and a.match is None
        elif a.guess:
            a.drop = not binary.after_call(a.at)
        elif not a.exact:
            # Interrupted code in a trace is no return address.
            a.exact_at = [not binary.after_call(at)
                          for at in [a.at] + a.others]
    resolve(tree, log.addresses)

    by_line = collections.defaultdict(list)
    for a in log.addresses:
        by_line[a.line].append(a)
    while log.lines and not log.lines[-1]:
        log.lines.pop()
    left_out = resolved = 0
    for n, line in enumerate(log.lines):
        here = by_line.get(n, ())
        if here and all(a.drop for a in here) and not RE_DUMP.search(line):
            left_out += 1
            continue
        if here or '-b' not in opts:
            print(line)
        indent = ' ' * (len(line) - len(line.lstrip()) + 4)
        for a in here:
            if a.drop:
                continue
            text = describe(tree, a)
            resolved += bool(text) and not text[0].startswith('?')
            for i, t in enumerate(text):
                print(indent + ('=> ' if not i else '   ') + t)

    print('\n---- symbolize.py ----')
    seen = []
    for a in log.addresses:
        if a.match and a.match not in seen and not a.drop:
            seen.append(a.match)
    if kernel.match.how and kernel.match not in seen:
        seen.insert(0, kernel.match)
    for m in seen:
        used = tree.rel(m.debug.path) if m.ok() else 'NOT RESOLVED'
        state = 'certain' if m.sure else 'likely' if m.likely else \
            'NOT CERTAIN' if m.ok() else 'no answer'
        if m.ok() and not m.debug.has_lines() and m.debug.quality():
            m.how.append('no line numbers in it')
        print('%s: %s\n    %s: %s' % (m.name, used, state, '; '.join(m.how)))
    if left_out:
        print('%d values from the stack left out: no call instruction before '
              'them' % left_out)
    if not log.addresses:
        print('no address was found in this log')
    elif not resolved:
        print('nothing could be resolved')
    return 0 if resolved else 1


if __name__ == '__main__':
    try:
        sys.exit(main(sys.argv[1:]))
    except BrokenPipeError:
        os.dup2(os.open(os.devnull, os.O_WRONLY), 1)
        sys.exit(1)

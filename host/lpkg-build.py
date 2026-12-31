#!/usr/bin/env python3
"""lpkg-build.py - make, sign, index and check LikeOS packages

A package is a ZIP archive with a manifest, a signed list of the checksums of
everything in it, a few pictures and the files.  What goes in comes from a
recipe.

  keygen                 create the release key (once), write its public half
  build RECIPE_DIR...    make a package from packages/<name>/recipe.json
  index DIR              index.json, its signature, icons and screenshots
  verify FILE...         check packages as strictly as the format allows
  system OUT             system.json, what LikeOS itself provides

The private key lives outside the tree, in $LIKEPKG_SIGNING_DIR or
~/.config/likeos-signing, and is read by this program only.

The same recipe, sources and SOURCE_DATE_EPOCH give the same bytes.

Copyright (C) 2026 The LikeOS Project
"""

import argparse
import base64
import fnmatch
import functools
import glob
import hashlib
import json
import mmap
import os
import re
import shutil
import struct
import subprocess
import sys
import tarfile
import tempfile
import time
import zlib

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
PACKAGES = os.path.join(ROOT, 'packages')
PUBLIC_KEY = os.path.join(ROOT, 'res/etc/likeos/packages/keys/likeos.pub')
PUBLISHER = 'The LikeOS Project'

SIG_PACKAGE = b'LIKEOS-PACKAGE-1\n'
SIG_INDEX = b'LIKEOS-INDEX-1\n'

MAX_ENTRIES = 65534
MAX_ARCHIVE = 2 << 30
MAX_FILE = 0xffffffff
MAX_NAME = 1024
LIMITS = {
    'manifest.json': 1 << 20,
    'checksums': 64 << 20,
    'signature': 4 << 10,
    'metadata/icon.png': 4 << 20,
    'metadata/icon-cde.png': 4 << 20,
    'metadata/screenshot.png': 4 << 20,
}
# The fixed part of an archive, in the order it is stored.
HEAD = ('manifest.json', 'checksums', 'signature')
METADATA = ('metadata/icon.png', 'metadata/icon-cde.png',
            'metadata/screenshot.png', 'metadata/LICENSE')

FILE_644 = 0o100644
FILE_755 = 0o100755
LINK_777 = 0o120777

CATEGORIES = ('Network', 'Office', 'Development', 'Graphics', 'Multimedia',
              'Utilities', 'System', 'Libraries')


class Fail(Exception):
    """An error with a message for the user."""


def warn(text):
    print('lpkg-build: warning: ' + text, file=sys.stderr)


def read_file(path):
    try:
        with open(path, 'rb') as f:
            return f.read()
    except OSError as e:
        raise Fail('%s: %s' % (path, e.strerror))


def write_atomic(path, data, mode=0o644):
    """A reader sees the old file or the new one, never half of it."""
    directory = os.path.dirname(path) or '.'
    os.makedirs(directory, exist_ok=True)
    fd, tmp = tempfile.mkstemp(prefix='.lpkg-', dir=directory)
    try:
        with os.fdopen(fd, 'wb') as f:
            f.write(data)
            f.flush()
            os.fsync(f.fileno())
        os.chmod(tmp, mode)
        os.replace(tmp, path)
    except BaseException:
        os.unlink(tmp)
        raise


def source_date(default=None):
    """SOURCE_DATE_EPOCH, or the given time, or now."""
    value = os.environ.get('SOURCE_DATE_EPOCH')
    if value:
        if not re.fullmatch('[0-9]{1,11}', value):
            raise Fail('SOURCE_DATE_EPOCH is not a time: ' + value)
        return int(value)
    return int(time.time()) if default is None else default


# --- versions --------------------------------------------------------------

VERSION_RE = re.compile(r'([0-9][0-9A-Za-z.+~]*)(?:-([0-9]+))?')
ID_RE = re.compile(r'[a-z0-9][a-z0-9.-]*')


def version_valid(v):
    return isinstance(v, str) and len(v) <= 64 and \
        VERSION_RE.fullmatch(v) is not None


def id_valid(i):
    return isinstance(i, str) and len(i) <= 100 and '.' in i and \
        '..' not in i and i[-1] not in '.-' and ID_RE.fullmatch(i) is not None


def _order(c):
    if c == '~':
        return -1
    if c == '' or c.isdigit():
        return 0
    return ord(c) if c.isalpha() else ord(c) + 256


def _upstream_cmp(a, b):
    while a or b:
        while (a and not a[0].isdigit()) or (b and not b[0].isdigit()):
            x, y = _order(a[:1]), _order(b[:1])
            if x != y:
                return -1 if x < y else 1
            a, b = a[1:], b[1:]
        da = re.match('[0-9]*', a).group()
        db = re.match('[0-9]*', b).group()
        x, y = int(da or 0), int(db or 0)
        if x != y:
            return -1 if x < y else 1
        a, b = a[len(da):], b[len(db):]
    return 0


def split_version(v):
    m = VERSION_RE.fullmatch(v)
    return m.group(1), m.group(2)


def version_cmp(a, b):
    (ua, ra), (ub, rb) = split_version(a), split_version(b)
    r = _upstream_cmp(ua, ub)
    if r:
        return r
    x, y = int(ra or 0), int(rb or 0)
    return (x > y) - (x < y)


def parse_constraint(c):
    """[(operator, version)], or None when it is not a constraint."""
    if not isinstance(c, str):
        return None
    if c == '':
        return []
    out = []
    lower = upper = 0
    for part in c.split(' '):
        m = re.fullmatch('(>=|<=|>|<|=)(.+)', part)
        if not m or not version_valid(m.group(2)):
            return None
        op = m.group(1)
        lower += op in ('>=', '>', '=')
        upper += op in ('<=', '<', '=')
        out.append((op, m.group(2)))
    return out if lower <= 1 and upper <= 1 else None


def constraint_match(c, version):
    for op, bound in parse_constraint(c):
        r = version_cmp(version, bound)
        if op in ('=', '<=') and split_version(bound)[1] is None and \
                _upstream_cmp(split_version(version)[0], bound) == 0:
            r = 0
        if not {'>=': r >= 0, '>': r > 0, '<=': r <= 0, '<': r < 0,
                '=': r == 0}[op]:
            return False
    return True


def package_file_name(recipe_dir):
    """What the file is called: like the recipe's directory."""
    return os.path.basename(os.path.abspath(recipe_dir)) + '.lpkg'


# --- keys and signatures ---------------------------------------------------

def key_id(raw):
    return hashlib.sha256(raw).hexdigest()[:16]


class OpensslKeys:
    """Ed25519 by way of the openssl command, for a host without the
    `cryptography' module.  Keys are the same PKCS #8 PEM files."""

    # What DER puts in front of a raw Ed25519 public key.
    SPKI = bytes.fromhex('302a300506032b6570032100')

    @staticmethod
    def _run(args, **kw):
        try:
            return subprocess.run(['openssl'] + args, check=True,
                                  stdout=subprocess.PIPE,
                                  stderr=subprocess.PIPE, **kw).stdout
        except FileNotFoundError:
            raise Fail('neither the Python module "cryptography" nor the '
                       'openssl command is installed')

    def generate(self):
        return self._run(['genpkey', '-algorithm', 'ed25519'])

    def public(self, pem):
        try:
            der = self._run(['pkey', '-pubout', '-outform', 'DER'], input=pem)
        except subprocess.CalledProcessError:
            raise Fail('the private key file is not an Ed25519 key')
        if len(der) != 44 or not der.startswith(self.SPKI):
            raise Fail('the private key file is not an Ed25519 key')
        return der[12:]

    def sign(self, pem, data):
        # -rawin reads the message from a file; the key goes through a pipe,
        # so it is never written anywhere.
        r, w = os.pipe()
        try:
            os.write(w, pem)
            os.close(w)
            with tempfile.NamedTemporaryFile() as f:
                f.write(data)
                f.flush()
                return self._run(['pkeyutl', '-sign', '-rawin', '-inkey',
                                  '/dev/fd/%d' % r, '-in', f.name],
                                 pass_fds=(r,))
        finally:
            os.close(r)

    def verify(self, raw, sig, data):
        with tempfile.TemporaryDirectory() as d:
            for name, content in (('key', self.SPKI + raw), ('sig', sig),
                                  ('data', data)):
                with open(os.path.join(d, name), 'wb') as f:
                    f.write(content)
            try:
                self._run(['pkeyutl', '-verify', '-rawin', '-pubin',
                           '-keyform', 'DER', '-inkey', d + '/key',
                           '-sigfile', d + '/sig', '-in', d + '/data'])
                return True
            except subprocess.CalledProcessError:
                return False


class CryptographyKeys:
    """Ed25519 by the `cryptography' module."""

    def __init__(self):
        from cryptography.hazmat.primitives import serialization
        from cryptography.hazmat.primitives.asymmetric import ed25519
        from cryptography.exceptions import InvalidSignature
        self.s, self.ed, self.bad = serialization, ed25519, InvalidSignature

    def _load(self, pem):
        try:
            key = self.s.load_pem_private_key(pem, None)
        except (ValueError, TypeError):
            key = None
        if not isinstance(key, self.ed.Ed25519PrivateKey):
            raise Fail('the private key file is not an Ed25519 key')
        return key

    def generate(self):
        return self.ed.Ed25519PrivateKey.generate().private_bytes(
            self.s.Encoding.PEM, self.s.PrivateFormat.PKCS8,
            self.s.NoEncryption())

    def public(self, pem):
        return self._load(pem).public_key().public_bytes(
            self.s.Encoding.Raw, self.s.PublicFormat.Raw)

    def sign(self, pem, data):
        return self._load(pem).sign(data)

    def verify(self, raw, sig, data):
        try:
            self.ed.Ed25519PublicKey.from_public_bytes(raw).verify(sig, data)
            return True
        except (self.bad, ValueError):
            return False


@functools.lru_cache(None)
def crypto():
    if os.environ.get('LPKG_BUILD_CRYPTO') != 'openssl':
        try:
            return CryptographyKeys()
        except ImportError:
            pass
    return OpensslKeys()


def signing_dir():
    return os.environ.get('LIKEPKG_SIGNING_DIR') or \
        os.path.expanduser('~/.config/likeos-signing')


def private_key_path():
    return os.path.join(signing_dir(), 'likeos.key')


def load_private_key():
    path = private_key_path()
    try:
        st = os.stat(path)
    except FileNotFoundError:
        return None
    except OSError as e:
        raise Fail('%s: %s' % (path, e.strerror))
    if st.st_mode & 0o077:
        raise Fail('%s can be read by others (mode %04o); expected 0600. '
                   'If somebody may have read it, the key is burnt.'
                   % (path, st.st_mode & 0o7777))
    return read_file(path)


def format_public_key(raw, name):
    return ('likeos-key 1\nname %s\nid %s\nkey %s\n' % (
        name, key_id(raw), base64.b64encode(raw).decode())).encode()


def parse_public_key(data, where):
    """(name, raw key) of a public key file: four lines, nothing
    before, between or after them."""
    try:
        text = data.decode('utf-8')
    except UnicodeDecodeError:
        raise Fail(where + ': not a LikeOS public key file')
    m = re.fullmatch('likeos-key 1\nname ([^\n]+)\nid ([0-9a-f]{16})\n'
                     'key ([A-Za-z0-9+/]{43}=)\n', text)
    if not m:
        raise Fail(where + ': not a LikeOS public key file')
    raw = base64.b64decode(m.group(3), validate=True)
    if key_id(raw) != m.group(2):
        raise Fail(where + ': the key id does not belong to the key')
    return m.group(1), raw


class Signer:
    """The private key, checked against the public key LikeOS trusts."""

    def __init__(self, public_path):
        if not os.path.exists(public_path):
            raise Fail('no public key at %s; run "lpkg-build.py keygen" first'
                       % public_path)
        self.name, raw = parse_public_key(read_file(public_path), public_path)
        pem = load_private_key()
        if pem is None:
            raise Fail('the private key %s is missing. Packages have to be '
                       'signed with the key that belongs to %s (id %s); put '
                       'it back from your backup.'
                       % (private_key_path(), public_path, key_id(raw)))
        if crypto().public(pem) != raw:
            raise Fail('the private key %s does not belong to the public key '
                       '%s (id %s); LikeOS would refuse what it signs.'
                       % (private_key_path(), public_path, key_id(raw)))
        self._pem = pem
        self.id = key_id(raw)
        self.raw = raw

    def signature(self, prefix, data):
        sig = crypto().sign(self._pem, prefix + data)
        if not crypto().verify(self.raw, sig, prefix + data):
            raise Fail('the signature just made does not verify')
        return format_signature(self.id, sig)


def format_signature(kid, sig):
    return ('likeos-signature 1\nkey %s\nsig %s\n' % (
        kid, base64.b64encode(sig).decode())).encode()


def check_signature(data, prefix, content, keys):
    """keys: {key id: (name, raw)}.  Returns the signer's name."""
    m = re.fullmatch(b'likeos-signature 1\nkey ([0-9a-f]{16})\n'
                     b'sig ([A-Za-z0-9+/]{86}==)\n', data)
    if not m:
        raise Fail('the signature file is malformed')
    kid = m.group(1).decode()
    if kid not in keys:
        raise Fail('signed with the unknown key %s' % kid)
    sig = base64.b64decode(m.group(2), validate=True)
    if base64.b64encode(sig) != m.group(2):
        raise Fail('the signature file is malformed')
    name, raw = keys[kid]
    if not crypto().verify(raw, sig, prefix + content):
        raise Fail('the signature is wrong')
    return name


def load_keys(paths):
    keys = {}
    for p in paths:
        files = sorted(glob.glob(os.path.join(glob.escape(p), '*.pub'))) \
            if os.path.isdir(p) else [p]
        for f in files:
            name, raw = parse_public_key(read_file(f), f)
            keys[key_id(raw)] = (name, raw)
    if not keys:
        raise Fail('no public keys in ' + ', '.join(paths))
    return keys


def cmd_keygen(args):
    pem = load_private_key()
    path = private_key_path()
    trusted = None
    if os.path.exists(args.public_key):
        trusted = parse_public_key(read_file(args.public_key),
                                   args.public_key)[1]

    if trusted is not None and pem is None:
        raise Fail(
            'LikeOS already trusts a package key (%s, id %s), but its '
            'private half %s is not on this machine.\n'
            'Put it back from your backup. A new key would not help: every '
            'installed LikeOS refuses packages signed with it.\n'
            'Only if the old key is lost for good, and no installed system '
            'matters, delete the public key file and run keygen again.'
            % (args.public_key, key_id(trusted), path))
    if trusted is not None and crypto().public(pem) != trusted:
        raise Fail(
            'the private key %s (id %s) is not the one LikeOS trusts (%s, '
            'id %s).\nPut the right key back, or point LIKEPKG_SIGNING_DIR '
            'at it. Nothing was changed.'
            % (path, key_id(crypto().public(pem)), args.public_key,
               key_id(trusted)))

    if pem is None:
        directory = signing_dir()
        os.makedirs(directory, mode=0o700, exist_ok=True)
        os.chmod(directory, 0o700)
        pem = crypto().generate()
        # O_EXCL: a key that appeared in the meantime is not overwritten.
        fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
        with os.fdopen(fd, 'wb') as f:
            os.fchmod(f.fileno(), 0o600)
            f.write(pem)
            f.flush()
            os.fsync(f.fileno())
        print('created the package signing key %s\n'
              'Make a backup of it now and keep it offline: without it no '
              'update can be signed, and whoever has it can sign for you.'
              % path)
    if trusted is None:
        raw = crypto().public(pem)
        write_atomic(args.public_key, format_public_key(raw, PUBLISHER))
        print('wrote the public key %s (id %s)'
              % (args.public_key, key_id(raw)))
    else:
        print('the package key is in place (id %s)' % key_id(trusted))


# --- ELF files -------------------------------------------------------------

class Elf:
    """What the dynamic loader and the checks below need of an ELF file."""

    def __init__(self, path):
        self.path = path
        with open(path, 'rb') as f:
            head = f.read(64)
            if len(head) < 64 or head[:4] != b'\x7fELF' or \
                    head[4:6] != b'\x02\x01':
                raise Fail(path + ': not a 64-bit little-endian ELF file')
            (self.type, self.machine) = struct.unpack_from('<HH', head, 16)
            phoff, shoff = struct.unpack_from('<QQ', head, 32)
            phsize, phnum, shsize, shnum = struct.unpack_from('<HHHH', head,
                                                              54)
            f.seek(phoff)
            ph = f.read(phsize * phnum)
            types = [struct.unpack_from('<I', ph, i * phsize)[0]
                     for i in range(phnum)]
            self.program = 3 in types       # PT_INTERP
            self.dynamic = 2 in types       # PT_DYNAMIC
            f.seek(shoff)
            sh = f.read(shsize * shnum)
            sections = [struct.unpack_from('<IIQQQQIIQQ', sh, i * shsize)
                        for i in range(shnum)]
            self.needed, self.soname, self.runpath = [], None, []
            self.defined, self.undefined = set(), set()

            def content(s):
                f.seek(s[4])
                return f.read(s[5])

            for s in sections:
                if s[1] == 6:               # SHT_DYNAMIC
                    self._dynamic(content(s), content(sections[s[6]]))
                elif s[1] == 11:            # SHT_DYNSYM
                    self._symbols(content(s), content(sections[s[6]]))

    @staticmethod
    def _str(strtab, off):
        return strtab[off:strtab.index(b'\0', off)].decode('latin-1')

    def _dynamic(self, data, strtab):
        rpath, runpath = [], None
        for tag, value in struct.iter_unpack('<QQ', data):
            if tag == 0:
                break
            if tag == 1:
                self.needed.append(self._str(strtab, value))
            elif tag == 14:
                self.soname = self._str(strtab, value)
            elif tag == 15:
                rpath = self._str(strtab, value).split(':')
            elif tag == 29:
                runpath = self._str(strtab, value).split(':')
        self.runpath = rpath if runpath is None else runpath

    def _symbols(self, data, strtab):
        for name, info, _, shndx, _, _ in struct.iter_unpack('<IBBHQQ', data):
            if not name:
                continue
            if shndx:
                self.defined.add(self._str(strtab, name))
            elif info >> 4 == 1:            # STB_GLOBAL; weak may be missing
                self.undefined.add(self._str(strtab, name))


def check_segments(path, name):
    """What is loaded has to be in a segment, and no two segments with
    different rights in one memory page, which has those of one only."""
    with open(path, 'rb') as f:
        head = f.read(64)
        phoff, shoff = struct.unpack_from('<QQ', head, 32)
        phsize, phnum, shsize, shnum = struct.unpack_from('<HHHH', head, 54)
        f.seek(phoff)
        ph = f.read(phsize * phnum)
        f.seek(shoff)
        sh = f.read(shsize * shnum)
    loads = []
    for i in range(phnum):
        kind, flags, _, addr, _, _, size, _ = struct.unpack_from(
            '<IIQQQQQQ', ph, i * phsize)
        if kind == 1 and size:              # PT_LOAD
            loads.append((addr, addr + size, flags))
    if not loads:                           # an object file
        return
    loads.sort()
    for (_, end, flags), (start, _, other) in zip(loads, loads[1:]):
        if flags != other and (end - 1) >> 12 >= start >> 12:
            raise Fail('%s: two segments with different rights share the '
                       'page at %#x' % (name, start & ~0xfff))
    for i in range(shnum):
        _, kind, flags, addr, _, size, _, _, _, _ = struct.unpack_from(
            '<IIQQQQIIQQ', sh, i * shsize)
        # SHF_ALLOC; of thread-local zeros (SHT_NOBITS, SHF_TLS) only the
        # size is noted.
        if not flags & 2 or not size or (kind == 8 and flags & 0x400):
            continue
        if not any(a <= addr and addr + size <= b for a, b, _ in loads):
            raise Fail('%s: what belongs at %#x is in no segment' % (
                name, addr))


def is_elf(path):
    with open(path, 'rb') as f:
        return f.read(4) == b'\x7fELF'


@functools.lru_cache(None)
def elf(path):
    return Elf(path)


# --- recipes ---------------------------------------------------------------

GLOB = re.compile(r'[*?[]')


def glob_base(pattern):
    """The directory part of a pattern that holds no wildcard."""
    parts = pattern.split('/')
    for i, p in enumerate(parts):
        if GLOB.search(p):
            return '/'.join(parts[:i])
    return '/'.join(parts[:-1])


def path_ok(p):
    """A relative path as the archive may hold it (without files/)."""
    try:
        size = len(p.encode('utf-8'))
    except UnicodeEncodeError:
        return False
    return 0 < size <= MAX_NAME - 6 and '\\' not in p and \
        not any(ord(c) < 32 or ord(c) == 127 for c in p) and \
        all(c not in ('', '.', '..') for c in p.split('/'))


def link_inside(path, target):
    """A link target stays inside files/ when resolved from its directory."""
    if not target or target.startswith('/') or len(target.encode()) > 1024 \
            or any(ord(c) < 32 or ord(c) == 127 for c in target):
        return False
    depth = path.count('/')
    for part in target.split('/'):
        if part == '..':
            depth -= 1
            if depth < 0:
                return False
        elif part not in ('', '.'):
            depth += 1
    return True


class Entry:
    """One file of a package: `src' on this machine, or `data'."""

    __slots__ = ('mode', 'src', 'data', 'strip')

    def __init__(self, mode, src=None, data=None, strip=True):
        self.mode, self.src, self.data, self.strip = mode, src, data, strip


def take(obj, where, required=(), optional=()):
    """Refuse what the recipe format does not know: a misspelt member would
    otherwise be ignored in silence."""
    if not isinstance(obj, dict):
        raise Fail(where + ': expected an object')
    for k in required:
        if k not in obj:
            raise Fail('%s: "%s" is missing' % (where, k))
    for k in obj:
        if k not in required and k not in optional:
            raise Fail('%s: unknown member "%s"' % (where, k))
    return obj


def no_duplicates(pairs):
    out = {}
    for k, v in pairs:
        if k in out:
            raise ValueError('duplicate name "%s"' % k)
        out[k] = v
    return out


def load_json(path):
    try:
        return json.loads(read_file(path).decode('utf-8'),
                          object_pairs_hook=no_duplicates)
    except ValueError as e:
        raise Fail('%s: %s' % (path, e))


def list_version(path, package):
    """The version a port manifest (packages.list) names for a package."""
    full = os.path.join(ROOT, path)
    for line in read_file(full).decode('utf-8').splitlines():
        f = line.split()
        if len(f) >= 3 and not f[0].startswith('#') and f[1] == package:
            return f[2]
    raise Fail('%s has no package "%s"' % (path, package))


class Sources:
    """The named places recipes take files from."""

    def __init__(self, overrides):
        self.dirs = {
            'tree': ROOT,
            'sysroot': os.path.join(ROOT, 'build/xorg-sysroot'),
            'openssh': os.path.join(ROOT, 'build/openssh'),
            'overlay': os.path.join(ROOT, 'ports/xorg/packages/.sysroot'),
        }
        out = sorted(glob.glob(os.path.join(
            glob.escape(ROOT),
            'ports/xorg/chromium/chromium-*/.likeos-build')))
        if out:
            self.dirs['chromium'] = out[-1]
        for o in overrides:
            name, sep, path = o.partition('=')
            if not sep:
                raise Fail('--source wants NAME=DIR, not ' + o)
            self.dirs[name] = os.path.abspath(path)

    def locate(self, spec, recipe_dir, where):
        """(directory, path below it) for "NAME:path"; without a name the
        path is in the recipe's own directory."""
        name, sep, path = spec.partition(':')
        if not sep:
            name, path = 'recipe', spec
        if name == 'recipe':
            base = recipe_dir
        elif name in self.dirs:
            base = self.dirs[name]
        elif name == 'chromium':
            raise Fail(where + ': Chromium is not built')
        else:
            raise Fail('%s: unknown source "%s"' % (where, name))
        if not path or path.startswith('/') or '..' in path.split('/'):
            raise Fail('%s: bad path "%s"' % (where, spec))
        return base, path

    def one(self, spec, recipe_dir, where):
        base, path = self.locate(spec, recipe_dir, where)
        full = os.path.join(base, path)
        if not os.path.isfile(full):
            raise Fail('%s: no file %s' % (where, full))
        return full


def excluded(rel, patterns):
    """A pattern names a file or a directory with all it holds."""
    parts = rel.split('/')
    return any(fnmatch.fnmatchcase('/'.join(parts[:i + 1]), p)
               for p in patterns for i in range(len(parts)))


def walk_tree(top):
    """Every file and link below top, links to directories not followed."""
    for d, dirs, files in os.walk(top):
        for n in list(dirs):
            if os.path.islink(os.path.join(d, n)):
                files.append(n)
                dirs.remove(n)
        dirs.sort()
        for n in sorted(files):
            yield os.path.relpath(os.path.join(d, n), top)


def expand(base, path):
    """[(file below base, name relative to the fixed part of the path)]."""
    if GLOB.search(path):
        fixed = glob_base(path)
        out = []
        for hit in sorted(glob.glob(path, root_dir=base, recursive=True,
                                    include_hidden=True)):
            full = os.path.join(base, hit)
            if os.path.isdir(full):
                # "**" lists the files below by itself; "*" naming a
                # directory means the directory.
                if '**' not in path:
                    out += [(os.path.join(hit, r),
                             os.path.relpath(os.path.join(hit, r),
                                             fixed or '.'))
                            for r in walk_tree(full)]
                continue
            out.append((hit, os.path.relpath(hit, fixed or '.')))
        return sorted(set(out))
    full = os.path.join(base, path)
    if os.path.isdir(full):
        return [(os.path.join(path, r), r) for r in walk_tree(full)]
    if os.path.lexists(full):
        return [(path, os.path.basename(path))]
    return []


class Recipe:
    REQUIRED = ('id', 'name', 'version', 'type', 'summary', 'description',
                'license', 'license_files', 'files')
    OPTIONAL = ('architecture', 'publisher', 'category', 'homepage',
                'upstream', 'dependencies', 'provides', 'conflicts',
                'entrypoint', 'desktop_entry', 'icon', 'metadata', 'install',
                'private_libraries', 'sources', 'comment')

    def __init__(self, directory, sources):
        self.dir = os.path.abspath(directory)
        self.path = os.path.join(self.dir, 'recipe.json')
        self.sources = sources
        r = self.r = take(load_json(self.path), self.path, self.REQUIRED,
                          self.OPTIONAL)
        self.id = r['id']
        self.version = r['version']
        self.type = r['type']
        if not id_valid(self.id):
            raise Fail('%s: bad package id' % self.path)
        if not version_valid(self.version):
            raise Fail('%s: bad version' % self.path)
        if self.type not in ('application', 'library'):
            raise Fail('%s: type is application or library' % self.path)
        if 'upstream' in r:
            u = take(r['upstream'], self.path + ': upstream',
                     ('list', 'package'))
            have = list_version(u['list'], u['package'])
            if have != split_version(self.version)[0]:
                raise Fail('%s: version %s, but %s builds %s %s'
                           % (self.path, self.version, u['list'],
                              u['package'], have))
        self.files = {}
        self._collect()

    def _add(self, path, entry, where):
        if not path_ok(path):
            raise Fail('%s: "%s" is not a possible path' % (where, path))
        if path in self.files:
            raise Fail('%s: "%s" is there already' % (where, path))
        self.files[path] = entry

    def _collect(self):
        for i, item in enumerate(self.r['files']):
            where = '%s: files[%d]' % (self.path, i)
            if 'link' in item:
                take(item, where, ('link', 'target'), ('comment',))
                if not link_inside(item['link'], item['target']):
                    raise Fail(where + ': the link leaves the package')
                self._add(item['link'],
                          Entry(LINK_777, data=item['target'].encode()),
                          where)
                continue
            take(item, where, ('from', 'to'),
                 ('exclude', 'optional', 'mode', 'strip', 'links', 'replace',
                  'comment'))
            self._collect_files(item, where)
        # A name cannot be a file and a directory at once.
        for p in self.files:
            parts = p.split('/')
            for i in range(1, len(parts)):
                if '/'.join(parts[:i]) in self.files:
                    raise Fail('%s: "%s" is a file and a directory'
                               % (self.path, '/'.join(parts[:i])))

    def _collect_files(self, item, where):
        base, path = self.sources.locate(item['from'], self.dir, where)
        keep = item.get('links', 'follow') == 'keep'
        mode = item.get('mode')
        if mode not in (None, '0644', '0755'):
            raise Fail(where + ': mode is "0644" or "0755"')
        hits = [(h, rel) for h, rel in expand(base, path)
                if not excluded(rel, item.get('exclude', ()))]
        if not hits:
            if item.get('optional'):
                return
            raise Fail('%s: nothing matches %s' % (where, item['from']))
        to = item['to']
        single = not GLOB.search(path) and \
            not os.path.isdir(os.path.join(base, path))
        if not to.endswith('/') and to != '' and not single:
            raise Fail(where + ': "to" has to end in "/" for several files')
        for hit, rel in hits:
            src = os.path.join(base, hit)
            dest = to if single and to != '' and not to.endswith('/') \
                else to + rel
            if os.path.islink(src) and keep:
                target = os.readlink(src)
                if not link_inside(dest, target):
                    raise Fail('%s: the link %s leaves the package'
                               % (where, src))
                self._add(dest, Entry(LINK_777, data=target.encode()), where)
                continue
            if not os.path.isfile(src):
                raise Fail('%s: %s is not a regular file' % (where, src))
            m = FILE_755 if os.stat(src).st_mode & 0o111 else FILE_644
            if mode:
                m = 0o100000 | int(mode, 8)
            entry = Entry(m, src=src, strip=item.get('strip', True))
            if 'replace' in item:
                data = read_file(src)
                for old, new in item['replace']:
                    if old.encode() not in data:
                        raise Fail('%s: "%s" is not in %s'
                                   % (where, old, src))
                    data = data.replace(old.encode(), new.encode())
                entry = Entry(m, data=data)
            self._add(dest, entry, where)

    # -- shared libraries --------------------------------------------------

    def elf_files(self):
        """{path in the package: Elf}, dynamic objects only."""
        out = {}
        for p, e in sorted(self.files.items()):
            if e.src and is_elf(e.src):
                o = elf(e.src)
                if o.machine != 62:
                    raise Fail('%s: %s is for another machine'
                               % (self.path, p))
                if o.type not in (2, 3):
                    raise Fail('%s: %s is an object file, not a program or '
                               'library' % (self.path, p))
                if o.dynamic:
                    out[p] = o
        return out

    def exported(self):
        """{soname: path} of the libraries other packages may use."""
        out = {}
        if self.type != 'library':
            return out
        private = self.r.get('private_libraries', [])
        for p, o in self.elf_files().items():
            if os.path.dirname(p) != 'lib' or o.program or not o.soname or \
                    any(fnmatch.fnmatchcase(p, g) for g in private):
                continue
            if o.soname in out:
                raise Fail('%s: %s and %s have the soname %s'
                           % (self.path, p, out[o.soname], o.soname))
            out[o.soname] = p
        return out

    # -- the manifest ------------------------------------------------------

    def install_list(self):
        out = []
        for i, item in enumerate(self.r.get('install', ())):
            where = '%s: install[%d]' % (self.path, i)
            take(item, where, ('kind', 'path', 'source'),
                 ('exclude', 'comment'))
            path, source = item['path'], item['source']
            if not GLOB.search(source):
                if path.endswith('/'):
                    path += os.path.basename(source)
                out.append((item['kind'], path, source))
                continue
            if not path.endswith('/'):
                raise Fail(where + ': "path" has to end in "/" for several '
                           'files')
            fixed = glob_base(source)
            regex = glob_regex(source)
            hits = [p for p in sorted(self.files) if regex.fullmatch(p)]
            hits = [p for p in hits
                    if not excluded(os.path.relpath(p, fixed or '.'),
                                    item.get('exclude', ()))]
            if not hits:
                raise Fail('%s: nothing in the package matches %s'
                           % (where, source))
            for p in hits:
                out.append((item['kind'],
                            path + os.path.relpath(p, fixed or '.'), p))
        for soname, p in sorted(self.exported().items()):
            out.append(('link', '/usr/lib/likeos/lib/' + soname, p))
        return [{'kind': k, 'path': p, 'source': s} for k, p, s in out]

    def manifest(self, installed_size, built):
        r = self.r
        text = r['description']
        if isinstance(text, list):
            text = '\n\n'.join(text)
        m = {
            'format': 1, 'id': self.id, 'name': r['name'],
            'version': self.version,
            'architecture': r.get('architecture', 'x86_64'),
            'type': self.type, 'publisher': r.get('publisher', PUBLISHER),
            'summary': r['summary'], 'description': text,
        }
        for k in ('category', 'homepage'):
            if k in r:
                m[k] = r[k]
        m['license'] = r['license']
        m['built'] = built
        m['installed_size'] = installed_size
        m['dependencies'] = [
            {'name': d['name'], 'version': d.get('version', '')}
            for d in r.get('dependencies', ())]
        for k in ('provides', 'conflicts', 'entrypoint', 'desktop_entry',
                  'icon'):
            if r.get(k):
                m[k] = r[k]
        m['install'] = self.install_list()
        return m

    def metadata(self):
        """{metadata/...: Entry}."""
        out = {}
        texts = []
        files = self.r['license_files']
        if not files:
            raise Fail(self.path + ': no licence text')
        for spec in files:
            data = read_file(self.sources.one(spec, self.dir, self.path))
            try:
                data.decode('utf-8')
            except UnicodeDecodeError:
                # Some old texts carry a name in Latin-1.
                data = data.decode('latin-1').encode('utf-8')
            if len(files) > 1:
                title = spec.partition(':')[2] or spec
                data = ('==== %s ====\n\n' % title).encode() + data
            texts.append(data.rstrip(b'\n') + b'\n')
        out['metadata/LICENSE'] = Entry(FILE_644, data=b'\n\n'.join(texts))
        meta = take(self.r.get('metadata', {}), self.path + ': metadata', (),
                    ('icon', 'icon_cde', 'screenshot'))
        for key, name in (('icon', 'icon.png'), ('icon_cde', 'icon-cde.png'),
                          ('screenshot', 'screenshot.png')):
            if key in meta:
                src = self.sources.one(meta[key], self.dir, self.path)
                out['metadata/' + name] = Entry(FILE_644,
                                                data=read_file(src))
        return out


def glob_regex(pattern):
    """The same wildcards as expand(), over paths instead of a disk."""
    out = ''
    i = 0
    while i < len(pattern):
        if pattern.startswith('**/', i):
            out += '(?:.*/)?'
            i += 3
        elif pattern.startswith('**', i):
            out += '.*'
            i += 2
        elif pattern[i] == '*':
            out += '[^/]*'
            i += 1
        elif pattern[i] == '?':
            out += '[^/]'
            i += 1
        else:
            out += re.escape(pattern[i])
            i += 1
    return re.compile(out)


# --- the ELF check ---------------------------------------------------------

def provided_by_system(likeos_version):
    """[{name, version, libs}] from packages/system-provides.json."""
    path = os.path.join(PACKAGES, 'system-provides.json')
    table = take(load_json(path), path, ('format', 'provides'), ('comment',))
    out = []
    for item in table['provides']:
        where = '%s: %s' % (path, item.get('name'))
        take(item, where, ('name', 'version'),
             ('libs', 'comment', 'revision'))
        if not id_valid(item['name']):
            raise Fail(where + ': bad name')
        v = item['version']
        if v == 'likeos':
            version = likeos_version
        elif 'list' in v:
            take(v, where, ('list', 'package'))
            version = list_version(v['list'], v['package'])
        else:
            take(v, where, ('file', 'pattern'))
            hits = glob.glob(v['file'], root_dir=ROOT)
            if len(hits) != 1:
                raise Fail('%s: %d files are called %s'
                           % (where, len(hits), v['file']))
            text = read_file(os.path.join(ROOT, hits[0])).decode('utf-8')
            m = re.search(v['pattern'], text, re.M)
            if not m:
                raise Fail('%s: no version in %s' % (where, v['file']))
            version = '.'.join(m.groups())
        # What LikeOS changed in a library itself, for packages that need it.
        if 'revision' in item:
            version += '-%d' % item['revision']
        if not version_valid(version):
            raise Fail('%s: "%s" is not a version' % (where, version))
        out.append({'name': item['name'], 'version': version,
                    'libs': item.get('libs', [])})
    names = [p['name'] for p in out]
    if len(set(names)) != len(names):
        raise Fail(path + ': a capability is named twice')
    return out


def likeos_version(given=None):
    """LIKEOS_VERSION as a package version.  "0.2.9-HEAD" is on its way to
    0.2.9, which is what "~" says: 0.2.9~HEAD sorts before 0.2.9."""
    v = given or os.environ.get('LIKEOS_VERSION')
    if not v:
        text = read_file(os.path.join(ROOT, 'Makefile')).decode('utf-8')
        m = re.search(r'^LIKEOS_VERSION \?= *(\S+)', text, re.M)
        if not m:
            raise Fail('no LIKEOS_VERSION in the Makefile; give it with '
                       '--likeos-version')
        v = m.group(1)
    if not version_valid(v):
        v = v.replace('-', '~')
    if not version_valid(v):
        raise Fail('LIKEOS_VERSION "%s" cannot be written as a version' % v)
    return v


class ElfCheck:
    """Every library a file needs is there, and declared; every library
    dependency is needed; every symbol has a definition."""

    def __init__(self, recipe, system_dirs, recipes_dir, capabilities):
        self.recipe = recipe
        self.dirs = system_dirs
        self.capabilities = {c['name']: c for c in capabilities}
        self.lib_capability = {}
        for c in capabilities:
            for lib in c['libs']:
                self.lib_capability[lib] = c['name']
        self.errors = []
        self.used = set()
        self.others = {}            # soname: (Recipe, path)
        self.other_ids = {}
        self.unavailable = {}
        for path in sorted(glob.glob(os.path.join(glob.escape(recipes_dir),
                                                  '*/recipe.json'))):
            d = os.path.dirname(path)
            if os.path.abspath(d) == recipe.dir:
                continue
            raw = load_json(path)
            if raw.get('type') != 'library':
                self.other_ids[raw.get('id')] = None
                continue
            try:
                other = Recipe(d, recipe.sources)
                exported = other.exported()
            except Fail as e:
                self.unavailable[raw.get('id')] = str(e)
                continue
            self.other_ids[other.id] = other
            for soname, p in exported.items():
                if soname in self.others:
                    raise Fail('%s and %s both have %s' % (
                        other.id, self.others[soname][0].id, soname))
                self.others[soname] = (other, p)

    def error(self, text):
        if text not in self.errors:
            self.errors.append(text)

    def system(self, soname):
        for d in self.dirs:
            p = os.path.join(d, soname)
            if os.path.isfile(p) and is_elf(p):
                return p
        return None

    def own(self, path, obj, soname):
        """The package's own file the loader finds for a library."""
        if soname in self.exports:
            return self.exports[soname]
        for d in obj.runpath:
            d = d.replace('${ORIGIN}', '$ORIGIN')
            if d.startswith('$ORIGIN'):
                rel = os.path.normpath(os.path.join(
                    '/' + os.path.dirname(path), d[7:].lstrip('/')))[1:]
            else:
                rel = None
                for i in self.install:
                    if i['kind'] == 'link' and \
                            (d + '/').startswith(i['path'] + '/'):
                        rel = i['source'] + d[len(i['path']):]
            if rel is not None:
                p = os.path.normpath(os.path.join(rel, soname))
                if p in self.recipe.files:
                    return p
        return None

    def resolve(self, path, obj, soname):
        """The file on this machine that satisfies a DT_NEEDED."""
        p = self.own(path, obj, soname)
        if p:
            return self.recipe.files[p].src
        if soname in self.others:
            other, lib = self.others[soname]
            if other.id in self.declared:
                self.used.add(other.id)
            else:
                self.error('%s needs %s of the package %s, which is not a '
                           'dependency' % (path, soname, other.id))
            return other.files[lib].src
        p = self.system(soname)
        if p:
            cap = self.lib_capability.get(soname)
            if cap in self.declared:
                self.used.add(cap)
            elif cap:
                self.error('%s needs %s of %s, which is not a dependency'
                           % (path, soname, cap))
            return p
        inside = [q for q in self.recipe.files
                  if os.path.basename(q) == soname]
        self.error('%s needs %s, which %s' % (
            path, soname, 'is in the package (%s) but where the loader does '
            'not look' % inside[0] if inside else 'nothing provides'))
        return None

    def closure(self, paths):
        """The given files and everything they load."""
        seen, todo = [], list(paths)
        while todo:
            p = todo.pop(0)
            if p in seen:
                continue
            seen.append(p)
            for soname in elf(p).needed:
                q = self.system(soname)
                if soname in self.others:
                    other, lib = self.others[soname]
                    q = other.files[lib].src
                q = self.own_sources.get(soname, q)
                if q:
                    todo.append(q)
        return seen

    def run(self):
        r = self.recipe
        objects = r.elf_files()
        self.exports = r.exported()
        self.install = r.install_list()
        # A library is found by its soname, which often is a link to it.
        self.own_sources = {}
        for p, o in objects.items():
            if not o.program:
                self.own_sources[o.soname or os.path.basename(p)] = \
                    r.files[p].src
        self.declared = {}
        for d in r.r.get('dependencies', ()):
            where = '%s: dependency %s' % (r.path, d.get('name'))
            take(d, where, ('name',), ('version', 'reason'))
            name, constraint = d['name'], d.get('version', '')
            if parse_constraint(constraint) is None:
                raise Fail(where + ': bad version constraint')
            self.declared[name] = d
            if name in self.unavailable:
                raise Fail('%s: cannot look into that package: %s'
                           % (where, self.unavailable[name]))
            version = None
            if name in self.capabilities:
                version = self.capabilities[name]['version']
            elif self.other_ids.get(name):
                version = self.other_ids[name].version
            elif name not in self.other_ids:
                self.error('the dependency %s is neither a package nor a '
                           'part of LikeOS' % name)
            if version and not constraint_match(constraint, version):
                self.error('the dependency "%s %s" does not accept the '
                           'version there is, %s' % (name, constraint,
                                                     version))

        if objects and not self.dirs:
            raise Fail('%s has programs or libraries; name the system\'s '
                       'library directories with --system-libs' % r.id)
        if r.r.get('architecture') == 'noarch' and objects:
            raise Fail('%s is "noarch" and has ELF files' % r.id)

        needs = {}
        for path, o in objects.items():
            needs[path] = [q for q in (self.resolve(path, o, s)
                                       for s in o.needed) if q]

        for name, d in self.declared.items():
            known = self.other_ids.get(name)
            libs = known.exported() if known else \
                self.capabilities.get(name, {}).get('libs')
            if libs and name not in self.used and 'reason' not in d:
                self.error('the dependency %s is not used by any file; '
                           'remove it, or say why it is there with "reason"'
                           % name)

        if not self.errors:
            self.symbols(objects, needs)
        if self.errors:
            raise Fail('%s:\n  %s' % (r.id, '\n  '.join(self.errors)))

    def symbols(self, objects, needs):
        # A module is loaded into a program that has libraries of its own,
        # and may use what those define.
        programs = [self.recipe.files[p].src for p, o in objects.items()
                    if o.program]
        host = None
        for path, o in objects.items():
            missing = set(o.undefined)
            for p in self.closure([self.recipe.files[path].src]):
                missing -= elf(p).defined
            if missing and not o.program:
                if host is None:
                    host = set()
                    for p in self.closure(programs):
                        host |= elf(p).defined
                missing -= host
            if missing:
                some = sorted(missing)
                self.error('%s uses %s%s, which no library defines' % (
                    path, ', '.join(some[:8]),
                    ' and %d more' % (len(some) - 8) if len(some) > 8
                    else ''))


# --- writing ---------------------------------------------------------------

class ZipWriter:
    """Only what the format allows: store or deflate, sizes known in the
    local header, one time stamp for all entries."""

    def __init__(self, f, when):
        self.f = f
        self.central = []
        t = time.gmtime(max(when, 315532800))       # 1980, the ZIP epoch
        if t.tm_year > 2107:
            raise Fail('the time stamp is past what ZIP can hold')
        self.date = (t.tm_year - 1980) << 9 | t.tm_mon << 5 | t.tm_mday
        self.time = t.tm_hour << 11 | t.tm_min << 5 | t.tm_sec // 2

    def _header(self, name, method, crc, csize, size):
        flags = 0 if name.isascii() else 0x800
        return struct.pack('<HHHHHIIIH', 20, flags, method, self.time,
                           self.date, crc, csize, size,
                           len(name.encode('utf-8')))

    def add(self, name, mode, reader, size):
        """reader() yields the content; it may be called twice."""
        raw = name.encode('utf-8')
        start = self.f.tell()
        for method in (8, 0):
            self.f.seek(start)
            self.f.truncate()
            self.f.write(b'\0' * 30 + raw)
            crc = csize = total = 0
            z = zlib.compressobj(9, zlib.DEFLATED, -15)
            for chunk in reader():
                crc = zlib.crc32(chunk, crc)
                total += len(chunk)
                if method:
                    chunk = z.compress(chunk)
                self.f.write(chunk)
                csize += len(chunk)
            if method:
                chunk = z.flush()
                self.f.write(chunk)
                csize += len(chunk)
            if total != size:
                raise Fail('%s changed while it was being read' % name)
            if method == 0 or csize < size:
                break
        header = self._header(name, method, crc, csize, size)
        end = self.f.tell()
        self.f.seek(start)
        self.f.write(b'PK\3\4' + header + struct.pack('<H', 0))
        self.f.seek(end)
        self.central.append(
            b'PK\1\2' + struct.pack('<H', 3 << 8 | 20) + header +
            struct.pack('<HHHHII', 0, 0, 0, 0, mode << 16, start) + raw)

    def close(self):
        start = self.f.tell()
        for c in self.central:
            self.f.write(c)
        size = self.f.tell() - start
        n = len(self.central)
        if n > min(MAX_ENTRIES, 0xfffe):
            raise Fail('too many files for one package: %d' % n)
        self.f.write(b'PK\5\6' + struct.pack('<HHHHIIH', 0, 0, n, n, size,
                                             start, 0))
        if self.f.tell() > MAX_ARCHIVE:
            raise Fail('the package is larger than 2 GiB')


def entry_reader(entry):
    if entry.data is not None:
        return lambda: iter((entry.data,))

    def read():
        with open(entry.src, 'rb') as f:
            while True:
                chunk = f.read(1 << 20)
                if not chunk:
                    return
                yield chunk
    return read


def digest(entry):
    h = hashlib.sha256()
    size = 0
    for chunk in entry_reader(entry)():
        h.update(chunk)
        size += len(chunk)
    return h.hexdigest(), size


def dump_json(obj):
    return (json.dumps(obj, ensure_ascii=False, indent=2) + '\n').encode()


def strip_wanted():
    """The Makefile's two switches: NO_STRIP=1 or NO_STRIP_USER set to
    anything keeps the symbols."""
    return os.environ.get('NO_STRIP', '0') != '1' and \
        not os.environ.get('NO_STRIP_USER')


def neutral_root():
    """What the programs name instead of this source tree: a path of the same
    length, because it replaces the real one inside compiled files."""
    n = len(os.fsencode(ROOT))
    for name in (b'/usr/src/likeos', b'/likeos', b'/src'):
        if len(name) <= n:
            return name + b'/' * (n - len(name))
    raise Fail('the path of this source tree is too short: ' + ROOT)


def hide_root(path):
    """Compilers leave the names of source files in messages, and linkers
    search paths; both would tell every user where, and under whose name,
    the package was built, and make its bytes depend on it."""
    root, other = os.fsencode(ROOT), neutral_root()
    if not os.path.getsize(path):
        return
    with open(path, 'r+b') as f, mmap.mmap(f.fileno(), 0) as m:
        at = m.find(root)
        while at >= 0:
            m[at:at + len(root)] = other
            at = m.find(root, at + len(root))


def keep_debug(src, package, path):
    """What stripping takes away goes to the store of debug information, so
    that a crash log of the packaged program can be read later.  It is known
    by the build ID, and that covers one run of the linker: the debug
    information has to come from this very file, a second build of the same
    sources has another ID.  Neither strip nor hide_root changes the ID.
    A package is not worse for a failure here, so that is only a warning."""
    script = os.path.join(ROOT, 'host', 'install-debug.sh')
    try:
        done = subprocess.run([script, src, 'package',
                               'packages/%s/%s' % (package, path)])
    except OSError as x:
        warn('debug information of %s: %s' % (path, x))
        return
    if done.returncode:
        warn('the debug information of %s was not stored' % path)


def strip_files(files, work, package):
    for i, (path, e) in enumerate(sorted(files.items())):
        if not e.src or not is_elf(e.src):
            continue
        keep_debug(e.src, package, path)
        if not e.strip or not strip_wanted():
            out = os.path.join(work, 'copy-%d' % i)
            shutil.copyfile(e.src, out)
            hide_root(out)
            check_segments(out, path)
            e.src = out
            continue
        o = elf(e.src)
        # A shared library keeps the symbols relocations refer to; a program
        # needs none beside its dynamic ones.
        how = '--strip-all' if o.program or not o.dynamic \
            else '--strip-unneeded'
        out = os.path.join(work, 'strip-%d' % i)
        try:
            subprocess.run(['strip', how, '-o', out, e.src], check=True)
        except (OSError, subprocess.CalledProcessError) as x:
            raise Fail('strip %s: %s' % (path, x))
        hide_root(out)
        check_segments(out, path)
        e.src = out


def cmd_build(args):
    sources = Sources(args.source)
    system_dirs = [d for group in args.system_libs or () for d in group]
    for d in system_dirs:
        if not os.path.isdir(d):
            raise Fail('--system-libs: no directory ' + d)
    signer = Signer(args.public_key)
    capabilities = provided_by_system(likeos_version(args.likeos_version))
    keys = {signer.id: (signer.name, signer.raw)}
    for directory in args.recipe:
        build_one(args, directory, sources, system_dirs, signer,
                  capabilities, keys)


def build_one(args, directory, sources, system_dirs, signer, capabilities,
              keys):
    recipe = Recipe(directory, sources)
    ElfCheck(recipe, system_dirs, args.recipes or
             os.path.dirname(recipe.dir), capabilities).run()
    # The manifest is made before stripping: it looks at the libraries.
    built = source_date()
    install_probe = recipe.manifest(0, built)
    os.makedirs(args.work, exist_ok=True)
    os.makedirs(args.out, exist_ok=True)
    out = os.path.join(args.out, package_file_name(recipe.dir))
    with tempfile.TemporaryDirectory(dir=args.work) as work:
        strip_files(recipe.files, work, os.path.basename(recipe.dir))
        entries = {}
        size = 0
        for path, e in recipe.files.items():
            entries['files/' + path] = e
            size += os.path.getsize(e.src) if e.src else len(e.data)
        manifest = dict(install_probe, installed_size=size)
        entries.update(recipe.metadata())
        entries['manifest.json'] = Entry(FILE_644, data=dump_json(manifest))

        sums = {}
        lines = []
        for path in sorted(entries, key=lambda p: p.encode('utf-8')):
            sha, length = sums[path] = digest(entries[path])
            lines.append('%s %06o %d %s\n' % (sha, entries[path].mode,
                                              length, path))
            check_tree_path(entries[path], path)
        checksums = ''.join(lines).encode('utf-8')
        entries['checksums'] = Entry(FILE_644, data=checksums)
        entries['signature'] = Entry(
            FILE_644, data=signer.signature(SIG_PACKAGE, checksums))
        for p in ('checksums', 'signature'):
            sums[p] = (None, len(entries[p].data))

        order = [p for p in HEAD + METADATA if p in entries]
        order += sorted((p for p in entries if p.startswith('files/')),
                        key=lambda p: p.encode('utf-8'))
        fd, tmp = tempfile.mkstemp(prefix='.lpkg-', dir=args.out)
        try:
            with os.fdopen(fd, 'w+b') as f:
                z = ZipWriter(f, built)
                for path in order:
                    e = entries[path]
                    z.add(path, e.mode, entry_reader(e), sums[path][1])
                z.close()
                f.flush()
                os.fsync(f.fileno())
            os.chmod(tmp, 0o644)
            # Nothing leaves this program that its own reader refuses.
            verify_package(tmp, keys)
            os.replace(tmp, out)
        except BaseException:
            os.unlink(tmp)
            raise
    print('%s %s: %s (%d files, %.1f MB, installed %.1f MB)' % (
        recipe.id, recipe.version, out, len(recipe.files),
        os.path.getsize(out) / 1e6, size / 1e6))


def check_tree_path(entry, path):
    """No shipped file may name this source tree or the home directory of
    who built it (hide_root has taken it out of programs)."""
    names = [os.fsencode(ROOT)]
    home = os.path.realpath(os.path.expanduser('~'))
    if home not in ('/', '/root'):
        names.append(os.fsencode(home) + b'/')
    longest = max(map(len, names))
    tail = b''
    for chunk in entry_reader(entry)():
        for name in names:
            if name in tail + chunk:
                raise Fail('%s contains the path %s of this machine'
                           % (path, os.fsdecode(name)))
        tail = (tail + chunk)[-longest:]


# --- the manifest's rules --------------------------------------------------

COMPONENT = r'[^/]+'
INSTALL_PATHS = {
    'link': [
        r'/usr/(?:bin|sbin|libexec)/' + COMPONENT,
        r'/usr/lib/likeos/lib/[^/]*\.so[^/]*',
        r'/usr/(?:lib|share)/' + COMPONENT,
        r'/usr/share/icons/[^/]+/[^/]+/[^/]+/' + COMPONENT,
        r'/usr/share/man/man[1-8]/' + COMPONENT,
    ],
    'copy': [
        r'/usr/share/man/man[1-8]/' + COMPONENT,
        r'/usr/share/applications/[^/]+\.desktop',
        r'/usr/share/glib-2\.0/schemas/[^/]+\.xml',
        r'/usr/share/mime/packages/[^/]+\.xml',
        r'/usr/share/dbus-1/services/[^/]+\.service',
    ],
    'config': [r'/etc/[^/]+/.+'],
    'shortcut': [r'[^/]+\.desktop'],
}
# Directories of LikeOS below /usr/lib and /usr/share: a package can put
# something into some of them, but never be one.
SYSTEM_NAMES = {
    '/usr/lib': {'likeos', 'xorg', 'dri', 'gbm', 'gio', 'locale', 'pkgconfig',
                 'modules', 'firmware'},
    '/usr/share': {'applications', 'icons', 'mime', 'glib-2.0', 'dbus-1',
                   'man', 'locale', 'fonts', 'X11', 'themes', 'likeos',
                   'zoneinfo', 'xsessions', 'terminfo', 'backgrounds',
                   'pixmaps', 'sounds', 'doc', 'licenses', 'aclocal',
                   'pkgconfig', 'lightdm', 'keymaps'},
}
CONFIG_NEVER = ('/etc/likeos/', '/etc/ssl/', '/etc/pam.d/', '/etc/X11/',
                '/etc/lightdm/', '/etc/dbus-1/')


def text_ok(s, limit, newline=False):
    return isinstance(s, str) and 0 < len(s.encode('utf-8', 'replace')) \
        <= limit and not any((ord(c) < 32 and not (newline and c == '\n'))
                             or ord(c) == 127 for c in s)


def check_manifest(m, files):
    """files: {path below files/: mode}."""
    required = ('format', 'id', 'name', 'version', 'architecture', 'type',
                'publisher', 'summary', 'description', 'license', 'built',
                'installed_size', 'dependencies', 'install')
    optional = ('category', 'homepage', 'provides', 'conflicts', 'entrypoint',
                'desktop_entry', 'icon')
    take(m, 'manifest', required, optional)
    if m['format'] != 1 or isinstance(m['format'], bool):
        raise Fail('manifest: unknown format')
    for k in ('name', 'publisher', 'summary', 'license'):
        if not text_ok(m[k], 1024):
            raise Fail('manifest: bad "%s"' % k)
    if not text_ok(m['description'], 65536, True):
        raise Fail('manifest: bad "description"')
    if not id_valid(m['id']):
        raise Fail('manifest: bad "id"')
    if not version_valid(m['version']):
        raise Fail('manifest: bad "version"')
    if m['architecture'] not in ('x86_64', 'noarch'):
        raise Fail('manifest: bad "architecture"')
    if m['type'] not in ('application', 'library'):
        raise Fail('manifest: bad "type"')
    if m.get('category', 'System') not in CATEGORIES:
        raise Fail('manifest: bad "category"')
    if not re.fullmatch(r'https?://\S+', m.get('homepage', 'https://x')):
        raise Fail('manifest: bad "homepage"')
    for k in ('built', 'installed_size'):
        if type(m[k]) is not int or m[k] < 0:
            raise Fail('manifest: bad "%s"' % k)
    seen = set()
    for d in m['dependencies']:
        take(d, 'manifest: dependencies', ('name', 'version'))
        if not id_valid(d['name']) or d['name'] in seen or \
                d['name'] == m['id'] or parse_constraint(d['version']) is None:
            raise Fail('manifest: bad dependency "%s"' % d['name'])
        seen.add(d['name'])
    for d in m.get('provides', ()):
        take(d, 'manifest: provides', ('name', 'version'))
        if not id_valid(d['name']) or not version_valid(d['version']):
            raise Fail('manifest: bad "provides"')
    for c in m.get('conflicts', ()):
        if not id_valid(c) or c == m['id']:
            raise Fail('manifest: bad "conflicts"')

    def is_file(p):
        return isinstance(p, str) and files.get(p) in (FILE_644, FILE_755)

    def is_dir(p):
        return any(f.startswith(p + '/') for f in files)

    if 'entrypoint' in m and files.get(m['entrypoint']) != FILE_755:
        raise Fail('manifest: the entrypoint is not a program of the package')
    paths = set()
    for i in m['install']:
        take(i, 'manifest: install', ('kind', 'path', 'source'))
        kind, path, source = i['kind'], i['path'], i['source']
        where = 'manifest: install %s' % path
        if kind not in INSTALL_PATHS:
            raise Fail('%s: unknown kind "%s"' % (where, kind))
        if not isinstance(path, str) or not isinstance(source, str) or \
                not path_ok(path.lstrip('/')) or \
                path.startswith('/') != (kind != 'shortcut') or \
                not any(re.fullmatch(p, path) for p in INSTALL_PATHS[kind]):
            raise Fail(where + ': not a place for a "%s"' % kind)
        if os.path.basename(path) in SYSTEM_NAMES.get(os.path.dirname(path),
                                                      ()):
            raise Fail(where + ': a directory of LikeOS')
        if path.startswith('/usr/lib/likeos/lib/') and \
                m['type'] != 'library':
            raise Fail(where + ': only a library package puts libraries '
                       'there')
        if kind == 'config' and path.startswith(CONFIG_NEVER):
            raise Fail(where + ': not a place for a package')
        if path in paths:
            raise Fail(where + ': twice')
        paths.add(path)
        if kind == 'link':
            if source not in files and not is_dir(source):
                raise Fail('%s: no "%s" in the package' % (where, source))
        elif not is_file(source):
            raise Fail('%s: no file "%s" in the package' % (where, source))
    if 'desktop_entry' in m and \
            '/usr/share/applications/' + m['desktop_entry'] not in paths:
        raise Fail('manifest: the desktop entry is not installed')


# --- reading ---------------------------------------------------------------

def png_size(data):
    if data[:16] != b'\x89PNG\r\n\x1a\n\0\0\0\rIHDR' or len(data) < 24:
        return None
    return struct.unpack_from('>II', data, 16)


class ZipReader:
    """A reader that takes nothing but what the format describes; it shares
    no code with the writer."""

    def __init__(self, f):
        self.f = f
        size = os.fstat(f.fileno()).st_size
        if size > MAX_ARCHIVE or size < 22:
            raise Fail('not a package (size)')
        end = self._at(size - 22, 22)
        if end[:4] != b'PK\5\6':
            raise Fail('not a package (no ZIP end record at the end)')
        disk, cdisk, here, total, csize, coff, comment = \
            struct.unpack('<HHHHIIH', end[4:])
        if disk or cdisk or here != total or comment or total == 0xffff or \
                coff + csize != size - 22:
            raise Fail('the ZIP end record is wrong')
        if total > MAX_ENTRIES:
            raise Fail('too many entries')
        central = self._at(coff, csize)
        self.entries = {}
        pos = 0
        expected = 0
        for _ in range(total):
            pos, expected = self._entry(central, pos, expected)
        if pos != csize:
            raise Fail('data behind the last central header')
        if expected != coff:
            raise Fail('data between the last entry and the directory')

    def _at(self, off, n):
        self.f.seek(off)
        data = self.f.read(n)
        if len(data) != n:
            raise Fail('the archive is cut short')
        return data

    def _entry(self, central, pos, expected):
        h = central[pos:pos + 46]
        if len(h) != 46 or h[:4] != b'PK\1\2':
            raise Fail('a central header is wrong')
        (made, need, flags, method, mtime, mdate, crc, csize, size, nlen,
         xlen, clen, disk, iattr, xattr, off) = struct.unpack(
             '<HHHHHHIIIHHHHHII', h[4:])
        raw = central[pos + 46:pos + 46 + nlen]
        if len(raw) != nlen:
            raise Fail('a central header is wrong')
        try:
            name = raw.decode('utf-8')
        except UnicodeDecodeError:
            raise Fail('an entry name is not UTF-8')
        if nlen > MAX_NAME or not path_ok('files/' + name if nlen < 1000
                                          else name):
            raise Fail('a forbidden entry name: %r' % name)
        if made != (3 << 8 | 20) or need > 20 or flags & ~0x800 or \
                method not in (0, 8) or xlen or clen or disk or iattr or \
                xattr & 0xffff or size == MAX_FILE or csize == MAX_FILE:
            raise Fail('%s: something the format does not allow' % name)
        mode = xattr >> 16
        if mode not in (FILE_644, FILE_755, LINK_777):
            raise Fail('%s: the mode %06o is not allowed' % (name, mode))
        if method == 0 and size != csize:
            raise Fail(name + ': stored with two sizes')
        if off != expected:
            raise Fail(name + ': a gap or an overlap in the archive')
        local = self._at(off, 30 + nlen)
        if local[:4] != b'PK\3\4' or local[30:] != raw or \
                struct.unpack('<HHHHHIIIHH', local[4:30]) != \
                (need, flags, method, mtime, mdate, crc, csize, size, nlen,
                 0):
            raise Fail(name + ': the local and the central header differ')
        if name in self.entries:
            raise Fail(name + ': twice in the archive')
        if size > LIMITS.get(name, MAX_FILE - 1):
            raise Fail(name + ': too large')
        self.entries[name] = (mode, method, crc, csize, size, off + 30 + nlen)
        return pos + 46 + nlen, off + 30 + nlen + csize

    def chunks(self, name):
        """The content, checked against size and CRC."""
        mode, method, crc, csize, size, off = self.entries[name]
        z = zlib.decompressobj(-15) if method else None
        got, sum32 = 0, 0
        self.f.seek(off)
        left = csize
        while left:
            data = self.f.read(min(left, 1 << 20))
            if not data:
                raise Fail(name + ': cut short')
            left -= len(data)
            while data:
                if z:
                    try:
                        out = z.decompress(data, 1 << 20)
                    except zlib.error as e:
                        raise Fail('%s: damaged (%s)' % (name, e))
                    data = z.unconsumed_tail
                    if z.unused_data:
                        raise Fail(name + ': data behind its end')
                else:
                    out, data = data, b''
                got += len(out)
                if got > size:
                    raise Fail(name + ': larger than declared')
                sum32 = zlib.crc32(out, sum32)
                yield out
        if z:
            out = z.flush()
            got += len(out)
            sum32 = zlib.crc32(out, sum32)
            if got > size:
                raise Fail(name + ': larger than declared')
            yield out
            if not z.eof or z.unused_data:
                raise Fail(name + ': its compressed data is damaged')
        if got != size or sum32 != crc:
            raise Fail(name + ': damaged (size or CRC)')

    def read(self, name):
        return b''.join(self.chunks(name))


def strict_json(data):
    """RFC 8259, whole numbers only, no duplicate names, 32 levels."""
    def refuse(text):
        raise ValueError('a number that is not a whole number: ' + text)

    if data.startswith(b'\xef\xbb\xbf'):
        raise Fail('manifest.json: a byte order mark')
    try:
        m = json.loads(data.decode('utf-8'), object_pairs_hook=no_duplicates,
                       parse_float=refuse, parse_constant=refuse)
    except (ValueError, RecursionError) as e:
        raise Fail('manifest.json: %s' % e)

    def depth(v):
        if isinstance(v, dict):
            v = list(v.values())
        return 1 + max(map(depth, v), default=0) if isinstance(v, list) else 0
    if depth(m) > 32:
        raise Fail('manifest.json: too deep')
    return m


def verify_package(path, keys):
    """The manifest of a package, after checking everything about it."""
    with open(path, 'rb') as f:
        z = ZipReader(f)
        names = list(z.entries)
        fixed = [n for n in HEAD + METADATA if n in z.entries]
        for n in HEAD + ('metadata/LICENSE',):
            if n not in z.entries:
                raise Fail('no ' + n)
        rest = names[len(fixed):]
        if names[:len(fixed)] != fixed or \
                any(not n.startswith('files/') for n in rest):
            raise Fail('an unknown entry, or the entries are in the wrong '
                       'order')
        if any(z.entries[n][0] != FILE_644 for n in fixed):
            raise Fail('a metadata entry is not a plain file')

        checksums = z.read('checksums')
        signer = check_signature(z.read('signature'), SIG_PACKAGE, checksums,
                                 keys)
        try:
            lines = checksums.decode('utf-8').split('\n')
        except UnicodeDecodeError:
            raise Fail('checksums: not UTF-8')
        if lines.pop() != '':
            raise Fail('checksums: the last line has no end')
        listed = []
        for line in lines:
            m = re.fullmatch('([0-9a-f]{64}) ([0-7]{6}) (0|[1-9][0-9]*) (.+)',
                             line)
            if not m:
                raise Fail('checksums: a malformed line')
            sha, mode, size, name = m.groups()
            listed.append(name)
            if name not in z.entries or name in ('checksums', 'signature'):
                raise Fail('checksums: "%s" is not in the archive' % name)
            if z.entries[name][0] != int(mode, 8) or \
                    z.entries[name][4] != int(size):
                raise Fail(name + ': mode or size are not the signed ones')
            h = hashlib.sha256()
            for chunk in z.chunks(name):
                h.update(chunk)
            if h.hexdigest() != sha:
                raise Fail(name + ': its content is not the signed one')
        raw = [n.encode('utf-8') for n in listed]
        if raw != sorted(set(raw)):
            raise Fail('checksums: the lines are not in order')
        if len(listed) != len(names) - 2:
            raise Fail('an entry is not in the signed list')

        files = {n[6:]: z.entries[n][0] for n in rest}
        size = 0
        for n, mode in files.items():
            parts = n.split('/')
            for i in range(1, len(parts)):
                if '/'.join(parts[:i]) in files:
                    raise Fail('%s: below something that is not a directory'
                               % n)
            if mode == LINK_777:
                try:
                    target = z.read('files/' + n).decode('utf-8')
                except UnicodeDecodeError:
                    raise Fail(n + ': the link target is not UTF-8')
                if not link_inside(n, target):
                    raise Fail(n + ': the link leaves the package')
            size += z.entries['files/' + n][4]

        m = strict_json(z.read('manifest.json'))
        check_manifest(m, files)
        if m['installed_size'] != size:
            raise Fail('manifest: installed_size is %d, the files have %d'
                       % (m['installed_size'], size))
        for n in ('metadata/icon.png', 'metadata/icon-cde.png'):
            if n in z.entries and png_size(z.read(n)) != (128, 128):
                raise Fail(n + ': not a PNG of 128x128')
        if 'metadata/screenshot.png' in z.entries and \
                not png_size(z.read('metadata/screenshot.png')):
            raise Fail('metadata/screenshot.png: not a PNG')
        if m['type'] == 'application' and \
                'metadata/icon.png' not in z.entries:
            raise Fail('an application without metadata/icon.png')
        return m, signer, {n: z.read(n) for n in METADATA[:3]
                           if n in z.entries}


def cmd_verify(args):
    keys = load_keys(args.keys)
    bad = 0
    for path in args.file:
        try:
            m, signer, _ = verify_package(path, keys)
            print('%s: good, %s %s, signed by %s'
                  % (path, m['id'], m['version'], signer))
        except (Fail, OSError) as e:
            print('%s: BAD: %s' % (path, e), file=sys.stderr)
            bad += 1
    if bad:
        raise Fail('%d of %d packages are bad' % (bad, len(args.file)))


# --- the repository index --------------------------------------------------

def cmd_index(args):
    signer = Signer(args.public_key)
    keys = {signer.id: (signer.name, signer.raw)}
    directory = args.directory
    if not os.path.isdir(directory):
        raise Fail('no directory ' + directory)
    packages = []
    pictures = {}
    ids = {}
    for path in sorted(glob.glob(os.path.join(glob.escape(directory),
                                              '*.lpkg'))):
        name = os.path.basename(path)
        try:
            m, _, meta = verify_package(path, keys)
        except Fail as e:
            raise Fail('%s: %s' % (path, e))
        if m['id'] in ids:
            raise Fail('%s and %s are both %s' % (ids[m['id']], name,
                                                  m['id']))
        ids[m['id']] = name
        h = hashlib.sha256()
        with open(path, 'rb') as f:
            while True:
                chunk = f.read(1 << 20)
                if not chunk:
                    break
                h.update(chunk)
        item = {'file': name, 'size': os.path.getsize(path),
                'sha256': h.hexdigest()}
        for entry, member, target in (
                ('metadata/icon.png', 'icon_sha256', 'icons/%s.png'),
                ('metadata/icon-cde.png', 'icon_cde_sha256',
                 'icons/%s-cde.png'),
                ('metadata/screenshot.png', 'screenshot_sha256',
                 'screenshots/%s.png')):
            if entry in meta:
                item[member] = hashlib.sha256(meta[entry]).hexdigest()
                pictures[target % m['id']] = meta[entry]
        item['manifest'] = {k: v for k, v in m.items() if k != 'install'}
        packages.append(item)
    if not packages:
        raise Fail('no *.lpkg files in ' + directory)
    packages.sort(key=lambda p: p['manifest']['id'])

    # The serial only ever rises: a system refuses an index with a smaller
    # one.  An unchanged set of packages keeps its index, and its serial.
    index_path = os.path.join(directory, 'index.json')
    serial = source_date()
    if os.path.exists(index_path):
        old = load_json(index_path)
        if old.get('packages') == packages:
            serial = old['serial']
        else:
            serial = max(serial, old['serial'] + 1)
    data = dump_json({'format': 1, 'serial': serial, 'packages': packages})

    for name, content in pictures.items():
        write_atomic(os.path.join(directory, name), content)
    for sub in ('icons', 'screenshots'):
        for path in glob.glob(os.path.join(glob.escape(directory), sub,
                                           '*.png')):
            if '%s/%s' % (sub, os.path.basename(path)) not in pictures:
                os.unlink(path)
    # The signature last: until it is there the old pair is what a reader
    # refuses, never a new index with nothing to check it by.
    write_atomic(index_path, data)
    write_atomic(index_path + '.sig', signer.signature(SIG_INDEX, data))
    print('%s: %d packages, serial %d' % (index_path, len(packages), serial))


# --- the source code -------------------------------------------------------

def cmd_sources(args):
    """One tar file for every package whose recipe has "sources": what its licence obliges whoever
    passes it on to offer.  The upstream archives are in there unchanged,
    beside the patches and the scripts that build them."""
    top = os.path.join(args.directory, 'sources')
    os.makedirs(top, exist_ok=True)
    wanted = set()
    for path in sorted(glob.glob(os.path.join(glob.escape(args.recipes), '*',
                                              'recipe.json'))):
        r = load_json(path)
        if 'sources' not in r:
            continue
        stem = package_file_name(os.path.dirname(path))[:-len('.lpkg')]
        if not os.path.exists(os.path.join(args.directory, stem + '.lpkg')):
            continue
        name = '%s-%s' % (stem, r['version'])
        wanted.add(name + '.tar')
        files = set(walk_files(os.path.dirname(os.path.abspath(path))))
        for pattern in r['sources']:
            found = glob.glob(os.path.join(glob.escape(ROOT), pattern))
            if not found:
                raise Fail('%s: sources: nothing matches "%s"'
                           % (path, pattern))
            for f in found:
                files.update(walk_files(f))
        out = os.path.join(top, name + '.tar')
        fd, tmp = tempfile.mkstemp(prefix='.src-', dir=top)
        try:
            with os.fdopen(fd, 'wb') as f, tarfile.open(
                    fileobj=f, mode='w', format=tarfile.GNU_FORMAT) as t:
                for f_path in sorted(files):
                    rel = os.path.relpath(f_path, ROOT)
                    if rel.startswith('..'):
                        raise Fail('%s is outside the source tree' % f_path)
                    info = t.gettarinfo(f_path, name + '/' + rel)
                    info.uid = info.gid = info.mtime = 0
                    info.uname = info.gname = ''
                    info.mode = 0o755 if info.mode & 0o100 else 0o644
                    if info.isreg():
                        with open(f_path, 'rb') as content:
                            t.addfile(info, content)
                    else:
                        t.addfile(info)
            os.chmod(tmp, 0o644)
            os.replace(tmp, out)
        except BaseException:
            os.unlink(tmp)
            raise
        print('%s (%.1f MB)' % (out, os.path.getsize(out) / 1e6))
    for old in os.listdir(top):
        if old.endswith('.tar') and old not in wanted:
            os.unlink(os.path.join(top, old))


def walk_files(path):
    if not os.path.isdir(path) or os.path.islink(path):
        return [path]
    out = []
    for base, dirs, names in os.walk(path):
        dirs[:] = [d for d in dirs if d != '__pycache__']
        out += [os.path.join(base, n) for n in names]
        out += [os.path.join(base, d) for d in dirs
                if os.path.islink(os.path.join(base, d))]
    return out


# --- what LikeOS provides --------------------------------------------------

def cmd_system(args):
    version = likeos_version(args.likeos_version)
    provides = [{'name': p['name'], 'version': p['version']}
                for p in provided_by_system(version)]
    provides.sort(key=lambda p: p['name'])
    write_atomic(args.out, dump_json({'format': 1, 'version': version,
                                      'provides': provides}))
    print('%s: LikeOS %s, %d capabilities' % (args.out, version,
                                              len(provides)))


# --- the command line ------------------------------------------------------

def main():
    ap = argparse.ArgumentParser(
        prog='lpkg-build.py', formatter_class=argparse.RawTextHelpFormatter,
        description=__doc__.split('\n\n')[0].partition(' - ')[2],
        epilog='How to write a recipe: packages/README.md')
    sub = ap.add_subparsers(dest='command', required=True)

    def public_key(p):
        p.add_argument('--public-key', default=PUBLIC_KEY, metavar='FILE',
                       help='the public key LikeOS trusts (default: %s)'
                       % os.path.relpath(PUBLIC_KEY, ROOT))

    p = sub.add_parser('keygen', help='create the signing key, once')
    p.add_argument('public_key', nargs='?', default=PUBLIC_KEY,
                   metavar='PUBLIC_KEY_FILE')
    p.set_defaults(run=cmd_keygen)

    p = sub.add_parser('build', help='make packages from recipes')
    p.add_argument('recipe', nargs='+', metavar='RECIPE_DIR')
    p.add_argument('--out', required=True, metavar='DIR',
                   help='where they go: packages/out/CODENAME')
    p.add_argument('--work', default=os.path.join(PACKAGES, '.work'))
    p.add_argument('--system-libs', action='append', nargs='+',
                   metavar='DIR', help="directories with LikeOS's libraries")
    p.add_argument('--source', action='append', default=[],
                   metavar='NAME=DIR', help='where a named source is')
    p.add_argument('--recipes', metavar='DIR',
                   help='the directory with all recipes (default: the one '
                   'the recipe is in)')
    p.add_argument('--likeos-version')
    public_key(p)
    p.set_defaults(run=cmd_build)

    p = sub.add_parser('index', help='write the repository index')
    p.add_argument('directory')
    public_key(p)
    p.set_defaults(run=cmd_index)

    p = sub.add_parser('sources', help='collect the source code to offer')
    p.add_argument('directory', help='the directory with the packages')
    p.add_argument('--recipes', default=PACKAGES)
    p.set_defaults(run=cmd_sources)

    p = sub.add_parser('verify', help='check package files')
    p.add_argument('file', nargs='+')
    p.add_argument('--keys', action='append', metavar='DIR_OR_FILE',
                   help='trusted public keys (default: %s)'
                   % os.path.relpath(os.path.dirname(PUBLIC_KEY), ROOT))
    p.set_defaults(run=cmd_verify)

    p = sub.add_parser('system', help='write system.json')
    p.add_argument('out')
    p.add_argument('--likeos-version')
    p.set_defaults(run=cmd_system)

    args = ap.parse_args()
    if args.command == 'verify' and not args.keys:
        args.keys = [os.path.dirname(PUBLIC_KEY)]
    try:
        args.run(args)
    except Fail as e:
        print('lpkg-build: %s' % e, file=sys.stderr)
        return 1
    except OSError as e:
        print('lpkg-build: %s' % e, file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())

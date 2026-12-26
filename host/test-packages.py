#!/usr/bin/env python3
"""
test-packages.py - the checks of host/test-packages.sh, which runs it

  test-packages.py TREE WORK NAME...

TREE is the staged image, never changed; WORK holds the throw-away key, the
packages (out/), the host's likepkg and the script "stage ROOT"; NAME... are
the packages that are on the image from the start.

Copyright (C) 2026 The LikeOS Project
"""

import hashlib
import json
import os
import re
import shutil
import sqlite3
import stat
import struct
import subprocess
import sys
import tempfile
import traceback
import zipfile

TREE, WORK, NAMES = sys.argv[1], sys.argv[2], sys.argv[3:]
LIKEPKG = WORK + '/host/likepkg'
COMPILE = 'ports/xorg/.hosttools/bin/glib-compile-schemas'
STATE = 'var/lib/likepkg'
# What the package manager itself keeps outside its packages.
MANAGER = ('Applications', 'usr/lib/likeos', 'etc/likeos/packages',
           'usr/share/likeos/packages', STATE)
GENERATED = {'usr/share/applications/mimeinfo.cache',
             'usr/share/glib-2.0/schemas/gschemas.compiled'}
# Files of the old image that are at no path any more, and why.
GONE = {
    'lib/libfmt.so.12': 'nothing uses it: VTE has what it needs compiled in',
    'lib/libfmt.so.12.2.0': 'the same',
    'usr/lib/gio/modules/libxfconfgsettingsbackend.so':
        'in the Xfce package at a place of its own; used only on request',
}

failures = 0


def check(ok, text):
    global failures
    if not ok:
        failures += 1
        print('  FAIL ' + text)
    return ok


def report(what, bad, limit=20):
    """One check over many paths: bad holds those it fails for."""
    global failures
    if bad:
        failures += 1
        print('FAIL %s (%d)' % (what, len(bad)))
        for b in sorted(bad)[:limit]:
            print('     ' + b)
    else:
        print('ok   ' + what)


def walk(root):
    """Every path below root, relative, with its lstat."""
    out = {}
    todo = ['']
    while todo:
        d = todo.pop()
        with os.scandir(os.path.join(root, d)) as it:
            for e in it:
                p = os.path.join(d, e.name)
                st = e.stat(follow_symlinks=False)
                out[p] = st
                if stat.S_ISDIR(st.st_mode):
                    todo.append(p)
    return out


def resolve(root, path):
    """What path is on the running system: links followed inside root."""
    done, todo, hops = [], path.strip('/').split('/'), 0
    while todo:
        c = todo.pop(0)
        if c in ('', '.'):
            continue
        if c == '..':
            done = done[:-1]
            continue
        full = os.path.join(root, *done, c)
        if os.path.islink(full):
            hops += 1
            if hops > 40:
                return None
            target = os.readlink(full)
            if target.startswith('/'):
                done = []
            todo = target.split('/') + todo
        else:
            done.append(c)
    p = os.path.join(root, *done)
    return p if os.path.lexists(p) else None


def is_elf(path):
    with open(path, 'rb') as f:
        return f.read(4) == b'\x7fELF'


def digest(path):
    h = hashlib.sha256()
    with open(path, 'rb') as f:
        while chunk := f.read(1 << 20):
            h.update(chunk)
    return h.digest()


# The builder replaces the path of this tree inside programs by one of the same
# length (neutral_root() in host/lpkg-build.py).
HERE = os.fsencode(os.getcwd())
HIDDEN = b'/usr/src/likeos'.ljust(len(HERE), b'/')


def loaded(path, hide=False):
    """The part of an ELF file that is loaded, without the ELF header (it
    holds the place of the section table, which stripping moves); with hide
    as the builder leaves it."""
    h = hashlib.sha256()
    keep = len(HERE) - 1 if hide else 0
    with open(path, 'rb') as f:
        e = f.read(64)
        off, = struct.unpack_from('<Q', e, 32)
        size, num = struct.unpack_from('<HH', e, 54)
        f.seek(off)
        table = f.read(size * num)
        for i in range(num):
            kind, _, o, va, _, length, mem, _ = struct.unpack_from(
                '<IIQQQQQQ', table, i * size)
            if kind != 1:
                continue
            h.update(struct.pack('<QQQ', va, length, mem))
            if o == 0:
                o, length = 64, length - 64
            f.seek(o)
            rest = b''
            while length:
                chunk = f.read(min(length, 1 << 20))
                if not chunk:
                    raise ValueError(path + ': truncated')
                length -= len(chunk)
                if hide:
                    # The path may lie across two chunks.
                    chunk = (rest + chunk).replace(HERE, HIDDEN)
                    rest = chunk[len(chunk) - keep:]
                    chunk = chunk[:len(chunk) - keep]
                h.update(chunk)
            h.update(rest)
    return h.digest()


def entry(path):
    """A desktop entry without its comments."""
    with open(path, encoding='utf-8') as f:
        return [l for l in f if l.strip() and not l.startswith('#')]


def same(a, b):
    """Whether b, from a package, is a of the old image."""
    if os.path.samefile(a, b):
        return True
    if a.endswith('.desktop'):
        return entry(a) == entry(b)
    if os.path.getsize(a) == os.path.getsize(b) and digest(a) == digest(b):
        return True
    return is_elf(a) and is_elf(b) and \
        loaded(a, hide=True) == loaded(b)


def run(*cmd, ok=True):
    r = subprocess.run(cmd, capture_output=True, text=True)
    if ok and r.returncode:
        sys.exit('%s: exit status %d\n%s%s' % (' '.join(cmd), r.returncode,
                                               r.stdout, r.stderr))
    return r


def likepkg(root, *args, ok=True):
    return run(LIKEPKG, '--root', root, '--tool',
               'glib-compile-schemas=' + COMPILE, *args, ok=ok)


def owned(root):
    db = sqlite3.connect('file:%s/%s/database/packages.db?mode=ro'
                         % (root, STATE), uri=True)
    files = {p.lstrip('/'): (o, t) for p, o, t in
             db.execute('SELECT file_path, owner_package, file_type FROM files')}
    packages = dict(db.execute('SELECT package_id, install_reason FROM packages'))
    db.close()
    return files, packages


def in_manager(p):
    return any(p == m or p.startswith(m + '/') for m in MANAGER)


def manifests():
    out = {}
    for f in sorted(os.listdir(WORK + '/out')):
        if f.endswith('.lpkg'):
            with zipfile.ZipFile(WORK + '/out/' + f) as z:
                m = json.loads(z.read('manifest.json'))
                out[m['id']] = (m, set(z.namelist()))
    return out


def remove(path):
    if os.path.isdir(path) and not os.path.islink(path):
        shutil.rmtree(path)
    elif os.path.lexists(path):
        os.unlink(path)


def take_out(root, packages):
    """Make the copy the tree the packages are installed into."""
    if os.path.exists('%s/%s/database/packages.db' % (root, STATE)):
        # Staged with packages already, signed with the real key.
        likepkg(root, 'remove', '-y', '--force', *owned(root)[1])
        for m in ('etc/likeos/packages', STATE, 'usr/share/likeos/packages',
                  'Applications', 'usr/lib/likeos/lib'):
            remove(os.path.join(root, m))
        return
    for m, names in packages.values():
        for i in m['install']:
            if i['kind'] == 'shortcut':
                for home in ('etc/skel', 'root'):
                    remove('%s/%s/Desktop/%s' % (root, home, i['path']))
                continue
            remove(root + i['path'])
            if i['path'].startswith('/usr/lib/likeos/lib/'):
                # The library, under each of its names.
                stem = re.sub(r'\.so.*', '.so', os.path.basename(i['path']))
                for f in os.listdir(root + '/lib'):
                    if f == stem or f.startswith(stem + '.'):
                        os.unlink('%s/lib/%s' % (root, f))
    for g in GONE:
        remove(os.path.join(root, g))
    # Written again by the package manager; left as they are, they would hide
    # that it does not.
    for g in GENERATED:
        os.unlink(os.path.join(root, g))
    run(COMPILE, root + '/usr/share/glib-2.0/schemas')


def needed(path):
    """DT_NEEDED and DT_RUNPATH/DT_RPATH, or None for what the loader never
    sees (static programs, kernel, objects)."""
    r = subprocess.run(['readelf', '-dW', path], capture_output=True,
                       text=True).stdout
    return re.findall(r'\(NEEDED\).*\[(.*)\]', r)


def libraries(root, tree):
    """Every NEEDED library is found the way the loader looks for it; what
    stays on the image needs none of the packages'."""
    missing, wrong = [], []
    for p, st in tree.items():
        full = os.path.join(root, p)
        if not stat.S_ISREG(st.st_mode) or st.st_size < 64 or \
                p.startswith(('lib/firmware/', 'boot/', 'install/')) or \
                not is_elf(full):
            continue
        packaged = in_manager(p)
        for lib in needed(full):
            for d in ('lib', 'usr/lib/likeos/lib', ''):
                hit = resolve(root, os.path.join(d, lib))
                if hit:
                    break
            if not hit:
                missing.append('%s needs %s' % (p, lib))
            elif d == 'usr/lib/likeos/lib' and not packaged:
                wrong.append('%s needs %s of a package' % (p, lib))
    report('every needed library is found', missing)
    report('nothing of the system needs a library of a package', wrong)


def compare_old(root, old, new):
    lost, differ, moved = [], [], 0
    for p, st in old.items():
        if stat.S_ISDIR(st.st_mode) or p in GENERATED or p in GONE or \
                in_manager(p) or p == 'etc/likeos-release':
            continue
        a = resolve(TREE, p)
        b = resolve(root, p)
        if b is None and p.startswith('lib/lib'):
            # By the name the loader asks for; a file's full version is
            # nobody's name for it.
            b = resolve(root, 'usr/lib/likeos/lib/' + p[4:])
            if b is None and a:
                with_name = [l for l in os.listdir(
                    root + '/usr/lib/likeos/lib') if
                    p[4:].startswith(l + '.')]
                b = with_name and resolve(
                    root, 'usr/lib/likeos/lib/' + with_name[0]) or None
        if a is None:
            continue            # a link to what is only there when it runs
        if b is None:
            lost.append(p)
        elif os.path.isdir(a) or os.path.isdir(b):
            if os.path.isdir(a) != os.path.isdir(b):
                differ.append(p)
        elif not same(a, b):
            differ.append(p)
        elif not os.path.samefile(a, b):
            moved += 1
            if (os.stat(a).st_mode ^ os.stat(b).st_mode) & 0o111:
                differ.append(p + ' (executable or not)')
    report('every path of the old image has the same contents '
           '(%d files moved)' % moved, lost + differ)


def names_of(root):
    """The tree as a comparable set: paths, types, modes, link targets."""
    out = {}
    for p, st in walk(root).items():
        link = os.readlink(os.path.join(root, p)) \
            if stat.S_ISLNK(st.st_mode) else ''
        size = st.st_size if stat.S_ISREG(st.st_mode) and \
            not p.startswith(STATE) else 0
        out[p] = (st.st_mode, size, link)
    return out


def tree_diff(a, b):
    return ['only before: ' + p for p in a if p not in b] + \
        ['only after: ' + p for p in b if p not in a] + \
        ['changed: ' + p for p in a if p in b and a[p] != b[p]]


def database(root):
    with open('%s/%s/database/packages.db' % (root, STATE), 'rb') as f:
        return f.read()


def fresh(name):
    root = '%s/%s' % (WORK, name)
    if os.path.lexists(root):
        shutil.rmtree(root)
    subprocess.run(['cp', '-al', TREE, root], check=True)
    # A database is written in place, and these are the original's files.
    state = os.path.join(root, STATE)
    if os.path.isdir(state):
        shutil.rmtree(state)
        subprocess.run(['cp', '-a', os.path.join(TREE, STATE), state],
                       check=True)
    return root


def snapshot():
    return {p: (st.st_ino, st.st_mode, st.st_size, st.st_mtime_ns)
            for p, st in walk(TREE).items()}


def staged(name, packages):
    """A copy of the image with the packages installed into it, and what was
    there before them."""
    root = fresh(name)
    take_out(root, packages)
    # A release of the test's own.  Moved into place: the file that is there
    # is the original tree's as well.
    release = root + '/etc/likeos-release'
    with open(release + '.new', 'w') as f:
        f.write('NAME="LikeOS"\nVERSION_CODENAME=test-name\n')
    os.replace(release + '.new', release)
    empty = names_of(root)
    run(WORK + '/stage', root)
    return root, empty


def image(packages, ids):
    """The image has what it had."""
    root, empty = staged('image', packages)
    old, new = walk(TREE), walk(root)
    files, installed = owned(root)

    report('the chosen packages are recorded as chosen, the others as needed',
           ['%s: %s' % i for i in installed.items()
            if (i[1] == 'explicit') != (i[0] in ids)] +
           [i for i in ids if i not in installed])
    report('every package in the build list is installed',
           [i for i in packages if i not in installed])
    compare_old(root, old, new)
    report('nothing is new that no package owns',
           [p for p in new if p not in empty and p not in files and
            not in_manager(p) and p not in GENERATED and
            not p.startswith('root/Desktop/')])

    libraries(root, new)
    twice = []
    for p in files:
        d, _, f = p.rpartition('/')
        if d == 'usr/lib/likeos/lib' and \
                os.path.lexists('%s/lib/%s' % (root, f)):
            twice.append(f)
    report('no library of a package is in /lib as well', twice)

    with open(root + '/etc/likeos/packages/repositories.conf') as f:
        urls = [i for i in f.read().splitlines() if i and i[0] != '#']
    report('packages come from the directory of the release',
           [] if urls == ['url = https://packages.systemtrap.com/test-name']
           else urls or ['no address'])

    for g in sorted(GENERATED):
        with open(os.path.join(TREE, g), 'rb') as a, \
                open(os.path.join(root, g), 'rb') as b:
            report('%s is the same' % os.path.basename(g),
                   [] if a.read() == b.read() else [g])
    shutil.rmtree(root)


def each(packages, ids, mine):
    """Those of mine removed and installed again, then all removed."""
    root, empty = staged('each-' + mine[0], packages)
    files, installed = owned(root)

    # The packages as the repository, so that libraries come back as needed.
    with open(root + '/etc/likeos/packages/repositories.conf', 'w') as f:
        f.write('url = file://%s/out/\n' % os.path.abspath(WORK))
    likepkg(root, 'refresh')

    # Removing everything has to give the tree the packages went into, with
    # what the package manager itself needs.
    full = names_of(root)
    for i in mine:
        r = likepkg(root, 'remove', '-y', i, ok=False)
        check(r.returncode == 0, 'remove %s: %s' % (i, r.stderr))
        left, still = owned(root)
        check(i not in still, i + ' is still recorded')
        now = walk(root)
        lost = [p for p in left if p not in now]
        check(not lost, 'removing %s took files of others: %s'
              % (i, lost[:3]))
        gone = [p for p, (o, _) in files.items()
                if o not in still and p in now and p not in empty and
                p not in left]
        check(not gone, 'removing %s left: %s' % (i, gone[:5]))
        needs = {d['name'] for k in still for d in packages[k][0]
                 .get('dependencies', [])}
        check({k for k in still if still[k] == 'automatic'} ==
              {k for k in needs if k in packages},
              'after removing %s the libraries are not the needed ones: %s'
              % (i, sorted(still)))
        r = likepkg(root, 'install', '-y', i, ok=False)
        check(r.returncode == 0, 'install %s: %s' % (i, r.stderr))
        check(owned(root)[1] == installed, 'installing %s again: %s'
              % (i, owned(root)[1]))
        back = names_of(root)
        diff = [d for d in tree_diff(full, back)
                if STATE not in d]
        check(not diff, 'removing and installing %s changed the tree: %s'
              % (i, diff[:5]))
        r = likepkg(root, 'verify', ok=False)
        check(r.returncode == 0, 'verify after %s: %s%s'
              % (i, r.stdout, r.stderr))
    print('%s   removed and installed again: %s'
          % ('ok' if not failures else '..', ' '.join(mine)))

    likepkg(root, 'remove', '-y', *owned(root)[1])
    report('removing all packages leaves nothing',
           [d for d in tree_diff(empty, names_of(root))
            if not in_manager(d.split(': ', 1)[1]) and
            d.split(': ', 1)[1] not in GENERATED])
    shutil.rmtree(root)


def repeated(packages, ids):
    """Twice from the start, and twice on one tree."""
    a, b = (staged(n, packages)[0] for n in ('once', 'again'))
    report('two stagings give the same tree',
           tree_diff(names_of(a), names_of(b)))
    report('two stagings give the same database',
           [] if database(a) == database(b) else ['packages.db'])
    first = names_of(a)
    run(WORK + '/stage', a)
    report('staging can be repeated on one tree',
           tree_diff(first, names_of(a)))
    for r in a, b:
        shutil.rmtree(r)


def start(part, *args):
    """A part of the test in a process of its own."""
    out = tempfile.TemporaryFile('w+')
    sys.stdout.flush()
    pid = os.fork()
    if pid:
        return pid, out
    code = 1
    try:
        os.dup2(out.fileno(), 1)
        os.dup2(out.fileno(), 2)
        part(*args)
        code = 1 if failures else 0
    except BaseException:
        traceback.print_exc()
    finally:
        sys.stdout.flush()
        sys.stderr.flush()
        os._exit(code)


def main():
    global failures
    before = snapshot()
    packages = manifests()
    ids = []
    for n in NAMES:
        with open('packages/%s/recipe.json' % n) as f:
            ids.append(json.load(f)['id'])
    half = (len(ids) + 1) // 2
    parts = [start(image, packages, ids), start(repeated, packages, ids)]
    parts += [start(each, packages, ids, m)
              for m in (ids[:half], ids[half:]) if m]
    for pid, out in parts:
        status = os.waitpid(pid, 0)[1]
        out.seek(0)
        sys.stdout.write(out.read())
        failures += status != 0

    after = snapshot()
    report('the original tree was not touched',
           [p for p in set(before) | set(after)
            if before.get(p) != after.get(p)])
    print('all passed' if not failures else 'FAILED')
    return 1 if failures else 0


if __name__ == '__main__':
    sys.exit(main())

"""
testlib.py - a system to install packages into, and what must hold in it

Every System has its own root, keys and repository below $LIKEPKG_WORK and
drives the command $LIKEPKG_BIN with --root.  check() compares the disk with
the database after every step: each path that was not there before belongs
to a package, and each path a package owns is there as recorded.

Copyright (C) 2026 The LikeOS Project
"""

import hashlib
import json
import os
import shutil
import sqlite3
import stat
import subprocess
import sys
import traceback
import urllib.parse

import mkpkg

BIN = os.environ["LIKEPKG_BIN"]
WORK = os.environ["LIKEPKG_WORK"]
KEY = mkpkg.Key()
STATE = "/var/lib/likepkg"
CACHES = {"/usr/share/applications/mimeinfo.cache"}


class Failure(Exception):
    pass


def need(cond, text):
    if not cond:
        raise Failure(text)


def long_name(short):
    return short if short.startswith(("org.", "net.")) else "net.likeos." + short


class System:
    def __init__(self, name, provides=(("org.gtk.gtk3", "3.24.52"),),
                 base=()):
        self.top = os.path.join(WORK, name)
        shutil.rmtree(self.top, ignore_errors=True)
        self.root = self.top + "/root"
        self.repo = self.top + "/repo"
        self.offer = {}
        self.serial = 1
        self.foreign = set()    # put there by the test, owned by nobody
        self.missing = set()    # owned, and taken away by the test
        self.files = 0
        os.makedirs(self.repo)
        for d in ("etc/likeos/packages/keys", "usr/bin", "usr/lib",
                  "usr/share/likeos/packages", "usr/share/applications",
                  "etc/skel/Desktop", "root/Desktop", "home/u/Desktop",
                  "Applications", "usr/share/icons/hicolor") + tuple(base):
            os.makedirs(self.root + "/" + d)
        self.write("/etc/likeos/packages/keys/test.pub", KEY.pub())
        self.write("/etc/likeos/packages/repositories.conf",
                   "# test\nurl = file://%s/\n" % self.repo)
        self.write("/usr/share/likeos/packages/system.json", json.dumps(
            {"format": 1, "version": "1.0", "provides":
             [{"name": n, "version": v} for n, v in provides]}))
        self.base = set(self.walk())

    # --- the disk

    def path(self, p):
        return self.root + p

    def write(self, p, text, mode=0o644):
        p = self.path(p)
        os.makedirs(os.path.dirname(p), exist_ok=True)
        with open(p, "wb") as f:
            f.write(text.encode() if isinstance(text, str) else text)
        os.chmod(p, mode)

    def put(self, p, text="mine\n"):
        """A file of the administrator's."""
        self.write(p, text)
        while p != "/":
            if p not in self.base:
                self.foreign.add(p)
            p = os.path.dirname(p)

    def read(self, p):
        with open(self.path(p), "rb") as f:
            return f.read().decode()

    def there(self, p):
        return os.path.lexists(self.path(p))

    def walk(self):
        for d, dirs, files in os.walk(self.root):
            rel = d[len(self.root):]
            for n in dirs + files:
                p = rel + "/" + n
                if not (p + "/").startswith(STATE + "/") and \
                        p not in ("/var", "/var/lib"):
                    yield p
            dirs[:] = [n for n in dirs if rel + "/" + n != STATE]

    def digest(self):
        """Everything outside the engine's own state, as text."""
        out = []
        for p in sorted(self.walk()):
            st = os.lstat(self.path(p))
            if stat.S_ISLNK(st.st_mode):
                what = "-> " + os.readlink(self.path(p))
            elif stat.S_ISREG(st.st_mode):
                with open(self.path(p), "rb") as f:
                    what = hashlib.sha256(f.read()).hexdigest()
                need(st.st_nlink == 1, p + " has a second name")
            else:
                what = "dir"
            out.append("%s %o %s" % (p, st.st_mode, what))
        return "\n".join(out)

    # --- the database

    def sql(self, q, *args):
        p = self.path(STATE + "/database/packages.db")
        if not os.path.exists(p):
            return []
        db = sqlite3.connect("file:%s?mode=ro" % urllib.parse.quote(p),
                             uri=True)
        try:
            return db.execute(q, args).fetchall()
        finally:
            db.close()

    def installed(self):
        """{short id: 'explicit' | 'automatic'}"""
        return {i.replace("net.likeos.", "", 1): r for i, r in
                self.sql("SELECT package_id, install_reason FROM packages")}

    def version(self, short):
        r = self.sql("SELECT version FROM packages WHERE package_id = ?",
                     long_name(short))
        return r[0][0] if r else None

    def check_copy(self):
        """The database is root's; everybody has a copy of it."""
        db, copy = (self.path(STATE + p) for p in
                    ("/database/packages.db", "/packages.db"))
        if not os.path.exists(db):
            return
        for p, mode in ((os.path.dirname(db), 0o700), (db, 0o600),
                        (copy, 0o644)):
            need(os.path.exists(p), "missing: " + p)
            now = os.stat(p).st_mode & 0o7777
            need(now == mode, "%s: mode %o" % (p, now))
        with open(db, "rb") as f, open(copy, "rb") as g:
            need(f.read() == g.read(), "the copy is not the database")
        left = [n for n in os.listdir(self.path(STATE)) if "tmp" in n]
        need(not left, "left: %s" % left)

    def check(self):
        left = os.listdir(self.path(STATE + "/transactions")) \
            if self.there(STATE + "/transactions") else []
        need(not left, "transactions left: %s" % left)
        left = [n for n in os.listdir(self.path(STATE + "/cache/packages"))] \
            if self.there(STATE + "/cache/packages") else []
        need(not left, "package cache left: %s" % left)
        self.check_copy()
        rows = {p: (t, s, m) for p, t, s, m in self.sql(
            "SELECT file_path, file_type, checksum, permissions FROM files")}
        disk = set(self.walk())
        kept = {p for (p,) in self.sql("SELECT path FROM leftovers")}
        for p in disk:
            owned = p in rows or p in self.base or p in self.foreign or \
                p in CACHES or p.replace("/root/", "/etc/skel/", 1) in rows \
                or any((p + "/").startswith(k + "/")
                                   for k in kept)
            need(owned, "nobody's: " + p)
            need(".likepkg" not in p, "left over: " + p)
            need(not (p in rows and p in self.base), "not ours: " + p)
        for p, (kind, digest, mode) in rows.items():
            if p in self.missing:
                continue
            need(p in disk, "missing: " + p)
            st = os.lstat(self.path(p))
            if kind == "directory":
                need(stat.S_ISDIR(st.st_mode), "no directory: " + p)
            elif kind == "symlink":
                need(stat.S_ISLNK(st.st_mode), "no link: " + p)
                got = hashlib.sha256(
                    os.readlink(self.path(p)).encode()).hexdigest()
                need(got == digest, "other link: " + p)
            else:
                need(stat.S_ISREG(st.st_mode), "no file: " + p)
                need(st.st_nlink == 1, "second name: " + p)
                if kind == "file":
                    with open(self.path(p), "rb") as f:
                        got = hashlib.sha256(f.read()).hexdigest()
                    need(got == digest, "other contents: " + p)
                    need(st.st_mode & 0o7777 == mode, "other mode: " + p)

    # --- the command

    def cmd(self, args, tools=True):
        c = [BIN, "--root", self.root]
        if tools:
            c += ["--tool", "glib-compile-schemas=/bin/true",
                  "--tool", "update-mime-database=/bin/true"]
        return c + list(args)

    def run(self, *args, rc=0, says=(), env=None, stdin="", check=True,
            tools=True):
        e = dict(os.environ)
        e.update(env or {})
        p = subprocess.run(self.cmd(args, tools), input=stdin.encode(),
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                           env=e, timeout=120)
        out = p.stdout.decode(errors="replace")
        need("Sanitizer" not in out and "runtime error" not in out, out)
        need(rc is None or p.returncode == rc, "%s: exit status %d, not %s\n%s"
             % (" ".join(args), p.returncode, rc, out))
        for s in [says] if isinstance(says, str) else says:
            need(s in out, "%s: does not say \"%s\"\n%s" % (
                " ".join(args), s, out))
        if check:
            self.check()
        return out

    def yes(self, *args, **kw):
        return self.run("--yes", *args, **kw)

    def refuse(self, *args, says=(), **kw):
        """Fails, says why, and changes nothing."""
        before, rows = self.digest(), self.installed()
        out = self.run("--yes", *args, rc=1, says=says, **kw)
        need("likepkg: " in out, "no reason given: " + out)
        need(self.digest() == before and self.installed() == rows,
             "%s failed and changed something" % (args,))
        return out

    # --- packages

    def make(self, short, version="1.0", files=None, key=KEY, meta=None,
             edit=None, sums=None, sig=None, text=None, zipargs=None, **kw):
        """A package file; its path."""
        m = mkpkg.manifest(long_name(short), version, **kw)
        data = mkpkg.package(m, files or {
            "share/hello": "%s %s\n" % (short, version)}, key, meta,
            edit, sums, sig, text, **(zipargs or {}))
        self.files += 1
        p = "%s/%d-%s.lpkg" % (self.top, self.files, short)
        with open(p, "wb") as f:
            f.write(data)
        self.last = (m, data)
        return p

    def publish(self, *args, **kw):
        """Offer a package (replacing the one of that id)."""
        self.make(*args, **kw)
        m, data = self.last
        self.offer[m["id"].replace("net.likeos.", "", 1) + ".lpkg"] = \
            (m, data)

    def refresh(self, **kw):
        self.serial += 1
        icons = kw.pop("icons", ())
        change = kw.pop("change", None)
        serial = kw.pop("serial", self.serial)
        key = kw.pop("key", KEY)
        mkpkg.repository(self.repo, self.offer, key, serial, icons, change)
        return self.run("refresh", **kw)


def main(tests):
    """Run the tests named t_*; "2/4": the second of four parts."""
    part, parts, names = 1, 1, []
    for a in sys.argv[1:]:
        if "/" in a:
            part, parts = map(int, a.split("/"))
        else:
            names.append(a)
    todo = sorted(n for n in tests if n.startswith("t_"))
    if names:
        todo = [n for n in todo if n[2:] in names]
    bad = 0
    todo = todo[part - 1::parts]
    for n in todo:
        try:
            tests[n](System(n[2:]))
        except Exception as e:
            bad += 1
            print("FAIL %s: %s" % (n[2:], e))
            if not isinstance(e, Failure):
                traceback.print_exc()
            else:
                for f in traceback.extract_tb(e.__traceback__):
                    if f.filename.endswith("testlib.py"):
                        continue
                    print("   at %s:%d %s" % (os.path.basename(f.filename),
                                              f.lineno, f.line))
        else:
            shutil.rmtree(os.path.join(WORK, n[2:]))
    print("%s: %d of %d passed" % (os.path.basename(sys.argv[0]),
                                   len(todo) - bad, len(todo)))
    sys.exit(bad != 0)

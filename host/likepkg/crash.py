#!/usr/bin/env python3
"""
crash.py - the systems and operations that crash.c is let loose on

usage: crash.py MODE PART/PARTS [NAME...]	(MODE: see crash.c)

With LIKEPKG_TEST_ALL set every kind of error is tried at every step, and
recovery is stopped at every step after every step, which takes hours;
otherwise at some of them.

Copyright (C) 2026 The LikeOS Project
"""

import os
import re
import shutil
import subprocess
import sys

from mkpkg import PROG
from scenarios import app
from testlib import System, WORK

CRASH = os.environ["LIKEPKG_CRASH"]


def with_lib(s, version):
    app(s, "ed", version, needs=["net.likeos.lib.x"],
        more=[("copy", "/usr/share/man/man1/ed.1", "share/conf")]
        if version != "2.0" else [("link", "/usr/bin/ed2", "bin/ed")])
    s.publish("lib.x", version, {"lib/libx.so.1": ("elf " + version, PROG)},
              puts=[("link", "/usr/lib/likeos/lib/libx.so.1",
                     "lib/libx.so.1")])


def fresh(s):
    with_lib(s, "1.0")
    s.refresh()
    return "install", "net.likeos.ed"


def installed(s):
    fresh(s)
    s.yes("install", "ed")


def update(s):
    installed(s)
    with_lib(s, "2.0")
    s.refresh()
    return ("update",)


def second_update(s):
    """The version before the last one goes, a configuration was changed."""
    update(s)
    s.yes("update")
    s.write("/etc/ed/ed.conf", "mine\n")
    with_lib(s, "3.0")
    s.refresh()
    return "update", "net.likeos.ed"


def remove(s):
    second_update(s)
    s.yes("update")
    return "remove", "net.likeos.ed"


def keep(s):
    installed(s)
    return "keep", "net.likeos.ed"


def rollback(s):
    update(s)
    s.yes("update")
    return "rollback", "net.likeos.ed"


def reinstall(s):
    installed(s)
    os.unlink(s.path("/usr/bin/ed"))
    s.write("/Applications/net.likeos.ed/versions/1.0/bin/ed", "broken")
    return "reinstall", "net.likeos.ed"


def stranger(s):
    """Somebody's file in the version directory: file by file."""
    installed(s)
    s.put("/Applications/net.likeos.ed/versions/1.0/lib/deep/notes")
    return "remove", "net.likeos.ed"


def dropped(s):
    """The next version has no configuration file."""
    installed(s)
    app(s, "ed", "2.0", puts=[("link", "/usr/bin/ed", "bin/ed")])
    s.refresh()
    return "update", "net.likeos.ed"


def cleared(s):
    """Installed again where only directories are left of the last time."""
    stranger(s)
    s.yes("remove", "ed")
    os.unlink(s.path("/Applications/net.likeos.ed/versions/1.0/lib/deep/"
                     "notes"))
    return "install", "net.likeos.ed"


def tools(s):
    """Two package files, and caches kept by other programs."""
    p = s.make("lib.t", "1", {"a.xml": "<a/>", "b.xml": "<b/>"}, puts=[
        ("copy", "/usr/share/glib-2.0/schemas/a.xml", "a.xml"),
        ("copy", "/usr/share/mime/packages/b.xml", "b.xml")])
    q = s.make("u", "1", needs=["net.likeos.lib.t"])
    return "install", q, p


CASES = {f.__name__: f for f in (fresh, update, second_update, remove, keep,
                                 rollback, reinstall, stranger, dropped,
                                 cleared, tools)}
# What somebody does meanwhile: edit a file, or add one.
CONF = ("CRASH_EDIT", "/etc/ed/ed.conf")


def note(version):
    return ("CRASH_NOTE",
            "/Applications/net.likeos.ed/versions/%s/lib/notes" % version)


EDITS = {"update-conf": (update, CONF), "keep-conf": (keep, CONF),
         "dropped-conf": (dropped, CONF), "rollback-conf": (rollback, CONF),
         "second-conf": (second_update, CONF),
         "update-note": (update, note("1.0")),
         "second-note": (second_update, note("1.0")),
         "keep-note": (keep, note("1.0")),
         "remove-note": (remove, note("2.0")),
         "rollback-note": (rollback, note("2.0")),
         "reinstall-note": (reinstall, note("1.0"))}
# Applications and libraries on file systems of their own.  Needs a name
# space in which mounting is allowed.
MOUNTS = {"mounted_" + n: (f, "/Applications:/usr/lib/likeos") for n, f in
          CASES.items() if n in ("fresh", "second_update", "remove",
                                 "stranger")}


def can_mount():
    return all(subprocess.run(
        ["unshare"] + a + ["mount", "-t", "tmpfs", "none", WORK],
        stderr=subprocess.DEVNULL).returncode == 0
        for a in (["-rm"], ["-cm", "--keep-caps"]))


def main():
    mode, part, names = sys.argv[1], sys.argv[2], sys.argv[3:]
    n, parts = map(int, part.split("/"))
    edits = mode in ("edited", "late")
    names = names or (list(EDITS) if edits else list(CASES) + list(MOUNTS))
    bad = total = 0
    memory = can_mount()
    if any(x in MOUNTS for x in names) and not memory:
        print("NOT TESTED here: other file systems (no user name spaces)")
        names = [x for x in names if x not in MOUNTS]
    for k, name in enumerate(names):
        func, mounts = MOUNTS.get(name) or \
            (EDITS[name][0] if edits else CASES[name], None)
        s = System("crash-%s-%d-%s" % (mode, n, name))
        op = func(s)
        jump = parts
        env = dict(os.environ)
        if edits:
            env[EDITS[name][1][0]] = EDITS[name][1][1]
        if mode == "again" and not os.environ.get("LIKEPKG_TEST_ALL"):
            # Every N with every M is the square of the steps.
            jump = parts * 8
            env["CRASH_JUMP"] = "11"
        os.mkdir(s.top + "/box")
        cmd = [CRASH, mode, s.root, s.top + "/box/work",
               "%d/%d" % ((n + k * 5) % jump + 1, jump)] + list(op)
        if mounts:
            cmd = ["unshare", "-rm"] + cmd
            env["CRASH_MOUNT"] = mounts
        elif memory:            # as an ordinary user, but free to mount
            cmd = ["unshare", "-cm", "--keep-caps"] + cmd
        if memory:
            env["CRASH_MEMORY"] = s.top + "/box"
        p = subprocess.run(cmd, stdout=subprocess.PIPE,
                           stderr=subprocess.STDOUT, env=env)
        out = p.stdout.decode(errors="replace")
        if p.returncode or "Sanitizer" in out:
            bad += 1
            print("FAIL %s %s:\n%s" % (mode, name, out))
        else:
            total += int(re.search(r"(\d+) checks", out).group(1))
            shutil.rmtree(s.top, ignore_errors=True)
    print("%s %s: %d checks in %d situations" % (mode, part, total,
                                                 len(names) - bad))
    sys.exit(bad != 0)


main()

#!/usr/bin/env python3
"""
seeds.py DIR - good inputs for fuzz.c to spoil: DIR/<target>/<number>, and
DIR/root, a root that trusts the key they are signed with

Copyright (C) 2026 The LikeOS Project
"""

import glob
import json
import os
import sys

from mkpkg import KEY_SEED, PROG, Key, manifest, package, read_member

OUT = sys.argv[1]


def put(kind, n, data):
    os.makedirs("%s/%s" % (OUT, kind), exist_ok=True)
    with open("%s/%s/%d" % (OUT, kind, n), "wb") as f:
        f.write(data)


key = Key(KEY_SEED)
os.makedirs(OUT + "/root/etc/likeos/packages/keys")
with open(OUT + "/root/etc/likeos/packages/keys/test.pub", "w") as f:
    f.write(key.pub())
files = {"bin/a": ("program " * 50, PROG), "share/t": "text",
         "lib/l": ("->", "../share/t"), "share/a.desktop": "[Desktop Entry]\n"}
for n, m in enumerate((
        manifest("org.likeos.a", "1.0"),
        manifest("org.likeos.lib.b", "2.0-3", needs=[
            ("org.likeos.lib.c", ">=1 <2"), "org.likeos.gtk3"],
            gives=[("org.likeos.b", "2")], conflicts=["org.x.y"]),
        manifest("org.likeos.k", "1", category="Network", entrypoint="bin/a",
                 homepage="https://example.org/", icon="a",
                 desktop_entry="a.desktop", puts=[
                     ("link", "/usr/bin/a", "bin/a"),
                     ("copy", "/usr/share/applications/a.desktop",
                      "share/a.desktop"),
                     ("config", "/etc/a/b/c.conf", "share/t"),
                     ("shortcut", "a.desktop", "share/a.desktop"),
                     ("link", "/usr/share/icons/h/8x8/apps/a.png",
                      "share/t")]))):
    p = package(m, files, key)
    put("zip", n, p)
    put("pkg", n, p)
    put("manifest", n, read_member(p, b"manifest.json"))
    put("json", n, read_member(p, b"manifest.json"))
    put("sums", n, read_member(p, b"checksums"))
    put("sign", n, read_member(p, b"signature"))
put("json", 9, json.dumps({"a": [1, -2, None, True, {"b": "\u00fc\n"}]})
    .encode())
for n, t in enumerate((
        "PLAN op=install id=org.likeos.a id=org.likeos.b keep=1",
        "FILE path=/usr/bin/a%20b%3D", "OK plan=12 download=0 change=-1")):
    put("proto", n, t.encode())
for n, t in enumerate((
        "LIST what=installed,updates libraries=1 system=0", "HELLO 1",
        "SEARCH text=a%20b%3D what=available", "INFO id=org.likeos.a",
        "PLAN op=rollback id=org.likeos.a", "PLANFILE reinstall=1",
        "PLAN op=remove id=org.likeos.a id=org.likeos.b keep=1 force=1",
        "AUTH password=a%25b%C3%BC", "COMMIT plan=18446744073709551615",
        "PLAN op=autoremove", "CANCEL", "REFRESH", "STATUS")):
    put("request", n, t.encode())
for n, t in enumerate(("1.0~rc1-2\n>=1.0 <2", "3.24.52\n3.24.6-1",
                       "1.2+git4\n=1.2")):
    put("version", n, t.encode())
A = "/Applications/org.likeos.k"
D = "/var/lib/likepkg/transactions/000007"
for n, body in enumerate((
        ["txn operation=install time=1",
         "op kind=install id=org.likeos.k version=1 old= previous= dir=" + A +
         "/versions/1 explicit=1",
         "do act=mkdir path=%s stage= backup= old=0 tree=0 mode=493 expect=" % A,
         "do act=place path=/usr/bin/k stage=%s/staged/1 backup= old=0 tree=0"
         " mode=511 expect=" % D,
         "do act=place path=%s/versions/1 stage=%s/staged/0 backup= old=0 "
         "tree=1 mode=493 expect=" % (A, D),
         "row kind=add path=/usr/bin/k owner=org.likeos.k sum=ab "
         "type=symlink perm=511",
         "finish kind=applications name= source= sum="],
        ["txn operation=remove time=1",
         "op kind=remove id=org.likeos.k version=1 old=1 previous= dir=" + A +
         "/versions/1 explicit=1",
         "do act=remove path=/usr/bin/k stage= backup=%s/backups/0 old=1 "
         "tree=0 mode=0 expect=" % D,
         "do act=remove path=%s/versions/1 stage= backup=%s/backups/1 old=1 "
         "tree=1 mode=0 expect=" % (A, D),
         "do act=rmdir path=%s stage= backup= old=0 tree=0 mode=493 expect=" % A,
         "row kind=del path=/usr/bin/k owner= sum= type= perm=0",
         "row kind=untree path=%s/versions/1 owner= sum= type= perm=0" % A])):
    lines = ["likepkg-journal 1"] + body
    put("journal", n, ("\n".join(lines) + "\n").encode())

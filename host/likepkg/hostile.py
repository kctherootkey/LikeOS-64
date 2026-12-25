#!/usr/bin/env python3
"""
hostile.py - packages that must not be accepted

Every case is an otherwise good package with one thing wrong.  Installing it
has to fail with a message, and leave the system as it was.

Copyright (C) 2026 The LikeOS Project
"""

import base64
import json
import os
import zlib

from mkpkg import FILE, LINK, PROG, Entry, Key, archive
from testlib import KEY, STATE, Failure, main, need


def case(s, what, says="", **kw):
    kw.setdefault("files", {"bin/a": ("prog", PROG), "share/t": "text" * 50,
                            "lib/l": ("->", "../share/t")})
    p = s.make(kw.pop("id", "bad"), kw.pop("version", "1"), **kw)
    try:
        s.refuse("install", p, says=says)
    except Failure as e:
        raise Failure("%s: %s" % (what, e))
    os.unlink(p)


def last(e, **over):
    """Change the last entry's attributes."""
    for k, v in over.items():
        setattr(e[-1], k, v)
    return e


def t_control(s):
    """The package all others are made from is fine."""
    s.yes("install", s.make("good", files={
        "bin/a": ("prog", PROG), "share/t": "text" * 50,
        "share/\u00fcber": "name", "lib/l": ("->", "../share/t")}))


def t_names(s):
    for n in ("files/../../x", "files/a/../../x", "../x", "/etc/passwd",
              "files//x", "files/./x", "files/x/", "files/", "files",
              "files/..", "files/a\\b", "files/a\nb", "files/a\x7fb",
              "files/a\0b", b"files/\xff\xfe", b"files/\xc0\xaf",
              b"files/\xed\xa0\x80", "", "x", "FILES/x", "metadata/x",
              "metadata/../x", "files/" + "x" * 1100, "files/" + "y" * 256,
              "META-INF/x", "files/.lpkg/manifest.json", "files/.lpkg"):
        case(s, repr(n), edit=lambda e, n=n: e + [Entry(n, "x")])


def t_duplicates(s):
    case(s, "same name twice", edit=lambda e: e + [Entry("files/zz", "1"),
                                                   Entry("files/zz", "2")])
    case(s, "manifest twice", edit=lambda e: e + [Entry("manifest.json",
                                                        "{}")])
    case(s, "second signature", edit=lambda e: e + [Entry("signature", "x")])
    case(s, "a file that is a directory too",
         edit=lambda e: e + [Entry("files/zz", "1"), Entry("files/zz/y",
                                                           "2")])
    case(s, "the same with another name between",
         edit=lambda e: e + [Entry("files/zz", "1"), Entry("files/zz-", "2"),
                             Entry("files/zz/y", "2")])
    case(s, "a link used as a directory",
         edit=lambda e: e + [Entry("files/zz", "share", LINK, 0),
                             Entry("files/zz/y", "2")])


def t_links(s):
    for t in ("/etc/passwd", "../../x", "..", "../..", "a/../../../x", "",
              "x" * 1100, "a\0b", "\xff".encode("latin1"), "../files/../../x",
              "../../../../../../../../../../etc"):
        case(s, repr(t), edit=lambda e, t=t: e + [
            Entry("files/zz/link", t, LINK, 0)])
    # A chain: every link stays inside by itself, together they leave.
    case(s, "chain", files={
        "a/b/c/x": "x", "l1": ("->", "a/b/c"), "a/up": ("->", "../l1/../../.."),
        "a/b/c/out": ("->", "../../../../x")})
    case(s, "through a directory link", files={
        "d/e/f": "x", "s": ("->", "d/e"), "t": ("->", "s/../../../etc")})


def t_modes(s):
    for m in (0o104755, 0o102755, 0o101644, 0o100777, 0o100666, 0o100600,
              0o040755, 0o020644, 0o060644, 0o010644, 0o140755, 0, 0o120755):
        case(s, "%o" % m, edit=lambda e, m=m: e + [Entry("files/zz", "x", m)])
    case(s, "made on another system",
         edit=lambda e: last(e, madeby=0 << 8 | 20))
    case(s, "made by another version", edit=lambda e: last(
        e, madeby=3 << 8 | 63))
    case(s, "internal attributes", edit=lambda e: last(e, inner=1))


def t_numbers(s):
    case(s, "CRC, both", edit=lambda e: last(
        e, local={"crc": 1}, central={"crc": 1}))
    for f, v in (("crc", 5), ("usize", 3), ("csize", 3), ("method", 0),
                 ("flags", 8), ("time", 9), ("need", 45), ("date", 9)):
        case(s, "only the local " + f, edit=lambda e: last(e, local={f: v}))
        case(s, "only the central " + f,
             edit=lambda e: last(e, central={f: v}))
    for f, v in (("flags", 1), ("flags", 8), ("method", 12), ("method", 99)):
        case(s, "%s %d" % (f, v), edit=lambda e: last(
            e, local={f: v}, central={f: v}))
    big = b"x" * 1000
    for u in (999, 1001, 0, 0xffffffff):
        case(s, "unpacked size %d" % u, edit=lambda e: last(
            e + [Entry("files/zz", big)], local={"usize": u},
            central={"usize": u}))
    case(s, "unpacked size, signed too", edit=lambda e: last(
        e + [Entry("files/zz", big)], local={"usize": 999},
        central={"usize": 999}, listed_size=999))
    case(s, "a bomb", edit=lambda e: last(
        e + [Entry("files/zz", b"\0" * 5000000)], local={"usize": 10},
        central={"usize": 10}, listed_size=10))
    z = zlib.compressobj(6, zlib.DEFLATED, -15)
    packed = z.compress(big) + z.flush()
    case(s, "bytes after the packed data", edit=lambda e: last(
        e + [Entry("files/zz", big)], packed=packed + b"more"))
    case(s, "packed data cut off", edit=lambda e: last(
        e + [Entry("files/zz", big)], packed=packed[:-3]))
    case(s, "packed data is none", edit=lambda e: last(
        e + [Entry("files/zz", big)], packed=b"\xff" * 20))
    case(s, "extra field", edit=lambda e: last(e, extra=b"\1\0\0\0"))
    case(s, "entry points at another", edit=lambda e: last(e, offset=0))
    case(s, "entry points nowhere",
         edit=lambda e: last(e, offset=0xfffffff0))


def t_container(s):
    case(s, "comment", zipargs={"comment": b"hello"})
    case(s, "bytes after", zipargs={"after": b"x"})
    case(s, "a second archive after", zipargs={"after": archive([])})
    case(s, "bytes before", zipargs={"before": b"#!/bin/sh\n"})
    case(s, "a gap", edit=lambda e: last(e, gap=b"PK"))
    for f, v in (("disk", 1), ("cdisk", 1), ("here", 1), ("total", 1),
                 ("total", 0xffff), ("size", 5), ("offset", 5),
                 ("size", 0xffffffff), ("offset", 0xffffffff), ("clen", 1)):
        case(s, "end record: %s" % f, zipargs={"end": {f: v}})
    case(s, "out of order", edit=lambda e: e[:1] + e[:0:-1])
    case(s, "manifest not first", edit=lambda e: e[1:] + e[:1])
    p = s.make("bad")
    with open(p, "rb") as f:
        good = f.read()
    for n in (0, 1, 21, 22, 100, len(good) - 1, len(good) // 2):
        with open(p, "wb") as f:
            f.write(good[:n])
        s.refuse("install", p)
    for data in (b"PK\5\6" + b"\0" * 18, b"\0" * 5000, b"PK\3\4" * 100):
        with open(p, "wb") as f:
            f.write(data)
        s.refuse("install", p)
    s.refuse("install", s.top)        # a directory
    s.refuse("install", "/dev/null")
    s.refuse("install", s.top + "/none.lpkg", says="none.lpkg")


def t_signed_list(s):
    def change(old, new):
        return lambda c: c.replace(old, new, 1)
    case(s, "digest", says="", edit=lambda e: last(e, digest="0" * 64))
    case(s, "mode", edit=lambda e: last(e, listed_mode=0o100755))
    case(s, "size", edit=lambda e: last(e, listed_size=1))
    case(s, "entry not listed", edit=lambda e: last(e, listed=False))
    line = b"0" * 64 + b" 100644 1 files/zzz\n"
    case(s, "listed and missing", sums=lambda c: c + line)
    case(s, "a line twice", sums=lambda c: c + c[c.rindex(b"\n", 0, -1) + 1:])
    case(s, "order", sums=lambda c: b"".join(
        reversed(c.splitlines(keepends=True))))
    case(s, "no last newline", sums=lambda c: c[:-1])
    case(s, "empty line", sums=lambda c: c + b"\n")
    case(s, "carriage returns", sums=lambda c: c.replace(b"\n", b"\r\n"))
    case(s, "NUL", sums=lambda c: c + b"\0")
    case(s, "empty", sums=lambda c: b"")
    case(s, "capital digits", sums=lambda c: c[:64].upper() + c[64:])
    case(s, "number with a sign", sums=change(b" 100644 ", b" 100644 +"))
    case(s, "number with a zero", sums=change(b" 100644 ", b" 100644 0"))


def t_signature(s):
    other = Key("somebody else")
    case(s, "unknown key", key=other, says="key")
    case(s, "known name, other key", sig=lambda t: other.sign(
        b"LIKEOS-PACKAGE-1\n", b"x").replace(other.id.encode(),
                                             KEY.id.encode()))

    def flip(t):
        i = t.index(b"sig ") + 10
        return t[:i] + (b"A" if t[i:i + 1] != b"A" else b"B") + t[i + 1:]
    case(s, "one bit", sig=flip)
    case(s, "empty", sig=lambda t: b"")
    case(s, "text after", sig=lambda t: t + b"x\n")
    case(s, "no newline", sig=lambda t: t[:-1])
    case(s, "two signatures", sig=lambda t: t + t)
    case(s, "short", sig=lambda t: t[:-9] + b"\n")
    case(s, "other version", sig=lambda t: t.replace(b"signature 1",
                                                     b"signature 2"))
    case(s, "for an index", sums=None, sig=lambda t: KEY.sign(
        b"LIKEOS-INDEX-1\n", b""))
    # The unused bits of the last digit
    raw = base64.b64encode(b"\0" * 64)
    case(s, "base64 spelling", sig=lambda t: t.replace(b"==\n", b"=\n"))
    # The key file must say what it is.
    s.foreign.add("/etc/likeos/packages/keys/bad.pub")
    s.write("/etc/likeos/packages/keys/bad.pub",
            other.pub().replace(other.id, KEY.id))
    s.run("--yes", "install", s.make("a"), rc=None)
    s.write("/etc/likeos/packages/keys/bad.pub", "garbage")
    s.run("--yes", "install", s.make("a", "2"), rc=None)
    case(s, "still unknown", key=other)


def t_manifest(s):
    base = {"description": "x"}
    good = json.loads(json.dumps(dict(
        format=1, id="net.likeos.bad", name="Bad", version="1",
        architecture="x86_64", type="application", publisher="T",
        summary="s", description="d", license="MIT", built=1,
        installed_size=208 - 0, dependencies=[], install=[])))
    size = len("prog") + 200 + len("../share/t")
    good["installed_size"] = size
    s.yes("install", s.make("bad", text=json.dumps(good).encode(), files={
        "bin/a": ("prog", PROG), "share/t": "text" * 50,
        "lib/l": ("->", "../share/t")}))
    s.yes("remove", "bad")

    def m(**kw):
        d = dict(good)
        for k, v in kw.items():
            if v is None:
                d.pop(k)
            else:
                d[k] = v
        return json.dumps(d).encode()
    for k in good:
        case(s, "without " + k, text=m(**{k: None}))
        case(s, k + " is a list", text=m(**{k: [1]}) if k not in (
            "dependencies", "install") else m(**{k: "x"}))
    case(s, "unknown member", text=m(surprise=1), says="surprise")
    case(s, "scripts", text=m(postinst="rm -rf /"), says="postinst")
    for k, v in (("format", 2), ("format", "1"), ("id", "bad"),
                 ("id", "org..bad"), ("id", "../bad"), ("id", "org.Bad"),
                 ("id", "org.bad."), ("id", "net.likeos/x"),
                 ("id", "org." + "a" * 100), ("version", ""),
                 ("version", "a1"), ("version", "1/2"), ("version", "1 "),
                 ("version", ".."), ("version", "1-"), ("version", "1-a"),
                 ("version", "1" * 65), ("architecture", "arm"),
                 ("type", "system"), ("built", -1), ("built", 1.5),
                 ("installed_size", size + 1), ("installed_size", -1),
                 ("name", ""), ("name", "a\nb"), ("summary", "a\nb"),
                 ("name", "x" * 5000), ("category", "Games"),
                 ("entrypoint", "../x"), ("entrypoint", "/bin/sh"),
                 ("entrypoint", "bin/none"), ("desktop_entry", "a/b.desktop"),
                 ("icon", "../x"), ("homepage", "javascript:alert(1)"),
                 ("conflicts", "x"), ("conflicts", ["x"]),
                 ("dependencies", [{"name": "org.a"}]),
                 ("dependencies", [{"name": "a", "version": ""}]),
                 ("dependencies", [{"name": "org.a", "version": "1"}]),
                 ("dependencies", [{"name": "org.a", "version": ">=1 >=2"}]),
                 ("dependencies", [{"name": "org.a", "version": "", "x": 1}]),
                 ("dependencies", [{"name": "org.a", "version": ""}] * 2),
                 ("provides", [{"name": "org.a", "version": ">=1"}]),
                 ("provides", [{"name": "org.a"}])):
        case(s, "%s = %r" % (k, v), text=m(**{k: v}))
    t = m()
    for what, x in (("comment", b"// x\n" + t), ("BOM", b"\xef\xbb\xbf" + t),
                    ("two documents", t + t), ("trailing comma",
                     t[:-1] + b",}"), ("name twice",
                     t[:-1] + b', "name": "Other"}'), ("cut", t[:-5]),
                    ("empty", b""), ("a list", b"[]"),
                    ("bad UTF-8", t.replace(b'"Bad"', b'"\xff"')),
                    ("lone surrogate", t.replace(b'"Bad"', b'"\\ud800"')),
                    ("NUL", t.replace(b'"Bad"', b'"a\\u0000b"')),
                    ("raw control byte", t.replace(b'"Bad"', b'"a\tb"')),
                    ("huge number", t.replace(b'"built": 1,',
                                              b'"built": 9' + b"9" * 30 +
                                              b",")),
                    ("leading zero", t.replace(b'"built": 1,',
                                               b'"built": 01,')),
                    ("deep", t[:-1] + b', "provides": ' + b"[" * 5000 +
                     b"]" * 5000 + b"}"),
                    ("too long", t + b" " * (1 << 20))):
        case(s, what, text=x)


def t_install_list(s):
    f = {"bin/a": ("prog", PROG), "share/t": "text", "share/so": ("x", PROG),
         "lib/l": ("->", "../share/t")}
    s.yes("install", s.make("lib.ok", files=f, puts=[
        ("link", "/usr/lib/likeos/lib/libok.so.1", "share/so")]))
    s.yes("remove", "lib.ok")
    bad = [
        ("link", "/usr/bin/sub/x", "bin/a"), ("link", "/usr/bin/", "bin/a"),
        ("link", "/usr/bin", "bin/a"), ("link", "/bin/x", "bin/a"),
        ("link", "/usr/bin/../../etc/x", "bin/a"),
        ("link", "/usr/bin/..", "bin/a"), ("link", "/usr/bin/.", "bin/a"),
        ("link", "usr/bin/x", "bin/a"), ("link", "//usr/bin/x", "bin/a"),
        ("link", "/usr/bin//x", "bin/a"), ("link", "/usr/bin/a\nb", "bin/a"),
        ("link", "/etc/x", "bin/a"), ("link", "/lib/libc.so", "share/so"),
        ("link", "/usr/lib/likeos/lib/libz.so.1", "share/so"),
        ("link", "/usr/lib/likeos/x", "bin/a"),
        ("link", "/usr/lib/likeos", "bin/a"),
        ("link", "/usr/share/applications", "share"),
        ("link", "/usr/share/icons", "share"),
        ("link", "/usr/share/likeos", "share"),
        ("link", "/usr/share/x/y", "share"),
        ("link", "/usr/share/icons/hicolor/index.theme", "share/t"),
        ("link", "/var/lib/likepkg/x", "bin/a"),
        ("link", "/Applications/net.likeos.other/x", "bin/a"),
        ("copy", "/usr/bin/x", "bin/a"),
        ("copy", "/usr/share/applications/x.txt", "share/t"),
        ("copy", "/usr/share/applications/a/x.desktop", "share/t"),
        ("copy", "/usr/share/glib-2.0/schemas/gschemas.compiled", "share/t"),
        ("copy", "/usr/share/dbus-1/system-services/x.service", "share/t"),
        ("copy", "/usr/share/man/man1/x.1", "lib/l"),   # a link's copy
        ("copy", "/usr/share/man/man1/x.1", "share"),
        ("copy", "/usr/share/man/man9/x.1", "share/t"),
        ("copy", "/root/.profile", "share/t"),
        ("config", "/etc/passwd", "share/t"), ("config", "/etc/x", "share/t"),
        ("config", "/etc/pam.d/x", "share/t"),
        ("config", "/etc/likeos/packages/keys/x.pub", "share/t"),
        ("config", "/etc/ssl/x", "share/t"),
        ("config", "/etc/X11/x", "share/t"),
        ("config", "/etc/lightdm/x", "share/t"),
        ("config", "/etc/dbus-1/x", "share/t"),
        ("config", "/etc/x/../passwd", "share/t"),
        ("config", "/usr/share/x/y", "share/t"),
        ("shortcut", "x.txt", "share/t"), ("shortcut", "a/x.desktop",
                                           "share/t"),
        ("shortcut", "../x.desktop", "share/t"),
        ("shortcut", "/etc/x.desktop", "share/t"),
        ("shortcut", ".desktop", "share/t"),
        ("script", "/usr/bin/x", "bin/a"),
        ("link", "/usr/bin/x", "bin/none"), ("link", "/usr/bin/x", "../x"),
        ("link", "/usr/bin/x", "/bin/sh"), ("link", "/usr/bin/x", ""),
        ("link", "/usr/bin/x", "bin/../bin/a"),
        ("link", "/usr/bin/x", ".lpkg/manifest.json"),
    ]
    for b in bad:
        case(s, repr(b), files=f, puts=[b])
    case(s, "the same path twice", files=f, puts=[
        ("link", "/usr/bin/x", "bin/a"), ("link", "/usr/bin/x", "share/so")])


if __name__ == "__main__":
    main(globals())

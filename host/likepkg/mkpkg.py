#!/usr/bin/env python3
"""
mkpkg.py - makes packages and repositories for the tests of the engine

Independent of the real package builder on purpose, and able to lie: every
field of the archive can be set to something else, see Entry and package().
Keys are made from a word and are worth nothing.

As a command:  mkpkg.py OUT.lpkg KEYDIR ID VERSION [NEEDED-ID...]

Copyright (C) 2026 The LikeOS Project
"""

import base64
import hashlib
import json
import os
import struct
import sys
import zlib

from cryptography.hazmat.primitives import serialization
from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey

FILE, PROG, LINK = 0o100644, 0o100755, 0o120777


KEY_SEED = "test"


class Key:
    def __init__(self, word=KEY_SEED):
        self.k = Ed25519PrivateKey.from_private_bytes(
            hashlib.sha256(word.encode()).digest())
        self.raw = self.k.public_key().public_bytes(
            serialization.Encoding.Raw, serialization.PublicFormat.Raw)
        self.id = hashlib.sha256(self.raw).hexdigest()[:16]
        self.name = word

    def pub(self):
        return "likeos-key 1\nname %s\nid %s\nkey %s\n" % (
            self.name, self.id, base64.b64encode(self.raw).decode())

    def sign(self, prefix, data):
        sig = self.k.sign(prefix + data)
        return ("likeos-signature 1\nkey %s\nsig %s\n" % (
            self.id, base64.b64encode(sig).decode())).encode()


class Entry:
    """One archive member.  local and central override header fields, by
    the names of FIELDS; packed replaces the stored bytes."""
    FIELDS = ("need", "flags", "method", "time", "date", "crc", "csize",
              "usize", "nlen", "xlen")

    def __init__(self, name, data=b"", mode=FILE, method=None):
        self.name = name.encode() if isinstance(name, str) else name
        self.data = data.encode() if isinstance(data, str) else data
        self.mode = mode
        self.method = (8 if len(self.data) > 64 else 0) \
            if method is None else method
        self.local, self.central = {}, {}
        self.extra = b""
        self.gap = b""          # junk before the record
        self.packed = None
        self.madeby = 3 << 8 | 20
        self.inner = 0          # the "internal" attributes
        self.offset = None      # what the directory claims
        self.digest = None      # what the signed list claims
        self.listed_mode = None
        self.listed_size = None
        self.listed = True

    def bytes(self):
        if self.packed is not None:
            return self.packed
        if self.method != 8:
            return self.data
        z = zlib.compressobj(6, zlib.DEFLATED, -15)
        return z.compress(self.data) + z.flush()

    def head(self, over):
        try:
            self.name.decode("ascii")
            flags = 0
        except UnicodeDecodeError:
            flags = 0x800
        f = dict(need=20, flags=flags, method=self.method, time=0,
                 date=0x21, crc=zlib.crc32(self.data),
                 csize=len(self.bytes()), usize=len(self.data),
                 nlen=len(self.name), xlen=len(self.extra))
        f.update(over)
        return struct.pack("<HHHHHIIIHH", *(f[k] for k in self.FIELDS))


def archive(entries, comment=b"", before=b"", after=b"", end=None):
    """The ZIP file; end: overrides for the last record, by name."""
    out, cen = [before], []
    pos = len(before)
    for e in entries:
        body = e.gap + b"PK\3\4" + e.head(e.local) + e.name + e.extra + \
            e.bytes()
        at = pos + len(e.gap) if e.offset is None else e.offset
        cen.append(b"PK\1\2" + struct.pack("<H", e.madeby) +
                   e.head(e.central) +
                   struct.pack("<HHHII", 0, 0, e.inner, e.mode << 16, at) +
                   e.name + e.extra)
        out.append(body)
        pos += len(body)
    c = b"".join(cen)
    f = dict(disk=0, cdisk=0, here=len(entries), total=len(entries),
             size=len(c), offset=pos, clen=len(comment))
    f.update(end or {})
    out += [c, b"PK\5\6", struct.pack("<HHHHIIH", *f.values()), comment,
            after]
    return b"".join(out)


def manifest(ident, version="1.0", **kw):
    m = {
        "format": 1, "id": ident,
        "name": kw.pop("name", ident.split(".")[-1].capitalize()),
        "version": version, "architecture": "x86_64",
        "type": "library" if ".lib." in ident else "application",
        "publisher": "Test", "summary": "The package " + ident,
        "description": "For tests.", "license": "MIT", "built": 1700000000,
        "installed_size": None, "dependencies": [], "install": [],
    }
    deps = kw.pop("needs", [])
    m["dependencies"] = [
        {"name": d, "version": ""} if isinstance(d, str)
        else {"name": d[0], "version": d[1]} for d in deps]
    prov = kw.pop("gives", [])
    if prov:
        m["provides"] = [{"name": n, "version": v} for n, v in prov]
    m["install"] = [dict(kind=k, path=p, source=s)
                    for k, p, s in kw.pop("puts", [])]
    m.update(kw)
    return {k: v for k, v in m.items() if v is not None or
            k == "installed_size"}


def tree(files):
    """{path: bytes | str | (bytes, mode) | ("->", target)} as entries"""
    out = []
    for name, v in sorted(files.items(), key=lambda i: i[0].encode()):
        if isinstance(v, tuple) and v[0] == "->":
            out.append(Entry("files/" + name, v[1], LINK, 0))
        elif isinstance(v, tuple):
            out.append(Entry("files/" + name, v[0], v[1]))
        else:
            out.append(Entry("files/" + name, v))
    return out


def package(m, files, key, meta=None, edit=None, sums=None, sig=None,
            text=None, **zipargs):
    """A package.  edit(entries) changes the list before it is signed,
    sums(bytes) the signed list, sig(bytes) the signature, text the
    manifest's bytes."""
    order = ["icon.png", "icon-cde.png", "screenshot.png", "LICENSE"]
    meta = meta or {"LICENSE": "Free.\n"}
    body = [Entry("metadata/" + k, meta[k]) for k in
            sorted(meta, key=lambda k: order.index(k) if k in order else 9)]
    body += tree(files)
    m = dict(m)
    if m.get("installed_size") is None:
        m["installed_size"] = sum(len(e.data) for e in body
                                  if e.name.startswith(b"files/"))
    if text is None:
        text = json.dumps(m, indent=2).encode()
    entries = [Entry("manifest.json", text)] + body
    if edit:
        entries = edit(entries) or entries
    lines = []
    for e in sorted(entries, key=lambda e: e.name):
        if not e.listed:
            continue
        lines.append(b"%s %06o %d %s\n" % (
            (e.digest or hashlib.sha256(e.data).hexdigest()).encode(),
            e.mode if e.listed_mode is None else e.listed_mode,
            len(e.data) if e.listed_size is None else e.listed_size,
            e.name))
    c = b"".join(lines)
    if sums:
        c = sums(c)
    s = key.sign(b"LIKEOS-PACKAGE-1\n", c)
    if sig:
        s = sig(s)
    entries[1:1] = [Entry("checksums", c), Entry("signature", s)]
    return archive(entries, **zipargs)


def repository(path, packages, key, serial=1, icons=(), change=None):
    """packages: {file name: (manifest, bytes)}"""
    os.makedirs(path + "/icons", exist_ok=True)
    os.makedirs(path + "/screenshots", exist_ok=True)
    out = []
    for name, (m, data) in sorted(packages.items()):
        with open(path + "/" + name, "wb") as f:
            f.write(data)
        inside = json.loads(read_member(data, b"manifest.json"))
        inside.pop("install")
        p = {"file": name, "size": len(data),
             "sha256": hashlib.sha256(data).hexdigest(), "manifest": inside}
        if m["id"] in icons:
            for d, suffix, field in (("icons", "", "icon_sha256"),
                                     ("icons", "-cde", "icon_cde_sha256"),
                                     ("screenshots", "",
                                      "screenshot_sha256")):
                pic = b"\x89PNG\r\n\x1a\n" + (m["id"] + d + suffix).encode()
                with open("%s/%s/%s%s.png" % (path, d, m["id"], suffix),
                          "wb") as f:
                    f.write(pic)
                p[field] = hashlib.sha256(pic).hexdigest()
        out.append(p)
    index = {"format": 1, "serial": serial, "packages": out}
    if change:
        change(index)
    text = json.dumps(index).encode()
    with open(path + "/index.json", "wb") as f:
        f.write(text)
    with open(path + "/index.json.sig", "wb") as f:
        f.write(key.sign(b"LIKEOS-INDEX-1\n", text))


def read_member(data, name):
    """The contents of a member of an honest archive."""
    pos = 0
    while data[pos:pos + 4] == b"PK\3\4":
        f = struct.unpack("<HHHHHIIIHH", data[pos + 4:pos + 30])
        n = data[pos + 30:pos + 30 + f[8]]
        body = data[pos + 30 + f[8] + f[9]:][:f[6]]
        if n == name:
            return zlib.decompress(body, -15) if f[2] == 8 else body
        pos += 30 + f[8] + f[9] + f[6]
    raise KeyError(name)


if __name__ == "__main__":
    if len(sys.argv) < 5:
        sys.exit(__doc__)
    k = Key()
    os.makedirs(sys.argv[2], exist_ok=True)
    with open(sys.argv[2] + "/test.pub", "w") as f:
        f.write(k.pub())
    with open(sys.argv[1], "wb") as f:
        f.write(package(manifest(sys.argv[3], sys.argv[4],
                                 needs=sys.argv[5:]),
                        {"share/hello": "hello\n"}, k))

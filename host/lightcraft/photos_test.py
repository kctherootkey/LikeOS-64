#!/usr/bin/env python3
"""Photos taken into a library, developed, kept and exported by LightCraft.

photos_test.py LIGHTCRAFT-CLI

The photos are made here, not by LightCraft: a PNG, and a raw file as a camera
writes it (DNG, one colour in a pixel).  What LightCraft exports is read here
too, so a mistake it makes both when writing and when reading does not go
unseen.

Copyright (C) 2026 The LikeOS Project
"""

import hashlib
import json
import os
import random
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
import zlib

CLI = os.path.abspath(sys.argv.pop(1)) if len(sys.argv) > 1 else None
W, H = 320, 200
# Left half, right half.
COLOURS = ((200, 60, 40), (40, 90, 190))


def png(w, h, colour):
    def part(kind, body):
        return (struct.pack(">I", len(body)) + kind + body
                + struct.pack(">I", zlib.crc32(kind + body)))
    rows = b"".join(b"\0" + b"".join(bytes(colour(x, y)) for x in range(w))
                    for y in range(h))
    return (b"\x89PNG\r\n\x1a\n"
            + part(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0))
            + part(b"IDAT", zlib.compress(rows)) + part(b"IEND", b""))


def halves(x, _y):
    return COLOURS[x >= W // 2]


def dng(w, h, colour):
    """A raw file: 16 bits, red-green over green-blue, not compressed."""
    data = b"".join(struct.pack(
        "<H", round((colour(x, y)[(x & 1) + (y & 1)] / 255) ** 2.2 * 16383))
        for y in range(h) for x in range(w))
    text = b"LikeOS Test\0"
    matrix = (3.2405, -1.5371, -0.4985, -0.9693, 1.8760, 0.0416, 0.0556,
              -0.2040, 1.0572)
    tags = [
        (254, 4, (0,)), (256, 4, (w,)), (257, 4, (h,)), (258, 3, (16,)),
        (259, 3, (1,)), (262, 3, (32803,)), (271, 2, text), (272, 2, text),
        (273, 4, None), (274, 3, (1,)), (277, 3, (1,)), (278, 4, (h,)),
        (279, 4, (len(data),)), (284, 3, (1,)), (33421, 3, (2, 2)),
        (33422, 1, bytes((0, 1, 1, 2))), (50706, 1, bytes((1, 4, 0, 0))),
        (50708, 2, text), (50714, 3, (0,)), (50717, 3, (16383,)),
        (50721, 10, matrix), (50728, 5, (1, 1, 1)), (50778, 3, (21,))]
    at = 8 + 2 + 12 * len(tags) + 4
    size = {}
    for tag, kind, value in tags:
        n = 1 if value is None else len(value)
        size[tag] = n * {1: 1, 2: 1, 3: 2, 4: 4, 5: 8, 10: 8}[kind]
    start = at + sum(s + (s & 1) for s in size.values() if s > 4)
    entries = extra = b""
    for tag, kind, value in tags:
        value = (start,) if value is None else value
        if kind in (1, 2):
            body = bytes(value)
        elif kind in (5, 10):
            body = b"".join(struct.pack("<iI", round(v * 10000), 10000)
                            for v in value)
        else:
            body = struct.pack(f"<{len(value)}{'HI'[kind == 4]}", *value)
        if len(body) > 4:
            place = struct.pack("<I", at + len(extra))
            extra += body + b"\0" * (len(body) & 1)
        else:
            place = body.ljust(4, b"\0")
        entries += struct.pack("<HHI", tag, kind, len(value)) + place
    return (struct.pack("<2sHI", b"II", 42, 8) + struct.pack("<H", len(tags))
            + entries + b"\0" * 4 + extra + data)


def pixels(data):
    """Width, height and a function for the (r, g, b) at a place of a PNG."""
    at, body = 8, b""
    while at < len(data):
        n, kind = struct.unpack(">I4s", data[at:at + 8])
        if kind == b"IHDR":
            w, h, depth, colour = struct.unpack(">IIBB",
                                                data[at + 8:at + 18])
            assert depth == 8 and colour in (2, 6), (depth, colour)
        elif kind == b"IDAT":
            body += data[at + 8:at + 8 + n]
        at += 12 + n
    body, step = zlib.decompress(body), 3 if colour == 2 else 4
    rows, last, at = [], bytearray(w * step), 0
    for _ in range(h):
        kind, row = body[at], bytearray(body[at + 1:at + 1 + w * step])
        at += 1 + w * step
        for i in range(len(row)):
            a = row[i - step] if i >= step else 0
            b = last[i]
            c = last[i - step] if i >= step else 0
            e = a + b - c
            row[i] = (row[i] + (0, a, b, (a + b) // 2, min(
                (a, b, c), key=lambda v: abs(e - v)))[kind]) & 255
        rows.append(row)
        last = row
    return w, h, lambda x, y: tuple(rows[y][x * step:x * step + 3])


class Photos(unittest.TestCase):
    def setUp(self):
        self.dir = tempfile.mkdtemp(prefix="light-")
        self.addCleanup(shutil.rmtree, self.dir)

    def path(self, name, data=None):
        path = os.path.join(self.dir, name)
        if data is not None:
            with open(path, "wb") as f:
                f.write(data)
        return path

    def read(self, path):
        with open(path, "rb") as f:
            return f.read()

    def cli(self, *args, fails=False):
        env = dict(os.environ, HOME=self.dir, XDG_CONFIG_HOME=self.dir,
                   XDG_CACHE_HOME=self.dir, XDG_DATA_HOME=self.dir)
        r = subprocess.run([CLI, *map(str, args)], capture_output=True,
                           timeout=300, env=env)
        said = (r.stdout + r.stderr)[-2000:]
        self.assertIn(r.returncode, range(1, 128) if fails else (0,), said)
        self.assertNotIn(b"panicked", said)
        return r.stdout.decode("utf-8", "replace")

    def run_all(self, *args):
        """The result of every command, by its name."""
        said = [json.loads(line) for line in
                self.cli("run", *args).splitlines() if line.startswith("{")]
        self.assertTrue(said)
        return {s["command"]: s["result"] for s in said}

    def render(self, file, *args):
        out = self.path("out.png")
        self.cli("render", file, "-o", out, *args)
        return pixels(self.read(out))

    def near(self, have, want, by=4):
        self.assertTrue(all(abs(a - b) <= by for a, b in zip(have, want)),
                        (have, want))

    def test_a_picture_comes_out_as_it_was(self):
        w, h, at = self.render(self.path("a.png", png(W, H, halves)))
        self.assertEqual((w, h), (W, H))
        self.near(at(40, 100), COLOURS[0])
        self.near(at(280, 100), COLOURS[1])

    def test_a_raw_file(self):
        w, h, at = self.render(self.path("a.dng", dng(W, H, halves)))
        self.assertEqual((w, h), (W, H))
        left, right = at(40, 100), at(280, 100)
        self.assertGreater(left[0], left[2] + 60, left)
        self.assertGreater(right[2], right[0] + 60, right)

    def test_developing(self):
        for name, data in (("a.png", png(W, H, halves)),
                           ("a.dng", dng(W, H, halves))):
            with self.subTest(name):
                photo = self.path(name, data)
                usual = sum(self.render(photo)[2](40, 100))
                light = sum(self.render(photo, "--set",
                                        "light.exposure=1")[2](40, 100))
                dark = sum(self.render(photo, "--set",
                                       "light.exposure=-1")[2](40, 100))
                self.assertGreater(light, usual + 40)
                self.assertLess(dark, usual - 40)
                self.assertEqual(self.read(photo), data)

    def test_a_library_is_kept(self):
        photo = self.path("Grüße Ω.png", png(W, H, halves))
        before = hashlib.sha256(self.read(photo)).digest()
        library = self.path("Bibliothek Ü")
        self.run_all("--library", library, "--import", photo,
                     "develop.set", "control=light.exposure", "value=1",
                     "photo.rate", "rating=4")
        out = self.path("b.png")
        said = self.run_all("--library", library, "library.info",
                            "library.select", "ids=[1]", "photo.inspect",
                            "app.export", f"path={out}")
        self.assertIn("Grüße Ω.png", json.dumps(said, ensure_ascii=False))
        self.assertRegex(json.dumps(said["photo.inspect"]), r'"rating": ?4\b')
        self.assertGreater(sum(pixels(self.read(out))[2](40, 100)),
                           sum(COLOURS[0]) + 40)
        self.assertEqual(hashlib.sha256(self.read(photo)).digest(), before)

    def test_exported_as(self):
        photo = self.path("a.png", png(W, H, halves))
        for kind, start in (("jpg", b"\xff\xd8\xff"), ("tif", b"II*\0"),
                            ("webp", b"RIFF"), ("png", b"\x89PNG"),
                            ("jxl", None), ("psd", b"8BPS")):
            with self.subTest(kind):
                out = self.path(f"b.{kind}")
                self.cli("render", photo, "-o", out, "--size", 160)
                if start:
                    self.assertTrue(self.read(out).startswith(start))
                w, h, at = self.render(out)
                self.assertEqual((w, h), (160, 100))
                self.near(at(20, 50), COLOURS[0], 12)
        # A raw file stays one; from a picture there is none to be had.
        raw = self.path("a.dng", dng(W, H, halves))
        out = self.path("b.dng")
        self.cli("render", photo, "-o", out, fails=True)
        self.cli("render", raw, "-o", out)
        self.near(self.render(out)[2](40, 100), self.render(raw)[2](40, 100))

    def test_damaged_files(self):
        whole = dng(64, 64, halves), png(64, 64, halves)
        out = self.path("out.jpg")
        self.cli("render", self.path("none.dng"), "-o", out, fails=True)
        self.cli("render", self.path("e.dng", b""), "-o", out, fails=True)
        self.cli("render", self.path("t.png", b"no photo"), "-o", out,
                 fails=True)
        dice = random.Random(1)
        for i in range(24):
            bad = bytearray(whole[i % 2])
            if i % 4 > 1:
                del bad[dice.randrange(len(bad)):]
            for _ in range(8):
                if bad:
                    # Mostly in the head, which says what the rest is.
                    bad[dice.randrange(min(len(bad), 400))] = \
                        dice.randrange(256)
            name = self.path(("d.dng", "d.png")[i % 2], bytes(bad))
            r = subprocess.run([CLI, "render", name, "-o", out],
                               capture_output=True, timeout=60)
            self.assertIn(r.returncode, (0, 1), r.stderr[-500:])
            self.assertNotIn(b"panicked", r.stderr)


if __name__ == "__main__":
    if not CLI:
        sys.exit(__doc__)
    unittest.main()

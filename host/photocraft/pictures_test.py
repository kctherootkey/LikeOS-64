#!/usr/bin/env python3
"""Pictures opened, changed and saved by PhotoCraft.

pictures_test.py PHOTOCRAFT-CLI

The pictures are made here, not by PhotoCraft: a PNG, and a Photoshop document
with two layers.  What PhotoCraft saves is read here too, so a mistake it makes
both when writing and when reading does not go unseen.

Copyright (C) 2026 The LikeOS Project
"""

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


def psd(w, h, below, above):
    """A Photoshop document, 8 bits, not compressed: a layer all over the
    picture and one on its left half."""
    def text(name):
        raw = name.encode("ascii")
        raw = bytes((len(raw),)) + raw
        return raw + b"\0" * (-len(raw) % 4)

    records = planes = b""
    for name, right, colour in (("Below", w, below), ("Above", w // 2, above)):
        size = right * h
        channels = b"".join(struct.pack(">hI", c, 2 + size)
                            for c in (-1, 0, 1, 2))
        more = struct.pack(">II", 0, 0) + text(name)
        records += (struct.pack(">4iH", 0, 0, h, right, 4) + channels
                    + b"8BIMnorm" + bytes((255, 0, 0, 0))
                    + struct.pack(">I", len(more)) + more)
        for value in (255, *colour):
            planes += b"\0\0" + bytes((value,)) * size
    layers = struct.pack(">h", 2) + records + planes
    layers += b"\0" * (len(layers) & 1)
    layers = struct.pack(">I", len(layers)) + layers + struct.pack(">I", 0)
    merged = b"".join((bytes((above[c],)) * (w // 2)
                       + bytes((below[c],)) * (w - w // 2)) * h
                      for c in range(3))
    return (b"8BPS" + struct.pack(">H6xHIIHH", 1, 3, h, w, 8, 3)
            + struct.pack(">II", 0, 0) + struct.pack(">I", len(layers))
            + layers + b"\0\0" + merged)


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


class Pictures(unittest.TestCase):
    def setUp(self):
        self.dir = tempfile.mkdtemp(prefix="photo-")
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

    def layers(self, file):
        return [layer["name"] for layer in
                json.loads(self.cli("info", file))["layers"]]

    def png_of(self, file):
        out = self.path("out.png")
        self.cli("convert", file, out)
        return pixels(self.read(out))

    def near(self, have, want, by=4):
        self.assertTrue(all(abs(a - b) <= by for a, b in zip(have, want)),
                        (have, want))

    def halves_in(self, file, by=4):
        w, h, at = self.png_of(file)
        self.assertEqual((w, h), (W, H))
        self.near(at(40, 100), COLOURS[0], by)
        self.near(at(280, 100), COLOURS[1], by)

    def test_saved_as(self):
        picture = self.path("Grüße Ω.png", png(W, H, halves))
        for kind, start in (("png", b"\x89PNG"), ("jpg", b"\xff\xd8\xff"),
                            ("tif", b"II"), ("webp", b"RIFF"),
                            ("bmp", b"BM"), ("psd", b"8BPS\0\1"),
                            ("psb", b"8BPS\0\2"), ("ora", b"PK"),
                            ("pcraft", None)):
            with self.subTest(kind):
                out = self.path(f"b.{kind}")
                self.cli("convert", picture, out)
                if start:
                    self.assertTrue(self.read(out).startswith(start))
                self.halves_in(out, 12 if kind == "jpg" else 1)

    def test_a_photoshop_document(self):
        document = self.path("a.psd", psd(W, H, COLOURS[1], COLOURS[0]))
        self.assertEqual(sorted(self.layers(document)), ["Above", "Below"])
        self.halves_in(document, 1)
        # Its layers stay in what PhotoCraft saves.
        for kind in ("psd", "pcraft", "ora"):
            with self.subTest(kind):
                out = self.path(f"b.{kind}")
                self.cli("convert", document, out)
                self.assertEqual(sorted(self.layers(out)), ["Above", "Below"])
                self.halves_in(out, 1)

    def test_changes(self):
        picture = self.path("a.png", png(W, H, halves))
        before = self.read(picture)
        out = self.path("b.png")

        def run(*commands):
            args = []
            for name, params in commands:
                args += ["--cmd", name, "--params", json.dumps(params)]
            self.cli("run", picture, *args, "--out", out)
            return pixels(self.read(out))

        w, h, at = run(("image.adjustments.invert", {}))
        self.near(at(40, 100), [255 - v for v in COLOURS[0]])
        w, h, at = run(("image.imageSize", {"width": 160, "height": 100}))
        self.assertEqual((w, h), (160, 100))
        self.near(at(20, 50), COLOURS[0])
        w, h, at = run(("filter.blur.gaussianBlur", {"radius": 8}))
        # Where the halves meet they mix, and nowhere else.
        self.assertGreater(at(W // 2 - 2, 100)[2], COLOURS[0][2] + 30)
        self.near(at(20, 100), COLOURS[0])
        w, h, at = run(("layer.newAdjustmentLayer.levels", {"gamma": 2.0}))
        self.assertGreater(sum(at(40, 100)), sum(COLOURS[0]) + 60)
        self.assertEqual(self.read(picture), before)

    def test_a_new_picture(self):
        out = self.path("new.psd")
        self.cli("run", "--new", json.dumps({"width": 64, "height": 48}),
                 "--cmd", "edit.fill", "--params", '{"color": "#28a0f0"}',
                 "--out", out)
        w, h, at = self.png_of(out)
        self.assertEqual((w, h), (64, 48))
        self.near(at(30, 20), (0x28, 0xa0, 0xf0))

    def test_damaged_files(self):
        whole = (psd(64, 64, *COLOURS), png(64, 64, halves))
        out = self.path("out.png")
        self.cli("convert", self.path("none.psd"), out, fails=True)
        self.cli("convert", self.path("e.psd", b""), out, fails=True)
        self.cli("convert", self.path("t.png", b"no picture"), out, fails=True)
        dice = random.Random(1)
        for i in range(24):
            bad = bytearray(whole[i % 2])
            if i % 4 > 1:
                del bad[dice.randrange(len(bad)):]
            for _ in range(8):
                if bad:
                    # Mostly in the head, which says what the rest is.
                    bad[dice.randrange(min(len(bad), 300))] = \
                        dice.randrange(256)
            name = self.path(("d.psd", "d.png")[i % 2], bytes(bad))
            r = subprocess.run([CLI, "convert", name, out],
                               capture_output=True, timeout=60)
            self.assertIn(r.returncode, (0, 1), r.stderr[-500:])
            self.assertNotIn(b"panicked", r.stderr)


if __name__ == "__main__":
    if not CLI:
        sys.exit(__doc__)
    unittest.main()

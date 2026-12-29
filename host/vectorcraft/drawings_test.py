#!/usr/bin/env python3
"""Drawings made, saved, opened again and exported by VectorCraft.

drawings_test.py VECTORCRAFT-CLI

A first drawing is written here, not by VectorCraft, and the pictures it
exports are read here too, so a mistake it makes both when writing and when
reading does not go unseen.

Copyright (C) 2026 The LikeOS Project
"""

import gzip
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
HALVES = ('<svg xmlns="http://www.w3.org/2000/svg" width="%d" height="%d" '
          'viewBox="0 0 %d %d">' % (W, H, W, H)
          + "".join('<rect id="%s" x="%d" width="%d" height="%d" '
                    'fill="#%02x%02x%02x"/>'
                    % (name, i * W // 2, W // 2, H, *COLOURS[i])
                    for i, name in enumerate(("Left", "Right")))
          + "</svg>").encode()


def png(w, h, colour):
    def part(kind, body):
        return (struct.pack(">I", len(body)) + kind + body
                + struct.pack(">I", zlib.crc32(kind + body)))
    rows = b"".join(b"\0" + b"".join(bytes(colour(x, y)) for x in range(w))
                    for y in range(h))
    return (b"\x89PNG\r\n\x1a\n"
            + part(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0))
            + part(b"IDAT", zlib.compress(rows)) + part(b"IEND", b""))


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


class Drawings(unittest.TestCase):
    def setUp(self):
        self.dir = tempfile.mkdtemp()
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
        self.assertNotIn(b"font folder", said)
        return r.stdout.decode("utf-8", "replace")

    def draw(self, *commands, export, size=(W, H)):
        """A new drawing, commands with what they are told, and a file."""
        args = ["--cmd", "file.new", "--params",
                json.dumps({"width": size[0], "height": size[1]})]
        for name, params in commands:
            args += ["--cmd", name, "--params", json.dumps(params)]
        out = self.path(export)
        self.cli("run", *args, "--export", out)
        return out

    def png_of(self, file):
        out = self.path("out.png")
        self.cli("convert", file, out, "--scale", 1, "--background", "white")
        return pixels(self.read(out))

    def near(self, have, want, by=3):
        self.assertTrue(all(abs(a - b) <= by for a, b in zip(have, want)),
                        (have, want))

    def halves_in(self, file, by=3):
        w, h, at = self.png_of(file)
        self.assertEqual((w, h), (W, H))
        self.near(at(40, 100), COLOURS[0], by)
        self.near(at(280, 100), COLOURS[1], by)

    def test_saved_as(self):
        drawing = self.path("Grüße Ω.svg", HALVES)
        for kind, start in (("svg", b"<"), ("svgz", b"\x1f\x8b"),
                            ("pdf", b"%PDF-"), ("ai", b"%PDF-"),
                            ("eps", b"\xc5\xd0\xd3\xc6"),
                            ("vectorcraft", None)):
            with self.subTest(kind):
                out = self.path(f"b.{kind}")
                self.cli("convert", drawing, out)
                data = self.read(out)
                if start:
                    self.assertTrue(data.startswith(start), data[:20])
                if kind == "eps":
                    # A head with the places of the drawing and its preview.
                    at, size = struct.unpack("<II", data[4:12])
                    self.assertTrue(data[at:at + size].startswith(
                        b"%!PS-Adobe"))
                if kind == "svgz":
                    self.assertIn(b"<svg", gzip.decompress(data))
                self.halves_in(out)

    def test_pictures(self):
        drawing = self.path("a.svg", HALVES)
        for kind, start in (("png", b"\x89PNG"), ("jpg", b"\xff\xd8\xff"),
                            ("webp", b"RIFF"), ("tif", None),
                            ("psd", b"8BPS")):
            with self.subTest(kind):
                out = self.path(f"b.{kind}")
                self.cli("convert", drawing, out, "--scale", 1)
                data = self.read(out)
                if start:
                    self.assertTrue(data.startswith(start), data[:20])
                self.halves_in(out, 12 if kind == "jpg" else 3)
        out = self.path("large.png")
        self.cli("convert", drawing, out, "--width", 3 * W)
        w, h, at = pixels(self.read(out))
        self.assertEqual((w, h), (3 * W, 3 * H))
        self.near(at(3 * W // 2 - 1, H), COLOURS[0])
        self.near(at(3 * W // 2, H), COLOURS[1])

    def test_a_photo_in_a_drawing(self):
        photo = self.path("a.png", png(
            W, H, lambda x, _y: COLOURS[x >= W // 2]))
        for kind in ("pdf", "vectorcraft", "svg"):
            with self.subTest(kind):
                out = self.path(f"b.{kind}")
                self.cli("convert", photo, out)
                w, h, at = self.png_of(out)
                self.near(at(w // 8, h // 2), COLOURS[0])
                self.near(at(w - w // 8, h // 2), COLOURS[1])

    def test_shapes(self):
        star = ("shape.star", {"cx": 160, "cy": 100, "radius1": 80,
                               "radius2": 36})
        paint = ("paint.setFill", {"color": "#28a0f0"})
        out = self.draw(star, paint, export="star.vectorcraft")
        w, h, at = self.png_of(out)
        self.assertEqual((w, h), (W, H))
        self.near(at(160, 100), (0x28, 0xa0, 0xf0))
        self.near(at(160, 30), (0x28, 0xa0, 0xf0))
        self.near(at(100, 30), (255, 255, 255))
        # For a machine that cuts or plots: lines, no colours.
        for kind, sign in (("dxf", b"LWPOLYLINE"), ("emf", b" EMF")):
            with self.subTest(kind):
                file = self.path(f"b.{kind}")
                self.cli("convert", out, file)
                self.assertIn(sign, self.read(file))

    def test_text(self):
        words = "Grüße Ω Привет"
        text = ("text.create", {"x": 20, "y": 120, "text": words,
                                "size": 40})
        drawing = self.draw(text, export="a.vectorcraft")
        out = self.path("a.svg")
        self.cli("convert", drawing, out)
        self.assertIn(words, self.read(out).decode())
        lines = self.path("lines.svg")
        self.cli("convert", drawing, lines, "--outline-text")
        self.assertNotIn("<text", self.read(lines).decode())
        ink = []
        for file in (drawing, out, lines):
            w, h, at = self.png_of(file)
            ink.append({(x, y) for y in range(80, 135) for x in range(w)
                        if sum(at(x, y)) < 300})
        self.assertGreater(len(ink[0]), 800)
        # Every letter is there: none of the columns is empty for long.
        columns = sorted({x for x, _ in ink[0]})
        self.assertLess(max(b - a for a, b in zip(columns, columns[1:])), 24)
        for other in ink[1:]:
            self.assertLess(len(ink[0] ^ other), len(ink[0]) / 5)

    def test_information(self):
        about = json.loads(self.cli("info", self.path("a.svg", HALVES)))
        self.assertEqual(len(about["artboards"]), 1)
        self.assertFalse(about.get("warnings"))

    def test_damaged_files(self):
        """What is no drawing is refused, not crashed on."""
        chance = random.Random(7)
        good = self.path("a.svg", HALVES)
        files = {}
        for kind in ("pdf", "ai", "eps", "vectorcraft"):
            self.cli("convert", good, self.path(f"good.{kind}"))
            files[kind] = self.read(self.path(f"good.{kind}"))
        for kind, data in files.items():
            for at in range(3):
                with self.subTest(kind=kind, at=at):
                    bad = bytearray(data[:len(data) * (at + 1) // 4])
                    for _ in range(20):
                        bad[chance.randrange(len(bad))] = chance.randrange(256)
                    self.path(f"bad.{kind}", bytes(bad))
                    r = subprocess.run(
                        [CLI, "info", self.path(f"bad.{kind}")],
                        capture_output=True, timeout=120)
                    self.assertIn(r.returncode, (0, 1), r.stderr[-500:])
                    self.assertNotIn(b"panicked", r.stderr)


if __name__ == "__main__":
    unittest.main()

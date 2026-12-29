#!/usr/bin/env python3
"""Films put together and exported by FilmCraft.

films_test.py FILMCRAFT-CLI

The film to start from is made here, not by FilmCraft: an AVI file with
pictures and sound that are not compressed.  The pictures and the sound
FilmCraft exports are read here too, so a mistake it makes both when writing
and when reading does not go unseen.  What it compresses is looked at from
outside, and then read by FilmCraft again.

Copyright (C) 2026 The LikeOS Project
"""

import array
import json
import math
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
import wave
import zlib

CLI = os.path.abspath(sys.argv.pop(1)) if len(sys.argv) > 1 else None
W, H, FPS, RATE = 320, 240, 25, 48000
SECONDS = 2
# Left half and right half, in the first second and in the second one.
COLOURS = (((200, 60, 40), (40, 90, 190)), ((30, 150, 70), (220, 200, 60)))
TONE = 440


def chunk(kind, body):
    return kind + struct.pack("<I", len(body)) + body + b"\0" * (len(body) & 1)


def film():
    """An AVI file: 24 bits a point from the bottom row up, 16-bit sound."""
    frames = [((bytes(left[::-1]) * (W // 2) + bytes(right[::-1]) * (W // 2))
               * H) for left, right in COLOURS]
    size = len(frames[0])
    count = FPS * SECONDS
    a_frame = RATE // FPS
    video = (b"vidsDIB " + struct.pack("<IHHIIIIIIIIhhhh", 0, 0, 0, 0, 1, FPS,
                                       0, count, size, 0xffffffff, 0,
                                       0, 0, W, H))
    bitmap = struct.pack("<IiiHHIIiiII", 40, W, H, 1, 24, 0, size, 0, 0, 0, 0)
    audio = (b"auds\0\0\0\0" + struct.pack("<IHHIIIIIIIIhhhh", 0, 0, 0, 0, 4,
                                           RATE * 4, 0, RATE * SECONDS,
                                           a_frame * 4, 0xffffffff, 4,
                                           0, 0, 0, 0))
    sound = struct.pack("<HHIIHHH", 1, 2, RATE, RATE * 4, 4, 16, 0)
    main = struct.pack("<14I", 1000000 // FPS, size * FPS + RATE * 4, 0, 0x110,
                       count, 0, 2, size, W, H, 0, 0, 0, 0)
    head = chunk(b"LIST", b"hdrl" + chunk(b"avih", main)
                 + chunk(b"LIST", b"strl" + chunk(b"strh", video)
                         + chunk(b"strf", bitmap))
                 + chunk(b"LIST", b"strl" + chunk(b"strh", audio)
                         + chunk(b"strf", sound)))
    parts, index, at = [], [], 4
    for n in range(count):
        wave_ = array.array("h")
        for i in range(n * a_frame, (n + 1) * a_frame):
            value = round(16000 * math.sin(2 * math.pi * TONE * i / RATE))
            wave_.extend((value, value))
        for kind, body, key in ((b"00db", frames[n // FPS], 0x10),
                                (b"01wb", wave_.tobytes(), 0x10)):
            parts.append(chunk(kind, body))
            index.append(kind + struct.pack("<III", key, at, len(body)))
            at += len(parts[-1])
    body = (b"AVI " + head + chunk(b"LIST", b"movi" + b"".join(parts))
            + chunk(b"idx1", b"".join(index)))
    return chunk(b"RIFF", body)


def content(path):
    with open(path, "rb") as f:
        return f.read()


def png(path):
    """Width, height and the point at (x, y) of a PNG with 8 bits a colour."""
    data = content(path)
    assert data[:8] == b"\x89PNG\r\n\x1a\n", path
    at, packed, head = 8, b"", None
    while at < len(data):
        n, kind = struct.unpack(">I4s", data[at:at + 8])
        body = data[at + 8:at + 8 + n]
        assert struct.unpack(">I", data[at + 8 + n:at + 12 + n])[0] \
            == zlib.crc32(kind + body)
        if kind == b"IHDR":
            head = struct.unpack(">IIBBBBB", body)
        elif kind == b"IDAT":
            packed += body
        at += 12 + n
    w, h, depth, kind = head[:4]
    assert depth == 8 and kind in (2, 6) and head[6] == 0, head
    n = 3 if kind == 2 else 4
    raw, rows, above = zlib.decompress(packed), [], bytearray(w * n)
    for y in range(h):
        at = y * (w * n + 1)
        how, row = raw[at], bytearray(raw[at + 1:at + 1 + w * n])
        for i in range(w * n):
            left = row[i - n] if i >= n else 0
            up, corner = above[i], above[i - n] if i >= n else 0
            if how == 1:
                add = left
            elif how == 2:
                add = up
            elif how == 3:
                add = (left + up) // 2
            elif how == 4:
                p = left + up - corner
                add = min((abs(p - left), 0, left), (abs(p - up), 1, up),
                          (abs(p - corner), 2, corner))[2]
            else:
                add = 0
            row[i] = (row[i] + add) & 255
        rows.append(row)
        above = row
    return w, h, lambda x, y: tuple(rows[y][x * n:x * n + 3])


def boxes(data):
    """The parts of an MP4 file or of one of its parts: name to content."""
    at, found = 0, {}
    while at + 8 <= len(data):
        n, kind = struct.unpack(">I4s", data[at:at + 8])
        head = 8
        if n == 1:
            n, head = struct.unpack(">Q", data[at + 8:at + 16])[0], 16
        assert n >= head, "a part of no length"
        found.setdefault(kind.decode("latin-1"), []).append(
            data[at + head:at + n])
        at += n
    return found


class Films(unittest.TestCase):
    def setUp(self):
        self.dir = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, self.dir)
        self.film = self.path("film.avi")
        with open(self.film, "wb") as f:
            f.write(film())

    def path(self, name):
        return os.path.join(self.dir, name)

    def cli(self, *args, good=True):
        done = subprocess.run([CLI, *args], capture_output=True, text=True,
                              timeout=300, cwd=self.dir,
                              env={**os.environ, "HOME": self.dir})
        if good:
            self.assertEqual(done.returncode, 0, done.stderr + done.stdout)
        return done

    def project(self, *more):
        """A project with the film in a sequence of its own size."""
        project = self.path("film.fcproj")
        lines = [("file.import", {"paths": [self.film]}),
                 ("file.newSequence", {"name": "Cut", "fromItem": 1}),
                 ("timeline.place", {"item": 1, "seconds": 0.0}), *more]
        script = self.path("script.jsonl")
        with open(script, "w") as f:
            for name, params in lines:
                f.write(json.dumps({"id": name, "params": params}) + "\n")
        self.cli("--save-as", project, "run", script)
        return project

    def near(self, point, colour, off=3):
        self.assertTrue(all(abs(a - b) <= off for a, b in zip(point, colour)),
                        f"{point}, wanted {colour}")

    def halves(self, picture, second, off=3):
        w, h, at = png(picture)
        for side, colour in enumerate(COLOURS[second]):
            for y in (h // 4, h * 3 // 4):
                self.near(at(w // 4 + side * w // 2, y), colour, off)
        return w, h

    def test_what_is_in_a_film(self):
        info = self.cli("probe", self.film).stdout
        for word in (str(W), str(H), str(RATE)):
            self.assertIn(word, info)
        json.loads(info)

    def test_pictures(self):
        project = self.project()
        for seconds, second in ((0.5, 0), (1.5, 1)):
            out = self.path("one.png")
            self.cli("--project", project, "render", "--seconds",
                     str(seconds), "--out", out)
            self.assertEqual(self.halves(out, second), (W, H))

    def test_sound(self):
        out = self.path("sound.wav")
        self.cli("--project", self.project(), "export", out)
        with wave.open(out) as w:
            self.assertEqual((w.getnchannels(), w.getframerate()), (2, RATE))
            self.assertAlmostEqual(w.getnframes() / RATE, SECONDS, delta=0.05)
            wide, data = w.getsampwidth(), w.readframes(w.getnframes())
        left = [int.from_bytes(data[i:i + wide], "little", signed=True)
                / 2 ** (8 * wide - 1) for i in range(0, len(data), 2 * wide)]
        middle = left[RATE // 2:RATE * 3 // 2]
        self.assertAlmostEqual(max(middle), 16000 / 32768, delta=0.01)
        turns = sum(a < 0 <= b for a, b in zip(middle, middle[1:]))
        self.assertAlmostEqual(turns, TONE, delta=1)

    def test_a_film_for_everybody(self):
        out = self.path("out.mp4")
        self.cli("--project", self.project(), "export", out)
        whole = boxes(content(out))
        self.assertIn("ftyp", whole)
        kinds = set()
        for track in boxes(whole["moov"][0])["trak"]:
            at = track
            for name in ("mdia", "minf", "stbl"):
                at = boxes(at)[name][0]
            kinds |= set(boxes(boxes(at)["stsd"][0][8:]))
        self.assertEqual(kinds, {"avc1", "mp4a"})
        self.film = out
        project = self.project()
        for seconds, second in ((0.5, 0), (1.5, 1)):
            picture = self.path("again.png")
            self.cli("--project", project, "render", "--seconds",
                     str(seconds), "--out", picture)
            self.halves(picture, second, 8)

    def test_cut_and_save(self):
        """The first second taken out: what follows is there at once."""
        project = self.project(("timeline.razor", {"seconds": 1.0}))

        def clips():
            shown = json.loads(self.cli("--project", project, "inspect",
                                        "sequence").stdout)
            return [c for kind in ("video", "audio") for t in shown[kind]
                    for c in t["items"]]
        self.assertEqual(len(clips()), 4, "picture and sound, each in two")
        first = [c["clip"] for c in clips() if c["startFrame"] == 0]
        self.assertEqual(len(first), 2)
        self.cli("--project", project, "--save", "exec", "edit.rippleDelete",
                 json.dumps({"clips": first}))
        self.assertEqual([(c["startFrame"], c["endFrame"]) for c in clips()],
                         [(0, FPS)] * 2)
        out = self.path("cut.png")
        self.cli("--project", project, "render", "--seconds", "0.5", "--out",
                 out)
        self.halves(out, 1)

    def test_a_film_that_is_none(self):
        broken = self.path("broken.avi")
        with open(broken, "wb") as f:
            f.write(film()[:300] + b"\xff" * 5000)
        done = self.cli("probe", broken, good=False)
        self.assertIn(done.returncode, (0, 1), done.stderr)


if __name__ == "__main__":
    if not CLI:
        sys.exit(__doc__)
    unittest.main(verbosity=1)

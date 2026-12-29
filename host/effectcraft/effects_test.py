#!/usr/bin/env python3
"""Moving pictures put together and exported by EffectCraft.

effects_test.py EFFECTCRAFT-CLI

What is imported is made here, and what comes out is read here, with what the
tests of FilmCraft have for that: a mistake EffectCraft makes both when writing
and when reading does not go unseen.

Copyright (C) 2026 The LikeOS Project
"""

import json
import os
import shutil
import subprocess
import sys
import tempfile
import unittest
import wave

CLI = os.path.abspath(sys.argv.pop(1)) if len(sys.argv) > 1 else None
# FilmCraft's tests take their first argument as well: it is not for them.
arguments, sys.argv[1:] = sys.argv[1:], []
sys.dont_write_bytecode = True
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)),
                                "../filmcraft"))
from films_test import (COLOURS, FPS, H, RATE, SECONDS, TONE, W, boxes,  # noqa
                        content, film, png)
sys.argv[1:] = arguments

RED, BLUE, BLACK = (255, 0, 0), (0, 0, 255), (0, 0, 0)


class Effects(unittest.TestCase):
    def setUp(self):
        self.dir = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, self.dir)
        self.project = self.path("one.ecproj")

    def path(self, name):
        return os.path.join(self.dir, name)

    def cli(self, *args, good=True):
        done = subprocess.run([CLI, *args], capture_output=True, text=True,
                              timeout=600, cwd=self.dir,
                              env={**os.environ, "HOME": self.dir})
        if good:
            self.assertEqual(done.returncode, 0, done.stderr + done.stdout)
        return done

    def make(self, *steps):
        """A project with a composition, and what the steps do to it."""
        steps = [("comp.new", {"name": "Main", "width": W, "height": H,
                               "frameRate": FPS, "duration": SECONDS,
                               "background": [0, 0, 0]}), *steps]
        self.cli("run", "--empty", "--save-as", self.project,
                 *(word for name, params in steps
                   for word in (name, json.dumps(params))))

    def with_film(self, *steps):
        with open(self.path("film.avi"), "wb") as f:
            f.write(film())
        self.make(("file.import", {"paths": [self.path("film.avi")]}),
                  ("layer.addItem", {"item": "film.avi", "time": 0}), *steps)

    def frame(self, seconds):
        out = self.path("frame.png")
        self.cli("render-frame", "--project", self.project, "--comp", "Main",
                 "--time", str(seconds), "--scale", "1", "--out", out)
        w, h, at = png(out)
        self.assertEqual((w, h), (W, H))
        return at

    def near(self, point, colour, off=3):
        self.assertTrue(all(abs(a - b) <= off for a, b in zip(point, colour)),
                        f"{point}, wanted {colour}")

    def halves(self, at, second, off=3):
        for side, colour in enumerate(COLOURS[second]):
            for y in (H // 4, H * 3 // 4):
                self.near(at(W // 4 + side * W // 2, y), colour, off)

    def test_a_square_that_moves(self):
        """From the left to the right within one second, and half way between."""
        where = "transform/position"
        self.make(("layer.newSolid", {"name": "Red", "color": "#ff0000",
                                      "width": 40, "height": 40}),
                  *(("prop.addKey",
                     {"path": where, "time": n, "value": [60 + 200 * n, 120]})
                    for n in (0, 1)))
        for seconds, x in ((0, 60), (0.52, 164), (1, 260), (1.8, 260)):
            at = self.frame(seconds)
            self.near(at(x, 120), RED)
            self.near(at(x + 30, 120), BLACK)
            self.near(at(x - 30, 120), BLACK)
            self.near(at(x, 90), BLACK)

    def test_an_expression(self):
        self.make(("layer.newSolid", {"name": "Red", "color": "#ff0000"}),
                  ("prop.setExpression", {
                      "path": "transform/opacity",
                      "expression": "time < 1 ? 100 : 0"}))
        self.near(self.frame(0.5)(100, 100), RED)
        self.near(self.frame(1.5)(100, 100), BLACK)

    def test_an_effect(self):
        self.with_film(("effect.apply", {"effect": "Invert"}))
        at = self.frame(0.5)
        for side, colour in enumerate(COLOURS[0]):
            self.near(at(W // 4 + side * W // 2, H // 2),
                      [255 - c for c in colour])

    def test_text(self):
        """Fonts come with the program: there is text on any machine."""
        self.make(("layer.newText", {"text": "LikeOS", "size": 80,
                                     "fill": "#0000ff",
                                     "position": [20, 150]}))
        at = self.frame(0)
        points = [at(x, y) for x in range(0, W, 2) for y in range(0, H, 2)]
        blue = sum(p[2] > 200 and p[0] < 40 for p in points)
        self.assertTrue(0.02 < blue / len(points) < 0.5, blue)
        self.near(at(W - 2, 2), BLACK)

    def test_pictures_of_a_film(self):
        self.with_film()
        self.halves(self.frame(0.5), 0)
        self.halves(self.frame(1.5), 1)

    def test_sound(self):
        self.with_film()
        out = self.path("sound.wav")
        self.cli("render", "--project", self.project, "--comp", "Main",
                 "--out", out, "--format", "wav")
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
        self.with_film()
        out = self.path("out.mp4")
        self.cli("render", "--project", self.project, "--comp", "Main",
                 "--out", out, "--format", "h264", "--audio", "on")
        whole = boxes(content(out))
        self.assertIn("ftyp", whole)
        kinds = set()
        for track in boxes(whole["moov"][0])["trak"]:
            at = track
            for name in ("mdia", "minf", "stbl"):
                at = boxes(at)[name][0]
            kinds |= set(boxes(boxes(at)["stsd"][0][8:]))
        self.assertEqual(kinds, {"avc1", "mp4a"})
        self.make(("file.import", {"paths": [out]}),
                  ("layer.addItem", {"item": "out.mp4", "time": 0}))
        self.halves(self.frame(0.5), 0, 8)
        self.halves(self.frame(1.5), 1, 8)

    def test_a_project_as_xml(self):
        self.make(("layer.newSolid", {"name": "Blue", "color": "#0000ff"}))
        other = self.path("two.ecprojx")
        self.cli("exec", "file.saveCopyAsXml", json.dumps({"path": other}),
                 "--project", self.project)
        self.assertTrue(content(other).lstrip().startswith(b"<"))
        self.project = other
        self.near(self.frame(1)(10, 10), BLUE)

    def test_a_film_that_is_none(self):
        broken = self.path("broken.avi")
        with open(broken, "wb") as f:
            f.write(film()[:300] + b"\xff" * 5000)
        done = self.cli("run", "--empty", "file.import",
                        json.dumps({"paths": [broken]}), good=False)
        self.assertIn(done.returncode, (0, 1), done.stderr)


if __name__ == "__main__":
    if not CLI:
        sys.exit(__doc__)
    unittest.main(verbosity=1)

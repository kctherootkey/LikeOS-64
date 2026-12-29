#!/usr/bin/env python3
"""Sound put together, mixed and written by SoundCraft.

sound_test.py SOUNDCRAFT-CLI

The sound to start from is made here and the mix is measured here, not by
SoundCraft, so a mistake it makes both when writing and when reading does not
go unseen.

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

CLI = os.path.abspath(sys.argv.pop(1)) if len(sys.argv) > 1 else None
RATE = 48000


def write_tone(path, hz, seconds=1.0, level=0.25, rate=RATE):
    samples = array.array("h", (
        round(32767 * level * math.sin(2 * math.pi * hz * i / rate))
        for i in range(int(seconds * rate))))
    with wave.open(path, "wb") as w:
        w.setnchannels(1)
        w.setsampwidth(2)
        w.setframerate(rate)
        w.writeframes(samples.tobytes())


def read(path):
    """Rate and channels, each a list of -1..1, of a WAV file."""
    with open(path, "rb") as f:
        data = f.read()
    assert data[:4] == b"RIFF" and data[8:12] == b"WAVE", path
    at, form, body = 12, None, None
    while at + 8 <= len(data):
        kind, n = data[at:at + 4], struct.unpack("<I", data[at + 4:at + 8])[0]
        if kind == b"fmt ":
            form = data[at + 8:at + 8 + n]
        elif kind == b"data":
            body = data[at + 8:at + 8 + n]
        at += 8 + n + (n & 1)
    code, channels, rate, _, _, bits = struct.unpack("<HHIIHH", form[:16])
    if code == 0xfffe:
        code = struct.unpack("<H", form[24:26])[0]
    if (code, bits) == (3, 32):
        values = array.array("f", body)
    elif (code, bits) == (1, 16):
        values = [v / 32768 for v in array.array("h", body)]
    elif (code, bits) == (1, 24):
        values = [int.from_bytes(body[i:i + 3], "little", signed=True) / 2**23
                  for i in range(0, len(body) - 2, 3)]
    else:
        raise AssertionError((code, bits))
    return rate, [values[c::channels] for c in range(channels)]


def strength(samples, hz, rate=RATE):
    """How much of one tone there is: its amplitude."""
    turn = 2 * math.pi * hz / rate
    re = sum(s * math.cos(turn * i) for i, s in enumerate(samples))
    im = sum(s * math.sin(turn * i) for i, s in enumerate(samples))
    return 2 * math.hypot(re, im) / len(samples)


class Sound(unittest.TestCase):
    def setUp(self):
        self.dir = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, self.dir)

    def at(self, name):
        return os.path.join(self.dir, name)

    def run_cli(self, *args, ok=True):
        env = dict(os.environ, HOME=self.dir, XDG_CONFIG_HOME=self.dir)
        r = subprocess.run([CLI, *args], capture_output=True, text=True,
                           env=env, timeout=300)
        if ok:
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        return r

    def commands(self, *steps):
        out = []
        for name, args in steps:
            out += ["--cmd", name + "=" + json.dumps(args)]
        return out

    def test_two_tones_become_one_mix(self):
        write_tone(self.at("low.wav"), 440)
        write_tone(self.at("high.wav"), 1500)
        self.run_cli("run", *self.commands(
            ("file.import_audio", {"path": self.at("low.wav")}),
            ("file.import_audio", {"path": self.at("high.wav"),
                                   "new_tracks": True}),
            ("mix.volume", {"track": "high", "db": -12})),
            "--save", self.at("song.scraft"), "--bounce", self.at("mix.wav"))
        rate, channels = read(self.at("mix.wav"))
        self.assertEqual(rate, RATE)
        self.assertEqual(len(channels), 2)
        for samples in channels:
            piece = list(samples[RATE // 4:RATE * 3 // 4])
            low, high = strength(piece, 440), strength(piece, 1500)
            self.assertGreater(low, 0.1)
            self.assertAlmostEqual(20 * math.log10(high / low), -12, delta=0.3)
            self.assertLess(strength(piece, 3000), 0.001)
        # The session on the disk is the same one.
        with open(self.at("song.scraft"), "rb") as f:
            self.assertEqual(f.read(1), b"{")
        self.run_cli("run", "--in", self.at("song.scraft"),
                     "--bounce", self.at("again.wav"))
        _, again = read(self.at("again.wav"))
        self.assertEqual(len(again[0]), len(channels[0]))
        self.assertLess(max(abs(a - b) for a, b in
                            zip(again[0], channels[0])), 0.001)

    def test_formats(self):
        write_tone(self.at("a.wav"), 1000, rate=44100)
        for name, start in (("a.flac", b"fLaC"),
                            ("a.aiff", b"FORM")):
            with self.subTest(name):
                self.run_cli("convert", self.at("a.wav"), self.at(name))
                with open(self.at(name), "rb") as f:
                    self.assertEqual(f.read(4), start)
                self.run_cli("convert", self.at(name), self.at("b.wav"),
                             "--rate", str(RATE))
                rate, channels = read(self.at("b.wav"))
                self.assertEqual(rate, RATE)
                piece = list(channels[0][RATE // 4:RATE * 3 // 4])
                self.assertAlmostEqual(strength(piece, 1000), 0.25, delta=0.02)

    def test_the_demo_song_sounds(self):
        self.run_cli("run", "--demo", "--bounce", self.at("demo.wav"))
        _, channels = read(self.at("demo.wav"))
        for samples in channels:
            self.assertGreater(len(samples), 5 * RATE)
            self.assertGreater(max(map(abs, samples)), 0.1)
            self.assertTrue(all(math.isfinite(s) for s in samples))

    def test_a_midi_file(self):
        track = (b"\0\x90\x45\x64" + b"\x83\x60\x80\x45\x40" + b"\0\xff\x2f\0")
        with open(self.at("a.mid"), "wb") as f:
            f.write(b"MThd" + struct.pack(">IHHH", 6, 0, 1, 480)
                    + b"MTrk" + struct.pack(">I", len(track)) + track)
        self.run_cli("run", *self.commands(
            ("file.import_midi", {"path": self.at("a.mid")})),
            "--bounce", self.at("note.wav"))
        # One note, the A of the tuning fork, for half a second.
        _, channels = read(self.at("note.wav"))
        piece = list(channels[0][RATE // 10:RATE * 4 // 10])
        self.assertGreater(strength(piece, 440), 0.02)
        self.assertGreater(strength(piece, 440), 10 * strength(piece, 500))

    def test_what_is_wrong_is_said(self):
        r = self.run_cli("run", *self.commands(
            ("file.import_audio", {"path": self.at("none.wav")})), ok=False)
        self.assertEqual(r.returncode, 1)
        self.assertIn("none.wav", r.stderr + r.stdout)
        with open(self.at("bad.wav"), "wb") as f:
            f.write(b"RIFF" + b"\xff" * 400)
        r = self.run_cli("info", self.at("bad.wav"), ok=False)
        self.assertEqual(r.returncode, 1)

    def test_the_name_of_the_system(self):
        r = self.run_cli("--version")
        self.assertRegex(r.stdout, r"^soundcraft-cli \d+\.\d+\.\d+ \(\w+ x86_64\)")


if __name__ == "__main__":
    if not CLI:
        sys.exit(__doc__)
    unittest.main()

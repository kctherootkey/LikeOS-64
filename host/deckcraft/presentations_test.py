#!/usr/bin/env python3
"""Presentations made, shown, changed, saved and read again by DeckCraft.

presentations_test.py DECKCRAFT-CLI

The PowerPoint file that is opened is made here, not by DeckCraft, and what
DeckCraft writes is looked at with other programs where this machine has them
(poppler) or in its parts, so a mistake DeckCraft makes both when writing and
when reading does not go unseen.

Copyright (C) 2026 The LikeOS Project
"""

import json
import os
import random
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
import xml.dom.minidom
import zipfile
import zlib

CLI = os.path.abspath(sys.argv.pop(1)) if len(sys.argv) > 1 else None
TEXT = "Grüße, Ωμέγα, Привет"

NS = ('xmlns:a="http://schemas.openxmlformats.org/drawingml/2006/main" '
      'xmlns:r="http://schemas.openxmlformats.org/officeDocument/2006/'
      'relationships" '
      'xmlns:p="http://schemas.openxmlformats.org/presentationml/2006/main"')
REL = "http://schemas.openxmlformats.org/officeDocument/2006/relationships/"
KIND = "application/vnd.openxmlformats-officedocument."
HEAD = '<?xml version="1.0" encoding="UTF-8" standalone="yes"?>\n'
TREE = ('<p:nvGrpSpPr><p:cNvPr id="1" name=""/><p:cNvGrpSpPr/><p:nvPr/>'
        '</p:nvGrpSpPr><p:grpSpPr/>')
POINT = 12700


def rels(*parts):
    return (HEAD + '<Relationships xmlns="http://schemas.openxmlformats.org/'
            'package/2006/relationships">' + "".join(
                f'<Relationship Id="rId{i}" Type="{REL}{kind}" '
                f'Target="{target}"/>' for i, (kind, target)
                in enumerate(parts, 1)) + '</Relationships>')


def shape(n, box, text="", fill=None, size=24):
    """A rectangle at BOX, in points, filled with a colour, with text."""
    x, y, w, h = (round(v * POINT) for v in box)
    look = (f'<a:solidFill><a:srgbClr val="{fill}"/></a:solidFill>' if fill
            else '<a:noFill/>')
    words = (f'<a:r><a:rPr lang="de-DE" sz="{size * 100}"><a:solidFill>'
             f'<a:srgbClr val="000000"/></a:solidFill></a:rPr><a:t>{text}'
             '</a:t></a:r>' if text else '')
    return (f'<p:sp><p:nvSpPr><p:cNvPr id="{n}" name="Shape {n}"/><p:cNvSpPr/>'
            f'<p:nvPr/></p:nvSpPr><p:spPr><a:xfrm><a:off x="{x}" y="{y}"/>'
            f'<a:ext cx="{w}" cy="{h}"/></a:xfrm><a:prstGeom prst="rect">'
            f'<a:avLst/></a:prstGeom>{look}<a:ln><a:noFill/></a:ln></p:spPr>'
            f'<p:txBody><a:bodyPr/><a:p>{words}</a:p></p:txBody></p:sp>')


def pptx(slides):
    """A PowerPoint file; each of SLIDES is the shapes on it."""
    colours = "".join(
        f'<a:{n}><a:srgbClr val="{v}"/></a:{n}>' for n, v in (
            ("dk1", "000000"), ("lt1", "FFFFFF"), ("dk2", "1F497D"),
            ("lt2", "EEECE1"), ("accent1", "4F81BD"), ("accent2", "C0504D"),
            ("accent3", "9BBB59"), ("accent4", "8064A2"),
            ("accent5", "4BACC6"), ("accent6", "F79646"), ("hlink", "0000FF"),
            ("folHlink", "800080")))
    font = '<a:latin typeface="Arial"/><a:ea typeface=""/><a:cs typeface=""/>'
    plain = '<a:solidFill><a:schemeClr val="phClr"/></a:solidFill>'
    line = f'<a:ln w="9525">{plain}</a:ln>'
    effect = '<a:effectStyle><a:effectLst/></a:effectStyle>'
    parts = {
        "_rels/.rels": rels(("officeDocument", "ppt/presentation.xml")),
        "ppt/presentation.xml":
            f'{HEAD}<p:presentation {NS}><p:sldMasterIdLst><p:sldMasterId '
            'id="2147483648" r:id="rId1"/></p:sldMasterIdLst><p:sldIdLst>'
            + "".join(f'<p:sldId id="{256 + i}" r:id="rId{i + 2}"/>'
                      for i in range(len(slides)))
            + f'</p:sldIdLst><p:sldSz cx="{960 * POINT}" cy="{540 * POINT}"/>'
            f'<p:notesSz cx="{540 * POINT}" cy="{720 * POINT}"/>'
            '</p:presentation>',
        "ppt/_rels/presentation.xml.rels": rels(
            ("slideMaster", "slideMasters/slideMaster1.xml"),
            *(("slide", f"slides/slide{i + 1}.xml")
              for i in range(len(slides))),
            ("theme", "theme/theme1.xml")),
        "ppt/slideMasters/slideMaster1.xml":
            f'{HEAD}<p:sldMaster {NS}><p:cSld><p:bg><p:bgPr><a:solidFill>'
            '<a:srgbClr val="FFFFFF"/></a:solidFill><a:effectLst/></p:bgPr>'
            f'</p:bg><p:spTree>{TREE}</p:spTree></p:cSld><p:clrMap bg1="lt1" '
            'tx1="dk1" bg2="lt2" tx2="dk2" accent1="accent1" '
            'accent2="accent2" accent3="accent3" accent4="accent4" '
            'accent5="accent5" accent6="accent6" hlink="hlink" '
            'folHlink="folHlink"/><p:sldLayoutIdLst><p:sldLayoutId '
            'id="2147483649" r:id="rId1"/></p:sldLayoutIdLst></p:sldMaster>',
        "ppt/slideMasters/_rels/slideMaster1.xml.rels": rels(
            ("slideLayout", "../slideLayouts/slideLayout1.xml"),
            ("theme", "../theme/theme1.xml")),
        "ppt/slideLayouts/slideLayout1.xml":
            f'{HEAD}<p:sldLayout {NS} type="blank"><p:cSld name="Leer">'
            f'<p:spTree>{TREE}</p:spTree></p:cSld><p:clrMapOvr>'
            '<a:masterClrMapping/></p:clrMapOvr></p:sldLayout>',
        "ppt/slideLayouts/_rels/slideLayout1.xml.rels": rels(
            ("slideMaster", "../slideMasters/slideMaster1.xml")),
        "ppt/theme/theme1.xml":
            f'{HEAD}<a:theme {NS} name="Test"><a:themeElements><a:clrScheme '
            f'name="Test">{colours}</a:clrScheme><a:fontScheme name="Test">'
            f'<a:majorFont>{font}</a:majorFont><a:minorFont>{font}'
            '</a:minorFont></a:fontScheme><a:fmtScheme name="Test">'
            f'<a:fillStyleLst>{plain * 3}</a:fillStyleLst><a:lnStyleLst>'
            f'{line * 3}</a:lnStyleLst><a:effectStyleLst>{effect * 3}'
            f'</a:effectStyleLst><a:bgFillStyleLst>{plain * 3}'
            '</a:bgFillStyleLst></a:fmtScheme></a:themeElements></a:theme>',
    }
    kinds = {"ppt/presentation.xml": "presentation.main",
             "ppt/slideMasters/slideMaster1.xml": "slideMaster",
             "ppt/slideLayouts/slideLayout1.xml": "slideLayout"}
    for i, shapes in enumerate(slides, 1):
        name = f"ppt/slides/slide{i}.xml"
        parts[name] = (f'{HEAD}<p:sld {NS}><p:cSld><p:spTree>{TREE}'
                       f'{"".join(shapes)}</p:spTree></p:cSld><p:clrMapOvr>'
                       '<a:masterClrMapping/></p:clrMapOvr></p:sld>')
        parts[f"ppt/slides/_rels/slide{i}.xml.rels"] = rels(
            ("slideLayout", "../slideLayouts/slideLayout1.xml"))
        kinds[name] = "slide"
    parts["[Content_Types].xml"] = (
        HEAD + '<Types xmlns="http://schemas.openxmlformats.org/package/2006/'
        'content-types"><Default Extension="rels" ContentType="application/'
        'vnd.openxmlformats-package.relationships+xml"/><Default '
        'Extension="xml" ContentType="application/xml"/>' + "".join(
            f'<Override PartName="/{n}" ContentType="{KIND}presentationml.'
            f'{k}+xml"/>' for n, k in kinds.items())
        + f'<Override PartName="/ppt/theme/theme1.xml" ContentType="{KIND}'
        'theme+xml"/></Types>')
    return parts


def png(w, h, colour):
    def part(kind, body):
        return (struct.pack(">I", len(body)) + kind + body
                + struct.pack(">I", zlib.crc32(kind + body)))
    return (b"\x89PNG\r\n\x1a\n"
            + part(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0))
            + part(b"IDAT", zlib.compress((b"\0" + bytes(colour) * w) * h))
            + part(b"IEND", b""))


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


class Presentations(unittest.TestCase):
    def setUp(self):
        self.dir = tempfile.mkdtemp(prefix="deck-")
        self.addCleanup(shutil.rmtree, self.dir)

    def path(self, name, data=None):
        path = os.path.join(self.dir, name)
        if isinstance(data, dict):
            with zipfile.ZipFile(path, "w", zipfile.ZIP_DEFLATED) as z:
                for part, text in data.items():
                    z.writestr(part, text)
        elif data is not None:
            with open(path, "wb") as f:
                f.write(data)
        return path

    def cli(self, *args, fails=False):
        r = subprocess.run([CLI, *map(str, args)], capture_output=True,
                           timeout=300)
        said = (r.stdout + r.stderr)[-2000:]
        self.assertIn(r.returncode, range(1, 128) if fails else (0,), said)
        self.assertNotIn(b"panicked", said)
        return r.stdout.decode("utf-8", "replace")

    def edit(self, out, *commands, start=()):
        args = []
        for name, params in commands:
            args += ["--cmd", f"{name}={json.dumps(params)}"]
        return self.cli("run", *start, *args, "--save", out)

    def draw(self, file, slide=0, scale=0.5):
        out = self.path("shot.png")
        self.cli("render", file, "--slide", slide, "--scale", scale, out)
        with open(out, "rb") as f:
            return pixels(f.read())

    def outline(self, file):
        out = self.path("outline.md")
        self.cli("convert", file, out)
        with open(out, encoding="utf-8") as f:
            return f.read()

    def words(self, file, slide=0):
        """The texts on a slide, as DeckCraft reads them."""
        said = self.cli("run", "--in", file, "--print", "--cmd",
                        f'slide.inspect={{"index":{slide}}}')
        return said

    def near(self, have, want):
        self.assertTrue(all(abs(a - b) <= 4 for a, b in zip(have, want)),
                        (have, want))

    def in_file(self, file, part):
        """The parts of a file whose name matches, all of them proper XML."""
        with zipfile.ZipFile(file) as z:
            self.assertIsNone(z.testzip())
            found = {n: z.read(n).decode() for n in z.namelist()
                     if re.fullmatch(part, n)}
        for text in found.values():
            xml.dom.minidom.parseString(text)
        self.assertTrue(found, part)
        return found

    def test_a_powerpoint_file(self):
        deck = self.path("a.pptx", pptx([
            [shape(2, (0, 0, 480, 270), fill="FF0000"),
             shape(3, (480, 270, 480, 270), fill="0000FF"),
             shape(4, (500, 40, 440, 80), TEXT)],
            [shape(2, (100, 100, 600, 100), "Zweite Folie")]]))
        self.assertEqual(len(json.loads(self.cli("info", deck))["slides"]), 2)
        self.assertIn(TEXT, self.words(deck))
        self.assertIn("Zweite Folie", self.words(deck, 1))
        w, h, at = self.draw(deck)
        self.assertEqual((w, h), (480, 270))
        self.near(at(50, 50), (255, 0, 0))
        self.near(at(430, 220), (0, 0, 255))
        self.near(at(50, 220), (255, 255, 255))
        # Ink where the text is.
        self.assertLess(min(sum(at(x, y)) for x in range(250, 460)
                            for y in range(22, 50)), 200)

    def test_made_and_saved(self):
        first = [
            ("slide.new", {"layout": "titleOnly", "title": TEXT}),
            ("shape.insert", {"preset": "rect", "rect": [80, 200, 320, 160],
                              "text": "Umsatz"}),
            ("shape.fill", {"color": "#00C000"})]
        for kind in ("deckcraft", "pptx", "potx", "ppsx"):
            with self.subTest(kind):
                deck = self.path(f"a.{kind}")
                self.edit(deck, *first)
                info = json.loads(self.cli("info", deck))
                self.assertEqual(len(info["slides"]), 2)
                self.assertEqual(info["slides"][1]["title"], TEXT)
                self.assertIn("Umsatz", self.words(deck, 1))
                self.near(self.draw(deck, 1)[2](50, 110), (0, 192, 0))
        slides = self.in_file(self.path("a.pptx"), r"ppt/slides/slide\d+\.xml")
        self.assertEqual(len(slides), 2)
        text = "".join(slides.values())
        self.assertIn(TEXT, text)
        self.assertRegex(text, r'(?i)srgbClr val="00c000"')
        self.assertIn("presentationml.presentation.main+xml", "".join(
            self.in_file(self.path("a.pptx"),
                         r"\[Content_Types\]\.xml").values()))

    def test_changing_a_powerpoint_file(self):
        deck = self.path("a.pptx", pptx([
            [shape(2, (100, 100, 600, 100), f"Folie {i}")]
            for i in range(1, 5)]))
        out = self.path("b.pptx")
        self.edit(out, ("slide.go", {"index": 1}), ("slide.delete", {}),
                  ("slide.go", {"index": 0}),
                  ("insert.textBox", {"rect": [100, 300, 500, 60],
                                      "text": TEXT}),
                  start=("--in", deck))
        self.assertEqual(len(json.loads(self.cli("info", out))["slides"]), 3)
        self.assertIn(TEXT, self.words(out))
        said = "".join(self.words(out, i) for i in range(3))
        self.assertEqual(re.findall(r'"text": ?"(Folie \d)"', said)
                         or sorted(set(re.findall(r"Folie \d", said))),
                         ["Folie 1", "Folie 3", "Folie 4"])

    def test_as_pdf(self):
        deck, out = self.path("a.pptx", pptx([
            [shape(2, (100, 100, 700, 100), TEXT)],
            [shape(2, (100, 100, 600, 100), "Zweite Folie")]])), \
            self.path("a.pdf")
        self.cli("convert", deck, out)
        with open(out, "rb") as f:
            self.assertEqual(f.read(5), b"%PDF-")
        if shutil.which("pdftotext"):
            said = subprocess.run(["pdftotext", out, "-"], check=True,
                                  capture_output=True).stdout.decode()
            for text in (*TEXT.split(", "), "Zweite Folie"):
                self.assertIn(text, said)
            self.assertRegex(subprocess.run(
                ["pdfinfo", out], check=True, capture_output=True
            ).stdout.decode(), r"(?m)^Pages: +2$")

    def test_picture_and_table(self):
        picture = self.path("p.png", png(40, 30, (250, 160, 0)))
        deck = self.path("a.pptx")
        self.edit(deck, ("insert.picture", {"path": picture,
                                            "rect": [100, 100, 400, 300]}),
                  ("slide.new", {"layout": "blank"}),
                  ("insert.table", {"rows": 3, "cols": 4}))
        self.near(self.draw(deck)[2](150, 120), (250, 160, 0))
        self.assertIn(b"\x89PNG", b"".join(self.media(deck)))
        table = "".join(self.in_file(deck, r"ppt/slides/slide2\.xml").values())
        self.assertEqual(table.count("<a:tr "), 3)
        self.assertEqual(table.count("<a:gridCol "), 4)

    def media(self, deck):
        with zipfile.ZipFile(deck) as z:
            return [z.read(n)[:8] for n in z.namelist() if "/media/" in n]

    def test_damaged_files(self):
        whole = self.path("a.pptx", pptx([[shape(2, (9, 9, 99, 99), "x")]]))
        with open(whole, "rb") as f:
            data = f.read()
        self.cli("info", self.path("none.pptx"), fails=True)
        self.cli("info", self.path("e.pptx", b""), fails=True)
        self.cli("info", self.path("t.pptx", b"no presentation"), fails=True)
        dice = random.Random(1)
        for i in range(25):
            bad = bytearray(data)
            if i % 2:
                del bad[dice.randrange(len(bad)):]
            for _ in range(8):
                if bad:
                    bad[dice.randrange(len(bad))] = dice.randrange(256)
            r = subprocess.run([CLI, "info", self.path("d.pptx", bytes(bad))],
                               capture_output=True, timeout=60)
            self.assertIn(r.returncode, (0, 1), r.stderr[-500:])
            self.assertNotIn(b"panicked", r.stderr)


if __name__ == "__main__":
    if not CLI:
        sys.exit(__doc__)
    unittest.main()

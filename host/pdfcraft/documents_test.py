#!/usr/bin/env python3
"""PDF documents shown, searched, changed, filled in, signed, protected, saved
and read again by PdfCraft.

documents_test.py PDFCRAFT-CLI

The documents are made here, not by PdfCraft, and what it writes is looked at
with other PDF programs where this machine has them (poppler), so a mistake
PdfCraft makes both when writing and when reading does not go unseen.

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
import zipfile
import zlib

CLI = os.path.abspath(sys.argv.pop(1)) if len(sys.argv) > 1 else None
TEXT = "Grüße, Ωμέγα, Привет"


def pdf(pages, size=(300, 200), extra=()):
    """A PDF of PAGES, each the operators drawn on it; F1 is Helvetica."""
    objects = [b"<</Type/Catalog/Pages 2 0 R>>", None,
               b"<</Type/Font/Subtype/Type1/BaseFont/Helvetica"
               b"/Encoding/WinAnsiEncoding>>", *extra]
    kids = []
    for ops in pages:
        ops = ops.encode("cp1252") if isinstance(ops, str) else ops
        data = zlib.compress(ops)
        objects.append(b"<</Length %d/Filter/FlateDecode>>stream\n%s\nendstream"
                       % (len(data), data))
        objects.append(b"<</Type/Page/Parent 2 0 R/MediaBox[0 0 %d %d]"
                       b"/Resources<</Font<</F1 3 0 R>>>>/Contents %d 0 R>>"
                       % (*size, len(objects)))
        kids.append(b"%d 0 R" % len(objects))
    objects[1] = b"<</Type/Pages/Count %d/Kids[%s]>>" % (len(kids),
                                                         b" ".join(kids))
    out, places = bytearray(b"%PDF-1.7\n%\xe2\xe3\xcf\xd3\n"), []
    for n, body in enumerate(objects, 1):
        places.append(len(out))
        out += b"%d 0 obj\n%s\nendobj\n" % (n, body)
    start = len(out)
    out += b"xref\n0 %d\n0000000000 65535 f \n" % (len(places) + 1)
    for place in places:
        out += b"%010d 00000 n \n" % place
    out += (b"trailer\n<</Size %d/Root 1 0 R>>\nstartxref\n%d\n%%%%EOF\n"
            % (len(places) + 1, start))
    return bytes(out)


def line(text, x=30, y=150, size=14):
    return f"BT /F1 {size} Tf {x} {y} Td ({text}) Tj ET\n"


def pixels(png):
    """Width, height and rows of (r, g, b) of a PNG with 8 bits a channel."""
    assert png[:8] == b"\x89PNG\r\n\x1a\n"
    at, data = 8, b""
    while at < len(png):
        n, kind = struct.unpack(">I4s", png[at:at + 8])
        body = png[at + 8:at + 8 + n]
        if kind == b"IHDR":
            w, h, depth, colour = struct.unpack(">IIBB", body[:10])
            assert depth == 8 and colour in (2, 6), (depth, colour)
        elif kind == b"IDAT":
            data += body
        at += 12 + n
    data, step = zlib.decompress(data), 3 if colour == 2 else 4
    rows, last, at = [], bytearray(w * step), 0
    for _ in range(h):
        kind, row = data[at], bytearray(data[at + 1:at + 1 + w * step])
        at += 1 + w * step
        for i in range(len(row)):
            a = row[i - step] if i >= step else 0
            b = last[i]
            c = last[i - step] if i >= step else 0
            if kind == 1:
                p = a
            elif kind == 2:
                p = b
            elif kind == 3:
                p = (a + b) // 2
            elif kind == 4:
                e = a + b - c
                p = min((a, b, c), key=lambda v: abs(e - v))
            else:
                p = 0
            row[i] = (row[i] + p) & 255
        rows.append([tuple(row[x * step:x * step + 3]) for x in range(w)])
        last = row
    return w, h, rows


class Documents(unittest.TestCase):
    def setUp(self):
        self.dir = tempfile.mkdtemp(prefix="pdf-")
        self.addCleanup(shutil.rmtree, self.dir)

    def path(self, name, data=None):
        path = os.path.join(self.dir, name)
        if data is not None:
            with open(path, "wb") as f:
                f.write(data)
        return path

    def cli(self, *args, fails=False):
        r = subprocess.run([CLI, *map(str, args)], capture_output=True,
                           timeout=300)
        said = r.stdout + r.stderr
        self.assertGreaterEqual(r.returncode, 0, said[-2000:])
        self.assertLess(r.returncode, 128, said[-2000:])
        if fails:
            self.assertNotEqual(r.returncode, 0, said[-2000:])
        else:
            self.assertEqual(r.returncode, 0, said[-2000:])
        return r.stdout.decode("utf-8", "replace")

    def script(self, *steps, fails=False):
        path = self.path("steps.json", json.dumps(
            [{"tool": tool, "args": args} for tool, args in steps]).encode())
        return self.cli("run", "--script", path, fails=fails)

    def other(self, program, *args, fails=False):
        """What another program makes of a file; None where it is missing."""
        if not shutil.which(program):
            return None
        r = subprocess.run([program, *args], capture_output=True, timeout=120)
        self.assertEqual(r.returncode != 0, fails, r.stderr[-2000:])
        return r.stdout.decode("utf-8", "replace")

    def assertPages(self, path, count, *args):
        said = self.other("pdfinfo", *args, path)
        if said is not None:
            self.assertRegex(said, rf"(?m)^Pages: +{count}$")

    def assertSays(self, path, text, *args):
        said = self.other("pdftotext", "-layout", *args, path, "-")
        if said is not None:
            self.assertIn(text, said)

    def test_text_and_information(self):
        doc = self.path("a.pdf", pdf([line("Erste Seite, Gr\xfc\xdfe"),
                                      line("Second page")]))
        self.assertEqual(json.loads(self.cli("info", doc))["pages"], 2)
        text = self.cli("text", doc)
        self.assertIn("Erste Seite, Grüße", text)
        self.assertLess(text.index("Erste"), text.index("Second page"))
        self.assertNotIn("Erste", self.cli("text", doc, "--page", 2))

    def test_colours_and_places_of_a_page(self):
        doc = self.path("a.pdf", pdf([
            "1 0 0 rg 0 100 150 100 re f 0 0 1 rg 150 0 150 100 re f "
            "q 0 1 0 rg 1 0 0 1 200 150 cm 20 0 m 20 20 l -20 20 l -20 0 l h "
            "f Q"]))
        shot = self.path("a.png")
        self.cli("render", doc, "--page", 1, "--dpi", 72, "--out", shot)
        with open(shot, "rb") as f:
            w, h, rows = pixels(f.read())
        self.assertEqual((w, h), (300, 200))
        for (x, y), want in {(20, 20): (255, 0, 0), (280, 180): (0, 0, 255),
                             (20, 180): (255, 255, 255),
                             (280, 20): (255, 255, 255),
                             (200, 40): (0, 255, 0)}.items():
            for have, value in zip(rows[y][x], want):
                self.assertLessEqual(abs(have - value), 3, (x, y, rows[y][x]))

    def test_looks_as_in_another_reader(self):
        if not shutil.which("pdftoppm"):
            self.skipTest("no pdftoppm")
        doc = self.path("a.pdf", pdf([
            line("The quick brown fox", 20, 160, 24)
            + "0.2 0.4 0.8 rg 20 20 100 60 re f 3 w 0.8 0.1 0.1 RG "
              "150 20 m 200 120 250 -20 280 80 c S 0.9 g 140 90 60 40 re f"]))
        self.cli("render", doc, "--page", 1, "--dpi", 72, "--out",
                 self.path("a.png"))
        self.other("pdftoppm", "-r", "72", "-png", "-singlefile", doc,
                   self.path("b"))
        with open(self.path("a.png"), "rb") as f:
            w, h, ours = pixels(f.read())
        with open(self.path("b.png"), "rb") as f:
            self.assertEqual((w, h), (other := pixels(f.read()))[:2])
        off = sum(abs(a - b) for one, two in zip(ours, other[2])
                  for p, q in zip(one, two) for a, b in zip(p, q))
        self.assertLess(off / (w * h * 3), 6)

    def test_pages(self):
        a = self.path("a.pdf", pdf([line(f"Page A{i}") for i in range(1, 6)]))
        b = self.path("b.pdf", pdf([line("Page B1")]))
        out = self.path("out.pdf")
        self.cli("edit", a, "--out", out, "--delete", "2,4", "--move", "3:1",
                 "--rotate", "1:90", "--title", "Neuer Titel")
        self.assertEqual(re.findall(r"Page (\w+)", self.cli("text", out)),
                         ["A5", "A1", "A3"])
        self.assertPages(out, 3)
        said = self.other("pdfinfo", "-l", "1", out)
        if said is not None:
            self.assertRegex(said, r"rot: +90")
            self.assertRegex(said, r"Title: +Neuer Titel")
        both = self.path("both.pdf")
        self.cli("combine", b, a, "--out", both)
        self.assertPages(both, 6)
        self.assertEqual(re.findall(r"Page (\w+)", self.cli("text", both)),
                         ["B1", "A1", "A2", "A3", "A4", "A5"])
        self.cli("extract", both, "--pages", "6,2-3", "--out", out)
        self.assertEqual(re.findall(r"Page (\w+)", self.cli("text", out)),
                         ["A5", "A1", "A2"])
        parts = self.path("parts")
        os.mkdir(parts)
        self.cli("split", both, "--every", 4, "--out-dir", parts)
        files = sorted(os.listdir(parts))
        self.assertEqual(len(files), 2, files)
        self.assertPages(os.path.join(parts, files[0]), 4)
        self.assertPages(os.path.join(parts, files[1]), 2)

    def test_writing_on_a_page(self):
        doc = self.path("a.pdf", pdf([line("The old word is here")]))
        out = self.path("b.pdf")
        self.script(
            ("doc_open", {"path": doc}),
            ("text_replace", {"doc": 1, "find": "old", "replace": "new"}),
            ("page_add_text", {"doc": 1, "page": 1, "text": TEXT,
                               "at": [30, 100], "width": 250}),
            ("comment_add", {"doc": 1, "page": 1, "type": "highlight",
                             "find": "word", "contents": "Eine Notiz"}),
            ("doc_save", {"doc": 1, "path": out}))
        text = self.cli("text", out)
        self.assertIn("The new word is here", text)
        self.assertNotIn("old", text)
        for word in TEXT.split(", "):
            self.assertIn(word, text)
            self.assertSays(out, word)
        found = self.script(("doc_open", {"path": out}),
                            ("comment_list", {"doc": 1}))
        self.assertIn("Eine Notiz", found)

    def test_saving_keeps_what_was_there(self):
        doc = self.path("a.pdf", pdf([line("Bytes")]))
        with open(doc, "rb") as f:
            before = f.read()
        self.script(("doc_open", {"path": doc}),
                    ("page_rotate", {"doc": 1, "pages": [1], "degrees": 90}),
                    ("doc_save", {"doc": 1}))
        with open(doc, "rb") as f:
            after = f.read()
        self.assertEqual(after[:len(before)], before)
        self.assertGreater(len(after), len(before))

    def test_forms(self):
        doc = self.path("a.pdf", pdf([line("Form")]))
        out, filled = self.path("form.pdf"), self.path("filled.pdf")

        def field(kind, y, name, **more):
            return ("form_add_field", {"doc": 1, "page": 1, "type": kind,
                                       "rect": [30, y, 200, y + 18],
                                       "name": name, **more})

        self.script(("doc_open", {"path": doc}),
                    field("text", 60, "name"), field("checkbox", 90, "yes"),
                    field("combo", 120, "town", options=["Rom", "Oslo"]),
                    ("doc_save", {"doc": 1, "path": out}))
        self.script(("doc_open", {"path": out}),
                    ("form_fill", {"doc": 1, "values": {
                        "name": "Jörg Müller", "yes": True, "town": "Oslo"}}),
                    ("doc_save", {"doc": 1, "path": filled}))
        said = self.script(("doc_open", {"path": filled}),
                           ("form_fields", {"doc": 1}))
        self.assertIn("Jörg Müller", said)
        self.assertRegex(said, r'"value": ?"Oslo"')
        self.assertSays(filled, "Jörg Müller")

    def test_signatures(self):
        doc = self.path("a.pdf", pdf([line("I agree to pay 100 euros")]))
        for key in ("p256", "rsa2048"):
            with self.subTest(key=key):
                ident, out = self.path(f"{key}.p12"), self.path(f"{key}.pdf")
                self.script(
                    ("sign_id_create", {"name": "Test Person", "key": key,
                                        "password": "Secret-123",
                                        "path": ident}),
                    ("doc_open", {"path": doc}),
                    ("sign_document", {"doc": 1, "id": ident, "page": 1,
                                       "password": "Secret-123",
                                       "rect": [30, 120, 200, 170],
                                       "out": out}))
                said = self.script(("doc_open", {"path": out}),
                                   ("sign_list", {"doc": 1}))
                self.assertIn("Test Person", said)
                self.assertRegex(said, r'"status": ?"(valid|unknown)"')
                seen = self.other("pdfsig", "-nocert", out)
                if seen is not None:
                    self.assertIn("Signature is Valid", seen)
                # A byte of what was signed is another one: noticed.
                with open(out, "rb") as f:
                    data = bytearray(f.read())
                data[data.index(b"/MediaBox[0 0 300") + 14] = ord("4")
                bad = self.path("bad.pdf", bytes(data))
                said = self.script(("doc_open", {"path": bad}),
                                   ("sign_list", {"doc": 1}))
                self.assertRegex(said, r'"status": ?"invalid"')

    def test_passwords(self):
        doc = self.path("a.pdf", pdf([line("Only for you")]))
        out = self.path("b.pdf")
        self.script(("doc_open", {"path": doc}),
                    ("doc_protect", {"doc": 1, "open_password": "Geheim7"}),
                    ("doc_save", {"doc": 1, "path": out}))
        with open(out, "rb") as f:
            self.assertIn(b"/Encrypt", f.read())
        self.cli("info", out, fails=True)
        self.cli("info", out, "--password", "wrong", fails=True)
        self.cli("info", out, "--password", "Geheim7")
        self.other("pdfinfo", out, fails=True)
        self.assertSays(out, "Only for you", "-upw", "Geheim7")

    def test_many_pages(self):
        n = 2000
        doc = self.path("a.pdf", pdf([line(f"Page number {i + 1}")
                                      for i in range(n)]))
        self.assertEqual(json.loads(self.cli("info", doc))["pages"], n)
        self.assertIn(f"Page number {n}", self.cli("text", doc, "--page", n))
        shot = self.path("a.png")
        self.cli("render", doc, "--page", n, "--dpi", 36, "--out", shot)
        out = self.path("b.pdf")
        self.cli("edit", doc, "--out", out, "--delete", "1", "--full")
        self.assertPages(out, n - 1)

    def test_broken_files(self):
        whole = pdf([line(f"Page {i}") for i in range(4)])
        rng = random.Random(7)
        files = {"empty": b"", "noise": rng.randbytes(5000),
                 "half": whole[:len(whole) // 2],
                 "head": b"%PDF-1.7\n", "text": b"no PDF at all\n"}
        for i in range(12):
            data = bytearray(whole)
            for _ in range(20):
                data[rng.randrange(len(data))] = rng.randrange(256)
            files[f"flip{i}"] = bytes(data)
        folder = self.path("files")
        os.mkdir(folder)
        for name, data in files.items():
            self.path(f"files/{name}.pdf", data)
        report = self.path("report.json")
        r = subprocess.run([CLI, "check", folder, "--timeout", "60", "--json",
                            report], capture_output=True, timeout=300)
        self.assertIn(r.returncode, (0, 1), r.stderr[-1000:])
        with open(report) as f:
            said = f.read().lower()
        self.assertIn("flip11", said)
        for word in ("panic", "crash", "timeout", "signal"):
            self.assertNotRegex(said, rf'"(status|outcome|result)": ?"{word}')
        # The pages of a file cut off in the middle are found again.
        self.assertIn("Page 0", self.cli("text",
                                         self.path("files/half.pdf")))

    def test_other_formats(self):
        doc = self.path("a.pdf", pdf([line("For another program")]))
        word, small = self.path("a.docx"), self.path("small.pdf")
        self.script(("doc_open", {"path": doc}),
                    ("doc_export_office", {"doc": 1, "path": word}),
                    ("doc_optimize", {"doc": 1, "path": small}))
        with zipfile.ZipFile(word) as z:
            body = z.read("word/document.xml").decode()
        self.assertIn("For another program",
                      re.sub(r"<[^>]*>", "", body))
        self.assertSays(small, "For another program")

    def test_text_of_a_picture(self):
        if "not installed" in self.cli("run", "ocr_status"):
            self.skipTest("no models")
        page = self.path("a.pdf", pdf([line("Invoice 2026", 30, 120, 30)]))
        shot, scan = self.path("a.png"), self.path("scan.pdf")
        self.cli("render", page, "--page", 1, "--dpi", 150, "--out", shot)
        self.script(("doc_create", {"from": "images", "paths": [shot],
                                    "dpi": 150}),
                    ("doc_save", {"doc": 1, "path": scan}))
        self.assertNotIn("Invoice", self.cli("text", scan))
        out = self.path("read.pdf")
        self.script(("doc_open", {"path": scan}),
                    ("ocr_recognize", {"doc": 1}),
                    ("doc_save", {"doc": 1, "path": out}))
        self.assertIn("Invoice 2026", self.cli("text", out))
        self.assertSays(out, "Invoice 2026")


if __name__ == "__main__":
    if CLI is None:
        sys.exit(__doc__)
    unittest.main()

#!/usr/bin/env python3
"""Documents made, changed, saved and read again by WordCraft.

documents_test.py WORDCRAFT-CLI

The .docx files are looked at with nothing but a ZIP and an XML reader, and
one of them is made here, not by WordCraft, so a mistake WordCraft makes both
when writing and when reading does not go unseen.

Copyright (C) 2026 The LikeOS Project
"""

import base64
import json
import os
import re
import struct
import subprocess
import sys
import tempfile
import unittest
import zipfile
import zlib
from xml.etree import ElementTree

CLI = os.path.abspath(sys.argv.pop(1)) if len(sys.argv) > 1 else None
W = "{http://schemas.openxmlformats.org/wordprocessingml/2006/main}"
TEXT = "Grüße, Ωμέγα, Привет, 日本語, 🙂"


def png(width, height):
    def chunk(kind, data):
        body = kind + data
        return struct.pack(">I", len(data)) + body + struct.pack(">I", zlib.crc32(body))
    rows = b"".join(b"\0" + b"\x20\x60\xc0" * width for _ in range(height))
    return (b"\x89PNG\r\n\x1a\n"
            + chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0))
            + chunk(b"IDAT", zlib.compress(rows)) + chunk(b"IEND", b""))


def foreign_docx(path):
    """A small document with a header and a part WordCraft does not know."""
    ns = 'xmlns:w="http://schemas.openxmlformats.org/wordprocessingml/2006/main" ' \
         'xmlns:r="http://schemas.openxmlformats.org/officeDocument/2006/relationships"'
    ct = "application/vnd.openxmlformats-officedocument.wordprocessingml."
    rel = "http://schemas.openxmlformats.org/officeDocument/2006/relationships/"
    pkg = "http://schemas.openxmlformats.org/package/2006/"
    head = '<?xml version="1.0" encoding="UTF-8" standalone="yes"?>\n'
    parts = {
        "[Content_Types].xml": f'<Types xmlns="{pkg}content-types">'
            '<Default Extension="rels" ContentType="application/vnd.openxmlformats-package.relationships+xml"/>'
            '<Default Extension="xml" ContentType="application/xml"/>'
            f'<Override PartName="/word/document.xml" ContentType="{ct}document.main+xml"/>'
            f'<Override PartName="/word/header1.xml" ContentType="{ct}header+xml"/></Types>',
        "_rels/.rels": f'<Relationships xmlns="{pkg}relationships">'
            f'<Relationship Id="rId1" Type="{rel}officeDocument" Target="word/document.xml"/></Relationships>',
        "word/_rels/document.xml.rels": f'<Relationships xmlns="{pkg}relationships">'
            f'<Relationship Id="rId1" Type="{rel}header" Target="header1.xml"/>'
            f'<Relationship Id="rId2" Type="{rel}customXml" Target="../customXml/item1.xml"/></Relationships>',
        "word/header1.xml": f'<w:hdr {ns}><w:p><w:r><w:t>The header</w:t></w:r></w:p></w:hdr>',
        "customXml/item1.xml": '<likeos xmlns="urn:likeos:test">kept</likeos>',
        "word/document.xml": f'<w:document {ns}><w:body>'
            '<w:p><w:pPr><w:jc w:val="center"/></w:pPr><w:r><w:rPr><w:b/><w:color w:val="C00000"/></w:rPr>'
            '<w:t>Dear [NAME]</w:t></w:r></w:p>'
            '<w:tbl><w:tblPr><w:tblW w:w="0" w:type="auto"/></w:tblPr>'
            '<w:tblGrid><w:gridCol w:w="3000"/><w:gridCol w:w="3000"/></w:tblGrid>'
            '<w:tr><w:tc><w:p><w:r><w:t>left</w:t></w:r></w:p></w:tc>'
            '<w:tc><w:p><w:r><w:t>right</w:t></w:r></w:p></w:tc></w:tr></w:tbl>'
            '<w:p><w:r><w:t>The end.</w:t></w:r></w:p>'
            '<w:sectPr><w:headerReference w:type="default" r:id="rId1"/>'
            '<w:pgSz w:w="11906" w:h="16838"/>'
            '<w:pgMar w:top="1440" w:right="1440" w:bottom="1440" w:left="1440" '
            'w:header="708" w:footer="708" w:gutter="0"/></w:sectPr></w:body></w:document>',
    }
    with zipfile.ZipFile(path, "w", zipfile.ZIP_DEFLATED) as archive:
        for name, body in parts.items():
            archive.writestr(name, head + body)


class Documents(unittest.TestCase):
    def setUp(self):
        self.box = tempfile.TemporaryDirectory()
        self.addCleanup(self.box.cleanup)
        self.dir = self.box.name

    def path(self, name):
        return os.path.join(self.dir, name)

    def cli(self, *args, status=0):
        env = {"PATH": "/usr/bin:/bin", "HOME": self.dir, "LANG": "C.UTF-8"}
        done = subprocess.run([CLI, *args], env=env, cwd=self.dir, text=True,
                              capture_output=True, timeout=100)
        self.assertEqual(done.returncode, status, f"{args}\n{done.stdout}\n{done.stderr}")
        return done.stdout

    def run_commands(self, *commands, file=None, save=()):
        args = ["run"] + (["--file", file] if file else [])
        for command, params in commands:
            args += ["--cmd", f"{command}={json.dumps(params)}"]
        for name in save:
            args += ["--save", self.path(name)]
        return self.cli(*args)

    def body(self, name):
        """The parts of a .docx, every one of them well formed."""
        with zipfile.ZipFile(self.path(name)) as archive:
            self.assertIsNone(archive.testzip())
            parts = {n: archive.read(n) for n in archive.namelist()}
        for part, data in parts.items():
            if part.endswith((".xml", ".rels")):
                ElementTree.fromstring(data)
        for needed in ("[Content_Types].xml", "_rels/.rels", "word/document.xml"):
            self.assertIn(needed, parts)
        return parts, ElementTree.fromstring(parts["word/document.xml"])

    @staticmethod
    def words(root):
        return "".join(t.text or "" for t in root.iter(W + "t"))

    def test_a_new_document(self):
        self.run_commands(
            ("text.insert", {"text": TEXT + "\nSecond "}),
            ("format.bold", {"value": True}),
            ("text.insert", {"text": "bold"}),
            ("caret.docEnd", {}),
            ("insert.picture", {"data": base64.b64encode(png(40, 30)).decode()}),
            ("caret.docEnd", {}),
            ("insert.table", {"rows": 2, "cols": 3}),
            ("caret.docStart", {}),
            ("references.footnote", {"text": "A note."}),
            save=["new.docx"])
        parts, root = self.body("new.docx")
        self.assertIn(TEXT, self.words(root))
        self.assertIn("Second bold", self.words(root))
        bold = [self.words(r) for r in root.iter(W + "r")
                if r.find(f"{W}rPr/{W}b") is not None]
        self.assertIn("bold", "".join(bold))
        self.assertNotIn("Second", "".join(bold))
        table = next(root.iter(W + "tbl"))
        self.assertEqual([len(row.findall(W + "tc")) for row in table.findall(W + "tr")], [3, 3])
        self.assertTrue([n for n in parts if n.startswith("word/media/")])
        self.assertIn("A note.", self.words(ElementTree.fromstring(parts["word/footnotes.xml"])))
        self.assertIn(TEXT, self.cli("text", self.path("new.docx")))
        self.cli("validate", self.path("new.docx"))
        self.assertEqual(json.loads(self.cli("info", self.path("new.docx")))["pages"], 1)

    def test_a_document_from_elsewhere(self):
        letter = self.path("letter.docx")
        foreign_docx(letter)
        self.assertIn("Dear [NAME]", self.cli("text", letter))
        self.run_commands(
            ("edit.replaceAll", {"text": "[NAME]", "with": "Ångström"}),
            ("caret.docEnd", {}),
            ("text.insert", {"text": " Added."}),
            file=letter, save=["letter.docx"])
        parts, root = self.body("letter.docx")
        self.assertIn("Dear Ångström", self.words(root))
        self.assertIn("The end. Added.", self.words(root))
        first = next(root.iter(W + "p"))
        self.assertEqual(first.find(f"{W}pPr/{W}jc").get(W + "val"), "center")
        run = next(first.iter(W + "r")).find(W + "rPr")
        self.assertIsNotNone(run.find(W + "b"))
        self.assertEqual(run.find(W + "color").get(W + "val").upper(), "C00000")
        self.assertEqual([self.words(c) for c in root.iter(W + "tc")], ["left", "right"])
        headers = [d for n, d in parts.items() if re.match(r"word/header\d*\.xml", n)]
        self.assertIn(b"The header", b"".join(headers))
        self.assertIn(b"urn:likeos:test", b"".join(d for n, d in parts.items() if n.startswith("customXml/")))

    def test_tracked_changes_and_comments(self):
        self.run_commands(("text.insert", {"text": "Before."}), save=["draft.docx"])
        self.run_commands(
            ("review.trackChanges", {"value": True}),
            ("caret.docEnd", {}),
            ("text.insert", {"text": " After."}),
            ("select.all", {}),
            ("review.newComment", {"text": "Why?"}),
            file=self.path("draft.docx"), save=["tracked.docx"])
        parts, root = self.body("tracked.docx")
        self.assertIn(" After.", "".join(self.words(i) for i in root.iter(W + "ins")))
        self.assertIn(b"Why?", parts["word/comments.xml"])
        self.run_commands(("review.acceptAll", {}), file=self.path("tracked.docx"),
                          save=["accepted.docx"])
        _, root = self.body("accepted.docx")
        self.assertEqual(list(root.iter(W + "ins")), [])
        self.assertIn("Before. After.", self.words(root))

    def test_other_formats(self):
        self.run_commands(("text.insert", {"text": "Alpha äöü\nBeta"}), save=["a.docx"])
        for kind in ("odt", "rtf", "html", "md", "txt"):
            with self.subTest(kind):
                self.cli("convert", self.path("a.docx"), self.path("a." + kind))
                self.cli("convert", self.path("a." + kind), self.path(f"{kind}.docx"))
                text = self.words(self.body(f"{kind}.docx")[1])
                self.assertIn("Alpha äöü", text)
                self.assertIn("Beta", text)
        for kind, start in (("pdf", b"%PDF-"), ("png", b"\x89PNG")):
            self.cli("convert", "--strict", self.path("a.docx"), self.path("a." + kind))
            with open(self.path("a." + kind), "rb") as f:
                data = f.read()
            self.assertTrue(data.startswith(start))
            self.assertGreater(len(data), 1000)

    def test_a_broken_document(self):
        with open(self.path("broken.docx"), "wb") as f:
            f.write(b"PK\x03\x04 this is no document")
        self.cli("convert", self.path("broken.docx"), self.path("out.docx"), status=1)
        self.assertFalse(os.path.exists(self.path("out.docx")))


if __name__ == "__main__":
    if CLI is None:
        sys.exit(__doc__)
    unittest.main()

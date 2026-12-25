#!/usr/bin/env python3
"""Workbooks made, calculated, changed, saved and read again by GridCraft.

workbooks_test.py GRIDCRAFT-CLI

The .xlsx files are looked at with nothing but a ZIP and an XML reader, and
one .xlsx and one .ods are made here, not by GridCraft, so a mistake GridCraft
makes both when writing and when reading does not go unseen.

Copyright (C) 2026 The LikeOS Project
"""

import csv
import json
import os
import subprocess
import sys
import tempfile
import unittest
import zipfile
from xml.etree import ElementTree

CLI = os.path.abspath(sys.argv.pop(1)) if len(sys.argv) > 1 else None
MAIN = "http://schemas.openxmlformats.org/spreadsheetml/2006/main"
S = "{" + MAIN + "}"
TEXT = "Grüße, Ωμέγα, Привет, 日本語, 🙂"
HEAD = '<?xml version="1.0" encoding="UTF-8" standalone="yes"?>\n'


def foreign_xlsx(path):
    """Prices with a formula whose stored result is wrong on purpose, a style,
    a second sheet and a part GridCraft does not know."""
    ct = "application/vnd.openxmlformats-officedocument.spreadsheetml."
    rel = "http://schemas.openxmlformats.org/officeDocument/2006/relationships"
    pkg = "http://schemas.openxmlformats.org/package/2006/"
    parts = {
        "[Content_Types].xml": f'<Types xmlns="{pkg}content-types">'
            '<Default Extension="rels" ContentType="application/vnd.openxmlformats-package.relationships+xml"/>'
            '<Default Extension="xml" ContentType="application/xml"/>'
            f'<Override PartName="/xl/workbook.xml" ContentType="{ct}sheet.main+xml"/>'
            f'<Override PartName="/xl/worksheets/sheet1.xml" ContentType="{ct}worksheet+xml"/>'
            f'<Override PartName="/xl/worksheets/sheet2.xml" ContentType="{ct}worksheet+xml"/>'
            f'<Override PartName="/xl/styles.xml" ContentType="{ct}styles+xml"/>'
            f'<Override PartName="/xl/sharedStrings.xml" ContentType="{ct}sharedStrings+xml"/></Types>',
        "_rels/.rels": f'<Relationships xmlns="{pkg}relationships">'
            f'<Relationship Id="rId1" Type="{rel}/officeDocument" Target="xl/workbook.xml"/></Relationships>',
        "xl/workbook.xml": f'<workbook xmlns="{MAIN}" xmlns:r="{rel}"><sheets>'
            '<sheet name="Prices" sheetId="1" r:id="rId1"/><sheet name="Größen" sheetId="2" r:id="rId2"/></sheets>'
            '<definedNames><definedName name="Rate">Größen!$B$1</definedName></definedNames></workbook>',
        "xl/_rels/workbook.xml.rels": f'<Relationships xmlns="{pkg}relationships">'
            f'<Relationship Id="rId1" Type="{rel}/worksheet" Target="worksheets/sheet1.xml"/>'
            f'<Relationship Id="rId2" Type="{rel}/worksheet" Target="worksheets/sheet2.xml"/>'
            f'<Relationship Id="rId3" Type="{rel}/styles" Target="styles.xml"/>'
            f'<Relationship Id="rId4" Type="{rel}/sharedStrings" Target="sharedStrings.xml"/>'
            f'<Relationship Id="rId5" Type="{rel}/customXml" Target="../customXml/item1.xml"/></Relationships>',
        "xl/sharedStrings.xml": f'<sst xmlns="{MAIN}" count="2" uniqueCount="2">'
            '<si><t>Äpfel</t></si><si><t>Total</t></si></sst>',
        "xl/styles.xml": f'<styleSheet xmlns="{MAIN}">'
            '<fonts count="2"><font><sz val="11"/><name val="Calibri"/></font>'
            '<font><b/><sz val="14"/><color rgb="FFC00000"/><name val="Arial"/></font></fonts>'
            '<fills count="2"><fill><patternFill patternType="none"/></fill>'
            '<fill><patternFill patternType="gray125"/></fill></fills>'
            '<borders count="1"><border><left/><right/><top/><bottom/><diagonal/></border></borders>'
            '<cellStyleXfs count="1"><xf numFmtId="0" fontId="0" fillId="0" borderId="0"/></cellStyleXfs>'
            '<cellXfs count="2"><xf numFmtId="0" fontId="0" fillId="0" borderId="0" xfId="0"/>'
            '<xf numFmtId="4" fontId="1" fillId="0" borderId="0" xfId="0" applyNumberFormat="1" applyFont="1"/></cellXfs>'
            '</styleSheet>',
        "xl/worksheets/sheet1.xml": f'<worksheet xmlns="{MAIN}"><sheetData>'
            '<row r="1"><c r="A1" t="s"><v>0</v></c><c r="B1"><v>12.5</v></c></row>'
            '<row r="2"><c r="A2" t="inlineStr"><is><t>Birnen</t></is></c><c r="B2"><v>7.5</v></c></row>'
            '<row r="3"><c r="A3" t="s"><v>1</v></c>'
            '<c r="B3" s="1"><f>SUM(B1:B2)*Rate</f><v>1</v></c></row>'
            '</sheetData></worksheet>',
        "xl/worksheets/sheet2.xml": f'<worksheet xmlns="{MAIN}"><sheetData>'
            '<row r="1"><c r="A1" t="inlineStr"><is><t>Rate</t></is></c><c r="B1"><v>2</v></c></row>'
            '</sheetData></worksheet>',
        "customXml/item1.xml": '<likeos xmlns="urn:likeos:test">kept</likeos>',
    }
    with zipfile.ZipFile(path, "w", zipfile.ZIP_DEFLATED) as archive:
        for name, body in parts.items():
            archive.writestr(name, HEAD + body)


def foreign_ods(path):
    ns = "urn:oasis:names:tc:opendocument:xmlns:"
    kind = "application/vnd.oasis.opendocument.spreadsheet"
    with zipfile.ZipFile(path, "w", zipfile.ZIP_DEFLATED) as archive:
        archive.writestr("mimetype", kind, zipfile.ZIP_STORED)
        archive.writestr("META-INF/manifest.xml", HEAD +
            f'<manifest:manifest xmlns:manifest="{ns}manifest:1.0">'
            f'<manifest:file-entry manifest:full-path="/" manifest:media-type="{kind}"/>'
            '<manifest:file-entry manifest:full-path="content.xml" manifest:media-type="text/xml"/>'
            '</manifest:manifest>')
        archive.writestr("content.xml", HEAD +
            f'<office:document-content xmlns:office="{ns}office:1.0" xmlns:table="{ns}table:1.0" '
            f'xmlns:text="{ns}text:1.0"><office:body><office:spreadsheet><table:table table:name="Data">'
            '<table:table-row><table:table-cell office:value-type="string"><text:p>Käse</text:p></table:table-cell>'
            '<table:table-cell office:value-type="float" office:value="3.25"><text:p>3,25</text:p></table:table-cell>'
            '</table:table-row></table:table></office:spreadsheet></office:body></office:document-content>')


class Workbooks(unittest.TestCase):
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

    def run_commands(self, *commands, file=None, save):
        args = ["run", "--quiet"] + (["--in", self.path(file)] if file else [])
        for command, params in commands:
            args += ["--cmd", f"{command}={json.dumps(params)}"]
        return self.cli(*args, "--out", self.path(save))

    def cat(self, name, cells, *more):
        return self.cli("cat", self.path(name), "--range", cells, "--csv", *more).strip()

    def parts(self, name):
        """The parts of an .xlsx, every one of them well formed."""
        with zipfile.ZipFile(self.path(name)) as archive:
            self.assertIsNone(archive.testzip())
            parts = {n: archive.read(n) for n in archive.namelist()}
        for part, data in parts.items():
            if part.endswith((".xml", ".rels")):
                ElementTree.fromstring(data)
        for needed in ("[Content_Types].xml", "_rels/.rels", "xl/workbook.xml"):
            self.assertIn(needed, parts)
        return parts

    @staticmethod
    def cells(parts, sheet=1):
        """What a sheet stores: {cell: (value, formula, style number)}."""
        strings = []
        if "xl/sharedStrings.xml" in parts:
            for item in ElementTree.fromstring(parts["xl/sharedStrings.xml"]):
                strings.append("".join(t.text or "" for t in item.iter(S + "t")))
        found = {}
        for c in ElementTree.fromstring(parts[f"xl/worksheets/sheet{sheet}.xml"]).iter(S + "c"):
            v, f, kind = c.find(S + "v"), c.find(S + "f"), c.get("t", "n")
            value = v.text if v is not None else None
            if kind == "s":
                value = strings[int(value)]
            elif kind == "inlineStr":
                value = "".join(t.text or "" for t in c.iter(S + "t"))
            elif kind == "n" and value is not None:
                value = float(value)
            found[c.get("r")] = (value, f.text if f is not None else None, int(c.get("s", 0)))
        return found

    @staticmethod
    def font(parts, style):
        styles = ElementTree.fromstring(parts["xl/styles.xml"])
        xf = styles.find(S + "cellXfs")[style]
        return styles.find(S + "fonts")[int(xf.get("fontId"))]

    def test_a_new_workbook(self):
        self.run_commands(
            ("range.setValues", {"range": "A1", "values": [[TEXT, "Sales"], ["Jan", 10], ["Feb", 32.5]]}),
            ("cell.set", {"cell": "B4", "input": "=SUM(B2:B3)"}),
            ("home.bold", {"range": "B4"}),
            ("insert.chart", {"range": "A1:B3"}),
            save="new.xlsx")
        parts = self.parts("new.xlsx")
        cells = self.cells(parts)
        self.assertEqual(cells["A1"][0], TEXT)
        self.assertEqual(cells["B4"][:2], (42.5, "SUM(B2:B3)"))
        self.assertIsNotNone(self.font(parts, cells["B4"][2]).find(S + "b"))
        self.assertIsNone(self.font(parts, cells["B2"][2]).find(S + "b"))
        self.assertTrue([n for n in parts if n.startswith("xl/charts/chart")])
        self.assertEqual(self.cat("new.xlsx", "A1:B4").splitlines()[-1], ",42.5")
        self.cli("check", self.path("new.xlsx"))

    def test_a_workbook_from_elsewhere(self):
        foreign_xlsx(self.path("prices.xlsx"))
        self.run_commands(("cell.set", {"cell": "B1", "input": "22.5"}),
                          file="prices.xlsx", save="prices.xlsx")
        parts = self.parts("prices.xlsx")
        cells = self.cells(parts)
        self.assertEqual([cells[c][0] for c in ("A1", "A2", "A3")], ["Äpfel", "Birnen", "Total"])
        self.assertEqual(cells["B3"][:2], (60.0, "SUM(B1:B2)*Rate"))
        font = self.font(parts, cells["B3"][2])
        self.assertIsNotNone(font.find(S + "b"))
        self.assertEqual(font.find(S + "sz").get("val"), "14")
        self.assertEqual(font.find(S + "color").get("rgb"), "FFC00000")
        self.assertEqual(self.cells(parts, 2)["B1"][0], 2.0)
        self.assertIn("Größen".encode(), parts["xl/workbook.xml"])
        self.assertIn(b"urn:likeos:test", b"".join(d for n, d in parts.items() if n.startswith("customXml/")))

    def test_an_opendocument_sheet(self):
        foreign_ods(self.path("cheese.ods"))
        self.cli("convert", self.path("cheese.ods"), self.path("cheese.xlsx"))
        cells = self.cells(self.parts("cheese.xlsx"))
        self.assertEqual((cells["A1"][0], cells["B1"][0]), ("Käse", 3.25))

    def test_formulas(self):
        for formula, result in (
                ("=SUM(1,2,3)", "6"), ('=TEXT(1234.5,"#,##0.00")', "1,234.50"),
                ("=ROUND(STDEV.S({2,4,4,4,5,5,7,9}),6)", "2.13809"),
                ("=DAY(EOMONTH(DATE(2028,2,1),0))", "29"),
                ('=XLOOKUP("b",{"a","b"},{1,2})', "2"),
                ("=LET(x,3,x^2)", "9"), ("=ROUND(PMT(0.05/12,360,-100000),2)", "536.82"),
                ("=1/0", "#DIV/0!"), ('=UPPER("grüße")', "GRÜSSE")):
            with self.subTest(formula):
                have = self.cli("eval", formula).strip()
                if formula.startswith("=UPPER"):
                    self.assertIn(have, (result, "GRÜßE"))
                else:
                    self.assertEqual(have, result)

    def test_other_formats(self):
        rows = [["name", "n"], ["a, \"b\"", "1.5"], ["ü", "-2"]]
        with open(self.path("in.csv"), "w", encoding="utf-8", newline="") as f:
            csv.writer(f).writerows(rows)
        self.cli("convert", self.path("in.csv"), self.path("a.xlsx"))
        cells = self.cells(self.parts("a.xlsx"))
        self.assertEqual((cells["A2"][0], cells["B2"][0]), ("a, \"b\"", 1.5))
        for kind in ("csv", "tsv", "json"):
            with self.subTest(kind):
                self.cli("convert", self.path("a.xlsx"), self.path("b." + kind))
                self.cli("convert", self.path("b." + kind), self.path(kind + ".xlsx"))
                again = self.cells(self.parts(kind + ".xlsx"))
                self.assertEqual({c: v[0] for c, v in again.items()}, {c: v[0] for c, v in cells.items()})
        with open(self.path("b.csv"), encoding="utf-8-sig", newline="") as f:
            self.assertEqual(list(csv.reader(f)), rows)
        for kind, start in (("pdf", b"%PDF-"), ("html", b"<")):
            self.cli("convert", self.path("a.xlsx"), self.path("a." + kind))
            with open(self.path("a." + kind), "rb") as f:
                data = f.read()
            self.assertTrue(data.lstrip(b"\xef\xbb\xbf").startswith(start))
            self.assertGreater(len(data), 300)

    def test_a_large_workbook(self):
        with open(self.path("big.csv"), "w", encoding="ascii") as f:
            f.writelines(f"{i},{i * 2},x{i % 7}\n" for i in range(1, 50001))
        self.run_commands(("cell.set", {"cell": "D1", "input": '=SUMIF(C1:C50000,"x3",B1:B50000)'}),
                          file="big.csv", save="big.xlsx")
        value = self.cells(self.parts("big.xlsx"))["D1"][0]
        self.assertEqual(value, sum(i * 2 for i in range(1, 50001) if i % 7 == 3))

    def test_a_broken_workbook(self):
        with open(self.path("broken.xlsx"), "wb") as f:
            f.write(b"PK\x03\x04 this is no workbook")
        self.cli("convert", self.path("broken.xlsx"), self.path("out.xlsx"), status=1)
        self.assertFalse(os.path.exists(self.path("out.xlsx")))


if __name__ == "__main__":
    if CLI is None:
        sys.exit(__doc__)
    unittest.main()

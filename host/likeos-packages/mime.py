#!/usr/bin/env python3
"""
mime.py DIR - what GLib takes package files for

Writes a few files into DIR and asks GLib, with the MIME database of
XDG_DATA_DIRS, for their type: by the name and, without a telling one, by the
contents.

Copyright (C) 2026 The LikeOS Project
"""

import io
import sys
import zipfile

from gi.repository import Gio

PACKAGE = "application/x-likeos-package"


def archive(*names):
    b = io.BytesIO()
    with zipfile.ZipFile(b, "w") as z:
        for n in names:
            z.writestr(n, "{}\n")
    return b.getvalue()


cases = [
    ("a.lpkg", archive("manifest.json", "checksums"), PACKAGE),
    ("download", archive("manifest.json", "checksums"), PACKAGE),
    ("broken.lpkg", b"hello\n", PACKAGE),
    ("other", archive("checksums", "manifest.json"), "application/zip"),
    ("longer", archive("manifest.json5"), "application/zip"),
    ("b.zip", archive("a"), "application/zip"),
]
bad = 0
for name, data, want in cases:
    path = sys.argv[1] + "/" + name
    with open(path, "wb") as f:
        f.write(data)
    got = Gio.File.new_for_path(path).query_info(
        "standard::content-type", 0, None).get_content_type()
    if got != want:
        bad += 1
        print("FAIL %s: %s, not %s" % (name, got, want))
print("mime.py: %d of %d passed" % (len(cases) - bad, len(cases)))
sys.exit(bad != 0)

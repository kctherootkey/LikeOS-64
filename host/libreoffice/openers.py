#!/usr/bin/env python3
# Which program opens a document, for every combination of the office packages
# that can be installed.  Part of host/test-libreoffice.sh.
#
#   openers.py WORK          both lists of default programs: the image's, and
#                            that of an image from before LibreOffice
#   openers.py --ask DIR     (itself) one line "type<TAB>desktop entry" for the
#                            types on standard input, as GLib answers
#
# The desktop entries are the packages' own.  mimeinfo.cache is written as the
# package manager does it: the entries of a type in byte order.
#
# Copyright (C) 2026 The LikeOS Project

import itertools
import os
import re
import subprocess
import sys

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "../..")
CRAFT = {n: "ai.storyteller.%s.desktop" % n
         for n in ("wordcraft", "gridcraft", "deckcraft", "vectorcraft")}
PDFCRAFT = "ai.storyteller.pdfcraft.desktop"
OFFICE = ["libreoffice-%s.desktop" % n for n in
          ("startcenter", "writer", "calc", "impress", "draw", "base",
           "math")]
EDITOR, BROWSER = "org.xfce.mousepad.desktop", "chromium.desktop"
VIEWER = "likeos-imageviewer.desktop"
ZIP = "likeos-archiver.desktop"

W, C, I, D = ("libreoffice-%s.desktop" % n
              for n in ("writer", "calc", "impress", "draw"))
B, M = "libreoffice-base.desktop", "libreoffice-math.desktop"
# By the ending of the file: the Craft program, LibreOffice's.
FILES = {
    "docx docm dotx dotm doc dot odt rtf": ("wordcraft", W),
    "ott fodt": ("wordcraft", W),
    "odm oth wpd wps hwp abw fb2 sxw stw lwp pages cwk": (None, W),
    "xlsx xlsm xltx xltm xlsb xls ods slk": ("gridcraft", C),
    "ots fods sxc stc dbf numbers gnumeric parquet wb2 123": (None, C),
    "pptx potx ppsx ppt pps": ("deckcraft", I),
    "pptm potm ppsm odp otp fodp sxi sldx": (None, I),
    "odg otg fodg sxd vsd vsdx vsdm vstx vssx cdr pmd qxd wpg": (None, D),
    "svg svgz emf wmf dxf": ("vectorcraft", D),
    "odb": (None, B),
    "odf mml sxm": (None, M),
    "oxt": (None, OFFICE[0]),
}
# What stays with the program it has, whatever is installed.
KEPT = {
    "txt log c csv md": EDITOR,
    "html xhtml": BROWSER,
    "pdf": BROWSER,
    "png jpg gif bmp tif webp": VIEWER,
}
# An older image knows these only by what the desktop entries claim: the one of
# WordCraft does not name the first two, and Works files are in both Writer's and
# Calc's, which open each other's documents.
OLD = {"ott": W, "fodt": W, "wps": C}


def types_of(entry):
    with open(entry, encoding="utf-8") as f:
        return [t for t in re.search(r"^MimeType=(.*)$", f.read(),
                                     re.M)[1].split(";") if t]


def package_entry(name):
    if name in OFFICE:
        return os.path.join(ROOT, "packages/libreoffice", name)
    return os.path.join(ROOT, "packages", name.split(".")[2], name)


def ask():
    import gi
    gi.require_version("Gio", "2.0")
    from gi.repository import Gio
    for line in sys.stdin:
        app = Gio.AppInfo.get_default_for_type(line.strip(), False)
        print("%s\t%s" % (line.strip(), app.get_id() if app else ""))


def guess(names):
    """The types of files by their names, from the image's MIME database."""
    code = ("import sys, gi; gi.require_version('Gio', '2.0');"
            "from gi.repository import Gio\n"
            "for n in sys.stdin.read().split():"
            " print(Gio.content_type_guess('a.' + n, None)[0])")
    env = dict(os.environ, XDG_DATA_HOME="/nonexistent",
               XDG_DATA_DIRS=mime_dir())
    out = subprocess.run([sys.executable, "-c", code], env=env, text=True,
                         input="\n".join(names), stdout=subprocess.PIPE,
                         check=True).stdout.split("\n")
    return dict(zip(names, out))


def mime_dir():
    for d in "build/ext4_staging", "build/xorg-sysroot":
        d = os.path.join(ROOT, d, "usr/share")
        if os.path.exists(d + "/mime/mime.cache"):
            return os.path.abspath(d)
    sys.exit("no MIME database in build/")


class System:
    """The desktop entries of an image with some packages."""

    def __init__(self, top, old):
        self.top = top
        self.apps = os.path.join(top, "share/applications")
        self.bin = os.path.join(top, "bin")
        for d in self.apps, self.bin, top + "/home":
            os.makedirs(d, exist_ok=True)
        # The MIME database alone: beside it are the desktop entries and the
        # defaults of the image that was built last.
        os.makedirs(top + "/database")
        os.symlink(mime_dir() + "/mime", top + "/database/mime")
        with open(os.path.join(ROOT, "res/xorg/applications/mimeapps.list"),
                  encoding="utf-8") as f:
            text = f.read()
        if old:
            text = "".join(line for line in text.splitlines(True)
                           if "libreoffice" not in line and
                           not line.startswith("text/tab-separated"))
        with open(self.apps + "/mimeapps.list", "w", encoding="utf-8") as f:
            f.write(text)
        self.fixed = {EDITOR: ["text/plain"], ZIP: ["application/zip"],
                      BROWSER: ["text/html", "application/xhtml+xml"],
                      VIEWER: types_of(os.path.join(
                          ROOT, "user/bin/shell/likeos-imageviewer/data",
                          VIEWER))}
        for name, types in self.fixed.items():
            self.program(name)
            with open(os.path.join(self.apps, name), "w") as f:
                f.write("[Desktop Entry]\nType=Application\nName=x\n"
                        "Exec=%s %%F\nMimeType=%s;\n" %
                        (name, ";".join(types)))

    def program(self, name):
        path = os.path.join(self.bin, name)
        with open(path, "w") as f:
            f.write("#!/bin/sh\n")
        os.chmod(path, 0o755)

    def install(self, entries):
        for name in os.listdir(self.apps):
            if name.startswith(("ai.", "libreoffice")):
                os.unlink(os.path.join(self.apps, name))
        claims = {}
        for name, types in self.fixed.items():
            for t in types:
                claims.setdefault(t, set()).add(name)
        for name in entries:
            with open(package_entry(name), encoding="utf-8") as f:
                text = f.read()
            program = re.search(r"^TryExec=(.*)$", text, re.M)[1]
            self.program(program)
            with open(os.path.join(self.apps, name), "w",
                      encoding="utf-8") as f:
                f.write(text)
            for t in types_of(package_entry(name)):
                claims.setdefault(t, set()).add(name)
        with open(self.apps + "/mimeinfo.cache", "w") as f:
            f.write("[MIME Cache]\n")
            for t in sorted(claims):
                f.write("%s=%s;\n" % (t, ";".join(sorted(claims[t]))))

    def default(self, types):
        env = dict(os.environ, PATH=self.bin + ":" + os.environ["PATH"],
                   HOME=self.top + "/home", XDG_CONFIG_HOME=self.top + "/home",
                   XDG_DATA_HOME=self.top + "/home", LC_ALL="C.UTF-8",
                   XDG_CONFIG_DIRS="/nonexistent", XDG_CURRENT_DESKTOP="",
                   XDG_DATA_DIRS=self.top + "/share:" + self.top + "/database")
        out = subprocess.run([sys.executable, __file__, "--ask"], env=env,
                             input="\n".join(types), text=True, check=True,
                             stdout=subprocess.PIPE).stdout
        return dict(line.split("\t") for line in out.splitlines())


def main(work):
    bad = 0

    def fail(text):
        nonlocal bad
        bad += 1
        print(text)

    endings = " ".join(list(FILES) + list(KEPT) + ["tsv"]).split()
    kind = guess(endings)
    claimed = {t: n for n in reversed(OFFICE)
               for t in types_of(package_entry(n))}
    listed = {}
    with open(os.path.join(ROOT, "res/xorg/applications/mimeapps.list"),
              encoding="utf-8") as f:
        for line in f:
            if re.match(r"[^#\[\s][^=]*=", line):
                t, names = line.strip().split("=", 1)
                if t in listed:
                    fail("%s is in mimeapps.list twice" % t)
                listed[t] = [n for n in names.split(";") if n]
    for t in claimed:
        if t not in listed:
            fail("mimeapps.list has no line for %s" % t)
    # Of a type with several names GLib takes the programs of one of them only:
    # another name in LibreOffice's entries would hide the Craft programs from
    # "Open With", and on an older image take the type away from them.
    with open(mime_dir() + "/mime/aliases", encoding="utf-8") as f:
        alias = dict(line.split() for line in f)
    crafts = {t for n in CRAFT.values() for t in types_of(package_entry(n))}
    for t in claimed:
        if t in alias and t not in crafts:
            fail("%s is another name for %s" % (t, alias[t]))
    # What is under "Open With" only.
    kept = {kind[e] for g in KEPT for e in g.split()} | {kind["tsv"]}
    for t in sorted(set(claimed) - kept):
        if not listed.get(t, [""])[-1].startswith("libreoffice-"):
            fail("%s: LibreOffice is not what is left in mimeapps.list" % t)
    for e in " ".join(FILES).split():
        if kind[e] not in claimed:
            fail(".%s is %s, which LibreOffice does not claim"
                 % (e, kind[e]))
    print("%d types, %d endings" % (len(claimed), len(endings)))

    asked = sorted(set(claimed) | set(kind.values()))
    names = list(CRAFT) + ["libreoffice"]
    for old in False, True:
        system = System(os.path.join(work, "old" if old else "new"), old)
        for on in itertools.product((False, True), repeat=len(names)):
            have = {n for n, y in zip(names, on) if y}
            office = "libreoffice" in have
            system.install([CRAFT[n] for n in have - {"libreoffice"}] +
                           (OFFICE if office else []))
            got = system.default(asked)
            what = "%s with %s" % ("an older image" if old else "the image",
                                   ", ".join(sorted(have)) or "nothing")
            for group, (craft, mine) in FILES.items():
                for e in group.split():
                    if craft in have and not (old and e in OLD):
                        want = CRAFT[craft]
                    elif office:
                        want = OLD.get(e, mine) if old else mine
                    else:
                        continue
                    if got[kind[e]] != want:
                        fail("%s: .%s (%s) opens in %s, not in %s" % (
                            what, e, kind[e], got[kind[e]] or "nothing",
                            want))
            for group, want in KEPT.items():
                for e in group.split():
                    if got[kind[e]] != want:
                        fail("%s: .%s (%s) opens in %s, not in %s" % (
                            what, e, kind[e], got[kind[e]] or "nothing",
                            want))
            if not old:
                want = CRAFT["gridcraft"] if "gridcraft" in have else EDITOR
                if got[kind["tsv"]] != want:
                    fail("%s: .tsv opens in %s" % (what, got[kind["tsv"]]))
                # The other names of these types follow the same rule.
                for t in claimed:
                    if t in kept or not office:
                        continue
                    want = next(n for n in listed[t]
                                if n in OFFICE or n in
                                [CRAFT[c] for c in have if c in CRAFT])
                    if got[t] != want:
                        fail("%s: %s opens in %s" % (what, t, got[t]))
        # PdfCraft before the browser, LibreOffice or not.
        system.install(OFFICE + [PDFCRAFT])
        if system.default([kind["pdf"]])[kind["pdf"]] != PDFCRAFT:
            fail("PDF does not open in PdfCraft")
    return 1 if bad else 0


if __name__ == "__main__":
    if sys.argv[1] == "--ask":
        ask()
    else:
        sys.exit(main(sys.argv[1]))

#!/usr/bin/env python3
# The LibreOffice package on a system: installed, updated and removed by
# likepkg itself.  Part of host/test-libreoffice.sh.
#
#   install.py WORK LIKEPKG
#
# The package is made of packages/libreoffice with its own recipe; in the place
# of the compiled LibreOffice, which takes hours to make, stand a few small
# files.  Run by fakeroot, so that likepkg has several accounts to serve.
#
# Copyright (C) 2026 The LikeOS Project

import json
import os
import shutil
import subprocess
import sys

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "../.."))
ID = "org.libreoffice.libreoffice"
APPS = ["startcenter", "writer", "calc", "impress", "draw", "base", "math"]
COMMANDS = ["libreoffice", "soffice", "lowriter", "localc", "loimpress",
            "lodraw", "lobase", "lomath"]
SIZES = [16, 22, 24, 32, 48, 64, 96, 128, 256]
DOCUMENTS = ["application-vnd.oasis.opendocument." + n
             for n in ("base", "formula", "graphics")]


def need(ok, text):
    if not ok:
        sys.exit(text)


def run(*cmd, **more):
    p = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                       text=True, **more)
    need(p.returncode == 0, "%s\n%s" % (" ".join(cmd), p.stdout))
    return p.stdout


def write(path, text, mode=0o644):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w", encoding="utf-8") as f:
        f.write(text)
    os.chmod(path, mode)


class Test:
    def __init__(self, work, likepkg):
        self.work, self.likepkg = work, likepkg
        self.root = work + "/root"
        self.out = work + "/out"
        self.key = work + "/keys/likeos.pub"
        os.environ["LIKEPKG_SIGNING_DIR"] = work + "/signing"
        os.makedirs(self.out)
        os.makedirs(work + "/keys")
        self.tool("keygen", self.key)

    def tool(self, *args):
        return run(sys.executable, "-B", ROOT + "/host/lpkg-build.py", *args)

    def package(self, revision):
        """The package with this revision, in the repository."""
        recipes = self.work + "/recipes"
        shutil.rmtree(recipes, ignore_errors=True)
        shutil.copytree(ROOT + "/packages/libreoffice",
                        recipes + "/libreoffice")
        with open(recipes + "/libreoffice/recipe.json",
                  encoding="utf-8") as f:
            text = f.read()
        need("overlay:libreoffice-package/" in text, "another tree")
        r = json.loads(text.replace("overlay:libreoffice-package/", "tree/"))
        r["version"] = "%s-%d" % (r["version"].split("-")[0], revision)
        # Nothing in it is a program.
        r["dependencies"] = []
        write(recipes + "/libreoffice/recipe.json", json.dumps(r))
        tree = recipes + "/libreoffice/tree/"
        for name in COMMANDS:
            write(tree + "bin/" + name, "#!/bin/sh\n", 0o755)
        for name in ("program/soffice", "share/config/x.txt", "presets/x.txt",
                     "help/x.xsl",
                     "readmes/README_en-US", "LICENSE", "LICENSE.html",
                     "CREDITS.fodt", "NOTICE"):
            write(tree + name, "revision %d\n" % revision)
        self.tool("build", recipes + "/libreoffice", "--out", self.out,
                  "--work", self.work + "/build", "--recipes", recipes,
                  "--public-key", self.key, "--likeos-version", "0.2.10")
        self.tool("index", self.out, "--public-key", self.key)

    def system(self):
        """A small LikeOS with three people's desktops."""
        for d in ("Applications", "etc/skel/Desktop", "root/Desktop",
                  "home/u/Desktop", "home/v/Desktop", "home/w",
                  "usr/bin", "usr/lib/likeos/lib", "usr/share/likeos/packages",
                  "usr/share/applications", "usr/share/mime/packages",
                  "var/lib", "etc/likeos/packages/keys",
                  *("usr/share/icons/%s" % t
                    for t in ("hicolor", "LikeOS", "LikeOS-CDE"))):
            os.makedirs(self.path("/" + d))
        write(self.path("/etc/passwd"), "".join(
            "%s:x:%d:%d::%s:/bin/sh\n" % (n, i, i, h) for n, i, h in (
                ("root", 0, "/root"), ("u", 1000, "/home/u"),
                ("v", 1001, "/home/v"), ("w", 1002, "/home/w"))))
        write(self.path("/etc/group"), "root:x:0:\n")
        write(self.path("/etc/likeos/packages/repositories.conf"),
              "url = file://%s/\n" % self.out)
        shutil.copy(self.key, self.path("/etc/likeos/packages/keys/"))
        self.tool("system",
                  self.path("/usr/share/likeos/packages/system.json"))
        shutil.copy(ROOT + "/build/xorg-sysroot/usr/share/mime/packages/"
                    "freedesktop.org.xml",
                    self.path("/usr/share/mime/packages/"))

    def path(self, p):
        return self.root + p

    def likepkg_run(self, *args):
        out = run(self.likepkg, "--root", self.root, "--tool",
                  "update-mime-database=" +
                  shutil.which("update-mime-database"), "--yes", *args)
        need("note:" not in out and "warning" not in out.lower(), out)

    def files(self):
        return sorted(os.path.join(b, n)[len(self.root):]
                      for b, _, names in os.walk(self.root) for n in names)

    def main(self):
        self.package(1)
        self.system()
        before = [f for f in self.files() if "/share/mime/" not in f]
        desks = ["/etc/skel/Desktop", "/root/Desktop", "/home/u/Desktop",
                 "/home/v/Desktop"]
        short = ["libreoffice-%s.desktop" % a for a in APPS]

        self.likepkg_run("refresh")
        self.likepkg_run("install", ID)
        for d in desks:
            need(sorted(os.listdir(self.path(d))) == sorted(short),
                 "%s has %s" % (d, os.listdir(self.path(d))))
        need(not os.path.exists(self.path("/home/w/Desktop")),
             "a desktop where there was none")
        for name in short:
            # Each leads to an entry that is there, with the same icon.
            values = {}
            for p in "/root/Desktop/", "/usr/share/applications/":
                with open(self.path(p + name), encoding="utf-8") as f:
                    values[p] = dict(line.rstrip("\n").split("=", 1)
                                     for line in f if "=" in line and
                                     not line.startswith("#"))
            link, entry = values.values()
            need(link["URL"] == "/usr/share/applications/" + name, name)
            need((link["Name"], link["Icon"]) ==
                 (entry["Name"], entry["Icon"]), name)
            need(entry["Icon"] == name[:-8], name)
            need(self.there("/usr/bin/" + entry["Exec"].split()[0]),
                 entry["Exec"])
        for c in COMMANDS:
            need(self.there("/usr/bin/" + c), c)
        for theme in "LikeOS", "LikeOS-CDE", "hicolor":
            for size in SIZES:
                d = "/usr/share/icons/%s/%dx%d/" % (theme, size, size)
                for a in APPS:
                    need(self.there(d + "apps/libreoffice-%s.png" % a), d + a)
                for n in DOCUMENTS if theme != "hicolor" else []:
                    need(self.there(d + "mimetypes/%s.png" % n), d + n)
        with open(self.path("/usr/share/applications/mimeinfo.cache")) as f:
            cache = f.read()
        need("\napplication/vnd.oasis.opendocument.text="
             "libreoffice-writer.desktop;\n" in cache, cache)
        with open(self.path("/usr/share/mime/globs2")) as f:
            globs = f.read()
        need(":image/x-freehand:*.fh11\n" in globs and
             ":image/x-cmx:*.cmx\n" in globs, "the types are not known")
        self.likepkg_run("verify")

        # An update: one shortcut was deleted by its owner, and stays away.
        os.unlink(self.path("/home/u/Desktop/libreoffice-math.desktop"))
        self.package(2)
        self.likepkg_run("refresh")
        self.likepkg_run("update")
        with open(self.path("/Applications/%s/current/NOTICE" % ID)) as f:
            need(f.read() == "revision 2\n", "not updated")
        for d in desks:
            want = [s for s in short if d != "/home/u/Desktop" or
                    "math" not in s]
            need(sorted(os.listdir(self.path(d))) == sorted(want),
                 "after the update %s has %s"
                 % (d, os.listdir(self.path(d))))

        self.likepkg_run("remove", ID)
        for d in desks:
            need(not os.listdir(self.path(d)),
                 "left on %s: %s" % (d, os.listdir(self.path(d))))
        left = [f for f in self.files() if f not in before and
                "/share/mime/" not in f and "/var/lib/likepkg/" not in f and
                not f.endswith("/mimeinfo.cache")]
        need(not left, "left behind: %s" % left)
        with open(self.path("/usr/share/mime/globs2")) as f:
            need("freehand" not in f.read(), "the types are still known")
        print("installed, updated and removed")

    def there(self, path):
        """Links on the system lead below /, here below the root."""
        for _ in range(8):
            p = self.path(path)
            if not os.path.islink(p):
                return os.path.exists(p) or self.inside(path)
            path = os.path.normpath(os.path.join(os.path.dirname(path),
                                                 os.readlink(p)))
        return False

    def inside(self, path):
        """A path with the link "current" in its middle."""
        head, sep, tail = path.partition("/current/")
        if not sep:
            return False
        return os.path.exists(self.path(
            "%s/%s/%s" % (head, os.readlink(self.path(head + "/current")),
                          tail)))


Test(*sys.argv[1:]).main()

#!/usr/bin/env python3
"""
scenarios.py - what people do with packages, told as short stories

Copyright (C) 2026 The LikeOS Project
"""

import json
import os
import re
import shutil
import signal
import sqlite3
import subprocess

from mkpkg import FILE, PROG, Key, manifest, package
from testlib import BIN, KEY, STATE, System, main, need

ICON = {"LICENSE": "Free.\n", "icon.png": "png"}


def app(s, name, version="1.0", publish=True, **kw):
    """An application with everything an application has."""
    files = {
        "bin/" + name: ("#!%s %s\n" % (name, version), PROG),
        "share/%s.desktop" % name:
            "[Desktop Entry]\nType=Application\nName=%s %s\nExec=%s\n"
            "MimeType=text/%s;text/plain;\n" % (name, version, name, name),
        "share/short.desktop":
            "[Desktop Entry]\nType=Link\nName=%s %s\n" % (name, version),
        "share/conf": "setting = %s\n" % version,
        "share/icon.png": "icon %s" % version,
        "lib/deep/er/file": "x" * 100,
        "lib/link": ("->", "deep/er/file"),
    }
    files.update(kw.pop("files", {}))
    puts = [
        ("link", "/usr/bin/" + name, "bin/" + name),
        ("copy", "/usr/share/applications/%s.desktop" % name,
         "share/%s.desktop" % name),
        ("config", "/etc/%s/%s.conf" % (name, name), "share/conf"),
        ("shortcut", name + ".desktop", "share/short.desktop"),
        ("link", "/usr/share/icons/hicolor/48x48/apps/%s.png" % name,
         "share/icon.png"),
    ]
    puts = kw.pop("puts", puts) + kw.pop("more", [])
    f = s.publish if publish else s.make
    return f(name, version, files, puts=puts, meta=ICON, category="Utilities",
             entrypoint="bin/" + name, desktop_entry=name + ".desktop",
             icon=name, **kw)


def share_gtk(s):
    s.publish("lib.gtk", "3.24.1")
    s.publish("firefox", needs=[("net.likeos.lib.gtk", ">=3.20")])
    s.publish("gimp", needs=["net.likeos.lib.gtk"])
    s.refresh()


# --- dependencies ------------------------------------------------------------

def t_shared_library(s):
    share_gtk(s)
    out = s.yes("install", "firefox", says=["Firefox 1.0", "Gtk 3.24.1"])
    need("(needed)" in out, out)
    s.yes("install", "gimp")
    need(s.installed() == {"firefox": "explicit", "gimp": "explicit",
                           "lib.gtk": "automatic"}, s.installed())
    s.yes("remove", "firefox", says=["Firefox", "stay", "Gtk, needed by Gimp"])
    need(s.installed() == {"gimp": "explicit", "lib.gtk": "automatic"},
         s.installed())
    s.yes("remove", "gimp", says="Gtk 3.24.1 (not needed any more)")
    need(not s.installed(), s.installed())


def t_explicit_library_stays(s):
    share_gtk(s)
    s.yes("install", "lib.gtk")
    s.yes("install", "firefox")
    s.yes("remove", "firefox", says="Gtk, installed by you")
    need(s.installed() == {"lib.gtk": "explicit"}, s.installed())


def t_automatic_becomes_explicit(s):
    share_gtk(s)
    s.yes("install", "firefox")
    before = s.digest()
    s.yes("install", "lib.gtk", says="kept as your own choice")
    need(s.installed()["lib.gtk"] == "explicit", s.installed())
    need(before == s.digest(), "marking changed files")
    s.yes("install", "lib.gtk", says="Nothing to do")
    s.yes("remove", "firefox")
    need("lib.gtk" in s.installed(), "gone")


def t_removal_refused(s):
    share_gtk(s)
    s.yes("install", "firefox", "gimp")
    s.refuse("remove", "lib.gtk", says=["Firefox", "Gimp"])
    s.yes("remove", "lib.gtk", "firefox", "gimp")
    need(not s.installed(), s.installed())


def t_cycle(s):
    s.publish("lib.a", needs=["net.likeos.lib.b"])
    s.publish("lib.b", needs=["net.likeos.lib.a"])
    s.publish("app", needs=["net.likeos.lib.a"])
    s.refresh()
    s.yes("install", "app")
    need(len(s.installed()) == 3, s.installed())
    s.refuse("remove", "lib.b", says="needed by A")
    s.yes("remove", "app")
    need(not s.installed(), s.installed())
    s.yes("install", "lib.a")
    s.yes("remove", "lib.a")
    need(not s.installed(), s.installed())


def t_diamond(s):
    s.publish("lib.base")
    s.publish("lib.left", needs=["net.likeos.lib.base"])
    s.publish("lib.right", needs=["net.likeos.lib.base"])
    s.publish("top", needs=["net.likeos.lib.left", "net.likeos.lib.right"])
    s.publish("other", needs=["net.likeos.lib.right"])
    s.refresh()
    s.yes("install", "top", "other")
    s.yes("remove", "top")
    need(set(s.installed()) == {"other", "lib.right", "lib.base"},
         s.installed())
    s.yes("remove", "other")
    need(not s.installed(), s.installed())


def t_provides(s):
    s.publish("lib.one", gives=[("net.likeos.codec", "2")])
    s.publish("lib.two", gives=[("net.likeos.codec", "3")])
    s.publish("player", needs=[("net.likeos.codec", ">=2")])
    s.publish("system-user", needs=[("org.gtk.gtk3", ">=3.24")])
    s.publish("too-new", needs=[("org.gtk.gtk3", ">=4")])
    s.refresh()
    s.yes("install", "system-user")
    need(set(s.installed()) == {"system-user"}, s.installed())
    s.refuse("install", "too-new", says="org.gtk.gtk3")
    s.yes("install", "lib.two")
    s.yes("install", "player")
    need("lib.one" not in s.installed(), "a second provider came")
    s.refuse("remove", "lib.two", says="Player")
    s.yes("install", "lib.one")
    # The other one provides it as well.
    s.yes("remove", "lib.two")
    s.refuse("remove", "lib.one", says="Player")


def t_missing_dependency(s):
    s.publish("a", needs=["net.likeos.lib.nowhere"])
    s.publish("b", needs=[("net.likeos.lib.old", ">=2")])
    s.publish("lib.old", "1.9")
    s.refresh()
    s.refuse("install", "a", says="net.likeos.lib.nowhere")
    s.refuse("install", "b", says="net.likeos.lib.old")
    s.refuse("install", "nothing-of-this-name", says="nothing-of-this-name")


def t_keep_dependencies(s):
    share_gtk(s)
    s.yes("install", "firefox")
    s.yes("remove", "--keep-dependencies", "firefox", says="Gtk, as you asked")
    need(s.installed() == {"lib.gtk": "automatic"}, s.installed())
    # Another removal does not take it along.
    s.yes("install", "lib.gtk", "gimp")
    s.yes("remove", "gimp")
    need("lib.gtk" in s.installed(), "gone")


def t_autoremove(s):
    share_gtk(s)
    s.publish("solo")
    s.refresh()
    s.yes("autoremove", says="Nothing to do")
    s.yes("install", "firefox", "solo")
    s.yes("remove", "--keep-dependencies", "firefox")
    s.yes("remove", "solo")
    need(s.installed() == {"lib.gtk": "automatic"}, s.installed())
    s.yes("autoremove", says="Gtk")
    need(not s.installed(), s.installed())


def t_conflicts(s):
    s.publish("a", conflicts=["net.likeos.b"])
    s.publish("b")
    s.refresh()
    s.refuse("install", "a", "b", says=["A", "B"])
    s.yes("install", "b")
    s.refuse("install", "a", says=["A", "B"])
    s.yes("remove", "b")
    s.yes("install", "a")
    s.refuse("install", "b", says=["A", "B"])


def t_system_is_protected(s):
    s.refuse("remove", "net.likeos.system", says="LikeOS")
    s.refuse("install", s.make("system"), says="LikeOS")


# --- updates --------------------------------------------------------------------

def t_update_and_rollback(s):
    app(s, "ed", more=[("copy", "/usr/share/man/man1/ed.1", "share/conf")])
    s.refresh()
    s.yes("install", "ed")
    one = s.digest()
    s.yes("update", says="Nothing to do")
    app(s, "ed", "1.10", more=[("link", "/usr/bin/ed2", "bin/ed")])
    s.refresh()
    s.run("list", "--updates", says="[update: 1.10]")
    s.yes("update", says="Ed 1.10 (now 1.0)")
    link = os.readlink(s.path("/Applications/net.likeos.ed/current"))
    need(link == "versions/1.10", link)
    need(s.there("/Applications/net.likeos.ed/versions/1.0/bin/ed"),
         "the earlier version is not kept")
    need(s.there("/usr/bin/ed2") and not s.there("/usr/share/man/man1/ed.1"),
         "links of the old version")
    need(s.read("/etc/ed/ed.conf") == "setting = 1.10\n", "configuration")
    need("1.10" in s.read("/root/Desktop/ed.desktop"), "shortcut")
    two = s.digest()
    s.yes("rollback", "ed", says="Ed 1.0 (now 1.10)")
    need(s.version("ed") == "1.0", s.version("ed"))
    need(s.digest() == one, "rollback did not restore 1.0")
    s.refuse("rollback", "ed", says="Ed")
    s.yes("update", "ed")
    need(s.digest() == two, "second update differs")
    app(s, "ed", "2.0")
    s.refresh()
    s.yes("upgrade")
    need(not s.there("/Applications/net.likeos.ed/versions/1.0"),
         "two versions back is still there")
    s.yes("remove", "ed")
    need(not s.there("/Applications/net.likeos.ed"), "still there")
    need(not s.there("/root/Desktop/ed.desktop"), "shortcut still there")


def t_update_brings_and_drops_library(s):
    s.publish("lib.old")
    s.publish("lib.new", "2")
    s.publish("a", needs=["net.likeos.lib.old"])
    s.refresh()
    s.yes("install", "a")
    s.publish("a", "2", needs=[("net.likeos.lib.new", ">=2")])
    s.refresh()
    s.yes("update")
    need("lib.new" in s.installed() and s.version("a") == "2", s.installed())
    s.yes("autoremove", says="Old")
    # Rolling back brings what 1.0 needed.
    s.yes("rollback", "a", says="Old 1.0 (needed)")
    need(s.version("a") == "1.0" and "lib.old" in s.installed(), "rollback")


def t_update_keeps_others_satisfied(s):
    s.publish("lib.x", "1.0")
    s.publish("a", needs=[("net.likeos.lib.x", "<2")])
    s.refresh()
    s.yes("install", "a")
    s.publish("lib.x", "2.0")
    s.refresh()
    s.refuse("update", "lib.x", says="A")
    s.yes("update", rc=None)
    need(s.version("lib.x") == "1.0", "broke a")
    s.publish("a", "2", needs=[("net.likeos.lib.x", ">=2")])
    s.refresh()
    s.yes("update")
    need(s.version("lib.x") == "2.0" and s.version("a") == "2", "not both")


def t_no_downgrade(s):
    s.yes("install", s.make("a", "2.0"))
    s.publish("a", "1.0")
    s.refresh()
    s.yes("update", says="Nothing to do")
    need("[update" not in s.run("list"), "an older one is an update")
    s.yes("install", "a", rc=None)
    need(s.version("a") == "2.0", "went back")


def t_reinstall(s):
    app(s, "ed")
    s.refresh()
    s.yes("install", "ed")
    one = s.digest()
    s.yes("install", "ed", says="Nothing to do")
    s.write("/Applications/net.likeos.ed/versions/1.0/bin/ed", "broken")
    os.unlink(s.path("/usr/bin/ed"))
    s.run("verify", rc=1, says=["bin/ed", "/usr/bin/ed"], check=False)
    s.yes("install", "--reinstall", "ed")
    need(s.digest() == one, "not repaired")
    s.run("verify", says="as it was installed")


# --- configuration files ------------------------------------------------------------

def t_config(s):
    app(s, "ed")
    s.refresh()
    s.yes("install", "ed")
    s.write("/etc/ed/ed.conf", "mine\n")
    os.chmod(s.path("/etc/ed/ed.conf"), 0o600)
    app(s, "ed", "2.0")
    s.refresh()
    s.yes("update", says="ed.conf.lpkg-new")
    need(s.read("/etc/ed/ed.conf") == "mine\n", "replaced")
    need(s.read("/etc/ed/ed.conf.lpkg-new") == "setting = 2.0\n", "not beside")
    app(s, "ed", "3.0")
    s.refresh()
    s.yes("update")
    need(s.read("/etc/ed/ed.conf.lpkg-new") == "setting = 3.0\n", "old text")
    s.put("/etc/ed/ed.conf", "mine\n")
    s.yes("remove", "ed", says="ed.conf was changed and is kept")
    need(s.read("/etc/ed/ed.conf") == "mine\n", "deleted")
    need(not s.there("/etc/ed/ed.conf.lpkg-new"), "ours stayed")
    # Installing again respects what is there now.
    s.yes("install", "ed", says="ed.conf.lpkg-new")
    need(s.read("/etc/ed/ed.conf") == "mine\n", "replaced")


def t_config_unchanged(s):
    app(s, "ed")
    s.refresh()
    s.yes("install", "ed")
    os.chmod(s.path("/etc/ed/ed.conf"), 0o600)
    app(s, "ed", "2.0")
    s.refresh()
    s.yes("update")
    need(s.read("/etc/ed/ed.conf") == "setting = 2.0\n", "not updated")
    mode = os.stat(s.path("/etc/ed/ed.conf")).st_mode & 0o777
    need(mode == 0o600, "mode %o" % mode)
    s.yes("remove", "ed")
    need(not s.there("/etc/ed"), "still there")


def t_config_edited_after_crash(s):
    """One was replaced before the crash and one was not; both are edited
    before recovery, which has to undo the rest and keeps both."""
    def two(version):
        app(s, "ed", version, more=[
            ("config", "/etc/ed/second.conf", "share/conf")])
        s.refresh()
    two("1.0")
    s.yes("install", "ed")
    two("2.0")
    names = ["/etc/ed/ed.conf", "/etc/ed/second.conf"]
    shutil.copytree(s.root, s.top + "/saved", symlinks=True)
    for n in range(100, 1000):
        s.run("--yes", "update", rc=None, check=False,
              env={"LIKEPKG_CRASH_AT": str(n)})
        now = [s.read(p) for p in names]
        if now[0] != now[1]:
            break
        shutil.rmtree(s.root)
        shutil.copytree(s.top + "/saved", s.root, symlinks=True)
    for p in names:
        with open(s.path(p), "a") as f:
            f.write("mine\n")
    s.run("recover", says=["was undone", "edited meanwhile"])
    need([s.read(p) for p in names] == [t + "mine\n" for t in now], "lost")
    need(s.version("ed") == "1.0", s.version("ed"))
    s.yes("update", says="lpkg-new")
    need([s.read(p) for p in names] == [t + "mine\n" for t in now], "lost")


def t_config_deleted(s):
    app(s, "ed")
    s.refresh()
    s.yes("install", "ed")
    os.unlink(s.path("/etc/ed/ed.conf"))
    s.missing.add("/etc/ed/ed.conf")
    s.yes("remove", "ed")
    need(not s.there("/etc/ed"), "still there")


def t_config_is_link(s):
    """A configuration the administrator made a link: never written through."""
    app(s, "ed")
    s.refresh()
    s.yes("install", "ed")
    s.put("/etc/real.conf", "real\n")
    os.unlink(s.path("/etc/ed/ed.conf"))
    os.symlink("../real.conf", s.path("/etc/ed/ed.conf"))
    s.missing.add("/etc/ed/ed.conf")
    app(s, "ed", "2.0")
    s.refresh()
    s.run("--yes", "update", check=False)
    need(s.read("/etc/real.conf") == "real\n", "written through a link")
    need(os.path.islink(s.path("/etc/ed/ed.conf")), "link replaced")
    s.run("--yes", "remove", "ed", check=False)
    need(s.read("/etc/real.conf") == "real\n" and
         os.path.islink(s.path("/etc/ed/ed.conf")), "link removed")


# --- shortcuts ---------------------------------------------------------------------

def t_shortcuts(s):
    app(s, "ed")
    s.refresh()
    s.yes("install", "ed")
    need(s.read("/root/Desktop/ed.desktop") ==
         s.read("/etc/skel/Desktop/ed.desktop"), "not on the desktop")
    s.foreign.add("/root/Desktop/ed.desktop")
    s.write("/root/Desktop/ed.desktop", "my own\n")
    app(s, "ed", "2.0")
    s.refresh()
    s.yes("update")
    need(s.read("/root/Desktop/ed.desktop") == "my own\n", "overwritten")
    s.yes("remove", "ed")
    need(s.read("/root/Desktop/ed.desktop") == "my own\n", "deleted")


def t_shortcut_after_icon(s):
    """A desktop shows the shortcut at once, so it comes after all else.  The
    program for the settings schemas looks whether it is there too early."""
    app(s, "ed", files={"a.xml": "x"}, more=[
        ("copy", "/usr/share/glib-2.0/schemas/a.xml", "a.xml")])
    s.refresh()
    tool = s.top + "/tool"
    with open(tool, "w") as f:
        f.write("#!/bin/sh\n! [ -e '%s' ]\n" %
                s.path("/root/Desktop/ed.desktop"))
    os.chmod(tool, 0o755)
    out = s.yes("--tool", "glib-compile-schemas=" + tool, "install", "ed")
    need("failed" not in out, out)
    theme = os.stat(s.path("/usr/share/icons/hicolor")).st_ctime_ns
    short = os.stat(s.path("/root/Desktop/ed.desktop")).st_ctime_ns
    need(theme <= short, "the shortcut was there first")


def t_shortcut_deleted_by_user(s):
    app(s, "ed")
    s.refresh()
    s.yes("install", "ed")
    os.unlink(s.path("/root/Desktop/ed.desktop"))
    app(s, "ed", "2.0")
    s.refresh()
    s.yes("update")
    need(not s.there("/root/Desktop/ed.desktop"), "brought back")
    need(s.there("/etc/skel/Desktop/ed.desktop"), "skeleton lost it")


def t_shortcuts_of_accounts(s):
    """As root the shortcut goes to every account that has a Desktop.  A
    pretended root (fakeroot) is one as far as the engine can see."""
    plain = os.environ.get("LIKEPKG_PLAIN")
    if not plain or not shutil.which("fakeroot"):
        print("NOT TESTED here: the desktops of several accounts")
        return

    def root(*args):
        c = s.cmd(["--yes"] + list(args))
        p = subprocess.run(["fakeroot", plain] + c[1:],
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        out = p.stdout.decode()
        need(p.returncode == 0 and "note:" not in out, out)
        s.check()
    homes = {"root": "/root", "u": "/home/u", "v": "/home/v", "w": "/home/w",
             "x": "/home/x"}
    s.put("/etc/passwd", "".join("%s:x:%d:%d::%s:/bin/sh\n" % (
        n, i and 1000 + i, i and 1000 + i, h)
        for i, (n, h) in enumerate(homes.items())) +
        "same:x:1:1::/root:/x\nbroken line\nno:x:-1:0::/home/no:/x\n")
    s.put("/etc/group", "wheel:x:10:root,u\naudio:x:29:u,v\n")
    os.makedirs(s.path("/home/v/Desktop"))
    os.makedirs(s.path("/home/w"))              # has no Desktop
    out = s.top + "/outside"
    os.makedirs(out)
    os.makedirs(s.path("/home/x"))
    os.symlink(out, s.path("/home/x/Desktop"))  # leads elsewhere
    s.foreign |= {"/home/v", "/home/v/Desktop", "/home/w", "/home/x",
                  "/home/x/Desktop"}
    desks = ["%s/Desktop/ed.desktop" % homes[n] for n in ("root", "u", "v")]
    s.foreign |= set(desks)
    app(s, "ed")
    s.refresh()
    root("install", "ed")
    need(all("ed 1.0" in s.read(d) for d in desks), "not on every desktop")
    need(not s.there("/home/w/Desktop") and not os.listdir(out), "too many")
    os.unlink(s.path(desks[1]))
    s.write(desks[2], "my own\n")
    app(s, "ed", "2.0")
    s.refresh()
    root("update")
    need("ed 2.0" in s.read(desks[0]) and not s.there(desks[1]) and
         s.read(desks[2]) == "my own\n", "update")
    root("remove", "ed")
    need(not s.there(desks[0]) and s.read(desks[2]) == "my own\n", "remove")


def t_shortcut_desktop_is_link(s):
    os.rmdir(s.path("/root/Desktop"))
    out = s.top + "/outside"
    os.mkdir(out)
    os.symlink(out, s.path("/root/Desktop"))
    app(s, "ed")
    s.refresh()
    s.yes("install", "ed")
    need(not os.listdir(out), "followed a link out of the root")


# --- files that are in the way --------------------------------------------------------

def t_unowned_file(s):
    s.put("/usr/bin/ed", "of the system\n")
    app(s, "ed")
    s.refresh()
    s.refuse("install", "ed", says=["/usr/bin/ed", "belongs to no package"])
    os.unlink(s.path("/usr/bin/ed"))
    s.foreign.clear()
    s.yes("install", "ed")
    # Something new in an update that is there already
    s.put("/usr/bin/extra", "of the system\n")
    app(s, "ed", "2.0", more=[("link", "/usr/bin/extra", "bin/ed")])
    s.refresh()
    s.refuse("update", says="/usr/bin/extra")
    need(s.version("ed") == "1.0", "updated")


def t_foreign_file(s):
    app(s, "ed")
    app(s, "vi", more=[("link", "/usr/bin/ed", "bin/vi")])
    s.refresh()
    s.yes("install", "ed")
    s.refuse("install", "vi", says=["/usr/bin/ed", "net.likeos.ed"])
    s.yes("remove", "ed")
    s.yes("install", "vi")
    s.refuse("install", "ed", says=["/usr/bin/ed", "net.likeos.vi"])
    s.yes("remove", "vi")
    s.refuse("install", "vi", "ed", says="/usr/bin/ed")


def t_link_moves_between_packages(s):
    """One leaves a path in the same transaction another takes it."""
    app(s, "ed")
    s.publish("lib.tool", "1", {"t": ("tool", PROG)})
    s.refresh()
    s.yes("install", "ed", "lib.tool")
    app(s, "ed", "2.0", puts=[], needs=[("net.likeos.lib.tool", ">=2")])
    s.publish("lib.tool", "2", {"t": ("tool", PROG)},
              puts=[("link", "/usr/bin/ed", "t")])
    s.refresh()
    s.yes("update", rc=None)


def t_unowned_inside_version(s):
    """What somebody put into a package's directory is not deleted."""
    app(s, "ed")
    s.refresh()
    s.yes("install", "ed")
    s.put("/Applications/net.likeos.ed/versions/1.0/lib/deep/notes", "me\n")
    s.yes("remove", "ed", says="notes")
    need(s.read("/Applications/net.likeos.ed/versions/1.0/lib/deep/notes") ==
         "me\n", "deleted")
    need(not s.there("/Applications/net.likeos.ed/versions/1.0/bin"), "bin")
    # It may be installed again only around it; that is refused, politely.
    s.refuse("install", "ed", says="net.likeos.ed")


def t_link_inside_version(s):
    """A directory somebody replaced with a link: nothing behind it goes."""
    s.publish("ed", "1.0", {"bin/ed": ("ed", PROG), "share/a": "a",
                            "share/deep/b": "b"})
    s.refresh()
    s.yes("install", "ed")
    share = "/Applications/net.likeos.ed/versions/1.0/share"
    shutil.rmtree(s.path(share))
    s.put("/data/a", "mine\n")
    s.put("/data/deep/b", "mine\n")
    os.symlink("/data", s.path(share))
    stays = share
    while stays != "/" and stays not in s.base:
        s.foreign.add(stays)
        stays = os.path.dirname(stays)
    s.yes("remove", "ed", says=share)
    for name in "a", "deep/b":
        need(s.read("/data/" + name) == "mine\n", name + " deleted")
    need(os.path.islink(s.path(share)), "the link went")
    need(not s.there("/Applications/net.likeos.ed/versions/1.0/bin"), "bin")


def t_empty_version_directory(s):
    """With the somebody's file gone nothing is in the way any more."""
    app(s, "ed")
    s.refresh()
    s.yes("install", "ed")
    lib = "/Applications/net.likeos.ed/versions/1.0/lib"
    s.put(lib + "/deep/notes")
    s.yes("remove", "ed", says="notes")
    s.refuse("install", "ed", says="net.likeos.ed/versions/1.0")
    os.unlink(s.path(lib + "/deep/notes"))
    s.foreign.clear()
    s.run("--yes", "install", "ed")
    need(s.version("ed") == "1.0", "not installed")
    s.yes("remove", "ed")
    need(not s.there("/Applications/net.likeos.ed"), "directories stay")
    # A link is not a directory, wherever it leads.
    s.put(lib + "/x")
    os.unlink(s.path(lib + "/x"))
    os.symlink("/etc", s.path(lib + "/x"))
    s.refuse("install", "ed", says="lib/x")


def t_directory_in_the_way(s):
    app(s, "ed")
    s.refresh()
    os.mkdir(s.path("/usr/bin/ed"))
    s.foreign.add("/usr/bin/ed")
    s.refuse("install", "ed", says="/usr/bin/ed")


def t_links_in_the_root(s):
    """Links of the system are followed inside the root only."""
    out = s.top + "/outside"
    os.mkdir(out)
    shutil.rmtree(s.path("/Applications"))
    os.makedirs(s.path("/data/apps"))
    s.foreign |= {"/data", "/data/apps"}
    os.symlink("/data/apps", s.path("/Applications"))
    app(s, "ed")
    s.refresh()
    s.run("--yes", "install", "ed", check=False)
    need(s.there("/data/apps/net.likeos.ed/versions/1.0/bin/ed"),
         "not resolved inside the root")
    s.run("--yes", "remove", "ed", check=False)
    need(not os.listdir(s.path("/data/apps")), "not removed")
    os.unlink(s.path("/Applications"))
    os.symlink("../../../../../../../.." + out, s.path("/Applications"))
    s.run("--yes", "install", "ed", rc=1, check=False)
    need(not os.listdir(out), "left the root")


def t_shared_directories(s):
    """A directory one package made and another uses goes with the last."""
    for n in ("a", "b"):
        s.publish(n, "1", {"x": n}, puts=[
            ("config", "/etc/shared/%s.conf" % n, "x"),
            ("copy", "/usr/share/man/man1/%s.1" % n, "x")])
    s.refresh()
    s.yes("install", "a")
    s.yes("install", "b")
    s.yes("remove", "a")
    need(s.there("/etc/shared/b.conf"), "b lost its file")
    s.run("owner", "/etc/shared", says="net.likeos.b")
    s.yes("remove", "b")
    need(not s.there("/etc/shared") and not s.there("/usr/share/man"),
         "empty directories stay")


# --- running programs ------------------------------------------------------------------

def t_running(s):
    with open("/bin/sleep", "rb") as f:
        sleep = f.read()
    s.publish("nap", "1", {"bin/nap": (sleep, PROG)})
    s.refresh()
    s.yes("install", "nap")
    exe = "/Applications/net.likeos.nap/versions/1/bin/nap"
    p = subprocess.Popen([s.path(exe), "60"])
    try:
        s.refuse("remove", "nap", says=["in use", "nap"])
        s.publish("nap", "2", {"bin/nap": (sleep, PROG)})
        s.refresh()
        s.yes("update")
        need(s.version("nap") == "2" and s.there(exe), "update")
        s.publish("nap", "3", {"bin/nap": (sleep, PROG)})
        s.refresh()
        s.yes("update")
        need(s.there(exe), "deleted under a running program")
        need(not s.sql("SELECT 1 FROM files WHERE file_path = ?", exe),
             "still recorded")
        s.yes("remove", "nap")
        need(s.there(exe), "deleted under a running program")
        s.run("recover")
        need(s.there(exe), "deleted under a running program")
        s.yes("install", "nap")
        s.yes("remove", "nap")
        need(s.there(exe), "deleted under a running program")
    finally:
        p.kill()
        p.wait()
    s.run("recover")
    need(not s.there("/Applications/net.likeos.nap"), "left there for ever")


def t_running_foreign(s):
    """Somebody's file in a version kept for a running program."""
    with open("/bin/sleep", "rb") as f:
        sleep = f.read()

    def nap(version):
        s.publish("nap", version, {"bin/nap": (sleep, PROG), "share/a": "a"})
        s.refresh()
    nap("1")
    s.yes("install", "nap")
    top = "/Applications/net.likeos.nap/versions/1"
    exe, mine = top + "/bin/nap", top + "/share/mine"
    p = subprocess.Popen([s.path(exe), "60"])
    try:
        for v in "2", "3":
            nap(v)
            s.yes("update")
        s.yes("remove", "nap")
        s.put(mine)
        nap("1")
        s.refuse("install", "nap", says="in use")
    finally:
        p.kill()
        p.wait()
    s.yes("install", "nap", rc=1, says=mine)
    need(s.read(mine) == "mine\n", "deleted")
    s.run("recover")
    need(s.read(mine) == "mine\n", "deleted")
    need(not s.there(exe) and not s.there(top + "/bin"), "ours stays")
    need(not s.sql("SELECT * FROM leftovers") and
         not s.sql("SELECT * FROM leftover_files"), "still recorded")
    s.refuse("install", "nap", says=mine)
    os.unlink(s.path(mine))
    s.foreign.clear()
    s.run("--yes", "install", "nap")
    s.yes("remove", "nap")
    need(not s.there("/Applications/net.likeos.nap"), "directories stay")


def t_running_forced(s):
    with open("/bin/sleep", "rb") as f:
        s.yes("install", s.make("nap", "1", {"bin/nap": (f.read(), PROG)}))
    exe = "/Applications/net.likeos.nap/versions/1/bin/nap"
    p = subprocess.Popen([s.path(exe), "60"])
    try:
        s.yes("remove", "--force", "nap")
        need(not s.installed(), s.installed())
    finally:
        p.kill()
        p.wait()
    s.run("recover")
    need(not s.there(exe), "still there")


# --- disk space ---------------------------------------------------------------------------

def t_disk_space(s):
    app(s, "ed")
    s.refresh()
    s.refuse("install", "ed", says=["not enough disk space", "MB"],
             env={"LIKEPKG_TEST_FREE": "1000000"})
    s.yes("install", "ed", env={"LIKEPKG_TEST_FREE": "10000000"})


# --- the package lists ----------------------------------------------------------------------

def t_repository(s):
    app(s, "ed", summary="Edit TEXT")
    s.publish("lib.x")
    out = s.refresh(icons=["net.likeos.ed"])
    s.run("search", "text", says="net.likeos.ed")
    need("lib.x" not in s.run("list", "--available"), "a library is shown")
    s.run("list", "--available", "--libraries", says="lib.x")
    j = json.loads(s.run("info", "--json", "ed"))
    for k in ("icon_file", "icon_cde_file", "screenshot_file"):
        need(j[k] and os.path.exists(j[k]), k)
    need(j["available"] and not j["installed"], j)
    j = json.loads(s.run("list", "--json", "--available"))
    need([p["id"] for p in j] == ["net.likeos.ed"], j)


def t_index_rollback(s):
    s.publish("a", "2")
    s.refresh(serial=100)
    s.publish("a", "1")
    s.refresh(serial=99, rc=1, says="older")
    s.run("info", "a", says="2")
    s.refresh(serial=100)
    s.refresh(serial=101)


def t_index_signature(s):
    s.publish("a", "1")
    s.refresh()
    s.refresh(key=Key("other"), rc=1, says="key")
    s.yes("install", "a")
    need(s.version("a") == "1", "took an index of an unknown key")
    s.refresh()
    with open(s.repo + "/index.json", "ab") as f:
        f.write(b" ")
    s.run("refresh", rc=1, says="changed after it was signed")
    # A package's signature is not one for an index.
    text = json.dumps({"format": 1, "serial": 999, "packages": []}).encode()
    with open(s.repo + "/index.json", "wb") as f:
        f.write(text)
    with open(s.repo + "/index.json.sig", "wb") as f:
        f.write(KEY.sign(b"LIKEOS-PACKAGE-1\n", text))
    s.run("refresh", rc=1, says="changed after it was signed")
    # Nor is the stored one believed when somebody changed it.
    d = s.path(STATE + "/cache/index")
    for n in os.listdir(d):
        with open(d + "/" + n, "r+b") as f:
            f.seek(-3, 2)
            f.write(b" ")
    out = s.run("info", "a")
    need("Available" not in out, "believed a changed index")


def t_download_differs(s):
    s.publish("a")
    s.refresh()
    with open(s.repo + "/a.lpkg", "r+b") as f:
        f.seek(100)
        f.write(b"XX")
    s.refuse("install", "a", says="A")
    s.publish("a", files={"x": "longer than before"})
    s.refuse("install", "a")
    os.unlink(s.repo + "/a.lpkg")
    s.refuse("install", "a")
    # A signed package that is not the one the list describes
    s.make("a", "1.0", needs=["net.likeos.lib.surprise"])

    def lie(index):
        index["packages"][0]["manifest"]["dependencies"] = []
    s.offer["a.lpkg"] = s.last
    s.refresh(change=lie)
    s.refuse("install", "a", says="package list")


def t_index_garbage(s):
    s.publish("a")
    s.refresh()

    def twice(ix):
        ix["packages"].append(ix["packages"][0])

    def path(ix):
        ix["packages"][0]["file"] = "../a.lpkg"

    def extra(ix):
        ix["packages"][0]["surprise"] = 1

    def size(ix):
        ix["packages"][0]["size"] = -1

    def system(ix):
        ix["packages"][0]["manifest"]["id"] = "net.likeos.system"
    for f in (twice, path, extra, size, system):
        s.refresh(change=f, rc=None)
        need("likepkg: " in s.run("refresh", rc=None), f.__name__)
    s.run("info", "a", says="Available")


def t_no_repository(s):
    shutil.rmtree(s.repo)
    s.run("refresh", rc=1, says="likepkg: ")
    s.yes("upgrade", rc=None)
    s.refuse("install", "a", says="a")


# --- package files ------------------------------------------------------------------------------

def t_install_files_together(s):
    a = s.make("a", needs=["net.likeos.lib.b"])
    b = s.make("lib.b")
    s.refuse("install", a, says="net.likeos.lib.b")
    s.yes("install", a, b)
    need(s.installed()["a"] == "explicit", s.installed())
    s.yes("remove", "a")


def t_file_swapped_after_asking(s):
    """The plan speaks of the very package that is then installed."""
    for i, how in enumerate(("rename", "overwrite", "truncate")):
        p = s.make("a", "1", {"x": "good" * 5000})
        q = s.make("a", "9", {"x": "evil" * 5000})
        c = subprocess.Popen(s.cmd(["install", p]), stdin=subprocess.PIPE,
                             stdout=subprocess.PIPE,
                             stderr=subprocess.STDOUT)
        out = b""
        while b"[y/N]" not in out:
            b = os.read(c.stdout.fileno(), 4096)
            need(b, out)
            out += b
        if how == "rename":
            os.rename(q, p)
        elif how == "overwrite":
            with open(q, "rb") as f, open(p, "r+b") as g:
                g.write(f.read())
        else:
            os.truncate(p, 10)
        rest = c.communicate(b"y\n")[0]
        need(c.returncode == 0, out + rest)
        s.check()
        need(s.version("a") == "1" and s.read(
            "/Applications/net.likeos.a/current/x").startswith("good"), how)
        s.yes("remove", "a")


def t_asks(s):
    p = s.make("a")
    s.run("install", p, stdin="n\n", rc=1, says="Nothing was changed")
    s.run("install", p, stdin="", rc=1)
    need(not s.installed(), "installed")
    s.run("install", p, stdin="y\n")
    s.run("remove", "a", stdin="\n", rc=1)
    need(s.installed(), "removed")


def t_plan_out_of_date(s):
    """Something else was installed between the question and the answer."""
    s.publish("lib.g")
    s.publish("a", needs=["net.likeos.lib.g"])
    s.publish("b", needs=["net.likeos.lib.g"])
    s.refresh()
    s.yes("install", "a")
    c = subprocess.Popen(s.cmd(["remove", "a"]), stdin=subprocess.PIPE,
                         stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    out = b""
    while b"[y/N]" not in out:
        out += os.read(c.stdout.fileno(), 4096)
    s.yes("install", "b")
    rest = c.communicate(b"y\n")[0].decode()
    need(c.returncode == 1 and "likepkg: " in rest, rest)
    need(set(s.installed()) == {"a", "b", "lib.g"}, s.installed())


def t_epoch(s):
    """The same installation twice is the same, byte for byte."""
    app(s, "ed")
    s.refresh()
    env = {"SOURCE_DATE_EPOCH": "1700000000"}
    s.yes("install", "ed", env=env)
    with open(s.path(STATE + "/database/packages.db"), "rb") as f:
        one = f.read()
    t = System("epoch2")
    t.offer = s.offer
    t.refresh()
    t.yes("install", "ed", env=env)
    with open(t.path(STATE + "/database/packages.db"), "rb") as f:
        need(one == f.read(), "the databases differ")
    with open(t.path(STATE + "/packages.db"), "rb") as f:
        need(one == f.read(), "the copies differ")
    one, two = ([x for x in y.digest().split("\n") if "repositories" not in x]
                for y in (s, t))
    need(one == two, "the trees differ")
    shutil.rmtree(t.top)


def t_caches(s):
    app(s, "ed")
    app(s, "vi")
    s.refresh()
    s.yes("install", "ed", "vi")
    text = s.read("/usr/share/applications/mimeinfo.cache")
    need(text == "[MIME Cache]\ntext/ed=ed.desktop;\n"
         "text/plain=ed.desktop;vi.desktop;\ntext/vi=vi.desktop;\n", text)
    s.yes("remove", "ed", "vi")
    need(not s.there("/usr/share/applications/mimeinfo.cache"), "stale")


def t_tool_fails(s):
    s.publish("a", files={"x.xml": "<x/>"}, puts=[
        ("copy", "/usr/share/glib-2.0/schemas/a.xml", "x.xml")])
    s.refresh()
    out = s.run("--yes", "install", "a", "--tool",
                "glib-compile-schemas=/bin/false")
    need("/bin/false failed" in out, out)
    need(s.installed(), "undone")


def t_library_links(s):
    s.publish("lib.z", "1", {"lib/libz.so.1.0": ("elf", PROG),
                             "lib/libz.so.1": ("->", "libz.so.1.0")},
              puts=[("link", "/usr/lib/likeos/lib/libz.so.1",
                     "lib/libz.so.1")])
    s.refresh()
    s.yes("install", "lib.z")
    p = s.path("/usr/lib/likeos/lib/libz.so.1")
    need(os.readlink(p) == "/usr/lib/likeos/net.likeos.lib.z/current/lib/libz.so.1",
         os.readlink(p))
    s.yes("remove", "lib.z")
    need(not s.there("/usr/lib/likeos"), "directories stay")


def t_usage(s):
    for a in ([], ["frobnicate"], ["install"], ["remove"], ["--what"],
              ["rollback", "a", "b"], ["list", "x"], ["--root"],
              ["--tool", "x=y", "list"]):
        p = subprocess.run([BIN] + a, stdout=subprocess.PIPE,
                           stderr=subprocess.STDOUT)
        need(p.returncode == 2, "%s: %d" % (a, p.returncode))
    p = subprocess.run([BIN, "--help"], stdout=subprocess.PIPE)
    need(p.returncode == 0 and b"usage" in p.stdout, "--help")


def t_recover_is_quiet(s):
    need(s.run("recover") == "", "says something")
    need(not s.there("/var/lib/likepkg"), "made something")
    s.yes("install", s.make("a"))
    need(s.run("recover") == "", "says something")


def t_readers_hold_up_nobody(s):
    """Who is not root reads a copy, without locks and without the
    directory of the database."""
    app(s, "ed")
    s.refresh()
    s.yes("install", "ed")
    copy, db = s.path(STATE + "/packages.db"), s.path(STATE + "/database")
    held = open(copy, "rb")
    before = held.read()
    reader = sqlite3.connect("file:%s?mode=ro" % copy, uri=True)
    try:
        reader.execute("BEGIN")
        reader.execute("SELECT * FROM packages").fetchall()
        s.yes("install", s.make("a"))
        s.yes("remove", "a")
        held.seek(0)
        need(held.read() == before, "a copy was changed")
    finally:
        reader.close()
        held.close()
    if os.geteuid() == 0:
        return
    os.chmod(db, 0)
    try:
        for args, says in (("list",), "net.likeos.ed"), \
                (("info", "ed"), "1.0"), \
                (("owner", "/usr/bin/ed"), "net.likeos.ed"), \
                (("files", "ed"), "/usr/bin/ed"), (("verify", "ed"), ""):
            s.run(*args, says=says, check=False)
        os.unlink(copy)
        s.run("list", rc=1, says="likepkg recover", check=False)
    finally:
        os.chmod(db, 0o700)
    need(s.run("recover") == "", "says something")
    s.run("list", says="net.likeos.ed")


def t_database_modes(s):
    """What an earlier version left open is closed."""
    s.yes("install", s.make("a"))
    os.chmod(s.path(STATE + "/database"), 0o755)
    os.chmod(s.path(STATE + "/database/packages.db"), 0o644)
    os.chmod(s.path(STATE + "/transactions"), 0o777)
    os.chmod(s.path(STATE + "/packages.db"), 0o600)
    s.run("recover")
    need(os.stat(s.path(STATE + "/transactions")).st_mode & 0o777 == 0o700,
         "transactions")


def t_publishing_fails(s):
    """A change that happened stays; the list for the others follows."""
    s.yes("install", s.make("a"))
    copy = s.path(STATE + "/packages.db")
    block = copy + ".lpkg-tmp"
    os.makedirs(block + "/x")
    s.run("--yes", "install", s.make("b"), says="not up to date", check=False)
    need(set(s.installed()) == {"a", "b"}, s.installed())
    shutil.rmtree(block)
    s.run("recover")
    # The next command does it as well.
    os.unlink(copy)
    s.yes("install", s.make("c"))
    with open(copy, "r+b") as f:
        f.seek(24)
        f.write(b"\0\0\0\1")
    s.refresh()


def t_older_database(s):
    """One without the lists of files that were kept."""
    s.yes("install", s.make("a"))
    db = sqlite3.connect(s.path(STATE + "/database/packages.db"))
    db.executescript("DROP TABLE leftover_files; PRAGMA user_version = 1;")
    db.close()
    s.run("recover")
    need(s.sql("PRAGMA user_version") == [(2,)], "not brought up to date")
    s.yes("remove", "a")


def t_odd_root(s):
    """The root's name is not part of a URI."""
    t = System("odd %41?immutable=0#x")
    t.yes("install", t.make("a"))
    t.run("list", says="net.likeos.a")
    shutil.rmtree(t.top)


def t_interrupted(s):
    """A signal undoes what was prepared, or waits for the end."""
    plain = os.environ.get("LIKEPKG_PLAIN", BIN)
    app(s, "ed")
    s.refresh()
    s.yes("install", "ed")
    app(s, "ed", "2.0", files={"share/big": "x" * 300000})
    s.refresh()

    def update(env):
        shutil.rmtree(s.root)
        subprocess.run(["cp", "-a", s.top + "/saved", s.root], check=True)
        c = s.cmd(["--yes", "update"])
        p = subprocess.run([plain] + c[1:], stdout=subprocess.PIPE,
                           stderr=subprocess.STDOUT,
                           env=dict(os.environ, **env))
        return p.returncode, p.stdout.decode()
    subprocess.run(["cp", "-a", s.root, s.top + "/saved"], check=True)
    old = s.digest()
    rc, out = update({"LIKEPKG_TRACE_STEPS": "1"})
    need(rc == 0, out)
    steps, new, seen = out.count("\nstep "), s.digest(), set()
    for i, n in enumerate(range(2, steps, 5)):
        sig = (signal.SIGINT, signal.SIGTERM, signal.SIGHUP)[i % 3]
        rc, out = update({"LIKEPKG_SIGNAL_AT": str(n),
                          "LIKEPKG_SIGNAL": str(int(sig))})
        need(rc in (0, 1), "step %d: ended with %d\n%s" % (n, rc, out))
        s.check()
        seen.add(rc)
        need(s.version("ed") == ("1.0" if rc else "2.0"), "step %d" % n)
        if rc:
            need(s.digest() == old and "cancelled" in out, out)
        else:
            need(re.sub("mimeinfo.*", "", s.digest()) ==
                 re.sub("mimeinfo.*", "", new), "step %d" % n)
    need(seen == {0, 1}, seen)


def t_locked(s):
    import fcntl
    s.yes("install", s.make("a"))
    with open(s.path(STATE + "/locks/lock"), "r+b") as f:
        fcntl.flock(f, fcntl.LOCK_EX)
        s.refuse("remove", "a", says="likepkg: ")
        s.run("list", says="net.likeos.a")
    s.yes("remove", "a")


def t_real_builder(s):
    """Packages and an index of host/lpkg-build.py, signed with a key made
    for this test only."""
    tool = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..",
                        "lpkg-build.py")
    if not os.path.exists(tool):
        print("NOT TESTED here: packages of the real builder")
        return
    env = dict(os.environ, LIKEPKG_SIGNING_DIR=s.top + "/key",
               SOURCE_DATE_EPOCH="1700000000")
    pub = s.path("/etc/likeos/packages/keys/built.pub")
    s.foreign.add("/etc/likeos/packages/keys/built.pub")

    def tooling(*args):
        p = subprocess.run(["python3", tool] + list(args), env=env,
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        need(p.returncode == 0, p.stdout.decode())
    tooling("keygen", pub)
    r = s.top + "/recipe/lib-words"
    os.makedirs(r + "/share")
    for n, t in (("COPYING", "Free.\n"), ("share/words", "one\ntwo\n"),
                 ("share/\u00fcber", "three\n"), ("defaults", "a = b\n")):
        with open(r + "/" + n, "w") as f:
            f.write(t * 40)
    with open(r + "/recipe.json", "w") as f:
        json.dump({
            "id": "net.likeos.lib.words", "name": "Words",
            "version": "1.2-1", "type": "library", "summary": "Words",
            "description": "Text.", "license": "MIT",
            "license_files": ["COPYING"], "category": "Libraries",
            "files": [{"from": "share/*", "to": "share/words/"},
                      {"from": "defaults", "to": "share/"}],
            "install": [
                {"kind": "link", "path": "/usr/share/words",
                 "source": "share/words"},
                {"kind": "config", "path": "/etc/words/words.conf",
                 "source": "share/defaults"}]}, f)
    tooling("build", r, "--out", s.repo, "--work", s.top + "/build",
            "--public-key", pub)
    tooling("index", s.repo, "--public-key", pub)
    s.run("refresh")
    s.run("info", "words", says=["1.2-1", "to download"])
    s.yes("install", "words")
    need(s.read("/usr/lib/likeos/net.likeos.lib.words/current/share/words/\u00fcber") ==
         "three\n" * 40, "contents")
    s.run("verify", says="as it was installed")
    s.yes("remove", "words")


def t_names(s):
    s.publish("lib.a")
    s.publish("x.tool")
    s.publish("y.tool")
    s.publish("b")
    s.publish("lib.b")
    s.publish("lib.wide-3.2")
    s.refresh()
    s.run("info", "a", says="net.likeos.lib.a")
    s.run("info", "wide-3.2", says="net.likeos.lib.wide-3.2")
    # An application goes before a library of the same name.
    need("lib.b" not in s.run("info", "b", says="net.likeos.b"), "library")
    s.run("info", "lib.b", says="net.likeos.lib.b")
    s.run("info", "x.tool", says="net.likeos.x.tool")
    s.run("info", "tool", rc=1, says="not clear")


if __name__ == "__main__":
    main(globals())

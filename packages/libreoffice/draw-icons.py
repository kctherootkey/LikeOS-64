#!/usr/bin/env python3
# LikeOS -- draw the icons of the LibreOffice package.
#
# One for each of LibreOffice's programs, from LibreOffice's own icons (logo/,
# from sysui/desktop/icons/hicolor in its source: scalable, 24 and 16 pixels),
# in the two looks of the desktop:
#
#   icons/hicolor/<size>x<size>/apps/libreoffice-*.png       LikeOS Classic
#   icons/LikeOS-CDE/<size>x<size>/apps/libreoffice-*.png    LikeOS CDE
#
# LibreOffice's mark, the page with the corner cut off, its colours and its
# signs stay; Classic puts the page on the tile all applications have, CDE
# gives it an outline and edges in relief.
#
# The signs and the colours are read out of the files in logo/: update.sh puts
# those of a new release there and runs this again.
#
# With them go the pictures of the kinds of documents the desktop's own icons
# do not have: databases, formulas and drawings, on the same pages as the other
# documents (res/xorg/icons).  The Classic ones are in icons/LikeOS, because the
# text documents beside them are only there.
#
# And the pictures of the package itself, icon.png and icon-cde.png.
#
# The output is deterministic and committed; run this again after changing
# the drawing:
#
#   packages/libreoffice/draw-icons.py [--out packages/libreoffice]
#
# Host requirements: Python 3 with pycairo and gi (Rsvg).
#
# Copyright (C) 2026 The LikeOS Project
# LibreOffice's icons: Copyright the LibreOffice contributors, MPL-2.0; so are
# these.

import argparse
import importlib.util
import io
import os
import re
import shutil
import sys
import xml.etree.ElementTree as ET

import cairo
import gi
gi.require_version("Rsvg", "2.0")
from gi.repository import Rsvg  # noqa: E402

sys.dont_write_bytecode = True  # leave no cache in the tree

HERE = os.path.dirname(os.path.abspath(__file__))
SIZES = [16, 22, 24, 32, 48, 64, 96, 128, 256]
APPS = ["startcenter", "writer", "calc", "impress", "draw", "base", "math"]
SVG = "{http://www.w3.org/2000/svg}"

# Where the sign is in LibreOffice's icon, by the size of that: x, y, width
# and height.
SIGN = {32: (8, 13, 16, 12), 24: (6, 9, 12, 9), 16: (4, 6, 8, 6)}


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


looks = load("looks", os.path.join(HERE, "../filezilla/draw-icons.py"))
cde_icons = looks.cde
likeos_icons = load("likeos_icons",
                    os.path.join(HERE, "../../res/xorg/icons/draw-icons.py"))
hexrgb, mix = looks.hexrgb, looks.mix
WHITE, BLACK = looks.WHITE, looks.BLACK


def hexof(colour):
    return "#%02x%02x%02x" % tuple(round(c * 255) for c in colour)


def render(text):
    """A drawing as a surface of the size its root element says."""
    handle = Rsvg.Handle.new_from_data(text.encode())
    ok, data = handle.get_pixbuf().save_to_bufferv("png", [], [])
    assert ok
    return cairo.ImageSurface.create_from_png(io.BytesIO(data))


# ---------------------------------------------------------------------------
# LibreOffice's icons.
# ---------------------------------------------------------------------------

def source(app, grid):
    name = app if grid == 32 else "%s-%d" % (app, grid)
    return ET.parse(os.path.join(HERE, "logo", name + ".svg")).getroot()


def colours(app):
    """The two ends of the page's colour, the light one first."""
    stops = [s.get("stop-color") for s in
             source(app, 32).find("%sdefs/%slinearGradient" % (SVG, SVG))]
    assert len(stops) == 2
    return hexrgb(stops[1]), hexrgb(stops[0])


def sign(app, grid, main, accent, pixels):
    """Only the sign on LibreOffice's page, the white of it in `main' and the
    other colour in `accent', as a surface `pixels' wide."""
    root = source(app, grid)
    found = [0]

    def keep(parent, fill):
        for e in list(parent):
            own = e.get("fill", fill)
            if e.tag == SVG + "g":
                keep(e, own)
                continue
            if e.tag == SVG + "defs":
                continue
            drawn = False
            for what, value in ("fill", own), ("stroke", e.get("stroke")):
                # The page has a gradient, and its shadows have no colour.
                if value and value.startswith("#"):
                    e.set(what, hexof(main if value == "#fafafa"
                                      else accent))
                    drawn = True
            if drawn:
                found[0] += 1
            else:
                parent.remove(e)

    keep(root, None)
    assert found[0], "no sign in the icon of " + app
    x, y, w, h = SIGN[grid]
    root.set("viewBox", "%d %d %d %d" % (x, y, w, h))
    root.set("width", str(pixels))
    root.set("height", str(round(pixels * h / w)))
    return render(ET.tostring(root, encoding="unicode"))


def put_sign(d, app, x, y, w, main, accent):
    """The sign, w units wide, at x, y; on whole pixels.  At a size where that
    can be, one pixel of LibreOffice's drawing is one here."""
    pixels = round(w * d.k)
    grid = 32
    for small in (16, 24):
        if pixels < SIGN[small][2] * 1.5:
            grid = small
            pixels = SIGN[small][2]
            break
    s = sign(app, grid, main, accent, pixels)
    cr = d.cr
    cr.save()
    cr.identity_matrix()
    cr.set_source_surface(
        s, round((x + w / 2) * d.k - pixels / 2),
        round((y + w * 0.375) * d.k - s.get_height() / 2))
    cr.paint()
    cr.restore()


# ---------------------------------------------------------------------------
# LikeOS Classic.
# ---------------------------------------------------------------------------

def classic_page(d, x, y, w, h):
    """LibreOffice's page: the corner cut off, and beside the cut what is left
    of it."""
    cr = d.cr
    r = w * 0.11
    cut = w * 0.46
    left = w * 0.33
    cr.new_path()
    cr.move_to(x + r, y)
    cr.line_to(x + w - cut, y)
    cr.line_to(x + w, y + cut)
    cr.line_to(x + w, y + h - r)
    cr.arc(x + w - r, y + h - r, r, 0, 1.5708)
    cr.arc(x + r, y + h - r, r, 1.5708, 3.1416)
    cr.arc(x + r, y + r, r, 3.1416, 4.7124)
    cr.close_path()
    cr.set_source_rgb(1, 1, 1)
    cr.fill()
    cr.move_to(x + w - left, y)
    cr.line_to(x + w, y)
    cr.line_to(x + w, y + left)
    cr.close_path()
    cr.set_source_rgba(1, 1, 1, 0.8)
    cr.fill()


def classic(d, app):
    cr = d.cr
    light, deep = colours(app)
    x, y, w, h = d.snapped(2, 2, 28, 28)
    d.round_rect(x, y, w, h, 6.5)
    g = cairo.LinearGradient(x, y, x + w * 0.6, y + h)
    g.add_color_stop_rgb(0, *mix(light, deep, 0.25))
    g.add_color_stop_rgb(1, *deep)
    cr.set_source(g)
    cr.fill()
    if d.size >= 48:
        # The light edge all application tiles have.
        d.round_rect(x + 0.25, y + 0.25, w - 0.5, h - 0.5, 6.25)
        g = cairo.LinearGradient(0, y, 0, y + h)
        g.add_color_stop_rgba(0, 1, 1, 1, 0.45)
        g.add_color_stop_rgba(0.5, 1, 1, 1, 0.08)
        g.add_color_stop_rgba(1, 0, 0, 0, 0.12)
        cr.set_source(g)
        cr.set_line_width(0.5)
        cr.stroke()
    if app == "startcenter":
        x, y, w, h = d.snapped(7.5, 5.5, 17, 21)
        classic_page(d, x, y, w, h)
    elif d.size < 32:
        # No room for a page: the sign on the tile.
        put_sign(d, app, 8, 10, 16, WHITE, mix(light, WHITE, 0.6))
    else:
        x, y, w, h = d.snapped(6.5, 4.5, 19, 23)
        classic_page(d, x, y, w, h)
        put_sign(d, app, 8.5, 13.2, 15, deep, mix(light, deep, 0.35))


# ---------------------------------------------------------------------------
# LikeOS CDE.
# ---------------------------------------------------------------------------

CDE_FACE = {
    "startcenter": cde_icons.STEEL,
    "writer": cde_icons.BLUE,
    "calc": cde_icons.GREEN,
    "impress": hexrgb("#d2602c"),       # beside Draw's yellow and Math's red
    "draw": cde_icons.YELLOW,
    "base": cde_icons.PURPLE,
    "math": hexrgb("#b3283c"),
}


def cde(d, app):
    face = CDE_FACE[app]
    x, y, w, h = 4, 2, 24, 28
    cut, left = 11, 7
    d.poly([(x, y), (x + w - cut, y), (x + w, y + cut), (x + w, y + h),
            (x, y + h)], face, hi=[0, 4])
    d.poly([(x + w - left, y), (x + w, y), (x + w, y + left)],
           cde_icons.dark(face) if app != "startcenter" else d.SLOT)
    if app == "startcenter":
        # The white page inside, as LibreOffice has it.
        m = 3.5
        d.poly([(x + m, y + m), (x + w - cut - 1.5, y + m),
                (x + w - m, y + cut + 1.5), (x + w - m, y + h - m),
                (x + m, y + h - m)], d.PAPER, hi=[4])
        return
    main, accent = ((d.INK, hexrgb("#8a5a12")) if app == "draw" else
                    (d.PAPER, cde_icons.light(face)))
    put_sign(d, app, x + 2.8, y + 10.7, w - 5.6, main, accent)


# ---------------------------------------------------------------------------
# Kinds of documents.
# ---------------------------------------------------------------------------

DOCUMENTS = {
    # The program whose sign it has, the letters, the names it goes by.
    "base": ("ODB", ["application-vnd.oasis.opendocument.base"]),
    "math": ("ODF", ["application-vnd.oasis.opendocument.formula",
                     "application-vnd.oasis.opendocument.formula-template",
                     "application-mathml+xml"]),
    "draw": ("ODG", ["application-vnd.oasis.opendocument.graphics",
                     "application-vnd.oasis.opendocument.graphics-template",
                     "application-vnd.oasis.opendocument.graphics-flat-xml"]),
}


def classic_document(size, app):
    light, deep = colours(app)
    ink = deep if app != "draw" else hexrgb("#c98a1e")
    variant = {16: 16, 22: 24, 24: 24, 32: 32}.get(size)
    cv = likeos_icons.Cv(variant)
    x0, y0, x1, y1 = likeos_icons.page(cv, hexof(ink), DOCUMENTS[app][0])
    text = cv.svg("")
    for side in ("width", "height"):
        text = re.sub(r'\b%s="\d+"' % side, '%s="%d"' % (side, size), text,
                      count=1)
    d = looks.Classic(size)
    d.cr.save()
    d.cr.identity_matrix()
    d.cr.set_source_surface(render(text), 0, 0)
    d.cr.paint()
    d.cr.restore()
    if size >= 22:
        # From 64 units to 32.
        x0, y0, x1, y1 = (v / 2 for v in (x0, y0, x1, y1))
        w = min(x1 - x0, (y1 - y0) / 0.75)
        put_sign(d, app, (x0 + x1 - w) / 2, (y0 + y1) / 2 - w * 0.375, w,
                 ink, mix(light, deep, 0.35))
    return d


def cde_document(size, app):
    d = looks.Cde(size)
    cde_icons.page(d)
    face = CDE_FACE[app] if app != "draw" else d.ORANGE
    put_sign(d, app, 8.2, 12, 15.6, d.INK, face)
    return d


# ---------------------------------------------------------------------------
# Output.
# ---------------------------------------------------------------------------

def save(d, path):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    d.surf.flush()
    d.surf.write_to_png(path)


def main():
    p = argparse.ArgumentParser(description="Draw the LibreOffice icons.")
    p.add_argument("--out", default=HERE)
    out = p.parse_args().out
    shutil.rmtree(os.path.join(out, "icons"), ignore_errors=True)
    for look, draw, theme, name in (
            (looks.Classic, classic, "hicolor", "icon.png"),
            (looks.Cde, cde, "LikeOS-CDE", "icon-cde.png")):
        for size in SIZES:
            for app in APPS:
                d = look(size)
                draw(d, app)
                save(d, os.path.join(out, "icons", theme,
                                     "%dx%d" % (size, size), "apps",
                                     "libreoffice-%s.png" % app))
        d = look(128)
        draw(d, "startcenter")
        save(d, os.path.join(out, name))
    for draw, theme in (classic_document, "LikeOS"), (cde_document,
                                                      "LikeOS-CDE"):
        for size in SIZES:
            for app, (_, names) in DOCUMENTS.items():
                d = draw(size, app)
                for name in names:
                    save(d, os.path.join(out, "icons", theme,
                                         "%dx%d" % (size, size), "mimetypes",
                                         name + ".png"))


if __name__ == "__main__":
    main()

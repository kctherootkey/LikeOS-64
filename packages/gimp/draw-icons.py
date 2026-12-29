#!/usr/bin/env python3
# LikeOS -- draw the icon of the GIMP package.
#
# GIMP's mascot Wilber as GIMP's own logo has him (logo/, from
# gimp-data/images/logo in GIMP's source), in the two looks of the desktop:
#
#   icons/hicolor/<size>x<size>/apps/gimp.png       LikeOS Classic
#   icons/LikeOS-CDE/<size>x<size>/apps/gimp.png    LikeOS CDE
#
# and the pictures of the package itself, icon.png and icon-cde.png.  The
# program carries the same pictures for its windows.
#
# The output is deterministic and committed; run this again after changing
# the drawing:
#
#   packages/gimp/draw-icons.py [--out packages/gimp]
#
# Host requirements: Python 3 with pycairo and gi (Rsvg).
#
# Copyright (C) 2026 The LikeOS Project
# The logo: Copyright the GIMP team, CC-BY-SA-4.0; so are the icons.

import argparse
import importlib.util
import io
import math
import os
import re
import shutil
import sys

import cairo
import gi
gi.require_version("Rsvg", "2.0")
from gi.repository import Rsvg  # noqa: E402

sys.dont_write_bytecode = True  # leave no cache in the tree

HERE = os.path.dirname(os.path.abspath(__file__))
SIZES = [16, 22, 24, 32, 48, 64, 96, 128, 256]


def load(path):
    spec = importlib.util.spec_from_file_location("looks", path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


looks = load(os.path.join(HERE, "../filezilla/draw-icons.py"))
hexrgb = looks.hexrgb


def picture(name, pixels):
    """A file of logo/ as a surface of this many pixels in the square."""
    with open(os.path.join(HERE, "logo", name + ".svg"),
              encoding="utf-8") as f:
        text = f.read()
    # The size is in the root element, before the drawing's own attributes.
    for side in ("width", "height"):
        text = re.sub(r'\b%s="[^"]*"' % side, '%s="%d"' % (side, pixels),
                      text, count=1)
    handle = Rsvg.Handle.new_from_data(text.encode())
    ok, data = handle.get_pixbuf().save_to_bufferv("png", [], [])
    assert ok
    return cairo.ImageSurface.create_from_png(io.BytesIO(data))


def wilber(d, x, y, side, line):
    """Wilber in the square at x, y; with a line around him if `line'."""
    cr = d.cr
    pixels = round(side * d.size / 32)
    cr.save()
    cr.identity_matrix()
    at = round(x * d.size / 32), round(y * d.size / 32)
    logo = picture("gimp-logo", pixels)
    if line:
        wide = 0.7 * d.size / 32
        cr.set_source_rgb(*line)
        for i in range(24):
            turn = i * math.pi / 12
            cr.mask_surface(logo, at[0] + wide * math.cos(turn),
                            at[1] + wide * math.sin(turn))
    cr.set_source_surface(logo, *at)
    cr.paint()
    cr.restore()


def classic(d):
    cr = d.cr
    x, y, w, h = d.snapped(2, 2, 28, 28)
    d.round_rect(x, y, w, h, 6.5)
    g = cairo.LinearGradient(x, y, x + w * 0.6, y + h)
    g.add_color_stop_rgb(0, *hexrgb("#fff3dc"))
    g.add_color_stop_rgb(1, *hexrgb("#f3bf6b"))
    cr.set_source(g)
    cr.fill()
    if d.size >= 48:
        # The light edge all application tiles have.
        d.round_rect(x + 0.25, y + 0.25, w - 0.5, h - 0.5, 6.25)
        g = cairo.LinearGradient(0, y, 0, y + h)
        g.add_color_stop_rgba(0, 1, 1, 1, 0.55)
        g.add_color_stop_rgba(0.5, 1, 1, 1, 0.1)
        g.add_color_stop_rgba(1, 0, 0, 0, 0.16)
        cr.set_source(g)
        cr.set_line_width(0.5)
        cr.stroke()
    if d.size < 32:
        wilber(d, 3, 4, 26, None)
    else:
        wilber(d, 5, 6, 22, None)


def cde(d):
    d.box(2, 3, 28, 26, d.PAPER)
    if d.size < 32:
        wilber(d, 3.5, 4, 25, None)
    else:
        wilber(d, 5.5, 5.5, 21, d.INK)


def save(d, path):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    d.surf.flush()
    d.surf.write_to_png(path)


def main():
    p = argparse.ArgumentParser(description="Draw the GIMP icon.")
    p.add_argument("--out", default=HERE)
    out = p.parse_args().out
    shutil.rmtree(os.path.join(out, "icons"), ignore_errors=True)
    for look, draw, theme, name in (
            (looks.Classic, classic, "hicolor", "icon.png"),
            (looks.Cde, cde, "LikeOS-CDE", "icon-cde.png")):
        for size in SIZES:
            d = look(size)
            draw(d)
            save(d, os.path.join(out, "icons", theme, "%dx%d" % (size, size),
                                 "apps", "gimp.png"))
        d = look(128)
        draw(d)
        save(d, os.path.join(out, name))


if __name__ == "__main__":
    main()

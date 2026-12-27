#!/usr/bin/env python3
# LikeOS -- draw the icon of the PhotoCraft package.
#
# A photo of hills under the sun on the layers below it, and in front of it the
# brush it is painted with; in two looks:
#
#   icons/hicolor/<size>x<size>/apps/photocraft.png       LikeOS Classic
#   icons/LikeOS-CDE/<size>x<size>/apps/photocraft.png    LikeOS CDE
#
# and the pictures of the package itself, icon.png and icon-cde.png.  The
# program carries the same pictures (ports/xorg/packages/photocraft/adapt.py).
# Everything is original artwork; how shapes look in the two looks comes from
# the drawings of the FileZilla package.
#
# The output is deterministic and committed; run this again after changing
# the drawing:
#
#   packages/photocraft/draw-icons.py [--out packages/photocraft]
#
# Host requirements: Python 3 with pycairo.
#
# Copyright (C) 2026 The LikeOS Project

import argparse
import importlib.util
import math
import os
import shutil
import sys

import cairo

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


def photo(d, x, y, w, h, sky, sun, far, near):
    """Hills under the sun; sky is a colour, or two from the top down."""
    cr = d.cr
    cr.save()
    cr.rectangle(x, y, w, h)
    cr.clip()
    g = cairo.LinearGradient(0, y, 0, y + h)
    g.add_color_stop_rgb(0, *sky[0])
    g.add_color_stop_rgb(1, *sky[-1])
    cr.set_source(g)
    cr.paint()
    cr.arc(x + w * 0.27, y + h * 0.3, h * 0.17, 0, 2 * math.pi)
    cr.set_source_rgb(*sun)
    cr.fill()
    for colour, points in (
            (far, ((0.24, 1), (0.62, 0.3), (1.05, 1))),
            (near, ((-0.1, 1), (0.28, 0.55), (0.72, 1)))):
        cr.new_path()
        for px, py in points:
            cr.line_to(x + w * px, y + h * py)
        cr.close_path()
        cr.set_source_rgb(*colour)
        cr.fill()
    cr.restore()


def brush(d, handle, ferrule, tip, line=None):
    """A brush from the top right down to its tip, on the 32-unit grid."""
    cr = d.cr
    small = d.size < 24
    cr.save()
    cr.translate(12.6, 26.6)
    cr.rotate(math.radians(45))
    # Upright from here: the tip at the origin, the handle upwards.
    w = 2.9 if small else 2.35
    parts = (
        (handle, ((-w * 0.8, -9.6), (-w * 0.95, -14), (-w * 0.5, -22.4),
                  (w * 0.5, -22.4), (w * 0.95, -14), (w * 0.8, -9.6))),
        (ferrule, ((-w, -6.8), (-w * 0.85, -10.2), (w * 0.85, -10.2),
                   (w, -6.8))),
    )
    for colour, points in parts:
        cr.new_path()
        for px, py in points:
            cr.line_to(px, py)
        cr.close_path()
        outline(cr, line, colour)
    cr.new_path()
    cr.move_to(-w, -6.9)
    cr.curve_to(-w * 1.75, -3.6, -w * 0.7, -1.8, 0, 0.6)
    cr.curve_to(w * 0.7, -1.8, w * 1.75, -3.6, w, -6.9)
    cr.close_path()
    outline(cr, line, tip)
    cr.restore()


def outline(cr, line, colour):
    """The path in a colour, with a line around it if there is one."""
    if line:
        cr.set_source_rgb(*line[0])
        cr.set_line_width(line[1] * 2)
        cr.stroke_preserve()
    cr.set_source_rgb(*colour)
    cr.fill()


def classic(d):
    cr = d.cr
    x, y, w, h = d.snapped(2, 2, 28, 28)
    d.round_rect(x, y, w, h, 6.5)
    g = cairo.LinearGradient(x, y, x + w * 0.6, y + h)
    g.add_color_stop_rgb(0, *hexrgb("#3fc1e6"))
    g.add_color_stop_rgb(1, *hexrgb("#0b559c"))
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
    small = d.size < 24
    layers = (((8.4, 5.8), 0.62),) if small else (
        ((10.4, 5.2), 0.38), ((7.9, 7.4), 0.66))
    for (lx, ly), alpha in layers:
        lx, ly, lw, lh = d.snapped(lx, ly, 17.2, 14.6)
        d.round_rect(lx, ly, lw, lh, 1.6)
        cr.set_source_rgba(1, 1, 1, alpha)
        cr.fill()
    px, py, pw, ph = d.snapped(5.2, 9.6, 17.6, 15.2)
    d.round_rect(px, py, pw, ph, 1.6)
    cr.set_source_rgb(1, 1, 1)
    cr.fill()
    m = 1.2
    photo(d, px + m, py + m, pw - 2 * m, ph - 2 * m,
          (hexrgb("#ffb25c"), hexrgb("#ffe9c4")), hexrgb("#f4603c"),
          hexrgb("#7d62c9"), hexrgb("#4a3796"))
    brush(d, hexrgb("#17324f"), hexrgb("#d6dee9"), hexrgb("#ff4f87"),
          ((1, 1, 1), 1.1 if small else 0.9))


def cde(d):
    if d.size >= 24:
        d.box(9, 2.5, 21, 15.5, d.STEEL)
    d.box(2, 7, 23, 18.5, d.PAPER)
    photo(d, 4.3, 9.3, 18.4, 13.9, (d.PALE,), d.YELLOW, d.GREEN, d.ACCENT)
    brush(d, d.ORANGE, d.STEEL, d.RED, (d.INK, 1.2 if d.size < 24 else 0.9))


def save(d, path):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    d.surf.flush()
    d.surf.write_to_png(path)


def main():
    p = argparse.ArgumentParser(description="Draw the PhotoCraft icon.")
    p.add_argument("--out", default=HERE)
    out = p.parse_args().out
    shutil.rmtree(os.path.join(out, "icons"), ignore_errors=True)
    for look, draw, theme, picture in (
            (looks.Classic, classic, "hicolor", "icon.png"),
            (looks.Cde, cde, "LikeOS-CDE", "icon-cde.png")):
        for size in SIZES:
            d = look(size)
            draw(d)
            save(d, os.path.join(out, "icons", theme, "%dx%d" % (size, size),
                                 "apps", "photocraft.png"))
        d = look(128)
        draw(d)
        save(d, os.path.join(out, picture))


if __name__ == "__main__":
    main()

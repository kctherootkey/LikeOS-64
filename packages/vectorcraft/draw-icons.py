#!/usr/bin/env python3
# LikeOS -- draw the icon of the VectorCraft package.
#
# A curve with the points and handles it is bent with, and the shape it
# bounds; in two looks:
#
#   icons/hicolor/<size>x<size>/apps/vectorcraft.png       LikeOS Classic
#   icons/LikeOS-CDE/<size>x<size>/apps/vectorcraft.png    LikeOS CDE
#
# and the pictures of the package itself, icon.png and icon-cde.png.  The
# program carries the same pictures (ports/xorg/packages/vectorcraft/adapt.py).
# Everything is original artwork; how shapes look in the two looks comes from
# the drawings of the FileZilla package.
#
# The output is deterministic and committed; run this again after changing
# the drawing:
#
#   packages/vectorcraft/draw-icons.py [--out packages/vectorcraft]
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


# The curve: where it starts, how it is bent, where it ends.
START, END = (6.4, 24.2), (25.6, 24.2)
TOP = (16, 8.6)
HANDLE = 7.6  # from the point at the top to each side


def outline(cr):
    """From the start over the point at the top to the end."""
    cr.new_path()
    cr.move_to(*START)
    cr.curve_to(START[0], 14, TOP[0] - HANDLE, TOP[1], *TOP)
    cr.curve_to(TOP[0] + HANDLE, TOP[1], END[0], 14, *END)


def curve(d, fill, line, handle, point, inside, wide):
    cr = d.cr
    outline(cr)
    cr.close_path()
    cr.set_source_rgba(*fill)
    cr.fill()
    if d.size >= 22:
        # The handles of the point at the top, with their round ends.
        thin = max(0.9, 32 / d.size)
        cr.new_path()
        cr.move_to(TOP[0] - HANDLE - 1.6, TOP[1])
        cr.line_to(TOP[0] + HANDLE + 1.6, TOP[1])
        cr.set_source_rgb(*handle)
        cr.set_line_width(thin)
        cr.stroke()
        for side in (-1, 1):
            cr.new_path()
            cr.arc(TOP[0] + side * (HANDLE + 1.6), TOP[1], 1.5, 0,
                   2 * math.pi)
            cr.fill()
    outline(cr)
    cr.set_source_rgb(*line)
    cr.set_line_width(wide)
    cr.stroke()
    r = 2.6 if d.size < 24 else 2.1
    for x, y in (START, TOP, END):
        d.rect(x - r, y - r, 2 * r, 2 * r, point)
        if d.size >= 24:
            e = max(0.8, 32 / d.size)
            d.rect(x - r + e, y - r + e, 2 * (r - e), 2 * (r - e), inside)


def classic(d):
    cr = d.cr
    x, y, w, h = d.snapped(2, 2, 28, 28)
    d.round_rect(x, y, w, h, 6.5)
    g = cairo.LinearGradient(x, y, x + w * 0.6, y + h)
    g.add_color_stop_rgb(0, *hexrgb("#ff9a4d"))
    g.add_color_stop_rgb(1, *hexrgb("#c23a1c"))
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
    white = (1, 1, 1)
    curve(d, (1, 1, 1, 0.28), white, hexrgb("#ffe3c9"), white,
          hexrgb("#a92c12"), 3 if d.size < 24 else 2.2)


def cde(d):
    d.box(2, 3, 28, 26, d.PAPER)
    curve(d, (*d.PALE, 1), d.INK, d.STEEL, d.ACCENT, d.PAPER,
          3 if d.size < 24 else 2)


def save(d, path):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    d.surf.flush()
    d.surf.write_to_png(path)


def main():
    p = argparse.ArgumentParser(description="Draw the VectorCraft icon.")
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
                                 "apps", "vectorcraft.png"))
        d = look(128)
        draw(d)
        save(d, os.path.join(out, picture))


if __name__ == "__main__":
    main()

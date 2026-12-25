#!/usr/bin/env python3
# LikeOS -- draw the icon of the GridCraft package.
#
# A sheet of cells with one of them chosen, and the bars of a chart in front
# of it; in two looks:
#
#   icons/hicolor/<size>x<size>/apps/gridcraft.png       LikeOS Classic
#   icons/LikeOS-CDE/<size>x<size>/apps/gridcraft.png    LikeOS CDE
#
# and the pictures of the package itself, icon.png and icon-cde.png.  The
# program carries the same pictures (ports/xorg/packages/gridcraft/adapt.py).
# Everything is original artwork; how shapes look in the two looks comes from
# the drawings of the FileZilla package.
#
# The output is deterministic and committed; run this again after changing
# the drawing:
#
#   packages/gridcraft/draw-icons.py [--out packages/gridcraft]
#
# Host requirements: Python 3 with pycairo.
#
# Copyright (C) 2026 The LikeOS Project

import argparse
import importlib.util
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


def cells(d, x, y, w, h, cols, rows, head, side, line, chosen=None,
          mark=None):
    """A grid in w by h units: a row of headings, a column of row numbers,
    lines of whole pixels between the cells."""
    px = max(1, round(0.55 * d.k)) / d.k
    xs = [round((x + w * i / cols) * d.k) / d.k for i in range(cols + 1)]
    ys = [round((y + h * i / rows) * d.k) / d.k for i in range(rows + 1)]
    d.rect(xs[0], ys[0], xs[-1] - xs[0], ys[1] - ys[0], head)
    d.rect(xs[0], ys[1], xs[1] - xs[0], ys[-1] - ys[1], side)
    for v in xs[1:-1]:
        d.rect(v, ys[0], px, ys[-1] - ys[0], line)
    for v in ys[1:-1]:
        d.rect(xs[0], v, xs[-1] - xs[0], px, line)
    if chosen and d.size >= 24:
        c, r = chosen
        b = max(1, round(1.1 * d.k)) / d.k
        x0, y0, x1, y1 = xs[c], ys[r], xs[c + 1] + px, ys[r + 1] + px
        d.rect(x0, y0, x1 - x0, b, mark)
        d.rect(x0, y1 - b, x1 - x0, b, mark)
        d.rect(x0, y0, b, y1 - y0, mark)
        d.rect(x1 - b, y0, b, y1 - y0, mark)


def bars(d, x, y, w, heights, colours):
    """Bars side by side that stand on y, on white that hides the cells."""
    step = w / len(heights)
    for i, h in enumerate(heights):
        d.rect(x - 0.8 + i * step, y - h - 1, step + 0.8, h + 1, d.PAPER)
    for i, (h, colour) in enumerate(zip(heights, colours)):
        if d.size < 32:
            d.rect(x + i * step, y - h, step * 0.74, h, colour)
        else:
            d.box(x + i * step, y - h, step * 0.8, h, colour)


def classic(d):
    cr = d.cr
    x, y, w, h = d.snapped(2, 2, 28, 28)
    d.round_rect(x, y, w, h, 6.5)
    g = cairo.LinearGradient(x, y, x + w * 0.6, y + h)
    g.add_color_stop_rgb(0, *hexrgb("#45c47c"))
    g.add_color_stop_rgb(1, *hexrgb("#127a4b"))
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
    px, py, pw, ph = d.snapped(5.5, 6.5, 21, 19)
    d.round_rect(px, py, pw, ph, 1.6)
    cr.save()
    cr.clip()
    d.rect(px, py, pw, ph, d.PAPER)
    cells(d, px, py, pw, ph, 3 if small else 4, 4 if small else 5,
          hexrgb("#bfe6d0"), hexrgb("#e3f4ea"), hexrgb("#b9cfc3"),
          (1, 1), hexrgb("#127a4b"))
    cr.restore()
    bars(d, 15.4, 24.4, 10.6, (6, 9, 12),
         (hexrgb("#2f7be0"), hexrgb("#f4b63c"), hexrgb("#e8623b")))


def cde(d):
    d.page(3, 2, 26, 28, 7)
    small = d.size < 24
    cells(d, 6, 10, 20, 17, 3 if small else 4, 4 if small else 5,
          d.GREEN, d.PALE, d.LINES, (1, 1), d.INK)
    if not small:
        d.rect(6, 5.6, 11, 1.8, d.LINES)
    bars(d, 14.6, 27, 11.6, (6.4, 9.6, 12.8), (d.ACCENT, d.YELLOW, d.RED))


def save(d, path):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    d.surf.flush()
    d.surf.write_to_png(path)


def main():
    p = argparse.ArgumentParser(description="Draw the GridCraft icon.")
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
                                 "apps", "gridcraft.png"))
        d = look(128)
        draw(d)
        save(d, os.path.join(out, picture))


if __name__ == "__main__":
    main()

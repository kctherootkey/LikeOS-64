#!/usr/bin/env python3
# LikeOS -- draw the icon of the PdfCraft package.
#
# A page with a marked line of text and a band across it that says PDF; in two
# looks:
#
#   icons/hicolor/<size>x<size>/apps/pdfcraft.png       LikeOS Classic
#   icons/LikeOS-CDE/<size>x<size>/apps/pdfcraft.png    LikeOS CDE
#
# and the pictures of the package itself, icon.png and icon-cde.png.  The
# program carries the same pictures (ports/xorg/packages/pdfcraft/adapt.py).
# Everything is original artwork; how shapes look in the two looks comes from
# the drawings of the FileZilla package.
#
# The output is deterministic and committed; run this again after changing
# the drawing:
#
#   packages/pdfcraft/draw-icons.py [--out packages/pdfcraft]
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


def letters(d, x, y, h, colour, width):
    """The letters PDF, h units high, from x to the right; what they take."""
    cr = d.cr
    w, gap = h * 0.6, h * 0.52
    r = h * 0.29
    cr.new_path()
    cr.move_to(x, y + h)
    cr.line_to(x, y)
    cr.line_to(x + w - r, y)
    cr.arc(x + w - r, y + r, r, -math.pi / 2, math.pi / 2)
    cr.line_to(x, y + 2 * r)
    x += w + gap
    r = h / 2
    cr.move_to(x, y)
    cr.line_to(x + w - r, y)
    cr.arc(x + w - r, y + r, r, -math.pi / 2, math.pi / 2)
    cr.line_to(x, y + h)
    cr.close_path()
    x += w + gap
    cr.move_to(x + w * 0.95, y)
    cr.line_to(x, y)
    cr.line_to(x, y + h)
    cr.move_to(x, y + h * 0.5)
    cr.line_to(x + w * 0.8, y + h * 0.5)
    cr.set_source_rgb(*colour)
    cr.set_line_width(width)
    cr.set_line_cap(cairo.LINE_CAP_SQUARE)
    cr.set_line_join(cairo.LINE_JOIN_MITER)
    cr.stroke()


def text(d, x, y, w, line, mark):
    """Lines of text, the second one marked."""
    if d.size < 24:
        d.rect(x, y, w * 0.7, 2, line)
        d.rect(x, y + 4, w, 3, mark)
        return
    d.rect(x, y, w * 0.55, 1.4, line)
    d.rect(x - 0.8, y + 3, w * 0.86 + 1.6, 3.4, mark)
    d.rect(x, y + 4, w * 0.86, 1.4, line)
    d.rect(x, y + 8, w, 1.4, line)


def classic(d):
    cr = d.cr
    x, y, w, h = d.snapped(2, 2, 28, 28)
    d.round_rect(x, y, w, h, 6.5)
    g = cairo.LinearGradient(x, y, x + w * 0.6, y + h)
    g.add_color_stop_rgb(0, *hexrgb("#f0596b"))
    g.add_color_stop_rgb(1, *hexrgb("#a30f2d"))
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
    px, py, pw, ph = d.snapped(7.5, 5, 17, 22)
    fold = 4.6
    cr.new_path()
    cr.move_to(px + 1.4, py)
    cr.line_to(px + pw - fold, py)
    cr.line_to(px + pw, py + fold)
    cr.arc(px + pw - 1.4, py + ph - 1.4, 1.4, 0, math.pi / 2)
    cr.arc(px + 1.4, py + ph - 1.4, 1.4, math.pi / 2, math.pi)
    cr.arc(px + 1.4, py + 1.4, 1.4, math.pi, math.pi * 1.5)
    cr.close_path()
    cr.set_source_rgb(1, 1, 1)
    cr.fill()
    cr.move_to(px + pw - fold, py)
    cr.line_to(px + pw, py + fold)
    cr.line_to(px + pw - fold, py + fold)
    cr.close_path()
    cr.set_source_rgb(*hexrgb("#e9b9c1"))
    cr.fill()
    text(d, 10, 7.8, 11.6, hexrgb("#a9adbb"), hexrgb("#ffd95e"))
    bx, by, bw, bh = d.snapped(5, 18.2, 22, 6.8 if d.size >= 24 else 5)
    d.round_rect(bx, by, bw, bh, 1.4)
    cr.set_source_rgb(*hexrgb("#4a1020"))
    cr.fill()
    if d.size >= 32:
        letters(d, 11, by + 1.7, 3.5, (1, 1, 1), 0.85)


def cde(d):
    d.page(5, 2, 20, 28, 6)
    text(d, 8, 7, 13.4, d.LINES, d.YELLOW)
    d.box(2, 18.6, 27, 8.4 if d.size >= 24 else 6, d.RED)
    if d.size >= 48:
        letters(d, 9.6, 20.8, 4, (1, 1, 1), 0.95)


def save(d, path):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    d.surf.flush()
    d.surf.write_to_png(path)


def main():
    p = argparse.ArgumentParser(description="Draw the PdfCraft icon.")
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
                                 "apps", "pdfcraft.png"))
        d = look(128)
        draw(d)
        save(d, os.path.join(out, picture))


if __name__ == "__main__":
    main()

#!/usr/bin/env python3
# LikeOS -- draw the icon of the WordCraft package.
#
# A page with a heading, a picture and text around it, and the nib of a
# fountain pen; in two looks:
#
#   icons/hicolor/<size>x<size>/apps/wordcraft.png       LikeOS Classic
#   icons/LikeOS-CDE/<size>x<size>/apps/wordcraft.png    LikeOS CDE
#
# and the pictures of the package itself, icon.png and icon-cde.png.  The
# program carries the same pictures (ports/xorg/packages/wordcraft/adapt.py).
# Everything is original artwork; how shapes look in the two looks comes from
# the drawings of the FileZilla package.
#
# The output is deterministic and committed; run this again after changing
# the drawing:
#
#   packages/wordcraft/draw-icons.py [--out packages/wordcraft]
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
hexrgb, mix = looks.hexrgb, looks.mix
WHITE = looks.WHITE


def layout(d, x, y, w, heading, text, sky, hill):
    """What stands on the page, w units wide."""
    if d.size < 24:
        d.rect(x, y, w, 2.4, heading)
        for i in range(3):
            d.rect(x, y + 5 + i * 4, w * (1, 0.8, 0.55)[i], 1.6, text)
        return
    d.rect(x, y, w * 0.72, 2.4, heading)
    pw, ph = w * 0.42, 6.4
    px, py = x, y + 4.6
    d.rect(px, py, pw, ph, sky)
    d.cr.new_path()
    d.cr.move_to(px, py + ph)
    d.cr.line_to(px + pw * 0.38, py + ph * 0.35)
    d.cr.line_to(px + pw * 0.62, py + ph * 0.7)
    d.cr.line_to(px + pw * 0.78, py + ph * 0.5)
    d.cr.line_to(px + pw, py + ph)
    d.cr.close_path()
    d.cr.set_source_rgb(*hill)
    d.cr.fill()
    rest = x + pw + 1.4
    for i in range(3):
        d.rect(rest, py + i * 2.6, (x + w - rest) * (1, 0.85, 1)[i], 1.2, text)
    for i in range(2):
        d.rect(x, py + ph + 1.6 + i * 2.6, w * (1, 0.55)[i], 1.2, text)


def nib(d, x, y, s, metal, slit, holder):
    """A pen nib with its tip at x, y, pointing down to the left; s units
    long, the holder behind it."""
    def at(along, across):
        # The pen's axis runs up to the right at 45 degrees.
        k = 0.7071 * s
        return (x + (along + across) * k, y - (along - across) * k)

    d.poly([at(0.92, -0.20), at(1.5, -0.20), at(1.5, 0.20), at(0.92, 0.20)],
           holder, hi=[0])
    d.poly([at(0, 0), at(0.5, -0.27), at(0.95, -0.17), at(0.95, 0.17),
            at(0.5, 0.27)], metal, hi=[0])
    if d.size >= 24:
        d.stroke([at(0.06, 0), at(0.52, 0)], slit, max(0.7, 1 / d.k),
                 cairo.LINE_CAP_BUTT)
        d.disc(*at(0.56, 0), max(1.0, 1 / d.k), slit, outline=False,
               bevel=False)


def classic(d):
    cr = d.cr
    x, y, w, h = d.snapped(2, 2, 28, 28)
    d.round_rect(x, y, w, h, 6.5)
    g = cairo.LinearGradient(x, y, x + w * 0.6, y + h)
    g.add_color_stop_rgb(0, *hexrgb("#a878ee"))
    g.add_color_stop_rgb(1, *hexrgb("#4a35a8"))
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
    px, py, pw, ph = d.snapped(6.5, 5.5, 17, 21)
    d.round_rect(px, py, pw, ph, 1.6)
    cr.set_source_rgb(1, 1, 1)
    cr.fill()
    layout(d, 9, 8.4, 12, hexrgb("#5a43c4"), hexrgb("#b4b0d2"),
           hexrgb("#d3e6fb"), hexrgb("#58b48c"))
    if d.size >= 24:
        d.stroke([(9.6, 24.2), (15, 24.2)], hexrgb("#5a43c4"), 1.0)
    nib(d, 15.6, 24.4, 8.6, hexrgb("#f4c04c"), hexrgb("#7a5210"),
        hexrgb("#33285f"))


def cde(d):
    d.page(4, 2, 19, 28, 6)
    layout(d, 7, 7, 12.5, d.ACCENT, d.LINES, d.PALE, d.GREEN)
    if d.size >= 24:
        d.stroke([(7.6, 25.8), (13, 25.8)], d.ACCENT, 1.2)
    nib(d, 13.4, 26, 10.6, d.YELLOW, d.INK, d.STEEL)


def save(d, path):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    d.surf.flush()
    d.surf.write_to_png(path)


def main():
    p = argparse.ArgumentParser(description="Draw the WordCraft icon.")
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
                                 "apps", "wordcraft.png"))
        d = look(128)
        draw(d)
        save(d, os.path.join(out, picture))


if __name__ == "__main__":
    main()

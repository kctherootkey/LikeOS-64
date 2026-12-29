#!/usr/bin/env python3
# LikeOS -- draw the icon of the FilmCraft package.
#
# A clapperboard, with the clips of a film on it and the line that runs over
# them; in two looks:
#
#   icons/hicolor/<size>x<size>/apps/filmcraft.png       LikeOS Classic
#   icons/LikeOS-CDE/<size>x<size>/apps/filmcraft.png    LikeOS CDE
#
# and the pictures of the package itself, icon.png and icon-cde.png.  The
# program carries the same pictures (ports/xorg/packages/filmcraft/adapt.py).
# Everything is original artwork; how shapes look in the two looks comes from
# the drawings of the FileZilla package.
#
# The output is deterministic and committed; run this again after changing
# the drawing:
#
#   packages/filmcraft/draw-icons.py [--out packages/filmcraft]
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


def bar(d, x, y, w, h, dark, light, degrees=0):
    """The striped bar of the clapperboard, turned around its left end."""
    cr = d.cr
    n = 3 if d.size < 24 else 4
    cr.save()
    cr.translate(x, y + h)
    cr.rotate(math.radians(-degrees))
    cr.rectangle(0, -h, w, h)
    cr.clip()
    cr.set_source_rgb(*dark)
    cr.paint()
    cr.set_source_rgb(*light)
    step = w / n
    for i in range(-1, n + 1):
        left = i * step + step * 0.25
        cr.new_path()
        cr.move_to(left, 0)
        cr.line_to(left + step * 0.5, 0)
        cr.line_to(left + step * 0.5 + h, -h)
        cr.line_to(left + h, -h)
        cr.close_path()
        cr.fill()
    cr.restore()


def clips(d, x, y, w, h, colours, line):
    """Two rows of clips with the playhead over them."""
    if d.size < 24:
        d.rect(x, y, w * 0.62, h * 0.42, colours[0])
        d.rect(x + w * 0.3, y + h * 0.58, w * 0.7, h * 0.42, colours[2])
        return
    row = h * 0.38
    d.rect(x, y + h * 0.16, w * 0.44, row, colours[0])
    d.rect(x + w * 0.48, y + h * 0.16, w * 0.52, row, colours[1])
    d.rect(x + w * 0.14, y + h * 0.62, w * 0.62, row, colours[2])
    at = x + w * 0.6
    d.rect(at - 0.6, y, 1.2, h, line)
    d.cr.new_path()
    for px, py in ((-1.9, -0.6), (1.9, -0.6), (0, 2.2)):
        d.cr.line_to(at + px, y + py)
    d.cr.close_path()
    d.cr.set_source_rgb(*line)
    d.cr.fill()


def classic(d):
    cr = d.cr
    x, y, w, h = d.snapped(2, 2, 28, 28)
    d.round_rect(x, y, w, h, 6.5)
    g = cairo.LinearGradient(x, y, x + w * 0.6, y + h)
    g.add_color_stop_rgb(0, *hexrgb("#f26ab0"))
    g.add_color_stop_rgb(1, *hexrgb("#94145f"))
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
    ink, white = hexrgb("#3c1030"), (1, 1, 1)
    bar(d, 6, 8.2, 19.6, 3.7, ink, white, 12)
    px, py, pw, ph = d.snapped(6, 12.4, 20, 13)
    d.round_rect(px, py, pw, ph, 1.4)
    cr.set_source_rgb(*white)
    cr.fill()
    if d.size >= 24:
        bar(d, px, py, pw, 3.4, ink, white)
    top = py + (2.2 if d.size < 24 else 4.8)
    clips(d, px + 1.8, top, pw - 3.6, py + ph - 1.6 - top,
          (hexrgb("#2f7be0"), hexrgb("#f4a62a"), hexrgb("#22a06b")),
          hexrgb("#d6204e"))


def cde(d):
    ink, paper = d.INK, d.PAPER
    bar(d, 2.6, 6.8, 25.5, 4.4, ink, paper, 11)
    d.box(2, 11, 27, 18, d.STEEL)
    if d.size >= 24:
        bar(d, 3.4, 12.4, 24.2, 3.6, ink, paper)
    top = 13.5 if d.size < 24 else 18
    clips(d, 5, top, 21, 27 - top, (d.ACCENT, d.ORANGE, d.GREEN), d.RED)


def save(d, path):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    d.surf.flush()
    d.surf.write_to_png(path)


def main():
    p = argparse.ArgumentParser(description="Draw the FilmCraft icon.")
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
                                 "apps", "filmcraft.png"))
        d = look(128)
        draw(d)
        save(d, os.path.join(out, picture))


if __name__ == "__main__":
    main()

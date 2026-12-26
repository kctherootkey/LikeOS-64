#!/usr/bin/env python3
# LikeOS -- draw the icon of the LightCraft package.
#
# A photo of hills under the sun, and in front of it the sliders it is
# developed with; in two looks:
#
#   icons/hicolor/<size>x<size>/apps/lightcraft.png       LikeOS Classic
#   icons/LikeOS-CDE/<size>x<size>/apps/lightcraft.png    LikeOS CDE
#
# and the pictures of the package itself, icon.png and icon-cde.png.  The
# program carries the same pictures (ports/xorg/packages/lightcraft/adapt.py).
# Everything is original artwork; how shapes look in the two looks comes from
# the drawings of the FileZilla package.
#
# The output is deterministic and committed; run this again after changing
# the drawing:
#
#   packages/lightcraft/draw-icons.py [--out packages/lightcraft]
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


def sliders(d, x, y, w, h, line, knob):
    """Lines with a knob each, at different places."""
    places = (0.68, 0.28) if d.size < 32 else (0.7, 0.28, 0.56)
    r = h / len(places) * (0.36 if d.size < 32 else 0.33)
    for i, at in enumerate(places):
        cy = y + h * (i + 0.5) / len(places)
        d.rect(x, cy - r * 0.32, w, r * 0.64, line)
        d.cr.new_path()
        d.cr.arc(x + w * at, cy, r, 0, 2 * math.pi)
        d.cr.set_source_rgb(*knob)
        d.cr.fill()


def classic(d):
    cr = d.cr
    x, y, w, h = d.snapped(2, 2, 28, 28)
    d.round_rect(x, y, w, h, 6.5)
    g = cairo.LinearGradient(x, y, x + w * 0.6, y + h)
    g.add_color_stop_rgb(0, *hexrgb("#9a7bf5"))
    g.add_color_stop_rgb(1, *hexrgb("#4b28ab"))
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
    px, py, pw, ph = d.snapped(5, 6.5, 22, 16.5)
    d.round_rect(px, py, pw, ph, 1.6)
    cr.set_source_rgb(1, 1, 1)
    cr.fill()
    m = 1.3
    photo(d, px + m, py + m, pw - 2 * m, ph - 2 * m,
          (hexrgb("#5aa8f0"), hexrgb("#d5ecff")), hexrgb("#ffc83d"),
          hexrgb("#4a8f6c"), hexrgb("#2c6b52"))
    small = d.size < 24
    bx, by, bw, bh = d.snapped(*((14, 16, 14, 12) if small else
                                 (15.2, 16.6, 12.6, 10.6)))
    edge = 1 if small else 0.8
    d.round_rect(bx - edge, by - edge, bw + 2 * edge, bh + 2 * edge, 2.6)
    cr.set_source_rgb(1, 1, 1)
    cr.fill()
    d.round_rect(bx, by, bw, bh, 1.9)
    cr.set_source_rgb(*hexrgb("#2a1663"))
    cr.fill()
    sliders(d, bx + 1.8, by + 1, bw - 3.6, bh - 2, hexrgb("#a592e0"),
            hexrgb("#ffc83d"))


def cde(d):
    d.box(2, 4, 28, 21, d.PAPER)
    photo(d, 4.5, 6.5, 23, 16, (d.PALE,), d.YELLOW, d.GREEN, d.ACCENT)
    small = d.size < 24
    x, y, w, h = (14, 16, 16, 14) if small else (15.5, 17, 14.5, 13)
    d.box(x, y, w, h, d.STEEL)
    sliders(d, x + 2.4, y + 1.6, w - 4.8, h - 3.2, d.INK, d.YELLOW)


def save(d, path):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    d.surf.flush()
    d.surf.write_to_png(path)


def main():
    p = argparse.ArgumentParser(description="Draw the LightCraft icon.")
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
                                 "apps", "lightcraft.png"))
        d = look(128)
        draw(d)
        save(d, os.path.join(out, picture))


if __name__ == "__main__":
    main()

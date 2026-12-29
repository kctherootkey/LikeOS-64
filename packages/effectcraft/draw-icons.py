#!/usr/bin/env python3
# LikeOS -- draw the icon of the EffectCraft package.
#
# A star that flies through a picture, and under it the keys on the line of
# time that move it; in two looks:
#
#   icons/hicolor/<size>x<size>/apps/effectcraft.png       LikeOS Classic
#   icons/LikeOS-CDE/<size>x<size>/apps/effectcraft.png    LikeOS CDE
#
# and the pictures of the package itself, icon.png and icon-cde.png.  The
# program carries the same pictures (ports/xorg/packages/effectcraft/adapt.py).
# Everything is original artwork; how shapes look in the two looks comes from
# the drawings of the FileZilla package.
#
# The output is deterministic and committed; run this again after changing
# the drawing:
#
#   packages/effectcraft/draw-icons.py [--out packages/effectcraft]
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


def star(d, cx, cy, r, colour, alpha=1.0, edge=None):
    cr = d.cr
    cr.new_path()
    for i in range(10):
        far = r if i % 2 == 0 else r * 0.46
        turn = math.radians(-90 + 36 * i + 10)
        cr.line_to(cx + far * math.cos(turn), cy + far * math.sin(turn))
    cr.close_path()
    if edge:
        cr.set_source_rgb(*edge)
        cr.set_line_width(1.6)
        cr.stroke_preserve()
    cr.set_source_rgba(*colour, alpha)
    cr.fill()


def flight(d, x, y, w, h, colour, trail, edge=None):
    """The star, and where it was before."""
    big = min(w, h)
    if d.size < 24:
        d.stroke([(x + w * 0.1, y + h * 0.86), (x + w * 0.5, y + h * 0.6)],
                 trail, 2)
        star(d, x + w * 0.62, y + h * 0.5, big * 0.5, colour)
        return
    for i, (at, up, size) in enumerate((
            (0.1, 0.84, 0.13), (0.25, 0.72, 0.19), (0.43, 0.58, 0.26))):
        star(d, x + w * at, y + h * up, big * size, trail, 0.4 + 0.25 * i)
    star(d, x + w * 0.7, y + h * 0.44, big * 0.42, colour, edge=edge)


def keys(d, x, y, w, line, colours, edge=None):
    """The line of time with a key wherever something changes."""
    cr = d.cr
    small = d.size < 24
    d.rect(x, y - (0.8 if small else 0.5), w, 1.6 if small else 1, line)
    r = 2.6 if small else 2.3
    places = (0.2, 0.8) if small else (0.1, 0.42, 0.9)
    for at, colour in zip(places, colours):
        cx = x + w * at
        cr.new_path()
        for px, py in ((0, -r), (r, 0), (0, r), (-r, 0)):
            cr.line_to(cx + px, y + py)
        cr.close_path()
        if edge:
            cr.set_source_rgb(*edge)
            cr.set_line_width(1.4)
            cr.stroke_preserve()
        cr.set_source_rgb(*colour)
        cr.fill()


def classic(d):
    cr = d.cr
    x, y, w, h = d.snapped(2, 2, 28, 28)
    d.round_rect(x, y, w, h, 6.5)
    g = cairo.LinearGradient(x, y, x + w * 0.6, y + h)
    g.add_color_stop_rgb(0, *hexrgb("#ffd95a"))
    g.add_color_stop_rgb(1, *hexrgb("#c98500"))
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
    # The picture, in a white frame.
    px, py, pw, ph = d.snapped(5.4, 5.6, 21.2, 13.8)
    d.round_rect(px, py, pw, ph, 1.6)
    cr.set_source_rgb(1, 1, 1)
    cr.fill()
    rim = 0 if d.size < 24 else 1
    d.round_rect(px + rim, py + rim, pw - 2 * rim, ph - 2 * rim, 0.9)
    g = cairo.LinearGradient(px, py, px + pw, py + ph)
    g.add_color_stop_rgb(0, *hexrgb("#4a2fa8"))
    g.add_color_stop_rgb(1, *hexrgb("#17123f"))
    cr.set_source(g)
    cr.fill()
    flight(d, px + 2.2, py + 1.6, pw - 4.4, ph - 3.2, (1, 1, 1),
           hexrgb("#ff8fd0"))
    # The line of time.
    kx, ky, kw, kh = d.snapped(5.4, 20.8, 21.2, 5.8)
    d.round_rect(kx, ky, kw, kh, 1.6)
    cr.set_source_rgb(1, 1, 1)
    cr.fill()
    keys(d, kx + 2, ky + kh / 2, kw - 4, hexrgb("#a9b1c6"),
         (hexrgb("#2f7be0"), hexrgb("#22a06b"), hexrgb("#d6204e")))


def cde(d):
    d.box(2, 3, 27, 18, d.STEEL)
    d.box(4, 5, 23, 14, d.INK, raised=False, outline=False)
    flight(d, 5.6, 6, 20, 12, d.YELLOW, d.ORANGE)
    d.box(2, 22, 27, 7, d.STEEL)
    keys(d, 4, 25.5, 23, d.INK, (d.ACCENT, d.GREEN, d.RED), d.INK)


def save(d, path):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    d.surf.flush()
    d.surf.write_to_png(path)


def main():
    p = argparse.ArgumentParser(description="Draw the EffectCraft icon.")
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
                                 "apps", "effectcraft.png"))
        d = look(128)
        draw(d)
        save(d, os.path.join(out, picture))


if __name__ == "__main__":
    main()

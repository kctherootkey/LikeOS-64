#!/usr/bin/env python3
# LikeOS -- draw the icon of the DeckCraft package.
#
# A slide with a title, a few points and a chart, and the button that starts the
# show in front of it; in two looks:
#
#   icons/hicolor/<size>x<size>/apps/deckcraft.png       LikeOS Classic
#   icons/LikeOS-CDE/<size>x<size>/apps/deckcraft.png    LikeOS CDE
#
# and the pictures of the package itself, icon.png and icon-cde.png.  The
# program carries the same pictures (ports/xorg/packages/deckcraft/adapt.py).
# Everything is original artwork; how shapes look in the two looks comes from
# the drawings of the FileZilla package.
#
# The output is deterministic and committed; run this again after changing
# the drawing:
#
#   packages/deckcraft/draw-icons.py [--out packages/deckcraft]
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


def pie(d, cx, cy, r, parts):
    """Parts of a circle, from the top clockwise; (share, colour) each."""
    at = -math.pi / 2
    for share, colour in parts:
        to = at + 2 * math.pi * share
        d.cr.new_path()
        d.cr.move_to(cx, cy)
        d.cr.arc(cx, cy, r, at, to)
        d.cr.close_path()
        d.cr.set_source_rgb(*colour)
        d.cr.fill()
        at = to


def slide(d, x, y, w, title, line, parts, up=0):
    """What is on the slide: a title over points and a chart, that many units
    higher."""
    if d.size < 24:
        d.rect(x, y, w * 0.7, 2, title)
        d.rect(x, y + 4, w * 0.4, 2, line)
        d.rect(x, y + 8, w * 0.4, 2, line)
        return
    d.rect(x, y, w * (0.5 if up else 0.62), 1.9, title)
    for i, part in enumerate((0.42, 0.36, 0.42)):
        d.rect(x, y + 4.4 + 3.1 * i, w * part, 1.3, line)
    pie(d, x + w * 0.76, y + 7.4 - up, w * 0.2, parts)


def play(d, cx, cy, r, colour):
    """The triangle that starts the show."""
    d.cr.new_path()
    d.cr.move_to(cx - r * 0.55, cy - r * 0.9)
    d.cr.line_to(cx + r * 0.95, cy)
    d.cr.line_to(cx - r * 0.55, cy + r * 0.9)
    d.cr.close_path()
    d.cr.set_source_rgb(*colour)
    d.cr.fill()


def classic(d):
    cr = d.cr
    x, y, w, h = d.snapped(2, 2, 28, 28)
    d.round_rect(x, y, w, h, 6.5)
    g = cairo.LinearGradient(x, y, x + w * 0.6, y + h)
    g.add_color_stop_rgb(0, *hexrgb("#ffa04d"))
    g.add_color_stop_rgb(1, *hexrgb("#d24a0e"))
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
    px, py, pw, ph = d.snapped(5, 7, 22, 15.5)
    d.round_rect(px, py, pw, ph, 1.6)
    cr.set_source_rgb(1, 1, 1)
    cr.fill()
    slide(d, 7.5, 9.4, 17, hexrgb("#c2480f"), hexrgb("#c9b3a6"),
          ((0.42, hexrgb("#2f7be0")), (0.33, hexrgb("#f4b63c")),
           (0.25, hexrgb("#e8623b"))), 2.4)
    small = d.size < 24
    cx, cy, r = (22, 22, 6) if small else (22.4, 22.2, 4.9)
    d.cr.arc(cx, cy, r + (0.9 if small else 0.8), 0, 2 * math.pi)
    cr.set_source_rgb(1, 1, 1)
    cr.fill()
    d.cr.arc(cx, cy, r, 0, 2 * math.pi)
    cr.set_source_rgb(*hexrgb("#5a2308"))
    cr.fill()
    play(d, cx, cy, r * 0.58, (1, 1, 1))


def cde(d):
    d.box(2, 4, 28, 20, d.PAPER)
    slide(d, 5, 7, 21, d.ORANGE, d.LINES,
          ((0.42, d.ACCENT), (0.33, d.YELLOW), (0.25, d.RED)))
    small = d.size < 24
    x, y, s = (16, 16, 14) if small else (18, 18, 11.5)
    d.box(x, y, s, s, d.ORANGE)
    play(d, x + s / 2, y + s / 2, s * 0.3, d.INK)


def save(d, path):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    d.surf.flush()
    d.surf.write_to_png(path)


def main():
    p = argparse.ArgumentParser(description="Draw the DeckCraft icon.")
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
                                 "apps", "deckcraft.png"))
        d = look(128)
        draw(d)
        save(d, os.path.join(out, picture))


if __name__ == "__main__":
    main()

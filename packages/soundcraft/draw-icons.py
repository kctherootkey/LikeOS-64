#!/usr/bin/env python3
# LikeOS -- draw the icon of the SoundCraft package.
#
# The faders of a mixer, and above them the wave of the sound; in two looks:
#
#   icons/hicolor/<size>x<size>/apps/soundcraft.png       LikeOS Classic
#   icons/LikeOS-CDE/<size>x<size>/apps/soundcraft.png    LikeOS CDE
#
# and the pictures of the package itself, icon.png and icon-cde.png.  The
# program carries the same pictures (ports/xorg/packages/soundcraft/adapt.py).
# Everything is original artwork; how shapes look in the two looks comes from
# the drawings of the FileZilla package.
#
# The output is deterministic and committed; run this again after changing
# the drawing:
#
#   packages/soundcraft/draw-icons.py [--out packages/soundcraft]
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


def wave(d, x, y, w, h, colour):
    """A sound as upright bars around a middle line."""
    levels = ((0.45, 1, 0.6, 0.85, 0.4) if d.size < 24 else
              (0.22, 0.5, 0.86, 0.55, 1, 0.7, 0.34, 0.62, 0.9, 0.46, 0.24))
    step = w / (len(levels) - 0.4)
    for i, level in enumerate(levels):
        high = h * level
        d.rect(x + i * step, y + (h - high) / 2, step * 0.6, high, colour)


def faders(d, x, y, w, h, slot, caps, edge=None):
    """The slots of a mixer with a cap on each, every one at its own level."""
    places = (0.58, 0.16, 0.4, 0.7)
    n = 3 if d.size < 32 else 4
    step = w / n
    for i in range(n):
        middle = x + (i + 0.5) * step
        wide = 1.6 if d.size < 24 else 1.1
        d.rect(middle - wide / 2, y, wide, h, slot)
        cw, ch = step * 0.74, h * (0.34 if d.size < 24 else 0.27)
        cy = y + (h - ch) * places[i]
        if edge:
            d.rect(middle - cw / 2 - 0.5, cy - 0.5, cw + 1, ch + 1, edge)
        d.rect(middle - cw / 2, cy, cw, ch, caps[i])
        if d.size >= 48:
            d.rect(middle - cw / 2, cy + ch / 2 - 0.3, cw, 0.6, (1, 1, 1))


def classic(d):
    cr = d.cr
    x, y, w, h = d.snapped(2, 2, 28, 28)
    d.round_rect(x, y, w, h, 6.5)
    g = cairo.LinearGradient(x, y, x + w * 0.6, y + h)
    g.add_color_stop_rgb(0, *hexrgb("#6f819f"))
    g.add_color_stop_rgb(1, *hexrgb("#18233b"))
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
    wave(d, 6.4, 4.6, 19.2, 7.2, (1, 1, 1))
    px, py, pw, ph = d.snapped(6, 13.2, 20, 13)
    d.round_rect(px, py, pw, ph, 1.4)
    cr.set_source_rgb(1, 1, 1)
    cr.fill()
    faders(d, px + 1, py + 1.6, pw - 2, ph - 3.2, hexrgb("#a9b1c6"),
           (hexrgb("#2f7be0"), hexrgb("#f4a62a"), hexrgb("#22a06b"),
            hexrgb("#d6204e")))


def cde(d):
    wave(d, 4, 1.6, 24, 8.6, d.INK)
    d.box(2, 11, 27, 18, d.STEEL)
    faders(d, 4, 13.6, 23, 12.8, d.INK,
           (d.ACCENT, d.ORANGE, d.GREEN, d.RED), d.PAPER)


def save(d, path):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    d.surf.flush()
    d.surf.write_to_png(path)


def main():
    p = argparse.ArgumentParser(description="Draw the SoundCraft icon.")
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
                                 "apps", "soundcraft.png"))
        d = look(128)
        draw(d)
        save(d, os.path.join(out, picture))


if __name__ == "__main__":
    main()

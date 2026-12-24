#!/usr/bin/env python3
# LikeOS -- draw the two pictures of the OpenSSH package.
#
#   icon.png       LikeOS Classic: the tile of the terminal's icon with a
#                  padlock on it
#   icon-cde.png   LikeOS CDE: the workstation terminal and a padlock
#
# OpenSSH has no window and no entry in the menus, so there is no icon of it in
# the icon themes: these are for the package installer and the application
# manager only.  They are drawn with the functions the two icon themes are
# drawn with (res/xorg/icons/draw-icons.py, gen-cde-icons.py) and committed;
# run this again after changing a drawing.
#
# Host requirements: Python 3 with pycairo, Pillow and PyGObject with librsvg,
# as for the icon themes.
#
# Copyright (C) 2026 The LikeOS Project

import importlib.util
import os
import sys

import cairo

sys.dont_write_bytecode = True  # leave no cache in the tree

HERE = os.path.dirname(os.path.abspath(__file__))
ICONS = os.path.join(HERE, "../../res/xorg/icons")
SIZE = 128


def load(name):
    spec = importlib.util.spec_from_file_location(
        name.replace("-", "_"), os.path.join(ICONS, name + ".py"))
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def classic(path):
    art, gen = load("draw-icons"), load("gen-icons")
    cv = art.Cv(None)
    art.a_terminal(cv)
    # The padlock: a dark edge around it keeps it off the tile's text.
    body = art.rr(35, 37, 55, 54, 3.5)
    bow = "M39.5 38V32.5a5.5 5.5 0 0 1 11 0V38"
    cv.path(bow, stroke="#141a26", sw=7.4, cap="butt")
    cv.path(body, fill="#141a26", stroke="#141a26", sw=3.4)
    cv.path(bow, stroke=cv.vgrad(27, 38, "#eef2f8", "#b4bdcc"), sw=3.6,
            cap="butt")
    cv.path(body, fill=cv.vgrad(37, 54, "#ffd45e", "#f0a01e"))
    cv.path(art.rr(35.5, 37.5, 54.5, 53.5, 3), stroke="#ffffff", sw=1, op=0.35)
    cv.path(art.circ(45, 44, 2.2), fill="#5b3a06")
    cv.path("M45 45V49.5", stroke="#5b3a06", sw=2.2)
    data = cv.svg("The OpenSSH package's icon.").encode()
    gen.svg_to_image(data, SIZE).save(path)


def cde_look(path):
    cde = load("gen-cde-icons")
    d = cde.Icon(SIZE)
    cde.a_terminal(d)
    for colour, width in ((cde.INK, 3.4), (cde.STEEL, 2.0)):
        d.stroke([(19.5, 20), (19.5, 15.8), (21.2, 14), (25.3, 14),
                  (27, 15.8), (27, 20)], colour, width, cairo.LINE_CAP_BUTT)
    d.box(16, 19, 14.5, 11, cde.YELLOW)
    d.disc(23.25, 23.4, 1.5, cde.INK, outline=False, bevel=False)
    d.rect(22.6, 23.6, 1.3, 3.6, cde.INK)
    d.surf.write_to_png(path)


if __name__ == "__main__":
    classic(os.path.join(HERE, "icon.png"))
    cde_look(os.path.join(HERE, "icon-cde.png"))

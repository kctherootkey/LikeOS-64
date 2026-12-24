#!/usr/bin/env python3
# LikeOS -- draw the icons of the FileZilla package.
#
# FileZilla on LikeOS has two icon sets of its own, one for each look of the
# desktop, and switches between them with the desktop's theme:
#
#   icons/likeos-classic/   LikeOS Classic: soft colours, round corners
#   icons/likeos-cde/       LikeOS CDE: outlined, bevelled pictures
#
# in the layout FileZilla wants (theme.xml, <size>x<size>/<name>.png), the
# program's icon for the desktop in every size of the icon themes
#
#   icons/desktop/hicolor/<size>x<size>/apps/filezilla.png,
#   icons/desktop/LikeOS-CDE/...
#
# and the two pictures of the package itself, icon.png and icon-cde.png.
#
# Every picture is composed below once, on a 32-unit grid, from a few basic
# shapes; the two looks differ in how they draw the shapes.  Those of the CDE
# look are the ones the CDE icon theme is drawn with
# (res/xorg/icons/gen-cde-icons.py).  Everything is original artwork.
#
# The output is deterministic and committed, like the icon themes; run this
# again after changing a drawing:
#
#   packages/filezilla/draw-icons.py [--out packages/filezilla]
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
CDE_SOURCE = os.path.join(HERE, "../../res/xorg/icons/gen-cde-icons.py")

# 12 is what the buttons beside text fields use, 16 the lists and the status
# bar, 24 the tool bar; the others are for other tool bar sizes and dialogs.
SET_SIZES = [12, 16, 20, 24, 32, 48, 64]
APP_SIZES = [16, 20, 22, 24, 32, 48, 64, 96, 128, 256]


def load_cde():
    spec = importlib.util.spec_from_file_location("cde_icons", CDE_SOURCE)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


cde = load_cde()
hexrgb, mix = cde.hexrgb, cde.mix
WHITE, BLACK = cde.WHITE, cde.BLACK


# ---------------------------------------------------------------------------
# The two looks.  Both have the same drawing calls and the same colour names.
# ---------------------------------------------------------------------------

class Cde(cde.Icon):
    INK = cde.INK
    PAPER = cde.PAPER
    STEEL = cde.STEEL
    SLOT = cde.GRAPHITE
    ACCENT = cde.BLUE
    PALE = cde.SKY
    GREEN = cde.GREEN
    RED = cde.RED
    YELLOW = cde.YELLOW
    ORANGE = cde.ORANGE
    LINES = cde.GRAPHITE
    classic = False

    def folder(self):
        cde.folder(self)

    def folder_open(self):
        cde.folder_open(self)

    def page(self, x=6, y=2, w=20, h=28, fold=7):
        self.poly([(x, y), (x + w - fold, y), (x + w, y + fold),
                   (x + w, y + h), (x, y + h)], self.PAPER, hi=[4])
        self.poly([(x + w - fold, y), (x + w, y + fold),
                   (x + w - fold, y + fold)], cde.dark(self.PAPER))

    def rack(self, x, y, w, h, lamp):
        self.box(x, y, w, h, self.STEEL)
        self.rect(x + 4, y + h / 2 - 0.8, w * 0.45, 1.6, self.SLOT)
        self.rect(x + w - 6, y + h / 2 - 1.2, 2.5, 2.5, lamp)

    def pointer(self, pts):
        """A small arrow head on a button or header, whatever its colour."""
        self.poly(pts, self.STEEL, hi=[0])


class Classic(cde.Icon):
    INK = hexrgb("#3a4456")
    PAPER = hexrgb("#ffffff")
    STEEL = hexrgb("#525e74")
    SLOT = hexrgb("#8d97a8")
    ACCENT = hexrgb("#2a5bd7")
    PALE = hexrgb("#a9c8fb")
    GREEN = hexrgb("#1f9d55")
    RED = hexrgb("#d63a3a")
    YELLOW = hexrgb("#f0a81c")
    ORANGE = hexrgb("#e8743b")
    LINES = hexrgb("#aab4c4")
    EDGE = hexrgb("#98a3b5")
    classic = True

    def __init__(self, size):
        super().__init__(size)
        # Round shapes need smooth edges at every size.
        self.cr.set_antialias(cairo.ANTIALIAS_BEST)
        self.cr.set_line_join(cairo.LINE_JOIN_ROUND)

    # --- shapes ---------------------------------------------------------
    def fill(self, y0, y1, colour):
        """Paints the path, a little lighter at the top."""
        g = cairo.LinearGradient(0, y0, 0, y1)
        g.add_color_stop_rgb(0, *mix(colour, WHITE, 0.16))
        g.add_color_stop_rgb(1, *colour)
        self.cr.set_source(g)
        self.cr.fill_preserve()

    def edge(self, colour):
        """A line of one pixel along the inside of the path."""
        cr = self.cr
        cr.save()
        cr.clip_preserve()
        cr.set_source_rgb(*colour)
        cr.set_line_width(2 / self.k)
        cr.stroke()
        cr.restore()

    def round_rect(self, x, y, w, h, r):
        cr = self.cr
        r = min(r, w / 2, h / 2)
        cr.new_sub_path()
        cr.arc(x + w - r, y + r, r, -math.pi / 2, 0)
        cr.arc(x + w - r, y + h - r, r, 0, math.pi / 2)
        cr.arc(x + r, y + h - r, r, math.pi / 2, math.pi)
        cr.arc(x + r, y + r, r, math.pi, math.pi * 1.5)
        cr.close_path()

    def snapped(self, x, y, w, h):
        k = self.k
        x0, y0 = round(x * k), round(y * k)
        x1 = max(x0 + 1, round((x + w) * k))
        y1 = max(y0 + 1, round((y + h) * k))
        return x0 / k, y0 / k, (x1 - x0) / k, (y1 - y0) / k

    def box(self, x, y, w, h, face, raised=True, outline=True, bevel=True,
            edge=None):
        x, y, w, h = self.snapped(x, y, w, h)
        self.round_rect(x, y, w, h, 2.0 if min(w, h) * self.k > 5 else 0)
        self.fill(y, y + h, face)
        if outline and face == self.PAPER:
            self.edge(self.EDGE)
        self.cr.new_path()

    def rect(self, x, y, w, h, colour):
        x, y, w, h = self.snapped(x, y, w, h)
        self.cr.rectangle(x, y, w, h)
        self.cr.set_source_rgb(*colour)
        self.cr.fill()

    def poly(self, pts, face, outline=True, edge=None, hi=None):
        self.path(pts)
        ys = [p[1] for p in pts]
        self.fill(min(ys), max(ys), face)
        if outline and face == self.PAPER:
            self.edge(self.EDGE)
        else:
            # Rounds the corners off.
            self.cr.set_line_width(1.0)
            self.cr.stroke()
        self.cr.new_path()

    def disc(self, cx, cy, r, face, outline=True, bevel=True, raised=True,
             edge=None):
        self.cr.new_sub_path()
        self.cr.arc(cx, cy, r, 0, 2 * math.pi)
        self.fill(cy - r, cy + r, face)
        if outline and face == self.PAPER:
            self.edge(self.EDGE)
        self.cr.new_path()

    def stroke(self, pts, colour, width, cap=cairo.LINE_CAP_ROUND,
               closed=False):
        super().stroke(pts, colour, width, cairo.LINE_CAP_ROUND, closed)

    # --- objects ----------------------------------------------------------
    FOLDER_BACK = hexrgb("#2a5bd7")
    FOLDER_FRONT = hexrgb("#4a82f0")

    def folder_back(self):
        self.poly([(2.5, 6), (12, 6), (15, 9), (29.5, 9), (29.5, 20),
                   (2.5, 20)], self.FOLDER_BACK)

    def folder(self):
        self.folder_back()
        self.box(2, 11, 28, 16.5, self.FOLDER_FRONT)

    def folder_open(self):
        self.folder_back()
        self.box(5, 7.5, 21, 12, self.PAPER)
        self.poly([(6, 14), (30.5, 14), (27, 27), (2.5, 27)],
                  self.FOLDER_FRONT)

    def page(self, x=6, y=2, w=20, h=28, fold=7):
        self.poly([(x, y), (x + w - fold, y), (x + w, y + fold),
                   (x + w, y + h), (x, y + h)], self.PAPER)
        self.poly([(x + w - fold, y), (x + w, y + fold),
                   (x + w - fold, y + fold)], self.LINES)

    def rack(self, x, y, w, h, lamp):
        self.box(x, y, w, h, self.STEEL)
        self.rect(x + 4, y + h / 2 - 0.8, w * 0.4, 1.6, self.SLOT)
        self.disc(x + w - 5, y + h / 2, 1.6, lamp)

    def pointer(self, pts):
        self.poly(pts, self.INK)


# ---------------------------------------------------------------------------
# Parts.
# ---------------------------------------------------------------------------

def turned(pts, cx, cy, quarter):
    """The points turned clockwise by quarters of a circle."""
    for _ in range(quarter % 4):
        pts = [(cx - (y - cy), cy + (x - cx)) for x, y in pts]
    return pts


UP, RIGHT, DOWN, LEFT = range(4)


def arrow(d, cx, cy, s, direction, colour):
    h, shaft = s / 2, s * 0.19
    d.poly(turned([(cx, cy - h), (cx + h * 0.92, cy), (cx + shaft, cy),
                   (cx + shaft, cy + h), (cx - shaft, cy + h),
                   (cx - shaft, cy), (cx - h * 0.92, cy)],
                  cx, cy, direction), colour)


def plus(d, cx, cy, s, colour):
    a, b = s / 2, s * 0.17
    d.poly([(cx - b, cy - a), (cx + b, cy - a), (cx + b, cy - b),
            (cx + a, cy - b), (cx + a, cy + b), (cx + b, cy + b),
            (cx + b, cy + a), (cx - b, cy + a), (cx - b, cy + b),
            (cx - a, cy + b), (cx - a, cy - b), (cx - b, cy - b)], colour)


def cross(d, cx, cy, s, colour, width):
    a = s / 2
    d.stroke([(cx - a, cy - a), (cx + a, cy + a)], colour, width,
             cairo.LINE_CAP_BUTT)
    d.stroke([(cx + a, cy - a), (cx - a, cy + a)], colour, width,
             cairo.LINE_CAP_BUTT)


def lines(d, x, y, w, rows, step, colours=None):
    for i in range(rows):
        d.rect(x, y + i * step, w * (1, 0.8, 0.9, 0.6)[i % 4],
               max(1.4, 1 / d.k), (colours or [d.LINES])[i % len(colours or [0])])


def question(d, cx, cy, s, colour, width):
    """A question mark s units high."""
    r = s * 0.25
    top = cy - s / 2 + r
    cr = d.cr
    cr.new_path()
    cr.arc(cx, top, r, math.pi, math.pi * 2.35)
    cr.line_to(cx, cy + s * 0.18)
    cr.set_source_rgb(*colour)
    cr.set_line_width(d.stroke_w(width))
    cr.set_line_cap(cairo.LINE_CAP_BUTT)
    cr.stroke()
    q = d.stroke_w(width)
    d.rect(cx - q / 2, cy + s * 0.36, q, q, colour)


def turn_arrows(d, cx, cy, r, colour, width, first=0.0):
    """Two arrows that chase each other round a circle."""
    if not d.classic and d.size >= 16:
        d.arc(cx, cy, r, 0, 2 * math.pi, d.INK, width + 2 * d.line)
    for half in (0, 1):
        a = first + half * math.pi
        gap = 0.75
        d.arc(cx, cy, r, a + gap, a + math.pi, colour, width)
    if not d.classic:
        # The gaps in the dark ring under the arrows.
        d.cr.save()
        d.cr.set_operator(cairo.OPERATOR_CLEAR)
        for half in (0, 1):
            a = first + half * math.pi
            d.cr.new_sub_path()
            d.cr.arc(cx, cy, r, a + 0.12, a + 0.62)
            d.cr.set_line_width(width + 4 * d.line)
            d.cr.stroke()
        d.cr.restore()
    for half in (0, 1):
        a = first + half * math.pi
        px, py = cx + r * math.cos(a), cy + r * math.sin(a)
        tx, ty = -math.sin(a), math.cos(a)
        nx, ny = math.cos(a), math.sin(a)
        s = width * 1.25
        d.poly([(px + tx * s * 1.25, py + ty * s * 1.25),
                (px + nx * s, py + ny * s),
                (px - nx * s, py - ny * s)], colour)


def plug(d, x, y, flip=False):
    """One half of a connector, 12 units wide."""
    s = -1 if flip else 1

    def part(px, py, w, h, colour):
        d.box(px if s > 0 else px - w, py, w, h, colour, bevel=w > 4)

    part(x, y + 3.5, 4, 3, d.SLOT)
    part(x + s * 3, y, 7, 10, d.ACCENT)
    if not flip:
        part(x + 10, y + 1.5, 3, 2.4, d.YELLOW)
        part(x + 10, y + 6, 3, 2.4, d.YELLOW)


def window(d, part):
    """The program's window with one of its parts marked."""
    d.box(2, 4, 28, 24, d.PAPER)
    d.rect(3.5, 5.5, 25, 3, d.LINES)
    m = d.ACCENT
    if part == "log":
        d.rect(4.5, 10, 23, 6.5, m)
        d.rect(6, 12, 14, 1.4, d.PALE)
        d.rect(6, 14.2, 10, 1.2, d.PALE)
        d.rect(4.5, 18.5, 10.5, 7, d.LINES)
        d.rect(17, 18.5, 10.5, 7, d.LINES)
    elif part == "queue":
        d.rect(4.5, 10, 10.5, 7, d.LINES)
        d.rect(17, 10, 10.5, 7, d.LINES)
        d.rect(4.5, 19, 23, 6.5, m)
        d.rect(6, 21, 14, 1.4, d.PALE)
        d.rect(6, 23.2, 10, 1.2, d.PALE)
    else:
        x, other = (4.5, 17) if part == "local" else (17, 4.5)
        d.rect(other, 10, 10.5, 15.5, d.LINES)
        d.rect(x, 10, 10.5, 15.5, m)
        d.rect(x + 1.5, 12, 4, 1.5, d.PALE)
        for i in range(3):
            d.rect(x + 4, 15 + i * 3, 4.5, 1.5, d.PALE)


# ---------------------------------------------------------------------------
# The icons, by the names FileZilla knows them by.
# ---------------------------------------------------------------------------

def i_file(d):
    d.page()
    if d.size >= 16:
        lines(d, 9.5, 12, 13, 5, 3)


def i_ascii(d):
    d.page()
    cx, b = 16, 25
    w = 2.6
    d.stroke([(cx - 5, b), (cx, b - 13), (cx + 5, b)], d.ACCENT, w,
             cairo.LINE_CAP_BUTT)
    d.stroke([(cx - 3, b - 4.5), (cx + 3, b - 4.5)], d.ACCENT, 2.2)


def i_binary(d):
    d.page()
    y0, y1 = 12.5, 25
    d.stroke([(9.5, y0), (14, y0), (14, y1), (9.5, y1)], d.GREEN, 2.2,
             closed=True)
    d.stroke([(18.5, y0 + 1), (21, y0), (21, y1)], d.GREEN, 2.4,
             cairo.LINE_CAP_BUTT)


def i_auto(d):
    d.page()
    turn_arrows(d, 16, 19, 5.5, d.ORANGE, 2.4)


def ribbon(d, x, w, h, colour):
    d.poly([(x, 3), (x + w, 3), (x + w, 3 + h), (x + w / 2, 3 + h * 0.76),
            (x, 3 + h)], colour)


def i_bookmark(d):
    ribbon(d, 9, 14, 26, d.RED)


def i_bookmarks(d):
    ribbon(d, 14, 12, 21, d.ACCENT)
    ribbon(d, 6, 12, 26, d.RED)


def i_cancel(d):
    d.disc(16, 16, 13, d.RED)
    cross(d, 16, 16, 10, WHITE, 3.4)


def i_close(d):
    if d.classic:
        cross(d, 16, 16, 15, d.INK, 3.2)
    else:
        # In relief, to be seen on every colour of button.
        cross(d, 16, 16, 18, d.INK, 7.5)
        cross(d, 16, 16, 17, d.STEEL, 3.0)


def i_compare(d):
    for x, cols in ((2, [d.LINES, d.GREEN, d.LINES, d.LINES]),
                    (17.5, [d.LINES, d.LINES, d.RED, d.LINES])):
        d.box(x, 4, 13, 24, d.PAPER)
        for i, c in enumerate(cols):
            d.rect(x + 2.5, 8 + i * 4.6, 8, 2.2, c)


def i_disconnect(d):
    plug(d, 1, 4)
    plug(d, 31, 4, flip=True)
    if d.size >= 16:
        d.disc(16, 23.5, 7, d.RED)
        cross(d, 16, 23.5, 5.5, WHITE, 2.4)


def i_reconnect(d):
    plug(d, 5, 4)
    plug(d, 27.5, 4, flip=True)
    turn_arrows(d, 16, 23.5, 5, d.GREEN, 2.6)


def i_download(d):
    arrow(d, 16, 16, 26, DOWN, d.GREEN)


def i_upload(d):
    arrow(d, 16, 16, 26, UP, d.ACCENT)


def i_downloadadd(d):
    arrow(d, 13, 14, 22, DOWN, d.GREEN)
    plus(d, 24, 24, 12, d.YELLOW)


def i_uploadadd(d):
    arrow(d, 13, 14, 22, UP, d.ACCENT)
    plus(d, 24, 24, 12, d.YELLOW)


def i_synctransfer(d):
    arrow(d, 9.5, 14, 19, UP, d.ACCENT)
    arrow(d, 22.5, 18, 19, DOWN, d.GREEN)


def i_dropdown(d):
    d.pointer([(6, 11), (26, 11), (16, 23)])


def i_filter(d):
    d.poly([(3, 4), (29, 4), (19, 16), (19, 28), (13, 24), (13, 16)],
           d.YELLOW, hi=[0])


def i_find(d):
    d.stroke([(19, 19), (27, 27)], d.INK, 5)
    d.disc(12.5, 12.5, 10, d.STEEL)
    d.disc(12.5, 12.5, 7, d.PALE, raised=False)


def i_folder(d):
    d.folder_open()


def i_folderclosed(d):
    d.folder()


def i_folderup(d):
    d.folder()
    arrow(d, 16, 19.5, 13, UP, d.PAPER if d.classic else d.GREEN)


def i_folderback(d):
    d.folder()
    arrow(d, 16, 19.5, 13, LEFT, d.PAPER if d.classic else d.GREEN)


def i_help(d):
    d.disc(16, 16, 13, d.ACCENT)
    question(d, 16, 16, 16, WHITE, 3)


def i_leds(d):
    """Two lamps, lit on the left and dark on the right: sending above,
    receiving below."""
    for row, colour in enumerate((d.RED, d.GREEN)):
        for col, lit in enumerate((True, False)):
            face = mix(colour, WHITE, 0.15) if lit else mix(colour, BLACK, 0.6)
            cx, cy = 8 + col * 16, 8 + row * 16
            d.disc(cx, cy, 5.5, face)
            if lit and d.size >= 24:
                d.disc(cx - 1.6, cy - 1.6, 1.4, mix(colour, WHITE, 0.75),
                       outline=False, bevel=False)


def i_lock(d):
    d.arc(16, 12, 6.5, math.pi, 2 * math.pi, d.INK if d.classic else d.INK, 4)
    d.stroke([(9.5, 12), (9.5, 16)], d.INK, 4, cairo.LINE_CAP_BUTT)
    d.stroke([(22.5, 12), (22.5, 16)], d.INK, 4, cairo.LINE_CAP_BUTT)
    d.box(5, 14, 22, 15, d.YELLOW)
    d.rect(14.8, 19, 2.4, 5.5, d.INK)


def i_logview(d):
    window(d, "log")


def i_queueview(d):
    window(d, "queue")


def i_localtreeview(d):
    window(d, "local")


def i_remotetreeview(d):
    window(d, "remote")


def i_processqueue(d):
    for i in range(4):
        y = 4 + i * 6.4
        d.box(2, y, 4.5, 4.5, d.ACCENT, bevel=False)
        d.rect(9, y + 1.2, 19 if i < 2 else 8, 2.2,
               d.INK if d.classic else d.INK)
    d.poly([(17, 13), (30, 21.5), (17, 30)], d.GREEN, hi=[2])


def i_refresh(d):
    turn_arrows(d, 16, 16, 9.5, d.GREEN, 4.4, first=-0.5)


def i_server(d):
    for i, lamp in enumerate((d.GREEN, d.GREEN, d.YELLOW)):
        d.rack(3, 3 + i * 9, 26, 8, lamp)


def i_sitemanager(d):
    for i in range(3):
        d.rack(2, 3 + i * 8, 20, 7, d.GREEN)
    d.box(14, 14, 16, 16, d.PAPER)
    d.rect(16.5, 17, 4, 4, d.ACCENT)
    d.rect(22, 17.2, 5.5, 1.5, d.LINES)
    d.rect(22, 20, 4, 1.5, d.LINES)
    d.rect(16.5, 23, 11, 1.5, d.LINES)
    d.rect(16.5, 26, 9, 1.5, d.LINES)


def i_showhidden(d):
    pts = []
    for i in range(17):
        t = i / 16
        pts.append((2 + 28 * t, 16 - 9.5 * math.sin(math.pi * t)))
    for i in range(1, 16):
        t = i / 16
        pts.append((30 - 28 * t, 16 + 9.5 * math.sin(math.pi * t)))
    d.poly(pts, d.PAPER)
    d.disc(16, 16, 6.5, d.ACCENT)
    d.disc(16, 16, 2.6, d.INK, outline=False, bevel=False)


def sort_arrow(d, up, colour):
    pts = [(8, 20), (16, 11), (24, 20)] if up else [(8, 12), (16, 21), (24, 12)]
    if d.classic:
        d.stroke(pts, colour, 2.6)
    else:
        d.poly(pts, colour, edge=d.INK if colour != d.INK else d.STEEL)


def i_sort_up_dark(d):
    sort_arrow(d, True, d.INK)


def i_sort_down_dark(d):
    sort_arrow(d, False, d.INK)


def i_sort_up_light(d):
    sort_arrow(d, True, d.PAPER)


def i_sort_down_light(d):
    sort_arrow(d, False, d.PAPER)


def i_speedlimits(d):
    d.disc(16, 16, 13.5, d.PAPER)
    d.arc(16, 17, 9, math.pi * 0.85, math.pi * 1.55, d.GREEN, 3)
    d.arc(16, 17, 9, math.pi * 1.55, math.pi * 2.15, d.RED, 3)
    d.stroke([(16, 18), (21, 11)], d.INK, 2.4)
    d.disc(16, 18, 2.6, d.INK, bevel=False)


def i_symlink(d):
    """Laid over the icon of a file or folder."""
    d.box(1, 17, 14, 14, d.PAPER)
    if d.size < 20:
        d.rect(5, 23, 6, 2, d.ACCENT)
        d.rect(9, 19, 2, 6, d.ACCENT)
        d.rect(5, 23, 2, 6, d.ACCENT)
    else:
        d.poly([(8, 19.5), (13, 23), (8, 26.5)], d.ACCENT, outline=False)
        d.stroke([(4, 28), (4, 23), (8.5, 23)], d.ACCENT, 2)


def i_unknown(d):
    """Laid over a folder whose contents are not known yet."""
    d.disc(23, 9, 8, d.YELLOW)
    question(d, 23, 9, 10.5, d.INK, 2)


def i_synchronize(d):
    arrow(d, 13, 10.5, 21, RIGHT, d.ACCENT)
    arrow(d, 19, 21.5, 21, LEFT, d.GREEN)


# ---------------------------------------------------------------------------
# The program's icon: files going to and coming from a server.
# ---------------------------------------------------------------------------

def app_classic(d):
    cr = d.cr
    x, y, w, h = d.snapped(2, 2, 28, 28)
    d.round_rect(x, y, w, h, 6.5)
    g = cairo.LinearGradient(x, y, x + w * 0.6, y + h)
    g.add_color_stop_rgb(0, *hexrgb("#37b7a6"))
    g.add_color_stop_rgb(1, *hexrgb("#14607f"))
    cr.set_source(g)
    cr.fill()
    if d.size >= 48:
        # The light edge and the sheen all application tiles have.
        d.round_rect(x + 0.25, y + 0.25, w - 0.5, h - 0.5, 6.25)
        g = cairo.LinearGradient(0, y, 0, y + h)
        g.add_color_stop_rgba(0, 1, 1, 1, 0.45)
        g.add_color_stop_rgba(0.5, 1, 1, 1, 0.08)
        g.add_color_stop_rgba(1, 0, 0, 0, 0.12)
        cr.set_source(g)
        cr.set_line_width(0.5)
        cr.stroke()
        cr.save()
        d.round_rect(x, y, w, h, 6.5)
        cr.clip()
        cr.move_to(x, y)
        cr.line_to(x + w, y)
        cr.line_to(x + w, 13)
        cr.curve_to(22, 11, 10, 16, x, 15)
        cr.close_path()
        cr.set_source_rgba(1, 1, 1, 0.08)
        cr.fill()
        cr.restore()
    arrow(d, 11.5, 11.5, 12, UP, WHITE)
    arrow(d, 20.5, 12.5, 12, DOWN, hexrgb("#c6f2e4"))
    x, y, w, h = d.snapped(6.5, 21, 19, 5.5)
    d.round_rect(x, y, w, h, 1.6)
    cr.set_source_rgb(1, 1, 1)
    cr.fill()
    d.rect(9, 23.2, 7, 1.2, hexrgb("#14607f"))
    if d.size >= 24:
        d.disc(22.3, 23.8, 1.1, d.GREEN)


def app_cde(d):
    d.box3(2, 14, 24, 13, 4, 3, d.STEEL)
    d.box(4.5, 20, 13, 4, d.STEEL, raised=False)
    d.rect(6.5, 21.4, 8, 1.4, d.SLOT)
    d.box(19.5, 20.5, 2.5, 2.5, d.GREEN, bevel=False)
    d.box(19.5, 25, 2.5, 2.5, d.YELLOW, bevel=False)
    arrow(d, 9.5, 9, 16, UP, d.ACCENT)
    arrow(d, 21, 9.5, 16, DOWN, d.GREEN)


# ---------------------------------------------------------------------------
# Output.
# ---------------------------------------------------------------------------

THEME_XML = """<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<!-- Written by packages/filezilla/draw-icons.py.
     Copyright (C) 2026 The LikeOS Project -->
<FileZilla3>
  <Theme>
    <Name>%s</Name>
    <Author>The LikeOS Project</Author>
%s  </Theme>
</FileZilla3>
"""


def save(d, path):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    d.surf.flush()
    d.surf.write_to_png(path)


def main():
    p = argparse.ArgumentParser(description="Draw the FileZilla icons.")
    p.add_argument("--out", default=HERE)
    out = p.parse_args().out

    icons = {n[2:]: f for n, f in sorted(globals().items())
             if n.startswith("i_") and callable(f)}
    shutil.rmtree(os.path.join(out, "icons"), ignore_errors=True)

    for style, app, theme, title, apps, picture in (
            (Classic, app_classic, "likeos-classic", "LikeOS Classic",
             "hicolor", "icon.png"),
            (Cde, app_cde, "likeos-cde", "LikeOS CDE",
             "LikeOS-CDE", "icon-cde.png")):
        base = os.path.join(out, "icons", theme)
        for size in SET_SIZES:
            for name, draw in icons.items():
                d = style(size)
                draw(d)
                save(d, os.path.join(base, "%dx%d" % (size, size),
                                     name + ".png"))
        for size in APP_SIZES:
            d = style(size)
            app(d)
            sub = "%dx%d" % (size, size)
            if size != 20:              # not a size of the icon themes
                save(d, os.path.join(out, "icons", "desktop", apps, sub, "apps",
                                     "filezilla.png"))
            save(d, os.path.join(base, sub, "filezilla.png"))
        d = style(128)
        app(d)
        save(d, os.path.join(out, picture))

        sizes = "".join('    <size%s>%dx%d</size>\n'
                        % (' primary="1"' if s == 24 else "", s, s)
                        for s in sorted(set(SET_SIZES + APP_SIZES)))
        with open(os.path.join(base, "theme.xml"), "w") as f:
            f.write(THEME_XML % (title, sizes))
    print("%d icons in %d sizes for 2 looks" % (len(icons), len(SET_SIZES)))


if __name__ == "__main__":
    main()

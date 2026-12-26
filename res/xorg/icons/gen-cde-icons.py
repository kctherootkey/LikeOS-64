#!/usr/bin/env python3
# LikeOS -- generate the LikeOS CDE icon theme (res/xorg/icons/LikeOS-CDE).
#
# The icons of the LikeOS CDE desktop: chunky, bevelled pictures in the
# manner of a 1990s workstation desktop -- a dark outline, a light edge at
# the top and left and a dark one at the bottom and right, flat faces and a
# small set of solid colours.  Every picture is drawn here with cairo on a
# 32-unit grid and rendered at each size of the theme: at 32 pixels and
# below without anti-aliasing, so the small sizes come out as crisp pixel
# drawings; larger sizes keep the same shapes with smooth edges.  Rectangles
# are snapped to whole pixels at every size.
#
# The theme holds the full-colour icons -- places, devices, mime types,
# applications and dialog and status symbols -- under the names the LikeOS
# theme uses, with the same alternative spellings as symbolic links (read
# from res/xorg/icons/LikeOS, so the two themes stay in step).  It inherits
# LikeOS, so the command glyphs, the symbolic icons and the LikeOS mark come
# from there.  The output is deterministic and committed, like the LikeOS
# theme; run this again after changing a drawing:
#
#   gen-cde-icons.py [--out res/xorg/icons/LikeOS-CDE]
#
# Host requirements: Python 3 with pycairo.
#
# Copyright (C) 2026 The LikeOS Project

import argparse
import math
import os
import shutil

import cairo

HERE = os.path.dirname(os.path.abspath(__file__))
LIKEOS = os.path.join(HERE, "LikeOS")
SIZES = [16, 22, 24, 32, 48, 64, 96, 128, 256]
CONTEXTS = {"apps": "Applications", "devices": "Devices",
            "mimetypes": "MimeTypes", "places": "Places", "status": "Status"}


def hexrgb(h):
    h = h.lstrip("#")
    return tuple(int(h[i:i + 2], 16) / 255.0 for i in (0, 2, 4))


def mix(a, b, t):
    return tuple(x + (y - x) * t for x, y in zip(a, b))


WHITE = (1.0, 1.0, 1.0)
BLACK = (0.0, 0.0, 0.0)
# Hardware is a ramp of neutral greys; colour is kept for small accents.
INK = hexrgb("#212121")
PAPER = hexrgb("#f4f1e6")
FOLDER = hexrgb("#d2bb82")
STEEL = hexrgb("#bdbdbd")
GRAPHITE = hexrgb("#636363")
BLUE = hexrgb("#4f6fae")
SKY = hexrgb("#9bb4d6")
NAVY = hexrgb("#2c3f78")
RED = hexrgb("#d03a2c")
GREEN = hexrgb("#4f9350")
TEAL = hexrgb("#3f8790")
PURPLE = hexrgb("#7a5ea3")
YELLOW = hexrgb("#f2d43a")
ORANGE = hexrgb("#d98a3a")
WOOD = hexrgb("#9c7552")
SCREEN = hexrgb("#24475a")
CARD = hexrgb("#c9a36c")
BEIGE = hexrgb("#d8d0bc")


def light(c):
    return mix(c, WHITE, 0.7)


def dark(c):
    return mix(c, BLACK, 0.42)


def side(c):
    """The face turned away from the light (right side of an object)."""
    return mix(c, BLACK, 0.25)


def top(c):
    """The face towards the light (top of an object)."""
    return mix(c, WHITE, 0.35)


class Icon:
    """One picture being drawn: a cairo context scaled to the 32-unit grid."""

    def __init__(self, size):
        self.size = size
        self.k = size / 32.0
        self.surf = cairo.ImageSurface(cairo.FORMAT_ARGB32, size, size)
        self.cr = cairo.Context(self.surf)
        self.cr.set_antialias(cairo.ANTIALIAS_NONE if size <= 32
                              else cairo.ANTIALIAS_DEFAULT)
        self.cr.scale(self.k, self.k)
        self.ow = max(1, round(self.k * 0.6))    # outline, pixels
        self.bw = max(1, round(self.k * 0.75))   # bevel, pixels
        self.cr.set_line_join(cairo.LINE_JOIN_MITER)

    # --- line widths in grid units ---------------------------------------
    @property
    def line(self):
        return self.ow / self.k

    @property
    def bevel(self):
        return self.bw / self.k

    def stroke_w(self, units):
        """A stroke of about `units` grid units, never thinner than a pixel."""
        return max(units, 1.0 / self.k)

    # --- primitives ---------------------------------------------------------
    def box(self, x, y, w, h, face, raised=True, outline=True, bevel=True,
            edge=INK):
        """A bevelled rectangle, snapped to whole pixels."""
        cr, k = self.cr, self.k
        x0, y0 = round(x * k), round(y * k)
        x1, y1 = round((x + w) * k), round((y + h) * k)
        if x1 <= x0:
            x1 = x0 + 1
        if y1 <= y0:
            y1 = y0 + 1
        cr.save()
        cr.identity_matrix()
        o = self.ow if outline else 0
        if outline:
            cr.set_source_rgb(*edge)
            cr.rectangle(x0, y0, x1 - x0, y1 - y0)
            cr.fill()
        ix0, iy0, ix1, iy1 = x0 + o, y0 + o, x1 - o, y1 - o
        if ix1 > ix0 and iy1 > iy0:
            cr.set_source_rgb(*face)
            cr.rectangle(ix0, iy0, ix1 - ix0, iy1 - iy0)
            cr.fill()
            b = self.bw
            if bevel and ix1 - ix0 >= 3 * b + 2 and iy1 - iy0 >= 3 * b + 2:
                lt, dk = light(face), dark(face)
                if not raised:
                    lt, dk = dk, lt
                cr.set_source_rgb(*lt)
                cr.move_to(ix0, iy0)
                cr.line_to(ix1, iy0)
                cr.line_to(ix1 - b, iy0 + b)
                cr.line_to(ix0 + b, iy0 + b)
                cr.line_to(ix0 + b, iy1 - b)
                cr.line_to(ix0, iy1)
                cr.close_path()
                cr.fill()
                cr.set_source_rgb(*dk)
                cr.move_to(ix1, iy1)
                cr.line_to(ix0, iy1)
                cr.line_to(ix0 + b, iy1 - b)
                cr.line_to(ix1 - b, iy1 - b)
                cr.line_to(ix1 - b, iy0 + b)
                cr.line_to(ix1, iy0)
                cr.close_path()
                cr.fill()
        cr.restore()

    def rect(self, x, y, w, h, colour):
        """A plain filled rectangle, snapped to whole pixels."""
        self.box(x, y, w, h, colour, outline=False, bevel=False)

    def dither(self, a, b):
        """A one-pixel checkerboard of two colours, as a source pattern."""
        tile = cairo.ImageSurface(cairo.FORMAT_ARGB32, 2, 2)
        c = cairo.Context(tile)
        for (x, y), col in (((0, 0), a), ((1, 1), a), ((1, 0), b), ((0, 1), b)):
            c.set_source_rgb(*col)
            c.rectangle(x, y, 1, 1)
            c.fill()
        pat = cairo.SurfacePattern(tile)
        pat.set_extend(cairo.EXTEND_REPEAT)
        pat.set_filter(cairo.FILTER_NEAREST)
        pat.set_matrix(cairo.Matrix(xx=self.k, yy=self.k))
        return pat

    def facet(self, pts, colour, shade=None):
        """A face of a solid: flat, or dithered towards `shade` at sizes
        where single pixels read as texture."""
        cr = self.cr
        self.path(pts)
        if shade is not None and self.size >= 24:
            cr.set_source(self.dither(colour, shade))
        else:
            cr.set_source_rgb(*colour)
        cr.fill_preserve()
        cr.set_source_rgb(*INK)
        cr.set_line_width(self.line)
        cr.stroke()

    def box3(self, x, y, w, h, dx, dy, face, front=None):
        """A solid seen from above and to the left: the front face (x, y+dy,
        w, h), the top face going back by (dx, dy) and the right side."""
        fy = y + dy
        if min(dx, dy if dy else dx) * self.k < 2.5:
            # Too small for the faces to read: one solid front instead.
            self.box(x, y, w + dx, h + dy, front or face)
            return
        self.facet([(x, fy), (x + dx, y), (x + w + dx, y), (x + w, fy)],
                   top(face))
        self.facet([(x + w, fy), (x + w + dx, y), (x + w + dx, y + h),
                    (x + w, fy + h)], side(face), dark(face))
        self.box(x, fy, w, h, front or face)

    def snap(self, x, y):
        """A grid point moved to where an outline of the icon's width falls
        on whole pixels (pixel centres for odd widths)."""
        off = 0.5 if self.ow % 2 else 0.0
        k = self.k
        return round(x * k - off) + off, round(y * k - off) + off

    def path(self, pts, closed=True):
        cr = self.cr
        dev = [self.snap(*p) for p in pts]
        cr.save()
        cr.identity_matrix()
        cr.move_to(*dev[0])
        for p in dev[1:]:
            cr.line_to(*p)
        if closed:
            cr.close_path()
        cr.restore()

    def poly(self, pts, face, outline=True, edge=INK, hi=None):
        """A filled polygon with an outline; `hi` lists the indices of edges
        (from point i to i+1) to give a light inner edge."""
        cr = self.cr
        self.path(pts)
        cr.set_source_rgb(*face)
        if outline:
            cr.fill_preserve()
            cr.set_source_rgb(*edge)
            cr.set_line_width(self.line)
            cr.stroke()
        else:
            cr.fill()
        if hi:
            # A strip of the bevel's width just inside the outline.
            cr.save()
            self.path(pts)
            cr.clip()
            cr.set_source_rgb(*light(face))
            cr.set_line_width(self.bevel * 2 + self.line * 2)
            for i in hi:
                a, b = pts[i], pts[(i + 1) % len(pts)]
                cr.move_to(*a)
                cr.line_to(*b)
            cr.stroke()
            cr.restore()
            cr.new_path()
            self.path(pts)
            cr.set_source_rgb(*edge if outline else face)
            cr.set_line_width(self.line)
            cr.stroke()

    def disc(self, cx, cy, r, face, outline=True, bevel=True, raised=True,
             edge=INK):
        cr = self.cr
        cr.arc(cx, cy, r, 0, 2 * math.pi)
        cr.set_source_rgb(*face)
        cr.fill()
        if bevel and r * self.k >= 4:
            lt, dk = light(face), dark(face)
            if not raised:
                lt, dk = dk, lt
            bw = self.bevel
            rr = r - self.line / 2 - bw / 2
            cr.set_line_width(bw)
            cr.set_source_rgb(*lt)
            cr.arc(cx, cy, rr, math.pi * 0.75, math.pi * 1.75)
            cr.stroke()
            cr.set_source_rgb(*dk)
            cr.arc(cx, cy, rr, math.pi * 1.75, math.pi * 2.75)
            cr.stroke()
        if outline:
            cr.arc(cx, cy, r - self.line / 2, 0, 2 * math.pi)
            cr.set_source_rgb(*edge)
            cr.set_line_width(self.line)
            cr.stroke()

    def stroke(self, pts, colour, width, cap=cairo.LINE_CAP_SQUARE,
               closed=False):
        cr = self.cr
        self.path(pts, closed)
        cr.set_source_rgb(*colour)
        cr.set_line_width(self.stroke_w(width))
        cr.set_line_cap(cap)
        cr.stroke()

    def arc(self, cx, cy, r, a0, a1, colour, width, cap=cairo.LINE_CAP_BUTT):
        cr = self.cr
        cr.new_sub_path()
        cr.arc(cx, cy, r, a0, a1)
        cr.set_source_rgb(*colour)
        cr.set_line_width(self.stroke_w(width))
        cr.set_line_cap(cap)
        cr.stroke()


# ---------------------------------------------------------------------------
# Small pictures used inside the larger ones (emblems).  Each fits a box
# (x, y, w, h) in grid units.
# ---------------------------------------------------------------------------

def g_lines(d, x, y, w, h, colour=GRAPHITE, n=None, first=None):
    step = max(2.0, 2.0 / d.k * 1.0) if d.size < 32 else 2.5
    n = n or max(2, int(h / step))
    for i in range(n):
        lw = w if i % 3 != 2 else w * 0.65
        col = first if (first and i == 0) else colour
        d.rect(x, y + i * step, lw, max(1.0 / d.k, 1.0), col)


def g_arrow_down(d, cx, cy, s, colour=GREEN):
    d.poly([(cx - s * 0.25, cy - s * 0.5), (cx + s * 0.25, cy - s * 0.5),
            (cx + s * 0.25, cy), (cx + s * 0.5, cy), (cx, cy + s * 0.5),
            (cx - s * 0.5, cy), (cx - s * 0.25, cy)], colour)


def g_note(d, cx, cy, s, colour=NAVY):
    d.poly([(cx - s * 0.15, cy - s * 0.5), (cx + s * 0.45, cy - s * 0.6),
            (cx + s * 0.45, cy - s * 0.35), (cx + s * 0.05, cy - s * 0.27),
            (cx + s * 0.05, cy + s * 0.3), (cx - s * 0.15, cy + s * 0.3)],
           colour, outline=False)
    d.disc(cx - s * 0.32, cy + s * 0.32, s * 0.24, colour, outline=False,
           bevel=False)


def g_picture(d, x, y, w, h):
    d.box(x, y, w, h, SKY, raised=False)
    i = d.line
    d.cr.save()
    d.cr.rectangle(x + i, y + i, w - 2 * i, h - 2 * i)
    d.cr.clip()
    d.disc(x + w * 0.72, y + h * 0.3, min(w, h) * 0.13, YELLOW,
           outline=False, bevel=False)
    d.poly([(x, y + h), (x + w * 0.38, y + h * 0.42), (x + w * 0.62, y + h * 0.75),
            (x + w * 0.78, y + h * 0.6), (x + w, y + h * 0.85), (x + w, y + h)],
           GREEN, outline=False)
    d.cr.restore()


def g_film(d, x, y, w, h):
    d.box(x, y, w, h, GRAPHITE)
    i = max(d.line, 1.0 / d.k)
    hole = max(1.0 / d.k, h * 0.12)
    n = max(3, int(w / (hole * 2.5)))
    for j in range(n):
        hx = x + i + (w - 2 * i) * (j + 0.3) / n
        d.rect(hx, y + i + hole * 0.4, hole, hole, PAPER)
        d.rect(hx, y + h - i - hole * 1.4, hole, hole, PAPER)
    d.rect(x + w * 0.22, y + h * 0.3, w * 0.56, h * 0.4, SKY)


def g_people(d, cx, cy, s):
    for dx, col in ((-0.22, TEAL), (0.22, BLUE)):
        px = cx + dx * s
        d.disc(px, cy - s * 0.18, s * 0.17, col, bevel=False)
        d.poly([(px - s * 0.25, cy + s * 0.48), (px - s * 0.25, cy + s * 0.18),
                (px - s * 0.12, cy + s * 0.05), (px + s * 0.12, cy + s * 0.05),
                (px + s * 0.25, cy + s * 0.18), (px + s * 0.25, cy + s * 0.48)],
               col)


def g_globe(d, cx, cy, r, sea=BLUE, land=GREEN):
    d.disc(cx, cy, r, sea, outline=False)
    cr = d.cr
    cr.save()
    cr.arc(cx, cy, r, 0, 2 * math.pi)
    cr.clip()
    d.poly([(cx - r * 0.7, cy - r * 0.55), (cx - r * 0.1, cy - r * 0.75),
            (cx + r * 0.05, cy - r * 0.3), (cx - r * 0.25, cy + r * 0.05),
            (cx - r * 0.1, cy + r * 0.6), (cx - r * 0.45, cy + r * 0.45),
            (cx - r * 0.8, cy - r * 0.1)], land, outline=False)
    d.poly([(cx + r * 0.3, cy - r * 0.1), (cx + r * 0.8, cy - r * 0.3),
            (cx + r * 0.9, cy + r * 0.3), (cx + r * 0.45, cy + r * 0.75),
            (cx + r * 0.25, cy + r * 0.35)], land, outline=False)
    if r * d.k >= 7:
        d.arc(cx, cy, r * 0.98, 0, 2 * math.pi, light(sea), r * 0.06)
        cr.new_path()
        cr.save()
        cr.translate(cx, cy)
        cr.scale(0.45, 1.0)
        cr.arc(0, 0, r, 0, 2 * math.pi)
        cr.restore()
        cr.set_source_rgba(*light(sea), 0.8)
        cr.set_line_width(d.stroke_w(r * 0.07))
        cr.stroke()
        d.stroke([(cx - r, cy), (cx + r, cy)], light(sea), r * 0.07)
    cr.restore()
    cr.arc(cx, cy, r - d.line / 2, 0, 2 * math.pi)
    cr.set_source_rgb(*INK)
    cr.set_line_width(d.line)
    cr.stroke()


def g_clock(d, cx, cy, r):
    d.disc(cx, cy, r, PAPER)
    w = max(r * 0.16, 1.0 / d.k)
    d.stroke([(cx, cy), (cx, cy - r * 0.62)], INK, w)
    d.stroke([(cx, cy), (cx + r * 0.45, cy + r * 0.12)], INK, w)


def g_gear(d, cx, cy, r, colour=STEEL):
    pts = []
    teeth = 8
    for i in range(teeth * 4):
        a = 2 * math.pi * i / (teeth * 4)
        rr = r if (i % 4) in (0, 1) else r * 0.74
        pts.append((cx + rr * math.cos(a), cy + rr * math.sin(a)))
    d.poly(pts, colour)
    d.disc(cx, cy, r * 0.32, PAPER, bevel=False)


def g_disc(d, cx, cy, r):
    d.disc(cx, cy, r, hexrgb("#cfd3da"))
    if r * d.k >= 6:
        for f, col in ((0.8, hexrgb("#b9d4ea")), (0.65, hexrgb("#e6d6a8"))):
            d.arc(cx, cy, r * f, math.pi * 1.1, math.pi * 1.6, col, r * 0.1)
    d.disc(cx, cy, r * 0.3, hexrgb("#e8eaee"), bevel=False)
    d.disc(cx, cy, r * 0.12, WHITE, outline=True, bevel=False)


def g_cube(d, cx, cy, s, colour=TEAL):
    h = s * 0.5
    top = [(cx, cy - h), (cx + h, cy - h * 0.5), (cx, cy), (cx - h, cy - h * 0.5)]
    left = [(cx - h, cy - h * 0.5), (cx, cy), (cx, cy + h), (cx - h, cy + h * 0.5)]
    right = [(cx + h, cy - h * 0.5), (cx + h, cy + h * 0.5), (cx, cy + h), (cx, cy)]
    d.poly(top, light(colour))
    d.poly(left, colour)
    d.poly(right, dark(colour))


def g_play(d, cx, cy, s, colour=GREEN):
    d.poly([(cx - s * 0.35, cy - s * 0.5), (cx + s * 0.5, cy),
            (cx - s * 0.35, cy + s * 0.5)], colour)


def g_cross(d, cx, cy, s, colour=WHITE, width=None):
    w = width or s * 0.28
    d.stroke([(cx - s / 2, cy - s / 2), (cx + s / 2, cy + s / 2)], colour, w,
             cairo.LINE_CAP_BUTT)
    d.stroke([(cx + s / 2, cy - s / 2), (cx - s / 2, cy + s / 2)], colour, w,
             cairo.LINE_CAP_BUTT)


def g_magnifier(d, cx, cy, r):
    d.stroke([(cx + r * 0.7, cy + r * 0.7), (cx + r * 1.7, cy + r * 1.7)],
             GRAPHITE, r * 0.5, cairo.LINE_CAP_ROUND)
    d.disc(cx, cy, r, SKY, raised=False)


def g_window(d, x, y, w, h, face=STEEL, title=BLUE, inner=PAPER):
    d.box(x, y, w, h, face)
    t = max(h * 0.2, 2.0 / d.k + d.line)
    d.rect(x + d.line, y + d.line, w - 2 * d.line, t - d.line, title)
    d.box(x + w * 0.1, y + t + h * 0.08, w * 0.8, h - t - h * 0.2, inner,
          raised=False)


# ---------------------------------------------------------------------------
# Bases: folders, pages, monitors.
# ---------------------------------------------------------------------------

def folder(d, emblem=None, face=FOLDER):
    d.poly([(3, 8), (4, 6), (12, 6), (14, 8), (29, 8), (29, 26), (3, 26)],
           dark(face))
    d.box(3, 11, 26, 17, face)
    if emblem:
        emblem(d, 16, 19.5, 8.5)


def folder_open(d):
    d.poly([(3, 8), (4, 6), (12, 6), (14, 8), (27, 8), (27, 26), (3, 26)],
           dark(FOLDER))
    d.box(6, 4, 18, 14, PAPER)
    g_lines(d, 9, 8, 12, 7)
    d.poly([(6, 13), (31, 13), (27, 28), (2, 28)], FOLDER, hi=[0])


def page(d, glyph=None, paper=PAPER, fold=7):
    d.poly([(6, 2), (26 - fold, 2), (26, 2 + fold), (26, 30), (6, 30)], paper,
           hi=[4])
    d.poly([(26 - fold, 2), (26, 2 + fold), (26 - fold, 2 + fold)],
           dark(paper))
    if glyph:
        glyph(d)


def monitor(d, x=3, y=2, w=23, h=18, screen=SCREEN, content=None, stand=True):
    if stand:
        d.box3(x + w * 0.3, y + h + 1.5, w * 0.45, 2.5, 2, 1.5, STEEL)
        d.box(x + w * 0.42, y + h + 0.5, w * 0.2, 2, GRAPHITE, bevel=False)
    d.box3(x, y, w, h, 3, 2, STEEL)
    m = max(2.5, d.line + d.bevel)
    sy = y + 2
    d.box(x + m, sy + m, w - 2 * m, h - 2 * m - 1, screen, raised=False)
    if content:
        content(d, x + m + d.line, sy + m + d.line, w - 2 * m - 2 * d.line,
                h - 2 * m - 1 - 2 * d.line)


# ---------------------------------------------------------------------------
# Places.
# ---------------------------------------------------------------------------

def e_documents(d, cx, cy, s):
    d.box(cx - s * 0.35, cy - s * 0.45, s * 0.7, s * 0.9, PAPER)
    g_lines(d, cx - s * 0.2, cy - s * 0.25, s * 0.4, s * 0.55)


def e_templates(d, cx, cy, s):
    d.box(cx - s * 0.35, cy - s * 0.45, s * 0.7, s * 0.9, PAPER)
    d.rect(cx - s * 0.2, cy - s * 0.27, s * 0.4, s * 0.15, BLUE)
    d.rect(cx - s * 0.2, cy, s * 0.4, s * 0.25, SKY)


def e_picture(d, cx, cy, s):
    g_picture(d, cx - s * 0.5, cy - s * 0.38, s, s * 0.76)


def e_film(d, cx, cy, s):
    g_film(d, cx - s * 0.55, cy - s * 0.38, s * 1.1, s * 0.76)


def p_house(d, door=BLUE):
    d.box(7, 15, 18, 14, hexrgb("#e2d2ae"))
    d.box(19, 5, 4, 8, hexrgb("#9c5b3e"))
    d.poly([(4, 16), (16, 4), (28, 16)], RED, hi=[0])
    d.box(10, 20, 5, 9, door)
    d.box(17, 19, 6, 5, SKY, raised=False)


def p_desktop(d):
    def content(d, x, y, w, h):
        d.rect(x, y, w, h, TEAL)
        s = max(w * 0.18, 2.0 / d.k)
        for i, col in enumerate((FOLDER, PAPER, STEEL)):
            d.rect(x + w * 0.1, y + h * 0.1 + i * (s * 1.4), s, s, col)
    monitor(d, content=content)


def p_trash(d, full=False):
    if full and d.size < 24:
        d.poly([(11, 10), (14, 3), (21, 5), (21, 10)], PAPER, outline=False)
    elif full:
        d.poly([(10, 9), (13, 2), (20, 4), (22, 9)], PAPER)
        d.poly([(14, 9), (22, 3), (24, 6), (19, 9)], SKY)
    d.poly([(8, 10), (24, 10), (22, 30), (10, 30)], STEEL, hi=[3])
    for x in (12.5, 16, 19.5):
        d.stroke([(x, 13), (x, 27)], GRAPHITE, 1.0)
    d.box(6, 7, 20, 4, STEEL)
    d.box(13, 5, 6, 2.5, STEEL, bevel=False)


def p_bookmarks(d):
    d.box(6, 4, 20, 25, BLUE)
    d.box(8, 25, 18, 3, PAPER, bevel=False)
    d.poly([(17, 2), (22, 2), (22, 16), (19.5, 13), (17, 16)], RED)


def p_recent(d):
    page(d, lambda d: g_lines(d, 9, 9, 10, 8))
    g_clock(d, 21, 22, 8)


def p_server(d):
    d.box3(7, 2, 15, 26, 4, 3, STEEL)
    for i in range(3 if d.size >= 24 else 2):
        y = 7 + i * (5.5 if d.size >= 24 else 7)
        d.box(9.5, y, 10, 4, STEEL, raised=False)
        d.rect(11, y + 1.5, 5, 1.2, GRAPHITE)
    d.box(10, 25, 2.5, 2, GREEN, bevel=False)
    d.box(14, 25, 2.5, 2, YELLOW, bevel=False)


def p_workgroup(d):
    d.stroke([(8, 26), (24, 26)], INK, 1.5)
    d.stroke([(16, 18), (16, 26)], INK, 1.5)
    d.stroke([(8, 26), (8, 30)], INK, 1.5)
    d.stroke([(24, 26), (24, 30)], INK, 1.5)
    for x, y in ((1, 18), (17, 18)):
        d.box(x, y + 7.5, 14, 4.5, STEEL)
    monitor(d, 7, 2, 18, 13, stand=False,
            content=lambda d, x, y, w, h: d.rect(x, y, w, h, TEAL))
    d.box(14, 15, 4, 3, STEEL, bevel=False)


def p_gallery(d):
    d.box(3, 5, 20, 16, PAPER)
    d.box(9, 11, 20, 16, PAPER)
    g_picture(d, 11, 13, 16, 12)


PLACES = {
    "folder": lambda d: folder(d),
    "folder-open": folder_open,
    "folder-documents": lambda d: folder(d, e_documents),
    "folder-download": lambda d: folder(
        d, lambda d, cx, cy, s: g_arrow_down(d, cx, cy, s * 1.05)),
    "folder-music": lambda d: folder(
        d, lambda d, cx, cy, s: g_note(d, cx, cy, s * 1.1)),
    "folder-pictures": lambda d: folder(d, e_picture),
    "folder-videos": lambda d: folder(d, e_film),
    "folder-publicshare": lambda d: folder(
        d, lambda d, cx, cy, s: g_people(d, cx, cy, s * 1.1)),
    "folder-templates": lambda d: folder(d, e_templates),
    "folder-remote": lambda d: folder(
        d, lambda d, cx, cy, s: g_globe(d, cx, cy, s * 0.5)),
    "user-home": lambda d: p_house(d),
    "go-home": lambda d: p_house(d, GREEN),
    "user-desktop": p_desktop,
    "user-trash": lambda d: p_trash(d),
    "user-trash-full": lambda d: p_trash(d, True),
    "user-bookmarks": p_bookmarks,
    "document-open-recent": p_recent,
    "network-server": p_server,
    "network-workgroup": p_workgroup,
    "likeos-gallery-color": p_gallery,
}


# ---------------------------------------------------------------------------
# Devices.
# ---------------------------------------------------------------------------

def dv_computer(d):
    d.box3(2, 19, 25, 7, 3, 3, STEEL)
    d.box(5, 24, 9, 2, GRAPHITE, raised=False, bevel=False)
    d.box(22, 24, 2.5, 2, GREEN, bevel=False)
    monitor(d, 5, 1, 20, 15, stand=False,
            content=lambda d, x, y, w, h: d.rect(x, y, w, h, TEAL))


def dv_laptop(d):
    monitor(d, 6, 4, 20, 15, stand=False,
            content=lambda d, x, y, w, h: d.rect(x, y, w, h, TEAL))
    d.poly([(5, 19), (27, 19), (30, 25), (2, 25)], STEEL, hi=[0])
    d.rect(10, 20.5, 12, 1.2, GRAPHITE)
    d.rect(9, 22.5, 14, 1.2, GRAPHITE)


def dv_phone(d):
    d.box(9, 2, 14, 28, GRAPHITE)
    d.box(11, 5, 10, 17, TEAL, raised=False)
    d.box(14, 24, 4, 3, STEEL, bevel=False)


def drive_body(d, y=8, h=13):
    d.box3(2, y, 25, h, 3, 4, STEEL)
    d.rect(4, y + 4 + h * 0.55, 21, max(1.0 / d.k, 1.0), dark(STEEL))


def dv_harddisk(d):
    drive_body(d)
    d.box(22, 18, 3, 2, GREEN, bevel=False)
    d.box(5, 15, 10, 2.5, GRAPHITE, raised=False, bevel=False)


def dv_optical(d):
    drive_body(d)
    d.box(5, 14.5, 19, 2.5, GRAPHITE, raised=False, bevel=False)
    d.box(22, 19, 3, 2, ORANGE, bevel=False)
    d.box(5, 19.5, 4, 2, STEEL)


def dv_removable(d):
    d.box(16, 10, 13, 12, STEEL)
    d.rect(19, 13, 3, 2.5, GRAPHITE)
    d.rect(23, 13, 3, 2.5, GRAPHITE)
    d.box(2, 7, 16, 18, BLUE)
    d.box(5, 12, 7, 8, SKY, raised=False)


def dv_mouse(d):
    pts = [(12, 4), (20, 4), (24, 9), (24, 24), (20, 29), (12, 29), (8, 24),
           (8, 9)]
    d.poly(pts, STEEL, hi=[0, 7])
    d.stroke([(16, 4), (16, 13)], INK, 1.0)
    d.stroke([(8.5, 13), (23.5, 13)], INK, 1.0)
    d.stroke([(16, 4), (16, 1)], INK, 1.0)


def dv_keyboard(d, face=STEEL):
    d.poly([(4, 10), (30, 10), (28, 22), (2, 22)], top(face))
    d.box3(2, 22, 26, 4, 2, 0, face)
    k = max(2.0, 2.0 / d.k)
    for row in range(3):
        y = 12 + row * 3.4
        x = 5.5 - row * 0.6
        while x + k <= 27.5 - row * 0.6:
            d.box(x, y, k + 0.4, max(k * 0.75, 1.0 / d.k), face, bevel=False,
                  outline=False)
            d.rect(x + k * 0.6, y + k * 0.5, k * 0.5, max(k * 0.3, 1.0 / d.k),
                   dark(face))
            x += 3.2
    d.rect(10, 22.5 - 1.5, 11, 1.0, dark(face))


def dv_printer(d):
    d.poly([(9, 9), (11, 3), (23, 3), (21, 9)], PAPER)
    d.box3(3, 9, 23, 12, 3, 3, STEEL)
    d.box(6, 17, 16, 2, GRAPHITE, raised=False, bevel=False)
    d.poly([(7, 21), (22, 21), (24, 27), (5, 27)], PAPER)
    g_lines(d, 9, 23, 11, 3)
    d.box(22, 14, 2.5, 2, GREEN, bevel=False)


def dv_speakers(d):
    d.box3(7, 2, 16, 26, 3, 2, WOOD)
    d.disc(15, 10, 4, GRAPHITE, raised=False)
    d.disc(15, 21, 5.5, GRAPHITE, raised=False)
    d.disc(15, 21, 2, STEEL, bevel=False)


def dv_media_optical(d):
    g_disc(d, 16, 16, 14)


def dv_camera(d):
    d.box(6, 6, 8, 5, GRAPHITE, bevel=False)
    d.box(2, 9, 28, 19, GRAPHITE)
    d.disc(17, 18.5, 7.5, STEEL)
    d.disc(17, 18.5, 4.5, NAVY, raised=False)
    d.box(24, 11, 4, 3, YELLOW, bevel=False)


def dv_headphones(d):
    d.arc(16, 17, 11.5, math.pi, 2 * math.pi, INK, 4.2)
    d.arc(16, 17, 11.5, math.pi, 2 * math.pi, STEEL, 2.4)
    d.box(2, 16, 7, 12, GRAPHITE)
    d.box(23, 16, 7, 12, GRAPHITE)


def dv_microphone(d):
    """A microphone on its table stand."""
    d.arc(16, 13.5, 8.5, 0, math.pi, INK, 3.4)
    d.arc(16, 13.5, 8.5, 0, math.pi, STEEL, 1.6)
    d.box(14.5, 21, 3, 6, GRAPHITE, bevel=False)
    d.box(8, 26, 16, 4, GRAPHITE)
    d.box(11, 2, 10, 16, STEEL)
    for y in (5, 8, 11):
        d.rect(13, y, 6, 1, INK)
    d.box(11, 13, 10, 5, NAVY)


DEVICES = {
    "computer": dv_computer,
    "computer-laptop": dv_laptop,
    "phone": dv_phone,
    "drive-harddisk": dv_harddisk,
    "drive-optical": dv_optical,
    "drive-removable-media": dv_removable,
    "input-mouse": dv_mouse,
    "input-keyboard": dv_keyboard,
    "printer": dv_printer,
    "audio-speakers": dv_speakers,
    "media-optical": dv_media_optical,
    "camera-photo": dv_camera,
    "audio-headphones": dv_headphones,
    "audio-input-microphone": dv_microphone,
}


# ---------------------------------------------------------------------------
# Mime types: a page with a picture on it, or a picture of its own.
# ---------------------------------------------------------------------------

def m_text(d):
    page(d, lambda d: g_lines(d, 9, 10, 14, 17))


def m_readme(d):
    def gl(d):
        d.rect(9, 9, 10, 3, NAVY)
        g_lines(d, 9, 15, 14, 12)
    page(d, gl)


def m_script(d):
    def gl(d):
        d.box(8, 11, 16, 15, SCREEN, raised=False)
        w = 1.4
        d.stroke([(11, 15), (14, 17.5), (11, 20)], hexrgb("#9be39d"), w,
                 cairo.LINE_CAP_BUTT)
        d.rect(15.5, 20, 5, 1.6, hexrgb("#9be39d"))
    page(d, gl)


def m_spreadsheet(d):
    def gl(d):
        d.box(8, 10, 16, 17, WHITE, raised=False, bevel=False)
        d.rect(8.5, 10.5, 15, 3, GREEN)
        for x in (13, 18.5):
            d.rect(x, 10.5, 1.0, 16, STEEL)
        for y in (17, 21.5):
            d.rect(8.5, y, 15, 1.0, STEEL)
    page(d, gl)


def m_html(d):
    page(d, lambda d: (g_lines(d, 9, 21, 14, 6), g_globe(d, 16, 14, 5.5)))


def m_python(d):
    def gl(d):
        d.box(9, 10, 9, 9, BLUE)
        d.box(14, 16, 9, 9, YELLOW)
        d.disc(11.5, 12.5, 1.0, WHITE, outline=False, bevel=False)
        d.disc(20.5, 22.5, 1.0, WHITE, outline=False, bevel=False)
    page(d, gl)


def m_xml(d):
    def gl(d):
        w = 2.0
        d.stroke([(13, 13), (9, 17.5), (13, 22)], PURPLE, w, cairo.LINE_CAP_BUTT)
        d.stroke([(19, 13), (23, 17.5), (19, 22)], PURPLE, w, cairo.LINE_CAP_BUTT)
        d.stroke([(17.2, 12), (14.8, 23)], GRAPHITE, 1.4, cairo.LINE_CAP_BUTT)
    page(d, gl)


def m_video(d):
    page(d, lambda d: g_film(d, 7.5, 12, 17, 12))


def m_image(d):
    page(d, lambda d: g_picture(d, 8, 11, 16, 15))


def m_font(d):
    def gl(d):
        d.poly([(16, 9), (19, 9), (24.5, 27), (21, 27), (19.8, 22.5), (14.2, 22.5),
                (13, 27), (8.5, 27), (14.5, 9)], NAVY, outline=False)
        d.poly([(15.1, 19.5), (18.9, 19.5), (17, 12.5)], PAPER, outline=False)
    page(d, gl)


def m_json(d):
    def gl(d):
        for sx, x in ((1, 12), (-1, 20)):
            d.stroke([(x + sx * 1.5, 10), (x, 11.5), (x, 16), (x - sx * 1.5, 17.5),
                      (x, 19), (x, 24), (x + sx * 1.5, 25.5)], TEAL, 1.6,
                     cairo.LINE_CAP_BUTT)
        d.rect(15.2, 16.8, 1.6, 1.6, GRAPHITE)
    page(d, gl)


def m_unknown(d):
    def gl(d):
        d.arc(16, 14, 4, math.pi, math.pi * 2.3, NAVY, 2.2)
        d.stroke([(17.8, 17.6), (16, 19.5), (16, 21.5)], NAVY, 2.2,
                 cairo.LINE_CAP_BUTT)
        d.rect(14.9, 23.2, 2.2, 2.2, NAVY)
    page(d, gl)


def m_desktop(d):
    g_window(d, 3, 4, 26, 22)
    d.box(4, 19, 10, 10, PAPER)
    d.stroke([(6.5, 26.5), (11, 22)], INK, 1.6, cairo.LINE_CAP_BUTT)
    d.poly([(8.5, 21.5), (11.5, 21.5), (11.5, 24.5)], INK, outline=False)


def m_makefile(d):
    page(d, lambda d: (g_gear(d, 16, 18, 7), None))


def m_pdf(d):
    def gl(d):
        d.rect(6.5, 8, 19, 5, RED)
        g_lines(d, 9, 16, 14, 11)
    page(d, gl)


def m_object(d):
    page(d, lambda d: g_cube(d, 16, 18.5, 13))


def m_presentation(d):
    def gl(d):
        d.box(8, 10, 16, 12, WHITE, raised=False, bevel=False)
        d.rect(10, 16, 3, 5, ORANGE)
        d.rect(14.5, 13, 3, 8, BLUE)
        d.rect(19, 15, 3, 6, GREEN)
        d.stroke([(16, 22), (16, 25)], GRAPHITE, 1.2)
        d.stroke([(12, 27), (16, 25), (20, 27)], GRAPHITE, 1.2)
    page(d, gl)


def m_audio(d):
    page(d, lambda d: g_note(d, 16.5, 18.5, 11))


def m_cdimage(d):
    page(d, lambda d: g_disc(d, 16, 18.5, 8))


def m_calendar(d):
    d.box(4, 5, 24, 24, PAPER)
    d.rect(4.5, 5.5, 23, 6, RED)
    for x in (9, 15, 21):
        d.box(x, 2, 2.5, 6, STEEL, bevel=False)
    for r in range(3):
        for c in range(4):
            col = NAVY if (r, c) != (1, 2) else RED
            d.rect(7 + c * 5, 14 + r * 4.5, 3, 2.5, col)


def m_csrc(d):
    def gl(d):
        d.arc(16, 17.5, 6, math.pi * 0.25, math.pi * 1.75, BLUE, 3.0)
        d.rect(9, 26, 14, 1.0, GRAPHITE)
    page(d, gl)


def m_document(d):
    def gl(d):
        d.rect(9, 9, 14, 3, BLUE)
        g_lines(d, 9, 14.5, 14, 13)
    page(d, gl)


def m_executable(d):
    g_window(d, 2, 4, 26, 21, inner=STEEL)
    g_gear(d, 22, 22, 8, ORANGE)


def m_patch(d):
    def gl(d):
        d.rect(10, 12.5, 9, 2.5, GREEN)
        d.rect(13.25, 9.25, 2.5, 9, GREEN)
        d.rect(10, 22, 9, 2.5, RED)
    page(d, gl)


def m_markdown(d):
    def gl(d):
        d.box(7.5, 12, 17, 11, WHITE, raised=False, bevel=False)
        d.stroke([(10, 20.5), (10, 14.5), (12.5, 17.5), (15, 14.5), (15, 20.5)],
                 INK, 1.4, cairo.LINE_CAP_BUTT)
        d.stroke([(19.5, 14.5), (19.5, 19)], INK, 1.4)
        d.poly([(17.5, 18), (21.5, 18), (19.5, 21)], INK, outline=False)
    page(d, gl)


def m_sharedlib(d):
    page(d, lambda d: (g_cube(d, 12.5, 15, 8, PURPLE), g_cube(d, 19.5, 15, 8, TEAL),
                       g_cube(d, 16, 22, 8, ORANGE)))


def m_package(d, zip_=False):
    d.box3(3, 4, 21, 18, 6, 6, CARD)
    d.poly([(10.5, 10), (16.5, 4), (19.5, 4), (13.5, 10)], hexrgb("#e9dcb0"),
           outline=False)
    d.rect(10.5, 10.5, 3, 17, hexrgb("#e9dcb0"))


def small_box(d, x, y, w, h):
    """The cardboard box of m_package() as a part of another picture."""
    dx = w * 0.22
    d.box3(x, y, w - dx, h - dx, dx, dx, CARD)
    if d.size >= 24:
        d.rect(x + (w - dx) * 0.38, y + dx + d.line, (w - dx) * 0.2,
               h * 0.32, hexrgb("#e9dcb0"))


def m_likeos_package(d):
    if d.size < 24:
        page(d, lambda d: d.box(9, 12, 14, 12, CARD))
        return
    page(d, lambda d: (small_box(d, 9, 10, 15, 13),
                       g_lines(d, 9, 25, 13, 2, GRAPHITE, n=1)))


def m_octet(d):
    def gl(d):
        s = max(1.6, 1.0 / d.k)
        for r in range(5):
            for c in range(5):
                if (r * 7 + c * 3) % 5 in (0, 2, 3):
                    d.rect(9 + c * 3, 10 + r * 3.4, s, s * 1.4, GRAPHITE)
    page(d, gl)


MIMETYPES = {
    "text-x-generic": m_text,
    "text-x-readme": m_readme,
    "application-x-shellscript": m_script,
    "x-office-spreadsheet": m_spreadsheet,
    "text-html": m_html,
    "text-x-python": m_python,
    "text-xml": m_xml,
    "video-x-generic": m_video,
    "image-x-generic": m_image,
    "font-x-generic": m_font,
    "application-json": m_json,
    "unknown": m_unknown,
    "application-x-desktop": m_desktop,
    "text-x-makefile": m_makefile,
    "application-pdf": m_pdf,
    "application-x-object": m_object,
    "x-office-presentation": m_presentation,
    "audio-x-generic": m_audio,
    "application-x-cd-image": m_cdimage,
    "x-office-calendar": m_calendar,
    "text-x-csrc": m_csrc,
    "x-office-document": m_document,
    "application-x-executable": m_executable,
    "text-x-patch": m_patch,
    "text-markdown": m_markdown,
    "application-x-sharedlib": m_sharedlib,
    "package-x-generic": m_package,
    "application-octet-stream": m_octet,
    "application-x-likeos-package": m_likeos_package,
}


# ---------------------------------------------------------------------------
# Applications.
# ---------------------------------------------------------------------------

def a_editor(d):
    page(d, lambda d: g_lines(d, 9, 10, 12, 16))
    d.poly([(27, 9), (30, 12), (17, 25), (13, 26), (14, 22)], YELLOW)
    d.poly([(13, 26), (14, 22), (17, 25)], PAPER)
    d.poly([(27, 9), (30, 12), (28.5, 13.5), (25.5, 10.5)], RED, outline=False)


def a_system(d):
    d.box(3, 3, 26, 26, STEEL)
    for i, (x, v) in enumerate(((9, 0.3), (16, 0.65), (23, 0.45))):
        d.box(x - 1.2, 7, 2.4, 18, GRAPHITE, raised=False, bevel=False)
        y = 7 + v * 14
        d.box(x - 3.5, y, 7, 4, (BLUE, ORANGE, GREEN)[i])


def a_wallpaper(d):
    monitor(d, content=lambda d, x, y, w, h: g_picture(d, x - d.line, y - d.line,
                                                         w + 2 * d.line,
                                                         h + 2 * d.line))


def a_mail(d):
    d.box(2, 7, 28, 19, PAPER)
    d.stroke([(3, 8), (16, 18), (29, 8)], INK, 1.2, cairo.LINE_CAP_BUTT)
    d.stroke([(3, 25), (12, 15)], GRAPHITE, 1.0, cairo.LINE_CAP_BUTT)
    d.stroke([(29, 25), (20, 15)], GRAPHITE, 1.0, cairo.LINE_CAP_BUTT)
    d.box(23, 9.5, 5, 5.5, RED, bevel=False)


def a_chat(d):
    d.poly([(2, 4), (21, 4), (21, 17), (10, 17), (5, 22), (6, 17), (2, 17)],
           SKY, hi=[0, 6])
    d.poly([(11, 13), (30, 13), (30, 25), (26, 25), (27, 30), (21, 25), (11, 25)],
           PAPER, hi=[0, 6])
    for x in (16, 20.5, 25):
        d.rect(x - 1, 18, 2, 2, GRAPHITE)


def a_browser(d):
    g_globe(d, 16, 16, 14)


def a_chromium(d):
    # The second browser: the same globe in other colours, so the two are
    # told apart in the menus and on the taskbar.
    g_globe(d, 16, 16, 14, sea=TEAL, land=CARD)


def a_calculator(d):
    d.box3(5, 2, 20, 27, 3, 2, BEIGE)
    d.box(8, 6.5, 14, 5, hexrgb("#a9bf8c"), raised=False)
    for r in range(4):
        for c in range(4):
            col = RED if (c, r) == (3, 3) else (STEEL if c < 3 else GRAPHITE)
            d.box(8 + c * 3.6, 13.5 + r * 3.6, 3, 2.6, col, bevel=False)


def a_terminal(d):
    def content(d, x, y, w, h):
        g = hexrgb("#9be39d")
        d.stroke([(x + w * 0.12, y + h * 0.25), (x + w * 0.3, y + h * 0.45),
                  (x + w * 0.12, y + h * 0.65)], g, max(1.4, 1.0 / d.k),
                 cairo.LINE_CAP_BUTT)
        d.rect(x + w * 0.38, y + h * 0.6, w * 0.3, max(1.4, 1.0 / d.k), g)
    monitor(d, 3, 3, 26, 20, content=content)


def a_avatar(d):
    d.poly([(5, 30), (5, 24), (10, 19), (22, 19), (27, 24), (27, 30)], BLUE,
           hi=[0, 1, 2])
    d.disc(16, 11, 7, hexrgb("#e3b48a"))


def a_archiver(d):
    m_package(d)
    if d.size < 32:
        d.rect(1, 15, 26, 3, STEEL)
        d.rect(11, 13, 6, 7, GRAPHITE)
        return
    d.box3(1, 15, 26, 4, 2, 1, STEEL)
    d.box(11, 13, 6, 9, GRAPHITE)


def a_filemanager(d):
    d.box3(4, 3, 20, 26, 4, 3, STEEL)
    for i in range(3):
        y = 7.5 + i * 7
        d.box(6.5, y, 15, 5.5, STEEL)
        d.box(11.5, y + 2, 5, 1.6, GRAPHITE, bevel=False)
    d.poly([(8, 6), (9, 1), (15, 1), (17, 3), (18, 6)], FOLDER)


def a_display(d):
    def content(d, x, y, w, h):
        cols = (RED, ORANGE, YELLOW, GREEN, TEAL, BLUE, PURPLE)
        for i, c in enumerate(cols):
            d.rect(x + w * i / len(cols), y, w / len(cols) + 0.05, h, c)
    monitor(d, content=content)


def a_player(d):
    d.box(3, 5, 26, 22, GRAPHITE)
    for x in range(5, 28, 4):
        d.rect(x, 6.5, 2, 2, PAPER)
        d.rect(x, 23.5, 2, 2, PAPER)
    d.box(5, 10, 22, 12, NAVY, raised=False)
    g_play(d, 16.5, 16, 9)


def a_imageviewer(d):
    d.box(2, 3, 25, 20, WOOD)
    g_picture(d, 5, 6, 19, 14)
    g_magnifier(d, 21, 21, 5)


def a_taskviewer(d):
    def content(d, x, y, w, h):
        g = hexrgb("#9be39d")
        pts = [(x, y + h * 0.8), (x + w * 0.25, y + h * 0.55),
               (x + w * 0.45, y + h * 0.7), (x + w * 0.7, y + h * 0.2),
               (x + w, y + h * 0.45)]
        d.stroke(pts, g, max(1.3, 1.0 / d.k), cairo.LINE_CAP_BUTT)
    monitor(d, 3, 3, 26, 20, content=content)


def a_deviceviewer(d):
    for i in range(4):
        y = 9 + i * 4.3
        d.rect(4, y, 25, 1.6, GRAPHITE)
        x = 9 + i * 4.3
        d.rect(x, 4, 1.6, 25, GRAPHITE)
    d.box(7, 7, 18, 18, NAVY)
    d.box(11, 11, 10, 10, STEEL, raised=False)
    g_magnifier(d, 22, 22, 4.5)


def a_package_installer(d):
    """An open box and an arrow into it."""
    if d.size < 24:
        d.box(4, 15, 24, 14, CARD)
        g_arrow_down(d, 16, 9, 15, GREEN)
        return
    d.poly([(4, 15), (8, 10), (24, 10), (28, 15)], hexrgb("#6e4e26"))
    d.poly([(4, 15), (8, 10), (5, 7), (1, 12)], top(CARD))
    d.poly([(28, 15), (24, 10), (27, 7), (31, 12)], side(CARD))
    g_arrow_down(d, 16, 8.5, 14, GREEN)
    d.box(4, 15, 24, 14, CARD)
    d.rect(13.5, 15 + d.line, 5, 6, hexrgb("#e9dcb0"))


def a_application_manager(d):
    """Four applications in a window, one of them checked."""
    d.box(2, 3, 28, 26, STEEL)
    d.rect(2 + d.line, 3 + d.line, 28 - 2 * d.line, 4, BLUE)
    for i, colour in enumerate((TEAL, ORANGE, PURPLE, GREEN)):
        d.box(6 + (i % 2) * 11, 9.5 + (i // 2) * 9.5, 9, 8, colour)
    if d.size >= 24:
        d.stroke([(19, 23), (21, 25), (24.5, 20.5)], WHITE, 1.3,
                 cairo.LINE_CAP_BUTT)


def a_keyboard(d):
    dv_keyboard(d, hexrgb("#c9c3b4"))


APPS = {
    "preferences-desktop-keyboard": a_keyboard,
    "accessories-text-editor": a_editor,
    "preferences-system": a_system,
    "preferences-desktop-wallpaper": a_wallpaper,
    "internet-mail": a_mail,
    "internet-chat": a_chat,
    "web-browser": a_browser,
    "likeos-chromium": a_chromium,
    "accessories-calculator": a_calculator,
    "utilities-terminal": a_terminal,
    "avatar-default": a_avatar,
    "likeos-archiver": a_archiver,
    "system-file-manager": a_filemanager,
    "preferences-desktop-display": a_display,
    "multimedia-player": a_player,
    "image-viewer": a_imageviewer,
    "likeos-taskviewer": a_taskviewer,
    "likeos-deviceviewer": a_deviceviewer,
    "likeos-network-settings": p_workgroup,
    "likeos-package-installer": a_package_installer,
    "likeos-application-manager": a_application_manager,
    "likeos-package": m_package,
}

# Application names that are not in the LikeOS theme's aliases but are used
# by the LikeOS programs themselves (window icons and launchers).
APP_LINKS = {
    "likeos-settings": "preferences-system",
    "likeos-explorer": "system-file-manager",
    "likeos-display-settings": "preferences-desktop-display",
    "likeos-keyboard-settings": "preferences-desktop-keyboard",
}


# ---------------------------------------------------------------------------
# Dialog and status symbols.
# ---------------------------------------------------------------------------

def s_warning(d):
    d.poly([(16, 2), (30, 28), (2, 28)], YELLOW, hi=[2])
    d.poly([(14.5, 10), (17.5, 10), (17, 20), (15, 20)], INK, outline=False)
    d.rect(14.8, 22.5, 2.4, 2.6, INK)


def s_error(d):
    pts = [(16 + 14 * math.cos(math.pi / 8 + i * math.pi / 4),
            16 + 14 * math.sin(math.pi / 8 + i * math.pi / 4)) for i in range(8)]
    d.poly(pts, RED, hi=[3, 4, 5])
    g_cross(d, 16, 16, 11, WHITE, 3.2)


def s_info(d):
    d.disc(16, 16, 14, BLUE)
    d.rect(14.4, 13, 3.2, 11, WHITE)
    d.rect(14.4, 7.5, 3.2, 3.2, WHITE)


def s_question(d):
    d.disc(16, 16, 14, BLUE)
    d.arc(16, 12.5, 4.2, math.pi, math.pi * 2.3, WHITE, 2.6)
    d.stroke([(18.2, 16.3), (16, 18.3), (16, 20.5)], WHITE, 2.6,
             cairo.LINE_CAP_BUTT)
    d.rect(14.7, 22.3, 2.6, 2.6, WHITE)


def speaker(d, level):
    d.box(3, 11, 6, 10, GRAPHITE, bevel=False)
    d.poly([(9, 11), (16, 5), (16, 27), (9, 21)], STEEL, hi=[0])
    if level < 0:
        g_cross(d, 23.5, 16, 8, RED, 2.6)
        return
    for i in range(level):
        d.arc(16, 16, 5 + i * 4.5, -math.pi / 3.2, math.pi / 3.2, INK, 2.0)


def battery(d, frac, charging=False, colour=GREEN):
    d.box(28, 12, 3, 8, GRAPHITE, bevel=False)
    d.box(1, 7, 28, 18, STEEL)
    d.box(3.5, 9.5, 23, 13, hexrgb("#d9dbe0"), raised=False, bevel=False)
    if frac > 0:
        d.rect(4.5, 10.5, 21 * frac, 11, colour)
    if charging:
        d.poly([(17, 8), (11, 17), (15.5, 17), (13.5, 24), (20, 14.5),
                (15.5, 14.5)], YELLOW)


def wireless(d, bars, offline=False):
    for i in range(4):
        col = INK if i < bars else hexrgb("#9aa0aa")
        d.arc(16, 27, 5 + i * 6, math.pi * 1.25, math.pi * 1.75, col, 3.0)
    d.disc(16, 26, 2.6, INK if bars else hexrgb("#9aa0aa"), bevel=False,
           outline=False)
    if offline:
        g_cross(d, 25, 24, 7, RED, 2.4)


def wired(d, offline=False):
    p_workgroup(d)
    if offline:
        g_cross(d, 24, 24, 9, RED, 2.8)


STATUS = {
    "dialog-warning": s_warning,
    "dialog-error": s_error,
    "dialog-information": s_info,
    "dialog-question": s_question,
    "audio-volume-high": lambda d: speaker(d, 3),
    "audio-volume-medium": lambda d: speaker(d, 2),
    "audio-volume-low": lambda d: speaker(d, 1),
    "audio-volume-muted": lambda d: speaker(d, -1),
    "battery-full": lambda d: battery(d, 1.0),
    "battery-good": lambda d: battery(d, 0.7),
    "battery-low": lambda d: battery(d, 0.35, colour=ORANGE),
    "battery-caution": lambda d: battery(d, 0.12, colour=RED),
    "battery-empty": lambda d: battery(d, 0.0),
    "battery-full-charging": lambda d: battery(d, 1.0, True),
    "battery-good-charging": lambda d: battery(d, 0.7, True),
    "battery-low-charging": lambda d: battery(d, 0.35, True, ORANGE),
    "battery-caution-charging": lambda d: battery(d, 0.12, True, RED),
    "battery-empty-charging": lambda d: battery(d, 0.0, True),
    "network-wired": lambda d: wired(d),
    "network-offline": lambda d: wired(d, True),
    "network-wireless": lambda d: wireless(d, 4),
    "network-wireless-signal-excellent": lambda d: wireless(d, 4),
    "network-wireless-signal-good": lambda d: wireless(d, 3),
    "network-wireless-signal-ok": lambda d: wireless(d, 2),
    "network-wireless-signal-weak": lambda d: wireless(d, 1),
    "network-wireless-signal-none": lambda d: wireless(d, 0),
    "network-wireless-offline": lambda d: wireless(d, 0, True),
}

STATUS_LINKS = {
    "battery-full-charged": "battery-full",
    "battery-missing": "battery-empty",
    "network-wired-disconnected": "network-offline",
    "network-wireless-disconnected": "network-wireless-offline",
    "network-idle": "network-wired",
    "network-transmit-receive": "network-wired",
}

def a_logo(d):
    """The LikeOS mark as a bevelled tile: an L and an O."""
    d.box(3, 3, 26, 26, NAVY)
    d.poly([(8, 8), (12.5, 8), (12.5, 20), (18, 20), (18, 24.5), (8, 24.5)],
           PAPER)
    d.disc(21, 12.5, 4.8, ORANGE)


def orb(d, state):
    """The start button: the mark on a round bevelled button."""
    face = {"": STEEL, "hover": mix(STEEL, WHITE, 0.3),
            "pressed": mix(STEEL, BLACK, 0.15)}[state]
    d.disc(16, 16, 15, face, raised=state != "pressed")
    d.box(9, 9, 14, 14, NAVY)
    d.poly([(11.5, 11.5), (14, 11.5), (14, 18), (17, 18), (17, 20.5),
            (11.5, 20.5)], PAPER)
    d.disc(18.5, 14, 2.6, ORANGE, bevel=False)


APPS.update({
    "likeos-logo": a_logo,
    "likeos-start-orb": lambda d: orb(d, ""),
    "likeos-start-orb-hover": lambda d: orb(d, "hover"),
    "likeos-start-orb-pressed": lambda d: orb(d, "pressed"),
})


# ---------------------------------------------------------------------------
# Command glyphs: the actions context.  Each glyph is drawn on a 16-unit
# grid in one of two ways: as a small colour picture (likeos-<name>, flat
# faces with a hard dark outline, like a workstation tool bar) and as a
# black mask (the -symbolic images, which GTK paints in the text colour).
# A glyph is made of parts with a role:
#
#   'f'  a face: filled with the glyph's face colour and outlined; in the
#        mask only its outline
#   'a'  an accent: filled with the accent colour and outlined; solid in
#        the mask
#   'k'  solid ink in both
#   'x'  a mark on a face: white in colour, ink in the mask
#   'o'  an outline only
#
# Lines are ink, or the accent colour for role 'a'.
# ---------------------------------------------------------------------------

class Glyph:
    def __init__(self, size, mono, face, acc, mirror=False):
        self.size = size
        self.k = size / 16.0
        self.mono = mono
        self.face = face
        self.acc = acc
        self.surf = cairo.ImageSurface(cairo.FORMAT_ARGB32, size, size)
        self.cr = cairo.Context(self.surf)
        self.cr.set_antialias(cairo.ANTIALIAS_NONE if size <= 32
                              else cairo.ANTIALIAS_DEFAULT)
        self.mirror = mirror
        self.px = max(1, round(self.k * 1.1))
        self.cr.set_line_join(cairo.LINE_JOIN_MITER)

    def dev(self, x, y, snap=True):
        if self.mirror:
            x = 16 - x
        X, Y = x * self.k, y * self.k
        if not snap:
            return X, Y
        off = 0.5 if self.px % 2 else 0.0
        return round(X - off) + off, round(Y - off) + off

    def _path(self, pts, closed):
        cr = self.cr
        d = [self.dev(*p) for p in pts]
        cr.move_to(*d[0])
        for p in d[1:]:
            cr.line_to(*p)
        if closed:
            cr.close_path()

    def colour(self, role):
        if self.mono:
            return BLACK
        return {"f": self.face, "a": self.acc, "k": INK, "x": WHITE,
                "l": light(self.face), "d": dark(self.face)}.get(role, INK)

    def _paint(self, role, w=1.0):
        cr = self.cr
        cr.set_line_width(self.px * w)
        if role == "A":
            # An accent shape continuing a line: filled, no outline.
            cr.set_source_rgb(*(BLACK if self.mono else self.acc))
            cr.fill()
            return
        if self.mono:
            cr.set_source_rgb(*BLACK)
            if role in "akxld":
                cr.fill_preserve()
            cr.stroke()
            return
        if role in "fal d":
            cr.set_source_rgb(*self.colour(role))
            cr.fill_preserve()
            cr.set_source_rgb(*INK)
            cr.stroke()
        elif role in "kx":
            cr.set_source_rgb(*self.colour(role))
            cr.fill_preserve()
            cr.set_line_width(max(1, self.px // 2))
            cr.stroke()
        else:
            cr.set_source_rgb(*INK)
            cr.stroke()

    # --- parts --------------------------------------------------------------
    def P(self, pts, role="f"):
        self._path(pts, True)
        self._paint(role)

    def R(self, x, y, w, h, role="f"):
        self.P([(x, y), (x + w, y), (x + w, y + h), (x, y + h)], role)

    def C(self, cx, cy, r, role="f"):
        X, Y = self.dev(cx, cy)
        self.cr.new_sub_path()
        self.cr.arc(X, Y, r * self.k, 0, 2 * math.pi)
        self._paint(role)

    def L(self, pts, role="k", w=1.0, closed=False, cap=cairo.LINE_CAP_SQUARE):
        cr = self.cr
        self._path(pts, closed)
        cr.set_line_width(self.px * w)
        cr.set_line_cap(cap)
        cr.set_source_rgb(*(BLACK if self.mono else
                            (self.acc if role == "a" else
                             WHITE if role == "x" else INK)))
        cr.stroke()
        cr.set_line_cap(cairo.LINE_CAP_BUTT)

    def A(self, cx, cy, r, a0, a1, role="k", w=1.0):
        cr = self.cr
        X, Y = self.dev(cx, cy)
        if self.mirror:
            a0, a1 = 180 - a1, 180 - a0
        cr.new_sub_path()
        cr.arc(X, Y, r * self.k, math.radians(a0), math.radians(a1))
        cr.set_line_width(self.px * w)
        cr.set_source_rgb(*(BLACK if self.mono else
                            (self.acc if role == "a" else
                             WHITE if role == "x" else INK)))
        cr.stroke()

    def head(self, x, y, ang, s=3.0, role="k"):
        """A filled arrowhead with its tip at (x, y), pointing along ang
        (degrees, 0 = right, 90 = down)."""
        a = math.radians(ang)
        bx, by = x - s * math.cos(a), y - s * math.sin(a)
        nx, ny = -math.sin(a) * s * 0.62, math.cos(a) * s * 0.62
        self.P([(x, y), (bx + nx, by + ny), (bx - nx, by - ny)], role)


def rot(pts, ang, cx, cy):
    a = math.radians(ang)
    c, s = math.cos(a), math.sin(a)
    return [(cx + (x - cx) * c - (y - cy) * s, cy + (x - cx) * s + (y - cy) * c)
            for x, y in pts]


DIRS = {"r": 0, "d": 90, "l": 180, "u": 270}


def x_doc(g, x=3, y=1, w=10, h=14, f=3, role="f"):
    g.P([(x, y), (x + w - f, y), (x + w, y + f), (x + w, y + h), (x, y + h)],
        role)
    g.L([(x + w - f, y), (x + w - f, y + f), (x + w, y + f)])


def x_lines(g, x, y, w, n, step=2.0):
    for i in range(n):
        g.L([(x, y + i * step), (x + (w if i % 3 != 2 else w * 0.6),
                                 y + i * step)])


def x_folder(g, x=1, y=3, w=14, h=11, role="f"):
    g.P([(x, y), (x + 5, y), (x + 6, y + 2), (x + w, y + 2), (x + w, y + h),
         (x, y + h)], role)
    g.L([(x, y + 4), (x + w, y + 4)])


def x_arrow(g, d, cx, cy, s=10.0, role="a"):
    h = s / 2
    pts = [(cx - h, cy - h * 0.35), (cx, cy - h * 0.35), (cx, cy - h),
           (cx + h, cy), (cx, cy + h), (cx, cy + h * 0.35), (cx - h, cy + h * 0.35)]
    g.P(rot(pts, DIRS[d], cx, cy), role)


def x_plus(g, cx, cy, s=10.0, t=None, role="a"):
    h = s / 2
    t = (t or s * 0.32) / 2
    g.P([(cx - t, cy - h), (cx + t, cy - h), (cx + t, cy - t), (cx + h, cy - t),
         (cx + h, cy + t), (cx + t, cy + t), (cx + t, cy + h), (cx - t, cy + h),
         (cx - t, cy + t), (cx - h, cy + t), (cx - h, cy - t), (cx - t, cy - t)],
        role)


def x_minus(g, cx, cy, s=10.0, t=None, role="a"):
    t = (t or s * 0.32) / 2
    g.R(cx - s / 2, cy - t, s, 2 * t, role)


def x_cross(g, cx, cy, s=8.0, role="k", w=1.6):
    h = s / 2
    g.L([(cx - h, cy - h), (cx + h, cy + h)], role, w, cap=cairo.LINE_CAP_BUTT)
    g.L([(cx + h, cy - h), (cx - h, cy + h)], role, w, cap=cairo.LINE_CAP_BUTT)


def x_tri(g, d, cx, cy, s=8.0, role="k"):
    h = s / 2
    g.P(rot([(cx - h * 0.6, cy - h), (cx + h * 0.6, cy), (cx - h * 0.6, cy + h)],
            DIRS[d], cx, cy), role)


def x_chev(g, d, cx, cy, s=8.0, w=1.6):
    h = s / 2
    g.L(rot([(cx - h * 0.45, cy - h), (cx + h * 0.45, cy), (cx - h * 0.45, cy + h)],
            DIRS[d], cx, cy), "k", w)


def x_magn(g, cx=6.5, cy=6.5, r=4.5, role="f"):
    g.L([(cx + r * 0.7, cy + r * 0.7), (cx + r * 1.9, cy + r * 1.9)], "k", 2.2)
    g.C(cx, cy, r, role)


def x_gear(g, cx=8, cy=8, r=7, role="f"):
    pts = []
    for i in range(32):
        a = 2 * math.pi * (i + 0.5) / 32
        rr = r if (i % 4) in (0, 1) else r * 0.72
        pts.append((cx + rr * math.cos(a), cy + rr * math.sin(a)))
    g.P(pts, role)
    g.C(cx, cy, r * 0.3, "o" if role == "f" else "x")


def x_screen(g, x=1, y=2, w=14, h=10, stand=True):
    g.R(x, y, w, h, "f")
    g.R(x + 2, y + 2, w - 4, h - 4, "a")
    if stand:
        g.L([(x + w / 2, y + h), (x + w / 2, y + h + 1.5)])
        g.R(x + w / 2 - 3.5, y + h + 1.5, 7, 1, "k")


def x_window(g, x=1, y=2, w=14, h=12, role="f"):
    g.R(x, y, w, h, role)
    g.R(x, y, w, 3, "a")


def x_trash(g, lid=0.0):
    g.P([(3.5, 5), (12.5, 5), (11.5, 15), (4.5, 15)], "f")
    for x in (6.5, 9.5):
        g.L([(x, 7), (x, 13)])
    if lid:
        g.P(rot([(2, 2.5), (14, 2.5), (14, 4.5), (2, 4.5)], -lid, 2, 4.5), "f")
    else:
        g.R(2, 2.5, 12, 2, "f")
        g.R(6, 1, 4, 1.5, "o")


def x_star(g, cx=8, cy=8, r=7, role="a"):
    pts = []
    for i in range(10):
        a = -math.pi / 2 + i * math.pi / 5
        rr = r if i % 2 == 0 else r * 0.45
        pts.append((cx + rr * math.cos(a), cy + rr * math.sin(a)))
    g.P(pts, role)


def x_eye(g, cx=8, cy=8, w=7, h=4.5, role="f"):
    pts = []
    for i in range(13):
        t = math.pi * i / 12
        pts.append((cx - w * math.cos(t), cy - h * math.sin(t)))
    for i in range(1, 12):
        t = math.pi * i / 12
        pts.append((cx + w * math.cos(t), cy + h * math.sin(t)))
    g.P(pts, role)
    g.C(cx, cy, h * 0.55, "a")


def x_circarrow(g, cx=8, cy=8, r=5.5, a0=-60, a1=210, role="k", ccw=False):
    g.A(cx, cy, r, a0, a1, role, 1.6)
    a = a0 if ccw else a1
    ex, ey = cx + r * math.cos(math.radians(a)), cy + r * math.sin(math.radians(a))
    tang = a - 90 if ccw else a + 90
    g.head(ex + 3.0 * math.cos(math.radians(tang)),
           ey + 3.0 * math.sin(math.radians(tang)), tang, 4.2,
           "A" if role == "a" else "k")


def x_picture(g, x=1, y=3, w=14, h=10):
    g.R(x, y, w, h, "f")
    g.P([(x + 1, y + h - 1), (x + w * 0.4, y + h * 0.4), (x + w * 0.65, y + h * 0.75),
         (x + w * 0.8, y + h * 0.6), (x + w - 1, y + h - 1)], "a")
    g.C(x + w * 0.75, y + h * 0.3, 1.2, "k")


def x_note(g, cx=8, cy=8, s=12, role="a"):
    g.P([(cx - s * 0.12, cy - s * 0.45), (cx + s * 0.38, cy - s * 0.5),
         (cx + s * 0.38, cy - s * 0.3), (cx + s * 0.05, cy - s * 0.25),
         (cx + s * 0.05, cy + s * 0.32), (cx - s * 0.12, cy + s * 0.32)], role)
    g.C(cx - s * 0.28, cy + s * 0.32, s * 0.2, role)


def x_pencil(g, x0=3, y0=13, x1=13, y1=3, role="a"):
    a = math.atan2(y1 - y0, x1 - x0)
    nx, ny = -math.sin(a) * 1.6, math.cos(a) * 1.6
    tx, ty = x0 + math.cos(a) * 3, y0 + math.sin(a) * 3
    g.P([(tx + nx, ty + ny), (x1 + nx, y1 + ny), (x1 - nx, y1 - ny),
         (tx - nx, ty - ny)], role)
    g.P([(x0, y0), (tx + nx, ty + ny), (tx - nx, ty - ny)], "f")


def x_floppy(g, x=1, y=1, s=14):
    g.P([(x, y), (x + s - 2, y), (x + s, y + 2), (x + s, y + s), (x, y + s)], "a")
    g.R(x + 3, y, s - 7, 4.5, "f")
    g.R(x + 2.5, y + s * 0.55, s - 5, s * 0.45, "f")


def x_lock(g, cx=8):
    g.A(cx, 6.5, 3.5, 180, 360, "k", 1.8)
    g.L([(cx - 3.5, 6.5), (cx - 3.5, 8)], "k", 1.8)
    g.L([(cx + 3.5, 6.5), (cx + 3.5, 8)], "k", 1.8)
    g.R(cx - 5.5, 8, 11, 7, "a")
    g.R(cx - 0.75, 10.5, 1.5, 2.5, "x")


def x_house(g):
    g.R(3.5, 8, 9, 7, "f")
    g.P([(1, 8.5), (8, 1.5), (15, 8.5)], "a")
    g.R(6.5, 10.5, 3, 4.5, "k")


def x_person(g, cx=8, role="f"):
    g.P([(cx - 6, 15), (cx - 6, 12), (cx - 3, 9.5), (cx + 3, 9.5), (cx + 6, 12),
         (cx + 6, 15)], role)
    g.C(cx, 5, 3.5, role)


def x_envelope(g, x=1, y=3, w=14, h=10):
    g.R(x, y, w, h, "f")
    g.L([(x, y), (x + w / 2, y + h * 0.6), (x + w, y)])


def x_clock(g, cx=8, cy=8, r=6.5):
    g.C(cx, cy, r, "f")
    g.L([(cx, cy - r * 0.6), (cx, cy), (cx + r * 0.45, cy + r * 0.2)], "k", 1.4)


def x_speaker(g):
    g.R(1, 5.5, 3.5, 5, "f")
    g.P([(4.5, 5.5), (8.5, 2), (8.5, 14), (4.5, 10.5)], "f")


def x_globe(g, cx=8, cy=8, r=6.5):
    g.C(cx, cy, r, "a")
    g.cr.save()
    X, Y = g.dev(cx, cy)
    g.cr.translate(X, Y)
    g.cr.scale(0.42, 1.0)
    g.cr.arc(0, 0, r * g.k, 0, 2 * math.pi)
    g.cr.restore()
    g.cr.set_source_rgb(*(BLACK if g.mono else INK))
    g.cr.set_line_width(g.px)
    g.cr.stroke()
    g.L([(cx - r, cy), (cx + r, cy)])


def x_dashrect(g, x=1.5, y=1.5, w=13, h=13):
    n = 4
    for i in range(n):
        a = x + w * i / n
        g.L([(a, y), (a + w / n * 0.55, y)])
        g.L([(a, y + h), (a + w / n * 0.55, y + h)])
        b = y + h * i / n
        g.L([(x, b), (x, b + h / n * 0.55)])
        g.L([(x + w, b), (x + w, b + h / n * 0.55)])


def x_corners(g, inward=False):
    s = 4
    for cx, cy, dx, dy in ((2, 2, 1, 1), (14, 2, -1, 1), (2, 14, 1, -1),
                           (14, 14, -1, -1)):
        if inward:
            ox, oy = cx + dx * s, cy + dy * s
            g.L([(cx + dx * s, cy), (ox, oy), (cx, cy + dy * s)], "k", 1.6)
        else:
            g.L([(cx + dx * s, cy), (cx, cy), (cx, cy + dy * s)], "k", 1.6)


def x_bars(g, heights, x0=2, w=3, gap=1):
    for i, h in enumerate(heights):
        g.R(x0 + i * (w + gap), 14 - h, w, h, "a")


def x_battery(g, frac=0.6):
    g.R(1, 4.5, 12.5, 7, "f")
    g.R(13.5, 6.5, 1.5, 3, "k")
    if frac:
        g.R(2.5, 6, 9.5 * frac, 4, "a")


def x_wifi(g, bars=3):
    for i in range(bars):
        g.A(8, 13.5, 3.5 + i * 3.5, 225, 315, "k", 1.7)
    g.C(8, 13, 1.3, "k")


GLYPHS = {}


def glyph(name, face=STEEL, acc=BLUE):
    def reg(fn):
        GLYPHS[name] = (fn, face, acc)
        return fn
    return reg


def same(name, fn, face=STEEL, acc=BLUE):
    GLYPHS[name] = (fn, face, acc)


same("add", lambda g: x_plus(g, 8, 8, 13), acc=GREEN)
same("remove", lambda g: x_minus(g, 8, 8, 13), acc=RED)
same("back", lambda g: x_arrow(g, "l", 8, 8, 13))
same("forward", lambda g: x_arrow(g, "r", 8, 8, 13))
same("up", lambda g: x_arrow(g, "u", 8, 8, 13))
same("down", lambda g: x_arrow(g, "d", 8, 8, 13))
for _d, _n in (("d", "down"), ("l", "left"), ("r", "right"), ("u", "up")):
    same("chevron-" + _n, lambda g, d=_d: x_chev(g, d, 8, 8, 10))
    same("pan-" + _n, lambda g, d=_d: x_tri(g, d, 8, 8, 9))


@glyph("apps", STEEL, BLUE)
def _apps(g):
    for x, y in ((1.5, 1.5), (9, 1.5), (1.5, 9), (9, 9)):
        g.R(x, y, 5.5, 5.5, "f")


@glyph("all-apps", STEEL, BLUE)
def _all_apps(g):
    for i in range(3):
        for j in range(3):
            g.R(1.5 + i * 4.7, 1.5 + j * 4.7, 3.5, 3.5, "f" if (i + j) % 2 else "a")


same("battery", lambda g: x_battery(g, 0.6), STEEL, GREEN)


@glyph("calendar", PAPER, RED)
def _calendar(g):
    g.R(1.5, 2.5, 13, 12, "f")
    g.R(1.5, 2.5, 13, 3, "a")
    for i in range(3):
        for j in range(2):
            g.R(3.5 + i * 3.5, 7.5 + j * 3.5, 1.5, 1.5, "k")
    g.L([(5, 1), (5, 3.5)])
    g.L([(11, 1), (11, 3.5)])


@glyph("cancel", RED, RED)
def _cancel(g):
    g.C(8, 8, 6.8, "f")
    x_cross(g, 8, 8, 6, "x", 1.8)


@glyph("error", RED, RED)
def _error(g):
    pts = [(8 + 7 * math.cos(math.pi / 8 + i * math.pi / 4),
            8 + 7 * math.sin(math.pi / 8 + i * math.pi / 4)) for i in range(8)]
    g.P(pts, "f")
    x_cross(g, 8, 8, 6, "x", 1.8)


@glyph("check", STEEL, GREEN)
def _check(g):
    g.L([(2.5, 8.5), (6, 12), (13.5, 3.5)], "a", 2.2)


same("clock", lambda g: x_clock(g), PAPER)


@glyph("close", STEEL, RED)
def _close(g):
    x_cross(g, 8, 8, 9, "k", 1.9)


@glyph("closed-captions", PAPER, BLUE)
def _cc(g):
    g.R(1, 3, 14, 10, "f")
    g.A(5.5, 8, 2.2, 45, 315, "k", 1.3)
    g.A(10.5, 8, 2.2, 45, 315, "k", 1.3)


@glyph("cloud", PAPER, SKY)
def _cloud(g):
    pts = []
    for cx, cy, r, a0, a1 in ((4.5, 10, 3, 90, 270), (7.5, 6.5, 3.8, 190, 330),
                              (11.5, 9, 3.2, 260, 450)):
        for i in range(7):
            a = math.radians(a0 + (a1 - a0) * i / 6)
            pts.append((cx + r * math.cos(a), cy + r * math.sin(a)))
    g.P(pts, "f")


@glyph("compress", CARD, STEEL)
def _compress(g):
    g.R(2.5, 1.5, 11, 13, "f")
    for i in range(5):
        y = 2.5 + i * 2
        g.L([(7 + (i % 2), y), (8 + (i % 2), y)])
    g.R(6, 11, 4, 3, "a")


@glyph("computer", STEEL, TEAL)
def _computer(g):
    x_screen(g, 1, 1.5, 14, 10)


@glyph("this-pc", STEEL, TEAL)
def _this_pc(g):
    x_screen(g, 1, 1.5, 10, 8)
    g.R(12, 3, 3.5, 11.5, "f")
    g.L([(12.8, 5), (14.7, 5)])


@glyph("content-view", STEEL, SKY)
def _content(g):
    for i in range(3):
        y = 1.5 + i * 4.8
        g.R(1.5, y, 4, 3.5, "a")
        g.L([(7, y + 1), (14.5, y + 1)])
        g.L([(7, y + 3), (12, y + 3)])


@glyph("copy", PAPER, BLUE)
def _copy(g):
    x_doc(g, 5, 1, 9, 11)
    x_doc(g, 2, 4, 9, 11)
    x_lines(g, 4, 9, 5, 3)


@glyph("copy-path", PAPER, BLUE)
def _copy_path(g):
    x_doc(g, 3, 1, 10, 14)
    g.L([(5.5, 12.5), (10.5, 5.5)], "a", 1.6)


@glyph("copy-to", PAPER, GREEN)
def _copy_to(g):
    x_doc(g, 1, 1, 9, 12)
    x_arrow(g, "r", 11, 11, 9)


@glyph("create-shortcut", PAPER, BLUE)
def _shortcut(g):
    g.R(1.5, 1.5, 13, 13, "f")
    g.A(12, 13, 7, 180, 270, "a", 1.8)
    g.head(12.5, 6, 0, 3.2, "a")


@glyph("link", STEEL, BLUE)
def _link(g):
    g.A(5, 8, 3.2, 90, 270, "k", 1.6)
    g.A(11, 8, 3.2, -90, 90, "k", 1.6)
    g.L([(5, 4.8), (8, 4.8)], "k", 1.6)
    g.L([(5, 11.2), (8, 11.2)], "k", 1.6)
    g.L([(8, 4.8), (11, 4.8)], "a", 1.6)
    g.L([(8, 11.2), (11, 11.2)], "a", 1.6)
    g.L([(5.5, 8), (10.5, 8)], "k", 1.4)


@glyph("cut", STEEL, RED)
def _cut(g):
    g.L([(5.5, 10), (11, 1.5)], "k", 1.4)
    g.L([(10.5, 10), (5, 1.5)], "k", 1.4)
    g.C(4.5, 12, 2.4, "a")
    g.C(11.5, 12, 2.4, "a")


same("delete", lambda g: x_trash(g), STEEL, RED)


@glyph("delete-permanently", STEEL, RED)
def _delete_perm(g):
    x_trash(g)
    x_cross(g, 12, 12, 5, "a", 1.8)


same("trash", lambda g: x_trash(g), STEEL, RED)
same("empty-trash", lambda g: x_trash(g, lid=25), STEEL, RED)


@glyph("desktop", STEEL, TEAL)
def _desktop(g):
    x_screen(g, 1, 1.5, 14, 10)
    g.R(4, 4.5, 1.5, 1.5, "x")
    g.R(4, 7, 1.5, 1.5, "x")


@glyph("details-pane", PAPER, SKY)
def _details_pane(g):
    g.R(1, 2, 14, 12, "f")
    g.R(9.5, 2, 5.5, 12, "a")
    x_lines(g, 3, 5, 4.5, 4)


@glyph("details-view", PAPER, SKY)
def _details_view(g):
    for i in range(4):
        y = 2.5 + i * 3.6
        g.R(1.5, y - 1, 2.2, 2.2, "a")
        g.L([(5.5, y), (9, y)])
        g.L([(11, y), (14.5, y)])


same("document", lambda g: (x_doc(g), x_lines(g, 5, 7, 6, 4)), PAPER)


@glyph("documents", PAPER, BLUE)
def _documents(g):
    x_doc(g, 5, 1, 9, 11)
    x_doc(g, 2, 4, 9, 11)
    x_lines(g, 4, 9, 5, 3)
    g.R(4, 6.5, 5, 1, "a")


@glyph("downloads", STEEL, GREEN)
def _downloads(g):
    x_arrow(g, "d", 8, 6.5, 11)
    g.L([(1.5, 11), (1.5, 14.5), (14.5, 14.5), (14.5, 11)], "k", 1.6)


@glyph("drive", STEEL, GREEN)
def _drive(g):
    g.R(1, 4.5, 14, 7, "f")
    g.R(11, 7, 2, 2, "a")
    g.L([(3, 9), (8, 9)])


@glyph("edit", STEEL, YELLOW)
def _edit(g):
    x_pencil(g, 2, 14, 14, 2)


@glyph("eject", STEEL, BLUE)
def _eject(g):
    g.P([(8, 2), (14, 9), (2, 9)], "a")
    g.R(2, 11.5, 12, 2.5, "a")


@glyph("extract", CARD, GREEN)
def _extract(g):
    g.R(1.5, 7, 13, 7.5, "f")
    g.L([(1.5, 9.5), (14.5, 9.5)])
    x_arrow(g, "u", 8, 5, 8)


same("favorite", lambda g: x_star(g), STEEL, YELLOW)
same("star-outline", lambda g: x_star(g, role="o"), STEEL, YELLOW)


@glyph("filter", STEEL, BLUE)
def _filter(g):
    g.P([(1.5, 2), (14.5, 2), (9.5, 8), (9.5, 14), (6.5, 12), (6.5, 8)], "f")


same("folder", lambda g: x_folder(g), FOLDER)


@glyph("folder-add", FOLDER, GREEN)
def _folder_add(g):
    x_folder(g, 1, 2, 12, 10)
    x_plus(g, 12, 12, 7)


same("new-folder", _folder_add, FOLDER, GREEN)


def _folder_emblem(emblem):
    def fn(g):
        x_folder(g)
        emblem(g)
    return fn


same("folder-documents", _folder_emblem(
    lambda g: (g.R(6, 7.5, 4, 5, "x"), None)), FOLDER, BLUE)
same("folder-download", _folder_emblem(
    lambda g: x_arrow(g, "d", 8, 10, 5.5, "x")), FOLDER, GREEN)
same("folder-music", _folder_emblem(
    lambda g: x_note(g, 8, 10, 6.5, "x")), FOLDER, NAVY)
same("folder-pictures", _folder_emblem(
    lambda g: g.P([(4.5, 12.5), (7, 8.5), (9, 11), (10, 10), (11.5, 12.5)], "x")),
    FOLDER, GREEN)
same("folder-videos", _folder_emblem(
    lambda g: x_tri(g, "r", 8.5, 10, 5, "x")), FOLDER, GREEN)


@glyph("open", FOLDER, PAPER)
def _open(g):
    g.P([(1, 3), (6, 3), (7, 5), (13, 5), (13, 7)], "o")
    g.P([(1, 3), (6, 3), (7, 5), (13, 5), (13, 7), (4, 7), (1, 14)], "d")
    g.P([(4, 7), (15.5, 7), (12.5, 14), (1, 14)], "f")


@glyph("open-folder", FOLDER, PAPER)
def _open_folder(g):
    g.P([(1, 3), (6, 3), (7, 5), (13, 5), (13, 7), (4, 7), (1, 14)], "d")
    g.R(4, 2, 8, 6, "a")
    g.P([(4, 7), (15.5, 7), (12.5, 14), (1, 14)], "f")


@glyph("fullscreen", STEEL, BLUE)
def _fullscreen(g):
    x_corners(g)


@glyph("leave-fullscreen", STEEL, BLUE)
def _leave_fullscreen(g):
    x_corners(g, inward=True)


@glyph("gallery", PAPER, GREEN)
def _gallery(g):
    g.R(1, 1.5, 10, 8, "f")
    x_picture(g, 4.5, 5, 10.5, 9)


same("globe", lambda g: x_globe(g), STEEL, BLUE)


@glyph("help", BLUE, BLUE)
def _help(g):
    g.C(8, 8, 6.8, "f")
    g.A(8, 6.3, 2.3, 180, 400, "x", 1.6)
    g.L([(9.3, 8), (8, 9.3), (8, 10)], "x", 1.6)
    g.R(7.2, 11.4, 1.6, 1.6, "x")


@glyph("info", BLUE, BLUE)
def _info(g):
    g.C(8, 8, 6.8, "f")
    g.R(7.1, 7, 1.8, 5, "x")
    g.R(7.1, 4, 1.8, 1.8, "x")


@glyph("warning", YELLOW, YELLOW)
def _warning(g):
    g.P([(8, 1), (15, 14.5), (1, 14.5)], "f")
    g.R(7.2, 5.5, 1.6, 5, "k")
    g.R(7.2, 11.8, 1.6, 1.6, "k")


@glyph("hide", PAPER, BLUE)
def _hide(g):
    x_eye(g)
    g.L([(2, 14), (14, 2)], "k", 1.6)


same("show", lambda g: x_eye(g), PAPER, BLUE)


@glyph("view", PAPER, BLUE)
def _view(g):
    g.R(1, 2, 14, 12, "f")
    x_eye(g, 8, 8.5, 5, 3)


same("home", lambda g: x_house(g), PAPER, RED)


@glyph("icons-view", STEEL, SKY)
def _icons_view(g):
    for i in range(3):
        for j in range(3):
            g.R(1.5 + i * 4.8, 1.5 + j * 4.8, 3.4, 3.4, "a")


@glyph("large-icons-view", STEEL, SKY)
def _large_icons(g):
    for x, y in ((1.5, 1.5), (9, 1.5), (1.5, 9), (9, 9)):
        g.R(x, y, 5.5, 5.5, "a")


@glyph("tiles-view", STEEL, SKY)
def _tiles(g):
    for i in range(2):
        y = 2 + i * 7
        g.R(1.5, y, 5, 5, "a")
        g.L([(8.5, y + 1.5), (14.5, y + 1.5)])
        g.L([(8.5, y + 3.5), (12.5, y + 3.5)])


@glyph("list-view", STEEL, SKY)
def _list_view(g):
    for i in range(4):
        y = 2.5 + i * 3.6
        g.R(1.5, y - 1, 2.2, 2.2, "k")
        g.L([(5.5, y), (14.5, y)])


@glyph("image-edit", PAPER, GREEN)
def _image_edit(g):
    x_picture(g, 1, 1.5, 11, 9)
    x_pencil(g, 7, 15, 15, 7, "a")


@glyph("invert-selection", STEEL, BLUE)
def _invert(g):
    g.R(1.5, 1.5, 13, 13, "o")
    g.P([(1.5, 14.5), (14.5, 1.5), (14.5, 14.5)], "a")


same("lock", lambda g: x_lock(g), STEEL, YELLOW)
same("mail", lambda g: x_envelope(g), PAPER, RED)


@glyph("maximize", STEEL, BLUE)
def _maximize(g):
    g.R(2, 2, 12, 12, "o")
    g.R(2, 2, 12, 3, "k")


@glyph("minimize", STEEL, BLUE)
def _minimize(g):
    g.R(3, 11, 10, 2.5, "k")


@glyph("window-restore", STEEL, BLUE)
def _restore_w(g):
    g.R(5, 1.5, 9.5, 9.5, "o")
    g.R(5, 1.5, 9.5, 2.5, "k")
    g.R(1.5, 5, 9.5, 9.5, "f")
    g.R(1.5, 5, 9.5, 2.5, "k")


same("restore", _restore_w)


@glyph("menu", STEEL, BLUE)
def _menu(g):
    for y in (3, 7, 11):
        g.R(2, y, 12, 2, "k")


@glyph("more", STEEL, BLUE)
def _more(g):
    for x in (3, 8, 13):
        g.R(x - 1.2, 6.8, 2.4, 2.4, "k")


@glyph("more-v", STEEL, BLUE)
def _more_v(g):
    for y in (3, 8, 13):
        g.R(6.8, y - 1.2, 2.4, 2.4, "k")


@glyph("move-to", FOLDER, GREEN)
def _move_to(g):
    x_folder(g, 1, 2, 11, 10)
    x_arrow(g, "r", 11.5, 11, 8)


same("music", lambda g: x_note(g, 8, 8, 14), STEEL, NAVY)


@glyph("network", STEEL, TEAL)
def _network(g):
    g.L([(8, 6), (8, 10), (3, 10), (3, 12)])
    g.L([(8, 10), (13, 10), (13, 12)])
    g.R(4.5, 1.5, 7, 4.5, "a")
    g.R(0.5, 12, 5, 3, "f")
    g.R(10.5, 12, 5, 3, "f")


@glyph("new", PAPER, YELLOW)
def _new(g):
    x_doc(g, 2, 2, 10, 13)
    x_star(g, 12, 4, 3.8, "a")


@glyph("new-file", PAPER, GREEN)
def _new_file(g):
    x_doc(g, 2, 1, 10, 13)
    x_plus(g, 12, 12, 7)


@glyph("new-tab", PAPER, GREEN)
def _new_tab(g):
    g.P([(1, 14), (1, 3), (8, 3), (9, 5), (15, 5), (15, 14)], "f")
    x_plus(g, 8, 9.5, 6)


@glyph("new-window", PAPER, GREEN)
def _new_window(g):
    x_window(g, 1, 1, 12, 11)
    x_plus(g, 12, 12, 7)


@glyph("next", STEEL, BLUE)
def _next(g):
    x_tri(g, "r", 6.5, 8, 11, "a")
    g.R(12, 2.5, 2, 11, "k")


@glyph("previous", STEEL, BLUE)
def _previous(g):
    x_tri(g, "l", 9.5, 8, 11, "a")
    g.R(2, 2.5, 2, 11, "k")


@glyph("seek-forward", STEEL, BLUE)
def _seek_fwd(g):
    x_tri(g, "r", 4.5, 8, 10, "a")
    x_tri(g, "r", 11, 8, 10, "a")


@glyph("seek-backward", STEEL, BLUE)
def _seek_back(g):
    x_tri(g, "l", 5, 8, 10, "a")
    x_tri(g, "l", 11.5, 8, 10, "a")


@glyph("notification", YELLOW, YELLOW)
def _bell(g):
    g.P([(3, 12), (4, 10), (4, 6), (6, 3), (10, 3), (12, 6), (12, 10), (13, 12)], "f")
    g.C(8, 13.5, 1.5, "k")


@glyph("open-with", STEEL, BLUE)
def _open_with(g):
    for x, y in ((1, 1), (6, 1), (1, 6), (6, 6)):
        g.R(x, y, 4, 4, "f")
    x_arrow(g, "r", 11, 12, 8)


@glyph("paste", WOOD, PAPER)
def _paste(g):
    g.R(2, 2.5, 11, 12.5, "f")
    g.R(5, 1, 5, 3, "k")
    g.R(6, 6, 9, 9, "a")
    x_lines(g, 8, 8.5, 5, 3)


@glyph("pause", STEEL, BLUE)
def _pause(g):
    g.R(3.5, 2, 3, 12, "k")
    g.R(9.5, 2, 3, 12, "k")


same("play", lambda g: x_tri(g, "r", 8.5, 8, 13, "a"), STEEL, GREEN)
same("stop", lambda g: g.R(2.5, 2.5, 11, 11, "a"), STEEL, RED)
same("pictures", lambda g: x_picture(g, 1, 2, 14, 12), SKY, GREEN)


@glyph("pin", STEEL, RED)
def _pin(g):
    g.L([(8, 10), (8, 15)], "k", 1.4)
    g.P([(5, 1.5), (11, 1.5), (10, 3), (10, 7), (12.5, 10), (3.5, 10), (6, 7),
         (6, 3)], "a")


@glyph("unpin", STEEL, RED)
def _unpin(g):
    _pin(g)
    g.L([(2, 14), (14, 2)], "k", 1.6)


@glyph("playlist", STEEL, NAVY)
def _playlist(g):
    for i in range(3):
        g.L([(1.5, 3 + i * 3.5), (9, 3 + i * 3.5)], "k", 1.4)
    x_note(g, 12, 11, 8)


@glyph("play-queue", STEEL, GREEN)
def _play_queue(g):
    for i in range(3):
        g.L([(1.5, 3 + i * 3.5), (9, 3 + i * 3.5)], "k", 1.4)
    x_tri(g, "r", 12.5, 11, 7, "a")


@glyph("power", STEEL, RED)
def _power(g):
    g.A(8, 8.5, 5.8, -50, 230, "a", 1.9)
    g.L([(8, 1.5), (8, 8)], "a", 1.9)


@glyph("preview-pane", PAPER, SKY)
def _preview(g):
    g.R(1, 2, 14, 12, "f")
    g.L([(9, 2), (9, 14)])
    g.R(10.5, 4, 3, 3, "a")
    x_lines(g, 3, 5, 4, 4)


@glyph("print", STEEL, PAPER)
def _print(g):
    g.R(4, 1.5, 8, 5, "a")
    g.R(1, 6, 14, 6, "f")
    g.R(4, 10, 8, 5, "a")
    g.R(12, 7.5, 1.5, 1.5, "k")


@glyph("properties", PAPER, BLUE)
def _properties(g):
    g.R(2, 1, 12, 14, "f")
    for i in range(4):
        y = 4 + i * 2.8
        g.R(4, y - 0.8, 1.6, 1.6, "a")
        g.L([(7, y), (12, y)])


@glyph("recent", PAPER, BLUE)
def _recent(g):
    x_circarrow(g, 8, 8, 5.8, 200, 480, "k", ccw=True)
    g.L([(8, 5), (8, 8), (10.5, 9.5)], "k", 1.4)


@glyph("redo", STEEL, BLUE)
def _redo(g):
    g.A(6.5, 10.5, 5, 180, 360, "a", 2.0)
    g.head(11.5, 15, 90, 4.0, "A")


@glyph("undo", STEEL, BLUE)
def _undo(g):
    g.A(9.5, 10.5, 5, 180, 360, "a", 2.0)
    g.head(4.5, 15, 90, 4.0, "A")


same("refresh", lambda g: x_circarrow(g, 8, 8.5, 5.5, 20, 280, "a"), STEEL, GREEN)


@glyph("restart", STEEL, GREEN)
def _restart(g):
    x_circarrow(g, 8, 8.5, 5.5, 0, 270, "a")
    g.C(8, 8, 1.3, "k")


same("rotate-left", lambda g: (g.R(5, 6, 9, 9, "f"),
                               x_circarrow(g, 7, 7, 5, 180, 300, "a", ccw=True)),
     PAPER, BLUE)
same("rotate-right", lambda g: (g.R(2, 6, 9, 9, "f"),
                                x_circarrow(g, 9, 7, 5, 240, 360, "a")),
     PAPER, BLUE)


@glyph("rename", PAPER, BLUE)
def _rename(g):
    g.R(1, 4.5, 14, 7, "f")
    g.R(3, 6.5, 5, 3, "a")
    g.L([(10.5, 3), (10.5, 13)], "k", 1.3)
    g.L([(9.2, 3), (11.8, 3)], "k", 1.3)
    g.L([(9.2, 13), (11.8, 13)], "k", 1.3)


@glyph("repeat", STEEL, BLUE)
def _repeat(g):
    g.L([(3, 9), (3, 4), (11, 4)], "k", 1.6)
    g.head(14, 4, 0, 3, "k")
    g.L([(13, 7), (13, 12), (5, 12)], "k", 1.6)
    g.head(2, 12, 180, 3, "k")


@glyph("repeat-one", STEEL, BLUE)
def _repeat_one(g):
    _repeat(g)
    g.R(7.3, 6, 1.6, 4.5, "a")


@glyph("save", NAVY, PAPER)
def _save(g):
    x_floppy(g)


@glyph("save-as", NAVY, PAPER)
def _save_as(g):
    x_floppy(g, 1, 1, 11)
    x_pencil(g, 8, 15, 15, 8, "k")


same("search", lambda g: x_magn(g), SKY)


@glyph("select-all", STEEL, BLUE)
def _select_all(g):
    x_dashrect(g)
    g.R(4.5, 4.5, 7, 7, "a")


same("select-none", lambda g: x_dashrect(g), STEEL)


@glyph("send", PAPER, BLUE)
def _send(g):
    g.P([(1, 7), (15, 1.5), (10, 14.5), (7.5, 9)], "f")
    g.L([(7.5, 9), (15, 1.5)])


same("settings", lambda g: x_gear(g), STEEL)


@glyph("share", STEEL, BLUE)
def _share(g):
    g.L([(4, 8), (12, 3.5)], "k", 1.3)
    g.L([(4, 8), (12, 12.5)], "k", 1.3)
    for x, y in ((4, 8), (12, 3.5), (12, 12.5)):
        g.C(x, y, 2.4, "a")


@glyph("shuffle", STEEL, BLUE)
def _shuffle(g):
    g.L([(1.5, 4), (5, 4), (10, 12), (12, 12)], "k", 1.5)
    g.L([(1.5, 12), (5, 12), (10, 4), (12, 4)], "k", 1.5)
    g.head(15, 4, 0, 3, "k")
    g.head(15, 12, 0, 3, "k")


@glyph("sign-out", WOOD, GREEN)
def _sign_out(g):
    g.R(1.5, 1.5, 7, 13, "f")
    x_arrow(g, "r", 11.5, 8, 8)


@glyph("skip-back-10", STEEL, BLUE)
def _skip_back(g):
    x_circarrow(g, 8, 8.5, 5.5, 200, 470, "k", ccw=True)
    g.R(5.6, 6.5, 1.3, 4.5, "a")
    g.R(8.3, 6.5, 2.4, 4.5, "o")


@glyph("skip-forward-10", STEEL, BLUE)
def _skip_fwd(g):
    x_circarrow(g, 8, 8.5, 5.5, 70, 340, "k")
    g.R(5.6, 6.5, 1.3, 4.5, "a")
    g.R(8.3, 6.5, 2.4, 4.5, "o")


@glyph("sleep", STEEL, YELLOW)
def _sleep(g):
    pts = []
    for i in range(13):
        a = math.radians(70 + 220 * i / 12)
        pts.append((8 + 6.5 * math.cos(a), 8 + 6.5 * math.sin(a)))
    for i in range(12, -1, -1):
        a = math.radians(95 + 170 * i / 12)
        pts.append((10.5 + 4.5 * math.cos(a), 6.5 + 4.5 * math.sin(a)))
    g.P(pts, "a")


@glyph("slideshow", STEEL, GREEN)
def _slideshow(g):
    g.R(1, 1.5, 14, 9.5, "f")
    x_tri(g, "r", 8, 6.2, 5, "a")
    g.L([(8, 11), (8, 13)])
    g.L([(4, 15), (8, 13), (12, 15)])


@glyph("sort", STEEL, BLUE)
def _sort(g):
    g.L([(4.5, 2), (4.5, 13)], "k", 1.5)
    g.head(4.5, 15, 90, 3.2)
    g.L([(11.5, 14), (11.5, 3)], "k", 1.5)
    g.head(11.5, 1, 270, 3.2)


same("sort-ascending", lambda g: x_bars(g, [3, 6, 9, 12]), STEEL, BLUE)
same("sort-descending", lambda g: x_bars(g, [12, 9, 6, 3]), STEEL, BLUE)


@glyph("tag", ORANGE, ORANGE)
def _tag(g):
    g.P([(1.5, 1.5), (8, 1.5), (14.5, 8), (8, 14.5), (1.5, 8)], "f")
    g.C(5, 5, 1.3, "k")


@glyph("terminal", GRAPHITE, hexrgb("#9be39d"))
def _terminal(g):
    g.R(1, 2, 14, 12, "f")
    g.L([(3.5, 5.5), (6, 8), (3.5, 10.5)], "a", 1.4)
    g.L([(7.5, 10.5), (11.5, 10.5)], "a", 1.4)


same("user", lambda g: x_person(g), BLUE)


@glyph("videos", GRAPHITE, GREEN)
def _videos(g):
    g.R(1, 5, 14, 9.5, "f")
    g.P([(1, 5), (2, 1.5), (15, 1.5), (15, 5)], "o")
    for x in (4, 8, 12):
        g.L([(x, 1.5), (x - 1.2, 5)])
    x_tri(g, "r", 8.3, 9.7, 5, "x")


same("volume", lambda g: (x_speaker(g), g.A(8, 8, 3.2, -50, 50), g.A(8, 8, 5.4, -50, 50),
                          g.A(8, 8, 7.4, -50, 50)), STEEL)
same("volume-medium", lambda g: (x_speaker(g), g.A(8, 8, 3.2, -50, 50),
                                 g.A(8, 8, 5.4, -50, 50)), STEEL)
same("volume-low", lambda g: (x_speaker(g), g.A(8, 8, 3.2, -50, 50)), STEEL)
same("volume-mute", lambda g: (x_speaker(g), x_cross(g, 12.5, 8, 4.5, "a", 1.6)),
     STEEL, RED)


def x_mic(g):
    g.L([(3, 7), (3, 9), (5, 11.5), (11, 11.5), (13, 9), (13, 7)])
    g.L([(8, 11.5), (8, 14.5)])
    g.L([(5, 14.5), (11, 14.5)])
    g.R(5.5, 1.5, 5, 7.5, "f")


same("mic", lambda g: x_mic(g), STEEL)
same("mic-mute", lambda g: (x_mic(g), x_cross(g, 12, 4.5, 5, "a", 1.6)), STEEL, RED)


@glyph("wallpaper", STEEL, GREEN)
def _wallpaper(g):
    g.R(1, 1.5, 14, 10, "f")
    g.P([(2.5, 10), (6, 5.5), (8.5, 8), (10, 6.5), (13.5, 10)], "a")
    g.L([(8, 11.5), (8, 13)])
    g.R(4.5, 13, 7, 1.2, "k")


same("wifi", lambda g: x_wifi(g, 3))


@glyph("zoom-in", SKY, GREEN)
def _zoom_in(g):
    x_magn(g)
    x_plus(g, 6.5, 6.5, 5.5, 1.6, "k")


@glyph("zoom-out", SKY, RED)
def _zoom_out(g):
    x_magn(g)
    x_minus(g, 6.5, 6.5, 5.5, 1.6, "k")


@glyph("logo", NAVY, ORANGE)
def _logo(g):
    g.R(1, 1, 14, 14, "f")
    g.P([(3.5, 3.5), (6, 3.5), (6, 10), (9, 10), (9, 12.5), (3.5, 12.5)], "x")
    g.C(11, 6.5, 2.5, "a")


@glyph("clear", PAPER, RED)
def _clear(g):
    g.P([(1, 8), (5, 3), (15, 3), (15, 13), (5, 13)], "f")
    x_cross(g, 10, 8, 4.5, "a", 1.6)


@glyph("clear-all", PAPER, RED)
def _clear_all(g):
    for i in range(3):
        g.L([(1.5, 3 + i * 4), (8.5, 3 + i * 4)], "k", 1.4)
    x_cross(g, 12, 11, 5, "a", 1.8)


@glyph("audio", STEEL, NAVY)
def _audio(g):
    x_note(g, 8, 8, 14)


# freedesktop and GTK names -> glyph
SYMBOLIC_NAMES = {
    "audio-volume-high": "volume", "audio-volume-low": "volume-low",
    "audio-volume-medium": "volume-medium", "audio-volume-muted": "volume-mute",
    "audio-x-generic": "audio", "avatar-default": "user",
    "computer": "computer", "dialog-error": "error",
    "dialog-information": "info", "dialog-question": "help",
    "dialog-warning": "warning", "document-new": "new-file",
    "document-open-recent": "recent", "document-open": "open",
    "document-save": "save", "drive-harddisk": "drive",
    "edit-clear-all": "clear-all", "edit-clear": "clear", "edit-copy": "copy",
    "edit-cut": "cut", "edit-delete": "delete", "edit-find": "search",
    "edit-paste": "paste", "edit-redo": "redo", "edit-select-all": "select-all",
    "edit-undo": "undo", "emblem-system": "settings",
    "folder-new": "new-folder", "folder-open": "open-folder",
    "go-down": "down", "go-home": "home", "go-next": "forward",
    "go-previous": "back", "go-up": "up", "image-x-generic": "pictures",
    "insert-link": "link", "list-add": "add", "list-remove": "remove",
    "mail-send": "send", "media-eject": "eject",
    "media-playback-pause": "pause", "media-playback-start": "play",
    "media-playback-stop": "stop", "media-playlist-repeat-song": "repeat-one",
    "media-playlist-repeat": "repeat", "media-playlist-shuffle": "shuffle",
    "media-seek-backward": "seek-backward", "media-seek-forward": "seek-forward",
    "media-skip-backward": "previous", "media-skip-forward": "next",
    "network-workgroup": "network", "non-starred": "star-outline",
    "starred": "favorite", "object-select": "check", "open-menu": "menu",
    "pan-end": "pan-right", "pan-start": "pan-left",
    "preferences-system": "settings", "process-stop": "cancel",
    "system-lock-screen": "lock", "system-search": "search",
    "system-shutdown": "power", "tab-new": "new-tab",
    "text-x-generic": "document", "user-desktop": "desktop",
    "user-home": "home", "user-trash": "trash", "value-decrease": "remove",
    "value-increase": "add", "video-x-generic": "videos",
    "view-fullscreen": "fullscreen", "view-grid": "icons-view",
    "view-list": "list-view", "view-more-horizontal": "more",
    "view-more": "more-v", "view-pin": "pin", "view-refresh": "refresh",
    "view-restore": "window-restore", "view-sort-ascending": "sort-ascending",
    "view-sort-descending": "sort-descending", "window-close": "close",
    "window-maximize": "maximize", "window-minimize": "minimize",
    "window-restore": "window-restore", "zoom-in": "zoom-in",
    "zoom-out": "zoom-out",
}


def action_glyph(name):
    """(glyph key, mask?, mirrored?) for an action icon file name."""
    mono = name.endswith(".symbolic")
    n = name[:-len(".symbolic")] if mono else name
    mirror = n.endswith("-rtl")
    if mirror:
        n = n[:-4]
    if n.endswith("-symbolic"):
        n = n[:-len("-symbolic")]
    key = n[len("likeos-"):] if n.startswith("likeos-") else SYMBOLIC_NAMES.get(n, n)
    if key not in GLYPHS:
        raise KeyError("no CDE glyph for action icon %r (%s)" % (name, key))
    return key, mono, mirror


def action_icon(name, size):
    key, mono, mirror = action_glyph(name)
    fn, face, acc = GLYPHS[key]
    g = Glyph(size, mono, face, acc, mirror)
    fn(g)
    return g.surf


TABLES = {"apps": APPS, "devices": DEVICES, "mimetypes": MIMETYPES,
          "places": PLACES, "status": STATUS}
EXTRA_LINKS = {"apps": APP_LINKS, "status": STATUS_LINKS}


# ---------------------------------------------------------------------------

def aliases(context):
    """name -> target of the LikeOS theme's symbolic links in a context."""
    out = {}
    d = os.path.join(LIKEOS, "48x48", context)
    if not os.path.isdir(d):
        return out
    for f in sorted(os.listdir(d)):
        p = os.path.join(d, f)
        if os.path.islink(p) and f.endswith(".png"):
            out[f[:-4]] = os.readlink(p)[:-4]
    return out


def render(fn, size):
    d = Icon(size)
    fn(d)
    return d.surf


def classic_dirs():
    """The LikeOS theme's (size, context) directories, from its tree."""
    out = []
    for sd in sorted(os.listdir(LIKEOS)):
        m = sd.split("x")
        if len(m) != 2 or not m[0].isdigit():
            continue
        for c in sorted(os.listdir(os.path.join(LIKEOS, sd))):
            if os.path.isdir(os.path.join(LIKEOS, sd, c)):
                out.append((int(m[0]), c))
    return out


def drawing(context, name, size):
    """The image for an icon file name (without .png) in a context."""
    if context == "actions":
        return action_icon(name, size)
    table = TABLES.get(context, {})
    if name not in table:
        raise KeyError("no CDE drawing for %s/%s" % (context, name))
    return render(table[name], size)


def write_index(out, dirs):
    ctx = dict(CONTEXTS, actions="Actions")
    names = ["%dx%d/%s" % (s, s, c) for s, c in dirs]
    with open(os.path.join(out, "index.theme"), "w") as f:
        f.write("[Icon Theme]\n"
                "Name=LikeOS-CDE\n"
                "Comment=LikeOS CDE icons (generated by gen-cde-icons.py)\n"
                "Inherits=LikeOS,Adwaita,hicolor\n"
                "Example=folder\n"
                "Directories=%s\n" % ",".join(names))
        for s, c in dirs:
            f.write("\n[%dx%d/%s]\nSize=%d\nContext=%s\nType=Fixed\n"
                    % (s, s, c, s, ctx[c]))


def generate(out):
    for sd in os.listdir(out) if os.path.isdir(out) else []:
        if "x" in sd and os.path.isdir(os.path.join(out, sd)):
            shutil.rmtree(os.path.join(out, sd))
    os.makedirs(out, exist_ok=True)
    count = links = 0
    dirs = classic_dirs()
    # Every icon of the LikeOS theme, at the sizes it has there: its own
    # drawing for each picture, the same symbolic links for the others.
    for size, context in dirs:
        src = os.path.join(LIKEOS, "%dx%d" % (size, size), context)
        dst = os.path.join(out, "%dx%d" % (size, size), context)
        os.makedirs(dst, exist_ok=True)
        for f in sorted(os.listdir(src)):
            if not f.endswith(".png"):
                continue
            p = os.path.join(src, f)
            if os.path.islink(p):
                os.symlink(os.readlink(p), os.path.join(dst, f))
                links += 1
            else:
                drawing(context, f[:-4], size).write_to_png(os.path.join(dst, f))
                count += 1
    # Pictures of this theme only (status symbols, applications of LikeOS
    # whose icons live elsewhere) at every size.
    dirset = set(dirs)
    for context, table in TABLES.items():
        extra = dict((n, t) for n, t in EXTRA_LINKS.get(context, {}).items())
        for size in SIZES:
            dst = os.path.join(out, "%dx%d" % (size, size), context)
            os.makedirs(dst, exist_ok=True)
            dirset.add((size, context))
            for name, fn in table.items():
                if name.startswith("likeos-start-orb"):
                    continue
                f = os.path.join(dst, name + ".png")
                if not os.path.lexists(f):
                    render(fn, size).write_to_png(f)
                    count += 1
            for name, target in sorted(extra.items()):
                f = os.path.join(dst, name + ".png")
                if not os.path.lexists(f):
                    os.symlink(target + ".png", f)
                    links += 1
    write_index(out, sorted(dirset, key=lambda d: (d[0], d[1])))
    print("wrote %d images and %d links to %s" % (count, links, out))


def check(out):
    """Fail unless every icon of the LikeOS theme -- each name, at each
    size, in each context -- has its counterpart here: a picture of the
    right size where LikeOS has a picture, the same link where it has a
    link, and the link's target present."""
    bad = []
    names = set()
    total = 0
    for size, context in classic_dirs():
        src = os.path.join(LIKEOS, "%dx%d" % (size, size), context)
        dst = os.path.join(out, "%dx%d" % (size, size), context)
        for f in sorted(os.listdir(src)):
            if not f.endswith(".png"):
                continue
            total += 1
            names.add(f)
            p, q = os.path.join(src, f), os.path.join(dst, f)
            if os.path.islink(p):
                if not os.path.islink(q) or os.readlink(q) != os.readlink(p):
                    bad.append("%s: not the same link" % q)
                elif not os.path.isfile(q):
                    bad.append("%s: dangling link" % q)
            elif os.path.islink(q) or not os.path.isfile(q):
                bad.append("%s: missing" % q)
            else:
                img = cairo.ImageSurface.create_from_png(q)
                if (img.get_width(), img.get_height()) != (size, size):
                    bad.append("%s: %dx%d" % (q, img.get_width(),
                                                img.get_height()))
    for b in bad[:40]:
        print("MISSING", b)
    print("checked %d icons (%d names) of the LikeOS theme: %d problems"
          % (total, len(names), len(bad)))
    return not bad


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", default=os.path.join(HERE, "LikeOS-CDE"))
    ap.add_argument("--check", action="store_true",
                    help="only check the theme against LikeOS")
    args = ap.parse_args()
    if not args.check:
        generate(args.out)
    if not check(args.out):
        raise SystemExit(1)


if __name__ == "__main__":
    main()

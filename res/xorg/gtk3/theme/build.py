#!/usr/bin/env python3
# Compile the LikeOS GTK 3 theme: src/*.scss -> gtk-3.0/gtk.css, and draw the
# theme's glyph images -> gtk-3.0/assets/*.png.
#
# Needs libsass for Python (pip install libsass; sassc on the same input gives
# the same output) and pycairo.  The compiled CSS and the images are kept in
# the repository, so this only has to be run after changing the sources.
#
# The glyphs are drawn here rather than taken from GTK: GTK's own check mark
# is a 16-pixel picture of a thick stroke that reads blurred and blocky at
# the theme's sizes, and stretching it to another size only makes that
# worse.  These are plain geometric strokes drawn for the exact box the
# theme gives them (16 pixels, and 32 for a doubled screen), so they are
# shown at their own size and never scaled:
#
#   check    the mark of a check box (white, on the accent fill) and of a
#            checked menu item
#   dash     the "mixed" state of a check box
#   bullet   the chosen item of a group in a menu
#   chevron  combo boxes, submenus, expanders, tree views, tab scrolling
#
# The menu marks and chevrons are symbolic images, which GTK recolours to the
# text colour of wherever they are shown.
#
# It also writes:
#
#   gtk-2.0/gtkrc   the Classic look for GTK 2 programs (HexChat), for GTK 2's
#                   own engine
#   cde/LikeOS-CDE-<palette>/
#                   the LikeOS CDE themes, one per palette of
#                   res/xorg/themes/cde: gtk-3.0/gtk.css compiled from
#                   src/gtk-cde.scss with that palette's colours, the bevelled
#                   images it uses (gtk-3.0/assets), gtk-2.0/gtkrc and
#                   webkit/scrollbars.css, the same Motif scroll bars for
#                   web pages (luakit and Claws Mail's HTML view add it)
#
# Copyright (C) 2026 The LikeOS Project

import os
import re
import sys

import cairo
import sass

here = os.path.dirname(os.path.abspath(__file__))
assets = os.path.join(here, "gtk-3.0", "assets")

# The glyph box: the content box of a check (src/_likeos.scss, check) and of
# a menu item's check.  Coordinates below are in this 16-pixel space.
BOX = 16


def draw(name, scale, rgba, paint, symbolic=False, outdir=None):
    """One glyph image, BOX*scale pixels square, transparent around it."""
    size = BOX * scale
    surf = cairo.ImageSurface(cairo.FORMAT_ARGB32, size, size)
    cr = cairo.Context(surf)
    cr.scale(scale, scale)
    cr.set_source_rgba(*rgba)
    paint(cr, scale)
    suffix = "" if scale == 1 else "@%d" % scale
    if symbolic:
        suffix += ".symbolic"
    surf.write_to_png(os.path.join(outdir or assets, "%s%s.png" % (name, suffix)))


def stroke(points, width):
    """A polyline with round ends and joins."""
    def paint(cr, scale):
        cr.set_line_width(width)
        cr.set_line_cap(cairo.LINE_CAP_ROUND)
        cr.set_line_join(cairo.LINE_JOIN_ROUND)
        cr.move_to(*points[0])
        for p in points[1:]:
            cr.line_to(*p)
        cr.stroke()
    return paint


# The check: a short stroke down into the corner and a long one up to the
# right, the corner a little left of centre.  Two units wide on the
# accent-filled box, where it has to read white on blue at a glance; one and
# three quarters in a menu, beside text of the same weight.
CHECK = [(4.25, 8.5), (7.0, 11.25), (11.75, 5.0)]
check_box = stroke(CHECK, 2.0)
check_menu = stroke(CHECK, 1.75)

# The "mixed" state: a level bar with round ends, centred.
dash = stroke([(4.5, 8), (11.5, 8)], 2.0)


def bullet(cr, scale):
    # A small solid dot, centred.
    cr.arc(8, 8, 2.75, 0, 2 * 3.141592653589793)
    cr.fill()


# Chevrons: eight units across and four deep, one and a quarter units wide
# with round ends and a round point, centred in the 16-unit box.
CHEVRONS = {
    "chevron-down": [(4, 6), (8, 10), (12, 6)],
    "chevron-up": [(4, 10), (8, 6), (12, 10)],
    "chevron-right": [(6, 4), (10, 8), (6, 12)],
    "chevron-left": [(10, 4), (6, 8), (10, 12)],
}

WHITE = (1, 1, 1, 1)
# Symbolic glyphs are drawn in black: GTK replaces black in a file named
# *.symbolic.png with the colour of the text where it is shown
# (-gtk-recolor()), so one image serves every state -- secondary grey at
# rest, the text colour under the pointer, the disabled grey.
BLACK = (0, 0, 0, 1)

os.makedirs(assets, exist_ok=True)
# Images of an earlier version of the theme that nothing uses any more.
for old in ("pill.png", "pill@2.png", "check-menu.png", "check-menu@2.png",
            "caret-down.symbolic.png", "caret-up.symbolic.png",
            "caret-left.symbolic.png", "caret-right.symbolic.png"):
    if os.path.exists(os.path.join(assets, old)):
        os.remove(os.path.join(assets, old))

def draw_glyphs(outdir=None):
    for scale in (1, 2):
        # On the accent-filled box of a check button (and its pale disabled
        # fill): white.
        draw("check", scale, WHITE, check_box, outdir=outdir)
        draw("dash", scale, WHITE, dash, outdir=outdir)

    # The menu marks as symbolic images, for places whose colour follows
    # the text (a disabled menu item, a check in a popover), and the
    # chevrons.  One size only: the theme cannot pick a doubled symbolic
    # image (see glyph() in src/_drawing.scss).
    draw("check", 1, BLACK, check_menu, symbolic=True, outdir=outdir)
    draw("dash", 1, BLACK, stroke([(4.5, 8), (11.5, 8)], 1.75),
         symbolic=True, outdir=outdir)
    draw("bullet", 1, BLACK, bullet, symbolic=True, outdir=outdir)
    for name, pts in CHEVRONS.items():
        draw(name, 1, BLACK, stroke(pts, 1.25), symbolic=True,
             outdir=outdir)


draw_glyphs()


def split_rules(text):
    """The top-level blocks of expanded CSS: (prelude, body) pairs, comments
    and @define-color lines as (text, None)."""
    out = []
    i, n = 0, len(text)
    while i < n:
        if text.startswith("/*", i):
            j = text.index("*/", i) + 2
            out.append((text[i:j], None))
            i = j
            continue
        if text[i].isspace():
            j = i
            while j < n and text[j].isspace():
                j += 1
            out.append((text[i:j], None))
            i = j
            continue
        # A statement ends at ';' (an @-statement) or with its block.
        brace = text.find("{", i)
        semi = text.find(";", i)
        if semi != -1 and (brace == -1 or semi < brace):
            out.append((text[i:semi + 1], None))
            i = semi + 1
            continue
        depth, j = 0, brace
        while True:
            if text[j] == "{":
                depth += 1
            elif text[j] == "}":
                depth -= 1
                if depth == 0:
                    break
            j += 1
        out.append((text[i:brace], text[brace:j + 1]))
        i = j + 1
    return out


def backdrop(css):
    """Drop the :backdrop selectors of Adwaita's part of the theme.

    GTK puts a window that is not focused in the backdrop state, and
    Adwaita restyles most widgets there -- greyed text and icons, flattened
    buttons, radio buttons that lose their dot, accent selections and
    switches drawn differently.  In LikeOS an inactive window changes nothing
    but its title row (and the tint of a list's selection), so in this theme
    the backdrop state looks like the normal one: Adwaita's :backdrop
    selectors are removed from its rules (between the LIKEOS-ADWAITA marks
    of src/_common.scss), and a rule left with no selector goes.  The LikeOS
    partials after it keep theirs -- the few places where an inactive window
    is marked are written there.
    """

    begin = css.index("/* LIKEOS-ADWAITA-BEGIN */")
    end = css.index("/* LIKEOS-ADWAITA-END */")
    out = []
    for prelude, body in split_rules(css[begin:end]):
        if body is None or prelude.lstrip().startswith("@"):
            out.append(prelude + (body or ""))
            continue
        sels = [x.strip() for x in prelude.split(",")]
        keep = [x for x in sels if ":backdrop" not in x]
        if not keep:
            continue
        if len(keep) == len(sels):
            out.append(prelude + body)
        else:
            out.append(",\n".join(keep) + " " + body)
    return css[:begin] + "".join(out) + css[end:]


css = sass.compile(filename=os.path.join(here, "src", "gtk-contained.scss"),
                   output_style="expanded")
css = backdrop(css)
header = ("/* LikeOS GTK 3 theme.  GENERATED from src/ by build.py -- edit the "
          ".scss sources, not this file. */\n")
out = os.path.join(here, "gtk-3.0", "gtk.css")
with open(out, "w") as f:
    f.write(header + css)
print("wrote", out, len(css.splitlines()), "lines", file=sys.stderr)


# ---------------------------------------------------------------------------
# The Classic theme for GTK 2 programs (HexChat): gtk-2.0/gtkrc, installed as
# /usr/share/themes/LikeOS/gtk-2.0/gtkrc.  GTK 2's default engine, which
# draws one-pixel frames shaded from the face colour; the colours are those
# of src/_colors.scss (light window, white content, the LikeOS blue for the
# selection and progress), so a GTK 2 window sits beside the GTK 3 ones.
# ---------------------------------------------------------------------------
CLASSIC_GTKRC = """# LikeOS Classic GTK 2 theme.  GENERATED by res/xorg/gtk3/theme/build.py;
# the colours are those of src/_colors.scss.

gtk-font-name = "Selawik 9"

style "likeos" {
	font_name = "Selawik 9"
	xthickness = 1
	ythickness = 1

	bg[NORMAL] = "#f5f7fb"
	bg[PRELIGHT] = "#f2f5fa"
	bg[ACTIVE] = "#ebeff6"
	bg[SELECTED] = "#3b74f0"
	bg[INSENSITIVE] = "#f5f7fb"
	fg[NORMAL] = "#141a24"
	fg[PRELIGHT] = "#141a24"
	fg[ACTIVE] = "#141a24"
	fg[SELECTED] = "#ffffff"
	fg[INSENSITIVE] = "#a3abb9"
	base[NORMAL] = "#ffffff"
	base[PRELIGHT] = "#eef3fd"
	base[ACTIVE] = "#e6eaf1"
	base[SELECTED] = "#dce7fd"
	base[INSENSITIVE] = "#f5f7fb"
	text[NORMAL] = "#141a24"
	text[PRELIGHT] = "#141a24"
	text[ACTIVE] = "#141a24"
	text[SELECTED] = "#141a24"
	text[INSENSITIVE] = "#a3abb9"

	GtkWidget::focus-line-width = 1
	GtkWidget::focus-padding = 1
	GtkWidget::focus-line-pattern = ""
	GtkWidget::interior-focus = 1
	GtkWidget::link-color = "#2251c4"
	GtkWidget::visited-link-color = "#5b3fc4"
	GtkWidget::cursor-color = "#141a24"
	GtkButton::default-border = { 0, 0, 0, 0 }
	GtkButton::default-outside-border = { 0, 0, 0, 0 }
	GtkButton::inner-border = { 8, 8, 3, 3 }
	GtkButton::child-displacement-x = 0
	GtkButton::child-displacement-y = 0
	GtkCheckButton::indicator-size = 14
	GtkCheckButton::indicator-spacing = 3
	GtkRange::slider-width = 12
	GtkRange::trough-border = 0
	GtkRange::stepper-size = 0
	GtkScrollbar::min-slider-length = 40
	GtkScrollbar::has-backward-stepper = 0
	GtkScrollbar::has-forward-stepper = 0
	GtkScrollbar::has-secondary-backward-stepper = 0
	GtkScrollbar::has-secondary-forward-stepper = 0
	GtkMenuBar::shadow-type = GTK_SHADOW_NONE
	GtkMenuBar::internal-padding = 2
	GtkMenu::horizontal-padding = 0
	GtkMenu::vertical-padding = 4
	GtkMenuItem::selected-shadow-type = GTK_SHADOW_NONE
	GtkMenuItem::horizontal-padding = 6
	GtkToolbar::shadow-type = GTK_SHADOW_NONE
	GtkHandleBox::shadow-type = GTK_SHADOW_NONE
	GtkEntry::inner-border = { 6, 6, 4, 4 }
	GtkPaned::handle-size = 3
	GtkTreeView::expander-size = 12
	GtkExpander::expander-size = 12
	GtkScrolledWindow::scrollbar-spacing = 0
	GtkNotebook::tab-overlap = 0
}

# Push buttons: a near-white face, a little cooler under the pointer and
# darker pressed.
style "likeos-button" = "likeos" {
	bg[NORMAL] = "#fbfcfe"
	bg[PRELIGHT] = "#f2f5fa"
	bg[ACTIVE] = "#ebeff6"
	bg[INSENSITIVE] = "#f5f7fb"
}

# Menus are white; the item under the pointer is a pale blue, the text
# staying dark.
style "likeos-menu" = "likeos" {
	bg[NORMAL] = "#ffffff"
}
style "likeos-menuitem" = "likeos" {
	bg[PRELIGHT] = "#eef3fd"
	fg[PRELIGHT] = "#141a24"
	text[PRELIGHT] = "#141a24"
}
style "likeos-menubar" = "likeos" {
	bg[NORMAL] = "#f5f7fb"
}

# Scroll bars: the thumb a grey on the window colour.
style "likeos-scrollbar" = "likeos" {
	bg[NORMAL] = "#b9bfca"
	bg[PRELIGHT] = "#9aa1ad"
	bg[ACTIVE] = "#f5f7fb"
}

# Progress bars: GTK 2 fills the done part in the pointer (PRELIGHT)
# colours; here the LikeOS blue, as in the GTK 3 theme.
style "likeos-progress" = "likeos" {
	bg[PRELIGHT] = "#3b74f0"
	fg[PRELIGHT] = "#ffffff"
}

# Tool tips: small dark labels, as in the GTK 3 theme.
style "likeos-tooltip" = "likeos" {
	xthickness = 6
	ythickness = 4
	bg[NORMAL] = "#1f2636"
	fg[NORMAL] = "#eef2fa"
}

class "GtkWidget" style "likeos"
class "GtkButton" style "likeos-button"
class "GtkMenu" style "likeos-menu"
class "GtkMenuBar" style "likeos-menubar"
widget_class "*MenuItem*" style "likeos-menuitem"
widget_class "*<GtkMenuItem>*" style "likeos-menuitem"
class "GtkScrollbar" style "likeos-scrollbar"
class "GtkProgressBar" style "likeos-progress"
widget "gtk-tooltip*" style "likeos-tooltip"
"""
os.makedirs(os.path.join(here, "gtk-2.0"), exist_ok=True)
with open(os.path.join(here, "gtk-2.0", "gtkrc"), "w") as f:
    f.write(CLASSIC_GTKRC)


# ---------------------------------------------------------------------------
# The LikeOS CDE themes: one per palette of res/xorg/themes/cde, written to
# cde/LikeOS-CDE-<id>/ (installed as /usr/share/themes/LikeOS-CDE-<id>):
#
#   gtk-3.0/gtk.css    src/gtk-cde.scss compiled with the palette in front
#   gtk-3.0/assets/    the glyphs above, and the Motif images drawn below in
#                      the palette's colours
#   gtk-2.0/gtkrc      the same palette for GTK 2 programs (HexChat)
# ---------------------------------------------------------------------------
CDE_DATA = os.path.normpath(os.path.join(here, "..", "..", "themes", "cde"))
CDE_OUT = os.path.join(here, "cde")
CDE_SLOTS = ("active", "inactive", "ws1", "ws2", "ws3", "ws4", "panel",
             "window", "text", "select")


def read_palette(pid):
    """The palette file as a dict: name, and <slot>_<bg|fg|ts|bs>."""
    pal = {}
    with open(os.path.join(CDE_DATA, "palettes", pid + ".conf")) as f:
        for line in f:
            line = line.strip()
            if not line or line.startswith("#") or "=" not in line:
                continue
            k, v = line.split("=", 1)
            pal[k.strip()] = v.strip()
    for s in CDE_SLOTS:
        for k in ("bg", "fg", "ts", "bs"):
            if "%s_%s" % (s, k) not in pal:
                sys.exit("palette %s: no %s_%s" % (pid, s, k))
    return pal


def rgb01(h):
    h = h.lstrip("#")
    return tuple(int(h[i:i + 2], 16) / 255.0 for i in (0, 2, 4))


def arm(h):
    """The armed (pressed) shade: 15% towards black, as cde-arm()."""
    return tuple(v * 0.85 for v in rgb01(h))


def inset_polygon(pts, w):
    """The convex polygon pts with every edge moved w inwards."""
    n = len(pts)
    cx = sum(p[0] for p in pts) / n
    cy = sum(p[1] for p in pts) / n
    lines = []
    for i in range(n):
        (x0, y0), (x1, y1) = pts[i], pts[(i + 1) % n]
        dx, dy = x1 - x0, y1 - y0
        ln = (dx * dx + dy * dy) ** 0.5
        nx, ny = -dy / ln, dx / ln
        if (cx - x0) * nx + (cy - y0) * ny < 0:
            nx, ny = -nx, -ny
        lines.append(((x0 + nx * w, y0 + ny * w), (dx, dy), (nx, ny)))
    out = []
    for i in range(n):
        (p, d, _), (q, e, _) = lines[i - 1], lines[i]
        den = d[0] * e[1] - d[1] * e[0]
        t = ((q[0] - p[0]) * e[1] - (q[1] - p[1]) * e[0]) / den
        out.append((p[0] + d[0] * t, p[1] + d[1] * t))
    return out, [l[2] for l in lines]


def bevel_shape(path, size, pts, face, light, dark, width):
    """A Motif-bevelled convex shape: the face, and each edge in the light
    colour where it faces up or left, the dark one where it faces down or
    right."""
    for scale in (1, 2):
        s = size * scale
        surf = cairo.ImageSurface(cairo.FORMAT_ARGB32, s, s)
        cr = cairo.Context(surf)
        cr.scale(scale, scale)
        inner, normals = inset_polygon(pts, width)
        cr.set_source_rgb(*face)
        cr.move_to(*pts[0])
        for p in pts[1:]:
            cr.line_to(*p)
        cr.close_path()
        cr.fill()
        n = len(pts)
        for i in range(n):
            nx, ny = normals[i]
            # The inward normal of a top or left edge points down-right.
            lit = (nx + ny) > 0.01 or (abs(nx + ny) <= 0.01 and ny > 0)
            cr.set_source_rgb(*(light if lit else dark))
            a, b = pts[i], pts[(i + 1) % n]
            c, d = inner[(i + 1) % n], inner[i]
            cr.move_to(*a)
            cr.line_to(*b)
            cr.line_to(*c)
            cr.line_to(*d)
            cr.close_path()
            cr.fill()
        suffix = "" if scale == 1 else "@2"
        surf.write_to_png(path % suffix)


def draw_cde_assets(outdir, pal):
    os.makedirs(outdir, exist_ok=True)
    draw_glyphs(outdir)
    face = rgb01(pal["window_bg"])
    ts, bs = rgb01(pal["window_ts"]), rgb01(pal["window_bs"])
    # Arrows: a triangle in a 15-pixel box, raised, and sunken in the armed
    # shade while pressed.
    arrows = {
        "up": [(7.5, 1.5), (13.5, 13.5), (1.5, 13.5)],
        "down": [(1.5, 1.5), (13.5, 1.5), (7.5, 13.5)],
        "left": [(1.5, 7.5), (13.5, 1.5), (13.5, 13.5)],
        "right": [(1.5, 1.5), (13.5, 7.5), (1.5, 13.5)],
    }
    for name, pts in arrows.items():
        bevel_shape(os.path.join(outdir, "cde-arrow-%s%%s.png" % name), 15,
                    pts, face, ts, bs, 1.6)
        bevel_shape(os.path.join(outdir, "cde-arrow-%s-pressed%%s.png" % name),
                    15, pts, arm(pal["window_bg"]), bs, ts, 1.6)
    # Expander arrows: a solid triangle in the text colour of what they sit
    # on (an expander in a window, or a row of a list), bevelled in its top
    # shadow and a darker shade of the triangle itself, so it stands out
    # on the face whatever the palette; in an 11-pixel box for expanders,
    # centred in the 15-pixel box for the rows of a list.
    tri = {
        "right": [(1, 0.5), (10.5, 5.5), (1, 10.5)],
        "left": [(10, 0.5), (10, 10.5), (0.5, 5.5)],
        "down": [(0.5, 1), (10.5, 1), (5.5, 10.5)],
    }
    for prefix, slot, size in (("cde-expander", "window", 11),
                               ("cde-tree-expander", "text", 15)):
        fg = rgb01(pal[slot + "_fg"])
        shade = tuple(v * 0.515 for v in fg)
        off = (size - 11) / 2
        for name, pts in tri.items():
            bevel_shape(os.path.join(outdir, "%s-%s%%s.png" % (prefix, name)),
                        size, [(x + off, y + off) for x, y in pts], fg,
                        rgb01(pal[slot + "_ts"]), shade, 1.2)
    # Radio buttons: a diamond, raised in the window colour when off,
    # sunken in the selection colour when on.
    diamond = [(8, 1), (15, 8), (8, 15), (1, 8)]
    bevel_shape(os.path.join(outdir, "cde-radio%s.png"), 16, diamond, face,
                ts, bs, 2)
    bevel_shape(os.path.join(outdir, "cde-radio-checked%s.png"), 16, diamond,
                rgb01(pal["select_bg"]), bs, ts, 2)

    # The check box's X and the mixed state's bar: symbolic, recoloured to
    # the text colour, drawn for the 12-pixel box of a check.
    def mark(name, lines):
        surf = cairo.ImageSurface(cairo.FORMAT_ARGB32, 12, 12)
        cr = cairo.Context(surf)
        cr.set_source_rgb(0, 0, 0)
        cr.set_line_width(2)
        cr.set_line_cap(cairo.LINE_CAP_SQUARE)
        for (a, b) in lines:
            cr.move_to(*a)
            cr.line_to(*b)
        cr.stroke()
        surf.write_to_png(os.path.join(outdir, "%s.symbolic.png" % name))
    mark("cde-check", [((2.5, 2.5), (9.5, 9.5)), ((9.5, 2.5), (2.5, 9.5))])
    mark("cde-dash", [((2.5, 6), (9.5, 6))])


RADIUS = re.compile(r"((?:border(?:-top-left|-top-right|-bottom-left|"
                    r"-bottom-right)?-radius)|-gtk-outline-radius)\s*:[^;}]*")
COMMENT = re.compile(r"/\*.*?\*/\s*", re.S)


def cde_css(pid, pal):
    lines = ["$cde-name: \"%s\";" % pal["name"]]
    for s in CDE_SLOTS:
        for k in ("bg", "fg", "ts", "bs"):
            lines.append("$cde-%s-%s: %s;" % (s, k, pal["%s_%s" % (s, k)]))
    source = "\n".join(lines) + "\n@import 'gtk-cde';\n"
    css = sass.compile(string=source,
                       include_paths=[os.path.join(here, "src")],
                       output_style="expanded")
    css = backdrop(css)
    # Square corners throughout, and no comments (eight copies of the
    # sheet are installed; the sources carry the explanations).
    css = RADIUS.sub(lambda m: m.group(1) + ": 0", css)
    css = COMMENT.sub("", css)
    css = "\n".join(l.strip() for l in css.splitlines() if l.strip()) + "\n"
    header = ("/* LikeOS CDE GTK 3 theme, palette \"%s\".  GENERATED from "
              "src/ by build.py -- edit the .scss sources, not this file. "
              "*/\n" % pal["name"])
    return header + css


def gtk2_rc(pid, pal):
    """A GTK 2 theme in the palette: GTK's default engine already draws
    Motif bevels (out for raised, in for sunken), so the palette colours,
    two-pixel shadows, arrow buttons on scroll bars and raised menu items
    are all it needs."""
    w = pal
    arm_hex = "#%02x%02x%02x" % tuple(int(round(v * 255))
                                     for v in arm(w["window_bg"]))

    def mix(a, b, t):
        a, b = rgb01(a), rgb01(b)
        return "#%02x%02x%02x" % tuple(int(round((x + (y - x) * t) * 255))
                                       for x, y in zip(a, b))
    insens = mix(w["window_fg"], w["window_bg"], 0.55)
    return """# LikeOS CDE GTK 2 theme, palette "%(name)s".  GENERATED by
# res/xorg/gtk3/theme/build.py from res/xorg/themes/cde/palettes/%(pid)s.conf.

gtk-font-name = "DejaVu Serif 10"

style "likeos-cde" {
	font_name = "DejaVu Serif 10"
	xthickness = 2
	ythickness = 2

	bg[NORMAL] = "%(wbg)s"
	bg[PRELIGHT] = "%(wbg)s"
	bg[ACTIVE] = "%(arm)s"
	bg[SELECTED] = "%(sbg)s"
	bg[INSENSITIVE] = "%(wbg)s"
	fg[NORMAL] = "%(wfg)s"
	fg[PRELIGHT] = "%(wfg)s"
	fg[ACTIVE] = "%(wfg)s"
	fg[SELECTED] = "%(sfg)s"
	fg[INSENSITIVE] = "%(insens)s"
	base[NORMAL] = "%(tbg)s"
	base[PRELIGHT] = "%(tbg)s"
	base[ACTIVE] = "%(sbg)s"
	base[SELECTED] = "%(sbg)s"
	base[INSENSITIVE] = "%(wbg)s"
	text[NORMAL] = "%(tfg)s"
	text[PRELIGHT] = "%(tfg)s"
	text[ACTIVE] = "%(sfg)s"
	text[SELECTED] = "%(sfg)s"
	text[INSENSITIVE] = "%(insens)s"

	GtkWidget::focus-line-width = 1
	GtkWidget::focus-line-pattern = ""
	GtkWidget::interior-focus = 1
	GtkButton::default-border = { 2, 2, 2, 2 }
	GtkButton::default-outside-border = { 0, 0, 0, 0 }
	GtkButton::child-displacement-x = 0
	GtkButton::child-displacement-y = 0
	GtkCheckButton::indicator-size = 13
	GtkRange::slider-width = 15
	GtkRange::stepper-size = 15
	GtkRange::trough-border = 2
	GtkScrollbar::min-slider-length = 24
	GtkScrollbar::has-backward-stepper = 1
	GtkScrollbar::has-forward-stepper = 1
	GtkScrollbar::has-secondary-backward-stepper = 0
	GtkScrollbar::has-secondary-forward-stepper = 0
	GtkMenuBar::shadow-type = GTK_SHADOW_OUT
	GtkMenuItem::selected-shadow-type = GTK_SHADOW_OUT
	GtkToolbar::shadow-type = GTK_SHADOW_OUT
	GtkPaned::handle-size = 6
	GtkTreeView::expander-size = 11
}

# Menus and the menu bar: an item under the pointer is raised in the window
# colour, as in a Motif menu, not filled with the selection colour.
style "likeos-cde-menuitem" = "likeos-cde" {
	bg[PRELIGHT] = "%(wbg)s"
	fg[PRELIGHT] = "%(wfg)s"
	text[PRELIGHT] = "%(wfg)s"
}

# Progress bars: GTK 2 fills the done part in the pointer (PRELIGHT)
# colours; here the selection colours, as in the GTK 3 theme.
style "likeos-cde-progress" = "likeos-cde" {
	bg[PRELIGHT] = "%(sbg)s"
	fg[PRELIGHT] = "%(sfg)s"
}

style "likeos-cde-tooltip" = "likeos-cde" {
	xthickness = 4
	ythickness = 3
	bg[NORMAL] = "%(tbg)s"
	fg[NORMAL] = "%(tfg)s"
}

class "GtkWidget" style "likeos-cde"
widget_class "*MenuItem*" style "likeos-cde-menuitem"
widget_class "*<GtkMenuItem>*" style "likeos-cde-menuitem"
class "GtkProgressBar" style "likeos-cde-progress"
widget "gtk-tooltip*" style "likeos-cde-tooltip"
""" % dict(name=w["name"], pid=pid, wbg=w["window_bg"], wfg=w["window_fg"],
           arm=arm_hex, sbg=w["select_bg"], sfg=w["select_fg"],
           tbg=w["text_bg"], tfg=w["text_fg"], insens=insens)


def svg_arrow(pts, face, light, dark, width):
    """The bevelled triangle of bevel_shape() as an SVG picture (a data:
    URL for a style sheet): the face, each edge in the light colour where
    it faces up or left, the dark one where it faces down or right."""
    inner, normals = inset_polygon(pts, width)
    hexc = lambda c: "%23" + c.lstrip("#")
    poly = lambda ps, c: ("<polygon fill='%s' points='%s'/>" % (
        hexc(c), " ".join("%.2f,%.2f" % p for p in ps)))
    parts = [poly(pts, face)]
    n = len(pts)
    for i in range(n):
        nx, ny = normals[i]
        lit = (nx + ny) > 0.01 or (abs(nx + ny) <= 0.01 and ny > 0)
        a, b = pts[i], pts[(i + 1) % n]
        parts.append(poly([a, b, inner[(i + 1) % n], inner[i]],
                          light if lit else dark))
    return ("url(\"data:image/svg+xml,<svg xmlns='http://www.w3.org/2000/svg'"
            " width='15' height='15' viewBox='0 0 15 15'>%s</svg>\")"
            % "".join(parts))


def webkit_scrollbars_css(pal):
    """The Motif scroll bar of the GTK theme (src/_cde.scss) for web
    pages, as ::-webkit-scrollbar rules: luakit and Claws Mail's HTML view
    add it as a user style sheet under this theme.  The bar is sunken in
    the trough colour, the arrows at both ends are the bevelled triangles
    of the GTK theme's buttons, the thumb is raised in the window colour.
    The parts are 19 pixels thick like GTK's: a 2-pixel bevel round the
    bar, and each part inside it (a transparent 2-pixel border lets the
    bar's bevel show)."""
    hx = lambda t: "#%02x%02x%02x" % tuple(int(round(v * 255)) for v in t)
    face, ts, bs = pal["window_bg"], pal["window_ts"], pal["window_bs"]
    trough = hx(arm(face))
    arrows = {
        "up": [(7.5, 1.5), (13.5, 13.5), (1.5, 13.5)],
        "down": [(1.5, 1.5), (13.5, 1.5), (7.5, 13.5)],
        "left": [(1.5, 7.5), (13.5, 1.5), (13.5, 13.5)],
        "right": [(1.5, 1.5), (13.5, 7.5), (1.5, 13.5)],
    }
    out = ["/* LikeOS CDE scroll bars for web pages, palette \"%s\".  "
           "GENERATED by build.py. */" % pal["name"],
           "::-webkit-scrollbar { width: 19px; height: 19px; "
           "background-color: %s; border: 2px solid; "
           "border-color: %s %s %s %s; }" % (trough, bs, ts, ts, bs),
           "::-webkit-scrollbar-thumb { border: 2px solid transparent; "
           "background-clip: padding-box; background-color: %s; "
           "box-shadow: inset 2px 2px 0 0 %s, inset -2px -2px 0 0 %s; }"
           % (face, ts, bs),
           "::-webkit-scrollbar-thumb:vertical { min-height: 28px; }",
           "::-webkit-scrollbar-thumb:horizontal { min-width: 28px; }",
           "::-webkit-scrollbar-button:start:increment, "
           "::-webkit-scrollbar-button:end:decrement { display: none; }",
           "::-webkit-scrollbar-button { width: 19px; height: 19px; "
           "border: 2px solid transparent; background-color: transparent; "
           "background-clip: padding-box; background-origin: padding-box; "
           "background-repeat: no-repeat; background-position: center; "
           "background-size: 15px 15px; }",
           "::-webkit-scrollbar-corner { background-color: %s; }" % face]
    for orient, dec, inc in (("vertical", "up", "down"),
                             ("horizontal", "left", "right")):
        for pos, way, name in (("start", "decrement", dec),
                               ("end", "increment", inc)):
            sel = "::-webkit-scrollbar-button:%s:%s:%s" % (orient, pos, way)
            out.append("%s { background-image: %s; }" % (
                sel, svg_arrow(arrows[name], face, ts, bs, 1.6)))
            out.append("%s:active { background-image: %s; }" % (
                sel, svg_arrow(arrows[name], trough, bs, ts, 1.6)))
    return "\n".join(out) + "\n"


def build_cde():
    with open(os.path.join(CDE_DATA, "palettes.list")) as f:
        pids = [l.strip() for l in f if l.strip()]
    for pid in pids:
        pal = read_palette(pid)
        root = os.path.join(CDE_OUT, "LikeOS-CDE-" + pid)
        gtk3 = os.path.join(root, "gtk-3.0")
        draw_cde_assets(os.path.join(gtk3, "assets"), pal)
        css = cde_css(pid, pal)
        with open(os.path.join(gtk3, "gtk.css"), "w") as f:
            f.write(css)
        gtk2 = os.path.join(root, "gtk-2.0")
        os.makedirs(gtk2, exist_ok=True)
        with open(os.path.join(gtk2, "gtkrc"), "w") as f:
            f.write(gtk2_rc(pid, pal))
        webkit = os.path.join(root, "webkit")
        os.makedirs(webkit, exist_ok=True)
        with open(os.path.join(webkit, "scrollbars.css"), "w") as f:
            f.write(webkit_scrollbars_css(pal))
        print("wrote", root, len(css.splitlines()), "lines", file=sys.stderr)


build_cde()

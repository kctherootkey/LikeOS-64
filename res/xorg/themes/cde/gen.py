#!/usr/bin/env python3
# Generate the data of the LikeOS CDE theme: palettes, backdrops and the
# previews Settings and the installer show.
#
# Everything here is drawn procedurally (pycairo and Pillow) from the tables
# below; nothing is taken from any other desktop.  The outputs are committed,
# like the icon theme and the compiled gtk.css, so this only has to be run
# after changing a table or a drawing.  The output is deterministic: running
# it again on unchanged sources reproduces the same files.
#
#   palettes/<id>.conf        one per palette (format: tmp/PLAN-cde.md)
#   palettes.list             palette ids in display order, default first
#   backdrops/sky-<p>.png     the default backdrop, a 1920x1200 dithered sky
#   backdrops/<b>-<p>.png     tiles, recoloured for each palette
#   backdrops.list            backdrop ids in display order, default first
#   thumbs/palette-<p>.png    a strip of the palette's colours
#   thumbs/backdrop-<b>-<p>.png   a 96x72 preview of each backdrop
#
# Usage:  gen.py [--out DIR]       (default: this directory)
#
# Host requirements: Python 3 with pycairo and Pillow.
#
# Copyright (C) 2026 The LikeOS Project

import argparse
import io
import math
import os
import random

import cairo
from PIL import Image

HERE = os.path.dirname(os.path.abspath(__file__))

# ---------------------------------------------------------------------------
# Palettes.
#
# Each palette gives the background of every colour slot; the shadows and the
# text colour are derived (shades() below) and written to the .conf files, so
# that no reader has to compute them.  The slots:
#
#   active     title and frame of the window with the focus
#   inactive   title and frame of the other windows
#   ws1..ws4   the four workspace buttons of the panel (ws1 also tints the
#              sky backdrop)
#   panel      the panel (taskbar) and its menus
#   window     the face of windows, dialogs, buttons and menus
#   text       the inside of lists, fields and text areas
#   select     selected items and the progress fill
# ---------------------------------------------------------------------------
SLOTS = ('active', 'inactive', 'ws1', 'ws2', 'ws3', 'ws4', 'panel', 'window',
	 'text', 'select')

# id, display name, slot backgrounds.  The first one is the default.
PALETTES = [
	('harbor', 'Harbor', dict(
		active='#eda870', inactive='#9da2ad', ws1='#8998aa',
		ws2='#c6b2a8', ws3='#4992a7', ws4='#b7878d', panel='#9da2ad',
		window='#4992a7', text='#c6b2a8', select='#8998aa')),
	('heather', 'Heather', dict(
		active='#d5802e', inactive='#b75f5f', ws1='#4d648d',
		ws2='#887ca3', ws3='#be826f', ws4='#467976', panel='#b75f5f',
		window='#887ca3', text='#c9c0da', select='#be826f')),
	('tidepool', 'Tidepool', dict(
		active='#b65c71', inactive='#638a7a', ws1='#4b5e61',
		ws2='#b65c71', ws3='#833b47', ws4='#794655', panel='#638a7a',
		window='#6d968a', text='#a9c6bd', select='#833b47')),
	('deepwater', 'Deep Water', dict(
		active='#a07994', inactive='#1e5e6d', ws1='#477e80',
		ws2='#45515a', ws3='#38437e', ws4='#005976', panel='#1e5e6d',
		window='#0c5a87', text='#1a6a95', select='#8db2c6')),
	('saffron', 'Saffron', dict(
		active='#d17b5c', inactive='#94784d', ws1='#94784d',
		ws2='#d6c38f', ws3='#8d8f56', ws4='#d17b5c', panel='#b39559',
		window='#b39559', text='#ebdfb2', select='#8d8f56')),
	('mossbank', 'Mossbank', dict(
		active='#9476a3', inactive='#6f7144', ws1='#6f7144',
		ws2='#a5a76c', ws3='#b39559', ws4='#9476a3', panel='#8d8f56',
		window='#8d8f56', text='#dcdcb4', select='#b39559')),
	('driftwood', 'Driftwood', dict(
		active='#e0a070', inactive='#b4aa94', ws1='#a0b2c8',
		ws2='#c6b2a8', ws3='#97a792', ws4='#b7aeaa', panel='#b4aa94',
		window='#d2bfa8', text='#ebe2d6', select='#97a792')),
	('fjord', 'Fjord', dict(
		active='#5f7fa6', inactive='#aeb2c3', ws1='#63639c',
		ws2='#6f86a8', ws3='#7d6c9c', ws4='#5f8a94', panel='#aeb2c3',
		window='#aeb2c3', text='#fff7e9', select='#63639c')),
]


def rgb(h):
	h = h.lstrip('#')
	return tuple(int(h[i:i + 2], 16) for i in (0, 2, 4))


def hexc(c):
	return '#%02x%02x%02x' % tuple(max(0, min(255, int(round(v)))) for v in c)


def mix(a, b, t):
	"""a towards b by t (0 = a, 1 = b)."""
	return tuple(x + (y - x) * t for x, y in zip(a, b))


def scale(c, f):
	return tuple(v * f for v in c)


def luminance(c):
	def lin(v):
		v /= 255.0
		return v / 12.92 if v <= 0.04045 else ((v + 0.055) / 1.055) ** 2.4
	r, g, b = (lin(v) for v in c)
	return 0.2126 * r + 0.7152 * g + 0.0722 * b


def contrast(a, b):
	la, lb = luminance(a), luminance(b)
	if la < lb:
		la, lb = lb, la
	return (la + 0.05) / (lb + 0.05)


def shades(bg):
	"""The top (light) shadow, bottom (dark) shadow and text colour of a
	background.  A medium colour gets a light top shadow 56% of the way to
	white and a bottom shadow at half its value; a very light one, whose
	light shadow could not be told from it, gets a top shadow a little
	darker than itself instead."""
	c = rgb(bg)
	bright = (0.299 * c[0] + 0.587 * c[1] + 0.114 * c[2]) / 255.0
	if bright > 0.88:
		ts = scale(c, 0.90)
		bs = scale(c, 0.50)
	else:
		ts = mix(c, (255, 255, 255), 0.56)
		bs = scale(c, 0.515)
	# White text on the darker half (as the classic look has it, white on
	# a medium teal), black on the lighter -- and whichever reads better
	# where white would be too faint.
	black, white = (0, 0, 0), (255, 255, 255)
	if bright < 0.55 and contrast(c, white) >= 3.0:
		fg = white
	else:
		fg = black if contrast(c, black) >= contrast(c, white) else white
	return hexc(c), hexc(fg), hexc(ts), hexc(bs)


def palette_slots(pal):
	return {s: shades(pal[s]) for s in SLOTS}


def write_palettes(out):
	d = os.path.join(out, 'palettes')
	os.makedirs(d, exist_ok=True)
	for pid, name, pal in PALETTES:
		lines = ['# LikeOS CDE palette "%s".  GENERATED by gen.py.' % name,
			 'name=%s' % name]
		for s, (bg, fg, ts, bs) in palette_slots(pal).items():
			lines += ['%s_bg=%s' % (s, bg), '%s_fg=%s' % (s, fg),
				  '%s_ts=%s' % (s, ts), '%s_bs=%s' % (s, bs)]
		with open(os.path.join(d, pid + '.conf'), 'w') as f:
			f.write('\n'.join(lines) + '\n')
	with open(os.path.join(out, 'palettes.list'), 'w') as f:
		f.write(''.join(p[0] + '\n' for p in PALETTES))


# ---------------------------------------------------------------------------
# Image helpers.
# ---------------------------------------------------------------------------
def save_png(img, path, colours=None):
	"""Write a PNG, reduced to a palette image when that is lossless enough
	(colours = the number of palette entries to quantize to)."""
	if colours:
		img = img.convert('RGB').quantize(colors=colours,
						  method=Image.Quantize.MEDIANCUT,
						  dither=Image.Dither.NONE)
	img.save(path, optimize=True)


def surface_to_image(surf):
	"""An ARGB32 cairo surface as an RGB Pillow image."""
	buf = io.BytesIO()
	surf.write_to_png(buf)
	buf.seek(0)
	return Image.open(buf).convert('RGB')


def ramp(slot):
	"""The tone ramp of a slot: tone 0..1 -> colour.  0 is the shadow side
	of the bottom shadow, 0.25 the bottom shadow, 0.5 the colour itself,
	0.75 the top shadow and 1 a highlight past it."""
	bg, _fg, ts, bs = (rgb(x) for x in slot)
	stops = [(0.0, mix(bs, (0, 0, 0), 0.35)), (0.25, bs), (0.5, bg),
		 (0.75, ts), (1.0, mix(ts, (255, 255, 255), 0.45))]

	def at(t):
		t = max(0.0, min(1.0, t))
		for (t0, c0), (t1, c1) in zip(stops, stops[1:]):
			if t <= t1:
				return mix(c0, c1, (t - t0) / (t1 - t0))
		return stops[-1][1]
	return [tuple(int(round(v)) for v in at(i / 255.0)) for i in range(256)]


def colourise(tone_img, base, accent=None):
	"""Map a tone image (R = tone, G = accent weight) to colours: the tone
	through the base slot's ramp, blended towards the accent slot's ramp by
	the accent weight."""
	r_ramp = ramp(base)
	a_ramp = ramp(accent) if accent else None
	src = tone_img.convert('RGB')
	out = Image.new('RGB', src.size)
	pix = src.load()
	o = out.load()
	w, h = src.size
	for y in range(h):
		for x in range(w):
			t, a, _ = pix[x, y]
			c = r_ramp[t]
			if a_ramp and a:
				c = tuple(int(round(p + (q - p) * a / 255.0))
					  for p, q in zip(c, a_ramp[t]))
			o[x, y] = c
	return out


def tone(cr, t, a=0.0):
	"""Set a tone (and accent weight) as the cairo source colour."""
	cr.set_source_rgb(t, a, 0)


# ---------------------------------------------------------------------------
# The sky: the default backdrop.  A vertical gradient of four colours -- the
# bottom shadow of ws1, a shade between it and ws1, ws1 itself and its top
# shadow -- dark at the top, bright at a horizon a little above the middle,
# dark again at the foot, with the steps between colours dithered in a 4x4
# ordered pattern.
# ---------------------------------------------------------------------------
SKY_W, SKY_H = 1920, 1200
# (position from the top 0..1, colour level 0..3)
SKY_PROFILE = [(0.0, 0.0), (0.11, 1.0), (0.26, 2.0), (0.44, 3.0),
	       (0.50, 3.0), (0.63, 2.0), (0.78, 1.0), (0.93, 0.0),
	       (1.0, 0.15)]
BAYER = [[0, 8, 2, 10], [12, 4, 14, 6], [3, 11, 1, 9], [15, 7, 13, 5]]


def sky_level(t):
	for (t0, v0), (t1, v1) in zip(SKY_PROFILE, SKY_PROFILE[1:]):
		if t <= t1:
			return v0 + (v1 - v0) * (t - t0) / (t1 - t0)
	return SKY_PROFILE[-1][1]


def sky_colours(slot):
	bg, _fg, ts, bs = (rgb(x) for x in slot)
	return [bs, scale(bg, 0.85), bg, ts]


def draw_sky(slot, w=SKY_W, h=SKY_H):
	cols = sky_colours(slot)
	img = Image.new('P', (w, h))
	flat = []
	for c in cols:
		flat += [int(round(v)) for v in c]
	img.putpalette(flat + [0] * (768 - len(flat)))
	rows = []
	for y in range(h):
		v = sky_level((y + 0.5) / h)
		lo = min(int(v), 2)
		frac = v - lo
		pattern = bytes(lo + 1 if frac * 16 > BAYER[y % 4][x] + 0.5 else lo
				for x in range(4))
		rows.append(pattern * (w // 4))
	img.frombytes(b''.join(rows))
	return img


# ---------------------------------------------------------------------------
# The tiles.  Each is drawn once as a tone image (red = tone, green = accent
# weight) and coloured for every palette.  All are seamless: whatever
# crosses an edge is drawn again shifted by the tile size.
# ---------------------------------------------------------------------------
def wrap(cr, w, h, paint):
	"""Paint at the nine offsets so that shapes crossing an edge reappear
	on the other side."""
	for dx in (-w, 0, w):
		for dy in (-h, 0, h):
			cr.save()
			cr.translate(dx, dy)
			paint(cr)
			cr.restore()


def tile_masonry():
	"""Bricks: two staggered courses, each brick bevelled, its face a
	little grainy and a little different from its neighbours."""
	W, H = 128, 64
	bw, bh, gap = 64, 32, 2
	surf = cairo.ImageSurface(cairo.FORMAT_RGB24, W, H)
	cr = cairo.Context(surf)
	cr.set_antialias(cairo.ANTIALIAS_NONE)
	tone(cr, 0.12)
	cr.paint()
	rnd = random.Random(7)
	bricks = []
	for row in range(2):
		off = 0 if row == 0 else -bw // 2
		for i in range(-1, 3):
			bricks.append((off + i * bw, row * bh, rnd.uniform(-0.05, 0.05)))

	def paint(cr):
		for x, y, d in bricks:
			x0, y0 = x + gap // 2, y + gap // 2
			w, h = bw - gap, bh - gap
			tone(cr, 0.5 + d)
			cr.rectangle(x0, y0, w, h)
			cr.fill()
			# Top and left edges light, bottom and right dark, two
			# pixels each, mitred at the corners.
			for (pts, t) in (
				([(x0, y0), (x0 + w, y0), (x0 + w - 2, y0 + 2),
				  (x0 + 2, y0 + 2), (x0 + 2, y0 + h - 2), (x0, y0 + h)],
				 0.78 + d),
				([(x0 + w, y0), (x0 + w, y0 + h), (x0, y0 + h),
				  (x0 + 2, y0 + h - 2), (x0 + w - 2, y0 + h - 2),
				  (x0 + w - 2, y0 + 2)], 0.26 + d)):
				tone(cr, t)
				cr.move_to(*pts[0])
				for p in pts[1:]:
					cr.line_to(*p)
				cr.close_path()
				cr.fill()
	wrap(cr, W, H, paint)
	img = surface_to_image(surf)
	# Grain on the faces.
	px = img.load()
	rnd = random.Random(11)
	for y in range(H):
		for x in range(W):
			t, a, b = px[x, y]
			if 100 < t < 150:
				t = max(0, min(255, t + rnd.randint(-9, 9)))
				px[x, y] = (t, a, b)
	return img


def tile_brocade():
	"""A floral damask: a mirrored flourish -- a stem with paired leaves,
	scrolls and a bud -- at the centre of the tile and, smaller, at its
	corners (a half-drop repeat), dark on the ground with a light edge."""
	W = H = 96
	surf = cairo.ImageSurface(cairo.FORMAT_RGB24, W, H)
	cr = cairo.Context(surf)
	tone(cr, 0.56)
	cr.paint()

	def half(cr):
		# One side of the flourish, x >= 0, centred on (0, 0), about
		# 52 units tall.
		cr.move_to(0, 26)
		cr.curve_to(3, 14, 2, 4, 0, -6)
		cr.curve_to(6, -2, 14, -6, 18, -16)
		cr.curve_to(10, -12, 6, -14, 3, -22)
		cr.curve_to(8, -24, 9, -28, 0, -30)
		cr.line_to(0, 26)
		cr.close_path()
		# Leaves.
		cr.move_to(1, 10)
		cr.curve_to(10, 2, 20, 6, 24, 14)
		cr.curve_to(16, 18, 8, 16, 1, 10)
		cr.close_path()
		cr.move_to(1, 20)
		cr.curve_to(8, 18, 14, 22, 16, 28)
		cr.curve_to(10, 29, 5, 26, 1, 20)
		cr.close_path()
		# A scroll.
		cr.new_sub_path()
		cr.arc(19, -4, 4, 0, 2 * math.pi)

	def motif(cr, s):
		cr.save()
		cr.scale(s, s)
		for mirror in (1, -1):
			cr.save()
			cr.scale(mirror, 1)
			half(cr)
			cr.restore()
		cr.restore()

	def paint(cr):
		for (x, y, s) in ((48, 48, 1.3), (0, 0, 0.9), (W, 0, 0.9),
				  (0, H, 0.9), (W, H, 0.9)):
			cr.save()
			cr.translate(x, y)
			# Light edge, offset up-left; then the dark body.
			cr.translate(-1, -1)
			motif(cr, s)
			tone(cr, 0.74)
			cr.fill()
			cr.translate(1, 1)
			motif(cr, s)
			tone(cr, 0.27)
			cr.fill()
			cr.restore()
	paint(cr)
	return surface_to_image(surf)


def tile_plates():
	"""Riveted steel: four plates, each with a raised bevel, a brushed face
	and a rivet in every corner."""
	W = H = 128
	surf = cairo.ImageSurface(cairo.FORMAT_RGB24, W, H)
	cr = cairo.Context(surf)
	tone(cr, 0.2)
	cr.paint()
	rnd = random.Random(3)
	for py in range(2):
		for px in range(2):
			x0, y0, w, h = px * 64 + 1, py * 64 + 1, 62, 62
			cr.set_antialias(cairo.ANTIALIAS_NONE)
			tone(cr, 0.48)
			cr.rectangle(x0, y0, w, h)
			cr.fill()
			# Brushed: faint lines along the plate, alternating
			# direction from plate to plate.
			for i in range(0, 62):
				tone(cr, 0.48 + rnd.uniform(-0.035, 0.035))
				if (px + py) % 2:
					cr.rectangle(x0, y0 + i, w, 1)
				else:
					cr.rectangle(x0 + i, y0, 1, h)
				cr.fill()
			for (pts, t) in (
				([(x0, y0), (x0 + w, y0), (x0 + w - 3, y0 + 3),
				  (x0 + 3, y0 + 3), (x0 + 3, y0 + h - 3), (x0, y0 + h)],
				 0.8),
				([(x0 + w, y0), (x0 + w, y0 + h), (x0, y0 + h),
				  (x0 + 3, y0 + h - 3), (x0 + w - 3, y0 + h - 3),
				  (x0 + w - 3, y0 + 3)], 0.22)):
				tone(cr, t)
				cr.move_to(*pts[0])
				for p in pts[1:]:
					cr.line_to(*p)
				cr.close_path()
				cr.fill()
			cr.set_antialias(cairo.ANTIALIAS_DEFAULT)
			for (rx, ry) in ((9, 9), (w - 9, 9), (9, h - 9), (w - 9, h - 9)):
				cx, cy = x0 + rx, y0 + ry
				tone(cr, 0.18)
				cr.arc(cx + 1, cy + 1, 3.6, 0, 2 * math.pi)
				cr.fill()
				tone(cr, 0.85)
				cr.arc(cx - 0.6, cy - 0.6, 3.2, 0, 2 * math.pi)
				cr.fill()
				tone(cr, 0.52)
				cr.arc(cx, cy, 2.4, 0, 2 * math.pi)
				cr.fill()
	return surface_to_image(surf)


def tile_pinstripe():
	"""Stripes: a wide light band and a narrow dark one, with a chain of
	small leaves climbing the dark band."""
	W, H = 48, 48
	surf = cairo.ImageSurface(cairo.FORMAT_RGB24, W, H)
	cr = cairo.Context(surf)
	cr.set_antialias(cairo.ANTIALIAS_NONE)
	tone(cr, 0.55)
	cr.paint()
	tone(cr, 0.34)
	cr.rectangle(30, 0, 14, H)
	cr.fill()
	tone(cr, 0.72)
	cr.rectangle(29, 0, 1, H)
	cr.fill()
	tone(cr, 0.2)
	cr.rectangle(44, 0, 1, H)
	cr.fill()
	cr.set_antialias(cairo.ANTIALIAS_DEFAULT)

	def leaf(cr, cx, cy, d):
		cr.save()
		cr.translate(cx, cy)
		cr.rotate(d * 0.7)
		cr.scale(2.4, 5.0)
		cr.arc(0, 0, 1, 0, 2 * math.pi)
		cr.restore()

	def paint(cr):
		for i, cy in enumerate((6, 18, 30, 42)):
			d = 1 if i % 2 else -1
			leaf(cr, 37 + d * 2.5, cy, d)
			tone(cr, 0.5)
			cr.fill()
		tone(cr, 0.46)
		cr.set_line_width(1)
		cr.move_to(37, -6)
		for cy in range(0, 60, 12):
			cr.curve_to(35, cy - 3, 39, cy + 3, 37, cy + 6)
		cr.stroke()
	wrap(cr, W, H, paint)
	return surface_to_image(surf)


def tile_teardrop():
	"""A paisley-like pattern: teardrops with a curled tip, an inner drop in
	the accent colour and a ring of dots, in two rows turned against each
	other."""
	W = H = 128
	surf = cairo.ImageSurface(cairo.FORMAT_RGB24, W, H)
	cr = cairo.Context(surf)
	tone(cr, 0.44)
	cr.paint()

	def drop(cr, s):
		cr.save()
		cr.scale(s, s)
		cr.move_to(0, 18)
		cr.curve_to(-16, 18, -18, -2, -6, -10)
		cr.curve_to(2, -16, 4, -24, 12, -26)
		cr.curve_to(6, -20, 10, -14, 12, -6)
		cr.curve_to(16, 8, 10, 18, 0, 18)
		cr.close_path()
		cr.restore()

	def one(cr):
		drop(cr, 1.0)
		tone(cr, 0.22)
		cr.fill()
		drop(cr, 0.86)
		tone(cr, 0.72)
		cr.fill()
		drop(cr, 0.6)
		tone(cr, 0.5, 1.0)
		cr.fill()
		drop(cr, 0.3)
		tone(cr, 0.8, 1.0)
		cr.fill()
		for k in range(9):
			a = k / 9.0 * 2 * math.pi
			tone(cr, 0.78)
			cr.arc(math.cos(a) * 21, 2 + math.sin(a) * 21, 1.5, 0,
			       2 * math.pi)
			cr.fill()

	def paint(cr):
		for (x, y, rot) in ((32, 32, 0.4), (96, 96, 0.4 + math.pi),
				    (96, 32, -0.5), (32, 96, -0.5 + math.pi)):
			cr.save()
			cr.translate(x, y)
			cr.rotate(rot)
			one(cr)
			cr.restore()
	wrap(cr, W, H, paint)
	return surface_to_image(surf)


def tile_sandstone():
	"""Sand: a seamless ridged noise, lit from the top left."""
	N = 128
	rnd = random.Random(5)
	octaves = [(8, 1.0), (16, 0.5), (32, 0.28), (64, 0.14)]
	grids = []
	for cells, amp in octaves:
		grids.append((cells, amp, [[rnd.random() for _ in range(cells)]
					   for _ in range(cells)]))

	def smooth(t):
		return t * t * (3 - 2 * t)

	def height(x, y):
		v = 0.0
		for cells, amp, g in grids:
			fx, fy = x * cells / N, y * cells / N
			ix, iy = int(fx), int(fy)
			tx, ty = smooth(fx - ix), smooth(fy - iy)
			a = g[iy % cells][ix % cells]
			b = g[iy % cells][(ix + 1) % cells]
			c = g[(iy + 1) % cells][ix % cells]
			d = g[(iy + 1) % cells][(ix + 1) % cells]
			v += amp * ((a + (b - a) * tx) * (1 - ty) +
				    (c + (d - c) * tx) * ty)
		# Ridges: fold the noise about its middle.
		return 1.0 - abs(v / 1.92 - 0.5) * 2

	hmap = [[height(x, y) for x in range(N)] for y in range(N)]
	img = Image.new('RGB', (N, N))
	px = img.load()
	for y in range(N):
		for x in range(N):
			dx = hmap[y][(x + 1) % N] - hmap[y][(x - 1) % N]
			dy = hmap[(y + 1) % N][x] - hmap[(y - 1) % N][x]
			t = 0.5 - (dx + dy) * 2.2 + (hmap[y][x] - 0.5) * 0.15
			px[x, y] = (max(0, min(255, int(t * 255))), 0, 0)
	return img


# id -> (drawing, base slot, accent slot or None).  The first is the
# default; the sky is not a tile.
BACKDROPS = [
	('sky', None, 'ws1', None),
	('masonry', tile_masonry, 'ws2', None),
	('brocade', tile_brocade, 'ws1', None),
	('plates', tile_plates, 'ws3', None),
	('pinstripe', tile_pinstripe, 'ws4', None),
	('teardrop', tile_teardrop, 'window', 'active'),
	('sandstone', tile_sandstone, 'panel', None),
]


def thumb_backdrop(img, tiled):
	"""A 96x72 preview: the sky cropped to 4:3 and scaled, a tile repeated
	at half size."""
	if not tiled:
		w, h = img.size
		cw = h * 4 // 3
		img = img.convert('RGB').crop(((w - cw) // 2, 0, (w - cw) // 2 + cw, h))
		return img.resize((96, 72), Image.LANCZOS)
	canvas = Image.new('RGB', (192, 144))
	tw, th = img.size
	for y in range(0, 144, th):
		for x in range(0, 192, tw):
			canvas.paste(img, (x, y))
	return canvas.resize((96, 72), Image.LANCZOS)


def thumb_palette(slots):
	"""A strip of bevelled swatches: active, inactive, the four workspace
	colours, panel, window, text and select."""
	cw, ch = 14, 24
	surf = cairo.ImageSurface(cairo.FORMAT_RGB24, cw * len(SLOTS), ch)
	cr = cairo.Context(surf)
	cr.set_antialias(cairo.ANTIALIAS_NONE)
	for i, s in enumerate(SLOTS):
		bg, _fg, ts, bs = (rgb(x) for x in slots[s])
		x = i * cw
		for (c, r) in ((ts, (x, 0, cw, ch)), (bs, (x + 1, 1, cw - 1, ch - 1)),
			       (bg, (x + 1, 1, cw - 2, ch - 2))):
			cr.set_source_rgb(*(v / 255.0 for v in c))
			cr.rectangle(*r)
			cr.fill()
	return surface_to_image(surf)


def main():
	ap = argparse.ArgumentParser()
	ap.add_argument('--out', default=HERE)
	args = ap.parse_args()
	out = args.out
	write_palettes(out)
	bdir = os.path.join(out, 'backdrops')
	tdir = os.path.join(out, 'thumbs')
	os.makedirs(bdir, exist_ok=True)
	os.makedirs(tdir, exist_ok=True)
	with open(os.path.join(out, 'backdrops.list'), 'w') as f:
		f.write(''.join(b[0] + '\n' for b in BACKDROPS))
	tones = {}
	for bid, draw, _b, _a in BACKDROPS:
		if draw:
			tones[bid] = draw()
	for pid, _name, pal in PALETTES:
		slots = palette_slots(pal)
		save_png(thumb_palette(slots),
			 os.path.join(tdir, 'palette-%s.png' % pid), colours=32)
		for bid, draw, base, accent in BACKDROPS:
			if draw is None:
				img = draw_sky(slots[base])
				img.save(os.path.join(bdir, '%s-%s.png' % (bid, pid)),
					 optimize=True)
				th = thumb_backdrop(img, False)
			else:
				img = colourise(tones[bid], slots[base],
						slots[accent] if accent else None)
				save_png(img, os.path.join(bdir, '%s-%s.png' % (bid, pid)),
					 colours=48)
				th = thumb_backdrop(img, True)
			save_png(th, os.path.join(tdir, 'backdrop-%s-%s.png' %
						  (bid, pid)), colours=64)
	print('wrote %d palettes, %d backdrops' % (len(PALETTES), len(BACKDROPS)))


if __name__ == '__main__':
	main()

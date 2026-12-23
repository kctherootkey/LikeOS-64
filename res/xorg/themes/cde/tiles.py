# The backdrop tiles of the LikeOS CDE theme, for gen.py.
#
# Every tile is drawn once as tones (0 = deepest shadow, 0.5 = the ground's
# own colour, 1 = brightest light) and coloured for each palette by gen.py.
# All of them are seamless: drawings are painted again across every edge, and
# the fields they are shaded from wrap round.  The look is that of the old
# workstations: a handful of tones, the steps between them dithered in a 4x4
# ordered pattern, light falling from the top left.
#
# Everything is computed from the code below; no picture or font is read.
#
# Copyright (C) 2026 The LikeOS Project

import math
import random

import cairo

TAU = 2 * math.pi


# ---------------------------------------------------------------------------
# Fields: a w x h grid of floats that wraps at its edges.
# ---------------------------------------------------------------------------
class Field:
	__slots__ = ('w', 'h', 'a')

	def __init__(self, w, h, a):
		self.w, self.h, self.a = w, h, a

	def map(self, f):
		return Field(self.w, self.h, [f(v) for v in self.a])

	def zip(self, other, f):
		return Field(self.w, self.h,
			     [f(p, q) for p, q in zip(self.a, other.a)])

	def shift(self, dx, dy):
		w, h, a = self.w, self.h, self.a
		out = []
		k = -dx % w
		for y in range(h):
			o = ((y - dy) % h) * w
			out += a[o + k:o + w] + a[o:o + k]
		return Field(w, h, out)

	def transpose(self):
		out = []
		for x in range(self.w):
			out += self.a[x::self.w]
		return Field(self.h, self.w, out)

	def _box_rows(self, r):
		w, out = self.w, []
		n = 2 * r + 1
		for y in range(self.h):
			row = self.a[y * w:y * w + w]
			ext = [row[(i - r - 1) % w] for i in range(w + n + 1)]
			t = sum(ext[1:n])
			for x in range(w):
				t += ext[x + n] - (ext[x] if x else 0)
				out.append(t / n)
		return Field(w, self.h, out)

	def blur(self, r, passes=2):
		f = self
		for _ in range(passes):
			f = f._box_rows(r)
		f = f.transpose()
		for _ in range(passes):
			f = f._box_rows(r)
		return f.transpose()

	def half(self):
		"""Scaled to half its size."""
		w, h, a = self.w, self.h, self.a
		out = []
		for y in range(0, h, 2):
			p, q = a[y * w:y * w + w], a[y * w + w:y * w + 2 * w]
			out += [(p[x] + p[x + 1] + q[x] + q[x + 1]) / 4
				for x in range(0, w, 2)]
		return Field(w // 2, h // 2, out)


def mask(w, h, paint, scale=2, antialias=True):
	"""The coverage (0..1) of what paint(cr) fills on a w x h tile, at
	scale times its size."""
	W, H = w * scale, h * scale
	surf = cairo.ImageSurface(cairo.FORMAT_A8, W, H)
	cr = cairo.Context(surf)
	cr.set_antialias(cairo.ANTIALIAS_DEFAULT if antialias
			 else cairo.ANTIALIAS_NONE)
	cr.scale(scale, scale)
	for dx in (-w, 0, w):
		for dy in (-h, 0, h):
			cr.save()
			cr.translate(dx, dy)
			paint(cr)
			cr.restore()
	surf.flush()
	stride = surf.get_stride()
	data = bytes(surf.get_data())
	out = []
	for y in range(H):
		out += [v / 255.0 for v in data[y * stride:y * stride + W]]
	return Field(W, H, out)


def distance(m):
	"""How far every point inside a mask is from its outside."""
	w, h = m.w, m.h
	diag = math.sqrt(2)
	d = [1e6 if v > 0.5 else 0.0 for v in m.a]

	def sweep(rows, cols, back):
		for y in rows:
			o, u = y * w, ((y + back) % h) * w
			for x in cols:
				v = d[o + x]
				if v > 0:
					l, r = (x - 1) % w, (x + 1) % w
					side = l if back < 0 else r
					d[o + x] = min(v, d[o + side] + 1, d[u + x] + 1,
						       d[u + l] + diag, d[u + r] + diag)
	# Twice, for the shapes that cross an edge of the tile.
	for _ in range(2):
		sweep(range(h), range(w), -1)
		sweep(range(h - 1, -1, -1), range(w - 1, -1, -1), 1)
	return Field(w, h, [max(0.0, v - 1 + c) if v > 0 else 0.0
			    for v, c in zip(d, m.a)])


def rounded(m, r):
	"""The heights of a mask's shapes with their edges rounded off at
	radius r."""
	def profile(v):
		if v >= r:
			return r
		return r * math.sqrt(1 - (1 - v / r) ** 2)
	return distance(m).map(profile)


def relief(heights, k):
	"""The light a height field catches: -1..1, 0 on the flat."""
	w, h, a = heights.w, heights.h, heights.a
	out = []
	for y in range(h):
		o, u, n = y * w, ((y - 1) % h) * w, ((y + 1) % h) * w
		for x in range(w):
			g = (a[o + (x + 1) % w] - a[o + (x - 1) % w] +
			     a[n + x] - a[u + x]) * k
			out.append(g / (1.0 + abs(g)))
	return Field(w, h, out)


def noise(w, h, cells, seed, octaves=4, gain=0.5, scale=1):
	"""Smooth value noise, 0..1; cells = the grid of the first octave."""
	rnd = random.Random(seed)
	W, H = w * scale, h * scale
	out = [0.0] * (W * H)
	amp, total = 1.0, 0.0
	nx, ny = cells
	for _ in range(octaves):
		if nx > W or ny > H:
			break
		grid = [[rnd.random() for _ in range(nx)] for _ in range(ny)]
		cols = []
		for x in range(W):
			f = x * nx / W
			i = int(f)
			t = f - i
			cols.append((i % nx, (i + 1) % nx, t * t * (3 - 2 * t)))
		for y in range(H):
			f = y * ny / H
			i = int(f)
			t = f - i
			t = t * t * (3 - 2 * t)
			row = [p + (q - p) * t for p, q in
			       zip(grid[i % ny], grid[(i + 1) % ny])]
			o = y * W
			for x, (i0, i1, u) in enumerate(cols):
				out[o + x] += amp * (row[i0] + (row[i1] - row[i0]) * u)
		total += amp
		amp *= gain
		nx *= 2
		ny *= 2
	return Field(W, H, [v / total for v in out])


def grain(w, h, seed):
	rnd = random.Random(seed)
	return Field(w, h, [rnd.random() for _ in range(w * h)])


BAYER = [[0, 8, 2, 10], [12, 4, 14, 6], [3, 11, 1, 9], [15, 7, 13, 5]]


def dither(tones, levels):
	"""Snap the tones to a few levels, the steps between them in a 4x4
	ordered pattern."""
	out = []
	for y in range(tones.h):
		row = BAYER[y & 3]
		for x in range(tones.w):
			v = tones.a[y * tones.w + x]
			if v <= levels[0]:
				out.append(levels[0])
			elif v >= levels[-1]:
				out.append(levels[-1])
			else:
				i = 0
				while v >= levels[i + 1]:
					i += 1
				f = (v - levels[i]) / (levels[i + 1] - levels[i])
				up = f * 16 > row[x & 3] + 0.5
				out.append(levels[i + 1] if up else levels[i])
	return Field(tones.w, tones.h, out)


# ---------------------------------------------------------------------------
# Drawing helpers.
# ---------------------------------------------------------------------------
def spline(points, n):
	"""A smooth curve through the points, n steps from each to the next."""
	q = [points[0]] + list(points) + [points[-1]]
	out = []
	for i in range(1, len(q) - 2):
		for k in range(n):
			t = k / n
			out.append(tuple(
				0.5 * (2 * b + (c - a) * t +
				       (2 * a - 5 * b + 4 * c - d) * t * t +
				       (3 * b - a - 3 * c + d) * t ** 3)
				for a, b, c, d in zip(*q[i - 1:i + 3])))
	out.append(points[-1])
	return out


def brush(cr, pts, width):
	"""Fill a line whose width changes along it: width(0..1)."""
	n = len(pts)
	left, right = [], []
	for i, (x, y) in enumerate(pts):
		a, b = pts[max(0, i - 1)], pts[min(n - 1, i + 1)]
		dx, dy = b[0] - a[0], b[1] - a[1]
		m = math.hypot(dx, dy) or 1
		k = width(i / (n - 1)) / 2
		left.append((x - dy / m * k, y + dx / m * k))
		right.append((x + dy / m * k, y - dx / m * k))
	polygon(cr, left + right[::-1])


def polygon(cr, pts):
	cr.move_to(*pts[0])
	for p in pts[1:]:
		cr.line_to(*p)
	cr.close_path()
	cr.fill()


def disc(cr, x, y, r):
	cr.new_sub_path()
	cr.arc(x, y, r, 0, TAU)


def rounded_rect(cr, x, y, w, h, r):
	cr.new_sub_path()
	cr.arc(x + w - r, y + r, r, -math.pi / 2, 0)
	cr.arc(x + w - r, y + h - r, r, 0, math.pi / 2)
	cr.arc(x + r, y + h - r, r, math.pi / 2, math.pi)
	cr.arc(x + r, y + r, r, math.pi, 1.5 * math.pi)
	cr.close_path()


# ---------------------------------------------------------------------------
# The logo: the LikeOS mark (an L with a ring in its angle, as on the start
# button) on a sweeping line, over the name in a roman of our own.
# ---------------------------------------------------------------------------
def draw_mark(cr, x, y, s):
	"""The mark, filling a square of side s."""
	w = s * 9 / 48			# the L's stroke
	ro, ri = w * 0.9, w * 0.25	# its outer and inner corner
	cr.new_sub_path()
	cr.arc(x + w / 2, y + w / 2, w / 2, math.pi, 0)
	cr.line_to(x + w, y + s - w - ri)
	cr.arc_negative(x + w + ri, y + s - w - ri, ri, math.pi, math.pi / 2)
	cr.arc(x + s - w / 2, y + s - w / 2, w / 2, -math.pi / 2, math.pi / 2)
	cr.arc(x + ro, y + s - ro, ro, math.pi / 2, math.pi)
	cr.close_path()
	d, t = s * 33 / 48, s / 6	# the ring's diameter and stroke
	cx, cy = x + s - d / 2, y + d / 2
	disc(cr, cx, cy, d / 2)
	cr.new_sub_path()
	cr.arc_negative(cx, cy, d / 2 - t, TAU, 0)
	cr.fill()


def draw_letter(cr, ch, x, y, h):
	"""One of the capitals L I K E O S, h tall, its top left corner at x, y.
	Returns its width."""
	st, ha, sv = h * 0.155, h * 0.065, h * 0.09  # stem, hairline, serif

	def stem(cx):
		cr.rectangle(cx, y, st, h)
		cr.fill()
		for yy, d in ((y, ha), (y + h, -ha)):
			cr.move_to(cx - sv, yy)
			cr.line_to(cx + st + sv, yy)
			cr.line_to(cx + st + sv, yy + d * 0.8)
			cr.curve_to(cx + st + sv * 0.3, yy + d, cx + st, yy + d * 1.3,
				    cx + st, yy + d * 2.4)
			cr.line_to(cx, yy + d * 2.4)
			cr.curve_to(cx, yy + d * 1.3, cx - sv * 0.3, yy + d,
				    cx - sv, yy + d * 0.8)
			cr.close_path()
			cr.fill()

	if ch == 'I':
		stem(x + sv)
		return st + 2 * sv
	if ch == 'L':
		w, b = h * 0.62, y + h
		stem(x + sv)
		cr.move_to(x + sv, b)
		cr.line_to(x + w, b)
		cr.line_to(x + w + h * 0.04, y + h * 0.74)
		cr.line_to(x + w - h * 0.02, y + h * 0.74)
		cr.curve_to(x + w - h * 0.06, y + h * 0.9, x + w - h * 0.12, b - ha,
			    x + w - h * 0.25, b - ha)
		cr.line_to(x + sv, b - ha)
		cr.close_path()
		cr.fill()
		return w + h * 0.04
	if ch == 'E':
		w = h * 0.60
		stem(x + sv)
		for ty, d in ((y, 1), (y + h, -1)):
			cr.move_to(x + sv, ty)
			cr.line_to(x + w, ty)
			cr.line_to(x + w + h * 0.02, ty + d * h * 0.24)
			cr.line_to(x + w - h * 0.035, ty + d * h * 0.24)
			cr.curve_to(x + w - h * 0.07, ty + d * h * 0.1,
				    x + w - h * 0.13, ty + d * ha,
				    x + w - h * 0.24, ty + d * ha)
			cr.line_to(x + sv, ty + d * ha)
			cr.close_path()
			cr.fill()
		cr.rectangle(x + sv, y + h * 0.47, w * 0.68, ha)
		cr.fill()
		cr.rectangle(x + sv + w * 0.68 - ha, y + h * 0.37, ha * 0.9, h * 0.265)
		cr.fill()
		return w + h * 0.02
	if ch == 'K':
		w = h * 0.78
		a = x + sv + st
		stem(x + sv)
		polygon(cr, [(a, y + h * 0.60), (x + w - h * 0.16, y + ha * 0.5),
			     (x + w - h * 0.04, y + ha * 0.5), (a, y + h * 0.70)])
		polygon(cr, [(a + h * 0.10, y + h * 0.50), (a + h * 0.24, y + h * 0.37),
			     (x + w, y + h), (x + w - h * 0.19, y + h)])
		cr.rectangle(x + w - h * 0.30, y, h * 0.33, ha * 0.85)
		cr.fill()
		cr.rectangle(x + w - h * 0.27, y + h - ha * 0.85, h * 0.36, ha * 0.85)
		cr.fill()
		return w + h * 0.08
	if ch == 'O':
		w = h * 0.94
		cr.save()
		cr.translate(x + w / 2, y + h / 2)
		cr.save()
		cr.scale(w / 2, h / 2 + h * 0.015)
		disc(cr, 0, 0, 1)
		cr.restore()
		cr.rotate(-0.12)	# the thin parts lean a little
		cr.scale(w / 2 - st, h / 2 - ha)
		cr.new_sub_path()
		cr.arc_negative(0, 0, 1, TAU, 0)
		cr.restore()
		cr.fill()
		return w
	if ch == 'S':
		w = h * 0.56
		pts = spline([(0.90, 0.22), (0.77, 0.08), (0.5, 0.025), (0.23, 0.08),
			      (0.09, 0.26), (0.22, 0.42), (0.5, 0.52), (0.80, 0.62),
			      (0.95, 0.78), (0.80, 0.93), (0.5, 0.975), (0.22, 0.93),
			      (0.07, 0.76)], 14)
		thin = ha * 0.55
		brush(cr, [(x + p * w, y + q * h) for p, q in pts],
		      lambda t: thin + (st * 1.08 - thin) *
		      math.exp(-((t - 0.5) / 0.17) ** 2))
		cr.rectangle(x + w * 0.90, y - h * 0.005, ha * 0.75, h * 0.30)
		cr.fill()
		cr.rectangle(x + w * 0.02, y + h * 0.70, ha * 0.75, h * 0.31)
		cr.fill()
		return w + h * 0.03
	raise ValueError(ch)


def draw_name(cr, x, y, h):
	"""LikeOS in capitals and small capitals, h tall.  Returns the width."""
	small, gap = 0.76, h * 0.10
	x0 = x
	for ch, k in (('L', 1), ('I', small), ('K', small), ('E', small),
		      ('O', 1), ('S', 1)):
		x += draw_letter(cr, ch, x, y + h * (1 - k), h * k) + gap
	return x - x0 - gap


def tile_logo():
	"""The logo pressed into the ground: faces in the ground's own colour,
	a light edge at the top left and a dark one at the bottom right."""
	W, H = 144, 112
	size, s = 25, 44
	probe = cairo.Context(cairo.ImageSurface(cairo.FORMAT_A8, 8, 8))
	width = draw_name(probe, 0, 0, size)

	def letters(cr):
		draw_name(cr, (W - width) / 2, 76, size)
		draw_mark(cr, W / 2 - s / 2 - 2, 12, s)

	def sweep(widest):
		# A crescent: most of a flat, tilted ellipse, swelling on the way.
		pts = []
		c, sn = math.cos(-0.10), math.sin(-0.10)
		for i in range(81):
			t = math.pi * (-0.07 + 1.29 * i / 80)
			x, y = math.cos(t) * 58, math.sin(t) * 11.5
			pts.append((W / 2 + 2 + x * c - y * sn, 50 + x * sn + y * c))
		return lambda cr: brush(cr, pts, lambda t: max(
			0.25, widest * math.sin(math.pi * t ** 0.8)))

	face, cut, line = (mask(W, H, p) for p in
			   (letters, sweep(10.5), sweep(6.2)))
	m = Field(face.w, face.h, [max(a * (1 - b), c) for a, b, c in
				   zip(face.a, cut.a, line.a)])
	below = m.shift(2, 2)
	return m.zip(below, lambda c, b: 0.5 + 0.36 * max(0.0, c - b) -
		     0.36 * max(0.0, b - c)).half()


# ---------------------------------------------------------------------------
# The patterns.
# ---------------------------------------------------------------------------
# Outlines of the armour plates, in units of 16 pixels.
PLATES = [
	[(0, 0), (4, 0), (4, 2), (0, 2)],
	[(0, 0), (2, 0), (2, 3), (0, 3)],
	[(0, 0), (3, 0), (3, 3), (0, 3)],
	[(0, 0), (3, 0), (4, 1), (4, 3), (1, 3), (0, 2)],
	[(0, 0), (4, 0), (4, 1), (2, 3), (0, 3)],
	[(0, 0), (2, 0), (2, 2), (4, 2), (4, 4), (0, 4)],
	[(0, 0), (4, 0), (4, 2), (3, 2), (3, 4), (1, 4), (1, 2), (0, 2)],
	[(1, 0), (4, 0), (3, 1), (3, 4), (0, 4), (0, 1)],
	[(0, 0), (5, 0), (5, 1), (4, 2), (1, 2), (0, 1)],
	[(0, 1), (1, 0), (3, 0), (3, 2), (2, 3), (0, 3)],
	[(0, 0), (1, 0), (1, 1), (0, 1)],
	[(0, 0), (2, 0), (2, 1), (0, 1)],
	[(0, 0), (5, 0), (5, 2), (3, 2), (1, 4), (0, 4)],
	[(2, 0), (4, 0), (4, 3), (3, 4), (0, 4), (0, 2)],
]
# Layer by layer from the bottom: how many plates, and which.
PLATE_LAYERS = [
	(14, [2, 3, 4, 5, 6, 7, 12, 13]),
	(13, [0, 1, 3, 4, 5, 7, 8, 9, 12, 13]),
	(8, [0, 1, 8, 9, 11, 10, 2]),
	(5, [10, 11, 0]),
]
# A bolt, pixel by pixel: (dx, dy, tone).
BOLT = [(-1, -1, 0.92), (0, -1, 0.80), (-1, 0, 0.80), (0, 0, 0.55),
	(1, -1, 0.45), (-1, 1, 0.45), (1, 0, 0.2), (0, 1, 0.2), (1, 1, 0.06),
	(2, 1, 0.12), (1, 2, 0.12), (2, 0, 0.25), (0, 2, 0.25)]


def tile_armor():
	"""Armour: chamfered steel plates bolted over one another, each with a
	lit and a dark edge and a shadow on what lies below."""
	N, G = 192, 16
	n = N // G
	rnd = random.Random(21)
	fine = grain(N, N, 5).a
	dents = noise(N, N, (6, 6), 9, 3).a
	buf = [0.17 + 0.06 * v for v in fine]

	def apart(a, b):
		return min(abs(a - b), N - abs(a - b))

	plates = []
	for layer, (count, pool) in enumerate(PLATE_LAYERS):
		for _ in range(count):
			shape = [(a * G, b * G) for a, b in PLATES[rnd.choice(pool)]]
			# The emptiest of a dozen places.
			best = None
			for _ in range(12):
				ox, oy = rnd.randrange(n) * G, rnd.randrange(n) * G
				room = min([apart(ox, p[1]) + apart(oy, p[2])
					    for p in plates if p[0] == layer] or [999])
				if best is None or room > best[0]:
					best = (room, ox, oy)
			if rnd.random() < 0.5:
				shape = [(4 * G - a, b) for a, b in shape]
			plates.append((layer, best[1], best[2], shape,
				       rnd.uniform(-0.09, 0.09)))

	for layer, ox, oy, shape, tint in plates:
		m = mask(N, N, lambda cr: polygon(
			cr, [(ox + a, oy + b) for a, b in shape]), 1, False)
		inside = m.a
		shadow = m.shift(3 + layer, 3 + layer).blur(1, 1).a
		up, left = m.shift(0, 1).a, m.shift(1, 0).a
		down, right = m.shift(0, -1).a, m.shift(-1, 0).a
		xs, ys = [p[0] for p in shape], [p[1] for p in shape]
		x0, w = min(xs), max(xs) - min(xs)
		y0, h = min(ys), max(ys) - min(ys)
		base = 0.40 + layer * 0.045 + tint
		for i in range(N * N):
			if not inside[i]:
				buf[i] *= 1 - 0.78 * shadow[i]
			elif not (down[i] and right[i]):
				buf[i] = 0.10
			elif not (up[i] and left[i]):
				buf[i] = 0.88
			else:
				x, y = (i % N - ox) % N, (i // N - oy) % N
				fall = ((y - y0) / h + (x - x0) / w) / 2
				buf[i] = (base + (0.5 - fall) * 0.30 +
					  (dents[i] - 0.5) * 0.5 +
					  (fine[i] - 0.5) * 0.07)
		# A bolt just inside every corner that has room for one.
		for px, py in shape:
			for sx, sy in ((5, 5), (-5, 5), (5, -5), (-5, -5)):
				bx, by = ox + px + sx, oy + py + sy
				if all(inside[((by + v) % N) * N + (bx + u) % N]
				       for u in (-4, 0, 3) for v in (-4, 0, 3)):
					for u, v, t in BOLT:
						buf[((by + v) % N) * N + (bx + u) % N] = t
					break
	return dither(Field(N, N, buf), [0.05, 0.22, 0.36, 0.5, 0.64, 0.86])


def leaflet(cr, length, w):
	"""A slim leaf from 0, 0 along x."""
	cr.move_to(0, 0)
	cr.curve_to(length * 0.25, -w, length * 0.65, -w * 0.8, length, 0)
	cr.curve_to(length * 0.65, w * 0.8, length * 0.25, w, 0, 0)
	cr.close_path()
	cr.fill()


def frond(cr, x, y, angle, length, w, bend):
	"""A feathered leaf: a bending rib with leaflets down both sides."""
	n = max(4, int(round(length / 8.6))) * 2
	pts = [(x, y)]
	for _ in range(n):
		angle += bend / n
		x += math.cos(angle) * length / n
		y += math.sin(angle) * length / n
		pts.append((x, y))
	brush(cr, pts, lambda t: 1.9 * (1 - t) + 0.8)
	for i in range(1, n + 1):
		t = i / n
		(px, py), (qx, qy) = pts[i - 1], pts[i]
		along = math.atan2(qy - py, qx - px)
		size = (w * math.sin(math.pi * (t * 0.80 + 0.16)) ** 0.8 *
			(1.25 if i % 2 else 1.0))
		for side in (-1, 1):
			cr.save()
			cr.translate(qx, qy)
			cr.rotate(along + side * (0.95 - 0.55 * t) * 1.05)
			leaflet(cr, size, 1.35)
			cr.restore()
	cr.save()
	cr.translate(x, y)
	cr.rotate(angle)
	leaflet(cr, w * 0.55, 1.5)
	cr.restore()


def bloom(cr, x, y, r, face, seed):
	"""A many-petalled flower turned towards face: rings of split petals
	from the outside in, each parted from the next by a line of ground."""
	rnd = random.Random(seed)

	def petal(length, w, e):
		cr.move_to(length * 0.12, 0)
		cr.curve_to(length * 0.4, -w * 1.1 - e, length * 0.8, -w * 1.2 - e,
			    length * 0.97 + e, -w * 0.55)
		cr.line_to(length * 0.86, -w * 0.22)
		cr.line_to(length * 1.05 + e, 0)
		cr.line_to(length * 0.86, w * 0.22)
		cr.line_to(length * 0.97 + e, w * 0.55)
		cr.curve_to(length * 0.8, w * 1.2 + e, length * 0.4, w * 1.1 + e,
			    length * 0.12, 0)
		cr.close_path()
		cr.fill()

	for ring, (size, n, w) in enumerate(((1.0, 17, 0.15), (0.80, 14, 0.15),
					     (0.60, 11, 0.14), (0.42, 8, 0.12))):
		w *= r * 1.05
		for i in range(n):
			a = (face + (i + 0.5 * (ring % 2)) / n * TAU +
			     rnd.uniform(-0.07, 0.07))
			length = (r * size * (1 + 0.20 * math.cos(a - face)) *
				  rnd.uniform(0.90, 1.06))
			cr.save()
			cr.translate(x, y)
			cr.rotate(a)
			cr.set_operator(cairo.OPERATOR_CLEAR)
			petal(length, w, 1.1)
			cr.set_operator(cairo.OPERATOR_OVER)
			petal(length, w, 0)
			cr.set_operator(cairo.OPERATOR_CLEAR)
			cr.set_line_width(0.7)
			for k in (-0.5, 0.5):
				cr.move_to(length * 0.42, k * w * 0.8)
				cr.line_to(length * 0.88, k * w * 0.75)
				cr.stroke()
			cr.restore()
	cr.set_operator(cairo.OPERATOR_CLEAR)
	disc(cr, x, y, r * 0.17)
	cr.fill()
	cr.set_operator(cairo.OPERATOR_OVER)
	for i in range(9):
		q = r * 0.13 * math.sqrt(i / 9.0)
		disc(cr, x + math.cos(i * 2.4) * q, y + math.sin(i * 2.4) * q, 0.9)
		cr.fill()


def tile_damask():
	"""A flowered damask in two tones: a branch with a full bloom, smaller
	ones and feathered leaves, and its mirror image half a tile on."""
	W, H = 208, 224

	def branch(ox, oy, mirror, seed):
		def stem(cr, w0, w1, *pts):
			brush(cr, spline(pts, 12), lambda t: w0 + (w1 - w0) * t)

		def paint(cr):
			cr.save()
			cr.translate(ox, oy)
			cr.scale(mirror * 1.12, 1.12)
			stem(cr, 3.4, 2, (6, 104), (2, 78), (-10, 52), (-8, 24), (4, 4))
			stem(cr, 2.4, 1.2, (-4, 66), (14, 50), (34, 40), (48, 22))
			stem(cr, 2.2, 1, (-9, 46), (-26, 34), (-40, 14))
			stem(cr, 2.2, 1, (3, 86), (24, 80), (44, 84))
			frond(cr, -8, 50, 2.7, 40, 17, 0.7)
			frond(cr, 2, 78, 0.15, 44, 17, -0.8)
			frond(cr, 0, 84, 2.5, 46, 18, 0.9)
			frond(cr, 18, 48, -0.2, 34, 14, 0.9)
			frond(cr, 40, 84, 0.6, 24, 12, 0.5)
			frond(cr, -9, 34, -2.6, 30, 13, 0.7)
			bloom(cr, 3, -16, 34, -1.45, seed)
			bloom(cr, 52, 12, 17, -0.9, seed + 1)
			bloom(cr, -44, 6, 15, -2.0, seed + 2)
			frond(cr, 24, -38, -0.9, 30, 13, 0.7)
			frond(cr, -20, -36, -2.3, 30, 13, -0.7)
			frond(cr, 58, 26, 0.9, 26, 12, 0.5)
			frond(cr, -46, 18, 2.2, 26, 12, -0.5)
			stem(cr, 2, 1, (6, 100), (22, 108), (42, 112))
			bloom(cr, 46, 112, 13, 0.2, seed + 5)
			cr.restore()
		return paint
	a = mask(W, H, branch(52, 58, 1, 3))
	b = mask(W, H, branch(156, 170, -1, 8))
	return a.zip(b, max).half().map(lambda v: 0.27 if v > 0.47 else 0.60)


def vine_leaf(cr):
	"""A lobed leaf from 0, 0 along x, 22 long."""
	w = 11
	cr.move_to(0, 0)
	cr.curve_to(4, -w, 8, -w * 1.1, 9, -w * 0.8)
	cr.line_to(11, -w * 0.55)
	cr.curve_to(14, -w, 17, -w * 0.8, 17, -w * 0.35)
	cr.line_to(22, 0)
	cr.line_to(17, w * 0.35)
	cr.curve_to(17, w * 0.8, 14, w, 11, w * 0.55)
	cr.line_to(9, w * 0.8)
	cr.curve_to(8, w * 1.1, 4, w, 0, 0)
	cr.close_path()
	cr.fill()


def vine_leaf_ribs(cr):
	cr.set_line_width(1.2)
	cr.move_to(1, 0)
	cr.line_to(19, 0)
	for q in (4, 8, 12):
		for y in (-7, 7):
			cr.move_to(q, 0)
			cr.line_to(q + 5, y)
	cr.stroke()


def tile_vines():
	"""Stripes: a vine with its grapes carved into a dark band, and a
	narrow band of lozenges between plain ones."""
	W, H, S = 144, 144, 2
	WW, HH = W * S, H * S
	cx = 100			# the middle of the vine's band
	h = [0.0] * (WW * HH)
	rnd = random.Random(4)

	def raise_to(paint, r, z):
		for i, v in enumerate(rounded(mask(W, H, paint, S), r * S).a):
			if v > 0:
				h[i] = max(h[i], z * S + v)

	def ball(x, y, r, z):
		x, y, r = x * S, y * S, r * S
		for py in range(int(y - r), int(y + r) + 1):
			for px in range(int(x - r), int(x + r) + 1):
				q = r * r - (px - x) ** 2 - (py - y) ** 2
				if q > 0:
					i = (py % HH) * WW + px % WW
					h[i] = max(h[i], z * S + math.sqrt(q) * 0.9)

	for oy, side in ((0, 1), (72, -1)):
		def stem(cr):
			cr.set_line_width(3.2)
			cr.move_to(cx - side * 4, oy - 2)
			cr.curve_to(cx + side * 22, oy + 18, cx + side * 20, oy + 50,
				    cx + side * 4, oy + 74)
			cr.stroke()
		raise_to(stem, 1.6, 0)
		for lx, ly, angle, size in ((-14, 10, 2.6, 1.0), (13, 12, 0.5, 0.95),
					    (-15, 28, 2.1, 0.8), (17, 62, 0.9, 0.85)):
			def leaf(what):
				def paint(cr):
					cr.save()
					cr.translate(cx + side * lx * 0.35, oy + ly)
					cr.rotate(angle if side > 0 else math.pi - angle)
					cr.scale(size, size)
					what(cr)
					cr.restore()
				return paint
			raise_to(leaf(vine_leaf), 2.2, 0.6)
			for i, v in enumerate(mask(W, H, leaf(vine_leaf_ribs), S).a):
				if v > 0.2:
					h[i] -= 1.6 * v
		for row, n in enumerate((3, 4, 5, 4, 3, 2, 1)):
			for i in range(n):
				ball(cx - side * 3 + (i - (n - 1) / 2) * 6.6 +
				     rnd.uniform(-0.5, 0.5),
				     oy + 28 + row * 5.6, 3.7, 1.0 + 0.1 * row)

	heights = Field(WW, HH, h)
	light, around = relief(heights, 0.55).a, heights.blur(4).a
	tones = Field(WW, HH, [
		0.36 + 0.34 * l + (0.05 if v > 0 else 0) - max(0, a - v) * 0.035
		for l, a, v in zip(light, around, h)]).half()

	# The flat bands and their edges.
	for y in range(H):
		for x in range(W):
			if x in (62, 137):
				t = 0.70
			elif x in (63, 136):
				t = 0.22
			elif 63 < x < 136:
				continue
			elif not 26 <= x < 42:
				t = 0.52
			else:
				t = {26: 0.64, 27: 0.27, 40: 0.27, 41: 0.64}.get(x, 0.40)
				u, v = x - 33.5, y % 8 - 3.5
				q = abs(u) + abs(v)
				if 3.2 < q < 4.6:
					t = 0.72 if u + v < 0 else 0.22
				elif q <= 3.2:
					t = 0.5
			tones.a[y * W + x] = t
	return dither(tones, [0.10, 0.24, 0.38, 0.52, 0.70])


def tile_brick():
	"""A wall of worn bricks in light mortar, no two quite the same."""
	W, H, S = 144, 96, 2
	bw, bh = 48, 24

	def bricks(cr):
		for row in range(4):
			for i in range(-1, 4):
				rounded_rect(cr, i * bw + (row % 2) * bw / 2 + 1.6,
					     row * bh + 1.6, bw - 3.2, bh - 3.2, 3.2)
		cr.fill()
	m = mask(W, H, bricks, S)
	pits = noise(W, H, (24, 16), 3, 4, 0.65, S)
	light = relief(rounded(m, 5).zip(pits, lambda a, b: a + b * (
		4.2 if a > 0 else 0.8)), 0.42).a
	rnd = random.Random(6)
	tint = {}
	out = []
	for i, l in enumerate(light):
		x, y = i % (W * S), i // (W * S)
		row = y // (bh * S)
		col = ((x - (row % 2) * bw * S // 2) // (bw * S)) % 3
		t = tint.setdefault((row, col), rnd.uniform(-0.055, 0.055))
		out.append(0.47 + t + 0.36 * l if m.a[i] > 0.5 else 0.66 + 0.15 * l)
	tones = Field(W * S, H * S, out).half()
	return dither(tones.zip(grain(W, H, 12), lambda t, g: t + (g - 0.5) * 0.10),
		      [0.10, 0.26, 0.40, 0.54, 0.70, 0.85])


def tile_canyon():
	"""Weathered rock: layered ridges running down a slope, from noise
	stretched along it, folded and pushed about by a slower noise."""
	N = 256
	wx, wy = noise(N, N, (4, 4), 31, 3).a, noise(N, N, (4, 4), 32, 3).a
	a = noise(N, N, (3, 13), 40, 5, 0.55).a
	b = noise(N, N, (4, 9), 41, 5, 0.6).a
	fine = noise(N, N, (32, 32), 42, 3).a
	out = []
	for i in range(N * N):
		x, y = i % N, i // N
		u = int(x + (wx[i] - 0.5) * 70) % N
		v = int(y + x + (wy[i] - 0.5) * 90) % N
		p, q = a[v * N + u], b[v * N + u]
		out.append(5.5 * min(1, abs(p - 0.5) * 2 / 0.16) +
			   4 * min(1, abs(q - 0.5) * 2 / 0.10) +
			   12.8 * p + 1.6 * fine[i])
	light = relief(Field(N, N, out).blur(1, 1), 0.30)
	return dither(light.map(lambda v: 0.49 + 0.42 * v),
		      [0.08, 0.26, 0.41, 0.5, 0.64, 0.80])


def tile_tracery():
	"""Carved star tracery: straps, each passing over one and under the
	next, round eight-pointed stars with a rosette in every star, cut in
	fine-grained stone."""
	T, S = 112, 2			# one cell; the tile is two by two
	W, R = T * S, T * S / 2.0
	half = 3.7 * S			# half a strap's width
	d8 = math.pi / 8
	high, low, level = 13.0, 7.0, 10.0
	z = [0.0] * (W * W)

	def strap(p0, p1, stations):
		"""A strap from p0 to p1; stations = (position 0..1, height)."""
		(x0, y0), (x1, y1) = p0, p1
		length = math.hypot(x1 - x0, y1 - y0)
		ux, uy = (x1 - x0) / length, (y1 - y0) / length
		m = int(half + 2)
		for y in range(int(min(y0, y1)) - m, int(max(y0, y1)) + m + 1):
			for x in range(int(min(x0, x1)) - m, int(max(x0, x1)) + m + 1):
				px, py = x + 0.5 - x0, y + 0.5 - y0
				s = max(0.0, min(length, px * ux + py * uy))
				e = math.hypot(px - s * ux, py - s * uy) / half
				if e >= 1:
					continue
				t = s / length
				v = stations[-1][1]
				for (a0, v0), (a1, v1) in zip(stations, stations[1:]):
					if t <= a1:
						f = (t - a0) / (a1 - a0)
						v = v0 + (v1 - v0) * f * f * (3 - 2 * f)
						break
				# Flat, with bevelled edges and a fine line cut
				# along either side.
				v += 5.0 * min(1.0, (1 - e) * 3.2)
				if 0.30 < e < 0.52:
					v -= 1.7
				i = (y % W) * W + x % W
				z[i] = max(z[i], v)

	# The star: from the middle of every side of an octagon to the third
	# next.  Each strap crosses four others on its way.
	mid = [(R + R * math.cos(k * math.pi / 4), R + R * math.sin(k * math.pi / 4))
	       for k in range(8)]
	for k in range(8):
		(ax, ay), (bx, by) = mid[k], mid[(k + 3) % 8]
		ux, uy = bx - ax, by - ay
		cross = []
		for o in range(8):
			(cx, cy), (ex, ey) = mid[o], mid[(o + 3) % 8]
			vx, vy = ex - cx, ey - cy
			det = ux * vy - uy * vx
			if o == k or abs(det) < 1e-6:
				continue
			s = ((cx - ax) * vy - (cy - ay) * vx) / det
			if 0.01 < s < 0.99:
				cross.append(s)
		strap(mid[k], mid[(k + 3) % 8],
		      [(0.0, high)] +
		      [(s, high if n % 2 else low) for n, s in enumerate(sorted(cross))] +
		      [(1.0, low)])
	# The square between four octagons: the straps turn there, to a small
	# four-pointed star.
	q = R * math.tan(d8)
	r = q / (math.cos(d8) + math.sin(d8)) * math.sin(d8) * math.sqrt(2)
	for k in range(4):
		a = math.pi / 4 + k * math.pi / 2
		p0, turn, p1 = ((W + d * math.cos(a + o), W + d * math.sin(a + o))
				for d, o in ((q, 0), (r, math.pi / 4), (q, math.pi / 2)))
		strap(p0, turn, [(0.0, low), (1.0, level)])
		strap(turn, p1, [(0.0, level), (1.0, high)])

	def petals(cr):
		for k in range(8):
			cr.save()
			cr.translate(T / 2, T / 2)
			cr.rotate(k * math.pi / 4)
			cr.translate(3.2, 0)
			cr.move_to(0, 0)
			cr.curve_to(2.85, -3, 7.1, -2.75, 9.5, 0)
			cr.curve_to(7.1, 2.75, 2.85, 3, 0, 0)
			cr.fill()
			cr.restore()

	def dot(x, y, r):
		def paint(cr):
			disc(cr, x, y, r)
			cr.fill()
		return paint
	petal = rounded(mask(T, T, petals, S), 5).a
	hub = rounded(mask(T, T, dot(T / 2, T / 2, 3.0), S), 6).a
	stud = rounded(mask(T, T, dot(0, 0, 3.4), S), 6).a
	cell = [max(s, p * 1.3, h * 1.2 + (2 if h else 0), d * 1.2)
		for s, p, h, d in zip(z, petal, hub, stud)]

	# Two by two, so that the stone's grain does not repeat in every cell.
	N = 2 * T
	V = N * S
	stone = noise(N, N, (28, 28), 8, 4, 0.7, S).a
	heights, own = [], []
	for i, g in enumerate(stone):
		c = (i // V % W) * W + i % V % W
		heights.append(cell[c] + (g - 0.5) * 2.6)
		own.append((g - 0.5) * 0.10 + (0.05 if z[c] > 0 else
					       -0.02 if cell[c] > 0 else -0.12))
	f = Field(V, V, heights)
	light, around = relief(f, 0.34).a, f.blur(5).a
	tones = Field(V, V, [
		0.50 + 0.33 * l + o - max(-0.05, min(0.22, (a - h) * 0.022))
		for l, o, a, h in zip(light, own, around, heights)]).half()
	return dither(tones.zip(grain(N, N, 3), lambda t, g: t + (g - 0.5) * 0.05),
		      [0.10, 0.26, 0.40, 0.54, 0.72])


def tile_lattice():
	"""A trellis of stitched ribbons on a fine check, a studded diamond at
	every crossing and a quatrefoil in every field."""
	N = 96
	H, Q = N // 2, N // 4
	studs = [(x, y) for x in range(0, N, Q) for y in range(0, N, Q)
		 if (x + y) % H == 0 and x % H == y % H]
	flowers = [(x, y) for x in range(0, N, Q) for y in range(0, N, Q)
		   if (x + y) % H == Q]

	def off(p, c):
		return (p - c + H) % N - H

	out = []
	for y in range(N):
		for x in range(N):
			v = 0.50 if (x + y) & 1 else 0.42
			for q in ((x + y) % H, (x - y) % H):
				q = q if q <= Q else q - H
				if q == 0 and (x // 3) % 2 == 0:
					v = 0.66
				elif abs(q) <= 3:
					v = 0.38
				elif q == -4:
					v = 0.64
				elif q == 4:
					v = 0.20
			for cx, cy in studs:
				dx, dy = off(x, cx), off(y, cy)
				d = abs(dx) + abs(dy)
				if d > 12:
					continue
				lit = dx + dy < 0 or (dx + dy == 0 and dx < 0)
				v = 0.30
				if d == 12:
					v = 0.82 if lit else 0.08
				elif d == 11:
					v = 0.50
				elif d == 7:
					v = 0.16 if lit else 0.66
				elif d < 7:
					v = 0.52
				if (dx, dy) in ((-3, -1), (-1, -3), (2, 0), (0, 2),
						(-4, 0), (0, -4)):
					v = 0.80
				elif (abs(dx), abs(dy)) in ((3, 0), (0, 3)):
					v = 0.16
				elif d == 0:
					v = 0.86
			for cx, cy in flowers:
				dx, dy = off(x, cx), off(y, cy)
				m = min(math.hypot(abs(dx) - 4, dy),
					math.hypot(dx, abs(dy) - 4))
				if dx == 0 and dy == 0:
					v = 0.16
				elif m < 2.3:
					v = 0.56
				elif m < 3.3:
					v = 0.80 if dx + dy < 0 else 0.16
			out.append(v)
	return Field(N, N, out)


# id -> (drawing, the palette slot that colours it), in display order.
TILES = [
	('logo', tile_logo, 'ws1'),
	('armor', tile_armor, 'ws3'),
	('damask', tile_damask, 'ws1'),
	('vines', tile_vines, 'ws4'),
	('brick', tile_brick, 'ws2'),
	('canyon', tile_canyon, 'panel'),
	('tracery', tile_tracery, 'ws1'),
	('lattice', tile_lattice, 'inactive'),
]

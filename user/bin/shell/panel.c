// LikeOS -- shared drawing for the desktop panel and its widgets.
//
// See panel.h for what this is and why it exists: the clock and the load
// monitor are drawn by these functions whether they are running as their own
// programs or as areas inside the taskbar, so the two cannot drift apart.
//
// Copyright (C) 2026 The LikeOS Project

#include "panel.h"

#include <math.h>
#include <stdio.h>
#include <string.h>
#include <sys/sysinfo.h>
#include <unistd.h>
#include <stdlib.h>
#include <time.h>

/* ------------------------------------------------------------------------ */
/* The style                                                                 */
/* ------------------------------------------------------------------------ */

const struct panel_style panel_style_classic = {
	.motif = 0,
	.bg = PANEL_BG,
	.raised = PANEL_RAISED,
	.border = PANEL_BORDER,
	.text = PANEL_TEXT,
	.text_dim = PANEL_TEXT_DIM,
	.text_disabled = PANEL_TEXT_DISABLED,
	.accent = PANEL_ACCENT,
	.accent_fill = PANEL_ACCENT_FILL,
	.on_accent = 0xffffff,
	.error = 0xf2857a,
	.light = PANEL_BORDER,
	.dark = PANEL_BORDER,
	.well = PANEL_RAISED,
	.well_text = PANEL_TEXT,
	.ws_bg = { PANEL_RAISED, PANEL_RAISED, PANEL_RAISED, PANEL_RAISED },
	.ws_fg = { PANEL_TEXT, PANEL_TEXT, PANEL_TEXT, PANEL_TEXT },
	.ws_light = { PANEL_BORDER, PANEL_BORDER, PANEL_BORDER, PANEL_BORDER },
	.ws_dark = { PANEL_BORDER, PANEL_BORDER, PANEL_BORDER, PANEL_BORDER },
	.family = "Selawik",
	.bold = "Semibold",
	.font_grow = 0,
};

const struct panel_style *panel_st = &panel_style_classic;

/* Font names mapped to the style in use, kept for as long as the style:
 * callers hold on to the strings only while they draw. */
#define FONT_CACHE 48
static struct {
	char from[48], to[64];
} font_cache[FONT_CACHE];
static int font_cached;

void panel_style_set(const struct panel_style *s)
{
	panel_st = s ? s : &panel_style_classic;
	font_cached = 0;
}

const char *panel_font(const char *classic)
{
	const struct panel_style *st = panel_st;
	const char *rest, *size;
	char weight[32] = "";
	double pt;
	int i;

	if (st == &panel_style_classic || !st->motif || !classic ||
	    strncmp(classic, "Selawik ", 8) != 0 ||
	    strlen(classic) >= sizeof(font_cache[0].from))
		return classic;
	for (i = 0; i < font_cached; i++)
		if (strcmp(font_cache[i].from, classic) == 0)
			return font_cache[i].to;

	/* "Selawik [Weight] Size" */
	rest = classic + 8;
	size = strrchr(rest, ' ');
	if (size) {
		size_t n = (size_t)(size - rest);

		if (n >= sizeof(weight))
			n = sizeof(weight) - 1;
		memcpy(weight, rest, n);
		weight[n] = '\0';
		size++;
	} else {
		size = rest;
	}
	pt = atof(size);
	if (pt <= 0)
		pt = 9;
	pt += st->font_grow;

	i = font_cached < FONT_CACHE ? font_cached++ : FONT_CACHE - 1;
	snprintf(font_cache[i].from, sizeof(font_cache[i].from), "%s",
		 classic);
	snprintf(font_cache[i].to, sizeof(font_cache[i].to), "%s%s%s %g",
		 st->family, weight[0] ? " " : "",
		 weight[0] ? st->bold : "", pt);
	return font_cache[i].to;
}

void panel_bevel(cairo_t *cr, double x, double y, double w, double h, int t,
		 unsigned int light, unsigned int dark, gboolean sunken)
{
	unsigned int tl = sunken ? dark : light, br = sunken ? light : dark;

	if (t <= 0 || w <= 0 || h <= 0)
		return;
	cairo_save(cr);
	/* Top and left: a band of t pixels, mitred at the corners. */
	cairo_move_to(cr, x, y);
	cairo_line_to(cr, x + w, y);
	cairo_line_to(cr, x + w - t, y + t);
	cairo_line_to(cr, x + t, y + t);
	cairo_line_to(cr, x + t, y + h - t);
	cairo_line_to(cr, x, y + h);
	cairo_close_path(cr);
	panel_color(cr, tl);
	cairo_fill(cr);
	/* Bottom and right. */
	cairo_move_to(cr, x + w, y + h);
	cairo_line_to(cr, x, y + h);
	cairo_line_to(cr, x + t, y + h - t);
	cairo_line_to(cr, x + w - t, y + h - t);
	cairo_line_to(cr, x + w - t, y + t);
	cairo_line_to(cr, x + w, y);
	cairo_close_path(cr);
	panel_color(cr, br);
	cairo_fill(cr);
	cairo_restore(cr);
}

void panel_motif_box(cairo_t *cr, double x, double y, double w, double h,
		     unsigned int fill, int t, gboolean sunken)
{
	cairo_save(cr);
	panel_color(cr, fill);
	cairo_rectangle(cr, x, y, w, h);
	cairo_fill(cr);
	cairo_restore(cr);
	panel_bevel(cr, x, y, w, h, t, panel_st->light, panel_st->dark,
		    sunken);
}

void panel_color(cairo_t *cr, unsigned int rgb)
{
	cairo_set_source_rgb(cr, ((rgb >> 16) & 0xff) / 255.0,
			     ((rgb >> 8) & 0xff) / 255.0, (rgb & 0xff) / 255.0);
}

void panel_color_a(cairo_t *cr, unsigned int rgb, double a)
{
	cairo_set_source_rgba(cr, ((rgb >> 16) & 0xff) / 255.0,
			      ((rgb >> 8) & 0xff) / 255.0, (rgb & 0xff) / 255.0,
			      a);
}

void panel_fill_face(cairo_t *cr, double x, double y, double w, double h)
{
	panel_color(cr, PS->bg);
	cairo_rectangle(cr, x, y, w, h);
	cairo_fill(cr);
}

void panel_round_rect(cairo_t *cr, double x, double y, double w, double h,
		      double r)
{
	if (r < 0)
		r = 0; /* a square style's radius less an inset */
	if (r > w / 2)
		r = w / 2;
	if (r > h / 2)
		r = h / 2;
	cairo_new_sub_path(cr);
	cairo_arc(cr, x + w - r, y + r, r, -M_PI / 2, 0);
	cairo_arc(cr, x + w - r, y + h - r, r, 0, M_PI / 2);
	cairo_arc(cr, x + r, y + h - r, r, M_PI / 2, M_PI);
	cairo_arc(cr, x + r, y + r, r, M_PI, 3 * M_PI / 2);
	cairo_close_path(cr);
}

/* The shell's hover and pressed fills: white at 7% under the pointer, 12%
 * for a lit control, and in between while held -- flat, no outline, so a
 * control is a shape of light on the panel and nothing more. */
void panel_tile(cairo_t *cr, double x, double y, double w, double h,
		enum panel_tile state)
{
	double a;

	/* Motif: a button at rest is flat on the panel; under the pointer
	 * it stands out raised, lit (an open flyout's, the focused window's)
	 * or held down it is pressed in. */
	if (PS->motif) {
		switch (state) {
		case PANEL_TILE_HOVER:
			panel_motif_box(cr, x, y, w, h, PS->bg, 1, FALSE);
			return;
		case PANEL_TILE_LIT:
			panel_motif_box(cr, x, y, w, h, PS->raised, 2, TRUE);
			return;
		case PANEL_TILE_DOWN:
			panel_motif_box(cr, x, y, w, h, PS->raised, 2, TRUE);
			return;
		default:
			return;
		}
	}
	switch (state) {
	case PANEL_TILE_HOVER:
		a = 0.07;
		break;
	case PANEL_TILE_LIT:
		a = 0.12;
		break;
	case PANEL_TILE_DOWN:
		a = 0.10;
		break;
	default:
		return;
	}
	cairo_save(cr);
	panel_round_rect(cr, x, y, w, h, PANEL_TILE_RADIUS);
	cairo_set_source_rgba(cr, 1, 1, 1, a);
	cairo_fill(cr);
	cairo_restore(cr);
}

void panel_dots(cairo_t *cr, double cx, double cy, int count,
		gboolean active)
{
	const double d = 4, gap = 3;

	if (count <= 0)
		return;
	if (count > 3)
		count = 3;

	double x0 = cx - (count * d + (count - 1) * gap) / 2 + d / 2;

	cairo_save(cr);
	panel_color(cr, active ? PS->accent : PS->text_dim);
	for (int i = 0; i < count; i++) {
		cairo_new_sub_path(cr);
		/* Motif: small squares rather than dots. */
		if (PS->motif)
			cairo_rectangle(cr, x0 + i * (d + gap) - d / 2,
					cy - d / 2, d, d);
		else
			cairo_arc(cr, x0 + i * (d + gap), cy, d / 2, 0,
				  2 * M_PI);
	}
	cairo_fill(cr);
	cairo_restore(cr);
}

void panel_orb(cairo_t *cr, double cx, double cy, double r, double glow,
	       gboolean pressed)
{
	cairo_pattern_t *p;
	double k = pressed ? 0.7 : 1.0 + 0.18 * glow;

	cairo_save(cr);

	/* The halo, just outside the rim. */
	if (glow > 0) {
		p = cairo_pattern_create_radial(cx, cy, r * 0.9, cx, cy, r + 3);
		cairo_pattern_add_color_stop_rgba(p, 0, 0.49, 0.77, 1, 0.6 * glow);
		cairo_pattern_add_color_stop_rgba(p, 1, 0.37, 0.66, 1, 0);
		cairo_new_sub_path(cr);
		cairo_arc(cr, cx, cy, r + 3, 0, 2 * M_PI);
		cairo_set_source(cr, p);
		cairo_fill(cr);
		cairo_pattern_destroy(p);
	}

	/* The rim, and the glass inside it: light pooled at the bottom,
	 * deep blue at the edge. */
	cairo_new_sub_path(cr);
	cairo_arc(cr, cx, cy, r, 0, 2 * M_PI);
	cairo_set_source_rgb(cr, 0.03, 0.09, 0.22);
	cairo_fill(cr);
	p = cairo_pattern_create_radial(cx, cy + r * 0.9, 0, cx, cy + r * 0.6,
					r * 1.3);
	cairo_pattern_add_color_stop_rgb(p, 0, MIN(1, 0.5 * k), MIN(1, 0.88 * k),
					 1);
	cairo_pattern_add_color_stop_rgb(p, 0.32, 0.23 * k, 0.53 * k,
					 MIN(1, 0.94 * k));
	cairo_pattern_add_color_stop_rgb(p, 0.66, 0.14 * k, 0.31 * k, 0.78 * k);
	cairo_pattern_add_color_stop_rgb(p, 1, 0.05 * k, 0.13 * k, 0.42 * k);
	cairo_new_sub_path(cr);
	cairo_arc(cr, cx, cy, r - 1, 0, 2 * M_PI);
	cairo_set_source(cr, p);
	cairo_fill_preserve(cr);
	cairo_pattern_destroy(p);
	cairo_clip(cr);

	/* Pressed in: a shadow along the top inside the rim. */
	if (pressed) {
		p = cairo_pattern_create_linear(0, cy - r, 0, cy);
		cairo_pattern_add_color_stop_rgba(p, 0, 0.01, 0.03, 0.14, 0.55);
		cairo_pattern_add_color_stop_rgba(p, 1, 0.01, 0.03, 0.14, 0);
		cairo_set_source(cr, p);
		cairo_paint(cr);
		cairo_pattern_destroy(p);
	}

	/* The gloss: a band of light over the top half, fading down. */
	double g = pressed ? 0.35 : 0.7 + 0.08 * glow;

	p = cairo_pattern_create_linear(0, cy - r, 0, cy);
	cairo_pattern_add_color_stop_rgba(p, 0, 1, 1, 1, g);
	cairo_pattern_add_color_stop_rgba(p, 0.6, 1, 1, 1, g * 0.35);
	cairo_pattern_add_color_stop_rgba(p, 1, 1, 1, 1, 0.05);
	cairo_save(cr);
	cairo_translate(cr, cx, cy - r * 0.42);
	cairo_scale(cr, r * 0.86, r * 0.56);
	cairo_arc(cr, 0, 0, 1, 0, 2 * M_PI);
	cairo_restore(cr);
	cairo_set_source(cr, p);
	cairo_fill(cr);
	cairo_pattern_destroy(p);
	cairo_restore(cr);
}

/* A ring and a short handle at forty-five degrees, on the 16-unit grid with
 * the shell's 1.5-unit stroke. */
void panel_glyph_search(cairo_t *cr, double x, double y, double s)
{
	double k = s / 16.0;

	cairo_save(cr);
	cairo_translate(cr, x, y);
	cairo_scale(cr, k, k);
	cairo_set_line_width(cr, 1.5);
	cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
	cairo_new_sub_path(cr);
	cairo_arc(cr, 7, 7, 4.75, 0, 2 * M_PI);
	cairo_move_to(cr, 10.6, 10.6);
	cairo_line_to(cr, 14, 14);
	cairo_stroke(cr);
	cairo_restore(cr);
}

int panel_text_full(cairo_t *cr, double x, double cy, double w,
		    const char *text, const char *font, const double rgba[4],
		    int align)
{
	PangoLayout *l = pango_cairo_create_layout(cr);
	PangoFontDescription *d =
		pango_font_description_from_string(panel_font(font));
	int tw, th;

	pango_layout_set_font_description(l, d);
	pango_font_description_free(d);
	pango_layout_set_text(l, text, -1);

	/* Ellipsise rather than clip: a label squeezed by its neighbours
	 * shows "Mozilla Fire..." instead of a title cut mid-glyph. */
	if (w > 0) {
		pango_layout_set_width(l, (int)w * PANGO_SCALE);
		pango_layout_set_ellipsize(l, PANGO_ELLIPSIZE_END);
	}
	pango_layout_get_pixel_size(l, &tw, &th);

	double tx = x;

	if (align == 1)
		tx = x + (w - tw) / 2;
	else if (align == 2)
		tx = x + w - tw;
	if (tx < x)
		tx = x;

	cairo_set_source_rgba(cr, rgba[0], rgba[1], rgba[2], rgba[3]);
	cairo_move_to(cr, floor(tx), floor(cy - th / 2.0));
	pango_cairo_show_layout(cr, l);
	g_object_unref(l);
	return tw;
}

int panel_text_width(cairo_t *cr, const char *text, const char *font)
{
	PangoLayout *l = pango_cairo_create_layout(cr);
	PangoFontDescription *d =
		pango_font_description_from_string(panel_font(font));
	int w, h;

	pango_layout_set_font_description(l, d);
	pango_font_description_free(d);
	pango_layout_set_text(l, text, -1);
	pango_layout_get_pixel_size(l, &w, &h);
	g_object_unref(l);
	return w;
}

static int draw_text(cairo_t *cr, double x, double cy, double w,
		     const char *text, const char *font, int align,
		     unsigned int color)
{
	double c[4] = { ((color >> 16) & 0xff) / 255.0,
			((color >> 8) & 0xff) / 255.0, (color & 0xff) / 255.0,
			1 };

	return panel_text_full(cr, x, cy, w, text, font, c, align);
}

int panel_text(cairo_t *cr, double x, double cy, double w, const char *text,
	       gboolean bold, int align)
{
	return draw_text(cr, x, cy, w, text, bold ? PANEL_FONT_BOLD : PANEL_FONT,
			 align, PS->text);
}

/* ------------------------------------------------------------------------ */
/* Load and memory                                                           */
/* ------------------------------------------------------------------------ */

/* What the processors have spent since boot, in 100ths of a second: at work,
 * and in all.  The first line of /proc/stat holds the sums; of its fields the
 * fourth is the idle time and the fifth the time idle with a disk to wait for,
 * and the two last are part of the first two already. */
gboolean panel_load_times(const char *stat, unsigned long long *busy,
			  unsigned long long *all)
{
	unsigned long long v[8] = { 0 };
	int n = sscanf(stat, "cpu %llu %llu %llu %llu %llu %llu %llu %llu",
		       &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7]);

	if (n < 4)
		return FALSE;
	*all = 0;
	for (int i = 0; i < 8; i++)
		*all += v[i];
	*busy = *all - v[3] - v[4];
	return TRUE;
}

static gboolean read_times(unsigned long long *busy, unsigned long long *all)
{
	char buf[256];
	size_t n;
	FILE *f = fopen("/proc/stat", "re");

	if (!f)
		return FALSE;
	n = fread(buf, 1, sizeof(buf) - 1, f);
	fclose(f);
	buf[n] = '\0';
	return panel_load_times(buf, busy, all);
}

void panel_load_init(struct panel_load *m)
{
	memset(m, 0, sizeof(*m));
	if (!read_times(&m->busy, &m->all))
		m->busy = m->all = 0;
}

void panel_load_add(struct panel_load *m, unsigned long long busy,
		    unsigned long long all)
{
	double frac;

	/* Nothing has passed yet: right after panel_load_init(). */
	if (all <= m->all || busy < m->busy)
		return;
	frac = (double)(busy - m->busy) / (double)(all - m->all);
	m->busy = busy;
	m->all = all;
	if (frac > 1.0)
		frac = 1.0;

	if (m->nload < PANEL_LOAD_HISTORY) {
		m->load[m->nload++] = frac;
	} else {
		memmove(&m->load[0], &m->load[1],
			sizeof(m->load[0]) * (PANEL_LOAD_HISTORY - 1));
		m->load[PANEL_LOAD_HISTORY - 1] = frac;
	}
}

/* Read one sample.
 *
 * The processor's is the share of the time since the last sample that all
 * processors together were at work.  Full height therefore means every core
 * busy, not one.  It is not the load average: that is a mean over the last
 * minute, which still shows a job minutes after it is done.
 *
 * Memory in use is total minus available rather than total minus free: free
 * counts only untouched pages, so a system with a warm page cache reports
 * itself nearly full when almost all of that is reclaimable.  `available' is
 * the kernel's own estimate of what a new allocation could get, and is the
 * number top's used figure is built from. */
void panel_load_sample(struct panel_load *m)
{
	unsigned long long busy, all;
	struct sysinfo si;

	if (read_times(&busy, &all))
		panel_load_add(m, busy, all);
	if (sysinfo(&si) != 0)
		return;

	if (si.totalram > 0) {
		unsigned long avail = si.available ? si.available : si.freeram;
		unsigned long used = si.totalram > avail ? si.totalram - avail :
							   0;

		m->mem = (double)used / (double)si.totalram;
	}
}

void panel_load_draw(cairo_t *cr, struct panel_load *m, double x, double y,
		     double w, double h)
{
	/* The picture: a raised card 32 x 24 with the load history as a
	 * curve, the newest sample at the right edge, over a fill that fades
	 * from the accent to nothing. */
	const double gw = 32, gh = 24;
	double gx = x + 8, gy = floor(y + (h - gh) / 2);
	double base = gy + gh - 4, top = gy + 4;

	cairo_save(cr);
	if (PS->motif) {
		/* A sunken trough in the well's colour. */
		panel_motif_box(cr, gx, gy, gw, gh, PS->well, 1, TRUE);
		cairo_rectangle(cr, gx + 1, gy + 1, gw - 2, gh - 2);
	} else {
		panel_round_rect(cr, gx, gy, gw, gh, 6);
		panel_color(cr, PANEL_RAISED);
		cairo_fill_preserve(cr);
	}
	cairo_clip(cr);

	if (m->nload > 0) {
		double step = (gw - 6) / (double)(PANEL_LOAD_HISTORY - 1);
		double x0 = gx + 3 + (PANEL_LOAD_HISTORY - m->nload) * step;

		/* Anything non-zero gets a pixel of height: a load of 0.01 is
		 * not nothing, and a flat line looks like a broken graph. */
		for (int i = 0; i < m->nload; i++) {
			double v = m->load[i];
			double py = base - v * (base - top);

			if (v > 0 && base - py < 1)
				py = base - 1;
			if (i == 0)
				cairo_move_to(cr, x0, py);
			else
				cairo_line_to(cr, x0 + i * step, py);
		}

		cairo_path_t *line = cairo_copy_path(cr);
		cairo_pattern_t *g = cairo_pattern_create_linear(0, top, 0, base);

		cairo_line_to(cr, x0 + (m->nload - 1) * step, gy + gh);
		cairo_line_to(cr, x0, gy + gh);
		cairo_close_path(cr);
		double ar = ((PS->accent >> 16) & 0xff) / 255.0;
		double ag = ((PS->accent >> 8) & 0xff) / 255.0;
		double ab = (PS->accent & 0xff) / 255.0;

		cairo_pattern_add_color_stop_rgba(g, 0, ar, ag, ab, 0.45);
		cairo_pattern_add_color_stop_rgba(g, 1, ar, ag, ab, 0.05);
		cairo_set_source(cr, g);
		cairo_fill(cr);
		cairo_pattern_destroy(g);

		cairo_append_path(cr, line);
		cairo_path_destroy(line);
		panel_color(cr, PS->accent);
		cairo_set_line_width(cr, 1.5);
		cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
		cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
		cairo_stroke(cr);
	}
	cairo_restore(cr);

	/* The two lines beside it: processor load over memory in use. */
	char l1[32], l2[32];
	int cpu = m->nload ? (int)(m->load[m->nload - 1] * 100.0 + 0.5) : 0;

	snprintf(l1, sizeof(l1), "CPU %d%%", cpu);
	snprintf(l2, sizeof(l2), "RAM %d%%", (int)(m->mem * 100.0 + 0.5));

	double tx = gx + gw + 9;
	double tw = x + w - tx;

	draw_text(cr, tx, y + h / 2 - 8, tw, l1, PANEL_FONT, 0, PS->text);
	draw_text(cr, tx, y + h / 2 + 8, tw, l2, PANEL_FONT, 0, PS->text_dim);
}

/* ------------------------------------------------------------------------ */
/* Clock                                                                     */
/* ------------------------------------------------------------------------ */

/* The date as the panel shows it, "Mon 2 Nov", and the time, "14:32".  The
 * time is written out as %H:%M rather than taken from the locale: it sits in
 * a slot sized for five characters. */
static void clock_strings(char *timebuf, size_t tsz, char *datebuf, size_t dsz)
{
	GDateTime *now = g_date_time_new_now_local();
	char *date;

	timebuf[0] = datebuf[0] = '\0';
	if (!now)
		return;
	snprintf(timebuf, tsz, "%02d:%02d", g_date_time_get_hour(now),
		 g_date_time_get_minute(now));
	date = g_date_time_format(now, "%a %-d %b");
	if (date)
		g_strlcpy(datebuf, date, dsz);
	g_free(date);
	g_date_time_unref(now);
}

/* The gap between the date and the time on the one-line clock. */
#define CLOCK_GAP 10

void panel_clock_draw(cairo_t *cr, double x, double y, double w, double h,
		      gboolean stacked)
{
	const double dim[4] = { ((PS->text_dim >> 16) & 0xff) / 255.0,
				((PS->text_dim >> 8) & 0xff) / 255.0,
				(PS->text_dim & 0xff) / 255.0, 1 };
	const double text[4] = { ((PS->text >> 16) & 0xff) / 255.0,
				 ((PS->text >> 8) & 0xff) / 255.0,
				 (PS->text & 0xff) / 255.0, 1 };
	char timebuf[32], datebuf[64];

	clock_strings(timebuf, sizeof(timebuf), datebuf, sizeof(datebuf));

	if (stacked) {
		panel_text_full(cr, x, y + h / 2 - 9, w, timebuf,
				"Selawik Semibold 11", text, 1);
		panel_text_full(cr, x, y + h / 2 + 10, w, datebuf, PANEL_FONT,
				dim, 1);
		return;
	}

	/* One line, right-aligned in the rectangle: the time keeps its place
	 * at the right end, and the date stands to the left of it. */
	int tw = panel_text_width(cr, "88:88", PANEL_FONT_BOLD);
	double tx = x + w - tw;

	panel_text_full(cr, tx, y + h / 2, tw, timebuf, PANEL_FONT_BOLD, text,
			2);
	panel_text_full(cr, x, y + h / 2, tx - CLOCK_GAP - x, datebuf,
			PANEL_FONT, dim, 2);
}

int panel_clock_width(cairo_t *cr)
{
	char timebuf[32], datebuf[64];

	clock_strings(timebuf, sizeof(timebuf), datebuf, sizeof(datebuf));
	/* The date as it is today, the time at its widest digits: the digits
	 * are not all the same width in a proportional face, and a clock that
	 * changed width every minute would nudge the tray about. */
	return panel_text_width(cr, datebuf, PANEL_FONT) + CLOCK_GAP +
	       panel_text_width(cr, "88:88", PANEL_FONT_BOLD);
}

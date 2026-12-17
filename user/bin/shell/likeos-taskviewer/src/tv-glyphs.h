// LikeOS Task Viewer -- the program's own line glyphs: the navigation rail
// and the command bar.
//
// Drawn as vector geometry of LikeOS's own (tv-glyphs.c) on a 16-unit box,
// strokes 1.5 units wide with round caps and joins (square ones under the
// LikeOS CDE themes), in the CSS colour of wherever the glyph sits -- so they follow hover, selection and the
// insensitive state like text does.
//
// Copyright (C) 2026 The LikeOS Project

#ifndef TV_GLYPHS_H
#define TV_GLYPHS_H

#include <gtk/gtk.h>

G_BEGIN_DECLS

typedef enum {
	TV_GLYPH_NONE = 0,
	TV_GLYPH_PROCESSES,
	TV_GLYPH_PERFORMANCE,
	TV_GLYPH_USERS,
	TV_GLYPH_DETAILS,
	TV_GLYPH_SERVICES,
	TV_GLYPH_STARTUP,
	TV_GLYPH_RUN,
	TV_GLYPH_END_TASK,
	TV_GLYPH_MORE,
	TV_GLYPH_MENU,
	TV_GLYPH_COUNT
} TvGlyph;

/* The rail glyph of a page id ("processes", ...), TV_GLYPH_NONE for an id
 * without one (the page's themed icon is shown then). */
TvGlyph tv_glyph_for_page(const char *id);

/* Paints `g' centred on (cx, cy), `size' pixels square, in the cairo
 * source colour. */
void tv_glyph_paint(cairo_t *cr, TvGlyph g, double cx, double cy, double size);

/* A glyph widget, drawn in its CSS colour. */
GtkWidget *tv_glyph_new(TvGlyph g, int size);

/* TRUE under a LikeOS CDE theme (LikeOS-CDE-<palette>): what the program
 * draws itself -- these glyphs, the graphs -- has square corners and Motif
 * bevels in the palette's colours; under any other theme it is drawn as
 * before.  A theme change redraws every window. */
gboolean tv_style_cde(void);
/* A colour of the CDE palette, "<slot>_<bg|fg|ts|bs>" or "<slot>_arm" with
 * slot window, text, select, panel or active (the theme's @cde_* colours);
 * neutral greys under another theme. */
void tv_style_cde_color(GtkWidget *w, const char *name, GdkRGBA *out);
/* A 2-pixel Motif shadow inside the rectangle in `slot''s colours: raised,
 * or `sunken'. */
void tv_style_bevel(GtkWidget *w, cairo_t *cr, double x, double y, double wd,
		    double h, const char *slot, gboolean sunken);

G_END_DECLS

#endif

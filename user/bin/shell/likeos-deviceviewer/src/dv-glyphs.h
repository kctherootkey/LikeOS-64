// LikeOS -- Device Viewer: the program's own line glyphs.
//
// One glyph per device category and two for the commands, drawn as vector
// geometry of LikeOS's own on a 16-unit box with 1.5-unit round-capped
// strokes, the family of the other shell programs' glyphs, in the CSS
// colour of wherever they sit.  A badge at the lower right marks a device
// without a driver (a filled disc in the theme's warning colour with a
// short bar across) or one that is switched off (a small ring struck
// through).
//
// Copyright (C) 2026 The LikeOS Project

#ifndef DV_GLYPHS_H
#define DV_GLYPHS_H

#include <gtk/gtk.h>

#include "dv-model.h"

G_BEGIN_DECLS

typedef enum {
	DV_GLYPH_NONE = 0,
	DV_GLYPH_COMPUTER,
	DV_GLYPH_SPEAKER,
	DV_GLYPH_BATTERY,
	DV_GLYPH_BLUETOOTH,
	DV_GLYPH_CAMERA,
	DV_GLYPH_DRIVE,
	DV_GLYPH_FIRMWARE,
	DV_GLYPH_GRAPHICS,
	DV_GLYPH_INPUT,
	DV_GLYPH_KEYBOARD,
	DV_GLYPH_MOUSE,
	DV_GLYPH_MONITOR,
	DV_GLYPH_NETWORK,
	DV_GLYPH_UNKNOWN,
	DV_GLYPH_PORT,
	DV_GLYPH_PROCESSOR,
	DV_GLYPH_SECURITY,
	DV_GLYPH_SOFTWARE,
	DV_GLYPH_SOUND,
	DV_GLYPH_STORAGE,
	DV_GLYPH_SYSTEM,
	DV_GLYPH_USB,
	DV_GLYPH_PROPERTIES,
	DV_GLYPH_SCAN,
	DV_GLYPH_COUNT
} DvGlyph;

typedef enum {
	DV_BADGE_NONE = 0,
	DV_BADGE_NO_DRIVER,
	DV_BADGE_OFF,
	DV_BADGE_PROBLEM,	/* the driver could not (fully) start it */
} DvBadge;

DvGlyph dv_glyph_for_category(DvCategory c);
DvBadge dv_badge_for_status(DvStatus s);

/* Paints `g' centred on (cx, cy), `size' pixels square, in the cairo
 * source colour; then the badge, its disc in `warn'. */
void dv_glyph_paint(cairo_t *cr, DvGlyph g, double cx, double cy,
		    double size);
void dv_badge_paint(cairo_t *cr, DvBadge b, double cx, double cy, double size,
		    const GdkRGBA *fg, const GdkRGBA *warn,
		    const GdkRGBA *bg);

/* A glyph widget in its CSS colour, with a badge. */
GtkWidget *dv_glyph_new(DvGlyph g, DvBadge b, int size);
void dv_glyph_set(GtkWidget *w, DvGlyph g, DvBadge b);

/* The cell renderer of the tree: properties "glyph" and "badge" (int). */
GtkCellRenderer *dv_cell_glyph_new(int size);

/* The theme's warning colour (the badge), with a fallback. */
void dv_warning_color(GtkStyleContext *sc, GdkRGBA *out);

/* TRUE under a LikeOS CDE theme (LikeOS-CDE-<palette>): the glyphs, the
 * badges and the tree's arrows are drawn square, Motif-style; under any
 * other theme as before.  A theme change redraws every window. */
gboolean dv_style_cde(void);

G_END_DECLS

#endif

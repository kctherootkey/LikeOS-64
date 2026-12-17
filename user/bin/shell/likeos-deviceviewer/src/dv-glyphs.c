// LikeOS -- Device Viewer: the program's own line glyphs (dv-glyphs.h).
//
// Copyright (C) 2026 The LikeOS Project

#include <math.h>

#include "dv-glyphs.h"

#define PI G_PI

/* ---- the LikeOS CDE look ---------------------------------------------------- */

static gboolean cde;

static void theme_changed(GtkSettings *s, GParamSpec *ps, gpointer data)
{
	const char *env = g_getenv("GTK_THEME");
	char *name = NULL;
	gboolean now;

	(void)ps;
	(void)data;
	g_object_get(s, "gtk-theme-name", &name, NULL);
	now = env && *env ? g_str_has_prefix(env, "LikeOS-CDE") :
			    name && g_str_has_prefix(name, "LikeOS-CDE");
	g_free(name);
	if (now != cde) {
		GList *tops = gtk_window_list_toplevels();

		cde = now;
		for (GList *l = tops; l; l = l->next)
			gtk_widget_queue_draw(l->data);
		g_list_free(tops);
	}
}

gboolean dv_style_cde(void)
{
	static gboolean hooked;

	if (!hooked) {
		GtkSettings *s = gtk_settings_get_default();

		hooked = TRUE;
		if (s) {
			g_signal_connect(s, "notify::gtk-theme-name",
					 G_CALLBACK(theme_changed), NULL);
			theme_changed(s, NULL, NULL);
		}
	}
	return cde;
}

/* ---- the glyphs ------------------------------------------------------------- */

static void line(cairo_t *cr, double x0, double y0, double x1, double y1)
{
	cairo_move_to(cr, x0, y0);
	cairo_line_to(cr, x1, y1);
	cairo_stroke(cr);
}

static void dot(cairo_t *cr, double cx, double cy, double r)
{
	cairo_new_sub_path(cr);
	cairo_arc(cr, cx, cy, r, 0, 2 * PI);
	cairo_fill(cr);
}

static void ring(cairo_t *cr, double cx, double cy, double r)
{
	cairo_new_sub_path(cr);
	cairo_arc(cr, cx, cy, r, 0, 2 * PI);
	cairo_stroke(cr);
}

static void rrect_path(cairo_t *cr, double x0, double y0, double x1, double y1,
		       double r)
{
	/* Square in the CDE look. */
	if (cde) {
		cairo_rectangle(cr, x0, y0, x1 - x0, y1 - y0);
		return;
	}
	cairo_new_sub_path(cr);
	cairo_arc(cr, x1 - r, y0 + r, r, -0.5 * PI, 0);
	cairo_arc(cr, x1 - r, y1 - r, r, 0, 0.5 * PI);
	cairo_arc(cr, x0 + r, y1 - r, r, 0.5 * PI, PI);
	cairo_arc(cr, x0 + r, y0 + r, r, PI, 1.5 * PI);
	cairo_close_path(cr);
}

static void rrect(cairo_t *cr, double x0, double y0, double x1, double y1,
		  double r)
{
	rrect_path(cr, x0, y0, x1, y1, r);
	cairo_stroke(cr);
}

/* A notebook, open: the screen over the base. */
static void gl_computer(cairo_t *cr)
{
	rrect(cr, 3, 3, 13, 10.5, 1.5);
	cairo_move_to(cr, 1.5, 13.25);
	cairo_line_to(cr, 14.5, 13.25);
	cairo_stroke(cr);
}

/* A speaker cone with two waves. */
static void gl_speaker(cairo_t *cr)
{
	cairo_move_to(cr, 1.75, 6);
	cairo_line_to(cr, 4.25, 6);
	cairo_line_to(cr, 7.75, 3);
	cairo_line_to(cr, 7.75, 13);
	cairo_line_to(cr, 4.25, 10);
	cairo_line_to(cr, 1.75, 10);
	cairo_close_path(cr);
	cairo_stroke(cr);
	cairo_new_sub_path(cr);
	cairo_arc(cr, 8, 8, 3, -0.28 * PI, 0.28 * PI);
	cairo_stroke(cr);
	cairo_new_sub_path(cr);
	cairo_arc(cr, 8, 8, 5.75, -0.28 * PI, 0.28 * PI);
	cairo_stroke(cr);
}

/* A cell lying down with its terminal, two thirds charged. */
static void gl_battery(cairo_t *cr)
{
	rrect(cr, 1.75, 4.5, 12.75, 11.5, 1.5);
	line(cr, 14.5, 6.75, 14.5, 9.25);
	line(cr, 4.5, 7, 4.5, 9);
	line(cr, 7.25, 7, 7.25, 9);
}

/* A short-range radio: a dot sending to both sides. */
static void gl_bluetooth(cairo_t *cr)
{
	dot(cr, 8, 8, 1.5);
	for (int side = 0; side < 2; side++) {
		double a = side ? PI : 0;

		cairo_new_sub_path(cr);
		cairo_arc(cr, 8, 8, 3.5, a - 0.24 * PI, a + 0.24 * PI);
		cairo_stroke(cr);
		cairo_new_sub_path(cr);
		cairo_arc(cr, 8, 8, 6.25, a - 0.2 * PI, a + 0.2 * PI);
		cairo_stroke(cr);
	}
}

/* A camera body with its lens and the bump on top. */
static void gl_camera(cairo_t *cr)
{
	rrect(cr, 1.75, 4.75, 14.25, 13.25, 2);
	cairo_move_to(cr, 5.25, 4.75);
	cairo_line_to(cr, 6.25, 2.75);
	cairo_line_to(cr, 9.75, 2.75);
	cairo_line_to(cr, 10.75, 4.75);
	cairo_stroke(cr);
	ring(cr, 8, 9, 2.5);
}

/* A drive: a slab with its light. */
static void gl_drive(cairo_t *cr)
{
	rrect(cr, 1.75, 4, 14.25, 12, 2);
	line(cr, 2.5, 9.25, 13.5, 9.25);
	dot(cr, 11.25, 6.5, 0.9);
}

/* A chip with legs on two sides and a notch: the firmware's memory. */
static void gl_firmware(cairo_t *cr)
{
	rrect(cr, 4, 2.5, 12, 13.5, 1);
	for (int i = 0; i < 4; i++) {
		double y = 4.75 + i * 2.25;

		line(cr, 1.75, y, 4, y);
		line(cr, 12, y, 14.25, y);
	}
	cairo_new_sub_path(cr);
	cairo_arc(cr, 8, 2.5, 1.25, 0, PI);
	cairo_stroke(cr);
}

/* An expansion card with a fan and its bracket. */
static void gl_graphics(cairo_t *cr)
{
	rrect(cr, 1.75, 3, 14.25, 11.25, 1.5);
	ring(cr, 6, 7.1, 2.25);
	line(cr, 10, 5.75, 12.25, 5.75);
	line(cr, 10, 8.5, 12.25, 8.5);
	line(cr, 4, 13.5, 11, 13.5);
}

/* A hand-held controller: a cross and two buttons. */
static void gl_input(cairo_t *cr)
{
	rrect(cr, 1.5, 4.5, 14.5, 12, 3.5);
	line(cr, 3.75, 8.25, 6.75, 8.25);
	line(cr, 5.25, 6.75, 5.25, 9.75);
	dot(cr, 10.25, 7.5, 0.9);
	dot(cr, 12, 9.25, 0.9);
}

/* A keyboard: two rows of keys over the space bar. */
static void gl_keyboard(cairo_t *cr)
{
	rrect(cr, 1.25, 3.75, 14.75, 12.25, 1.75);
	for (int i = 0; i < 5; i++) {
		dot(cr, 3.75 + i * 2.125, 6.25, 0.7);
		if (i < 4)
			dot(cr, 4.8 + i * 2.125, 8.15, 0.7);
	}
	line(cr, 5.25, 10.25, 10.75, 10.25);
}

/* A mouse seen from above, its buttons parted. */
static void gl_mouse(cairo_t *cr)
{
	rrect(cr, 4.25, 1.75, 11.75, 14.25, 3.75);
	line(cr, 8, 1.75, 8, 6);
	line(cr, 4.75, 6.25, 11.25, 6.25);
}

/* A screen on its stand. */
static void gl_monitor(cairo_t *cr)
{
	rrect(cr, 1.75, 2.25, 14.25, 11, 1.5);
	line(cr, 8, 11, 8, 13.5);
	line(cr, 5, 13.75, 11, 13.75);
}

/* A network socket seen from the front, with its contacts. */
static void gl_network(cairo_t *cr)
{
	cairo_move_to(cr, 2.25, 3.5);
	cairo_line_to(cr, 13.75, 3.5);
	cairo_line_to(cr, 13.75, 10.5);
	cairo_line_to(cr, 10.75, 10.5);
	cairo_line_to(cr, 10.75, 13);
	cairo_line_to(cr, 5.25, 13);
	cairo_line_to(cr, 5.25, 10.5);
	cairo_line_to(cr, 2.25, 10.5);
	cairo_close_path(cr);
	cairo_stroke(cr);
	for (int i = 0; i < 4; i++)
		line(cr, 5 + i * 2, 3.5, 5 + i * 2, 5.75);
}

/* A frame with a question in it. */
static void gl_unknown(cairo_t *cr)
{
	rrect(cr, 1.75, 1.75, 14.25, 14.25, 3);
	cairo_new_sub_path(cr);
	cairo_arc(cr, 8, 6.25, 2.25, 1.0 * PI, 2.35 * PI);
	cairo_line_to(cr, 8, 9.5);
	cairo_stroke(cr);
	dot(cr, 8, 11.75, 0.95);
}

/* A plug of the old kind: a trapezoid with its pins. */
static void gl_port(cairo_t *cr)
{
	cairo_move_to(cr, 1.75, 4.25);
	cairo_line_to(cr, 14.25, 4.25);
	cairo_line_to(cr, 12.25, 11.75);
	cairo_line_to(cr, 3.75, 11.75);
	cairo_close_path(cr);
	cairo_stroke(cr);
	dot(cr, 5, 6.75, 0.75);
	dot(cr, 8, 6.75, 0.75);
	dot(cr, 11, 6.75, 0.75);
	dot(cr, 6.5, 9.25, 0.75);
	dot(cr, 9.5, 9.25, 0.75);
}

/* A processor: a square with legs all round and the die in it. */
static void gl_processor(cairo_t *cr)
{
	rrect(cr, 4, 4, 12, 12, 1);
	rrect(cr, 6.5, 6.5, 9.5, 9.5, 0.5);
	for (int i = 0; i < 3; i++) {
		double p = 5.75 + i * 2.25;

		line(cr, p, 1.75, p, 4);
		line(cr, p, 12, p, 14.25);
		line(cr, 1.75, p, 4, p);
		line(cr, 12, p, 14.25, p);
	}
}

/* A shield with a keyhole. */
static void gl_security(cairo_t *cr)
{
	cairo_move_to(cr, 8, 1.75);
	cairo_line_to(cr, 13.25, 3.5);
	cairo_line_to(cr, 13.25, 7.75);
	cairo_curve_to(cr, 13.25, 11, 11, 13.25, 8, 14.25);
	cairo_curve_to(cr, 5, 13.25, 2.75, 11, 2.75, 7.75);
	cairo_line_to(cr, 2.75, 3.5);
	cairo_close_path(cr);
	cairo_stroke(cr);
	dot(cr, 8, 7, 1.2);
	line(cr, 8, 7.75, 8, 10.25);
}

/* A box seen from a corner: a thing made of program, not of metal. */
static void gl_software(cairo_t *cr)
{
	cairo_move_to(cr, 8, 1.75);
	cairo_line_to(cr, 13.5, 4.75);
	cairo_line_to(cr, 13.5, 11.25);
	cairo_line_to(cr, 8, 14.25);
	cairo_line_to(cr, 2.5, 11.25);
	cairo_line_to(cr, 2.5, 4.75);
	cairo_close_path(cr);
	cairo_stroke(cr);
	cairo_move_to(cr, 2.5, 4.75);
	cairo_line_to(cr, 8, 7.75);
	cairo_line_to(cr, 13.5, 4.75);
	cairo_stroke(cr);
	line(cr, 8, 7.75, 8, 14.25);
}

/* An expansion card with a wave on it. */
static void gl_sound(cairo_t *cr)
{
	rrect(cr, 1.75, 3, 14.25, 11.25, 1.5);
	cairo_move_to(cr, 4.25, 7.1);
	cairo_curve_to(cr, 5.4, 4.6, 6.4, 4.6, 7.5, 7.1);
	cairo_curve_to(cr, 8.6, 9.6, 9.6, 9.6, 10.75, 7.1);
	cairo_stroke(cr);
	line(cr, 4, 13.5, 11, 13.5);
}

/* Two drives stacked: what drives are attached to. */
static void gl_storage(cairo_t *cr)
{
	rrect(cr, 2, 2.25, 14, 7, 1.5);
	rrect(cr, 2, 9, 14, 13.75, 1.5);
	dot(cr, 11.5, 4.6, 0.8);
	dot(cr, 11.5, 11.4, 0.8);
}

/* A board with a chip and a trace. */
static void gl_system(cairo_t *cr)
{
	rrect(cr, 1.75, 1.75, 14.25, 14.25, 2);
	rrect(cr, 4.5, 4.5, 8.5, 8.5, 0.5);
	cairo_move_to(cr, 8.5, 6.5);
	cairo_line_to(cr, 11.5, 6.5);
	cairo_line_to(cr, 11.5, 11.5);
	cairo_stroke(cr);
	dot(cr, 6.5, 11.5, 0.9);
}

/* A plug on its cable. */
static void gl_usb(cairo_t *cr)
{
	rrect(cr, 4.5, 1.75, 11.5, 7.25, 1);
	dot(cr, 6.75, 4.5, 0.7);
	dot(cr, 9.25, 4.5, 0.7);
	cairo_move_to(cr, 5.5, 7.25);
	cairo_line_to(cr, 5.5, 10);
	cairo_line_to(cr, 10.5, 10);
	cairo_line_to(cr, 10.5, 7.25);
	cairo_stroke(cr);
	line(cr, 8, 10, 8, 14.25);
}

/* A sheet with lines of text. */
static void gl_properties(cairo_t *cr)
{
	rrect(cr, 3, 1.75, 13, 14.25, 1.5);
	line(cr, 5.5, 5.25, 10.5, 5.25);
	line(cr, 5.5, 8, 10.5, 8);
	line(cr, 5.5, 10.75, 8.5, 10.75);
}

/* A lens over a chip: looking at the hardware again. */
static void gl_scan(cairo_t *cr)
{
	ring(cr, 6.75, 6.75, 4.75);
	rrect(cr, 5, 5, 8.5, 8.5, 0.5);
	line(cr, 10.25, 10.25, 14.25, 14.25);
}

static void (*const painters[DV_GLYPH_COUNT])(cairo_t *) = {
	[DV_GLYPH_COMPUTER] = gl_computer,
	[DV_GLYPH_SPEAKER] = gl_speaker,
	[DV_GLYPH_BATTERY] = gl_battery,
	[DV_GLYPH_BLUETOOTH] = gl_bluetooth,
	[DV_GLYPH_CAMERA] = gl_camera,
	[DV_GLYPH_DRIVE] = gl_drive,
	[DV_GLYPH_FIRMWARE] = gl_firmware,
	[DV_GLYPH_GRAPHICS] = gl_graphics,
	[DV_GLYPH_INPUT] = gl_input,
	[DV_GLYPH_KEYBOARD] = gl_keyboard,
	[DV_GLYPH_MOUSE] = gl_mouse,
	[DV_GLYPH_MONITOR] = gl_monitor,
	[DV_GLYPH_NETWORK] = gl_network,
	[DV_GLYPH_UNKNOWN] = gl_unknown,
	[DV_GLYPH_PORT] = gl_port,
	[DV_GLYPH_PROCESSOR] = gl_processor,
	[DV_GLYPH_SECURITY] = gl_security,
	[DV_GLYPH_SOFTWARE] = gl_software,
	[DV_GLYPH_SOUND] = gl_sound,
	[DV_GLYPH_STORAGE] = gl_storage,
	[DV_GLYPH_SYSTEM] = gl_system,
	[DV_GLYPH_USB] = gl_usb,
	[DV_GLYPH_PROPERTIES] = gl_properties,
	[DV_GLYPH_SCAN] = gl_scan,
};

DvGlyph dv_glyph_for_category(DvCategory c)
{
	static const DvGlyph map[DV_CAT_COUNT] = {
		[DV_CAT_NONE] = DV_GLYPH_COMPUTER,
		[DV_CAT_AUDIO_IO] = DV_GLYPH_SPEAKER,
		[DV_CAT_BATTERIES] = DV_GLYPH_BATTERY,
		[DV_CAT_BLUETOOTH] = DV_GLYPH_BLUETOOTH,
		[DV_CAT_CAMERAS] = DV_GLYPH_CAMERA,
		[DV_CAT_COMPUTER] = DV_GLYPH_COMPUTER,
		[DV_CAT_DRIVES] = DV_GLYPH_DRIVE,
		[DV_CAT_FIRMWARE] = DV_GLYPH_FIRMWARE,
		[DV_CAT_GRAPHICS] = DV_GLYPH_GRAPHICS,
		[DV_CAT_INPUT] = DV_GLYPH_INPUT,
		[DV_CAT_KEYBOARDS] = DV_GLYPH_KEYBOARD,
		[DV_CAT_POINTING] = DV_GLYPH_MOUSE,
		[DV_CAT_MONITORS] = DV_GLYPH_MONITOR,
		[DV_CAT_NETWORK] = DV_GLYPH_NETWORK,
		[DV_CAT_OTHER] = DV_GLYPH_UNKNOWN,
		[DV_CAT_PORTS] = DV_GLYPH_PORT,
		[DV_CAT_PROCESSORS] = DV_GLYPH_PROCESSOR,
		[DV_CAT_SECURITY] = DV_GLYPH_SECURITY,
		[DV_CAT_SOFTWARE] = DV_GLYPH_SOFTWARE,
		[DV_CAT_SOUND] = DV_GLYPH_SOUND,
		[DV_CAT_STORAGE] = DV_GLYPH_STORAGE,
		[DV_CAT_SYSTEM] = DV_GLYPH_SYSTEM,
		[DV_CAT_USB] = DV_GLYPH_USB,
	};

	if ((int)c < 0 || c >= DV_CAT_COUNT)
		return DV_GLYPH_UNKNOWN;
	return map[c];
}

DvBadge dv_badge_for_status(DvStatus s)
{
	return s == DV_ST_NO_DRIVER			  ? DV_BADGE_NO_DRIVER :
	       s == DV_ST_FAILED || s == DV_ST_PROBLEM ? DV_BADGE_PROBLEM :
	       s == DV_ST_OFF				  ? DV_BADGE_OFF :
							    DV_BADGE_NONE;
}

void dv_glyph_paint(cairo_t *cr, DvGlyph g, double cx, double cy, double size)
{
	double s = size / 16.0;
	double px;

	if ((int)g <= 0 || g >= DV_GLYPH_COUNT || !painters[g] || size < 4)
		return;
	px = size <= 24 ? 1.5 * s : MAX(2.25, 1.5 + size / 32.0);
	cairo_save(cr);
	cairo_new_path(cr);
	cairo_translate(cr, round(cx - size / 2.0), round(cy - size / 2.0));
	cairo_scale(cr, s, s);
	cairo_set_line_width(cr, px / s);
	/* Square-cut strokes in the CDE look. */
	cairo_set_line_cap(cr, dv_style_cde() ? CAIRO_LINE_CAP_SQUARE :
						CAIRO_LINE_CAP_ROUND);
	cairo_set_line_join(cr, dv_style_cde() ? CAIRO_LINE_JOIN_MITER :
						 CAIRO_LINE_JOIN_ROUND);
	painters[g](cr);
	cairo_restore(cr);
}

void dv_badge_paint(cairo_t *cr, DvBadge b, double cx, double cy, double size,
		    const GdkRGBA *fg, const GdkRGBA *warn, const GdkRGBA *bg)
{
	double r = MAX(3.0, size * 0.25);
	double bx = cx + size / 2.0 - r + 1;
	double by = cy + size / 2.0 - r + 1;

	if (b == DV_BADGE_NONE)
		return;
	if (dv_style_cde() && b != DV_BADGE_OFF) {
		/* CDE: a square tile in the status colour with a hard outline
		 * in the text colour and a square-cut white mark. */
		double x = floor(bx - r), y = floor(by - r), d = ceil(2 * r);
		double k = r * 0.4;

		cairo_save(cr);
		cairo_new_path(cr);
		if (bg && bg->alpha > 0) {
			gdk_cairo_set_source_rgba(cr, bg);
			cairo_rectangle(cr, x - 1, y - 1, d + 2, d + 2);
			cairo_fill(cr);
		}
		gdk_cairo_set_source_rgba(cr, fg);
		cairo_rectangle(cr, x, y, d, d);
		cairo_fill(cr);
		if (b == DV_BADGE_NO_DRIVER)
			gdk_cairo_set_source_rgba(cr, warn);
		else
			cairo_set_source_rgb(cr, 0xcc / 255.0, 0x4b / 255.0,
					     0x3c / 255.0);
		cairo_rectangle(cr, x + 1, y + 1, d - 2, d - 2);
		cairo_fill(cr);
		cairo_set_source_rgb(cr, 1, 1, 1);
		cairo_set_line_width(cr, MAX(1.0, floor(r * 0.36)));
		cairo_set_line_cap(cr, CAIRO_LINE_CAP_SQUARE);
		if (b == DV_BADGE_NO_DRIVER) {
			line(cr, bx - k, by, bx + k, by);
		} else {
			line(cr, bx - k * 0.9, by - k * 0.9, bx + k * 0.9,
			     by + k * 0.9);
			line(cr, bx - k * 0.9, by + k * 0.9, bx + k * 0.9,
			     by - k * 0.9);
		}
		cairo_restore(cr);
		return;
	}
	cairo_save(cr);
	cairo_new_path(cr);
	/* A margin of the background around the badge parts it from the
	 * glyph. */
	if (bg && bg->alpha > 0) {
		gdk_cairo_set_source_rgba(cr, bg);
		dot(cr, bx, by, r + 1.25);
	}
	if (b == DV_BADGE_NO_DRIVER) {
		gdk_cairo_set_source_rgba(cr, warn);
		dot(cr, bx, by, r);
		cairo_set_source_rgb(cr, 1, 1, 1);
		cairo_set_line_width(cr, MAX(1.25, r * 0.38));
		cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
		line(cr, bx - r * 0.45, by, bx + r * 0.45, by);
	} else if (b == DV_BADGE_PROBLEM) {
		/* A coral disc with a white cross: the driver is there but
		 * the device does not (fully) work. */
		double k = r * 0.36;

		cairo_set_source_rgb(cr, 0xcc / 255.0, 0x4b / 255.0,
				     0x3c / 255.0);
		dot(cr, bx, by, r);
		cairo_set_source_rgb(cr, 1, 1, 1);
		cairo_set_line_width(cr, MAX(1.25, r * 0.34));
		cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
		line(cr, bx - k, by - k, bx + k, by + k);
		line(cr, bx - k, by + k, bx + k, by - k);
	} else {
		GdkRGBA c = *fg;

		c.alpha *= 0.8;
		gdk_cairo_set_source_rgba(cr, &c);
		cairo_set_line_width(cr, MAX(1.0, r * 0.3));
		cairo_set_line_cap(cr, dv_style_cde() ? CAIRO_LINE_CAP_SQUARE :
							CAIRO_LINE_CAP_ROUND);
		ring(cr, bx, by, r * 0.8);
		line(cr, bx - r * 0.55, by + r * 0.55, bx + r * 0.55,
		     by - r * 0.55);
	}
	cairo_restore(cr);
}

void dv_warning_color(GtkStyleContext *sc, GdkRGBA *out)
{
	if (!sc || !gtk_style_context_lookup_color(sc, "warning_color", out))
		gdk_rgba_parse(out, "#d98a17");
}

/* ---- the widget ---------------------------------------------------------- */

static gboolean glyph_draw(GtkWidget *w, cairo_t *cr, gpointer data)
{
	DvGlyph g = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(w), "dv-glyph"));
	DvBadge b = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(w), "dv-badge"));
	int size = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(w), "dv-size"));
	GtkStyleContext *sc = gtk_widget_get_style_context(w);
	double cx = gtk_widget_get_allocated_width(w) / 2.0;
	double cy = gtk_widget_get_allocated_height(w) / 2.0;
	GdkRGBA c, warn;

	gtk_style_context_get_color(sc, gtk_widget_get_state_flags(w), &c);
	dv_warning_color(sc, &warn);
	gdk_cairo_set_source_rgba(cr, &c);
	dv_glyph_paint(cr, g, cx, cy, size);
	/* A badge on its own sits in the middle, at the glyph's size. */
	if (g == DV_GLYPH_NONE)
		dv_badge_paint(cr, b, cx - size * 0.4 - 1, cy - size * 0.4 - 1,
			       size * 1.6, &c, &warn, NULL);
	else
		dv_badge_paint(cr, b, cx, cy, size, &c, &warn, NULL);
	return TRUE;
}

GtkWidget *dv_glyph_new(DvGlyph g, DvBadge b, int size)
{
	GtkWidget *w = gtk_drawing_area_new();

	g_object_set_data(G_OBJECT(w), "dv-size", GINT_TO_POINTER(size));
	dv_glyph_set(w, g, b);
	gtk_widget_set_size_request(w, size + 2, size + 2);
	gtk_widget_set_halign(w, GTK_ALIGN_CENTER);
	gtk_widget_set_valign(w, GTK_ALIGN_CENTER);
	g_signal_connect(w, "draw", G_CALLBACK(glyph_draw), NULL);
	return w;
}

void dv_glyph_set(GtkWidget *w, DvGlyph g, DvBadge b)
{
	g_object_set_data(G_OBJECT(w), "dv-glyph", GINT_TO_POINTER(g));
	g_object_set_data(G_OBJECT(w), "dv-badge", GINT_TO_POINTER(b));
	gtk_widget_queue_draw(w);
}

/* ---- the cell renderer ---------------------------------------------------- */

#define DV_TYPE_CELL_GLYPH (dv_cell_glyph_get_type())
G_DECLARE_FINAL_TYPE(DvCellGlyph, dv_cell_glyph, DV, CELL_GLYPH,
		     GtkCellRenderer)

struct _DvCellGlyph {
	GtkCellRenderer parent;
	int glyph, badge, size;
};

G_DEFINE_TYPE(DvCellGlyph, dv_cell_glyph, GTK_TYPE_CELL_RENDERER)

enum { PROP_0, PROP_GLYPH, PROP_BADGE, N_PROPS };

static void cell_set_property(GObject *o, guint id, const GValue *v,
			      GParamSpec *ps)
{
	DvCellGlyph *c = DV_CELL_GLYPH(o);

	if (id == PROP_GLYPH)
		c->glyph = g_value_get_int(v);
	else if (id == PROP_BADGE)
		c->badge = g_value_get_int(v);
	else
		G_OBJECT_WARN_INVALID_PROPERTY_ID(o, id, ps);
}

static void cell_get_property(GObject *o, guint id, GValue *v, GParamSpec *ps)
{
	DvCellGlyph *c = DV_CELL_GLYPH(o);

	if (id == PROP_GLYPH)
		g_value_set_int(v, c->glyph);
	else if (id == PROP_BADGE)
		g_value_set_int(v, c->badge);
	else
		G_OBJECT_WARN_INVALID_PROPERTY_ID(o, id, ps);
}

static void cell_preferred_width(GtkCellRenderer *cell, GtkWidget *w,
				 int *min, int *nat)
{
	int xpad, v;

	gtk_cell_renderer_get_padding(cell, &xpad, NULL);
	v = DV_CELL_GLYPH(cell)->size + 2 + 2 * xpad;
	/* Either may be NULL: GTK often asks for one of the two only. */
	if (min)
		*min = v;
	if (nat)
		*nat = v;
}

static void cell_preferred_height(GtkCellRenderer *cell, GtkWidget *w,
				  int *min, int *nat)
{
	int ypad, v;

	gtk_cell_renderer_get_padding(cell, NULL, &ypad);
	v = DV_CELL_GLYPH(cell)->size + 2 + 2 * ypad;
	/* Either may be NULL: GTK often asks for one of the two only. */
	if (min)
		*min = v;
	if (nat)
		*nat = v;
}

static void cell_render(GtkCellRenderer *cell, cairo_t *cr, GtkWidget *w,
			const GdkRectangle *bg, const GdkRectangle *area,
			GtkCellRendererState flags)
{
	DvCellGlyph *c = DV_CELL_GLYPH(cell);
	GtkStyleContext *sc = gtk_widget_get_style_context(w);
	GtkStateFlags st = gtk_widget_get_state_flags(w);
	GdkRGBA fg, warn;
	double cx = area->x + area->width / 2.0;
	double cy = area->y + area->height / 2.0;

	if (flags & GTK_CELL_RENDERER_SELECTED)
		st |= GTK_STATE_FLAG_SELECTED;
	gtk_style_context_save(sc);
	gtk_style_context_set_state(sc, st);
	gtk_style_context_get_color(sc, st, &fg);
	gtk_style_context_restore(sc);
	dv_warning_color(sc, &warn);
	gdk_cairo_set_source_rgba(cr, &fg);
	dv_glyph_paint(cr, (DvGlyph)c->glyph, cx, cy, c->size);
	dv_badge_paint(cr, (DvBadge)c->badge, cx, cy, c->size, &fg, &warn,
		       NULL);
}

static void dv_cell_glyph_class_init(DvCellGlyphClass *k)
{
	GObjectClass *oc = G_OBJECT_CLASS(k);
	GtkCellRendererClass *cc = GTK_CELL_RENDERER_CLASS(k);

	oc->set_property = cell_set_property;
	oc->get_property = cell_get_property;
	cc->get_preferred_width = cell_preferred_width;
	cc->get_preferred_height = cell_preferred_height;
	cc->render = cell_render;
	g_object_class_install_property(
		oc, PROP_GLYPH,
		g_param_spec_int("glyph", "Glyph", "The glyph", 0,
				 DV_GLYPH_COUNT - 1, 0, G_PARAM_READWRITE));
	g_object_class_install_property(
		oc, PROP_BADGE,
		g_param_spec_int("badge", "Badge", "The badge", 0, 3, 0,
				 G_PARAM_READWRITE));
}

static void dv_cell_glyph_init(DvCellGlyph *c)
{
	c->size = 16;
}

GtkCellRenderer *dv_cell_glyph_new(int size)
{
	DvCellGlyph *c = g_object_new(DV_TYPE_CELL_GLYPH, NULL);

	c->size = size;
	return GTK_CELL_RENDERER(c);
}

// LikeOS -- package programs: pictures drawn by the program itself
// (pk-art.h).
//
// Everything is drawn in a space of 200 x 160 (the marks: 48 x 48) that is
// scaled to the widget, so it is sharp at every size.
//
// Copyright (C) 2026 The LikeOS Project

#include <math.h>

#include "pk-art.h"
#include "pk-ui.h"

typedef struct {
	GdkRGBA left, right, inside_l, inside_r, flap, flap_back, tape, line;
	GdkRGBA tile[4];
	GdkRGBA ok, fail, ask, light, dark, soft;
	gboolean cde;
} Look;

static GdkRGBA rgb(guint v)
{
	GdkRGBA c = { ((v >> 16) & 255) / 255.0, ((v >> 8) & 255) / 255.0,
		      (v & 255) / 255.0, 1 };

	return c;
}

static GdkRGBA named(GtkWidget *w, const char *name, guint otherwise)
{
	GdkRGBA c;

	if (!gtk_style_context_lookup_color(gtk_widget_get_style_context(w),
					    name, &c))
		c = rgb(otherwise);
	return c;
}

static void look_get(GtkWidget *w, Look *k)
{
	k->cde = pk_ui_cde();
	if (k->cde) {
		k->left = rgb(0xc89a5c);
		k->right = rgb(0xa67a40);
		k->inside_l = rgb(0x6e4e26);
		k->inside_r = rgb(0x7f5b2e);
		k->flap = rgb(0xdfb87e);
		k->flap_back = rgb(0xb98b4e);
		k->tape = rgb(0xefd9ae);
		k->line = rgb(0x2b1d0c);
		k->tile[0] = rgb(0x3f7f8c);
		k->tile[1] = rgb(0xb24d7a);
		k->tile[2] = rgb(0x5b6fa8);
		k->tile[3] = rgb(0x6f8f4a);
		k->ok = rgb(0x3f7f4c);
		k->fail = rgb(0xa8322e);
		k->ask = named(w, "cde_select_bg", 0x4f6fa8);
		k->light = named(w, "cde_window_ts", 0xdcdee5);
		k->dark = named(w, "cde_window_bs", 0x5d6069);
		k->soft = named(w, "cde_window_bg", 0xaeb2c3);
		return;
	}
	k->left = rgb(0x3b8bea);
	k->right = rgb(0x1f66c9);
	k->inside_l = rgb(0x143f86);
	k->inside_r = rgb(0x194c9c);
	k->flap = rgb(0x74b2f8);
	k->flap_back = rgb(0x4c97ee);
	k->tape = rgb(0xbfdcff);
	k->line = rgb(0x123a7a);
	k->tile[0] = rgb(0x22b8cf);
	k->tile[1] = rgb(0xf2a33a);
	k->tile[2] = rgb(0x7a6cf0);
	k->tile[3] = rgb(0x3dbb7d);
	k->ok = rgb(0x1f9d57);
	k->fail = rgb(0xd13438);
	k->ask = rgb(0x1f66c9);
	k->light = rgb(0xffffff);
	k->dark = rgb(0x9fb2cc);
	k->soft = rgb(0xdbe6f5);
}

static void poly(cairo_t *cr, const Look *k, const GdkRGBA *fill,
		 const double *p, int n)
{
	cairo_move_to(cr, p[0], p[1]);
	for (int i = 1; i < n; i++)
		cairo_line_to(cr, p[2 * i], p[2 * i + 1]);
	cairo_close_path(cr);
	gdk_cairo_set_source_rgba(cr, fill);
	if (k->cde) {
		cairo_fill_preserve(cr);
		gdk_cairo_set_source_rgba(cr, &k->line);
		cairo_set_line_width(cr, 1.2);
		cairo_stroke(cr);
	} else {
		/* A stroke in the same colour closes the hairline between
		 * neighbours. */
		cairo_fill_preserve(cr);
		cairo_set_line_width(cr, 1);
		cairo_stroke(cr);
	}
}

static void rounded(cairo_t *cr, double x, double y, double w, double h,
		    double r)
{
	cairo_new_sub_path(cr);
	cairo_arc(cr, x + w - r, y + r, r, -G_PI / 2, 0);
	cairo_arc(cr, x + w - r, y + h - r, r, 0, G_PI / 2);
	cairo_arc(cr, x + r, y + h - r, r, G_PI / 2, G_PI);
	cairo_arc(cr, x + r, y + r, r, G_PI, 3 * G_PI / 2);
	cairo_close_path(cr);
}

/* A shadow on the ground; the CDE look has none. */
static void ground(cairo_t *cr, const Look *k, double x, double y, double w)
{
	cairo_pattern_t *p;

	if (k->cde)
		return;
	cairo_save(cr);
	cairo_translate(cr, x, y);
	cairo_scale(cr, 1, 0.22);
	p = cairo_pattern_create_radial(0, 0, 0, 0, 0, w);
	cairo_pattern_add_color_stop_rgba(p, 0, 0.05, 0.15, 0.35, 0.28);
	cairo_pattern_add_color_stop_rgba(p, 1, 0.05, 0.15, 0.35, 0);
	cairo_set_source(cr, p);
	cairo_arc(cr, 0, 0, w, 0, 2 * G_PI);
	cairo_fill(cr);
	cairo_pattern_destroy(p);
	cairo_restore(cr);
}

/* The box stands on its front corner (x, y); s: the length of an edge. */
#define DX(s) ((s) * 0.866)
#define DY(s) ((s) * 0.5)

static void box_front(cairo_t *cr, const Look *k, double x, double y,
		      double s, double h)
{
	double l[] = { x, y, x - DX(s), y - DY(s), x - DX(s), y - DY(s) - h,
		       x, y - h };
	double r[] = { x, y, x + DX(s), y - DY(s), x + DX(s), y - DY(s) - h,
		       x, y - h };

	poly(cr, k, &k->left, l, 4);
	poly(cr, k, &k->right, r, 4);
}

static void box_inside(cairo_t *cr, const Look *k, double x, double y,
		       double s, double h)
{
	double l[] = { x - DX(s), y - DY(s), x, y - s, x, y - s - h,
		       x - DX(s), y - DY(s) - h };
	double r[] = { x + DX(s), y - DY(s), x, y - s, x, y - s - h,
		       x + DX(s), y - DY(s) - h };
	double f = s * 0.34;
	double fl[] = { x - DX(s), y - DY(s) - h, x, y - s - h,
			x - f, y - s - h - f * 0.75,
			x - DX(s) - f, y - DY(s) - h - f * 0.75 };
	double fr[] = { x + DX(s), y - DY(s) - h, x, y - s - h,
			x + f, y - s - h - f * 0.75,
			x + DX(s) + f, y - DY(s) - h - f * 0.75 };

	poly(cr, k, &k->flap_back, fl, 4);
	poly(cr, k, &k->flap_back, fr, 4);
	poly(cr, k, &k->inside_l, l, 4);
	poly(cr, k, &k->inside_r, r, 4);
}

static void box_flaps(cairo_t *cr, const Look *k, double x, double y,
		      double s, double h)
{
	double f = s * 0.36;
	double l[] = { x, y - h, x - DX(s), y - DY(s) - h,
		       x - DX(s) - f, y - DY(s) - h + f * 0.35,
		       x - f, y - h + f * 0.35 };
	double r[] = { x, y - h, x + DX(s), y - DY(s) - h,
		       x + DX(s) + f, y - DY(s) - h + f * 0.35,
		       x + f, y - h + f * 0.35 };

	poly(cr, k, &k->flap, l, 4);
	poly(cr, k, &k->flap, r, 4);
}

/* Closed, with a strip of tape over the lid and down the left side. */
static void box_closed(cairo_t *cr, const Look *k, double x, double y,
		       double s, double h)
{
	double top[] = { x, y - h, x - DX(s), y - DY(s) - h, x, y - s - h,
			 x + DX(s), y - DY(s) - h };
	double a = 0.4, b = 0.6;	/* along the front left edge */
	double t[] = { x - DX(s) * a, y - h - DY(s) * a,
		       x - DX(s) * b, y - h - DY(s) * b,
		       x - DX(s) * b + DX(s), y - h - DY(s) * b - DY(s),
		       x - DX(s) * a + DX(s), y - h - DY(s) * a - DY(s) };
	double d = h * 0.3;
	double e[] = { t[0], t[1], t[2], t[3], t[2], t[3] + d, t[0], t[1] + d };

	box_front(cr, k, x, y, s, h);
	poly(cr, k, &k->flap, top, 4);
	poly(cr, k, &k->tape, t, 4);
	poly(cr, k, &k->tape, e, 4);
}

typedef enum { TILE_WEB, TILE_MAIL, TILE_TEXT, TILE_PLAY } Tile;

static void tile(cairo_t *cr, const Look *k, double x, double y, double s,
		 double turn, const GdkRGBA *c, Tile what)
{
	cairo_save(cr);
	cairo_translate(cr, x, y);
	cairo_rotate(cr, k->cde ? 0 : turn);
	cairo_scale(cr, s / 40, s / 40);
	if (k->cde) {
		GdkRGBA up = *c, down = *c;

		up.red += (1 - up.red) * 0.5;
		up.green += (1 - up.green) * 0.5;
		up.blue += (1 - up.blue) * 0.5;
		down.red *= 0.5;
		down.green *= 0.5;
		down.blue *= 0.5;
		cairo_rectangle(cr, -20, -20, 40, 40);
		gdk_cairo_set_source_rgba(cr, &down);
		cairo_fill(cr);
		cairo_move_to(cr, -20, 20);
		cairo_line_to(cr, -20, -20);
		cairo_line_to(cr, 20, -20);
		cairo_line_to(cr, 17, -17);
		cairo_line_to(cr, -17, -17);
		cairo_line_to(cr, -17, 17);
		cairo_close_path(cr);
		gdk_cairo_set_source_rgba(cr, &up);
		cairo_fill(cr);
		cairo_rectangle(cr, -17, -17, 34, 34);
		gdk_cairo_set_source_rgba(cr, c);
		cairo_fill(cr);
	} else {
		cairo_set_source_rgba(cr, 0.05, 0.15, 0.35, 0.16);
		rounded(cr, -20, -17, 40, 40, 9);
		cairo_fill(cr);
		gdk_cairo_set_source_rgba(cr, c);
		rounded(cr, -20, -20, 40, 40, 9);
		cairo_fill(cr);
	}
	cairo_set_source_rgb(cr, 1, 1, 1);
	cairo_set_line_width(cr, 2.6);
	cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
	cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
	switch (what) {
	case TILE_WEB:
		cairo_arc(cr, 0, 0, 10.5, 0, 2 * G_PI);
		cairo_stroke(cr);
		cairo_save(cr);
		cairo_scale(cr, 0.45, 1);
		cairo_arc(cr, 0, 0, 10.5, 0, 2 * G_PI);
		cairo_restore(cr);
		cairo_stroke(cr);
		cairo_move_to(cr, -10, 0);
		cairo_line_to(cr, 10, 0);
		cairo_stroke(cr);
		break;
	case TILE_MAIL:
		cairo_rectangle(cr, -11, -8, 22, 16);
		cairo_move_to(cr, -11, -7);
		cairo_line_to(cr, 0, 2);
		cairo_line_to(cr, 11, -7);
		cairo_stroke(cr);
		break;
	case TILE_TEXT:
		for (int i = 0; i < 4; i++) {
			cairo_move_to(cr, -10, -9 + 6 * i);
			cairo_line_to(cr, i == 3 ? 2 : i == 1 ? 6 : 10,
				      -9 + 6 * i);
		}
		cairo_stroke(cr);
		break;
	default:
		cairo_move_to(cr, -6, -9);
		cairo_line_to(cr, 10, 0);
		cairo_line_to(cr, -6, 9);
		cairo_close_path(cr);
		cairo_fill_preserve(cr);
		cairo_stroke(cr);
		break;
	}
	cairo_restore(cr);
}

/* The marks, in 48 x 48 around the origin: a disc with a sign on it. */
static void mark(cairo_t *cr, const Look *k, PkArt kind)
{
	const GdkRGBA *c = kind == PK_ART_OK   ? &k->ok :
			   kind == PK_ART_FAIL ? &k->fail :
						 &k->ask;

	if (k->cde) {
		/* Raised: lit from the top left. */
		cairo_set_line_width(cr, 3);
		gdk_cairo_set_source_rgba(cr, &k->dark);
		cairo_arc(cr, 0, 0, 21.5, -G_PI / 4, 3 * G_PI / 4);
		cairo_stroke(cr);
		gdk_cairo_set_source_rgba(cr, &k->light);
		cairo_arc(cr, 0, 0, 21.5, 3 * G_PI / 4, 7 * G_PI / 4);
		cairo_stroke(cr);
	}
	gdk_cairo_set_source_rgba(cr, c);
	cairo_arc(cr, 0, 0, k->cde ? 20 : 22, 0, 2 * G_PI);
	cairo_fill(cr);
	cairo_set_source_rgb(cr, 1, 1, 1);
	cairo_set_line_width(cr, 4.4);
	cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
	cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
	switch (kind) {
	case PK_ART_OK:
		cairo_move_to(cr, -9, 1);
		cairo_line_to(cr, -3, 7.5);
		cairo_line_to(cr, 9.5, -7);
		cairo_stroke(cr);
		break;
	case PK_ART_FAIL:
		cairo_move_to(cr, 0, -10.5);
		cairo_line_to(cr, 0, 2);
		cairo_stroke(cr);
		cairo_arc(cr, 0, 9.5, 2.8, 0, 2 * G_PI);
		cairo_fill(cr);
		break;
	case PK_ART_LOCK:
		rounded(cr, -9, -2, 18, 13, 2.5);
		cairo_fill(cr);
		cairo_set_line_width(cr, 3.2);
		cairo_arc(cr, 0, -4, 5.5, G_PI, 2 * G_PI);
		cairo_line_to(cr, 5.5, -1);
		cairo_move_to(cr, -5.5, -4);
		cairo_line_to(cr, -5.5, -1);
		cairo_stroke(cr);
		gdk_cairo_set_source_rgba(cr, c);
		cairo_arc(cr, 0, 3.4, 2, 0, 2 * G_PI);
		cairo_fill(cr);
		cairo_rectangle(cr, -1, 4, 2, 4);
		cairo_fill(cr);
		break;
	default:
		cairo_arc(cr, 0, -4.5, 6, G_PI, 2 * G_PI + 0.6);
		cairo_curve_to(cr, 3, 1.5, 0, 1.5, 0, 5);
		cairo_stroke(cr);
		cairo_arc(cr, 0, 11.5, 2.6, 0, 2 * G_PI);
		cairo_fill(cr);
		break;
	}
}

static void banner(cairo_t *cr, const Look *k)
{
	double x = 100, y = 150, s = 50, h = 40;

	ground(cr, k, x, y - 14, 80);
	box_inside(cr, k, x, y, s, h);
	tile(cr, k, x - 22, y - h - 38, 31, -0.16, &k->tile[0], TILE_WEB);
	tile(cr, k, x + 24, y - h - 34, 31, 0.14, &k->tile[1], TILE_MAIL);
	tile(cr, k, x + 1, y - h - 72, 31, 0.05, &k->tile[2], TILE_TEXT);
	tile(cr, k, x + 45, y - h - 78, 25, 0.22, &k->tile[3], TILE_PLAY);
	box_front(cr, k, x, y, s, h);
	box_flaps(cr, k, x, y, s, h);
}

static void uptodate(cairo_t *cr, const Look *k)
{
	ground(cr, k, 100, 128, 84);
	box_closed(cr, k, 100, 146, 62, 56);
	cairo_translate(cr, 148, 118);
	mark(cr, k, PK_ART_OK);
}

/* A plug and a socket that have come apart, over the box. */
static void offline(cairo_t *cr, const Look *k)
{
	GdkRGBA c = k->cde ? k->line : k->dark;

	ground(cr, k, 100, 132, 70);
	box_closed(cr, k, 100, 148, 50, 44);
	cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
	cairo_set_line_width(cr, 5);
	gdk_cairo_set_source_rgba(cr, &c);
	cairo_move_to(cr, 14, 40);
	cairo_curve_to(cr, 34, 40, 34, 24, 58, 24);
	cairo_stroke(cr);
	cairo_move_to(cr, 186, 8);
	cairo_curve_to(cr, 164, 8, 164, 24, 142, 24);
	cairo_stroke(cr);
	gdk_cairo_set_source_rgba(cr, k->cde ? &k->ask : &k->left);
	rounded(cr, 56, 12, 22, 24, k->cde ? 1 : 6);
	cairo_fill(cr);
	rounded(cr, 122, 12, 22, 24, k->cde ? 1 : 6);
	cairo_fill(cr);
	cairo_set_line_width(cr, 4);
	cairo_set_line_cap(cr, CAIRO_LINE_CAP_BUTT);
	cairo_move_to(cr, 78, 19);
	cairo_line_to(cr, 88, 19);
	cairo_move_to(cr, 78, 29);
	cairo_line_to(cr, 88, 29);
	cairo_stroke(cr);
	/* sparks */
	gdk_cairo_set_source_rgba(cr, &k->tile[1]);
	cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
	cairo_set_line_width(cr, 3);
	cairo_move_to(cr, 105, 6);
	cairo_line_to(cr, 105, 13);
	cairo_move_to(cr, 97, 9);
	cairo_line_to(cr, 99, 13);
	cairo_move_to(cr, 113, 9);
	cairo_line_to(cr, 111, 13);
	cairo_stroke(cr);
}

static void nothing(cairo_t *cr, const Look *k)
{
	double x = 92, y = 146, s = 54, h = 42;
	GdkRGBA glass = k->cde ? k->light : rgb(0xffffff);

	ground(cr, k, x, y - 14, 80);
	box_inside(cr, k, x, y, s, h);
	box_front(cr, k, x, y, s, h);
	box_flaps(cr, k, x, y, s, h);
	cairo_translate(cr, 128, 48);
	cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
	cairo_set_line_width(cr, 10);
	gdk_cairo_set_source_rgba(cr, k->cde ? &k->line : &k->right);
	cairo_move_to(cr, 20, 20);
	cairo_line_to(cr, 38, 38);
	cairo_stroke(cr);
	glass.alpha = 0.78;
	gdk_cairo_set_source_rgba(cr, &glass);
	cairo_arc(cr, 0, 0, 26, 0, 2 * G_PI);
	cairo_fill_preserve(cr);
	gdk_cairo_set_source_rgba(cr, k->cde ? &k->line : &k->left);
	cairo_set_line_width(cr, 6);
	cairo_stroke(cr);
}

static gboolean on_draw(GtkWidget *w, cairo_t *cr, gpointer data)
{
	PkArt kind = (PkArt)GPOINTER_TO_INT(data);
	gboolean small = kind >= PK_ART_OK;
	double bw = small ? 48 : 200, bh = small ? 48 : 160;
	double aw = gtk_widget_get_allocated_width(w);
	double ah = gtk_widget_get_allocated_height(w);
	double s = MIN(aw / bw, ah / bh);
	Look k;

	look_get(w, &k);
	cairo_translate(cr, (aw - bw * s) / 2, (ah - bh * s) / 2);
	cairo_scale(cr, s, s);
	cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
	switch (kind) {
	case PK_ART_BANNER:
		banner(cr, &k);
		break;
	case PK_ART_UPTODATE:
		uptodate(cr, &k);
		break;
	case PK_ART_OFFLINE:
		offline(cr, &k);
		break;
	case PK_ART_NOTHING:
		nothing(cr, &k);
		break;
	default:
		cairo_translate(cr, 24, 24);
		mark(cr, &k, kind);
		break;
	}
	return TRUE;
}

GtkWidget *pk_art_new(PkArt kind, int width, int height)
{
	GtkWidget *w = gtk_drawing_area_new();

	gtk_widget_set_size_request(w, width, height);
	gtk_widget_set_halign(w, GTK_ALIGN_CENTER);
	gtk_widget_set_valign(w, GTK_ALIGN_CENTER);
	g_signal_connect(w, "draw", G_CALLBACK(on_draw),
			 GINT_TO_POINTER(kind));
	pk_ui_follow(w, G_CALLBACK(gtk_widget_queue_draw));
	return w;
}

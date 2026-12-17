/* LikeOS installer -- page 7: how the new system looks.
 *
 * Two cards side by side, each with a small picture of the desktop it
 * makes: LikeOS Classic (the default) and LikeOS CDE.  CDE is installed
 * in its default colour palette and backdrop (the first of the theme's
 * lists); Settings > Themes on the new system picks others.  The pictures
 * are drawn here, the CDE one in the default palette's colours when the
 * theme's data is on this medium.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include "pages.h"
#include "theme-conf.h"

#include <math.h>
#include <string.h>

#define PREVIEW_W 232
#define PREVIEW_H 145
#define CLASSIC_WALLPAPER "/usr/share/wallpapers/LikeOS.png"

enum { CHOICE_CLASSIC, CHOICE_CDE };

typedef struct {
	GtkWidget *row;
	GtkWidget *option[2];
	GtkWidget *preview[2];
	struct theme_palette pal;   /* the CDE default's colours */
	GdkPixbuf *backdrop;        /* its backdrop's preview, or NULL */
	GdkPixbuf *wallpaper;       /* Classic's wallpaper, or NULL */
} Theme;

static int chosen(const App *app)
{
	return strcmp(app->cfg.theme, "cde") == 0 ? CHOICE_CDE : CHOICE_CLASSIC;
}

static void load_data(Theme *t)
{
	char palette[THEME_ID_MAX] = "", backdrop[THEME_ID_MAX] = "";
	char path[512];

	theme_list_first("palettes", palette, sizeof(palette));
	theme_list_first("backdrops", backdrop, sizeof(backdrop));
	if (!palette[0] || theme_palette_load(palette, &t->pal) != 0)
		theme_palette_fallback(&t->pal);
	if (palette[0] && backdrop[0]) {
		g_snprintf(path, sizeof(path), "%s/thumbs/backdrop-%s-%s.png",
			   THEME_CDE_DIR, backdrop, palette);
		t->backdrop = gdk_pixbuf_new_from_file(path, NULL);
	}
	t->wallpaper = gdk_pixbuf_new_from_file_at_scale(CLASSIC_WALLPAPER,
							  PREVIEW_W * 2, -1,
							  TRUE, NULL);
}

/* ---- the pictures ---- */

static void rgb(cairo_t *cr, unsigned int c)
{
	cairo_set_source_rgb(cr, ((c >> 16) & 0xff) / 255.0,
			     ((c >> 8) & 0xff) / 255.0, (c & 0xff) / 255.0);
}

static void rounded(cairo_t *cr, double x, double y, double w, double h,
		    double r)
{
	cairo_new_sub_path(cr);
	cairo_arc(cr, x + w - r, y + r, r, -M_PI / 2, 0);
	cairo_arc(cr, x + w - r, y + h - r, r, 0, M_PI / 2);
	cairo_arc(cr, x + r, y + h - r, r, M_PI / 2, M_PI);
	cairo_arc(cr, x + r, y + r, r, M_PI, 3 * M_PI / 2);
	cairo_close_path(cr);
}

static void cover(cairo_t *cr, GdkPixbuf *pb, double w, double h)
{
	double pw = gdk_pixbuf_get_width(pb), ph = gdk_pixbuf_get_height(pb);
	double s = MAX(w / pw, h / ph);

	cairo_save(cr);
	cairo_translate(cr, (w - pw * s) / 2, (h - ph * s) / 2);
	cairo_scale(cr, s, s);
	gdk_cairo_set_source_pixbuf(cr, pb, 0, 0);
	cairo_paint(cr);
	cairo_restore(cr);
}

static void bevel(cairo_t *cr, double x, double y, double w, double h, int d,
		  unsigned int light, unsigned int dark)
{
	for (int i = 0; i < d; i++) {
		rgb(cr, light);
		cairo_rectangle(cr, x + i, y + i, w - 2 * i, 1);
		cairo_rectangle(cr, x + i, y + i, 1, h - 2 * i);
		cairo_fill(cr);
		rgb(cr, dark);
		cairo_rectangle(cr, x + i, y + h - 1 - i, w - 2 * i, 1);
		cairo_rectangle(cr, x + w - 1 - i, y + i, 1, h - 2 * i);
		cairo_fill(cr);
	}
}

static void box(cairo_t *cr, double x, double y, double w, double h, int d,
		const struct theme_colors *c)
{
	rgb(cr, c->bg);
	cairo_rectangle(cr, x, y, w, h);
	cairo_fill(cr);
	bevel(cr, x, y, w, h, d, c->ts, c->bs);
}

/* Classic: the wallpaper, a light window with rounded corners, the dark
 * panel with its tiles. */
static void draw_classic(cairo_t *cr, const Theme *t, double w, double h)
{
	if (t->wallpaper) {
		cover(cr, t->wallpaper, w, h);
	} else {
		cairo_pattern_t *g = cairo_pattern_create_linear(0, 0, w, h);

		cairo_pattern_add_color_stop_rgb(g, 0, 0.05, 0.16, 0.36);
		cairo_pattern_add_color_stop_rgb(g, 1, 0.16, 0.45, 0.85);
		cairo_set_source(cr, g);
		cairo_paint(cr);
		cairo_pattern_destroy(g);
	}

	double wx = w * 0.16, wy = h * 0.12, ww = w * 0.6, wh = h * 0.58;

	rounded(cr, wx, wy, ww, wh, 5);
	rgb(cr, 0xf3f3f3);
	cairo_fill(cr);
	cairo_save(cr);
	rounded(cr, wx, wy, ww, wh, 5);
	cairo_clip(cr);
	rgb(cr, 0xe6e9ef);
	cairo_rectangle(cr, wx, wy, ww, 14);
	cairo_fill(cr);
	cairo_restore(cr);
	rgb(cr, 0x1b1b1b);
	for (int i = 0; i < 3; i++) {
		cairo_rectangle(cr, wx + ww - 11 - i * 12, wy + 6.5, 6, 1);
		cairo_fill(cr);
	}
	rgb(cr, 0xd8dce4);
	for (int i = 0; i < 4; i++) {
		rounded(cr, wx + 10, wy + 24 + i * 12,
			ww * (i & 1 ? 0.5 : 0.7), 5, 2);
		cairo_fill(cr);
	}

	double ph = 16;

	rgb(cr, 0x161c2a);
	cairo_rectangle(cr, 0, h - ph, w, ph);
	cairo_fill(cr);
	cairo_arc(cr, 10, h - ph / 2, 5, 0, 2 * M_PI);
	rgb(cr, 0x3f74f2);
	cairo_fill(cr);
	for (int i = 0; i < 4; i++) {
		rounded(cr, 22 + i * 15, h - ph + 3, 12, 10, 2.5);
		rgb(cr, i == 0 ? 0x2c3446 : 0x1f2636);
		cairo_fill(cr);
	}
	rgb(cr, 0xeef2fa);
	cairo_rectangle(cr, w - 26, h - ph / 2 - 1, 18, 2);
	cairo_fill(cr);
}

/* CDE: the backdrop, an inactive window behind an active one with
 * bevelled frames, the panel with its four workspace buttons. */
static void draw_cde(cairo_t *cr, const Theme *t, double w, double h)
{
	const struct theme_colors *s = t->pal.slot;

	if (t->backdrop) {
		cover(cr, t->backdrop, w, h);
	} else {
		rgb(cr, s[TS_WS1].bs);
		cairo_paint(cr);
	}

	double bx = w * 0.46, by = h * 0.08, bw = w * 0.46, bh = h * 0.44;

	box(cr, bx, by, bw, bh, 2, &s[TS_INACTIVE]);
	box(cr, bx + 3, by + 3, bw - 6, 12, 1, &s[TS_INACTIVE]);
	box(cr, bx + 3, by + 16, bw - 6, bh - 19, 1, &s[TS_WINDOW]);

	double wx = w * 0.08, wy = h * 0.2, ww = w * 0.56, wh = h * 0.52;

	box(cr, wx, wy, ww, wh, 2, &s[TS_ACTIVE]);
	box(cr, wx + 3, wy + 3, 12, 12, 1, &s[TS_ACTIVE]);
	box(cr, wx + 15, wy + 3, ww - 42, 12, 1, &s[TS_ACTIVE]);
	box(cr, wx + ww - 27, wy + 3, 12, 12, 1, &s[TS_ACTIVE]);
	box(cr, wx + ww - 15, wy + 3, 12, 12, 1, &s[TS_ACTIVE]);
	rgb(cr, s[TS_ACTIVE].fg);
	cairo_rectangle(cr, wx + 6, wy + 8.5, 6, 2);
	cairo_rectangle(cr, wx + ww / 2 - 12, wy + 8, 24, 2);
	cairo_fill(cr);
	box(cr, wx + 3, wy + 16, ww - 6, wh - 19, 1, &s[TS_WINDOW]);
	rgb(cr, s[TS_TEXT].bg);
	cairo_rectangle(cr, wx + 8, wy + 22, ww - 16, 12);
	cairo_fill(cr);
	bevel(cr, wx + 8, wy + 22, ww - 16, 12, 1, s[TS_TEXT].bs,
	      s[TS_TEXT].ts);
	rgb(cr, s[TS_TEXT].fg);
	cairo_rectangle(cr, wx + 12, wy + 27, ww * 0.35, 2);
	cairo_fill(cr);
	box(cr, wx + ww - 40, wy + wh - 18, 30, 11, 1, &s[TS_WINDOW]);

	double ph = 18, py = h - ph;

	box(cr, 0, py, w, ph, 1, &s[TS_PANEL]);
	box(cr, 3, py + 3, 14, ph - 6, 1, &s[TS_PANEL]);
	for (int i = 0; i < 4; i++)
		box(cr, 21 + (i & 1) * 7, py + 3 + (i >> 1) * 6, 6, 5, 1,
		    &s[TS_WS1 + i]);
	for (int i = 0; i < 3; i++)
		box(cr, 40 + i * 16, py + 3, 14, ph - 6, 1, &s[TS_PANEL]);
	bevel(cr, w - 40, py + 2, 37, ph - 4, 1, s[TS_PANEL].bs,
	      s[TS_PANEL].ts);
	rgb(cr, s[TS_PANEL].fg);
	cairo_rectangle(cr, w - 30, py + ph / 2 - 1, 18, 2);
	cairo_fill(cr);
}

static gboolean on_preview_draw(GtkWidget *w, cairo_t *cr, gpointer data)
{
	Page *p = data;
	Theme *t = p->priv;
	int which = w == t->preview[CHOICE_CDE] ? CHOICE_CDE : CHOICE_CLASSIC;
	double aw = gtk_widget_get_allocated_width(w);
	double ah = gtk_widget_get_allocated_height(w);
	double x = 4, y = 4, pw = aw - 8, ph = ah - 8;
	gboolean on = chosen(p->app) == which;

	cairo_save(cr);
	rounded(cr, x, y, pw, ph, 6);
	cairo_clip(cr);
	cairo_translate(cr, x, y);
	if (which == CHOICE_CDE)
		draw_cde(cr, t, pw, ph);
	else
		draw_classic(cr, t, pw, ph);
	cairo_restore(cr);

	/* The one chosen in the accent, with its check mark. */
	if (on) {
		rounded(cr, 1.5, 1.5, aw - 3, ah - 3, 8);
		cairo_set_source_rgb(cr, 0x2a / 255.0, 0x5b / 255.0,
				     0xd7 / 255.0);
		cairo_set_line_width(cr, 3);
		cairo_stroke(cr);
		cairo_arc(cr, aw - 18, 18, 10, 0, 2 * M_PI);
		cairo_fill(cr);
		cairo_set_source_rgb(cr, 1, 1, 1);
		cairo_set_line_width(cr, 2.2);
		cairo_move_to(cr, aw - 23, 18);
		cairo_line_to(cr, aw - 19.5, 21.5);
		cairo_line_to(cr, aw - 13, 14.5);
		cairo_stroke(cr);
	} else {
		rounded(cr, 3.5, 3.5, aw - 7, ah - 7, 6.5);
		cairo_set_source_rgba(cr, 0.08, 0.1, 0.14, 0.18);
		cairo_set_line_width(cr, 1);
		cairo_stroke(cr);
	}
	return TRUE;
}

/* ---- choosing ---- */

static void choose(Page *p, int which)
{
	Theme *t = p->priv;

	g_strlcpy(p->app->cfg.theme, which == CHOICE_CDE ? "cde" : "classic",
		  sizeof(p->app->cfg.theme));
	for (int i = 0; i < 2; i++) {
		GtkStyleContext *c = gtk_widget_get_style_context(t->option[i]);

		if (i == which)
			gtk_style_context_add_class(c, "il-theme-chosen");
		else
			gtk_style_context_remove_class(c, "il-theme-chosen");
		gtk_widget_queue_draw(t->preview[i]);
	}
}

static void on_option_clicked(GtkButton *b, gpointer data)
{
	Page *p = data;
	Theme *t = p->priv;

	choose(p, GTK_WIDGET(b) == t->option[CHOICE_CDE] ? CHOICE_CDE :
							     CHOICE_CLASSIC);
}

static GtkWidget *option_new(Page *p, int which, const char *name,
			     const char *detail)
{
	Theme *t = p->priv;
	GtkWidget *b = gtk_button_new();
	GtkWidget *col = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
	GtkWidget *d = gtk_drawing_area_new();
	GtkWidget *l = ui_label(name, "il-choice-label");
	GtkWidget *s = ui_label(detail, "il-choice-sublabel");

	gtk_widget_set_size_request(d, PREVIEW_W + 8, PREVIEW_H + 8);
	gtk_widget_set_halign(d, GTK_ALIGN_CENTER);
	g_signal_connect(d, "draw", G_CALLBACK(on_preview_draw), p);
	gtk_box_pack_start(GTK_BOX(col), d, FALSE, FALSE, 0);
	gtk_widget_set_margin_top(l, 6);
	gtk_box_pack_start(GTK_BOX(col), l, FALSE, FALSE, 0);
	gtk_label_set_max_width_chars(GTK_LABEL(s), 30);
	gtk_box_pack_start(GTK_BOX(col), s, FALSE, FALSE, 0);
	gtk_container_add(GTK_CONTAINER(b), col);
	gtk_button_set_relief(GTK_BUTTON(b), GTK_RELIEF_NONE);
	ui_add_class(b, "il-theme-option");
	g_signal_connect(b, "clicked", G_CALLBACK(on_option_clicked), p);
	t->option[which] = b;
	t->preview[which] = d;
	return b;
}

static void theme_relayout(Page *p)
{
	Theme *t = p->priv;

	if (t->row)
		gtk_orientable_set_orientation(GTK_ORIENTABLE(t->row),
					       p->app->narrow ?
					       GTK_ORIENTATION_VERTICAL :
					       GTK_ORIENTATION_HORIZONTAL);
}

static GtkWidget *theme_build(Page *p)
{
	Theme *t = p->priv;
	GtkWidget *body, *root;

	load_data(t);
	root = card_page_new("Choose how LikeOS looks",
			     "The look of the desktop, its windows and its "
			     "panel. Settings \xe2\x80\x94 Themes changes it "
			     "at any time.", &body);
	t->row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 16);
	gtk_box_set_homogeneous(GTK_BOX(t->row), TRUE);
	gtk_box_pack_start(GTK_BOX(t->row),
			   option_new(p, CHOICE_CLASSIC, "LikeOS Classic",
				      "The dark panel, rounded windows and the "
				      "LikeOS wallpaper."),
			   FALSE, FALSE, 0);
	gtk_box_pack_start(GTK_BOX(t->row),
			   option_new(p, CHOICE_CDE, "LikeOS CDE",
				      "Bevelled frames, a serif type face, "
				      "colour palettes and patterned "
				      "backdrops."),
			   FALSE, FALSE, 0);
	gtk_box_pack_start(GTK_BOX(body), t->row, FALSE, FALSE, 0);
	theme_relayout(p);
	choose(p, chosen(p->app));
	return root;
}

static void theme_enter(Page *p, int direction)
{
	Theme *t = p->priv;

	(void)direction;
	choose(p, chosen(p->app));
	p->next_ok = TRUE;
	page_update(p);
	page_set_focus(p, t->option[chosen(p->app)]);
}

static gboolean theme_next(Page *p)
{
	app_log(p->app, IL_LOG_INFO, "ui: theme %s", p->app->cfg.theme);
	return TRUE;
}

static int theme_autofill(Page *p, const struct il_answers *a)
{
	if (a->cfg.theme[0] && strcmp(a->cfg.theme, "classic") != 0 &&
	    strcmp(a->cfg.theme, "cde") != 0)
		return AUTOFILL_FAIL;
	choose(p, strcmp(a->cfg.theme, "cde") == 0 ? CHOICE_CDE :
						      CHOICE_CLASSIC);
	return AUTOFILL_NEXT;
}

void page_theme_init(Page *p)
{
	p->id = "theme";
	p->scene = SCENE_CARD;
	p->build = theme_build;
	p->enter = theme_enter;
	p->go_next = theme_next;
	p->relayout = theme_relayout;
	p->autofill = theme_autofill;
	p->art = ART_SHAPES;
	p->priv = g_new0(Theme, 1);
}

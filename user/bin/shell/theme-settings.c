// LikeOS -- likeos-theme-settings, Settings > Themes.
//
// Picks the desktop's theme: LikeOS Classic, or LikeOS CDE in one of its
// colour palettes with one of its backdrops.  Each choice shows a small
// picture of the desktop it makes, drawn here; the palettes and backdrops
// show the CDE theme's own previews (theme-conf.h has where they live).
//
// Apply saves the choice in /etc/likeos/theme.conf through the setuid
// helper likeos-theme-save.  Nothing else is needed: likeos-themed watches
// the file and the whole session -- programs, window frames, the taskbar,
// the backdrop -- follows at once.  The window follows the file as well,
// when it is changed by another window or another user.
//
// Copyright (C) 2026 The LikeOS Project

#include <gtk/gtk.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "theme-conf.h"

#define TITLE "Themes"
#define SAVE_HELPER "/usr/libexec/likeos-theme-save"
#define CONF_DIR "/etc/likeos"
#define CONF_NAME "theme.conf"
#define CLASSIC_WALLPAPER "/usr/share/wallpapers/LikeOS.png"

#define PREVIEW_W 240
#define PREVIEW_H 150
#define PALETTE_W 140
#define PALETTE_H 24
#define BACKDROP_W 96
#define BACKDROP_H 72
#define MAX_IDS 64

static struct {
	GtkWidget *win;
	GtkWidget *radio[2];	 /* Classic, CDE */
	GtkWidget *preview[2];
	GtkWidget *cde_page;	 /* the palettes and backdrops */
	GtkWidget *palettes, *backdrops; /* flow boxes */
	GtkWidget *status, *apply;
	GFileMonitor *monitor;
	GHashTable *pixbufs;	 /* path -> GdkPixbuf, or a NULL miss */

	struct theme_conf saved; /* as the file has it, resolved */
	struct theme_conf edit;	 /* as the window shows it */
	struct theme_palette pal; /* edit.palette's colours */

	char pal_ids[MAX_IDS][THEME_ID_MAX];
	char pal_names[MAX_IDS][64];
	int npal;
	char bd_ids[MAX_IDS][THEME_ID_MAX];
	int nbd;
	gboolean syncing;	 /* the widgets are being set from `edit' */
} T;

static void add_class(GtkWidget *w, const char *cls)
{
	gtk_style_context_add_class(gtk_widget_get_style_context(w), cls);
}

static GtkWidget *label_new(const char *text, const char *cls)
{
	GtkWidget *l = gtk_label_new(text);

	gtk_label_set_xalign(GTK_LABEL(l), 0);
	add_class(l, cls);
	return l;
}

/* ---- the data ---- */

/* A picture at its own size, loaded once; NULL when there is none. */
static GdkPixbuf *pixbuf_at(const char *path)
{
	gpointer v;

	if (g_hash_table_lookup_extended(T.pixbufs, path, NULL, &v))
		return v;
	v = gdk_pixbuf_new_from_file(path, NULL);
	g_hash_table_insert(T.pixbufs, g_strdup(path), v);
	return v;
}

static GdkPixbuf *palette_thumb(const char *id)
{
	char path[256];

	snprintf(path, sizeof(path), "%s/thumbs/palette-%s.png", THEME_CDE_DIR,
		 id);
	return pixbuf_at(path);
}

static GdkPixbuf *backdrop_thumb(const char *backdrop, const char *palette)
{
	char path[256];

	snprintf(path, sizeof(path), "%s/thumbs/backdrop-%s-%s.png",
		 THEME_CDE_DIR, backdrop, palette);
	return pixbuf_at(path);
}

static void load_lists(void)
{
	T.npal = theme_list_read("palettes", T.pal_ids, MAX_IDS);
	T.nbd = theme_list_read("backdrops", T.bd_ids, MAX_IDS);
	for (int i = 0; i < T.npal; i++) {
		struct theme_palette p;

		if (theme_palette_load(T.pal_ids[i], &p) == 0 && p.name[0])
			g_strlcpy(T.pal_names[i], p.name, sizeof(T.pal_names[i]));
		else
			g_strlcpy(T.pal_names[i], T.pal_ids[i],
				  sizeof(T.pal_names[i]));
	}
}

static void load_palette(void)
{
	if (!T.edit.palette[0] || theme_palette_load(T.edit.palette, &T.pal))
		theme_palette_fallback(&T.pal);
}

/* The saved setting, with a palette and backdrop to show even under
 * Classic (the ones it keeps, else the defaults). */
static void read_saved(void)
{
	struct theme_conf raw;

	theme_conf_read(NULL, &raw);
	T.saved = raw;
	if (theme_conf_resolve(&T.saved) == THEME_CLASSIC) {
		struct theme_conf cde = raw;

		cde.kind = THEME_CDE;
		if (theme_conf_resolve(&cde) == THEME_CDE) {
			g_strlcpy(T.saved.palette, cde.palette,
				  sizeof(T.saved.palette));
			g_strlcpy(T.saved.backdrop, cde.backdrop,
				  sizeof(T.saved.backdrop));
		} else {
			theme_list_first("palettes", T.saved.palette,
					 sizeof(T.saved.palette));
			theme_list_first("backdrops", T.saved.backdrop,
					 sizeof(T.saved.backdrop));
		}
	}
}

static gboolean edited(void)
{
	return !theme_conf_same(&T.edit, &T.saved);
}

/* ---- drawing ---- */

static void rgb(cairo_t *cr, unsigned int c)
{
	cairo_set_source_rgb(cr, ((c >> 16) & 0xff) / 255.0,
			     ((c >> 8) & 0xff) / 255.0, (c & 0xff) / 255.0);
}

static void round_rect(cairo_t *cr, double x, double y, double w, double h,
		       double r)
{
	cairo_new_sub_path(cr);
	cairo_arc(cr, x + w - r, y + r, r, -M_PI / 2, 0);
	cairo_arc(cr, x + w - r, y + h - r, r, 0, M_PI / 2);
	cairo_arc(cr, x + r, y + h - r, r, M_PI / 2, M_PI);
	cairo_arc(cr, x + r, y + r, r, M_PI, 3 * M_PI / 2);
	cairo_close_path(cr);
}

/* A picture scaled to cover (x, y, w, h). */
static void paint_cover(cairo_t *cr, GdkPixbuf *pb, double x, double y,
			double w, double h)
{
	double pw = gdk_pixbuf_get_width(pb), ph = gdk_pixbuf_get_height(pb);
	double s = MAX(w / pw, h / ph);

	cairo_save(cr);
	cairo_rectangle(cr, x, y, w, h);
	cairo_clip(cr);
	cairo_translate(cr, x + (w - pw * s) / 2, y + (h - ph * s) / 2);
	cairo_scale(cr, s, s);
	gdk_cairo_set_source_pixbuf(cr, pb, 0, 0);
	cairo_paint(cr);
	cairo_restore(cr);
}

/* A Motif bevel t pixels deep, light top-left, dark bottom-right. */
static void bevel(cairo_t *cr, double x, double y, double w, double h, int t,
		  unsigned int light, unsigned int dark)
{
	for (int i = 0; i < t; i++) {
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

static void box(cairo_t *cr, double x, double y, double w, double h, int t,
		const struct theme_colors *c)
{
	rgb(cr, c->bg);
	cairo_rectangle(cr, x, y, w, h);
	cairo_fill(cr);
	bevel(cr, x, y, w, h, t, c->ts, c->bs);
}

/* The Classic desktop in small: its wallpaper, a light window with rounded
 * corners, the dark panel with its tiles. */
static void draw_classic(cairo_t *cr, double w, double h)
{
	GdkPixbuf *wall = pixbuf_at(CLASSIC_WALLPAPER);

	if (wall) {
		paint_cover(cr, wall, 0, 0, w, h);
	} else {
		cairo_pattern_t *g = cairo_pattern_create_linear(0, 0, w, h);

		cairo_pattern_add_color_stop_rgb(g, 0, 0.05, 0.16, 0.36);
		cairo_pattern_add_color_stop_rgb(g, 1, 0.16, 0.45, 0.85);
		cairo_set_source(cr, g);
		cairo_paint(cr);
		cairo_pattern_destroy(g);
	}

	/* A window. */
	double wx = w * 0.16, wy = h * 0.12, ww = w * 0.6, wh = h * 0.58;

	round_rect(cr, wx, wy, ww, wh, 5);
	rgb(cr, 0xf3f3f3);
	cairo_fill(cr);
	cairo_save(cr);
	round_rect(cr, wx, wy, ww, wh, 5);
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
		round_rect(cr, wx + 10, wy + 24 + i * 12, ww * (i & 1 ? 0.5 : 0.7),
			   5, 2);
		cairo_fill(cr);
	}

	/* The panel: dark, a row of rounded tiles. */
	double ph = 16;

	rgb(cr, 0x161c2a);
	cairo_rectangle(cr, 0, h - ph, w, ph);
	cairo_fill(cr);
	cairo_arc(cr, 10, h - ph / 2, 5, 0, 2 * M_PI);
	rgb(cr, 0x3f74f2);
	cairo_fill(cr);
	for (int i = 0; i < 4; i++) {
		round_rect(cr, 22 + i * 15, h - ph + 3, 12, 10, 2.5);
		rgb(cr, i == 0 ? 0x2c3446 : 0x1f2636);
		cairo_fill(cr);
	}
	rgb(cr, 0xeef2fa);
	cairo_rectangle(cr, w - 26, h - ph / 2 - 1, 18, 2);
	cairo_fill(cr);
}

/* The CDE desktop in small, in the palette and backdrop picked: the
 * backdrop, an inactive window behind an active one with bevelled frames,
 * the panel with the four workspace buttons. */
static void draw_cde(cairo_t *cr, double w, double h)
{
	const struct theme_colors *s = T.pal.slot;
	GdkPixbuf *bd = T.edit.backdrop[0] ?
				backdrop_thumb(T.edit.backdrop, T.edit.palette) :
				NULL;

	if (bd) {
		paint_cover(cr, bd, 0, 0, w, h);
	} else {
		rgb(cr, s[TS_WS1].bs);
		cairo_paint(cr);
	}

	/* The window behind. */
	double bx = w * 0.46, by = h * 0.08, bw = w * 0.46, bh = h * 0.44;

	box(cr, bx, by, bw, bh, 2, &s[TS_INACTIVE]);
	box(cr, bx + 3, by + 3, bw - 6, 12, 1, &s[TS_INACTIVE]);
	box(cr, bx + 3, by + 16, bw - 6, bh - 19, 1, &s[TS_WINDOW]);

	/* The window in front, active. */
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
	box(cr, wx + 8, wy + 22, ww - 16, 12, 1, &s[TS_TEXT]);
	bevel(cr, wx + 8, wy + 22, ww - 16, 12, 1, s[TS_TEXT].bs,
	      s[TS_TEXT].ts);
	rgb(cr, s[TS_TEXT].fg);
	cairo_rectangle(cr, wx + 12, wy + 27, ww * 0.35, 2);
	cairo_fill(cr);
	box(cr, wx + ww - 40, wy + wh - 18, 30, 11, 1, &s[TS_WINDOW]);

	/* The panel with its workspace buttons. */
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

/* The theme's selection colour, for the frame round what is picked. */
static void selection_color(GtkWidget *w, GdkRGBA *c)
{
	GtkStyleContext *ctx = gtk_widget_get_style_context(w);

	if (!gtk_style_context_lookup_color(ctx, "theme_selected_bg_color", c))
		gdk_rgba_parse(c, "#3f74f2");
}

static gboolean on_preview_draw(GtkWidget *w, cairo_t *cr, gpointer data)
{
	int which = GPOINTER_TO_INT(data);
	double aw = gtk_widget_get_allocated_width(w);
	double ah = gtk_widget_get_allocated_height(w);
	gboolean on = (int)T.edit.kind == which;
	double x = 4, y = 4, pw = aw - 8, ph = ah - 8;
	GdkRGBA sel;

	cairo_save(cr);
	cairo_rectangle(cr, x, y, pw, ph);
	cairo_clip(cr);
	cairo_translate(cr, x, y);
	if (which == THEME_CDE)
		draw_cde(cr, pw, ph);
	else
		draw_classic(cr, pw, ph);
	cairo_restore(cr);

	if (on) {
		selection_color(w, &sel);
		gdk_cairo_set_source_rgba(cr, &sel);
		cairo_set_line_width(cr, 3);
		cairo_rectangle(cr, 1.5, 1.5, aw - 3, ah - 3);
		cairo_stroke(cr);
	} else {
		cairo_set_source_rgba(cr, 0, 0, 0, 0.18);
		cairo_set_line_width(cr, 1);
		cairo_rectangle(cr, 3.5, 3.5, aw - 7, ah - 7);
		cairo_stroke(cr);
	}
	return TRUE;
}

/* A palette's swatch: its preview strip, else its colours drawn here. */
static gboolean on_palette_draw(GtkWidget *w, cairo_t *cr, gpointer data)
{
	int i = GPOINTER_TO_INT(data);
	double aw = gtk_widget_get_allocated_width(w);
	double ah = gtk_widget_get_allocated_height(w);
	GdkPixbuf *pb = palette_thumb(T.pal_ids[i]);

	if (pb) {
		paint_cover(cr, pb, 0, 0, aw, ah);
	} else {
		struct theme_palette p;

		if (theme_palette_load(T.pal_ids[i], &p))
			theme_palette_fallback(&p);
		for (int k = 0; k < TS_COUNT; k++) {
			rgb(cr, p.slot[k].bg);
			cairo_rectangle(cr, aw * k / TS_COUNT, 0,
					ceil(aw / TS_COUNT), ah);
			cairo_fill(cr);
		}
	}
	cairo_set_source_rgba(cr, 0, 0, 0, 0.25);
	cairo_set_line_width(cr, 1);
	cairo_rectangle(cr, 0.5, 0.5, aw - 1, ah - 1);
	cairo_stroke(cr);
	return TRUE;
}

/* A backdrop's preview in the palette picked. */
static gboolean on_backdrop_draw(GtkWidget *w, cairo_t *cr, gpointer data)
{
	int i = GPOINTER_TO_INT(data);
	double aw = gtk_widget_get_allocated_width(w);
	double ah = gtk_widget_get_allocated_height(w);
	GdkPixbuf *pb = backdrop_thumb(T.bd_ids[i], T.edit.palette);

	if (pb) {
		paint_cover(cr, pb, 0, 0, aw, ah);
	} else {
		rgb(cr, T.pal.slot[TS_WS1 + i % 4].bg);
		cairo_paint(cr);
	}
	cairo_set_source_rgba(cr, 0, 0, 0, 0.25);
	cairo_set_line_width(cr, 1);
	cairo_rectangle(cr, 0.5, 0.5, aw - 1, ah - 1);
	cairo_stroke(cr);
	return TRUE;
}

/* ---- showing the edit ---- */

static void status_set(const char *text, const char *cls)
{
	GtkStyleContext *c = gtk_widget_get_style_context(T.status);

	gtk_style_context_remove_class(c, "st-status-ok");
	gtk_style_context_remove_class(c, "st-status-error");
	if (cls)
		gtk_style_context_add_class(c, cls);
	gtk_label_set_text(GTK_LABEL(T.status), text);
}

static void select_id(GtkWidget *flow, char ids[][THEME_ID_MAX], int n,
		      const char *id)
{
	for (int i = 0; i < n; i++) {
		GtkFlowBoxChild *c =
			gtk_flow_box_get_child_at_index(GTK_FLOW_BOX(flow), i);

		if (c && strcmp(ids[i], id) == 0) {
			gtk_flow_box_select_child(GTK_FLOW_BOX(flow), c);
			return;
		}
	}
	gtk_flow_box_unselect_all(GTK_FLOW_BOX(flow));
}

/* Everything from `edit'. */
static void show_edit(void)
{
	T.syncing = TRUE;
	load_palette();
	gtk_toggle_button_set_active(
		GTK_TOGGLE_BUTTON(T.radio[T.edit.kind == THEME_CDE]), TRUE);
	select_id(T.palettes, T.pal_ids, T.npal, T.edit.palette);
	select_id(T.backdrops, T.bd_ids, T.nbd, T.edit.backdrop);
	gtk_widget_set_sensitive(T.cde_page, T.edit.kind == THEME_CDE);
	gtk_widget_set_sensitive(T.apply, edited());
	gtk_widget_queue_draw(T.preview[0]);
	gtk_widget_queue_draw(T.preview[1]);
	gtk_widget_queue_draw(T.backdrops);
	T.syncing = FALSE;
}

static void changed(void)
{
	if (T.syncing)
		return;
	status_set("", NULL);
	show_edit();
}

static void on_kind_toggled(GtkToggleButton *b, gpointer data)
{
	if (T.syncing || !gtk_toggle_button_get_active(b))
		return;
	T.edit.kind = GPOINTER_TO_INT(data);
	changed();
}

static gboolean on_preview_press(GtkWidget *w, GdkEventButton *ev,
				 gpointer data)
{
	(void)w;
	if (ev->button != 1)
		return FALSE;
	gtk_toggle_button_set_active(
		GTK_TOGGLE_BUTTON(T.radio[GPOINTER_TO_INT(data)]), TRUE);
	return TRUE;
}

static void on_palette_selected(GtkFlowBox *f, gpointer data)
{
	GList *l = gtk_flow_box_get_selected_children(f);

	(void)data;
	if (!T.syncing && l) {
		int i = gtk_flow_box_child_get_index(l->data);

		if (i >= 0 && i < T.npal) {
			g_strlcpy(T.edit.palette, T.pal_ids[i],
				  sizeof(T.edit.palette));
			changed();
		}
	}
	g_list_free(l);
}

static void on_backdrop_selected(GtkFlowBox *f, gpointer data)
{
	GList *l = gtk_flow_box_get_selected_children(f);

	(void)data;
	if (!T.syncing && l) {
		int i = gtk_flow_box_child_get_index(l->data);

		if (i >= 0 && i < T.nbd) {
			g_strlcpy(T.edit.backdrop, T.bd_ids[i],
				  sizeof(T.edit.backdrop));
			changed();
		}
	}
	g_list_free(l);
}

/* ---- saving ---- */

static void message(const char *primary, const char *secondary)
{
	GtkWidget *m = gtk_message_dialog_new(GTK_WINDOW(T.win),
					      GTK_DIALOG_MODAL,
					      GTK_MESSAGE_ERROR, GTK_BUTTONS_OK,
					      "%s", primary);

	if (secondary && *secondary)
		gtk_message_dialog_format_secondary_text(
			GTK_MESSAGE_DIALOG(m), "%s", secondary);
	gtk_window_set_title(GTK_WINDOW(m), TITLE);
	gtk_dialog_run(GTK_DIALOG(m));
	gtk_widget_destroy(m);
}

static void on_apply(GtkButton *b, gpointer data)
{
	char *cde[] = { (char *)SAVE_HELPER, (char *)"cde", T.edit.palette,
			T.edit.backdrop, NULL };
	char *classic[] = { (char *)SAVE_HELPER, (char *)"classic", NULL };
	GError *err = NULL;
	char *errout = NULL;
	gint status = 0;
	gboolean ok;

	(void)b;
	(void)data;
	ok = g_spawn_sync(NULL, T.edit.kind == THEME_CDE ? cde : classic, NULL,
			  G_SPAWN_STDOUT_TO_DEV_NULL, NULL, NULL, NULL, &errout,
			  &status, &err) &&
	     g_spawn_check_wait_status(status, &err);
	if (!ok) {
		status_set("Not applied", "st-status-error");
		message("The theme could not be saved.",
			errout && *g_strstrip(errout) ? errout :
			err ? err->message : NULL);
	} else {
		read_saved();
		status_set("Applied", "st-status-ok");
	}
	g_clear_error(&err);
	g_free(errout);
	show_edit();
}

/* theme.conf was replaced: show it, unless there are edits here. */
static void on_conf_changed(GFileMonitor *m, GFile *f, GFile *other,
			    GFileMonitorEvent ev, gpointer data)
{
	char *base = g_file_get_basename(f);
	char *obase = other ? g_file_get_basename(other) : NULL;
	gboolean ours = g_strcmp0(base, CONF_NAME) == 0 ||
			g_strcmp0(obase, CONF_NAME) == 0;
	gboolean dirty = edited();

	(void)m;
	(void)data;
	g_free(base);
	g_free(obase);
	if (!ours || (ev != G_FILE_MONITOR_EVENT_CHANGES_DONE_HINT &&
		      ev != G_FILE_MONITOR_EVENT_CREATED &&
		      ev != G_FILE_MONITOR_EVENT_RENAMED &&
		      ev != G_FILE_MONITOR_EVENT_MOVED_IN))
		return;
	read_saved();
	if (!dirty)
		T.edit = T.saved;
	show_edit();
}

/* ---- the window ---- */

static GtkWidget *section(GtkWidget *page, const char *title)
{
	GtkWidget *card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);

	gtk_box_pack_start(GTK_BOX(page), label_new(title, "st-heading"),
			   FALSE, FALSE, 0);
	add_class(card, "st-card");
	gtk_box_pack_start(GTK_BOX(page), card, FALSE, FALSE, 0);
	return card;
}

/* One of the two choices: its picture, its name, a line on it. */
static GtkWidget *choice(int which, const char *name, const char *detail,
			 GtkWidget *group)
{
	GtkWidget *col = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
	GtkWidget *ev = gtk_event_box_new();
	GtkWidget *d = gtk_drawing_area_new();
	GtkWidget *r = group ? gtk_radio_button_new_with_label_from_widget(
				       GTK_RADIO_BUTTON(group), name) :
			       gtk_radio_button_new_with_label(NULL, name);
	GtkWidget *l = label_new(detail, "st-row-detail");

	gtk_widget_set_size_request(d, PREVIEW_W + 8, PREVIEW_H + 8);
	g_signal_connect(d, "draw", G_CALLBACK(on_preview_draw),
			 GINT_TO_POINTER(which));
	gtk_container_add(GTK_CONTAINER(ev), d);
	g_signal_connect(ev, "button-press-event",
			 G_CALLBACK(on_preview_press), GINT_TO_POINTER(which));
	gtk_box_pack_start(GTK_BOX(col), ev, FALSE, FALSE, 0);
	add_class(r, "st-row-title");
	g_signal_connect(r, "toggled", G_CALLBACK(on_kind_toggled),
			 GINT_TO_POINTER(which));
	gtk_box_pack_start(GTK_BOX(col), r, FALSE, FALSE, 0);
	gtk_label_set_line_wrap(GTK_LABEL(l), TRUE);
	gtk_label_set_max_width_chars(GTK_LABEL(l), 30);
	gtk_widget_set_margin_start(l, 24);
	gtk_box_pack_start(GTK_BOX(col), l, FALSE, FALSE, 0);
	T.radio[which] = r;
	T.preview[which] = d;
	return col;
}

static GtkWidget *flow_new(GCallback selected)
{
	GtkWidget *f = gtk_flow_box_new();

	gtk_flow_box_set_selection_mode(GTK_FLOW_BOX(f), GTK_SELECTION_SINGLE);
	gtk_flow_box_set_homogeneous(GTK_FLOW_BOX(f), TRUE);
	gtk_flow_box_set_max_children_per_line(GTK_FLOW_BOX(f), 8);
	gtk_flow_box_set_column_spacing(GTK_FLOW_BOX(f), 8);
	gtk_flow_box_set_row_spacing(GTK_FLOW_BOX(f), 8);
	gtk_flow_box_set_activate_on_single_click(GTK_FLOW_BOX(f), TRUE);
	g_signal_connect(f, "selected-children-changed", selected, NULL);
	return f;
}

/* A picture over a name, for the flow boxes. */
static GtkWidget *tile(int w, int h, GCallback draw, int i, const char *name)
{
	GtkWidget *col = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
	GtkWidget *d = gtk_drawing_area_new();
	GtkWidget *l = gtk_label_new(name);

	gtk_widget_set_size_request(d, w, h);
	gtk_widget_set_halign(d, GTK_ALIGN_CENTER);
	g_signal_connect(d, "draw", draw, GINT_TO_POINTER(i));
	gtk_box_pack_start(GTK_BOX(col), d, FALSE, FALSE, 0);
	gtk_label_set_ellipsize(GTK_LABEL(l), PANGO_ELLIPSIZE_END);
	gtk_box_pack_start(GTK_BOX(col), l, FALSE, FALSE, 0);
	gtk_widget_set_margin_start(col, 4);
	gtk_widget_set_margin_end(col, 4);
	gtk_widget_set_margin_top(col, 4);
	gtk_widget_set_margin_bottom(col, 4);
	return col;
}

static void build_window(void)
{
	GtkWidget *outer = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	GtkWidget *header = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 16);
	GtkWidget *htext = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
	GtkWidget *scroll = gtk_scrolled_window_new(NULL, NULL);
	GtkWidget *page = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	GtkWidget *footer = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	GtkWidget *card, *row, *icon, *close, *c0;

	T.win = gtk_window_new(GTK_WINDOW_TOPLEVEL);
	gtk_window_set_title(GTK_WINDOW(T.win), TITLE);
	gtk_window_set_icon_name(GTK_WINDOW(T.win),
				 "preferences-desktop-wallpaper");
	gtk_window_set_position(GTK_WINDOW(T.win), GTK_WIN_POS_CENTER);
	gtk_window_set_default_size(GTK_WINDOW(T.win), 640, 720);
	add_class(T.win, "st-window");
	add_class(T.win, "st-themes");

	add_class(header, "st-header");
	icon = gtk_image_new_from_icon_name("preferences-desktop-wallpaper",
					    GTK_ICON_SIZE_DIALOG);
	gtk_image_set_pixel_size(GTK_IMAGE(icon), 48);
	gtk_widget_set_valign(icon, GTK_ALIGN_CENTER);
	gtk_box_pack_start(GTK_BOX(header), icon, FALSE, FALSE, 0);
	gtk_box_pack_start(GTK_BOX(htext), label_new("Themes", "st-title"),
			   FALSE, FALSE, 0);
	gtk_box_pack_start(GTK_BOX(htext),
			   label_new("How the desktop, its windows and its "
				     "panel look",
				     "st-subtitle"),
			   FALSE, FALSE, 0);
	gtk_widget_set_valign(htext, GTK_ALIGN_CENTER);
	gtk_box_pack_start(GTK_BOX(header), htext, TRUE, TRUE, 0);
	gtk_box_pack_start(GTK_BOX(outer), header, FALSE, FALSE, 0);

	add_class(page, "st-page");
	card = section(page, "Theme");
	row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 24);
	add_class(row, "st-row");
	gtk_widget_set_halign(row, GTK_ALIGN_CENTER);
	c0 = choice(THEME_CLASSIC, "LikeOS Classic",
		    "The dark panel, rounded windows and the LikeOS "
		    "wallpaper.",
		    NULL);
	gtk_box_pack_start(GTK_BOX(row), c0, FALSE, FALSE, 0);
	gtk_box_pack_start(GTK_BOX(row),
			   choice(THEME_CDE, "LikeOS CDE",
				  "Bevelled frames, a serif type face, colour "
				  "palettes and patterned backdrops.",
				  T.radio[THEME_CLASSIC]),
			   FALSE, FALSE, 0);
	gtk_box_pack_start(GTK_BOX(card), row, FALSE, FALSE, 0);

	/* The CDE choices, usable while CDE is picked. */
	T.cde_page = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	card = section(T.cde_page, "Colour palette");
	T.palettes = flow_new(G_CALLBACK(on_palette_selected));
	add_class(T.palettes, "st-row");
	for (int i = 0; i < T.npal; i++)
		gtk_container_add(GTK_CONTAINER(T.palettes),
				  tile(PALETTE_W, PALETTE_H,
				       G_CALLBACK(on_palette_draw), i,
				       T.pal_names[i]));
	gtk_box_pack_start(GTK_BOX(card), T.palettes, FALSE, FALSE, 0);

	card = section(T.cde_page, "Backdrop");
	T.backdrops = flow_new(G_CALLBACK(on_backdrop_selected));
	add_class(T.backdrops, "st-row");
	for (int i = 0; i < T.nbd; i++) {
		char *name = g_strdup(T.bd_ids[i]);

		name[0] = g_ascii_toupper(name[0]);
		gtk_container_add(GTK_CONTAINER(T.backdrops),
				  tile(BACKDROP_W, BACKDROP_H,
				       G_CALLBACK(on_backdrop_draw), i, name));
		g_free(name);
	}
	gtk_box_pack_start(GTK_BOX(card), T.backdrops, FALSE, FALSE, 0);
	if (T.npal == 0 || T.nbd == 0)
		gtk_box_pack_start(GTK_BOX(T.cde_page),
				   label_new("The CDE theme's palettes or "
					     "backdrops are not installed.",
					     "st-note"),
				   FALSE, FALSE, 0);
	gtk_box_pack_start(GTK_BOX(page), T.cde_page, FALSE, FALSE, 0);
	gtk_box_pack_start(GTK_BOX(page),
			   label_new("The theme applies to the whole desktop at "
				     "once, for every user of this computer.",
				     "st-note"),
			   FALSE, FALSE, 0);

	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll),
				       GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
	gtk_container_add(GTK_CONTAINER(scroll), page);
	gtk_box_pack_start(GTK_BOX(outer), scroll, TRUE, TRUE, 0);

	add_class(footer, "st-footer");
	T.status = label_new("", "st-status");
	gtk_box_pack_start(GTK_BOX(footer), T.status, TRUE, TRUE, 0);
	close = gtk_button_new_with_mnemonic("_Close");
	T.apply = gtk_button_new_with_mnemonic("_Apply");
	add_class(T.apply, "suggested-action");
	add_class(close, "st-footer-button");
	add_class(T.apply, "st-footer-button");
	g_signal_connect_swapped(close, "clicked",
				 G_CALLBACK(gtk_widget_destroy), T.win);
	g_signal_connect(T.apply, "clicked", G_CALLBACK(on_apply), NULL);
	gtk_box_pack_end(GTK_BOX(footer), T.apply, FALSE, FALSE, 0);
	gtk_box_pack_end(GTK_BOX(footer), close, FALSE, FALSE, 0);
	gtk_box_pack_start(GTK_BOX(outer), footer, FALSE, FALSE, 0);

	gtk_container_add(GTK_CONTAINER(T.win), outer);
	g_signal_connect(T.win, "destroy", G_CALLBACK(gtk_main_quit), NULL);
}

static void unref_or_null(gpointer p)
{
	if (p)
		g_object_unref(p);
}

int main(int argc, char **argv)
{
	GFile *dir;

	gtk_init(&argc, &argv);
	T.pixbufs = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
					  unref_or_null);
	load_lists();
	read_saved();
	T.edit = T.saved;
	build_window();

	dir = g_file_new_for_path(CONF_DIR);
	T.monitor = g_file_monitor_directory(dir, G_FILE_MONITOR_WATCH_MOVES,
					     NULL, NULL);
	if (T.monitor)
		g_signal_connect(T.monitor, "changed",
				 G_CALLBACK(on_conf_changed), NULL);
	g_object_unref(dir);

	gtk_widget_show_all(T.win);
	show_edit();
	gtk_window_set_focus(GTK_WINDOW(T.win), NULL);
	gtk_main();
	return 0;
}

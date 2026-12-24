// LikeOS -- package programs: small building blocks of both windows
// (pk-ui.h).
//
// Copyright (C) 2026 The LikeOS Project

#include <gio/gdesktopappinfo.h>
#include <string.h>

#include "pk-ui.h"

/* ---- the theme ------------------------------------------------------------- */

gboolean pk_ui_cde(void)
{
	const char *env = g_getenv("GTK_THEME");
	char *name = NULL;
	gboolean cde;

	/* GTK_THEME wins over the setting, as it does for GTK itself. */
	if (env && *env)
		return g_str_has_prefix(env, "LikeOS-CDE");
	g_object_get(gtk_settings_get_default(), "gtk-theme-name", &name, NULL);
	cde = name && g_str_has_prefix(name, "LikeOS-CDE");
	g_free(name);
	return cde;
}

void pk_ui_follow(gpointer obj, GCallback fn)
{
	GtkSettings *s = gtk_settings_get_default();

	g_signal_connect_object(s, "notify::gtk-theme-name", fn, obj,
				G_CONNECT_SWAPPED | G_CONNECT_AFTER);
	g_signal_connect_object(s, "notify::gtk-icon-theme-name", fn, obj,
				G_CONNECT_SWAPPED | G_CONNECT_AFTER);
}

/* ---- widgets ------------------------------------------------------------------ */

void pk_ui_class(GtkWidget *w, const char *classes)
{
	GtkStyleContext *c = gtk_widget_get_style_context(w);
	char **v;

	if (!classes)
		return;
	v = g_strsplit(classes, " ", -1);
	for (char **i = v; *i; i++)
		if (**i)
			gtk_style_context_add_class(c, *i);
	g_strfreev(v);
}

GtkWidget *pk_ui_label(const char *text, const char *classes)
{
	GtkWidget *l = gtk_label_new(text);

	gtk_label_set_xalign(GTK_LABEL(l), 0);
	gtk_label_set_ellipsize(GTK_LABEL(l), PANGO_ELLIPSIZE_END);
	pk_ui_class(l, classes);
	return l;
}

/* Keep words like "e-mail" on one line: a line may break after any hyphen. */
static void keep_words(GtkLabel *l, const char *text)
{
	PangoAttrList *at = NULL;

	for (const char *h = strchr(text, '-'); h; h = strchr(h + 1, '-')) {
		PangoAttribute *a;

		if (h == text || !g_ascii_isalpha(h[-1]) ||
		    !g_ascii_isalpha(h[1]) ||
		    (h - 1 > text && !g_ascii_isspace(h[-2])))
			continue;
		if (!at)
			at = pango_attr_list_new();
		a = pango_attr_allow_breaks_new(FALSE);
		a->start_index = (guint)(h - 1 - text);
		a->end_index = (guint)(h + 2 - text);
		pango_attr_list_insert(at, a);
	}
	if (at) {
		gtk_label_set_attributes(l, at);
		pango_attr_list_unref(at);
	}
}

GtkWidget *pk_ui_text(const char *text, const char *classes)
{
	GtkWidget *l = gtk_label_new(text);

	gtk_label_set_xalign(GTK_LABEL(l), 0);
	gtk_label_set_line_wrap(GTK_LABEL(l), TRUE);
	gtk_label_set_line_wrap_mode(GTK_LABEL(l), PANGO_WRAP_WORD_CHAR);
	/* Without it a long text asks for all the width there is. */
	gtk_label_set_width_chars(GTK_LABEL(l), 20);
	gtk_label_set_max_width_chars(GTK_LABEL(l), 60);
	if (text)
		keep_words(GTK_LABEL(l), text);
	pk_ui_class(l, classes);
	return l;
}

GtkWidget *pk_ui_symbol(const char *icon, int size)
{
	GtkWidget *i = gtk_image_new_from_icon_name(icon, GTK_ICON_SIZE_MENU);

	gtk_image_set_pixel_size(GTK_IMAGE(i), size);
	return i;
}

GtkWidget *pk_ui_button(const char *label, const char *icon,
			const char *classes)
{
	GtkWidget *b = gtk_button_new(), *in, *l;

	pk_ui_class(b, classes);
	if (!icon || !label) {
		gtk_container_add(GTK_CONTAINER(b),
				  label ? gtk_label_new(label) :
					  pk_ui_symbol(icon, 16));
		return b;
	}
	in = pk_ui_box(GTK_ORIENTATION_HORIZONTAL, 8, NULL);
	gtk_widget_set_halign(in, GTK_ALIGN_CENTER);
	pk_ui_add(in, pk_ui_symbol(icon, 16));
	l = gtk_label_new(label);
	pk_ui_add(in, l);
	gtk_container_add(GTK_CONTAINER(b), in);
	return b;
}

GtkWidget *pk_ui_box(GtkOrientation o, int spacing, const char *classes)
{
	GtkWidget *b = gtk_box_new(o, spacing);

	pk_ui_class(b, classes);
	return b;
}

void pk_ui_add(GtkWidget *box, GtkWidget *child)
{
	gtk_box_pack_start(GTK_BOX(box), child, FALSE, FALSE, 0);
}

void pk_ui_fill(GtkWidget *box, GtkWidget *child)
{
	gtk_box_pack_start(GTK_BOX(box), child, TRUE, TRUE, 0);
}

static void drop(GtkWidget *w, gpointer data)
{
	gtk_widget_destroy(w);
}

void pk_ui_empty(GtkWidget *container)
{
	gtk_container_foreach(GTK_CONTAINER(container), drop, NULL);
}

GtkWidget *pk_ui_scroll(GtkWidget *child)
{
	GtkWidget *s = gtk_scrolled_window_new(NULL, NULL);

	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(s),
				       GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
	gtk_container_add(GTK_CONTAINER(s), child);
	return s;
}

/* ---- pictures --------------------------------------------------------------------- */

typedef struct {
	char *file, *file_cde, *name, *own;
	int size;
} Icon;

static void icon_free(gpointer p)
{
	Icon *i = p;

	g_free(i->file);
	g_free(i->file_cde);
	g_free(i->name);
	g_free(i->own);
	g_free(i);
}

static GdkPixbuf *icon_load(const Icon *i, int scale)
{
	GtkIconTheme *t = gtk_icon_theme_get_default();
	const char *file = pk_ui_cde() ? i->file_cde : i->file;
	int px = i->size * scale;
	GdkPixbuf *p = NULL;

	if (file && !*file)
		file = i->file;
	if (file && *file)
		p = gdk_pixbuf_new_from_file_at_size(file, px, px, NULL);
	if (!p && i->name && *i->name)
		p = gtk_icon_theme_load_icon_for_scale(
			t, i->name, i->size, scale, GTK_ICON_LOOKUP_FORCE_SIZE,
			NULL);
	if (!p && i->own)
		p = gdk_pixbuf_new_from_file_at_size(i->own, px, px, NULL);
	if (!p)
		p = gtk_icon_theme_load_icon_for_scale(
			t, "likeos-package", i->size, scale,
			GTK_ICON_LOOKUP_FORCE_SIZE, NULL);
	if (!p)
		p = gtk_icon_theme_load_icon_for_scale(
			t, "package-x-generic", i->size, scale,
			GTK_ICON_LOOKUP_FORCE_SIZE, NULL);
	return p;
}

static void icon_show(GtkWidget *w)
{
	const Icon *i = g_object_get_data(G_OBJECT(w), "pk-icon");
	int scale = gtk_widget_get_scale_factor(w);
	GdkPixbuf *p = icon_load(i, scale);
	cairo_surface_t *s;

	if (!p) {
		gtk_image_clear(GTK_IMAGE(w));
		return;
	}
	s = gdk_cairo_surface_create_from_pixbuf(p, scale, NULL);
	gtk_image_set_from_surface(GTK_IMAGE(w), s);
	cairo_surface_destroy(s);
	g_object_unref(p);
}

static GtkWidget *icon_new(Icon *i)
{
	GtkWidget *w = gtk_image_new();

	g_object_set_data_full(G_OBJECT(w), "pk-icon", i, icon_free);
	gtk_widget_set_size_request(w, i->size, i->size);
	gtk_widget_set_halign(w, GTK_ALIGN_CENTER);
	gtk_widget_set_valign(w, GTK_ALIGN_CENTER);
	icon_show(w);
	g_signal_connect(w, "notify::scale-factor", G_CALLBACK(icon_show),
			 NULL);
	pk_ui_follow(w, G_CALLBACK(icon_show));
	return w;
}

GtkWidget *pk_ui_icon(const struct lp_package *p, int size)
{
	Icon *i = g_new0(Icon, 1);

	i->size = size;
	i->file = g_strdup(p->icon_file);
	i->file_cde = g_strdup(p->icon_cde_file);
	i->name = g_strdup(p->icon);
	if (p->installed)
		i->own = g_strdup_printf("/Applications/%s/current/.lpkg/"
					 "metadata/icon.png", p->id);
	return icon_new(i);
}

GtkWidget *pk_ui_named_icon(const char *name, int size)
{
	Icon *i = g_new0(Icon, 1);

	i->size = size;
	i->name = g_strdup(name);
	return icon_new(i);
}

typedef struct {
	GdkPixbuf *whole;
	int width, height;
} Shot;

static void shot_free(gpointer p)
{
	Shot *s = p;

	g_object_unref(s->whole);
	g_free(s);
}

static void shot_show(GtkWidget *w)
{
	const Shot *s = g_object_get_data(G_OBJECT(w), "pk-shot");
	int scale = gtk_widget_get_scale_factor(w);
	int pw = gdk_pixbuf_get_width(s->whole);
	int ph = gdk_pixbuf_get_height(s->whole);
	double k = MIN(1.0, MIN((double)s->width * scale / pw,
				(double)s->height * scale / ph));
	GdkPixbuf *p = gdk_pixbuf_scale_simple(s->whole, MAX(1, (int)(pw * k)),
					       MAX(1, (int)(ph * k)),
					       GDK_INTERP_BILINEAR);
	cairo_surface_t *c;

	if (!p)
		return;
	c = gdk_cairo_surface_create_from_pixbuf(p, scale, NULL);
	gtk_image_set_from_surface(GTK_IMAGE(w), c);
	cairo_surface_destroy(c);
	g_object_unref(p);
}

GtkWidget *pk_ui_picture(const char *file, int width, int height)
{
	GdkPixbuf *p = file && *file ?
			       gdk_pixbuf_new_from_file(file, NULL) :
			       NULL;
	GtkWidget *w;
	Shot *s;

	if (!p)
		return NULL;
	w = gtk_image_new();
	s = g_new0(Shot, 1);
	s->whole = p;
	s->width = width;
	s->height = height;
	g_object_set_data_full(G_OBJECT(w), "pk-shot", s, shot_free);
	shot_show(w);
	g_signal_connect(w, "notify::scale-factor", G_CALLBACK(shot_show),
			 NULL);
	return w;
}

GtkWidget *pk_ui_fact(const char *what, const char *value)
{
	GtkWidget *b = pk_ui_box(GTK_ORIENTATION_VERTICAL, 1, "pk-fact");
	GtkWidget *v = pk_ui_text(value, "pk-fact-value");

	gtk_label_set_width_chars(GTK_LABEL(v), 10);
	gtk_label_set_max_width_chars(GTK_LABEL(v), 24);
	gtk_label_set_selectable(GTK_LABEL(v), TRUE);
	gtk_widget_set_can_focus(v, FALSE);
	pk_ui_add(b, pk_ui_label(what, "pk-fact-name"));
	pk_ui_add(b, v);
	return b;
}

GtkWidget *pk_ui_details(const char *text)
{
	GtkWidget *e, *l;

	if (!text || !*text)
		return NULL;
	e = gtk_expander_new("Details");
	pk_ui_class(e, "pk-details");
	l = pk_ui_text(text, "pk-details-text");
	gtk_label_set_selectable(GTK_LABEL(l), TRUE);
	gtk_widget_set_margin_top(l, 6);
	gtk_container_add(GTK_CONTAINER(e), l);
	return e;
}

GtkWidget *pk_ui_blank(PkArt art, const char *title, const char *text,
		       GtkWidget **label, GtkWidget *button)
{
	GtkWidget *v = pk_ui_box(GTK_ORIENTATION_VERTICAL, 8, "pk-empty");
	GtkWidget *l;

	pk_ui_add(v, pk_art_new(art, 200, 160));
	l = pk_ui_text(title, "pk-empty-title");
	gtk_label_set_xalign(GTK_LABEL(l), 0.5);
	gtk_label_set_justify(GTK_LABEL(l), GTK_JUSTIFY_CENTER);
	pk_ui_add(v, l);
	l = pk_ui_text(text, "pk-empty-text");
	gtk_label_set_xalign(GTK_LABEL(l), 0.5);
	gtk_label_set_justify(GTK_LABEL(l), GTK_JUSTIFY_CENTER);
	gtk_label_set_max_width_chars(GTK_LABEL(l), 52);
	pk_ui_add(v, l);
	if (label)
		*label = l;
	if (button) {
		gtk_widget_set_halign(button, GTK_ALIGN_CENTER);
		gtk_widget_set_margin_top(button, 10);
		pk_ui_add(v, button);
	}
	gtk_widget_set_valign(v, GTK_ALIGN_CENTER);
	gtk_widget_set_halign(v, GTK_ALIGN_CENTER);
	return v;
}

/* ---- dialogs -------------------------------------------------------------------------- */

typedef struct {
	PkAnswer answer;
	gpointer data;
} Asked;

void pk_dialog_close(GtkWidget *window, int response)
{
	Asked *a = g_object_steal_data(G_OBJECT(window), "pk-asked");

	if (!a)
		return;
	/* Out of the way first: the answer may open the next one. */
	gtk_widget_hide(window);
	if (a->answer)
		a->answer(response, a->data);
	g_free(a);
	gtk_widget_destroy(window);
}

static gboolean dialog_delete(GtkWidget *w, GdkEvent *e, gpointer data)
{
	pk_dialog_close(w, GTK_RESPONSE_CANCEL);
	return TRUE;
}

static gboolean dialog_key(GtkWidget *w, GdkEventKey *e, gpointer data)
{
	if (e->keyval != GDK_KEY_Escape)
		return FALSE;
	pk_dialog_close(w, GTK_RESPONSE_CANCEL);
	return TRUE;
}

void pk_dialog_new(PkDialog *d, GtkWindow *parent, const char *title,
		   GtkWidget *picture, PkAnswer answer, gpointer data)
{
	GtkWidget *all = pk_ui_box(GTK_ORIENTATION_VERTICAL, 0, NULL);
	GtkWidget *top = pk_ui_box(GTK_ORIENTATION_HORIZONTAL, 18,
				   "pk-dialog-body");
	Asked *a = g_new0(Asked, 1);
	GtkWidget *w = gtk_window_new(GTK_WINDOW_TOPLEVEL);

	a->answer = answer;
	a->data = data;
	g_object_set_data_full(G_OBJECT(w), "pk-asked", a, g_free);
	pk_ui_class(w, "st-window pk-window pk-dialog");
	/* The question itself is written inside. */
	gtk_window_set_title(GTK_WINDOW(w), g_get_application_name());
	gtk_window_set_type_hint(GTK_WINDOW(w), GDK_WINDOW_TYPE_HINT_DIALOG);
	gtk_window_set_transient_for(GTK_WINDOW(w), parent);
	gtk_window_set_destroy_with_parent(GTK_WINDOW(w), TRUE);
	gtk_window_set_modal(GTK_WINDOW(w), TRUE);
	gtk_window_set_position(GTK_WINDOW(w), GTK_WIN_POS_CENTER_ON_PARENT);
	gtk_window_set_resizable(GTK_WINDOW(w), FALSE);
	gtk_window_set_skip_taskbar_hint(GTK_WINDOW(w), TRUE);
	g_signal_connect(w, "delete-event", G_CALLBACK(dialog_delete), NULL);
	g_signal_connect(w, "key-press-event", G_CALLBACK(dialog_key), NULL);

	gtk_widget_set_valign(picture, GTK_ALIGN_START);
	pk_ui_add(top, picture);
	d->window = w;
	d->body = pk_ui_box(GTK_ORIENTATION_VERTICAL, 10, NULL);
	gtk_widget_set_size_request(d->body, 380, -1);
	pk_ui_add(d->body, pk_ui_text(title, "pk-dialog-title"));
	pk_ui_fill(top, d->body);
	pk_ui_fill(all, top);
	d->buttons = pk_ui_box(GTK_ORIENTATION_HORIZONTAL, 8, "st-footer");
	gtk_box_pack_end(GTK_BOX(all), d->buttons, FALSE, FALSE, 0);
	gtk_container_add(GTK_CONTAINER(w), all);
}

static void dialog_clicked(GtkWidget *b, gpointer data)
{
	pk_dialog_close(gtk_widget_get_toplevel(b), GPOINTER_TO_INT(data));
}

/* The first one made is the rightmost. */
GtkWidget *pk_dialog_button(PkDialog *d, const char *label,
			    const char *classes, int response)
{
	GtkWidget *b = pk_ui_button(label, NULL, classes);

	pk_ui_class(b, "st-footer-button");
	gtk_box_pack_end(GTK_BOX(d->buttons), b, FALSE, FALSE, 0);
	if (response != GTK_RESPONSE_NONE)
		g_signal_connect(b, "clicked", G_CALLBACK(dialog_clicked),
				 GINT_TO_POINTER(response));
	return b;
}

void pk_dialog_error(GtkWindow *parent, const char *title, const PkError *e)
{
	PkDialog d;
	GtkWidget *b, *more = pk_ui_details(e->detail);

	pk_dialog_new(&d, parent, title, pk_art_new(PK_ART_FAIL, 48, 48),
		      NULL, NULL);
	pk_ui_add(d.body, pk_ui_text(e->text, NULL));
	if (more)
		pk_ui_add(d.body, more);
	b = pk_dialog_button(&d, "Close", "suggested-action",
			     GTK_RESPONSE_CANCEL);
	gtk_widget_show_all(d.window);
	gtk_widget_grab_focus(b);
}

void pk_dialog_stop(GtkWindow *parent, PkAnswer answer, gpointer data)
{
	PkDialog d;
	GtkWidget *b;

	pk_dialog_new(&d, parent, "Stop now?", pk_art_new(PK_ART_ASK, 48, 48),
		      answer, data);
	pk_ui_add(d.body, pk_ui_text("It is not finished yet.  When it is "
				     "stopped now, nothing is changed on this "
				     "computer.", NULL));
	b = pk_dialog_button(&d, "Go on", "suggested-action",
			     GTK_RESPONSE_CANCEL);
	pk_dialog_button(&d, "Stop", NULL, GTK_RESPONSE_OK);
	gtk_widget_show_all(d.window);
	gtk_widget_grab_focus(b);
}

/* ---- starting programs --------------------------------------------------------------------- */

static GDesktopAppInfo *entry_of(const struct lp_package *p)
{
	GDesktopAppInfo *a;
	char *file;

	if (!p->installed || !p->desktop_entry || !*p->desktop_entry ||
	    strchr(p->desktop_entry, '/'))
		return NULL;
	file = g_build_filename("/usr/share/applications", p->desktop_entry,
				NULL);
	a = g_desktop_app_info_new_from_filename(file);
	g_free(file);
	return a;
}

gboolean pk_ui_can_open(const struct lp_package *p)
{
	/* The file may come a moment after the news of it. */
	return p->installed && p->desktop_entry && *p->desktop_entry;
}

static gboolean launch(GtkWidget *w, GAppInfo *a, GError **error)
{
	GdkAppLaunchContext *c =
		gdk_display_get_app_launch_context(gtk_widget_get_display(w));
	gboolean ok;

	gdk_app_launch_context_set_timestamp(c, gtk_get_current_event_time());
	ok = g_app_info_launch(a, NULL, G_APP_LAUNCH_CONTEXT(c), error);
	g_object_unref(c);
	return ok;
}

gboolean pk_ui_open(GtkWidget *w, const struct lp_package *p, GError **error)
{
	GDesktopAppInfo *a = entry_of(p);
	gboolean ok;

	if (!a) {
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
			    "There is no entry %s in /usr/share/applications.",
			    p->desktop_entry);
		return FALSE;
	}
	ok = launch(w, G_APP_INFO(a), error);
	g_object_unref(a);
	return ok;
}

void pk_ui_run(GtkWidget *w, const char *program)
{
	GAppInfo *a = g_app_info_create_from_commandline(
		program, NULL, G_APP_INFO_CREATE_NONE, NULL);

	if (!a)
		return;
	if (!launch(w, a, NULL))
		gtk_widget_error_bell(w);
	g_object_unref(a);
}

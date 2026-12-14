// LikeOS Archiver: what its windows share.
//
// Copyright (C) 2026 The LikeOS Project

#include "archiver/ar-ui.h"
#include "ui/ex-style.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

/* The width of a question's text column, as Explorer's. */
#define AR_ASK_WIDTH 460

static int holds;
static int exit_status;

void ar_ui_init(void)
{
	ex_style_init();
	gtk_window_set_default_icon_name(AR_APP_ICON);
}

void ar_ui_hold(void)
{
	holds++;
}

void ar_ui_release(void)
{
	if (--holds <= 0)
		gtk_main_quit();
}

void ar_ui_set_status(int status)
{
	if (status > exit_status)
		exit_status = status;
}

int ar_ui_status(void)
{
	return exit_status;
}

/* ---- form dialogs ------------------------------------------------------------ */

GtkWidget *ar_ui_form_new(GtkWindow *parent, const char *window_title,
			  GIcon *icon, const char *title, const char *subtitle,
			  GtkWidget **page)
{
	GtkWidget *d = gtk_dialog_new_with_buttons(window_title, parent,
						   parent ? GTK_DIALOG_DESTROY_WITH_PARENT : 0,
						   NULL, NULL);
	GtkWidget *area = gtk_dialog_get_content_area(GTK_DIALOG(d));
	GtkWidget *head = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 14);
	GtkWidget *col = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
	GtkWidget *img = icon ? gtk_image_new_from_gicon(icon, GTK_ICON_SIZE_DIALOG) :
				gtk_image_new_from_icon_name(AR_APP_ICON,
							     GTK_ICON_SIZE_DIALOG);
	GtkWidget *t = gtk_label_new(title);
	GtkWidget *sub = gtk_label_new(subtitle ? subtitle : "");

	ex_style_add(d, "ex-properties");
	ex_style_add(d, "ar-dialog");
	gtk_box_set_spacing(GTK_BOX(area), 0);
	gtk_image_set_pixel_size(GTK_IMAGE(img), 40);
	gtk_widget_set_valign(img, GTK_ALIGN_CENTER);
	gtk_label_set_xalign(GTK_LABEL(t), 0);
	gtk_label_set_ellipsize(GTK_LABEL(t), PANGO_ELLIPSIZE_MIDDLE);
	gtk_label_set_max_width_chars(GTK_LABEL(t), 48);
	ex_style_add(t, "ex-props-title");
	gtk_label_set_xalign(GTK_LABEL(sub), 0);
	gtk_label_set_ellipsize(GTK_LABEL(sub), PANGO_ELLIPSIZE_END);
	ex_style_add(sub, EX_CLASS_DIM);
	gtk_box_pack_start(GTK_BOX(col), t, FALSE, FALSE, 0);
	gtk_box_pack_start(GTK_BOX(col), sub, FALSE, FALSE, 0);
	gtk_widget_set_valign(col, GTK_ALIGN_CENTER);
	gtk_box_pack_start(GTK_BOX(head), img, FALSE, FALSE, 0);
	gtk_box_pack_start(GTK_BOX(head), col, TRUE, TRUE, 0);
	ex_style_add(head, "ex-props-header");
	gtk_box_pack_start(GTK_BOX(area), head, FALSE, FALSE, 0);
	g_object_set_data(G_OBJECT(d), "ar-subtitle", sub);
	g_object_set_data(G_OBJECT(d), "ar-title", t);
	g_object_set_data(G_OBJECT(d), "ar-icon", img);
	/* A window of its own (no parent): listed in the taskbar. */
	if (!parent)
		gtk_window_set_type_hint(GTK_WINDOW(d), GDK_WINDOW_TYPE_HINT_NORMAL);
	gtk_window_set_position(GTK_WINDOW(d), parent ? GTK_WIN_POS_CENTER_ON_PARENT :
							GTK_WIN_POS_CENTER);

	*page = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	ex_style_add(*page, "ex-props-page");
	gtk_box_pack_start(GTK_BOX(area), *page, TRUE, TRUE, 0);
	ex_style_fixed_dialog(d);
	return d;
}

void ar_ui_form_set_subtitle(GtkWidget *dialog, const char *subtitle)
{
	GtkWidget *l = g_object_get_data(G_OBJECT(dialog), "ar-subtitle");

	if (l)
		gtk_label_set_text(GTK_LABEL(l), subtitle);
}

GtkWidget *ar_ui_card(GtkWidget *page, const char *heading)
{
	GtkWidget *c = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	GtkWidget *grid = gtk_grid_new();

	if (heading) {
		GtkWidget *h = gtk_label_new(heading);

		gtk_label_set_xalign(GTK_LABEL(h), 0);
		ex_style_add(h, "ex-settings-heading");
		gtk_box_pack_start(GTK_BOX(page), h, FALSE, FALSE, 0);
		g_object_set_data(G_OBJECT(grid), "ar-heading", h);
	}
	g_object_set_data(G_OBJECT(grid), "ar-card", c);
	gtk_grid_set_row_spacing(GTK_GRID(grid), 10);
	gtk_grid_set_column_spacing(GTK_GRID(grid), 16);
	ex_style_add(c, "ex-props-card");
	gtk_box_pack_start(GTK_BOX(c), grid, FALSE, FALSE, 0);
	gtk_box_pack_start(GTK_BOX(page), c, FALSE, FALSE, 0);
	return grid;
}

GtkWidget *ar_ui_row(GtkWidget *grid, int *row, const char *mnemonic,
		     GtkWidget *value)
{
	GtkWidget *l = gtk_label_new_with_mnemonic(mnemonic);

	gtk_label_set_xalign(GTK_LABEL(l), 0);
	gtk_label_set_mnemonic_widget(GTK_LABEL(l), value);
	ex_style_add(l, "ex-props-key");
	gtk_widget_set_valign(l, GTK_ALIGN_CENTER);
	gtk_widget_set_hexpand(value, TRUE);
	gtk_grid_attach(GTK_GRID(grid), l, 0, *row, 1, 1);
	gtk_grid_attach(GTK_GRID(grid), value, 1, *row, 1, 1);
	(*row)++;
	return l;
}

void ar_ui_row_wide(GtkWidget *grid, int *row, GtkWidget *w)
{
	gtk_grid_attach(GTK_GRID(grid), w, 0, *row, 2, 1);
	(*row)++;
}

static void reveal_toggled(GtkEntry *e, GtkEntryIconPosition pos, GdkEvent *ev,
			   gpointer data)
{
	gboolean shown = !gtk_entry_get_visibility(e);

	gtk_entry_set_visibility(e, shown);
	gtk_entry_set_icon_from_icon_name(e, GTK_ENTRY_ICON_SECONDARY,
					  shown ? "likeos-hide-symbolic" :
						  "likeos-show-symbolic");
	gtk_entry_set_icon_tooltip_text(e, GTK_ENTRY_ICON_SECONDARY,
					shown ? "Hide the password" :
						"Show the password");
}

GtkWidget *ar_ui_password_entry(void)
{
	GtkWidget *e = gtk_entry_new();

	gtk_entry_set_visibility(GTK_ENTRY(e), FALSE);
	gtk_entry_set_input_purpose(GTK_ENTRY(e), GTK_INPUT_PURPOSE_PASSWORD);
	gtk_entry_set_icon_from_icon_name(GTK_ENTRY(e), GTK_ENTRY_ICON_SECONDARY,
					  "likeos-show-symbolic");
	gtk_entry_set_icon_tooltip_text(GTK_ENTRY(e), GTK_ENTRY_ICON_SECONDARY,
					"Show the password");
	gtk_entry_set_icon_activatable(GTK_ENTRY(e), GTK_ENTRY_ICON_SECONDARY, TRUE);
	g_signal_connect(e, "icon-press", G_CALLBACK(reveal_toggled), NULL);
	ex_style_add(e, "ar-password");
	return e;
}

/* ---- questions -------------------------------------------------------------- */

static GtkWidget *label(const char *text, const char *klass, gboolean wrap)
{
	GtkWidget *l = gtk_label_new(text);

	gtk_label_set_xalign(GTK_LABEL(l), 0);
	if (wrap) {
		gtk_label_set_line_wrap(GTK_LABEL(l), TRUE);
		gtk_label_set_line_wrap_mode(GTK_LABEL(l), PANGO_WRAP_WORD_CHAR);
		gtk_label_set_max_width_chars(GTK_LABEL(l), 52);
	}
	if (klass)
		ex_style_add(l, klass);
	return l;
}

static const char *badge_icon(ArBadge b)
{
	switch (b) {
	case AR_BADGE_WARNING:
	case AR_BADGE_ERROR:
		return "likeos-warning-symbolic";
	case AR_BADGE_QUESTION:
		return "likeos-help-symbolic";
	case AR_BADGE_LOCK:
		return "likeos-lock-symbolic";
	default:
		return "likeos-info-symbolic";
	}
}

typedef struct {
	GtkWidget *dialog, *box, *col, *footer;
} Ask;

static gboolean placed(GtkWindow *w)
{
	GdkWindow *g = w ? gtk_widget_get_window(GTK_WIDGET(w)) : NULL;

	return g && gdk_window_is_viewable(g);
}

static void ask_new(Ask *a, GtkWindow *parent, ArBadge badge, const char *title,
		    const char *instruction)
{
	GtkWidget *body = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
	GtkWidget *b = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
	GtkWidget *img = gtk_image_new_from_icon_name(badge_icon(badge),
						      GTK_ICON_SIZE_LARGE_TOOLBAR);

	a->dialog = gtk_dialog_new_with_buttons(title, parent,
						GTK_DIALOG_MODAL |
							(parent ? GTK_DIALOG_DESTROY_WITH_PARENT : 0),
						NULL, NULL);
	ex_style_add(a->dialog, "ex-ask");
	ex_style_add(a->dialog, "ar-dialog");
	gtk_window_set_position(GTK_WINDOW(a->dialog),
				placed(parent) ? GTK_WIN_POS_CENTER_ON_PARENT :
						 GTK_WIN_POS_CENTER);
	gtk_box_set_spacing(GTK_BOX(gtk_dialog_get_content_area(GTK_DIALOG(a->dialog))),
			    0);
	ex_style_fixed_dialog(a->dialog);
	a->box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	a->col = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	ex_style_add(body, "ex-ask-body");
	gtk_widget_set_size_request(body, AR_ASK_WIDTH, -1);
	gtk_image_set_pixel_size(GTK_IMAGE(img), 20);
	gtk_box_pack_start(GTK_BOX(b), img, TRUE, TRUE, 0);
	gtk_widget_set_size_request(b, 40, 40);
	gtk_widget_set_valign(b, GTK_ALIGN_START);
	ex_style_add(b, "ex-ask-badge");
	if (badge == AR_BADGE_WARNING || badge == AR_BADGE_ERROR)
		ex_style_add(b, "warning");
	gtk_box_pack_start(GTK_BOX(body), b, FALSE, FALSE, 0);
	gtk_box_pack_start(GTK_BOX(a->col),
			   label(instruction, "ex-ask-instruction", TRUE), FALSE,
			   FALSE, 0);
	gtk_box_pack_start(GTK_BOX(body), a->col, TRUE, TRUE, 0);
	gtk_box_pack_start(GTK_BOX(a->box), body, FALSE, FALSE, 0);
	a->footer = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	ex_style_add(a->footer, "ex-ask-footer");
}

static void ask_text(Ask *a, const char *text)
{
	if (text && *text)
		gtk_box_pack_start(GTK_BOX(a->col), label(text, "ex-ask-text", TRUE),
				   FALSE, FALSE, 0);
}

static void answer(GtkButton *b, GtkDialog *d)
{
	gtk_dialog_response(d, GPOINTER_TO_INT(g_object_get_data(G_OBJECT(b),
								 "ar-response")));
}

/* Buttons from the right: the first packed is the rightmost. */
static GtkWidget *ask_button(Ask *a, const char *mnemonic, int response)
{
	GtkWidget *b = gtk_button_new_with_mnemonic(mnemonic);

	g_object_set_data(G_OBJECT(b), "ar-response", GINT_TO_POINTER(response));
	g_signal_connect(b, "clicked", G_CALLBACK(answer), a->dialog);
	gtk_box_pack_end(GTK_BOX(a->footer), b, FALSE, FALSE, 0);
	return b;
}

static void ask_finish(Ask *a, GtkWidget *dflt)
{
	gtk_box_pack_end(GTK_BOX(a->box), a->footer, FALSE, FALSE, 0);
	gtk_container_add(GTK_CONTAINER(gtk_dialog_get_content_area(
				  GTK_DIALOG(a->dialog))),
			  a->box);
	gtk_widget_show_all(a->box);
	if (dflt) {
		ex_style_add(dflt, "suggested-action");
		gtk_widget_set_can_default(dflt, TRUE);
		gtk_widget_grab_default(dflt);
		gtk_widget_grab_focus(dflt);
	}
}

int ar_ui_message(GtkWindow *parent, ArBadge badge, const char *title,
		  const char *instruction, const char *text,
		  const char *details, ...)
{
	Ask a;
	va_list ap;
	GPtrArray *buttons = g_ptr_array_new();
	GtkWidget *dflt = NULL;
	const char *m;
	int r;

	ask_new(&a, parent, badge, title, instruction);
	ask_text(&a, text);
	if (details && *details) {
		GtkWidget *exp = gtk_expander_new_with_mnemonic("_Details");
		GtkWidget *sw = gtk_scrolled_window_new(NULL, NULL);
		GtkWidget *l = label(details, "ar-details", TRUE);

		gtk_label_set_selectable(GTK_LABEL(l), TRUE);
		gtk_widget_set_valign(l, GTK_ALIGN_START);
		gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(sw),
					       GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
		gtk_scrolled_window_set_max_content_height(GTK_SCROLLED_WINDOW(sw), 180);
		gtk_scrolled_window_set_propagate_natural_height(GTK_SCROLLED_WINDOW(sw),
								 TRUE);
		gtk_container_add(GTK_CONTAINER(sw), l);
		gtk_container_add(GTK_CONTAINER(exp), sw);
		ex_style_add(exp, "ar-details-expander");
		gtk_box_pack_start(GTK_BOX(a.col), exp, FALSE, FALSE, 0);
	}
	va_start(ap, details);
	while ((m = va_arg(ap, const char *))) {
		int resp = va_arg(ap, int);
		GtkWidget *b = ask_button(&a, m, resp);

		g_ptr_array_add(buttons, b);
		if (!dflt)
			dflt = b;
	}
	va_end(ap);
	ask_finish(&a, dflt);
	r = gtk_dialog_run(GTK_DIALOG(a.dialog));
	gtk_widget_destroy(a.dialog);
	g_ptr_array_unref(buttons);
	return r;
}

void ar_ui_error(GtkWindow *parent, const char *instruction, const char *text)
{
	ar_ui_message(parent, AR_BADGE_ERROR, "LikeOS Archiver", instruction, text,
		      NULL, "_Close", GTK_RESPONSE_CLOSE, NULL);
}

static void pw_changed(GtkEditable *e, GtkWidget *ok)
{
	gtk_widget_set_sensitive(ok, *gtk_entry_get_text(GTK_ENTRY(e)) != 0);
}

char *ar_ui_ask_password(GtkWindow *parent, const char *archive,
			 const char *entry, gboolean wrong)
{
	Ask a;
	char *base = g_path_get_basename(archive);
	char *text;
	GtkWidget *e, *ok;
	char *pw = NULL;

	ar_ui_trace("password for %s%s%s", base, entry ? ": " : "", entry ? entry : "");

	ask_new(&a, parent, wrong ? AR_BADGE_WARNING : AR_BADGE_LOCK,
		"Enter password",
		wrong ? "The password is not correct" : "Enter the password");
	if (entry)
		text = g_markup_printf_escaped("“%s” in %s is encrypted.%s", entry, base,
					       wrong ? " Try again." : "");
	else
		text = g_markup_printf_escaped("%s is protected with a password.%s", base,
					       wrong ? " Try again." : "");
	{
		GtkWidget *l = label(NULL, "ex-ask-text", TRUE);

		gtk_label_set_markup(GTK_LABEL(l), text);
		gtk_box_pack_start(GTK_BOX(a.col), l, FALSE, FALSE, 0);
	}
	e = ar_ui_password_entry();
	gtk_entry_set_activates_default(GTK_ENTRY(e), TRUE);
	gtk_entry_set_placeholder_text(GTK_ENTRY(e), "Password");
	gtk_box_pack_start(GTK_BOX(a.col), e, FALSE, FALSE, 0);
	ok = ask_button(&a, "_OK", GTK_RESPONSE_OK);
	ask_button(&a, "_Cancel", GTK_RESPONSE_CANCEL);
	ask_finish(&a, ok);
	gtk_widget_set_sensitive(ok, FALSE);
	g_signal_connect(e, "changed", G_CALLBACK(pw_changed), ok);
	gtk_widget_grab_focus(e);
	if (gtk_dialog_run(GTK_DIALOG(a.dialog)) == GTK_RESPONSE_OK)
		pw = g_strdup(gtk_entry_get_text(GTK_ENTRY(e)));
	gtk_widget_destroy(a.dialog);
	g_free(text);
	g_free(base);
	return pw;
}

/* One side of a name taken: its picture, size and date. */
static GtkWidget *side(const char *title, const char *name, guint64 size,
		       gint64 mtime)
{
	GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
	GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
	GtkWidget *col = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
	GIcon *icon = ar_ui_icon_for_name(name, FALSE);
	GtkWidget *img = gtk_image_new_from_gicon(icon, GTK_ICON_SIZE_DND);
	char *sz = ar_ui_size(size);
	char *when = NULL, *facts;

	if (mtime >= 0) {
		GDateTime *dt = g_date_time_new_from_unix_local(mtime);

		when = dt ? g_date_time_format(dt, "%x %H:%M") : NULL;
		if (dt)
			g_date_time_unref(dt);
	}
	facts = when ? g_strdup_printf("%s · modified %s", sz, when) : g_strdup(sz);
	gtk_image_set_pixel_size(GTK_IMAGE(img), 32);
	ex_style_add(box, "ex-ask-side");
	gtk_box_pack_start(GTK_BOX(box), label(title, "ex-ask-side-title", FALSE),
			   FALSE, FALSE, 0);
	gtk_box_pack_start(GTK_BOX(row), img, FALSE, FALSE, 0);
	{
		GtkWidget *n = label(name, "ex-ask-item-name", FALSE);

		gtk_label_set_ellipsize(GTK_LABEL(n), PANGO_ELLIPSIZE_MIDDLE);
		gtk_box_pack_start(GTK_BOX(col), n, FALSE, FALSE, 0);
	}
	gtk_box_pack_start(GTK_BOX(col), label(facts, "ex-ask-item-detail", FALSE),
			   FALSE, FALSE, 0);
	gtk_box_pack_start(GTK_BOX(row), col, TRUE, TRUE, 0);
	ex_style_add(row, "ex-ask-item");
	gtk_box_pack_start(GTK_BOX(box), row, FALSE, FALSE, 0);
	g_object_unref(icon);
	g_free(sz);
	g_free(when);
	g_free(facts);
	return box;
}

ArAnswer ar_ui_ask_conflict(GtkWindow *parent, const ArConflict *c)
{
	Ask a;
	char *name = g_path_get_basename(c->path);
	char *dir = g_path_get_dirname(c->path);
	char *where = ar_ui_display_path(dir);
	char *instr = g_strdup_printf("Replace “%s”?", name);
	char *text = g_strdup_printf("The folder %s already has a file of this name.",
				     where);
	GtkWidget *sides = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
	GtkWidget *yes;
	int r;

	ask_new(&a, parent, AR_BADGE_QUESTION, "Confirm file replace", instr);
	ask_text(&a, text);
	ex_style_add(sides, "ex-ask-sides");
	gtk_box_pack_start(GTK_BOX(sides),
			   side("THE FILE THERE NOW", name, c->old_size, c->old_mtime),
			   FALSE, FALSE, 0);
	gtk_box_pack_start(GTK_BOX(sides),
			   side("THE FILE FROM THE ARCHIVE", name, c->new_size,
				c->new_mtime),
			   FALSE, FALSE, 0);
	gtk_box_pack_start(GTK_BOX(a.col), sides, FALSE, FALSE, 0);
	ask_button(&a, "Cancel", AR_ANSWER_CANCEL);
	ask_button(&a, "_Rename", AR_ANSWER_RENAME);
	ask_button(&a, "N_o to all", AR_ANSWER_NO_ALL);
	ask_button(&a, "_No", AR_ANSWER_NO);
	ask_button(&a, "Yes to _all", AR_ANSWER_YES_ALL);
	yes = ask_button(&a, "_Yes", AR_ANSWER_YES);
	/* Six answers: narrower buttons keep the window its usual width. */
	ex_style_add(a.footer, "ar-compact");
	gtk_box_set_spacing(GTK_BOX(a.footer), 6);
	ask_finish(&a, yes);
	r = gtk_dialog_run(GTK_DIALOG(a.dialog));
	gtk_widget_destroy(a.dialog);
	g_free(name);
	g_free(dir);
	g_free(where);
	g_free(instr);
	g_free(text);
	return r < 0 ? AR_ANSWER_CANCEL : (ArAnswer)r;
}

/* How long a question waits for its window to be placed: 1 s at most. */
#define AR_PLACE_STEP_MS 50
#define AR_PLACE_TRIES 20

/* ---- from a job's thread ----------------------------------------------------------- */

typedef struct {
	GMutex lock;
	GCond cond;
	gboolean done;
	GtkWindow *parent;
	ArUiParentFn parent_fn; /* picks the parent on the main thread */
	gpointer parent_data;
	const char *archive, *entry;
	gboolean wrong;
	const ArConflict *conflict;
	char *password;
	ArAnswer answer;
	guint tries;
} Wait;

static gboolean ask_on_main(gpointer data)
{
	Wait *w = data;

	if (w->parent_fn) {
		w->parent = w->parent_fn(w->parent_data);
		w->parent_fn = NULL;
	}
	/* A window shown a moment ago (the progress window as the job starts)
	 * has no place on the screen until the window manager gave it one:
	 * the question would be centred on nothing.  Wait for it a little. */
	if (w->parent && gtk_widget_get_visible(GTK_WIDGET(w->parent)) &&
	    !placed(w->parent) && w->tries++ < AR_PLACE_TRIES) {
		g_timeout_add(AR_PLACE_STEP_MS, ask_on_main, w);
		return G_SOURCE_REMOVE;
	}
	if (w->conflict)
		w->answer = ar_ui_ask_conflict(w->parent, w->conflict);
	else
		w->password = ar_ui_ask_password(w->parent, w->archive, w->entry,
						 w->wrong);
	g_mutex_lock(&w->lock);
	w->done = TRUE;
	g_cond_signal(&w->cond);
	g_mutex_unlock(&w->lock);
	return G_SOURCE_REMOVE;
}

static void wait_for(Wait *w)
{
	g_mutex_init(&w->lock);
	g_cond_init(&w->cond);
	g_main_context_invoke_full(NULL, G_PRIORITY_DEFAULT, ask_on_main, w, NULL);
	g_mutex_lock(&w->lock);
	while (!w->done)
		g_cond_wait(&w->cond, &w->lock);
	g_mutex_unlock(&w->lock);
	g_mutex_clear(&w->lock);
	g_cond_clear(&w->cond);
}

char *ar_ui_ask_password_wait(GtkWindow *parent, const char *archive,
			      const char *entry, gboolean wrong)
{
	Wait w = { .parent = parent, .archive = archive, .entry = entry,
		   .wrong = wrong };

	wait_for(&w);
	return w.password;
}

ArAnswer ar_ui_ask_conflict_wait(GtkWindow *parent, const ArConflict *c)
{
	Wait w = { .parent = parent, .conflict = c };

	wait_for(&w);
	return w.answer;
}

char *ar_ui_ask_password_wait_over(ArUiParentFn fn, gpointer data,
				   const char *archive, const char *entry,
				   gboolean wrong)
{
	Wait w = { .parent_fn = fn, .parent_data = data, .archive = archive,
		   .entry = entry, .wrong = wrong };

	wait_for(&w);
	return w.password;
}

ArAnswer ar_ui_ask_conflict_wait_over(ArUiParentFn fn, gpointer data,
				      const ArConflict *c)
{
	Wait w = { .parent_fn = fn, .parent_data = data, .conflict = c };

	wait_for(&w);
	return w.answer;
}

/* ---- small things ----------------------------------------------------------- */

char *ar_ui_size(guint64 bytes)
{
	if (bytes < 1000)
		return g_strdup_printf("%" G_GUINT64_FORMAT " bytes", bytes);
	return g_format_size(bytes);
}

char *ar_ui_duration(gint64 s)
{
	if (s < 0)
		s = 0;
	return g_strdup_printf("%02" G_GINT64_FORMAT ":%02" G_GINT64_FORMAT
			       ":%02" G_GINT64_FORMAT,
			       s / 3600, (s / 60) % 60, s % 60);
}

GIcon *ar_ui_icon_for_name(const char *name, gboolean dir)
{
	char *type;
	GIcon *icon;

	if (dir)
		return g_themed_icon_new_with_default_fallbacks("folder");
	type = g_content_type_guess(name, NULL, 0, NULL);
	icon = g_content_type_get_icon(type);
	g_free(type);
	return icon;
}

char *ar_ui_display_path(const char *path)
{
	const char *home = g_get_home_dir();
	gsize n = home ? strlen(home) : 0;

	if (n > 1 && !strncmp(path, home, n) && (path[n] == '/' || !path[n]))
		return g_strconcat("~", path + n, NULL);
	return g_strdup(path);
}

void ar_ui_trace(const char *fmt, ...)
{
	static int on = -1;
	va_list ap;

	if (on < 0)
		on = g_getenv("AR_TRACE") != NULL;
	if (!on)
		return;
	va_start(ap, fmt);
	fputs("archiver: ", stderr);
	vfprintf(stderr, fmt, ap);
	fputc('\n', stderr);
	va_end(ap);
}

void ar_ui_open_path(GtkWindow *parent, const char *path)
{
	ar_ui_trace("open %s", path);
	char *uri = g_filename_to_uri(path, NULL, NULL);
	GError *e = NULL;

	if (uri && !g_app_info_launch_default_for_uri(uri, NULL, &e)) {
		ar_ui_error(parent, "It cannot be opened", e->message);
		g_error_free(e);
	}
	g_free(uri);
}

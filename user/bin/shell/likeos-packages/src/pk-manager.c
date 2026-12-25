// LikeOS -- LikeOS Application Manager: what is installed, and its updates.
//
//   likeos-application-manager              the installed applications
//   likeos-application-manager --updates    the updates
//
// Uninstalling first says what goes and what stays, and why; an update can
// be taken back as long as the version before it is kept.  One change is
// made at a time; it is followed at the bottom of the window, whose lists
// stay usable.  Changes are made by the package service; this program runs
// as the user and only asks for them.
//
// Copyright (C) 2026 The LikeOS Project

#include <string.h>

#include "pk-art.h"
#include "pk-job.h"
#include "pk-store.h"
#include "pk-ui.h"

#define APP_ID "net.likeos.ApplicationManager"
#define TITLE "LikeOS Application Manager"
#define ICON "likeos-application-manager"
#define INSTALLER "likeos-package-installer"

typedef struct {
	GtkApplication *app;
	GtkWidget *win;
	PkStore *store;
	GtkWidget *pages, *tab[2];

	GtkWidget *installed, *installed_panes, *sum;
	GtkWidget *updates, *updates_panes, *update_head, *checked, *check;
	GtkWidget *check_spinner, *update_all, *update_error, *none_text;
	char *open_id;		/* the one whose details are open */

	/* the bottom line */
	GtkWidget *foot, *what, *state, *bar, *cancel;
	gboolean closing;

	/* a removal or an undoing that is being asked about */
	char *asked_id;
	enum lpc_operation asked_op;
	struct lpc_plan *plan;
} App;

static void start(App *a, enum lpc_operation op, const char *id,
		  struct lpc_plan *plan);

/* ---- the bottom line --------------------------------------------------------------- */

static void say(App *a, const char *text, gboolean ok)
{
	GtkStyleContext *c = gtk_widget_get_style_context(a->what);

	gtk_label_set_text(GTK_LABEL(a->what), text);
	if (ok)
		gtk_style_context_add_class(c, "st-status-ok");
	else
		gtk_style_context_remove_class(c, "st-status-ok");
}

static void show_busy(App *a, gboolean busy)
{
	gtk_widget_set_visible(a->state, busy);
	gtk_widget_set_visible(a->bar, busy);
	gtk_widget_set_visible(a->cancel, busy);
	gtk_widget_set_visible(a->sum, !busy);
}

/* ---- rows ------------------------------------------------------------------------------- */

static const struct lp_package *package_of(App *a, GtkWidget *w)
{
	return pk_store_find(a->store,
			     g_object_get_data(G_OBJECT(w), "pk-id"));
}

static GtkWidget *id_button(App *a, const struct lp_package *p,
			    const char *label, const char *classes,
			    GCallback fn)
{
	GtkWidget *b = pk_ui_button(label, NULL, classes);
	char *name = g_strdup_printf("%s %s", label, p->name);

	atk_object_set_name(gtk_widget_get_accessible(b), name);
	g_free(name);
	gtk_widget_set_valign(b, GTK_ALIGN_CENTER);
	g_object_set_data_full(G_OBJECT(b), "pk-id", g_strdup(p->id), g_free);
	g_signal_connect(b, "clicked", fn, a);
	return b;
}

static void on_open(GtkWidget *w, gpointer data)
{
	App *a = data;
	const struct lp_package *p = package_of(a, w);
	GError *err = NULL;
	PkError e = { 0 };

	if (!p || pk_ui_open(w, p, &err))
		return;
	e.text = g_strdup("The application did not start.");
	e.detail = err ? g_strdup(err->message) : NULL;
	pk_dialog_error(GTK_WINDOW(a->win), "It could not be opened", &e);
	pk_error_clear(&e);
	g_clear_error(&err);
}

static void on_update(GtkWidget *w, gpointer data)
{
	App *a = data;
	const struct lp_package *p = package_of(a, w);

	if (p)
		start(a, LPC_UPDATE, p->id, NULL);
}

static void ask(App *a, const char *id, enum lpc_operation op);

static void on_uninstall(GtkWidget *w, gpointer data)
{
	ask(data, g_object_get_data(G_OBJECT(w), "pk-id"), LPC_REMOVE);
}

static void on_undo(GtkWidget *w, gpointer data)
{
	ask(data, g_object_get_data(G_OBJECT(w), "pk-id"), LPC_ROLLBACK);
}

/* "2.16.2 · 4.7 MB · installed 14 November 2026" */
static char *row_line(const struct lp_package *p)
{
	gint64 now = g_get_real_time() / G_USEC_PER_SEC;
	char *v = pk_version_short(p->installed_version);
	char *s = pk_size(p->installed_size);
	char *d = pk_date(p->install_date, now), *line;

	/* "Today" in the middle of a line. */
	d[0] = g_ascii_tolower(d[0]);
	line = g_strdup_printf("Version %s \xc2\xb7 %s%s%s", v, s,
			       *d ? " \xc2\xb7 installed " : "", d);
	g_free(v);
	g_free(s);
	g_free(d);
	return line;
}

static GtkWidget *row_text(const struct lp_package *p, const char *line)
{
	GtkWidget *v = pk_ui_box(GTK_ORIENTATION_VERTICAL, 2, NULL);

	pk_ui_add(v, pk_ui_label(p->name, "pk-row-name"));
	pk_ui_add(v, pk_ui_label(line, "st-row-detail"));
	gtk_widget_set_valign(v, GTK_ALIGN_CENTER);
	return v;
}

static GtkWidget *details_new(App *a, const struct lp_package *p)
{
	GtkWidget *v = pk_ui_box(GTK_ORIENTATION_VERTICAL, 10, "pk-more");
	GtkWidget *g = gtk_grid_new(), *row, *l;
	GPtrArray *libs = g_ptr_array_new_with_free_func(g_free);
	const char *facts[6][2];
	char *needs, *previous = NULL, *para;
	guint n = 0;

	para = g_strndup(p->description,
			 strstr(p->description, "\n\n") ?
				 (gsize)(strstr(p->description, "\n\n") -
					 p->description) :
				 strlen(p->description));
	l = pk_ui_text(*para ? para : p->summary, NULL);
	gtk_label_set_max_width_chars(GTK_LABEL(l), 90);
	pk_ui_add(v, l);
	g_free(para);

	for (size_t i = 0; i < p->ndeps; i++)
		if (!pk_store_is_part(a->store, p->deps[i].name))
			g_ptr_array_add(libs, pk_store_name(a->store,
							    p->deps[i].name));
	needs = libs->len ? pk_join((const char *const *)libs->pdata,
				    libs->len, 0) :
			    g_strdup("Nothing besides LikeOS itself");
	facts[n][0] = "Publisher";
	facts[n++][1] = p->publisher;
	facts[n][0] = "Licence";
	facts[n++][1] = p->license;
	facts[n][0] = "Needs";
	facts[n++][1] = needs;
	facts[n][0] = "Installed in";
	facts[n++][1] = "/Applications/, for all users";
	if (*p->homepage) {
		facts[n][0] = "Website";
		facts[n++][1] = p->homepage;
	}
	gtk_grid_set_column_spacing(GTK_GRID(g), 18);
	gtk_grid_set_row_spacing(GTK_GRID(g), 4);
	for (guint i = 0; i < n; i++) {
		l = pk_ui_label(facts[i][0], "pk-dim");
		gtk_widget_set_valign(l, GTK_ALIGN_START);
		gtk_grid_attach(GTK_GRID(g), l, 0, (int)i, 1, 1);
		l = pk_ui_text(facts[i][1], NULL);
		gtk_label_set_max_width_chars(GTK_LABEL(l), 80);
		gtk_widget_set_hexpand(l, TRUE);
		gtk_grid_attach(GTK_GRID(g), l, 1, (int)i, 1, 1);
	}
	pk_ui_add(v, g);

	row = pk_ui_box(GTK_ORIENTATION_HORIZONTAL, 8, NULL);
	if (pk_ui_can_open(p))
		pk_ui_add(row, id_button(a, p, "Open", "pk-wide",
					 G_CALLBACK(on_open)));
	if (*p->previous_version) {
		char *s = pk_version_short(p->previous_version);

		previous = g_strdup_printf("Undo update (back to %s)", s);
		g_free(s);
		l = id_button(a, p, previous, NULL, G_CALLBACK(on_undo));
		pk_ui_class(l, "pk-changes");
		pk_ui_add(row, l);
	}
	gtk_widget_set_margin_top(row, 4);
	pk_ui_add(v, row);
	g_free(previous);
	g_free(needs);
	g_ptr_array_free(libs, TRUE);
	return v;
}

static void on_more(GtkWidget *w, gpointer data)
{
	App *a = data;
	const char *id = g_object_get_data(G_OBJECT(w), "pk-id");
	GtkWidget *r = g_object_get_data(G_OBJECT(w), "pk-revealer");
	gboolean open = !gtk_revealer_get_reveal_child(GTK_REVEALER(r));
	GtkWidget *i = g_object_get_data(G_OBJECT(w), "pk-arrow");

	gtk_revealer_set_reveal_child(GTK_REVEALER(r), open);
	gtk_image_set_from_icon_name(GTK_IMAGE(i),
				     open ? "likeos-chevron-up-symbolic" :
					    "likeos-chevron-down-symbolic",
				     GTK_ICON_SIZE_MENU);
	gtk_widget_set_tooltip_text(w, open ? "Hide the details" :
					      "Show the details");
	if (open) {
		g_free(a->open_id);
		a->open_id = g_strdup(id);
	} else if (!g_strcmp0(a->open_id, id)) {
		g_clear_pointer(&a->open_id, g_free);
	}
}

static GtkWidget *installed_row(App *a, const struct lp_package *p)
{
	GtkWidget *all = pk_ui_box(GTK_ORIENTATION_VERTICAL, 0, "pk-app");
	GtkWidget *h = pk_ui_box(GTK_ORIENTATION_HORIZONTAL, 14, "st-row");
	GtkWidget *more, *b, *r = gtk_revealer_new();
	gboolean open = !g_strcmp0(a->open_id, p->id);
	char *line = row_line(p), *name;

	pk_ui_add(h, pk_ui_icon(p, 40));
	pk_ui_fill(h, row_text(p, line));
	g_free(line);
	if (pk_package_state(p) == PK_CAN_UPDATE) {
		b = pk_ui_label("Update available", "st-pill");
		gtk_widget_set_valign(b, GTK_ALIGN_CENTER);
		pk_ui_add(h, b);
	}
	b = id_button(a, p, "Uninstall", "pk-changes",
		      G_CALLBACK(on_uninstall));
	pk_ui_add(h, b);
	more = gtk_button_new();
	pk_ui_class(more, "st-icon-button");
	b = pk_ui_symbol(open ? "likeos-chevron-up-symbolic" :
				"likeos-chevron-down-symbolic", 16);
	gtk_container_add(GTK_CONTAINER(more), b);
	gtk_widget_set_valign(more, GTK_ALIGN_CENTER);
	gtk_widget_set_tooltip_text(more, open ? "Hide the details" :
						 "Show the details");
	name = g_strdup_printf("Details of %s", p->name);
	atk_object_set_name(gtk_widget_get_accessible(more), name);
	g_free(name);
	g_object_set_data_full(G_OBJECT(more), "pk-id", g_strdup(p->id),
			       g_free);
	g_object_set_data(G_OBJECT(more), "pk-revealer", r);
	g_object_set_data(G_OBJECT(more), "pk-arrow", b);
	g_signal_connect(more, "clicked", G_CALLBACK(on_more), a);
	pk_ui_add(h, more);
	pk_ui_add(all, h);

	gtk_container_add(GTK_CONTAINER(r), details_new(a, p));
	gtk_revealer_set_transition_duration(GTK_REVEALER(r), 120);
	gtk_revealer_set_reveal_child(GTK_REVEALER(r), open);
	pk_ui_add(all, r);
	return all;
}

static GtkWidget *update_row(App *a, const struct lp_package *p)
{
	GtkWidget *h = pk_ui_box(GTK_ORIENTATION_HORIZONTAL, 14, "st-row pk-app");
	char *v = pk_version_step(p->installed_version, p->available_version);
	char *s = pk_size(p->download_size);
	char *line = g_strdup_printf("%s \xc2\xb7 %s to download", v, s);

	pk_ui_add(h, pk_ui_icon(p, 40));
	pk_ui_fill(h, row_text(p, line));
	pk_ui_add(h, id_button(a, p, "Update", "pk-changes pk-wide",
			       G_CALLBACK(on_update)));
	g_free(line);
	g_free(s);
	g_free(v);
	return h;
}

/* ---- the lists --------------------------------------------------------------------------- */

static void allow(GtkWidget *w, gpointer yes);

/* Everything that starts a change waits for the one under way. */
static void allow_changes(App *a, gboolean yes)
{
	allow(a->installed, GINT_TO_POINTER(yes));
	allow(a->updates, GINT_TO_POINTER(yes));
	gtk_widget_set_sensitive(a->update_all, yes);
	gtk_widget_set_sensitive(a->check, yes && !a->store->fetching);
}

static void allow(GtkWidget *w, gpointer yes)
{
	if (gtk_style_context_has_class(gtk_widget_get_style_context(w),
					"pk-changes"))
		gtk_widget_set_sensitive(w, GPOINTER_TO_INT(yes));
	else if (GTK_IS_CONTAINER(w))
		gtk_container_foreach(GTK_CONTAINER(w), allow, yes);
}

/* The button that has the focus, to give it back after a list was filled
 * anew. */
static char *focused(App *a, GtkWidget *list)
{
	GtkWidget *f = gtk_window_get_focus(GTK_WINDOW(a->win));

	return f && gtk_widget_is_ancestor(f, list) ?
		       g_strdup(g_object_get_data(G_OBJECT(f), "pk-id")) :
		       NULL;
}

typedef struct {
	const char *id;
	GtkWidget *found;
} Wanted;

static void look_for(GtkWidget *w, gpointer data)
{
	Wanted *want = data;

	if (want->found)
		return;
	if (GTK_IS_BUTTON(w)) {
		if (!g_strcmp0(g_object_get_data(G_OBJECT(w), "pk-id"),
			       want->id))
			want->found = w;
	} else if (GTK_IS_CONTAINER(w)) {
		gtk_container_foreach(GTK_CONTAINER(w), look_for, want);
	}
}

static void give_back(GtkWidget *list, char *id)
{
	Wanted w = { id, NULL };

	if (id)
		look_for(list, &w);
	if (w.found)
		gtk_widget_grab_focus(w.found);
	g_free(id);
}

static void fill_updates(App *a)
{
	const PkStore *s = a->store;
	gint64 now = g_get_real_time() / G_USEC_PER_SEC;
	char *keep = focused(a, a->updates), *date, *text, *size;
	guint n = 0;
	guint64 bytes = 0;

	pk_ui_empty(a->updates);
	for (size_t i = 0; i < s->all.n; i++) {
		const struct lp_package *p = &s->all.v[i];

		if (!pk_is_application(p) ||
		    pk_package_state(p) != PK_CAN_UPDATE)
			continue;
		pk_ui_add(a->updates, update_row(a, p));
		bytes += p->download_size;
		n++;
	}
	gtk_widget_show_all(a->updates);
	give_back(a->updates, keep);

	text = n ? g_strdup_printf("Updates (%u)", n) : g_strdup("Updates");
	gtk_button_set_label(GTK_BUTTON(a->tab[1]), text);
	g_free(text);

	size = pk_size(bytes);
	text = !n ? g_strdup(s->index_time ? "No updates" :
					     "Not checked yet") :
		    g_strdup_printf(n == 1 ? "%u update \xc2\xb7 %s" :
					     "%u updates \xc2\xb7 %s", n, size);
	gtk_label_set_text(GTK_LABEL(a->update_head), text);
	g_free(text);
	g_free(size);

	date = pk_date_time(s->index_time, now);
	text = s->fetching ? g_strdup("Looking for updates\xe2\x80\xa6") :
			     g_strdup_printf("Last checked: %s", date);
	gtk_label_set_text(GTK_LABEL(a->checked), text);
	g_free(text);
	g_free(date);
	gtk_widget_set_visible(a->check_spinner, s->fetching);
	g_object_set(a->check_spinner, "active", s->fetching, NULL);
	gtk_widget_set_visible(a->update_all, n > 1);
	gtk_widget_set_visible(a->update_error, s->fetch_failed &&
							 !s->fetching);
	if (s->fetch_failed) {
		gtk_label_set_text(GTK_LABEL(a->update_error), s->error.text);
		gtk_widget_set_tooltip_text(a->update_error,
					    s->error.detail);
	}
	gtk_label_set_text(GTK_LABEL(a->none_text),
			   s->index_time ?
				   "Every application is the newest version "
				   "there is." :
				   "The package server has not been asked yet "
				   "which versions there are.");
	gtk_stack_set_visible_child_name(
		GTK_STACK(a->updates_panes),
		n ? "list" : s->index_time ? "none" : "never");
}

static void fill_installed(App *a)
{
	char *keep = focused(a, a->installed), *size, *text;
	guint64 bytes = 0;
	guint n = 0;

	pk_ui_empty(a->installed);
	for (size_t i = 0; i < a->store->all.n; i++) {
		const struct lp_package *p = &a->store->all.v[i];

		if (!p->installed)
			continue;
		/* The libraries take room, too. */
		bytes += p->installed_size;
		if (p->kind != LP_APPLICATION)
			continue;
		pk_ui_add(a->installed, installed_row(a, p));
		n++;
	}
	gtk_widget_show_all(a->installed);
	give_back(a->installed, keep);
	size = pk_size(bytes);
	text = g_strdup_printf(n == 1 ? "%u application \xc2\xb7 %s" :
					"%u applications \xc2\xb7 %s", n, size);
	gtk_label_set_text(GTK_LABEL(a->sum), n ? text : "");
	g_free(text);
	g_free(size);
	gtk_stack_set_visible_child_name(GTK_STACK(a->installed_panes),
					 n ? "list" : "none");
}

static void on_store(gpointer data)
{
	App *a = data;
	const char *page;

	if (!a->store || !a->store->loaded)
		return;
	page = gtk_stack_get_visible_child_name(GTK_STACK(a->pages));
	gtk_widget_set_sensitive(a->tab[0], !a->store->lost);
	gtk_widget_set_sensitive(a->tab[1], !a->store->lost);
	if (a->store->lost) {
		gtk_stack_set_visible_child_name(GTK_STACK(a->pages), "lost");
		gtk_label_set_text(GTK_LABEL(a->sum), "");
		return;
	}
	fill_installed(a);
	fill_updates(a);
	allow_changes(a, a->store->job == NULL);
	if (!g_strcmp0(page, "lost") || !g_strcmp0(page, "wait"))
		gtk_stack_set_visible_child_name(
			GTK_STACK(a->pages),
			gtk_toggle_button_get_active(
				GTK_TOGGLE_BUTTON(a->tab[1])) ?
				"updates" :
				"installed");
}

/* ---- a change --------------------------------------------------------------------------------- */

static void on_moved(PkJob *j, gpointer data)
{
	App *a = data;

	gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(a->bar),
				      j->progress.fraction);
	gtk_label_set_text(GTK_LABEL(a->state),
			   j->stopping ? "Stopping\xe2\x80\xa6" :
			   j->running  ? j->progress.text :
					 "Waiting for you\xe2\x80\xa6");
	gtk_widget_set_sensitive(a->cancel, j->running && !j->stopping &&
						    j->progress.can_cancel);
}

static gboolean quit_soon(gpointer data)
{
	gtk_widget_destroy(((App *)data)->win);
	return G_SOURCE_REMOVE;
}

static void on_done(PkJob *j, int status, const PkError *e, gpointer data)
{
	App *a = data;
	char *s;

	if (a->closing) {
		g_idle_add(quit_soon, a);
		return;
	}
	show_busy(a, FALSE);
	allow_changes(a, TRUE);
	if (!status || (status == LP_ENOTHING && j->op == LPC_UPDATE)) {
		s = pk_did(j->op, j->name);
		say(a, s, TRUE);
		g_free(s);
		return;
	}
	say(a, "", FALSE);
	if (status == LP_ECANCELLED) {
		say(a, "Cancelled.  Nothing was changed.", FALSE);
		return;
	}
	s = pk_could_not(j->op, j->name);
	pk_dialog_error(GTK_WINDOW(a->win), s, e);
	g_free(s);
}

static void on_cancel(GtkWidget *w, gpointer data)
{
	App *a = data;

	if (a->store->job)
		pk_job_cancel(a->store->job);
}

/* id NULL: every update there is. */
static void start(App *a, enum lpc_operation op, const char *id,
		  struct lpc_plan *plan)
{
	const struct lp_package *p = id ? pk_store_find(a->store, id) : NULL;
	const char *ids[2] = { id, NULL };
	PkJobHandlers h = { on_moved, on_done, a };
	char *s;

	if (a->store->job) {
		lpc_plan_free(plan);
		return;
	}
	s = pk_doing(op, p ? p->name : NULL);
	say(a, s, FALSE);
	g_free(s);
	show_busy(a, TRUE);
	allow_changes(a, FALSE);
	pk_job_start(a->store, GTK_WINDOW(a->win), op, ids, p ? p->name : NULL,
		     -1, plan, &h);
	if (a->store->job)
		on_moved(a->store->job, a);
}

static void on_update_all(GtkWidget *w, gpointer data)
{
	start(data, LPC_UPDATE, NULL, NULL);
}

/* --- asking first */

static void answered(int response, gpointer data)
{
	App *a = data;
	char *id = g_steal_pointer(&a->asked_id);
	struct lpc_plan *plan = g_steal_pointer(&a->plan);

	if (response == GTK_RESPONSE_OK && id)
		start(a, a->asked_op, id, plan);
	else
		lpc_plan_free(plan);
	g_free(id);
}

static void ask_removal(App *a, const struct lp_package *p)
{
	PkRemoval *r = pk_removal_text(a->plan, p->id, &a->store->all);
	GtkWidget *b;
	PkDialog d;

	pk_dialog_new(&d, GTK_WINDOW(a->win), r->title, pk_ui_icon(p, 48),
		      answered, a);
	pk_ui_add(d.body, pk_ui_text(r->removes, NULL));
	if (r->along)
		pk_ui_add(d.body, pk_ui_text(r->along, NULL));
	if (r->stays) {
		GtkWidget *v = pk_ui_box(GTK_ORIENTATION_VERTICAL, 3, NULL);

		pk_ui_add(v, pk_ui_text(r->stays, NULL));
		for (guint i = 0; i < r->because->len; i++)
			pk_ui_add(v, pk_ui_text(r->because->pdata[i],
						"pk-because"));
		pk_ui_add(d.body, v);
	}
	if (r->space)
		pk_ui_add(d.body, pk_ui_text(r->space, "pk-dim"));
	pk_dialog_button(&d, "Uninstall", "destructive-action",
			 GTK_RESPONSE_OK);
	b = pk_dialog_button(&d, "Cancel", NULL, GTK_RESPONSE_CANCEL);
	gtk_widget_show_all(d.window);
	gtk_widget_grab_focus(b);
	pk_removal_free(r);
}

static void ask_undo(App *a, const struct lp_package *p)
{
	char *old = pk_version_short(p->previous_version);
	char *now = pk_version_short(p->installed_version);
	char *title = g_strdup_printf("Go back to %s %s?", p->name, old);
	char *text = g_strdup_printf(
		"Version %s is replaced by the one that was here before it.  "
		"Your own documents and settings stay.  The update is offered "
		"again under Updates.", now);
	GtkWidget *b;
	PkDialog d;

	pk_dialog_new(&d, GTK_WINDOW(a->win), title, pk_ui_icon(p, 48),
		      answered, a);
	pk_ui_add(d.body, pk_ui_text(text, NULL));
	pk_dialog_button(&d, "Undo update", "suggested-action",
			 GTK_RESPONSE_OK);
	b = pk_dialog_button(&d, "Cancel", NULL, GTK_RESPONSE_CANCEL);
	gtk_widget_show_all(d.window);
	gtk_widget_grab_focus(b);
	g_free(text);
	g_free(title);
	g_free(now);
	g_free(old);
}

static void on_asked_plan(PkBackend *b, struct lpc_result *r, gpointer data)
{
	App *a = data;
	const struct lp_package *p = a->asked_id ?
					     pk_store_find(a->store,
							   a->asked_id) :
					     NULL;
	PkError e = { 0 };
	char *s;

	allow_changes(a, TRUE);
	if (r->status || !r->plan || !p) {
		pk_error_set(&e, r->status ? r->status : LP_ESTALE,
			     r->message);
		s = pk_could_not(a->asked_op, p ? p->name : NULL);
		pk_dialog_error(GTK_WINDOW(a->win), s, &e);
		g_free(s);
		pk_error_clear(&e);
		g_clear_pointer(&a->asked_id, g_free);
		return;
	}
	a->plan = r->plan;
	r->plan = NULL;
	if (a->asked_op == LPC_REMOVE)
		ask_removal(a, p);
	else
		ask_undo(a, p);
}

static void ask(App *a, const char *id, enum lpc_operation op)
{
	const char *ids[2];

	if (a->store->job || a->asked_id)
		return;
	a->asked_id = g_strdup(id);
	a->asked_op = op;
	ids[0] = a->asked_id;
	ids[1] = NULL;
	allow_changes(a, FALSE);
	pk_plan(a->store->b, op, ids, 0, on_asked_plan, a);
}

/* ---- the window ---------------------------------------------------------------------------------- */

static void on_tab(GtkToggleButton *t, gpointer data)
{
	App *a = data;
	const char *page;

	if (!gtk_toggle_button_get_active(t))
		return;
	page = gtk_stack_get_visible_child_name(GTK_STACK(a->pages));
	if (!g_strcmp0(page, "wait") || !g_strcmp0(page, "lost"))
		return;
	gtk_stack_set_visible_child_name(GTK_STACK(a->pages),
					 GTK_WIDGET(t) == a->tab[1] ?
						 "updates" :
						 "installed");
}

static void on_check(GtkWidget *w, gpointer data)
{
	pk_store_fetch(((App *)data)->store);
}

static void on_get_more(GtkWidget *w, gpointer data)
{
	pk_ui_run(w, INSTALLER);
}

static GtkWidget *header_new(App *a)
{
	static const char *const names[] = { "Installed", "Updates" };
	GtkWidget *h = pk_ui_box(GTK_ORIENTATION_HORIZONTAL, 16, "st-header");
	GtkWidget *v = pk_ui_box(GTK_ORIENTATION_VERTICAL, 1, NULL);
	GtkWidget *seg = pk_ui_box(GTK_ORIENTATION_HORIZONTAL, 0, "pk-tabs");
	GtkWidget *b;

	pk_ui_add(h, pk_ui_named_icon(ICON, 48));
	pk_ui_add(v, pk_ui_label("Applications", "st-title"));
	pk_ui_add(v, pk_ui_label("What is installed on this computer",
				 "st-subtitle"));
	gtk_widget_set_valign(v, GTK_ALIGN_CENTER);
	pk_ui_fill(h, v);
	for (int i = 0; i < 2; i++) {
		a->tab[i] = gtk_radio_button_new_with_label_from_widget(
			i ? GTK_RADIO_BUTTON(a->tab[0]) : NULL, names[i]);
		gtk_toggle_button_set_mode(GTK_TOGGLE_BUTTON(a->tab[i]),
					   FALSE);
		g_signal_connect(a->tab[i], "toggled", G_CALLBACK(on_tab), a);
		pk_ui_add(seg, a->tab[i]);
	}
	gtk_widget_set_valign(seg, GTK_ALIGN_CENTER);
	pk_ui_add(h, seg);
	b = pk_ui_button("Get applications", "likeos-add-symbolic", NULL);
	gtk_widget_set_tooltip_text(b, "Open the package installer");
	gtk_widget_set_valign(b, GTK_ALIGN_CENTER);
	g_signal_connect(b, "clicked", G_CALLBACK(on_get_more), a);
	pk_ui_add(h, b);
	return h;
}

static GtkWidget *card_page(GtkWidget **card)
{
	GtkWidget *page = pk_ui_box(GTK_ORIENTATION_VERTICAL, 0, "pk-page");

	*card = pk_ui_box(GTK_ORIENTATION_VERTICAL, 0, "st-card");
	pk_ui_add(page, *card);
	return pk_ui_scroll(page);
}

static GtkWidget *updates_new(App *a)
{
	GtkWidget *all = pk_ui_box(GTK_ORIENTATION_VERTICAL, 0, NULL);
	GtkWidget *h = pk_ui_box(GTK_ORIENTATION_HORIZONTAL, 10, "pk-strip");
	GtkWidget *v = pk_ui_box(GTK_ORIENTATION_VERTICAL, 2, NULL);

	a->update_head = pk_ui_label("", "pk-row-name");
	pk_ui_add(v, a->update_head);
	a->checked = pk_ui_label("", "st-row-detail");
	pk_ui_add(v, a->checked);
	a->update_error = pk_ui_text("", "pk-error");
	gtk_label_set_max_width_chars(GTK_LABEL(a->update_error), 90);
	gtk_widget_set_no_show_all(a->update_error, TRUE);
	pk_ui_add(v, a->update_error);
	gtk_widget_set_valign(v, GTK_ALIGN_CENTER);
	pk_ui_fill(h, v);
	a->check_spinner = gtk_spinner_new();
	gtk_widget_set_no_show_all(a->check_spinner, TRUE);
	pk_ui_add(h, a->check_spinner);
	a->check = pk_ui_button("Check now", NULL, "pk-wide");
	gtk_widget_set_valign(a->check, GTK_ALIGN_CENTER);
	g_signal_connect(a->check, "clicked", G_CALLBACK(on_check), a);
	pk_ui_add(h, a->check);
	a->update_all = pk_ui_button("Update all", NULL,
				     "pk-wide suggested-action");
	gtk_widget_set_valign(a->update_all, GTK_ALIGN_CENTER);
	gtk_widget_set_no_show_all(a->update_all, TRUE);
	gtk_widget_show_all(gtk_bin_get_child(GTK_BIN(a->update_all)));
	g_signal_connect(a->update_all, "clicked", G_CALLBACK(on_update_all),
			 a);
	pk_ui_add(h, a->update_all);
	pk_ui_add(all, h);

	a->updates_panes = gtk_stack_new();
	gtk_stack_add_named(GTK_STACK(a->updates_panes),
			    card_page(&a->updates), "list");
	gtk_stack_add_named(GTK_STACK(a->updates_panes),
			    pk_ui_blank(PK_ART_UPTODATE, "Everything is up to date",
				      "", &a->none_text, NULL), "none");
	gtk_stack_add_named(GTK_STACK(a->updates_panes),
			    pk_ui_blank(PK_ART_OFFLINE, "No list of versions yet",
				      "The package server has not told yet "
				      "which versions there are.  Check now to "
				      "ask it.", NULL, NULL),
			    "never");
	pk_ui_fill(all, a->updates_panes);
	return all;
}

static GtkWidget *foot_new(App *a)
{
	GtkWidget *h = pk_ui_box(GTK_ORIENTATION_HORIZONTAL, 12, "st-footer");
	GtkWidget *v = pk_ui_box(GTK_ORIENTATION_VERTICAL, 1, NULL);

	a->what = pk_ui_label("", "st-status");
	pk_ui_add(v, a->what);
	a->state = pk_ui_label("", "pk-dim");
	gtk_widget_set_no_show_all(a->state, TRUE);
	pk_ui_add(v, a->state);
	gtk_widget_set_valign(v, GTK_ALIGN_CENTER);
	pk_ui_fill(h, v);
	a->sum = pk_ui_label("", "pk-dim");
	pk_ui_add(h, a->sum);
	a->bar = gtk_progress_bar_new();
	pk_ui_class(a->bar, "pk-progress");
	gtk_widget_set_size_request(a->bar, 260, -1);
	gtk_widget_set_valign(a->bar, GTK_ALIGN_CENTER);
	gtk_widget_set_no_show_all(a->bar, TRUE);
	pk_ui_add(h, a->bar);
	a->cancel = pk_ui_button("Cancel", NULL, "st-footer-button");
	gtk_widget_show_all(gtk_bin_get_child(GTK_BIN(a->cancel)));
	gtk_widget_set_no_show_all(a->cancel, TRUE);
	g_signal_connect(a->cancel, "clicked", G_CALLBACK(on_cancel), a);
	pk_ui_add(h, a->cancel);
	return h;
}

static void close_answer(int response, gpointer data)
{
	App *a = data;

	if (response != GTK_RESPONSE_OK || !a->store->job)
		return;
	a->closing = TRUE;
	pk_job_cancel(a->store->job);
	gtk_widget_hide(a->win);
}

static gboolean on_delete(GtkWidget *w, GdkEvent *e, gpointer data)
{
	App *a = data;
	PkJob *j = a->store->job;

	if (!j)
		return FALSE;
	/* Past the point of return: the service finishes it, and so does
	 * this program, without its window. */
	if (!j->progress.can_cancel) {
		a->closing = TRUE;
		gtk_widget_hide(a->win);
		return TRUE;
	}
	pk_dialog_stop(GTK_WINDOW(a->win), close_answer, a);
	return TRUE;
}

static gboolean on_key(GtkWidget *w, GdkEventKey *e, gpointer data)
{
	App *a = data;
	guint mod = e->state & gtk_accelerator_get_default_mod_mask();

	if (mod == GDK_CONTROL_MASK &&
	    (e->keyval == GDK_KEY_q || e->keyval == GDK_KEY_w)) {
		gtk_window_close(GTK_WINDOW(w));
		return TRUE;
	}
	if (mod == GDK_MOD1_MASK &&
	    (e->keyval == GDK_KEY_1 || e->keyval == GDK_KEY_2)) {
		gtk_toggle_button_set_active(
			GTK_TOGGLE_BUTTON(a->tab[e->keyval == GDK_KEY_2]),
			TRUE);
		return TRUE;
	}
	if (e->keyval == GDK_KEY_F5 && !mod) {
		if (!a->store->job)
			pk_store_fetch(a->store);
		return TRUE;
	}
	return FALSE;
}

static void on_destroy(GtkWidget *w, gpointer data)
{
	App *a = data;

	pk_forget(a->store->b, a);
	pk_store_free(a->store);
	lpc_plan_free(a->plan);
	g_free(a->asked_id);
	g_free(a->open_id);
	a->plan = NULL;
	a->store = NULL;
	a->win = NULL;
	a->asked_id = a->open_id = NULL;
}

static void window_new(App *a, PkBackend *b)
{
	GtkWidget *all = pk_ui_box(GTK_ORIENTATION_VERTICAL, 0, NULL);
	GtkWidget *s = gtk_spinner_new(), *w;

	a->win = gtk_application_window_new(a->app);
	pk_ui_class(a->win, "st-window pk-window");
	gtk_window_set_title(GTK_WINDOW(a->win), TITLE);
	gtk_window_set_icon_name(GTK_WINDOW(a->win), ICON);
	gtk_window_set_default_size(GTK_WINDOW(a->win), 860, 640);

	pk_ui_add(all, header_new(a));
	a->pages = gtk_stack_new();
	gtk_widget_set_size_request(s, 32, 32);
	gtk_widget_set_halign(s, GTK_ALIGN_CENTER);
	gtk_widget_set_valign(s, GTK_ALIGN_CENTER);
	gtk_spinner_start(GTK_SPINNER(s));
	gtk_stack_add_named(GTK_STACK(a->pages), s, "wait");
	a->installed_panes = gtk_stack_new();
	gtk_stack_add_named(GTK_STACK(a->installed_panes),
			    card_page(&a->installed), "list");
	gtk_stack_add_named(GTK_STACK(a->installed_panes),
			    pk_ui_blank(PK_ART_NOTHING, "No applications installed",
				      "Get applications opens the package "
				      "installer, where you find some.", NULL, NULL),
			    "none");
	gtk_stack_add_named(GTK_STACK(a->pages), a->installed_panes,
			    "installed");
	gtk_stack_add_named(GTK_STACK(a->pages), updates_new(a), "updates");
	w = pk_ui_blank(PK_ART_OFFLINE, "Applications cannot be shown now",
		      "The part of LikeOS that installs applications is not "
		      "running.  This page goes on by itself as soon as it "
		      "does; restarting the computer starts it too.", NULL, NULL);
	gtk_stack_add_named(GTK_STACK(a->pages), w, "lost");
	pk_ui_fill(all, a->pages);
	a->foot = foot_new(a);
	pk_ui_add(all, a->foot);
	gtk_container_add(GTK_CONTAINER(a->win), all);

	g_signal_connect(a->win, "delete-event", G_CALLBACK(on_delete), a);
	g_signal_connect(a->win, "key-press-event", G_CALLBACK(on_key), a);
	g_signal_connect(a->win, "destroy", G_CALLBACK(on_destroy), a);
	gtk_widget_show_all(all);
	a->store = pk_store_new(b, on_store, a);
}

/* ---- the program ------------------------------------------------------------------------------------ */

static int on_command_line(GApplication *app, GApplicationCommandLine *cl,
			   gpointer data)
{
	App *a = data;
	GVariantDict *o = g_application_command_line_get_options_dict(cl);
	const char *mock = NULL;

	g_variant_dict_lookup(o, "mock", "&s", &mock);
	if (!a->win) {
#ifdef PK_WITH_MOCK
		window_new(a, mock ? pk_backend_mock_new(mock) :
				     pk_backend_real_new());
#else
		window_new(a, pk_backend_real_new());
#endif
	}
	a->closing = a->closing && !a->store->job;
	if (g_variant_dict_contains(o, "updates"))
		gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(a->tab[1]),
					     TRUE);
	gtk_window_present_with_time(GTK_WINDOW(a->win), GDK_CURRENT_TIME);
	return 0;
}

static int on_local_options(GApplication *app, GVariantDict *o, gpointer data)
{
	if (!g_variant_dict_contains(o, "version"))
		return -1;
	g_print("likeos-application-manager %s\n", PK_VERSION);
	return 0;
}

int main(int argc, char **argv)
{
	GApplicationFlags flags = G_APPLICATION_HANDLES_COMMAND_LINE;
	const GOptionEntry options[] = {
		{ "updates", 'u', 0, G_OPTION_ARG_NONE, NULL,
		  "Show the updates", NULL },
#ifdef PK_WITH_MOCK
		{ "mock", 0, 0, G_OPTION_ARG_STRING, NULL,
		  "Made-up packages, for tests and pictures", "SCENARIO" },
#endif
		{ "version", 0, 0, G_OPTION_ARG_NONE, NULL,
		  "Print the version and exit", NULL },
		{ NULL, 0, 0, 0, NULL, NULL, NULL },
	};
	App a = { 0 };
	int status;

	if (!g_getenv("DBUS_SESSION_BUS_ADDRESS"))
		flags |= G_APPLICATION_NON_UNIQUE;
	g_set_prgname("likeos-application-manager");
	g_set_application_name(TITLE);
	a.app = gtk_application_new(APP_ID, flags);
	g_application_add_main_option_entries(G_APPLICATION(a.app), options);
	g_signal_connect(a.app, "command-line", G_CALLBACK(on_command_line),
			 &a);
	g_signal_connect(a.app, "handle-local-options",
			 G_CALLBACK(on_local_options), NULL);
	status = g_application_run(G_APPLICATION(a.app), argc, argv);
	g_object_unref(a.app);
	return status;
}

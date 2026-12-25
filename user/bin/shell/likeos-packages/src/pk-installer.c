// LikeOS -- LikeOS Package Installer: a catalogue of applications to install.
//
//   likeos-package-installer                 the catalogue
//   likeos-package-installer --package ID    the page of one application
//   likeos-package-installer FILE.lpkg       the page of a package file
//
// One window per session: starting it again brings the window forward and
// shows what the new command line names.  Without a session bus every start
// is a window of its own, rather than no window.
//
// The pages: the catalogue (categories, a banner, cards), an application's
// page, the progress of a change, and how it ended.  Changes are made by the
// package service; this program runs as the user and only asks for them.
//
// Copyright (C) 2026 The LikeOS Project

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "pk-art.h"
#include "pk-job.h"
#include "pk-store.h"
#include "pk-ui.h"

#define APP_ID "net.likeos.PackageInstaller"
#define TITLE "LikeOS Package Installer"
#define ICON "likeos-package-installer"
#define MANAGER "likeos-application-manager"

static const struct {
	const char *id, *name, *icon;
} categories[] = {
	{ "", "All applications", "likeos-all-apps-symbolic" },
	{ "Network", "Internet", "likeos-globe-symbolic" },
	{ "Office", "Office", "likeos-documents-symbolic" },
	{ "Graphics", "Graphics", "likeos-pictures-symbolic" },
	{ "Multimedia", "Sound and video", "likeos-music-symbolic" },
	{ "Development", "Development", "likeos-edit-symbolic" },
	{ "Utilities", "Accessories", "likeos-apps-symbolic" },
	{ "System", "System", "likeos-computer-symbolic" },
};

typedef struct {
	GtkApplication *app;
	GtkWidget *win;
	PkStore *store;
	GtkWidget *head, *search, *pages;

	/* the catalogue */
	GtkWidget *cats, *notice, *panes, *scroll, *banner, *heading, *flow;
	GtkWidget *age, *fetch, *offline_text;
	const char *category;
	int columns;
	guint columns_idle;

	/* an application's page */
	GtkWidget *page_scroll, *page;
	GtkWidget *needs, *download, *change;	/* filled when the plan is
						 * here */
	char *id;		/* the one shown, or NULL */
	struct lp_package file;	/* ... from a package file */
	int fd;			/* the package file, or -1 */
	char *file_name;
	struct lpc_plan *plan;
	gboolean planned;	/* the answer is here */
	PkError plan_error;

	/* a change */
	GtkWidget *work, *work_title, *work_text, *bar, *cancel;
	GtkWidget *result;
	gboolean closing;	/* the window is gone, the change not done */

	char *next_id, *next_file;	/* asked for during a change */
} App;

static void show_catalogue(App *a);
static void show_package(App *a, const char *id);
static void show_file(App *a, const char *path);

static void on_category(GtkListBox *l, GtkListBoxRow *row, gpointer data);

static const char *page_now(App *a)
{
	return gtk_stack_get_visible_child_name(GTK_STACK(a->pages));
}

static gboolean on_page(App *a, const char *name)
{
	return !g_strcmp0(page_now(a), name);
}

/* What the page is about: the file's package, or the service's. */
static const struct lp_package *shown(App *a)
{
	if (a->fd >= 0)
		return a->file.id ? &a->file : NULL;
	return a->id ? pk_store_find(a->store, a->id) : NULL;
}

static void forget_shown(App *a)
{
	pk_forget(a->store->b, a);
	g_clear_pointer(&a->id, g_free);
	g_clear_pointer(&a->file_name, g_free);
	lp_package_free(&a->file);
	memset(&a->file, 0, sizeof(a->file));
	if (a->fd >= 0)
		close(a->fd);
	a->fd = -1;
	lpc_plan_free(a->plan);
	a->plan = NULL;
	a->planned = FALSE;
	pk_error_clear(&a->plan_error);
}

/* ---- the header --------------------------------------------------------------- */

static void go(App *a, const char *page)
{
	gboolean catalogue = !strcmp(page, "catalogue");
	gboolean busy = !strcmp(page, "work");

	gtk_stack_set_visible_child_name(GTK_STACK(a->pages), page);
	gtk_stack_set_visible_child_name(GTK_STACK(a->head),
					 catalogue ? "title" : "back");
	gtk_widget_set_sensitive(a->head, !busy);
	gtk_widget_set_sensitive(a->search, !busy);
}

static void go_back(App *a)
{
	if (on_page(a, "work"))
		return;
	if (on_page(a, "catalogue")) {
		if (*gtk_entry_get_text(GTK_ENTRY(a->search)))
			gtk_entry_set_text(GTK_ENTRY(a->search), "");
		return;
	}
	show_catalogue(a);
}

static GtkWidget *header_new(App *a)
{
	GtkWidget *h = pk_ui_box(GTK_ORIENTATION_HORIZONTAL, 16, "st-header");
	GtkWidget *t = pk_ui_box(GTK_ORIENTATION_HORIZONTAL, 14, NULL);
	GtkWidget *v = pk_ui_box(GTK_ORIENTATION_VERTICAL, 1, NULL);
	GtkWidget *back;

	a->head = gtk_stack_new();
	pk_ui_add(t, pk_ui_named_icon(ICON, 48));
	pk_ui_add(v, pk_ui_label("Applications", "st-title"));
	pk_ui_add(v, pk_ui_label("Install new ones and update those you have",
				 "st-subtitle"));
	gtk_widget_set_valign(v, GTK_ALIGN_CENTER);
	pk_ui_fill(t, v);
	gtk_stack_add_named(GTK_STACK(a->head), t, "title");

	back = pk_ui_button("All applications", "likeos-back-symbolic",
			    "pk-back");
	gtk_widget_set_halign(back, GTK_ALIGN_START);
	gtk_widget_set_valign(back, GTK_ALIGN_CENTER);
	g_signal_connect_swapped(back, "clicked", G_CALLBACK(go_back), a);
	gtk_stack_add_named(GTK_STACK(a->head), back, "back");
	pk_ui_fill(h, a->head);

	a->search = gtk_search_entry_new();
	gtk_entry_set_placeholder_text(GTK_ENTRY(a->search),
				       "Search applications");
	pk_ui_class(a->search, "st-search");
	gtk_widget_set_size_request(a->search, 250, -1);
	gtk_widget_set_valign(a->search, GTK_ALIGN_CENTER);
	pk_ui_add(h, a->search);
	return h;
}

/* ---- the catalogue --------------------------------------------------------------- */

static GtkWidget *chip_new(PkState s)
{
	GtkWidget *c = pk_ui_box(GTK_ORIENTATION_HORIZONTAL, 5, "pk-chip");

	pk_ui_class(c, s == PK_CAN_INSTALL ? "pk-chip-install" :
		       s == PK_CAN_UPDATE  ? "pk-chip-update" :
					     "pk-chip-installed");
	if (s == PK_IS_INSTALLED)
		pk_ui_add(c, pk_ui_symbol("likeos-check-symbolic", 12));
	/* Never cut: the text beside it gives way. */
	pk_ui_add(c, gtk_label_new(pk_state_name(s)));
	gtk_widget_set_halign(c, GTK_ALIGN_START);
	gtk_widget_set_valign(c, GTK_ALIGN_CENTER);
	return c;
}

static void on_card(GtkWidget *w, gpointer data)
{
	show_package(data, g_object_get_data(G_OBJECT(w), "pk-id"));
}

static GtkWidget *card_new(App *a, const struct lp_package *p)
{
	GtkWidget *b = gtk_button_new();
	GtkWidget *h = pk_ui_box(GTK_ORIENTATION_HORIZONTAL, 14, NULL);
	GtkWidget *v = pk_ui_box(GTK_ORIENTATION_VERTICAL, 2, NULL);
	GtkWidget *l, *icon = pk_ui_icon(p, 48);
	PkState s = pk_package_state(p);
	char *name;

	pk_ui_class(b, "st-hub-card pk-card");
	pk_ui_add(h, icon);
	pk_ui_add(v, pk_ui_label(p->name, "st-card-title"));
	l = pk_ui_text(p->summary, "st-card-desc");
	gtk_label_set_width_chars(GTK_LABEL(l), 12);
	gtk_label_set_lines(GTK_LABEL(l), 2);
	gtk_label_set_ellipsize(GTK_LABEL(l), PANGO_ELLIPSIZE_END);
	pk_ui_add(v, l);
	gtk_widget_set_valign(v, GTK_ALIGN_CENTER);
	pk_ui_fill(h, v);
	pk_ui_add(h, chip_new(s));
	gtk_container_add(GTK_CONTAINER(b), h);
	name = g_strdup_printf("%s, %s, %s", p->name, p->summary,
			       s == PK_IS_INSTALLED ? "installed" :
			       s == PK_CAN_UPDATE ? "update available" :
						    "not installed");
	atk_object_set_name(gtk_widget_get_accessible(b), name);
	g_free(name);
	g_object_set_data_full(G_OBJECT(b), "pk-id", g_strdup(p->id), g_free);
	g_signal_connect(b, "clicked", G_CALLBACK(on_card), a);
	return b;
}

static gboolean in_category(const struct lp_package *p, const char *c)
{
	return !*c || !strcmp(p->category, c) ||
	       /* none, or one this program does not know */
	       (!strcmp(c, "System") && !*p->category);
}

/* The categories that have something in them, with how much. */
static void fill_categories(App *a)
{
	gboolean found = FALSE;
	GtkListBoxRow *all = NULL;

	/* Filling is not choosing. */
	g_signal_handlers_block_by_func(a->cats, on_category, a);
	pk_ui_empty(a->cats);
	for (guint i = 0; i < G_N_ELEMENTS(categories); i++) {
		GtkWidget *row, *h, *n;
		guint count = 0;
		char text[16];

		for (size_t k = 0; k < a->store->all.n; k++)
			if (pk_is_application(&a->store->all.v[k]) &&
			    in_category(&a->store->all.v[k], categories[i].id))
				count++;
		if (i && !count)
			continue;
		row = gtk_list_box_row_new();
		h = pk_ui_box(GTK_ORIENTATION_HORIZONTAL, 10, NULL);
		pk_ui_add(h, pk_ui_symbol(categories[i].icon, 16));
		pk_ui_fill(h, pk_ui_label(categories[i].name, NULL));
		g_snprintf(text, sizeof(text), "%u", count);
		n = pk_ui_label(text, "pk-count");
		pk_ui_add(h, n);
		gtk_container_add(GTK_CONTAINER(row), h);
		g_object_set_data(G_OBJECT(row), "pk-category",
				  GUINT_TO_POINTER(i));
		gtk_widget_show_all(row);
		gtk_container_add(GTK_CONTAINER(a->cats), row);
		if (!i)
			all = GTK_LIST_BOX_ROW(row);
		if (!strcmp(categories[i].id, a->category)) {
			gtk_list_box_select_row(GTK_LIST_BOX(a->cats),
						GTK_LIST_BOX_ROW(row));
			found = TRUE;
		}
	}
	if (!found) {
		a->category = "";
		gtk_list_box_select_row(GTK_LIST_BOX(a->cats), all);
	}
	g_signal_handlers_unblock_by_func(a->cats, on_category, a);
}

static const char *category_name(const char *id)
{
	for (guint i = 0; i < G_N_ELEMENTS(categories); i++)
		if (!strcmp(categories[i].id, id))
			return categories[i].name;
	return "";
}

static char *focused_card(App *a)
{
	GtkWidget *f = gtk_window_get_focus(GTK_WINDOW(a->win));

	return f && gtk_widget_is_ancestor(f, a->flow) ?
		       g_strdup(g_object_get_data(G_OBJECT(f), "pk-id")) :
		       NULL;
}

static void fill_cards(App *a)
{
	const char *needle = gtk_entry_get_text(GTK_ENTRY(a->search));
	char *keep = focused_card(a), *text;
	guint n = 0;

	pk_ui_empty(a->flow);
	for (size_t i = 0; i < a->store->all.n; i++) {
		const struct lp_package *p = &a->store->all.v[i];
		GtkWidget *c, *b;

		if (!pk_is_application(p) || !in_category(p, a->category) ||
		    !pk_matches(p, needle))
			continue;
		c = gtk_flow_box_child_new();
		b = card_new(a, p);
		gtk_widget_set_can_focus(c, FALSE);
		gtk_container_add(GTK_CONTAINER(c), b);
		gtk_widget_show_all(c);
		gtk_container_add(GTK_CONTAINER(a->flow), c);
		if (!g_strcmp0(keep, p->id))
			gtk_widget_grab_focus(b);
		n++;
	}
	g_free(keep);
	if (*needle)
		text = g_strdup_printf(n == 1 ? "%u application found" :
						"%u applications found", n);
	else
		text = g_strdup(category_name(a->category));
	gtk_label_set_text(GTK_LABEL(a->heading), text);
	g_free(text);
	gtk_widget_set_visible(a->banner, !*needle && !*a->category);
	gtk_stack_set_visible_child_name(
		GTK_STACK(a->panes),
		n ? "cards" :
		!a->store->index_time && a->store->fetch_failed ? "offline" :
		!a->store->index_time && a->store->fetching ? "wait" :
							      "nothing");
}

static void on_category(GtkListBox *l, GtkListBoxRow *row, gpointer data)
{
	App *a = data;
	guint i;

	if (!row)
		return;
	i = GPOINTER_TO_UINT(g_object_get_data(G_OBJECT(row), "pk-category"));
	a->category = categories[i].id;
	/* A category shows all it has. */
	if (*gtk_entry_get_text(GTK_ENTRY(a->search)))
		gtk_entry_set_text(GTK_ENTRY(a->search), "");
	fill_cards(a);
}

static void on_search(GtkSearchEntry *e, gpointer data)
{
	App *a = data;

	if (*gtk_entry_get_text(GTK_ENTRY(e))) {
		/* The search looks everywhere. */
		if (*a->category) {
			a->category = "";
			g_signal_handlers_block_by_func(a->cats, on_category,
							a);
			gtk_list_box_select_row(
				GTK_LIST_BOX(a->cats),
				gtk_list_box_get_row_at_index(
					GTK_LIST_BOX(a->cats), 0));
			g_signal_handlers_unblock_by_func(a->cats, on_category,
							  a);
		}
		if (!on_page(a, "catalogue") && !on_page(a, "work"))
			show_catalogue(a);
	}
	if (a->store->loaded)
		fill_cards(a);
}

/* Enter opens what was found, if it is one. */
static void on_search_enter(GtkEntry *e, gpointer data)
{
	App *a = data;
	GList *l = gtk_container_get_children(GTK_CONTAINER(a->flow));

	if (l && !l->next)
		gtk_button_clicked(GTK_BUTTON(
			gtk_bin_get_child(GTK_BIN(l->data))));
	else if (l)
		gtk_widget_grab_focus(gtk_bin_get_child(GTK_BIN(l->data)));
	g_list_free(l);
}

static void on_fetch(GtkWidget *w, gpointer data)
{
	pk_store_fetch(((App *)data)->store);
}

static void fill_notice(App *a)
{
	const PkStore *s = a->store;
	gint64 now = g_get_real_time() / G_USEC_PER_SEC;
	char *date, *text;
	GtkWidget *b;

	date = pk_date_time(s->index_time, now);
	text = s->fetching ? g_strdup("Looking for news\xe2\x80\xa6") :
	       !s->index_time ? g_strdup("Not checked yet") :
			     g_strdup_printf("Checked %s", date);
	gtk_label_set_text(GTK_LABEL(a->age), text);
	gtk_widget_set_tooltip_text(a->age, text);
	g_free(text);
	gtk_widget_set_sensitive(a->fetch, !s->fetching && !s->lost);

	pk_ui_empty(a->notice);
	gtk_widget_set_visible(a->notice, s->fetch_failed);
	if (s->fetch_failed) {
		text = s->index_time ?
			       g_strdup_printf("No connection to the package "
					       "server.  This is the list that "
					       "was fetched %s.", date) :
			       g_strdup("No connection to the package server.  "
					"Only what is installed is shown.");
		b = pk_ui_text(text, NULL);
		g_free(text);
		gtk_label_set_max_width_chars(GTK_LABEL(b), 90);
		pk_ui_add(a->notice, pk_ui_symbol("likeos-info-symbolic", 16));
		pk_ui_fill(a->notice, b);
		b = pk_ui_button("Try again", NULL, NULL);
		gtk_widget_set_valign(b, GTK_ALIGN_CENTER);
		gtk_widget_set_sensitive(b, !s->fetching);
		g_signal_connect(b, "clicked", G_CALLBACK(on_fetch), a);
		pk_ui_add(a->notice, b);
		gtk_widget_set_tooltip_text(a->notice, s->error.detail);
		gtk_container_foreach(GTK_CONTAINER(a->notice),
				      (GtkCallback)(void (*)(void))
					      gtk_widget_show_all, NULL);
	}
	if (s->fetch_failed)
		gtk_label_set_text(GTK_LABEL(a->offline_text), s->error.text);
	g_free(date);
}

static void show_catalogue(App *a)
{
	forget_shown(a);
	go(a, "catalogue");
	fill_cards(a);
	if (a->next_id || a->next_file) {
		char *id = g_steal_pointer(&a->next_id);
		char *file = g_steal_pointer(&a->next_file);

		if (file)
			show_file(a, file);
		else
			show_package(a, id);
		g_free(id);
		g_free(file);
	}
}

static GtkWidget *spinner_page(const char *text)
{
	GtkWidget *v = pk_ui_box(GTK_ORIENTATION_VERTICAL, 14, "pk-empty");
	GtkWidget *s = gtk_spinner_new(), *l = gtk_label_new(text);

	gtk_widget_set_size_request(s, 32, 32);
	gtk_spinner_start(GTK_SPINNER(s));
	pk_ui_add(v, s);
	pk_ui_class(l, "pk-empty-text");
	pk_ui_add(v, l);
	gtk_widget_set_valign(v, GTK_ALIGN_CENTER);
	return v;
}

static GtkWidget *banner_new(void)
{
	GtkWidget *b = pk_ui_box(GTK_ORIENTATION_HORIZONTAL, 16, "pk-banner");
	GtkWidget *v = pk_ui_box(GTK_ORIENTATION_VERTICAL, 4, NULL);
	GtkWidget *l;

	pk_ui_add(v, pk_ui_text("Made for LikeOS", "pk-banner-title"));
	l = pk_ui_text("Every application here is checked and signed.  What it "
		       "needs is installed along with it, and goes again when "
		       "nothing uses it any more.", "pk-banner-text");
	gtk_label_set_max_width_chars(GTK_LABEL(l), 54);
	pk_ui_add(v, l);
	gtk_widget_set_valign(v, GTK_ALIGN_CENTER);
	pk_ui_fill(b, v);
	pk_ui_add(b, pk_art_new(PK_ART_BANNER, 165, 112));
	return b;
}

static gboolean set_columns(gpointer data)
{
	App *a = data;

	a->columns_idle = 0;
	gtk_flow_box_set_max_children_per_line(GTK_FLOW_BOX(a->flow),
					       (guint)a->columns);
	gtk_flow_box_set_min_children_per_line(GTK_FLOW_BOX(a->flow),
					       (guint)a->columns);
	return G_SOURCE_REMOVE;
}

/* As many cards to a line as are comfortable. */
static void on_flow_size(GtkWidget *w, GdkRectangle *r, gpointer data)
{
	App *a = data;
	int n = CLAMP(r->width / 300, 1, 4);

	if (n == a->columns)
		return;
	a->columns = n;
	if (!a->columns_idle)
		a->columns_idle = g_idle_add(set_columns, a);
}

static void on_manager(GtkWidget *w, gpointer data)
{
	pk_ui_run(w, MANAGER);
}

static GtkWidget *catalogue_new(App *a)
{
	GtkWidget *h = pk_ui_box(GTK_ORIENTATION_HORIZONTAL, 0, NULL);
	GtkWidget *side = pk_ui_box(GTK_ORIENTATION_VERTICAL, 0, "pk-side");
	GtkWidget *main = pk_ui_box(GTK_ORIENTATION_VERTICAL, 0, NULL);
	GtkWidget *page = pk_ui_box(GTK_ORIENTATION_VERTICAL, 0, "pk-page");
	GtkWidget *foot, *b;

	a->cats = gtk_list_box_new();
	pk_ui_class(a->cats, "pk-categories");
	gtk_list_box_set_selection_mode(GTK_LIST_BOX(a->cats),
					GTK_SELECTION_BROWSE);
	g_signal_connect(a->cats, "row-selected", G_CALLBACK(on_category), a);
	pk_ui_fill(side, pk_ui_scroll(a->cats));

	b = pk_ui_button("Manage installed\xe2\x80\xa6", "likeos-settings-symbolic",
			 "pk-link");
	gtk_widget_set_halign(gtk_bin_get_child(GTK_BIN(b)), GTK_ALIGN_START);
	gtk_widget_set_tooltip_text(b, "Uninstall applications and see their "
				       "updates");
	g_signal_connect(b, "clicked", G_CALLBACK(on_manager), a);
	pk_ui_add(side, b);
	foot = pk_ui_box(GTK_ORIENTATION_HORIZONTAL, 4, "pk-side-foot");
	a->age = pk_ui_label("", "pk-dim");
	pk_ui_fill(foot, a->age);
	a->fetch = pk_ui_button(NULL, "likeos-refresh-symbolic",
				"st-icon-button");
	gtk_widget_set_tooltip_text(a->fetch, "Look for new applications and "
					      "versions");
	atk_object_set_name(gtk_widget_get_accessible(a->fetch), "Check now");
	g_signal_connect(a->fetch, "clicked", G_CALLBACK(on_fetch), a);
	pk_ui_add(foot, a->fetch);
	pk_ui_add(side, foot);
	gtk_widget_set_size_request(side, 228, -1);
	pk_ui_add(h, side);

	a->notice = pk_ui_box(GTK_ORIENTATION_HORIZONTAL, 10, "pk-notice");
	gtk_widget_set_no_show_all(a->notice, TRUE);
	pk_ui_add(main, a->notice);
	a->panes = gtk_stack_new();
	a->banner = banner_new();
	pk_ui_add(page, a->banner);
	a->heading = pk_ui_label("", "st-heading");
	pk_ui_add(page, a->heading);
	a->flow = gtk_flow_box_new();
	pk_ui_class(a->flow, "st-hub-grid");
	gtk_flow_box_set_selection_mode(GTK_FLOW_BOX(a->flow),
					GTK_SELECTION_NONE);
	gtk_flow_box_set_homogeneous(GTK_FLOW_BOX(a->flow), TRUE);
	gtk_flow_box_set_column_spacing(GTK_FLOW_BOX(a->flow), 12);
	gtk_flow_box_set_row_spacing(GTK_FLOW_BOX(a->flow), 12);
	gtk_widget_set_valign(a->flow, GTK_ALIGN_START);
	a->columns = 2;
	set_columns(a);
	g_signal_connect(a->flow, "size-allocate", G_CALLBACK(on_flow_size),
			 a);
	pk_ui_add(page, a->flow);
	a->scroll = pk_ui_scroll(page);
	gtk_stack_add_named(GTK_STACK(a->panes), a->scroll, "cards");
	gtk_stack_add_named(GTK_STACK(a->panes),
			    pk_ui_blank(PK_ART_NOTHING, "Nothing found",
				      "No application matches.  Try another "
				      "word.", NULL, NULL),
			    "nothing");
	b = pk_ui_button("Try again", NULL, "suggested-action pk-wide");
	g_signal_connect(b, "clicked", G_CALLBACK(on_fetch), a);
	gtk_stack_add_named(GTK_STACK(a->panes),
			    pk_ui_blank(PK_ART_OFFLINE,
				      "No connection to the package server",
				      "", &a->offline_text, b),
			    "offline");
	gtk_stack_add_named(GTK_STACK(a->panes),
			    spinner_page("Fetching the list of applications"
					 "\xe2\x80\xa6"),
			    "wait");
	pk_ui_fill(main, a->panes);
	pk_ui_fill(h, main);
	return h;
}

/* ---- an application's page -------------------------------------------------------- */

static void start_change(App *a);

static void on_open(GtkWidget *w, gpointer data)
{
	App *a = data;
	const struct lp_package *p =
		pk_store_find(a->store, g_object_get_data(G_OBJECT(w), "pk-id"));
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

static GtkWidget *open_button(App *a, const struct lp_package *p,
			      const char *classes)
{
	GtkWidget *b = pk_ui_button("Open", NULL, classes);

	g_object_set_data_full(G_OBJECT(b), "pk-id", g_strdup(p->id), g_free);
	g_signal_connect(b, "clicked", G_CALLBACK(on_open), a);
	return b;
}

static void on_change(GtkWidget *w, gpointer data)
{
	start_change(data);
}

static void need_row(App *a, const char *symbol, const char *name,
		     const char *detail, const char *state, gboolean new)
{
	GtkWidget *r = pk_ui_box(GTK_ORIENTATION_HORIZONTAL, 12, "st-row");
	GtkWidget *v = pk_ui_box(GTK_ORIENTATION_VERTICAL, 1, NULL);
	GtkWidget *i = pk_ui_symbol(symbol, 16), *l;

	pk_ui_class(i, new ? "pk-need-new" : "pk-need-here");
	pk_ui_add(r, i);
	pk_ui_add(v, pk_ui_label(name, "st-row-title"));
	if (detail && *detail) {
		l = pk_ui_text(detail, "st-row-detail");
		pk_ui_add(v, l);
	}
	gtk_widget_set_valign(v, GTK_ALIGN_CENTER);
	pk_ui_fill(r, v);
	l = pk_ui_label(state, new ? NULL : "pk-dim");
	gtk_label_set_ellipsize(GTK_LABEL(l), PANGO_ELLIPSIZE_NONE);
	pk_ui_add(r, l);
	pk_ui_add(a->needs, r);
}

static const struct lp_op *planned_op(const App *a, const char *id)
{
	for (size_t i = 0; a->plan && i < a->plan->nops; i++)
		if (!strcmp(a->plan->ops[i].id, id))
			return &a->plan->ops[i];
	return NULL;
}

static void need_op(App *a, const struct lp_op *o)
{
	char *size = pk_size(o->size_change > 0 ? (guint64)o->size_change : 0);
	char *state = o->kind == LP_OP_UPDATE ?
			      g_strdup("Is updated too") :
			      g_strdup_printf("Is installed too \xc2\xb7 %s",
					      size);

	need_row(a, "likeos-add-symbolic", o->name, NULL, state, TRUE);
	g_free(state);
	g_free(size);
}

/* What it needs: its libraries one by one, new ones first, and the parts of
 * LikeOS, which are always there, in one line. */
static void fill_needs(App *a, const struct lp_package *p)
{
	GPtrArray *parts = g_ptr_array_new_with_free_func(g_free);
	gboolean settled = a->planned || pk_package_state(p) == PK_IS_INSTALLED;

	pk_ui_empty(a->needs);
	for (size_t i = 0; a->plan && i < a->plan->nops; i++)
		if (strcmp(a->plan->ops[i].id, p->id))
			need_op(a, &a->plan->ops[i]);
	for (size_t i = 0; i < p->ndeps; i++) {
		const char *id = p->deps[i].name;
		const struct lp_package *d = pk_store_find(a->store, id);
		char *name;

		if (planned_op(a, id))
			continue;
		name = pk_store_name(a->store, id);
		if (pk_store_is_part(a->store, id)) {
			g_ptr_array_add(parts, name);
			continue;
		}
		need_row(a, d && d->installed ? "likeos-check-symbolic" :
						"likeos-more-symbolic",
			 name, NULL,
			 d && d->installed ? "Is already here" :
			 settled	   ? "Is missing" :
					     "\xe2\x80\xa6", FALSE);
		g_free(name);
	}
	if (parts->len) {
		char *s = pk_join((const char *const *)parts->pdata,
				  parts->len, 7);

		need_row(a, "likeos-check-symbolic", "Parts of LikeOS", s,
			 "Are already here", FALSE);
		g_free(s);
	} else if (!p->ndeps) {
		need_row(a, "likeos-check-symbolic",
			 "Nothing besides LikeOS itself", NULL, "", FALSE);
	}
	g_ptr_array_free(parts, TRUE);
	gtk_widget_show_all(a->needs);
}

/* The button and the line under it, once the plan is known. */
static void fill_change(App *a, const struct lp_package *p)
{
	char *size, *text;

	if (!a->change)
		return;
	pk_ui_class(a->download, NULL);
	gtk_style_context_remove_class(
		gtk_widget_get_style_context(a->download), "pk-error");
	if (a->planned && a->plan) {
		if (a->plan->download_size) {
			size = pk_size(a->plan->download_size);
			text = g_strdup_printf("%s to download", size);
			g_free(size);
		} else {
			text = g_strdup("Nothing to download");
		}
		gtk_widget_set_sensitive(a->change, TRUE);
	} else if (a->planned) {
		text = g_strdup(a->plan_error.text);
		pk_ui_class(a->download, "pk-error");
		gtk_widget_set_tooltip_text(a->download,
					    a->plan_error.detail);
		gtk_widget_set_sensitive(a->change, a->plan_error.again);
	} else {
		text = g_strdup("Checking what it needs\xe2\x80\xa6");
		gtk_widget_set_sensitive(a->change, FALSE);
	}
	gtk_label_set_text(GTK_LABEL(a->download), text);
	g_free(text);
	(void)p;
}

static const char *change_name(App *a, const struct lp_package *p)
{
	const struct lp_op *o = planned_op(a, p->id);

	if (o)
		return o->kind == LP_OP_UPDATE ? "Update" : "Install";
	return p->installed ? "Update" : "Install";
}

static GtkWidget *facts_new(App *a, const struct lp_package *p)
{
	GtkWidget *c = pk_ui_box(GTK_ORIENTATION_VERTICAL, 0, "st-card pk-facts");
	const struct lp_op *o = planned_op(a, p->id);
	const char *new = o && *o->version ? o->version : p->available_version;
	char *s;

	if (p->installed && *new && strcmp(new, p->installed_version))
		s = pk_version_step(p->installed_version, new);
	else
		s = pk_version_short(*p->installed_version ?
					     p->installed_version :
					     p->version);
	pk_ui_add(c, pk_ui_fact("Version", s));
	g_free(s);
	if (p->installed_size) {
		s = pk_size(p->installed_size);
		pk_ui_add(c, pk_ui_fact("Size on the disk", s));
		g_free(s);
	}
	pk_ui_add(c, pk_ui_fact("Publisher", p->publisher));
	pk_ui_add(c, pk_ui_fact("Licence", p->license));
	pk_ui_add(c, pk_ui_fact("Kind", category_name(p->category)));
	pk_ui_add(c, pk_ui_fact("Installed in", "/Applications/"));
	pk_ui_add(c, pk_ui_fact("For", "All users of this computer"));
	if (*p->homepage)
		pk_ui_add(c, pk_ui_fact("Website", p->homepage));
	if (a->file_name)
		pk_ui_add(c, pk_ui_fact("Package file", a->file_name));
	return c;
}

/* The page anew, from the package and what is known of the plan. */
static void fill_page(App *a, const struct lp_package *p)
{
	GtkWidget *top = pk_ui_box(GTK_ORIENTATION_HORIZONTAL, 22,
				   "pk-page-top");
	GtkWidget *v = pk_ui_box(GTK_ORIENTATION_VERTICAL, 2, NULL);
	GtkWidget *act = pk_ui_box(GTK_ORIENTATION_VERTICAL, 6, NULL);
	GtkWidget *row = pk_ui_box(GTK_ORIENTATION_HORIZONTAL, 8, NULL);
	GtkWidget *cols = pk_ui_box(GTK_ORIENTATION_HORIZONTAL, 28,
				    "pk-columns");
	GtkWidget *left = pk_ui_box(GTK_ORIENTATION_VERTICAL, 0, NULL);
	GtkWidget *right = pk_ui_box(GTK_ORIENTATION_VERTICAL, 0, NULL);
	GtkWidget *shot, *l, *focus = NULL;
	gboolean change = pk_package_state(p) != PK_IS_INSTALLED;
	char *s;

	/* A file is offered as long as there is a plan for it. */
	if (a->fd >= 0)
		change = a->plan != NULL || a->plan_error.text != NULL;
	pk_ui_empty(a->page);
	a->change = a->download = NULL;

	pk_ui_add(top, pk_ui_icon(p, 96));
	l = pk_ui_text(p->name, "st-hub-title");
	pk_ui_add(v, l);
	pk_ui_add(v, pk_ui_text(p->summary, "pk-summary"));
	s = g_strdup_printf("From %s", p->publisher);
	if (*p->publisher)
		pk_ui_add(v, pk_ui_label(s, "pk-dim"));
	g_free(s);
	gtk_widget_set_valign(v, GTK_ALIGN_CENTER);
	pk_ui_fill(top, v);

	gtk_widget_set_valign(act, GTK_ALIGN_CENTER);
	gtk_widget_set_halign(row, GTK_ALIGN_END);
	if (p->installed && pk_ui_can_open(p)) {
		l = open_button(a, p, change ? "pk-wide" :
					       "pk-wide suggested-action");
		pk_ui_add(row, l);
		focus = l;
	}
	if (change) {
		a->change = pk_ui_button(change_name(a, p), NULL,
					 "pk-wide suggested-action");
		g_signal_connect(a->change, "clicked", G_CALLBACK(on_change),
				 a);
		pk_ui_add(row, a->change);
		focus = a->change;
	}
	pk_ui_add(act, row);
	if (change) {
		a->download = pk_ui_text("", "pk-dim");
		gtk_label_set_xalign(GTK_LABEL(a->download), 1);
		gtk_label_set_justify(GTK_LABEL(a->download),
				      GTK_JUSTIFY_RIGHT);
		gtk_label_set_max_width_chars(GTK_LABEL(a->download), 34);
		pk_ui_add(act, a->download);
	} else {
		l = pk_ui_box(GTK_ORIENTATION_HORIZONTAL, 6, "pk-here");
		pk_ui_add(l, pk_ui_symbol("likeos-check-symbolic", 14));
		pk_ui_add(l, pk_ui_label("Installed", NULL));
		gtk_widget_set_halign(l, GTK_ALIGN_END);
		pk_ui_add(act, l);
	}
	pk_ui_add(top, act);
	pk_ui_add(a->page, top);

	shot = pk_ui_picture(p->screenshot_file, 560, 340);
	if (shot) {
		GtkWidget *f = pk_ui_box(GTK_ORIENTATION_VERTICAL, 0,
					 "pk-shot");

		pk_ui_add(f, shot);
		gtk_widget_set_halign(f, GTK_ALIGN_START);
		gtk_widget_set_margin_bottom(f, 18);
		pk_ui_add(left, f);
	}
	if (*p->description) {
		char **para = g_strsplit(p->description, "\n\n", -1);

		for (char **i = para; *i; i++) {
			l = pk_ui_text(*i, "pk-description");
			gtk_label_set_max_width_chars(GTK_LABEL(l), 80);
			pk_ui_add(left, l);
		}
		g_strfreev(para);
	}
	pk_ui_add(left, pk_ui_label("What it needs", "st-heading"));
	a->needs = pk_ui_box(GTK_ORIENTATION_VERTICAL, 0, "st-card pk-needs");
	pk_ui_add(left, a->needs);
	pk_ui_fill(cols, left);
	pk_ui_add(right, facts_new(a, p));
	gtk_widget_set_size_request(right, 236, -1);
	pk_ui_add(cols, right);
	pk_ui_add(a->page, cols);

	fill_needs(a, p);
	fill_change(a, p);
	gtk_widget_show_all(a->page);
	if (focus && gtk_widget_get_sensitive(focus) && on_page(a, "page"))
		gtk_widget_grab_focus(focus);
}

static void on_plan(PkBackend *b, struct lpc_result *r, gpointer data)
{
	App *a = data;
	const struct lp_package *p;

	a->planned = TRUE;
	if (r->status) {
		pk_error_set(&a->plan_error, r->status, r->message);
	} else {
		pk_error_clear(&a->plan_error);
		a->plan = r->plan;
		r->plan = NULL;
	}
	p = shown(a);
	if (p && on_page(a, "page"))
		fill_page(a, p);
}

static void make_plan(App *a)
{
	const struct lp_package *p = shown(a);
	const char *ids[2] = { p->id, NULL };

	lpc_plan_free(a->plan);
	a->plan = NULL;
	a->planned = FALSE;
	pk_error_clear(&a->plan_error);
	if (pk_package_state(p) != PK_IS_INSTALLED)
		pk_plan(a->store->b,
			p->installed ? LPC_UPDATE : LPC_INSTALL, ids, 0,
			on_plan, a);
}

static void show_trouble(App *a, PkArt art, const char *title,
			 const PkError *e);

#define NO_TELLING "This application cannot be looked up now"

static void show_package(App *a, const char *id)
{
	const struct lp_package *p;
	char *own = g_strdup(id);	/* it may be of the page that goes */

	forget_shown(a);
	a->id = own;
	/* The list is not here yet: on_store() comes back to it. */
	if (!a->store->loaded) {
		go(a, "wait");
		return;
	}
	p = pk_store_find(a->store, a->id);
	if (!p) {
		PkError e = { 0 };

		if (a->store->fetching) {
			go(a, "wait");
			return;
		}
		/* Without a new list there is no telling what is in it. */
		if (a->store->load_failed || a->store->fetch_failed) {
			show_trouble(a, PK_ART_OFFLINE, NO_TELLING,
				     a->store->load_failed ?
					     &a->store->load_error :
					     &a->store->error);
			return;
		}
		if (a->store->index_time) {
			pk_error_set(&e, LP_ENOTFOUND, NULL);
			show_trouble(a, PK_ART_NOTHING,
				     "This application is not in the list", &e);
		} else {
			pk_error_set(&e, LP_ENETWORK, NULL);
			show_trouble(a, PK_ART_OFFLINE, NO_TELLING, &e);
		}
		pk_error_clear(&e);
		return;
	}
	make_plan(a);
	go(a, "page");
	fill_page(a, p);
	gtk_adjustment_set_value(gtk_scrolled_window_get_vadjustment(
		GTK_SCROLLED_WINDOW(a->page_scroll)), 0);
}

static void on_file(PkBackend *b, struct lpc_result *r, gpointer data)
{
	App *a = data;
	PkError e = { 0 };
	char *title;

	a->planned = TRUE;
	if (r->packages.n) {
		a->file = r->packages.v[0];
		memset(&r->packages.v[0], 0, sizeof(r->packages.v[0]));
	}
	/* Already here: the page says so. */
	if (!r->status || (r->status == LP_ENOTHING && a->file.id)) {
		a->plan = r->plan;
		r->plan = NULL;
		go(a, "page");
		fill_page(a, &a->file);
		return;
	}
	pk_error_set(&e, r->status, r->message);
	if (a->file.id) {
		a->plan_error = e;
		go(a, "page");
		fill_page(a, &a->file);
		return;
	}
	title = g_strdup_printf("\xe2\x80\x9c%s\xe2\x80\x9d cannot be installed",
				a->file_name);
	show_trouble(a, PK_ART_FAIL, title, &e);
	g_free(title);
	pk_error_clear(&e);
}

static void show_file(App *a, const char *path)
{
	struct stat st;
	PkError e = { 0 };
	int fd;

	forget_shown(a);
	/* O_NONBLOCK: a pipe with nobody at the other end. */
	fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOCTTY);
	if (fd < 0 || fstat(fd, &st) || !S_ISREG(st.st_mode)) {
		e.detail = pk_sentence(fd < 0 ? g_strerror(errno) :
						"this is not a file");
		if (fd >= 0)
			close(fd);
		e.text = g_strdup_printf("%s cannot be read.", path);
		show_trouble(a, PK_ART_FAIL, "The file cannot be opened", &e);
		pk_error_clear(&e);
		return;
	}
	a->fd = fd;
	a->file_name = g_path_get_basename(path);
	go(a, "wait");
	pk_plan_file(a->store->b, fd, 0, on_file, a);
}

/* ---- a change ------------------------------------------------------------------------ */

static GtkWidget *centred_new(void)
{
	GtkWidget *v = pk_ui_box(GTK_ORIENTATION_VERTICAL, 10, "pk-centre");

	gtk_widget_set_valign(v, GTK_ALIGN_CENTER);
	gtk_widget_set_halign(v, GTK_ALIGN_CENTER);
	return v;
}

static GtkWidget *centred_text(const char *text, const char *classes)
{
	GtkWidget *l = pk_ui_text(text, classes);

	gtk_label_set_xalign(GTK_LABEL(l), 0.5);
	gtk_label_set_justify(GTK_LABEL(l), GTK_JUSTIFY_CENTER);
	gtk_label_set_max_width_chars(GTK_LABEL(l), 56);
	return l;
}

static void on_moved(PkJob *j, gpointer data)
{
	App *a = data;

	gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(a->bar),
				      j->progress.fraction);
	gtk_label_set_text(GTK_LABEL(a->work_text),
			   j->stopping ? "Stopping\xe2\x80\xa6" :
			   j->running  ? j->progress.text :
					 "Waiting for you\xe2\x80\xa6");
	gtk_widget_set_sensitive(a->cancel, j->running && !j->stopping &&
						    j->progress.can_cancel);
	/* It could not have the focus while it could not be pressed. */
	if (gtk_widget_get_sensitive(a->cancel) &&
	    !gtk_window_get_focus(GTK_WINDOW(a->win)))
		gtk_widget_grab_focus(a->cancel);
}

static void on_cancel(GtkWidget *w, gpointer data)
{
	App *a = data;

	if (a->store->job)
		pk_job_cancel(a->store->job);
}

static void fill_work(App *a, const struct lp_package *p,
		      enum lpc_operation op)
{
	char *title = pk_doing(op, p->name);
	GtkWidget *b;

	pk_ui_empty(a->work);
	pk_ui_add(a->work, pk_ui_icon(p, 96));
	a->work_title = centred_text(title, "st-hub-title");
	gtk_widget_set_margin_top(a->work_title, 8);
	pk_ui_add(a->work, a->work_title);
	a->bar = gtk_progress_bar_new();
	pk_ui_class(a->bar, "pk-progress");
	gtk_widget_set_size_request(a->bar, 420, -1);
	gtk_widget_set_margin_top(a->bar, 14);
	pk_ui_add(a->work, a->bar);
	a->work_text = gtk_label_new("");
	gtk_label_set_ellipsize(GTK_LABEL(a->work_text), PANGO_ELLIPSIZE_END);
	pk_ui_class(a->work_text, "pk-dim");
	pk_ui_add(a->work, a->work_text);
	b = pk_ui_button("Cancel", NULL, "pk-wide");
	gtk_widget_set_halign(b, GTK_ALIGN_CENTER);
	gtk_widget_set_margin_top(b, 14);
	g_signal_connect(b, "clicked", G_CALLBACK(on_cancel), a);
	pk_ui_add(a->work, b);
	a->cancel = b;
	gtk_widget_show_all(a->work);
	g_free(title);
}

/* What was shown before, from the start. */
static void show_again(App *a)
{
	char *id, *path;

	/* From the start: the plan has gone with the failure. */
	if (a->fd >= 0) {
		int fd = fcntl(a->fd, F_DUPFD_CLOEXEC, 3);

		path = g_strdup(a->file_name);
		forget_shown(a);
		a->fd = fd;
		a->file_name = path;
		go(a, "wait");
		pk_plan_file(a->store->b, fd, 0, on_file, a);
		return;
	}
	if (!a->id)
		return;
	id = g_strdup(a->id);
	show_package(a, id);
	g_free(id);
}

static void on_again(GtkWidget *w, gpointer data)
{
	App *a = data;

	/* A list without it, or none: only a new one can help. */
	if (a->fd < 0 && !shown(a))
		pk_store_fetch(a->store);
	show_again(a);
}

static void result_buttons(App *a, GtkWidget *first)
{
	GtkWidget *row = pk_ui_box(GTK_ORIENTATION_HORIZONTAL, 10, NULL);
	GtkWidget *b = pk_ui_button("All applications", NULL,
				    first ? "pk-wide" :
					    "pk-wide suggested-action");

	gtk_widget_set_halign(row, GTK_ALIGN_CENTER);
	gtk_widget_set_margin_top(row, 14);
	g_signal_connect_swapped(b, "clicked", G_CALLBACK(show_catalogue), a);
	pk_ui_add(row, b);
	if (first)
		pk_ui_add(row, first);
	pk_ui_add(a->result, row);
	gtk_widget_show_all(a->result);
	go(a, "result");
	gtk_widget_grab_focus(first ? first : b);
}

static void show_trouble(App *a, PkArt art, const char *title,
			 const PkError *e)
{
	GtkWidget *more = pk_ui_details(e->detail), *b = NULL;
	gboolean big = art < PK_ART_OK;

	pk_ui_empty(a->result);
	pk_ui_add(a->result, pk_art_new(art, big ? 200 : 72, big ? 160 : 72));
	pk_ui_add(a->result, centred_text(title, "st-hub-title"));
	pk_ui_add(a->result, centred_text(e->text, "pk-empty-text"));
	if (more) {
		gtk_widget_set_halign(more, GTK_ALIGN_CENTER);
		pk_ui_add(a->result, more);
	}
	if (e->again && (a->fd >= 0 || a->id)) {
		b = pk_ui_button("Try again", NULL, "pk-wide suggested-action");
		g_signal_connect(b, "clicked", G_CALLBACK(on_again), a);
	}
	result_buttons(a, b);
}

/* The picture of the application with a mark on its corner. */
static GtkWidget *marked_icon(const struct lp_package *p, PkArt art)
{
	GtkWidget *o = gtk_overlay_new(), *m = pk_art_new(art, 40, 40);

	gtk_container_add(GTK_CONTAINER(o), pk_ui_icon(p, 96));
	gtk_widget_set_halign(m, GTK_ALIGN_END);
	gtk_widget_set_valign(m, GTK_ALIGN_END);
	gtk_overlay_add_overlay(GTK_OVERLAY(o), m);
	gtk_widget_set_size_request(o, 120, 108);
	gtk_widget_set_halign(o, GTK_ALIGN_CENTER);
	return o;
}

static void show_success(App *a, const struct lp_package *p,
			 enum lpc_operation op)
{
	char *title = pk_did(op, p->name);
	gboolean open = p->desktop_entry && *p->desktop_entry;

	pk_ui_empty(a->result);
	pk_ui_add(a->result, marked_icon(p, PK_ART_OK));
	pk_ui_add(a->result, centred_text(title, "st-hub-title"));
	pk_ui_add(a->result,
		  centred_text(op != LPC_INSTALL ?
				       "The new version is used from the next "
				       "start on.  The one before is kept: the "
				       "application manager can bring it back." :
			       open ? "It is in the launcher now, under "
				      "\xe2\x80\x9c" "All apps\xe2\x80\x9d." :
				      "It has no window of its own: it is used "
				      "from a terminal.",
			       "pk-empty-text"));
	result_buttons(a, open ? open_button(a, p, "pk-wide suggested-action") :
				 NULL);
	g_free(title);
}

static gboolean quit_soon(gpointer data)
{
	gtk_widget_destroy(((App *)data)->win);
	return G_SOURCE_REMOVE;
}

static void on_done(PkJob *j, int status, const PkError *e, gpointer data)
{
	App *a = data;
	const struct lp_package *p = shown(a);

	if (a->closing) {
		g_idle_add(quit_soon, a);
		return;
	}
	if (status == LP_OK && p) {
		show_success(a, p, j->op);
		if (!gtk_window_is_active(GTK_WINDOW(a->win)))
			gtk_window_set_urgency_hint(GTK_WINDOW(a->win), TRUE);
		return;
	}
	if (status == LP_ECANCELLED) {
		show_again(a);
		return;
	}
	if (p) {
		char *title = pk_could_not(j->op, p->name);

		pk_ui_empty(a->result);
		show_trouble(a, PK_ART_FAIL, title, e);
		g_free(title);
	} else {
		show_trouble(a, PK_ART_FAIL, "It did not work", e);
	}
}

static void start_change(App *a)
{
	const struct lp_package *p = shown(a);
	const char *ids[2];
	PkJobHandlers h = { on_moved, on_done, a };
	struct lpc_plan *plan;
	const struct lp_op *o;
	enum lpc_operation op;

	if (!p || a->store->job)
		return;
	/* It did not work out: look again, that is all there is to do. */
	if (!a->plan) {
		show_again(a);
		return;
	}
	o = planned_op(a, p->id);
	op = o && o->kind == LP_OP_UPDATE ? LPC_UPDATE : LPC_INSTALL;
	ids[0] = p->id;
	ids[1] = NULL;
	fill_work(a, p, op);
	go(a, "work");
	gtk_widget_grab_focus(a->cancel);
	plan = g_steal_pointer(&a->plan);
	pk_job_start(a->store, GTK_WINDOW(a->win), op, ids, p->name, a->fd,
		     plan, &h);
}

/* ---- the window ------------------------------------------------------------------------- */

static void on_store(gpointer data)
{
	App *a = data;
	PkStore *s = a->store;
	const struct lp_package *p;

	if (!s || !s->loaded)
		return;
	fill_categories(a);
	fill_notice(a);
	if (on_page(a, "work"))
		return;
	if (s->lost) {
		if (!on_page(a, "lost")) {
			gtk_stack_set_visible_child_name(GTK_STACK(a->pages),
							 "lost");
			gtk_widget_set_sensitive(a->head, FALSE);
			gtk_widget_set_sensitive(a->search, FALSE);
		}
		return;
	}
	fill_cards(a);
	if (on_page(a, "lost") || on_page(a, "wait")) {
		if (a->fd >= 0) {
			if (on_page(a, "lost"))
				show_again(a);
		} else if (a->id) {
			show_again(a);
		} else {
			show_catalogue(a);
		}
		return;
	}
	if (!on_page(a, "page") || a->fd >= 0)
		return;
	p = shown(a);
	if (!p) {
		show_catalogue(a);
		return;
	}
	make_plan(a);
	fill_page(a, p);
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

	if (e->keyval == GDK_KEY_f && mod == GDK_CONTROL_MASK) {
		gtk_widget_grab_focus(a->search);
		return TRUE;
	}
	if ((e->keyval == GDK_KEY_Escape && !mod) ||
	    (e->keyval == GDK_KEY_Left && mod == GDK_MOD1_MASK)) {
		go_back(a);
		return TRUE;
	}
	if ((e->keyval == GDK_KEY_q || e->keyval == GDK_KEY_w) &&
	    mod == GDK_CONTROL_MASK) {
		gtk_window_close(GTK_WINDOW(w));
		return TRUE;
	}
	return FALSE;
}

static gboolean on_focus(GtkWidget *w, GdkEventFocus *e, gpointer data)
{
	gtk_window_set_urgency_hint(GTK_WINDOW(w), FALSE);
	return FALSE;
}

static void on_destroy(GtkWidget *w, gpointer data)
{
	App *a = data;

	if (a->columns_idle)
		g_source_remove(a->columns_idle);
	forget_shown(a);
	pk_store_free(a->store);
	g_free(a->next_id);
	g_free(a->next_file);
	/* The program is this window. */
	a->win = NULL;
	a->store = NULL;
}

static GtkWidget *lost_new(void)
{
	return pk_ui_blank(PK_ART_OFFLINE, "Applications cannot be shown now",
			 "The part of LikeOS that installs applications is not "
			 "running.  This page goes on by itself as soon as it "
			 "does; restarting the computer starts it too.",
			 NULL, NULL);
}

static void window_new(App *a, PkBackend *b)
{
	GtkWidget *all = pk_ui_box(GTK_ORIENTATION_VERTICAL, 0, NULL);

	a->fd = -1;
	a->category = "";
	a->win = gtk_application_window_new(a->app);
	pk_ui_class(a->win, "st-window pk-window");
	gtk_window_set_title(GTK_WINDOW(a->win), TITLE);
	gtk_window_set_icon_name(GTK_WINDOW(a->win), ICON);
	gtk_window_set_default_size(GTK_WINDOW(a->win), 960, 660);

	pk_ui_add(all, header_new(a));
	a->pages = gtk_stack_new();
	gtk_stack_set_homogeneous(GTK_STACK(a->pages), FALSE);
	gtk_stack_add_named(GTK_STACK(a->pages),
			    spinner_page("One moment\xe2\x80\xa6"), "wait");
	gtk_stack_add_named(GTK_STACK(a->pages), catalogue_new(a),
			    "catalogue");
	a->page = pk_ui_box(GTK_ORIENTATION_VERTICAL, 0, "pk-page");
	a->page_scroll = pk_ui_scroll(a->page);
	gtk_stack_add_named(GTK_STACK(a->pages), a->page_scroll, "page");
	a->work = centred_new();
	gtk_stack_add_named(GTK_STACK(a->pages), a->work, "work");
	a->result = centred_new();
	gtk_stack_add_named(GTK_STACK(a->pages), a->result, "result");
	gtk_stack_add_named(GTK_STACK(a->pages), lost_new(), "lost");
	pk_ui_fill(all, a->pages);
	gtk_container_add(GTK_CONTAINER(a->win), all);

	g_signal_connect(a->search, "search-changed", G_CALLBACK(on_search),
			 a);
	g_signal_connect(a->search, "activate", G_CALLBACK(on_search_enter),
			 a);
	g_signal_connect(a->win, "delete-event", G_CALLBACK(on_delete), a);
	g_signal_connect(a->win, "key-press-event", G_CALLBACK(on_key), a);
	g_signal_connect(a->win, "focus-in-event", G_CALLBACK(on_focus), a);
	g_signal_connect(a->win, "destroy", G_CALLBACK(on_destroy), a);
	gtk_widget_show_all(all);
	a->store = pk_store_new(b, on_store, a);
	go(a, "wait");
}

/* ---- the program ---------------------------------------------------------------------------- */

static int on_command_line(GApplication *app, GApplicationCommandLine *cl,
			   gpointer data)
{
	App *a = data;
	GVariantDict *o = g_application_command_line_get_options_dict(cl);
	const char *id = NULL, *mock = NULL;
	const char **files = NULL;
	char *path = NULL;

	g_variant_dict_lookup(o, "package", "&s", &id);
	g_variant_dict_lookup(o, "mock", "&s", &mock);
	if (g_variant_dict_lookup(o, G_OPTION_REMAINING, "^a&ay", &files) &&
	    files[0]) {
		GFile *f = g_application_command_line_create_file_for_arg(
			cl, files[0]);

		path = g_file_get_path(f);
		if (!path)
			path = g_strdup(files[0]);
		g_object_unref(f);
	}
	g_free(files);

	if (!a->win) {
#ifdef PK_WITH_MOCK
		window_new(a, mock ? pk_backend_mock_new(mock) :
				     pk_backend_real_new());
#else
		window_new(a, pk_backend_real_new());
#endif
	}
	if (a->store->job) {
		/* Not while something is being changed; afterwards. */
		if (path || id) {
			g_free(a->next_file);
			g_free(a->next_id);
			a->next_file = g_steal_pointer(&path);
			a->next_id = g_strdup(id);
		}
		a->closing = FALSE;
	} else if (path) {
		show_file(a, path);
	} else if (id && *id) {
		show_package(a, id);
	}
	g_free(path);
	gtk_window_present_with_time(GTK_WINDOW(a->win), GDK_CURRENT_TIME);
	return 0;
}

static int on_local_options(GApplication *app, GVariantDict *o, gpointer data)
{
	if (!g_variant_dict_contains(o, "version"))
		return -1;
	g_print("likeos-package-installer %s\n", PK_VERSION);
	return 0;
}

int main(int argc, char **argv)
{
	GApplicationFlags flags = G_APPLICATION_HANDLES_COMMAND_LINE;
	const GOptionEntry options[] = {
		{ "package", 'p', 0, G_OPTION_ARG_STRING, NULL,
		  "Show this application", "ID" },
#ifdef PK_WITH_MOCK
		{ "mock", 0, 0, G_OPTION_ARG_STRING, NULL,
		  "Made-up packages, for tests and pictures", "SCENARIO" },
#endif
		{ "version", 0, 0, G_OPTION_ARG_NONE, NULL,
		  "Print the version and exit", NULL },
		{ G_OPTION_REMAINING, 0, 0, G_OPTION_ARG_FILENAME_ARRAY, NULL,
		  NULL, "[FILE.lpkg]" },
		{ NULL, 0, 0, 0, NULL, NULL, NULL },
	};
	App a = { 0 };
	int status;

	if (!g_getenv("DBUS_SESSION_BUS_ADDRESS"))
		flags |= G_APPLICATION_NON_UNIQUE;
	g_set_prgname("likeos-package-installer");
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

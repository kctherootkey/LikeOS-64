// LikeOS -- Device Viewer: the window.
//
// Menus (File, Device, View, Help) over a bar of commands -- Properties,
// Scan for changes, and at its right end the count of devices without a
// driver, which narrows the list to them -- over the tree of devices and a
// status line.
//
// The tree starts at the computer's name.  By category, the categories
// follow in alphabetical order, each with its devices; a category holding a
// device without a driver carries the same badge as that device and is
// opened at the start.  By connection, every device hangs from what it is
// attached to: PCI functions from their bridges and the firmware's PCI
// root, USB devices from their controller, drives from theirs, input
// devices from the device they are on, firmware devices from their
// firmware parent.  Devices the firmware lists as switched off, and the
// parts of the firmware's own description, show only with View > Show
// hidden devices.
//
// The list is gathered on a worker thread (dv_scan_run) at the start, on
// Scan for changes, when devd reports a drive plugged in or out, when the
// kernel's device lists change (dv-watch.h) and when a screen comes or
// goes.  The window never waits for it; the tree is rebuilt when it is
// back, keeping what was open and selected.
//
// The view and the window's size are kept in
// $XDG_CONFIG_HOME/likeos-deviceviewer/settings.ini.
//
// Copyright (C) 2026 The LikeOS Project

#include <string.h>

#include <X11/Xlib.h>
#include <X11/extensions/Xrandr.h>
#include <gdk/gdkx.h>

#include "dv-app.h"
#include "dv-edid.h"
#include "dv-glyphs.h"
#include "dv-watch.h"

#define GROUP "Device Viewer"
#define SCAN_DELAY_MS 300

enum {
	COL_GLYPH,
	COL_BADGE,
	COL_TEXT,
	COL_KEY,	/* "root", "cat:<n>" or a device id */
	COL_SENSITIVE,
	N_COLS
};

static struct {
	GtkApplication *app;
	GtkWindow *win;
	GtkTreeView *tree;
	GtkTreeStore *store;
	GtkWidget *props_btn, *scan_btn, *summary_btn, *summary_glyph,
		*summary_label, *status, *when, *spinner;
	DvScan *scan;
	gboolean scanning, scan_again, first_fill;
	guint scan_timer;
	DvWatch *watch;
	gboolean by_connection, show_hidden, only_missing;
	GKeyFile *settings;
	int width, height;
	gboolean maximized;
} W;

GtkWindow *dv_main_window(void)
{
	return W.win;
}

DvScan *dv_window_scan(void)
{
	return W.scan;
}

/* ---- settings ----------------------------------------------------------- */

static char *settings_path(void)
{
	return g_build_filename(g_get_user_config_dir(), "likeos-deviceviewer",
				"settings.ini", NULL);
}

static void settings_load(void)
{
	char *path = settings_path();

	W.settings = g_key_file_new();
	g_key_file_load_from_file(W.settings, path, G_KEY_FILE_NONE, NULL);
	g_free(path);
}

static gboolean settings_bool(const char *key, gboolean def)
{
	GError *err = NULL;
	gboolean v = g_key_file_get_boolean(W.settings, GROUP, key, &err);

	if (err) {
		g_error_free(err);
		return def;
	}
	return v;
}

static int settings_int(const char *key, int def)
{
	GError *err = NULL;
	int v = g_key_file_get_integer(W.settings, GROUP, key, &err);

	if (err) {
		g_error_free(err);
		return def;
	}
	return v;
}

static void settings_save(void)
{
	char *path = settings_path();
	char *dir = g_path_get_dirname(path);

	g_key_file_set_boolean(W.settings, GROUP, "by-connection",
			       W.by_connection);
	g_key_file_set_boolean(W.settings, GROUP, "show-hidden", W.show_hidden);
	if (W.width > 0 && W.height > 0) {
		g_key_file_set_integer(W.settings, GROUP, "width", W.width);
		g_key_file_set_integer(W.settings, GROUP, "height", W.height);
	}
	g_key_file_set_boolean(W.settings, GROUP, "maximized", W.maximized);
	g_mkdir_with_parents(dir, 0700);
	g_key_file_save_to_file(W.settings, path, NULL);
	g_free(dir);
	g_free(path);
}

/* ---- filling the tree --------------------------------------------------- */

static gboolean wanted(const DvDevice *d)
{
	if (d->hidden && !W.show_hidden)
		return FALSE;
	if (W.only_missing && d->status != DV_ST_NO_DRIVER &&
	    d->status != DV_ST_FAILED && d->status != DV_ST_PROBLEM)
		return FALSE;
	return TRUE;
}

static void add_row(GtkTreeIter *it, GtkTreeIter *parent, DvGlyph g,
		    DvBadge b, const char *text, const char *key,
		    gboolean sensitive)
{
	gtk_tree_store_append(W.store, it, parent);
	gtk_tree_store_set(W.store, it, COL_GLYPH, (int)g, COL_BADGE, (int)b,
			   COL_TEXT, text, COL_KEY, key, COL_SENSITIVE,
			   sensitive, -1);
}

static void add_device_row(GtkTreeIter *it, GtkTreeIter *parent,
			   const DvDevice *d)
{
	add_row(it, parent, dv_glyph_for_category(d->category),
		dv_badge_for_status(d->status), d->name, d->id, !d->hidden);
}

static void fill_by_category(GtkTreeIter *root)
{
	DvScan *s = W.scan;
	guint i = 0;

	while (i < s->devices->len) {
		DvDevice *first = g_ptr_array_index(s->devices, i);
		DvCategory cat = first->category;
		guint end = i;
		int missing = 0, failed = 0, shown = 0;
		GtkTreeIter ci, di;
		char key[16];

		while (end < s->devices->len &&
		       ((DvDevice *)g_ptr_array_index(s->devices, end))
				       ->category == cat) {
			DvDevice *d = g_ptr_array_index(s->devices, end);

			if (wanted(d)) {
				shown++;
				missing += d->status == DV_ST_NO_DRIVER;
				failed += d->status == DV_ST_FAILED ||
					  d->status == DV_ST_PROBLEM;
			}
			end++;
		}
		if (shown) {
			g_snprintf(key, sizeof(key), "cat:%d", (int)cat);
			add_row(&ci, root, dv_glyph_for_category(cat),
				failed	? DV_BADGE_PROBLEM :
				missing ? DV_BADGE_NO_DRIVER :
					  DV_BADGE_NONE,
				dv_category_name(cat), key, TRUE);
			for (guint k = i; k < end; k++) {
				DvDevice *d = g_ptr_array_index(s->devices, k);

				if (wanted(d))
					add_device_row(&di, &ci, d);
			}
		}
		i = end;
	}
}

/* By connection: the parent a shown device hangs from -- its nearest
 * ancestor that is shown too. */
static const char *shown_parent(GHashTable *keep, const DvDevice *d)
{
	const char *p = d->parent;
	int depth = 0;

	while (p && depth++ < 64) {
		DvDevice *pd = dv_scan_find(W.scan, p);

		if (!pd)
			return NULL;
		if (g_hash_table_contains(keep, pd->id))
			return pd->id;
		p = pd->parent;
	}
	return NULL;
}

static void fill_children(GHashTable *kids, GHashTable *rows,
			  const char *parent, GtkTreeIter *at)
{
	GPtrArray *list = g_hash_table_lookup(kids, parent ? parent : "");

	for (guint i = 0; list && i < list->len; i++) {
		DvDevice *d = g_ptr_array_index(list, i);
		GtkTreeIter it;

		/* never twice, even if the data were circular */
		if (g_hash_table_contains(rows, d->id))
			continue;
		g_hash_table_add(rows, d->id);
		add_device_row(&it, at, d);
		fill_children(kids, rows, d->id, &it);
	}
}

static void fill_by_connection(GtkTreeIter *root)
{
	DvScan *s = W.scan;
	GHashTable *keep = g_hash_table_new(g_str_hash, g_str_equal);
	GHashTable *kids = g_hash_table_new_full(
		g_str_hash, g_str_equal, g_free,
		(GDestroyNotify)g_ptr_array_unref);
	GHashTable *rows = g_hash_table_new(g_str_hash, g_str_equal);

	/* What is shown: the devices the view wants, and the way down to
	 * each of them when only the ones without a driver are wanted. */
	for (guint i = 0; i < s->devices->len; i++) {
		DvDevice *d = g_ptr_array_index(s->devices, i);
		const char *p;
		int depth = 0;

		if (!wanted(d))
			continue;
		g_hash_table_add(keep, d->id);
		if (!W.only_missing)
			continue;
		for (p = d->parent; p && depth++ < 64;) {
			DvDevice *pd = dv_scan_find(s, p);

			if (!pd || (pd->hidden && !W.show_hidden))
				break;
			g_hash_table_add(keep, pd->id);
			p = pd->parent;
		}
	}
	/* The computer itself is the trunk: what hangs from nothing else
	 * hangs from it. */
	if (dv_scan_find(s, "dmi:system") && g_hash_table_size(keep))
		g_hash_table_add(keep, "dmi:system");
	for (guint i = 0; i < s->devices->len; i++) {
		DvDevice *d = g_ptr_array_index(s->devices, i);
		const char *p;
		GPtrArray *list;

		if (!g_hash_table_contains(keep, d->id))
			continue;
		p = shown_parent(keep, d);
		if (!p && strcmp(d->id, "dmi:system") &&
		    g_hash_table_contains(keep, "dmi:system"))
			p = "dmi:system";
		list = g_hash_table_lookup(kids, p ? p : "");
		if (!list) {
			list = g_ptr_array_new();
			g_hash_table_insert(kids, g_strdup(p ? p : ""), list);
		}
		g_ptr_array_add(list, d);
	}
	fill_children(kids, rows, NULL, root);
	g_hash_table_unref(rows);
	g_hash_table_unref(kids);
	g_hash_table_unref(keep);
}

static gboolean collect_expanded(GtkTreeModel *m, GtkTreePath *p,
				 GtkTreeIter *it, gpointer data)
{
	char *key = NULL;

	if (!gtk_tree_view_row_expanded(W.tree, p))
		return FALSE;
	gtk_tree_model_get(m, it, COL_KEY, &key, -1);
	if (key)
		g_hash_table_add(data, key);
	return FALSE;
}

typedef struct {
	GHashTable *expanded;
	char *selected;
	GtkTreePath *select_path;
} Restore;

static gboolean restore_row(GtkTreeModel *m, GtkTreePath *p, GtkTreeIter *it,
			    gpointer data)
{
	Restore *r = data;
	char *key = NULL;

	gtk_tree_model_get(m, it, COL_KEY, &key, -1);
	/* At first only the computer is open, its categories (or the
	 * devices on it) closed; later what the user had open stays open. */
	if (key && (g_hash_table_contains(r->expanded, key) ||
		    (W.first_fill && !strcmp(key, "root"))))
		gtk_tree_view_expand_to_path(W.tree, p);
	if (key && r->selected && !strcmp(key, r->selected) &&
	    !r->select_path)
		r->select_path = gtk_tree_path_copy(p);
	g_free(key);
	return FALSE;
}

static void update_summary(void);

static void refill(void)
{
	GtkTreeSelection *sel = gtk_tree_view_get_selection(W.tree);
	GtkTreeModel *m = GTK_TREE_MODEL(W.store);
	Restore r = { 0 };
	GtkTreeIter it, root;

	r.expanded = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
					   NULL);
	gtk_tree_model_foreach(m, collect_expanded, r.expanded);
	if (gtk_tree_selection_get_selected(sel, NULL, &it))
		gtk_tree_model_get(m, &it, COL_KEY, &r.selected, -1);

	gtk_tree_store_clear(W.store);
	if (W.scan) {
		add_row(&root, NULL, DV_GLYPH_COMPUTER, DV_BADGE_NONE,
			W.scan->host_name, "root", TRUE);
		if (W.by_connection)
			fill_by_connection(&root);
		else
			fill_by_category(&root);
	}
	gtk_tree_model_foreach(m, restore_row, &r);
	if (r.select_path) {
		gtk_tree_selection_select_path(sel, r.select_path);
		gtk_tree_view_scroll_to_cell(W.tree, r.select_path, NULL,
					     FALSE, 0, 0);
		gtk_tree_path_free(r.select_path);
	}
	g_free(r.selected);
	g_hash_table_unref(r.expanded);
	W.first_fill = FALSE;
	update_summary();
}

/* ---- the selection and the commands ------------------------------------- */

static char *selected_device(void)
{
	GtkTreeSelection *sel = gtk_tree_view_get_selection(W.tree);
	GtkTreeModel *m;
	GtkTreeIter it;
	char *key = NULL;

	if (!gtk_tree_selection_get_selected(sel, &m, &it))
		return NULL;
	gtk_tree_model_get(m, &it, COL_KEY, &key, -1);
	if (key && !dv_scan_find(W.scan, key))
		g_clear_pointer(&key, g_free);
	return key;
}

static void set_action_enabled(const char *name, gboolean on)
{
	GAction *a = g_action_map_lookup_action(G_ACTION_MAP(W.win), name);

	if (a)
		g_simple_action_set_enabled(G_SIMPLE_ACTION(a), on);
}

static void on_selection(GtkTreeSelection *sel, gpointer data)
{
	char *id = selected_device();

	set_action_enabled("properties", id != NULL);
	g_free(id);
}

static void act_properties(GSimpleAction *a, GVariant *v, gpointer data)
{
	char *id = selected_device();

	if (id)
		dv_props_show(W.win, W.scan, id);
	g_free(id);
}

static void start_scan(void);

static void act_scan(GSimpleAction *a, GVariant *v, gpointer data)
{
	start_scan();
}

static void act_copy(GSimpleAction *a, GVariant *v, gpointer data)
{
	char *text;

	if (!W.scan)
		return;
	text = dv_scan_dump(W.scan, TRUE);
	gtk_clipboard_set_text(gtk_widget_get_clipboard(GTK_WIDGET(W.win),
							GDK_SELECTION_CLIPBOARD),
			       text, -1);
	g_free(text);
}

static void act_close(GSimpleAction *a, GVariant *v, gpointer data)
{
	gtk_window_close(W.win);
}

static void act_view(GSimpleAction *a, GVariant *v, gpointer data)
{
	W.by_connection = !g_strcmp0(g_variant_get_string(v, NULL),
				     "connection");
	g_simple_action_set_state(a, v);
	W.first_fill = TRUE;
	refill();
}

static void act_toggle(GSimpleAction *a, GVariant *v, gpointer data)
{
	gboolean *flag = data;

	*flag = g_variant_get_boolean(v);
	g_simple_action_set_state(a, v);
	refill();
}

static void act_about(GSimpleAction *a, GVariant *v, gpointer data)
{
	const char *authors[] = { "The LikeOS Project", NULL };

	gtk_show_about_dialog(
		W.win, "program-name", DV_TITLE, "version", DV_VERSION,
		"logo-icon-name", "likeos-deviceviewer", "comments",
		"All the hardware in this computer, and for each device "
		"whether a driver runs it.",
		"copyright", "Copyright \xc2\xa9 2026 The LikeOS Project",
		"license-type", GTK_LICENSE_GPL_2_0_ONLY, "authors", authors,
		NULL);
}

static void on_summary(GtkButton *b, gpointer data)
{
	g_action_group_change_action_state(
		G_ACTION_GROUP(W.win), "only-missing",
		g_variant_new_boolean(!W.only_missing));
}

static void update_summary(void)
{
	char *text, *tip;

	if (!W.scan) {
		gtk_label_set_text(GTK_LABEL(W.summary_label), "Looking\xe2\x80\xa6");
		gtk_widget_set_sensitive(W.summary_btn, FALSE);
		return;
	}
	if (W.scan->n_failed) {
		/* A driver that could not start its device comes first:
		 * that is something not working which should. */
		char *f = g_strdup_printf(
			W.scan->n_failed == 1 ? "%d device with a driver problem" :
						"%d devices with a driver problem",
			W.scan->n_failed);

		text = W.scan->n_no_driver ?
			       g_strdup_printf("%s, %d without a driver", f,
					       W.scan->n_no_driver) :
			       g_strdup(f);
		g_free(f);
		tip = g_strdup(W.only_missing ?
				       "Show all devices again" :
				       "Show only the devices that do not "
				       "work, or that LikeOS has no driver for");
		dv_glyph_set(W.summary_glyph, DV_GLYPH_NONE, DV_BADGE_PROBLEM);
	} else if (W.scan->n_no_driver) {
		text = g_strdup_printf(W.scan->n_no_driver == 1 ?
					       "%d device without a driver" :
					       "%d devices without a driver",
				       W.scan->n_no_driver);
		tip = g_strdup(W.only_missing ?
				       "Show all devices again" :
				       "Show only the devices LikeOS has no "
				       "driver for");
		dv_glyph_set(W.summary_glyph, DV_GLYPH_NONE,
			     DV_BADGE_NO_DRIVER);
	} else {
		text = g_strdup("Every device has a driver");
		tip = g_strdup("No device in this computer lacks a driver");
		dv_glyph_set(W.summary_glyph, DV_GLYPH_NONE, DV_BADGE_NONE);
	}
	gtk_widget_set_visible(W.summary_glyph,
			       W.scan->n_no_driver > 0 || W.scan->n_failed > 0);
	gtk_label_set_text(GTK_LABEL(W.summary_label), text);
	gtk_widget_set_tooltip_text(W.summary_btn, tip);
	gtk_widget_set_sensitive(W.summary_btn,
				 W.scan->n_no_driver > 0 ||
					 W.scan->n_failed > 0 || W.only_missing);
	g_free(text);
	g_free(tip);

	text = g_strdup_printf(W.scan->n_shown == 1 ? "%d device" :
						     "%d devices",
			       W.scan->n_shown);
	if (W.scan->n_hidden) {
		char *t = g_strdup_printf(
			"%s, %d hidden%s", text, W.scan->n_hidden,
			W.show_hidden ? " (shown)" : "");

		g_free(text);
		text = t;
	}
	gtk_label_set_text(GTK_LABEL(W.status), text);
	g_free(text);
	{
		GDateTime *t = g_date_time_new_from_unix_local(
			W.scan->when / G_USEC_PER_SEC);
		char *hm = t ? g_date_time_format(t, "%X") : NULL;
		char *s = g_strdup_printf("Last looked at %s", hm ? hm : "");

		gtk_label_set_text(GTK_LABEL(W.when), s);
		g_free(s);
		g_free(hm);
		if (t)
			g_date_time_unref(t);
	}
}

/* ---- scanning ------------------------------------------------------------ */

typedef struct {
	char *sysroot;
	DvMonitor *mon;
	int nmon;
} ScanJob;

static void job_free(gpointer p)
{
	ScanJob *j = p;

	for (int i = 0; i < j->nmon; i++) {
		g_free(j->mon[i].manufacturer);
		g_free(j->mon[i].model);
		g_free(j->mon[i].connector);
		g_free(j->mon[i].serial);
	}
	g_free(j->mon);
	g_free(j->sysroot);
	g_free(j);
}

/* The screen's own description, which the X server keeps as the EDID
 * property of its output. */
static gboolean read_edid(GdkMonitor *m, DvEdid *e)
{
	GdkDisplay *disp = gdk_monitor_get_display(m);
	Display *x;
	Atom prop, type;
	int format;
	unsigned long n = 0, after;
	unsigned char *data = NULL;
	gboolean ok = FALSE;
	RROutput out;

	if (!GDK_IS_X11_DISPLAY(disp) || !GDK_IS_X11_MONITOR(m))
		return FALSE;
	x = GDK_DISPLAY_XDISPLAY(disp);
	out = (RROutput)gdk_x11_monitor_get_output(m);
	prop = XInternAtom(x, "EDID", True);
	if (!out || prop == None)
		return FALSE;
	gdk_x11_display_error_trap_push(disp);
	if (XRRGetOutputProperty(x, out, prop, 0, 64, False, False,
				 AnyPropertyType, &type, &format, &n, &after,
				 &data) == Success &&
	    format == 8 && n >= 128)
		ok = dv_edid_parse(data, n, e);
	if (data)
		XFree(data);
	gdk_x11_display_error_trap_pop_ignored(disp);
	return ok;
}

/* The screens, from the display server (main thread only). */
static void job_monitors(ScanJob *j)
{
	GdkDisplay *disp = gdk_display_get_default();
	GdkMonitor *prim;
	int n;

	if (!disp)
		return;
	n = gdk_display_get_n_monitors(disp);
	prim = gdk_display_get_primary_monitor(disp);
	j->mon = g_new0(DvMonitor, MAX(n, 1));
	for (int i = 0; i < n; i++) {
		GdkMonitor *m = gdk_display_get_monitor(disp, i);
		DvMonitor *o = &j->mon[j->nmon];
		GdkRectangle r;
		int scale;
		const char *model;
		DvEdid e;

		if (!m)
			continue;
		j->nmon++;
		gdk_monitor_get_geometry(m, &r);
		scale = gdk_monitor_get_scale_factor(m);
		o->width = r.width * scale;
		o->height = r.height * scale;
		o->width_mm = gdk_monitor_get_width_mm(m);
		o->height_mm = gdk_monitor_get_height_mm(m);
		o->refresh_mhz = gdk_monitor_get_refresh_rate(m);
		o->primary = m == prim;
		o->manufacturer = g_strdup(gdk_monitor_get_manufacturer(m));
		model = gdk_monitor_get_model(m);
		/* The X server's name for a screen is its connector's. */
		if (GDK_IS_X11_MONITOR(m) ||
		    (model && strchr(model, '-') && !strchr(model, ' ') &&
		     !o->manufacturer))
			o->connector = g_strdup(model);
		else
			o->model = g_strdup(model);
		if (read_edid(m, &e)) {
			g_free(o->manufacturer);
			o->manufacturer = g_strdup(e.maker);
			if (e.name[0]) {
				g_free(o->model);
				o->model = g_strdup(e.name);
			}
			o->serial = e.serial[0] ? g_strdup(e.serial) : NULL;
			o->product = e.product;
			o->year = e.year;
			if (o->width_mm <= 0 && e.width_cm > 0) {
				o->width_mm = e.width_cm * 10;
				o->height_mm = e.height_cm * 10;
			}
		}
	}
}

static void scan_thread(GTask *t, gpointer src, gpointer data,
			GCancellable *c)
{
	ScanJob *j = data;
	DvScanInput in = { 0 };

	in.sysroot = j->sysroot;
	in.monitors = j->mon;
	in.n_monitors = j->nmon;
	in.audio = *j->sysroot ? NULL : dv_audio_probe_default();
	in.cpu_brand = !*j->sysroot;
	g_task_return_pointer(t, dv_scan_run(&in),
			      (GDestroyNotify)dv_scan_unref);
}

static void scan_done(GObject *src, GAsyncResult *res, gpointer data)
{
	DvScan *s = g_task_propagate_pointer(G_TASK(res), NULL);

	W.scanning = FALSE;
	if (!W.win) {
		if (s)
			dv_scan_unref(s);
		return;
	}
	gtk_spinner_stop(GTK_SPINNER(W.spinner));
	gtk_widget_hide(W.spinner);
	set_action_enabled("scan", TRUE);
	if (s) {
		if (W.scan)
			dv_scan_unref(W.scan);
		W.scan = s;
		refill();
		on_selection(NULL, NULL);
		dv_props_rescan(W.scan);
	}
	if (W.scan_again) {
		W.scan_again = FALSE;
		start_scan();
	}
}

static void start_scan(void)
{
	ScanJob *j;
	GTask *t;

	if (W.scanning) {
		W.scan_again = TRUE;
		return;
	}
	W.scanning = TRUE;
	gtk_widget_show(W.spinner);
	gtk_spinner_start(GTK_SPINNER(W.spinner));
	set_action_enabled("scan", FALSE);
	j = g_new0(ScanJob, 1);
	j->sysroot = g_strdup(dv_default_sysroot());
	job_monitors(j);
	t = g_task_new(NULL, NULL, scan_done, NULL);
	g_task_set_task_data(t, j, job_free);
	g_task_run_in_thread(t, scan_thread);
	g_object_unref(t);
}

static gboolean scan_later_cb(gpointer data)
{
	W.scan_timer = 0;
	start_scan();
	return G_SOURCE_REMOVE;
}

/* A burst of changes gives one scan. */
static void scan_later(void)
{
	if (W.scan_timer)
		g_source_remove(W.scan_timer);
	W.scan_timer = g_timeout_add(SCAN_DELAY_MS, scan_later_cb, NULL);
}

static void on_watch(gpointer data)
{
	if (W.win)
		scan_later();
}

static void on_monitors_changed(GdkDisplay *d, GdkMonitor *m, gpointer data)
{
	scan_later();
}

/* ---- the tree's events ------------------------------------------------------ */

/* A menu shell deactivates itself before it activates the chosen item:
 * destroyed right then, the item's action would never run.  Freed once
 * the main loop is idle again, after the action. */
static gboolean menu_free(gpointer menu)
{
	gtk_widget_destroy(GTK_WIDGET(menu));
	g_object_unref(menu);
	return G_SOURCE_REMOVE;
}

static void on_menu_closed(GtkMenuShell *menu, gpointer data)
{
	g_idle_add(menu_free, g_object_ref(menu));
}

/* A row's expander: a thin chevron drawn for the size it is shown at --
 * four pixels across and eight high pointing right while closed, the
 * other way round pointing down while open -- grey while closed (darker
 * under the pointer), the text's colour while open.  Drawn here, not by
 * GTK, whose expander stretches its picture to the row's height. */
#define DV_CHEVRON_W 16

typedef struct {
	GtkCellRenderer parent;
	gboolean shown; /* the row has children */
	gboolean open;
} DvChevronCell;
typedef GtkCellRendererClass DvChevronCellClass;

static GType dv_chevron_cell_get_type(void);
G_DEFINE_TYPE(DvChevronCell, dv_chevron_cell, GTK_TYPE_CELL_RENDERER)

static void chevron_render(GtkCellRenderer *r, cairo_t *cr, GtkWidget *w,
			   const GdkRectangle *bg, const GdkRectangle *cell,
			   GtkCellRendererState flags)
{
	DvChevronCell *c = (DvChevronCell *)r;
	GtkStyleContext *sc = gtk_widget_get_style_context(w);
	GdkRGBA ink;
	double cx, cy;

	if (!c->shown)
		return;
	gtk_style_context_get_color(sc, gtk_style_context_get_state(sc), &ink);
	ink.alpha *= c->open ? 0.95 :
		     (flags & GTK_CELL_RENDERER_PRELIT) ? 0.8 : 0.5;
	/* The centre on a pixel's middle, so the point is sharp. */
	cx = cell->x + cell->width / 2 + 0.5;
	cy = cell->y + cell->height / 2 + 0.5;
	cairo_save(cr);
	gdk_cairo_set_source_rgba(cr, &ink);
	if (dv_style_cde()) {
		/* CDE: a filled Motif arrow in the text colour. */
		double h = 4;

		ink.alpha = 1;
		gdk_cairo_set_source_rgba(cr, &ink);
		cx -= 0.5;
		cy -= 0.5;
		if (c->open) {
			cairo_move_to(cr, cx - h, cy - h / 2);
			cairo_line_to(cr, cx + h, cy - h / 2);
			cairo_line_to(cr, cx, cy + h / 2 + 1);
		} else if (gtk_widget_get_direction(w) == GTK_TEXT_DIR_RTL) {
			cairo_move_to(cr, cx + h / 2, cy - h);
			cairo_line_to(cr, cx + h / 2, cy + h);
			cairo_line_to(cr, cx - h / 2 - 1, cy);
		} else {
			cairo_move_to(cr, cx - h / 2, cy - h);
			cairo_line_to(cr, cx - h / 2, cy + h);
			cairo_line_to(cr, cx + h / 2 + 1, cy);
		}
		cairo_close_path(cr);
		cairo_fill(cr);
		cairo_restore(cr);
		return;
	}
	cairo_set_line_width(cr, c->open ? 1.3 : 1.0);
	cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
	cairo_set_line_join(cr, CAIRO_LINE_JOIN_MITER);
	if (c->open) {
		cairo_move_to(cr, cx - 4, cy - 2);
		cairo_line_to(cr, cx, cy + 2);
		cairo_line_to(cr, cx + 4, cy - 2);
	} else if (gtk_widget_get_direction(w) == GTK_TEXT_DIR_RTL) {
		cairo_move_to(cr, cx + 2, cy - 4);
		cairo_line_to(cr, cx - 2, cy);
		cairo_line_to(cr, cx + 2, cy + 4);
	} else {
		cairo_move_to(cr, cx - 2, cy - 4);
		cairo_line_to(cr, cx + 2, cy);
		cairo_line_to(cr, cx - 2, cy + 4);
	}
	cairo_stroke(cr);
	cairo_restore(cr);
}

static void dv_chevron_cell_class_init(DvChevronCellClass *k)
{
	k->render = chevron_render;
}

static void dv_chevron_cell_init(DvChevronCell *c)
{
	/* Its width only: the row's height is the glyph's and name's. */
	gtk_cell_renderer_set_fixed_size(GTK_CELL_RENDERER(c), DV_CHEVRON_W, 1);
}

static void cell_chevron(GtkTreeViewColumn *col, GtkCellRenderer *r,
			 GtkTreeModel *m, GtkTreeIter *it, gpointer data)
{
	DvChevronCell *c = (DvChevronCell *)r;

	c->shown = gtk_tree_model_iter_has_child(m, it);
	c->open = FALSE;
	if (c->shown) {
		GtkTreePath *p = gtk_tree_model_get_path(m, it);

		c->open = gtk_tree_view_row_expanded(W.tree, p);
		gtk_tree_path_free(p);
	}
}

static void toggle_row(GtkTreePath *p)
{
	if (gtk_tree_view_row_expanded(W.tree, p))
		gtk_tree_view_collapse_row(W.tree, p);
	else
		gtk_tree_view_expand_row(W.tree, p, FALSE);
}

/* The row under the pointer when it has children, and whether the
 * pointer is on its chevron (the start of the row's cells). */
static GtkTreePath *openable_at(GdkEventButton *e, gboolean *on_chevron)
{
	GtkTreeModel *m = GTK_TREE_MODEL(W.store);
	GtkTreeViewColumn *col = NULL;
	GtkTreePath *p = NULL;
	GdkRectangle cell;
	GtkTreeIter it;

	*on_chevron = FALSE;
	if (!gtk_tree_view_get_path_at_pos(W.tree, (int)e->x, (int)e->y, &p,
					   &col, NULL, NULL))
		return NULL;
	if (!gtk_tree_model_get_iter(m, &it, p) ||
	    !gtk_tree_model_iter_has_child(m, &it)) {
		gtk_tree_path_free(p);
		return NULL;
	}
	gtk_tree_view_get_cell_area(W.tree, p, col, &cell);
	if (gtk_widget_get_direction(GTK_WIDGET(W.tree)) == GTK_TEXT_DIR_RTL)
		*on_chevron = e->x >= cell.x + cell.width - DV_CHEVRON_W &&
			      e->x < cell.x + cell.width + 2;
	else
		*on_chevron = e->x >= cell.x - 2 && e->x < cell.x + DV_CHEVRON_W;
	return p;
}

/* Right opens the row, or goes into it when open; Left closes it, or goes
 * up to the row it is in. */
static gboolean on_key(GtkWidget *w, GdkEventKey *e, gpointer data)
{
	GtkTreeModel *m = GTK_TREE_MODEL(W.store);
	gboolean right, rtl = gtk_widget_get_direction(w) == GTK_TEXT_DIR_RTL;
	GtkTreePath *p = NULL;
	GtkTreeIter it;

	if (e->state & gtk_accelerator_get_default_mod_mask())
		return FALSE;
	switch (e->keyval) {
	case GDK_KEY_Right:
	case GDK_KEY_KP_Right:
		right = !rtl;
		break;
	case GDK_KEY_Left:
	case GDK_KEY_KP_Left:
		right = rtl;
		break;
	default:
		return FALSE;
	}
	gtk_tree_view_get_cursor(W.tree, &p, NULL);
	if (!p)
		return FALSE;
	if (!gtk_tree_model_get_iter(m, &it, p)) {
		gtk_tree_path_free(p);
		return FALSE;
	}
	if (right) {
		if (gtk_tree_model_iter_has_child(m, &it)) {
			if (!gtk_tree_view_row_expanded(W.tree, p)) {
				gtk_tree_view_expand_row(W.tree, p, FALSE);
			} else {
				gtk_tree_path_down(p);
				gtk_tree_view_set_cursor(W.tree, p, NULL, FALSE);
			}
		}
	} else if (gtk_tree_view_row_expanded(W.tree, p)) {
		gtk_tree_view_collapse_row(W.tree, p);
	} else if (gtk_tree_path_get_depth(p) > 1) {
		gtk_tree_path_up(p);
		gtk_tree_view_set_cursor(W.tree, p, NULL, FALSE);
	}
	gtk_tree_path_free(p);
	return TRUE;
}


static void on_row_activated(GtkTreeView *tv, GtkTreePath *p,
			     GtkTreeViewColumn *col, gpointer data)
{
	char *id = selected_device();

	if (id) {
		dv_props_show(W.win, W.scan, id);
		g_free(id);
		return;
	}
	toggle_row(p);
}

static gboolean on_button(GtkWidget *w, GdkEventButton *e, gpointer data)
{
	GtkTreePath *p = NULL;
	GtkWidget *menu;
	GMenu *model;

	if (e->button == GDK_BUTTON_PRIMARY &&
	    (e->type == GDK_BUTTON_PRESS || e->type == GDK_2BUTTON_PRESS)) {
		gboolean chevron;

		p = openable_at(e, &chevron);
		if (!p)
			return FALSE;
		/* A click on the chevron opens or closes the row and does
		 * nothing else; its second click (a double click) has
		 * toggled already.  Elsewhere on the row a double click
		 * reaches row-activated. */
		if (chevron && e->type == GDK_BUTTON_PRESS)
			toggle_row(p);
		gtk_tree_path_free(p);
		return chevron;
	}
	if (e->type != GDK_BUTTON_PRESS || e->button != GDK_BUTTON_SECONDARY)
		return FALSE;
	if (gtk_tree_view_get_path_at_pos(W.tree, (int)e->x, (int)e->y, &p,
					  NULL, NULL, NULL)) {
		gtk_tree_selection_select_path(
			gtk_tree_view_get_selection(W.tree), p);
		gtk_tree_path_free(p);
	}
	model = g_menu_new();
	g_menu_append(model, "_Properties", "win.properties");
	g_menu_append(model, "_Scan for changes", "win.scan");
	menu = gtk_menu_new_from_model(G_MENU_MODEL(model));
	gtk_menu_attach_to_widget(GTK_MENU(menu), w, NULL);
	g_signal_connect(menu, "deactivate", G_CALLBACK(on_menu_closed), NULL);
	gtk_menu_popup_at_pointer(GTK_MENU(menu), (GdkEvent *)e);
	g_object_unref(model);
	return TRUE;
}

/* ---- the look ---------------------------------------------------------------- */

static const char css[] =
	".dv-bar { padding: 4px 8px; }\n"
	".dv-bar button { padding: 4px 8px; }\n"
	".dv-summary { padding: 2px 12px; border-radius: 14px; }\n"
	".dv-status { padding: 4px 12px; font-size: 92%; }\n"
	".dv-tree { padding: 2px 0; }\n"
	".dv-props-title { font-size: 125%; font-weight: 600; }\n"
	".dv-props-status { padding: 10px 12px; border-radius: 8px; }\n"
	".dv-props-note { font-size: 92%; }\n";

/* The LikeOS CDE themes (LikeOS-CDE-<palette>) are square throughout: while
 * one of them is the theme, the rounded corners above are taken back. */
static const char square_css[] = ".dv-summary, .dv-props-status { border-radius: 0; }\n";

static void square_follow(GtkSettings *s, GParamSpec *ps, gpointer data)
{
	static GtkCssProvider *square;
	const char *env = g_getenv("GTK_THEME");
	char *name = NULL;
	gboolean cde;

	(void)ps;
	(void)data;
	g_object_get(s, "gtk-theme-name", &name, NULL);
	/* GTK_THEME wins over the setting, as it does for GTK itself. */
	cde = env && *env ? g_str_has_prefix(env, "LikeOS-CDE") :
			    name && g_str_has_prefix(name, "LikeOS-CDE");
	g_free(name);
	if (cde && !square) {
		square = gtk_css_provider_new();
		gtk_css_provider_load_from_data(square, square_css, -1, NULL);
		gtk_style_context_add_provider_for_screen(
			gdk_screen_get_default(), GTK_STYLE_PROVIDER(square),
			GTK_STYLE_PROVIDER_PRIORITY_APPLICATION + 1);
	} else if (!cde && square) {
		gtk_style_context_remove_provider_for_screen(
			gdk_screen_get_default(), GTK_STYLE_PROVIDER(square));
		g_clear_object(&square);
	}
}

static void square_install(void)
{
	GtkSettings *s = gtk_settings_get_default();

	if (!s)
		return;
	g_signal_connect(s, "notify::gtk-theme-name", G_CALLBACK(square_follow),
			 NULL);
	square_follow(s, NULL, NULL);
}

static void install_css(void)
{
	GtkCssProvider *p = gtk_css_provider_new();

	gtk_css_provider_load_from_data(p, css, -1, NULL);
	gtk_style_context_add_provider_for_screen(
		gdk_screen_get_default(), GTK_STYLE_PROVIDER(p),
		GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
	g_object_unref(p);
	square_install();
}

/* ---- the window ------------------------------------------------------------ */

static GMenuModel *build_menus(void)
{
	GMenu *bar = g_menu_new();
	GMenu *file = g_menu_new(), *dev = g_menu_new(), *view = g_menu_new(),
	      *help = g_menu_new();
	GMenu *s1 = g_menu_new(), *s2 = g_menu_new(), *v1 = g_menu_new(),
	      *v2 = g_menu_new();

	g_menu_append(file, "_Copy the device list", "win.copy");
	g_menu_append(file, "_Close", "win.close");

	g_menu_append(s1, "_Properties", "win.properties");
	g_menu_append(s2, "_Scan for changes", "win.scan");
	g_menu_append_section(dev, NULL, G_MENU_MODEL(s1));
	g_menu_append_section(dev, NULL, G_MENU_MODEL(s2));

	g_menu_append(v1, "By _category", "win.view::type");
	g_menu_append(v1, "By c_onnection", "win.view::connection");
	g_menu_append(v2, "Show _hidden devices", "win.show-hidden");
	g_menu_append(v2, "Only devices that need _attention", "win.only-missing");
	g_menu_append_section(view, NULL, G_MENU_MODEL(v1));
	g_menu_append_section(view, NULL, G_MENU_MODEL(v2));

	g_menu_append(help, "_About Device Viewer", "win.about");

	g_menu_append_submenu(bar, "_File", G_MENU_MODEL(file));
	g_menu_append_submenu(bar, "_Device", G_MENU_MODEL(dev));
	g_menu_append_submenu(bar, "_View", G_MENU_MODEL(view));
	g_menu_append_submenu(bar, "_Help", G_MENU_MODEL(help));
	g_object_unref(file);
	g_object_unref(dev);
	g_object_unref(view);
	g_object_unref(help);
	g_object_unref(s1);
	g_object_unref(s2);
	g_object_unref(v1);
	g_object_unref(v2);
	return G_MENU_MODEL(bar);
}

static GtkWidget *bar_button(DvGlyph g, const char *label, const char *action,
			     const char *tip)
{
	GtkWidget *b = gtk_button_new();
	GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);

	gtk_box_pack_start(GTK_BOX(box), dv_glyph_new(g, DV_BADGE_NONE, 16),
			   FALSE, FALSE, 0);
	gtk_box_pack_start(GTK_BOX(box), gtk_label_new_with_mnemonic(label),
			   FALSE, FALSE, 0);
	gtk_container_add(GTK_CONTAINER(b), box);
	gtk_button_set_relief(GTK_BUTTON(b), GTK_RELIEF_NONE);
	gtk_actionable_set_action_name(GTK_ACTIONABLE(b), action);
	gtk_widget_set_tooltip_text(b, tip);
	return b;
}

static GtkWidget *build_bar(void)
{
	GtkWidget *bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
	GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);

	gtk_style_context_add_class(gtk_widget_get_style_context(bar),
				    "dv-bar");
	W.props_btn = bar_button(DV_GLYPH_PROPERTIES, "Properties",
				 "win.properties",
				 "Everything LikeOS knows about the selected "
				 "device (Alt+Enter)");
	W.scan_btn = bar_button(DV_GLYPH_SCAN, "Scan for changes", "win.scan",
				"Look at the hardware again (F5)");
	gtk_box_pack_start(GTK_BOX(bar), W.props_btn, FALSE, FALSE, 0);
	gtk_box_pack_start(GTK_BOX(bar), W.scan_btn, FALSE, FALSE, 0);

	W.summary_btn = gtk_button_new();
	W.summary_glyph = dv_glyph_new(DV_GLYPH_NONE, DV_BADGE_NONE, 16);
	W.summary_label = gtk_label_new(NULL);
	gtk_box_pack_start(GTK_BOX(box), W.summary_glyph, FALSE, FALSE, 0);
	gtk_box_pack_start(GTK_BOX(box), W.summary_label, FALSE, FALSE, 0);
	gtk_container_add(GTK_CONTAINER(W.summary_btn), box);
	gtk_button_set_relief(GTK_BUTTON(W.summary_btn), GTK_RELIEF_NONE);
	gtk_style_context_add_class(
		gtk_widget_get_style_context(W.summary_btn), "dv-summary");
	g_signal_connect(W.summary_btn, "clicked", G_CALLBACK(on_summary),
			 NULL);
	gtk_box_pack_end(GTK_BOX(bar), W.summary_btn, FALSE, FALSE, 0);
	return bar;
}

static GtkWidget *build_tree(void)
{
	GtkWidget *sw = gtk_scrolled_window_new(NULL, NULL);
	GtkTreeViewColumn *col = gtk_tree_view_column_new();
	GtkCellRenderer *cr = g_object_new(dv_chevron_cell_get_type(), NULL);
	GtkCellRenderer *gr = dv_cell_glyph_new(16);
	GtkCellRenderer *tr = gtk_cell_renderer_text_new();

	W.store = gtk_tree_store_new(N_COLS, G_TYPE_INT, G_TYPE_INT,
				     G_TYPE_STRING, G_TYPE_STRING,
				     G_TYPE_BOOLEAN);
	W.tree = GTK_TREE_VIEW(
		gtk_tree_view_new_with_model(GTK_TREE_MODEL(W.store)));
	gtk_style_context_add_class(
		gtk_widget_get_style_context(GTK_WIDGET(W.tree)), "dv-tree");
	gtk_tree_view_set_headers_visible(W.tree, FALSE);
	gtk_tree_view_set_enable_search(W.tree, TRUE);
	gtk_tree_view_set_search_column(W.tree, COL_TEXT);
	/* The tree draws its expanders itself (DvChevronCell); a level is
	 * further in by an expander's width. */
	gtk_tree_view_set_show_expanders(W.tree, FALSE);
	gtk_tree_view_set_level_indentation(W.tree, DV_CHEVRON_W);
	gtk_tree_view_column_pack_start(col, cr, FALSE);
	gtk_tree_view_column_set_cell_data_func(col, cr, cell_chevron, NULL,
						NULL);
	gtk_cell_renderer_set_padding(gr, 4, 3);
	gtk_tree_view_column_pack_start(col, gr, FALSE);
	gtk_tree_view_column_add_attribute(col, gr, "glyph", COL_GLYPH);
	gtk_tree_view_column_add_attribute(col, gr, "badge", COL_BADGE);
	gtk_tree_view_column_add_attribute(col, gr, "sensitive",
					   COL_SENSITIVE);
	gtk_tree_view_column_pack_start(col, tr, TRUE);
	gtk_tree_view_column_add_attribute(col, tr, "text", COL_TEXT);
	gtk_tree_view_column_add_attribute(col, tr, "sensitive", COL_SENSITIVE);
	gtk_tree_view_append_column(W.tree, col);

	g_signal_connect(gtk_tree_view_get_selection(W.tree), "changed",
			 G_CALLBACK(on_selection), NULL);
	g_signal_connect(W.tree, "row-activated", G_CALLBACK(on_row_activated),
			 NULL);
	g_signal_connect(W.tree, "button-press-event", G_CALLBACK(on_button),
			 NULL);
	g_signal_connect(W.tree, "key-press-event", G_CALLBACK(on_key), NULL);
	gtk_container_add(GTK_CONTAINER(sw), GTK_WIDGET(W.tree));
	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(sw),
				       GTK_POLICY_AUTOMATIC,
				       GTK_POLICY_AUTOMATIC);
	return sw;
}

static GtkWidget *build_status(void)
{
	GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);

	gtk_style_context_add_class(gtk_widget_get_style_context(box),
				    "dv-status");
	W.status = gtk_label_new(NULL);
	W.when = gtk_label_new(NULL);
	W.spinner = gtk_spinner_new();
	gtk_style_context_add_class(gtk_widget_get_style_context(W.when),
				    "dim-label");
	gtk_box_pack_start(GTK_BOX(box), W.status, FALSE, FALSE, 0);
	gtk_box_pack_end(GTK_BOX(box), W.when, FALSE, FALSE, 0);
	gtk_box_pack_end(GTK_BOX(box), W.spinner, FALSE, FALSE, 0);
	gtk_widget_set_no_show_all(W.spinner, TRUE);
	return box;
}

static gboolean on_configure(GtkWidget *w, GdkEventConfigure *e, gpointer d)
{
	if (!W.maximized)
		gtk_window_get_size(W.win, &W.width, &W.height);
	return FALSE;
}

static gboolean on_state(GtkWidget *w, GdkEventWindowState *e, gpointer d)
{
	W.maximized = (e->new_window_state & GDK_WINDOW_STATE_MAXIMIZED) != 0;
	return FALSE;
}

static void on_destroy(GtkWidget *w, gpointer d)
{
	GdkDisplay *disp = gdk_display_get_default();

	settings_save();
	if (W.scan_timer)
		g_source_remove(W.scan_timer);
	W.scan_timer = 0;
	dv_watch_stop(W.watch);
	W.watch = NULL;
	if (disp)
		g_signal_handlers_disconnect_by_func(
			disp, G_CALLBACK(on_monitors_changed), NULL);
	dv_props_close_all();
	W.win = NULL;
	if (W.scan)
		dv_scan_unref(W.scan);
	W.scan = NULL;
}

GtkWindow *dv_window_new(GtkApplication *app)
{
	static const GActionEntry actions[] = {
		{ "properties", act_properties, NULL, NULL, NULL, { 0 } },
		{ "scan", act_scan, NULL, NULL, NULL, { 0 } },
		{ "copy", act_copy, NULL, NULL, NULL, { 0 } },
		{ "close", act_close, NULL, NULL, NULL, { 0 } },
		{ "about", act_about, NULL, NULL, NULL, { 0 } },
	};
	const char *props_accels[] = { "<Alt>Return", NULL };
	const char *scan_accels[] = { "F5", NULL };
	const char *close_accels[] = { "<Control>w", NULL };
	GtkWidget *outer, *menubar;
	GMenuModel *menus;
	GSimpleAction *a;
	GdkDisplay *disp;

	install_css();
	settings_load();
	W.app = app;
	W.by_connection = settings_bool("by-connection", FALSE);
	W.show_hidden = settings_bool("show-hidden", FALSE);
	W.first_fill = TRUE;

	W.win = GTK_WINDOW(gtk_application_window_new(app));
	gtk_window_set_title(W.win, DV_TITLE);
	gtk_window_set_icon_name(W.win, "likeos-deviceviewer");
	gtk_window_set_role(W.win, "deviceviewer");
	gtk_application_window_set_show_menubar(
		GTK_APPLICATION_WINDOW(W.win), FALSE);
	W.width = CLAMP(settings_int("width", 720), 420, 4000);
	W.height = CLAMP(settings_int("height", 640), 320, 4000);
	gtk_window_set_default_size(W.win, W.width, W.height);
	if (settings_bool("maximized", FALSE))
		gtk_window_maximize(W.win);

	g_action_map_add_action_entries(G_ACTION_MAP(W.win), actions,
					G_N_ELEMENTS(actions), NULL);
	a = g_simple_action_new_stateful(
		"view", G_VARIANT_TYPE_STRING,
		g_variant_new_string(W.by_connection ? "connection" : "type"));
	g_signal_connect(a, "change-state", G_CALLBACK(act_view), NULL);
	g_action_map_add_action(G_ACTION_MAP(W.win), G_ACTION(a));
	g_object_unref(a);
	a = g_simple_action_new_stateful("show-hidden", NULL,
					 g_variant_new_boolean(W.show_hidden));
	g_signal_connect(a, "change-state", G_CALLBACK(act_toggle),
			 &W.show_hidden);
	g_action_map_add_action(G_ACTION_MAP(W.win), G_ACTION(a));
	g_object_unref(a);
	a = g_simple_action_new_stateful("only-missing", NULL,
					 g_variant_new_boolean(FALSE));
	g_signal_connect(a, "change-state", G_CALLBACK(act_toggle),
			 &W.only_missing);
	g_action_map_add_action(G_ACTION_MAP(W.win), G_ACTION(a));
	g_object_unref(a);
	gtk_application_set_accels_for_action(app, "win.properties",
					      props_accels);
	gtk_application_set_accels_for_action(app, "win.scan", scan_accels);
	gtk_application_set_accels_for_action(app, "win.close", close_accels);

	outer = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	menus = build_menus();
	menubar = gtk_menu_bar_new_from_model(menus);
	g_object_unref(menus);
	gtk_box_pack_start(GTK_BOX(outer), menubar, FALSE, FALSE, 0);
	gtk_box_pack_start(GTK_BOX(outer), build_bar(), FALSE, FALSE, 0);
	gtk_box_pack_start(GTK_BOX(outer),
			   gtk_separator_new(GTK_ORIENTATION_HORIZONTAL),
			   FALSE, FALSE, 0);
	gtk_box_pack_start(GTK_BOX(outer), build_tree(), TRUE, TRUE, 0);
	gtk_box_pack_start(GTK_BOX(outer),
			   gtk_separator_new(GTK_ORIENTATION_HORIZONTAL),
			   FALSE, FALSE, 0);
	gtk_box_pack_start(GTK_BOX(outer), build_status(), FALSE, FALSE, 0);
	gtk_container_add(GTK_CONTAINER(W.win), outer);

	g_signal_connect(W.win, "configure-event", G_CALLBACK(on_configure),
			 NULL);
	g_signal_connect(W.win, "window-state-event", G_CALLBACK(on_state),
			 NULL);
	g_signal_connect(W.win, "destroy", G_CALLBACK(on_destroy), NULL);

	gtk_widget_show_all(outer);
	set_action_enabled("properties", FALSE);
	update_summary();

	disp = gdk_display_get_default();
	if (disp) {
		g_signal_connect(disp, "monitor-added",
				 G_CALLBACK(on_monitors_changed), NULL);
		g_signal_connect(disp, "monitor-removed",
				 G_CALLBACK(on_monitors_changed), NULL);
	}
	W.watch = dv_watch_start(dv_default_sysroot(), on_watch, NULL);
	start_scan();
	gtk_widget_grab_focus(GTK_WIDGET(W.tree));
	return W.win;
}

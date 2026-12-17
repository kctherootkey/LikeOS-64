// LikeOS Archiver: the viewer.
//
// What a double click on an archive opens: its contents browsed like a
// folder in Explorer -- Back and Up, the path as a breadcrumb, a list with
// Name, Size, Packed size, Type, Modified and a lock on encrypted items,
// sortable by any of them, folders first.  A folder opens in place; a file
// is unpacked into the window's private folder (0700, removed with the
// window) and opened the way a double click opens it, an archive inside
// the archive in a viewer of its own.  The command bar unpacks all or the
// selection, tests the archive, adds files when its format can be updated
// and shows its properties.  Items dragged out are unpacked where they are
// dropped, the password asked for then when one is needed; files dropped
// on the list are added to the folder shown, an encrypted archive's
// password asked for (and tried) first.
//
// The listing is read on a thread (either backend) under a "Reading
// archive" spinner; a password asked for it, or for an encrypted item, is
// kept for as long as the window is open.  An archive that cannot be read
// says why instead of showing an empty list.
//
// Copyright (C) 2026 The LikeOS Project

#include "archiver/ar-app.h"
#include "archiver/ar-ui.h"
#include "backend/ex-archive.h"
#include "ui/ex-style.h"
#include "ui/widgets/lx-breadcrumb.h"

#include <errno.h>
#include <glib/gstdio.h>
#include <math.h>
#include <string.h>
#include <sys/stat.h>

/* ---- the tree of entries -------------------------------------------------------- */

typedef struct Node Node;
struct Node {
	char *name;
	char *path; /* "" for the top */
	gboolean dir, link, encrypted;
	guint64 size, packed;
	gboolean packed_known;
	gint64 mtime;
	char *method;
	Node *parent;
	GPtrArray *kids; /* Node, folders only */
	GHashTable *by_name; /* folders only */
};

static void node_free(gpointer p)
{
	Node *n = p;

	if (!n)
		return;
	if (n->kids)
		g_ptr_array_unref(n->kids);
	if (n->by_name)
		g_hash_table_unref(n->by_name);
	g_free(n->name);
	g_free(n->path);
	g_free(n->method);
	g_free(n);
}

static Node *node_new(Node *parent, const char *name, gboolean dir)
{
	Node *n = g_new0(Node, 1);

	n->name = g_strdup(name);
	n->parent = parent;
	n->dir = dir;
	n->mtime = -1;
	if (dir) {
		n->kids = g_ptr_array_new_with_free_func(node_free);
		n->by_name = g_hash_table_new(g_str_hash, g_str_equal);
	}
	if (parent) {
		n->path = *parent->path ? g_strconcat(parent->path, "/", name, NULL) :
					  g_strdup(name);
		g_ptr_array_add(parent->kids, n);
		g_hash_table_insert(parent->by_name, n->name, n);
	} else {
		n->path = g_strdup("");
	}
	return n;
}

/* The folder at `path' under `top', made as needed. */
static Node *folder_at(Node *top, const char *path)
{
	char **parts = g_strsplit(path, "/", -1);
	Node *n = top;

	for (char **p = parts; *p; p++) {
		Node *k;

		if (!**p)
			continue;
		k = g_hash_table_lookup(n->by_name, *p);
		if (k && !k->dir) {
			/* A file and a folder of one name: the folder wins the
			 * listing, the file keeps its own row. */
			k = NULL;
		}
		if (!k)
			k = node_new(n, *p, TRUE);
		n = k;
	}
	g_strfreev(parts);
	return n;
}

static void sum_folders(Node *n)
{
	n->size = n->packed = 0;
	n->packed_known = TRUE;
	for (guint i = 0; i < n->kids->len; i++) {
		Node *k = g_ptr_array_index(n->kids, i);

		if (k->dir)
			sum_folders(k);
		n->size += k->size;
		n->packed += k->packed;
		n->packed_known = n->packed_known && k->packed_known;
	}
}

static Node *build_tree(GPtrArray *entries)
{
	Node *top = node_new(NULL, "", TRUE);

	for (guint i = 0; entries && i < entries->len; i++) {
		ArEntry *e = g_ptr_array_index(entries, i);
		char *dir = g_path_get_dirname(e->path);
		char *base = g_path_get_basename(e->path);
		Node *parent = folder_at(top, strcmp(dir, ".") ? dir : "");
		Node *n = g_hash_table_lookup(parent->by_name, base);

		if (e->dir) {
			if (!n || !n->dir)
				n = node_new(parent, base, TRUE);
		} else {
			n = node_new(parent, base, FALSE);
			n->size = e->size;
			n->packed = e->packed;
			n->packed_known = e->packed_known;
		}
		n->link = e->link;
		n->encrypted = e->encrypted;
		n->mtime = e->mtime;
		g_free(n->method);
		n->method = g_strdup(e->method);
		g_free(dir);
		g_free(base);
	}
	sum_folders(top);
	return top;
}

static Node *node_find(Node *top, const char *path)
{
	char **parts = g_strsplit(path, "/", -1);
	Node *n = top;

	for (char **p = parts; *p && n; p++) {
		if (!**p)
			continue;
		n = n->dir ? g_hash_table_lookup(n->by_name, *p) : NULL;
	}
	g_strfreev(parts);
	return n;
}

/* ---- the window ---------------------------------------------------------------- */

enum {
	COL_ICON,
	COL_NAME,
	COL_SIZE,
	COL_PACKED,
	COL_TYPE,
	COL_MODIFIED,
	COL_LOCK,
	COL_NODE,
	N_COLS,
};

typedef struct {
	char *archive;
	char *name;
	ExArchiveType type;
	char *password;
	GtkWidget *win, *stack, *spinner, *error_title, *error_text, *retry;
	GtkWidget *tree, *crumbs, *back, *up, *status, *status_sel;
	GtkWidget *b_unpack, *b_unpack_sel, *b_test, *b_add, *b_props;
	GtkListStore *store;
	GtkTreeViewColumn *packed_col;
	ArJob *listing;
	Node *top, *cur;
	GPtrArray *back_stack; /* paths */
	char *restore; /* the folder to show again after a reload */
	ArInfo info;
	char *temp; /* the window's private folder, made when first needed */
	guint opens;
	gboolean closed;
	char **drag_items; /* the items being dragged out, and their folder */
	char *drag_base;
	gboolean drop_lit; /* a drop over the list is shown */
	ArJob *checking; /* a password being tried before files are added */
} Viewer;

static void load(Viewer *v);
static void show_folder(Viewer *v, Node *n, gboolean remember);

static char *private_root(void)
{
	const char *rt = g_getenv("XDG_RUNTIME_DIR");
	char *root;

	if (rt && *rt && g_file_test(rt, G_FILE_TEST_IS_DIR))
		root = g_build_filename(rt, "likeos-archiver", NULL);
	else
		root = g_build_filename(g_get_user_cache_dir(), "likeos", "archiver", NULL);
	if (g_mkdir_with_parents(root, 0700) != 0) {
		g_free(root);
		return NULL;
	}
	chmod(root, 0700);
	return root;
}

/* A new folder of its own under the window's private folder. */
static char *private_dir(Viewer *v, const char *what)
{
	char *tmpl, *made;

	if (!v->temp) {
		char *root = private_root();

		if (!root)
			return NULL;
		tmpl = g_build_filename(root, "view-XXXXXX", NULL);
		g_free(root);
		v->temp = g_mkdtemp_full(tmpl, 0700);
		if (!v->temp) {
			g_free(tmpl);
			return NULL;
		}
	}
	tmpl = g_strdup_printf("%s/%s-%u-XXXXXX", v->temp, what, ++v->opens);
	made = g_mkdtemp_full(tmpl, 0700);
	if (!made)
		g_free(tmpl);
	return made;
}

static void set_password(Viewer *v, const char *pw)
{
	if (!pw || (v->password && !strcmp(v->password, pw)))
		return;
	if (v->password) {
		memset(v->password, 0, strlen(v->password));
		g_free(v->password);
	}
	v->password = g_strdup(pw);
}

static void info_clear(ArInfo *i)
{
	g_free(i->format);
	g_free(i->method);
	g_free(i->comment);
	memset(i, 0, sizeof(*i));
}

/* ---- the list ---------------------------------------------------------------------- */

static char *type_of(Node *n)
{
	char *ct, *desc;

	if (n->dir)
		return g_strdup("File folder");
	if (n->link)
		return g_strdup("Link");
	ct = g_content_type_guess(n->name, NULL, 0, NULL);
	desc = g_content_type_get_description(ct);
	g_free(ct);
	return desc;
}

static char *when(gint64 t)
{
	GDateTime *dt;
	char *s;

	if (t < 0)
		return g_strdup("");
	dt = g_date_time_new_from_unix_local(t);
	if (!dt)
		return g_strdup("");
	s = g_date_time_format(dt, "%x %H:%M");
	g_date_time_unref(dt);
	return s;
}

static void fill(Viewer *v)
{
	GtkTreeIter it;

	gtk_list_store_clear(v->store);
	for (guint i = 0; i < v->cur->kids->len; i++) {
		Node *n = g_ptr_array_index(v->cur->kids, i);
		GIcon *icon = ar_ui_icon_for_name(n->name, n->dir);
		char *size = n->dir ? g_strdup("") : ar_ui_size(n->size);
		char *packed = n->dir || !n->packed_known ? g_strdup("") : ar_ui_size(n->packed);
		char *type = type_of(n);
		char *mod = when(n->mtime);

		gtk_list_store_insert_with_values(v->store, &it, -1, COL_ICON, icon,
						  COL_NAME, n->name, COL_SIZE, size,
						  COL_PACKED, packed, COL_TYPE, type,
						  COL_MODIFIED, mod, COL_LOCK,
						  n->encrypted ? "likeos-lock-symbolic" : NULL,
						  COL_NODE, n, -1);
		g_object_unref(icon);
		g_free(size);
		g_free(packed);
		g_free(type);
		g_free(mod);
	}
}

static Node *row_node(GtkTreeModel *m, GtkTreeIter *it)
{
	Node *n = NULL;

	gtk_tree_model_get(m, it, COL_NODE, &n, -1);
	return n;
}

static int folders_first(Node *a, Node *b)
{
	return (b->dir ? 1 : 0) - (a->dir ? 1 : 0);
}

static int sort_rows(GtkTreeModel *m, GtkTreeIter *ia, GtkTreeIter *ib, gpointer col)
{
	Node *a = row_node(m, ia), *b = row_node(m, ib);
	int c, ff;
	GtkSortType order;
	int sc;

	if (!a || !b)
		return 0;
	/* Folders stay on top whichever way the column is sorted. */
	gtk_tree_sortable_get_sort_column_id(GTK_TREE_SORTABLE(m), &sc, &order);
	ff = folders_first(a, b);
	if (ff)
		return order == GTK_SORT_DESCENDING ? -ff : ff;
	switch (GPOINTER_TO_INT(col)) {
	case COL_SIZE:
		c = a->size < b->size ? -1 : a->size > b->size;
		break;
	case COL_PACKED:
		c = a->packed < b->packed ? -1 : a->packed > b->packed;
		break;
	case COL_MODIFIED:
		c = a->mtime < b->mtime ? -1 : a->mtime > b->mtime;
		break;
	case COL_TYPE: {
		char *ta = type_of(a), *tb = type_of(b);

		c = g_utf8_collate(ta, tb);
		g_free(ta);
		g_free(tb);
		break;
	}
	default:
		c = 0;
	}
	if (!c) {
		char *ka = g_utf8_collate_key_for_filename(a->name, -1);
		char *kb = g_utf8_collate_key_for_filename(b->name, -1);

		c = strcmp(ka, kb);
		g_free(ka);
		g_free(kb);
	}
	return c;
}

static GList *selected_nodes(Viewer *v)
{
	GtkTreeSelection *sel = gtk_tree_view_get_selection(GTK_TREE_VIEW(v->tree));
	GtkTreeModel *m;
	GList *rows = gtk_tree_selection_get_selected_rows(sel, &m), *out = NULL;

	for (GList *l = rows; l; l = l->next) {
		GtkTreeIter it;

		if (gtk_tree_model_get_iter(m, &it, l->data))
			out = g_list_prepend(out, row_node(m, &it));
	}
	g_list_free_full(rows, (GDestroyNotify)gtk_tree_path_free);
	return g_list_reverse(out);
}

static void update_status(Viewer *v)
{
	GList *sel = v->cur ? selected_nodes(v) : NULL;
	guint n = v->cur ? v->cur->kids->len : 0;
	char *s = g_strdup_printf("%u %s", n, n == 1 ? "item" : "items");
	guint count = g_list_length(sel);

	gtk_label_set_text(GTK_LABEL(v->status), s);
	g_free(s);
	if (count) {
		guint64 bytes = 0;
		gboolean files_only = TRUE;
		char *sz;

		for (GList *l = sel; l; l = l->next) {
			Node *k = l->data;

			bytes += k->size;
			files_only = files_only && !k->dir;
		}
		sz = ar_ui_size(bytes);
		s = g_strdup_printf("%u %s selected  %s", count,
				    count == 1 ? "item" : "items", sz);
		g_free(sz);
		gtk_label_set_text(GTK_LABEL(v->status_sel), s);
		g_free(s);
	} else {
		gtk_label_set_text(GTK_LABEL(v->status_sel), "");
	}
	gtk_widget_set_sensitive(v->b_unpack_sel, count > 0);
	g_list_free(sel);
}

static void crumbs_update(Viewer *v)
{
	GPtrArray *labels = g_ptr_array_new(), *icons = g_ptr_array_new();
	GPtrArray *chain = g_ptr_array_new();
	char *edit;

	for (Node *n = v->cur; n; n = n->parent)
		g_ptr_array_insert(chain, 0, n);
	for (guint i = 0; i < chain->len; i++) {
		Node *n = g_ptr_array_index(chain, i);

		g_ptr_array_add(labels, i ? n->name : v->name);
		g_ptr_array_add(icons, i ? NULL : "likeos-compress-symbolic");
	}
	lx_breadcrumb_set_crumbs(LX_BREADCRUMB(v->crumbs),
				 (const char *const *)labels->pdata,
				 (const char *const *)icons->pdata, NULL, labels->len);
	edit = *v->cur->path ? g_strconcat("/", v->cur->path, NULL) : g_strdup("/");
	lx_breadcrumb_set_edit_text(LX_BREADCRUMB(v->crumbs), edit);
	g_free(edit);
	g_ptr_array_unref(labels);
	g_ptr_array_unref(icons);
	g_ptr_array_unref(chain);
}

static void show_folder(Viewer *v, Node *n, gboolean remember)
{
	if (!n || !n->dir)
		return;
	if (remember && v->cur && v->cur != n)
		g_ptr_array_add(v->back_stack, g_strdup(v->cur->path));
	v->cur = n;
	ar_ui_trace("folder /%s (%u items)", n->path, n->kids->len);
	fill(v);
	crumbs_update(v);
	gtk_widget_set_sensitive(v->up, n->parent != NULL);
	gtk_widget_set_sensitive(v->back, v->back_stack->len > 0);
	gtk_stack_set_visible_child_name(GTK_STACK(v->stack),
					 n->kids->len ? "list" : "empty");
	update_status(v);
	if (n->kids->len) {
		GtkTreePath *first = gtk_tree_path_new_first();

		gtk_tree_view_set_cursor(GTK_TREE_VIEW(v->tree), first, NULL, FALSE);
		gtk_tree_selection_unselect_all(
			gtk_tree_view_get_selection(GTK_TREE_VIEW(v->tree)));
		gtk_tree_path_free(first);
		gtk_widget_grab_focus(v->tree);
	}
}

/* ---- reading the archive ------------------------------------------------------------- */

static char *ask_password(ArJob *job, const char *archive, const char *entry,
			  gboolean wrong, gpointer data)
{
	Viewer *v = data;

	return ar_ui_ask_password_wait(GTK_WINDOW(v->win), archive, entry, wrong);
}

static gboolean any_packed(GPtrArray *entries)
{
	for (guint i = 0; entries && i < entries->len; i++) {
		const ArEntry *e = g_ptr_array_index(entries, i);

		if (!e->dir && e->packed_known)
			return TRUE;
	}
	return FALSE;
}

static gboolean listed(gpointer data)
{
	Viewer *v = data;
	ArJob *j = v->listing;
	ArResult r;

	v->listing = NULL;
	if (v->closed) {
		/* The window went while the listing was read: the last of it. */
		ar_job_unref(j);
		g_free(v);
		return G_SOURCE_REMOVE;
	}
	gtk_spinner_stop(GTK_SPINNER(v->spinner));
	r = ar_job_result(j);
	if (r == AR_RESULT_OK || r == AR_RESULT_PARTIAL) {
		const ArInfo *i = ar_job_info(j);
		Node *at;

		set_password(v, ar_job_password(j));
		ar_ui_trace("listed %u entries", ar_job_entries(j) ? ar_job_entries(j)->len : 0);
		info_clear(&v->info);
		if (i) {
			v->info = *i;
			v->info.format = g_strdup(i->format);
			v->info.method = g_strdup(i->method);
			v->info.comment = g_strdup(i->comment);
		}
		node_free(v->top);
		v->top = build_tree(ar_job_entries(j));
		/* Some archives (a zip read without its directory, a tar) do not
		 * say what each item takes: no column of blanks then. */
		gtk_tree_view_column_set_visible(v->packed_col,
						 any_packed(ar_job_entries(j)));
		v->cur = NULL;
		g_ptr_array_set_size(v->back_stack, 0);
		at = v->restore ? node_find(v->top, v->restore) : NULL;
		g_clear_pointer(&v->restore, g_free);
		gtk_widget_set_sensitive(v->b_unpack, TRUE);
		gtk_widget_set_sensitive(v->b_test, TRUE);
		gtk_widget_set_sensitive(v->b_props, TRUE);
		gtk_widget_set_sensitive(v->b_add, TRUE);
		gtk_widget_set_sensitive(v->crumbs, TRUE);
		/* An archive holding one folder alone opens at the top all the
		 * same: the folder is what the user sees first. */
		show_folder(v, at && at->dir ? at : v->top, FALSE);
	} else if (r == AR_RESULT_CANCELLED) {
		ar_ui_trace("listing needs a password");
		gtk_label_set_text(GTK_LABEL(v->error_title),
				   "The archive is protected with a password");
		gtk_label_set_text(GTK_LABEL(v->error_text),
				   "Its contents are shown once the password is given.");
		gtk_button_set_label(GTK_BUTTON(v->retry), "_Enter password");
		gtk_stack_set_visible_child_name(GTK_STACK(v->stack), "error");
		gtk_widget_grab_focus(v->retry);
	} else {
		const char *e = ar_job_error(j);

		ar_ui_trace("cannot open: %s", e ? e : "?");
		gtk_label_set_text(GTK_LABEL(v->error_title), "The archive cannot be opened");
		gtk_label_set_text(GTK_LABEL(v->error_text),
				   e ? e : "It is damaged, or not an archive this program reads.");
		gtk_button_set_label(GTK_BUTTON(v->retry), "_Try again");
		gtk_stack_set_visible_child_name(GTK_STACK(v->stack), "error");
	}
	ar_job_unref(j);
	return G_SOURCE_REMOVE;
}

static void list_finished(ArJob *job, gpointer data)
{
	g_idle_add(listed, data);
}

static const ArHandler list_handler = {
	.ask_password = ask_password,
	.finished = list_finished,
};

static void load(Viewer *v)
{
	ArExtractOptions o = { 0 };

	if (v->listing)
		return;
	if (v->cur && !v->restore)
		v->restore = g_strdup(v->cur->path);
	o.archive = v->archive;
	o.password = v->password;
	v->listing = ar_job_new_list(&o, &list_handler, v);
	gtk_stack_set_visible_child_name(GTK_STACK(v->stack), "loading");
	gtk_spinner_start(GTK_SPINNER(v->spinner));
	gtk_widget_set_sensitive(v->b_unpack, FALSE);
	gtk_widget_set_sensitive(v->b_unpack_sel, FALSE);
	gtk_widget_set_sensitive(v->b_test, FALSE);
	gtk_widget_set_sensitive(v->b_props, FALSE);
	gtk_widget_set_sensitive(v->b_add, FALSE);
	ar_job_start(v->listing);
}

/* ---- opening an item ------------------------------------------------------------ */

typedef struct {
	Viewer *v;
	char *path; /* where the item lands */
	gboolean archive_inside;
	gboolean closed_check;
} Opening;

static GPtrArray *open_viewers;

static gboolean viewer_alive(Viewer *v)
{
	return open_viewers && g_ptr_array_find(open_viewers, v, NULL) && !v->closed;
}

static void opened(ArRun *r, ArResult res, gpointer data)
{
	Opening *o = data;

	if (viewer_alive(o->v)) {
		set_password(o->v, ar_run_password(r));
		if ((res == AR_RESULT_OK || res == AR_RESULT_PARTIAL) &&
		    g_file_test(o->path, G_FILE_TEST_EXISTS)) {
			if (o->archive_inside && ex_archive_probe(o->path) != EX_ARCHIVE_NONE) {
				ar_ui_trace("nested %s", o->path);
				ar_viewer_open(o->path, NULL);
			} else {
				ar_ui_open_path(GTK_WINDOW(o->v->win), o->path);
			}
		}
	}
	g_free(o->path);
	g_free(o);
}

static void open_node(Viewer *v, Node *n)
{
	ArExtractOptions x = { 0 };
	char *dest;
	char *only[2] = { n->path, NULL };
	ArRun *r;
	Opening *o;

	if (n->dir) {
		show_folder(v, n, TRUE);
		return;
	}
	dest = private_dir(v, "open");
	if (!dest) {
		ar_ui_error(GTK_WINDOW(v->win), "The item cannot be opened",
			    "No private folder could be made to unpack it into.");
		return;
	}
	x.archive = v->archive;
	x.dest = dest;
	x.paths = AR_PATHS_FULL;
	x.overwrite = AR_OVERWRITE_ALWAYS;
	x.password = v->password;
	x.only = only;
	x.base = n->parent && *n->parent->path ? n->parent->path : NULL;
	o = g_new0(Opening, 1);
	o->v = v;
	o->path = g_build_filename(dest, n->name, NULL);
	o->archive_inside = ex_archive_type_from_name(n->name) != EX_ARCHIVE_NONE;
	r = ar_run_new(GTK_WINDOW(v->win));
	ar_run_set_quiet(r, TRUE);
	ar_run_add_extract(r, &x);
	ar_run_start(r, opened, o);
	g_free(dest);
}

static void on_row_activated(GtkTreeView *tv, GtkTreePath *path,
			     GtkTreeViewColumn *col, Viewer *v)
{
	GtkTreeIter it;
	GtkTreeModel *m = gtk_tree_view_get_model(tv);

	if (gtk_tree_model_get_iter(m, &it, path))
		open_node(v, row_node(m, &it));
}

/* ---- the commands ---------------------------------------------------------------- */

static void reloaded(ArRun *r, ArResult res, gpointer data)
{
	Viewer *v = data;

	if (!viewer_alive(v))
		return;
	set_password(v, ar_run_password(r));
}

static void unpack(Viewer *v, gboolean selection)
{
	char *archives[2] = { v->archive, NULL };
	ArExtractOptions o;
	GList *sel = selection ? selected_nodes(v) : NULL;
	ArRun *r;

	if (selection && !sel)
		return;
	if (!ar_extract_dialog(GTK_WINDOW(v->win), archives, g_list_length(sel), &o)) {
		g_list_free(sel);
		return;
	}
	o.archive = g_strdup(v->archive);
	if (!o.password && v->password)
		o.password = g_strdup(v->password);
	if (selection) {
		GPtrArray *only = g_ptr_array_new();

		for (GList *l = sel; l; l = l->next)
			g_ptr_array_add(only, g_strdup(((Node *)l->data)->path));
		g_ptr_array_add(only, NULL);
		o.only = (char **)g_ptr_array_free(only, FALSE);
		o.base = *v->cur->path ? g_strdup(v->cur->path) : NULL;
	}
	r = ar_run_new(GTK_WINDOW(v->win));
	ar_run_add_extract(r, &o);
	ar_run_start(r, reloaded, v);
	ar_extract_options_clear(&o);
	g_list_free(sel);
}

static void on_unpack(GtkButton *b, Viewer *v)
{
	unpack(v, FALSE);
}

static void on_unpack_selected(GtkButton *b, Viewer *v)
{
	unpack(v, TRUE);
}

static void on_test(GtkButton *b, Viewer *v)
{
	ArExtractOptions o = { 0 };
	ArRun *r = ar_run_new(GTK_WINDOW(v->win));

	o.archive = v->archive;
	o.password = v->password;
	ar_run_add_test(r, &o);
	ar_run_start(r, reloaded, v);
}

/* The format an archive of this kind is written in, when it can be. */
static const char *update_format(ExArchiveType t)
{
	switch (t) {
	case EX_ARCHIVE_ZIP:
		return "zip";
	case EX_ARCHIVE_TAR:
		return "tar";
	case EX_ARCHIVE_TAR_GZ:
		return "tar.gz";
	case EX_ARCHIVE_TAR_XZ:
		return "tar.xz";
	case EX_ARCHIVE_TAR_ZST:
		return "tar.zst";
	case EX_ARCHIVE_TAR_BZ2:
		return "tar.bz2";
	case EX_ARCHIVE_7Z:
		return ar_7zip_program() ? "7z" : NULL;
	default:
		return NULL;
	}
}

static void added(ArRun *r, ArResult res, gpointer data)
{
	Viewer *v = data;

	if (!viewer_alive(v))
		return;
	set_password(v, ar_run_password(r));
	if (res != AR_RESULT_CANCELLED)
		load(v);
}

static void prop_row(GtkWidget *grid, int *row, const char *key, const char *value)
{
	GtkWidget *v = gtk_label_new(value);

	gtk_label_set_xalign(GTK_LABEL(v), 0);
	gtk_label_set_selectable(GTK_LABEL(v), TRUE);
	gtk_label_set_ellipsize(GTK_LABEL(v), PANGO_ELLIPSIZE_MIDDLE);
	gtk_label_set_max_width_chars(GTK_LABEL(v), 44);
	gtk_widget_set_can_focus(v, FALSE);
	ar_ui_row(grid, row, key, v);
}

static void on_properties(GtkButton *b, Viewer *v)
{
	GtkWidget *page, *grid, *d;
	GIcon *icon = ar_ui_icon_for_name(v->name, FALSE);
	char *s, *loc, *dir = g_path_get_dirname(v->archive);
	int row = 0;
	GStatBuf st;
	guint64 size = g_stat(v->archive, &st) == 0 ? (guint64)st.st_size : v->info.size;

	d = ar_ui_form_new(GTK_WINDOW(v->win), "Properties", icon, v->name,
			   v->info.format ? v->info.format : ex_archive_type_label(v->type),
			   &page);
	g_object_unref(icon);
	grid = ar_ui_card(page, NULL);
	loc = ar_ui_display_path(dir);
	prop_row(grid, &row, "Location", loc);
	g_free(loc);
	g_free(dir);
	prop_row(grid, &row, "Format", v->info.format ? v->info.format :
							 ex_archive_type_label(v->type));
	if (v->info.method)
		prop_row(grid, &row, "Method", v->info.method);
	grid = ar_ui_card(page, "SIZE");
	row = 0;
	s = ar_ui_size(v->info.unpacked);
	prop_row(grid, &row, "Unpacked", s);
	g_free(s);
	s = ar_ui_size(size);
	prop_row(grid, &row, "Packed", s);
	g_free(s);
	if (v->info.unpacked) {
		s = g_strdup_printf("%d%%", (int)MIN(999.0, 100.0 * size / v->info.unpacked + 0.5));
		prop_row(grid, &row, "Ratio", s);
		g_free(s);
	}
	s = g_strdup_printf("%u %s, %u %s", v->info.files,
			    v->info.files == 1 ? "file" : "files", v->info.folders,
			    v->info.folders == 1 ? "folder" : "folders");
	prop_row(grid, &row, "Contains", s);
	g_free(s);
	grid = ar_ui_card(page, "MORE");
	row = 0;
	prop_row(grid, &row, "Encrypted",
		 v->info.encrypted_names ? "Yes, the names too" :
		 v->info.encrypted	 ? "Yes" :
					   "No");
	/* A zip is never solid: each file is packed on its own. */
	prop_row(grid, &row, "Solid",
		 v->info.solid > 0 ? "Yes" :
		 v->info.solid == 0 || v->type == EX_ARCHIVE_ZIP ? "No" :
								  "Not known");
	if (v->info.comment && *v->info.comment) {
		GtkWidget *c = gtk_label_new(v->info.comment);

		gtk_label_set_xalign(GTK_LABEL(c), 0);
		gtk_label_set_line_wrap(GTK_LABEL(c), TRUE);
		gtk_label_set_max_width_chars(GTK_LABEL(c), 44);
		gtk_label_set_selectable(GTK_LABEL(c), TRUE);
		ar_ui_row(grid, &row, "Comment", c);
	}
	gtk_dialog_add_button(GTK_DIALOG(d), "_Close", GTK_RESPONSE_CLOSE);
	gtk_widget_show_all(gtk_dialog_get_content_area(GTK_DIALOG(d)));
	gtk_dialog_run(GTK_DIALOG(d));
	gtk_widget_destroy(d);
}

static void on_back(GtkButton *b, Viewer *v)
{
	char *path;
	Node *n;

	if (!v->back_stack->len || !v->top)
		return;
	path = g_strdup(g_ptr_array_index(v->back_stack, v->back_stack->len - 1));
	g_ptr_array_remove_index(v->back_stack, v->back_stack->len - 1);
	n = node_find(v->top, path);
	show_folder(v, n ? n : v->top, FALSE);
	g_free(path);
}

static void on_up(GtkButton *b, Viewer *v)
{
	if (v->cur && v->cur->parent) {
		const char *from = v->cur->name;
		Node *parent = v->cur->parent;
		char *name = g_strdup(from);
		GtkTreeIter it;
		GtkTreeModel *m = gtk_tree_view_get_model(GTK_TREE_VIEW(v->tree));

		show_folder(v, parent, TRUE);
		/* The folder just left is the one selected. */
		if (gtk_tree_model_get_iter_first(m, &it)) {
			do {
				Node *n = row_node(m, &it);

				if (n && !strcmp(n->name, name)) {
					GtkTreePath *p = gtk_tree_model_get_path(m, &it);

					gtk_tree_view_set_cursor(GTK_TREE_VIEW(v->tree), p, NULL,
								 FALSE);
					gtk_tree_path_free(p);
					break;
				}
			} while (gtk_tree_model_iter_next(m, &it));
		}
		g_free(name);
	}
}

static void on_retry(GtkButton *b, Viewer *v)
{
	load(v);
}

static void on_crumb(LxBreadcrumb *bc, guint index, Viewer *v)
{
	GPtrArray *chain = g_ptr_array_new();

	for (Node *n = v->cur; n; n = n->parent)
		g_ptr_array_insert(chain, 0, n);
	if (index < chain->len)
		show_folder(v, g_ptr_array_index(chain, index), TRUE);
	g_ptr_array_unref(chain);
}

static void on_crumb_text(LxBreadcrumb *bc, const char *text, Viewer *v)
{
	Node *n = v->top ? node_find(v->top, text) : NULL;

	if (n && n->dir)
		show_folder(v, n, TRUE);
	else
		gtk_widget_error_bell(v->win);
	lx_breadcrumb_stop_edit(bc);
}

static void crumb_child(GtkButton *b, Viewer *v)
{
	Node *n = g_object_get_data(G_OBJECT(b), "ar-node");
	GtkWidget *pop = gtk_widget_get_ancestor(GTK_WIDGET(b), GTK_TYPE_POPOVER);

	if (pop)
		gtk_popover_popdown(GTK_POPOVER(pop));
	show_folder(v, n, TRUE);
}

static void on_crumb_children(LxBreadcrumb *bc, guint index, GtkWidget *box, Viewer *v)
{
	GPtrArray *chain = g_ptr_array_new();
	Node *at;

	for (Node *n = v->cur; n; n = n->parent)
		g_ptr_array_insert(chain, 0, n);
	at = index < chain->len ? g_ptr_array_index(chain, index) : NULL;
	for (guint i = 0; at && i < at->kids->len; i++) {
		Node *k = g_ptr_array_index(at->kids, i);
		GtkWidget *b;

		if (!k->dir)
			continue;
		b = gtk_button_new_with_label(k->name);
		gtk_button_set_relief(GTK_BUTTON(b), GTK_RELIEF_NONE);
		gtk_widget_set_halign(gtk_bin_get_child(GTK_BIN(b)), GTK_ALIGN_START);
		g_object_set_data(G_OBJECT(b), "ar-node", k);
		g_signal_connect(b, "clicked", G_CALLBACK(crumb_child), v);
		gtk_box_pack_start(GTK_BOX(box), b, FALSE, FALSE, 0);
		gtk_widget_show(b);
	}
	g_ptr_array_unref(chain);
}

static void on_selection(GtkTreeSelection *s, Viewer *v)
{
	update_status(v);
}

static gboolean on_key(GtkWidget *w, GdkEventKey *e, Viewer *v)
{
	guint mods = e->state & gtk_accelerator_get_default_mod_mask();

	if (lx_breadcrumb_is_editing(LX_BREADCRUMB(v->crumbs)))
		return FALSE;
	if ((mods == GDK_MOD1_MASK && e->keyval == GDK_KEY_Up) ||
	    (!mods && e->keyval == GDK_KEY_BackSpace)) {
		on_up(NULL, v);
		return TRUE;
	}
	if (mods == GDK_MOD1_MASK && e->keyval == GDK_KEY_Left) {
		on_back(NULL, v);
		return TRUE;
	}
	if (!mods && e->keyval == GDK_KEY_F5) {
		load(v);
		return TRUE;
	}
	if (mods == GDK_CONTROL_MASK && (e->keyval == GDK_KEY_w || e->keyval == GDK_KEY_q)) {
		gtk_window_close(GTK_WINDOW(v->win));
		return TRUE;
	}
	if (mods == GDK_CONTROL_MASK && e->keyval == GDK_KEY_l) {
		lx_breadcrumb_edit(LX_BREADCRUMB(v->crumbs));
		return TRUE;
	}
	if (mods == GDK_MOD1_MASK && e->keyval == GDK_KEY_Return) {
		if (v->top)
			on_properties(NULL, v);
		return TRUE;
	}
	return FALSE;
}

/* ---- dragging items out ---------------------------------------------------------- */

/* Items are dragged out with the direct save protocol of X: nothing is
 * unpacked while the drag passes over places.  At the drop the place
 * names its folder, the drop is answered at once, and the items are then
 * unpacked there with the progress window -- asking for the password over
 * it when one is needed.  The desktop and Explorer take such drops. */
#define XDS_ATOM "XdndDirectSave0"
#define XDS_TYPE "text/plain"

static void drag_forget(Viewer *v)
{
	g_clear_pointer(&v->drag_items, g_strfreev);
	g_clear_pointer(&v->drag_base, g_free);
}

/* At the drag's start: what goes, and the name offered to the place (the
 * item's own; for several items the place's folder is all that counts). */
static void xds_begin(Viewer *v, GdkDragContext *ctx, GList *sel)
{
	GPtrArray *a = g_ptr_array_new();
	GdkWindow *src = gdk_drag_context_get_source_window(ctx);
	const char *name = sel->next ? "items" : ((Node *)sel->data)->name;

	drag_forget(v);
	for (GList *l = sel; l; l = l->next)
		g_ptr_array_add(a, g_strdup(((Node *)l->data)->path));
	g_ptr_array_add(a, NULL);
	v->drag_items = (char **)g_ptr_array_free(a, FALSE);
	v->drag_base = v->cur && *v->cur->path ? g_strdup(v->cur->path) : NULL;
	if (src)
		gdk_property_change(src, gdk_atom_intern_static_string(XDS_ATOM),
				    gdk_atom_intern_static_string(XDS_TYPE), 8,
				    GDK_PROP_MODE_REPLACE, (const guchar *)name,
				    (int)strlen(name));
}

/* The folder the place named at the drop (a local one), or NULL. */
static char *xds_folder(GdkDragContext *ctx)
{
	GdkWindow *src = gdk_drag_context_get_source_window(ctx);
	guchar *data = NULL;
	int len = 0;
	char *uri, *path, *dir = NULL;

	if (!src || !gdk_property_get(src, gdk_atom_intern_static_string(XDS_ATOM),
				      gdk_atom_intern_static_string(XDS_TYPE), 0, 4096,
				      FALSE, NULL, NULL, &len, &data) ||
	    !data)
		return NULL;
	uri = g_strndup((const char *)data, (gsize)len);
	g_free(data);
	path = g_filename_from_uri(uri, NULL, NULL);
	if (path) {
		dir = g_path_get_dirname(path);
		if (!g_file_test(dir, G_FILE_TEST_IS_DIR))
			g_clear_pointer(&dir, g_free);
	}
	g_free(path);
	g_free(uri);
	return dir;
}

typedef struct {
	Viewer *v;
	char **items;
	char *base;
	char *dest;
} DragOut;

static void drag_out_free(DragOut *d)
{
	g_strfreev(d->items);
	g_free(d->base);
	g_free(d->dest);
	g_free(d);
}

static void dropped_out(ArRun *r, ArResult res, gpointer data)
{
	DragOut *d = data;

	if (viewer_alive(d->v))
		set_password(d->v, ar_run_password(r));
	drag_out_free(d);
}

static gboolean unpack_dropped(gpointer data)
{
	DragOut *d = data;
	ArExtractOptions x = { 0 };
	ArRun *r;

	if (!viewer_alive(d->v)) {
		drag_out_free(d);
		return G_SOURCE_REMOVE;
	}
	ar_ui_trace("dropped out to %s", d->dest);
	x.archive = d->v->archive;
	x.dest = d->dest;
	x.paths = AR_PATHS_FULL;
	x.overwrite = AR_OVERWRITE_ASK;
	x.password = d->v->password;
	x.only = d->items;
	x.base = d->base;
	r = ar_run_new(GTK_WINDOW(d->v->win));
	ar_run_set_quiet(r, TRUE);
	ar_run_add_extract(r, &x);
	ar_run_start(r, dropped_out, d);
	return G_SOURCE_REMOVE;
}

/* The place asks at the drop: "S" when the folder it named is taken (the
 * items follow), "E" when not.  One drop per drag. */
static void on_drag_data_get(GtkWidget *w, GdkDragContext *ctx, GtkSelectionData *data,
			     guint info, guint time, Viewer *v)
{
	char *dir = v->drag_items ? xds_folder(ctx) : NULL;
	guchar answer = dir ? 'S' : 'E';

	gtk_selection_data_set(data, gtk_selection_data_get_target(data), 8, &answer, 1);
	if (dir) {
		DragOut *d = g_new0(DragOut, 1);

		d->v = v;
		d->items = v->drag_items;
		d->base = v->drag_base;
		d->dest = dir;
		v->drag_items = NULL;
		v->drag_base = NULL;
		g_idle_add(unpack_dropped, d);
	}
}

static void on_drag_end(GtkWidget *w, GdkDragContext *ctx, Viewer *v)
{
	GdkWindow *src = gdk_drag_context_get_source_window(ctx);

	if (src)
		gdk_property_delete(src, gdk_atom_intern_static_string(XDS_ATOM));
	drag_forget(v);
}

/* The drag's picture, as Explorer draws it: the first item's icon, with
 * up to two more stacked behind it and the number of items on an accent
 * badge when there are several.  Nothing around them and every part
 * opaque: without a compositing manager the drag's window takes the shape
 * of the picture.  It replaces the list's own, a picture of the whole row. */
#define DRAG_ICON 48
#define DRAG_STACK 3

static void on_drag_begin(GtkWidget *w, GdkDragContext *ctx, Viewer *v)
{
	GList *sel = selected_nodes(v);
	guint n = g_list_length(sel);
	int scale = gtk_widget_get_scale_factor(w);
	int stack = n > 2 ? 2 : n > 1 ? 1 : 0;
	int cw = 0, ch = 0, width, height;
	double half, r = 0, ix, iy;
	PangoLayout *count = NULL;
	GdkPixbuf *pix = NULL;
	GdkRGBA accent;
	cairo_surface_t *s;
	cairo_t *cr;

	if (!n)
		return;
	xds_begin(v, ctx, sel);
	{
		Node *first = sel->data;
		GIcon *icon = ar_ui_icon_for_name(first->name, first->dir);
		GtkIconInfo *info = gtk_icon_theme_lookup_by_gicon_for_scale(
			gtk_icon_theme_get_default(), icon, DRAG_ICON, scale,
			GTK_ICON_LOOKUP_FORCE_SIZE);

		if (info) {
			pix = gtk_icon_info_load_icon(info, NULL);
			g_object_unref(info);
		}
		g_object_unref(icon);
	}
	if (!gtk_style_context_lookup_color(gtk_widget_get_style_context(w),
					    "likeos_accent", &accent) &&
	    !gtk_style_context_lookup_color(gtk_widget_get_style_context(w),
					    "theme_selected_bg_color", &accent))
		gdk_rgba_parse(&accent, "#0067c0");
	if (n > 1) {
		char *num = g_strdup_printf("%u", n);
		PangoAttrList *at = pango_attr_list_new();

		count = gtk_widget_create_pango_layout(w, num);
		pango_attr_list_insert(at, pango_attr_weight_new(PANGO_WEIGHT_BOLD));
		pango_layout_set_attributes(count, at);
		pango_layout_get_pixel_size(count, &cw, &ch);
		r = MAX(cw, ch) / 2.0 + 3;
		pango_attr_list_unref(at);
		g_free(num);
	}
	half = DRAG_ICON / 2.0 + DRAG_STACK * stack + 1;
	if (count)
		half = MAX(half, DRAG_ICON / 2.0 + r + 2);
	width = (int)ceil(2 * half);
	iy = MAX(DRAG_STACK * stack, count ? r - 2 : 0);
	height = (int)ceil(iy) + DRAG_ICON + 1;
	ix = (width - DRAG_ICON) / 2.0;
	s = gdk_window_create_similar_image_surface(gtk_widget_get_window(w),
						    CAIRO_FORMAT_ARGB32, width * scale,
						    height * scale, scale);
	if (!s)
		goto out;
	cr = cairo_create(s);
	if (pix) {
		/* The pictures behind first, the front one over them. */
		for (int k = stack; k >= 0; k--) {
			cairo_save(cr);
			cairo_translate(cr, ix + DRAG_STACK * k, iy - DRAG_STACK * k);
			cairo_scale(cr, (double)DRAG_ICON / gdk_pixbuf_get_width(pix),
				    (double)DRAG_ICON / gdk_pixbuf_get_height(pix));
			gdk_cairo_set_source_pixbuf(cr, pix, 0, 0);
			cairo_paint(cr);
			cairo_restore(cr);
		}
	}
	if (count && ex_style_cde()) {
		/* CDE: a raised square in the select colours. */
		ex_style_cde_badge(w, cr, ix + DRAG_ICON - 4, iy + 4, r, count);
	} else if (count) {
		/* An accent disc on a white ring, so it stands off the icon. */
		double cx = ix + DRAG_ICON - 4, cy = iy + 4;

		cairo_arc(cr, cx, cy, r + 1.5, 0, 2 * G_PI);
		cairo_set_source_rgb(cr, 1, 1, 1);
		cairo_fill(cr);
		cairo_arc(cr, cx, cy, r, 0, 2 * G_PI);
		gdk_cairo_set_source_rgba(cr, &accent);
		cairo_fill(cr);
		cairo_set_source_rgb(cr, 1, 1, 1);
		cairo_move_to(cr, cx - cw / 2.0, cy - ch / 2.0);
		pango_cairo_show_layout(cr, count);
	}
	cairo_destroy(cr);
	/* The pointer on the middle of the front icon. */
	cairo_surface_set_device_offset(s, -(width / 2.0) * scale,
					-(iy + DRAG_ICON / 2.0) * scale);
	gtk_drag_set_icon_surface(ctx, s);
	cairo_surface_destroy(s);
out:
	g_clear_object(&count);
	g_clear_object(&pix);
	g_list_free(sel);
}

/* ---- adding files: the Add command, and files dropped on the list ------------------ */

typedef struct {
	Viewer *v;
	char **paths; /* what is added */
	char *into; /* the archive's folder it goes into, or NULL */
	char *check; /* the encrypted item the password is tried on */
	char *password;
	char *dest; /* where that item is unpacked to try it */
	ArJob *job;
} Adding;

static void adding_free(Adding *a)
{
	g_strfreev(a->paths);
	g_free(a->into);
	g_free(a->check);
	if (a->password) {
		memset(a->password, 0, strlen(a->password));
		g_free(a->password);
	}
	if (a->dest) {
		ar_remove_tree(a->dest);
		g_free(a->dest);
	}
	if (a->job)
		ar_job_unref(a->job);
	g_free(a);
}

static void add_start(Adding *a)
{
	Viewer *v = a->v;
	ArCreateOptions o = { 0 };
	ArRun *r;

	o.inputs = g_strdupv(a->paths);
	o.output = g_strdup(v->archive);
	o.format = g_strdup(update_format(v->type));
	o.level = ar_level_default(o.format);
	o.update = AR_UPDATE_ADD_REPLACE;
	o.into = g_strdup(a->into);
	/* The archive's own password: what is added is encrypted the same
	 * way, and what is there is read again with it. */
	o.password = g_strdup(v->password);
	r = ar_run_new(GTK_WINDOW(v->win));
	ar_run_add_create(r, &o);
	ar_run_start(r, added, v);
	ar_create_options_clear(&o);
	adding_free(a);
}

/* The smallest encrypted file under `n': the password is tried on it. */
static Node *smallest_encrypted(Node *n, Node *best)
{
	for (guint i = 0; n->kids && i < n->kids->len; i++) {
		Node *k = g_ptr_array_index(n->kids, i);

		if (k->dir)
			best = smallest_encrypted(k, best);
		else if (k->encrypted && (!best || k->size < best->size))
			best = k;
	}
	return best;
}

static void busy(Viewer *v, gboolean on)
{
	GdkWindow *g = v->win ? gtk_widget_get_window(v->win) : NULL;
	GdkCursor *c = NULL;

	if (!g)
		return;
	if (on)
		c = gdk_cursor_new_from_name(gdk_window_get_display(g), "progress");
	gdk_window_set_cursor(g, c);
	if (c)
		g_object_unref(c);
}

static void check_password(Adding *a, gboolean wrong);

static gboolean password_checked(gpointer data)
{
	Adding *a = data;
	Viewer *v = a->v;
	ArResult res = ar_job_result(a->job);

	if (!viewer_alive(v)) {
		adding_free(a);
		return G_SOURCE_REMOVE;
	}
	v->checking = NULL;
	busy(v, FALSE);
	g_clear_pointer(&a->job, ar_job_unref);
	ar_remove_tree(a->dest);
	g_clear_pointer(&a->dest, g_free);
	if (res == AR_RESULT_OK || res == AR_RESULT_PARTIAL) {
		set_password(v, a->password);
		add_start(a);
	} else if (res == AR_RESULT_CANCELLED) {
		/* The password did not open the item. */
		ar_ui_trace("password does not fit");
		check_password(a, TRUE);
	} else {
		ar_ui_error(GTK_WINDOW(v->win), "The files cannot be added",
			    "The archive cannot be read to check the password.");
		adding_free(a);
	}
	return G_SOURCE_REMOVE;
}

static char *check_ask(ArJob *job, const char *archive, const char *entry,
		       gboolean wrong, gpointer data)
{
	/* The password given is the one tried: another is not asked here. */
	return NULL;
}

static void check_finished(ArJob *job, gpointer data)
{
	g_idle_add(password_checked, data);
}

static const ArHandler check_handler = {
	.ask_password = check_ask,
	.finished = check_finished,
};

/* What is added to an encrypted archive is encrypted with its password:
 * it is asked for first and tried on an encrypted item, so a mistyped one
 * never goes into the archive. */
static void check_password(Adding *a, gboolean wrong)
{
	Viewer *v = a->v;
	ArExtractOptions x = { 0 };
	char *only[2] = { a->check, NULL };

	if (a->password) {
		memset(a->password, 0, strlen(a->password));
		g_clear_pointer(&a->password, g_free);
	}
	a->password = ar_ui_ask_password(GTK_WINDOW(v->win), v->archive, NULL, wrong);
	if (!a->password || !(a->dest = private_dir(v, "check"))) {
		adding_free(a);
		return;
	}
	x.archive = v->archive;
	x.dest = a->dest;
	x.paths = AR_PATHS_FULL;
	x.overwrite = AR_OVERWRITE_ALWAYS;
	x.password = a->password;
	x.only = only;
	a->job = ar_job_new_extract(&x, &check_handler, a);
	v->checking = a->job;
	busy(v, TRUE);
	ar_job_start(a->job);
}

/* Add `paths' to the folder shown; `ask' first when they were dropped. */
static void add_items(Viewer *v, char **paths, gboolean ask)
{
	guint n = g_strv_length(paths), replaced = 0;
	const char *where = v->cur && *v->cur->path ? v->cur->path : NULL;
	Adding *a;
	Node *enc;

	if (!n)
		return;
	if (!update_format(v->type)) {
		ar_ui_error(GTK_WINDOW(v->win), "Files cannot be added to this archive",
			    "Archives of this kind are written in one go; make a new "
			    "archive with Explorer's Archive menu instead.");
		return;
	}
	for (guint i = 0; i < n; i++) {
		char *name = g_path_get_basename(paths[i]);

		if (!strcmp(paths[i], v->archive)) {
			g_free(name);
			ar_ui_error(GTK_WINDOW(v->win), "The archive cannot hold itself",
				    "Choose other files to add.");
			return;
		}
		if (v->cur && v->cur->by_name &&
		    g_hash_table_contains(v->cur->by_name, name))
			replaced++;
		g_free(name);
	}
	if (ask) {
		char *base = g_path_get_basename(paths[0]);
		char *instr = n == 1 ? g_strdup_printf("Add “%s” to %s?", base, v->name) :
				       g_strdup_printf("Add %u items to %s?", n, v->name);
		char *into = where ? g_strdup_printf("They go into the folder “%s” of "
						     "the archive.", where) :
				     g_strdup("They go into the top of the archive.");
		char *text = replaced == 0 ? g_strdup(into) :
			     replaced == 1 ?
				     g_strdup_printf("%s An item of the same name there "
						     "is replaced.", into) :
				     g_strdup_printf("%s %u items of the same names "
						     "there are replaced.", into, replaced);
		int r = ar_ui_message(GTK_WINDOW(v->win), AR_BADGE_QUESTION,
				      "Add to archive", instr, text, NULL, "_Add",
				      GTK_RESPONSE_OK, "_Cancel", GTK_RESPONSE_CANCEL,
				      NULL);

		g_free(base);
		g_free(instr);
		g_free(into);
		g_free(text);
		if (r != GTK_RESPONSE_OK)
			return;
	}
	a = g_new0(Adding, 1);
	a->v = v;
	a->paths = g_strdupv(paths);
	a->into = g_strdup(where);
	enc = v->password || !v->top ? NULL : smallest_encrypted(v->top, NULL);
	if (enc) {
		a->check = g_strdup(enc->path);
		check_password(a, FALSE);
	} else {
		add_start(a);
	}
}

/* Files dropped on the list: added where the list is, once the drop is
 * over (the place they came from is not kept waiting by the questions). */
typedef struct {
	Viewer *v;
	char **paths;
} DropIn;

static gboolean add_dropped(gpointer data)
{
	DropIn *d = data;

	if (viewer_alive(d->v)) {
		ar_ui_trace("dropped in %u items", g_strv_length(d->paths));
		add_items(d->v, d->paths, TRUE);
	}
	g_strfreev(d->paths);
	g_free(d);
	return G_SOURCE_REMOVE;
}

static gboolean drop_allowed(Viewer *v, GtkWidget *w, GdkDragContext *ctx)
{
	return update_format(v->type) && v->top && !v->listing && !v->checking &&
	       gtk_drag_get_source_widget(ctx) != v->tree &&
	       (gdk_drag_context_get_actions(ctx) & GDK_ACTION_COPY) &&
	       gtk_drag_dest_find_target(w, ctx, NULL) != GDK_NONE;
}

static void drop_light(Viewer *v, GtkWidget *w, gboolean on)
{
	if (on == v->drop_lit)
		return;
	v->drop_lit = on;
	if (on)
		gtk_drag_highlight(w);
	else
		gtk_drag_unhighlight(w);
}

static gboolean on_drop_motion(GtkWidget *w, GdkDragContext *ctx, int x, int y,
			       guint time, Viewer *v)
{
	gboolean ok = drop_allowed(v, w, ctx);

	drop_light(v, w, ok);
	gdk_drag_status(ctx, ok ? GDK_ACTION_COPY : 0, time);
	return TRUE;
}

static void on_drop_leave(GtkWidget *w, GdkDragContext *ctx, guint time, Viewer *v)
{
	drop_light(v, w, FALSE);
}

static gboolean on_drop(GtkWidget *w, GdkDragContext *ctx, int x, int y, guint time,
			Viewer *v)
{
	drop_light(v, w, FALSE);
	if (!drop_allowed(v, w, ctx))
		return FALSE;
	gtk_drag_get_data(w, ctx, gtk_drag_dest_find_target(w, ctx, NULL), time);
	return TRUE;
}

static void on_drop_data(GtkWidget *w, GdkDragContext *ctx, int x, int y,
			 GtkSelectionData *sd, guint info, guint time, Viewer *v)
{
	char **uris = gtk_selection_data_get_uris(sd);
	GPtrArray *paths = g_ptr_array_new();

	for (int i = 0; uris && uris[i]; i++) {
		char *p = g_filename_from_uri(uris[i], NULL, NULL);

		if (p)
			g_ptr_array_add(paths, p);
	}
	g_ptr_array_add(paths, NULL);
	g_strfreev(uris);
	gtk_drag_finish(ctx, paths->len > 1, FALSE, time);
	if (paths->len > 1) {
		DropIn *d = g_new0(DropIn, 1);

		d->v = v;
		d->paths = (char **)g_ptr_array_free(paths, FALSE);
		g_idle_add(add_dropped, d);
	} else {
		g_ptr_array_free(paths, TRUE);
	}
}

static void on_add(GtkButton *b, Viewer *v)
{
	GtkWidget *fc = gtk_file_chooser_dialog_new("Add files to the archive",
						    GTK_WINDOW(v->win),
						    GTK_FILE_CHOOSER_ACTION_OPEN, "_Cancel",
						    GTK_RESPONSE_CANCEL, "_Add",
						    GTK_RESPONSE_ACCEPT, NULL);
	char *dir = g_path_get_dirname(v->archive);
	GPtrArray *in = NULL;

	gtk_file_chooser_set_select_multiple(GTK_FILE_CHOOSER(fc), TRUE);
	gtk_file_chooser_set_current_folder(GTK_FILE_CHOOSER(fc), dir);
	g_free(dir);
	if (gtk_dialog_run(GTK_DIALOG(fc)) == GTK_RESPONSE_ACCEPT) {
		GSList *files = gtk_file_chooser_get_filenames(GTK_FILE_CHOOSER(fc));

		in = g_ptr_array_new();
		for (GSList *l = files; l; l = l->next)
			g_ptr_array_add(in, l->data);
		g_ptr_array_add(in, NULL);
		g_slist_free(files);
	}
	gtk_widget_destroy(fc);
	if (in) {
		char **paths = (char **)g_ptr_array_free(in, FALSE);

		add_items(v, paths, FALSE);
		g_strfreev(paths);
	}
}

/* ---- building the window ---------------------------------------------------------- */

static GtkWidget *command(const char *icon, const char *label, GCallback cb, Viewer *v)
{
	GtkWidget *b = gtk_button_new();
	GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
	char *sym = g_strconcat(icon, "-symbolic", NULL);
	GtkWidget *l = gtk_label_new_with_mnemonic(label);

	gtk_box_pack_start(GTK_BOX(row), ex_style_icon(sym, NULL, 16), FALSE, FALSE, 0);
	gtk_box_pack_start(GTK_BOX(row), l, FALSE, FALSE, 0);
	gtk_label_set_mnemonic_widget(GTK_LABEL(l), b);
	gtk_container_add(GTK_CONTAINER(b), row);
	gtk_button_set_relief(GTK_BUTTON(b), GTK_RELIEF_NONE);
	ex_style_add(b, "ex-command");
	ex_style_add(b, "text");
	gtk_widget_set_valign(b, GTK_ALIGN_CENTER);
	g_signal_connect(b, "clicked", cb, v);
	g_free(sym);
	return b;
}

static GtkWidget *nav_button(const char *icon, const char *fallback, const char *tip,
			     GCallback cb, Viewer *v)
{
	GtkWidget *b = ex_style_icon_button(ex_style_icon(icon, fallback, 16), tip, NULL);

	ex_style_add(b, "ex-nav-button");
	gtk_widget_set_valign(b, GTK_ALIGN_CENTER);
	g_signal_connect(b, "clicked", cb, v);
	return b;
}

static GtkTreeViewColumn *text_column(Viewer *v, const char *title, int col,
				      gboolean right, int width)
{
	GtkCellRenderer *r = gtk_cell_renderer_text_new();
	GtkTreeViewColumn *c = gtk_tree_view_column_new_with_attributes(title, r, "text", col,
								       NULL);

	if (right)
		g_object_set(r, "xalign", 1.0, NULL);
	g_object_set(r, "ellipsize", PANGO_ELLIPSIZE_END, NULL);
	gtk_tree_view_column_set_resizable(c, TRUE);
	gtk_tree_view_column_set_sizing(c, GTK_TREE_VIEW_COLUMN_FIXED);
	gtk_tree_view_column_set_fixed_width(c, width);
	gtk_tree_view_column_set_sort_column_id(c, col);
	gtk_tree_sortable_set_sort_func(GTK_TREE_SORTABLE(v->store), col, sort_rows,
					GINT_TO_POINTER(col), NULL);
	ex_style_add(GTK_WIDGET(gtk_tree_view_column_get_button(c)), "ar-column");
	if (right)
		gtk_tree_view_column_set_alignment(c, 1.0);
	return c;
}

static GtkWidget *centered_page(GtkWidget *a, GtkWidget *b, GtkWidget *c, GtkWidget *d)
{
	GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
	GtkWidget *items[] = { a, b, c, d };

	gtk_widget_set_halign(box, GTK_ALIGN_CENTER);
	gtk_widget_set_valign(box, GTK_ALIGN_CENTER);
	for (int i = 0; i < 4; i++)
		if (items[i])
			gtk_box_pack_start(GTK_BOX(box), items[i], FALSE, FALSE, 0);
	ex_style_add(box, "ar-viewer-message");
	return box;
}

static void on_destroy(GtkWidget *w, Viewer *v)
{
	v->closed = TRUE;
	g_ptr_array_remove(open_viewers, v);
	if (v->listing) {
		/* Its end (listed) frees the job; the window is gone then. */
		ar_job_cancel(v->listing, FALSE);
	}
	if (v->checking) {
		/* Its end (password_checked) frees what it used. */
		ar_job_cancel(v->checking, FALSE);
		v->checking = NULL;
	}
	drag_forget(v);
	if (v->temp) {
		ar_remove_tree(v->temp);
		g_free(v->temp);
	}
	node_free(v->top);
	info_clear(&v->info);
	g_ptr_array_unref(v->back_stack);
	g_free(v->restore);
	g_free(v->archive);
	g_free(v->name);
	if (v->password) {
		memset(v->password, 0, strlen(v->password));
		g_free(v->password);
	}
	g_object_unref(v->store);
	/* `v' itself stays while a listing may still report to it. */
	if (!v->listing)
		g_free(v);
	else
		v->win = NULL;
	ar_ui_release();
}

void ar_viewer_open(const char *archive, const char *password)
{
	Viewer *v = g_new0(Viewer, 1);
	GtkWidget *outer, *nav, *bar, *sw, *statusbar, *gap;
	GtkTreeViewColumn *c;
	GtkCellRenderer *r;
	GtkTreeSelection *sel;
	char *title;
	static const GtkTargetEntry drag_targets[] = { { XDS_ATOM, 0, 0 } };
	static const GtkTargetEntry drop_targets[] = { { "text/uri-list", 0, 0 } };

	if (!open_viewers)
		open_viewers = g_ptr_array_new();
	g_ptr_array_add(open_viewers, v);
	ar_ui_hold();
	v->archive = g_strdup(archive);
	v->name = g_path_get_basename(archive);
	v->type = ex_archive_type_from_name(v->name);
	v->password = g_strdup(password);
	v->back_stack = g_ptr_array_new_with_free_func(g_free);
	v->store = gtk_list_store_new(N_COLS, G_TYPE_ICON, G_TYPE_STRING, G_TYPE_STRING,
				      G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING,
				      G_TYPE_STRING, G_TYPE_POINTER);

	v->win = gtk_window_new(GTK_WINDOW_TOPLEVEL);
	title = g_strdup_printf("%s - LikeOS Archiver", v->name);
	gtk_window_set_title(GTK_WINDOW(v->win), title);
	g_free(title);
	gtk_window_set_icon_name(GTK_WINDOW(v->win), AR_APP_ICON);
	gtk_window_set_default_size(GTK_WINDOW(v->win), 860, 560);
	ex_style_add(v->win, EX_CLASS_WINDOW);
	ex_style_add(v->win, "ar-viewer");
	outer = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	gtk_container_add(GTK_CONTAINER(v->win), outer);

	/* The address row: Back, Up, the breadcrumb. */
	nav = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
	ex_style_add(nav, EX_CLASS_NAVBAR);
	v->back = nav_button("likeos-back-symbolic", "go-previous-symbolic", "Back (Alt+Left)",
			     G_CALLBACK(on_back), v);
	v->up = nav_button("likeos-up-symbolic", "go-up-symbolic", "Up (Alt+Up)",
			   G_CALLBACK(on_up), v);
	v->crumbs = lx_breadcrumb_new();
	gtk_widget_set_valign(v->crumbs, GTK_ALIGN_CENTER);
	gtk_box_pack_start(GTK_BOX(nav), v->back, FALSE, FALSE, 0);
	gtk_box_pack_start(GTK_BOX(nav), v->up, FALSE, FALSE, 0);
	gtk_box_pack_start(GTK_BOX(nav), v->crumbs, TRUE, TRUE, 0);
	gtk_box_pack_start(GTK_BOX(outer), nav, FALSE, FALSE, 0);

	/* The command bar. */
	bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
	ex_style_add(bar, EX_CLASS_COMMANDBAR);
	v->b_unpack = command("likeos-extract", "_Unpack all…", G_CALLBACK(on_unpack), v);
	v->b_unpack_sel = command("likeos-move-to", "Unpack _selected…",
				  G_CALLBACK(on_unpack_selected), v);
	v->b_test = command("likeos-check", "_Test archive", G_CALLBACK(on_test), v);
	v->b_add = command("likeos-add", "_Add files…", G_CALLBACK(on_add), v);
	v->b_props = command("likeos-properties", "_Properties", G_CALLBACK(on_properties), v);
	gtk_widget_set_tooltip_text(v->b_add, "Add files to the folder shown "
				    "(or drop them on the list)");
	gtk_box_pack_start(GTK_BOX(bar), v->b_unpack, FALSE, FALSE, 0);
	gtk_box_pack_start(GTK_BOX(bar), v->b_unpack_sel, FALSE, FALSE, 0);
	gap = gtk_separator_new(GTK_ORIENTATION_VERTICAL);
	gtk_box_pack_start(GTK_BOX(bar), gap, FALSE, FALSE, 0);
	gtk_box_pack_start(GTK_BOX(bar), v->b_test, FALSE, FALSE, 0);
	gtk_box_pack_start(GTK_BOX(bar), v->b_add, FALSE, FALSE, 0);
	gtk_box_pack_start(GTK_BOX(bar), v->b_props, FALSE, FALSE, 0);
	gtk_box_pack_start(GTK_BOX(outer), bar, FALSE, FALSE, 0);

	/* The pages: reading, the list, empty, an error. */
	v->stack = gtk_stack_new();
	gtk_stack_set_transition_type(GTK_STACK(v->stack), GTK_STACK_TRANSITION_TYPE_NONE);
	{
		GtkWidget *l = gtk_label_new("Reading archive…");

		v->spinner = gtk_spinner_new();
		gtk_widget_set_size_request(v->spinner, 28, 28);
		ex_style_add(l, EX_CLASS_DIM);
		gtk_stack_add_named(GTK_STACK(v->stack),
				    centered_page(v->spinner, l, NULL, NULL), "loading");
	}
	v->tree = gtk_tree_view_new_with_model(GTK_TREE_MODEL(v->store));
	ex_style_add(v->tree, "ex-items");
	gtk_tree_view_set_enable_search(GTK_TREE_VIEW(v->tree), TRUE);
	gtk_tree_view_set_search_column(GTK_TREE_VIEW(v->tree), COL_NAME);
	gtk_tree_view_set_rubber_banding(GTK_TREE_VIEW(v->tree), TRUE);
	sel = gtk_tree_view_get_selection(GTK_TREE_VIEW(v->tree));
	gtk_tree_selection_set_mode(sel, GTK_SELECTION_MULTIPLE);

	c = gtk_tree_view_column_new();
	gtk_tree_view_column_set_title(c, "Name");
	r = gtk_cell_renderer_pixbuf_new();
	g_object_set(r, "stock-size", GTK_ICON_SIZE_MENU, NULL);
	gtk_tree_view_column_pack_start(c, r, FALSE);
	gtk_tree_view_column_add_attribute(c, r, "gicon", COL_ICON);
	r = gtk_cell_renderer_text_new();
	g_object_set(r, "ellipsize", PANGO_ELLIPSIZE_MIDDLE, "xpad", 6, NULL);
	gtk_tree_view_column_pack_start(c, r, TRUE);
	gtk_tree_view_column_add_attribute(c, r, "text", COL_NAME);
	r = gtk_cell_renderer_pixbuf_new();
	g_object_set(r, "stock-size", GTK_ICON_SIZE_MENU, "xpad", 4, NULL);
	gtk_tree_view_column_pack_end(c, r, FALSE);
	gtk_tree_view_column_add_attribute(c, r, "icon-name", COL_LOCK);
	gtk_tree_view_column_set_resizable(c, TRUE);
	gtk_tree_view_column_set_expand(c, TRUE);
	gtk_tree_view_column_set_sizing(c, GTK_TREE_VIEW_COLUMN_FIXED);
	gtk_tree_view_column_set_fixed_width(c, 300);
	gtk_tree_view_column_set_sort_column_id(c, COL_NAME);
	gtk_tree_sortable_set_sort_func(GTK_TREE_SORTABLE(v->store), COL_NAME, sort_rows,
					GINT_TO_POINTER(COL_NAME), NULL);
	gtk_tree_view_append_column(GTK_TREE_VIEW(v->tree), c);
	gtk_tree_view_append_column(GTK_TREE_VIEW(v->tree),
				    text_column(v, "Size", COL_SIZE, TRUE, 90));
	v->packed_col = text_column(v, "Packed size", COL_PACKED, TRUE, 96);
	gtk_tree_view_append_column(GTK_TREE_VIEW(v->tree), v->packed_col);
	gtk_tree_view_append_column(GTK_TREE_VIEW(v->tree),
				    text_column(v, "Type", COL_TYPE, FALSE, 150));
	gtk_tree_view_append_column(GTK_TREE_VIEW(v->tree),
				    text_column(v, "Modified", COL_MODIFIED, FALSE, 140));
	gtk_tree_sortable_set_sort_column_id(GTK_TREE_SORTABLE(v->store), COL_NAME,
					     GTK_SORT_ASCENDING);
	gtk_tree_view_enable_model_drag_source(GTK_TREE_VIEW(v->tree), GDK_BUTTON1_MASK,
					       drag_targets, 1, GDK_ACTION_COPY);
	sw = gtk_scrolled_window_new(NULL, NULL);
	gtk_container_add(GTK_CONTAINER(sw), v->tree);
	gtk_stack_add_named(GTK_STACK(v->stack), sw, "list");
	{
		GtkWidget *l = gtk_label_new("This folder is empty.");

		ex_style_add(l, EX_CLASS_DIM);
		gtk_stack_add_named(GTK_STACK(v->stack), centered_page(l, NULL, NULL, NULL),
				    "empty");
	}
	{
		GtkWidget *img = ex_style_icon("likeos-warning", "dialog-warning", 48);

		v->error_title = gtk_label_new("");
		ex_style_add(v->error_title, "ar-error-title");
		v->error_text = gtk_label_new("");
		gtk_label_set_line_wrap(GTK_LABEL(v->error_text), TRUE);
		gtk_label_set_max_width_chars(GTK_LABEL(v->error_text), 60);
		gtk_label_set_justify(GTK_LABEL(v->error_text), GTK_JUSTIFY_CENTER);
		ex_style_add(v->error_text, EX_CLASS_DIM);
		v->retry = gtk_button_new_with_mnemonic("_Try again");
		gtk_widget_set_halign(v->retry, GTK_ALIGN_CENTER);
		g_signal_connect(v->retry, "clicked", G_CALLBACK(on_retry), v);
		gtk_stack_add_named(GTK_STACK(v->stack),
				    centered_page(img, v->error_title, v->error_text, v->retry),
				    "error");
	}
	gtk_box_pack_start(GTK_BOX(outer), v->stack, TRUE, TRUE, 0);

	statusbar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 16);
	ex_style_add(statusbar, EX_CLASS_STATUSBAR);
	v->status = gtk_label_new("");
	v->status_sel = gtk_label_new("");
	gtk_box_pack_start(GTK_BOX(statusbar), v->status, FALSE, FALSE, 0);
	gtk_box_pack_start(GTK_BOX(statusbar), v->status_sel, FALSE, FALSE, 0);
	{
		GtkWidget *fmt = gtk_label_new(ex_archive_type_label(
			ex_archive_type_from_name(v->name)));

		gtk_box_pack_end(GTK_BOX(statusbar), fmt, FALSE, FALSE, 0);
	}
	gtk_box_pack_start(GTK_BOX(outer), statusbar, FALSE, FALSE, 0);

	g_signal_connect(v->tree, "row-activated", G_CALLBACK(on_row_activated), v);
	g_signal_connect(sel, "changed", G_CALLBACK(on_selection), v);
	g_signal_connect_after(v->tree, "drag-begin", G_CALLBACK(on_drag_begin), v);
	g_signal_connect(v->tree, "drag-data-get", G_CALLBACK(on_drag_data_get), v);
	g_signal_connect(v->tree, "drag-end", G_CALLBACK(on_drag_end), v);
	/* Files dropped anywhere on the list (or the empty folder's page). */
	gtk_drag_dest_set(v->stack, 0, drop_targets, G_N_ELEMENTS(drop_targets),
			  GDK_ACTION_COPY);
	g_signal_connect(v->stack, "drag-motion", G_CALLBACK(on_drop_motion), v);
	g_signal_connect(v->stack, "drag-leave", G_CALLBACK(on_drop_leave), v);
	g_signal_connect(v->stack, "drag-drop", G_CALLBACK(on_drop), v);
	g_signal_connect(v->stack, "drag-data-received", G_CALLBACK(on_drop_data), v);
	g_signal_connect(v->crumbs, "crumb-activated", G_CALLBACK(on_crumb), v);
	g_signal_connect(v->crumbs, "text-activated", G_CALLBACK(on_crumb_text), v);
	g_signal_connect(v->crumbs, "children-wanted", G_CALLBACK(on_crumb_children), v);
	g_signal_connect(v->win, "key-press-event", G_CALLBACK(on_key), v);
	g_signal_connect(v->win, "destroy", G_CALLBACK(on_destroy), v);

	gtk_widget_show_all(outer);
	gtk_widget_set_visible(v->b_add, update_format(v->type) != NULL);
	gtk_widget_set_sensitive(v->back, FALSE);
	gtk_widget_set_sensitive(v->up, FALSE);
	gtk_widget_set_sensitive(v->crumbs, FALSE);
	{
		const char *labels[] = { v->name };
		const char *icons[] = { "likeos-compress-symbolic" };

		lx_breadcrumb_set_crumbs(LX_BREADCRUMB(v->crumbs), labels, icons, NULL, 1);
	}
	gtk_window_present(GTK_WINDOW(v->win));
	load(v);
}

// LikeOS Explorer: the navigation pane.
//
// Copyright (C) 2026 The LikeOS Project

#include "ui/ex-sidebar.h"
#include "ui/ex-file-view.h"
#include "ui/ex-style.h"
#include "backend/ex-bookmarks.h"
#include "backend/ex-monitor.h"
#include "backend/ex-subfolders.h"
#include "backend/ex-trash.h"
#include "backend/ex-util.h"
#include "backend/ex-volumes.h"
#include "services/ex-settings.h"

#include <string.h>

enum { C_ICON, C_LABEL, C_ID, C_KIND, C_TIP, C_PINNED, C_DIR, C_STATE,
       C_NODE, N_C };
/* A place; a group's heading; the stand-in child that gives a folder not
 * read yet its expander (never shown: the row opens only once read). */
enum { K_ITEM, K_HEADER, K_DUMMY };
/* What is below a row: nothing; a folder's folders, not read yet (the
 * stand-in); a folder's folders, read or being read (its Node); rows given
 * by the pane itself (Computer's drives). */
enum { ST_LEAF, ST_LAZY, ST_NODE, ST_FIXED };

/* How long after a change in an open folder its folders are read again,
 * and how long a drag rests on a closed row before it opens. */
#define EX_TREE_REFRESH_MS 300
#define EX_DRAG_EXPAND_MS 700

typedef struct _Node Node;

struct _ExSidebar {
	GtkScrolledWindow parent;
	GtkTreeStore *store;
	GtkWidget *tree;
	char *current;
	ExMonitor *trash_mon;
	/* The rows are being changed by the pane itself: a selection or
	 * cursor that moves meanwhile opens nothing. */
	int quiet;
	gboolean collapsing;
	GtkTreePath *cursor; /* where the keyboard cursor was last */
	GList *nodes; /* every Node */
	GtkTreePath *drag_row; /* the closed row a drag rests on */
	guint drag_expand_id;
	/* The folder shown, watched: a folder made in it gives its row an
	 * expander. */
	ExMonitor *cur_mon;
};

/* A folder row whose folders are read (or being read): its own reading,
 * and its watch while they are shown. */
struct _Node {
	ExSidebar *s;
	GtkTreeRowReference *ref;
	GFile *dir;
	GCancellable *cancel; /* the reading under way */
	ExMonitor *mon;
	guint refresh_id;
	gboolean loaded; /* read at least once */
	gboolean again; /* a change came while reading: read once more */
	gboolean expand; /* open the row once read */
	gboolean expanding; /* opened by the pane itself */
};

/* One row as the pane wants it. */
typedef struct {
	char *icon, *label, *id, *tip;
	int kind;
	gboolean pinned;
	GFile *dir; /* a folder that opens below its row */
	gboolean subfolders; /* ... and has folders to show (or may have) */
	GPtrArray *fixed; /* rows below it given here, or NULL */
} Spec;

G_DEFINE_TYPE(ExSidebar, ex_sidebar, GTK_TYPE_SCROLLED_WINDOW)

enum { SIG_OPEN, SIG_DROP, SIG_POPUP, N_SIGS };
static guint sigs[N_SIGS];

static const GtkTargetEntry drop_targets[] = {
	{ (char *)"text/uri-list", 0, 0 },
	{ (char *)EX_XDS_TARGET, 0, 1 },
};

static void resync(ExSidebar *s);

/* ---- rows as wanted ------------------------------------------------------------------------ */

static void spec_free(Spec *sp)
{
	g_free(sp->icon);
	g_free(sp->label);
	g_free(sp->id);
	g_free(sp->tip);
	g_clear_object(&sp->dir);
	if (sp->fixed)
		g_ptr_array_unref(sp->fixed);
	g_free(sp);
}

static GPtrArray *spec_list(void)
{
	return g_ptr_array_new_with_free_func((GDestroyNotify)spec_free);
}

static Spec *spec_add(GPtrArray *list, int kind, const char *icon,
		      const char *label, const char *id, const char *tip)
{
	Spec *sp = g_new0(Spec, 1);

	sp->kind = kind;
	sp->icon = g_strdup(icon);
	sp->label = g_strdup(label);
	sp->id = g_strdup(id);
	sp->tip = g_strdup(tip);
	g_ptr_array_add(list, sp);
	return sp;
}

/* A folder's row: its own name, picture and id unless `label' is given. */
static Spec *spec_add_folder(GPtrArray *list, GFile *f, const char *label)
{
	ExLocation *l = ex_location_new_folder(f);
	char *name = label ? g_strdup(label) : ex_location_display_name(l);
	char *tip = g_file_get_parse_name(f);
	Spec *sp = spec_add(list, K_ITEM, ex_location_icon_name(l), name,
			    ex_location_id(l), tip);

	g_free(tip);
	g_free(name);
	ex_location_unref(l);
	return sp;
}

/* What makes two rows the same row: a place by its id, a heading by its
 * name. */
static char *row_key(int kind, const char *id, const char *label)
{
	return g_strdup_printf("%d:%s", kind,
			       kind == K_HEADER ? (label ? label : "") :
						  (id ? id : ""));
}

/* ---- the folders below a row --------------------------------------------------------------- */

static int row_int(ExSidebar *s, GtkTreeIter *it, int col)
{
	int v = 0;

	gtk_tree_model_get(GTK_TREE_MODEL(s->store), it, col, &v, -1);
	return v;
}

static Node *row_node(ExSidebar *s, GtkTreeIter *it)
{
	Node *n = NULL;

	gtk_tree_model_get(GTK_TREE_MODEL(s->store), it, C_NODE, &n, -1);
	return n;
}

static void node_free(Node *n)
{
	ExSidebar *s = n->s;

	s->nodes = g_list_remove(s->nodes, n);
	if (n->refresh_id)
		g_source_remove(n->refresh_id);
	if (n->cancel) {
		g_cancellable_cancel(n->cancel);
		g_object_unref(n->cancel);
	}
	if (n->mon) {
		g_signal_handlers_disconnect_by_data(n->mon, n);
		g_object_unref(n->mon);
	}
	gtk_tree_row_reference_free(n->ref);
	g_object_unref(n->dir);
	g_free(n);
}

/* Forget the readings of a row and of every row below it. */
static void drop_nodes(ExSidebar *s, GtkTreeIter *it)
{
	GtkTreeModel *m = GTK_TREE_MODEL(s->store);
	GtkTreeIter c;
	Node *n;

	if (gtk_tree_model_iter_children(m, &c, it)) {
		do
			drop_nodes(s, &c);
		while (gtk_tree_model_iter_next(m, &c));
	}
	n = row_node(s, it);
	if (n) {
		gtk_tree_store_set(s->store, it, C_NODE, NULL, -1);
		node_free(n);
	}
}

static void remove_row(ExSidebar *s, GtkTreeIter *it)
{
	drop_nodes(s, it);
	gtk_tree_store_remove(s->store, it);
}

static void remove_children(ExSidebar *s, GtkTreeIter *parent)
{
	GtkTreeIter c;

	while (gtk_tree_model_iter_children(GTK_TREE_MODEL(s->store), &c, parent))
		remove_row(s, &c);
}

/* A folder not read yet: one stand-in child, so it has an expander. */
static void set_lazy(ExSidebar *s, GtkTreeIter *it)
{
	GtkTreeModel *m = GTK_TREE_MODEL(s->store);
	GtkTreeIter c;

	if (gtk_tree_model_iter_children(m, &c, it)) {
		gboolean only_dummy = row_int(s, &c, C_KIND) == K_DUMMY &&
				      !gtk_tree_model_iter_next(m, &c);

		if (!only_dummy)
			remove_children(s, it);
	}
	if (!gtk_tree_model_iter_has_child(m, it))
		gtk_tree_store_insert_with_values(s->store, &c, it, -1, C_KIND,
						  K_DUMMY, -1);
	if (row_int(s, it, C_STATE) != ST_LAZY)
		gtk_tree_store_set(s->store, it, C_STATE, ST_LAZY, -1);
}

static gboolean same_row(GtkTreeIter *a, GtkTreeIter *b)
{
	return a->user_data == b->user_data;
}

static void merge(ExSidebar *s, GtkTreeIter *parent, GPtrArray *specs);

static void set_state(ExSidebar *s, GtkTreeIter *it, int st)
{
	if (row_int(s, it, C_STATE) != st)
		gtk_tree_store_set(s->store, it, C_STATE, st, -1);
}

static void update_row(ExSidebar *s, GtkTreeIter *it, Spec *sp)
{
	GtkTreeModel *m = GTK_TREE_MODEL(s->store);
	char *icon = NULL, *label = NULL, *tip = NULL, *id = NULL;
	gboolean pinned = FALSE;
	int kind = K_DUMMY;
	GFile *dir = NULL;

	/* Unchanged rows are left alone: a row set again is measured
	 * again. */
	gtk_tree_model_get(m, it, C_ICON, &icon, C_LABEL, &label, C_TIP, &tip,
			   C_PINNED, &pinned, C_ID, &id, C_KIND, &kind, C_DIR,
			   &dir, -1);
	if (g_strcmp0(icon, sp->icon) || g_strcmp0(label, sp->label) ||
	    g_strcmp0(tip, sp->tip) || !pinned != !sp->pinned ||
	    g_strcmp0(id, sp->id) || kind != sp->kind || !dir != !sp->dir ||
	    (dir && !g_file_equal(dir, sp->dir)))
		gtk_tree_store_set(s->store, it, C_ICON, sp->icon, C_LABEL,
				   sp->label, C_TIP, sp->tip, C_PINNED,
				   sp->pinned, C_ID, sp->id, C_KIND, sp->kind,
				   C_DIR, sp->dir, -1);
	g_free(icon);
	g_free(label);
	g_free(tip);
	g_free(id);
	g_clear_object(&dir);

	if (sp->fixed) {
		if (row_node(s, it)) {
			remove_children(s, it);
			drop_nodes(s, it);
		}
		set_state(s, it, ST_FIXED);
		merge(s, it, sp->fixed);
		return;
	}
	if (row_node(s, it))
		return; /* read: its own reading keeps its rows */
	if (sp->dir && sp->subfolders) {
		set_lazy(s, it);
	} else {
		remove_children(s, it);
		set_state(s, it, ST_LEAF);
	}
}

/* Make the rows below `parent' (the top level for NULL) the ones of
 * `specs', in that order.  Rows that stay are kept, with what is open
 * below them; the others go, new ones come. */
static void merge(ExSidebar *s, GtkTreeIter *parent, GPtrArray *specs)
{
	GtkTreeModel *m = GTK_TREE_MODEL(s->store);
	GHashTable *have = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
						 NULL);
	GArray *rows = g_array_new(FALSE, FALSE, sizeof(GtkTreeIter));
	GtkTreeIter *match = g_new0(GtkTreeIter, specs->len ? specs->len : 1);
	gboolean *found = g_new0(gboolean, specs->len ? specs->len : 1);
	GtkTreeIter it, at;
	gboolean at_ok;

	s->quiet++;
	if (gtk_tree_model_iter_children(m, &it, parent)) {
		do
			g_array_append_val(rows, it);
		while (gtk_tree_model_iter_next(m, &it));
	}
	/* The rows there now, by what they are; the same place twice at one
	 * level is matched in order. */
	for (guint j = rows->len; j-- > 0;) {
		GtkTreeIter *r = &g_array_index(rows, GtkTreeIter, j);
		char *id = NULL, *label = NULL, *key;
		int kind = K_DUMMY;
		GSList *l;

		gtk_tree_model_get(m, r, C_KIND, &kind, C_ID, &id, C_LABEL,
				   &label, -1);
		if (kind != K_DUMMY) {
			key = row_key(kind, id, label);
			l = g_hash_table_lookup(have, key);
			l = g_slist_prepend(l, GUINT_TO_POINTER(j + 1));
			/* An old key stays; this copy is freed. */
			g_hash_table_insert(have, key, l);
		}
		g_free(id);
		g_free(label);
	}
	for (guint i = 0; i < specs->len; i++) {
		Spec *sp = g_ptr_array_index(specs, i);
		char *key = row_key(sp->kind, sp->id, sp->label);
		GSList *l = g_hash_table_lookup(have, key);

		if (l) {
			guint j = GPOINTER_TO_UINT(l->data) - 1;

			match[i] = g_array_index(rows, GtkTreeIter, j);
			found[i] = TRUE;
			/* The key is there: `key' itself is freed. */
			g_hash_table_insert(have, key, g_slist_delete_link(l, l));
		} else {
			g_free(key);
		}
	}
	/* What is no longer wanted goes: the rows left over, and the
	 * stand-in of a folder now read. */
	{
		GHashTableIter hi;
		gpointer k, v;

		g_hash_table_iter_init(&hi, have);
		while (g_hash_table_iter_next(&hi, &k, &v)) {
			for (GSList *l = v; l; l = l->next) {
				guint j = GPOINTER_TO_UINT(l->data) - 1;

				remove_row(s, &g_array_index(rows, GtkTreeIter, j));
			}
			g_slist_free(v);
			g_hash_table_iter_steal(&hi);
			g_free(k);
		}
	}
	if (gtk_tree_model_iter_children(m, &it, parent)) {
		gboolean more;

		do {
			GtkTreeIter dead = it;

			more = gtk_tree_model_iter_next(m, &it);
			if (row_int(s, &dead, C_KIND) == K_DUMMY)
				gtk_tree_store_remove(s->store, &dead);
		} while (more);
	}
	at_ok = gtk_tree_model_iter_children(m, &at, parent);
	for (guint i = 0; i < specs->len; i++) {
		Spec *sp = g_ptr_array_index(specs, i);
		GtkTreeIter row;

		if (found[i]) {
			row = match[i];
			if (at_ok && same_row(&row, &at))
				at_ok = gtk_tree_model_iter_next(m, &at);
			else
				gtk_tree_store_move_before(s->store, &row,
							   at_ok ? &at : NULL);
		} else {
			gtk_tree_store_insert_before(s->store, &row, parent,
						     at_ok ? &at : NULL);
		}
		update_row(s, &row, sp);
	}
	g_hash_table_destroy(have);
	g_array_free(rows, TRUE);
	g_free(match);
	g_free(found);
	s->quiet--;
}

static void node_read(Node *n);

static gboolean refresh_due(gpointer data)
{
	Node *n = data;

	n->refresh_id = 0;
	if (n->cancel)
		n->again = TRUE;
	else
		node_read(n);
	return G_SOURCE_REMOVE;
}

static void refresh_soon(Node *n)
{
	if (!n->refresh_id)
		n->refresh_id = g_timeout_add(EX_TREE_REFRESH_MS, refresh_due, n);
}

static void mon_item(ExMonitor *m, GFile *f, Node *n)
{
	refresh_soon(n);
}

static void mon_renamed(ExMonitor *m, GFile *from, GFile *to, Node *n)
{
	refresh_soon(n);
}

static void mon_rescan(ExMonitor *m, Node *n)
{
	refresh_soon(n);
}

typedef struct {
	GCancellable *cancel;
	Node *node;
} Reading;

static void node_read_done(GObject *src, GAsyncResult *res, gpointer data)
{
	Reading *rd = data;
	GPtrArray *subs = ex_subfolders_finish(res, NULL);
	Node *n = rd->node;
	ExSidebar *s;
	GtkTreePath *p;
	GtkTreeIter it;
	GPtrArray *specs;

	/* A node that went away cancelled its reading first. */
	if (g_cancellable_is_cancelled(rd->cancel)) {
		if (subs)
			g_ptr_array_unref(subs);
		g_object_unref(rd->cancel);
		g_free(rd);
		return;
	}
	g_object_unref(rd->cancel);
	g_free(rd);
	s = n->s;
	g_clear_object(&n->cancel);
	p = gtk_tree_row_reference_get_path(n->ref);
	if (!p || !gtk_tree_model_get_iter(GTK_TREE_MODEL(s->store), &it, p)) {
		/* Cannot be: a row going away drops its node. */
		g_warn_if_reached();
		if (subs)
			g_ptr_array_unref(subs);
		gtk_tree_path_free(p);
		return;
	}

	/* A folder that cannot be read shows nothing below it. */
	specs = spec_list();
	for (guint i = 0; subs && i < subs->len; i++) {
		ExSubfolder *f = g_ptr_array_index(subs, i);
		Spec *sp = spec_add_folder(specs, f->file, f->name);

		sp->dir = g_object_ref(f->file);
		sp->subfolders = f->has_subfolders;
	}
	merge(s, &it, specs);
	g_ptr_array_unref(specs);
	if (subs)
		g_ptr_array_unref(subs);
	n->loaded = TRUE;

	if (!n->mon) {
		n->mon = ex_monitor_new(n->dir);
		g_signal_connect(n->mon, "created", G_CALLBACK(mon_item), n);
		g_signal_connect(n->mon, "deleted", G_CALLBACK(mon_item), n);
		g_signal_connect(n->mon, "renamed", G_CALLBACK(mon_renamed), n);
		g_signal_connect(n->mon, "rescan", G_CALLBACK(mon_rescan), n);
	}
	if (n->expand &&
	    gtk_tree_model_iter_has_child(GTK_TREE_MODEL(s->store), &it)) {
		n->expanding = TRUE;
		gtk_tree_view_expand_row(GTK_TREE_VIEW(s->tree), p, FALSE);
		n->expanding = FALSE;
	}
	n->expand = FALSE;
	gtk_tree_path_free(p);
	if (n->again) {
		n->again = FALSE;
		refresh_soon(n);
	}
	resync(s);
}

static void node_read(Node *n)
{
	Reading *rd = g_new0(Reading, 1);

	if (n->cancel) {
		g_cancellable_cancel(n->cancel);
		g_object_unref(n->cancel);
	}
	n->again = FALSE;
	n->cancel = g_cancellable_new();
	rd->cancel = g_object_ref(n->cancel);
	rd->node = n;
	ex_subfolders_async(n->dir, ex_settings_get_bool(ex_settings_get(),
							 "show-hidden"),
			    n->cancel, node_read_done, rd);
}

static Node *node_new(ExSidebar *s, GtkTreeIter *it, GFile *dir)
{
	Node *n = g_new0(Node, 1);
	GtkTreePath *p = gtk_tree_model_get_path(GTK_TREE_MODEL(s->store), it);

	n->s = s;
	n->ref = gtk_tree_row_reference_new(GTK_TREE_MODEL(s->store), p);
	n->dir = g_object_ref(dir);
	gtk_tree_path_free(p);
	gtk_tree_store_set(s->store, it, C_NODE, n, C_STATE, ST_NODE, -1);
	s->nodes = g_list_prepend(s->nodes, n);
	return n;
}

/* A row about to open: a folder not read yet is read first and opens when
 * its folders are there. */
static gboolean test_expand(GtkTreeView *tv, GtkTreeIter *it, GtkTreePath *p,
			    ExSidebar *s)
{
	Node *n;
	GFile *dir = NULL;

	switch (row_int(s, it, C_STATE)) {
	case ST_LAZY:
		gtk_tree_model_get(GTK_TREE_MODEL(s->store), it, C_DIR, &dir, -1);
		if (!dir)
			return TRUE;
		n = node_new(s, it, dir);
		g_object_unref(dir);
		n->expand = TRUE;
		node_read(n);
		return TRUE;
	case ST_NODE:
		n = row_node(s, it);
		if (!n)
			return FALSE;
		if (!n->loaded) {
			n->expand = TRUE;
			return TRUE;
		}
		/* Opened again: what changed meanwhile shows. */
		if (!n->expanding)
			refresh_soon(n);
		return FALSE;
	default:
		return FALSE;
	}
}

/* The cursor moves to a collapsed row from inside it; that opens
 * nothing. */
static gboolean test_collapse(GtkTreeView *tv, GtkTreeIter *it, GtkTreePath *p,
			      ExSidebar *s)
{
	s->collapsing = TRUE;
	return FALSE;
}

/* A folder closed is forgotten, its watch with it: only what is open is
 * kept up to date, and opening it again reads it afresh. */
static void row_collapsed(GtkTreeView *tv, GtkTreeIter *it, GtkTreePath *p,
			  ExSidebar *s)
{
	Node *n = row_node(s, it);

	s->collapsing = FALSE;
	if (n) {
		gboolean had = gtk_tree_model_iter_has_child(
			GTK_TREE_MODEL(s->store), it);

		s->quiet++;
		remove_children(s, it);
		drop_nodes(s, it);
		if (had)
			set_lazy(s, it);
		else
			gtk_tree_store_set(s->store, it, C_STATE, ST_LEAF, -1);
		s->quiet--;
	}
	resync(s);
}

/* ---- the places ---------------------------------------------------------------------------- */

static void rebuild(ExSidebar *s)
{
	static const GUserDirectory personal[] = {
		G_USER_DIRECTORY_DESKTOP,   G_USER_DIRECTORY_DOCUMENTS,
		G_USER_DIRECTORY_DOWNLOAD,  G_USER_DIRECTORY_PICTURES,
		G_USER_DIRECTORY_MUSIC,	    G_USER_DIRECTORY_VIDEOS,
	};
	ExVolumes *vols = ex_volumes_get_default();
	GPtrArray *top = spec_list();
	Spec *sp;

	spec_add(top, K_HEADER, NULL, "Favorites", NULL, NULL);
	spec_add(top, K_ITEM, "likeos-home-color", "Home", "likeos:home",
		 "Pinned folders, favorites and recent files");
	spec_add(top, K_ITEM, "likeos-gallery-color", "Gallery", "likeos:gallery",
		 "The pictures and videos of your collection");

	/* The personal folders that exist, then the folders pinned (the
	 * shared GTK bookmarks), all marked with a pin. */
	GPtrArray *shown = g_ptr_array_new_with_free_func(g_object_unref);
	for (gsize i = 0; i < G_N_ELEMENTS(personal); i++) {
		const char *p = ex_user_dir(personal[i]);

		if (!p || !g_file_test(p, G_FILE_TEST_IS_DIR))
			continue;
		GFile *f = g_file_new_for_path(p);
		spec_add_folder(top, f, NULL)->pinned = TRUE;
		g_ptr_array_add(shown, f);
	}

	GPtrArray *bm = ex_bookmarks_list(ex_bookmarks_get_default());
	for (guint i = 0; i < bm->len; i++) {
		ExBookmark *b = g_ptr_array_index(bm, i);
		gboolean dup = FALSE;

		for (guint j = 0; j < shown->len && !dup; j++)
			dup = g_file_equal(b->file, g_ptr_array_index(shown, j));
		if (!dup)
			spec_add_folder(top, b->file, b->label)->pinned = TRUE;
	}
	g_ptr_array_unref(shown);
	spec_add(top, K_ITEM, !ex_trash_is_empty() ? "user-trash-full" : "user-trash",
		 "Trash", "likeos:trash", "Deleted items");

	/* The drives below Computer, each opening onto its folders. */
	spec_add(top, K_HEADER, NULL, "Devices", NULL, NULL);
	sp = spec_add(top, K_ITEM, "likeos-computer-color", "Computer",
		      "likeos:computer", "Drives and personal folders");
	sp->fixed = spec_list();
	GPtrArray *vl = ex_volumes_list(vols);
	for (guint i = 0; vl && i < vl->len; i++) {
		ExVolume *v = g_ptr_array_index(vl, i);
		ExLocation *l = ex_volume_location(v);
		/* A USB drive not opened yet is told by its device. */
		char *tip = v->root ? g_file_get_parse_name(v->root) :
				      g_strdup_printf("%s (%s)", v->name,
						      v->device);

		if (!v->network && l) {
			Spec *d = spec_add(sp->fixed, K_ITEM, v->icon_name,
					   v->name, ex_location_id(l), tip);

			if (ex_location_kind(l) == EX_LOC_FOLDER) {
				d->dir = g_object_ref(ex_location_file(l));
				d->subfolders = TRUE;
			}
		}
		g_free(tip);
		if (l)
			ex_location_unref(l);
	}
	if (ex_volumes_have_network(vols)) {
		spec_add(top, K_HEADER, NULL, "Network", NULL, NULL);
		spec_add(top, K_ITEM, "likeos-network-color", "Network",
			 "network:///", "Computers and shares on the network");
		for (guint i = 0; vl && i < vl->len; i++) {
			ExVolume *v = g_ptr_array_index(vl, i);

			if (v->network && v->root) {
				Spec *d = spec_add_folder(top, v->root, v->name);

				d->dir = g_object_ref(v->root);
				d->subfolders = TRUE;
			}
		}
	}

	merge(s, NULL, top);
	g_ptr_array_unref(top);
	resync(s);
}

/* ---- drawing ------------------------------------------------------------------------------- */

/* A group's heading: its name in small capitals of the secondary text
 * colour, low in a row of its own -- a little taller above the later
 * groups, which sets them apart.  The cell paints the whole row in the
 * pane's colour first, so neither the pointer's wash nor a drag's marks
 * show on a heading. */
#define EX_HEAD_FIRST 28
#define EX_HEAD_LATER 40

typedef struct {
	GtkCellRenderer parent;
	char *text;
} ExHeadCell;
typedef GtkCellRendererClass ExHeadCellClass;

static GType ex_head_cell_get_type(void);
G_DEFINE_TYPE(ExHeadCell, ex_head_cell, GTK_TYPE_CELL_RENDERER)

static void head_render(GtkCellRenderer *r, cairo_t *cr, GtkWidget *w,
			const GdkRectangle *bg, const GdkRectangle *cell,
			GtkCellRendererState flags)
{
	ExHeadCell *h = (ExHeadCell *)r;
	GtkStyleContext *sc = gtk_widget_get_style_context(w);
	GdkRGBA *base = NULL, ink;
	PangoLayout *pl;
	PangoAttrList *attrs;
	PangoFontDescription *fd;
	int lw, lh;

	gtk_style_context_save(sc);
	gtk_style_context_set_state(sc, GTK_STATE_FLAG_NORMAL);
	gtk_style_context_get(sc, GTK_STATE_FLAG_NORMAL, "background-color",
			      &base, NULL);
	if (ex_style_cde())
		/* CDE: the pane's own text colour -- the secondary one belongs
		 * to the window colour, not to the text colour of the well. */
		gtk_style_context_get_color(sc, GTK_STATE_FLAG_NORMAL, &ink);
	else if (!gtk_style_context_lookup_color(sc, "likeos_text_secondary",
						 &ink))
		gtk_style_context_get_color(sc, GTK_STATE_FLAG_INSENSITIVE, &ink);
	fd = pango_font_description_copy(
		pango_context_get_font_description(gtk_widget_get_pango_context(w)));
	gtk_style_context_restore(sc);
	gdk_cairo_set_source_rgba(cr, base);
	cairo_rectangle(cr, bg->x, bg->y, bg->width, bg->height);
	cairo_fill(cr);
	gdk_rgba_free(base);
	if (!h->text) {
		pango_font_description_free(fd);
		return;
	}
	pl = gtk_widget_create_pango_layout(w, h->text);
	pango_font_description_set_size(
		fd, pango_font_description_get_size(fd) * 5 / 6);
	pango_font_description_set_weight(fd, PANGO_WEIGHT_SEMIBOLD);
	pango_layout_set_font_description(pl, fd);
	attrs = pango_attr_list_new();
	pango_attr_list_insert(attrs, pango_attr_letter_spacing_new(
					      PANGO_SCALE * 6 / 10));
	pango_layout_set_attributes(pl, attrs);
	pango_attr_list_unref(attrs);
	pango_layout_get_pixel_size(pl, &lw, &lh);
	gdk_cairo_set_source_rgba(cr, &ink);
	/* From the row's start: the room kept for expanders is not the
	 * heading's. */
	cairo_move_to(cr, bg->x + 8, cell->y + cell->height - lh - 5);
	pango_cairo_show_layout(cr, pl);
	g_object_unref(pl);
	pango_font_description_free(fd);
}

static void head_finalize(GObject *o)
{
	g_free(((ExHeadCell *)o)->text);
	G_OBJECT_CLASS(ex_head_cell_parent_class)->finalize(o);
}

static void ex_head_cell_class_init(ExHeadCellClass *k)
{
	k->render = head_render;
	G_OBJECT_CLASS(k)->finalize = head_finalize;
}

static void ex_head_cell_init(ExHeadCell *c)
{
}

/* A row's expander: a thin chevron drawn for the size it is shown at --
 * four pixels across and eight high pointing right while closed, the other
 * way round pointing down while open -- light grey while closed (darker
 * under the pointer), the text's colour while open.  Drawn here, not by GTK, whose
 * expander stretches its picture to the row's full height. */
#define EX_CHEVRON_W 16

typedef struct {
	GtkCellRenderer parent;
	gboolean shown; /* the row opens */
	gboolean open;
} ExChevronCell;
typedef GtkCellRendererClass ExChevronCellClass;

static GType ex_chevron_cell_get_type(void);
G_DEFINE_TYPE(ExChevronCell, ex_chevron_cell, GTK_TYPE_CELL_RENDERER)

static void chevron_render(GtkCellRenderer *r, cairo_t *cr, GtkWidget *w,
			   const GdkRectangle *bg, const GdkRectangle *cell,
			   GtkCellRendererState flags)
{
	ExChevronCell *c = (ExChevronCell *)r;
	GtkStyleContext *sc = gtk_widget_get_style_context(w);
	GdkRGBA ink;
	double cx, cy;

	if (!c->shown)
		return;
	gtk_style_context_get_color(sc, gtk_style_context_get_state(sc), &ink);
	/* Open: dark and a little heavier; closed: grey, darker under
	 * the pointer. */
	ink.alpha *= c->open ? 0.95 :
		     (flags & GTK_CELL_RENDERER_PRELIT) ? 0.8 : 0.5;
	/* The centre on a pixel's middle, so the point is sharp. */
	cx = cell->x + cell->width / 2 + 0.5;
	cy = cell->y + cell->height / 2 + 0.5;
	if (ex_style_cde()) {
		/* CDE: a filled Motif arrow in the text colour. */
		ink.alpha = 1;
		cairo_save(cr);
		gdk_cairo_set_source_rgba(cr, &ink);
		ex_style_triangle(cr, cx - 0.5, cy - 0.5, 8,
				  c->open ? GTK_POS_BOTTOM :
				  gtk_widget_get_direction(w) == GTK_TEXT_DIR_RTL ?
					    GTK_POS_LEFT :
					    GTK_POS_RIGHT);
		cairo_restore(cr);
		return;
	}
	cairo_save(cr);
	gdk_cairo_set_source_rgba(cr, &ink);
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

static void ex_chevron_cell_class_init(ExChevronCellClass *k)
{
	k->render = chevron_render;
}

static void ex_chevron_cell_init(ExChevronCell *c)
{
	/* Its width only: the row's height is the picture's and name's. */
	gtk_cell_renderer_set_fixed_size(GTK_CELL_RENDERER(c), EX_CHEVRON_W, 1);
}

static int row_kind(GtkTreeModel *m, GtkTreeIter *it)
{
	int kind = K_HEADER;

	gtk_tree_model_get(m, it, C_KIND, &kind, -1);
	return kind;
}

/* Each cell shows on the rows it belongs to: the heading on headings, the
 * rest on the places. */
static void cell_head(GtkTreeViewColumn *c, GtkCellRenderer *r,
		      GtkTreeModel *m, GtkTreeIter *it, gpointer data)
{
	ExHeadCell *h = (ExHeadCell *)r;
	gboolean head = row_kind(m, it) == K_HEADER;
	GtkTreePath *p = gtk_tree_model_get_path(m, it);
	gboolean first = gtk_tree_path_get_depth(p) == 1 &&
			 gtk_tree_path_get_indices(p)[0] == 0;

	gtk_tree_path_free(p);
	g_free(h->text);
	h->text = NULL;
	if (head) {
		char *label = NULL;

		gtk_tree_model_get(m, it, C_LABEL, &label, -1);
		h->text = label ? g_utf8_strup(label, -1) : NULL;
		g_free(label);
	}
	/* Hidden, it still counts towards the row's height: none then. */
	if (!head)
		gtk_cell_renderer_set_fixed_size(r, 1, 1);
	else
		gtk_cell_renderer_set_fixed_size(r, 1, first ? EX_HEAD_FIRST :
							       EX_HEAD_LATER);
	gtk_cell_renderer_set_visible(r, head);
}

static gboolean can_open(ExSidebar *s, GtkTreeIter *it);

/* Every place keeps the expander's room, so the pictures line up; the
 * chevron shows on the rows that open. */
static void cell_chevron(GtkTreeViewColumn *col, GtkCellRenderer *r,
			 GtkTreeModel *m, GtkTreeIter *it, gpointer data)
{
	ExSidebar *s = data;
	ExChevronCell *c = (ExChevronCell *)r;
	gboolean item = row_kind(m, it) == K_ITEM;

	c->shown = item && can_open(s, it);
	c->open = FALSE;
	if (c->shown) {
		GtkTreePath *p = gtk_tree_model_get_path(m, it);

		c->open = gtk_tree_view_row_expanded(GTK_TREE_VIEW(s->tree), p);
		gtk_tree_path_free(p);
	}
	gtk_cell_renderer_set_visible(r, item);
}

static void cell_icon(GtkTreeViewColumn *c, GtkCellRenderer *r, GtkTreeModel *m,
		      GtkTreeIter *it, gpointer data)
{
	char *icon = NULL;

	gtk_tree_model_get(m, it, C_ICON, &icon, -1);
	g_object_set(r, "icon-name", icon, "visible",
		     row_kind(m, it) == K_ITEM, NULL);
	g_free(icon);
}

static void cell_label(GtkTreeViewColumn *c, GtkCellRenderer *r,
		       GtkTreeModel *m, GtkTreeIter *it, gpointer data)
{
	int kind;
	char *label;

	gtk_tree_model_get(m, it, C_KIND, &kind, C_LABEL, &label, -1);
	g_object_set(r, "text", label, "visible", kind == K_ITEM, NULL);
	g_free(label);
}

/* ---- the cursor and the selection ---------------------------------------------------------- */

/* The last row shown at or below `p' (its last child's, while open). */
static GtkTreePath *last_shown(ExSidebar *s, GtkTreePath *p)
{
	GtkTreeModel *m = GTK_TREE_MODEL(s->store);
	GtkTreePath *at = gtk_tree_path_copy(p);
	GtkTreeIter it;

	while (gtk_tree_view_row_expanded(GTK_TREE_VIEW(s->tree), at) &&
	       gtk_tree_model_get_iter(m, &it, at)) {
		int n = gtk_tree_model_iter_n_children(m, &it);

		if (n <= 0)
			break;
		gtk_tree_path_append_index(at, n - 1);
	}
	return at;
}

/* The keyboard steps over a heading: the cursor landing on one moves on
 * in the direction it came from. */
static void cursor_changed(GtkTreeView *tv, ExSidebar *s)
{
	GtkTreePath *p = NULL, *to;
	GtkTreeIter it;
	gboolean down;

	gtk_tree_view_get_cursor(tv, &p, NULL);
	if (!p)
		return;
	if (s->quiet || s->collapsing ||
	    !gtk_tree_model_get_iter(GTK_TREE_MODEL(s->store), &it, p) ||
	    row_kind(GTK_TREE_MODEL(s->store), &it) != K_HEADER) {
		g_clear_pointer(&s->cursor, gtk_tree_path_free);
		s->cursor = p;
		return;
	}
	down = !s->cursor || gtk_tree_path_compare(s->cursor, p) < 0;
	to = gtk_tree_path_copy(p);
	if (down) {
		gtk_tree_path_next(to);
	} else if (gtk_tree_path_prev(to)) {
		GtkTreePath *last = last_shown(s, to);

		gtk_tree_path_free(to);
		to = last;
	} else {
		gtk_tree_path_next(to);
	}
	if (gtk_tree_model_get_iter(GTK_TREE_MODEL(s->store), &it, to))
		gtk_tree_view_set_cursor(tv, to, NULL, FALSE);
	gtk_tree_path_free(to);
	gtk_tree_path_free(p);
}

static gboolean can_select(GtkTreeSelection *sel, GtkTreeModel *m,
			   GtkTreePath *p, gboolean was, gpointer data)
{
	GtkTreeIter it;
	int kind = K_HEADER;

	if (gtk_tree_model_get_iter(m, &it, p))
		gtk_tree_model_get(m, &it, C_KIND, &kind, -1);
	return kind == K_ITEM;
}

static ExLocation *loc_at(ExSidebar *s, GtkTreePath *p)
{
	GtkTreeIter it;
	char *id = NULL;
	int kind = K_HEADER;
	ExLocation *l = NULL;

	if (!gtk_tree_model_get_iter(GTK_TREE_MODEL(s->store), &it, p))
		return NULL;
	gtk_tree_model_get(GTK_TREE_MODEL(s->store), &it, C_ID, &id, C_KIND,
			   &kind, -1);
	if (kind == K_ITEM && id && *id)
		l = ex_location_parse(id);
	g_free(id);
	return l;
}

static void sel_changed(GtkTreeSelection *sel, ExSidebar *s)
{
	GtkTreeModel *m;
	GtkTreeIter it;

	if (s->quiet || s->collapsing)
		return;
	if (!gtk_tree_selection_get_selected(sel, &m, &it))
		return;
	GtkTreePath *p = gtk_tree_model_get_path(m, &it);
	ExLocation *l = loc_at(s, p);

	gtk_tree_path_free(p);
	if (l && (!s->current || strcmp(s->current, ex_location_id(l)) != 0))
		g_signal_emit(s, sigs[SIG_OPEN], 0, l, FALSE);
	if (l)
		ex_location_unref(l);
}

/* The first row shown (every row above it open) that is `id'. */
static GtkTreePath *find_shown(ExSidebar *s, GtkTreeIter *parent,
			       const char *id)
{
	GtkTreeModel *m = GTK_TREE_MODEL(s->store);
	GtkTreeIter it;

	if (!gtk_tree_model_iter_children(m, &it, parent))
		return NULL;
	do {
		char *rid = NULL;
		int kind = K_HEADER;
		GtkTreePath *p;
		gboolean hit;

		gtk_tree_model_get(m, &it, C_ID, &rid, C_KIND, &kind, -1);
		hit = kind == K_ITEM && rid && !strcmp(rid, id);
		g_free(rid);
		p = gtk_tree_model_get_path(m, &it);
		if (hit)
			return p;
		if (gtk_tree_view_row_expanded(GTK_TREE_VIEW(s->tree), p)) {
			GtkTreePath *in = find_shown(s, &it, id);

			if (in) {
				gtk_tree_path_free(p);
				return in;
			}
		}
		gtk_tree_path_free(p);
	} while (gtk_tree_model_iter_next(m, &it));
	return NULL;
}

/* The row of the place shown is the one selected: the row chosen when it
 * is that place, else the first row shown for it, else none. */
static void resync(ExSidebar *s)
{
	GtkTreeSelection *sel = gtk_tree_view_get_selection(GTK_TREE_VIEW(s->tree));
	GtkTreeModel *m;
	GtkTreeIter it;
	GtkTreePath *p;

	if (!s->current)
		return;
	if (gtk_tree_selection_get_selected(sel, &m, &it)) {
		char *id = NULL;
		gboolean same;

		gtk_tree_model_get(m, &it, C_ID, &id, -1);
		same = id && !strcmp(id, s->current);
		g_free(id);
		if (same)
			return;
	}
	p = find_shown(s, NULL, s->current);
	s->quiet++;
	if (p) {
		gtk_tree_selection_select_path(sel, p);
		gtk_tree_path_free(p);
	} else {
		gtk_tree_selection_unselect_all(sel);
	}
	s->quiet--;
}

/* Whether a row has, or may have, rows below it. */
static gboolean can_open(ExSidebar *s, GtkTreeIter *it)
{
	return gtk_tree_model_iter_has_child(GTK_TREE_MODEL(s->store), it) ||
	       row_int(s, it, C_STATE) == ST_LAZY;
}

static void toggle_row(ExSidebar *s, GtkTreePath *p)
{
	GtkTreeView *tv = GTK_TREE_VIEW(s->tree);

	if (gtk_tree_view_row_expanded(tv, p))
		gtk_tree_view_collapse_row(tv, p);
	else
		gtk_tree_view_expand_row(tv, p, FALSE);
}

/* Right opens the row, or goes into it when open; Left closes it, or goes
 * up to the row it is in. */
static gboolean key_press(GtkWidget *w, GdkEventKey *ev, ExSidebar *s)
{
	GtkTreeView *tv = GTK_TREE_VIEW(s->tree);
	GtkTreeModel *m = GTK_TREE_MODEL(s->store);
	gboolean right, rtl = gtk_widget_get_direction(w) == GTK_TEXT_DIR_RTL;
	GtkTreePath *p = NULL;
	GtkTreeIter it;

	if (ev->state & gtk_accelerator_get_default_mod_mask())
		return FALSE;
	switch (ev->keyval) {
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
	gtk_tree_view_get_cursor(tv, &p, NULL);
	if (!p)
		return FALSE;
	if (!gtk_tree_model_get_iter(m, &it, p)) {
		gtk_tree_path_free(p);
		return FALSE;
	}
	if (right) {
		if (can_open(s, &it)) {
			if (!gtk_tree_view_row_expanded(tv, p)) {
				gtk_tree_view_expand_row(tv, p, FALSE);
			} else {
				gtk_tree_path_down(p);
				gtk_tree_view_set_cursor(tv, p, NULL, FALSE);
			}
		}
	} else if (gtk_tree_view_row_expanded(tv, p)) {
		gtk_tree_view_collapse_row(tv, p);
	} else if (gtk_tree_path_get_depth(p) > 1) {
		gtk_tree_path_up(p);
		gtk_tree_view_set_cursor(tv, p, NULL, FALSE);
	}
	gtk_tree_path_free(p);
	return TRUE;
}

/* The row under the pointer that opens, and whether the pointer is on its
 * chevron (the start of its cell area, where ExChevronCell is packed). */
static GtkTreePath *openable_at(ExSidebar *s, GdkEventButton *ev,
				gboolean *on_chevron)
{
	GtkTreeView *tv = GTK_TREE_VIEW(s->tree);
	GtkTreeViewColumn *col = NULL;
	GtkTreePath *p = NULL;
	GdkRectangle cell;
	GtkTreeIter it;

	*on_chevron = FALSE;
	if (!gtk_tree_view_get_path_at_pos(tv, (int)ev->x, (int)ev->y, &p, &col,
					   NULL, NULL))
		return NULL;
	if (!gtk_tree_model_get_iter(GTK_TREE_MODEL(s->store), &it, p) ||
	    row_kind(GTK_TREE_MODEL(s->store), &it) != K_ITEM ||
	    !can_open(s, &it)) {
		gtk_tree_path_free(p);
		return NULL;
	}
	gtk_tree_view_get_cell_area(tv, p, col, &cell);
	if (gtk_widget_get_direction(s->tree) == GTK_TEXT_DIR_RTL)
		*on_chevron = ev->x >= cell.x + cell.width - EX_CHEVRON_W &&
			      ev->x < cell.x + cell.width + 2;
	else
		*on_chevron = ev->x >= cell.x - 2 && ev->x < cell.x + EX_CHEVRON_W;
	return p;
}

static gboolean button(GtkWidget *w, GdkEventButton *ev, ExSidebar *s)
{
	GtkTreePath *p = NULL;
	ExLocation *l;
	gboolean chevron;

	if (ev->button == 1 && (ev->type == GDK_BUTTON_PRESS ||
				ev->type == GDK_2BUTTON_PRESS)) {
		p = openable_at(s, ev, &chevron);
		if (!p)
			return FALSE;
		/* A click on the chevron opens or closes the row, and only
		 * that: the place shown stays.  A double click elsewhere on
		 * the row opens it (the first click showed it) or closes it;
		 * on the chevron, its second click has toggled already. */
		if (ev->type == GDK_BUTTON_PRESS ? chevron : !chevron)
			toggle_row(s, p);
		gtk_tree_path_free(p);
		return chevron || ev->type == GDK_2BUTTON_PRESS;
	}
	if (ev->type != GDK_BUTTON_PRESS || (ev->button != 2 && ev->button != 3))
		return FALSE;
	if (!gtk_tree_view_get_path_at_pos(GTK_TREE_VIEW(s->tree), (int)ev->x,
					   (int)ev->y, &p, NULL, NULL, NULL))
		return FALSE;
	l = loc_at(s, p);
	gtk_tree_path_free(p);
	if (!l)
		return TRUE;
	if (ev->button == 2)
		g_signal_emit(s, sigs[SIG_OPEN], 0, l, TRUE);
	else
		g_signal_emit(s, sigs[SIG_POPUP], 0, l, ev);
	ex_location_unref(l);
	return TRUE;
}

/* ---- drag and drop ------------------------------------------------------------------------- */

static void drag_expand_stop(ExSidebar *s)
{
	if (s->drag_expand_id) {
		g_source_remove(s->drag_expand_id);
		s->drag_expand_id = 0;
	}
	g_clear_pointer(&s->drag_row, gtk_tree_path_free);
}

static gboolean drag_expand_due(gpointer data)
{
	ExSidebar *s = data;
	GtkTreeIter it;

	s->drag_expand_id = 0;
	if (s->drag_row &&
	    gtk_tree_model_get_iter(GTK_TREE_MODEL(s->store), &it, s->drag_row) &&
	    can_open(s, &it) &&
	    !gtk_tree_view_row_expanded(GTK_TREE_VIEW(s->tree), s->drag_row))
		gtk_tree_view_expand_row(GTK_TREE_VIEW(s->tree), s->drag_row,
					 FALSE);
	return G_SOURCE_REMOVE;
}

/* A drag resting on a closed row opens it, so a file can be dropped deep
 * in the tree. */
static void drag_expand_at(ExSidebar *s, GtkTreePath *p)
{
	GtkTreeIter it;

	if (p && s->drag_row && !gtk_tree_path_compare(p, s->drag_row))
		return;
	drag_expand_stop(s);
	if (!p || !gtk_tree_model_get_iter(GTK_TREE_MODEL(s->store), &it, p) ||
	    !can_open(s, &it) ||
	    gtk_tree_view_row_expanded(GTK_TREE_VIEW(s->tree), p))
		return;
	s->drag_row = gtk_tree_path_copy(p);
	s->drag_expand_id = g_timeout_add(EX_DRAG_EXPAND_MS, drag_expand_due, s);
}

static gboolean drag_motion(GtkWidget *w, GdkDragContext *ctx, int x, int y,
			    guint time, ExSidebar *s)
{
	GtkTreePath *p = NULL;
	GtkTreeViewDropPosition pos;
	ExLocation *l = NULL;

	if (gtk_tree_view_get_dest_row_at_pos(GTK_TREE_VIEW(s->tree), x, y, &p,
					      &pos))
		l = loc_at(s, p);
	drag_expand_at(s, p);
	if (l && (ex_location_kind(l) == EX_LOC_FOLDER ||
		  ex_location_kind(l) == EX_LOC_TRASH)) {
		gboolean trash = ex_location_kind(l) == EX_LOC_TRASH;
		char *name = ex_location_display_name(l);
		/* The Trash always takes by moving. */
		GdkDragAction a = ex_file_view_drag_hint(
			ctx, ex_location_file(l), name,
			trash ? GDK_ACTION_MOVE : 0);

		if (!a && !trash && !ex_file_view_dragging(ctx))
			a = gdk_drag_context_get_suggested_action(ctx);
		/* Items saved where they are dropped are new: never into
		 * the Trash. */
		if (trash && ex_file_view_xds_offered(ctx) &&
		    !ex_file_view_dragging(ctx))
			a = 0;
		gtk_tree_view_set_drag_dest_row(GTK_TREE_VIEW(s->tree),
						a ? p : NULL,
						GTK_TREE_VIEW_DROP_INTO_OR_AFTER);
		gdk_drag_status(ctx, a, time);
		g_free(name);
	} else {
		(void)ex_file_view_drag_hint(ctx, NULL, NULL, 0);
		gtk_tree_view_set_drag_dest_row(GTK_TREE_VIEW(s->tree), NULL, 0);
		gdk_drag_status(ctx, 0, time);
	}
	if (l)
		ex_location_unref(l);
	if (p)
		gtk_tree_path_free(p);
	return TRUE;
}

static void drag_leave(GtkWidget *w, GdkDragContext *ctx, guint time,
		       ExSidebar *s)
{
	drag_expand_stop(s);
	(void)ex_file_view_drag_hint(ctx, NULL, NULL, 0);
	gtk_tree_view_set_drag_dest_row(GTK_TREE_VIEW(s->tree), NULL, 0);
}

static gboolean drag_drop(GtkWidget *w, GdkDragContext *ctx, int x, int y,
			  guint time, ExSidebar *s)
{
	drag_expand_stop(s);
	if (gtk_drag_dest_find_target(w, ctx, NULL) ==
	    gdk_atom_intern_static_string(EX_XDS_TARGET)) {
		GtkTreePath *p = NULL;
		GtkTreeViewDropPosition pos;
		ExLocation *l = NULL;

		if (gtk_tree_view_get_dest_row_at_pos(GTK_TREE_VIEW(s->tree), x, y,
						      &p, &pos))
			l = loc_at(s, p);
		ex_file_view_xds_drop(w, ctx,
				      l && ex_location_kind(l) == EX_LOC_FOLDER ?
					      ex_location_file(l) :
					      NULL,
				      time);
		gtk_tree_view_set_drag_dest_row(GTK_TREE_VIEW(s->tree), NULL, 0);
		if (l)
			ex_location_unref(l);
		if (p)
			gtk_tree_path_free(p);
		return TRUE;
	}
	gtk_drag_get_data(w, ctx, gdk_atom_intern_static_string("text/uri-list"),
			  time);
	return TRUE;
}

static void drag_received(GtkWidget *w, GdkDragContext *ctx, int x, int y,
			  GtkSelectionData *sd, guint info, guint time,
			  ExSidebar *s)
{
	GtkTreePath *p = NULL;
	GtkTreeViewDropPosition pos;
	char **uris;
	ExLocation *l = NULL;

	if (ex_file_view_xds_received(ctx, sd, time)) {
		gtk_tree_view_set_drag_dest_row(GTK_TREE_VIEW(s->tree), NULL, 0);
		return;
	}
	uris = gtk_selection_data_get_uris(sd);
	if (gtk_tree_view_get_dest_row_at_pos(GTK_TREE_VIEW(s->tree), x, y, &p,
					      &pos))
		l = loc_at(s, p);
	if (l && uris && ex_location_file(l)) {
		GPtrArray *a = g_ptr_array_new_with_free_func(g_free);

		for (int i = 0; uris[i]; i++)
			g_ptr_array_add(a, g_strdup(uris[i]));
		g_signal_emit(s, sigs[SIG_DROP], 0, a, ex_location_file(l));
		g_ptr_array_unref(a);
	}
	gtk_drag_finish(ctx, l != NULL, FALSE, time);
	gtk_tree_view_set_drag_dest_row(GTK_TREE_VIEW(s->tree), NULL, 0);
	if (l)
		ex_location_unref(l);
	if (p)
		gtk_tree_path_free(p);
	g_strfreev(uris);
}

/* ---- keeping up ---------------------------------------------------------------------------- */

static void changed_cb(gpointer src, ExSidebar *s)
{
	rebuild(s);
}

/* "created" / "deleted" carry the item; "rescan" carries nothing. */
static void trash_item(ExMonitor *m, GFile *f, ExSidebar *s)
{
	rebuild(s);
}

static void trash_rescan(ExMonitor *m, ExSidebar *s)
{
	rebuild(s);
}

/* Hidden folders shown or not: every open folder is read again. */
static void hidden_changed(ExSettings *st, const char *key, ExSidebar *s)
{
	for (GList *l = s->nodes; l; l = l->next)
		refresh_soon(l->data);
}

static void ex_sidebar_dispose(GObject *o)
{
	ExSidebar *s = EX_SIDEBAR(o);

	g_signal_handlers_disconnect_by_data(ex_bookmarks_get_default(), s);
	g_signal_handlers_disconnect_by_data(ex_volumes_get_default(), s);
	g_signal_handlers_disconnect_by_data(ex_settings_get(), s);
	g_clear_object(&s->trash_mon);
	if (s->cur_mon) {
		g_signal_handlers_disconnect_by_data(s->cur_mon, s);
		g_clear_object(&s->cur_mon);
	}
	drag_expand_stop(s);
	/* The readings out end here; their rows' references go before the
	 * store does. */
	while (s->nodes) {
		Node *n = s->nodes->data;
		GtkTreePath *p = gtk_tree_row_reference_get_path(n->ref);
		GtkTreeIter it;

		if (p && gtk_tree_model_get_iter(GTK_TREE_MODEL(s->store), &it, p))
			gtk_tree_store_set(s->store, &it, C_NODE, NULL, -1);
		gtk_tree_path_free(p);
		node_free(n);
	}
	G_OBJECT_CLASS(ex_sidebar_parent_class)->dispose(o);
}

static void ex_sidebar_finalize(GObject *o)
{
	ExSidebar *s = EX_SIDEBAR(o);

	g_clear_object(&s->store);
	g_clear_pointer(&s->cursor, gtk_tree_path_free);
	g_free(s->current);
	G_OBJECT_CLASS(ex_sidebar_parent_class)->finalize(o);
}

static void ex_sidebar_class_init(ExSidebarClass *k)
{
	GType t = G_TYPE_FROM_CLASS(k);

	G_OBJECT_CLASS(k)->dispose = ex_sidebar_dispose;
	G_OBJECT_CLASS(k)->finalize = ex_sidebar_finalize;
	sigs[SIG_OPEN] = g_signal_new("open", t, G_SIGNAL_RUN_LAST, 0, NULL,
				      NULL, NULL, G_TYPE_NONE, 2,
				      EX_TYPE_LOCATION, G_TYPE_BOOLEAN);
	sigs[SIG_DROP] = g_signal_new("drop", t, G_SIGNAL_RUN_LAST, 0, NULL,
				      NULL, NULL, G_TYPE_NONE, 2,
				      G_TYPE_PTR_ARRAY, G_TYPE_FILE);
	sigs[SIG_POPUP] = g_signal_new("popup", t, G_SIGNAL_RUN_LAST, 0, NULL,
				       NULL, NULL, G_TYPE_NONE, 2,
				       EX_TYPE_LOCATION, G_TYPE_POINTER);
}

static void ex_sidebar_init(ExSidebar *s)
{
	GtkTreeViewColumn *col = gtk_tree_view_column_new();
	GtkCellRenderer *ri = gtk_cell_renderer_pixbuf_new();
	GtkCellRenderer *rt = gtk_cell_renderer_text_new();
	GFile *tf;

	GtkCellRenderer *rp = gtk_cell_renderer_pixbuf_new();
	GtkCellRenderer *rh = g_object_new(ex_head_cell_get_type(), NULL);
	GtkCellRenderer *rc = g_object_new(ex_chevron_cell_get_type(), NULL);

	s->store = gtk_tree_store_new(N_C, G_TYPE_STRING, G_TYPE_STRING,
				      G_TYPE_STRING, G_TYPE_INT, G_TYPE_STRING,
				      G_TYPE_BOOLEAN, G_TYPE_FILE, G_TYPE_INT,
				      G_TYPE_POINTER);
	s->tree = gtk_tree_view_new_with_model(GTK_TREE_MODEL(s->store));
	gtk_tree_view_set_headers_visible(GTK_TREE_VIEW(s->tree), FALSE);
	gtk_tree_view_set_tooltip_column(GTK_TREE_VIEW(s->tree), C_TIP);
	gtk_tree_view_set_enable_search(GTK_TREE_VIEW(s->tree), FALSE);
	/* The pane draws the expanders itself (ExChevronCell); a level is
	 * further in by an expander's width. */
	gtk_tree_view_set_level_indentation(GTK_TREE_VIEW(s->tree), EX_CHEVRON_W);
	gtk_tree_view_set_show_expanders(GTK_TREE_VIEW(s->tree), FALSE);
	atk_object_set_name(gtk_widget_get_accessible(s->tree),
			    "Navigation pane");
	/* The rows: 32 pixels tall, a 16-pixel picture, the name eight
	 * pixels from it, and the pin at the right end of a pinned folder. */
	gtk_tree_view_column_pack_start(col, rh, TRUE);
	gtk_tree_view_column_set_cell_data_func(col, rh, cell_head, NULL, NULL);
	gtk_tree_view_column_pack_start(col, rc, FALSE);
	gtk_tree_view_column_set_cell_data_func(col, rc, cell_chevron, s, NULL);
	gtk_tree_view_column_pack_start(col, ri, FALSE);
	gtk_tree_view_column_set_cell_data_func(col, ri, cell_icon, NULL, NULL);
	gtk_cell_renderer_set_fixed_size(ri, 24, 32);
	g_object_set(ri, "xpad", 4, "stock-size", GTK_ICON_SIZE_MENU, NULL);
	gtk_tree_view_column_pack_start(col, rt, TRUE);
	gtk_tree_view_column_set_cell_data_func(col, rt, cell_label, NULL, NULL);
	g_object_set(rt, "ellipsize", PANGO_ELLIPSIZE_END, "xpad", 4, NULL);
	gtk_tree_view_column_pack_end(col, rp, FALSE);
	gtk_tree_view_column_add_attribute(col, rp, "visible", C_PINNED);
	{
		GIcon *pin = ex_style_gicon("likeos-pin-symbolic", "view-pin-symbolic");

		/* Drawn as an insensitive cell, so the pin stays a quiet
		 * grey mark. */
		g_object_set(rp, "gicon", pin, "stock-size", GTK_ICON_SIZE_MENU,
			     "xpad", 6, "sensitive", FALSE, NULL);
		g_object_unref(pin);
	}
	gtk_style_context_add_class(gtk_widget_get_style_context(s->tree),
				    "ex-nav-tree");
	/* The rows stand clear of the window's edge and of the pane's. */
	gtk_widget_set_margin_start(s->tree, 6);
	gtk_widget_set_margin_end(s->tree, 4);
	gtk_widget_set_margin_top(s->tree, 4);
	gtk_tree_view_append_column(GTK_TREE_VIEW(s->tree), col);
	gtk_tree_selection_set_select_function(
		gtk_tree_view_get_selection(GTK_TREE_VIEW(s->tree)), can_select,
		NULL, NULL);
	g_signal_connect(gtk_tree_view_get_selection(GTK_TREE_VIEW(s->tree)),
			 "changed", G_CALLBACK(sel_changed), s);
	g_signal_connect(s->tree, "button-press-event", G_CALLBACK(button), s);
	g_signal_connect(s->tree, "key-press-event", G_CALLBACK(key_press), s);
	g_signal_connect(s->tree, "cursor-changed", G_CALLBACK(cursor_changed), s);
	g_signal_connect(s->tree, "test-expand-row", G_CALLBACK(test_expand), s);
	g_signal_connect(s->tree, "test-collapse-row", G_CALLBACK(test_collapse),
			 s);
	g_signal_connect(s->tree, "row-collapsed", G_CALLBACK(row_collapsed), s);
	gtk_drag_dest_set(s->tree, 0, drop_targets, 1,
			  GDK_ACTION_COPY | GDK_ACTION_MOVE);
	g_signal_connect(s->tree, "drag-motion", G_CALLBACK(drag_motion), s);
	g_signal_connect(s->tree, "drag-drop", G_CALLBACK(drag_drop), s);
	g_signal_connect(s->tree, "drag-leave", G_CALLBACK(drag_leave), s);
	g_signal_connect(s->tree, "drag-data-received",
			 G_CALLBACK(drag_received), s);

	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(s), GTK_POLICY_NEVER,
				       GTK_POLICY_AUTOMATIC);
	gtk_container_add(GTK_CONTAINER(s), s->tree);
	ex_style_add(GTK_WIDGET(s), EX_CLASS_SIDEBAR);

	g_signal_connect(ex_bookmarks_get_default(), "changed",
			 G_CALLBACK(changed_cb), s);
	g_signal_connect(ex_volumes_get_default(), "changed",
			 G_CALLBACK(changed_cb), s);
	g_signal_connect(ex_settings_get(), "changed::show-hidden",
			 G_CALLBACK(hidden_changed), s);
	tf = ex_trash_files_dir();
	s->trash_mon = ex_monitor_new(tf);
	g_object_unref(tf);
	g_signal_connect(s->trash_mon, "created", G_CALLBACK(trash_item), s);
	g_signal_connect(s->trash_mon, "deleted", G_CALLBACK(trash_item), s);
	g_signal_connect(s->trash_mon, "rescan", G_CALLBACK(trash_rescan), s);
	rebuild(s);
	/* Computer starts open, its drives in sight. */
	{
		GtkTreePath *p = find_shown(s, NULL, "likeos:computer");

		if (p) {
			gtk_tree_view_expand_row(GTK_TREE_VIEW(s->tree), p, FALSE);
			gtk_tree_path_free(p);
		}
	}
	gtk_widget_show_all(s->tree);
}

GtkWidget *ex_sidebar_new(void)
{
	return g_object_new(EX_TYPE_SIDEBAR, NULL);
}

/* The rows shown for the place shown: the folders they are in are read
 * again, which tells whether they now hold folders. */
static void reread_parents(ExSidebar *s, GtkTreeIter *parent, const char *id)
{
	GtkTreeModel *m = GTK_TREE_MODEL(s->store);
	GtkTreeIter it;

	if (!gtk_tree_model_iter_children(m, &it, parent))
		return;
	do {
		char *rid = NULL;
		GtkTreePath *p;

		gtk_tree_model_get(m, &it, C_ID, &rid, -1);
		if (rid && !strcmp(rid, id) && parent) {
			Node *n = row_node(s, parent);

			if (n)
				refresh_soon(n);
		}
		g_free(rid);
		p = gtk_tree_model_get_path(m, &it);
		if (gtk_tree_view_row_expanded(GTK_TREE_VIEW(s->tree), p))
			reread_parents(s, &it, id);
		gtk_tree_path_free(p);
	} while (gtk_tree_model_iter_next(m, &it));
}

static void cur_item(ExMonitor *m, GFile *f, ExSidebar *s)
{
	if (s->current)
		reread_parents(s, NULL, s->current);
}

static void cur_renamed(ExMonitor *m, GFile *from, GFile *to, ExSidebar *s)
{
	cur_item(m, from, s);
}

static void cur_rescan(ExMonitor *m, ExSidebar *s)
{
	cur_item(m, NULL, s);
}

void ex_sidebar_set_location(ExSidebar *s, ExLocation *loc)
{
	if (g_strcmp0(s->current, ex_location_id(loc))) {
		if (s->cur_mon) {
			g_signal_handlers_disconnect_by_data(s->cur_mon, s);
			g_clear_object(&s->cur_mon);
		}
		if (ex_location_kind(loc) == EX_LOC_FOLDER) {
			s->cur_mon = ex_monitor_new(ex_location_file(loc));
			g_signal_connect(s->cur_mon, "created",
					 G_CALLBACK(cur_item), s);
			g_signal_connect(s->cur_mon, "deleted",
					 G_CALLBACK(cur_item), s);
			g_signal_connect(s->cur_mon, "renamed",
					 G_CALLBACK(cur_renamed), s);
			g_signal_connect(s->cur_mon, "rescan",
					 G_CALLBACK(cur_rescan), s);
		}
	}
	g_free(s->current);
	s->current = g_strdup(ex_location_id(loc));
	resync(s);
}

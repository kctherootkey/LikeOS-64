// LikeOS Explorer: navigation pane test program.
//
// Drives the pane's folder tree on a display: opening a drive down to a
// folder of the test's own, folders made, removed and renamed meanwhile,
// closing a folder that holds the place shown, hidden folders shown and
// hidden, a folder removed while open, and the pane destroyed while it
// reads.  Nothing of that may open a place by itself -- only a row the
// user picks does.
//
//     explorer-sidebar-test [--dir DIR]
//
// Needs a display (DISPLAY).  Exit status 0 when every check passed.
//
// Copyright (C) 2026 The LikeOS Project

#include "ui/ex-sidebar.h"
#include "backend/ex-location.h"
#include "backend/ex-util.h"
#include "services/ex-settings.h"

#include <glib/gstdio.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The pane's own columns and row kinds (ex-sidebar.c). */
enum { C_ID = 2, C_KIND = 3 };
enum { K_ITEM = 0, K_DUMMY = 2 };

static int g_pass, g_fail;
static char *g_root;
static GtkTreeView *tv;
static GtkTreeModel *model;
static int opens;
static char *last_open;

#define CHECK(name, cond)                                                   \
	do {                                                                \
		if (cond) {                                                 \
			g_pass++;                                           \
			printf("  [PASS] %s\n", name);                      \
		} else {                                                    \
			g_fail++;                                           \
			printf("  [FAIL] %s  (%s:%d)\n", name, __FILE__,    \
			       __LINE__);                                   \
		}                                                           \
	} while (0)

static void spin(int ms)
{
	gint64 end = g_get_monotonic_time() + (gint64)ms * 1000;

	while (g_get_monotonic_time() < end) {
		while (g_main_context_iteration(NULL, FALSE))
			;
		g_usleep(2000);
	}
}

static char *P(const char *rel)
{
	return g_build_filename(g_root, rel, NULL);
}

static char *uri_of(const char *rel)
{
	char *p = rel ? P(rel) : g_strdup(g_root);
	GFile *f = g_file_new_for_path(p);
	char *u = g_file_get_uri(f);

	g_object_unref(f);
	g_free(p);
	return u;
}

/* The first row (anywhere) whose id is `id'. */
static gboolean find_in(GtkTreeIter *parent, const char *id, GtkTreeIter *out)
{
	GtkTreeIter it;

	if (!gtk_tree_model_iter_children(model, &it, parent))
		return FALSE;
	do {
		char *rid = NULL;
		gboolean hit;

		gtk_tree_model_get(model, &it, C_ID, &rid, -1);
		hit = rid && !strcmp(rid, id);
		g_free(rid);
		if (hit) {
			*out = it;
			return TRUE;
		}
		if (find_in(&it, id, out))
			return TRUE;
	} while (gtk_tree_model_iter_next(model, &it));
	return FALSE;
}

static GtkTreePath *path_of(const char *id)
{
	GtkTreeIter it;

	return find_in(NULL, id, &it) ? gtk_tree_model_get_path(model, &it) : NULL;
}

static gboolean has_row(const char *id)
{
	GtkTreeIter it;

	return find_in(NULL, id, &it);
}

static gboolean wait_for(gboolean (*cond)(gpointer), gpointer data, int ms)
{
	gint64 end = g_get_monotonic_time() + (gint64)ms * 1000;

	while (g_get_monotonic_time() < end) {
		if (cond(data))
			return TRUE;
		spin(10);
	}
	return cond(data);
}

static gboolean c_has(gpointer id)
{
	return has_row(id);
}

static gboolean c_expanded(gpointer id)
{
	GtkTreePath *p = path_of(id);
	gboolean e = p && gtk_tree_view_row_expanded(tv, p);

	gtk_tree_path_free(p);
	return e;
}

static gboolean expand(const char *id)
{
	GtkTreePath *p;

	if (!wait_for(c_has, (gpointer)id, 5000))
		return FALSE;
	p = path_of(id);
	gtk_tree_view_expand_row(tv, p, FALSE);
	gtk_tree_path_free(p);
	return wait_for(c_expanded, (gpointer)id, 5000);
}

static void collapse(const char *id)
{
	GtkTreePath *p = path_of(id);

	if (p)
		gtk_tree_view_collapse_row(tv, p);
	gtk_tree_path_free(p);
	spin(50);
}

/* The names of the folders shown below `id', comma-separated. */
static char *children(const char *id)
{
	GtkTreeIter parent, it;
	GString *s = g_string_new(NULL);

	if (find_in(NULL, id, &parent) &&
	    gtk_tree_model_iter_children(model, &it, &parent)) {
		do {
			char *rid = NULL;
			int kind = K_ITEM;

			gtk_tree_model_get(model, &it, C_ID, &rid, C_KIND, &kind,
					   -1);
			if (kind == K_DUMMY) {
				g_string_append_printf(s, "%s<stand-in>",
						       s->len ? "," : "");
			} else {
				GFile *f = g_file_new_for_uri(rid);
				char *b = g_file_get_basename(f);

				g_string_append_printf(s, "%s%s", s->len ? "," : "", b);
				g_free(b);
				g_object_unref(f);
			}
			g_free(rid);
		} while (gtk_tree_model_iter_next(model, &it));
	}
	return g_string_free(s, FALSE);
}

static gboolean has_expander(const char *id)
{
	GtkTreeIter it;

	return find_in(NULL, id, &it) && gtk_tree_model_iter_has_child(model, &it);
}

static gboolean c_has_expander(gpointer id)
{
	return has_expander(id);
}

static gboolean c_no_expander(gpointer id)
{
	return !has_expander(id);
}

static char *selected_id(void)
{
	GtkTreeIter it;
	GtkTreeModel *m;
	char *id = NULL;

	if (gtk_tree_selection_get_selected(gtk_tree_view_get_selection(tv), &m,
					    &it))
		gtk_tree_model_get(m, &it, C_ID, &id, -1);
	return id;
}

static void on_open(ExSidebar *s, ExLocation *l, gboolean new_tab, gpointer d)
{
	opens++;
	g_free(last_open);
	last_open = g_strdup(ex_location_id(l));
}

static void mk(const char *rel)
{
	char *p = P(rel);

	g_mkdir_with_parents(p, 0755);
	g_free(p);
}

static void rm_rf(const char *rel)
{
	char *p = P(rel);
	char *argv[] = { "rm", "-rf", p, NULL };

	g_spawn_sync(NULL, argv, NULL, G_SPAWN_SEARCH_PATH, NULL, NULL, NULL,
		     NULL, NULL, NULL);
	g_free(p);
}

typedef struct {
	const char *id;
	const char *want;
} Kids;

static gboolean c_kids(gpointer data)
{
	Kids *k = data;
	char *c = children(k->id);
	gboolean ok = !strcmp(c, k->want);

	g_free(c);
	return ok;
}

static gboolean kids_are(const char *id, const char *want)
{
	Kids k = { id, want };
	gboolean ok = wait_for(c_kids, &k, 5000);

	if (!ok) {
		char *c = children(id);
		printf("      below it: %s (wanted %s)\n", c, want);
		g_free(c);
	}
	return ok;
}

static void set_current(ExSidebar *sb, const char *id)
{
	ExLocation *l = ex_location_parse(id);

	ex_sidebar_set_location(sb, l);
	ex_location_unref(l);
}

int main(int argc, char **argv)
{
	const char *base = NULL;

	for (int i = 1; i < argc; i++)
		if (!strcmp(argv[i], "--dir") && i + 1 < argc)
			base = argv[++i];
	setvbuf(stdout, NULL, _IOLBF, 0);
	gtk_init(&argc, &argv);
	char *tmpl = g_build_filename(base ? base : g_get_tmp_dir(),
				      "sidebar-test-XXXXXX", NULL);
	g_root = g_mkdtemp(tmpl);
	if (!g_root) {
		fprintf(stderr, "cannot create a test directory\n");
		return 2;
	}
	/* Names that sort the same way in every locale. */
	mk("tree/aaa");
	mk("tree/bbb/ccc");
	mk("tree/.hid/x");
	mk("tree/onlyhid/.y");
	{
		char *f = P("tree/file.txt");
		g_file_set_contents(f, "x", 1, NULL);
		g_free(f);
	}
	ex_settings_set_bool(ex_settings_get(), "show-hidden", FALSE);

	GtkWidget *win = gtk_window_new(GTK_WINDOW_TOPLEVEL);
	GtkWidget *sbw = ex_sidebar_new();
	ExSidebar *sb = EX_SIDEBAR(sbw);

	gtk_window_set_default_size(GTK_WINDOW(win), 300, 700);
	gtk_container_add(GTK_CONTAINER(win), sbw);
	gtk_widget_show_all(win);
	g_signal_connect(sb, "open", G_CALLBACK(on_open), NULL);
	tv = GTK_TREE_VIEW(gtk_bin_get_child(GTK_BIN(sbw)));
	model = gtk_tree_view_get_model(tv);
	spin(300);

	printf("[the tree] in %s\n", g_root);
	CHECK("Computer starts open", c_expanded("likeos:computer"));
	CHECK("the system disk is below it, with an expander",
	      has_row("file:///") && has_expander("file:///"));

	/* Open the system disk down to the test's folder. */
	char *tree = uri_of("tree");
	{
		gboolean ok = expand("file:///");
		char *path = P("tree");
		char **parts = g_strsplit(path + 1, "/", -1);
		GString *at = g_string_new("");

		for (int i = 0; ok && parts[i]; i++) {
			g_string_append_printf(at, "/%s", parts[i]);
			GFile *f = g_file_new_for_path(at->str);
			char *u = g_file_get_uri(f);
			ok = expand(u);
			if (!ok)
				printf("      could not open %s\n", at->str);
			g_free(u);
			g_object_unref(f);
		}
		g_strfreev(parts);
		g_string_free(at, TRUE);
		g_free(path);
		CHECK("the drive opens folder by folder down to the test's folder", ok);
	}
	CHECK("folders only, sorted, hidden ones left out",
	      kids_are(tree, "aaa,bbb,onlyhid"));
	char *aaa = uri_of("tree/aaa"), *bbb = uri_of("tree/bbb"),
	     *ccc = uri_of("tree/bbb/ccc"), *onlyhid = uri_of("tree/onlyhid"),
	     *hid = uri_of("tree/.hid"), *nnn = uri_of("tree/nnn"),
	     *zzz = uri_of("tree/zzz"), *zccc = uri_of("tree/zzz/ccc");
	CHECK("a folder holding a folder has an expander", has_expander(bbb));
	CHECK("an empty folder has none", !has_expander(aaa));
	CHECK("a folder holding only hidden folders has none", !has_expander(onlyhid));
	CHECK("opening rows opened no place", opens == 0);

	/* The place shown is selected where the tree shows it. */
	set_current(sb, tree);
	{
		char *sel = selected_id();
		CHECK("the place shown is selected in the tree",
		      sel && !strcmp(sel, tree));
		g_free(sel);
	}

	printf("\n[kept up to date]\n");
	mk("tree/nnn");
	CHECK("a folder made appears in its place",
	      kids_are(tree, "aaa,bbb,nnn,onlyhid"));
	{
		char *f = P("tree/new-file.txt");
		g_file_set_contents(f, "x", 1, NULL);
		g_free(f);
		spin(600);
		char *c = children(tree);
		CHECK("a file made does not", !strcmp(c, "aaa,bbb,nnn,onlyhid"));
		g_free(c);
	}
	rm_rf("tree/aaa");
	CHECK("a folder removed goes", kids_are(tree, "bbb,nnn,onlyhid"));
	{
		char *a = P("tree/bbb"), *b = P("tree/zzz");
		g_rename(a, b);
		g_free(a);
		g_free(b);
	}
	CHECK("a folder renamed moves to its new name's place",
	      kids_are(tree, "nnn,onlyhid,zzz"));
	CHECK("... still with its expander", has_expander(zzz));
	/* As when a folder is made in the place shown, on the right. */
	set_current(sb, onlyhid);
	mk("tree/onlyhid/visible");
	CHECK("the place shown gains a folder: its row gets an expander",
	      wait_for(c_has_expander, onlyhid, 5000));
	rm_rf("tree/onlyhid/visible");
	CHECK("... and loses it with its last folder",
	      wait_for(c_no_expander, onlyhid, 5000));
	CHECK("none of that opened a place", opens == 0);

	printf("\n[picking and closing]\n");
	{
		GtkTreePath *p = path_of(nnn);
		gtk_tree_selection_select_path(gtk_tree_view_get_selection(tv), p);
		gtk_tree_path_free(p);
		CHECK("picking a folder's row opens it",
		      opens == 1 && last_open && !strcmp(last_open, nnn));
		set_current(sb, nnn);
		char *sel = selected_id();
		CHECK("... and its row stays selected", sel && !strcmp(sel, nnn));
		g_free(sel);
	}
	/* The row of the place shown goes: GTK moves the cursor on, which
	 * must not open the next row. */
	rm_rf("tree/nnn");
	CHECK("the place shown removed: its row goes", kids_are(tree, "onlyhid,zzz"));
	CHECK("... and the next row is not opened", opens == 1);
	{
		char *sel = selected_id();
		CHECK("... nor selected", sel == NULL);
		g_free(sel);
	}

	CHECK("a folder opens below a folder", expand(zzz) && kids_are(zzz, "ccc"));
	set_current(sb, zccc);
	{
		char *sel = selected_id();
		CHECK("the place shown deep in the tree is selected",
		      sel && !strcmp(sel, zccc));
		g_free(sel);
	}
	int before = opens;
	collapse(tree);
	CHECK("closing the folder that holds the place shown opens nothing",
	      opens == before);
	CHECK("... the folder is closed, its expander kept",
	      !c_expanded(tree) && has_expander(tree));
	CHECK("... and what was below it is let go", !has_row(zzz));
	{
		char *sel = selected_id();
		CHECK("... the selection goes with it (the place is not shown)",
		      sel == NULL || strcmp(sel, tree) != 0);
		g_free(sel);
	}
	CHECK("opened again, it is read again", expand(tree) &&
						kids_are(tree, "onlyhid,zzz"));
	CHECK("... its folders closed", !c_expanded(zzz));

	printf("\n[hidden folders]\n");
	ex_settings_set_bool(ex_settings_get(), "show-hidden", TRUE);
	CHECK("shown: the hidden folder appears",
	      kids_are(tree, ".hid,onlyhid,zzz"));
	ex_settings_set_bool(ex_settings_get(), "show-hidden", FALSE);
	CHECK("hidden again: it goes", kids_are(tree, "onlyhid,zzz"));
	(void)hid;

	printf("\n[removed while open]\n");
	CHECK("a folder opened", expand(zzz) && kids_are(zzz, "ccc"));
	rm_rf("tree/zzz");
	CHECK("removed with all below it: its rows go", kids_are(tree, "onlyhid"));
	CHECK("nothing opened by it", opens == before);

	printf("\n[many changes at once]\n");
	for (int i = 0; i < 60; i++) {
		char *n = g_strdup_printf("tree/d%02d", i);
		mk(n);
		g_free(n);
		if (i % 7 == 0)
			spin(20);
	}
	for (int i = 0; i < 60; i += 2) {
		char *n = g_strdup_printf("tree/d%02d", i);
		rm_rf(n);
		g_free(n);
	}
	{
		GString *w = g_string_new(NULL);
		for (int i = 1; i < 60; i += 2)
			g_string_append_printf(w, "d%02d,", i);
		g_string_append(w, "onlyhid");
		CHECK("a burst of folders made and removed ends right",
		      kids_are(tree, w->str));
		g_string_free(w, TRUE);
	}

	printf("\n[destroyed while reading]\n");
	mk("tree/late");
	spin(320); /* the read starts, is out in its thread */
	gtk_widget_destroy(win);
	spin(1500);
	CHECK("the pane went while a reading was out: no harm", TRUE);

	printf("\n%d passed, %d failed\n", g_pass, g_fail);
	if (!g_fail) {
		char *rm[] = { "rm", "-rf", g_root, NULL };
		g_spawn_sync(NULL, rm, NULL, G_SPAWN_SEARCH_PATH, NULL, NULL, NULL,
			     NULL, NULL, NULL);
	}
	g_free(tree);
	g_free(aaa);
	g_free(bbb);
	g_free(ccc);
	g_free(onlyhid);
	g_free(hid);
	g_free(nnn);
	g_free(zzz);
	g_free(zccc);
	g_free(last_open);
	return g_fail ? 1 : 0;
}

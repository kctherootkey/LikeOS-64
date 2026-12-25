// LikeOS -- package programs: test of the Package Installer's window.
//
//   test-installer                          with the made-up service
//   test-installer --real ID PASSWORD       with likepkgd, which has no
//                                           package list yet
//
// Needs a display (host/likeos-packages/display.py makes one).
//
// Copyright (C) 2026 The LikeOS Project

#define main installer_main
#include "../src/pk-installer.c"
#undef main

#include "window.h"

#define FILEZILLA "org.filezilla-project.filezilla"

static void run_for(guint ms)
{
	gboolean over = FALSE;

	g_timeout_add(ms, too_long, &over);
	while (!over)
		g_main_context_iteration(NULL, TRUE);
}

/* More than a request can carry. */
static char *huge(void)
{
	return g_strnfill(60000, '%');
}

static void begin(const char *scenario)
{
	open_window(pk_backend_mock_new(scenario));
}

/* Asked for by name before a list was ever fetched, as from the menu. */
static void first_list(void)
{
	begin("new,fast");
	show_package(&app, FILEZILLA);
	UNTIL_BUT(on_page(&app, "page"), on_page(&app, "result"));
	g_assert_nonnull(button(app.win, "Install"));
	g_assert_cmpint(seen[PK_DO_REFRESH], ==, 1);
	g_assert_false(app.store->fetching);
	g_assert_cmpint(app.store->index_time, >, 0);
	close_window();

	/* Nor is the catalogue empty in between. */
	begin("new,fast");
	UNTIL(app.store->loaded);
	UNTIL_BUT(pk_store_find(app.store, FILEZILLA),
		  !strcmp(gtk_stack_get_visible_child_name(
				  GTK_STACK(app.panes)), "nothing"));
	close_window();

	/* It is really not there. */
	begin("new,fast");
	show_package(&app, "net.likeos.nothing");
	UNTIL(on_page(&app, "result"));
	g_assert_cmpint(seen[PK_DO_REFRESH], ==, 1);
	g_assert_false(app.store->fetching);
	close_window();
}

/* The list is fetched, and then the service does not tell it. */
static void find_text(GtkWidget *w, gpointer data)
{
	const char **text = data;

	if (GTK_IS_LABEL(w) && *text &&
	    !strcmp(gtk_label_get_text(GTK_LABEL(w)), *text))
		*text = NULL;
	else if (GTK_IS_CONTAINER(w))
		gtk_container_forall(GTK_CONTAINER(w), find_text, data);
}

static gboolean says(GtkWidget *in, const char *text)
{
	find_text(in, &text);
	return !text;
}

static void list_fails(void)
{
	begin("new,fast");
	/* The one at the start is on its way already. */
	fail(PK_DO_LIST, 0, 1000, LPC_ECLOSED);
	show_package(&app, FILEZILLA);
	UNTIL(on_page(&app, "result"));
	g_assert_false(app.store->fetching);
	run_for(100);
	g_assert_true(on_page(&app, "result"));
	g_assert_false(says(app.result, "This application is not in the list"));
	fail(-1, 0, 0, 0);
	press(app.win, "Try again");
	UNTIL_BUT(on_page(&app, "page"), on_page(&app, "result"));
	/* Nothing is left of the failure. */
	g_assert_false(app.store->fetch_failed);
	g_assert_false(gtk_widget_get_visible(app.notice));
	close_window();
}

static void try_again(void)
{
	begin("new,fast");
	fail(PK_DO_REFRESH, 0, 2, LP_ENETWORK);
	show_package(&app, FILEZILLA);
	UNTIL(on_page(&app, "result"));
	/* Without a list, nobody knows what is in it. */
	g_assert_false(says(app.result, "This application is not in the list"));
	/* It does not go on by itself. */
	run_for(100);
	g_assert_cmpint(seen[PK_DO_REFRESH], ==, 1);
	press(app.win, "Try again");
	UNTIL(on_page(&app, "result") && !app.store->fetching);
	run_for(100);
	g_assert_cmpint(seen[PK_DO_REFRESH], ==, 2);
	g_assert_true(on_page(&app, "result"));
	press(app.win, "Try again");
	UNTIL(on_page(&app, "page"));
	g_assert_cmpint(seen[PK_DO_REFRESH], ==, 3);
	/* The list is there and says so. */
	show_package(&app, "net.likeos.none");
	UNTIL(on_page(&app, "result"));
	g_assert_true(says(app.result, "This application is not in the list"));
	close_window();
}

static void password(void)
{
	char *text = huge();

	begin("fast");
	show_package(&app, FILEZILLA);
	UNTIL(on_page(&app, "page"));
	press(app.win, "Install");
	UNTIL(app.store->job && app.store->job->dialog);
	/* What is pasted by mistake is not sent whole. */
	gtk_entry_set_text(GTK_ENTRY(app.store->job->entry), text);
	g_assert_cmpint(gtk_entry_get_text_length(
				GTK_ENTRY(app.store->job->entry)), <=, 512);

	/* The request cannot be sent. */
	fail(PK_DO_AUTH, 0, 1, LP_EINVAL);
	give("likeos");
	UNTIL(on_page(&app, "result"));
	g_assert_null(app.store->job);
	/* It is said to be wrong before the call returns. */
	press(app.win, "Try again");
	UNTIL(on_page(&app, "page"));
	press(app.win, "Install");
	fail(PK_DO_AUTH, 0, 1, LPC_EDENIED);
	give("likeos");
	g_assert_true(gtk_widget_get_sensitive(app.store->job->entry));
	g_assert_cmpstr(gtk_entry_get_text(GTK_ENTRY(app.store->job->entry)),
			==, "");
	give("likeos");
	UNTIL(on_page(&app, "result"));
	g_assert_nonnull(button(app.win, "Open"));
	close_window();
	g_free(text);
}

/* Every request of an installation, failing at once. */
static void at_once(void)
{
	static const PkDo kinds[] = { PK_DO_PLAN, PK_DO_COMMIT, PK_DO_AUTH };

	for (guint i = 0; i < G_N_ELEMENTS(kinds); i++) {
		begin("fast");
		fail(kinds[i], 0, 1, LPC_ECLOSED);
		show_package(&app, FILEZILLA);
		UNTIL(on_page(&app, "page") && app.planned);
		if (kinds[i] == PK_DO_PLAN) {
			/* The button looks again. */
			press(app.win, "Install");
			UNTIL(app.plan);
		} else {
			press(app.win, "Install");
			if (kinds[i] == PK_DO_AUTH)
				give("likeos");
			UNTIL(on_page(&app, "result"));
			g_assert_null(app.store->job);
			press(app.win, "Try again");
			UNTIL(on_page(&app, "page"));
		}
		close_window();
	}
	/* The plan was old, and there is no new one. */
	begin("fast");
	show_package(&app, FILEZILLA);
	UNTIL(app.plan);
	fail(PK_DO_COMMIT, 0, 1, LP_ESTALE);
	press(app.win, "Install");
	give("likeos");
	UNTIL(on_page(&app, "result"));
	close_window();
}

static int with_service(const char *id, const char *right)
{
	char *text = huge();

	open_window(pk_backend_real_new());
	show_package(&app, id);
	UNTIL_BUT(on_page(&app, "page"), on_page(&app, "result"));
	press(app.win, "Install");
	UNTIL(app.store->job && app.store->job->dialog);
	gtk_entry_set_max_length(GTK_ENTRY(app.store->job->entry), 0);
	give(text);
	UNTIL(on_page(&app, "result"));
	press(app.win, "Try again");
	UNTIL(on_page(&app, "page"));
	press(app.win, "Install");
	give(right);
	UNTIL(on_page(&app, "result"));
	UNTIL(shown(&app) && shown(&app)->installed);
	close_window();
	g_free(text);
	g_print("passed\n");
	return 0;
}

int main(int argc, char **argv)
{
	gtk_init(&argc, &argv);
	if (argc == 4 && !strcmp(argv[1], "--real"))
		return with_service(argv[2], argv[3]);
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/installer/first-list", first_list);
	g_test_add_func("/installer/list-fails", list_fails);
	g_test_add_func("/installer/try-again", try_again);
	g_test_add_func("/installer/password", password);
	g_test_add_func("/installer/at-once", at_once);
	return g_test_run();
}

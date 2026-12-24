// LikeOS -- package programs: test of the Application Manager's window,
// with the made-up service.
//
// Needs a display (host/likeos-packages/display.py makes one).
//
// Copyright (C) 2026 The LikeOS Project

#define main manager_main
#include "../src/pk-manager.c"
#undef main

#include "window.h"

/* Every request of an update, failing at once: the window is ready for the
 * next try afterwards. */
static void at_once(void)
{
	static const PkDo kinds[] = { PK_DO_PLAN, PK_DO_COMMIT, PK_DO_AUTH };

	for (guint i = 0; i < G_N_ELEMENTS(kinds); i++) {
		open_window(pk_backend_mock_new("fast"));
		UNTIL(app.store->loaded && !app.store->fetching);
		fail(kinds[i], 0, 1, LP_EINVAL);
		start(&app, LPC_UPDATE, NULL, NULL);
		if (kinds[i] == PK_DO_AUTH)
			give("likeos");
		UNTIL(!app.store->job);
		g_assert_true(gtk_widget_get_sensitive(app.update_all));
		start(&app, LPC_UPDATE, NULL, NULL);
		give("likeos");
		UNTIL(!app.store->job);
		UNTIL(!pk_store_updates(app.store));
		close_window();
	}
}

/* What is asked before a removal cannot be found out. */
static void asking(void)
{
	open_window(pk_backend_mock_new("fast"));
	UNTIL(app.store->loaded && !app.store->fetching);
	fail(PK_DO_PLAN, 0, 1, LPC_ECLOSED);
	ask(&app, "org.likeos.hexchat", LPC_REMOVE);
	g_assert_null(app.asked_id);
	ask(&app, "org.likeos.hexchat", LPC_REMOVE);
	UNTIL(app.plan);
	close_window();
}

int main(int argc, char **argv)
{
	gtk_init(&argc, &argv);
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/manager/at-once", at_once);
	g_test_add_func("/manager/asking", asking);
	return g_test_run();
}

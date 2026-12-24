// LikeOS -- package programs: what the tests of the windows share.
//
// Included after the source of the program that is tested, whose window it
// looks at from the inside.  Requests can be made to fail, before the call
// that makes them has returned: so does a connection that cannot send.
//
// Copyright (C) 2026 The LikeOS Project

#ifndef PK_TEST_WINDOW_H
#define PK_TEST_WINDOW_H

#include <string.h>

static App app;
static const PkBackendClass *inner;
static int seen[PK_DO_REFRESH + 1];	/* requests made, by kind */
static int fail_kind = -1, fail_after, fail_times, fail_status;

/* The next `times' requests of a kind fail, after `after' that do not. */
static void fail(int kind, int after, int times, int status)
{
	fail_kind = kind;
	fail_after = after;
	fail_times = times;
	fail_status = status;
}

static void trap_start(PkBackend *b, PkRequest *rq)
{
	seen[rq->kind]++;
	if ((int)rq->kind == fail_kind && fail_after-- <= 0 &&
	    fail_times > 0) {
		fail_times--;
		pk_answer_status(b, rq->lane, fail_status, "made to fail");
		return;
	}
	inner->start(b, rq);
}

static void trap_cancel(PkBackend *b, PkLane lane)
{
	inner->cancel(b, lane);
}

static void trap_free(PkBackend *b)
{
	inner->free(b);
}

static const PkBackendClass trap_class = { trap_start, trap_cancel,
					   trap_free };

static void open_window(PkBackend *b)
{
	GError *err = NULL;

	memset(&app, 0, sizeof(app));
	memset(seen, 0, sizeof(seen));
	inner = b->cls;
	b->cls = &trap_class;
	app.app = gtk_application_new(APP_ID, G_APPLICATION_NON_UNIQUE);
	g_application_register(G_APPLICATION(app.app), NULL, &err);
	g_assert_no_error(err);
	window_new(&app, b);
	gtk_window_present(GTK_WINDOW(app.win));
}

static void close_window(void)
{
	fail(-1, 0, 0, 0);
	gtk_widget_destroy(app.win);
	g_assert_null(app.win);
	while (g_main_context_iteration(NULL, FALSE))
		;
	g_object_unref(app.app);
}

static gboolean too_long(gpointer data)
{
	*(gboolean *)data = TRUE;
	return G_SOURCE_REMOVE;
}

/* Until the condition holds; in every step before that, never must not. */
#define UNTIL_BUT(cond, never)                                       \
	do {                                                         \
		gboolean late_ = FALSE;                              \
		guint t_ = g_timeout_add_seconds(20, too_long, &late_); \
		while (!(cond)) {                                    \
			g_assert_false(never);                       \
			g_assert_false(late_);                       \
			g_main_context_iteration(NULL, TRUE);        \
		}                                                    \
		if (!late_)                                          \
			g_source_remove(t_);                         \
	} while (0)
#define UNTIL(cond) UNTIL_BUT(cond, FALSE)

typedef struct {
	const char *label;
	GtkWidget *found;
} Search;

static void look_at(GtkWidget *w, gpointer data)
{
	Search *s = data;

	if (GTK_IS_LABEL(w) && gtk_widget_get_mapped(w) &&
	    !strcmp(gtk_label_get_text(GTK_LABEL(w)), s->label))
		s->found = gtk_widget_get_ancestor(w, GTK_TYPE_BUTTON);
	if (!s->found && GTK_IS_CONTAINER(w))
		gtk_container_forall(GTK_CONTAINER(w), look_at, s);
}

/* The button that says so, where it can be seen; NULL: there is none. */
static GtkWidget *button(GtkWidget *in, const char *label)
{
	Search s = { label, NULL };

	look_at(in, &s);
	return s.found;
}

static void press(GtkWidget *in, const char *label)
{
	GtkWidget *b;

	UNTIL((b = button(in, label)) && gtk_widget_get_sensitive(b));
	gtk_button_clicked(GTK_BUTTON(b));
}

static void give(const char *password)
{
	PkJob *j;

	UNTIL((j = app.store->job) && j->dialog);
	gtk_entry_set_text(GTK_ENTRY(j->entry), password);
	press(j->dialog, "Continue");
}

#endif

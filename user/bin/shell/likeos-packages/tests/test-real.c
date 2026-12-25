// LikeOS -- package programs: test of the connections to the package service
// (pk-real.c) with a running likepkgd.
//
//   test-real FILE.lpkg PASSWORD
//
// host/likeos-packages/real.py starts the service with what the test
// expects, names it in LIKEPKG_TEST_SOCKET, and stops and starts it when it
// is told to on standard output.
//
// Copyright (C) 2026 The LikeOS Project

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "pk-backend.h"

#define EDIT "net.likeos.edit"
#define GTK "net.likeos.lib.gtk"
#define PAINT "net.likeos.paint"

typedef struct {
	PkBackend *b;
	int answers, status;
	char *message;
	struct lp_package_list packages;
	struct lp_strings needed_by;
	struct lpc_plan *plan;
	struct lpc_state state;
	int changed, index, lost, found, steps;
	gboolean cancel_soon;
} Seen;

static void done(PkBackend *b, struct lpc_result *r, gpointer data)
{
	Seen *s = data;

	(void)b;
	s->answers++;
	s->status = r->status;
	g_free(s->message);
	s->message = g_strdup(r->message);
	lp_package_list_free(&s->packages);
	s->packages = r->packages;
	memset(&r->packages, 0, sizeof(r->packages));
	lp_strings_free(&s->needed_by);
	s->needed_by = r->needed_by_names;
	memset(&r->needed_by_names, 0, sizeof(r->needed_by_names));
	s->state = r->state;
	if (r->plan) {
		lpc_plan_free(s->plan);
		s->plan = r->plan;
		r->plan = NULL;
	}
}

static void event(PkEvent e, gpointer data)
{
	Seen *s = data;

	s->changed += e == PK_EVENT_CHANGED;
	s->index += e == PK_EVENT_INDEX;
	s->lost += e == PK_EVENT_LOST;
	s->found += e == PK_EVENT_FOUND;
}

static void step(const struct lp_progress *p, gpointer data)
{
	Seen *s = data;

	(void)p;
	s->steps++;
	if (s->cancel_soon)
		pk_cancel(s->b, PK_LANE_WORK);
}

static gboolean too_long(gpointer data)
{
	g_printerr("nothing comes: %s\n", (const char *)data);
	abort();
	return G_SOURCE_REMOVE;
}

/* Until *n has become at least want. */
static void until(const int *n, int want, const char *what)
{
	guint t = g_timeout_add_seconds(30, too_long, (gpointer)what);

	while (*n < want)
		g_main_context_iteration(NULL, TRUE);
	g_source_remove(t);
}

static int answer(Seen *s, const char *what)
{
	until(&s->answers, s->answers + 1, what);
	return s->status;
}

static const struct lp_package *find(const Seen *s, const char *id)
{
	for (size_t i = 0; i < s->packages.n; i++)
		if (!strcmp(s->packages.v[i].id, id))
			return &s->packages.v[i];
	return NULL;
}

static int plan(Seen *s, enum lpc_operation op, const char *id)
{
	const char *ids[] = { id, NULL };

	pk_plan(s->b, op, ids, 0, done, s);
	return answer(s, "plan");
}

static int commit(Seen *s)
{
	pk_commit(s->b, s->plan, done, s);
	return answer(s, "commit");
}

static void tell(const char *what)
{
	puts(what);
	fflush(stdout);
}

int main(int argc, char **argv)
{
	Seen s = { 0 };
	PkHandlers h = { event, step, NULL, &s };
	int fd, n;

	g_assert_cmpint(argc, ==, 3);
	s.b = pk_backend_real_new();
	pk_backend_set_handlers(s.b, &h);

	/* Asked before the connection stands. */
	pk_list(s.b, LP_LIST_AVAILABLE, done, &s);
	pk_state(s.b, done, &s);
	until(&s.answers, 1, "list");
	g_assert_cmpint(s.status, ==, LP_OK);
	g_assert_nonnull(find(&s, EDIT));
	g_assert_nonnull(find(&s, PAINT));
	g_assert_null(find(&s, GTK));
	until(&s.answers, 2, "state");
	g_assert_cmpint(s.state.index_time, >, 0);
	g_assert_cmpint(s.state.authorized, ==, 0);

	/* The password, wrong and right, and what others hear. */
	g_assert_cmpint(plan(&s, LPC_INSTALL, EDIT), ==, LP_OK);
	g_assert_cmpint(s.plan->nops, ==, 2);
	g_assert_cmpint(commit(&s), ==, LPC_EAUTH);
	pk_auth(s.b, "no", done, &s);
	g_assert_cmpint(answer(&s, "auth"), ==, LPC_EDENIED);
	pk_auth(s.b, argv[2], done, &s);
	g_assert_cmpint(answer(&s, "auth"), ==, LP_OK);
	n = s.changed;
	g_assert_cmpint(commit(&s), ==, LP_OK);
	g_assert_cmpint(s.steps, >, 0);
	until(&s.changed, n + 1, "the event of a change");

	pk_info(s.b, GTK, done, &s);
	g_assert_cmpint(answer(&s, "info"), ==, LP_OK);
	g_assert_cmpint(s.needed_by.n, ==, 1);
	g_assert_cmpstr(s.needed_by.v[0], ==, "Edit");
	g_assert_cmpint(plan(&s, LPC_REMOVE, GTK), ==, LP_ENEEDED);
	g_assert_nonnull(strstr(s.message, "Edit"));

	/* A package file; the descriptor may go before the answer comes. */
	fd = open(argv[1], O_RDONLY | O_CLOEXEC);
	g_assert_cmpint(fd, >=, 0);
	pk_plan_file(s.b, fd, 0, done, &s);
	close(fd);
	g_assert_cmpint(answer(&s, "file"), ==, LP_OK);
	g_assert_nonnull(find(&s, PAINT));

	/* Cancelled at the first sign of progress, and done after all. */
	s.cancel_soon = TRUE;
	g_assert_cmpint(commit(&s), ==, LP_ECANCELLED);
	s.cancel_soon = FALSE;
	fd = open(argv[1], O_RDONLY | O_CLOEXEC);
	pk_plan_file(s.b, fd, 0, done, &s);
	close(fd);
	g_assert_cmpint(answer(&s, "file"), ==, LP_OK);
	g_assert_cmpint(commit(&s), ==, LP_OK);

	/* The list is fetched while something is looked up. */
	n = s.answers;
	pk_refresh(s.b, done, &s);
	pk_list(s.b, LP_LIST_INSTALLED, done, &s);
	until(&s.answers, n + 2, "refresh and list");
	pk_refresh(s.b, done, &s);
	g_assert_cmpint(answer(&s, "refresh"), ==, LP_OK);

	g_assert_cmpint(plan(&s, LPC_REMOVE, EDIT), ==, LP_OK);
	g_assert_cmpint(s.plan->nops, ==, 2);
	g_assert_cmpint(commit(&s), ==, LP_OK);

	/* The service ends and is there again. */
	n = s.found;
	tell("stop");
	until(&s.lost, 1, "the end of the service");
	g_assert_cmpint(plan(&s, LPC_REMOVE, PAINT), <, 0);
	g_assert_cmpint(plan(&s, LPC_REMOVE, PAINT), ==, LPC_ENOSERVICE);
	pk_list(s.b, LP_LIST_INSTALLED, done, &s);
	g_assert_cmpint(answer(&s, "list"), ==, LPC_ENOSERVICE);
	tell("start");
	until(&s.found, n + 1, "the service again");
	pk_list(s.b, LP_LIST_INSTALLED, done, &s);
	g_assert_cmpint(answer(&s, "list"), ==, LP_OK);
	g_assert_nonnull(find(&s, PAINT));
	g_assert_null(find(&s, EDIT));
	g_assert_cmpint(plan(&s, LPC_REMOVE, PAINT), ==, LP_OK);

	/* Gone with a request on its way. */
	pk_list(s.b, LP_LIST_INSTALLED, done, &s);
	pk_backend_free(s.b);
	lpc_plan_free(s.plan);
	lp_package_list_free(&s.packages);
	lp_strings_free(&s.needed_by);
	g_free(s.message);
	tell("passed");
	return 0;
}

// LikeOS -- package programs: test of the queue of requests (pk-backend.c)
// and of the made-up service (pk-mock.c) the pictures are made with.
//
// Copyright (C) 2026 The LikeOS Project

#include <fcntl.h>
#include <string.h>
#include <unistd.h>

#include "pk-text.h"
#include "pk-backend.h"

typedef struct {
	int answers, status;
	struct lp_package_list packages;
	struct lp_strings needed_by;
	struct lpc_plan *plan;
	gint64 index_time;
	int changed, index, lost, steps;
	gboolean cancel_soon;
	PkBackend *b;
} Seen;

static void done(PkBackend *b, struct lpc_result *r, gpointer data)
{
	Seen *s = data;

	s->answers++;
	s->status = r->status;
	lp_package_list_free(&s->packages);
	s->packages = r->packages;
	memset(&r->packages, 0, sizeof(r->packages));
	lp_strings_free(&s->needed_by);
	s->needed_by = r->needed_by_names;
	memset(&r->needed_by_names, 0, sizeof(r->needed_by_names));
	s->index_time = r->state.index_time;
	if (r->plan) {
		lpc_plan_free(s->plan);
		s->plan = r->plan;
		r->plan = NULL;
	}
	g_assert_nonnull(r->message);
}

static void event(PkEvent e, gpointer data)
{
	Seen *s = data;

	s->changed += e == PK_EVENT_CHANGED;
	s->index += e == PK_EVENT_INDEX;
	s->lost += e == PK_EVENT_LOST;
}

static void step(const struct lp_progress *p, gpointer data)
{
	Seen *s = data;

	s->steps++;
	if (s->cancel_soon)
		pk_cancel(s->b, PK_LANE_WORK);
}

static void begin(Seen *s, const char *scenario)
{
	PkHandlers h = { event, step, NULL, s };

	memset(s, 0, sizeof(*s));
	s->b = pk_backend_mock_new(scenario);
	pk_backend_set_handlers(s->b, &h);
}

static void end(Seen *s)
{
	pk_backend_free(s->b);
	lp_package_list_free(&s->packages);
	lp_strings_free(&s->needed_by);
	lpc_plan_free(s->plan);
}

static int wait_for(Seen *s, int answers)
{
	gint64 until = g_get_monotonic_time() + 20 * G_USEC_PER_SEC;

	while (s->answers < answers) {
		g_assert_cmpint(g_get_monotonic_time(), <, until);
		g_main_context_iteration(NULL, TRUE);
	}
	return s->status;
}

static const struct lp_package *find(Seen *s, const char *id)
{
	for (size_t i = 0; i < s->packages.n; i++)
		if (!strcmp(s->packages.v[i].id, id))
			return &s->packages.v[i];
	return NULL;
}

static int list(Seen *s)
{
	pk_list(s->b, LP_LIST_INSTALLED | LP_LIST_AVAILABLE |
		      LP_LIST_LIBRARIES, done, s);
	return wait_for(s, s->answers + 1);
}

static int plan(Seen *s, enum lpc_operation op, const char *id)
{
	const char *ids[] = { id, NULL };

	pk_plan(s->b, op, ids, 0, done, s);
	return wait_for(s, s->answers + 1);
}

static int commit(Seen *s)
{
	pk_commit(s->b, s->plan, done, s);
	return wait_for(s, s->answers + 1);
}

static int auth(Seen *s, const char *password)
{
	pk_auth(s->b, password, done, s);
	return wait_for(s, s->answers + 1);
}

static void lists(void)
{
	Seen s;
	guint apps = 0;

	begin(&s, "fast");
	g_assert_cmpint(list(&s), ==, LP_OK);
	for (size_t i = 0; i < s.packages.n; i++)
		apps += pk_is_application(&s.packages.v[i]);
	g_assert_cmpuint(apps, ==, 8);
	g_assert_cmpint(pk_package_state(find(&s, "org.filezilla-project.filezilla")), ==,
			PK_CAN_INSTALL);
	g_assert_cmpint(pk_package_state(find(&s, "io.github.hexchat")), ==,
			PK_CAN_UPDATE);
	pk_info(s.b, "org.gtk.gtk2", done, &s);
	g_assert_cmpint(wait_for(&s, 2), ==, LP_OK);
	g_assert_cmpuint(s.needed_by.n, ==, 1);
	g_assert_cmpstr(s.needed_by.v[0], ==, "HexChat");
	pk_info(s.b, "net.likeos.nothing", done, &s);
	g_assert_cmpint(wait_for(&s, 3), ==, LP_ENOTFOUND);
	end(&s);
}

static void install(void)
{
	Seen s;

	begin(&s, "fast");
	g_assert_cmpint(plan(&s, LPC_INSTALL, "org.filezilla-project.filezilla"), ==,
			LP_OK);
	/* wxWidgets, libfilezilla, fzssh, Argon2 and the program, last. */
	g_assert_cmpuint(s.plan->nops, ==, 5);
	g_assert_cmpstr(s.plan->ops[4].id, ==, "org.filezilla-project.filezilla");
	g_assert_cmpint(s.plan->ops[0].automatic, ==, 1);
	g_assert_cmpint(commit(&s), ==, LPC_EAUTH);
	g_assert_cmpint(auth(&s, "wrong"), ==, LPC_EDENIED);
	g_assert_cmpint(commit(&s), ==, LPC_EAUTH);
	g_assert_cmpint(auth(&s, "likeos"), ==, LP_OK);
	g_assert_cmpint(commit(&s), ==, LP_OK);
	g_assert_cmpint(s.changed, ==, 1);
	g_assert_cmpint(s.steps, >, 10);
	list(&s);
	g_assert_true(find(&s, "org.filezilla-project.filezilla")->installed);
	g_assert_true(find(&s, "io.github.p-h-c.argon2")->installed);

	/* And away again, with everything only it needs. */
	g_assert_cmpint(plan(&s, LPC_REMOVE, "org.filezilla-project.filezilla"), ==,
			LP_OK);
	g_assert_cmpuint(s.plan->nops, ==, 5);
	/* No password within five minutes. */
	g_assert_cmpint(commit(&s), ==, LP_OK);
	list(&s);
	g_assert_false(find(&s, "org.wxwidgets.wxwidgets-3.2")->installed);
	end(&s);
}

static void update(void)
{
	Seen s;

	begin(&s, "fast,running");
	auth(&s, "likeos");
	pk_plan(s.b, LPC_UPDATE, NULL, 0, done, &s);
	g_assert_cmpint(wait_for(&s, 2), ==, LP_OK);
	g_assert_cmpuint(s.plan->nops, ==, 2);
	g_assert_cmpint(commit(&s), ==, LP_EBUSY);
	g_assert_cmpint(commit(&s), ==, LP_OK);
	list(&s);
	g_assert_cmpstr(find(&s, "io.github.hexchat")->previous_version, ==,
			"2.16.2-1");
	g_assert_cmpint(plan(&s, LPC_ROLLBACK, "io.github.hexchat"), ==,
			LP_OK);
	g_assert_cmpint(commit(&s), ==, LP_OK);
	list(&s);
	g_assert_true(find(&s, "io.github.hexchat")->update);
	end(&s);
}

static void kept(void)
{
	Seen s;

	begin(&s, "fast");
	g_assert_cmpint(plan(&s, LPC_REMOVE, "org.claws-mail.claws-mail"), ==,
			LP_OK);
	/* startup-notification stays because of the terminal's library. */
	g_assert_cmpuint(s.plan->nkept, ==, 1);
	g_assert_cmpstr(s.plan->kept[0].id, ==,
			"org.freedesktop.startup-notification");
	g_assert_cmpuint(s.plan->kept[0].needed_by->n, ==, 1);
	end(&s);
}

static void troubles(void)
{
	Seen s;

	begin(&s, "fast,baddownload,offline");
	auth(&s, "likeos");
	plan(&s, LPC_INSTALL, "org.xfce.mousepad");
	g_assert_cmpint(commit(&s), ==, LP_ENETWORK);
	pk_refresh(s.b, done, &s);
	g_assert_cmpint(wait_for(&s, 4), ==, LP_ENETWORK);
	end(&s);

	begin(&s, "fast,nospace");
	g_assert_cmpint(plan(&s, LPC_INSTALL, "org.xfce.mousepad"), ==,
			LP_ESPACE);
	end(&s);

	begin(&s, "fast,noservice");
	g_assert_cmpint(list(&s), ==, LPC_ENOSERVICE);
	g_assert_cmpint(list(&s), ==, LPC_ENOSERVICE);
	/* Told once. */
	g_assert_cmpint(s.lost, ==, 1);
	end(&s);

	begin(&s, "fast,nolist");
	list(&s);
	g_assert_null(find(&s, "org.filezilla-project.filezilla"));
	g_assert_nonnull(find(&s, "io.github.hexchat"));
	end(&s);

	begin(&s, "fast,uptodate");
	pk_plan(s.b, LPC_UPDATE, NULL, 0, done, &s);
	g_assert_cmpint(wait_for(&s, 1), ==, LP_ENOTHING);
	end(&s);
}

static void cancelling(void)
{
	Seen s;

	begin(&s, "fast");
	auth(&s, "likeos");
	plan(&s, LPC_INSTALL, "org.xfce.mousepad");
	s.cancel_soon = TRUE;
	g_assert_cmpint(commit(&s), ==, LP_ECANCELLED);
	g_assert_cmpint(s.changed, ==, 0);
	/* Nothing is running: no effect on what comes next. */
	s.cancel_soon = FALSE;
	pk_cancel(s.b, PK_LANE_WORK);
	g_assert_cmpint(commit(&s), ==, LP_OK);
	end(&s);
}

static void queue(void)
{
	Seen s, other = { 0 };
	const char *ids[] = { "org.xfce.mousepad", NULL };

	begin(&s, "fast");
	/* Several at once: one after the other, every one is answered. */
	for (int i = 0; i < 5; i++)
		pk_state(s.b, done, &s);
	pk_plan(s.b, LPC_INSTALL, ids, 0, done, &s);
	g_assert_cmpint(wait_for(&s, 6), ==, LP_OK);

	/* Who has gone gets nothing, neither from the running request nor
	 * from the waiting ones, and holds nobody up. */
	pk_state(s.b, done, &other);
	pk_state(s.b, done, &other);
	pk_state(s.b, done, &s);
	pk_forget(s.b, &other);
	wait_for(&s, 7);
	g_assert_cmpint(other.answers, ==, 0);

	/* The end in the middle of everything. */
	pk_state(s.b, done, &s);
	pk_state(s.b, done, &s);
	pk_auth(s.b, "likeos", done, &s);
	pk_refresh(s.b, done, &s);
	end(&s);
	g_assert_cmpint(s.answers, ==, 7);
}

static void file(void)
{
	Seen s;
	char *path;
	GError *err = NULL;
	int fd = g_file_open_tmp("pk-test-XXXXXX", &path, &err);

	g_assert_no_error(err);
	begin(&s, "fast");
	pk_plan_file(s.b, fd, 0, done, &s);
	g_assert_cmpint(wait_for(&s, 1), ==, LP_EFORMAT);
	g_assert_cmpint(pwrite(fd, "PK\3\4", 4, 0), ==, 4);
	pk_plan_file(s.b, fd, 0, done, &s);
	/* The request has its own descriptor. */
	close(fd);
	g_assert_cmpint(wait_for(&s, 2), ==, LP_OK);
	g_assert_cmpuint(s.packages.n, ==, 1);
	g_assert_cmpstr(s.packages.v[0].id, ==, "org.filezilla-project.filezilla");
	unlink(path);
	g_free(path);
	end(&s);
}

int main(int argc, char **argv)
{
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/mock/lists", lists);
	g_test_add_func("/mock/install", install);
	g_test_add_func("/mock/update", update);
	g_test_add_func("/mock/kept", kept);
	g_test_add_func("/mock/troubles", troubles);
	g_test_add_func("/mock/cancelling", cancelling);
	g_test_add_func("/mock/queue", queue);
	g_test_add_func("/mock/file", file);
	return g_test_run();
}

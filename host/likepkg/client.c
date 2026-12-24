/*
 * client.c - the client library of the package service, used the way
 * programs use it
 *
 *	client all TOOL BAD	every function, waiting and not waiting,
 *				against a service whose repository offers
 *				Edit (needs Gtk) and Paint; TOOL is a package
 *				file, BAD one that cannot be installed
 *	client endure N		N connections to something that answers
 *				nonsense: every call returns, and in order
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "likepkg/client.h"

#define NEED(c) do { if (!(c)) die(__LINE__, #c); } while (0)

static lpc_client *g_c;

static void die(int line, const char *what)
{
	printf("client.c:%d: %s (%s)\n", line, what,
	       g_c ? lpc_errmsg(g_c) : "");
	exit(1);
}

struct seen {
	int progress, changed, index, cancel_at, asked;
	enum lp_phase last;
};

static void on_progress(void *data, const struct lp_progress *p)
{
	struct seen *s = data;

	NEED(p->id && p->name && (!p->total || p->done <= p->total));
	s->progress++;
	s->last = p->phase;
}

static void on_event(void *data, enum lpc_event e)
{
	struct seen *s = data;

	s->changed += e == LPC_EVENT_CHANGED;
	s->index += e == LPC_EVENT_INDEX;
}

static int on_cancel(void *data)
{
	struct seen *s = data;

	s->asked++;
	return s->cancel_at && s->asked >= s->cancel_at;
}

static const struct lp_package *find(const struct lp_package_list *l,
				     const char *id)
{
	for (size_t i = 0; i < l->n; i++)
		if (!strcmp(l->v[i].id, id))
			return &l->v[i];
	return NULL;
}

/* --- waiting --------------------------------------------------------------------- */

static void waiting(const char *tool, const char *bad)
{
	static const char *const edit[] = { "org.likeos.edit" };
	static const char *const gtk[] = { "org.likeos.lib.gtk" };
	static const char *const both[] = { "org.likeos.edit",
					    "org.likeos.tool" };
	const struct lp_package *q;
	struct lp_package_list l;
	struct lp_strings a, b;
	struct seen seen = { 0 };
	struct lpc_handlers h = { on_progress, NULL, on_event, on_cancel,
				  &seen };
	struct lpc_state st;
	struct lp_package p;
	struct lpc_plan *plan, *other;
	lpc_client *c;
	int fd;

	NEED(!lpc_open(&c));
	g_c = c;
	lpc_set_handlers(c, &h);
	NEED(!lpc_errmsg(c)[0]);
	NEED(!lpc_subscribe(c));

	NEED(!lpc_list(c, NULL, LP_LIST_AVAILABLE | LP_LIST_LIBRARIES, &l));
	NEED(l.n == 3);
	q = find(&l, "org.likeos.edit");
	NEED(q && q->kind == LP_APPLICATION && !q->installed && q->available &&
	     !strcmp(q->category, "Office") && q->ndeps == 1 &&
	     !strcmp(q->deps[0].name, "org.likeos.lib.gtk") &&
	     !q->deps[0].constraint[0] && !q->installed_version[0]);
	NEED(find(&l, "org.likeos.lib.gtk")->kind == LP_LIBRARY);
	lp_package_list_free(&l);
	NEED(!lpc_list(c, "% =\n", LP_LIST_AVAILABLE, &l) && !l.n);
	lp_package_list_free(&l);
	NEED(lpc_list(c, NULL, 0, &l) == LPC_EPROTO && !l.n && !l.v);
	NEED(!lpc_list(c, NULL, LP_LIST_INSTALLED | LP_LIST_SYSTEM, &l));
	NEED(l.n == 1 && l.v[0].kind == LP_SYSTEM);
	lp_package_list_free(&l);

	NEED(lpc_info(c, "org.likeos.none", &p, &a, &b) == LP_ENOTFOUND);
	NEED(lpc_errmsg(c)[0] && !p.id && !a.n && !b.n);
	NEED(lpc_files(c, "org.likeos.edit", &a) == LP_ENOTFOUND && !a.n);
	NEED(lpc_plan(c, LPC_INSTALL, NULL, 0, 0, &plan) == LPC_EPROTO &&
	     !plan);
	NEED(!lpc_get_state(c, &st));
	NEED(!st.busy && !st.authorized && st.index_time > 1600000000);

	NEED(!lpc_plan(c, LPC_INSTALL, edit, 1, 0, &plan));
	NEED(plan->nops == 2 && !plan->nkept && plan->number &&
	     plan->download_size > 0 && plan->size_change > 0);
	NEED(plan->ops[0].kind == LP_OP_INSTALL && plan->ops[0].id[0] &&
	     !strcmp(plan->ops[0].version + 0, plan->ops[0].version) &&
	     !plan->ops[0].old_version[0]);
	NEED(lpc_commit(c, plan) == LPC_EAUTH);
	NEED(lpc_auth(c, "no") == LPC_EDENIED);
	NEED(lpc_auth(c, getenv("LIKEPKGD_TEST_PASSWORD")) == LP_OK);
	NEED(!lpc_errmsg(c)[0]);
	NEED(!lpc_get_state(c, &st) && st.authorized > 290);
	NEED(!lpc_commit(c, plan));
	NEED(seen.progress > 3 && seen.last >= LP_PHASE_COMMIT);
	NEED(lpc_commit(c, plan) == LP_ESTALE);
	lpc_plan_free(plan);

	NEED(!lpc_info(c, gtk[0], &p, &a, &b));
	NEED(p.installed && !p.is_explicit && p.install_date > 1600000000);
	NEED(a.n == 1 && !strcmp(a.v[0], edit[0]));
	NEED(b.n == 1 && !strcmp(b.v[0], "Edit"));
	lp_package_free(&p);
	lp_strings_free(&a);
	lp_strings_free(&b);
	NEED(!lpc_info(c, gtk[0], &p, NULL, NULL));
	lp_package_free(&p);
	NEED(!lpc_files(c, edit[0], &a) && a.n >= 1 && a.v[0][0] == '/');
	lp_strings_free(&a);
	NEED(lpc_plan(c, LPC_REMOVE, gtk, 1, 0, &plan) == LP_ENEEDED);
	NEED(strstr(lpc_errmsg(c), "Edit"));
	NEED(lpc_plan(c, LPC_UPDATE, NULL, 0, 0, &plan) == LP_ENOTHING);
	NEED(lpc_plan(c, LPC_AUTOREMOVE, NULL, 0, 0, &plan) == LP_ENOTHING);
	NEED(lpc_plan(c, LPC_REMOVE, edit, 1, LP_FORCE_RUNNING, &plan) ==
	     LP_EPERM);

	fd = open(tool, O_RDONLY | O_CLOEXEC);
	NEED(!lpc_plan_file(c, fd, 0, &p, &plan));
	NEED(!close(fd));
	NEED(!strcmp(p.id, "org.likeos.tool") && plan->nops == 1);
	NEED(!lpc_commit(c, plan));
	lp_package_free(&p);
	lpc_plan_free(plan);
	fd = open(bad, O_RDONLY | O_CLOEXEC);
	NEED(lpc_plan_file(c, fd, LP_REINSTALL, &p, &plan) == LP_EDEPENDS);
	NEED(!plan && !strcmp(p.id, "org.likeos.tool"));
	lp_package_free(&p);
	NEED(lpc_plan_file(c, fd, 0, NULL, &plan) == LP_ENOTHING);
	close(fd);
	NEED(lpc_plan_file(c, -1, 0, &p, &plan) == LP_EINVAL && !p.id);

	/* Cancelled at the first chance; whole in any case. */
	NEED(!lpc_plan(c, LPC_REMOVE, both, 2, LP_KEEP_DEPENDENCIES, &plan));
	NEED(plan->nops == 2 && plan->ops[0].kind == LP_OP_REMOVE);
	seen.asked = 0;
	seen.cancel_at = 1;
	fd = lpc_commit(c, plan);
	NEED(fd == LP_OK || fd == LP_ECANCELLED);
	seen.cancel_at = 0;
	if (fd)
		NEED(!lpc_commit(c, plan));
	lpc_plan_free(plan);
	NEED(!lpc_plan(c, LPC_INSTALL, edit, 1, 0, &plan));
	NEED(!lpc_plan(c, LPC_AUTOREMOVE, NULL, 0, 0, &other));
	NEED(lpc_commit(c, plan) == LP_ESTALE);
	lpc_plan_free(plan);
	NEED(!lpc_commit(c, other));
	lpc_plan_free(other);
	NEED(!lpc_list(c, NULL, LP_LIST_INSTALLED | LP_LIST_LIBRARIES, &l) &&
	     !l.n);
	lp_package_list_free(&l);

	NEED(!lpc_refresh(c));
	while (!seen.index || !seen.changed) {
		struct pollfd pf = { lpc_fd(c), lpc_poll_events(c), 0 };

		NEED(poll(&pf, 1, 10000) == 1);
		NEED(!lpc_process(c));
	}
	NEED(strlen(lpc_strerror(LPC_EPROTO)) && strlen(lpc_strerror(-55)) &&
	     !strcmp(lpc_strerror(LP_ENEEDED), lp_strerror(LP_ENEEDED)));
	lpc_close(c);
	g_c = NULL;
	lpc_close(NULL);
	lpc_plan_free(NULL);
}

/* --- not waiting --------------------------------------------------------------------- */

struct story {
	int step, over, close_inside;
	struct lp_package_list kept;
	struct lpc_plan *plan;
};

static void loop(lpc_client *c, struct story *s)
{
	while (!s->over) {
		struct pollfd pf = { lpc_fd(c), lpc_poll_events(c), 0 };

		NEED(poll(&pf, 1, 10000) == 1);
		if (lpc_process(c) && !s->over)
			die(__LINE__, "ended early");
	}
}

/* One answer leads to the next request. */
static void next(lpc_client *c, struct lpc_result *r, void *data)
{
	static const char *const paint[] = { "org.likeos.paint" };
	struct story *s = data;
	int fd = -1;

	NEED(!lpc_is_running(c));
	switch (s->step++) {
	case 0:
		NEED(!r->status && r->packages.n == 2 && !r->message[0]);
		s->kept = r->packages;		/* taken away */
		memset(&r->packages, 0, sizeof(r->packages));
		NEED(!lpc_start_info(c, "org.likeos.none", next, s));
		NEED(lpc_is_running(c));
		NEED(lpc_start_info(c, "org.likeos.none", next, s) ==
		     LPC_EBUSYNOW);
		break;
	case 1:
		NEED(r->status == LP_ENOTFOUND && r->message[0]);
		NEED(!lpc_start_plan(c, LPC_INSTALL, paint, 1, 0, next, s));
		NEED(r->message[0]);
		break;
	case 2:
		NEED(!r->status && r->plan->nops == 1);
		s->plan = r->plan;
		r->plan = NULL;
		NEED(!lpc_start_auth(c, getenv("LIKEPKGD_TEST_PASSWORD"),
				     next, s));
		break;
	case 3:
		NEED(!r->status && r->state.authorized == 300);
		NEED(!lpc_start_commit(c, s->plan, next, s));
		break;
	case 4:
		NEED(!r->status);
		lpc_plan_free(s->plan);
		NEED(!lpc_start_files(c, "org.likeos.paint", next, s));
		lpc_cancel(c);		/* cannot be: does nothing */
		break;
	case 5:
		NEED(!r->status && r->files.n);
		NEED(!lpc_start_refresh(c, next, s));
		lpc_cancel(c);
		lpc_cancel(c);
		break;
	case 6:
		NEED(r->status == LP_ECANCELLED ||
		     (!r->status && r->state.index_time > 1600000000));
		NEED(lpc_start_plan_file(c, fd, 0, next, s) == LP_EINVAL);
		NEED(!lpc_start_get_state(c, next, s));
		break;
	case 7:
		NEED(!r->status && !r->state.busy);
		NEED(!lpc_start_plan(c, LPC_REMOVE, paint, 1, 0, next, s));
		break;
	default:
		NEED(!r->status && r->plan->ops[0].kind == LP_OP_REMOVE);
		s->over = 1;
		if (s->close_inside)
			lpc_close(c);
		break;
	}
}

static void never(lpc_client *c, struct lpc_result *r, void *data)
{
	(void)c;
	(void)r;
	(void)data;
	die(__LINE__, "called after the end");
}

static void not_waiting(void)
{
	static const char *const paint[] = { "org.likeos.paint" };
	struct lpc_plan *plan;
	lpc_client *c;

	for (int inside = 0; inside < 2; inside++) {
		struct story s = { .close_inside = inside };

		NEED(!lpc_open(&c));
		g_c = inside ? NULL : c;
		NEED(!lpc_start_list(c, NULL, LP_LIST_AVAILABLE, next, &s));
		loop(c, &s);
		lp_package_list_free(&s.kept);
		if (inside)
			break;
		lpc_close(c);
		g_c = NULL;
		/* As it was. */
		NEED(!lpc_open(&c));
		NEED(!lpc_plan(c, LPC_REMOVE, paint, 1, 0, &plan));
		NEED(!lpc_commit(c, plan));
		lpc_plan_free(plan);
		lpc_close(c);
	}
	/* Closed while something runs. */
	NEED(!lpc_open(&c));
	NEED(!lpc_start_list(c, NULL, LP_LIST_AVAILABLE, never, NULL));
	lpc_close(c);
}

/* --- nonsense ---------------------------------------------------------------------------- */

static int g_answers;

static void count(lpc_client *c, struct lpc_result *r, void *data)
{
	(void)c;
	(void)data;
	NEED(r->message && (!r->status || r->message[0]));
	NEED(!r->status || !r->plan);
	for (size_t i = 0; i < r->packages.n; i++)
		NEED(r->packages.v[i].id && r->packages.v[i].icon);
	g_answers++;
}

static void endure(int n)
{
	static const char *const ids[] = { "a", "b" };
	struct seen seen = { 0 };
	struct lpc_handlers h = { NULL, NULL, on_event, on_cancel, &seen };
	struct lp_package_list l;
	struct lp_package p;
	struct lpc_plan *plan;
	struct lpc_state st;
	int fd = open("/dev/null", O_RDONLY | O_CLOEXEC), good = 0;

	while (n--) {
		lpc_client *c;

		if (lpc_open(&c))
			continue;
		lpc_set_handlers(c, &h);
		good++;
		for (int i = 0; i < 40 && lpc_fd(c) >= 0; i++) {
			int started = 1;

			switch (i % 8) {
			case 0:
				lpc_list(c, "x", LP_LIST_INSTALLED, &l);
				lp_package_list_free(&l);
				break;
			case 1:
				lpc_info(c, "a", &p, NULL, NULL);
				lp_package_free(&p);
				break;
			case 2:
				if (!lpc_plan(c, LPC_INSTALL, ids, 2, 0,
					      &plan))
					lpc_commit(c, plan);
				lpc_plan_free(plan);
				break;
			case 3:
				lpc_plan_file(c, fd, 0, &p, &plan);
				lp_package_free(&p);
				lpc_plan_free(plan);
				break;
			case 4:
				lpc_get_state(c, &st);
				break;
			case 5:
				started = lpc_start_refresh(c, count, NULL);
				break;
			case 6:
				started = lpc_start_files(c, "a", count, NULL);
				break;
			default:
				lpc_auth(c, "b");
				break;
			}
			g_answers = 0;
			while (!started && lpc_is_running(c)) {
				struct pollfd pf = { lpc_fd(c),
						     lpc_poll_events(c), 0 };

				NEED(poll(&pf, 1, 10000) == 1);
				lpc_cancel(c);
				lpc_process(c);
			}
		}
		NEED(lpc_errmsg(c));
		lpc_close(c);
	}
	close(fd);
	printf("%d of them greeted\n", good);
	NEED(good > 20);
}

int main(int argc, char **argv)
{
	if (argc == 3 && !strcmp(argv[1], "endure")) {
		endure(atoi(argv[2]));
	} else if (argc == 4 && !strcmp(argv[1], "all")) {
		waiting(argv[2], argv[3]);
		not_waiting();
	} else {
		return 2;
	}
	puts("client: passed");
	return 0;
}

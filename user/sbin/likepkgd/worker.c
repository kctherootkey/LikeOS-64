/*
 * worker.c - one request, carried out by the package engine (likepkgd)
 *
 * Runs in a process of its own (likepkgd.h says why).  Everything that is
 * written goes to the client as it is.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "likepkgd.h"

static int g_fd;		/* to the service */
static int g_changing;		/* a plan is being carried out */
static volatile sig_atomic_t g_term;
static char g_buf[LPP_LINE_MAX];

/* --- output ---------------------------------------------------------------------- */

/* Write a line.  One that may be left out is, when the service has not
 * taken the ones before it yet. */
static void put(struct lpp_line *l, int optional)
{
	long n = lpp_end(l), done = 0;

	if (n < 0) {
		log_msg(LOG_ERR, "a line is too long");
		return;
	}
	while (done < n) {
		ssize_t w = send(g_fd, l->buf + done, (size_t)(n - done),
				 MSG_NOSIGNAL |
				 (optional && !done ? MSG_DONTWAIT : 0));

		if (w > 0) {
			done += w;
			continue;
		}
		if (w < 0 && errno == EINTR)
			continue;
		if (optional && !done)
			return;
		/* The service is gone.  Whatever changes the system goes on. */
		if (!g_changing)
			exit(1);
		return;
	}
}

static void put_ok(void)
{
	struct lpp_line l;

	lpp_begin(&l, g_buf, "OK");
	put(&l, 0);
}

static void put_err(int status, const char *text)
{
	struct lpp_line l;

	lpp_begin(&l, g_buf, "ERR");
	lpp_word(&l, lp_status_name(status));
	lpp_enc(&l, text[0] ? text : lp_strerror(status));
	put(&l, 0);
}

static void on_warning(void *data, const char *text)
{
	struct lpp_line l;

	(void)data;
	lpp_begin(&l, g_buf, "WARNING");
	lpp_kv(&l, "text", text);
	put(&l, g_changing);
}

/* A text of at most max bytes, cut between two characters. */
static void kv_cut(struct lpp_line *l, const char *key, const char *s,
		   size_t max)
{
	size_t n = strlen(s);
	char *t;

	if (n <= max) {
		lpp_kv(l, key, s);
		return;
	}
	for (n = max; n && ((unsigned char)s[n] & 0xc0) == 0x80;)
		n--;
	t = strndup(s, n);
	lpp_kv(l, key, t ? t : "");
	free(t);
}

static void put_deps(const char *word, const char *id,
		     const struct lp_dependency *v, size_t n)
{
	for (size_t i = 0; i < n; i++) {
		struct lpp_line l;

		lpp_begin(&l, g_buf, word);
		lpp_kv(&l, "id", id);
		lpp_kv(&l, "name", v[i].name);
		lpp_kv(&l, "version", v[i].constraint);
		put(&l, 0);
	}
}

static void put_package(const struct lp_package *p)
{
	/* A description may be longer than a line can be. */
	static const size_t cuts[] = { SIZE_MAX, 16384, 4096, 512 };
	static const char *const kinds[] = { "application", "library",
					     "system" };
	struct lpp_line l;

	for (size_t i = 0; i < sizeof(cuts) / sizeof(cuts[0]); i++) {
		size_t max = cuts[i];

		lpp_begin(&l, g_buf, "PACKAGE");
		lpp_kv(&l, "id", p->id);
		lpp_kv(&l, "name", p->name);
		lpp_kv(&l, "version", p->version);
		lpp_kv(&l, "architecture", p->architecture);
		lpp_kv(&l, "kind", kinds[p->kind]);
		kv_cut(&l, "publisher", p->publisher, max);
		kv_cut(&l, "summary", p->summary, max);
		kv_cut(&l, "description", p->description, max);
		lpp_kv(&l, "category", p->category);
		kv_cut(&l, "homepage", p->homepage, max);
		kv_cut(&l, "license", p->license, max);
		lpp_kv(&l, "entrypoint", p->entrypoint);
		lpp_kv(&l, "desktop_entry", p->desktop_entry);
		lpp_kv(&l, "icon", p->icon);
		lpp_kv_u64(&l, "installed_size", p->installed_size);
		lpp_kv_u64(&l, "installed", !!p->installed);
		lpp_kv_u64(&l, "is_explicit", !!p->is_explicit);
		lpp_kv(&l, "installed_version", p->installed_version);
		lpp_kv(&l, "previous_version", p->previous_version);
		lpp_kv_i64(&l, "install_date", p->install_date);
		lpp_kv_u64(&l, "available", !!p->available);
		lpp_kv(&l, "available_version", p->available_version);
		lpp_kv_u64(&l, "download_size", p->download_size);
		lpp_kv_u64(&l, "update", !!p->update);
		lpp_kv(&l, "icon_file", p->icon_file);
		lpp_kv(&l, "icon_cde_file", p->icon_cde_file);
		lpp_kv(&l, "screenshot_file", p->screenshot_file);
		if (!l.overflow)
			break;
	}
	put(&l, 0);
	put_deps("DEP", p->id, p->deps, p->ndeps);
	put_deps("PROVIDES", p->id, p->provides, p->nprovides);
}

/* --- questions ----------------------------------------------------------------------- */

static int query_info(lp_ctx *lp, const char *id)
{
	struct lp_strings by = { 0 };
	struct lp_package p, q;
	int r = lp_info(lp, id, &p);

	if (r)
		return r;
	if (p.installed && p.kind != LP_SYSTEM)
		r = lp_required_by(lp, id, &by);
	if (!r)
		put_package(&p);
	lp_package_free(&p);
	for (size_t i = 0; i < by.n && !r; i++) {
		struct lpp_line l;

		r = lp_info(lp, by.v[i], &q);
		if (r)
			break;
		lpp_begin(&l, g_buf, "NEEDEDBY");
		lpp_kv(&l, "id", q.id);
		lpp_kv(&l, "name", q.name);
		put(&l, 0);
		lp_package_free(&q);
	}
	lp_strings_free(&by);
	return r;
}

static int query(lp_ctx *lp, const struct request *rq)
{
	struct lp_package_list list = { 0 };
	struct lp_strings files = { 0 };
	int r;

	switch (rq->verb) {
	case V_LIST:
	case V_SEARCH:
		r = rq->verb == V_LIST ? lp_list(lp, rq->what, &list) :
				lp_search(lp, rq->text, rq->what, &list);
		for (size_t i = 0; !r && i < list.n; i++)
			put_package(&list.v[i]);
		lp_package_list_free(&list);
		return r;
	case V_INFO:
		return query_info(lp, rq->id);
	default:
		r = lp_files(lp, rq->id, &files);
		for (size_t i = 0; !r && i < files.n; i++) {
			struct lpp_line l;

			lpp_begin(&l, g_buf, "FILE");
			lpp_kv(&l, "path", files.v[i]);
			put(&l, 0);
		}
		lp_strings_free(&files);
		return r;
	}
}

/* --- plans ------------------------------------------------------------------------------ */

static const char *const g_kinds[] = { "install", "update", "remove",
				       "rollback", "mark" };

static int make_plan(lp_ctx *lp, const struct request *rq, lp_plan **plan)
{
	struct lp_source src[LPP_MAX_TOKENS] = { { 0 } };

	if (rq->verb == V_PLANFILE) {
		src[0].fd = rq->fd;
		return lp_plan_install(lp, src, 1, rq->flags, plan);
	}
	for (size_t i = 0; i < rq->nids; i++) {
		src[i].id = rq->ids[i];
		src[i].fd = -1;
	}
	switch (rq->op) {
	case P_INSTALL:
		return lp_plan_install(lp, src, rq->nids, rq->flags, plan);
	case P_UPDATE:
		return lp_plan_update(lp, rq->ids, rq->nids, rq->flags, plan);
	case P_REMOVE:
		return lp_plan_remove(lp, rq->ids, rq->nids, rq->flags, plan);
	case P_ROLLBACK:
		return lp_plan_rollback(lp, rq->ids[0], plan);
	default:
		return lp_plan_autoremove(lp, plan);
	}
}

static void put_kept(const struct lp_kept *k)
{
	size_t len = 0;
	char by[8192];
	struct lpp_line l;

	by[0] = '\0';
	for (size_t i = 0; i < k->needed_by->n; i++) {
		size_t n = strlen(k->needed_by->v[i]);

		if (len + n + 2 > sizeof(by))
			break;
		if (i)
			by[len++] = '\n';
		memcpy(by + len, k->needed_by->v[i], n + 1);
		len += n;
	}
	lpp_begin(&l, g_buf, "KEPT");
	lpp_kv(&l, "id", k->id);
	lpp_kv(&l, "name", k->name);
	lpp_kv(&l, "by", by);
	put(&l, 0);
}

static void put_plan(const lp_plan *plan, uint64_t number)
{
	struct lpp_line l;

	for (size_t i = 0; i < lp_plan_nops(plan); i++) {
		const struct lp_op *o = lp_plan_op(plan, i);

		lpp_begin(&l, g_buf, "OP");
		lpp_kv(&l, "kind", g_kinds[o->kind]);
		lpp_kv(&l, "id", o->id);
		lpp_kv(&l, "name", o->name);
		lpp_kv(&l, "version", o->version);
		lpp_kv(&l, "old", o->old_version);
		lpp_kv_u64(&l, "automatic", !!o->automatic);
		lpp_kv_u64(&l, "download", o->download_size);
		lpp_kv_i64(&l, "change", o->size_change);
		put(&l, 0);
	}
	for (size_t i = 0; i < lp_plan_nkept(plan); i++)
		put_kept(lp_plan_kept(plan, i));
	lpp_begin(&l, g_buf, "OK");
	lpp_kv_u64(&l, "plan", number);
	lpp_kv_u64(&l, "download", lp_plan_download_size(plan));
	lpp_kv_i64(&l, "change", lp_plan_size_change(plan));
	put(&l, 0);
}

/* --- while it runs ------------------------------------------------------------------------ */

struct running {
	int cancel;
	enum lp_phase phase;
	char id[128];
	uint64_t told;
	int any;
};

static void on_term(int sig)
{
	(void)sig;
	g_term = 1;
}

/* The service's word, without waiting.  Its end counts as a cancellation:
 * nobody is there any more who would want this done. */
static int told_to_stop(void)
{
	char b;
	ssize_t n = recv(g_fd, &b, 1, MSG_DONTWAIT);

	return n == 0 || (n == 1 && (b == TO_JOB_CANCEL || b == TO_JOB_QUIT));
}

#ifdef LIKEPKGD_TEST
/* Stop at the beginning of a commit until the test has done its thing. */
static void hold_commit(void)
{
	const struct timespec nap = { 0, 5000000 };
	char path[512];
	int fd;

	snprintf(path, sizeof(path), "%s.wanted", g_conf.hold);
	if (access(path, F_OK))
		return;
	snprintf(path, sizeof(path), "%s.reached", g_conf.hold);
	fd = open(path, O_WRONLY | O_CREAT | O_CLOEXEC, 0600);
	if (fd >= 0)
		close(fd);
	snprintf(path, sizeof(path), "%s.go", g_conf.hold);
	for (int i = 0; i < 4000 && access(path, F_OK); i++)
		nanosleep(&nap, NULL);
}
#endif

static int on_progress(void *data, const struct lp_progress *p)
{
	static const char *const phases[] = { "download", "check", "unpack",
					      "commit", "finish" };
	struct running *r = data;
	uint64_t now = now_ms();
	int fresh = !r->any || r->phase != p->phase || strcmp(r->id, p->id);

	if (!r->cancel && (g_term || told_to_stop()))
		r->cancel = 1;
	if (fresh || now - r->told >= 100 ||
	    (p->total && p->done >= p->total)) {
		struct lpp_line l;

		lpp_begin(&l, g_buf, "PROGRESS");
		lpp_kv(&l, "phase", phases[p->phase]);
		lpp_kv(&l, "id", p->id);
		lpp_kv(&l, "name", p->name);
		lpp_kv_u64(&l, "done", p->done);
		lpp_kv_u64(&l, "total", p->total);
		put(&l, 1);
		r->told = now;
	}
#ifdef LIKEPKGD_TEST
	if (g_conf.hold && p->phase == LP_PHASE_COMMIT && p->done == 1)
		hold_commit();
#endif
	r->any = 1;
	r->phase = p->phase;
	snprintf(r->id, sizeof(r->id), "%s", p->id);
	return r->cancel;
}

/* One line for the system's log: who changed what. */
static void log_plan(const lp_plan *plan, uint32_t uid, int status)
{
	char text[800] = "";
	size_t len = 0;

	for (size_t i = 0; i < lp_plan_nops(plan); i++) {
		const struct lp_op *o = lp_plan_op(plan, i);
		int n = snprintf(text + len, sizeof(text) - len, "%s%s %s %s",
				 i ? ", " : "", g_kinds[o->kind], o->id,
				 o->version[0] ? o->version : o->old_version);

		if (n < 0 || (size_t)n >= sizeof(text) - len)
			break;
		len += (size_t)n;
	}
	log_msg(LOG_INFO, "uid %u: %s: %s", (unsigned)uid, text,
		status ? lp_status_name(status) : "done");
}

static int carry_out(lp_ctx *lp, lp_plan *plan, uint32_t uid)
{
	struct sigaction sa = { .sa_handler = on_term }, old;
	struct running run = { 0 };
	int r;

	/* A shutdown of the system signals every process: here it means the
	 * same as a cancellation. */
	g_term = 0;
	sigaction(SIGTERM, &sa, &old);
	g_changing = 1;
	r = lp_execute(lp, plan, on_progress, &run);
	log_plan(plan, uid, r);
	if (r)
		put_err(r, lp_errmsg(lp));
	else
		put_ok();
	g_changing = 0;
	sigaction(SIGTERM, &old, NULL);
	if (g_term)
		exit(0);
	return r;
}

/* Keep the plan until it is carried out or nobody wants it any more. */
static void serve_plan(lp_ctx *lp, lp_plan *plan, uint32_t uid)
{
	for (;;) {
		char b = 0;
		ssize_t n = recv(g_fd, &b, 1, 0);

		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0 || b == TO_JOB_QUIT)
			return;
		if (b == TO_JOB_GO && !carry_out(lp, plan, uid))
			return;
	}
}

static void do_plan(lp_ctx *lp, const struct request *rq, uint64_t number)
{
	lp_plan *plan = NULL;
	struct lp_package p;
	char why[1024];
	int r = make_plan(lp, rq, &plan);

	if (!r && rq->verb == V_PLANFILE) {
		/* What was asked for comes first in a plan. */
		r = lp_plan_package(lp, plan, 0, &p);
		if (!r) {
			put_package(&p);
			lp_package_free(&p);
		}
	}
	if (!r) {
		put_plan(plan, number);
		serve_plan(lp, plan, rq->uid);
		lp_plan_free(plan);
		return;
	}
	lp_plan_free(plan);
	snprintf(why, sizeof(why), "%s", lp_errmsg(lp));
	/* A sound package that cannot be installed now is still shown. */
	if (rq->verb == V_PLANFILE &&
	    (r == LP_ENOTHING || r == LP_EDEPENDS || r == LP_ECONFLICT ||
	     r == LP_ENEEDED || r == LP_EBUSY || r == LP_EARCH ||
	     r == LP_EPROTECTED) &&
	    !lp_file_info(lp, rq->fd, &p)) {
		put_package(&p);
		lp_package_free(&p);
	}
	put_err(r, why);
}

/* --- all requests --------------------------------------------------------------------------- */

static int open_engine(lp_ctx **lp, void (*warn)(void *, const char *))
{
	struct lp_options opt = {
		.root = g_conf.root, .warn = warn,
		.cache_reserve = g_conf.reserve,
	};

	return lp_open(&opt, lp);
}

void worker_request(int fd, struct request *rq, uint64_t number)
{
	struct running run = { 0 };
	struct lpp_line l;
	lp_ctx *lp;
	int r;

	g_fd = fd;
	r = open_engine(&lp, on_warning);
	if (r) {
		put_err(r, lp_errmsg(lp));
		lp_close(lp);
		return;
	}
	switch (rq->verb) {
	case V_PLAN:
	case V_PLANFILE:
		do_plan(lp, rq, number);
		break;
	case V_REFRESH:
		r = lp_refresh(lp, on_progress, &run);
		if (r) {
			put_err(r, lp_errmsg(lp));
			break;
		}
		lpp_begin(&l, g_buf, "OK");
		lpp_kv_i64(&l, "time", lp_index_time(lp));
		put(&l, 0);
		break;
	case V_STATUS:
		lpp_begin(&l, g_buf, "OK");
		lpp_kv_u64(&l, "busy", !!rq->busy);
		lpp_kv_u64(&l, "authorized", rq->authorized);
		lpp_kv_i64(&l, "index", lp_index_time(lp));
		put(&l, 0);
		break;
	default:
		r = query(lp, rq);
		if (r)
			put_err(r, lp_errmsg(lp));
		else
			put_ok();
		break;
	}
	lp_close(lp);
}

static void log_warning(void *data, const char *text)
{
	(void)data;
	log_msg(LOG_WARN, "%s", text);
}

int worker_recover(void)
{
	struct sigaction sa = { .sa_handler = SIG_IGN };
	lp_ctx *lp;
	int r, n = 0;

	sigaction(SIGTERM, &sa, NULL);
	r = open_engine(&lp, log_warning);
	if (!r)
		r = lp_recover(lp, &n);
	if (r && r != LP_ELOCKED)
		log_msg(LOG_ERR, "%s", lp_errmsg(lp));
	else if (n)
		log_msg(LOG_INFO, "an interrupted installation was put in "
			"order");
	lp_close(lp);
	return r == LP_ELOCKED ? RECOVER_LOCKED : r ? 1 : 0;
}

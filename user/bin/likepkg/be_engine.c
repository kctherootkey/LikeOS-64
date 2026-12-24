/*
 * be_engine.c - the engine itself does the work (see backend.h)
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <signal.h>
#include <stdlib.h>
#include <string.h>

#include "backend.h"

static int e_open(struct backend *be, const struct be_options *opt)
{
	struct lp_options o = {
		.root = opt->root, .keys_dir = opt->keys, .tools = opt->tools,
		.read_only = opt->read_only, .warn = opt->warn,
		.data = opt->data,
	};
	lp_ctx *lp;
	int r = lp_open(&o, &lp);

	be->priv = lp;
	return r;
}

static void e_close(struct backend *be)
{
	lp_close(be->priv);
	be->priv = NULL;
}

static const char *e_errmsg(struct backend *be)
{
	return lp_errmsg(be->priv);
}

static int e_list(struct backend *be, const char *text, unsigned what,
		  struct lp_package_list *out)
{
	return text ? lp_search(be->priv, text, what, out) :
		      lp_list(be->priv, what, out);
}

static int e_info(struct backend *be, const char *id, struct lp_package *out,
		  struct lp_strings *needed_by)
{
	int r = lp_info(be->priv, id, out);

	memset(needed_by, 0, sizeof(*needed_by));
	if (r || !out->installed || out->kind == LP_SYSTEM)
		return r;
	r = lp_required_by(be->priv, id, needed_by);
	if (r)
		lp_package_free(out);
	return r;
}

static int e_file_info(struct backend *be, int fd, struct lp_package *out)
{
	return lp_file_info(be->priv, fd, out);
}

static int e_files(struct backend *be, const char *id, struct lp_strings *out)
{
	return lp_files(be->priv, id, out);
}

static int e_owner(struct backend *be, const char *path, char **id)
{
	return lp_owner(be->priv, path, id);
}

static int e_verify(struct backend *be, const char *id,
		    struct lp_problem_list *out)
{
	return lp_verify(be->priv, id, out);
}

static int64_t e_index_time(struct backend *be)
{
	return lp_index_time(be->priv);
}

static void e_plan_free(struct backend *be, struct be_plan *plan)
{
	(void)be;
	free(plan->ops);
	free(plan->kept);
	lp_plan_free(plan->priv);
	memset(plan, 0, sizeof(*plan));
}

static int e_plan(struct backend *be, const struct be_request *req,
		  struct be_plan *out)
{
	const char **ids = calloc(req->n + 1, sizeof(*ids));
	lp_plan *p = NULL;
	int r = LP_ENOMEM;

	memset(out, 0, sizeof(*out));
	if (!ids)
		return r;
	for (size_t i = 0; i < req->n; i++)
		ids[i] = req->src[i].id;
	switch (req->op) {
	case BE_INSTALL:
		r = lp_plan_install(be->priv, req->src, req->n, req->flags,
				    &p);
		break;
	case BE_UPDATE:
		r = lp_plan_update(be->priv, ids, req->n, req->flags, &p);
		break;
	case BE_REMOVE:
		r = lp_plan_remove(be->priv, ids, req->n, req->flags, &p);
		break;
	case BE_ROLLBACK:
		r = lp_plan_rollback(be->priv, ids[0], &p);
		break;
	case BE_AUTOREMOVE:
		r = lp_plan_autoremove(be->priv, &p);
		break;
	}
	free(ids);
	if (r)
		return r;
	out->priv = p;
	out->nops = lp_plan_nops(p);
	out->nkept = lp_plan_nkept(p);
	out->ops = calloc(out->nops + 1, sizeof(*out->ops));
	out->kept = calloc(out->nkept + 1, sizeof(*out->kept));
	if (!out->ops || !out->kept) {
		e_plan_free(be, out);
		return LP_ENOMEM;
	}
	for (size_t i = 0; i < out->nops; i++)
		out->ops[i] = lp_plan_op(p, i);
	for (size_t i = 0; i < out->nkept; i++)
		out->kept[i] = lp_plan_kept(p, i);
	out->download_size = lp_plan_download_size(p);
	out->size_change = lp_plan_size_change(p);
	return LP_OK;
}

/* What was prepared until then is undone when the user interrupts it, and a
 * commit that has begun is finished: the engine holds the signals back. */
struct watched {
	lp_progress_fn fn;
	void *data;
};

static volatile sig_atomic_t g_interrupted;

static void on_interrupt(int sig)
{
	(void)sig;
	g_interrupted = 1;
}

static int watch(void *data, const struct lp_progress *p)
{
	const struct watched *w = data;
	int stop = w->fn ? w->fn(w->data, p) : 0;

	return stop || g_interrupted;
}

static int e_execute(struct backend *be, struct be_plan *plan,
		     lp_progress_fn fn, void *data)
{
	static const int sigs[] = { SIGINT, SIGTERM, SIGHUP };
	struct sigaction sa = { .sa_handler = on_interrupt,
				.sa_flags = SA_RESTART }, old[3];
	struct watched w = { fn, data };
	int r;

	g_interrupted = 0;
	for (int i = 0; i < 3; i++) {
		sigaction(sigs[i], &sa, &old[i]);
		/* Started to go on without a terminal (nohup): it does. */
		if (old[i].sa_handler == SIG_IGN)
			sigaction(sigs[i], &old[i], NULL);
	}
	r = lp_execute(be->priv, plan->priv, watch, &w);
	for (int i = 0; i < 3; i++)
		sigaction(sigs[i], &old[i], NULL);
	return r;
}

static int e_refresh(struct backend *be, lp_progress_fn fn, void *data)
{
	return lp_refresh(be->priv, fn, data);
}

static int e_recover(struct backend *be, int *nrecovered)
{
	return lp_recover(be->priv, nrecovered);
}

void backend_engine(struct backend *be)
{
	*be = (struct backend){
		.open = e_open, .close = e_close, .errmsg = e_errmsg,
		.list = e_list, .info = e_info, .file_info = e_file_info,
		.files = e_files, .owner = e_owner, .verify = e_verify,
		.index_time = e_index_time, .plan = e_plan,
		.plan_free = e_plan_free, .execute = e_execute,
		.refresh = e_refresh, .recover = e_recover,
	};
}

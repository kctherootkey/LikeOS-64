// LikeOS -- package programs: requests, one after the other (pk-backend.h).
//
// Copyright (C) 2026 The LikeOS Project

#include <fcntl.h>
#include <string.h>
#include <unistd.h>

#include "pk-backend.h"

static void request_free(PkRequest *rq)
{
	if (rq->password) {
		explicit_bzero(rq->password, strlen(rq->password));
		g_free(rq->password);
	}
	if (rq->fd >= 0)
		close(rq->fd);
	g_strfreev(rq->ids);
	g_free(rq);
}

void pk_backend_init(PkBackend *b, const PkBackendClass *cls)
{
	b->cls = cls;
	for (int i = 0; i < PK_N_LANES; i++)
		g_queue_init(&b->waiting[i]);
}

void pk_backend_free(PkBackend *b)
{
	if (!b)
		return;
	memset(&b->h, 0, sizeof(b->h));
	for (int i = 0; i < PK_N_LANES; i++) {
		g_queue_clear_full(&b->waiting[i],
				   (GDestroyNotify)request_free);
		if (b->running[i])
			b->running[i]->done = NULL;
	}
	b->cls->free(b);
	for (int i = 0; i < PK_N_LANES; i++)
		if (b->running[i])
			request_free(b->running[i]);
	g_free(b);
}

void pk_backend_set_handlers(PkBackend *b, const PkHandlers *h)
{
	b->h = *h;
}

static void next(PkBackend *b, PkLane lane)
{
	if (b->running[lane])
		return;
	b->running[lane] = g_queue_pop_head(&b->waiting[lane]);
	if (b->running[lane])
		b->cls->start(b, b->running[lane]);
}

void pk_answer(PkBackend *b, PkLane lane, struct lpc_result *r)
{
	PkRequest *rq = b->running[lane];

	g_return_if_fail(rq != NULL);
	b->running[lane] = NULL;
	if (rq->done)
		rq->done(b, r, rq->data);
	request_free(rq);
	next(b, lane);
}

void pk_answer_status(PkBackend *b, PkLane lane, int status,
		      const char *message)
{
	struct lpc_result r;

	memset(&r, 0, sizeof(r));
	r.status = status;
	r.message = message ? message : status ? lpc_strerror(status) : "";
	pk_answer(b, lane, &r);
}

void pk_emit(PkBackend *b, PkEvent e)
{
	if (e == PK_EVENT_LOST || e == PK_EVENT_FOUND) {
		if (b->lost == (e == PK_EVENT_LOST))
			return;
		b->lost = e == PK_EVENT_LOST;
	}
	if (b->h.event)
		b->h.event(e, b->h.data);
}

static PkRequest *request(PkDo kind, PkLane lane, PkDone done, gpointer data)
{
	PkRequest *rq = g_new0(PkRequest, 1);

	rq->kind = kind;
	rq->lane = lane;
	rq->fd = -1;
	rq->done = done;
	rq->data = data;
	return rq;
}

static void submit(PkBackend *b, PkRequest *rq)
{
	PkLane lane = rq->lane;

	g_queue_push_tail(&b->waiting[lane], rq);
	next(b, lane);
}

void pk_list(PkBackend *b, unsigned what, PkDone done, gpointer data)
{
	PkRequest *rq = request(PK_DO_LIST, PK_LANE_LOOK, done, data);

	rq->what = what;
	submit(b, rq);
}

void pk_info(PkBackend *b, const char *id, PkDone done, gpointer data)
{
	PkRequest *rq = request(PK_DO_INFO, PK_LANE_LOOK, done, data);

	rq->ids = g_new0(char *, 2);
	rq->ids[0] = g_strdup(id);
	submit(b, rq);
}

void pk_state(PkBackend *b, PkDone done, gpointer data)
{
	submit(b, request(PK_DO_STATE, PK_LANE_LOOK, done, data));
}

void pk_plan(PkBackend *b, enum lpc_operation op, const char *const *ids,
	     unsigned flags, PkDone done, gpointer data)
{
	PkRequest *rq = request(PK_DO_PLAN, PK_LANE_WORK, done, data);

	rq->op = op;
	rq->ids = ids ? g_strdupv((char **)ids) : g_new0(char *, 1);
	rq->flags = flags;
	submit(b, rq);
}

void pk_plan_file(PkBackend *b, int fd, unsigned flags, PkDone done,
		  gpointer data)
{
	PkRequest *rq = request(PK_DO_PLAN_FILE, PK_LANE_WORK, done, data);

	rq->fd = fcntl(fd, F_DUPFD_CLOEXEC, 3);
	rq->flags = flags;
	submit(b, rq);
}

void pk_auth(PkBackend *b, const char *password, PkDone done, gpointer data)
{
	PkRequest *rq = request(PK_DO_AUTH, PK_LANE_WORK, done, data);

	rq->password = g_strdup(password);
	submit(b, rq);
}

void pk_commit(PkBackend *b, const struct lpc_plan *plan, PkDone done,
	       gpointer data)
{
	PkRequest *rq = request(PK_DO_COMMIT, PK_LANE_WORK, done, data);

	rq->plan = plan;
	submit(b, rq);
}

void pk_refresh(PkBackend *b, PkDone done, gpointer data)
{
	submit(b, request(PK_DO_REFRESH, PK_LANE_FETCH, done, data));
}

void pk_cancel(PkBackend *b, PkLane lane)
{
	if (b->running[lane])
		b->cls->cancel(b, lane);
}

void pk_forget(PkBackend *b, gpointer data)
{
	for (int i = 0; i < PK_N_LANES; i++) {
		GList *l = b->waiting[i].head;

		while (l) {
			GList *n = l->next;
			PkRequest *rq = l->data;

			if (rq->data == data) {
				g_queue_delete_link(&b->waiting[i], l);
				request_free(rq);
			}
			l = n;
		}
		if (b->running[i] && b->running[i]->data == data)
			b->running[i]->done = NULL;
	}
}

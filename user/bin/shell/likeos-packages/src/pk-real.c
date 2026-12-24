// LikeOS -- package programs: the package service (pk-backend.h).
//
// One connection of liblikepkg-client per kind of work, watched by the main
// loop.  The one for looking things up is there from the start and tells
// what others change; the one for changes is opened when it is needed; the
// one that fetches the package list is closed afterwards, because the
// service allows a user only a few.
//
// Connecting waits for the service's greeting, so it is done on a thread
// and the connection handed over.  While the service is not there it is
// looked for every other second.
//
// Copyright (C) 2026 The LikeOS Project

#include <gio/gio.h>
#include <glib-unix.h>
#include <poll.h>
#include <string.h>

#include "pk-backend.h"

#define AGAIN_MS 2000

typedef struct Real Real;

typedef struct {
	Real *re;
	PkLane lane;
	lpc_client *c;
	guint watch;
	short watched;
	gboolean opening;
	PkRequest *pending;	/* waits for the connection */
} Line;

struct Real {
	PkBackend b;
	Line line[PK_N_LANES];
	GCancellable *gone;	/* cancelled when the backend is freed */
	guint again;
};

static void connect_line(Line *l);

static void line_close(Line *l)
{
	lpc_client *c = l->c;

	if (l->watch)
		g_source_remove(l->watch);
	l->watch = 0;
	l->c = NULL;
	if (c)
		lpc_close(c);
}

static gboolean on_again(gpointer data)
{
	Real *re = data;

	re->again = 0;
	connect_line(&re->line[PK_LANE_LOOK]);
	return G_SOURCE_REMOVE;
}

static void lost(Real *re)
{
	if (!re->again)
		re->again = g_timeout_add(AGAIN_MS, on_again, re);
	pk_emit(&re->b, PK_EVENT_LOST);
}

/* --- the main loop's view of a connection */

static gboolean on_ready(int fd, GIOCondition cond, gpointer data);

static void watch(Line *l)
{
	short want = l->c ? lpc_poll_events(l->c) : 0;

	if (l->watch && l->watched == want)
		return;
	if (l->watch)
		g_source_remove(l->watch);
	l->watch = 0;
	l->watched = want;
	if (want)
		l->watch = g_unix_fd_add(
			lpc_fd(l->c),
			(want & POLLIN ? G_IO_IN : 0) |
				(want & POLLOUT ? G_IO_OUT : 0) | G_IO_HUP |
				G_IO_ERR,
			on_ready, l);
}

static gboolean on_ready(int fd, GIOCondition cond, gpointer data)
{
	Line *l = data;
	Real *re = l->re;
	lpc_client *c = l->c;
	guint id = l->watch;
	int r;

	(void)fd;
	(void)cond;
	/* Answers may bring new requests, never the end of the backend: the
	 * windows free it when the main loop has ended. */
	r = lpc_process(c);
	if (r && l->c == c) {
		PkRequest *rq = l->pending;

		line_close(l);
		l->pending = NULL;
		if (l->lane == PK_LANE_LOOK)
			lost(re);
		if (rq)
			pk_answer_status(&re->b, l->lane, r, NULL);
		return G_SOURCE_REMOVE;
	}
	watch(l);
	return l->watch == id ? G_SOURCE_CONTINUE : G_SOURCE_REMOVE;
}

/* --- answers */

static void on_done(lpc_client *c, struct lpc_result *r, void *data)
{
	Line *l = data;

	(void)c;
	pk_answer(&l->re->b, l->lane, r);
	if (l->lane == PK_LANE_FETCH && !l->re->b.running[PK_LANE_FETCH])
		line_close(l);
}

static void on_progress(void *data, const struct lp_progress *p)
{
	Line *l = data;

	if (l->lane == PK_LANE_WORK && l->re->b.h.progress)
		l->re->b.h.progress(p, l->re->b.h.data);
}

static void on_warning(void *data, const char *text)
{
	Line *l = data;

	if (l->re->b.h.warning)
		l->re->b.h.warning(text, l->re->b.h.data);
}

static void on_event(void *data, enum lpc_event e)
{
	Line *l = data;

	pk_emit(&l->re->b, e == LPC_EVENT_INDEX ? PK_EVENT_INDEX :
						  PK_EVENT_CHANGED);
}

/* --- requests */

static void send_request(Line *l, PkRequest *rq)
{
	lpc_client *c = l->c;
	int r;

	switch (rq->kind) {
	case PK_DO_LIST:
		r = lpc_start_list(c, NULL, rq->what, on_done, l);
		break;
	case PK_DO_INFO:
		r = lpc_start_info(c, rq->ids[0], on_done, l);
		break;
	case PK_DO_STATE:
		r = lpc_start_get_state(c, on_done, l);
		break;
	case PK_DO_PLAN:
		r = lpc_start_plan(c, rq->op, (const char *const *)rq->ids,
				   g_strv_length(rq->ids), rq->flags, on_done,
				   l);
		break;
	case PK_DO_PLAN_FILE:
		r = lpc_start_plan_file(c, rq->fd, rq->flags, on_done, l);
		break;
	case PK_DO_AUTH:
		r = lpc_start_auth(c, rq->password, on_done, l);
		break;
	case PK_DO_COMMIT:
		r = lpc_start_commit(c, rq->plan, on_done, l);
		break;
	default:
		r = lpc_start_refresh(c, on_done, l);
		break;
	}
	if (r) {
		char *text = g_strdup(lpc_errmsg(c));

		/* Of no use any more; the next request gets a new one. */
		line_close(l);
		if (l->lane == PK_LANE_LOOK)
			lost(l->re);
		pk_answer_status(&l->re->b, l->lane, r, text);
		g_free(text);
		return;
	}
	watch(l);
}

/* --- connecting */

typedef struct {
	int status;
	lpc_client *c;
} Opened;

static void opened_free(gpointer p)
{
	Opened *o = p;

	if (o->c)
		lpc_close(o->c);
	g_free(o);
}

static void open_thread(GTask *t, gpointer src, gpointer data, GCancellable *g)
{
	Opened *o = g_new0(Opened, 1);

	(void)src;
	(void)data;
	(void)g;
	o->status = lpc_open(&o->c);
	g_task_return_pointer(t, o, opened_free);
}

static void subscribed(lpc_client *c, struct lpc_result *r, void *data)
{
	Line *l = data;
	PkRequest *rq = l->pending;

	(void)c;
	l->pending = NULL;
	if (r->status) {
		if (rq)
			pk_answer_status(&l->re->b, l->lane, r->status,
					 r->message);
		return;
	}
	pk_emit(&l->re->b, PK_EVENT_FOUND);
	if (rq && l->c)
		send_request(l, rq);
}

static void open_done(GObject *src, GAsyncResult *res, gpointer data)
{
	Opened *o = g_task_propagate_pointer(G_TASK(res), NULL);
	Line *l = data;
	struct lpc_handlers h = { 0 };
	PkRequest *rq;

	(void)src;
	if (!o)
		return;		/* cancelled: the backend is gone */
	l->opening = FALSE;
	if (o->status) {
		rq = l->pending;
		l->pending = NULL;
		if (l->lane == PK_LANE_LOOK || o->status == LPC_ENOSERVICE)
			lost(l->re);
		if (rq)
			pk_answer_status(&l->re->b, l->lane, o->status, NULL);
		opened_free(o);
		return;
	}
	l->c = o->c;
	o->c = NULL;
	opened_free(o);
	h.progress = on_progress;
	h.warning = on_warning;
	h.event = on_event;
	h.data = l;
	lpc_set_handlers(l->c, &h);
	if (l->lane == PK_LANE_LOOK) {
		if (lpc_start_subscribe(l->c, subscribed, l)) {
			line_close(l);
			rq = l->pending;
			l->pending = NULL;
			lost(l->re);
			if (rq)
				pk_answer_status(&l->re->b, l->lane,
						 LPC_ECLOSED, NULL);
			return;
		}
		watch(l);
		return;
	}
	rq = l->pending;
	l->pending = NULL;
	if (rq)
		send_request(l, rq);
	else
		watch(l);
}

static void connect_line(Line *l)
{
	GTask *t;

	if (l->c || l->opening)
		return;
	l->opening = TRUE;
	t = g_task_new(NULL, l->re->gone, open_done, l);
	g_task_run_in_thread(t, open_thread);
	g_object_unref(t);
}

static void real_start(PkBackend *b, PkRequest *rq)
{
	Real *re = (Real *)b;
	Line *l = &re->line[rq->lane];

	/* Still running on the first connection: its subscription. */
	if (l->c && !(rq->lane == PK_LANE_LOOK && lpc_is_running(l->c))) {
		send_request(l, rq);
		return;
	}
	l->pending = rq;
	connect_line(l);
}

static void real_cancel(PkBackend *b, PkLane lane)
{
	Line *l = &((Real *)b)->line[lane];

	if (l->c)
		lpc_cancel(l->c);
}

static void real_free(PkBackend *b)
{
	Real *re = (Real *)b;

	g_cancellable_cancel(re->gone);
	g_object_unref(re->gone);
	if (re->again)
		g_source_remove(re->again);
	for (int i = 0; i < PK_N_LANES; i++)
		line_close(&re->line[i]);
}

static const PkBackendClass real_class = { real_start, real_cancel,
					   real_free };

PkBackend *pk_backend_real_new(void)
{
	Real *re = g_new0(Real, 1);

	pk_backend_init(&re->b, &real_class);
	re->gone = g_cancellable_new();
	for (int i = 0; i < PK_N_LANES; i++) {
		re->line[i].re = re;
		re->line[i].lane = (PkLane)i;
	}
	connect_line(&re->line[PK_LANE_LOOK]);
	return &re->b;
}

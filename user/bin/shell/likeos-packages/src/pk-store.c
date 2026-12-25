// LikeOS -- package programs: the packages as the service last told them
// (pk-store.h).
//
// Copyright (C) 2026 The LikeOS Project

#include <stdlib.h>
#include <string.h>

#include "pk-job.h"
#include "pk-store.h"

/* Older than this the list is fetched without being asked. */
#define FRESH (24 * 3600)

static void tell(PkStore *s)
{
	if (s->changed)
		s->changed(s->data);
}

static int by_name(const void *a, const void *b)
{
	return pk_compare(a, b);
}

/* A fetch is over when the list that was asked for after it is here; one on
 * its way at that time may still be the old one. */
static void settle(PkStore *s)
{
	if (!s->wanted || s->answers < s->wanted)
		return;
	s->wanted = 0;
	s->fetching = FALSE;
}

static void on_state(PkBackend *b, struct lpc_result *r, gpointer data)
{
	PkStore *s = data;
	gint64 now = g_get_real_time() / G_USEC_PER_SEC;

	if (!r->status)
		s->index_time = r->state.index_time;
	else if (s->wanted && s->answers >= s->wanted)
		s->index_time = s->fetched_time;
	s->loaded = TRUE;
	settle(s);
	/* Once in the life of the program, and never in its way. */
	if (!r->status && !s->asked && !s->fetching &&
	    now - s->index_time > FRESH) {
		s->asked = TRUE;
		pk_store_fetch(s);
		return;
	}
	tell(s);
}

static void on_list(PkBackend *b, struct lpc_result *r, gpointer data)
{
	PkStore *s = data;

	s->answers++;
	if (r->status) {
		if (r->status == LPC_ENOSERVICE)
			s->lost = TRUE;
		s->load_failed = TRUE;
		pk_error_set(&s->load_error, r->status, r->message);
		s->loaded = TRUE;
		if (s->wanted && s->answers >= s->wanted)
			s->index_time = s->fetched_time;
		settle(s);
		tell(s);
		return;
	}
	s->lost = FALSE;
	s->load_failed = FALSE;
	lp_package_list_free(&s->all);
	s->all = r->packages;
	memset(&r->packages, 0, sizeof(r->packages));
	if (s->all.n)
		qsort(s->all.v, s->all.n, sizeof(*s->all.v), by_name);
	pk_state(b, on_state, s);
}

static void load(PkStore *s)
{
	s->lists++;
	pk_list(s->b,
		LP_LIST_INSTALLED | LP_LIST_AVAILABLE | LP_LIST_LIBRARIES |
			LP_LIST_SYSTEM,
		on_list, s);
}

/* Several events come with one change; ask once. */
static gboolean on_soon(gpointer data)
{
	PkStore *s = data;

	s->soon = 0;
	load(s);
	return G_SOURCE_REMOVE;
}

static void on_event(PkEvent e, gpointer data)
{
	PkStore *s = data;

	if (e == PK_EVENT_LOST) {
		s->lost = TRUE;
		tell(s);
		return;
	}
	if (!s->soon)
		s->soon = g_timeout_add(30, on_soon, s);
}

static void on_progress(const struct lp_progress *p, gpointer data)
{
	PkStore *s = data;

	if (s->job)
		pk_job_progress(s->job, p);
}

static void on_warning(const char *text, gpointer data)
{
	g_message("%s", text);
}

static void on_fetched(PkBackend *b, struct lpc_result *r, gpointer data)
{
	PkStore *s = data;

	s->fetch_failed = r->status != LP_OK;
	if (r->status) {
		s->fetching = FALSE;
		pk_error_set(&s->error, r->status, r->message);
		tell(s);
		return;
	}
	/* The windows are told when what is in it is here.  The event brings
	 * that too, but only when the list is another one. */
	s->fetched_time = r->state.index_time;
	s->wanted = s->lists + 1;
	on_event(PK_EVENT_INDEX, s);
}

void pk_store_fetch(PkStore *s)
{
	if (s->fetching)
		return;
	s->fetching = TRUE;
	tell(s);
	pk_refresh(s->b, on_fetched, s);
}

PkStore *pk_store_new(PkBackend *b, void (*changed)(gpointer), gpointer data)
{
	PkStore *s = g_new0(PkStore, 1);
	PkHandlers h = { on_event, on_progress, on_warning, s };

	s->b = b;
	s->changed = changed;
	s->data = data;
	pk_backend_set_handlers(b, &h);
	load(s);
	return s;
}

void pk_store_free(PkStore *s)
{
	if (s->soon)
		g_source_remove(s->soon);
	pk_forget(s->b, s);
	pk_job_free(s->job);
	pk_backend_free(s->b);
	lp_package_list_free(&s->all);
	pk_error_clear(&s->error);
	pk_error_clear(&s->load_error);
	g_free(s);
}

const struct lp_package *pk_store_find(const PkStore *s, const char *id)
{
	for (size_t i = 0; i < s->all.n; i++)
		if (!strcmp(s->all.v[i].id, id))
			return &s->all.v[i];
	return NULL;
}

gboolean pk_store_is_part(const PkStore *s, const char *id)
{
	for (size_t i = 0; i < s->all.n; i++) {
		const struct lp_package *p = &s->all.v[i];

		if (p->kind != LP_SYSTEM)
			continue;
		for (size_t k = 0; k < p->nprovides; k++)
			if (!strcmp(p->provides[k].name, id))
				return TRUE;
		return !strcmp(p->id, id);
	}
	/* LikeOS is not in the list: what no package is called. */
	return !pk_store_find(s, id);
}

char *pk_store_name(const PkStore *s, const char *id)
{
	const struct lp_package *p = pk_store_find(s, id);

	return p && *p->name ? g_strdup(p->name) : pk_dependency_name(id);
}

guint pk_store_updates(const PkStore *s)
{
	guint n = 0;

	for (size_t i = 0; i < s->all.n; i++)
		if (pk_is_application(&s->all.v[i]) &&
		    pk_package_state(&s->all.v[i]) == PK_CAN_UPDATE)
			n++;
	return n;
}

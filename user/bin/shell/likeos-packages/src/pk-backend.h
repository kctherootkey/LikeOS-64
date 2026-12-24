// LikeOS -- package programs: what they ask the package service.
//
// The one way the windows reach the packages.  A request is made with
// pk_list(), pk_plan() and so on; it returns at once, and `done' is called
// from the main loop when the answer is here.  Requests of one kind of work
// (looking things up; changing something; fetching the package list) wait
// for each other, the three kinds do not: a page can be opened while the
// list is being fetched.
//
// Two implementations stand behind it: the package service through
// liblikepkg-client (pk-real.c), and a made-up one for tests and pictures
// (pk-mock.c, --mock, only in builds for the build host).
//
// Copyright (C) 2026 The LikeOS Project

#ifndef PK_BACKEND_H
#define PK_BACKEND_H

#include <glib.h>

#include "likepkg/client.h"

typedef struct PkBackend PkBackend;

/* The answer: lpc_result as the client library describes it.  What is in it
 * is freed when the function returns; members can be taken away by leaving
 * zeros behind. */
typedef void (*PkDone)(PkBackend *b, struct lpc_result *r, gpointer data);

typedef enum {
	PK_EVENT_CHANGED,	/* the installed packages changed */
	PK_EVENT_INDEX,		/* a new package list is in use */
	PK_EVENT_LOST,		/* the service is not there (any more) */
	PK_EVENT_FOUND		/* ... and is again: ask everything anew */
} PkEvent;

typedef struct {
	void (*event)(PkEvent e, gpointer data);
	void (*progress)(const struct lp_progress *p, gpointer data);
	void (*warning)(const char *text, gpointer data);
	gpointer data;
} PkHandlers;

typedef enum {
	PK_LANE_LOOK,		/* lists, information, state */
	PK_LANE_WORK,		/* plans, the password, changes */
	PK_LANE_FETCH,		/* the package list from the network */
	PK_N_LANES
} PkLane;

typedef enum {
	PK_DO_LIST, PK_DO_INFO, PK_DO_STATE,
	PK_DO_PLAN, PK_DO_PLAN_FILE, PK_DO_AUTH, PK_DO_COMMIT,
	PK_DO_REFRESH
} PkDo;

/* A request on its way (for the implementations). */
typedef struct {
	PkDo kind;
	PkLane lane;
	unsigned what, flags;
	enum lpc_operation op;
	char **ids;		/* info: the first one */
	int fd;			/* plan_file: ours, or -1 */
	char *password;		/* wiped when the request is freed */
	const struct lpc_plan *plan;	/* commit: the caller's */
	PkDone done;
	gpointer data;
} PkRequest;

typedef struct {
	/* Carry the request out and call pk_answer() for its lane, later or
	 * at once.  Never called while the lane is busy. */
	void (*start)(PkBackend *b, PkRequest *rq);
	/* Ask for the end of what the lane does; its answer still comes. */
	void (*cancel)(PkBackend *b, PkLane lane);
	void (*free)(PkBackend *b);
} PkBackendClass;

struct PkBackend {
	const PkBackendClass *cls;
	PkHandlers h;
	gboolean lost;
	GQueue waiting[PK_N_LANES];
	PkRequest *running[PK_N_LANES];
};

PkBackend *pk_backend_real_new(void);
/* What the stand-in does: words separated by commas (pk-mock.c). */
PkBackend *pk_backend_mock_new(const char *scenario);
void pk_backend_free(PkBackend *b);
void pk_backend_set_handlers(PkBackend *b, const PkHandlers *h);

/* --- requests; data identifies who asked (pk_forget) */

void pk_list(PkBackend *b, unsigned what, PkDone done, gpointer data);
void pk_info(PkBackend *b, const char *id, PkDone done, gpointer data);
void pk_state(PkBackend *b, PkDone done, gpointer data);
void pk_plan(PkBackend *b, enum lpc_operation op, const char *const *ids,
	     unsigned flags, PkDone done, gpointer data);
/* The descriptor stays the caller's. */
void pk_plan_file(PkBackend *b, int fd, unsigned flags, PkDone done,
		  gpointer data);
void pk_auth(PkBackend *b, const char *password, PkDone done, gpointer data);
/* The plan has to live until the answer is here. */
void pk_commit(PkBackend *b, const struct lpc_plan *plan, PkDone done,
	       gpointer data);
void pk_refresh(PkBackend *b, PkDone done, gpointer data);

void pk_cancel(PkBackend *b, PkLane lane);
/* Whoever asked with this data is gone: its requests get no answer. */
void pk_forget(PkBackend *b, gpointer data);

/* --- for the implementations */

void pk_backend_init(PkBackend *b, const PkBackendClass *cls);
/* The lane's request is answered. */
void pk_answer(PkBackend *b, PkLane lane, struct lpc_result *r);
void pk_answer_status(PkBackend *b, PkLane lane, int status,
		      const char *message);
void pk_emit(PkBackend *b, PkEvent e);

#endif

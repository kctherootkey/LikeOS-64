/*
 * client.h - talking to the package service (likepkgd)
 *
 * For programs that are not root: the package installer, the application
 * manager, the likepkg command.  Packages, operations and lists are those of
 * likepkg.h and are freed with the functions named there, which are part of
 * this library; the package engine is not.
 *
 * Every request can be made in two ways.
 *
 * - lpc_list(), lpc_commit(), ... wait for the answer.
 * - lpc_start_list(), lpc_start_commit(), ... only send the request.  The
 *   program watches lpc_fd() for lpc_poll_events() (poll's POLLIN and
 *   POLLOUT; ask again after every call into the library) and calls
 *   lpc_process(), which never waits and calls the handlers and, once, the
 *   function given with the request.  For GLib: g_unix_fd_add() with
 *   G_IO_IN, and with G_IO_OUT for as long as POLLOUT is asked for.
 *
 * A connection carries one request at a time (LPC_EBUSYNOW); a program that
 * wants to look something up while packages are being installed opens a
 * second one.  Plans belong to the connection they were made on.  A
 * connection is used by one thread at a time.
 *
 * Functions return LP_OK or a negative status: of enum lp_status or one of
 * those below.  lpc_errmsg() is its text, in words for the user.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef LIKEPKG_CLIENT_H
#define LIKEPKG_CLIENT_H

#include <stddef.h>
#include <stdint.h>

#include "likepkg/likepkg.h"

#ifdef __cplusplus
extern "C" {
#endif

#define LPC_VERSION_MAJOR 1
#define LPC_VERSION_MINOR 0

enum lpc_status {
	LPC_EAUTH = -100,	/* the administrator's password is needed:
				 * lpc_auth(), then the request again */
	LPC_EDENIED = -101,	/* it was wrong */
	LPC_EPROTO = -102,	/* the service did not understand, or this
				 * library did not understand it */
	LPC_ENOSERVICE = -103,	/* the service is not running */
	LPC_ECLOSED = -104,	/* the connection has ended; open a new one */
	LPC_EBUSYNOW = -105,	/* a request is still running here */
	LPC_EREFUSED = -106	/* too many connections of this user */
};

typedef struct lpc_client lpc_client;

/* Connect and greet.  *out is set only when it returns LP_OK; lpc_strerror()
 * describes a failure. */
int lpc_open(lpc_client **out);
void lpc_close(lpc_client *c);	/* a running request is cancelled */
/* The text of the last failure; never NULL. */
const char *lpc_errmsg(const lpc_client *c);
const char *lpc_strerror(int status);

/* --- plans ------------------------------------------------------------------ */

struct lpc_plan {
	uint64_t number;
	struct lp_op *ops;
	size_t nops;
	struct lp_kept *kept;
	size_t nkept;
	uint64_t download_size;
	int64_t size_change;
};
void lpc_plan_free(struct lpc_plan *plan);

enum lpc_operation {
	LPC_INSTALL, LPC_UPDATE, LPC_REMOVE, LPC_ROLLBACK, LPC_AUTOREMOVE
};

/* --- what comes while a request runs, or between requests --------------------- */

enum lpc_event {
	LPC_EVENT_CHANGED,	/* the installed packages changed */
	LPC_EVENT_INDEX		/* a new package list is in use */
};

struct lpc_handlers {
	/* How far lpc_commit() or lpc_refresh() is. */
	void (*progress)(void *data, const struct lp_progress *p);
	void (*warning)(void *data, const char *text);
	/* After lpc_subscribe(). */
	void (*event)(void *data, enum lpc_event event);
	/* Asked about four times a second, and at once after a signal, while
	 * a function waits: nonzero cancels what can be cancelled. */
	int (*cancel)(void *data);
	void *data;
};
/* The members are copied.  A handler must not make a request, nor close the
 * connection while a function waits. */
void lpc_set_handlers(lpc_client *c, const struct lpc_handlers *h);

/* --- waiting for the answer ----------------------------------------------------- */

/* what: enum lp_list_what.  text NULL: all of them. */
int lpc_list(lpc_client *c, const char *text, unsigned what,
	     struct lp_package_list *out);
/* The installed packages that need it, ids and display names (either may be
 * NULL). */
int lpc_info(lpc_client *c, const char *id, struct lp_package *out,
	     struct lp_strings *needed_by_ids,
	     struct lp_strings *needed_by_names);
int lpc_files(lpc_client *c, const char *id, struct lp_strings *out);
/* flags: enum lp_plan_flags.  LP_FORCE_RUNNING is for root only. */
int lpc_plan(lpc_client *c, enum lpc_operation op, const char *const *ids,
	     size_t n, unsigned flags, struct lpc_plan **out);
/* The plan to install a package file.  The descriptor stays the caller's and
 * may be closed at once.  package (may be NULL) describes the package, also
 * when the plan fails because it is installed already or cannot be: its id
 * is NULL only when there is nothing to tell. */
int lpc_plan_file(lpc_client *c, int fd, unsigned flags,
		  struct lp_package *package, struct lpc_plan **out);
/* Give the administrator's password; good for LPP_AUTH_SECONDS.  LPC_EDENIED:
 * ask for it again.  LP_ELOCKED: none is taken for now, after too many wrong
 * ones or while another is checked; the text says it.  The library wipes its
 * own copies, the caller wipes password. */
int lpc_auth(lpc_client *c, const char *password);
int lpc_commit(lpc_client *c, const struct lpc_plan *plan);
int lpc_refresh(lpc_client *c);

struct lpc_state {
	int busy;		/* packages are being changed */
	unsigned authorized;	/* seconds until a password is needed */
	int64_t index_time;	/* of the package list; 0: there is none */
};
int lpc_get_state(lpc_client *c, struct lpc_state *out);
/* From now on the event handler is called, from lpc_process() or while a
 * function waits. */
int lpc_subscribe(lpc_client *c);

/* --- without waiting ---------------------------------------------------------------- */

/* The answer to a request.  Only the members it is about are filled; they
 * are freed when the function returns, unless it takes them away (and
 * leaves zeros or NULL). */
struct lpc_result {
	int status;
	const char *message;	/* of a failure */
	struct lp_package_list packages;	/* list; info and plan_file:
						 * one, or none */
	struct lp_strings needed_by_ids, needed_by_names;	/* info */
	struct lp_strings files;
	struct lpc_plan *plan;
	struct lpc_state state;		/* get_state; index_time also after
					 * refresh, authorized after auth */
};
/* May make the next request, or close the connection. */
typedef void (*lpc_done_fn)(lpc_client *c, struct lpc_result *r, void *data);

int lpc_fd(const lpc_client *c);
short lpc_poll_events(const lpc_client *c);
/* LP_OK, or LPC_ECLOSED or LPC_EPROTO when the connection is of no use any
 * more; a request that was running has got its answer then, too. */
int lpc_process(lpc_client *c);
int lpc_is_running(const lpc_client *c);

/* When one of these fails done is not called. */
int lpc_start_list(lpc_client *c, const char *text, unsigned what,
		   lpc_done_fn done, void *data);
int lpc_start_info(lpc_client *c, const char *id, lpc_done_fn done,
		   void *data);
int lpc_start_files(lpc_client *c, const char *id, lpc_done_fn done,
		    void *data);
int lpc_start_plan(lpc_client *c, enum lpc_operation op,
		   const char *const *ids, size_t n, unsigned flags,
		   lpc_done_fn done, void *data);
int lpc_start_plan_file(lpc_client *c, int fd, unsigned flags,
			lpc_done_fn done, void *data);
int lpc_start_auth(lpc_client *c, const char *password, lpc_done_fn done,
		   void *data);
int lpc_start_commit(lpc_client *c, const struct lpc_plan *plan,
		     lpc_done_fn done, void *data);
int lpc_start_refresh(lpc_client *c, lpc_done_fn done, void *data);
int lpc_start_get_state(lpc_client *c, lpc_done_fn done, void *data);
int lpc_start_subscribe(lpc_client *c, lpc_done_fn done, void *data);

/* Ask for the end of a running commit or refresh.  Its answer still comes:
 * LP_ECANCELLED, or LP_OK when it was too late. */
void lpc_cancel(lpc_client *c);

#ifdef __cplusplus
}
#endif

#endif

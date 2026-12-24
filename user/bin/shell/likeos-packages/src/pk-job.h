// LikeOS -- package programs: one change, from the button to the result.
//
// Makes the plan if there is none yet, asks for the administrator's
// password when the service wants it, asks to close a program that is in
// use and then goes on, follows the progress and tells how it ended.
//
// Copyright (C) 2026 The LikeOS Project

#ifndef PK_JOB_H
#define PK_JOB_H

#include <gtk/gtk.h>

#include "pk-store.h"

typedef struct {
	/* Something moved: job->progress, job->running. */
	void (*moved)(PkJob *job, gpointer data);
	/* The end; the job is freed afterwards.  LP_ECANCELLED: the user
	 * wanted it so. */
	void (*done)(PkJob *job, int status, const PkError *e, gpointer data);
	gpointer data;
} PkJobHandlers;

struct PkJob {
	PkStore *store;
	GtkWindow *parent;	/* of the dialogs */
	enum lpc_operation op;
	char **ids;		/* none: everything that has an update */
	char *name;		/* of the application; NULL: several */
	int fd;			/* a package file, or -1 */
	struct lpc_plan *plan;
	PkJobHandlers h;
	PkProgress progress;
	gboolean running;	/* the service is at work */
	gboolean stopping;	/* cancelled, the answer is not here yet */

	/* for pk-job.c */
	gboolean replanned;
	GtkWidget *dialog, *entry, *wrong, *confirm, *spinner;
};

/* One at a time: does nothing while store->job is there.  The plan, when
 * there is one, becomes the job's; fd stays the caller's.  It can be over
 * when this returns: store->job tells. */
void pk_job_start(PkStore *store, GtkWindow *parent, enum lpc_operation op,
		  const char *const *ids, const char *name, int fd,
		  struct lpc_plan *plan, const PkJobHandlers *h);
void pk_job_progress(PkJob *job, const struct lp_progress *p);
/* Give up, if that is still possible. */
void pk_job_cancel(PkJob *job);
void pk_job_free(PkJob *job);

#endif

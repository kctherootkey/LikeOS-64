// LikeOS -- package programs: the packages as the service last told them.
//
// Both windows show this and are told when it changes: after a change of
// the installed packages (by whomever), a new package list, or the service
// going away and coming back.
//
// Copyright (C) 2026 The LikeOS Project

#ifndef PK_STORE_H
#define PK_STORE_H

#include "pk-backend.h"
#include "pk-text.h"

typedef struct PkJob PkJob;

typedef struct {
	PkBackend *b;
	struct lp_package_list all;	/* by name; libraries and LikeOS too */
	gint64 index_time;		/* 0: there is no package list */
	gboolean loaded;		/* the first answer is here */
	gboolean lost;			/* the service is not there */
	/* The list from the network is on its way, until `all' is that of the
	 * new one. */
	gboolean fetching;
	gboolean fetch_failed;
	gboolean load_failed;		/* `all' is not what there is now */
	PkError error;			/* why, for fetch_failed */
	PkError load_error;		/* ... and for load_failed */
	PkJob *job;			/* the change under way (pk-job.h) */

	void (*changed)(gpointer data);
	gpointer data;
	guint soon;

	/* for pk-store.c */
	gboolean asked;			/* fetched without being asked */
	guint lists, answers;		/* asked for, and answered */
	guint wanted;			/* the first list after a fetch; 0 */
	gint64 fetched_time;
} PkStore;

PkStore *pk_store_new(PkBackend *b, void (*changed)(gpointer), gpointer data);
void pk_store_free(PkStore *s);
const struct lp_package *pk_store_find(const PkStore *s, const char *id);
/* Is it a part of LikeOS, not a package of its own? */
gboolean pk_store_is_part(const PkStore *s, const char *id);
/* The display name of a package or of a part of LikeOS. */
char *pk_store_name(const PkStore *s, const char *id);
/* Fetch the package list from the network. */
void pk_store_fetch(PkStore *s);
guint pk_store_updates(const PkStore *s);

#endif

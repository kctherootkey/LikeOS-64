// LikeOS -- package programs: everything they say about packages.
//
// Pure functions from what the service answers to words for people: sizes,
// versions, dates, what an installation brings, what a removal takes along
// and what it leaves and why, how far a change is, and every error in plain
// language.  No windows here, so all of it is tested on the build host.
//
// Copyright (C) 2026 The LikeOS Project

#ifndef PK_TEXT_H
#define PK_TEXT_H

#include <glib.h>

#include "likepkg/client.h"

/* "12.4 MB" */
char *pk_size(guint64 bytes);
/* The version without the package's own revision: "3.72.1-2" -> "3.72.1". */
char *pk_version_short(const char *version);
/* "2.16.2 → 2.17.0"; with the revisions when only they differ. */
char *pk_version_step(const char *from, const char *to);
/* "Today", "Yesterday" or "24 December 2026". */
char *pk_date(gint64 when, gint64 now);
/* "today at 14:02", "on 24 December 2026", "never". */
char *pk_date_time(gint64 when, gint64 now);

typedef enum {
	PK_CAN_INSTALL,		/* in the repository, not here */
	PK_CAN_UPDATE,		/* here, and a newer one there */
	PK_IS_INSTALLED
} PkState;
PkState pk_package_state(const struct lp_package *p);
const char *pk_state_name(PkState s);
/* Shown in the windows: an application, here or to be had. */
gboolean pk_is_application(const struct lp_package *p);
/* Does what is typed into a search field match it?  Every word has to be in
 * the name, the id, a text or the category. */
gboolean pk_matches(const struct lp_package *p, const char *needle);
/* By name, as people sort. */
int pk_compare(const struct lp_package *a, const struct lp_package *b);

/* A name for people of something an application needs, from its id, for when
 * no package tells one: "org.likeos.gtk3" -> "GTK 3". */
char *pk_dependency_name(const char *id);
/* Part of LikeOS, not a package of its own. */
gboolean pk_is_library_id(const char *id);

/* "A", "A and B", "A, B and C"; at most `max' of them, then "and 4 more". */
char *pk_join(const char *const *names, gsize n, gsize max);

/* --- what a change does -------------------------------------------------- */

typedef struct {
	char *title;		/* "Uninstall HexChat?" */
	char *removes;		/* what happens to the program itself */
	char *along;		/* what else goes, or NULL */
	char *stays;		/* what stays, or NULL */
	GPtrArray *because;	/* "Startup notification – needed by ..." */
	char *space;		/* how much room it makes */
} PkRemoval;
/* all: the packages as last listed.  What stays is explained by the
 * applications that need it, also when they do through a library. */
PkRemoval *pk_removal_text(const struct lpc_plan *plan, const char *id,
			   const struct lp_package_list *all);
void pk_removal_free(PkRemoval *r);

/* "Installing FileZilla", "FileZilla is installed", ... for an operation;
 * name NULL: several at once. */
char *pk_doing(enum lpc_operation op, const char *name);
char *pk_did(enum lpc_operation op, const char *name);
char *pk_could_not(enum lpc_operation op, const char *name);

/* Do two plans change the same packages in the same way? */
gboolean pk_plans_equal(const struct lpc_plan *a, const struct lpc_plan *b);

/* --- how far it is ----------------------------------------------------------- */

typedef struct {
	double fraction;	/* never goes back */
	char *text;		/* "Downloading: 4.2 MB of 12.1 MB" */
	gboolean can_cancel;
	gboolean downloads;	/* set before the start */
} PkProgress;
void pk_progress_begin(PkProgress *s, gboolean downloads);
void pk_progress_step(PkProgress *s, const struct lp_progress *p);
void pk_progress_clear(PkProgress *s);

/* --- errors --------------------------------------------------------------------- */

typedef struct {
	char *text;		/* what is wrong and what to do about it */
	char *detail;		/* the service's own words */
	gboolean again;		/* trying again may help */
} PkError;
void pk_error_set(PkError *e, int status, const char *message);
void pk_error_clear(PkError *e);
/* The service's words as a sentence: a capital letter, a full stop. */
char *pk_sentence(const char *s);

#endif

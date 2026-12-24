/*
 * backend.h - who does the work for the command likepkg
 *
 * root's own calls, and everything done to another tree with --root, go to
 * the package engine directly: that works without any service, also while
 * the system starts.  Everybody else asks the package service (likepkgd),
 * which wants the administrator's password before it changes something.
 * likepkg.c knows only this interface.
 *
 * Functions return LP_OK or another lp_status; errmsg() then has the text.
 * Results are freed with the functions of likepkg.h.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef LIKEPKG_BACKEND_H
#define LIKEPKG_BACKEND_H

#include <stddef.h>
#include <stdint.h>

#include "likepkg/likepkg.h"

struct be_options {
	const char *root;	/* engine only, as in struct lp_options */
	const char *keys;
	struct lp_tools tools;
	int read_only;
	void (*warn)(void *data, const char *text);
	void *data;
};

enum be_operation { BE_INSTALL, BE_UPDATE, BE_REMOVE, BE_ROLLBACK,
		    BE_AUTOREMOVE };

struct be_request {
	enum be_operation op;
	const struct lp_source *src;	/* fd >= 0 only for BE_INSTALL */
	size_t n;			/* BE_UPDATE: 0 is everything */
	unsigned flags;			/* enum lp_plan_flags */
};

struct be_plan {
	const struct lp_op **ops;
	size_t nops;
	const struct lp_kept **kept;
	size_t nkept;
	uint64_t download_size;
	int64_t size_change;
	void *priv;
};

struct backend {
	int (*open)(struct backend *be, const struct be_options *opt);
	void (*close)(struct backend *be);
	const char *(*errmsg)(struct backend *be);

	/* text NULL: no search, everything in what (enum lp_list_what) */
	int (*list)(struct backend *be, const char *text, unsigned what,
		    struct lp_package_list *out);
	int (*info)(struct backend *be, const char *id, struct lp_package *out,
		    struct lp_strings *needed_by);
	int (*file_info)(struct backend *be, int fd, struct lp_package *out);
	int (*files)(struct backend *be, const char *id,
		     struct lp_strings *out);
	int (*owner)(struct backend *be, const char *path, char **id);
	int (*verify)(struct backend *be, const char *id,
		      struct lp_problem_list *out);
	int64_t (*index_time)(struct backend *be);

	int (*plan)(struct backend *be, const struct be_request *req,
		    struct be_plan *out);
	void (*plan_free)(struct backend *be, struct be_plan *plan);
	/* Asks for the password when one is needed. */
	int (*execute)(struct backend *be, struct be_plan *plan,
		       lp_progress_fn fn, void *data);
	int (*refresh)(struct backend *be, lp_progress_fn fn, void *data);
	int (*recover)(struct backend *be, int *nrecovered);

	void *priv;
};

void backend_engine(struct backend *be);
void backend_service(struct backend *be);

#endif

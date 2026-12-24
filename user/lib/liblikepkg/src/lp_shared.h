/*
 * lp_shared.h - what shared.c offers besides the functions of likepkg.h
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef LP_SHARED_H
#define LP_SHARED_H

#include <stddef.h>

#include "likepkg/likepkg.h"

#define LP_COUNT(a) (sizeof(a) / sizeof((a)[0]))

/* The status of a word, LP_EIO for one that is not known. */
int lp_status_from_name(const char *name);

int lp_strings_add(struct lp_strings *s, const char *text);
int lp_dep_add(struct lp_dependency **v, size_t *n, const char *name,
	       const char *constraint);
/* A copy with memory of its own; src NULL: every string "". */
int lp_package_copy(struct lp_package *dst, const struct lp_package *src);

#endif

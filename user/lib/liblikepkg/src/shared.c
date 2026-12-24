/*
 * shared.c - what the engine and the client library of the package service
 * have in common: status words, and the public lists
 *
 * Needs nothing but the C library; compiled into both.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <stdlib.h>
#include <string.h>

#include "lp_shared.h"

/* --- status words ------------------------------------------------------------ */

static const struct {
	int status;
	const char *name, *text;
} g_status[] = {
	{ LP_OK, "OK", "no error" },
	{ LP_EINVAL, "EINVAL", "wrong argument" },
	{ LP_ENOMEM, "ENOMEM", "not enough memory" },
	{ LP_EIO, "EIO", "a file operation failed" },
	{ LP_EFORMAT, "EFORMAT", "not a valid package" },
	{ LP_ESIGNATURE, "ESIGNATURE", "the signature is missing or wrong" },
	{ LP_ECHECKSUM, "ECHECKSUM", "the contents are damaged" },
	{ LP_EARCH, "EARCH", "made for another kind of computer" },
	{ LP_ENOTFOUND, "ENOTFOUND", "no such package" },
	{ LP_EDEPENDS, "EDEPENDS", "a dependency cannot be satisfied" },
	{ LP_ENEEDED, "ENEEDED", "still needed by another package" },
	{ LP_ECONFLICT, "ECONFLICT", "something is in the way" },
	{ LP_ESPACE, "ESPACE", "not enough disk space" },
	{ LP_EBUSY, "EBUSY", "the program is running" },
	{ LP_ELOCKED, "ELOCKED", "another installation is running" },
	{ LP_EPROTECTED, "EPROTECTED", "part of LikeOS" },
	{ LP_EDATABASE, "EDATABASE", "the package database is damaged" },
	{ LP_ENETWORK, "ENETWORK", "the download failed" },
	{ LP_ECANCELLED, "ECANCELLED", "cancelled" },
	{ LP_EPERM, "EPERM", "only the administrator may do this" },
	{ LP_ESTALE, "ESTALE", "the installed packages changed meanwhile" },
	{ LP_ENOTHING, "ENOTHING", "nothing to do" },
};

const char *lp_strerror(int status)
{
	for (size_t i = 0; i < LP_COUNT(g_status); i++)
		if (g_status[i].status == status)
			return g_status[i].text;
	return "unknown error";
}

const char *lp_status_name(int status)
{
	for (size_t i = 0; i < LP_COUNT(g_status); i++)
		if (g_status[i].status == status)
			return g_status[i].name;
	return "EUNKNOWN";
}

int lp_status_from_name(const char *name)
{
	for (size_t i = 0; i < LP_COUNT(g_status); i++)
		if (!strcmp(g_status[i].name, name))
			return g_status[i].status;
	return LP_EIO;
}

/* --- lists of texts ---------------------------------------------------------- */

int lp_strings_add(struct lp_strings *s, const char *text)
{
	/* Grown at every power of two: the public struct has no capacity. */
	if ((s->n & (s->n - 1)) == 0) {
		size_t cap = s->n ? s->n * 2 : 1;
		char **v = realloc(s->v, cap * sizeof(*v));

		if (!v)
			return -1;
		s->v = v;
	}
	s->v[s->n] = strdup(text);
	if (!s->v[s->n])
		return -1;
	s->n++;
	return 0;
}

void lp_strings_free(struct lp_strings *s)
{
	if (!s)
		return;
	for (size_t i = 0; i < s->n; i++)
		free(s->v[i]);
	free(s->v);
	s->v = NULL;
	s->n = 0;
}

/* --- packages ---------------------------------------------------------------- */

/* The members that are strings, for the functions that treat all alike. */
static const size_t g_strings[] = {
#define M(name) offsetof(struct lp_package, name)
	M(id), M(name), M(version), M(architecture), M(publisher),
	M(summary), M(description), M(category), M(homepage), M(license),
	M(entrypoint), M(desktop_entry), M(icon), M(installed_version),
	M(previous_version), M(available_version), M(icon_file),
	M(icon_cde_file), M(screenshot_file),
#undef M
};

static char **member(struct lp_package *p, size_t i)
{
	return (char **)((char *)p + g_strings[i]);
}

static void deps_free(struct lp_dependency *v, size_t n)
{
	for (size_t i = 0; i < n; i++) {
		free(v[i].name);
		free(v[i].constraint);
	}
	free(v);
}

void lp_package_free(struct lp_package *p)
{
	if (!p)
		return;
	for (size_t i = 0; i < LP_COUNT(g_strings); i++)
		free(*member(p, i));
	deps_free(p->deps, p->ndeps);
	deps_free(p->provides, p->nprovides);
	memset(p, 0, sizeof(*p));
}

void lp_package_list_free(struct lp_package_list *l)
{
	if (!l)
		return;
	for (size_t i = 0; i < l->n; i++)
		lp_package_free(&l->v[i]);
	free(l->v);
	l->v = NULL;
	l->n = 0;
}

int lp_dep_add(struct lp_dependency **v, size_t *n, const char *name,
	       const char *constraint)
{
	struct lp_dependency *d;

	if ((*n & (*n - 1)) == 0) {
		d = realloc(*v, (*n ? *n * 2 : 1) * sizeof(*d));
		if (!d)
			return -1;
		*v = d;
	}
	d = &(*v)[*n];
	d->name = strdup(name);
	d->constraint = strdup(constraint);
	if (!d->name || !d->constraint) {
		free(d->name);
		free(d->constraint);
		return -1;
	}
	++*n;
	return 0;
}

/* src NULL: an empty package.  dst is overwritten, not freed. */
int lp_package_copy(struct lp_package *dst, const struct lp_package *src)
{
	int bad = 0;

	if (src)
		*dst = *src;
	else
		memset(dst, 0, sizeof(*dst));
	dst->deps = dst->provides = NULL;
	dst->ndeps = dst->nprovides = 0;
	for (size_t i = 0; i < LP_COUNT(g_strings); i++) {
		const char *s = src ? *member((struct lp_package *)src, i) : "";

		*member(dst, i) = strdup(s ? s : "");
		bad |= !*member(dst, i);
	}
	for (size_t i = 0; src && i < src->ndeps && !bad; i++)
		bad |= lp_dep_add(&dst->deps, &dst->ndeps, src->deps[i].name,
				  src->deps[i].constraint);
	for (size_t i = 0; src && i < src->nprovides && !bad; i++)
		bad |= lp_dep_add(&dst->provides, &dst->nprovides,
				  src->provides[i].name,
				  src->provides[i].constraint);
	if (bad)
		lp_package_free(dst);
	return bad ? -1 : 0;
}

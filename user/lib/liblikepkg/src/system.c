/*
 * system.c - what LikeOS itself provides, as the package org.likeos.system
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <stdlib.h>
#include <string.h>

#include "lp_internal.h"

static int set(char **member, const char *text)
{
	char *s = strdup(text);

	if (!s)
		return -1;
	free(*member);
	*member = s;
	return 0;
}

static int read_json(lp_ctx *lp, const struct lp_json *root, struct lp_pkg *k)
{
	static const char wrong[] = LP_SYSTEM_JSON " is not valid";
	const struct lp_json *format = lp_json_get(root, "format");
	const struct lp_json *ver = lp_json_get(root, "version");
	const struct lp_json *prov = lp_json_get(root, "provides");

	if (!format || format->type != LP_JSON_INT || format->num != 1 ||
	    !ver || ver->type != LP_JSON_STRING ||
	    !lp_version_valid(ver->str) || !prov ||
	    prov->type != LP_JSON_ARRAY)
		return lp_fail(lp, LP_EFORMAT, "%s", wrong);
	if (set(&k->p.version, ver->str))
		return lp_nomem(lp);
	for (const struct lp_json *j = prov->child; j; j = j->next) {
		const struct lp_json *n = lp_json_get(j, "name");
		const struct lp_json *v = lp_json_get(j, "version");

		if (!n || n->type != LP_JSON_STRING || !lp_id_valid(n->str) ||
		    !v || v->type != LP_JSON_STRING ||
		    !lp_version_valid(v->str))
			return lp_fail(lp, LP_EFORMAT, "%s", wrong);
		if (lp_dep_add(&k->p.provides, &k->p.nprovides, n->str,
			       v->str))
			return lp_nomem(lp);
	}
	return LP_OK;
}

int lp_system(lp_ctx *lp, const struct lp_pkg **out)
{
	struct lp_json_doc doc;
	struct lp_pkg *k;
	char *text;
	size_t n;
	int r;

	*out = lp->sys;
	if (lp->sys)
		return LP_OK;
	k = lp_pkg_new();
	if (!k || set(&k->p.id, LP_SYSTEM_ID) || set(&k->p.name, "LikeOS") ||
	    set(&k->p.version, "0") || set(&k->p.category, "System") ||
	    set(&k->p.publisher, "The LikeOS Project") ||
	    set(&k->p.architecture, "x86_64") ||
	    set(&k->p.summary, "The operating system itself")) {
		lp_pkg_free(k);
		return lp_nomem(lp);
	}
	k->p.kind = LP_SYSTEM;
	k->p.installed = k->p.is_explicit = 1;
	r = lpf_read(lp, LP_SYSTEM_JSON, 4u << 20, &text, &n);
	if (!r) {
		r = lp_json_parse(lp, text, n, &doc);
		if (r == LP_EFORMAT)
			r = lp_fail(lp, r, LP_SYSTEM_JSON ": %s", lp->err);
		if (!r) {
			r = read_json(lp, doc.root, k);
			lp_json_free(&doc);
		}
		free(text);
	} else if (r == LP_ENOTFOUND) {
		r = LP_OK;	/* a system that provides nothing */
	}
	if (!r && set(&k->p.installed_version, k->p.version))
		r = lp_nomem(lp);
	if (r) {
		lp_pkg_free(k);
		return r;
	}
	*out = lp->sys = k;
	return LP_OK;
}

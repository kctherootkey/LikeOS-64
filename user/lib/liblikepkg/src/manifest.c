/*
 * manifest.c - what a package says about itself
 *
 * Everything a manifest can ask for is checked here once, above all where
 * it wants to put files: the rest of the engine relies on it.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <stdlib.h>
#include <string.h>

#include "lp_internal.h"

struct lp_pkg *lp_pkg_new(void)
{
	struct lp_pkg *k = calloc(1, sizeof(*k));

	if (k && lp_package_copy(&k->p, NULL)) {
		free(k);
		return NULL;
	}
	if (k)
		k->refs = 1;
	return k;
}

struct lp_pkg *lp_pkg_ref(struct lp_pkg *k)
{
	k->refs++;
	return k;
}

void lp_pkg_free(struct lp_pkg *k)
{
	if (!k || --k->refs > 0)
		return;
	lp_package_free(&k->p);
	lp_strings_free(&k->conflicts);
	for (size_t i = 0; i < k->ninst; i++) {
		free(k->inst[i].path);
		free(k->inst[i].source);
	}
	free(k->inst);
	free(k->file);
	free(k->repo);
	free(k);
}

void lp_pkgs_free(struct lp_pkgs *s)
{
	for (size_t i = 0; i < s->n; i++)
		lp_pkg_free(s->v[i]);
	free(s->v);
	memset(s, 0, sizeof(*s));
}

int lp_pkgs_add(struct lp_pkgs *s, struct lp_pkg *p)
{
	if (LP_GROW(s->v, s->cap, s->n))
		return -1;
	s->v[s->n++] = p;
	return 0;
}

static int cmp_pkg(const void *a, const void *b)
{
	return strcmp((*(struct lp_pkg *const *)a)->p.id,
		      (*(struct lp_pkg *const *)b)->p.id);
}

void lp_pkgs_sort(struct lp_pkgs *s)
{
	if (s->n > 1)
		qsort(s->v, s->n, sizeof(*s->v), cmp_pkg);
}

struct lp_pkg *lp_pkgs_find(const struct lp_pkgs *s, const char *id)
{
	size_t lo = 0, hi = s->n;

	while (lo < hi) {
		size_t mid = lo + (hi - lo) / 2;
		int d = strcmp(id, s->v[mid]->p.id);

		if (!d)
			return s->v[mid];
		if (d < 0)
			hi = mid;
		else
			lo = mid + 1;
	}
	return NULL;
}

/* --- places --------------------------------------------------------------- */

char *lp_base_dir(const struct lp_package *p)
{
	static const char prefix[] = "org.likeos.lib.";
	const char *name = p->id;

	if (p->kind == LP_APPLICATION)
		return lp_fmt(LP_APPLICATIONS "/%s", p->id);
	if (!strncmp(name, prefix, sizeof(prefix) - 1))
		name += sizeof(prefix) - 1;
	return lp_fmt(LP_LIBRARIES "/%s", name);
}

char *lp_version_dir(const struct lp_package *p, const char *version)
{
	char *base = lp_base_dir(p), *r;

	if (!base)
		return NULL;
	r = lp_fmt("%s/versions/%s", base, version);
	free(base);
	return r;
}

int lp_is_version_dir(const char *path)
{
	const char *s, *e;

	if (lp_path_in(path, LP_APPLICATIONS))
		s = path + sizeof(LP_APPLICATIONS) - 1;
	else if (lp_path_in(path, LP_LIBRARIES))
		s = path + sizeof(LP_LIBRARIES) - 1;
	else
		return 0;
	if (*s++ != '/')
		return 0;
	e = strchr(s, '/');
	if (!e || e == s || *s == '.' || strncmp(e, "/versions/", 10))
		return 0;
	return lp_version_valid(e + 10);
}

/* The path split at its slashes, into buf (which may be path itself); the
 * count, or -1. */
static int split_path(const char *path, char *buf, size_t cap, char **comp,
		      int max)
{
	int n = 0;
	char *p;

	if (path[0] != '/' || strlen(path) >= cap)
		return -1;
	if (buf != path)
		strcpy(buf, path);
	p = buf;
	while (p) {
		*p++ = '\0';
		if (n == max)
			return -1;
		comp[n++] = p;
		p = strchr(p, '/');
	}
	for (int i = 0; i < n; i++)
		if (!lp_component_ok(comp[i]))
			return -1;
	return n;
}

static int has_suffix(const char *s, const char *suffix)
{
	size_t a = strlen(s), b = strlen(suffix);

	return a > b && !strcmp(s + a - b, suffix);
}

static int is_man(char **c, int n)
{
	return n == 5 && !strcmp(c[1], "share") && !strcmp(c[2], "man") &&
	       !strncmp(c[3], "man", 3) && c[3][3] >= '1' && c[3][3] <= '8' &&
	       !c[3][4];
}

/* Directories of the system, also when this one lacks them. */
static int reserved(const char *where, const char *name)
{
	static const char *const share[] = {
		"applications", "icons", "man", "mime", "glib-2.0", "dbus-1",
		"likeos", "fonts", "locale", "themes", "zoneinfo", "xml",
	};

	if (!strcmp(where, "lib"))
		return !strcmp(name, "likeos") || strstr(name, ".so") != NULL;
	for (size_t i = 0; i < LP_COUNT(share); i++)
		if (!strcmp(name, share[i]))
			return 1;
	return 0;
}

static int path_ok(enum lp_inst_kind kind, enum lp_kind type, const char *path)
{
	static const char *const no_etc[] = {
		"likeos", "ssl", "pam.d", "X11", "lightdm", "dbus-1",
	};
	char buf[LP_ENTRY_MAX + 1], *c[64];
	int n;

	if (kind == LP_INST_SHORTCUT)
		return lp_component_ok(path) && has_suffix(path, ".desktop") &&
		       path[0] != '.';
	n = split_path(path, buf, sizeof(buf), c, 64);
	if (n < 3)
		return 0;
	if (kind == LP_INST_CONFIG) {
		if (strcmp(c[0], "etc") || has_suffix(path, ".lpkg-new"))
			return 0;
		for (size_t i = 0; i < LP_COUNT(no_etc); i++)
			if (!strcmp(c[1], no_etc[i]))
				return 0;
		return 1;
	}
	if (strcmp(c[0], "usr"))
		return 0;
	if (is_man(c, n))
		return 1;
	if (kind == LP_INST_COPY)
		return (n == 4 && !strcmp(c[1], "share") &&
			!strcmp(c[2], "applications") &&
			has_suffix(c[3], ".desktop")) ||
		       (n == 5 && !strcmp(c[1], "share") &&
			((!strcmp(c[2], "glib-2.0") &&
			  !strcmp(c[3], "schemas") &&
			  has_suffix(c[4], ".xml")) ||
			 (!strcmp(c[2], "mime") && !strcmp(c[3], "packages") &&
			  has_suffix(c[4], ".xml")) ||
			 (!strcmp(c[2], "dbus-1") &&
			  !strcmp(c[3], "services") &&
			  has_suffix(c[4], ".service"))));
	/* links */
	if (n == 3 && (!strcmp(c[1], "bin") || !strcmp(c[1], "sbin") ||
		       !strcmp(c[1], "libexec")))
		return 1;
	if (n == 3 && (!strcmp(c[1], "lib") || !strcmp(c[1], "share")))
		return !reserved(c[1], c[2]);
	if (n == 5 && !strcmp(c[1], "lib") && !strcmp(c[2], "likeos") &&
	    !strcmp(c[3], "lib"))
		return type == LP_LIBRARY && strstr(c[4], ".so") != NULL;
	return n == 7 && !strcmp(c[1], "share") && !strcmp(c[2], "icons");
}

/* --- reading ---------------------------------------------------------------- */

struct reader {
	lp_ctx *lp;
	const char *what;
	int status;
};

static int bad(struct reader *r, const char *key, const char *why)
{
	if (!r->status)
		r->status = lp_fail(r->lp, LP_EFORMAT, "%s: \"%s\": %s",
				    r->what, key, why);
	return -1;
}

static int only(struct reader *r, const struct lp_json *o,
		const char *const *names, size_t n)
{
	for (const struct lp_json *c = o->child; c; c = c->next) {
		size_t i;

		for (i = 0; i < n; i++)
			if (!strcmp(c->key, names[i]))
				break;
		if (i == n) {
			if (!r->status)
				r->status = lp_fail(r->lp, LP_EFORMAT,
						    "%s: unknown entry "
						    "\"%.80s\"",
						    r->what, c->key);
			return -1;
		}
	}
	return 0;
}

enum { REQUIRED = 1, LINES = 2 };

static void text(struct reader *r, const struct lp_json *o, const char *key,
		 int flags, size_t max, char **out)
{
	const struct lp_json *j = lp_json_get(o, key);
	char *s;

	if (r->status)
		return;
	if (!j) {
		if (flags & REQUIRED)
			bad(r, key, "missing");
		return;
	}
	if (j->type != LP_JSON_STRING) {
		bad(r, key, "not a text");
		return;
	}
	if (((flags & REQUIRED) && !j->str[0]) || strlen(j->str) > max) {
		bad(r, key, j->str[0] ? "too long" : "empty");
		return;
	}
	for (const char *p = j->str; *p; p++) {
		unsigned char c = (unsigned char)*p;

		if (c == 0x7f || (c < 0x20 && !((flags & LINES) &&
						(c == '\n' || c == '\t')))) {
			bad(r, key, "holds a control byte");
			return;
		}
	}
	s = strdup(j->str);
	if (!s) {
		r->status = lp_nomem(r->lp);
		return;
	}
	free(*out);
	*out = s;
}

static int64_t number(struct reader *r, const struct lp_json *o,
		      const char *key)
{
	const struct lp_json *j = lp_json_get(o, key);

	if (r->status)
		return 0;
	if (!j || j->type != LP_JSON_INT || j->num < 0) {
		bad(r, key, j ? "not a number" : "missing");
		return 0;
	}
	return j->num;
}

static const struct lp_json *list(struct reader *r, const struct lp_json *o,
				  const char *key, int required)
{
	const struct lp_json *j = lp_json_get(o, key);

	if (r->status)
		return NULL;
	if (!j) {
		if (required)
			bad(r, key, "missing");
		return NULL;
	}
	if (j->type != LP_JSON_ARRAY) {
		bad(r, key, "not a list");
		return NULL;
	}
	return j->child;
}

static void pairs(struct reader *r, const struct lp_json *o, const char *key,
		  int required, int provides, struct lp_package *p)
{
	static const char *const names[] = { "name", "version" };
	struct lp_dependency **v = provides ? &p->provides : &p->deps;
	size_t *n = provides ? &p->nprovides : &p->ndeps;

	for (const struct lp_json *j = list(r, o, key, required);
	     j && !r->status; j = j->next) {
		const struct lp_json *name = lp_json_get(j, "name");
		const struct lp_json *ver = lp_json_get(j, "version");

		if (j->type != LP_JSON_OBJECT) {
			bad(r, key, "not a list of objects");
			return;
		}
		if (only(r, j, names, 2))
			return;
		if (!name || name->type != LP_JSON_STRING ||
		    !lp_id_valid(name->str) || !strcmp(name->str, p->id)) {
			bad(r, key, "wrong package name");
			return;
		}
		if ((ver && ver->type != LP_JSON_STRING) ||
		    (provides && (!ver || !lp_version_valid(ver->str))) ||
		    (!provides && ver && !lp_constraint_valid(ver->str))) {
			bad(r, key, "wrong version");
			return;
		}
		for (size_t i = 0; i < *n; i++)
			if (!strcmp((*v)[i].name, name->str)) {
				bad(r, key, "a package appears twice");
				return;
			}
		if (lp_dep_add(v, n, name->str, ver ? ver->str : ""))
			r->status = lp_nomem(r->lp);
	}
}

static int cmp_inst(const void *a, const void *b)
{
	return strcmp(((const struct lp_inst *)a)->path,
		      ((const struct lp_inst *)b)->path);
}

static void install_list(struct reader *r, const struct lp_json *o,
			 struct lp_pkg *k)
{
	static const char *const names[] = { "kind", "path", "source" };
	static const char *const kinds[] = { "link", "copy", "config",
					     "shortcut" };
	size_t cap = 0;

	for (const struct lp_json *j = list(r, o, "install", 1);
	     j && !r->status; j = j->next) {
		struct lp_inst *in;
		char *kind = NULL, buf[LP_ENTRY_MAX + 2], *c[128];
		size_t i;

		if (j->type != LP_JSON_OBJECT) {
			bad(r, "install", "not a list of objects");
			return;
		}
		if (only(r, j, names, 3))
			return;
		if (LP_GROW(k->inst, cap, k->ninst)) {
			r->status = lp_nomem(r->lp);
			return;
		}
		in = &k->inst[k->ninst];
		memset(in, 0, sizeof(*in));
		k->ninst++;
		text(r, j, "kind", REQUIRED, 20, &kind);
		text(r, j, "path", REQUIRED, LP_ENTRY_MAX, &in->path);
		text(r, j, "source", REQUIRED, LP_ENTRY_MAX - 6, &in->source);
		if (r->status) {
			free(kind);
			return;
		}
		for (i = 0; i < LP_COUNT(kinds); i++)
			if (!strcmp(kind, kinds[i]))
				break;
		free(kind);
		if (i == LP_COUNT(kinds)) {
			bad(r, "install", "unknown kind");
			return;
		}
		in->kind = (enum lp_inst_kind)i;
		if (!path_ok(in->kind, k->p.kind, in->path)) {
			if (!r->status)
				r->status = lp_fail(r->lp, LP_EFORMAT,
						    "%s: a %s must not be "
						    "installed at \"%.200s\"",
						    r->what, kinds[i],
						    in->path);
			return;
		}
		snprintf(buf, sizeof(buf), "/%s", in->source);
		if (split_path(buf, buf, sizeof(buf), c, 128) < 1 ||
		    !strcmp(c[0], LP_META)) {
			bad(r, "source", "wrong path");
			return;
		}
		if (in->kind == LP_INST_SHORTCUT) {
			char *full = lp_fmt("/etc/skel/Desktop/%s", in->path);

			if (!full) {
				r->status = lp_nomem(r->lp);
				return;
			}
			free(in->path);
			in->path = full;
		}
	}
	if (r->status || k->ninst < 2)
		return;
	qsort(k->inst, k->ninst, sizeof(*k->inst), cmp_inst);
	for (size_t i = 1; i < k->ninst; i++)
		if (!strcmp(k->inst[i - 1].path, k->inst[i].path)) {
			bad(r, "install", "a path appears twice");
			return;
		}
}

static int icon_ok(const char *s)
{
	return !s[strspn(s, "abcdefghijklmnopqrstuvwxyz"
			    "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-")] &&
	       s[0] != '.';
}

int lp_manifest_parse(lp_ctx *lp, const struct lp_json *root, const char *what,
		      int in_index, struct lp_pkg **out)
{
	static const char *const names[] = {
		"format", "id", "name", "version", "architecture", "type",
		"publisher", "summary", "description", "category", "homepage",
		"license", "built", "installed_size", "dependencies",
		"provides", "conflicts", "entrypoint", "desktop_entry", "icon",
		"install",
	};
	static const char *const categories[] = {
		"Network", "Office", "Development", "Graphics", "Multimedia",
		"Utilities", "System", "Libraries",
	};
	struct reader r = { .lp = lp, .what = what };
	struct lp_pkg *k;
	struct lp_package *p;
	const struct lp_json *j;
	char *type = NULL;

	*out = NULL;
	if (root->type != LP_JSON_OBJECT)
		return lp_fail(lp, LP_EFORMAT, "%s: not an object", what);
	/* First of all: a later format may differ in everything else. */
	if (number(&r, root, "format") != 1 || r.status)
		return r.status ? r.status :
				  lp_fail(lp, LP_EFORMAT, "%s: made for a "
					  "newer version of LikeOS", what);
	/* An index leaves "install" out: LP_COUNT - 1 names. */
	if (only(&r, root, names, LP_COUNT(names) - (in_index ? 1 : 0)))
		return r.status;
	k = lp_pkg_new();
	if (!k)
		return lp_nomem(lp);
	p = &k->p;
	text(&r, root, "id", REQUIRED, 100, &p->id);
	if (!r.status && !lp_id_valid(p->id))
		bad(&r, "id", "not a package name");
	text(&r, root, "name", REQUIRED, 200, &p->name);
	text(&r, root, "version", REQUIRED, 64, &p->version);
	if (!r.status && !lp_version_valid(p->version))
		bad(&r, "version", "not a version");
	text(&r, root, "architecture", REQUIRED, 32, &p->architecture);
	text(&r, root, "type", REQUIRED, 32, &type);
	if (!r.status) {
		if (!strcmp(type, "application"))
			p->kind = LP_APPLICATION;
		else if (!strcmp(type, "library"))
			p->kind = LP_LIBRARY;
		else
			bad(&r, "type", "neither application nor library");
	}
	free(type);
	text(&r, root, "publisher", REQUIRED, 200, &p->publisher);
	text(&r, root, "summary", REQUIRED, 500, &p->summary);
	text(&r, root, "description", REQUIRED | LINES, 65536,
	     &p->description);
	text(&r, root, "license", REQUIRED, 500, &p->license);
	text(&r, root, "category", 0, 32, &p->category);
	if (!r.status && p->category[0]) {
		size_t i;

		for (i = 0; i < LP_COUNT(categories); i++)
			if (!strcmp(p->category, categories[i]))
				break;
		if (i == LP_COUNT(categories))
			bad(&r, "category", "unknown");
	}
	text(&r, root, "homepage", 0, 1000, &p->homepage);
	if (!r.status && p->homepage[0] &&
	    strncmp(p->homepage, "https://", 8) &&
	    strncmp(p->homepage, "http://", 7))
		bad(&r, "homepage", "not a web address");
	k->built = number(&r, root, "built");
	p->installed_size = (uint64_t)number(&r, root, "installed_size");
	pairs(&r, root, "dependencies", 1, 0, p);
	pairs(&r, root, "provides", 0, 1, p);
	for (j = list(&r, root, "conflicts", 0); j && !r.status; j = j->next) {
		if (j->type != LP_JSON_STRING || !lp_id_valid(j->str) ||
		    !strcmp(j->str, p->id) ||
		    lp_strings_has(&k->conflicts, j->str))
			bad(&r, "conflicts", "wrong package name");
		else
			for (size_t i = 0; i < p->ndeps; i++)
				if (!strcmp(p->deps[i].name, j->str))
					bad(&r, "conflicts",
					    "also a dependency");
		if (!r.status && lp_strings_add(&k->conflicts, j->str))
			r.status = lp_nomem(lp);
	}
	text(&r, root, "entrypoint", 0, LP_ENTRY_MAX - 6, &p->entrypoint);
	if (!r.status && p->entrypoint[0]) {
		char buf[LP_ENTRY_MAX + 2], *c[128];

		snprintf(buf, sizeof(buf), "/%s", p->entrypoint);
		if (split_path(buf, buf, sizeof(buf), c, 128) < 1)
			bad(&r, "entrypoint", "wrong path");
	}
	text(&r, root, "desktop_entry", 0, 255, &p->desktop_entry);
	if (!r.status && p->desktop_entry[0] &&
	    !path_ok(LP_INST_SHORTCUT, p->kind, p->desktop_entry))
		bad(&r, "desktop_entry", "not the name of a desktop entry");
	text(&r, root, "icon", 0, 200, &p->icon);
	if (!r.status && !icon_ok(p->icon))
		bad(&r, "icon", "not the name of an icon");
	if (!r.status && p->kind == LP_LIBRARY) {
		char *base = lp_base_dir(p);

		if (!base)
			r.status = lp_nomem(lp);
		else if (!strcmp(base, LP_LIBRARIES "/lib") ||
			 !strcmp(base, LP_LIBRARIES "/efi"))
			bad(&r, "id", "a reserved name");
		free(base);
	}
	if (!in_index)
		install_list(&r, root, k);
	if (r.status) {
		lp_pkg_free(k);
		return r.status;
	}
	*out = k;
	return LP_OK;
}

int lp_manifest_read(lp_ctx *lp, const char *data, size_t n, const char *what,
		     struct lp_pkg **out)
{
	struct lp_json_doc doc;
	int r = lp_json_parse(lp, data, n, &doc);

	*out = NULL;
	if (r)
		return r == LP_EFORMAT ? lp_fail(lp, r, "%s: %s", what,
						 lp->err) : r;
	r = lp_manifest_parse(lp, doc.root, what, 0, out);
	lp_json_free(&doc);
	return r;
}

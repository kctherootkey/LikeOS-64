/*
 * query.c - questions that change nothing
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "lp_internal.h"

static int set(char **member, char *text)
{
	if (!text)
		return -1;
	free(*member);
	*member = text;
	return 0;
}

/* The picture an installed version brought, else the repository's. */
static int picture(lp_ctx *lp, const struct lp_pkg *inst, const char *id,
		   const char *file, const char *kind, char **member)
{
	char *path = NULL;
	int bad;

	if (inst) {
		char *dir = lp_version_dir(&inst->p, inst->p.version);

		path = dir ? lp_fmt("%s/" LP_META "/metadata/%s", dir, file) :
			     NULL;
		free(dir);
		if (!path)
			return -1;
		if (lpf_exists(lp, path) != 1) {
			free(path);
			path = NULL;
		}
	}
	if (!path) {
		path = lp_picture_path(id, kind);
		if (!path)
			return -1;
		if (lpf_exists(lp, path) != 1) {
			free(path);
			return 0;
		}
	}
	bad = set(member, lpf_host_path(lp, path));
	free(path);
	return bad;
}

int lp_fill(lp_ctx *lp, const struct lp_pkg *base, const struct lp_pkg *inst,
	    const struct lp_pkg *avail, struct lp_package *out)
{
	const char *id = base->p.id;
	int bad;

	if (lp_package_copy(out, &base->p))
		return lp_nomem(lp);
	out->installed = inst != NULL;
	out->is_explicit = inst ? inst->p.is_explicit : 0;
	out->install_date = inst ? inst->p.install_date : 0;
	bad = set(&out->installed_version,
		  strdup(inst ? inst->p.version : "")) ||
	      set(&out->previous_version,
		  strdup(inst ? inst->p.previous_version : "")) ||
	      set(&out->available_version,
		  strdup(avail ? avail->p.version : ""));
	out->available = avail != NULL;
	out->download_size = avail ? avail->file_size : 0;
	out->update = inst && avail &&
		      lp_version_cmp(avail->p.version, inst->p.version) > 0;
	bad = bad ||
	      picture(lp, inst, id, "icon.png", "icon", &out->icon_file) ||
	      picture(lp, inst, id, "icon-cde.png", "cde",
		      &out->icon_cde_file) ||
	      picture(lp, inst, id, "screenshot.png", "shot",
		      &out->screenshot_file);
	if (bad) {
		lp_package_free(out);
		return lp_nomem(lp);
	}
	return LP_OK;
}

static int cmp_name(const void *a, const void *b)
{
	const struct lp_package *x = a, *y = b;
	int d = strcasecmp(x->name, y->name);

	return d ? d : strcmp(x->id, y->id);
}

static int has_text(const struct lp_package *p, const char *text)
{
	return strcasestr(p->name, text) || strcasestr(p->id, text) ||
	       strcasestr(p->summary, text) ||
	       strcasestr(p->description, text);
}

static int list(lp_ctx *lp, unsigned what, const char *text,
		struct lp_package_list *out)
{
	const struct lp_index *ix;
	const struct lp_pkg *sys;
	struct lp_pkgs in;
	size_t cap = 0;
	int r;

	memset(out, 0, sizeof(*out));
	r = lp_index(lp, &ix);
	if (r)
		return r;
	r = lp_db_load(lp, &in);
	if (r)
		return r;
	for (size_t i = 0; i < in.n + ix->pkgs.n && !r; i++) {
		const struct lp_pkg *inst, *avail, *k;

		if (i < in.n) {
			inst = k = in.v[i];
			avail = lp_pkgs_find(&ix->pkgs, k->p.id);
			if (!(what & LP_LIST_INSTALLED) &&
			    !((what & LP_LIST_AVAILABLE) && avail) &&
			    !((what & LP_LIST_UPDATES) && avail &&
			      lp_version_cmp(avail->p.version,
					     k->p.version) > 0))
				continue;
		} else {
			avail = k = ix->pkgs.v[i - in.n];
			inst = NULL;
			if (!(what & LP_LIST_AVAILABLE) ||
			    lp_pkgs_find(&in, k->p.id))
				continue;
		}
		if ((k->p.kind == LP_LIBRARY && !(what & LP_LIST_LIBRARIES)) ||
		    (text && !has_text(&k->p, text)))
			continue;
		if (LP_GROW(out->v, cap, out->n)) {
			r = lp_nomem(lp);
			break;
		}
		r = lp_fill(lp, k, inst, avail, &out->v[out->n]);
		if (!r)
			out->n++;
	}
	if (!r && (what & LP_LIST_SYSTEM)) {
		r = lp_system(lp, &sys);
		if (!r && (!text || has_text(&sys->p, text))) {
			if (LP_GROW(out->v, cap, out->n))
				r = lp_nomem(lp);
			else
				r = lp_fill(lp, sys, sys, NULL,
					    &out->v[out->n]);
			if (!r)
				out->n++;
		}
	}
	lp_pkgs_free(&in);
	if (r)
		lp_package_list_free(out);
	else if (out->n > 1)
		qsort(out->v, out->n, sizeof(*out->v), cmp_name);
	return r;
}

int lp_list(lp_ctx *lp, unsigned what, struct lp_package_list *out)
{
	return list(lp, what, NULL, out);
}

int lp_search(lp_ctx *lp, const char *text, unsigned what,
	      struct lp_package_list *out)
{
	return list(lp, what, text, out);
}

int lp_info(lp_ctx *lp, const char *id, struct lp_package *out)
{
	const struct lp_index *ix;
	const struct lp_pkg *k, *avail, *sys;
	struct lp_pkgs in;
	int r;

	memset(out, 0, sizeof(*out));
	if (!strcmp(id, LP_SYSTEM_ID)) {
		r = lp_system(lp, &sys);
		return r ? r : lp_fill(lp, sys, sys, NULL, out);
	}
	r = lp_index(lp, &ix);
	if (!r)
		r = lp_db_load(lp, &in);
	if (r)
		return r;
	k = lp_pkgs_find(&in, id);
	avail = lp_pkgs_find(&ix->pkgs, id);
	if (k || avail)
		r = lp_fill(lp, k ? k : avail, k, avail, out);
	else
		r = lp_fail(lp, LP_ENOTFOUND, "there is no package %.100s",
			    id);
	lp_pkgs_free(&in);
	return r;
}

/* Load the installed packages and find one; *in is to be freed on LP_OK. */
static int need_installed(lp_ctx *lp, const char *id, struct lp_pkgs *in,
			  const struct lp_pkg **k)
{
	int r = lp_db_load(lp, in);

	if (r)
		return r;
	*k = lp_pkgs_find(in, id);
	if (*k)
		return LP_OK;
	lp_pkgs_free(in);
	return lp_fail(lp, LP_ENOTFOUND, "%.100s is not installed", id);
}

int lp_required_by(lp_ctx *lp, const char *id, struct lp_strings *out)
{
	const struct lp_pkg *k, *sys;
	struct lp_pkgs in;
	int r;

	memset(out, 0, sizeof(*out));
	r = lp_system(lp, &sys);
	if (!r)
		r = need_installed(lp, id, &in, &k);
	if (r)
		return r;
	if (lp_needed_by(&in, sys, k, out)) {
		lp_strings_free(out);
		r = lp_nomem(lp);
	}
	lp_pkgs_free(&in);
	return r;
}

int lp_files(lp_ctx *lp, const char *id, struct lp_strings *out)
{
	const struct lp_pkg *k;
	struct lp_pkgs in;
	struct lp_rows rows;
	int r;

	memset(out, 0, sizeof(*out));
	r = need_installed(lp, id, &in, &k);
	if (r)
		return r;
	lp_pkgs_free(&in);
	r = lp_db_rows(lp, id, NULL, &rows);
	if (r)
		return r;
	for (size_t i = 0; i < rows.n && !r; i++)
		if (lp_strings_add(out, rows.v[i].path))
			r = lp_nomem(lp);
	lp_rows_free(&rows);
	if (r)
		lp_strings_free(out);
	return r;
}

int lp_owner(lp_ctx *lp, const char *path, char **id)
{
	int r;

	*id = NULL;
	if (path[0] != '/')
		return lp_fail(lp, LP_EINVAL, "%.200s: not an absolute path",
			       path);
	r = lp_db_owner(lp, path, id);
	if (!r && !*id)
		r = lp_fail(lp, LP_ENOTFOUND, "%.200s belongs to no package",
			    path);
	return r;
}

int lp_file_info(lp_ctx *lp, int fd, struct lp_package *out)
{
	const struct lp_index *ix;
	struct lp_pkgfile *f;
	struct lp_pkgs in;
	int r;

	memset(out, 0, sizeof(*out));
	r = lp_index(lp, &ix);
	if (!r)
		r = lp_take_file(lp, fd, &f);
	if (r)
		return r;
	r = lp_db_load(lp, &in);
	if (!r) {
		r = lp_fill(lp, f->pkg, lp_pkgs_find(&in, f->pkg->p.id),
			    lp_pkgs_find(&ix->pkgs, f->pkg->p.id), out);
		lp_pkgs_free(&in);
	}
	lp_pkgfile_free(f);
	return r;
}

/* --- verifying --------------------------------------------------------------------- */

struct problems {
	lp_ctx *lp;
	struct lp_problem_list *out;
	size_t cap;
	const char *id;
};

static int problem(struct problems *p, const char *path, const char *text)
{
	struct lp_problem *v;

	if (LP_GROW(p->out->v, p->cap, p->out->n))
		return lp_nomem(p->lp);
	v = &p->out->v[p->out->n++];
	v->id = strdup(p->id);
	v->path = strdup(path);
	v->text = strdup(text);
	return v->id && v->path && v->text ? LP_OK : lp_nomem(p->lp);
}

void lp_problem_list_free(struct lp_problem_list *l)
{
	if (!l)
		return;
	for (size_t i = 0; i < l->n; i++) {
		free(l->v[i].id);
		free(l->v[i].path);
		free(l->v[i].text);
	}
	free(l->v);
	l->v = NULL;
	l->n = 0;
}

/* The signed list of a version on disk: is it still the signed one? */
static int verify_list(struct problems *p, const struct lp_package *k,
		       const char *version)
{
	char *dir = lp_version_dir(k, version), *list, *sigp;
	char *text = NULL, *sig = NULL;
	size_t n, sn;
	int r = LP_OK;

	list = dir ? lp_fmt("%s/" LP_META "/checksums", dir) : NULL;
	sigp = dir ? lp_fmt("%s/" LP_META "/signature", dir) : NULL;
	free(dir);
	if (!list || !sigp) {
		r = lp_nomem(p->lp);
	} else if (!lpf_read(p->lp, list, 64u << 20, &text, &n) &&
		   !lpf_read(p->lp, sigp, 4096, &sig, &sn)) {
		/* A missing one is reported with the other files. */
		r = lp_verify_signature(p->lp, k->name, sig, sn,
					LP_SIGN_PACKAGE, text, n);
		if (r == LP_ESIGNATURE)
			r = problem(p, list, p->lp->err);
	}
	free(text);
	free(sig);
	free(list);
	free(sigp);
	return r;
}

static int verify_row(struct problems *p, const struct lp_row *w)
{
	char text[LP_PATH_MAX], hex[LP_SHA_HEX];
	unsigned char sum[LP_SHA_LEN];
	struct stat st;

	if (lpf_lstat(p->lp, w->path, &st))
		return problem(p, w->path, errno == ENOENT ? "is missing" :
							     strerror(errno));
	if (!strcmp(w->type, "directory"))
		return S_ISDIR(st.st_mode) ? LP_OK :
				problem(p, w->path, "is not a directory");
	if (!strcmp(w->type, "symlink")) {
		if (lpf_readlink(p->lp, w->path, text, sizeof(text)) < 0)
			return problem(p, w->path, "is not a link");
		if (lp_sha_mem(text, strlen(text), sum))
			return lp_nomem(p->lp);
		lp_hex(hex, sum, LP_SHA_LEN);
		return strcmp(hex, w->sum) ?
			       problem(p, w->path, "leads somewhere else") :
			       LP_OK;
	}
	if (!S_ISREG(st.st_mode))
		return problem(p, w->path, "is not a file");
	if (strcmp(w->type, "file"))
		return LP_OK;	/* may be changed */
	if (lpf_sha(p->lp, w->path, hex))
		return errno == ENOMEM ? lp_nomem(p->lp) :
					 problem(p, w->path, strerror(errno));
	if (strcmp(hex, w->sum))
		return problem(p, w->path, "was changed");
	if ((st.st_mode & 07777) != w->perm ||
	    (p->lp->live && (st.st_uid || st.st_gid)))
		return problem(p, w->path, "has another owner or mode");
	return LP_OK;
}

int lp_verify(lp_ctx *lp, const char *id, struct lp_problem_list *out)
{
	struct problems p = { .lp = lp, .out = out };
	const struct lp_pkg *k;
	struct lp_pkgs in;
	int r;

	memset(out, 0, sizeof(*out));
	r = id ? need_installed(lp, id, &in, &k) : lp_db_load(lp, &in);
	if (r)
		return r;
	for (size_t i = 0; i < in.n && !r; i++) {
		struct lp_rows rows;

		k = in.v[i];
		if (id && strcmp(k->p.id, id))
			continue;
		p.id = k->p.id;
		r = verify_list(&p, &k->p, k->p.version);
		if (!r && k->p.previous_version[0])
			r = verify_list(&p, &k->p, k->p.previous_version);
		if (!r)
			r = lp_db_rows(lp, k->p.id, NULL, &rows);
		if (r)
			break;
		for (size_t w = 0; w < rows.n && !r; w++)
			r = verify_row(&p, &rows.v[w]);
		lp_rows_free(&rows);
	}
	lp_pkgs_free(&in);
	if (r)
		lp_problem_list_free(out);
	return r;
}

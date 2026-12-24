/*
 * plan.c - what an operation would do, before anything is done
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "lp_internal.h"

/* What every plan starts from. */
struct view {
	struct lp_pkgs installed;
	const struct lp_index *index;
	const struct lp_pkg *sys;
};

static int view_open(lp_ctx *lp, struct view *v)
{
	int r;

	memset(v, 0, sizeof(*v));
	r = lp_system(lp, &v->sys);
	if (!r)
		r = lp_index(lp, &v->index);
	if (!r)
		r = lp_db_load(lp, &v->installed);
	return r;
}

static void view_close(struct view *v)
{
	lp_pkgs_free(&v->installed);
}

static int plan_new(lp_ctx *lp, const struct view *v, const char *operation,
		    unsigned flags, struct lp_plan **out)
{
	struct lp_plan *p = calloc(1, sizeof(*p));

	*out = p;
	if (!p)
		return lp_nomem(lp);
	p->operation = operation;
	p->flags = flags;
	p->fingerprint = lp_db_fingerprint(&v->installed);
	return p->fingerprint ? LP_OK : lp_nomem(lp);
}

void lp_plan_free(lp_plan *p)
{
	if (!p)
		return;
	for (size_t i = 0; i < p->n; i++) {
		lp_pkg_free(p->c[i].pkg);
		lp_pkg_free(p->c[i].old);
		lp_pkg_free(p->c[i].shown);
		lp_pkgfile_free(p->c[i].file);
	}
	free(p->c);
	free(p->ops);
	free(p->kept);
	for (size_t i = 0; p->kept_by && i < p->nkept; i++)
		lp_strings_free(&p->kept_by[i]);
	free(p->kept_by);
	lp_strings_free(&p->kept_ids);
	lp_strings_free(&p->kept_names);
	free(p->fingerprint);
	free(p);
}

static struct lp_change *add_change(struct lp_plan *p, enum lp_op_kind kind,
				    const struct lp_pkg *pkg,
				    const struct lp_pkg *old)
{
	struct lp_change *c;

	if (LP_GROW(p->c, p->cap, p->n))
		return NULL;
	c = &p->c[p->n++];
	memset(c, 0, sizeof(*c));
	c->kind = kind;
	c->pkg = lp_pkg_ref((struct lp_pkg *)pkg);
	c->old = old ? lp_pkg_ref((struct lp_pkg *)old) : NULL;
	return c;
}

/* The size on disk of a version that is kept for a rollback. */
static int64_t kept_size(lp_ctx *lp, const struct lp_pkg *inst)
{
	void (*warn)(void *, const char *) = lp->warn;
	struct lp_pkg *k = NULL;
	int64_t n;

	if (!inst->p.previous_version[0])
		return 0;
	lp->warn = NULL;
	lp_disk_manifest(lp, &inst->p, inst->p.previous_version, 0, &k);
	lp->warn = warn;
	n = k ? (int64_t)k->p.installed_size : 0;
	lp_pkg_free(k);
	return n;
}

/* Early answers: what can already be seen to fail is not offered. */
static int dry_run(lp_ctx *lp, struct lp_plan *p)
{
	void (*warn)(void *, const char *) = lp->warn;
	struct lp_journal j = { 0 };
	int r = lp_check_running(lp, p);

	if (!r)
		r = lp_check_space(lp, p);
	for (size_t i = 0; i < p->n; i++)
		if (!p->c[i].file && (p->c[i].kind == LP_OP_INSTALL ||
				      p->c[i].kind == LP_OP_UPDATE))
			return r;	/* its paths are not known yet */
	if (r)
		return r;
	lp->warn = NULL;	/* they come when it is done */
	r = lp_build(lp, p, &j);
	lp->warn = warn;
	lp_journal_free(&j);
	return r;
}

static int plan_finish(lp_ctx *lp, struct lp_plan *p)
{
	p->ops = calloc(p->n + 1, sizeof(*p->ops));
	if (!p->ops)
		return lp_nomem(lp);
	for (size_t i = 0; i < p->n; i++) {
		struct lp_change *c = &p->c[i];
		int64_t size = (int64_t)c->pkg->p.installed_size;
		struct lp_op *o = &p->ops[i];

		switch (c->kind) {
		case LP_OP_INSTALL:
			c->size_change = c->old ? 0 : size;
			break;
		case LP_OP_UPDATE:
			c->size_change = size - kept_size(lp, c->old);
			break;
		case LP_OP_REMOVE:
			c->size_change = -size - kept_size(lp, c->old);
			break;
		case LP_OP_ROLLBACK:
			c->size_change = -(int64_t)c->old->p.installed_size;
			break;
		case LP_OP_MARK:
			break;
		}
		o->kind = c->kind;
		o->id = c->pkg->p.id;
		o->name = c->pkg->p.name;
		o->version = c->kind == LP_OP_REMOVE ? "" : c->pkg->p.version;
		o->old_version = c->old ? c->old->p.version : "";
		o->automatic = c->automatic;
		o->size_change = c->size_change;
		o->download_size = !c->file && (c->kind == LP_OP_INSTALL ||
						c->kind == LP_OP_UPDATE) ?
					   c->pkg->file_size : 0;
	}
	return dry_run(lp, p);
}

/* Common end of the plan functions. */
static int done(struct view *v, struct lp_plan *p, int r, lp_plan **out)
{
	view_close(v);
	if (r) {
		lp_plan_free(p);
		p = NULL;
	}
	*out = p;
	return r;
}

static int is_system(const struct view *v, const char *id)
{
	if (!strcmp(id, LP_SYSTEM_ID))
		return 1;
	for (size_t i = 0; i < v->sys->p.nprovides; i++)
		if (!strcmp(v->sys->p.provides[i].name, id))
			return 1;
	return 0;
}

static int protected(lp_ctx *lp, const char *id)
{
	return lp_fail(lp, LP_EPROTECTED, "%s is part of LikeOS and can be "
		       "neither installed nor removed", id);
}

/* --- package files ----------------------------------------------------------------- */

/* Bytes copied before the free space is looked at again: others may be
 * filling the disk at the same time. */
#define SPACE_STEP ((uint64_t)8 << 20)

/*
 * Copy the size bytes a package file had when it was handed in.  Somebody
 * may be writing to it: what comes later is not wanted, and what is missing
 * is noticed when the copy is opened.
 */
static int copy_package(lp_ctx *lp, int fd, int own, uint64_t size)
{
	char *buf;
	int r = LP_OK;

	if (size > (uint64_t)2 << 30)
		return lp_fail(lp, LP_EFORMAT, "the package is too large");
	buf = malloc(LP_COPY_BUF);
	if (!buf)
		return lp_nomem(lp);
	for (uint64_t pos = 0, look = 0; pos < size && !r;) {
		size_t want = size - pos < LP_COPY_BUF ? (size_t)(size - pos) :
							LP_COPY_BUF;
		uint64_t have;
		ssize_t n;

		if (lp->cache_reserve && pos >= look) {
			if (lp_free_bytes(own, &have)) {
				r = lp_fail_sys(lp, "%s", LP_PKG_CACHE);
				break;
			}
			if (have < size - pos ||
			    have - (size - pos) < lp->cache_reserve) {
				r = lp_fail(lp, LP_ESPACE, "there is not "
					    "enough disk space for a copy of "
					    "the package");
				break;
			}
			look = pos + SPACE_STEP;
		}
		n = pread(fd, buf, want, (off_t)pos);
		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0)
			r = lp_fail_sys(lp, "reading the package");
		else if (!n)
			break;
		else if (lps_write(own, buf, (size_t)n))
			r = lp_fail_sys(lp, "copying the package");
		else
			pos += (uint64_t)n;
	}
	free(buf);
	return r;
}

int lp_take_file(lp_ctx *lp, int fd, struct lp_pkgfile **out)
{
	struct stat st;
	int own, r;

	*out = NULL;
	if (fstat(fd, &st) || !S_ISREG(st.st_mode))
		return lp_fail(lp, LP_EFORMAT, "not a package file");
	if (lp->read_only) {
		/* Only to look at: nobody acts on what is found. */
		own = fcntl(fd, F_DUPFD_CLOEXEC, 3);
		if (own < 0)
			return lp_fail_sys(lp, "the package");
	} else {
		own = lp_cache_file(lp);
		if (own < 0)
			return lp_fail_sys(lp, "%s", LP_PKG_CACHE);
		r = copy_package(lp, fd, own, (uint64_t)st.st_size);
		if (r) {
			close(own);
			return r;
		}
	}
	r = lp_pkgfile_open(lp, own, "the package", out);
	if (!r) {
		r = lp_pkgfile_check(lp, *out, NULL, NULL);
		if (r) {
			lp_pkgfile_free(*out);
			*out = NULL;
		}
	}
	return r;
}

static int check_arch(lp_ctx *lp, const struct lp_pkg *k)
{
	if (strcmp(k->p.architecture, "x86_64") &&
	    strcmp(k->p.architecture, "noarch"))
		return lp_fail(lp, LP_EARCH, "%s is made for %s computers",
			       k->p.name, k->p.architecture);
	return LP_OK;
}

/* --- installing --------------------------------------------------------------------- */

/* The changes a solution means. */
static int add_picks(lp_ctx *lp, const struct view *v, struct lp_plan *p,
		     const struct lp_picks *picks, int explicit_wants)
{
	for (int wanted = 1; wanted >= 0; wanted--)
		for (size_t i = 0; i < picks->n; i++) {
			const struct lp_pick *k = &picks->v[i];
			enum lp_op_kind kind = LP_OP_INSTALL;
			struct lp_change *c;

			if (k->wanted != wanted)
				continue;
			if (is_system(v, k->pkg->p.id))
				return protected(lp, k->pkg->p.id);
			if (k->old && strcmp(k->old->p.version,
					     k->pkg->p.version))
				kind = LP_OP_UPDATE;
			c = add_change(p, kind, k->pkg, k->old);
			if (!c)
				return lp_nomem(lp);
			c->automatic = k->old ? !k->old->p.is_explicit : 1;
			if (k->wanted && explicit_wants)
				c->automatic = 0;
		}
	return LP_OK;
}

int lp_plan_install(lp_ctx *lp, const struct lp_source *src, size_t n,
		    unsigned flags, lp_plan **out)
{
	struct lp_pkgfile **files = calloc(n + 1, sizeof(*files));
	struct lp_want *want = calloc(n + 1, sizeof(*want));
	const struct lp_pkg **marks = calloc(n + 1, sizeof(*marks));
	struct lp_picks picks = { 0 };
	struct lp_plan *p = NULL;
	size_t nwant = 0, nmarks = 0;
	struct view v;
	int r;

	*out = NULL;
	r = view_open(lp, &v);
	if (!r && (!files || !want || !marks))
		r = lp_nomem(lp);
	if (!r)
		r = plan_new(lp, &v, "install", flags, &p);
	for (size_t i = 0; i < n && !r; i++) {
		const struct lp_pkg *k, *have;
		const char *id;

		if (src[i].fd >= 0) {
			r = lp_take_file(lp, src[i].fd, &files[i]);
			if (!r)
				r = check_arch(lp, files[i]->pkg);
			if (r)
				break;
			k = files[i]->pkg;
			id = k->p.id;
		} else {
			id = src[i].id;
			if (!id || !lp_id_valid(id)) {
				r = lp_fail(lp, LP_EINVAL, "\"%.100s\" is not "
					    "the name of a package",
					    id ? id : "");
				break;
			}
			k = lp_pkgs_find(&v.index->pkgs, id);
		}
		if (is_system(&v, id)) {
			r = protected(lp, id);
			break;
		}
		have = lp_pkgs_find(&v.installed, id);
		if (have && !(flags & LP_REINSTALL) &&
		    (src[i].fd < 0 ||
		     !strcmp(have->p.version, k->p.version))) {
			if (!have->p.is_explicit && !(flags & LP_AUTOMATIC))
				marks[nmarks++] = have;
			continue;
		}
		if (!k) {
			r = lp_fail(lp, LP_ENOTFOUND, "there is no package %s "
				    "in the repositories", id);
			break;
		}
		if (have && lp_version_cmp(k->p.version, have->p.version) < 0 &&
		    (src[i].fd < 0 || !(flags & LP_REINSTALL))) {
			r = lp_fail(lp, LP_ECONFLICT, "%s %s is installed, "
				    "which is newer than %s", have->p.name,
				    have->p.version, k->p.version);
			break;
		}
		want[nwant++].pkg = k;
	}
	if (!r)
		r = lp_resolve(lp, &v.installed, &v.index->pkgs, v.sys, want,
			       nwant, &picks);
	if (!r)
		r = add_picks(lp, &v, p, &picks, !(flags & LP_AUTOMATIC));
	for (size_t i = 0; !r && i < p->n; i++)
		for (size_t f = 0; f < n; f++)
			if (files[f] && files[f]->pkg == p->c[i].pkg) {
				p->c[i].file = files[f];
				files[f] = NULL;
			}
	for (size_t i = 0; !r && i < nmarks; i++) {
		size_t k;

		for (k = 0; k < p->n; k++)
			if (!strcmp(p->c[k].pkg->p.id, marks[i]->p.id))
				break;
		if (k < p->n)
			p->c[k].automatic = 0;
		else if (!add_change(p, LP_OP_MARK, marks[i], marks[i]))
			r = lp_nomem(lp);
	}
	if (!r && !p->n)
		r = lp_fail(lp, LP_ENOTHING, "already installed");
	if (!r)
		r = plan_finish(lp, p);
	free(picks.v);
	for (size_t i = 0; files && i < n; i++)
		lp_pkgfile_free(files[i]);
	free(files);
	free(want);
	free(marks);
	return done(&v, p, r, out);
}

int lp_plan_update(lp_ctx *lp, const char *const *ids, size_t n,
		   unsigned flags, lp_plan **out)
{
	struct lp_picks picks = { 0 };
	struct lp_want *want = NULL;
	struct lp_plan *p = NULL;
	size_t nwant = 0;
	struct view v;
	int r;

	*out = NULL;
	r = view_open(lp, &v);
	if (!r)
		r = plan_new(lp, &v, "update", flags, &p);
	for (size_t i = 0; i < n && !r; i++) {
		if (is_system(&v, ids[i]))
			r = protected(lp, ids[i]);
		else if (!lp_pkgs_find(&v.installed, ids[i]))
			r = lp_fail(lp, LP_ENOTFOUND, "%s is not installed",
				    ids[i]);
	}
	if (!r) {
		want = calloc(v.installed.n + 1, sizeof(*want));
		if (!want)
			r = lp_nomem(lp);
	}
	for (size_t i = 0; i < v.installed.n && !r; i++) {
		const struct lp_pkg *have = v.installed.v[i];
		const struct lp_pkg *k = lp_pkgs_find(&v.index->pkgs,
						      have->p.id);
		size_t m;

		for (m = 0; m < n; m++)
			if (!strcmp(ids[m], have->p.id))
				break;
		if ((n && m == n) || !k ||
		    lp_version_cmp(k->p.version, have->p.version) <= 0)
			continue;
		want[nwant].pkg = k;
		want[nwant++].optional = !n;
	}
	if (!r)
		r = lp_resolve(lp, &v.installed, &v.index->pkgs, v.sys, want,
			       nwant, &picks);
	if (!r)
		r = add_picks(lp, &v, p, &picks, 0);
	if (!r && !p->n)
		r = lp_fail(lp, LP_ENOTHING, "everything is up to date");
	if (!r)
		r = plan_finish(lp, p);
	free(picks.v);
	free(want);
	return done(&v, p, r, out);
}

int lp_plan_rollback(lp_ctx *lp, const char *id, lp_plan **out)
{
	struct lp_picks picks = { 0 };
	struct lp_pkg *k = NULL;
	struct lp_plan *p = NULL;
	const struct lp_pkg *have;
	struct lp_want want = { 0 };
	struct view v;
	int r;

	*out = NULL;
	r = view_open(lp, &v);
	if (!r)
		r = plan_new(lp, &v, "rollback", 0, &p);
	if (!r && is_system(&v, id))
		r = protected(lp, id);
	have = r ? NULL : lp_pkgs_find(&v.installed, id);
	if (!r && !have)
		r = lp_fail(lp, LP_ENOTFOUND, "%s is not installed", id);
	if (!r && !have->p.previous_version[0])
		r = lp_fail(lp, LP_ENOTFOUND, "there is no earlier version of "
			    "%s to go back to", have->p.name);
	if (!r)
		r = lp_disk_manifest(lp, &have->p, have->p.previous_version, 1,
				     &k);
	if (!r) {
		want.pkg = k;
		r = lp_resolve(lp, &v.installed, &v.index->pkgs, v.sys, &want,
			       1, &picks);
	}
	if (!r)
		r = add_picks(lp, &v, p, &picks, 0);
	for (size_t i = 0; !r && i < p->n; i++)
		if (p->c[i].pkg == k)
			p->c[i].kind = LP_OP_ROLLBACK;
	if (!r)
		r = plan_finish(lp, p);
	free(picks.v);
	lp_pkg_free(k);
	return done(&v, p, r, out);
}

/* --- removing ------------------------------------------------------------------------- */

/* The dependencies of what goes that stay, and because of whom. */
static int add_kept(lp_ctx *lp, const struct view *v, struct lp_plan *p,
		    const unsigned char *fate)
{
	const struct lp_pkgs *in = &v->installed;
	unsigned char *mark = calloc(in->n + 1, 1);
	int r = LP_OK;

	if (!mark)
		return lp_nomem(lp);
	for (size_t i = 0; i < in->n; i++)
		mark[i] = fate[i] == LP_TARGET;
	p->kept = calloc(in->n + 1, sizeof(*p->kept));
	p->kept_by = calloc(in->n + 1, sizeof(*p->kept_by));
	if (!p->kept || !p->kept_by || lp_reach(in, mark)) {
		free(mark);
		return lp_nomem(lp);
	}
	for (size_t i = 0; i < in->n && !r; i++) {
		struct lp_strings *by = &p->kept_by[p->nkept];

		if (!mark[i] || fate[i] != LP_STAYS)
			continue;
		if (lp_strings_add(&p->kept_ids, in->v[i]->p.id) ||
		    lp_strings_add(&p->kept_names, in->v[i]->p.name))
			r = lp_nomem(lp);
		p->nkept++;
		for (size_t k = 0; k < in->n && !r; k++) {
			const struct lp_package *o = &in->v[k]->p;
			int needs = 0;

			if (k == i || fate[k] != LP_STAYS)
				continue;
			for (size_t d = 0; d < o->ndeps; d++)
				needs |= lp_satisfies(in->v[i], &o->deps[d]);
			if (needs && lp_strings_add(by, o->name))
				r = lp_nomem(lp);
		}
	}
	free(mark);
	for (size_t i = 0; i < p->nkept && !r; i++) {
		p->kept[i].id = p->kept_ids.v[i];
		p->kept[i].name = p->kept_names.v[i];
		p->kept[i].needed_by = &p->kept_by[i];
	}
	return r;
}

static int add_removals(lp_ctx *lp, const struct view *v, struct lp_plan *p,
			const unsigned char *fate)
{
	for (int f = LP_TARGET; f <= LP_GOES; f++)
		for (size_t i = 0; i < v->installed.n; i++) {
			const struct lp_pkg *k = v->installed.v[i];
			struct lp_change *c;

			if (fate[i] != f)
				continue;
			c = add_change(p, LP_OP_REMOVE, k, k);
			if (!c)
				return lp_nomem(lp);
			c->automatic = f == LP_GOES;
		}
	return LP_OK;
}

int lp_plan_remove(lp_ctx *lp, const char *const *ids, size_t n,
		   unsigned flags, lp_plan **out)
{
	unsigned char *fate = NULL;
	struct lp_plan *p = NULL;
	struct view v;
	int r;

	*out = NULL;
	r = view_open(lp, &v);
	if (!r)
		r = plan_new(lp, &v, "remove", flags, &p);
	if (!r && !(fate = calloc(v.installed.n + 1, 1)))
		r = lp_nomem(lp);
	for (size_t i = 0; i < n && !r; i++) {
		size_t k;

		for (k = 0; k < v.installed.n; k++)
			if (!strcmp(v.installed.v[k]->p.id, ids[i]))
				break;
		if (k < v.installed.n)
			fate[k] = LP_TARGET;
		else if (is_system(&v, ids[i]))
			r = protected(lp, ids[i]);
		else
			r = lp_fail(lp, LP_ENOTFOUND, "%s is not installed",
				    ids[i]);
	}
	if (!r && !n)
		r = lp_fail(lp, LP_EINVAL, "no package was named");
	if (!r)
		r = lp_resolve_remove(lp, &v.installed, v.sys,
				      !!(flags & LP_KEEP_DEPENDENCIES), fate);
	if (!r)
		r = add_removals(lp, &v, p, fate);
	if (!r)
		r = add_kept(lp, &v, p, fate);
	if (!r)
		r = plan_finish(lp, p);
	free(fate);
	return done(&v, p, r, out);
}

int lp_plan_autoremove(lp_ctx *lp, lp_plan **out)
{
	unsigned char *mark = NULL;
	struct lp_plan *p = NULL;
	struct view v;
	int r;

	*out = NULL;
	r = view_open(lp, &v);
	if (!r)
		r = plan_new(lp, &v, "autoremove", 0, &p);
	if (!r && !(mark = calloc(v.installed.n + 1, 1)))
		r = lp_nomem(lp);
	for (size_t i = 0; i < v.installed.n && !r; i++)
		mark[i] = (unsigned char)v.installed.v[i]->p.is_explicit;
	if (!r && lp_reach(&v.installed, mark))
		r = lp_nomem(lp);
	if (!r) {
		for (size_t i = 0; i < v.installed.n; i++)
			mark[i] = mark[i] ? LP_STAYS : LP_GOES;
		r = add_removals(lp, &v, p, mark);
	}
	if (!r && !p->n)
		r = lp_fail(lp, LP_ENOTHING, "there is nothing to remove");
	if (!r)
		r = plan_finish(lp, p);
	free(mark);
	return done(&v, p, r, out);
}

/* --- looking at a plan ------------------------------------------------------------------- */

size_t lp_plan_nops(const lp_plan *plan)
{
	return plan->n;
}

const struct lp_op *lp_plan_op(const lp_plan *plan, size_t i)
{
	return i < plan->n ? &plan->ops[i] : NULL;
}

size_t lp_plan_nkept(const lp_plan *plan)
{
	return plan->nkept;
}

const struct lp_kept *lp_plan_kept(const lp_plan *plan, size_t i)
{
	return i < plan->nkept ? &plan->kept[i] : NULL;
}

uint64_t lp_plan_download_size(const lp_plan *plan)
{
	uint64_t n = 0;

	for (size_t i = 0; i < plan->n; i++)
		n += plan->ops[i].download_size;
	return n;
}

int64_t lp_plan_size_change(const lp_plan *plan)
{
	int64_t n = 0;

	for (size_t i = 0; i < plan->n; i++)
		n += plan->ops[i].size_change;
	return n;
}

int lp_plan_package(lp_ctx *lp, const lp_plan *plan, size_t i,
		    struct lp_package *out)
{
	const struct lp_index *ix;
	const struct lp_change *c;
	int r;

	memset(out, 0, sizeof(*out));
	if (i >= plan->n)
		return lp_fail(lp, LP_EINVAL, "wrong argument");
	c = &plan->c[i];
	r = lp_index(lp, &ix);
	return r ? r : lp_fill(lp, c->pkg, c->old,
			       lp_pkgs_find(&ix->pkgs, c->pkg->p.id), out);
}

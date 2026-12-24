/*
 * resolve.c - which packages an installation brings along, and which a
 * removal takes with it
 *
 * A removal keeps what the explicitly installed packages that stay can
 * reach over dependencies and what they provide; automatic packages outside
 * of that go too.  Who needs a package is always computed, never stored.
 *
 * Works on lists of packages alone and touches neither files nor database.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <stdlib.h>
#include <string.h>

#include "lp_internal.h"

int lp_satisfies(const struct lp_pkg *k, const struct lp_dependency *d)
{
	const struct lp_package *p = &k->p;

	if (!strcmp(p->id, d->name) &&
	    lp_constraint_match(d->constraint, p->version))
		return 1;
	for (size_t i = 0; i < p->nprovides; i++)
		if (!strcmp(p->provides[i].name, d->name) &&
		    lp_constraint_match(d->constraint,
					p->provides[i].constraint))
			return 1;
	return 0;
}

static int in_set(const struct lp_pkg *const *v, size_t n,
		  const struct lp_pkg *k)
{
	for (size_t i = 0; i < n; i++)
		if (v[i] == k)
			return 1;
	return 0;
}

int lp_reach(const struct lp_pkgs *s, unsigned char *mark)
{
	size_t *todo = malloc((s->n + 1) * sizeof(*todo)), n = 0;

	if (!todo)
		return -1;
	for (size_t i = 0; i < s->n; i++)
		if (mark[i])
			todo[n++] = i;
	while (n) {
		const struct lp_package *p = &s->v[todo[--n]]->p;

		for (size_t d = 0; d < p->ndeps; d++)
			for (size_t i = 0; i < s->n; i++)
				if (!mark[i] &&
				    lp_satisfies(s->v[i], &p->deps[d])) {
					mark[i] = 1;
					todo[n++] = i;
				}
	}
	free(todo);
	return 0;
}

/* --- installing ---------------------------------------------------------------- */

struct solver {
	lp_ctx *lp;
	const struct lp_pkgs *installed, *avail;
	const struct lp_pkg *sys;
	struct lp_want *want;
	size_t nwant;
	char **left_out;	/* of want: why it is, or NULL */
	struct lp_picks *picks;
	const struct lp_pkg **failed;	/* proved to be impossible */
	size_t nfailed, cfailed;
	int status;
};

static struct lp_pick *picked(const struct solver *s, const char *id)
{
	for (size_t i = 0; i < s->picks->n; i++)
		if (!strcmp(s->picks->v[i].pkg->p.id, id))
			return &s->picks->v[i];
	return NULL;
}

/* Whether the system as it would be satisfies a dependency. */
static int satisfied(const struct solver *s, const struct lp_dependency *d)
{
	if (lp_satisfies(s->sys, d))
		return 1;
	for (size_t i = 0; i < s->picks->n; i++)
		if (lp_satisfies(s->picks->v[i].pkg, d))
			return 1;
	for (size_t i = 0; i < s->installed->n; i++)
		if (lp_satisfies(s->installed->v[i], d) &&
		    !picked(s, s->installed->v[i]->p.id))
			return 1;
	return 0;
}

static int pick(struct solver *s, const struct lp_pkg *k, int wanted);

/* Find a package that satisfies d and can be installed itself. */
static int bring(struct solver *s, const struct lp_pkg *who,
		 const struct lp_dependency *d)
{
	/* What was asked for first, then the package of that name, then
	 * whatever provides it. */
	for (int pass = 0; pass < 3; pass++) {
		size_t n = pass ? s->avail->n : s->nwant;

		for (size_t i = 0; i < n; i++) {
			const struct lp_pkg *k = pass ? s->avail->v[i] :
							s->want[i].pkg, *have;

			if (!pass && s->left_out[i])
				continue;
			if (pass && (strcmp(k->p.id, d->name) == 0) !=
					    (pass == 1))
				continue;
			if (!lp_satisfies(k, d) || picked(s, k->p.id))
				continue;
			/* Nothing is ever downgraded for a dependency. */
			have = lp_pkgs_find(s->installed, k->p.id);
			if (have && lp_version_cmp(k->p.version,
						   have->p.version) < 0)
				continue;
			if (pick(s, k, !pass) == LP_OK)
				return LP_OK;
			if (s->status == LP_ENOMEM)
				return LP_ENOMEM;
		}
	}
	return s->status = lp_fail(s->lp, LP_EDEPENDS,
				   "%s needs %s%s%s, which %s", who->p.name,
				   d->name, d->constraint[0] ? " " : "",
				   d->constraint,
				   lp_pkgs_find(s->installed, d->name) ||
				   lp_pkgs_find(s->avail, d->name) ?
				   "is not available in that version" :
				   "is not available");
}

static int pick(struct solver *s, const struct lp_pkg *k, int wanted)
{
	size_t mark = s->picks->n;
	struct lp_pick *have = picked(s, k->p.id);
	int r = LP_OK;

	if (have) {
		have->wanted |= wanted;
		if (!strcmp(have->pkg->p.version, k->p.version))
			return LP_OK;
		return s->status = lp_fail(s->lp, LP_ECONFLICT, "two versions "
					   "of %s are asked for", k->p.name);
	}
	/* Once impossible stays impossible here: keeps the search from
	 * trying the same again and again. */
	if (in_set(s->failed, s->nfailed, k))
		return s->status ? s->status : LP_EDEPENDS;
	if (LP_GROW(s->picks->v, s->picks->cap, s->picks->n))
		return s->status = lp_nomem(s->lp);
	s->picks->v[s->picks->n++] = (struct lp_pick){
		.pkg = k, .old = lp_pkgs_find(s->installed, k->p.id),
		.wanted = wanted,
	};
	for (size_t i = 0; i < k->p.ndeps && !r; i++)
		if (!satisfied(s, &k->p.deps[i]))
			r = bring(s, k, &k->p.deps[i]);
	if (r) {
		s->picks->n = mark;
		if (LP_GROW(s->failed, s->cfailed, s->nfailed))
			return s->status = lp_nomem(s->lp);
		s->failed[s->nfailed++] = k;
	}
	return r;
}

/* The want that has to be given up for the others to go on: the one named,
 * or the last.  Returns 1 when none may be left out. */
static int give_up(struct solver *s, const char *id)
{
	size_t last = s->nwant;

	for (size_t i = 0; i < s->nwant; i++) {
		if (s->left_out[i] || !s->want[i].optional)
			continue;
		last = i;
		if (id && !strcmp(s->want[i].pkg->p.id, id))
			break;
	}
	if (last == s->nwant)
		return 1;
	s->left_out[last] = strdup(s->lp->err);
	return s->left_out[last] ? 0 : lp_nomem(s->lp);
}

/*
 * Look at every package that would be there afterwards.  Returns 1 when all
 * is well, 0 when something was added to make it so and it has to be looked
 * at again, or a status; *culprit then names the package to blame.
 */
static int check(struct solver *s, const char **culprit)
{
	size_t total = s->picks->n + s->installed->n;

	for (size_t i = 0; i < total; i++) {
		int fresh = i < s->picks->n;
		const struct lp_pkg *k = fresh ? s->picks->v[i].pkg :
			s->installed->v[i - s->picks->n], *better;

		if (!fresh && picked(s, k->p.id))
			continue;
		for (size_t d = 0; d < k->p.ndeps; d++) {
			const struct lp_dependency *dep = &k->p.deps[d];

			if (satisfied(s, dep))
				continue;
			/* An installed package that no longer fits: perhaps
			 * its own update does. */
			better = fresh ? NULL :
				 lp_pkgs_find(s->avail, k->p.id);
			if (better &&
			    lp_version_cmp(better->p.version,
					   k->p.version) > 0 &&
			    pick(s, better, 0) == LP_OK)
				return 0;
			if (bring(s, k, dep) == LP_OK)
				return 0;
			if (s->status == LP_ENOMEM)
				return LP_ENOMEM;
			*culprit = k->p.id;
			for (size_t p = 0; p < s->picks->n; p++)
				if (s->picks->v[p].old &&
				    lp_satisfies(s->picks->v[p].old, dep))
					*culprit = s->picks->v[p].pkg->p.id;
			return LP_EDEPENDS;
		}
		for (size_t c = 0; c < k->conflicts.n; c++) {
			const char *id = k->conflicts.v[c];
			const struct lp_pick *other = picked(s, id);
			const struct lp_pkg *inst =
				lp_pkgs_find(s->installed, id);

			if (!other && !inst)
				continue;
			*culprit = fresh ? k->p.id : id;
			return lp_fail(s->lp, LP_ECONFLICT, "%s and %s cannot "
				       "be installed together", k->p.name,
				       other ? other->pkg->p.name :
					       inst->p.name);
		}
	}
	return 1;
}

/* One attempt, with everything that is not left out. */
static int solve(struct solver *s, const char **culprit)
{
	int r = LP_OK;

	s->picks->n = 0;
	s->nfailed = 0;
	s->status = LP_OK;
	for (size_t i = 0; i < s->nwant && !r; i++)
		if (!s->left_out[i]) {
			*culprit = s->want[i].pkg->p.id;
			r = pick(s, s->want[i].pkg, 1);
		}
	while (!r)
		r = check(s, culprit);
	return r > 0 ? LP_OK : r;
}

int lp_resolve(lp_ctx *lp, const struct lp_pkgs *installed,
	       const struct lp_pkgs *avail, const struct lp_pkg *sys,
	       struct lp_want *want, size_t nwant, struct lp_picks *out)
{
	struct solver s = { .lp = lp, .installed = installed, .avail = avail,
			    .sys = sys, .want = want, .nwant = nwant,
			    .picks = out };
	const char *culprit = NULL;
	int r, g, changed = 0;

	memset(out, 0, sizeof(*out));
	s.left_out = calloc(nwant + 1, sizeof(*s.left_out));
	if (!s.left_out)
		return lp_nomem(lp);
	while ((r = solve(&s, &culprit)) != LP_OK && r != LP_ENOMEM) {
		g = give_up(&s, culprit);
		if (g > 0)
			break;
		if (g < 0) {
			r = g;
			break;
		}
	}
	/* Some may have been given up only because of others that were given
	 * up later: each gets another chance. */
	for (size_t i = 0; i < nwant && !r; i++) {
		char *why = s.left_out[i];

		if (!why)
			continue;
		s.left_out[i] = NULL;
		changed = solve(&s, &culprit);
		if (changed == LP_OK) {
			free(why);
			continue;
		}
		s.left_out[i] = why;
		if (changed == LP_ENOMEM)
			r = changed;
	}
	if (!r && changed)
		r = solve(&s, &culprit);
	for (size_t i = 0; i < nwant; i++) {
		if (!r && s.left_out[i])
			lp_warn(lp, "%s is not updated: %s",
				want[i].pkg->p.name, s.left_out[i]);
		free(s.left_out[i]);
	}
	if (r) {
		free(out->v);
		memset(out, 0, sizeof(*out));
	}
	free(s.failed);
	free(s.left_out);
	return r;
}

/* --- removing --------------------------------------------------------------------- */

/* Whether a dependency is satisfied once the packages with a fate other
 * than LP_STAYS (and skip) are gone. */
static int still_met(const struct lp_pkgs *in, const struct lp_pkg *sys,
		     const unsigned char *fate, const struct lp_pkg *skip,
		     const struct lp_dependency *d)
{
	if (lp_satisfies(sys, d))
		return 1;
	for (size_t i = 0; i < in->n; i++)
		if (in->v[i] != skip && (!fate || fate[i] == LP_STAYS) &&
		    lp_satisfies(in->v[i], d))
			return 1;
	return 0;
}

int lp_needed_by(const struct lp_pkgs *in, const struct lp_pkg *sys,
		 const struct lp_pkg *target, struct lp_strings *ids)
{
	for (size_t i = 0; i < in->n; i++) {
		const struct lp_package *p = &in->v[i]->p;

		if (in->v[i] == target)
			continue;
		for (size_t d = 0; d < p->ndeps; d++)
			if (lp_satisfies(target, &p->deps[d]) &&
			    !still_met(in, sys, NULL, target, &p->deps[d])) {
				if (lp_strings_add(ids, p->id))
					return -1;
				break;
			}
	}
	return 0;
}

int lp_resolve_remove(lp_ctx *lp, const struct lp_pkgs *in,
		      const struct lp_pkg *sys, int keep, unsigned char *fate)
{
	unsigned char *before = calloc(in->n + 1, 1);
	unsigned char *after = calloc(in->n + 1, 1);
	struct lp_buf names = { 0 };
	const struct lp_pkg *needed = NULL;
	int r = LP_OK, again;

	if (!before || !after)
		goto nomem;
	for (size_t i = 0; i < in->n; i++)
		before[i] = (unsigned char)in->v[i]->p.is_explicit;
	if (lp_reach(in, before))
		goto nomem;
	/* Staying: what the user installed, and automatic packages nobody
	 * needed before either ("autoremove" is for those). */
	for (size_t i = 0; i < in->n; i++)
		after[i] = fate[i] == LP_STAYS &&
			   (in->v[i]->p.is_explicit || !before[i]);
	{
		/* Reach through what stays only: a target is no way. */
		struct lp_pkgs rest = { 0 };
		unsigned char *m = calloc(in->n + 1, 1);
		size_t n = 0;

		if (!m)
			goto nomem;
		for (size_t i = 0; i < in->n; i++)
			if (fate[i] == LP_STAYS) {
				m[n++] = after[i];
				if (lp_pkgs_add(&rest, in->v[i])) {
					free(rest.v);
					free(m);
					goto nomem;
				}
			}
		if (lp_reach(&rest, m)) {
			free(rest.v);
			free(m);
			goto nomem;
		}
		n = 0;
		for (size_t i = 0; i < in->n; i++)
			if (fate[i] == LP_STAYS)
				after[i] = m[n++];
		free(rest.v);
		free(m);
	}
	if (!keep)
		for (size_t i = 0; i < in->n; i++)
			if (fate[i] == LP_STAYS && !after[i])
				fate[i] = LP_GOES;
	/*
	 * Now nothing that stays may miss something.  What was there only
	 * for a target and cannot do without it goes along, also when
	 * dependencies are to be kept; for anything else the removal is
	 * refused.
	 */
	do {
		again = 0;
		for (size_t i = 0; i < in->n; i++) {
			const struct lp_package *p = &in->v[i]->p;

			if (fate[i] != LP_STAYS)
				continue;
			for (size_t d = 0; d < p->ndeps; d++) {
				if (still_met(in, sys, fate, NULL,
					      &p->deps[d]))
					continue;
				/* Broken before already: not our doing. */
				if (still_met(in, sys, NULL, NULL,
					      &p->deps[d]) == 0)
					continue;
				if (!after[i]) {
					fate[i] = LP_GOES;
					again = 1;
					break;
				}
				lp_buf_fmt(&names, "%s%s",
					   names.len ? ", " : "", p->name);
				for (size_t t = 0; t < in->n && !needed; t++)
					if (fate[t] != LP_STAYS &&
					    lp_satisfies(in->v[t],
							 &p->deps[d]))
						needed = in->v[t];
				break;
			}
		}
	} while (again && !names.len);
	if (names.failed)
		goto nomem;
	if (names.len)
		r = lp_fail(lp, LP_ENEEDED, "%s cannot be removed: it is "
			    "needed by %s", needed ? needed->p.name : "It",
			    names.p);
out:
	free(before);
	free(after);
	lp_buf_free(&names);
	return r;
nomem:
	r = lp_nomem(lp);
	goto out;
}

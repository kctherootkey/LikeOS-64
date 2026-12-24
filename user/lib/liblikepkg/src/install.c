/*
 * install.c - from a plan to the exact steps on disk
 *
 * lp_build() looks at the system as it is and writes down in a journal
 * everything a transaction will do: which directories are made, what is put
 * where, what is moved away, which records change.  It changes nothing, so
 * it also serves to find conflicts before anybody is asked.
 *
 * What a package owns is what the database says it owns.  A path that
 * exists and has no owner belongs to LikeOS or to the administrator, and
 * nothing here ever moves or replaces it.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/statvfs.h>
#include <unistd.h>

#include "lp_internal.h"

enum phase { PH_MKDIR, PH_TREE, PH_PLACE, PH_CURRENT, PH_REMOVE, PH_UNTREE,
	     PH_RMDIR };

struct builder {
	lp_ctx *lp;
	struct lp_plan *plan;
	struct lp_journal *j;
	dev_t txn_dev;
	struct lp_strings removed;	/* gone after the commit, trees by
					 * their top */
	struct lp_strings left;		/* version directories still in use */
	struct lp_strings leftovers;	/* the ones from earlier */
	struct lp_strings keep;		/* side files of kept configurations */
	struct lp_rows dirs;		/* directories that may become empty */
	size_t nstage;
	size_t placed;		/* the index of the last PLACE */
};

/* --- small helpers ------------------------------------------------------------ */

static struct lp_action *add_action(struct builder *b, enum lp_act act,
				    enum phase ph, const char *path)
{
	struct lp_journal *j = b->j;
	struct lp_action *a;

	if (LP_GROW(j->acts, j->cacts, j->nacts))
		return NULL;
	a = &j->acts[j->nacts];
	memset(a, 0, sizeof(*a));
	a->act = act;
	a->phase = (int)ph;
	a->seq = j->nacts++;
	a->path = strdup(path);
	a->stage = strdup("");
	a->backup = strdup("");
	return a->path && a->stage && a->backup ? a : NULL;
}

static int add_row(struct builder *b, enum lp_jrow_kind kind, const char *path,
		   const char *owner, const char *sum, const char *type,
		   unsigned perm)
{
	struct lp_journal *j = b->j;
	struct lp_jrow *w;

	if (LP_GROW(j->rows, j->crows, j->nrows))
		return lp_nomem(b->lp);
	w = &j->rows[j->nrows++];
	w->kind = kind;
	w->r.path = strdup(path);
	w->r.owner = strdup(owner);
	w->r.sum = strdup(sum);
	w->r.type = strdup(type);
	w->r.perm = perm;
	return w->r.path && w->r.owner && w->r.sum && w->r.type ?
		       LP_OK : lp_nomem(b->lp);
}

static int del_row(struct builder *b, const char *path)
{
	return add_row(b, LP_ROW_DEL, path, "", "", "", 0);
}

/*
 * Where to prepare something for path, or to keep what was there: it has to
 * be on the same file system.  That is the transaction's own directory when
 * it is; otherwise the top of the other file system, under a name that
 * nothing else uses.
 */
static char *side_path(struct builder *b, const char *path, char kind)
{
	char top[LP_PATH_MAX];
	size_t n = b->nstage++;
	dev_t dev;

	if (lpf_dev(b->lp, path, &dev, top)) {
		lp_fail_sys(b->lp, "%s", path);
		return NULL;
	}
	if (dev == b->txn_dev) {
		char *dir = lp_txn_path(b->j->id,
					kind == 's' ? "staged" : "backups");
		char *r = dir ? lp_fmt("%s/%zu", dir, n) : NULL;

		free(dir);
		if (!r)
			lp_nomem(b->lp);
		return r;
	}
	{
		char *r = lp_fmt("%s/.likepkg-%llu-%c%zu", top[1] ? top : "",
				 (unsigned long long)b->j->id, kind, n);

		if (!r)
			lp_nomem(b->lp);
		return r;
	}
}

static int set_side(struct builder *b, struct lp_action *a, char **member,
		    char kind)
{
	free(*member);
	*member = side_path(b, a->path, kind);
	if (*member)
		return LP_OK;
	*member = strdup("");
	return errno == ENOMEM ? LP_ENOMEM : LP_EIO;
}

static int is_removed(const struct builder *b, const char *path)
{
	for (size_t i = 0; i < b->removed.n; i++)
		if (lp_path_in(path, b->removed.v[i]))
			return 1;
	return 0;
}

static int remove_path(struct builder *b, const char *path, int tree)
{
	struct lp_action *a = add_action(b, LP_ACT_REMOVE,
					 tree ? PH_UNTREE : PH_REMOVE, path);

	if (!a)
		return lp_nomem(b->lp);
	a->tree = tree;
	a->old = 1;
	if (lp_strings_add(&b->removed, path))
		return lp_nomem(b->lp);
	return set_side(b, a, &a->backup, 'b');
}

/* Who owns a path once the journal is done; dbowner is who does now. */
static const char *final_owner(const struct builder *b, const char *path,
			       const char *dbowner)
{
	const char *owner = dbowner;

	for (size_t i = 0; i < b->j->nrows; i++) {
		const struct lp_jrow *w = &b->j->rows[i];

		if ((w->kind == LP_ROW_DEL && !strcmp(w->r.path, path)) ||
		    (w->kind == LP_ROW_UNTREE && lp_path_in(path, w->r.path)))
			owner = NULL;
	}
	for (size_t i = 0; i < b->j->nrows; i++) {
		const struct lp_jrow *w = &b->j->rows[i];

		if ((w->kind == LP_ROW_ADD && !strcmp(w->r.path, path)) ||
		    (w->kind == LP_ROW_TREE && lp_path_in(path, w->r.path)))
			owner = w->r.owner;
	}
	return owner;
}

/* Whether this transaction puts something at path already. */
static const char *added_by(const struct builder *b, const char *path)
{
	for (size_t i = 0; i < b->j->nrows; i++) {
		const struct lp_jrow *w = &b->j->rows[i];

		if ((w->kind == LP_ROW_ADD || w->kind == LP_ROW_TREE) &&
		    !strcmp(w->r.path, path))
			return w->r.owner;
	}
	return NULL;
}

static int conflict(struct builder *b, const char *path, const char *name,
		    const char *owner)
{
	if (owner && *owner)
		return lp_fail(b->lp, LP_ECONFLICT,
			       "%s cannot be installed: %s belongs to %s",
			       name, path, owner);
	return lp_fail(b->lp, LP_ECONFLICT,
		       "%s cannot be installed: %s exists already and belongs "
		       "to no package", name, path);
}

/* Make the directories above path that are missing. */
static int make_parents(struct builder *b, const char *path, const char *owner)
{
	char tmp[LP_PATH_MAX];
	int r;

	if (strlen(path) >= sizeof(tmp))
		return lp_fail(b->lp, LP_EFORMAT, "%s: too long", path);
	strcpy(tmp, path);
	for (char *s = strchr(tmp + 1, '/'); s; s = strchr(s + 1, '/')) {
		struct lp_action *a;
		int fd;

		*s = '\0';
		fd = lpf_dir(b->lp->rootfd, tmp, NULL);
		if (fd >= 0) {
			close(fd);
			/* Ours once, and kept only for a program that was
			 * still running: ours again. */
			if (lp_strings_has(&b->leftovers, tmp) &&
			    !added_by(b, tmp)) {
				r = add_row(b, LP_ROW_UNLEFT, tmp, "", "", "",
					    0);
				if (!r)
					r = add_row(b, LP_ROW_ADD, tmp, owner,
						    "", "directory", 0755);
				if (r)
					return r;
			}
		} else if (errno != ENOENT) {
			if (errno == ENOTDIR)
				return lp_fail(b->lp, LP_ECONFLICT,
					       "%s is not a directory", tmp);
			return lp_fail_sys(b->lp, "%s", tmp);
		} else if (!added_by(b, tmp)) {
			/* A link to nowhere looks like nothing to lpf_dir. */
			if (lpf_exists(b->lp, tmp) == 1)
				return lp_fail(b->lp, LP_ECONFLICT,
					       "%s is a link to nowhere", tmp);
			a = add_action(b, LP_ACT_MKDIR, PH_MKDIR, tmp);
			if (!a)
				return lp_nomem(b->lp);
			a->mode = 0755;
			/* A record of one that was removed by hand. */
			r = del_row(b, tmp);
			if (!r)
				r = add_row(b, LP_ROW_ADD, tmp, owner, "",
					    "directory", 0755);
			if (r)
				return r;
		}
		*s = '/';
	}
	return LP_OK;
}

static int text_sum(lp_ctx *lp, const char *text, char hex[LP_SHA_HEX])
{
	unsigned char sum[LP_SHA_LEN];

	if (lp_sha_mem(text, strlen(text), sum))
		return lp_nomem(lp);
	lp_hex(hex, sum, LP_SHA_LEN);
	return LP_OK;
}

/* --- the wish and what is there ---------------------------------------------------- */

struct item {
	const char *path, *type;
	char *text;		/* a link's */
	char *source;		/* where to copy from */
	char sum[LP_SHA_HEX];
	unsigned mode;
};

struct found {
	int exists;
	struct stat st;
	char sum[LP_SHA_HEX];	/* of a file's contents or a link's text */
};

int lp_path_sum(lp_ctx *lp, const char *path, char hex[LP_SHA_HEX])
{
	unsigned char sum[LP_SHA_LEN];
	char text[LP_PATH_MAX];
	long n = lpf_readlink(lp, path, text, sizeof(text));

	if (n < 0)
		return errno == EINVAL ? lpf_sha(lp, path, hex) : -1;
	if (lp_sha_mem(text, (size_t)n, sum)) {
		errno = ENOMEM;
		return -1;
	}
	lp_hex(hex, sum, LP_SHA_LEN);
	return 0;
}

static int look(struct builder *b, const char *path, struct found *f)
{
	memset(f, 0, sizeof(*f));
	if (lpf_lstat(b->lp, path, &f->st)) {
		if (errno == ENOENT)
			return LP_OK;
		return lp_fail_sys(b->lp, "%s", path);
	}
	f->exists = 1;
	if ((S_ISLNK(f->st.st_mode) || S_ISREG(f->st.st_mode)) &&
	    lp_path_sum(b->lp, path, f->sum))
		return lp_fail_sys(b->lp, "%s", path);
	return LP_OK;
}

static int place(struct builder *b, struct lp_change *c, const struct item *it,
		 enum phase ph, int old)
{
	struct lp_action *a = add_action(b, LP_ACT_PLACE, ph, it->path);
	int r;

	if (!a)
		return lp_nomem(b->lp);
	b->placed = b->j->nacts - 1;
	a->from = c;
	a->old = old;
	a->mode = it->mode;
	a->mtime = c->pkg->built;
	memcpy(a->sum, it->sum, sizeof(a->sum));
	if ((it->text && !(a->text = strdup(it->text))) ||
	    (it->source && !(a->source = strdup(it->source))))
		return lp_nomem(b->lp);
	r = set_side(b, a, &a->stage, 's');
	if (!r && old)
		r = set_side(b, a, &a->backup, 'b');
	return r ? r : make_parents(b, it->path, c->pkg->p.id);
}

/* Record an item, replacing its former record r. */
static int note(struct builder *b, const struct lp_change *c,
		const struct item *it, const struct lp_row *r)
{
	int e = LP_OK;

	if (r && !strcmp(r->sum, it->sum) && !strcmp(r->type, it->type) &&
	    r->perm == it->mode)
		return LP_OK;
	if (r)
		e = del_row(b, it->path);
	return e ? e : add_row(b, LP_ROW_ADD, it->path, c->pkg->p.id, it->sum,
			       it->type, it->mode);
}

/* Links and copies: exactly ours, or a conflict. */
static int put_plain(struct builder *b, struct lp_change *c,
		     const struct item *it, const struct lp_row *r,
		     enum phase ph)
{
	struct found f;
	int e = look(b, it->path, &f);

	if (e)
		return e;
	if (f.exists && (!r || S_ISDIR(f.st.st_mode)))
		return conflict(b, it->path, c->pkg->p.name, NULL);
	if (!f.exists || strcmp(f.sum, it->sum) ||
	    !S_ISLNK(f.st.st_mode) != !it->text ||
	    (!it->text && (f.st.st_mode & 07777) != it->mode)) {
		e = place(b, c, it, ph, f.exists);
		if (e)
			return e;
	}
	return note(b, c, it, r);
}

/* The administrator's version stays; ours goes beside it. */
static int put_beside(struct builder *b, struct lp_change *c,
		      const struct item *it, const struct lp_rows *rows)
{
	struct item side = *it;
	const struct lp_row *r;
	struct found f;
	char *path;
	int e;

	path = lp_fmt("%s.lpkg-new", it->path);
	if (!path)
		return lp_nomem(b->lp);
	side.path = path;
	r = lp_rows_find(rows, path);
	e = look(b, path, &f);
	if (!e && f.exists && !r) {
		lp_warn(b->lp, "%s exists and is kept; the new version of %s "
			"is not written", path, it->path);
	} else if (!e) {
		if (!f.exists || strcmp(f.sum, it->sum) ||
		    !S_ISREG(f.st.st_mode))
			e = S_ISDIR(f.st.st_mode) ?
				    conflict(b, path, c->pkg->p.name, NULL) :
				    place(b, c, &side, PH_PLACE, f.exists);
		if (!e)
			e = note(b, c, &side, r);
		if (!e && lp_strings_add(&b->keep, path))
			e = lp_nomem(b->lp);
		if (!e)
			lp_warn(b->lp, "%s was changed and is kept; the new "
				"version is %s", it->path, path);
	}
	free(path);
	return e;
}

static int put_config(struct builder *b, struct lp_change *c,
		      struct item *it, const struct lp_row *r,
		      const struct lp_rows *rows)
{
	struct found f;
	int e = look(b, it->path, &f), ours;

	if (e)
		return e;
	if (!f.exists) {
		e = place(b, c, it, PH_PLACE, 0);
		return e ? e : note(b, c, it, r);
	}
	ours = r && S_ISREG(f.st.st_mode) && !strcmp(f.sum, r->sum);
	if (!r) {
		if (S_ISREG(f.st.st_mode) && !strcmp(f.sum, it->sum))
			return LP_OK;
		return put_beside(b, c, it, rows);
	}
	if (ours && strcmp(r->sum, it->sum)) {
		struct item now = *it;

		/* Who may read it is the administrator's decision too. */
		now.mode = f.st.st_mode & 07777;
		e = place(b, c, &now, PH_PLACE, 1);
		if (!e) {
			struct lp_action *a = &b->j->acts[b->placed];

			a->keep_owner = 1;
			memcpy(a->expect, f.sum, sizeof(a->expect));
		}
	} else if (!ours && strcmp(f.sum, it->sum)) {
		if (strcmp(r->sum, it->sum)) {
			e = put_beside(b, c, it, rows);
		} else {
			/* Nothing new; what an earlier update wrote beside
			 * it is still worth reading. */
			char *side = lp_fmt("%s.lpkg-new", it->path);

			if (!side || (lp_rows_find(rows, side) &&
				      lp_strings_add(&b->keep, side)))
				e = lp_nomem(b->lp);
			free(side);
		}
	}
	return e ? e : note(b, c, it, r);
}

static int add_finish(struct builder *b, enum lp_fin_kind kind,
		      const char *name, const char *source, const char *sum)
{
	struct lp_journal *j = b->j;
	struct lp_fin *f;

	for (size_t i = 0; i < j->nfins; i++)
		if (j->fins[i].kind == kind && !strcmp(j->fins[i].name, name))
			return LP_OK;
	if (LP_GROW(j->fins, j->cfins, j->nfins))
		return lp_nomem(b->lp);
	f = &j->fins[j->nfins++];
	f->kind = kind;
	f->name = strdup(name);
	f->source = strdup(source);
	f->old_sum = strdup(sum);
	return f->name && f->source && f->old_sum ? LP_OK : lp_nomem(b->lp);
}

/* The digest of a shortcut the installed version came with, "" when it had
 * none of this name. */
static int old_shortcut(struct builder *b, const struct lp_pkg *old,
			const char *path, char sum[LP_SHA_HEX])
{
	sum[0] = '\0';
	for (size_t i = 0; old && i < old->ninst; i++) {
		char *dir, *src;

		if (old->inst[i].kind != LP_INST_SHORTCUT ||
		    strcmp(old->inst[i].path, path))
			continue;
		dir = lp_version_dir(&old->p, old->p.version);
		src = dir ? lp_fmt("%s/%s", dir, old->inst[i].source) : NULL;
		free(dir);
		if (!src)
			return lp_nomem(b->lp);
		if (lpf_sha(b->lp, src, sum))
			strcpy(sum, "-");	/* had one, unknown */
		free(src);
	}
	return LP_OK;
}

static int put_shortcut(struct builder *b, struct lp_change *c,
			const struct item *it, const struct lp_row *r,
			const struct lp_pkg *old)
{
	char former[LP_SHA_HEX];
	struct found f;
	int e = look(b, it->path, &f);

	if (!e)
		e = old_shortcut(b, old, it->path, former);
	if (e)
		return e;
	if (f.exists && !r)
		return conflict(b, it->path, c->pkg->p.name, NULL);
	e = add_finish(b, LP_FIN_SHORTCUT, strrchr(it->path, '/') + 1,
		       it->source, former);
	if (e)
		return e;
	if (!f.exists) {
		/* Deleted since: it is not brought back. */
		if (former[0])
			return r ? del_row(b, it->path) : LP_OK;
		e = place(b, c, it, PH_PLACE, 0);
	} else if (!strcmp(f.sum, r->sum) && strcmp(f.sum, it->sum)) {
		e = place(b, c, it, PH_PLACE, 1);
		if (!e)
			memcpy(b->j->acts[b->placed].expect, f.sum,
			       sizeof(f.sum));
	}
	return e ? e : note(b, c, it, r);
}

/* Digest and mode of a file of the new version. */
static int source_info(struct builder *b, const struct lp_change *c,
		       const char *dir, struct item *it, const char *source)
{
	it->source = lp_fmt("%s/%s", dir, source);
	if (!it->source)
		return lp_nomem(b->lp);
	if (c->file) {
		char *name = lp_fmt("files/%s", source);
		const struct lp_zent *e = name ? lp_zip_find(&c->file->zip,
							     name) : NULL;

		free(name);
		if (!e)
			return lp_nomem(b->lp);
		lp_hex(it->sum, e->sha, LP_SHA_LEN);
		it->mode = e->mode & 0777;
	} else {
		struct stat st;

		if (lpf_lstat(b->lp, it->source, &st) ||
		    lpf_sha(b->lp, it->source, it->sum))
			return lp_fail_sys(b->lp, "%s", it->source);
		it->mode = st.st_mode & 0755;
	}
	return LP_OK;
}

static int put_item(struct builder *b, struct lp_change *c,
		    const struct lp_inst *in, const char *base,
		    const char *dir, const struct lp_rows *rows,
		    const struct lp_pkg *old)
{
	static const char *const types[] = { "symlink", "file", "config",
					     "shortcut" };
	struct item it = { .path = in->path, .type = types[in->kind] };
	const struct lp_row *r = lp_rows_find(rows, in->path);
	const char *other = added_by(b, in->path);
	char *owner = NULL;
	int e;

	if (!other && !r) {
		e = lp_db_owner(b->lp, in->path, &owner);
		if (e)
			return e;
		other = owner;
	}
	if (other) {
		e = conflict(b, in->path, c->pkg->p.name, other);
		free(owner);
		return e;
	}
	if (in->kind == LP_INST_LINK) {
		it.mode = 0777;
		it.text = lp_fmt("%s/current/%s", base, in->source);
		e = it.text ? text_sum(b->lp, it.text, it.sum) :
			      lp_nomem(b->lp);
	} else {
		e = source_info(b, c, dir, &it, in->source);
	}
	if (!e)
		switch (in->kind) {
		case LP_INST_LINK:
		case LP_INST_COPY:
			e = put_plain(b, c, &it, r, PH_PLACE);
			break;
		case LP_INST_CONFIG:
			e = put_config(b, c, &it, r, rows);
			break;
		case LP_INST_SHORTCUT:
			e = put_shortcut(b, c, &it, r, old);
			break;
		}
	free(it.text);
	free(it.source);
	return e;
}

/* --- taking away ------------------------------------------------------------------ */

/* Whether what is at a path is of the kind recorded for it.  Without any
 * record a directory is nobody's loss, and everything else is. */
static int as_recorded(const struct lp_rows *rows, const char *path, int is_dir)
{
	const struct lp_row *w = lp_rows_find(rows, path);

	if (!rows->n)
		return is_dir;
	return w && is_dir == !strcmp(w->type, "directory");
}

/* 1 with a path in found, 0, or -1 with errno. */
static int foreign(lp_ctx *lp, const char *dir, const char *at,
		   const struct lp_rows *rows, char found[LP_PATH_MAX])
{
	struct lp_strings names;
	int r = 0;

	if (lpf_list(lp, at, &names))
		return -1;
	for (size_t i = 0; i < names.n && !r; i++) {
		char *path = lp_fmt("%s/%s", dir, names.v[i]);
		char *now = lp_fmt("%s/%s", at, names.v[i]);
		struct stat st;

		if (!path || !now) {
			errno = ENOMEM;
			r = -1;
		} else if (lpf_lstat(lp, now, &st)) {
			r = -1;
		} else if (!as_recorded(rows, path, S_ISDIR(st.st_mode))) {
			snprintf(found, LP_PATH_MAX, "%s", path);
			r = 1;
		} else if (S_ISDIR(st.st_mode)) {
			r = foreign(lp, path, now, rows, found);
		}
		free(path);
		free(now);
	}
	lp_strings_free(&names);
	return r;
}

int lp_tree_foreign(lp_ctx *lp, const char *dir, const char *at,
		    char found[LP_PATH_MAX])
{
	struct lp_rows rows;
	int r = lp_db_tree(lp, dir, &rows);

	found[0] = '\0';
	if (r)
		return r;
	if (foreign(lp, dir, at, &rows, found) < 0)
		r = lp_fail_sys(lp, "%s", dir);
	lp_rows_free(&rows);
	return r;
}

/* Whether nothing stays in a directory; -1 when it does not exist. */
static int empties(struct builder *b, const char *dir)
{
	struct lp_strings names;
	int r = 1;

	if (lpf_list(b->lp, dir, &names))
		return errno == ENOENT || errno == ENOTDIR ? -1 : 0;
	for (size_t i = 0; i < names.n && r; i++) {
		char *path = lp_fmt("%s/%s", dir, names.v[i]);

		r = path && is_removed(b, path);
		free(path);
	}
	lp_strings_free(&names);
	return r;
}

static int remove_dir(struct builder *b, const char *path, unsigned mode)
{
	struct lp_action *a = add_action(b, LP_ACT_RMDIR, PH_RMDIR, path);

	if (!a || lp_strings_add(&b->removed, path))
		return lp_nomem(b->lp);
	a->mode = mode;
	return LP_OK;
}

/* Whether a path in a version directory is really in there and still of the
 * kind recorded: not behind a link that somebody put in a directory's place. */
static int still_ours(struct builder *b, const struct lp_rows *rows,
		      const char *dir, const char *path)
{
	char top[LP_PATH_MAX], want[LP_PATH_MAX];
	int fd, ours = 0;
	struct lp_at at;
	struct stat st;

	fd = lpf_dir(b->lp->rootfd, dir, top);
	if (fd < 0)
		return 0;
	close(fd);
	if (lpf_at(b->lp, path, &at))
		return 0;
	if (!strcmp(path, dir))
		ours = 1;
	else if (snprintf(want, sizeof(want), "%s%s", top,
			  path + strlen(dir)) < (int)sizeof(want)) {
		*strrchr(want, '/') = '\0';
		ours = !strcmp(want, at.canon);
	}
	lpf_at_close(&at);
	return ours && !lpf_lstat(b->lp, path, &st) &&
	       as_recorded(rows, path, S_ISDIR(st.st_mode));
}

/* A version directory that is no longer wanted. */
static int drop_tree(struct builder *b, const struct lp_package *p,
		     const char *version, const struct lp_rows *rows)
{
	struct lp_strings names = { 0 };
	char *dir = lp_version_dir(p, version), found[LP_PATH_MAX];
	int e, r;

	if (!dir)
		return lp_nomem(b->lp);
	e = add_row(b, LP_ROW_UNTREE, dir, "", "", "", 0);
	r = lpf_exists(b->lp, dir);
	if (e || r != 1) {
		if (!e && r < 0)
			e = lp_fail_sys(b->lp, "%s", dir);
		goto out;
	}
	e = lp_running(b->lp, dir, &names);
	if (e)
		goto out;
	e = lp_tree_foreign(b->lp, dir, dir, found);
	if (e)
		goto out;
	if (found[0]) {
		/* Not all of it is ours: take what is, file by file. */
		lp_warn(b->lp, "%s does not belong to %s and stays", found,
			p->name);
		for (size_t i = rows->n; i-- && !e;) {
			const struct lp_row *w = &rows->v[i];

			if (!lp_path_in(w->path, dir) ||
			    !still_ours(b, rows, dir, w->path))
				continue;
			if (strcmp(w->type, "directory"))
				e = remove_path(b, w->path, 0);
			else if (empties(b, w->path) == 1)
				e = remove_dir(b, w->path, w->perm);
		}
	} else if (names.n) {
		e = add_row(b, LP_ROW_LEFTOVER, dir, "", "", "", 0);
		if (!e && lp_strings_add(&b->left, dir))
			e = lp_nomem(b->lp);
	} else {
		e = remove_path(b, dir, 1);
	}
out:
	lp_strings_free(&names);
	free(dir);
	return e;
}

/* A path outside the version directories that the package gives up. */
static int drop_row(struct builder *b, const struct lp_row *r)
{
	int is_link = !strcmp(r->type, "symlink"), own, e;
	struct found f;

	e = del_row(b, r->path);
	if (!e)
		e = look(b, r->path, &f);
	if (e || !f.exists)
		return e;
	if (is_link)
		own = S_ISLNK(f.st.st_mode) && !strcmp(f.sum, r->sum);
	else
		own = S_ISREG(f.st.st_mode) &&
		      (!strcmp(r->type, "file") || !strcmp(f.sum, r->sum));
	if (own) {
		e = remove_path(b, r->path, 0);
		/* Edited after this it is not to go any more. */
		if (!e && strcmp(r->type, "file"))
			memcpy(b->j->acts[b->j->nacts - 1].expect, f.sum,
			       sizeof(f.sum));
		return e;
	}
	if (strcmp(r->type, "shortcut"))
		lp_warn(b->lp, "%s was changed and is kept", r->path);
	return LP_OK;
}

/* --- one package ---------------------------------------------------------------------- */

int lp_disk_manifest(lp_ctx *lp, const struct lp_package *p,
		     const char *version, int must, struct lp_pkg **out)
{
	char *dir = lp_version_dir(p, version), *path, *text;
	size_t n;
	int r;

	*out = NULL;
	path = dir ? lp_fmt("%s/" LP_META "/manifest.json", dir) : NULL;
	free(dir);
	if (!path)
		return lp_nomem(lp);
	r = lpf_read(lp, path, 1u << 20, &text, &n);
	if (!r) {
		r = lp_manifest_read(lp, text, n, path, out);
		free(text);
	} else if (r == LP_ENOTFOUND) {
		lp_fail(lp, r, "%s is missing", path);
	}
	if (!r && (strcmp((*out)->p.id, p->id) ||
		   strcmp((*out)->p.version, version))) {
		lp_pkg_free(*out);
		*out = NULL;
		r = lp_fail(lp, LP_EFORMAT, "%s belongs to another package",
			    path);
	}
	free(path);
	if (r && r != LP_ENOMEM && !must) {
		lp_warn(lp, "%s", lp->err);
		r = LP_OK;
	}
	return r;
}

/* "versions" and the package's directory, when they were left standing with
 * nobody to own them: they go with the package again. */
static int adopt_parents(struct builder *b, const char *dir, const char *owner)
{
	char path[LP_PATH_MAX];

	snprintf(path, sizeof(path), "%s", dir);
	for (int i = 0; i < 2; i++) {
		char *now = NULL;
		int e;

		*strrchr(path, '/') = '\0';
		if (added_by(b, path))
			continue;
		e = lp_db_owner(b->lp, path, &now);
		if (!e && !now)
			e = add_row(b, LP_ROW_ADD, path, owner, "",
				    "directory", 0755);
		free(now);
		if (e)
			return e;
	}
	return LP_OK;
}

/* The new version's directory: put into place, over a former copy of the
 * same version when there is one. */
static int put_tree(struct builder *b, struct lp_change *c, const char *dir)
{
	struct item it = { .path = dir, .mode = 0755 };
	int left = lp_strings_has(&b->leftovers, dir), e = LP_OK;
	int exists = lpf_exists(b->lp, dir);
	char found[LP_PATH_MAX];
	struct stat st;

	if (exists < 0)
		return lp_fail_sys(b->lp, "%s", dir);
	if (exists) {
		/* What a removal left standing around somebody's file may be
		 * nothing but directories by now; that is no obstacle. */
		if (lpf_lstat(b->lp, dir, &st))
			return lp_fail_sys(b->lp, "%s", dir);
		if (!S_ISDIR(st.st_mode))
			return conflict(b, dir, c->pkg->p.name, NULL);
		e = lp_tree_foreign(b->lp, dir, dir, found);
		if (e)
			return e;
		if (found[0])
			return conflict(b, found, c->pkg->p.name, NULL);
	}
	if (left)
		e = add_row(b, LP_ROW_UNLEFT, dir, "", "", "", 0);
	if (!e)
		e = add_row(b, LP_ROW_UNTREE, dir, "", "", "", 0);
	if (!e)
		e = place(b, c, &it, PH_TREE, exists);
	if (e)
		return e;
	b->j->acts[b->placed].tree = 1;
	e = add_row(b, LP_ROW_TREE, dir, c->pkg->p.id, "", "", 0);
	return e ? e : adopt_parents(b, dir, c->pkg->p.id);
}

static int wanted(const struct lp_change *c, const struct builder *b,
		  const char *path)
{
	for (size_t i = 0; i < c->pkg->ninst; i++)
		if (!strcmp(c->pkg->inst[i].path, path))
			return 1;
	return lp_strings_has(&b->keep, path);
}

static int add_op(struct builder *b, const struct lp_change *c,
		  const char *previous, const char *dir)
{
	struct lp_journal *j = b->j;
	struct lp_jop *o;

	if (LP_GROW(j->ops, j->cops, j->nops))
		return lp_nomem(b->lp);
	o = &j->ops[j->nops++];
	o->kind = c->kind;
	o->id = strdup(c->pkg->p.id);
	o->version = strdup(c->pkg->p.version);
	o->old = strdup(c->old ? c->old->p.version : "");
	o->previous = strdup(previous);
	o->dir = strdup(dir);
	o->is_explicit = !c->automatic;
	return o->id && o->version && o->old && o->previous && o->dir ?
		       LP_OK : lp_nomem(b->lp);
}

static int build_change(struct builder *b, struct lp_change *c)
{
	const struct lp_package *p = &c->pkg->p;
	const char *previous = "", *drop = "";
	struct lp_rows rows = { 0 };
	struct lp_pkg *old = NULL;
	char *base = lp_base_dir(p), *dir = lp_version_dir(p, p->version);
	char *versions = base ? lp_fmt("%s/versions", base) : NULL;
	char *current = base ? lp_fmt("%s/current", base) : NULL;
	int e = LP_OK, coming = c->kind != LP_OP_REMOVE;

	if (!base || !dir || !versions || !current) {
		e = lp_nomem(b->lp);
		goto out;
	}
	if (c->kind == LP_OP_MARK) {
		e = add_op(b, c, "", dir);
		goto out;
	}
	if (c->old) {
		if (c->old->p.kind != p->kind) {
			e = lp_fail(b->lp, LP_ECONFLICT, "%s cannot be "
				    "updated: it changed between application "
				    "and library", p->name);
			goto out;
		}
		if (c->kind == LP_OP_UPDATE) {
			previous = c->old->p.version;
			drop = c->old->p.previous_version;
			if (!strcmp(drop, p->version))
				drop = "";	/* replaced */
		} else if (c->kind == LP_OP_ROLLBACK) {
			drop = c->old->p.version;
		} else {
			previous = c->old->p.previous_version;
		}
		e = lp_db_rows(b->lp, p->id, NULL, &rows);
		if (!e)
			e = lp_disk_manifest(b->lp, p, c->old->p.version, 0,
					     &old);
		if (e)
			goto out;
	}
	e = add_op(b, c, previous, dir);
	if (e)
		goto out;
	if (coming) {
		struct item it = { .path = current, .type = "symlink",
				   .mode = 0777 };
		const struct lp_row *r = lp_rows_find(&rows, current);
		char *owner = NULL;

		if (c->kind != LP_OP_ROLLBACK)
			e = put_tree(b, c, dir);
		if (!e && !r)
			e = lp_db_owner(b->lp, current, &owner);
		if (!e && owner)
			e = conflict(b, current, p->name, owner);
		free(owner);
		if (e)
			goto out;
		it.text = lp_fmt("versions/%s", p->version);
		e = it.text ? text_sum(b->lp, it.text, it.sum) :
			      lp_nomem(b->lp);
		if (!e)
			e = put_plain(b, c, &it, r, PH_CURRENT);
		free(it.text);
		for (size_t i = 0; i < c->pkg->ninst && !e; i++)
			e = put_item(b, c, &c->pkg->inst[i], base, dir, &rows,
				     old);
	}
	/* What the former version had and this one has not. */
	for (size_t i = 0; i < rows.n && !e; i++) {
		const struct lp_row *r = &rows.v[i];

		if (lp_path_in(r->path, versions) && strcmp(r->path, versions))
			continue;
		if (!strcmp(r->type, "directory")) {
			if (lp_rows_add(&b->dirs, r->path, r->owner, "",
					"directory", r->perm))
				e = lp_nomem(b->lp);
		} else if (!coming || (strcmp(r->path, current) &&
				       !wanted(c, b, r->path))) {
			e = drop_row(b, r);
		}
	}
	for (size_t i = 0; old && i < old->ninst && !e; i++) {
		const struct lp_inst *in = &old->inst[i];
		char sum[LP_SHA_HEX];

		if (in->kind != LP_INST_SHORTCUT ||
		    (coming && wanted(c, b, in->path)))
			continue;
		e = old_shortcut(b, old, in->path, sum);
		if (!e)
			e = add_finish(b, LP_FIN_SHORTCUT,
				       strrchr(in->path, '/') + 1, "", sum);
	}
	if (!e && drop[0])
		e = drop_tree(b, p, drop, &rows);
	if (!e && !coming) {
		e = drop_tree(b, p, c->old->p.version, &rows);
		if (!e && c->old->p.previous_version[0])
			e = drop_tree(b, p, c->old->p.previous_version, &rows);
	}
out:
	lp_pkg_free(old);
	lp_rows_free(&rows);
	free(base);
	free(dir);
	free(versions);
	free(current);
	return e;
}

/* --- directories ------------------------------------------------------------------------ */

static int cmp_dirs(const void *a, const void *b)
{
	return strcmp(((const struct lp_row *)b)->path,
		      ((const struct lp_row *)a)->path);
}

/*
 * A directory a package made is shared with whoever came later.  It goes
 * when nothing stays in it, and is handed to another package that has
 * something in it otherwise.
 */
static int settle_dir(struct builder *b, const struct lp_row *d)
{
	const char *heir = NULL;
	struct lp_rows below;
	int e, r;

	for (size_t i = 0; i < b->j->nrows; i++) {
		const struct lp_jrow *w = &b->j->rows[i];

		if ((w->kind != LP_ROW_ADD && w->kind != LP_ROW_TREE) ||
		    !lp_path_in(w->r.path, d->path) ||
		    !strcmp(w->r.path, d->path))
			continue;
		if (!strcmp(w->r.owner, d->owner))
			return LP_OK;
		if (!heir || strcmp(w->r.owner, heir) < 0)
			heir = w->r.owner;
	}
	r = heir ? 0 : empties(b, d->path);
	if (r < 0)
		return del_row(b, d->path);
	if (r) {
		e = del_row(b, d->path);
		return e ? e : remove_dir(b, d->path, d->perm);
	}
	e = lp_db_rows(b->lp, NULL, d->path, &below);
	if (e)
		return e;
	for (size_t i = 0; i < below.n; i++) {
		const char *o;

		if (!strcmp(below.v[i].path, d->path))
			continue;
		o = final_owner(b, below.v[i].path, below.v[i].owner);
		if (!o)
			continue;
		if (!strcmp(o, d->owner)) {
			lp_rows_free(&below);
			return LP_OK;
		}
		if (!heir || strcmp(o, heir) < 0)
			heir = o;
	}
	e = del_row(b, d->path);
	if (!e && heir) {
		e = add_row(b, LP_ROW_ADD, d->path, heir, "", "directory",
			    d->perm);
	} else if (!e) {
		int left = 0;

		for (size_t i = 0; i < b->left.n; i++)
			left |= lp_path_in(b->left.v[i], d->path);
		for (size_t i = 0; i < b->leftovers.n; i++)
			left |= lp_path_in(b->leftovers.v[i], d->path);
		if (left)
			e = add_row(b, LP_ROW_LEFTOVER, d->path, "", "", "",
				    0);
	}
	lp_rows_free(&below);
	return e;
}

/* --- all together ------------------------------------------------------------------------- */

static int cmp_action(const void *a, const void *b)
{
	const struct lp_action *x = a, *y = b;

	if (x->phase != y->phase)
		return x->phase - y->phase;
	return x->seq < y->seq ? -1 : x->seq > y->seq;
}

static int find_caches(struct builder *b)
{
	static const struct {
		const char *dir;
		enum lp_fin_kind kind;
	} caches[] = {
		{ "/usr/share/applications", LP_FIN_APPLICATIONS },
		{ "/usr/share/glib-2.0/schemas", LP_FIN_SCHEMAS },
		{ "/usr/share/mime/packages", LP_FIN_MIME },
	};
	static const char icons[] = "/usr/share/icons/";
	int e = LP_OK;

	for (size_t i = 0; i < b->j->nacts && !e; i++) {
		const struct lp_action *a = &b->j->acts[i];

		for (size_t k = 0; k < LP_COUNT(caches) && !e; k++)
			if (lp_path_in(a->path, caches[k].dir))
				e = add_finish(b, caches[k].kind, "", "", "");
		if (!e && !strncmp(a->path, icons, sizeof(icons) - 1)) {
			const char *t = a->path + sizeof(icons) - 1;
			char *theme = strndup(t, strcspn(t, "/"));

			e = theme ? add_finish(b, LP_FIN_ICONS, theme, "",
					       "") : lp_nomem(b->lp);
			free(theme);
		}
	}
	return e;
}

int lp_build(lp_ctx *lp, struct lp_plan *plan, struct lp_journal *j)
{
	struct builder b = { .lp = lp, .plan = plan, .j = j };
	int e;

	j->time = lp_now(lp);
	j->operation = strdup(plan->operation);
	if (!j->operation)
		return lp_nomem(lp);
	if (lpf_dev(lp, LP_TXN_DIR "/x", &b.txn_dev, NULL))
		return lp_fail_sys(lp, "%s", LP_TXN_DIR);
	e = lp_db_leftovers(lp, &b.leftovers);
	/* Removals first: what comes sees what goes. */
	for (int coming = 0; coming < 2; coming++)
		for (size_t i = 0; i < plan->n && !e; i++)
			if ((plan->c[i].kind != LP_OP_REMOVE) == coming)
				e = build_change(&b, &plan->c[i]);
	if (!e && b.dirs.n > 1)
		qsort(b.dirs.v, b.dirs.n, sizeof(*b.dirs.v), cmp_dirs);
	for (size_t i = 0; i < b.dirs.n && !e; i++)
		e = settle_dir(&b, &b.dirs.v[i]);
	if (!e && j->nacts > 1)
		qsort(j->acts, j->nacts, sizeof(*j->acts), cmp_action);
	if (!e)
		e = find_caches(&b);
	lp_strings_free(&b.removed);
	lp_strings_free(&b.left);
	lp_strings_free(&b.keep);
	lp_strings_free(&b.leftovers);
	lp_rows_free(&b.dirs);
	return e;
}

/* --- running programs ------------------------------------------------------------------------ */

int lp_running(lp_ctx *lp, const char *dir, struct lp_strings *names)
{
	static const char gone[] = " (deleted)";
	char exe[LP_PATH_MAX], path[300], *host;
	struct dirent *d;
	struct lp_at at;
	int r = LP_OK;
	DIR *proc;

	if (lpf_at(lp, dir, &at))
		return errno == ENOENT ? LP_OK : lp_fail_sys(lp, "%s", dir);
	host = lp_fmt("%s%s/%s", lp->root, at.canon, at.name);
	lpf_at_close(&at);
	if (!host)
		return lp_nomem(lp);
	proc = opendir("/proc");
	while (proc && !r && (d = readdir(proc))) {
		const char *name;
		ssize_t n;

		if (d->d_name[strspn(d->d_name, "0123456789")])
			continue;
		snprintf(path, sizeof(path), "/proc/%s/exe", d->d_name);
		n = readlink(path, exe, sizeof(exe) - 1);
		if (n <= 0)
			continue;
		exe[n] = '\0';
		if ((size_t)n > sizeof(gone) &&
		    !strcmp(exe + n - (sizeof(gone) - 1), gone))
			exe[n - (ssize_t)(sizeof(gone) - 1)] = '\0';
		if (!lp_path_in(exe, host))
			continue;
		name = strrchr(exe, '/') + 1;
		if (!lp_strings_has(names, name) && lp_strings_add(names, name))
			r = lp_nomem(lp);
	}
	if (proc)
		closedir(proc);
	free(host);
	return r;
}

int lp_check_running(lp_ctx *lp, const struct lp_plan *plan)
{
	struct lp_strings names = { 0 };
	struct lp_buf text = { 0 };
	const char *who = NULL;
	int r = LP_OK;

	if (plan->flags & LP_FORCE_RUNNING)
		return LP_OK;
	for (size_t i = 0; i < plan->n && !r; i++) {
		const struct lp_change *c = &plan->c[i];
		const char *v[2] = { c->pkg->p.version, "" };

		/* A rollback leaves the running version where it is, and an
		 * update keeps it; only a version whose very directory is
		 * taken away or replaced must not be in use. */
		if (c->kind == LP_OP_ROLLBACK || c->kind == LP_OP_MARK)
			continue;
		if (c->kind == LP_OP_REMOVE)
			v[1] = c->pkg->p.previous_version;
		for (int k = 0; k < 2 && !r; k++) {
			char *dir;

			if (!v[k][0])
				continue;
			dir = lp_version_dir(&c->pkg->p, v[k]);
			r = dir ? lp_running(lp, dir, &names) : lp_nomem(lp);
			free(dir);
		}
		if (names.n && !who)
			who = c->pkg->p.name;
	}
	for (size_t i = 0; i < names.n; i++)
		lp_buf_fmt(&text, "%s%s", i ? ", " : "", names.v[i]);
	if (!r && text.failed)
		r = lp_nomem(lp);
	if (!r && names.n)
		r = lp_fail(lp, LP_EBUSY, "%s is in use; close these programs "
			    "first: %s", who, text.p);
	lp_buf_free(&text);
	lp_strings_free(&names);
	return r;
}

/* --- disk space ------------------------------------------------------------------------------- */

struct need {
	dev_t dev;
	uint64_t bytes;
	char top[LP_PATH_MAX];
};

static int add_need(lp_ctx *lp, struct need *v, size_t *n, const char *path,
		    uint64_t bytes)
{
	char top[LP_PATH_MAX];
	dev_t dev;
	size_t i;

	if (lpf_dev(lp, path, &dev, top))
		return lp_fail_sys(lp, "%s", path);
	for (i = 0; i < *n; i++)
		if (v[i].dev == dev)
			break;
	if (i == *n) {
		v[i].dev = dev;
		v[i].bytes = 0;
		strcpy(v[i].top, top);
		++*n;
	}
	v[i].bytes += bytes;
	return LP_OK;
}

int lp_free_bytes(int fd, uint64_t *bytes)
{
	struct statvfs sv;

	if (fstatvfs(fd, &sv))
		return -1;
	*bytes = (uint64_t)sv.f_bavail *
		 (sv.f_frsize ? sv.f_frsize : sv.f_bsize);
#ifdef LP_TEST_HOOKS
	if (getenv("LIKEPKG_TEST_FREE"))
		lp_test_free_bytes = atoll(getenv("LIKEPKG_TEST_FREE"));
	if (lp_test_free_bytes >= 0)
		*bytes = (uint64_t)lp_test_free_bytes;
#endif
	return 0;
}

int lp_check_space(lp_ctx *lp, const struct lp_plan *plan)
{
	struct need *v = calloc(plan->n + 2, sizeof(*v));
	size_t n = 0;
	int r;

	if (!v)
		return lp_nomem(lp);
	/* The journal, the database and its own journal. */
	r = add_need(lp, v, &n, LP_TXN_DIR "/x", 2u << 20);
	for (size_t i = 0; i < plan->n && !r; i++) {
		const struct lp_change *c = &plan->c[i];
		uint64_t bytes = 0;
		char *dir;

		if (c->kind == LP_OP_REMOVE || c->kind == LP_OP_MARK ||
		    c->kind == LP_OP_ROLLBACK)
			continue;
		if (c->file) {
			for (size_t e = 0; e < c->file->zip.n; e++)
				bytes += ((uint64_t)c->file->zip.e[e].usize +
					  4095) / 4096 * 4096 + 512;
		} else {
			bytes = c->pkg->p.installed_size +
				c->pkg->p.installed_size / 32 + 65536;
			r = add_need(lp, v, &n, LP_PKG_CACHE "/x",
				     c->pkg->file_size);
		}
		dir = lp_version_dir(&c->pkg->p, c->pkg->p.version);
		if (!r)
			r = dir ? add_need(lp, v, &n, dir, bytes) :
				  lp_nomem(lp);
		free(dir);
	}
	for (size_t i = 0; i < n && !r; i++) {
		int p = lpf_dir(lp->rootfd, v[i].top, NULL);
		int fd = p < 0 ? -1 : openat(p, ".", O_RDONLY | O_DIRECTORY |
						     O_CLOEXEC);
		uint64_t have;

		if (p >= 0)
			close(p);
		if (fd < 0 || lp_free_bytes(fd, &have)) {
			r = lp_fail_sys(lp, "%s", v[i].top);
			if (fd >= 0)
				close(fd);
			break;
		}
		close(fd);
		if (have < v[i].bytes)
			r = lp_fail(lp, LP_ESPACE, "not enough disk space on "
				    "%s: %llu MB are needed, %llu MB are free",
				    v[i].top,
				    (unsigned long long)(v[i].bytes >> 20) + 1,
				    (unsigned long long)(have >> 20));
	}
	free(v);
	return r;
}

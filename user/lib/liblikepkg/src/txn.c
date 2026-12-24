/*
 * txn.c - carrying out a plan, and what to do after a crash
 *
 * What makes it safe:
 *
 * - Until the state is COMMITTING nothing outside the transaction's own
 *   places has changed, and undoing means deleting those.
 * - From then on every step can be done and undone from any point, also
 *   half way: a thing prepared at "stage" has not been put into place yet,
 *   and one that was undone is back there.
 * - The row in the database, written with everything else that changes
 *   there, says that the transaction happened.  Nothing that was replaced
 *   is deleted before that row is on the disk.
 * - What somebody edited or added since the plan was made is not ours to take
 *   away: that is looked at just before a thing is moved, and once more, on
 *   what was moved, before the row is written.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "lp_internal.h"

/* --- the steps of a commit ------------------------------------------------------ */

/* Copy a regular file to a new path; mode, times and (for this system)
 * owner of st are given to it.  sum may be NULL. */
static int copy_file(lp_ctx *lp, const char *from, const char *to,
		     const struct stat *st, char sum[LP_SHA_HEX])
{
	unsigned char digest[LP_SHA_LEN];
	struct timespec t[2] = { st->st_mtim, st->st_mtim };
	int in = lpf_open(lp, from), out = -1, r = -1;
	char *buf = malloc(LP_COPY_BUF);
	struct lp_sha h = { 0 };
	struct lp_at at;
	ssize_t n;

	if (in < 0 || !buf || lp_sha_begin(&h))
		goto out;
	if (lpf_at(lp, to, &at))
		goto out;
	out = lps_create(at.dir, at.name, 0600);
	lpf_at_close(&at);
	if (out < 0)
		goto out;
	while ((n = read(in, buf, LP_COPY_BUF)) != 0) {
		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0 || lp_sha_add(&h, buf, (size_t)n) ||
		    lps_write(out, buf, (size_t)n))
			goto out;
	}
	if (lp->live && fchown(out, st->st_uid, st->st_gid))
		goto out;
	if (lps_chmod(out, st->st_mode & 07777) || futimens(out, t) ||
	    lps_fsync(out))
		goto out;
	r = 0;
out:
	{
		int e = errno;

		if (h.ctx && lp_sha_end(&h, digest))
			r = -1;
		if (!r && sum)
			lp_hex(sum, digest, LP_SHA_LEN);
		free(buf);
		if (in >= 0)
			close(in);
		if (out >= 0 && close(out) && !r) {
			e = errno;
			r = -1;
		}
		errno = e;
	}
	return r;
}

/* Give what is at path a second existence at copy, which does not exist.
 * It appears there all at once. */
static int duplicate(lp_ctx *lp, const char *path, const char *copy)
{
	char text[LP_PATH_MAX], *tmp;
	struct lp_at a, b;
	struct stat st;
	int r = -1;

	if (lpf_lstat(lp, path, &st))
		return -1;
	if (S_ISLNK(st.st_mode)) {
		if (lpf_readlink(lp, path, text, sizeof(text)) < 0)
			return -1;
		return lpf_symlink(lp, text, copy);
	}
	if (lpf_at(lp, path, &a))
		return -1;
	if (!lpf_at(lp, copy, &b)) {
		r = lps_link(a.dir, a.name, b.dir, b.name);
		lpf_at_close(&b);
	}
	lpf_at_close(&a);
	if (!r || (errno != EPERM && errno != ENOSYS && errno != EMLINK &&
		   errno != EOPNOTSUPP))
		return r;
	/* A file system without second names. */
	tmp = lp_fmt("%s.tmp", copy);
	if (!tmp || lpf_rmtree(lp, tmp) ||
	    copy_file(lp, path, tmp, &st, NULL) || lpf_rename(lp, tmp, copy)) {
		free(tmp);
		return -1;
	}
	free(tmp);
	return 0;
}

/* 1, 0, or -1: also when a directory is where a file or a link should be.
 * Whoever made it since did not mean it to go. */
static int there_as(lp_ctx *lp, const struct lp_action *a)
{
	struct stat st;

	if (lpf_lstat(lp, a->path, &st))
		return errno == ENOENT ? 0 : -1;
	if (S_ISDIR(st.st_mode) != a->tree) {
		errno = a->tree ? ENOTDIR : EISDIR;
		return -1;
	}
	return 1;
}

/* Set the error text: somebody did something to path. */
static int changed(lp_ctx *lp, const char *path)
{
	return lp_fail(lp, LP_ESTALE, "%s was changed just now", path);
}

/*
 * Whether what an action takes away is still what it was when the plan was
 * made; at is where it is now, its own path or the backup.  LP_ESTALE when
 * it was edited, or when a tree has something in it that no package put
 * there.
 */
static int unchanged(lp_ctx *lp, const struct lp_action *a, const char *at)
{
	char sum[LP_SHA_HEX], found[LP_PATH_MAX];
	int r;

	if (a->expect[0]) {
		if (!lp_path_sum(lp, at, sum) && !strcmp(sum, a->expect))
			return LP_OK;
		return changed(lp, a->path);
	}
	if (!a->tree || !a->old)
		return LP_OK;
	r = lp_tree_foreign(lp, a->path, at, found);
	return r || !found[0] ? r : changed(lp, found);
}

/* Set the error text for a step that failed. */
static int failed(lp_ctx *lp, const struct lp_action *a)
{
	return lp_fail_sys(lp, "%s", a->path);
}

static int place(lp_ctx *lp, const struct lp_action *a)
{
	int staged = lpf_exists(lp, a->stage), there = there_as(lp, a);
	int saved = a->old ? lpf_exists(lp, a->backup) : 0, r;

	if (staged < 0 || there < 0 || saved < 0)
		return failed(lp, a);
	if (!staged) {		/* done before */
		if (there)
			return LP_OK;
		errno = ENOENT;
		return failed(lp, a);
	}
	if (there && !a->old) {	/* appeared since: not ours to replace */
		errno = EEXIST;
		return failed(lp, a);
	}
	if (there) {
		r = unchanged(lp, a, a->path);
		if (r)
			return r;
	}
	if (there && !saved &&
	    (a->tree ? lpf_rename(lp, a->path, a->backup) :
		       duplicate(lp, a->path, a->backup)))
		return failed(lp, a);
	return lpf_rename(lp, a->stage, a->path) ? failed(lp, a) : LP_OK;
}

static int may_stay(int r)
{
	return r && (errno == ENOENT || errno == ENOTEMPTY ||
		     errno == EEXIST || errno == EBUSY) ? 0 : r;
}

static int do_action(lp_ctx *lp, const struct lp_action *a)
{
	int there, saved, r;

	switch (a->act) {
	case LP_ACT_MKDIR:
		if (lpf_mkdir(lp, a->path, a->mode) && errno != EEXIST)
			return failed(lp, a);
		break;
	case LP_ACT_PLACE:
		return place(lp, a);
	case LP_ACT_REMOVE:
		there = there_as(lp, a);
		saved = lpf_exists(lp, a->backup);
		if (there < 0 || saved < 0)
			return failed(lp, a);
		if (!there || saved)
			break;
		r = unchanged(lp, a, a->path);
		if (r)
			return r;
		if (lpf_rename(lp, a->path, a->backup))
			return failed(lp, a);
		break;
	case LP_ACT_RMDIR:
		/* Something may have been put there meanwhile. */
		if (may_stay(lpf_rmdir(lp, a->path)))
			return failed(lp, a);
		break;
	}
	return LP_OK;
}

/* --- and back ---------------------------------------------------------------------- */

/*
 * Whether a configuration file that was put into place has been edited there
 * since: after a crash the system may have been used for days before
 * recovery finds that it has to undo.
 */
static int edited(lp_ctx *lp, const struct lp_journal *j,
		  const struct lp_action *a)
{
	char sum[LP_SHA_HEX];

	for (size_t i = 0; i < j->nrows && !a->tree; i++) {
		const struct lp_jrow *w = &j->rows[i];

		if (w->kind != LP_ROW_ADD || strcmp(w->r.path, a->path) ||
		    strcmp(w->r.type, "config"))
			continue;
		if (lp_path_sum(lp, a->path, sum) || !strcmp(sum, w->r.sum) ||
		    !strcmp(sum, a->expect))
			return 0;
		lp_warn(lp, "%s was edited meanwhile and stays as it is",
			a->path);
		return 1;
	}
	return 0;
}

static int unplace(lp_ctx *lp, const struct lp_journal *j,
		   const struct lp_action *a)
{
	int staged = lpf_exists(lp, a->stage), there = lpf_exists(lp, a->path);
	int saved = a->old ? lpf_exists(lp, a->backup) : 0;

	if (staged < 0 || there < 0 || saved < 0)
		return -1;
	if (there && (saved || (!staged && !a->old)) && edited(lp, j, a))
		return 0;
	if (!a->old || a->tree) {
		if (!staged && there && lpf_rename(lp, a->path, a->stage))
			return -1;
		return saved ? lpf_rename(lp, a->backup, a->path) : 0;
	}
	if (!saved)
		return 0;
	/* The new one goes back to where it was prepared before the old one
	 * takes its place in one step. */
	if (!staged && there && duplicate(lp, a->path, a->stage))
		return -1;
	return lpf_rename(lp, a->backup, a->path);
}

static int undo_action(lp_ctx *lp, const struct lp_journal *j,
		       const struct lp_action *a)
{
	int there, saved;

	switch (a->act) {
	case LP_ACT_MKDIR:
		return may_stay(lpf_rmdir(lp, a->path));
	case LP_ACT_PLACE:
		return unplace(lp, j, a);
	case LP_ACT_REMOVE:
		there = lpf_exists(lp, a->path);
		saved = lpf_exists(lp, a->backup);
		if (there < 0 || saved < 0)
			return -1;
		if (there && saved) {
			lp_warn(lp, "%s was made anew meanwhile; the former "
				"one is not brought back", a->path);
			return 0;
		}
		return saved ? lpf_rename(lp, a->backup, a->path) : 0;
	case LP_ACT_RMDIR:
		if (lpf_mkdir(lp, a->path, a->mode) && errno != EEXIST)
			return -1;
		return 0;
	}
	return 0;
}

static int parent_of(const char *path, char dir[LP_PATH_MAX])
{
	const char *s = strrchr(path, '/');
	size_t n = s ? (size_t)(s - path) : 0;

	if (!s || n >= LP_PATH_MAX)
		return -1;
	memcpy(dir, path, n);
	dir[n] = '\0';
	if (!n)
		strcpy(dir, "/");
	return 0;
}

/* Bring every directory a commit changed to the disk. */
static int sync_dirs(lp_ctx *lp, const struct lp_journal *j)
{
	struct lp_strings dirs = { 0 };
	char dir[LP_PATH_MAX];
	int r = LP_OK;

	for (size_t i = 0; i < j->nacts && !r; i++) {
		const struct lp_action *a = &j->acts[i];
		const char *paths[] = { a->path, a->stage, a->backup };

		for (size_t k = 0; k < 3 && !r; k++)
			if (paths[k][0] && !parent_of(paths[k], dir) &&
			    lp_strings_add(&dirs, dir))
				r = lp_nomem(lp);
	}
	lp_strings_sort(&dirs);
	for (size_t i = 0; i < dirs.n && !r; i++) {
		if (i && !strcmp(dirs.v[i - 1], dirs.v[i]))
			continue;
		if (lpf_sync_dir(lp, dirs.v[i]) && errno != ENOENT)
			r = lp_fail_sys(lp, "%s", dirs.v[i]);
	}
	lp_strings_free(&dirs);
	return r;
}

static int commit(lp_ctx *lp, const struct lp_journal *j, lp_progress_fn fn,
		  void *data)
{
	struct lp_progress p = { .phase = LP_PHASE_COMMIT, .id = "",
				 .name = "", .total = j->nacts };

	for (size_t i = 0; i < j->nacts; i++) {
		int r = do_action(lp, &j->acts[i]);

		if (r)
			return r;
		p.done = i + 1;
		if (fn)
			fn(data, &p);
	}
	/* Between the look at a thing and its move somebody may still have
	 * written to it; this is the last moment to give it back. */
	for (size_t i = 0; i < j->nacts; i++) {
		const struct lp_action *a = &j->acts[i];
		int r, saved = a->old ? lpf_exists(lp, a->backup) : 0;

		if (saved < 0)
			return failed(lp, a);
		r = saved ? unchanged(lp, a, a->backup) : LP_OK;
		if (r)
			return r;
	}
	return sync_dirs(lp, j);
}

static int undo(lp_ctx *lp, const struct lp_journal *j)
{
	int r = LP_OK;

	/* Go on after a failure: the more is back, the better. */
	for (size_t i = j->nacts; i--;)
		if (undo_action(lp, j, &j->acts[i]) && !r)
			r = lp_fail_sys(lp, "%s", j->acts[i].path);
	return r ? r : sync_dirs(lp, j);
}

/* --- the transaction's own places --------------------------------------------------- */

static int rm(lp_ctx *lp, const char *path)
{
	return lpf_rmtree(lp, path) ? lp_fail_sys(lp, "%s", path) : LP_OK;
}

/*
 * Delete everything a transaction kept for itself: once it is in the
 * database, or undone, or never began to commit.  The journal goes after
 * the places only it knows, the state last.
 */
static int cleanup(lp_ctx *lp, uint64_t id, const struct lp_journal *j)
{
	static const char *const parts[] = { "staged", "backups", "journal",
					     "" };
	char *dir = lp_txn_path(id, "");
	int r = LP_OK;

	if (!dir)
		return lp_nomem(lp);
	for (size_t i = 0; j && i < j->nacts && !r; i++) {
		const struct lp_action *a = &j->acts[i];

		if (a->stage[0] && !lp_path_in(a->stage, dir))
			r = rm(lp, a->stage);
		if (!r && a->backup[0] && !lp_path_in(a->backup, dir))
			r = rm(lp, a->backup);
	}
	for (size_t i = 0; i < LP_COUNT(parts) && !r; i++) {
		char *path = lp_txn_path(id, parts[i]);

		r = path ? rm(lp, path) : lp_nomem(lp);
		free(path);
	}
	free(dir);
	return r;
}

/* The transaction is in the database: what remains can only be late. */
static int after_commit(lp_ctx *lp, const struct lp_journal *j,
			lp_progress_fn fn, void *data)
{
	int r;

	/* SQLite does not wait for the end of its own journal to be on the
	 * disk; without it the row could be gone after a power failure. */
	if (lpf_sync_dir(lp, LP_DB_DIR))
		return lp_fail_sys(lp, "%s", LP_DB_DIR);
	r = lp_state_write(lp, j->id, LP_ST_COMMITTED);
	if (r)
		return r;
	lp_finish(lp, j, fn, data);
	return cleanup(lp, j->id, j);
}

static int roll_back(lp_ctx *lp, const struct lp_journal *j)
{
	int r;

	/* Going on without this state is no danger: a crash would then have
	 * recovery complete the transaction instead of undoing it. */
	lp_state_write(lp, j->id, LP_ST_ROLLING_BACK);
	r = undo(lp, j);
	if (!r)
		r = lp_state_write(lp, j->id, LP_ST_ROLLED_BACK);
	return r ? r : cleanup(lp, j->id, j);
}

/*
 * The part that must not stop half way.  Returns LP_OK when the transaction
 * is in the database; otherwise everything is as before, or, when even
 * undoing failed, *open is set and recovery has to look at it again.
 */
static int carry_out(lp_ctx *lp, const struct lp_journal *j, lp_progress_fn fn,
		     void *data, int *open)
{
	char err[sizeof(lp->err)];
	int r, yes = 0;

	*open = 0;
	r = commit(lp, j, fn, data);
	if (!r) {
		r = lp_db_apply(lp, j);
		if (r) {
			memcpy(err, lp->err, sizeof(err));
			/* What is written decides, not the error. */
			if (lp_db_has_txn(lp, j->id, &yes)) {
				*open = 1;
				return r;
			}
			memcpy(lp->err, err, sizeof(err));
			if (yes)
				r = LP_OK;
		}
	}
	if (!r)
		return LP_OK;
	memcpy(err, lp->err, sizeof(err));
	if (roll_back(lp, j)) {
		*open = 1;
		lp_warn(lp, "undoing is not finished: %s", lp->err);
	}
	memcpy(lp->err, err, sizeof(err));
	return r;
}

/* --- after a crash --------------------------------------------------------------------- */

static int recover_one(lp_ctx *lp, uint64_t id)
{
	struct lp_journal j;
	enum lp_state st;
	int in_db, r, have = 0, open;

	r = lp_db_has_txn(lp, id, &in_db);
	if (!r)
		r = lp_state_read(lp, id, &st);
	if (r)
		return r;
	r = lp_journal_read(lp, id, &j);
	if (!r)
		have = 1;
	else if (r == LP_EFORMAT && (in_db || st < LP_ST_COMMITTING ||
				     st == LP_ST_ROLLED_BACK))
		lp_warn(lp, "%s", lp->err);	/* not needed any more */
	else if (r != LP_ENOTFOUND)
		return r;
	r = LP_OK;
	if (in_db) {
		r = have ? after_commit(lp, &j, NULL, NULL) :
			   cleanup(lp, id, NULL);
		goto out;
	}
	switch (st) {
	case LP_ST_NONE:
	case LP_ST_CREATED:
	case LP_ST_RESOLVED:
	case LP_ST_STAGING:
	case LP_ST_PREPARED:
	case LP_ST_ROLLED_BACK:
		r = cleanup(lp, id, have ? &j : NULL);
		break;
	case LP_ST_COMMITTING:
	case LP_ST_COMMITTED:
	case LP_ST_ROLLING_BACK:
		if (!have) {
			r = lp_fail(lp, LP_EIO, "the journal of transaction "
				    "%llu is missing", (unsigned long long)id);
			break;
		}
		if (st == LP_ST_ROLLING_BACK) {
			r = roll_back(lp, &j);
			break;
		}
		r = carry_out(lp, &j, NULL, NULL, &open);
		if (!r) {
			r = after_commit(lp, &j, NULL, NULL);
		} else if (!open) {
			lp_warn(lp, "an interrupted installation could not be "
				"completed and was undone: %s", lp->err);
			r = LP_OK;
		}
		break;
	case LP_ST_BAD:
		r = lp_fail(lp, LP_EIO, "the state of transaction %llu is "
			    "not readable", (unsigned long long)id);
		break;
	}
out:
	if (have)
		lp_journal_free(&j);
	return r;
}

/* Delete what is recorded in rows from a directory, and the directory when
 * it is recorded and nothing is left in it.  Never goes through a link. */
static int purge_dir(lp_ctx *lp, const char *dir, const struct lp_rows *rows)
{
	struct lp_strings names;
	int r = LP_OK;

	if (lpf_list(lp, dir, &names))
		return errno == ENOENT ? LP_OK : lp_fail_sys(lp, "%s", dir);
	for (size_t i = 0; i < names.n && !r; i++) {
		char *path = lp_fmt("%s/%s", dir, names.v[i]);
		const struct lp_row *w = path ? lp_rows_find(rows, path) :
						NULL;
		struct stat st;

		if (!path)
			r = lp_nomem(lp);
		else if (!w)
			;	/* somebody else's */
		else if (lpf_lstat(lp, path, &st))
			r = lp_fail_sys(lp, "%s", path);
		else if (S_ISDIR(st.st_mode) && !strcmp(w->type, "directory"))
			r = purge_dir(lp, path, rows);
		else if (!S_ISDIR(st.st_mode) &&
			 strcmp(w->type, "directory") && lpf_unlink(lp, path))
			r = lp_fail_sys(lp, "%s", path);
		free(path);
	}
	lp_strings_free(&names);
	if (!r && lp_rows_find(rows, dir) && may_stay(lpf_rmdir(lp, dir)))
		r = lp_fail_sys(lp, "%s", dir);
	return r;
}

/* LP_OK also when files of somebody else are left. */
static int purge_tree(lp_ctx *lp, const char *dir)
{
	char found[LP_PATH_MAX];
	struct lp_rows rows;
	int r = lp_db_tree(lp, dir, &rows);

	if (!r && lpf_exists(lp, dir) == 1)
		r = purge_dir(lp, dir, &rows);
	lp_rows_free(&rows);
	if (!r && lpf_exists(lp, dir) == 1 &&
	    !lp_tree_foreign(lp, dir, dir, found) && found[0])
		lp_warn(lp, "%s belongs to no package and stays", found);
	return r;
}

/*
 * Delete the version directories that were kept only because a program was
 * running from them, and the directories around them.
 */
static void purge_leftovers(lp_ctx *lp)
{
	struct lp_strings left;

	/* Sorted backwards: what is inside comes before what is around. */
	if (lp_db_leftovers(lp, &left)) {
		lp_warn(lp, "%s", lp->err);
		return;
	}
	for (size_t i = 0; i < left.n; i++) {
		const char *path = left.v[i];
		struct lp_strings names = { 0 };
		char *owner = NULL;
		int gone = 0;

		if (lp_db_owner(lp, path, &owner))
			continue;
		if (owner) {
			gone = 1;	/* installed again */
		} else if (lp_is_version_dir(path)) {
			if (!lp_running(lp, path, &names) && !names.n) {
				gone = !purge_tree(lp, path);
				if (!gone)
					lp_warn(lp, "%s", lp->err);
			}
		} else if (!lpf_rmdir(lp, path) || errno == ENOENT) {
			gone = 1;
		} else if (errno == ENOTEMPTY || errno == EEXIST) {
			/* Still something of ours in it, or other files. */
			gone = 1;
			for (size_t k = 0; k < i; k++)
				if (left.v[k][0] &&
				    lp_path_in(left.v[k], path))
					gone = 0;
		}
		if (gone) {
			if (lp_db_leftover_del(lp, path))
				lp_warn(lp, "%s", lp->err);
			left.v[i][0] = '\0';
		}
		lp_strings_free(&names);
		free(owner);
	}
	lp_strings_free(&left);
}

/* Give everybody the list as it is now.  What happened has happened, with or
 * without it; the next command or recovery tries again. */
static void publish(lp_ctx *lp)
{
	char err[sizeof(lp->err)];

	memcpy(err, lp->err, sizeof(err));
	if (lp_db_publish(lp))
		lp_warn(lp, "the list of installed packages is not up to date "
			"for users other than root: %s", lp->err);
	memcpy(lp->err, err, sizeof(err));
}

/* Files of the package cache that lost their maker before their name. */
static void sweep_cache(lp_ctx *lp)
{
	struct lp_strings names;

	if (lpf_list(lp, LP_PKG_CACHE, &names))
		return;
	for (size_t i = 0; i < names.n; i++) {
		char *path;

		if (strncmp(names.v[i], ".new-", 5))
			continue;
		path = lp_fmt(LP_PKG_CACHE "/%s", names.v[i]);
		if (path)
			lpf_unlink(lp, path);
		free(path);
	}
	lp_strings_free(&names);
}

static int is_number(const char *s)
{
	return *s && !s[strspn(s, "0123456789")];
}

static int recover_locked(lp_ctx *lp, int *count)
{
	struct lp_strings names;
	int r = LP_OK;

	if (lpf_list(lp, LP_TXN_DIR, &names)) {
		if (errno != ENOENT)
			return lp_fail_sys(lp, "%s", LP_TXN_DIR);
		memset(&names, 0, sizeof(names));
	}
	/* Oldest first; normally there is one at most.  Stop at trouble:
	 * a later one was made on top of it. */
	for (size_t i = 0; i < names.n && !r; i++)
		if (is_number(names.v[i])) {
			r = recover_one(lp, strtoull(names.v[i], NULL, 10));
			++*count;
		}
	lp_strings_free(&names);
	if (!r) {
		sweep_cache(lp);
		purge_leftovers(lp);
	}
	publish(lp);
	return r;
}

/* Whether there is anything to do, without a lock and without writing. */
static int recovery_needed(lp_ctx *lp)
{
	struct lp_strings names;
	int need = 0;

	if (lpf_list(lp, LP_TXN_DIR, &names))
		return errno != ENOENT;
	for (size_t i = 0; i < names.n; i++)
		need |= is_number(names.v[i]);
	lp_strings_free(&names);
	if (!need && !lpf_list(lp, LP_PKG_CACHE, &names)) {
		for (size_t i = 0; i < names.n; i++)
			need |= !strncmp(names.v[i], ".new-", 5);
		lp_strings_free(&names);
	}
	if (!need) {
		if (lp_db_leftovers(lp, &names))
			return 1;
		need = names.n != 0;
		lp_strings_free(&names);
	}
	return need || !lp_db_published(lp);
}

/*
 * Asked to end in the middle of a commit, the process finishes it first: the
 * signals wait.  The programs run after a commit inherit this, so Ctrl-C does
 * not stop those either.
 */
static void hold_signals(sigset_t *old)
{
	static const int sigs[] = { SIGINT, SIGTERM, SIGHUP, SIGQUIT,
				    SIGPIPE };
	sigset_t set;

	sigemptyset(&set);
	for (size_t i = 0; i < LP_COUNT(sigs); i++)
		sigaddset(&set, sigs[i]);
	sigprocmask(SIG_BLOCK, &set, old);
}

static void release_signals(const sigset_t *old)
{
	sigprocmask(SIG_SETMASK, old, NULL);
}

int lp_recover(lp_ctx *lp, int *nrecovered)
{
	int lock, r, n = 0;
	sigset_t mask;

	if (nrecovered)
		*nrecovered = 0;
	if (lp->read_only)
		return lp_fail(lp, LP_EPERM, "%s", lp_strerror(LP_EPERM));
	if (!recovery_needed(lp))
		return LP_OK;
	lock = lp_lock_file(lp, "lock");
	if (lock < 0)
		return lock;
	hold_signals(&mask);
	r = recover_locked(lp, &n);
	release_signals(&mask);
	close(lock);
	if (nrecovered)
		*nrecovered = n;
	return r;
}

/* --- preparing ------------------------------------------------------------------------- */

struct staging {
	lp_ctx *lp;
	struct lp_progress p;
	lp_progress_fn fn;
	void *data;
	int fd;			/* the file being written */
	char dir[LP_PATH_MAX];	/* the directory dirfd is */
	int dirfd;
};

static int write_sink(void *data, const void *p, size_t n)
{
	struct staging *s = data;

	if (lps_write(s->fd, p, n))
		return lp_fail_sys(s->lp, "unpacking %s", s->p.name);
	s->p.done += n;
	if (s->fn && s->fn(s->data, &s->p))
		return lp_fail(s->lp, LP_ECANCELLED, "cancelled");
	return LP_OK;
}

/* Have the directory of path open, made if need be; returns the name. */
static const char *enter(struct staging *s, const char *path)
{
	char dir[LP_PATH_MAX];

	if (parent_of(path, dir)) {
		errno = ENAMETOOLONG;
		return NULL;
	}
	if (s->dirfd < 0 || strcmp(dir, s->dir)) {
		if (s->dirfd >= 0)
			close(s->dirfd);
		s->dirfd = -1;
		if (lpf_mkdirs(s->lp, dir, 0755))
			return NULL;
		s->dirfd = lpf_dir(s->lp->rootfd, dir, NULL);
		if (s->dirfd < 0)
			return NULL;
		strcpy(s->dir, dir);
	}
	return strrchr(path, '/') + 1;
}

static int stage_entry(struct staging *s, struct lp_pkgfile *f, size_t i,
		       const char *path)
{
	const struct timespec when[2] = {
		{ .tv_sec = (time_t)f->pkg->built },
		{ .tv_sec = (time_t)f->pkg->built },
	};
	const struct lp_zent *e = &f->zip.e[i];
	const char *name = enter(s, path);
	int r;

	if (!name)
		return lp_fail_sys(s->lp, "%s", path);
	if (e->mode == 0120777) {
		if (lps_symlink(f->links[i], s->dirfd, name))
			return lp_fail_sys(s->lp, "%s", path);
		utimensat(s->dirfd, name, when, AT_SYMLINK_NOFOLLOW);
		return LP_OK;
	}
	s->fd = lps_create(s->dirfd, name, 0600);
	if (s->fd < 0)
		return lp_fail_sys(s->lp, "%s", path);
	/* The list and its signature were checked as a whole and are not in
	 * the list. */
	r = i == 1 || i == 2 ?
		    lp_zip_unpack(s->lp, &f->zip, e, write_sink, s) :
		    lp_pkgfile_unpack(s->lp, f, e, write_sink, s);
	if (!r && (lps_chmod(s->fd, e->mode & 0777) || futimens(s->fd, when)))
		r = lp_fail_sys(s->lp, "%s", path);
	if (close(s->fd) && !r)
		r = lp_fail_sys(s->lp, "%s", path);
	return r;
}

/* Unpack a package into the directory that becomes its version. */
static int stage_tree(struct staging *s, const struct lp_action *a)
{
	struct lp_pkgfile *f = a->from->file;
	int r = LP_OK;

	s->p.id = f->pkg->p.id;
	s->p.name = f->pkg->p.name;
	for (size_t i = 0; i < f->zip.n && !r; i++) {
		const char *name = f->zip.e[i].name;
		char *path = !strncmp(name, "files/", 6) ?
				     lp_fmt("%s/%s", a->stage, name + 6) :
				     lp_fmt("%s/" LP_META "/%s", a->stage,
					    name);

		r = path ? stage_entry(s, f, i, path) : lp_nomem(s->lp);
		free(path);
	}
	if (s->dirfd >= 0)
		close(s->dirfd);
	s->dirfd = -1;
	return r;
}

/* Where a file of a package version is while the version directory itself
 * is still being prepared. */
static char *staged_source(const struct lp_journal *j,
			   const struct lp_action *a)
{
	for (size_t i = 0; i < j->nacts; i++) {
		const struct lp_action *t = &j->acts[i];

		if (t->act == LP_ACT_PLACE && t->tree && t->from == a->from &&
		    lp_path_in(a->source, t->path))
			return lp_fmt("%s%s", t->stage,
				      a->source + strlen(t->path));
	}
	return strdup(a->source);
}

static int stage_file(lp_ctx *lp, const struct lp_journal *j,
		      const struct lp_action *a)
{
	char *from = staged_source(j, a), sum[LP_SHA_HEX];
	struct stat st = { 0 };
	int r = LP_OK;

	if (!from)
		return lp_nomem(lp);
	if (a->keep_owner && lpf_lstat(lp, a->path, &st))
		r = lp_fail_sys(lp, "%s", a->path);
	st.st_mode = a->mode;
	st.st_mtim.tv_sec = (time_t)a->mtime;
	st.st_mtim.tv_nsec = 0;
	if (!r && copy_file(lp, from, a->stage, &st, sum))
		r = lp_fail_sys(lp, "%s", a->path);
	if (!r && strcmp(sum, a->sum))
		r = lp_fail(lp, LP_ECHECKSUM, "%s was changed", from);
	free(from);
	return r;
}

static int stage_all(lp_ctx *lp, const struct lp_plan *plan,
		     const struct lp_journal *j, lp_progress_fn fn, void *data)
{
	static const char *const dirs[] = { "staged", "backups" };
	struct staging s = { .lp = lp, .fn = fn, .data = data, .fd = -1,
			     .dirfd = -1 };
	char last[LP_PATH_MAX] = "", dir[LP_PATH_MAX];
	int r = LP_OK;

	for (size_t i = 0; i < 2 && !r; i++) {
		char *path = lp_txn_path(j->id, dirs[i]);

		if (!path)
			r = lp_nomem(lp);
		else if (lpf_mkdir(lp, path, 0700))
			r = lp_fail_sys(lp, "%s", path);
		free(path);
	}
	s.p.phase = LP_PHASE_UNPACK;
	for (size_t i = 0; i < plan->n; i++)
		if (plan->c[i].file)
			s.p.total += plan->c[i].file->unpacked;
	/* The trees first: the other files are copied out of them. */
	for (size_t i = 0; i < j->nacts && !r; i++)
		if (j->acts[i].act == LP_ACT_PLACE && j->acts[i].tree)
			r = stage_tree(&s, &j->acts[i]);
	for (size_t i = 0; i < j->nacts && !r; i++) {
		const struct lp_action *a = &j->acts[i];

		if (a->act != LP_ACT_PLACE || a->tree)
			continue;
		if (!a->text)
			r = stage_file(lp, j, a);
		else if (lpf_symlink(lp, a->text, a->stage))
			r = lp_fail_sys(lp, "%s", a->path);
	}
	/* Everything prepared has to be on the disk before PREPARED is. */
	for (size_t i = 0; i < j->nacts && !r; i++) {
		int p, fd;

		if (!j->acts[i].stage[0] ||
		    parent_of(j->acts[i].stage, dir) || !strcmp(dir, last))
			continue;
		strcpy(last, dir);
		p = lpf_dir(lp->rootfd, dir, NULL);
		fd = p < 0 ? -1 : openat(p, ".", O_RDONLY | O_DIRECTORY |
						 O_CLOEXEC);
		if (p >= 0)
			close(p);
		if (fd < 0 || lps_syncfs(fd))
			r = lp_fail_sys(lp, "%s", dir);
		if (fd >= 0)
			close(fd);
	}
	return r;
}

/* --- downloads --------------------------------------------------------------------------- */

static int same_deps(const struct lp_dependency *a, size_t an,
		     const struct lp_dependency *b, size_t bn)
{
	if (an != bn)
		return 0;
	for (size_t i = 0; i < an; i++)
		if (strcmp(a[i].name, b[i].name) ||
		    strcmp(a[i].constraint, b[i].constraint))
			return 0;
	return 1;
}

/* The plan was made from what the index says: the package has to say the
 * same. */
static int same_package(const struct lp_pkg *a, const struct lp_pkg *b)
{
	if (strcmp(a->p.id, b->p.id) || strcmp(a->p.version, b->p.version) ||
	    a->p.kind != b->p.kind ||
	    strcmp(a->p.architecture, b->p.architecture) ||
	    a->p.installed_size != b->p.installed_size ||
	    !same_deps(a->p.deps, a->p.ndeps, b->p.deps, b->p.ndeps) ||
	    !same_deps(a->p.provides, a->p.nprovides, b->p.provides,
		       b->p.nprovides) ||
	    a->conflicts.n != b->conflicts.n)
		return 0;
	for (size_t i = 0; i < a->conflicts.n; i++)
		if (strcmp(a->conflicts.v[i], b->conflicts.v[i]))
			return 0;
	return 1;
}

static int fetch_all(lp_ctx *lp, struct lp_plan *plan, lp_progress_fn fn,
		     void *data)
{
	uint64_t total = lp_plan_download_size(plan), done = 0;
	int r = LP_OK;

	for (size_t i = 0; i < plan->n && !r; i++) {
		struct lp_change *c = &plan->c[i];
		struct lp_progress p = { .phase = LP_PHASE_CHECK };
		int fd;

		if (c->file || (c->kind != LP_OP_INSTALL &&
				c->kind != LP_OP_UPDATE))
			continue;
		r = lp_download(lp, c->pkg, done, total, fn, data, &fd);
		if (r)
			break;
		done += c->pkg->file_size;
		p.id = c->pkg->p.id;
		p.name = c->pkg->p.name;
		p.total = 1;
		if (fn && fn(data, &p)) {
			close(fd);
			return lp_fail(lp, LP_ECANCELLED, "cancelled");
		}
		r = lp_pkgfile_open(lp, fd, c->pkg->p.name, &c->file);
		if (!r && !same_package(c->pkg, c->file->pkg))
			r = lp_fail(lp, LP_EFORMAT, "%s: the package is not "
				    "what the package list says",
				    c->pkg->p.name);
		if (r) {
			lp_pkgfile_free(c->file);
			c->file = NULL;
			break;
		}
		/* The plan's texts point into the list's description. */
		c->shown = c->pkg;
		c->pkg = lp_pkg_ref(c->file->pkg);
	}
	return r;
}

/* --- all together --------------------------------------------------------------------------- */

static int check_fresh(lp_ctx *lp, const struct lp_plan *plan)
{
	struct lp_pkgs now;
	char *print;
	int r = lp_db_load(lp, &now);

	if (r)
		return r;
	print = lp_db_fingerprint(&now);
	lp_pkgs_free(&now);
	if (!print)
		return lp_nomem(lp);
	if (strcmp(print, plan->fingerprint))
		r = lp_fail(lp, LP_ESTALE, "%s", lp_strerror(LP_ESTALE));
	free(print);
	return r;
}

/* What somebody edited or added since it was looked at, and while there is
 * nothing to undo yet. */
static int check_edited(lp_ctx *lp, const struct lp_journal *j)
{
	int r = LP_OK;

	for (size_t i = 0; i < j->nacts && !r; i++) {
		const struct lp_action *a = &j->acts[i];

		/* A tree that is gone is nobody's loss. */
		if (a->expect[0] || (a->old && lpf_exists(lp, a->path) == 1))
			r = unchanged(lp, a, a->path);
	}
	return r;
}

/* The last moment to say no. */
static int check_cancelled(lp_ctx *lp, const struct lp_journal *j,
			   lp_progress_fn fn, void *data)
{
	const struct lp_progress p = { .phase = LP_PHASE_COMMIT, .id = "",
				       .name = "", .total = j->nacts };

	return fn && fn(data, &p) ? lp_fail(lp, LP_ECANCELLED, "cancelled") :
				    LP_OK;
}

/* Everything up to PREPARED: nothing of the system is touched. */
static int prepare(lp_ctx *lp, struct lp_plan *plan, struct lp_journal *j,
		   lp_progress_fn fn, void *data)
{
	int r = lp_state_write(lp, j->id, LP_ST_CREATED);

	if (!r)
		r = lp_journal_write(lp, j);
	if (!r)
		r = lp_state_write(lp, j->id, LP_ST_RESOLVED);
	if (!r)
		r = lp_state_write(lp, j->id, LP_ST_STAGING);
	if (!r)
		r = stage_all(lp, plan, j, fn, data);
	if (!r)
		r = lp_state_reserve(lp, j->id);
	return r ? r : lp_state_write(lp, j->id, LP_ST_PREPARED);
}

/* From PREPARED on; r: what became of that. */
static int complete(lp_ctx *lp, struct lp_plan *plan,
		    const struct lp_journal *j, lp_progress_fn fn, void *data,
		    int r)
{
	char err[sizeof(lp->err)];
	int open, begun = 0;

	if (!r)
		r = check_edited(lp, j);
	/* Some time has passed since. */
	if (!r)
		r = lp_check_running(lp, plan);
	if (!r)
		r = check_cancelled(lp, j, fn, data);
	if (!r) {
		begun = 1;
		r = lp_state_write(lp, j->id, LP_ST_COMMITTING);
	}
	if (r) {
		memcpy(err, lp->err, sizeof(err));
		/* COMMITTING may have been written although that failed:
		 * undone in order then, although nothing was done. */
		if (begun ? roll_back(lp, j) : cleanup(lp, j->id, j))
			lp_warn(lp, "%s", lp->err);
		memcpy(lp->err, err, sizeof(err));
		return r;
	}
	r = carry_out(lp, j, fn, data, &open);
	if (r)
		return r;
	/* It has happened: from here on trouble is only reported, and
	 * lp_recover() tidies up. */
	if (after_commit(lp, j, fn, data))
		lp_warn(lp, "tidying up is not finished: %s", lp->err);
	purge_leftovers(lp);
	publish(lp);
	return LP_OK;
}

static int transaction(lp_ctx *lp, struct lp_plan *plan, struct lp_journal *j,
		       lp_progress_fn fn, void *data)
{
	sigset_t mask;
	char *dir;
	int r;

	r = lp_db_last_txn(lp, &j->id);
	if (r)
		return r;
	j->id++;
	r = lp_build(lp, plan, j);
	if (r)
		return r;
	dir = lp_txn_path(j->id, "");
	if (!dir)
		return lp_nomem(lp);
	if (lpf_mkdir(lp, dir, 0700))
		r = lp_fail_sys(lp, "%s", dir);
	free(dir);
	if (!r)
		r = prepare(lp, plan, j, fn, data);
	/* A signal that came before this is seen by fn, and undoes what was
	 * prepared; one that comes later waits for the end. */
	hold_signals(&mask);
	r = complete(lp, plan, j, fn, data, r);
	release_signals(&mask);
	return r;
}

int lp_execute(lp_ctx *lp, lp_plan *plan, lp_progress_fn fn, void *data)
{
	struct lp_journal j = { 0 };
	int lock, r, n = 0;
	sigset_t mask;

	if (plan->done)
		return lp_fail(lp, LP_EINVAL, "this was done already");
	if (lp->read_only || (lp->live && geteuid() != 0))
		return lp_fail(lp, LP_EPERM, "%s", lp_strerror(LP_EPERM));
	lock = lp_lock_file(lp, "lock");
	if (lock < 0)
		return lock;
	hold_signals(&mask);
	r = recover_locked(lp, &n);
	release_signals(&mask);
	if (!r)
		r = check_fresh(lp, plan);
	if (!r)
		r = lp_check_running(lp, plan);
	if (!r)
		r = lp_check_space(lp, plan);
	if (!r)
		r = fetch_all(lp, plan, fn, data);
	if (!r)
		r = lp_check_space(lp, plan);
	if (!r)
		r = transaction(lp, plan, &j, fn, data);
	if (!r)
		plan->done = 1;
	lp_journal_free(&j);
	close(lock);
	return r;
}

/*
 * db.c - the record of installed packages and files
 *
 * The one place that decides whether a transaction happened: its row and
 * everything it changed are written in one SQLite transaction.
 *
 * Only root can open the database.  Everybody else reads the copy that is
 * published after every change.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "lp_internal.h"

/* What makes a database of version i into one of version i + 1. */
#define DB_VERSION 2
static const char *const g_schema[DB_VERSION] = {
"CREATE TABLE packages("
" package_id TEXT PRIMARY KEY NOT NULL, name TEXT NOT NULL,"
" version TEXT NOT NULL, architecture TEXT NOT NULL, type TEXT NOT NULL,"
" publisher TEXT NOT NULL, summary TEXT NOT NULL, description TEXT NOT NULL,"
" category TEXT NOT NULL, homepage TEXT NOT NULL, license TEXT NOT NULL,"
" installed_size INTEGER NOT NULL,"
" install_reason TEXT NOT NULL"
"  CHECK (install_reason IN ('explicit','automatic')),"
" install_date INTEGER NOT NULL, status TEXT NOT NULL);"
"CREATE TABLE dependencies("
" package_id TEXT NOT NULL REFERENCES packages(package_id),"
" dependency_id TEXT NOT NULL, min_version TEXT NOT NULL,"
" max_version TEXT NOT NULL, dependency_type TEXT NOT NULL,"
" PRIMARY KEY (package_id, dependency_id));"
"CREATE TABLE provides("
" package_id TEXT NOT NULL REFERENCES packages(package_id),"
" name TEXT NOT NULL, version TEXT NOT NULL,"
" PRIMARY KEY (package_id, name));"
"CREATE TABLE files("
" file_path TEXT PRIMARY KEY NOT NULL,"
" owner_package TEXT NOT NULL REFERENCES packages(package_id),"
" checksum TEXT NOT NULL, file_type TEXT NOT NULL,"
" permissions INTEGER NOT NULL);"
"CREATE INDEX files_owner ON files(owner_package);"
"CREATE TABLE applications("
" package_id TEXT PRIMARY KEY NOT NULL REFERENCES packages(package_id),"
" executable TEXT NOT NULL, desktop_file TEXT NOT NULL,"
" icon TEXT NOT NULL);"
"CREATE TABLE previous("
" package_id TEXT PRIMARY KEY NOT NULL REFERENCES packages(package_id),"
" version TEXT NOT NULL);"
"CREATE TABLE leftovers(path TEXT PRIMARY KEY NOT NULL);"
"CREATE TABLE transactions("
" transaction_id INTEGER PRIMARY KEY, operation TEXT NOT NULL,"
" affected_packages TEXT NOT NULL, state TEXT NOT NULL,"
" created_at INTEGER NOT NULL);"
"PRAGMA user_version = 1;",
"CREATE TABLE leftover_files("
" leftover TEXT NOT NULL REFERENCES leftovers(path) ON DELETE CASCADE,"
" file_path TEXT NOT NULL, file_type TEXT NOT NULL,"
" PRIMARY KEY (leftover, file_path));"
"PRAGMA user_version = 2;",
};

static int db_fail(lp_ctx *lp)
{
	int status = LP_EDATABASE;

	switch (sqlite3_errcode(lp->db) & 0xff) {
	case SQLITE_NOMEM:
		return lp_nomem(lp);
	case SQLITE_FULL:
		status = LP_ESPACE;
		break;
	case SQLITE_BUSY:
	case SQLITE_LOCKED:
		status = LP_ELOCKED;
		break;
	case SQLITE_READONLY:
	case SQLITE_PERM:
	case SQLITE_AUTH:
		status = LP_EPERM;
		break;
	case SQLITE_IOERR:
		status = LP_EIO;
		break;
	}
	return lp_fail(lp, status, "the package database: %s",
		       sqlite3_errmsg(lp->db));
}

/* A statement with its arguments: s a text, i a number, one letter each. */
static int vprepare(lp_ctx *lp, sqlite3_stmt **st, const char *sql,
		    const char *types, va_list ap)
{
	if (sqlite3_prepare_v2(lp->db, sql, -1, st, NULL) != SQLITE_OK)
		return db_fail(lp);
	for (int i = 0; types[i]; i++) {
		int r;

		if (types[i] == 's')
			r = sqlite3_bind_text(*st, i + 1,
					      va_arg(ap, const char *), -1,
					      SQLITE_TRANSIENT);
		else
			r = sqlite3_bind_int64(*st, i + 1,
					       va_arg(ap, int64_t));
		if (r != SQLITE_OK) {
			r = db_fail(lp);
			sqlite3_finalize(*st);
			*st = NULL;
			return r;
		}
	}
	return LP_OK;
}

static int query(lp_ctx *lp, sqlite3_stmt **st, const char *sql,
		 const char *types, ...)
{
	va_list ap;
	int r;

	va_start(ap, types);
	r = vprepare(lp, st, sql, types, ap);
	va_end(ap);
	return r;
}

static int run(lp_ctx *lp, const char *sql, const char *types, ...)
{
	sqlite3_stmt *st;
	va_list ap;
	int r;

	va_start(ap, types);
	r = vprepare(lp, &st, sql, types, ap);
	va_end(ap);
	if (r)
		return r;
	while ((r = sqlite3_step(st)) == SQLITE_ROW)
		;
	r = r == SQLITE_DONE ? LP_OK : db_fail(lp);
	sqlite3_finalize(st);
	return r;
}

static const char *col(sqlite3_stmt *st, int i)
{
	const char *s = (const char *)sqlite3_column_text(st, i);

	return s ? s : "";
}

static int set_col(char **member, sqlite3_stmt *st, int i)
{
	char *s = strdup(col(st, i));

	if (!s)
		return -1;
	free(*member);
	*member = s;
	return 0;
}

static int user_version(lp_ctx *lp, int *version)
{
	sqlite3_stmt *st;
	int r = query(lp, &st, "PRAGMA user_version", "");

	if (r)
		return r;
	if (sqlite3_step(st) == SQLITE_ROW)
		*version = sqlite3_column_int(st, 0);
	else
		r = db_fail(lp);
	sqlite3_finalize(st);
	return r;
}

/* Make the tables, or those an older database has not got. */
static int make_tables(lp_ctx *lp, int *version)
{
	int r = run(lp, "PRAGMA journal_mode = DELETE", "");

	if (!r)
		r = run(lp, "BEGIN IMMEDIATE", "");
	/* Somebody else may have been faster. */
	if (!r)
		r = user_version(lp, version);
	for (; !r && *version < DB_VERSION; ++*version)
		if (sqlite3_exec(lp->db, g_schema[*version], NULL, NULL,
				 NULL) != SQLITE_OK)
			r = db_fail(lp);
	if (!r)
		r = run(lp, "COMMIT", "");
	if (r)
		sqlite3_exec(lp->db, "ROLLBACK", NULL, NULL, NULL);
	return r;
}

static int open_file(lp_ctx *lp, const char *name, int flags)
{
	int r, version = 0;

#ifdef LP_TEST_HOOKS
	lp_test_hook_sqlite();
#endif
	r = sqlite3_open_v2(name, &lp->db, flags | SQLITE_OPEN_NOFOLLOW, NULL);
	if (r != SQLITE_OK) {
		r = lp->db ? db_fail(lp) : lp_nomem(lp);
		lp_db_close(lp);
		return r;
	}
	sqlite3_busy_timeout(lp->db, 5000);
	r = run(lp, "PRAGMA foreign_keys = ON", "");
	if (!r)
		r = run(lp, "PRAGMA synchronous = FULL", "");
	if (!r)
		r = user_version(lp, &version);
	if (!r && version < DB_VERSION && !lp->read_only)
		r = make_tables(lp, &version);
	if (!r && version > DB_VERSION)
		r = lp_fail(lp, LP_EDATABASE, "the package database was made "
			    "by a newer version of LikeOS");
	if (r || !version)
		lp_db_close(lp);
	return r;
}

static void uri_path(struct lp_buf *b, const char *path)
{
	for (; *path; path++) {
		if (strchr("%?#", *path))
			lp_buf_fmt(b, "%%%02X", (unsigned char)*path);
		else
			lp_buf_add(b, path, 1);
	}
}

/*
 * The copy never changes once it has its name, so it is read without any
 * lock ("immutable"), and a reader can hold up nobody.
 */
static int open_copy(lp_ctx *lp)
{
	struct lp_buf name = { 0 };
	struct lp_at at;
	int r, there;

	there = lpf_exists(lp, LP_DB_COPY);
	if (there < 0)
		return lp_fail_sys(lp, "%s%s", lp->root, LP_DB_COPY);
	if (!there) {
		if (!lpf_exists(lp, LP_DB_FILE))
			return LP_OK;	/* nothing installed yet */
		return lp_fail(lp, LP_EPERM, "the list of installed packages "
			       "cannot be read yet; \"likepkg recover\", run "
			       "by root, puts it in order");
	}
	if (lpf_at(lp, LP_DB_COPY, &at))
		return lp_fail_sys(lp, "%s%s", lp->root, LP_DB_COPY);
	lpf_at_close(&at);
	lp_buf_str(&name, "file:");
	uri_path(&name, lp->root);
	uri_path(&name, at.canon);
	lp_buf_fmt(&name, "/%s?immutable=1", at.name);
	r = name.failed ? lp_nomem(lp) :
		open_file(lp, name.p, SQLITE_OPEN_READONLY | SQLITE_OPEN_URI);
	lp_buf_free(&name);
	return r;
}

/* The mode the file has to have before SQLite, which gives its journal the
 * same, writes a word. */
static int make_file(lp_ctx *lp, int dir)
{
	int fd = openat(dir, "packages.db", O_RDWR | O_CREAT | O_NOFOLLOW |
					    O_CLOEXEC, 0600);
	struct stat st;
	int r = 0;

	if (fd < 0)
		return lp_fail_sys(lp, "%s%s", lp->root, LP_DB_FILE);
	if (fstat(fd, &st) ||
	    ((st.st_mode & 07777) != 0600 && lps_chmod(fd, 0600)))
		r = lp_fail_sys(lp, "%s%s", lp->root, LP_DB_FILE);
	close(fd);
	return r;
}

int lp_db_open(lp_ctx *lp)
{
	char canon[LP_PATH_MAX], *path;
	int fd, r = LP_OK;

	if (lp->read_only && geteuid() != 0)
		return open_copy(lp);
	fd = lpf_dir(lp->rootfd, LP_DB_DIR, canon);
	if (fd < 0) {
		if (lp->read_only && errno == ENOENT)
			return LP_OK;	/* nothing installed yet */
		return lp_fail_sys(lp, "%s%s", lp->root, LP_DB_DIR);
	}
	if (!lp->read_only) {
		r = make_file(lp, fd);
	} else if (faccessat(fd, "packages.db", F_OK, 0)) {
		close(fd);
		return LP_OK;
	}
	close(fd);
	if (r)
		return r;
	path = lp_fmt("%s%s/packages.db", lp->root, canon);
	if (!path)
		return lp_nomem(lp);
	r = open_file(lp, path, lp->read_only ? SQLITE_OPEN_READONLY :
						SQLITE_OPEN_READWRITE);
	free(path);
	return r;
}

void lp_db_close(lp_ctx *lp)
{
	sqlite3_close(lp->db);
	lp->db = NULL;
}

/* --- reading ------------------------------------------------------------------ */

static int load_packages(lp_ctx *lp, struct lp_pkgs *out)
{
	sqlite3_stmt *st;
	int r, s;

	r = query(lp, &st,
		  "SELECT p.package_id, p.name, p.version, p.architecture,"
		  " p.type, p.publisher, p.summary, p.description, p.category,"
		  " p.homepage, p.license, p.installed_size,"
		  " p.install_reason, p.install_date,"
		  " COALESCE(a.executable, ''), COALESCE(a.desktop_file, ''),"
		  " COALESCE(a.icon, ''), COALESCE(v.version, '')"
		  " FROM packages p LEFT JOIN applications a USING (package_id)"
		  " LEFT JOIN previous v USING (package_id)"
		  " ORDER BY p.package_id", "");
	if (r)
		return r;
	while ((s = sqlite3_step(st)) == SQLITE_ROW) {
		struct lp_pkg *k = lp_pkg_new();
		struct lp_package *p;

		if (!k || lp_pkgs_add(out, k)) {
			lp_pkg_free(k);
			sqlite3_finalize(st);
			return lp_nomem(lp);
		}
		p = &k->p;
		if (set_col(&p->id, st, 0) || set_col(&p->name, st, 1) ||
		    set_col(&p->version, st, 2) ||
		    set_col(&p->installed_version, st, 2) ||
		    set_col(&p->architecture, st, 3) ||
		    set_col(&p->publisher, st, 5) ||
		    set_col(&p->summary, st, 6) ||
		    set_col(&p->description, st, 7) ||
		    set_col(&p->category, st, 8) ||
		    set_col(&p->homepage, st, 9) ||
		    set_col(&p->license, st, 10) ||
		    set_col(&p->entrypoint, st, 14) ||
		    set_col(&p->desktop_entry, st, 15) ||
		    set_col(&p->icon, st, 16) ||
		    set_col(&p->previous_version, st, 17)) {
			sqlite3_finalize(st);
			return lp_nomem(lp);
		}
		p->kind = strcmp(col(st, 4), "library") ? LP_APPLICATION :
							  LP_LIBRARY;
		p->installed_size = (uint64_t)sqlite3_column_int64(st, 11);
		p->is_explicit = !strcmp(col(st, 12), "explicit");
		p->install_date = sqlite3_column_int64(st, 13);
		p->installed = 1;
	}
	r = s == SQLITE_DONE ? LP_OK : db_fail(lp);
	sqlite3_finalize(st);
	return r;
}

static int load_deps(lp_ctx *lp, struct lp_pkgs *out)
{
	sqlite3_stmt *st;
	int r, s, bad = 0;

	r = query(lp, &st, "SELECT package_id, dependency_id, min_version,"
		  " max_version, dependency_type FROM dependencies"
		  " ORDER BY package_id, dependency_id", "");
	if (r)
		return r;
	while (!bad && (s = sqlite3_step(st)) == SQLITE_ROW) {
		struct lp_pkg *k = lp_pkgs_find(out, col(st, 0));
		char *c;

		if (!k)
			continue;
		if (!strcmp(col(st, 4), "conflict")) {
			bad = lp_strings_add(&k->conflicts, col(st, 1));
			continue;
		}
		c = lp_constraint_join(col(st, 2), col(st, 3));
		bad = !c || lp_dep_add(&k->p.deps, &k->p.ndeps, col(st, 1), c);
		free(c);
	}
	r = bad ? lp_nomem(lp) : s == SQLITE_DONE ? LP_OK : db_fail(lp);
	sqlite3_finalize(st);
	if (r)
		return r;
	r = query(lp, &st, "SELECT package_id, name, version FROM provides"
		  " ORDER BY package_id, name", "");
	if (r)
		return r;
	while (!bad && (s = sqlite3_step(st)) == SQLITE_ROW) {
		struct lp_pkg *k = lp_pkgs_find(out, col(st, 0));

		if (k)
			bad = lp_dep_add(&k->p.provides, &k->p.nprovides,
					 col(st, 1), col(st, 2));
	}
	r = bad ? lp_nomem(lp) : s == SQLITE_DONE ? LP_OK : db_fail(lp);
	sqlite3_finalize(st);
	return r;
}

int lp_db_load(lp_ctx *lp, struct lp_pkgs *out)
{
	int r;

	memset(out, 0, sizeof(*out));
	if (!lp->db)
		return LP_OK;
	/* One read transaction: a list from one moment. */
	r = run(lp, "BEGIN", "");
	if (r)
		return r;
	r = load_packages(lp, out);
	if (!r)
		r = load_deps(lp, out);
	sqlite3_exec(lp->db, "COMMIT", NULL, NULL, NULL);
	if (r)
		lp_pkgs_free(out);
	return r;
}

void lp_rows_free(struct lp_rows *r)
{
	for (size_t i = 0; i < r->n; i++) {
		free(r->v[i].path);
		free(r->v[i].owner);
		free(r->v[i].sum);
		free(r->v[i].type);
	}
	free(r->v);
	memset(r, 0, sizeof(*r));
}

int lp_rows_add(struct lp_rows *r, const char *path, const char *owner,
		const char *sum, const char *type, unsigned perm)
{
	struct lp_row *w;

	if (LP_GROW(r->v, r->cap, r->n))
		return -1;
	w = &r->v[r->n++];
	w->path = strdup(path);
	w->owner = strdup(owner);
	w->sum = strdup(sum);
	w->type = strdup(type);
	w->perm = perm;
	return w->path && w->owner && w->sum && w->type ? 0 : -1;
}

struct lp_row *lp_rows_find(const struct lp_rows *r, const char *path)
{
	size_t lo = 0, hi = r->n;

	while (lo < hi) {
		size_t mid = lo + (hi - lo) / 2;
		int d = strcmp(path, r->v[mid].path);

		if (!d)
			return &r->v[mid];
		if (d < 0)
			hi = mid;
		else
			lo = mid + 1;
	}
	return NULL;
}

static int read_rows(lp_ctx *lp, sqlite3_stmt *st, struct lp_rows *out)
{
	int r = LP_OK, s;

	while ((s = sqlite3_step(st)) == SQLITE_ROW)
		if (lp_rows_add(out, col(st, 0), col(st, 1), col(st, 2),
				col(st, 3),
				(unsigned)sqlite3_column_int(st, 4))) {
			r = lp_nomem(lp);
			break;
		}
	if (!r && s != SQLITE_DONE)
		r = db_fail(lp);
	sqlite3_finalize(st);
	if (r)
		lp_rows_free(out);
	return r;
}

int lp_db_rows(lp_ctx *lp, const char *owner, const char *below,
	       struct lp_rows *out)
{
	sqlite3_stmt *st;
	int r;

	memset(out, 0, sizeof(*out));
	if (!lp->db)
		return LP_OK;
	/* '0' is the byte after '/': [below/, below0) is everything in it. */
	r = query(lp, &st, "SELECT file_path, owner_package, checksum,"
		  " file_type, permissions FROM files"
		  " WHERE (?1 = '' OR owner_package = ?1) AND (?2 = '' OR"
		  " file_path = ?2 OR"
		  " (file_path > ?2 || '/' AND file_path < ?2 || '0'))"
		  " ORDER BY file_path", "ss", owner ? owner : "",
		  below ? below : "");
	return r ? r : read_rows(lp, st, out);
}

int lp_db_tree(lp_ctx *lp, const char *dir, struct lp_rows *out)
{
	sqlite3_stmt *st;
	int r;

	memset(out, 0, sizeof(*out));
	if (!lp->db)
		return LP_OK;
	r = query(lp, &st, "SELECT file_path AS p, owner_package, checksum,"
		  " file_type, permissions FROM files WHERE p = ?1 OR"
		  " (p > ?1 || '/' AND p < ?1 || '0')"
		  " UNION ALL SELECT file_path, '', '', file_type, 0"
		  " FROM leftover_files WHERE leftover = ?1 ORDER BY 1", "s",
		  dir);
	return r ? r : read_rows(lp, st, out);
}

/* The one text a query answers with; NULL when it has no answer. */
static int one_text(lp_ctx *lp, sqlite3_stmt *st, char **out)
{
	int s = sqlite3_step(st), r = LP_OK;

	*out = NULL;
	if (s == SQLITE_ROW) {
		*out = strdup(col(st, 0));
		if (!*out)
			r = lp_nomem(lp);
	} else if (s != SQLITE_DONE) {
		r = db_fail(lp);
	}
	sqlite3_finalize(st);
	return r;
}

int lp_db_owner(lp_ctx *lp, const char *path, char **owner)
{
	sqlite3_stmt *st;
	int r;

	*owner = NULL;
	if (!lp->db)
		return LP_OK;
	r = query(lp, &st, "SELECT owner_package FROM files WHERE"
		  " file_path = ?", "s", path);
	return r ? r : one_text(lp, st, owner);
}

int lp_db_leftovers(lp_ctx *lp, struct lp_strings *out)
{
	sqlite3_stmt *st;
	int r, s;

	memset(out, 0, sizeof(*out));
	if (!lp->db)
		return LP_OK;
	r = query(lp, &st, "SELECT path FROM leftovers ORDER BY path DESC",
		  "");
	if (r)
		return r;
	while ((s = sqlite3_step(st)) == SQLITE_ROW)
		if (lp_strings_add(out, col(st, 0))) {
			r = lp_nomem(lp);
			break;
		}
	if (!r && s != SQLITE_DONE)
		r = db_fail(lp);
	sqlite3_finalize(st);
	if (r)
		lp_strings_free(out);
	return r;
}

int lp_db_leftover_del(lp_ctx *lp, const char *path)
{
	return run(lp, "DELETE FROM leftovers WHERE path = ?", "s", path);
}

int lp_db_last_txn(lp_ctx *lp, uint64_t *id)
{
	sqlite3_stmt *st;
	int r = query(lp, &st, "SELECT COALESCE(MAX(transaction_id), 0)"
		      " FROM transactions", "");

	*id = 0;
	if (r)
		return r;
	if (sqlite3_step(st) == SQLITE_ROW)
		*id = (uint64_t)sqlite3_column_int64(st, 0);
	else
		r = db_fail(lp);
	sqlite3_finalize(st);
	return r;
}

int lp_db_has_txn(lp_ctx *lp, uint64_t id, int *yes)
{
	sqlite3_stmt *st;
	int r = query(lp, &st, "SELECT 1 FROM transactions WHERE"
		      " transaction_id = ?", "i", (int64_t)id);
	int s;

	*yes = 0;
	if (r)
		return r;
	s = sqlite3_step(st);
	*yes = s == SQLITE_ROW;
	if (s != SQLITE_ROW && s != SQLITE_DONE)
		r = db_fail(lp);
	sqlite3_finalize(st);
	return r;
}

char *lp_db_fingerprint(const struct lp_pkgs *in)
{
	struct lp_buf b = { 0 };

	lp_buf_add(&b, "", 0);
	for (size_t i = 0; i < in->n; i++)
		lp_buf_fmt(&b, "%s %s %d %s\n", in->v[i]->p.id,
			   in->v[i]->p.version, in->v[i]->p.is_explicit,
			   in->v[i]->p.previous_version);
	if (b.failed)
		lp_buf_free(&b);
	return b.p;
}

/* --- changing ------------------------------------------------------------------ */

static int forget(lp_ctx *lp, const char *id)
{
	static const char *const sql[] = {
		"DELETE FROM dependencies WHERE package_id = ?",
		"DELETE FROM provides WHERE package_id = ?",
		"DELETE FROM applications WHERE package_id = ?",
		"DELETE FROM previous WHERE package_id = ?",
	};
	int r = LP_OK;

	for (size_t i = 0; i < LP_COUNT(sql) && !r; i++)
		r = run(lp, sql[i], "s", id);
	return r;
}

/* Record a package as its own manifest, now in place, describes it. */
static int record(lp_ctx *lp, const struct lp_jop *op, int64_t when)
{
	char *path = lp_fmt("%s/" LP_META "/manifest.json", op->dir), *text;
	struct lp_pkg *k = NULL;
	const struct lp_package *p;
	size_t n;
	int r;

	if (!path)
		return lp_nomem(lp);
	r = lpf_read(lp, path, 1u << 20, &text, &n);
	if (r) {
		if (r == LP_ENOTFOUND)
			r = lp_fail(lp, LP_EIO, "%s is missing", path);
		free(path);
		return r;
	}
	r = lp_manifest_read(lp, text, n, path, &k);
	free(text);
	free(path);
	if (r)
		return r;
	p = &k->p;
	if (strcmp(p->id, op->id) || strcmp(p->version, op->version)) {
		lp_pkg_free(k);
		return lp_fail(lp, LP_EFORMAT, "%s holds another package",
			       op->dir);
	}
	r = forget(lp, p->id);
	if (!r)
		r = run(lp, "INSERT INTO packages VALUES"
			" (?,?,?,?,?,?,?,?,?,?,?,?,?,?,'installed')"
			" ON CONFLICT (package_id) DO UPDATE SET"
			" name = excluded.name, version = excluded.version,"
			" architecture = excluded.architecture,"
			" type = excluded.type,"
			" publisher = excluded.publisher,"
			" summary = excluded.summary,"
			" description = excluded.description,"
			" category = excluded.category,"
			" homepage = excluded.homepage,"
			" license = excluded.license,"
			" installed_size = excluded.installed_size,"
			" install_reason = excluded.install_reason,"
			" install_date = excluded.install_date",
			"sssssssssssisi", p->id, p->name, p->version,
			p->architecture,
			p->kind == LP_LIBRARY ? "library" : "application",
			p->publisher, p->summary, p->description, p->category,
			p->homepage, p->license, (int64_t)p->installed_size,
			op->is_explicit ? "explicit" : "automatic", when);
	for (size_t i = 0; i < p->ndeps && !r; i++) {
		char *min, *max;

		if (lp_constraint_split(p->deps[i].constraint, &min, &max)) {
			r = lp_nomem(lp);
			break;
		}
		r = run(lp, "INSERT INTO dependencies VALUES"
			" (?,?,?,?,'required')", "ssss", p->id,
			p->deps[i].name, min, max);
		free(min);
		free(max);
	}
	for (size_t i = 0; i < k->conflicts.n && !r; i++)
		r = run(lp, "INSERT INTO dependencies VALUES"
			" (?,?,'','','conflict')", "ss", p->id,
			k->conflicts.v[i]);
	for (size_t i = 0; i < p->nprovides && !r; i++)
		r = run(lp, "INSERT INTO provides VALUES (?,?,?)", "sss",
			p->id, p->provides[i].name, p->provides[i].constraint);
	if (!r && p->kind == LP_APPLICATION)
		r = run(lp, "INSERT INTO applications VALUES (?,?,?,?)",
			"ssss", p->id, p->entrypoint, p->desktop_entry,
			p->icon);
	if (!r && op->previous[0])
		r = run(lp, "INSERT INTO previous VALUES (?,?)", "ss", p->id,
			op->previous);
	lp_pkg_free(k);
	return r;
}

static int add_file(lp_ctx *lp, const char *path, const char *owner,
		    const char *sum, const char *type, unsigned perm)
{
	return run(lp, "INSERT INTO files VALUES (?,?,?,?,?)", "ssssi", path,
		   owner, sum, type, (int64_t)perm);
}

/* The directories of a tree, from the paths of the files in it. */
static int add_parents(lp_ctx *lp, const char *dir, char *path,
		       const char *owner)
{
	int r = LP_OK;

	for (char *s = path + strlen(dir); s && !r; s = strchr(s + 1, '/')) {
		*s = '\0';
		r = run(lp, "INSERT OR IGNORE INTO files VALUES"
			" (?,?,'','directory',?)", "ssi", path, owner,
			(int64_t)0755);
		*s = '/';
	}
	return r;
}

/* The rows of a version directory, from the signed list it came with. */
static int add_tree(lp_ctx *lp, const char *dir, const char *owner)
{
	static const char *const unlisted[] = { "checksums", "signature" };
	char *list = lp_fmt("%s/" LP_META "/checksums", dir), *text, *p;
	char hex[LP_SHA_HEX];
	struct lp_sum s;
	size_t n;
	int r, more;

	if (!list)
		return lp_nomem(lp);
	r = lpf_read(lp, list, 64u << 20, &text, &n);
	if (r) {
		if (r == LP_ENOTFOUND)
			r = lp_fail(lp, LP_EIO, "%s is missing", list);
		free(list);
		return r;
	}
	free(list);
	p = text;
	while (!r && (more = lp_sum_next(&p, text + n, &s)) != 0) {
		int file = more > 0 && !strncmp(s.path, "files/", 6);
		char *path;

		if (more < 0) {
			r = lp_fail(lp, LP_EFORMAT, "%s: malformed list of "
				    "files", dir);
			break;
		}
		path = file ? lp_fmt("%s/%s", dir, s.path + 6) :
			      lp_fmt("%s/" LP_META "/%s", dir, s.path);
		if (!path) {
			r = lp_nomem(lp);
			break;
		}
		r = add_parents(lp, dir, path, owner);
		if (!r)
			r = add_file(lp, path, owner, s.sha,
				     S_ISLNK(s.mode) ? "symlink" : "file",
				     s.mode & 07777);
		free(path);
	}
	free(text);
	for (size_t i = 0; i < LP_COUNT(unlisted) && !r; i++) {
		char *path = lp_fmt("%s/" LP_META "/%s", dir, unlisted[i]);

		if (!path)
			return lp_nomem(lp);
		if (lpf_sha(lp, path, hex))
			r = lp_fail_sys(lp, "%s", path);
		else
			r = add_file(lp, path, owner, hex, "file", 0644);
		free(path);
	}
	return r;
}

/* What stays for a program still running is no package's any more; what the
 * package had put there is written down before that is forgotten. */
static int add_leftover(lp_ctx *lp, const char *path)
{
	int r = run(lp, "INSERT OR IGNORE INTO leftovers VALUES (?)", "s",
		    path);

	if (r || !lp_is_version_dir(path))
		return r;
	return run(lp, "INSERT OR IGNORE INTO leftover_files"
		   " SELECT ?1, file_path, file_type FROM files WHERE"
		   " file_path = ?1 OR"
		   " (file_path > ?1 || '/' AND file_path < ?1 || '0')", "s",
		   path);
}

static int apply_row(lp_ctx *lp, const struct lp_jrow *w)
{
	switch (w->kind) {
	case LP_ROW_UNLEFT:
		return lp_db_leftover_del(lp, w->r.path);
	case LP_ROW_LEFTOVER:
		return add_leftover(lp, w->r.path);
	case LP_ROW_DEL:
		return run(lp, "DELETE FROM files WHERE file_path = ?", "s",
			   w->r.path);
	case LP_ROW_UNTREE:
		return run(lp, "DELETE FROM files WHERE file_path = ?1 OR"
			   " (file_path > ?1 || '/' AND file_path < ?1 || '0')",
			   "s", w->r.path);
	case LP_ROW_ADD:
		return add_file(lp, w->r.path, w->r.owner, w->r.sum,
				w->r.type, w->r.perm);
	case LP_ROW_TREE:
		return add_tree(lp, w->r.path, w->r.owner);
	}
	return LP_OK;
}

static int apply(lp_ctx *lp, const struct lp_journal *j)
{
	/* Everything that goes before everything that comes: a path may do
	 * both.  The files of a leftover are written down before that. */
	static const int passes[] = {
		[LP_ROW_UNLEFT] = 0, [LP_ROW_LEFTOVER] = 1, [LP_ROW_DEL] = 2,
		[LP_ROW_UNTREE] = 2, [LP_ROW_ADD] = 3, [LP_ROW_TREE] = 3,
	};
	struct lp_buf ids = { 0 };
	int r = LP_OK;

	for (size_t i = 0; i < j->nops && !r; i++) {
		const struct lp_jop *op = &j->ops[i];

		lp_buf_fmt(&ids, "%s%s", i ? " " : "", op->id);
		if (op->kind == LP_OP_MARK)
			r = run(lp, "UPDATE packages SET install_reason ="
				" 'explicit' WHERE package_id = ?", "s",
				op->id);
		else if (op->kind != LP_OP_REMOVE)
			r = record(lp, op, j->time);
	}
	for (int pass = 0; pass < 4 && !r; pass++)
		for (size_t i = 0; i < j->nrows && !r; i++)
			if (passes[j->rows[i].kind] == pass)
				r = apply_row(lp, &j->rows[i]);
	for (size_t i = 0; i < j->nops && !r; i++) {
		if (j->ops[i].kind != LP_OP_REMOVE)
			continue;
		r = forget(lp, j->ops[i].id);
		if (!r)
			r = run(lp, "DELETE FROM packages WHERE"
				" package_id = ?", "s", j->ops[i].id);
	}
	if (!r && ids.failed)
		r = lp_nomem(lp);
	if (!r)
		r = run(lp, "INSERT INTO transactions VALUES"
			" (?,?,?,'COMMITTED',?)", "issi", (int64_t)j->id,
			j->operation, ids.p ? ids.p : "", j->time);
	lp_buf_free(&ids);
	return r;
}

/* An error need not mean that nothing was written: ask lp_db_has_txn(). */
int lp_db_apply(lp_ctx *lp, const struct lp_journal *j)
{
	int r = run(lp, "BEGIN IMMEDIATE", "");

	if (r)
		return r;
	r = apply(lp, j);
	if (!r)
		r = run(lp, "COMMIT", "");
	if (r) {
		char err[sizeof(lp->err)];

		memcpy(err, lp->err, sizeof(err));
		sqlite3_exec(lp->db, "ROLLBACK", NULL, NULL, NULL);
		memcpy(lp->err, err, sizeof(err));
	}
	return r;
}

/* --- the copy for everybody --------------------------------------------------- */

#define DB_HEAD 100	/* SQLite's own head of the file, with a count of the
			 * changes and the number of pages */

/*
 * Call after a BEGIN: the file as it is, and the lock that keeps it so until
 * the COMMIT.  It is read through SQLite: closing another descriptor of the
 * same file would drop this process's locks on it.
 */
static int own_file(lp_ctx *lp, sqlite3_file **f, sqlite3_int64 *size)
{
	int r = run(lp, "SELECT 1 FROM transactions LIMIT 1", "");

	if (r)
		return r;
	if (sqlite3_file_control(lp->db, "main", SQLITE_FCNTL_FILE_POINTER,
				 f) != SQLITE_OK || !*f || !(*f)->pMethods)
		return lp_fail(lp, LP_EDATABASE, "the package database has no "
			       "file");
	if ((*f)->pMethods->xFileSize(*f, size) != SQLITE_OK ||
	    *size < DB_HEAD || *size > INT32_MAX)
		return lp_fail(lp, LP_EDATABASE, "the size of the package "
			       "database is not right");
	return LP_OK;
}

/* What is there under the name of the copy: 1 when it has this size and
 * begins like this. */
static int same_copy(lp_ctx *lp, const char *head, sqlite3_int64 size)
{
	int fd = lpf_open(lp, LP_DB_COPY), same;
	char have[DB_HEAD];
	struct stat st;

	if (fd < 0)
		return 0;
	same = !fstat(fd, &st) && (st.st_mode & 07777) == 0644 &&
	       st.st_size == size &&
	       read(fd, have, DB_HEAD) == DB_HEAD &&
	       !memcmp(have, head, DB_HEAD);
	close(fd);
	return same;
}

/* 1, or 0: also when it is not known. */
int lp_db_published(lp_ctx *lp)
{
	char head[DB_HEAD];
	sqlite3_int64 size;
	sqlite3_file *f;
	int same = 0;

	if (run(lp, "BEGIN", ""))
		return 0;
	if (!own_file(lp, &f, &size) &&
	    f->pMethods->xRead(f, head, DB_HEAD, 0) == SQLITE_OK)
		same = same_copy(lp, head, size);
	sqlite3_exec(lp->db, "COMMIT", NULL, NULL, NULL);
	return same;
}

int lp_db_publish(lp_ctx *lp)
{
	sqlite3_int64 size = 0;
	sqlite3_file *f;
	char *data = NULL;
	int r = run(lp, "BEGIN", ""), same = 0;

	if (r)
		return r;
	r = own_file(lp, &f, &size);
	if (!r && !(data = malloc((size_t)size)))
		r = lp_nomem(lp);
	if (!r && f->pMethods->xRead(f, data, (int)size, 0) != SQLITE_OK)
		r = lp_fail(lp, LP_EIO, "the package database cannot be read");
	sqlite3_exec(lp->db, "COMMIT", NULL, NULL, NULL);
	if (!r)
		same = same_copy(lp, data, size);
	if (!r && !same &&
	    lpf_replace(lp, LP_DB_COPY, data, (size_t)size, 0644))
		r = lp_fail_sys(lp, "%s", LP_DB_COPY);
	free(data);
	return r;
}

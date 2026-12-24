/*
 * lp_internal.h - what the parts of the package engine share
 *
 * Paths handed between the parts are absolute paths of the system worked
 * on ("/usr/bin/x"), never paths of the machine the engine runs on: only
 * fsops.c turns one into a directory descriptor and a name, component by
 * component below lp->rootfd, and only host_path() builds a path for a
 * program outside the engine.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef LP_INTERNAL_H
#define LP_INTERNAL_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/stat.h>
#include <sys/types.h>

#include <sqlite3.h>

#include "likepkg/likepkg.h"
#include "lp_shared.h"

#define LP_PATH_MAX 4096
#define LP_ENTRY_MAX 1024	/* a name or link target in an archive */
#define LP_COPY_BUF 65536

#define LP_SYSTEM_ID "org.likeos.system"

#define LP_STATE_DIR "/var/lib/likepkg"
#define LP_DB_DIR LP_STATE_DIR "/database"
#define LP_DB_FILE LP_DB_DIR "/packages.db"
#define LP_DB_COPY LP_STATE_DIR "/packages.db"	/* for everybody to read */
#define LP_TXN_DIR LP_STATE_DIR "/transactions"
#define LP_CACHE_DIR LP_STATE_DIR "/cache"
#define LP_PKG_CACHE LP_CACHE_DIR "/packages"
#define LP_INDEX_CACHE LP_CACHE_DIR "/index"
#define LP_ICON_CACHE LP_CACHE_DIR "/icons"
#define LP_LOCK_DIR LP_STATE_DIR "/locks"
#define LP_KEYS_DIR "/etc/likeos/packages/keys"
#define LP_REPO_CONF "/etc/likeos/packages/repositories.conf"
#define LP_SYSTEM_JSON "/usr/share/likeos/packages/system.json"
#define LP_APPLICATIONS "/Applications"
#define LP_LIBRARIES "/usr/lib/likeos"
#define LP_META ".lpkg"		/* the package's own data in its tree */

#define LP_PRINTF(f, a) __attribute__((format(printf, f, a)))

struct lp_pkg;
struct lp_index;

struct lp_ctx {
	int rootfd;
	char *root;		/* "" for this system, else without a '/' at
				 * the end; resolved, free of links */
	int live;		/* working on the running system */
	int read_only;
	char *keys_dir;		/* of the machine; NULL: below the root */
	char *tool_schemas, *tool_mime;
	sqlite3 *db;		/* NULL: read only, and there is none yet */
	struct lp_pkg *sys;	/* org.likeos.system, once read */
	struct lp_index *index;	/* what the repositories offer, once read */
	uint64_t cache_reserve;
	void (*warn)(void *data, const char *text);
	void *data;
	char err[1024];
};

/* --- util.c -------------------------------------------------------------- */

/* Set the error text and return the status. */
int lp_fail(lp_ctx *lp, int status, const char *fmt, ...) LP_PRINTF(3, 4);
/* The same from errno: "<what>: <reason>". */
int lp_fail_sys(lp_ctx *lp, const char *fmt, ...) LP_PRINTF(2, 3);
int lp_nomem(lp_ctx *lp);
void lp_warn(lp_ctx *lp, const char *fmt, ...) LP_PRINTF(2, 3);

/* Text that grows; the first failure sticks and is seen at the end. */
struct lp_buf {
	char *p;
	size_t len, cap;
	int failed;
};
void lp_buf_add(struct lp_buf *b, const void *data, size_t n);
void lp_buf_str(struct lp_buf *b, const char *s);
void lp_buf_fmt(struct lp_buf *b, const char *fmt, ...) LP_PRINTF(2, 3);
void lp_buf_free(struct lp_buf *b);
char *lp_fmt(const char *fmt, ...) LP_PRINTF(1, 2);

/* Make room for one more element; 0, or -1 without memory. */
int lp_grow_(void **v, size_t *cap, size_t n, size_t size);
#define LP_GROW(v, cap, n) lp_grow_((void **)&(v), &(cap), (n), sizeof(*(v)))

int lp_strings_has(const struct lp_strings *s, const char *text);
void lp_strings_sort(struct lp_strings *s);
int lp_cmp_str(const void *a, const void *b);	/* of char * elements */

/* Whether path is dir or lies below it. */
int lp_path_in(const char *path, const char *dir);
/* The time to record: the clock, or SOURCE_DATE_EPOCH for another root. */
int64_t lp_now(const lp_ctx *lp);
int lp_utf8_ok(const char *s, size_t n);
/* A name of one path component: no '/', not "." or "..", no control byte. */
int lp_component_ok(const char *s);

#define LP_SHA_LEN 32
#define LP_SHA_HEX 65
struct lp_sha {
	void *ctx;
};
int lp_sha_begin(struct lp_sha *h);
int lp_sha_add(struct lp_sha *h, const void *data, size_t n);
int lp_sha_end(struct lp_sha *h, unsigned char out[LP_SHA_LEN]);
void lp_sha_drop(struct lp_sha *h);
int lp_sha_mem(const void *data, size_t n, unsigned char out[LP_SHA_LEN]);
void lp_hex(char *dst, const unsigned char *src, size_t n);
int lp_unhex(unsigned char *dst, const char *src, size_t n);

/* --- fsops.c: the file system below the root ------------------------------ */

/*
 * Every call that changes a file system goes through one of these.  A test
 * build (LP_TEST_HOOKS) counts them and can end the process or report an
 * error at any one of them.
 */
#ifdef LP_TEST_HOOKS
int lp_test_step(const char *what);
extern int lp_test_crash_at, lp_test_fail_at, lp_test_fail_errno;
extern int lp_test_fail_sticky, lp_test_steps;
extern long long lp_test_free_bytes;
extern void (*lp_test_hook)(int step);	/* called before every step */
void lp_test_hook_sqlite(void);
#else
static inline int lp_test_step(const char *what)
{
	(void)what;
	return 0;
}
#endif

int lps_rename(int odir, const char *oname, int ndir, const char *nname);
int lps_link(int odir, const char *oname, int ndir, const char *nname);
int lps_symlink(const char *text, int dir, const char *name);
int lps_unlink(int dir, const char *name, int flags);
int lps_mkdir(int dir, const char *name, unsigned mode);
int lps_create(int dir, const char *name, unsigned mode);
int lps_write(int fd, const void *data, size_t n);
int lps_fsync(int fd);
int lps_syncfs(int fd);
int lps_chmod(int fd, unsigned mode);
int lps_chmod_dir(int dir, unsigned mode);	/* dir may be O_PATH */

/*
 * A path taken apart: an open directory below the root and the last name in
 * it.  Links on the way are followed inside the root (an absolute target
 * begins at the root), the last component never.
 */
struct lp_at {
	int dir;
	char name[256];
	char canon[LP_PATH_MAX];	/* the directory, free of links */
};
/* 0, or -1 with errno. */
int lpf_at(const lp_ctx *lp, const char *path, struct lp_at *at);
void lpf_at_close(struct lp_at *at);
/* The same for a path whose last component is followed too: a descriptor of
 * the directory (O_PATH), its link-free path in canon (may be NULL). */
int lpf_dir(int rootfd, const char *path, char canon[LP_PATH_MAX]);

int lpf_lstat(const lp_ctx *lp, const char *path, struct stat *st);
int lpf_exists(const lp_ctx *lp, const char *path);	/* 1, 0, -1 */
/* The text of a link, NUL-terminated; -1 with errno (EINVAL: no link). */
long lpf_readlink(const lp_ctx *lp, const char *path, char *buf, size_t cap);
/* Open a regular file for reading; anything else is an error. */
int lpf_open(const lp_ctx *lp, const char *path);
int lpf_rename(const lp_ctx *lp, const char *from, const char *to);
int lpf_symlink(const lp_ctx *lp, const char *text, const char *path);
int lpf_unlink(const lp_ctx *lp, const char *path);
int lpf_mkdir(const lp_ctx *lp, const char *path, unsigned mode);
/* Make a directory and those above it (0755).  One that exists already is
 * given the mode as well; those above it are left as they are. */
int lpf_mkdirs(const lp_ctx *lp, const char *path, unsigned mode);
int lpf_rmdir(const lp_ctx *lp, const char *path);
int lpf_sync_dir(const lp_ctx *lp, const char *path);
/* Remove a file, a link, or a directory with everything in it; a path that
 * does not exist is no error.  Never follows a link. */
int lpf_rmtree(const lp_ctx *lp, const char *path);
/* Replace a small file: write a new one beside it, fsync, rename, fsync
 * of the directory. */
int lpf_replace(const lp_ctx *lp, const char *path, const void *data, size_t n,
		unsigned mode);
int lpf_sha(const lp_ctx *lp, const char *path, char hex[LP_SHA_HEX]);
/* Read a whole file of at most max bytes; NUL-terminated.  LP_ENOTFOUND
 * without an error text when it does not exist. */
int lpf_read(lp_ctx *lp, const char *path, size_t max, char **data, size_t *n);
/* The names in a directory, sorted; 0 or -1 with errno. */
int lpf_list(const lp_ctx *lp, const char *path, struct lp_strings *out);
/* The file system a path is on, or will be once it is made; top (may be
 * NULL) receives the highest directory on the way that is on it too. */
int lpf_dev(const lp_ctx *lp, const char *path, dev_t *dev,
	    char top[LP_PATH_MAX]);
/* The path in the machine's own file system. */
char *lpf_host_path(const lp_ctx *lp, const char *path);

/* --- version.c ------------------------------------------------------------ */

/* The two halves of a constraint as the database keeps them. */
int lp_constraint_split(const char *c, char **min, char **max);
char *lp_constraint_join(const char *min, const char *max);

/* --- json.c --------------------------------------------------------------- */

enum lp_json_type {
	LP_JSON_NULL, LP_JSON_BOOL, LP_JSON_INT, LP_JSON_STRING,
	LP_JSON_ARRAY, LP_JSON_OBJECT
};

struct lp_json {
	enum lp_json_type type;
	const char *key;	/* in an object */
	const char *str;
	int64_t num;		/* also the truth value */
	size_t count;		/* of an array or object */
	struct lp_json *child, *next;
};
struct lp_json_doc {
	struct lp_json *root;
	void *mem;
};
int lp_json_parse(lp_ctx *lp, const char *text, size_t n,
		  struct lp_json_doc *doc);
void lp_json_free(struct lp_json_doc *doc);
const struct lp_json *lp_json_get(const struct lp_json *obj, const char *key);

/* --- manifest.c ------------------------------------------------------------ */

enum lp_inst_kind { LP_INST_LINK, LP_INST_COPY, LP_INST_CONFIG,
		    LP_INST_SHORTCUT };

struct lp_inst {
	enum lp_inst_kind kind;
	char *path;		/* a shortcut's: its path in /etc/skel */
	char *source;
};

/* One version of a package: installed, on offer, or in a file. */
struct lp_pkg {
	int refs;		/* freed with the last lp_pkg_free() */
	struct lp_package p;
	struct lp_strings conflicts;
	int64_t built;
	struct lp_inst *inst;
	size_t ninst;
	/* on offer */
	char *repo;
	char *file;
	uint64_t file_size;
	char file_sha[LP_SHA_HEX];
	char icon_sha[LP_SHA_HEX], cde_sha[LP_SHA_HEX], shot_sha[LP_SHA_HEX];
};
struct lp_pkgs {
	struct lp_pkg **v;
	size_t n, cap;
};

struct lp_pkg *lp_pkg_new(void);	/* every string ""; or NULL */
struct lp_pkg *lp_pkg_ref(struct lp_pkg *p);
void lp_pkg_free(struct lp_pkg *p);
void lp_pkgs_free(struct lp_pkgs *s);
int lp_pkgs_add(struct lp_pkgs *s, struct lp_pkg *p);
void lp_pkgs_sort(struct lp_pkgs *s);
struct lp_pkg *lp_pkgs_find(const struct lp_pkgs *s, const char *id);

/* what: names the manifest in an error text.  in_index: "install" must be
 * missing instead of present. */
int lp_manifest_parse(lp_ctx *lp, const struct lp_json *root, const char *what,
		      int in_index, struct lp_pkg **out);
int lp_manifest_read(lp_ctx *lp, const char *text, size_t n, const char *what,
		     struct lp_pkg **out);
/* /Applications/<id> or /usr/lib/likeos/<name>; NULL without memory. */
char *lp_base_dir(const struct lp_package *p);
/* <base>/versions/<version> */
char *lp_version_dir(const struct lp_package *p, const char *version);
/* Whether a path has the shape of a version directory: the only kind of
 * directory outside its own state the engine removes with its contents. */
int lp_is_version_dir(const char *path);

/* --- zip.c: the archive ---------------------------------------------------- */

struct lp_zent {
	const char *name;
	uint32_t crc, csize, usize;
	uint32_t mode;		/* 0100644, 0100755, 0120777 */
	uint16_t method;
	uint64_t data;		/* offset of the packed bytes */
	unsigned char sha[LP_SHA_LEN];	/* the signed digest */
};
struct lp_zip {
	int fd;
	uint64_t size;
	struct lp_zent *e;	/* in the order of the archive */
	size_t n;
	struct lp_zent **sorted;	/* by name */
	char *names;
};
int lp_zip_open(lp_ctx *lp, int fd, struct lp_zip *z);
void lp_zip_close(struct lp_zip *z);
const struct lp_zent *lp_zip_find(const struct lp_zip *z, const char *name);
/* Unpack one entry piece by piece; size, CRC and end of stream checked. */
typedef int (*lp_sink)(void *data, const void *p, size_t n);
int lp_zip_unpack(lp_ctx *lp, const struct lp_zip *z, const struct lp_zent *e,
		  lp_sink sink, void *data);
/* An entry of at most max bytes in memory, NUL-terminated. */
int lp_zip_load(lp_ctx *lp, const struct lp_zip *z, const struct lp_zent *e,
		size_t max, char **out);

/* --- sign.c ----------------------------------------------------------------- */

#define LP_SIGN_PACKAGE "LIKEOS-PACKAGE-1\n"
#define LP_SIGN_INDEX "LIKEOS-INDEX-1\n"
/* Check the text of a signature file over prefix + data. */
int lp_verify_signature(lp_ctx *lp, const char *what, const char *sig,
			size_t siglen, const char *prefix, const void *data,
			size_t n);
int lp_base64(const char *src, size_t n, unsigned char *dst, size_t want);

/* --- pkgfile.c: an opened package ------------------------------------------- */

struct lp_pkgfile {
	struct lp_zip zip;	/* owns its descriptor */
	struct lp_pkg *pkg;
	char **links;		/* the text of every link, by entry */
	uint64_t unpacked;	/* bytes of everything that is unpacked */
};
/* Takes the descriptor, also when it fails.  Manifest, signature and the
 * signed list are checked here, contents when they are unpacked. */
int lp_pkgfile_open(lp_ctx *lp, int fd, const char *what,
		    struct lp_pkgfile **out);
void lp_pkgfile_free(struct lp_pkgfile *f);
/* Unpack everything into nothing, to check it. */
int lp_pkgfile_check(lp_ctx *lp, struct lp_pkgfile *f, lp_progress_fn fn,
		     void *data);
/* Hand the bytes of one entry to sink and compare its digest. */
int lp_pkgfile_unpack(lp_ctx *lp, struct lp_pkgfile *f,
		      const struct lp_zent *e, lp_sink sink, void *data);
/* An anonymous file in the engine's own cache. */
int lp_cache_file(lp_ctx *lp);

struct lp_sum {			/* a line of "checksums" */
	char sha[LP_SHA_HEX];
	uint32_t mode;
	uint64_t size;
	const char *path;
};
/* Read the next line; 1, 0 at the end, -1 malformed.  Writes a NUL. */
int lp_sum_next(char **pos, char *end, struct lp_sum *s);

/* --- system.c ---------------------------------------------------------------- */

int lp_system(lp_ctx *lp, const struct lp_pkg **out);

/* --- db.c -------------------------------------------------------------------- */

struct lp_row {
	char *path, *owner, *sum, *type;
	unsigned perm;
};
struct lp_rows {
	struct lp_row *v;
	size_t n, cap;
};
void lp_rows_free(struct lp_rows *r);
int lp_rows_add(struct lp_rows *r, const char *path, const char *owner,
		const char *sum, const char *type, unsigned perm);
struct lp_row *lp_rows_find(const struct lp_rows *r, const char *path);

struct lp_journal;

int lp_db_open(lp_ctx *lp);
void lp_db_close(lp_ctx *lp);
int lp_db_load(lp_ctx *lp, struct lp_pkgs *out);	/* sorted by id */
/* The rows of a package (NULL: all) at or below a path (NULL: all),
 * sorted by path. */
int lp_db_rows(lp_ctx *lp, const char *owner, const char *below,
	       struct lp_rows *out);
/* The owner of a path; *owner NULL when nobody's. */
int lp_db_owner(lp_ctx *lp, const char *path, char **owner);
int lp_db_leftovers(lp_ctx *lp, struct lp_strings *out);
/* Also what is recorded about the files in it. */
int lp_db_leftover_del(lp_ctx *lp, const char *path);
/* What packages put into a version directory, sorted by path: of an
 * installed version, or of a leftover (only path and type are known). */
int lp_db_tree(lp_ctx *lp, const char *dir, struct lp_rows *out);
int lp_db_last_txn(lp_ctx *lp, uint64_t *id);
int lp_db_has_txn(lp_ctx *lp, uint64_t id, int *yes);
int lp_db_apply(lp_ctx *lp, const struct lp_journal *j);
/*
 * The copy everybody but root reads.  Whether it is what the database is
 * now, and making it so; the caller of the second holds the lock.
 */
int lp_db_published(lp_ctx *lp);
int lp_db_publish(lp_ctx *lp);
/* What the installed packages are, as one text. */
char *lp_db_fingerprint(const struct lp_pkgs *installed);

/* --- repo.c ------------------------------------------------------------------- */

struct lp_index {
	struct lp_pkgs pkgs;	/* the newest of every id, sorted */
	int64_t time;
	char *stamp;		/* of the files it was read from */
};
int lp_index(lp_ctx *lp, const struct lp_index **out);
void lp_index_free(struct lp_index *ix);
/* Fetch a package into an anonymous file and check size and digest. */
int lp_download(lp_ctx *lp, const struct lp_pkg *p, uint64_t done,
		uint64_t total, lp_progress_fn fn, void *data, int *fd);
/* The place of a cached picture; kind: "icon", "cde", "shot". */
char *lp_picture_path(const char *id, const char *kind);

/* --- resolve.c ---------------------------------------------------------------- */

int lp_satisfies(const struct lp_pkg *p, const struct lp_dependency *d);
/* Mark what is reachable in s over dependencies from the marked ones. */
int lp_reach(const struct lp_pkgs *s, unsigned char *mark);

struct lp_want {
	const struct lp_pkg *pkg;
	int optional;		/* may be left out (update everything) */
};
struct lp_pick {
	const struct lp_pkg *pkg;
	const struct lp_pkg *old;	/* the installed one, or NULL */
	int wanted;
};
struct lp_picks {
	struct lp_pick *v;
	size_t n, cap;
};
int lp_resolve(lp_ctx *lp, const struct lp_pkgs *installed,
	       const struct lp_pkgs *avail, const struct lp_pkg *sys,
	       struct lp_want *want, size_t nwant, struct lp_picks *out);

enum lp_fate { LP_STAYS, LP_TARGET, LP_GOES };
/*
 * What a removal takes along.  fate[] (one per installed package) comes in
 * with LP_TARGET set for what is asked for.  LP_ENEEDED with the names in
 * the error text when something that stays needs a target.
 */
int lp_resolve_remove(lp_ctx *lp, const struct lp_pkgs *installed,
		      const struct lp_pkg *sys, int keep, unsigned char *fate);
/* The installed packages for which nothing else provides what target does. */
int lp_needed_by(const struct lp_pkgs *installed, const struct lp_pkg *sys,
		 const struct lp_pkg *target, struct lp_strings *ids);

/* --- plan.c ------------------------------------------------------------------- */

struct lp_change {
	enum lp_op_kind kind;
	struct lp_pkg *pkg;	/* the version installed afterwards; the
				 * installed one for a removal and a mark */
	struct lp_pkg *old;	/* the installed one, or NULL */
	struct lp_pkg *shown;	/* what the plan's text points into, once
				 * the package itself took its place */
	struct lp_pkgfile *file;	/* the opened package, or NULL: to be
					 * fetched, or on disk already */
	int automatic;
	int64_t size_change;
};
struct lp_plan {
	unsigned flags;
	const char *operation;
	struct lp_change *c;
	size_t n, cap;
	struct lp_op *ops;
	struct lp_kept *kept;
	size_t nkept;
	struct lp_strings *kept_by;
	struct lp_strings kept_ids, kept_names;
	char *fingerprint;
	int done;
};
/* Everything known about one version of a package, for the caller: base
 * describes it, inst is the installed version or NULL, avail the
 * repository's or NULL. */
int lp_fill(lp_ctx *lp, const struct lp_pkg *base, const struct lp_pkg *inst,
	    const struct lp_pkg *avail, struct lp_package *out);
/* Copy a package file into the engine's own cache, open and check it. */
int lp_take_file(lp_ctx *lp, int fd, struct lp_pkgfile **out);

/* --- journal.c ------------------------------------------------------------------ */

enum lp_act { LP_ACT_MKDIR, LP_ACT_PLACE, LP_ACT_REMOVE, LP_ACT_RMDIR };

/*
 * One step of a commit.  PLACE puts what lies at stage to path; when old is
 * set, what was there is kept at backup.  REMOVE moves path to backup.
 * Everything can be done and undone any number of times from any point in
 * between: whether stage and backup exist says how far it got.
 */
struct lp_action {
	enum lp_act act;
	char *path, *stage, *backup;
	int old, tree;
	unsigned mode;
	int keep_owner;		/* the new file gets the old one's owner */
	char expect[LP_SHA_HEX];	/* the digest of what must still be
					 * there when it is taken away */
	int phase;		/* the order of a commit, while building */
	size_t seq;
	/* How to fill stage; only known to the process that made the plan. */
	struct lp_change *from;
	char *text;		/* a link's */
	char *source;		/* the file to copy */
	char sum[LP_SHA_HEX];
	int64_t mtime;
};

struct lp_jop {			/* what happens to a package */
	enum lp_op_kind kind;
	char *id, *version, *old, *previous, *dir;
	int is_explicit;
};
enum lp_jrow_kind {
	LP_ROW_ADD, LP_ROW_DEL, LP_ROW_TREE, LP_ROW_UNTREE,
	LP_ROW_LEFTOVER, LP_ROW_UNLEFT
};
struct lp_jrow {
	enum lp_jrow_kind kind;
	struct lp_row r;
};
enum lp_fin_kind {
	LP_FIN_APPLICATIONS, LP_FIN_SCHEMAS, LP_FIN_MIME, LP_FIN_ICONS,
	LP_FIN_SHORTCUT
};
struct lp_fin {
	enum lp_fin_kind kind;
	char *name;		/* the theme, or the shortcut's file name */
	char *source;		/* the new shortcut, "" when it goes */
	char *old_sum;		/* the digest of the former one, or "" */
};
struct lp_journal {
	uint64_t id;
	int64_t time;
	char *operation;
	struct lp_jop *ops;
	size_t nops, cops;
	struct lp_action *acts;
	size_t nacts, cacts;
	struct lp_jrow *rows;
	size_t nrows, crows;
	struct lp_fin *fins;
	size_t nfins, cfins;
};
void lp_journal_free(struct lp_journal *j);
int lp_journal_write(lp_ctx *lp, const struct lp_journal *j);
int lp_journal_read(lp_ctx *lp, uint64_t id, struct lp_journal *j);
char *lp_txn_path(uint64_t id, const char *name);	/* name may be "" */

enum lp_state {
	LP_ST_NONE, LP_ST_CREATED, LP_ST_RESOLVED, LP_ST_STAGING,
	LP_ST_PREPARED, LP_ST_COMMITTING, LP_ST_COMMITTED,
	LP_ST_ROLLING_BACK, LP_ST_ROLLED_BACK, LP_ST_BAD
};
int lp_state_write(lp_ctx *lp, uint64_t id, enum lp_state st);
/* Write the later states beforehand, so that entering one needs no space. */
int lp_state_reserve(lp_ctx *lp, uint64_t id);
int lp_state_read(lp_ctx *lp, uint64_t id, enum lp_state *st);

/* --- install.c: from a plan to a journal ------------------------------------------ */

int lp_build(lp_ctx *lp, struct lp_plan *plan, struct lp_journal *j);
/*
 * Look for something in a version directory that no package put there; at
 * is where the directory is now.  Its path in found, or "".  A directory
 * nobody owns may have directories in it, which hold nothing.
 */
int lp_tree_foreign(lp_ctx *lp, const char *dir, const char *at,
		    char found[LP_PATH_MAX]);
/* The digest of a file, or of the text of a link; -1 with errno. */
int lp_path_sum(lp_ctx *lp, const char *path, char hex[LP_SHA_HEX]);
/* The names of the programs running from a directory of a package. */
int lp_running(lp_ctx *lp, const char *dir, struct lp_strings *names);
/* LP_EBUSY when programs stand in the way of a plan. */
int lp_check_running(lp_ctx *lp, const struct lp_plan *plan);
int lp_check_space(lp_ctx *lp, const struct lp_plan *plan);
/* Bytes free on the file system of an open file; -1 with errno. */
int lp_free_bytes(int fd, uint64_t *bytes);
/* The manifest of a version that is on disk; NULL in *out when it cannot be
 * read (LP_OK all the same) unless must is set. */
int lp_disk_manifest(lp_ctx *lp, const struct lp_package *p,
		     const char *version, int must, struct lp_pkg **out);

/* --- finish.c: after the commit --------------------------------------------------- */

void lp_finish(lp_ctx *lp, const struct lp_journal *j, lp_progress_fn fn,
	       void *data);

/* --- txn.c ------------------------------------------------------------------------- */

/* Take a lock without waiting; its descriptor, or a status. */
int lp_lock_file(lp_ctx *lp, const char *name);

#endif

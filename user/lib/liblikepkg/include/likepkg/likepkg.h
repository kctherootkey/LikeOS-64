/*
 * likepkg.h - the LikeOS package engine
 *
 * Installs, updates and removes packages (*.lpkg), resolves what they need
 * and keeps the record of every installed file.  The engine has no user
 * interface and knows nothing of a desktop: the command likepkg and the
 * service likepkgd are its two users, and every change they make goes
 * through a plan (what would happen) that is then executed as one
 * transaction.
 *
 * Every function returning int returns LP_OK (0) or a negative LP_E*; the
 * text of the last error is lp_errmsg().  A context is used by one thread
 * at a time.  Returned lists belong to the caller and are freed with the
 * matching free function; strings in them are never NULL (empty instead).
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef LIKEPKG_LIKEPKG_H
#define LIKEPKG_LIKEPKG_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum lp_status {
	LP_OK = 0,
	LP_EINVAL = -1,		/* a wrong argument */
	LP_ENOMEM = -2,
	LP_EIO = -3,		/* the system refused a file operation */
	LP_EFORMAT = -4,	/* not a valid package, manifest or index */
	LP_ESIGNATURE = -5,	/* unsigned, unknown key, wrong signature */
	LP_ECHECKSUM = -6,	/* contents differ from the signed list */
	LP_EARCH = -7,		/* for another kind of machine */
	LP_ENOTFOUND = -8,	/* no such package */
	LP_EDEPENDS = -9,	/* a dependency cannot be satisfied */
	LP_ENEEDED = -10,	/* still needed by another package */
	LP_ECONFLICT = -11,	/* a file or package is in the way */
	LP_ESPACE = -12,	/* not enough disk space */
	LP_EBUSY = -13,		/* the package's programs are running */
	LP_ELOCKED = -14,	/* another transaction is running */
	LP_EPROTECTED = -15,	/* part of LikeOS */
	LP_EDATABASE = -16,
	LP_ENETWORK = -17,
	LP_ECANCELLED = -18,
	LP_EPERM = -19,		/* needs the administrator */
	LP_ESTALE = -20,	/* the system changed since the plan was made */
	LP_ENOTHING = -21	/* already as asked */
};

typedef struct lp_ctx lp_ctx;

/* One external program the engine runs after a transaction, by the path in
 * the host's file system.  NULL: /usr/bin/<name> below the root. */
struct lp_tools {
	const char *glib_compile_schemas;
	const char *update_mime_database;
};

struct lp_options {
	const char *root;	/* the system to work on; NULL or "/": this one */
	const char *keys_dir;	/* NULL: <root>/etc/likeos/packages/keys */
	struct lp_tools tools;
	/* Queries only; no directory is made.  Who is not root reads the copy
	 * of the database that is published after every change. */
	int read_only;
	/* A package file that is handed in is copied into the cache only as
	 * long as so many bytes stay free there (LP_ESPACE otherwise). */
	uint64_t cache_reserve;
	/* A warning that does not stop the operation (may be NULL). */
	void (*warn)(void *data, const char *text);
	void *data;
};

/* When it fails *out may still be a context, good for lp_errmsg() and
 * lp_close() only. */
int lp_open(const struct lp_options *opt, lp_ctx **out);
void lp_close(lp_ctx *lp);
const char *lp_errmsg(const lp_ctx *lp);
const char *lp_strerror(int status);
/* The word used in the protocol: "EDEPENDS". */
const char *lp_status_name(int status);

/* --- versions ------------------------------------------------------------ */

int lp_version_valid(const char *v);
int lp_version_cmp(const char *a, const char *b);	/* <0, 0, >0 */
int lp_constraint_valid(const char *c);
int lp_constraint_match(const char *c, const char *version);
int lp_id_valid(const char *id);

/* --- packages ------------------------------------------------------------ */

struct lp_dependency {
	char *name;
	char *constraint;	/* "" : any version */
};

enum lp_kind { LP_APPLICATION, LP_LIBRARY, LP_SYSTEM };

struct lp_package {
	char *id, *name, *version, *architecture;
	enum lp_kind kind;
	char *publisher, *summary, *description, *category, *homepage;
	char *license;
	char *entrypoint, *desktop_entry, *icon;
	uint64_t installed_size;
	struct lp_dependency *deps;
	size_t ndeps;
	struct lp_dependency *provides;	/* constraint: the version provided */
	size_t nprovides;

	/* the installed state */
	int installed, is_explicit;
	char *installed_version;	/* "" when not installed */
	char *previous_version;		/* "" when there is no rollback */
	int64_t install_date;

	/* the repository's, when known */
	int available;
	char *available_version;
	uint64_t download_size;
	int update;			/* available is newer than installed */
	char *icon_file, *icon_cde_file, *screenshot_file; /* cached, or "" */
};

struct lp_package_list {
	struct lp_package *v;
	size_t n;
};

void lp_package_list_free(struct lp_package_list *l);
void lp_package_free(struct lp_package *p);	/* its members, not p */

enum lp_list_what {
	LP_LIST_INSTALLED = 1,
	LP_LIST_AVAILABLE = 2,	/* the repository's, installed or not */
	LP_LIST_UPDATES = 4,
	LP_LIST_SYSTEM = 8,	/* add net.likeos.system */
	LP_LIST_LIBRARIES = 16	/* without it: applications only */
};
int lp_list(lp_ctx *lp, unsigned what, struct lp_package_list *out);
/* Name, id, summary or description contains the text, case ignored. */
int lp_search(lp_ctx *lp, const char *text, unsigned what,
	      struct lp_package_list *out);
int lp_info(lp_ctx *lp, const char *id, struct lp_package *out);

struct lp_strings {
	char **v;
	size_t n;
};
void lp_strings_free(struct lp_strings *s);

/* The installed packages that need this one, computed now. */
int lp_required_by(lp_ctx *lp, const char *id, struct lp_strings *out);
int lp_files(lp_ctx *lp, const char *id, struct lp_strings *out);
/* The id of the package that owns a path; LP_ENOTFOUND when none does. */
int lp_owner(lp_ctx *lp, const char *path, char **id);

struct lp_problem {
	char *id, *path, *text;
};
struct lp_problem_list {
	struct lp_problem *v;
	size_t n;
};
void lp_problem_list_free(struct lp_problem_list *l);
/* Compare what is installed with the signed lists; id NULL: everything. */
int lp_verify(lp_ctx *lp, const char *id, struct lp_problem_list *out);

/* --- package files ------------------------------------------------------- */

/* Read and check a package file completely (signature, checksums); fills
 * out as lp_info does.  The file offset of fd is not kept. */
int lp_file_info(lp_ctx *lp, int fd, struct lp_package *out);

/* --- plans --------------------------------------------------------------- */

typedef struct lp_plan lp_plan;

enum lp_op_kind {
	LP_OP_INSTALL, LP_OP_UPDATE, LP_OP_REMOVE, LP_OP_ROLLBACK,
	LP_OP_MARK	/* an automatic package becomes explicit */
};

struct lp_op {
	enum lp_op_kind kind;
	const char *id, *name, *version;	/* version: the new one, ""
						 * for a removal */
	const char *old_version;		/* "" when not installed */
	int automatic;		/* there because of another package */
	uint64_t download_size;	/* 0: already here */
	int64_t size_change;	/* on disk */
};

struct lp_kept {
	const char *id, *name;
	const struct lp_strings *needed_by;	/* display names; none: the
						 * user installed it, or asked
						 * to keep it */
};

enum lp_plan_flags {
	LP_KEEP_DEPENDENCIES = 1,
	LP_FORCE_RUNNING = 2,
	LP_REINSTALL = 4,
	LP_AUTOMATIC = 8	/* record as installed automatically */
};

/* What to install: a repository id, or a package file (fd >= 0; the engine
 * copies it into its own cache before it looks inside, and the caller keeps
 * its descriptor). */
struct lp_source {
	const char *id;
	int fd;
};

int lp_plan_install(lp_ctx *lp, const struct lp_source *src, size_t n,
		    unsigned flags, lp_plan **out);
int lp_plan_remove(lp_ctx *lp, const char *const *ids, size_t n,
		   unsigned flags, lp_plan **out);
/* n == 0: everything that has an update. */
int lp_plan_update(lp_ctx *lp, const char *const *ids, size_t n,
		   unsigned flags, lp_plan **out);
int lp_plan_rollback(lp_ctx *lp, const char *id, lp_plan **out);
int lp_plan_autoremove(lp_ctx *lp, lp_plan **out);
void lp_plan_free(lp_plan *plan);

size_t lp_plan_nops(const lp_plan *plan);
const struct lp_op *lp_plan_op(const lp_plan *plan, size_t i);
/* All there is to know about the package of an operation, as lp_info()
 * gives it; for a package file, of the very copy that will be installed. */
int lp_plan_package(lp_ctx *lp, const lp_plan *plan, size_t i,
		    struct lp_package *out);
/* For a removal: the dependencies that stay, and because of whom. */
size_t lp_plan_nkept(const lp_plan *plan);
const struct lp_kept *lp_plan_kept(const lp_plan *plan, size_t i);
uint64_t lp_plan_download_size(const lp_plan *plan);
int64_t lp_plan_size_change(const lp_plan *plan);

enum lp_phase {
	LP_PHASE_DOWNLOAD, LP_PHASE_CHECK, LP_PHASE_UNPACK,
	LP_PHASE_COMMIT, LP_PHASE_FINISH
};

struct lp_progress {
	enum lp_phase phase;
	const char *id, *name;	/* the package, or "" */
	uint64_t done, total;	/* bytes, or steps in COMMIT and FINISH */
};

/* Return nonzero to cancel; honoured until the commit begins, the last time
 * by the call for LP_PHASE_COMMIT with nothing done yet. */
typedef int (*lp_progress_fn)(void *data, const struct lp_progress *p);

/* Download, check, unpack and commit.  LP_ESTALE when the installed
 * packages are no longer those the plan was made for. */
int lp_execute(lp_ctx *lp, lp_plan *plan, lp_progress_fn fn, void *data);

/* Finish or undo what a crash left; also at every lp_execute(). */
int lp_recover(lp_ctx *lp, int *nrecovered);

/* --- repository ---------------------------------------------------------- */

/* Fetch and check the index and the icons.  Without a network the last
 * index stays in use and LP_ENETWORK is returned. */
int lp_refresh(lp_ctx *lp, lp_progress_fn fn, void *data);
/* When the index in use was fetched, 0: never. */
int64_t lp_index_time(lp_ctx *lp);

#ifdef __cplusplus
}
#endif

#endif

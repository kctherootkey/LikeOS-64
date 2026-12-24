/*
 * engine.c - opening and closing a context
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <unistd.h>

#include "lp_internal.h"

static char *dup_opt(lp_ctx *lp, const char *s, int *bad)
{
	char *r = s ? strdup(s) : NULL;

	if (s && !r) {
		lp_nomem(lp);
		*bad = LP_ENOMEM;
	}
	return r;
}

/*
 * The engine's own directories.  Everybody may read the lists.  The database
 * itself is root's alone: whoever can open it can hold a lock on it, and stop
 * every change with that.  The others read a copy (lp_db_publish()).
 */
static int make_state(lp_ctx *lp)
{
	static const struct {
		const char *path;
		unsigned mode;
	} dirs[] = {
		{ LP_STATE_DIR, 0755 },
		{ LP_DB_DIR, 0700 },
		{ LP_TXN_DIR, 0700 },
		{ LP_CACHE_DIR, 0755 },
		{ LP_PKG_CACHE, 0700 },
		{ LP_INDEX_CACHE, 0755 },
		{ LP_ICON_CACHE, 0755 },
		{ LP_LOCK_DIR, 0755 },
	};

	for (size_t i = 0; i < LP_COUNT(dirs); i++)
		if (lpf_mkdirs(lp, dirs[i].path, dirs[i].mode))
			return lp_fail_sys(lp, "%s%s", lp->root,
					   dirs[i].path);
	return LP_OK;
}

/*
 * A database that was just made, or a copy that could not be written after
 * the last change.  Not worth an error, nor waiting for: whoever has the lock
 * publishes it at the end.
 */
static void publish_late(lp_ctx *lp)
{
	int lock;

	if (!lp_db_published(lp)) {
		lock = lp_lock_file(lp, "lock");
		if (lock >= 0) {
			lp_db_publish(lp);
			close(lock);
		}
	}
	lp->err[0] = '\0';
}

int lp_open(const struct lp_options *opt, lp_ctx **out)
{
	static const struct lp_options none;
	lp_ctx *lp = calloc(1, sizeof(*lp));
	char *root;
	int r = LP_OK;

	*out = lp;
	if (!lp)
		return LP_ENOMEM;
	if (!opt)
		opt = &none;
	lp->rootfd = -1;
	lp->warn = opt->warn;
	lp->data = opt->data;
	lp->read_only = opt->read_only;
	lp->cache_reserve = opt->cache_reserve;
	root = realpath(opt->root ? opt->root : "/", NULL);
	if (!root)
		return lp_fail_sys(lp, "%s", opt->root ? opt->root : "/");
	lp->live = !strcmp(root, "/");
	if (lp->live)
		root[0] = '\0';
	lp->root = root;
	lp->keys_dir = dup_opt(lp, opt->keys_dir, &r);
	lp->tool_schemas = dup_opt(lp, opt->tools.glib_compile_schemas, &r);
	lp->tool_mime = dup_opt(lp, opt->tools.update_mime_database, &r);
	if (r)
		return r;
	lp->rootfd = open(lp->live ? "/" : lp->root,
			  O_PATH | O_DIRECTORY | O_CLOEXEC);
	if (lp->rootfd < 0)
		return lp_fail_sys(lp, "%s", lp->root);
	if (!lp->read_only)
		r = make_state(lp);
	if (!r)
		r = lp_db_open(lp);
	if (!r && !lp->read_only)
		publish_late(lp);
	return r;
}

void lp_close(lp_ctx *lp)
{
	if (!lp)
		return;
	lp_db_close(lp);
	lp_index_free(lp->index);
	lp_pkg_free(lp->sys);
	if (lp->rootfd >= 0)
		close(lp->rootfd);
	free(lp->root);
	free(lp->keys_dir);
	free(lp->tool_schemas);
	free(lp->tool_mime);
	free(lp);
}

int lp_lock_file(lp_ctx *lp, const char *name)
{
	int dir = lpf_dir(lp->rootfd, LP_LOCK_DIR, NULL), fd;

	if (dir < 0)
		return lp_fail_sys(lp, "%s", LP_LOCK_DIR);
	fd = openat(dir, name, O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC,
		    0600);
	close(dir);
	if (fd < 0)
		return lp_fail_sys(lp, LP_LOCK_DIR "/%s", name);
	if (flock(fd, LOCK_EX | LOCK_NB)) {
		int e = errno;

		close(fd);
		if (e == EWOULDBLOCK || e == EAGAIN)
			return lp_fail(lp, LP_ELOCKED, "another installation "
				       "or removal is running");
		errno = e;
		return lp_fail_sys(lp, LP_LOCK_DIR "/%s", name);
	}
	return fd;
}

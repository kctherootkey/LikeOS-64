/*
 * crash.c - ends the engine at every single step and looks at what is left
 *
 *	crash MODE TEMPLATE WORK PART/PARTS OP ARG...
 *
 * TEMPLATE is a system made by crash.py; OP is install, reinstall, update,
 * remove, keep, rollback or autoremove.  The operation runs in a child, in
 * a fresh copy of the template, and the engine was built to count every
 * call that changes a file or the database.  MODE:
 *
 * crash	for every N: the child ends at step N; after lp_recover()
 *		the system is exactly the old or exactly the new one
 * again	the same, and recovery ends at every step M as well, before a
 *		second recovery finishes; N in jumps, by part, and M in
 *		those of CRASH_JUMP
 * error	for every N: step N fails (no space, I/O error).  An error
 *		reported means the old system, at once; and from step N on
 *		everything fails: old or new after recovery.  What follows
 *		a commit (the list of MIME types, the shortcuts on desktops)
 *		may then be missing, but not without a warning.  With
 *		LIKEPKG_TEST_ALL every step fails in all three ways, not in
 *		turns
 * edited	for every N: the child ends at step N, then somebody appends to
 *		the file CRASH_EDIT, in place or by replacing it, and adds the
 *		file CRASH_NOTE where its directory exists; after recovery the
 *		system is the old or the new one with exactly that done to it
 * late		the same at step N of an operation that goes on; it may refuse
 *		then, with the old system
 *
 * CRASH_MEMORY names a directory to have in memory, CRASH_MOUNT directories
 * of the tree that are file systems of their own; both need a name space
 * that allows it.
 *
 * "Exactly" is every path with its kind, mode, time and contents, and every
 * row of the database.  Nothing of the transaction may be left anywhere, and
 * the copy of the database for other users is what the database is.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/wait.h>
#include <unistd.h>

#include "lp_internal.h"

#define CRASHED 99

static const char *g_template, *g_work, *g_op;
static char **g_args;
static size_t g_nargs;
static const char *g_mounts;	/* they stay when the tree is cleared */
static char g_saved[4096];	/* the work tree as a crash left it */
static struct {
	int steps, warnings;
	int did, early;		/* what edit() did, and when */
	char err[1024];
} *g_shared;			/* what a child tells */
static const char *g_edit, *g_note;
static int g_edit_at;

static void die(const char *fmt, ...) LP_PRINTF(1, 2) __attribute__((noreturn));
static void die(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vprintf(fmt, ap);
	va_end(ap);
	putchar('\n');
	exit(1);
}

/* --- trees ------------------------------------------------------------------- */

static void clear(int dir)
{
	DIR *d = fdopendir(dir);
	struct dirent *e;

	if (!d)
		die("fdopendir: %s", strerror(errno));
	while ((e = readdir(d))) {
		int sub;

		if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
			continue;
		sub = openat(dir, e->d_name,
			     O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
		if (sub >= 0) {
			clear(sub);
			if (unlinkat(dir, e->d_name, AT_REMOVEDIR) &&
			    !(g_mounts && (errno == EBUSY ||
					   errno == ENOTEMPTY)))
				die("rmdir %s: %s", e->d_name,
				    strerror(errno));
		} else if (unlinkat(dir, e->d_name, 0)) {
			die("unlink %s: %s", e->d_name, strerror(errno));
		}
	}
	closedir(d);
}

static void copy(int from, int to)
{
	DIR *d = fdopendir(from);
	struct dirent *e;

	if (!d)
		die("fdopendir: %s", strerror(errno));
	while ((e = readdir(d))) {
		const char *n = e->d_name;
		struct timespec t[2];
		char text[4096];
		struct stat st;
		ssize_t r;

		if (!strcmp(n, ".") || !strcmp(n, ".."))
			continue;
		if (fstatat(from, n, &st, AT_SYMLINK_NOFOLLOW))
			die("%s: %s", n, strerror(errno));
		t[0] = t[1] = st.st_mtim;
		if (S_ISLNK(st.st_mode)) {
			r = readlinkat(from, n, text, sizeof(text) - 1);
			text[r < 0 ? 0 : r] = '\0';
			if (r < 0 || symlinkat(text, to, n))
				die("link %s: %s", n, strerror(errno));
			utimensat(to, n, t, AT_SYMLINK_NOFOLLOW);
		} else if (S_ISDIR(st.st_mode)) {
			int a, b;

			if (mkdirat(to, n, 0700) && errno != EEXIST)
				die("mkdir %s: %s", n, strerror(errno));
			a = openat(from, n, O_RDONLY | O_DIRECTORY);
			b = openat(to, n, O_RDONLY | O_DIRECTORY);
			if (a < 0 || b < 0)
				die("%s: %s", n, strerror(errno));
			copy(a, b);
			fchmod(b, st.st_mode & 07777);
			futimens(b, t);
			close(b);
		} else {
			int a = openat(from, n, O_RDONLY);
			int b = openat(to, n, O_WRONLY | O_CREAT | O_EXCL,
				       0600);

			if (a < 0 || b < 0)
				die("%s: %s", n, strerror(errno));
			while ((r = read(a, text, sizeof(text))) > 0)
				if (write(b, text, (size_t)r) != r)
					die("%s: %s", n, strerror(errno));
			fchmod(b, st.st_mode & 07777);
			futimens(b, t);
			close(a);
			close(b);
		}
	}
	closedir(d);
}

static int dir_of(const char *path)
{
	int fd = open(path, O_RDONLY | O_DIRECTORY);

	if (fd < 0)
		die("%s: %s", path, strerror(errno));
	return fd;
}

static void copy_tree(const char *from, const char *to)
{
	int d;

	mkdir(to, 0755);
	clear(dir_of(to));
	d = dir_of(to);
	copy(dir_of(from), d);
	close(d);
}

/* --- the state of a system as text ----------------------------------------------- */

static int by_name(const void *a, const void *b)
{
	return strcmp(*(char *const *)a, *(char *const *)b);
}

static void describe(struct lp_buf *b, int dir, const char *at)
{
	struct lp_strings names = { 0 };
	DIR *d = fdopendir(dir);
	struct dirent *e;

	if (!d)
		die("fdopendir: %s", strerror(errno));
	while ((e = readdir(d)))
		if (strcmp(e->d_name, ".") && strcmp(e->d_name, ".."))
			lp_strings_add(&names, e->d_name);
	if (names.n)
		qsort(names.v, names.n, sizeof(*names.v), by_name);
	for (size_t i = 0; i < names.n; i++) {
		char *path = lp_fmt("%s/%s", at, names.v[i]), text[4096];
		struct stat st;
		ssize_t r;

		if (fstatat(dir, names.v[i], &st, AT_SYMLINK_NOFOLLOW))
			die("%s: %s", path, strerror(errno));
		if (!strcmp(path, LP_STATE_DIR)) {
			free(path);
			continue;
		}
		/* Made for the engine's state, and nobody's loss. */
		if (!strcmp(path, "/var") || !strcmp(path, "/var/lib")) {
			describe(b, openat(dir, names.v[i],
					   O_RDONLY | O_DIRECTORY), path);
			free(path);
			continue;
		}
		lp_buf_fmt(b, "%s %o", path, st.st_mode);
		if (S_ISDIR(st.st_mode)) {
			lp_buf_str(b, "\n");
			describe(b, openat(dir, names.v[i],
					   O_RDONLY | O_DIRECTORY), path);
		} else if (S_ISLNK(st.st_mode)) {
			r = readlinkat(dir, names.v[i], text, sizeof(text));
			lp_buf_fmt(b, " -> %.*s\n", (int)r, text);
		} else {
			int fd = openat(dir, names.v[i], O_RDONLY);
			unsigned char sum[LP_SHA_LEN];
			char hex[LP_SHA_HEX];
			struct lp_sha h;

			lp_sha_begin(&h);
			while ((r = read(fd, text, sizeof(text))) > 0)
				lp_sha_add(&h, text, (size_t)r);
			lp_sha_end(&h, sum);
			close(fd);
			lp_hex(hex, sum, LP_SHA_LEN);
			lp_buf_fmt(b, " %d names, %lld %s\n",
				   (int)st.st_nlink,
				   strstr(path, ".cache") ||
						   strstr(path, "Desktop/") ?
					   0LL :
					   (long long)st.st_mtim.tv_sec,
				   hex);
		}
		free(path);
	}
	lp_strings_free(&names);
	closedir(d);
}

static void rows(struct lp_buf *b, const char *name)
{
	static const char *const tables[] = {
		"packages", "dependencies", "provides", "files",
		"applications", "previous", "leftovers", "transactions",
		"leftover_files",
	};
	char *path = lp_fmt("%s%s", g_work, name);
	sqlite3 *db;

	if (access(path, F_OK)) {
		free(path);
		return;
	}
	if (sqlite3_open_v2(path, &db, strcmp(name, LP_DB_COPY) ?
			    SQLITE_OPEN_READWRITE : SQLITE_OPEN_READONLY,
			    NULL))
		die("the database cannot be opened: %s", sqlite3_errmsg(db));
	free(path);
	for (size_t i = 0; i < LP_COUNT(tables); i++) {
		char q[128];
		sqlite3_stmt *st;
		int r;

		snprintf(q, sizeof(q), "SELECT * FROM %s ORDER BY 1, 2",
			 tables[i]);
		if (!strcmp(tables[i], "leftovers"))
			strcpy(q, "SELECT * FROM leftovers ORDER BY 1");
		if (sqlite3_prepare_v2(db, q, -1, &st, NULL)) {
			/* A database without tables is an empty one. */
			lp_buf_str(b, "");
			continue;
		}
		while ((r = sqlite3_step(st)) == SQLITE_ROW) {
			lp_buf_str(b, tables[i]);
			for (int c = 0; c < sqlite3_column_count(st); c++) {
				const char *t = (const char *)
					sqlite3_column_text(st, c);

				lp_buf_fmt(b, "|%s", t ? t : "NULL");
			}
			lp_buf_str(b, "\n");
		}
		if (r != SQLITE_DONE)
			die("the database is damaged: %s", sqlite3_errmsg(db));
		sqlite3_finalize(st);
	}
	sqlite3_close(db);
}

static char *state(void)
{
	struct lp_buf b = { 0 };

	describe(&b, dir_of(g_work), "");
	rows(&b, LP_DB_FILE);
	if (b.failed || !b.p)
		die("no memory");
	return b.p;
}

/* Nothing but the database, the lists and the lock may be left. */
static const char *litter(void)
{
	static const char *const dirs[] = { LP_TXN_DIR, LP_PKG_CACHE,
					    LP_STATE_DIR };
	static char text[600];

	for (int i = 0; i < 3; i++) {
		char *path = lp_fmt("%s%s", g_work, dirs[i]);
		DIR *d = opendir(path);
		struct dirent *e;

		free(path);
		text[0] = '\0';
		while (d && (e = readdir(d)))
			if (strcmp(e->d_name, ".") &&
			    strcmp(e->d_name, "..") &&
			    (i < 2 || strstr(e->d_name, "tmp")))
				snprintf(text, sizeof(text), "%s/%s", dirs[i],
					 e->d_name);
		if (d)
			closedir(d);
		if (text[0])
			return text;
	}
	return NULL;
}

static char *whole(const char *name, unsigned mode, size_t *n)
{
	char *path = lp_fmt("%s%s", g_work, name), *data = NULL;
	int fd = open(path, O_RDONLY);
	struct stat st;

	*n = 0;
	if (fd >= 0) {
		if (fstat(fd, &st) || !(data = malloc((size_t)st.st_size + 1)) ||
		    read(fd, data, (size_t)st.st_size) != st.st_size)
			die("%s cannot be read", path);
		if ((st.st_mode & 07777) != mode)
			die("%s: mode %o", path, st.st_mode);
		*n = (size_t)st.st_size;
		close(fd);
	}
	free(path);
	return data;
}

/* What everybody reads has to be what root has: the head with its count of
 * changes, and every row.  Pages out of use may differ after an error, which
 * SQLite does not undo in them. */
static int published(void)
{
	size_t n, m;
	char *a = whole(LP_DB_FILE, 0600, &n), *b = whole(LP_DB_COPY, 0644, &m);
	int same = n == m && (!n || !memcmp(a, b, 100));
	struct lp_buf x = { 0 }, y = { 0 };

	if (same && n) {
		rows(&x, LP_DB_FILE);
		rows(&y, LP_DB_COPY);
		same = x.len == y.len && (!x.len || !memcmp(x.p, y.p, x.len));
	}
	lp_buf_free(&x);
	lp_buf_free(&y);
	free(a);
	free(b);
	return same;
}

/* --- somebody else at work ------------------------------------------------------- */

static void edit(int replace)
{
	static const struct timespec when[2] = { { 1700000002, 0 },
						 { 1700000002, 0 } };
	static const char more[] = "edited\n";
	char *path = lp_fmt("%s%s", g_work, g_edit ? g_edit : g_note);
	char text[4096];
	struct stat st;
	int fd;

	g_shared->did = 0;
	if (g_note) {
		fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0644);
		if (fd < 0 && errno == ENOENT)
			goto out;
	} else {
		ssize_t n;

		fd = open(path, O_RDWR | O_NOFOLLOW);
		if (fd < 0 && errno == ENOENT)
			goto out;
		if (fd >= 0 && replace) {
			n = read(fd, text, sizeof(text));
			fstat(fd, &st);
			close(fd);
			unlink(path);
			fd = open(path, O_RDWR | O_CREAT | O_EXCL, 0600);
			if (fd >= 0 && (fchmod(fd, st.st_mode & 07777) ||
					write(fd, text, (size_t)n) != n))
				die("%s: %s", path, strerror(errno));
		}
		lseek(fd, 0, SEEK_END);
	}
	if (fd < 0 || write(fd, more, sizeof(more) - 1) < 0 ||
	    futimens(fd, when))
		die("%s: %s", path, strerror(errno));
	close(fd);
	g_shared->did = 1;
out:
	free(path);
}

static void edit_now(int step)
{
	static int begun;
	char *txn = lp_fmt("%s" LP_TXN_DIR, g_work);
	DIR *d = begun ? NULL : opendir(txn);
	struct dirent *e;

	while (d && (e = readdir(d)))
		begun |= e->d_name[0] != '.';
	if (d)
		closedir(d);
	free(txn);
	if (step != g_edit_at)
		return;
	g_shared->early = !begun;
	edit(0);
}

/* --- the engine in a child ----------------------------------------------------------- */

static void quiet(void *data, const char *text)
{
	(void)data;
	g_shared->warnings++;
	if (getenv("CRASH_VERBOSE"))
		printf("  warning: %s\n", text);
}

static int plan(lp_ctx *lp, lp_plan **p)
{
	const char *const *ids = (const char *const *)g_args;
	struct lp_source src[8];

	for (size_t i = 0; i < g_nargs && i < 8; i++) {
		src[i].id = g_args[i];
		src[i].fd = strchr(g_args[i], '/') ?
				    open(g_args[i], O_RDONLY) : -1;
	}
	if (!strcmp(g_op, "install"))
		return lp_plan_install(lp, src, g_nargs, 0, p);
	if (!strcmp(g_op, "reinstall"))
		return lp_plan_install(lp, src, g_nargs, LP_REINSTALL, p);
	if (!strcmp(g_op, "update"))
		return lp_plan_update(lp, ids, g_nargs, 0, p);
	if (!strcmp(g_op, "remove"))
		return lp_plan_remove(lp, ids, g_nargs, 0, p);
	if (!strcmp(g_op, "keep"))
		return lp_plan_remove(lp, ids, g_nargs, LP_KEEP_DEPENDENCIES,
				      p);
	if (!strcmp(g_op, "rollback"))
		return lp_plan_rollback(lp, ids[0], p);
	if (!strcmp(g_op, "autoremove"))
		return lp_plan_autoremove(lp, p);
	die("what is %s?", g_op);
}

/*
 * Run the operation, or recovery, in a child with a crash or an error at a
 * step (0: none).  Returns 0, 1 for an error reported, or CRASHED.
 */
static int engine(int recover, int crash_at, int fail_at, int err, int sticky)
{
	struct lp_options opt = {
		.root = g_work, .warn = quiet,
		.tools = { "/bin/true", "/bin/true" },
	};
	lp_plan *p = NULL;
	lp_ctx *lp;
	pid_t pid;
	int st, r;

	fflush(stdout);
	g_shared->err[0] = '\0';
	if (!recover)
		g_shared->warnings = 0;
	pid = fork();
	if (pid < 0)
		die("fork: %s", strerror(errno));
	if (pid) {
		if (waitpid(pid, &st, 0) != pid || !WIFEXITED(st))
			die("the engine was killed by signal %d (%s %d)",
			    WTERMSIG(st), recover ? "recovery" : g_op,
			    crash_at + fail_at);
		r = WEXITSTATUS(st);
		if (r != 0 && r != 1 && r != CRASHED)
			die("the engine ended with %d (%s, step %d)", r,
			    recover ? "recovery" : g_op, crash_at + fail_at);
		return r;
	}
	lp_test_crash_at = crash_at;
	lp_test_fail_at = fail_at;
	lp_test_fail_errno = err;
	lp_test_fail_sticky = sticky;
	if (!recover && g_edit_at)
		lp_test_hook = edit_now;
	r = lp_open(&opt, &lp);
	if (!r)
		r = recover ? lp_recover(lp, NULL) : plan(lp, &p);
	if (!r && !recover)
		r = lp_execute(lp, p, NULL, NULL);
	if (r) {
		snprintf(g_shared->err, sizeof(g_shared->err), "%s",
			 lp ? lp_errmsg(lp) : "");
		if (!g_shared->err[0]) {
			printf("an error without a text (%d)\n", r);
			fflush(stdout);
			_exit(77);
		}
	}
	g_shared->steps = lp_test_steps;
	lp_plan_free(p);
	lp_close(lp);
	fflush(stdout);
	_exit(r != 0);
}

/* --- comparing -------------------------------------------------------------------------- */

static char *g_old, *g_new;

static void show_difference(const char *want, const char *got)
{
	const char *names[] = { "want", "got" }, *text[] = { want, got };
	char cmd[9000];

	for (int i = 0; i < 2; i++) {
		char *path = lp_fmt("%s.%s", g_work, names[i]);
		FILE *f = fopen(path, "w");

		if (f) {
			fputs(text[i], f);
			fclose(f);
		}
		free(path);
	}
	fflush(stdout);
	snprintf(cmd, sizeof(cmd), "diff '%s.want' '%s.got' | cut -c1-300 | "
		 "head -20", g_work, g_work);
	if (system(cmd))
		printf("no diff\n");
}

/* The state without what is made after a commit. */
static char *core(const char *s)
{
	char *r = malloc(strlen(s) + 1), *p = r;

	while (r && *s) {
		size_t n = strcspn(s, "\n");

		n += s[n] == '\n';
		if (strncmp(s, "/root/Desktop/", 14) &&
		    strncmp(s, "/usr/share/applications/mimeinfo.cache", 38)) {
			memcpy(p, s, n);
			p += n;
		}
		s += n;
	}
	if (!r)
		die("no memory");
	*p = '\0';
	return r;
}

static int same_core(const char *a, const char *b)
{
	char *x = core(a), *y = core(b);
	int r = !strcmp(x, y);

	free(x);
	free(y);
	return r;
}

/* which: 1 the old one will do, 2 the new one, 3 both; with 4 added, trouble
 * after the commit was possible. */
static int must_be(int which, const char *what, int n, int m)
{
	const char *left = litter();
	char *now = state();
	int is = !strcmp(now, g_old) ? 1 : !strcmp(now, g_new) ? 2 : 0;

	if (!is && (which & 4) && g_shared->warnings && same_core(now, g_new))
		is = 2;

	if (left || !(is & which) || !published()) {
		printf("%s, step %d, %d: ", what, n, m);
		if (left)
			printf("left over: %s\n", left);
		else if (is & which)
			printf("the copy for everybody is another one\n");
		else
			printf("%s\n", is == 1 ? "the old state" :
				      is == 2 ? "the new state" :
						"neither old nor new");
		if (!is)
			show_difference(which & 1 ? g_old : g_new, now);
		if (g_shared->err[0])
			printf("message: %s\n", g_shared->err);
		exit(1);
	}
	free(now);
	return is;
}

static void recover(const char *what, int n, int m)
{
	if (engine(1, 0, 0, 0, 0))
		die("%s, step %d, %d: recovery failed: %s", what, n, m,
		    g_shared->err);
}

/* Every step with somebody's change after it (a crash) or at it. */
static int edited(int late, int part, int parts, int steps, int *olds,
		  int *news)
{
	char *plain[2] = { g_old, g_new }, *with[2], *early;
	int checks = 0, r, stays;

	edit(0);
	stays = g_shared->did;	/* the new system has the file, too */
	with[1] = state();
	copy_tree(g_template, g_work);
	edit(0);
	if (!g_shared->did)
		die("nothing to edit");
	with[0] = state();
	/* Before the engine looks it is no surprise to it: a file that is
	 * kept, or a reason to refuse. */
	engine(0, 0, 0, 0, 0);
	early = state();
	for (int n = part; n <= steps; n += parts) {
		int which = 3;

		copy_tree(g_template, g_work);
		g_shared->did = g_shared->early = 0;
		if (late) {
			g_edit_at = n;
			r = engine(0, 0, 0, 0, 0);
			g_edit_at = 0;
			if (r && !g_shared->early &&
			    !strstr(g_shared->err, "changed just now"))
				die("late, step %d: %s", n, g_shared->err);
			which = r ? 1 : 2;
		} else {
			r = engine(0, n, 0, 0, 0);
			if (r != CRASHED)
				die("step %d was not reached (%d)", n, r);
			edit(n & 1);
		}
		g_old = g_shared->did ? with[0] : plain[0];
		g_new = !g_shared->did ? plain[1] :
			late && g_shared->early ? early : with[1];
		if (!late)
			recover("edited", n, 0);
		/* What was edited must not be gone. */
		if (g_shared->did && !stays && !g_shared->early)
			which &= 1;
		r = must_be(which, late ? "late" : "edited", n, 0);
		*olds += r == 1;
		*news += r == 2;
		checks++;
	}
	return checks;
}

int main(int argc, char **argv)
{
	int part, parts, steps, r, checks = 0, olds = 0, news = 0;
	const char *mode, *memory = getenv("CRASH_MEMORY");
	int all = getenv("LIKEPKG_TEST_ALL") != NULL;
	int jump = getenv("CRASH_JUMP") ? atoi(getenv("CRASH_JUMP")) : 1;

	setvbuf(stdout, NULL, _IOLBF, 0);
	if (argc < 6 || sscanf(argv[4], "%d/%d", &part, &parts) != 2)
		die("usage: crash MODE TEMPLATE WORK PART/PARTS OP ARG...");
	mode = argv[1];
	g_template = argv[2];
	g_work = argv[3];
	g_op = argv[5];
	g_args = argv + 6;
	g_nargs = (size_t)argc - 6;
	snprintf(g_saved, sizeof(g_saved), "%s.saved", g_work);
	g_edit = getenv("CRASH_EDIT");
	g_note = getenv("CRASH_NOTE");
	setenv("SOURCE_DATE_EPOCH", "1700000001", 1);
	g_shared = mmap(NULL, sizeof(*g_shared), PROT_READ | PROT_WRITE,
			MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (g_shared == MAP_FAILED)
		die("mmap: %s", strerror(errno));

	if (memory && mount("none", memory, "tmpfs", 0, "mode=755"))
		die("mount %s: %s", memory, strerror(errno));
	mkdir(g_work, 0755);
	/* Directories of the tree on a file system of their own */
	g_mounts = getenv("CRASH_MOUNT");
	for (char *m = g_mounts ? strdup(g_mounts) : NULL, *s; m && *m; m = s) {
		char *path;

		s = m + strcspn(m, ":");
		if (*s)
			*s++ = '\0';
		path = lp_fmt("%s%s", g_work, m);
		for (char *c = path + strlen(g_work) + 1; c; ) {
			c = strchr(c, '/');
			if (c)
				*c = '\0';
			mkdir(path, 0755);
			if (c)
				*c++ = '/';
		}
		if (mount("none", path, "tmpfs", 0, "mode=755"))
			die("mount %s: %s", path, strerror(errno));
		free(path);
	}

	copy_tree(g_template, g_work);
	g_old = state();
	r = engine(0, 0, 0, 0, 0);
	if (r)
		die("%s fails by itself: %s", g_op, g_shared->err);
	steps = g_shared->steps;
	g_new = state();
	if (!strcmp(g_old, g_new))
		die("%s changes nothing", g_op);
	must_be(2, "undisturbed", 0, 0);
	recover("undisturbed", 0, 0);
	must_be(2, "recovery after success", 0, 0);

	if (!strcmp(mode, "edited") || !strcmp(mode, "late")) {
		checks = edited(!strcmp(mode, "late"), part, parts, steps,
				&olds, &news);
		steps = 0;
	}
	for (int n = part; n <= steps; n += parts) {
		if (!strcmp(mode, "error")) {
			static const int errs[] = { ENOSPC, EIO };

			for (int e = 0; e < 2; e++) {
				if (!all && e != (n & 1))
					continue;
				copy_tree(g_template, g_work);
				r = engine(0, 0, n, errs[e], 0);
				if (r == CRASHED)
					die("a crash without a reason");
				if (r) {
					must_be(1, "one error", n, errs[e]);
				} else {
					recover("one error", n, errs[e]);
					must_be(6, "one error, success", n,
						errs[e]);
				}
				checks++;
			}
			if (!all && n % 3)
				continue;
			copy_tree(g_template, g_work);
			r = engine(0, 0, n, ENOSPC, 1);
			recover("nothing works any more", n, 0);
			/* Success said has to stay true. */
			must_be(r ? 7 : 6, "nothing works any more", n, 0);
			checks++;
			continue;
		}
		copy_tree(g_template, g_work);
		r = engine(0, n, 0, 0, 0);
		if (r != CRASHED)
			die("step %d was not reached (%d)", n, r);
		if (!strcmp(mode, "crash")) {
			recover("crash", n, 0);
			r = must_be(3, "crash", n, 0);
			olds += r == 1;
			news += r == 2;
			checks++;
			continue;
		}
		copy_tree(g_work, g_saved);
		for (int m = jump > 1 ? n % jump + 1 : 1;; m += jump) {
			if (m > 1)
				copy_tree(g_saved, g_work);
			r = engine(1, m, 0, 0, 0);
			if (r == 1)
				die("again, step %d, %d: %s", n, m,
				    g_shared->err);
			if (r == CRASHED)
				recover("again", n, m);
			must_be(3, "again", n, m);
			checks++;
			if (r != CRASHED)
				break;
			/* An error in recovery is no reason to lose more. */
			copy_tree(g_saved, g_work);
			engine(1, 0, m, EIO, 0);
			recover("error in recovery", n, m);
			must_be(7, "error in recovery", n, m);
			checks++;
		}
	}
	printf("%s %s: %d steps, %d checks", mode, g_op, steps, checks);
	if (olds + news)
		printf(" (%d old, %d new)", olds, news);
	putchar('\n');
	clear(dir_of(g_work));
	return 0;
}

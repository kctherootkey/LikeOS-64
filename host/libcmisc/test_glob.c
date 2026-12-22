/*
 * Host unit test for glob() in the C library (user/lib/libc/src/string/
 * glob.c): GLOB_TILDE and GLOB_TILDE_CHECK; a missing directory; sorting;
 * wildcards in directory components; GLOB_MARK, GLOB_ONLYDIR, GLOB_APPEND,
 * GLOB_DOOFFS, GLOB_NOSORT, GLOB_PERIOD, GLOB_ERR and errfunc; escapes and
 * GLOB_NOESCAPE.  Built with the build machine's
 * compiler and sanitizers.  glob.c is compiled against the C library's own
 * <glob.h> (alone in an include directory of its own) and the build
 * machine's other headers; the functions are renamed lk_glob/lk_globfree on
 * the command line so they do not meet the build machine's own.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <glob.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int failed, passed;

#define CHECK(name, cond)                                               \
	do {                                                            \
		if (cond) {                                             \
			passed++;                                       \
		} else {                                                \
			failed++;                                       \
			printf("FAIL %s (line %d)\n", name, __LINE__); \
		}                                                       \
	} while (0)

static int one_path(int r, glob_t *g, const char *want)
{
	return r == 0 && g->gl_pathc == 1 && strcmp(g->gl_pathv[0], want) == 0 &&
	       g->gl_pathv[1] == NULL;
}

static int errfunc_calls;

static int count_errors(const char *path, int err)
{
	(void)path;
	(void)err;
	errfunc_calls++;
	return 0;
}

static int stop_on_error(const char *path, int err)
{
	(void)path;
	(void)err;
	errfunc_calls++;
	return 1;
}

/* gl_pathv from gl_offs on: exactly the names given, then NULL. */
static int paths_are(int r, glob_t *g, size_t n, const char *const *want)
{
	if (r != 0 || g->gl_pathc != n)
		return 0;
	for (size_t i = 0; i < n; i++)
		if (!g->gl_pathv[g->gl_offs + i] ||
		    strcmp(g->gl_pathv[g->gl_offs + i], want[i]) != 0)
			return 0;
	return g->gl_pathv[g->gl_offs + n] == NULL;
}

static void touch(const char *dir, const char *name)
{
	char p[1024];
	FILE *f;

	snprintf(p, sizeof(p), "%s/%s", dir, name);
	f = fopen(p, "w");
	if (f)
		fclose(f);
}

/* Everything but the tilde: run in a scratch directory of its own, with
 * relative patterns, so the expected names are short. */
static void test_patterns(const char *base)
{
	char top[600], cwd[1024];
	glob_t g;
	int r;

	snprintf(top, sizeof(top), "%s/globpat.%d", base, (int)getpid());
	if (mkdir(top, 0700) != 0 || !getcwd(cwd, sizeof(cwd)) ||
	    chdir(top) != 0) {
		perror("glob scratch");
		failed++;
		return;
	}
	/* d1/{b.c,a.c,c.h,.hid.c,sub/x.c}  d2/{z.c,lit*name}  d3 (empty)
	 * file.c  dlink -> d2  a\b (a name with a backslash)
	 * Created out of order, so readdir order is not sorted order. */
	mkdir("d2", 0700);
	mkdir("d1", 0700);
	mkdir("d3", 0700);
	mkdir("d1/sub", 0700);
	touch("d1", "b.c");
	touch("d1", "c.h");
	touch("d1", "a.c");
	touch("d1", ".hid.c");
	touch("d1/sub", "x.c");
	touch("d2", "z.c");
	touch("d2", "lit*name");
	touch(".", "file.c");
	touch(".", "a\\b");
	if (symlink("d2", "dlink") != 0)
		perror("symlink");

	/* A directory that is not there: no match, not an error. */
	r = glob("nosuchdir/*", 0, NULL, &g);
	CHECK("missing directory: GLOB_NOMATCH", r == GLOB_NOMATCH);
	errfunc_calls = 0;
	r = glob("nosuchdir/*", 0, count_errors, &g);
	CHECK("missing directory: errfunc told, still GLOB_NOMATCH",
	      r == GLOB_NOMATCH && errfunc_calls == 1);
	errfunc_calls = 0;
	r = glob("nosuchdir/*", 0, stop_on_error, &g);
	CHECK("missing directory: errfunc non-zero is GLOB_ABORTED",
	      r == GLOB_ABORTED && errfunc_calls == 1);
	r = glob("nosuchdir/*", GLOB_ERR, NULL, &g);
	CHECK("missing directory with GLOB_ERR: GLOB_ABORTED",
	      r == GLOB_ABORTED);
	/* A file where a directory is expected is never an error. */
	r = glob("file.c/*", GLOB_ERR, NULL, &g);
	CHECK("a file as a directory: GLOB_NOMATCH even with GLOB_ERR",
	      r == GLOB_NOMATCH);
	r = glob("nosuchdir/*", GLOB_NOCHECK, NULL, &g);
	{
		static const char *const w[] = { "nosuchdir/*" };

		CHECK("missing directory, GLOB_NOCHECK: the pattern",
		      paths_are(r, &g, 1, w));
	}
	if (r == 0)
		globfree(&g);

	/* Sorted, hidden names left out. */
	r = glob("d1/*.c", 0, NULL, &g);
	{
		static const char *const w[] = { "d1/a.c", "d1/b.c" };

		CHECK("results sorted, dot files not matched by *",
		      paths_are(r, &g, 2, w));
	}
	if (r == 0)
		globfree(&g);
	r = glob("d1/*", GLOB_NOSORT, NULL, &g);
	{
		int seen = 0;

		for (size_t i = 0; r == 0 && i < g.gl_pathc; i++)
			if (!strcmp(g.gl_pathv[i], "d1/a.c") ||
			    !strcmp(g.gl_pathv[i], "d1/b.c") ||
			    !strcmp(g.gl_pathv[i], "d1/c.h") ||
			    !strcmp(g.gl_pathv[i], "d1/sub"))
				seen++;
		CHECK("GLOB_NOSORT: the same names", r == 0 &&
						       g.gl_pathc == 4 &&
						       seen == 4);
	}
	if (r == 0)
		globfree(&g);
	r = glob("d1/.*.c", 0, NULL, &g);
	{
		static const char *const w[] = { "d1/.hid.c" };

		CHECK("a leading dot in the pattern matches dot files",
		      paths_are(r, &g, 1, w));
	}
	if (r == 0)
		globfree(&g);
	r = glob("d1/*.c", GLOB_PERIOD, NULL, &g);
	{
		static const char *const w[] = { "d1/.hid.c", "d1/a.c",
						 "d1/b.c" };

		CHECK("GLOB_PERIOD: * matches dot files too",
		      paths_are(r, &g, 3, w));
	}
	if (r == 0)
		globfree(&g);

	/* Wildcards in directory components. */
	r = glob("d*/*.c", 0, NULL, &g);
	{
		static const char *const w[] = { "d1/a.c", "d1/b.c",
						 "d2/z.c", "dlink/z.c" };

		CHECK("wildcard in a directory component (a link followed)",
		      paths_are(r, &g, 4, w));
	}
	if (r == 0)
		globfree(&g);
	r = glob("?1/s*/*.c", 0, NULL, &g);
	{
		static const char *const w[] = { "d1/sub/x.c" };

		CHECK("wildcards in two directory components",
		      paths_are(r, &g, 1, w));
	}
	if (r == 0)
		globfree(&g);
	r = glob("d[12]/sub/x.c", 0, NULL, &g);
	{
		static const char *const w[] = { "d1/sub/x.c" };

		CHECK("literal components after a wildcard one are looked up",
		      paths_are(r, &g, 1, w));
	}
	if (r == 0)
		globfree(&g);
	r = glob("*/nothere", 0, NULL, &g);
	CHECK("literal last component that exists nowhere: GLOB_NOMATCH",
	      r == GLOB_NOMATCH);
	r = glob("*.c/*", 0, NULL, &g);
	CHECK("a wildcard directory component matches only directories",
	      r == GLOB_NOMATCH);
	{
		char pat[1024];
		static const char *const w[] = { "d1/sub/x.c" };

		snprintf(pat, sizeof(pat), "%s/d1/*/x.c", top);
		r = glob(pat, 0, NULL, &g);
		CHECK("absolute pattern",
		      r == 0 && g.gl_pathc == 1 &&
			      strlen(g.gl_pathv[0]) > strlen(top) &&
			      !strcmp(g.gl_pathv[0] + strlen(top) + 1, w[0]));
		if (r == 0)
			globfree(&g);
	}

	/* GLOB_MARK, GLOB_ONLYDIR, a trailing slash. */
	r = glob("d1/*", GLOB_MARK, NULL, &g);
	{
		static const char *const w[] = { "d1/a.c", "d1/b.c", "d1/c.h",
						 "d1/sub/" };

		CHECK("GLOB_MARK: a slash after each directory",
		      paths_are(r, &g, 4, w));
	}
	if (r == 0)
		globfree(&g);
	r = glob("d1", GLOB_MARK, NULL, &g);
	{
		static const char *const w[] = { "d1/" };

		CHECK("GLOB_MARK on a pattern without wildcards",
		      paths_are(r, &g, 1, w));
	}
	if (r == 0)
		globfree(&g);
	r = glob("*", GLOB_ONLYDIR, NULL, &g);
	{
		static const char *const w[] = { "d1", "d2", "d3", "dlink" };

		CHECK("GLOB_ONLYDIR: directories (and links to them) only",
		      paths_are(r, &g, 4, w));
	}
	if (r == 0)
		globfree(&g);
	r = glob("file.c", GLOB_ONLYDIR, NULL, &g);
	CHECK("GLOB_ONLYDIR: a file named literally is no match",
	      r == GLOB_NOMATCH);
	r = glob("d*/", 0, NULL, &g);
	{
		static const char *const w[] = { "d1/", "d2/", "d3/",
						 "dlink/" };

		CHECK("a trailing slash: directories, marked",
		      paths_are(r, &g, 4, w));
	}
	if (r == 0)
		globfree(&g);

	/* GLOB_APPEND and GLOB_DOOFFS. */
	g.gl_offs = 2;
	r = glob("d1/*.h", GLOB_DOOFFS, NULL, &g);
	{
		static const char *const w[] = { "d1/c.h" };

		CHECK("GLOB_DOOFFS: empty slots first",
		      paths_are(r, &g, 1, w) && g.gl_offs == 2 &&
			      g.gl_pathv[0] == NULL && g.gl_pathv[1] == NULL);
	}
	if (r == 0) {
		r = glob("d2/*.c", GLOB_DOOFFS | GLOB_APPEND, NULL, &g);
		{
			static const char *const w[] = { "d1/c.h", "d2/z.c" };

			CHECK("GLOB_APPEND after GLOB_DOOFFS",
			      paths_are(r, &g, 2, w) &&
				      g.gl_pathv[0] == NULL &&
				      g.gl_pathv[1] == NULL);
		}
		r = glob("nosuch*", GLOB_DOOFFS | GLOB_APPEND, NULL, &g);
		CHECK("GLOB_APPEND with no match keeps the earlier names",
		      r == GLOB_NOMATCH && g.gl_pathc == 2 &&
			      !strcmp(g.gl_pathv[3], "d2/z.c"));
		globfree(&g);
	}
	r = glob("d2/*", 0, NULL, &g);
	if (r == 0) {
		r = glob("d1/*.c", GLOB_APPEND, NULL, &g);
		{
			/* Each call's names sorted, the second after the
			 * first's. */
			static const char *const w[] = { "d2/lit*name",
							 "d2/z.c", "d1/a.c",
							 "d1/b.c" };

			CHECK("GLOB_APPEND: sorted per call, appended",
			      paths_are(r, &g, 4, w));
		}
		globfree(&g);
	} else {
		CHECK("glob d2/*", 0);
	}

	/* Escapes. */
	r = glob("d2/lit\\*name", 0, NULL, &g);
	{
		static const char *const w[] = { "d2/lit*name" };

		CHECK("an escaped * is literal", paths_are(r, &g, 1, w));
	}
	if (r == 0)
		globfree(&g);
	r = glob("a\\\\b", 0, NULL, &g);
	{
		static const char *const w[] = { "a\\b" };

		CHECK("an escaped backslash in a literal pattern",
		      paths_are(r, &g, 1, w));
	}
	if (r == 0)
		globfree(&g);
	r = glob("a\\b", GLOB_NOESCAPE, NULL, &g);
	{
		static const char *const w[] = { "a\\b" };

		CHECK("GLOB_NOESCAPE: a backslash is an ordinary character",
		      paths_are(r, &g, 1, w));
	}
	if (r == 0)
		globfree(&g);
	r = glob("", 0, NULL, &g);
	CHECK("empty pattern: GLOB_NOMATCH", r == GLOB_NOMATCH);

	unlink("d1/sub/x.c");
	rmdir("d1/sub");
	unlink("d1/a.c");
	unlink("d1/b.c");
	unlink("d1/c.h");
	unlink("d1/.hid.c");
	unlink("d2/z.c");
	unlink("d2/lit*name");
	unlink("file.c");
	unlink("a\\b");
	unlink("dlink");
	rmdir("d1");
	rmdir("d2");
	rmdir("d3");
	if (chdir(cwd) != 0)
		perror("chdir back");
	rmdir(top);
}

int main(void)
{
	const char *tmp = getenv("TMPDIR");
	char home[512], file[600], pat[600], other[600];
	glob_t g;
	int r;

	snprintf(home, sizeof(home), "%s/globhome.%d", tmp ? tmp : "/tmp",
		 (int)getpid());
	if (mkdir(home, 0700) != 0) {
		perror("mkdir");
		return 1;
	}
	snprintf(file, sizeof(file), "%s/tilde_a.txt", home);
	fclose(fopen(file, "w"));
	setenv("HOME", home, 1);

	r = glob("~/tilde_*.txt", GLOB_TILDE, NULL, &g);
	CHECK("~/pattern with wildcards", one_path(r, &g, file));
	if (r == 0)
		globfree(&g);

	r = glob("~/tilde_a.txt", GLOB_TILDE, NULL, &g);
	CHECK("~/name without wildcards", one_path(r, &g, file));
	if (r == 0)
		globfree(&g);

	r = glob("~", GLOB_TILDE, NULL, &g);
	CHECK("~ alone is $HOME", one_path(r, &g, home));
	if (r == 0)
		globfree(&g);

	/* Without the flag ~ is an ordinary name: a directory "~" in the
	 * current one. */
	{
		char cwd[512], lit[600];

		if (!getcwd(cwd, sizeof(cwd)) || chdir(home) != 0 ||
		    mkdir("~", 0700) != 0) {
			perror("literal ~");
			return 1;
		}
		fclose(fopen("~/tilde_lit.txt", "w"));
		r = glob("~/tilde_*.txt", 0, NULL, &g);
		CHECK("without GLOB_TILDE ~ is literal",
		      one_path(r, &g, "~/tilde_lit.txt"));
		if (r == 0)
			globfree(&g);
		snprintf(lit, sizeof(lit), "%s/~/tilde_lit.txt", home);
		unlink(lit);
		snprintf(lit, sizeof(lit), "%s/~", home);
		rmdir(lit);
		if (chdir(cwd) != 0)
			return 1;
	}

	r = glob("~/tilde_*.txt", GLOB_TILDE_CHECK, NULL, &g);
	CHECK("GLOB_TILDE_CHECK expands too", one_path(r, &g, file));
	if (r == 0)
		globfree(&g);

	snprintf(pat, sizeof(pat), "~nosuchuser%d/x", (int)getpid());
	r = glob(pat, GLOB_TILDE_CHECK, NULL, &g);
	CHECK("unknown user, GLOB_TILDE_CHECK: GLOB_NOMATCH", r == GLOB_NOMATCH);
	r = glob(pat, GLOB_TILDE, NULL, &g);
	CHECK("unknown user, GLOB_TILDE: pattern kept, no match",
	      r == GLOB_NOMATCH);
	r = glob(pat, GLOB_TILDE | GLOB_NOCHECK, NULL, &g);
	CHECK("unknown user, GLOB_NOCHECK: the pattern itself",
	      one_path(r, &g, pat));
	if (r == 0)
		globfree(&g);

	/* GLOB_NOCHECK hands back the pattern as written, not expanded. */
	r = glob("~/none_*.txt", GLOB_TILDE | GLOB_NOCHECK, NULL, &g);
	CHECK("no match, GLOB_NOCHECK: the unexpanded pattern",
	      one_path(r, &g, "~/none_*.txt"));
	if (r == 0)
		globfree(&g);

	/* Without $HOME: the password entry of the caller. */
	unsetenv("HOME");
	{
		struct passwd *pw = getpwuid(getuid());
		struct stat st;

		if (pw && stat(pw->pw_dir, &st) == 0) {
			r = glob("~", GLOB_TILDE, NULL, &g);
			CHECK("~ without $HOME is the password entry's",
			      one_path(r, &g, pw->pw_dir));
			if (r == 0)
				globfree(&g);
			snprintf(other, sizeof(other), "~%s", pw->pw_name);
			r = glob(other, GLOB_TILDE, NULL, &g);
			CHECK("~user is that user's home",
			      one_path(r, &g, pw->pw_dir));
			if (r == 0)
				globfree(&g);
		}
	}

	/* A user name too long for any entry. */
	memset(pat, 'u', 400);
	pat[0] = '~';
	strcpy(pat + 400, "/x");
	r = glob(pat, GLOB_TILDE_CHECK, NULL, &g);
	CHECK("an over-long user name is unknown", r == GLOB_NOMATCH);

	/* An expansion that does not fit. */
	{
		static char big[5000];

		memset(big, 'h', sizeof(big) - 1);
		big[0] = '/';
		setenv("HOME", big, 1);
		r = glob("~/x", GLOB_TILDE, NULL, &g);
		CHECK("an expansion that does not fit: GLOB_NOSPACE",
		      r == GLOB_NOSPACE);
	}

	unlink(file);
	rmdir(home);
	test_patterns(tmp ? tmp : "/tmp");
	printf("glob: %d passed, %d failed\n", passed, failed);
	return failed ? 1 : 0;
}

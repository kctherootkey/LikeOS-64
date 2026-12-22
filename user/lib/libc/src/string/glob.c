/*
 * glob.c - pathname pattern matching
 *
 * The pattern is taken one component at a time.  A component without
 * wildcards is appended to every name found so far as it is (with its
 * backslash escapes removed); one with wildcards is matched with fnmatch()
 * against the entries of each of those directories.  Every component but
 * the last has to name a directory.  The names found by one call are
 * sorted unless GLOB_NOSORT, and appended after the caller's with
 * GLOB_APPEND; GLOB_DOOFFS keeps gl_offs empty slots at the start of
 * gl_pathv.  A leading ~ or ~user is expanded with GLOB_TILDE /
 * GLOB_TILDE_CHECK.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <glob.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <sys/stat.h>
#include <errno.h>
#include <fnmatch.h>
#include <pwd.h>
#include <unistd.h>

typedef int (*glob_errfunc_t)(const char *epath, int eerrno);

/* A growable list of names. */
struct glob_list {
	char **v;
	size_t n, cap;
};

static int list_add(struct glob_list *l, char *s)
{
	if (!s)
		return -1;
	if (l->n == l->cap) {
		size_t cap = l->cap ? l->cap * 2 : 16;
		char **v = realloc(l->v, cap * sizeof(*v));

		if (!v) {
			free(s);
			return -1;
		}
		l->v = v;
		l->cap = cap;
	}
	l->v[l->n++] = s;
	return 0;
}

static void list_free(struct glob_list *l)
{
	for (size_t i = 0; i < l->n; i++)
		free(l->v[i]);
	free(l->v);
	l->v = NULL;
	l->n = l->cap = 0;
}

/* Whether `s' (n bytes) has a wildcard: *, ?, or a [ with a ] after it.
 * A backslash quotes the next character unless GLOB_NOESCAPE. */
static int has_magic(const char *s, size_t n, int flags)
{
	for (size_t i = 0; i < n; i++) {
		if (s[i] == '\\' && !(flags & GLOB_NOESCAPE)) {
			i++;
			continue;
		}
		if (s[i] == '*' || s[i] == '?')
			return 1;
		if (s[i] == '[' && memchr(s + i + 1, ']', n - i - 1))
			return 1;
	}
	return 0;
}

/* `dir' joined with the n bytes of `name', with the backslash escapes of
 * a literal component removed when `unescape'. */
static char *path_join(const char *dir, const char *name, size_t n,
		       int unescape)
{
	size_t dl = strlen(dir);
	int sep = dl > 0 && dir[dl - 1] != '/';
	char *p = malloc(dl + (size_t)sep + n + 1);
	size_t k;

	if (!p)
		return NULL;
	memcpy(p, dir, dl);
	k = dl;
	if (sep)
		p[k++] = '/';
	for (size_t i = 0; i < n; i++) {
		if (unescape && name[i] == '\\' && i + 1 < n)
			i++;
		p[k++] = name[i];
	}
	p[k] = '\0';
	return p;
}

static int is_dir(const char *path)
{
	struct stat st;

	return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

/* A directory entry, as a directory (following a symbolic link) or not. */
static int entry_is_dir(const struct dirent *ent, const char *path)
{
#ifdef DT_DIR
	if (ent->d_type == DT_DIR)
		return 1;
	if (ent->d_type != DT_UNKNOWN && ent->d_type != DT_LNK)
		return 0;
#else
	(void)ent;
#endif
	return is_dir(path);
}

/* Match one wildcard component (n bytes of `pat') against the entries of
 * directory `dir' ("" is the current one) and add the names found to
 * `out'.  `want_dir': only directories.  0, or a GLOB_* error. */
static int match_dir(const char *dir, const char *pat, size_t n, int flags,
		     glob_errfunc_t errfunc, int want_dir,
		     struct glob_list *out)
{
	const char *open_as = dir[0] ? dir : ".";
	int fnflags = (flags & GLOB_NOESCAPE) ? FNM_NOESCAPE : 0;
	char *cpat = malloc(n + 1);
	struct dirent *ent;
	DIR *d;
	int ret = 0;

	if (!cpat)
		return GLOB_NOSPACE;
	memcpy(cpat, pat, n);
	cpat[n] = '\0';
	/* A leading dot is matched only by a dot, unless GLOB_PERIOD. */
	if (!(flags & GLOB_PERIOD))
		fnflags |= FNM_PERIOD;

	d = opendir(open_as);
	if (!d) {
		int e = errno;

		free(cpat);
		/* A directory that is not there (or not a directory) is no
		 * match; one the caller wants to hear about ends the call. */
		if (e != ENOTDIR &&
		    ((errfunc && errfunc(open_as, e) != 0) ||
		     (flags & GLOB_ERR)))
			return GLOB_ABORTED;
		return 0;
	}
	while ((ent = readdir(d)) != NULL) {
		const char *nm = ent->d_name;
		char *path;

		/* "." and ".." only for a component that starts with a dot. */
		if (nm[0] == '.' && (!nm[1] || (nm[1] == '.' && !nm[2])) &&
		    cpat[0] != '.')
			continue;
		if (fnmatch(cpat, nm, fnflags) != 0)
			continue;
		path = path_join(dir, nm, strlen(nm), 0);
		if (!path) {
			ret = GLOB_NOSPACE;
			break;
		}
		if (want_dir && !entry_is_dir(ent, path)) {
			free(path);
			continue;
		}
		if (list_add(out, path) != 0) {
			ret = GLOB_NOSPACE;
			break;
		}
	}
	closedir(d);
	free(cpat);
	return ret;
}

/* Expand `pattern' into `found'.  0, or a GLOB_* error. */
static int expand(const char *pattern, int flags, glob_errfunc_t errfunc,
		  struct glob_list *found)
{
	struct glob_list cur = { 0 }, next = { 0 };
	const char *p = pattern;
	size_t plen = strlen(pattern);
	int trailing_slash = plen > 0 && pattern[plen - 1] == '/';
	int last_magic = 0;
	int ret = 0;

	if (!*p)
		return 0;
	if (list_add(&cur, strdup(*p == '/' ? "/" : "")) != 0)
		return GLOB_NOSPACE;

	while (*p && cur.n) {
		const char *c, *e;
		size_t n;
		int last;

		while (*p == '/')
			p++;
		if (!*p)
			break;
		c = p;
		e = strchr(c, '/');
		if (!e)
			e = c + strlen(c);
		n = (size_t)(e - c);
		p = e;
		{
			const char *q = p;

			while (*q == '/')
				q++;
			last = *q == '\0';
		}

		last_magic = has_magic(c, n, flags);
		if (last_magic) {
			for (size_t i = 0; i < cur.n && !ret; i++)
				ret = match_dir(cur.v[i], c, n, flags, errfunc,
						!last || trailing_slash ||
							(flags & GLOB_ONLYDIR),
						&next);
		} else {
			for (size_t i = 0; i < cur.n && !ret; i++)
				if (list_add(&next,
					     path_join(cur.v[i], c, n,
						       !(flags &
							 GLOB_NOESCAPE))) != 0)
					ret = GLOB_NOSPACE;
		}
		list_free(&cur);
		cur = next;
		next.v = NULL;
		next.n = next.cap = 0;
		if (ret)
			break;
	}

	/* Names that came from a directory listing exist; one whose last
	 * component was literal has to be looked up (lstat: a dangling
	 * symbolic link is a name too). */
	for (size_t i = 0; i < cur.n && !ret; i++) {
		struct stat st;
		char *s = cur.v[i];
		int dir;

		cur.v[i] = NULL;
		if (!last_magic && lstat(s, &st) != 0) {
			free(s);
			continue;
		}
		dir = (trailing_slash || (flags & (GLOB_MARK | GLOB_ONLYDIR))) ?
			      is_dir(s) :
			      0;
		if ((trailing_slash || (flags & GLOB_ONLYDIR)) && !dir) {
			free(s);
			continue;
		}
		if (dir && (trailing_slash || (flags & GLOB_MARK)) &&
		    s[strlen(s) - 1] != '/') {
			size_t l = strlen(s);
			char *m = realloc(s, l + 2);

			if (!m) {
				free(s);
				ret = GLOB_NOSPACE;
				break;
			}
			m[l] = '/';
			m[l + 1] = '\0';
			s = m;
		}
		if (list_add(found, s) != 0)
			ret = GLOB_NOSPACE;
	}
	list_free(&cur);
	return ret;
}

/* GLOB_TILDE: the pattern with a leading ~ or ~user replaced by that home
 * directory, in a buffer of the caller's.  Returns 1 if it was replaced, 0
 * if the pattern stays as it is, -1 for an unknown user, -2 if the result
 * does not fit. */
static int _glob_tilde(const char *pattern, char *buf, size_t bufsz)
{
	const char *rest = strchr(pattern, '/');
	const char *home = NULL;
	size_t namelen, homelen, restlen;

	if (pattern[0] != '~')
		return 0;
	if (!rest)
		rest = pattern + strlen(pattern);
	namelen = (size_t)(rest - pattern) - 1;
	if (namelen == 0) {
		home = getenv("HOME");
		if (!home || !*home) {
			struct passwd *pw = getpwuid(getuid());

			home = pw ? pw->pw_dir : NULL;
		}
	} else {
		char name[256];
		struct passwd *pw;

		if (namelen >= sizeof(name))
			return -1;
		memcpy(name, pattern + 1, namelen);
		name[namelen] = '\0';
		pw = getpwnam(name);
		home = pw ? pw->pw_dir : NULL;
	}
	if (!home)
		return -1;
	homelen = strlen(home);
	restlen = strlen(rest);
	if (homelen + restlen >= bufsz)
		return -2;
	memcpy(buf, home, homelen);
	memcpy(buf + homelen, rest, restlen + 1);
	return 1;
}

static int compare_names(const void *a, const void *b)
{
	return strcoll(*(char *const *)a, *(char *const *)b);
}

/* Append the names of `l' to gl_pathv (taking them over), keeping it
 * NULL-terminated after gl_offs leading empty slots. */
static int add_results(glob_t *pglob, struct glob_list *l)
{
	size_t used = pglob->gl_offs + pglob->gl_pathc;
	char **v;

	if (l->n > ((size_t)-1) / sizeof(char *) - used - 1)
		return GLOB_NOSPACE;
	v = realloc(pglob->gl_pathv, (used + l->n + 1) * sizeof(char *));
	if (!v)
		return GLOB_NOSPACE;
	if (!pglob->gl_pathv)
		for (size_t i = 0; i < pglob->gl_offs; i++)
			v[i] = NULL;
	pglob->gl_pathv = v;
	for (size_t i = 0; i < l->n; i++)
		v[used + i] = l->v[i];
	v[used + l->n] = NULL;
	pglob->gl_pathc += l->n;
	free(l->v);
	l->v = NULL;
	l->n = l->cap = 0;
	return 0;
}

int glob(const char *pattern, int flags,
	 int (*errfunc)(const char *epath, int eerrno), glob_t *pglob)
{
	struct glob_list found = { 0 };
	char expanded[4096];
	const char *pat = pattern;
	int ret;

	if (!pglob || !pattern)
		return GLOB_NOSPACE;

	if (!(flags & GLOB_APPEND)) {
		pglob->gl_pathc = 0;
		pglob->gl_pathv = NULL;
		if (!(flags & GLOB_DOOFFS))
			pglob->gl_offs = 0;
	} else if (!(flags & GLOB_DOOFFS) && !pglob->gl_pathv) {
		pglob->gl_offs = 0;
	}

	if (flags & (GLOB_TILDE | GLOB_TILDE_CHECK)) {
		int t = _glob_tilde(pattern, expanded, sizeof(expanded));

		if (t == 1)
			pat = expanded;
		else if (t == -2)
			return GLOB_NOSPACE;
		else if (t == -1 && (flags & GLOB_TILDE_CHECK))
			return GLOB_NOMATCH;
	}

	ret = expand(pat, flags, errfunc, &found);
	if (ret == 0 && found.n == 0) {
		/* GLOB_NOCHECK hands back the pattern as the caller wrote it. */
		if (!(flags & GLOB_NOCHECK))
			return GLOB_NOMATCH;
		if (list_add(&found, strdup(pattern)) != 0)
			ret = GLOB_NOSPACE;
	}
	if (found.n > 1 && !(flags & GLOB_NOSORT))
		qsort(found.v, found.n, sizeof(char *), compare_names);
	/* What was found before an error is still handed back, as the
	 * caller frees gl_pathv with globfree() either way. */
	if (found.n && add_results(pglob, &found) != 0)
		ret = GLOB_NOSPACE;
	list_free(&found);
	return ret;
}

void globfree(glob_t *pglob)
{
	if (!pglob)
		return;
	if (pglob->gl_pathv) {
		for (size_t i = 0; i < pglob->gl_pathc; i++)
			free(pglob->gl_pathv[pglob->gl_offs + i]);
		free(pglob->gl_pathv);
	}
	pglob->gl_pathv = NULL;
	pglob->gl_pathc = 0;
}

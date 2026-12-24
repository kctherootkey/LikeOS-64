/*
 * finish.c - what follows a commit: caches and desktop shortcuts
 *
 * The transaction has happened when this runs, so nothing here can fail it:
 * trouble is reported and left.  Everything can run again after a crash.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <openssl/evp.h>

#include "lp_internal.h"

/* Wait for a child, at most so many seconds; its exit status, or -1.  No
 * child may hold up a start of the system. */
static int wait_child(pid_t pid, int seconds)
{
	const struct timespec nap = { 0, 20 * 1000 * 1000 };
	int st;

	for (long i = 0; i < seconds * 50L; i++) {
		pid_t r = waitpid(pid, &st, WNOHANG);

		if (r == pid)
			return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
		if (r < 0 && errno != EINTR)
			return 0;	/* collected by somebody else */
		nanosleep(&nap, NULL);
	}
	kill(pid, SIGKILL);
	while (waitpid(pid, &st, 0) < 0 && errno == EINTR)
		;
	return -1;
}

/* --- caches ------------------------------------------------------------------- */

/* tool: a path of the machine, or NULL for /usr/bin/<name> of the system. */
static void run_tool(lp_ctx *lp, const char *tool, const char *name,
		     const char *dir)
{
	static char *const envp[] = { "PATH=/usr/bin:/bin", "LC_ALL=C", NULL };
	char *path = tool ? strdup(tool) : lp_fmt("%s/usr/bin/%s", lp->root,
						  name);
	char *host = lpf_host_path(lp, dir);
	char *argv[] = { path, host, NULL };
	int fd = lpf_dir(lp->rootfd, dir, NULL), st;
	pid_t pid;

	if (fd < 0 || !path || !host)
		goto out;	/* no such directory: nothing to index */
	if (lp_test_step(name)) {
		lp_warn(lp, "%s failed", name);
		goto out;
	}
	if (access(path, X_OK)) {
		lp_warn(lp, "%s cannot be run: %s", path, strerror(errno));
		goto out;
	}
	pid = fork();
	if (pid < 0) {
		lp_warn(lp, "%s cannot be run: %s", path, strerror(errno));
		goto out;
	}
	if (!pid) {
		int null = open("/dev/null", O_RDWR);

		if (null >= 0) {
			dup2(null, 0);
			dup2(null, 1);
			dup2(null, 2);
		}
		execve(path, argv, envp);
		_exit(127);
	}
	st = wait_child(pid, 120);
	if (st)
		lp_warn(lp, "%s failed (%d)", path, st);
out:
	if (fd >= 0)
		close(fd);
	free(path);
	free(host);
}

/* Read a file that may be a link. */
static int read_follow(lp_ctx *lp, const char *path, char **text, size_t *n)
{
	char cur[LP_PATH_MAX], link[LP_PATH_MAX];

	*text = NULL;
	if (strlen(path) >= sizeof(cur))
		return LP_EINVAL;
	strcpy(cur, path);
	for (int i = 0; i < 8; i++) {
		char *next, *s;

		if (lpf_readlink(lp, cur, link, sizeof(link)) < 0)
			return lpf_read(lp, cur, 1u << 20, text, n);
		s = strrchr(cur, '/');
		*s = '\0';
		next = link[0] == '/' ? strdup(link) :
					lp_fmt("%s/%s", cur, link);
		if (!next || strlen(next) >= sizeof(cur)) {
			free(next);
			return LP_ENOMEM;
		}
		strcpy(cur, next);
		free(next);
	}
	return LP_EINVAL;
}

/* The value of "key[ \t]*=" in a line, or NULL. */
static char *entry_value(char *line, const char *key)
{
	size_t n = strlen(key);

	if (strncmp(line, key, n))
		return NULL;
	line += n + strspn(line + n, " \t");
	if (*line++ != '=')
		return NULL;
	return line + strspn(line, " \t");
}

/* Add "type file" for every MIME type a desktop entry is for. */
static int desktop_types(struct lp_strings *out, char *text, const char *file)
{
	char *type = NULL, *mime = NULL, *line, *next, *t;
	int entry = 0;

	for (line = text; line; line = next) {
		char *v;

		next = strchr(line, '\n');
		if (next)
			*next++ = '\0';
		if (*line == '[')
			entry = !strcmp(line, "[Desktop Entry]");
		else if (entry && (v = entry_value(line, "Type")))
			type = v;
		else if (entry && (v = entry_value(line, "MimeType")))
			mime = v;
	}
	if (!type || strcmp(type, "Application") || !mime)
		return 0;
	for (t = mime; t; t = next) {
		char *s;

		next = strchr(t, ';');
		if (next)
			*next++ = '\0';
		t += strspn(t, " \t\r");
		t[strcspn(t, " \t\r")] = '\0';
		if (!*t)
			continue;
		s = lp_fmt("%s %s", t, file);
		if (!s || lp_strings_add(out, s)) {
			free(s);
			return -1;
		}
		free(s);
	}
	return 0;
}

/* "[MIME Cache]", then a line "type=a.desktop;b.desktop;" for every type,
 * all in byte order: what the build of the image writes too. */
static void mime_cache(lp_ctx *lp)
{
	static const char dir[] = "/usr/share/applications";
	static const char cache[] = "/usr/share/applications/mimeinfo.cache";
	struct lp_strings names, types = { 0 };
	struct lp_buf b = { 0 };
	const char *cur = "";
	size_t entries = 0, curlen = 0, n;
	int bad = 0;
	char *old = NULL;

	if (lpf_list(lp, dir, &names))
		return;		/* the directory went with its last file */
	for (size_t i = 0; i < names.n && !bad; i++) {
		size_t len = strlen(names.v[i]);
		char *path, *text;

		if (len < 9 || strcmp(names.v[i] + len - 8, ".desktop") ||
		    names.v[i][0] == '.')
			continue;
		entries++;
		path = lp_fmt("%s/%s", dir, names.v[i]);
		if (!path)
			bad = 1;
		else if (!read_follow(lp, path, &text, &n)) {
			bad = desktop_types(&types, text, names.v[i]);
			free(text);
		}
		free(path);
	}
	lp_strings_free(&names);
	lp_strings_sort(&types);
	lp_buf_str(&b, "[MIME Cache]");
	for (size_t i = 0; i < types.n; i++) {
		const char *t = types.v[i];
		size_t len = strcspn(t, " ");

		if (i && !strcmp(types.v[i - 1], t))
			continue;
		if (len != curlen || strncmp(t, cur, len)) {
			lp_buf_fmt(&b, "\n%.*s=", (int)len, t);
			cur = t;
			curlen = len;
		}
		lp_buf_fmt(&b, "%s;", t + len + 1);
	}
	lp_buf_str(&b, "\n");
	lp_strings_free(&types);
	if (bad || b.failed) {
		lp_warn(lp, "%s was not renewed: not enough memory", cache);
	} else if (!entries) {
		if (lpf_unlink(lp, cache) && errno != ENOENT)
			lp_warn(lp, "%s: %s", cache, strerror(errno));
	} else if (lpf_read(lp, cache, 16u << 20, &old, &n) ||
		   n != b.len || memcmp(old, b.p, n)) {
		if (lpf_replace(lp, cache, b.p, b.len, 0644))
			lp_warn(lp, "%s was not renewed: %s", cache,
				strerror(errno));
	}
	free(old);
	lp_buf_free(&b);
}

/* A newer time stamp of the theme makes every program read it again. */
static void touch_theme(lp_ctx *lp, const char *theme)
{
	char *path = lp_fmt("/usr/share/icons/%s", theme);
	struct timespec t[2];
	struct lp_at at;

	if (!path || lpf_at(lp, path, &at)) {
		free(path);
		return;
	}
	t[0].tv_sec = t[1].tv_sec = (time_t)lp_now(lp);
	t[0].tv_nsec = t[1].tv_nsec = 0;
	if (utimensat(at.dir, at.name, t, AT_SYMLINK_NOFOLLOW) &&
	    errno != ENOENT)
		lp_warn(lp, "%s: %s", path, strerror(errno));
	lpf_at_close(&at);
	free(path);
}

/* --- shortcuts ------------------------------------------------------------------- */

struct shortcut {
	char name[256], tmp[270];
	char *data;		/* the new one, NULL: remove */
	size_t len;
	unsigned char old[LP_SHA_LEN];
	int fresh;		/* the former version had none */
	EVP_MD_CTX *md;		/* begun; for use in a child */
};

/* 1: the file is the one the former version came with. */
static int is_former(const struct shortcut *s, int dir)
{
	unsigned char sum[EVP_MAX_MD_SIZE];
	char buf[4096];
	struct stat st;
	unsigned len;
	ssize_t n = -1;
	int fd = openat(dir, s->name,
			O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);

	if (fd < 0)
		return 0;
	if (!fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_size <= 65536)
		while ((n = read(fd, buf, sizeof(buf))) > 0)
			if (EVP_DigestUpdate(s->md, buf, (size_t)n) != 1)
				n = -1;
	close(fd);
	return n == 0 && EVP_DigestFinal_ex(s->md, sum, &len) == 1 &&
	       !memcmp(sum, s->old, LP_SHA_LEN);
}

/*
 * Bring the shortcut in one Desktop folder up to date.  Runs with the
 * rights of the account the folder belongs to, usually in a child: system
 * calls only, nothing from the heap.
 */
static int one_desktop(int rootfd, const char *home, const struct shortcut *s)
{
	int h = lpf_dir(rootfd, home, NULL), dir, fd, r;
	struct stat st;

	if (h < 0)
		return 0;
	dir = openat(h, "Desktop",
		     O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
	close(h);
	if (dir < 0)
		return 0;	/* this account has none */
	r = fstatat(dir, s->name, &st, AT_SYMLINK_NOFOLLOW);
	if (r && errno != ENOENT)
		goto fail;
	if (r ? !s->data || !s->fresh : s->fresh || !is_former(s, dir)) {
		/* Not there and not to be brought (back), or not ours.  An
		 * interrupted earlier run may have left its file. */
		unlinkat(dir, s->tmp, 0);
		close(dir);
		return 0;
	}
	if (!s->data) {
		if (lps_unlink(dir, s->name, 0))
			goto fail;
	} else {
		if (unlinkat(dir, s->tmp, 0) && errno != ENOENT)
			goto fail;
		fd = lps_create(dir, s->tmp, 0644);
		if (fd < 0)
			goto fail;
		r = lps_write(fd, s->data, s->len) || lps_chmod(fd, 0644) ||
		    lps_fsync(fd);
		close(fd);
		if (r || lps_rename(dir, s->tmp, dir, s->name)) {
			unlinkat(dir, s->tmp, 0);
			goto fail;
		}
	}
	close(dir);
	return 0;
fail:
	close(dir);
	return 1;
}

struct account {
	char *name, *home;
	uid_t uid;
	gid_t gid;
	gid_t groups[64];
	int ngroups;
};

static int number(const char *s, unsigned long *out)
{
	char *end;

	errno = 0;
	if (*s < '0' || *s > '9')
		return -1;
	*out = strtoul(s, &end, 10);
	return *end || errno || *out >= (uint32_t)-1 ? -1 : 0;
}

/* Split a line of passwd or group in place; the number of fields. */
static int fields(char *line, char **f, int max)
{
	int n = 0;

	while (n < max) {
		f[n++] = line;
		line = strchr(line, ':');
		if (!line)
			break;
		*line++ = '\0';
	}
	return n;
}

static void read_groups(lp_ctx *lp, struct account *a, size_t n)
{
	char *text, *line, *next;
	size_t len;

	if (lpf_read(lp, "/etc/group", 4u << 20, &text, &len))
		return;
	for (line = text; line; line = next) {
		char *f[4], *m, *more;
		unsigned long gid;

		next = strchr(line, '\n');
		if (next)
			*next++ = '\0';
		if (fields(line, f, 4) != 4 || number(f[2], &gid))
			continue;
		for (m = f[3]; m; m = more) {
			more = strchr(m, ',');
			if (more)
				*more++ = '\0';
			for (size_t i = 0; i < n; i++)
				if (!strcmp(a[i].name, m) &&
				    a[i].ngroups < 64)
					a[i].groups[a[i].ngroups++] =
						(gid_t)gid;
		}
	}
	free(text);
}

/* The accounts of the system worked on, not those of this machine. */
static struct account *read_accounts(lp_ctx *lp, size_t *n)
{
	struct account *a = NULL;
	char *text, *line, *next;
	size_t cap = 0, len;

	*n = 0;
	if (lpf_read(lp, "/etc/passwd", 4u << 20, &text, &len))
		return NULL;
	for (line = text; line; line = next) {
		unsigned long uid, gid;
		struct account *c;
		char *f[7];

		next = strchr(line, '\n');
		if (next)
			*next++ = '\0';
		if (fields(line, f, 7) != 7 || number(f[2], &uid) ||
		    number(f[3], &gid) || f[5][0] != '/' || !f[5][1])
			continue;
		if (LP_GROW(a, cap, *n))
			break;
		c = &a[*n];
		memset(c, 0, sizeof(*c));
		c->name = strdup(f[0]);
		c->home = strdup(f[5]);
		c->uid = (uid_t)uid;
		c->gid = (gid_t)gid;
		++*n;
		if (!c->name || !c->home) {
			free(c->name);
			free(c->home);
			--*n;
			break;
		}
	}
	free(text);
	if (*n)
		read_groups(lp, a, *n);
	return a;
}

static void as_account(lp_ctx *lp, const struct account *a,
		       const struct shortcut *s)
{
	pid_t pid = fork();

	if (pid < 0) {
		lp_warn(lp, "the desktop shortcut of %s was not changed: %s",
			a->name, strerror(errno));
		return;
	}
	if (!pid) {
		/* The database, open for writing, is nothing to have at hand
		 * for a process of this account. */
		for (int fd = 3; fd < 1024; fd++)
			if (fd != lp->rootfd)
				close(fd);
		if (setgroups((size_t)a->ngroups, a->groups) ||
		    setgid(a->gid) || setuid(a->uid) ||
		    getuid() != a->uid || geteuid() != a->uid ||
		    getegid() != a->gid)
			_exit(2);
		_exit(one_desktop(lp->rootfd, a->home, s));
	}
	if (wait_child(pid, 10))
		lp_warn(lp, "the desktop shortcut %s of %s could not be "
			"changed", s->name, a->name);
}

static void shortcut(lp_ctx *lp, const struct lp_fin *f)
{
	struct shortcut s = { .fresh = !f->old_sum[0] };
	struct lp_sha h;

	if (f->old_sum[0] && lp_unhex(s.old, f->old_sum, LP_SHA_LEN))
		return;		/* nobody knows what the former one was */
	if (f->source[0]) {
		if (lpf_read(lp, f->source, 65536, &s.data, &s.len)) {
			lp_warn(lp, "the desktop shortcut %s cannot be read",
				f->source);
			return;
		}
	} else if (s.fresh) {
		return;
	}
	snprintf(s.name, sizeof(s.name), "%s", f->name);
	snprintf(s.tmp, sizeof(s.tmp), ".%.240s.lpkg-tmp", f->name);
	if (lp->live || geteuid() == 0) {
		size_t n;
		struct account *a = read_accounts(lp, &n);

		for (size_t i = 0; i < n; i++) {
			size_t k;

			for (k = 0; k < i; k++)
				if (!strcmp(a[k].home, a[i].home))
					break;
			if (k == i && !lp_sha_begin(&h)) {
				s.md = h.ctx;
				as_account(lp, &a[i], &s);
				lp_sha_drop(&h);
			}
		}
		for (size_t i = 0; i < n; i++) {
			free(a[i].name);
			free(a[i].home);
		}
		free(a);
	} else if (!lp_sha_begin(&h)) {
		/* A staging tree of an ordinary user, with no other
		 * accounts' homes in it. */
		s.md = h.ctx;
		if (one_desktop(lp->rootfd, "/root", &s))
			lp_warn(lp, "the desktop shortcut %s could not be "
				"changed", s.name);
		lp_sha_drop(&h);
	}
	free(s.data);
}

/* The shortcuts come last: a desktop shows a new one at once, and has to find
 * its icon by then. */
void lp_finish(lp_ctx *lp, const struct lp_journal *j, lp_progress_fn fn,
	       void *data)
{
	struct lp_progress p = { .phase = LP_PHASE_FINISH, .id = "",
				 .name = "", .total = j->nfins };

	for (size_t i = 0; i < 2 * j->nfins; i++) {
		const struct lp_fin *f = &j->fins[i % j->nfins];

		if ((f->kind == LP_FIN_SHORTCUT) != (i >= j->nfins))
			continue;
		switch (f->kind) {
		case LP_FIN_APPLICATIONS:
			mime_cache(lp);
			break;
		case LP_FIN_SCHEMAS:
			run_tool(lp, lp->tool_schemas, "glib-compile-schemas",
				 "/usr/share/glib-2.0/schemas");
			break;
		case LP_FIN_MIME:
			run_tool(lp, lp->tool_mime, "update-mime-database",
				 "/usr/share/mime");
			break;
		case LP_FIN_ICONS:
			touch_theme(lp, f->name);
			break;
		case LP_FIN_SHORTCUT:
			shortcut(lp, f);
			break;
		}
		p.done++;
		if (fn)
			fn(data, &p);
	}
}

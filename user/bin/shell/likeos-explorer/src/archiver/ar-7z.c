// LikeOS Archiver: the 7-Zip backend.
//
// 7-Zip (7zz) runs as a child process, its output read on the job's
// thread: the progress from -bsp1 (a percentage, the files done and the
// current name, redrawn with backspaces), the errors from -bse2, a
// listing from -slt.  The password goes to its standard input -- where 7-Zip
// reads it when -p carries none and no terminal is attached -- so it never
// appears on a command line other processes can read.  Pause stops the
// child (SIGSTOP) and Continue resumes it, Cancel terminates it.
//
// Unpacking reads the listing first: entries with absolute paths or ".."
// and anything below a link are left out (-xr-@list, matched literally
// with -spd); encryption is known before anything is written, so the
// password is asked for up front.  7-Zip unpacks into a private folder
// beside the destination; there the links that lead out (7-Zip's own
// listing does not show every format's link targets) and device nodes are
// removed and set-id bits cleared, and the entries are moved into place
// one by one with the same questions as the libarchive backend.
//
// Copyright (C) 2026 The LikeOS Project

#include "archiver/ar-private.h"
#include "backend/ex-archive.h"

#include <gio/gio.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

/* ---- running 7-Zip --------------------------------------------------------------- */

typedef struct _Run Run;
typedef void (*ProgressFn)(Run *r, int percent, guint files, const char *name);

struct _Run {
	ArJob *j;
	GString *out; /* stdout, when collected (listings) */
	GString *err; /* stderr */
	GString *line; /* the progress output not parsed yet */
	ProgressFn progress;
	gpointer data;
	int status; /* exit status, -1 when it did not start or was killed */
};

static void ignore_sigpipe(void)
{
	static gsize once;

	/* A child that exits before reading its input must not take this
	 * process with it. */
	if (g_once_init_enter(&once)) {
		struct sigaction sa;

		memset(&sa, 0, sizeof(sa));
		sa.sa_handler = SIG_IGN;
		sigaction(SIGPIPE, &sa, NULL);
		g_once_init_leave(&once, 1);
	}
}

/* " 45% 12 - photos/a.jpg": the percentage, the files done, the name. */
static void parse_progress(Run *r, const char *seg)
{
	const char *p = seg;
	char *end;
	long pct, files = -1;

	while (*p == ' ')
		p++;
	if (!g_ascii_isdigit(*p))
		return;
	pct = strtol(p, &end, 10);
	if (*end != '%')
		return;
	p = end + 1;
	while (*p == ' ')
		p++;
	if (g_ascii_isdigit(*p)) {
		files = strtol(p, &end, 10);
		p = end;
		while (*p == ' ')
			p++;
	}
	/* "- name" (unpacking), "+ name" (adding), "U name", "= name". */
	if (*p && p[1] == ' ' && strchr("-+U=T", *p))
		p += 2;
	else
		p = "";
	if (r->progress)
		r->progress(r, (int)CLAMP(pct, 0, 100), files < 0 ? 0 : (guint)files,
			    *p ? p : NULL);
}

static void take_output(Run *r, const char *buf, gssize n)
{
	if (r->out) {
		g_string_append_len(r->out, buf, n);
		return;
	}
	for (gssize i = 0; i < n; i++) {
		char c = buf[i];

		if (c == '\b' || c == '\r' || c == '\n') {
			if (r->line->len) {
				parse_progress(r, r->line->str);
				g_string_truncate(r->line, 0);
			}
		} else {
			g_string_append_c(r->line, c);
		}
	}
	/* The last redraw is not followed by a backspace until the next. */
	if (r->line->len && strchr(r->line->str, '%') &&
	    g_str_has_suffix(r->line->str, " "))
		parse_progress(r, r->line->str);
}

static char **child_env(void)
{
	char **env = g_get_environ();

	/* Names in UTF-8 whatever the session's locale. */
	env = g_environ_setenv(env, "LC_ALL", "C.UTF-8", TRUE);
	return env;
}

/* Run 7-Zip with `args' (after the program) in `cwd', `input' written to
 * its standard input; the exit status in r->status. */
static gboolean run_7z(Run *r, const char *const *args, const char *cwd,
		       const char *input, GError **error)
{
	ArJob *j = r->j;
	GPtrArray *argv = g_ptr_array_new();
	char **env = child_env();
	GPid pid;
	int in_fd = -1, out_fd = -1, err_fd = -1;
	gboolean ok;
	int st = 0;

	ignore_sigpipe();
	r->status = -1;
	r->err = g_string_new(NULL);
	r->line = g_string_new(NULL);
	g_ptr_array_add(argv, (gpointer)ar_7zip_program());
	for (const char *const *a = args; *a; a++)
		g_ptr_array_add(argv, (gpointer)*a);
	g_ptr_array_add(argv, NULL);

	g_mutex_lock(&j->lock);
	if (g_atomic_int_get(&j->cancelled)) {
		g_mutex_unlock(&j->lock);
		ok = FALSE;
		goto out;
	}
	ok = g_spawn_async_with_pipes(cwd, (char **)argv->pdata, env,
				      G_SPAWN_DO_NOT_REAP_CHILD, NULL, NULL,
				      &pid, &in_fd, &out_fd, &err_fd, error);
	if (ok) {
		j->child = pid;
		if (j->background)
			setpriority(PRIO_PROCESS, (id_t)pid, 10);
		if (j->paused)
			kill(pid, SIGSTOP);
	}
	g_mutex_unlock(&j->lock);
	if (!ok)
		goto out;

	if (input) {
		gsize n = strlen(input);
		const char *p = input;

		while (n > 0) {
			ssize_t w = write(in_fd, p, n);

			if (w < 0 && errno == EINTR)
				continue;
			if (w <= 0)
				break;
			p += w;
			n -= (gsize)w;
		}
	}
	close(in_fd);

	{
		struct pollfd fds[2] = {
			{ .fd = out_fd, .events = POLLIN },
			{ .fd = err_fd, .events = POLLIN },
		};
		char buf[4096];

		while (fds[0].fd >= 0 || fds[1].fd >= 0) {
			int n = poll(fds, 2, 250);

			if (n < 0 && errno != EINTR)
				break;
			for (int i = 0; i < 2; i++) {
				ssize_t got;

				if (fds[i].fd < 0 || !(fds[i].revents & (POLLIN | POLLHUP | POLLERR)))
					continue;
				got = read(fds[i].fd, buf, sizeof(buf));
				if (got <= 0) {
					if (got < 0 && errno == EINTR)
						continue;
					close(fds[i].fd);
					fds[i].fd = -1;
					fds[i].events = 0;
				} else if (i == 0) {
					take_output(r, buf, got);
				} else {
					g_string_append_len(r->err, buf, got);
				}
			}
		}
	}
	while (waitpid(pid, &st, 0) < 0 && errno == EINTR)
		;
	g_mutex_lock(&j->lock);
	j->child = 0;
	g_mutex_unlock(&j->lock);
	g_spawn_close_pid(pid);
	r->status = WIFEXITED(st) ? WEXITSTATUS(st) : -1;
out:
	g_strfreev(env);
	g_ptr_array_free(argv, TRUE);
	return ok;
}

static void run_clear(Run *r)
{
	if (r->out)
		g_string_free(r->out, TRUE);
	if (r->err)
		g_string_free(r->err, TRUE);
	if (r->line)
		g_string_free(r->line, TRUE);
	r->out = r->err = r->line = NULL;
}

/* 7-Zip's complaint, in a line. */
/* 7-Zip's words for an archive it cannot open, in the archiver's. */
static const struct {
	const char *says, *means;
} plain[] = {
	{ "Is not archive", "it is damaged, or not an archive of this kind" },
	{ "Cannot open the file as", "it is damaged, or not an archive of this kind" },
	{ "Can not open the file as", "it is damaged, or not an archive of this kind" },
	{ "Unexpected end of archive", "it ends too early: the archive is incomplete" },
	{ "Missing volume", "a part of the archive is missing" },
	{ "Headers Error", "its headers are damaged" },
	{ "Data Error", "its data is damaged" },
	{ "CRC Failed", "its data is damaged (checksum error)" },
	{ "Unsupported Method", "it is packed with a method this program does not know" },
};

static char *message(Run *r)
{
	char **lines = g_strsplit(r->err && r->err->len ? r->err->str : "", "\n", -1);
	GString *s = g_string_new(NULL);

	for (gsize i = 0; i < G_N_ELEMENTS(plain); i++) {
		if (r->err && strstr(r->err->str, plain[i].says)) {
			g_strfreev(lines);
			g_string_append(s, plain[i].means);
			return g_string_free(s, FALSE);
		}
	}
	for (char **l = lines; *l; l++) {
		char *t = g_strstrip(g_strdup(*l));

		/* The archive's own name, and the headings, say nothing. */
		if (*t == '/' || !strcmp(t, "ERRORS:") || !strcmp(t, "WARNINGS:")) {
			g_free(t);
			continue;
		}
		if (*t && !g_str_has_prefix(t, "ERROR:") &&
		    !g_str_has_prefix(t, "System ERROR:")) {
			if (s->len)
				g_string_append(s, " ");
			g_string_append(s, t);
		} else if (g_str_has_prefix(t, "ERROR:") && t[6]) {
			const char *m = t + 6;

			while (*m == ' ')
				m++;
			/* "ERROR: <archive> : <what>": the what. */
			if (strstr(m, " : "))
				m = strstr(m, " : ") + 3;
			if (*m != '/') {
				if (s->len)
					g_string_append(s, " ");
				g_string_append(s, m);
			}
		}
		g_free(t);
	}
	g_strfreev(lines);
	if (!s->len)
		g_string_append_printf(s, "7-Zip stopped (status %d)", r->status);
	return g_string_free(s, FALSE);
}

static gboolean wants_password(Run *r)
{
	const char *e = r->err ? r->err->str : "";
	const char *o = r->out ? r->out->str : "";

	return strstr(e, "Wrong password") || strstr(e, "Break signaled") ||
	       strstr(e, "encrypted archive") || strstr(o, "Wrong password") ||
	       strstr(o, "Break signaled");
}

static char *password_input(const char *pw, int times)
{
	GString *s = g_string_new(NULL);

	for (int i = 0; i < times; i++)
		g_string_append_printf(s, "%s\n", pw ? pw : "");
	return g_string_free(s, FALSE);
}

static void secret_free(char *s)
{
	if (s) {
		memset(s, 0, strlen(s));
		g_free(s);
	}
}

/* ---- the listing ------------------------------------------------------------------------ */

typedef struct {
	char *path;
	gboolean dir, link, encrypted;
	gboolean special; /* a device, pipe or socket */
	char *target; /* the link's, when the listing shows it */
	char *hardlink; /* the entry a hard link names */
	guint64 packed;
	gboolean packed_known;
	gint64 mtime;
	char *method;
	guint64 size;
} Item;

static void item_free(Item *it)
{
	g_free(it->path);
	g_free(it->target);
	g_free(it->hardlink);
	g_free(it->method);
	g_free(it);
}

/* The listing: the items, and in `head' (when given) the facts about the
 * archive as a whole ("Type", "Method", "Solid", ...). */
static GPtrArray *parse_listing(const char *text, GHashTable *head)
{
	GPtrArray *items = g_ptr_array_new_with_free_func((GDestroyNotify)item_free);
	const char *body = strstr(text, "\n----------\n");
	const char *top = strstr(text, "\n--\n");
	char **lines;
	Item *cur = NULL;

	if (head && top && body && top < body) {
		char *block = g_strndup(top + 4, (gsize)(body - top - 4));
		char **hl = g_strsplit(block, "\n", -1);

		for (char **l = hl; *l; l++) {
			char *eq = strstr(*l, " = ");

			if (eq)
				g_hash_table_replace(head, g_strndup(*l, (gsize)(eq - *l)),
						     g_strdup(eq + 3));
		}
		g_strfreev(hl);
		g_free(block);
	}
	if (!body)
		return items;
	lines = g_strsplit(body + 12, "\n", -1);
	for (char **l = lines; *l; l++) {
		char *eq = strstr(*l, " = ");
		const char *v;

		if (!eq) {
			if (!**l || !strcmp(*l, "\r"))
				cur = NULL;
			continue;
		}
		*eq = 0;
		v = eq + 3;
		if (!strcmp(*l, "Path")) {
			cur = g_new0(Item, 1);
			cur->path = g_strdup(v);
			cur->mtime = -1;
			g_ptr_array_add(items, cur);
		} else if (!cur) {
			continue;
		} else if (!strcmp(*l, "Folder")) {
			cur->dir = *v == '+';
		} else if (!strcmp(*l, "Size")) {
			cur->size = g_ascii_strtoull(v, NULL, 10);
		} else if (!strcmp(*l, "Packed Size")) {
			cur->packed_known = *v != 0;
			cur->packed = g_ascii_strtoull(v, NULL, 10);
		} else if (!strcmp(*l, "Method")) {
			cur->method = *v ? g_strdup(v) : NULL;
		} else if (!strcmp(*l, "Modified")) {
			/* "2026-12-14 17:42:08.8316550", local time */
			int y, mo, d, h, mi, sec;

			if (sscanf(v, "%d-%d-%d %d:%d:%d", &y, &mo, &d, &h, &mi, &sec) == 6) {
				GDateTime *dt = g_date_time_new_local(y, mo, d, h, mi, sec);

				if (dt) {
					cur->mtime = g_date_time_to_unix(dt);
					g_date_time_unref(dt);
				}
			}
		} else if (!strcmp(*l, "Attributes")) {
			/* "D drwxr-xr-x", "A lrwxrwxrwx", "A -rw-r--r--". */
			const char *mode = strchr(v, ' ');

			if (*v == 'D')
				cur->dir = TRUE;
			if (mode && mode[1] == 'l')
				cur->link = TRUE;
			if (mode && mode[1] == 'd')
				cur->dir = TRUE;
			if (mode && mode[1] && strchr("pcbs", mode[1]))
				cur->special = TRUE;
		} else if (!strcmp(*l, "Mode")) {
			if (*v == 'l')
				cur->link = TRUE;
			if (*v == 'd')
				cur->dir = TRUE;
			if (*v && strchr("pcbs", *v))
				cur->special = TRUE;
		} else if (!strcmp(*l, "Symbolic Link")) {
			if (*v) {
				cur->link = TRUE;
				cur->target = g_strdup(v);
			}
		} else if (!strcmp(*l, "Hard Link")) {
			if (*v)
				cur->hardlink = g_strdup(v);
		} else if (!strcmp(*l, "Encrypted")) {
			cur->encrypted = *v == '+';
		}
	}
	g_strfreev(lines);
	return items;
}

/* `l -slt', asking for the password while the listing itself is locked. */
static GPtrArray *list_archive(ArJob *j, char **pw, GHashTable *head,
				gboolean *asked)
{
	gboolean wrong = FALSE;

	for (int tries = 0; tries < 50; tries++) {
		const char *args[] = { "l", "-slt", "-sccUTF-8", "--", j->x.archive,
				       NULL };
		Run r = { .j = j, .out = g_string_new(NULL) };
		char *input = *pw ? password_input(*pw, 1) : NULL;
		GError *e = NULL;

		if (!run_7z(&r, args, NULL, input, &e)) {
			if (e) {
				ar_job_fail(j, "7-Zip cannot be started: %s", e->message);
				g_error_free(e);
			}
			secret_free(input);
			run_clear(&r);
			return NULL;
		}
		secret_free(input);
		if (ar_job_cancelled(j)) {
			run_clear(&r);
			return NULL;
		}
		if (r.status == 0 || r.status == 1) {
			GPtrArray *items = parse_listing(r.out->str, head);

			run_clear(&r);
			return items;
		}
		if (!wants_password(&r)) {
			char *m = message(&r);
			char *base = g_path_get_basename(j->x.archive);

			ar_job_fail(j, "%s cannot be opened: %s", base, m);
			g_free(base);
			g_free(m);
			run_clear(&r);
			return NULL;
		}
		run_clear(&r);
		secret_free(*pw);
		*pw = ar_job_ask_password(j, NULL, wrong || tries > 0);
		wrong = TRUE;
		if (asked)
			*asked = TRUE;
		if (!*pw) {
			ar_job_cancel(j, j->keep);
			return NULL;
		}
	}
	ar_job_fail(j, "Too many wrong passwords.");
	return NULL;
}

static int by_name(gconstpointer a, gconstpointer b)
{
	return strcmp(*(const char *const *)a, *(const char *const *)b);
}

/* ---- after unpacking: the private folder made safe, then moved ---------------------------- */

static void make_safe(ArJob *j, const char *stage, const char *abs,
		      const char *rel)
{
	struct stat st;

	if (lstat(abs, &st) != 0)
		return;
	if (S_ISLNK(st.st_mode)) {
		char *t = g_file_read_link(abs, NULL);

		if (!ar_link_is_safe(rel, t)) {
			ar_job_entry_failed(j, rel,
					    "a link pointing outside the "
					    "destination, left out");
			unlink(abs);
		}
		g_free(t);
		return;
	}
	if (!S_ISREG(st.st_mode) && !S_ISDIR(st.st_mode)) {
		if (geteuid() != 0) {
			ar_job_entry_failed(j, rel,
					    "a device or special file, left out");
			unlink(abs);
		}
		return;
	}
	if ((st.st_mode & (S_ISUID | S_ISGID)) && geteuid() != 0)
		chmod(abs, st.st_mode & 07777 & ~(mode_t)(S_ISUID | S_ISGID));
	if (S_ISDIR(st.st_mode)) {
		DIR *d = opendir(abs);
		GPtrArray *names = g_ptr_array_new_with_free_func(g_free);
		struct dirent *e;

		while (d && (e = readdir(d)))
			if (strcmp(e->d_name, ".") && strcmp(e->d_name, ".."))
				g_ptr_array_add(names, g_strdup(e->d_name));
		if (d)
			closedir(d);
		for (guint i = 0; i < names->len; i++) {
			char *ca = g_build_filename(abs, names->pdata[i], NULL);
			char *cr = *rel ? g_strconcat(rel, "/", names->pdata[i], NULL) :
					  g_strdup(names->pdata[i]);

			make_safe(j, stage, ca, cr);
			g_free(ca);
			g_free(cr);
		}
		g_ptr_array_unref(names);
	}
}

/* Move what is at `from' (rel `rel' in the archive) into `to'. */
static gboolean move_into(ArJob *j, const char *from, const char *to,
			  const char *rel)
{
	struct stat st, there;

	if (!ar_job_go_on(j))
		return FALSE;
	if (lstat(from, &st) != 0)
		return TRUE;
	if (S_ISDIR(st.st_mode) && j->x.paths == AR_PATHS_NONE) {
		/* No paths: the folder's files straight into the destination. */
		DIR *d = opendir(from);
		GPtrArray *names = g_ptr_array_new_with_free_func(g_free);
		struct dirent *e;
		gboolean go = TRUE;

		while (d && (e = readdir(d)))
			if (strcmp(e->d_name, ".") && strcmp(e->d_name, ".."))
				g_ptr_array_add(names, g_strdup(e->d_name));
		if (d)
			closedir(d);
		g_ptr_array_sort(names, by_name);
		for (guint i = 0; i < names->len && go; i++) {
			char *cf = g_build_filename(from, names->pdata[i], NULL);
			char *cr = g_strconcat(rel, "/", names->pdata[i], NULL);
			char *ct = g_build_filename(j->root, names->pdata[i], NULL);

			go = move_into(j, cf, ct, cr);
			g_free(cf);
			g_free(cr);
			g_free(ct);
		}
		g_ptr_array_unref(names);
		return go;
	}
	if (S_ISDIR(st.st_mode)) {
		if (lstat(to, &there) != 0) {
			/* Not there yet: the whole folder in one rename. */
			ar_note_parents(j, to);
			if (rename(from, to) == 0) {
				ar_note_created(j, to);
				return TRUE;
			}
			ar_job_entry_failed(j, rel, "%s", g_strerror(errno));
			return TRUE;
		}
		if (!S_ISDIR(there.st_mode)) {
			ar_job_entry_failed(j, rel, "a file of that name is in the way");
			return TRUE;
		}
		/* Merged: entry by entry. */
		{
			DIR *d = opendir(from);
			GPtrArray *names = g_ptr_array_new_with_free_func(g_free);
			struct dirent *e;
			gboolean go = TRUE;

			while (d && (e = readdir(d)))
				if (strcmp(e->d_name, ".") && strcmp(e->d_name, ".."))
					g_ptr_array_add(names, g_strdup(e->d_name));
			if (d)
				closedir(d);
			g_ptr_array_sort(names, by_name);
			for (guint i = 0; i < names->len && go; i++) {
				char *cf = g_build_filename(from, names->pdata[i], NULL);
				char *ct = g_build_filename(to, names->pdata[i], NULL);
				char *cr = g_strconcat(rel, "/", names->pdata[i], NULL);

				go = move_into(j, cf, ct, cr);
				g_free(cf);
				g_free(ct);
				g_free(cr);
			}
			g_ptr_array_unref(names);
			return go;
		}
	}
	{
		char *final = g_strdup(to);
		ArPlace pl = ar_place(j, &final, rel, FALSE, (guint64)st.st_size,
				      st.st_mtime);

		if (pl == AR_PLACE_CANCEL) {
			g_free(final);
			return FALSE;
		}
		if (pl == AR_PLACE_WRITE) {
			ar_note_parents(j, final);
			if (!ar_commit(j, from, final))
				ar_job_entry_failed(j, rel, "%s", g_strerror(errno));
		}
		g_free(final);
		return TRUE;
	}
}

/* ---- unpacking ------------------------------------------------------------------------------- */

typedef struct {
	guint64 total; /* bytes in all */
	guint64 packed; /* the archive's size */
	int last; /* percent */
} XProgress;

static void x_progress(Run *r, int pct, guint files, const char *name)
{
	XProgress *x = r->data;
	guint64 total = x->total ? x->total : 100;
	guint64 done = total * (guint64)pct / 100;

	x->last = pct;
	ar_job_progress(r->j, done, done, x->packed * (guint64)pct / 100);
	g_mutex_lock(&r->j->lock);
	if (files > r->j->p.files)
		r->j->p.files = files;
	g_mutex_unlock(&r->j->lock);
	if (name)
		ar_job_set_current(r->j, name);
}

static gboolean ar_clean_path_ok(const char *p)
{
	char *c = ar_clean_path(p);
	gboolean ok = c != NULL;

	g_free(c);
	return ok;
}

static gboolean under_link(const char *path, GHashTable *links)
{
	char *p = g_strdup(path);
	char *slash;
	gboolean under = FALSE;

	while (!under && (slash = strrchr(p, '/'))) {
		*slash = 0;
		under = g_hash_table_contains(links, p);
	}
	g_free(p);
	return under;
}

/* 7-Zip's error lines: "ERROR: <what> : <entry>" for an entry, other ones
 * for the archive as a whole (`whole'); `wrong' counts the entries whose
 * password did not fit. */
static void parse_errors(Run *r, GPtrArray *items, GHashTable *bad,
			 gboolean *whole, guint *wrong)
{
	char **lines = g_strsplit(r->err->str, "\n", -1);
	GHashTable *names = g_hash_table_new(g_str_hash, g_str_equal);

	for (guint i = 0; i < items->len; i++)
		g_hash_table_add(names, ((Item *)items->pdata[i])->path);
	for (char **l = lines; *l; l++) {
		char *t = g_strstrip(g_strdup(*l));
		const char *sep, *stop = NULL;
		char *name;

		if (g_str_has_prefix(t, "ERROR:")) {
			const char *what = t + 6;

			while (*what == ' ')
				what++;
			/* "<what> : <entry>" or "<what> : <entry> : <more>". */
			name = NULL;
			for (sep = strstr(what, " : "); sep && !name;
			     sep = strstr(sep + 3, " : ")) {
				const char *rest = sep + 3;
				const char *more = strstr(rest, " : ");
				char *cand = more ? g_strndup(rest, (gsize)(more - rest)) :
						    g_strdup(rest);

				if (g_hash_table_contains(names, cand)) {
					name = cand;
					stop = sep;
				} else {
					g_free(cand);
				}
			}
			if (name) {
				char *msg = g_strndup(what, (gsize)(stop - what));

				if (strstr(msg, "Wrong password")) {
					(*wrong)++;
					g_free(msg);
					msg = g_strdup("wrong password");
				} else if (strstr(msg, "angerous link")) {
					g_free(msg);
					msg = g_strdup("a link pointing outside the "
						       "destination, left out");
				} else if (g_str_has_suffix(msg, ".")) {
					msg[strlen(msg) - 1] = 0;
				}
				g_hash_table_replace(bad, name, msg);
			} else if (*what) {
				*whole = TRUE;
			}
		}
		g_free(t);
	}
	g_hash_table_unref(names);
	g_strfreev(lines);
}

void ar_7z_extract(ArJob *j)
{
	char *base = g_path_get_basename(j->x.archive);
	char *stem = ex_archive_stem(base);
	char *pw = g_strdup(j->password ? j->password : j->x.password);
	GPtrArray *items = NULL;
	GHashTable *links = NULL;
	GString *exclude = g_string_new(NULL);
	char *list_path = NULL, *include_path = NULL;
	char *from_root = NULL;
	char *stage = NULL;
	guint64 total = 0, asize = 0;
	guint files = 0, encrypted_count = 0;
	gboolean encrypted = FALSE;
	const char *first_encrypted = NULL;
	struct stat st;
	GError *err = NULL;

	ar_job_set_phase(j, AR_PHASE_PREPARING);
	if (stat(j->x.archive, &st) != 0) {
		ar_job_fail(j, "%s cannot be read: %s", base, g_strerror(errno));
		goto out;
	}
	j->archive_dev = st.st_dev;
	j->archive_ino = st.st_ino;
	asize = (guint64)st.st_size;

	items = list_archive(j, &pw, NULL, NULL);
	if (!items)
		goto out;

	/* What is left out before anything is written. */
	links = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	for (guint i = 0; i < items->len; i++) {
		Item *it = items->pdata[i];
		char *clean = ar_clean_path(it->path);

		if (clean && it->link)
			g_hash_table_add(links, g_strdup(clean));
		g_free(clean);
	}
	for (guint i = 0; i < items->len; i++) {
		Item *it = items->pdata[i];
		char *clean = ar_clean_path(it->path);
		const char *why = NULL;

		if (clean && (j->x.only || j->x.base)) {
			char *sel = ar_selected(j, clean);

			if (!sel) {
				g_free(clean);
				continue;
			}
			g_free(sel);
		}
		if (!clean)
			why = "a path leading outside the destination, left out";
		else if (under_link(clean, links))
			why = "inside a link, left out";
		else if (it->link && it->target && !ar_link_is_safe(clean, it->target))
			why = "a link pointing outside the destination, left out";
		else if (it->hardlink && !ar_clean_path_ok(it->hardlink))
			why = "a link pointing outside the destination, left out";
		else if (it->special && geteuid() != 0)
			why = "a device or special file, left out";
		if (why) {
			ar_job_entry_failed(j, it->path, "%s", why);
			g_string_append_printf(exclude, "%s\n", it->path);
		} else if (!it->dir) {
			files++;
			total += it->size;
			if (it->encrypted) {
				encrypted_count++;
				if (!encrypted) {
					encrypted = TRUE;
					first_encrypted = it->path;
				}
			}
		}
		g_free(clean);
	}
	ar_job_set_total(j, total ? total : 100, total, files);

	if (!ar_make_dirs(j, j->x.dest, &err)) {
		ar_job_fail(j, "%s", err->message);
		g_error_free(err);
		goto out;
	}
	if (total > ar_free_space(j->x.dest)) {
		char *n = g_format_size(total), *f = g_format_size(ar_free_space(j->x.dest));

		ar_job_fail(j, "There is not enough free space: unpacking needs %s, "
			    "the drive has %s free.", n, f);
		g_free(n);
		g_free(f);
		goto out;
	}
	if (encrypted && !pw) {
		pw = ar_job_ask_password(j, first_encrypted, FALSE);
		if (!pw) {
			ar_job_cancel(j, j->keep);
			goto out;
		}
	}
	if (j->x.only) {
		GString *inc = g_string_new(NULL);
		int fd = g_file_open_tmp("likeos-archiver-XXXXXX", &include_path, NULL);

		for (char **o = j->x.only; *o; o++)
			g_string_append_printf(inc, "%s\n", *o);
		if (fd < 0 || write(fd, inc->str, inc->len) != (ssize_t)inc->len) {
			if (fd >= 0)
				close(fd);
			g_string_free(inc, TRUE);
			ar_job_fail(j, "A temporary file cannot be written.");
			goto out;
		}
		close(fd);
		g_string_free(inc, TRUE);
	}
	if (exclude->len) {
		int fd = g_file_open_tmp("likeos-archiver-XXXXXX", &list_path, NULL);

		if (fd < 0 || write(fd, exclude->str, exclude->len) != (ssize_t)exclude->len) {
			if (fd >= 0)
				close(fd);
			ar_job_fail(j, "A temporary file cannot be written.");
			goto out;
		}
		close(fd);
	}

	ar_job_set_phase(j, AR_PHASE_RUNNING);
	for (int tries = 0;; tries++) {
		GPtrArray *args = g_ptr_array_new_with_free_func(g_free);
		XProgress xp = { .total = total, .packed = asize };
		Run r = { .j = j, .progress = x_progress, .data = &xp };
		char *input = pw ? password_input(pw, 1) : NULL;
		gboolean wrong;

		stage = ar_temp_path(j->x.dest);
		if (mkdir(stage, 0777) != 0) {
			ar_job_fail(j, "A folder cannot be created in %s: %s",
				    j->x.dest, g_strerror(errno));
			g_ptr_array_unref(args);
			secret_free(input);
			g_clear_pointer(&stage, g_free);
			goto out;
		}
		g_ptr_array_add(args, g_strdup("x"));
		g_ptr_array_add(args, g_strdup("-aoa"));
		g_ptr_array_add(args, g_strdup("-bso0"));
		g_ptr_array_add(args, g_strdup("-bse2"));
		g_ptr_array_add(args, g_strdup("-bsp1"));
		g_ptr_array_add(args, g_strdup("-sccUTF-8"));
		g_ptr_array_add(args, g_strdup("-scsUTF-8"));
		g_ptr_array_add(args, g_strdup("-spd"));
		g_ptr_array_add(args, g_strconcat("-o", stage, NULL));
		if (include_path)
			g_ptr_array_add(args, g_strconcat("-ir-@", include_path, NULL));
		if (list_path)
			g_ptr_array_add(args, g_strconcat("-xr-@", list_path, NULL));
		g_ptr_array_add(args, g_strdup("--"));
		g_ptr_array_add(args, g_strdup(j->x.archive));
		g_ptr_array_add(args, NULL);
		if (!run_7z(&r, (const char *const *)args->pdata, NULL, input, &err)) {
			if (err) {
				ar_job_fail(j, "7-Zip cannot be started: %s", err->message);
				g_clear_error(&err);
			}
		}
		g_ptr_array_unref(args);
		secret_free(input);
		if (ar_job_cancelled(j) || j->error) {
			run_clear(&r);
			goto out;
		}
		if (r.status != 0) {
			/* The entries 7-Zip could not unpack, by name; anything
			 * else is about the archive as a whole. */
			GHashTable *bad = g_hash_table_new_full(g_str_hash, g_str_equal,
								g_free, g_free);
			gboolean whole = FALSE;
			guint wrong_pw = 0;

			parse_errors(&r, items, bad, &whole, &wrong_pw);
			wrong = wrong_pw > 0 && wrong_pw >= encrypted_count &&
				!whole;
			if (!wrong && !g_hash_table_size(bad) && wants_password(&r))
				wrong = TRUE;
			if (wrong && tries < 50) {
				g_hash_table_unref(bad);
				run_clear(&r);
				ar_remove_tree(stage);
				g_clear_pointer(&stage, g_free);
				secret_free(pw);
				pw = ar_job_ask_password(j, first_encrypted, TRUE);
				if (!pw) {
					ar_job_cancel(j, j->keep);
					goto out;
				}
				ar_job_set_total(j, total ? total : 100, total, files);
				/* The bar stays where it was (it never goes back)
				 * and moves on once this run passes that point. */
				g_mutex_lock(&j->lock);
				j->p.files = 0;
				g_mutex_unlock(&j->lock);
				continue;
			}
			if (whole || (r.status != 1 && !g_hash_table_size(bad))) {
				char *m = message(&r);

				if (strstr(m, "No space") || strstr(m, "no space"))
					ar_job_fail(j, "The drive is full: %s", m);
				else
					ar_job_fail(j, "%s cannot be unpacked: %s", base, m);
				g_free(m);
				g_hash_table_unref(bad);
				run_clear(&r);
				goto out;
			}
			/* Some entries failed: they are reported, and what 7-Zip
			 * left of them goes. */
			{
				GHashTableIter it;
				gpointer k, v;

				g_hash_table_iter_init(&it, bad);
				while (g_hash_table_iter_next(&it, &k, &v)) {
					char *clean = ar_clean_path(k);

					if (clean) {
						char *p = g_build_filename(stage, clean, NULL);
						struct stat ls;

						if (lstat(p, &ls) == 0 && !S_ISDIR(ls.st_mode))
							unlink(p);
						g_free(p);
						g_free(clean);
					}
					ar_job_entry_failed(j, k, "%s", (char *)v);
				}
			}
			g_hash_table_unref(bad);
		}
		run_clear(&r);
		break;
	}
	g_free(j->password);
	j->password = g_strdup(pw);

	ar_job_set_phase(j, AR_PHASE_FINISHING);
	make_safe(j, stage, stage, "");
	/* With a selection from an archive folder, that folder's contents
	 * are what goes into place. */
	from_root = j->x.base && *j->x.base ? g_build_filename(stage, j->x.base, NULL) :
					     g_strdup(stage);
	if (j->x.subfolder) {
		char *name = ex_archive_unique_name(j->x.dest, stem, "");
		char *target = g_build_filename(j->x.dest, name, NULL);
		char *inner = g_build_filename(stage, stem, NULL);
		DIR *d = opendir(stage);
		struct dirent *e;
		int n = 0;

		while (d && (e = readdir(d)))
			if (strcmp(e->d_name, ".") && strcmp(e->d_name, ".."))
				n++;
		if (d)
			closedir(d);
		/* One folder of the archive's own name: that folder, not
		 * nested in another of the same name. */
		if (n == 1 && lstat(inner, &st) == 0 && S_ISDIR(st.st_mode) &&
		    rename(inner, target) == 0) {
			rmdir(stage);
		} else if (rename(stage, target) != 0) {
			ar_job_fail(j, "The folder %s cannot be created: %s", target,
				    g_strerror(errno));
			g_free(name);
			g_free(target);
			g_free(inner);
			goto out;
		}
		g_clear_pointer(&stage, g_free);
		j->root = g_strdup(target);
		j->made_root = g_strdup(target);
		j->output = target;
		g_free(name);
		g_free(inner);
	} else {
		DIR *d = opendir(from_root);
		GPtrArray *names = g_ptr_array_new_with_free_func(g_free);
		struct dirent *e;
		gboolean go = TRUE;

		j->root = g_strdup(j->x.dest);
		j->output = g_strdup(j->x.dest);
		while (d && (e = readdir(d)))
			if (strcmp(e->d_name, ".") && strcmp(e->d_name, ".."))
				g_ptr_array_add(names, g_strdup(e->d_name));
		if (d)
			closedir(d);
		g_ptr_array_sort(names, by_name);
		for (guint i = 0; i < names->len && go; i++) {
			char *from = g_build_filename(from_root, names->pdata[i], NULL);
			char *to = g_build_filename(j->root, names->pdata[i], NULL);

			go = move_into(j, from, to, names->pdata[i]);
			g_free(from);
			g_free(to);
		}
		g_ptr_array_unref(names);
	}
	ar_job_progress(j, total ? total : 100, total, asize);
	g_mutex_lock(&j->lock);
	j->p.files = MAX(j->p.files, files);
	g_mutex_unlock(&j->lock);

out:
	if (stage) {
		ar_remove_tree(stage);
		g_free(stage);
	}
	if (ar_job_cancelled(j) && !j->keep)
		ar_undo_created(j);
	if (list_path) {
		unlink(list_path);
		g_free(list_path);
	}
	if (include_path) {
		unlink(include_path);
		g_free(include_path);
	}
	g_free(from_root);
	if (items)
		g_ptr_array_unref(items);
	if (links)
		g_hash_table_unref(links);
	g_string_free(exclude, TRUE);
	secret_free(pw);
	g_free(stem);
	g_free(base);
}

/* ---- listing ------------------------------------------------------------------------------- */

void ar_7z_list(ArJob *j)
{
	char *base = g_path_get_basename(j->x.archive);
	char *pw = g_strdup(j->x.password);
	GHashTable *head = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	GPtrArray *items;
	gboolean asked = FALSE;
	struct stat st;
	const char *v;

	ar_job_set_phase(j, AR_PHASE_PREPARING);
	if (stat(j->x.archive, &st) != 0) {
		ar_job_fail(j, "%s cannot be read: %s", base, g_strerror(errno));
		goto out;
	}
	ar_job_set_total(j, (guint64)st.st_size, 0, 0);
	j->info.size = (guint64)st.st_size;
	j->info.solid = -1;
	items = list_archive(j, &pw, head, &asked);
	if (!items)
		goto out;
	ar_job_set_phase(j, AR_PHASE_RUNNING);
	v = g_hash_table_lookup(head, "Type");
	j->info.format = v ? g_strdup_printf("%s archive", v) :
			     g_strdup(ex_archive_type_label(ex_archive_probe(j->x.archive)));
	if (v) {
		char *up = g_ascii_strup(v, -1);

		g_free(j->info.format);
		j->info.format = g_strdup_printf("%s archive", up);
		g_free(up);
	}
	v = g_hash_table_lookup(head, "Method");
	j->info.method = v && *v ? g_strdup(v) : NULL;
	v = g_hash_table_lookup(head, "Solid");
	j->info.solid = v ? *v == '+' : -1;
	v = g_hash_table_lookup(head, "Comment");
	j->info.comment = v && *v ? g_strdup(v) : NULL;
	j->info.encrypted_names = asked;
	for (guint i = 0; i < items->len; i++) {
		Item *it = items->pdata[i];
		char *clean = ar_clean_path(it->path);
		ArEntry *e;

		if (!clean)
			continue;
		e = g_new0(ArEntry, 1);
		e->path = clean;
		e->dir = it->dir;
		e->link = it->link;
		e->encrypted = it->encrypted;
		e->size = it->size;
		e->packed = it->packed;
		e->packed_known = it->packed_known;
		e->mtime = it->mtime;
		e->method = g_strdup(it->method);
		g_ptr_array_add(j->entries, e);
		if (e->dir) {
			j->info.folders++;
		} else {
			j->info.files++;
			j->info.unpacked += e->size;
		}
		if (e->encrypted)
			j->info.encrypted = TRUE;
	}
	g_ptr_array_unref(items);
	g_free(j->password);
	j->password = g_strdup(pw);
	ar_job_progress(j, (guint64)st.st_size, j->info.unpacked, (guint64)st.st_size);
out:
	g_hash_table_unref(head);
	secret_free(pw);
	g_free(base);
}

static void t_progress(Run *r, int pct, guint files, const char *name)
{
	XProgress *x = r->data;

	ar_job_progress(r->j, x->packed * (guint64)pct / 100,
			x->total * (guint64)pct / 100, x->packed * (guint64)pct / 100);
	g_mutex_lock(&r->j->lock);
	if (files > r->j->p.files)
		r->j->p.files = files;
	g_mutex_unlock(&r->j->lock);
	if (name)
		ar_job_set_current(r->j, name);
}

void ar_7z_test_job(ArJob *j)
{
	char *base = g_path_get_basename(j->x.archive);
	char *pw = g_strdup(j->x.password);
	GPtrArray *items;
	guint64 total = 0;
	guint encrypted = 0;
	struct stat st;

	ar_job_set_phase(j, AR_PHASE_PREPARING);
	if (stat(j->x.archive, &st) != 0) {
		ar_job_fail(j, "%s cannot be read: %s", base, g_strerror(errno));
		goto out;
	}
	ar_job_set_total(j, (guint64)st.st_size, 0, 0);
	items = list_archive(j, &pw, NULL, NULL);
	if (!items)
		goto out;
	for (guint i = 0; i < items->len; i++) {
		Item *it = items->pdata[i];

		if (!it->dir) {
			total += it->size;
			encrypted += it->encrypted;
		}
	}
	ar_job_set_total(j, (guint64)st.st_size, total, 0);
	if (encrypted && !pw) {
		pw = ar_job_ask_password(j, NULL, FALSE);
		if (!pw) {
			ar_job_cancel(j, FALSE);
			g_ptr_array_unref(items);
			goto out;
		}
	}
	ar_job_set_phase(j, AR_PHASE_RUNNING);
	for (int tries = 0; tries < 50; tries++) {
		const char *args[] = { "t", "-bso0", "-bse2", "-bsp1", "-sccUTF-8",
				       "--", j->x.archive, NULL };
		XProgress xp = { .total = total, .packed = (guint64)st.st_size };
		Run r = { .j = j, .progress = t_progress, .data = &xp };
		char *input = pw ? password_input(pw, 1) : NULL;
		GError *e = NULL;
		GHashTable *bad;
		gboolean whole = FALSE;
		guint wrong = 0;

		if (!run_7z(&r, args, NULL, input, &e)) {
			if (e) {
				ar_job_fail(j, "7-Zip cannot be started: %s", e->message);
				g_error_free(e);
			}
			secret_free(input);
			run_clear(&r);
			break;
		}
		secret_free(input);
		if (ar_job_cancelled(j) || r.status == 0) {
			run_clear(&r);
			break;
		}
		bad = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
		parse_errors(&r, items, bad, &whole, &wrong);
		if (wrong && wrong >= encrypted && !whole) {
			g_hash_table_unref(bad);
			run_clear(&r);
			secret_free(pw);
			pw = ar_job_ask_password(j, NULL, TRUE);
			if (!pw) {
				ar_job_cancel(j, FALSE);
				break;
			}
			continue;
		}
		if (whole || !g_hash_table_size(bad)) {
			char *m = message(&r);

			ar_job_fail(j, "%s is damaged: %s", base, m);
			g_free(m);
		} else {
			GHashTableIter it;
			gpointer k, v;

			g_hash_table_iter_init(&it, bad);
			while (g_hash_table_iter_next(&it, &k, &v))
				ar_job_entry_failed(j, k, "%s", (char *)v);
		}
		g_hash_table_unref(bad);
		run_clear(&r);
		break;
	}
	g_ptr_array_unref(items);
	if (!ar_job_cancelled(j) && !j->error)
		ar_job_progress(j, (guint64)st.st_size, total, (guint64)st.st_size);
	g_free(j->password);
	j->password = g_strdup(pw);
out:
	secret_free(pw);
	g_free(base);
}

/* ---- testing ------------------------------------------------------------------------------------- */

gboolean ar_7z_test(ArJob *j, const char *path, GError **error)
{
	const char *args[] = { "t", "-bso0", "-bse2", "-sccUTF-8", "--", path, NULL };
	Run r = { .j = j };
	char *input = j->c.password ? password_input(j->c.password, 1) : NULL;
	gboolean ok = run_7z(&r, args, NULL, input, error) && r.status == 0;

	if (!ok && error && !*error) {
		char *m = message(&r);

		g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED, "%s", m);
		g_free(m);
	}
	secret_free(input);
	run_clear(&r);
	return ok;
}

/* ---- packing -------------------------------------------------------------------------------------- */

typedef struct {
	guint64 total;
	const char *tmp;
} CProgress;

static void c_progress(Run *r, int pct, guint files, const char *name)
{
	CProgress *c = r->data;
	guint64 total = c->total ? c->total : 100;
	guint64 done = total * (guint64)pct / 100;
	struct stat st;

	ar_job_progress(r->j, done, done,
			c->tmp && stat(c->tmp, &st) == 0 ? (guint64)st.st_size : 0);
	g_mutex_lock(&r->j->lock);
	if (files > r->j->p.files)
		r->j->p.files = files;
	g_mutex_unlock(&r->j->lock);
	if (name)
		ar_job_set_current(r->j, name);
}

/* 7-Zip keeps the paths it is given: "docs/2026/a.txt" is stored as
 * that.  Items going into a folder of the archive are named through a
 * stage, a private folder next to the archive: the folder's path made in
 * it, and under it the items as hard links -- copies where they are on
 * another drive -- links as links, folders with their modes and dates.
 * (7-Zip takes a link on the way to an item for the item's own.) */
static gboolean stage_copy(const char *from, const char *to)
{
	GFile *a = g_file_new_for_path(from), *b = g_file_new_for_path(to);
	gboolean ok = g_file_copy(a, b, G_FILE_COPY_NOFOLLOW_SYMLINKS |
					     G_FILE_COPY_ALL_METADATA,
				  NULL, NULL, NULL, NULL);

	g_object_unref(a);
	g_object_unref(b);
	return ok;
}

static gboolean stage_fill(ArJob *j, const char *stage, GPtrArray *inputs)
{
	char *top = g_build_filename(stage, j->c.into, NULL);
	gboolean ok = g_mkdir_with_parents(top, 0700) == 0;

	g_free(top);
	if (!ok) {
		ar_job_fail(j, "The items cannot be put into %s: %s", j->c.into,
			    g_strerror(errno));
		return FALSE;
	}
	for (guint i = 0; i < inputs->len && ok; i++) {
		const ArInput *in = inputs->pdata[i];
		char *to = g_build_filename(stage, in->name, NULL);

		if (!ar_job_go_on(j)) {
			g_free(to);
			return FALSE;
		}
		if (in->is_dir) {
			ok = mkdir(to, 0700) == 0 || errno == EEXIST;
		} else if (in->is_link) {
			char *t = g_file_read_link(in->abs, NULL);

			ok = t && symlink(t, to) == 0;
			g_free(t);
		} else {
			ok = link(in->abs, to) == 0 || stage_copy(in->abs, to);
		}
		if (!ok)
			ar_job_fail(j, "%s cannot be prepared for 7-Zip: %s", in->name,
				    g_strerror(errno));
		g_free(to);
	}
	/* The folders' modes and dates, and the links' dates, once all is in
	 * them: the deepest first. */
	for (guint i = inputs->len; ok && i-- > 0;) {
		const ArInput *in = inputs->pdata[i];
		char *to = g_build_filename(stage, in->name, NULL);
		struct stat st;

		if ((in->is_dir || in->is_link) && lstat(in->abs, &st) == 0) {
			struct timespec t[2] = { st.st_atim, st.st_mtim };

			if (in->is_dir)
				chmod(to, st.st_mode & 07777);
			utimensat(AT_FDCWD, to, t, AT_SYMLINK_NOFOLLOW);
		}
		g_free(to);
	}
	return ok;
}

/* The stage away again: only the links and copies in it go (folders made
 * writable first), never what they were made from. */
static void unstage(char *stage, GPtrArray *inputs)
{
	for (guint i = 0; inputs && i < inputs->len; i++) {
		const ArInput *in = inputs->pdata[i];

		if (in->is_dir) {
			char *to = g_build_filename(stage, in->name, NULL);

			chmod(to, 0700);
			g_free(to);
		}
	}
	ar_remove_tree(stage);
	g_free(stage);
}

void ar_7z_create(ArJob *j)
{
	char *dir = g_path_get_dirname(j->c.output);
	char *outname = g_path_get_basename(j->c.output);
	char *base = ar_inputs_base(j->c.inputs);
	char *tmp = NULL;
	struct stat st, out_st;
	gboolean exists = lstat(j->c.output, &out_st) == 0;
	gboolean update = exists && j->c.update != AR_UPDATE_OVERWRITE;
	GPtrArray *inputs = NULL;
	GPtrArray *args = g_ptr_array_new_with_free_func(g_free);
	guint64 total = 0;
	guint files = 0;
	gboolean pw = j->c.password && *j->c.password;
	Run r = { .j = j, .progress = c_progress };
	CProgress cp = { 0 };
	char *input = NULL;
	char *stage = NULL;
	GError *err = NULL;

	ar_job_set_phase(j, AR_PHASE_PREPARING);
	if (exists && S_ISDIR(out_st.st_mode)) {
		ar_job_fail(j, "%s is a folder.", outname);
		goto out;
	}
	if (update && ex_archive_probe(j->c.output) != EX_ARCHIVE_7Z) {
		ar_job_fail(j, "%s exists and is not a 7z archive that can be "
			    "updated.", outname);
		goto out;
	}
	for (char **in = j->c.inputs; *in; in++) {
		char *d = g_path_get_dirname(*in);

		if (strcmp(d, base)) {
			g_free(d);
			ar_job_fail(j, "7z archives are made of items from one folder.");
			goto out;
		}
		g_free(d);
		if (exists && stat(*in, &st) == 0 && st.st_dev == out_st.st_dev &&
		    st.st_ino == out_st.st_ino) {
			ar_job_fail(j, "The archive cannot be packed into itself.");
			goto out;
		}
	}
	if (exists)
		g_array_append_vals(j->skip, &(ArFileId){ out_st.st_dev, out_st.st_ino }, 1);
	if (j->c.into) {
		/* Made before the items are looked at: never one of them. */
		stage = ar_temp_path(dir);
		if (mkdir(stage, 0700) != 0) {
			ar_job_fail(j, "The items cannot be put into %s: %s", j->c.into,
				    g_strerror(errno));
			g_clear_pointer(&stage, g_free);
			goto out;
		}
		if (stat(stage, &st) == 0)
			g_array_append_vals(j->skip, &(ArFileId){ st.st_dev, st.st_ino }, 1);
	}
	inputs = ar_walk_inputs(j, j->c.inputs, &total);
	for (guint i = 0; i < inputs->len; i++)
		if (!((ArInput *)inputs->pdata[i])->is_dir)
			files++;
	ar_job_set_total(j, total ? total : 100, total, files);
	if (ar_job_cancelled(j))
		goto out;

	if (stage && !stage_fill(j, stage, inputs))
		goto out;
	tmp = ar_temp_path(dir);
	cp.total = total;
	cp.tmp = tmp;
	r.data = &cp;

	if (update) {
		const char *how;

		switch (j->c.update) {
		case AR_UPDATE_UPDATE_ADD:
			how = "-up1q1r2x1y2z1w2!";
			break;
		case AR_UPDATE_FRESHEN:
			how = "-up1q1r0x1y2z1w2!";
			break;
		default:
			how = "-up1q1r2x2y2z2w2!";
			break;
		}
		g_ptr_array_add(args, g_strdup("u"));
		g_ptr_array_add(args, g_strdup("-u-"));
		g_ptr_array_add(args, g_strconcat(how, tmp, NULL));
	} else {
		g_ptr_array_add(args, g_strdup("a"));
	}
	g_ptr_array_add(args, g_strdup("-t7z"));
	g_ptr_array_add(args, g_strdup_printf("-mx=%d",
					      ar_level_number("7z", j->c.level)));
	if (pw) {
		g_ptr_array_add(args, g_strdup("-p"));
		if (j->c.encrypt_names)
			g_ptr_array_add(args, g_strdup("-mhe=on"));
	}
	g_ptr_array_add(args, g_strdup("-bso0"));
	g_ptr_array_add(args, g_strdup("-bse2"));
	g_ptr_array_add(args, g_strdup("-bsp1"));
	g_ptr_array_add(args, g_strdup("-sccUTF-8"));
	g_ptr_array_add(args, g_strdup("-scsUTF-8"));
	g_ptr_array_add(args, g_strdup("-spd"));
	g_ptr_array_add(args, g_strdup("-snl"));
	/* The archive saved inside a folder being packed stays out of it (a
	 * stage holds only what is packed). */
	if (!stage && g_str_has_prefix(j->c.output, base) &&
	    j->c.output[strlen(base)] == '/')
		g_ptr_array_add(args, g_strconcat("-xr-!",
						  j->c.output + strlen(base) + 1, NULL));
	g_ptr_array_add(args, g_strdup("--"));
	g_ptr_array_add(args, g_strdup(update ? j->c.output : tmp));
	for (char **in = j->c.inputs; *in; in++) {
		char *name = g_path_get_basename(*in);

		g_ptr_array_add(args, stage ? g_strconcat(j->c.into, "/", name, NULL) :
					      g_strdup(name));
		g_free(name);
	}
	g_ptr_array_add(args, NULL);

	/* 7-Zip asks for a new password twice (and an old archive's once
	 * more, which the same answers satisfy). */
	if (pw)
		input = password_input(j->c.password, 3);
	ar_job_set_phase(j, AR_PHASE_RUNNING);
	if (!run_7z(&r, (const char *const *)args->pdata, stage ? stage : base,
		    input, &err)) {
		if (err) {
			ar_job_fail(j, "7-Zip cannot be started: %s", err->message);
			g_clear_error(&err);
		}
		goto out;
	}
	if (ar_job_cancelled(j))
		goto out;
	if (r.status != 0 && r.status != 1) {
		char *m = message(&r);

		if (strstr(m, "No space") || strstr(m, "no space"))
			ar_job_fail(j, "The drive is full: %s", m);
		else if (update && wants_password(&r))
			ar_job_fail(j, "%s is encrypted: enter its password to "
				    "update it.", outname);
		else
			ar_job_fail(j, "The archive cannot be written: %s", m);
		g_free(m);
		goto out;
	}
	if (r.status == 1) {
		char *m = message(&r);

		ar_job_entry_failed(j, outname, "%s", m);
		g_free(m);
	}
	ar_job_set_phase(j, AR_PHASE_FINISHING);
	{
		char *final = g_strdup(j->c.output);

		if (!exists && lstat(final, &st) == 0) {
			char *n = ex_archive_unique_name(dir, outname, ".7z");

			g_free(final);
			final = g_build_filename(dir, n, NULL);
			g_free(n);
		}
		if (rename(tmp, final) != 0) {
			ar_job_fail(j, "The archive cannot be saved as %s: %s", final,
				    g_strerror(errno));
			g_free(final);
			goto out;
		}
		g_clear_pointer(&tmp, g_free);
		j->output = final;
		if (stat(final, &st) == 0)
			ar_job_progress(j, total ? total : 100, total, (guint64)st.st_size);
	}

out:
	run_clear(&r);
	if (tmp) {
		unlink(tmp);
		g_free(tmp);
	}
	if (stage)
		unstage(stage, inputs);
	secret_free(input);
	if (inputs)
		g_ptr_array_unref(inputs);
	g_ptr_array_unref(args);
	g_free(base);
	g_free(dir);
	g_free(outname);
}

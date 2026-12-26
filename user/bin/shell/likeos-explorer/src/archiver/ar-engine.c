// LikeOS Archiver: the engine -- jobs, their thread, and what both
// backends share.
//
// Copyright (C) 2026 The LikeOS Project

#include "archiver/ar-private.h"
#include "backend/ex-archive.h"

#include <gio/gio.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <langinfo.h>
#include <locale.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

/* ---- the process ---------------------------------------------------------------- */

void ar_engine_init(void)
{
	const char *cs;

	/* Names are UTF-8 in every archive this program writes, and the
	 * conversions libarchive makes follow the character type locale. */
	setlocale(LC_ALL, "");
	cs = nl_langinfo(CODESET);
	if (!cs || (g_ascii_strcasecmp(cs, "UTF-8") && g_ascii_strcasecmp(cs, "utf8"))) {
		if (!setlocale(LC_CTYPE, "C.UTF-8"))
			setlocale(LC_CTYPE, "en_US.UTF-8");
	}
}

/* ---- options ---------------------------------------------------------------- */

static void copy_extract(ArExtractOptions *d, const ArExtractOptions *s)
{
	*d = *s;
	d->archive = g_strdup(s->archive);
	d->dest = g_strdup(s->dest);
	d->password = g_strdup(s->password);
	d->only = g_strdupv(s->only);
	d->base = g_strdup(s->base);
}

static void copy_create(ArCreateOptions *d, const ArCreateOptions *s)
{
	*d = *s;
	d->inputs = g_strdupv(s->inputs);
	d->output = g_strdup(s->output);
	d->format = g_strdup(s->format);
	d->password = g_strdup(s->password);
	d->into = s->into && *s->into ? g_strdup(s->into) : NULL;
}

static void secret_free(char *s)
{
	if (s) {
		memset(s, 0, strlen(s));
		g_free(s);
	}
}

static ArJob *job_new(const ArHandler *h, gpointer data)
{
	ArJob *j = g_new0(ArJob, 1);

	j->ref = 1;
	if (h)
		j->h = *h;
	j->data = data;
	g_mutex_init(&j->lock);
	g_cond_init(&j->cond);
	j->failures = g_ptr_array_new_with_free_func(g_free);
	j->created = g_ptr_array_new_with_free_func(g_free);
	j->skip = g_array_new(FALSE, FALSE, sizeof(ArFileId));
	j->result = AR_RESULT_RUNNING;
	return j;
}

ArJob *ar_job_new_extract(const ArExtractOptions *o, const ArHandler *h,
			  gpointer data)
{
	ArJob *j = job_new(h, data);

	j->extract = TRUE;
	j->kind = AR_KIND_EXTRACT;
	copy_extract(&j->x, o);
	j->overwrite = o->overwrite;
	return j;
}

static ArJob *reader_job(const ArExtractOptions *o, const ArHandler *h,
			 gpointer data, ArKind kind)
{
	ArJob *j = job_new(h, data);
	ArExtractOptions x = { .archive = o->archive, .password = o->password,
			       .backend = o->backend };

	j->extract = TRUE;
	j->kind = kind;
	copy_extract(&j->x, &x);
	j->entries = g_ptr_array_new_with_free_func((GDestroyNotify)ar_entry_free);
	return j;
}

ArJob *ar_job_new_list(const ArExtractOptions *o, const ArHandler *h,
		       gpointer data)
{
	return reader_job(o, h, data, AR_KIND_LIST);
}

ArJob *ar_job_new_test(const ArExtractOptions *o, const ArHandler *h,
		       gpointer data)
{
	return reader_job(o, h, data, AR_KIND_TEST);
}

void ar_entry_free(ArEntry *e)
{
	g_free(e->path);
	g_free(e->method);
	g_free(e);
}

ArJob *ar_job_new_create(const ArCreateOptions *o, const ArHandler *h,
			 gpointer data)
{
	ArJob *j = job_new(h, data);

	j->kind = AR_KIND_CREATE;
	copy_create(&j->c, o);
	return j;
}

ArJob *ar_job_ref(ArJob *j)
{
	g_atomic_int_inc(&j->ref);
	return j;
}

void ar_job_unref(ArJob *j)
{
	if (!j || !g_atomic_int_dec_and_test(&j->ref))
		return;
	if (j->thread)
		g_thread_join(j->thread);
	g_free(j->x.archive);
	g_free(j->x.dest);
	secret_free(j->x.password);
	g_strfreev(j->x.only);
	g_free(j->x.base);
	if (j->entries)
		g_ptr_array_unref(j->entries);
	g_free(j->info.format);
	g_free(j->info.method);
	g_free(j->info.comment);
	g_strfreev(j->c.inputs);
	g_free(j->c.output);
	g_free(j->c.format);
	g_free(j->c.into);
	secret_free(j->c.password);
	secret_free(j->password);
	g_free(j->p.current);
	g_free(j->error);
	g_ptr_array_unref(j->failures);
	g_ptr_array_unref(j->created);
	g_array_unref(j->skip);
	g_free(j->output);
	g_free(j->root);
	g_free(j->made_root);
	g_mutex_clear(&j->lock);
	g_cond_clear(&j->cond);
	g_free(j);
}

gboolean ar_job_is_extract(ArJob *j)
{
	return j->extract;
}

/* ---- the thread --------------------------------------------------------------- */

const char *ar_7zip_program(void)
{
	static char *prog;
	static gsize once;

	if (g_once_init_enter(&once)) {
		const char *env = g_getenv("AR_7ZIP");

		if (env && *env)
			prog = g_strdup(env);
		else if (!(prog = g_find_program_in_path("7zz")))
			prog = g_find_program_in_path("7z");
		g_once_init_leave(&once, 1);
	}
	return prog;
}

ArBackend ar_backend_for_archive(const char *archive)
{
	switch (ex_archive_probe(archive)) {
	case EX_ARCHIVE_RAR:
	case EX_ARCHIVE_7Z:
	case EX_ARCHIVE_ARJ:
		return ar_7zip_program() ? AR_BACKEND_7ZIP : AR_BACKEND_LIBARCHIVE;
	default:
		return AR_BACKEND_LIBARCHIVE;
	}
}

gboolean ar_format_can_encrypt(const char *format)
{
	if (!format)
		return FALSE;
	if (!strcmp(format, "zip"))
		return TRUE;
	if (!strcmp(format, "7z"))
		return ar_7zip_program() != NULL;
	return FALSE;
}

static void trash(ArJob *j, const char *path)
{
	GFile *f = g_file_new_for_path(path);
	GError *e = NULL;

	if (!g_file_trash(f, NULL, &e)) {
		char *base = g_path_get_basename(path);

		ar_job_entry_failed(j, base, "not moved to the Trash: %s",
				    e->message);
		g_free(base);
		g_error_free(e);
	}
	g_object_unref(f);
}

static void run_backend(ArJob *j, ArBackend b)
{
	switch (j->kind) {
	case AR_KIND_LIST:
		b == AR_BACKEND_7ZIP ? ar_7z_list(j) : ar_la_list(j);
		break;
	case AR_KIND_TEST:
		b == AR_BACKEND_7ZIP ? ar_7z_test_job(j) : ar_la_test_job(j);
		break;
	default:
		b == AR_BACKEND_7ZIP ? ar_7z_extract(j) : ar_la_extract(j);
		break;
	}
}

static void run_extract(ArJob *j)
{
	ArBackend b = j->x.backend;

	if (b == AR_BACKEND_AUTO)
		b = ar_backend_for_archive(j->x.archive);
	if (b == AR_BACKEND_7ZIP && !ar_7zip_program())
		b = AR_BACKEND_LIBARCHIVE;
	j->backend = b;
	if (b == AR_BACKEND_7ZIP) {
		run_backend(j, b);
		return;
	}
	run_backend(j, b);
	/* Something libarchive does not read: 7-Zip may. */
	if (j->unrecognized && ar_7zip_program() &&
	    j->x.backend == AR_BACKEND_AUTO && !ar_job_cancelled(j)) {
		g_clear_pointer(&j->error, g_free);
		g_ptr_array_set_size(j->failures, 0);
		j->unrecognized = FALSE;
		j->backend = AR_BACKEND_7ZIP;
		if (j->entries)
			g_ptr_array_set_size(j->entries, 0);
		run_backend(j, AR_BACKEND_7ZIP);
	}
}

static void run_create(ArJob *j)
{
	ArBackend b = j->c.backend;

	if (b == AR_BACKEND_AUTO)
		b = !strcmp(j->c.format, "7z") && ar_7zip_program() ?
			    AR_BACKEND_7ZIP :
			    AR_BACKEND_LIBARCHIVE;
	j->backend = b;
	if (b == AR_BACKEND_7ZIP)
		ar_7z_create(j);
	else
		ar_la_create(j);
}

static gpointer run(gpointer data)
{
	ArJob *j = data;
	ArResult r;

	j->started_us = g_get_monotonic_time();
	if (j->extract)
		run_extract(j);
	else
		run_create(j);

	if (ar_job_cancelled(j))
		r = AR_RESULT_CANCELLED;
	else if (j->error)
		r = AR_RESULT_FAILED;
	else
		r = j->failures->len ? AR_RESULT_PARTIAL : AR_RESULT_OK;

	/* Deleting what went in: only after a clean finish, to the Trash,
	 * and the new archive read through once first. */
	if (r == AR_RESULT_OK && j->kind == AR_KIND_EXTRACT && j->x.delete_archive) {
		ar_job_set_phase(j, AR_PHASE_FINISHING);
		trash(j, j->x.archive);
	} else if (r == AR_RESULT_OK && !j->extract && j->c.delete_inputs &&
		   j->output) {
		GError *e = NULL;
		gboolean ok;

		ar_job_set_phase(j, AR_PHASE_FINISHING);
		ar_job_set_current(j, NULL);
		ok = j->backend == AR_BACKEND_7ZIP ?
			     ar_7z_test(j, j->output, &e) :
			     ar_la_test(j, j->output, &e);
		if (!ok) {
			ar_job_entry_failed(j, j->output,
					    "the new archive did not test whole (%s); "
					    "nothing was deleted",
					    e ? e->message : "error");
			g_clear_error(&e);
		} else {
			for (char **in = j->c.inputs; *in; in++)
				trash(j, *in);
		}
	}
	if (r == AR_RESULT_OK && j->failures->len)
		r = AR_RESULT_PARTIAL;

	g_mutex_lock(&j->lock);
	j->result = r;
	j->p.phase = AR_PHASE_DONE;
	if (r == AR_RESULT_OK || r == AR_RESULT_PARTIAL)
		j->p.done = j->p.total;
	g_clear_pointer(&j->p.current, g_free);
	j->done = TRUE;
	g_cond_broadcast(&j->cond);
	g_mutex_unlock(&j->lock);
	if (j->h.finished)
		j->h.finished(j, j->data);
	return NULL;
}

void ar_job_start(ArJob *j)
{
	g_return_if_fail(!j->thread);
	j->thread = g_thread_new("archiver", run, j);
}

void ar_job_wait(ArJob *j)
{
	g_mutex_lock(&j->lock);
	while (!j->done)
		g_cond_wait(&j->cond, &j->lock);
	g_mutex_unlock(&j->lock);
}

/* ---- control ------------------------------------------------------------------- */

void ar_job_set_paused(ArJob *j, gboolean paused)
{
	g_mutex_lock(&j->lock);
	j->paused = paused;
	j->p.paused = paused;
	if (j->child > 0)
		kill(j->child, paused ? SIGSTOP : SIGCONT);
	g_cond_broadcast(&j->cond);
	g_mutex_unlock(&j->lock);
}

void ar_job_cancel(ArJob *j, gboolean keep)
{
	g_mutex_lock(&j->lock);
	j->keep = keep;
	g_atomic_int_set(&j->cancelled, 1);
	j->paused = FALSE;
	j->p.paused = FALSE;
	if (j->child > 0) {
		kill(j->child, SIGCONT);
		kill(j->child, SIGTERM);
	}
	g_cond_broadcast(&j->cond);
	g_mutex_unlock(&j->lock);
}

void ar_job_set_background(ArJob *j, gboolean background)
{
	g_mutex_lock(&j->lock);
	j->background = background;
	if (j->child > 0)
		setpriority(PRIO_PROCESS, (id_t)j->child, background ? 10 : 0);
	g_mutex_unlock(&j->lock);
}

/* On the job's thread: a lower priority for it (and raised again when
 * the system lets a user do so). */
void ar_job_apply_priority(ArJob *j)
{
	gboolean want;

	g_mutex_lock(&j->lock);
	want = j->background;
	g_mutex_unlock(&j->lock);
	if (want != j->applied_background) {
		j->applied_background = want;
		setpriority(PRIO_PROCESS, 0, want ? 10 : 0);
	}
}

gboolean ar_job_cancelled(ArJob *j)
{
	return g_atomic_int_get(&j->cancelled) != 0;
}

gboolean ar_job_go_on(ArJob *j)
{
	g_mutex_lock(&j->lock);
	while (j->paused && !g_atomic_int_get(&j->cancelled))
		g_cond_wait(&j->cond, &j->lock);
	g_mutex_unlock(&j->lock);
	ar_job_apply_priority(j);
	return !ar_job_cancelled(j);
}

/* ---- progress ------------------------------------------------------------------- */

void ar_job_get_progress(ArJob *j, ArProgress *p)
{
	g_mutex_lock(&j->lock);
	*p = j->p;
	p->current = g_strdup(j->p.current);
	g_mutex_unlock(&j->lock);
}

void ar_progress_clear(ArProgress *p)
{
	g_clear_pointer(&p->current, g_free);
}

void ar_job_set_current(ArJob *j, const char *name)
{
	g_mutex_lock(&j->lock);
	g_free(j->p.current);
	j->p.current = g_strdup(name);
	g_mutex_unlock(&j->lock);
}

void ar_job_progress(ArJob *j, guint64 done, guint64 unpacked, guint64 packed)
{
	g_mutex_lock(&j->lock);
	/* The bar never goes back. */
	if (done > j->p.done)
		j->p.done = MIN(done, j->p.total ? j->p.total : done);
	j->p.unpacked = unpacked;
	j->p.packed = packed;
	g_mutex_unlock(&j->lock);
}

void ar_job_set_total(ArJob *j, guint64 total, guint64 unpacked_total,
		      guint files_total)
{
	g_mutex_lock(&j->lock);
	/* Never an empty bar: an archive of folders alone still fills it. */
	j->p.total = MAX(total, 1);
	j->p.unpacked_total = unpacked_total;
	j->p.files_total = files_total;
	g_mutex_unlock(&j->lock);
}

void ar_job_file_done(ArJob *j)
{
	g_mutex_lock(&j->lock);
	j->p.files++;
	g_mutex_unlock(&j->lock);
}

void ar_job_set_phase(ArJob *j, ArPhase ph)
{
	g_mutex_lock(&j->lock);
	j->p.phase = ph;
	g_mutex_unlock(&j->lock);
}

/* ---- results --------------------------------------------------------------------- */

ArResult ar_job_result(ArJob *j)
{
	ArResult r;

	g_mutex_lock(&j->lock);
	r = j->done ? j->result : AR_RESULT_RUNNING;
	g_mutex_unlock(&j->lock);
	return r;
}

const char *ar_job_error(ArJob *j)
{
	return j->error;
}

GPtrArray *ar_job_failures(ArJob *j)
{
	return j->failures;
}

const char *ar_job_output(ArJob *j)
{
	return j->output;
}

ArBackend ar_job_backend(ArJob *j)
{
	return j->backend;
}

GPtrArray *ar_job_entries(ArJob *j)
{
	return j->entries;
}

const ArInfo *ar_job_info(ArJob *j)
{
	return &j->info;
}

const char *ar_job_password(ArJob *j)
{
	return j->password ? j->password : j->x.password;
}

char *ar_selected(ArJob *j, const char *rel)
{
	gboolean in = !j->x.only;
	gsize n;

	for (char **o = j->x.only; o && *o && !in; o++) {
		n = strlen(*o);
		in = !strcmp(rel, *o) || (!strncmp(rel, *o, n) && rel[n] == '/');
	}
	if (!in)
		return NULL;
	if (j->x.base && *j->x.base) {
		n = strlen(j->x.base);
		if (strncmp(rel, j->x.base, n) || rel[n] != '/')
			return NULL;
		return g_strdup(rel + n + 1);
	}
	return g_strdup(rel);
}

void ar_job_fail(ArJob *j, const char *fmt, ...)
{
	va_list ap;

	if (j->error)
		return; /* the first reason is the one that counts */
	va_start(ap, fmt);
	j->error = g_strdup_vprintf(fmt, ap);
	va_end(ap);
}

void ar_job_entry_failed(ArJob *j, const char *name, const char *fmt, ...)
{
	va_list ap;
	char *why;

	va_start(ap, fmt);
	why = g_strdup_vprintf(fmt, ap);
	va_end(ap);
	g_ptr_array_add(j->failures, g_strdup_printf("%s: %s", name, why));
	g_free(why);
	g_mutex_lock(&j->lock);
	j->p.errors++;
	g_mutex_unlock(&j->lock);
}

/* ---- questions --------------------------------------------------------------------- */

static void set_waiting(ArJob *j, gboolean w)
{
	g_mutex_lock(&j->lock);
	j->p.waiting = w;
	g_mutex_unlock(&j->lock);
}

char *ar_job_ask_password(ArJob *j, const char *entry, gboolean wrong)
{
	char *pw = NULL;

	if (ar_job_cancelled(j) || !j->h.ask_password)
		return NULL;
	set_waiting(j, TRUE);
	pw = j->h.ask_password(j, j->x.archive ? j->x.archive : j->c.output,
			       entry, wrong, j->data);
	set_waiting(j, FALSE);
	return pw;
}

ArAnswer ar_job_ask_conflict(ArJob *j, const ArConflict *c)
{
	ArAnswer a;

	if (ar_job_cancelled(j))
		return AR_ANSWER_CANCEL;
	if (!j->h.ask_conflict)
		return AR_ANSWER_NO;
	set_waiting(j, TRUE);
	a = j->h.ask_conflict(j, c, j->data);
	set_waiting(j, FALSE);
	return a;
}

/* ---- paths ----------------------------------------------------------------------- */

char *ar_clean_path(const char *p)
{
	char **parts;
	GString *out;

	if (!p || !*p || p[0] == '/')
		return NULL;
	parts = g_strsplit(p, "/", -1);
	out = g_string_new(NULL);
	for (char **s = parts; *s; s++) {
		if (!**s || !strcmp(*s, "."))
			continue;
		if (!strcmp(*s, "..")) {
			g_strfreev(parts);
			g_string_free(out, TRUE);
			return NULL;
		}
		if (out->len)
			g_string_append_c(out, '/');
		g_string_append(out, *s);
	}
	g_strfreev(parts);
	if (!out->len) {
		g_string_free(out, TRUE);
		return NULL;
	}
	return g_string_free(out, FALSE);
}

gboolean ar_link_is_safe(const char *entry, const char *target)
{
	int depth = 0;
	char **parts;
	gboolean ok = TRUE;

	if (!target || !*target || target[0] == '/')
		return FALSE;
	/* The folders above the link count as the starting depth. */
	for (const char *s = entry; *s; s++)
		if (*s == '/')
			depth++;
	parts = g_strsplit(target, "/", -1);
	for (char **s = parts; *s && ok; s++) {
		if (!**s || !strcmp(*s, "."))
			continue;
		if (!strcmp(*s, ".."))
			ok = --depth >= 0;
		else
			depth++;
	}
	g_strfreev(parts);
	return ok;
}

char *ar_temp_path(const char *dir)
{
	char *name = g_strdup_printf(AR_TEMP_PREFIX "%08x%04x", g_random_int(),
				     g_random_int() & 0xffff);
	char *p = g_build_filename(dir, name, NULL);

	g_free(name);
	return p;
}

static gboolean remove_at(int parent, const char *name)
{
	struct stat st;

	if (fstatat(parent, name, &st, AT_SYMLINK_NOFOLLOW) != 0)
		return errno == ENOENT;
	if (S_ISDIR(st.st_mode)) {
		int fd = openat(parent, name,
				O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
		DIR *d;
		struct dirent *e;
		gboolean ok = TRUE;

		if (fd < 0)
			return FALSE;
		d = fdopendir(fd);
		if (!d) {
			close(fd);
			return FALSE;
		}
		{
			/* The names first: a folder changing under readdir()
			 * may skip entries. */
			GPtrArray *names = g_ptr_array_new_with_free_func(g_free);

			while ((e = readdir(d)))
				if (strcmp(e->d_name, ".") && strcmp(e->d_name, ".."))
					g_ptr_array_add(names, g_strdup(e->d_name));
			for (guint i = 0; i < names->len; i++)
				ok = remove_at(dirfd(d), names->pdata[i]) && ok;
			g_ptr_array_unref(names);
		}
		closedir(d);
		return unlinkat(parent, name, AT_REMOVEDIR) == 0 && ok;
	}
	return unlinkat(parent, name, 0) == 0;
}

gboolean ar_remove_tree(const char *path)
{
	char *dir = g_path_get_dirname(path);
	char *base = g_path_get_basename(path);
	int fd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	gboolean ok = fd >= 0 && remove_at(fd, base);

	if (fd >= 0)
		close(fd);
	g_free(dir);
	g_free(base);
	return ok;
}

guint64 ar_free_space(const char *dir)
{
	struct statvfs sv;

	if (statvfs(dir, &sv) != 0)
		return G_MAXUINT64;
	return (guint64)sv.f_bavail * (sv.f_frsize ? sv.f_frsize : sv.f_bsize);
}

void ar_note_created(ArJob *j, const char *abs)
{
	g_ptr_array_add(j->created, g_strdup(abs));
}

void ar_note_parents(ArJob *j, const char *abs)
{
	char *dir = g_path_get_dirname(abs);
	GPtrArray *missing = g_ptr_array_new();
	struct stat st;

	/* Up to the first folder that is there; recorded top-down. */
	while (strcmp(dir, "/") && strcmp(dir, ".") && lstat(dir, &st) != 0) {
		char *up = g_path_get_dirname(dir);

		g_ptr_array_add(missing, dir);
		dir = up;
	}
	g_free(dir);
	for (guint i = missing->len; i > 0; i--) {
		g_ptr_array_add(j->created, missing->pdata[i - 1]);
	}
	g_ptr_array_free(missing, TRUE);
}

gboolean ar_make_dirs(ArJob *j, const char *abs, GError **error)
{
	struct stat st;

	if (stat(abs, &st) == 0) {
		if (S_ISDIR(st.st_mode))
			return TRUE;
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_DIRECTORY,
			    "%s is not a folder", abs);
		return FALSE;
	}
	{
		char *probe = g_build_filename(abs, "x", NULL);

		ar_note_parents(j, probe);
		g_free(probe);
	}
	if (g_mkdir_with_parents(abs, 0777) != 0) {
		int e = errno;

		g_set_error(error, G_IO_ERROR, g_io_error_from_errno(e),
			    "%s could not be created: %s", abs, g_strerror(e));
		return FALSE;
	}
	return TRUE;
}

void ar_undo_created(ArJob *j)
{
	if (j->made_root) {
		ar_remove_tree(j->made_root);
		g_ptr_array_set_size(j->created, 0);
		return;
	}
	for (guint i = j->created->len; i > 0; i--) {
		const char *p = j->created->pdata[i - 1];
		struct stat st;

		if (lstat(p, &st) != 0)
			continue;
		/* A folder this job created holds only what the job put
		 * there (7-Zip's folders arrive whole, in one rename). */
		if (S_ISDIR(st.st_mode))
			ar_remove_tree(p);
		else
			unlink(p);
	}
	g_ptr_array_set_size(j->created, 0);
}

/* ---- unpacking: where an entry goes ------------------------------------------------- */

static char *renamed(const char *final)
{
	char *dir = g_path_get_dirname(final);
	char *base = g_path_get_basename(final);
	const char *ext = ex_archive_extension(base);
	char *dot = ext ? NULL : strrchr(base, '.');
	char *name;
	char *out;

	/* "report (2).pdf", "photos (2).tar.gz", ".bashrc (2)". */
	if (!ext && dot && dot != base)
		ext = dot;
	name = ex_archive_unique_name(dir, base, ext ? ext : "");
	out = g_build_filename(dir, name, NULL);
	g_free(name);
	g_free(dir);
	g_free(base);
	return out;
}

ArPlace ar_place(ArJob *j, char **final, const char *entry, gboolean is_dir,
		 guint64 size, gint64 mtime)
{
	struct stat st;
	ArOverwrite mode;

	if (lstat(*final, &st) != 0)
		return AR_PLACE_WRITE;
	if (is_dir) {
		if (S_ISDIR(st.st_mode))
			return AR_PLACE_WRITE; /* merged */
		ar_job_entry_failed(j, entry,
				    "a file of that name is in the way");
		return AR_PLACE_SKIP;
	}
	if (st.st_dev == j->archive_dev && st.st_ino == j->archive_ino) {
		/* Never over the archive being read. */
		char *n = renamed(*final);

		g_free(*final);
		*final = n;
		return AR_PLACE_WRITE;
	}
	if (S_ISDIR(st.st_mode)) {
		ar_job_entry_failed(j, entry,
				    "a folder of that name is in the way");
		return AR_PLACE_SKIP;
	}
	mode = j->overwrite;
	if (mode == AR_OVERWRITE_ASK) {
		ArConflict c = {
			.path = *final,
			.entry = entry,
			.new_size = size,
			.new_mtime = mtime,
			.old_size = (guint64)st.st_size,
			.old_mtime = st.st_mtime,
		};

		switch (ar_job_ask_conflict(j, &c)) {
		case AR_ANSWER_YES:
			mode = AR_OVERWRITE_ALWAYS;
			break;
		case AR_ANSWER_YES_ALL:
			mode = j->overwrite = AR_OVERWRITE_ALWAYS;
			break;
		case AR_ANSWER_NO:
			mode = AR_OVERWRITE_SKIP;
			break;
		case AR_ANSWER_NO_ALL:
			mode = j->overwrite = AR_OVERWRITE_SKIP;
			break;
		case AR_ANSWER_RENAME:
			mode = AR_OVERWRITE_RENAME_NEW;
			break;
		case AR_ANSWER_CANCEL:
		default:
			ar_job_cancel(j, j->keep);
			return AR_PLACE_CANCEL;
		}
	}
	switch (mode) {
	case AR_OVERWRITE_SKIP:
		return AR_PLACE_SKIP;
	case AR_OVERWRITE_RENAME_NEW: {
		char *n = renamed(*final);

		g_free(*final);
		*final = n;
		return AR_PLACE_WRITE;
	}
	case AR_OVERWRITE_RENAME_EXISTING: {
		char *n = renamed(*final);

		if (rename(*final, n) != 0) {
			ar_job_entry_failed(j, entry,
					    "the file there could not be renamed: %s",
					    g_strerror(errno));
			g_free(n);
			return AR_PLACE_SKIP;
		}
		g_free(n);
		return AR_PLACE_WRITE;
	}
	default:
		return AR_PLACE_WRITE;
	}
}

gboolean ar_commit(ArJob *j, const char *tmp, const char *final)
{
	struct stat st;
	gboolean existed = lstat(final, &st) == 0;

	if (rename(tmp, final) != 0)
		return FALSE;
	/* A file replaced is not undone (the old one is gone); a new one is. */
	if (!existed)
		ar_note_created(j, final);
	return TRUE;
}

const char *ar_drive_trouble(int err)
{
	switch (err) {
	case ENOSPC:
	case EDQUOT:
		return "The drive is full";
	case EROFS:
		return "The drive cannot be written to any more (it is read-only)";
	case EIO:
	case EUCLEAN:
	case ENXIO:
	case ENODEV:
		return "The drive reports an error";
	default:
		return NULL;
	}
}

const char *ar_drive_trouble_in(const char *message)
{
	static const struct {
		const char *text;
		int err;
	} known[] = {
		{ "no space left", ENOSPC },
		{ "disk quota exceeded", EDQUOT },
		{ "read-only file system", EROFS },
		{ "input/output error", EIO },
		{ "i/o error", EIO },
		{ "structure needs cleaning", EUCLEAN },
		{ "no such device", ENODEV },
	};
	char *m = g_ascii_strdown(message, -1);
	const char *t = NULL;

	for (guint i = 0; !t && i < G_N_ELEMENTS(known); i++)
		if (strstr(m, known[i].text))
			t = ar_drive_trouble(known[i].err);
	g_free(m);
	return t;
}

void ar_unnest(ArJob *j, const char *stem)
{
	DIR *d = opendir(j->root);
	struct dirent *e;
	char *only = NULL;
	int n = 0;
	struct stat st;

	if (!d) {
		ar_job_fail(j, "The unpacked folder %s cannot be read: %s",
			    j->root, g_strerror(errno));
		return;
	}
	errno = 0;
	while ((e = readdir(d))) {
		if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
			continue;
		if (++n == 1)
			only = g_strdup(e->d_name);
		errno = 0;
	}
	if (errno)
		ar_job_fail(j, "The unpacked folder %s cannot be read: %s",
			    j->root, g_strerror(errno));
	closedir(d);
	if (!j->error && n == 1 && !strcmp(only, stem)) {
		char *inner = g_build_filename(j->root, only, NULL);
		char *parent = g_path_get_dirname(j->root);
		char *tmp = ar_temp_path(parent);

		if (lstat(inner, &st) == 0 && S_ISDIR(st.st_mode) &&
		    rename(inner, tmp) == 0) {
			if (rmdir(j->root) == 0 && rename(tmp, j->root) == 0) {
				/* done: root is now the archive's folder */
			} else {
				/* Put it back as it was. */
				mkdir(j->root, 0777);
				if (rename(tmp, inner) != 0)
					ar_job_fail(j, "The unpacked files could "
						    "not be put into place, they "
						    "are in %s: %s", tmp,
						    g_strerror(errno));
			}
		}
		g_free(inner);
		g_free(parent);
		g_free(tmp);
	}
	g_free(only);
}

/* ---- packing: the inputs ----------------------------------------------------------------- */

void ar_input_free(ArInput *in)
{
	g_free(in->abs);
	g_free(in->name);
	g_free(in);
}

char *ar_inputs_base(char **inputs)
{
	return inputs && inputs[0] ? g_path_get_dirname(inputs[0]) :
				     g_strdup("/");
}

static gboolean skipped(ArJob *j, const struct stat *st)
{
	for (guint i = 0; i < j->skip->len; i++) {
		ArFileId *id = &g_array_index(j->skip, ArFileId, i);

		if (id->dev == st->st_dev && id->ino == st->st_ino)
			return TRUE;
	}
	return FALSE;
}

static int by_name(gconstpointer a, gconstpointer b)
{
	return strcmp(*(const char *const *)a, *(const char *const *)b);
}

static void walk(ArJob *j, GPtrArray *out, const char *abs, const char *name,
		 guint64 *total)
{
	struct stat st;
	ArInput *in;

	if (ar_job_cancelled(j))
		return;
	if (lstat(abs, &st) != 0) {
		ar_job_entry_failed(j, name, "%s", g_strerror(errno));
		return;
	}
	if (skipped(j, &st))
		return;
	if (!S_ISREG(st.st_mode) && !S_ISDIR(st.st_mode) && !S_ISLNK(st.st_mode)) {
		ar_job_entry_failed(j, name, "a special file, left out");
		return;
	}
	in = g_new0(ArInput, 1);
	in->abs = g_strdup(abs);
	in->name = g_strdup(name);
	in->is_dir = S_ISDIR(st.st_mode);
	in->is_link = S_ISLNK(st.st_mode);
	in->size = S_ISREG(st.st_mode) ? (guint64)st.st_size : 0;
	in->mtime = st.st_mtime;
	g_ptr_array_add(out, in);
	*total += in->size;
	if (in->is_dir) {
		DIR *d = opendir(abs);
		GPtrArray *names = g_ptr_array_new_with_free_func(g_free);
		struct dirent *e;

		if (!d) {
			ar_job_entry_failed(j, name, "%s", g_strerror(errno));
			g_ptr_array_unref(names);
			return;
		}
		while ((e = readdir(d)))
			if (strcmp(e->d_name, ".") && strcmp(e->d_name, ".."))
				g_ptr_array_add(names, g_strdup(e->d_name));
		closedir(d);
		g_ptr_array_sort(names, by_name);
		for (guint i = 0; i < names->len; i++) {
			char *ca = g_build_filename(abs, names->pdata[i], NULL);
			char *cn = g_strconcat(name, "/", names->pdata[i], NULL);

			walk(j, out, ca, cn, total);
			g_free(ca);
			g_free(cn);
		}
		g_ptr_array_unref(names);
	}
}

GPtrArray *ar_walk_inputs(ArJob *j, char **inputs, guint64 *total)
{
	GPtrArray *out = g_ptr_array_new_with_free_func((GDestroyNotify)ar_input_free);

	*total = 0;
	for (char **in = inputs; in && *in; in++) {
		char *base = g_path_get_basename(*in);
		/* Under the folder of the archive they go into. */
		char *name = j->c.into ? g_strconcat(j->c.into, "/", base, NULL) :
					 g_strdup(base);

		g_free(base);
		walk(j, out, *in, name, total);
		g_free(name);
	}
	return out;
}

/* ---- levels ---------------------------------------------------------------------------------- */

const char *ar_level_label(ArLevel l)
{
	static const char *const names[] = { "Store", "Fastest", "Fast",
					     "Normal", "Maximum", "Ultra" };

	return (guint)l < G_N_ELEMENTS(names) ? names[l] : "Normal";
}

/* Per format family: the number for each level, -1 where not offered. */
static const int *level_table(const char *format)
{
	/*                               Store Fastest Fast Normal Max Ultra */
	static const int zip[] = { 0, 1, 3, 6, 9, -1 };
	static const int sevenz[] = { 0, 1, 3, 5, 7, 9 };
	static const int gz[] = { -1, 1, 3, 6, 9, -1 };
	static const int xz[] = { -1, 0, 2, 6, 8, 9 };
	static const int zst[] = { -1, 1, 2, 3, 12, 19 };
	static const int bz2[] = { -1, 1, 5, 9, -1, -1 };
	static const int tar[] = { 0, -1, -1, -1, -1, -1 };

	if (!format)
		return NULL;
	if (!strcmp(format, "zip"))
		return zip;
	if (!strcmp(format, "7z"))
		return sevenz;
	if (!strcmp(format, "tar"))
		return tar;
	if (g_str_has_suffix(format, "gz"))
		return gz;
	if (g_str_has_suffix(format, "xz"))
		return xz;
	if (g_str_has_suffix(format, "zst"))
		return zst;
	if (g_str_has_suffix(format, "bz2"))
		return bz2;
	return NULL;
}

gboolean ar_level_offered(const char *format, ArLevel l)
{
	const int *t = level_table(format);

	return t && (guint)l <= AR_LEVEL_ULTRA && t[l] >= 0;
}

ArLevel ar_level_default(const char *format)
{
	return format && !strcmp(format, "tar") ? AR_LEVEL_STORE :
						  AR_LEVEL_NORMAL;
}

int ar_level_number(const char *format, ArLevel l)
{
	const int *t = level_table(format);

	if (!t || (guint)l > AR_LEVEL_ULTRA)
		return 6;
	if (t[l] >= 0)
		return t[l];
	/* Not offered: the nearest one that is, downwards first. */
	for (int i = (int)l; i >= 0; i--)
		if (t[i] >= 0)
			return t[i];
	for (int i = (int)l; i <= AR_LEVEL_ULTRA; i++)
		if (t[i] >= 0)
			return t[i];
	return 6;
}

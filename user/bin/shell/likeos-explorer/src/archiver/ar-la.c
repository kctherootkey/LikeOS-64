// LikeOS Archiver: the libarchive backend.
//
// Unpacking reads the archive in one pass and writes each entry through
// libarchive's disk writer with all its safety checks on (no "..", no
// absolute paths, never through a link), relative to the destination,
// which is the process's working folder meanwhile -- those checks work on
// relative paths only, so one job at a time changes it (cwd_lock), and
// nothing else in the program uses relative paths.  A file is written
// under a temporary name beside its place and renamed into it once whole.
//
// Packing walks the inputs itself (a link is stored as a link, never
// followed), writes the archive under a temporary name in its folder and
// renames it into place at the end; updating an archive copies the
// entries it keeps from the old one into the new one.
//
// Copyright (C) 2026 The LikeOS Project

#include "archiver/ar-private.h"
#include "backend/ex-archive.h"

#include <archive.h>
#include <archive_entry.h>
#include <gio/gio.h>

#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <pwd.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static GMutex cwd_lock;

typedef struct {
	ArJob *j;
	struct archive *a; /* the reader */
	struct archive *w; /* the disk writer */
	const char *entry; /* the entry being read */
	int asks; /* passwords asked for it */
	char *answer; /* the last password given, until the next call */
	guint64 unpacked;
	ArExtractOptions *x;
	char *stem;
	guint64 archive_size;
	gboolean any; /* an entry was read */
} La;

/* ---- passwords ----------------------------------------------------------------- */

static void forget(char **s)
{
	if (*s) {
		memset(*s, 0, strlen(*s));
		g_clear_pointer(s, g_free);
	}
}

/* libarchive asks again after a password did not fit, for the same entry;
 * the first time for an entry it asks only when none known fits. */
static const char *passphrase(struct archive *a, void *data)
{
	La *l = data;
	ArJob *j = l->j;
	gboolean wrong = l->asks > 0 || j->password != NULL ||
			 (l->x && l->x->password != NULL);

	l->asks++;
	forget(&l->answer);
	if (l->asks > 50)
		return NULL;
	l->answer = ar_job_ask_password(j, l->entry, wrong);
	if (!l->answer) {
		j->password_cancelled = TRUE;
		return NULL;
	}
	g_free(j->password);
	j->password = g_strdup(l->answer);
	return l->answer;
}

/* ---- opening ------------------------------------------------------------------ */

static struct archive *open_reader(La *l, const char *path, gboolean raw,
				   GError **error)
{
	struct archive *a = archive_read_new();

	archive_read_support_filter_all(a);
	archive_read_support_format_all(a);
	/* A single compressed file reads as one entry; a tar archive
	 * inside one still wins (raw bids lowest). */
	if (raw)
		archive_read_support_format_raw(a);
	if (l->j->password)
		archive_read_add_passphrase(a, l->j->password);
	else if (l->x && l->x->password)
		archive_read_add_passphrase(a, l->x->password);
	archive_read_set_passphrase_callback(a, l, passphrase);
	if (archive_read_open_filename(a, path, 64 * 1024) != ARCHIVE_OK) {
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED, "%s",
			    archive_error_string(a) ? archive_error_string(a) :
						      "it cannot be opened");
		archive_read_free(a);
		return NULL;
	}
	return a;
}

static const char *entry_name(struct archive_entry *e)
{
	const char *n = archive_entry_pathname_utf8(e);

	return n ? n : archive_entry_pathname(e);
}

/* For archives with a directory (zip, iso, cab): how many files and how
 * many bytes, without reading the data. */
static void count(La *l, ExArchiveType t)
{
	struct archive *a;
	struct archive_entry *e;
	guint64 bytes = 0;
	guint files = 0;
	int asks = l->asks;

	if (t != EX_ARCHIVE_ZIP && t != EX_ARCHIVE_ISO && t != EX_ARCHIVE_CAB)
		return;
	a = archive_read_new();
	archive_read_support_filter_all(a);
	archive_read_support_format_all(a);
	if (archive_read_open_filename(a, l->x->archive, 64 * 1024) != ARCHIVE_OK) {
		archive_read_free(a);
		return;
	}
	while (archive_read_next_header(a, &e) == ARCHIVE_OK) {
		if (archive_entry_filetype(e) != AE_IFDIR) {
			files++;
			bytes += (guint64)MAX(archive_entry_size(e), 0);
		}
		if (ar_job_cancelled(l->j))
			break;
	}
	archive_read_free(a);
	l->asks = asks;
	ar_job_set_total(l->j, l->archive_size, bytes, files);
}

/* A new reader at entry `idx' (after a password that passed the quick
 * check turned out wrong at the end of the data); NULL on failure. */
static struct archive *reopen_at(La *l, gboolean raw, int idx,
				 struct archive_entry **e)
{
	struct archive *a = open_reader(l, l->x->archive, raw, NULL);

	if (!a)
		return NULL;
	for (int i = 0; i <= idx; i++) {
		if (archive_read_next_header(a, e) < ARCHIVE_WARN) {
			archive_read_free(a);
			return NULL;
		}
		if (i < idx)
			archive_read_data_skip(a);
	}
	return a;
}

/* ---- unpacking --------------------------------------------------------------------- */

typedef enum { COPY_OK, COPY_READ, COPY_WRITE, COPY_STOP } Copy;

static Copy copy_data(La *l, struct archive *a, struct archive *w,
		      const char *name, char **why, const char **trouble)
{
	const void *buf;
	size_t size;
	la_int64_t off;
	int r;

	for (;;) {
		if (!ar_job_go_on(l->j))
			return COPY_STOP;
		r = archive_read_data_block(a, &buf, &size, &off);
		if (r == ARCHIVE_EOF)
			return COPY_OK;
		if (r < ARCHIVE_WARN) {
			*why = g_strdup(archive_error_string(a) ?
						archive_error_string(a) :
						"the data cannot be read");
			return COPY_READ;
		}
		if (archive_write_data_block(w, buf, size, off) < ARCHIVE_WARN) {
			*trouble = ar_drive_trouble(archive_errno(w));
			*why = g_strdup(archive_error_string(w) ?
						archive_error_string(w) :
						"it cannot be written");
			return COPY_WRITE;
		}
		l->unpacked += size;
		{
			guint64 in = (guint64)archive_filter_bytes(a, -1);

			ar_job_progress(l->j, in, l->unpacked, in);
		}
		(void)name;
	}
}

static gboolean is_password_trouble(const char *why)
{
	return why && (strstr(why, "assphrase") || strstr(why, "CRC") ||
		       strstr(why, "Authentication") ||
		       strstr(why, "decompression failed") ||
		       strstr(why, "Decryption"));
}

/* The destination's path of entry `rel' and back. */
static char *abs_of(La *l, const char *rel)
{
	return g_build_filename(l->j->root, rel, NULL);
}

static char *rel_of(La *l, const char *abs)
{
	gsize n = strlen(l->j->root);

	return g_strdup(abs + n + (abs[n] == '/' ? 1 : 0));
}

void ar_la_extract(ArJob *j)
{
	La l = { .j = j, .x = &j->x };
	char *base = g_path_get_basename(j->x.archive);
	ExArchiveType type = ex_archive_probe(j->x.archive);
	gboolean raw = ex_archive_type_is_single(type) ||
		       ex_archive_type_is_single(ex_archive_type_from_name(base));
	struct archive *a = NULL, *w = NULL;
	struct archive_entry *e;
	struct stat st;
	GError *err = NULL;
	int saved_cwd = -1;
	char *own_name = NULL; /* the current entry's name */
	gboolean root = geteuid() == 0;
	int idx = 0;
	int retries = 0;
	gboolean locked = FALSE;

	l.stem = ex_archive_stem(base);
	/* One compressed file unpacks as one file: no folder around it. */
	if (ex_archive_type_is_single(type))
		j->x.subfolder = FALSE;
	ar_job_set_phase(j, AR_PHASE_PREPARING);
	if (stat(j->x.archive, &st) != 0) {
		ar_job_fail(j, "%s cannot be read: %s", base, g_strerror(errno));
		goto out;
	}
	j->archive_dev = st.st_dev;
	j->archive_ino = st.st_ino;
	l.archive_size = (guint64)st.st_size;
	ar_job_set_total(j, l.archive_size, 0, 0);

	a = open_reader(&l, j->x.archive, raw, &err);
	if (!a) {
		j->unrecognized = TRUE;
		ar_job_fail(j, "%s cannot be opened: %s", base, err->message);
		g_error_free(err);
		goto out;
	}
	count(&l, type);

	/* Where the entries go. */
	if (!ar_make_dirs(j, j->x.dest, &err)) {
		ar_job_fail(j, "%s", err->message);
		g_error_free(err);
		goto out;
	}
	{
		ArProgress p;
		guint64 need, free_space = ar_free_space(j->x.dest);

		ar_job_get_progress(j, &p);
		need = p.unpacked_total ? p.unpacked_total : 0;
		ar_progress_clear(&p);
		if (need && need > free_space) {
			char *n = g_format_size(need), *f = g_format_size(free_space);

			ar_job_fail(j, "There is not enough free space: unpacking "
				    "needs %s, the drive has %s free.", n, f);
			g_free(n);
			g_free(f);
			goto out;
		}
	}
	if (j->x.subfolder) {
		char *name = ex_archive_unique_name(j->x.dest, l.stem, "");

		j->root = g_build_filename(j->x.dest, name, NULL);
		g_free(name);
		if (mkdir(j->root, 0777) != 0) {
			ar_job_fail(j, "The folder %s cannot be created: %s",
				    j->root, g_strerror(errno));
			goto out;
		}
		j->made_root = g_strdup(j->root);
	} else {
		j->root = g_strdup(j->x.dest);
	}
	j->output = g_strdup(j->root);

	g_mutex_lock(&cwd_lock);
	locked = TRUE;
	saved_cwd = open(".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (chdir(j->root) != 0) {
		ar_job_fail(j, "%s cannot be entered: %s", j->root,
			    g_strerror(errno));
		goto out;
	}

	w = archive_write_disk_new();
	archive_write_disk_set_options(
		w, ARCHIVE_EXTRACT_TIME | ARCHIVE_EXTRACT_PERM |
			   ARCHIVE_EXTRACT_SECURE_SYMLINKS |
			   ARCHIVE_EXTRACT_SECURE_NODOTDOT |
			   ARCHIVE_EXTRACT_SECURE_NOABSOLUTEPATHS |
			   ARCHIVE_EXTRACT_SPARSE);
	archive_write_disk_set_skip_file(w, (la_int64_t)st.st_dev,
					 (la_int64_t)st.st_ino);
	ar_job_set_phase(j, AR_PHASE_RUNNING);

	for (;; idx++) {
		const char *name;
		char *rel, *final, *why = NULL;
		int r, ft;
		const char *trouble = NULL; /* the drive's, not the entry's */
		gboolean is_dir;
		ArPlace place;
		Copy c;

		if (!ar_job_go_on(j))
			break;
		r = archive_read_next_header(a, &e);
retry_entry:
		if (r == ARCHIVE_EOF)
			break;
		if (r == ARCHIVE_RETRY) {
			idx--;
			continue;
		}
		if (r < ARCHIVE_WARN) {
			if (j->password_cancelled) {
				ar_job_cancel(j, j->keep);
				break;
			}
			if (!l.any && r == ARCHIVE_FATAL)
				j->unrecognized = TRUE;
			ar_job_fail(j, "%s is damaged: %s", base,
				    archive_error_string(a) ?
					    archive_error_string(a) :
					    "it cannot be read");
			break;
		}
		l.any = TRUE;
		/* Our own copy: the entry's name is changed to the temporary
		 * one below, and questions and reports name the real one. */
		g_free(own_name);
		own_name = g_strdup(entry_name(e) ? entry_name(e) : "");
		name = own_name;
		l.entry = name;
		l.asks = 0;
		ft = archive_entry_filetype(e);
		is_dir = ft == AE_IFDIR;

		if (archive_format(a) == ARCHIVE_FORMAT_RAW) {
			if (archive_filter_count(a) <= 1) {
				j->unrecognized = TRUE;
				ar_job_fail(j, "%s is not an archive or a compressed "
					    "file this program knows", base);
				break;
			}
			/* One compressed file: named like the archive, less
			 * the compressor's extension. */
			archive_entry_set_pathname_utf8(e, l.stem);
			name = l.stem;
		}
		ar_job_set_current(j, name);

		rel = ar_clean_path(name);
		if (!rel) {
			if (*name && strcmp(name, ".") && strcmp(name, "./"))
				ar_job_entry_failed(j, name,
						    "a path leading outside the "
						    "destination, left out");
			archive_read_data_skip(a);
			continue;
		}
		if (j->x.only || j->x.base) {
			char *sel = ar_selected(j, rel);

			g_free(rel);
			if (!sel) {
				archive_read_data_skip(a);
				continue;
			}
			rel = sel;
		}
		if (j->x.paths == AR_PATHS_NONE) {
			char *b;

			if (is_dir) {
				g_free(rel);
				continue;
			}
			b = g_path_get_basename(rel);
			g_free(rel);
			rel = b;
		}
		if ((ft == AE_IFCHR || ft == AE_IFBLK || ft == AE_IFIFO ||
		     ft == AE_IFSOCK) && !root) {
			ar_job_entry_failed(j, name,
					    "a device or special file, left out");
			g_free(rel);
			archive_read_data_skip(a);
			continue;
		}
		if (ft == AE_IFLNK) {
			const char *t = archive_entry_symlink_utf8(e);

			if (!t)
				t = archive_entry_symlink(e);
			if (!ar_link_is_safe(rel, t)) {
				ar_job_entry_failed(j, name,
						    "a link pointing outside the "
						    "destination, left out");
				g_free(rel);
				archive_read_data_skip(a);
				continue;
			}
		}
		if (archive_entry_hardlink(e)) {
			const char *t = archive_entry_hardlink_utf8(e);
			char *ct = ar_clean_path(t ? t : archive_entry_hardlink(e));

			if (!ct) {
				ar_job_entry_failed(j, name,
						    "a link pointing outside the "
						    "destination, left out");
				g_free(rel);
				archive_read_data_skip(a);
				continue;
			}
			if (j->x.base && *j->x.base) {
				gsize n = strlen(j->x.base);

				if (!strncmp(ct, j->x.base, n) && ct[n] == '/') {
					char *b = g_strdup(ct + n + 1);

					g_free(ct);
					ct = b;
				}
			}
			if (j->x.paths == AR_PATHS_NONE) {
				char *b = g_path_get_basename(ct);

				g_free(ct);
				ct = b;
			}
			archive_entry_set_hardlink_utf8(e, ct);
			g_free(ct);
		}
		if (!root)
			archive_entry_set_perm(e, archive_entry_perm(e) &
						       ~(mode_t)(S_ISUID | S_ISGID));

		final = abs_of(&l, rel);
		g_free(rel);
		place = ar_place(j, &final, name, is_dir,
				 (guint64)MAX(archive_entry_size(e), 0),
				 archive_entry_mtime_is_set(e) ?
					 (gint64)archive_entry_mtime(e) :
					 -1);
		if (place == AR_PLACE_CANCEL) {
			g_free(final);
			break;
		}
		if (place == AR_PLACE_SKIP) {
			g_free(final);
			archive_read_data_skip(a);
			ar_job_file_done(j);
			continue;
		}
		rel = rel_of(&l, final);
		ar_note_parents(j, final);

		if (is_dir || ft == AE_IFLNK || archive_entry_hardlink(e) ||
		    ft != AE_IFREG) {
			gboolean existed = lstat(final, &st) == 0;

			archive_entry_set_pathname_utf8(e, rel);
			r = archive_write_header(w, e);
			if (r >= ARCHIVE_WARN)
				r = archive_write_finish_entry(w);
			if (r < ARCHIVE_WARN) {
				trouble = ar_drive_trouble(archive_errno(w));
				ar_job_entry_failed(j, name, "%s",
						    archive_error_string(w) ?
							    archive_error_string(w) :
							    "it cannot be written");
			} else if (!existed)
				ar_note_created(j, final);
			archive_read_data_skip(a);
			if (!is_dir)
				ar_job_file_done(j);
			g_free(rel);
			g_free(final);
			if (trouble) {
				ar_job_fail(j, "%s: %s could not be created.",
					    trouble, name);
				break;
			}
			continue;
		}

		/* A file: under a temporary name, then into place. */
		{
			char *dir = g_path_get_dirname(rel);
			char *tmp_rel = ar_temp_path(dir);
			char *tmp_abs = abs_of(&l, tmp_rel);

			g_free(dir);
			archive_entry_set_pathname_utf8(e, tmp_rel);
			r = archive_write_header(w, e);
			if (r < ARCHIVE_WARN) {
				trouble = ar_drive_trouble(archive_errno(w));
				why = g_strdup(archive_error_string(w) ?
						       archive_error_string(w) :
						       "it cannot be written");
				c = COPY_WRITE;
			} else {
				c = copy_data(&l, a, w, name, &why, &trouble);
				if (c == COPY_OK &&
				    archive_write_finish_entry(w) < ARCHIVE_WARN) {
					trouble = ar_drive_trouble(archive_errno(w));
					why = g_strdup(archive_error_string(w));
					c = COPY_WRITE;
				}
			}
			if (c == COPY_OK) {
				if (!ar_commit(j, tmp_abs, final)) {
					trouble = ar_drive_trouble(errno);
					ar_job_entry_failed(j, name, "%s",
							    g_strerror(errno));
					unlink(tmp_abs);
				}
				ar_job_file_done(j);
			} else {
				/* Whatever is open of it is closed first. */
				archive_write_finish_entry(w);
				unlink(tmp_abs);
			}
			g_free(tmp_rel);
			g_free(tmp_abs);
		}
		g_free(rel);
		g_free(final);

		if (c == COPY_STOP)
			break;
		if (c == COPY_OK && trouble) {
			ar_job_fail(j, "%s: %s could not be put into place.",
				    trouble, name);
			break;
		}
		if (c == COPY_READ && j->password_cancelled) {
			g_free(why);
			ar_job_cancel(j, j->keep);
			break;
		}
		/* A password that passed the quick check but not the data:
		 * asked again, and the entry read anew. */
		if (c == COPY_READ && archive_entry_is_encrypted(e) &&
		    is_password_trouble(why) && retries < 10) {
			char *pw;

			g_free(why);
			why = NULL;
			retries++;
			pw = ar_job_ask_password(j, name, TRUE);
			if (!pw) {
				ar_job_cancel(j, j->keep);
				break;
			}
			g_free(j->password);
			j->password = pw;
			archive_read_free(a);
			a = reopen_at(&l, raw, idx, &e);
			if (!a) {
				ar_job_fail(j, "%s cannot be read again", base);
				break;
			}
			r = ARCHIVE_OK;
			goto retry_entry;
		}
		if (c == COPY_READ) {
			/* The reader goes on to the next entry when it can;
			 * when it cannot, the next header says so. */
			ar_job_entry_failed(j, name, "%s", why);
		} else if (c == COPY_WRITE) {
			if (trouble) {
				ar_job_fail(j, "%s: %s could not be written "
					    "whole.", trouble, name);
				g_free(why);
				break;
			}
			ar_job_entry_failed(j, name, "%s", why);
		}
		g_free(why);
		retries = 0;
	}

out:
	if (w) {
		/* Sets the folders' times and permissions, deferred until
		 * their contents are written. */
		archive_write_close(w);
		archive_write_free(w);
	}
	if (a)
		archive_read_free(a);
	if (saved_cwd >= 0) {
		if (fchdir(saved_cwd) != 0)
			g_warning("the working folder cannot be restored");
		close(saved_cwd);
	}
	if (locked)
		g_mutex_unlock(&cwd_lock);
	if (ar_job_cancelled(j)) {
		if (!j->keep)
			ar_undo_created(j);
	} else if (j->error) {
		/* What was unpacked stays (the report says what failed); a
		 * folder of our own left empty goes. */
		if (j->made_root && rmdir(j->made_root) == 0)
			g_clear_pointer(&j->output, g_free);
	} else if (j->x.subfolder && j->root) {
		ar_job_set_phase(j, AR_PHASE_FINISHING);
		ar_unnest(j, l.stem);
	}
	ar_job_progress(j, l.archive_size, l.unpacked, l.archive_size);
	forget(&l.answer);
	g_free(own_name);
	g_free(l.stem);
	g_free(base);
}

/* ---- listing ------------------------------------------------------------------------------ */

static char *method_of(struct archive *a)
{
	GString *m = g_string_new(NULL);
	int n = archive_filter_count(a);

	g_string_append(m, archive_format_name(a) ? archive_format_name(a) : "");
	for (int i = 0; i < n; i++) {
		const char *f = archive_filter_name(a, i);

		if (f && strcmp(f, "none")) {
			if (m->len)
				g_string_append(m, ", ");
			g_string_append(m, f);
		}
	}
	return g_string_free(m, FALSE);
}

void ar_la_list(ArJob *j)
{
	La l = { .j = j, .x = &j->x };
	char *base = g_path_get_basename(j->x.archive);
	ExArchiveType type = ex_archive_probe(j->x.archive);
	gboolean raw = ex_archive_type_is_single(type) ||
		       ex_archive_type_is_single(ex_archive_type_from_name(base));
	char *stem = ex_archive_stem(base);
	struct archive *a;
	struct archive_entry *e;
	GHashTable *seen = g_hash_table_new(g_str_hash, g_str_equal);
	GError *err = NULL;
	struct stat st;
	int r;

	ar_job_set_phase(j, AR_PHASE_PREPARING);
	if (stat(j->x.archive, &st) != 0) {
		ar_job_fail(j, "%s cannot be read: %s", base, g_strerror(errno));
		goto out;
	}
	j->info.size = (guint64)st.st_size;
	j->info.format = g_strdup(ex_archive_type_label(type));
	j->info.solid = -1;
	ar_job_set_total(j, (guint64)st.st_size, 0, 0);
	a = open_reader(&l, j->x.archive, raw, &err);
	if (!a) {
		j->unrecognized = TRUE;
		ar_job_fail(j, "%s cannot be opened: %s", base, err->message);
		g_error_free(err);
		goto out;
	}
	ar_job_set_phase(j, AR_PHASE_RUNNING);
	while ((r = archive_read_next_header(a, &e)) != ARCHIVE_EOF) {
		ArEntry *en;
		const char *name;
		char *clean;

		if (!ar_job_go_on(j))
			break;
		if (r == ARCHIVE_RETRY)
			continue;
		if (r < ARCHIVE_WARN) {
			if (!l.any)
				j->unrecognized = TRUE;
			ar_job_fail(j, "%s is damaged: %s", base,
				    archive_error_string(a) ? archive_error_string(a) :
							      "it cannot be read");
			break;
		}
		if (!l.any) {
			j->info.method = method_of(a);
			if (archive_format(a) == ARCHIVE_FORMAT_RAW &&
			    archive_filter_count(a) <= 1) {
				j->unrecognized = TRUE;
				ar_job_fail(j, "%s is not an archive or a compressed "
					    "file this program knows", base);
				break;
			}
		}
		l.any = TRUE;
		name = archive_format(a) == ARCHIVE_FORMAT_RAW ? stem : entry_name(e);
		clean = name ? ar_clean_path(name) : NULL;
		if (clean && !g_hash_table_contains(seen, clean)) {
			en = g_new0(ArEntry, 1);
			en->path = clean;
			en->dir = archive_entry_filetype(e) == AE_IFDIR;
			en->link = archive_entry_filetype(e) == AE_IFLNK;
			en->encrypted = archive_entry_is_encrypted(e);
			en->size = archive_entry_size_is_set(e) ?
					   (guint64)MAX(archive_entry_size(e), 0) :
					   0;
			en->mtime = archive_entry_mtime_is_set(e) ?
					    (gint64)archive_entry_mtime(e) :
					    -1;
			g_ptr_array_add(j->entries, en);
			g_hash_table_add(seen, en->path);
			if (en->dir) {
				j->info.folders++;
			} else {
				j->info.files++;
				j->info.unpacked += en->size;
			}
			if (en->encrypted)
				j->info.encrypted = TRUE;
		} else {
			g_free(clean);
		}
		if (archive_format(a) == ARCHIVE_FORMAT_RAW && j->entries->len == 1) {
			/* A single compressed file's size is known only once
			 * it is read. */
			ArEntry *one = j->entries->pdata[0];
			const void *buf;
			size_t size;
			la_int64_t off;

			while (ar_job_go_on(j) &&
			       archive_read_data_block(a, &buf, &size, &off) == ARCHIVE_OK) {
				one->size = (guint64)off + size;
				ar_job_progress(j, (guint64)archive_filter_bytes(a, -1),
						one->size, (guint64)archive_filter_bytes(a, -1));
			}
			j->info.unpacked = one->size;
		} else {
			archive_read_data_skip(a);
		}
		{
			guint64 in = (guint64)archive_filter_bytes(a, -1);

			ar_job_progress(j, in, j->info.unpacked, in);
		}
	}
	archive_read_free(a);
out:
	g_hash_table_unref(seen);
	forget(&l.answer);
	g_free(stem);
	g_free(base);
}

/* Read everything, as unpacking would, writing nothing. */
void ar_la_test_job(ArJob *j)
{
	La l = { .j = j, .x = &j->x };
	char *base = g_path_get_basename(j->x.archive);
	ExArchiveType type = ex_archive_probe(j->x.archive);
	gboolean raw = ex_archive_type_is_single(type) ||
		       ex_archive_type_is_single(ex_archive_type_from_name(base));
	struct archive *a;
	struct archive_entry *e;
	GError *err = NULL;
	struct stat st;
	int r;

	ar_job_set_phase(j, AR_PHASE_PREPARING);
	if (stat(j->x.archive, &st) != 0) {
		ar_job_fail(j, "%s cannot be read: %s", base, g_strerror(errno));
		goto out;
	}
	ar_job_set_total(j, (guint64)st.st_size, 0, 0);
	a = open_reader(&l, j->x.archive, raw, &err);
	if (!a) {
		j->unrecognized = TRUE;
		ar_job_fail(j, "%s cannot be opened: %s", base, err->message);
		g_error_free(err);
		goto out;
	}
	ar_job_set_phase(j, AR_PHASE_RUNNING);
	while ((r = archive_read_next_header(a, &e)) != ARCHIVE_EOF) {
		const void *buf;
		size_t size;
		la_int64_t off;

		if (!ar_job_go_on(j))
			break;
		if (r == ARCHIVE_RETRY)
			continue;
		if (r < ARCHIVE_WARN) {
			if (j->password_cancelled) {
				ar_job_cancel(j, FALSE);
				break;
			}
			ar_job_fail(j, "%s is damaged: %s", base,
				    archive_error_string(a) ? archive_error_string(a) :
							      "it cannot be read");
			break;
		}
		l.entry = entry_name(e);
		l.asks = 0;
		ar_job_set_current(j, l.entry);
		for (;;) {
			if (!ar_job_go_on(j))
				break;
			r = archive_read_data_block(a, &buf, &size, &off);
			if (r == ARCHIVE_EOF)
				break;
			if (r < ARCHIVE_WARN) {
				if (j->password_cancelled) {
					ar_job_cancel(j, FALSE);
				} else {
					ar_job_entry_failed(j, l.entry ? l.entry : base, "%s",
							    archive_error_string(a) ?
								    archive_error_string(a) :
								    "damaged");
				}
				break;
			}
			l.unpacked += size;
			{
				guint64 in = (guint64)archive_filter_bytes(a, -1);

				ar_job_progress(j, in, l.unpacked, in);
			}
		}
		if (ar_job_cancelled(j))
			break;
		if (archive_entry_filetype(e) != AE_IFDIR)
			ar_job_file_done(j);
	}
	archive_read_free(a);
	ar_job_progress(j, (guint64)st.st_size, l.unpacked, (guint64)st.st_size);
out:
	forget(&l.answer);
	g_free(base);
}

/* ---- testing ---------------------------------------------------------------------------- */

gboolean ar_la_test(ArJob *j, const char *path, GError **error)
{
	La l = { .j = j };
	char *saved = j->password;
	struct archive *a;
	struct archive_entry *e;
	gboolean ok = TRUE;
	char *buf = g_malloc(AR_BLOCK);
	const char *base = strrchr(path, '/');
	ExArchiveType t = ex_archive_type_from_name(base ? base + 1 : path);
	int r;

	j->password = g_strdup(j->c.password);
	a = open_reader(&l, path, ex_archive_type_is_single(t), error);
	if (!a) {
		ok = FALSE;
		goto out;
	}
	while (ok && (r = archive_read_next_header(a, &e)) != ARCHIVE_EOF) {
		la_ssize_t n;

		if (r < ARCHIVE_WARN) {
			ok = FALSE;
			break;
		}
		while ((n = archive_read_data(a, buf, AR_BLOCK)) > 0)
			if (ar_job_cancelled(j))
				break;
		if (n < 0)
			ok = FALSE;
	}
	if (!ok)
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED, "%s",
			    archive_error_string(a) ? archive_error_string(a) :
						      "damaged");
	archive_read_free(a);
out:
	forget(&j->password);
	j->password = saved;
	forget(&l.answer);
	g_free(buf);
	return ok;
}

/* ---- packing ------------------------------------------------------------------------------- */

typedef struct {
	ArJob *j;
	struct archive *w;
	guint64 done; /* input bytes read */
	GHashTable *users, *groups; /* id -> name */
	char *buf;
} Pack;

static const char *user_name(Pack *p, uid_t uid)
{
	gpointer key = GUINT_TO_POINTER((guint)uid + 1);
	char *n = g_hash_table_lookup(p->users, key);

	if (!n) {
		struct passwd pw, *res = NULL;
		char buf[1024];

		n = getpwuid_r(uid, &pw, buf, sizeof(buf), &res) == 0 && res ?
			    g_strdup(res->pw_name) :
			    g_strdup("");
		g_hash_table_insert(p->users, key, n);
	}
	return *n ? n : NULL;
}

static const char *group_name(Pack *p, gid_t gid)
{
	gpointer key = GUINT_TO_POINTER((guint)gid + 1);
	char *n = g_hash_table_lookup(p->groups, key);

	if (!n) {
		struct group gr, *res = NULL;
		char buf[1024];

		n = getgrgid_r(gid, &gr, buf, sizeof(buf), &res) == 0 && res ?
			    g_strdup(res->gr_name) :
			    g_strdup("");
		g_hash_table_insert(p->groups, key, n);
	}
	return *n ? n : NULL;
}

static void pack_progress(Pack *p)
{
	ar_job_progress(p->j, p->done, p->done,
			(guint64)archive_filter_bytes(p->w, -1));
}

/* `e''s data from the file it came from (its source path). */
static gboolean pack_data(Pack *p, struct archive_entry *e, gboolean *fatal)
{
	const char *src = archive_entry_sourcepath(e);
	la_int64_t left = archive_entry_size(e);
	const char *name = entry_name(e);
	int fd = open(src, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
	gboolean ok = TRUE, short_read = FALSE;

	if (fd < 0) {
		ar_job_entry_failed(p->j, name, "%s", g_strerror(errno));
		/* The header is written: its data must still follow. */
		ok = FALSE;
	}
	while (left > 0) {
		ssize_t n = 0;
		size_t want = (size_t)MIN((la_int64_t)AR_BLOCK, left);

		if (!ar_job_go_on(p->j)) {
			*fatal = TRUE;
			ok = FALSE;
			break;
		}
		if (fd >= 0) {
			do
				n = read(fd, p->buf, want);
			while (n < 0 && errno == EINTR);
		}
		if (n <= 0) {
			/* Shrunk while being packed, or unreadable: the size
			 * the header promised is made up with zeros. */
			if (fd >= 0 && !short_read) {
				ar_job_entry_failed(p->j, name,
						    "changed while it was packed");
				short_read = TRUE;
				ok = FALSE;
			}
			memset(p->buf, 0, want);
			n = (ssize_t)want;
		}
		if (archive_write_data(p->w, p->buf, (size_t)n) < 0) {
			int en = archive_errno(p->w);

			if (en == ENOSPC)
				ar_job_fail(p->j, "The drive is full: the archive "
					    "could not be written whole.");
			else
				ar_job_fail(p->j, "The archive cannot be written: %s",
					    archive_error_string(p->w) ?
						    archive_error_string(p->w) :
						    g_strerror(en));
			*fatal = TRUE;
			ok = FALSE;
			break;
		}
		left -= n;
		p->done += (guint64)n;
		pack_progress(p);
	}
	if (fd >= 0)
		close(fd);
	return ok;
}

static gboolean pack_entry(Pack *p, struct archive_entry *e, gboolean *fatal)
{
	int r = archive_write_header(p->w, e);
	const char *name = entry_name(e);

	if (r == ARCHIVE_FATAL) {
		ar_job_fail(p->j, "The archive cannot be written: %s",
			    archive_error_string(p->w) ?
				    archive_error_string(p->w) :
				    "error");
		*fatal = TRUE;
		return FALSE;
	}
	if (r < ARCHIVE_WARN) {
		ar_job_entry_failed(p->j, name, "%s",
				    archive_error_string(p->w) ?
					    archive_error_string(p->w) :
					    "it cannot be packed");
		return FALSE;
	}
	if (archive_entry_size(e) > 0 && archive_entry_filetype(e) == AE_IFREG &&
	    archive_entry_sourcepath(e))
		return pack_data(p, e, fatal);
	return TRUE;
}

static struct archive_entry *input_entry(Pack *p, const ArInput *in,
					 gboolean *gone)
{
	struct archive_entry *e;
	struct stat st;

	*gone = FALSE;
	if (lstat(in->abs, &st) != 0) {
		ar_job_entry_failed(p->j, in->name, "%s", g_strerror(errno));
		*gone = TRUE;
		return NULL;
	}
	e = archive_entry_new();
	archive_entry_copy_stat(e, &st);
	archive_entry_set_pathname_utf8(e, in->name);
	archive_entry_copy_sourcepath(e, in->abs);
	archive_entry_set_uname_utf8(e, user_name(p, st.st_uid));
	archive_entry_set_gname_utf8(e, group_name(p, st.st_gid));
	if (S_ISLNK(st.st_mode)) {
		char *t = g_file_read_link(in->abs, NULL);

		archive_entry_set_symlink_utf8(e, t ? t : "");
		g_free(t);
	}
	return e;
}

static void set_option(struct archive *w, const char *mod, const char *key,
		       const char *value)
{
	/* An option a build lacks (threads) is simply not used. */
	archive_write_set_option(w, mod, key, value);
}

static gboolean setup_writer(ArJob *j, struct archive *w,
			     const ExArchiveFormat *f, const char *single_name)
{
	int lvl = ar_level_number(f->id, j->c.level);
	char num[16];
	const char *id = f->id;
	int threads = (int)MIN(g_get_num_processors(), 4u);
	char th[16];

	g_snprintf(num, sizeof(num), "%d", lvl);
	if (!strcmp(id, "zip")) {
		archive_write_set_format_zip(w);
		if (j->c.level == AR_LEVEL_STORE) {
			set_option(w, "zip", "compression", "store");
		} else {
			set_option(w, "zip", "compression", "deflate");
			set_option(w, "zip", "compression-level", num);
		}
		if (j->c.password && *j->c.password) {
			if (archive_write_set_option(
				    w, "zip", "encryption",
				    j->c.encryption == AR_ENCRYPT_ZIPCRYPTO ?
					    "zipcrypt" :
					    "aes256") != ARCHIVE_OK) {
				ar_job_fail(j, "This system cannot encrypt ZIP "
					    "archives: %s",
					    archive_error_string(w));
				return FALSE;
			}
			archive_write_set_passphrase(w, j->c.password);
		}
		return TRUE;
	}
	if (!strcmp(id, "7z")) {
		if (j->c.password && *j->c.password) {
			ar_job_fail(j, "Encrypted 7z archives need 7-Zip, which is "
				    "not installed.");
			return FALSE;
		}
		archive_write_set_format_7zip(w);
		set_option(w, "7zip", "compression",
			   j->c.level == AR_LEVEL_STORE ? "store" : "lzma2");
		if (j->c.level != AR_LEVEL_STORE)
			set_option(w, "7zip", "compression-level", num);
		return TRUE;
	}
	if (j->c.password && *j->c.password) {
		ar_job_fail(j, "%s archives cannot be protected with a password.",
			    f->label);
		return FALSE;
	}
	if (f->single)
		archive_write_set_format_raw(w);
	else
		archive_write_set_format_pax_restricted(w);
	if (g_str_has_suffix(id, "gz")) {
		archive_write_add_filter_gzip(w);
		set_option(w, "gzip", "compression-level", num);
		if (single_name)
			set_option(w, "gzip", "original-filename", single_name);
	} else if (g_str_has_suffix(id, "xz")) {
		archive_write_add_filter_xz(w);
		set_option(w, "xz", "compression-level", num);
		/* xz's large levels need much memory per thread. */
		g_snprintf(th, sizeof(th), "%d", lvl >= 8 ? 1 : threads);
		set_option(w, "xz", "threads", th);
	} else if (g_str_has_suffix(id, "zst")) {
		archive_write_add_filter_zstd(w);
		set_option(w, "zstd", "compression-level", num);
		g_snprintf(th, sizeof(th), "%d", threads);
		set_option(w, "zstd", "threads", th);
	} else if (g_str_has_suffix(id, "bz2")) {
		archive_write_add_filter_bzip2(w);
		set_option(w, "bzip2", "compression-level", num);
	}
	/* No padding after the end of a compressed tar archive. */
	if (strcmp(id, "tar"))
		archive_write_set_bytes_in_last_block(w, 1);
	return TRUE;
}

/* What of the old archive goes into the new one (updating). */
static gboolean keep_old(ArJob *j, GHashTable *news, struct archive_entry *e)
{
	const char *name = entry_name(e);
	char *clean = name ? ar_clean_path(name) : NULL;
	ArInput *in = clean ? g_hash_table_lookup(news, clean) : NULL;
	gboolean keep = TRUE;

	if (in && !in->is_dir) {
		switch (j->c.update) {
		case AR_UPDATE_ADD_REPLACE:
			keep = FALSE;
			break;
		case AR_UPDATE_UPDATE_ADD:
		case AR_UPDATE_FRESHEN:
			keep = !(in->mtime > (gint64)archive_entry_mtime(e));
			if (keep) /* the copy in the archive is as new */
				g_hash_table_replace(news, g_strdup(clean), NULL);
			break;
		default:
			break;
		}
	} else if (in && in->is_dir) {
		/* The folder entry is there already. */
		g_hash_table_replace(news, g_strdup(clean), NULL);
	}
	g_free(clean);
	return keep;
}

static gboolean copy_old(ArJob *j, Pack *p, const char *old, GHashTable *news,
			 GHashTable *present, gboolean *fatal)
{
	La l = { .j = j };
	char *saved = j->password;
	struct archive *a;
	struct archive_entry *e;
	GError *err = NULL;
	gboolean ok = TRUE;
	guint64 base = p->done;
	int r;

	j->password = g_strdup(j->c.password);
	a = open_reader(&l, old, FALSE, &err);
	if (!a) {
		ar_job_fail(j, "The archive cannot be updated: %s", err->message);
		g_error_free(err);
		ok = FALSE;
		goto out;
	}
	while ((r = archive_read_next_header(a, &e)) != ARCHIVE_EOF) {
		const void *buf;
		size_t size;
		la_int64_t off;
		char *clean;

		if (!ar_job_go_on(j)) {
			*fatal = TRUE;
			ok = FALSE;
			break;
		}
		if (r < ARCHIVE_WARN) {
			ar_job_fail(j, "The archive cannot be updated: %s",
				    archive_error_string(a));
			ok = FALSE;
			break;
		}
		l.entry = entry_name(e);
		l.asks = 0;
		clean = l.entry ? ar_clean_path(l.entry) : NULL;
		if (clean)
			g_hash_table_add(present, clean);
		if (!keep_old(j, news, e)) {
			archive_read_data_skip(a);
			continue;
		}
		ar_job_set_current(j, l.entry);
		/* A copy: read and written again (encrypted with the new
		 * password). */
		r = archive_write_header(p->w, e);
		if (r < ARCHIVE_WARN) {
			ar_job_entry_failed(j, l.entry, "%s",
					    archive_error_string(p->w));
			archive_read_data_skip(a);
			continue;
		}
		for (;;) {
			r = archive_read_data_block(a, &buf, &size, &off);
			if (r == ARCHIVE_EOF)
				break;
			if (r < ARCHIVE_WARN) {
				if (l.answer == NULL && j->password_cancelled) {
					*fatal = TRUE;
					ar_job_cancel(j, FALSE);
				} else {
					ar_job_fail(j, "%s cannot be read from the "
						    "old archive: %s", l.entry,
						    archive_error_string(a));
				}
				ok = FALSE;
				break;
			}
			if (archive_write_data(p->w, buf, size) < 0) {
				ar_job_fail(j, "The archive cannot be written: %s",
					    archive_error_string(p->w));
				*fatal = TRUE;
				ok = FALSE;
				break;
			}
			p->done = base + (guint64)archive_filter_bytes(a, -1);
			pack_progress(p);
		}
		if (!ok)
			break;
	}
	archive_read_free(a);
out:
	/* The password that opened the old archive encrypts the new one,
	 * unless the user gave one. */
	if (!j->c.password && j->password)
		j->c.password = g_strdup(j->password);
	forget(&j->password);
	j->password = saved;
	forget(&l.answer);
	return ok;
}

void ar_la_create(ArJob *j)
{
	const ExArchiveFormat *f = ex_archive_format(j->c.format);
	char *dir = g_path_get_dirname(j->c.output);
	char *outname = g_path_get_basename(j->c.output);
	char *tmp = NULL;
	struct stat st, out_st;
	gboolean exists = lstat(j->c.output, &out_st) == 0;
	gboolean update = FALSE, fatal = FALSE;
	GPtrArray *inputs = NULL;
	GHashTable *news = NULL, *present = NULL;
	struct archive_entry_linkresolver *lr = NULL;
	Pack p = { .j = j };
	guint64 total = 0, old_size = 0;
	int fd = -1;

	ar_job_set_phase(j, AR_PHASE_PREPARING);
	if (!f) {
		ar_job_fail(j, "%s is not a format this program writes",
			    j->c.format);
		goto out;
	}
	if (!j->c.inputs || !j->c.inputs[0]) {
		ar_job_fail(j, "There is nothing to pack.");
		goto out;
	}
	for (char **in = j->c.inputs; *in; in++) {
		if (exists && stat(*in, &st) == 0 && st.st_dev == out_st.st_dev &&
		    st.st_ino == out_st.st_ino) {
			ar_job_fail(j, "The archive cannot be packed into itself.");
			goto out;
		}
	}
	if (f->single) {
		if (g_strv_length(j->c.inputs) != 1 || stat(j->c.inputs[0], &st) != 0 ||
		    !S_ISREG(st.st_mode)) {
			ar_job_fail(j, "A %s file holds exactly one file; use "
				    "%s for folders or several items.",
				    f->label, ex_archive_format(f->tar_id)->label);
			goto out;
		}
	}
	if (exists) {
		if (S_ISDIR(out_st.st_mode)) {
			ar_job_fail(j, "%s is a folder.", outname);
			goto out;
		}
		if (j->c.update != AR_UPDATE_OVERWRITE) {
			ExArchiveType have = ex_archive_probe(j->c.output);
			const char *want = f->ext;
			const char *ext = ex_archive_extension(outname);

			if (f->single || have == EX_ARCHIVE_NONE || !ext ||
			    g_ascii_strcasecmp(ext, want) != 0) {
				ar_job_fail(j, "%s exists and is not a %s archive "
					    "that can be updated.",
					    outname, f->label);
				goto out;
			}
			update = TRUE;
			old_size = (guint64)out_st.st_size;
		}
		g_array_append_vals(j->skip,
				    &(ArFileId){ out_st.st_dev, out_st.st_ino }, 1);
	}

	tmp = ar_temp_path(dir);
	fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0666);
	if (fd < 0) {
		ar_job_fail(j, "The archive cannot be created in %s: %s", dir,
			    g_strerror(errno));
		g_clear_pointer(&tmp, g_free);
		goto out;
	}
	if (fstat(fd, &st) == 0)
		g_array_append_vals(j->skip, &(ArFileId){ st.st_dev, st.st_ino }, 1);

	inputs = ar_walk_inputs(j, j->c.inputs, &total);
	if (ar_job_cancelled(j))
		goto out;
	{
		guint files = 0;

		for (guint i = 0; i < inputs->len; i++)
			if (!((ArInput *)inputs->pdata[i])->is_dir)
				files++;
		ar_job_set_total(j, total + old_size, total, files);
	}

	p.w = archive_write_new();
	p.users = g_hash_table_new_full(NULL, NULL, NULL, g_free);
	p.groups = g_hash_table_new_full(NULL, NULL, NULL, g_free);
	p.buf = g_malloc(AR_BLOCK);
	if (!setup_writer(j, p.w, f, f->single ? ((ArInput *)inputs->pdata[0])->name :
						 NULL))
		goto out;
	if (archive_write_open_fd(p.w, fd) != ARCHIVE_OK) {
		ar_job_fail(j, "The archive cannot be written: %s",
			    archive_error_string(p.w));
		goto out;
	}
	ar_job_set_phase(j, AR_PHASE_RUNNING);

	news = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	present = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	for (guint i = 0; i < inputs->len; i++) {
		ArInput *in = inputs->pdata[i];

		g_hash_table_replace(news, g_strdup(in->name), in);
	}
	if (update && !copy_old(j, &p, j->c.output, news, present, &fatal))
		goto out;

	lr = archive_entry_linkresolver_new();
	archive_entry_linkresolver_set_strategy(lr, archive_format(p.w));
	for (guint i = 0; i < inputs->len && !fatal; i++) {
		ArInput *in = inputs->pdata[i];
		struct archive_entry *e, *spare = NULL;
		gboolean gone;

		if (!ar_job_go_on(j))
			break;
		if (update && g_hash_table_lookup(news, in->name) != in)
			continue; /* kept from the old archive */
		if (update && j->c.update == AR_UPDATE_FRESHEN && !in->is_dir &&
		    !g_hash_table_contains(present, in->name))
			continue; /* freshen adds nothing new */
		if (f->single && in->is_dir)
			continue;
		e = input_entry(&p, in, &gone);
		if (!e)
			continue;
		ar_job_set_current(j, in->name);
		archive_entry_linkify(lr, &e, &spare);
		if (e) {
			pack_entry(&p, e, &fatal);
			archive_entry_free(e);
		}
		if (spare && !fatal) {
			pack_entry(&p, spare, &fatal);
			archive_entry_free(spare);
		}
		if (!in->is_dir)
			ar_job_file_done(j);
	}
	/* Hard links whose other names never came: their data now. */
	while (!fatal && !ar_job_cancelled(j)) {
		struct archive_entry *e = NULL, *spare = NULL;

		archive_entry_linkify(lr, &e, &spare);
		if (!e)
			break;
		pack_entry(&p, e, &fatal);
		archive_entry_free(e);
	}
	if (fatal || ar_job_cancelled(j) || j->error)
		goto out;
	ar_job_set_phase(j, AR_PHASE_FINISHING);
	if (archive_write_close(p.w) != ARCHIVE_OK) {
		if (archive_errno(p.w) == ENOSPC)
			ar_job_fail(j, "The drive is full: the archive could not "
				    "be written whole.");
		else
			ar_job_fail(j, "The archive cannot be written: %s",
				    archive_error_string(p.w));
		goto out;
	}
	pack_progress(&p);
	if (fsync(fd) != 0 && errno == ENOSPC) {
		ar_job_fail(j, "The drive is full.");
		goto out;
	}
	close(fd);
	fd = -1;
	{
		char *final = g_strdup(j->c.output);

		/* A new archive whose name was taken meanwhile gets another. */
		if (!exists && lstat(final, &st) == 0) {
			const char *ext = ex_archive_extension(outname);
			char *n = ex_archive_unique_name(dir, outname, ext ? ext : "");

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
	}

out:
	if (lr)
		archive_entry_linkresolver_free(lr);
	if (p.w)
		archive_write_free(p.w);
	if (fd >= 0)
		close(fd);
	if (tmp) {
		/* Cancelled or failed: the half-written archive goes, and an
		 * archive being updated stays as it was. */
		unlink(tmp);
		g_free(tmp);
	}
	if (p.users)
		g_hash_table_unref(p.users);
	if (p.groups)
		g_hash_table_unref(p.groups);
	if (news)
		g_hash_table_unref(news);
	if (present)
		g_hash_table_unref(present);
	if (inputs)
		g_ptr_array_unref(inputs);
	g_free(p.buf);
	g_free(dir);
	g_free(outname);
}

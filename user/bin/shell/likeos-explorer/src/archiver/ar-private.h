// LikeOS Archiver: what the engine's parts share.
//
// Copyright (C) 2026 The LikeOS Project

#ifndef AR_PRIVATE_H
#define AR_PRIVATE_H

#include "archiver/ar-engine.h"

#include <sys/types.h>

G_BEGIN_DECLS

/* Read and write in pieces of this size: small enough that Pause and
 * Cancel take effect at once and the bar moves smoothly, large enough to
 * cost nothing. */
#define AR_BLOCK (128 * 1024)
/* A temporary item's name: hidden, short (a name near the length limit
 * still has room for it), and never one an archive is likely to hold. */
#define AR_TEMP_PREFIX ".lkpart-"

typedef enum {
	AR_KIND_EXTRACT,
	AR_KIND_CREATE,
	AR_KIND_LIST,
	AR_KIND_TEST,
} ArKind;

struct _ArJob {
	gint ref;
	ArKind kind;
	gboolean extract; /* EXTRACT, LIST and TEST: x holds the options */
	ArExtractOptions x;
	ArCreateOptions c;
	ArHandler h;
	gpointer data;
	GThread *thread;

	GMutex lock; /* everything below that both threads touch */
	GCond cond;
	ArProgress p;
	gboolean paused, background, applied_background;
	gint cancelled; /* atomic */
	gboolean keep; /* keep what was made when cancelled */
	gboolean done;
	GPid child; /* 7-Zip, while it runs */

	/* The job's own thread only. */
	ArResult result;
	char *error;
	GPtrArray *failures;
	char *output;
	ArBackend backend;
	gint64 started_us;

	/* Unpacking. */
	ArOverwrite overwrite; /* the answer for all, once given */
	char *root; /* where the entries go, absolute */
	char *made_root; /* a folder this job created: removed whole on cancel */
	GPtrArray *created; /* absolute paths this job created, in order */
	dev_t archive_dev;
	ino_t archive_ino;
	char *password; /* the last one that worked */
	gboolean password_cancelled;
	/* libarchive did not recognise the archive and wrote nothing: 7-Zip
	 * is tried instead. */
	gboolean unrecognized;

	/* Listing. */
	GPtrArray *entries;
	ArInfo info;

	/* Packing: the files never to put into the archive (the archive
	 * itself, its temporary file), as struct ArFileId. */
	GArray *skip;
};

typedef struct {
	dev_t dev;
	ino_t ino;
} ArFileId;

/* Back at work after a pause; FALSE when cancelled. */
gboolean ar_job_go_on(ArJob *j);
gboolean ar_job_cancelled(ArJob *j);
void ar_job_fail(ArJob *j, const char *fmt, ...) G_GNUC_PRINTF(2, 3);
void ar_job_entry_failed(ArJob *j, const char *name, const char *fmt, ...)
	G_GNUC_PRINTF(3, 4);
void ar_job_set_current(ArJob *j, const char *name);
/* Progress counters, under the lock. */
void ar_job_progress(ArJob *j, guint64 done, guint64 unpacked, guint64 packed);
void ar_job_set_total(ArJob *j, guint64 total, guint64 unpacked_total,
		      guint files_total);
void ar_job_file_done(ArJob *j);
void ar_job_set_phase(ArJob *j, ArPhase ph);
/* Ask, with the progress marked as waiting meanwhile. */
char *ar_job_ask_password(ArJob *j, const char *entry, gboolean wrong);
ArAnswer ar_job_ask_conflict(ArJob *j, const ArConflict *c);
/* The job's lower priority, applied on its own thread when asked for. */
void ar_job_apply_priority(ArJob *j);

/* ---- paths ----------------------------------------------------------------- */

/* `p' as a relative path inside the destination: "./" and empty parts
 * dropped; NULL when absolute or climbing out with "..". */
char *ar_clean_path(const char *p);
/* A link at `entry' (clean, relative) pointing at `target' stays inside
 * the destination. */
gboolean ar_link_is_safe(const char *entry, const char *target);
/* A new temporary name in `dir' (not created). */
char *ar_temp_path(const char *dir);
guint64 ar_free_space(const char *dir);
/* The folder exists, created (with its parents) when missing; the ones
 * made are recorded as created. */
gboolean ar_make_dirs(ArJob *j, const char *abs, GError **error);

/* ---- unpacking: where an entry goes ------------------------------------------- */

typedef enum {
	AR_PLACE_WRITE, /* write it to `*final' (new, or replacing) */
	AR_PLACE_SKIP,
	AR_PLACE_CANCEL,
} ArPlace;

/* Decide for an entry about to land at `final' (absolute): free, taken
 * (asked, or the mode for all), the archive itself (renamed).  `*final'
 * may change (a new name).  For AR_OVERWRITE_RENAME_EXISTING the file
 * there is renamed here. */
ArPlace ar_place(ArJob *j, char **final, const char *entry, gboolean is_dir,
		 guint64 size, gint64 mtime);
/* After the entry was written to `tmp' (complete): into place at `final',
 * recorded as created. */
gboolean ar_commit(ArJob *j, const char *tmp, const char *final);
/* The parents of `abs' not there yet, recorded as created (about to be). */
void ar_note_parents(ArJob *j, const char *abs);
void ar_note_created(ArJob *j, const char *abs);
/* Undo the recorded creations (cancel, failure). */
void ar_undo_created(ArJob *j);
/* A write that failed because of the drive itself, not of the one entry:
 * what is wrong with it, for the job's report.  NULL for anything else. */
const char *ar_drive_trouble(int err);
/* The same, read out of a message of 7-Zip's. */
const char *ar_drive_trouble_in(const char *message);
/* The smart folder: `root' holding only a folder named `stem' becomes
 * that folder. */
void ar_unnest(ArJob *j, const char *stem);

/* ---- the backends ------------------------------------------------------------------ */

void ar_la_extract(ArJob *j);
void ar_la_list(ArJob *j);
void ar_la_test_job(ArJob *j);
void ar_7z_list(ArJob *j);
void ar_7z_test_job(ArJob *j);
/* For a job with a selection: whether `rel' (clean) is selected, and
 * where it goes (a new string, NULL when not at all). */
char *ar_selected(ArJob *j, const char *rel);
void ar_la_create(ArJob *j);
/* Read the archive whole (Delete after packing tests it first). */
gboolean ar_la_test(ArJob *j, const char *path, GError **error);
void ar_7z_extract(ArJob *j);
void ar_7z_create(ArJob *j);
gboolean ar_7z_test(ArJob *j, const char *path, GError **error);
/* The number a level stands for in `format' (zlib, xz, zstd, bzip2 or
 * 7-Zip levels); 0 for Store. */
int ar_level_number(const char *format, ArLevel l);

/* The inputs of a packing job, walked: what goes in and under which name. */
typedef struct {
	char *abs;
	char *name; /* in the archive */
	gboolean is_dir, is_link;
	guint64 size;
	gint64 mtime;
} ArInput;

/* Every item under `inputs', in order (a folder before its contents),
 * leaving out the archive being written (`skip_dev'/`skip_ino', the
 * temporary file too) and what cannot be packed (reported). */
GPtrArray *ar_walk_inputs(ArJob *j, char **inputs, guint64 *total);
void ar_input_free(ArInput *in);
/* The folder the input names are relative to. */
char *ar_inputs_base(char **inputs);

G_END_DECLS

#endif

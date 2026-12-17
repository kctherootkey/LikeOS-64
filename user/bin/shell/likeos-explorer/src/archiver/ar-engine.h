// LikeOS Archiver: the engine.
//
// One job packs or unpacks, on a thread of its own, through one of two
// backends behind this one interface:
//
//   libarchive  in the process: tar (plain, gz, xz, zst, bz2, lzma, lz, Z),
//               the single compressed files, zip (with its encryption both
//               ways), cpio, iso, cab, lha -- and 7z and rar when 7-Zip is
//               not installed (without encryption then).  Byte-exact
//               progress, and every question (a name taken, a password)
//               asked at the entry it concerns.
//   7-Zip       the program 7zz as a child process: rar (every version,
//               encrypted too), 7z both ways (AES-256, names encrypted on
//               request), arj, and whatever libarchive cannot read.  Its
//               listing is read first, so the same safety rules, password
//               prompt and conflict questions apply; it unpacks into a
//               private folder beside the destination, and the entries are
//               moved into place from there.
//
// The interface's questions (ArHandler) are called on the job's thread and
// block it until answered; the progress (ArProgress) is read whenever the
// caller likes.  Nothing here knows about GTK.
//
// Safety, whichever backend: no entry is written outside the destination
// (absolute paths, "..", and links that lead out are refused and reported),
// no device nodes or set-id bits unless run by root, files are written
// under a temporary name and renamed when complete (a cancelled or failed
// file never leaves half a file under the real name, and a file being
// replaced survives until its replacement is whole), the archive being read
// is never overwritten, and what a cancelled or failed job created is
// removed unless the caller asks to keep it.
//
// Copyright (C) 2026 The LikeOS Project

#ifndef AR_ENGINE_H
#define AR_ENGINE_H

#include <glib.h>

G_BEGIN_DECLS

typedef struct _ArJob ArJob;

typedef enum {
	AR_OVERWRITE_ASK,
	AR_OVERWRITE_ALWAYS,
	AR_OVERWRITE_SKIP,
	AR_OVERWRITE_RENAME_NEW, /* the unpacked file gets "name (2)" */
	AR_OVERWRITE_RENAME_EXISTING, /* the file there does */
} ArOverwrite;

typedef enum {
	AR_PATHS_FULL,
	AR_PATHS_NONE, /* every file straight into the destination */
} ArPathMode;

typedef enum {
	AR_LEVEL_STORE,
	AR_LEVEL_FASTEST,
	AR_LEVEL_FAST,
	AR_LEVEL_NORMAL,
	AR_LEVEL_MAXIMUM,
	AR_LEVEL_ULTRA,
} ArLevel;

typedef enum {
	AR_UPDATE_ADD_REPLACE, /* add, replacing entries of the same name */
	AR_UPDATE_UPDATE_ADD, /* add, replacing only older entries */
	AR_UPDATE_FRESHEN, /* replace older entries, add nothing new */
	AR_UPDATE_OVERWRITE, /* a new archive in its place */
} ArUpdate;

typedef enum {
	AR_ENCRYPT_AES256,
	AR_ENCRYPT_ZIPCRYPTO,
} ArEncryption;

typedef enum {
	AR_BACKEND_AUTO,
	AR_BACKEND_LIBARCHIVE,
	AR_BACKEND_7ZIP,
} ArBackend;

typedef struct {
	char *archive; /* absolute */
	char *dest; /* the folder to unpack into (created if missing) */
	/* Into a new folder "<archive name without extension>" in `dest'
	 * ("<name> (2)" when taken); an archive whose only top-level item is
	 * a folder of that very name is not nested twice. */
	gboolean subfolder;
	ArPathMode paths;
	ArOverwrite overwrite;
	char *password; /* or NULL: asked when needed */
	gboolean delete_archive; /* to the Trash, after a clean finish */
	ArBackend backend;
	/* Only these entries (clean paths; a folder with everything in it),
	 * or NULL for all; and the archive folder they are taken from:
	 * "docs/2026" puts "docs/2026/a.txt" at "a.txt". */
	char **only;
	char *base;
} ArExtractOptions;

/* An entry of an archive, as the viewer lists it. */
typedef struct {
	char *path; /* clean, relative, no trailing slash */
	gboolean dir, link, encrypted;
	guint64 size;
	guint64 packed;
	gboolean packed_known;
	gint64 mtime; /* seconds, or -1 */
	char *method; /* or NULL */
} ArEntry;

/* What the archive is, for Properties. */
typedef struct {
	char *format; /* "ZIP archive" */
	char *method; /* "Deflate", "LZMA2:24 7zAES", ... or NULL */
	guint64 size; /* of the archive file */
	guint64 unpacked;
	guint files, folders;
	gboolean encrypted; /* some entry is */
	gboolean encrypted_names; /* the listing itself needed the password */
	int solid; /* 1, 0, -1 unknown */
	char *comment; /* or NULL */
} ArInfo;

typedef struct {
	char **inputs; /* absolute paths, NULL-terminated */
	char *output; /* the archive, absolute */
	char *format; /* an ExArchiveFormat id: "zip", "tar.xz", "xz", ... */
	ArLevel level;
	char *password; /* or NULL */
	ArEncryption encryption; /* zip */
	gboolean encrypt_names; /* 7z */
	ArUpdate update; /* when `output' exists */
	gboolean delete_inputs; /* to the Trash, after the archive tested whole */
	ArBackend backend;
	/* The folder of the archive the inputs go into (a clean path:
	 * "docs/2026"), or NULL for its top. */
	char *into;
} ArCreateOptions;

typedef enum {
	AR_ANSWER_YES, /* replace */
	AR_ANSWER_YES_ALL,
	AR_ANSWER_NO, /* skip */
	AR_ANSWER_NO_ALL,
	AR_ANSWER_RENAME, /* keep both: the new one renamed */
	AR_ANSWER_CANCEL,
} ArAnswer;

typedef struct {
	const char *path; /* the file there, absolute */
	const char *entry; /* the entry's name in the archive */
	guint64 new_size;
	gint64 new_mtime; /* seconds, or -1 */
	guint64 old_size;
	gint64 old_mtime;
} ArConflict;

typedef struct {
	/* A password for `archive' (`entry' the encrypted item, or NULL when
	 * the listing itself is encrypted); `wrong' when the last one given
	 * did not fit.  A new string, or NULL to stop the job (cancelled). */
	char *(*ask_password)(ArJob *job, const char *archive, const char *entry,
			      gboolean wrong, gpointer data);
	ArAnswer (*ask_conflict)(ArJob *job, const ArConflict *c,
				 gpointer data);
	/* The job ended (on its thread). */
	void (*finished)(ArJob *job, gpointer data);
} ArHandler;

typedef enum {
	AR_PHASE_PREPARING, /* reading the listing, counting the input */
	AR_PHASE_RUNNING,
	AR_PHASE_FINISHING, /* moving into place, testing, cleaning up */
	AR_PHASE_DONE,
} ArPhase;

typedef struct {
	ArPhase phase;
	/* The bar: `done' of `total' (bytes of the archive read when
	 * unpacking, of the input read when packing). */
	guint64 total, done;
	/* What 7-Zip's window shows: the unpacked bytes (written when
	 * unpacking, read when packing), the packed ones (of the archive),
	 * and the unpacked size of everything when known (else 0). */
	guint64 unpacked, packed, unpacked_total;
	guint files, files_total; /* files_total 0: not known */
	guint errors;
	char *current; /* the entry being worked on, a new string or NULL */
	gboolean paused;
	gboolean waiting; /* a question is open */
} ArProgress;

typedef enum {
	AR_RESULT_RUNNING,
	AR_RESULT_OK,
	AR_RESULT_PARTIAL, /* done, but some entries failed or were skipped */
	AR_RESULT_FAILED,
	AR_RESULT_CANCELLED,
} ArResult;

/* Once, before any job: names in UTF-8 whatever the locale. */
void ar_engine_init(void);

ArJob *ar_job_new_extract(const ArExtractOptions *o, const ArHandler *h,
			  gpointer data);
ArJob *ar_job_new_create(const ArCreateOptions *o, const ArHandler *h,
			 gpointer data);
/* Read the listing (the viewer), or read everything to test it.  Only
 * `archive', `password' and `backend' of `o' are used. */
ArJob *ar_job_new_list(const ArExtractOptions *o, const ArHandler *h,
		       gpointer data);
ArJob *ar_job_new_test(const ArExtractOptions *o, const ArHandler *h,
		       gpointer data);
ArJob *ar_job_ref(ArJob *j);
void ar_job_unref(ArJob *j);

void ar_job_start(ArJob *j);
/* Until the job has ended. */
void ar_job_wait(ArJob *j);
gboolean ar_job_is_extract(ArJob *j);

void ar_job_set_paused(ArJob *j, gboolean paused);
/* Stop: what the job made so far is removed, unless `keep'. */
void ar_job_cancel(ArJob *j, gboolean keep);
/* Run at a lower priority (Background), or normal again. */
void ar_job_set_background(ArJob *j, gboolean background);

void ar_job_get_progress(ArJob *j, ArProgress *p);
void ar_progress_clear(ArProgress *p);

ArResult ar_job_result(ArJob *j);
/* Why it failed, or NULL. */
const char *ar_job_error(ArJob *j);
/* "name: reason" for each entry that failed or was left out. */
GPtrArray *ar_job_failures(ArJob *j);
/* What was made: the folder unpacked into, or the archive written. */
const char *ar_job_output(ArJob *j);
/* The backend that ran the job. */
ArBackend ar_job_backend(ArJob *j);
/* A listing job's entries (ArEntry, in archive order) and facts. */
GPtrArray *ar_job_entries(ArJob *j);
const ArInfo *ar_job_info(ArJob *j);
/* The password that opened the archive, or NULL (the viewer keeps it
 * while its window is open). */
const char *ar_job_password(ArJob *j);
void ar_entry_free(ArEntry *e);

/* 7-Zip's program, or NULL when not installed (AR_7ZIP in the environment
 * names another; tests use it). */
const char *ar_7zip_program(void);

/* The level's name ("Normal") and the numbers it maps to per format, for
 * the Add dialog's list: whether `format' offers `level' at all. */
const char *ar_level_label(ArLevel l);
gboolean ar_level_offered(const char *format, ArLevel l);
ArLevel ar_level_default(const char *format);

/* How the archive is unpacked: the backend AR_BACKEND_AUTO picks. */
ArBackend ar_backend_for_archive(const char *archive);
/* Whether `format' can be written with a password here. */
gboolean ar_format_can_encrypt(const char *format);

/* Remove `path' and everything under it, never following a link. */
gboolean ar_remove_tree(const char *path);

G_END_DECLS

#endif

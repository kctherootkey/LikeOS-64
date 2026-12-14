// LikeOS Archiver: its windows.
//
//   the Unpack dialog   where and how to unpack one or more archives
//   the Add dialog      the archive to make of files and folders
//   the progress window one or more jobs one after the other, with what
//                       7-Zip's window shows, Background, Pause, Cancel,
//                       the questions on the way and a report at the end
//   the viewer          an archive's contents, browsed like a folder
//
// Copyright (C) 2026 The LikeOS Project

#ifndef AR_APP_H
#define AR_APP_H

#include <gtk/gtk.h>

#include "archiver/ar-engine.h"

G_BEGIN_DECLS

/* ---- the progress window ----------------------------------------------------- */

typedef struct _ArRun ArRun;
/* All jobs ended: the worst result of them. */
typedef void (*ArRunDone)(ArRun *r, ArResult result, gpointer data);

/* `parent' the window it belongs to (the viewer), or NULL for a window of
 * its own (the taskbar shows it with the percentage). */
ArRun *ar_run_new(GtkWindow *parent);
void ar_run_add_extract(ArRun *r, const ArExtractOptions *o);
void ar_run_add_create(ArRun *r, const ArCreateOptions *o);
void ar_run_add_test(ArRun *r, const ArExtractOptions *o);
/* The window shows only once the work takes longer than a moment, and
 * closes without a word when all went well (opening a file from the
 * viewer). */
void ar_run_set_quiet(ArRun *r, gboolean quiet);
/* Starts; `done' (or NULL) is called on the main thread at the end, after
 * which the run is gone. */
void ar_run_start(ArRun *r, ArRunDone done, gpointer data);
/* In `done': the password the last job used and what it made. */
const char *ar_run_password(ArRun *r);
const char *ar_run_output(ArRun *r);

void ar_extract_options_clear(ArExtractOptions *o);
void ar_create_options_clear(ArCreateOptions *o);

/* ---- the dialogs ------------------------------------------------------------- */

/* Asks how to unpack `archives' (absolute, NULL-terminated); fills in
 * `o' (dest, subfolder, paths, overwrite, password, delete_archive; the
 * caller sets archive per job).  `selection': the number of items chosen
 * in the viewer to unpack (no "delete the archive"), or 0 for all of it.
 * FALSE when cancelled. */
gboolean ar_extract_dialog(GtkWindow *parent, char **archives,
			   guint selection, ArExtractOptions *o);
/* Asks what archive to make of `inputs' (absolute, NULL-terminated);
 * fills in `o' completely.  FALSE when cancelled. */
gboolean ar_add_dialog(GtkWindow *parent, char **inputs, ArCreateOptions *o);

/* ---- the viewer --------------------------------------------------------------- */

/* A viewer window for `archive' (absolute); `password' one known already,
 * or NULL. */
void ar_viewer_open(const char *archive, const char *password);

G_END_DECLS

#endif

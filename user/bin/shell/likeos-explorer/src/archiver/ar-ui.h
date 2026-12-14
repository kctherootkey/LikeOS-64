// LikeOS Archiver: what its windows share.
//
// The archiver's windows are built from the same pieces as Explorer's: a
// form dialog is Explorer's Properties dialog (a header on white with the
// picture, the title and a line under it, then cards of labelled rows on
// the window colour, the buttons in a footer band), a question is
// Explorer's message box (a badge, the question in a larger type, the
// details, the answers in a footer band).  The LikeOS theme styles both
// (.ex-properties, .ex-ask) and the archiver's own parts (.ar-*).
//
// Copyright (C) 2026 The LikeOS Project

#ifndef AR_UI_H
#define AR_UI_H

#include <gtk/gtk.h>

#include "archiver/ar-engine.h"

G_BEGIN_DECLS

#define AR_APP_ICON "likeos-archiver"

/* Every window of the program carries the class; the program keeps
 * running while one is open (ar_ui_hold/ar_ui_release). */
void ar_ui_init(void);
void ar_ui_hold(void);
void ar_ui_release(void);
/* Quit once the last window is gone, with this exit status. */
void ar_ui_set_status(int status);
int ar_ui_status(void);

/* ---- form dialogs ------------------------------------------------------------ */

/* A dialog with the header (`icon' a GIcon or NULL for the program's own,
 * `title', `subtitle' -- kept in "ar-subtitle" for later changes) and an
 * empty page; returns the dialog, the page in `*page'. */
GtkWidget *ar_ui_form_new(GtkWindow *parent, const char *window_title,
			  GIcon *icon, const char *title, const char *subtitle,
			  GtkWidget **page);
void ar_ui_form_set_subtitle(GtkWidget *dialog, const char *subtitle);
/* A card on `page' under `heading' (or none): a grid for ar_ui_row()
 * (the heading and the card in its data "ar-heading", "ar-card"). */
GtkWidget *ar_ui_card(GtkWidget *page, const char *heading);
/* A row of a card's grid: the label (with its mnemonic) and `value'. */
GtkWidget *ar_ui_row(GtkWidget *grid, int *row, const char *mnemonic,
		     GtkWidget *value);
/* A row spanning both columns (a check box, a note). */
void ar_ui_row_wide(GtkWidget *grid, int *row, GtkWidget *w);
/* A password field: hidden text, with a show/hide button at its end. */
GtkWidget *ar_ui_password_entry(void);

/* ---- questions -------------------------------------------------------------- */

typedef enum {
	AR_BADGE_INFO,
	AR_BADGE_WARNING,
	AR_BADGE_ERROR,
	AR_BADGE_QUESTION,
	AR_BADGE_LOCK,
} ArBadge;

/* A message box: `instruction' in the large type, `text' under it,
 * `details' (or NULL) behind a "Details" toggle, then the buttons, given
 * as mnemonic/response pairs ending with NULL; the first is the default.
 * Runs modally; returns the response. */
int ar_ui_message(GtkWindow *parent, ArBadge badge, const char *title,
		  const char *instruction, const char *text,
		  const char *details, ...) G_GNUC_NULL_TERMINATED;
void ar_ui_error(GtkWindow *parent, const char *instruction, const char *text);

/* The password question.  `archive' the archive's path, `entry' the item
 * (NULL: the archive's contents), `wrong' when the last one did not fit.
 * A new string, or NULL when cancelled. */
char *ar_ui_ask_password(GtkWindow *parent, const char *archive,
			 const char *entry, gboolean wrong);
/* A name taken: Yes, Yes to all, No, No to all, Rename, Cancel. */
ArAnswer ar_ui_ask_conflict(GtkWindow *parent, const ArConflict *c);

/* The same two questions from a job's thread: asked on the main thread,
 * the calling thread waiting for the answer. */
char *ar_ui_ask_password_wait(GtkWindow *parent, const char *archive,
			      const char *entry, gboolean wrong);
ArAnswer ar_ui_ask_conflict_wait(GtkWindow *parent, const ArConflict *c);
/* The same, the parent picked on the main thread when the question is
 * asked: a window that shows itself then is the one the question is over. */
typedef GtkWindow *(*ArUiParentFn)(gpointer data);
char *ar_ui_ask_password_wait_over(ArUiParentFn fn, gpointer data,
				   const char *archive, const char *entry,
				   gboolean wrong);
ArAnswer ar_ui_ask_conflict_wait_over(ArUiParentFn fn, gpointer data,
				      const ArConflict *c);

/* ---- small things ----------------------------------------------------------- */

/* "1.4 MB" */
char *ar_ui_size(guint64 bytes);
/* "00:01:23" */
char *ar_ui_duration(gint64 seconds);
/* A file's icon by its name (and whether it is a folder). */
GIcon *ar_ui_icon_for_name(const char *name, gboolean dir);
/* The folder the user is shown for a path: "~/Documents/photos". */
char *ar_ui_display_path(const char *path);
/* Open `path' (a folder or file) the way a double click does. */
void ar_ui_open_path(GtkWindow *parent, const char *path);
/* A line on standard error when AR_TRACE is set: what the windows did,
 * for the tests that drive them. */
void ar_ui_trace(const char *fmt, ...) G_GNUC_PRINTF(1, 2);

G_END_DECLS

#endif

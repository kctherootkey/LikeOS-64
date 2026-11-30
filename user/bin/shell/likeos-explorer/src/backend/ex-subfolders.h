// LikeOS Explorer: the folders inside a folder, for the navigation pane's
// tree.
//
// Only folders (and links to folders) are listed, sorted the way the file
// view sorts names, each with whether it holds folders of its own -- so the
// tree shows an expander only where opening it shows something.  Read in a
// worker thread; the main loop never waits for the disk.
//
// Copyright (C) 2026 The LikeOS Project

#ifndef EX_SUBFOLDERS_H
#define EX_SUBFOLDERS_H

#include <gio/gio.h>

G_BEGIN_DECLS

/* How many names of a folder are looked at to tell whether it holds a
 * folder; past that it is taken to hold one (opening it then tells). */
#define EX_SUBFOLDERS_PEEK_LIMIT 4096

typedef struct {
	GFile *file;
	char *name; /* the display name */
	char *collate_key;
	/* It holds folders (or might: a folder elsewhere than on a local
	 * disk, or one too large to look through). */
	gboolean has_subfolders;
} ExSubfolder;

void ex_subfolder_free(ExSubfolder *f);

/* Read the folders of `dir'; hidden ones (dot names, backups, the folder's
 * .hidden list) only with `show_hidden'. */
void ex_subfolders_async(GFile *dir, gboolean show_hidden,
			 GCancellable *cancellable, GAsyncReadyCallback done,
			 gpointer user_data);
/* A GPtrArray of ExSubfolder (freed with the array), sorted; NULL with
 * `error' set when the folder could not be read or the read was
 * cancelled. */
GPtrArray *ex_subfolders_finish(GAsyncResult *res, GError **error);

/* The same, on the calling thread (for the tests). */
GPtrArray *ex_subfolders_read(GFile *dir, gboolean show_hidden,
			      GCancellable *cancellable, GError **error);

G_END_DECLS

#endif

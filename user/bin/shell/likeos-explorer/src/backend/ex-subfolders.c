// LikeOS Explorer: the folders inside a folder.
//
// Copyright (C) 2026 The LikeOS Project

#include "backend/ex-subfolders.h"
#include "backend/ex-util.h"

#define LIST_ATTRS                                                          \
	G_FILE_ATTRIBUTE_STANDARD_NAME ","                                  \
	G_FILE_ATTRIBUTE_STANDARD_DISPLAY_NAME ","                          \
	G_FILE_ATTRIBUTE_STANDARD_TYPE ","                                  \
	G_FILE_ATTRIBUTE_STANDARD_IS_HIDDEN ","                             \
	G_FILE_ATTRIBUTE_STANDARD_IS_BACKUP

#define PEEK_ATTRS                                                          \
	G_FILE_ATTRIBUTE_STANDARD_NAME ","                                  \
	G_FILE_ATTRIBUTE_STANDARD_TYPE ","                                  \
	G_FILE_ATTRIBUTE_STANDARD_IS_HIDDEN ","                             \
	G_FILE_ATTRIBUTE_STANDARD_IS_BACKUP

void ex_subfolder_free(ExSubfolder *f)
{
	if (!f)
		return;
	g_clear_object(&f->file);
	g_free(f->name);
	g_free(f->collate_key);
	g_free(f);
}

/* Listings follow links, so a link to a folder reports the folder's type,
 * as in the file view. */
static gboolean info_is_folder(GFileInfo *info)
{
	GFileType t = g_file_info_get_file_type(info);

	return t == G_FILE_TYPE_DIRECTORY || t == G_FILE_TYPE_MOUNTABLE;
}

static gboolean info_is_hidden(GFileInfo *info)
{
	if (g_file_info_has_attribute(info, G_FILE_ATTRIBUTE_STANDARD_IS_HIDDEN) &&
	    g_file_info_get_is_hidden(info))
		return TRUE;
	if (g_file_info_has_attribute(info, G_FILE_ATTRIBUTE_STANDARD_IS_BACKUP) &&
	    g_file_info_get_is_backup(info))
		return TRUE;
	return ex_name_is_hidden(g_file_info_get_name(info));
}

/* Whether `dir' holds a folder that would be listed. */
static gboolean peek_subfolders(GFile *dir, gboolean show_hidden,
				GCancellable *cancel)
{
	GFileEnumerator *en;
	GFileInfo *info;
	gboolean found = FALSE;
	guint seen = 0;

	/* Asking a server for every folder's contents would make opening a
	 * network folder as slow as reading all of it: offer the expander. */
	if (!g_file_is_native(dir))
		return TRUE;
	en = g_file_enumerate_children(dir, PEEK_ATTRS, G_FILE_QUERY_INFO_NONE,
				       cancel, NULL);
	if (!en)
		return FALSE; /* unreadable: nothing would open below it */
	while (!found && (info = g_file_enumerator_next_file(en, cancel, NULL))) {
		if (info_is_folder(info) && (show_hidden || !info_is_hidden(info)))
			found = TRUE;
		g_object_unref(info);
		if (++seen >= EX_SUBFOLDERS_PEEK_LIMIT && !found) {
			found = TRUE;
			break;
		}
	}
	g_file_enumerator_close(en, NULL, NULL);
	g_object_unref(en);
	return found;
}

static int by_name(gconstpointer a, gconstpointer b)
{
	const ExSubfolder *x = *(ExSubfolder *const *)a;
	const ExSubfolder *y = *(ExSubfolder *const *)b;
	int r = g_strcmp0(x->collate_key, y->collate_key);

	return r ? r : g_strcmp0(x->name, y->name);
}

GPtrArray *ex_subfolders_read(GFile *dir, gboolean show_hidden,
			      GCancellable *cancel, GError **error)
{
	GFileEnumerator *en;
	GFileInfo *info;
	GPtrArray *out;
	GError *err = NULL;

	en = g_file_enumerate_children(dir, LIST_ATTRS, G_FILE_QUERY_INFO_NONE,
				       cancel, error);
	if (!en)
		return NULL;
	out = g_ptr_array_new_with_free_func((GDestroyNotify)ex_subfolder_free);
	while ((info = g_file_enumerator_next_file(en, cancel, &err))) {
		if (info_is_folder(info) && (show_hidden || !info_is_hidden(info))) {
			ExSubfolder *f = g_new0(ExSubfolder, 1);
			const char *dn = g_file_info_get_display_name(info);

			f->file = g_file_enumerator_get_child(en, info);
			f->name = g_strdup(dn ? dn : g_file_info_get_name(info));
			f->collate_key = ex_collate_key(f->name);
			g_ptr_array_add(out, f);
		}
		g_object_unref(info);
	}
	g_file_enumerator_close(en, NULL, NULL);
	g_object_unref(en);
	/* A name that could not be read ends the listing early: what was
	 * read so far still shows, as in the file view; a cancel does not. */
	if (err && g_error_matches(err, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
		g_propagate_error(error, err);
		g_ptr_array_unref(out);
		return NULL;
	}
	g_clear_error(&err);
	for (guint i = 0; i < out->len; i++) {
		ExSubfolder *f = g_ptr_array_index(out, i);

		if (g_cancellable_set_error_if_cancelled(cancel, error)) {
			g_ptr_array_unref(out);
			return NULL;
		}
		f->has_subfolders = peek_subfolders(f->file, show_hidden, cancel);
	}
	if (g_cancellable_set_error_if_cancelled(cancel, error)) {
		g_ptr_array_unref(out);
		return NULL;
	}
	g_ptr_array_sort(out, by_name);
	return out;
}

typedef struct {
	GFile *dir;
	gboolean show_hidden;
} Job;

static void job_free(Job *j)
{
	g_object_unref(j->dir);
	g_free(j);
}

static void run(GTask *task, gpointer src, gpointer data, GCancellable *cancel)
{
	Job *j = data;
	GError *err = NULL;
	GPtrArray *out = ex_subfolders_read(j->dir, j->show_hidden, cancel, &err);

	if (out)
		g_task_return_pointer(task, out, (GDestroyNotify)g_ptr_array_unref);
	else
		g_task_return_error(task, err);
}

void ex_subfolders_async(GFile *dir, gboolean show_hidden,
			 GCancellable *cancellable, GAsyncReadyCallback done,
			 gpointer user_data)
{
	GTask *task = g_task_new(NULL, cancellable, done, user_data);
	Job *j = g_new0(Job, 1);

	j->dir = g_object_ref(dir);
	j->show_hidden = show_hidden;
	g_task_set_task_data(task, j, (GDestroyNotify)job_free);
	g_task_set_source_tag(task, ex_subfolders_async);
	/* The result is the caller's to judge: a cancelled read still ends in
	 * `done', which then sees the cancel. */
	g_task_set_return_on_cancel(task, FALSE);
	g_task_run_in_thread(task, run);
	g_object_unref(task);
}

GPtrArray *ex_subfolders_finish(GAsyncResult *res, GError **error)
{
	g_return_val_if_fail(g_task_is_valid(res, NULL), NULL);
	return g_task_propagate_pointer(G_TASK(res), error);
}

// LikeOS Archiver: the Add dialog.
//
// 7-Zip's "Add to archive" in the LikeOS dialog look: the archive (its
// name, its folder and Browse), the format and the level offered for it,
// what to do with an archive of that name already there, a password with
// its confirmation and the encryption method for the formats that keep
// one (zip: AES-256 or ZipCrypto; 7z: AES-256, names hidden on request),
// and whether to move the files to the Trash once packed (only after the
// new archive has been read through whole).  The header counts what goes
// in while the dialog is open.
//
// Copyright (C) 2026 The LikeOS Project

#include "archiver/ar-app.h"
#include "archiver/ar-ui.h"
#include "backend/ex-archive.h"
#include "ui/ex-style.h"

#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

typedef struct {
	GtkWidget *dialog, *name, *folder, *browse, *format, *level;
	GtkWidget *update_label, *update, *exists_note;
	GtkWidget *enc_heading, *enc_card, *password, *confirm, *method_label, *method;
	GtkWidget *names, *mismatch, *delete_inputs, *ok;
	char **inputs;
	char *dir; /* the archive's folder */
	gboolean one_file; /* a single regular file goes in */
	char *format_id; /* the format chosen */
	GCancellable *count;
} Dlg;

/* ---- counting what goes in -------------------------------------------------------- */

typedef struct {
	guint64 bytes;
	guint files, folders;
} Count;

static void count_path(const char *path, Count *c, GCancellable *cancel)
{
	struct stat st;

	if (g_cancellable_is_cancelled(cancel) || lstat(path, &st) != 0)
		return;
	if (S_ISDIR(st.st_mode)) {
		GDir *dir = g_dir_open(path, 0, NULL);
		const char *n;

		c->folders++;
		while (dir && (n = g_dir_read_name(dir))) {
			char *p = g_build_filename(path, n, NULL);

			count_path(p, c, cancel);
			g_free(p);
		}
		if (dir)
			g_dir_close(dir);
	} else {
		c->files++;
		if (S_ISREG(st.st_mode))
			c->bytes += st.st_size;
	}
}

static void count_thread(GTask *task, gpointer src, gpointer data,
			 GCancellable *cancel)
{
	char **inputs = data;
	Count *c = g_new0(Count, 1);

	for (char **p = inputs; *p; p++)
		count_path(*p, c, cancel);
	g_task_return_pointer(task, c, g_free);
}

static void counted(GObject *src, GAsyncResult *res, gpointer data)
{
	Count *c = g_task_propagate_pointer(G_TASK(res), NULL);
	Dlg *d = data;

	if (c && !g_cancellable_is_cancelled(g_task_get_cancellable(G_TASK(res)))) {
		char *size = ar_ui_size(c->bytes);
		char *s;

		if (c->folders)
			s = g_strdup_printf("%u %s, %u %s · %s", c->files,
					    c->files == 1 ? "file" : "files", c->folders,
					    c->folders == 1 ? "folder" : "folders", size);
		else
			s = g_strdup_printf("%u %s · %s", c->files,
					    c->files == 1 ? "file" : "files", size);
		ar_ui_form_set_subtitle(d->dialog, s);
		g_free(s);
		g_free(size);
	}
	g_free(c);
}

/* ---- the choices -------------------------------------------------------------------- */

static const ExArchiveFormat *chosen(Dlg *d)
{
	return ex_archive_format(d->format_id);
}

static char *archive_path(Dlg *d)
{
	char *n = g_strstrip(g_strdup(gtk_entry_get_text(GTK_ENTRY(d->name))));
	char *p;

	if (!*n || strchr(n, '/') || !strcmp(n, ".") || !strcmp(n, "..")) {
		g_free(n);
		return NULL;
	}
	p = g_build_filename(d->dir, n, NULL);
	g_free(n);
	return p;
}

static gboolean updatable(const char *id)
{
	const ExArchiveFormat *f = ex_archive_format(id);

	return f && !f->single;
}

static void refresh(Dlg *d)
{
	const ExArchiveFormat *f = chosen(d);
	char *path = archive_path(d);
	gboolean exists = path && g_file_test(path, G_FILE_TEST_EXISTS);
	gboolean enc = ar_format_can_encrypt(f->id);
	const char *pw = gtk_entry_get_text(GTK_ENTRY(d->password));
	const char *cf = gtk_entry_get_text(GTK_ENTRY(d->confirm));
	gboolean match = !strcmp(pw, cf);

	gtk_widget_set_visible(d->update_label, exists && updatable(f->id));
	gtk_widget_set_visible(d->update, exists && updatable(f->id));
	gtk_widget_set_visible(d->exists_note, exists);
	if (exists)
		gtk_label_set_text(GTK_LABEL(d->exists_note),
				   updatable(f->id) ?
					   "An archive of this name is there: the files are added to it." :
					   "A file of this name is there: it will be replaced.");
	if (exists && updatable(f->id) &&
	    gtk_combo_box_get_active(GTK_COMBO_BOX(d->update)) == AR_UPDATE_OVERWRITE)
		gtk_label_set_text(GTK_LABEL(d->exists_note),
				   "An archive of this name is there: it will be replaced.");
	gtk_widget_set_visible(d->enc_heading, enc);
	gtk_widget_set_visible(d->enc_card, enc);
	gtk_widget_set_visible(d->method_label, !strcmp(f->id, "zip"));
	gtk_widget_set_visible(d->method, !strcmp(f->id, "zip"));
	gtk_widget_set_visible(d->names, f->encrypt_names);
	gtk_widget_set_sensitive(d->names, *pw != 0);
	gtk_widget_set_visible(d->mismatch, enc && *cf && !match);
	gtk_widget_set_sensitive(d->level, f->levels);
	gtk_widget_set_sensitive(d->ok, path && (!enc || match || !*pw));
	g_free(path);
}

static void fill_levels(Dlg *d)
{
	const ExArchiveFormat *f = chosen(d);
	ArLevel dflt = ar_level_default(f->id);
	int active = 0, i = 0;

	gtk_combo_box_text_remove_all(GTK_COMBO_BOX_TEXT(d->level));
	for (ArLevel l = AR_LEVEL_STORE; l <= AR_LEVEL_ULTRA; l++) {
		char id[4];

		if (!ar_level_offered(f->id, l))
			continue;
		g_snprintf(id, sizeof(id), "%d", (int)l);
		gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(d->level), id, ar_level_label(l));
		if (l == dflt)
			active = i;
		i++;
	}
	if (!i)
		gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(d->level), "0", "None");
	gtk_combo_box_set_active(GTK_COMBO_BOX(d->level), active);
}

/* The name follows the format: its archive extension swapped. */
static void rename_for_format(Dlg *d, const ExArchiveFormat *old,
			      const ExArchiveFormat *now)
{
	const char *n = gtk_entry_get_text(GTK_ENTRY(d->name));
	gsize len = strlen(n), el = old ? strlen(old->ext) : 0;
	char *stem;

	if (old && len > el && !g_ascii_strcasecmp(n + len - el, old->ext))
		stem = g_strndup(n, len - el);
	else
		stem = g_strdup(n);
	{
		char *name = g_strconcat(stem, now->ext, NULL);

		gtk_entry_set_text(GTK_ENTRY(d->name), name);
		g_free(name);
	}
	g_free(stem);
}

static void on_format(GtkComboBox *c, Dlg *d)
{
	const char *id = gtk_combo_box_get_active_id(c);
	const ExArchiveFormat *old = chosen(d);

	if (!id || !strcmp(id, d->format_id))
		return;
	g_free(d->format_id);
	d->format_id = g_strdup(id);
	rename_for_format(d, old, chosen(d));
	fill_levels(d);
	refresh(d);
}

static void on_changed(GtkWidget *w, Dlg *d)
{
	refresh(d);
}

static void on_browse(GtkButton *b, Dlg *d)
{
	GtkWidget *fc = gtk_file_chooser_dialog_new("Save the archive as",
						    GTK_WINDOW(d->dialog),
						    GTK_FILE_CHOOSER_ACTION_SAVE, "_Cancel",
						    GTK_RESPONSE_CANCEL, "_Select",
						    GTK_RESPONSE_ACCEPT, NULL);

	gtk_file_chooser_set_current_folder(GTK_FILE_CHOOSER(fc), d->dir);
	gtk_file_chooser_set_current_name(GTK_FILE_CHOOSER(fc),
					  gtk_entry_get_text(GTK_ENTRY(d->name)));
	if (gtk_dialog_run(GTK_DIALOG(fc)) == GTK_RESPONSE_ACCEPT) {
		char *p = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(fc));

		if (p) {
			char *base = g_path_get_basename(p);
			char *shown;

			g_free(d->dir);
			d->dir = g_path_get_dirname(p);
			shown = ar_ui_display_path(d->dir);
			gtk_label_set_text(GTK_LABEL(d->folder), shown);
			g_free(shown);
			gtk_entry_set_text(GTK_ENTRY(d->name), base);
			g_free(base);
		}
		g_free(p);
	}
	gtk_widget_destroy(fc);
	refresh(d);
}

static GtkWidget *note(const char *text, const char *klass)
{
	GtkWidget *l = gtk_label_new(text);

	gtk_label_set_xalign(GTK_LABEL(l), 0);
	gtk_label_set_line_wrap(GTK_LABEL(l), TRUE);
	gtk_label_set_max_width_chars(GTK_LABEL(l), 46);
	ex_style_add(l, klass);
	return l;
}

static gboolean one_regular_file(char **inputs)
{
	struct stat st;

	return inputs[0] && !inputs[1] && lstat(inputs[0], &st) == 0 &&
	       S_ISREG(st.st_mode);
}

static gboolean inside(const char *path, const char *dir)
{
	gsize n = strlen(dir);

	return !strcmp(path, dir) ||
	       (!strncmp(path, dir, n) && (path[n] == '/' || (n == 1 && dir[0] == '/')));
}

gboolean ar_add_dialog(GtkWindow *parent, char **inputs, ArCreateOptions *o)
{
	static const char *const updates[] = {
		"Add and replace files",
		"Update and add files",
		"Freshen existing files",
		"Replace the whole archive",
		NULL,
	};
	Dlg d = { 0 };
	GtkWidget *page, *grid, *row_box;
	GIcon *icon = g_themed_icon_new_with_default_fallbacks("likeos-compress");
	guint nformats, n = g_strv_length(inputs);
	const ExArchiveFormat *formats = ex_archive_formats(&nformats);
	char *name = NULL, *shown, *title;
	const char *plan;
	int row = 0;
	gboolean ok = FALSE;
	GTask *task;

	d.inputs = inputs;
	d.one_file = one_regular_file(inputs);
	plan = ex_archive_add_plan((const char *const *)inputs, n, "zip", &d.dir, &name);
	d.format_id = g_strdup(plan);
	if (n == 1) {
		char *base = g_path_get_basename(inputs[0]);

		title = g_strdup_printf("Add %s to an archive", base);
		g_free(base);
	} else {
		title = g_strdup_printf("Add %u items to an archive", n);
	}
	d.dialog = ar_ui_form_new(parent, "Add to archive", icon, title, "Counting…", &page);
	g_object_unref(icon);
	g_free(title);

	grid = ar_ui_card(page, "ARCHIVE");
	d.name = gtk_entry_new();
	gtk_entry_set_text(GTK_ENTRY(d.name), name);
	gtk_entry_set_activates_default(GTK_ENTRY(d.name), TRUE);
	gtk_entry_set_width_chars(GTK_ENTRY(d.name), 38);
	ar_ui_row(grid, &row, "_Name", d.name);
	row_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	shown = ar_ui_display_path(d.dir);
	d.folder = gtk_label_new(shown);
	g_free(shown);
	gtk_label_set_xalign(GTK_LABEL(d.folder), 0);
	gtk_label_set_ellipsize(GTK_LABEL(d.folder), PANGO_ELLIPSIZE_MIDDLE);
	d.browse = gtk_button_new_with_mnemonic("_Browse…");
	ex_style_add(d.browse, "ex-props-choose");
	gtk_box_pack_start(GTK_BOX(row_box), d.folder, TRUE, TRUE, 0);
	gtk_box_pack_start(GTK_BOX(row_box), d.browse, FALSE, FALSE, 0);
	ar_ui_row(grid, &row, "In", row_box);
	d.format = gtk_combo_box_text_new();
	for (guint i = 0; i < nformats; i++) {
		if (formats[i].single && !d.one_file)
			continue;
		gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(d.format), formats[i].id,
					  formats[i].label);
	}
	gtk_combo_box_set_active_id(GTK_COMBO_BOX(d.format), d.format_id);
	ar_ui_row(grid, &row, "_Format", d.format);
	d.level = gtk_combo_box_text_new();
	ar_ui_row(grid, &row, "Co_mpression", d.level);
	d.update = gtk_combo_box_text_new();
	for (int i = 0; updates[i]; i++)
		gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(d.update), updates[i]);
	gtk_combo_box_set_active(GTK_COMBO_BOX(d.update), AR_UPDATE_ADD_REPLACE);
	d.update_label = ar_ui_row(grid, &row, "_Update", d.update);
	d.exists_note = note("", EX_CLASS_DIM);
	gtk_grid_attach(GTK_GRID(grid), d.exists_note, 1, row++, 1, 1);

	grid = ar_ui_card(page, "ENCRYPTION");
	d.enc_heading = g_object_get_data(G_OBJECT(grid), "ar-heading");
	d.enc_card = g_object_get_data(G_OBJECT(grid), "ar-card");
	row = 0;
	d.password = ar_ui_password_entry();
	gtk_entry_set_activates_default(GTK_ENTRY(d.password), TRUE);
	ar_ui_row(grid, &row, "_Password", d.password);
	d.confirm = ar_ui_password_entry();
	gtk_entry_set_activates_default(GTK_ENTRY(d.confirm), TRUE);
	ar_ui_row(grid, &row, "Confi_rm", d.confirm);
	d.mismatch = note("The passwords do not match.", "ar-warning-note");
	gtk_grid_attach(GTK_GRID(grid), d.mismatch, 1, row++, 1, 1);
	d.method = gtk_combo_box_text_new();
	gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(d.method), "aes", "AES-256");
	gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(d.method), "zipcrypto",
				  "ZipCrypto (weak, for old programs)");
	gtk_combo_box_set_active(GTK_COMBO_BOX(d.method), 0);
	d.method_label = ar_ui_row(grid, &row, "Metho_d", d.method);
	d.names = gtk_check_button_new_with_mnemonic("Encrypt file nam_es too");
	ar_ui_row_wide(grid, &row, d.names);

	grid = ar_ui_card(page, "AFTER PACKING");
	row = 0;
	d.delete_inputs = gtk_check_button_new_with_mnemonic(
		n == 1 ? "Move it to the _Trash once packed and tested" :
			 "Move them to the _Trash once packed and tested");
	ar_ui_row_wide(grid, &row, d.delete_inputs);

	gtk_dialog_add_button(GTK_DIALOG(d.dialog), "_Cancel", GTK_RESPONSE_CANCEL);
	d.ok = gtk_dialog_add_button(GTK_DIALOG(d.dialog), "_Add", GTK_RESPONSE_OK);
	ex_style_add(d.ok, "suggested-action");
	gtk_dialog_set_default_response(GTK_DIALOG(d.dialog), GTK_RESPONSE_OK);

	fill_levels(&d);
	g_signal_connect(d.format, "changed", G_CALLBACK(on_format), &d);
	g_signal_connect(d.name, "changed", G_CALLBACK(on_changed), &d);
	g_signal_connect(d.update, "changed", G_CALLBACK(on_changed), &d);
	g_signal_connect(d.password, "changed", G_CALLBACK(on_changed), &d);
	g_signal_connect(d.confirm, "changed", G_CALLBACK(on_changed), &d);
	g_signal_connect(d.browse, "clicked", G_CALLBACK(on_browse), &d);
	gtk_widget_show_all(gtk_dialog_get_content_area(GTK_DIALOG(d.dialog)));
	refresh(&d);

	d.count = g_cancellable_new();
	task = g_task_new(NULL, d.count, counted, &d);
	g_task_set_task_data(task, g_strdupv(inputs), (GDestroyNotify)g_strfreev);
	g_task_run_in_thread(task, count_thread);
	g_object_unref(task);

	gtk_widget_grab_focus(d.name);
	gtk_editable_select_region(GTK_EDITABLE(d.name), 0,
				   (int)g_utf8_strlen(name, -1) -
					   (int)g_utf8_strlen(chosen(&d)->ext, -1));

	while (gtk_dialog_run(GTK_DIALOG(d.dialog)) == GTK_RESPONSE_OK) {
		const ExArchiveFormat *f = chosen(&d);
		char *path = archive_path(&d);
		const char *pw = gtk_entry_get_text(GTK_ENTRY(d.password));
		gboolean exists, bad = FALSE;
		ArUpdate update = AR_UPDATE_OVERWRITE;

		if (!path)
			continue;
		for (guint i = 0; i < n; i++)
			if (inside(path, inputs[i]))
				bad = TRUE;
		if (bad) {
			ar_ui_error(GTK_WINDOW(d.dialog), "Choose another name",
				    "The archive cannot replace a file it is made of.");
			g_free(path);
			continue;
		}
		exists = g_file_test(path, G_FILE_TEST_EXISTS);
		if (exists && g_file_test(path, G_FILE_TEST_IS_DIR)) {
			ar_ui_error(GTK_WINDOW(d.dialog), "Choose another name",
				    "A folder of this name is there.");
			g_free(path);
			continue;
		}
		if (exists && updatable(f->id))
			update = (ArUpdate)gtk_combo_box_get_active(GTK_COMBO_BOX(d.update));
		if (exists && update == AR_UPDATE_OVERWRITE) {
			char *base = g_path_get_basename(path);
			char *q = g_strdup_printf("Replace “%s”?", base);
			int r = ar_ui_message(GTK_WINDOW(d.dialog), AR_BADGE_WARNING,
					      "Replace the archive", q,
					      "The file there is replaced by the new archive.",
					      NULL, "_Replace", GTK_RESPONSE_YES, "_Cancel",
					      GTK_RESPONSE_CANCEL, NULL);

			g_free(base);
			g_free(q);
			if (r != GTK_RESPONSE_YES) {
				g_free(path);
				continue;
			}
		}
		memset(o, 0, sizeof(*o));
		o->inputs = g_strdupv(inputs);
		o->output = path;
		o->format = g_strdup(f->id);
		{
			const char *lid = gtk_combo_box_get_active_id(GTK_COMBO_BOX(d.level));

			o->level = lid ? (ArLevel)atoi(lid) : ar_level_default(f->id);
		}
		if (ar_format_can_encrypt(f->id) && *pw) {
			o->password = g_strdup(pw);
			o->encryption = gtk_combo_box_get_active(GTK_COMBO_BOX(d.method)) == 1 ?
						AR_ENCRYPT_ZIPCRYPTO :
						AR_ENCRYPT_AES256;
			o->encrypt_names = f->encrypt_names &&
					   gtk_toggle_button_get_active(
						   GTK_TOGGLE_BUTTON(d.names));
		}
		o->update = update;
		o->delete_inputs = gtk_toggle_button_get_active(
			GTK_TOGGLE_BUTTON(d.delete_inputs));
		ok = TRUE;
		break;
	}
	/* The count's end no longer looks at the dialog. */
	g_cancellable_cancel(d.count);
	g_object_unref(d.count);
	gtk_widget_destroy(d.dialog);
	d.dialog = NULL;
	g_free(d.dir);
	g_free(d.format_id);
	g_free(name);
	return ok;
}

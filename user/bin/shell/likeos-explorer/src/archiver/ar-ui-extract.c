// LikeOS Archiver: the Unpack dialog.
//
// 7-Zip's Extract dialog in the LikeOS dialog look: where to (a field and
// Browse, and whether to make a folder named after the archive), then the
// options -- full or no paths, what to do with names already taken, the
// password (offered when the archive turns out to be encrypted, or when
// that cannot be told without reading it all), and whether to move the
// archive to the Trash afterwards.
//
// Copyright (C) 2026 The LikeOS Project

#include "archiver/ar-app.h"
#include "archiver/ar-ui.h"
#include "backend/ex-archive.h"
#include "ui/ex-style.h"

#include <glib/gstdio.h>
#include <string.h>

typedef struct {
	GtkWidget *dialog, *dest, *browse, *subfolder, *where;
	GtkWidget *paths, *overwrite, *password, *pw_note, *delete_archive;
	GtkWidget *ok;
	char **archives;
	char *base_dir; /* the folder a relative destination is taken from */
	gboolean single_type; /* every archive a single compressed file */
	ArJob *probe; /* reading the listing to learn about encryption */
	int *alive; /* shared with the probe's end; 0 once the dialog is gone */
} Dlg;

/* ---- encryption: learned from the listing ------------------------------------------ */

typedef struct {
	int *alive;
	Dlg *d;
	gboolean asked; /* the listing itself needed a password */
} Probe;

static char *probe_password(ArJob *job, const char *archive, const char *entry,
			    gboolean wrong, gpointer data)
{
	Probe *p = data;

	p->asked = TRUE;
	return NULL;
}

static gboolean probe_done_main(gpointer data)
{
	Probe *p = data;
	Dlg *d = p->d;

	if (*p->alive && d->probe) {
		const ArInfo *info = ar_job_info(d->probe);
		gboolean enc = p->asked || (info && (info->encrypted || info->encrypted_names));
		ArResult res = ar_job_result(d->probe);

		if (enc) {
			gtk_label_set_text(GTK_LABEL(d->pw_note),
					   "The archive is encrypted: a password is needed.");
			gtk_widget_set_sensitive(d->password, TRUE);
		} else if (res == AR_RESULT_OK) {
			gtk_label_set_text(GTK_LABEL(d->pw_note),
					   "Not needed: nothing in the archive is encrypted.");
			gtk_widget_set_sensitive(d->password, FALSE);
		} else {
			gtk_label_set_text(GTK_LABEL(d->pw_note), "");
		}
		ar_job_unref(d->probe);
		d->probe = NULL;
	}
	if (--p->alive[1] == 0 && !*p->alive)
		g_free(p->alive);
	g_free(p);
	return G_SOURCE_REMOVE;
}

static void probe_finished(ArJob *job, gpointer data)
{
	g_idle_add(probe_done_main, data);
}

static const ArHandler probe_handler = {
	.ask_password = probe_password,
	.finished = probe_finished,
};

static void start_probe(Dlg *d)
{
	ArExtractOptions o = { 0 };
	Probe *p;
	ExArchiveType t;

	if (g_strv_length(d->archives) != 1)
		return;
	t = ex_archive_probe(d->archives[0]);
	/* Only these keep a password; the rest are never encrypted. */
	if (t != EX_ARCHIVE_ZIP && t != EX_ARCHIVE_7Z && t != EX_ARCHIVE_RAR) {
		gtk_widget_set_sensitive(d->password, FALSE);
		gtk_label_set_text(GTK_LABEL(d->pw_note),
				   "Not needed: this kind of archive has no password.");
		return;
	}
	p = g_new0(Probe, 1);
	p->alive = d->alive;
	p->d = d;
	d->alive[1]++;
	o.archive = d->archives[0];
	d->probe = ar_job_new_list(&o, &probe_handler, p);
	gtk_label_set_text(GTK_LABEL(d->pw_note), "Checking whether it is encrypted…");
	ar_job_start(d->probe);
}

/* ---- the destination ------------------------------------------------------------- */

static char *dest_path(Dlg *d)
{
	char *t = g_strstrip(g_strdup(gtk_entry_get_text(GTK_ENTRY(d->dest))));
	char *abs;

	if (!*t) {
		g_free(t);
		return NULL;
	}
	if (t[0] == '~' && (t[1] == '/' || !t[1]))
		abs = g_build_filename(g_get_home_dir(), t + 1, NULL);
	else if (!g_path_is_absolute(t))
		abs = g_build_filename(d->base_dir, t, NULL);
	else
		abs = g_strdup(t);
	g_free(t);
	{
		GFile *f = g_file_new_for_path(abs);

		g_free(abs);
		abs = g_file_get_path(f);
		g_object_unref(f);
	}
	return abs;
}

static void update_where(Dlg *d)
{
	char *dest = dest_path(d);
	char *s;

	gtk_widget_set_sensitive(d->ok, dest != NULL);
	if (!dest) {
		gtk_label_set_text(GTK_LABEL(d->where), "Choose a folder.");
		return;
	}
	if (gtk_widget_get_visible(d->subfolder) &&
	    gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(d->subfolder))) {
		if (g_strv_length(d->archives) == 1) {
			char *name = g_path_get_basename(d->archives[0]);
			char *stem = ex_archive_stem(name);
			char *full = g_build_filename(dest, stem, NULL);
			char *shown = ar_ui_display_path(full);

			s = g_strdup_printf("The files go to %s", shown);
			g_free(name);
			g_free(stem);
			g_free(full);
			g_free(shown);
		} else {
			char *shown = ar_ui_display_path(dest);

			s = g_strdup_printf("Each archive gets a folder of its own in %s", shown);
			g_free(shown);
		}
	} else {
		char *shown = ar_ui_display_path(dest);

		s = g_strdup_printf("The files go to %s", shown);
		g_free(shown);
	}
	gtk_label_set_text(GTK_LABEL(d->where), s);
	g_free(s);
	g_free(dest);
}

static void on_changed(GtkWidget *w, Dlg *d)
{
	update_where(d);
}

static void on_browse(GtkButton *b, Dlg *d)
{
	GtkWidget *fc = gtk_file_chooser_dialog_new("Unpack to", GTK_WINDOW(d->dialog),
						    GTK_FILE_CHOOSER_ACTION_SELECT_FOLDER,
						    "_Cancel", GTK_RESPONSE_CANCEL,
						    "_Select", GTK_RESPONSE_ACCEPT, NULL);
	char *cur = dest_path(d);

	gtk_file_chooser_set_create_folders(GTK_FILE_CHOOSER(fc), TRUE);
	if (cur && g_file_test(cur, G_FILE_TEST_IS_DIR))
		gtk_file_chooser_set_current_folder(GTK_FILE_CHOOSER(fc), cur);
	else
		gtk_file_chooser_set_current_folder(GTK_FILE_CHOOSER(fc), d->base_dir);
	if (gtk_dialog_run(GTK_DIALOG(fc)) == GTK_RESPONSE_ACCEPT) {
		char *p = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(fc));

		if (p) {
			char *shown = ar_ui_display_path(p);

			gtk_entry_set_text(GTK_ENTRY(d->dest), shown);
			g_free(shown);
		}
		g_free(p);
	}
	gtk_widget_destroy(fc);
	g_free(cur);
}

static GtkWidget *combo(const char *const *labels)
{
	GtkWidget *c = gtk_combo_box_text_new();

	for (int i = 0; labels[i]; i++)
		gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(c), labels[i]);
	gtk_combo_box_set_active(GTK_COMBO_BOX(c), 0);
	return c;
}

static GtkWidget *note(const char *text)
{
	GtkWidget *l = gtk_label_new(text);

	gtk_label_set_xalign(GTK_LABEL(l), 0);
	gtk_label_set_line_wrap(GTK_LABEL(l), TRUE);
	gtk_label_set_max_width_chars(GTK_LABEL(l), 46);
	ex_style_add(l, EX_CLASS_DIM);
	ex_style_add(l, "ar-note");
	return l;
}

gboolean ar_extract_dialog(GtkWindow *parent, char **archives, guint selection,
			   ArExtractOptions *o)
{
	static const char *const path_modes[] = { "Full paths", "No paths", NULL };
	static const char *const overwrite_modes[] = {
		"Ask before overwriting",
		"Overwrite without asking",
		"Skip existing files",
		"Rename the unpacked file",
		"Rename the existing file",
		NULL,
	};
	Dlg d = { 0 };
	GtkWidget *page, *grid, *row_box;
	guint n = g_strv_length(archives);
	char *name = g_path_get_basename(archives[0]);
	char *title, *sub, *shown;
	GIcon *icon = g_themed_icon_new_with_default_fallbacks("likeos-extract");
	int row = 0;
	gboolean ok = FALSE;

	d.archives = archives;
	d.base_dir = g_path_get_dirname(archives[0]);
	d.alive = g_new0(int, 2);
	d.alive[0] = 1;
	d.single_type = TRUE;
	for (guint i = 0; i < n; i++)
		if (!ex_archive_type_is_single(ex_archive_type_from_name(archives[i])))
			d.single_type = FALSE;

	if (selection)
		title = selection == 1 ? g_strdup_printf("Unpack 1 item from %s", name) :
					 g_strdup_printf("Unpack %u items from %s",
							 selection, name);
	else if (n == 1)
		title = g_strdup_printf("Unpack %s", name);
	else
		title = g_strdup_printf("Unpack %u archives", n);
	if (n == 1) {
		GStatBuf st;
		ExArchiveType t = ex_archive_probe(archives[0]);
		char *size = g_stat(archives[0], &st) == 0 ? ar_ui_size(st.st_size) : NULL;

		sub = size ? g_strdup_printf("%s · %s",
					     t ? ex_archive_type_label(t) : "Archive", size) :
			     g_strdup(t ? ex_archive_type_label(t) : "Archive");
		g_free(size);
	} else {
		sub = g_strdup_printf("%s and %u more", name, n - 1);
	}
	d.dialog = ar_ui_form_new(parent, selection ? "Unpack selected" : "Unpack",
				  icon, title, sub, &page);
	g_object_unref(icon);
	g_free(title);
	g_free(sub);

	grid = ar_ui_card(page, "DESTINATION");
	row_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	d.dest = gtk_entry_new();
	shown = ar_ui_display_path(d.base_dir);
	gtk_entry_set_text(GTK_ENTRY(d.dest), shown);
	g_free(shown);
	gtk_entry_set_activates_default(GTK_ENTRY(d.dest), TRUE);
	gtk_entry_set_width_chars(GTK_ENTRY(d.dest), 38);
	d.browse = gtk_button_new_with_mnemonic("_Browse…");
	ex_style_add(d.browse, "ex-props-choose");
	gtk_box_pack_start(GTK_BOX(row_box), d.dest, TRUE, TRUE, 0);
	gtk_box_pack_start(GTK_BOX(row_box), d.browse, FALSE, FALSE, 0);
	ar_ui_row(grid, &row, "Unpack _to", row_box);
	gtk_label_set_mnemonic_widget(
		GTK_LABEL(gtk_grid_get_child_at(GTK_GRID(grid), 0, row - 1)), d.dest);
	if (n == 1) {
		char *stem = ex_archive_stem(name);
		char **parts = g_strsplit(stem, "_", -1);
		char *shown = g_strjoinv("__", parts); /* not access keys */
		char *label = g_strdup_printf("Into a new _folder “%s”", shown);

		d.subfolder = gtk_check_button_new_with_mnemonic(label);
		g_strfreev(parts);
		g_free(shown);
		g_free(stem);
		g_free(label);
	} else {
		d.subfolder = gtk_check_button_new_with_mnemonic(
			"Each archive into a new _folder named after it");
	}
	gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(d.subfolder), !selection);
	gtk_widget_set_no_show_all(d.subfolder, d.single_type);
	ar_ui_row_wide(grid, &row, d.subfolder);
	d.where = note("");
	ar_ui_row_wide(grid, &row, d.where);

	grid = ar_ui_card(page, "OPTIONS");
	row = 0;
	d.paths = combo(path_modes);
	ar_ui_row(grid, &row, "_Paths", d.paths);
	d.overwrite = combo(overwrite_modes);
	ar_ui_row(grid, &row, "_Existing files", d.overwrite);
	d.password = ar_ui_password_entry();
	gtk_entry_set_activates_default(GTK_ENTRY(d.password), TRUE);
	ar_ui_row(grid, &row, "Pass_word", d.password);
	d.pw_note = note(n == 1 ? "" : "Only used for archives that are encrypted.");
	gtk_grid_attach(GTK_GRID(grid), d.pw_note, 1, row++, 1, 1);
	if (!selection) {
		d.delete_archive = gtk_check_button_new_with_mnemonic(
			n == 1 ? "_Move the archive to the Trash once unpacked" :
				 "_Move the archives to the Trash once unpacked");
		ar_ui_row_wide(grid, &row, d.delete_archive);
	}

	gtk_dialog_add_button(GTK_DIALOG(d.dialog), "_Cancel", GTK_RESPONSE_CANCEL);
	d.ok = gtk_dialog_add_button(GTK_DIALOG(d.dialog), "_Unpack", GTK_RESPONSE_OK);
	ex_style_add(d.ok, "suggested-action");
	gtk_dialog_set_default_response(GTK_DIALOG(d.dialog), GTK_RESPONSE_OK);
	g_signal_connect(d.dest, "changed", G_CALLBACK(on_changed), &d);
	g_signal_connect(d.subfolder, "toggled", G_CALLBACK(on_changed), &d);
	g_signal_connect(d.browse, "clicked", G_CALLBACK(on_browse), &d);
	gtk_widget_show_all(gtk_dialog_get_content_area(GTK_DIALOG(d.dialog)));
	update_where(&d);
	start_probe(&d);
	gtk_widget_grab_focus(d.ok);

	while (gtk_dialog_run(GTK_DIALOG(d.dialog)) == GTK_RESPONSE_OK) {
		char *dest = dest_path(&d);

		if (!dest)
			continue;
		if (g_file_test(dest, G_FILE_TEST_EXISTS) &&
		    !g_file_test(dest, G_FILE_TEST_IS_DIR)) {
			ar_ui_error(GTK_WINDOW(d.dialog), "That is not a folder",
				    "A file of that name is in the way; choose another folder.");
			g_free(dest);
			continue;
		}
		memset(o, 0, sizeof(*o));
		o->dest = dest;
		o->subfolder = !d.single_type &&
			       gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(d.subfolder));
		o->paths = gtk_combo_box_get_active(GTK_COMBO_BOX(d.paths)) == 1 ?
				   AR_PATHS_NONE :
				   AR_PATHS_FULL;
		o->overwrite = (ArOverwrite)MAX(0, gtk_combo_box_get_active(
							   GTK_COMBO_BOX(d.overwrite)));
		if (gtk_widget_get_sensitive(d.password) &&
		    *gtk_entry_get_text(GTK_ENTRY(d.password)))
			o->password = g_strdup(gtk_entry_get_text(GTK_ENTRY(d.password)));
		o->delete_archive = d.delete_archive &&
				    gtk_toggle_button_get_active(
					    GTK_TOGGLE_BUTTON(d.delete_archive));
		ok = TRUE;
		break;
	}
	d.alive[0] = 0;
	if (d.probe) {
		ar_job_cancel(d.probe, FALSE);
		ar_job_unref(d.probe);
		d.probe = NULL;
	}
	if (!d.alive[1])
		g_free(d.alive);
	gtk_widget_destroy(d.dialog);
	g_free(d.base_dir);
	g_free(name);
	return ok;
}

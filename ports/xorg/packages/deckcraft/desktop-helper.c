/* The desktop's own dialogs for DeckCraft.
 *
 * DeckCraft draws its window itself and has no toolkit to ask for a file
 * dialog; it runs a program for that.  This is that program: GTK's file
 * chooser and message dialogs, so they look like those of every other
 * LikeOS application and follow the desktop's theme.
 *
 * It takes the options DeckCraft's dialog library passes:
 *
 *   --file-selection [--save] [--directory] [--multiple]
 *       [--file-filter "Name | *.a *.b"]... [--filename NAME]
 *       [--folder DIRECTORY]
 *   --info | --warning | --error | --question  --text TEXT
 *       [--ok-label L] [--cancel-label L] [--extra-button L]
 *   both: [--title TITLE] [--attach WINDOW-ID]
 *
 * Picked files are written to the standard output, one on a line; the exit
 * status is 0 for a choice, 1 for none.  The extra button writes its label
 * and ends with 1.
 *
 * DeckCraft waits for the answer and draws nothing meanwhile.  So this looks
 * after its window: the dialog stays above it, and the X server keeps what
 * is in it while the dialog is moved across.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <stdio.h>
#include <string.h>

#include <gtk/gtk.h>
#include <gtk/gtkx.h>
#include <X11/Xatom.h>
#include <X11/Xutil.h>

/* The class of DeckCraft's windows. */
#define APP_ID		"ai.storyteller.deckcraft"

#define CHOICE_MADE	0
#define NO_CHOICE	1
#define FAILED		2

static gboolean opt_file, opt_save, opt_directory, opt_multiple;
static gboolean opt_info, opt_warning, opt_error, opt_question;
static gboolean opt_ignored;
static gchar **opt_filters;
static gchar *opt_filename, *opt_folder, *opt_title, *opt_text;
static gchar *opt_ok, *opt_cancel, *opt_extra;
static gint64 opt_attach;

static const GOptionEntry options[] = {
	{ "file-selection", 0, 0, G_OPTION_ARG_NONE, &opt_file, NULL, NULL },
	{ "save", 0, 0, G_OPTION_ARG_NONE, &opt_save, NULL, NULL },
	{ "directory", 0, 0, G_OPTION_ARG_NONE, &opt_directory, NULL, NULL },
	{ "multiple", 0, 0, G_OPTION_ARG_NONE, &opt_multiple, NULL, NULL },
	/* Always asked here. */
	{ "confirm-overwrite", 0, 0, G_OPTION_ARG_NONE, &opt_ignored,
	  NULL, NULL },
	{ "file-filter", 0, 0, G_OPTION_ARG_STRING_ARRAY, &opt_filters,
	  NULL, NULL },
	{ "filename", 0, 0, G_OPTION_ARG_FILENAME, &opt_filename, NULL, NULL },
	{ "folder", 0, 0, G_OPTION_ARG_FILENAME, &opt_folder, NULL, NULL },
	{ "info", 0, 0, G_OPTION_ARG_NONE, &opt_info, NULL, NULL },
	{ "warning", 0, 0, G_OPTION_ARG_NONE, &opt_warning, NULL, NULL },
	{ "error", 0, 0, G_OPTION_ARG_NONE, &opt_error, NULL, NULL },
	{ "question", 0, 0, G_OPTION_ARG_NONE, &opt_question, NULL, NULL },
	{ "text", 0, 0, G_OPTION_ARG_STRING, &opt_text, NULL, NULL },
	{ "ok-label", 0, 0, G_OPTION_ARG_STRING, &opt_ok, NULL, NULL },
	{ "cancel-label", 0, 0, G_OPTION_ARG_STRING, &opt_cancel, NULL, NULL },
	{ "extra-button", 0, 0, G_OPTION_ARG_STRING, &opt_extra, NULL, NULL },
	{ "title", 0, 0, G_OPTION_ARG_STRING, &opt_title, NULL, NULL },
	{ "attach", 0, 0, G_OPTION_ARG_INT64, &opt_attach, NULL, NULL },
	G_OPTION_ENTRY_NULL
};

/* A text GTK has a translation of. */
#define T(text) g_dgettext("gtk30", text)

/* A button's text without the mark of its access key, for a title. */
static gchar *without_mark(const gchar *label)
{
	gchar **parts = g_strsplit(label, "_", 2);
	gchar *text = g_strjoinv("", parts);

	g_strfreev(parts);
	return text;
}

/* The window the user is working in, if it is one of DeckCraft's: DeckCraft
 * does not say which of its windows asks. */
static Window active_window(Display *x)
{
	Atom type;
	int format;
	unsigned long count, rest;
	unsigned char *data = NULL;
	XClassHint class = { NULL, NULL };
	Window window = None;

	if (XGetWindowProperty(x, DefaultRootWindow(x),
			       XInternAtom(x, "_NET_ACTIVE_WINDOW", False),
			       0, 1, False, XA_WINDOW, &type, &format, &count,
			       &rest, &data) == Success && data) {
		if (type == XA_WINDOW && format == 32 && count == 1)
			window = *(Window *)data;
		XFree(data);
	}
	if (window != None &&
	    (!XGetClassHint(x, window, &class) || !class.res_class ||
	     strcmp(class.res_class, APP_ID)))
		window = None;
	if (class.res_name)
		XFree(class.res_name);
	if (class.res_class)
		XFree(class.res_class);
	return window;
}

static void keep_contents(GdkDisplay *display, gboolean keep)
{
	XSetWindowAttributes attributes;

	attributes.backing_store = keep ? WhenMapped : NotUseful;
	XChangeWindowAttributes(GDK_DISPLAY_XDISPLAY(display),
				(Window)opt_attach, CWBackingStore,
				&attributes);
}

/* The dialog belongs to a window of DeckCraft, which is another program:
 * keep it above that window. */
static void on_realize(GtkWidget *dialog, gpointer data)
{
	GdkDisplay *display = gtk_widget_get_display(dialog);
	GdkWindow *parent;

	(void)data;
	if (!GDK_IS_X11_DISPLAY(display))
		return;
	gdk_x11_display_error_trap_push(display);
	if (opt_attach <= 0)
		opt_attach = (gint64)active_window(
			GDK_DISPLAY_XDISPLAY(display));
	parent = opt_attach > 0 ? gdk_x11_window_foreign_new_for_display(
					display, (Window)opt_attach) : NULL;
	if (parent) {
		gdk_window_set_transient_for(gtk_widget_get_window(dialog),
					     parent);
		g_object_unref(parent);
		keep_contents(display, TRUE);
	} else {
		opt_attach = 0;
	}
	gdk_x11_display_error_trap_pop_ignored(display);
}

/* The dialog is gone: the window looks after itself again. */
static void release_window(void)
{
	GdkDisplay *display = gdk_display_get_default();

	if (opt_attach <= 0 || !GDK_IS_X11_DISPLAY(display))
		return;
	gdk_x11_display_error_trap_push(display);
	keep_contents(display, FALSE);
	gdk_x11_display_error_trap_pop_ignored(display);
}

/* The extension (with its dot) the first pattern of a filter stands for, or
 * NULL: "*.docx" gives ".docx", "*.*" and "*" none. */
static const gchar *filter_extension(GtkFileFilter *filter)
{
	return filter ? g_object_get_data(G_OBJECT(filter), "extension") : NULL;
}

/* The extension of name if one of the dialog's filters has it. */
static const gchar *known_extension(GtkFileChooser *chooser,
				    const gchar *name)
{
	GSList *filters = gtk_file_chooser_list_filters(chooser), *l;
	const gchar *found = NULL;
	size_t length = strlen(name);

	for (l = filters; l && !found; l = l->next) {
		gchar **e = g_object_get_data(G_OBJECT(l->data), "extensions");

		for (; e && *e && !found; e++) {
			size_t n = strlen(*e);

			if (length > n &&
			    !g_ascii_strcasecmp(name + length - n, *e))
				found = name + length - n;
		}
	}
	g_slist_free(filters);
	return found;
}

/* Another file type was picked in a Save dialog: the name gets its
 * extension. */
static void on_filter(GtkFileChooser *chooser, GParamSpec *spec, gpointer data)
{
	const gchar *extension =
		filter_extension(gtk_file_chooser_get_filter(chooser));
	gchar *name = gtk_file_chooser_get_current_name(chooser);
	const gchar *old;
	gchar *changed;

	(void)spec;
	(void)data;
	if (extension && name && *name) {
		old = known_extension(chooser, name);
		changed = g_strdup_printf("%.*s%s",
					  (int)(old ? (size_t)(old - name)
						    : strlen(name)),
					  name, extension);
		gtk_file_chooser_set_current_name(chooser, changed);
		g_free(changed);
	}
	g_free(name);
}

/* "Name | *.a *.b" as a filter; a pattern matches in both cases. */
static void add_filter(GtkFileChooser *chooser, const gchar *text)
{
	const gchar *bar = strrchr(text, '|');
	GtkFileFilter *filter = gtk_file_filter_new();
	GPtrArray *extensions = g_ptr_array_new();
	gchar *name = bar ? g_strndup(text, (gsize)(bar - text))
			  : g_strdup(text);
	gchar **patterns = g_strsplit_set(bar ? bar + 1 : text, " ;", -1);
	gchar **p;

	gtk_file_filter_set_name(filter, g_strstrip(name));
	for (p = patterns; *p; p++) {
		GString *any;
		const gchar *c;

		if (!**p)
			continue;
		if (!strcmp(*p, "*.*") || !strcmp(*p, "*") ||
		    !strcmp(*p, "*.")) {
			gtk_file_filter_add_pattern(filter, "*");
			continue;
		}
		if (strpbrk(*p, "[?")) {
			gtk_file_filter_add_pattern(filter, *p);
			continue;
		}
		any = g_string_new(NULL);
		for (c = *p; *c; c++) {
			if (g_ascii_isalpha(*c))
				g_string_append_printf(any, "[%c%c]",
						       g_ascii_tolower(*c),
						       g_ascii_toupper(*c));
			else
				g_string_append_c(any, *c);
		}
		gtk_file_filter_add_pattern(filter, any->str);
		g_string_free(any, TRUE);
		if (g_str_has_prefix(*p, "*.") && !strpbrk(*p + 2, "*?["))
			g_ptr_array_add(extensions, g_strdup(*p + 1));
	}
	if (extensions->len)
		g_object_set_data_full(G_OBJECT(filter), "extension",
				       g_strdup(extensions->pdata[0]), g_free);
	g_ptr_array_add(extensions, NULL);
	g_object_set_data_full(G_OBJECT(filter), "extensions",
			       g_ptr_array_free(extensions, FALSE),
			       (GDestroyNotify)g_strfreev);
	gtk_file_chooser_add_filter(chooser, filter);
	g_strfreev(patterns);
	g_free(name);
}

static gboolean print_file(const gchar *path)
{
	if (strchr(path, '\n')) {
		g_printerr("a file name with a line break: %s\n", path);
		return FALSE;
	}
	return puts(path) >= 0;
}

/* The question before a file is replaced, for a name the chooser itself did
 * not ask about because its extension was added here. */
static gboolean may_replace(GtkWindow *parent, const gchar *path)
{
	gchar *shown = g_filename_display_basename(path);
	GtkWidget *question;
	gboolean yes;

	question = gtk_message_dialog_new(parent, GTK_DIALOG_MODAL,
					  GTK_MESSAGE_QUESTION,
					  GTK_BUTTONS_NONE,
					  T("A file named “%s” already "
					    "exists.  Do you want to replace "
					    "it?"), shown);
	gtk_dialog_add_buttons(GTK_DIALOG(question),
			       T("_Cancel"), GTK_RESPONSE_CANCEL,
			       T("_Replace"), GTK_RESPONSE_ACCEPT, NULL);
	yes = gtk_dialog_run(GTK_DIALOG(question)) == GTK_RESPONSE_ACCEPT;
	gtk_widget_destroy(question);
	g_free(shown);
	return yes;
}

static int choose_file(void)
{
	GtkFileChooserAction action =
		opt_directory ? GTK_FILE_CHOOSER_ACTION_SELECT_FOLDER :
		opt_save ? GTK_FILE_CHOOSER_ACTION_SAVE :
			   GTK_FILE_CHOOSER_ACTION_OPEN;
	const gchar *button = opt_directory ? T("_Select") :
		opt_save ? T("_Save") : T("_Open");
	gchar *title = opt_title ? g_strdup(opt_title) : without_mark(button);
	GtkWidget *dialog = gtk_file_chooser_dialog_new(
		title, NULL, action, T("_Cancel"), GTK_RESPONSE_CANCEL,
		button, GTK_RESPONSE_ACCEPT, NULL);
	GtkFileChooser *chooser = GTK_FILE_CHOOSER(dialog);
	int result = NO_CHOICE;
	gchar **f;

	g_free(title);
	gtk_dialog_set_default_response(GTK_DIALOG(dialog),
					GTK_RESPONSE_ACCEPT);
	gtk_file_chooser_set_select_multiple(chooser, opt_multiple);
	gtk_file_chooser_set_do_overwrite_confirmation(chooser, TRUE);
	gtk_file_chooser_set_local_only(chooser, TRUE);
	for (f = opt_filters; f && *f && !opt_directory; f++)
		add_filter(chooser, *f);

	if (opt_folder && g_file_test(opt_folder, G_FILE_TEST_IS_DIR))
		gtk_file_chooser_set_current_folder(chooser, opt_folder);
	else
		gtk_file_chooser_set_current_folder(
			chooser,
			g_get_user_special_dir(G_USER_DIRECTORY_DOCUMENTS) ?
			g_get_user_special_dir(G_USER_DIRECTORY_DOCUMENTS) :
			g_get_home_dir());
	if (opt_filename && *opt_filename) {
		if (opt_save) {
			gchar *base = g_path_get_basename(opt_filename);
			gchar *shown = g_filename_to_utf8(base, -1, NULL, NULL,
							  NULL);

			if (g_path_is_absolute(opt_filename) && !opt_folder) {
				gchar *d = g_path_get_dirname(opt_filename);

				gtk_file_chooser_set_current_folder(chooser, d);
				g_free(d);
			}
			if (shown)
				gtk_file_chooser_set_current_name(chooser,
								  shown);
			g_free(shown);
			g_free(base);
		} else if (g_path_is_absolute(opt_filename)) {
			gtk_file_chooser_set_filename(chooser, opt_filename);
		}
	}
	/* The type that fits the suggested name first, then follow changes. */
	if (opt_save && opt_filters) {
		GSList *filters = gtk_file_chooser_list_filters(chooser), *l;
		gchar *name = gtk_file_chooser_get_current_name(chooser);
		const gchar *has = name ? known_extension(chooser, name) : NULL;

		for (l = filters; l && has; l = l->next) {
			const gchar *e = filter_extension(l->data);

			if (e && !g_ascii_strcasecmp(e, has)) {
				gtk_file_chooser_set_filter(chooser, l->data);
				break;
			}
		}
		g_slist_free(filters);
		g_free(name);
		g_signal_connect(dialog, "notify::filter",
				 G_CALLBACK(on_filter), NULL);
	}
	g_signal_connect(dialog, "realize", G_CALLBACK(on_realize), NULL);

	while (gtk_dialog_run(GTK_DIALOG(dialog)) == GTK_RESPONSE_ACCEPT) {
		GSList *names = gtk_file_chooser_get_filenames(chooser), *l;
		gboolean again = FALSE;

		if (opt_save && names) {
			const gchar *extension = filter_extension(
				gtk_file_chooser_get_filter(chooser));
			gchar *base = g_path_get_basename(names->data);

			if (extension && !strchr(base, '.')) {
				gchar *full = g_strconcat(names->data,
							  extension, NULL);

				if (g_file_test(full, G_FILE_TEST_EXISTS) &&
				    !may_replace(GTK_WINDOW(dialog), full))
					again = TRUE;
				g_free(names->data);
				names->data = full;
			}
			g_free(base);
		}
		result = names && !again ? CHOICE_MADE : NO_CHOICE;
		for (l = names; l && !again; l = l->next)
			if (!print_file(l->data))
				result = FAILED;
		g_slist_free_full(names, g_free);
		if (!again)
			break;
	}
	gtk_widget_destroy(dialog);
	return result;
}

static int show_message(void)
{
	GtkMessageType type = opt_error ? GTK_MESSAGE_ERROR :
		opt_warning ? GTK_MESSAGE_WARNING :
		opt_question ? GTK_MESSAGE_QUESTION : GTK_MESSAGE_INFO;
	GtkWidget *dialog = gtk_message_dialog_new(
		NULL, 0, type, GTK_BUTTONS_NONE, "%s",
		opt_text ? opt_text : "");
	int answer;

	if (opt_title)
		gtk_window_set_title(GTK_WINDOW(dialog), opt_title);
	if (opt_extra)
		gtk_dialog_add_button(GTK_DIALOG(dialog), opt_extra, 1);
	if (opt_question)
		gtk_dialog_add_button(GTK_DIALOG(dialog),
				      opt_cancel ? opt_cancel : T("_No"),
				      GTK_RESPONSE_CANCEL);
	gtk_dialog_add_button(GTK_DIALOG(dialog),
			      opt_ok ? opt_ok : opt_question ? T("_Yes") : T("_OK"),
			      GTK_RESPONSE_ACCEPT);
	gtk_dialog_set_default_response(GTK_DIALOG(dialog),
					GTK_RESPONSE_ACCEPT);
	g_signal_connect(dialog, "realize", G_CALLBACK(on_realize), NULL);
	answer = gtk_dialog_run(GTK_DIALOG(dialog));
	gtk_widget_destroy(dialog);
	if (answer == 1) {
		puts(opt_extra);
		return NO_CHOICE;
	}
	return answer == GTK_RESPONSE_ACCEPT ? CHOICE_MADE : NO_CHOICE;
}

int main(int argc, char **argv)
{
	GOptionContext *context = g_option_context_new(NULL);
	GError *error = NULL;
	int result;

	g_option_context_add_main_entries(context, options, NULL);
	/* A later DeckCraft may say more than this helper knows; a dialog
	 * without that is better than none. */
	g_option_context_set_ignore_unknown_options(context, TRUE);
	if (!g_option_context_parse(context, &argc, &argv, &error)) {
		g_printerr("%s\n", error->message);
		return FAILED;
	}
	/* The class DeckCraft's own window has, so the taskbar shows them as
	 * one program. */
	g_set_prgname(APP_ID);
	gdk_set_program_class(APP_ID);
	if (!gtk_init_check(&argc, &argv)) {
		g_printerr("no display\n");
		return FAILED;
	}
	gtk_window_set_default_icon_name("deckcraft");
	result = opt_file ? choose_file() : show_message();
	release_window();
	if (fflush(stdout))
		result = FAILED;
	return result;
}

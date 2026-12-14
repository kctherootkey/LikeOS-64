// LikeOS Archiver: the program.
//
//   likeos-archiver [--open] ARCHIVE         the viewer
//   likeos-archiver --extract-dialog ARCHIVE...
//   likeos-archiver --extract-here ARCHIVE...
//   likeos-archiver --extract-to-folder ARCHIVE...
//   likeos-archiver --add-dialog FILE...
//   likeos-archiver --add FORMAT FILE...     zip, tar.gz, xz, 7z, ...
//   likeos-archiver --probe FILE             exit 0 when FILE is an archive
//   likeos-archiver --menu FILE...           the Archive menu for FILEs
//
// "--" may come before the names (after FORMAT for --add).
//
// Explorer's and the desktop's Archive menu run it, one process per
// command; each command is a window of its own, and the program ends with
// its last window.  Exit status: 0 done, 1 done with errors, 2 failed,
// 3 cancelled, 64 a wrong command line.
//
// Copyright (C) 2026 The LikeOS Project

#include "archiver/ar-app.h"
#include "archiver/ar-ui.h"
#include "backend/ex-archive.h"

#include <stdio.h>
#include <string.h>

#define EXIT_USAGE 64

static void usage(FILE *to)
{
	fputs("Usage: likeos-archiver [--open] ARCHIVE\n"
	      "       likeos-archiver --extract-dialog ARCHIVE...\n"
	      "       likeos-archiver --extract-here ARCHIVE...\n"
	      "       likeos-archiver --extract-to-folder ARCHIVE...\n"
	      "       likeos-archiver --add-dialog FILE...\n"
	      "       likeos-archiver --add FORMAT FILE...\n"
	      "       likeos-archiver --probe FILE\n",
	      to);
}

/* The arguments as absolute paths (a relative path or a file:// URI). */
static char **paths_of(int argc, char **argv, int from)
{
	GPtrArray *a = g_ptr_array_new();

	/* "--" ends the options: the names after it may start with '-'. */
	if (from < argc && !strcmp(argv[from], "--"))
		from++;
	for (int i = from; i < argc; i++) {
		GFile *f = g_file_new_for_commandline_arg(argv[i]);
		char *p = g_file_get_path(f);

		if (p)
			g_ptr_array_add(a, p);
		g_object_unref(f);
	}
	g_ptr_array_add(a, NULL);
	return (char **)g_ptr_array_free(a, FALSE);
}

static void run_done(ArRun *r, ArResult res, gpointer data)
{
	switch (res) {
	case AR_RESULT_PARTIAL:
		ar_ui_set_status(1);
		break;
	case AR_RESULT_FAILED:
		ar_ui_set_status(2);
		break;
	case AR_RESULT_CANCELLED:
		ar_ui_set_status(3);
		break;
	default:
		break;
	}
}

/* Every path is there; else says which is not. */
static gboolean all_there(char **paths)
{
	for (char **p = paths; *p; p++) {
		if (!g_file_test(*p, G_FILE_TEST_EXISTS)) {
			char *base = g_path_get_basename(*p);
			char *t = g_strdup_printf("“%s” is not there any more.", base);

			ar_ui_error(NULL, "The item cannot be found", t);
			g_free(t);
			g_free(base);
			ar_ui_set_status(2);
			return FALSE;
		}
	}
	return TRUE;
}

static gboolean extract(char **archives, gboolean dialog, gboolean subfolder)
{
	ArExtractOptions tmpl = { 0 };
	ArRun *r;

	if (dialog) {
		if (!ar_extract_dialog(NULL, archives, 0, &tmpl)) {
			ar_ui_set_status(3);
			return FALSE;
		}
	}
	r = ar_run_new(NULL);
	for (char **a = archives; *a; a++) {
		ArExtractOptions o = tmpl;
		char *dir = g_path_get_dirname(*a);

		o.archive = *a;
		if (!dialog) {
			o.dest = dir;
			o.subfolder = subfolder;
			o.overwrite = AR_OVERWRITE_ASK;
		}
		ar_run_add_extract(r, &o);
		g_free(dir);
	}
	ar_extract_options_clear(&tmpl);
	ar_run_start(r, run_done, NULL);
	return TRUE;
}

static gboolean add_dialog(char **inputs)
{
	ArCreateOptions o = { 0 };
	ArRun *r;

	if (!ar_add_dialog(NULL, inputs, &o)) {
		ar_ui_set_status(3);
		return FALSE;
	}
	r = ar_run_new(NULL);
	ar_run_add_create(r, &o);
	ar_create_options_clear(&o);
	ar_run_start(r, run_done, NULL);
	return TRUE;
}

static gboolean add_quick(const char *format, char **inputs)
{
	ArCreateOptions o = { 0 };
	char *dir = NULL, *name = NULL;
	const char *used;
	ArRun *r;

	if (!ex_archive_format(format)) {
		fprintf(stderr, "likeos-archiver: unknown format %s\n", format);
		ar_ui_set_status(EXIT_USAGE);
		return FALSE;
	}
	used = ex_archive_add_plan((const char *const *)inputs, g_strv_length(inputs),
				   format, &dir, &name);
	o.inputs = g_strdupv(inputs);
	o.output = g_build_filename(dir, name, NULL);
	o.format = g_strdup(used);
	o.level = ar_level_default(used);
	o.update = AR_UPDATE_OVERWRITE;
	r = ar_run_new(NULL);
	ar_run_add_create(r, &o);
	ar_create_options_clear(&o);
	ar_run_start(r, run_done, NULL);
	g_free(dir);
	g_free(name);
	return TRUE;
}

int main(int argc, char **argv)
{
	const char *cmd = argc > 1 ? argv[1] : NULL;
	char **paths = NULL;
	gboolean started = FALSE;
	int first = 2;

	if (!cmd) {
		usage(stderr);
		return EXIT_USAGE;
	}
	if (!strcmp(cmd, "--help") || !strcmp(cmd, "-h")) {
		usage(stdout);
		return 0;
	}
	if (!strcmp(cmd, "--version")) {
		printf("likeos-archiver %s\n", EX_VERSION);
		return 0;
	}
	if (!strcmp(cmd, "--menu")) {
		/* For the desktop's menu (libfm): a line per item, ARGS, ICON
		 * and LABEL apart by tabs, "-" between sections. */
		char **p = paths_of(argc, argv, 2);
		GPtrArray *m = p[0] ? ex_archive_menu((const char *const *)p,
						      g_strv_length(p)) :
				      NULL;

		for (guint i = 0; m && i < m->len; i++) {
			ExArchiveMenuItem *it = g_ptr_array_index(m, i);

			if (it->section && i)
				puts("-");
			printf("%s\t%s\t%s\n", it->args, it->icon ? it->icon : "", it->label);
		}
		if (m)
			g_ptr_array_unref(m);
		g_strfreev(p);
		return 0;
	}
	if (!strcmp(cmd, "--probe")) {
		char **p;
		ExArchiveType t;

		if (argc != 3 && !(argc == 4 && !strcmp(argv[2], "--"))) {
			usage(stderr);
			return EXIT_USAGE;
		}
		p = paths_of(argc, argv, 2);
		t = p[0] ? ex_archive_probe(p[0]) : EX_ARCHIVE_NONE;
		if (t != EX_ARCHIVE_NONE)
			printf("%s\n", ex_archive_type_label(t));
		g_strfreev(p);
		return t != EX_ARCHIVE_NONE ? 0 : 1;
	}
	if (cmd[0] != '-')
		first = 1;
	else if (!strcmp(cmd, "--add"))
		first = 3;
	if (argc <= first || (cmd[0] != '-' && argc != 2)) {
		usage(stderr);
		return EXIT_USAGE;
	}

	ar_engine_init();
	g_set_prgname("likeos-archiver");
	g_set_application_name("LikeOS Archiver");
	if (!gtk_init_check(&argc, &argv)) {
		fputs("likeos-archiver: no display\n", stderr);
		return 2;
	}
	ar_ui_init();
	paths = paths_of(argc, argv, first);
	if (!paths[0]) {
		usage(stderr);
		g_strfreev(paths);
		return EXIT_USAGE;
	}
	if (!all_there(paths)) {
		g_strfreev(paths);
		return ar_ui_status();
	}
	if (cmd[0] != '-' || !strcmp(cmd, "--open")) {
		if (paths[1]) {
			usage(stderr);
			g_strfreev(paths);
			return EXIT_USAGE;
		}
		ar_viewer_open(paths[0], NULL);
		started = TRUE;
	} else if (!strcmp(cmd, "--extract-dialog")) {
		started = extract(paths, TRUE, FALSE);
	} else if (!strcmp(cmd, "--extract-here")) {
		started = extract(paths, FALSE, FALSE);
	} else if (!strcmp(cmd, "--extract-to-folder")) {
		started = extract(paths, FALSE, TRUE);
	} else if (!strcmp(cmd, "--add-dialog")) {
		started = add_dialog(paths);
	} else if (!strcmp(cmd, "--add")) {
		started = add_quick(argv[2], paths);
	} else {
		usage(stderr);
		g_strfreev(paths);
		return EXIT_USAGE;
	}
	if (started)
		gtk_main();
	g_strfreev(paths);
	return ar_ui_status();
}

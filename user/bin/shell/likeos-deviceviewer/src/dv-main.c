// LikeOS -- Device Viewer: the program.
//
//   likeos-deviceviewer            the window
//   likeos-deviceviewer --list     the device list as text, no window (for
//                                  a terminal or the serial console);
//                                  --list --details with every property
//
// One window per session: the program is a GtkApplication, so starting it
// again (from Settings, the menu) brings the running window forward.
// Without a session bus every start is a window of its own, rather than no
// window.  DV_SYSROOT=<dir> reads a copy of /sys and /proc below <dir>
// instead of the running system's.
//
// Copyright (C) 2026 The LikeOS Project

#include <stdio.h>

#include "dv-app.h"

static GtkWindow *win;

static void on_activate(GtkApplication *app, gpointer data)
{
	if (win) {
		gtk_window_deiconify(win);
		gtk_window_present_with_time(win, GDK_CURRENT_TIME);
		return;
	}
	win = dv_window_new(app);
	g_object_add_weak_pointer(G_OBJECT(win), (gpointer *)&win);
	gtk_window_present(win);
}

static int list_devices(gboolean details)
{
	DvScanInput in = { 0 };
	DvScan *s;
	char *text;

	in.sysroot = dv_default_sysroot();
	in.cpu_brand = !*in.sysroot;
	in.audio = *in.sysroot ? NULL : dv_audio_probe_default();
	s = dv_scan_run(&in);
	text = dv_scan_dump(s, details);
	fputs(text, stdout);
	g_free(text);
	dv_scan_unref(s);
	return 0;
}

static int on_local_options(GApplication *app, GVariantDict *opts,
			    gpointer data)
{
	if (g_variant_dict_contains(opts, "version")) {
		g_print("likeos-deviceviewer %s\n", DV_VERSION);
		return 0;
	}
	if (g_variant_dict_contains(opts, "list"))
		return list_devices(g_variant_dict_contains(opts, "details"));
	return -1;
}

int main(int argc, char **argv)
{
	GApplicationFlags flags = G_APPLICATION_DEFAULT_FLAGS;
	const GOptionEntry options[] = {
		{ "list", 'l', 0, G_OPTION_ARG_NONE, NULL,
		  "Print the devices and their drivers, without a window",
		  NULL },
		{ "details", 'd', 0, G_OPTION_ARG_NONE, NULL,
		  "With --list: every property of every device", NULL },
		{ "version", 0, 0, G_OPTION_ARG_NONE, NULL,
		  "Print the version and exit", NULL },
		{ NULL, 0, 0, 0, NULL, NULL, NULL },
	};
	GtkApplication *app;
	int status;

	if (!g_getenv("DBUS_SESSION_BUS_ADDRESS"))
		flags |= G_APPLICATION_NON_UNIQUE;
	g_set_prgname("likeos-deviceviewer");
	g_set_application_name(DV_TITLE);
	app = gtk_application_new(DV_APP_ID, flags);
	g_application_add_main_option_entries(G_APPLICATION(app), options);
	g_signal_connect(app, "activate", G_CALLBACK(on_activate), NULL);
	g_signal_connect(app, "handle-local-options",
			 G_CALLBACK(on_local_options), NULL);
	status = g_application_run(G_APPLICATION(app), argc, argv);
	g_object_unref(app);
	return status;
}

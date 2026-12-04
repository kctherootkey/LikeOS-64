// LikeOS -- Device Viewer: what the window, the properties and the program
// share.
//
// Copyright (C) 2026 The LikeOS Project

#ifndef DV_APP_H
#define DV_APP_H

#include <gtk/gtk.h>

#include "dv-model.h"

G_BEGIN_DECLS

#define DV_APP_ID "org.likeos.DeviceViewer"
#define DV_TITLE "Device Viewer"

/* The main window (dv-window.c). */
GtkWindow *dv_window_new(GtkApplication *app);
GtkWindow *dv_main_window(void);
/* The list the window shows now (borrowed), NULL before the first scan. */
DvScan *dv_window_scan(void);

/* The properties of device `id' of scan `s' (dv-props.c): a window per
 * device, brought forward when it is open already. */
void dv_props_show(GtkWindow *parent, DvScan *s, const char *id);
/* After a new scan: every open Properties window shows its device as it is
 * now, or says that it is gone. */
void dv_props_rescan(DvScan *s);
void dv_props_close_all(void);

G_END_DECLS

#endif

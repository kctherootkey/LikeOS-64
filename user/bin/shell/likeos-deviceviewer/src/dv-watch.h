// LikeOS -- Device Viewer: noticing that devices came or went.
//
// A thread of its own follows devd's events (/var/run/devd/socket: drives
// plugged in and removed) and, every two seconds, takes a fingerprint of
// what the kernel lists (PCI functions and their drivers, USB devices and
// their interfaces' drivers, drives, network interfaces, sound cards, input
// devices).  When either says something changed, `func' runs in the main
// loop -- once for a burst of changes.  Nothing of this blocks the window.
//
// Copyright (C) 2026 The LikeOS Project

#ifndef DV_WATCH_H
#define DV_WATCH_H

#include <glib.h>

G_BEGIN_DECLS

typedef struct DvWatch DvWatch;
typedef void (*DvWatchFunc)(gpointer data);

DvWatch *dv_watch_start(const char *sysroot, DvWatchFunc func, gpointer data);
/* Stops the thread and waits for it; `func' is not called afterwards. */
void dv_watch_stop(DvWatch *w);

/* The fingerprint of the device lists below `sysroot'. */
guint64 dv_watch_fingerprint(const char *sysroot);

/* Does a line from devd say a device changed? */
gboolean dv_watch_is_event(const char *line);

G_END_DECLS

#endif

// LikeOS -- Device Viewer: helpers the backend's parts share.
//
// Copyright (C) 2026 The LikeOS Project

#ifndef DV_PRIV_H
#define DV_PRIV_H

#include "dv-model.h"

G_BEGIN_DECLS

DvDevice *dv_device_new(const char *id, DvBus bus, DvCategory cat);
void dv_device_free(DvDevice *d);

/* Replaces *field with a copy of v (NULL clears it). */
void dv_set(char **field, const char *v);
void dv_setf(char **field, const char *fmt, ...) G_GNUC_PRINTF(2, 3);

/* Adds a value under `label' (a second value of the same label joins the
 * first property).  Empty and NULL values are left out. */
void dv_prop_add(DvDevice *d, const char *label, const char *value);
void dv_prop_addf(DvDevice *d, const char *label, const char *fmt, ...)
	G_GNUC_PRINTF(3, 4);

void dv_res_add(DvDevice *d, const char *kind, const char *fmt, ...)
	G_GNUC_PRINTF(3, 4);

/* Sorts by category, then name; fills by_id and the counts. */
void dv_scan_finish(DvScan *s);

G_END_DECLS

#endif

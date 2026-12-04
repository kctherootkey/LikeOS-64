// LikeOS -- Device Viewer: what a screen says about itself (its EDID block).
//
// Copyright (C) 2026 The LikeOS Project

#ifndef DV_EDID_H
#define DV_EDID_H

#include <glib.h>

G_BEGIN_DECLS

typedef struct {
	char maker[4];		/* three-letter manufacturer code */
	guint product;		/* the maker's product code */
	char name[14];		/* the screen's name, or "" */
	char serial[14];	/* its serial number text, or "" */
	int width_cm, height_cm;
	int year;		/* of manufacture, or 0 */
} DvEdid;

/* Parses the 128-byte base block; FALSE when it is not one. */
gboolean dv_edid_parse(const guchar *data, gsize len, DvEdid *out);

G_END_DECLS

#endif

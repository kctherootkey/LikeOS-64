// LikeOS -- package programs: pictures drawn by the program itself.
//
// The open box of the catalogue's banner, the pictures of the empty pages
// and the marks of success and failure, in the classic look with soft
// colours, in the CDE look with bevels and the palette's colours.
//
// Copyright (C) 2026 The LikeOS Project

#ifndef PK_ART_H
#define PK_ART_H

#include <gtk/gtk.h>

typedef enum {
	PK_ART_BANNER,		/* applications coming out of a box */
	PK_ART_UPTODATE,	/* a closed box with a check mark */
	PK_ART_OFFLINE,		/* ... that no line leads to */
	PK_ART_NOTHING,		/* an empty box and a magnifying glass */
	PK_ART_OK,
	PK_ART_FAIL,
	PK_ART_LOCK,		/* the administrator's password */
	PK_ART_ASK
} PkArt;

GtkWidget *pk_art_new(PkArt kind, int width, int height);

#endif

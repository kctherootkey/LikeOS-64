// LikeOS -- package programs: small building blocks of both windows.
//
// Labels, buttons, dialogs and pictures in the classes of the theme's
// _packages.scss and _settings.scss.  Everything that is drawn or loaded
// follows the theme while the window is open.
//
// Copyright (C) 2026 The LikeOS Project

#ifndef PK_UI_H
#define PK_UI_H

#include <gtk/gtk.h>

#include "likepkg/client.h"
#include "pk-art.h"
#include "pk-text.h"

/* Is the CDE look on? */
gboolean pk_ui_cde(void);
/* Call fn(obj) after every change of the theme, for as long as obj lives. */
void pk_ui_follow(gpointer obj, GCallback fn);

void pk_ui_class(GtkWidget *w, const char *classes);	/* "one two" */
/* One line, cut with an ellipsis when there is no room. */
GtkWidget *pk_ui_label(const char *text, const char *classes);
/* As many lines as it takes. */
GtkWidget *pk_ui_text(const char *text, const char *classes);
GtkWidget *pk_ui_symbol(const char *icon, int size);
GtkWidget *pk_ui_button(const char *label, const char *icon,
			const char *classes);
GtkWidget *pk_ui_box(GtkOrientation o, int spacing, const char *classes);
void pk_ui_add(GtkWidget *box, GtkWidget *child);
void pk_ui_fill(GtkWidget *box, GtkWidget *child);
void pk_ui_empty(GtkWidget *container);
GtkWidget *pk_ui_scroll(GtkWidget *child);

/* The picture of a package, `size' pixels: what the service has cached for
 * the look that is on, or the icon theme's, or the package's own, or the
 * general one. */
GtkWidget *pk_ui_icon(const struct lp_package *p, int size);
/* An icon of the icon theme. */
GtkWidget *pk_ui_named_icon(const char *name, int size);
/* A picture file, no larger than so many pixels; NULL when it is none. */
GtkWidget *pk_ui_picture(const char *file, int width, int height);

/* A line of an information card: "Version    2.16.2". */
GtkWidget *pk_ui_fact(const char *what, const char *value);
/* "Details" that open to show a text; NULL text: NULL. */
GtkWidget *pk_ui_details(const char *text);

/* An empty page: a picture, a title, a text (*label, when it changes),
 * perhaps a button. */
GtkWidget *pk_ui_blank(PkArt art, const char *title, const char *text,
		       GtkWidget **label, GtkWidget *button);

/* --- dialogs: modal, over the window, closed with Escape ------------------- */

typedef struct {
	GtkWidget *window;
	GtkWidget *body;	/* a column beside the picture */
	GtkWidget *buttons;
} PkDialog;
/* answer(response, data) is called once, before the dialog goes;
 * GTK_RESPONSE_CANCEL for every way of just closing it. */
typedef void (*PkAnswer)(int response, gpointer data);
void pk_dialog_new(PkDialog *d, GtkWindow *parent, const char *title,
		   GtkWidget *picture, PkAnswer answer, gpointer data);
GtkWidget *pk_dialog_button(PkDialog *d, const char *label,
			    const char *classes, int response);
void pk_dialog_close(GtkWidget *window, int response);
/* A message with one button, and the details to open. */
void pk_dialog_error(GtkWindow *parent, const char *title, const PkError *e);
/* The window is being closed and a change can still be stopped:
 * GTK_RESPONSE_OK says to do so. */
void pk_dialog_stop(GtkWindow *parent, PkAnswer answer, gpointer data);

/* Start an installed application from its desktop entry's file name. */
gboolean pk_ui_can_open(const struct lp_package *p);
gboolean pk_ui_open(GtkWidget *w, const struct lp_package *p,
		    GError **error);
/* Start the other one of the two programs. */
void pk_ui_run(GtkWidget *w, const char *program);

#endif

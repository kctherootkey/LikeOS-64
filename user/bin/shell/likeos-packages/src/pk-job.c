// LikeOS -- package programs: one change, from the button to the result
// (pk-job.h).
//
// Copyright (C) 2026 The LikeOS Project

#include <fcntl.h>
#include <string.h>
#include <unistd.h>

#include "pk-art.h"
#include "pk-job.h"
#include "pk-ui.h"

/* Longer than any password, and far shorter than a request may be. */
#define PASSWORD_MAX 512

/* A request that cannot be sent is answered before the call that makes it
 * returns, and the answer can be the end of the job: making a request is
 * always the last thing that is done with one. */
static void commit(PkJob *j);

/* The dialog on the screen.  It can go in two ways: with its answer, or
 * with the window it belongs to. */
static void hold_dialog(PkJob *j, GtkWidget *d)
{
	j->dialog = d;
	g_signal_connect(d, "destroy", G_CALLBACK(gtk_widget_destroyed),
			 &j->dialog);
}

static GtkWidget *let_go(PkJob *j)
{
	GtkWidget *d = j->dialog;

	if (d)
		g_signal_handlers_disconnect_by_data(d, &j->dialog);
	j->dialog = NULL;
	return d;
}

static void drop_dialog(PkJob *j)
{
	GtkWidget *d = let_go(j);

	if (!d)
		return;
	g_object_set_data(G_OBJECT(d), "pk-asked", NULL);
	gtk_widget_destroy(d);
}

void pk_job_free(PkJob *j)
{
	if (!j)
		return;
	if (j->store->job == j)
		j->store->job = NULL;
	pk_forget(j->store->b, j);
	drop_dialog(j);
	if (j->fd >= 0)
		close(j->fd);
	lpc_plan_free(j->plan);
	pk_progress_clear(&j->progress);
	g_strfreev(j->ids);
	g_free(j->name);
	g_free(j);
}

static void moved(PkJob *j)
{
	if (j->h.moved)
		j->h.moved(j, j->h.data);
}

static void finish(PkJob *j, int status, const char *message)
{
	PkError e = { 0 };

	if (status)
		pk_error_set(&e, status, message);
	j->running = FALSE;
	/* The handler may start the next one. */
	j->store->job = NULL;
	j->h.done(j, status, &e, j->h.data);
	pk_error_clear(&e);
	pk_job_free(j);
}

/* ---- the plan ----------------------------------------------------------------- */

static void on_plan(PkBackend *b, struct lpc_result *r, gpointer data)
{
	PkJob *j = data;
	struct lpc_plan *old = j->plan;
	gboolean same;

	if (r->status || !r->plan) {
		finish(j, r->status ? r->status : LPC_EPROTO, r->message);
		return;
	}
	same = !old || pk_plans_equal(old, r->plan);
	lpc_plan_free(old);
	j->plan = r->plan;
	r->plan = NULL;
	/* Something else than was agreed to. */
	if (!same) {
		finish(j, LP_ESTALE, NULL);
		return;
	}
	if (j->stopping) {
		finish(j, LP_ECANCELLED, NULL);
		return;
	}
	commit(j);
}

static void make_plan(PkJob *j)
{
	if (j->fd >= 0)
		pk_plan_file(j->store->b, j->fd, 0, on_plan, j);
	else
		pk_plan(j->store->b, j->op, (const char *const *)j->ids, 0,
			on_plan, j);
}

/* ---- the password -------------------------------------------------------------------- */

static void password_ready(PkJob *j, gboolean ready)
{
	gtk_widget_set_sensitive(j->entry, ready);
	gtk_widget_set_sensitive(
		j->confirm,
		ready && *gtk_entry_get_text(GTK_ENTRY(j->entry)));
	gtk_widget_set_visible(j->spinner, !ready);
	if (ready)
		gtk_spinner_stop(GTK_SPINNER(j->spinner));
	else
		gtk_spinner_start(GTK_SPINNER(j->spinner));
}

static void on_auth(PkBackend *b, struct lpc_result *r, gpointer data)
{
	PkJob *j = data;

	if (!j->dialog)
		return;
	if (!r->status) {
		drop_dialog(j);
		commit(j);
		return;
	}
	if (r->status == LPC_EDENIED || r->status == LP_ELOCKED) {
		char *s = r->status == LPC_EDENIED ?
				  g_strdup("That is not the administrator's "
					   "password.  Try again.") :
				  pk_sentence(r->message);

		gtk_label_set_text(GTK_LABEL(j->wrong), s);
		gtk_widget_show(j->wrong);
		g_free(s);
		password_ready(j, TRUE);
		gtk_widget_grab_focus(j->entry);
		return;
	}
	drop_dialog(j);
	finish(j, r->status, r->message);
}

static void give_password(GtkWidget *w, gpointer data)
{
	PkJob *j = data;
	char *text;

	if (!*gtk_entry_get_text(GTK_ENTRY(j->entry)) ||
	    !gtk_widget_get_sensitive(j->entry))
		return;
	text = g_strdup(gtk_entry_get_text(GTK_ENTRY(j->entry)));
	/* GTK wipes what is deleted from an entry; the request wipes its
	 * own copy. */
	gtk_entry_set_text(GTK_ENTRY(j->entry), "");
	password_ready(j, FALSE);
	pk_auth(j->store->b, text, on_auth, j);
	explicit_bzero(text, strlen(text));
	g_free(text);
}

static void password_typed(GtkEditable *e, gpointer data)
{
	PkJob *j = data;
	gboolean any = *gtk_entry_get_text(GTK_ENTRY(e)) != 0;

	gtk_widget_set_sensitive(j->confirm, any);
	if (any)
		gtk_widget_hide(j->wrong);
}

static void password_closed(int response, gpointer data)
{
	PkJob *j = data;

	let_go(j);
	finish(j, LP_ECANCELLED, NULL);
}

static void ask_password(PkJob *j)
{
	GtkWidget *row, *l;
	char *doing = pk_doing(j->op, j->name);
	char *why = g_strdup_printf(
		"%s changes this computer for everybody who uses it.  Enter "
		"the password of the administrator (root) to go on.", doing);
	PkDialog d;

	pk_dialog_new(&d, j->parent, "Administrator password",
		      pk_art_new(PK_ART_LOCK, 48, 48), password_closed, j);
	hold_dialog(j, d.window);
	pk_ui_add(d.body, pk_ui_text(why, NULL));
	g_free(why);
	g_free(doing);

	row = pk_ui_box(GTK_ORIENTATION_HORIZONTAL, 8, NULL);
	j->entry = gtk_entry_new();
	gtk_entry_set_visibility(GTK_ENTRY(j->entry), FALSE);
	gtk_entry_set_max_length(GTK_ENTRY(j->entry), PASSWORD_MAX);
	gtk_entry_set_input_purpose(GTK_ENTRY(j->entry),
				    GTK_INPUT_PURPOSE_PASSWORD);
	gtk_entry_set_placeholder_text(GTK_ENTRY(j->entry), "Password");
	gtk_widget_set_margin_top(row, 4);
	atk_object_set_name(gtk_widget_get_accessible(j->entry), "Password");
	pk_ui_fill(row, j->entry);
	j->spinner = gtk_spinner_new();
	gtk_widget_set_no_show_all(j->spinner, TRUE);
	pk_ui_add(row, j->spinner);
	pk_ui_add(d.body, row);

	j->wrong = pk_ui_text("", "pk-error");
	gtk_widget_set_no_show_all(j->wrong, TRUE);
	pk_ui_add(d.body, j->wrong);
	l = pk_ui_text("LikeOS does not ask again for the next five minutes.",
		       "pk-dim");
	pk_ui_add(d.body, l);

	j->confirm = pk_dialog_button(&d, "Continue", "suggested-action",
				      GTK_RESPONSE_NONE);
	pk_dialog_button(&d, "Cancel", NULL, GTK_RESPONSE_CANCEL);
	g_signal_connect(j->confirm, "clicked", G_CALLBACK(give_password), j);
	g_signal_connect(j->entry, "activate", G_CALLBACK(give_password), j);
	g_signal_connect(j->entry, "changed", G_CALLBACK(password_typed), j);
	gtk_widget_set_sensitive(j->confirm, FALSE);
	gtk_widget_show_all(d.window);
	gtk_widget_grab_focus(j->entry);
}

/* ---- a program in use ------------------------------------------------------------------ */

static void busy_answer(int response, gpointer data)
{
	PkJob *j = data;

	let_go(j);
	if (response != GTK_RESPONSE_OK) {
		finish(j, LP_ECANCELLED, NULL);
		return;
	}
	/* The plan of a commit that failed is gone. */
	make_plan(j);
}

static void ask_close(PkJob *j, const char *message)
{
	char *title, *detail = pk_sentence(message);
	GtkWidget *b;
	PkDialog d;

	title = j->name ? g_strdup_printf("Close %s first", j->name) :
			  g_strdup("Close the applications first");
	pk_dialog_new(&d, j->parent, title, pk_art_new(PK_ART_ASK, 48, 48),
		      busy_answer, j);
	hold_dialog(j, d.window);
	pk_ui_add(d.body,
		  pk_ui_text(j->name ?
				     "It is still running, perhaps in another "
				     "session.  Save your work there and close "
				     "it, then try again." :
				     "Some of them are still running, perhaps "
				     "in another session.  Save your work there "
				     "and close them, then try again.",
			     NULL));
	/* Which programs those are. */
	if (*detail)
		pk_ui_add(d.body, pk_ui_text(detail, "pk-dim"));
	b = pk_dialog_button(&d, "Try again", "suggested-action",
			     GTK_RESPONSE_OK);
	pk_dialog_button(&d, "Cancel", NULL, GTK_RESPONSE_CANCEL);
	gtk_widget_show_all(d.window);
	gtk_widget_grab_focus(b);
	g_free(detail);
	g_free(title);
}

/* ---- the change ---------------------------------------------------------------------------- */

static void on_commit(PkBackend *b, struct lpc_result *r, gpointer data)
{
	PkJob *j = data;

	j->running = FALSE;
	if (j->stopping && r->status) {
		finish(j, LP_ECANCELLED, NULL);
		return;
	}
	switch (r->status) {
	case LPC_EAUTH:
		moved(j);
		ask_password(j);
		return;
	case LP_EBUSY:
		moved(j);
		ask_close(j, r->message);
		return;
	case LP_ESTALE:
		/* Somebody else was faster.  Go on if it makes no
		 * difference to what was agreed to. */
		if (!j->replanned) {
			j->replanned = TRUE;
			make_plan(j);
			return;
		}
		break;
	default:
		break;
	}
	finish(j, r->status, r->message);
}

static void commit(PkJob *j)
{
	j->running = TRUE;
	pk_progress_begin(&j->progress, j->plan->download_size > 0);
	moved(j);
	pk_commit(j->store->b, j->plan, on_commit, j);
}

void pk_job_progress(PkJob *j, const struct lp_progress *p)
{
	if (!j->running)
		return;
	pk_progress_step(&j->progress, p);
	moved(j);
}

void pk_job_cancel(PkJob *j)
{
	if (j->stopping || !j->progress.can_cancel)
		return;
	j->stopping = TRUE;
	moved(j);
	pk_cancel(j->store->b, PK_LANE_WORK);
}

void pk_job_start(PkStore *store, GtkWindow *parent, enum lpc_operation op,
		  const char *const *ids, const char *name, int fd,
		  struct lpc_plan *plan, const PkJobHandlers *h)
{
	PkJob *j;

	if (store->job) {
		lpc_plan_free(plan);
		return;
	}
	j = g_new0(PkJob, 1);
	j->store = store;
	j->parent = parent;
	j->op = op;
	j->ids = ids ? g_strdupv((char **)ids) : g_new0(char *, 1);
	j->name = g_strdup(name);
	j->fd = fd >= 0 ? fcntl(fd, F_DUPFD_CLOEXEC, 3) : -1;
	j->plan = plan;
	j->h = *h;
	store->job = j;
	pk_progress_begin(&j->progress, FALSE);
	if (plan)
		commit(j);
	else
		make_plan(j);
}

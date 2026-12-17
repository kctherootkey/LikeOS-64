// LikeOS Archiver: the progress window.
//
// One window runs its jobs one after the other (several archives unpacked
// at once are one window, "2 of 3" in its header).  What it shows is what
// 7-Zip's shows -- elapsed and remaining time, speed, total size, processed,
// packed size, ratio, files, the current file -- in the LikeOS dialog look:
// the header on white, the figures on a card, a slim accent bar moving
// smoothly over the real bytes, Background, Pause and Cancel in the footer
// band.  The taskbar shows its title, the percentage first.
//
// A question from a job (a password, a name taken) is asked over the window
// while the job waits.  At the end the window closes when everything went
// well; otherwise it turns into a report naming every entry that failed.
//
// Copyright (C) 2026 The LikeOS Project

#include "archiver/ar-app.h"
#include "archiver/ar-ui.h"
#include "backend/ex-archive.h"
#include "ui/ex-style.h"

#include <string.h>

/* How often the figures are redrawn, and the bar moved. */
#define TICK_MS 40
#define FIGURES_EVERY 6
/* A quiet run's window appears after this long. */
#define QUIET_DELAY_MS 600

typedef enum {
	TASK_EXTRACT,
	TASK_CREATE,
	TASK_TEST,
} TaskKind;

typedef struct {
	TaskKind kind;
	ArJob *job;
	char *name; /* the archive's file name */
	char *where; /* "to ~/Downloads", "in ~/Documents" */
} Task;

struct _ArRun {
	GtkWindow *parent;
	GtkWidget *win;
	GtkWidget *icon, *title, *subtitle;
	GtkWidget *page, *card, *current, *bar;
	GtkWidget *v_elapsed, *v_remaining, *v_files, *v_ratio;
	GtkWidget *v_total, *v_speed, *v_processed, *v_packed;
	GtkWidget *k_errors, *v_errors;
	GtkWidget *b_background, *b_pause, *b_cancel;
	GtkWidget *report;

	GPtrArray *tasks;
	guint index; /* the task running */
	Task *task;
	ArResult worst;
	gboolean quiet, shown, paused, background, stopping, ended;
	gboolean watching; /* the parent's weak pointer is set */
	gboolean in_dialog, end_pending; /* the job ended while Cancel asked */
	guint tick, quiet_timer, ticks;
	double shown_fraction;
	gint64 active_us, last_us; /* time spent working, not paused or asking */
	GString *problems; /* the report */
	guint problem_count;
	char *password, *output;
	char *test_summary;

	ArRunDone done;
	gpointer data;
};

static void task_free(gpointer p)
{
	Task *t = p;

	if (t->job)
		ar_job_unref(t->job);
	g_free(t->name);
	g_free(t->where);
	g_free(t);
}

void ar_extract_options_clear(ArExtractOptions *o)
{
	g_free(o->archive);
	g_free(o->dest);
	if (o->password) {
		memset(o->password, 0, strlen(o->password));
		g_free(o->password);
	}
	g_strfreev(o->only);
	g_free(o->base);
	memset(o, 0, sizeof(*o));
}

void ar_create_options_clear(ArCreateOptions *o)
{
	g_strfreev(o->inputs);
	g_free(o->output);
	g_free(o->format);
	g_free(o->into);
	if (o->password) {
		memset(o->password, 0, strlen(o->password));
		g_free(o->password);
	}
	memset(o, 0, sizeof(*o));
}

/* ---- the job's questions (on its thread) ------------------------------------------ */

static void show(ArRun *r);

/* On the main thread.  A quiet run's window is shown now rather than
 * after its delay: the question is then over it, never covered by it. */
static GtkWindow *question_parent(gpointer data)
{
	ArRun *r = data;

	if (!r->shown && !r->ended) {
		if (r->quiet_timer)
			g_source_remove(r->quiet_timer);
		r->quiet_timer = 0;
		show(r);
	}
	return r->shown ? GTK_WINDOW(r->win) : r->parent;
}

static char *ask_password(ArJob *job, const char *archive, const char *entry,
			  gboolean wrong, gpointer data)
{
	return ar_ui_ask_password_wait_over(question_parent, data, archive, entry,
					    wrong);
}

static ArAnswer ask_conflict(ArJob *job, const ArConflict *c, gpointer data)
{
	return ar_ui_ask_conflict_wait_over(question_parent, data, c);
}

static gboolean job_ended(gpointer data);

static void finished(ArJob *job, gpointer data)
{
	g_idle_add(job_ended, data);
}

static const ArHandler handler = {
	.ask_password = ask_password,
	.ask_conflict = ask_conflict,
	.finished = finished,
};

/* ---- building it -------------------------------------------------------------- */

ArRun *ar_run_new(GtkWindow *parent)
{
	ArRun *r = g_new0(ArRun, 1);

	r->parent = parent;
	r->tasks = g_ptr_array_new_with_free_func(task_free);
	r->worst = AR_RESULT_OK;
	r->problems = g_string_new(NULL);
	return r;
}

static char *where_text(const char *prefix, const char *dir)
{
	char *d = ar_ui_display_path(dir);
	char *s = g_strdup_printf("%s %s", prefix, d);

	g_free(d);
	return s;
}

static Task *add(ArRun *r, TaskKind kind, const char *archive)
{
	Task *t = g_new0(Task, 1);

	t->kind = kind;
	t->name = g_path_get_basename(archive);
	g_ptr_array_add(r->tasks, t);
	return t;
}

void ar_run_add_extract(ArRun *r, const ArExtractOptions *o)
{
	Task *t = add(r, TASK_EXTRACT, o->archive);

	t->where = where_text("to", o->dest);
	t->job = ar_job_new_extract(o, &handler, r);
}

void ar_run_add_create(ArRun *r, const ArCreateOptions *o)
{
	Task *t = add(r, TASK_CREATE, o->output);
	char *dir = g_path_get_dirname(o->output);

	t->where = where_text("in", dir);
	t->job = ar_job_new_create(o, &handler, r);
	g_free(dir);
}

void ar_run_add_test(ArRun *r, const ArExtractOptions *o)
{
	Task *t = add(r, TASK_TEST, o->archive);
	char *dir = g_path_get_dirname(o->archive);

	t->where = where_text("in", dir);
	t->job = ar_job_new_test(o, &handler, r);
	g_free(dir);
}

void ar_run_set_quiet(ArRun *r, gboolean quiet)
{
	r->quiet = quiet;
}

const char *ar_run_password(ArRun *r)
{
	return r->password;
}

const char *ar_run_output(ArRun *r)
{
	return r->output;
}

static GtkWidget *figure(GtkWidget *grid, int col, int row, const char *key)
{
	GtkWidget *k = gtk_label_new(key);
	GtkWidget *v = gtk_label_new("");

	gtk_label_set_xalign(GTK_LABEL(k), 0);
	gtk_label_set_xalign(GTK_LABEL(v), 1);
	ex_style_add(k, "ar-figure-key");
	ex_style_add(v, "ar-figure");
	gtk_label_set_width_chars(GTK_LABEL(v), 11);
	gtk_grid_attach(GTK_GRID(grid), k, col, row, 1, 1);
	gtk_grid_attach(GTK_GRID(grid), v, col + 1, row, 1, 1);
	g_object_set_data(G_OBJECT(v), "ar-key", k);
	return v;
}

static void on_background(GtkButton *b, ArRun *r);
static void on_pause(GtkButton *b, ArRun *r);
static void on_cancel(GtkButton *b, ArRun *r);
static gboolean on_delete(GtkWidget *w, GdkEvent *e, ArRun *r);

static GtkWidget *footer_button(GtkWidget *dialog, const char *mnemonic,
				GCallback cb, ArRun *r)
{
	static int next = 1;
	GtkWidget *b = gtk_dialog_add_button(GTK_DIALOG(dialog), mnemonic, next++);

	g_signal_connect(b, "clicked", cb, r);
	return b;
}

static void build(ArRun *r)
{
	GtkWidget *page;
	GtkWidget *grid, *sep, *area;
	Task *t = g_ptr_array_index(r->tasks, 0);

	r->win = ar_ui_form_new(r->parent, "LikeOS Archiver", NULL, t->name, t->where,
				&page);
	r->page = page;
	ex_style_add(r->win, "ar-progress");
	r->title = g_object_get_data(G_OBJECT(r->win), "ar-title");
	r->subtitle = g_object_get_data(G_OBJECT(r->win), "ar-subtitle");
	r->icon = g_object_get_data(G_OBJECT(r->win), "ar-icon");
	gtk_widget_set_size_request(r->win, 540, -1);

	grid = gtk_grid_new();
	gtk_grid_set_row_spacing(GTK_GRID(grid), 6);
	gtk_grid_set_column_spacing(GTK_GRID(grid), 12);
	r->v_elapsed = figure(grid, 0, 0, "Elapsed time");
	r->v_remaining = figure(grid, 0, 1, "Remaining time");
	r->v_files = figure(grid, 0, 2, "Files");
	r->v_ratio = figure(grid, 0, 3, "Compression ratio");
	sep = gtk_separator_new(GTK_ORIENTATION_VERTICAL);
	ex_style_add(sep, "ar-figures-gap");
	gtk_grid_attach(GTK_GRID(grid), sep, 2, 0, 1, 4);
	r->v_total = figure(grid, 3, 0, "Total size");
	r->v_speed = figure(grid, 3, 1, "Speed");
	r->v_processed = figure(grid, 3, 2, "Processed");
	r->v_packed = figure(grid, 3, 3, "Packed size");
	r->v_errors = figure(grid, 0, 4, "Errors");
	r->k_errors = g_object_get_data(G_OBJECT(r->v_errors), "ar-key");
	ex_style_add(r->v_errors, "ar-error-count");
	r->card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	ex_style_add(r->card, "ex-props-card");
	gtk_box_pack_start(GTK_BOX(r->card), grid, FALSE, FALSE, 0);
	gtk_box_pack_start(GTK_BOX(page), r->card, FALSE, FALSE, 0);

	r->current = gtk_label_new(" ");
	gtk_label_set_xalign(GTK_LABEL(r->current), 0);
	gtk_label_set_ellipsize(GTK_LABEL(r->current), PANGO_ELLIPSIZE_MIDDLE);
	gtk_label_set_width_chars(GTK_LABEL(r->current), 40);
	ex_style_add(r->current, "ar-current");
	gtk_box_pack_start(GTK_BOX(page), r->current, FALSE, FALSE, 0);
	r->bar = gtk_progress_bar_new();
	ex_style_add(r->bar, "ar-bar");
	gtk_box_pack_start(GTK_BOX(page), r->bar, FALSE, FALSE, 0);

	r->b_background = footer_button(r->win, "_Background", G_CALLBACK(on_background), r);
	r->b_pause = footer_button(r->win, "_Pause", G_CALLBACK(on_pause), r);
	r->b_cancel = footer_button(r->win, "Cancel", G_CALLBACK(on_cancel), r);
	area = gtk_widget_get_parent(r->b_cancel);
	gtk_widget_set_tooltip_text(r->b_background,
				    "Work at a lower priority and minimise the window");
	g_signal_connect(r->win, "delete-event", G_CALLBACK(on_delete), r);
	gtk_widget_show_all(gtk_dialog_get_content_area(GTK_DIALOG(r->win)));
	gtk_widget_show_all(area);
	gtk_widget_hide(r->k_errors);
	gtk_widget_hide(r->v_errors);
	/* The run outlives its parent window if need be (the viewer closed
	 * while a file is unpacked): it then stands alone. */
	gtk_window_set_destroy_with_parent(GTK_WINDOW(r->win), FALSE);
	if (r->parent) {
		g_object_add_weak_pointer(G_OBJECT(r->parent), (gpointer *)&r->parent);
		r->watching = TRUE;
		gtk_window_set_position(GTK_WINDOW(r->win),
					GTK_WIN_POS_CENTER_ON_PARENT);
	}
	gtk_widget_grab_focus(r->b_cancel);
}

static void show(ArRun *r)
{
	if (r->shown || r->ended)
		return;
	r->shown = TRUE;
	gtk_window_present(GTK_WINDOW(r->win));
}

/* ---- the figures ------------------------------------------------------------------ */

static const char *verb(TaskKind k)
{
	return k == TASK_EXTRACT ? "Unpacking" : k == TASK_CREATE ? "Packing" :
								      "Testing";
}

static void set_title(ArRun *r, int percent)
{
	char *s;

	if (r->ended)
		return;
	if (percent >= 0)
		s = g_strdup_printf("%s%d%% %s %s", r->paused ? "Paused – " : "",
				    percent, verb(r->task->kind), r->task->name);
	else
		s = g_strdup_printf("%s %s", verb(r->task->kind), r->task->name);
	gtk_window_set_title(GTK_WINDOW(r->win), s);
	g_free(s);
}

static void set_label_size(GtkWidget *l, guint64 v, gboolean known)
{
	char *s = known ? ar_ui_size(v) : g_strdup("–");

	gtk_label_set_text(GTK_LABEL(l), s);
	g_free(s);
}

static void figures(ArRun *r, const ArProgress *p, double f)
{
	gint64 elapsed = r->active_us / G_USEC_PER_SEC;
	char *s;

	s = ar_ui_duration(elapsed);
	gtk_label_set_text(GTK_LABEL(r->v_elapsed), s);
	g_free(s);
	if (f > 0.005 && r->active_us > G_USEC_PER_SEC && f < 1)
		s = ar_ui_duration((gint64)(r->active_us * (1 - f) / f /
					    G_USEC_PER_SEC) + 1);
	else
		s = g_strdup(f >= 1 ? "00:00:00" : "–");
	gtk_label_set_text(GTK_LABEL(r->v_remaining), s);
	g_free(s);
	if (p->files_total)
		s = g_strdup_printf("%u of %u", p->files, p->files_total);
	else
		s = g_strdup_printf("%u", p->files);
	gtk_label_set_text(GTK_LABEL(r->v_files), s);
	g_free(s);
	/* Total: the unpacked size when known, else the bytes the bar counts. */
	if (p->unpacked_total)
		set_label_size(r->v_total, p->unpacked_total, TRUE);
	else
		set_label_size(r->v_total, p->total, p->total > 1);
	if (r->active_us > G_USEC_PER_SEC / 2) {
		char *sz = g_format_size((guint64)(p->unpacked * (double)G_USEC_PER_SEC /
						   r->active_us));

		s = g_strdup_printf("%s/s", sz);
		g_free(sz);
	} else {
		s = g_strdup("–");
	}
	gtk_label_set_text(GTK_LABEL(r->v_speed), s);
	g_free(s);
	set_label_size(r->v_processed, p->unpacked, TRUE);
	set_label_size(r->v_packed, p->packed, TRUE);
	if (p->unpacked > 0 && p->packed > 0)
		s = g_strdup_printf("%d%%",
				    (int)MIN(999.0, 100.0 * p->packed / p->unpacked + 0.5));
	else
		s = g_strdup("–");
	gtk_label_set_text(GTK_LABEL(r->v_ratio), s);
	g_free(s);
	if (p->errors) {
		s = g_strdup_printf("%u", p->errors);
		gtk_label_set_text(GTK_LABEL(r->v_errors), s);
		g_free(s);
		gtk_widget_show(r->k_errors);
		gtk_widget_show(r->v_errors);
	}
}

static gboolean tick(gpointer data)
{
	ArRun *r = data;
	ArProgress p = { 0 };
	gint64 now = g_get_monotonic_time();
	double target;

	if (!r->task || !r->task->job)
		return G_SOURCE_CONTINUE;
	ar_job_get_progress(r->task->job, &p);
	if (!p.paused && !p.waiting && r->last_us)
		r->active_us += now - r->last_us;
	r->last_us = now;
	target = p.total ? (double)p.done / (double)p.total : 0;
	if (p.phase >= AR_PHASE_FINISHING)
		target = 1;
	target = CLAMP(target, 0, 1);
	/* Moves a part of the way each tick: smooth, never backwards. */
	if (target > r->shown_fraction)
		r->shown_fraction += MAX((target - r->shown_fraction) * 0.25, 0.0005);
	r->shown_fraction = MIN(r->shown_fraction, target);
	gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(r->bar), r->shown_fraction);
	if (r->ticks++ % FIGURES_EVERY == 0) {
		const char *cur = p.current ? p.current :
			      p.phase == AR_PHASE_PREPARING ?
				      (r->task->kind == TASK_CREATE ? "Counting the files…" :
								      "Reading the archive…") :
			      p.phase == AR_PHASE_FINISHING ? "Finishing…" :
							      " ";

		gtk_label_set_text(GTK_LABEL(r->current), cur);
		figures(r, &p, target);
		set_title(r, (int)(target * 100));
	}
	ar_progress_clear(&p);
	return G_SOURCE_CONTINUE;
}

static gboolean quiet_elapsed(gpointer data)
{
	ArRun *r = data;

	r->quiet_timer = 0;
	show(r);
	return G_SOURCE_REMOVE;
}

/* ---- the buttons ------------------------------------------------------------------- */

static void on_background(GtkButton *b, ArRun *r)
{
	r->background = !r->background;
	if (r->task && r->task->job)
		ar_job_set_background(r->task->job, r->background);
	gtk_button_set_label(b, r->background ? "_Foreground" : "_Background");
	gtk_widget_set_tooltip_text(GTK_WIDGET(b),
				    r->background ?
					    "Work at the normal priority again" :
					    "Work at a lower priority and minimise the window");
	if (r->background)
		gtk_window_iconify(GTK_WINDOW(r->win));
}

static void set_paused(ArRun *r, gboolean paused)
{
	GtkStyleContext *sc = gtk_widget_get_style_context(r->bar);

	r->paused = paused;
	if (r->task && r->task->job)
		ar_job_set_paused(r->task->job, paused);
	gtk_button_set_label(GTK_BUTTON(r->b_pause), paused ? "_Continue" : "_Pause");
	if (paused)
		gtk_style_context_add_class(sc, "paused");
	else
		gtk_style_context_remove_class(sc, "paused");
	set_title(r, (int)(r->shown_fraction * 100));
}

static void on_pause(GtkButton *b, ArRun *r)
{
	set_paused(r, !r->paused);
}

static void close_report(ArRun *r);

static void on_cancel(GtkButton *b, ArRun *r)
{
	gboolean was_paused = r->paused;
	TaskKind k;
	int answer;

	if (r->ended) {
		close_report(r);
		return;
	}
	if (r->stopping || !r->task)
		return;
	k = r->task->kind;
	/* Paused while the question is open, as 7-Zip does. */
	if (!was_paused)
		set_paused(r, TRUE);
	r->in_dialog = TRUE;
	if (k == TASK_EXTRACT)
		answer = ar_ui_message(GTK_WINDOW(r->win), AR_BADGE_QUESTION,
				       "Stop unpacking", "Stop unpacking?",
				       "The files unpacked so far are removed, unless you keep them.",
				       NULL, "_Stop", 1, "_Keep the files and stop", 2,
				       "C_ontinue", 0, NULL);
	else if (k == TASK_CREATE)
		answer = ar_ui_message(GTK_WINDOW(r->win), AR_BADGE_QUESTION,
				       "Stop packing", "Stop packing?",
				       "The unfinished archive is removed.", NULL, "_Stop", 1,
				       "C_ontinue", 0, NULL);
	else
		answer = 1;
	r->in_dialog = FALSE;
	if (r->end_pending) {
		/* It ended meanwhile: nothing left to stop but what follows. */
		r->end_pending = FALSE;
		if (answer == 1 || answer == 2)
			g_ptr_array_set_size(r->tasks, r->index + 1);
		else if (!was_paused)
			set_paused(r, FALSE);
		job_ended(r);
		return;
	}
	if (answer == 1 || answer == 2) {
		r->stopping = TRUE;
		gtk_widget_set_sensitive(r->b_pause, FALSE);
		gtk_widget_set_sensitive(r->b_cancel, FALSE);
		gtk_label_set_text(GTK_LABEL(r->current), "Stopping…");
		/* Remaining tasks are dropped. */
		g_ptr_array_set_size(r->tasks, r->index + 1);
		if (r->task->job) {
			ar_job_set_paused(r->task->job, FALSE);
			ar_job_cancel(r->task->job, answer == 2);
		}
		return;
	}
	if (!was_paused)
		set_paused(r, FALSE);
}

static gboolean on_delete(GtkWidget *w, GdkEvent *e, ArRun *r)
{
	on_cancel(NULL, r);
	return TRUE;
}

/* ---- the end ------------------------------------------------------------------------- */

static void finish(ArRun *r)
{
	ArRunDone done = r->done;
	gpointer data = r->data;
	ArResult worst = r->worst;

	if (r->tick)
		g_source_remove(r->tick);
	if (r->quiet_timer)
		g_source_remove(r->quiet_timer);
	r->tick = r->quiet_timer = 0;
	if (r->win)
		gtk_widget_destroy(r->win);
	r->win = NULL;
	if (r->parent && r->watching)
		g_object_remove_weak_pointer(G_OBJECT(r->parent), (gpointer *)&r->parent);
	if (done)
		done(r, worst, data);
	g_ptr_array_unref(r->tasks);
	g_string_free(r->problems, TRUE);
	if (r->password) {
		memset(r->password, 0, strlen(r->password));
		g_free(r->password);
	}
	g_free(r->output);
	g_free(r->test_summary);
	g_free(r);
	ar_ui_release();
}

static void close_report(ArRun *r)
{
	finish(r);
}

static void open_output(GtkButton *b, ArRun *r)
{
	char *dir = g_file_test(r->output, G_FILE_TEST_IS_DIR) ?
			    g_strdup(r->output) :
			    g_path_get_dirname(r->output);

	ar_ui_open_path(GTK_WINDOW(r->win), dir);
	g_free(dir);
}

/* The window turns into the report: what ended how, every failure listed. */
static void show_report(ArRun *r)
{
	GtkWidget *area = gtk_widget_get_parent(r->b_cancel);
	GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	GtkWidget *sw, *view;
	GtkTextBuffer *buf;
	const char *head;
	char *sub;
	TaskKind k = r->task ? r->task->kind : TASK_EXTRACT;
	gboolean tested_ok = r->worst == AR_RESULT_OK && k == TASK_TEST;

	r->ended = TRUE;
	if (tested_ok)
		head = "There are no errors";
	else if (r->worst == AR_RESULT_FAILED)
		head = k == TASK_EXTRACT ? "Unpacking failed" :
		       k == TASK_CREATE	 ? "Packing failed" :
					   "The archive has errors";
	else
		head = k == TASK_EXTRACT ? "Unpacked, with errors" :
		       k == TASK_CREATE	 ? "Packed, with errors" :
					   "The archive has errors";
	gtk_label_set_text(GTK_LABEL(r->title), head);
	gtk_window_set_title(GTK_WINDOW(r->win), head);
	if (tested_ok)
		sub = g_strdup(r->test_summary ? r->test_summary : "");
	else
		sub = g_strdup_printf("%u %s", r->problem_count,
				      r->problem_count == 1 ? "problem" : "problems");
	gtk_label_set_text(GTK_LABEL(r->subtitle), sub);
	g_free(sub);
	if (r->tick)
		g_source_remove(r->tick);
	r->tick = 0;

	gtk_widget_destroy(r->card);
	gtk_widget_destroy(r->current);
	gtk_widget_destroy(r->bar);
	r->card = r->current = r->bar = NULL;
	if (r->problems->len) {
		GtkWidget *h = gtk_label_new("WHAT WENT WRONG");

		gtk_label_set_xalign(GTK_LABEL(h), 0);
		ex_style_add(h, "ex-settings-heading");
		gtk_box_pack_start(GTK_BOX(r->page), h, FALSE, FALSE, 0);
		sw = gtk_scrolled_window_new(NULL, NULL);
		gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(sw), GTK_POLICY_AUTOMATIC,
					       GTK_POLICY_AUTOMATIC);
		gtk_scrolled_window_set_min_content_height(GTK_SCROLLED_WINDOW(sw), 140);
		gtk_scrolled_window_set_max_content_height(GTK_SCROLLED_WINDOW(sw), 260);
		gtk_scrolled_window_set_propagate_natural_height(GTK_SCROLLED_WINDOW(sw),
								 TRUE);
		gtk_scrolled_window_set_shadow_type(GTK_SCROLLED_WINDOW(sw), GTK_SHADOW_NONE);
		view = gtk_text_view_new();
		gtk_text_view_set_editable(GTK_TEXT_VIEW(view), FALSE);
		gtk_text_view_set_cursor_visible(GTK_TEXT_VIEW(view), FALSE);
		gtk_text_view_set_wrap_mode(GTK_TEXT_VIEW(view), GTK_WRAP_WORD_CHAR);
		gtk_text_view_set_left_margin(GTK_TEXT_VIEW(view), 10);
		gtk_text_view_set_right_margin(GTK_TEXT_VIEW(view), 10);
		gtk_text_view_set_top_margin(GTK_TEXT_VIEW(view), 8);
		gtk_text_view_set_bottom_margin(GTK_TEXT_VIEW(view), 8);
		buf = gtk_text_view_get_buffer(GTK_TEXT_VIEW(view));
		gtk_text_buffer_set_text(buf, r->problems->str, -1);
		ex_style_add(view, "ar-report");
		gtk_container_add(GTK_CONTAINER(sw), view);
		ex_style_add(box, "ex-props-card");
		ex_style_add(box, "ar-report-card");
		gtk_box_pack_start(GTK_BOX(box), sw, TRUE, TRUE, 0);
		gtk_box_pack_start(GTK_BOX(r->page), box, TRUE, TRUE, 0);
		gtk_widget_show_all(r->page);
	} else {
		gtk_widget_destroy(box);
		gtk_widget_hide(r->page);
	}
	gtk_widget_destroy(r->b_background);
	gtk_widget_destroy(r->b_pause);
	r->b_background = r->b_pause = NULL;
	if (k != TASK_TEST && r->output && r->worst != AR_RESULT_FAILED &&
	    g_file_test(r->output, G_FILE_TEST_EXISTS)) {
		GtkWidget *o = footer_button(r->win, "_Open folder", G_CALLBACK(open_output), r);

		gtk_box_reorder_child(GTK_BOX(area), o, 0);
		gtk_widget_show(o);
	}
	gtk_button_set_label(GTK_BUTTON(r->b_cancel), "_Close");
	gtk_button_set_use_underline(GTK_BUTTON(r->b_cancel), TRUE);
	gtk_widget_set_sensitive(r->b_cancel, TRUE);
	ex_style_add(r->b_cancel, "suggested-action");
	gtk_widget_grab_focus(r->b_cancel);
	gtk_window_set_urgency_hint(GTK_WINDOW(r->win), TRUE);
	if (gtk_widget_get_visible(r->win))
		gtk_window_deiconify(GTK_WINDOW(r->win));
	r->shown = TRUE;
	gtk_window_present(GTK_WINDOW(r->win));
}

static int rank(ArResult res)
{
	switch (res) {
	case AR_RESULT_CANCELLED:
		return 3;
	case AR_RESULT_FAILED:
		return 2;
	case AR_RESULT_PARTIAL:
		return 1;
	default:
		return 0;
	}
}

static void note_problems(ArRun *r, Task *t, ArResult res)
{
	GPtrArray *f = ar_job_failures(t->job);
	const char *err = ar_job_error(t->job);
	gboolean several = r->tasks->len > 1;

	if (res != AR_RESULT_FAILED && res != AR_RESULT_PARTIAL)
		return;
	if (several)
		g_string_append_printf(r->problems, "%s%s\n", r->problems->len ? "\n" : "",
				       t->name);
	if (err) {
		g_string_append_printf(r->problems, "%s%s\n", several ? "    " : "", err);
		r->problem_count++;
	}
	for (guint i = 0; f && i < f->len; i++) {
		g_string_append_printf(r->problems, "%s%s\n", several ? "    " : "",
				       (const char *)g_ptr_array_index(f, i));
		r->problem_count++;
	}
	if (!err && (!f || !f->len)) {
		g_string_append_printf(r->problems, "%sSome items were left out.\n",
				       several ? "    " : "");
		r->problem_count++;
	}
}

static void start_task(ArRun *r);

static gboolean job_ended(gpointer data)
{
	ArRun *r = data;
	Task *t = r->task;
	ArResult res;
	const char *pw, *out;

	if (r->in_dialog) {
		r->end_pending = TRUE;
		return G_SOURCE_REMOVE;
	}
	res = ar_job_result(t->job);
	ar_ui_trace("job %s %s: %s", verb(t->kind), t->name,
		    res == AR_RESULT_OK ? "ok" : res == AR_RESULT_PARTIAL ? "partial" :
		    res == AR_RESULT_FAILED ? "failed" : "cancelled");
	pw = ar_job_password(t->job);
	out = ar_job_output(t->job);

	if (rank(res) > rank(r->worst))
		r->worst = res;
	g_free(r->password);
	r->password = g_strdup(pw);
	g_free(r->output);
	r->output = g_strdup(out);
	if (t->kind == TASK_TEST && res == AR_RESULT_OK) {
		ArProgress p = { 0 };
		char *a, *b;

		ar_job_get_progress(t->job, &p);
		a = ar_ui_size(p.unpacked);
		b = ar_ui_size(p.packed ? p.packed : p.total);
		g_free(r->test_summary);
		r->test_summary = g_strdup_printf("%s: %u files, %s, packed %s", t->name,
						  p.files, a, b);
		ar_progress_clear(&p);
		g_free(a);
		g_free(b);
	}
	note_problems(r, t, res);
	r->index++;
	if (res != AR_RESULT_CANCELLED && r->index < r->tasks->len) {
		start_task(r);
		return G_SOURCE_REMOVE;
	}
	r->task = t;
	if (r->worst == AR_RESULT_CANCELLED ||
	    (r->worst == AR_RESULT_OK && (t->kind != TASK_TEST || r->quiet)))
		finish(r);
	else
		show_report(r);
	return G_SOURCE_REMOVE;
}

static void start_task(ArRun *r)
{
	Task *t = g_ptr_array_index(r->tasks, r->index);
	char *title;

	r->task = t;
	r->shown_fraction = 0;
	r->active_us = 0;
	r->last_us = g_get_monotonic_time();
	r->ticks = 0;
	if (r->tasks->len > 1)
		title = g_strdup_printf("%s %s (%u of %u)", verb(t->kind), t->name,
					r->index + 1, r->tasks->len);
	else
		title = g_strdup_printf("%s %s", verb(t->kind), t->name);
	gtk_label_set_text(GTK_LABEL(r->title), title);
	gtk_label_set_text(GTK_LABEL(r->subtitle), t->where);
	gtk_image_set_from_icon_name(GTK_IMAGE(r->icon),
				     t->kind == TASK_CREATE ? "likeos-compress" :
				     t->kind == TASK_EXTRACT ? "likeos-extract" :
							       AR_APP_ICON,
				     GTK_ICON_SIZE_DIALOG);
	gtk_image_set_pixel_size(GTK_IMAGE(r->icon), 40);
	g_free(title);
	gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(r->bar), 0);
	set_title(r, 0);
	if (r->background)
		ar_job_set_background(t->job, TRUE);
	if (r->paused)
		ar_job_set_paused(t->job, TRUE);
	ar_job_start(t->job);
}

void ar_run_start(ArRun *r, ArRunDone done, gpointer data)
{
	r->done = done;
	r->data = data;
	ar_ui_hold();
	if (!r->tasks->len) {
		finish(r);
		return;
	}
	build(r);
	r->tick = g_timeout_add(TICK_MS, tick, r);
	start_task(r);
	if (r->quiet)
		r->quiet_timer = g_timeout_add(QUIET_DELAY_MS, quiet_elapsed, r);
	else
		show(r);
}

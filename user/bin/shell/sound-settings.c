// LikeOS -- likeos-sound-settings, the Sound settings window.
//
// Everything about sound a user can see or set, on one page.  Output: where
// it goes (the speaker, headphones, a monitor), how loud, and a test sound
// that plays on the left, on the right and on both sides.  Microphone: which
// one records, its volume and boost, a meter that shows what it picks up
// while the window is open, and a test that records a sample, says how loud
// it was and plays it back.
//
// It is a client of the audio service, audiod, through libaudio, on three
// kinds of threads beside the main loop, so that nothing here ever waits for
// a sound card:
//
//   * one control thread, with the control connection: it applies the
//     changes the window asks for (of a slider being dragged only the latest
//     value), reads the state again after each and after every notification,
//     and hands the result to the main loop.  Without a service it tries
//     again after one second, then two, four ... up to sixteen;
//   * one recording thread: while the window can be seen it reads the
//     microphone for the meter and keeps the sample during the test;
//   * one thread per sound that is played.
//
// The microphone's settings and the test take the right to record: root and
// the members of the group audio.  Anyone else sees the state and why it
// cannot be changed.
//
// Opened from the Settings window's Sound card.
//
// Copyright (C) 2026 The LikeOS Project

#include <audio/audio.h>
#include <errno.h>
#include <fcntl.h>
#include <glib-unix.h>
#include <gtk/gtk.h>
#include <math.h>
#include <poll.h>
#include <string.h>
#include <sys/audio.h>
#include <unistd.h>

#define TITLE "Sound settings"
#define RETRY_MIN_MS 1000
#define RETRY_MAX_MS 16000

#define REC_RATE 48000
#define SAMPLE_MAX_S 30 /* the longest microphone test */
/* What was just said when the test is stopped is still on its way from the
 * host of a virtual machine. */
#define REC_TAIL_MS 500
#define METER_MS 50
#define METER_FLOOR_DB 60.0 /* the meter's left end below full scale */
#define CONTROL_WIDTH 300 /* the column at the right of the rows */
#define FIRST_LOOK_MS 700 /* the window waits this long for the service */
#define SETTLE_US 500000 /* a slider keeps the user's value this long */

/* ---- shared with the control thread ------------------------------------------ */

enum {
	REQ_VOLUME = 1 << 0,
	REQ_MUTE = 1 << 1,
	REQ_OUTPUT = 1 << 2,
	REQ_CARD = 1 << 3,
	REQ_MIC_VOLUME = 1 << 4,
	REQ_MIC_BOOST = 1 << 5,
	REQ_MIC_MUTE = 1 << 6,
	REQ_INPUT = 1 << 7,
	REQ_TICK = 1 << 8, /* the short sound at a new volume */
	REQ_QUIT = 1 << 9,
};

struct request {
	guint what;
	uint32_t left, right, mic_volume, mic_boost, card;
	int mute, mic_mute;
	uint32_t out_mode, out_id, in_mode, in_id;
};

/* What one look at the service found. */
struct snapshot {
	int err; /* 0, or why the service could not be asked */
	struct aud_server_info info;
	uint32_t left, right;
	int mute;
	struct aud_outputs out;
	struct aud_cards cards;
	gboolean have_mic;
	struct aud_capture_info cap;
	struct aud_capture_controls mic;
	struct aud_outputs in;
};

struct failure {
	const char *what;
	int err;
	gboolean mic;
};

/* A sound being played. */
struct play {
	int16_t *pcm;
	size_t frames;
	uint32_t channels;
	gint cancel, done_ms, err;
};

static struct {
	GMutex lock;
	struct request req;
	int wake[2];
} ctl;

static struct {
	GMutex lock;
	GCond cond;
	gboolean want, quit;
	gboolean keep; /* the test is running: keep what is recorded */
	int16_t *sample;
	size_t frames;
	int peak; /* the loudest since the meter last looked, 0..32768 */
	int sample_peak;
} rec;

static struct {
	GtkWidget *win, *banner, *status;
	GtkWidget *out_combo, *out_detail, *card_row, *card_combo, *card_detail;
	GtkWidget *vol, *vol_label, *vol_mute;
	GtkWidget *test_button, *test_detail;
	GtkWidget *mic_none, *mic_rows[6];
	GtkWidget *in_combo, *in_detail;
	GtkWidget *mic, *mic_label, *mic_mute;
	GtkWidget *boost, *boost_label;
	GtkWidget *meter, *meter_label, *meter_detail;
	GtkWidget *rec_button, *rec_detail;
	GtkWidget *sample_detail, *play_button;
	GtkSizeGroup *controls, *glyphs;
	gboolean shown, sized; /* the window is there, and as high as its page */
	gboolean updating; /* the code, not the user, is setting widgets */
	gint64 vol_at, mic_at, boost_at; /* when the user moved the slider */
	guint settle_timer;
	struct snapshot *snap;
	char *sig_out, *sig_in, *sig_cards; /* what the combos list */
	int mic_err; /* why the microphone cannot be read, or 0 */
	gboolean no_right; /* the user may not record */
	double level; /* what the meter shows, 0..1 */
	GThread *ctl_thread, *rec_thread;
	struct play *playing;
	GtkWidget *play_owner; /* the button that started it */
	gint64 rec_started;
	gboolean recording;
	guint rec_tail; /* stopped, and waiting for the last words */
} S;

/* ---- the control thread ------------------------------------------------------- */

static void show(void);
static void present(void);
static void set_status(const char *text, gboolean error);

static gboolean snapshot_arrived(gpointer data)
{
	g_free(S.snap);
	S.snap = data;
	show();
	present();
	return G_SOURCE_REMOVE;
}

static const char *err_text(int err)
{
	switch (err) {
	case -ECONNREFUSED:
	case -ENOENT:
		return "The audio service is not running.";
	case -ETIMEDOUT:
		return "The audio service did not answer.";
	default:
		return la_strerror(err);
	}
}

static gboolean failure_arrived(gpointer data)
{
	struct failure *f = data;
	char *t;

	if (f->err == 0) {
		set_status("", FALSE);
	} else {
		if (f->err == -EPERM || f->err == -EACCES)
			t = g_strdup_printf(
				"%s could not be changed: %s.", f->what,
				f->mic ? "only root and members of the group "
					 "audio may"
				       : "only root may");
		else
			t = g_strdup_printf("%s could not be changed: %s",
					    f->what, err_text(f->err));
		set_status(t, TRUE);
		g_free(t);
	}
	g_free(f);
	return G_SOURCE_REMOVE;
}

static void tell(const char *what, int err, gboolean mic)
{
	struct failure *f = g_new(struct failure, 1);

	f->what = what;
	f->err = err < 0 ? err : 0;
	f->mic = mic;
	g_idle_add(failure_arrived, f);
}

/* Is the connection of no use any more? */
static gboolean is_dead(int err)
{
	return err == -EPIPE || err == -ECONNRESET || err == -EBADF ||
	       err == -EPROTO || err == -ENOTCONN || err == -ENOTSUP;
}

static struct request take_requests(void)
{
	struct request q;
	char buf[64];

	g_mutex_lock(&ctl.lock);
	while (read(ctl.wake[0], buf, sizeof(buf)) > 0)
		;
	q = ctl.req;
	ctl.req.what &= REQ_QUIT;
	g_mutex_unlock(&ctl.lock);
	return q;
}

static int apply(la_ctl *c, const struct request *q)
{
	int r, dead = 0;

#define DO(bit, name, mic, call)                                               \
	if (!dead && (q->what & (bit))) {                                      \
		r = (call);                                                    \
		tell(name, r, mic);                                            \
		dead = is_dead(r);                                             \
	}
	DO(REQ_CARD, "The sound card", FALSE, la_set_card(c, q->card));
	DO(REQ_OUTPUT, "The output", FALSE,
	   la_set_output(c, q->out_mode, q->out_id));
	DO(REQ_VOLUME, "The volume", FALSE,
	   la_set_volume_master(c, q->left, q->right));
	DO(REQ_MUTE, "The mute", FALSE, la_set_mute_master(c, q->mute));
	DO(REQ_INPUT, "The microphone", TRUE,
	   la_set_input(c, q->in_mode, q->in_id));
	DO(REQ_MIC_VOLUME, "The microphone volume", TRUE,
	   la_set_capture_volume(c, q->mic_volume));
	DO(REQ_MIC_BOOST, "The microphone boost", TRUE,
	   la_set_mic_boost(c, q->mic_boost));
	DO(REQ_MIC_MUTE, "The microphone mute", TRUE,
	   la_set_capture_mute(c, q->mic_mute));
#undef DO
	if (!dead && (q->what & REQ_TICK))
		(void)la_play_event(c, "volume", 100, 0);
	return dead ? -EPIPE : 0;
}

static int look(la_ctl *c)
{
	struct snapshot *s = g_new0(struct snapshot, 1);
	int r;

	if ((r = la_get_server_info(c, &s->info)) < 0 ||
	    (r = la_get_volume(c, &s->left, &s->right)) < 0 ||
	    (r = la_get_mute(c, &s->mute)) < 0 ||
	    (r = la_get_outputs(c, &s->out)) < 0 ||
	    (r = la_get_cards(c, &s->cards)) < 0) {
		g_free(s);
		return r;
	}
	s->out.count = MIN(s->out.count, AUD_MAX_OUTPUTS);
	s->cards.count = MIN(s->cards.count, AUD_MAX_CARDS);
	if (la_get_capture_info(c, &s->cap) == 0 && s->cap.present &&
	    la_get_capture_controls(c, &s->mic) == 0 &&
	    la_get_inputs(c, &s->in) == 0) {
		s->have_mic = TRUE;
		s->in.count = MIN(s->in.count, AUD_MAX_OUTPUTS);
	}
	g_idle_add(snapshot_arrived, s);
	return 0;
}

static void wait_ms(int fd, int ms)
{
	struct pollfd p[2] = { { ctl.wake[0], POLLIN, 0 }, { fd, POLLIN, 0 } };

	(void)poll(p, fd >= 0 ? 2 : 1, ms);
}

static gpointer ctl_main(gpointer data)
{
	la_ctl *c = NULL;
	int retry = RETRY_MIN_MS, err = 0;

	(void)data;
	for (;;) {
		struct request q = take_requests();
		struct aud_notify n;
		gboolean changed = q.what != 0;

		if (q.what & REQ_QUIT) {
			if (c)
				(void)apply(c, &q);
			break;
		}
		if (!c) {
			c = la_ctl_open("Sound settings", &err);
			if (c)
				err = la_subscribe(c, AUD_SUB_VOLUME |
							      AUD_SUB_OUTPUTS |
							      AUD_SUB_CARDS |
							      AUD_SUB_CAPTURE);
			if (c && err >= 0)
				err = look(c);
			if (!c || err < 0) {
				struct snapshot *s = g_new0(struct snapshot, 1);

				s->err = err < 0 ? err : -EIO;
				g_idle_add(snapshot_arrived, s);
				la_ctl_close(c);
				c = NULL;
				wait_ms(-1, retry);
				retry = MIN(retry * 2, RETRY_MAX_MS);
				continue;
			}
			retry = RETRY_MIN_MS;
		}
		err = apply(c, &q);
		while (err >= 0 && (err = la_next_notify(c, &n)) > 0)
			changed = TRUE;
		if (err >= 0 && changed)
			err = look(c);
		if (err < 0 && err != -EINTR && err != -EAGAIN) {
			la_ctl_close(c);
			c = NULL;
			continue;
		}
		/* what came in while the answers were read is already here */
		if (la_next_notify(c, &n) > 0) {
			look(c);
			continue;
		}
		wait_ms(la_ctl_fd(c), -1);
	}
	la_ctl_close(c);
	return NULL;
}

static void ask(const struct request *r)
{
	struct request *q = &ctl.req;

	g_mutex_lock(&ctl.lock);
	if (r->what & REQ_VOLUME) {
		q->left = r->left;
		q->right = r->right;
	}
	if (r->what & REQ_MUTE)
		q->mute = r->mute;
	if (r->what & REQ_OUTPUT) {
		q->out_mode = r->out_mode;
		q->out_id = r->out_id;
	}
	if (r->what & REQ_CARD)
		q->card = r->card;
	if (r->what & REQ_MIC_VOLUME)
		q->mic_volume = r->mic_volume;
	if (r->what & REQ_MIC_BOOST)
		q->mic_boost = r->mic_boost;
	if (r->what & REQ_MIC_MUTE)
		q->mic_mute = r->mic_mute;
	if (r->what & REQ_INPUT) {
		q->in_mode = r->in_mode;
		q->in_id = r->in_id;
	}
	q->what |= r->what;
	if (write(ctl.wake[1], "", 1) < 0) {
		/* full: it is awake already */
	}
	g_mutex_unlock(&ctl.lock);
}

/* ---- the recording thread ------------------------------------------------------- */

static gboolean mic_err_arrived(gpointer data)
{
	S.mic_err = GPOINTER_TO_INT(data);
	if (S.mic_err == -EACCES || S.mic_err == -EPERM)
		S.no_right = TRUE;
	else if (S.mic_err == 0)
		S.no_right = FALSE;
	show();
	return G_SOURCE_REMOVE;
}

static void rec_take(const int16_t *pcm, size_t n)
{
	int peak = 0;

	for (size_t i = 0; i < n; i++)
		peak = MAX(peak, ABS((int)pcm[i]));
	g_mutex_lock(&rec.lock);
	rec.peak = MAX(rec.peak, peak);
	if (rec.keep) {
		size_t room = (size_t)REC_RATE * SAMPLE_MAX_S - rec.frames;

		n = MIN(n, room);
		memcpy(rec.sample + rec.frames, pcm, n * sizeof(*pcm));
		rec.frames += n;
		rec.sample_peak = MAX(rec.sample_peak, peak);
	}
	g_mutex_unlock(&rec.lock);
}

/* Record until nobody wants it any more; 0, or why it ended. */
static int rec_run(int *told)
{
	la_format f = { AUD_FMT_S16_LE, REC_RATE, 1 };
	la_capture_options o = { .flags = LA_OPT_NONBLOCK,
				 .app_name = "Sound settings",
				 .stream_name = "Microphone level" };
	int err = 0;
	la_capture *c = la_capture_open(&f, &o, &err);
	int16_t buf[REC_RATE / 50];

	if (!c)
		return err < 0 ? err : -EIO;
	err = la_capture_start(c);
	while (err >= 0) {
		struct pollfd p = { la_capture_fd(c), POLLIN, 0 };
		gboolean go;
		ssize_t n;

		g_mutex_lock(&rec.lock);
		go = rec.want && !rec.quit;
		g_mutex_unlock(&rec.lock);
		if (!go)
			break;
		(void)poll(&p, 1, 200);
		err = la_capture_process(c);
		while (err >= 0 && (n = la_capture_read(c, buf, sizeof(buf),
							NULL)) != 0) {
			if (n < 0) {
				err = n == -EAGAIN || n == -EINTR ? 0 : (int)n;
				break;
			}
			rec_take(buf, (size_t)n / sizeof(*buf));
			if (*told) {
				*told = 0;
				g_idle_add(mic_err_arrived, NULL);
			}
		}
	}
	la_capture_close(c);
	return err < 0 ? err : 0;
}

static gpointer rec_main(gpointer data)
{
	int told = 1; /* the error the window shows; 1: nothing said yet */

	(void)data;
	g_mutex_lock(&rec.lock);
	while (!rec.quit) {
		int err;

		if (!rec.want) {
			g_cond_wait(&rec.cond, &rec.lock);
			continue;
		}
		g_mutex_unlock(&rec.lock);
		err = rec_run(&told);
		if (err < 0 && err != told) {
			told = err;
			g_idle_add(mic_err_arrived, GINT_TO_POINTER(err));
		}
		g_mutex_lock(&rec.lock);
		if (err < 0 && !rec.quit)
			g_cond_wait_until(&rec.cond, &rec.lock,
					  g_get_monotonic_time() +
						  2 * G_TIME_SPAN_SECOND);
	}
	g_mutex_unlock(&rec.lock);
	return NULL;
}

static void rec_want(gboolean on)
{
	g_mutex_lock(&rec.lock);
	rec.want = on;
	g_cond_signal(&rec.cond);
	g_mutex_unlock(&rec.lock);
}

/* ---- playing ----------------------------------------------------------------------- */

static void play_free(struct play *p)
{
	g_free(p->pcm);
	g_free(p);
}

static void play_ended(struct play *p);

static gboolean play_finished(gpointer data)
{
	play_ended(data);
	return G_SOURCE_REMOVE;
}

static gpointer play_main(gpointer data)
{
	struct play *p = data;
	la_format f = { AUD_FMT_S16_LE, REC_RATE, p->channels };
	la_stream_options o = { .role = AUD_ROLE_OTHER,
				.flags = LA_OPT_NONBLOCK,
				.app_name = "Sound settings",
				.stream_name = "Sound test" };
	const char *at = (const char *)p->pcm;
	size_t left = p->frames * p->channels * sizeof(int16_t);
	int err = 0;
	la_stream *s = la_open(&f, &o, &err);

	while (s && !g_atomic_int_get(&p->cancel)) {
		struct pollfd fd = { la_fd(s), POLLIN, 0 };
		uint64_t played = 0;

		if (left) {
			ssize_t n = la_write(s, at, left);

			if (n < 0 && n != -EAGAIN && n != -EINTR) {
				err = (int)n;
				break;
			}
			if (n > 0) {
				at += n;
				left -= (size_t)n;
			}
		}
		err = la_latency(s, NULL, &played);
		if (err < 0)
			break;
		g_atomic_int_set(&p->done_ms,
				 (int)(played * 1000 / REC_RATE));
		if (!left && played >= p->frames)
			break;
		if (!left && la_drain(s) >= 0)
			break;
		(void)poll(&fd, 1, 20);
		if ((err = la_process(s)) < 0)
			break;
	}
	if (s) {
		if (g_atomic_int_get(&p->cancel))
			(void)la_flush(s);
		la_close(s);
	}
	g_atomic_int_set(&p->err, err < 0 ? err : 0);
	g_idle_add(play_finished, p);
	return NULL;
}

/* A soft bell: a tone and two overtones that die away. */
static void bell(int16_t *pcm, size_t total, double at_s, double hz,
		 double left, double right)
{
	size_t from = (size_t)(at_s * REC_RATE);

	for (size_t i = 0; from + i < total; i++) {
		double t = (double)i / REC_RATE;
		double env = exp(-t * 4.2) * (1.0 - exp(-t * 400.0));
		double end = (double)(total - from - i) / (0.05 * REC_RATE);
		double v = sin(2 * G_PI * hz * t) +
			   0.35 * exp(-t * 3) * sin(4 * G_PI * hz * t) +
			   0.12 * exp(-t * 8) * sin(6 * G_PI * hz * t);

		v *= env * MIN(end, 1.0) * 7600.0;
		pcm[2 * (from + i)] = (int16_t)CLAMP(
			pcm[2 * (from + i)] + v * left, -32767, 32767);
		pcm[2 * (from + i) + 1] = (int16_t)CLAMP(
			pcm[2 * (from + i) + 1] + v * right, -32767, 32767);
	}
}

#define TEST_LEFT_MS 0
#define TEST_RIGHT_MS 1100
#define TEST_BOTH_MS 2200
#define TEST_END_MS 4200

static struct play *test_sound(void)
{
	struct play *p = g_new0(struct play, 1);

	p->channels = 2;
	p->frames = (size_t)REC_RATE * TEST_END_MS / 1000;
	p->pcm = g_new0(int16_t, p->frames * 2);
	bell(p->pcm, p->frames, 0.00, 523.25, 1, 0);
	bell(p->pcm, p->frames, 0.28, 659.26, 1, 0);
	bell(p->pcm, p->frames, 1.10, 783.99, 0, 1);
	bell(p->pcm, p->frames, 1.38, 987.77, 0, 1);
	bell(p->pcm, p->frames, 2.20, 523.25, 0.7, 0.7);
	bell(p->pcm, p->frames, 2.34, 659.26, 0.7, 0.7);
	bell(p->pcm, p->frames, 2.48, 783.99, 0.7, 0.7);
	bell(p->pcm, p->frames, 2.62, 1046.50, 0.7, 0.7);
	return p;
}

/* ---- widgets ------------------------------------------------------------------------- */

static void add_class(GtkWidget *w, const char *cls)
{
	gtk_style_context_add_class(gtk_widget_get_style_context(w), cls);
}

static void set_class(GtkWidget *w, const char *cls, gboolean on)
{
	GtkStyleContext *c = gtk_widget_get_style_context(w);

	if (on)
		gtk_style_context_add_class(c, cls);
	else
		gtk_style_context_remove_class(c, cls);
}

static GtkWidget *label_new(const char *text, const char *cls)
{
	GtkWidget *l = gtk_label_new(text);

	gtk_label_set_xalign(GTK_LABEL(l), 0);
	if (cls)
		add_class(l, cls);
	return l;
}

static void set_text(GtkWidget *label, const char *text)
{
	if (g_strcmp0(gtk_label_get_text(GTK_LABEL(label)), text) != 0)
		gtk_label_set_text(GTK_LABEL(label), text);
}

static void set_status(const char *text, gboolean error)
{
	set_text(S.status, text);
	set_class(S.status, "st-status-error", error);
}

static void set_icon(GtkWidget *button, const char *icon, const char *tip)
{
	GtkWidget *im = gtk_button_get_image(GTK_BUTTON(button));

	gtk_image_set_from_icon_name(GTK_IMAGE(im), icon, GTK_ICON_SIZE_MENU);
	gtk_widget_set_tooltip_text(button, tip);
	atk_object_set_name(gtk_widget_get_accessible(button), tip);
}

/* ---- playing: the buttons -------------------------------------------------------------- */

static void test_stage(int ms)
{
	set_text(S.test_detail,
		 ms < 0		      ? "On the left, the right and both sides"
		 : ms < TEST_RIGHT_MS ? "Playing on the left\xe2\x80\xa6"
		 : ms < TEST_BOTH_MS  ? "Playing on the right\xe2\x80\xa6"
				      : "Playing on both sides\xe2\x80\xa6");
}

static void sample_stage(int ms)
{
	double len = (double)rec.frames / REC_RATE;
	double peak = 20 * log10(MAX(rec.sample_peak, 1) / 32768.0);
	const char *advice;
	char *t;

	if (!rec.frames) {
		set_text(S.sample_detail, "Nothing recorded yet");
		return;
	}
	if (ms >= 0) {
		t = g_strdup_printf("Playing %d of %d seconds\xe2\x80\xa6",
				    MIN(ms / 1000 + 1, (int)ceil(len)),
				    (int)ceil(len));
	} else {
		if (rec.sample_peak == 0)
			advice = S.snap && S.snap->mic.mute
					 ? "silent: the microphone is muted"
					 : "silent: nothing was picked up";
		else if (peak < -36)
			advice = "very quiet: raise the volume or the boost";
		else if (peak > -0.5)
			advice = "too loud: lower the boost or the volume";
		else
			advice = "a good level";
		t = g_strdup_printf("%.0f seconds, %s", MAX(len, 1.0), advice);
	}
	set_text(S.sample_detail, t);
	g_free(t);
}

static void play_ended(struct play *p)
{
	GtkWidget *owner = S.playing == p ? S.play_owner : NULL;

	if (S.playing == p) {
		S.playing = NULL;
		S.play_owner = NULL;
	}
	if (p->err && !p->cancel) {
		char *t = g_strdup_printf("The sound could not be played: %s",
					  err_text(p->err));

		set_status(t, TRUE);
		g_free(t);
	}
	play_free(p);
	if (!owner)
		return;
	if (owner == S.test_button) {
		gtk_button_set_label(GTK_BUTTON(owner), "_Test");
		test_stage(-1);
	} else {
		gtk_button_set_label(GTK_BUTTON(owner), "_Play back");
		sample_stage(-1);
	}
	show();
}

/* The one that plays is told to stop, and its button is free at once. */
static void play_stop(void)
{
	struct play *p = S.playing;
	GtkWidget *owner = S.play_owner;

	if (!p)
		return;
	g_atomic_int_set(&p->cancel, 1);
	S.playing = NULL;
	S.play_owner = NULL;
	if (owner == S.test_button) {
		gtk_button_set_label(GTK_BUTTON(owner), "_Test");
		test_stage(-1);
	} else {
		gtk_button_set_label(GTK_BUTTON(owner), "_Play back");
		sample_stage(-1);
	}
}

static void play_start(struct play *p, GtkWidget *owner)
{
	play_stop();
	S.playing = p;
	S.play_owner = owner;
	gtk_button_set_label(GTK_BUTTON(owner), "_Stop");
	set_status(S.snap && S.snap->mute ? "The output is muted." : "", FALSE);
	g_thread_unref(g_thread_new("play", play_main, p));
}

static void on_test(GtkButton *b, gpointer data)
{
	(void)data;
	if (S.play_owner == GTK_WIDGET(b)) {
		play_stop();
		return;
	}
	play_start(test_sound(), GTK_WIDGET(b));
	test_stage(0);
}

static void on_play_back(GtkButton *b, gpointer data)
{
	struct play *p;

	(void)data;
	if (S.play_owner == GTK_WIDGET(b)) {
		play_stop();
		return;
	}
	if (S.recording || !rec.frames)
		return;
	p = g_new0(struct play, 1);
	p->channels = 1;
	p->frames = rec.frames;
	p->pcm = g_memdup2(rec.sample, rec.frames * sizeof(*rec.sample));
	play_start(p, GTK_WIDGET(b));
	sample_stage(0);
}

/* ---- the microphone test ------------------------------------------------------------------ */

static void rec_stop(void)
{
	if (!S.recording)
		return;
	if (S.rec_tail)
		g_source_remove(S.rec_tail);
	S.rec_tail = 0;
	S.recording = FALSE;
	g_mutex_lock(&rec.lock);
	rec.keep = FALSE;
	g_mutex_unlock(&rec.lock);
	gtk_button_set_label(GTK_BUTTON(S.rec_button), "St_art test");
	set_text(S.rec_detail, "Speak for a few seconds, then play it back");
	sample_stage(-1);
	show();
}

static gboolean rec_tail_over(gpointer data)
{
	(void)data;
	S.rec_tail = 0;
	rec_stop();
	return G_SOURCE_REMOVE;
}

static void on_record(GtkButton *b, gpointer data)
{
	(void)data;
	if (S.rec_tail)
		return;
	if (S.recording) {
		if (S.snap && S.snap->cap.flags & AUD_CAPTURE_INFO_EMULATED) {
			S.rec_tail = g_timeout_add(REC_TAIL_MS, rec_tail_over,
						   NULL);
			show();
		} else {
			rec_stop();
		}
		return;
	}
	play_stop();
	set_status("", FALSE);
	g_mutex_lock(&rec.lock);
	if (!rec.sample)
		rec.sample = g_new(int16_t, (size_t)REC_RATE * SAMPLE_MAX_S);
	rec.frames = 0;
	rec.sample_peak = 0;
	rec.keep = TRUE;
	g_mutex_unlock(&rec.lock);
	S.recording = TRUE;
	S.rec_started = g_get_monotonic_time();
	gtk_button_set_label(GTK_BUTTON(b), "_Stop test");
	show();
}

/* The meter, the running test and the sound that plays. */
static gboolean on_meter(gpointer data)
{
	double want;
	size_t frames;
	int peak;
	char *t;

	(void)data;
	g_mutex_lock(&rec.lock);
	peak = rec.peak;
	rec.peak = 0;
	frames = rec.frames;
	g_mutex_unlock(&rec.lock);

	want = peak ? 1.0 + 20 * log10(peak / 32768.0) / METER_FLOOR_DB : 0;
	want = CLAMP(want, 0, 1);
	/* up at once, down gently */
	S.level = MAX(want, S.level - 0.035);
	if (S.level < 0.005)
		S.level = 0;
	if (fabs(gtk_level_bar_get_value(GTK_LEVEL_BAR(S.meter)) - S.level) >
	    0.002)
		gtk_level_bar_set_value(GTK_LEVEL_BAR(S.meter), S.level);
	t = g_strdup_printf("%d %%", (int)lrint(S.level * 100));
	set_text(S.meter_label, t);
	g_free(t);

	if (S.recording) {
		int s = (int)(frames / REC_RATE);

		if (frames >= (size_t)REC_RATE * SAMPLE_MAX_S) {
			rec_stop();
		} else if (!S.rec_tail) {
			t = g_strdup_printf("Recording, %d second%s\xe2\x80\xa6 "
					    "Speak now",
					    s, s == 1 ? "" : "s");
			set_text(S.rec_detail, t);
			g_free(t);
		}
	}
	if (S.playing) {
		int ms = g_atomic_int_get(&S.playing->done_ms);

		if (S.play_owner == S.test_button)
			test_stage(ms);
		else
			sample_stage(ms);
	}
	return G_SOURCE_CONTINUE;
}

/* ---- showing the state ------------------------------------------------------------------------ */

static char *fixed_text(const char *s, size_t max)
{
	char *raw = g_strndup(s, max), *ok = g_utf8_make_valid(raw, -1);

	g_free(raw);
	return ok;
}

static const char *channels_text(uint32_t n)
{
	return n == 1 ? "mono" : n == 2 ? "stereo" : "multichannel";
}

/* "Realtek ALC295, 48 kHz stereo" */
static char *device_text(const char *name, size_t max, uint32_t rate,
			 uint32_t channels)
{
	char *n = fixed_text(name, max);
	char *t = g_strdup_printf(rate % 1000 ? "%s, %.1f kHz %s"
					      : "%s, %.0f kHz %s",
				  n, rate / 1000.0, channels_text(channels));

	g_free(n);
	return t;
}

static char *end_name(const struct aud_output *o)
{
	char *n = fixed_text(o->name, sizeof(o->name)), *t;

	if (o->monitor[0]) {
		char *m = fixed_text(o->monitor, sizeof(o->monitor));

		t = g_strdup_printf("%s (%s)", m, n);
		g_free(m);
		g_free(n);
		return t;
	}
	return n;
}

/* Fill a combo with the outputs or inputs: automatic with what it chose,
 * each of them -- monitors only while there is one -- and all at once.  An
 * entry's id is "auto", "all" or its number. */
static void show_ends(GtkWidget *combo, char **sig, const struct aud_outputs *o,
		      gboolean outputs)
{
	GtkComboBoxText *c = GTK_COMBO_BOX_TEXT(combo);
	GString *now = g_string_new(NULL);
	GPtrArray *add = g_ptr_array_new_with_free_func(g_free);
	const struct aud_output *act = NULL;
	char *name, *active;
	guint present = 0;

	for (uint32_t i = 0; i < o->count; i++) {
		if (o->out[i].active && !act)
			act = &o->out[i];
		present += o->out[i].present ? 1 : 0;
	}
	name = act ? end_name(act) : NULL;
	g_ptr_array_add(add, g_strdup("auto"));
	g_ptr_array_add(add, o->mode == AUDIO_OUTSEL_AUTO && name
				     ? g_strdup_printf("Automatic (%s)", name)
				     : g_strdup("Automatic"));
	g_free(name);
	for (uint32_t i = 0; i < o->count; i++) {
		const struct aud_output *x = &o->out[i];
		gboolean chosen = o->mode == AUDIO_OUTSEL_ID &&
				  o->selected == x->id;

		if (!x->present && !chosen &&
		    (x->type == AUDIO_OUT_HDMI || x->type == AUDIO_OUT_DP))
			continue;
		name = end_name(x);
		g_ptr_array_add(add, g_strdup_printf("%u", x->id));
		g_ptr_array_add(add, x->present
					     ? g_strdup(name)
					     : g_strdup_printf(
						       "%s, not connected",
						       name));
		g_free(name);
	}
	if (outputs && (present > 1 || o->mode == AUDIO_OUTSEL_ALL)) {
		g_ptr_array_add(add, g_strdup("all"));
		g_ptr_array_add(add, g_strdup("All outputs at once"));
	}
	for (guint i = 0; i < add->len; i++)
		g_string_append_printf(now, "%s\n", (char *)add->pdata[i]);
	if (g_strcmp0(now->str, *sig) != 0) {
		gtk_combo_box_text_remove_all(c);
		for (guint i = 0; i + 1 < add->len; i += 2)
			gtk_combo_box_text_append(c, add->pdata[i],
						  add->pdata[i + 1]);
		g_free(*sig);
		*sig = g_strdup(now->str);
	}
	active = o->mode == AUDIO_OUTSEL_ID    ? g_strdup_printf("%u", o->selected)
		 : o->mode == AUDIO_OUTSEL_ALL ? g_strdup("all")
					       : g_strdup("auto");
	gtk_combo_box_set_active_id(GTK_COMBO_BOX(combo), active);
	g_free(active);
	g_ptr_array_unref(add);
	g_string_free(now, TRUE);
}

static void show_cards(const struct snapshot *s)
{
	GtkComboBoxText *c = GTK_COMBO_BOX_TEXT(S.card_combo);
	GString *now = g_string_new(NULL);
	gboolean root = geteuid() == 0;

	gtk_widget_set_visible(S.card_row, s->cards.count > 1);
	for (uint32_t i = 0; i < s->cards.count; i++)
		g_string_append_printf(now, "%u %.64s\n", s->cards.card[i].index,
				       s->cards.card[i].name);
	if (g_strcmp0(now->str, S.sig_cards) != 0) {
		gtk_combo_box_text_remove_all(c);
		for (uint32_t i = 0; i < s->cards.count; i++) {
			const struct aud_card_entry *e = &s->cards.card[i];
			char *n = fixed_text(e->name, sizeof(e->name));
			char *id = g_strdup_printf("%u", e->index);

			gtk_combo_box_text_append(c, id, n);
			g_free(id);
			g_free(n);
		}
		g_free(S.sig_cards);
		S.sig_cards = g_strdup(now->str);
	}
	for (uint32_t i = 0; i < s->cards.count; i++)
		if (s->cards.card[i].in_use) {
			char *id = g_strdup_printf("%u", s->cards.card[i].index);

			gtk_combo_box_set_active_id(GTK_COMBO_BOX(S.card_combo),
						    id);
			g_free(id);
		}
	gtk_widget_set_sensitive(S.card_combo, root);
	set_text(S.card_detail, root ? "The card every program plays on" :
				       "Only root can choose the card");
	g_string_free(now, TRUE);
}

static gboolean settled(gpointer data)
{
	(void)data;
	S.settle_timer = 0;
	show();
	return G_SOURCE_REMOVE;
}

/* Set a slider to the service's value, unless the user has just moved it:
 * then once the change has had time to arrive. */
static void show_slider(GtkWidget *scale, gint64 moved_at, uint32_t v)
{
	if (moved_at && g_get_monotonic_time() - moved_at < SETTLE_US) {
		if (!S.settle_timer)
			S.settle_timer = g_timeout_add(SETTLE_US / 1000 + 50,
						       settled, NULL);
		return;
	}
	if ((uint32_t)lrint(gtk_range_get_value(GTK_RANGE(scale))) != v)
		gtk_range_set_value(GTK_RANGE(scale), v);
}

static void percent(GtkWidget *label, GtkWidget *scale)
{
	char *t = g_strdup_printf("%d %%", (int)lrint(gtk_range_get_value(
						   GTK_RANGE(scale))));

	set_text(label, t);
	g_free(t);
}

static void show_output(const struct snapshot *s, gboolean ok)
{
	uint32_t v = MAX(s->left, s->right);
	char *t;

	gtk_widget_set_sensitive(S.out_combo, ok);
	gtk_widget_set_sensitive(S.vol, ok);
	gtk_widget_set_sensitive(S.vol_mute, ok);
	gtk_widget_set_sensitive(S.test_button, ok && !S.recording);
	if (!ok) {
		set_text(S.out_detail, "Unavailable");
		gtk_widget_hide(S.card_row);
		return;
	}
	if (s->cards.count == 0) {
		set_text(S.out_detail, "No sound card was found");
	} else {
		t = device_text(s->info.card_name, sizeof(s->info.card_name),
				s->info.rate, s->info.channels);
		set_text(S.out_detail, t);
		g_free(t);
	}
	show_ends(S.out_combo, &S.sig_out, &s->out, TRUE);
	show_cards(s);
	show_slider(S.vol, S.vol_at, v);
	percent(S.vol_label, S.vol);
	set_class(S.vol, "st-muted", s->mute);
	set_icon(S.vol_mute,
		 s->mute || v == 0 ? "audio-volume-muted-symbolic"
		 : v < 34	   ? "audio-volume-low-symbolic"
		 : v < 67	   ? "audio-volume-medium-symbolic"
				   : "audio-volume-high-symbolic",
		 s->mute ? "Unmute the output" : "Mute the output");
}

static void show_mic(const struct snapshot *s, gboolean ok)
{
	gboolean mic = ok && s->have_mic;
	gboolean may = mic && !S.no_right;
	gboolean works = may && S.mic_err == 0;
	char *t;

	gtk_widget_set_visible(S.mic_none, !mic);
	set_text(S.mic_none, ok ? "No microphone was found." : "Unavailable");
	for (guint i = 0; i < G_N_ELEMENTS(S.mic_rows); i++)
		gtk_widget_set_visible(S.mic_rows[i], mic);
	if (!mic) {
		rec_stop();
		return;
	}
	gtk_widget_set_sensitive(S.in_combo, may && s->in.count > 1);
	gtk_widget_set_sensitive(S.mic, may);
	gtk_widget_set_sensitive(S.mic_mute, may);
	gtk_widget_set_sensitive(S.boost, may);
	gtk_widget_set_sensitive(S.rec_button,
				 (works || S.recording) && !S.rec_tail);
	gtk_widget_set_sensitive(S.play_button, !S.recording && rec.frames > 0);

	t = device_text(s->cap.card_name, sizeof(s->cap.card_name), s->cap.rate,
			s->cap.channels);
	set_text(S.in_detail, t);
	g_free(t);
	show_ends(S.in_combo, &S.sig_in, &s->in, FALSE);
	show_slider(S.mic, S.mic_at, s->mic.volume);
	percent(S.mic_label, S.mic);
	set_class(S.mic, "st-muted", s->mic.mute);
	set_icon(S.mic_mute,
		 s->mic.mute ? "likeos-mic-mute-symbolic" :
			       "likeos-mic-symbolic",
		 s->mic.mute ? "Unmute the microphone" : "Mute the microphone");
	show_slider(S.boost, S.boost_at, s->mic.boost);
	t = g_strdup_printf("+%.0f dB", s->mic.boost_db / 100.0);
	set_text(S.boost_label, t);
	g_free(t);

	if (S.no_right) {
		set_text(S.meter_detail, "Only who is logged in at this "
					 "computer can record");
	} else if (S.mic_err) {
		t = g_strdup_printf("The microphone cannot be read: %s",
				    err_text(S.mic_err));
		set_text(S.meter_detail, t);
		g_free(t);
	} else {
		set_text(S.meter_detail, s->mic.mute ?
						 "The microphone is muted" :
						 "What the microphone picks up "
						 "now");
	}
}

static void show(void)
{
	static const struct snapshot none;
	const struct snapshot *s = S.snap ? S.snap : &none;
	gboolean ok = S.snap && s->err == 0;

	if (S.snap && !ok)
		set_text(S.banner, err_text(s->err));
	gtk_widget_set_visible(S.banner, S.snap && !ok);
	S.updating = TRUE;
	show_output(s, ok);
	show_mic(s, ok);
	S.updating = FALSE;
}

/* ---- what the user changes ----------------------------------------------------------------------- */

static void on_volume(GtkRange *r, gpointer data)
{
	struct request q = { .what = REQ_VOLUME };
	uint32_t v = (uint32_t)lrint(gtk_range_get_value(r)), top;

	(void)data;
	percent(S.vol_label, GTK_WIDGET(r));
	if (S.updating || !S.snap)
		return;
	S.vol_at = g_get_monotonic_time();
	/* the balance between the sides stays */
	top = MAX(S.snap->left, S.snap->right);
	q.left = top ? (S.snap->left * v + top / 2) / top : v;
	q.right = top ? (S.snap->right * v + top / 2) / top : v;
	if (S.snap->mute && v > top)
		q.what |= REQ_MUTE; /* louder is meant to be heard */
	ask(&q);
}

/* The new volume can be heard once the slider is let go. */
static gboolean on_volume_released(GtkWidget *w, GdkEvent *ev, gpointer data)
{
	struct request q = { .what = REQ_TICK };

	(void)w;
	(void)ev;
	(void)data;
	if (!S.playing && !S.recording)
		ask(&q);
	return FALSE;
}

static void on_mute(GtkButton *b, gpointer data)
{
	struct request q = { .what = REQ_MUTE };

	(void)b;
	(void)data;
	if (!S.snap)
		return;
	q.mute = !S.snap->mute;
	ask(&q);
}

static void on_mic(GtkRange *r, gpointer data)
{
	struct request q = { .what = REQ_MIC_VOLUME };

	(void)data;
	percent(S.mic_label, GTK_WIDGET(r));
	if (S.updating)
		return;
	S.mic_at = g_get_monotonic_time();
	q.mic_volume = (uint32_t)lrint(gtk_range_get_value(r));
	ask(&q);
}

static void on_boost(GtkRange *r, gpointer data)
{
	struct request q = { .what = REQ_MIC_BOOST };

	(void)data;
	if (S.updating)
		return;
	S.boost_at = g_get_monotonic_time();
	q.mic_boost = (uint32_t)lrint(gtk_range_get_value(r));
	ask(&q);
}

static void on_mic_mute(GtkButton *b, gpointer data)
{
	struct request q = { .what = REQ_MIC_MUTE };

	(void)b;
	(void)data;
	if (!S.snap)
		return;
	q.mic_mute = !S.snap->mic.mute;
	ask(&q);
}

static void parse_end(GtkComboBox *c, uint32_t *mode, uint32_t *id)
{
	const char *a = gtk_combo_box_get_active_id(c);

	*id = 0;
	if (!strcmp(a, "auto")) {
		*mode = AUDIO_OUTSEL_AUTO;
	} else if (!strcmp(a, "all")) {
		*mode = AUDIO_OUTSEL_ALL;
	} else {
		*mode = AUDIO_OUTSEL_ID;
		*id = (uint32_t)g_ascii_strtoull(a, NULL, 10);
	}
}

static void on_output(GtkComboBox *c, gpointer data)
{
	struct request q = { .what = REQ_OUTPUT };

	(void)data;
	if (S.updating || !gtk_combo_box_get_active_id(c))
		return;
	parse_end(c, &q.out_mode, &q.out_id);
	ask(&q);
}

static void on_input(GtkComboBox *c, gpointer data)
{
	struct request q = { .what = REQ_INPUT };

	(void)data;
	if (S.updating || !gtk_combo_box_get_active_id(c))
		return;
	parse_end(c, &q.in_mode, &q.in_id);
	ask(&q);
}

static void on_card(GtkComboBox *c, gpointer data)
{
	struct request q = { .what = REQ_CARD };
	const char *id = gtk_combo_box_get_active_id(c);

	(void)data;
	if (S.updating || !id)
		return;
	q.card = (uint32_t)g_ascii_strtoull(id, NULL, 10);
	ask(&q);
}

/* Nobody looks at a window that is put away: the microphone is let go. */
static gboolean on_window_state(GtkWidget *w, GdkEventWindowState *ev,
				gpointer data)
{
	(void)w;
	(void)data;
	if (ev->changed_mask & GDK_WINDOW_STATE_ICONIFIED) {
		gboolean away = ev->new_window_state & GDK_WINDOW_STATE_ICONIFIED;

		if (away)
			rec_stop();
		rec_want(!away);
	}
	return FALSE;
}

/* ---- the window ----------------------------------------------------------------------------------------- */

static GtkWidget *section(GtkWidget *page, const char *title)
{
	GtkWidget *card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);

	gtk_box_pack_start(GTK_BOX(page), label_new(title, "st-heading"), FALSE,
			   FALSE, 0);
	add_class(card, "st-card");
	gtk_box_pack_start(GTK_BOX(page), card, FALSE, FALSE, 0);
	return card;
}

/* A row: a title over a line of detail, and at the right its control, in a
 * column all of them share. */
static GtkWidget *row_new(GtkWidget *card, const char *title,
			  const char *detail, GtkWidget **detail_out,
			  GtkWidget *control, GtkWidget *focus)
{
	GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 20);
	GtkWidget *col = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
	GtkWidget *t = gtk_label_new_with_mnemonic(title);
	GtkWidget *d = label_new(detail, "st-row-detail");

	gtk_label_set_xalign(GTK_LABEL(t), 0);
	add_class(t, "st-row-title");
	if (focus)
		gtk_label_set_mnemonic_widget(GTK_LABEL(t), focus);
	gtk_label_set_line_wrap(GTK_LABEL(d), TRUE);
	gtk_label_set_max_width_chars(GTK_LABEL(d), 34);
	if (detail_out)
		*detail_out = d;
	add_class(row, "st-row");
	add_class(row, "st-tall-row");
	gtk_box_pack_start(GTK_BOX(col), t, FALSE, FALSE, 0);
	gtk_box_pack_start(GTK_BOX(col), d, FALSE, FALSE, 0);
	gtk_widget_set_valign(col, GTK_ALIGN_CENTER);
	gtk_box_pack_start(GTK_BOX(row), col, TRUE, TRUE, 0);
	gtk_widget_set_valign(control, GTK_ALIGN_CENTER);
	gtk_widget_set_hexpand(control, FALSE);
	gtk_widget_set_size_request(control, CONTROL_WIDTH, -1);
	gtk_size_group_add_widget(S.controls, control);
	gtk_box_pack_end(GTK_BOX(row), control, FALSE, FALSE, 0);
	gtk_box_pack_start(GTK_BOX(card), row, FALSE, FALSE, 0);
	gtk_widget_show_all(row);
	gtk_widget_set_no_show_all(row, TRUE);
	return row;
}

static GtkWidget *combo_new(GCallback cb)
{
	GtkWidget *c = gtk_combo_box_text_new();
	GList *cells = gtk_cell_layout_get_cells(GTK_CELL_LAYOUT(c));

	/* a monitor's long name does not widen the column */
	for (GList *l = cells; l; l = l->next)
		g_object_set(l->data, "ellipsize", PANGO_ELLIPSIZE_END,
			     "width-chars", 24, NULL);
	g_list_free(cells);
	g_signal_connect(c, "changed", cb, NULL);
	return c;
}

/* The number at a slider's right end. */
static GtkWidget *value_new(void)
{
	GtkWidget *l = gtk_label_new("0 %");

	gtk_label_set_xalign(GTK_LABEL(l), 1);
	gtk_label_set_width_chars(GTK_LABEL(l), 6);
	/* only a label that may be shortened is aligned within its width */
	gtk_label_set_ellipsize(GTK_LABEL(l), PANGO_ELLIPSIZE_END);
	add_class(l, "st-value");
	return l;
}

/* [glyph] ----o------ 44 % */
static GtkWidget *slider_new(GtkWidget **scale, GtkWidget **value,
			     GtkWidget *left, GCallback cb)
{
	GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);

	*scale = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL, 0, 100,
					  1);
	gtk_scale_set_draw_value(GTK_SCALE(*scale), FALSE);
	gtk_range_set_increments(GTK_RANGE(*scale), 2, 10);
	gtk_widget_set_hexpand(*scale, TRUE);
	g_signal_connect(*scale, "value-changed", cb, NULL);
	*value = value_new();
	gtk_widget_set_valign(left, GTK_ALIGN_CENTER);
	gtk_size_group_add_widget(S.glyphs, left);
	gtk_box_pack_start(GTK_BOX(box), left, FALSE, FALSE, 0);
	gtk_box_pack_start(GTK_BOX(box), *scale, TRUE, TRUE, 0);
	gtk_box_pack_end(GTK_BOX(box), *value, FALSE, FALSE, 0);
	return box;
}

static GtkWidget *glyph_button(const char *icon, GCallback cb)
{
	GtkWidget *b = gtk_button_new();

	gtk_button_set_image(GTK_BUTTON(b), gtk_image_new_from_icon_name(
						    icon, GTK_ICON_SIZE_MENU));
	gtk_button_set_always_show_image(GTK_BUTTON(b), TRUE);
	gtk_button_set_relief(GTK_BUTTON(b), GTK_RELIEF_NONE);
	add_class(b, "st-icon-button");
	g_signal_connect(b, "clicked", cb, NULL);
	return b;
}

static GtkWidget *push_button(GtkWidget **b, const char *label, GCallback cb)
{
	GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);

	*b = gtk_button_new_with_mnemonic(label);
	gtk_widget_set_size_request(*b, 120, -1);
	g_signal_connect(*b, "clicked", cb, NULL);
	gtk_box_pack_end(GTK_BOX(box), *b, FALSE, FALSE, 0);
	return box;
}

static void build_output(GtkWidget *page)
{
	GtkWidget *card = section(page, "Output"), *w;

	S.out_combo = combo_new(G_CALLBACK(on_output));
	row_new(card, "Play sound throu_gh", "\xe2\x80\xa6", &S.out_detail,
		S.out_combo, S.out_combo);

	S.card_combo = combo_new(G_CALLBACK(on_card));
	S.card_row = row_new(card, "Sound car_d", "", &S.card_detail,
			     S.card_combo, S.card_combo);
	gtk_widget_hide(S.card_row);

	S.vol_mute = glyph_button("audio-volume-muted-symbolic",
				  G_CALLBACK(on_mute));
	w = slider_new(&S.vol, &S.vol_label, S.vol_mute, G_CALLBACK(on_volume));
	g_signal_connect(S.vol, "button-release-event",
			 G_CALLBACK(on_volume_released), NULL);
	row_new(card, "_Volume", "How loud every program plays", NULL, w, S.vol);

	w = push_button(&S.test_button, "_Test", G_CALLBACK(on_test));
	row_new(card, "Test sound", "", &S.test_detail, w, NULL);
	test_stage(-1);
}

static void build_mic(GtkWidget *page)
{
	GtkWidget *card = section(page, "Microphone"), *w, *gap;
	int n = 0;

	S.mic_none = label_new("", "st-row-detail");
	add_class(S.mic_none, "st-row");
	gtk_widget_set_no_show_all(S.mic_none, TRUE);
	gtk_box_pack_start(GTK_BOX(card), S.mic_none, FALSE, FALSE, 0);

	S.in_combo = combo_new(G_CALLBACK(on_input));
	S.mic_rows[n++] = row_new(card, "_Record with", "", &S.in_detail,
				  S.in_combo, S.in_combo);

	S.mic_mute = glyph_button("likeos-mic-symbolic", G_CALLBACK(on_mic_mute));
	w = slider_new(&S.mic, &S.mic_label, S.mic_mute, G_CALLBACK(on_mic));
	S.mic_rows[n++] = row_new(card, "_Microphone volume",
				  "How loud every program records", NULL, w,
				  S.mic);

	gap = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
	w = slider_new(&S.boost, &S.boost_label, gap, G_CALLBACK(on_boost));
	S.mic_rows[n++] = row_new(card, "Microphone _boost",
				  "For a quiet voice; noise gets louder too",
				  NULL, w, S.boost);

	/* the meter lies under the sliders' tracks */
	w = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
	gap = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
	gtk_size_group_add_widget(S.glyphs, gap);
	gtk_box_pack_start(GTK_BOX(w), gap, FALSE, FALSE, 0);
	S.meter = gtk_level_bar_new();
	gtk_widget_set_margin_start(S.meter, 10);
	gtk_widget_set_margin_end(S.meter, 10);
	add_class(S.meter, "st-meter");
	gtk_level_bar_remove_offset_value(GTK_LEVEL_BAR(S.meter),
					  GTK_LEVEL_BAR_OFFSET_LOW);
	gtk_level_bar_add_offset_value(GTK_LEVEL_BAR(S.meter),
				       GTK_LEVEL_BAR_OFFSET_HIGH, 0.97);
	gtk_level_bar_add_offset_value(GTK_LEVEL_BAR(S.meter),
				       GTK_LEVEL_BAR_OFFSET_FULL, 1.0);
	gtk_widget_set_valign(S.meter, GTK_ALIGN_CENTER);
	gtk_box_pack_start(GTK_BOX(w), S.meter, TRUE, TRUE, 0);
	S.meter_label = value_new();
	gtk_box_pack_end(GTK_BOX(w), S.meter_label, FALSE, FALSE, 0);
	S.mic_rows[n++] = row_new(card, "Input level", "", &S.meter_detail, w,
				  NULL);

	w = push_button(&S.rec_button, "St_art test", G_CALLBACK(on_record));
	S.mic_rows[n++] = row_new(card, "Microphone test",
				  "Speak for a few seconds, then play it back",
				  &S.rec_detail, w, NULL);

	w = push_button(&S.play_button, "_Play back", G_CALLBACK(on_play_back));
	S.mic_rows[n++] = row_new(card, "Recorded sample", "", &S.sample_detail,
				  w, NULL);
	sample_stage(-1);
}

/* The most the page may take of the screen's height. */
static int content_height_cap(void)
{
	GdkDisplay *d = gdk_display_get_default();
	GdkMonitor *m = gdk_display_get_primary_monitor(d);
	GdkRectangle wa;

	if (!m)
		m = gdk_display_get_monitor(d, 0);
	if (!m)
		return 600;
	gdk_monitor_get_workarea(m, &wa);
	return MAX(wa.height - 220, 260);
}

static void build_window(void)
{
	GtkWidget *outer = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	GtkWidget *header = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 16);
	GtkWidget *htext = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
	GtkWidget *scroll = gtk_scrolled_window_new(NULL, NULL);
	GtkWidget *page = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	GtkWidget *footer = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	GtkWidget *icon, *close;

	S.win = gtk_window_new(GTK_WINDOW_TOPLEVEL);
	gtk_window_set_title(GTK_WINDOW(S.win), TITLE);
	gtk_window_set_icon_name(GTK_WINDOW(S.win), "audio-speakers");
	gtk_window_set_position(GTK_WINDOW(S.win), GTK_WIN_POS_CENTER);
	gtk_window_set_default_size(GTK_WINDOW(S.win), 680, -1);
	add_class(S.win, "st-window");
	add_class(S.win, "st-sound");
	S.controls = gtk_size_group_new(GTK_SIZE_GROUP_HORIZONTAL);
	S.glyphs = gtk_size_group_new(GTK_SIZE_GROUP_HORIZONTAL);

	add_class(header, "st-header");
	icon = gtk_image_new_from_icon_name("audio-speakers",
					    GTK_ICON_SIZE_DIALOG);
	gtk_image_set_pixel_size(GTK_IMAGE(icon), 48);
	gtk_widget_set_valign(icon, GTK_ALIGN_CENTER);
	gtk_box_pack_start(GTK_BOX(header), icon, FALSE, FALSE, 0);
	gtk_box_pack_start(GTK_BOX(htext), label_new("Sound", "st-title"), FALSE,
			   FALSE, 0);
	gtk_box_pack_start(GTK_BOX(htext),
			   label_new("Speakers, headphones and the microphone",
				     "st-subtitle"),
			   FALSE, FALSE, 0);
	gtk_widget_set_valign(htext, GTK_ALIGN_CENTER);
	gtk_box_pack_start(GTK_BOX(header), htext, TRUE, TRUE, 0);
	gtk_box_pack_start(GTK_BOX(outer), header, FALSE, FALSE, 0);

	add_class(page, "st-page");
	S.banner = label_new("", "st-note");
	gtk_label_set_line_wrap(GTK_LABEL(S.banner), TRUE);
	gtk_widget_set_no_show_all(S.banner, TRUE);
	gtk_box_pack_start(GTK_BOX(page), S.banner, FALSE, FALSE, 0);
	build_output(page);
	build_mic(page);

	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll),
				       GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
	/* The whole page at once, where the screen is high enough. */
	gtk_scrolled_window_set_propagate_natural_height(
		GTK_SCROLLED_WINDOW(scroll), TRUE);
	gtk_scrolled_window_set_max_content_height(GTK_SCROLLED_WINDOW(scroll),
						   content_height_cap());
	gtk_container_add(GTK_CONTAINER(scroll), page);
	gtk_box_pack_start(GTK_BOX(outer), scroll, TRUE, TRUE, 0);

	add_class(footer, "st-footer");
	S.status = label_new("", "st-status");
	gtk_label_set_ellipsize(GTK_LABEL(S.status), PANGO_ELLIPSIZE_END);
	gtk_box_pack_start(GTK_BOX(footer), S.status, TRUE, TRUE, 0);
	close = gtk_button_new_with_mnemonic("_Close");
	add_class(close, "st-footer-button");
	g_signal_connect_swapped(close, "clicked",
				 G_CALLBACK(gtk_widget_destroy), S.win);
	gtk_box_pack_end(GTK_BOX(footer), close, FALSE, FALSE, 0);
	gtk_box_pack_start(GTK_BOX(outer), footer, FALSE, FALSE, 0);

	gtk_container_add(GTK_CONTAINER(S.win), outer);
	g_signal_connect(S.win, "window-state-event",
			 G_CALLBACK(on_window_state), NULL);
	g_signal_connect(S.win, "destroy", G_CALLBACK(gtk_main_quit), NULL);
}

/* Show the window once there is something in it, as high as its page; and
 * make it that high when a service that was not there has come. */
static void present(void)
{
	gboolean ok = S.snap && S.snap->err == 0;
	int w, h, x, y;

	if (!S.shown) {
		S.shown = TRUE;
		S.sized = ok;
		gtk_widget_show_all(S.win);
		gtk_window_set_focus(GTK_WINDOW(S.win), NULL);
	} else if (ok && !S.sized) {
		S.sized = TRUE;
		gtk_window_get_size(GTK_WINDOW(S.win), &w, NULL);
		gtk_widget_get_preferred_height_for_width(
			gtk_bin_get_child(GTK_BIN(S.win)), w, NULL, &h);
		gtk_window_resize(GTK_WINDOW(S.win), w, h);
		/* it grows downwards: up again, so that its foot is seen */
		gtk_window_get_position(GTK_WINDOW(S.win), &x, &y);
		gtk_window_move(GTK_WINDOW(S.win), x,
				CLAMP(content_height_cap() + 170 - h, 0, y));
	}
}

static gboolean present_anyway(gpointer data)
{
	(void)data;
	if (!S.shown)
		present();
	return G_SOURCE_REMOVE;
}

int main(int argc, char **argv)
{
	struct request quit = { .what = REQ_QUIT };
	GError *err = NULL;

	gtk_init(&argc, &argv);
	if (!g_unix_open_pipe(ctl.wake, FD_CLOEXEC, &err) ||
	    !g_unix_set_fd_nonblocking(ctl.wake[0], TRUE, &err) ||
	    !g_unix_set_fd_nonblocking(ctl.wake[1], TRUE, &err)) {
		g_printerr("likeos-sound-settings: %s\n", err->message);
		return 1;
	}
	build_window();
	show();

	S.ctl_thread = g_thread_new("control", ctl_main, NULL);
	S.rec_thread = g_thread_new("record", rec_main, NULL);
	rec_want(TRUE);
	g_timeout_add(METER_MS, on_meter, NULL);
	g_timeout_add(FIRST_LOOK_MS, present_anyway, NULL);
	gtk_main();

	/* The microphone is closed and the last change applied; a sound that
	 * still plays ends with the program. */
	g_mutex_lock(&rec.lock);
	rec.quit = TRUE;
	g_cond_signal(&rec.cond);
	g_mutex_unlock(&rec.lock);
	ask(&quit);
	g_thread_join(S.rec_thread);
	g_thread_join(S.ctl_thread);
	return 0;
}

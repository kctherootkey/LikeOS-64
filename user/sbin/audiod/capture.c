// audiod capture: the card's recording device and the capture streams that
// capture connections own.
//
// The device is opened only while at least one capture stream is running
// (so the microphone is not live behind anybody's back, and an idle
// machine takes no capture interrupts) and closed as soon as the last one
// stops.  It records at one format of its own -- the playback rate when the
// card can record at it, 16 bit, stereo where possible -- and every stream
// gets its own conversion to what its client asked for (struct cap_pipe).
//
// Reading is paced by a timer, one device period at a time, rather than by
// POLLIN: the ring holds several periods, and a node whose poll reports a
// single readable frame must not turn the loop into a spin.  Every read is
// preceded by an AUDIO_GETPOS, whose hardware position and timestamp give
// the time each recorded frame was captured; that time travels with the
// data (struct aud_capture_data) so clients can line the microphone up with
// what they play.
//
// Flow control is the other way round from playback: the service pushes.
// A client that does not keep up is never allowed to grow audiod: once more
// than its buffer is waiting in its reply queue, new data for it is dropped
// and counted (the position in the next message jumps by what was lost).
//
// When the device fails or disappears it is closed and looked for again
// every few seconds while streams still want to record; they simply get no
// data meanwhile.
//
// Copyright (C) 2026 The LikeOS Project

#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/audio.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include "audiod.h"

#define CAP_MAX_STREAMS 32
/* Frames the service reads in one go, as a multiple of the device period;
 * the ring itself holds CAP_PERIODS periods. */
#define CAP_PERIOD_MS 10
#define CAP_PERIODS 8
/* The card of a virtual machine hands over what its host recorded in steps,
 * of a tenth of a second and more, and a step that fills the ring looks like
 * none at all: a ring of many such steps. */
#define CAP_EMULATED_PERIOD_MS 20
#define CAP_EMULATED_PERIODS 32
#define CAP_EVENT_MS 500
#define CAP_LOGIN_MS 1000 /* between two looks whether a login still lasts */
/* The most a client may have queued, whatever it asked for. */
#define CAP_MAX_QUEUE_BYTES (256u * 1024u)

struct capstream {
	uint32_t id;
	struct client *owner;
	int fmt; /* SF_* the client wants */
	uint32_t aud_fmt;
	uint32_t rate;
	int channels;
	size_t frame_bytes;
	char name[AUDIOD_NAME_MAX];
	size_t buffer_bytes; /* reply queue bound */
	uint32_t period_frames;
	int running;
	int by_login; /* allowed while the login at the console lasts */

	/* conversion from the device format the pipe was built for */
	int pipe_ready;
	int pipe_fmt;
	uint32_t pipe_rate;
	int pipe_ch;
	struct cap_pipe pipe;
	uint8_t *out;
	size_t out_cap; /* frames */

	uint64_t position; /* frames handed out or dropped */
	uint32_t overruns;
	uint64_t dropped_frames;
};

struct cap_dev {
	int fd; /* -1 when closed */
	int open;
	int synth; /* host test: a generated signal instead of a device */
	int emulated; /* the card of a virtual machine */
	int card;
	char path[64];
	char card_name[64];
	char codec[64];
	int fmt; /* SF_* */
	uint32_t rate;
	int channels;
	size_t frame_bytes;
	uint32_t period_frames, periods, buffer_frames;
	uint8_t *buf; /* buffer_frames frames */
	uint64_t next_read_ms;
	uint64_t reopen_due_ms;
	uint32_t xruns_seen;
	uint64_t frames_read;
	float gain; /* applied to the last frame (mic_gain) */
	uint64_t next_event_ms;

	/* host test signal */
	uint64_t synth_t0_ns;
	uint64_t synth_made;
	double synth_phase[2];
};

static struct cap_dev cdev = { .fd = -1, .card = -1 };
static uint32_t cap_next_id;
static uint32_t cap_nstreams;
static uint64_t cap_login_ms; /* the next such look */
static uint8_t *cap_msg; /* one CAPTURE_DATA message being built */

/* ---- choosing the device format ------------------------------------------- */

#ifndef AUDIOD_HOST_TEST

static const uint32_t cap_rates[] = { 48000, 44100, 96000, 32000, 16000,
				      88200, 22050, 11025, 8000, 192000,
				      176400, 384000 };
static const int cap_formats[] = { SF_S16LE, SF_S32LE, SF_S24LE,
				   SF_S24_3LE, SF_S20LE, SF_F32LE, SF_U8 };

/* What to ask the device for, from its capabilities. */
static void cap_choose(const struct audio_info *info, int *sf, uint32_t *rate,
		       uint32_t *ch)
{
	uint32_t fmts = info->capture_formats ? info->capture_formats
					      : info->formats;
	uint32_t rates = info->capture_rates ? info->capture_rates
					     : info->rates;
	uint32_t lo = info->capture_min_channels ? info->capture_min_channels
						 : 1;
	uint32_t hi = info->capture_max_channels ? info->capture_max_channels
						 : 2;

	*sf = SF_S16LE;
	for (size_t i = 0; i < sizeof(cap_formats) / sizeof(cap_formats[0]);
	     i++) {
		uint32_t hw = dev_fmt_to_hw(cap_formats[i]);
		if (hw && (fmts & AUDIO_FMT_BIT(hw))) {
			*sf = cap_formats[i];
			break;
		}
	}

	/* the playback rate first: a call records and plays at once, and
	 * one rate for both spares the clients a conversion */
	*rate = 0;
	if (!srv.dev.null && srv.dev.rate &&
	    (!rates || (rates & audio_rate_bit(srv.dev.rate))))
		*rate = srv.dev.rate;
	for (size_t i = 0; !*rate && i < sizeof(cap_rates) / sizeof(cap_rates[0]);
	     i++)
		if (!rates || (rates & audio_rate_bit(cap_rates[i])))
			*rate = cap_rates[i];
	if (!*rate)
		*rate = 48000;

	*ch = 2;
	if (*ch > hi)
		*ch = hi;
	if (*ch < lo)
		*ch = lo;
	if (*ch < 1 || *ch > DSP_MAX_CH)
		*ch = *ch < 1 ? 1 : DSP_MAX_CH;
}
#endif

/* ---- the device ---------------------------------------------------------- */

static void cap_dev_close(const char *why)
{
	if (cdev.open && why)
		log_info("capture %s closed: %s", cdev.path, why);
	if (cdev.fd >= 0) {
		ioctl(cdev.fd, AUDIO_DROP);
		close(cdev.fd);
	}
	free(cdev.buf);
	memset(&cdev, 0, sizeof(cdev));
	cdev.fd = -1;
	cdev.card = -1;
}

/* The buffer, and the start of the recording at the settings in force. */
static int cap_alloc(void)
{
	mic_apply();
	cdev.gain = mic_gain();
	cdev.frame_bytes = sf_bytes(cdev.fmt) * (size_t)cdev.channels;
	cdev.buf = malloc((size_t)cdev.buffer_frames * cdev.frame_bytes);
	return cdev.buf ? 0 : -ENOMEM;
}

#ifdef AUDIOD_HOST_TEST
#include <math.h>

/* The build machine has no sound device: the host integration test records
 * a generated signal (440 Hz left, 660 Hz right at half scale) paced by the
 * clock, through the same paths a card's frames take. */
static int cap_dev_open(void)
{
	cap_dev_close(NULL);
	cdev.synth = 1;
	cdev.open = 1;
	cdev.card = 0;
	snprintf(cdev.path, sizeof(cdev.path), "synth");
	snprintf(cdev.card_name, sizeof(cdev.card_name), "Test signal");
	cdev.fmt = SF_S16LE;
	cdev.rate = 48000;
	cdev.channels = 2;
	cdev.period_frames = cdev.rate / 1000u * CAP_PERIOD_MS;
	cdev.periods = CAP_PERIODS;
	cdev.buffer_frames = cdev.period_frames * cdev.periods;
	if (cap_alloc() < 0) {
		cap_dev_close(NULL);
		return -ENOMEM;
	}
	cdev.synth_t0_ns = now_ns();
	return 0;
}

static int cap_probe(struct aud_capture_info *ci)
{
	ci->present = 1;
	ci->card = 0;
	ci->rate = 48000;
	ci->channels = 2;
	ci->format = AUD_FMT_S16_LE;
	snprintf(ci->card_name, sizeof(ci->card_name), "Test signal");
	return 0;
}
#else
static int cap_run_err; /* why it did not start last time, logged once */

/* Set the device going. */
static int cap_run(int fd)
{
	/* EBUSY: it runs already */
	if (ioctl(fd, AUDIO_PREPARE) < 0 && errno != EBUSY)
		return -errno;
	if (ioctl(fd, AUDIO_START) < 0 && errno != EBUSY)
		return -errno;
	return 0;
}

static int cap_try_open(const char *path)
{
	struct audio_info info;
	struct audio_params p;
	uint32_t ver = 0, rate, ch;
	int sf, fd;

	fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOCTTY);
	if (fd < 0) {
		int e = errno;
		if (e == EBUSY)
			log_warn("%s: capture is in use by another program",
				 path);
		else if (e == EACCES || e == EPERM)
			log_err("%s: permission denied for capture", path);
		return -e;
	}
	if (ioctl(fd, AUDIO_GETVERSION, &ver) < 0 || ver != AUDIO_API_VERSION) {
		close(fd);
		return -ENOTTY;
	}
	memset(&info, 0, sizeof(info));
	if (ioctl(fd, AUDIO_GETINFO, &info) < 0) {
		int e = errno;
		close(fd);
		return -e;
	}
	if (!(info.flags & AUDIO_INFO_CAPTURE)) {
		close(fd);
		return -ENODEV;
	}
	cap_choose(&info, &sf, &rate, &ch);

	uint32_t fb = (uint32_t)(sf_bytes(sf) * ch);
	int emulated = (info.flags & AUDIO_INFO_EMULATED) != 0;
	uint32_t period = rate / 1000u * (emulated ? CAP_EMULATED_PERIOD_MS :
						     CAP_PERIOD_MS);
	uint32_t periods = emulated ? CAP_EMULATED_PERIODS : CAP_PERIODS;
	if (period == 0)
		period = 64;
	if (info.min_period_bytes && period * fb < info.min_period_bytes)
		period = (info.min_period_bytes + fb - 1) / fb;
	if (info.max_period_bytes && period * fb > info.max_period_bytes)
		period = info.max_period_bytes / fb;
	if (info.min_periods && periods < info.min_periods)
		periods = info.min_periods;
	if (info.max_periods && periods > info.max_periods)
		periods = info.max_periods;
	while (info.max_buffer_bytes && periods > 2 &&
	       (uint64_t)period * periods * fb > info.max_buffer_bytes)
		periods--;

	memset(&p, 0, sizeof(p));
	p.direction = AUDIO_DIR_CAPTURE;
	p.format = dev_fmt_to_hw(sf);
	p.rate = rate;
	p.channels = ch;
	p.period_frames = period;
	p.periods = periods;
	if (ioctl(fd, AUDIO_SETPARAMS, &p) < 0) {
		int e = errno;
		log_err("%s: capture AUDIO_SETPARAMS (%s %u Hz %u ch) failed: %s",
			path, sf_name(sf), rate, ch, strerror(e));
		close(fd);
		return -e;
	}
	int gfmt = dev_fmt_from_hw(p.format);
	if (gfmt == SF_NONE || p.rate < PROTO_MIN_RATE ||
	    p.rate > PROTO_MAX_RATE || p.channels < 1 ||
	    p.channels > DSP_MAX_CH || p.period_frames == 0 || p.periods < 2 ||
	    p.period_frames > 1u << 20 || p.periods > 1024) {
		log_err("%s: unusable capture parameters granted (format %u, "
			"%u Hz, %u ch, period %u x %u)",
			path, p.format, p.rate, p.channels, p.period_frames,
			p.periods);
		close(fd);
		return -EINVAL;
	}

	cap_dev_close(NULL);
	cdev.fd = fd;
	cdev.open = 1;
	cdev.emulated = emulated;
	cdev.card = (int)(info.card < AUD_MAX_CARDS ? info.card : 0);
	snprintf(cdev.path, sizeof(cdev.path), "%s", path);
	dev_copy_name(cdev.card_name, sizeof(cdev.card_name), info.card_name,
		      sizeof(info.card_name));
	dev_copy_name(cdev.codec, sizeof(cdev.codec), info.codec,
		      sizeof(info.codec));
	cdev.fmt = gfmt;
	cdev.rate = p.rate;
	cdev.channels = (int)p.channels;
	cdev.period_frames = p.period_frames;
	cdev.periods = p.periods;
	cdev.buffer_frames = p.period_frames * p.periods;
	if (cap_alloc() < 0) {
		cap_dev_close(NULL);
		return -ENOMEM;
	}
	int rc = cap_run(fd);
	if (rc < 0) {
		if (rc != cap_run_err)
			log_err("%s: the recording does not start: %s", path,
				strerror(-rc));
		cap_run_err = rc;
		cap_dev_close(NULL);
		return rc;
	}
	cap_run_err = 0;
	log_info("capture %s: %s%s%s, %s %u Hz %d ch, period %u frames x %u",
		 path, cdev.card_name, cdev.codec[0] ? " / " : "", cdev.codec,
		 sf_name(cdev.fmt), cdev.rate, cdev.channels, cdev.period_frames,
		 cdev.periods);
	return 0;
}

/* The playback card first, then every other one.  When none records, the
 * reason of one that should have is worth more than "no such device". */
static int cap_dev_open(void)
{
	char path[64];
	int why = -ENODEV;
	int first = srv.dev.null ? -1 : srv.dev.card;

	for (int k = -1; k < AUD_MAX_CARDS; k++) {
		int card = k < 0 ? first : k;
		int rc;

		if (card < 0 || card >= AUD_MAX_CARDS ||
		    (k >= 0 && card == first))
			continue;
		snprintf(path, sizeof(path), "/dev/audio%d", card);
		rc = cap_try_open(path);
		if (rc == 0)
			return 0;
		if (why == -ENODEV && rc != -ENOENT && rc != -ENXIO &&
		    rc != -ENOTTY)
			why = rc;
	}
	return why;
}

/* What the device would record at, from the card's control node, without
 * claiming the capture device (another program may be recording). */
static int cap_probe(struct aud_capture_info *ci)
{
	int first = srv.dev.null ? -1 : srv.dev.card;

	for (int k = -1; k < AUD_MAX_CARDS; k++) {
		int card = k < 0 ? first : k;
		char path[32];
		struct audio_info info;
		int sf, fd;
		uint32_t rate, ch;

		if (card < 0 || (k >= 0 && card == first))
			continue;
		dev_mixer_path(card, path, sizeof(path));
		fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOCTTY);
		if (fd < 0)
			continue;
		memset(&info, 0, sizeof(info));
		if (ioctl(fd, AUDIO_GETINFO, &info) < 0 ||
		    !(info.flags & AUDIO_INFO_CAPTURE)) {
			close(fd);
			continue;
		}
		close(fd);
		cap_choose(&info, &sf, &rate, &ch);
		ci->present = 1;
		ci->card = (uint32_t)card;
		ci->rate = rate;
		ci->channels = ch;
		ci->format = sf_to_proto(sf);
		if (info.flags & AUDIO_INFO_EMULATED)
			ci->flags |= AUD_CAPTURE_INFO_EMULATED;
		dev_copy_name(ci->card_name, sizeof(ci->card_name),
			      info.card_name, sizeof(info.card_name));
		dev_copy_name(ci->codec, sizeof(ci->codec), info.codec,
			      sizeof(info.codec));
		return 0;
	}
	return -ENODEV;
}
#endif

void capture_fill_info(struct aud_capture_info *ci)
{
	memset(ci, 0, sizeof(*ci));
	ci->card = 0xffffffffu;
	ci->streams = cap_nstreams;
	if (cdev.open) {
		ci->present = 1;
		ci->running = 1;
		ci->card = cdev.card >= 0 ? (uint32_t)cdev.card : 0xffffffffu;
		ci->rate = cdev.rate;
		ci->channels = (uint32_t)cdev.channels;
		ci->format = sf_to_proto(cdev.fmt);
		if (cdev.emulated)
			ci->flags |= AUD_CAPTURE_INFO_EMULATED;
		snprintf(ci->card_name, sizeof(ci->card_name), "%s",
			 cdev.card_name);
		snprintf(ci->codec, sizeof(ci->codec), "%s", cdev.codec);
		return;
	}
	if (cap_probe(ci) < 0) {
		memset(ci, 0, sizeof(*ci));
		ci->card = 0xffffffffu;
		ci->streams = cap_nstreams;
	}
}

int capture_card(void)
{
	struct aud_capture_info ci;

	if (cdev.open)
		return cdev.card;
	memset(&ci, 0, sizeof(ci));
	return cap_probe(&ci) == 0 ? (int)ci.card : -1;
}

/* ---- streams --------------------------------------------------------------- */

static int any_running(void)
{
	for (struct client *c = srv.clients; c; c = c->next)
		if (!c->dead && c->cap && c->cap->running)
			return 1;
	return 0;
}

/* (Re)build a stream's conversion for the device's current format. */
static int cap_stream_pipe(struct capstream *cs)
{
	if (cs->pipe_ready && cs->pipe_fmt == cdev.fmt &&
	    cs->pipe_rate == cdev.rate && cs->pipe_ch == cdev.channels)
		return 0;
	if (cs->pipe_ready)
		cap_pipe_free(&cs->pipe);
	cs->pipe_ready = 0;
	free(cs->out);
	cs->out = NULL;
	if (cap_pipe_init(&cs->pipe, cdev.fmt, cdev.rate, cdev.channels,
			  cs->fmt, cs->rate, cs->channels,
			  srv.cfg.resample_quality) < 0)
		return -ENOMEM;
	cs->out_cap = cap_pipe_out_max(&cs->pipe, cdev.buffer_frames);
	cs->out = malloc(cs->out_cap * cs->frame_bytes);
	if (!cs->out) {
		cap_pipe_free(&cs->pipe);
		return -ENOMEM;
	}
	cs->pipe_ready = 1;
	cs->pipe_fmt = cdev.fmt;
	cs->pipe_rate = cdev.rate;
	cs->pipe_ch = cdev.channels;
	return 0;
}

static void cap_stream_free(struct capstream *cs)
{
	if (cs->pipe_ready)
		cap_pipe_free(&cs->pipe);
	free(cs->out);
	free(cs);
	if (cap_nstreams)
		cap_nstreams--;
}

void capture_client_gone(struct client *c)
{
	struct capstream *cs = c->cap;

	if (!cs)
		return;
	c->cap = NULL;
	log_info("capture stream %u closed (%llu frames, %u overruns)", cs->id,
		 (unsigned long long)cs->position, cs->overruns);
	cap_stream_free(cs);
	if (!any_running() && cdev.open)
		cap_dev_close("no stream is recording");
}

static uint32_t uid_capture_streams(uint32_t uid)
{
	uint32_t n = 0;
	for (struct client *c = srv.clients; c; c = c->next)
		if (!c->dead && c->cap && c->cred.uid == uid)
			n++;
	return n;
}

/* Is the peer root or in the `audio' group, whatever way it logged in?  Its
 * connection's group, and the groups its account belongs to.  (The host test runs everything as one
 * unprivileged user, whose own group stands in for `audio' there.) */
static int allowed_by_group(const struct client *c)
{
	gid_t groups[64];
	int n = (int)(sizeof(groups) / sizeof(groups[0]));
	uint32_t audio_gid;
	struct passwd *pw;

	if (c->cred.uid == 0)
		return 1;
#ifdef AUDIOD_HOST_TEST
	audio_gid = (uint32_t)getegid();
#else
	{
		struct group *gr = getgrnam(AUDIOD_GROUP);
		audio_gid = gr ? (uint32_t)gr->gr_gid : (uint32_t)-1;
	}
#endif
	pw = getpwuid(c->cred.uid);
	if (!pw)
		n = 0; /* not an account: its connection's group only */
	else if (getgrouplist(pw->pw_name, pw->pw_gid, groups, &n) < 0 &&
		 n > (int)(sizeof(groups) / sizeof(groups[0])))
		n = (int)(sizeof(groups) / sizeof(groups[0])); /* the first 64 */
	return capture_access_ok(c->cred.uid, c->cred.gid, audio_gid, groups,
				 n);
}

int capture_allowed(const struct client *c)
{
	return allowed_by_group(c) ||
	       capture_console_ok(c->cred.uid, (int)c->cred.pid);
}

/* A program left behind by a login that is over must not go on listening to
 * whoever sits there next. */
static void cap_check_logins(uint64_t now)
{
	if (now < cap_login_ms)
		return;
	cap_login_ms = now + CAP_LOGIN_MS;
	for (struct client *c = srv.clients; c; c = c->next)
		if (!c->dead && c->cap && c->cap->running &&
		    c->cap->by_login &&
		    !capture_console_ok(c->cred.uid, (int)c->cred.pid))
			client_close(c, "its login at the machine is over");
}

static void cap_open(struct client *c, const struct aud_capture_open *o)
{
	struct capture_req rq;
	int rc = proto_check_capture_open(o, &rq);

	if (rc == -EBADMSG) {
		client_close(c, "CAPTURE_OPEN with an unterminated name");
		return;
	}
	if (rc < 0) {
		client_send_error(c, EINVAL, "invalid capture parameters");
		return;
	}
	if (c->cap) {
		client_close(c, "second CAPTURE_OPEN on one connection");
		return;
	}
	if (!capture_allowed(c)) {
		log_info("capture refused: uid %u (pid %d) is neither logged "
			 "in at the machine nor in group %s",
			 c->cred.uid, (int)c->cred.pid, AUDIOD_GROUP);
		client_send_error(c, EACCES,
				  "recording needs a login at the machine or "
				  "membership in group " AUDIOD_GROUP);
		return;
	}
	if (cap_nstreams >= CAP_MAX_STREAMS) {
		client_send_error(c, EBUSY, "too many capture streams");
		return;
	}
	if (c->cred.uid != 0 &&
	    uid_capture_streams(c->cred.uid) >= srv.cfg.max_streams_per_user) {
		client_send_error(c, EBUSY,
				  "too many capture streams for this user");
		return;
	}

	struct capstream *cs = calloc(1, sizeof(*cs));
	if (!cs) {
		client_send_error(c, ENOMEM, "out of memory");
		return;
	}
	cs->id = ++cap_next_id;
	if (cs->id == 0)
		cs->id = ++cap_next_id;
	cs->owner = c;
	cs->by_login = !allowed_by_group(c);
	cs->fmt = rq.fmt;
	cs->aud_fmt = rq.aud_fmt;
	cs->rate = rq.rate;
	cs->channels = (int)rq.channels;
	cs->frame_bytes = sf_bytes(rq.fmt) * rq.channels;
	memcpy(cs->name, rq.name, sizeof(cs->name));
	cs->period_frames = rq.rate / 1000u * CAP_PERIOD_MS;
	if (cs->period_frames == 0)
		cs->period_frames = 1;
	uint64_t b = (uint64_t)rq.rate * rq.buffer_ms / 1000u * cs->frame_bytes;
	/* room for at least a few messages, never more than the bound */
	uint64_t floor_b = 4ull * cs->period_frames * cs->frame_bytes;
	if (b < floor_b)
		b = floor_b;
	if (b > CAP_MAX_QUEUE_BYTES)
		b = CAP_MAX_QUEUE_BYTES;
	cs->buffer_bytes = (size_t)b;
	c->cap = cs;
	cap_nstreams++;

	struct aud_capture_opened rep;
	memset(&rep, 0, sizeof(rep));
	rep.stream_id = cs->id;
	rep.period_frames = cs->period_frames;
	rep.buffer_bytes = (uint32_t)cs->buffer_bytes;
	client_send(c, AUD_MSG_CAPTURE_OPEN, &rep, sizeof(rep));
	log_info("capture stream %u opened by client %u (%s, uid %u pid %d): "
		 "%s %u Hz %u ch, \"%s\"",
		 cs->id, c->id, c->name, c->cred.uid, (int)c->cred.pid,
		 sf_name(rq.fmt), rq.rate, rq.channels, cs->name);
}

static void cap_start(struct client *c, struct capstream *cs)
{
	if (cs->running) {
		client_send_ok(c);
		return;
	}
	if (cs->by_login &&
	    !capture_console_ok(c->cred.uid, (int)c->cred.pid)) {
		client_send_error(c, EACCES, "the login at the machine is over");
		return;
	}
	if (!cdev.open) {
		int rc = cap_dev_open();
		if (rc < 0) {
			cdev.reopen_due_ms = 0;
			client_send_error(c, rc == -EBUSY || rc == -ENODEV ?
						     -rc : EIO,
					  rc == -EBUSY ? "the capture device is "
							 "busy" :
					  rc == -ENODEV ? "no capture device" :
							  "the microphone does "
							  "not start");
			return;
		}
		cdev.next_read_ms = now_ms() + CAP_PERIOD_MS;
	}
	if (cap_stream_pipe(cs) < 0) {
		client_send_error(c, ENOMEM, "cannot set up the conversion");
		if (!any_running())
			cap_dev_close("no stream is recording");
		return;
	}
	cap_pipe_reset(&cs->pipe);
	cs->running = 1;
	client_send_ok(c);
	log_info("capture stream %u started (uid %u pid %d)", cs->id,
		 c->cred.uid, (int)c->cred.pid);
}

static void cap_stop(struct client *c, struct capstream *cs)
{
	cs->running = 0;
	if (cs->pipe_ready)
		cap_pipe_reset(&cs->pipe);
	client_send_ok(c);
	if (!any_running() && cdev.open)
		cap_dev_close("no stream is recording");
}

void capture_msg(struct client *c, uint32_t type, const uint8_t *p,
		 uint32_t len)
{
	struct capstream *cs = c->cap;

	switch (type) {
	case AUD_MSG_CAPTURE_OPEN: {
		struct aud_capture_open o;
		memcpy(&o, p, sizeof(o));
		cap_open(c, &o);
		return;
	}
	case AUD_MSG_GET_CAPTURE_INFO: {
		struct aud_capture_info ci;
		capture_fill_info(&ci);
		client_send(c, AUD_MSG_GET_CAPTURE_INFO, &ci, sizeof(ci));
		return;
	}
	case AUD_MSG_GET_SERVER_INFO:
		control_handle(c, type, p, len);
		return;
	default:
		break;
	}
	if (!cs) {
		client_close(c, "capture request without an open stream");
		return;
	}
	switch (type) {
	case AUD_MSG_CAPTURE_START:
		cap_start(c, cs);
		return;
	case AUD_MSG_CAPTURE_STOP:
		cap_stop(c, cs);
		return;
	default:
		client_close(c, "unexpected request on a capture connection");
		return;
	}
}

/* ---- moving the data ------------------------------------------------------- */

/* Send `frames' converted frames of `cs' starting at `data', recorded from
 * `ts' on, in messages that fit the protocol. */
static void cap_deliver(struct client *c, struct capstream *cs,
			const uint8_t *data, size_t frames, uint64_t ts)
{
	size_t max = (AUDIOD_MAX_PAYLOAD - sizeof(struct aud_capture_data)) /
		     cs->frame_bytes;
	size_t done = 0;

	/* a message as large as the client's whole buffer would never find
	 * room in it */
	if (max > cs->buffer_bytes / 2 / cs->frame_bytes)
		max = cs->buffer_bytes / 2 / cs->frame_bytes;
	if (!cap_msg) {
		cap_msg = malloc(AUDIOD_MAX_PAYLOAD);
		if (!cap_msg)
			return;
	}
	while (done < frames && !c->dead) {
		size_t n = frames - done;
		struct aud_capture_data h;

		if (n > max)
			n = max;
		size_t bytes = n * cs->frame_bytes;
		size_t msg = sizeof(struct aud_header) + sizeof(h) + bytes;
		uint64_t t = ts + (uint64_t)((double)done * 1e9 / cs->rate);

		if (c->out_len + msg > cs->buffer_bytes) {
			/* the client is behind: drop, never queue more */
			cs->overruns++;
			cs->dropped_frames += n;
			if (cs->overruns == 1 || cs->overruns % 100 == 0)
				log_info("capture stream %u: client %u not "
					 "reading; %u overruns",
					 cs->id, c->id, cs->overruns);
		} else {
			memset(&h, 0, sizeof(h));
			h.position = cs->position;
			h.timestamp_ns = t;
			h.frames = (uint32_t)n;
			h.overruns = cs->overruns;
			memcpy(cap_msg, &h, sizeof(h));
			memcpy(cap_msg + sizeof(h), data + done * cs->frame_bytes,
			       bytes);
			client_send(c, AUD_MSG_CAPTURE_DATA, cap_msg,
				    (uint32_t)(sizeof(h) + bytes));
		}
		cs->position += n;
		done += n;
	}
}

/* Hand `n' device frames, the first recorded at `t_first', to every
 * running stream. */
static void cap_distribute(uint8_t *buf, size_t n, uint64_t t_first)
{
	uint64_t t_end = t_first + (uint64_t)((double)n * 1e9 / cdev.rate);
	float gain = mic_gain();

	cap_gain(cdev.fmt, cdev.channels, buf, n, cdev.gain, gain);
	cdev.gain = gain;

	for (struct client *c = srv.clients; c; c = c->next) {
		struct capstream *cs = c->cap;
		if (c->dead || !cs || !cs->running)
			continue;
		if (cap_stream_pipe(cs) < 0) {
			client_send_error(c, ENOMEM,
					  "cannot set up the conversion");
			client_close(c, "capture conversion failed");
			continue;
		}
		size_t got = cap_pipe_run(&cs->pipe, buf, n, cs->out,
					  cs->out_cap);
		if (!got)
			continue;
		/* the last frame out left the device `held' frames before
		 * the end of this read */
		double held = cap_pipe_held_in(&cs->pipe);
		double end = (double)t_end - held * 1e9 / cdev.rate;
		double first = end - (double)got * 1e9 / cs->rate;
		uint64_t ts = first > 0.0 ? (uint64_t)first : 0;
		cap_deliver(c, cs, cs->out, got, ts);
	}
}

static void cap_overrun_all(void)
{
	for (struct client *c = srv.clients; c; c = c->next)
		if (!c->dead && c->cap && c->cap->running)
			c->cap->overruns++;
}

#ifdef AUDIOD_HOST_TEST
static void cap_read(uint64_t now)
{
	(void)now;
	uint64_t t = now_ns();
	uint64_t due = (t - cdev.synth_t0_ns) * cdev.rate / 1000000000ull;
	if (due <= cdev.synth_made)
		return;
	uint64_t n = due - cdev.synth_made;
	if (n > cdev.buffer_frames) {
		/* we were away longer than the ring: lost */
		cdev.synth_made = due - cdev.buffer_frames;
		cap_overrun_all();
		n = cdev.buffer_frames;
	}
	int16_t *s = (int16_t *)cdev.buf;
	static const double hz[2] = { 440.0, 660.0 };
	for (uint64_t i = 0; i < n; i++) {
		for (int ch = 0; ch < 2; ch++) {
			s[i * 2 + (uint64_t)ch] =
				(int16_t)(16384.0 * sin(cdev.synth_phase[ch]));
			cdev.synth_phase[ch] += 2.0 * M_PI * hz[ch] / cdev.rate;
			if (cdev.synth_phase[ch] > 2.0 * M_PI)
				cdev.synth_phase[ch] -= 2.0 * M_PI;
		}
	}
	uint64_t t_first = cdev.synth_t0_ns +
			   cdev.synth_made * 1000000000ull / cdev.rate;
	cdev.synth_made += n;
	cdev.frames_read += n;
	cap_distribute(cdev.buf, (size_t)n, t_first);
}
#else
/* The card in use for playback reports its events to the engine; one that
 * only records is asked here. */
static void cap_events(uint64_t now)
{
	struct audio_event ev;

	if (now < cdev.next_event_ms ||
	    (!srv.dev.null && cdev.card == srv.dev.card))
		return;
	cdev.next_event_ms = now + CAP_EVENT_MS;
	for (int i = 0; i < 32 && cdev.open; i++) {
		memset(&ev, 0, sizeof(ev));
		if (ioctl(cdev.fd, AUDIO_GETEVENT, &ev) < 0)
			return;
		mic_event(ev.type, ev.id, ev.value);
	}
}

static void cap_read(uint64_t now)
{
	cap_events(now);
	for (int iter = 0; iter < 8 && cdev.open; iter++) {
		struct audio_pos pos;
		int have_pos;

		memset(&pos, 0, sizeof(pos));
		have_pos = ioctl(cdev.fd, AUDIO_GETPOS, &pos) == 0;
		if (have_pos && pos.xruns != cdev.xruns_seen) {
			log_debug("capture overrun on %s", cdev.path);
			cdev.xruns_seen = pos.xruns;
			cap_overrun_all();
		}

		ssize_t r = read(cdev.fd, cdev.buf,
				 (size_t)cdev.buffer_frames * cdev.frame_bytes);
		if (r < 0) {
			int e = errno;
			if (e == EINTR)
				continue;
			if (e == EAGAIN || e == EWOULDBLOCK)
				break;
			if (e == EPIPE) {
				/* overrun: restart the ring */
				cap_overrun_all();
				e = -cap_run(cdev.fd);
				if (e == 0)
					continue;
			}
			/* gone, or it does not record: look again later
			 * rather than at every period */
			cap_dev_close(strerror(e));
			cdev.reopen_due_ms = now + REOPEN_INTERVAL_MS;
			return;
		}
		size_t n = (size_t)r / cdev.frame_bytes;
		if (n == 0)
			break;

		/* frame k of the ring was recorded (hw_frames - k) frames
		 * before the position's timestamp */
		uint64_t t_first;
		if (have_pos && pos.timestamp_ns &&
		    pos.hw_frames >= pos.appl_frames) {
			uint64_t back = (pos.hw_frames - pos.appl_frames) *
					1000000000ull / cdev.rate;
			t_first = pos.timestamp_ns > back
					  ? pos.timestamp_ns - back
					  : 0;
		} else {
			uint64_t back = (uint64_t)n * 1000000000ull / cdev.rate;
			uint64_t t = now_ns();
			t_first = t > back ? t - back : 0;
		}
		cdev.frames_read += n;
		cap_distribute(cdev.buf, n, t_first);
		if (n < cdev.buffer_frames)
			break;
	}
}
#endif

static uint64_t cap_period_ms(void)
{
	uint64_t ms = cdev.rate ? (uint64_t)cdev.period_frames * 1000u /
					  cdev.rate
				: CAP_PERIOD_MS;
	return ms < 2 ? 2 : ms;
}

int capture_timeout_ms(uint64_t now)
{
	if (!cap_nstreams)
		return -1;
	if (cdev.open) {
		if (!any_running())
			return 0; /* close it */
		return cdev.next_read_ms > now ? (int)(cdev.next_read_ms - now)
					       : 0;
	}
	if (cdev.reopen_due_ms && any_running())
		return cdev.reopen_due_ms > now
			       ? (int)(cdev.reopen_due_ms - now)
			       : 0;
	return -1;
}

void capture_reopen(void)
{
	if (!cdev.open)
		return;
	cap_dev_close("recording moves to another device of the card");
	cdev.reopen_due_ms = 1; /* now */
}

void capture_service(uint64_t now)
{
	if (!cdev.open) {
		if (!cdev.reopen_due_ms || now < cdev.reopen_due_ms)
			return;
		if (!any_running()) {
			cdev.reopen_due_ms = 0;
			return;
		}
		if (cap_dev_open() < 0) {
			cdev.reopen_due_ms = now + REOPEN_INTERVAL_MS;
			return;
		}
		log_warn("capture back on %s (%s)", cdev.path, cdev.card_name);
		for (struct client *c = srv.clients; c; c = c->next)
			if (!c->dead && c->cap && c->cap->pipe_ready)
				cap_pipe_reset(&c->cap->pipe);
		cdev.next_read_ms = now + cap_period_ms();
		return;
	}
	if (!any_running()) {
		cap_dev_close("no stream is recording");
		return;
	}
	if (now < cdev.next_read_ms)
		return;
	cap_check_logins(now);
	cap_read(now);
	cdev.next_read_ms = now + cap_period_ms();
}

void capture_shutdown(void)
{
	cap_dev_close(NULL);
	free(cap_msg);
	cap_msg = NULL;
}

void capture_log_status(void)
{
	if (!cap_nstreams && !cdev.open)
		return;
	log_warn("capture: %s, %u streams, %llu frames recorded",
		 cdev.open ? cdev.path : "closed", cap_nstreams,
		 (unsigned long long)cdev.frames_read);
	for (struct client *c = srv.clients; c; c = c->next) {
		struct capstream *cs = c->cap;
		if (c->dead || !cs)
			continue;
		log_warn("  capture stream %u uid %u pid %d \"%s\" %u Hz %d ch, "
			 "%s, %llu frames, %u overruns",
			 cs->id, c->cred.uid, (int)c->cred.pid, cs->name,
			 cs->rate, cs->channels,
			 cs->running ? "recording" : "stopped",
			 (unsigned long long)cs->position, cs->overruns);
	}
}

/*
 * Host test for Thunderbird's sound: cubeb with its LikeOS backend and the
 * real libaudio, against a fake audio service on a real socket.
 *
 * The callbacks number every frame they fill, and the fake checks that it
 * receives them all, once and in order.  A second thread asks for position
 * and latency all the time, as a media player does.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#define _GNU_SOURCE

#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "cubeb/cubeb.h"
#include "fake_audiod.h"

static atomic_int failures;
static atomic_int checks;

#define CHECK(cond, ...)                                                    \
	do {                                                                \
		atomic_fetch_add(&checks, 1);                               \
		if (!(cond)) {                                              \
			atomic_fetch_add(&failures, 1);                     \
			fprintf(stderr, "FAIL line %d: %s: ", __LINE__,     \
				#cond);                                     \
			fprintf(stderr, __VA_ARGS__);                       \
			fprintf(stderr, "\n");                              \
		}                                                           \
	} while (0)
#define OK(call)                                                            \
	do {                                                                \
		int r_ = (call);                                            \
		CHECK(r_ == CUBEB_OK, "returned %d", r_);                   \
	} while (0)

static char sock_path[100];

/* libaudio connects to the service here instead of at its fixed path, with
 * its own retries. */
int lai_connect_path(const char *path, int *fd);
int lai_connect(const char *path, int *fd);
int lai_connect(const char *path, int *fd)
{
	(void)path;
	return lai_connect_path(sock_path, fd);
}

static void sleep_ms(unsigned ms)
{
	struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };

	while (nanosleep(&ts, &ts) < 0 && errno == EINTR)
		;
}

/* ---- a stream and what happened to it ------------------------------------- */

enum act { ACT_NONE, ACT_STOP, ACT_DESTROY, ACT_ERROR, ACT_STOP_START };

struct player {
	cubeb_stream *stm;
	uint32_t in_ch, out_ch;
	int s16;

	/* what the data callback does */
	atomic_long end_at; /* frames until the end, -1: never */
	enum act act;
	long act_at; /* after this many callbacks */
	unsigned block_ms; /* sleep in every callback */

	atomic_ulong frames, callbacks;
	atomic_int in_callback;
	atomic_int started, stopped, drained, errors;
	atomic_ulong state_frames; /* frames at the last state callback */
	atomic_int destroy_when_drained;

	/* input */
	atomic_uint next_in;
	atomic_ulong in_signal, in_silent, in_jumps;

	/* the watcher */
	pthread_t watch_th;
	atomic_int watch_stop;
	atomic_ulong position;
	atomic_ulong backwards, beyond;
	atomic_uint latency_max;
};

static void put_value(struct player *p, void *buf, long i, uint32_t v)
{
	for (uint32_t c = 0; c < p->out_ch; c++) {
		if (p->s16)
			((int16_t *)buf)[i * p->out_ch + c] = (int16_t)v;
		else
			((float *)buf)[i * p->out_ch + c] =
				(float)v / SIGNAL_WRAP;
	}
}

static void take_input(struct player *p, const void *in, long n)
{
	for (long i = 0; i < n; i++) {
		uint32_t v = p->s16 ? (uint32_t)((const int16_t *)
							 in)[i * p->in_ch] :
				      (uint32_t)lrintf(((const float *)
								in)[i * p->in_ch] *
						       SIGNAL_WRAP);

		if (v == 0) {
			p->in_silent++;
			continue;
		}
		if (p->next_in && v != p->next_in)
			p->in_jumps++;
		p->next_in = v == SIGNAL_WRAP - 1 ? 1 : v + 1;
		p->in_signal++;
	}
}

static long data_cb(cubeb_stream *stm, void *user, const void *in, void *out,
		    long n)
{
	struct player *p = user;
	unsigned long base = p->frames;
	long end = p->end_at, give = n;

	CHECK(!atomic_exchange(&p->in_callback, 1), "two callbacks at once");
	CHECK((in != NULL) == (p->in_ch != 0), "input buffer");
	CHECK((out != NULL) == (p->out_ch != 0), "output buffer");
	if (p->block_ms)
		sleep_ms(p->block_ms);
	if (in)
		take_input(p, in, n);
	if (end >= 0 && base + (unsigned long)n > (unsigned long)end)
		give = end > (long)base ? end - (long)base : 0;
	for (long i = 0; out && i < give; i++)
		put_value(p, out, i, signal_value(base + (unsigned long)i));
	p->frames += (unsigned long)give;
	p->callbacks++;
	if (p->act != ACT_NONE && p->callbacks == (unsigned long)p->act_at) {
		if (p->act == ACT_STOP || p->act == ACT_STOP_START)
			OK(cubeb_stream_stop(stm));
		if (p->act == ACT_STOP_START)
			OK(cubeb_stream_start(stm));
		if (p->act == ACT_DESTROY)
			cubeb_stream_destroy(stm);
		if (p->act == ACT_ERROR)
			give = CUBEB_ERROR;
	}
	atomic_store(&p->in_callback, 0);
	return give;
}

static void state_cb(cubeb_stream *stm, void *user, cubeb_state state)
{
	struct player *p = user;

	p->state_frames = p->frames;
	switch (state) {
	case CUBEB_STATE_STARTED:
		p->started++;
		break;
	case CUBEB_STATE_STOPPED:
		p->stopped++;
		break;
	case CUBEB_STATE_DRAINED:
		if (p->destroy_when_drained)
			cubeb_stream_destroy(stm);
		p->drained++;
		break;
	case CUBEB_STATE_ERROR:
		p->errors++;
		break;
	}
}

static void *watcher(void *arg)
{
	struct player *p = arg;
	uint64_t last = 0;

	while (!p->watch_stop) {
		uint64_t pos = 0;
		uint32_t lat = 0;

		OK(cubeb_stream_get_position(p->stm, &pos));
		OK(cubeb_stream_get_latency(p->stm, &lat));
		if (pos < last)
			p->backwards++;
		/* the callback counts first, the backend after it */
		if (pos > p->frames)
			p->beyond++;
		last = pos;
		p->position = pos;
		if (lat > p->latency_max)
			p->latency_max = lat;
		sleep_ms(2);
	}
	return NULL;
}

static void watch(struct player *p)
{
	p->watch_stop = 0;
	if (pthread_create(&p->watch_th, NULL, watcher, p) != 0)
		abort();
}

static void unwatch(struct player *p)
{
	p->watch_stop = 1;
	pthread_join(p->watch_th, NULL);
	CHECK(p->backwards == 0, "position went back %lu times",
	      (unsigned long)p->backwards);
	CHECK(p->beyond == 0, "position beyond what was filled, %lu times",
	      (unsigned long)p->beyond);
}

static int open_player(cubeb *ctx, struct player *p, int s16, uint32_t rate,
		       uint32_t in_ch, uint32_t out_ch, uint32_t latency)
{
	cubeb_stream_params in, out;

	memset(&in, 0, sizeof(in));
	in.format = s16 ? CUBEB_SAMPLE_S16NE : CUBEB_SAMPLE_FLOAT32NE;
	in.rate = rate;
	in.channels = in_ch;
	in.layout = CUBEB_LAYOUT_UNDEFINED;
	in.prefs = CUBEB_STREAM_PREF_NONE;
	out = in;
	out.channels = out_ch;
	p->s16 = s16;
	p->in_ch = in_ch;
	p->out_ch = out_ch;
	return cubeb_stream_init(ctx, &p->stm, "test", NULL, in_ch ? &in : NULL,
				 NULL, out_ch ? &out : NULL, latency, data_cb,
				 state_cb, p);
}

static void reset(struct player *p)
{
	memset(p, 0, sizeof(*p));
	p->end_at = -1;
}

static int wait_for(atomic_int *what, int value, unsigned ms)
{
	uint64_t end = fake_now() + ms * MS;

	while (*what < value && fake_now() < end)
		sleep_ms(2);
	return *what >= value;
}

static struct fake_stats stats(void)
{
	struct fake_stats st;

	fake_get(&st);
	return st;
}

/* Let `ms' pass; a thread that never sleeps would show in the CPU time. */
static void check_cpu(unsigned ms)
{
	struct timespec a, b;
	double used;

	clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &a);
	sleep_ms(ms);
	clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &b);
	used = (double)(b.tv_sec - a.tv_sec) * 1000 +
	       (double)(b.tv_nsec - a.tv_nsec) / 1e6;
	CHECK(used < ms * 0.7, "%.0f ms of CPU time in %u ms", used, ms);
}

static void check_clean(const char *what)
{
	struct fake_stats st = stats();

	CHECK(st.violations == 0, "%s: %d protocol errors", what,
	      st.violations);
	CHECK(st.jumps == 0, "%s: signal broken %d times", what, st.jumps);
}

/* The service as it runs on LikeOS: 25 ms periods, two of them at once. */
static const struct fake_config likeos_like = { 25, 1, 20, 1 };
static const struct fake_config two_at_once = { 25, 2, 20, 1 };
static const struct fake_config fast = { 5, 1, 10, 1 };
static const struct fake_config no_mic = { 5, 1, 10, 0 };

static cubeb *begin(const struct fake_config *cfg)
{
	cubeb *ctx = NULL;

	fake_start(sock_path, cfg);
	OK(cubeb_init(&ctx, "Thunderbird", NULL));
	if (!ctx)
		exit(1);
	return ctx;
}

static void end(cubeb *ctx, const char *what)
{
	cubeb_destroy(ctx);
	check_clean(what);
	fake_stop();
}

/* ---- the tests -------------------------------------------------------------- */

static void test_context(void)
{
	cubeb *ctx = NULL;
	cubeb_device_collection col;
	cubeb_stream_params par;
	struct player p;
	uint32_t v = 0;

	CHECK(cubeb_init(&ctx, "Thunderbird", NULL) == CUBEB_ERROR,
	      "without a service");
	CHECK(ctx == NULL, "context without a service");

	ctx = begin(&likeos_like);
	CHECK(strcmp(cubeb_get_backend_id(ctx), "likeos") == 0, "%s",
	      cubeb_get_backend_id(ctx));
	OK(cubeb_get_max_channel_count(ctx, &v));
	CHECK(v == 2, "%u channels", v);
	OK(cubeb_get_preferred_sample_rate(ctx, &v));
	CHECK(v == 48000, "%u Hz", v);
	memset(&par, 0, sizeof(par));
	par.format = CUBEB_SAMPLE_FLOAT32NE;
	par.rate = 44100;
	par.channels = 2;
	OK(cubeb_get_min_latency(ctx, &par, &v));
	CHECK(v == 2205, "%u frames", v);

	memset(&col, 0xff, sizeof(col));
	OK(cubeb_enumerate_devices(ctx, CUBEB_DEVICE_TYPE_OUTPUT, &col));
	CHECK(col.count == 1 &&
		      col.device[0].type == CUBEB_DEVICE_TYPE_OUTPUT &&
		      strcmp(col.device[0].friendly_name, "Fake Card") == 0,
	      "%zu outputs", col.count);
	OK(cubeb_device_collection_destroy(ctx, &col));
	OK(cubeb_enumerate_devices(
		ctx, CUBEB_DEVICE_TYPE_OUTPUT | CUBEB_DEVICE_TYPE_INPUT, &col));
	CHECK(col.count == 2, "%zu devices", col.count);
	OK(cubeb_device_collection_destroy(ctx, &col));

	reset(&p);
	CHECK(open_player(ctx, &p, 0, 48000, 0, 9, 4800) ==
		      CUBEB_ERROR_INVALID_FORMAT,
	      "nine channels");
	CHECK(open_player(ctx, &p, 0, 2000, 0, 2, 4800) ==
		      CUBEB_ERROR_INVALID_FORMAT,
	      "2000 Hz");

	/* the service goes away: errors, no crash, and all is well later */
	fake_down();
	CHECK(cubeb_get_max_channel_count(ctx, &v) == CUBEB_ERROR, "down");
	CHECK(cubeb_enumerate_devices(ctx, CUBEB_DEVICE_TYPE_OUTPUT, &col) ==
			      CUBEB_ERROR &&
		      col.count == 0,
	      "down");
	CHECK(open_player(ctx, &p, 0, 48000, 0, 2, 4800) == CUBEB_ERROR,
	      "down");
	fake_up();
	OK(cubeb_get_max_channel_count(ctx, &v));
	end(ctx, "context");

	ctx = begin(&no_mic);
	OK(cubeb_enumerate_devices(
		ctx, CUBEB_DEVICE_TYPE_OUTPUT | CUBEB_DEVICE_TYPE_INPUT, &col));
	CHECK(col.count == 1, "%zu devices without a microphone", col.count);
	OK(cubeb_device_collection_destroy(ctx, &col));
	CHECK(open_player(ctx, &p, 0, 48000, 1, 0, 480) ==
		      CUBEB_ERROR_DEVICE_UNAVAILABLE,
	      "recording without a microphone");
	end(ctx, "no microphone");
}

static void test_playback(const struct fake_config *cfg, int s16,
			  uint32_t rate, uint32_t ch, uint32_t latency)
{
	cubeb *ctx = begin(cfg);
	struct player p;
	struct fake_stats st;
	unsigned long frames, pos;
	long diff;

	reset(&p);
	OK(open_player(ctx, &p, s16, rate, 0, ch, latency));
	OK(cubeb_stream_set_volume(p.stm, 1.0f));
	sleep_ms(30);
	CHECK(p.callbacks == 0 && p.started == 0, "before start");
	watch(&p);
	OK(cubeb_stream_start(p.stm));
	OK(cubeb_stream_start(p.stm)); /* a second one changes nothing */
	sleep_ms(300);
	check_cpu(700);

	st = stats();
	pos = p.position;
	diff = (long)st.signal_heard - (long)pos;
	CHECK(labs(diff) < (long)rate * 30 / 1000,
	      "heard %lu, position %lu (%u Hz)",
	      (unsigned long)st.signal_heard, pos, rate);
	CHECK(st.signal_heard > rate / 2, "heard %lu in a second",
	      (unsigned long)st.signal_heard);
	CHECK(st.underruns == 0, "%u underruns", st.underruns);
	/* no more than once every 10 ms */
	CHECK(st.latency_requests < 110, "%lu position requests",
	      (unsigned long)st.latency_requests);

	OK(cubeb_stream_stop(p.stm));
	CHECK(p.started == 1 && p.stopped == 1, "states %d %d", p.started,
	      p.stopped);
	frames = p.frames;
	sleep_ms(50);
	pos = p.position;
	st = stats();
	CHECK(st.playing == 0, "still playing after the stop");
	sleep_ms(150);
	CHECK(p.frames == frames, "filled after the stop");
	CHECK(p.position == pos, "position moves after the stop");
	OK(cubeb_stream_stop(p.stm));
	CHECK(p.stopped == 1, "stopped again");

	/* goes on where it was: nothing lost, nothing twice */
	OK(cubeb_stream_start(p.stm));
	sleep_ms(300);
	CHECK(p.position > pos + rate / 10, "position %lu after %lu",
	      (unsigned long)p.position, pos);

	/* the end */
	p.end_at = (long)p.frames + rate / 10;
	CHECK(wait_for(&p.drained, 1, 2000), "not drained");
	st = stats();
	CHECK(st.signal_frames == p.frames, "received %lu of %lu",
	      (unsigned long)st.signal_frames, (unsigned long)p.frames);
	/* the fake counts what is heard up to its last turn */
	CHECK(st.signal_heard + rate * 30 / 1000 >= p.frames,
	      "drained when %lu of %lu were heard",
	      (unsigned long)st.signal_heard, (unsigned long)p.frames);
	sleep_ms(20);
	CHECK(p.position == p.frames, "position %lu of %lu at the end",
	      (unsigned long)p.position, (unsigned long)p.frames);
	unwatch(&p);
	OK(cubeb_stream_stop(p.stm));
	CHECK(p.stopped == 1 && p.drained == 1 && p.errors == 0,
	      "states at the end");
	cubeb_stream_destroy(p.stm);
	end(ctx, "playback");
}

/* Sounds shorter than what the service wants before it begins to play. */
static void test_short(void)
{
	static const long lengths[] = { 0, 1, 200, 441, 5000 };
	cubeb *ctx = begin(&likeos_like);
	uint64_t total = 0;

	for (size_t i = 0; i < sizeof(lengths) / sizeof(lengths[0]); i++) {
		struct player p;
		struct fake_stats st;
		uint64_t pos = 0;

		reset(&p);
		p.end_at = lengths[i];
		OK(open_player(ctx, &p, 1, 44100, 0, 1, 4410));
		OK(cubeb_stream_start(p.stm));
		CHECK(wait_for(&p.drained, 1, 2000), "%ld frames not drained",
		      lengths[i]);
		total += (uint64_t)lengths[i];
		OK(cubeb_stream_get_position(p.stm, &pos));
		CHECK(pos == (uint64_t)lengths[i], "position %lu of %ld",
		      (unsigned long)pos, lengths[i]);
		st = stats();
		CHECK(st.signal_frames == total, "received %lu of %lu",
		      (unsigned long)st.signal_frames, (unsigned long)total);

		/* and once more with the same stream */
		p.end_at = lengths[i] + 1000;
		OK(cubeb_stream_start(p.stm));
		CHECK(wait_for(&p.drained, 2, 2000), "second end");
		total += 1000;
		OK(cubeb_stream_get_position(p.stm, &pos));
		CHECK(pos == (uint64_t)lengths[i] + 1000, "position %lu",
		      (unsigned long)pos);
		CHECK(p.errors == 0 && p.stopped == 0 && p.started == 2,
		      "states");
		cubeb_stream_destroy(p.stm);
	}
	end(ctx, "short");
}

static void test_control_from_callbacks(void)
{
	cubeb *ctx = begin(&fast);
	struct player p;
	unsigned long n;
	uint64_t t;

	/* stop from the data callback, then start again from outside */
	reset(&p);
	p.act = ACT_STOP;
	p.act_at = 3;
	OK(open_player(ctx, &p, 0, 48000, 0, 2, 960));
	OK(cubeb_stream_start(p.stm));
	CHECK(wait_for(&p.stopped, 1, 1000), "stop from the callback");
	CHECK(p.callbacks == 3, "%lu callbacks", (unsigned long)p.callbacks);
	OK(cubeb_stream_start(p.stm));
	sleep_ms(100);
	CHECK(p.callbacks > 3, "started again");
	/* destroy while it plays */
	cubeb_stream_destroy(p.stm);
	n = p.callbacks;
	sleep_ms(50);
	CHECK(p.callbacks == n && !p.in_callback, "callback after destroy");
	CHECK(p.stopped == 1, "state callback from destroy");

	/* stop and start in one callback: goes on */
	reset(&p);
	p.act = ACT_STOP_START;
	p.act_at = 2;
	OK(open_player(ctx, &p, 0, 48000, 0, 2, 960));
	OK(cubeb_stream_start(p.stm));
	sleep_ms(100);
	CHECK(p.callbacks > 3 && p.stopped == 0, "stop and start");
	cubeb_stream_destroy(p.stm);

	/* destroy from the data callback, and when drained */
	reset(&p);
	p.act = ACT_DESTROY;
	p.act_at = 2;
	OK(open_player(ctx, &p, 0, 48000, 0, 2, 960));
	OK(cubeb_stream_start(p.stm));
	sleep_ms(150);
	CHECK(p.callbacks == 2 && p.stopped == 0, "destroy in the callback");
	reset(&p);
	p.end_at = 1000;
	p.destroy_when_drained = 1;
	OK(open_player(ctx, &p, 0, 48000, 0, 2, 960));
	OK(cubeb_stream_start(p.stm));
	CHECK(wait_for(&p.drained, 1, 1000), "drained");
	sleep_ms(50);
	CHECK(stats().streams_open == 0, "%d streams left open",
	      stats().streams_open);

	/* stop and destroy from outside while a callback takes its time */
	for (int i = 0; i < 2; i++) {
		reset(&p);
		p.block_ms = 100;
		OK(open_player(ctx, &p, 0, 48000, 0, 2, 960));
		OK(cubeb_stream_start(p.stm));
		CHECK(wait_for(&p.in_callback, 1, 1000), "in the callback");
		t = fake_now();
		if (i == 0) {
			OK(cubeb_stream_stop(p.stm));
			CHECK(p.stopped == 1, "stopped");
		}
		cubeb_stream_destroy(p.stm);
		t = (fake_now() - t) / MS;
		CHECK(t < 400, "%lu ms", (unsigned long)t);
		CHECK(!p.in_callback, "callback still runs");
	}

	/* the callback fails */
	reset(&p);
	p.act = ACT_ERROR;
	p.act_at = 4;
	OK(open_player(ctx, &p, 0, 48000, 0, 2, 960));
	OK(cubeb_stream_start(p.stm));
	CHECK(wait_for(&p.errors, 1, 1000), "no error state");
	OK(cubeb_stream_stop(p.stm));
	CHECK(p.callbacks == 4 && p.stopped == 0 && p.drained == 0, "states");
	cubeb_stream_destroy(p.stm);

	/* start, stop and destroy at once, many times */
	for (int i = 0; i < 60; i++) {
		reset(&p);
		OK(open_player(ctx, &p, i & 1, 48000, i % 3 == 2 ? 1 : 0, 2,
			       960));
		OK(cubeb_stream_start(p.stm));
		if (i % 4 == 1)
			sleep_ms((unsigned)i % 13);
		if (i % 4 != 3)
			OK(cubeb_stream_stop(p.stm));
		cubeb_stream_destroy(p.stm);
	}
	end(ctx, "control");
}

static void test_volume(void)
{
	cubeb *ctx = begin(&fast);
	struct player p;

	fake_check_signal(0);
	for (int s16 = 0; s16 < 2; s16++) {
		struct fake_stats st;

		reset(&p);
		OK(open_player(ctx, &p, s16, 48000, 0, 2, 960));
		OK(cubeb_stream_set_volume(p.stm, 0.0f));
		OK(cubeb_stream_start(p.stm));
		sleep_ms(100);
		st = stats();
		CHECK(st.last_peak == 0.0f, "peak %f at volume 0",
		      (double)st.last_peak);
		OK(cubeb_stream_set_volume(p.stm, 0.25f));
		sleep_ms(100);
		OK(cubeb_stream_stop(p.stm));
		if (!s16) {
			st = stats();
			CHECK(st.last_peak > 0.0f && st.last_peak <= 0.25f,
			      "peak %f at volume 0.25", (double)st.last_peak);
		}
		cubeb_stream_destroy(p.stm);
	}
	end(ctx, "volume");
}

static void test_restart(void)
{
	cubeb *ctx = begin(&likeos_like);
	struct player p;
	struct fake_stats st;
	unsigned long pos, frames;
	uint64_t t;

	reset(&p);
	OK(open_player(ctx, &p, 0, 48000, 0, 2, 4800));
	watch(&p);
	OK(cubeb_stream_start(p.stm));
	sleep_ms(400);

	/* gone: time goes on, unheard */
	fake_down();
	pos = p.position;
	check_cpu(500);
	CHECK(p.position > pos + 48000 * 3 / 10 &&
		      p.position < pos + 48000 * 8 / 10,
	      "position went from %lu to %lu in 500 ms", pos,
	      (unsigned long)p.position);
	fake_up();
	sleep_ms(1400);
	st = stats();
	CHECK(st.streams_opened == 2 && st.playing == 1,
	      "%u streams opened, %d playing", st.streams_opened, st.playing);
	pos = p.position;
	sleep_ms(300);
	CHECK(p.position > pos + 48000 * 2 / 10, "position moves again");

	/* gone and back while the stream is stopped */
	OK(cubeb_stream_stop(p.stm));
	fake_down();
	fake_up();
	OK(cubeb_stream_start(p.stm));
	sleep_ms(300);
	st = stats();
	CHECK(st.playing == 1, "plays at once after a restart while stopped");

	/* stop while the service is away, start before it is back */
	fake_down();
	sleep_ms(50);
	OK(cubeb_stream_stop(p.stm));
	frames = p.frames;
	pos = p.position;
	sleep_ms(100);
	CHECK(p.frames == frames, "filled after the stop");
	OK(cubeb_stream_start(p.stm));
	sleep_ms(300);
	CHECK(p.position > pos, "goes on by the clock");
	/* the end is reached without the service, too */
	p.end_at = (long)p.frames + 4800;
	CHECK(wait_for(&p.drained, 1, 1500), "not drained without a service");
	unwatch(&p);
	CHECK(p.errors == 0, "error state");
	cubeb_stream_destroy(p.stm);
	fake_up();

	/* a service that hangs is given up after 4 s, and tried again */
	reset(&p);
	OK(open_player(ctx, &p, 0, 48000, 0, 2, 4800));
	watch(&p);
	OK(cubeb_stream_start(p.stm));
	sleep_ms(200);
	fake_hang(1);
	sleep_ms(4600);
	pos = p.position;
	sleep_ms(200);
	CHECK(p.position > pos, "stands still with a hung service");
	fake_hang(0);
	sleep_ms(1200);
	CHECK(stats().playing == 1, "plays again");
	t = fake_now();
	OK(cubeb_stream_stop(p.stm));
	CHECK(fake_now() - t < 300 * MS, "slow stop");
	unwatch(&p);
	cubeb_stream_destroy(p.stm);
	end(ctx, "restart");
}

static void test_capture(void)
{
	cubeb *ctx = begin(&likeos_like);
	struct player p;
	unsigned long n;
	uint32_t lat = 0;

	for (int s16 = 0; s16 < 2; s16++) {
		reset(&p);
		OK(open_player(ctx, &p, s16, s16 ? 16000 : 48000, 1 + s16, 0,
			       960));
		CHECK(stats().captures_running == 0, "records before start");
		OK(cubeb_stream_start(p.stm));
		sleep_ms(500);
		OK(cubeb_stream_get_input_latency(p.stm, &lat));
		CHECK(lat > 0 && lat < 48000 / 10, "input latency %u", lat);
		OK(cubeb_stream_stop(p.stm));
		n = p.in_signal;
		CHECK(n > (s16 ? 16000 : 48000) * 4 / 10u, "%lu frames", n);
		CHECK(p.in_jumps == 0 && p.in_silent == 0,
		      "%lu jumps, %lu silent", (unsigned long)p.in_jumps,
		      (unsigned long)p.in_silent);
		CHECK(stats().captures_running == 0, "records after stop");
		cubeb_stream_destroy(p.stm);
	}

	/* taking less than offered ends the stream */
	reset(&p);
	p.end_at = 5000;
	OK(open_player(ctx, &p, 0, 48000, 2, 0, 960));
	OK(cubeb_stream_start(p.stm));
	CHECK(wait_for(&p.drained, 1, 1000), "not ended");
	CHECK(stats().captures_running == 0, "records after the end");
	cubeb_stream_destroy(p.stm);

	/* the service goes away: silence, then data again */
	reset(&p);
	OK(open_player(ctx, &p, 0, 48000, 1, 0, 960));
	OK(cubeb_stream_start(p.stm));
	sleep_ms(200);
	fake_down();
	check_cpu(800);
	CHECK(p.in_silent > 48000 / 10, "%lu frames of silence",
	      (unsigned long)p.in_silent);
	fake_up();
	p.next_in = 0;
	n = p.in_signal;
	sleep_ms(900);
	OK(cubeb_stream_stop(p.stm));
	CHECK(p.in_signal > n + 48000 / 10, "no data after the restart");
	CHECK(p.errors == 0, "error state");
	cubeb_stream_destroy(p.stm);
	end(ctx, "capture");
}

static void test_duplex(const struct fake_config *cfg)
{
	cubeb *ctx = begin(cfg);
	struct player p;
	struct fake_stats st;
	unsigned long silent, frames;

	reset(&p);
	OK(open_player(ctx, &p, 0, 48000, 1, 2, 960));
	watch(&p);
	OK(cubeb_stream_start(p.stm));
	check_cpu(1000);
	silent = p.in_silent;
	st = stats();
	/* only what fills the output at the start */
	CHECK(silent > 0 && silent < 48000 / 4, "%lu frames without input",
	      silent);
	CHECK(p.in_signal > 48000 * 7 / 10, "%lu recorded frames",
	      (unsigned long)p.in_signal);
	CHECK(p.in_jumps == 0, "%lu input jumps", (unsigned long)p.in_jumps);
	CHECK(st.underruns == 0, "%u underruns", st.underruns);

	/* no input: the output goes on */
	fake_mic_mute(1);
	sleep_ms(300);
	frames = p.frames;
	sleep_ms(400);
	CHECK(p.frames > frames + 48000 / 4, "stands still without input");
	fake_mic_mute(0);
	sleep_ms(300);
	silent = p.in_silent;
	sleep_ms(300);
	CHECK(p.in_silent == silent, "input is back, but not used");
	CHECK(p.in_jumps == 0, "%lu input jumps", (unsigned long)p.in_jumps);

	/* a restart takes both and brings both back */
	fake_down();
	sleep_ms(300);
	frames = p.frames;
	sleep_ms(200);
	CHECK(p.frames > frames, "stands still without the service");
	fake_up();
	sleep_ms(1600);
	st = stats();
	CHECK(st.playing == 1 && st.captures_running == 1,
	      "%d playing, %d recording", st.playing, st.captures_running);

	p.end_at = (long)p.frames + 4800;
	CHECK(wait_for(&p.drained, 1, 1500), "not drained");
	unwatch(&p);
	CHECK(p.errors == 0, "error state");
	cubeb_stream_destroy(p.stm);
	end(ctx, "duplex");
}

static void test_many(void)
{
	enum { N = 12 };
	static struct player p[N];
	cubeb *ctx = begin(&likeos_like);
	struct fake_stats st;

	for (int i = 0; i < N; i++) {
		reset(&p[i]);
		p[i].end_at = 20000 + i * 1000;
		OK(open_player(ctx, &p[i], i & 1, i & 2 ? 48000 : 44100, 0,
			       1 + (uint32_t)i % 2, 4800));
	}
	for (int i = 0; i < N; i++)
		OK(cubeb_stream_start(p[i].stm));
	for (int i = 0; i < N; i++)
		CHECK(wait_for(&p[i].drained, 1, 3000), "stream %d", i);
	st = stats();
	CHECK(st.underruns == 0, "%u underruns", st.underruns);
	for (int i = 0; i < N; i++)
		cubeb_stream_destroy(p[i].stm);
	end(ctx, "many");
}

int main(int argc, char **argv)
{
	const char *part = argc > 2 ? argv[2] : "all";
	int all = strcmp(part, "all") == 0;

	if (argc < 2) {
		fprintf(stderr, "usage: %s SOCKET [1|2]\n", argv[0]);
		return 2;
	}
	snprintf(sock_path, sizeof(sock_path), "%s", argv[1]);
	if (all || strcmp(part, "1") == 0) {
		test_context();
		test_playback(&fast, 0, 48000, 2, 960);
		test_playback(&likeos_like, 0, 48000, 2, 4800);
		test_playback(&likeos_like, 1, 44100, 1, 2205);
		test_playback(&two_at_once, 0, 44100, 2, 4410);
		test_short();
		test_control_from_callbacks();
		test_volume();
	}
	if (all || strcmp(part, "2") == 0) {
		test_restart();
		test_capture();
		test_duplex(&fast);
		test_duplex(&likeos_like);
		test_many();
	}
	printf("thunderbird audio, part %s: %d checks, %d failures\n", part,
	       (int)checks, (int)failures);
	return failures ? 1 : 0;
}

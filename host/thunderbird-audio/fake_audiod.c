/*
 * The fake audio service, see fake_audiod.h.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include <audio/protocol.h>

#include "fake_audiod.h"

#define MAX_CONNS 64
#define DEV_RATE 48000u
#define CAP_CHUNK_NS (10 * MS)

struct conn {
	int fd, kind, dead;
	uint8_t rx[AUDIOD_MAX_PAYLOAD + sizeof(struct aud_header)];
	size_t rx_len;

	int has_stream;
	uint32_t fmt, rate, channels, fb;
	uint64_t buffer, prebuf, fill, credit;
	int paused, prebuffering;
	uint32_t underruns;
	uint64_t received, taken; /* frames */
	uint64_t taken_ns; /* when the device last took some */
	uint64_t signal_end; /* received frames up to the last signal one */
	uint64_t signal_got, signal_heard;
	uint32_t next_value; /* 0: any */

	int cap_open, cap_running;
	uint64_t cap_pos, cap_next_ns, cap_start_ns, cap_start_pos;
};

static struct {
	pthread_t th;
	pthread_mutex_t mu;
	struct fake_config cfg;
	struct sockaddr_un addr;
	int wake[2];
	int listener;
	int stop, hang, mic_mute, check_signal;
	int want_up; /* 1 listen, 0 be gone; done when `is_up' equals it */
	int is_up;
	pthread_cond_t cond;
	uint64_t next_ns;
	struct conn *c[MAX_CONNS];
	int nc;
	uint32_t next_id;
	struct fake_stats st;
} f;

uint64_t fake_now(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void violation(const char *what)
{
	f.st.violations++;
	fprintf(stderr, "  fake audiod: %s\n", what);
}

/* ---- messages out -------------------------------------------------------- */

static void send_msg(struct conn *c, uint32_t type, const void *p,
		     uint32_t len)
{
	static uint8_t buf[sizeof(struct aud_header) + AUDIOD_MAX_PAYLOAD];
	struct aud_header h = { type, len };
	size_t total = sizeof(h) + len, done = 0;

	if (c->dead)
		return;
	memcpy(buf, &h, sizeof(h));
	if (len)
		memcpy(buf + sizeof(h), p, len);
	while (done < total) {
		ssize_t k = send(c->fd, buf + done, total - done,
				 MSG_NOSIGNAL | MSG_DONTWAIT);

		if (k < 0 && errno == EINTR)
			continue;
		if (k < 0 && errno == EAGAIN) {
			struct pollfd pf = { c->fd, POLLOUT, 0 };

			if (poll(&pf, 1, 2000) > 0)
				continue;
			violation("the client stopped reading");
		}
		if (k <= 0) {
			c->dead = 1;
			return;
		}
		done += (size_t)k;
	}
}

static void send_error(struct conn *c, int code, const char *msg)
{
	struct aud_error e;

	memset(&e, 0, sizeof(e));
	e.code = code;
	snprintf(e.message, sizeof(e.message), "%s", msg);
	send_msg(c, AUD_MSG_ERROR, &e, sizeof(e));
}

static void grant(struct conn *c, int force)
{
	uint64_t room = c->buffer - c->fill, n;
	struct aud_request rq;

	if (room <= c->credit)
		return;
	n = room - c->credit;
	n -= n % c->fb;
	if (n == 0 || (!force && n < c->buffer / 4))
		return;
	memset(&rq, 0, sizeof(rq));
	rq.bytes = (uint32_t)n;
	c->credit += n;
	send_msg(c, AUD_MSG_REQUEST, &rq, sizeof(rq));
}

/* ---- the device ----------------------------------------------------------- */

static uint64_t heard_frames(const struct conn *c, uint64_t now)
{
	uint64_t delay = (uint64_t)f.cfg.dev_delay_ms * c->rate / 1000;
	uint64_t since = now > c->taken_ns ? now - c->taken_ns : 0;
	uint64_t burst = (uint64_t)f.cfg.period_ms * f.cfg.burst * c->rate /
			 1000;
	uint64_t in_dev, gone = since * c->rate / 1000000000ull;

	/* A burst is heard over its own length, after the delay. */
	in_dev = burst + delay;
	in_dev = in_dev > gone ? in_dev - gone : 0;
	return c->taken > in_dev ? c->taken - in_dev : 0;
}

static void update_heard(struct conn *c, uint64_t now)
{
	uint64_t heard = heard_frames(c, now);

	/* The signal comes first, silence only at the end. */
	if (heard > c->signal_end)
		heard = c->signal_end;
	if (heard > c->signal_heard) {
		f.st.signal_heard += heard - c->signal_heard;
		c->signal_heard = heard;
	}
}

static void device_turn(uint64_t t)
{
	for (int i = 0; i < f.nc; i++) {
		struct conn *c = f.c[i];
		uint64_t want, take;

		if (c->dead || !c->has_stream || c->paused || c->prebuffering)
			continue;
		update_heard(c, t);
		want = (uint64_t)c->rate * f.cfg.period_ms * f.cfg.burst /
		       1000 * c->fb;
		take = c->fill < want ? c->fill : want;
		c->fill -= take;
		c->taken += take / c->fb;
		c->taken_ns = t;
		if (take < want) {
			c->underruns++;
			f.st.underruns++;
			c->prebuffering = 1;
		}
		grant(c, c->prebuffering);
	}
}

static void device_catch_up(uint64_t now)
{
	while (now >= f.next_ns) {
		if (!f.hang)
			device_turn(f.next_ns);
		f.next_ns += (uint64_t)f.cfg.period_ms * f.cfg.burst * MS;
	}
}

static void mic_turn(struct conn *c, uint64_t now)
{
	static uint8_t buf[AUDIOD_MAX_PAYLOAD];
	uint32_t frames = c->rate / 100;

	while (c->cap_running && !c->dead && now >= c->cap_next_ns) {
		struct aud_capture_data h;
		uint8_t *p = buf + sizeof(h);

		c->cap_next_ns += CAP_CHUNK_NS;
		if (f.mic_mute) {
			c->cap_start_ns += CAP_CHUNK_NS;
			continue;
		}
		memset(&h, 0, sizeof(h));
		h.position = c->cap_pos;
		h.timestamp_ns = c->cap_start_ns +
				 (c->cap_pos - c->cap_start_pos) *
					 1000000000ull / c->rate;
		h.frames = frames;
		memcpy(buf, &h, sizeof(h));
		for (uint32_t i = 0; i < frames * c->channels; i++) {
			uint32_t v = signal_value(c->cap_pos + i / c->channels);

			if (c->fmt == AUD_FMT_F32_LE) {
				float x = (float)v / SIGNAL_WRAP;

				memcpy(p + i * 4, &x, 4);
			} else {
				int16_t x = (int16_t)v;

				memcpy(p + i * 2, &x, 2);
			}
		}
		send_msg(c, AUD_MSG_CAPTURE_DATA, buf,
			 (uint32_t)sizeof(h) + frames * c->fb);
		c->cap_pos += frames;
	}
}

/* ---- messages in ------------------------------------------------------------ */

static void take_data(struct conn *c, const uint8_t *p, uint32_t len)
{
	float peak = 0.0f;

	if (len % c->fb || len > c->credit) {
		violation("DATA in parts of frames or beyond the credit");
		c->dead = 1;
		return;
	}
	c->credit -= len;
	c->fill += len;
	for (uint32_t at = 0; at < len; at += c->fb) {
		uint32_t v;

		c->received++;
		if (c->fmt == AUD_FMT_F32_LE) {
			float x;

			memcpy(&x, p + at, 4);
			if (fabsf(x) > peak)
				peak = fabsf(x);
			v = (uint32_t)lrintf(x * SIGNAL_WRAP);
		} else {
			int16_t x;

			memcpy(&x, p + at, 2);
			v = (uint32_t)x;
		}
		if (!f.check_signal)
			continue;
		if (v == 0) {
			/* silence: allowed after the end */
			continue;
		}
		if (c->signal_end + 1 != c->received && c->signal_end)
			f.st.jumps++; /* silence inside the signal */
		if (c->next_value && v != c->next_value) {
			if (f.st.jumps++ == 0)
				fprintf(stderr,
					"  fake audiod: frame %u, wanted %u\n",
					v, c->next_value);
		}
		c->next_value = v == SIGNAL_WRAP - 1 ? 1 : v + 1;
		c->signal_end = c->received;
		f.st.signal_frames++;
	}
	f.st.last_peak = peak;
	if (c->prebuffering && c->fill >= c->prebuf)
		c->prebuffering = 0;
}

static void open_stream(struct conn *c, const uint8_t *p, uint32_t len)
{
	struct aud_stream_open o;
	struct aud_stream_opened rep;
	uint32_t ms;

	if (len != sizeof(o) || c->has_stream) {
		violation("bad STREAM_OPEN");
		c->dead = 1;
		return;
	}
	memcpy(&o, p, sizeof(o));
	c->fmt = o.format;
	c->rate = o.rate;
	c->channels = o.channels;
	c->fb = (o.format == AUD_FMT_F32_LE ? 4 : 2) * o.channels;
	if ((o.format != AUD_FMT_F32_LE && o.format != AUD_FMT_S16_LE) ||
	    !(o.flags & AUD_STREAM_START_PAUSED) || o.buffer_ms < 20)
		violation("unexpected STREAM_OPEN");
	ms = o.buffer_ms;
	if (ms < 2 * f.cfg.period_ms)
		ms = 2 * f.cfg.period_ms;
	c->has_stream = 1;
	c->buffer = (uint64_t)o.rate * ms / 1000 * c->fb;
	if (c->buffer < AUDIOD_MAX_PAYLOAD / 4)
		c->buffer = AUDIOD_MAX_PAYLOAD / 4 / c->fb * c->fb;
	c->prebuf = (uint64_t)o.rate * 30 / 1000 * c->fb;
	if (c->prebuf > c->buffer / 2)
		c->prebuf = c->buffer / 2 / c->fb * c->fb;
	c->credit = c->buffer;
	c->paused = 1;
	c->prebuffering = 1;
	f.st.streams_opened++;
	memset(&rep, 0, sizeof(rep));
	rep.stream_id = ++f.next_id;
	rep.buffer_bytes = rep.request_bytes = (uint32_t)c->buffer;
	send_msg(c, AUD_MSG_STREAM_OPEN, &rep, sizeof(rep));
}

static void send_latency(struct conn *c)
{
	struct aud_latency l;
	uint64_t now = fake_now();

	update_heard(c, now);
	memset(&l, 0, sizeof(l));
	l.played_frames = heard_frames(c, now);
	l.latency_us = (c->received - l.played_frames) * 1000000 / c->rate;
	l.timestamp_ns = now;
	l.underruns = c->underruns;
	f.st.latency_requests++;
	send_msg(c, AUD_MSG_GET_LATENCY, &l, sizeof(l));
}

static void open_capture(struct conn *c, const uint8_t *p, uint32_t len)
{
	struct aud_capture_open o;
	struct aud_capture_opened rep;

	if (len != sizeof(o) || c->cap_open) {
		violation("bad CAPTURE_OPEN");
		c->dead = 1;
		return;
	}
	memcpy(&o, p, sizeof(o));
	c->cap_open = 1;
	c->fmt = o.format;
	c->rate = o.rate;
	c->channels = o.channels;
	c->fb = (o.format == AUD_FMT_F32_LE ? 4 : 2) * o.channels;
	f.st.captures_opened++;
	memset(&rep, 0, sizeof(rep));
	rep.stream_id = ++f.next_id;
	rep.period_frames = o.rate / 100;
	rep.buffer_bytes = o.rate / 5 * c->fb;
	send_msg(c, AUD_MSG_CAPTURE_OPEN, &rep, sizeof(rep));
}

static void control_msg(struct conn *c, uint32_t type)
{
	if (type == AUD_MSG_GET_SERVER_INFO) {
		struct aud_server_info si;

		memset(&si, 0, sizeof(si));
		si.version = AUDIOD_PROTOCOL_VERSION;
		si.rate = DEV_RATE;
		si.channels = 2;
		si.format = AUD_FMT_S16_LE;
		si.period_frames = DEV_RATE / 1000 * f.cfg.period_ms;
		si.periods = 4;
		snprintf(si.card_name, sizeof(si.card_name), "Fake Card");
		send_msg(c, type, &si, sizeof(si));
		return;
	}
	if (type == AUD_MSG_GET_CAPTURE_INFO) {
		struct aud_capture_info ci;

		memset(&ci, 0, sizeof(ci));
		ci.present = f.cfg.has_mic ? 1 : 0;
		ci.rate = DEV_RATE;
		ci.channels = 2;
		ci.format = AUD_FMT_S16_LE;
		snprintf(ci.card_name, sizeof(ci.card_name), "Fake Card");
		send_msg(c, type, &ci, sizeof(ci));
		return;
	}
	violation("unexpected control request");
	c->dead = 1;
}

static void capture_msg(struct conn *c, uint32_t type, const uint8_t *p,
			uint32_t len)
{
	switch (type) {
	case AUD_MSG_CAPTURE_OPEN:
		open_capture(c, p, len);
		return;
	case AUD_MSG_CAPTURE_START:
		if (!f.cfg.has_mic) {
			send_error(c, -ENODEV, "no capture device");
			return;
		}
		c->cap_running = 1;
		c->cap_start_ns = fake_now();
		c->cap_start_pos = c->cap_pos;
		c->cap_next_ns = c->cap_start_ns + CAP_CHUNK_NS;
		send_msg(c, AUD_MSG_OK, NULL, 0);
		return;
	case AUD_MSG_CAPTURE_STOP:
		c->cap_running = 0;
		send_msg(c, AUD_MSG_OK, NULL, 0);
		return;
	default:
		violation("unexpected capture request");
		c->dead = 1;
	}
}

static void message(struct conn *c, uint32_t type, const uint8_t *p,
		    uint32_t len)
{
	/* What is due happens first, so that the answers fit the device even
	 * when this thread runs late. */
	device_catch_up(fake_now());

	if (c->kind == 0) {
		struct aud_hello h;
		struct aud_hello_reply rep;

		if (type != AUD_MSG_HELLO || len != sizeof(h)) {
			violation("no HELLO first");
			c->dead = 1;
			return;
		}
		memcpy(&h, p, sizeof(h));
		c->kind = (int)h.kind;
		memset(&rep, 0, sizeof(rep));
		rep.version = AUDIOD_PROTOCOL_VERSION;
		rep.client_id = ++f.next_id;
		rep.rate = DEV_RATE;
		rep.channels = 2;
		rep.format = AUD_FMT_S16_LE;
		send_msg(c, AUD_MSG_HELLO, &rep, sizeof(rep));
		return;
	}
	if (c->kind == AUD_CLIENT_CONTROL) {
		control_msg(c, type);
		return;
	}
	if (c->kind == AUD_CLIENT_CAPTURE) {
		capture_msg(c, type, p, len);
		return;
	}
	if (type == AUD_MSG_STREAM_OPEN) {
		open_stream(c, p, len);
		return;
	}
	if (!c->has_stream) {
		violation("stream request without a stream");
		c->dead = 1;
		return;
	}
	switch (type) {
	case AUD_MSG_DATA:
		take_data(c, p, len);
		return;
	case AUD_MSG_PAUSE:
		c->paused = 1;
		send_msg(c, AUD_MSG_OK, NULL, 0);
		return;
	case AUD_MSG_RESUME:
		c->paused = 0;
		send_msg(c, AUD_MSG_OK, NULL, 0);
		return;
	case AUD_MSG_GET_LATENCY:
		send_latency(c);
		return;
	case AUD_MSG_STREAM_CLOSE:
		c->paused = 1;
		return;
	default:
		violation("unexpected stream request");
		c->dead = 1;
	}
}

static void receive(struct conn *c)
{
	for (;;) {
		ssize_t k = recv(c->fd, c->rx + c->rx_len,
				 sizeof(c->rx) - c->rx_len, MSG_DONTWAIT);
		size_t at = 0;

		if (k < 0 && errno == EINTR)
			continue;
		if (k < 0 && errno == EAGAIN)
			return;
		if (k <= 0) {
			c->dead = 1;
			return;
		}
		c->rx_len += (size_t)k;
		while (!c->dead) {
			struct aud_header h;

			if (c->rx_len - at < sizeof(h))
				break;
			memcpy(&h, c->rx + at, sizeof(h));
			if (h.len > AUDIOD_MAX_PAYLOAD) {
				violation("message too long");
				c->dead = 1;
				break;
			}
			if (c->rx_len - at < sizeof(h) + h.len)
				break;
			message(c, h.type, c->rx + at + sizeof(h), h.len);
			at += sizeof(h) + h.len;
		}
		if (c->dead)
			return;
		memmove(c->rx, c->rx + at, c->rx_len - at);
		c->rx_len -= at;
	}
}

/* ---- the service's thread ------------------------------------------------------ */

static void free_conn(struct conn *c)
{
	if (c->has_stream)
		update_heard(c, fake_now());
	close(c->fd);
	free(c);
}

static void set_up(int up)
{
	if (up) {
		f.listener = socket(AF_UNIX,
				    SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK,
				    0);
		if (f.listener < 0 ||
		    bind(f.listener, (struct sockaddr *)&f.addr,
			 sizeof(f.addr)) < 0 ||
		    listen(f.listener, 32) < 0) {
			perror("fake audiod");
			abort();
		}
	} else {
		close(f.listener);
		f.listener = -1;
		unlink(f.addr.sun_path);
		for (int i = 0; i < f.nc; i++)
			free_conn(f.c[i]);
		f.nc = 0;
	}
	f.is_up = up;
	pthread_cond_broadcast(&f.cond);
}

static void *service(void *arg)
{
	(void)arg;
	pthread_mutex_lock(&f.mu);
	f.next_ns = fake_now();
	while (!f.stop) {
		struct pollfd pf[MAX_CONNS + 2];
		uint64_t now;
		int n = 0, first, timeout;

		if (f.is_up != f.want_up)
			set_up(f.want_up);
		for (int i = 0; i < f.nc;) {
			if (f.c[i]->dead) {
				free_conn(f.c[i]);
				f.c[i] = f.c[--f.nc];
			} else {
				i++;
			}
		}
		now = fake_now();
		device_catch_up(now);
		for (int i = 0; i < f.nc; i++)
			mic_turn(f.c[i], now);

		pf[n++] = (struct pollfd){ f.wake[0], POLLIN, 0 };
		pf[n++] = (struct pollfd){ f.listener, POLLIN, 0 };
		first = n;
		for (int i = 0; i < f.nc; i++)
			pf[n++] = (struct pollfd){ f.c[i]->fd, POLLIN, 0 };
		timeout = f.next_ns > now ? (int)((f.next_ns - now) / MS) + 1 :
					    0;
		if (timeout > 5)
			timeout = 5;
		pthread_mutex_unlock(&f.mu);
		poll(pf, (nfds_t)n, timeout);
		pthread_mutex_lock(&f.mu);
		if (pf[0].revents) {
			char b[16];

			while (read(f.wake[0], b, sizeof(b)) > 0)
				;
		}
		/* Only this thread changes the table. */
		for (int i = first; i < n; i++)
			if (pf[i].revents)
				receive(f.c[i - first]);
		while (f.listener >= 0 && f.nc < MAX_CONNS) {
			int fd = accept4(f.listener, NULL, NULL, SOCK_CLOEXEC);
			struct conn *c;

			if (fd < 0)
				break;
			c = calloc(1, sizeof(*c));
			if (!c)
				abort();
			c->fd = fd;
			f.c[f.nc++] = c;
		}
	}
	if (f.is_up)
		set_up(0);
	pthread_mutex_unlock(&f.mu);
	return NULL;
}

static void poke(void)
{
	char b = 1;

	if (write(f.wake[1], &b, 1) < 0) {
		/* full: it wakes up anyway */
	}
}

static void want_up(int up)
{
	pthread_mutex_lock(&f.mu);
	f.want_up = up;
	poke();
	while (f.is_up != up)
		pthread_cond_wait(&f.cond, &f.mu);
	pthread_mutex_unlock(&f.mu);
}

void fake_down(void)
{
	want_up(0);
}

void fake_up(void)
{
	want_up(1);
}

void fake_start(const char *path, const struct fake_config *cfg)
{
	memset(&f, 0, sizeof(f));
	f.cfg = *cfg;
	f.check_signal = 1;
	f.listener = -1;
	f.addr.sun_family = AF_UNIX;
	snprintf(f.addr.sun_path, sizeof(f.addr.sun_path), "%s", path);
	pthread_mutex_init(&f.mu, NULL);
	pthread_cond_init(&f.cond, NULL);
	if (pipe2(f.wake, O_NONBLOCK | O_CLOEXEC) < 0 ||
	    pthread_create(&f.th, NULL, service, NULL) != 0)
		abort();
	fake_up();
}

void fake_stop(void)
{
	pthread_mutex_lock(&f.mu);
	f.stop = 1;
	pthread_mutex_unlock(&f.mu);
	poke();
	pthread_join(f.th, NULL);
	close(f.wake[0]);
	close(f.wake[1]);
	pthread_cond_destroy(&f.cond);
	pthread_mutex_destroy(&f.mu);
}

static void set_flag(int *flag, int v)
{
	pthread_mutex_lock(&f.mu);
	*flag = v;
	pthread_mutex_unlock(&f.mu);
}

void fake_hang(int on)
{
	set_flag(&f.hang, on);
}

void fake_mic_mute(int on)
{
	set_flag(&f.mic_mute, on);
}

void fake_check_signal(int on)
{
	set_flag(&f.check_signal, on);
}

void fake_get(struct fake_stats *st)
{
	pthread_mutex_lock(&f.mu);
	for (int i = 0; i < f.nc; i++)
		if (f.c[i]->has_stream)
			update_heard(f.c[i], fake_now());
	*st = f.st;
	st->streams_open = 0;
	st->captures_running = 0;
	st->playing = 0;
	for (int i = 0; i < f.nc; i++) {
		st->streams_open += f.c[i]->has_stream && !f.c[i]->dead;
		st->captures_running += f.c[i]->cap_running && !f.c[i]->dead;
		st->playing += f.c[i]->has_stream && !f.c[i]->dead &&
			       !f.c[i]->paused;
	}
	pthread_mutex_unlock(&f.mu);
}

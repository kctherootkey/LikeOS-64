// libaudio capture streams: connect to audiod, open a recording stream, and
// keep what it sends until the program reads it.
//
// The service pushes CAPTURE_DATA messages as the device records; every
// one carries the position of its first frame (frames since the stream was
// opened) and the monotonic time it was recorded.  They are taken off the
// socket whenever the library reads from it -- in la_capture_process(),
// la_capture_read() and while waiting for any reply -- and kept in a ring
// together with a small queue of segments that remember each message's
// position and time, so every read can say when its first frame was
// recorded.
//
// A program that reads too slowly never makes this grow: once the ring is
// full the oldest frames are dropped (the newest are what a live recording
// wants), and that is counted like the drops the service itself reports
// through the position jumping ahead.
//
// Copyright (C) 2026 The LikeOS Project

#define _GNU_SOURCE

#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "la_internal.h"

#ifndef SSIZE_MAX
#define SSIZE_MAX LONG_MAX
#endif

/* Message segments remembered at once; more are merged by dropping the
 * oldest data, which only a reader far behind ever sees. */
#define LAI_CAP_SEGS 512
#define LAI_CAP_DEFAULT_MS 200
#define LAI_CAP_MAX_MS 2000

struct lai_cap_seg {
	uint64_t pos; /* position of its first unread frame */
	uint64_t ts_ns; /* when that frame was recorded */
	uint32_t frames; /* unread frames left in it */
};

struct la_capture {
	struct lai_conn conn;

	la_format fmt;
	uint32_t frame_bytes;
	int nonblock;
	int running;

	uint32_t stream_id;
	uint32_t period_frames;
	uint32_t server_buffer;

	/* recorded frames waiting to be read */
	uint8_t *ring;
	size_t ring_frames; /* capacity */
	size_t rd; /* first unread frame */
	size_t used; /* unread frames */
	struct lai_cap_seg seg[LAI_CAP_SEGS];
	unsigned seg_head, seg_count;

	uint64_t next_pos; /* expected position of the next message */
	int have_pos;
	uint64_t read_pos; /* position of the next frame to be read */
	uint64_t lost_frames;
	uint32_t local_overruns;
	uint32_t server_overruns;
};

/* ============================================================================
 * The ring
 * ========================================================================== */

static uint64_t frames_to_ns(const la_capture *c, uint64_t frames)
{
	return frames * 1000000000ull / c->fmt.rate;
}

/* Forget the oldest `n' unread frames (n <= used). */
static void ring_drop(la_capture *c, size_t n)
{
	c->rd = (c->rd + n) % c->ring_frames;
	c->used -= n;
	while (n && c->seg_count) {
		struct lai_cap_seg *s = &c->seg[c->seg_head];
		uint32_t k = n < s->frames ? (uint32_t)n : s->frames;

		s->frames -= k;
		s->pos += k;
		s->ts_ns += frames_to_ns(c, k);
		n -= k;
		if (s->frames == 0) {
			c->seg_head = (c->seg_head + 1) % LAI_CAP_SEGS;
			c->seg_count--;
		}
	}
	if (c->seg_count)
		c->read_pos = c->seg[c->seg_head].pos;
}

static void ring_clear(la_capture *c)
{
	c->rd = 0;
	c->used = 0;
	c->seg_head = 0;
	c->seg_count = 0;
}

/* Keep `frames' frames recorded from position `pos' at time `ts'. */
static void ring_put(la_capture *c, const uint8_t *data, uint32_t frames,
		     uint64_t pos, uint64_t ts)
{
	size_t fb = c->frame_bytes;
	size_t lost = 0;

	if (frames > c->ring_frames) {
		/* more than everything we hold: keep the newest part */
		size_t skip = frames - c->ring_frames;

		data += skip * fb;
		pos += skip;
		ts += frames_to_ns(c, skip);
		lost += skip;
		frames = (uint32_t)c->ring_frames;
	}
	if (c->used + frames > c->ring_frames) {
		size_t n = c->used + frames - c->ring_frames;

		ring_drop(c, n);
		lost += n;
	}
	if (c->seg_count == LAI_CAP_SEGS) {
		size_t n = c->seg[c->seg_head].frames;

		ring_drop(c, n);
		lost += n;
	}
	if (lost) {
		c->lost_frames += lost;
		if (c->local_overruns != UINT32_MAX)
			c->local_overruns++;
	}

	size_t wr = (c->rd + c->used) % c->ring_frames;
	size_t first = c->ring_frames - wr;

	if (first > frames)
		first = frames;
	memcpy(c->ring + wr * fb, data, first * fb);
	if (frames > first)
		memcpy(c->ring, data + first * fb, (frames - first) * fb);
	c->used += frames;

	struct lai_cap_seg *s =
		&c->seg[(c->seg_head + c->seg_count) % LAI_CAP_SEGS];
	s->pos = pos;
	s->ts_ns = ts;
	s->frames = frames;
	if (c->seg_count == 0)
		c->read_pos = pos;
	c->seg_count++;
}

/* ============================================================================
 * Messages from the service
 * ========================================================================== */

static int capture_async(void *ctx, const struct lai_msg *m)
{
	la_capture *c = ctx;
	struct aud_capture_data h;

	if (m->type != AUD_MSG_CAPTURE_DATA)
		return 0;
	if (m->len < sizeof(h))
		return -EPROTO;
	memcpy(&h, m->payload, sizeof(h));
	if (h.frames == 0 ||
	    (uint64_t)h.frames * c->frame_bytes != m->len - sizeof(h))
		return -EPROTO;
	if (!c->running || !c->ring)
		return 1; /* stopped meanwhile: not wanted */

	if (c->have_pos && h.position != c->next_pos) {
		/* the service dropped data for us (or the position went
		 * back, which only a confused service does: taken as is) */
		if (h.position > c->next_pos)
			c->lost_frames += h.position - c->next_pos;
	}
	c->next_pos = h.position + h.frames;
	c->have_pos = 1;
	c->server_overruns = h.overruns;
	ring_put(c, m->payload + sizeof(h), h.frames, h.position,
		 h.timestamp_ns);
	return 1;
}

/* ============================================================================
 * Opening and closing
 * ========================================================================== */

static void capture_free(la_capture *c)
{
	if (!c)
		return;
	lai_conn_destroy(&c->conn);
	free(c->ring);
	free(c);
}

la_capture *lai_capture_open_fd(int fd, const la_format *fmt,
				const la_capture_options *opt, int *err)
{
	struct aud_capture_open o;
	struct aud_capture_opened rep;
	const uint8_t *p;
	uint32_t plen, ms;
	la_capture *c;
	const char *sname;
	int r;

	if (err)
		*err = 0;
	r = lai_check_format(fmt);
	if (r == 0 && opt && (opt->flags & ~(uint32_t)LA_OPT_NONBLOCK))
		r = -EINVAL;
	if (r < 0) {
		if (fd >= 0)
			close(fd);
		goto fail_noalloc;
	}
	c = calloc(1, sizeof(*c));
	if (!c) {
		if (fd >= 0)
			close(fd);
		r = -ENOMEM;
		goto fail_noalloc;
	}
	r = lai_conn_init(&c->conn, fd, capture_async, c);
	if (r < 0) {
		free(c);
		goto fail_noalloc;
	}
	c->fmt = *fmt;
	c->frame_bytes = la_frame_bytes(fmt);
	c->nonblock = opt && (opt->flags & LA_OPT_NONBLOCK);

	ms = opt && opt->buffer_ms ? opt->buffer_ms : LAI_CAP_DEFAULT_MS;
	if (ms > LAI_CAP_MAX_MS)
		ms = LAI_CAP_MAX_MS;

	r = lai_conn_hello(&c->conn, AUD_CLIENT_CAPTURE,
			   opt ? opt->app_name : NULL);
	if (r == -EPIPE || r == -ECONNRESET)
		r = -ENOTSUP; /* a service that only plays */
	if (r < 0)
		goto fail;

	memset(&o, 0, sizeof(o));
	o.format = fmt->format;
	o.rate = fmt->rate;
	o.channels = fmt->channels;
	o.buffer_ms = ms;
	sname = opt && opt->stream_name ? opt->stream_name :
		opt && opt->app_name	? opt->app_name :
					  lai_program_name();
	lai_copy_name(o.name, sizeof(o.name), sname);
	r = lai_conn_request(&c->conn, AUD_MSG_CAPTURE_OPEN, &o, sizeof(o),
			     AUD_MSG_CAPTURE_OPEN, sizeof(rep), sizeof(rep), &p,
			     &plen, c->conn.reply_timeout_ms);
	if (r < 0)
		goto fail;
	memcpy(&rep, p, sizeof(rep));
	c->stream_id = rep.stream_id;
	c->period_frames = rep.period_frames;
	c->server_buffer = rep.buffer_bytes;

	/* what the caller asked to be held, and never less than one
	 * message can carry */
	uint64_t frames = (uint64_t)fmt->rate * ms / 1000u;
	uint64_t msg_frames = AUDIOD_MAX_PAYLOAD / c->frame_bytes;

	if (frames < msg_frames)
		frames = msg_frames;
	c->ring_frames = (size_t)frames;
	c->ring = malloc(c->ring_frames * c->frame_bytes);
	if (!c->ring) {
		r = -ENOMEM;
		goto fail;
	}
	return c;

fail:
	capture_free(c);
fail_noalloc:
	if (err)
		*err = r;
	return NULL;
}

LA_EXPORT la_capture *la_capture_open(const la_format *fmt,
				      const la_capture_options *opt, int *err)
{
	int fd, r;

	if (err)
		*err = 0;
	r = lai_check_format(fmt);
	if (r == 0 && opt && (opt->flags & ~(uint32_t)LA_OPT_NONBLOCK))
		r = -EINVAL;
	if (r == 0)
		r = lai_connect(AUDIOD_SOCKET_PATH, &fd);
	if (r < 0) {
		if (err)
			*err = r;
		return NULL;
	}
	return lai_capture_open_fd(fd, fmt, opt, err);
}

LA_EXPORT void la_capture_close(la_capture *c)
{
	/* closing the socket ends the stream; nothing to say first */
	capture_free(c);
}

/* ============================================================================
 * Control
 * ========================================================================== */

static int capture_usable(la_capture *c)
{
	int e;

	if (!c)
		return -EBADF;
	if (c->conn.dead)
		return c->conn.dead;
	e = lai_conn_take_async_err(&c->conn);
	if (e)
		return e;
	return 0;
}

LA_EXPORT int la_capture_start(la_capture *c)
{
	int r = capture_usable(c);

	if (r < 0)
		return r;
	if (c->running)
		return 0;
	/* set first: data may follow the OK in the same read */
	c->running = 1;
	r = lai_conn_request(&c->conn, AUD_MSG_CAPTURE_START, NULL, 0,
			     AUD_MSG_OK, 0, 0, NULL, NULL,
			     c->conn.reply_timeout_ms);
	if (r < 0)
		c->running = 0;
	return r;
}

LA_EXPORT int la_capture_stop(la_capture *c)
{
	int r = capture_usable(c);

	if (r < 0)
		return r;
	r = lai_conn_request(&c->conn, AUD_MSG_CAPTURE_STOP, NULL, 0,
			     AUD_MSG_OK, 0, 0, NULL, NULL,
			     c->conn.reply_timeout_ms);
	/* after the OK no more data comes; what is here is dropped */
	c->running = 0;
	ring_clear(c);
	return r;
}

/* ============================================================================
 * Reading
 * ========================================================================== */

LA_EXPORT int la_capture_process(la_capture *c)
{
	int r = capture_usable(c);

	if (r < 0)
		return r;
	r = lai_conn_pump(&c->conn);
	/* data that came in with the end of the connection is still good */
	if (r < 0 && c->used == 0)
		return r;
	return lai_conn_take_async_err(&c->conn);
}

LA_EXPORT ssize_t la_capture_available(la_capture *c)
{
	int r;

	if (!c)
		return -EBADF;
	r = la_capture_process(c);
	if (r < 0 && c->used == 0)
		return r;
	return (ssize_t)(c->used * c->frame_bytes);
}

LA_EXPORT ssize_t la_capture_read(la_capture *c, void *buf, size_t bytes,
				  uint64_t *timestamp_ns)
{
	size_t fb, want, first;
	uint64_t last_data;
	int r;

	if (!c)
		return -EBADF;
	if (bytes && !buf)
		return -EINVAL;
	fb = c->frame_bytes;
	if (bytes > (size_t)SSIZE_MAX)
		bytes = (size_t)SSIZE_MAX;
	want = bytes / fb;
	if (want == 0)
		return bytes ? -EINVAL : 0;

	r = la_capture_process(c);
	if (r < 0 && c->used == 0)
		return r;
	last_data = lai_now_ms();
	while (c->used == 0) {
		int left;

		if (c->nonblock)
			return -EAGAIN;
		if (!c->running)
			return -EINVAL; /* nothing will ever come */
		left = (int)(LAI_STALL_TIMEOUT_MS -
			     (lai_now_ms() - last_data));
		if (left <= 0)
			return -ETIMEDOUT;
		r = lai_conn_wait(&c->conn, left);
		if (r < 0 && c->used == 0)
			return r;
		if (c->conn.async_err && c->used == 0)
			return lai_conn_take_async_err(&c->conn);
	}

	if (want > c->used)
		want = c->used;
	if (timestamp_ns)
		*timestamp_ns = c->seg_count ? c->seg[c->seg_head].ts_ns : 0;
	first = c->ring_frames - c->rd;
	if (first > want)
		first = want;
	memcpy(buf, c->ring + c->rd * fb, first * fb);
	if (want > first)
		memcpy((uint8_t *)buf + first * fb, c->ring,
		       (want - first) * fb);
	ring_drop(c, want);
	if (c->seg_count == 0)
		c->read_pos = c->next_pos;
	return (ssize_t)(want * fb);
}

/* ============================================================================
 * Queries
 * ========================================================================== */

LA_EXPORT int la_capture_fd(la_capture *c)
{
	if (!c || c->conn.fd < 0)
		return -EBADF;
	return c->conn.fd;
}

LA_EXPORT uint64_t la_capture_lost_frames(la_capture *c)
{
	return c ? c->lost_frames : 0;
}

LA_EXPORT uint32_t la_capture_overruns(la_capture *c)
{
	uint64_t n;

	if (!c)
		return 0;
	n = (uint64_t)c->local_overruns + c->server_overruns;
	return n > UINT32_MAX ? UINT32_MAX : (uint32_t)n;
}

LA_EXPORT uint64_t la_capture_position(la_capture *c)
{
	return c ? c->read_pos : 0;
}

LA_EXPORT uint32_t la_capture_id(la_capture *c)
{
	return c ? c->stream_id : 0;
}

LA_EXPORT const char *la_capture_errmsg(la_capture *c)
{
	if (!c)
		return "";
	return c->conn.err_msg;
}

struct lai_conn *lai_capture_conn(la_capture *c)
{
	return c ? &c->conn : NULL;
}

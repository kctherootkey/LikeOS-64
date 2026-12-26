// audiod capture conversion: recorded device frames into the format, rate
// and channel layout of one capture client (see struct cap_pipe in dsp.h).
//
// Pure computation with no system dependencies, like the rest of the
// signal path, so the host tests run it under the sanitizers.
//
// Copyright (C) 2026 The LikeOS Project

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "dsp.h"

/* The ring between the device side and the converter: two chunks of
 * device frames, refilled as the converter drains it. */
#define CAP_RING_FRAMES (2 * DSP_CHUNK)

int cap_pipe_init(struct cap_pipe *p, int in_fmt, uint32_t in_rate,
		  int in_ch, int out_fmt, uint32_t out_rate, int out_ch,
		  int quality)
{
	size_t in_fb = sf_bytes(in_fmt) * (size_t)(in_ch > 0 ? in_ch : 0);
	size_t out_sb = sf_bytes(out_fmt);

	memset(p, 0, sizeof(*p));
	if (in_fb == 0 || out_sb == 0 || out_ch < 1 || out_ch > DSP_MAX_CH)
		return -1;
	if (dsp_stream_init(&p->dsp, in_fmt, in_rate, in_ch,
			    CAP_RING_FRAMES * in_fb, out_rate, out_ch,
			    quality) < 0) {
		memset(p, 0, sizeof(*p));
		return -1;
	}
	p->out_fmt = out_fmt;
	p->out_fb = out_sb * (size_t)out_ch;
	p->passthrough = in_fmt == out_fmt && in_rate == out_rate &&
			 in_ch == out_ch;
	dither_init(&p->dither, 1, 0);
	p->acc = malloc((size_t)DSP_CHUNK * (size_t)out_ch * sizeof(float));
	if (!p->acc) {
		cap_pipe_free(p);
		return -1;
	}
	return 0;
}

void cap_pipe_free(struct cap_pipe *p)
{
	dsp_stream_free(&p->dsp);
	free(p->acc);
	memset(p, 0, sizeof(*p));
}

void cap_pipe_reset(struct cap_pipe *p)
{
	dsp_stream_flush(&p->dsp);
}

size_t cap_pipe_out_max(const struct cap_pipe *p, size_t in_frames)
{
	const struct dsp_stream *s = &p->dsp;
	uint64_t held, out;

	if (!s->rate)
		return 0;
	/* what the history may still hold, plus this input, converted and
	 * rounded up, plus a frame of slack for the fractional position */
	held = (uint64_t)in_frames + (uint64_t)s->rs.taps + 2;
	out = (held * s->out_rate + s->rate - 1) / s->rate + 2;
	return (size_t)out;
}

double cap_pipe_held_in(const struct cap_pipe *p)
{
	return dsp_stream_pending_frames(&p->dsp);
}

/* Render what the converter can produce now into `out'. */
static size_t drain(struct cap_pipe *p, uint8_t *out, size_t out_cap)
{
	struct dsp_stream *s = &p->dsp;
	size_t produced = 0;

	while (produced < out_cap) {
		size_t want = out_cap - produced;
		size_t got;

		if (want > DSP_CHUNK)
			want = DSP_CHUNK;
		memset(p->acc, 0, want * (size_t)s->out_ch * sizeof(float));
		got = dsp_stream_mix(s, p->acc, want);
		if (got)
			cv_from_float(p->out_fmt, p->acc,
				      out + produced * p->out_fb,
				      got * (size_t)s->out_ch, &p->dither);
		produced += got;
		if (got < want)
			break;
	}
	return produced;
}

size_t cap_pipe_run(struct cap_pipe *p, const void *in, size_t in_frames,
		    void *out, size_t out_cap)
{
	struct dsp_stream *s = &p->dsp;
	const uint8_t *src = in;
	uint8_t *dst = out;
	size_t done = 0, produced = 0;

	if (!s->frame_bytes || !p->acc)
		return 0;
	if (p->passthrough) {
		size_t n = in_frames < out_cap ? in_frames : out_cap;
		memcpy(out, in, n * p->out_fb);
		return n;
	}
	for (;;) {
		size_t room = ring_space(&s->ring) / s->frame_bytes;
		size_t n = in_frames - done;

		if (n > room)
			n = room;
		if (n) {
			ring_write(&s->ring, src + done * s->frame_bytes,
				   n * s->frame_bytes);
			done += n;
		}
		produced += drain(p, dst + produced * p->out_fb,
				  out_cap - produced);
		if (done == in_frames)
			break;
		if (n == 0 && ring_space(&s->ring) < s->frame_bytes) {
			/* the converter took nothing although its ring is
			 * full: `out' is too small.  Drop the rest rather
			 * than spin. */
			break;
		}
	}
	return produced;
}

/* ---- the microphone's gain -------------------------------------------------- */

float cap_boost_gain(uint32_t boost)
{
	if (boost > 100)
		boost = 100;
	return boost ? powf(10.0f, (float)boost * CAP_BOOST_MAX_DB / 2000.0f)
		     : 1.0f;
}

void cap_gain(int fmt, int channels, void *buf, size_t frames, float from,
	      float to)
{
	float tmp[DSP_MAX_CH * 64];
	size_t fb = sf_bytes(fmt) * (size_t)(channels > 0 ? channels : 0);
	float step = frames ? (to - from) / (float)frames : 0.0f;
	float g = from;
	uint8_t *p = buf;

	if (!fb || channels > DSP_MAX_CH || (from == 1.0f && to == 1.0f))
		return;
	while (frames) {
		size_t n = frames < 64 ? frames : 64;

		cv_to_float(fmt, p, tmp, n * (size_t)channels);
		for (size_t i = 0; i < n; i++) {
			g += step;
			for (int c = 0; c < channels; c++) {
				float *s = &tmp[i * (size_t)channels +
						(size_t)c];
				float v = *s * g;
				*s = v > 1.0f ? 1.0f : v < -1.0f ? -1.0f : v;
			}
		}
		cv_from_float(fmt, tmp, p, n * (size_t)channels, NULL);
		p += n * fb;
		frames -= n;
	}
}

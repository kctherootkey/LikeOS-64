// audiod microphone settings: volume, boost (the amplification in front of
// the volume), mute and which input records.
//
// They belong to the card that records, or would record.  Where it has the
// control, the card does the work; where it has not -- the digital
// microphones of many laptops come without a preamplifier, and some codecs
// without any capture volume -- the recorded samples are scaled here, so
// that every setting works on every machine.  Muting is always done here as
// well: nothing a microphone picks up while muted reaches a program.
//
// A level nobody ever set is left as the card's driver chose it.
//
// Copyright (C) 2026 The LikeOS Project

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <sys/audio.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include "audiod.h"

static float g_gain = 1.0f;

/* ---- the card's controls --------------------------------------------------- */

/* The control node of the card that records, -1 without one. */
static int mic_open(void)
{
#ifdef AUDIOD_HOST_TEST
	return -1; /* never the build machine's own */
#else
	char path[32];
	int card = capture_card();

	if (card < 0)
		return -1;
	dev_mixer_path(card, path, sizeof(path));
	return open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOCTTY);
#endif
}

static void mic_close(int fd)
{
	if (fd >= 0)
		close(fd);
}

/* Read a control.  0 when the card has it and it does something. */
static int hw_get(int fd, uint32_t ctl, struct audio_volume *v)
{
	memset(v, 0, sizeof(*v));
	v->control = ctl;
	if (fd < 0 || ioctl(fd, AUDIO_GETVOL, v) < 0)
		return -1;
	if (v->left > 100)
		v->left = 100;
	if (v->right > 100)
		v->right = 100;
	return v->steps > 1 ? 0 : -1;
}

static void hw_set(int fd, uint32_t ctl, uint32_t level)
{
	struct audio_volume v;

	memset(&v, 0, sizeof(v));
	v.control = ctl;
	v.left = v.right = level;
	if (ioctl(fd, AUDIO_SETVOL, &v) < 0)
		log_warn("the card refused microphone control %u: %s", ctl,
			 strerror(errno));
}

static int32_t gain_db(float g)
{
	return g > 0.0f ? (int32_t)lrintf(2000.0f * log10f(g)) : -12000;
}

static void fill_from(int fd, struct aud_capture_controls *cc)
{
	struct audio_volume v;

	memset(cc, 0, sizeof(*cc));
	cc->mute = srv.mic_mute;
	if (hw_get(fd, AUDIO_CTL_CAPTURE, &v) == 0) {
		cc->flags |= AUD_CAPTURE_HW_VOLUME;
		cc->volume = srv.mic_vol != MIC_UNSET
				     ? srv.mic_vol
				     : (v.left + v.right + 1) / 2;
		cc->volume_db = v.db_left;
		cc->volume_db_min = v.db_min;
		cc->volume_db_max = v.db_max;
	} else {
		cc->volume = srv.mic_vol != MIC_UNSET ? srv.mic_vol : 100;
		cc->volume_db = gain_db(vol_to_gain(cc->volume));
		cc->volume_db_min = gain_db(0.0f);
	}
	if (hw_get(fd, AUDIO_CTL_MIC_BOOST, &v) == 0) {
		cc->flags |= AUD_CAPTURE_HW_BOOST;
		cc->boost = srv.mic_boost != MIC_UNSET ? srv.mic_boost : v.left;
		cc->boost_db = v.db_left;
		cc->boost_db_max = v.db_max;
	} else {
		cc->boost = srv.mic_boost != MIC_UNSET ? srv.mic_boost : 0;
		cc->boost_db = gain_db(cap_boost_gain(cc->boost));
		cc->boost_db_max = CAP_BOOST_MAX_DB * 100;
	}
}

void mic_fill(struct aud_capture_controls *cc)
{
	int fd = mic_open();

	fill_from(fd, cc);
	mic_close(fd);
}

float mic_gain(void)
{
	return g_gain;
}

/* What is left for this side to do. */
static void gain_update(int fd)
{
	struct aud_capture_controls cc;

	fill_from(fd, &cc);
	g_gain = 1.0f;
	if (!(cc.flags & AUD_CAPTURE_HW_VOLUME))
		g_gain *= vol_to_gain(cc.volume);
	if (!(cc.flags & AUD_CAPTURE_HW_BOOST))
		g_gain *= cap_boost_gain(cc.boost);
	if (srv.mic_mute)
		g_gain = 0.0f;
}

static void hw_mute(int fd)
{
	struct audio_mute m;

	if (fd < 0)
		return;
	memset(&m, 0, sizeof(m));
	m.control = AUDIO_CTL_CAPTURE;
	m.mute = srv.mic_mute;
	/* a card without the switch is muted in g_gain alone */
	(void)ioctl(fd, AUDIO_SETMUTE, &m);
}

/* The levels somebody set, on whichever input records now. */
static void hw_levels(int fd)
{
	struct audio_volume v;

	if (srv.mic_vol != MIC_UNSET && hw_get(fd, AUDIO_CTL_CAPTURE, &v) == 0)
		hw_set(fd, AUDIO_CTL_CAPTURE, srv.mic_vol);
	if (srv.mic_boost != MIC_UNSET &&
	    hw_get(fd, AUDIO_CTL_MIC_BOOST, &v) == 0)
		hw_set(fd, AUDIO_CTL_MIC_BOOST, srv.mic_boost);
}

void mic_apply(void)
{
	int fd = mic_open();

	if (fd >= 0) {
		/* the input first: its amplifiers take the levels */
		struct audio_outputs hw;

		memset(&hw, 0, sizeof(hw));
		if (srv.in_mode == OUTSEL_ID &&
		    ioctl(fd, AUDIO_GETINPUTS, &hw) == 0 &&
		    (hw.mode != OUTSEL_ID || hw.selected != srv.in_id)) {
			struct audio_setoutput so;

			memset(&so, 0, sizeof(so));
			so.mode = OUTSEL_ID;
			so.id = srv.in_id;
			/* another card's id: that card has its automatic */
			(void)ioctl(fd, AUDIO_SETINPUT, &so);
		}
		hw_levels(fd);
		hw_mute(fd);
	}
	gain_update(fd);
	mic_close(fd);
}

/* ---- setting ------------------------------------------------------------------- */

static void mic_changed(int fd)
{
	struct aud_capture_controls cc;

	gain_update(fd);
	fill_from(fd, &cc);
	notify_all(AUD_SUB_CAPTURE, AUD_NOTIFY_CAPTURE, cc.volume, cc.boost,
		   cc.mute);
}

static int set_level(uint32_t ctl, uint32_t *where, uint32_t v)
{
	struct audio_volume cur;
	int fd;

	if (v > 100)
		return -EINVAL;
	fd = mic_open();
	*where = v;
	if (hw_get(fd, ctl, &cur) == 0)
		hw_set(fd, ctl, v);
	mic_changed(fd);
	mic_close(fd);
	state_mark_dirty();
	return 0;
}

int mic_set_volume(uint32_t v)
{
	return set_level(AUDIO_CTL_CAPTURE, &srv.mic_vol, v);
}

int mic_set_boost(uint32_t v)
{
	return set_level(AUDIO_CTL_MIC_BOOST, &srv.mic_boost, v);
}

int mic_set_mute(uint32_t mute)
{
	int fd;

	if (mute > 1)
		return -EINVAL;
	fd = mic_open();
	srv.mic_mute = mute;
	hw_mute(fd);
	mic_changed(fd);
	mic_close(fd);
	state_mark_dirty();
	return 0;
}

/* ---- inputs ---------------------------------------------------------------------- */

static void inputs_from(int fd, struct aud_outputs *in)
{
	struct audio_outputs hw;

	memset(in, 0, sizeof(*in));
#ifdef AUDIOD_HOST_TEST
	(void)fd;
	(void)hw;
	in->count = 1;
	in->mode = srv.in_mode;
	in->selected = srv.in_id;
	in->out[0].id = 1;
	in->out[0].present = in->out[0].active = 1;
	snprintf(in->out[0].name, sizeof(in->out[0].name), "Test signal");
#else
	memset(&hw, 0, sizeof(hw));
	if (fd < 0 || ioctl(fd, AUDIO_GETINPUTS, &hw) < 0)
		return;
	in->count = hw.count > AUD_MAX_OUTPUTS ? AUD_MAX_OUTPUTS : hw.count;
	in->mode = hw.mode;
	in->selected = hw.selected;
	for (uint32_t i = 0; i < in->count; i++) {
		struct aud_output *o = &in->out[i];

		o->id = hw.out[i].id;
		o->type = hw.out[i].type;
		o->present = hw.out[i].present;
		o->active = hw.out[i].active;
		dev_copy_name(o->name, sizeof(o->name), hw.out[i].name,
			      sizeof(hw.out[i].name));
	}
#endif
}

void mic_get_inputs(struct aud_outputs *in)
{
	int fd = mic_open();

	inputs_from(fd, in);
	mic_close(fd);
}

int mic_set_input(uint32_t mode, uint32_t id)
{
	struct aud_outputs in;
	int fd, rc = 0;

	if (mode != OUTSEL_AUTO && mode != OUTSEL_ID)
		return -EINVAL;
	fd = mic_open();
	inputs_from(fd, &in);
	if (mode == OUTSEL_ID) {
		rc = -ENOENT;
		for (uint32_t i = 0; i < in.count; i++)
			if (in.out[i].id == id)
				rc = 0;
	}
	if (rc == 0 && fd >= 0) {
		struct audio_setoutput so;

		memset(&so, 0, sizeof(so));
		so.mode = mode;
		so.id = mode == OUTSEL_ID ? id : 0;
		/* the card tells with an event what became of it */
		if (ioctl(fd, AUDIO_SETINPUT, &so) < 0)
			rc = -errno;
	}
	if (rc == 0) {
		srv.in_mode = mode;
		srv.in_id = mode == OUTSEL_ID ? id : 0;
		state_mark_dirty();
		mic_changed(fd);
		notify_all(AUD_SUB_CAPTURE, AUD_NOTIFY_INPUT, srv.in_id, 0, 0);
	}
	mic_close(fd);
	return rc;
}

/* ---- the card's events ------------------------------------------------------------ */

/* Somebody else moved a control of the card (an OSS mixer program): take it
 * over.  The card rounds to its steps; that much is not a change. */
static void level_follow(int fd, uint32_t ctl, uint32_t *where)
{
	struct audio_volume v;
	uint32_t was = *where, d;

	if (was == MIC_UNSET || hw_get(fd, ctl, &v) < 0)
		return;
	d = v.left > was ? v.left - was : was - v.left;
	if (d > 100u / (v.steps - 1) + 1) {
		*where = v.left;
		state_mark_dirty();
	}
}

void mic_event(uint32_t type, uint32_t id, uint32_t value)
{
	int fd;

	if (type == AUDIO_EV_INPUT) {
		log_info("recording moved to input %u", id);
		if (value)
			capture_reopen();
		fd = mic_open();
		/* its amplifiers may be others than those set so far */
		hw_levels(fd);
		mic_changed(fd);
		mic_close(fd);
		notify_all(AUD_SUB_CAPTURE, AUD_NOTIFY_INPUT, id, 0, 0);
	} else if (type == AUDIO_EV_JACK) {
		notify_all(AUD_SUB_CAPTURE, AUD_NOTIFY_INPUT, id, 0, 0);
	} else if (type == AUDIO_EV_VOLUME &&
		   (id == AUDIO_CTL_CAPTURE || id == AUDIO_CTL_MIC_BOOST)) {
		fd = mic_open();
		level_follow(fd, id,
			     id == AUDIO_CTL_CAPTURE ? &srv.mic_vol
						     : &srv.mic_boost);
		mic_changed(fd);
		mic_close(fd);
	}
}

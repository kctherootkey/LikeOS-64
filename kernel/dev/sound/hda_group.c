// LikeOS HD Audio - several analog codecs on one link.
//
// Some boards wire their jacks, speakers and microphones to two analog
// codecs: the rear panel to one and the front panel to the other, or the
// speakers to one and the headset to the other.  For whoever plays and
// records this is one card with one analog PCM device:
//
//   playback   a stream on the link is heard by every converter that listens
//              for its tag, so all codecs get the same one, and the routing
//              (update_routing in hda_generic.c) opens the outputs that
//              play, wherever they are.  A headphone on one codec silences
//              the speakers on the other;
//   recording  one converter sends at a time.  Of the inputs the codecs
//              would record from, the best one wins, and a running stream
//              follows it to the other codec;
//   controls   a level is set on every codec that has the control and read
//              from the one that plays or records.
//
// A codec alone on its link is no group, and every call here passes straight
// through to the codec.
//
// Locking: the first member's sequence lock covers the choice of the codec
// that records.  It is taken before the lock of any other member, never
// while one is held.
//
// Copyright (C) 2026 The LikeOS Project

#include "hda_codec_priv.h"
#include <kernel/mm/memory.h>
#include <kernel/ke/syscall.h>

int hda_group_member(const struct hda_codec *c)
{
	const struct hda_controller *h = c ? c->ctrl : NULL;

	for (int i = 0; h && i < h->ngroup; i++)
		if (h->group[i] == c)
			return 1;
	return 0;
}

/* ---- forming the group ------------------------------------------------------ */

static int has_analog_out(struct hda_codec *c)
{
	for (int i = 0; i < c->spec.nout; i++)
		if (c->spec.out[i].type != AUDIO_OUT_SPDIF)
			return 1;
	return 0;
}

static int has_headphone(struct hda_codec *c)
{
	for (int i = 0; i < c->spec.nout; i++)
		if (c->spec.out[i].type == AUDIO_OUT_HEADPHONE)
			return 1;
	return 0;
}

static int has_jack_mic(struct hda_codec *c)
{
	for (int i = 0; i < c->spec.nin; i++)
		if (c->spec.in[i].type == AC_JACK_MIC_IN &&
		    !c->spec.in[i].internal)
			return 1;
	return 0;
}

/* Reduce `a' to what `b' can do as well.  0 when nothing is left. */
static int hw_join(struct snd_pcm_hw *a, const struct snd_pcm_hw *b)
{
	if (!b->formats)
		return 1;
	if (!a->formats) {
		*a = *b;
		return 1;
	}
	a->formats &= b->formats;
	a->rates &= b->rates;
	if (b->channels_min > a->channels_min)
		a->channels_min = b->channels_min;
	if (b->channels_max < a->channels_max)
		a->channels_max = b->channels_max;
	a->dma32 |= b->dma32;
	return a->formats && a->rates && a->channels_min <= a->channels_max;
}

static int group_hw(struct hda_codec *const *g, int n, int direction,
		    struct snd_pcm_hw *hw)
{
	int analog = 0;

	kmemset(hw, 0, sizeof(*hw));
	for (int i = 0; i < n; i++)
		analog |= has_analog_out(g[i]);
	for (int i = 0; i < n; i++) {
		struct snd_pcm_hw one;

		/* as on a single codec, a digital output does not limit what
		 * the analog ones play */
		if (direction == AUDIO_DIR_PLAYBACK && analog &&
		    !has_analog_out(g[i]))
			continue;
		hda_codec_pcm_hw(g[i], direction, &one);
		if (!hw_join(hw, &one))
			return 0;
	}
	return 1;
}

/* A board's fixup describes the microphone contact of its headset jack, and
 * it was applied to both codecs.  It exists on the one the jack is wired to:
 * the one with the headphone output. */
static void drop_unwired_mics(struct hda_codec *c)
{
	for (int i = c->spec.nin - 1; i >= 0; i--) {
		const struct hda_in *in = &c->spec.in[i];
		const struct hda_widget *w = hda_widget(c, in->pin);

		if (in->type != AC_JACK_MIC_IN || in->internal ||
		    in->jack_detect || !w || w->pin_cfg == w->pin_cfg_orig)
			continue;
		if (w->pin_cfg_orig &&
		    hda_cfg_port(w->pin_cfg_orig) != AC_JACK_PORT_NONE)
			continue;
		snd_info(HDA_LOG, "codec#%d: no headset jack here, input %s "
			 "(pin 0x%02x) dropped\n", c->addr, in->name, in->pin);
		hda_codec_drop_input(c, i);
	}
}

static int name_taken(struct hda_controller *h, const char *name,
		      const char *self, int inputs)
{
	for (int g = 0; g < h->ngroup; g++) {
		const struct hda_spec *s = &h->group[g]->spec;

		for (int i = 0; i < (inputs ? s->nin : s->nout); i++) {
			const char *n = inputs ? s->in[i].name : s->out[i].name;

			if (n == self)
				return 0; /* only those before it count */
			if (kstrcmp(n, name) == 0)
				return 1;
		}
	}
	return 0;
}

static void name_apart(struct hda_controller *h, char *name, size_t len,
		       int inputs)
{
	char base[24], now[32];

	hda_strlcpy(base, name, sizeof(base));
	hda_strlcpy(now, name, sizeof(now));
	for (int n = 2; n < 100 && name_taken(h, now, name, inputs); n++)
		ksnprintf(now, sizeof(now), "%s %d", base, n);
	hda_strlcpy(name, now, len);
}

/* The codecs named their jacks without knowing of each other. */
static void group_names(struct hda_controller *h)
{
	int mics = 0;

	for (int g = 0; g < h->ngroup; g++)
		mics += has_jack_mic(h->group[g]);
	for (int g = 0; g < h->ngroup; g++) {
		struct hda_codec *c = h->group[g];

		for (int i = 0; i < c->spec.nin; i++) {
			struct hda_in *in = &c->spec.in[i];
			struct hda_widget *w = hda_widget(c, in->pin);
			uint32_t side = w ? hda_cfg_location(w->pin_cfg) & 0xf :
					    0;

			if (mics < 2 || kstrcmp(in->name, "Mic") != 0)
				continue;
			if (side == AC_JACK_LOC_FRONT)
				hda_strlcpy(in->name, "Front Mic",
					    sizeof(in->name));
			else if (side == AC_JACK_LOC_REAR)
				hda_strlcpy(in->name, "Rear Mic",
					    sizeof(in->name));
		}
	}
	for (int g = 0; g < h->ngroup; g++) {
		struct hda_spec *s = &h->group[g]->spec;

		for (int i = 0; i < s->nout; i++)
			name_apart(h, s->out[i].name, sizeof(s->out[i].name),
				   0);
		for (int i = 0; i < s->nin; i++)
			name_apart(h, s->in[i].name, sizeof(s->in[i].name), 1);
	}
}

struct hda_codec *hda_group_form(struct hda_controller *h)
{
	struct hda_codec *all[HDA_MAX_CODECS], *join[HDA_MAX_CODECS];
	struct snd_pcm_hw hw;
	uint32_t level = 100;
	int n = 0, first = 0, nj = 0, headphones = 0;

	h->ngroup = 0;
	h->group_in = 0;
	for (int a = 0; a < HDA_MAX_CODECS; a++) {
		struct hda_codec *c = h->codec[a];

		if (c && c->afg && !hda_is_display(c) &&
		    hda_priv(c)->generic_parsed && c->spec.nout + c->spec.nin)
			all[n++] = c;
	}
	if (!n)
		return NULL;
	/* The first one gives the card its name: one that plays. */
	for (int i = 0; i < n; i++)
		if (has_analog_out(all[i])) {
			first = i;
			break;
		}
	/* Emulated codecs take the stream's data each for itself: two of
	 * them would play it at double speed. */
	if (n == 1 || (h->flags & HDA_F_VM))
		return all[first];

	join[nj++] = all[first];
	for (int i = 0; i < n; i++) {
		if (i == first)
			continue;
		join[nj] = all[i];
		if (group_hw(join, nj + 1, AUDIO_DIR_PLAYBACK, &hw) &&
		    group_hw(join, nj + 1, AUDIO_DIR_CAPTURE, &hw))
			nj++;
		else
			snd_info(HDA_LOG, "codec#%d: no sample format in "
				 "common with codec#%d, not used\n",
				 all[i]->addr, all[first]->addr);
	}
	if (nj < 2)
		return all[first];

	for (int i = 0; i < nj; i++)
		headphones |= has_headphone(join[i]);
	for (int i = 0; i < nj; i++) {
		struct audio_volume v;

		if (headphones && !has_headphone(join[i]))
			drop_unwired_mics(join[i]);
		h->group[i] = join[i];
		if (hda_codec_get_volume(join[i], AUDIO_CTL_MASTER, &v) == 0 &&
		    v.left < level)
			level = v.left;
	}
	h->ngroup = nj;
	group_names(h);
	/* one master volume */
	for (int i = 0; i < nj; i++)
		(void)hda_codec_set_volume(join[i], AUDIO_CTL_MASTER, level,
					   level);
	hda_group_update(h);
	snd_info(HDA_LOG, "%d analog codecs work as one: %s %s and %s %s%s\n",
		 nj, join[0]->vendor_name, join[0]->chip_name,
		 join[1]->vendor_name, join[1]->chip_name,
		 nj > 2 ? " and more" : "");
	return join[0];
}

/* ---- routing ---------------------------------------------------------------- */

/* Which codec records: the one with the best input, the first among equals. */
static void choose_recorder(struct hda_controller *h)
{
	struct hda_codec *best = NULL;
	int rank = 0, changed;
	uint32_t id;

	hda_codec_lock(h->group[0]);
	for (int i = 0; i < h->ngroup; i++) {
		int r = hda_codec_input_rank(h->group[i]);

		if (r >= 0 && (!best || r < rank)) {
			best = h->group[i];
			rank = r;
		}
	}
	for (int i = 0; i < h->ngroup; i++)
		if (h->group[i] != best)
			(void)hda_codec_set_recording(h->group[i], 0);
	id = best ? hda_codec_set_recording(best, 1) : 0;
	changed = h->group_in && id != h->group_in;
	h->group_in = id;
	hda_codec_unlock(h->group[0]);
	if (changed && h->card)
		snd_card_event(h->card, AUDIO_EV_INPUT, id, 0);
}

void hda_group_update(struct hda_controller *h)
{
	if (!h || h->ngroup < 2)
		return;
	choose_recorder(h);
	for (int i = 0; i < h->ngroup; i++)
		hda_codec_update_routing(h->group[i]);
}

int hda_group_set_output(struct hda_codec *c, const struct audio_setoutput *s)
{
	struct hda_controller *h = c->ctrl;
	int found = s->mode != AUDIO_OUTSEL_ID;

	if (!hda_group_member(c))
		return hda_codec_set_output(c, s);
	if (s->mode > AUDIO_OUTSEL_ALL)
		return -EINVAL;
	for (int g = 0; g < h->ngroup; g++)
		for (int i = 0; i < h->group[g]->spec.nout; i++)
			found |= h->group[g]->spec.out[i].id == s->id;
	if (!found)
		return -ENOENT;
	/* all of them know the choice before the first one acts on it */
	for (int g = 0; g < h->ngroup; g++) {
		struct hda_codec *m = h->group[g];

		hda_codec_lock(m);
		m->spec.outsel_mode = s->mode;
		m->spec.outsel_id = s->mode == AUDIO_OUTSEL_ID ? s->id : 0;
		hda_codec_unlock(m);
	}
	for (int g = 0; g < h->ngroup; g++)
		hda_codec_update_routing(h->group[g]);
	return 0;
}

int hda_group_set_input(struct hda_codec *c, const struct audio_setoutput *s)
{
	struct hda_controller *h = c->ctrl;
	struct audio_setoutput automatic;
	int rc = -ENOENT;

	if (!hda_group_member(c))
		return hda_codec_set_input(c, s);
	kmemset(&automatic, 0, sizeof(automatic));
	automatic.mode = AUDIO_OUTSEL_AUTO;
	for (int pass = 0; pass < 2; pass++) {
		/* the codec with the input first: nothing changes when no
		 * codec has it */
		for (int g = 0; g < h->ngroup; g++) {
			struct hda_codec *m = h->group[g];
			int own = s->mode != AUDIO_OUTSEL_ID;

			for (int i = 0; i < m->spec.nin; i++)
				own |= m->spec.in[i].id == s->id;
			if (pass == 0 && own) {
				int r = hda_codec_set_input(m, s);

				if (r != -ENOENT)
					rc = r;
			} else if (pass == 1 && !own) {
				(void)hda_codec_set_input(m, &automatic);
			}
		}
		if (rc)
			return rc;
	}
	choose_recorder(h);
	return 0;
}

int hda_group_get_inputs(struct hda_codec *c, struct audio_outputs *o)
{
	struct hda_controller *h = c->ctrl;
	int rc = hda_codec_get_inputs(c, o);

	if (rc || !hda_group_member(c))
		return rc;
	/* the choice may be another member's input */
	for (int g = 0; g < h->ngroup; g++) {
		const struct hda_codec_priv *p = hda_priv(h->group[g]);

		if (p->in_mode == AUDIO_OUTSEL_ID) {
			o->mode = p->in_mode;
			o->selected = p->in_sel_id;
		}
	}
	return 0;
}

/* ---- streams ------------------------------------------------------------------ */

void hda_group_pcm_hw(struct hda_codec *c, int direction, struct snd_pcm_hw *hw)
{
	if (!hda_group_member(c))
		hda_codec_pcm_hw(c, direction, hw);
	else
		(void)group_hw(c->ctrl->group, c->ctrl->ngroup, direction, hw);
}

int hda_group_setup_stream(struct hda_codec *c, int direction, int tag,
			   int channels, uint16_t format)
{
	struct hda_controller *h = c->ctrl;
	int rc = -ENODEV;

	if (!hda_group_member(c))
		return hda_codec_setup_stream(c, direction, tag, channels,
					      format);
	/* a member without an output has nothing to set up, but one that has
	 * is enough */
	for (int g = 0; g < h->ngroup; g++) {
		int r = hda_codec_setup_stream(h->group[g], direction, tag,
					       channels, format);

		if (rc)
			rc = r;
	}
	return rc;
}

void hda_group_cleanup_stream(struct hda_codec *c, int direction)
{
	struct hda_controller *h = c->ctrl;

	if (!hda_group_member(c)) {
		hda_codec_cleanup_stream(c, direction);
		return;
	}
	for (int g = 0; g < h->ngroup; g++)
		hda_codec_cleanup_stream(h->group[g], direction);
}

/* ---- controls ----------------------------------------------------------------- */

/* The member a control speaks for: the one that records, or one that plays
 * now, or else the first with such a control. */
static struct hda_codec *ctl_member(struct hda_codec *c, uint32_t ctl)
{
	struct hda_controller *h = c->ctrl;
	struct hda_codec *any = NULL;
	struct audio_volume v;

	for (int g = 0; g < h->ngroup; g++) {
		struct hda_codec *m = h->group[g];
		const struct hda_codec_priv *p = hda_priv(m);

		if (ctl == AUDIO_CTL_CAPTURE || ctl == AUDIO_CTL_MIC_BOOST) {
			if (m->spec.nin && !p->in_off)
				return m;
			continue;
		}
		if (hda_codec_get_volume(m, ctl, &v) != 0)
			continue;
		if (p->active_mask)
			return m;
		if (!any)
			any = m;
	}
	return any ? any : c;
}

int hda_group_get_volume(struct hda_codec *c, uint32_t ctl,
			 struct audio_volume *v)
{
	return hda_codec_get_volume(hda_group_member(c) ? ctl_member(c, ctl) :
							  c, ctl, v);
}

int hda_group_get_mute(struct hda_codec *c, uint32_t ctl, uint32_t *mute)
{
	return hda_codec_get_mute(hda_group_member(c) ? ctl_member(c, ctl) : c,
				  ctl, mute);
}

int hda_group_set_volume(struct hda_codec *c, uint32_t ctl, uint32_t l,
			 uint32_t r)
{
	struct hda_controller *h = c->ctrl;
	struct hda_codec *who;
	int rc = -ENOENT;

	if (!hda_group_member(c))
		return hda_codec_set_volume(c, ctl, l, r);
	who = ctl_member(c, ctl);
	for (int g = 0; g < h->ngroup; g++) {
		int one = hda_codec_set_volume(h->group[g], ctl, l, r);

		if (h->group[g] == who)
			rc = one;
	}
	return rc;
}

int hda_group_set_mute(struct hda_codec *c, uint32_t ctl, uint32_t mute)
{
	struct hda_controller *h = c->ctrl;
	struct hda_codec *who;
	int rc = -ENOENT;

	if (!hda_group_member(c))
		return hda_codec_set_mute(c, ctl, mute);
	who = ctl_member(c, ctl);
	for (int g = 0; g < h->ngroup; g++) {
		int one = hda_codec_set_mute(h->group[g], ctl, mute);

		if (h->group[g] == who)
			rc = one;
	}
	return rc;
}

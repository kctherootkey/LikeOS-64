// LikeOS -- Device Viewer: what a sound card has (the inputs and outputs),
// asked through its mixer node.
//
// Only the mixer node: opening a sound node of the other kinds claims a
// stream of the card.  A card whose driver does not list its connections
// still has one output and one input when it plays and records.
//
// Copyright (C) 2026 The LikeOS Project

#include <string.h>

#include "dv-model.h"

#ifdef __LIKEOS__

#include <fcntl.h>
#include <sys/audio.h>
#include <sys/ioctl.h>
#include <unistd.h>

static void copy_ports(DvAudioPort *dst, int *n, const struct audio_outputs *o)
{
	*n = 0;
	for (uint32_t i = 0; i < o->count && i < AUDIO_MAX_OUTPUTS &&
			     *n < DV_AUDIO_MAX;
	     i++) {
		const struct audio_output_desc *s = &o->out[i];
		DvAudioPort *p = &dst[(*n)++];

		memset(p, 0, sizeof(*p));
		g_strlcpy(p->name, s->name, sizeof(p->name));
		p->type = s->type;
		p->present = s->present != 0;
		p->active = s->active != 0;
		p->built_in = (s->flags & AUDIO_OUTF_FIXED) != 0;
		p->jack_detect = (s->flags & AUDIO_OUTF_JACK_DETECT) != 0;
		g_strlcpy(p->monitor, s->monitor, sizeof(p->monitor));
	}
}

static gboolean probe(const char *devnode, DvAudioCard *card, gpointer data)
{
	struct audio_info info;
	struct audio_outputs *o;
	int fd;

	(void)data;
	fd = open(devnode, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
	if (fd < 0)
		return FALSE;
	memset(&info, 0, sizeof(info));
	if (ioctl(fd, AUDIO_GETINFO, &info) < 0) {
		close(fd);
		return FALSE;
	}
	memset(card, 0, sizeof(*card));
	g_strlcpy(card->card_name, info.card_name, sizeof(card->card_name));
	g_strlcpy(card->driver, info.driver, sizeof(card->driver));
	g_strlcpy(card->codec, info.codec, sizeof(card->codec));

	o = g_new0(struct audio_outputs, 1);
	if (info.num_outputs && ioctl(fd, AUDIO_GETOUTPUTS, o) == 0)
		copy_ports(card->out, &card->n_out, o);
	memset(o, 0, sizeof(*o));
	if (info.num_inputs && ioctl(fd, AUDIO_GETINPUTS, o) == 0)
		copy_ports(card->in, &card->n_in, o);
	g_free(o);
	close(fd);

	if (!card->n_out && (info.flags & AUDIO_INFO_PLAYBACK)) {
		card->n_out = 1;
		card->out[0].active = TRUE;
	}
	if (!card->n_in && (info.flags & AUDIO_INFO_CAPTURE)) {
		card->n_in = 1;
		card->in[0].active = TRUE;
	}
	return TRUE;
}

DvAudioProbe dv_audio_probe_default(void)
{
	return probe;
}

#else

DvAudioProbe dv_audio_probe_default(void)
{
	return NULL;
}

#endif

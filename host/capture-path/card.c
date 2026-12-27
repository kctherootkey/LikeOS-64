// The kernel's sound core (snd_pcm.c, compiled as it is) on the card of
// card.h.
//
// Copyright (C) 2026 The LikeOS Project

#include <kernel/dev/sound/snd_internal.h>
#include <kernel/ke/syscall.h>
#include <kernel/net/net.h>
#include "card.h"

void *malloc(size_t n);
void *calloc(size_t n, size_t size);
void free(void *p);
void *memcpy(void *d, const void *s, size_t n);
void *memset(void *d, int c, size_t n);
int vprintf(const char *f, __builtin_va_list ap);

unsigned long long now;

static struct card_model model;
static struct snd_card_priv card;
static struct snd_pcm *pcm;
static struct snd_file file;
static hrtimer_t *timers[8];

static struct {
	int on;
	int starts;
	uint64_t from_ns; /* when the first sample is spoken */
	uint64_t next_ns; /* the next step */
	uint64_t made; /* frames */
	uint64_t told; /* frames at the last interrupt */
} dev;

/* ---- what the core asks of the kernel --------------------------------------- */

uint64_t hrtimer_now_ns(void)
{
	return now;
}

void hrtimer_init(hrtimer_t *t, hrtimer_fn_t fn, void *arg)
{
	t->fn = fn;
	t->arg = arg;
	t->armed = 0;
}

void hrtimer_start(hrtimer_t *t, uint64_t abs_ns)
{
	int i = 0;

	t->expires_ns = abs_ns;
	t->armed = 1;
	while (timers[i] && timers[i] != t)
		i++;
	timers[i] = t;
}

int hrtimer_cancel(hrtimer_t *t)
{
	int was = t->armed;

	t->armed = 0;
	return was;
}

void *kalloc(size_t n)
{
	return malloc(n);
}

void kfree(void *p)
{
	free(p);
}

void *mm_memcpy(void *d, const void *s, size_t n)
{
	return memcpy(d, s, n);
}

void *mm_memset(void *d, int c, size_t n)
{
	return memset(d, c, n);
}

int copy_from_user(void *d, const void *s, size_t n)
{
	memcpy(d, s, n);
	return 0;
}

int copy_to_user(void *d, const void *s, size_t n)
{
	memcpy(d, s, n);
	return 0;
}

bool validate_user_ptr(uint64_t p, size_t n)
{
	(void)n;
	return p != 0;
}

int snd_user_in(void *d, const void *s, size_t n)
{
	memcpy(d, s, n);
	return 0;
}

int snd_user_out(void *d, const void *s, size_t n)
{
	memcpy(d, s, n);
	return 0;
}

int kprintf(const char *f, ...)
{
	__builtin_va_list ap;
	int n;

	__builtin_va_start(ap, f);
	n = vprintf(f, ap);
	__builtin_va_end(ap);
	return n;
}

int ksnprintf(char *b, size_t n, const char *f, ...)
{
	(void)f;
	if (n)
		b[0] = 0;
	return 0;
}

void snd_strlcpy(char *d, const char *s, size_t n)
{
	size_t i = 0;

	for (; n && i + 1 < n && s[i]; i++)
		d[i] = s[i];
	if (n)
		d[i] = 0;
}

void snd_text_printf(struct snd_text *t, const char *f, ...)
{
	(void)t;
	(void)f;
}

void poll_notify_wq(struct wait_queue_head *h)
{
	(void)h;
}

void snd_card_event(struct snd_card *c, uint32_t type, uint32_t id,
		    uint32_t value)
{
	(void)c;
	(void)type;
	(void)id;
	(void)value;
}

void snd_pcm_announce(const struct snd_pcm *p)
{
	(void)p;
}

void snd_mutex_init(struct snd_mutex *m, const char *name)
{
	(void)name;
	m->locked = 0;
}

int snd_mutex_lock(struct snd_mutex *m, int interruptible)
{
	(void)interruptible;
	if (m->locked)
		__builtin_trap();
	m->locked = 1;
	return 0;
}

void snd_mutex_unlock(struct snd_mutex *m)
{
	m->locked = 0;
}

int snd_wait_event(struct wait_queue_head *wq, snd_cond_fn cond, void *arg,
		   uint64_t timeout_ns, int interruptible)
{
	(void)wq;
	(void)timeout_ns;
	(void)interruptible;
	return cond(arg) ? 0 : -ETIMEDOUT;
}

struct snd_ring *snd_ring_alloc(uint32_t bytes, uint32_t align, int dma32,
				int coherent)
{
	struct snd_ring *r = calloc(1, sizeof(*r));

	(void)align;
	(void)dma32;
	(void)coherent;
	r->refs = 1;
	r->bytes = bytes;
	r->virt = calloc(1, bytes);
	r->phys = 4096;
	return r;
}

void snd_ring_get(struct snd_ring *r)
{
	r->refs++;
}

void snd_ring_put(struct snd_ring *r)
{
	if (--r->refs)
		return;
	free(r->virt);
	free(r);
}

void snd_ring_put_async(struct snd_ring *r)
{
	snd_ring_put(r);
}

/* ---- the card ------------------------------------------------------------------ */

static void put_frame(struct snd_pcm_substream *ss, uint64_t frame)
{
	uint64_t at = dev.from_ns +
		      frame * 1000000000ull / ss->params.rate;
	uint8_t *p = ss->dma_area +
		     frame % (ss->buffer_bytes / ss->frame_bytes) *
			     ss->frame_bytes;
	int16_t ms = (int16_t)(at / 1000000);

	for (uint32_t c = 0; c < ss->params.channels; c++) {
		if (ss->params.format == AUDIO_FMT_S32_LE)
			((int32_t *)p)[c] = (int32_t)ms * 65536;
		else
			((int16_t *)p)[c] = ms;
	}
}

/* Everything spoken so far goes into the ring. */
static void dev_fill(struct snd_pcm_substream *ss)
{
	uint64_t due;

	if (!dev.on || now < dev.from_ns)
		return;
	due = (now - dev.from_ns) * ss->params.rate / 1000000000ull;
	while (dev.made < due)
		put_frame(ss, dev.made++);
}

static int dev_params(struct snd_pcm_substream *ss)
{
	(void)ss;
	dev.on = 0;
	return 0;
}

static int dev_prepare(struct snd_pcm_substream *ss)
{
	(void)ss;
	dev.on = 0;
	dev.made = 0;
	dev.told = 0;
	return 0;
}

static int dev_trigger(struct snd_pcm_substream *ss, int cmd)
{
	(void)ss;
	dev.on = cmd == SND_TRIGGER_START;
	if (dev.on) {
		dev.starts++;
		dev.from_ns = now + model.open_ms * 1000000ull;
		dev.next_ns = dev.from_ns + model.step_ms * 1000000ull;
	}
	return 0;
}

static uint32_t dev_pointer(struct snd_pcm_substream *ss)
{
	if (!model.emulated)
		dev_fill(ss);
	return (uint32_t)(dev.made * ss->frame_bytes % ss->buffer_bytes);
}

static const struct snd_pcm_ops dev_ops = {
	.hw_params = dev_params,
	.prepare = dev_prepare,
	.trigger = dev_trigger,
	.pointer = dev_pointer,
};

void card_tick(void)
{
	struct snd_pcm_substream *ss = &pcm->sub[AUDIO_DIR_CAPTURE];

	if (dev.on && (!model.emulated || now >= dev.next_ns)) {
		uint32_t period = ss->period_bytes / ss->frame_bytes;

		dev_fill(ss);
		if (model.emulated)
			dev.next_ns = now + (model.step_ms +
					     rnd(model.jitter_ms + 1)) *
						    1000000ull;
		if (dev.made / period != dev.told / period) {
			dev.told = dev.made;
			snd_pcm_period_elapsed(ss);
		}
	}
	for (int i = 0; i < 8 && timers[i]; i++)
		if (timers[i]->armed && timers[i]->expires_ns <= now) {
			timers[i]->armed = 0;
			timers[i]->fn(timers[i]);
		}
}

void card_setup(const struct card_model *m)
{
	struct snd_pcm_hw hw = {
		.formats = AUDIO_FMT_BIT(m->format ? m->format :
						     AUDIO_FMT_S16_LE),
		.rates = AUDIO_RATE_48000 | AUDIO_RATE_44100,
		.channels_min = 1,
		.channels_max = m->channels ? m->channels : 2,
		.period_bytes_min = m->hda ? 128 : 64,
		.period_bytes_max = m->hda ? 256 * 1024 : 65536,
		.periods_min = 2,
		.periods_max = m->hda ? 256 : 1024,
		.buffer_bytes_max = m->hda ? 1024 * 1024 : 256 * 1024,
		.buffer_align = m->hda ? 128 : 4,
		.period_align = m->hda ? 128 : 4,
	};

	model = *m;
	memset(&card, 0, sizeof(card));
	memset(&dev, 0, sizeof(dev));
	memset(timers, 0, sizeof(timers));
	card.magic = SND_CARD_MAGIC;
	if (snd_pcm_new(&card.card, "Test", &dev_ops, NULL, &hw, NULL, &pcm))
		__builtin_trap();
	pcm->card = &card.card;
	card.card.info_flags = AUDIO_INFO_CAPTURE;
#ifdef AUDIO_INFO_EMULATED
	if (m->emulated)
		card.card.info_flags |= AUDIO_INFO_EMULATED;
#endif
}

int card_open(void)
{
	memset(&file, 0, sizeof(file));
	file.magic = SND_FILE_MAGIC;
	file.card = &card.card;
	file.pcm = pcm;
	file.kind = SND_NODE_AUDIO;
	file.dirs = 1u << AUDIO_DIR_CAPTURE;
	file.primary = AUDIO_DIR_CAPTURE;
	return snd_pcm_claim(&file, &pcm->sub[AUDIO_DIR_CAPTURE], 0);
}

void card_close(void)
{
	snd_pcm_release_ss(&file, &pcm->sub[AUDIO_DIR_CAPTURE]);
}

void card_free(void)
{
	free(pcm);
	pcm = NULL;
}

int card_ioctl(unsigned long req, void *arg)
{
	const struct snd_pcm_hw *hw = &pcm->hw[AUDIO_DIR_CAPTURE];
	struct audio_info *in = arg;

	switch (req) {
	case AUDIO_GETVERSION:
		*(uint32_t *)arg = AUDIO_API_VERSION;
		return 0;
	case AUDIO_GETEVENT:
		return -EAGAIN;
	case AUDIO_GETINFO:
		memset(in, 0, sizeof(*in));
		in->version = AUDIO_API_VERSION;
		in->flags = card.card.info_flags;
		in->capture_formats = hw->formats;
		in->capture_rates = hw->rates;
		in->capture_min_channels = hw->channels_min;
		in->capture_max_channels = hw->channels_max;
		in->min_period_bytes = hw->period_bytes_min;
		in->max_period_bytes = hw->period_bytes_max;
		in->min_periods = hw->periods_min;
		in->max_periods = hw->periods_max;
		in->max_buffer_bytes = hw->buffer_bytes_max;
		return 0;
	default:
		return (int)snd_pcm_ioctl(&file, req, arg);
	}
}

long card_read(void *buf, long bytes)
{
	return snd_pcm_transfer(&pcm->sub[AUDIO_DIR_CAPTURE], buf, bytes, 1, 1,
				1);
}

void card_ring(unsigned *period, unsigned *periods)
{
	*period = pcm->sub[AUDIO_DIR_CAPTURE].params.period_frames;
	*periods = pcm->sub[AUDIO_DIR_CAPTURE].params.periods;
}

int card_starts(void)
{
	return dev.starts;
}

// Host test for the microphones of analog HD-audio codecs: the kernel's codec
// code drives codecs made from register dumps of real machines, and the test
// follows the signal back from the converter that records, through every
// selector, mixer and amplifier as programmed, to the pins it comes from.
//
// Copyright (C) 2026 The LikeOS Project

#include "../../kernel/dev/sound/hda_codec_priv.h"
#include <kernel/ke/syscall.h>
#include "fake.h"

static struct fk_codec *F;
static struct fk_codec *bus[16]; /* a card with several codecs */
static struct hda_codec *C;
static struct hda_controller ctrl;
static pci_device_t pci;
static int checks, failed, bad_here;

#define CHECK(cond, ...)                                                     \
	do {                                                                 \
		checks++;                                                    \
		if (!(cond)) {                                               \
			failed++;                                            \
			if (!bad_here++)                                     \
				say("%s: %s\n", F->file, F->name);           \
			say("    " __VA_ARGS__);                             \
			say("\n");                                           \
		}                                                            \
	} while (0)

/* ---- the codec's answers ------------------------------------------------- */

static uint32_t wtype(const struct fk_node *w)
{
	return (w->wcaps >> 20) & 0xf;
}

static uint32_t param(uint8_t nid, uint32_t par)
{
	const struct fk_node *w = &F->n[nid];

	if (nid == 0) {
		switch (par) {
		case AC_PAR_VENDOR_ID:
			return F->vendor;
		case AC_PAR_REV_ID:
			return F->rev;
		case AC_PAR_NODE_COUNT:
			return (uint32_t)F->afg << 16 | 1;
		}
		return 0;
	}
	if (nid == F->afg) {
		switch (par) {
		case AC_PAR_NODE_COUNT:
			return (uint32_t)F->first << 16 |
			       (uint32_t)(F->last - F->first + 1);
		case AC_PAR_FUNCTION_TYPE:
			return AC_GRP_AUDIO_FUNCTION |
			       (F->unsol ? AC_FGT_UNSOL_CAP : 0);
		case AC_PAR_PCM:
			return F->pcm;
		case AC_PAR_STREAM:
			return F->fmts;
		case AC_PAR_AMP_IN_CAP:
			return F->ampcaps[0];
		case AC_PAR_AMP_OUT_CAP:
			return F->ampcaps[1];
		case AC_PAR_GPIO_CAP:
			return F->gpio;
		}
		return 0;
	}
	if (!w->valid)
		return 0;
	switch (par) {
	case AC_PAR_AUDIO_WIDGET_CAP:
		return w->wcaps;
	case AC_PAR_PCM:
		return w->pcm;
	case AC_PAR_STREAM:
		return w->fmts;
	case AC_PAR_PIN_CAP:
		return w->pincap;
	case AC_PAR_AMP_IN_CAP:
		return w->ampcaps[0];
	case AC_PAR_AMP_OUT_CAP:
		return w->ampcaps[1];
	case AC_PAR_CONNLIST_LEN:
		return w->nconn;
	case AC_PAR_POWER_STATE:
		return 0xf;
	}
	return 0;
}

/* Inputs with a single amplifier whatever they are connected to. */
static int single_in_amp(const struct fk_node *w)
{
	return wtype(w) == AC_WID_PIN ||
	       (wtype(w) == AC_WID_AUD_IN && F->single_adc_amp);
}

static int headset_recog(void)
{
	return F->vendor == 0x14f11f86 || F->vendor == 0x14f11f87;
}

int hda_cmd(struct hda_controller *h, uint32_t cmd, uint32_t *res)
{
	uint8_t nid = (uint8_t)(cmd >> 20);
	uint32_t v = (cmd >> 8) & 0xfff, pl;
	struct fk_node *w;

	(void)h;
	if (bus[cmd >> 28])
		F = bus[cmd >> 28];
	w = &F->n[nid];
	if ((cmd >> 28) != (uint32_t)F->addr) {
		*res = 0xffffffffu;
		return -5;
	}
	if ((v >> 8) == 7 || (v >> 8) == 0xf)
		pl = cmd & 0xff;
	else {
		v &= 0xf00;
		pl = cmd & 0xffff;
	}
	*res = 0;
	/* headset recognition of the CX8070 and SN6140: done, a CTIA plug */
	if (headset_recog() && nid == 0x1c) {
		uint32_t vendor = (cmd >> 8) & 0xfff;

		if (vendor == 0xca0 || vendor == 0xcb0) {
			*res = vendor == 0xca0 ? 0x080 : 0x800;
			return 0;
		}
	}
	switch (v) {
	case AC_VERB_PARAMETERS:
		*res = param(nid, pl);
		break;
	case AC_VERB_GET_CONNECT_LIST:
		for (uint32_t i = 0; i < 4 && pl + i < w->nconn; i++)
			*res |= (uint32_t)w->conn[pl + i] << (8 * i);
		break;
	case AC_VERB_GET_CONNECT_SEL:
		*res = w->sel;
		break;
	case AC_VERB_SET_CONNECT_SEL:
		w->sel = (uint8_t)pl;
		break;
	case AC_VERB_GET_POWER_STATE:
		*res = w->power | (uint32_t)w->power << 4;
		break;
	case AC_VERB_SET_POWER_STATE:
		w->power = pl & 0xf;
		break;
	case AC_VERB_GET_CONV:
		*res = w->stream;
		break;
	case AC_VERB_SET_CHANNEL_STREAMID:
		w->stream = (uint8_t)pl;
		break;
	case AC_VERB_GET_PIN_WIDGET_CONTROL:
		*res = w->pinctl;
		break;
	case AC_VERB_SET_PIN_WIDGET_CONTROL:
		w->pinctl = (uint8_t)pl;
		break;
	case AC_VERB_GET_UNSOLICITED_RESPONSE:
		*res = w->unsol;
		break;
	case AC_VERB_SET_UNSOLICITED_ENABLE:
		w->unsol = (uint8_t)pl;
		break;
	case AC_VERB_GET_PIN_SENSE:
		*res = w->present ? AC_PINSENSE_PRESENCE : 0;
		break;
	case AC_VERB_GET_EAPD_BTLENABLE:
		*res = w->eapd;
		break;
	case AC_VERB_SET_EAPD_BTLENABLE:
		w->eapd = (uint8_t)pl;
		break;
	case AC_VERB_GET_DIGI_CONVERT_1:
		*res = w->digi;
		break;
	case AC_VERB_SET_DIGI_CONVERT_1:
		w->digi = (uint8_t)pl;
		break;
	case AC_VERB_GET_CONFIG_DEFAULT:
		*res = w->cfg;
		break;
	case AC_VERB_SET_CONFIG_DEFAULT_BYTES_0:
	case AC_VERB_SET_CONFIG_DEFAULT_BYTES_1:
	case AC_VERB_SET_CONFIG_DEFAULT_BYTES_2:
	case AC_VERB_SET_CONFIG_DEFAULT_BYTES_3: {
		uint32_t sh = 8 * (v - AC_VERB_SET_CONFIG_DEFAULT_BYTES_0);

		w->cfg = (w->cfg & ~(0xffu << sh)) | pl << sh;
		break;
	}
	case AC_VERB_GET_SUBSYSTEM_ID:
		*res = F->subsys;
		break;
	case AC_VERB_GET_GPIO_DATA:
	case AC_VERB_GET_GPIO_MASK:
	case AC_VERB_GET_GPIO_DIRECTION:
		*res = F->gpio_reg[v - AC_VERB_GET_GPIO_DATA];
		break;
	case AC_VERB_SET_GPIO_DATA:
	case AC_VERB_SET_GPIO_MASK:
	case AC_VERB_SET_GPIO_DIRECTION:
		F->gpio_reg[v - AC_VERB_SET_GPIO_DATA] = (uint8_t)pl;
		break;
	case AC_VERB_SET_COEF_INDEX:
		F->coef_idx[nid] = (uint16_t)pl;
		break;
	case AC_VERB_GET_COEF_INDEX:
		*res = F->coef_idx[nid];
		break;
	case AC_VERB_GET_PROC_COEF:
		*res = F->coef[nid][F->coef_idx[nid] & 0xff];
		break;
	case AC_VERB_SET_PROC_COEF:
		F->coef[nid][F->coef_idx[nid] & 0xff] = (uint16_t)pl;
		break;
	case AC_VERB_SET_STREAM_FORMAT:
		w->fmt = (uint16_t)pl;
		break;
	case AC_VERB_GET_STREAM_FORMAT:
		*res = w->fmt;
		break;
	case AC_VERB_GET_AMP_GAIN_MUTE: {
		uint32_t i = pl & 0xf;
		int out = !!(pl & AC_AMP_GET_OUTPUT);

		if (!out && i && single_in_amp(w))
			break;
		*res = w->amp[out][out ? 0 : i][!(pl & AC_AMP_GET_LEFT)];
		break;
	}
	case AC_VERB_SET_AMP_GAIN_MUTE: {
		uint32_t i = (pl & AC_AMP_SET_INDEX) >> AC_AMP_SET_INDEX_SHIFT;

		for (int d = 0; d < 2; d++) {
			if (!(pl & (d ? AC_AMP_SET_OUTPUT : AC_AMP_SET_INPUT)))
				continue;
			if (!d && i && single_in_amp(w))
				continue;
			for (int ch = 0; ch < 2; ch++)
				if (pl & (ch ? AC_AMP_SET_RIGHT :
					       AC_AMP_SET_LEFT))
					w->amp[d][d ? 0 : i][ch] = pl & 0xff;
		}
		break;
	}
	default:
		break;
	}
	return 0;
}

/* ---- what else the codec code calls -------------------------------------- */

volatile uint32_t g_smp_up_mode;
static int now_events;
static uint32_t last_input;

void hda_dsp_mic_changed(struct hda_controller *c) { (void)c; }
task_t *sched_current(void) { return 0; }
void sched_yield_in_kernel(void) { __builtin_trap(); }
int sched_task_hidden(const task_t *t) { (void)t; return 0; }
void spin_report_stall(spinlock_t *l) { (void)l; __builtin_trap(); }
uint64_t hrtimer_now_ns(void) { static uint64_t t; return t += 1000000; }
int hrtimer_sleep_until(uint64_t t, uint64_t *left) { (void)t; (void)left; return 0; }
void lapic_delay_us(uint32_t us) { (void)us; }
void lapic_delay_ms(uint32_t ms) { (void)ms; }
void snd_udelay(uint32_t us) { (void)us; }
void snd_mdelay(uint32_t ms) { (void)ms; }
unsigned int pci_cfg_read32(unsigned char b, unsigned char d, unsigned char f,
			    unsigned char off)
{
	(void)b;
	(void)d;
	(void)f;
	return off == 0x2c ? F->pci_ssid : 0;
}
uint32_t pci_cfg_read32_dev(const pci_device_t *d, unsigned char off)
{
	(void)d;
	return off == 0x2c ? F->pci_ssid : 0;
}
void snd_card_event(struct snd_card *card, uint32_t type, uint32_t id,
		    uint32_t value)
{
	(void)card;
	(void)value;
	if (type == AUDIO_EV_INPUT) {
		now_events++;
		last_input = id;
	}
}
void snd_jack_report(struct snd_card *card, uint32_t id, int present)
{
	(void)card;
	(void)id;
	(void)present;
}

static int hdmi_match(struct hda_codec *c)
{
	(void)c;
	return 0;
}
const struct hda_vendor_driver hda_hdmi_driver = { .name = "display",
						   .match = hdmi_match };
int hda_hdmi_get_outputs(struct hda_codec *c, struct audio_output_desc *o,
			 int max)
{
	(void)c;
	(void)o;
	(void)max;
	return 0;
}
int hda_hdmi_set_mute(struct hda_codec *c, uint32_t m)
{
	(void)c;
	(void)m;
	return 0;
}
int hda_hdmi_get_mute(struct hda_codec *c, uint32_t *m)
{
	(void)c;
	(void)m;
	return 0;
}
long hda_hdmi_dump(struct hda_codec *c, char *b, size_t n)
{
	(void)c;
	(void)b;
	(void)n;
	return 0;
}

/* ---- following the signal ------------------------------------------------- */

struct heard {
	uint8_t on[256]; /* pins that reach the converter */
	int gain[256]; /* and how loud, 1/100 dB, left */
	int gain_r[256];
	uint8_t why; /* the node that stopped the pin looked for */
	const char *reason;
};

static int amp_open(const struct fk_node *w, int dir, int idx, int ch,
		    int *gain)
{
	const struct hda_widget *k = hda_widget(C, (uint8_t)(w - F->n));
	uint32_t caps, v, bit = dir ? AC_WCAP_OUT_AMP : AC_WCAP_IN_AMP;

	/* some chips have amplifiers they do not report; the driver knows */
	if (!(w->wcaps & bit) && !(k && (k->caps & bit)))
		return 1;
	caps = !(w->wcaps & bit)  ? hda_amp_caps(C, k->nid, dir) :
	       w->ampcaps[dir]	  ? w->ampcaps[dir] :
				    F->ampcaps[dir];
	if (!dir && single_in_amp(w))
		idx = 0;
	v = w->amp[dir][idx & 0x3f][ch];
	if ((caps & AC_AMPCAP_MUTE) && (v & AC_AMP_MUTE))
		return 0;
	if (hda_amp_nsteps(caps))
		*gain += hda_amp_step_db(caps, v & AC_AMP_GAIN);
	return 1;
}

static void trace(struct heard *h, uint8_t nid, int depth, int ch, int gain,
		  uint8_t want)
{
	const struct fk_node *w = &F->n[nid];
	uint32_t t = wtype(w);

	if (depth > 10)
		return;
	if (t == AC_WID_PIN && depth) {
		if (!amp_open(w, 0, 0, ch, &gain)) {
			if (nid == want) {
				h->why = nid;
				h->reason = "pin muted";
			}
			return;
		}
		if (!(w->pinctl & AC_PINCTL_IN_EN)) {
			if (nid == want) {
				h->why = nid;
				h->reason = "pin input off";
			}
			return;
		}
		if (!ch) {
			h->on[nid] = 1;
			h->gain[nid] = gain;
		} else {
			h->on[nid] |= 2;
			h->gain_r[nid] = gain;
		}
		return;
	}
	if (t == AC_WID_AUD_OUT)
		return;
	if ((w->wcaps & AC_WCAP_POWER) && w->power) {
		h->why = nid;
		h->reason = "powered down";
		return;
	}
	if (depth && !amp_open(w, 1, 0, ch, &gain)) {
		h->why = nid;
		h->reason = "output muted";
		return;
	}
	for (int i = 0; i < w->nconn; i++) {
		int g = gain;

		if (t != AC_WID_AUD_MIX && w->nconn > 1 && w->sel != i)
			continue;
		if (!amp_open(w, 0, i, ch, &g)) {
			if (!h->why || w->conn[i] == want) {
				h->why = nid;
				h->reason = "input muted";
			}
			continue;
		}
		trace(h, w->conn[i], depth + 1, ch, g, want);
	}
}

/* Can the pin reach this converter at all? */
static int reach(uint8_t from, uint8_t pin, int depth)
{
	const struct fk_node *w = &F->n[from];

	if (depth > 9)
		return 0;
	for (int i = 0; i < w->nconn; i++) {
		uint8_t n = w->conn[i];
		uint32_t t = wtype(&F->n[n]);

		if (n == pin)
			return 1;
		if (n && (t == AC_WID_AUD_MIX || t == AC_WID_AUD_SEL) &&
		    reach(n, pin, depth + 1))
			return 1;
	}
	return 0;
}

static uint8_t recording_adc(void)
{
	uint8_t adc = 0;

	for (int n = 1; n < 256; n++)
		if (F->n[n].valid && wtype(&F->n[n]) == AC_WID_AUD_IN &&
		    F->n[n].stream == 0x10) {
			CHECK(!adc, "two converters record: %02x %02x", adc, n);
			adc = (uint8_t)n;
		}
	return adc;
}

static uint32_t best_vref(const struct fk_node *w)
{
	uint32_t v = (w->pincap >> 8) & 0xff;

	if ((v & (1 << 4)) && (w->dump_pinctl & 7) != 1)
		return 4;
	if (v & (1 << 1))
		return 1;
	if (v & (1 << 5))
		return 5;
	if (v & (1 << 2))
		return 2;
	return 0;
}

static void listen(struct hda_codec *c, int i, struct heard *h, int strict)
{
	struct hda_in *in = &c->spec.in[i];
	uint8_t adc = recording_adc();

	kmemset(h, 0, sizeof(*h));
	CHECK(adc, "%s: nothing records", in->name);
	if (!adc)
		return;
	trace(h, adc, 0, 0, 0, in->pin);
	trace(h, adc, 0, 1, 0, in->pin);
	if (c->inv_dmic && in->internal && in->type == AC_JACK_MIC_IN)
		CHECK(h->on[in->pin] == 1 ||
			      h->gain_r[in->pin] + 1000 < h->gain[in->pin],
		      "%s: both channels of an inverted pair", in->name);
	else if (F->n[in->pin].wcaps & AC_WCAP_STEREO)
		CHECK(h->on[in->pin] != 1 &&
			      h->gain[in->pin] == h->gain_r[in->pin],
		      "%s: left and right differ", in->name);
	CHECK(h->on[in->pin] & 1, "%s (pin %02x) not heard by ADC %02x: node "
	      "%02x %s", in->name, in->pin, adc, h->why,
	      h->reason ? h->reason : "selects something else");
	if (!strict)
		return;
	for (int n = 1; n < 256; n++)
		if (n != in->pin && h->on[n])
			CHECK(0, "%s: pin %02x is recorded as well", in->name,
			      n);
}

static void pick(struct hda_codec *c, uint32_t mode, uint32_t id)
{
	struct audio_setoutput s;

	kmemset(&s, 0, sizeof(s));
	s.mode = mode;
	s.id = id;
	CHECK(hda_codec_set_input(c, &s) == 0, "input %x refused", id);
}

/* As after a reset: everything shut.  0 for a codec this test leaves out. */
static int power_on(void)
{
	for (int n = 1; n < 256; n++) {
		struct fk_node *w = &F->n[n];

		if (!w->valid)
			continue;
		for (int i = 0; i < FK_CONNS; i++)
			for (int d = 0; d < 2; d++)
				w->amp[d][i][0] = w->amp[d][i][1] = 0x80;
		if (w->wcaps & AC_WCAP_POWER)
			w->power = 3;
		if ((w->dump_pinctl & 0x27) == 0x21)
			w->pinctl = w->dump_pinctl;
		if (w->pincap & (AC_PINCAP_HDMI | AC_PINCAP_DP))
			return 0;
	}
	if (!F->first || F->first == 1)
		return 0;
	F->single_adc_amp = (F->vendor >> 16) == 0x10ec ||
			    F->vendor == 0x14f15045;
	return 1;
}

int hda_mic_test(struct fk_codec *f, int show)
{
	struct hda_codec *c = 0;
	struct hda_codec_priv *p;
	struct hda_spec *s;
	struct heard h;
	int nwant = 0, rc, internal = -1;
	static uint32_t cards[64];

	F = f;
	bad_here = 0;
	kmemset(bus, 0, sizeof(bus));
	if (!power_on())
		return 0;

	/* ASUS X101CH: the jack's microphone is only biased with a plug in
	 * the headphone jack */
	if (F->subsys == 0x10438516)
		F->n[0x21].present = 1;

	kmemset(&ctrl, 0, sizeof(ctrl));
	kmemset(&pci, 0, sizeof(pci));
	ctrl.pci = &pci;
	ctrl.card = (struct snd_card *)(void *)cards;
	rc = hda_codec_probe(&ctrl, F->addr, &c);
	if (rc < 0 || !c) {
		if (show)
			say("%s: %s: probe %d\n", F->file, F->name, rc);
		return 0;
	}
	C = c;
	p = hda_priv(c);
	s = &c->spec;

	/* every microphone and line input that can be recorded is offered */
	for (uint32_t k = 0; k < c->num_nodes; k++) {
		struct hda_widget *w = &c->w[k];
		uint32_t dev = hda_cfg_device(w->pin_cfg);
		int ok = 0;

		if (w->type != AC_WID_PIN || !(w->pincap & AC_PINCAP_IN) ||
		    hda_cfg_port(w->pin_cfg) == AC_JACK_PORT_NONE ||
		    (dev != AC_JACK_MIC_IN && dev != AC_JACK_LINE_IN))
			continue;
		for (int n = 1; n < 256 && !ok; n++)
			ok = F->n[n].valid &&
			     wtype(&F->n[n]) == AC_WID_AUD_IN &&
			     !(F->n[n].wcaps & AC_WCAP_DIGITAL) &&
			     reach((uint8_t)n, w->nid, 0);
		if (!ok)
			continue;
		nwant++;
		ok = 0;
		for (int i = 0; i < s->nin; i++)
			ok |= s->in[i].pin == w->nid;
		CHECK(ok, "pin %02x (%08x) is not offered", w->nid, w->pin_cfg);
	}
	if (!s->nin) {
		CHECK(!nwant, "no inputs at all");
		hda_codec_free(c);
		return 0;
	}

	CHECK(hda_codec_setup_stream(c, AUDIO_DIR_CAPTURE, 1, 2, 0x11) == 0,
	      "capture stream refused");

	if (show) {
		say("%s: %s [%s] %s\n", F->file, F->name, c->chip_name,
		    c->vendor ? c->vendor->name : "generic");
		for (int i = 0; i < s->nout; i++)
			say("  out %s: %02x <- %02x\n", s->out[i].name,
			    s->out[i].pin, s->out[i].dac);
	}

	for (int i = 0; i < s->nin; i++) {
		struct hda_in *in = &s->in[i];
		struct fk_node *w = &F->n[in->pin];
		int lo = 0, hi = 0, mid;
		struct audio_volume v;

		if (in->internal && in->type == AC_JACK_MIC_IN && internal < 0)
			internal = i;
		pick(c, AUDIO_OUTSEL_ID, in->id);
		CHECK(p->in_active == i, "%s not active", in->name);
		listen(c, i, &h, 1);
		mid = h.gain[in->pin];
		/* (biased by the headset recognition once plugged) */
		if (in->type == AC_JACK_MIC_IN &&
		    !(headset_recog() && in->pin == 0x19))
			CHECK((w->pinctl & 7) == best_vref(w) ||
				      c->vendor == &hda_realtek_driver,
			      "%s: bias %x, not %x", in->name, w->pinctl & 7,
			      best_vref(w));

		/* the capture volume acts on this input */
		if (hda_codec_get_volume(c, AUDIO_CTL_CAPTURE, &v) == 0 &&
		    v.steps > 1) {
			hda_codec_set_volume(c, AUDIO_CTL_CAPTURE, 10, 10);
			listen(c, i, &h, 0);
			lo = h.gain[in->pin];
			hda_codec_set_volume(c, AUDIO_CTL_CAPTURE, 100, 100);
			listen(c, i, &h, 0);
			hi = h.gain[in->pin];
			CHECK(hi > lo, "%s: capture volume does nothing",
			      in->name);
			hda_codec_set_volume(c, AUDIO_CTL_CAPTURE, v.left,
					     v.right);
			listen(c, i, &h, 0);
			CHECK(h.gain[in->pin] == mid,
			      "%s: volume restored to %d, was %d", in->name,
			      h.gain[in->pin], mid);
			CHECK(mid >= -300, "%s: recorded at %d/100 dB",
			      in->name, mid);
		}
		if (hda_codec_get_volume(c, AUDIO_CTL_MIC_BOOST, &v) == 0) {
			int b;

			hda_codec_set_volume(c, AUDIO_CTL_MIC_BOOST, 100, 100);
			listen(c, i, &h, 0);
			b = h.gain[in->pin];
			if (show)
				say("  in %s: pin %02x -> ADC %02x, %d dB, volume %d..%d, boost %d%s%s\n",
				    in->name, in->pin, in->adc, mid / 100,
				    lo / 100, hi / 100, (b - mid) / 100,
				    in->internal ? ", internal" : "",
				    in->jack_detect ? ", jack" : "");
			/* one that is announced works; without one the
			 * sound server amplifies */
			CHECK(v.steps > 1 ? b > mid : b == mid,
			      "%s: boost %d in %u steps", in->name, b - mid,
			      v.steps);
			hda_codec_set_volume(c, AUDIO_CTL_MIC_BOOST, 0, 0);
		} else if (show) {
			say("  in %s: pin %02x -> ADC %02x, %d dB, volume %d..%d, no boost%s%s\n",
			    in->name, in->pin, in->adc, mid / 100, lo / 100,
			    hi / 100, in->internal ? ", internal" : "",
			    in->jack_detect ? ", jack" : "");
		}
	}

	/* automatic choice: nothing plugged, then each microphone in turn;
	 * the levels stay as set */
	hda_codec_set_volume(c, AUDIO_CTL_CAPTURE, 90, 90);
	hda_codec_set_volume(c, AUDIO_CTL_MIC_BOOST, 40, 40);
	pick(c, AUDIO_OUTSEL_AUTO, 0);
	if (show)
		say("  automatic: %s\n", s->in[p->in_active].name);
	if (internal >= 0)
		CHECK(s->in[p->in_active].internal,
		      "automatic choice is %s, not the internal microphone",
		      s->in[p->in_active].name);
	else
		CHECK(s->in[p->in_active].type == AC_JACK_MIC_IN ||
			      nwant == 0 || !({
				      int any = 0;
				      for (int i = 0; i < s->nin; i++)
					      any |= s->in[i].type ==
						     AC_JACK_MIC_IN;
				      any;
			      }),
		      "automatic choice is %s although there is a microphone",
		      s->in[p->in_active].name);
	for (int i = 0; i < s->nin; i++) {
		struct hda_in *in = &s->in[i];
		int want;

		if (!in->jack_detect || in->type != AC_JACK_MIC_IN ||
		    in->internal)
			continue;
		F->n[in->pin].present = 1;
		hda_codec_poll_jacks(c);
		CHECK(p->in_active == i, "%s plugged, %s records", in->name,
		      s->in[p->in_active].name);
		listen(c, p->in_active, &h, 1);
		want = h.gain[in->pin];
		if (c->vendor != &hda_realtek_driver)
			CHECK((F->n[in->pin].pinctl & 7) ==
				      best_vref(&F->n[in->pin]),
			      "%s: bias %x when plugged", in->name,
			      F->n[in->pin].pinctl & 7);
		hda_codec_set_volume(c, AUDIO_CTL_CAPTURE, 90, 90);
		listen(c, p->in_active, &h, 1);
		CHECK(h.gain[in->pin] == want, "%s: plugging changed the level",
		      in->name);
		F->n[in->pin].present = 0;
		hda_codec_poll_jacks(c);
	}
	/* with a headset in the headphone jack the microphones still work */
	for (int i = 0; i < s->nout; i++)
		if (s->out[i].jack_detect)
			F->n[s->out[i].pin].present = 1;
	hda_codec_poll_jacks(c);
	for (int i = 0; i < s->nin; i++) {
		pick(c, AUDIO_OUTSEL_ID, s->in[i].id);
		listen(c, i, &h, 1);
	}
	hda_codec_free(c);
	return 1;
}

/* ---- several codecs on one card ------------------------------------------- */

static struct hda_codec *G; /* the one that stands for all */

static void look_at(struct hda_codec *c)
{
	C = c;
	F = bus[c->addr];
}

static int conv_with(struct hda_codec *c, uint32_t type, uint8_t stream)
{
	int n = 0;

	look_at(c);
	for (int i = 1; i < 256; i++)
		n += F->n[i].valid && wtype(&F->n[i]) == type &&
		     F->n[i].stream == stream;
	return n;
}

/* Exactly the outputs `want' says are open, on every codec. */
static void only_outputs(int (*want)(const struct hda_out *, uint32_t),
			 uint32_t arg, const char *when)
{
	for (int g = 0; g < ctrl.ngroup; g++) {
		struct hda_codec *c = ctrl.group[g];

		look_at(c);
		for (int i = 0; i < c->spec.nout; i++) {
			struct hda_out *o = &c->spec.out[i];
			int on = !!(F->n[o->pin].pinctl & AC_PINCTL_OUT_EN);

			CHECK(on == want(o, arg), "%s: codec %d %s is %s", when,
			      c->addr, o->name, on ? "on" : "off");
		}
	}
}

static int is_id(const struct hda_out *o, uint32_t id)
{
	return o->id == id;
}

static int is_hp(const struct hda_out *o, uint32_t x)
{
	(void)x;
	return o->type == AUDIO_OUT_HEADPHONE &&
	       (!o->jack_detect || o->present);
}

static int is_open(const struct hda_out *o, uint32_t x)
{
	(void)x;
	return o->type != AUDIO_OUT_SPDIF && (!o->jack_detect || o->present);
}

/* One codec records, from this input, and it is the one shown as active. */
static void only_input(struct hda_codec *c, int i, const char *when)
{
	struct heard h;
	int active = 0;

	for (int g = 0; g < ctrl.ngroup; g++) {
		struct hda_codec *m = ctrl.group[g];
		struct audio_outputs o;

		CHECK(conv_with(m, AC_WID_AUD_IN, 0x20) == (m == c),
		      "%s: codec %d has %d converters recording", when,
		      m->addr, conv_with(m, AC_WID_AUD_IN, 0x20));
		CHECK(hda_group_get_inputs(m, &o) == 0, "no input list");
		for (uint32_t k = 0; k < o.count; k++)
			if (o.out[k].active) {
				active++;
				CHECK(o.out[k].id == c->spec.in[i].id,
				      "%s: %s shown as active", when,
				      o.out[k].name);
			}
	}
	CHECK(active == 1, "%s: %d inputs active", when, active);
	look_at(c);
	for (int n = 1; n < 256; n++)
		if (F->n[n].valid && wtype(&F->n[n]) == AC_WID_AUD_IN &&
		    F->n[n].stream == 0x20) {
			F->n[n].stream = 0x10; /* what listen() looks for */
			listen(c, i, &h, 1);
			F->n[n].stream = 0x20;
			break;
		}
}

static int usable_anywhere(void)
{
	for (int g = 0; g < ctrl.ngroup; g++)
		for (int i = 0; i < ctrl.group[g]->spec.nout; i++)
			if (is_open(&ctrl.group[g]->spec.out[i], 0))
				return 1;
	return 0;
}

static int nout_seen[2], nin_seen[2];

int hda_group_test(struct fk_codec *f, int n, int show)
{
	static uint32_t cards[64];
	struct hda_codec *all[16];
	struct snd_pcm_hw play, cap;
	struct audio_setoutput s;
	struct audio_volume v;
	int nall = 0, able = 0, rest = -1, rc;
	struct hda_codec *rest_c = 0;

	kmemset(bus, 0, sizeof(bus));
	kmemset(&ctrl, 0, sizeof(ctrl));
	kmemset(&pci, 0, sizeof(pci));
	kmemset(&s, 0, sizeof(s));
	ctrl.pci = &pci;
	ctrl.card = (struct snd_card *)(void *)cards;
	bad_here = 0;
	for (int i = 0; i < n; i++) {
		F = &f[i];
		if (f[i].addr > 14 || bus[f[i].addr] || !power_on())
			continue;
		bus[f[i].addr] = F;
		if (hda_codec_probe(&ctrl, F->addr, &ctrl.codec[F->addr]) < 0 ||
		    !ctrl.codec[F->addr]) {
			ctrl.codec[F->addr] = 0;
			bus[F->addr] = 0;
			continue;
		}
		all[nall++] = ctrl.codec[F->addr];
		able += all[nall - 1]->spec.nout + all[nall - 1]->spec.nin > 0;
	}
	F = &f[0];
	if (able < 2)
		goto out;
	ctrl.flags = HDA_F_VM;
	CHECK(hda_group_form(&ctrl) && !ctrl.ngroup, "emulated codecs joined");
	ctrl.flags = 0;
	G = hda_group_form(&ctrl);
	CHECK(G, "nobody stands for the codecs");
	if (!ctrl.ngroup) {
		if (show)
			say("  codecs %x and %x do not join\n",
			    all[0]->vendor_id, all[1]->vendor_id);
		able = 0;
		goto out;
	}
	if (show)
		for (int g = 0; g < ctrl.ngroup; g++) {
			struct hda_codec *c = ctrl.group[g];

			say("  codec %d %s:", c->addr, c->chip_name);
			for (int i = 0; i < c->spec.nout; i++)
				say(" [%s]", c->spec.out[i].name);
			for (int i = 0; i < c->spec.nin; i++)
				say(" (%s)", c->spec.in[i].name);
			say("\n");
		}

	for (int g = 0; g < 2; g++) {
		nout_seen[g] = ctrl.group[g]->spec.nout;
		nin_seen[g] = ctrl.group[g]->spec.nin;
	}

	/* every jack has a name and an id of its own */
	for (int a = 0; a < ctrl.ngroup; a++)
		for (int b = a + 1; b < ctrl.ngroup; b++) {
			struct hda_spec *x = &ctrl.group[a]->spec;
			struct hda_spec *y = &ctrl.group[b]->spec;

			for (int i = 0; i < x->nout; i++)
				for (int k = 0; k < y->nout; k++)
					CHECK(kstrcmp(x->out[i].name,
						      y->out[k].name) &&
						      x->out[i].id !=
							      y->out[k].id,
					      "two outputs %s", x->out[i].name);
			for (int i = 0; i < x->nin; i++)
				for (int k = 0; k < y->nin; k++)
					CHECK(kstrcmp(x->in[i].name,
						      y->in[k].name) &&
						      x->in[i].id !=
							      y->in[k].id,
					      "two inputs %s", x->in[i].name);
		}

	hda_group_pcm_hw(G, AUDIO_DIR_PLAYBACK, &play);
	hda_group_pcm_hw(G, AUDIO_DIR_CAPTURE, &cap);
	rc = hda_group_setup_stream(G, AUDIO_DIR_PLAYBACK, 1, 2, 0x11);
	CHECK((rc == 0) == !!play.formats, "playback: %d", rc);
	rc = hda_group_setup_stream(G, AUDIO_DIR_CAPTURE, 2, 2, 0x11);
	CHECK((rc == 0) == !!cap.formats, "capture: %d", rc);

	/* playing: each codec listens, the chosen output alone is open */
	for (int g = 0; g < ctrl.ngroup; g++) {
		struct hda_codec *c = ctrl.group[g];

		look_at(c);
		for (int i = 0; i < c->spec.nout; i++)
			CHECK(F->n[c->spec.out[i].dac].stream == 0x10,
			      "codec %d %s does not get the stream", c->addr,
			      c->spec.out[i].name);
		s.mode = AUDIO_OUTSEL_ID;
		for (int i = 0; i < c->spec.nout; i++) {
			s.id = c->spec.out[i].id;
			CHECK(hda_group_set_output(G, &s) == 0, "output refused");
			only_outputs(is_id, s.id, "chosen");
		}
	}
	s.id = 0xfe;
	CHECK(hda_group_set_output(G, &s) == -ENOENT, "output fe exists");
	s.mode = AUDIO_OUTSEL_AUTO;
	s.id = 0;
	CHECK(hda_group_set_output(G, &s) == 0, "automatic refused");

	/* automatic: a headphone anywhere silences the rest everywhere */
	if (usable_anywhere())
		only_outputs(is_open, 0, "nothing plugged");
	for (int g = 0; g < ctrl.ngroup; g++) {
		struct hda_codec *c = ctrl.group[g];

		for (int i = 0; i < c->spec.nout; i++) {
			struct hda_out *o = &c->spec.out[i];

			if (!o->jack_detect || o->type != AUDIO_OUT_HEADPHONE ||
			    !c->spec.auto_mute)
				continue;
			bus[c->addr]->n[o->pin].present = 1;
			hda_codec_poll_jacks(c);
			only_outputs(is_hp, 0, "headphone in");
			bus[c->addr]->n[o->pin].present = 0;
			hda_codec_poll_jacks(c);
			if (usable_anywhere())
				only_outputs(is_open, 0, "headphone out");
		}
	}

	/* recording: chosen, then automatic with a stream running */
	s.mode = AUDIO_OUTSEL_ID;
	for (int g = 0; g < ctrl.ngroup; g++) {
		struct hda_codec *c = ctrl.group[g];

		for (int i = 0; i < c->spec.nin; i++) {
			struct audio_outputs o;

			s.id = c->spec.in[i].id;
			CHECK(hda_group_set_input(G, &s) == 0, "input refused");
			only_input(c, i, "chosen");
			hda_group_get_inputs(G, &o);
			CHECK(o.mode == AUDIO_OUTSEL_ID && o.selected == s.id,
			      "choice shown as %u %x", o.mode, o.selected);
			/* stop and start: the same one again */
			hda_group_cleanup_stream(G, AUDIO_DIR_CAPTURE);
			for (int k = 0; k < ctrl.ngroup; k++)
				CHECK(!conv_with(ctrl.group[k], AC_WID_AUD_IN,
						 0x20), "still records");
			hda_group_setup_stream(G, AUDIO_DIR_CAPTURE, 2, 2, 0x11);
			only_input(c, i, "started again");
			/* its level is the one that is read and set */
			rc = hda_group_set_volume(G, AUDIO_CTL_CAPTURE, 70, 70);
			CHECK(rc == 0, "capture volume: %d", rc);
			CHECK(hda_codec_get_volume(c, AUDIO_CTL_CAPTURE, &v) ==
				      0 && v.left == 70,
			      "capture volume %u", v.left);
			hda_group_get_volume(G, AUDIO_CTL_CAPTURE, &v);
			CHECK(v.left == 70, "capture volume read as %u", v.left);
		}
	}
	s.id = 0xfe;
	CHECK(hda_group_set_input(G, &s) == -ENOENT, "input fe exists");
	s.mode = AUDIO_OUTSEL_AUTO;
	s.id = 0;
	if (cap.formats)
		CHECK(hda_group_set_input(G, &s) == 0, "automatic refused");
	for (int g = 0; g < ctrl.ngroup; g++) {
		struct hda_codec *c = ctrl.group[g];
		const struct hda_codec_priv *p = hda_priv(c);

		if (c->spec.nin && !p->in_off) {
			rest_c = c;
			rest = p->in_active;
			if (show)
				say("  automatic: %s\n", c->spec.in[rest].name);
			only_input(c, rest, "automatic");
		}
		for (int i = 0; i < c->spec.nin; i++)
			CHECK(!c->spec.in[i].internal ||
				      c->spec.in[i].type != AC_JACK_MIC_IN ||
				      (rest_c || g + 1 < ctrl.ngroup),
			      "internal microphone passed over");
	}
	for (int g = 0; g < ctrl.ngroup; g++) {
		struct hda_codec *c = ctrl.group[g];

		for (int i = 0; i < c->spec.nin; i++) {
			struct hda_in *in = &c->spec.in[i];
			int ev = now_events;

			if (!in->jack_detect || in->type != AC_JACK_MIC_IN ||
			    in->internal)
				continue;
			bus[c->addr]->n[in->pin].present = 1;
			hda_codec_poll_jacks(c);
			only_input(c, i, "plugged");
			CHECK((c == rest_c && i == rest) ||
				      (now_events == ev + 1 &&
				       last_input == in->id),
			      "%d events, input %x", now_events - ev,
			      last_input);
			bus[c->addr]->n[in->pin].present = 0;
			hda_codec_poll_jacks(c);
			only_input(rest_c, rest, "unplugged");
		}
	}

	/* one master volume and mute for all */
	hda_group_set_volume(G, AUDIO_CTL_MASTER, 40, 40);
	hda_group_set_mute(G, AUDIO_CTL_MASTER, 1);
	for (int g = 0; g < ctrl.ngroup; g++) {
		struct hda_codec *c = ctrl.group[g];
		uint32_t m = 1;

		if (!c->spec.nout)
			continue;
		hda_codec_get_volume(c, AUDIO_CTL_MASTER, &v);
		hda_codec_get_mute(c, AUDIO_CTL_MASTER, &m);
		CHECK(v.left == 40 && m, "codec %d: master %u, mute %u",
		      c->addr, v.left, m);
	}
	hda_group_cleanup_stream(G, AUDIO_DIR_PLAYBACK);
	hda_group_cleanup_stream(G, AUDIO_DIR_CAPTURE);
	for (int g = 0; g < ctrl.ngroup; g++)
		CHECK(!conv_with(ctrl.group[g], AC_WID_AUD_OUT, 0x10) &&
			      !conv_with(ctrl.group[g], AC_WID_AUD_IN, 0x20),
		      "a converter still listens");
	for (int g = 0; g < ctrl.ngroup; g++)
		CHECK(!hda_priv(ctrl.group[g])->seq_busy, "still locked");
out:
	ctrl.ngroup = 0;
	for (int i = 0; i < nall; i++)
		hda_codec_free(all[i]);
	kmemset(bus, 0, sizeof(bus));
	return able >= 2;
}

int hda_split_test(struct fk_codec *f, int show)
{
	CHECK(hda_group_test(f, 2, show), "the codecs do not join");
	CHECK(nout_seen[0] == 1 && nout_seen[1] == 1, "outputs %d and %d",
	      nout_seen[0], nout_seen[1]);
	/* the board's headset microphone is where the headphones are */
	CHECK(nin_seen[0] == 0 && nin_seen[1] > 0, "inputs %d and %d",
	      nin_seen[0], nin_seen[1]);
	return 1;
}

void hda_mic_totals(int *c, int *f)
{
	*c = checks;
	*f = failed;
}

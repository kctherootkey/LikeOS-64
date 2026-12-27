// Host test: the sound devices behind the audio DSP.  Every topology the
// image ships is loaded with the kernel's own parser; its devices are set
// up, run and torn down the way the PCM side does it, against a firmware
// that only knows the modules of the platform's real image and refuses what
// a real one would (dsp.h).  The built-in microphones of a machine whose
// speakers hang off the HDA codec are looked at in detail, the devices of
// every other machine, SoundWire ones among them, in one go.
//
// Copyright (C) 2026 The LikeOS Project

#include "../../kernel/dev/sound/sof_regs.h"
#include "../../kernel/dev/sound/sof_tplg_internal.h"

extern int shim_quiet;
void shim_say(const char *fmt, ...);
const char *shim_file(const char *dir, int n);
int firmware_request(const char *name, void **data, size_t *len);
void firmware_release(void *data);

static int fails, checks;
#define CHECK(c, ...)                                  \
	do {                                           \
		checks++;                              \
		if (!(c)) {                            \
			fails++;                       \
			shim_say("  FAIL " __VA_ARGS__); \
			shim_say("\n");                \
		}                                      \
	} while (0)

/* ---- the firmware's modules, from its manifest --------------------------- */

#define MAXMOD 128
#define MAXCFG 64
static struct {
	uint8_t uuid[16];
	char name[9];
	uint32_t type, inst_max;
	uint16_t id;
	int ncfg;
	struct sof_man4_module_config cfg[MAXCFG];
} mods[MAXMOD];
static int nmods;
static const char *lib_dir;

static void load_modules(const char *file, int lib)
{
	uint8_t *d;
	size_t len;
	void *v;

	if (firmware_request(file, &v, &len))
		return;
	d = v;
	uint32_t ext = *(uint32_t *)(d + 4);
	uint8_t *fw = d + ext + 0x2000;
	const struct sof_man4_fw_hdr *h = (void *)fw;
	const struct sof_man4_module *m = (void *)(fw + h->len);
	const struct sof_man4_module_config *cfg =
		(const void *)(m + h->num_module_entries);

	for (uint32_t i = 0; i < h->num_module_entries && nmods < MAXMOD; i++) {
		kmemcpy(mods[nmods].uuid, m[i].uuid, 16);
		kmemcpy(mods[nmods].name, m[i].name, 8);
		mods[nmods].type = m[i].type;
		mods[nmods].inst_max = m[i].instance_max_count;
		mods[nmods].id = (uint16_t)((lib << 12) | i);
		mods[nmods].ncfg = (int)m[i].cfg_count;
		CHECK(m[i].cfg_count <= MAXCFG, "%s: %u configurations",
		      mods[nmods].name, (unsigned)m[i].cfg_count);
		if (mods[nmods].ncfg > MAXCFG)
			mods[nmods].ncfg = MAXCFG;
		kmemcpy(mods[nmods].cfg, cfg + m[i].cfg_offset,
			(size_t)mods[nmods].ncfg * sizeof(*cfg));
		nmods++;
	}
	firmware_release(v);
}

int sof_fw_module_find(struct sof_dev *sdev, const uint8_t uuid[16],
		       struct sof_fw_module_info *out)
{
	int tried = 0;

	(void)sdev;
again:
	for (int i = 0; i < nmods; i++)
		if (!kmemcmp(mods[i].uuid, uuid, 16)) {
			kmemset(out, 0, sizeof(*out));
			out->module_id = mods[i].id;
			out->type = mods[i].type;
			out->instance_max = (uint16_t)mods[i].inst_max;
			out->is_pages = 1;
			return 0;
		}
	if (lib_dir && !tried++) {
		/* a module of its own library, named after the UUID */
		char path[160];

		ksnprintf(path, sizeof(path),
			  "%s/%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X.bin",
			  lib_dir, uuid[3], uuid[2], uuid[1], uuid[0], uuid[5],
			  uuid[4], uuid[7], uuid[6], uuid[8], uuid[9], uuid[10],
			  uuid[11], uuid[12], uuid[13], uuid[14], uuid[15]);
		load_modules(path, 1);
		goto again;
	}
	shim_say("  module %02x%02x%02x%02x-%02x%02x-%02x%02x not in the firmware\n",
		 uuid[3], uuid[2], uuid[1], uuid[0], uuid[5], uuid[4], uuid[7],
		 uuid[6]);
	return -ENOENT;
}

/* the figure measured for these chunks, 0 without one */
static uint32_t cfg_cpc(int mod, uint32_t ibs, uint32_t obs)
{
	uint32_t cpc = 0;

	for (int k = 0; k < mods[mod].ncfg; k++) {
		const struct sof_man4_module_config *c = &mods[mod].cfg[k];

		if (c->ibs == ibs && c->obs == obs && c->cpc > cpc)
			cpc = c->cpc;
	}
	return cpc;
}

uint32_t sof_fw_module_cpc(struct sof_dev *sdev, const uint8_t uuid[16],
			   uint32_t ibs, uint32_t obs)
{
	(void)sdev;
	for (int i = 0; i < nmods; i++)
		if (!kmemcmp(mods[i].uuid, uuid, 16))
			return cfg_cpc(i, ibs, obs);
	return 0;
}

static uint32_t manifest_cpc(uint32_t id, uint32_t ibs, uint32_t obs)
{
	for (int i = 0; i < nmods; i++)
		if (mods[i].id == id)
			return cfg_cpc(i, ibs, obs);
	return 0;
}

/* ---- the firmware -------------------------------------------------------- */

#include "dsp.h"

static struct {
	int inits, pipes, binds, unbinds, deletes, running;
	int dmic_seen, host_seen;
	uint32_t dmic_blob_words;
	uint32_t dmic_node, host_node;
	uint32_t rate_in, rate_out, ch_out, bits_out;
} fw;

static const char *mod_name(uint32_t id)
{
	for (int i = 0; i < nmods; i++)
		if (mods[i].id == id)
			return mods[i].name;
	return "?";
}

int sof_ipc4_send(struct sof_dev *sdev, uint32_t primary, uint32_t ext,
		  const void *data, size_t len, void *reply, size_t reply_max)
{
	uint32_t type = (primary >> 24) & 0x1f;
	int rc = dsp_message(primary, ext, mod_name(primary & 0xffff), data, len);

	(void)sdev; (void)reply; (void)reply_max;
	if (rc)
		return rc;
	if (primary & (1u << 30)) { /* to a module */
		uint32_t id = primary & 0xffff;

		switch (type) {
		case IPC4_MOD_INIT_INSTANCE: {
			const struct ipc4_copier_data *cd = data;
			const char *n = mod_name(id);

			fw.inits++;
			CHECK(((ext & 0xffff) * 4) >= len ||
			      (ext & 0xffff) * 4 == len,
			      "%s: init says %u words, payload %u bytes", n,
			      ext & 0xffff, (unsigned)len);
			if (kstrncmp(n, "COPIER", 6))
				break;
			CHECK(sizeof(*cd) + cd->gtw_cfg.config_length * 4 <=
				      len, "copier payload shorter than it says");
			if (((cd->gtw_cfg.node_id >> 8) & 0x1f) == 11) {
				fw.dmic_seen++;
				fw.dmic_node = cd->gtw_cfg.node_id;
				fw.dmic_blob_words = cd->gtw_cfg.config_length;
				fw.rate_in = cd->base.audio_fmt.sampling_frequency;
				if (sdev->platform >= SOF_PLAT_LNL) {
					/* the last 156 bytes: type, length,
					 * method, channel, stream, ... */
					const uint32_t *d = (const void *)
						((const uint8_t *)(cd + 1) +
						 cd->gtw_cfg.config_length * 4 -
						 156);

					CHECK(d[0] == 0x1000 && d[3] == 4 &&
					      d[4] == 5,
					      "link DMA record: type %#x channel %u stream %u",
					      d[0], d[3], d[4]);
				}
			} else if (((cd->gtw_cfg.node_id >> 8) & 0x1f) == 1) {
				fw.host_seen++;
				fw.host_node = cd->gtw_cfg.node_id;
				fw.rate_out = cd->out_format.sampling_frequency;
				fw.ch_out = cd->out_format.fmt_cfg & 0xff;
				fw.bits_out = (cd->out_format.fmt_cfg >> 8) & 0xff;
			}
			break;
		}
		case IPC4_MOD_BIND: fw.binds++; break;
		case IPC4_MOD_UNBIND: fw.unbinds++; break;
		}
		return 0;
	}
	switch (type) {
	case IPC4_GLB_CREATE_PIPELINE: fw.pipes++; break;
	case IPC4_GLB_DELETE_PIPELINE: fw.deletes++; break;
	case IPC4_GLB_SET_PIPELINE_STATE:
		fw.running = (primary & 0xffff) == IPC4_PIPE_RUNNING;
		break;
	}
	return 0;
}

static struct sof_host host;

/* The SoundWire side: every link takes a stream for each direction and
 * audio function, and tells the DSP host which one, as the real one does. */
static struct sdw_stream {
	int up, on;
	struct sof_hstream dma;
} sdw[SOF_MAX_SDW_LINKS][2][8];

int sdw_stream_prepare(struct sof_dev *s, int l, int d, uint32_t r, uint32_t c,
		       uint32_t b, uint32_t m)
{
	int fn = s->sdw_prep_function & 7, slot = 0;
	struct sdw_stream *st = &sdw[l][d][fn];
	struct sof_sdw_cfg *cfg;

	(void)m;
	CHECK(l >= 0 && l < SOF_MAX_SDW_LINKS && r && c && b,
	      "SoundWire link %d: %u Hz %u ch %u bit", l, r, c, b);
	if (st->up)
		return -EBUSY;
	st->up = 1;
	while (slot < SOF_MAX_SDW_CFG - 1 && host.sdwcfg[slot].used)
		slot++;
	CHECK(!host.sdwcfg[slot].used, "SoundWire: too many streams");
	cfg = &host.sdwcfg[slot];
	kmemset(cfg, 0, sizeof(*cfg));
	cfg->used = 1;
	cfg->link = l;
	cfg->alh_stream = l * 16 + slot;
	cfg->pcm_idx = host.prep_pcm;
	cfg->pcm_dir = d;
	cfg->rate = (uint32_t)fn;
	if (s->platform >= SOF_PLAT_LNL) {
		st->dma.tag = 1 + slot % 15;
		cfg->link_dma = &st->dma;
	}
	return 0;
}
int sdw_stream_enable(struct sof_dev *s, int l, int d, int on)
{
	struct sdw_stream *st = &sdw[l][d][s->sdw_prep_function & 7];

	CHECK(st->up && st->on != on, "SoundWire link %d: %s twice", l,
	      on ? "on" : "off");
	st->on = on;
	return 0;
}
int sdw_stream_release(struct sof_dev *s, int l, int d)
{
	struct sdw_stream *st = &sdw[l][d][s->sdw_prep_function & 7];

	CHECK(st->up && !st->on, "SoundWire link %d: released %s", l,
	      st->on ? "while it runs" : "twice");
	st->up = 0;
	for (int i = 0; i < SOF_MAX_SDW_CFG; i++)
		if (host.sdwcfg[i].used && host.sdwcfg[i].link == l &&
		    host.sdwcfg[i].pcm_dir == d &&
		    host.sdwcfg[i].rate == (uint32_t)(s->sdw_prep_function & 7))
			host.sdwcfg[i].used = 0;
	return 0;
}

/* What the machine's own tables say about a microphone or a port: nothing,
 * or something for whatever is asked. */
static int bios;
int sof_nhlt_get_blob(struct sof_dev *s, int type, int inst, int d, uint32_t r,
		      uint32_t c, uint32_t b, const void **blob, uint32_t *len)
{
	static const uint32_t words[64];

	(void)s; (void)type; (void)inst; (void)d; (void)r; (void)c; (void)b;
	if (!bios)
		return -ENOENT;
	*blob = words;
	*len = sizeof(words);
	return 0;
}
int sdw_intel_alh_to_pdi(int l, int a) { (void)l; return a & 0xf; }
int sof_dsp_sdw_dai_config(struct sof_dev *s, int l, int a, uint32_t r,
			   uint32_t c, uint32_t b)
{ (void)s; (void)l; (void)a; (void)r; (void)c; (void)b; return 0; }

static uint32_t dai_rate, dai_ch, dai_bits;
int sof_dsp_dmic_dai_config(struct sof_dev *s, uint32_t rate, uint32_t ch,
			    uint32_t bits, uint32_t *tag)
{
	dai_rate = rate;
	dai_ch = ch;
	dai_bits = bits;
	*tag = s->platform >= SOF_PLAT_LNL ? 5 : 0;
	return 0;
}

/* ---- the test ------------------------------------------------------------ */

static void start_machine(int plat, const char *ri, const char *ri2)
{
	static struct sof_chip chip;

	kmemset(&host, 0, sizeof(host));
	kmemset(&dsp, 0, sizeof(dsp));
	kmemset(sdw, 0, sizeof(sdw));
	chip.platform = plat;
	host.chip = &chip;
	host.s.platform = plat;
	host.s.fw_booted = 1;
	host.fw_ready = 1;
	host.prep_pcm = -1;
	nmods = 0;
	load_modules(ri, 0);
	if (ri2)
		load_modules(ri2, 1);
}

static void one(const char *tplg, const char *ri, const char *ri2, int plat,
		int mics)
{
	const struct sof_tplg_pcm *p = NULL;
	char path[160];
	int n, i, rc;

	start_machine(plat, ri, ri2);
	ksnprintf(path, sizeof(path), "intel/sof-ipc4-tplg/%s-%dch.tplg", tplg,
		  mics);
	shim_say("%s with %s (%d modules)\n", path, ri, nmods);

	rc = sof_tplg_load(&host.s, path);
	CHECK(rc == 0, "load: %d", rc);
	if (rc)
		return;
	n = sof_tplg_pcm_count(&host.s);
	for (i = 0; i < n; i++) {
		p = sof_tplg_pcm_get(&host.s, i);
		if (p->has_capture && !p->has_playback &&
		    p->dai_type == SOF_DAI_DMIC && p->input == SOF_INPUT_MIC)
			break;
	}
	CHECK(i < n, "no microphone device");
	if (i >= n)
		goto out;
	shim_say("  '%s' formats %#x rates %#x channels %u-%u\n", p->name,
		 p->formats, p->rates, p->channels_min, p->channels_max);
	CHECK(p->rates & AUDIO_RATE_48000, "no 48 kHz");

	static const struct { uint32_t fmt, bits; } f[] = {
		{ AUDIO_FMT_S16_LE, 16 }, { AUDIO_FMT_S24_LE, 24 },
		{ AUDIO_FMT_S32_LE, 32 } };
	for (unsigned k = 0; k < 3; k++) {
		if (!(p->formats & AUDIO_FMT_BIT(f[k].fmt)))
			continue;
		for (uint32_t ch = p->channels_min; ch <= p->channels_max; ch++) {
			int tag = 7;

			if (ch == 3)
				continue;
			kmemset(&fw, 0, sizeof(fw));
			rc = sof_tplg_pcm_prepare(&host.s, i, AUDIO_DIR_CAPTURE,
						  48000, ch, f[k].bits, tag);
			CHECK(rc == 0, "%u ch %u bit: prepare %d", ch, f[k].bits,
			      rc);
			if (rc)
				continue;
			CHECK(fw.dmic_seen == 1, "microphone copier seen %d times",
			      fw.dmic_seen);
			CHECK(fw.dmic_blob_words > 8, "microphone setup of %u words",
			      fw.dmic_blob_words);
			CHECK(fw.host_seen == 1 &&
			      (fw.host_node & 0xff) == (uint32_t)tag - 1,
			      "host copier node %#x", fw.host_node);
			CHECK(fw.rate_out == 48000 && fw.ch_out == ch &&
			      fw.bits_out == f[k].bits,
			      "host side gets %u Hz %u ch %u bit", fw.rate_out,
			      fw.ch_out, fw.bits_out);
			CHECK(fw.binds > 0, "nothing connected");
			rc = sof_tplg_pcm_trigger(&host.s, i, AUDIO_DIR_CAPTURE,
						  SND_TRIGGER_START);
			CHECK(rc == 0 && fw.running, "start %d: %s", rc,
			      dsp.why);
			rc = sof_tplg_pcm_trigger(&host.s, i, AUDIO_DIR_CAPTURE,
						  SND_TRIGGER_STOP);
			CHECK(rc == 0 && !fw.running, "stop %d", rc);
			rc = sof_tplg_pcm_free(&host.s, i, AUDIO_DIR_CAPTURE);
			CHECK(rc == 0 && fw.deletes == fw.pipes,
			      "free %d, %d of %d pipelines deleted", rc,
			      fw.deletes, fw.pipes);
			CHECK(!dsp_left() && !dsp.refused,
			      "%d left behind, %d messages refused: %s",
			      dsp_left(), dsp.refused, dsp.why);
			shim_say("  %u ch %u bit: %d modules in %d pipelines, %d connections; microphones %u Hz %u ch %u bit, setup %u words\n",
				 ch, f[k].bits, fw.inits, fw.pipes, fw.binds,
				 dai_rate, dai_ch, dai_bits,
				 fw.dmic_blob_words);
		}
	}
out:
	sof_tplg_free(&host.s);
}

/* ---- every device of a machine -------------------------------------------- */

#define MAXDEV 32
static struct {
	int idx, dir, tag;
} dev[MAXDEV];

static int dev_prepare(int i)
{
	const struct sof_tplg_pcm *p = sof_tplg_pcm_get(&host.s, dev[i].idx);
	uint32_t bits = p->formats & AUDIO_FMT_BIT(AUDIO_FMT_S32_LE) ? 32 :
			p->formats & AUDIO_FMT_BIT(AUDIO_FMT_S24_LE) ? 24 : 16;
	int rc;

	host.prep_pcm = dev[i].idx;
	rc = sof_tplg_pcm_prepare(&host.s, dev[i].idx, dev[i].dir, 48000,
				  p->channels_max > 2 ? p->channels_min :
							p->channels_max,
				  bits, dev[i].tag);
	host.prep_pcm = -1;
	return rc;
}

static int devices, streams;

/* Set every device up, start it, pause it, start it again after a stop and
 * let it go: each on its own, then all at once. */
static void machine(const char *const *files, const char *ri, const char *ri2,
		    int plat)
{
	static const int steps[] = { SND_TRIGGER_START, SND_TRIGGER_PAUSE,
				     SND_TRIGGER_RESUME, SND_TRIGGER_STOP,
				     SND_TRIGGER_START, SND_TRIGGER_STOP };
	int n = 0, rc = 0, k;
	char path[160];

	start_machine(plat, ri, ri2);
	host.s.machine.sdw_link_mask = 0xf;
	shim_say("%s with %s\n", files[0], ri);
	for (k = 0; files[k] && !rc; k++) {
		ksnprintf(path, sizeof(path), "intel/sof-ipc4-tplg/%s",
			  files[k]);
		rc = sof_tplg_load(&host.s, path);
		CHECK(rc == 0, "%s: load %d", path, rc);
	}
	for (int i = 0; !rc && i < sof_tplg_pcm_count(&host.s); i++) {
		const struct sof_tplg_pcm *p = sof_tplg_pcm_get(&host.s, i);

		for (int d = 0; d < 2 && n < MAXDEV; d++) {
			if (!(d == AUDIO_DIR_PLAYBACK ? p->has_playback :
							p->has_capture))
				continue;
			dev[n].idx = i;
			dev[n].dir = d;
			dev[n].tag = 1 + n % 15;
			n++;
		}
	}
	devices++;
	streams += n;
	for (int i = 0; i < n; i++) {
		const char *name = sof_tplg_pcm_get(&host.s, dev[i].idx)->name;
		const char *way = dev[i].dir == AUDIO_DIR_PLAYBACK ? "play" :
								     "record";

		rc = dev_prepare(i);
		CHECK(rc == 0, "%s: '%s' %s: setup %d: %s", files[0], name, way,
		      rc, dsp.why);
		if (rc)
			continue;
		for (unsigned j = 0; j < sizeof(steps) / sizeof(*steps); j++) {
			rc = sof_tplg_pcm_trigger(&host.s, dev[i].idx,
						  dev[i].dir, steps[j]);
			CHECK(rc == 0, "%s: '%s' %s: step %u %d: %s", files[0],
			      name, way, j, rc, dsp.why);
			if (rc)
				break;
		}
		rc = sof_tplg_pcm_free(&host.s, dev[i].idx, dev[i].dir);
		CHECK(rc == 0 && !dsp_left() && !dsp.refused,
		      "%s: '%s' %s: free %d, %d left, %d refused: %s", files[0],
		      name, way, rc, dsp_left(), dsp.refused, dsp.why);
		kmemset(&dsp, 0, sizeof(dsp));
	}
	/* all of them, let go in another order; without the Bluetooth port,
	 * whose two directions share a pipeline: the firmware lets go of
	 * neither while the other one runs */
	for (int i = 0; i < n; i++)
		if (!kstrcmp(sof_tplg_pcm_get(&host.s, dev[i].idx)->name,
			     "Bluetooth"))
			dev[i--] = dev[--n];
	for (int round = 0; round < 2; round++) {
		int up[MAXDEV];

		for (int i = 0; i < n; i++) {
			int j = round ? n - 1 - i : i;

			up[j] = dev_prepare(j) == 0 &&
				sof_tplg_pcm_trigger(&host.s, dev[j].idx,
						     dev[j].dir,
						     SND_TRIGGER_START) == 0;
		}
		for (int i = 0; i < n; i++) {
			int j = i * 7 % n;

			if (n % 7 == 0)
				j = i;
			CHECK(up[j], "%s: device %d with the others: %s",
			      files[0], j, dsp.why);
			sof_tplg_pcm_trigger(&host.s, dev[j].idx, dev[j].dir,
					     SND_TRIGGER_STOP);
			sof_tplg_pcm_free(&host.s, dev[j].idx, dev[j].dir);
		}
		CHECK(!dsp_left() && !dsp.refused,
		      "%s: all at once: %d left, %d refused: %s", files[0],
		      dsp_left(), dsp.refused, dsp.why);
		kmemset(&dsp, 0, sizeof(dsp));
	}
	sof_tplg_free(&host.s);
}

static const struct {
	const char *prefix, *ri, *ri2, *lib;
	int plat;
} fits[] = {
	{ "sof-hda-generic-ace1", "intel/sof-ipc4/mtl/sof-mtl.ri", NULL, NULL,
	  SOF_PLAT_MTL },
	{ "sof-hda-generic-ace1", "intel/sof-ipc4/lnl/sof-lnl.ri", NULL,
	  "intel/sof-ipc4-lib/lnl", SOF_PLAT_LNL },
	{ "sof-hda-generic-ace3", "intel/sof-ipc4/ptl/sof-ptl.ri",
	  "intel/sof-ipc4/ptl/sof-ptl-openmodules.ri", NULL, SOF_PLAT_PTL },
	{ "sof-hda-generic", "intel/sof-ipc4/tgl/sof-tgl.ri", NULL, NULL,
	  SOF_PLAT_TGL },
	{ "sof-tgl-", "intel/sof-ipc4/tgl/sof-tgl.ri", NULL, NULL,
	  SOF_PLAT_TGL },
	{ "sof-adl-", "intel/sof-ipc4/adl/sof-adl.ri", NULL, NULL,
	  SOF_PLAT_TGL },
	{ "sof-rpl-", "intel/sof-ipc4/rpl/sof-rpl.ri", NULL, NULL,
	  SOF_PLAT_TGL },
	{ "sof-mtl-", "intel/sof-ipc4/mtl/sof-mtl.ri", NULL, NULL,
	  SOF_PLAT_MTL },
	{ "sof-arl-", "intel/sof-ipc4/arl/sof-arl.ri", NULL, NULL,
	  SOF_PLAT_MTL },
	{ "sof-arl-", "intel/sof-ipc4/arl-s/sof-arl-s.ri", NULL, NULL,
	  SOF_PLAT_MTL },
	{ "sof-lnl-", "intel/sof-ipc4/lnl/sof-lnl.ri", NULL,
	  "intel/sof-ipc4-lib/lnl", SOF_PLAT_LNL },
	{ "sof-ptl-", "intel/sof-ipc4/ptl/sof-ptl.ri",
	  "intel/sof-ipc4/ptl/sof-ptl-openmodules.ri", NULL, SOF_PLAT_PTL },
	{ "sof-wcl-", "intel/sof-ipc4/wcl/sof-wcl.ri",
	  "intel/sof-ipc4/wcl/sof-wcl-openmodules.ri", NULL, SOF_PLAT_PTL },
};

static void all_machines(void)
{
	const char *f;

	for (int i = 0; (f = shim_file("intel/sof-ipc4-tplg", i)); i++) {
		const char *files[2] = { f, NULL };
		int known = 0;

		for (unsigned k = 0; k < sizeof(fits) / sizeof(*fits); k++) {
			if (kstrncmp(f, fits[k].prefix, kstrlen(fits[k].prefix)))
				continue;
			if (known && kstrcmp(fits[k].prefix, fits[k - 1].prefix))
				break;
			known = 1;
			lib_dir = fits[k].lib;
			machine(files, fits[k].ri, fits[k].ri2, fits[k].plat);
		}
		/* those for one function each are combined below */
		CHECK(known || f[0] == '.' || !kstrncmp(f, "sof-sdca-", 9) ||
		      !kstrncmp(f, "sof-hdmi-", 9), "%s: whose is it?", f);
	}
	/* one topology per function: headset, 1 to 4 amplifiers, microphones
	 * on SoundWire or straight at the DSP, HDMI */
	for (unsigned k = 0; k < sizeof(fits) / sizeof(*fits); k++) {
		if (fits[k].plat < SOF_PLAT_MTL ||
		    !kstrncmp(fits[k].prefix, "sof-hda", 7))
			continue;
		lib_dir = fits[k].lib;
		for (int amps = 1; amps <= 4; amps++)
			for (int mic = 0; mic < 3; mic++) {
				char a[64], m[64];
				const char *files[] = {
					"sof-sdca-jack-id0.tplg", a, m,
					"sof-hdmi-pcm5-id5.tplg", NULL };

				ksnprintf(a, sizeof(a), "sof-sdca-%damp-id2.tplg",
					  amps);
				ksnprintf(m, sizeof(m), mic ?
					  "%sdmic-%dch-id4.tplg" :
					  "sof-sdca-mic-id4.tplg",
					  fits[k].prefix, mic * 2);
				machine(files, fits[k].ri, fits[k].ri2,
					fits[k].plat);
			}
	}
	shim_say("%d machines with %d streams, %d starts at the slow clock, %d at the fast one\n",
		 devices, streams, dsp_clocks[0], dsp_clocks[1]);
}

int main(int argc, char **argv)
{
	static const int counts[] = { 1, 2, 4 };

	(void)argv;
	shim_quiet = argc < 2;
	for (int c = 0; c < 3; c++) {
		int m = counts[c];

		one("sof-hda-generic-cavs25", "intel/sof-ipc4/tgl/sof-tgl.ri",
		    NULL, SOF_PLAT_TGL, m);
		one("sof-hda-generic-cavs25", "intel/sof-ipc4/adl/sof-adl.ri",
		    NULL, SOF_PLAT_TGL, m);
		one("sof-hda-generic-ace1", "intel/sof-ipc4/mtl/sof-mtl.ri",
		    NULL, SOF_PLAT_MTL, m);
		lib_dir = "intel/sof-ipc4-lib/lnl";
		one("sof-hda-generic-ace1", "intel/sof-ipc4/lnl/sof-lnl.ri",
		    NULL, SOF_PLAT_LNL, m);
		lib_dir = NULL;
		one("sof-hda-generic-ace3", "intel/sof-ipc4/ptl/sof-ptl.ri",
		    "intel/sof-ipc4/ptl/sof-ptl-openmodules.ri", SOF_PLAT_PTL,
		    m);
	}
	lib_dir = NULL;
	bios = 1;
	all_machines();
	shim_say("%d checks, %d failed\n", checks, fails);
	return fails ? 1 : 0;
}

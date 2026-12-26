// The DSP's start against a model of the controller, its DMA engines and the
// boot ROM.  The model is strict: an access in the wrong order, or an engine
// that is not set up the way the hardware wants it, is a failure even where
// real hardware might let it pass.
//
// Copyright (C) 2026 The LikeOS Project

#include "sof_regs.h"
#include <kernel/ke/firmware.h>

void shim_say(const char *fmt, ...);
extern int shim_quiet;

static int fails, checks;
static const char *what = "";
#define CHECK(c, ...)                                             \
	do {                                                      \
		checks++;                                         \
		if (!(c)) {                                       \
			fails++;                                  \
			shim_say("FAIL %s: %s:%d: ", what, __func__, \
				 __LINE__);                       \
			shim_say(__VA_ARGS__);                    \
			shim_say("\n");                           \
		}                                                 \
	} while (0)

/* ---- what goes wrong --------------------------------------------------- */

/* NO_WAIT: works, but the ROM never says that it waits for the image */
enum { OK, NO_ACK, NO_INIT, STUCK, NO_READY, CRASH, NO_POWER, NO_WAIT };
static int plan[8], attempt; /* by start attempt */

/* ---- model ------------------------------------------------------------- */

#define NISS 7
#define NOSS 9
#define NST (NISS + NOSS)
#define PP 0x800
#define SPB 0x700

static uint64_t now;
static uint8_t hda[0x4000];
static uint32_t cgctl, pgctl, devc;
static struct sof_chip chip;
static struct sof_pci_id id;
static struct sof_host H;
static int busy_hda[NST], dsp_has[NST]; /* engines at the HDA driver */
static int ace, ace3;

static uint32_t adspcs, adspic, idr, ida, ctl, rom, subsys, pwr, core, inten,
	hipcie;
static uint64_t rom_at; /* when the ROM started */
static uint64_t rom_read; /* its status was last read */
static int rom_hasty; /* reads too soon after the one before */
static int rom_state; /* 0 off, 1 started, 2 init done, 3 loading, 4 entered */
static int rom_tag;
static const uint8_t *want;
static uint32_t want_len;
static int dma_live, no_low; /* nothing free below 4 GB */

static uint32_t *H32(uint32_t off) { return (uint32_t *)(hda + off); }
static uint32_t sdctl(int i) { return *H32(0x80 + 0x20 * i) & 0xffffffu; }

static int iccmax_engine(void)
{
	int i;

	for (i = 0; i < NISS; i++)
		if (sdctl(i) & 2)
			return i;
	return -1;
}

static void rom_start(void)
{
	int e = -1, i;

	CHECK((idr & 0x81004000u) == 0x81004000u, "no purge request (%x)", idr);
	rom_tag = (int)((idr >> 9) & 0x1f) + 1;
	CHECK(rom_tag == 1 || busy_hda[NISS], "ROM fed from tag %d", rom_tag);
	for (i = NISS; i < NST; i++)
		if ((int)(sdctl(i) >> 20) == rom_tag)
			e = i;
	CHECK(e == NISS + rom_tag - 1, "tag %d not programmed", rom_tag);
	CHECK(!(sdctl(e < 0 ? NISS : e) & 2), "image runs before the ROM asks");
	if (!ace) {
		CHECK(!(cgctl & 2) && (pgctl & 4), "gating on: %x %x", cgctl, pgctl);
		CHECK(!(*H32(0x1030) & (1u << 13)), "DMI L1 allowed");
	}
	if (chip.flags & SOF_CHIP_ICCMAX) {
		i = iccmax_engine();
		CHECK(i >= 0, "nothing runs alongside");
		if (i >= 0) {
			CHECK((*H32(PP + 4) >> i) & 1, "alongside coupled");
			CHECK(!(sdctl(i) & 0xf0001cu), "alongside: CTL %x", sdctl(i));
			CHECK(*(uint16_t *)(hda + 0x8c + 0x20 * i) >= 1, "LVI 0");
			CHECK(*H32(0x88 + 0x20 * i) == 4096, "CBL");
		}
		CHECK((hda[0x1048] & 0x3f) == (95 & 0x3f), "guard band %x", hda[0x1048]);
	} else {
		CHECK(iccmax_engine() < 0, "a capture runs for nothing");
	}
	idr &= ~0x80000000u;
	rom_at = now;
	rom_state = 1;
	rom = 0;
	rom_read = now;
	rom_hasty = 0;
}

/* The engine that carries the image has been started. */
static void image_run(int i)
{
	uint32_t o = 0x80 + 0x20 * (uint32_t)i, done = 0, n;
	uint32_t *bdl;
	uint32_t lvi = *(uint16_t *)(hda + o + 0xc);
	uint64_t a = *H32(o + 0x18) | ((uint64_t)*H32(o + 0x1c) << 32);

	CHECK((*H32(PP + 4) >> i) & 1, "engine coupled");
	if (rom_state == 4) { /* the second image of the split releases */
		CHECK(ace3 && lvi >= 1 && a, "an image nobody asked for");
		CHECK((*H32(SPB + 4) >> i) & 1 &&
			      *H32(SPB + 8 + 8 * (uint32_t)i) == *H32(o + 8),
		      "library: stop position");
		return;
	}
	CHECK(rom_state == 2, "started in ROM state %d", rom_state);
	CHECK(rom == 0x5000001u || (plan[attempt] == NO_WAIT && now > rom_at + 15000),
	      "image sent before the ROM waits for it (%x)", rom);
	CHECK((*H32(SPB + 4) >> i) & 1, "no stop position");
	CHECK(*H32(SPB + 8 + 8 * (uint32_t)i) == want_len, "SPIB %u",
	      *H32(SPB + 8 + 8 * (uint32_t)i));
	CHECK(*H32(o + 8) == want_len, "CBL %u, image %u", *H32(o + 8), want_len);
	CHECK(*(uint16_t *)(hda + o + 0x12) == 0x40, "format");
	CHECK(lvi >= 1 && lvi < 256, "LVI %u", lvi);
	CHECK(a && !(a & 127), "BDL at %llx", (unsigned long long)a);
	bdl = (uint32_t *)a;
	for (n = 0; n <= lvi && bdl; n++) {
		uint64_t p = bdl[n * 4] | ((uint64_t)bdl[n * 4 + 1] << 32);
		uint32_t len = bdl[n * 4 + 2];

		CHECK(len && !(p & 127) && done + len <= want_len, "BDL %u", n);
		if (done + len > want_len)
			return;
		CHECK(!kmemcmp((void *)p, want + done, len), "BDL %u: data", n);
		done += len;
	}
	CHECK(done == want_len, "BDL covers %u", done);
	if (rom_state == 2)
		rom_state = 3;
	rom_at = now;
}

static void tick(void)
{
	int p = plan[attempt], i;

	if (rom_state == 1) {
		if (now > rom_at + 200 && p != NO_ACK)
			ida |= 0x80000000u;
		if (now > rom_at + 1500 && p != NO_INIT && p != NO_ACK) {
			rom = 0x1;
			rom_state = 2;
			rom_at = now;
		}
	}
	if (rom_state == 2 && now > rom_at + 900 && p != NO_WAIT)
		rom = 0x5000001u;
	if (rom_state == 3) {
		rom = p == STUCK ? 0x80000003u : 0x3;
		if (!(devc & 0x800)) { /* its memory takes no snooped access */
			rom = 0x80000003u;
			return;
		}
		*H32(0x1084 + 0x20 * (uint32_t)(NISS + rom_tag - 1)) = 16384;
		if (chip.flags & SOF_CHIP_ICCMAX)
			CHECK(iccmax_engine() >= 0, "stopped alongside too early");
		for (i = NISS; i < NST; i++)
			if ((sdctl(i) & 2) && !busy_hda[i] &&
			    (int)(sdctl(i) >> 20) == rom_tag)
				break;
		if (i == NST) {
			rom_state = 5; /* starved */
			return;
		}
		if (now > rom_at + 20000 && p != STUCK) {
			rom = 0x5;
			rom_state = 4;
			rom_at = now;
		}
	}
}

static void rom_stop(void)
{
	/* the report of a failed start reads it a few times */
	CHECK(rom_hasty <= 3, "%d reads of the ROM status in a hurry", rom_hasty);
	rom_state = 0;
	rom = 0;
	idr = ida = 0;
	attempt++;
}

unsigned int fake_read(int bar, unsigned int off, int size)
{
	uint32_t v = 0;

	now += 1;
	tick();
	if (bar == 0) {
		CHECK(off + (unsigned)size <= sizeof(hda), "BAR0 read %x", off);
		kmemcpy(&v, hda + off, (size_t)size);
		return v;
	}
	CHECK(size == 4, "BAR4 access size");
	if (off == chip.rom_status && rom_state && rom_state < 4) {
		if (now < rom_read + 400)
			rom_hasty++;
		rom_read = now;
	}
	if (off >= chip.rom_status && off < chip.rom_status + 32)
		return off == chip.rom_status ? rom : 0;
	if (!ace) {
		switch (off) {
		case SOF_CAVS_ADSPCS: return adspcs;
		case SOF_CAVS_ADSPIC: return adspic;
		case SOF_CAVS_IPC_IDR: return idr;
		case SOF_CAVS_IPC_IDA: return ida;
		case SOF_CAVS_IPC_CTL: return ctl;
		default: return 0;
		}
	}
	switch (off) {
	case SOF_ACE_HFDSSCS: return subsys;
	case SOF_ACE_HFPWRCTL: return ace3 ? 0 : pwr;
	case SOF_ACE_HFPWRSTS: return ace3 ? 0 : pwr & 1;
	case SOF_ACE3_HFPWRCTL2: return ace3 ? pwr : 0;
	case SOF_ACE3_HFPWRSTS2: return ace3 ? pwr & 1 : 0;
	case SOF_ACE_DSP2CXCTL: return core;
	case SOF_ACE_HFINTIPPTR: return 0x1500;
	case 0x1500: return inten;
	case SOF_ACE_HFHIPCIE: return hipcie;
	case SOF_ACE_IPC_IDR: return idr;
	case SOF_ACE_IPC_IDA: return ida;
	case SOF_ACE_IPC_CTL: return ctl;
	default: return 0;
	}
}

static void sd_write(int i, uint32_t v)
{
	uint32_t *r = H32(0x80 + 0x20 * (uint32_t)i), old = *r;
	uint32_t sts = (old >> 24) & ~(v >> 24) & 0xffu;

	CHECK(!busy_hda[i], "engine %d is the HDA driver's", i);
	CHECK(!H.companion || dsp_has[i], "engine %d is not borrowed", i);
	if (v & 1) { /* reset clears the descriptor */
		kmemset(r, 0, 0x20);
		*r = 1;
		return;
	}
	*r = (v & 0xffffffu) | (sts << 24);
	if ((v & 2) && !(old & 2)) {
		if (i >= NISS)
			image_run(i);
		else
			CHECK(rom_state == 0, "alongside starts late");
	}
}

void fake_write(int bar, unsigned int off, unsigned int v, int size)
{
	now += 1;
	tick();
	if (bar == 0) {
		CHECK(off + (unsigned)size <= sizeof(hda), "BAR0 write %x", off);
		if (off >= 0x80 && off < 0x80 + 0x20 * NST) {
			int i = (int)(off - 0x80) / 0x20;
			uint32_t r = (off - 0x80) % 0x20;

			if (r == 0 && size == 4) {
				sd_write(i, v);
				return;
			}
			if (r == 3) {
				hda[off] = (uint8_t)(hda[off] & ~v);
				return;
			}
			CHECK(!(sdctl(i) & 2) || r == 0x18 || r == 0x1c,
			      "engine %d changed while it runs (%x)", i, r);
			CHECK(!busy_hda[i], "engine %d is the HDA driver's", i);
		}
		kmemcpy(hda + off, &v, (size_t)size);
		return;
	}
	CHECK(size == 4, "BAR4 access size");
	if (off == (ace ? SOF_ACE_IPC_IDR : SOF_CAVS_IPC_IDR)) {
		idr = v;
	} else if (off == (ace ? SOF_ACE_IPC_IDA : SOF_CAVS_IPC_IDA)) {
		ida &= ~(v & 0x80000000u);
	} else if (off == (ace ? SOF_ACE_IPC_CTL : SOF_CAVS_IPC_CTL)) {
		ctl = v;
	} else if (!ace && off == SOF_CAVS_ADSPIC) {
		adspic = v;
	} else if (!ace && off == SOF_CAVS_ADSPCS) {
		int was = !(adspcs & 0x101u) && (adspcs & (1u << 24));
		int is;

		adspcs = v & 0x00ffffffu;
		if (plan[attempt] != NO_POWER)
			adspcs |= (v & 0x00ff0000u) << 8;
		is = !(adspcs & 0x101u) && (adspcs & (1u << 24));
		if (is && !was)
			rom_start();
		if ((adspcs & 0x01000000u) == 0 && (rom_state || plan[attempt] == NO_POWER))
			rom_stop();
	} else if (ace && off == SOF_ACE_HFDSSCS) {
		subsys = (v & SOF_ACE_HFDSSCS_SPA) |
			 ((v & SOF_ACE_HFDSSCS_SPA) ? SOF_ACE_HFDSSCS_CPA : 0);
		if (!subsys)
			pwr = 0;
	} else if (ace && off == (ace3 ? SOF_ACE3_HFPWRCTL2 : SOF_ACE_HFPWRCTL)) {
		CHECK(subsys, "domain before the subsystem");
		pwr = v;
	} else if (ace && off == SOF_ACE_DSP2CXCTL) {
		int was = core & SOF_ACE_DSP2CXCTL_CPA;

		CHECK((pwr & 1) || !(v & 1), "core before its domain");
		core = v & ~SOF_ACE_DSP2CXCTL_CPA;
		if ((v & 1) && plan[attempt] != NO_POWER)
			core |= SOF_ACE_DSP2CXCTL_CPA;
		if (!was && (core & SOF_ACE_DSP2CXCTL_CPA))
			rom_start();
		if (!(v & 1) && rom_state)
			rom_stop();
	} else if (ace && off == 0x1500) {
		inten = v;
	} else if (ace && off == SOF_ACE_HFHIPCIE) {
		hipcie = v;
	}
}

/* ---- the kernel around it ---------------------------------------------- */

uint16_t pci_cfg_read16(const pci_device_t *d, unsigned char off)
{
	(void)d;
	CHECK(off == 0x78, "config read %x", off);
	return (uint16_t)devc;
}
void pci_cfg_write16(const pci_device_t *d, unsigned char off, uint16_t v)
{
	(void)d;
	CHECK(off == 0x78 && !((devc ^ v) & ~0x800u), "config write %x: %x",
	      off, v);
	CHECK(rom_state == 0, "snooping changed while the DSP is on");
	devc = v;
}

uint32_t pci_cfg_read32_dev(const pci_device_t *d, uint8_t off)
{
	(void)d;
	return off == 0x48 ? cgctl : pgctl;
}
void pci_cfg_write32_dev(const pci_device_t *d, uint8_t off, uint32_t v)
{
	(void)d;
	if (off == 0x48)
		cgctl = v;
	else
		pgctl = v;
}

void *shim_aligned(size_t n);
void shim_free(void *p);
void *snd_dma_alloc(size_t n, int dma32, int coherent, uint64_t *phys)
{
	void *p;

	if (dma32 && no_low)
		return NULL;
	(void)coherent;
	p = shim_aligned(n);
	kmemset(p, 0, n);
	*phys = (uint64_t)p;
	dma_live++;
	return p;
}
void snd_dma_free(void *v, size_t n)
{
	int i;

	(void)n;
	for (i = 0; i < NST; i++)
		CHECK(!(sdctl(i) & 2) || busy_hda[i], "memory freed under engine %d", i);
	dma_live--;
	shim_free(v);
}

void snd_dma_sync(const void *v, size_t n) { (void)v; (void)n; }

/* the HDA driver's engines, lowest first */
int hda_dsp_stream_get(struct hda_controller *c, int dir)
{
	int i;

	(void)c;
	for (i = dir ? 0 : NISS; i < (dir ? NISS : NST); i++)
		if (!busy_hda[i] && !dsp_has[i]) {
			dsp_has[i] = 1;
			return i;
		}
	return -EBUSY;
}
void hda_dsp_stream_put(struct hda_controller *c, int i)
{
	(void)c;
	CHECK(dsp_has[i], "engine %d given back twice", i);
	CHECK(!(sdctl(i) & 2), "engine %d given back running", i);
	CHECK(!((*H32(PP + 4) >> i) & 1), "engine %d given back decoupled", i);
	dsp_has[i] = 0;
}
void hda_dsp_stream_int(struct hda_controller *c, int i, int on)
{
	(void)c;
	(void)on;
	CHECK(dsp_has[i], "interrupt of engine %d", i);
}

/* the message side */
void sof_ipc4_reset(struct sof_host *h)
{
	h->ipc_live = h->fw_ready = h->crashed = 0;
}
int sof_ipc4_service(struct sof_host *h)
{
	if (!h->ipc_live || rom_state != 4)
		return 0;
	if (plan[attempt] == CRASH)
		h->crashed = 1;
	else if (plan[attempt] != NO_READY)
		h->fw_ready = 1;
	return 1;
}
void sof_ipc4_dump_regs(struct sof_host *h) { (void)h; }
int sof_ipc4_query_fw_config(struct sof_host *h) { (void)h; return 0; }
int sof_ipc4_glb(struct sof_host *h, uint32_t t, uint32_t p, uint32_t e,
		 const void *d, size_t n)
{
	(void)h; (void)t; (void)p; (void)e; (void)d; (void)n;
	return -EOPNOTSUPP;
}
void snd_pcm_period_elapsed(struct snd_pcm_substream *s) { (void)s; }

volatile uint32_t g_smp_up_mode = 1;
void lapic_delay_us(uint32_t us) { now += us; tick(); }
uint64_t timer_get_precise_us(void) { return now; }
uint64_t timer_ticks(void) { return now / 10000; }
uint64_t timer_us_to_ticks(uint64_t us) { return us / 10000; }
task_t *sched_current(void) { return NULL; }
void sched_schedule(void) {}
void sched_yield_in_kernel(void) {}
void sched_wc_link(task_t *t) { (void)t; }
void spin_report_stall(spinlock_t *l) { (void)l; }

/* ---- cases ------------------------------------------------------------- */

struct gen {
	const char *name, *fw;
	uint32_t flags, rom;
};
static const struct gen gens[] = {
	{ "tgl", "tgl", SOF_CHIP_ICCMAX, SOF_CAVS_ROM_STATUS },
	{ "adl", "adl", SOF_CHIP_ICCMAX, SOF_CAVS_ROM_STATUS },
	{ "mtl", "mtl", SOF_CHIP_ACE, SOF_ACE1_ROM_STATUS },
	{ "lnl", "lnl", SOF_CHIP_ACE | SOF_CHIP_ACE2, SOF_ACE2_ROM_STATUS },
	{ "ptl", "ptl", SOF_CHIP_ACE | SOF_CHIP_ACE2 | SOF_CHIP_ACE3,
	  SOF_ACE2_ROM_STATUS },
};

static int g_nosnoop; /* how the machine's firmware left it */

static void one(const struct gen *g, int companion, int l1, int play,
		const int *pl)
{
	static char name[160], dir[64], file[32], title[96];
	static pci_device_t pci;
	static int peer;
	int i, rc, good = -1, live;
	void *img;
	size_t size;
	uint32_t ext;

	kmemset(&H, 0, sizeof(H));
	kmemset(hda, 0, sizeof(hda));
	kmemset(busy_hda, 0, sizeof(busy_hda));
	kmemset(dsp_has, 0, sizeof(dsp_has));
	kmemset(plan, 0, sizeof(plan));
	for (i = 0; i < 3; i++) {
		plan[i] = pl[i];
		if (good < 0 && (pl[i] == OK || pl[i] == NO_WAIT))
			good = i;
	}
	attempt = rom_state = 0;
	adspcs = 0x0f0f; /* all cores held */
	adspic = idr = ida = ctl = rom = subsys = pwr = core = inten = hipcie = 0;
	ace = !!(g->flags & SOF_CHIP_ACE);
	ace3 = !!(g->flags & SOF_CHIP_ACE3);
	cgctl = 0x42;
	pgctl = 0x10;
	devc = (uint32_t)(0x10 | (g_nosnoop ? 0x800 : 0));
	no_low = g_nosnoop;
	*(uint16_t *)hda = (uint16_t)(NOSS << 12 | NISS << 8 | 1);
	*H32(0x1030) = l1 ? 1u << 13 : 0;
	hda[0x1048] = 0x45;

	ksnprintf(title, sizeof(title), "%s%s%s%s [%d %d %d]", g->name,
		  companion ? " beside HDA" : "", l1 ? "" : " no L1",
		  play ? " while playing" : "", pl[0], pl[1], pl[2]);
	what = title;
	chip = (struct sof_chip){ .name = g->name, .cores = 4,
				  .init_core_mask = 1, .host_managed_mask = 1,
				  .rom_status = g->rom,
				  .rom_init_timeout_us = SOF_ROM_INIT_TIMEOUT_US,
				  .ssp_count = 3, .ssp_base = SOF_CAVS_SSP_BASE,
				  .flags = g->flags };
	ksnprintf(dir, sizeof(dir), "intel/sof-ipc4/%s", g->fw);
	ksnprintf(file, sizeof(file), "sof-%s.ri", g->fw);
	id = (struct sof_pci_id){ .name = g->name, .fw_dir = dir, .fw_file = file };
	H.chip = &chip;
	H.id = &id;
	H.s.pci = &pci;
	H.companion = companion;
	H.peer = companion ? (struct hda_controller *)&peer : NULL;
	H.bar0_map_size = sizeof(hda);
	H.bar4_map_size = 0x200000;
	H.ppcap = PP;
	H.spbcap = SPB;
	H.addr64 = 1;
	H.l1sen_saved = l1 ? 1u << 13 : 0;

	ksnprintf(name, sizeof(name), "%s/%s", dir, file);
	rc = firmware_request(name, &img, &size);
	CHECK(rc == 0, "%s missing", name);
	if (rc)
		return;
	ext = ((uint32_t *)img)[1];
	want = (uint8_t *)img + ext;
	want_len = (uint32_t)(size - ext);

	if (companion) {
		if (play == 2) { /* sound began before the engines were held */
			busy_hda[NISS] = 1;
			*H32(0x80 + 0x20 * NISS) = 0x100002;
		}
		sof_boot_engines_hold(&H);
		if (play == 1) {
			i = hda_dsp_stream_get(NULL, 0);
			CHECK(i == NISS + 1, "playback got engine %d", i);
			dsp_has[i] = 0;
			busy_hda[i] = 1;
			*H32(0x80 + 0x20 * (uint32_t)i) = 0x200002;
		}
	}
	CHECK(sof_streams_init(&H) == 0, "streams");
	sof_pp_enable(&H, 1);
	live = dma_live;
	rc = sof_fw_boot(&H);
	CHECK((rc == 0) == (good >= 0), "boot returned %d", rc);
	CHECK(H.boot_attempt == (good < 0 ? 3 : good + 1), "%d attempts",
	      H.boot_attempt);
	CHECK(attempt == (good < 0 ? 3 : good), "%d DSP power cycles", attempt);
	if (companion)
		sof_boot_engines_release(&H);

	/* whatever happened, the controller is as it was */
	for (i = 0; i < NST; i++) {
		CHECK(!dsp_has[i], "engine %d kept", i);
		if (busy_hda[i])
			CHECK(sdctl(i) & 2, "playback stopped");
		else
			CHECK(!sdctl(i), "engine %d left with CTL %x", i, sdctl(i));
		CHECK(!((*H32(PP + 4) >> i) & 1), "engine %d decoupled", i);
	}
	CHECK(!*H32(SPB + 4), "SPIB left on");
	CHECK(hda[0x1048] == 0x45, "guard band left at %x", hda[0x1048]);
	if (!ace) {
		CHECK(*H32(0x1030) == ((l1 || !companion) ? 1u << 13 : 0),
		      "DMI L1 not restored");
		CHECK(cgctl == 0x42 && pgctl == 0x10, "gating %x %x", cgctl, pgctl);
	}
	CHECK(dma_live == live, "DMA memory: %d before, %d after", live, dma_live);
	if (rc) {
		CHECK(!ctl && !adspic && !(inten & 1) && !hipcie, "interrupts on");
		CHECK(!(adspcs & 0xff000000u) && !(core & 0x100) && !subsys,
		      "DSP left on");
		CHECK(H.boot_state == SOF_BOOT_FAILED, "state");
		CHECK(devc == (g_nosnoop ? 0x810u : 0x10u), "DEVC left %x", devc);
	} else {
		CHECK(rom_state == 4 && H.fw_ready, "not running");
		CHECK(devc == 0x810, "running with DEVC %x", devc);
		CHECK(rom_hasty == 0, "%d reads of the ROM status in a hurry",
		      rom_hasty);
	}
	if (!rc) {
		sof_dsp_power_down(&H);
		CHECK(devc == (g_nosnoop ? 0x810u : 0x10u), "DEVC left %x", devc);
	}
	sof_fw_release(&H);
	sof_streams_free(&H);
	firmware_release(img);
	CHECK(dma_live == 0, "%d DMA blocks leaked", dma_live);
}

int main(int argc, char **argv)
{
	static const int plans[][3] = {
		{ OK, OK, OK },		  { STUCK, OK, OK },
		{ STUCK, STUCK, OK },	  { STUCK, STUCK, STUCK },
		{ NO_ACK, OK, OK },	  { NO_INIT, OK, OK },
		{ NO_READY, OK, OK },	  { CRASH, OK, OK },
		{ NO_ACK, NO_INIT, OK },  { NO_READY, CRASH, STUCK },
		{ NO_INIT, NO_INIT, NO_INIT }, { NO_WAIT, OK, OK },
	};
	size_t g, p;
	int k;

	shim_quiet = !(argc > 1 && argv[1][0] == '-' && argv[1][1] == 'v');
	for (g = 0; g < 2 * sizeof(gens) / sizeof(gens[0]); g++)
		for (p = 0; p < sizeof(plans) / sizeof(plans[0]); p++) {
			const struct gen *gn = &gens[g / 2];

			g_nosnoop = (int)(g & 1);
			one(gn, 0, 1, 0, plans[p]);
			for (k = 0; k < 6; k++)
				one(gn, 1, k & 1, k >> 1, plans[p]);
		}
	shim_say("DSP start: %d checks, %d failed\n", checks, fails);
	return fails != 0;
}

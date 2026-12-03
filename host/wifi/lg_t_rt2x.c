/* Host test of the Ralink rt2x00 drivers (host/test-wifi.sh legacy): the
 * PCI tables and firmware names of rt2800pci, rt61pci, rt2500pci and
 * rt2400pci, the firmware checks (size, CRC) over every real file and
 * mutated images, the rt2800 EEPROM validation/decoding for every RT
 * chip over garbage (and rt61's), hostile receive descriptors through
 * rt2x00lib's receive path, and rt2800pci's registration with net80211
 * plus a scan from nl80211.
 *
 * The unit includes rt2800pci.c (its ops are static); rt61pci.c comes in
 * through lg_t_rt61.c.  The register file is plain memory behind the
 * driver's MMIO accessors.  What the test replaces (in a copy of the
 * driver's ops): the EEPROM read (the test's image), and for the
 * registration test the radio's power-up, the firmware upload, channel
 * programming and link tuning (they poll BBP/RF busy bits of real
 * silicon); the firmware check, the queues, the DMA rings and the
 * receive path are the driver's own.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "rt2800pci.c"
#include "lg_test.h"

int wl_init_rt2800pci_driver(void);
int wl_init_rt61pci_driver(void);
int wl_init_rt2500pci_driver(void);
int wl_init_rt2400pci_driver(void);
const struct rt2x00_ops *lgt_rt61_ops(void);
int lgt_rt61_decode_eeprom(struct rt2x00_dev *rt2x00dev);
unsigned int lgt_rt61_eeprom_size(void);
void lgt_rt61_fill_rxdone(struct queue_entry *entry,
			  struct rxdone_entry_desc *rxdesc);

/* ===========================================================================
 * Tables and firmware
 * ======================================================================== */

void rt2xt_tables(void)
{
	static const struct {
		int (*init)(void);
		const char *what;
	} drv[] = {
		{ wl_init_rt2800pci_driver, "rt2800pci" },
		{ wl_init_rt61pci_driver, "rt61pci" },
		{ wl_init_rt2500pci_driver, "rt2500pci" },
		{ wl_init_rt2400pci_driver, "rt2400pci" },
	};
	static const char *const fws[] = {
		"rt2860.bin", "rt3290.bin", "rt2561.bin", "rt2561s.bin",
		"rt2661.bin",
	};
	int ids = 0;

	for (unsigned int i = 0; i < ARRAY_SIZE(drv); i++) {
		const struct wl_pci_driver *p = lgt_pci_driver(drv[i].init);
		const struct pci_device_id *id;
		int n = 0;

		for (id = p->id_table; id->vendor; id++)
			n++;
		T_ASSERT(n > 0);
		ids += n;
		kprintf("rt2x00: %s: %d PCI IDs\n", drv[i].what, n);
	}
	for (unsigned int i = 0; i < ARRAY_SIZE(fws); i++) {
		unsigned long len = 0;
		unsigned char *d = lgt_fw_read(fws[i], &len);

		T_ASSERT(lgt_fw_listed(fws[i]));
		T_ASSERT(d && (len == 4096 || len == 8192));
		lgt_fw_free(d);
	}
	kprintf("rt2x00: %d PCI IDs, %u firmware files listed + present\n",
		ids, (unsigned int)ARRAY_SIZE(fws));
}

/* ===========================================================================
 * A device as rt2x00pci_probe() builds it
 * ======================================================================== */

#define CSR_SPACE 0x10000

struct rdev {
	struct pci_dev pdev;
	struct ieee80211_hw *hw;
	struct rt2x00_dev *rt2x00dev;
	u8 *csr;
	u8 eeprom[EEPROM_SIZE];
	bool probed;
};

static struct rdev *g_cur;
static struct rt2x00_ops g_ops;
static struct rt2800_ops g_drv;
static struct rt2x00lib_ops g_lib;
static int g_configs;

static int f_read_eeprom(struct rt2x00_dev *rt2x00dev)
{
	memcpy(rt2x00dev->eeprom, g_cur->eeprom, EEPROM_SIZE);
	return 0;
}

static int f_load_firmware(struct rt2x00_dev *rt2x00dev, const u8 *data,
			   const size_t len)
{
	return 0;
}

static int f_set_device_state(struct rt2x00_dev *rt2x00dev,
			      enum dev_state state)
{
	return 0;
}

static void f_config(struct rt2x00_dev *rt2x00dev,
		     struct rt2x00lib_conf *libconf, const unsigned int flags)
{
	g_configs++;
}

static void f_config_ant(struct rt2x00_dev *rt2x00dev, struct antenna_setup *ant)
{
}

static void f_link(struct rt2x00_dev *rt2x00dev, struct link_qual *qual)
{
}

static void f_link_tuner(struct rt2x00_dev *rt2x00dev,
			 struct link_qual *qual, const u32 count)
{
}

static void f_dev(struct rt2x00_dev *rt2x00dev)
{
}

static void f_reset_tuner(struct rt2x00_dev *rt2x00dev, struct link_qual *qual)
{
}

static void setup_ops(const struct rt2x00_ops *base)
{
	/* (the ops have const members: copied as bytes) */
	memcpy(&g_ops, base, sizeof(g_ops));
	if (base == &rt2800pci_ops) {
		g_drv = rt2800pci_rt2800_ops;
		g_drv.read_eeprom = f_read_eeprom;
		g_ops.drv = &g_drv;
	}
	g_lib = *base->lib;
	g_lib.load_firmware = f_load_firmware;
	g_lib.set_device_state = f_set_device_state;
	g_lib.config = f_config;
	g_lib.config_ant = f_config_ant;
	g_lib.link_stats = f_link;
	g_lib.link_tuner = f_link_tuner;
	g_lib.reset_tuner = f_reset_tuner;
	g_lib.gain_calibration = f_dev;
	g_lib.vco_calibration = f_dev;
	g_lib.watchdog = f_dev;
	g_ops.lib = &g_lib;
}

static struct rdev *mk_dev(const struct rt2x00_ops *base, u16 devid)
{
	struct rdev *t = kzalloc(sizeof(*t), GFP_KERNEL);
	struct rt2x00_dev *rt2x00dev;

	T_ASSERT(t);
	g_cur = t;
	setup_ops(base);
	t->csr = kzalloc(CSR_SPACE, GFP_KERNEL);
	T_ASSERT(t->csr);
	lgt_pci_cfg_reset(0);
	/* the device id where pci_read_config_word() finds it */
	{
		const struct pci_device *nul = NULL;

		pci_write_config_word(nul, PCI_DEVICE_ID, devid);
	}
	device_initialize(&t->pdev.dev);
	dev_set_name(&t->pdev.dev, "rt2x00test");
	t->pdev.bus = &t->pdev.wl_bus;
	t->pdev.vendor = 0x1814;
	t->pdev.device = devid;
	T_EQ(dma_set_mask(&t->pdev.dev, DMA_BIT_MASK(32)), 0);
	t->hw = ieee80211_alloc_hw(sizeof(struct rt2x00_dev), g_ops.hw);
	T_ASSERT(t->hw);
	pci_set_drvdata(&t->pdev, t->hw);
	rt2x00dev = t->hw->priv;
	t->rt2x00dev = rt2x00dev;
	rt2x00dev->dev = &t->pdev.dev;
	rt2x00dev->ops = &g_ops;
	rt2x00dev->hw = t->hw;
	rt2x00dev->irq = 0;
	rt2x00dev->name = g_ops.name;
	rt2x00_set_chip_intf(rt2x00dev, RT2X00_CHIP_INTF_PCIE);
	rt2x00dev->csr.base = (void __iomem *)t->csr;
	rt2x00dev->eeprom = kzalloc(g_ops.eeprom_size, GFP_KERNEL);
	rt2x00dev->rf = kzalloc(g_ops.rf_size, GFP_KERNEL);
	T_ASSERT(rt2x00dev->eeprom && rt2x00dev->rf);
	rt2x00dev->chip.rt = devid;
	return t;
}

static void free_dev(struct rdev *t)
{
	struct rt2x00_dev *rt2x00dev = t->rt2x00dev;

	g_cur = t;
	if (t->probed) {
		/* (frees drv_data and the channel info itself) */
		rt2x00lib_remove_dev(rt2x00dev);
	} else {
		kfree(rt2x00dev->drv_data);
		kfree(rt2x00dev->spec.channels_info);
	}
	kfree(rt2x00dev->rf);
	kfree(rt2x00dev->eeprom);
	ieee80211_free_hw(t->hw);
	wl_devres_release_all(&t->pdev.dev);
	kfree(t->csr);
	kfree(t);
	g_cur = NULL;
}

/* MAC_CSR0: chipset in the upper half, revision in the lower one */
static void set_chip(struct rdev *t, u16 rt, u16 rev)
{
	u32 v = (u32)rt << 16 | rev;

	put_unaligned_le32(v, t->csr + MAC_CSR0);
	put_unaligned_le32(v, t->csr + MAC_CSR0_3290);
}

/* A card's EEPROM (the PCI layout): chip id (the RF chip on the newer
 * parts), MAC address at word 2, NIC_CONF0 (RF type, 1T1R) at word 0x1a,
 * NIC_CONF1 at 0x1b, the rest erased. */
static void eeprom_typical(struct rdev *t, u16 rf)
{
	static const u8 mac[ETH_ALEN] = { 0x00, 0x0c, 0x43, 0x28, 0x60, 0x01 };

	memset(t->eeprom, 0xff, sizeof(t->eeprom));
	put_unaligned_le16(rf, t->eeprom + 0x00);
	memcpy(t->eeprom + 0x04, mac, ETH_ALEN);
	put_unaligned_le16((u16)(((rf & 0x0f) << 8) | 0x11), t->eeprom + 0x34);
	put_unaligned_le16(0x0000, t->eeprom + 0x36);
}

/* ===========================================================================
 * Firmware checks
 * ======================================================================== */

static void fw_check_file(const struct rt2x00_ops *base, u16 devid,
			  const char *name, int *ok)
{
	struct rdev *t = mk_dev(base, devid);
	unsigned long len = 0;
	unsigned char *d = lgt_fw_read(name, &len);

	T_ASSERT(d);
	if (base == &rt2800pci_ops)
		set_chip(t, devid == 0x3290 ? RT3290 : RT2860, 0x0101);
	t->rt2x00dev->chip.rt = devid == 0x3290 ? RT3290 : RT2860;
	T_ASSERT(!strcmp(g_lib.get_firmware_name(t->rt2x00dev), name));
	T_EQ(g_lib.check_firmware(t->rt2x00dev, d, len), FW_OK);
	(*ok)++;
	lgt_fw_free(d);
	free_dev(t);
}

void rt2xt_fw_real(void)
{
	int ok = 0;

	fw_check_file(&rt2800pci_ops, 0x0601, "rt2860.bin", &ok);
	fw_check_file(&rt2800pci_ops, 0x3290, "rt3290.bin", &ok);
	fw_check_file(lgt_rt61_ops(), 0x0301, "rt2561s.bin", &ok);
	fw_check_file(lgt_rt61_ops(), 0x0302, "rt2561.bin", &ok);
	fw_check_file(lgt_rt61_ops(), 0x0401, "rt2661.bin", &ok);
	kprintf("rt2x00: %d real firmware files pass their driver's check\n", ok);
}

void rt2xt_fw_fuzz(void)
{
	static const struct {
		u16 devid;
		const char *name;
		int rt61;
	} f[] = {
		{ 0x0601, "rt2860.bin", 0 }, { 0x3290, "rt3290.bin", 0 },
		{ 0x0301, "rt2561s.bin", 1 }, { 0x0401, "rt2661.bin", 1 },
	};
	int iters = lgt_iters(40000), per = iters / (int)ARRAY_SIZE(f) + 1;
	int good = 0, bad = 0;

	for (unsigned int i = 0; i < ARRAY_SIZE(f); i++) {
		struct rdev *t = mk_dev(f[i].rt61 ? lgt_rt61_ops() : &rt2800pci_ops,
					f[i].devid);
		unsigned long len = 0;
		unsigned char *d = lgt_fw_read(f[i].name, &len);
		u8 *img = kmalloc(len + 16, GFP_KERNEL);

		T_ASSERT(d && img);
		t->rt2x00dev->chip.rt = f[i].devid == 0x3290 ? RT3290 : RT2860;
		for (int k = 0; k < per; k++) {
			size_t n = len;
			u8 *buf;
			int rc;

			memcpy(img, d, len);
			if (k % 3 == 0)
				n = lgt_rand() % (len + 16);
			else
				for (int b = 0; b < 1 + k % 4; b++)
					img[lgt_rand() % len] ^= (u8)(1 + lgt_rand() % 255);
			/* exactly n bytes: an over-read is an ASan error */
			buf = kmalloc(n ? n : 1, GFP_KERNEL);
			T_ASSERT(buf);
			memcpy(buf, img, n);
			rc = g_lib.check_firmware(t->rt2x00dev, buf, n);
			if (rc == FW_OK)
				good++;
			else
				bad++;
			kfree(buf);
		}
		kfree(img);
		lgt_fw_free(d);
		free_dev(t);
	}
	kprintf("rt2x00: %d mutated images: %d pass, %d refused (size/CRC)\n",
		per * (int)ARRAY_SIZE(f), good, bad);
	T_ASSERT(bad > good);
}

/* ===========================================================================
 * EEPROM validation and decoding with garbage
 * ======================================================================== */

static const u16 g_rts[] = {
	RT2860, RT2872, RT2883, RT3070, RT3071, RT3090, RT3290, RT3352,
	RT3390, RT3572, RT3593, RT3883, RT5350, RT5390, RT5392, RT5592,
};

static const u16 g_rfs[] = {
	RF2820, RF2850, RF2720, RF2750, RF3020, RF2020, RF3021, RF3022,
	RF3052, RF3053, RF3070, RF3290, RF3320, RF3322, RF5360, RF5362,
	RF5370, RF5372, RF5390, RF5392, RF5592, RF7620,
};

void rt2xt_eeprom_fuzz(void)
{
	int iters = lgt_iters(6000), ok = 0, refused = 0, ok61 = 0;

	for (int k = 0; k < iters; k++) {
		u16 rt = g_rts[k % ARRAY_SIZE(g_rts)];
		struct rdev *t = mk_dev(&rt2800pci_ops, rt == RT3290 ? 0x3290 : 0x0601);
		struct rt2x00_dev *rt2x00dev = t->rt2x00dev;

		set_chip(t, rt, (u16)lgt_rand());
		if (k % 3 == 0) {
			lgt_fill(t->eeprom, sizeof(t->eeprom));
		} else {
			eeprom_typical(t, g_rfs[lgt_rand() % ARRAY_SIZE(g_rfs)]);
			for (int b = 0; b < 1 + k % 24; b++)
				t->eeprom[lgt_rand() % sizeof(t->eeprom)] = (u8)lgt_rand();
		}
		rt2x00dev->drv_data = kzalloc(g_ops.drv_data_size, GFP_KERNEL);
		T_ASSERT(rt2x00dev->drv_data);
		hrtimer_setup(&rt2x00dev->txstatus_timer, hrtimer_dummy_timeout,
			      CLOCK_MONOTONIC, HRTIMER_MODE_REL);
		if (g_lib.probe_hw(rt2x00dev) == 0) {
			ok++;
			T_ASSERT(rt2x00dev->spec.num_channels > 0);
		} else {
			refused++;
		}
		free_dev(t);
	}
	for (int k = 0; k < iters / 4; k++) {
		struct rdev *t = mk_dev(lgt_rt61_ops(), 0x0401);

		lgt_fill(t->rt2x00dev->eeprom, lgt_rt61_eeprom_size());
		if (lgt_rt61_decode_eeprom(t->rt2x00dev) == 0)
			ok61++;
		free_dev(t);
	}
	kprintf("rt2x00: rt2800 EEPROMs: %d decoded, %d refused; rt61: %d of %d decoded\n",
		ok, refused, ok61, iters / 4);
	T_ASSERT(ok > 0);
}

/* ===========================================================================
 * Registration, scan, receive path
 * ======================================================================== */

static int bring_up(struct rdev *t)
{
	int rc;

	set_chip(t, RT3090, 0x0211);
	eeprom_typical(t, RF3020);
	T_EQ(lgt_fw_set_file("rt2860.bin"), 0);
	rc = rt2x00lib_probe_dev(t->rt2x00dev);
	if (!rc)
		t->probed = true;
	return rc;
}

/* The next receive entry gets `rxd' (descriptor), then `winfo' + `frame'
 * in its buffer (behind the driver's DMA mapping); the receive path
 * takes it. */
static void rx_one(struct rdev *t, const u8 *rxd, const u8 *buf, u32 len)
{
	struct rt2x00_dev *rt2x00dev = t->rt2x00dev;
	struct queue_entry *entry = rt2x00queue_get_entry(rt2x00dev->rx, Q_INDEX);
	struct queue_entry_priv_mmio *entry_priv = entry->priv_data;
	struct skb_frame_desc *skbdesc = get_skb_frame_desc(entry->skb);
	u8 *dst = phys_to_virt(skbdesc->skb_dma);
	u32 room = entry->queue->data_size;

	memcpy(entry_priv->desc, rxd, RXD_DESC_SIZE);
	memcpy(dst, buf, len < room ? len : room);
	rt2x00lib_rxdone(entry, GFP_KERNEL);
}

static void make_rx(u8 *rxd, u8 *buf, const u8 *frame, int flen, int wsize)
{
	u32 w;

	memset(rxd, 0, RXD_DESC_SIZE);
	memset(buf, 0, (size_t)wsize);
	w = 0;
	rt2x00_set_field32(&w, RXWI_W0_MPDU_TOTAL_BYTE_COUNT, (u32)flen);
	put_unaligned_le32(w, buf);
	w = 0;
	rt2x00_set_field32(&w, RXWI_W1_PHYMODE, RATE_MODE_CCK);
	put_unaligned_le32(w, buf + 4);
	w = 0;
	rt2x00_set_field32(&w, RXWI_W2_RSSI0, 70);
	put_unaligned_le32(w, buf + 8);
	memcpy(buf + wsize, frame, (size_t)flen);
}

void rt2xt_rx_fuzz(void)
{
	int iters = lgt_iters(40000);
	static u8 rxd[64], buf[4096];
	struct rdev *t = mk_dev(&rt2800pci_ops, 0x3090);
	struct net_device *nd;
	int before = lgt_netif_count();

	T_EQ(bring_up(t), 0);
	nd = lgt_first_netdev(t->hw);
	T_ASSERT(nd);
	T_EQ(lgt_ifup(nd), 0);
	T_ASSERT(test_bit(DEVICE_STATE_ENABLED_RADIO, &t->rt2x00dev->flags));
	for (int k = 0; k < iters; k++) {
		lgt_fill(rxd, sizeof(rxd));
		lgt_fill(buf, 256);
		if (k % 4) {
			/* a plausible size most of the time */
			u32 w = 0;

			rt2x00_set_field32(&w, RXWI_W0_MPDU_TOTAL_BYTE_COUNT,
					   lgt_rand() % (k % 8 ? 200 : 4096));
			put_unaligned_le32(w | (get_unaligned_le32(buf) & 0xf000ffffu),
					   buf);
		}
		rx_one(t, rxd, buf, 256);
		if (k % 512 == 0)
			wl_host_tick(1);
	}
	kprintf("rt2x00: rt2800pci: %d hostile receive descriptors (%d frames to the stack)\n",
		iters, lgt_netif_count() - before);
	/* rt61's parser over hostile descriptors */
	{
		struct queue_entry_priv_mmio priv;
		struct data_queue q;
		struct queue_entry e;
		struct rxdone_entry_desc rxdesc;
		__le32 *desc = kmalloc(16 * sizeof(__le32), GFP_KERNEL);

		T_ASSERT(desc);
		memset(&q, 0, sizeof(q));
		memset(&e, 0, sizeof(e));
		q.rt2x00dev = t->rt2x00dev;
		e.queue = &q;
		e.priv_data = &priv;
		priv.desc = desc;
		for (int k = 0; k < iters / 4; k++) {
			lgt_fill(desc, 16 * sizeof(__le32));
			memset(&rxdesc, 0, sizeof(rxdesc));
			lgt_rt61_fill_rxdone(&e, &rxdesc);
			T_ASSERT(rxdesc.size < 4096);
		}
		kfree(desc);
	}
	T_EQ(lgt_ifdown(nd), 0);
	free_dev(t);
	lgt_fw_set("rt2860.bin", NULL, 0);
}

void rt2xt_glue(void)
{
	unsigned int freqs[1] = { 2412 };
	static u8 rxd[64], buf[512];
	u8 frame[128];
	struct rdev *t = mk_dev(&rt2800pci_ops, 0x3090);
	struct net_device *nd;
	struct wiphy *wiphy;
	int flen;

	T_EQ(bring_up(t), 0);
	wiphy = t->hw->wiphy;
	T_ASSERT(wiphy->bands[NL80211_BAND_2GHZ]);
	nd = lgt_first_netdev(t->hw);
	T_ASSERT(nd);
	T_EQ(lgt_ifup(nd), 0);
	g_configs = 0;
	lgt_nl_open();
	T_EQ(lgt_nl_scan(nd->ifindex, freqs, 1), 0);
	/* the scan programs the channel (rt2800_config through rt2x00lib) */
	for (int w = 0; w < 200 && t->rt2x00dev->curr_freq != 2412; w++) {
		msleep(5);
		wl_host_tick(1);
	}
	T_EQ(t->rt2x00dev->curr_freq, 2412);
	T_ASSERT(g_configs > 0);
	/* an access point's beacon through the receive ring */
	flen = lgt_beacon(frame, 1);
	make_rx(rxd, buf, frame, flen, (int)t->rt2x00dev->rx->winfo_size);
	rx_one(t, rxd, buf, (u32)(t->rt2x00dev->rx->winfo_size + flen));
	T_EQ(lgt_nl_wait_scan_done(5000), 0);
	T_EQ(lgt_nl_count_bss(nd->ifindex, lgt_ap), 1);
	kprintf("rt2x00: rt2800pci (RT3090/RF3020) registered, scan found the AP\n");
	T_EQ(lgt_ifdown(nd), 0);
	free_dev(t);
	lgt_fw_set("rt2860.bin", NULL, 0);
}

/* ===========================================================================
 * A connection end to end (conn_sim.c) with the hardware's validation
 * ======================================================================== */

#include "conn_sim.h"

/* The RT2800 MAC as the driver programs it (rt2800lib through the
 * rt2x00lib configuration handlers): when the AP's station gets its WCID
 * entry (sta_add, at the association) the EDCA registers of every AC must
 * hold AIFSN 1..15 and 1 <= ECWmin <= ECWmax, the BSSID registers the AP,
 * the beacon interval register a non-zero interval; a basic rate set of 0
 * and a beacon interval of 0 are refused; a key needs the station. */
enum { X_BSSID = 1, X_BI, X_BASIC, X_STA, X_STA_RM, X_KEY };

static struct {
	bool on;
	int errors, stas;
	struct {
		u8 kind;
		u32 a;
	} log[1024];
	int n;
} g_xfw;
static struct rt2x00lib_ops g_xsaved;

static void xfw_err(const char *fmt, ...) __printf(1, 2);
static void xfw_err(const char *fmt, ...)
{
	va_list ap;
	char b[200];

	va_start(ap, fmt);
	vsnprintf(b, sizeof(b), fmt, ap);
	va_end(ap);
	kprintf("  FAKE HARDWARE ASSERT: %s\n", b);
	g_xfw.errors++;
}

static void xfw_log(u8 kind, u32 a)
{
	if (g_xfw.n < (int)ARRAY_SIZE(g_xfw.log)) {
		g_xfw.log[g_xfw.n].kind = kind;
		g_xfw.log[g_xfw.n].a = a;
		g_xfw.n++;
	}
}

static const char *xfw_name(u8 k)
{
	static const char *const n[] = { "?", "BSSID", "BCN_TIME_CFG",
		"LEGACY_BASIC_RATE", "WCID (sta_add)", "WCID (sta_remove)",
		"key" };

	return k < ARRAY_SIZE(n) ? n[k] : "?";
}

static void xfw_dump(int from)
{
	for (int i = from; i < g_xfw.n; i++)
		kprintf("    %3d %-18s 0x%x\n", i, xfw_name(g_xfw.log[i].kind),
			g_xfw.log[i].a);
}

static u32 csr(u32 reg)
{
	return get_unaligned_le32(g_cur->csr + reg);
}

static void xw_config_intf(struct rt2x00_dev *d, struct rt2x00_intf *intf,
			   struct rt2x00intf_conf *conf, const unsigned int flags)
{
	g_xsaved.config_intf(d, intf, conf, flags);
	if (g_xfw.on && (flags & CONFIG_UPDATE_BSSID))
		xfw_log(X_BSSID, csr(MAC_BSSID_DW0));
}

static void xw_config_erp(struct rt2x00_dev *d, struct rt2x00lib_erp *erp,
			  u32 changed)
{
	g_xsaved.config_erp(d, erp, changed);
	if (!g_xfw.on)
		return;
	if (changed & BSS_CHANGED_BEACON_INT) {
		u32 bi = csr(BCN_TIME_CFG) & 0xffff;

		if (!bi)
			xfw_err("beacon interval register 0");
		xfw_log(X_BI, bi / 16);
	}
	if (changed & BSS_CHANGED_BASIC_RATES) {
		if (!(csr(LEGACY_BASIC_RATE) & 0xfff))
			xfw_err("basic rate register 0");
		xfw_log(X_BASIC, csr(LEGACY_BASIC_RATE));
	}
}

static struct ieee80211_ops g_xops;
static const struct ieee80211_ops *g_xops_orig;

/* the station's WCID entry (rt2800_sta_add, a mac80211 operation of the
 * driver): watched through the radio's operations */
static int xw_sta_add(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
		      struct ieee80211_sta *sta)
{
	u32 dw0 = csr(MAC_BSSID_DW0), dw1 = csr(MAC_BSSID_DW1) & 0xffff;
	int ret;

	if (g_xfw.on) {
		for (int ac = 0; ac < 4; ac++) {
			u32 v = csr(EDCA_AC0_CFG + 4 * ac);
			u32 aifsn = (v >> 8) & 0xf, cmin = (v >> 12) & 0xf;
			u32 cmax = (v >> 16) & 0xf;

			if (!aifsn || !cmin || cmin > cmax)
				xfw_err("station added with invalid EDCA of AC %d (ecw %u/%u aifsn %u)",
					ac, cmin, cmax, aifsn);
		}
		if (!dw0 && !dw1)
			xfw_err("station added with the BSSID registers 0");
		if (!(csr(BCN_TIME_CFG) & 0xffff))
			xfw_err("station added with beacon interval 0");
		if (!ether_addr_equal(sta->addr, vif->bss_conf.bssid))
			xfw_err("station %pM is not the BSSID", sta->addr);
	}
	ret = g_xops_orig->sta_add(hw, vif, sta);
	if (g_xfw.on) {
		g_xfw.stas++;
		xfw_log(X_STA, (u32)ret);
	}
	return ret;
}

static int xw_sta_remove(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
			 struct ieee80211_sta *sta)
{
	if (g_xfw.on) {
		g_xfw.stas--;
		xfw_log(X_STA_RM, 0);
	}
	return g_xops_orig->sta_remove(hw, vif, sta);
}

static int xw_pairwise_key(struct rt2x00_dev *d, struct rt2x00lib_crypto *c,
			   struct ieee80211_key_conf *key)
{
	if (g_xfw.on && c->cmd == SET_KEY) {
		if (g_xfw.stas <= 0)
			xfw_err("pairwise key with no station");
		xfw_log(X_KEY, 1);
	}
	return g_xsaved.config_pairwise_key(d, c, key);
}

static int xw_shared_key(struct rt2x00_dev *d, struct rt2x00lib_crypto *c,
			 struct ieee80211_key_conf *key)
{
	if (g_xfw.on && c->cmd == SET_KEY) {
		if (g_xfw.stas <= 0)
			xfw_err("group key with no station");
		xfw_log(X_KEY, 0);
	}
	return g_xsaved.config_shared_key(d, c, key);
}

static int xfw_errors(void *ctx)
{
	(void)ctx;
	return g_xfw.errors;
}

static void xfw_expect(int from, const u8 *k, int n, const char *what)
{
	int i = from;

	for (int s = 0; s < n; s++) {
		bool found = false;

		for (; i < g_xfw.n; i++)
			if (g_xfw.log[i].kind == k[s]) {
				found = true;
				i++;
				break;
			}
		if (!found) {
			kprintf("  %s: missing step %d (%s):\n", what, s,
				xfw_name(k[s]));
			xfw_dump(from);
			T_ASSERT(found);
		}
	}
}

void rt2xt_connect(void)
{
	static struct cs_dev d;
	/* BSSID, beacon interval and basic rates with the authentication,
	 * the station at the association, the keys; the station removed */
	static const u8 ck[] = { X_BSSID, X_BI, X_STA, X_KEY, X_KEY };
	static const u8 dk[] = { X_STA_RM };
	struct rdev *t = mk_dev(&rt2800pci_ops, 0x3090);
	struct net_device *nd;

	T_EQ(bring_up(t), 0);
	nd = lgt_first_netdev(t->hw);
	T_ASSERT(nd);
	g_xsaved = g_lib;
	g_lib.config_intf = xw_config_intf;
	g_lib.config_erp = xw_config_erp;
	g_xops_orig = lgt_hw_ops(t->hw);
	g_xops = *g_xops_orig;
	g_xops.sta_add = xw_sta_add;
	g_xops.sta_remove = xw_sta_remove;
	lgt_set_hw_ops(t->hw, &g_xops);
	g_lib.config_pairwise_key = xw_pairwise_key;
	g_lib.config_shared_key = xw_shared_key;
	memset(&g_xfw, 0, sizeof(g_xfw));
	g_xfw.on = true;
	memset(&d, 0, sizeof(d));
	d.name = "rt2800pci (RT3090)";
	d.hw = t->hw;
	d.ndev = nd;
	d.fw_errors = xfw_errors;
	d.netif_count = lgt_netif_count;
	cs_attach(&d);
	for (int a = 0; a < 2; a++) {
		int from = g_xfw.n, mid = from;

		/* (a 2.4 GHz part: the 2.4 GHz AP, twice) */
		cs_connection(&cs_ap24);
		kprintf("  rt2800pci: hardware writes:\n");
		xfw_dump(from);
		xfw_expect(from, ck, ARRAY_SIZE(ck), "connection");
		for (int k = g_xfw.n - 1; k >= from; k--)
			if (g_xfw.log[k].kind == X_KEY) {
				mid = k;
				break;
			}
		xfw_expect(mid, dk, ARRAY_SIZE(dk), "disconnection");
		T_EQ(g_xfw.errors, 0);
	}
	/* WPA3-Personal: with management frame protection the driver
	 * leaves the station's (pairwise) key to software (the hardware
	 * cannot do MFP; the group key still goes to the hardware): no
	 * pairwise key reaches the hardware, the AP's frames come as real
	 * CCMP */
	T_ASSERT(cs_can_sae());
	{
		int from = g_xfw.n;

		cs_connection_sae(&cs_ap24);
		for (int k = from; k < g_xfw.n; k++)
			T_ASSERT(g_xfw.log[k].kind != X_KEY || !g_xfw.log[k].a);
		T_EQ(g_xfw.errors, 0);
	}
	T_EQ(lgt_ifdown(nd), 0);
	cs_detach();
	g_xfw.on = false;
	lgt_set_hw_ops(t->hw, g_xops_orig);
	g_lib = g_xsaved;
	free_dev(t);
	lgt_fw_set("rt2860.bin", NULL, 0);
}

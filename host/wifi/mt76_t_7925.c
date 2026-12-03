/* Host test of the MediaTek drivers: mt7925e (MT7925, MT7927; MT7928 has
 * no released firmware) (host/test-wifi.sh mt76).
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "mt7925/mt7925.h"
#include "mt7925/mcu.h"
#include "mt76_connac3_mac.h"
#include "mt76_test.h"

int wl_init_mt7925_pci_driver(void);

static u16 chip_of_wm(const char *wm)
{
	if (!strcmp(wm, MT7925_FIRMWARE_WM))
		return 0x7925;
	if (!strcmp(wm, MT7927_FIRMWARE_WM))
		return 0x7927;
	if (!strcmp(wm, MT7928_FIRMWARE_WM))
		return 0x7928;
	return 0;
}

void mt7925t_tables(void)
{
	const struct wl_pci_driver *drv =
		mt76t_pci_driver(wl_init_mt7925_pci_driver);
	struct mt792x_dev *fake = kzalloc(sizeof(*fake), GFP_KERNEL);
	const struct pci_device_id *id;
	int n = 0, no_fw = 0;

	T_ASSERT(fake && drv->id_table);
	for (id = drv->id_table; id->vendor; id++) {
		const char *wm = (const char *)id->driver_data;
		unsigned long len;
		u16 chip;
		void *d;

		T_ASSERT(wm);
		chip = chip_of_wm(wm);
		T_ASSERT(chip);
		fake->mt76.rev = (u32)chip << 16;
		T_ASSERT(!strcmp(mt792x_ram_name(fake), wm));
		n++;
		if (chip == 0x7928) {
			/* no firmware released for it: not listed */
			T_ASSERT(!mt76t_fw_listed(wm));
			no_fw++;
			continue;
		}
		T_ASSERT(mt76t_fw_listed(mt792x_ram_name(fake)));
		T_ASSERT(mt76t_fw_listed(mt792x_patch_name(fake)));
		d = mt76t_fw_read(mt792x_ram_name(fake), &len);
		T_ASSERT(d && len > 64);
		mt76t_fw_free(d);
		d = mt76t_fw_read(mt792x_patch_name(fake), &len);
		T_ASSERT(d && len > 64);
		mt76t_fw_free(d);
	}
	T_EQ(n, 7);
	T_EQ(no_fw, 2);
	kfree(fake);
}

/* ---- the fake device ---- */

static int fh_ok(struct mt792x_dev *dev)
{
	return 0;
}

static int fh_mcu_init(struct mt792x_dev *dev)
{
	return mt7925_run_firmware(dev);
}

/* driver / firmware ownership of the chip (runtime power save), as
 * mt792xe_mcu_drv_pmctrl / mt792xe_mcu_fw_pmctrl report it */
static int fh_drv_own(struct mt792x_dev *dev)
{
	clear_bit(MT76_STATE_PM, &dev->mphy.state);
	return 0;
}

static int fh_fw_own(struct mt792x_dev *dev)
{
	set_bit(MT76_STATE_PM, &dev->mphy.state);
	return 0;
}

static const struct mt792x_hif_ops g_hif = {
	.init_reset = fh_ok,
	.reset = fh_ok,
	.mcu_init = fh_mcu_init,
	.drv_own = fh_drv_own,
	.fw_own = fh_fw_own,
};

static const struct mt792x_pcie_reg g_pcie_reg = {
	.imask = MT7925_PCIE_MAC_INT_ENABLE,
	.pm = MT7925_PCIE_MAC_PM,
};

static const struct mt792x_irq_map g_irq_map = {
	.host_irq_enable = MT_WFDMA0_HOST_INT_ENA,
	.tx = {
		.all_complete_mask = MT_INT_TX_DONE_ALL,
		.mcu_complete_mask = MT_INT_TX_DONE_MCU,
	},
	.rx = {
		.all_complete_mask = MT7925_INT_RX_DONE_ALL,
		.data_complete_mask = MT7925_INT_RX_DONE_DATA,
		.wm_complete_mask = MT7925_INT_RX_DONE_WM,
	},
};

static const struct mt76_driver_ops g_drv = {
	.txwi_size = MT_TXD_SIZE + sizeof(struct mt76_connac_hw_txp),
	.drv_flags = MT_DRV_TXWI_NO_FREE | MT_DRV_HW_MGMT_TXQ |
		     MT_DRV_AMSDU_OFFLOAD,
	.survey_flags = SURVEY_INFO_TIME_TX | SURVEY_INFO_TIME_RX |
			SURVEY_INFO_TIME_BSS_RX,
	.token_size = MT7925_TOKEN_SIZE,
	.tx_prepare_skb = mt7925e_tx_prepare_skb,
	.tx_complete_skb = mt76_connac_tx_complete_skb,
	.rx_check = mt7925_rx_check,
	.rx_skb = mt7925_queue_rx_skb,
	.rx_poll_complete = mt792x_rx_poll_complete,
	.sta_add = mt7925_mac_sta_add,
	.sta_event = mt7925_mac_sta_event,
	.sta_remove = mt7925_mac_sta_remove,
	.update_survey = mt792x_update_channel,
};

static unsigned int fw_rr(unsigned int addr, unsigned int val)
{
	if (addr == MT_CONN_ON_MISC)
		return mt76t_mcu.fw_start ? MT_TOP_MISC2_FW_N9_RDY :
					    MT_TOP_MISC2_FW_PWR_ON;
	return val;
}

static const u8 g_mac[ETH_ALEN] = { 0x00, 0x0c, 0x43, 0x79, 0x25, 0x01 };

static void fw_answer(struct mt76_dev *mdev, int cmd, const u8 *req,
		      int req_len, u8 *p, int *len)
{
	if (cmd == MCU_UNI_CMD(CHIP_CONFIG) && req_len >= 8 &&
	    get_unaligned_le16(req + 4) == UNI_CHIP_CONFIG_NIC_CAPA) {
		u8 *t = p + 4;

		put_unaligned_le16(2, p);
		put_unaligned_le16(MT_NIC_CAP_MAC_ADDR, t);
		put_unaligned_le16(12, t + 2);
		memcpy(t + 4, g_mac, ETH_ALEN);
		t += 12;
		put_unaligned_le16(MT_NIC_CAP_PHY, t);
		put_unaligned_le16(20, t + 2);
		memset(t + 4, 0, 16);
		t[4 + 0] = 1; /* ht */
		t[4 + 1] = 1; /* vht */
		t[4 + 2] = 1; /* 5 GHz */
		t[4 + 4] = 2; /* nss */
		t[4 + 10] = 3; /* paths */
		t[4 + 11] = 1; /* he */
		t[4 + 12] = 1; /* eht */
		t += 20;
		*len = (int)(t - p);
	} else if (cmd == MCU_WM_UNI_CMD_QUERY(EFUSE_CTRL)) {
		*len = 96;
	}
}

static void deliver_rx(struct mt76_dev *mdev, struct sk_buff *skb)
{
	mt7925_queue_rx_skb(mdev, MT_RXQ_MCU, skb, NULL);
}

static struct device *g_pdev;

static struct mt792x_dev *mk_dev(u16 chip, const char *wm)
{
	struct ieee80211_ops *ops;
	struct mt76_dev *mdev;
	struct mt792x_dev *dev;
	u8 features = 0;

	g_pdev = kzalloc(sizeof(*g_pdev), GFP_KERNEL);
	T_ASSERT(g_pdev);
	device_initialize(g_pdev);
	dev_set_name(g_pdev, "mt7925t");
	g_pdev->coherent_dma_mask = DMA_BIT_MASK(32);
	ops = mt792x_get_mac80211_ops(g_pdev, &mt7925_ops, (void *)wm,
				      &features);
	T_ASSERT(ops);
	mdev = mt76_alloc_device(g_pdev, sizeof(*dev), ops, &g_drv);
	T_ASSERT(mdev);
	dev = container_of(mdev, struct mt792x_dev, mt76);
	dev->fw_features = features;
	dev->hif_ops = &g_hif;
	dev->pcie_reg = &g_pcie_reg;
	dev->irq_map = &g_irq_map;
	mt76t_reg_reset();
	mt76t_bus_attach(mdev);
	mdev->queue_ops = &mt76t_fake_qops;
	mt76t_fake_queues(mdev);
	mt76t_rr_hook = fw_rr;
	dev->bus_ops = mdev->bus;
	dev->phy.dev = dev;
	dev->phy.mt76 = &dev->mt76.phy;
	dev->mt76.phy.priv = &dev->phy;
	mdev->rev = ((u32)chip << 16) | 0x10;
	mt76t_mcu_reset_stats();
	mt76t_rxd_len = (int)sizeof(struct mt7925_mcu_rxd);
	mt76t_fill = mt7925_mcu_fill_message;
	mt76t_mcu_attach(mdev, mt7925_mcu_parse_response);
	mt76t_answer = fw_answer;
	mt76t_deliver = deliver_rx;
	return dev;
}

/* The fake MCU, register file and event framing are one per harness:
 * this unit's again (after another chip's tests took them) */
static void own_fake_mcu(void)
{
	mt76t_answer = fw_answer;
	mt76t_deliver = deliver_rx;
	mt76t_rr_hook = fw_rr;
	mt76t_rxd_len = (int)sizeof(struct mt7925_mcu_rxd);
	mt76t_fill = mt7925_mcu_fill_message;
}

static void rm_dev(struct mt792x_dev *dev)
{
	mt76_free_device(&dev->mt76);
	wl_devres_release_all(g_pdev);
	kfree(g_pdev);
	g_pdev = NULL;
	mt76t_answer = NULL;
	mt76t_deliver = NULL;
	mt76t_rr_hook = NULL;
	mt76t_rxd_len = 36;
	mt76t_fill = mt76_connac2_mcu_fill_message;
}

static void fw_one(u16 chip, const char *wm)
{
	struct mt792x_dev *dev, *fake = kzalloc(sizeof(*fake), GFP_KERNEL);
	unsigned long wl = 0, pl = 0;
	u8 *w, *p;

	T_ASSERT(fake);
	fake->mt76.rev = (u32)chip << 16;
	w = mt76t_fw_read(mt792x_ram_name(fake), &wl);
	p = mt76t_fw_read(mt792x_patch_name(fake), &pl);
	T_ASSERT(w && p);
	mt76t_fw_set(mt792x_ram_name(fake), w, wl);
	mt76t_fw_set(mt792x_patch_name(fake), p, pl);
	kfree(fake);
	dev = mk_dev(chip, wm);
	/* the offload capabilities of the real image (probe time) */
	kprintf("mt76: %04x offload capabilities 0x%02x\n", chip,
		dev->fw_features);
	T_EQ(mt7925_run_firmware(dev), 0);
	T_ASSERT(test_bit(MT76_STATE_MCU_RUNNING, &dev->mphy.state));
	T_EQ(mt76t_mcu.sem_get, 1);
	T_EQ(mt76t_mcu.sem_rel, 1);
	T_EQ(mt76t_mcu.patch_finish, 1);
	T_EQ(mt76t_mcu.fw_start, 1);
	T_EQ(mt76t_mcu.dl_mismatch, 0);
	T_EQ(mt76t_mcu.bad_frames, 0);
	T_EQ(mt76t_mcu.scatter_bytes, mt76t_mcu.dl_announced);
	T_ASSERT(ether_addr_equal(dev->mphy.macaddr, g_mac));
	T_EQ(dev->mphy.antenna_mask, 3);
	kprintf("mt76: %04x %s: patch %lu B, RAM %lu B, %llu B in %d chunks, "
		"fw %s\n", chip, wm, pl, wl, mt76t_mcu.scatter_bytes,
		mt76t_mcu.scatter_chunks, dev->mt76.hw->wiphy->fw_version);
	mt76t_fw_set(mt792x_ram_name(dev), NULL, 0);
	mt76t_fw_set(mt792x_patch_name(dev), NULL, 0);
	mt76t_fw_free(w);
	mt76t_fw_free(p);
	rm_dev(dev);
}

void mt7925t_fw_real(void)
{
	fw_one(0x7925, MT7925_FIRMWARE_WM);
	fw_one(0x7927, MT7927_FIRMWARE_WM);
}

/* The CLC records of a RAM image (the regulatory tables the driver keeps):
 * real RAM image regions, then a CLC region of random records, mutated. */
void mt7925t_fw_fuzz(void)
{
	struct mt792x_dev *dev = mk_dev(0x7925, MT7925_FIRMWARE_WM);
	const char *rn = mt792x_ram_name(dev);
	static u8 img[8192];
	int iters = mt76t_iters(50000) / 5, i, ok = 0;

	mt76t_patch_is_dl = 1; /* the RAM image and its CLC only */
	for (i = 0; i < iters; i++) {
		struct mt76_connac2_fw_trailer *t;
		struct mt76_connac2_fw_region *r;
		int off = 0, n = 0, clc_len = 0, len;

		/* one downloaded region, then the CLC region */
		memset(img, 0, 64);
		off = 64;
		while (clc_len < 1500 && mt76t_rand() % 6) {
			int l = (int)sizeof(struct mt7925_clc) +
				(int)(mt76t_rand() % 200);
			struct mt7925_clc *c = (void *)(img + off + clc_len);

			for (int k = 0; k < l; k++)
				img[off + clc_len + k] = (u8)mt76t_rand();
			c->len = cpu_to_le32((u32)l);
			c->idx = (u8)(mt76t_rand() % (MT792x_CLC_MAX_NUM + 1));
			c->t0.type = 0;
			clc_len += l;
			n++;
		}
		off += clc_len;
		r = (void *)(img + off);
		memset(r, 0, 2 * sizeof(*r));
		r[0].len = cpu_to_le32(64);
		r[1].len = cpu_to_le32((u32)clc_len);
		r[1].feature_set = FW_FEATURE_NON_DL;
		r[1].type = FW_TYPE_CLC;
		off += 2 * (int)sizeof(*r);
		t = (void *)(img + off);
		memset(t, 0, sizeof(*t));
		t->n_region = 2;
		off += (int)sizeof(*t);
		len = off;
		if (mt76t_rand() % 2) {
			int k = 1 + (int)(mt76t_rand() % 6);

			while (k--)
				img[mt76t_rand() % (u32)len] = (u8)mt76t_rand();
		}
		if (mt76t_rand() % 10 == 0)
			len = (int)(mt76t_rand() % (u32)len);
		mt76t_fw_set(rn, img, (unsigned long)len);
		memset(dev->phy.clc, 0, sizeof(dev->phy.clc));
		dev->phy.clc_chan_conf = 0;
		mt76t_mcu_reset_stats();
		if (!mt7925_run_firmware(dev))
			ok++;
		T_EQ(mt76t_mcu.dl_mismatch, 0);
		(void)n;
	}
	mt76t_patch_is_dl = 0;
	kprintf("mt76: mt7925 CLC fuzz: %d images, %d accepted\n", iters, ok);
	T_ASSERT(ok > 0);
	mt76t_fw_set(rn, NULL, 0);
	rm_dev(dev);
}

/* ---- a registered device for the receive and MCU fuzzers ---- */

static struct mt792x_dev *g_dev;
static net_device_t *g_ndev;

static void need_dev(void)
{
	unsigned long wl = 0, pl = 0;
	u8 *w, *p;
	int t;

	struct mt792x_dev *fake;

	if (g_dev)
		return;
	/* the files first: the operations depend on the RAM image's
	 * features (channel contexts, remain-on-channel with CNM) */
	fake = kzalloc(sizeof(*fake), GFP_KERNEL);
	T_ASSERT(fake);
	fake->mt76.rev = (u32)0x7925 << 16;
	w = mt76t_fw_read(mt792x_ram_name(fake), &wl);
	p = mt76t_fw_read(mt792x_patch_name(fake), &pl);
	T_ASSERT(w && p);
	mt76t_fw_set(mt792x_ram_name(fake), w, wl);
	mt76t_fw_set(mt792x_patch_name(fake), p, pl);
	mt76t_fw_free(w);
	mt76t_fw_free(p);
	kfree(fake);
	g_dev = mk_dev(0x7925, MT7925_FIRMWARE_WM);
	T_EQ(mt7925_register_device(g_dev), 0);
	for (t = 0; t < 10000 && !g_dev->hw_init_done; t += 10)
		msleep(10);
	T_ASSERT(g_dev->hw_init_done);
	g_ndev = mt76t_first_netdev(g_dev->mt76.hw);
	rtnl_lock();
	T_EQ(dev_change_flags(g_ndev, IFF_UP), 0);
	rtnl_unlock();
	T_ASSERT(test_bit(MT76_STATE_RUNNING, &g_dev->mphy.state));
	T_EQ(mt76t_mcu.bad_frames, 0);
}

static void settle(void)
{
	skb_queue_purge(&g_dev->mt76.mcu.res_q);
	cancel_delayed_work_sync(&g_dev->coredump.work);
	skb_queue_purge(&g_dev->coredump.msg_list);
	skb_queue_purge(&g_dev->phy.scan_event_list);
}

static void rx_main(const u8 *b, int len, enum mt76_rxq_id q)
{
	struct sk_buff *skb = mt76t_rx_buffer(b, len);

	*(u32 *)skb->cb = 0;
	local_bh_disable();
	mt7925_queue_rx_skb(&g_dev->mt76, q, skb, NULL);
	mt76_rx_poll_complete(&g_dev->mt76, MT_RXQ_MAIN, NULL);
	local_bh_enable();
}

void mt7925t_rx_fuzz(void)
{
	static const u8 types[] = { PKT_TYPE_NORMAL, PKT_TYPE_NORMAL,
				    PKT_TYPE_NORMAL, PKT_TYPE_NORMAL_MCU,
				    PKT_TYPE_TXRX_NOTIFY, PKT_TYPE_TXS };
	int iters = mt76t_iters(100000), i, w0, warns;
	u8 b[2048];

	need_dev();
	w0 = g_test_warnings;
	for (i = 0; i < iters; i++) {
		int len = (int)(mt76t_rand() % 2048);
		u32 r;

		for (int k = 0; k < (int)sizeof(b); k += 4)
			put_unaligned_le32(mt76t_rand(), b + k);
		r = get_unaligned_le32(b) & ~MT_RXD0_PKT_TYPE;
		r |= FIELD_PREP(MT_RXD0_PKT_TYPE,
				types[mt76t_rand() % sizeof(types)]);
		put_unaligned_le32(r, b);
		if (mt76t_rand() % 4)
			b[12 + 1] = (u8)(1 + mt76t_rand() % 165); /* channel */
		rx_main(b, len, MT_RXQ_MAIN);
		if (i % 64 == 0)
			settle();
	}
	settle();
	warns = g_test_warnings - w0;
	g_test_warnings = w0;
	kprintf("mt76: mt7925 RX fuzz: %d descriptors, %d warnings\n", iters,
		warns);
	T_ASSERT(test_bit(MT76_STATE_RUNNING, &g_dev->mphy.state));
}

void mt7925t_mcu_fuzz(void)
{
	static const int cmds[] = {
		MCU_CMD(PATCH_SEM_CONTROL), MCU_CMD(PATCH_FINISH_REQ),
		MCU_UNI_CMD(DEV_INFO_UPDATE), MCU_UNI_CMD(BSS_INFO_UPDATE),
		MCU_UNI_CMD(STA_REC_UPDATE), MCU_UNI_CMD(OFFLOAD),
		MCU_UNI_CMD(SUSPEND), MCU_UNI_CMD(NAN),
		MCU_UNI_CMD(CHIP_CONFIG),
	};
	int iters = mt76t_iters(100000), i, w0, warns;
	int rl = (int)sizeof(struct mt7925_mcu_rxd);
	u8 b[2048];

	need_dev();
	w0 = g_test_warnings;
	for (i = 0; i < iters; i++) {
		int plen = (int)(mt76t_rand() % (2048 - 64));

		for (int k = 0; k < rl + plen; k += 4)
			put_unaligned_le32(mt76t_rand(), b + k);
		if (i % 2) {
			/* an event (unsolicited uni events mostly) */
			put_unaligned_le32(FIELD_PREP(MT_RXD0_PKT_TYPE,
						      PKT_TYPE_RX_EVENT), b);
			b[rl - 6] = mt76t_rand() % 4 ?
					    MCU_UNI_CMD_UNSOLICITED_EVENT :
					    0;
			if (mt76t_rand() % 2)
				b[rl - 8] = (u8)(mt76t_rand() % 0x60);
			rx_main(b, rl + plen, MT_RXQ_MCU);
		} else {
			struct sk_buff *skb = mt76t_rx_buffer(b, rl + plen);

			if (mt76t_rand() % 8 == 0)
				skb_trim(skb, mt76t_rand() % 48);
			mt7925_mcu_parse_response(&g_dev->mt76,
						  cmds[mt76t_rand() %
						       ARRAY_SIZE(cmds)],
						  skb, b[rl - 7]);
			dev_kfree_skb(skb);
		}
		if (i % 64 == 0) {
			msleep(1);
			settle();
		}
	}
	msleep(50);
	settle();
	warns = g_test_warnings - w0;
	g_test_warnings = w0;
	kprintf("mt76: mt7925 MCU fuzz: %d events/responses, %d warnings\n",
		iters, warns);
	T_ASSERT(test_bit(MT76_STATE_RUNNING, &g_dev->mphy.state));
}

/* ===========================================================================
 * A connection end to end (conn_sim.c) with the firmware's validation
 * ======================================================================== */

#include "conn_sim.h"

/* What the connac3 firmware does with the commands of a connection: as
 * the mt7921 model (mt76_t_7921.c) with the unified command set of the
 * MT7925: a client BSS reported connected needs its BSSID, beacon
 * interval and DTIM period; the AP's station record its address, basic
 * rates, legacy rates, and once associated the AID and the BSS
 * connected; a key (STA_REC_KEY_V3) a known station; an EDCA_UPDATE set
 * an AIFSN of 1..15 and 1 <= ECWmin <= ECWmax; a channel request its
 * channel (answered with the grant event). */
enum { W_BSS = 1, W_BSS_HE, W_RLM, W_STA, W_KEY, W_EDCA, W_ROC, W_ROC_ABORT,
       W_BIP };

static struct {
	bool on;
	int errors;
	bool bss_conn[8];
	u8 bssid[8][ETH_ALEN];
	struct {
		bool known, has_ccmp;
		u8 ccmp[16]; /* the CCMP key last installed (BIP pairs it) */
	} wcid[512];
	struct {
		u8 kind, a;
		u16 b;
	} log[2048];
	int n;
} g_wfw;

static void wfw_err(const char *fmt, ...) __printf(1, 2);
static void wfw_err(const char *fmt, ...)
{
	va_list ap;
	char b[200];

	va_start(ap, fmt);
	vsnprintf(b, sizeof(b), fmt, ap);
	va_end(ap);
	kprintf("  FAKE FIRMWARE ASSERT: %s\n", b);
	g_wfw.errors++;
}

static const char *wfw_name(u8 k)
{
	static const char *const n[] = { "?", "BSS_INFO(basic)",
		"BSS_INFO(HE)", "BSS_INFO(RLM)", "STA_REC", "STA_REC(key)",
		"EDCA_UPDATE", "ROC(acquire)", "ROC(abort)", "STA_REC(BIP key)" };

	return k < ARRAY_SIZE(n) ? n[k] : "?";
}

static void wfw_log(u8 kind, u8 a, u16 b)
{
	if (cs_trace)
		kprintf("  [fw] %s a %u b %u\n", wfw_name(kind), a, b);
	if (g_wfw.n < (int)ARRAY_SIZE(g_wfw.log)) {
		g_wfw.log[g_wfw.n].kind = kind;
		g_wfw.log[g_wfw.n].a = a;
		g_wfw.log[g_wfw.n].b = b;
		g_wfw.n++;
	}
}

static void wfw_dump(int from)
{
	for (int i = from; i < g_wfw.n; i++)
		kprintf("    %3d %-18s a %u b %u\n", i, wfw_name(g_wfw.log[i].kind),
			g_wfw.log[i].a, g_wfw.log[i].b);
}

static void wfw_event(u8 eid, const void *payload, int plen)
{
	int rl = (int)sizeof(struct mt7925_mcu_rxd);
	u8 b[512];

	memset(b, 0, sizeof(b));
	put_unaligned_le32(FIELD_PREP(MT_RXD0_PKT_TYPE, PKT_TYPE_RX_EVENT), b);
	b[rl - 8] = eid;
	b[rl - 6] = MCU_UNI_CMD_UNSOLICITED_EVENT;
	put_unaligned_le16((u16)(rl + 4 + plen - 32), b + 32);
	memcpy(b + rl + 4, payload, (size_t)plen);
	rx_main(b, rl + 4 + plen, MT_RXQ_MCU);
}

static void wfw_bss(const u8 *req, int len)
{
	u8 idx = req[0];

	for (int off = 4; off + 4 <= len;) {
		u16 tag = get_unaligned_le16(req + off);
		u16 tl = get_unaligned_le16(req + off + 2);
		const u8 *t = req + off;

		if (tl < 4 || off + tl > len) {
			wfw_err("BSS_INFO_UPDATE: broken TLV %u (len %u)", tag, tl);
			return;
		}
		if (tag == UNI_BSS_INFO_BASIC &&
		    tl >= sizeof(struct mt76_connac_bss_basic_tlv)) {
			const struct mt76_connac_bss_basic_tlv *b = (const void *)t;
			bool conn = !b->conn_state &&
				    le32_to_cpu(b->conn_type) == CONNECTION_INFRA_STA;

			if (conn) {
				if (is_zero_ether_addr(b->bssid))
					wfw_err("BSS %u connected without BSSID", idx);
				if (!le16_to_cpu(b->bcn_interval))
					wfw_err("BSS %u connected with beacon interval 0", idx);
				if (!b->dtim_period)
					wfw_err("BSS %u connected with DTIM period 0", idx);
			}
			if (b->active &&
			    le16_to_cpu(b->bmc_tx_wlan_idx) < ARRAY_SIZE(g_wfw.wcid))
				g_wfw.wcid[le16_to_cpu(b->bmc_tx_wlan_idx)].known = true;
			if (idx < ARRAY_SIZE(g_wfw.bss_conn)) {
				g_wfw.bss_conn[idx] = conn;
				memcpy(g_wfw.bssid[idx], b->bssid, ETH_ALEN);
			}
			wfw_log(W_BSS, conn, idx);
		} else if (tag == UNI_BSS_INFO_RLM && tl >= 8) {
			if (!t[4] || !t[5])
				wfw_err("BSS %u: RLM without channel (%u/%u)", idx,
					t[4], t[5]);
			wfw_log(W_RLM, t[4], idx);
		} else if (tag == UNI_BSS_INFO_HE_BASIC) {
			wfw_log(W_BSS_HE, 0, idx);
		}
		off += tl;
	}
}

static void wfw_sta(const u8 *req, int len)
{
	const struct sta_req_hdr *h = (const void *)req;
	u16 w = h->wlan_idx_lo | (u16)h->wlan_idx_hi << 8;
	const struct sta_rec_basic *basic = NULL;
	int off = sizeof(*h), state = -1, key = -1, ntlv;
	const struct sta_rec_sec_uni *sec = NULL;
	bool bad_phy = false, bad_ra = false;

	if (len < (int)sizeof(*h) || w >= ARRAY_SIZE(g_wfw.wcid)) {
		wfw_err("STA_REC_UPDATE: wlan index %u", w);
		return;
	}
	ntlv = le16_to_cpu(h->tlv_num);
	while (ntlv-- > 0 && off + 4 <= len) {
		u16 tag = get_unaligned_le16(req + off);
		u16 tl = get_unaligned_le16(req + off + 2);
		const u8 *t = req + off;

		if (tl < 4 || off + tl > len) {
			wfw_err("STA_REC_UPDATE: broken TLV %u (len %u)", tag, tl);
			return;
		}
		switch (tag) {
		case STA_REC_BASIC:
			basic = (const void *)t;
			break;
		case STA_REC_STATE:
			state = t[4];
			break;
		case STA_REC_PHY:
			if (!le16_to_cpu(((const struct sta_rec_phy *)t)->basic_rate))
				bad_phy = true;
			break;
		case STA_REC_RA:
			if (!le16_to_cpu(((const struct sta_rec_ra_info *)t)->legacy))
				bad_ra = true;
			break;
		case STA_REC_KEY_V3:
			if (tl < (int)sizeof(*sec)) {
				wfw_err("STA_REC_KEY_V3: %u bytes", tl);
				break;
			}
			sec = (const void *)t;
			key = sec->add;
			break;
		case STA_REC_REMOVE:
			/* the station's record goes */
			g_wfw.wcid[w].known = false;
			g_wfw.wcid[w].has_ccmp = false;
			wfw_log(W_STA, CONN_STATE_DISCONNECT, w);
			break;
		}
		off += tl;
	}
	if (basic) {
		u32 type = le32_to_cpu(basic->conn_type);

		if (basic->conn_state == CONN_STATE_DISCONNECT) {
			g_wfw.wcid[w].known = false;
			g_wfw.wcid[w].has_ccmp = false;
		} else {
			if (is_zero_ether_addr(basic->peer_addr))
				wfw_err("station %u without address", w);
			g_wfw.wcid[w].known = true;
		}
		if (state >= MT76_STA_INFO_STATE_ASSOC && type == CONNECTION_INFRA_AP) {
			if (!le16_to_cpu(basic->aid))
				wfw_err("AP station %u associated with AID 0", w);
			if (h->bss_idx >= 8 || !g_wfw.bss_conn[h->bss_idx])
				wfw_err("AP station %u associated, its BSS not connected", w);
			else if (!ether_addr_equal(basic->peer_addr,
						   g_wfw.bssid[h->bss_idx]))
				wfw_err("AP station %u is not the BSS's BSSID", w);
		}
		wfw_log(W_STA, basic->conn_state, (u16)(w | (state + 1) << 12));
	}
	if (bad_phy)
		wfw_err("station %u: basic rate set 0", w);
	if (bad_ra)
		wfw_err("station %u: no legacy rates", w);
	if (key >= 0) {
		/* (connac3: 1 installs, 0 removes) */
		bool install = key != 0;

		if (install && !g_wfw.wcid[w].known)
			wfw_err("key for unknown station %u", w);
		wfw_log(W_KEY, install, w);
		/* one key; the integrity group key (BIP, 32 bytes) carries the
		 * station's CCMP key in its first half, the one installed
		 * last */
		if (install && sec && sec->cipher_id == CONNAC3_CIPHER_BIP_CMAC_128) {
			if (sec->key_len != 32 || !g_wfw.wcid[w].has_ccmp ||
			    memcmp(sec->key, g_wfw.wcid[w].ccmp, 16))
				wfw_err("station %u: integrity key without its CCMP key (length %u)",
					w, sec->key_len);
			wfw_log(W_BIP, 1, w);
		} else if (install && sec) {
			if (sec->cipher_id == CONNAC3_CIPHER_NONE || !sec->key_len ||
			    sec->key_len > sizeof(sec->key))
				wfw_err("station %u: key cipher %u length %u", w,
					sec->cipher_id, sec->key_len);
			if (is_zero_ether_addr(sec->peer_addr))
				wfw_err("station %u: key without the peer address", w);
			if (sec->cipher_id == CONNAC3_CIPHER_AES_CCMP &&
			    sec->key_len == 16) {
				memcpy(g_wfw.wcid[w].ccmp, sec->key, 16);
				g_wfw.wcid[w].has_ccmp = true;
			}
		}
	}
}

static void wfw_edca(const u8 *req, int len)
{
	int n = 0;

	for (int off = 4; off + (int)sizeof(struct edca) <= len;
	     off += (int)sizeof(struct edca), n++) {
		const struct edca *e = (const void *)(req + off);

		if (!e->aifs || e->aifs > 15 || !e->cw_min ||
		    e->cw_min > e->cw_max || e->cw_max > 15)
			wfw_err("EDCA_UPDATE: AC %u invalid (ecw %u/%u aifs %u)",
				e->queue, e->cw_min, e->cw_max, e->aifs);
	}
	if (n != IEEE80211_NUM_ACS)
		wfw_err("EDCA_UPDATE with %d ACs", n);
	wfw_log(W_EDCA, (u8)n, req[0]);
}

static void wfw_cmd(struct mt76_dev *mdev, int cmd, const u8 *req, int len)
{
	(void)mdev;
	if (!g_wfw.on)
		return;
	if (cs_trace)
		kprintf("  [fw] cmd 0x%08x len %d\n", (u32)cmd, len);
	if (cmd == MCU_UNI_CMD(BSS_INFO_UPDATE)) {
		wfw_bss(req, len);
	} else if (cmd == MCU_UNI_CMD(STA_REC_UPDATE)) {
		wfw_sta(req, len);
	} else if (cmd == MCU_UNI_CMD(EDCA_UPDATE)) {
		wfw_edca(req, len);
	} else if (cmd == MCU_UNI_CMD(ROC) && len >= 12) {
		if (get_unaligned_le16(req + 4) == UNI_ROC_ACQUIRE && len >= 24) {
			struct mt7925_roc_grant_tlv g = {
				.tag = cpu_to_le16(UNI_EVENT_ROC_GRANT),
				.len = cpu_to_le16(sizeof(g)),
				.bss_idx = req[8],
				.tokenid = req[9],
				.primarychannel = req[10],
				.reqtype = req[19],
				.dbdcband = 0,
				.max_interval = cpu_to_le32(get_unaligned_le32(req + 20)),
			};

			if (!req[10])
				wfw_err("ROC without channel");
			wfw_log(W_ROC, req[10], req[8]);
			wfw_event(MCU_UNI_EVENT_ROC, &g, sizeof(g));
		} else {
			wfw_log(W_ROC_ABORT, 0, req[8]);
		}
	}
}

static int wfw_errors(void *ctx)
{
	(void)ctx;
	return g_wfw.errors;
}

static void wfw_scan_done(void *ctx)
{
	u8 t[8] = { 0 };

	(void)ctx;
	put_unaligned_le16(UNI_EVENT_SCAN_DONE_BASIC, t);
	put_unaligned_le16(sizeof(t), t + 2);
	wfw_event(MCU_UNI_EVENT_SCAN_DONE, t, sizeof(t));
}

static void wfw_expect(int from, const u8 *k, const int *a, int n,
		       const char *what)
{
	int i = from;

	for (int s = 0; s < n; s++) {
		bool found = false;

		for (; i < g_wfw.n; i++)
			if (g_wfw.log[i].kind == k[s] &&
			    (a[s] < 0 || g_wfw.log[i].a == a[s])) {
				found = true;
				i++;
				break;
			}
		if (!found) {
			kprintf("  %s: missing step %d (%s):\n", what, s,
				wfw_name(k[s]));
			wfw_dump(from);
			T_ASSERT(found);
		}
	}
}

void mt7925t_connect(void)
{
	static struct cs_dev d;
	/* the AP's station record, the channel request of mgd_prepare_tx,
	 * at the association the BSS connected and the station associated,
	 * the EDCA set of BSS_CHANGED_QOS, the keys; at the disconnection
	 * the station removed and the BSS disconnected */
	static const u8 ck[] = { W_STA, W_ROC, W_BSS, W_STA, W_EDCA, W_KEY, W_KEY };
	static const int ca[] = { CONN_STATE_PORT_SECURE, -1, 1,
				  CONN_STATE_PORT_SECURE, 4, 1, 1 };
	static const u8 dk[] = { W_STA, W_BSS };
	static const int da[] = { CONN_STATE_DISCONNECT, 0 };
	/* and WPA3-Personal last: SAE, MFP, the integrity group key */
	struct cs_ap *aps[4] = { &cs_ap24, &cs_ap5, &cs_ap24, &cs_ap5 };

	need_dev();
	own_fake_mcu();
	settle();
	memset(&g_wfw, 0, sizeof(g_wfw));
	g_wfw.on = true;
	mt76t_cmd_hook = wfw_cmd;
	memset(&d, 0, sizeof(d));
	d.name = "mt7925";
	d.hw = g_dev->mt76.hw;
	d.ndev = g_ndev;
	d.scan_done = wfw_scan_done;
	d.fw_errors = wfw_errors;
	d.netif_count = mt76t_netif_count;
	cs_attach(&d);
	T_ASSERT(cs_can_sae());
	for (int a = 0; a < 4; a++) {
		int from = g_wfw.n, mid = from;

		if (a == 3) {
			/* the protected deauthentication still queued (the
			 * worker parked) when the keys go */
			d.ctx = &g_dev->mt76;
			d.tx_hold = mt76t_tx_hold;
			cs_connection_sae(aps[a]);
			d.tx_hold = NULL;
		} else {
			cs_connection(aps[a]);
		}
		kprintf("  mt7925: firmware commands:\n");
		wfw_dump(from);
		wfw_expect(from, ck, ca, ARRAY_SIZE(ck), "connection");
		for (int i = g_wfw.n - 1; i >= from; i--)
			if (g_wfw.log[i].kind == W_KEY && g_wfw.log[i].a) {
				mid = i;
				break;
			}
		wfw_expect(mid, dk, da, ARRAY_SIZE(dk), "disconnection");
		if (a == 3) {
			/* the integrity group key after the group key */
			static const u8 bk[] = { W_KEY, W_KEY, W_BIP };
			static const int ba[] = { 1, 1, 1 };

			wfw_expect(from, bk, ba, ARRAY_SIZE(bk), "SAE connection");
		}
		T_EQ(g_wfw.errors, 0);
	}
	cs_detach();
	mt76t_cmd_hook = NULL;
	g_wfw.on = false;
	settle();
}

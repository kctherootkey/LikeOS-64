/* Host test of the MediaTek drivers: mt7921e (MT7921, MT7922, MT7920,
 * MT7902) and the connac2 firmware loaders (host/test-wifi.sh mt76).
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "mt7921/mt7921.h"
#include "mt7921/mcu.h"
#include "mt76_connac2_mac.h"
#include "mt76_test.h"

int wl_init_mt7921_pci_driver(void);

/* ===========================================================================
 * PCI table -> firmware names
 * ======================================================================== */

static u16 chip_of_wm(const char *wm)
{
	if (!strcmp(wm, MT7921_FIRMWARE_WM))
		return 0x7961;
	if (!strcmp(wm, MT7920_FIRMWARE_WM))
		return 0x7920;
	if (!strcmp(wm, MT7922_FIRMWARE_WM))
		return 0x7922;
	if (!strcmp(wm, MT7902_FIRMWARE_WM))
		return 0x7902;
	return 0;
}

void mt7921t_tables(void)
{
	const struct wl_pci_driver *drv =
		mt76t_pci_driver(wl_init_mt7921_pci_driver);
	struct mt792x_dev *fake = kzalloc(sizeof(*fake), GFP_KERNEL);
	const struct pci_device_id *id;
	int n = 0;

	T_ASSERT(fake && drv->id_table);
	for (id = drv->id_table; id->vendor; id++) {
		const char *wm = (const char *)id->driver_data;
		u16 chip;
		unsigned long len;
		void *d;

		T_ASSERT(wm);
		chip = chip_of_wm(wm);
		T_ASSERT(chip);
		fake->mt76.rev = (u32)chip << 16;
		/* the names the loader asks for on such a chip */
		T_ASSERT(!strcmp(mt792x_ram_name(fake), wm));
		T_ASSERT(mt76t_fw_listed(mt792x_ram_name(fake)));
		T_ASSERT(mt76t_fw_listed(mt792x_patch_name(fake)));
		d = mt76t_fw_read(mt792x_ram_name(fake), &len);
		T_ASSERT(d && len > 64);
		mt76t_fw_free(d);
		d = mt76t_fw_read(mt792x_patch_name(fake), &len);
		T_ASSERT(d && len > 64);
		mt76t_fw_free(d);
		n++;
	}
	T_EQ(n, 7);
	kfree(fake);
}

/* ===========================================================================
 * The fake device: the driver's own operations over the fake bus and MCU
 * ======================================================================== */

static int fh_ok(struct mt792x_dev *dev)
{
	return 0;
}

static int fh_mcu_init(struct mt792x_dev *dev)
{
	return mt7921_run_firmware(dev);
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
	.imask = MT_PCIE_MAC_INT_ENABLE,
	.pm = MT_PCIE_MAC_PM,
};

static const struct mt792x_irq_map g_irq_map = {
	.host_irq_enable = MT_WFDMA0_HOST_INT_ENA,
	.tx = {
		.all_complete_mask = MT_INT_TX_DONE_ALL,
		.mcu_complete_mask = MT_INT_TX_DONE_MCU,
	},
	.rx = {
		.all_complete_mask = MT_INT_RX_DONE_ALL,
		.data_complete_mask = MT_INT_RX_DONE_DATA,
		.wm_complete_mask = MT_INT_RX_DONE_WM,
		.wm2_complete_mask = MT_INT_RX_DONE_WM2,
	},
};

static const struct mt76_driver_ops g_drv = {
	.txwi_size = MT_TXD_SIZE + sizeof(struct mt76_connac_hw_txp),
	.drv_flags = MT_DRV_TXWI_NO_FREE | MT_DRV_HW_MGMT_TXQ |
		     MT_DRV_AMSDU_OFFLOAD,
	.survey_flags = SURVEY_INFO_TIME_TX | SURVEY_INFO_TIME_RX |
			SURVEY_INFO_TIME_BSS_RX,
	.token_size = MT7921_TOKEN_SIZE,
	.tx_prepare_skb = mt7921e_tx_prepare_skb,
	.tx_complete_skb = mt76_connac_tx_complete_skb,
	.rx_check = mt7921_rx_check,
	.rx_skb = mt7921_queue_rx_skb,
	.rx_poll_complete = mt792x_rx_poll_complete,
	.sta_add = mt7921_mac_sta_add,
	.sta_event = mt7921_mac_sta_event,
	.sta_remove = mt7921_mac_sta_remove,
	.update_survey = mt792x_update_channel,
	.set_channel = mt7921_set_channel,
};

/* The firmware: power-on state, then N9 ready once RAM code started. */
static unsigned int fw_rr(unsigned int addr, unsigned int val)
{
	if (addr == MT_CONN_ON_MISC)
		return mt76t_mcu.fw_start ? MT_TOP_MISC2_FW_N9_RDY :
					    MT_TOP_MISC2_FW_PWR_ON;
	return val;
}

static const u8 g_mac[ETH_ALEN] = { 0x00, 0x0c, 0x43, 0x79, 0x21, 0x01 };

/* The firmware's answers beyond the defaults. */
static void fw_answer(struct mt76_dev *mdev, int cmd, const u8 *req,
		      int req_len, u8 *p, int *len)
{
	if (cmd == MCU_CE_CMD(GET_NIC_CAPAB)) {
		/* two elements: the MAC address, the PHY (2 chains, 2.4 +
		 * 5 GHz) */
		u8 *t = p + 4;

		put_unaligned_le16(2, p);
		put_unaligned_le32(MT_NIC_CAP_MAC_ADDR, t);
		put_unaligned_le32(8, t + 4);
		memcpy(t + 8, g_mac, ETH_ALEN);
		t += 16;
		put_unaligned_le32(MT_NIC_CAP_PHY, t);
		put_unaligned_le32(12, t + 4);
		memset(t + 8, 0, 12);
		t[8 + 0] = 1; /* ht */
		t[8 + 1] = 1; /* vht */
		t[8 + 2] = 1; /* 5 GHz */
		t[8 + 4] = 2; /* nss */
		t[8 + 10] = 3; /* paths: 2.4 + 5 GHz */
		t[8 + 11] = 1; /* he */
		*len = (int)(t + 20 - p);
	} else if (cmd == MCU_EXT_QUERY(EFUSE_ACCESS)) {
		*len = (int)sizeof(struct mt7921_mcu_eeprom_info);
	}
}

/* responses (and events) through the driver's receive entry point */
static void deliver_rx(struct mt76_dev *mdev, struct sk_buff *skb)
{
	mt7921_queue_rx_skb(mdev, MT_RXQ_MCU, skb, NULL);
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
	dev_set_name(g_pdev, "mt7921t");
	g_pdev->coherent_dma_mask = DMA_BIT_MASK(32);
	ops = mt792x_get_mac80211_ops(g_pdev, &mt7921_ops, (void *)wm,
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
	mt76t_mcu_attach(mdev, mt7921_mcu_parse_response);
	mt76t_answer = fw_answer;
	mt76t_deliver = deliver_rx;
	mt76t_rxd_len = 36;
	mt76t_fill = mt76_connac2_mcu_fill_message;
	return dev;
}

/* The fake MCU, register file and event framing are one per harness:
 * this unit's again (after another chip's tests took them) */
static void own_fake_mcu(void)
{
	mt76t_answer = fw_answer;
	mt76t_deliver = deliver_rx;
	mt76t_rr_hook = fw_rr;
	mt76t_rxd_len = 36;
	mt76t_fill = mt76_connac2_mcu_fill_message;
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
}

/* ===========================================================================
 * Firmware: the real files, then mutated images
 * ======================================================================== */

static int g_fw_loaded;

/* Register the chip's RAM image and patch for request_firmware(). */
static void set_files(u16 chip, u8 **w, unsigned long *wl, u8 **p,
		      unsigned long *pl)
{
	struct mt792x_dev *fake = kzalloc(sizeof(*fake), GFP_KERNEL);

	T_ASSERT(fake);
	fake->mt76.rev = (u32)chip << 16;
	*w = mt76t_fw_read(mt792x_ram_name(fake), wl);
	*p = mt76t_fw_read(mt792x_patch_name(fake), pl);
	T_ASSERT(*w && *p);
	mt76t_fw_set(mt792x_ram_name(fake), *w, *wl);
	mt76t_fw_set(mt792x_patch_name(fake), *p, *pl);
	kfree(fake);
}

static void fw_one(u16 chip, const char *wm)
{
	struct mt792x_dev *dev;
	unsigned long wl = 0, pl = 0;
	u8 *w, *p;
	int ret;

	set_files(chip, &w, &wl, &p, &pl);
	dev = mk_dev(chip, wm);
	kprintf("mt76: %04x offload capabilities 0x%02x\n", chip,
		dev->fw_features);
	ret = mt7921_run_firmware(dev);
	T_EQ(ret, 0);
	T_ASSERT(test_bit(MT76_STATE_MCU_RUNNING, &dev->mphy.state));
	T_EQ(mt76t_mcu.sem_get, 1);
	T_EQ(mt76t_mcu.sem_rel, 1);
	T_EQ(mt76t_mcu.patch_finish, 1);
	T_EQ(mt76t_mcu.fw_start, 1);
	T_EQ(mt76t_mcu.dl_mismatch, 0);
	T_EQ(mt76t_mcu.bad_frames, 0);
	T_ASSERT(mt76t_mcu.dl_requests >= 2);
	T_EQ(mt76t_mcu.scatter_bytes, mt76t_mcu.dl_announced);
	/* every region but the non-downloaded ones went out */
	T_ASSERT(mt76t_mcu.scatter_bytes > pl / 2);
	/* the capabilities the firmware reported */
	T_ASSERT(ether_addr_equal(dev->mphy.macaddr, g_mac));
	T_EQ(dev->mphy.antenna_mask, 3);
	T_ASSERT(dev->mphy.cap.has_2ghz && dev->mphy.cap.has_5ghz);
	T_ASSERT(dev->mt76.hw->wiphy->fw_version[0]);
	kprintf("mt76: %04x %s: patch %lu B, RAM %lu B, %llu B in %d chunks, "
		"fw %s\n", chip, wm, pl, wl, mt76t_mcu.scatter_bytes,
		mt76t_mcu.scatter_chunks, dev->mt76.hw->wiphy->fw_version);
	mt76t_fw_set(mt792x_ram_name(dev), NULL, 0);
	mt76t_fw_set(mt792x_patch_name(dev), NULL, 0);
	mt76t_fw_free(w);
	mt76t_fw_free(p);
	rm_dev(dev);
	g_fw_loaded++;
}

void mt7921t_fw_real(void)
{
	g_fw_loaded = 0;
	fw_one(0x7961, MT7921_FIRMWARE_WM);
	fw_one(0x7920, MT7920_FIRMWARE_WM);
	fw_one(0x7922, MT7922_FIRMWARE_WM);
	fw_one(0x7902, MT7902_FIRMWARE_WM);
	T_EQ(g_fw_loaded, 4);
}

/* A small image of the patch format: header, sections, data. */
static int mk_patch(u8 *b, int cap)
{
	struct mt76_connac2_patch_hdr *h = (void *)b;
	int n = 1 + (int)(mt76t_rand() % 3), off, i;

	off = (int)sizeof(*h) + n * (int)sizeof(struct mt76_connac2_patch_sec);
	if (off + n * 256 > cap)
		return 0;
	memset(b, 0, (size_t)off);
	memcpy(h->build_date, "20261124000000", 14);
	h->desc.n_region = cpu_to_be32((u32)n);
	for (i = 0; i < n; i++) {
		struct mt76_connac2_patch_sec *s =
			(void *)(b + sizeof(*h) + (size_t)i * sizeof(*s));
		u32 len = 16 + mt76t_rand() % 240;

		s->type = cpu_to_be32(PATCH_SEC_TYPE_INFO);
		s->offs = cpu_to_be32((u32)off);
		s->info.addr = cpu_to_be32(0x200000 + (u32)i * 0x1000);
		s->info.len = cpu_to_be32(len);
		s->info.sec_key_idx = cpu_to_be32(PATCH_SEC_NOT_SUPPORT);
		for (u32 k = 0; k < len; k++)
			b[off + (int)k] = (u8)mt76t_rand();
		off += (int)len;
	}
	return off;
}

/* A small RAM image: data regions, release info, region table, trailer. */
static int mk_ram(u8 *b, int cap)
{
	int n = 1 + (int)(mt76t_rand() % 3), off = 0, i;
	u32 lens[3];
	struct mt76_connac2_fw_trailer *t;

	for (i = 0; i < n; i++) {
		lens[i] = 16 + mt76t_rand() % 240;
		if (off + (int)lens[i] > cap - 512)
			return 0;
		for (u32 k = 0; k < lens[i]; k++)
			b[off + (int)k] = (u8)mt76t_rand();
		off += (int)lens[i];
	}
	/* release info: 16 bytes, then a header + one feature tag */
	memset(b + off, 0, 16 + 4 + 4 + 16);
	off += 16;
	put_unaligned_le16(4 + 16, b + off);
	off += 4;
	put_unaligned_le16(16, b + off);
	b[off + 3] = MT792x_FW_TAG_FEATURE;
	b[off + 4 + 1] = (u8)mt76t_rand();
	off += 4 + 16;
	for (i = 0; i < n; i++) {
		struct mt76_connac2_fw_region *r = (void *)(b + off);

		memset(r, 0, sizeof(*r));
		r->addr = cpu_to_le32(0x400000 + (u32)i * 0x10000);
		r->len = cpu_to_le32(lens[i]);
		off += (int)sizeof(*r);
	}
	t = (void *)(b + off);
	memset(t, 0, sizeof(*t));
	t->n_region = (u8)n;
	memcpy(t->fw_ver, "0000000000", 10);
	memcpy(t->build_date, "20261124000000", 14);
	off += (int)sizeof(*t);
	return off;
}

static void mutate(u8 *b, int len, int max)
{
	int k = 1 + (int)(mt76t_rand() % 8);

	while (k-- && len > 0) {
		int at = (int)(mt76t_rand() % (u32)len);

		switch (mt76t_rand() % 4) {
		case 0:
			b[at] ^= (u8)(1u << (mt76t_rand() % 8));
			break;
		case 1:
			b[at] = (u8)mt76t_rand();
			break;
		case 2: /* a header or trailer field */
			if (len >= 4)
				put_unaligned_le32(mt76t_rand(),
						   b + (mt76t_rand() % 2 ?
						   (int)(mt76t_rand() % 64) % (len - 3) :
						   len - 4 - (int)(mt76t_rand() % 32) % (len - 3)));
			break;
		default:
			b[at] = (u8)(mt76t_rand() % 2 ? 0xff : 0);
			break;
		}
	}
	(void)max;
}

void mt7921t_fw_fuzz(void)
{
	static u8 pbuf[4096], rbuf[4096];
	int iters = mt76t_iters(50000), i, ok = 0;
	struct mt792x_dev *dev = mk_dev(0x7961, MT7921_FIRMWARE_WM);
	const char *pn = mt792x_patch_name(dev), *rn = mt792x_ram_name(dev);

	for (i = 0; i < iters; i++) {
		int pl = mk_patch(pbuf, sizeof(pbuf));
		int rl = mk_ram(rbuf, sizeof(rbuf));
		int ret;
		u8 features;
		struct ieee80211_ops *ops;

		T_ASSERT(pl > 0 && rl > 0);
		if (i % 3 != 2)
			mutate(pbuf, pl, sizeof(pbuf));
		if (i % 3 != 1)
			mutate(rbuf, rl, sizeof(rbuf));
		/* truncation now and then */
		if (mt76t_rand() % 8 == 0)
			pl = (int)(mt76t_rand() % (u32)pl);
		if (mt76t_rand() % 8 == 0)
			rl = (int)(mt76t_rand() % (u32)rl);
		mt76t_fw_set(pn, pbuf, (unsigned long)pl);
		mt76t_fw_set(rn, rbuf, (unsigned long)rl);
		mt76t_mcu_reset_stats();
		clear_bit(MT76_STATE_MCU_RUNNING, &dev->mphy.state);
		ret = mt76t_connac2_load(&dev->mt76, pn, rn, NULL);
		T_EQ(mt76t_mcu.dl_mismatch, 0);
		T_EQ(mt76t_mcu.bad_frames, 0);
		T_EQ(mt76t_mcu.sem_get, mt76t_mcu.sem_rel);
		if (!ret)
			ok++;
		/* the offload capability parser at probe time */
		ops = mt792x_get_mac80211_ops(g_pdev, &mt7921_ops, (void *)rn,
					      &features);
		T_ASSERT(ops);
		devm_kfree(g_pdev, ops);
	}
	kprintf("mt76: mt7921 firmware fuzz: %d images, %d loaded\n", iters,
		ok);
	T_ASSERT(ok > 0 && ok < iters);
	mt76t_fw_set(pn, NULL, 0);
	mt76t_fw_set(rn, NULL, 0);
	rm_dev(dev);
}

/* ===========================================================================
 * Glue: the driver's own bring-up, interface up, a scan through nl80211
 * ======================================================================== */

static struct mt792x_dev *g_dev; /* registered, kept for the rx/mcu groups */
static net_device_t *g_ndev;
static const u8 g_ap[ETH_ALEN] = { 0x02, 0x00, 0x00, 0x00, 0x79, 0xaa };

static int rxd_frame(u8 *b, int ch, const u8 *frame, int flen)
{
	__le32 *rxd = (__le32 *)b;

	memset(b, 0, 24);
	rxd[0] = cpu_to_le32(FIELD_PREP(MT_RXD0_PKT_TYPE, PKT_TYPE_NORMAL) |
			     (u32)(24 + flen));
	rxd[3] = cpu_to_le32(FIELD_PREP(MT_RXD3_NORMAL_CH_FREQ, (u32)ch));
	memcpy(b + 24, frame, (size_t)flen);
	return 24 + flen;
}

static int beacon(u8 *f)
{
	static const u8 rates[] = { 0x82, 0x84, 0x8b, 0x96, 0x0c, 0x12, 0x18,
				    0x24 };
	u8 *p = f;

	memset(f, 0, 36);
	f[0] = 0x80; /* beacon */
	memset(f + 4, 0xff, ETH_ALEN);
	memcpy(f + 10, g_ap, ETH_ALEN);
	memcpy(f + 16, g_ap, ETH_ALEN);
	put_unaligned_le16(100, f + 32); /* interval */
	put_unaligned_le16(0x0401, f + 34); /* ESS, short slot */
	p = f + 36;
	*p++ = WLAN_EID_SSID;
	*p++ = 9;
	memcpy(p, "mt76-test", 9);
	p += 9;
	*p++ = WLAN_EID_SUPP_RATES;
	*p++ = sizeof(rates);
	memcpy(p, rates, sizeof(rates));
	p += sizeof(rates);
	*p++ = WLAN_EID_DS_PARAMS;
	*p++ = 1;
	*p++ = 6;
	return (int)(p - f);
}

static void rx_main(const u8 *b, int len)
{
	struct sk_buff *skb = mt76t_rx_buffer(b, len);

	*(u32 *)skb->cb = 0;
	local_bh_disable();
	mt7921_queue_rx_skb(&g_dev->mt76, MT_RXQ_MAIN, skb, NULL);
	mt76_rx_poll_complete(&g_dev->mt76, MT_RXQ_MAIN, NULL);
	local_bh_enable();
}

static void mcu_event(u8 eid, u8 seq, u8 option, const void *payload, int plen)
{
	u8 b[2048];
	struct mt76_connac2_mcu_rxd *rxd = (void *)b;
	struct sk_buff *skb;

	memset(b, 0, sizeof(*rxd));
	rxd->rxd[0] = cpu_to_le32(FIELD_PREP(MT_RXD0_PKT_TYPE,
					     PKT_TYPE_RX_EVENT));
	rxd->eid = eid;
	rxd->seq = seq;
	rxd->option = option;
	rxd->len = cpu_to_le16((u16)(sizeof(*rxd) + (u32)plen - 24));
	if (plen)
		memcpy(b + sizeof(*rxd), payload, (size_t)plen);
	skb = mt76t_rx_buffer(b, (int)sizeof(*rxd) + plen);
	local_bh_disable();
	mt7921_queue_rx_skb(&g_dev->mt76, MT_RXQ_MCU, skb, NULL);
	local_bh_enable();
}

void mt7921t_glue(void)
{
	struct mt792x_dev *dev;
	unsigned long wl = 0, pl = 0;
	u8 *w, *p, frame[256], buf[512];
	struct mt76_connac_hw_scan_done done = { 0 };
	unsigned int freqs[1] = { 2437 };
	int t, len;

	set_files(0x7961, &w, &wl, &p, &pl);
	dev = mk_dev(0x7961, MT7921_FIRMWARE_WM);
	mt76t_fw_free(w);
	mt76t_fw_free(p);
	/* the driver's registration: firmware, capabilities, wiphy */
	T_EQ(mt7921_register_device(dev), 0);
	for (t = 0; t < 10000 && !dev->hw_init_done; t += 10)
		msleep(10);
	T_ASSERT(dev->hw_init_done);
	T_ASSERT(test_bit(MT76_STATE_MCU_RUNNING, &dev->mphy.state));
	T_EQ(mt76t_mcu.bad_frames, 0);
	T_ASSERT(dev->mt76.hw->wiphy->bands[NL80211_BAND_2GHZ]);
	T_ASSERT(dev->mt76.hw->wiphy->bands[NL80211_BAND_5GHZ]);
	g_ndev = mt76t_first_netdev(dev->mt76.hw);
	T_ASSERT(g_ndev && ether_addr_equal(g_ndev->dev_addr, g_mac));
	g_dev = dev;

	/* interface up: start + add_interface run their MCU commands */
	rtnl_lock();
	T_EQ(dev_change_flags(g_ndev, IFF_UP), 0);
	rtnl_unlock();
	T_ASSERT(test_bit(MT76_STATE_RUNNING, &dev->mphy.state));
	T_EQ(mt76t_mcu.bad_frames, 0);

	/* a scan from user space reaches the firmware */
	mt76t_nl_open();
	mt76t_mcu.scan_req = 0;
	T_EQ(mt76t_nl_scan(g_ndev->ifindex, freqs, 1), 0);
	T_EQ(mt76t_mcu.scan_req, 1);
	T_ASSERT(test_bit(MT76_HW_SCANNING, &dev->mphy.state));
	/* the access point's beacon arrives through the receive path */
	len = beacon(frame);
	len = rxd_frame(buf, 6, frame, len);
	rx_main(buf, len);
	/* the firmware reports the scan done */
	mcu_event(MCU_EVENT_SCAN_DONE, 0, 0, &done, sizeof(done));
	T_EQ(mt76t_nl_wait_scan_done(3000), 0);
	T_ASSERT(!test_bit(MT76_HW_SCANNING, &dev->mphy.state));
	T_EQ(mt76t_nl_count_bss(g_ndev->ifindex, g_ap), 1);
	T_EQ(mt76t_mcu.bad_frames, 0);
}

/* ===========================================================================
 * Hostile receive descriptors and MCU events
 * ======================================================================== */

/* A scan with a beacon and the done event: the device still works. */
static void scan_check(void)
{
	struct mt76_connac_hw_scan_done done = { 0 };
	unsigned int freqs[1] = { 2437 };
	u8 frame[256], buf[512];
	int len, ret;

	ret = mt76t_nl_scan(g_ndev->ifindex, freqs, 1);
	if (ret)
		kprintf("mt76: scan refused: %d (state %lx)\n", ret,
			g_dev->mphy.state);
	T_EQ(ret, 0);
	T_ASSERT(test_bit(MT76_HW_SCANNING, &g_dev->mphy.state));
	len = beacon(frame);
	len = rxd_frame(buf, 6, frame, len);
	rx_main(buf, len);
	mcu_event(MCU_EVENT_SCAN_DONE, 0, 0, &done, sizeof(done));
	ret = mt76t_nl_wait_scan_done(20000);
	if (ret)
		kprintf("mt76: no scan done: state %lx, scan events %u\n",
			g_dev->mphy.state,
			skb_queue_len(&g_dev->phy.scan_event_list));
	T_EQ(ret, 0);
	T_EQ(mt76t_nl_count_bss(g_ndev->ifindex, g_ap), 1);
}

static void need_dev(void)
{
	if (!g_dev)
		mt7921t_glue();
	T_ASSERT(g_dev);
}

static void settle(void)
{
	/* responses nobody waits for, coredump fragments */
	skb_queue_purge(&g_dev->mt76.mcu.res_q);
	cancel_delayed_work_sync(&g_dev->coredump.work);
	skb_queue_purge(&g_dev->coredump.msg_list);
	skb_queue_purge(&g_dev->phy.scan_event_list);
}

void mt7921t_rx_fuzz(void)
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
		__le32 *rxd = (__le32 *)b;
		u32 r;

		for (int k = 0; k < (int)sizeof(b); k += 4)
			put_unaligned_le32(mt76t_rand(), b + k);
		r = le32_to_cpu(rxd[0]) & ~MT_RXD0_PKT_TYPE & ~MT_RXD0_PKT_FLAG;
		r |= FIELD_PREP(MT_RXD0_PKT_TYPE,
				types[mt76t_rand() % sizeof(types)]);
		rxd[0] = cpu_to_le32(r);
		/* mostly the main band, a real channel, a plausible
		 * header so the frame gets far */
		if (mt76t_rand() % 4) {
			rxd[1] &= ~cpu_to_le32(MT_RXD1_NORMAL_BAND_IDX);
			rxd[3] = cpu_to_le32((le32_to_cpu(rxd[3]) &
					      ~MT_RXD3_NORMAL_CH_FREQ) |
					     FIELD_PREP(MT_RXD3_NORMAL_CH_FREQ,
							1 + mt76t_rand() % 165));
		}
		if (mt76t_rand() % 2 && len > 64) {
			int at = 24 + (int)(mt76t_rand() % 40);

			b[at] = (u8)(mt76t_rand() % 2 ? 0x80 : 0x88);
		}
		rx_main(b, len);
		if (i % 64 == 0)
			settle();
	}
	settle();
	warns = g_test_warnings - w0;
	g_test_warnings = w0;
	kprintf("mt76: mt7921 RX fuzz: %d descriptors, %d warnings\n", iters,
		warns);
	scan_check();
}

void mt7921t_mcu_fuzz(void)
{
	static const u8 eids[] = {
		MCU_EVENT_BSS_BEACON_LOSS, MCU_EVENT_SCHED_SCAN_DONE,
		MCU_EVENT_SCAN_DONE, MCU_EVENT_DBG_MSG, MCU_EVENT_LP_INFO,
		MCU_EVENT_TX_DONE, MCU_EVENT_RSSI_NOTIFY, 0x6, 0x01,
	};
	static const int cmds[] = {
		MCU_CMD(PATCH_SEM_CONTROL), MCU_CMD(PATCH_FINISH_REQ),
		MCU_EXT_CMD(THERMAL_CTRL), MCU_UNI_CMD(DEV_INFO_UPDATE),
		MCU_UNI_CMD(BSS_INFO_UPDATE), MCU_UNI_CMD(STA_REC_UPDATE),
		MCU_UNI_CMD(HIF_CTRL), MCU_UNI_CMD(OFFLOAD),
		MCU_UNI_CMD(SUSPEND), MCU_CE_QUERY(REG_READ),
		MCU_EXT_CMD(WF_RF_PIN_CTRL), MCU_CE_CMD(GET_NIC_CAPAB),
	};
	int iters = mt76t_iters(100000), i, w0, warns;
	u8 pl[2048];

	need_dev();
	w0 = g_test_warnings;
	for (i = 0; i < iters; i++) {
		int plen = (int)(mt76t_rand() % (2048 - 36));

		for (int k = 0; k < plen; k += 4)
			put_unaligned_le32(mt76t_rand(), pl + k);
		if (i % 2) {
			/* an event from the firmware */
			u8 opt = mt76t_rand() % 4 ? 0 :
					  MCU_UNI_CMD_UNSOLICITED_EVENT;
			u8 eid = opt ? MCU_UNI_EVENT_ROC :
				       eids[mt76t_rand() % sizeof(eids)];

			mcu_event(eid, (u8)(mt76t_rand() % 3 ? 0 :
					    mt76t_rand()), opt, pl, plen);
		} else {
			/* a response to a command, as the parser sees it */
			struct sk_buff *skb;
			u8 b[2048];

			memset(b, 0, 36);
			memcpy(b + 36, pl, (size_t)plen);
			b[29] = (u8)(mt76t_rand() % 16); /* seq */
			skb = mt76t_rx_buffer(b, 36 + plen);
			if (mt76t_rand() % 8 == 0)
				skb_trim(skb, mt76t_rand() % 40);
			mt7921_mcu_parse_response(&g_dev->mt76,
						  cmds[mt76t_rand() %
						       ARRAY_SIZE(cmds)],
						  skb, b[29]);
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
	kprintf("mt76: mt7921 MCU fuzz: %d events/responses, %d warnings\n",
		iters, warns);
	scan_check();
}

/* ===========================================================================
 * A connection end to end (conn_sim.c) with the firmware's validation
 * ======================================================================== */

#include "conn_sim.h"

/* What the firmware does with the commands of a connection: a client BSS
 * reported connected needs its BSSID, beacon interval and DTIM period; a
 * station record of the AP needs its address, rates (basic rate set of
 * the BSS, legacy rates of the station) and, once associated, the AID and
 * the BSS connected; a key needs a known station; EDCA sets need an AIFSN
 * of 1..15 and CWmin <= CWmax; a channel request needs its channel. */
enum { V_DEV = 1, V_BSS, V_BSS_HE, V_RLM, V_STA, V_KEY, V_EDCA, V_MU_EDCA,
       V_ROC, V_ROC_ABORT, V_BIP };

struct vrec {
	u8 kind;
	u8 a; /* BSS: connected; STA: conn_state; KEY: add; EDCA: qos */
	u16 b; /* STA/KEY: wlan index; STA: state + 1 (0: none) */
};

static struct {
	bool on;
	int errors;
	bool bss_conn[8];
	u8 bssid[8][ETH_ALEN];
	struct {
		bool known, has_ccmp;
		u8 state;
		u8 ccmp[16]; /* the CCMP key last installed (BIP pairs it) */
	} wcid[512];
	struct vrec log[2048];
	int n;
} g_mfw;

static void mfw_err(const char *fmt, ...) __printf(1, 2);
static void mfw_err(const char *fmt, ...)
{
	va_list ap;
	char b[200];

	va_start(ap, fmt);
	vsnprintf(b, sizeof(b), fmt, ap);
	va_end(ap);
	kprintf("  FAKE FIRMWARE ASSERT: %s\n", b);
	g_mfw.errors++;
}

static const char *mfw_name(u8 k);

static void mfw_log(u8 kind, u8 a, u16 b)
{
	if (cs_trace)
		kprintf("  [fw] %s a %u b %u\n", mfw_name(kind), a, b);
	if (g_mfw.n < (int)ARRAY_SIZE(g_mfw.log))
		g_mfw.log[g_mfw.n++] = (struct vrec){ kind, a, b };
}

static const char *mfw_name(u8 k)
{
	static const char *const n[] = { "?", "DEV_INFO", "BSS_INFO(basic)",
		"BSS_INFO(HE)", "BSS_INFO(RLM)", "STA_REC", "STA_REC(key)",
		"SET_EDCA_PARMS", "SET_MU_EDCA_PARMS", "ROC(acquire)",
		"ROC(abort)", "STA_REC(BIP key)" };

	return k < ARRAY_SIZE(n) ? n[k] : "?";
}

static void mfw_dump(int from)
{
	for (int i = from; i < g_mfw.n; i++)
		kprintf("    %3d %-18s a %u b %u\n", i, mfw_name(g_mfw.log[i].kind),
			g_mfw.log[i].a, g_mfw.log[i].b);
}

static void roc_grant(const u8 *req)
{
	u8 pl[4 + sizeof(struct mt7921_roc_grant_tlv)];
	struct mt7921_roc_grant_tlv *g = (void *)(pl + 4);

	memset(pl, 0, sizeof(pl));
	g->tag = cpu_to_le16(UNI_EVENT_ROC_GRANT);
	g->len = cpu_to_le16(sizeof(*g));
	g->bss_idx = req[8];
	g->tokenid = req[9];
	g->primarychannel = req[10];
	g->reqtype = req[19];
	g->max_interval = cpu_to_le32(get_unaligned_le32(req + 20));
	mcu_event(MCU_UNI_EVENT_ROC, 0, MCU_UNI_CMD_UNSOLICITED_EVENT, pl,
		  sizeof(pl));
}

static void mfw_bss(const u8 *req, int len)
{
	u8 idx = req[0];
	int off = 4;

	while (off + 4 <= len) {
		u16 tag = get_unaligned_le16(req + off);
		u16 tl = get_unaligned_le16(req + off + 2);
		const u8 *t = req + off;

		if (tl < 4 || off + tl > len) {
			mfw_err("BSS_INFO_UPDATE: broken TLV %u (len %u)", tag, tl);
			return;
		}
		if (tag == UNI_BSS_INFO_BASIC && tl >= sizeof(struct mt76_connac_bss_basic_tlv)) {
			const struct mt76_connac_bss_basic_tlv *b = (const void *)t;
			bool conn = !b->conn_state &&
				    le32_to_cpu(b->conn_type) == CONNECTION_INFRA_STA;

			if (conn) {
				if (is_zero_ether_addr(b->bssid))
					mfw_err("BSS %u connected without BSSID", idx);
				if (!le16_to_cpu(b->bcn_interval))
					mfw_err("BSS %u connected with beacon interval 0", idx);
				if (!b->dtim_period)
					mfw_err("BSS %u connected with DTIM period 0", idx);
				if (!b->active)
					mfw_err("BSS %u connected while inactive", idx);
			}
			/* the BSS's own station (group frames, group keys) */
			if (b->active &&
			    le16_to_cpu(b->bmc_tx_wlan_idx) < ARRAY_SIZE(g_mfw.wcid))
				g_mfw.wcid[le16_to_cpu(b->bmc_tx_wlan_idx)].known = true;
			if (idx < ARRAY_SIZE(g_mfw.bss_conn)) {
				g_mfw.bss_conn[idx] = conn;
				memcpy(g_mfw.bssid[idx], b->bssid, ETH_ALEN);
			}
			mfw_log(V_BSS, conn, idx);
		} else if (tag == UNI_BSS_INFO_RLM && tl >= 8) {
			if (!t[4] || !t[5])
				mfw_err("BSS %u: RLM without channel (%u/%u)", idx,
					t[4], t[5]);
			mfw_log(V_RLM, t[4], idx);
		} else if (tag == UNI_BSS_INFO_HE_BASIC) {
			mfw_log(V_BSS_HE, 0, idx);
		}
		off += tl;
	}
}

static void mfw_sta(const u8 *req, int len)
{
	const struct sta_req_hdr *h = (const void *)req;
	u16 w = h->wlan_idx_lo | (u16)h->wlan_idx_hi << 8;
	const struct sta_rec_basic *basic = NULL;
	int off = sizeof(*h), state = -1, key = -1, ntlv, sec_len = 0;
	bool bad_phy = false, bad_ra = false;
	const u8 *sec = NULL;

	if (len < (int)sizeof(*h) || w >= ARRAY_SIZE(g_mfw.wcid)) {
		mfw_err("STA_REC_UPDATE: wlan index %u", w);
		return;
	}
	/* the firmware walks tlv_num elements (a key element's length
	 * leaves out its unused second key, the buffer has it) */
	ntlv = le16_to_cpu(h->tlv_num);
	while (ntlv-- > 0 && off + 4 <= len) {
		u16 tag = get_unaligned_le16(req + off);
		u16 tl = get_unaligned_le16(req + off + 2);
		const u8 *t = req + off;

		if (tl < 4 || off + tl > len) {
			mfw_err("STA_REC_UPDATE: broken TLV %u (len %u)", tag, tl);
			return;
		}
		switch (tag) {
		case STA_REC_BASIC:
			basic = (const void *)t;
			break;
		case STA_REC_STATE:
			state = ((const struct sta_rec_state *)t)->state;
			break;
		case STA_REC_PHY:
			if (!le16_to_cpu(((const struct sta_rec_phy *)t)->basic_rate))
				bad_phy = true;
			break;
		case STA_REC_RA:
			if (!le16_to_cpu(((const struct sta_rec_ra_info *)t)->legacy))
				bad_ra = true;
			break;
		case STA_REC_KEY_V2:
			key = ((const struct sta_rec_sec *)t)->add;
			sec = t;
			sec_len = tl;
			break;
		}
		off += tl;
	}
	if (basic) {
		u32 type = le32_to_cpu(basic->conn_type);

		if (basic->conn_state == CONN_STATE_DISCONNECT) {
			g_mfw.wcid[w].known = false;
			g_mfw.wcid[w].has_ccmp = false;
		} else {
			if (is_zero_ether_addr(basic->peer_addr))
				mfw_err("station %u without address", w);
			if (type == CONNECTION_INFRA_AP && h->bss_idx < 8 &&
			    !is_zero_ether_addr(g_mfw.bssid[h->bss_idx]) &&
			    g_mfw.bss_conn[h->bss_idx] &&
			    !ether_addr_equal(basic->peer_addr, g_mfw.bssid[h->bss_idx]))
				mfw_err("AP station %u is not the BSS's BSSID", w);
			g_mfw.wcid[w].known = true;
		}
		if (state >= MT76_STA_INFO_STATE_ASSOC && type == CONNECTION_INFRA_AP) {
			if (!le16_to_cpu(basic->aid))
				mfw_err("AP station %u associated with AID 0", w);
			if (h->bss_idx >= 8 || !g_mfw.bss_conn[h->bss_idx])
				mfw_err("AP station %u associated, its BSS not connected", w);
		}
		mfw_log(V_STA, basic->conn_state, (u16)(w | (state + 1) << 12));
	}
	if (bad_phy)
		mfw_err("station %u: basic rate set 0", w);
	if (bad_ra)
		mfw_err("station %u: no legacy rates", w);
	if (state >= 0)
		g_mfw.wcid[w].state = (u8)state;
	if (key >= 0) {
		/* the field carries the driver's set_key command: 0 installs
		 * a key, 1 removes one */
		bool install = key == SET_KEY;

		if (install && !g_mfw.wcid[w].known)
			mfw_err("key for unknown station %u", w);
		mfw_log(V_KEY, install, w);
		if (install) {
			char why[120];
			int r = mt76t_check_sec(sec, sec_len, g_mfw.wcid[w].ccmp,
						&g_mfw.wcid[w].has_ccmp, why,
						sizeof(why));

			if (r < 0)
				mfw_err("station %u: %s", w, why);
			else if (r)
				mfw_log(V_BIP, 1, w);
		}
	}
}

static void mfw_edca(const u8 *req, int len, bool mu)
{
	if (mu) {
		mfw_log(V_MU_EDCA, req[5], req[4]);
		return;
	}
	/* four 10-byte sets (cw_min, cw_max, txop, aifs, guard, acm),
	 * bss_idx, qos, wmm_idx */
	if (len < 4 * 10 + 4) {
		mfw_err("SET_EDCA_PARMS: %d bytes", len);
		return;
	}
	for (int i = 0; i < 4; i++) {
		const u8 *e = req + i * 10;
		u16 cmin = get_unaligned_le16(e), cmax = get_unaligned_le16(e + 2);
		u16 aifs = get_unaligned_le16(e + 6);

		if (!aifs || aifs > 15 || !cmin || !cmax || cmin > cmax)
			mfw_err("SET_EDCA_PARMS: AC %d invalid (cw %u/%u aifs %u)",
				i, cmin, cmax, aifs);
	}
	mfw_log(V_EDCA, req[41], req[40]);
}

static void mfw_cmd(struct mt76_dev *mdev, int cmd, const u8 *req, int len)
{
	(void)mdev;
	if (!g_mfw.on)
		return;
	if (cmd == MCU_UNI_CMD(DEV_INFO_UPDATE)) {
		mfw_log(V_DEV, len > 8 ? req[8] : 0, req[0]);
	} else if (cmd == MCU_UNI_CMD(BSS_INFO_UPDATE)) {
		mfw_bss(req, len);
	} else if (cmd == MCU_UNI_CMD(STA_REC_UPDATE)) {
		mfw_sta(req, len);
	} else if (cmd == MCU_CE_CMD(SET_EDCA_PARMS)) {
		mfw_edca(req, len, false);
	} else if (cmd == MCU_CE_CMD(SET_MU_EDCA_PARMS)) {
		mfw_edca(req, len, true);
	} else if (cmd == MCU_UNI_CMD(ROC) && len >= 12) {
		if (get_unaligned_le16(req + 4) == UNI_ROC_ACQUIRE && len >= 24) {
			if (!req[10])
				mfw_err("ROC without channel");
			mfw_log(V_ROC, req[10], req[8]);
			roc_grant(req);
		} else {
			mfw_log(V_ROC_ABORT, 0, req[8]);
		}
	}
}

static int mfw_errors(void *ctx)
{
	(void)ctx;
	return g_mfw.errors;
}

static void mfw_scan_done(void *ctx)
{
	struct mt76_connac_hw_scan_done done = { 0 };

	(void)ctx;
	mcu_event(MCU_EVENT_SCAN_DONE, 0, 0, &done, sizeof(done));
}

/* The steps must appear in this order (other commands between them). */
struct vstep {
	u8 kind;
	int a; /* -1: any */
	int state; /* STA: state + 1, -1 any */
	const char *what;
};

static void mfw_expect(int from, const struct vstep *s, int n)
{
	int i = from;

	for (int k = 0; k < n; k++) {
		bool found = false;

		for (; i < g_mfw.n; i++) {
			const struct vrec *r = &g_mfw.log[i];

			if (r->kind != s[k].kind)
				continue;
			if (s[k].a >= 0 && r->a != s[k].a)
				continue;
			if (s[k].state >= 0 && (r->b >> 12) != s[k].state)
				continue;
			found = true;
			i++;
			break;
		}
		if (!found) {
			kprintf("  missing step %d (%s) in the firmware commands:\n",
				k, s[k].what);
			mfw_dump(from);
			T_ASSERT(found);
		}
	}
}

static void mt7921_connection(struct cs_ap *ap, bool sae)
{
	/* the commands the original stack makes the driver send: the AP's
	 * station record (NONE) at its insertion, the channel request of
	 * mgd_prepare_tx, at the association the BSS connected, the AP
	 * station associated, the EDCA set of BSS_CHANGED_QOS, the keys,
	 * the channel released once authorized */
	static const struct vstep conn[] = {
		{ V_STA, CONN_STATE_PORT_SECURE, MT76_STA_INFO_STATE_NONE + 1,
		  "AP station record (NONE)" },
		{ V_ROC, -1, -1, "channel request (mgd_prepare_tx)" },
		{ V_BSS, 1, -1, "BSS connected" },
		{ V_STA, CONN_STATE_PORT_SECURE, MT76_STA_INFO_STATE_ASSOC + 1,
		  "AP station associated" },
		{ V_EDCA, 1, -1, "EDCA parameters with QoS" },
		{ V_KEY, 1, -1, "pairwise key" },
		{ V_KEY, 1, -1, "group key" },
		{ V_ROC_ABORT, -1, -1, "channel released (authorized)" },
	};
	static const struct vstep disc[] = {
		{ V_ROC, -1, -1, "channel request (deauthentication)" },
		{ V_STA, CONN_STATE_DISCONNECT, -1, "AP station removed" },
		{ V_BSS, 0, -1, "BSS disconnected" },
	};
	int from;

	if (!cs_can_use(ap))
		return;
	from = g_mfw.n;
	if (sae)
		cs_connection_sae(ap);
	else
		cs_connection(ap);
	kprintf("  mt7921: firmware commands of the connection:\n");
	mfw_dump(from);
	mfw_expect(from, conn, ARRAY_SIZE(conn));
	/* the disconnection: after the last key */
	for (int i = g_mfw.n - 1; i >= from; i--)
		if (g_mfw.log[i].kind == V_KEY && g_mfw.log[i].a) {
			mfw_expect(i, disc, ARRAY_SIZE(disc));
			break;
		}
	if (ap->five_ghz)
		mfw_expect(from, (const struct vstep[]){
				   { V_BSS_HE, -1, -1, "BSS HE parameters" },
				   { V_MU_EDCA, -1, -1, "MU EDCA parameters" } },
			   2);
	if (sae)
		mfw_expect(from, (const struct vstep[]){
				   { V_KEY, 1, -1, "pairwise key" },
				   { V_KEY, 1, -1, "group key" },
				   { V_BIP, 1, -1, "integrity group key (BIP)" } },
			   3);
	T_EQ(g_mfw.errors, 0);
}

/* One chip of the driver: the registered MT7921 of the glue test, or a
 * second device (MT7922) registered here. */
static void mt7921_connect_dev(struct mt792x_dev *dev, net_device_t *nd,
			       const char *name)
{
	static struct cs_dev d;

	memset(&g_mfw, 0, sizeof(g_mfw));
	g_mfw.on = true;
	mt76t_cmd_hook = mfw_cmd;
	memset(&d, 0, sizeof(d));
	d.name = name;
	d.hw = dev->mt76.hw;
	d.ndev = nd;
	d.scan_done = mfw_scan_done;
	d.fw_errors = mfw_errors;
	d.netif_count = mt76t_netif_count;
	cs_attach(&d);
	mt7921_connection(&cs_ap24, false);
	mt7921_connection(&cs_ap5, false);
	/* and again: a reconnection after the disconnection */
	mt7921_connection(&cs_ap24, false);
	/* WPA3-Personal: SAE, MFP, the integrity group key */
	T_ASSERT(cs_can_sae());
	/* the protected deauthentication still queued (the worker parked)
	 * when the keys go */
	d.ctx = &dev->mt76;
	d.tx_hold = mt76t_tx_hold;
	mt7921_connection(&cs_ap5, true);
	d.tx_hold = NULL;
	cs_detach();
	mt76t_cmd_hook = NULL;
	g_mfw.on = false;
}

void mt7921t_connect(void)
{
	struct mt792x_dev *dev7961, *dev7922;
	net_device_t *nd7961, *nd7922;
	unsigned long wl = 0, pl = 0;
	u8 *w, *p;
	int t;

	need_dev();
	own_fake_mcu();
	dev7961 = g_dev;
	nd7961 = g_ndev;
	mt7921_connect_dev(dev7961, nd7961, "mt7921 (MT7961)");
	settle();
	/* the MT7922 on the same driver (its own firmware) */
	set_files(0x7922, &w, &wl, &p, &pl);
	dev7922 = mk_dev(0x7922, MT7922_FIRMWARE_WM);
	mt76t_fw_free(w);
	mt76t_fw_free(p);
	T_EQ(mt7921_register_device(dev7922), 0);
	for (t = 0; t < 10000 && !dev7922->hw_init_done; t += 10)
		msleep(10);
	T_ASSERT(dev7922->hw_init_done);
	nd7922 = mt76t_first_netdev(dev7922->mt76.hw);
	T_ASSERT(nd7922);
	/* (the event helpers deliver to g_dev) */
	g_dev = dev7922;
	g_ndev = nd7922;
	mt7921_connect_dev(dev7922, nd7922, "mt7921 (MT7922)");
	settle();
	rtnl_lock();
	T_EQ(dev_change_flags(nd7922, 0), 0);
	rtnl_unlock();
	g_dev = dev7961;
	g_ndev = nd7961;
}

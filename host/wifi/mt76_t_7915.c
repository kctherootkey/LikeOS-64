/* Host test of the MediaTek drivers: mt7915e (MT7915, MT7916) -- the PCI
 * tables, firmware names and the firmware download (host/test-wifi.sh
 * mt76).
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "mt7915/mt7915.h"
#include "mt7915/mac.h"
#include "mt7915/mcu.h"
#include "mt7915/eeprom.h"
#include "mt76_test.h"

int wl_init_mt7915_init(void);
extern struct wl_pci_driver mt7915_pci_driver, mt7915_hif_driver;

/* The names mt7915/mcu.c builds (fw_name(dev, ...), one radio chip). */
static void names(u16 chip, const char **patch, const char **wm,
		  const char **wa, const char **eeprom, int *eeprom_size)
{
	if (chip == 0x7915) {
		*patch = MT7915_ROM_PATCH;
		*wm = MT7915_FIRMWARE_WM;
		*wa = MT7915_FIRMWARE_WA;
		*eeprom = MT7915_EEPROM_DEFAULT;
		*eeprom_size = MT7915_EEPROM_SIZE;
	} else {
		*patch = MT7916_ROM_PATCH;
		*wm = MT7916_FIRMWARE_WM;
		*wa = MT7916_FIRMWARE_WA;
		*eeprom = MT7916_EEPROM_DEFAULT;
		*eeprom_size = MT7916_EEPROM_SIZE;
	}
}

void mt7915t_tables(void)
{
	const struct pci_device_id *id;
	const char *p, *wm, *wa, *ee;
	int n = 0, es;
	unsigned long len;
	void *d;

	T_EQ(wl_init_mt7915_init(), 0);
	/* the main function of each chip, and its second PCIe function */
	for (id = mt7915_pci_driver.id_table; id->vendor; id++) {
		names(id->device == 0x7915 ? 0x7915 : 0x7916, &p, &wm, &wa,
		      &ee, &es);
		T_ASSERT(mt76t_fw_listed(p) && mt76t_fw_listed(wm) &&
			 mt76t_fw_listed(wa) && mt76t_fw_listed(ee));
		d = mt76t_fw_read(ee, &len);
		/* a default EEPROM image covers the chip's EEPROM */
		T_ASSERT(d && len > 0);
		mt76t_fw_free(d);
		n++;
	}
	T_EQ(n, 2);
	n = 0;
	for (id = mt7915_hif_driver.id_table; id->vendor; id++)
		n++;
	T_EQ(n, 2);
	T_ASSERT(mt76t_fw_listed(MT7915_EEPROM_DEFAULT_DBDC));
}

static void fw_one(u16 chip)
{
	struct mt76_dev *dev = mt76t_bare_dev(sizeof(struct mt7915_dev),
					      (u32)chip << 16);
	const char *p, *wm, *wa, *ee;
	unsigned long pl, wml, wal;
	u8 *pd, *wmd, *wad;
	int es;

	names(chip, &p, &wm, &wa, &ee, &es);
	pd = mt76t_fw_read(p, &pl);
	wmd = mt76t_fw_read(wm, &wml);
	wad = mt76t_fw_read(wa, &wal);
	T_ASSERT(pd && wmd && wad);
	mt76t_fw_set(p, pd, pl);
	mt76t_fw_set(wm, wmd, wml);
	mt76t_fw_set(wa, wad, wal);
	mt76t_mcu_reset_stats();
	mt76t_mcu_attach(dev, mt76t_parse_simple);
	T_EQ(mt76t_connac2_load(dev, p, wm, wa), 0);
	T_EQ(mt76t_mcu.sem_get, 1);
	T_EQ(mt76t_mcu.sem_rel, 1);
	T_EQ(mt76t_mcu.patch_finish, 1);
	T_EQ(mt76t_mcu.fw_start, 2); /* WM and WA */
	T_EQ(mt76t_mcu.dl_mismatch, 0);
	T_EQ(mt76t_mcu.bad_frames, 0);
	T_EQ(mt76t_mcu.scatter_bytes, mt76t_mcu.dl_announced);
	kprintf("mt76: %04x: patch %lu B, WM %lu B, WA %lu B, %llu B in %d "
		"chunks, fw %s\n", chip, pl, wml, wal,
		mt76t_mcu.scatter_bytes, mt76t_mcu.scatter_chunks,
		dev->hw->wiphy->fw_version);
	mt76t_fw_set(p, NULL, 0);
	mt76t_fw_set(wm, NULL, 0);
	mt76t_fw_set(wa, NULL, 0);
	mt76t_fw_free(pd);
	mt76t_fw_free(wmd);
	mt76t_fw_free(wad);
	mt76t_bare_free(dev);
}

void mt7915t_fw_real(void)
{
	fw_one(0x7915);
	fw_one(0x7916);
}

/* ===========================================================================
 * Hostile receive descriptors and MCU events (MT7915, MT7916): the
 * driver's own MMIO set-up over a memory-backed register window, the
 * capabilities from the chip's default EEPROM, the radio registered with
 * net80211 (no firmware: the receive path needs none)
 * ======================================================================== */

/* The chip's post-registration work (mt7915_init_work: firmware tables)
 * is not part of this test; start() flushes it. */
static void no_init_work(struct work_struct *work)
{
	(void)work;
}

static struct mt7915_dev *mk_rx_dev(u16 chip, struct device **pdevp,
				    void **memp)
{
	struct device *pdev = kzalloc(sizeof(*pdev), GFP_KERNEL);
	const char *p, *wm, *wa, *ee;
	struct mt7915_dev *dev;
	struct mt76_dev *mdev;
	struct net_device *ndev;
	unsigned long len;
	void *mem, *d;
	int es;

	T_ASSERT(pdev);
	device_initialize(pdev);
	dev_set_name(pdev, "mt7915t");
	pdev->coherent_dma_mask = DMA_BIT_MASK(32);
	/* BAR0 of the chips: 1 MB, the remap windows inside */
	mem = kzalloc(2 << 20, GFP_KERNEL);
	T_ASSERT(mem);
	dev = mt7915_mmio_probe(pdev, mem, chip == 0x7915 ? 0x7915 : 0x7906);
	T_ASSERT(!IS_ERR(dev));
	mdev = &dev->mt76;
	mdev->queue_ops = &mt76t_fake_qops;
	mt76t_fake_queues(mdev);
	mt76t_mcu_reset_stats();
	mt76t_mcu_attach(mdev, mt76t_parse_simple);
	dev->phy.dev = dev;
	dev->phy.mt76 = &mdev->phy;
	mdev->phy.priv = &dev->phy;
	/* what mt7915_register_device and mt7915_init_wiphy set up before
	 * the firmware is needed */
	INIT_WORK(&dev->init_work, no_init_work);
	INIT_WORK(&dev->rc_work, mt7915_mac_sta_rc_work);
	INIT_DELAYED_WORK(&dev->mphy.mac_work, mt7915_mac_work);
	INIT_LIST_HEAD(&dev->sta_rc_list);
	INIT_LIST_HEAD(&dev->twt_list);
	init_waitqueue_head(&dev->reset_wait);
	INIT_WORK(&dev->reset_work, mt7915_mac_reset_work);
	INIT_WORK(&dev->dump_work, mt7915_mac_dump_work);
	mutex_init(&dev->dump_mutex);
	mdev->hw->queues = 4;
	mdev->hw->sta_data_size = sizeof(struct mt7915_sta);
	mdev->hw->vif_data_size = sizeof(struct mt7915_vif);
	ieee80211_hw_set(mdev->hw, HAS_RATE_CONTROL);
	ieee80211_hw_set(mdev->hw, SUPPORTS_TX_ENCAP_OFFLOAD);
	ieee80211_hw_set(mdev->hw, SUPPORTS_RX_DECAP_OFFLOAD);
	dev->phy.slottime = 9;

	/* the capabilities as the default EEPROM image gives them */
	names(chip, &p, &wm, &wa, &ee, &es);
	d = mt76t_fw_read(ee, &len);
	T_ASSERT(d && len >= (unsigned long)es);
	T_ASSERT(mt76_eeprom_init(mdev, es) >= 0);
	memcpy(mdev->eeprom.data, d, (size_t)es);
	mt76t_fw_free(d);
	mt7915_eeprom_parse_hw_cap(dev, &dev->phy);
	memcpy(mdev->phy.macaddr, mdev->eeprom.data + MT_EE_MAC_ADDR, ETH_ALEN);
	if (!is_valid_ether_addr(mdev->phy.macaddr))
		eth_random_addr(mdev->phy.macaddr);
	T_ASSERT(mdev->phy.cap.has_2ghz || mdev->phy.cap.has_5ghz);
	T_EQ(mt76_register_device(mdev, true, mt76_rates,
				  ARRAY_SIZE(mt76_rates)), 0);
	T_ASSERT(mdev->phy.chandef.chan);
	/* interface up: the driver's start (MCU commands to the fake
	 * MCU) sets the radio running */
	ndev = mt76t_first_netdev(mdev->hw);
	T_ASSERT(ndev);
	rtnl_lock();
	T_EQ(dev_change_flags(ndev, IFF_UP), 0);
	rtnl_unlock();
	T_ASSERT(test_bit(MT76_STATE_RUNNING, &mdev->phy.state));
	*pdevp = pdev;
	*memp = mem;
	return dev;
}

static void rm_rx_dev(struct mt7915_dev *dev, struct device *pdev, void *mem)
{
	mt76_unregister_device(&dev->mt76);
	skb_queue_purge(&dev->mt76.mcu.res_q);
	mt76_free_device(&dev->mt76);
	wl_devres_release_all(pdev);
	kfree(pdev);
	kfree(mem);
}

/* A frame through the driver's receive entry point as the DMA ring hands
 * it on (rx_check first, as mt76_dma_rx_process does), then the
 * delivery to net80211. */
static int g_rx_passed; /* frames the descriptor parser passed on */

static void rx_one(struct mt7915_dev *dev, const u8 *b, int len,
		   enum mt76_rxq_id q)
{
	struct sk_buff *skb;
	u32 info = 0;

	local_bh_disable();
	if (q == MT_RXQ_MAIN && !mt7915_rx_check(&dev->mt76, (void *)b, len)) {
		local_bh_enable();
		return;
	}
	skb = mt76t_rx_buffer(b, len);
	*(u32 *)skb->cb = 0;
	mt7915_queue_rx_skb(&dev->mt76, q, skb, &info);
	g_rx_passed += skb_queue_len(&dev->mt76.rx_skb[MT_RXQ_MAIN]);
	mt76_rx_poll_complete(&dev->mt76, MT_RXQ_MAIN, NULL);
	local_bh_enable();
}

static void rx_fuzz_one(u16 chip)
{
	static const u8 types[] = { PKT_TYPE_NORMAL, PKT_TYPE_NORMAL,
				    PKT_TYPE_NORMAL, PKT_TYPE_NORMAL,
				    PKT_TYPE_TXRX_NOTIFY,
				    PKT_TYPE_TXRX_NOTIFY_V0, PKT_TYPE_TXS,
				    PKT_TYPE_TXRXV, PKT_TYPE_RX_EVENT,
				    PKT_TYPE_RX_FW_MONITOR };
	static const u8 ext_eids[] = {
		MCU_EXT_EVENT_THERMAL_PROTECT, MCU_EXT_EVENT_RDD_REPORT,
		MCU_EXT_EVENT_CSA_NOTIFY, MCU_EXT_EVENT_FW_LOG_2_HOST,
		MCU_EXT_EVENT_BCC_NOTIFY, MCU_EXT_EVENT_PS_SYNC,
		MCU_EXT_EVENT_ASSERT_DUMP, MCU_EXT_EVENT_WA_TX_STAT,
	};
	int iters = mt76t_iters(100000), i, w0, warns, delivered;
	struct device *pdev;
	struct mt7915_dev *dev;
	void *mem;
	u8 b[2048];

	dev = mk_rx_dev(chip, &pdev, &mem);
	g_rx_passed = 0;
	w0 = g_test_warnings;
	delivered = mt76t_netif_count();
	for (i = 0; i < iters; i++) {
		int len = (int)(mt76t_rand() % 2048);
		enum mt76_rxq_id q = MT_RXQ_MAIN;
		u8 type = types[mt76t_rand() % sizeof(types)];
		u32 r;

		for (int k = 0; k < (int)sizeof(b); k += 4)
			put_unaligned_le32(mt76t_rand(), b + k);
		r = get_unaligned_le32(b) & ~MT_RXD0_PKT_TYPE;
		put_unaligned_le32(r | FIELD_PREP(MT_RXD0_PKT_TYPE, type), b);
		if (type == PKT_TYPE_NORMAL && mt76t_rand() % 4) {
			/* the main band mostly, no length/A-MSDU error, a
			 * plausible 802.11 header so the frame gets far */
			r = get_unaligned_le32(b + 4) & ~MT_RXD1_NORMAL_BAND_IDX;
			if (mt76t_rand() % 2)
				r &= ~(MT_RXD1_NORMAL_GROUP_5 |
				       MT_RXD1_NORMAL_GROUP_1);
			put_unaligned_le32(r, b + 4);
			r = get_unaligned_le32(b + 8) &
			    ~(MT_RXD2_NORMAL_AMSDU_ERR |
			      MT_RXD2_NORMAL_MAX_LEN_ERROR);
			if (mt76t_rand() % 2)
				r &= ~MT_RXD2_NORMAL_HDR_TRANS;
			put_unaligned_le32(r, b + 8);
			if (len > 96) {
				int at = 24 + 4 * (int)(mt76t_rand() % 24);

				b[at] = (u8)(mt76t_rand() % 2 ? 0x80 : 0x88);
				b[at + 1] = (u8)(mt76t_rand() % 4);
			}
		} else if (type == PKT_TYPE_RX_EVENT) {
			struct mt76_connac2_mcu_rxd *rxd = (void *)b;

			q = MT_RXQ_MCU;
			if (mt76t_rand() % 4) {
				rxd->eid = MCU_EVENT_EXT;
				rxd->ext_eid = ext_eids[mt76t_rand() %
							sizeof(ext_eids)];
				if (mt76t_rand() % 2)
					rxd->seq = 0;
			}
			if (mt76t_rand() % 4 == 0)
				len = (int)(mt76t_rand() % 48);
		}
		/* a ring buffer's frame length is a multiple of 4 mostly */
		if (mt76t_rand() % 4)
			len &= ~3;
		rx_one(dev, b, len, q);
		if (i % 64 == 0)
			skb_queue_purge(&dev->mt76.mcu.res_q);
	}
	skb_queue_purge(&dev->mt76.mcu.res_q);
	warns = g_test_warnings - w0;
	g_test_warnings = w0;
	delivered = mt76t_netif_count() - delivered;
	kprintf("mt76: %04x RX fuzz: %d descriptors, %d to net80211, %d "
		"warnings, %d frames to the network core\n", chip, iters,
		g_rx_passed, warns, delivered);
	T_ASSERT(g_rx_passed > 0);
	T_ASSERT(test_bit(MT76_STATE_RUNNING, &dev->mphy.state));
	rm_rx_dev(dev, pdev, mem);
}

void mt7915t_rx_fuzz(void)
{
	rx_fuzz_one(0x7915);
	rx_fuzz_one(0x7916);
}

/* ===========================================================================
 * A connection end to end (conn_sim.c) with the firmware's validation
 * (MT7915/MT7916: connac2 extended commands)
 * ======================================================================== */

#include "conn_sim.h"

/* BSS_INFO_UPDATE basic of a client BSS with a BSSID needs its beacon
 * interval, once the AP's station is associated its DTIM period too; the
 * AP's STA_REC needs its address, the basic rate set (PHY), legacy rates
 * (RA) and once associated the AID; a key a known station; EDCA_UPDATE
 * AIFSN 1..15 and 1 <= ECWmin <= ECWmax for the four ACs. */
enum { F_BSS = 1, F_STA, F_KEY, F_EDCA, F_BIP };

static struct {
	bool on;
	int errors;
	bool known[512];
	bool has_ccmp[512]; /* the CCMP key last installed (BIP pairs it) */
	u8 ccmp[512][16];
	bool ap_assoc;
	struct {
		u8 kind, a;
		u16 b;
	} log[1024];
	int n;
} g_ffw;

static void ffw_err(const char *fmt, ...) __printf(1, 2);
static void ffw_err(const char *fmt, ...)
{
	va_list ap;
	char b[200];

	va_start(ap, fmt);
	vsnprintf(b, sizeof(b), fmt, ap);
	va_end(ap);
	kprintf("  FAKE FIRMWARE ASSERT: %s\n", b);
	g_ffw.errors++;
}

static void ffw_log(u8 kind, u8 a, u16 b)
{
	if (g_ffw.n < (int)ARRAY_SIZE(g_ffw.log)) {
		g_ffw.log[g_ffw.n].kind = kind;
		g_ffw.log[g_ffw.n].a = a;
		g_ffw.log[g_ffw.n].b = b;
		g_ffw.n++;
	}
}

static const char *ffw_name(u8 k)
{
	static const char *const n[] = { "?", "BSS_INFO(basic)", "STA_REC",
		"STA_REC(key)", "EDCA_UPDATE", "STA_REC(BIP key)" };

	return k < ARRAY_SIZE(n) ? n[k] : "?";
}

static void ffw_dump(int from)
{
	for (int i = from; i < g_ffw.n; i++)
		kprintf("    %3d %-16s a %u b %u\n", i, ffw_name(g_ffw.log[i].kind),
			g_ffw.log[i].a, g_ffw.log[i].b);
}

static void ffw_bss(const u8 *req, int len)
{
	const struct sta_req_hdr *h = (const void *)req;
	int off = sizeof(*h), ntlv = len >= off ? le16_to_cpu(h->tlv_num) : 0;

	while (ntlv-- > 0 && off + 4 <= len) {
		u16 tag = get_unaligned_le16(req + off);
		u16 tl = get_unaligned_le16(req + off + 2);

		if (tl < 4 || off + tl > len) {
			ffw_err("BSS_INFO_UPDATE: broken TLV %u", tag);
			return;
		}
		if (tag == BSS_INFO_BASIC && tl >= sizeof(struct bss_info_basic)) {
			const struct bss_info_basic *b = (const void *)(req + off);
			bool client = le32_to_cpu(b->network_type) & NETWORK_INFRA;

			if (b->active && client && !is_zero_ether_addr(b->bssid)) {
				if (!le16_to_cpu(b->bcn_interval))
					ffw_err("BSS %u with BSSID, beacon interval 0",
						h->bss_idx);
				if (g_ffw.ap_assoc && !b->dtim_period)
					ffw_err("BSS %u associated, DTIM period 0",
						h->bss_idx);
			}
			ffw_log(F_BSS, b->active, le16_to_cpu(b->bcn_interval));
		}
		off += tl;
	}
}

static void ffw_sta(const u8 *req, int len)
{
	const struct sta_req_hdr *h = (const void *)req;
	u16 w = h->wlan_idx_lo | (u16)h->wlan_idx_hi << 8;
	const struct sta_rec_basic *basic = NULL;
	int off = sizeof(*h), state = -1, key = -1, ntlv, sec_len = 0;
	const u8 *sec = NULL;

	if (len < (int)sizeof(*h) || w >= ARRAY_SIZE(g_ffw.known))
		return;
	ntlv = le16_to_cpu(h->tlv_num);
	while (ntlv-- > 0 && off + 4 <= len) {
		u16 tag = get_unaligned_le16(req + off);
		u16 tl = get_unaligned_le16(req + off + 2);
		const u8 *t = req + off;

		if (tl < 4 || off + tl > len) {
			ffw_err("STA_REC_UPDATE: broken TLV %u", tag);
			return;
		}
		if (tag == STA_REC_BASIC)
			basic = (const void *)t;
		else if (tag == STA_REC_STATE)
			state = ((const struct sta_rec_state *)t)->state;
		else if (tag == STA_REC_PHY &&
			 !le16_to_cpu(((const struct sta_rec_phy *)t)->basic_rate))
			ffw_err("station %u: basic rate set 0", w);
		else if (tag == STA_REC_KEY_V2) {
			key = ((const struct sta_rec_sec *)t)->add;
			sec = t;
			sec_len = tl;
		}
		off += tl;
	}
	if (basic) {
		u32 type = le32_to_cpu(basic->conn_type);

		if (basic->conn_state == CONN_STATE_DISCONNECT) {
			g_ffw.known[w] = false;
			g_ffw.has_ccmp[w] = false;
			if (type == CONNECTION_INFRA_AP)
				g_ffw.ap_assoc = false;
		} else {
			g_ffw.known[w] = true;
			if (is_zero_ether_addr(basic->peer_addr))
				ffw_err("station %u without address", w);
		}
		if (type == CONNECTION_INFRA_AP &&
		    state >= MT76_STA_INFO_STATE_ASSOC) {
			if (!le16_to_cpu(basic->aid))
				ffw_err("AP station %u associated with AID 0", w);
			g_ffw.ap_assoc = true;
		}
		ffw_log(F_STA, basic->conn_state, (u16)(w | (state + 1) << 12));
	}
	if (key >= 0) {
		bool install = key == SET_KEY;

		if (install && !g_ffw.known[w])
			ffw_err("key for unknown station %u", w);
		ffw_log(F_KEY, install, w);
		if (install) {
			char why[120];
			int r = mt76t_check_sec(sec, sec_len, g_ffw.ccmp[w],
						&g_ffw.has_ccmp[w], why,
						sizeof(why));

			if (r < 0)
				ffw_err("station %u: %s", w, why);
			else if (r)
				ffw_log(F_BIP, 1, w);
		}
	}
}

static void ffw_edca(const u8 *req, int len)
{
	const struct mt7915_mcu_tx *t = (const void *)req;

	if (len < (int)sizeof(*t)) {
		ffw_err("EDCA_UPDATE: %d bytes", len);
		return;
	}
	for (int i = 0; i < t->total && i < IEEE80211_NUM_ACS; i++) {
		const struct edca *e = &t->edca[i];
		u16 cmax = le16_to_cpu(e->cw_max);

		if (!e->aifs || e->aifs > 15 || !e->cw_min || e->cw_min > cmax ||
		    cmax > 15)
			ffw_err("EDCA_UPDATE: AC %u invalid (ecw %u/%u aifs %u)",
				e->queue, e->cw_min, cmax, e->aifs);
	}
	ffw_log(F_EDCA, t->total, 0);
}

static void ffw_cmd(struct mt76_dev *mdev, int cmd, const u8 *req, int len)
{
	(void)mdev;
	if (!g_ffw.on)
		return;
	if (cmd == MCU_EXT_CMD(BSS_INFO_UPDATE))
		ffw_bss(req, len);
	else if (cmd == MCU_EXT_CMD(STA_REC_UPDATE))
		ffw_sta(req, len);
	else if (cmd == MCU_EXT_CMD(EDCA_UPDATE))
		ffw_edca(req, len);
}

static int ffw_errors(void *ctx)
{
	(void)ctx;
	return g_ffw.errors;
}

static void ffw_expect(int from, const u8 *k, const int *a, int n,
		       const char *what)
{
	int i = from;

	for (int s = 0; s < n; s++) {
		bool found = false;

		for (; i < g_ffw.n; i++)
			if (g_ffw.log[i].kind == k[s] &&
			    (a[s] < 0 || g_ffw.log[i].a == a[s])) {
				found = true;
				i++;
				break;
			}
		if (!found) {
			kprintf("  %s: missing step %d (%s):\n", what, s,
				ffw_name(k[s]));
			ffw_dump(from);
			T_ASSERT(found);
		}
	}
}

static void connect_one(u16 chip)
{
	static struct cs_dev d;
	/* the BSS with the BSSID (BSS_CHANGED_BSSID) and the interface's own
	 * station record, the AP's station record (new, not connected), at
	 * the association the station connected, the BSS active again, the
	 * EDCA set, the pairwise and group keys, then the port secure
	 * (authorized); at the disconnection the AP's station disconnected,
	 * the BSS inactive and the interface's own record disconnected (the
	 * driver installs keys only; removals stay on the host) */
	static const u8 ck[] = { F_BSS, F_STA, F_STA, F_STA, F_BSS, F_EDCA,
				 F_KEY, F_KEY, F_STA };
	static const int ca[] = { 1, CONN_STATE_PORT_SECURE,
				  CONN_STATE_DISCONNECT, CONN_STATE_CONNECT, 1,
				  -1, 1, 1, CONN_STATE_PORT_SECURE };
	static const u8 dk[] = { F_STA, F_BSS, F_STA };
	static const int da[] = { CONN_STATE_DISCONNECT, 0,
				  CONN_STATE_DISCONNECT };
	/* and WPA3-Personal last: SAE, MFP, the integrity group key */
	struct cs_ap *aps[4] = { &cs_ap24, &cs_ap5, &cs_ap24, &cs_ap24 };
	struct device *pdev;
	struct mt7915_dev *dev;
	void *mem;

	dev = mk_rx_dev(chip, &pdev, &mem);
	memset(&g_ffw, 0, sizeof(g_ffw));
	g_ffw.on = true;
	mt76t_cmd_hook = ffw_cmd;
	memset(&d, 0, sizeof(d));
	d.name = chip == 0x7915 ? "mt7915" : "mt7916";
	d.hw = dev->mt76.hw;
	d.ndev = mt76t_first_netdev(dev->mt76.hw);
	d.fw_errors = ffw_errors;
	d.netif_count = mt76t_netif_count;
	cs_attach(&d);
	T_ASSERT(cs_can_sae());
	for (int a = 0; a < 4; a++) {
		int from = g_ffw.n, mid = from;

		if (!cs_can_use(aps[a]))
			continue;
		if (a == 3) {
			/* the protected deauthentication still queued (the
			 * worker parked) when the keys go */
			d.ctx = &dev->mt76;
			d.tx_hold = mt76t_tx_hold;
			cs_connection_sae(aps[a]);
			d.tx_hold = NULL;
		} else {
			cs_connection(aps[a]);
		}
		kprintf("  %s: firmware commands:\n", d.name);
		ffw_dump(from);
		ffw_expect(from, ck, ca, ARRAY_SIZE(ck), "connection");
		for (int i = g_ffw.n - 1; i >= from; i--)
			if (g_ffw.log[i].kind == F_KEY && g_ffw.log[i].a) {
				mid = i;
				break;
			}
		ffw_expect(mid, dk, da, ARRAY_SIZE(dk), "disconnection");
		if (a == 3) {
			/* the integrity group key with the group key */
			static const u8 bk[] = { F_KEY, F_KEY, F_BIP };
			static const int ba[] = { 1, 1, 1 };

			ffw_expect(from, bk, ba, ARRAY_SIZE(bk), "SAE connection");
		}
		T_EQ(g_ffw.errors, 0);
	}
	rtnl_lock();
	T_EQ(dev_change_flags(d.ndev, 0), 0);
	rtnl_unlock();
	cs_detach();
	mt76t_cmd_hook = NULL;
	g_ffw.on = false;
	rm_rx_dev(dev, pdev, mem);
}

void mt7915t_connect(void)
{
	connect_one(0x7915);
	connect_one(0x7916);
}

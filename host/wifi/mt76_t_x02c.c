/* Host test of mt76x0e (MT7610E): a client connection end to end
 * (host/wifi/conn_sim.c) over a model of the chip's registers and MCU
 * (host/test-wifi.sh mt76, test "connect", selector connect76x0).
 * mt76x0/pci.c is part of this unit for its static operations; the device
 * is put together as the probe does it (the hardware init: MCU firmware
 * download, MAC/BBP/RF tables, the EEPROM from the efuse; registration),
 * on the harness's rings (the DMA ring set-up is left out).
 *
 * What the hardware takes, checked where the chip would act on it: the
 * station entry (WCID) of the AP when it is added, with the BSSID, beacon
 * interval and valid EDCA of every hardware queue already programmed; a
 * pairwise key only into the WCID of the AP, with its cipher mode; a group
 * key (when the driver offloads one) into the shared key table of the
 * interface; the WCID cleared when the station goes.  The MCU answers every command with its sequence number
 * (as the firmware's command-done event does).
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "kernel/dev/nic/wireless/mediatek/mt76/mt76x0/pci.c"
#include "mt76_test.h"
#include "conn_sim.h"

/* ---- the efuse (the EEPROM image of the chip) and the MCU registers ---- */

static u8 g_efuse[MT76X0_EEPROM_SIZE];
static u32 g_efuse_ain, g_efuse_mode;

static unsigned int xc_rr(unsigned int addr, unsigned int val)
{
	if (addr == MT_MCU_SEMAPHORE_00 || addr == MT_MCU_SEMAPHORE_03 ||
	    addr == MT_MCU_COM_REG0)
		return val | 0x3;
	if (addr == MT_ASIC_VERSION || addr == MT_MAC_CSR0)
		return 0x76100201;
	if (addr == MT_BBP(CORE, 0)) /* the BBP is up: its version */
		return 0x00000020;
	if (addr == MT_CMB_CTRL) /* crystal and PLL locked */
		return val | MT_CMB_CTRL_XTAL_RDY | MT_CMB_CTRL_PLL_LD;
	if (addr == MT_RF_CSR_CFG) /* an RF register access done at once */
		return val & ~MT_RF_CSR_CFG_KICK;
	if (addr == MT_EFUSE_CTRL) {
		/* the read is done at once, its data valid */
		g_efuse_ain = FIELD_GET(MT_EFUSE_CTRL_AIN, val);
		g_efuse_mode = FIELD_GET(MT_EFUSE_CTRL_MODE, val);
		return val & ~(MT_EFUSE_CTRL_KICK | MT_EFUSE_CTRL_AOUT);
	}
	if (addr >= MT_EFUSE_DATA(0) && addr <= MT_EFUSE_DATA(3)) {
		u32 off = g_efuse_ain + (addr - MT_EFUSE_DATA(0));

		/* physical reads: the usage map of a programmed efuse
		 * (every block in use) */
		if (g_efuse_mode == MT_EE_PHYSICAL_READ)
			return 0x01010101;
		if (off + 4 > sizeof(g_efuse))
			return 0xffffffff;
		return get_unaligned_le32(g_efuse + off);
	}
	return val;
}

static void efuse_image(void)
{
	static const u8 mac[ETH_ALEN] = { 0x00, 0x0c, 0x43, 0x76, 0x10, 0x01 };

	memset(g_efuse, 0, sizeof(g_efuse));
	put_unaligned_le16(0x7610, g_efuse + MT_EE_CHIP_ID);
	put_unaligned_le16(0x0c02, g_efuse + MT_EE_VERSION);
	memcpy(g_efuse + MT_EE_MAC_ADDR, mac, ETH_ALEN);
	put_unaligned_le16(0x7610, g_efuse + MT_EE_PCI_ID);
	/* both bands, one chain */
	put_unaligned_le16(0x0011, g_efuse + MT_EE_NIC_CONF_0);
	put_unaligned_le16(0x0000, g_efuse + MT_EE_NIC_CONF_1);
}

/* ---- the MCU: every command answered with its sequence ---- */

static struct {
	bool on;
	int errors;
	int cmds;
	/* the station entries and the interface of the connection */
	int ap_wcid;
	u8 ap[ETH_ALEN];
	struct {
		u8 kind;
		u32 a;
	} log[512];
	int n;
} g_xc;

enum { XC_STA = 1, XC_STA_RM, XC_PKEY, XC_GKEY, XC_KEY_RM };

static void xc_err(const char *fmt, ...) __printf(1, 2);
static void xc_err(const char *fmt, ...)
{
	va_list ap;
	char b[200];

	va_start(ap, fmt);
	vsnprintf(b, sizeof(b), fmt, ap);
	va_end(ap);
	kprintf("  FAKE HARDWARE ASSERT: %s\n", b);
	g_xc.errors++;
}

static void xc_log(u8 kind, u32 a)
{
	if (g_xc.n < (int)ARRAY_SIZE(g_xc.log)) {
		g_xc.log[g_xc.n].kind = kind;
		g_xc.log[g_xc.n].a = a;
		g_xc.n++;
	}
}

static const char *xc_name(u8 k)
{
	static const char *const n[] = { "?", "WCID set", "WCID cleared",
		"pairwise key", "group key", "key removed" };

	return k < ARRAY_SIZE(n) ? n[k] : "?";
}

static void xc_dump(int from)
{
	for (int i = from; i < g_xc.n; i++)
		kprintf("    %3d %-14s %u\n", i, xc_name(g_xc.log[i].kind),
			g_xc.log[i].a);
}

static int xq_raw(struct mt76_dev *dev, struct mt76_queue *q,
		  struct sk_buff *skb, u32 tx_info)
{
	if (q == dev->q_mcu[MT_MCUQ_WM]) {
		u8 seq = FIELD_GET(MT_MCU_MSG_CMD_SEQ, tx_info);
		struct sk_buff *r = dev_alloc_skb(16);

		if (FIELD_GET(MT_MCU_MSG_LEN, tx_info) != skb->len)
			xc_err("MCU command %lu: length %lu, %u in the buffer",
			       FIELD_GET(MT_MCU_MSG_CMD_TYPE, tx_info),
			       FIELD_GET(MT_MCU_MSG_LEN, tx_info), skb->len);
		g_xc.cmds++;
		T_ASSERT(r);
		*(u32 *)r->cb = FIELD_PREP(MT_RX_FCE_INFO_CMD_SEQ, seq);
		skb_queue_tail(&dev->mcu.res_q, r);
		wake_up(&dev->mcu.wait);
	}
	dev_kfree_skb(skb);
	return 0;
}

static struct mt76_queue_ops g_xq;

/* The chip's tables written by block copies (WCID entries, keys) land in
 * the register model */
static void xc_copy(unsigned int off, const void *data, int len)
{
	const u8 *p = data;

	if (off < MT_WCID_ADDR_BASE || off >= 0x10000)
		return;
	for (int i = 0; i + 4 <= len; i += 4)
		mt76t_reg_poke(off + (unsigned int)i, get_unaligned_le32(p + i));
	if (len & 3) {
		u32 v = 0;

		memcpy(&v, p + (len & ~3), (size_t)(len & 3));
		mt76t_reg_poke(off + (unsigned int)(len & ~3), v);
	}
}

/* ---- the registers at the points the chip acts on them ---- */

static bool xc_edca_ok(void)
{
	for (int ac = 0; ac < IEEE80211_NUM_ACS; ac++) {
		u32 v = mt76t_reg_peek(MT_EDCA_CFG_AC(ac));
		u32 aifs = FIELD_GET(MT_EDCA_CFG_AIFSN, v);
		u32 cmin = FIELD_GET(MT_EDCA_CFG_CWMIN, v);
		u32 cmax = FIELD_GET(MT_EDCA_CFG_CWMAX, v);

		if (!aifs || !cmin || cmin > cmax || cmax > 10)
			return false;
	}
	return true;
}

static void xc_wcid_addr(int idx, u8 *addr)
{
	put_unaligned_le32(mt76t_reg_peek(MT_WCID_ADDR(idx)), addr);
	put_unaligned_le16((u16)mt76t_reg_peek(MT_WCID_ADDR(idx) + 4), addr + 4);
}

static int xw_sta_add(struct mt76_dev *mdev, struct ieee80211_vif *vif,
		      struct ieee80211_sta *sta)
{
	struct mt76x02_vif *mvif = (struct mt76x02_vif *)vif->drv_priv;
	struct mt76x02_sta *msta = (struct mt76x02_sta *)sta->drv_priv;
	u8 bssid[ETH_ALEN], a[ETH_ALEN];
	int ret;

	/* (the chip has 8 BSSID slots: the driver uses the index's low
	 * three bits) */
	put_unaligned_le32(mt76t_reg_peek(MT_MAC_APC_BSSID_L(mvif->idx & 7)),
			   bssid);
	put_unaligned_le16(FIELD_GET(MT_MAC_APC_BSSID_H_ADDR,
				     mt76t_reg_peek(MT_MAC_APC_BSSID_H(mvif->idx & 7))),
			   bssid + 4);
	if (g_xc.on) {
		if (!ether_addr_equal(bssid, sta->addr))
			xc_err("station %pM added, BSSID registers %pM",
			       sta->addr, bssid);
		if (!FIELD_GET(MT_BEACON_TIME_CFG_INTVAL,
			       mt76t_reg_peek(MT_BEACON_TIME_CFG)))
			xc_err("station added with beacon interval 0");
		if (!xc_edca_ok())
			xc_err("station added with invalid EDCA");
	}
	ret = mt76x02_sta_add(mdev, vif, sta);
	if (!ret && g_xc.on) {
		xc_wcid_addr(msta->wcid.idx, a);
		if (!ether_addr_equal(a, sta->addr))
			xc_err("WCID %u holds %pM, not the station",
			       msta->wcid.idx, a);
		g_xc.ap_wcid = msta->wcid.idx;
		memcpy(g_xc.ap, sta->addr, ETH_ALEN);
		xc_log(XC_STA, msta->wcid.idx);
	}
	return ret;
}

static void xw_sta_remove(struct mt76_dev *mdev, struct ieee80211_vif *vif,
			  struct ieee80211_sta *sta)
{
	struct mt76x02_sta *msta = (struct mt76x02_sta *)sta->drv_priv;
	u8 a[ETH_ALEN];

	mt76x02_sta_remove(mdev, vif, sta);
	if (!g_xc.on)
		return;
	xc_wcid_addr(msta->wcid.idx, a);
	if (!is_zero_ether_addr(a))
		xc_err("WCID %u still holds %pM after the removal",
		       msta->wcid.idx, a);
	if (msta->wcid.idx == g_xc.ap_wcid)
		g_xc.ap_wcid = -1;
	xc_log(XC_STA_RM, msta->wcid.idx);
}

static int xw_set_key(struct ieee80211_hw *hw, enum set_key_cmd cmd,
		      struct ieee80211_vif *vif, struct ieee80211_sta *sta,
		      struct ieee80211_key_conf *key)
{
	struct mt76x02_vif *mvif = (struct mt76x02_vif *)vif->drv_priv;
	int ret = mt76x02_set_key(hw, cmd, vif, sta, key);

	if (ret || !g_xc.on || key->cipher != WLAN_CIPHER_SUITE_CCMP)
		return ret;
	if (cmd == DISABLE_KEY) {
		xc_log(XC_KEY_RM, key->keyidx);
		return ret;
	}
	if (sta) {
		struct mt76x02_sta *msta = (struct mt76x02_sta *)sta->drv_priv;
		int idx = msta->wcid.idx;
		u32 attr = mt76t_reg_peek(MT_WCID_ATTR(idx));
		u8 a[ETH_ALEN];

		xc_wcid_addr(idx, a);
		if (idx != g_xc.ap_wcid || !ether_addr_equal(a, sta->addr))
			xc_err("pairwise key into WCID %d (%pM), the AP's is %d",
			       idx, a, g_xc.ap_wcid);
		if (!(attr & MT_WCID_ATTR_PAIRWISE) ||
		    FIELD_GET(MT_WCID_ATTR_PKEY_MODE, attr) !=
			    MT76X02_CIPHER_AES_CCMP)
			xc_err("pairwise key: WCID %d attributes 0x%x", idx, attr);
		if (!mt76t_reg_peek(MT_WCID_KEY(idx)))
			xc_err("pairwise key: WCID %d key empty", idx);
		xc_log(XC_PKEY, idx);
	} else {
		u32 mode = mt76t_reg_peek(MT_SKEY_MODE(mvif->idx));

		mode = (mode >> MT_SKEY_MODE_SHIFT(mvif->idx, key->keyidx)) &
		       MT_SKEY_MODE_MASK;
		if (mode != MT76X02_CIPHER_AES_CCMP)
			xc_err("group key %u: shared key mode %u", key->keyidx,
			       mode);
		xc_log(XC_GKEY, key->keyidx);
	}
	return ret;
}

static int xc_errors(void *ctx)
{
	(void)ctx;
	return g_xc.errors;
}

static void xc_expect(int from, const u8 *k, int n, const char *what)
{
	int i = from;

	for (int s = 0; s < n; s++) {
		bool found = false;

		for (; i < g_xc.n; i++)
			if (g_xc.log[i].kind == k[s]) {
				found = true;
				i++;
				break;
			}
		if (!found) {
			kprintf("  %s: missing step %d (%s):\n", what, s,
				xc_name(k[s]));
			xc_dump(from);
			T_ASSERT(found);
		}
	}
}

void mt76x0t_connect(void)
{
	static struct ieee80211_ops ops;
	static struct mt76_driver_ops drv = {
		.txwi_size = sizeof(struct mt76x02_txwi),
		.drv_flags = MT_DRV_TX_ALIGNED4_SKBS | MT_DRV_SW_RX_AIRTIME |
			     MT_DRV_IGNORE_TXS_FAILED,
		.survey_flags = SURVEY_INFO_TIME_TX,
		.update_survey = mt76x02_update_channel,
		.set_channel = mt76x0_set_channel,
		.tx_prepare_skb = mt76x02_tx_prepare_skb,
		.tx_complete_skb = mt76x02_tx_complete_skb,
		.rx_skb = mt76x02_queue_rx_skb,
		.rx_poll_complete = mt76x02_rx_poll_complete,
		.sta_ps = mt76x02_sta_ps,
		.sta_add = xw_sta_add,
		.sta_remove = xw_sta_remove,
	};
	static struct cs_dev d;
	/* the AP's station entry, the pairwise key (the group key stays in
	 * software on mt76x0: the driver refuses it, its GTK offload works
	 * with one interface only); the pairwise key removed, the entry
	 * cleared */
	static const u8 ck[] = { XC_STA, XC_PKEY };
	static const u8 dk[] = { XC_KEY_RM, XC_STA_RM };
	struct cs_ap *aps[3] = { &cs_ap24, &cs_ap5, &cs_ap24 };
	struct device *pdev = kzalloc(sizeof(*pdev), GFP_KERNEL);
	struct mt76x02_dev *dev;
	struct mt76_dev *mdev;
	unsigned long len;
	u8 *fw;

	T_ASSERT(pdev);
	device_initialize(pdev);
	dev_set_name(pdev, "mt76x0t");
	pdev->coherent_dma_mask = DMA_BIT_MASK(32);
	/* the chip's operations, the stations' and keys' watched */
	ops = mt76x0e_ops;
	ops.set_key = xw_set_key;
	mdev = mt76_alloc_device(pdev, sizeof(*dev), &ops, &drv);
	T_ASSERT(mdev);
	dev = container_of(mdev, struct mt76x02_dev, mt76);
	mutex_init(&dev->phy_mutex);
	/* BAR0 for the paths that write it directly (the interrupt
	 * mask); every other access goes through the register model */
	mdev->mmio.regs = kzalloc(1 << 20, GFP_KERNEL);
	T_ASSERT(mdev->mmio.regs);
	mt76t_reg_reset();
	mt76t_bus_attach(mdev);
	g_xq = mt76t_fake_qops;
	g_xq.tx_queue_skb_raw = xq_raw;
	mdev->queue_ops = &g_xq;
	mt76t_fake_queues(mdev);
	/* the hardware queues of the ACs and the MCU, as the DMA set-up
	 * numbers them */
	for (int ac = 0; ac < IEEE80211_NUM_ACS; ac++)
		mdev->phy.q_tx[ac]->hw_idx = mt76_ac_to_hwq(ac);
	mdev->q_mcu[MT_MCUQ_WM]->hw_idx = MT_TX_HW_QUEUE_MCU;
	mt76t_copy_hook = xc_copy;
	efuse_image();
	mt76t_rr_hook = xc_rr;
	mdev->rev = 0x76100201;
	/* the probe: the MCU firmware, the EEPROM, the registration */
	fw = mt76t_fw_read(MT7610E_FIRMWARE, &len);
	T_ASSERT(fw);
	mt76t_fw_set(MT7610E_FIRMWARE, fw, len);
	/* (the rings are the harness's: the hardware init as at a resume,
	 * which keeps them) */
	T_EQ(mt76x0e_init_hardware(dev, true), 0);
	mt76t_fw_set(MT7610E_FIRMWARE, NULL, 0);
	mt76t_fw_free(fw);
	T_EQ(mt76x0_register_device(dev), 0);
	set_bit(MT76_STATE_INITIALIZED, &dev->mphy.state);

	memset(&g_xc, 0, sizeof(g_xc));
	g_xc.ap_wcid = -1;
	g_xc.on = true;
	memset(&d, 0, sizeof(d));
	d.name = "mt76x0e (MT7610E)";
	d.hw = mdev->hw;
	d.ndev = mt76t_first_netdev(mdev->hw);
	T_ASSERT(d.ndev);
	d.fw_errors = xc_errors;
	d.netif_count = mt76t_netif_count;
	cs_attach(&d);
	for (int a = 0; a < 3; a++) {
		int from = g_xc.n, mid = from;

		if (!cs_can_use(aps[a]))
			continue;
		cs_connection(aps[a]);
		kprintf("  mt76x0e: hardware programming:\n");
		xc_dump(from);
		xc_expect(from, ck, ARRAY_SIZE(ck), "connection");
		for (int i = g_xc.n - 1; i >= from; i--)
			if (g_xc.log[i].kind == XC_PKEY) {
				mid = i;
				break;
			}
		xc_expect(mid, dk, ARRAY_SIZE(dk), "disconnection");
		T_EQ(g_xc.errors, 0);
	}
	kprintf("  mt76x0e: %d MCU commands answered\n", g_xc.cmds);
	rtnl_lock();
	T_EQ(dev_change_flags(d.ndev, 0), 0);
	rtnl_unlock();
	cs_detach();
	g_xc.on = false;
	mt76t_rr_hook = NULL;
	mt76t_copy_hook = NULL;
	/* (the radio stays registered: the process ends with the test) */
}

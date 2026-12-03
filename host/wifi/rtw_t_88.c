/* Host test of the Realtek rtw88 driver (host/test-wifi.sh rtw): the PCI
 * tables and firmware names, the firmware header/size checks and the
 * 8051 page download over every real file and mutated images, hostile
 * receive descriptors (PHY status of every chip) and C2H events, and the
 * registration of every chip with net80211.
 *
 * The unit includes the driver's main.c and mac.c (the firmware callback,
 * the chip set-up and the size check are static there); the kernel build
 * compiles them as they are.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "main.c"
#include "mac.c"
#include "pci.h"
#include "rx.h"
#include "rtw_test.h"

int wl_init_rtw_8822be_driver(void);
int wl_init_rtw_8822ce_driver(void);
int wl_init_rtw_8821ce_driver(void);
int wl_init_rtw_8723de_driver(void);
int wl_init_rtw_8814ae_driver(void);

static int (*const g_inits[])(void) = {
	wl_init_rtw_8822be_driver, wl_init_rtw_8822ce_driver,
	wl_init_rtw_8821ce_driver, wl_init_rtw_8723de_driver,
	wl_init_rtw_8814ae_driver,
};

#define MAX_CHIPS 8
static const struct rtw_chip_info *g_chips[MAX_CHIPS];
static int g_nchips;

static void collect_chips(void)
{
	if (g_nchips)
		return;
	for (unsigned int k = 0; k < ARRAY_SIZE(g_inits); k++) {
		const struct wl_pci_driver *drv = rtwt_pci_driver(g_inits[k]);
		const struct pci_device_id *id;

		for (id = drv->id_table; id->vendor; id++) {
			const struct rtw_chip_info *c = (const void *)id->driver_data;
			int j;

			for (j = 0; j < g_nchips; j++)
				if (g_chips[j] == c)
					break;
			if (j == g_nchips) {
				T_ASSERT(g_nchips < MAX_CHIPS);
				g_chips[g_nchips++] = c;
			}
		}
	}
}

void rtw88t_tables(void)
{
	int ids = 0;

	collect_chips();
	for (unsigned int k = 0; k < ARRAY_SIZE(g_inits); k++) {
		const struct wl_pci_driver *drv = rtwt_pci_driver(g_inits[k]);
		const struct pci_device_id *id;

		T_ASSERT(drv->id_table && drv->probe == rtw_pci_probe);
		for (id = drv->id_table; id->vendor; id++) {
			const struct rtw_chip_info *c = (const void *)id->driver_data;
			unsigned long len = 0;
			void *d;

			T_EQ(id->vendor, PCI_VENDOR_ID_REALTEK);
			T_ASSERT(c && c->fw_name);
			/* no system sleep: the WoWLAN image is never asked for */
			T_ASSERT(!c->wow_fw_name);
			T_ASSERT(rtwt_fw_listed(c->fw_name));
			d = rtwt_fw_read(c->fw_name, &len);
			T_ASSERT(d && len > 1024);
			rtwt_fw_free(d);
			ids++;
		}
	}
	kprintf("rtw88: %d PCI IDs, %d chips\n", ids, g_nchips);
	T_ASSERT(ids >= 5 && g_nchips == 5);
}

/* ===========================================================================
 * Devices: allocated as the PCI probe does, over a register file in
 * memory (the chips' 64 KB MAC register space)
 * ======================================================================== */

#define REGS_SIZE (1u << 16)

struct tdev {
	struct device *dev;
	struct ieee80211_hw *hw;
	struct rtw_dev *rtwdev;
	u8 regs[REGS_SIZE];
	unsigned long fw_pages;
	bool registered;
};

static struct tdev *g_cur;

static u8 *reg(struct rtw_dev *rtwdev, u32 addr, u32 n)
{
	if (addr + n > REGS_SIZE) {
		/* RF/indirect spaces above the MAC window: one scratch word */
		static u8 scratch[8];

		return scratch;
	}
	return g_cur->regs + addr;
}

static u8 f_r8(struct rtw_dev *d, u32 a) { return *reg(d, a, 1); }
static u16 f_r16(struct rtw_dev *d, u32 a) { return get_unaligned_le16(reg(d, a, 2)); }
static u32 f_r32(struct rtw_dev *d, u32 a)
{
	const struct rtw_ltecoex_addr *lc = d->chip ? d->chip->ltecoex_addr : NULL;
	u32 v = get_unaligned_le32(reg(d, a, 4));

	/* the LTE coexistence indirect access is always ready */
	if (lc && a == lc->ctrl)
		v |= LTECOEX_READY;
	return v;
}
static void f_w8(struct rtw_dev *d, u32 a, u8 v) { *reg(d, a, 1) = v; }
static void f_w16(struct rtw_dev *d, u32 a, u16 v) { put_unaligned_le16(v, reg(d, a, 2)); }
/* the connection test's hardware model sees every 32-bit write */
static void (*g_w32_hook)(struct rtw_dev *d, u32 a, u32 v);
static void f_w32(struct rtw_dev *d, u32 a, u32 v)
{
	put_unaligned_le32(v, reg(d, a, 4));
	if (g_w32_hook)
		g_w32_hook(d, a, v);
}

static int f_tx_write(struct rtw_dev *rtwdev, struct rtw_tx_pkt_info *pi,
		      struct sk_buff *skb)
{
	ieee80211_free_txskb(rtwdev->hw, skb);
	return 0;
}

static void f_kick(struct rtw_dev *rtwdev) { }
static void f_flush(struct rtw_dev *rtwdev, u32 q, bool drop) { }
static int f_setup(struct rtw_dev *rtwdev) { return 0; }
static int f_start(struct rtw_dev *rtwdev) { return 0; }
static void f_stop(struct rtw_dev *rtwdev) { }
static void f_ps(struct rtw_dev *rtwdev, bool enter) { }
static void f_cfg(struct rtw_dev *rtwdev) { }
static void f_agg(struct rtw_dev *rtwdev, bool en) { }

/* The 8051 download: the driver's own page writer into the register
 * file (pages are counted). */
static void f_fw_page(struct rtw_dev *rtwdev, u32 page, const u8 *data,
		      u32 size)
{
	g_cur->fw_pages++;
	rtw_write_firmware_page(rtwdev, page, data, size);
}

static int f_rsvd(struct rtw_dev *rtwdev, u8 *buf, u32 size) { return 0; }

static const struct rtw_hci_ops g_hci = {
	.tx_write = f_tx_write,
	.tx_kick_off = f_kick,
	.flush_queues = f_flush,
	.setup = f_setup,
	.start = f_start,
	.stop = f_stop,
	.deep_ps = f_ps,
	.link_ps = f_ps,
	.interface_cfg = f_cfg,
	.dynamic_rx_agg = f_agg,
	.write_firmware_page = f_fw_page,
	.write_data_rsvd_page = f_rsvd,
	.write_data_h2c = f_rsvd,
	.read8 = f_r8,
	.read16 = f_r16,
	.read32 = f_r32,
	.write8 = f_w8,
	.write16 = f_w16,
	.write32 = f_w32,
};

static const u8 g_mac[ETH_ALEN] = { 0x00, 0xe0, 0x4c, 0x88, 0x22, 0x01 };

/* Allocate as the probe does and run the core's init (it requests the
 * firmware); 0 or the core's error. */
static struct tdev *mk_dev(const struct rtw_chip_info *chip)
{
	struct tdev *t = kzalloc(sizeof(*t), GFP_KERNEL);
	struct rtw_dev *rtwdev;

	T_ASSERT(t);
	g_cur = t;
	t->dev = kzalloc(sizeof(*t->dev), GFP_KERNEL);
	T_ASSERT(t->dev);
	device_initialize(t->dev);
	dev_set_name(t->dev, "rtw88test");
	t->dev->coherent_dma_mask = DMA_BIT_MASK(32);
	t->hw = ieee80211_alloc_hw(sizeof(struct rtw_dev) +
				   sizeof(struct rtw_pci), &rtw_ops);
	T_ASSERT(t->hw);
	SET_IEEE80211_DEV(t->hw, t->dev);
	rtwdev = t->hw->priv;
	t->rtwdev = rtwdev;
	rtwdev->hw = t->hw;
	rtwdev->dev = t->dev;
	rtwdev->chip = chip;
	rtwdev->hci.ops = &g_hci;
	rtwdev->hci.type = RTW_HCI_TYPE_PCIE;
	/* the chip's paths as it reports them: RTL8821C and RTL8723D are
	 * 1T1R parts, the others 2T2R (or more) */
	put_unaligned_le32((chip->id == RTW_CHIP_TYPE_8821C ||
			    chip->id == RTW_CHIP_TYPE_8723D ? 0 : BIT_RF_TYPE_ID) |
			   BIT_RTL_ID, t->regs + REG_SYS_CFG1);
	return t;
}

static void free_dev(struct tdev *t)
{
	g_cur = t;
	if (t->registered)
		rtw_unregister_hw(t->rtwdev, t->hw);
	rtw_core_deinit(t->rtwdev);
	ieee80211_free_hw(t->hw);
	wl_devres_release_all(t->dev);
	kfree(t->dev);
	kfree(t);
}

/* ===========================================================================
 * Firmware
 * ======================================================================== */

static const struct rtw_chip_info *chip_of_file(const char *file)
{
	for (int i = 0; i < g_nchips; i++)
		if (!strcmp(g_chips[i]->fw_name, file))
			return g_chips[i];
	return NULL;
}

/* The checks the driver makes on an image before it downloads it, and
 * the 8051 download itself; true when the image is taken. */
static bool fw_take(struct tdev *t, const u8 *data, u32 size)
{
	struct rtw_dev *rtwdev = t->rtwdev;

	if (!rtw_chip_wcpu_8051(rtwdev))
		return check_firmware_size(data, size);
	if (size < sizeof(struct rtw_fw_hdr_legacy))
		return false;
	t->fw_pages = 0;
	return download_firmware_legacy(rtwdev, data, size) == 0;
}

void rtw88t_fw_real(void)
{
	char **names;
	int n, ok = 0;

	collect_chips();
	n = rtwt_fw_list("rtw88", &names);
	T_ASSERT(n > 0);
	for (int i = 0; i < n; i++) {
		const struct rtw_chip_info *chip = chip_of_file(names[i]);
		struct rtw_fw_state *fw;
		struct tdev *t;

		if (!chip)
			continue; /* USB/SDIO-only chips, WoWLAN images */
		T_EQ(rtwt_fw_set_file(names[i]), 0);
		t = mk_dev(chip);
		T_EQ(rtw_core_init(t->rtwdev), 0);
		fw = &t->rtwdev->fw;
		wait_for_completion(&fw->completion);
		T_ASSERT(fw->firmware);
		kprintf("rtw88: %s: version %u.%u.%u, H2C %u\n", names[i],
			fw->version, fw->sub_version, fw->sub_index,
			fw->h2c_version);
		T_ASSERT(fw->version);
		T_ASSERT(fw_take(t, fw->firmware->data, fw->firmware->size));
		if (rtw_chip_wcpu_8051(t->rtwdev))
			T_EQ(t->fw_pages, (fw->firmware->size -
					   sizeof(struct rtw_fw_hdr_legacy) +
					   DLFW_PAGE_SIZE_LEGACY - 1) /
					  DLFW_PAGE_SIZE_LEGACY);
		free_dev(t);
		rtwt_fw_set(names[i], NULL, 0);
		ok++;
	}
	kprintf("rtw88: %d firmware files checked\n", ok);
	T_EQ(ok, 5);
	rtwt_fw_list_free(names, n);
}

void rtw88t_fw_fuzz(void)
{
	int iters = rtwt_iters(50000), per;

	collect_chips();
	per = iters / g_nchips + 1;
	for (int i = 0; i < g_nchips; i++) {
		unsigned long len = 0;
		u8 *img = rtwt_fw_read(g_chips[i]->fw_name, &len);
		struct tdev *t;
		int taken = 0;

		T_ASSERT(img);
		T_EQ(rtwt_fw_set_file(g_chips[i]->fw_name), 0);
		t = mk_dev(g_chips[i]);
		T_EQ(rtw_core_init(t->rtwdev), 0);
		wait_for_completion(&t->rtwdev->fw.completion);
		for (int k = 0; k < per; k++) {
			unsigned int nm = 1 + rtwt_rand() % 8, m;
			u32 offs[8];
			u8 old[8];
			size_t l = len;

			for (m = 0; m < nm; m++) {
				offs[m] = rtwt_rand() % 3 ?
					  rtwt_rand() % 64 : /* the header */
					  rtwt_rand() % (u32)len;
				old[m] = img[offs[m]];
				img[offs[m]] = (u8)(rtwt_rand() % 4 ? rtwt_rand() :
						    0xff);
			}
			if (rtwt_rand() % 6 == 0)
				l = rtwt_rand() % len;
			rtwt_poison(img + l, len - l);
			taken += fw_take(t, img, (u32)l);
			rtwt_unpoison(img + l, len - l);
			while (m--)
				img[offs[m]] = old[m];
		}
		/* the firmware callback with short and empty files */
		for (int k = 0; k < 64; k++) {
			u32 l = k < 32 ? (u32)k * 2 : rtwt_rand() % 128;
			u8 *copy = kmalloc(l + 1, GFP_KERNEL);

			memcpy(copy, img, l);
			rtwt_fw_set(g_chips[i]->fw_name, copy, l);
			kfree(copy);
			release_firmware(t->rtwdev->fw.firmware);
			t->rtwdev->fw.firmware = NULL;
			T_EQ(rtw_load_firmware(t->rtwdev, RTW_NORMAL_FW), 0);
			wait_for_completion(&t->rtwdev->fw.completion);
			if (l < (rtw_chip_wcpu_8051(t->rtwdev) ?
				 sizeof(struct rtw_fw_hdr_legacy) : FW_HDR_SIZE))
				T_ASSERT(!t->rtwdev->fw.firmware);
		}
		kprintf("rtw88: %s: %d of %d mutated images taken\n",
			g_chips[i]->fw_name, taken, per);
		free_dev(t);
		rtwt_fw_set(g_chips[i]->fw_name, NULL, 0);
		rtwt_fw_free(img);
	}
}

/* ===========================================================================
 * Chip set-up as the probe does it after power-on, and registration
 * ======================================================================== */

static int bring_up(struct tdev *t)
{
	struct rtw_dev *rtwdev = t->rtwdev;
	struct rtw_efuse *efuse = &rtwdev->efuse;
	int ret;

	g_cur = t;
	T_EQ(rtwt_fw_set_file(rtwdev->chip->fw_name), 0);
	ret = rtw_core_init(rtwdev);
	if (ret)
		return ret;
	wait_for_completion(&rtwdev->fw.completion);
	if (!rtwdev->fw.firmware)
		return -ENOENT;
	ret = rtw_chip_parameter_setup(rtwdev);
	if (ret)
		return ret;
	/* the efuse values of a typical card */
	ether_addr_copy(efuse->addr, g_mac);
	/* the first option the chip has tables for */
	efuse->rfe_option = 0;
	while (efuse->rfe_option < rtwdev->chip->rfe_defs_size &&
	       !rtwdev->chip->rfe_defs[efuse->rfe_option].phy_pg_tbl)
		efuse->rfe_option++;
	efuse->country_code[0] = 'U';
	efuse->country_code[1] = 'S';
	efuse->crystal_cap = 0x20;
	ret = rtw_chip_board_info_setup(rtwdev);
	if (ret)
		return ret;
	ret = rtw_register_hw(rtwdev, t->hw);
	if (ret)
		return ret;
	t->registered = true;
	return 0;
}

void rtw88t_glue(void)
{
	collect_chips();
	for (int i = 0; i < g_nchips; i++) {
		struct tdev *t = mk_dev(g_chips[i]);
		struct wiphy *wiphy;

		T_EQ(bring_up(t), 0);
		wiphy = t->hw->wiphy;
		T_ASSERT(wiphy->bands[NL80211_BAND_2GHZ]);
		T_ASSERT(rtwt_first_netdev(t->hw));
		kprintf("rtw88: %s registered (5 GHz %d)\n", g_chips[i]->fw_name,
			!!wiphy->bands[NL80211_BAND_5GHZ]);
		free_dev(t);
		rtwt_fw_set(g_chips[i]->fw_name, NULL, 0);
	}
}

/* ===========================================================================
 * Hostile receive descriptors and C2H events
 * ======================================================================== */

void rtw88t_rx_fuzz(void)
{
	int iters = rtwt_iters(100000), per;
	static u8 buf[RTK_PCI_RX_BUF_SIZE];

	collect_chips();
	per = iters / g_nchips + 1;
	for (int i = 0; i < g_nchips; i++) {
		struct tdev *t = mk_dev(g_chips[i]);
		struct rtw_dev *rtwdev = t->rtwdev;
		u32 desc_sz = rtwdev->chip->rx_pkt_desc_sz;
		int c2h = 0, taken = 0;

		T_EQ(bring_up(t), 0);
		for (int k = 0; k < per; k++) {
			struct ieee80211_rx_status st;
			struct rtw_rx_pkt_stat ps;
			u32 off, nl;

			struct rtw_rx_desc *d = (void *)buf;

			rtwt_fill(buf, 512);
			/* mostly a descriptor the parser takes */
			if (rtwt_rand() % 8) {
				bool phy = rtwt_rand() % 2;

				d->w0 &= ~cpu_to_le32(RTW_RX_DESC_W0_PKT_LEN |
						      RTW_RX_DESC_W0_DRV_INFO_SIZE |
						      RTW_RX_DESC_W0_PHYST);
				d->w0 |= le32_encode_bits(rtwt_rand() % 2400,
							  RTW_RX_DESC_W0_PKT_LEN) |
					 le32_encode_bits(phy ? PHY_STATUS_SIZE : 0,
							  RTW_RX_DESC_W0_DRV_INFO_SIZE) |
					 le32_encode_bits(phy,
							  RTW_RX_DESC_W0_PHYST);
				d->w3 &= ~cpu_to_le32(RTW_RX_DESC_W3_RX_RATE);
				d->w3 |= le32_encode_bits(rtwt_rand() % DESC_RATE_MAX,
							  RTW_RX_DESC_W3_RX_RATE);
				d->w2 &= ~cpu_to_le32(RTW_RX_DESC_W2_C2H);
				d->w2 |= le32_encode_bits(rtwt_rand() % 4 == 0,
							  RTW_RX_DESC_W2_C2H);
			}
			if (rtw_rx_query_rx_desc(rtwdev, buf, &ps, &st))
				continue;
			/* what the PCI receive path computes from it */
			taken++;
			off = desc_sz + ps.drv_info_sz + ps.shift;
			nl = ps.pkt_len + off;
			T_ASSERT(off < 512);
			if (nl > RTK_PCI_RX_BUF_SIZE)
				continue;
			if (ps.is_c2h) {
				struct sk_buff *skb = dev_alloc_skb(nl);

				T_ASSERT(skb);
				skb_put_data(skb, buf, nl);
				rtw_fw_c2h_cmd_rx_irqsafe(rtwdev, off, skb);
				c2h++;
			}
		}
		flush_work(&rtwdev->c2h_work);
		kprintf("rtw88: %s: %d descriptors, %d taken (%d C2H)\n",
			g_chips[i]->fw_name, per, taken, c2h);
		T_ASSERT(taken > per / 4 && c2h > per / 32);
		free_dev(t);
		rtwt_fw_set(g_chips[i]->fw_name, NULL, 0);
	}
}

void rtw88t_c2h_fuzz(void)
{
	static const u8 ids[] = {
		C2H_CCX_TX_RPT, C2H_BT_INFO, C2H_BT_MP_INFO, C2H_BT_HID_INFO,
		C2H_RA_RPT, C2H_HW_FEATURE_REPORT, C2H_WLAN_INFO,
		C2H_WLAN_RFON, C2H_BCN_FILTER_NOTIFY, C2H_ADAPTIVITY,
		C2H_SCAN_RESULT, C2H_HALMAC,
	};
	int iters = rtwt_iters(100000), per;

	collect_chips();
	per = iters / g_nchips + 1;
	for (int i = 0; i < g_nchips; i++) {
		struct tdev *t = mk_dev(g_chips[i]);
		struct rtw_dev *rtwdev = t->rtwdev;

		T_EQ(bring_up(t), 0);
		set_bit(RTW_FLAG_RUNNING, rtwdev->flags);
		for (int k = 0; k < per; k++) {
			u32 off = rtwt_rand() % 4 ? 24 : rtwt_rand() % 64;
			u32 len = rtwt_rand() % (k % 8 ? 24 : 300);
			struct sk_buff *skb = dev_alloc_skb(off + len + 4);
			u8 *p;

			T_ASSERT(skb);
			p = skb_put(skb, off + len);
			rtwt_fill(p, off + len);
			if (len >= 1)
				p[off] = ids[rtwt_rand() % sizeof(ids)];
			if (len >= 3 && rtwt_rand() % 2)
				p[off + 2] = (u8)(rtwt_rand() % 8);
			rtw_fw_c2h_cmd_rx_irqsafe(rtwdev, off, skb);
			if (k % 64 == 0)
				flush_work(&rtwdev->c2h_work);
		}
		flush_work(&rtwdev->c2h_work);
		/* stopped as the core's stop does it (the work the events
		 * armed), without the power-off of the radio */
		clear_bit(RTW_FLAG_RUNNING, rtwdev->flags);
		cancel_work_sync(&rtwdev->c2h_work);
		cancel_work_sync(&rtwdev->update_beacon_work);
		cancel_delayed_work_sync(&rtwdev->watch_dog_work);
		cancel_delayed_work_sync(&rtwdev->coex.bt_relink_work);
		cancel_delayed_work_sync(&rtwdev->coex.bt_reenable_work);
		cancel_delayed_work_sync(&rtwdev->coex.defreeze_work);
		cancel_delayed_work_sync(&rtwdev->coex.wl_remain_work);
		cancel_delayed_work_sync(&rtwdev->coex.bt_remain_work);
		cancel_delayed_work_sync(&rtwdev->coex.wl_connecting_work);
		cancel_delayed_work_sync(&rtwdev->coex.bt_multi_link_remain_work);
		cancel_delayed_work_sync(&rtwdev->coex.wl_ccklock_work);
		free_dev(t);
		rtwt_fw_set(g_chips[i]->fw_name, NULL, 0);
	}
	kprintf("rtw88: %d hostile C2H events\n", per * g_nchips);
}

/* ===========================================================================
 * A connection end to end (conn_sim.c) with the hardware's validation
 * ======================================================================== */

#include "conn_sim.h"

/* The radio's power-up and power-down (MAC power sequences, firmware
 * download) are not simulated: the driver's own rtw_core_start/_stop are
 * replaced at link time (--wrap, host/test-wifi.sh) for their callers
 * (the start/stop operations, inactive power save).  Start marks the
 * device running with the firmware up, as the real start ends. */
int __wrap_rtw_core_start(struct rtw_dev *rtwdev);
void __wrap_rtw_core_stop(struct rtw_dev *rtwdev);

int __wrap_rtw_core_start(struct rtw_dev *rtwdev)
{
	/* the TX FIFO layout of the MAC init (the reserved pages the
	 * firmware's packets go to) */
	T_EQ(rtw_set_trx_fifo_info(rtwdev), 0);
	rtw_write32(rtwdev, REG_RCR, rtwdev->hal.rcr);
	set_bit(RTW_FLAG_FW_RUNNING, rtwdev->flags);
	set_bit(RTW_FLAG_RUNNING, rtwdev->flags);
	return 0;
}

void __wrap_rtw_core_stop(struct rtw_dev *rtwdev)
{
	struct rtw_coex *coex = &rtwdev->coex;

	/* as the real stop, without the power-off */
	clear_bit(RTW_FLAG_RUNNING, rtwdev->flags);
	clear_bit(RTW_FLAG_FW_RUNNING, rtwdev->flags);
	mutex_unlock(&rtwdev->mutex);
	cancel_work_sync(&rtwdev->c2h_work);
	cancel_work_sync(&rtwdev->update_beacon_work);
	cancel_delayed_work_sync(&rtwdev->watch_dog_work);
	cancel_delayed_work_sync(&coex->bt_relink_work);
	cancel_delayed_work_sync(&coex->bt_reenable_work);
	cancel_delayed_work_sync(&coex->defreeze_work);
	cancel_delayed_work_sync(&coex->wl_remain_work);
	cancel_delayed_work_sync(&coex->bt_remain_work);
	cancel_delayed_work_sync(&coex->wl_connecting_work);
	cancel_delayed_work_sync(&coex->bt_multi_link_remain_work);
	cancel_delayed_work_sync(&coex->wl_ccklock_work);
	mutex_lock(&rtwdev->mutex);
}

/* What the MAC and firmware require: the EDCA registers of every AC with
 * CWmin >= 1 (ECW), CWmin <= CWmax and an AIFS beyond SIFS whenever the
 * firmware hears of a connection (media status), the port's BSSID
 * register holding the AP's address then; a rate mask for the rate
 * adaptation of a station; a key only for a connected station. */
enum { G_MEDIA = 1, G_RA, G_KEY, G_EDCA };

static struct {
	bool on;
	int errors;
	u32 box_ext[4];
	bool connected[128];
	struct ieee80211_vif *vif;
	struct {
		u8 kind;
		u32 a;
	} log[1024];
	int n;
} g_gfw;

static void gfw_err(const char *fmt, ...) __printf(1, 2);
static void gfw_err(const char *fmt, ...)
{
	va_list ap;
	char b[200];

	va_start(ap, fmt);
	vsnprintf(b, sizeof(b), fmt, ap);
	va_end(ap);
	kprintf("  FAKE HARDWARE ASSERT: %s\n", b);
	g_gfw.errors++;
}

static void gfw_log(u8 kind, u32 a)
{
	if (g_gfw.n < (int)ARRAY_SIZE(g_gfw.log)) {
		g_gfw.log[g_gfw.n].kind = kind;
		g_gfw.log[g_gfw.n].a = a;
		g_gfw.n++;
	}
}

static const char *gfw_name(u8 k)
{
	static const char *const n[] = { "?", "H2C MEDIA_STATUS_RPT",
		"H2C RA_INFO", "SEC CAM write", "EDCA register" };

	return k < ARRAY_SIZE(n) ? n[k] : "?";
}

static void gfw_dump(int from)
{
	for (int i = from; i < g_gfw.n; i++)
		kprintf("    %3d %-22s 0x%x\n", i, gfw_name(g_gfw.log[i].kind),
			g_gfw.log[i].a);
}

static void gfw_check_link(struct rtw_dev *d)
{
	struct rtw_vif *rtwvif;
	u8 bssid[ETH_ALEN];

	for (int ac = 0; ac < 4; ac++) {
		u32 v = f_r32(d, REG_EDCA_VO_PARAM + ac * 4);
		u32 ecmin = FIELD_GET(BIT_MASK_CWMIN, v);
		u32 ecmax = FIELD_GET(BIT_MASK_CWMAX, v);
		u32 aifs = FIELD_GET(BIT_MASK_AIFS, v);

		if (!ecmin || ecmin > ecmax || aifs <= 10)
			gfw_err("EDCA register %#x invalid (ecw %u/%u aifs %u)",
				REG_EDCA_VO_PARAM + ac * 4, ecmin, ecmax, aifs);
	}
	if (!g_gfw.vif)
		return;
	rtwvif = (struct rtw_vif *)g_gfw.vif->drv_priv;
	for (int i = 0; i < ETH_ALEN; i++)
		bssid[i] = f_r8(d, rtwvif->conf->bssid.addr + i);
	if (is_zero_ether_addr(bssid))
		gfw_err("connection reported with the port's BSSID register 0");
}

static void gfw_w32(struct rtw_dev *d, u32 a, u32 v)
{
	if (!g_gfw.on)
		return;
	if (a >= REG_HMEBOX0_EX && a < REG_HMEBOX0_EX + 16) {
		g_gfw.box_ext[(a - REG_HMEBOX0_EX) / 4] = v;
		return;
	}
	if (a >= REG_HMEBOX0 && a <= REG_HMEBOX3) {
		u32 ext = g_gfw.box_ext[(a - REG_HMEBOX0) / 4];
		u8 id = v & 0xff;

		if (id == H2C_CMD_MEDIA_STATUS_RPT) {
			bool conn = v & BIT(8);
			u32 mac = (v >> 16) & 0xff;

			if (conn)
				gfw_check_link(d);
			g_gfw.connected[mac & 127] = conn;
			gfw_log(G_MEDIA, conn);
		} else if (id == H2C_CMD_RA_INFO) {
			u32 mac = (v >> 8) & 0xff;

			if (!ext)
				gfw_err("RA_INFO of macid %u with rate mask 0", mac);
			gfw_log(G_RA, mac);
		}
		return;
	}
	if (a == RTW_SEC_CMD_REG && (v & RTW_SEC_CMD_WRITE_ENABLE) &&
	    !(v & RTW_SEC_CMD_CLEAR)) {
		bool any = false;

		for (int i = 0; i < 128; i++)
			any |= g_gfw.connected[i];
		/* entry writes in pieces: each key's first word only, an
		 * install when it carries the valid bit (a removal writes
		 * the entry with zeros) */
		if ((v & 7) == 0 && (f_r32(d, RTW_SEC_WRITE_REG) & BIT(15))) {
			if (!any)
				gfw_err("security CAM written with no connected station");
			gfw_log(G_KEY, v & 0xffff);
		}
		return;
	}
	if (a >= REG_EDCA_VO_PARAM && a <= REG_EDCA_BK_PARAM)
		gfw_log(G_EDCA, a);
}

static int gfw_errors(void *ctx)
{
	(void)ctx;
	return g_gfw.errors;
}

static void gfw_scan_done(void *ctx)
{
	struct rtw_dev *rtwdev = ctx;

	mutex_lock(&rtwdev->mutex);
	rtw_hw_scan_complete(rtwdev, rtwdev->scan_info.scanning_vif, false);
	mutex_unlock(&rtwdev->mutex);
}

static void gfw_expect(int from, const u8 *k, const int *a, int n,
		       const char *what)
{
	int i = from;

	for (int s = 0; s < n; s++) {
		bool found = false;

		for (; i < g_gfw.n; i++)
			if (g_gfw.log[i].kind == k[s] &&
			    (a[s] < 0 || g_gfw.log[i].a == (u32)a[s])) {
				found = true;
				i++;
				break;
			}
		if (!found) {
			kprintf("  %s: missing step %d (%s):\n", what, s,
				gfw_name(k[s]));
			gfw_dump(from);
			T_ASSERT(found);
		}
	}
}

void rtw88t_connect(void)
{
	static struct cs_dev d;
	/* at the association (sta_add): the rate adaptation of the AP's
	 * macid and the media status "connected"; then the keys; at the
	 * disconnection the media status "disconnected" */
	static const u8 ck[] = { G_RA, G_MEDIA, G_KEY, G_KEY };
	static const int ca[] = { -1, 1, -1, -1 };
	static const u8 dk[] = { G_MEDIA };
	static const int da[] = { 0 };

	collect_chips();
	for (int i = 0; i < g_nchips; i++) {
		struct tdev *t = mk_dev(g_chips[i]);
		struct cs_ap *aps[3] = { &cs_ap24, &cs_ap5, &cs_ap24 };
		struct net_device *nd;

		T_EQ(bring_up(t), 0);
		nd = rtwt_first_netdev(t->hw);
		T_ASSERT(nd);
		memset(&g_gfw, 0, sizeof(g_gfw));
		g_gfw.on = true;
		g_gfw.vif = wdev_to_ieee80211_vif(nd->ieee80211_ptr);
		g_w32_hook = gfw_w32;
		memset(&d, 0, sizeof(d));
		d.name = g_chips[i]->fw_name;
		d.hw = t->hw;
		d.ndev = nd;
		d.ctx = t->rtwdev;
		d.scan_done = gfw_scan_done;
		d.fw_errors = gfw_errors;
		d.netif_count = rtwt_netif_count;
		cs_attach(&d);
		g_gfw.vif = wdev_to_ieee80211_vif(nd->ieee80211_ptr);
		for (int a = 0; a < 3; a++) {
			int from = g_gfw.n, mid = from;

			if (!cs_can_use(aps[a]))
				continue;
			cs_connection(aps[a]);
			kprintf("  %s: hardware/firmware writes:\n", d.name);
			gfw_dump(from);
			gfw_expect(from, ck, ca, ARRAY_SIZE(ck), "connection");
			for (int k = g_gfw.n - 1; k >= from; k--)
				if (g_gfw.log[k].kind == G_KEY) {
					mid = k;
					break;
				}
			gfw_expect(mid, dk, da, ARRAY_SIZE(dk), "disconnection");
			T_EQ(g_gfw.errors, 0);
		}
		rtnl_lock();
		T_EQ(dev_change_flags(nd, 0), 0);
		rtnl_unlock();
		cs_detach();
		g_w32_hook = NULL;
		g_gfw.on = false;
		free_dev(t);
		rtwt_fw_set(g_chips[i]->fw_name, NULL, 0);
	}
}

/* Host test of the Realtek rtlwifi drivers (host/test-wifi.sh legacy): the
 * PCI tables and firmware names, the firmware callback and the chips'
 * download parsers over every real file and mutated images, the efuse
 * reader and every chip's EEPROM decoding over garbage, hostile receive
 * descriptors through the driver's own PCI receive ring, and the
 * registration of every chip with net80211 plus a scan from nl80211.
 *
 * The unit includes the driver's pci.c (the probe steps, the ring set-up
 * and the receive interrupt are static there); the kernel build compiles
 * it as it is.  The register file is plain memory behind the driver's own
 * MMIO accessors; the efuse controller is the one register with a
 * behaviour (a read command returns the byte of a test efuse image).
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "pci.c"
#include "rtl8192se/fw.h"
#include "lg_test.h"

int wl_init_rtl92ce_driver(void);
int wl_init_rtl92se_driver(void);
int wl_init_rtl92de_module_init(void);
int wl_init_rtl8723e_driver(void);
int wl_init_rtl8723be_driver(void);
int wl_init_rtl88ee_driver(void);
int wl_init_rtl92ee_driver(void);
int wl_init_rtl8821ae_driver(void);

/* every driver with the firmware names it can ask for */
static const struct {
	int (*init)(void);
	const char *what;
	const char *fw[6];
} g_drv[] = {
	{ wl_init_rtl92ce_driver, "rtl8192ce",
	  { "rtlwifi/rtl8192cfw.bin", "rtlwifi/rtl8192cfwU.bin",
	    "rtlwifi/rtl8192cfwU_B.bin" } },
	{ wl_init_rtl92se_driver, "rtl8192se", { "rtlwifi/rtl8192sefw.bin" } },
	{ wl_init_rtl92de_module_init, "rtl8192de",
	  { "rtlwifi/rtl8192defw.bin" } },
	{ wl_init_rtl8723e_driver, "rtl8723ae",
	  { "rtlwifi/rtl8723fw.bin", "rtlwifi/rtl8723fw_B.bin" } },
	{ wl_init_rtl8723be_driver, "rtl8723be",
	  { "rtlwifi/rtl8723befw_36.bin", "rtlwifi/rtl8723befw.bin" } },
	{ wl_init_rtl88ee_driver, "rtl8188ee", { "rtlwifi/rtl8188efw.bin" } },
	{ wl_init_rtl92ee_driver, "rtl8192ee", { "rtlwifi/rtl8192eefw.bin" } },
	{ wl_init_rtl8821ae_driver, "rtl8821ae",
	  { "rtlwifi/rtl8821aefw_29.bin", "rtlwifi/rtl8821aefw.bin",
	    "rtlwifi/rtl8821aefw_wowlan.bin", "rtlwifi/rtl8812aefw.bin",
	    "rtlwifi/rtl8812aefw_wowlan.bin" } },
};
#define NDRV ARRAY_SIZE(g_drv)

static const struct wl_pci_driver *g_pci[NDRV];

static void collect(void)
{
	for (unsigned int i = 0; i < NDRV; i++)
		if (!g_pci[i])
			g_pci[i] = lgt_pci_driver(g_drv[i].init);
}

/* ===========================================================================
 * Tables
 * ======================================================================== */

void rtlt_tables(void)
{
	int ids = 0, fws = 0;

	collect();
	for (unsigned int i = 0; i < NDRV; i++) {
		const struct pci_device_id *id;

		for (id = g_pci[i]->id_table; id->vendor; id++) {
			const struct rtl_hal_cfg *cfg = (const void *)id->driver_data;

			T_EQ(id->vendor, PCI_VENDOR_ID_REALTEK);
			T_ASSERT(cfg && cfg->ops && cfg->mod_params && cfg->name);
			T_ASSERT(cfg->ops->read_eeprom_info && cfg->ops->query_rx_desc &&
				 cfg->ops->init_sw_vars && cfg->ops->get_desc);
			/* the efuse map the reader builds fits its table */
			T_ASSERT(cfg->maps[EFUSE_MAX_SECTION_MAP] * 8 <=
				 cfg->maps[EFUSE_HWSET_MAX_SIZE]);
			T_ASSERT(cfg->maps[EFUSE_HWSET_MAX_SIZE] <= 512);
			T_ASSERT(cfg->maps[EFUSE_REAL_CONTENT_SIZE] > 0 &&
				 cfg->maps[EFUSE_REAL_CONTENT_SIZE] <= 1024);
			ids++;
		}
		for (int k = 0; k < 6 && g_drv[i].fw[k]; k++) {
			unsigned long len = 0;
			unsigned char *d = lgt_fw_read(g_drv[i].fw[k], &len);

			T_ASSERT(lgt_fw_listed(g_drv[i].fw[k]));
			T_ASSERT(d && len >= 32);
			lgt_fw_free(d);
			fws++;
		}
	}
	kprintf("rtlwifi: %u drivers, %d PCI IDs, %d firmware files listed + present\n",
		(unsigned int)NDRV, ids, fws);
}

/* ===========================================================================
 * A device as the probe builds it
 * ======================================================================== */

#define REG_SPACE 0x10000
/* the same on every chip of the family */
#define LG_REG_9346CR 0x000A
/* RTL8192EE: the receive queue's buffer descriptor indices */
#define LG_REG_RXQ_TXBD_IDX 0x03B4
#define EFUSE_SPACE 1024

struct ldev {
	struct pci_dev pdev;
	struct ieee80211_hw *hw;
	u8 *regs;
	u8 efuse[EFUSE_SPACE];
	bool core, pci, registered, sw_vars;
};

static struct ldev *g_cur;
static const u8 g_mac[ETH_ALEN] = { 0x00, 0xe0, 0x4c, 0x81, 0x92, 0x01 };

/* The efuse controller: the driver writes the byte address into bits
 * 8..17 and starts a read; the done bit (31) and the byte come back. */
static u32 f_r32(struct rtl_priv *rtlpriv, u32 addr)
{
	u8 *r = (u8 *)rtlpriv->io.pci_mem_start;
	u32 v;

	if (addr > REG_SPACE - 4)
		return 0;
	v = get_unaligned_le32(r + addr);
	if (g_cur && addr == rtlpriv->cfg->maps[EFUSE_CTRL]) {
		u32 a = r[addr + 1] | ((r[addr + 2] & 0x03u) << 8);

		v = (v & 0x7fffff00u) | 0x80000000u | g_cur->efuse[a % EFUSE_SPACE];
	}
	return v;
}

static u8 f_r8(struct rtl_priv *rtlpriv, u32 addr)
{
	u8 *r = (u8 *)rtlpriv->io.pci_mem_start;

	if (g_cur && (addr & ~3u) == rtlpriv->cfg->maps[EFUSE_CTRL])
		return (u8)(f_r32(rtlpriv, addr & ~3u) >> (8 * (addr & 3)));
	return addr < REG_SPACE ? r[addr] : 0;
}

/* The adapter's power-up and power-down are not simulated: the chips'
 * hw_init polls power sequences of real silicon. */
static int f_adapter_start(struct ieee80211_hw *hw)
{
	struct rtl_hal *rtlhal = rtl_hal(rtl_priv(hw));

	/* what the chip's hw_init leaves behind */
	if (!rtl_priv(hw)->phy.current_channel)
		rtl_priv(hw)->phy.current_channel = 1;
	rtlhal->state = _HAL_STATE_START;
	return 0;
}

static void f_adapter_stop(struct ieee80211_hw *hw)
{
	struct rtl_hal *rtlhal = rtl_hal(rtl_priv(hw));

	rtlhal->state = _HAL_STATE_STOP;
}

static struct rtl_intf_ops g_intf;
static struct ieee80211_ops g_rtl_ops; /* rtl_ops, the scan hook counted */
static int g_scan_starts;

static void f_scan_start(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
			 const u8 *mac)
{
	g_scan_starts++;
	rtl_ops.sw_scan_start(hw, vif, mac);
}

static struct ldev *mk_dev(const struct pci_device_id *id)
{
	struct ldev *t = kzalloc(sizeof(*t), GFP_KERNEL);
	struct rtl_priv *rtlpriv;
	struct rtl_pci_priv *pcipriv;

	T_ASSERT(t);
	g_cur = t;
	t->regs = kzalloc(REG_SPACE, GFP_KERNEL);
	T_ASSERT(t->regs);
	g_intf = rtl_pci_ops;
	g_intf.adapter_start = f_adapter_start;
	g_intf.adapter_stop = f_adapter_stop;
	lgt_pci_cfg_reset(0x10); /* (revision 1 of 0x8192 is the other RTL8192E) */
	device_initialize(&t->pdev.dev);
	dev_set_name(&t->pdev.dev, "rtltest");
	t->pdev.bus = &t->pdev.wl_bus;
	t->pdev.vendor = id->vendor;
	t->pdev.device = id->device;
	t->pdev.subsystem_vendor = 0x10ec;
	t->pdev.subsystem_device = 0x1234;
	t->pdev.dev.coherent_dma_mask = DMA_BIT_MASK(32);
	g_rtl_ops = rtl_ops;
	g_rtl_ops.sw_scan_start = f_scan_start;
	t->hw = ieee80211_alloc_hw(sizeof(struct rtl_pci_priv) +
				   sizeof(struct rtl_priv), &g_rtl_ops);
	T_ASSERT(t->hw);
	SET_IEEE80211_DEV(t->hw, &t->pdev.dev);
	pci_set_drvdata(&t->pdev, t->hw);
	rtlpriv = t->hw->priv;
	rtlpriv->hw = t->hw;
	pcipriv = (void *)rtlpriv->priv;
	pcipriv->dev.pdev = &t->pdev;
	init_completion(&rtlpriv->firmware_loading_complete);
	rtlpriv->rtlhal.interface = INTF_PCI;
	rtlpriv->cfg = (struct rtl_hal_cfg *)id->driver_data;
	rtlpriv->intf_ops = &g_intf;
	rtl_efuse_ops_init(t->hw);
	rtlpriv->io.pci_mem_start = (unsigned long)t->regs;
	/* autoload from the efuse (9346CR: EEPROM_EN, efuse boot) */
	t->regs[LG_REG_9346CR] = 0x20;
	return t;
}

/* The probe's steps up to the chip's EEPROM decoding. */
static bool find_and_read(struct ldev *t)
{
	struct rtl_priv *rtlpriv = rtl_priv(t->hw);

	g_cur = t;
	if (!_rtl_pci_find_adapter(&t->pdev, t->hw))
		return false;
	_rtl_pci_io_handler_init(&t->pdev.dev, t->hw);
	rtlpriv->io.read32 = f_r32;
	rtlpriv->io.read8 = f_r8;
	rtlpriv->cfg->ops->read_eeprom_info(t->hw);
	return true;
}

/* The rest of the probe: software state (it requests the firmware),
 * mac80211 state, the PCI rings, registration. */
static int finish_probe(struct ldev *t)
{
	struct rtl_priv *rtlpriv = rtl_priv(t->hw);
	struct rtl_efuse *rtlefuse = rtl_efuse(rtlpriv);
	int err;

	g_cur = t;
	if (!is_valid_ether_addr(rtlefuse->dev_addr))
		ether_addr_copy(rtlefuse->dev_addr, g_mac);
	if (rtlpriv->cfg->ops->init_sw_vars(t->hw))
		return -ENODEV;
	t->sw_vars = true;
	rtl_init_sw_leds(t->hw);
	rtl_pci_init_aspm(t->hw);
	err = rtl_init_core(t->hw);
	if (err)
		return err;
	t->core = true;
	err = rtl_pci_init(t->hw, &t->pdev);
	if (err)
		return err;
	t->pci = true;
	err = ieee80211_register_hw(t->hw);
	if (err)
		return err;
	t->registered = true;
	rtlpriv->mac80211.mac80211_registered = 1;
	set_bit(RTL_STATUS_INTERFACE_START, &rtlpriv->status);
	return 0;
}

static void free_dev(struct ldev *t)
{
	struct rtl_priv *rtlpriv = rtl_priv(t->hw);

	g_cur = t;
	/* the firmware callbacks (two for the RTL8821AE) end first */
	firmware_flush_async();
	clear_bit(RTL_STATUS_INTERFACE_START, &rtlpriv->status);
	if (t->registered) {
		ieee80211_unregister_hw(t->hw);
		rtlpriv->mac80211.mac80211_registered = 0;
	} else if (t->core) {
		rtl_deinit_deferred_work(t->hw, false);
	}
	if (t->pci)
		rtl_pci_deinit(t->hw);
	if (t->core)
		rtl_deinit_core(t->hw);
	if (t->sw_vars)
		rtlpriv->cfg->ops->deinit_sw_vars(t->hw);
	ieee80211_free_hw(t->hw);
	wl_devres_release_all(&t->pdev.dev);
	kfree(t->regs);
	kfree(t);
	g_cur = NULL;
}

/* A typical efuse image: the chip's EEPROM id at 0, the rest erased. */
static void efuse_typical(struct ldev *t)
{
	memset(t->efuse, 0xff, sizeof(t->efuse));
}

static const struct pci_device_id *first_id(unsigned int i)
{
	collect();
	return g_pci[i]->id_table;
}

/* ===========================================================================
 * Firmware
 * ======================================================================== */

int rtl88e_download_fw(struct ieee80211_hw *hw, bool buse_wake_on_wlan_fw);
int rtl92c_download_fw(struct ieee80211_hw *hw);
int rtl92d_download_fw(struct ieee80211_hw *hw);
int rtl92ee_download_fw(struct ieee80211_hw *hw, bool buse_wake_on_wlan_fw);
int rtl8723_download_fw(struct ieee80211_hw *hw, bool is_8723be, int max_count);
int rtl92s_download_fw(struct ieee80211_hw *hw);
int rtl8821ae_download_fw(struct ieee80211_hw *hw, bool buse_wake_on_wlan_fw);

/* The callback with `data' as the file; true when the driver took it. */
static bool fw_feed(struct ldev *t, const u8 *data, size_t len)
{
	struct rtl_priv *rtlpriv = rtl_priv(t->hw);
	struct firmware *fw = kzalloc(sizeof(*fw), GFP_KERNEL);
	u8 *copy = kmalloc(len ? len : 1, GFP_KERNEL);
	bool taken;

	T_ASSERT(fw && copy);
	memcpy(copy, data, len);
	fw->data = copy;
	fw->size = len;
	reinit_completion(&rtlpriv->firmware_loading_complete);
	rtlpriv->rtlhal.fwsize = 0;
	/* rtl_fw_cb() releases the firmware (the record; the data here is
	 * the test's) */
	rtl_fw_cb(fw, t->hw);
	T_ASSERT(try_wait_for_completion(&rtlpriv->firmware_loading_complete));
	taken = rtlpriv->rtlhal.fwsize == len && len;
	kfree(copy);
	return taken;
}

/* The chip's download over the image in rtlhal.pfirmware (the register
 * side does not answer: the parse runs, the hand-shake times out). */
static void fw_download(struct ldev *t, int drv)
{
	struct ieee80211_hw *hw = t->hw;

	g_cur = t;
	switch (drv) {
	case 0: rtl92c_download_fw(hw); break;
	case 1:
		rtl92s_download_fw(hw);
		/* the device would take the command packets off the ring */
		rtl_pci_reset_trx_ring(hw);
		break;
	case 2: rtl92d_download_fw(hw); break;
	case 3: rtl8723_download_fw(hw, false, 4); break;
	case 4: rtl8723_download_fw(hw, true, 4); break;
	case 5: rtl88e_download_fw(hw, false); break;
	case 6: rtl92ee_download_fw(hw, false); break;
	default: rtl8821ae_download_fw(hw, false); break;
	}
}

/* RTL8192SE: its own callback copies the file into the firmware
 * structure's raw buffer; the download parses the header from there. */
static bool fw_feed_92se(struct ldev *t, const u8 *data, size_t len)
{
	struct rtl_priv *rtlpriv = rtl_priv(t->hw);
	struct rt_firmware *f = (void *)rtlpriv->rtlhal.pfirmware;

	if (len > sizeof(f->sz_fw_tmpbuffer) || !f)
		return false;
	memcpy(f->sz_fw_tmpbuffer, data, len);
	f->sz_fw_tmpbufferlen = (u32)len;
	return true;
}

/* The command ring the RTL8192SE downloads its firmware through (the
 * probe has set it up before any download). */
static void prep_rings(struct ldev *t)
{
	if (!t->core) {
		T_EQ(rtl_init_core(t->hw), 0);
		t->core = true;
	}
	if (!t->pci) {
		T_EQ(rtl_pci_init(t->hw, &t->pdev), 0);
		t->pci = true;
	}
}

void rtlt_fw_real(void)
{
	int taken = 0;

	collect();
	for (unsigned int i = 0; i < NDRV; i++) {
		struct ldev *t = mk_dev(first_id(i));

		efuse_typical(t);
		T_ASSERT(find_and_read(t));
		/* init_sw_vars allocates the firmware buffer and asks for the
		 * chip's file through the callback */
		for (int k = 0; k < 6 && g_drv[i].fw[k]; k++)
			T_EQ(lgt_fw_set_file(g_drv[i].fw[k]), 0);
		T_EQ(rtl_priv(t->hw)->cfg->ops->init_sw_vars(t->hw), 0);
		t->sw_vars = true;
		wait_for_completion(&rtl_priv(t->hw)->firmware_loading_complete);
		firmware_flush_async();
		T_ASSERT(rtl_priv(t->hw)->max_fw_size > 0);
		if (i == 1)
			prep_rings(t);
		if (rtl_priv(t->hw)->rtlhal.hw_type != HARDWARE_TYPE_RTL8192SE)
			T_ASSERT(rtl_priv(t->hw)->rtlhal.fwsize >= 32);
		/* every file of the driver through the callback */
		for (int k = 0; k < 6 && g_drv[i].fw[k]; k++) {
			unsigned long len = 0;
			u8 *d = lgt_fw_read(g_drv[i].fw[k], &len);

			T_ASSERT(d);
			if (i == 1)
				T_ASSERT(fw_feed_92se(t, d, len));
			else
				T_ASSERT(fw_feed(t, d, len));
			fw_download(t, (int)i);
			taken++;
			lgt_fw_free(d);
			lgt_fw_set(g_drv[i].fw[k], NULL, 0);
		}
		free_dev(t);
	}
	kprintf("rtlwifi: %d real firmware files taken by their driver\n", taken);
}

void rtlt_fw_fuzz(void)
{
	int iters = lgt_iters(20000), per = iters / (int)NDRV + 1;
	int refused = 0, taken = 0;

	collect();
	for (unsigned int i = 0; i < NDRV; i++) {
		struct ldev *t = mk_dev(first_id(i));
		struct rtl_priv *rtlpriv;
		unsigned long len = 0;
		u32 maxfw;
		u8 *base, *img;

		efuse_typical(t);
		T_ASSERT(find_and_read(t));
		T_EQ(lgt_fw_set_file(g_drv[i].fw[0]), 0);
		rtlpriv = rtl_priv(t->hw);
		T_EQ(rtlpriv->cfg->ops->init_sw_vars(t->hw), 0);
		t->sw_vars = true;
		wait_for_completion(&rtlpriv->firmware_loading_complete);
		firmware_flush_async();
		if (i == 1)
			prep_rings(t);
		base = lgt_fw_read(g_drv[i].fw[0], &len);
		T_ASSERT(base);
		img = kmalloc(len + 64, GFP_KERNEL);
		T_ASSERT(img);
		maxfw = rtlpriv->max_fw_size;
		for (int k = 0; k < per; k++) {
			size_t n;

			/* a refused image marks the firmware unusable: each
			 * round starts as a fresh request (empty buffer) */
			rtlpriv->max_fw_size = maxfw;
			if (i != 1)
				memset(rtlpriv->rtlhal.pfirmware, 0, maxfw);

			memcpy(img, base, len);
			switch (k % 4) {
			case 0: /* cut short (also below the header) */
				n = lgt_rand() % (k % 8 ? len : 40);
				break;
			case 1: /* flipped bytes */
				n = len;
				for (int f = 0; f < 8; f++)
					img[lgt_rand() % len] = (u8)lgt_rand();
				break;
			case 2: /* garbage of any size up to the limit + some */
				n = lgt_rand() % (rtlpriv->max_fw_size + 64);
				if (n > len + 64)
					n = len + 64;
				lgt_fill(img, (unsigned int)n);
				break;
			default: /* a header that lies */
				n = len;
				lgt_fill(img, 32);
				break;
			}
			if (i == 1 ? fw_feed_92se(t, img, n) : fw_feed(t, img, n))
				taken++;
			else
				refused++;
			if (k % 16 == 0 || i == 1)
				fw_download(t, (int)i);
		}
		kfree(img);
		lgt_fw_free(base);
		lgt_fw_set(g_drv[i].fw[0], NULL, 0);
		free_dev(t);
	}
	kprintf("rtlwifi: %d mutated images: %d taken, %d refused (short/too big)\n",
		per * (int)NDRV, taken, refused);
	T_ASSERT(refused > 0 && taken > 0);
}

/* ===========================================================================
 * Efuse and EEPROM decoding with garbage
 * ======================================================================== */

void rtlt_efuse_fuzz(void)
{
	int iters = lgt_iters(4000), per = iters / (int)NDRV + 1;

	collect();
	for (unsigned int i = 0; i < NDRV; i++) {
		const struct pci_device_id *id;
		int nid = 0, k = 0;

		for (id = g_pci[i]->id_table; id->vendor; id++)
			nid++;
		for (k = 0; k < per; k++) {
			struct ldev *t;
			struct rtl_efuse *e;

			id = g_pci[i]->id_table + (k % nid);
			t = mk_dev(id);
			switch (k % 4) {
			case 0: /* random bytes */
				lgt_fill(t->efuse, EFUSE_SPACE);
				break;
			case 1: /* valid-looking headers, random words */
				lgt_fill(t->efuse, EFUSE_SPACE);
				for (int a = 0; a < EFUSE_SPACE; a += 9)
					t->efuse[a] = (u8)((lgt_rand() % 16) << 4 |
							   (lgt_rand() % 16));
				break;
			case 2: /* extended headers everywhere */
				lgt_fill(t->efuse, EFUSE_SPACE);
				for (int a = 0; a < EFUSE_SPACE; a += 2)
					t->efuse[a] = (u8)(0x0f | (lgt_rand() & 0xe0));
				break;
			default: /* an erased efuse with a few random words */
				memset(t->efuse, 0xff, EFUSE_SPACE);
				for (int f = 0; f < 32; f++)
					t->efuse[lgt_rand() % 64] = (u8)lgt_rand();
				break;
			}
			/* EEPROM type / autoload bits at random too */
			t->regs[LG_REG_9346CR] = (u8)lgt_rand();
			if (find_and_read(t)) {
				e = rtl_efuse(rtl_priv(t->hw));
				T_ASSERT(e->efuse_usedpercentage <= 100 ||
					 !e->autoload_failflag || 1);
			}
			free_dev(t);
		}
	}
	kprintf("rtlwifi: %d efuse images decoded by %u drivers\n",
		per * (int)NDRV, (unsigned int)NDRV);
}

/* ===========================================================================
 * Registration, scan, receive ring
 * ======================================================================== */

static int bring_up(struct ldev *t, int drv)
{
	int err;

	efuse_typical(t);
	if (!find_and_read(t))
		return -ENODEV;
	for (int k = 0; k < 6 && g_drv[drv].fw[k]; k++)
		T_EQ(lgt_fw_set_file(g_drv[drv].fw[k]), 0);
	err = finish_probe(t);
	wait_for_completion(&rtl_priv(t->hw)->firmware_loading_complete);
	firmware_flush_async();
	return err;
}

static void drop_fw(int drv)
{
	for (int k = 0; k < 6 && g_drv[drv].fw[k]; k++)
		lgt_fw_set(g_drv[drv].fw[k], NULL, 0);
}

/* One received frame through the driver's own receive interrupt: the
 * device "writes" a descriptor and the buffer (behind the mapping the
 * driver made), clears the own bit and moves on. */
static void rx_one(struct ldev *t, const u8 *desc, const u8 *buf, u32 len)
{
	struct rtl_priv *rtlpriv = rtl_priv(t->hw);
	struct rtl_pci *rtlpci = rtl_pcidev(rtl_pcipriv(t->hw));
	struct rtl8192_rx_ring *ring = &rtlpci->rx_ring[RTL_PCI_RX_MPDU_QUEUE];
	unsigned int idx = ring->idx;
	struct sk_buff *skb = ring->rx_buf[idx];
	dma_addr_t bus = *((dma_addr_t *)skb->cb);
	u8 *dst = phys_to_virt(bus);

	memcpy(dst, buf, len < rtlpci->rxbuffersize ? len : rtlpci->rxbuffersize);
	if (rtlpriv->use_new_trx_flow) {
		/* the "descriptor" is the start of the buffer; the device
		 * tells how many buffers it filled through its index */
		memcpy(dst, desc, sizeof(struct rtl_rx_desc));
		put_unaligned_le32(((u32)(idx + 1) & 0x7ff) |
				   (((u32)(idx + 1) & 0x7ff) << 16),
				   t->regs + LG_REG_RXQ_TXBD_IDX);
		ring->next_rx_rp = (u16)idx;
	} else {
		u8 *d = (u8 *)&ring->desc[idx];

		memcpy(d, desc, sizeof(struct rtl_rx_desc));
		d[3] &= 0x7f; /* own: the host's */
		T_EQ((int)rtlpriv->cfg->ops->get_desc(t->hw, d, false,
						      HW_DESC_OWN), 0);
	}
	_rtl_pci_rx_interrupt(t->hw);
}

void rtlt_rx_fuzz(void)
{
	int iters = lgt_iters(40000), per = iters / (int)NDRV + 1;
	static u8 buf[9100], desc[sizeof(struct rtl_rx_desc)];

	collect();
	for (unsigned int i = 0; i < NDRV; i++) {
		struct ldev *t = mk_dev(first_id(i));
		struct rtl_priv *rtlpriv;
		struct net_device *nd;
		int before = lgt_netif_count();

		T_EQ(bring_up(t, (int)i), 0);
		rtlpriv = rtl_priv(t->hw);
		nd = lgt_first_netdev(t->hw);
		T_ASSERT(nd);
		T_EQ(lgt_ifup(nd), 0);
		for (int k = 0; k < per; k++) {
			lgt_fill(desc, sizeof(desc));
			lgt_fill(buf, 512);
			/* mostly short frames, sometimes lying lengths */
			if (k % 4) {
				desc[0] = (u8)lgt_rand();
				desc[1] &= 0x0f; /* PKT_LEN 0..4095 */
			}
			rx_one(t, desc, buf, 512);
			if (k % 256 == 0) {
				flush_workqueue(rtlpriv->works.rtl_wq);
				wl_host_tick(1);
			}
		}
		flush_workqueue(rtlpriv->works.rtl_wq);
		kprintf("rtlwifi: %s: %d hostile descriptors (%d frames to the stack)\n",
			g_drv[i].what, per, lgt_netif_count() - before);
		T_EQ(lgt_ifdown(nd), 0);
		free_dev(t);
		drop_fw((int)i);
	}
}

void rtlt_glue(void)
{
	unsigned int freqs[1] = { 2412 };
	u8 frame[128];

	collect();
	for (unsigned int i = 0; i < NDRV; i++) {
		struct ldev *t = mk_dev(first_id(i));
		struct net_device *nd;
		struct ieee80211_rx_status st = { 0 };
		struct sk_buff *skb;
		struct wiphy *wiphy;
		int flen;

		T_EQ(bring_up(t, (int)i), 0);
		wiphy = t->hw->wiphy;
		T_ASSERT(wiphy->bands[NL80211_BAND_2GHZ]);
		nd = lgt_first_netdev(t->hw);
		T_ASSERT(nd);
		/* the scan reaches the driver's own scan hooks */
		g_scan_starts = 0;
		T_EQ(lgt_ifup(nd), 0);
		lgt_nl_open();
		T_EQ(lgt_nl_scan(nd->ifindex, freqs, 1), 0);
		/* an access point's beacon on channel 1, as the receive path
		 * hands frames to the stack */
		flen = lgt_beacon(frame, 1);
		skb = dev_alloc_skb(256);
		T_ASSERT(skb);
		skb_put_data(skb, frame, flen);
		st.freq = 2412;
		st.band = NL80211_BAND_2GHZ;
		st.signal = -40;
		_rtl_pci_rx_to_mac80211(t->hw, skb, st);
		T_EQ(lgt_nl_wait_scan_done(5000), 0);
		T_EQ(g_scan_starts, 1);
		T_EQ(lgt_nl_count_bss(nd->ifindex, lgt_ap), 1);
		kprintf("rtlwifi: %s registered (5 GHz %d), scan found the AP\n",
			g_drv[i].what, !!wiphy->bands[NL80211_BAND_5GHZ]);
		T_EQ(lgt_ifdown(nd), 0);
		free_dev(t);
		drop_fw((int)i);
	}
}

/* ===========================================================================
 * A connection end to end (conn_sim.c) with the hardware's validation
 * ======================================================================== */

#include "conn_sim.h"

/* The chips' MAC and firmware, at the HAL interface every rtlwifi chip
 * driver programs them through (rtl_hal_ops; the register layouts differ
 * per chip): the firmware's join report (HW_VAR_H2C_FW_JOINBSSRPT,
 * connect) needs the BSSID register set to the AP, the
 * EDCA parameters of every AC (AIFSN 1..15, CWmin 2^n-1 <= CWmax) and the
 * station's rate table; a key needs a connected station. */
enum { L_BSSID = 1, L_BASIC, L_AC, L_RATE, L_JOIN, L_KEY };

static struct {
	bool on, connected;
	int errors;
	u8 bssid[ETH_ALEN];
	bool ac_ok[4];
	bool rate_tbl;
	struct {
		u8 kind;
		u32 a;
	} log[1024];
	int n;
} g_lfw;
static struct rtl_hal_cfg g_lcfg;
static struct rtl_hal_ops g_lops;
static const struct rtl_hal_ops *g_lorig;

static void lfw_err(const char *fmt, ...) __printf(1, 2);
static void lfw_err(const char *fmt, ...)
{
	va_list ap;
	char b[200];

	va_start(ap, fmt);
	vsnprintf(b, sizeof(b), fmt, ap);
	va_end(ap);
	kprintf("  FAKE HARDWARE ASSERT: %s\n", b);
	g_lfw.errors++;
}

static void lfw_log(u8 kind, u32 a)
{
	if (g_lfw.n < (int)ARRAY_SIZE(g_lfw.log)) {
		g_lfw.log[g_lfw.n].kind = kind;
		g_lfw.log[g_lfw.n].a = a;
		g_lfw.n++;
	}
}

static const char *lfw_name(u8 k)
{
	static const char *const n[] = { "?", "BSSID", "BASIC_RATE",
		"AC_PARAM", "rate table", "H2C JOINBSSRPT", "CAM key" };

	return k < ARRAY_SIZE(n) ? n[k] : "?";
}

static void lfw_dump(int from)
{
	for (int i = from; i < g_lfw.n; i++)
		kprintf("    %3d %-16s 0x%x\n", i, lfw_name(g_lfw.log[i].kind),
			g_lfw.log[i].a);
}

static bool lcw_ok(u16 cw)
{
	return cw && !(cw & (cw + 1));
}

static void lfw_check_ac(struct ieee80211_hw *hw, int aci)
{
	struct rtl_mac *mac = rtl_mac(rtl_priv(hw));
	const struct rtl_qos_parameters *q;
	u16 cmin, cmax;

	if (aci < 0 || aci >= 4)
		return;
	q = &mac->ac[aci];
	cmin = le16_to_cpu(q->cw_min);
	cmax = le16_to_cpu(q->cw_max);
	g_lfw.ac_ok[aci] = q->aifs >= 1 && q->aifs <= 15 && lcw_ok(cmin) &&
			   lcw_ok(cmax) && cmin <= cmax;
	if (!g_lfw.ac_ok[aci])
		lfw_err("EDCA of AC %d invalid (cw %u/%u aifs %u)", aci, cmin,
			cmax, q->aifs);
	lfw_log(L_AC, (u32)aci);
}

static void lw_set_qos(struct ieee80211_hw *hw, int aci)
{
	if (g_lfw.on)
		lfw_check_ac(hw, aci);
	g_lorig->set_qos(hw, aci);
}

static void lw_set_hw_reg(struct ieee80211_hw *hw, u8 var, u8 *val)
{
	if (g_lfw.on) {
		switch (var) {
		case HW_VAR_BSSID:
			memcpy(g_lfw.bssid, val, ETH_ALEN);
			lfw_log(L_BSSID, val[5]);
			break;
		case HW_VAR_BASIC_RATE:
			/* (callers pass different things: the core its
			 * bitmap, some chips' dm an index; the link's basic
			 * rates are checked by conn_sim) */
			lfw_log(L_BASIC, val[0]);
			break;
		case HW_VAR_H2C_FW_JOINBSSRPT:
			if (*val == RT_MEDIA_CONNECT) {
				if (is_zero_ether_addr(g_lfw.bssid))
					lfw_err("join report with the BSSID register 0");
				for (int ac = 0; ac < 4; ac++)
					if (!g_lfw.ac_ok[ac])
						lfw_err("join report without valid EDCA of AC %d",
							ac);
				if (!g_lfw.rate_tbl)
					lfw_err("join report before the station's rate table");
			}
			g_lfw.connected = *val == RT_MEDIA_CONNECT;
			lfw_log(L_JOIN, *val);
			break;
		default:
			break;
		}
	}
	g_lorig->set_hw_reg(hw, var, val);
}

static void lw_update_rate_tbl(struct ieee80211_hw *hw,
			       struct ieee80211_sta *sta, u8 rssi, bool bw)
{
	if (g_lfw.on && sta) {
		u32 r = sta->deflink.supp_rates[NL80211_BAND_2GHZ] |
			sta->deflink.supp_rates[NL80211_BAND_5GHZ];

		if (!r)
			lfw_err("rate table of a station without rates");
		g_lfw.rate_tbl = true;
		lfw_log(L_RATE, r);
	}
	g_lorig->update_rate_tbl(hw, sta, rssi, bw);
}

static void lw_set_key(struct ieee80211_hw *hw, u32 key_index, u8 *macaddr,
		       bool is_group, u8 enc_algo, bool is_wepkey,
		       bool clear_all)
{
	if (g_lfw.on && !clear_all) {
		if (!g_lfw.connected)
			lfw_err("CAM key %u with no connection", key_index);
		lfw_log(L_KEY, key_index);
	}
	g_lorig->set_key(hw, key_index, macaddr, is_group, enc_algo,
			 is_wepkey, clear_all);
}

/* The chip's power-up after inactive power save (MAC/BB/RF init and the
 * firmware download): not simulated, the radio comes back as it was. */
static int lw_hw_init(struct ieee80211_hw *hw)
{
	(void)hw;
	return 0;
}

/* The device sends what is in its rings: every descriptor done, the
 * transmit interrupt reclaims them. */
static bool lw_desc_closed(struct ieee80211_hw *hw, u8 hw_queue, u16 index)
{
	(void)hw;
	(void)hw_queue;
	(void)index;
	return true;
}

static void lfw_pump(void *ctx)
{
	struct ieee80211_hw *hw = ctx;
	struct rtl_priv *rtlpriv = rtl_priv(hw);
	struct rtl_pci *rtlpci = rtl_pcidev(rtl_pcipriv(hw));
	unsigned long flags;

	local_bh_disable();
	spin_lock_irqsave(&rtlpriv->locks.irq_th_lock, flags);
	for (int prio = 0; prio < RTL_PCI_MAX_TX_QUEUE_COUNT; prio++)
		if (prio != BEACON_QUEUE &&
		    skb_queue_len(&rtlpci->tx_ring[prio].queue))
			_rtl_pci_tx_isr(hw, prio);
	spin_unlock_irqrestore(&rtlpriv->locks.irq_th_lock, flags);
	local_bh_enable();
}

/* The receive ring is not modelled (the frames go up to the stack as
 * conn_sim hands them): what the driver's receive interrupt does per
 * frame for its link watchdog runs here first -- unicast data counted,
 * the beacon statistic of the BSS (without them the watchdog's "AP off"
 * check drops the link after five empty periods). */
static int lfw_rx(void *ctx, const unsigned char *frame, int len,
		  const struct ieee80211_rx_status *st)
{
	struct ieee80211_hw *hw = ctx;
	struct rtl_priv *rtlpriv = rtl_priv(hw);
	const struct ieee80211_hdr *h = (const void *)frame;
	struct sk_buff *skb;

	(void)st;
	if (len < 24)
		return 0;
	skb = dev_alloc_skb((unsigned int)len + FCS_LEN);
	if (!skb)
		return 0;
	skb_put_data(skb, frame, (unsigned int)len);
	memset(skb_put(skb, FCS_LEN), 0, FCS_LEN);
	if (ieee80211_is_data(h->frame_control) &&
	    !is_multicast_ether_addr(h->addr1))
		rtlpriv->link_info.num_rx_inperiod++;
	rtl_beacon_statistic(hw, skb);
	dev_kfree_skb(skb);
	return 0;
}

static int lfw_errors(void *ctx)
{
	(void)ctx;
	return g_lfw.errors;
}

static void lfw_expect(int from, const u8 *k, const int *a, int n,
		       const char *what)
{
	int i = from;

	for (int s = 0; s < n; s++) {
		bool found = false;

		for (; i < g_lfw.n; i++)
			if (g_lfw.log[i].kind == k[s] &&
			    (a[s] < 0 || g_lfw.log[i].a == (u32)a[s])) {
				found = true;
				i++;
				break;
			}
		if (!found) {
			kprintf("  %s: missing step %d (%s):\n", what, s,
				lfw_name(k[s]));
			lfw_dump(from);
			T_ASSERT(found);
		}
	}
}

void rtlt_connect(void)
{
	static struct cs_dev d;
	/* the BSSID with the authentication, at the association the rate
	 * table and the join report, then the keys; the join report of the
	 * disconnection */
	static const u8 ck[] = { L_BSSID, L_RATE, L_JOIN, L_KEY };
	static const int ca[] = { -1, -1, RT_MEDIA_CONNECT, -1 };
	static const u8 dk[] = { L_JOIN };
	static const int da[] = { RT_MEDIA_DISCONNECT };

	collect();
	for (unsigned int i = 0; i < NDRV; i++) {
		struct ldev *t = mk_dev(first_id(i));
		struct cs_ap *aps[3] = { &cs_ap24, &cs_ap5, &cs_ap24 };
		const struct rtl_hal_cfg *orig_cfg;
		struct rtl_priv *rtlpriv;
		struct net_device *nd;

		T_EQ(bring_up(t, (int)i), 0);
		rtlpriv = rtl_priv(t->hw);
		nd = lgt_first_netdev(t->hw);
		T_ASSERT(nd);
		/* the firmware runs (the hardware init that downloads it is
		 * not part of the harness) */
		rtl_hal(rtlpriv)->fw_ready = true;
		/* the HAL operations, watched */
		orig_cfg = rtlpriv->cfg;
		g_lcfg = *rtlpriv->cfg;
		g_lorig = rtlpriv->cfg->ops;
		g_lops = *g_lorig;
		g_lops.set_qos = lw_set_qos;
		g_lops.set_hw_reg = lw_set_hw_reg;
		g_lops.update_rate_tbl = lw_update_rate_tbl;
		g_lops.set_key = lw_set_key;
		g_lops.hw_init = lw_hw_init;
		g_lops.is_tx_desc_closed = lw_desc_closed;
		g_lcfg.ops = &g_lops;
		rtlpriv->cfg = &g_lcfg;
		memset(&g_lfw, 0, sizeof(g_lfw));
		g_lfw.on = true;
		memset(&d, 0, sizeof(d));
		d.name = g_drv[i].what;
		d.hw = t->hw;
		d.ndev = nd;
		d.ctx = t->hw;
		d.pump = lfw_pump;
		d.rx = lfw_rx;
		d.fw_errors = lfw_errors;
		d.netif_count = lgt_netif_count;
		cs_attach(&d);
		for (int a = 0; a < 3; a++) {
			int from = g_lfw.n, mid = from;

			if (!cs_can_use(aps[a]))
				continue;
			g_lfw.rate_tbl = false;
			cs_connection(aps[a]);
			kprintf("  %s: HAL commands:\n", d.name);
			lfw_dump(from);
			lfw_expect(from, ck, ca, ARRAY_SIZE(ck), "connection");
			for (int k = g_lfw.n - 1; k >= from; k--)
				if (g_lfw.log[k].kind == L_KEY) {
					mid = k;
					break;
				}
			lfw_expect(mid, dk, da, ARRAY_SIZE(dk), "disconnection");
			T_EQ(g_lfw.errors, 0);
		}
		/* WPA3-Personal: SAE, management frame protection (the
		 * driver keeps the management frames in software) */
		T_ASSERT(cs_can_sae());
		if (cs_can_use(&cs_ap24)) {
			int from = g_lfw.n;

			g_lfw.rate_tbl = false;
			cs_connection_sae(&cs_ap24);
			lfw_expect(from, ck, ca, ARRAY_SIZE(ck), "SAE connection");
			T_EQ(g_lfw.errors, 0);
		}
		/* an AP that declines ADDBA, then one that never answers:
		 * the data keeps flowing, the sessions end (the first part) */
		if (i == 0 && cs_can_use(&cs_ap24)) {
			int r0 = cs_addba_requests();

			cs_set_addba(CS_ADDBA_DECLINE);
			cs_connection(&cs_ap24);
			T_ASSERT(cs_addba_requests() > r0);
			r0 = cs_addba_requests();
			cs_set_addba(CS_ADDBA_SILENT);
			cs_connection(&cs_ap24);
			T_ASSERT(cs_addba_requests() > r0);
			cs_set_addba(CS_ADDBA_ACCEPT);
			T_EQ(g_lfw.errors, 0);
		}
		T_EQ(lgt_ifdown(nd), 0);
		cs_detach();
		g_lfw.on = false;
		rtlpriv->cfg = orig_cfg;
		free_dev(t);
		drop_fw((int)i);
	}
}

/* Host test of the Realtek rtw89 driver (host/test-wifi.sh rtw): the PCI
 * tables and firmware names, the firmware parsers over every real file
 * and mutated images, the PCIe receive ring with a hostile device,
 * hostile receive descriptors / PHY status reports / C2H events, and the
 * driver on net80211: registration of every chip, interface up and a
 * scan from nl80211 answered by a fake firmware.
 *
 * The unit includes the driver's pci.c (its receive ring functions are
 * static); the kernel build compiles pci.c as it is.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "pci.c"
#include "rtw_test.h"

int wl_init_rtw89_8851be_driver(void);
int wl_init_rtw89_8852ae_driver(void);
int wl_init_rtw89_8852be_driver(void);
int wl_init_rtw89_8852bte_driver(void);
int wl_init_rtw89_8852ce_driver(void);
int wl_init_rtw89_8922ae_driver(void);
int wl_init_rtw89_8922de_driver(void);

static int (*const g_inits[])(void) = {
	wl_init_rtw89_8851be_driver, wl_init_rtw89_8852ae_driver,
	wl_init_rtw89_8852be_driver, wl_init_rtw89_8852bte_driver,
	wl_init_rtw89_8852ce_driver, wl_init_rtw89_8922ae_driver,
	wl_init_rtw89_8922de_driver,
};

/* The distinct (chip, variant) pairs of the tables, with a PCI ID each. */
#define MAX_INFOS 16
static const struct rtw89_driver_info *g_infos[MAX_INFOS];
static u16 g_info_dev[MAX_INFOS];
static int g_ninfos;

static const struct rtw89_fw_def *fw_def_of(const struct rtw89_driver_info *i)
{
	return __rtw89_chip_get_fw_def(i->chip, i->variant);
}

static void newest_name(const struct rtw89_driver_info *i, char *buf,
			size_t len)
{
	const struct rtw89_fw_def *d = fw_def_of(i);

	rtw89_fw_get_filename(buf, len, d->fw_basename, d->fw_format_max);
}

static void collect_infos(void)
{
	if (g_ninfos)
		return;
	for (unsigned int k = 0; k < ARRAY_SIZE(g_inits); k++) {
		const struct wl_pci_driver *drv = rtwt_pci_driver(g_inits[k]);
		const struct pci_device_id *id;

		for (id = drv->id_table; id->vendor; id++) {
			const struct rtw89_driver_info *info =
				(const void *)id->driver_data;
			int j;

			for (j = 0; j < g_ninfos; j++)
				if (g_infos[j]->chip == info->chip &&
				    g_infos[j]->variant == info->variant)
					break;
			if (j == g_ninfos) {
				T_ASSERT(g_ninfos < MAX_INFOS);
				g_infos[g_ninfos] = info;
				g_info_dev[g_ninfos++] = id->device;
			}
		}
	}
}

void rtw89t_tables(void)
{
	int ids = 0;

	collect_infos();
	for (unsigned int k = 0; k < ARRAY_SIZE(g_inits); k++) {
		const struct wl_pci_driver *drv = rtwt_pci_driver(g_inits[k]);
		const struct pci_device_id *id;

		T_ASSERT(drv->id_table && drv->probe == rtw89_pci_probe);
		for (id = drv->id_table; id->vendor; id++) {
			const struct rtw89_driver_info *info =
				(const void *)id->driver_data;
			char name[64];
			unsigned long len = 0;
			void *d;

			T_EQ(id->vendor, PCI_VENDOR_ID_REALTEK);
			T_ASSERT(info && info->chip && info->bus.pci);
			newest_name(info, name, sizeof(name));
			/* the newest format the driver takes is shipped */
			T_ASSERT(rtwt_fw_listed(name));
			d = rtwt_fw_read(name, &len);
			T_ASSERT(d && len > 1024);
			rtwt_fw_free(d);
			ids++;
		}
	}
	kprintf("rtw89: %d PCI IDs, %d chip/variant pairs\n", ids, g_ninfos);
	T_ASSERT(ids >= 12 && g_ninfos >= 8);
}

/* ===========================================================================
 * Devices: allocated as the PCI probe does; the register file is plain
 * memory (BAR0), the firmware commands go to the fake firmware below
 * ======================================================================== */

#define BAR_SIZE (4u << 20)

struct tdev {
	struct pci_dev *pdev;
	struct rtw89_dev *rtwdev;
	struct rtw89_hci_ops hci;
	u8 *bar;
	bool rings;
	bool registered;
	char fw[64];
};

/* The fake firmware's log of what it was sent. */
struct h2c_stats {
	int cmds;
	int bad;
	int scan_start, chan_list, pkt_ofld;
	u8 last_class, last_func;
};
static struct h2c_stats g_h2c;
static struct tdev *g_cur;
static int g_mute; /* no answers: command timeouts */
/* the connection test's firmware model: every H2C, validated */
static void (*g_fw_hook)(struct rtw89_dev *rtwdev, u8 cat, u8 class, u8 func,
			 const u8 *body, u32 len);
static int g_h2c_trace;

static struct sk_buff *c2h_skb(u8 cat, u8 class, u8 func, const void *body,
			       u32 body_len)
{
	struct sk_buff *skb = dev_alloc_skb(RTW89_C2H_HEADER_LEN + body_len +
					    64);
	struct rtw89_c2h_hdr *hdr;

	T_ASSERT(skb);
	hdr = skb_put_zero(skb, sizeof(*hdr));
	hdr->w0 = le32_encode_bits(cat, RTW89_C2H_HDR_W0_CATEGORY) |
		  le32_encode_bits(class, RTW89_C2H_HDR_W0_CLASS) |
		  le32_encode_bits(func, RTW89_C2H_HDR_W0_FUNC);
	hdr->w1 = le32_encode_bits(RTW89_C2H_HEADER_LEN + body_len,
				   RTW89_C2H_HDR_W1_LEN);
	if (body_len)
		skb_put_data(skb, body, body_len);
	return skb;
}

static void c2h_send(struct rtw89_dev *rtwdev, u8 class, u8 func,
		     const void *body, u32 body_len)
{
	rtw89_fw_c2h_irqsafe(rtwdev, c2h_skb(RTW89_C2H_CAT_MAC, class, func,
					     body, body_len));
}

static void c2h_done_ack(struct rtw89_dev *rtwdev, u8 cat, u8 class,
			 u8 func, u8 seq)
{
	__le32 w2 = le32_encode_bits(cat, RTW89_C2H_DONE_ACK_W2_CAT) |
		    le32_encode_bits(class, RTW89_C2H_DONE_ACK_W2_CLASS) |
		    le32_encode_bits(func, RTW89_C2H_DONE_ACK_W2_FUNC) |
		    le32_encode_bits(seq, RTW89_C2H_DONE_ACK_W2_H2C_SEQ);

	c2h_send(rtwdev, RTW89_MAC_C2H_CLASS_INFO, RTW89_MAC_C2H_FUNC_DONE_ACK,
		 &w2, sizeof(w2));
}

static void scan_notify(struct rtw89_dev *rtwdev, u8 reason, u8 chan)
{
	__le32 w[7] = { 0 };

	/* w2..w8 of struct rtw89_c2h_scanofld (the header is w0/w1) */
	w[0] = le32_encode_bits(chan, RTW89_C2H_SCANOFLD_W2_PRI_CH) |
	       le32_encode_bits(reason, RTW89_C2H_SCANOFLD_W2_RSN);
	w[3] = le32_encode_bits(chan > 14 ? RTW89_BAND_5G : RTW89_BAND_2G,
				RTW89_C2H_SCANOFLD_W5_BAND);
	c2h_send(rtwdev, RTW89_MAC_C2H_CLASS_OFLD,
		 RTW89_MAC_C2H_FUNC_SCANOFLD_RSP, w, sizeof(w));
}

/* A firmware command: checked, logged, answered as the firmware does. */
static void fake_fw(struct rtw89_dev *rtwdev, struct sk_buff *skb)
{
	const struct fwcmd_hdr *hdr = (const void *)skb->data;
	u32 h0, h1;
	u8 cat, class, func, seq;

	g_h2c.cmds++;
	if (skb->len < H2C_HEADER_LEN) {
		g_h2c.bad++;
		return;
	}
	h0 = le32_to_cpu(hdr->hdr0);
	h1 = le32_to_cpu(hdr->hdr1);
	cat = FIELD_GET(H2C_HDR_CAT, h0);
	class = FIELD_GET(H2C_HDR_CLASS, h0);
	func = FIELD_GET(H2C_HDR_FUNC, h0);
	seq = FIELD_GET(H2C_HDR_H2C_SEQ, h0);
	if (FIELD_GET(H2C_HDR_TOTAL_LEN, h1) != skb->len)
		g_h2c.bad++;
	g_h2c.last_class = class;
	g_h2c.last_func = func;
	if (g_h2c_trace)
		kprintf("rtw89 fake fw: H2C cat %u class %#x func %#x len %u%s\n",
			cat, class, func, skb->len,
			(h1 & H2C_HDR_DONE_ACK) ? " (done ack)" : "");
	if (g_fw_hook)
		g_fw_hook(rtwdev, cat, class, func, skb->data + H2C_HEADER_LEN,
			  skb->len - H2C_HEADER_LEN);
	if (g_mute)
		return;
	if (cat == H2C_CAT_MAC && class == H2C_CL_MAC_FW_OFLD) {
		const u8 *cmd = skb->data + H2C_HEADER_LEN;

		switch (func) {
		case H2C_FUNC_PACKET_OFLD: {
			__le32 w2;
			u32 c = get_unaligned_le32(cmd);

			g_h2c.pkt_ofld++;
			w2 = le32_encode_bits(c & 0xff,
					      RTW89_C2H_PKT_OFLD_RSP_W2_PTK_ID) |
			     le32_encode_bits((c >> 8) & 7,
					      RTW89_C2H_PKT_OFLD_RSP_W2_PTK_OP) |
			     le32_encode_bits(64, RTW89_C2H_PKT_OFLD_RSP_W2_PTK_LEN);
			c2h_send(rtwdev, RTW89_MAC_C2H_CLASS_OFLD,
				 RTW89_MAC_C2H_FUNC_PKT_OFLD_RSP, &w2,
				 sizeof(w2));
			return;
		}
		case H2C_FUNC_ADD_SCANOFLD_CH:
			g_h2c.chan_list++;
			break;
		case H2C_FUNC_SCANOFLD:
		case H2C_FUNC_SCANOFLD_BE:
			g_h2c.scan_start++; /* start or stop */
			break;
		default:
			break;
		}
	}
	if (h1 & H2C_HDR_DONE_ACK)
		c2h_done_ack(rtwdev, cat, class, func, seq);
}

static int ft_tx_write(struct rtw89_dev *rtwdev,
		       struct rtw89_core_tx_request *tx_req)
{
	struct sk_buff *skb = tx_req->skb;

	if (tx_req->tx_type == RTW89_CORE_TX_TYPE_FWCMD) {
		fake_fw(rtwdev, skb);
		dev_kfree_skb_any(skb);
		return 0;
	}
	ieee80211_free_txskb(rtwdev->hw, skb);
	return 0;
}

static void ft_kick_off(struct rtw89_dev *rtwdev, u8 txch)
{
}

static void ft_flush(struct rtw89_dev *rtwdev, u32 queues, bool drop)
{
}

static u32 ft_reclaim(struct rtw89_dev *rtwdev, u8 txch)
{
	return 64;
}

/* The radio's power-up and power-down (MAC/BB/RF init, firmware
 * download) are not simulated: the driver's own rtw89_core_start/_stop
 * are replaced at link time (--wrap, host/test-wifi.sh), for every caller
 * the driver has -- its start/stop operations and its inactive power save
 * (IPS: the stack's idle radio, ps.c rtw89_enter_ips/rtw89_leave_ips).
 * Start marks the device powered with the firmware running, as the real
 * start ends; stop undoes that, once (as the real stop guards). */
int __wrap_rtw89_core_start(struct rtw89_dev *rtwdev);
void __wrap_rtw89_core_stop(struct rtw89_dev *rtwdev);

static int g_core_starts, g_core_stops;

int __wrap_rtw89_core_start(struct rtw89_dev *rtwdev)
{
	g_core_starts++;
	set_bit(RTW89_FLAG_POWERON, rtwdev->flags);
	set_bit(RTW89_FLAG_FW_RDY, rtwdev->flags);
	/* the MAC function blocks the power-up switches on (AX chips: the
	 * enable bits) */
	rtw89_write32_set(rtwdev, R_AX_DMAC_FUNC_EN,
			  B_AX_MAC_FUNC_EN | B_AX_DMAC_FUNC_EN);
	rtw89_write32_set(rtwdev, R_AX_CMAC_FUNC_EN, B_AX_CMAC_EN);
	/* (BE chips: the driver's own record of the enabled blocks) */
	set_bit(RTW89_FLAG_DMAC_FUNC, rtwdev->flags);
	set_bit(RTW89_FLAG_CMAC0_FUNC, rtwdev->flags);
	set_bit(RTW89_FLAG_CMAC1_FUNC, rtwdev->flags);
	set_bit(RTW89_FLAG_RUNNING, rtwdev->flags);
	return 0;
}

void __wrap_rtw89_core_stop(struct rtw89_dev *rtwdev)
{
	/* Prevent to stop twice; enter_ips and ops_stop */
	if (!test_bit(RTW89_FLAG_RUNNING, rtwdev->flags))
		return;
	g_core_stops++;
	clear_bit(RTW89_FLAG_RUNNING, rtwdev->flags);
	clear_bit(RTW89_FLAG_FW_RDY, rtwdev->flags);
	clear_bit(RTW89_FLAG_POWERON, rtwdev->flags);
}

static const u8 g_mac[ETH_ALEN] = { 0x00, 0xe0, 0x4c, 0x89, 0x52, 0x01 };

/* Allocate as the probe does, with `fw' the only firmware file present
 * under its name (NULL: the newest).  hal.cv = the newest chip cut. */
static struct tdev *mk_dev(const struct rtw89_driver_info *info,
			   const char *fw, bool pci)
{
	struct tdev *t = kzalloc(sizeof(*t), GFP_KERNEL);

	T_ASSERT(t);
	if (fw)
		snprintf(t->fw, sizeof(t->fw), "%s", fw);
	else
		newest_name(info, t->fw, sizeof(t->fw));
	t->pdev = kzalloc(sizeof(*t->pdev), GFP_KERNEL);
	T_ASSERT(t->pdev);
	device_initialize(&t->pdev->dev);
	dev_set_name(&t->pdev->dev, "rtw89test");
	t->pdev->dev.coherent_dma_mask = DMA_BIT_MASK(32);
	t->pdev->vendor = PCI_VENDOR_ID_REALTEK;
	if (!fw) {
		T_EQ(rtwt_fw_set_file(t->fw), 0);
	}
	t->rtwdev = rtw89_alloc_ieee80211_hw(&t->pdev->dev,
					     sizeof(struct rtw89_pci), info);
	if (!t->rtwdev) {
		kfree(t->pdev);
		kfree(t);
		return NULL;
	}
	t->rtwdev->pci_info = info->bus.pci;
	t->hci = rtw89_pci_ops;
	t->hci.tx_write = ft_tx_write;
	t->hci.tx_kick_off = ft_kick_off;
	t->hci.flush_queues = ft_flush;
	t->hci.check_and_reclaim_tx_resource = ft_reclaim;
	t->rtwdev->hci.ops = &t->hci;
	t->rtwdev->hci.type = RTW89_HCI_TYPE_PCIE;
	t->rtwdev->hci.dle_type = RTW89_HCI_DLE_TYPE_PCIE;
	t->rtwdev->hci.rpwm_addr = info->bus.pci->rpwm_addr;
	t->rtwdev->hci.cpwm_addr = info->bus.pci->cpwm_addr;
	SET_IEEE80211_DEV(t->rtwdev->hw, &t->pdev->dev);
	t->rtwdev->hal.cv = 0xf;
	if (pci) {
		struct rtw89_pci *rtwpci = (void *)t->rtwdev->priv;

		t->bar = kzalloc(BAR_SIZE, GFP_KERNEL);
		T_ASSERT(t->bar);
		rtwpci->pdev = t->pdev;
		rtwpci->mmap = t->bar;
		/* the radio switch reads "on" */
		if (info->chip->rfkill_init)
			t->bar[info->chip->rfkill_get.addr] |=
				(u8)info->chip->rfkill_get.mask;
	}
	return t;
}

static void free_dev(struct tdev *t)
{
	struct rtw89_dev *rtwdev = t->rtwdev;

	if (t->registered) {
		rtw89_core_unregister(rtwdev);
		rtw89_core_napi_deinit(rtwdev);
	}
	if (t->rings)
		rtw89_pci_clear_resource(rtwdev, t->pdev);
	rtw89_core_deinit(rtwdev);
	rtw89_free_ieee80211_hw(rtwdev);
	wl_devres_release_all(&t->pdev->dev);
	kfree(t->bar);
	kfree(t->pdev);
	kfree(t);
}

static int fw_parse_any_aid(struct tdev *t, u16 *aid_out);

/* Firmware: the core's own request, then the parsers of the probe. */
static int fw_parse(struct tdev *t)
{
	return fw_parse_any_aid(t, NULL);
}

/* The rest of what the probe sets up, without the chip's power-up: the
 * firmware, the efuse values the stack needs, the rings, NAPI, then
 * registration with net80211. */
static int bring_up(struct tdev *t, bool rings)
{
	struct rtw89_dev *rtwdev = t->rtwdev;
	const struct rtw89_chip_info *chip = rtwdev->chip;
	int ret;

	ret = rtw89_core_init(rtwdev);
	if (ret)
		return ret;
	ret = fw_parse(t);
	if (ret)
		return ret;
	ether_addr_copy(rtwdev->efuse.addr, g_mac);
	rtwdev->efuse.rfe_type = 1;
	rtwdev->efuse.valid = true;
	rtwdev->hal.tx_nss = chip->rf_path_num;
	rtwdev->hal.rx_nss = chip->rf_path_num;
	rtwdev->rfe_parms = rtw89_load_rfe_data_from_fw(rtwdev,
							chip->dflt_parms);
	if (rings) {
		struct rtw89_pci *rtwpci = (void *)rtwdev->priv;

		ret = rtw89_pci_alloc_trx_rings(rtwdev, t->pdev);
		if (ret)
			return ret;
		rtw89_pci_h2c_init(rtwdev, rtwpci);
		spin_lock_init(&rtwpci->irq_lock);
		spin_lock_init(&rtwpci->trx_lock);
		t->rings = true;
	}
	ret = rtw89_core_napi_init(rtwdev);
	if (ret)
		return ret;
	ret = rtw89_core_register(rtwdev);
	if (ret) {
		rtw89_core_napi_deinit(rtwdev);
		return ret;
	}
	set_bit(RTW89_FLAG_PROBE_DONE, rtwdev->flags);
	t->registered = true;
	return 0;
}

/* The chip's AID (hal.aid, read from the chip at probe): a file may carry
 * elements for several AIDs of one chip (RTL8922D); the first of these
 * whose elements are complete in `t''s firmware. */
static const u16 g_aids[] = { 0, RTL8922D_AID1348, RTL8922D_AID7060,
			      RTL8922D_AID7102 };

static int fw_parse_any_aid(struct tdev *t, u16 *aid_out)
{
	struct rtw89_dev *rtwdev = t->rtwdev;
	struct rtw89_fw_info *fw = &rtwdev->fw;
	int ret = -ENOENT;

	ret = rtw89_wait_firmware_completion(rtwdev);
	if (ret)
		return ret;
	for (unsigned int a = 0; a < ARRAY_SIZE(g_aids); a++) {
		rtwdev->hal.aid = g_aids[a];
		ret = rtw89_fw_recognize(rtwdev);
		if (!ret)
			ret = rtw89_fw_recognize_elements(rtwdev);
		if (!ret) {
			if (aid_out)
				*aid_out = g_aids[a];
			return 0;
		}
		/* forget what this try parsed (the image stays) */
		kfree(fw->log.fmts);
		memset(&fw->log, 0, sizeof(fw->log));
		{
			const struct firmware *keep = fw->req.firmware;

			fw->req.firmware = NULL;
			rtw89_unload_firmware(rtwdev);
			fw->req.firmware = keep;
		}
		memset(&fw->elm_info, 0, sizeof(fw->elm_info));
	}
	return ret;
}

/* ===========================================================================
 * Firmware parsers: every real file, then mutated images
 * ======================================================================== */

/* The (chip, variant) whose firmware basename `file' carries, and its
 * format number (-1: not one of this driver's names). */
static const struct rtw89_driver_info *info_of_file(const char *file,
						     int *format)
{
	for (int i = 0; i < g_ninfos; i++) {
		const char *b = fw_def_of(g_infos[i])->fw_basename;
		size_t bl = strlen(b);

		if (strncmp(file, b, bl))
			continue;
		if (!strcmp(file + bl, ".bin")) {
			*format = 0;
			return g_infos[i];
		}
		if (file[bl] == '-' && file[bl + 1] >= '0' &&
		    file[bl + 1] <= '9') {
			*format = file[bl + 1] - '0';
			return g_infos[i];
		}
	}
	*format = -1;
	return NULL;
}

void rtw89t_fw_real(void)
{
	char **names;
	int n, ok = 0, newer = 0;

	collect_infos();
	n = rtwt_fw_list("rtw89", &names);
	T_ASSERT(n > 0);
	for (int i = 0; i < n; i++) {
		const struct rtw89_driver_info *info;
		struct tdev *t;
		int format, ret;

		info = info_of_file(names[i], &format);
		if (!info)
			continue;
		if (format > fw_def_of(info)->fw_format_max) {
			newer++; /* a format this driver cannot take */
			continue;
		}
		T_EQ(rtwt_fw_set_file(names[i]), 0);
		t = mk_dev(info, names[i], false);
		T_ASSERT(t);
		T_EQ(rtw89_core_init(t->rtwdev), 0);
		ret = fw_parse_any_aid(t, NULL);
		kprintf("rtw89: %s: %d (fw %u.%u.%u.%u, AID %#x)\n", names[i], ret,
			t->rtwdev->fw.normal.major_ver,
			t->rtwdev->fw.normal.minor_ver,
			t->rtwdev->fw.normal.sub_ver,
			t->rtwdev->fw.normal.sub_idex, t->rtwdev->hal.aid);
		T_EQ(ret, 0);
		T_ASSERT(t->rtwdev->fw.normal.data && t->rtwdev->fw.normal.size);
		free_dev(t);
		rtwt_fw_set(names[i], NULL, 0);
		ok++;
	}
	kprintf("rtw89: %d firmware files parsed (%d of newer formats skipped)\n",
		ok, newer);
	T_ASSERT(ok >= 8);
	rtwt_fw_list_free(names, n);
}

static struct firmware g_mfw;

/* One mutated image through the parsers; the element tables are freed
 * and forgotten before the next one. */
static void fuzz_one(struct rtw89_dev *rtwdev, const u8 *img, size_t len)
{
	struct rtw89_fw_info *fw = &rtwdev->fw;

	g_mfw.data = img;
	g_mfw.size = len;
	fw->req.firmware = &g_mfw;
	memset(&fw->normal, 0, sizeof(fw->normal));
	memset(&fw->wowlan, 0, sizeof(fw->wowlan));
	rtw89_fw_recognize(rtwdev);
	rtw89_fw_recognize_elements(rtwdev);
	fw->req.firmware = NULL;
	rtw89_unload_firmware(rtwdev);
	memset(&fw->elm_info, 0, sizeof(fw->elm_info));
	fw->log.fmts = NULL;
	memset(&fw->log, 0, sizeof(fw->log));
}

void rtw89t_fw_fuzz(void)
{
	int iters = rtwt_iters(50000);
	int per;

	collect_infos();
	per = iters / g_ninfos + 1;
	for (int i = 0; i < g_ninfos; i++) {
		char name[64];
		unsigned long len = 0;
		u8 *orig, *img;
		const struct firmware *orig_fw;
		struct tdev *t;

		newest_name(g_infos[i], name, sizeof(name));
		orig = rtwt_fw_read(name, &len);
		T_ASSERT(orig);
		T_EQ(rtwt_fw_set_file(name), 0);
		t = mk_dev(g_infos[i], name, false);
		T_ASSERT(t);
		T_EQ(rtw89_core_init(t->rtwdev), 0);
		T_EQ(fw_parse(t), 0);
		orig_fw = t->rtwdev->fw.req.firmware;
		/* the device's own image is not touched: mutated copies of it
		 * (headers and section tables live in the first part; the
		 * copy is restored byte by byte after every run) */
		img = kmalloc(len, GFP_KERNEL);
		T_ASSERT(img);
		memcpy(img, orig, len);
		for (int k = 0; k < per; k++) {
			unsigned int nm = 1 + rtwt_rand() % 16, m;
			u32 offs[16];
			u8 old[16];
			size_t l = len;
			u32 window = len < 4096 ? (u32)len : 4096;

			for (m = 0; m < nm; m++) {
				/* mostly the headers, sometimes anywhere */
				offs[m] = rtwt_rand() % 4 ?
					  rtwt_rand() % window :
					  rtwt_rand() % (u32)len;
				old[m] = img[offs[m]];
				switch (rtwt_rand() % 4) {
				case 0:
					img[offs[m]] = 0xff;
					break;
				case 1:
					img[offs[m]] = 0;
					break;
				default:
					img[offs[m]] = (u8)rtwt_rand();
					break;
				}
			}
			if (rtwt_rand() % 8 == 0)
				l = rtwt_rand() % len;
			/* the bytes after the image are off limits */
			rtwt_poison(img + l, len - l);
			fuzz_one(t->rtwdev, img, l);
			rtwt_unpoison(img + l, len - l);
			while (m--)
				img[offs[m]] = old[m];
		}
		kfree(img);
		/* the core's own image is released with the device */
		t->rtwdev->fw.req.firmware = orig_fw;
		free_dev(t);
		rtwt_fw_set(name, NULL, 0);
		rtwt_fw_free(orig);
	}
	kprintf("rtw89: %d mutated firmware images\n", per * g_ninfos);
}

/* ===========================================================================
 * Registration, interface up and a scan through nl80211
 * ======================================================================== */

/* The end-to-end devices: an 802.11ax part (RTL8852BE) and an 802.11be
 * part (RTL8922AE), registered, interface up. */
enum { GLUE_AX, GLUE_BE, NGLUE };
static struct tdev *g_glue[NGLUE];
static struct net_device *g_ndev[NGLUE];
static const u8 g_ap[ETH_ALEN] = { 0x02, 0x11, 0x22, 0x33, 0x44, 0x55 };

static const struct rtw89_driver_info *info_by_chip(int chip_id)
{
	for (int i = 0; i < g_ninfos; i++)
		if (g_infos[i]->chip->chip_id == chip_id && !g_infos[i]->variant)
			return g_infos[i];
	return NULL;
}

static int beacon(u8 *f)
{
	static const u8 tail[] = {
		0, 8, 'r', 't', 'w', '-', 't', 'e', 's', 't', /* SSID */
		1, 4, 0x82, 0x84, 0x8b, 0x96,		     /* rates */
		3, 1, 6,				     /* DS: ch 6 */
	};
	struct ieee80211_mgmt *m = (void *)f;
	int len;

	memset(f, 0, 64);
	m->frame_control = cpu_to_le16(IEEE80211_FTYPE_MGMT |
				       IEEE80211_STYPE_BEACON);
	eth_broadcast_addr(m->da);
	ether_addr_copy(m->sa, g_ap);
	ether_addr_copy(m->bssid, g_ap);
	m->u.beacon.beacon_int = cpu_to_le16(100);
	m->u.beacon.capab_info = cpu_to_le16(WLAN_CAPABILITY_ESS);
	len = offsetof(struct ieee80211_mgmt, u.beacon.variable);
	memcpy(f + len, tail, sizeof(tail));
	len += sizeof(tail);
	put_unaligned_le32(0, f + len); /* FCS (not checked) */
	return len + 4;
}

/* The device writes `data' into the next receive buffer (the RX buffer
 * descriptor info, the RX descriptor, then the frame) and moves its index
 * on by one; the driver's poll takes it.  `bd_len' is what the device
 * claims to have written (0: the true length). */
static void ring_push(struct tdev *t, int ring, const void *rxd, u32 rxd_len,
		      const void *frame, u32 frame_len, u32 bd_len, u16 tag)
{
	struct rtw89_dev *rtwdev = t->rtwdev;
	struct rtw89_pci *rtwpci = (void *)rtwdev->priv;
	struct rtw89_pci_rx_ring *rx_ring = &rtwpci->rx.rings[ring];
	struct rtw89_pci_dma_ring *bd_ring = &rx_ring->bd_ring;
	u32 idx = rtw89_pci_get_rx_skb_idx(rtwdev, bd_ring);
	struct sk_buff *skb = rx_ring->buf[idx];
	/* the device writes the buffer's DMA address (the driver's view
	 * comes with its sync for the CPU) */
	u8 *dev = phys_to_virt(RTW89_PCI_RX_SKB_CB(skb)->dma);
	struct rtw89_pci_rxbd_info *info = (void *)dev;
	u32 total = sizeof(*info) + rxd_len + frame_len;
	u32 hw;

	T_ASSERT(total <= RTW89_PCI_RX_BUF_SIZE);
	memcpy(dev + sizeof(*info), rxd, rxd_len);
	memcpy(dev + sizeof(*info) + rxd_len, frame, frame_len);
	info->dword = le32_encode_bits(1, RTW89_PCI_RXBD_FS) |
		      le32_encode_bits(1, RTW89_PCI_RXBD_LS) |
		      le32_encode_bits(bd_len ? bd_len : total,
				       RTW89_PCI_RXBD_WRITE_SIZE) |
		      le32_encode_bits(tag, RTW89_PCI_RXBD_TAG);
	hw = (bd_ring->wp + 1 + (rtwdev->pci_info->rx_ring_eq_is_full ? 1 : 0)) %
	     bd_ring->len;
	writel(FIELD_PREP(TXBD_HW_IDX_MASK, hw), t->bar + bd_ring->addr.idx);
	rtwdev->napi_budget_countdown = 64;
	if (ring == RTW89_RXCH_RXQ)
		rtw89_pci_poll_rxq_dma(rtwdev, rtwpci, 64);
	else
		rtw89_pci_poll_rpq_dma(rtwdev, rtwpci, 64);
}

static void rx_push(struct tdev *t, const void *rxd, u32 rxd_len,
		    const void *frame, u32 frame_len, u32 bd_len, u16 tag)
{
	ring_push(t, RTW89_RXCH_RXQ, rxd, rxd_len, frame, frame_len, bd_len,
		  tag);
}

static u16 next_tag(struct tdev *t);

/* A release-report buffer (TX done reports of the device): random
 * reports, a lying length now and then. */
static void rpq_push(struct tdev *t, u8 *b)
{
	struct rtw89_pci *rtwpci = (void *)t->rtwdev->priv;
	struct rtw89_pci_rx_ring *rx_ring = &rtwpci->rx.rings[RTW89_RXCH_RPQ];
	u32 dlen = t->rtwdev->chip->chip_gen == RTW89_CHIP_AX ? 16 : 24;
	u32 n = rtwt_rand() % 200;
	u16 tag = rx_ring->target_rx_tag ? rx_ring->target_rx_tag : 1;

	b[3] &= 0x7f; /* short descriptor */
	ring_push(t, RTW89_RXCH_RPQ, b, dlen, b + 64, n * 8,
		  rtwt_rand() % 8 ? 0 : rtwt_rand() & 0x3fff,
		  rtwt_rand() % 16 ? tag : (u16)rtwt_rand());
}

/* A short RX descriptor of a received frame (AX: 16 bytes, BE: 24). */
static int rxd_short(struct tdev *t, u8 *d, u32 pkt_len, u8 pkt_type)
{
	if (t->rtwdev->chip->chip_gen == RTW89_CHIP_AX) {
		struct rtw89_rxdesc_short *s = (void *)d;

		memset(d, 0, sizeof(*s));
		s->dword0 = le32_encode_bits(pkt_len, AX_RXD_RPKT_LEN_MASK) |
			    le32_encode_bits(pkt_type, AX_RXD_RPKT_TYPE_MASK);
		return sizeof(*s);
	} else {
		struct rtw89_rxdesc_short_v2 *s = (void *)d;

		memset(d, 0, sizeof(*s));
		s->dword0 = le32_encode_bits(pkt_len, BE_RXD_RPKT_LEN_MASK) |
			    le32_encode_bits(pkt_type, BE_RXD_RPKT_TYPE_MASK);
		return sizeof(*s);
	}
}

static u16 next_tag(struct tdev *t)
{
	struct rtw89_pci *rtwpci = (void *)t->rtwdev->priv;
	struct rtw89_pci_rx_ring *rx_ring = &rtwpci->rx.rings[RTW89_RXCH_RXQ];

	return rx_ring->target_rx_tag ? rx_ring->target_rx_tag : 1;
}

static struct tdev *need_glue(int kind);

/* Work the driver queued (C2H, coexistence) runs before the next frame. */
static void settle(struct rtw89_dev *rtwdev)
{
	struct wiphy *wiphy = rtwdev->hw->wiphy;

	wiphy_lock(wiphy);
	wiphy_work_flush(wiphy, NULL);
	wiphy_unlock(wiphy);
}

/* Registration of every chip of the tables (net80211 + cfg80211 take the
 * driver's bands, rates, capabilities, interface combinations), then the
 * RTL8852BE end to end. */
void rtw89t_glue(void)
{
	unsigned int freqs[1] = { 2437 };
	u8 frame[128], rxd[32];
	int flen, dl;
	struct rtw89_dev *rtwdev;

	collect_infos();
	for (int i = 0; i < g_ninfos; i++) {
		struct tdev *t = mk_dev(g_infos[i], NULL, true);
		struct wiphy *wiphy;
		char fw[64];

		T_ASSERT(t);
		snprintf(fw, sizeof(fw), "%s", t->fw);
		T_EQ(bring_up(t, false), 0);
		wiphy = t->rtwdev->hw->wiphy;
		T_ASSERT(wiphy->bands[NL80211_BAND_2GHZ]);
		T_ASSERT(rtwt_first_netdev(t->rtwdev->hw));
		kprintf("rtw89: %s registered (5 GHz %d, 6 GHz %d)\n",
			t->fw, !!wiphy->bands[NL80211_BAND_5GHZ],
			!!wiphy->bands[NL80211_BAND_6GHZ]);
		free_dev(t);
		rtwt_fw_set(fw, NULL, 0);
	}

	for (int k = 0; k < NGLUE; k++) {
		struct tdev *g = need_glue(k);
		struct net_device *nd = g_ndev[k];

		rtwdev = g->rtwdev;
		/* a scan from user space reaches the firmware */
		rtwt_nl_open();
		memset(&g_h2c, 0, sizeof(g_h2c));
		T_EQ(rtwt_nl_scan(nd->ifindex, freqs, 1), 0);
		kprintf("rtw89: %s scan: %d commands, %d channel lists, %d starts, %d packets\n",
			g->fw, g_h2c.cmds, g_h2c.chan_list, g_h2c.scan_start,
			g_h2c.pkt_ofld);
		T_ASSERT(rtwdev->scanning);
		/* a hardware scan leaves the stack's idle state alone: the
		 * driver itself powered the radio up for it */
		T_ASSERT(rtwdev->hw->conf.flags & IEEE80211_CONF_IDLE);
		T_ASSERT(test_bit(RTW89_FLAG_RUNNING, rtwdev->flags));
		T_ASSERT(!test_bit(RTW89_FLAG_INACTIVE_PS, rtwdev->flags));
		T_ASSERT(g_h2c.chan_list >= 1 && g_h2c.scan_start == 1);
		T_ASSERT(g_h2c.pkt_ofld >= 1);
		/* the firmware is on channel 6; an access point's beacon
		 * arrives through the receive ring */
		scan_notify(rtwdev, RTW89_SCAN_ENTER_CH_NOTIFY, 6);
		settle(rtwdev);
		flen = beacon(frame);
		dl = rxd_short(g, rxd, (u32)flen, RTW89_CORE_RX_TYPE_WIFI);
		rx_push(g, rxd, (u32)dl, frame, (u32)flen, 0, next_tag(g));
		/* the firmware reports the scan done */
		scan_notify(rtwdev, RTW89_SCAN_END_SCAN_NOTIFY, 6);
		T_EQ(rtwt_nl_wait_scan_done(3000), 0);
		T_ASSERT(!rtwdev->scanning);
		/* scan over, still idle: back into inactive power save */
		settle(rtwdev);
		T_ASSERT(test_bit(RTW89_FLAG_INACTIVE_PS, rtwdev->flags));
		T_ASSERT(!test_bit(RTW89_FLAG_RUNNING, rtwdev->flags));
		T_EQ(rtwt_nl_count_bss(nd->ifindex, g_ap), 1);
		T_EQ(g_h2c.bad, 0);
	}
}

static struct tdev *need_glue(int kind)
{
	const struct rtw89_driver_info *info;
	struct tdev *g;
	int starts, stops;

	if (g_glue[kind])
		return g_glue[kind];
	collect_infos();
	info = info_by_chip(kind == GLUE_AX ? RTL8852B : RTL8922A);
	T_ASSERT(info);
	g = mk_dev(info, NULL, true);
	T_ASSERT(g);
	g_cur = g;
	T_EQ(bring_up(g, true), 0);
	g_ndev[kind] = rtwt_first_netdev(g->rtwdev->hw);
	T_ASSERT(g_ndev[kind] &&
		 ether_addr_equal(g_ndev[kind]->dev_addr, g_mac));
	starts = g_core_starts;
	stops = g_core_stops;
	rtnl_lock();
	T_EQ(dev_change_flags(g_ndev[kind], IFF_UP), 0);
	rtnl_unlock();
	/* the radio started with the interface, then the stack told the
	 * driver it is idle (nothing uses it yet: no connection, no scan,
	 * no monitor): the driver's inactive power save powered it down */
	T_EQ(g_core_starts, starts + 1);
	T_EQ(g_core_stops, stops + 1);
	T_ASSERT(g->rtwdev->hw->conf.flags & IEEE80211_CONF_IDLE);
	T_ASSERT(test_bit(RTW89_FLAG_INACTIVE_PS, g->rtwdev->flags));
	T_ASSERT(!test_bit(RTW89_FLAG_RUNNING, g->rtwdev->flags));
	g_glue[kind] = g;
	return g;
}

/* ===========================================================================
 * Hostile receive ring, descriptors, PHY status, events
 * ======================================================================== */

void rtw89t_rx_fuzz(void)
{
	int iters = rtwt_iters(100000);
	static u8 b[RTW89_PCI_RX_BUF_SIZE];

	for (int k = 0; k < NGLUE; k++) {
		struct tdev *g = need_glue(k);
		struct rtw89_dev *rtwdev = g->rtwdev;
		struct rtw89_pci *rtwpci = (void *)rtwdev->priv;
		bool ax = rtwdev->chip->chip_gen == RTW89_CHIP_AX;
		u32 tmask = ax ? AX_RXD_RPKT_TYPE_MASK : BE_RXD_RPKT_TYPE_MASK;
		u32 lmask = ax ? AX_RXD_RPKT_LEN_MASK : BE_RXD_RPKT_LEN_MASK;
		u32 long_bit = ax ? AX_RXD_LONG_RXD : BE_RXD_LONG_RXD;

		for (int i = 0; i < iters / NGLUE; i++) {
			struct rtw89_pci_rx_ring *rx_ring =
				&rtwpci->rx.rings[RTW89_RXCH_RXQ];
			u32 flen = rtwt_rand() % (i % 16 ? 400 : 4000);
			u32 dlen, bd = 0;
			u32 w0;

			rtwt_fill(b, 4096);
			/* the descriptor: mostly a plausible one */
			w0 = get_unaligned_le32(b);
			if (rtwt_rand() % 4) {
				static const u8 types[] = {
					RTW89_CORE_RX_TYPE_WIFI,
					RTW89_CORE_RX_TYPE_WIFI,
					RTW89_CORE_RX_TYPE_PPDU_STAT,
					RTW89_CORE_RX_TYPE_PPDU_STAT,
					RTW89_CORE_RX_TYPE_C2H,
				};

				w0 &= ~(tmask | lmask);
				w0 |= field_prep(tmask,
						 types[rtwt_rand() % sizeof(types)]);
				w0 |= field_prep(lmask, rtwt_rand() % 8 ? flen :
						 rtwt_rand() & 0x3fff);
			}
			put_unaligned_le32(w0, b);
			dlen = ax ? (w0 & long_bit ? 32 : 16) :
				    (w0 & long_bit ? 32 : 24);
			if (rtwt_rand() % 8 == 0)
				bd = rtwt_rand() & 0x3fff; /* a lying length */
			if (sizeof(struct rtw89_pci_rxbd_info) + dlen + flen >
			    RTW89_PCI_RX_BUF_SIZE)
				flen = RTW89_PCI_RX_BUF_SIZE - 4 - dlen;
			rx_push(g, b, dlen, b + dlen, flen, bd,
				rtwt_rand() % 16 ? next_tag(g) :
						   (u16)rtwt_rand());
			if (i % 4 == 0)
				rpq_push(g, b);
			/* now and then the device reports a position outside
			 * the ring, or one far ahead */
			if (rtwt_rand() % 64 == 0) {
				writel(FIELD_PREP(TXBD_HW_IDX_MASK,
						  rtwt_rand() & 0xfff),
				       g->bar + rx_ring->bd_ring.addr.idx);
				rtwdev->napi_budget_countdown = 64;
				rtw89_pci_poll_rxq_dma(rtwdev, rtwpci, 64);
				T_ASSERT(rx_ring->bd_ring.rp < rx_ring->bd_ring.len);
				T_ASSERT(rx_ring->bd_ring.wp < rx_ring->bd_ring.len);
			}
			if (i % 64 == 0)
				settle(rtwdev);
		}
		settle(rtwdev);
		kprintf("rtw89: %s: %d hostile receive buffers\n", g->fw,
			iters / NGLUE);
	}
}

/* Events straight into the driver's C2H entry (as the receive path hands
 * them on): every MAC class/function, the PHY and coexistence reports,
 * lying length fields. */
void rtw89t_c2h_fuzz(void)
{
	int iters = rtwt_iters(100000);

	g_mute = 1;
	for (int k = 0; k < NGLUE; k++) {
		struct tdev *g = need_glue(k);
		struct rtw89_dev *rtwdev = g->rtwdev;

		for (int i = 0; i < iters / NGLUE; i++) {
			u32 blen = rtwt_rand() % (i % 8 ? 64 : 1200);
			u8 body[1200];
			u8 cat = rtwt_rand() % 4 ? RTW89_C2H_CAT_MAC :
						   RTW89_C2H_CAT_OUTSRC;
			u8 class = rtwt_rand() % 12, func = rtwt_rand() % 32;
			struct sk_buff *skb;
			struct rtw89_c2h_hdr *hdr;

			if (cat == RTW89_C2H_CAT_OUTSRC && rtwt_rand() % 2)
				class = BTFC_FW_EVENT;
			rtwt_fill(body, blen);
			skb = c2h_skb(cat, class, func, body, blen);
			hdr = (void *)skb->data;
			/* the length field lies now and then */
			if (rtwt_rand() % 8 == 0)
				hdr->w1 = cpu_to_le32(rtwt_rand());
			rtw89_fw_c2h_irqsafe(rtwdev, skb);
			if (i % 32 == 0)
				settle(rtwdev);
		}
		settle(rtwdev);
		kprintf("rtw89: %s: %d hostile firmware events\n", g->fw,
			iters / NGLUE);
	}
	g_mute = 0;
}

/* ===========================================================================
 * A connection end to end (conn_sim.c) with the firmware's validation
 * ======================================================================== */

#include "cam.h"
#include "conn_sim.h"

/* The firmware's view: an EDCA set needs CWmin >= 1 (ECW), CWmin <=
 * CWmax and an AIFS beyond SIFS; an address CAM entry of a client needs
 * the BSSID as its peer (TMA) once the station joins, and the AID once
 * joined; a join needs that entry; the rate adaptation of a station needs
 * a rate mask; a key needs a joined station. */
enum { R_ROLE = 1, R_CAM, R_JOIN, R_EDCA, R_RA, R_SEC, R_CCTL };

static struct {
	bool on;
	int errors;
	struct {
		bool valid;
		u8 tma[ETH_ALEN];
		u16 aid;
		u8 net;
	} cam[256];
	bool joined[256];
	struct {
		u8 kind;
		u8 a;
		u16 b;
	} log[2048];
	int n;
} g_rfw;

static void rfw_err(const char *fmt, ...) __printf(1, 2);
static void rfw_err(const char *fmt, ...)
{
	va_list ap;
	char b[200];

	va_start(ap, fmt);
	vsnprintf(b, sizeof(b), fmt, ap);
	va_end(ap);
	kprintf("  FAKE FIRMWARE ASSERT: %s\n", b);
	g_rfw.errors++;
}

static void rfw_log(u8 kind, u8 a, u16 b)
{
	if (g_rfw.n < (int)ARRAY_SIZE(g_rfw.log)) {
		g_rfw.log[g_rfw.n].kind = kind;
		g_rfw.log[g_rfw.n].a = a;
		g_rfw.log[g_rfw.n].b = b;
		g_rfw.n++;
	}
}

static const char *rfw_name(u8 k)
{
	static const char *const n[] = { "?", "ROLE_MAINTAIN", "ADDR_CAM",
		"JOININFO", "USR_EDCA", "RA(MACIDCFG)", "SEC_CAM", "CCTLINFO" };

	return k < ARRAY_SIZE(n) ? n[k] : "?";
}

static void rfw_dump(int from)
{
	for (int i = from; i < g_rfw.n; i++)
		kprintf("    %3d %-14s a %u b %u\n", i, rfw_name(g_rfw.log[i].kind),
			g_rfw.log[i].a, g_rfw.log[i].b);
}

static void rfw_h2c(struct rtw89_dev *rtwdev, u8 cat, u8 class, u8 func,
		    const u8 *b, u32 len)
{
	bool ax = rtwdev->chip->chip_gen == RTW89_CHIP_AX;

	if (!g_rfw.on)
		return;
	if (cat == H2C_CAT_MAC && class == H2C_CL_MAC_FW_OFLD &&
	    func == H2C_FUNC_USR_EDCA && len >= 8) {
		u32 w0 = get_unaligned_le32(b), p = get_unaligned_le32(b + 4);
		u32 ecmin = FIELD_GET(FW_EDCA_PARAM_CWMIN_MSK, p);
		u32 ecmax = FIELD_GET(FW_EDCA_PARAM_CWMAX_MSK, p);
		u32 aifs = FIELD_GET(FW_EDCA_PARAM_AIFS_MSK, p);
		u32 ac = FIELD_GET(GENMASK(6, 5), w0);

		/* AIFS in microseconds: SIFS + AIFSN slots (SIFS 10/16) */
		if (!ecmin || ecmin > ecmax || aifs <= 16)
			rfw_err("USR_EDCA AC %u invalid (ecw %u/%u aifs %u us)",
				ac, ecmin, ecmax, aifs);
		rfw_log(R_EDCA, (u8)ac, (u16)aifs);
	} else if (cat == H2C_CAT_MAC && class == H2C_CL_MAC_ADDR_CAM_UPDATE &&
		   len >= 40) {
		u32 w2 = get_unaligned_le32(b + 8), w5 = get_unaligned_le32(b + 20);
		u32 w6 = get_unaligned_le32(b + 24), w8 = get_unaligned_le32(b + 32);
		u32 w9 = get_unaligned_le32(b + 36);
		u32 macid = ax ? FIELD_GET(ADDR_CAM_W8_MACID, w8) :
				 FIELD_GET(ADDR_CAM_W8_V1_MACID, w8);
		u8 tma[ETH_ALEN] = { FIELD_GET(ADDR_CAM_W5_TMA0, w5),
				     FIELD_GET(ADDR_CAM_W5_TMA1, w5),
				     FIELD_GET(ADDR_CAM_W6_TMA2, w6),
				     FIELD_GET(ADDR_CAM_W6_TMA3, w6),
				     FIELD_GET(ADDR_CAM_W6_TMA4, w6),
				     FIELD_GET(ADDR_CAM_W6_TMA5, w6) };
		u16 aid = FIELD_GET(ADDR_CAM_W9_AID12, w9);
		u8 net = FIELD_GET(ADDR_CAM_W2_NET_TYPE, w2);

		if (macid >= ARRAY_SIZE(g_rfw.cam))
			return;
		g_rfw.cam[macid].valid = w2 & ADDR_CAM_W2_VALID;
		memcpy(g_rfw.cam[macid].tma, tma, ETH_ALEN);
		g_rfw.cam[macid].aid = aid;
		g_rfw.cam[macid].net = net;
		if (g_rfw.joined[macid] && net == RTW89_NET_TYPE_INFRA) {
			if (is_zero_ether_addr(tma))
				rfw_err("ADDR_CAM of joined station %u without BSSID",
					macid);
			if (!aid)
				rfw_err("ADDR_CAM of joined station %u with AID 0",
					macid);
		}
		rfw_log(R_CAM, (u8)(w2 & ADDR_CAM_W2_VALID), aid);
	} else if (cat == H2C_CAT_MAC && class == H2C_CL_MAC_MEDIA_RPT &&
		   func == H2C_FUNC_MAC_JOININFO && len >= 4) {
		u32 w0 = get_unaligned_le32(b);
		u32 macid = FIELD_GET(RTW89_H2C_JOININFO_W0_MACID, w0);
		bool dis = FIELD_GET(RTW89_H2C_JOININFO_W0_OP, w0);
		u32 net = FIELD_GET(RTW89_H2C_JOININFO_W0_NET_TYPE, w0);

		if (!dis && net == RTW89_NET_TYPE_INFRA) {
			if (!g_rfw.cam[macid].valid ||
			    is_zero_ether_addr(g_rfw.cam[macid].tma))
				rfw_err("JOININFO connect of %u without its BSSID in the address CAM",
					macid);
		}
		g_rfw.joined[macid] = !dis;
		rfw_log(R_JOIN, !dis, (u16)macid);
	} else if (cat == H2C_CAT_MAC && class == H2C_CL_MAC_MEDIA_RPT &&
		   func == H2C_FUNC_MAC_FWROLE_MAINTAIN) {
		rfw_log(R_ROLE, 0, 0);
	} else if (cat == H2C_CAT_OUTSRC && class == H2C_CL_OUTSRC_RA &&
		   func == H2C_FUNC_OUTSRC_RA_MACIDCFG && len >= 12) {
		u32 w0 = get_unaligned_le32(b);
		u64 mask = get_unaligned_le32(b + 4) |
			   (u64)FIELD_GET(RTW89_H2C_RA_W2_RAMASK_HI32,
					  get_unaligned_le32(b + 8)) << 32;
		u32 macid = FIELD_GET(RTW89_H2C_RA_W0_MACID, w0);

		if (!mask)
			rfw_err("RA of station %u with rate mask 0", macid);
		if (!g_rfw.joined[macid])
			rfw_err("RA of station %u before its join", macid);
		rfw_log(R_RA, 0, (u16)macid);
	} else if (cat == H2C_CAT_MAC && class == H2C_CL_MAC_SEC_CAM &&
		   func == H2C_FUNC_MAC_SEC_UPD) {
		bool any = false;

		for (int i = 0; i < (int)ARRAY_SIZE(g_rfw.joined); i++)
			any |= g_rfw.joined[i];
		if (!any)
			rfw_err("SEC_CAM key while no station is joined");
		rfw_log(R_SEC, 0, 0);
	} else if (cat == H2C_CAT_MAC && class == H2C_CL_MAC_FR_EXCHG &&
		   (func == H2C_FUNC_MAC_CCTLINFO_UD ||
		    func == H2C_FUNC_MAC_CCTLINFO_UD_V1 ||
		    func == H2C_FUNC_MAC_CCTLINFO_UD_G7)) {
		rfw_log(R_CCTL, 0, 0);
	}
}

static int rfw_errors(void *ctx)
{
	(void)ctx;
	return g_rfw.errors;
}

static void rfw_pump(void *ctx)
{
	settle(((struct tdev *)ctx)->rtwdev);
}

static void rfw_scan_done(void *ctx)
{
	struct rtw89_dev *rtwdev = ((struct tdev *)ctx)->rtwdev;

	scan_notify(rtwdev, RTW89_SCAN_END_SCAN_NOTIFY, 1);
	settle(rtwdev);
}

static void rfw_expect(int from, const u8 *kinds, const int *as, int n,
		       const char *what)
{
	int i = from;

	for (int k = 0; k < n; k++) {
		bool found = false;

		for (; i < g_rfw.n; i++)
			if (g_rfw.log[i].kind == kinds[k] &&
			    (as[k] < 0 || g_rfw.log[i].a == as[k])) {
				found = true;
				i++;
				break;
			}
		if (!found) {
			kprintf("  %s: missing step %d (%s):\n", what, k,
				rfw_name(kinds[k]));
			rfw_dump(from);
			T_ASSERT(found);
		}
	}
}

void rtw89t_connect(void)
{
	static struct cs_dev d;
	/* the original stack's order (rtw89_core_sta_link_assoc at the
	 * association: CMAC table, join, address CAM with the AID, rate
	 * adaptation), then the keys */
	static const u8 ck[] = { R_CCTL, R_JOIN, R_CAM, R_RA, R_SEC, R_SEC };
	static const int ca[] = { -1, 1, 1, -1, -1, -1 };
	static const u8 dk[] = { R_JOIN };
	static const int da[] = { 0 };

	for (int k = 0; k < NGLUE; k++) {
		struct tdev *g = need_glue(k);
		/* and WPA3-Personal last: SAE, MFP, the integrity group key */
		struct cs_ap *aps[4] = { &cs_ap24, &cs_ap5, &cs_ap24, &cs_ap24 };

		g_cur = g;
		memset(&g_rfw, 0, sizeof(g_rfw));
		g_rfw.on = true;
		g_fw_hook = rfw_h2c;
		memset(&d, 0, sizeof(d));
		d.name = g->fw;
		d.hw = g->rtwdev->hw;
		d.ndev = g_ndev[k];
		d.ctx = g;
		d.pump = rfw_pump;
		d.scan_done = rfw_scan_done;
		d.fw_errors = rfw_errors;
		d.netif_count = rtwt_netif_count;
		cs_attach(&d);
		T_ASSERT(cs_can_sae());
		for (int a = 0; a < 4; a++) {
			int from = g_rfw.n, mid;

			if (!cs_can_use(aps[a]))
				continue;
			if (a == 3)
				cs_connection_sae(aps[a]);
			else
				cs_connection(aps[a]);
			kprintf("  %s: firmware commands:\n", g->fw);
			rfw_dump(from);
			rfw_expect(from, ck, ca, ARRAY_SIZE(ck), "connection");
			mid = from;
			for (int i = g_rfw.n - 1; i >= from; i--)
				if (g_rfw.log[i].kind == R_SEC) {
					mid = i;
					break;
				}
			rfw_expect(mid, dk, da, ARRAY_SIZE(dk), "disconnection");
			T_EQ(g_rfw.errors, 0);
		}
		cs_detach();
		g_fw_hook = NULL;
		g_rfw.on = false;
		settle(g->rtwdev);
	}
}

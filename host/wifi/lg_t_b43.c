/* Host test of the Broadcom b43 driver and its buses (host/test-wifi.sh
 * legacy): the ssb/bcma PCI tables and b43's core tables, b43's firmware
 * file checks and initial-values parser over hostile files, hostile
 * receive headers through b43_rx() into a started net80211 radio, the
 * SPROM parsers of ssb and bcma over garbage (lg_t_ssb.c, lg_t_bcma.c),
 * and the firmware request: without the (not redistributable) files the
 * radio is not registered and the driver says where the files go; with
 * files of the right format it registers.
 *
 * The unit includes b43's main.c (the firmware request, the parsers and
 * the device set-up are static there); the kernel build compiles it as it
 * is.  The core's registers are plain memory behind b43_bus_dev's access
 * functions; the radio's start/stop/configuration (core init with the
 * microcode handshake) are replaced in a copy of the driver's ops.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "main.c"
#include "lg_test.h"

int wl_init_ssb_modinit(void);
int wl_init_bcma_modinit(void);
int wl_init_b43_init(void);
void ssbt_sprom_fuzz(int iters, unsigned int (*rnd)(void));
void bcmat_sprom_fuzz(int iters, unsigned int (*rnd)(void));

/* ===========================================================================
 * Tables
 * ======================================================================== */

static const struct wl_pci_driver *g_ssb_pci, *g_bcma_pci;

static void bring_buses(void)
{
	if (g_ssb_pci)
		return;
	/* the buses register their PCI host drivers, then b43 its core
	 * drivers on both buses (no device: nothing binds) */
	g_ssb_pci = lgt_pci_driver(wl_init_ssb_modinit);
	g_bcma_pci = lgt_pci_driver(wl_init_bcma_modinit);
	T_EQ(wl_init_b43_init(), 0);
}

void b43t_tables(void)
{
	const struct pci_device_id *id;
	int nssb = 0, nbcma = 0, ncore_ssb = 0, ncore_bcma = 0;

	bring_buses();
	for (id = g_ssb_pci->id_table; id->vendor; id++)
		nssb++;
	for (id = g_bcma_pci->id_table; id->vendor; id++)
		nbcma++;
	for (const struct ssb_device_id *s = b43_ssb_tbl; s->vendor; s++)
		ncore_ssb++;
	for (const struct bcma_device_id *b = b43_bcma_tbl; b->manuf; b++)
		ncore_bcma++;
	T_ASSERT(nssb > 10 && nbcma > 10 && ncore_ssb > 5 && ncore_bcma > 3);
	/* the firmware is not shipped (not redistributable) */
	T_ASSERT(!lgt_fw_listed("b43/ucode16_mimo.fw"));
	T_ASSERT(!lgt_fw_listed("b43/ucode5.fw"));
	kprintf("b43: ssb PCI bridge %d IDs, bcma PCI host %d IDs; b43 cores: ssb %d, bcma %d\n",
		nssb, nbcma, ncore_ssb, ncore_bcma);
}

/* ===========================================================================
 * A core as the bus probe hands it to b43
 * ======================================================================== */

#define B43_REGS 0x1000

struct bdev {
	struct b43_bus_dev bus;
	struct device d;
	struct ssb_sprom sprom;
	u8 regs[B43_REGS];
	struct b43_wldev *wldev;
	struct b43_wl *wl;
	bool registered;
};

static u16 f_r16(struct b43_bus_dev *dev, u16 off)
{
	struct bdev *t = container_of(dev, struct bdev, bus);

	return off <= B43_REGS - 2 ? get_unaligned_le16(t->regs + off) : 0;
}

static u32 f_r32(struct b43_bus_dev *dev, u16 off)
{
	struct bdev *t = container_of(dev, struct bdev, bus);

	return off <= B43_REGS - 4 ? get_unaligned_le32(t->regs + off) : 0;
}

static void f_w16(struct b43_bus_dev *dev, u16 off, u16 v)
{
	struct bdev *t = container_of(dev, struct bdev, bus);

	if (off <= B43_REGS - 2)
		put_unaligned_le16(v, t->regs + off);
}

static void f_w32(struct b43_bus_dev *dev, u16 off, u32 v)
{
	struct bdev *t = container_of(dev, struct bdev, bus);

	if (off <= B43_REGS - 4)
		put_unaligned_le32(v, t->regs + off);
}

static void f_bread(struct b43_bus_dev *dev, void *buf, size_t count, u16 off,
		    u8 w)
{
	memset(buf, 0, count);
}

static void f_bwrite(struct b43_bus_dev *dev, const void *buf, size_t count,
		     u16 off, u8 w)
{
}

static int f_pd(struct b43_bus_dev *dev)
{
	return 0;
}

static int f_pu(struct b43_bus_dev *dev, bool dyn)
{
	return 0;
}

/* the radio: no core init in the harness (microcode handshake) */
static int f_start(struct ieee80211_hw *hw)
{
	return 0;
}

static void f_stop(struct ieee80211_hw *hw, bool suspend)
{
}

static int f_add_if(struct ieee80211_hw *hw, struct ieee80211_vif *vif)
{
	return 0;
}

static void f_rm_if(struct ieee80211_hw *hw, struct ieee80211_vif *vif)
{
}

static int f_config(struct ieee80211_hw *hw, int radio_idx, u32 changed)
{
	return 0;
}

static void f_bss(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
		  struct ieee80211_bss_conf *conf, u64 changed)
{
}

static int f_conf_tx(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
		     unsigned int link_id, u16 q,
		     const struct ieee80211_tx_queue_params *p)
{
	return 0;
}

static void f_filter(struct ieee80211_hw *hw, unsigned int changed,
		     unsigned int *fflags, u64 multicast)
{
	*fflags = 0;
}

static void f_rfkill(struct ieee80211_hw *hw)
{
}

static struct ieee80211_ops g_b43_ops;
static const u8 g_mac[ETH_ALEN] = { 0x00, 0x90, 0x4c, 0x43, 0x22, 0x01 };

/* An N-PHY 802.11 core (BCM4322 class, core revision 16) on bcma. */
static struct bdev *mk_dev(void)
{
	struct bdev *t = kzalloc(sizeof(*t), GFP_KERNEL);
	struct b43_wldev *wldev;

	T_ASSERT(t);
	device_initialize(&t->d);
	dev_set_name(&t->d, "b43test");
	t->bus.bus_type = B43_BUS_BCMA;
	t->bus.bus_may_powerdown = f_pd;
	t->bus.bus_powerup = f_pu;
	t->bus.read16 = f_r16;
	t->bus.read32 = f_r32;
	t->bus.write16 = f_w16;
	t->bus.write32 = f_w32;
	t->bus.block_read = f_bread;
	t->bus.block_write = f_bwrite;
	t->bus.dev = &t->d;
	t->bus.dma_dev = &t->d;
	t->bus.chip_id = 0x4322;
	t->bus.chip_rev = 1;
	t->bus.core_id = BCMA_CORE_80211;
	t->bus.core_rev = 16;
	memcpy(t->sprom.et1mac, g_mac, ETH_ALEN);
	t->bus.bus_sprom = &t->sprom;
	t->wl = b43_wireless_init(&t->bus);
	T_ASSERT(!IS_ERR(t->wl));
	wldev = kzalloc(sizeof(*wldev), GFP_KERNEL);
	T_ASSERT(wldev);
	t->wldev = wldev;
	wldev->dev = &t->bus;
	wldev->wl = t->wl;
	wldev->phy.type = B43_PHYTYPE_N;
	wldev->phy.rev = 8;
	wldev->phy.radio_ver = 0x2056;
	wldev->phy.radio_rev = 5;
	wldev->fw.hdr_format = B43_FW_HDR_410;
	wldev->fw.rev = 784;
	t->wl->current_dev = wldev;
	T_EQ(b43_setup_bands(wldev, true, false), 0);
	g_b43_ops = b43_hw_ops;
	g_b43_ops.start = f_start;
	g_b43_ops.stop = f_stop;
	g_b43_ops.add_interface = f_add_if;
	g_b43_ops.remove_interface = f_rm_if;
	g_b43_ops.config = f_config;
	g_b43_ops.bss_info_changed = f_bss;
	g_b43_ops.conf_tx = f_conf_tx;
	g_b43_ops.configure_filter = f_filter;
	g_b43_ops.rfkill_poll = f_rfkill;
	lgt_set_hw_ops(t->wl->hw, &g_b43_ops);
	return t;
}

static void free_dev(struct bdev *t)
{
	if (t->wl->hw_registered)
		ieee80211_unregister_hw(t->wl->hw);
	b43_release_firmware(t->wldev);
	ieee80211_free_hw(t->wl->hw);
	kfree(t->wldev);
	wl_devres_release_all(&t->d);
	kfree(t);
}

/* ===========================================================================
 * Firmware files and initial values
 * ======================================================================== */

/* A firmware file in b43's format: header (type, version 1, size), data. */
static size_t mk_fw(u8 *buf, u8 type, const void *data, u32 n, u32 hsize)
{
	struct b43_fw_header *h = (void *)buf;

	memset(h, 0, sizeof(*h));
	h->type = type;
	h->ver = 1;
	h->size = cpu_to_be32(hsize);
	memcpy(buf + sizeof(*h), data, n);
	return sizeof(*h) + n;
}

void b43t_fw_fuzz(void)
{
	int iters = lgt_iters(20000), ok = 0, bad = 0, ivok = 0;
	struct bdev *t = mk_dev();
	struct b43_request_fw_context *ctx = kzalloc(sizeof(*ctx), GFP_KERNEL);
	static u8 buf[4096];

	T_ASSERT(ctx);
	ctx->dev = t->wldev;
	ctx->req_type = B43_FWTYPE_PROPRIETARY;
	for (int k = 0; k < iters; k++) {
		struct b43_firmware_file *f = (k % 2) ? &t->wldev->fw.ucode :
							&t->wldev->fw.initvals;
		u32 n = lgt_rand() % 512;
		size_t len;
		u8 *file;

		lgt_fill(buf, sizeof(buf));
		switch (k % 4) {
		case 0: /* honest */
			len = mk_fw(buf, (k % 2) ? B43_FW_TYPE_UCODE : B43_FW_TYPE_IV,
				    buf + 1024, n, (k % 2) ? n : n / 6);
			break;
		case 1: /* size field lies */
			len = mk_fw(buf, B43_FW_TYPE_UCODE, buf + 1024, n,
				    lgt_rand());
			break;
		case 2: /* shorter than the header */
			len = lgt_rand() % 8;
			break;
		default: /* garbage */
			len = lgt_rand() % 600;
			break;
		}
		/* the file exactly as long as it is (ASan sees an over-read) */
		file = kmalloc(len ? len : 1, GFP_KERNEL);
		T_ASSERT(file);
		memcpy(file, buf, len);
		lgt_fw_set("b43/fuzz.fw", file, len);
		kfree(file);
		b43_do_release_fw(f);
		if (b43_do_request_fw(ctx, "fuzz", f, false) == 0) {
			ok++;
			/* an initial-values file goes through the writer */
			if (f == &t->wldev->fw.initvals && f->data) {
				const struct b43_fw_header *h = (const void *)f->data->data;
				size_t cnt = be32_to_cpu(h->size);

				if (!b43_write_initvals(t->wldev,
						(const struct b43_iv *)(f->data->data + sizeof(*h)),
						cnt, f->data->size - sizeof(*h)))
					ivok++;
			}
		} else {
			bad++;
		}
		b43_do_release_fw(f);
	}
	lgt_fw_set("b43/fuzz.fw", NULL, 0);
	kfree(ctx);
	free_dev(t);
	kprintf("b43: %d firmware files: %d accepted (%d initial-value sets written), %d refused\n",
		iters, ok, ivok, bad);
	T_ASSERT(ok > 0 && bad > 0);
}

/* ===========================================================================
 * Receive headers
 * ======================================================================== */

void b43t_rx_fuzz(void)
{
	int iters = lgt_iters(40000);
	struct bdev *t = mk_dev();
	struct net_device *nd;
	struct b43_rxhdr_fw4 hdr;
	int before = lgt_netif_count();

	T_EQ(ieee80211_register_hw(t->wl->hw), 0);
	t->wl->hw_registered = true;
	nd = lgt_first_netdev(t->wl->hw);
	T_ASSERT(nd);
	T_EQ(lgt_ifup(nd), 0);
	for (int k = 0; k < iters; k++) {
		struct sk_buff *skb;
		u32 len = lgt_rand() % (k % 8 ? 128 : 2400);

		lgt_fill(&hdr, sizeof(hdr));
		t->wldev->fw.hdr_format = k % 3;
		if (k % 2) {
			/* a plausible channel: N-PHY, 2.4 GHz, channel 1..13 */
			u16 cs = (u16)((1 + lgt_rand() % 13) << B43_RX_CHAN_ID_SHIFT |
				       B43_PHYTYPE_N);

			if (t->wldev->fw.hdr_format == B43_FW_HDR_598)
				hdr.format_598.channel = cpu_to_le16(cs);
			else
				hdr.format_351.channel = cpu_to_le16(cs);
		}
		skb = dev_alloc_skb(len + 32);
		T_ASSERT(skb);
		lgt_fill(skb_put(skb, len), len);
		b43_rx(t->wldev, skb, &hdr);
		if (k % 512 == 0)
			wl_host_tick(1);
	}
	kprintf("b43: %d hostile receive headers (%d frames to the stack)\n",
		iters, lgt_netif_count() - before);
	T_EQ(lgt_ifdown(nd), 0);
	free_dev(t);
}

void b43t_sprom_fuzz(void)
{
	int iters = lgt_iters(20000);

	ssbt_sprom_fuzz(iters, lgt_rand);
	bcmat_sprom_fuzz(iters, lgt_rand);
}

/* ===========================================================================
 * The firmware request: missing (not shipped) and present
 * ======================================================================== */

void b43t_glue(void)
{
	static u8 code[64], file[256];
	struct b43_iv iv[2];
	struct bdev *t;
	size_t n;

	bring_buses();
	/* nothing in /lib/firmware/b43: the help text, no registration */
	t = mk_dev();
	b43_request_firmware(&t->wl->firmware_load);
	T_ASSERT(!t->wl->hw_registered);
	free_dev(t);

	/* files of the right format: the radio registers */
	lgt_fill(code, sizeof(code));
	n = mk_fw(file, B43_FW_TYPE_UCODE, code, sizeof(code), sizeof(code));
	lgt_fw_set("b43/ucode16_mimo.fw", file, n);
	iv[0].offset_size = cpu_to_be16(0x0100);
	iv[0].data.d16 = cpu_to_be16(0x1234);
	iv[1].offset_size = cpu_to_be16(0x0104 | B43_IV_32BIT);
	iv[1].data.d32 = cpu_to_be32(0x12345678);
	n = mk_fw(file, B43_FW_TYPE_IV, iv, sizeof(iv), 2);
	lgt_fw_set("b43/n0initvals16.fw", file, n);
	lgt_fw_set("b43/n0bsinitvals16.fw", file, n);
	t = mk_dev();
	b43_request_firmware(&t->wl->firmware_load);
	T_ASSERT(t->wl->hw_registered);
	T_ASSERT(lgt_first_netdev(t->wl->hw));
	T_ASSERT(t->wl->hw->wiphy->bands[NL80211_BAND_2GHZ]);
	kprintf("b43: without firmware not registered; with b43-format files registered\n");
	free_dev(t);
	lgt_fw_set("b43/ucode16_mimo.fw", NULL, 0);
	lgt_fw_set("b43/n0initvals16.fw", NULL, 0);
	lgt_fw_set("b43/n0bsinitvals16.fw", NULL, 0);
}

/* ===========================================================================
 * Two chips on their backplane, end to end (group connect_b43): a BCM4331
 * (802.11 core rev 29, HT-PHY, radio 2059; one hardware queue, as the
 * driver runs this chip) and a BCM43224 (core rev 23, N-PHY rev 6, radio
 * 2056 rev 5; four EDCA queues): the real bcma probe, core attach and
 * reset, firmware request, core init with the microcode handshake, PHY
 * and radio initialisation, 64-bit DMA, interrupts, and the connections
 * of host/wifi/conn_sim.c through net80211, then the removal.
 *
 * The model of the core:
 *   - the agent (IOCTL/RESET_CTL/RESET_ST/IOST with both PHYs and DMA64)
 *     and the clock control (HT available), the chip common core;
 *   - the microcode: uploaded through SHM (UCODE routing, auto-increment),
 *     started with PSM_RUN: it reports MAC_SUSPENDED and its revision in
 *     SHM; a MAC suspend (ENABLED cleared) is acknowledged with
 *     MAC_SUSPENDED; the microcode reads its configuration from SHM: the
 *     channel (SH_CHAN) it receives and sends on, the EDCA parameters of
 *     its four queues (QOS params), the key table and key index block,
 *     the MAC filter (own address, BSSID) and the template RAM;
 *   - SHM, template RAM, PHY and radio registers as the core holds them
 *     (the radio's calibration status bits complete);
 *   - DMA64: transmit rings walked from the last index to TXINDEX (header
 *     descriptor + frame descriptor), completed through XMITSTAT with the
 *     frame's cookie; receive ring filled from RXSTATUS's current slot up
 *     to RXINDEX (receive header with the MAC status and channel, the
 *     frame at the firmware's frame offset); GEN/DMA interrupt reasons.
 * Checked as the microcode would need it: every frame leaves a queue
 * whose EDCA parameters are sane (CW 2^n - 1, CWmin <= CWmax, AIFS
 * 1..15), with the MAC enabled, on the channel of the AP it goes to;
 * protected data names a key slot with an AES key; frames are received
 * only on SH_CHAN, unicast only for the own address, beacons only of the
 * BSSID (or with beacon promiscuity), decrypted only with a key of the
 * transmitter.  Once associated: the BSSID in the MAC filter and the
 * template RAM, the AP's EDCA parameters in the queues' SHM blocks.
 * (The core sits on a backplane without a PCI host core here: interrupt
 * routing through the PCIe core is not part of the model.)
 * ======================================================================== */

#include "kernel/net/net80211/ieee80211_i.h"
#include "phy_ht.h"
#include "phy_n.h"
#include "radio_2059.h"
#include "radio_2056.h"
#include "conn_sim.h"

/* The chips modelled. */
struct bm_part {
	const char *name;
	u16 chip_id;
	u8 chip_rev, core_rev, phy_type, phy_rev;
	u16 radio_id;
	u8 radio_rev;
	u16 dev_id; /* the card's device ID (SPROM) */
	const char *ucode, *iv, *bsiv;
};

static const struct bm_part bm_parts[] = {
	{ "BCM4331", 0x4331, 2, 29, B43_PHYTYPE_HT, 1, 0x2059, 0, 0x4331,
	  "b43/ucode29_mimo.fw", "b43/ht0initvals29.fw",
	  "b43/ht0bsinitvals29.fw" },
	{ "BCM43224", 43224, 1, 23, B43_PHYTYPE_N, 6, 0x2056, 5, 0x4353,
	  "b43/ucode16_mimo.fw", "b43/n0initvals16.fw",
	  "b43/n0bsinitvals16.fw" },
};

static const struct bm_part *g_bp = &bm_parts[0];

#define BM_NREG 0x1000
#define BM_SHM 0x2000

static struct {
	spinlock_t lock;
	u16 r16[BM_NREG / 2]; /* the core's registers (16-bit view) */
	u32 agent[0x1000 / 4];
	u32 cc[0x1000 / 4]; /* chip common */
	u32 shm[5][BM_SHM]; /* UCODE, SHARED, SCRATCH, HW, RCMTA (words) */
	u32 shm_ctl;
	u32 ram[0x1000];
	u16 phy[0x2000];
	u16 radio[0x10000];
	u16 phy_addr, radio_addr;
	u16 mf[3 * 64]; /* the MAC filter (3 words per entry) */
	int mf_idx;
	u32 gen_reason, dma_reason[6];
	u32 xstat[64][2];
	int nxstat;
	int tx_last[6]; /* slots processed per TX ring */
	int rx_slot;
	bool ucode_running;
	u64 pn[8];
	int errors;
	int tx_frames, tx_data_ap, tx_data_ap_key, rx_frames, rx_dropped;
	int rx_drop_chan, rx_drop_filter, rx_noroom;
} g_bm;

static struct bcma_bus g_bbus;
static struct bcma_device g_bcore, g_bcc;
static struct device g_bdev_dma;

static void bm_err(const char *fmt, ...) __printf(1, 2);
static void bm_err(const char *fmt, ...)
{
	char msg[256];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(msg, sizeof(msg), fmt, ap);
	va_end(ap);
	g_bm.errors++;
	kprintf("%s MODEL: %s\n", g_bp->name, msg);
}

static u32 bm_r32(u16 off)
{
	return g_bm.r16[off / 2] | (u32)g_bm.r16[off / 2 + 1] << 16;
}

static void bm_w32raw(u16 off, u32 v)
{
	g_bm.r16[off / 2] = (u16)v;
	g_bm.r16[off / 2 + 1] = (u16)(v >> 16);
}

/* SHARED memory, 16 bits at a byte offset */
static u16 shm16(u16 byteoff)
{
	u32 w = g_bm.shm[B43_SHM_SHARED][(byteoff >> 2) % BM_SHM];

	return byteoff & 2 ? (u16)(w >> 16) : (u16)w;
}

static void shm16_set(u16 byteoff, u16 v)
{
	u32 *w = &g_bm.shm[B43_SHM_SHARED][(byteoff >> 2) % BM_SHM];

	*w = byteoff & 2 ? (*w & 0xffff) | (u32)v << 16 : (*w & 0xffff0000) | v;
}

static bool bm_cw_ok(u32 cw)
{
	return cw && cw <= 1023 && ((cw + 1) & cw) == 0;
}

static void *bm_dma_va(u32 lo, u32 hi)
{
	/* (the translation bits of the high word stripped) */
	return phys_to_virt((u64)(hi & 0x3fffffff) << 32 | lo);
}

static void bm_mac(int entry, u8 *mac)
{
	for (int i = 0; i < 3; i++) {
		mac[2 * i] = (u8)g_bm.mf[entry * 3 + i];
		mac[2 * i + 1] = (u8)(g_bm.mf[entry * 3 + i] >> 8);
	}
}

/* the microcode's key slot for a pairwise key of `mac' (RCMTA), -1 */
static int bm_key_of(const u8 *mac)
{
	for (int i = 0; i < 64; i++) {
		u32 lo = g_bm.shm[B43_SHM_RCMTA][i * 2];
		u32 hi = g_bm.shm[B43_SHM_RCMTA][i * 2 + 1];
		u8 m[ETH_ALEN] = { (u8)lo, (u8)(lo >> 8), (u8)(lo >> 16),
				   (u8)(lo >> 24), (u8)hi, (u8)(hi >> 8) };

		if (ether_addr_equal(m, mac))
			return i + 4; /* (pairwise slots follow the 4 group keys) */
	}
	return -1;
}

static int bm_key_alg(int slot)
{
	return shm16(B43_SHM_SH_KEYIDXBLOCK + slot * 2) & 0x7;
}

/* ---- transmit ---- */

static u16 bm_chan(void)
{
	return shm16(B43_SHM_SH_CHAN) & 0xff;
}

static void bm_tx_frame(int ring, const struct b43_txhdr *th,
			const struct ieee80211_hdr *h, int len)
{
	/* the queue of the ring: rings 0..3 are AC_BK, AC_BE, AC_VI, AC_VO
	 * (B43_QOS_PARAMS order), ring 4 multicast */
	int q = ring < 4 ? ring : 1;
	u16 base = (u16)B43_QOS_PARAMS(q);
	u32 cwmin = shm16(base + 2 * B43_QOSPARAM_CWMIN);
	u32 cwmax = shm16(base + 2 * B43_QOSPARAM_CWMAX);
	u32 aifs = shm16(base + 2 * B43_QOSPARAM_AIFS);
	u32 macctl = le32_to_cpu(th->mac_ctl);
	u16 fc = le16_to_cpu(h->frame_control);
	const struct cs_ap *aps[2] = { &cs_ap24, &cs_ap5 };

	g_bm.tx_frames++;
	if (!(bm_r32(B43_MMIO_MACCTL) & B43_MACCTL_ENABLED))
		bm_err("TX on ring %d with the MAC suspended", ring);
	/* the queue parameters count only with EDCF on (without it the
	 * microcode's own DCF contention applies: BCM4331, one queue) */
	if ((shm16(B43_SHM_SH_HOSTF1) & B43_HF_EDCF) &&
	    (!bm_cw_ok(cwmin) || !bm_cw_ok(cwmax) || cwmin > cwmax || !aifs ||
	     aifs > 15))
		bm_err("TX on ring %d (queue %d) with invalid EDCA: cw %u/%u aifs %u",
		       ring, q, cwmin, cwmax, aifs);
	if (len < 24)
		return;
	for (int i = 0; i < 2; i++)
		if (ether_addr_equal(h->addr1, aps[i]->addr) &&
		    bm_chan() != aps[i]->chan)
			bm_err("frame 0x%04x for %pM sent on channel %u", fc, h->addr1,
			       bm_chan());
	if (ieee80211_is_data(h->frame_control) &&
	    !ieee80211_is_nullfunc(h->frame_control) &&
	    !ieee80211_is_qos_nullfunc(h->frame_control) &&
	    (ether_addr_equal(h->addr1, cs_ap24.addr) ||
	     ether_addr_equal(h->addr1, cs_ap5.addr))) {
		g_bm.tx_data_ap++;
		if (fc & IEEE80211_FCTL_PROTECTED) {
			int k = (macctl & B43_TXH_MAC_KEYIDX) >> B43_TXH_MAC_KEYIDX_SHIFT;
			int alg = (macctl & B43_TXH_MAC_KEYALG) >> B43_TXH_MAC_KEYALG_SHIFT;

			if (!alg)
				return; /* (encrypted by the host) */
			if (bm_key_alg(k) != alg)
				bm_err("protected TX with key slot %d of algorithm %d (slot has %d)",
				       k, alg, bm_key_alg(k));
			else
				g_bm.tx_data_ap_key++;
		}
	}
}

static void bm_tx_run(int ring, u32 index)
{
	u16 b = (u16)(B43_MMIO_DMA64_BASE0 + ring * 0x40);
	u32 lo = bm_r32(b + B43_DMA64_TXRINGLO), hi = bm_r32(b + B43_DMA64_TXRINGHI);
	struct b43_dmadesc64 *d = bm_dma_va(lo & ~0x1fffu, hi);
	int slot = g_bm.tx_last[ring];
	int end = (int)((index & 0x1fff) / sizeof(*d));

	while (slot != end) {
		struct b43_dmadesc64 *hd = &d[slot];
		u32 c0 = le32_to_cpu(hd->control0);
		const struct b43_txhdr *th;
		struct b43_dmadesc64 *fd;
		const void *frame;
		int flen;

		if (!(c0 & B43_DMA64_DCTL0_FRAMESTART)) {
			bm_err("TX ring %d slot %d: no frame start", ring, slot);
			break;
		}
		th = bm_dma_va(le32_to_cpu(hd->address_low), le32_to_cpu(hd->address_high));
		slot = (slot + 1) % B43_TXRING_SLOTS;
		fd = &d[slot];
		frame = bm_dma_va(le32_to_cpu(fd->address_low), le32_to_cpu(fd->address_high));
		flen = (int)(le32_to_cpu(fd->control1) & B43_DMA64_DCTL1_BYTECNT);
		bm_tx_frame(ring, th, frame, flen);
		slot = (slot + 1) % B43_TXRING_SLOTS;
		if (g_bm.nxstat < 64) {
			/* valid, acknowledged, sent once; the cookie and the
			 * sequence number */
			g_bm.xstat[g_bm.nxstat][0] =
				(u32)le16_to_cpu(th->format_598.cookie) << 16 |
				1 << 12 | 0x2 | 0x1;
			g_bm.xstat[g_bm.nxstat][1] = flen >= 24 ?
				le16_to_cpu(((const struct ieee80211_hdr *)frame)->seq_ctrl) >> 4 : 0;
			g_bm.nxstat++;
		}
		g_bm.gen_reason |= B43_IRQ_TX_OK;
	}
	g_bm.tx_last[ring] = slot;
	bm_w32raw(b + B43_DMA64_TXSTATUS, (slot * (u32)sizeof(*d)) & 0x1fff);
}

/* ---- the core's registers ---- */

static u32 bm_read(u16 off, int size)
{
	u32 v;

	if (off == B43_MMIO_SHM_DATA || off == B43_MMIO_SHM_DATA_UNALIGNED) {
		u32 rt = (g_bm.shm_ctl >> 16) & 0xff, o = g_bm.shm_ctl & 0xffff;
		u32 w = rt < 5 ? g_bm.shm[rt][o % BM_SHM] : 0;

		if (size == 4 && (g_bm.shm_ctl >> 16) & B43_SHM_AUTOINC_R)
			g_bm.shm_ctl = (g_bm.shm_ctl & 0xffff0000) | ((o + 1) & 0xffff);
		if (size == 4)
			return w;
		return off == B43_MMIO_SHM_DATA ? (u16)w : (u16)(w >> 16);
	}
	switch (off) {
	case B43_MMIO_PHY_VER:
		return (u32)g_bp->phy_type << B43_PHYVER_TYPE_SHIFT |
		       g_bp->phy_rev;
	case B43_MMIO_PHY_DATA:
		/* the RF sequencer is never busy; the rest as written */
		if (g_bp->phy_type == B43_PHYTYPE_HT &&
		    g_bm.phy_addr == B43_PHY_HT_RF_SEQ_STATUS)
			return 0;
		if (g_bp->phy_type == B43_PHYTYPE_N &&
		    g_bm.phy_addr == B43_NPHY_RFSEQST)
			return 0;
		/* an RF control command is carried out at once */
		if (g_bp->phy_type == B43_PHYTYPE_N &&
		    g_bm.phy_addr == B43_NPHY_RFCTL_CMD)
			return g_bm.phy[B43_NPHY_RFCTL_CMD] &
			       ~(B43_NPHY_RFCTL_CMD_START |
				 B43_NPHY_RFCTL_CMD_RXTX);
		return g_bm.phy[g_bm.phy_addr & 0x1fff];
	case B43_MMIO_RADIO_DATA_LOW:
	case B43_MMIO_RADIO_DATA_HIGH: {
		/* the older radio interface (radio 2056): the ID word, and
		 * register reads with the read flag 0x100 */
		u32 id = (u32)g_bp->radio_rev << 28 |
			 (u32)g_bp->radio_id << 12 | 0x17f;

		if (g_bm.radio_addr == B43_RADIOCTL_ID)
			return off == B43_MMIO_RADIO_DATA_LOW ? (u16)id :
							       (u16)(id >> 16);
		if (off == B43_MMIO_RADIO_DATA_HIGH)
			return 0;
		v = g_bm.radio[g_bm.radio_addr & ~0x100];
		/* calibrations complete */
		if ((g_bm.radio_addr & ~0x100) == (B2056_SYN | B2056_SYN_RCAL_CODE_OUT))
			v |= 0x80;
		return v;
	}
	case B43_MMIO_RADIO24_DATA:
		/* register reads carry the read flag 0x200 (the ID reads at
		 * 0..2 do not) */
		switch (g_bm.radio_addr) {
		case 0:
			return 0x0; /* revision 0, version 0 */
		case 1:
			return 0x59;
		case 2:
			return 0x20; /* 2059 */
		case 0x200 | R2059_C3 | R2059_RCAL_STATUS:
			return 1;
		case 0x200 | R2059_RCCAL_DONE_OSCCAP:
			return 2;
		}
		return g_bm.radio[g_bm.radio_addr & 0xfff & ~0x200];
	case B43_MMIO_GEN_IRQ_REASON:
		return g_bm.gen_reason;
	case B43_MMIO_DMA0_REASON:
	case B43_MMIO_DMA0_REASON + 8:
	case B43_MMIO_DMA0_REASON + 16:
	case B43_MMIO_DMA0_REASON + 24:
	case B43_MMIO_DMA0_REASON + 32:
	case B43_MMIO_DMA0_REASON + 40:
		return g_bm.dma_reason[(off - B43_MMIO_DMA0_REASON) / 8];
	case B43_MMIO_XMITSTAT_0:
		return g_bm.nxstat ? g_bm.xstat[0][0] : 0;
	case B43_MMIO_XMITSTAT_1:
		v = g_bm.nxstat ? g_bm.xstat[0][1] : 0;
		if (g_bm.nxstat) {
			g_bm.nxstat--;
			memmove(g_bm.xstat[0], g_bm.xstat[1],
				(size_t)g_bm.nxstat * sizeof(g_bm.xstat[0]));
		}
		return v;
	case B43_MMIO_REV3PLUS_TSF_LOW:
		return (u32)(jiffies * 1000);
	case B43_MMIO_REV3PLUS_TSF_HIGH:
		return (u32)((jiffies * 1000ULL) >> 32);
	}
	return size == 4 ? bm_r32(off) : g_bm.r16[off / 2];
}

static void bm_macctl(u32 old, u32 v)
{
	if (!(old & B43_MACCTL_PSM_RUN) && (v & B43_MACCTL_PSM_RUN) &&
	    !(v & B43_MACCTL_PSM_JMP0)) {
		/* the microcode starts: its revision, its handshake */
		g_bm.ucode_running = true;
		shm16_set(B43_SHM_SH_UCODEREV, 784);
		/* the key table: a word address (byte 0x800, behind the
		 * TKIP and key index blocks) */
		shm16_set(B43_SHM_SH_KTP, 0x400);
		shm16_set(B43_SHM_SH_UCODEPATCH, 1);
		shm16_set(B43_SHM_SH_UCODEDATE, 0x1234);
		shm16_set(B43_SHM_SH_UCODETIME, 0x5678);
		g_bm.gen_reason = B43_IRQ_MAC_SUSPENDED;
	}
	if (!(v & B43_MACCTL_PSM_RUN))
		g_bm.ucode_running = false;
	/* a suspend request is acknowledged */
	if ((old & B43_MACCTL_ENABLED) && !(v & B43_MACCTL_ENABLED))
		g_bm.gen_reason |= B43_IRQ_MAC_SUSPENDED;
}

static void bm_write(u16 off, u32 v, int size)
{
	if (off == B43_MMIO_SHM_CONTROL && size == 4) {
		g_bm.shm_ctl = v;
		return;
	}
	if (off == B43_MMIO_SHM_DATA || off == B43_MMIO_SHM_DATA_UNALIGNED) {
		u32 rt = (g_bm.shm_ctl >> 16) & 0xff, o = g_bm.shm_ctl & 0xffff;
		u32 *w;

		if (rt >= 5)
			return;
		w = &g_bm.shm[rt][o % BM_SHM];
		if (cs_trace && rt == B43_SHM_SHARED && o == 0x17) {
			kprintf("  [b43] HOSTF write %u bytes at 0x%x: 0x%x (word 0x%x)\n",
				size, off, v, *w);
		}
		if (size == 4) {
			*w = v;
			if ((g_bm.shm_ctl >> 16) & B43_SHM_AUTOINC_W)
				g_bm.shm_ctl = (g_bm.shm_ctl & 0xffff0000) |
					       ((o + 1) & 0xffff);
		} else if (off == B43_MMIO_SHM_DATA) {
			*w = (*w & 0xffff0000) | (u16)v;
		} else {
			*w = (*w & 0xffff) | v << 16;
		}
		return;
	}
	switch (off) {
	case B43_MMIO_PHY_CONTROL:
		g_bm.phy_addr = (u16)v;
		return;
	case B43_MMIO_PHY_DATA:
		g_bm.phy[g_bm.phy_addr & 0x1fff] = (u16)v;
		return;
	case B43_MMIO_RADIO24_CONTROL:
		g_bm.radio_addr = (u16)v;
		return;
	case B43_MMIO_RADIO24_DATA:
		g_bm.radio[g_bm.radio_addr & 0xfff] = (u16)v;
		return;
	case B43_MMIO_RADIO_CONTROL:
		g_bm.radio_addr = (u16)v;
		return;
	case B43_MMIO_RADIO_DATA_LOW:
		g_bm.radio[g_bm.radio_addr] = (u16)v;
		return;
	case B43_MMIO_RAM_DATA:
		g_bm.ram[(bm_r32(B43_MMIO_RAM_CONTROL) / 4) % 0x1000] = v;
		return;
	case B43_MMIO_MACFILTER_CONTROL:
		/* entry in the low bits, 0x20 the write flag */
		g_bm.mf_idx = (v & 0x1f) * 3;
		return;
	case B43_MMIO_MACFILTER_DATA:
		g_bm.mf[g_bm.mf_idx++ % ARRAY_SIZE(g_bm.mf)] = (u16)v;
		return;
	case B43_MMIO_GEN_IRQ_REASON:
		g_bm.gen_reason &= ~v;
		return;
	case B43_MMIO_DMA0_REASON:
	case B43_MMIO_DMA0_REASON + 8:
	case B43_MMIO_DMA0_REASON + 16:
	case B43_MMIO_DMA0_REASON + 24:
	case B43_MMIO_DMA0_REASON + 32:
	case B43_MMIO_DMA0_REASON + 40:
		g_bm.dma_reason[(off - B43_MMIO_DMA0_REASON) / 8] &= ~v;
		return;
	case B43_MMIO_MACCTL:
		if (size == 4) {
			u32 old = bm_r32(off);

			bm_w32raw(off, v);
			bm_macctl(old, v);
			return;
		}
		break;
	}
	if (off >= B43_MMIO_DMA64_BASE0 && off < B43_MMIO_DMA64_BASE0 + 6 * 0x40 &&
	    (off & 0x3f) == B43_DMA64_TXINDEX && size == 4) {
		bm_w32raw(off, v);
		bm_tx_run((off - B43_MMIO_DMA64_BASE0) / 0x40, v);
		return;
	}
	if (size == 4)
		bm_w32raw(off, v);
	else
		g_bm.r16[off / 2] = (u16)v;
}

/* ---- the backplane's host operations ---- */

static u8 bh_read8(struct bcma_device *core, u16 off)
{
	(void)core;
	(void)off;
	return 0;
}

static u16 bh_read16(struct bcma_device *core, u16 off)
{
	u16 v;

	if (core != &g_bcore)
		return (u16)g_bm.cc[(off / 4) % 0x400];
	spin_lock_bh(&g_bm.lock);
	v = (u16)bm_read(off % BM_NREG, 2);
	spin_unlock_bh(&g_bm.lock);
	return v;
}

static u32 bh_read32(struct bcma_device *core, u16 off)
{
	u32 v;

	if (core != &g_bcore) {
		if (off == BCMA_CLKCTLST)
			return g_bm.cc[off / 4] | BCMA_CLKCTLST_HAVEHT |
			       BCMA_CLKCTLST_HAVEALP | BCMA_CLKCTLST_EXTRESST;
		return g_bm.cc[(off / 4) % 0x400];
	}
	spin_lock_bh(&g_bm.lock);
	if (off == BCMA_CLKCTLST)
		v = bm_r32(off) | BCMA_CLKCTLST_HAVEHT | BCMA_CLKCTLST_HAVEALP |
		    BCMA_CLKCTLST_EXTRESST;
	else
		v = bm_read(off % BM_NREG, 4);
	spin_unlock_bh(&g_bm.lock);
	return v;
}

static void bh_write8(struct bcma_device *core, u16 off, u8 v)
{
	(void)core;
	(void)off;
	(void)v;
}

static void bh_write16(struct bcma_device *core, u16 off, u16 v)
{
	if (core != &g_bcore) {
		g_bm.cc[(off / 4) % 0x400] = v;
		return;
	}
	spin_lock_bh(&g_bm.lock);
	bm_write(off % BM_NREG, v, 2);
	spin_unlock_bh(&g_bm.lock);
}

static void bh_write32(struct bcma_device *core, u16 off, u32 v)
{
	if (core != &g_bcore) {
		g_bm.cc[(off / 4) % 0x400] = v;
		return;
	}
	spin_lock_bh(&g_bm.lock);
	bm_write(off % BM_NREG, v, 4);
	spin_unlock_bh(&g_bm.lock);
}

static void bh_block_read(struct bcma_device *core, void *buf, size_t count,
			  u16 off, u8 width)
{
	(void)core;
	(void)off;
	(void)width;
	memset(buf, 0, count);
}

static void bh_block_write(struct bcma_device *core, const void *buf,
			   size_t count, u16 off, u8 width)
{
	(void)core;
	(void)buf;
	(void)count;
	(void)off;
	(void)width;
}

static u32 bh_aread32(struct bcma_device *core, u16 off)
{
	if (core != &g_bcore)
		return off == BCMA_RESET_ST ? 0 : 0;
	if (off == BCMA_RESET_ST)
		return 0;
	if (off == BCMA_IOST)
		return B43_BCMA_IOST_2G_PHY | B43_BCMA_IOST_5G_PHY | BCMA_IOST_DMA64;
	return g_bm.agent[(off / 4) % 0x400];
}

static void bh_awrite32(struct bcma_device *core, u16 off, u32 v)
{
	if (core == &g_bcore)
		g_bm.agent[(off / 4) % 0x400] = v;
}

static const struct bcma_host_ops g_bh_ops = {
	.read8 = bh_read8, .read16 = bh_read16, .read32 = bh_read32,
	.write8 = bh_write8, .write16 = bh_write16, .write32 = bh_write32,
	.block_read = bh_block_read, .block_write = bh_block_write,
	.aread32 = bh_aread32, .awrite32 = bh_awrite32,
};

/* ---- receive ---- */

static int bm_rx(void *ctx, const unsigned char *frame, int len,
		 const struct ieee80211_rx_status *st)
{
	const struct ieee80211_hdr *h = (const void *)frame;
	u16 fc = le16_to_cpu(h->frame_control);
	u16 b = B43_MMIO_DMA64_BASE0;
	u32 lo, hi, idx;
	struct b43_dmadesc64 *d;
	struct b43_rxhdr_fw4 *rh;
	u8 own[ETH_ALEN], bss[ETH_ALEN], *buf;
	int slot, hl, out, k = -1;
	u32 mstat = 0;

	(void)ctx;
	if (len < 24)
		return 1;
	spin_lock_bh(&g_bm.lock);
	if (!g_bm.ucode_running || !(bm_r32(B43_MMIO_MACCTL) & B43_MACCTL_ENABLED) ||
	    ieee80211_frequency_to_channel(st->freq) != bm_chan()) {
		g_bm.rx_drop_chan++;
		goto drop;
	}
	bm_mac(B43_MACFILTER_SELF, own);
	bm_mac(B43_MACFILTER_BSSID, bss);
	if (ieee80211_is_beacon(h->frame_control)) {
		if (!(bm_r32(B43_MMIO_MACCTL) & B43_MACCTL_BEACPROMISC) &&
		    !ether_addr_equal(h->addr3, bss)) {
			g_bm.rx_drop_filter++;
			goto drop;
		}
	} else if (!is_multicast_ether_addr(h->addr1) &&
		   !ether_addr_equal(h->addr1, own)) {
		g_bm.rx_drop_filter++;
		goto drop;
	}
	lo = bm_r32(b + B43_DMA64_RXRINGLO);
	hi = bm_r32(b + B43_DMA64_RXRINGHI);
	idx = (bm_r32(b + B43_DMA64_RXINDEX) & 0x1fff) / sizeof(*d);
	slot = g_bm.rx_slot;
	/* RXINDEX is where the driver resumes: the core fills up to the
	 * slot before it (the driver's overflow handling moves the index
	 * back by one to free the whole ring) */
	if (!(bm_r32(b + B43_DMA64_RXCTL) & B43_DMA64_RXENABLE) ||
	    (u32)(slot + 1) % B43_RXRING_SLOTS == idx % B43_RXRING_SLOTS) {
		g_bm.rx_noroom++; /* no descriptor for the device */
		goto drop;
	}
	d = bm_dma_va(lo & ~0x1fffu, hi);
	buf = bm_dma_va(le32_to_cpu(d[slot].address_low),
			le32_to_cpu(d[slot].address_high));
	if ((int)(le32_to_cpu(d[slot].control1) & B43_DMA64_DCTL1_BYTECNT) <
	    B43_DMA0_RX_FW598_FO + 6 + len + 8 + 8 + 4) {
		bm_err("RX buffer too small for a frame of %d", len);
		goto drop;
	}
	rh = (void *)buf;
	memset(buf, 0, B43_DMA0_RX_FW598_FO);
	hl = ieee80211_hdrlen(h->frame_control);
	out = B43_DMA0_RX_FW598_FO;
	/* the PLCP header the core hands up before the frame: 1 Mb/s CCK
	 * in 2.4 GHz, 6 Mb/s OFDM in 5 GHz */
	memset(buf + out, 0, sizeof(struct b43_plcp_hdr6));
	buf[out] = st->freq < 5000 ? 0x0A : 0x0B;
	out += sizeof(struct b43_plcp_hdr6);
	memcpy(buf + out, frame, (size_t)hl);
	out += hl;
	if ((fc & IEEE80211_FCTL_PROTECTED) &&
	    !(st->flag & RX_FLAG_DECRYPTED)) {
		/* real ciphertext on the air (a key the driver left to
		 * software): not decrypted, the frame goes up as it came */
		memcpy(buf + out, frame + hl, (size_t)(len - hl));
		out += len - hl;
	} else if (fc & IEEE80211_FCTL_PROTECTED) {
		bool group = is_multicast_ether_addr(h->addr1);
		u64 pn;

		k = group ? 1 : bm_key_of(h->addr2);
		if (k >= 0 && bm_key_alg(k) == 0)
			k = -1;
		pn = ++g_bm.pn[k >= 0 && k < 8 ? k : 7];
		buf[out++] = (u8)pn;
		buf[out++] = (u8)(pn >> 8);
		buf[out++] = 0;
		buf[out++] = (u8)(0x20 | (group ? 1 : 0) << 6);
		buf[out++] = (u8)(pn >> 16);
		buf[out++] = (u8)(pn >> 24);
		buf[out++] = (u8)(pn >> 32);
		buf[out++] = (u8)(pn >> 40);
		memcpy(buf + out, frame + hl, (size_t)(len - hl));
		out += len - hl;
		memset(buf + out, 0, 8);
		out += 8;
		if (k >= 0)
			mstat |= B43_RX_MAC_DEC | (u32)k << B43_RX_MAC_KEYIDX_SHIFT;
	} else {
		memcpy(buf + out, frame + hl, (size_t)(len - hl));
		out += len - hl;
	}
	{
		int f0 = B43_DMA0_RX_FW598_FO + (int)sizeof(struct b43_plcp_hdr6);

		put_unaligned_le32(~crc32_le(~0U, buf + f0, (size_t)(out - f0)),
				   buf + out);
	}
	out += 4;
	rh->frame_len = cpu_to_le16((u16)(out - B43_DMA0_RX_FW598_FO));
	rh->phy_status0 = cpu_to_le16(st->freq < 5000 ? 0 : B43_RX_PHYST0_OFDM);
	rh->phy_ht_power0 = -40;
	rh->phy_ht_power1 = -40;
	rh->phy_ht_power2 = -40;
	if (g_bp->phy_type == B43_PHYTYPE_N) {
		rh->power0 = -40;
		rh->power1 = -40;
	}
	rh->format_598.mac_status = cpu_to_le32(mstat);
	rh->format_598.channel = cpu_to_le16((u16)(bm_chan() << B43_RX_CHAN_ID_SHIFT |
						    (st->freq < 5000 ? 0 : B43_RX_CHAN_5GHZ) |
						    g_bp->phy_type));
	g_bm.rx_slot = (slot + 1) % B43_RXRING_SLOTS;
	bm_w32raw(b + B43_DMA64_RXSTATUS,
		  ((u32)g_bm.rx_slot * (u32)sizeof(*d)) & 0x1fff);
	g_bm.dma_reason[0] |= B43_DMAIRQ_RX_DONE;
	g_bm.gen_reason |= B43_IRQ_DMA;
	g_bm.rx_frames++;
	if (cs_trace)
		kprintf("  [b43] RX of fc 0x%x into slot %d\n", fc, slot);
	spin_unlock_bh(&g_bm.lock);
	return 1;
drop:
	if (cs_trace)
		kprintf("  [b43] RX of fc 0x%x dropped (chan %d/%d filter %d no descriptor %d; slot %d index %u)\n",
			fc, g_bm.rx_drop_chan, ieee80211_frequency_to_channel(st->freq),
			g_bm.rx_drop_filter, g_bm.rx_noroom, g_bm.rx_slot,
			(bm_r32(B43_MMIO_DMA64_BASE0 + B43_DMA64_RXINDEX) & 0x1fff) / 16);
	g_bm.rx_dropped++;
	spin_unlock_bh(&g_bm.lock);
	return 1;
}

static struct b43_wldev *bm_wldev(void)
{
	/* (the core's driver data is the device: b43_bus_set_wldev) */
	return bcma_get_drvdata(&g_bcore);
}

static void bm_pump(void *ctx)
{
	struct b43_wldev *dev = bm_wldev();
	bool irq;

	(void)ctx;
	if (!dev)
		return;
	spin_lock_bh(&g_bm.lock);
	irq = g_bm.gen_reason & bm_r32(B43_MMIO_GEN_IRQ_MASK);
	spin_unlock_bh(&g_bm.lock);
	if (irq && b43_interrupt_handler(0, dev) == IRQ_WAKE_THREAD)
		b43_interrupt_thread_handler(0, dev);
}

static int bm_errors(void *ctx)
{
	(void)ctx;
	return g_bm.errors;
}

/* ---- the test ---- */

static struct cs_dev g_bcs;
static int g_bassoc;
static const struct cs_ap *g_bap = &cs_ap24; /* the AP connected to */

static void bm_check_assoc(void *ctx)
{
	const struct cs_ap *ap = g_bap;
	u8 bss[ETH_ALEN], tbss[ETH_ALEN];
	u16 vo = (u16)B43_QOS_PARAMS(3), be = (u16)B43_QOS_PARAMS(1);

	(void)ctx;
	bm_mac(B43_MACFILTER_BSSID, bss);
	T_ASSERT(ether_addr_equal(bss, ap->addr));
	for (int i = 0; i < ETH_ALEN; i++)
		tbss[i] = (u8)(g_bm.ram[(0x20 + ETH_ALEN + i) / 4] >>
			       (8 * ((ETH_ALEN + i) % 4)));
	T_ASSERT(ether_addr_equal(tbss, ap->addr));
	if (!bm_wldev()->qos_enabled) {
		/* one hardware queue (BCM4331): no EDCF in the microcode */
		T_EQ(shm16(B43_SHM_SH_HOSTF1) & B43_HF_EDCF, 0);
		g_bassoc++;
		return;
	}
	if (!(shm16(B43_SHM_SH_HOSTF1) & B43_HF_EDCF))
		kprintf("  %s: host flags 0x%04x 0x%04x 0x%04x, IFSCTL 0x%x\n",
			g_bp->name, shm16(B43_SHM_SH_HOSTF1),
			shm16(B43_SHM_SH_HOSTF2), shm16(B43_SHM_SH_HOSTF3),
			g_bm.r16[B43_MMIO_IFSCTL / 2]);
	T_ASSERT(shm16(B43_SHM_SH_HOSTF1) & B43_HF_EDCF);
	T_EQ(shm16(vo + 2 * B43_QOSPARAM_CWMIN), 3);
	T_EQ(shm16(vo + 2 * B43_QOSPARAM_CWMAX), 7);
	T_EQ(shm16(vo + 2 * B43_QOSPARAM_AIFS), 2);
	T_EQ(shm16(be + 2 * B43_QOSPARAM_CWMIN), 15);
	T_EQ(shm16(be + 2 * B43_QOSPARAM_CWMAX), 1023);
	T_EQ(shm16(be + 2 * B43_QOSPARAM_AIFS), 3);
	g_bassoc++;
}

static void bm_fw(void)
{
	static u8 code[64], file[256];
	struct b43_iv iv[1];
	size_t n;

	lgt_fill(code, sizeof(code));
	n = mk_fw(file, B43_FW_TYPE_UCODE, code, sizeof(code), sizeof(code));
	lgt_fw_set(g_bp->ucode, file, n);
	iv[0].offset_size = cpu_to_be16(0x0100);
	iv[0].data.d16 = cpu_to_be16(0x1234);
	/* a 16-bit entry is 4 bytes of the file (the struct is 6) */
	n = mk_fw(file, B43_FW_TYPE_IV, iv, 4, 1);
	lgt_fw_set(g_bp->iv, file, n);
	lgt_fw_set(g_bp->bsiv, file, n);
}

static void bm_bringup(void)
{
	struct b43_wldev *dev;
	struct b43_wl *wl;
	int ret, spins = 0;

	spin_lock_init(&g_bm.lock);
	bring_buses();
	bm_fw();
	device_initialize(&g_bdev_dma);
	dev_set_name(&g_bdev_dma, "%s", g_bp->name);
	T_EQ(dma_set_mask_and_coherent(&g_bdev_dma, DMA_BIT_MASK(32)), 0);
	g_bbus.hosttype = BCMA_HOSTTYPE_SOC;
	g_bbus.ops = &g_bh_ops;
	g_bbus.chipinfo.id = g_bp->chip_id;
	g_bbus.chipinfo.rev = g_bp->chip_rev;
	g_bbus.boardinfo.vendor = 0x14e4;
	INIT_LIST_HEAD(&g_bbus.cores);
	memcpy(g_bbus.sprom.et1mac, g_mac, ETH_ALEN);
	g_bbus.sprom.boardflags_lo = 0;
	g_bbus.sprom.dev_id = g_bp->dev_id;
	g_bcc.bus = &g_bbus;
	g_bcc.id.id = BCMA_CORE_CHIPCOMMON;
	g_bbus.drv_cc.core = &g_bcc;
	g_bbus.drv_cc.pmu.core = &g_bcc; /* no separate PMU core */
	g_bcore.bus = &g_bbus;
	g_bcore.id.manuf = BCMA_MANUF_BCM;
	g_bcore.id.id = BCMA_CORE_80211;
	g_bcore.id.rev = g_bp->core_rev;
	g_bcore.dma_dev = &g_bdev_dma;
	device_initialize(&g_bcore.dev);
	dev_set_name(&g_bcore.dev, "bcma0:1");
	ret = b43_bcma_probe(&g_bcore);
	if (ret)
		kprintf("  b43_bcma_probe: %d\n", ret);
	T_EQ(ret, 0);
	dev = bm_wldev();
	T_ASSERT(dev);
	wl = dev->wl;
	while (!wl->hw_registered && spins++ < 20000) {
		firmware_flush_async();
		h_usleep(500);
	}
	T_ASSERT(wl->hw_registered);
	T_EQ(dev->phy.type, g_bp->phy_type);
	T_EQ(dev->phy.rev, g_bp->phy_rev);
	T_EQ(dev->phy.radio_ver, g_bp->radio_id);
	T_EQ(dev->phy.radio_rev, g_bp->radio_rev);
	/* four EDCA queues except on the BCM4331 */
	T_EQ(wl->hw->queues, g_bp->chip_id == 0x4331 ? 1 : 4);
	g_bcs.name = g_bp->name;
	g_bcs.hw = wl->hw;
	g_bcs.ndev = lgt_first_netdev(wl->hw);
	T_ASSERT(g_bcs.ndev);
	g_bcs.pump = bm_pump;
	g_bcs.rx = bm_rx;
	g_bcs.fw_errors = bm_errors;
	g_bcs.connected = bm_check_assoc;
	cs_attach(&g_bcs);
	T_EQ(g_bm.errors, 0);
	T_ASSERT(g_bm.ucode_running);
	kprintf("  %s: up (microcode %u), channel %u\n", g_bp->name, dev->fw.rev,
		bm_chan());
}

/* conn_sim's tx_hold: the driver's transmit work kept from running (a
 * work item ahead of it on the ordered hardware workqueue waits until
 * the hold ends) */
static struct work_struct g_bhold;
static struct completion g_bhold_in, g_bhold_go;

static void bm_hold_fn(struct work_struct *w)
{
	(void)w;
	complete(&g_bhold_in);
	wait_for_completion(&g_bhold_go);
}

static void bm_tx_hold(void *ctx, bool hold)
{
	struct b43_wl *wl = bm_wldev()->wl;

	(void)ctx;
	if (hold) {
		init_completion(&g_bhold_in);
		init_completion(&g_bhold_go);
		INIT_WORK(&g_bhold, bm_hold_fn);
		ieee80211_queue_work(wl->hw, &g_bhold);
		wait_for_completion(&g_bhold_in);
	} else {
		/* the held work runs now, before this returns */
		complete(&g_bhold_go);
		flush_workqueue(hw_to_local(wl->hw)->workqueue);
	}
}

static void bm_part_connect(const struct bm_part *part)
{
	int d0, k0;

	g_bp = part;
	memset(&g_bm, 0, sizeof(g_bm));
	bm_bringup();
	d0 = g_bm.tx_data_ap;
	k0 = g_bm.tx_data_ap_key;
	g_bassoc = 0;
	/* a scan first: what the radio heard */
	T_EQ(cs_scan(), 0);
	kprintf("  %s: scan: %d frames received (dropped: %d off channel, %d filtered, %d no descriptor), AP heard %d times, channel %u, MACCTL 0x%x\n",
		g_bp->name, g_bm.rx_frames, g_bm.rx_drop_chan,
		g_bm.rx_drop_filter, g_bm.rx_noroom, cs_ap24.probes, bm_chan(),
		bm_r32(B43_MMIO_MACCTL));
	cs_connection(&cs_ap24);
	T_EQ(g_bm.errors, 0);
	T_EQ(g_bassoc, 1);
	kprintf("  %s: %d frames sent, %d received, %d dropped; %d data frames to the AP (%d with a device key)\n",
		g_bp->name, g_bm.tx_frames, g_bm.rx_frames, g_bm.rx_dropped,
		g_bm.tx_data_ap - d0, g_bm.tx_data_ap_key - k0);
	T_ASSERT(g_bm.tx_data_ap - d0 > 0);
	T_ASSERT(g_bm.tx_data_ap_key - k0 > 0);
	/* and again: the state left behind by the disconnection; then
	 * WPA3-Personal (the driver offers management frame protection) */
	cs_connection(&cs_ap24);
	T_EQ(g_bassoc, 2);
	T_ASSERT(cs_can_sae());
	/* the protected deauthentication still queued (the transmit work
	 * held) when the keys go */
	g_bcs.tx_hold = bm_tx_hold;
	cs_connection_sae(&cs_ap24);
	g_bcs.tx_hold = NULL;
	T_EQ(g_bassoc, 3);
	/* no A-MPDU transmission in the driver: no ADDBA ever */
	T_EQ(cs_addba_requests(), 0);
	T_EQ(g_bm.errors, 0);
	/* 5 GHz: the N-PHY (the driver keeps the HT-PHY in 2.4 GHz) */
	if (g_bp->phy_type == B43_PHYTYPE_N) {
		T_ASSERT(cs_can_use(&cs_ap5));
		g_bap = &cs_ap5;
		cs_connection(&cs_ap5);
		g_bap = &cs_ap24;
		T_EQ(g_bassoc, 4);
		T_EQ(g_bm.errors, 0);
	} else {
		T_ASSERT(!cs_can_use(&cs_ap5));
	}
	/* the removal: off the air, the hardware unregistered */
	cs_detach();
	b43_bcma_remove(&g_bcore);
	T_ASSERT(!g_bm.ucode_running);
	T_EQ(g_bm.errors, 0);
	memset(&g_bcore, 0, sizeof(g_bcore));
	memset(&g_bcc, 0, sizeof(g_bcc));
	memset(&g_bbus, 0, sizeof(g_bbus));
	memset(&g_bdev_dma, 0, sizeof(g_bdev_dma));
}

void b43t_connect(void)
{
	for (size_t i = 0; i < ARRAY_SIZE(bm_parts); i++)
		bm_part_connect(&bm_parts[i]);
}

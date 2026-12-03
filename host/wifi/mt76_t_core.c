/* Host test of the MediaTek drivers: the common core's side (host/
 * test-wifi.sh mt76) -- a fake register bus, a fake MCU speaking the
 * connac framing, the connac2 firmware loaders, and the DMA rings with a
 * hostile device.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "mt76.h"
#include "dma.h"
#include "mt76_connac_mcu.h"
#include "mt76_connac2_mac.h"
#include "mt76_test.h"
#include "hnet.h"
#include "conn_sim.h"

/* ===========================================================================
 * The fake register bus
 * ======================================================================== */

#define REGS 8192
static u32 g_reg_addr[REGS];
static u32 g_reg_val[REGS];
static u8 g_reg_used[REGS];
static DEFINE_SPINLOCK(g_reg_lock);
unsigned int (*mt76t_rr_hook)(unsigned int addr, unsigned int val);
void (*mt76t_copy_hook)(unsigned int offset, const void *data, int len);
unsigned long long mt76t_copy_bytes;
int mt76t_copy_oob;

static unsigned int reg_slot(u32 addr)
{
	unsigned int h = (addr * 2654435761u) >> 19;

	while (g_reg_used[h % REGS] && g_reg_addr[h % REGS] != addr)
		h++;
	return h % REGS;
}

void mt76t_reg_reset(void)
{
	unsigned long flags;

	spin_lock_irqsave(&g_reg_lock, flags);
	memset(g_reg_used, 0, sizeof(g_reg_used));
	spin_unlock_irqrestore(&g_reg_lock, flags);
	mt76t_rr_hook = NULL;
	mt76t_copy_bytes = 0;
	mt76t_copy_oob = 0;
}

void mt76t_reg_poke(unsigned int addr, unsigned int val)
{
	unsigned long flags;
	unsigned int s;

	spin_lock_irqsave(&g_reg_lock, flags);
	s = reg_slot(addr);
	g_reg_used[s] = 1;
	g_reg_addr[s] = addr;
	g_reg_val[s] = val;
	spin_unlock_irqrestore(&g_reg_lock, flags);
}

unsigned int mt76t_reg_peek(unsigned int addr)
{
	unsigned long flags;
	unsigned int s, v;

	spin_lock_irqsave(&g_reg_lock, flags);
	s = reg_slot(addr);
	v = g_reg_used[s] ? g_reg_val[s] : 0;
	spin_unlock_irqrestore(&g_reg_lock, flags);
	return v;
}

static u32 fb_rr(struct mt76_dev *dev, u32 offset)
{
	unsigned long flags;
	unsigned int s;
	u32 v;

	spin_lock_irqsave(&g_reg_lock, flags);
	s = reg_slot(offset);
	v = g_reg_used[s] ? g_reg_val[s] : 0;
	spin_unlock_irqrestore(&g_reg_lock, flags);
	return mt76t_rr_hook ? mt76t_rr_hook(offset, v) : v;
}

static void fb_wr(struct mt76_dev *dev, u32 offset, u32 val)
{
	mt76t_reg_poke(offset, val);
}

static u32 fb_rmw(struct mt76_dev *dev, u32 offset, u32 mask, u32 val)
{
	u32 v = (fb_rr(dev, offset) & ~mask) | val;

	fb_wr(dev, offset, v);
	return v;
}

/* Block copies into the device's memory windows (firmware images of
 * the mt76x0/x2 chips): counted, checked against BAR0's 1 MB. */
static void fb_write_copy(struct mt76_dev *dev, u32 offset, const void *data,
			  int len)
{
	volatile u8 sink = 0;
	const u8 *p = data;

	if (len < 0 || offset > 0x100000 || (u32)len > 0x100000 - offset) {
		mt76t_copy_oob++;
		return;
	}
	/* read every byte (ASan sees an over-read of the image) */
	for (int i = 0; i < len; i++)
		sink ^= p[i];
	(void)sink;
	mt76t_copy_bytes += (unsigned long long)len;
	if (mt76t_copy_hook)
		mt76t_copy_hook(offset, data, len);
}

static void fb_read_copy(struct mt76_dev *dev, u32 offset, void *data, int len)
{
	if (len > 0)
		memset(data, 0, (size_t)len);
}

static int fb_wr_rp(struct mt76_dev *dev, u32 base,
		    const struct mt76_reg_pair *rp, int len)
{
	for (int i = 0; i < len; i++)
		fb_wr(dev, base + rp[i].reg, rp[i].value);
	return 0;
}

static int fb_rd_rp(struct mt76_dev *dev, u32 base, struct mt76_reg_pair *rp,
		    int len)
{
	for (int i = 0; i < len; i++)
		rp[i].value = fb_rr(dev, base + rp[i].reg);
	return 0;
}

static const struct mt76_bus_ops g_fake_bus = {
	.rr = fb_rr,
	.wr = fb_wr,
	.rmw = fb_rmw,
	.write_copy = fb_write_copy,
	.read_copy = fb_read_copy,
	.wr_rp = fb_wr_rp,
	.rd_rp = fb_rd_rp,
	.type = MT76_BUS_MMIO,
};

void mt76t_bus_attach(struct mt76_dev *dev)
{
	dev->bus = &g_fake_bus;
}

/* ===========================================================================
 * The fake MCU
 * ======================================================================== */

struct mt76t_mcu_stats mt76t_mcu;
void (*mt76t_answer)(struct mt76_dev *dev, int cmd, const unsigned char *req,
		     int req_len, unsigned char *payload, int *len);
void (*mt76t_deliver)(struct mt76_dev *dev, struct sk_buff *skb);
int mt76t_mcu_mute;
int mt76t_patch_is_dl;
int mt76t_check_sec(const void *tlv, int tl, unsigned char ccmp[16],
		    bool *has_ccmp, char *why, int why_len)
{
	const struct sta_rec_sec *sec = tlv;
	const struct sec_key *k0 = &sec->key[0], *k1 = &sec->key[1];
	int n = sec->n_cipher;

	if (tl < (int)offsetof(struct sta_rec_sec, key) ||
	    n < 1 || n > 2 ||
	    tl < (int)(offsetof(struct sta_rec_sec, key) + n * sizeof(*k0))) {
		snprintf(why, (size_t)why_len, "key element of %d ciphers in %d bytes",
			 n, tl);
		return -1;
	}
	if (n == 1) {
		if (!k0->key_len || k0->key_len > sizeof(k0->key) ||
		    k0->cipher_id == MCU_CIPHER_NONE) {
			snprintf(why, (size_t)why_len, "key cipher %u length %u",
				 k0->cipher_id, k0->key_len);
			return -1;
		}
		if (k0->cipher_id == MCU_CIPHER_AES_CCMP && k0->key_len == 16) {
			memcpy(ccmp, k0->key, 16);
			*has_ccmp = true;
		}
		return 0;
	}
	if (k1->cipher_id != MCU_CIPHER_BIP_CMAC_128 || k1->key_len != 16) {
		snprintf(why, (size_t)why_len, "second key cipher %u length %u, not BIP",
			 k1->cipher_id, k1->key_len);
		return -1;
	}
	if (k0->cipher_id != MCU_CIPHER_AES_CCMP || k0->key_len != 16 ||
	    !*has_ccmp || memcmp(k0->key, ccmp, 16)) {
		snprintf(why, (size_t)why_len,
			 "integrity key without the station's CCMP key (cipher %u, %s)",
			 k0->cipher_id, *has_ccmp ? "a different key" : "none installed");
		return -1;
	}
	return 1;
}

void (*mt76t_cmd_hook)(struct mt76_dev *dev, int cmd, const unsigned char *req,
		       int req_len);
int mt76t_rxd_len = 36;
int (*mt76t_fill)(struct mt76_dev *dev, struct sk_buff *skb, int cmd,
		  int *wait_seq) = mt76_connac2_mcu_fill_message;
static long long g_dl_left; /* bytes the last download request announced */
static bool g_dl_open;

void mt76t_mcu_reset_stats(void)
{
	memset(&mt76t_mcu, 0, sizeof(mt76t_mcu));
	g_dl_left = 0;
	g_dl_open = false;
}

struct sk_buff *mt76t_rx_buffer(const void *data, int len)
{
	u8 *buf = kmalloc(2048, GFP_KERNEL);
	struct sk_buff *skb;

	T_ASSERT(buf);
	T_ASSERT(len >= 0 && len <= 2048);
	/* what the DMA ring hands on: a 2 KB buffer (the rest holds stale
	 * bytes) built into an skb, a frame of at most
	 * SKB_WITH_OVERHEAD(2048) bytes */
	if (len > (int)SKB_WITH_OVERHEAD(2048))
		len = (int)SKB_WITH_OVERHEAD(2048);
	memset(buf, 0xa5, 2048);
	if (len)
		memcpy(buf, data, (size_t)len);
	skb = napi_build_skb(buf, 2048);
	T_ASSERT(skb);
	__skb_put(skb, (u32)len);
	return skb;
}

static void dl_close(void)
{
	if (g_dl_open && g_dl_left != 0)
		mt76t_mcu.dl_mismatch++;
	g_dl_open = false;
	g_dl_left = 0;
}

static int fake_mcu_send(struct mt76_dev *dev, struct sk_buff *skb, int cmd,
			 int *wait_seq)
{
	int hdr = 0, ret, req_len;
	const u8 *req;
	u8 buf[2048];
	int rl = mt76t_rxd_len;
	int plen = 16;

	mt76t_mcu.cmds++;
	mt76t_mcu.last_cmd = (unsigned int)cmd;
	ret = mt76t_fill(dev, skb, cmd, wait_seq);
	if (ret) {
		dev_kfree_skb(skb);
		return ret;
	}
	/* no 20 s waits in the harness */
	dev->mcu.timeout = HZ;
	if (cmd != MCU_CMD(FW_SCATTER)) {
		hdr = (cmd & __MCU_CMD_FIELD_UNI) ?
			      sizeof(struct mt76_connac2_mcu_uni_txd) :
			      sizeof(struct mt76_connac2_mcu_txd);
		if (skb->len < (u32)hdr) {
			mt76t_mcu.bad_frames++;
			dev_kfree_skb(skb);
			return -EINVAL;
		}
		/* the length field covers what follows the hardware txd */
		if (le16_to_cpu(((struct mt76_connac2_mcu_txd *)skb->data)->len) !=
		    skb->len - 32)
			mt76t_mcu.bad_frames++;
	}
	req = skb->data + hdr;
	req_len = (int)skb->len - hdr;

	if (cmd == MCU_CMD(FW_SCATTER)) {
		mt76t_mcu.scatter_chunks++;
		mt76t_mcu.scatter_bytes += (unsigned long long)req_len;
		if (req_len > 4096)
			mt76t_mcu.bad_frames++;
		g_dl_left -= req_len;
	} else if (cmd == MCU_CMD(TARGET_ADDRESS_LEN_REQ) ||
		   cmd == MCU_CMD(PATCH_START_REQ)) {
		dl_close();
		if (req_len >= 12) {
			u32 len = get_unaligned_le32(req + 4);

			mt76t_mcu.dl_requests++;
			mt76t_mcu.dl_announced += len;
			/* lengths beyond INT_MAX are sent as nothing */
			g_dl_left = len > 0x7fffffff ? 0 : len;
			g_dl_open = true;
		}
	} else if (cmd == MCU_CMD(FW_START_REQ)) {
		dl_close();
		mt76t_mcu.fw_start++;
	} else if (cmd == MCU_CMD(PATCH_FINISH_REQ)) {
		dl_close();
		mt76t_mcu.patch_finish++;
	} else if (cmd == MCU_CMD(PATCH_SEM_CONTROL) && req_len >= 4) {
		if (get_unaligned_le32(req) == PATCH_SEM_GET)
			mt76t_mcu.sem_get++;
		else
			mt76t_mcu.sem_rel++;
	} else if (cmd == MCU_CE_CMD(START_HW_SCAN)) {
		mt76t_mcu.scan_req++;
	}

	/* the firmware model of a connection test validates the command
	 * (and may raise events) */
	if (mt76t_cmd_hook && cmd != MCU_CMD(FW_SCATTER))
		mt76t_cmd_hook(dev, cmd, req, req_len);

	if (!wait_seq || mt76t_mcu_mute) {
		dev_kfree_skb(skb);
		return 0;
	}

	/* the response event: rxd words, len, pkt type, then eid, seq,
	 * option, rsv, ext_eid, rsv[2], s2d (the last 8 header bytes) */
	memset(buf, 0, sizeof(buf));
	put_unaligned_le32(FIELD_PREP(MT_RXD0_PKT_TYPE, PKT_TYPE_RX_EVENT),
			   buf);
	buf[rl - 8] = 0x01; /* eid */
	buf[rl - 7] = (u8)*wait_seq;
	if (cmd == MCU_CMD(PATCH_SEM_CONTROL) && req_len >= 4) {
		/* the status byte (read 4 bytes before the payload) */
		buf[rl - 4] = get_unaligned_le32(req) != PATCH_SEM_GET ?
				      PATCH_REL_SEM_SUCCESS :
			      mt76t_patch_is_dl ? PATCH_IS_DL :
						  PATCH_NOT_DL_SEM_SUCCESS;
	} else if (cmd & __MCU_CMD_FIELD_UNI) {
		/* uni event: cid, status 0 */
		buf[rl] = (u8)FIELD_GET(__MCU_CMD_FIELD_ID, cmd);
	}
	if (mt76t_answer)
		mt76t_answer(dev, cmd, req, req_len, buf + rl, &plen);
	if (plen < 0)
		plen = 0;
	if (plen > (int)sizeof(buf) - rl)
		plen = (int)sizeof(buf) - rl;
	put_unaligned_le16((u16)(rl + plen - (rl - 12)), buf + rl - 12);
	dev_kfree_skb(skb);
	skb = mt76t_rx_buffer(buf, rl + plen);
	if (mt76t_deliver)
		mt76t_deliver(dev, skb);
	else
		mt76_mcu_rx_event(dev, skb);
	return 0;
}

void mt76t_mcu_attach(struct mt76_dev *dev,
		      int (*parse)(struct mt76_dev *dev, int cmd,
				   struct sk_buff *skb, int seq))
{
	/* (one set per device: two chips' units may have devices at once,
	 * each with its own response parser) */
	struct mt76_mcu_ops *ops = devm_kzalloc(dev->dev, sizeof(*ops),
						GFP_KERNEL);

	T_ASSERT(ops);
	ops->headroom = sizeof(struct mt76_connac2_mcu_txd);
	ops->mcu_skb_send_msg = fake_mcu_send;
	ops->mcu_parse_response = parse;
	dev->mcu_ops = ops;
	dev->mcu.timeout = HZ;
}

/* ===========================================================================
 * The connac2 loaders
 * ======================================================================== */

int mt76t_connac2_load(struct mt76_dev *dev, const char *patch,
		       const char *ram, const char *ram_wa)
{
	int ret = 0;

	if (patch) {
		ret = mt76_connac2_load_patch(dev, patch);
		if (ret)
			return ret;
	}
	if (ram)
		ret = mt76_connac2_load_ram(dev, ram, ram_wa);
	return ret;
}

/* A device without a chip driver behind it (for the loaders and the
 * rings): the core's operations, the fake bus. */
static const struct ieee80211_ops g_dt_ops;
static const struct mt76_driver_ops g_dt_drv;

/* Queues of a device without rings: commands and frames are dropped
 * (the fake MCU sees the commands before they get here). */
static int fq_tx_raw(struct mt76_dev *dev, struct mt76_queue *q,
		     struct sk_buff *skb, u32 tx_info)
{
	dev_kfree_skb(skb);
	return 0;
}

static int fq_tx(struct mt76_phy *phy, struct mt76_queue *q,
		 enum mt76_txq_id qid, struct sk_buff *skb,
		 struct mt76_wcid *wcid, struct ieee80211_sta *sta)
{
	ieee80211_free_txskb(phy->hw, skb);
	return 0;
}

static void fq_kick(struct mt76_dev *dev, struct mt76_queue *q)
{
}

static void fq_tx_cleanup(struct mt76_dev *dev, struct mt76_queue *q,
			  bool flush)
{
}

/* Empty TX/MCU queues for a device without rings (paths that look at
 * a queue's state find one). */
void mt76t_fake_queues(struct mt76_dev *dev)
{
	struct mt76_queue *q = devm_kcalloc(dev->dev, __MT_TXQ_MAX +
					    __MT_MCUQ_MAX, sizeof(*q),
					    GFP_KERNEL);
	int i;

	T_ASSERT(q);
	for (i = 0; i < __MT_TXQ_MAX + __MT_MCUQ_MAX; i++) {
		spin_lock_init(&q[i].lock);
		spin_lock_init(&q[i].cleanup_lock);
		/* room for frames: they are dropped at once, nothing is
		 * ever queued, the queue never fills */
		q[i].ndesc = 256;
		q[i].entry = devm_kcalloc(dev->dev, q[i].ndesc,
					  sizeof(*q[i].entry), GFP_KERNEL);
		T_ASSERT(q[i].entry);
	}
	for (i = 0; i < __MT_TXQ_MAX; i++)
		dev->phy.q_tx[i] = &q[i];
	for (i = 0; i < __MT_MCUQ_MAX; i++)
		dev->q_mcu[i] = &q[__MT_TXQ_MAX + i];
}

const struct mt76_queue_ops mt76t_fake_qops = {
	.tx_queue_skb_raw = fq_tx_raw,
	.tx_queue_skb = fq_tx,
	.tx_cleanup = fq_tx_cleanup,
	.kick = fq_kick,
};

struct mt76_dev *mt76t_bare_dev(unsigned int size, unsigned int rev)
{
	struct device *pdev = kzalloc(sizeof(*pdev), GFP_KERNEL);
	struct mt76_dev *dev;

	T_ASSERT(pdev);
	device_initialize(pdev);
	dev_set_name(pdev, "mt76bare");
	pdev->coherent_dma_mask = DMA_BIT_MASK(32);
	dev = mt76_alloc_device(pdev, size, &g_dt_ops, &g_dt_drv);
	T_ASSERT(dev);
	mt76t_reg_reset();
	mt76t_bus_attach(dev);
	dev->queue_ops = &mt76t_fake_qops;
	dev->rev = rev;
	return dev;
}

void mt76t_bare_free(struct mt76_dev *dev)
{
	struct device *pdev = dev->dev;

	mt76_free_device(dev);
	wl_devres_release_all(pdev);
	kfree(pdev);
}

/* The response parser of the connac chips, as far as the loaders need
 * it: the sequence number, the status byte of the patch commands. */
int mt76t_parse_simple(struct mt76_dev *dev, int cmd, struct sk_buff *skb,
		       int seq)
{
	int rl = mt76t_rxd_len;

	if (!skb)
		return -ETIMEDOUT;
	if (skb->len < (u32)rl || skb->data[rl - 7] != (u8)seq)
		return -EAGAIN;
	if (cmd == MCU_CMD(PATCH_SEM_CONTROL) ||
	    cmd == MCU_CMD(PATCH_FINISH_REQ))
		return skb->data[rl - 4];
	skb_pull(skb, (u32)rl);
	return 0;
}

/* ===========================================================================
 * NAPI
 * ======================================================================== */

int mt76t_napi_poll(struct napi_struct *n, int budget)
{
	return n->poll(n, budget);
}

/* ===========================================================================
 * DMA rings with a hostile device
 * ======================================================================== */

/* BAR0 of the fake device: the ring registers at RING_BASE */
static u8 g_mmio[0x2000] __aligned(16);
#define RING_BASE 0x1000u
static struct mt76_queue_regs *ring_regs(int idx)
{
	return (struct mt76_queue_regs *)(g_mmio + RING_BASE +
					  (u32)idx * MT_RING_SIZE);
}
static int g_rx_frames, g_rx_bad;
static u64 g_rx_bytes;
static u32 g_rx_max;
static int g_tx_done;

static void dt_rx_skb(struct mt76_dev *dev, enum mt76_rxq_id q,
		      struct sk_buff *skb, u32 *info)
{
	g_rx_frames++;
	g_rx_bytes += skb->len;
	if (skb->len > g_rx_max)
		g_rx_max = skb->len;
	/* a single buffer's frame carries the pattern the device wrote */
	if (skb->len >= 4 && skb->len <= 1728 &&
	    skb->data[0] != (u8)(skb->len & 0xff))
		g_rx_bad++;
	dev_kfree_skb(skb);
}

static void dt_rx_poll_complete(struct mt76_dev *dev, enum mt76_rxq_id q)
{
}

static void dt_tx_complete(struct mt76_dev *dev, struct mt76_queue_entry *e)
{
	g_tx_done++;
	dev_kfree_skb_any(e->skb);
	e->skb = NULL;
}

static const struct mt76_driver_ops g_dt_drv = {
	.txwi_size = 64,
	.token_size = 128,
	.rx_skb = dt_rx_skb,
	.rx_poll_complete = dt_rx_poll_complete,
	.tx_complete_skb = dt_tx_complete,
};

static void dt_tx(struct ieee80211_hw *hw, struct ieee80211_tx_control *c,
		  struct sk_buff *skb)
{
	dev_kfree_skb(skb);
}

static int dt_start(struct ieee80211_hw *hw)
{
	return 0;
}

static void dt_stop(struct ieee80211_hw *hw, bool suspend)
{
}

static int dt_config(struct ieee80211_hw *hw, int radio_idx, u32 changed)
{
	return 0;
}

static int dt_add_if(struct ieee80211_hw *hw, struct ieee80211_vif *vif)
{
	return 0;
}

static void dt_rm_if(struct ieee80211_hw *hw, struct ieee80211_vif *vif)
{
}

static void dt_filter(struct ieee80211_hw *hw, unsigned int changed,
		      unsigned int *total, u64 multicast)
{
	*total = 0;
}

static const struct ieee80211_ops g_dt_ops = {
	.tx = dt_tx,
	.start = dt_start,
	.stop = dt_stop,
	.config = dt_config,
	.add_interface = dt_add_if,
	.remove_interface = dt_rm_if,
	.configure_filter = dt_filter,
	.wake_tx_queue = mt76_wake_tx_queue,
	.add_chanctx = ieee80211_emulate_add_chanctx,
	.remove_chanctx = ieee80211_emulate_remove_chanctx,
	.change_chanctx = ieee80211_emulate_change_chanctx,
	.switch_vif_chanctx = ieee80211_emulate_switch_vif_chanctx,
};

/* The device fills the RX descriptor at `idx': payload of `len' bytes
 * (first byte = len), control word from the test. */
static void dev_rx(struct mt76_queue *q, int idx, u32 len, u32 ctrl_extra,
		   bool done)
{
	struct mt76_desc *d = &q->desc[idx];
	u64 pa = le32_to_cpu(d->buf0) |
		 ((u64)FIELD_GET(MT_DMA_CTL_SDP0_H, le32_to_cpu(d->buf1)) << 32);
	u32 ctrl;
	/* the length the driver posted (SKB_WITH_OVERHEAD of 2 KB); the
	 * control word itself may hold earlier garbage of the test */
	u32 room = 1728;

	/* the device writes what fits the posted buffer */
	if (pa && room) {
		u8 *va = phys_to_virt(pa);

		memset(va, (int)(len & 0xff), min_t(u32, len, room));
	}
	ctrl = FIELD_PREP(MT_DMA_CTL_SD_LEN0, len & 0x3fff) | ctrl_extra;
	if (done)
		ctrl |= MT_DMA_CTL_DMA_DONE;
	d->ctrl = cpu_to_le32(ctrl);
}

void mt76t_dma_tests(void)
{
	struct device *pdev = kzalloc(sizeof(*pdev), GFP_KERNEL);
	struct mt76_dev *dev;
	struct mt76_queue *rq, *tq;
	struct kdma_stats st0, st1;
	int i, round;

	T_ASSERT(pdev);
	device_initialize(pdev);
	dev_set_name(pdev, "mt76dma");
	pdev->coherent_dma_mask = DMA_BIT_MASK(32);
	kdma_get_stats(&st0);
	dev = mt76_alloc_device(pdev, sizeof(*dev), &g_dt_ops, &g_dt_drv);
	T_ASSERT(dev);
	mt76t_bus_attach(dev);
	dev->mmio.regs = (void *)g_mmio;
	mt76_dma_attach(dev);

	/* RX ring 0 of 64 descriptors, 2 KB buffers */
	rq = &dev->q_rx[MT_RXQ_MAIN];
	T_EQ(dev->queue_ops->alloc(dev, rq, 0, 64, 2048, RING_BASE), 0);
	T_EQ(rq->ndesc, 64);
	T_EQ(dev->queue_ops->init(dev, mt76_dma_rx_poll), 0);
	T_EQ(rq->queued, 63); /* filled, one slot kept free */

	/* well-formed frames of every length */
	for (round = 0; round < 200; round++) {
		int n = 1 + (int)(mt76t_rand() % 16);

		for (i = 0; i < n; i++)
			dev_rx(rq, (rq->tail + i) % rq->ndesc,
			       4 + mt76t_rand() % 1724, MT_DMA_CTL_LAST_SEC0,
			       true);
		g_rx_frames = 0;
		mt76t_napi_poll(&dev->napi[MT_RXQ_MAIN], 64);
		T_EQ(g_rx_frames, n);
		T_EQ(g_rx_bad, 0);
		T_EQ(rq->queued, 63);
	}

	/* hostile: random control words (lengths up to 16383, chains that
	 * never end, done bits anywhere), the ring must stay consistent and
	 * frames stay bounded (MAX_SKB_FRAGS fragments) */
	g_rx_max = 0;
	for (round = 0; round < mt76t_iters(100000) / 10; round++) {
		int n = (int)(mt76t_rand() % 64);

		for (i = 0; i < n; i++) {
			u32 r = mt76t_rand();

			dev_rx(rq, (rq->tail + i) % rq->ndesc, mt76t_rand(),
			       (r & MT_DMA_CTL_LAST_SEC0) |
				       (r & MT_DMA_CTL_LAST_SEC1) |
				       (r & 0x3fff),
			       !!(r & 0x80000000u) || (r & 0x7));
		}
		mt76t_napi_poll(&dev->napi[MT_RXQ_MAIN], 1 + mt76t_rand() % 64);
		T_ASSERT(rq->queued <= rq->ndesc - 1);
		T_ASSERT(rq->tail < rq->ndesc && rq->head < rq->ndesc);
	}
	T_ASSERT(g_rx_max <= (MAX_SKB_FRAGS + 1) * 2048);
	/* the device stops lying: everything still flows */
	for (i = 0; i < 64; i++)
		rq->desc[i].ctrl &= ~cpu_to_le32(MT_DMA_CTL_DMA_DONE);
	if (rq->rx_head) {
		/* close the frame in flight */
		dev_rx(rq, rq->tail, 100, MT_DMA_CTL_LAST_SEC0, true);
		mt76t_napi_poll(&dev->napi[MT_RXQ_MAIN], 64);
	}
	T_ASSERT(!rq->rx_head);
	g_rx_frames = 0;
	g_rx_bad = 0;
	for (i = 0; i < 10; i++)
		dev_rx(rq, (rq->tail + i) % rq->ndesc, 64 + i,
		       MT_DMA_CTL_LAST_SEC0, true);
	mt76t_napi_poll(&dev->napi[MT_RXQ_MAIN], 64);
	T_EQ(g_rx_frames, 10);
	T_EQ(g_rx_bad, 0);

	/* TX ring with a hostile DMA index register */
	tq = devm_kzalloc(pdev, sizeof(*tq), GFP_KERNEL);
	T_ASSERT(tq);
	T_EQ(dev->queue_ops->alloc(dev, tq, 1, 32, 0, RING_BASE), 0);
	for (round = 0; round < mt76t_iters(100000) / 50; round++) {
		int n = (int)(mt76t_rand() % 40);

		for (i = 0; i < n; i++) {
			struct sk_buff *skb = alloc_skb(64, GFP_KERNEL);

			T_ASSERT(skb);
			skb_put(skb, 64);
			dev->queue_ops->tx_queue_skb_raw(dev, tq, skb, 0);
		}
		T_ASSERT(tq->queued <= tq->ndesc - 2);
		/* the device reports anything as its position */
		ring_regs(1)->dma_idx = mt76t_rand() % 3 ? mt76t_rand() % 40 :
							   mt76t_rand();
		dev->queue_ops->tx_cleanup(dev, tq, false);
		T_ASSERT(tq->queued >= 0 && tq->queued <= tq->ndesc - 2);
		T_ASSERT(tq->tail < tq->ndesc);
	}
	dev->queue_ops->tx_cleanup(dev, tq, true);
	T_EQ(tq->queued, 0);

	/* teardown gives every buffer back */
	dev->queue_ops->rx_cleanup(dev, rq);
	page_pool_destroy(rq->page_pool);
	rq->page_pool = NULL;
	/* the context leaves its device's list (the core's netif_napi_del,
	 * not a no-op): free_netdev() walks that list, so a driver that
	 * frees its contexts first (iwlwifi's receive queues) would make
	 * it touch freed memory */
	{
		unsigned int del0 = hn_napi_deleted;
		bool listed = false;

		for (struct napi_struct *n = dev->napi_dev->napi_list; n;
		     n = n->dev_next)
			listed |= n == &dev->napi[MT_RXQ_MAIN];
		T_ASSERT(listed);
		netif_napi_del(&dev->napi[MT_RXQ_MAIN]);
		T_EQ(hn_napi_deleted, del0 + 1);
		for (struct napi_struct *n = dev->napi_dev->napi_list; n;
		     n = n->dev_next)
			T_ASSERT(n != &dev->napi[MT_RXQ_MAIN]);
	}
	free_netdev(dev->napi_dev);
	free_netdev(dev->tx_napi_dev);
	destroy_workqueue(dev->wq);
	ieee80211_free_hw(dev->hw);
	wl_devres_release_all(pdev);
	kdma_get_stats(&st1);
	T_EQ(st1.coherent_bytes, st0.coherent_bytes);
	kfree(pdev);
}

void mt76t_tx_hold(void *ctx, bool hold)
{
	struct mt76_dev *dev = ctx;
	struct mt76_wcid *w;
	struct sk_buff *skb;
	int dangling = 0;

	if (hold) {
		mt76_worker_disable(&dev->tx_worker);
		return;
	}
	/* The hold ends when the AP's station goes (its keys freed): no
	 * frame still queued may name a key (the chips read the key only
	 * for group-addressed robust frames, so a sanitizer sees nothing
	 * in station mode: the stale key pointer is what is checked) */
	spin_lock_bh(&dev->phy.tx_lock);
	list_for_each_entry(w, &dev->phy.tx_list, tx_list) {
		spin_lock(&w->tx_pending.lock);
		skb_queue_walk(&w->tx_pending, skb)
			if (IEEE80211_SKB_CB(skb)->control.hw_key) {
				kprintf("  mt76: wcid %u: frame (fc 0x%04x) still queued names a freed key\n",
					w->idx,
					le16_to_cpu(((struct ieee80211_hdr *)skb->data)->frame_control));
				dangling++;
			}
		spin_unlock(&w->tx_pending.lock);
	}
	spin_unlock_bh(&dev->phy.tx_lock);
	T_EQ(dangling, 0);
	/* what the worker holds, sent now (the worker parked; its queue
	 * scheduling itself: the mt792x worker first takes a power-save
	 * hold on the chip, which may defer it), then the worker back */
	mt76_txq_schedule_all(&dev->phy);
	mt76_worker_enable(&dev->tx_worker);
}

/* Host test of ath5k end to end (host/test-wifi.sh ath, group
 * connect_ath5k): the real driver (probe, the AR5212 hardware layer,
 * transmit and receive paths, minstrel rate control) over a
 * register-level model of an AR2425 PCIe card (the 2.4 GHz part with the
 * RF2425 radio of the notebooks of 2007-2010), and the client connection
 * of host/wifi/conn_sim.c through net80211.
 *
 * The model (register window registered with host/wifi/hmmio.c; ath5k's
 * objects are built with hmmio.h force-included):
 *   - SREV (MAC 0xe2), PHY chip id, power state, the calibration and
 *     noise-floor bits of AGC control that complete;
 *   - the EEPROM through the 5211+ command/status/data registers: magic,
 *     version 5.0, header with 11b/11g, US regulatory domain, MAC address,
 *     checksum over the information area;
 *   - the synthesizer: the channel the RF2425 is programmed to through
 *     the RF buffer (the frame is heard only on it); the receive filter;
 *   - DMA: QCU transmit chains started with TXE (completed with DONE and
 *     FRAME_XMIT_OK, the last done descriptor held), receive descriptors
 *     from RXDP and the links (frame, CCMP header and MIC, FCS, key index
 *     or key cache miss); interrupts through PISR/PIMR/IER, the
 *     read-and-clear shadows and INTPEND;
 *   - the key cache (shared Atheros layout).
 * Checked: the DCU EDCA (CW 2^n - 1, CWmin <= CWmax, AIFS 1..15) of every
 * transmission's queue, its rate series (valid codes, a try count), the
 * key cache entry of protected data; once associated the BSSID/AID
 * registers, the AP's EDCA on each AC's DCU, the beacon interval the
 * driver keeps, the TX power requested (the channel's).
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "ath5k.h"
#include "base.h"
#include "reg.h"
#include "../reg.h"
#include "kernel/net/net80211/ieee80211_i.h"
#include "host/wifi/hmmio.h"
#include "host/wifi/conn_sim.h"
#include "ath_test.h"

int atht_irq_enabled(void);

extern const struct ieee80211_ops ath5k_hw_ops;
void *atht_irq_handler(void *dev);

#define A5_BAR 0x10000
#define A5_NQ 10

static const u8 g_mac[ETH_ALEN] = { 0x02, 0x03, 0x7f, 0x24, 0x25, 0x01 };

static struct {
	spinlock_t lock;
	u32 reg[A5_BAR / 4];
	u16 ee[0x400];
	u32 rf_buf; /* the last RF buffer write */
	u16 freq; /* the channel the radio is programmed to */
	u32 isr, s0;
	u32 q_cur[A5_NQ], q_last[A5_NQ];
	u32 rx_cur, rx_last;
	bool rx_on;
	u64 pn[8];
	int errors;
	char err[256];
	int tx_frames, tx_data_ap, tx_data_ap_key, rx_frames;
	int rx_dropped_chan, rx_dropped_filter, rx_noroom;
} g_m;

static struct ath5k_hw *g_ah;
static struct device g_dev;
static void *g_bar;

static void m_err(const char *fmt, ...) __printf(1, 2);
static void m_err(const char *fmt, ...)
{
	char msg[256];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(msg, sizeof(msg), fmt, ap);
	va_end(ap);
	if (!g_m.errors)
		memcpy(g_m.err, msg, sizeof(msg));
	g_m.errors++;
	kprintf("AR2425 MODEL: %s\n", msg);
}

static u32 R(u32 off)
{
	return g_m.reg[off / 4];
}

static void *dma_va(u32 addr)
{
	return phys_to_virt(addr);
}

static bool cw_ok(u32 cw)
{
	return cw && cw <= 1023 && ((cw + 1) & cw) == 0;
}

static u8 bitswap8(u8 v)
{
	u8 r = 0;

	for (int i = 0; i < 8; i++)
		if (v & BIT(i))
			r |= BIT(7 - i);
	return r;
}

static void key_mac(int i, u8 *mac)
{
	u32 lo = R(AR_KEYTABLE_MAC0(i)), hi = R(AR_KEYTABLE_MAC1(i)) & 0x7fff;
	u32 l = lo << 1, h = hi << 1 | lo >> 31;

	mac[0] = (u8)l;
	mac[1] = (u8)(l >> 8);
	mac[2] = (u8)(l >> 16);
	mac[3] = (u8)(l >> 24);
	mac[4] = (u8)h;
	mac[5] = (u8)(h >> 8);
}

static bool key_ccm(int i)
{
	return (R(AR_KEYTABLE_TYPE(i)) & 7) == AR_KEYTABLE_TYPE_CCM &&
	       (R(AR_KEYTABLE_MAC1(i)) & AR_KEYTABLE_VALID);
}

static int key_of(const u8 *mac)
{
	for (int i = 0; i < 128; i++) {
		u8 m[ETH_ALEN];

		if (!(R(AR_KEYTABLE_MAC1(i)) & AR_KEYTABLE_VALID))
			continue;
		key_mac(i, m);
		if (ether_addr_equal(m, mac))
			return i;
	}
	return -1;
}

static bool rate_ok(u8 r)
{
	switch (r) {
	case 0x1b: case 0x1a: case 0x19: case 0x18:
	case 0x1e: case 0x1d: case 0x1c:
	case 0x0b: case 0x0f: case 0x0a: case 0x0e:
	case 0x09: case 0x0d: case 0x08: case 0x0c:
		return true;
	default:
		return false;
	}
}

/* ---- transmit ---- */

static void tx_frame(int q, struct ath5k_desc *first, struct ath5k_desc *last)
{
	struct ath5k_hw_4w_tx_ctl *c = &first->ud.ds_tx5212.tx_ctl;
	struct ath5k_hw_tx_status *st = &last->ud.ds_tx5212.tx_stat;
	const struct ieee80211_hdr *h = dma_va(first->ds_data);
	u32 len = c->tx_control_0 & AR5K_4W_TX_DESC_CTL0_FRAME_LEN;
	u32 ifs = R(AR5K_QUEUE_DFS_LOCAL_IFS(q));
	u32 cwmin = ifs & AR5K_DCU_LCL_IFS_CW_MIN;
	u32 cwmax = (ifs & AR5K_DCU_LCL_IFS_CW_MAX) >> 10;
	u32 aifs = (ifs & AR5K_DCU_LCL_IFS_AIFS) >> 20;
	u8 r0 = c->tx_control_3 & AR5K_4W_TX_DESC_CTL3_XMIT_RATE0;
	u32 t0 = (c->tx_control_2 & AR5K_4W_TX_DESC_CTL2_XMIT_TRIES0) >> 16;
	bool beacon = (int)g_ah->bhalq == q;
	u16 fc;

	g_m.tx_frames++;
	if (len < 24) {
		m_err("TX on QCU %d: frame of %u bytes", q, len);
		goto done;
	}
	fc = le16_to_cpu(h->frame_control);
	if (!beacon && (!cw_ok(cwmin) || !cw_ok(cwmax) || cwmin > cwmax ||
			!aifs || aifs > 15))
		m_err("TX on QCU %d with invalid EDCA: cw %u/%u aifs %u", q, cwmin,
		      cwmax, aifs);
	if (!t0 || !rate_ok(r0))
		m_err("TX on QCU %d: rate series 0 code 0x%02x tries %u", q, r0, t0);
	if (c->tx_control_0 & AR5K_4W_TX_DESC_CTL0_ENCRYPT_KEY_VALID) {
		int k = (c->tx_control_1 & AR5K_4W_TX_DESC_CTL1_ENCRYPT_KEY_IDX) >>
			AR5K_4W_TX_DESC_CTL1_ENCRYPT_KEY_IDX_S;

		if (!(R(AR_KEYTABLE_MAC1(k)) & AR_KEYTABLE_VALID) &&
		    !is_multicast_ether_addr(h->addr1))
			m_err("TX to %pM with key entry %d that is not valid", h->addr1, k);
	}
	if (ieee80211_is_data(h->frame_control) &&
	    ether_addr_equal(h->addr1, cs_ap24.addr) &&
	    !ieee80211_is_nullfunc(h->frame_control) &&
	    !ieee80211_is_qos_nullfunc(h->frame_control)) {
		g_m.tx_data_ap++;
		if ((fc & IEEE80211_FCTL_PROTECTED) &&
		    (c->tx_control_0 & AR5K_4W_TX_DESC_CTL0_ENCRYPT_KEY_VALID) &&
		    key_ccm((c->tx_control_1 & AR5K_4W_TX_DESC_CTL1_ENCRYPT_KEY_IDX) >>
			    AR5K_4W_TX_DESC_CTL1_ENCRYPT_KEY_IDX_S))
			g_m.tx_data_ap_key++;
		if (g_m.freq != cs_ap24.freq)
			m_err("data for %pM sent on %u MHz", h->addr1, g_m.freq);
	}
done:
	st->tx_status_0 = AR5K_DESC_TX_STATUS0_FRAME_XMIT_OK;
	st->tx_status_1 = AR5K_DESC_TX_STATUS1_DONE | 40u << 24;
	g_m.isr |= AR5K_ISR_TXOK;
	g_m.s0 |= BIT(q);
}

static void tx_run(int q)
{
	u32 d = g_m.q_cur[q];
	int n = 0;

	if (!d && g_m.q_last[q])
		d = ((struct ath5k_desc *)dma_va(g_m.q_last[q]))->ds_link;
	while (d && n++ < 512) {
		struct ath5k_desc *a = dma_va(d), *last = a;
		u32 la = d;

		if (a->ud.ds_tx5212.tx_stat.tx_status_1 & AR5K_DESC_TX_STATUS1_DONE) {
			g_m.q_last[q] = d;
			d = a->ds_link;
			continue;
		}
		while (last->ud.ds_tx5212.tx_ctl.tx_control_1 &
		       AR5K_4W_TX_DESC_CTL1_MORE) {
			la = last->ds_link;
			if (!la) {
				m_err("QCU %d: frame continues past the end of the chain", q);
				break;
			}
			last = dma_va(la);
		}
		tx_frame(q, a, last);
		g_m.q_last[q] = la;
		d = last->ds_link;
	}
	g_m.q_cur[q] = 0;
}

/* ---- the register window ---- */

static u32 m_read(void *ctx, u32 off, int size)
{
	struct ath5k_hw a = { .ah_version = AR5K_AR5212 }, *ah = &a;
	u32 v;

	(void)ctx;
	if (size != 4 || off >= A5_BAR)
		return 0;
	spin_lock_bh(&g_m.lock);
	v = g_m.reg[off / 4];
	if (off == AR5K_SREV) {
		v = AR5K_SREV_AR2425 | 2;
	} else if (off == AR5K_PHY_CHIP_ID) {
		v = AR5K_SREV_PHY_2425;
	} else if (off == AR5K_PHY(0x100)) {
		v = 0; /* the radio revision register: identified by SREV */
	} else if (off == AR5K_EEPROM_STATUS) {
		v = AR5K_EEPROM_STAT_RDDONE;
	} else if (off == AR5K_PCICFG) {
		v &= ~AR5K_PCICFG_SPWR_DN; /* awake */
	} else if (off == AR5K_PHY_AGCCTL) {
		v &= ~(AR5K_PHY_AGCCTL_CAL | AR5K_PHY_AGCCTL_NF);
	} else if (off == AR5K_QCU_TXE ||
		   (off >= AR5K_QUEUE_STATUS(0) && off < AR5K_QUEUE_STATUS(A5_NQ))) {
		v = 0;
	} else if (off == AR5K_PISR) {
		v = g_m.isr;
	} else if (off == AR5K_RAC_PISR) {
		v = g_m.isr;
		g_m.reg[AR5K_RAC_SISR0 / 4] = g_m.s0;
		g_m.isr = g_m.s0 = 0;
	} else if (off == AR5K_SISR0) {
		v = g_m.s0;
	} else if (off == AR5K_RAC_SISR0) {
		g_m.reg[off / 4] = 0;
	} else if (off == AR5K_INTPEND) {
		v = (g_m.isr & R(AR5K_PIMR)) && (R(AR5K_IER) & AR5K_IER_ENABLE) ?
			    AR5K_INTPEND_M : 0;
	} else if (off == AR5K_TSF_L32_5211) {
		v = (u32)(jiffies * 1000);
	} else if (off == AR5K_TSF_U32_5211) {
		v = (u32)((jiffies * 1000ULL) >> 32);
	} else if (off == AR5K_CR) {
		v &= ~AR5K_CR_RXD;
	}
	spin_unlock_bh(&g_m.lock);
	return v;
}

static void m_write(void *ctx, u32 off, u32 v, int size)
{
	struct ath5k_hw a = { .ah_version = AR5K_AR5212 }, *ah = &a;

	(void)ctx;
	if (size != 4 || off >= A5_BAR)
		return;
	spin_lock_bh(&g_m.lock);
	if (off == AR5K_PISR) {
		g_m.isr &= ~v; /* write one to clear */
	} else if (off == AR5K_SISR0) {
		g_m.s0 &= ~v;
	} else if (off == AR5K_EEPROM_CMD && (v & AR5K_EEPROM_CMD_READ)) {
		/* the word at the address the base register holds */
		u32 addr = R(AR5K_EEPROM_BASE) & 0x3ff;

		g_m.reg[AR5K_EEPROM_DATA / 4] = g_m.ee[addr];
	} else if (off >= AR5K_QUEUE_TXDP(0) && off < AR5K_QUEUE_TXDP(A5_NQ)) {
		g_m.reg[off / 4] = v;
		g_m.q_cur[(off - AR5K_QUEUE_TXDP(0)) / 4] = v;
	} else if (off == AR5K_QCU_TXE) {
		for (int q = 0; q < A5_NQ; q++)
			if (v & BIT(q))
				tx_run(q);
	} else if (off == AR5K_RXDP) {
		g_m.reg[off / 4] = v;
		g_m.rx_cur = v;
	} else if (off == AR5K_CR) {
		g_m.reg[off / 4] = v;
		if (v & AR5K_CR_RXD)
			g_m.rx_on = false;
		else if (v & AR5K_CR_RXE)
			g_m.rx_on = true;
	} else if (off == AR5K_RF_BUFFER) {
		g_m.rf_buf = v;
		g_m.reg[off / 4] = v;
	} else if (off == AR5K_RF_BUFFER_CONTROL_5) {
		/* the RF2425 channel word: bit-swapped (f - 2272) << 4 |
		 * 0x1001 (2 GHz) */
		u32 data = (g_m.rf_buf & 0xff) | (v & 0x7f) << 8;

		if ((data & 0x1001) == 0x1001)
			g_m.freq = (u16)(bitswap8((u8)(data >> 4)) + 2272);
		g_m.reg[off / 4] = v;
	} else {
		g_m.reg[off / 4] = v;
	}
	spin_unlock_bh(&g_m.lock);
}

/* ---- receive ---- */

static bool rx_filter(const struct ieee80211_hdr *h)
{
	u32 f = R(AR5K_RX_FILTER_5211);
	u8 sta[ETH_ALEN];

	put_unaligned_le32(R(AR5K_STA_ID0), sta);
	put_unaligned_le16((u16)R(AR5K_STA_ID1), sta + 4);
	if (ieee80211_is_beacon(h->frame_control))
		return f & AR5K_RX_FILTER_BEACON;
	if (is_broadcast_ether_addr(h->addr1))
		return f & AR5K_RX_FILTER_BCAST;
	if (is_multicast_ether_addr(h->addr1))
		return f & AR5K_RX_FILTER_MCAST;
	return (f & AR5K_RX_FILTER_UCAST) && ether_addr_equal(h->addr1, sta);
}

static int a5_rx(void *ctx, const unsigned char *frame, int len,
		 const struct ieee80211_rx_status *st)
{
	const struct ieee80211_hdr *h = (const void *)frame;
	u16 fc = le16_to_cpu(h->frame_control);
	struct ath5k_desc *ds;
	struct ath5k_hw_rx_status *rs;
	u32 d, cap, s1 = AR5K_5212_RX_DESC_STATUS1_DONE |
			 AR5K_5212_RX_DESC_STATUS1_FRAME_RECEIVE_OK;
	int hl, pad, out, k = -1;
	u8 *buf;

	(void)ctx;
	if (len < 24)
		return 1;
	spin_lock_bh(&g_m.lock);
	if (!g_m.rx_on || g_m.freq != st->freq) {
		if (cs_trace)
			kprintf("  [ar2425] frame 0x%04x on %u MHz not heard (RX %s, radio %u MHz)\n",
				fc, st->freq, g_m.rx_on ? "on" : "off", g_m.freq);
		g_m.rx_dropped_chan++;
		goto drop;
	}
	if (!rx_filter(h)) {
		if (cs_trace)
			kprintf("  [ar2425] frame 0x%04x filtered (filter 0x%x, STA_ID %08x %08x)\n",
				fc, R(AR5K_RX_FILTER_5211), R(AR5K_STA_ID0),
				R(AR5K_STA_ID1));
		g_m.rx_dropped_filter++;
		goto drop;
	}
	if (cs_trace)
		kprintf("  [ar2425] frame 0x%04x received\n", fc);
	d = g_m.rx_cur;
	if (!d && g_m.rx_last)
		d = ((struct ath5k_desc *)dma_va(g_m.rx_last))->ds_link;
	if (!d) {
		if (cs_trace)
			kprintf("  [ar2425] no receive descriptor\n");
		g_m.rx_noroom++;
		g_m.isr |= AR5K_ISR_RXEOL;
		goto drop;
	}
	ds = dma_va(d);
	rs = &ds->ud.ds_rx.rx_stat;
	if (rs->rx_status_1 & AR5K_5212_RX_DESC_STATUS1_DONE) {
		g_m.rx_noroom++;
		goto drop;
	}
	cap = ds->ud.ds_rx.rx_ctl.rx_control_1 & AR5K_DESC_RX_CTL1_BUF_LEN;
	buf = dma_va(ds->ds_data);
	hl = ieee80211_hdrlen(h->frame_control);
	pad = (hl & 3) && len > hl ? 4 - (hl & 3) : 0;
	if ((u32)(len + pad + 8 + 8 + 4) > cap) {
		m_err("RX buffer of %u bytes for a frame of %d", cap, len);
		goto drop;
	}
	memcpy(buf, frame, (size_t)hl);
	memset(buf + hl, 0, (size_t)pad);
	out = hl + pad;
	if ((fc & IEEE80211_FCTL_PROTECTED) &&
	    !(st->flag & RX_FLAG_DECRYPTED)) {
		/* real ciphertext on the air (a key the driver left to
		 * software): no key cache entry, the frame goes up as it
		 * came, CCMP header and MIC included */
		k = key_of(h->addr2);
		if (k >= 0 && key_ccm(k))
			m_err("a software-encrypted frame from %pM matches key cache entry %d",
			      h->addr2, k);
		memcpy(buf + out, frame + hl, (size_t)(len - hl));
		out += len - hl;
		s1 |= AR5K_5212_RX_DESC_STATUS1_KEY_CACHE_MISS;
	} else if (fc & IEEE80211_FCTL_PROTECTED) {
		bool group = is_multicast_ether_addr(h->addr1);
		u64 pn;

		k = group ? 1 : key_of(h->addr2);
		if (k >= 0 && !key_ccm(k))
			k = -1;
		pn = ++g_m.pn[k >= 0 && k < 8 ? k : 7];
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
			s1 |= AR5K_5212_RX_DESC_STATUS1_KEY_INDEX_VALID |
			      (u32)k << AR5K_5212_RX_DESC_STATUS1_KEY_INDEX_S;
		else
			s1 |= AR5K_5212_RX_DESC_STATUS1_KEY_CACHE_MISS;
	} else {
		memcpy(buf + out, frame + hl, (size_t)(len - hl));
		out += len - hl;
	}
	put_unaligned_le32(~crc32_le(~0U, buf, (size_t)out), buf + out);
	out += 4;
	rs->rx_status_0 = ((u32)out & AR5K_5212_RX_DESC_STATUS0_DATA_LEN) |
			  0x1bu << 15 | 40u << 20;
	rs->rx_status_1 = s1;
	g_m.rx_last = d;
	g_m.rx_cur = ds->ds_link;
	/* RXDP follows the descriptor the device works on (the driver keeps
	 * the last one linked to itself and checks RXDP against it) */
	g_m.reg[AR5K_RXDP / 4] = ds->ds_link ? ds->ds_link : d;
	g_m.isr |= AR5K_ISR_RXOK;
	g_m.rx_frames++;
drop:
	spin_unlock_bh(&g_m.lock);
	return 1;
}

static void a5_pump(void *ctx)
{
	irqreturn_t (*h)(int, void *) = atht_irq_handler(g_ah);
	bool irq;

	(void)ctx;
	spin_lock_bh(&g_m.lock);
	irq = (g_m.isr & R(AR5K_PIMR)) && (R(AR5K_IER) & AR5K_IER_ENABLE);
	spin_unlock_bh(&g_m.lock);
	if (irq && h && atht_irq_enabled()) {
		local_bh_disable();
		h(0, g_ah);
		local_bh_enable();
	}
}

static int a5_errors(void *ctx)
{
	(void)ctx;
	return g_m.errors;
}

/* ---- the EEPROM image ---- */

static void ee_build(void)
{
	u16 sum = 0;

	memset(g_m.ee, 0, sizeof(g_m.ee));
	g_m.ee[AR5K_EEPROM_MAGIC] = AR5K_EEPROM_MAGIC_VALUE;
	/* the MAC address, words 0x1f..0x1d (high byte first) */
	g_m.ee[0x1f] = (u16)(g_mac[0] << 8 | g_mac[1]);
	g_m.ee[0x1e] = (u16)(g_mac[2] << 8 | g_mac[3]);
	g_m.ee[0x1d] = (u16)(g_mac[4] << 8 | g_mac[5]);
	g_m.ee[AR5K_EEPROM_REG_DOMAIN] = 0x10; /* FCC1_FCCA (US) */
	g_m.ee[AR5K_EEPROM_VERSION] = AR5K_EEPROM_VERSION_5_0;
	g_m.ee[AR5K_EEPROM_HDR] = BIT(AR5K_EEPROM_MODE_11B) |
				  BIT(AR5K_EEPROM_MODE_11G);
	/* the information area XORs to 0xffff (word 0xc0 + n) */
	for (int i = 0; i < AR5K_EEPROM_INFO_MAX; i++)
		if (AR5K_EEPROM_INFO(i) != AR5K_EEPROM_INFO(0x3f))
			sum ^= g_m.ee[AR5K_EEPROM_INFO(i)];
	g_m.ee[AR5K_EEPROM_INFO(0x3f)] = sum ^ AR5K_EEPROM_INFO_CKSUM;
}

/* ---- the bus ---- */

static void a5_cachesize(struct ath_common *common, int *csz)
{
	(void)common;
	*csz = 16;
}

/* the EEPROM as the PCI bus code reads it (5211+ registers) */
static bool a5_eeprom_read(struct ath_common *common, u32 offset, u16 *data)
{
	struct ath5k_hw *ah = common->ah;

	for (int t = 0; t < 2; t++) {
		u32 status;

		if (!t) {
			ath5k_hw_reg_write(ah, offset, AR5K_EEPROM_BASE);
			AR5K_REG_ENABLE_BITS(ah, AR5K_EEPROM_CMD,
					     AR5K_EEPROM_CMD_READ);
		}
		status = ath5k_hw_reg_read(ah, AR5K_EEPROM_STATUS);
		if (status & AR5K_EEPROM_STAT_RDDONE) {
			if (status & AR5K_EEPROM_STAT_RDERR)
				return false;
			*data = (u16)(ath5k_hw_reg_read(ah, AR5K_EEPROM_DATA) & 0xffff);
			return true;
		}
	}
	return false;
}

static int a5_eeprom_read_mac(struct ath5k_hw *ah, u8 *mac)
{
	struct ath_common *common = ath5k_hw_common(ah);
	u16 w[3];

	for (int i = 0; i < 3; i++)
		if (!a5_eeprom_read(common, 0x1f - i, &w[i]))
			return -EIO;
	for (int i = 0; i < 3; i++) {
		mac[2 * i] = (u8)(w[i] >> 8);
		mac[2 * i + 1] = (u8)w[i];
	}
	return 0;
}

static const struct ath_bus_ops g_bus = {
	.ath_bus_type = ATH_PCI,
	.read_cachesize = a5_cachesize,
	.eeprom_read = a5_eeprom_read,
	.eeprom_read_mac = a5_eeprom_read_mac,
};

/* ===========================================================================
 * The test
 * ======================================================================== */

static struct cs_dev g_cs;
static int g_assoc_checks;

static void a5_check_assoc(void *ctx)
{
	const struct cs_ap *ap = &cs_ap24;
	u8 bss[ETH_ALEN];
	struct ieee80211_channel *c;

	(void)ctx;
	put_unaligned_le32(R(AR5K_BSS_ID0), bss);
	put_unaligned_le16((u16)R(AR5K_BSS_ID1), bss + 4);
	T_ASSERT(ether_addr_equal(bss, ap->addr));
	T_EQ((R(AR5K_BSS_ID1) & AR5K_BSS_ID1_AID) >> 16, 1);
	T_EQ(g_ah->bintval, 100);
	{
		int vo = g_ah->txqs[IEEE80211_AC_VO].qnum;
		int be = g_ah->txqs[IEEE80211_AC_BE].qnum;
		u32 v = R(AR5K_QUEUE_DFS_LOCAL_IFS(vo));
		u32 b = R(AR5K_QUEUE_DFS_LOCAL_IFS(be));

		T_EQ(v & AR5K_DCU_LCL_IFS_CW_MIN, 3);
		T_EQ((v & AR5K_DCU_LCL_IFS_CW_MAX) >> 10, 7);
		T_EQ((v & AR5K_DCU_LCL_IFS_AIFS) >> 20, 2);
		T_EQ(b & AR5K_DCU_LCL_IFS_CW_MIN, 15);
		T_EQ((b & AR5K_DCU_LCL_IFS_CW_MAX) >> 10, 1023);
		T_EQ((b & AR5K_DCU_LCL_IFS_AIFS) >> 20, 3);
	}
	c = ieee80211_get_channel(g_ah->hw->wiphy, ap->freq);
	T_ASSERT(c);
	if (g_ah->ah_txpower.txp_requested != c->max_power)
		kprintf("  AR2425: TX power requested %d dBm, the channel allows %d dBm\n",
			g_ah->ah_txpower.txp_requested, c->max_power);
	T_EQ(g_ah->ah_txpower.txp_requested, c->max_power);
	g_assoc_checks++;
}

static void a5_bringup(void)
{
	struct ieee80211_hw *hw;
	int ret;

	spin_lock_init(&g_m.lock);
	ee_build();
	g_bar = kzalloc(A5_BAR, GFP_KERNEL);
	T_ASSERT(g_bar);
	hmmio_register(g_bar, A5_BAR, m_read, m_write, NULL);
	device_initialize(&g_dev);
	dev_set_name(&g_dev, "ath5k-ar2425");
	T_EQ(dma_set_mask_and_coherent(&g_dev, DMA_BIT_MASK(32)), 0);
	hw = ieee80211_alloc_hw(sizeof(struct ath5k_hw), &ath5k_hw_ops);
	T_ASSERT(hw);
	SET_IEEE80211_DEV(hw, &g_dev);
	g_ah = hw->priv;
	g_ah->hw = hw;
	g_ah->pdev = NULL;
	g_ah->dev = &g_dev;
	g_ah->irq = 0;
	g_ah->devid = 0x001c;
	g_ah->iobase = g_bar;
	ret = ath5k_init_ah(g_ah, &g_bus);
	if (ret)
		kprintf("  ath5k_init_ah: %d (model errors %d: %s)\n", ret,
			g_m.errors, g_m.err);
	T_EQ(ret, 0);
	T_EQ(g_ah->ah_radio, AR5K_RF2425);
	T_ASSERT(atht_irq_handler(g_ah));
	T_ASSERT(hw->wiphy->bands[NL80211_BAND_2GHZ]);
	T_EQ(g_m.errors, 0);
	g_cs.name = "AR2425";
	g_cs.hw = hw;
	g_cs.ndev = atht_first_netdev(hw);
	T_ASSERT(g_cs.ndev);
	g_cs.pump = a5_pump;
	g_cs.rx = a5_rx;
	g_cs.fw_errors = a5_errors;
	g_cs.netif_count = atht_netif_count;
	g_cs.connected = a5_check_assoc;
	cs_attach(&g_cs);
	T_EQ(g_m.errors, 0);
	kprintf("  AR2425: up on %u MHz, receive %s\n", g_m.freq,
		g_m.rx_on ? "on" : "off");
}

void ath5kt_connect(void)
{
	int d0, k0;

	if (!g_ah)
		a5_bringup();
	d0 = g_m.tx_data_ap;
	k0 = g_m.tx_data_ap_key;
	g_assoc_checks = 0;
	T_EQ(cs_scan(), 0);
	kprintf("  AR2425: scan: %d frames received (dropped: %d off channel, %d filtered, %d no descriptor), radio %u MHz, RX %s\n",
		g_m.rx_frames, g_m.rx_dropped_chan, g_m.rx_dropped_filter,
		g_m.rx_noroom, g_m.freq, g_m.rx_on ? "on" : "off");
	cs_connection(&cs_ap24);
	T_EQ(g_m.errors, 0);
	T_EQ(g_assoc_checks, 1);
	kprintf("  AR2425: %d frames sent, %d received; %d data frames to the AP (%d through the key cache); dropped: %d off channel, %d filtered, %d no descriptor\n",
		g_m.tx_frames, g_m.rx_frames, g_m.tx_data_ap - d0,
		g_m.tx_data_ap_key - k0, g_m.rx_dropped_chan,
		g_m.rx_dropped_filter, g_m.rx_noroom);
	T_ASSERT(g_m.tx_data_ap_key - k0 > 0);
	T_EQ(g_m.rx_noroom, 0);
	/* and again: the state left behind by the disconnection; then
	 * WPA3-Personal: with management frame protection the driver
	 * leaves the keys to software (it declines keys flagged RX_MGMT),
	 * the AP's frames reach it as real CCMP */
	cs_connection(&cs_ap24);
	T_EQ(g_m.errors, 0);
	T_ASSERT(cs_can_sae());
	k0 = g_m.tx_data_ap_key;
	cs_connection_sae(&cs_ap24);
	T_EQ(g_m.errors, 0);
	T_EQ(g_assoc_checks, 3);
	/* no A-MPDU transmission in the driver: no ADDBA ever */
	T_EQ(cs_addba_requests(), 0);
	/* (no protected data through the key cache) */
	T_EQ(g_m.tx_data_ap_key, k0);
}

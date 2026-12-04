/* Host test of ath9k end to end (host/test-wifi.sh ath, group
 * connect_ath9k): the real driver (probe, hardware layer, AR9002 MAC
 * and PHY code, transmit and receive paths, minstrel_ht rate control)
 * over a register-level model of an AR9285 PCIe card (the 2.4 GHz 1x1
 * part of the notebooks of 2009-2013), and the client connection of
 * host/wifi/conn_sim.c through net80211.
 *
 * The model (register window registered with host/wifi/hmmio.c; ath9k's
 * objects are built with hmmio.h force-included):
 *   - SREV, RTC power/reset states, PLL, the calibration and noise-floor
 *     bits of AGC_CONTROL that complete, the RF bus grant;
 *   - the EEPROM behind the PCI EEPROM window (a 4K-map image with
 *     magic, version 14, checksum, US regulatory domain, MAC address,
 *     one chain, target powers);
 *   - the synthesizer: the radio hears only the channel AR_PHY_SYNTH_
 *     CONTROL is programmed to; the receive filter (unicast to the
 *     station address, broadcast/multicast, beacons or only the BSS's
 *     beacons);
 *   - DMA: transmit descriptor chains of each QCU started with TXE
 *     (chains followed through the descriptor links, the last done
 *     descriptor held as the hardware does), completed with TxDone and
 *     FrmXmitOK; receive descriptors from RXDP and the links, filled
 *     with the frame (header padded to 4 bytes, CCMP header and MIC,
 *     FCS) and RxDone/FrameOK/key index; interrupts through ISR/IMR/IER,
 *     the read-and-clear shadows and the PCIe async cause;
 *   - the key cache (keys, types, MAC addresses): a protected frame is
 *     decrypted only with a CCMP entry of its transmitter (pairwise) or
 *     its key index (group); a frame the driver hands the hardware with
 *     a key index must find a valid CCMP entry of its receiver.
 * Checked on the air: the DCU EDCA (CW 2^n - 1, CWmin <= CWmax, AIFS
 * 1..15) of the queue a frame leaves through, its rate series (valid
 * CCK/OFDM codes, HT MCS 0-7 for the 1x1 part, a first try count), the
 * key cache entry of protected data; once associated the BSSID/AID
 * registers, the beacon and DTIM periods, the EDCA of each AC's queue
 * (the AP's), the TX power limit (the channel's), HT rates chosen by
 * minstrel_ht for the data to the HT AP.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "ath9k.h"
#include "hw.h"
#include "mac.h"
#include "reg.h"
#include "ar9002_phy.h"
#include "eeprom.h"
#include "phy.h"
#include "kernel/net/net80211/ieee80211_i.h"
#include "host/wifi/hmmio.h"
#include "host/wifi/conn_sim.h"
#include "ath_test.h"

int atht_irq_enabled(void);

/* ===========================================================================
 * The card
 * ======================================================================== */

#define A9_BAR 0x10000
#define A9_NQ 10

static const u8 g_mac[ETH_ALEN] = { 0x02, 0x03, 0x7f, 0x9a, 0x85, 0x01 };

static struct {
	spinlock_t lock;
	u32 reg[A9_BAR / 4];
	u16 ee[0x400]; /* the EEPROM, in words */
	u16 ee_data; /* the word the last EEPROM read fetched */
	u32 isr, s0, s1; /* pending causes */
	u32 q_cur[A9_NQ], q_last[A9_NQ]; /* DMA position of each QCU */
	u32 rx_cur, rx_last;
	bool rx_on;
	int cr_writes;
	u32 cr_last;
	u64 pn[8]; /* CCMP PN of the AP's frames per key entry */
	int errors;
	char err[256];
	/* what went on the air */
	int tx_frames, tx_data_ap, tx_data_ap_ht, tx_data_ap_key, rx_frames;
	int rx_dropped_chan, rx_dropped_filter, rx_noroom;
} g_m;

static struct ath_hw g_rev; /* the revision the macros of the model need */
static struct device g_dev;
static struct ath_softc *g_sc;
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
	kprintf("AR9285 MODEL: %s\n", msg);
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

/* the frequency the synthesizer is tuned to (0: none) */
static u16 synth_freq(void)
{
	u32 v = R(AR_PHY_SYNTH_CONTROL) & 0x3ffffff;

	if (!(R(AR_PHY_SYNTH_CONTROL) & (1u << 29)))
		return 0; /* not in 2 GHz (fractional) mode */
	for (u16 f = 2412; f <= 2484; f += 5)
		if ((u32)CHANSEL_2G(f) == v)
			return f;
	if ((u32)CHANSEL_2G(2484) == v)
		return 2484;
	return 0;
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
	return (R(AR_KEYTABLE_TYPE(i)) & 7) == AR_KEYTABLE_TYPE_CCM;
}

/* the entry of a pairwise key of `mac' (-1: none) */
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
	case 0x1b: case 0x1a: case 0x19: case 0x18: /* CCK long */
	case 0x1e: case 0x1d: case 0x1c: /* CCK short */
	case 0x0b: case 0x0f: case 0x0a: case 0x0e: /* OFDM */
	case 0x09: case 0x0d: case 0x08: case 0x0c:
		return true;
	default:
		/* HT MCS: one stream on this part */
		return (r & 0x80) && (r & 0x7f) <= 7;
	}
}

/* ---- transmit ---- */

/* The AP's receive scoreboard of the station's block ack agreements (the
 * bitmap its BlockAcks carry), and what the model makes of the A-MPDUs:
 * every fourth aggregate of three or more subframes loses its second
 * subframe on the first transmission (the driver retries it with the
 * retry bit; the window moves on once it arrives), and when armed one
 * subframe is never received (the driver gives up after its software
 * retries and moves the AP's window with a BlockAckReq). */
enum { SB_NONE, SB_LOST, SB_RX };
static struct {
	u8 sb[IEEE80211_NUM_TIDS][IEEE80211_SEQ_MAX];
	u16 sb_ssn[IEEE80211_NUM_TIDS]; /* the agreement it belongs to */
	bool sb_on[IEEE80211_NUM_TIDS];
	int aggrs, subframes, singles, lost, retried, bars;
	bool perm_armed, perm_set;
	int perm_tid, perm_tries;
	u16 perm_seq;
	bool perm_bar; /* a BAR moved the window past it */
} g_agg;

/* the agreement of `tid' at the AP: the scoreboard starts afresh with a
 * new one */
static const struct cs_ba *sb_agreement(int tid)
{
	const struct cs_ba *ba = cs_ba(tid);

	if (!ba->active) {
		g_agg.sb_on[tid] = false;
		return NULL;
	}
	if (!g_agg.sb_on[tid] || g_agg.sb_ssn[tid] != ba->ssn) {
		memset(g_agg.sb[tid], SB_NONE, sizeof(g_agg.sb[tid]));
		g_agg.sb_on[tid] = true;
		g_agg.sb_ssn[tid] = ba->ssn;
	}
	return ba;
}

/* an MPDU of an agreement reaches the AP (or not): retransmissions must
 * carry the retry bit, an acknowledged one is never sent again */
static void sb_mpdu(int tid, const struct ieee80211_hdr *h, bool lost)
{
	u16 sn = le16_to_cpu(h->seq_ctrl) >> 4;
	u8 *s = &g_agg.sb[tid][sn];

	if (*s == SB_RX)
		m_err("TID %d: subframe %u sent again after the AP acknowledged it",
		      tid, sn);
	if (*s == SB_LOST) {
		g_agg.retried++;
		if (!ieee80211_has_retry(h->frame_control))
			m_err("TID %d: subframe %u retransmitted without the retry bit",
			      tid, sn);
	}
	if (lost) {
		*s = SB_LOST;
		g_agg.lost++;
		return;
	}
	*s = SB_RX;
	/* (entries half the sequence space behind are of the past) */
	g_agg.sb[tid][(sn + IEEE80211_SEQ_MAX / 2) & (IEEE80211_SEQ_MAX - 1)] = SB_NONE;
}

static bool sb_perm_lost(int tid, u16 sn)
{
	if (!g_agg.perm_set || g_agg.perm_tid != tid || g_agg.perm_seq != sn)
		return false;
	g_agg.perm_tries++;
	return true;
}

/* the checks of one MPDU (its first and last descriptor; `rd': the
 * descriptor with the rate series: the frame's own, or the aggregate's
 * first) */
static void tx_check(int q, struct ar5416_desc *first, struct ar5416_desc *rd)
{
	const struct ieee80211_hdr *h = dma_va(first->ds_data);
	u32 len = first->ds_ctl0 & AR_FrameLen;
	u32 ifs = R(AR_DLCL_IFS(q));
	u32 cwmin = ifs & AR_D_LCL_IFS_CWMIN, cwmax = (ifs & AR_D_LCL_IFS_CWMAX) >> 10;
	u32 aifs = (ifs & AR_D_LCL_IFS_AIFS) >> 20;
	u16 fc = le16_to_cpu(h->frame_control);
	u8 r0 = rd->ds_ctl3 & AR_XmitRate0;
	u32 t0 = (rd->ds_ctl2 & AR_XmitDataTries0) >> AR_XmitDataTries0_S;
	bool beacon = q == ATH9K_NUM_TX_QUEUES - 1;

	g_m.tx_frames++;
	if (len < 24) {
		m_err("TX on QCU %d: frame of %u bytes", q, len);
		return;
	}
	if (!beacon && (!cw_ok(cwmin) || !cw_ok(cwmax) || cwmin > cwmax ||
			!aifs || aifs > 15))
		m_err("TX on QCU %d with invalid EDCA: cw %u/%u aifs %u", q, cwmin,
		      cwmax, aifs);
	if (!t0 || !rate_ok(r0))
		m_err("TX on QCU %d: rate series 0 code 0x%02x tries %u", q, r0, t0);
	for (int s = 1; s < 4; s++) {
		u8 r = (rd->ds_ctl3 >> (8 * s)) & 0xff;
		u32 t = (rd->ds_ctl2 >> (16 + 4 * s)) & 0xf;

		if (t && !rate_ok(r))
			m_err("TX on QCU %d: rate series %d code 0x%02x", q, s, r);
	}
	if (first->ds_ctl0 & AR_DestIdxValid) {
		int k = (first->ds_ctl1 & AR_DestIdx) >> AR_DestIdx_S;

		if (!(R(AR_KEYTABLE_MAC1(k)) & AR_KEYTABLE_VALID) && !is_multicast_ether_addr(h->addr1))
			m_err("TX to %pM with key entry %d that is not valid", h->addr1, k);
		if ((fc & IEEE80211_FCTL_PROTECTED) && !key_ccm(k) &&
		    (R(AR_KEYTABLE_TYPE(k)) & 7) != AR_KEYTABLE_TYPE_CLR)
			m_err("protected TX to %pM with key entry %d of type %u", h->addr1,
			      k, R(AR_KEYTABLE_TYPE(k)) & 7);
	}
	if (ieee80211_is_data(h->frame_control) &&
	    (ether_addr_equal(h->addr1, cs_ap24.addr) ||
	     ether_addr_equal(h->addr1, cs_ap5.addr)) &&
	    !ieee80211_is_nullfunc(h->frame_control) &&
	    !ieee80211_is_qos_nullfunc(h->frame_control)) {
		g_m.tx_data_ap++;
		if (r0 & 0x80)
			g_m.tx_data_ap_ht++;
		if ((fc & IEEE80211_FCTL_PROTECTED) &&
		    (first->ds_ctl0 & AR_DestIdxValid) &&
		    key_ccm((first->ds_ctl1 & AR_DestIdx) >> AR_DestIdx_S))
			g_m.tx_data_ap_key++;
		/* the AP only on its channel */
		if (synth_freq() != (ether_addr_equal(h->addr1, cs_ap24.addr) ?
					     cs_ap24.freq : cs_ap5.freq))
			m_err("data for %pM sent on %u MHz", h->addr1, synth_freq());
	}
}

/* the transmit status the hardware writes into the last descriptor of a
 * frame or an aggregate */
static void tx_status(int q, struct ar5416_desc *last, u32 s0, u32 s1, u32 s9)
{
	memset(&last->u.tx.status0, 0, 10 * sizeof(u32));
	last->ds_txstatus0 = s0 | 40u << 24; /* (ACK RSSI) */
	last->ds_txstatus1 = s1;
	last->ds_txstatus9 = AR_TxDone | s9;
	g_m.isr |= AR_ISR_TXOK | AR_ISR_TXINTM | AR_ISR_TXMINTR;
	g_m.s0 |= BIT(q);
}

/* a frame the receiver never acknowledged: the hardware went through
 * every series (status word 1: excessive retries, the tries of the
 * last series; word 9 gets the index of that series) */
static u32 tx_all_tries_failed(const struct ar5416_desc *rd, u32 *s9)
{
	int last = 0;

	for (int s = 0; s < 4; s++)
		if ((rd->ds_ctl2 >> (16 + 4 * s)) & 0xf)
			last = s;
	*s9 |= (u32)last << AR_FinalTxIdx_S & AR_FinalTxIdx;
	return AR_ExcessiveRetries |
	       (((rd->ds_ctl2 >> (16 + 4 * last)) & 0xf) << AR_DataFailCnt_S &
		AR_DataFailCnt);
}

/* a frame of one or more descriptors (AR_TxMore), not aggregated */
static void tx_frame(int q, struct ar5416_desc *first, struct ar5416_desc *last)
{
	const struct ieee80211_hdr *h = dma_va(first->ds_data);
	u16 sn = le16_to_cpu(h->seq_ctrl) >> 4;
	u32 s1 = AR_FrmXmitOK, s9 = (u32)sn << AR_SeqNum_S & AR_SeqNum;

	tx_check(q, first, first);
	/* (a deauthentication ends the AP's agreements: the next ones
	 * start afresh) */
	if ((first->ds_ctl0 & AR_FrameLen) >= 24 && ieee80211_is_deauth(h->frame_control))
		memset(g_agg.sb_on, 0, sizeof(g_agg.sb_on));
	if ((first->ds_ctl0 & AR_FrameLen) >= 24 && ieee80211_is_back_req(h->frame_control)) {
		const struct ieee80211_bar *bar = (const void *)h;
		int tid = (le16_to_cpu(bar->control) & IEEE80211_BAR_CTRL_TID_INFO_MASK) >>
			  IEEE80211_BAR_CTRL_TID_INFO_SHIFT;
		u16 ssn = le16_to_cpu(bar->start_seq_num) >> 4;

		g_agg.bars++;
		if (g_agg.perm_set && g_agg.perm_tid == tid &&
		    ((ssn - g_agg.perm_seq) & (IEEE80211_SEQ_MAX - 1)) >= 1 &&
		    ((ssn - g_agg.perm_seq) & (IEEE80211_SEQ_MAX - 1)) < IEEE80211_SEQ_MAX / 2) {
			g_agg.perm_bar = true;
			g_agg.perm_set = false;
		}
	} else if (ieee80211_is_data_qos(h->frame_control) &&
		   !is_multicast_ether_addr(h->addr1)) {
		int tid = *ieee80211_get_qos_ctl((struct ieee80211_hdr *)h) & 15;

		/* a single MPDU of an agreement: acknowledged normally */
		if (sb_agreement(tid)) {
			bool lost = sb_perm_lost(tid, sn);

			g_agg.singles++;
			sb_mpdu(tid, h, lost);
			if (lost)
				s1 = tx_all_tries_failed(first, &s9);
		}
	}
	tx_status(q, last, 0, s1, s9);
}

#define A9_MAX_SUB 64

/* An aggregate (AR_IsAggr): subframes of one descriptor or more each, the
 * first and the middle ones with AR_MoreAggr and the delimiters that pad
 * them, the first with the aggregate's length and the rate series; the
 * status (BlockAck bitmap from the starting sequence number, the TID) in
 * the last descriptor of the last subframe. */
static u32 tx_aggr(int q, u32 d)
{
	struct ar5416_desc *sf[A9_MAX_SUB], *sl[A9_MAX_SUB];
	struct ar5416_desc *a0 = dma_va(d);
	const struct ieee80211_hdr *h0 = dma_va(a0->ds_data);
	const struct cs_ba *ba = NULL;
	u32 al = 0, alen = (a0->ds_ctl6 & AR_AggrLen) >> AR_AggrLen_S;
	u32 la = d, ba_lo = 0, ba_hi = 0, s1, s9;
	int n = 0, tid = -1, lost1;
	u16 ssn = 0;
	bool any_rx = false;

	for (;;) {
		struct ar5416_desc *f = dma_va(la), *l = f;

		if (n == A9_MAX_SUB) {
			m_err("QCU %d: aggregate of more than %d subframes", q, A9_MAX_SUB);
			break;
		}
		if (!(f->ds_ctl1 & AR_IsAggr))
			m_err("QCU %d: subframe %d of an aggregate without AR_IsAggr", q, n);
		while (l->ds_ctl1 & AR_TxMore) {
			la = l->ds_link;
			if (!la) {
				m_err("QCU %d: subframe continues past the end of the chain", q);
				return 0;
			}
			l = dma_va(la);
		}
		sf[n] = f;
		sl[n++] = l;
		if (!(f->ds_ctl1 & AR_MoreAggr))
			break;
		la = l->ds_link;
		if (!la) {
			m_err("QCU %d: aggregate continues past the end of the chain", q);
			return 0;
		}
	}
	if (n < 2)
		m_err("QCU %d: aggregate of %d subframe", q, n);
	if (a0->ds_ctl1 & AR_NoAck)
		m_err("QCU %d: aggregate without acknowledgement", q);
	if (q == ATH9K_NUM_TX_QUEUES - 1)
		m_err("aggregate on the beacon queue");
	/* rate series of HT rates only */
	for (int s = 0; s < 4; s++) {
		u8 r = (a0->ds_ctl3 >> (8 * s)) & 0xff;
		u32 t = (a0->ds_ctl2 >> (16 + 4 * s)) & 0xf;

		if (t && !(r & 0x80))
			m_err("QCU %d: aggregate with legacy rate 0x%02x in series %d", q, r, s);
	}
	for (int i = 0; i < n; i++) {
		const struct ieee80211_hdr *h = dma_va(sf[i]->ds_data);
		u32 fl = sf[i]->ds_ctl0 & AR_FrameLen;
		u32 nd = (sf[i]->ds_ctl6 & AR_PadDelim) >> AR_PadDelim_S;
		u32 need = ATH_AGGR_GET_NDELIM(fl);
		u8 *qc;

		tx_check(q, sf[i], a0);
		if (fl < 24 || !ieee80211_is_data_qos(h->frame_control) ||
		    !ether_addr_equal(h->addr1, h0->addr1)) {
			m_err("QCU %d: subframe %d is no QoS data to %pM", q, i, h0->addr1);
			return la;
		}
		qc = ieee80211_get_qos_ctl((struct ieee80211_hdr *)h);
		if (tid < 0)
			tid = qc[0] & 15;
		if ((qc[0] & 15) != tid)
			m_err("QCU %d: aggregate of TIDs %d and %d", q, tid, qc[0] & 15);
		if (qc[0] & IEEE80211_QOS_CTL_ACK_POLICY_MASK)
			m_err("QCU %d: subframe %d with ack policy 0x%x", q, i,
			      qc[0] & IEEE80211_QOS_CTL_ACK_POLICY_MASK);
		/* the delimiters the hardware needs after a subframe:
		 * the minimum length, and the key search of the next */
		if ((sf[i]->ds_ctl0 & AR_DestIdxValid) &&
		    (R(AR_KEYTABLE_TYPE((sf[i]->ds_ctl1 & AR_DestIdx) >> AR_DestIdx_S)) & 7) !=
			    AR_KEYTABLE_TYPE_CLR)
			need += ATH_AGGR_ENCRYPTDELIM;
		if (i < n - 1 && nd < need)
			m_err("QCU %d: subframe %d of %u bytes padded with %u delimiters, needs %u",
			      q, i, fl, nd, need);
		al += ATH_AGGR_DELIM_SZ + fl;
		if (i < n - 1)
			al += ((4 - (ATH_AGGR_DELIM_SZ + fl) % 4) % 4) + nd * ATH_AGGR_DELIM_SZ;
	}
	if (al != alen)
		m_err("QCU %d: aggregate length %u, the subframes make %u", q, alen, al);
	if (tid < 0)
		return la;
	ba = sb_agreement(tid);
	if (!ba) {
		m_err("QCU %d: aggregate on TID %d without an agreement", q, tid);
		return la;
	}
	ssn = le16_to_cpu(h0->seq_ctrl) >> 4;
	if (n > ba->buf)
		m_err("QCU %d: aggregate of %d subframes, the agreement's window is %u",
		      q, n, ba->buf);
	g_agg.aggrs++;
	lost1 = (g_agg.aggrs % 4 == 1 && n >= 3) ? 1 : -1;
	if (g_agg.perm_armed && !g_agg.perm_set && n >= 3) {
		g_agg.perm_armed = false;
		g_agg.perm_set = true;
		g_agg.perm_tid = tid;
		g_agg.perm_seq = le16_to_cpu(((struct ieee80211_hdr *)dma_va(sf[2]->ds_data))->seq_ctrl) >> 4;
	}
	for (int i = 0; i < n; i++) {
		const struct ieee80211_hdr *h = dma_va(sf[i]->ds_data);
		u16 sn = le16_to_cpu(h->seq_ctrl) >> 4;
		u16 idx = (sn - ssn) & (IEEE80211_SEQ_MAX - 1);
		bool lost = sb_perm_lost(tid, sn) ||
			    (i == lost1 && !ieee80211_has_retry(h->frame_control));

		if (idx >= ba->buf)
			m_err("QCU %d: subframe %u outside the window %u+%u", q, sn, ssn,
			      ba->buf);
		g_agg.subframes++;
		sb_mpdu(tid, h, lost);
		if (!lost)
			any_rx = true;
	}
	/* the BlockAck: the AP's scoreboard from the starting sequence
	 * number (none when nothing arrived: the hardware's BlockAckReq
	 * retries end without one) */
	for (int k = 0; k < 64; k++)
		if (g_agg.sb[tid][(ssn + k) & (IEEE80211_SEQ_MAX - 1)] == SB_RX) {
			if (k < 32)
				ba_lo |= 1u << k;
			else
				ba_hi |= 1u << (k - 32);
		}
	s9 = ((u32)ssn << AR_SeqNum_S & AR_SeqNum) | (u32)tid << AR_TxTid_S;
	s1 = any_rx ? AR_FrmXmitOK : tx_all_tries_failed(a0, &s9);
	tx_status(q, sl[n - 1], any_rx ? AR_TxBaStatus : 0, s1, s9);
	if (any_rx) {
		sl[n - 1]->AR_BaBitmapLow = ba_lo;
		sl[n - 1]->AR_BaBitmapHigh = ba_hi;
	}
	return la;
}

static void tx_run(int q)
{
	u32 d = g_m.q_cur[q];
	int n = 0;

	if (!d && g_m.q_last[q])
		d = ((struct ar5416_desc *)dma_va(g_m.q_last[q]))->ds_link;
	while (d && n++ < 512) {
		struct ar5416_desc *a = dma_va(d), *last = a;
		u32 la = d;

		if (a->ds_txstatus9 & AR_TxDone) {
			/* (a held descriptor: its link only) */
			g_m.q_last[q] = d;
			d = a->ds_link;
			continue;
		}
		if (a->ds_ctl1 & AR_IsAggr) {
			if (!(a->ds_ctl1 & AR_MoreAggr))
				m_err("QCU %d: aggregate starts with its last subframe", q);
			la = tx_aggr(q, d);
			if (!la)
				break;
			g_m.q_last[q] = la;
			d = ((struct ar5416_desc *)dma_va(la))->ds_link;
			continue;
		}
		while (last->ds_ctl1 & AR_TxMore) {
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
	struct ath_hw *M = &g_rev;
	u32 v;

	(void)ctx;
	if (size != 4 || off >= A9_BAR)
		return 0;
	spin_lock_bh(&g_m.lock);
	v = g_m.reg[off / 4];
	if (off == AR_SREV(M)) {
		/* (the version field as the driver decodes it; PCIe:
		 * host mode bit clear) */
		v = 0xff | AR_SREV_VERSION_9285 << AR_SREV_TYPE2_S |
		    AR_SREV_REVISION_9285_12 << AR_SREV_REVISION2_S;
	} else if (off == AR_RTC_STATUS(M)) {
		v = AR_RTC_STATUS_ON;
	} else if (off >= AR5416_EEPROM_OFFSET &&
		   off < AR5416_EEPROM_OFFSET + 0x400 * 4) {
		/* the read starts the fetch of that word */
		g_m.ee_data = g_m.ee[(off - AR5416_EEPROM_OFFSET) >> AR5416_EEPROM_S];
		v = 0;
	} else if (off == AR_EEPROM_STATUS_DATA(M)) {
		v = g_m.ee_data; /* not busy, not protected */
	} else if (off == AR_PHY_AGC_CONTROL(M)) {
		/* calibration and noise floor done at once */
		v &= ~(AR_PHY_AGC_CONTROL_CAL | AR_PHY_AGC_CONTROL_NF);
	} else if (off == AR_PHY_RFBUS_GRANT) {
		v = AR_PHY_RFBUS_GRANT_EN;
	} else if (off == AR_Q_TXE || (off >= AR_QSTS(0) && off < AR_QSTS(A9_NQ))) {
		v = 0; /* every chain done */
	} else if (off == AR_ISR) {
		v = g_m.isr;
	} else if (off == AR_ISR_RAC) {
		v = g_m.isr;
		g_m.reg[AR_ISR_S0_S / 4] = g_m.s0;
		g_m.reg[AR_ISR_S1_S / 4] = g_m.s1;
		g_m.isr = g_m.s0 = g_m.s1 = 0;
	} else if (off == AR_ISR_S0) {
		v = g_m.s0;
	} else if (off == AR_ISR_S1) {
		v = g_m.s1;
	} else if (off == AR_ISR_S0_S || off == AR_ISR_S1_S) {
		g_m.reg[off / 4] = 0;
	} else if (off == AR_INTR_ASYNC_CAUSE(M)) {
		v = (g_m.isr & R(AR_IMR)) && (R(AR_IER) & AR_IER_ENABLE) ?
			    AR_INTR_MAC_IRQ : 0;
	} else if (off == AR_INTR_SYNC_CAUSE(M)) {
		v = 0;
	} else if (off == AR_TSF_L32) {
		v = (u32)(jiffies * 1000);
	} else if (off == AR_TSF_U32) {
		v = (u32)((jiffies * 1000ULL) >> 32);
	} else if (off == AR_SLP32_MODE) {
		v &= ~AR_SLP32_TSF_WRITE_STATUS;
	} else if (off == AR_CR) {
		v &= ~AR_CR_RXD;
	}
	spin_unlock_bh(&g_m.lock);
	return v;
}

static void m_write(void *ctx, u32 off, u32 v, int size)
{
	(void)ctx;
	if (size != 4 || off >= A9_BAR)
		return;
	spin_lock_bh(&g_m.lock);
	if (off == AR_ISR) {
		g_m.isr &= ~v; /* write one to clear */
	} else if (off == AR_ISR_S0) {
		g_m.s0 &= ~v;
	} else if (off == AR_ISR_S1) {
		g_m.s1 &= ~v;
	} else if (off >= AR_QTXDP(0) && off < AR_QTXDP(A9_NQ)) {
		g_m.reg[off / 4] = v;
		g_m.q_cur[(off - AR_QTXDP(0)) / 4] = v;
	} else if (off == AR_Q_TXE) {
		for (int q = 0; q < A9_NQ; q++)
			if (v & BIT(q))
				tx_run(q);
	} else if (off == AR_RXDP) {
		g_m.reg[off / 4] = v;
		g_m.rx_cur = v;
	} else if (off == AR_CR) {
		g_m.reg[off / 4] = v;
		g_m.cr_writes++;
		g_m.cr_last = v;
		if (v & AR_CR_RXD)
			g_m.rx_on = false;
		else if (v & AR_CR_RXE(&g_rev))
			g_m.rx_on = true;
	} else {
		g_m.reg[off / 4] = v;
	}
	spin_unlock_bh(&g_m.lock);
}

/* ---- receive ---- */

static bool rx_filter(const struct ieee80211_hdr *h)
{
	u32 f = R(AR_RX_FILTER);
	u8 sta[ETH_ALEN], bss[ETH_ALEN];

	put_unaligned_le32(R(AR_STA_ID0), sta);
	put_unaligned_le16((u16)R(AR_STA_ID1), sta + 4);
	put_unaligned_le32(R(AR_BSS_ID0), bss);
	put_unaligned_le16((u16)R(AR_BSS_ID1), bss + 4);
	if (ieee80211_is_beacon(h->frame_control))
		return (f & ATH9K_RX_FILTER_BEACON) ||
		       ((f & ATH9K_RX_FILTER_MYBEACON) &&
			ether_addr_equal(h->addr3, bss));
	if (is_broadcast_ether_addr(h->addr1))
		return f & ATH9K_RX_FILTER_BCAST;
	if (is_multicast_ether_addr(h->addr1))
		return f & ATH9K_RX_FILTER_MCAST;
	return (f & ATH9K_RX_FILTER_UCAST) && ether_addr_equal(h->addr1, sta);
}

static int a9_rx(void *ctx, const unsigned char *frame, int len,
		 const struct ieee80211_rx_status *st)
{
	const struct ieee80211_hdr *h = (const void *)frame;
	u16 fc = le16_to_cpu(h->frame_control);
	struct ar5416_desc *ds;
	u32 d, cap, status8 = AR_RxDone | AR_RxFrameOK;
	int hl, pad, out, k = -1;
	u8 *buf;

	(void)ctx;
	if (len < 24)
		return 1;
	spin_lock_bh(&g_m.lock);
	if (!g_m.rx_on || synth_freq() != st->freq) {
		if (cs_trace)
			kprintf("  [ar9285] frame 0x%04x on %u MHz not heard (RX %s, synthesizer %u MHz)\n",
				fc, st->freq, g_m.rx_on ? "on" : "off", synth_freq());
		g_m.rx_dropped_chan++;
		goto drop;
	}
	if (!rx_filter(h)) {
		if (cs_trace)
			kprintf("  [ar9285] frame 0x%04x filtered (filter 0x%x, STA_ID %08x %08x)\n",
				fc, R(AR_RX_FILTER), R(AR_STA_ID0), R(AR_STA_ID1));
		g_m.rx_dropped_filter++;
		goto drop;
	}
	d = g_m.rx_cur;
	if (!d && g_m.rx_last)
		d = ((struct ar5416_desc *)dma_va(g_m.rx_last))->ds_link;
	if (!d) {
		if (cs_trace)
			kprintf("  [ar9285] frame 0x%04x: no receive descriptor\n", fc);
		g_m.rx_noroom++;
		g_m.isr |= AR_ISR_RXEOL;
		goto drop;
	}
	ds = dma_va(d);
	if (ds->ds_rxstatus8 & AR_RxDone) {
		g_m.rx_noroom++;
		goto drop;
	}
	cap = ds->ds_ctl1 & 0xfff;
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
		 * software): a key cache miss, the frame goes up as it came */
		memcpy(buf + out, frame + hl, (size_t)(len - hl));
		out += len - hl;
		status8 |= AR_KeyMiss;
	} else if (fc & IEEE80211_FCTL_PROTECTED) {
		bool group = is_multicast_ether_addr(h->addr1);
		u64 pn;

		/* the key cache: the transmitter's pairwise entry, or the
		 * group key's index */
		if (!group)
			k = key_of(h->addr2);
		else
			k = 1; /* the key index the AP uses for the group */
		if (k >= 0 && (!key_ccm(k) ||
			       !(R(AR_KEYTABLE_MAC1(k)) & AR_KEYTABLE_VALID)))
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
			status8 |= AR_RxKeyIdxValid | (u32)k << AR_KeyIdx_S;
		else
			status8 |= AR_KeyMiss;
	} else {
		memcpy(buf + out, frame + hl, (size_t)(len - hl));
		out += len - hl;
	}
	put_unaligned_le32(~crc32_le(~0U, buf, (size_t)out), buf + out);
	out += 4;
	memset(&ds->u.rx, 0, sizeof(ds->u.rx));
	ds->ds_rxstatus0 = (u32)(st->freq < 5000 ? 0x1b : 0x0b) << 24 |
			   40 | 40 << 8;
	ds->ds_rxstatus1 = (u32)out & AR_DataLen;
	ds->ds_rxstatus2 = (u32)(jiffies * 1000);
	ds->ds_rxstatus4 = 40u << AR_RxRSSICombined_S | 40 | 40 << 8;
	ds->ds_rxstatus8 = status8;
	g_m.rx_last = d;
	g_m.rx_cur = ds->ds_link;
	/* RXDP follows the descriptor the device works on */
	g_m.reg[AR_RXDP / 4] = ds->ds_link ? ds->ds_link : d;
	/* (with interrupt mitigation the driver waits for the mitigation
	 * causes: the timers expire at once here) */
	g_m.isr |= AR_ISR_RXOK | AR_ISR_RXINTM | AR_ISR_RXMINTR;
	g_m.rx_frames++;
drop:
	spin_unlock_bh(&g_m.lock);
	return 1;
}

/* the interrupt line: the driver's handler while a cause is unmasked */
static void a9_pump(void *ctx)
{
	bool irq;

	(void)ctx;
	spin_lock_bh(&g_m.lock);
	irq = (g_m.isr & R(AR_IMR)) && (R(AR_IER) & AR_IER_ENABLE);
	spin_unlock_bh(&g_m.lock);
	if (irq && atht_irq_enabled()) {
		local_bh_disable();
		ath_isr(0, g_sc);
		local_bh_enable();
	}
}

static int a9_errors(void *ctx)
{
	(void)ctx;
	return g_m.errors;
}

/* ---- the EEPROM image ---- */

static void ee_build(void)
{
	struct ar5416_eeprom_4k e;
	u16 *w = (u16 *)&e, sum = 0;

	memset(&e, 0, sizeof(e));
	e.baseEepHeader.length = cpu_to_le16(sizeof(e));
	e.baseEepHeader.version = cpu_to_le16(AR5416_EEP_VER << 12 |
					      AR5416_EEP_MINOR_VER_19);
	e.baseEepHeader.opCapFlags = AR5416_OPFLAGS_11G;
	e.baseEepHeader.regDmn[0] = cpu_to_le16(0x10); /* FCC1_FCCA (US) */
	memcpy(e.baseEepHeader.macAddr, g_mac, ETH_ALEN);
	e.baseEepHeader.rxMask = 1;
	e.baseEepHeader.txMask = 1;
	e.baseEepHeader.deviceType = 5; /* PCIe */
	/* two PD gains, calibrated at three channels (ascending power
	 * detector curves as a calibrated card carries them) */
	e.modalHeader.xpdGain = 0x6;
	e.modalHeader.pdGainOverlap = 10;
	e.calFreqPier2G[0] = FREQ2FBIN(2412, 1);
	e.calFreqPier2G[1] = FREQ2FBIN(2437, 1);
	e.calFreqPier2G[2] = FREQ2FBIN(2472, 1);
	for (int c = 0; c < AR5416_EEP4K_MAX_CHAINS; c++)
		for (int p = 0; p < AR5416_EEP4K_NUM_2G_CAL_PIERS; p++)
			for (int g = 0; g < AR5416_EEP4K_NUM_PD_GAINS; g++)
				for (int i = 0; i < AR5416_PD_GAIN_ICEPTS; i++) {
					e.calPierData2G[c][p].pwrPdg[g][i] =
						(u8)(g * 16 + i * 8);
					e.calPierData2G[c][p].vpdPdg[g][i] =
						(u8)(20 + g * 30 + i * 40);
				}
	for (int i = 0; i < AR5416_EEP4K_NUM_2G_CCK_TARGET_POWERS; i++) {
		e.calTargetPowerCck[i].bChannel = i ? AR5416_BCHAN_UNUSED :
						      FREQ2FBIN(2412, 1);
		memset(e.calTargetPowerCck[i].tPow2x, 34,
		       sizeof(e.calTargetPowerCck[i].tPow2x));
	}
	for (int i = 0; i < AR5416_EEP4K_NUM_2G_20_TARGET_POWERS; i++) {
		e.calTargetPower2G[i].bChannel = i ? AR5416_BCHAN_UNUSED :
						     FREQ2FBIN(2412, 1);
		memset(e.calTargetPower2G[i].tPow2x, 30,
		       sizeof(e.calTargetPower2G[i].tPow2x));
		e.calTargetPower2GHT20[i].bChannel = e.calTargetPower2G[i].bChannel;
		memset(e.calTargetPower2GHT20[i].tPow2x, 28,
		       sizeof(e.calTargetPower2GHT20[i].tPow2x));
	}
	for (int i = 0; i < AR5416_EEP4K_NUM_2G_40_TARGET_POWERS; i++) {
		e.calTargetPower2GHT40[i].bChannel = i ? AR5416_BCHAN_UNUSED :
						       FREQ2FBIN(2412, 1);
		memset(e.calTargetPower2GHT40[i].tPow2x, 26,
		       sizeof(e.calTargetPower2GHT40[i].tPow2x));
	}
	/* the checksum makes the XOR of the words 0xffff */
	for (size_t i = 0; i < sizeof(e) / 2; i++)
		sum ^= le16_to_cpu(w[i]);
	e.baseEepHeader.checksum = cpu_to_le16(sum ^ 0xffff);
	memset(g_m.ee, 0xff, sizeof(g_m.ee));
	g_m.ee[AR5416_EEPROM_MAGIC_OFFSET] = AR5416_EEPROM_MAGIC;
	memcpy(&g_m.ee[64], &e, sizeof(e));
}

/* ---- the bus ---- */

static void a9_cachesize(struct ath_common *common, int *csz)
{
	(void)common;
	*csz = 16;
}

/* the EEPROM through its PCI window, as the PCI bus code reads it */
static bool a9_eeprom_read(struct ath_common *common, u32 off, u16 *data)
{
	struct ath_hw *ah = common->ah;

	common->ops->read(ah, AR5416_EEPROM_OFFSET + (off << AR5416_EEPROM_S));
	if (!ath9k_hw_wait(ah, AR_EEPROM_STATUS_DATA(ah),
			   AR_EEPROM_STATUS_DATA_BUSY |
				   AR_EEPROM_STATUS_DATA_PROT_ACCESS,
			   0, AH_WAIT_TIMEOUT))
		return false;
	*data = MS(common->ops->read(ah, AR_EEPROM_STATUS_DATA(ah)),
		   AR_EEPROM_STATUS_DATA_VAL);
	return true;
}

static const struct ath_bus_ops g_bus = {
	.ath_bus_type = ATH_PCI,
	.read_cachesize = a9_cachesize,
	.eeprom_read = a9_eeprom_read,
};

/* ===========================================================================
 * The test
 * ======================================================================== */

static struct cs_dev g_cs;
static void a9_check_assoc(void *ctx);

static void a9_bringup(void)
{
	struct ieee80211_hw *hw;
	struct ath_hw *ah;
	int ret;

	spin_lock_init(&g_m.lock);
	g_rev.hw_version.macVersion = AR_SREV_VERSION_9285;
	g_rev.hw_version.macRev = AR_SREV_REVISION_9285_12;
	ee_build();
	g_bar = kzalloc(A9_BAR, GFP_KERNEL);
	T_ASSERT(g_bar);
	hmmio_register(g_bar, A9_BAR, m_read, m_write, NULL);
	device_initialize(&g_dev);
	dev_set_name(&g_dev, "ath9k-ar9285");
	T_EQ(dma_set_mask_and_coherent(&g_dev, DMA_BIT_MASK(32)), 0);
	ath9k_fill_chanctx_ops();
	hw = ieee80211_alloc_hw(sizeof(struct ath_softc), &ath9k_ops);
	T_ASSERT(hw);
	SET_IEEE80211_DEV(hw, &g_dev);
	g_sc = hw->priv;
	g_sc->hw = hw;
	g_sc->dev = &g_dev;
	g_sc->mem = g_bar;
	g_sc->irq = 0;
	ret = ath9k_init_device(0x002B, g_sc, &g_bus);
	if (ret)
		kprintf("  ath9k_init_device: %d (model errors %d: %s)\n", ret,
			g_m.errors, g_m.err);
	T_EQ(ret, 0);
	ah = g_sc->sc_ah;
	T_ASSERT(AR_SREV_9285(ah));
	T_ASSERT(ether_addr_equal(ath9k_hw_common(ah)->macaddr, g_mac));
	T_ASSERT(hw->wiphy->bands[NL80211_BAND_2GHZ]);
	T_ASSERT(!hw->wiphy->bands[NL80211_BAND_5GHZ]);
	T_EQ(g_m.errors, 0);
	g_cs.name = "AR9285";
	g_cs.hw = hw;
	g_cs.ndev = atht_first_netdev(hw);
	T_ASSERT(g_cs.ndev);
	g_cs.pump = a9_pump;
	g_cs.rx = a9_rx;
	g_cs.fw_errors = a9_errors;
	g_cs.netif_count = atht_netif_count;
	g_cs.connected = a9_check_assoc;
	g_cs.ampdu = 1;
	cs_attach(&g_cs);
	T_EQ(g_m.errors, 0);
	/* (an idle interface: the driver puts the chip to sleep with its
	 * receive DMA stopped until there is something to do) */
	kprintf("  AR9285: receive %s while idle (%d writes of AR_CR)\n",
		g_m.rx_on ? "on" : "stopped", g_m.cr_writes);
	kprintf("  AR9285: up on %u MHz, %d channels\n", synth_freq(),
		hw->wiphy->bands[NL80211_BAND_2GHZ]->n_channels);
}

/* the state of the card once associated */
static const struct cs_ap *g_ap;
static int g_assoc_checks;

static void a9_check_assoc(void *ctx)
{
	const struct cs_ap *ap = g_ap;
	struct ath_softc *sc = g_sc;
	u8 bss[ETH_ALEN];
	u32 aid = (R(AR_BSS_ID1) & AR_BSS_ID1_AID) >> 16;
	struct ieee80211_channel *c;

	put_unaligned_le32(R(AR_BSS_ID0), bss);
	put_unaligned_le16((u16)R(AR_BSS_ID1), bss + 4);
	T_ASSERT(ether_addr_equal(bss, ap->addr));
	T_EQ(aid, 1);
	T_EQ(R(AR_BEACON_PERIOD), TU_TO_USEC(100));
	T_EQ(R(AR_DTIM_PERIOD), 2 * TU_TO_USEC(100));
	/* the AP's EDCA parameters on each AC's queue (VO 3/7/2, BE
	 * 15/1023/3) */
	{
		int vo = sc->tx.txq_map[IEEE80211_AC_VO]->axq_qnum;
		int be = sc->tx.txq_map[IEEE80211_AC_BE]->axq_qnum;
		u32 v = R(AR_DLCL_IFS(vo)), b = R(AR_DLCL_IFS(be));

		T_EQ(v & AR_D_LCL_IFS_CWMIN, 3);
		T_EQ((v & AR_D_LCL_IFS_CWMAX) >> 10, 7);
		T_EQ((v & AR_D_LCL_IFS_AIFS) >> 20, 2);
		T_EQ(b & AR_D_LCL_IFS_CWMIN, 15);
		T_EQ((b & AR_D_LCL_IFS_CWMAX) >> 10, 1023);
		T_EQ((b & AR_D_LCL_IFS_AIFS) >> 20, 3);
	}
	/* the TX power limit: the channel's (net80211's power level) */
	c = ieee80211_get_channel(sc->hw->wiphy, ap->freq);
	T_ASSERT(c);
	if (ath9k_hw_regulatory(sc->sc_ah)->power_limit != 2 * c->max_power)
		kprintf("  AR9285: power limit %u half-dBm, the channel allows %d dBm\n",
			ath9k_hw_regulatory(sc->sc_ah)->power_limit, c->max_power);
	T_EQ(ath9k_hw_regulatory(sc->sc_ah)->power_limit, 2 * c->max_power);
	/* the subframe the AP never receives: the driver's software
	 * retries end, a BlockAckReq moves the AP's window past it */
	for (int t = 0; t < 2000 && g_agg.perm_set; t += 5)
		cs_run_ms(5);
	if (g_agg.perm_set)
		kprintf("  AR9285: subframe %u of TID %d still pending after %d tries (%d BARs)\n",
			g_agg.perm_seq, g_agg.perm_tid, g_agg.perm_tries, g_agg.bars);
	T_ASSERT(!g_agg.perm_set);
	(void)ctx;
	g_assoc_checks++;
}

void ath9kt_connect(void)
{
	struct cs_ap *ap = &cs_ap24;
	int d0, h0, k0;

	if (!g_sc)
		a9_bringup();
	d0 = g_m.tx_data_ap;
	h0 = g_m.tx_data_ap_ht;
	k0 = g_m.tx_data_ap_key;
	g_ap = ap;
	g_assoc_checks = 0;
	memset(&g_agg, 0, sizeof(g_agg));
	g_agg.perm_armed = true;
	/* a scan first: what the radio heard */
	T_EQ(cs_scan(), 0);
	kprintf("  AR9285: scan: %d frames received (dropped: %d off channel, %d filtered, %d no descriptor), AP heard %d times, synthesizer %u MHz, RX %s, filter 0x%x\n",
		g_m.rx_frames, g_m.rx_dropped_chan, g_m.rx_dropped_filter,
		g_m.rx_noroom, ap->probes, synth_freq(), g_m.rx_on ? "on" : "off",
		R(AR_RX_FILTER));
	cs_connection(ap);
	T_EQ(g_assoc_checks, 1);
	T_EQ(g_m.errors, 0);
	kprintf("  AR9285: %d frames sent, %d received; %d data frames to the AP (%d at HT rates, %d through the key cache); dropped: %d off channel, %d filtered, %d no descriptor\n",
		g_m.tx_frames, g_m.rx_frames, g_m.tx_data_ap - d0,
		g_m.tx_data_ap_ht - h0, g_m.tx_data_ap_key - k0,
		g_m.rx_dropped_chan, g_m.rx_dropped_filter, g_m.rx_noroom);
	/* protected data went through the key cache, at HT rates
	 * (minstrel_ht with the HT AP) */
	T_ASSERT(g_m.tx_data_ap_key - k0 > 0);
	T_ASSERT(g_m.tx_data_ap_ht - h0 > 0);
	T_EQ(g_m.rx_noroom, 0);
	/* the A-MPDU session (the AP accepted ADDBA): aggregates completed
	 * by their BlockAck bitmaps, lost subframes retried, the one never
	 * received given up with a BlockAckReq */
	kprintf("  AR9285: A-MPDU: %d aggregates of %d subframes, %d single MPDUs, %d lost, %d retransmitted, subframe %u given up after %d tries, %d BARs\n",
		g_agg.aggrs, g_agg.subframes, g_agg.singles, g_agg.lost,
		g_agg.retried, g_agg.perm_seq, g_agg.perm_tries, g_agg.bars);
	T_ASSERT(g_agg.aggrs > 0);
	T_ASSERT(g_agg.retried > 0);
	T_ASSERT(g_agg.perm_bar);
	T_ASSERT(g_agg.perm_tries >= 2);
	g_agg.perm_armed = false;
	/* and again: the state left behind by the disconnection; then
	 * WPA3-Personal (the driver offers management frame protection) */
	cs_connection(ap);
	T_EQ(g_assoc_checks, 2);
	T_ASSERT(cs_can_sae());
	cs_connection_sae(ap);
	T_EQ(g_assoc_checks, 3);
	T_EQ(g_m.errors, 0);
	T_EQ(g_m.rx_noroom, 0);
}

/* The AP declines ADDBA, then leaves it unanswered: the session ends
 * (status, or the response timer), the data keeps flowing without
 * A-MPDU (conn_sim's checks), nothing aggregated. */
void ath9kt_connect_noba(void)
{
	static const enum cs_addba modes[] = { CS_ADDBA_DECLINE, CS_ADDBA_SILENT };

	if (!g_sc)
		a9_bringup();
	for (unsigned int i = 0; i < ARRAY_SIZE(modes); i++) {
		int a0 = g_agg.aggrs, d0 = cs_delba_rx(), q0 = cs_addba_requests();

		g_ap = &cs_ap24;
		g_assoc_checks = 0;
		g_agg.perm_armed = false;
		cs_set_addba(modes[i]);
		cs_connection(&cs_ap24);
		T_EQ(g_assoc_checks, 1);
		T_EQ(g_agg.aggrs, a0);
		T_ASSERT(cs_addba_requests() > q0);
		/* a declined request ends quietly; every one the AP never
		 * answered is ended by the station with a DELBA when its
		 * response timer runs out (its own stop, as initiator) --
		 * except one still waiting when the connection ends, which
		 * goes with the station without a DELBA */
		if (modes[i] == CS_ADDBA_SILENT) {
			int delbas = cs_delba_rx() - d0;
			int asked = cs_addba_requests() - q0;

			T_ASSERT(delbas >= asked - 1 && delbas <= asked);
		} else {
			T_EQ(cs_delba_rx() - d0, 0);
		}
		T_EQ(g_m.errors, 0);
	}
	cs_set_addba(CS_ADDBA_ACCEPT);
}


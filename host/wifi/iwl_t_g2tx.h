/* The transmit side of the fake Intel firmware for the op modes on the
 * gen2 transport (mvm with the new TX API, mld), shared by
 * host/wifi/iwl_t_mvm.c and host/wifi/iwl_t_mld.c (included after their
 * firmware state; they define fw_assert(), fw_queue_notif(), g_trans,
 * g_fw.lock, G2_N_STA, G2_STA_USED(id), G2_STA_ADDR(id), G2_STA_MFP(id)
 * and G2_RATE, the rate the firmware reports in the op mode's format).
 * g2_tx/g2_reclaim/g2_alloc/g2_flush/g2_run/g2_sta_removed run under
 * g_fw.lock; g2_rx, g2_free and g2_reset take it themselves.
 *
 * The queues the driver allocates (SCD_QUEUE_CONFIG: one per station and
 * TID) hold the frames in TFD order.  The firmware sends what a queue
 * holds at every pump: frames one by one, each answered with TX_CMD
 * (frame count 1, the queue's read pointer after it as SSN), and once a
 * block ack session of the station's TID runs, as A-MPDUs answered with
 * BA_NOTIF (the TFD index the frames before it are done up to).  These
 * devices run the sessions in the firmware (TX_AMPDU_SETUP_IN_HW): the
 * firmware sends the ADDBA request itself (with the first protected QoS
 * data of a TID, encrypted when the station uses MFP), takes the AP's
 * response off the air before the host sees it, gives up after a second
 * without one, and moves the AP's window with a BlockAckReq when it
 * gives a frame up.  Every fourth A-MPDU of three frames or more loses
 * its second frame on the first try (sent again in the next one); one
 * frame can be armed to be never received: after G2_TRIES A-MPDUs it is
 * sent alone and reported failed.  Frames a flush drops are reported by
 * the read pointers of the TXPATH_FLUSH response.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef HOST_WIFI_IWL_T_G2TX_H
#define HOST_WIFI_IWL_T_G2TX_H

#include "kernel/ke/timer.h"

#define G2_NQ 512
#define G2_RING 256
#define G2_TRIES 3

enum { G2_FREE, G2_PEND, G2_DONE };
enum { G2S_NONE, G2S_PENDING, G2S_ON, G2S_REFUSED };

struct g2_ent {
	u8 st, tries;
	bool qos_data, mcast, prot;
	u16 seq;
	u8 ra[ETH_ALEN];
	struct sk_buff *skb;
};
struct g2_q {
	bool used;
	u32 sta_mask;
	u8 tid;
	u16 wr, rd, trd; /* write, firmware done, transport reclaim */
	struct g2_ent e[G2_RING];
};
struct g2_sess {
	u8 state, token;
	u16 ssn, buf;
	u64 t_req; /* (the timer wheel's simulated ticks) */
};

static struct {
	struct g2_q q[G2_NQ];
	struct g2_sess s[G2_N_STA][IWL_MAX_TID_COUNT];
	int singles, aggrs, frames, lost, retried, failed, bas, addba, addba_ok,
	    addba_refused, addba_timeout, bars;
	bool perm_armed, perm_set;
	int perm_q;
	u16 perm_i;
	/* the AP's ADDBA responses and DELBAs also go up to the host (a
	 * firmware that does not filter them) */
	bool pass_up;
} g2;

static int g2_sta_of(u32 mask)
{
	for (int s = 0; s < G2_N_STA; s++)
		if (mask & BIT(s))
			return s;
	return -1;
}

static void g2_reset(void)
{
	/* (the device stopped: what its queues held is freed) */
	for (int q = 0; q < G2_NQ; q++)
		for (int i = 0; i < G2_RING; i++)
			if (g2.q[q].e[i].skb) {
				iwl_op_mode_free_skb(g_trans->op_mode, g2.q[q].e[i].skb);
				g2.q[q].e[i].skb = NULL;
			}
	memset(g2.q, 0, sizeof(g2.q));
	memset(g2.s, 0, sizeof(g2.s));
}

/* SCD_QUEUE_CONFIG (add): a queue of one station's TID */
static int g2_alloc(u32 sta_mask, u8 tid)
{
	for (int q = 4; q < G2_NQ; q++)
		if (!g2.q[q].used) {
			memset(&g2.q[q], 0, sizeof(g2.q[q]));
			g2.q[q].used = true;
			g2.q[q].sta_mask = sta_mask;
			g2.q[q].tid = tid;
			return q;
		}
	return -ENOSPC;
}

/* the queue freed (the transport unmaps what it still holds) */
static void g2_free(int q)
{
	struct sk_buff *skbs[G2_RING];
	int n = 0;

	if (q < 0 || q >= G2_NQ)
		return;
	spin_lock_bh(&g_fw.lock);
	if (!g2.q[q].used)
		fw_assert("queue %d freed while not allocated", q);
	for (u16 i = g2.q[q].trd; i != g2.q[q].wr; i = (i + 1) % G2_RING)
		if (g2.q[q].e[i].skb) {
			skbs[n++] = g2.q[q].e[i].skb;
			g2.q[q].e[i].skb = NULL;
		}
	g2.q[q].used = false;
	spin_unlock_bh(&g_fw.lock);
	while (n-- > 0)
		iwl_op_mode_free_skb(g_trans->op_mode, skbs[n]);
}

/* a frame on a queue (the unit checked queue, station, key, channel) */
static void g2_tx(int q, struct sk_buff *skb)
{
	struct g2_q *Q = &g2.q[q];
	struct g2_ent *e = &Q->e[Q->wr];
	const struct ieee80211_hdr *h = (const void *)skb->data;

	if ((Q->wr + 1) % G2_RING == Q->trd) {
		fw_assert("queue %d full", q);
		return;
	}
	memset(e, 0, sizeof(*e));
	e->st = G2_PEND;
	e->skb = skb;
	if (skb->len >= 24) {
		e->qos_data = ieee80211_is_data_qos(h->frame_control) && skb->len >= 26;
		e->mcast = is_multicast_ether_addr(h->addr1);
		e->prot = ieee80211_has_protected(h->frame_control);
		e->seq = le16_to_cpu(h->seq_ctrl) >> 4;
		memcpy(e->ra, h->addr1, ETH_ALEN);
		if (e->qos_data && !e->mcast &&
		    (*ieee80211_get_qos_ctl((struct ieee80211_hdr *)h) & 15) != Q->tid &&
		    Q->tid < IWL_MAX_TID_COUNT)
			fw_assert("queue %d of TID %u: QoS data of TID %u", q, Q->tid,
				  *ieee80211_get_qos_ctl((struct ieee80211_hdr *)h) & 15);
	}
	Q->wr = (Q->wr + 1) % G2_RING;
}

/* reclaim: the TFDs before `ssn' are done */
static void g2_reclaim(int q, int ssn, struct sk_buff_head *skbs)
{
	struct g2_q *Q = &g2.q[q];
	u16 last = (u16)ssn % G2_RING;

	if (q < 0 || q >= G2_NQ)
		return;
	if ((last - Q->trd + G2_RING) % G2_RING > (Q->rd - Q->trd + G2_RING) % G2_RING) {
		fw_assert("reclaim of queue %d up to %u: done only up to %u", q, last, Q->rd);
		return;
	}
	for (; Q->trd != last; Q->trd = (Q->trd + 1) % G2_RING) {
		struct g2_ent *e = &Q->e[Q->trd];

		if (e->skb)
			__skb_queue_tail(skbs, e->skb);
		e->skb = NULL;
		e->st = G2_FREE;
	}
}

static void g2_advance(struct g2_q *Q)
{
	while (Q->rd != Q->wr && Q->e[Q->rd].st == G2_DONE)
		Q->rd = (Q->rd + 1) % G2_RING;
}

/* TX_CMD for one frame (frame count 1), the read pointer after it */
static void g2_tx_resp(int q, struct g2_ent *e, int sta, bool ok)
{
	u8 b[sizeof(struct iwl_tx_resp) + 4];
	struct iwl_tx_resp *r = (void *)b;

	memset(b, 0, sizeof(b));
	r->frame_count = 1;
	r->failure_frame = ok ? 0 : 15;
	r->initial_rate = cpu_to_le32(G2_RATE);
	r->seq_ctl = cpu_to_le16(e->seq << 4);
	r->ra_tid = (u8)((sta < 0 ? 0 : sta) << 4 | (g2.q[q].tid & 0x0f));
	r->tx_queue = cpu_to_le16(q);
	r->status.status = cpu_to_le16(ok ? TX_STATUS_SUCCESS : TX_STATUS_FAIL_LONG_LIMIT);
	put_unaligned_le32(g2.q[q].rd, b + sizeof(*r));
	fw_queue_notif(LEGACY_GROUP, TX_CMD, b, sizeof(b));
}

/* the firmware's own frames to the AP (ADDBA request, BlockAckReq) */
static void g2_fw_frame(int sta, const u8 *ra, u16 stype, const u8 *body, int n)
{
	u8 f[24 + IEEE80211_CCMP_HDR_LEN + 64];
	struct ieee80211_hdr *h = (void *)f;
	bool prot = stype == IEEE80211_STYPE_ACTION && G2_STA_MFP(sta);
	int hl = stype == IEEE80211_STYPE_BACK_REQ ? 16 : 24, o = hl;

	memset(f, 0, sizeof(f));
	h->frame_control = cpu_to_le16((stype == IEEE80211_STYPE_BACK_REQ ?
					IEEE80211_FTYPE_CTL : IEEE80211_FTYPE_MGMT) |
				       stype | (prot ? IEEE80211_FCTL_PROTECTED : 0));
	memcpy(h->addr1, ra, ETH_ALEN);
	memcpy(h->addr2, cs_sta_addr(), ETH_ALEN);
	if (hl == 24)
		memcpy(h->addr3, ra, ETH_ALEN);
	if (prot)
		o += IEEE80211_CCMP_HDR_LEN;
	memcpy(f + o, body, (size_t)n);
	cs_fw_tx(f, o + n, prot);
}

static void g2_send_bar(int sta, const u8 *ra, u8 tid, u16 ssn)
{
	u8 b[4];

	put_unaligned_le16(IEEE80211_BAR_CTRL_ACK_POLICY_NORMAL |
			   IEEE80211_BAR_CTRL_CBMTID_COMPRESSED_BA |
			   (u16)tid << IEEE80211_BAR_CTRL_TID_INFO_SHIFT, b);
	put_unaligned_le16((u16)(ssn << 4), b + 2);
	g2.bars++;
	g2_fw_frame(sta, ra, IEEE80211_STYPE_BACK_REQ, b, 4);
}

static void g2_start_session(int sta, u8 tid, struct g2_ent *e)
{
	struct g2_sess *s = &g2.s[sta][tid];
	u8 b[9];

	s->state = G2S_PENDING;
	s->token++;
	s->ssn = (e->seq + 1) & IEEE80211_SN_MASK;
	s->t_req = timer_ticks();
	b[0] = WLAN_CATEGORY_BACK;
	b[1] = WLAN_ACTION_ADDBA_REQ;
	b[2] = s->token;
	put_unaligned_le16(IEEE80211_ADDBA_PARAM_POLICY_MASK | (u16)tid << 2 |
			   64 << 6, b + 3);
	put_unaligned_le16(0, b + 5);
	put_unaligned_le16((u16)(s->ssn << 4), b + 7);
	g2.addba++;
	g2_fw_frame(sta, e->ra, IEEE80211_STYPE_ACTION, b, sizeof(b));
}

/* A frame from the air before the host sees it: the AP's answer to the
 * firmware's ADDBA request, or its DELBA of such a session, is the
 * firmware's (true: taken). */
static bool g2_rx(const u8 *frame, int len, const struct ieee80211_rx_status *st)
{
	const struct ieee80211_hdr *h = (const void *)frame;
	const u8 *b = frame + 24;
	int n = len - 24, sta = -1;
	u8 tid;

	if (len < 26 || !ieee80211_is_action(h->frame_control) ||
	    !ether_addr_equal(h->addr1, cs_sta_addr()))
		return false;
	if (ieee80211_has_protected(h->frame_control)) {
		if (!(st->flag & RX_FLAG_DECRYPTED))
			return false;
		if (!(st->flag & RX_FLAG_IV_STRIPPED)) {
			b += IEEE80211_CCMP_HDR_LEN;
			n -= IEEE80211_CCMP_HDR_LEN;
		}
		if (!(st->flag & RX_FLAG_MIC_STRIPPED))
			n -= IEEE80211_CCMP_MIC_LEN;
	}
	if (n < 2 || b[0] != WLAN_CATEGORY_BACK)
		return false;
	spin_lock_bh(&g_fw.lock);
	for (int i = 0; i < G2_N_STA; i++)
		if (G2_STA_USED(i) && ether_addr_equal(G2_STA_ADDR(i), h->addr2))
			sta = i;
	if (sta < 0) {
		spin_unlock_bh(&g_fw.lock);
		return false;
	}
	if (b[1] == WLAN_ACTION_ADDBA_RESP && n >= 9) {
		u16 status = get_unaligned_le16(b + 3), capab = get_unaligned_le16(b + 5);
		struct g2_sess *s;

		tid = (capab & IEEE80211_ADDBA_PARAM_TID_MASK) >> 2;
		s = &g2.s[sta][tid & 7];
		if (tid >= IWL_MAX_TID_COUNT || s->state != G2S_PENDING || b[2] != s->token) {
			spin_unlock_bh(&g_fw.lock);
			return true; /* (not ours any more: dropped) */
		}
		if (status == WLAN_STATUS_SUCCESS) {
			s->state = G2S_ON;
			s->buf = min_t(u16, 64, (capab & IEEE80211_ADDBA_PARAM_BUF_SIZE_MASK) >> 6);
			if (!s->buf)
				s->buf = 64;
			g2.addba_ok++;
		} else {
			s->state = G2S_REFUSED;
			g2.addba_refused++;
		}
		spin_unlock_bh(&g_fw.lock);
		return !g2.pass_up;
	}
	if (b[1] == WLAN_ACTION_DELBA && n >= 6) {
		u16 params = get_unaligned_le16(b + 2);

		tid = (params & IEEE80211_DELBA_PARAM_TID_MASK) >> 12;
		/* the recipient ends a session we originated */
		if (!(params & IEEE80211_DELBA_PARAM_INITIATOR_MASK) &&
		    tid < IWL_MAX_TID_COUNT) {
			g2.s[sta][tid].state = G2S_REFUSED;
			spin_unlock_bh(&g_fw.lock);
			return !g2.pass_up;
		}
	}
	spin_unlock_bh(&g_fw.lock);
	return false;
}

/* the station is gone from the firmware: its sessions with it */
static void g2_sta_removed(int sta)
{
	if (sta >= 0 && sta < G2_N_STA)
		memset(g2.s[sta], 0, sizeof(g2.s[sta]));
	for (int q = 0; q < G2_NQ; q++)
		if (g2.q[q].used && (g2.q[q].sta_mask & BIT(sta)) && g2.q[q].rd != g2.q[q].wr)
			fw_assert("station %d removed with frames in its queue %d", sta, q);
}

/* TXPATH_FLUSH: what the station's queues of the TIDs hold is dropped */
static void g2_flush(int sta, u16 tid_mask, struct iwl_tx_path_flush_cmd_rsp *rsp)
{
	int n = 0;

	memset(rsp, 0, sizeof(*rsp));
	rsp->sta_id = cpu_to_le16(sta);
	for (int q = 0; q < G2_NQ; q++) {
		struct g2_q *Q = &g2.q[q];
		u8 t = Q->tid == IWL_MGMT_TID ? IWL_MAX_TID_COUNT : Q->tid;

		if (!Q->used || !(Q->sta_mask & BIT(sta)) || !(tid_mask & BIT(t)))
			continue;
		if (n == IWL_TX_FLUSH_QUEUE_RSP) {
			fw_assert("TXPATH_FLUSH of more than %d queues", n);
			break;
		}
		rsp->queues[n].tid = cpu_to_le16(Q->tid);
		rsp->queues[n].queue_num = cpu_to_le16(q);
		rsp->queues[n].read_before_flush = cpu_to_le16(Q->rd);
		for (u16 i = Q->rd; i != Q->wr; i = (i + 1) % G2_RING)
			Q->e[i].st = G2_DONE;
		Q->rd = Q->wr;
		rsp->queues[n].read_after_flush = cpu_to_le16(Q->rd);
		n++;
	}
	rsp->num_flushed_queues = cpu_to_le16(n);
}

static void g2_ba_notif(int q, int sta, int txed, int done)
{
	u8 b[sizeof(struct iwl_compressed_ba_notif) + sizeof(struct iwl_compressed_ba_tfd)];
	struct iwl_compressed_ba_notif *ba = (void *)b;

	memset(b, 0, sizeof(b));
	ba->flags = cpu_to_le32(IWL_MVM_BA_RESP_TX_AGG);
	ba->sta_id = (u8)sta;
	ba->txed = cpu_to_le16(txed);
	ba->done = cpu_to_le16(done);
	ba->tx_rate = cpu_to_le32(G2_RATE);
	ba->tfd_cnt = cpu_to_le16(1);
	ba->ra_tid_cnt = cpu_to_le16(1);
	ba->tfd[0].q_num = cpu_to_le16(q);
	ba->tfd[0].tfd_index = cpu_to_le16(g2.q[q].rd);
	ba->tfd[0].scd_queue = (u8)q;
	ba->tfd[0].tid = g2.q[q].tid;
	g2.bas++;
	fw_queue_notif(LEGACY_GROUP, BA_NOTIF, b, sizeof(b));
}

/* the firmware sends what the queues hold */
static void g2_run(void)
{
	for (int q = 0; q < G2_NQ; q++) {
		struct g2_q *Q = &g2.q[q];
		int sta = g2_sta_of(Q->sta_mask);
		struct g2_sess *s = sta >= 0 && Q->tid < IWL_MAX_TID_COUNT ?
				    &g2.s[sta][Q->tid] : NULL;
		u16 idx[64];
		int n = 0, acked = 0, lost1;

		if (!Q->used)
			continue;
		/* (the response timer runs whether or not frames wait) */
		if (s && s->state == G2S_PENDING &&
		    timer_ticks() - s->t_req >= timer_ms_to_ticks(1000)) {
			s->state = G2S_REFUSED;
			g2.addba_timeout++;
		}
		if (Q->rd == Q->wr)
			continue;
		/* frames given up: out alone once more, reported failed;
		 * the AP's window moved past them */
		for (u16 i = Q->rd; i != Q->wr; i = (i + 1) % G2_RING) {
			struct g2_ent *e = &Q->e[i];

			if (e->st != G2_PEND || e->tries < G2_TRIES)
				continue;
			g2.failed++;
			e->st = G2_DONE;
			if (g2.perm_set && g2.perm_q == q && g2.perm_i == i)
				g2.perm_set = false;
			g2_advance(Q);
			g2_tx_resp(q, e, sta, false);
			g2_send_bar(sta, e->ra, Q->tid, (e->seq + 1) & IEEE80211_SN_MASK);
		}
		if (!s || s->state != G2S_ON) {
			/* one by one */
			for (u16 i = Q->rd; i != Q->wr; i = (i + 1) % G2_RING) {
				struct g2_ent *e = &Q->e[i];

				if (e->st != G2_PEND)
					continue;
				e->st = G2_DONE;
				g2.singles++;
				g2_advance(Q);
				g2_tx_resp(q, e, sta, true);
				if (s && s->state == G2S_NONE && e->qos_data && !e->mcast &&
				    e->prot && Q->tid < IWL_MAX_TID_COUNT &&
				    G2_STA_USED(sta))
					g2_start_session(sta, Q->tid, e);
			}
			continue;
		}
		/* A-MPDUs within the agreement's window */
		for (u16 i = Q->rd; i != Q->wr && n < s->buf; i = (i + 1) % G2_RING) {
			struct g2_ent *e = &Q->e[i];

			if (e->st != G2_PEND)
				continue;
			if (n && ((e->seq - Q->e[idx[0]].seq) & IEEE80211_SN_MASK) >= s->buf)
				break;
			idx[n++] = i;
		}
		if (!n)
			continue;
		if (n == 1 && !(g2.perm_set && g2.perm_q == q && g2.perm_i == idx[0])) {
			struct g2_ent *e = &Q->e[idx[0]];

			if (e->tries)
				g2.retried++;
			e->st = G2_DONE;
			g2.singles++;
			g2_advance(Q);
			g2_tx_resp(q, e, sta, true);
			continue;
		}
		g2.aggrs++;
		lost1 = (g2.aggrs % 4 == 1 && n >= 3) ? 1 : -1;
		if (g2.perm_armed && n >= 3) {
			g2.perm_armed = false;
			g2.perm_set = true;
			g2.perm_q = q;
			g2.perm_i = idx[2];
		}
		for (int k = 0; k < n; k++) {
			struct g2_ent *e = &Q->e[idx[k]];
			bool lost = (g2.perm_set && g2.perm_q == q && g2.perm_i == idx[k]) ||
				    (k == lost1 && !e->tries);

			if (!e->qos_data || e->mcast)
				fw_assert("queue %d: frame without QoS or to a group in an A-MPDU", q);
			g2.frames++;
			if (e->tries)
				g2.retried++;
			e->tries++;
			if (e->skb)
				cs_fw_ampdu_subframe(e->skb->data, (int)e->skb->len);
			if (lost) {
				g2.lost++;
				continue;
			}
			e->st = G2_DONE;
			acked++;
		}
		g2_advance(Q);
		g2_ba_notif(q, sta, n, acked);
	}
}

/* The AP (the recipient) ends the firmware's session of `tid' with a
 * DELBA; the frame goes through the unit's receive path (`rx': the
 * cs_dev hook; 0 returned: up to the stack as it is). */
static void g2_ap_delba(const struct cs_ap *ap, u8 tid, struct ieee80211_hw *hw,
			int (*rx)(void *, const unsigned char *, int,
				  const struct ieee80211_rx_status *))
{
	u8 f[24 + 6];
	struct ieee80211_hdr *h = (void *)f;
	struct ieee80211_rx_status st = {};
	sk_buff_t *skb;

	memset(f, 0, sizeof(f));
	h->frame_control = cpu_to_le16(IEEE80211_FTYPE_MGMT | IEEE80211_STYPE_ACTION);
	memcpy(h->addr1, cs_sta_addr(), ETH_ALEN);
	memcpy(h->addr2, ap->addr, ETH_ALEN);
	memcpy(h->addr3, ap->addr, ETH_ALEN);
	f[24] = WLAN_CATEGORY_BACK;
	f[25] = WLAN_ACTION_DELBA;
	put_unaligned_le16((u16)tid << 12, f + 26);
	put_unaligned_le16(WLAN_REASON_QSTA_LEAVE_QBSS, f + 28);
	st.freq = ap->freq;
	st.band = ap->five_ghz ? NL80211_BAND_5GHZ : NL80211_BAND_2GHZ;
	st.signal = -40;
	if (rx(NULL, f, sizeof(f), &st))
		return;
	skb = dev_alloc_skb(sizeof(f) + 64);
	T_ASSERT(skb);
	skb_put_data(skb, f, sizeof(f));
	memcpy(IEEE80211_SKB_RXCB(skb), &st, sizeof(st));
	local_bh_disable();
	ieee80211_rx_napi(hw, NULL, skb, NULL);
	local_bh_enable();
}

#endif

/* LikeOS net80211 -- power save.
 *
 * AP side (the stations of an AP interface doze):
 *   A station dozes when its frames carry the PM bit (or the driver says
 *   so: ieee80211_sta_ps_transition for AP_LINK_PS hardware).  While it
 *   dozes its intermediate TX queues are held (tx.c does not give their
 *   frames to the driver), frames without a TXQ wait in sta->ps_tx_buf[ac],
 *   and its bit in the traffic indication map (TIM) of the beacon is set
 *   while anything waits.  A PS-Poll releases one frame (MoreData when
 *   more wait), a frame on a trigger-enabled AC of a U-APSD station starts
 *   a service period (up to max SP frames of the delivery-enabled ACs, the
 *   last one with EOSP, or a QoS null frame with EOSP when nothing waits),
 *   a frame without PM wakes it (everything goes out, the TXQs run).
 *   Group frames wait for the next DTIM beacon while any station dozes
 *   (HOST_BROADCAST_PS_BUFFERING: in ps->bc_buf, fetched by the driver
 *   with ieee80211_get_buffered_bc after the beacon; otherwise marked
 *   SEND_AFTER_DTIM for the driver's after-DTIM queue).  Held frames older
 *   than STA_TX_BUFFER_EXPIRE are dropped by local->sta_cleanup.
 * Client side (our station interface dozes; hardware with SUPPORTS_PS but
 * without SUPPORTS_DYNAMIC_PS -- firmware power save only sees
 * vif->cfg.ps, mlme.c):
 *   With one associated, authorized client interface and power save
 *   wanted, the radio dozes (IEEE80211_CONF_PS) after the dynamic timeout
 *   without data, announced to the AP with a PM=1 null frame
 *   (PS_NULLFUNC_STACK; with TX status the radio dozes only once the AP
 *   acknowledged it).  Data to send wakes it (PM=0 null frame, the queues
 *   stopped meanwhile), the TIM of a beacon naming our AID wakes it (or,
 *   without a dynamic timeout, PS-Polls fetch the frames one at a time
 *   while the AP sets MoreData).  An AP interface on the radio keeps it
 *   awake.  U-APSD as a client is negotiated (mlme.c) for hardware that
 *   runs the service periods itself (IEEE80211_VIF_SUPPORTS_UAPSD).
 * SMPS: ieee80211_request_smps (driver) / the power save state choose
 *   our spatial multiplexing power save mode; the AP learns it from an
 *   SM Power Save action frame and the channel context's RX chains follow.
 *
 * Locking: PS state changes of a station run in the receive path
 * (softirq, RCU) or under the wiphy lock; the TIM bitmap and its counters
 * under local->tim_lock (bh); the held-frame queues have their own locks.
 * Client power save state (hw.conf.flags) changes under the wiphy lock
 * (works), the data path only reads it.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "ieee80211_i.h"

/* TIDs of each AC (VO, VI, BE, BK) and the WMM QoS info bit of the AC */
static const u8 n80211_ac_tids[IEEE80211_NUM_ACS][2] = {
	{ 6, 7 }, { 4, 5 }, { 0, 3 }, { 1, 2 },
};
static const u8 n80211_ac_qos_bit[IEEE80211_NUM_ACS] = {
	IEEE80211_WMM_IE_STA_QOSINFO_AC_VO, IEEE80211_WMM_IE_STA_QOSINFO_AC_VI,
	IEEE80211_WMM_IE_STA_QOSINFO_AC_BE, IEEE80211_WMM_IE_STA_QOSINFO_AC_BK,
};

/* the ACs whose frames a U-APSD service period delivers (AC bit mask) */
static u8 n80211_delivery_acs(struct sta_info *sta)
{
	u8 acs = 0;

	for (int ac = 0; ac < IEEE80211_NUM_ACS; ac++)
		if (sta->sta.uapsd_queues & n80211_ac_qos_bit[ac])
			acs |= BIT(ac);
	return acs;
}

/* the ACs a PS-Poll (and the TIM) is about: all, or the ones that are not
 * delivery-enabled when only some are */
static u8 n80211_legacy_acs(struct sta_info *sta)
{
	u8 d = n80211_delivery_acs(sta);

	if (d == BIT(IEEE80211_NUM_ACS) - 1)
		return d;
	return (u8)((BIT(IEEE80211_NUM_ACS) - 1) & ~d);
}

static int n80211_tid_ac(int tid)
{
	if (tid >= IEEE80211_NUM_TIDS)
		return IEEE80211_AC_VO; /* the management TXQ */
	return ieee80211_ac_from_tid(tid);
}

/* ===========================================================================
 * AP: the TIM
 * ======================================================================== */

void ieee80211_ps_init_ps_data(struct ps_data *ps)
{
	memset(ps->tim, 0, sizeof(ps->tim));
	skb_queue_head_init(&ps->bc_buf);
	atomic_set(&ps->num_sta_ps, 0);
	ps->dtim_count = 0;
	ps->dtim_bc_mc = false;
}

void ieee80211_ps_purge_ps_data(struct ieee80211_local *local,
				struct ps_data *ps)
{
	ieee80211_purge_tx_queue(&local->hw, &ps->bc_buf);
	spin_lock_bh(&local->tim_lock);
	memset(ps->tim, 0, sizeof(ps->tim));
	ps->dtim_bc_mc = false;
	spin_unlock_bh(&local->tim_lock);
}

static bool n80211_txq_has_frames(struct ieee80211_txq *txq)
{
	struct txq_info *txqi;

	if (!txq)
		return false;
	txqi = to_txq_info(txq);
	return !skb_queue_empty(&txqi->queue) || !skb_queue_empty(&txqi->frags);
}

/* frames wait for the station on the ACs in acs */
static bool n80211_sta_has_buffered(struct sta_info *sta, u8 acs)
{
	for (int ac = 0; ac < IEEE80211_NUM_ACS; ac++) {
		if (!(acs & BIT(ac)))
			continue;
		if (!skb_queue_empty(&sta->ps_tx_buf[ac]))
			return true;
		for (int i = 0; i < 2; i++) {
			int tid = n80211_ac_tids[ac][i];

			if (n80211_txq_has_frames(sta->sta.txq[tid]) ||
			    test_bit(tid, &sta->driver_buffered_tids))
				return true;
		}
		if (ac == IEEE80211_AC_VO &&
		    n80211_txq_has_frames(sta->sta.txq[IEEE80211_NUM_TIDS]))
			return true;
	}
	return false;
}

void sta_info_recalc_tim(struct sta_info *sta)
{
	struct ieee80211_local *local = sta->local;
	struct ieee80211_sub_if_data *sdata = sta->sdata;
	struct ps_data *ps;
	bool indicate, changed = false;
	u16 aid = sta->sta.aid;

	/* the stations of an AP's VLANs share its TIM */
	if (!n80211_is_ap_or_vlan(sdata) || !sdata->bss || !aid ||
	    aid > IEEE80211_MAX_AID)
		return;
	ps = &sdata->bss->ps;
	indicate = test_sta_flag(sta, WLAN_STA_INSERTED) &&
		   (test_sta_flag(sta, WLAN_STA_PS_STA) ||
		    test_sta_flag(sta, WLAN_STA_PS_DRIVER)) &&
		   n80211_sta_has_buffered(sta, n80211_legacy_acs(sta));
	spin_lock_bh(&local->tim_lock);
	if (indicate != sta->tim_set) {
		if (indicate)
			ps->tim[aid / 8] |= (u8)BIT(aid % 8);
		else
			ps->tim[aid / 8] &= (u8)~BIT(aid % 8);
		sta->tim_set = indicate;
		changed = true;
	}
	spin_unlock_bh(&local->tim_lock);
	if (changed && sta->uploaded)
		drv_set_tim(local, &sta->sta, indicate);
}

/* The TIM element of a beacon: DTIM count and period, the bitmap control
 * (bit 0: group frames follow this DTIM beacon; bits 1-7: the offset of the
 * partial virtual bitmap in byte pairs) and the partial virtual bitmap
 * from the first to the last non-zero byte (802.11-2020 9.4.2.5). */
void ieee80211_ps_beacon_tim(struct ieee80211_sub_if_data *sdata,
			     struct ps_data *ps, sk_buff_t *skb,
			     bool is_template)
{
	struct ieee80211_local *local = sdata->local;
	u8 period = sdata->vif.bss_conf.dtim_period ?
			    sdata->vif.bss_conf.dtim_period : 1;
	int first = -1, last = -1, n1, i;
	bool group;
	u8 *tim;

	spin_lock_bh(&local->tim_lock);
	if (ps->dtim_count >= period)
		ps->dtim_count = 0;
	if (!is_template) {
		if (ps->dtim_count == 0)
			ps->dtim_count = period - 1;
		else
			ps->dtim_count--;
	}
	group = ps->dtim_count == 0 && !skb_queue_empty(&ps->bc_buf);
	if (!is_template)
		ps->dtim_bc_mc = group;
	if (atomic_read(&ps->num_sta_ps) > 0) {
		for (i = 0; i < (int)sizeof(ps->tim); i++) {
			if (!ps->tim[i])
				continue;
			if (first < 0)
				first = i;
			last = i;
		}
	}
	tim = skb_put(skb, 5);
	tim[0] = WLAN_EID_TIM;
	tim[2] = (u8)ps->dtim_count;
	tim[3] = period;
	if (first >= 0) {
		n1 = first & ~1; /* the offset is in byte pairs */
		tim[4] = (u8)(n1 | (group ? 1 : 0));
		skb_put_data(skb, ps->tim + n1, (unsigned int)(last - n1 + 1));
		tim[1] = (u8)(3 + last - n1 + 1);
	} else {
		tim[4] = group ? 1 : 0;
		*(u8 *)skb_put(skb, 1) = 0;
		tim[1] = 4;
	}
	spin_unlock_bh(&local->tim_lock);
}

/* ===========================================================================
 * AP: group frames for the DTIM
 * ======================================================================== */

void ieee80211_ps_mc_buffer_or_flag(struct ieee80211_sub_if_data *sdata,
				    sk_buff_t *skb, bool *consumed)
{
	struct ieee80211_local *local = sdata->local;
	struct ps_data *ps = &sdata->bss->ps; /* an AP VLAN: its AP's */
	struct ieee80211_tx_info *info = IEEE80211_SKB_CB(skb);

	*consumed = false;
	if (!atomic_read(&ps->num_sta_ps) ||
	    (info->flags & IEEE80211_TX_CTL_NO_PS_BUFFER))
		return;
	if (ieee80211_hw_check(&local->hw, HOST_BROADCAST_PS_BUFFERING)) {
		if (skb_queue_len(&ps->bc_buf) >= N80211_PS_BC_BUF_MAX)
			ieee80211_free_txskb(&local->hw, skb_dequeue(&ps->bc_buf));
		skb_queue_tail(&ps->bc_buf, skb);
		*consumed = true;
		return;
	}
	info->flags |= IEEE80211_TX_CTL_SEND_AFTER_DTIM;
	if (sdata->vif.cab_queue != IEEE80211_INVAL_HW_QUEUE)
		info->hw_queue = sdata->vif.cab_queue;
}

struct sk_buff *ieee80211_get_buffered_bc(struct ieee80211_hw *hw,
					  struct ieee80211_vif *vif)
{
	struct ieee80211_local *local = hw_to_local(hw);
	struct ieee80211_sub_if_data *sdata = vif_to_sdata(vif);
	struct ieee80211_sub_if_data *tx_sdata;
	struct ps_data *ps;
	sk_buff_t *skb;

	if (vif->type != NL80211_IFTYPE_AP)
		return NULL;
	ps = &sdata->u.ap.ps;
	if (!READ_ONCE(ps->dtim_bc_mc))
		return NULL;
	for (;;) {
		skb = skb_dequeue(&ps->bc_buf);
		if (!skb) {
			WRITE_ONCE(ps->dtim_bc_mc, false);
			return NULL;
		}
		if (!skb_queue_empty(&ps->bc_buf) && skb->len >= 24) {
			struct ieee80211_hdr *hdr = (void *)skb->data;

			hdr->frame_control |= cpu_to_le16(IEEE80211_FCTL_MOREDATA);
		}
		/* a frame of one of the AP's VLANs: the VLAN's group key;
		 * the driver sees the AP's vif */
		tx_sdata = sdata;
		if (skb->dev && skb->dev->ieee80211_ptr) {
			struct ieee80211_sub_if_data *v =
				IEEE80211_DEV_TO_SUB_IF(skb->dev);

			if (v->vif.type == NL80211_IFTYPE_AP_VLAN &&
			    v->bss == &sdata->u.ap &&
			    ieee80211_sdata_running(v))
				tx_sdata = v;
		}
		if (!ieee80211_tx_prepare_for_driver(tx_sdata, NULL, skb)) {
			IEEE80211_SKB_CB(skb)->control.vif = vif;
			return skb;
		}
		ieee80211_free_txskb(&local->hw, skb);
		(void)local;
	}
}
EXPORT_SYMBOL(ieee80211_get_buffered_bc);

/* ===========================================================================
 * AP: stations dozing and waking
 * ======================================================================== */

/* A dozing station's held frames (ps_tx_buf) are counted for the whole
 * device: a client that never wakes, or many of them, cannot make the AP
 * hold more than TOTAL_MAX_TX_BUFFER frames. */
static sk_buff_t *n80211_ps_buf_get(struct ieee80211_local *local,
				    struct sk_buff_head *q)
{
	sk_buff_t *skb = skb_dequeue(q);

	if (skb)
		atomic_dec(&local->total_ps_buffered);
	return skb;
}

static void n80211_ps_buf_drop_all(struct ieee80211_local *local,
				   struct sk_buff_head *q)
{
	sk_buff_t *skb;

	while ((skb = n80211_ps_buf_get(local, q)))
		ieee80211_free_txskb(&local->hw, skb);
}

void ieee80211_ps_sta_init(struct sta_info *sta)
{
	for (int ac = 0; ac < IEEE80211_NUM_ACS; ac++) {
		skb_queue_head_init(&sta->ps_tx_buf[ac]);
		atomic_set(&sta->airtime_pending[ac], 0);
	}
}

/* the station leaves: its held frames and its TIM bit go */
void ieee80211_ps_sta_purge(struct sta_info *sta)
{
	struct ieee80211_local *local = sta->local;
	struct ieee80211_sub_if_data *sdata = sta->sdata;

	if (test_and_clear_sta_flag(sta, WLAN_STA_PS_STA) &&
	    n80211_is_ap_or_vlan(sdata) && sdata->bss)
		atomic_dec(&sdata->bss->ps.num_sta_ps);
	clear_sta_flag(sta, WLAN_STA_PS_DRIVER);
	clear_sta_flag(sta, WLAN_STA_PS_DELIVER);
	clear_sta_flag(sta, WLAN_STA_SP);
	for (int ac = 0; ac < IEEE80211_NUM_ACS; ac++)
		n80211_ps_buf_drop_all(local, &sta->ps_tx_buf[ac]);
	sta->driver_buffered_tids = 0;
	/* called once the station is no longer inserted: the bit goes */
	sta_info_recalc_tim(sta);
}

bool ieee80211_ps_txq_blocked(struct sta_info *sta)
{
	return test_sta_flag(sta, WLAN_STA_PS_STA) ||
	       test_sta_flag(sta, WLAN_STA_PS_DRIVER) ||
	       test_sta_flag(sta, WLAN_STA_PS_DELIVER);
}

/* a frame without a TXQ for a dozing station: held (true) */
bool ieee80211_ps_buffer_frame(struct ieee80211_sub_if_data *sdata,
			       struct sta_info *sta, sk_buff_t *skb)
{
	struct ieee80211_local *local = sdata->local;
	struct ieee80211_tx_info *info = IEEE80211_SKB_CB(skb);
	struct ieee80211_hdr *hdr = (void *)skb->data;
	int ac;

	if (!sta || !n80211_is_ap_or_vlan(sdata) || skb->len < 24)
		return false;
	if ((info->flags & IEEE80211_TX_CTL_NO_PS_BUFFER) ||
	    (info->control.flags & IEEE80211_TX_CTRL_PS_RESPONSE))
		return false;
	if (!ieee80211_ps_txq_blocked(sta))
		return false;
	if (ieee80211_is_mgmt(hdr->frame_control) &&
	    !ieee80211_is_bufferable_mmpdu(skb))
		return false;
	ac = skb->queue_mapping < IEEE80211_NUM_ACS ? skb->queue_mapping :
						      IEEE80211_AC_BE;
	/* Full (this station's queue, or what the device holds in all):
	 * the oldest frame of this station makes room, and without one
	 * the new frame is dropped. */
	if (skb_queue_len(&sta->ps_tx_buf[ac]) >= STA_MAX_TX_BUFFER ||
	    atomic_read(&local->total_ps_buffered) >= TOTAL_MAX_TX_BUFFER) {
		sk_buff_t *old = n80211_ps_buf_get(local, &sta->ps_tx_buf[ac]);

		if (!old) {
			ieee80211_free_txskb(&local->hw, skb);
			return true;
		}
		ieee80211_free_txskb(&local->hw, old);
	}
	info->control.enqueue_time =
		(codel_time_t)(ktime_get_ns() >> CODEL_SHIFT);
	atomic_inc(&local->total_ps_buffered);
	skb_queue_tail(&sta->ps_tx_buf[ac], skb);
	sta_info_recalc_tim(sta);
	if (!timer_pending(&local->sta_cleanup))
		mod_timer(&local->sta_cleanup,
			  jiffies + STA_INFO_CLEANUP_INTERVAL);
	return true;
}

static void n80211_sta_ps_start(struct sta_info *sta)
{
	struct ieee80211_sub_if_data *sdata = sta->sdata;
	struct ieee80211_local *local = sdata->local;

	if (WARN_ON_ONCE(!sdata->bss))
		return;
	if (test_and_set_sta_flag(sta, WLAN_STA_PS_STA))
		return;
	atomic_inc(&sdata->bss->ps.num_sta_ps);
	sta->ps_start = jiffies;
	if (!ieee80211_hw_check(&local->hw, AP_LINK_PS))
		drv_sta_notify(local, sdata, STA_NOTIFY_SLEEP, &sta->sta);
	sta_info_recalc_tim(sta);
}

/* everything held goes out; the TXQs run again */
static void n80211_sta_ps_deliver_wakeup(struct sta_info *sta)
{
	struct ieee80211_sub_if_data *sdata = sta->sdata;
	struct ieee80211_local *local = sdata->local;
	sk_buff_t *skb;

	clear_sta_flag(sta, WLAN_STA_SP);
	clear_sta_flag(sta, WLAN_STA_PS_DELIVER);
	if (test_and_clear_sta_flag(sta, WLAN_STA_PS_STA) && sdata->bss)
		atomic_dec(&sdata->bss->ps.num_sta_ps);
	if (!ieee80211_hw_check(&local->hw, AP_LINK_PS))
		drv_sta_notify(local, sdata, STA_NOTIFY_AWAKE, &sta->sta);
	for (int ac = 0; ac < IEEE80211_NUM_ACS; ac++) {
		while ((skb = n80211_ps_buf_get(local, &sta->ps_tx_buf[ac]))) {
			if (ieee80211_tx_prepare_for_driver(sdata, sta, skb)) {
				ieee80211_free_txskb(&local->hw, skb);
				continue;
			}
			ieee80211_tx_to_driver(local, sta, skb);
		}
	}
	sta_info_recalc_tim(sta);
	for (int i = 0; i < (int)ARRAY_SIZE(sta->sta.txq); i++)
		if (n80211_txq_has_frames(sta->sta.txq[i]))
			schedule_and_wake_txq(local,
					      to_txq_info(sta->sta.txq[i]));
}

static void n80211_sta_ps_end(struct sta_info *sta)
{
	if (test_sta_flag(sta, WLAN_STA_PS_DRIVER)) {
		/* the driver still holds frames for it: deliver when it
		 * lets go (ieee80211_sta_block_awake) */
		set_sta_flag(sta, WLAN_STA_PS_DELIVER);
		return;
	}
	n80211_sta_ps_deliver_wakeup(sta);
}

/* A null response: nothing waits (PS-Poll) or the end of an empty
 * service period (U-APSD, QoS null frame with EOSP). */
static void n80211_send_null_response(struct sta_info *sta, int tid,
				      enum ieee80211_frame_release_type reason,
				      bool more_data)
{
	struct ieee80211_sub_if_data *sdata = sta->sdata;
	struct ieee80211_local *local = sdata->local;
	struct ieee80211_qos_hdr *nullfunc;
	struct ieee80211_tx_info *info;
	bool qos = sta->sta.wme;
	int size = sizeof(*nullfunc);
	sk_buff_t *skb;
	__le16 fc;

	if (qos) {
		fc = cpu_to_le16(IEEE80211_FTYPE_DATA | IEEE80211_STYPE_QOS_NULLFUNC |
				 IEEE80211_FCTL_FROMDS);
	} else {
		size -= 2;
		fc = cpu_to_le16(IEEE80211_FTYPE_DATA | IEEE80211_STYPE_NULLFUNC |
				 IEEE80211_FCTL_FROMDS);
	}
	if (more_data)
		fc |= cpu_to_le16(IEEE80211_FCTL_MOREDATA);
	skb = dev_alloc_skb(local->tx_headroom + size);
	if (!skb)
		return;
	skb_reserve(skb, local->tx_headroom);
	skb->dev = sdata->dev;
	nullfunc = skb_put_zero(skb, size);
	nullfunc->frame_control = fc;
	memcpy(nullfunc->addr1, sta->sta.addr, ETH_ALEN);
	memcpy(nullfunc->addr2, sdata->vif.addr, ETH_ALEN);
	memcpy(nullfunc->addr3, sdata->vif.addr, ETH_ALEN);
	if (qos) {
		u16 qc = (u16)(tid & IEEE80211_QOS_CTL_TID_MASK);

		if (reason == IEEE80211_FRAME_RELEASE_UAPSD)
			qc |= IEEE80211_QOS_CTL_EOSP;
		nullfunc->qos_ctrl = cpu_to_le16(qc);
	}
	skb->priority = (u32)tid;
	skb->queue_mapping = (u16)ieee80211_ac_from_tid(tid);
	info = IEEE80211_SKB_CB(skb);
	memset(info, 0, sizeof(*info));
	info->flags = IEEE80211_TX_CTL_NO_PS_BUFFER |
		      IEEE80211_TX_CTL_REQ_TX_STATUS |
		      IEEE80211_TX_INTFL_DONT_ENCRYPT;
	if (reason == IEEE80211_FRAME_RELEASE_UAPSD)
		info->flags |= IEEE80211_TX_STATUS_EOSP;
	info->control.flags = IEEE80211_TX_CTRL_PS_RESPONSE;
	info->control.vif = &sdata->vif;
	info->hw_queue = sdata->vif.hw_queue[skb->queue_mapping];
	drv_allow_buffered_frames(local, sta, BIT(tid), 1, reason, false);
	if (ieee80211_tx_prepare_for_driver(sdata, sta, skb)) {
		ieee80211_free_txskb(&local->hw, skb);
		return;
	}
	ieee80211_tx_to_driver(local, sta, skb);
}

/* Release frames to a dozing station: n at most (PS-Poll 1, a service
 * period max SP or all) from the ACs in acs, highest AC first, per AC the
 * queued frames before the held ones (they are older). */
static void n80211_ps_deliver(struct sta_info *sta, u8 acs, int n,
			      enum ieee80211_frame_release_type reason,
			      int trigger_tid)
{
	struct ieee80211_sub_if_data *sdata = sta->sdata;
	struct ieee80211_local *local = sdata->local;
	struct sk_buff_head frames;
	u16 tids = 0, driver_tids = 0;
	bool more = false;
	sk_buff_t *skb;
	int count = 0;

	__skb_queue_head_init(&frames);
	for (int ac = 0; ac < IEEE80211_NUM_ACS && count < n; ac++) {
		int qlist[3] = { n80211_ac_tids[ac][0], n80211_ac_tids[ac][1],
				 ac == IEEE80211_AC_VO ? IEEE80211_NUM_TIDS : -1 };

		if (!(acs & BIT(ac)))
			continue;
		for (int i = 0; i < 3 && count < n; i++) {
			struct ieee80211_txq *txq;

			if (qlist[i] < 0)
				continue;
			txq = sta->sta.txq[qlist[i]];
			if (!txq)
				continue;
			while (count < n &&
			       (skb = ieee80211_tx_dequeue_ps(&local->hw, txq))) {
				__skb_queue_tail(&frames, skb);
				if (qlist[i] < IEEE80211_NUM_TIDS)
					tids |= BIT(qlist[i]);
				count++;
			}
		}
		while (count < n &&
		       (skb = n80211_ps_buf_get(local, &sta->ps_tx_buf[ac]))) {
			if (ieee80211_tx_prepare_for_driver(sdata, sta, skb)) {
				ieee80211_free_txskb(&local->hw, skb);
				continue;
			}
			__skb_queue_tail(&frames, skb);
			tids |= BIT(n80211_ac_tids[ac][0]);
			count++;
		}
	}
	more = n80211_sta_has_buffered(sta, acs);
	for (int t = 0; t < IEEE80211_NUM_TIDS; t++)
		if (test_bit(t, &sta->driver_buffered_tids) &&
		    (acs & BIT(n80211_tid_ac(t))))
			driver_tids |= BIT(t);

	if (!count) {
		if (driver_tids) {
			/* the driver holds them: let it release */
			if (reason == IEEE80211_FRAME_RELEASE_UAPSD)
				set_sta_flag(sta, WLAN_STA_SP);
			drv_release_buffered_frames(local, sta, driver_tids,
						    n, reason, false);
		} else {
			n80211_send_null_response(sta, trigger_tid, reason,
						  false);
		}
		sta_info_recalc_tim(sta);
		return;
	}
	if (reason == IEEE80211_FRAME_RELEASE_UAPSD) {
		set_sta_flag(sta, WLAN_STA_SP);
		sta->sp_start = jiffies;
	}
	drv_allow_buffered_frames(local, sta, tids, count, reason, more);
	while ((skb = __skb_dequeue(&frames))) {
		struct ieee80211_tx_info *info = IEEE80211_SKB_CB(skb);
		struct ieee80211_hdr *hdr = (void *)skb->data;
		bool last = skb_queue_empty(&frames);

		info->flags |= IEEE80211_TX_CTL_NO_PS_BUFFER;
		info->control.flags |= IEEE80211_TX_CTRL_PS_RESPONSE;
		/* MoreData and EOSP are outside the CCMP/GCMP AAD (masked):
		 * they may change after encryption */
		if ((!last || more) && skb->len >= 24)
			hdr->frame_control |= cpu_to_le16(IEEE80211_FCTL_MOREDATA);
		if (last && reason == IEEE80211_FRAME_RELEASE_UAPSD) {
			if (ieee80211_is_data_qos(hdr->frame_control) &&
			    skb->len >= ieee80211_hdrlen(hdr->frame_control)) {
				*ieee80211_get_qos_ctl(hdr) |= IEEE80211_QOS_CTL_EOSP;
				info->flags |= IEEE80211_TX_STATUS_EOSP |
					       IEEE80211_TX_CTL_REQ_TX_STATUS;
				ieee80211_tx_to_driver(local, sta, skb);
			} else {
				/* the period ends with a QoS null frame */
				ieee80211_tx_to_driver(local, sta, skb);
				n80211_send_null_response(sta, trigger_tid,
							  reason, more);
			}
			continue;
		}
		ieee80211_tx_to_driver(local, sta, skb);
	}
	sta_info_recalc_tim(sta);
}

static void n80211_uapsd_trigger(struct sta_info *sta, int tid)
{
	static const int max_sp_frames[4] = { 128, 2, 4, 6 };
	u8 acs = n80211_delivery_acs(sta);

	if (!acs)
		return;
	/* one service period at a time (a lost EOSP status ends it late) */
	if (test_sta_flag(sta, WLAN_STA_SP) &&
	    time_before(jiffies, sta->sp_start + HZ / 10))
		return;
	n80211_ps_deliver(sta, acs, max_sp_frames[sta->sta.max_sp & 3],
			  IEEE80211_FRAME_RELEASE_UAPSD, tid);
}

/* The PM bit and U-APSD triggers of a station's frame (rx.c, station
 * statistics handler; RCU, softirq). */
void ieee80211_ps_rx_sta(struct ieee80211_rx_data *rx)
{
	struct sta_info *sta = rx->sta;
	struct ieee80211_hdr *hdr = (void *)rx->skb->data;
	__le16 fc = hdr->frame_control;

	if (!sta || !n80211_is_ap_or_vlan(rx->sdata) || rx->skb->len < 24)
		return;
	if (ieee80211_hw_check(&rx->local->hw, AP_LINK_PS))
		return; /* the driver reports transitions itself */
	if (!test_sta_flag(sta, WLAN_STA_ASSOC))
		return;
	if (ieee80211_has_morefrags(fc) || is_multicast_ether_addr(hdr->addr1))
		return;
	if (!ieee80211_is_mgmt(fc) && !ieee80211_is_data(fc))
		return;
	if (test_sta_flag(sta, WLAN_STA_PS_STA)) {
		if (!ieee80211_has_pm(fc)) {
			n80211_sta_ps_end(sta);
			return;
		}
	} else if (ieee80211_has_pm(fc)) {
		n80211_sta_ps_start(sta);
	}
	if (test_sta_flag(sta, WLAN_STA_PS_STA) && ieee80211_is_data_qos(fc) &&
	    rx->skb->len >= ieee80211_hdrlen(fc)) {
		int tid = *ieee80211_get_qos_ctl(hdr) & IEEE80211_QOS_CTL_TID_MASK;
		int ac = ieee80211_ac_from_tid(tid);

		if (sta->sta.uapsd_queues & n80211_ac_qos_bit[ac])
			n80211_uapsd_trigger(sta, tid);
	}
}

/* A PS-Poll from a dozing station: one frame (true: handled). */
bool ieee80211_ps_rx_pspoll(struct ieee80211_rx_data *rx)
{
	struct sta_info *sta = rx->sta;

	if (!sta || !n80211_is_ap_or_vlan(rx->sdata) ||
	    rx->skb->len < sizeof(struct ieee80211_pspoll))
		return false;
	if (!test_sta_flag(sta, WLAN_STA_ASSOC))
		return false;
	if (ieee80211_hw_check(&rx->local->hw, AP_LINK_PS))
		return false;
	if (!test_sta_flag(sta, WLAN_STA_PS_STA))
		return true; /* an awake station gets its frames anyway */
	n80211_ps_deliver(sta, n80211_legacy_acs(sta), 1,
			  IEEE80211_FRAME_RELEASE_PSPOLL, 0);
	return true;
}

/* the status of a frame that ended a service period */
void ieee80211_ps_eosp_status(struct sta_info *sta, sk_buff_t *skb)
{
	(void)skb;
	clear_sta_flag(sta, WLAN_STA_SP);
}

/* local->sta_cleanup: frames held too long for dozing stations go */
static void n80211_sta_cleanup(struct timer_list *t)
{
	struct ieee80211_local *local = from_timer(local, t, sta_cleanup);
	codel_time_t now = (codel_time_t)(ktime_get_ns() >> CODEL_SHIFT);
	codel_time_t limit = (codel_time_t)(((u64)jiffies_to_msecs(
					STA_TX_BUFFER_EXPIRE) * NSEC_PER_MSEC) >>
					CODEL_SHIFT);
	struct sta_info *sta;
	bool again = false;

	rcu_read_lock();
	list_for_each_entry_rcu(sta, &local->sta_list, list) {
		bool dropped = false;

		for (int ac = 0; ac < IEEE80211_NUM_ACS; ac++) {
			for (;;) {
				sk_buff_t *skb;
				unsigned long flags;

				spin_lock_irqsave(&sta->ps_tx_buf[ac].lock, flags);
				skb = skb_peek(&sta->ps_tx_buf[ac]);
				if (skb &&
				    (codel_time_t)(now - IEEE80211_SKB_CB(skb)->control.enqueue_time) >
					    limit) {
					__skb_unlink(skb, &sta->ps_tx_buf[ac]);
					atomic_dec(&local->total_ps_buffered);
				} else {
					skb = NULL;
				}
				spin_unlock_irqrestore(&sta->ps_tx_buf[ac].lock,
						       flags);
				if (!skb)
					break;
				ieee80211_free_txskb(&local->hw, skb);
				dropped = true;
			}
			if (!skb_queue_empty(&sta->ps_tx_buf[ac]))
				again = true;
		}
		if (dropped)
			sta_info_recalc_tim(sta);
	}
	rcu_read_unlock();
	if (again)
		mod_timer(&local->sta_cleanup,
			  jiffies + STA_INFO_CLEANUP_INTERVAL);
}

/* Stations of the interface that were silent longer than exp_time
 * (jiffies) are removed (the wiphy lock held). */
void ieee80211_sta_expire(struct ieee80211_sub_if_data *sdata,
			  unsigned long exp_time)
{
	struct ieee80211_local *local = sdata->local;
	struct sta_info *sta, *tmp;

	lockdep_assert_wiphy(local->hw.wiphy);
	list_for_each_entry_safe(sta, tmp, &local->sta_list, list) {
		if (sta->sdata != sdata)
			continue;
		if (time_is_after_jiffies(sta->deflink.rx_stats.last_rx +
					  exp_time))
			continue;
		sdata_dbg(sdata, "expiring inactive station %pM\n", sta->sta.addr);
		sta_info_destroy_addr(sdata, sta->sta.addr);
	}
}

/* ---- the driver interface of AP power save ---- */

void ieee80211_sta_block_awake(struct ieee80211_hw *hw,
			       struct ieee80211_sta *pubsta, bool block)
{
	struct sta_info *sta = container_of_sta(pubsta);

	(void)hw;
	if (block) {
		set_sta_flag(sta, WLAN_STA_PS_DRIVER);
		sta_info_recalc_tim(sta);
		return;
	}
	if (!test_and_clear_sta_flag(sta, WLAN_STA_PS_DRIVER))
		return;
	if (test_sta_flag(sta, WLAN_STA_PS_DELIVER)) {
		/* it woke up while blocked */
		n80211_sta_ps_deliver_wakeup(sta);
		return;
	}
	if (!test_sta_flag(sta, WLAN_STA_PS_STA)) {
		/* awake and unblocked: its TXQs run */
		for (int i = 0; i < (int)ARRAY_SIZE(sta->sta.txq); i++)
			if (n80211_txq_has_frames(sta->sta.txq[i]))
				schedule_and_wake_txq(sta->local,
						      to_txq_info(sta->sta.txq[i]));
	}
	sta_info_recalc_tim(sta);
}
EXPORT_SYMBOL(ieee80211_sta_block_awake);

void ieee80211_sta_eosp(struct ieee80211_sta *pubsta)
{
	clear_sta_flag(container_of_sta(pubsta), WLAN_STA_SP);
}
EXPORT_SYMBOL(ieee80211_sta_eosp);

void ieee80211_sta_pspoll(struct ieee80211_sta *pubsta)
{
	struct sta_info *sta = container_of_sta(pubsta);

	n80211_ps_deliver(sta, n80211_legacy_acs(sta), 1,
			  IEEE80211_FRAME_RELEASE_PSPOLL, 0);
}
EXPORT_SYMBOL(ieee80211_sta_pspoll);

int ieee80211_sta_ps_transition(struct ieee80211_sta *pubsta, bool start)
{
	struct sta_info *sta = container_of_sta(pubsta);
	bool in_ps;

	if (!n80211_is_ap_or_vlan(sta->sdata))
		return -EINVAL;
	WARN_ON_ONCE(!ieee80211_hw_check(&sta->local->hw, AP_LINK_PS));
	in_ps = test_sta_flag(sta, WLAN_STA_PS_STA);
	if ((start && in_ps) || (!start && !in_ps))
		return -EINVAL;
	if (start)
		n80211_sta_ps_start(sta);
	else
		n80211_sta_ps_end(sta);
	return 0;
}
EXPORT_SYMBOL(ieee80211_sta_ps_transition);

void ieee80211_sta_set_buffered(struct ieee80211_sta *pubsta, u8 tid,
				bool buffered)
{
	struct sta_info *sta = container_of_sta(pubsta);

	if (WARN_ON_ONCE(tid >= IEEE80211_NUM_TIDS))
		return;
	if (buffered)
		set_bit(tid, &sta->driver_buffered_tids);
	else
		clear_bit(tid, &sta->driver_buffered_tids);
	sta_info_recalc_tim(sta);
}
EXPORT_SYMBOL(ieee80211_sta_set_buffered);

void ieee80211_sta_uapsd_trigger(struct ieee80211_sta *pubsta, u8 tid)
{
	struct sta_info *sta = container_of_sta(pubsta);
	int ac;

	if (tid >= IEEE80211_NUM_TIDS)
		return;
	ac = ieee80211_ac_from_tid(tid);
	if (!(sta->sta.uapsd_queues & n80211_ac_qos_bit[ac]))
		return;
	n80211_uapsd_trigger(sta, tid);
}
EXPORT_SYMBOL(ieee80211_sta_uapsd_trigger);

void ieee80211_send_eosp_nullfunc(struct ieee80211_sta *pubsta, int tid)
{
	struct sta_info *sta = container_of_sta(pubsta);

	if (tid < 0 || tid >= IEEE80211_NUM_TIDS)
		return;
	n80211_send_null_response(sta, tid, IEEE80211_FRAME_RELEASE_UAPSD,
				  false);
}
EXPORT_SYMBOL(ieee80211_send_eosp_nullfunc);

/* ===========================================================================
 * Client power save (stack-driven)
 * ======================================================================== */

static bool n80211_host_ps(struct ieee80211_local *local)
{
	return ieee80211_hw_check(&local->hw, SUPPORTS_PS) &&
	       !ieee80211_hw_check(&local->hw, SUPPORTS_DYNAMIC_PS);
}

static void n80211_ps_set_conf(struct ieee80211_local *local, bool on)
{
	bool cur = local->hw.conf.flags & IEEE80211_CONF_PS;

	if (cur == on)
		return;
	if (on)
		local->hw.conf.flags |= IEEE80211_CONF_PS;
	else
		local->hw.conf.flags &= ~IEEE80211_CONF_PS;
	ieee80211_hw_config(local, IEEE80211_CONF_CHANGE_PS);
}

static void n80211_send_pspoll(struct ieee80211_local *local,
			       struct ieee80211_sub_if_data *sdata)
{
	struct ieee80211_pspoll *pspoll;
	sk_buff_t *skb;

	skb = ieee80211_pspoll_get(&local->hw, &sdata->vif);
	if (!skb)
		return;
	pspoll = (struct ieee80211_pspoll *)skb->data;
	pspoll->frame_control |= cpu_to_le16(IEEE80211_FCTL_PM);
	IEEE80211_SKB_CB(skb)->flags |= IEEE80211_TX_INTFL_DONT_ENCRYPT;
	ieee80211_tx_skb(sdata, skb);
}

/* Doze: tell the AP first (and with TX status wait for its ACK). */
static void n80211_dynamic_ps_enable(struct ieee80211_local *local)
{
	struct ieee80211_sub_if_data *sdata = local->ps_sdata;
	int timeout = local->hw.conf.dynamic_ps_timeout;

	lockdep_assert_wiphy(local->hw.wiphy);
	if (!sdata || !sdata->vif.cfg.assoc || local->scanning ||
	    (local->hw.conf.flags & IEEE80211_CONF_PS))
		return;
	if (timeout > 0 && drv_tx_frames_pending(local)) {
		mod_timer(&local->dynamic_ps_timer,
			  jiffies + msecs_to_jiffies(timeout));
		return;
	}
	if (ieee80211_hw_check(&local->hw, PS_NULLFUNC_STACK)) {
		if (ieee80211_hw_check(&local->hw, REPORTS_TX_ACK_STATUS)) {
			if (!(sdata->u.mgd.flags & IEEE80211_STA_NULLFUNC_ACKED)) {
				/* the status brings us back here */
				ieee80211_send_nullfunc(local, sdata, true);
				return;
			}
			sdata->u.mgd.flags &= ~IEEE80211_STA_NULLFUNC_ACKED;
		} else {
			ieee80211_send_nullfunc(local, sdata, true);
		}
	}
	n80211_ps_set_conf(local, true);
}

static void n80211_dynamic_ps_enable_work(struct wiphy *wiphy,
					  struct wiphy_work *work)
{
	struct ieee80211_local *local =
		container_of(work, struct ieee80211_local,
			     dynamic_ps_enable_work.work);

	(void)wiphy;
	n80211_dynamic_ps_enable(local);
}

static void n80211_dynamic_ps_disable_work(struct wiphy *wiphy,
					   struct wiphy_work *work)
{
	struct ieee80211_local *local =
		container_of(work, struct ieee80211_local,
			     dynamic_ps_disable_work);
	struct ieee80211_sub_if_data *sdata = local->ps_sdata;

	(void)wiphy;
	if (local->hw.conf.flags & IEEE80211_CONF_PS) {
		n80211_ps_set_conf(local, false);
		if (sdata && sdata->vif.cfg.assoc &&
		    ieee80211_hw_check(&local->hw, PS_NULLFUNC_STACK))
			ieee80211_send_nullfunc(local, sdata, false);
	}
	ieee80211_wake_queues_by_reason(&local->hw, IEEE80211_MAX_QUEUE_MAP,
					IEEE80211_QUEUE_STOP_REASON_PS, false);
	if (sdata && local->hw.conf.dynamic_ps_timeout > 0)
		mod_timer(&local->dynamic_ps_timer,
			  jiffies + msecs_to_jiffies(local->hw.conf.dynamic_ps_timeout));
}

static void n80211_dynamic_ps_timer(struct timer_list *t)
{
	struct ieee80211_local *local = from_timer(local, t, dynamic_ps_timer);
	int timeout = local->hw.conf.dynamic_ps_timeout;
	unsigned long due;

	if (!READ_ONCE(local->ps_sdata))
		return;
	if (timeout > 0) {
		/* traffic since the timer was set: sleep later */
		due = READ_ONCE(local->dynamic_ps_last_tx) +
		      msecs_to_jiffies(timeout);
		if (time_before(jiffies, due)) {
			mod_timer(&local->dynamic_ps_timer, due);
			return;
		}
	}
	wiphy_delayed_work_queue(local->hw.wiphy,
				 &local->dynamic_ps_enable_work, 0);
}

static void n80211_ps_disable_now(struct ieee80211_local *local,
				  struct ieee80211_sub_if_data *was)
{
	lockdep_assert_wiphy(local->hw.wiphy);
	/* the AP hears that we are awake again (else it keeps holding our
	 * frames until our next frame without PM) */
	if ((local->hw.conf.flags & IEEE80211_CONF_PS) && was &&
	    ieee80211_sdata_running(was) && was->vif.cfg.assoc &&
	    ieee80211_hw_check(&local->hw, PS_NULLFUNC_STACK)) {
		n80211_ps_set_conf(local, false);
		ieee80211_send_nullfunc(local, was, false);
	}
	n80211_ps_set_conf(local, false);
	local->pspolling = false;
	timer_delete_sync(&local->dynamic_ps_timer);
	wiphy_delayed_work_cancel(local->hw.wiphy,
				  &local->dynamic_ps_enable_work);
	ieee80211_wake_queues_by_reason(&local->hw, IEEE80211_MAX_QUEUE_MAP,
					IEEE80211_QUEUE_STOP_REASON_PS, false);
}

void ieee80211_recalc_ps(struct ieee80211_local *local)
{
	struct ieee80211_sub_if_data *sdata, *found = NULL;
	int count = 0, timeout;

	lockdep_assert_wiphy(local->hw.wiphy);
	if (!n80211_host_ps(local)) {
		/* no power save, or the firmware's (vif->cfg.ps) */
		local->ps_sdata = NULL;
		return;
	}
	list_for_each_entry(sdata, &local->interfaces, list) {
		if (!ieee80211_sdata_running(sdata))
			continue;
		if (n80211_is_ap(sdata)) {
			/* an AP on the radio keeps it awake */
			count = 0;
			found = NULL;
			break;
		}
		if (sdata->vif.type != NL80211_IFTYPE_STATION)
			continue;
		found = sdata;
		count++;
	}
	if (count == 1 && found->vif.cfg.ps) {
		u8 dtim = found->deflink.mgd.dtim_period;

		timeout = local->dynamic_ps_forced_timeout;
		if (timeout < 0)
			timeout = 100;
		local->hw.conf.dynamic_ps_timeout = timeout;
		local->hw.conf.ps_dtim_period = dtim ? dtim : 1;
		WRITE_ONCE(local->ps_sdata, found);
		if (timeout > 0) {
			WRITE_ONCE(local->dynamic_ps_last_tx, jiffies);
			mod_timer(&local->dynamic_ps_timer,
				  jiffies + msecs_to_jiffies(timeout));
		} else {
			n80211_dynamic_ps_enable(local);
		}
	} else {
		struct ieee80211_sub_if_data *was = local->ps_sdata;

		WRITE_ONCE(local->ps_sdata, NULL);
		n80211_ps_disable_now(local, was);
	}
}

/* A data frame of the client interface (tx.c, any context): awake for it,
 * doze again after the timeout. */
void ieee80211_ps_client_tx(struct ieee80211_sub_if_data *sdata)
{
	struct ieee80211_local *local = sdata->local;
	int timeout = local->hw.conf.dynamic_ps_timeout;

	if (timeout <= 0)
		return;
	WRITE_ONCE(local->dynamic_ps_last_tx, jiffies);
	if (local->hw.conf.flags & IEEE80211_CONF_PS) {
		ieee80211_stop_queues_by_reason(&local->hw,
						IEEE80211_MAX_QUEUE_MAP,
						IEEE80211_QUEUE_STOP_REASON_PS,
						false);
		sdata->u.mgd.flags &= ~IEEE80211_STA_NULLFUNC_ACKED;
		wiphy_work_queue(local->hw.wiphy, &local->dynamic_ps_disable_work);
	}
	if (!timer_pending(&local->dynamic_ps_timer))
		mod_timer(&local->dynamic_ps_timer,
			  jiffies + msecs_to_jiffies(timeout));
}

/* A beacon of our AP while we doze (mlme.c, wiphy lock): our AID in its
 * TIM means frames wait -- wake (dynamic) or poll for them. */
void ieee80211_ps_client_beacon(struct ieee80211_sub_if_data *sdata,
				const struct ieee802_11_elems *elems)
{
	struct ieee80211_local *local = sdata->local;

	lockdep_assert_wiphy(local->hw.wiphy);
	if (local->ps_sdata != sdata || !elems->tim || !sdata->vif.cfg.aid)
		return;
	if (elems->dtim_period && elems->dtim_period !=
				  local->hw.conf.ps_dtim_period)
		local->hw.conf.ps_dtim_period = elems->dtim_period;
	if (!(local->hw.conf.flags & IEEE80211_CONF_PS))
		return;
	if (!ieee80211_check_tim(elems->tim, elems->tim_len,
				 sdata->vif.cfg.aid, false))
		return;
	if (local->hw.conf.dynamic_ps_timeout > 0) {
		n80211_ps_set_conf(local, false);
		if (ieee80211_hw_check(&local->hw, PS_NULLFUNC_STACK))
			ieee80211_send_nullfunc(local, sdata, false);
		WRITE_ONCE(local->dynamic_ps_last_tx, jiffies);
		mod_timer(&local->dynamic_ps_timer,
			  jiffies + msecs_to_jiffies(local->hw.conf.dynamic_ps_timeout));
	} else if (!local->pspolling && sdata->u.mgd.powersave) {
		local->pspolling = true;
		n80211_send_pspoll(local, sdata);
	}
}

/* A unicast data frame from the AP while we poll (rx.c, softirq). */
void ieee80211_ps_client_rx_data(struct ieee80211_sub_if_data *sdata,
				 struct ieee80211_hdr *hdr)
{
	struct ieee80211_local *local = sdata->local;

	if (!READ_ONCE(local->pspolling) || READ_ONCE(local->ps_sdata) != sdata)
		return;
	if (ieee80211_has_moredata(hdr->frame_control))
		n80211_send_pspoll(local, sdata);
	else
		WRITE_ONCE(local->pspolling, false);
}

/* The status of our PM=1 null frame (status.c). */
void ieee80211_ps_nullfunc_status(struct ieee80211_sub_if_data *sdata,
				  struct ieee80211_hdr *hdr, bool acked)
{
	struct ieee80211_local *local = sdata->local;

	if (READ_ONCE(local->ps_sdata) != sdata || !ieee80211_has_pm(hdr->frame_control))
		return;
	if (acked) {
		sdata->u.mgd.flags |= IEEE80211_STA_NULLFUNC_ACKED;
		wiphy_delayed_work_queue(local->hw.wiphy,
					 &local->dynamic_ps_enable_work, 0);
	} else {
		mod_timer(&local->dynamic_ps_timer,
			  jiffies + msecs_to_jiffies(10));
	}
}

/* ===========================================================================
 * SMPS
 * ======================================================================== */

u8 ieee80211_local_rx_chains(struct ieee80211_local *local)
{
	u8 chains = 1;

	if (local->rx_chains)
		return local->rx_chains;
	for (int b = 0; b < NUM_NL80211_BANDS; b++) {
		struct ieee80211_supported_band *sband = local->hw.wiphy->bands[b];
		u8 n = 0;

		if (!sband)
			continue;
		if (sband->ht_cap.ht_supported)
			for (int i = 0; i < 4; i++)
				if (sband->ht_cap.mcs.rx_mask[i])
					n = (u8)(i + 1);
		if (sband->vht_cap.vht_supported) {
			u16 map = le16_to_cpu(sband->vht_cap.vht_mcs.rx_mcs_map);

			for (int i = 0; i < 8; i++)
				if (((map >> (2 * i)) & 3) !=
				    IEEE80211_VHT_MCS_NOT_SUPPORTED)
					n = (u8)max_t(int, n, i + 1);
		}
		if (n > chains)
			chains = n;
	}
	local->rx_chains = chains;
	return chains;
}

/* The RX chains a channel context needs: all for links that do not save
 * (SMPS off, an AP, a monitor), dynamically all for dynamic SMPS. */
void ieee80211_recalc_smps_chanctx(struct ieee80211_local *local,
				   struct ieee80211_chanctx *ctx)
{
	struct ieee80211_sub_if_data *sdata;
	u8 rx = ieee80211_local_rx_chains(local);
	u8 need_static = 1, need_dynamic = 1;

	lockdep_assert_wiphy(local->hw.wiphy);
	list_for_each_entry(sdata, &local->interfaces, list) {
		struct ieee80211_chanctx_conf *conf;
		enum ieee80211_smps_mode mode;

		if (!ieee80211_sdata_running(sdata))
			continue;
		conf = rcu_dereference_protected(sdata->vif.bss_conf.chanctx_conf,
						 1);
		if (conf != &ctx->conf)
			continue;
		mode = sdata->vif.type == NL80211_IFTYPE_STATION ?
			       sdata->deflink.smps_mode : IEEE80211_SMPS_OFF;
		switch (mode) {
		case IEEE80211_SMPS_STATIC:
			break;
		case IEEE80211_SMPS_DYNAMIC:
			need_dynamic = rx;
			break;
		default:
			need_static = rx;
			need_dynamic = rx;
			break;
		}
	}
	if (local->monitors) {
		need_static = rx;
		need_dynamic = rx;
	}
	if (need_dynamic < need_static)
		need_dynamic = need_static;
	if (ctx->conf.rx_chains_static == need_static &&
	    ctx->conf.rx_chains_dynamic == need_dynamic)
		return;
	ctx->conf.rx_chains_static = need_static;
	ctx->conf.rx_chains_dynamic = need_dynamic;
	if (ctx->driver_present)
		drv_change_chanctx(local, ctx, IEEE80211_CHANCTX_CHANGE_RX_CHAINS);
}

static void n80211_send_smps_action(struct ieee80211_sub_if_data *sdata,
				    enum ieee80211_smps_mode mode,
				    const u8 *bssid)
{
	struct ieee80211_local *local = sdata->local;
	struct ieee80211_mgmt *action;
	sk_buff_t *skb;

	skb = dev_alloc_skb(local->hw.extra_tx_headroom + 24 + 3 +
			    IEEE80211_ENCRYPT_HEADROOM + 32);
	if (!skb)
		return;
	skb_reserve(skb, local->hw.extra_tx_headroom + IEEE80211_ENCRYPT_HEADROOM);
	action = skb_put_zero(skb, 24 + 3);
	action->frame_control = cpu_to_le16(IEEE80211_FTYPE_MGMT |
					    IEEE80211_STYPE_ACTION);
	memcpy(action->da, bssid, ETH_ALEN);
	memcpy(action->sa, sdata->vif.addr, ETH_ALEN);
	memcpy(action->bssid, bssid, ETH_ALEN);
	action->u.action.category = WLAN_CATEGORY_HT;
	action->u.action.action_code = WLAN_HT_ACTION_SMPS;
	switch (mode) {
	case IEEE80211_SMPS_STATIC:
		action->u.action.ht_smps.smps_control =
			WLAN_HT_SMPS_CONTROL_STATIC;
		break;
	case IEEE80211_SMPS_DYNAMIC:
		action->u.action.ht_smps.smps_control =
			WLAN_HT_SMPS_CONTROL_DYNAMIC;
		break;
	default:
		action->u.action.ht_smps.smps_control =
			WLAN_HT_SMPS_CONTROL_DISABLED;
		break;
	}
	skb->dev = sdata->dev;
	ieee80211_tx_skb(sdata, skb);
}

/* The SMPS mode the driver asked for (ieee80211_request_smps) or power
 * save implies (automatic): the AP is told, the chains follow. */
void ieee80211_request_smps_mgd_work(struct wiphy *wiphy,
				     struct wiphy_work *work)
{
	struct ieee80211_sub_if_data *sdata =
		container_of(work, struct ieee80211_sub_if_data,
			     u.mgd.request_smps_work);
	struct ieee80211_local *local = sdata->local;
	struct ieee80211_link_data *link = &sdata->deflink;
	enum ieee80211_smps_mode mode = link->mgd.driver_smps_mode;
	struct ieee80211_chanctx *ctx;
	struct sta_info *sta;
	bool ht = false;

	(void)wiphy;
	if (mode == IEEE80211_SMPS_AUTOMATIC)
		mode = sdata->u.mgd.powersave ? IEEE80211_SMPS_DYNAMIC :
						IEEE80211_SMPS_OFF;
	link->mgd.req_smps = mode;
	if (link->smps_mode == mode)
		return;
	if (sdata->vif.cfg.assoc) {
		rcu_read_lock();
		sta = sta_info_get(sdata, sdata->vif.cfg.ap_addr);
		ht = sta && sta->sta.deflink.ht_cap.ht_supported;
		rcu_read_unlock();
	}
	/* only an HT association tells the AP; otherwise just remember */
	if (ht)
		n80211_send_smps_action(sdata, mode, sdata->vif.cfg.ap_addr);
	link->smps_mode = mode;
	ctx = ieee80211_link_get_chanctx(link);
	if (ctx)
		ieee80211_recalc_smps_chanctx(local, ctx);
}

/* ===========================================================================
 * Set-up and tear-down of the radio's power save state
 * ======================================================================== */

void ieee80211_ps_init(struct ieee80211_local *local)
{
	spin_lock_init(&local->tim_lock);
	timer_setup(&local->dynamic_ps_timer, n80211_dynamic_ps_timer, 0);
	timer_setup(&local->sta_cleanup, n80211_sta_cleanup, 0);
	wiphy_delayed_work_init(&local->dynamic_ps_enable_work,
				n80211_dynamic_ps_enable_work);
	wiphy_work_init(&local->dynamic_ps_disable_work,
			n80211_dynamic_ps_disable_work);
	ieee80211_aql_init(local);
}

void ieee80211_ps_stop(struct ieee80211_local *local)
{
	timer_delete_sync(&local->dynamic_ps_timer);
	timer_delete_sync(&local->sta_cleanup);
	wiphy_delayed_work_cancel(local->hw.wiphy,
				  &local->dynamic_ps_enable_work);
	wiphy_work_cancel(local->hw.wiphy, &local->dynamic_ps_disable_work);
	local->ps_sdata = NULL;
}

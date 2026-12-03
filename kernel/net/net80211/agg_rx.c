/* LikeOS net80211 -- A-MPDU receive sessions: the BlockAck agreement
 * with a peer (ADDBA request -> response, DELBA, session timeout), the
 * reorder buffer that hands the frames of a session on in sequence
 * order (with the release timer for gaps that never fill), BlockAck
 * requests (BAR), and the helpers for drivers that run the sessions in
 * firmware (iwlwifi, ath10k+).  A-MPDU transmit sessions: agg_tx.c (the
 * session work below runs both).
 *
 * The session objects (tid_ampdu_rx) are created and destroyed under the
 * wiphy lock and found by the receive path with RCU; the reorder buffer
 * itself is protected by its reorder_lock (receive path, release timer,
 * driver calls).
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "ieee80211_i.h"

#define HT_RX_REORDER_BUF_TIMEOUT (HZ / 10)
#define HT_AGG_MAX_BUF_SIZE 1024

/* ===========================================================================
 * Frames to the peer
 * ======================================================================== */

static void ieee80211_send_addba_resp(struct sta_info *sta, const u8 *da,
				      u16 tid, u8 dialog_token, u16 status,
				      u16 policy, u16 buf_size, u16 timeout,
				      bool amsdu)
{
	struct ieee80211_sub_if_data *sdata = sta->sdata;
	struct ieee80211_local *local = sdata->local;
	struct ieee80211_mgmt *mgmt;
	sk_buff_t *skb;
	u16 capab;

	skb = dev_alloc_skb(sizeof(*mgmt) + 2 + sizeof(struct ieee80211_addba_ext_ie) +
			    local->hw.extra_tx_headroom);
	if (!skb)
		return;
	skb_reserve(skb, local->hw.extra_tx_headroom);
	mgmt = skb_put_zero(skb, IEEE80211_MIN_ACTION_SIZE(addba_resp));
	memcpy(mgmt->da, da, ETH_ALEN);
	memcpy(mgmt->sa, sdata->vif.addr, ETH_ALEN);
	memcpy(mgmt->bssid, sdata->deflink.mgd.bssid, ETH_ALEN);
	mgmt->frame_control = cpu_to_le16(IEEE80211_FTYPE_MGMT |
					  IEEE80211_STYPE_ACTION);
	mgmt->u.action.category = WLAN_CATEGORY_BACK;
	mgmt->u.action.action_code = WLAN_ACTION_ADDBA_RESP;
	mgmt->u.action.addba_resp.dialog_token = dialog_token;
	capab = u16_encode_bits(amsdu, IEEE80211_ADDBA_PARAM_AMSDU_MASK);
	capab |= u16_encode_bits(policy, IEEE80211_ADDBA_PARAM_POLICY_MASK);
	capab |= u16_encode_bits(tid, IEEE80211_ADDBA_PARAM_TID_MASK);
	capab |= u16_encode_bits(min_t(u16, buf_size, IEEE80211_MAX_AMPDU_BUF_HT),
				 IEEE80211_ADDBA_PARAM_BUF_SIZE_MASK);
	mgmt->u.action.addba_resp.capab = cpu_to_le16(capab);
	mgmt->u.action.addba_resp.timeout = cpu_to_le16(timeout);
	mgmt->u.action.addba_resp.status = cpu_to_le16(status);
	if (buf_size > IEEE80211_MAX_AMPDU_BUF_HT) {
		/* the ADDBA extension element carries the upper bits */
		u8 *pos = skb_put(skb, 2 + sizeof(struct ieee80211_addba_ext_ie));
		struct ieee80211_addba_ext_ie *ext;

		pos[0] = WLAN_EID_ADDBA_EXT;
		pos[1] = sizeof(struct ieee80211_addba_ext_ie);
		ext = (void *)(pos + 2);
		ext->data = u8_encode_bits((u8)(buf_size >>
						IEEE80211_ADDBA_EXT_BUF_SIZE_SHIFT),
					   IEEE80211_ADDBA_EXT_BUF_SIZE_MASK);
	}
	ieee80211_tx_skb(sdata, skb);
}

void ieee80211_send_delba(struct ieee80211_sub_if_data *sdata,
			  const u8 *da, u16 tid, u16 initiator,
			  u16 reason_code)
{
	struct ieee80211_local *local = sdata->local;
	struct ieee80211_mgmt *mgmt;
	sk_buff_t *skb;
	u16 params;

	skb = dev_alloc_skb(sizeof(*mgmt) + local->hw.extra_tx_headroom);
	if (!skb)
		return;
	skb_reserve(skb, local->hw.extra_tx_headroom);
	mgmt = skb_put_zero(skb, IEEE80211_MIN_ACTION_SIZE(delba));
	memcpy(mgmt->da, da, ETH_ALEN);
	memcpy(mgmt->sa, sdata->vif.addr, ETH_ALEN);
	memcpy(mgmt->bssid, sdata->deflink.mgd.bssid, ETH_ALEN);
	mgmt->frame_control = cpu_to_le16(IEEE80211_FTYPE_MGMT |
					  IEEE80211_STYPE_ACTION);
	mgmt->u.action.category = WLAN_CATEGORY_BACK;
	mgmt->u.action.action_code = WLAN_ACTION_DELBA;
	params = (u16)(initiator << 11); /* bit 11 initiator */
	params |= (u16)(tid << 12); /* bit 15:12 TID number */
	mgmt->u.action.delba.params = cpu_to_le16(params);
	mgmt->u.action.delba.reason_code = cpu_to_le16(reason_code);
	ieee80211_tx_skb(sdata, skb);
}

void ieee80211_send_bar(struct ieee80211_vif *vif, u8 *ra, u16 tid, u16 ssn)
{
	struct ieee80211_sub_if_data *sdata = vif_to_sdata(vif);
	struct ieee80211_local *local = sdata->local;
	struct ieee80211_bar *bar;
	sk_buff_t *skb;
	u16 bar_control = 0;

	skb = dev_alloc_skb(sizeof(*bar) + local->hw.extra_tx_headroom);
	if (!skb)
		return;
	skb_reserve(skb, local->hw.extra_tx_headroom);
	bar = skb_put_zero(skb, sizeof(*bar));
	bar->frame_control = cpu_to_le16(IEEE80211_FTYPE_CTL |
					 IEEE80211_STYPE_BACK_REQ);
	memcpy(bar->ra, ra, ETH_ALEN);
	memcpy(bar->ta, sdata->vif.addr, ETH_ALEN);
	bar_control |= (u16)IEEE80211_BAR_CTRL_ACK_POLICY_NORMAL;
	bar_control |= (u16)IEEE80211_BAR_CTRL_CBMTID_COMPRESSED_BA;
	bar_control |= (u16)(tid << IEEE80211_BAR_CTRL_TID_INFO_SHIFT);
	bar->control = cpu_to_le16(bar_control);
	bar->start_seq_num = cpu_to_le16(ssn);
	IEEE80211_SKB_CB(skb)->flags |= IEEE80211_TX_INTFL_DONT_ENCRYPT |
					IEEE80211_TX_CTL_REQ_TX_STATUS;
	ieee80211_tx_skb_tid(sdata, skb, tid, -1);
}
EXPORT_SYMBOL(ieee80211_send_bar);

/* ===========================================================================
 * The reorder buffer
 * ======================================================================== */

static inline bool ieee80211_rx_reorder_ready(struct tid_ampdu_rx *tid_agg_rx,
					      int index)
{
	struct sk_buff_head *frames = &tid_agg_rx->reorder_buf[index];
	sk_buff_t *tail = skb_peek_tail(frames);
	struct ieee80211_rx_status *status;

	if (tid_agg_rx->reorder_buf_filtered &&
	    tid_agg_rx->reorder_buf_filtered & BIT_ULL(index))
		return true;
	if (!tail)
		return false;
	status = IEEE80211_SKB_RXCB(tail);
	/* the last subframe of a split A-MSDU completes the slot */
	if (status->flag & RX_FLAG_AMSDU_MORE)
		return false;
	return true;
}

static void ieee80211_release_reorder_frame(struct ieee80211_sub_if_data *sdata,
					    struct tid_ampdu_rx *tid_agg_rx,
					    int index,
					    struct sk_buff_head *frames)
{
	struct sk_buff_head *skb_list = &tid_agg_rx->reorder_buf[index];
	sk_buff_t *skb;

	(void)sdata;
	lockdep_assert_held(&tid_agg_rx->reorder_lock);
	if (skb_queue_empty(skb_list))
		goto no_frame;
	if (!ieee80211_rx_reorder_ready(tid_agg_rx, index)) {
		__skb_queue_purge(skb_list);
		goto no_frame;
	}
	/* release frames from the reorder ring buffer */
	tid_agg_rx->stored_mpdu_num--;
	while ((skb = __skb_dequeue(skb_list)))
		__skb_queue_tail(frames, skb);
no_frame:
	if (tid_agg_rx->reorder_buf_filtered)
		tid_agg_rx->reorder_buf_filtered &= ~BIT_ULL(index);
	tid_agg_rx->head_seq_num = ieee80211_sn_inc(tid_agg_rx->head_seq_num);
}

void ieee80211_release_reorder_frames_to(struct ieee80211_sub_if_data *sdata,
					 struct tid_ampdu_rx *tid_agg_rx,
					 u16 head_seq_num,
					 struct sk_buff_head *frames)
{
	int index;

	lockdep_assert_held(&tid_agg_rx->reorder_lock);
	if (!tid_agg_rx->reorder_buf)
		return;
	while (ieee80211_sn_less(tid_agg_rx->head_seq_num, head_seq_num)) {
		index = tid_agg_rx->head_seq_num % tid_agg_rx->buf_size;
		ieee80211_release_reorder_frame(sdata, tid_agg_rx, index,
						frames);
	}
}

/* Timeout (in jiffies) for skb's that are waiting in the RX reorder
 * buffer. If the buffer slot for a frame is empty for that long, the
 * missing frame is considered lost and the following ones are released. */
void ieee80211_sta_reorder_release(struct ieee80211_sub_if_data *sdata,
				   struct tid_ampdu_rx *tid_agg_rx,
				   struct sk_buff_head *frames)
{
	int index, i, j;

	lockdep_assert_held(&tid_agg_rx->reorder_lock);
	if (!tid_agg_rx->reorder_buf)
		return;
	/* release the buffer until next missing frame */
	index = tid_agg_rx->head_seq_num % tid_agg_rx->buf_size;
	if (!ieee80211_rx_reorder_ready(tid_agg_rx, index) &&
	    tid_agg_rx->stored_mpdu_num) {
		/* No buffers ready to be released, but check whether any
		 * frames in the reorder buffer have timed out. */
		int skipped = 1;

		for (j = (index + 1) % tid_agg_rx->buf_size; j != index;
		     j = (j + 1) % tid_agg_rx->buf_size) {
			if (!ieee80211_rx_reorder_ready(tid_agg_rx, j)) {
				skipped++;
				continue;
			}
			if (skipped &&
			    !time_after(jiffies, tid_agg_rx->reorder_time[j] +
						     HT_RX_REORDER_BUF_TIMEOUT))
				goto set_release_timer;
			/* don't leave incomplete A-MSDUs around */
			for (i = (index + 1) % tid_agg_rx->buf_size; i != j;
			     i = (i + 1) % tid_agg_rx->buf_size)
				__skb_queue_purge(&tid_agg_rx->reorder_buf[i]);
			ieee80211_release_reorder_frame(sdata, tid_agg_rx, j,
							frames);
			/* Increment the head seq# also for the skipped
			 * slots. */
			tid_agg_rx->head_seq_num =
				(tid_agg_rx->head_seq_num + skipped) &
				IEEE80211_SN_MASK;
			skipped = 0;
		}
	} else {
		while (ieee80211_rx_reorder_ready(tid_agg_rx, index)) {
			ieee80211_release_reorder_frame(sdata, tid_agg_rx,
							index, frames);
			index = tid_agg_rx->head_seq_num % tid_agg_rx->buf_size;
		}
	}

	if (tid_agg_rx->stored_mpdu_num) {
		j = index = tid_agg_rx->head_seq_num % tid_agg_rx->buf_size;
		for (; j != (index - 1) % tid_agg_rx->buf_size;
		     j = (j + 1) % tid_agg_rx->buf_size) {
			if (ieee80211_rx_reorder_ready(tid_agg_rx, j))
				break;
		}
 set_release_timer:
		if (!tid_agg_rx->removed)
			mod_timer(&tid_agg_rx->reorder_timer,
				  tid_agg_rx->reorder_time[j] + 1 +
					  HT_RX_REORDER_BUF_TIMEOUT);
	} else {
		timer_delete(&tid_agg_rx->reorder_timer);
	}
}

/* As this function belongs to the RX path it must be under rcu_read_lock
 * protection. It returns false if the frame can be processed immediately,
 * true if it was consumed. */
static bool ieee80211_sta_manage_reorder_buf(struct ieee80211_sub_if_data *sdata,
					     struct tid_ampdu_rx *tid_agg_rx,
					     sk_buff_t *skb,
					     struct sk_buff_head *frames)
{
	struct ieee80211_hdr *hdr = (struct ieee80211_hdr *)skb->data;
	struct ieee80211_rx_status *status = IEEE80211_SKB_RXCB(skb);
	u16 mpdu_seq_num = ieee80211_get_sn(hdr);
	u16 head_seq_num, buf_size;
	int index;
	bool ret = true;

	spin_lock(&tid_agg_rx->reorder_lock);
	/* Offloaded BA sessions have no known starting sequence number so
	 * pick one from first Rxed frame for this tid after BA was started. */
	if (unlikely(tid_agg_rx->auto_seq)) {
		tid_agg_rx->auto_seq = false;
		tid_agg_rx->ssn = mpdu_seq_num;
		tid_agg_rx->head_seq_num = mpdu_seq_num;
	}
	buf_size = tid_agg_rx->buf_size;
	head_seq_num = tid_agg_rx->head_seq_num;

	/* If the current MPDU's SN is smaller than the SSN, it shouldn't be
	 * reordered. */
	if (unlikely(!tid_agg_rx->started)) {
		if (ieee80211_sn_less(mpdu_seq_num, head_seq_num)) {
			ret = false;
			goto out;
		}
		tid_agg_rx->started = true;
	}

	/* frame with out of date sequence number */
	if (ieee80211_sn_less(mpdu_seq_num, head_seq_num)) {
		if (!(status->flag & RX_FLAG_AMSDU_MORE))
			sdata->local->dot11FrameDuplicateCount++;
		dev_kfree_skb(skb);
		goto out;
	}

	/* If frame the sequence number exceeds our buffering window size
	 * release some previous frames to make room for this one. */
	if (!ieee80211_sn_less(mpdu_seq_num, head_seq_num + buf_size)) {
		head_seq_num = ieee80211_sn_inc(ieee80211_sn_sub(mpdu_seq_num,
								 buf_size));
		/* release stored frames up to new head to stack */
		ieee80211_release_reorder_frames_to(sdata, tid_agg_rx,
						    head_seq_num, frames);
	}

	/* Now the new frame is always in the range of the reordering buffer */
	index = mpdu_seq_num % tid_agg_rx->buf_size;

	/* check if we already stored this frame */
	if (ieee80211_rx_reorder_ready(tid_agg_rx, index)) {
		dev_kfree_skb(skb);
		goto out;
	}

	/* If the current MPDU is in the right order and nothing else is
	 * stored we can process it directly, no need to buffer it. If it is
	 * first but there's something stored, we may be able to release
	 * frames after this one. */
	if (mpdu_seq_num == tid_agg_rx->head_seq_num &&
	    tid_agg_rx->stored_mpdu_num == 0) {
		if (!(status->flag & RX_FLAG_AMSDU_MORE))
			tid_agg_rx->head_seq_num =
				ieee80211_sn_inc(tid_agg_rx->head_seq_num);
		ret = false;
		goto out;
	}

	/* put the frame in the reordering buffer */
	__skb_queue_tail(&tid_agg_rx->reorder_buf[index], skb);
	if (!(status->flag & RX_FLAG_AMSDU_MORE)) {
		tid_agg_rx->reorder_time[index] = jiffies;
		tid_agg_rx->stored_mpdu_num++;
		ieee80211_sta_reorder_release(sdata, tid_agg_rx, frames);
	}

 out:
	spin_unlock(&tid_agg_rx->reorder_lock);
	return ret;
}

bool ieee80211_rx_reorder_ampdu(struct ieee80211_rx_data *rx,
				struct sk_buff_head *frames)
{
	sk_buff_t *skb = rx->skb;
	struct ieee80211_hdr *hdr = (struct ieee80211_hdr *)skb->data;
	struct sta_info *sta = rx->sta;
	struct tid_ampdu_rx *tid_agg_rx;
	u16 sc;
	u8 tid, ack_policy;

	if (!ieee80211_is_data_qos(hdr->frame_control) ||
	    is_multicast_ether_addr(hdr->addr1))
		return false;
	/* filter the QoS data rx stream according to STA/TID and check if
	 * this STA/TID is on aggregation */
	if (!sta)
		return false;
	ack_policy = *ieee80211_get_qos_ctl(hdr) &
		     IEEE80211_QOS_CTL_ACK_POLICY_MASK;
	tid = *ieee80211_get_qos_ctl(hdr) & IEEE80211_QOS_CTL_TID_MASK;

	tid_agg_rx = rcu_dereference(sta->ampdu_mlme.tid_rx[tid]);
	if (!tid_agg_rx) {
		if (ack_policy == IEEE80211_QOS_CTL_ACK_POLICY_BLOCKACK &&
		    !test_bit(tid, rx->sta->ampdu_mlme.agg_session_valid) &&
		    !test_and_set_bit(tid, rx->sta->ampdu_mlme.unexpected_agg))
			ieee80211_send_delba(rx->sdata, rx->sta->sta.addr, tid,
					     WLAN_BACK_RECIPIENT,
					     WLAN_REASON_QSTA_REQUIRE_SETUP);
		return false;
	}
	/* qos null data frames are excluded */
	if (unlikely(hdr->frame_control & cpu_to_le16(IEEE80211_STYPE_NULLFUNC)))
		return false;
	/* not part of a BA session */
	if (ack_policy == IEEE80211_QOS_CTL_ACK_POLICY_NOACK)
		return false;
	/* new, potentially un-ordered, ampdu frame - process it */
	/* reset session timer */
	if (tid_agg_rx->timeout)
		tid_agg_rx->last_rx = jiffies;
	/* if this mpdu is fragmented - terminate rx aggregation session */
	sc = le16_to_cpu(hdr->seq_ctrl);
	if (sc & IEEE80211_SCTL_FRAG) {
		set_bit(tid, sta->ampdu_mlme.tid_rx_stop_requested);
		wiphy_work_queue(sta->local->hw.wiphy, &sta->ampdu_mlme.work);
		return false;
	}
	/* drivers that reorder in hardware leave no buffer */
	if (!tid_agg_rx->reorder_buf)
		return false;
	/* No locking needed -- we will only ever process one RX packet at
	 * a time, and thus own tid_agg_rx. All other code paths are
	 * serialized by the reorder lock. */
	return ieee80211_sta_manage_reorder_buf(rx->sdata, tid_agg_rx, skb,
						frames);
}

/* ===========================================================================
 * Sessions
 * ======================================================================== */

static void ieee80211_free_tid_rx(struct rcu_head *h)
{
	struct tid_ampdu_rx *tid_rx = container_of(h, struct tid_ampdu_rx,
						   rcu_head);
	int i;

	if (tid_rx->reorder_buf) {
		for (i = 0; i < tid_rx->buf_size; i++)
			__skb_queue_purge(&tid_rx->reorder_buf[i]);
	}
	kfree(tid_rx->reorder_buf);
	kfree(tid_rx->reorder_time);
	kfree(tid_rx);
}

void __ieee80211_stop_rx_ba_session(struct sta_info *sta, u16 tid,
				    u16 initiator, u16 reason, bool tx)
{
	struct ieee80211_local *local = sta->local;
	struct tid_ampdu_rx *tid_rx;
	struct ieee80211_ampdu_params params = {
		.sta = &sta->sta,
		.action = IEEE80211_AMPDU_RX_STOP,
		.tid = tid,
		.amsdu = false,
		.timeout = 0,
		.ssn = 0,
	};

	lockdep_assert_wiphy(sta->local->hw.wiphy);
	tid_rx = rcu_dereference_protected(sta->ampdu_mlme.tid_rx[tid], 1);
	if (!test_bit(tid, sta->ampdu_mlme.agg_session_valid))
		return;
	RCU_INIT_POINTER(sta->ampdu_mlme.tid_rx[tid], NULL);
	__clear_bit(tid, sta->ampdu_mlme.agg_session_valid);
	if (drv_ampdu_action(local, sta->sdata, &params))
		sdata_info(sta->sdata,
			   "HW problem - can not stop rx aggregation for %pM tid %d\n",
			   sta->sta.addr, tid);
	/* check if this is a self generated aggregation halt */
	if (initiator == WLAN_BACK_RECIPIENT && tx)
		ieee80211_send_delba(sta->sdata, sta->sta.addr, tid,
				     WLAN_BACK_RECIPIENT, reason);
	/* return here in case tid_rx is not assigned - which will happen if
	 * IEEE80211_HW_SUPPORTS_REORDERING_BUFFER is set. */
	if (!tid_rx)
		return;
	tid_rx->removed = true;
	timer_delete_sync(&tid_rx->session_timer);
	timer_delete_sync(&tid_rx->reorder_timer);
	call_rcu(&tid_rx->rcu_head, ieee80211_free_tid_rx);
}

void ieee80211_sta_tear_down_BA_sessions(struct sta_info *sta,
					 enum ieee80211_agg_stop_reason r)
{
	int i;

	lockdep_assert_wiphy(sta->local->hw.wiphy);
	for (i = 0; i < IEEE80211_NUM_TIDS; i++)
		__ieee80211_stop_rx_ba_session(sta, (u16)i, WLAN_BACK_RECIPIENT,
					       WLAN_REASON_QSTA_LEAVE_QBSS,
					       r != AGG_STOP_DESTROY_STA &&
					       r != AGG_STOP_PEER_REQUEST);
	for (i = 0; i < IEEE80211_NUM_TIDS; i++)
		__ieee80211_stop_tx_ba_session(sta, (u16)i, r);
	/* The station goes away: the stop callbacks a driver gave already
	 * (a hardware restart's clean-up among them) are handled now, the
	 * work will not run again. */
	if (r == AGG_STOP_DESTROY_STA) {
		wiphy_work_cancel(sta->local->hw.wiphy, &sta->ampdu_mlme.work);
		for (i = 0; i < IEEE80211_NUM_TIDS; i++) {
			struct tid_ampdu_tx *tid_tx =
				rcu_dereference_protected(sta->ampdu_mlme.tid_tx[i],
							  lockdep_is_held(&sta->local->hw.wiphy->mtx));

			if (tid_tx &&
			    test_and_clear_bit(HT_AGG_STATE_STOP_CB, &tid_tx->state))
				ieee80211_stop_tx_ba_cb(sta, i, tid_tx);
		}
	}
}

/* After an inactivity timeout of the session the receiver tears it down. */
static void sta_rx_agg_session_timer_expired(struct timer_list *t)
{
	struct tid_ampdu_rx *tid_rx = from_timer(tid_rx, t, session_timer);
	struct sta_info *sta = tid_rx->sta;
	u8 tid = tid_rx->tid;
	unsigned long timeout;

	timeout = tid_rx->last_rx + TU_TO_JIFFIES(tid_rx->timeout);
	if (time_is_after_jiffies(timeout)) {
		mod_timer(&tid_rx->session_timer, timeout);
		return;
	}
	set_bit(tid, sta->ampdu_mlme.tid_rx_timer_expired);
	wiphy_work_queue(sta->local->hw.wiphy, &sta->ampdu_mlme.work);
}

static void sta_rx_agg_reorder_timer_expired(struct timer_list *t)
{
	struct tid_ampdu_rx *tid_rx = from_timer(tid_rx, t, reorder_timer);

	rcu_read_lock();
	ieee80211_release_reorder_timeout(tid_rx->sta, tid_rx->tid);
	rcu_read_unlock();
}

void ___ieee80211_start_rx_ba_session(struct sta_info *sta, u8 dialog_token,
				      u16 timeout, u16 start_seq_num,
				      u16 ba_policy, u16 tid, u16 buf_size,
				      bool tx, bool auto_seq,
				      const u8 addba_ext_data)
{
	struct ieee80211_local *local = sta->sdata->local;
	struct tid_ampdu_rx *tid_agg_rx;
	struct ieee80211_ampdu_params params = {
		.sta = &sta->sta,
		.action = IEEE80211_AMPDU_RX_START,
		.tid = tid,
		.amsdu = false,
		.timeout = timeout,
		.ssn = start_seq_num,
	};
	int i, ret = -EOPNOTSUPP;
	u16 status = WLAN_STATUS_REQUEST_DECLINED;
	u16 max_buf_size;

	(void)addba_ext_data;
	lockdep_assert_wiphy(sta->local->hw.wiphy);

	if (tid >= IEEE80211_FIRST_TSPEC_TSID) {
		sdata_dbg(sta->sdata, "STA %pM requests BA session on unsupported tid %d\n",
			  sta->sta.addr, tid);
		goto end;
	}
	if (!sta->sta.deflink.ht_cap.ht_supported &&
	    !sta->sta.deflink.he_cap.has_he) {
		sdata_dbg(sta->sdata, "STA %pM erroneously requests BA session on tid %d w/o HT\n",
			  sta->sta.addr, tid);
		/* send a response anyway, it's an error case if we get here */
		goto end;
	}
	if (test_sta_flag(sta, WLAN_STA_BLOCK_BA)) {
		sdata_dbg(sta->sdata, "Suspend in progress - Denying ADDBA request (%pM tid %d)\n",
			  sta->sta.addr, tid);
		goto end;
	}
	if (sta->sta.deflink.eht_cap.has_eht)
		max_buf_size = IEEE80211_MAX_AMPDU_BUF_EHT;
	else if (sta->sta.deflink.he_cap.has_he)
		max_buf_size = IEEE80211_MAX_AMPDU_BUF_HE;
	else
		max_buf_size = IEEE80211_MAX_AMPDU_BUF_HT;

	/* sanity check for incoming parameters: check if configuration can
	 * support the BA policy and if buffer size does not exceeds max
	 * value */
	/* XXX: check own ht delayed BA capability?? */
	if (((ba_policy != 1) &&
	     (!(sta->sta.deflink.ht_cap.cap & IEEE80211_HT_CAP_DELAY_BA))) ||
	    (buf_size > max_buf_size)) {
		status = WLAN_STATUS_INVALID_QOS_PARAM;
		goto end;
	}
	/* determine default buffer size */
	if (buf_size == 0)
		buf_size = max_buf_size;
	/* make sure the size doesn't exceed the maximum supported by the hw */
	if (buf_size > sta->sta.max_rx_aggregation_subframes)
		buf_size = sta->sta.max_rx_aggregation_subframes;
	if (!buf_size)
		goto end;
	params.buf_size = buf_size;

	/* examine state machine */
	if (test_bit(tid, sta->ampdu_mlme.agg_session_valid)) {
		if (sta->ampdu_mlme.tid_rx_token[tid] == dialog_token) {
			struct tid_ampdu_rx *tid_rx;

			sdata_dbg(sta->sdata, "updated AddBA Req from %pM on tid %u\n",
				  sta->sta.addr, tid);
			/* We have no API to update the timeout value in the
			 * driver so reject the timeout update if the timeout
			 * changed. If it did not change, i.e., no real
			 * update, just reply with success. */
			rcu_read_lock();
			tid_rx = rcu_dereference(sta->ampdu_mlme.tid_rx[tid]);
			if (tid_rx && tid_rx->timeout == timeout)
				status = WLAN_STATUS_SUCCESS;
			else
				status = WLAN_STATUS_REQUEST_DECLINED;
			rcu_read_unlock();
			goto end;
		}
		sdata_dbg(sta->sdata, "unexpected AddBA Req from %pM on tid %u\n",
			  sta->sta.addr, tid);
		/* delete existing Rx BA session on the same tid */
		__ieee80211_stop_rx_ba_session(sta, tid, WLAN_BACK_RECIPIENT,
					       WLAN_STATUS_UNSPECIFIED_QOS,
					       false);
	}
	if (ieee80211_hw_check(&local->hw, SUPPORTS_REORDERING_BUFFER)) {
		ret = drv_ampdu_action(local, sta->sdata, &params);
		if (!ret) {
			status = WLAN_STATUS_SUCCESS;
			__set_bit(tid, sta->ampdu_mlme.agg_session_valid);
			sta->ampdu_mlme.tid_rx_token[tid] = dialog_token;
		}
		goto end;
	}

	/* prepare A-MPDU MLME for Rx aggregation */
	tid_agg_rx = kzalloc(sizeof(*tid_agg_rx), GFP_KERNEL);
	if (!tid_agg_rx)
		goto end;
	spin_lock_init(&tid_agg_rx->reorder_lock);
	/* rx timer */
	timer_setup(&tid_agg_rx->session_timer,
		    sta_rx_agg_session_timer_expired, TIMER_DEFERRABLE);
	/* rx reorder timer */
	timer_setup(&tid_agg_rx->reorder_timer,
		    sta_rx_agg_reorder_timer_expired, 0);
	/* prepare reordering buffer */
	tid_agg_rx->reorder_buf = kcalloc(buf_size, sizeof(struct sk_buff_head),
					  GFP_KERNEL);
	tid_agg_rx->reorder_time = kcalloc(buf_size, sizeof(unsigned long),
					   GFP_KERNEL);
	if (!tid_agg_rx->reorder_buf || !tid_agg_rx->reorder_time) {
		kfree(tid_agg_rx->reorder_buf);
		kfree(tid_agg_rx->reorder_time);
		kfree(tid_agg_rx);
		goto end;
	}
	for (i = 0; i < buf_size; i++)
		__skb_queue_head_init(&tid_agg_rx->reorder_buf[i]);

	ret = drv_ampdu_action(local, sta->sdata, &params);
	if (ret) {
		kfree(tid_agg_rx->reorder_buf);
		kfree(tid_agg_rx->reorder_time);
		kfree(tid_agg_rx);
		goto end;
	}
	/* update data */
	tid_agg_rx->ssn = start_seq_num;
	tid_agg_rx->head_seq_num = start_seq_num;
	tid_agg_rx->buf_size = buf_size;
	tid_agg_rx->timeout = timeout;
	tid_agg_rx->stored_mpdu_num = 0;
	tid_agg_rx->auto_seq = auto_seq;
	tid_agg_rx->started = false;
	tid_agg_rx->reorder_buf_filtered = 0;
	tid_agg_rx->tid = (u8)tid;
	tid_agg_rx->sta = sta;
	status = WLAN_STATUS_SUCCESS;

	/* activate it for RX */
	rcu_assign_pointer(sta->ampdu_mlme.tid_rx[tid], tid_agg_rx);
	if (timeout) {
		mod_timer(&tid_agg_rx->session_timer, TU_TO_EXP_TIME(timeout));
		tid_agg_rx->last_rx = jiffies;
	}

end:
	if (status == WLAN_STATUS_SUCCESS) {
		__set_bit(tid, sta->ampdu_mlme.agg_session_valid);
		__clear_bit(tid, sta->ampdu_mlme.unexpected_agg);
		sta->ampdu_mlme.tid_rx_token[tid] = dialog_token;
	}
	if (tx)
		ieee80211_send_addba_resp(sta, sta->sta.addr, tid, dialog_token,
					  status, 1, buf_size, timeout,
					  params.amsdu);
}

void ieee80211_process_addba_request(struct ieee80211_local *local,
				     struct sta_info *sta,
				     struct ieee80211_mgmt *mgmt, size_t len)
{
	u16 capab, tid, timeout, ba_policy, buf_size, start_seq_num;
	u8 dialog_token, addba_ext_data = 0;
	size_t fixed = IEEE80211_MIN_ACTION_SIZE(addba_req);

	(void)local;
	if (len < fixed)
		return;
	/* extract session parameters from addba request frame */
	dialog_token = mgmt->u.action.addba_req.dialog_token;
	timeout = le16_to_cpu(mgmt->u.action.addba_req.timeout);
	start_seq_num =
		le16_to_cpu(mgmt->u.action.addba_req.start_seq_num) >> 4;
	capab = le16_to_cpu(mgmt->u.action.addba_req.capab);
	ba_policy = (capab & IEEE80211_ADDBA_PARAM_POLICY_MASK) >> 1;
	tid = (capab & IEEE80211_ADDBA_PARAM_TID_MASK) >> 2;
	buf_size = (capab & IEEE80211_ADDBA_PARAM_BUF_SIZE_MASK) >> 6;
	if (len > fixed + 2) {
		/* the ADDBA extension element (buffer sizes beyond 64) */
		const u8 *ie = mgmt->u.action.addba_req.variable;
		size_t ielen = len - fixed;

		if (ie[0] == WLAN_EID_ADDBA_EXT && ie[1] >= 1 &&
		    ielen >= 2u + ie[1]) {
			addba_ext_data = ie[2];
			buf_size |= (u16)(u8_get_bits(addba_ext_data,
						      IEEE80211_ADDBA_EXT_BUF_SIZE_MASK)
					  << IEEE80211_ADDBA_EXT_BUF_SIZE_SHIFT);
		}
	}
	___ieee80211_start_rx_ba_session(sta, dialog_token, timeout,
					 start_seq_num, ba_policy, tid,
					 buf_size, true, false, addba_ext_data);
}

void ieee80211_process_delba(struct ieee80211_sub_if_data *sdata,
			     struct sta_info *sta,
			     struct ieee80211_mgmt *mgmt, size_t len)
{
	u16 tid, params;
	u16 initiator;

	(void)sdata;
	if (len < IEEE80211_MIN_ACTION_SIZE(delba))
		return;
	params = le16_to_cpu(mgmt->u.action.delba.params);
	tid = (params & IEEE80211_DELBA_PARAM_TID_MASK) >> 12;
	initiator = (params & IEEE80211_DELBA_PARAM_INITIATOR_MASK) >> 11;
	if (initiator == WLAN_BACK_INITIATOR)
		__ieee80211_stop_rx_ba_session(sta, tid, WLAN_BACK_INITIATOR, 0,
					       true);
	else /* the recipient of our TX session ends it */
		__ieee80211_stop_tx_ba_session(sta, tid, AGG_STOP_PEER_REQUEST);
}

void ieee80211_rx_bar(struct ieee80211_rx_data *rx, sk_buff_t *skb,
		      struct sk_buff_head *frames)
{
	struct {
		__le16 control, start_seq_num;
	} __packed bar_data;
	struct tid_ampdu_rx *tid_agg_rx;
	u16 start_seq_num;
	u16 tid;
	struct ieee80211_event event = {
		.type = BAR_RX_EVENT,
	};

	/* only the frame's header is linear: the BAR fields copied out */
	if (!rx->sta ||
	    skb_copy_bits(skb, offsetof(struct ieee80211_bar, control),
			  &bar_data, sizeof(bar_data)))
		return;
	if (bar_data.control & cpu_to_le16(IEEE80211_BAR_CTRL_MULTI_TID))
		return; /* multi-TID BARs: not used here */
	tid = le16_to_cpu(bar_data.control) >> 12;
	if (tid >= IEEE80211_NUM_TIDS)
		return;
	tid_agg_rx = rcu_dereference(rx->sta->ampdu_mlme.tid_rx[tid]);
	if (!tid_agg_rx) {
		if (!test_and_set_bit(tid, rx->sta->ampdu_mlme.unexpected_agg))
			ieee80211_send_delba(rx->sdata, rx->sta->sta.addr, tid,
					     WLAN_BACK_RECIPIENT,
					     WLAN_REASON_QSTA_REQUIRE_SETUP);
		return;
	}
	start_seq_num = le16_to_cpu(bar_data.start_seq_num) >> 4;
	event.u.ba.tid = (u8)tid;
	event.u.ba.ssn = start_seq_num;
	event.u.ba.sta = &rx->sta->sta;
	/* reset session timer */
	if (tid_agg_rx->timeout)
		mod_timer(&tid_agg_rx->session_timer,
			  TU_TO_EXP_TIME(tid_agg_rx->timeout));
	spin_lock(&tid_agg_rx->reorder_lock);
	/* release stored frames up to start of BAR */
	ieee80211_release_reorder_frames_to(rx->sdata, tid_agg_rx,
					    start_seq_num, frames);
	spin_unlock(&tid_agg_rx->reorder_lock);
	drv_event_callback(rx->local, rx->sdata, &event);
}

void ieee80211_ba_session_work(struct wiphy *wiphy, struct wiphy_work *work)
{
	struct sta_info *sta =
		container_of(work, struct sta_info, ampdu_mlme.work);
	bool blocked;
	int tid;

	lockdep_assert_wiphy(wiphy);
	/* With this flag set no new session starts; stops still go on. */
	blocked = test_sta_flag(sta, WLAN_STA_BLOCK_BA);
	for (tid = 0; tid < IEEE80211_NUM_TIDS; tid++) {
		if (test_and_clear_bit(tid, sta->ampdu_mlme.tid_rx_timer_expired))
			__ieee80211_stop_rx_ba_session(sta, (u16)tid,
						       WLAN_BACK_RECIPIENT,
						       WLAN_REASON_QSTA_TIMEOUT,
						       true);
		if (test_and_clear_bit(tid, sta->ampdu_mlme.tid_rx_stop_requested))
			__ieee80211_stop_rx_ba_session(sta, (u16)tid,
						       WLAN_BACK_RECIPIENT,
						       WLAN_REASON_UNSPECIFIED,
						       true);
		if (!blocked &&
		    test_and_clear_bit(tid, sta->ampdu_mlme.tid_rx_manage_offl))
			___ieee80211_start_rx_ba_session(sta, 0, 0, 0, 1,
							 (u16)tid,
							 IEEE80211_MAX_AMPDU_BUF_HT,
							 false, true, 0);
		if (test_and_clear_bit(tid + IEEE80211_NUM_TIDS,
				       sta->ampdu_mlme.tid_rx_manage_offl))
			__ieee80211_stop_rx_ba_session(sta, (u16)tid,
						       WLAN_BACK_RECIPIENT, 0,
						       false);
		ieee80211_agg_tx_session_work(sta, tid, blocked);
	}
}

/* ---- driver API ---- */

void ieee80211_stop_rx_ba_session(struct ieee80211_vif *vif, u16 ba_rx_bitmap,
				  const u8 *addr)
{
	struct ieee80211_sub_if_data *sdata = vif_to_sdata(vif);
	struct sta_info *sta;
	int i;

	rcu_read_lock();
	sta = sta_info_get_bss(sdata, addr);
	if (!sta) {
		rcu_read_unlock();
		return;
	}
	for (i = 0; i < IEEE80211_NUM_TIDS; i++)
		if (ba_rx_bitmap & BIT(i))
			set_bit(i, sta->ampdu_mlme.tid_rx_stop_requested);
	wiphy_work_queue(sta->local->hw.wiphy, &sta->ampdu_mlme.work);
	rcu_read_unlock();
}
EXPORT_SYMBOL(ieee80211_stop_rx_ba_session);

void ieee80211_manage_rx_ba_offl(struct ieee80211_vif *vif, const u8 *addr,
				 unsigned int bit)
{
	struct ieee80211_sub_if_data *sdata = vif_to_sdata(vif);
	struct ieee80211_local *local = sdata->local;
	struct sta_info *sta;

	if (bit >= 2 * IEEE80211_NUM_TIDS)
		return;
	rcu_read_lock();
	sta = sta_info_get_bss(sdata, addr);
	if (!sta)
		goto unlock;
	set_bit(bit, sta->ampdu_mlme.tid_rx_manage_offl);
	wiphy_work_queue(local->hw.wiphy, &sta->ampdu_mlme.work);
 unlock:
	rcu_read_unlock();
}
EXPORT_SYMBOL(ieee80211_manage_rx_ba_offl);

void ieee80211_rx_ba_timer_expired(struct ieee80211_vif *vif,
				   const u8 *addr, unsigned int tid)
{
	struct ieee80211_sub_if_data *sdata = vif_to_sdata(vif);
	struct ieee80211_local *local = sdata->local;
	struct sta_info *sta;

	if (tid >= IEEE80211_NUM_TIDS)
		return;
	rcu_read_lock();
	sta = sta_info_get_bss(sdata, addr);
	if (!sta)
		goto unlock;
	set_bit(tid, sta->ampdu_mlme.tid_rx_timer_expired);
	wiphy_work_queue(local->hw.wiphy, &sta->ampdu_mlme.work);
 unlock:
	rcu_read_unlock();
}
EXPORT_SYMBOL(ieee80211_rx_ba_timer_expired);

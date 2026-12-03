/* LikeOS net80211 -- A-MPDU transmit sessions: the BlockAck agreement we
 * set up as the originator of a TID (ADDBA request -> response, DELBA,
 * the response and inactivity timeouts) and the TX queue of the TID while
 * a session starts or stops.
 *
 * Who starts a session: the driver's rate control (iwlwifi dvm/mvm when
 * the host does rate scaling) calls ieee80211_start_tx_ba_session(), from
 * any context but hard interrupts.  Drivers whose firmware runs the
 * sessions itself set TX_AMPDU_SETUP_IN_HW and never get here.
 *
 * The life of a session (tid_ampdu_tx, state bits HT_AGG_STATE_*):
 *   start_tx_ba_session  allocated, WANT_START, parked in tid_start_tx[]
 *   session work         moved to tid_tx[]; the TID's frames keep
 *                        flowing, without A-MPDU, until the session is
 *                        operational; the driver's IEEE80211_AMPDU_TX_START
 *                        picks the starting sequence number; then
 *                          0                 send ADDBA, driver ready later
 *                          TX_START_IMMEDIATE  driver ready, send ADDBA
 *                          TX_START_DELAY_ADDBA  driver drains its queue
 *                                            first, then calls
 *                                            ieee80211_start_tx_ba_cb_irqsafe
 *   ADDBA response       success: RESPONSE_RECEIVED; refused: stop
 *   driver ready + response  IEEE80211_AMPDU_TX_OPERATIONAL, the TXQ is
 *                        restarted with IEEE80211_TXQ_AMPDU: every frame
 *                        dequeued from it carries IEEE80211_TX_CTL_AMPDU
 *   stop (local, peer DELBA, timeout, station gone)  STOPPING, TXQ
 *                        stopped, IEEE80211_AMPDU_TX_STOP_*; the driver
 *                        calls ieee80211_stop_tx_ba_cb_irqsafe when its
 *                        queue is clean, then the session is freed, the
 *                        TXQ restarted without A-MPDU and (when we ended
 *                        it) a DELBA sent.
 * Everything that talks to the driver runs in the station's session work
 * (sta->ampdu_mlme.work, wiphy lock held); the driver callbacks, timers
 * and the stop request only set state bits and queue that work.
 *
 * Locking: tid_tx[] is published with RCU (the transmit path reads it),
 * written under sta->lock with the wiphy lock held; tid_start_tx[] and the
 * retry counters are under sta->lock; the state bits are atomic.  The
 * TXQ's IEEE80211_TXQ_STOP (set while a session stops) is set under the
 * TXQ's lock, which the dequeue also holds while it assigns sequence
 * numbers.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "ieee80211_i.h"

#define HT_AGG_MAX_RETRIES 15 /* ADDBA attempts before giving up on a TID */
#define HT_AGG_BURST_RETRIES 3 /* ... then at most one per period */
#define HT_AGG_RETRIES_PERIOD (15 * HZ)
#define HT_ADDBA_RESP_INTERVAL HZ /* wait for the ADDBA response */

static struct tid_ampdu_tx *n80211_tid_tx_locked(struct sta_info *sta, int tid)
{
	return rcu_dereference_protected(sta->ampdu_mlme.tid_tx[tid],
					 lockdep_is_held(&sta->lock));
}

static struct tid_ampdu_tx *n80211_tid_tx_wiphy(struct sta_info *sta, int tid)
{
	return rcu_dereference_protected(sta->ampdu_mlme.tid_tx[tid],
					 lockdep_is_held(&sta->local->hw.wiphy->mtx));
}

/* ===========================================================================
 * The TID's TX queue
 * ======================================================================== */

/* No frame of the TID leaves the TXQ until it is started again. */
static void n80211_agg_stop_txq(struct sta_info *sta, int tid)
{
	struct ieee80211_txq *txq = sta->sta.txq[tid];
	struct txq_info *txqi;

	if (!txq)
		return;
	txqi = to_txq_info(txq);
	spin_lock_bh(&txqi->lock);
	set_bit(IEEE80211_TXQ_STOP, &txqi->flags);
	spin_unlock_bh(&txqi->lock);
}

static void n80211_agg_start_txq(struct sta_info *sta, int tid, bool ampdu)
{
	struct ieee80211_txq *txq = sta->sta.txq[tid];
	struct txq_info *txqi;

	lockdep_assert_wiphy(sta->local->hw.wiphy);
	if (!txq)
		return;
	txqi = to_txq_info(txq);
	if (ampdu)
		set_bit(IEEE80211_TXQ_AMPDU, &txqi->flags);
	else
		clear_bit(IEEE80211_TXQ_AMPDU, &txqi->flags);
	clear_bit(IEEE80211_TXQ_STOP, &txqi->flags);
	rcu_read_lock();
	local_bh_disable();
	schedule_and_wake_txq(sta->local, txqi);
	local_bh_enable();
	rcu_read_unlock();
}

/* Dequeue (TXQ lock held): the A-MPDU flag of a frame follows its TXQ;
 * the session's inactivity clock restarts with every frame. */
void ieee80211_agg_tx_mark(struct txq_info *txqi, sk_buff_t *skb)
{
	struct ieee80211_tx_info *info = IEEE80211_SKB_CB(skb);
	struct tid_ampdu_tx *tid_tx;
	struct sta_info *sta;

	if (likely(!test_bit(IEEE80211_TXQ_AMPDU, &txqi->flags))) {
		info->flags &= ~IEEE80211_TX_CTL_AMPDU;
		return;
	}
	info->flags |= IEEE80211_TX_CTL_AMPDU;
	if (!txqi->txq.sta || txqi->txq.tid >= IEEE80211_NUM_TIDS)
		return;
	sta = container_of_sta(txqi->txq.sta);
	rcu_read_lock();
	tid_tx = rcu_dereference(sta->ampdu_mlme.tid_tx[txqi->txq.tid]);
	if (tid_tx && tid_tx->timeout)
		tid_tx->last_tx = jiffies;
	rcu_read_unlock();
}

/* Transmit path: a rate control that leaves aggregation to the stack
 * (RATE_CTRL_CAPA_AMPDU_TRIGGER, minstrel_ht) gets a session for every
 * TID an HT peer receives data on -- not for voice, not for EAPOL. */
void ieee80211_aggr_check(struct ieee80211_sub_if_data *sdata,
			  struct sta_info *sta, sk_buff_t *skb)
{
	struct rate_control_ref *ref = sdata->local->rate_ctrl;
	u16 tid;

	if (!ref || !(ref->ops->capa & RATE_CTRL_CAPA_AMPDU_TRIGGER))
		return;
	if (!sta || !sta->sta.deflink.ht_cap.ht_supported || !sta->sta.wme ||
	    skb_get_queue_mapping(skb) == IEEE80211_AC_VO ||
	    skb->protocol == sdata->control_port_protocol)
		return;
	tid = skb->priority & IEEE80211_QOS_CTL_TID_MASK;
	if (likely(rcu_access_pointer(sta->ampdu_mlme.tid_tx[tid])))
		return;
	ieee80211_start_tx_ba_session(&sta->sta, tid, 0);
}

/* ===========================================================================
 * Frames to the peer
 * ======================================================================== */

static void n80211_send_addba_request(struct sta_info *sta, u16 tid,
				      u8 dialog_token, u16 ssn, u16 buf_size,
				      u16 timeout)
{
	struct ieee80211_sub_if_data *sdata = sta->sdata;
	struct ieee80211_local *local = sdata->local;
	struct ieee80211_mgmt *mgmt;
	sk_buff_t *skb;
	u16 capab;

	skb = dev_alloc_skb(IEEE80211_MIN_ACTION_SIZE(addba_req) + 2 +
			    sizeof(struct ieee80211_addba_ext_ie) +
			    local->hw.extra_tx_headroom);
	if (!skb)
		return;
	skb_reserve(skb, local->hw.extra_tx_headroom);
	mgmt = skb_put_zero(skb, IEEE80211_MIN_ACTION_SIZE(addba_req));
	memcpy(mgmt->da, sta->sta.addr, ETH_ALEN);
	memcpy(mgmt->sa, sdata->vif.addr, ETH_ALEN);
	if (sdata->vif.type == NL80211_IFTYPE_STATION ||
	    sdata->vif.type == NL80211_IFTYPE_P2P_CLIENT)
		memcpy(mgmt->bssid, sdata->deflink.mgd.bssid, ETH_ALEN);
	else
		memcpy(mgmt->bssid, sdata->vif.addr, ETH_ALEN);
	mgmt->frame_control = cpu_to_le16(IEEE80211_FTYPE_MGMT |
					  IEEE80211_STYPE_ACTION);
	mgmt->u.action.category = WLAN_CATEGORY_BACK;
	mgmt->u.action.action_code = WLAN_ACTION_ADDBA_REQ;
	mgmt->u.action.addba_req.dialog_token = dialog_token;
	/* immediate BlockAck, A-MSDUs inside the A-MPDU welcome */
	capab = IEEE80211_ADDBA_PARAM_AMSDU_MASK;
	capab |= IEEE80211_ADDBA_PARAM_POLICY_MASK;
	capab |= u16_encode_bits(tid, IEEE80211_ADDBA_PARAM_TID_MASK);
	capab |= u16_encode_bits(buf_size, IEEE80211_ADDBA_PARAM_BUF_SIZE_MASK);
	mgmt->u.action.addba_req.capab = cpu_to_le16(capab);
	mgmt->u.action.addba_req.timeout = cpu_to_le16(timeout);
	mgmt->u.action.addba_req.start_seq_num = cpu_to_le16((u16)(ssn << 4));
	if (sta->sta.deflink.he_cap.has_he) {
		/* the ADDBA extension: no fragmentation, the window bits
		 * above the 10-bit field (EHT windows of 512/1024) */
		u8 *pos = skb_put_zero(skb, 2 + sizeof(struct ieee80211_addba_ext_ie));
		struct ieee80211_addba_ext_ie *ext;

		pos[0] = WLAN_EID_ADDBA_EXT;
		pos[1] = sizeof(struct ieee80211_addba_ext_ie);
		ext = (void *)(pos + 2);
		ext->data = IEEE80211_ADDBA_EXT_NO_FRAG;
		ext->data |= u8_encode_bits((u8)(buf_size >>
						 IEEE80211_ADDBA_EXT_BUF_SIZE_SHIFT),
					    IEEE80211_ADDBA_EXT_BUF_SIZE_MASK);
	}
	ieee80211_tx_skb_tid(sdata, skb, tid, -1);
}

static void n80211_send_addba_with_timeout(struct sta_info *sta,
					   struct tid_ampdu_tx *tid_tx)
{
	struct ieee80211_local *local = sta->local;
	u8 tid = tid_tx->tid;
	u16 buf_size;

	lockdep_assert_wiphy(local->hw.wiphy);
	/* a stop request that came in meanwhile: the session work, queued
	 * again by it, ends the session instead */
	if (test_bit(HT_AGG_STATE_STOPPING, &tid_tx->state) ||
	    test_bit(HT_AGG_STATE_WANT_STOP, &tid_tx->state))
		return;
	/* the recipient has this long to answer */
	mod_timer(&tid_tx->addba_resp_timer, jiffies + HT_ADDBA_RESP_INTERVAL);
	spin_lock_bh(&sta->lock);
	sta->ampdu_mlme.last_addba_req_time[tid] = jiffies;
	sta->ampdu_mlme.addba_req_num[tid]++;
	spin_unlock_bh(&sta->lock);

	if (sta->sta.deflink.eht_cap.has_eht ||
	    ieee80211_hw_check(&local->hw, STRICT))
		buf_size = local->hw.max_tx_aggregation_subframes;
	else if (sta->sta.deflink.he_cap.has_he)
		buf_size = min_t(u16, local->hw.max_tx_aggregation_subframes,
				 IEEE80211_MAX_AMPDU_BUF_HE);
	else
		/* the full HT window: some access points misbehave when
		 * offered less than they can take */
		buf_size = IEEE80211_MAX_AMPDU_BUF_HT;
	n80211_send_addba_request(sta, tid, tid_tx->dialog_token, tid_tx->ssn,
				  buf_size, tid_tx->timeout);
	WARN_ON_ONCE(test_and_set_bit(HT_AGG_STATE_SENT_ADDBA, &tid_tx->state));
}

/* ===========================================================================
 * Timers (softirq): they only ask for a stop
 * ======================================================================== */

static void n80211_addba_resp_timer_expired(struct timer_list *t)
{
	struct tid_ampdu_tx *tid_tx = from_timer(tid_tx, t, addba_resp_timer);
	struct sta_info *sta = tid_tx->sta;

	if (test_bit(HT_AGG_STATE_RESPONSE_RECEIVED, &tid_tx->state))
		return;
	sdata_dbg(sta->sdata, "no ADDBA response from %pM tid %d\n",
		  sta->sta.addr, tid_tx->tid);
	ieee80211_stop_tx_ba_session(&sta->sta, tid_tx->tid);
}

static void n80211_tx_session_timer_expired(struct timer_list *t)
{
	struct tid_ampdu_tx *tid_tx = from_timer(tid_tx, t, session_timer);
	struct sta_info *sta = tid_tx->sta;
	unsigned long timeout;

	if (test_bit(HT_AGG_STATE_STOPPING, &tid_tx->state))
		return;
	timeout = READ_ONCE(tid_tx->last_tx) + TU_TO_JIFFIES(tid_tx->timeout);
	if (time_is_after_jiffies(timeout)) {
		mod_timer(&tid_tx->session_timer, timeout);
		return;
	}
	sdata_dbg(sta->sdata, "TX BA session of %pM tid %d idle, stopping\n",
		  sta->sta.addr, tid_tx->tid);
	ieee80211_stop_tx_ba_session(&sta->sta, tid_tx->tid);
}

/* ===========================================================================
 * Starting
 * ======================================================================== */

int ieee80211_start_tx_ba_session(struct ieee80211_sta *pubsta, u16 tid,
				  u16 timeout)
{
	struct sta_info *sta = container_of_sta(pubsta);
	struct ieee80211_sub_if_data *sdata = sta->sdata;
	struct ieee80211_local *local = sdata->local;
	struct tid_ampdu_tx *tid_tx, *fresh;
	int ret = 0;

	if (!pubsta->deflink.ht_cap.ht_supported &&
	    !pubsta->deflink.vht_cap.vht_supported &&
	    !pubsta->deflink.he_cap.has_he &&
	    !pubsta->deflink.eht_cap.has_eht)
		return -EINVAL;
	if (WARN_ON_ONCE(!local->ops->ampdu_action))
		return -EINVAL;
	if (tid >= IEEE80211_NUM_TIDS ||
	    !ieee80211_hw_check(&local->hw, AMPDU_AGGREGATION) ||
	    ieee80211_hw_check(&local->hw, TX_AMPDU_SETUP_IN_HW))
		return -EINVAL;
	if (WARN_ON_ONCE(tid >= IEEE80211_FIRST_TSPEC_TSID))
		return -EINVAL;
	/* sessions with the access point of a client interface, or with an
	 * associated station of our AP (ap.c) */
	if (sdata->vif.type != NL80211_IFTYPE_STATION &&
	    sdata->vif.type != NL80211_IFTYPE_P2P_CLIENT &&
	    sdata->vif.type != NL80211_IFTYPE_AP)
		return -EINVAL;
	if (sdata->vif.type == NL80211_IFTYPE_AP &&
	    !test_sta_flag(sta, WLAN_STA_ASSOC))
		return -EINVAL;
	if (test_sta_flag(sta, WLAN_STA_BLOCK_BA))
		return -EINVAL;
	/* protected management frames: not before the keys are in */
	if (test_sta_flag(sta, WLAN_STA_MFP) &&
	    !test_sta_flag(sta, WLAN_STA_AUTHORIZED))
		return -EINVAL;
	if (!sta->sta.txq[tid])
		return -EINVAL;
	/* The transmit path asks for every frame: the answer for a busy TID
	 * or a peer that refuses costs no allocation (rechecked below). */
	if (rcu_access_pointer(sta->ampdu_mlme.tid_tx[tid]) ||
	    READ_ONCE(sta->ampdu_mlme.tid_start_tx[tid]))
		return -EAGAIN;
	if (READ_ONCE(sta->ampdu_mlme.addba_req_num[tid]) > HT_AGG_BURST_RETRIES &&
	    (READ_ONCE(sta->ampdu_mlme.addba_req_num[tid]) > HT_AGG_MAX_RETRIES ||
	     time_before(jiffies,
			 READ_ONCE(sta->ampdu_mlme.last_addba_req_time[tid]) +
				 HT_AGG_RETRIES_PERIOD)))
		return -EBUSY;

	/* allocated outside the lock, dropped again when not needed */
	fresh = kzalloc(sizeof(*fresh), GFP_ATOMIC);
	if (!fresh)
		return -ENOMEM;

	spin_lock_bh(&sta->lock);
	/* the recipient refused too often: it does not want A-MPDUs */
	if (sta->ampdu_mlme.addba_req_num[tid] > HT_AGG_MAX_RETRIES) {
		ret = -EBUSY;
		goto unlock;
	}
	/* after a few quick attempts, spread them out */
	if (sta->ampdu_mlme.addba_req_num[tid] > HT_AGG_BURST_RETRIES &&
	    time_before(jiffies, sta->ampdu_mlme.last_addba_req_time[tid] +
				     HT_AGG_RETRIES_PERIOD)) {
		ret = -EBUSY;
		goto unlock;
	}
	tid_tx = n80211_tid_tx_locked(sta, tid);
	if (tid_tx || sta->ampdu_mlme.tid_start_tx[tid]) {
		/* the TID is set up or being set up already */
		ret = -EAGAIN;
		goto unlock;
	}
	tid_tx = fresh;
	fresh = NULL;
	__set_bit(HT_AGG_STATE_WANT_START, &tid_tx->state);
	tid_tx->timeout = timeout;
	tid_tx->sta = sta;
	tid_tx->tid = (u8)tid;
	timer_setup(&tid_tx->addba_resp_timer, n80211_addba_resp_timer_expired,
		    0);
	timer_setup(&tid_tx->session_timer, n80211_tx_session_timer_expired,
		    TIMER_DEFERRABLE);
	sta->ampdu_mlme.dialog_token_allocator++;
	tid_tx->dialog_token = sta->ampdu_mlme.dialog_token_allocator;
	/* the session work takes it over */
	sta->ampdu_mlme.tid_start_tx[tid] = tid_tx;
	wiphy_work_queue(local->hw.wiphy, &sta->ampdu_mlme.work);
 unlock:
	spin_unlock_bh(&sta->lock);
	kfree(fresh);
	return ret;
}
EXPORT_SYMBOL(ieee80211_start_tx_ba_session);

void ieee80211_tx_ba_session_handle_start(struct sta_info *sta, int tid)
{
	struct ieee80211_local *local = sta->local;
	struct ieee80211_sub_if_data *sdata = sta->sdata;
	struct tid_ampdu_tx *tid_tx;
	struct ieee80211_ampdu_params params = {
		.sta = &sta->sta,
		.action = IEEE80211_AMPDU_TX_START,
		.tid = (u16)tid,
		.buf_size = 0,
		.amsdu = false,
		.timeout = 0,
	};
	int ret;

	lockdep_assert_wiphy(local->hw.wiphy);
	tid_tx = n80211_tid_tx_wiphy(sta, tid);
	if (WARN_ON_ONCE(!tid_tx))
		return;
	clear_bit(HT_AGG_STATE_WANT_START, &tid_tx->state);
	/* Once the frames already on their way into the driver are
	 * through, the next sequence number is the start of the session
	 * (frames after it go out without A-MPDU until the session is
	 * operational). */
	synchronize_net();
	params.ssn = sta->tid_seq[tid] >> 4;
	ret = drv_ampdu_action(local, sdata, &params);
	/* (drivers that number frames themselves report their own SSN) */
	tid_tx->ssn = params.ssn;
	if (ret == IEEE80211_AMPDU_TX_START_DELAY_ADDBA) {
		/* the driver calls ieee80211_start_tx_ba_cb_irqsafe() */
		return;
	} else if (ret == IEEE80211_AMPDU_TX_START_IMMEDIATE) {
		set_bit(HT_AGG_STATE_DRV_READY, &tid_tx->state);
	} else if (ret) {
		sdata_dbg(sdata, "TX BA session for %pM tid %d refused by the driver (%d)\n",
			  sta->sta.addr, tid, ret);
		spin_lock_bh(&sta->lock);
		rcu_assign_pointer(sta->ampdu_mlme.tid_tx[tid], NULL);
		spin_unlock_bh(&sta->lock);
		n80211_agg_start_txq(sta, tid, false);
		kfree_rcu(tid_tx, rcu_head);
		return;
	}
	n80211_send_addba_with_timeout(sta, tid_tx);
}

static void n80211_agg_tx_operational(struct ieee80211_local *local,
				      struct sta_info *sta, u16 tid)
{
	struct tid_ampdu_tx *tid_tx;
	struct ieee80211_ampdu_params params = {
		.sta = &sta->sta,
		.action = IEEE80211_AMPDU_TX_OPERATIONAL,
		.tid = tid,
		.timeout = 0,
		.ssn = 0,
	};

	lockdep_assert_wiphy(local->hw.wiphy);
	tid_tx = n80211_tid_tx_wiphy(sta, tid);
	if (WARN_ON_ONCE(!tid_tx))
		return;
	params.buf_size = tid_tx->buf_size;
	params.amsdu = tid_tx->amsdu;
	sdata_dbg(sta->sdata, "A-MPDU on for %pM tid %d (window %d)\n",
		  sta->sta.addr, tid, tid_tx->buf_size);
	drv_ampdu_action(local, sta->sdata, &params);
	spin_lock_bh(&sta->lock);
	set_bit(HT_AGG_STATE_OPERATIONAL, &tid_tx->state);
	spin_unlock_bh(&sta->lock);
	n80211_agg_start_txq(sta, tid, true);
}

void ieee80211_start_tx_ba_cb(struct sta_info *sta, int tid,
			      struct tid_ampdu_tx *tid_tx)
{
	lockdep_assert_wiphy(sta->local->hw.wiphy);
	if (WARN_ON_ONCE(test_and_set_bit(HT_AGG_STATE_DRV_READY,
					  &tid_tx->state)))
		return;
	if (test_bit(HT_AGG_STATE_STOPPING, &tid_tx->state) ||
	    test_bit(HT_AGG_STATE_WANT_STOP, &tid_tx->state))
		return;
	if (!test_bit(HT_AGG_STATE_SENT_ADDBA, &tid_tx->state)) {
		/* the driver delayed the request until now */
		n80211_send_addba_with_timeout(sta, tid_tx);
		return;
	}
	if (test_bit(HT_AGG_STATE_RESPONSE_RECEIVED, &tid_tx->state))
		n80211_agg_tx_operational(sta->local, sta, (u16)tid);
}

/* The session of an address and TID, for the driver callbacks (RCU). */
static struct tid_ampdu_tx *n80211_lookup_tid_tx(struct ieee80211_sub_if_data *sdata,
						 const u8 *ra, u16 tid,
						 struct sta_info **sta)
{
	if (tid >= IEEE80211_NUM_TIDS)
		return NULL;
	*sta = sta_info_get_bss(sdata, ra);
	if (!*sta)
		return NULL;
	return rcu_dereference((*sta)->ampdu_mlme.tid_tx[tid]);
}

void ieee80211_start_tx_ba_cb_irqsafe(struct ieee80211_vif *vif,
				      const u8 *ra, u16 tid)
{
	struct ieee80211_sub_if_data *sdata = vif_to_sdata(vif);
	struct tid_ampdu_tx *tid_tx;
	struct sta_info *sta;

	rcu_read_lock();
	tid_tx = n80211_lookup_tid_tx(sdata, ra, tid, &sta);
	if (tid_tx) {
		set_bit(HT_AGG_STATE_START_CB, &tid_tx->state);
		wiphy_work_queue(sdata->local->hw.wiphy, &sta->ampdu_mlme.work);
	} else {
		sdata_dbg(sdata, "TX BA start callback for %pM tid %d without a session\n",
			  ra, tid);
	}
	rcu_read_unlock();
}
EXPORT_SYMBOL(ieee80211_start_tx_ba_cb_irqsafe);

void ieee80211_process_addba_resp(struct ieee80211_local *local,
				  struct sta_info *sta,
				  struct ieee80211_mgmt *mgmt, size_t len)
{
	size_t fixed = IEEE80211_MIN_ACTION_SIZE(addba_resp);
	struct tid_ampdu_tx *tid_tx;
	struct ieee80211_txq *txq;
	u16 capab, tid, buf_size;
	bool amsdu;

	lockdep_assert_wiphy(local->hw.wiphy);
	if (len < fixed)
		return;
	capab = le16_to_cpu(mgmt->u.action.addba_resp.capab);
	amsdu = capab & IEEE80211_ADDBA_PARAM_AMSDU_MASK;
	tid = u16_get_bits(capab, IEEE80211_ADDBA_PARAM_TID_MASK);
	buf_size = u16_get_bits(capab, IEEE80211_ADDBA_PARAM_BUF_SIZE_MASK);
	if (tid >= IEEE80211_NUM_TIDS)
		return;
	if (len > fixed && sta->sta.deflink.eht_cap.has_eht) {
		/* windows beyond 1023: the extension element's high bits */
		const struct element *ext;

		ext = cfg80211_find_elem(WLAN_EID_ADDBA_EXT,
					 mgmt->u.action.addba_resp.variable,
					 (int)(len - fixed));
		if (ext && ext->datalen >= 1 && buf_size)
			buf_size |= (u16)(u8_get_bits(ext->data[0],
						      IEEE80211_ADDBA_EXT_BUF_SIZE_MASK)
					  << IEEE80211_ADDBA_EXT_BUF_SIZE_SHIFT);
	}
	buf_size = min_t(u16, buf_size, local->hw.max_tx_aggregation_subframes);

	txq = sta->sta.txq[tid];
	if (!amsdu && txq)
		set_bit(IEEE80211_TXQ_NO_AMSDU, &to_txq_info(txq)->flags);

	tid_tx = n80211_tid_tx_wiphy(sta, tid);
	if (!tid_tx)
		return;
	if (mgmt->u.action.addba_resp.dialog_token != tid_tx->dialog_token) {
		sdata_dbg(sta->sdata, "ADDBA response from %pM tid %d with a stale token\n",
			  sta->sta.addr, tid);
		return;
	}
	timer_delete_sync(&tid_tx->addba_resp_timer);
	/* the response timer may have asked for a stop already */
	if (test_bit(HT_AGG_STATE_WANT_STOP, &tid_tx->state) ||
	    test_bit(HT_AGG_STATE_STOPPING, &tid_tx->state))
		return;
	/* a successful response carries a window of at least one */
	if (le16_to_cpu(mgmt->u.action.addba_resp.status) ==
		    WLAN_STATUS_SUCCESS && buf_size) {
		if (test_and_set_bit(HT_AGG_STATE_RESPONSE_RECEIVED,
				     &tid_tx->state))
			return; /* a duplicate */
		tid_tx->buf_size = buf_size;
		tid_tx->amsdu = amsdu;
		if (test_bit(HT_AGG_STATE_DRV_READY, &tid_tx->state))
			n80211_agg_tx_operational(local, sta, tid);
		spin_lock_bh(&sta->lock);
		sta->ampdu_mlme.addba_req_num[tid] = 0;
		spin_unlock_bh(&sta->lock);
		tid_tx->timeout = le16_to_cpu(mgmt->u.action.addba_resp.timeout);
		if (tid_tx->timeout) {
			WRITE_ONCE(tid_tx->last_tx, jiffies);
			mod_timer(&tid_tx->session_timer,
				  TU_TO_EXP_TIME(tid_tx->timeout));
		}
	} else {
		__ieee80211_stop_tx_ba_session(sta, tid, AGG_STOP_DECLINED);
	}
}

/* ===========================================================================
 * Stopping
 * ======================================================================== */

int __ieee80211_stop_tx_ba_session(struct sta_info *sta, u16 tid,
				   enum ieee80211_agg_stop_reason reason)
{
	struct ieee80211_local *local = sta->local;
	struct tid_ampdu_tx *tid_tx, *start;
	struct ieee80211_ampdu_params params = {
		.sta = &sta->sta,
		.tid = tid,
		.buf_size = 0,
		.amsdu = false,
		.timeout = 0,
		.ssn = 0,
	};
	int ret;

	lockdep_assert_wiphy(local->hw.wiphy);
	if (tid >= IEEE80211_NUM_TIDS)
		return -EINVAL;
	switch (reason) {
	case AGG_STOP_DECLINED:
	case AGG_STOP_LOCAL_REQUEST:
	case AGG_STOP_PEER_REQUEST:
		params.action = IEEE80211_AMPDU_TX_STOP_CONT;
		break;
	case AGG_STOP_DESTROY_STA:
		params.action = IEEE80211_AMPDU_TX_STOP_FLUSH;
		break;
	default:
		WARN_ON_ONCE(1);
		return -EINVAL;
	}

	spin_lock_bh(&sta->lock);
	/* a session that was only requested */
	start = sta->ampdu_mlme.tid_start_tx[tid];
	sta->ampdu_mlme.tid_start_tx[tid] = NULL;
	tid_tx = n80211_tid_tx_locked(sta, tid);
	if (!tid_tx) {
		spin_unlock_bh(&sta->lock);
		kfree(start);
		return -ENOENT;
	}
	/* stopping already: only the station's destruction is news to
	 * the driver */
	if (test_bit(HT_AGG_STATE_STOPPING, &tid_tx->state)) {
		spin_unlock_bh(&sta->lock);
		kfree(start);
		if (reason != AGG_STOP_DESTROY_STA)
			return -EALREADY;
		params.action = IEEE80211_AMPDU_TX_STOP_FLUSH_CONT;
		ret = drv_ampdu_action(local, sta->sdata, &params);
		WARN_ON_ONCE(ret);
		return 0;
	}
	if (test_bit(HT_AGG_STATE_WANT_START, &tid_tx->state)) {
		/* the driver never heard of it */
		rcu_assign_pointer(sta->ampdu_mlme.tid_tx[tid], NULL);
		spin_unlock_bh(&sta->lock);
		kfree(start);
		n80211_agg_start_txq(sta, tid, false);
		kfree_rcu(tid_tx, rcu_head);
		return 0;
	}
	set_bit(HT_AGG_STATE_STOPPING, &tid_tx->state);
	n80211_agg_stop_txq(sta, tid);
	spin_unlock_bh(&sta->lock);
	kfree(start);

	sdata_dbg(sta->sdata, "stopping TX BA session of %pM tid %d\n",
		  sta->sta.addr, tid);
	timer_delete_sync(&tid_tx->addba_resp_timer);
	timer_delete_sync(&tid_tx->session_timer);
	clear_bit(HT_AGG_STATE_OPERATIONAL, &tid_tx->state);
	/* frames dequeued with IEEE80211_TX_CTL_AMPDU before the stop must
	 * reach the driver before it hears of the stop */
	if (!local->in_reconfig)
		synchronize_net();
	tid_tx->stop_initiator = reason == AGG_STOP_PEER_REQUEST ?
					 WLAN_BACK_RECIPIENT :
					 WLAN_BACK_INITIATOR;
	tid_tx->tx_stop = reason == AGG_STOP_LOCAL_REQUEST;
	ret = drv_ampdu_action(local, sta->sdata, &params);
	/* going back to plain transmission must not fail */
	WARN_ON_ONCE(ret);
	/* With the station's destruction the driver need not call back:
	 * the session stays (stopped, its TXQ halted) until the station
	 * is freed, so no frame of the TID reaches the driver again. */
	return 0;
}

int ieee80211_stop_tx_ba_session(struct ieee80211_sta *pubsta, u16 tid)
{
	struct sta_info *sta = container_of_sta(pubsta);
	struct ieee80211_local *local = sta->local;
	struct tid_ampdu_tx *tid_tx;
	int ret = 0;

	if (!local->ops->ampdu_action)
		return -EINVAL;
	if (tid >= IEEE80211_NUM_TIDS)
		return -EINVAL;
	spin_lock_bh(&sta->lock);
	tid_tx = n80211_tid_tx_locked(sta, tid);
	if (!tid_tx) {
		ret = -ENOENT;
		goto unlock;
	}
	if (test_bit(HT_AGG_STATE_STOPPING, &tid_tx->state))
		goto unlock; /* in progress */
	set_bit(HT_AGG_STATE_WANT_STOP, &tid_tx->state);
	wiphy_work_queue(local->hw.wiphy, &sta->ampdu_mlme.work);
 unlock:
	spin_unlock_bh(&sta->lock);
	return ret;
}
EXPORT_SYMBOL(ieee80211_stop_tx_ba_session);

void ieee80211_stop_tx_ba_cb(struct sta_info *sta, int tid,
			     struct tid_ampdu_tx *tid_tx)
{
	struct ieee80211_sub_if_data *sdata = sta->sdata;
	bool send_delba;

	lockdep_assert_wiphy(sta->local->hw.wiphy);
	spin_lock_bh(&sta->lock);
	if (!test_bit(HT_AGG_STATE_STOPPING, &tid_tx->state)) {
		spin_unlock_bh(&sta->lock);
		sdata_dbg(sdata, "unexpected TX BA stop callback for %pM tid %d\n",
			  sta->sta.addr, tid);
		return;
	}
	send_delba = tid_tx->stop_initiator == WLAN_BACK_INITIATOR &&
		     tid_tx->tx_stop;
	/* the transmit path no longer finds it */
	rcu_assign_pointer(sta->ampdu_mlme.tid_tx[tid], NULL);
	spin_unlock_bh(&sta->lock);
	kfree_rcu(tid_tx, rcu_head);
	n80211_agg_start_txq(sta, tid, false);
	if (send_delba)
		ieee80211_send_delba(sdata, sta->sta.addr, (u16)tid,
				     WLAN_BACK_INITIATOR,
				     WLAN_REASON_QSTA_NOT_USE);
}

void ieee80211_stop_tx_ba_cb_irqsafe(struct ieee80211_vif *vif,
				     const u8 *ra, u16 tid)
{
	struct ieee80211_sub_if_data *sdata = vif_to_sdata(vif);
	struct tid_ampdu_tx *tid_tx;
	struct sta_info *sta;

	rcu_read_lock();
	tid_tx = n80211_lookup_tid_tx(sdata, ra, tid, &sta);
	if (tid_tx) {
		set_bit(HT_AGG_STATE_STOP_CB, &tid_tx->state);
		wiphy_work_queue(sdata->local->hw.wiphy, &sta->ampdu_mlme.work);
	} else {
		sdata_dbg(sdata, "TX BA stop callback for %pM tid %d without a session\n",
			  ra, tid);
	}
	rcu_read_unlock();
}
EXPORT_SYMBOL(ieee80211_stop_tx_ba_cb_irqsafe);

void ieee80211_refresh_tx_agg_session_timer(struct ieee80211_sta *pubsta,
					    u16 tid)
{
	struct sta_info *sta = container_of_sta(pubsta);
	struct tid_ampdu_tx *tid_tx;

	if (WARN_ON_ONCE(tid >= IEEE80211_NUM_TIDS))
		return;
	rcu_read_lock();
	tid_tx = rcu_dereference(sta->ampdu_mlme.tid_tx[tid]);
	if (tid_tx)
		WRITE_ONCE(tid_tx->last_tx, jiffies);
	rcu_read_unlock();
}
EXPORT_SYMBOL(ieee80211_refresh_tx_agg_session_timer);

/* ===========================================================================
 * The session work's TX part and the station's end
 * ======================================================================== */

/* Called by ieee80211_ba_session_work() for every TID (wiphy lock held).
 * blocked: no new sessions (the station is going away or reconfigured). */
void ieee80211_agg_tx_session_work(struct sta_info *sta, int tid, bool blocked)
{
	struct tid_ampdu_tx *tid_tx;

	lockdep_assert_wiphy(sta->local->hw.wiphy);
	spin_lock_bh(&sta->lock);
	tid_tx = sta->ampdu_mlme.tid_start_tx[tid];
	if (!blocked && tid_tx) {
		sta->ampdu_mlme.tid_start_tx[tid] = NULL;
		if (n80211_tid_tx_locked(sta, tid)) {
			/* lost a race with another start */
			spin_unlock_bh(&sta->lock);
			kfree(tid_tx);
			return;
		}
		/* the session goes live; the TID's frames keep going out
		 * (without A-MPDU) until it is operational, an ADDBA that
		 * is declined or never answered holds nothing back */
		rcu_assign_pointer(sta->ampdu_mlme.tid_tx[tid], tid_tx);
		spin_unlock_bh(&sta->lock);
		ieee80211_tx_ba_session_handle_start(sta, tid);
		return;
	}
	spin_unlock_bh(&sta->lock);

	tid_tx = n80211_tid_tx_wiphy(sta, tid);
	if (!tid_tx)
		return;
	if (!blocked && test_and_clear_bit(HT_AGG_STATE_START_CB, &tid_tx->state))
		ieee80211_start_tx_ba_cb(sta, tid, tid_tx);
	if (test_and_clear_bit(HT_AGG_STATE_WANT_STOP, &tid_tx->state))
		__ieee80211_stop_tx_ba_session(sta, (u16)tid,
					       AGG_STOP_LOCAL_REQUEST);
	/* last: the callback frees the session */
	if (test_and_clear_bit(HT_AGG_STATE_STOP_CB, &tid_tx->state))
		ieee80211_stop_tx_ba_cb(sta, tid, tid_tx);
}

/* sta_info_free(): what is left of the sessions (the station is out of
 * every table and an RCU grace period has passed). */
void ieee80211_agg_tx_free_sta(struct sta_info *sta)
{
	int i;

	for (i = 0; i < IEEE80211_NUM_TIDS; i++) {
		struct tid_ampdu_tx *tid_tx;

		tid_tx = sta->ampdu_mlme.tid_start_tx[i];
		sta->ampdu_mlme.tid_start_tx[i] = NULL;
		kfree(tid_tx);
		tid_tx = rcu_dereference_raw(sta->ampdu_mlme.tid_tx[i]);
		RCU_INIT_POINTER(sta->ampdu_mlme.tid_tx[i], NULL);
		if (!tid_tx)
			continue;
		timer_delete_sync(&tid_tx->addba_resp_timer);
		timer_delete_sync(&tid_tx->session_timer);
		kfree(tid_tx);
	}
}

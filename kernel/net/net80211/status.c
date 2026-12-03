/* LikeOS net80211 -- transmit status: what the driver reports about the
 * frames it sent (acknowledged or not, the rates and retries) feeds the
 * station statistics, rate control, the MLME's connection monitor and
 * the status reports user space asked for (management frames sent over
 * nl80211, control port frames: by cookie).
 *
 * The frames whose sender wants a status keep a private copy in a small
 * table (local->ack_status, ack_status_lock) found again through
 * info->status_data; entries that never get a status time out.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "ieee80211_i.h"

#define N80211_ACK_TIMEOUT (10 * HZ)

/* ---- frames waiting for their status ---- */

static void n80211_ack_report(struct ieee80211_local *local, int idx,
			      bool acked)
{
	sk_buff_t *copy;
	struct ieee80211_sub_if_data *sdata;
	u64 cookie;
	bool ctrl_port, probe;
	unsigned long flags;

	spin_lock_irqsave(&local->ack_status_lock, flags);
	if (!local->ack_status[idx].used) {
		spin_unlock_irqrestore(&local->ack_status_lock, flags);
		return;
	}
	copy = local->ack_status[idx].skb;
	sdata = local->ack_status[idx].sdata;
	cookie = local->ack_status[idx].cookie;
	ctrl_port = local->ack_status[idx].ctrl_port;
	probe = local->ack_status[idx].probe;
	local->ack_status[idx].probe = false;
	local->ack_status[idx].skb = NULL;
	local->ack_status[idx].used = false;
	spin_unlock_irqrestore(&local->ack_status_lock, flags);
	if (!copy)
		return;
	if (sdata && ieee80211_sdata_running(sdata)) {
		if (probe && sdata->dev && copy->len >= 10) {
			struct ieee80211_hdr *h = (void *)copy->data;

			cfg80211_probe_status(sdata->dev, h->addr1, cookie, -1,
					      acked, 0, false, GFP_ATOMIC);
		} else if (ctrl_port) {
			cfg80211_control_port_tx_status(&sdata->wdev, cookie,
							copy->data, copy->len,
							acked, GFP_ATOMIC);
		} else {
			struct cfg80211_tx_status st = {
				.cookie = cookie,
				.buf = copy->data,
				.len = copy->len,
				.ack = acked,
			};

			cfg80211_mgmt_tx_status_ext(&sdata->wdev, &st,
						    GFP_ATOMIC);
		}
	}
	kfree_skb(copy);
}

int ieee80211_store_ack_skb(struct ieee80211_sub_if_data *sdata,
			    const sk_buff_t *frame, u64 cookie, bool ctrl_port)
{
	struct ieee80211_local *local = sdata->local;
	sk_buff_t *copy;
	unsigned long flags;
	int i, id = 0, stale = -1;

	copy = skb_copy(frame, GFP_ATOMIC);
	if (!copy)
		return 0;
	spin_lock_irqsave(&local->ack_status_lock, flags);
	for (i = 1; i < N80211_ACK_STATUS_MAX; i++) {
		if (!local->ack_status[i].used) {
			id = i;
			break;
		}
		if (stale < 0 &&
		    time_after(jiffies, local->ack_status[i].time +
						N80211_ACK_TIMEOUT))
			stale = i;
	}
	spin_unlock_irqrestore(&local->ack_status_lock, flags);
	if (!id && stale > 0) {
		/* the oldest one never got a status: report it lost */
		n80211_ack_report(local, stale, false);
		id = stale;
	}
	if (!id) {
		kfree_skb(copy);
		return 0;
	}
	spin_lock_irqsave(&local->ack_status_lock, flags);
	if (local->ack_status[id].used) {
		spin_unlock_irqrestore(&local->ack_status_lock, flags);
		kfree_skb(copy);
		return 0;
	}
	local->ack_status[id].used = true;
	local->ack_status[id].skb = copy;
	local->ack_status[id].sdata = sdata;
	local->ack_status[id].cookie = cookie;
	local->ack_status[id].ctrl_port = ctrl_port;
	local->ack_status[id].time = jiffies;
	spin_unlock_irqrestore(&local->ack_status_lock, flags);
	return id;
}

/* a PROBE_CLIENT null frame: the status becomes a PROBE_CLIENT event */
int ieee80211_store_ack_probe(struct ieee80211_sub_if_data *sdata,
			      const sk_buff_t *frame, u64 cookie)
{
	struct ieee80211_local *local = sdata->local;
	unsigned long flags;
	int id = ieee80211_store_ack_skb(sdata, frame, cookie, false);

	if (id > 0) {
		spin_lock_irqsave(&local->ack_status_lock, flags);
		local->ack_status[id].probe = true;
		spin_unlock_irqrestore(&local->ack_status_lock, flags);
	}
	return id;
}

void ieee80211_ack_skb_to_info(sk_buff_t *skb, int ack_id)
{
	struct ieee80211_tx_info *info = IEEE80211_SKB_CB(skb);

	if (ack_id <= 0)
		return;
	info->status_data_idr = 1;
	info->status_data = (u32)ack_id;
	info->flags |= IEEE80211_TX_CTL_REQ_TX_STATUS;
}

void ieee80211_ack_status_purge(struct ieee80211_local *local)
{
	for (int i = 1; i < N80211_ACK_STATUS_MAX; i++)
		n80211_ack_report(local, i, false);
}

void ieee80211_ack_status_purge_sdata(struct ieee80211_sub_if_data *sdata)
{
	struct ieee80211_local *local = sdata->local;

	for (int i = 1; i < N80211_ACK_STATUS_MAX; i++)
		if (READ_ONCE(local->ack_status[i].sdata) == sdata)
			n80211_ack_report(local, i, false);
}

void ieee80211_report_used_skb(struct ieee80211_local *local, sk_buff_t *skb,
			       bool dropped, ktime_t ack_hwtstamp)
{
	struct ieee80211_tx_info *info = IEEE80211_SKB_CB(skb);

	(void)ack_hwtstamp;
	if (info->status_data_idr && info->status_data &&
	    info->status_data < N80211_ACK_STATUS_MAX) {
		bool acked = !dropped && (info->flags & IEEE80211_TX_STAT_ACK);

		n80211_ack_report(local, (int)info->status_data, acked);
	}
}

/* ---- the MLME's frames ---- */

static void ieee80211_mgd_frame_status(struct ieee80211_local *local,
				       sk_buff_t *skb, bool acked)
{
	struct ieee80211_hdr *hdr = (void *)skb->data;
	struct ieee80211_sub_if_data *sdata;

	(void)local;
	if (!skb->dev || skb->len < 24 || !ieee80211_is_mgmt(hdr->frame_control))
		return;
	sdata = IEEE80211_DEV_TO_SUB_IF(skb->dev);
	if (sdata->vif.type != NL80211_IFTYPE_STATION)
		return;
	if (ieee80211_is_auth(hdr->frame_control) ||
	    ieee80211_is_assoc_req(hdr->frame_control) ||
	    ieee80211_is_reassoc_req(hdr->frame_control)) {
		WRITE_ONCE(sdata->u.mgd.status_fc, hdr->frame_control);
		WRITE_ONCE(sdata->u.mgd.status_acked, acked);
		WRITE_ONCE(sdata->u.mgd.status_received, true);
		wiphy_work_queue(local->hw.wiphy, &sdata->work);
	}
}

/* ---- the driver's status calls ---- */

/* airtime queue limits: the frame's estimated airtime is no longer in
 * flight (its status came, or it was dropped) */
static void n80211_aql_release(struct ieee80211_local *local, sk_buff_t *skb,
			       struct sta_info *sta)
{
	struct ieee80211_tx_info *info = IEEE80211_SKB_CB(skb);
	u16 est = ieee80211_info_get_tx_time_est(info);

	if (!est || !(local->airtime_flags & AIRTIME_USE_AQL))
		return;
	ieee80211_info_set_tx_time_est(info, 0);
	if (!sta && info->control.vif && skb->len >= 10) {
		struct ieee80211_hdr *hdr = (void *)skb->data;

		sta = sta_info_get_bss(vif_to_sdata(info->control.vif),
				       hdr->addr1);
	}
	ieee80211_sta_update_pending_airtime(local, sta,
					     (u8)(skb->queue_mapping &
						  (IEEE80211_NUM_ACS - 1)),
					     est, true);
}

static void ieee80211_tx_status_stats(struct sta_info *sta,
				      struct ieee80211_tx_info *info,
				      int retry_count, bool acked,
				      bool noack_success)
{
	struct link_sta_info *ls = &sta->deflink;

	if (acked || noack_success) {
		ls->status_stats.last_ack = jiffies;
		if (info->status.flags & IEEE80211_TX_STATUS_ACK_SIGNAL_VALID) {
			ls->status_stats.last_ack_signal =
				(s8)info->status.ack_signal;
			ls->status_stats.ack_signal_filled = true;
			ewma_avg_signal_add(&ls->status_stats.avg_ack_signal,
					    (unsigned long)-info->status.ack_signal);
		}
	} else {
		ls->status_stats.retry_failed++;
		ls->status_stats.lost_packets++;
	}
	ls->status_stats.retry_count += (unsigned long)retry_count;
	if (info->status.rates[0].idx >= 0) {
		ls->tx_stats.last_rate = info->status.rates[0];
		sta_set_rate_info_tx(sta, &info->status.rates[0],
				     &ls->tx_stats.last_rate_info);
	}
}

void ieee80211_tx_status_ext(struct ieee80211_hw *hw,
			     struct ieee80211_tx_status *status)
{
	struct ieee80211_local *local = hw_to_local(hw);
	struct ieee80211_tx_info *info = status->info;
	sk_buff_t *skb = status->skb;
	struct sta_info *sta = NULL;
	int retry_count = 0, i;
	bool acked, noack_success;

	for (i = 0; i < IEEE80211_TX_MAX_RATES; i++) {
		if (info->status.rates[i].idx < 0)
			break;
		retry_count += info->status.rates[i].count;
	}
	if (retry_count > 0)
		retry_count--;
	acked = !!(info->flags & IEEE80211_TX_STAT_ACK);
	noack_success = !!(info->flags & IEEE80211_TX_STAT_NOACK_TRANSMITTED);
	N80211_STAT_INC(tx_status);

	rcu_read_lock();
	if (status->sta) {
		sta = container_of_sta(status->sta);
		ieee80211_tx_status_stats(sta, info, retry_count, acked,
					  noack_success);
		if (!ieee80211_hw_check(hw, HAS_RATE_CONTROL) &&
		    (!skb || !(info->flags & IEEE80211_TX_CTL_INJECTED)))
			rate_control_tx_status(local, status);
	}
	if (skb && skb->len >= 24) {
		struct ieee80211_hdr *hdr = (void *)skb->data;

		if (acked)
			local->dot11TransmittedFrameCount++;
		else
			local->dot11FailedCount++;
		if (retry_count > 0)
			local->dot11RetryCount++;
		if (retry_count > 1)
			local->dot11MultipleRetryCount++;
		/* A frame of an A-MPDU session the peer never acknowledged
		 * (no BlockAck came back): move its reorder window past it
		 * with a BlockAck request, else the peer holds the frames
		 * behind the gap until its reorder timeout. */
		if (sta && (info->flags & IEEE80211_TX_STAT_AMPDU_NO_BACK) &&
		    ieee80211_is_data_qos(hdr->frame_control) &&
		    skb->len >= ieee80211_hdrlen(hdr->frame_control)) {
			u8 tid = *ieee80211_get_qos_ctl(hdr) &
				 IEEE80211_QOS_CTL_TID_MASK;
			u16 ssn = (le16_to_cpu(hdr->seq_ctrl) + 0x10) &
				  IEEE80211_SCTL_SEQ;

			ieee80211_send_bar(&sta->sdata->vif, hdr->addr1, tid,
					   ssn);
		}
		/* the MLME tracks its probes and connection frames */
		if (sta && sta->sdata->vif.type == NL80211_IFTYPE_STATION &&
		    (ieee80211_is_any_nullfunc(hdr->frame_control) ||
		     ieee80211_is_probe_req(hdr->frame_control)))
			ieee80211_sta_tx_notify(sta->sdata, hdr, acked,
						info->status.tx_time);
		/* the stack's client power save: the AP took our PM=1 */
		if (sta && sta->sdata->vif.type == NL80211_IFTYPE_STATION &&
		    ieee80211_is_any_nullfunc(hdr->frame_control) &&
		    !(info->flags & IEEE80211_TX_CTL_INJECTED))
			ieee80211_ps_nullfunc_status(sta->sdata, hdr, acked);
		/* the end of a U-APSD service period of our AP's station */
		if (sta && (info->flags & IEEE80211_TX_STATUS_EOSP))
			ieee80211_ps_eosp_status(sta, skb);
		ieee80211_mgd_frame_status(local, skb, acked);
	}
	if (skb) {
		n80211_aql_release(local, skb, sta);
		if (local->monitors)
			ieee80211_tx_monitor(local, skb, retry_count, status);
	}
	rcu_read_unlock();
	if (skb) {
		ieee80211_report_used_skb(local, skb, false, status->ack_hwtstamp);
		/* (a driver's free_list stays empty: the frame is freed
		 * here, list linkage is not part of this skb) */
		dev_kfree_skb(skb);
	}
}
EXPORT_SYMBOL(ieee80211_tx_status_ext);

void ieee80211_tx_status_skb(struct ieee80211_hw *hw, struct sk_buff *skb)
{
	struct ieee80211_hdr *hdr = (void *)skb->data;
	struct ieee80211_local *local = hw_to_local(hw);
	struct ieee80211_tx_status status = {
		.skb = skb,
		.info = IEEE80211_SKB_CB(skb),
	};
	struct sta_info *sta;

	rcu_read_lock();
	if (skb->len >= 24) {
		struct ieee80211_sub_if_data *sdata = NULL;

		if (skb->dev)
			sdata = IEEE80211_DEV_TO_SUB_IF(skb->dev);
		if (sdata) {
			sta = sta_info_get_bss(sdata, hdr->addr1);
			if (sta && sta->uploaded)
				status.sta = &sta->sta;
		} else {
			struct ieee80211_sta *pub;

			pub = ieee80211_find_sta_by_ifaddr(hw, hdr->addr1,
							   hdr->addr2);
			status.sta = pub;
		}
	}
	(void)local;
	ieee80211_tx_status_ext(hw, &status);
	rcu_read_unlock();
}
EXPORT_SYMBOL(ieee80211_tx_status_skb);

void ieee80211_tx_rate_update(struct ieee80211_hw *hw,
			      struct ieee80211_sta *pubsta,
			      struct ieee80211_tx_info *info)
{
	struct ieee80211_local *local = hw_to_local(hw);
	struct ieee80211_tx_status status = {
		.info = info,
		.sta = pubsta,
	};

	if (!pubsta)
		return;
	rate_control_tx_status(local, &status);
}
EXPORT_SYMBOL(ieee80211_tx_rate_update);

void ieee80211_report_low_ack(struct ieee80211_sta *pubsta, u32 num_packets)
{
	struct sta_info *sta = container_of_sta(pubsta);

	cfg80211_cqm_pktloss_notify(sta->sdata->dev, sta->sta.addr,
				    num_packets, GFP_ATOMIC);
}
EXPORT_SYMBOL(ieee80211_report_low_ack);

void ieee80211_free_txskb(struct ieee80211_hw *hw, struct sk_buff *skb)
{
	struct ieee80211_local *local = hw_to_local(hw);

	if (!skb)
		return;
	rcu_read_lock();
	n80211_aql_release(local, skb, NULL);
	rcu_read_unlock();
	ieee80211_report_used_skb(local, skb, true, 0);
	dev_kfree_skb_any(skb);
}
EXPORT_SYMBOL(ieee80211_free_txskb);

void ieee80211_purge_tx_queue_internal(struct ieee80211_hw *hw,
				       struct sk_buff_head *skbs)
{
	sk_buff_t *skb;

	while ((skb = __skb_dequeue(skbs)))
		ieee80211_free_txskb(hw, skb);
}

void ieee80211_purge_tx_queue(struct ieee80211_hw *hw,
			      struct sk_buff_head *skbs)
{
	sk_buff_t *skb;

	while ((skb = skb_dequeue(skbs)))
		ieee80211_free_txskb(hw, skb);
}
EXPORT_SYMBOL(ieee80211_purge_tx_queue);

/* Transmitted frames reflected to the monitor interfaces with a radiotap
 * TX header (TX flags: failed / no ack, data retries, the rate), like
 * received frames (packet sockets only: rx.c ieee80211_rx_monitor). */
struct n80211_tx_rtap {
	struct ieee80211_radiotap_header_fixed hdr;
	u8 rate;
	u8 pad;
	__le16 tx_flags;
	u8 data_retries;
} __packed;

void ieee80211_tx_monitor(struct ieee80211_local *local, sk_buff_t *skb,
			  int retry_count, struct ieee80211_tx_status *status)
{
	struct ieee80211_tx_info *info = status->info;
	struct ieee80211_sub_if_data *sdata;
	struct ieee80211_supported_band *sband;
	u16 flags = 0;
	u8 rate = 0;

	if (list_empty_careful(&local->mon_list) || skb->len < 10)
		return;
	if (!(info->flags & IEEE80211_TX_STAT_ACK) &&
	    !(info->flags & IEEE80211_TX_CTL_NO_ACK))
		flags |= IEEE80211_RADIOTAP_F_TX_FAIL;
	if (info->flags & IEEE80211_TX_CTL_NO_ACK)
		flags |= IEEE80211_RADIOTAP_F_TX_NOACK;
	sband = info->band < NUM_NL80211_BANDS ?
			local->hw.wiphy->bands[info->band] : NULL;
	if (sband && info->status.rates[0].idx >= 0 &&
	    !(info->status.rates[0].flags & (IEEE80211_TX_RC_MCS |
					     IEEE80211_TX_RC_VHT_MCS)) &&
	    info->status.rates[0].idx < sband->n_bitrates)
		rate = (u8)DIV_ROUND_UP(sband->bitrates[info->status.rates[0].idx].bitrate,
					5);
	list_for_each_entry_rcu(sdata, &local->mon_list, u.mntr.list) {
		struct n80211_tx_rtap *rt;
		sk_buff_t *copy;

		if (!ieee80211_sdata_running(sdata) || !sdata->dev)
			continue;
		copy = skb_copy_expand(skb, sizeof(*rt), 0, GFP_ATOMIC);
		if (!copy)
			continue;
		rt = (void *)skb_push(copy, sizeof(*rt));
		memset(rt, 0, sizeof(*rt));
		rt->hdr.it_len = cpu_to_le16(sizeof(*rt));
		rt->hdr.it_present =
			cpu_to_le32(BIT(IEEE80211_RADIOTAP_RATE) |
				    BIT(IEEE80211_RADIOTAP_TX_FLAGS) |
				    BIT(IEEE80211_RADIOTAP_DATA_RETRIES));
		rt->rate = rate;
		rt->tx_flags = cpu_to_le16(flags);
		rt->data_retries = (u8)min_t(int, retry_count, 255);
		copy->dev = sdata->dev;
		skb_reset_mac_header(copy);
		copy->pkt_type = PACKET_OUTGOING;
		copy->protocol = ETH_P_802_2;
		if (__atomic_load_n(&packet_sockets_active, __ATOMIC_RELAXED))
			packet_rcv_tap(copy, ETH_P_802_2);
		kfree_skb(copy);
	}
}

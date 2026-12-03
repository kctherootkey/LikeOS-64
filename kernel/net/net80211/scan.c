/* LikeOS net80211 -- scanning.
 *
 * Hardware scan: drivers with hw_scan (iwlwifi, mt76, rtw89, ath10k+)
 * get the whole request (channels, SSIDs, the probe request elements per
 * band, a random address when asked) and report the end with
 * ieee80211_scan_completed(); beacons and probe responses they receive
 * meanwhile come through the normal receive path.
 * Software scan (the others): the scan work walks the channels -- leaves
 * the operating channel (the AP is told we doze with a null frame),
 * tunes (scan_chandef, the hardware configuration of config()-style
 * drivers), waits, sends probe requests on active channels, listens,
 * returns -- under the wiphy lock.
 * Every beacon/probe response seen while scanning (and the beacons of
 * the connected AP) updates the wireless core's BSS table.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "ieee80211_i.h"

#define IEEE80211_PROBE_DELAY (HZ / 33)
#define IEEE80211_CHANNEL_TIME (HZ / 33)
#define IEEE80211_PASSIVE_CHANNEL_TIME (HZ / 9)

struct cfg80211_bss *ieee80211_bss_info_update(struct ieee80211_local *local,
					       struct ieee80211_rx_status *rx_status,
					       struct ieee80211_mgmt *mgmt,
					       size_t len,
					       struct ieee80211_channel *channel)
{
	struct cfg80211_inform_bss bss_meta = {
		.boottime_ns = rx_status->boottime_ns,
	};
	struct cfg80211_bss *cbss;

	bss_meta.chan = channel;
	if (ieee80211_hw_check(&local->hw, SIGNAL_DBM))
		bss_meta.signal = rx_status->signal * 100;
	else if (ieee80211_hw_check(&local->hw, SIGNAL_UNSPEC))
		bss_meta.signal = (rx_status->signal * 100) /
				  (local->hw.max_signal ? local->hw.max_signal : 100);
	bss_meta.chains = rx_status->chains;
	memcpy(bss_meta.chain_signal, rx_status->chain_signal,
	       sizeof(bss_meta.chain_signal));
	if (!bss_meta.boottime_ns)
		bss_meta.boottime_ns = ktime_get_boottime_ns();
	cbss = cfg80211_inform_bss_frame_data(local->hw.wiphy, &bss_meta,
					      mgmt, len, GFP_ATOMIC);
	if (cbss) {
		struct ieee80211_bss *bss = (void *)cbss->priv;

		if (ieee80211_is_beacon(mgmt->frame_control)) {
			struct ieee80211_supported_band *sband =
				local->hw.wiphy->bands[rx_status->band];

			bss->device_ts_beacon = rx_status->device_timestamp;
			/* the rate the AP beacons at (a legacy one) */
			if (sband && rx_status->encoding != RX_ENC_HT &&
			    rx_status->encoding != RX_ENC_VHT &&
			    rx_status->rate_idx < sband->n_bitrates)
				bss->beacon_rate =
					&sband->bitrates[rx_status->rate_idx];
		} else {
			bss->device_ts_presp = rx_status->device_timestamp;
		}
	}
	return cbss;
}

static bool ieee80211_scan_accept_presp(struct ieee80211_sub_if_data *sdata,
					struct ieee80211_channel *channel,
					u32 scan_flags, const u8 *da)
{
	if (!sdata)
		return false;
	/* accept broadcast on 6 GHz and for OCE */
	if (is_broadcast_ether_addr(da) &&
	    (channel->band == NL80211_BAND_6GHZ ||
	     scan_flags & NL80211_SCAN_FLAG_ACCEPT_BCAST_PROBE_RESP))
		return true;
	if (scan_flags & NL80211_SCAN_FLAG_RANDOM_ADDR)
		return true;
	return ether_addr_equal(da, sdata->vif.addr);
}

/* Every beacon (and every probe response of a scan) updates the BSS
 * table. */
void ieee80211_scan_rx(struct ieee80211_local *local, sk_buff_t *skb)
{
	struct ieee80211_rx_status *rx_status = IEEE80211_SKB_RXCB(skb);
	struct ieee80211_mgmt *mgmt = (void *)skb->data;
	struct cfg80211_bss *bss;
	struct ieee80211_channel *channel;
	size_t min_hdr_len = offsetof(struct ieee80211_mgmt,
				      u.probe_resp.variable);

	if (!ieee80211_is_probe_resp(mgmt->frame_control) &&
	    !ieee80211_is_beacon(mgmt->frame_control))
		return;
	if (skb->len < min_hdr_len)
		return;
	if (test_and_clear_bit(SCAN_BEACON_WAIT, &local->scanning)) {
		/* a passive (no-IR, radar) channel: a frame of a BSS heard
		 * there allows the probes of an active scan */
		set_bit(SCAN_BEACON_DONE, &local->scanning);
		wiphy_delayed_work_queue(local->hw.wiphy, &local->scan_work, 0);
	}
	channel = ieee80211_get_channel_khz(local->hw.wiphy,
					    ieee80211_rx_status_to_khz(rx_status));
	if (!channel || channel->flags & IEEE80211_CHAN_DISABLED)
		return;
	if (ieee80211_is_probe_resp(mgmt->frame_control)) {
		struct ieee80211_sub_if_data *sdata1, *sdata2;
		struct cfg80211_scan_request *scan_req;
		struct cfg80211_sched_scan_request *sched_scan_req;
		u32 scan_req_flags = 0, sched_scan_req_flags = 0;

		sdata1 = rcu_dereference(local->scan_sdata);
		sdata2 = rcu_dereference(local->sched_scan_sdata);
		if (likely(!sdata1 && !sdata2))
			return;
		scan_req = rcu_dereference(local->scan_req);
		sched_scan_req = rcu_dereference(local->sched_scan_req);
		if (scan_req)
			scan_req_flags = scan_req->flags;
		if (sched_scan_req)
			sched_scan_req_flags = sched_scan_req->flags;
		/* ignore probe responses to a foreign address or non-bcast
		 * (OCE) unless scanning with a randomised address */
		if (!ieee80211_scan_accept_presp(sdata1, channel,
						 scan_req_flags, mgmt->da) &&
		    !ieee80211_scan_accept_presp(sdata2, channel,
						 sched_scan_req_flags,
						 mgmt->da))
			return;
	} else {
		/* beacons go to the broadcast address */
		if (!is_broadcast_ether_addr(mgmt->da))
			return;
	}
	/* no BSS table updates with only monitor interfaces */
	if (local->open_count == local->monitors)
		return;
	bss = ieee80211_bss_info_update(local, rx_status, mgmt, skb->len,
					channel);
	if (bss)
		cfg80211_put_bss(local->hw.wiphy, bss);
}

/* ===========================================================================
 * Hardware scan request
 * ======================================================================== */

/* The next part of a hardware scan: all channels at once for a driver
 * that scans every band in one go (SINGLE_SCAN_ON_ALL_BANDS), else the
 * channels of the next band that has any, with that band's probe request
 * elements only (drivers that send req->ie as it is: iwlwifi dvm,
 * ath10k).  False when nothing is left (or the scan was cancelled). */
static bool n80211_prep_hw_scan(struct ieee80211_sub_if_data *sdata,
				struct cfg80211_scan_request *req)
{
	struct ieee80211_local *local = sdata->local;
	struct cfg80211_scan_request *hreq = &local->hw_scan_req->req;
	struct cfg80211_chan_def chandef;
	u8 bands_used = 0;
	u32 flags = 0;
	int ielen;

	if (test_bit(SCAN_HW_CANCELLED, &local->scanning))
		return false;
	if (ieee80211_hw_check(&local->hw, SINGLE_SCAN_ON_ALL_BANDS)) {
		hreq->n_channels = req->n_channels;
		for (u32 i = 0; i < req->n_channels; i++) {
			hreq->channels[i] = req->channels[i];
			bands_used |= BIT(req->channels[i]->band);
		}
	} else {
		do {
			if (local->hw_scan_band == NUM_NL80211_BANDS)
				return false;
			hreq->n_channels = 0;
			for (u32 i = 0; i < req->n_channels; i++) {
				if (req->channels[i]->band != local->hw_scan_band)
					continue;
				hreq->channels[hreq->n_channels++] =
					req->channels[i];
				bands_used |= BIT(req->channels[i]->band);
			}
			local->hw_scan_band++;
		} while (!hreq->n_channels);
	}
	/* no channel in the elements (the firmware's DS parameters),
	 * minimal content when asked */
	memset(&chandef, 0, sizeof(chandef));
	chandef.width = NL80211_CHAN_WIDTH_20_NOHT;
	if (req->flags & NL80211_SCAN_FLAG_MIN_PREQ_CONTENT)
		flags |= IEEE80211_PROBE_FLAG_MIN_CONTENT;
	ielen = ieee80211_build_preq_ies(sdata, (u8 *)hreq->ie,
					 (size_t)local->hw_scan_ies_bufsize,
					 &local->hw_scan_req->ies,
					 req->ie, req->ie_len, bands_used,
					 req->rates, &chandef, flags);
	if (ielen < 0)
		return false;
	hreq->ie_len = (size_t)ielen;
	hreq->no_cck = req->no_cck;
	memcpy(hreq->mac_addr, local->scan_addr, ETH_ALEN);
	memcpy(hreq->mac_addr_mask, req->mac_addr_mask, ETH_ALEN);
	memcpy(hreq->bssid, req->bssid, ETH_ALEN);
	return true;
}

/* ===========================================================================
 * Completion
 * ======================================================================== */

static void __ieee80211_scan_completed(struct ieee80211_hw *hw, bool aborted)
{
	struct ieee80211_local *local = hw_to_local(hw);
	bool hw_scan = test_bit(SCAN_HW_SCANNING, &local->scanning);
	bool was_scanning = local->scanning;
	struct cfg80211_scan_request *scan_req;
	struct ieee80211_sub_if_data *scan_sdata;
	struct ieee80211_sub_if_data *sdata;

	lockdep_assert_wiphy(local->hw.wiphy);
	/* It's ok to abort a not-yet-running scan (that was deferred, or
	 * not yet started due to hardware being busy) */
	if (WARN_ON(!local->scanning && !aborted))
		aborted = true;
	if (WARN_ON(!local->scan_req))
		return;
	scan_sdata = rcu_dereference_protected(local->scan_sdata, 1);
	/* a driver that scans one band at a time: the next band */
	if (hw_scan && !aborted && scan_sdata &&
	    !ieee80211_hw_check(&local->hw, SINGLE_SCAN_ON_ALL_BANDS) &&
	    n80211_prep_hw_scan(scan_sdata,
				rcu_dereference_protected(local->scan_req, 1))) {
		int rc = drv_hw_scan(local, scan_sdata, local->hw_scan_req);

		if (rc == 0)
			return;
		/* reported as aborted: the old scan info goes */
		memset(&local->scan_info, 0, sizeof(local->scan_info));
		aborted = true;
	}
	kfree(local->hw_scan_req);
	local->hw_scan_req = NULL;

	scan_req = rcu_dereference_protected(local->scan_req, 1);
	RCU_INIT_POINTER(local->scan_req, NULL);
	RCU_INIT_POINTER(local->scan_sdata, NULL);

	if (scan_req != local->int_scan_req) {
		local->scan_info.aborted = aborted;
		cfg80211_scan_done(scan_req, &local->scan_info);
	}
	local->scanning = 0;
	local->scan_chandef.chan = NULL;
	synchronize_rcu();

	if (scan_sdata && !hw_scan) {
		/* Set power back to normal operating levels. */
		struct ieee80211_chanctx *ctx =
			list_first_entry_or_null(&local->chanctx_list,
						 struct ieee80211_chanctx, list);

		ieee80211_hw_config(local,
				    ieee80211_calc_hw_conf_chan(local,
								ctx ? &ctx->conf :
								      NULL));
		if (was_scanning)
			drv_sw_scan_complete(local, scan_sdata);
		ieee80211_offchannel_return(local);
	}
	ieee80211_recalc_idle(local);
	ieee80211_mlme_notify_scan_completed(local);
	ieee80211_configure_filter(local);
	/* Requeue all the work that might have been ignored while the
	 * scan was in progress; if there was none this will just be a
	 * no-op for the particular interface. */
	list_for_each_entry(sdata, &local->interfaces, list) {
		if (ieee80211_sdata_running(sdata))
			wiphy_work_queue(sdata->local->hw.wiphy, &sdata->work);
	}
	ieee80211_start_next_roc(local);
}

void ieee80211_scan_completed(struct ieee80211_hw *hw,
			      struct cfg80211_scan_info *info)
{
	struct ieee80211_local *local = hw_to_local(hw);

	set_bit(SCAN_COMPLETED, &local->scanning);
	if (info->aborted)
		set_bit(SCAN_ABORTED, &local->scanning);
	memcpy(&local->scan_info, info, sizeof(*info));
	wiphy_delayed_work_queue(local->hw.wiphy, &local->scan_work, 0);
}
EXPORT_SYMBOL(ieee80211_scan_completed);

/* ===========================================================================
 * Software scan
 * ======================================================================== */

static int ieee80211_start_sw_scan(struct ieee80211_local *local,
				   struct ieee80211_sub_if_data *sdata)
{
	/* Software scan is not supported in multi-channel cases */
	if (!local->emulate_chanctx)
		return -EOPNOTSUPP;
	/* Hardware/driver doesn't support hw_scan, so use software
	 * scanning instead. First send a nullfunc frame with power save
	 * bit on so that AP will buffer the frames for us while we are not
	 * listening, then send probe requests to each channel and wait for
	 * the responses. After all channels are scanned, tune back to
	 * operating channel. Send another nullfunc frame with power save
	 * bit off to restart AP's data flow. */
	drv_sw_scan_start(local, sdata, local->scan_addr);
	local->leave_oper_channel_time = jiffies;
	local->next_scan_state = SCAN_DECISION;
	local->scan_channel_idx = 0;
	ieee80211_offchannel_stop_vifs(local);
	/* ensure nullfunc is transmitted before leaving operating channel */
	ieee80211_flush_queues(local, NULL, false);
	ieee80211_configure_filter(local);
	/* We need to set power level at maximum rate for scanning. */
	ieee80211_hw_config(local, 0);
	wiphy_delayed_work_queue(local->hw.wiphy, &local->scan_work, 0);
	return 0;
}

static void ieee80211_scan_state_send_probe(struct ieee80211_local *local,
					    unsigned long *next_delay)
{
	struct cfg80211_scan_request *scan_req;
	struct ieee80211_sub_if_data *sdata;
	/* the channel the radio is on (the scan's, or the operating one of
	 * an on-channel scan) */
	struct ieee80211_channel *chan = local->hw.conf.chandef.chan;
	u32 flags = 0;
	int i;

	sdata = rcu_dereference_protected(local->scan_sdata, 1);
	scan_req = rcu_dereference_protected(local->scan_req, 1);
	if (!sdata || !scan_req || !chan)
		return;
	if (scan_req->flags & NL80211_SCAN_FLAG_MIN_PREQ_CONTENT)
		flags |= IEEE80211_PROBE_FLAG_MIN_CONTENT;
	if (scan_req->flags & NL80211_SCAN_FLAG_RANDOM_SN)
		flags |= IEEE80211_PROBE_FLAG_RANDOM_SN;
	for (i = 0; i < scan_req->n_ssids; i++) {
		sk_buff_t *skb;

		skb = ieee80211_build_probe_req(sdata, local->scan_addr,
						scan_req->bssid,
						scan_req->rates[chan->band],
						chan,
						scan_req->ssids[i].ssid,
						scan_req->ssids[i].ssid_len,
						scan_req->ie, scan_req->ie_len,
						flags);
		if (!skb)
			continue;
		if (flags & IEEE80211_PROBE_FLAG_RANDOM_SN) {
			struct ieee80211_hdr *hdr = (void *)skb->data;

			IEEE80211_SKB_CB(skb)->control.flags |=
				IEEE80211_TX_CTRL_NO_SEQNO;
			hdr->seq_ctrl = cpu_to_le16(IEEE80211_SN_TO_SEQ(get_random_u16()));
		}
		/* allowed while the interfaces are off their channel (no
		 * remain-on-channel frame for the driver), at any rate */
		IEEE80211_SKB_CB(skb)->flags |= IEEE80211_TX_INTFL_OFFCHAN_TX_OK;
		IEEE80211_SKB_CB(skb)->control.flags |=
			IEEE80211_TX_CTRL_DONT_USE_RATE_MASK;
		if (scan_req->no_cck)
			IEEE80211_SKB_CB(skb)->flags |=
				IEEE80211_TX_CTL_NO_CCK_RATE;
		ieee80211_tx_skb_tid(sdata, skb, 7, -1);
	}
	/* After sending probe requests, wait for probe responses on the
	 * channel (the request's dwell time when it asks for longer). */
	*next_delay = msecs_to_jiffies(scan_req->duration) >
				      IEEE80211_PROBE_DELAY + IEEE80211_CHANNEL_TIME ?
			      msecs_to_jiffies(scan_req->duration) -
				      IEEE80211_PROBE_DELAY :
			      IEEE80211_CHANNEL_TIME;
	local->next_scan_state = SCAN_DECISION;
}

static void ieee80211_scan_state_set_channel(struct ieee80211_local *local,
					     unsigned long *next_delay)
{
	struct cfg80211_scan_request *scan_req;
	struct ieee80211_channel *chan;

	scan_req = rcu_dereference_protected(local->scan_req, 1);
	/* get current scan channel */
	chan = scan_req->channels[local->scan_channel_idx];
	cfg80211_chandef_create(&local->scan_chandef, chan, NL80211_CHAN_NO_HT);
	/* For scanning on the S1G band, ... (not offered) */
	if (ieee80211_hw_config_channel(local))
		local->scan_chandef.chan = NULL;
	/* advance state machine to next channel/band */
	local->scan_channel_idx++;
	if (!local->scan_chandef.chan) {
		/* if we skip this channel return to the decision state */
		local->next_scan_state = SCAN_DECISION;
		*next_delay = 0;
		return;
	}
	/* Probe delay is used to update the NAV, cf. 11.1.3.2.2 If we are
	 * (a) on a passive channel, or (b) not scanning for any SSIDs, wait
	 * a passive channel time. */
	if ((chan->flags & (IEEE80211_CHAN_NO_IR | IEEE80211_CHAN_RADAR)) ||
	    !scan_req->n_ssids) {
		*next_delay = max(msecs_to_jiffies(scan_req->duration),
				  (unsigned long)IEEE80211_PASSIVE_CHANNEL_TIME);
		local->next_scan_state = SCAN_DECISION;
		if (scan_req->n_ssids)
			set_bit(SCAN_BEACON_WAIT, &local->scanning);
		return;
	}
	/* active scan, send probes */
	*next_delay = IEEE80211_PROBE_DELAY;
	local->next_scan_state = SCAN_SEND_PROBE;
}

static unsigned long
ieee80211_scan_get_channel_time(struct ieee80211_channel *chan)
{
	/* a passive channel takes the passive time, an active one the probe
	 * delay and the probe time */
	if (chan->flags & (IEEE80211_CHAN_NO_IR | IEEE80211_CHAN_RADAR))
		return IEEE80211_PASSIVE_CHANNEL_TIME;
	return IEEE80211_PROBE_DELAY + IEEE80211_CHANNEL_TIME;
}

/* Between two channels: an associated client with frames to send, or
 * one that would stay off its channel for more than 125 ms with the next
 * channel, goes back to its channel first (a low-priority scan is given
 * up instead when there is traffic). */
static void ieee80211_scan_state_decision(struct ieee80211_local *local,
					  unsigned long *next_delay)
{
	struct cfg80211_scan_request *scan_req;
	struct ieee80211_sub_if_data *sdata;
	struct ieee80211_channel *next_chan;
	bool associated = false, tx_empty = true, bad_latency;

	lockdep_assert_wiphy(local->hw.wiphy);
	list_for_each_entry(sdata, &local->interfaces, list) {
		if (!ieee80211_sdata_running(sdata))
			continue;
		if (sdata->vif.type == NL80211_IFTYPE_STATION &&
		    sdata->u.mgd.associated) {
			associated = true;
			if (sdata->dev &&
			    !skb_queue_empty(&sdata->dev->txq.q)) {
				tx_empty = false;
				break;
			}
		}
	}
	scan_req = rcu_dereference_protected(local->scan_req, 1);
	next_chan = scan_req->channels[local->scan_channel_idx];
	bad_latency = time_after(jiffies +
					 ieee80211_scan_get_channel_time(next_chan),
				 local->leave_oper_channel_time + HZ / 8);
	if (associated && !tx_empty) {
		if (scan_req->flags & NL80211_SCAN_FLAG_LOW_PRIORITY)
			local->next_scan_state = SCAN_ABORT;
		else
			local->next_scan_state = SCAN_SUSPEND;
	} else if (associated && bad_latency) {
		local->next_scan_state = SCAN_SUSPEND;
	} else {
		local->next_scan_state = SCAN_SET_CHANNEL;
	}
	*next_delay = 0;
}

static void ieee80211_scan_state_suspend(struct ieee80211_local *local,
					 unsigned long *next_delay)
{
	/* back to the operating channel, power save off */
	local->scan_chandef.chan = NULL;
	ieee80211_hw_config_channel(local);
	ieee80211_offchannel_return(local);
	*next_delay = HZ / 5;
	/* afterwards the next channel */
	local->next_scan_state = SCAN_RESUME;
}

static void ieee80211_scan_state_resume(struct ieee80211_local *local,
					unsigned long *next_delay)
{
	ieee80211_offchannel_stop_vifs(local);
	if (local->ops->flush) {
		ieee80211_flush_queues(local, NULL, false);
		*next_delay = 0;
	} else {
		*next_delay = HZ / 10;
	}
	/* when the operating channel was left */
	local->leave_oper_channel_time = jiffies;
	local->next_scan_state = SCAN_SET_CHANNEL;
}

static bool ieee80211_can_run_worker_scan(struct ieee80211_local *local)
{
	if (local->in_reconfig || local->suspended)
		return false;
	return true;
}

void ieee80211_scan_work(struct wiphy *wiphy, struct wiphy_work *work)
{
	struct ieee80211_local *local =
		container_of(work, struct ieee80211_local, scan_work.work);
	struct ieee80211_sub_if_data *sdata;
	struct cfg80211_scan_request *scan_req;
	unsigned long next_delay = 0;
	bool aborted;

	lockdep_assert_wiphy(wiphy);
	if (!ieee80211_can_run_worker_scan(local))
		return;
	if (test_and_clear_bit(SCAN_COMPLETED, &local->scanning)) {
		aborted = test_and_clear_bit(SCAN_ABORTED, &local->scanning);
		goto out_complete;
	}
	sdata = rcu_dereference_protected(local->scan_sdata, 1);
	scan_req = rcu_dereference_protected(local->scan_req, 1);
	/* When scanning on-channel, the first-callback means completed. */
	if (test_bit(SCAN_ONCHANNEL_SCANNING, &local->scanning)) {
		aborted = test_and_clear_bit(SCAN_ABORTED, &local->scanning);
		goto out_complete;
	}
	if (!sdata || !scan_req)
		return;
	if (!local->scanning)
		return;
	if (test_bit(SCAN_HW_SCANNING, &local->scanning))
		return; /* the driver reports the end */

	clear_bit(SCAN_BEACON_WAIT, &local->scanning);
	/* as long as no error occurs, aborted is false */
	do {
		if (!ieee80211_sdata_running(sdata)) {
			aborted = true;
			goto out_complete;
		}
		if (test_and_clear_bit(SCAN_ABORTED, &local->scanning)) {
			aborted = true;
			goto out_complete;
		}
		/* a beacon heard on a passive channel: probe it after all */
		if (test_and_clear_bit(SCAN_BEACON_DONE, &local->scanning) &&
		    local->next_scan_state == SCAN_DECISION)
			local->next_scan_state = SCAN_SEND_PROBE;
		switch (local->next_scan_state) {
		case SCAN_DECISION:
			/* if no more bands/channels left, complete scan */
			if (local->scan_channel_idx >= (int)scan_req->n_channels) {
				aborted = false;
				goto out_complete;
			}
			ieee80211_scan_state_decision(local, &next_delay);
			break;
		case SCAN_SET_CHANNEL:
			ieee80211_scan_state_set_channel(local, &next_delay);
			break;
		case SCAN_SEND_PROBE:
			ieee80211_scan_state_send_probe(local, &next_delay);
			break;
		case SCAN_SUSPEND:
			ieee80211_scan_state_suspend(local, &next_delay);
			break;
		case SCAN_RESUME:
			ieee80211_scan_state_resume(local, &next_delay);
			break;
		case SCAN_ABORT:
			aborted = true;
			goto out_complete;
		}
	} while (next_delay == 0);

	wiphy_delayed_work_queue(local->hw.wiphy, &local->scan_work,
				 next_delay);
	return;
out_complete:
	__ieee80211_scan_completed(&local->hw, aborted);
}

/* ===========================================================================
 * Starting and stopping
 * ======================================================================== */

static int __ieee80211_start_scan(struct ieee80211_sub_if_data *sdata,
				  struct cfg80211_scan_request *req)
{
	struct ieee80211_local *local = sdata->local;
	bool hw_scan = local->ops->hw_scan;
	int rc;

	lockdep_assert_wiphy(local->hw.wiphy);
	if (local->scan_req)
		return -EBUSY;
	if (!list_empty(&local->roc_list))
		return -EBUSY;
	if (req->n_channels == 0)
		return -EINVAL;

	if (req->flags & NL80211_SCAN_FLAG_RANDOM_ADDR)
		get_random_mask_addr(local->scan_addr, req->mac_addr,
				     req->mac_addr_mask);
	else
		memcpy(local->scan_addr, sdata->vif.addr, ETH_ALEN);

	if (hw_scan) {
		u8 *ies;

		local->hw_scan_ies_bufsize = local->scan_ies_len + (int)req->ie_len +
					     1024;
		local->hw_scan_req = kmalloc(sizeof(*local->hw_scan_req) +
						     req->n_channels *
							     sizeof(req->channels[0]) +
						     (size_t)local->hw_scan_ies_bufsize,
					     GFP_KERNEL);
		if (!local->hw_scan_req)
			return -ENOMEM;
		local->hw_scan_req->req = *req;
		local->hw_scan_req->req.ssids = req->ssids;
		local->hw_scan_req->req.n_ssids = req->n_ssids;
		ies = (u8 *)&local->hw_scan_req->req.channels[req->n_channels];
		local->hw_scan_req->req.ie = ies;
		local->hw_scan_band = 0;
		if (!n80211_prep_hw_scan(sdata, req)) {
			kfree(local->hw_scan_req);
			local->hw_scan_req = NULL;
			return -ENOBUFS;
		}
	}

	rcu_assign_pointer(local->scan_req, req);
	rcu_assign_pointer(local->scan_sdata, sdata);
	memset(&local->scan_info, 0, sizeof(local->scan_info));

	if (hw_scan) {
		__set_bit(SCAN_HW_SCANNING, &local->scanning);
	} else if (req->n_channels == 1 &&
		   req->channels[0] == local->hw.conf.chandef.chan) {
		/* only the operating channel: normal operation goes on */
		unsigned long next_delay;

		__set_bit(SCAN_ONCHANNEL_SCANNING, &local->scanning);
		ieee80211_recalc_idle(local);
		/* the driver hears of it as of a software scan */
		drv_sw_scan_start(local, sdata, local->scan_addr);
		ieee80211_configure_filter(local); /* probe responses */
		/* the power for scanning */
		ieee80211_hw_config_channel(local);
		if ((req->channels[0]->flags & (IEEE80211_CHAN_NO_IR |
						IEEE80211_CHAN_RADAR)) ||
		    !req->n_ssids) {
			next_delay = IEEE80211_PASSIVE_CHANNEL_TIME;
			if (req->n_ssids)
				set_bit(SCAN_BEACON_WAIT, &local->scanning);
		} else {
			ieee80211_scan_state_send_probe(local, &next_delay);
			next_delay = IEEE80211_CHANNEL_TIME;
		}
		/* then the scan is over */
		wiphy_delayed_work_queue(local->hw.wiphy, &local->scan_work,
					 next_delay);
		return 0;
	} else {
		__set_bit(SCAN_SW_SCANNING, &local->scanning);
	}
	ieee80211_recalc_idle(local);

	if (hw_scan) {
		rc = drv_hw_scan(local, sdata, local->hw_scan_req);
		if (rc == 1) {
			/* the driver wants a software scan after all */
			kfree(local->hw_scan_req);
			local->hw_scan_req = NULL;
			__clear_bit(SCAN_HW_SCANNING, &local->scanning);
			__set_bit(SCAN_SW_SCANNING, &local->scanning);
			/* a software scan needs the radio awake */
			ieee80211_recalc_idle(local);
			rc = ieee80211_start_sw_scan(local, sdata);
		}
	} else {
		rc = ieee80211_start_sw_scan(local, sdata);
	}
	if (rc) {
		kfree(local->hw_scan_req);
		local->hw_scan_req = NULL;
		local->scanning = 0;
		ieee80211_recalc_idle(local);
		RCU_INIT_POINTER(local->scan_req, NULL);
		RCU_INIT_POINTER(local->scan_sdata, NULL);
	}
	return rc;
}

int ieee80211_request_scan(struct ieee80211_sub_if_data *sdata,
			   struct cfg80211_scan_request *req)
{
	lockdep_assert_wiphy(sdata->local->hw.wiphy);
	return __ieee80211_start_scan(sdata, req);
}

int ieee80211_request_ibss_scan(struct ieee80211_sub_if_data *sdata,
				const u8 *ssid, u8 ssid_len,
				struct ieee80211_channel **channels,
				unsigned int n_channels)
{
	(void)sdata;
	(void)ssid;
	(void)ssid_len;
	(void)channels;
	(void)n_channels;
	return -EOPNOTSUPP; /* IBSS is not supported */
}

void ieee80211_scan_cancel(struct ieee80211_local *local)
{
	/* ensure a new scan cannot be queued */
	lockdep_assert_wiphy(local->hw.wiphy);
	/* We are canceling software scan, or deferred scan that was not
	 * yet really started (see __ieee80211_start_scan ). Regarding hw
	 * scan: the driver is told; its completion (now or later) ends it. */
	if (!local->scan_req)
		return;
	if (test_bit(SCAN_HW_SCANNING, &local->scanning)) {
		/* the completion must not start the next band */
		set_bit(SCAN_HW_CANCELLED, &local->scanning);
		if (local->ops->cancel_hw_scan) {
			struct ieee80211_sub_if_data *s =
				rcu_dereference_protected(local->scan_sdata, 1);

			if (s)
				drv_cancel_hw_scan(local, s);
		}
		/* the driver may have completed already (synchronously) */
		if (local->scan_req && test_bit(SCAN_COMPLETED,
						&local->scanning)) {
			clear_bit(SCAN_COMPLETED, &local->scanning);
			__ieee80211_scan_completed(&local->hw, true);
		}
		return;
	}
	wiphy_delayed_work_cancel(local->hw.wiphy, &local->scan_work);
	/* and clean up */
	memset(&local->scan_info, 0, sizeof(local->scan_info));
	__ieee80211_scan_completed(&local->hw, true);
}

void ieee80211_run_deferred_scan(struct ieee80211_local *local)
{
	(void)local; /* scans are never deferred here */
}

/* ===========================================================================
 * Scheduled scan (drivers that offload it)
 * ======================================================================== */

int ieee80211_request_sched_scan_start(struct ieee80211_sub_if_data *sdata,
				       struct cfg80211_sched_scan_request *req)
{
	struct ieee80211_local *local = sdata->local;
	struct ieee80211_scan_ies sched_scan_ies = {};
	u32 rate_masks[NUM_NL80211_BANDS] = {};
	u8 bands_used = 0;
	u8 *ie;
	int ret, i;

	lockdep_assert_wiphy(local->hw.wiphy);
	if (rcu_access_pointer(local->sched_scan_sdata))
		return -EBUSY;
	if (!local->ops->sched_scan_start)
		return -EOPNOTSUPP;
	for (i = 0; i < NUM_NL80211_BANDS; i++) {
		if (local->hw.wiphy->bands[i]) {
			bands_used |= BIT(i);
			rate_masks[i] = (u32)-1;
		}
	}
	ie = kcalloc(1, (size_t)local->scan_ies_len + req->ie_len + 1024,
		     GFP_KERNEL);
	if (!ie)
		return -ENOMEM;
	ret = ieee80211_build_preq_ies(sdata, ie,
				       (size_t)local->scan_ies_len + req->ie_len +
					       1024,
				       &sched_scan_ies, req->ie, req->ie_len,
				       bands_used, rate_masks, NULL, 0);
	if (ret < 0)
		goto out;
	ret = local->ops->sched_scan_start(&local->hw, &sdata->vif, req,
					   &sched_scan_ies);
	if (ret == 0) {
		rcu_assign_pointer(local->sched_scan_sdata, sdata);
		rcu_assign_pointer(local->sched_scan_req, req);
	}
out:
	kfree(ie);
	return ret;
}

int ieee80211_request_sched_scan_stop(struct ieee80211_local *local)
{
	struct ieee80211_sub_if_data *sched_scan_sdata;
	int ret = -ENOENT;

	lockdep_assert_wiphy(local->hw.wiphy);
	if (!local->ops->sched_scan_stop)
		return -EOPNOTSUPP;
	/* We don't want to restart sched scan anymore. */
	RCU_INIT_POINTER(local->sched_scan_req, NULL);
	sched_scan_sdata = rcu_dereference_protected(local->sched_scan_sdata, 1);
	if (sched_scan_sdata) {
		ret = local->ops->sched_scan_stop(&local->hw,
						  &sched_scan_sdata->vif);
		if (!ret)
			RCU_INIT_POINTER(local->sched_scan_sdata, NULL);
	}
	return ret;
}

void ieee80211_sched_scan_end(struct ieee80211_local *local)
{
	lockdep_assert_wiphy(local->hw.wiphy);
	if (!rcu_access_pointer(local->sched_scan_sdata))
		return;
	RCU_INIT_POINTER(local->sched_scan_sdata, NULL);
	/* If sched scan was aborted by the driver. */
	RCU_INIT_POINTER(local->sched_scan_req, NULL);
	cfg80211_sched_scan_stopped_locked(local->hw.wiphy, 0);
}

void ieee80211_sched_scan_results(struct ieee80211_hw *hw)
{
	cfg80211_sched_scan_results(hw->wiphy, 0);
}
EXPORT_SYMBOL(ieee80211_sched_scan_results);

void ieee80211_sched_scan_stopped(struct ieee80211_hw *hw)
{
	struct ieee80211_local *local = hw_to_local(hw);

	/* this shouldn't really happen, so for simplicity simply ignore
	 * it, and let mac80211 reconfigure the sched scan later on. */
	if (local->in_reconfig)
		return;
	/* Drivers call this from any context, also with the wiphy lock or
	 * their own mutex held (iwlwifi: from its notification handlers and
	 * its scan stop): the end is processed by a wiphy work. */
	wiphy_work_queue(hw->wiphy, &local->sched_scan_stopped_work);
}
EXPORT_SYMBOL(ieee80211_sched_scan_stopped);

void ieee80211_sched_scan_stopped_work(struct wiphy *wiphy,
				       struct wiphy_work *work)
{
	struct ieee80211_local *local =
		container_of(work, struct ieee80211_local,
			     sched_scan_stopped_work);

	(void)wiphy;
	ieee80211_sched_scan_end(local);
}

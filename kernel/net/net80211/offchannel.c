/* LikeOS net80211 -- off-channel operation: remain-on-channel (for user
 * space's off-channel listening and management frame exchanges such as
 * GAS/ANQP), management frame transmission for user space (nl80211
 * FRAME, with TX status by cookie), and the doze/wake signalling to a
 * connected AP while the radio is away from its channel.
 *
 * Drivers with remain_on_channel (iwlwifi, mt76 ...) do it in firmware
 * and report ieee80211_ready_on_channel()/_expired(); for the others the
 * hardware channel is retuned (tmp_channel) for the duration.  One
 * remain-on-channel at a time; a second request gets -EBUSY.
 * Everything runs under the wiphy lock.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "ieee80211_i.h"

void ieee80211_offchannel_stop_vifs(struct ieee80211_local *local)
{
	struct ieee80211_sub_if_data *sdata;

	lockdep_assert_wiphy(local->hw.wiphy);
	list_for_each_entry(sdata, &local->interfaces, list) {
		if (!ieee80211_sdata_running(sdata))
			continue;
		if (sdata->vif.type != NL80211_IFTYPE_STATION ||
		    !sdata->vif.cfg.assoc)
			continue;
		set_bit(SDATA_STATE_OFFCHANNEL, &sdata->state);
		/* the AP buffers for us while we are away */
		ieee80211_send_nullfunc(local, sdata, true);
		ieee80211_stop_vif_queues(local, sdata,
					  IEEE80211_QUEUE_STOP_REASON_OFFCHANNEL);
	}
}

void ieee80211_offchannel_return(struct ieee80211_local *local)
{
	struct ieee80211_sub_if_data *sdata;

	lockdep_assert_wiphy(local->hw.wiphy);
	list_for_each_entry(sdata, &local->interfaces, list) {
		if (!test_and_clear_bit(SDATA_STATE_OFFCHANNEL, &sdata->state))
			continue;
		if (!ieee80211_sdata_running(sdata))
			continue;
		ieee80211_wake_vif_queues(local, sdata,
					  IEEE80211_QUEUE_STOP_REASON_OFFCHANNEL);
		if (sdata->vif.type == NL80211_IFTYPE_STATION &&
		    sdata->vif.cfg.assoc) {
			ieee80211_send_nullfunc(local, sdata, false);
			ieee80211_sta_reset_beacon_monitor(sdata);
			ieee80211_sta_reset_conn_monitor(sdata);
		}
	}
}

static void ieee80211_roc_notify_destroy(struct ieee80211_roc_work *roc)
{
	/* was never transmitted */
	if (roc->frame) {
		cfg80211_mgmt_tx_status(&roc->sdata->wdev, roc->mgmt_tx_cookie,
					roc->frame->data, roc->frame->len,
					false, GFP_KERNEL);
		ieee80211_free_txskb(&roc->sdata->local->hw, roc->frame);
	}
	if (!roc->mgmt_tx_cookie)
		cfg80211_remain_on_channel_expired(&roc->sdata->wdev,
						   roc->cookie, roc->chan,
						   GFP_KERNEL);
	else
		cfg80211_tx_mgmt_expired(&roc->sdata->wdev,
					 roc->mgmt_tx_cookie, roc->chan,
					 GFP_KERNEL);
	list_del(&roc->list);
	kfree(roc);
}

static void ieee80211_roc_finish(struct ieee80211_local *local,
				 struct ieee80211_roc_work *roc)
{
	lockdep_assert_wiphy(local->hw.wiphy);
	if (!local->ops->remain_on_channel && roc->started) {
		local->tmp_channel = NULL;
		{
			struct ieee80211_chanctx *ctx =
				list_first_entry_or_null(&local->chanctx_list,
							 struct ieee80211_chanctx,
							 list);

			ieee80211_hw_config(local,
					    ieee80211_calc_hw_conf_chan(local,
									ctx ? &ctx->conf :
									      NULL));
		}
		ieee80211_offchannel_return(local);
	}
	ieee80211_roc_notify_destroy(roc);
	ieee80211_recalc_idle(local);
}

static void ieee80211_handle_roc_started(struct ieee80211_roc_work *roc,
					 unsigned long start_time)
{
	if (WARN_ON(roc->notified))
		return;
	roc->start_time = start_time;
	roc->started = true;
	if (roc->mgmt_tx_cookie) {
		if (!WARN_ON(!roc->frame)) {
			ieee80211_tx_skb_tid(roc->sdata, roc->frame, 7, -1);
			roc->frame = NULL;
		}
	} else {
		cfg80211_ready_on_channel(&roc->sdata->wdev, roc->cookie,
					  roc->chan, roc->req_duration,
					  GFP_KERNEL);
	}
	roc->notified = true;
}

static void ieee80211_hw_roc_start(struct wiphy *wiphy, struct wiphy_work *work)
{
	struct ieee80211_local *local =
		container_of(work, struct ieee80211_local, hw_roc_start);
	struct ieee80211_roc_work *roc;

	lockdep_assert_wiphy(wiphy);
	list_for_each_entry(roc, &local->roc_list, list) {
		if (!roc->started)
			break;
		roc->hw_begun = true;
		if (!roc->notified)
			ieee80211_handle_roc_started(roc, local->hw_roc_start_time);
	}
}

void ieee80211_ready_on_channel(struct ieee80211_hw *hw)
{
	struct ieee80211_local *local = hw_to_local(hw);

	local->hw_roc_start_time = jiffies;
	wiphy_work_queue(hw->wiphy, &local->hw_roc_start);
}
EXPORT_SYMBOL_GPL(ieee80211_ready_on_channel);

static void ieee80211_hw_roc_done(struct wiphy *wiphy, struct wiphy_work *work)
{
	struct ieee80211_local *local =
		container_of(work, struct ieee80211_local, hw_roc_done);
	struct ieee80211_roc_work *roc, *tmp;

	lockdep_assert_wiphy(wiphy);
	list_for_each_entry_safe(roc, tmp, &local->roc_list, list) {
		if (!roc->started)
			break;
		ieee80211_roc_finish(local, roc);
	}
	ieee80211_run_deferred_scan(local);
}

void ieee80211_remain_on_channel_expired(struct ieee80211_hw *hw)
{
	struct ieee80211_local *local = hw_to_local(hw);

	wiphy_work_queue(hw->wiphy, &local->hw_roc_done);
}
EXPORT_SYMBOL_GPL(ieee80211_remain_on_channel_expired);

/* software ROC: the duration is over */
static void ieee80211_roc_work(struct wiphy *wiphy, struct wiphy_work *work)
{
	struct ieee80211_local *local =
		container_of(work, struct ieee80211_local, roc_work.work);
	struct ieee80211_roc_work *roc;

	lockdep_assert_wiphy(wiphy);
	roc = list_first_entry_or_null(&local->roc_list,
				       struct ieee80211_roc_work, list);
	if (!roc)
		return;
	ieee80211_roc_finish(local, roc);
}

void ieee80211_roc_setup(struct ieee80211_local *local)
{
	wiphy_work_init(&local->hw_roc_start, ieee80211_hw_roc_start);
	wiphy_work_init(&local->hw_roc_done, ieee80211_hw_roc_done);
	wiphy_delayed_work_init(&local->roc_work, ieee80211_roc_work);
	INIT_LIST_HEAD(&local->roc_list);
}

void ieee80211_start_next_roc(struct ieee80211_local *local)
{
	(void)local; /* one ROC at a time: nothing waits */
}

static int ieee80211_start_roc_work(struct ieee80211_local *local,
				    struct ieee80211_sub_if_data *sdata,
				    struct ieee80211_channel *channel,
				    unsigned int duration, u64 cookie,
				    sk_buff_t *txskb, u64 mgmt_tx_cookie,
				    enum ieee80211_roc_type type)
{
	struct ieee80211_roc_work *roc;
	int ret;

	lockdep_assert_wiphy(local->hw.wiphy);
	if (local->scanning || !list_empty(&local->roc_list))
		return -EBUSY;
	if (!local->emulate_chanctx && !local->ops->remain_on_channel)
		return -EOPNOTSUPP;
	roc = kzalloc(sizeof(*roc), GFP_KERNEL);
	if (!roc)
		return -ENOMEM;
	/* If the duration is zero, then the driver wouldn't actually do
	 * anything. Set it to 10 for now. */
	if (!duration)
		duration = 10;
	roc->chan = channel;
	roc->duration = duration;
	roc->req_duration = duration;
	roc->frame = txskb;
	roc->type = type;
	roc->sdata = sdata;
	roc->cookie = cookie;
	roc->mgmt_tx_cookie = mgmt_tx_cookie;
	list_add_tail(&roc->list, &local->roc_list);

	if (local->ops->remain_on_channel) {
		roc->started = true;
		ret = drv_remain_on_channel(local, sdata, channel, duration,
					    type);
		if (ret) {
			list_del(&roc->list);
			roc->frame = NULL;
			kfree(roc);
			return ret;
		}
		return 0;
	}
	/* software: the radio leaves idle, then tunes to the channel for
	 * the duration */
	ieee80211_recalc_idle(local);
	ieee80211_offchannel_stop_vifs(local);
	local->tmp_channel = channel;
	ret = ieee80211_hw_config_channel(local);
	if (ret) {
		local->tmp_channel = NULL;
		ieee80211_offchannel_return(local);
		list_del(&roc->list);
		roc->frame = NULL;
		kfree(roc);
		ieee80211_recalc_idle(local);
		return ret;
	}
	ieee80211_handle_roc_started(roc, jiffies);
	wiphy_delayed_work_queue(local->hw.wiphy, &local->roc_work,
				 msecs_to_jiffies(duration));
	return 0;
}

int ieee80211_remain_on_channel(struct wiphy *wiphy, struct wireless_dev *wdev,
				struct ieee80211_channel *chan,
				unsigned int duration, u64 *cookie)
{
	struct ieee80211_sub_if_data *sdata = IEEE80211_WDEV_TO_SUB_IF(wdev);
	struct ieee80211_local *local = sdata->local;

	lockdep_assert_wiphy(wiphy);
	return ieee80211_start_roc_work(local, sdata, chan, duration, *cookie,
					NULL, 0, IEEE80211_ROC_TYPE_NORMAL);
}

static int ieee80211_cancel_roc(struct ieee80211_local *local, u64 cookie,
				bool mgmt_tx)
{
	struct ieee80211_roc_work *roc, *found = NULL;

	lockdep_assert_wiphy(local->hw.wiphy);
	if (!cookie)
		return -ENOENT;
	list_for_each_entry(roc, &local->roc_list, list) {
		if (!mgmt_tx && roc->cookie != cookie)
			continue;
		else if (mgmt_tx && roc->mgmt_tx_cookie != cookie)
			continue;
		found = roc;
		break;
	}
	if (!found)
		return -ENOENT;
	if (local->ops->remain_on_channel) {
		int ret = drv_cancel_remain_on_channel(local, found->sdata);

		if (WARN_ON_ONCE(ret))
			return ret;
	} else {
		wiphy_delayed_work_cancel(local->hw.wiphy, &local->roc_work);
	}
	ieee80211_roc_finish(local, found);
	return 0;
}

int ieee80211_cancel_remain_on_channel(struct wiphy *wiphy,
				       struct wireless_dev *wdev, u64 cookie)
{
	struct ieee80211_sub_if_data *sdata = IEEE80211_WDEV_TO_SUB_IF(wdev);

	(void)wiphy;
	return ieee80211_cancel_roc(sdata->local, cookie, false);
}

void ieee80211_roc_purge(struct ieee80211_local *local,
			 struct ieee80211_sub_if_data *sdata)
{
	struct ieee80211_roc_work *roc, *tmp;

	lockdep_assert_wiphy(local->hw.wiphy);
	list_for_each_entry_safe(roc, tmp, &local->roc_list, list) {
		if (sdata && roc->sdata != sdata)
			continue;
		if (local->ops->remain_on_channel && roc->started)
			drv_cancel_remain_on_channel(local, roc->sdata);
		else
			wiphy_delayed_work_cancel(local->hw.wiphy,
						  &local->roc_work);
		ieee80211_roc_finish(local, roc);
	}
}

int ieee80211_mgmt_tx(struct wiphy *wiphy, struct wireless_dev *wdev,
		      struct cfg80211_mgmt_tx_params *params, u64 *cookie)
{
	struct ieee80211_sub_if_data *sdata = IEEE80211_WDEV_TO_SUB_IF(wdev);
	struct ieee80211_local *local = sdata->local;
	const struct ieee80211_mgmt *mgmt = (void *)params->buf;
	struct ieee80211_channel *cur;
	bool need_offchan = false;
	sk_buff_t *skb;
	u32 flags = 0;
	int ret, ack_id = 0;

	lockdep_assert_wiphy(wiphy);
	if (params->len < 24 || params->len > IEEE80211_MAX_DATA_LEN + 64)
		return -EINVAL;
	if (!ieee80211_is_mgmt(mgmt->frame_control))
		return -EINVAL;
	if (!ieee80211_sdata_running(sdata))
		return -ENETDOWN;
	if (params->dont_wait_for_ack)
		flags = IEEE80211_TX_CTL_NO_ACK;
	else
		flags = IEEE80211_TX_INTFL_NL80211_FRAME_TX |
			IEEE80211_TX_CTL_REQ_TX_STATUS;
	if (params->no_cck)
		flags |= IEEE80211_TX_CTL_NO_CCK_RATE;

	switch (sdata->vif.type) {
	case NL80211_IFTYPE_STATION:
	case NL80211_IFTYPE_P2P_CLIENT:
		if (!sdata->vif.cfg.assoc)
			need_offchan = true;
		else if (!ether_addr_equal(mgmt->bssid,
					   sdata->deflink.mgd.bssid) &&
			 !is_broadcast_ether_addr(mgmt->bssid))
			need_offchan = true;
		break;
	case NL80211_IFTYPE_AP_VLAN:
	case NL80211_IFTYPE_AP:
		/* hostapd's answers (authentication, association, probe
		 * responses, actions) go out on the AP's channel; before
		 * START_AP it may only send off-channel */
		if (!sdata->bss || !sdata->bss->active)
			need_offchan = true;
		if (ieee80211_is_action(mgmt->frame_control) &&
		    params->len >= IEEE80211_MIN_ACTION_SIZE(category) &&
		    mgmt->u.action.category != WLAN_CATEGORY_PUBLIC &&
		    mgmt->u.action.category != WLAN_CATEGORY_SELF_PROTECTED &&
		    mgmt->u.action.category != WLAN_CATEGORY_SPECTRUM_MGMT) {
			struct sta_info *sta;

			rcu_read_lock();
			sta = sta_info_get_bss(sdata, mgmt->da);
			rcu_read_unlock();
			if (!sta)
				return -ENOLINK;
		}
		break;
	default:
		return -EOPNOTSUPP;
	}
	/* the frame goes out on the current channel if it is that one */
	rcu_read_lock();
	cur = n80211_link_channel(&sdata->deflink);
	rcu_read_unlock();
	if (params->chan && cur && cur == params->chan &&
	    !local->scanning && list_empty(&local->roc_list))
		need_offchan = false;
	if (!params->chan && need_offchan)
		return -EINVAL;
	if (need_offchan && !params->offchan)
		return -EBUSY;

	skb = dev_alloc_skb(local->hw.extra_tx_headroom + params->len +
			    IEEE80211_ENCRYPT_HEADROOM +
			    IEEE80211_ENCRYPT_TAILROOM + 32);
	if (!skb)
		return -ENOMEM;
	skb_reserve(skb, local->hw.extra_tx_headroom +
			 IEEE80211_ENCRYPT_HEADROOM);
	skb_put_data(skb, params->buf, params->len);
	skb->dev = sdata->dev;
	if (!params->dont_wait_for_ack) {
		ack_id = ieee80211_store_ack_skb(sdata, skb, *cookie, false);
		if (!ack_id) {
			kfree_skb(skb);
			return -ENOMEM;
		}
	}
	IEEE80211_SKB_CB(skb)->flags = flags;
	if (need_offchan)
		IEEE80211_SKB_CB(skb)->flags |= IEEE80211_TX_CTL_TX_OFFCHAN |
						IEEE80211_TX_INTFL_OFFCHAN_TX_OK;
	if (!need_offchan) {
		/* the status comes through the ack slot */
		ieee80211_ack_skb_to_info(skb, ack_id);
		ieee80211_tx_skb(sdata, skb);
		return 0;
	}
	/* off channel: send it when there */
	ieee80211_ack_skb_to_info(skb, ack_id);
	ret = ieee80211_start_roc_work(local, sdata, params->chan,
				       params->wait, 0, skb, *cookie,
				       IEEE80211_ROC_TYPE_MGMT_TX);
	if (ret)
		ieee80211_free_txskb(&local->hw, skb);
	return ret;
}

int ieee80211_mgmt_tx_cancel_wait(struct wiphy *wiphy,
				  struct wireless_dev *wdev, u64 cookie)
{
	struct ieee80211_sub_if_data *sdata = IEEE80211_WDEV_TO_SUB_IF(wdev);

	(void)wiphy;
	return ieee80211_cancel_roc(sdata->local, cookie, true);
}

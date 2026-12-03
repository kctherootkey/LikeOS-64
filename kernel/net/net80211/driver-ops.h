/* LikeOS net80211 -- the calls into the SoftMAC driver (struct
 * ieee80211_ops), each with the locking contract the driver interface
 * documents: configuration calls hold the wiphy lock and may sleep; the
 * data path calls (tx, wake_tx_queue) run in any context but hard IRQ
 * with the wiphy lock NOT held.  Interfaces the driver does not know (not
 * added, or removed after a failed restart) are never passed to it.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef LIKEOS_NET80211_DRIVER_OPS_H
#define LIKEOS_NET80211_DRIVER_OPS_H

static inline bool check_sdata_in_driver(struct ieee80211_sub_if_data *sdata)
{
	return !WARN_ONCE(!(sdata->flags & IEEE80211_SDATA_IN_DRIVER),
			  "%s: interface not in the driver\n", sdata->name);
}

/* An AP VLAN is not an interface of the driver: its calls go to the AP
 * it belongs to. */
static inline struct ieee80211_sub_if_data *
get_bss_sdata(struct ieee80211_sub_if_data *sdata)
{
	if (sdata && sdata->vif.type == NL80211_IFTYPE_AP_VLAN && sdata->bss)
		sdata = container_of(sdata->bss, struct ieee80211_sub_if_data,
				     u.ap);
	return sdata;
}

static inline void drv_tx(struct ieee80211_local *local,
			  struct ieee80211_tx_control *control,
			  sk_buff_t *skb)
{
	local->ops->tx(&local->hw, control, skb);
}

static inline int drv_start(struct ieee80211_local *local)
{
	int ret;

	might_sleep();
	lockdep_assert_wiphy(local->hw.wiphy);
	if (WARN_ON(local->started))
		return -EALREADY;
	local->started = true;
	/* allow rx frames */
	smp_mb();
	ret = local->ops->start(&local->hw);
	if (ret)
		local->started = false;
	return ret;
}

static inline void drv_stop(struct ieee80211_local *local, bool suspend)
{
	might_sleep();
	lockdep_assert_wiphy(local->hw.wiphy);
	if (WARN_ON(!local->started))
		return;
	local->ops->stop(&local->hw, suspend);
	/* sync away all work on the tasklet before clearing started */
	tasklet_disable(&local->tasklet);
	tasklet_enable(&local->tasklet);
	barrier();
	local->started = false;
}

static inline int drv_add_interface(struct ieee80211_local *local,
				    struct ieee80211_sub_if_data *sdata)
{
	int ret;

	might_sleep();
	lockdep_assert_wiphy(local->hw.wiphy);
	if (WARN_ON(sdata->vif.type == NL80211_IFTYPE_AP_VLAN ||
		    (sdata->vif.type == NL80211_IFTYPE_MONITOR &&
		     !ieee80211_hw_check(&local->hw, WANT_MONITOR_VIF) &&
		     !(sdata->u.mntr.flags & MONITOR_FLAG_ACTIVE))))
		return -EINVAL;
	ret = local->ops->add_interface(&local->hw, &sdata->vif);
	if (ret == 0)
		sdata->flags |= IEEE80211_SDATA_IN_DRIVER;
	return ret;
}

static inline int drv_change_interface(struct ieee80211_local *local,
				       struct ieee80211_sub_if_data *sdata,
				       enum nl80211_iftype type, bool p2p)
{
	might_sleep();
	lockdep_assert_wiphy(local->hw.wiphy);
	if (!check_sdata_in_driver(sdata))
		return -EIO;
	if (!local->ops->change_interface)
		return -EOPNOTSUPP;
	return local->ops->change_interface(&local->hw, &sdata->vif, type, p2p);
}

static inline void drv_remove_interface(struct ieee80211_local *local,
					struct ieee80211_sub_if_data *sdata)
{
	might_sleep();
	lockdep_assert_wiphy(local->hw.wiphy);
	if (!check_sdata_in_driver(sdata))
		return;
	sdata->flags &= ~IEEE80211_SDATA_IN_DRIVER;
	local->ops->remove_interface(&local->hw, &sdata->vif);
}

static inline int drv_config(struct ieee80211_local *local, int radio_idx,
			     u32 changed)
{
	might_sleep();
	lockdep_assert_wiphy(local->hw.wiphy);
	return local->ops->config(&local->hw, radio_idx, changed);
}

static inline void drv_vif_cfg_changed(struct ieee80211_local *local,
				       struct ieee80211_sub_if_data *sdata,
				       u64 changed)
{
	might_sleep();
	lockdep_assert_wiphy(local->hw.wiphy);
	if (!check_sdata_in_driver(sdata))
		return;
	if (local->ops->vif_cfg_changed)
		local->ops->vif_cfg_changed(&local->hw, &sdata->vif, changed);
	else if (local->ops->bss_info_changed)
		local->ops->bss_info_changed(&local->hw, &sdata->vif,
					     &sdata->vif.bss_conf, changed);
}

static inline void drv_link_info_changed(struct ieee80211_local *local,
					 struct ieee80211_sub_if_data *sdata,
					 struct ieee80211_bss_conf *info,
					 int link_id, u64 changed)
{
	(void)link_id;
	might_sleep();
	lockdep_assert_wiphy(local->hw.wiphy);
	if (WARN_ON_ONCE(changed & (BSS_CHANGED_BEACON |
				    BSS_CHANGED_BEACON_ENABLED) &&
			 sdata->vif.type != NL80211_IFTYPE_AP &&
			 sdata->vif.type != NL80211_IFTYPE_ADHOC &&
			 sdata->vif.type != NL80211_IFTYPE_MESH_POINT &&
			 sdata->vif.type != NL80211_IFTYPE_OCB))
		return;
	if (WARN_ON_ONCE(sdata->vif.type == NL80211_IFTYPE_P2P_DEVICE ||
			 sdata->vif.type == NL80211_IFTYPE_NAN ||
			 (sdata->vif.type == NL80211_IFTYPE_MONITOR &&
			  !sdata->vif.bss_conf.mu_mimo_owner &&
			  !(changed & BSS_CHANGED_TXPOWER))))
		return;
	if (!check_sdata_in_driver(sdata))
		return;
	if (local->ops->link_info_changed)
		local->ops->link_info_changed(&local->hw, &sdata->vif, info,
					      changed);
	else if (local->ops->bss_info_changed)
		local->ops->bss_info_changed(&local->hw, &sdata->vif, info,
					     changed);
}

static inline u64 drv_prepare_multicast(struct ieee80211_local *local,
					struct netdev_hw_addr_list *mc_list)
{
	if (local->ops->prepare_multicast)
		return local->ops->prepare_multicast(&local->hw, mc_list);
	return 0;
}

static inline void drv_configure_filter(struct ieee80211_local *local,
					unsigned int changed_flags,
					unsigned int *total_flags,
					u64 multicast)
{
	might_sleep();
	lockdep_assert_wiphy(local->hw.wiphy);
	local->ops->configure_filter(&local->hw, changed_flags, total_flags,
				     multicast);
}

static inline void drv_config_iface_filter(struct ieee80211_local *local,
					   struct ieee80211_sub_if_data *sdata,
					   unsigned int filter_flags,
					   unsigned int changed_flags)
{
	might_sleep();
	lockdep_assert_wiphy(local->hw.wiphy);
	if (local->ops->config_iface_filter)
		local->ops->config_iface_filter(&local->hw, &sdata->vif,
						filter_flags, changed_flags);
}

static inline int drv_set_key(struct ieee80211_local *local,
			      enum set_key_cmd cmd,
			      struct ieee80211_sub_if_data *sdata,
			      struct ieee80211_sta *sta,
			      struct ieee80211_key_conf *key)
{
	might_sleep();
	lockdep_assert_wiphy(local->hw.wiphy);
	sdata = get_bss_sdata(sdata);
	if (!check_sdata_in_driver(sdata))
		return -EIO;
	if (!local->ops->set_key)
		return -EOPNOTSUPP;
	return local->ops->set_key(&local->hw, cmd, &sdata->vif, sta, key);
}

static inline void drv_update_tkip_key(struct ieee80211_local *local,
				       struct ieee80211_sub_if_data *sdata,
				       struct ieee80211_key_conf *conf,
				       struct sta_info *sta, u32 iv32,
				       u16 *phase1key)
{
	struct ieee80211_sta *ista = NULL;

	if (sta)
		ista = &sta->sta;
	sdata = get_bss_sdata(sdata);
	if (!check_sdata_in_driver(sdata))
		return;
	if (local->ops->update_tkip_key)
		local->ops->update_tkip_key(&local->hw, &sdata->vif, conf,
					    ista, iv32, phase1key);
}

static inline int drv_hw_scan(struct ieee80211_local *local,
			      struct ieee80211_sub_if_data *sdata,
			      struct ieee80211_scan_request *req)
{
	might_sleep();
	lockdep_assert_wiphy(local->hw.wiphy);
	if (!check_sdata_in_driver(sdata))
		return -EIO;
	return local->ops->hw_scan(&local->hw, &sdata->vif, req);
}

static inline void drv_cancel_hw_scan(struct ieee80211_local *local,
				      struct ieee80211_sub_if_data *sdata)
{
	might_sleep();
	lockdep_assert_wiphy(local->hw.wiphy);
	if (!check_sdata_in_driver(sdata))
		return;
	local->ops->cancel_hw_scan(&local->hw, &sdata->vif);
}

static inline void drv_sw_scan_start(struct ieee80211_local *local,
				     struct ieee80211_sub_if_data *sdata,
				     const u8 *mac_addr)
{
	might_sleep();
	lockdep_assert_wiphy(local->hw.wiphy);
	if (local->ops->sw_scan_start)
		local->ops->sw_scan_start(&local->hw, &sdata->vif, mac_addr);
}

static inline void drv_sw_scan_complete(struct ieee80211_local *local,
					struct ieee80211_sub_if_data *sdata)
{
	might_sleep();
	lockdep_assert_wiphy(local->hw.wiphy);
	if (local->ops->sw_scan_complete)
		local->ops->sw_scan_complete(&local->hw, &sdata->vif);
}

static inline int drv_get_stats(struct ieee80211_local *local,
				struct ieee80211_low_level_stats *stats)
{
	might_sleep();
	lockdep_assert_wiphy(local->hw.wiphy);
	if (local->ops->get_stats)
		return local->ops->get_stats(&local->hw, stats);
	return -EOPNOTSUPP;
}

static inline void drv_get_key_seq(struct ieee80211_local *local,
				   struct ieee80211_key *key,
				   struct ieee80211_key_seq *seq)
{
	if (local->ops->get_key_seq)
		local->ops->get_key_seq(&local->hw, &key->conf, seq);
}

static inline int drv_set_frag_threshold(struct ieee80211_local *local,
					 int radio_idx, u32 value)
{
	might_sleep();
	lockdep_assert_wiphy(local->hw.wiphy);
	if (local->ops->set_frag_threshold)
		return local->ops->set_frag_threshold(&local->hw, radio_idx,
						      value);
	return 0;
}

static inline int drv_set_rts_threshold(struct ieee80211_local *local,
					int radio_idx, u32 value)
{
	might_sleep();
	lockdep_assert_wiphy(local->hw.wiphy);
	if (local->ops->set_rts_threshold)
		return local->ops->set_rts_threshold(&local->hw, radio_idx,
						     value);
	return 0;
}

static inline int drv_set_coverage_class(struct ieee80211_local *local,
					 int radio_idx, s16 value)
{
	might_sleep();
	lockdep_assert_wiphy(local->hw.wiphy);
	if (!local->ops->set_coverage_class)
		return -EOPNOTSUPP;
	local->ops->set_coverage_class(&local->hw, radio_idx, value);
	return 0;
}

static inline void drv_sta_notify(struct ieee80211_local *local,
				  struct ieee80211_sub_if_data *sdata,
				  enum sta_notify_cmd cmd,
				  struct ieee80211_sta *sta)
{
	sdata = get_bss_sdata(sdata);
	if (!check_sdata_in_driver(sdata))
		return;
	if (local->ops->sta_notify)
		local->ops->sta_notify(&local->hw, &sdata->vif, cmd, sta);
}

static inline int drv_sta_add(struct ieee80211_local *local,
			      struct ieee80211_sub_if_data *sdata,
			      struct ieee80211_sta *sta)
{
	might_sleep();
	lockdep_assert_wiphy(local->hw.wiphy);
	sdata = get_bss_sdata(sdata);
	if (!check_sdata_in_driver(sdata))
		return -EIO;
	if (local->ops->sta_add)
		return local->ops->sta_add(&local->hw, &sdata->vif, sta);
	return 0;
}

static inline void drv_sta_remove(struct ieee80211_local *local,
				  struct ieee80211_sub_if_data *sdata,
				  struct ieee80211_sta *sta)
{
	might_sleep();
	lockdep_assert_wiphy(local->hw.wiphy);
	sdata = get_bss_sdata(sdata);
	if (!check_sdata_in_driver(sdata))
		return;
	if (local->ops->sta_remove)
		local->ops->sta_remove(&local->hw, &sdata->vif, sta);
}

static inline void drv_sta_pre_rcu_remove(struct ieee80211_local *local,
					  struct ieee80211_sub_if_data *sdata,
					  struct sta_info *sta)
{
	might_sleep();
	lockdep_assert_wiphy(local->hw.wiphy);
	sdata = get_bss_sdata(sdata);
	if (!check_sdata_in_driver(sdata))
		return;
	if (local->ops->sta_pre_rcu_remove)
		local->ops->sta_pre_rcu_remove(&local->hw, &sdata->vif,
					       &sta->sta);
}

int drv_sta_state(struct ieee80211_local *local,
		  struct ieee80211_sub_if_data *sdata, struct sta_info *sta,
		  enum ieee80211_sta_state old_state,
		  enum ieee80211_sta_state new_state);

static inline void drv_link_sta_rc_update(struct ieee80211_local *local,
					  struct ieee80211_sub_if_data *sdata,
					  struct ieee80211_link_sta *link_sta,
					  u32 changed)
{
	sdata = get_bss_sdata(sdata);
	if (!check_sdata_in_driver(sdata))
		return;
	if (local->ops->link_sta_rc_update)
		local->ops->link_sta_rc_update(&local->hw, &sdata->vif,
					       link_sta, changed);
}

static inline void drv_sta_rate_tbl_update(struct ieee80211_local *local,
					   struct ieee80211_sub_if_data *sdata,
					   struct ieee80211_sta *sta)
{
	sdata = get_bss_sdata(sdata);
	if (!check_sdata_in_driver(sdata))
		return;
	if (local->ops->sta_rate_tbl_update)
		local->ops->sta_rate_tbl_update(&local->hw, &sdata->vif, sta);
}

static inline void drv_sta_statistics(struct ieee80211_local *local,
				      struct ieee80211_sub_if_data *sdata,
				      struct ieee80211_sta *sta,
				      struct station_info *sinfo)
{
	might_sleep();
	lockdep_assert_wiphy(local->hw.wiphy);
	sdata = get_bss_sdata(sdata);
	if (!check_sdata_in_driver(sdata))
		return;
	if (local->ops->sta_statistics)
		local->ops->sta_statistics(&local->hw, &sdata->vif, sta, sinfo);
}

static inline int drv_conf_tx(struct ieee80211_local *local,
			      struct ieee80211_link_data *link, u16 ac,
			      const struct ieee80211_tx_queue_params *params)
{
	struct ieee80211_sub_if_data *sdata = link->sdata;

	might_sleep();
	lockdep_assert_wiphy(local->hw.wiphy);
	if (!check_sdata_in_driver(sdata))
		return -EIO;
	if (params->cw_min == 0 || params->cw_min > params->cw_max) {
		/* a driver would program nonsense: refuse it */
		sdata_info(sdata, "AC %d: invalid CW_min/CW_max: %d/%d\n", ac,
			   params->cw_min, params->cw_max);
		return -EINVAL;
	}
	if (local->ops->conf_tx)
		return local->ops->conf_tx(&local->hw, &sdata->vif,
					   link->link_id, ac, params);
	return 0;
}

static inline u64 drv_get_tsf(struct ieee80211_local *local,
			      struct ieee80211_sub_if_data *sdata)
{
	might_sleep();
	lockdep_assert_wiphy(local->hw.wiphy);
	if (!check_sdata_in_driver(sdata))
		return -1ULL;
	if (local->ops->get_tsf)
		return local->ops->get_tsf(&local->hw, &sdata->vif);
	return -1ULL;
}

static inline int drv_ampdu_action(struct ieee80211_local *local,
				   struct ieee80211_sub_if_data *sdata,
				   struct ieee80211_ampdu_params *params)
{
	might_sleep();
	lockdep_assert_wiphy(local->hw.wiphy);
	sdata = get_bss_sdata(sdata);
	if (!check_sdata_in_driver(sdata))
		return -EIO;
	if (local->ops->ampdu_action)
		return local->ops->ampdu_action(&local->hw, &sdata->vif,
						params);
	return -EOPNOTSUPP;
}

static inline int drv_get_survey(struct ieee80211_local *local, int idx,
				 struct survey_info *survey)
{
	if (local->ops->get_survey)
		return local->ops->get_survey(&local->hw, idx, survey);
	return -EOPNOTSUPP;
}

static inline void drv_rfkill_poll(struct ieee80211_local *local)
{
	might_sleep();
	lockdep_assert_wiphy(local->hw.wiphy);
	if (local->ops->rfkill_poll)
		local->ops->rfkill_poll(&local->hw);
}

static inline void drv_flush(struct ieee80211_local *local,
			     struct ieee80211_sub_if_data *sdata, u32 queues,
			     bool drop)
{
	struct ieee80211_vif *vif;

	might_sleep();
	lockdep_assert_wiphy(local->hw.wiphy);
	sdata = get_bss_sdata(sdata);
	vif = sdata ? &sdata->vif : NULL;
	if (sdata && !check_sdata_in_driver(sdata))
		return;
	if (local->ops->flush)
		local->ops->flush(&local->hw, vif, queues, drop);
}

static inline void drv_flush_sta(struct ieee80211_local *local,
				 struct ieee80211_sub_if_data *sdata,
				 struct sta_info *sta)
{
	might_sleep();
	lockdep_assert_wiphy(local->hw.wiphy);
	sdata = get_bss_sdata(sdata);
	if (sdata && !check_sdata_in_driver(sdata))
		return;
	/* a station the driver never had has nothing queued there */
	if (!sta->uploaded)
		return;
	if (local->ops->flush_sta)
		local->ops->flush_sta(&local->hw, &sdata->vif, &sta->sta);
}

static inline void drv_channel_switch(struct ieee80211_local *local,
				      struct ieee80211_sub_if_data *sdata,
				      struct ieee80211_channel_switch *ch_switch)
{
	might_sleep();
	lockdep_assert_wiphy(local->hw.wiphy);
	local->ops->channel_switch(&local->hw, &sdata->vif, ch_switch);
}

static inline int drv_set_antenna(struct ieee80211_local *local,
				  int radio_idx, u32 tx_ant, u32 rx_ant)
{
	might_sleep();
	lockdep_assert_wiphy(local->hw.wiphy);
	if (!local->ops->set_antenna)
		return -EOPNOTSUPP;
	return local->ops->set_antenna(&local->hw, radio_idx, tx_ant, rx_ant);
}

static inline int drv_get_antenna(struct ieee80211_local *local,
				  int radio_idx, u32 *tx_ant, u32 *rx_ant)
{
	might_sleep();
	lockdep_assert_wiphy(local->hw.wiphy);
	if (!local->ops->get_antenna)
		return -EOPNOTSUPP;
	return local->ops->get_antenna(&local->hw, radio_idx, tx_ant, rx_ant);
}

static inline int drv_remain_on_channel(struct ieee80211_local *local,
					struct ieee80211_sub_if_data *sdata,
					struct ieee80211_channel *chan,
					unsigned int duration,
					enum ieee80211_roc_type type)
{
	might_sleep();
	lockdep_assert_wiphy(local->hw.wiphy);
	return local->ops->remain_on_channel(&local->hw, &sdata->vif, chan,
					     (int)duration, type);
}

static inline int drv_cancel_remain_on_channel(struct ieee80211_local *local,
					       struct ieee80211_sub_if_data *sdata)
{
	might_sleep();
	lockdep_assert_wiphy(local->hw.wiphy);
	return local->ops->cancel_remain_on_channel(&local->hw, &sdata->vif);
}

static inline bool drv_tx_frames_pending(struct ieee80211_local *local)
{
	might_sleep();
	lockdep_assert_wiphy(local->hw.wiphy);
	if (local->ops->tx_frames_pending)
		return local->ops->tx_frames_pending(&local->hw);
	return false;
}

static inline int drv_set_bitrate_mask(struct ieee80211_local *local,
				       struct ieee80211_sub_if_data *sdata,
				       const struct cfg80211_bitrate_mask *mask)
{
	might_sleep();
	lockdep_assert_wiphy(local->hw.wiphy);
	if (!check_sdata_in_driver(sdata))
		return -EIO;
	if (local->ops->set_bitrate_mask)
		return local->ops->set_bitrate_mask(&local->hw, &sdata->vif,
						    mask);
	return -EOPNOTSUPP;
}

static inline void drv_set_rekey_data(struct ieee80211_local *local,
				      struct ieee80211_sub_if_data *sdata,
				      struct cfg80211_gtk_rekey_data *data)
{
	if (!check_sdata_in_driver(sdata))
		return;
	if (local->ops->set_rekey_data)
		local->ops->set_rekey_data(&local->hw, &sdata->vif, data);
}

static inline void drv_event_callback(struct ieee80211_local *local,
				      struct ieee80211_sub_if_data *sdata,
				      const struct ieee80211_event *event)
{
	if (local->ops->event_callback)
		local->ops->event_callback(&local->hw, &sdata->vif, event);
}

static inline void drv_mgd_prepare_tx(struct ieee80211_local *local,
				      struct ieee80211_sub_if_data *sdata,
				      struct ieee80211_prep_tx_info *info)
{
	might_sleep();
	lockdep_assert_wiphy(local->hw.wiphy);
	if (!check_sdata_in_driver(sdata))
		return;
	WARN_ON_ONCE(sdata->vif.type != NL80211_IFTYPE_STATION);
	/* a connection without links (non-MLO) is on the default link */
	info->link_id = info->link_id < 0 ? 0 : info->link_id;
	if (local->ops->mgd_prepare_tx)
		local->ops->mgd_prepare_tx(&local->hw, &sdata->vif, info);
}

static inline void drv_mgd_complete_tx(struct ieee80211_local *local,
				       struct ieee80211_sub_if_data *sdata,
				       struct ieee80211_prep_tx_info *info)
{
	might_sleep();
	lockdep_assert_wiphy(local->hw.wiphy);
	if (!check_sdata_in_driver(sdata))
		return;
	WARN_ON_ONCE(sdata->vif.type != NL80211_IFTYPE_STATION);
	/* a connection without links (non-MLO) is on the default link */
	info->link_id = info->link_id < 0 ? 0 : info->link_id;
	if (local->ops->mgd_complete_tx)
		local->ops->mgd_complete_tx(&local->hw, &sdata->vif, info);
}

static inline int drv_add_chanctx(struct ieee80211_local *local,
				  struct ieee80211_chanctx *ctx)
{
	int ret = -EOPNOTSUPP;

	might_sleep();
	lockdep_assert_wiphy(local->hw.wiphy);
	if (local->ops->add_chanctx)
		ret = local->ops->add_chanctx(&local->hw, &ctx->conf);
	if (!ret)
		ctx->driver_present = true;
	return ret;
}

static inline void drv_remove_chanctx(struct ieee80211_local *local,
				      struct ieee80211_chanctx *ctx)
{
	might_sleep();
	lockdep_assert_wiphy(local->hw.wiphy);
	if (WARN_ON(!ctx->driver_present))
		return;
	if (local->ops->remove_chanctx)
		local->ops->remove_chanctx(&local->hw, &ctx->conf);
	ctx->driver_present = false;
}

static inline void drv_change_chanctx(struct ieee80211_local *local,
				      struct ieee80211_chanctx *ctx,
				      u32 changed)
{
	might_sleep();
	lockdep_assert_wiphy(local->hw.wiphy);
	if (local->ops->change_chanctx) {
		WARN_ON_ONCE(!ctx->driver_present);
		local->ops->change_chanctx(&local->hw, &ctx->conf, changed);
	}
}

static inline int drv_assign_vif_chanctx(struct ieee80211_local *local,
					 struct ieee80211_sub_if_data *sdata,
					 struct ieee80211_bss_conf *link_conf,
					 struct ieee80211_chanctx *ctx)
{
	might_sleep();
	lockdep_assert_wiphy(local->hw.wiphy);
	/* the virtual monitor of a config() driver is not in the driver */
	if (sdata->vif.type == NL80211_IFTYPE_MONITOR &&
	    local->emulate_chanctx &&
	    !ieee80211_hw_check(&local->hw, WANT_MONITOR_VIF))
		return 0;
	if (!check_sdata_in_driver(sdata))
		return -EIO;
	if (local->ops->assign_vif_chanctx) {
		WARN_ON_ONCE(!ctx->driver_present);
		return local->ops->assign_vif_chanctx(&local->hw, &sdata->vif,
						      link_conf, &ctx->conf);
	}
	return 0;
}

static inline void drv_unassign_vif_chanctx(struct ieee80211_local *local,
					    struct ieee80211_sub_if_data *sdata,
					    struct ieee80211_bss_conf *link_conf,
					    struct ieee80211_chanctx *ctx)
{
	might_sleep();
	lockdep_assert_wiphy(local->hw.wiphy);
	if (sdata->vif.type == NL80211_IFTYPE_MONITOR &&
	    local->emulate_chanctx &&
	    !ieee80211_hw_check(&local->hw, WANT_MONITOR_VIF))
		return;
	if (!check_sdata_in_driver(sdata))
		return;
	if (local->ops->unassign_vif_chanctx) {
		WARN_ON_ONCE(!ctx->driver_present);
		local->ops->unassign_vif_chanctx(&local->hw, &sdata->vif,
						 link_conf, &ctx->conf);
	}
}

static inline void drv_reconfig_complete(struct ieee80211_local *local,
					 enum ieee80211_reconfig_type type)
{
	might_sleep();
	lockdep_assert_wiphy(local->hw.wiphy);
	if (local->ops->reconfig_complete)
		local->ops->reconfig_complete(&local->hw, type);
}

static inline int drv_pre_channel_switch(struct ieee80211_sub_if_data *sdata,
					 struct ieee80211_channel_switch *ch)
{
	struct ieee80211_local *local = sdata->local;

	might_sleep();
	lockdep_assert_wiphy(local->hw.wiphy);
	if (!check_sdata_in_driver(sdata))
		return -EIO;
	if (local->ops->pre_channel_switch)
		return local->ops->pre_channel_switch(&local->hw, &sdata->vif,
						      ch);
	return 0;
}

static inline int drv_post_channel_switch(struct ieee80211_link_data *link)
{
	struct ieee80211_sub_if_data *sdata = link->sdata;
	struct ieee80211_local *local = sdata->local;

	might_sleep();
	lockdep_assert_wiphy(local->hw.wiphy);
	if (!check_sdata_in_driver(sdata))
		return -EIO;
	if (local->ops->post_channel_switch)
		return local->ops->post_channel_switch(&local->hw, &sdata->vif,
						       link->conf);
	return 0;
}

static inline void drv_abort_channel_switch(struct ieee80211_link_data *link)
{
	struct ieee80211_sub_if_data *sdata = link->sdata;
	struct ieee80211_local *local = sdata->local;

	might_sleep();
	lockdep_assert_wiphy(local->hw.wiphy);
	if (!check_sdata_in_driver(sdata))
		return;
	if (local->ops->abort_channel_switch)
		local->ops->abort_channel_switch(&local->hw, &sdata->vif,
						 link->conf);
}

static inline void drv_channel_switch_rx_beacon(struct ieee80211_sub_if_data *s,
						struct ieee80211_channel_switch *ch)
{
	struct ieee80211_local *local = s->local;

	if (!check_sdata_in_driver(s))
		return;
	if (local->ops->channel_switch_rx_beacon)
		local->ops->channel_switch_rx_beacon(&local->hw, &s->vif, ch);
}

static inline u32 drv_get_expected_throughput(struct ieee80211_local *local,
					      struct sta_info *sta)
{
	if (local->ops->get_expected_throughput && sta->uploaded)
		return local->ops->get_expected_throughput(&local->hw,
							   &sta->sta);
	return 0;
}

static inline int drv_get_txpower(struct ieee80211_local *local,
				  struct ieee80211_sub_if_data *sdata,
				  unsigned int link_id, int *dbm)
{
	might_sleep();
	lockdep_assert_wiphy(local->hw.wiphy);
	if (!local->ops->get_txpower)
		return -EOPNOTSUPP;
	return local->ops->get_txpower(&local->hw, &sdata->vif, link_id, dbm);
}

static inline void drv_wake_tx_queue(struct ieee80211_local *local,
				     struct txq_info *txq)
{
	struct ieee80211_sub_if_data *sdata = vif_to_sdata(txq->txq.vif);

	/* In reconfig don't transmit now, but mark for waking later */
	if (local->in_reconfig) {
		set_bit(IEEE80211_TXQ_DIRTY, &txq->flags);
		return;
	}
	if (!check_sdata_in_driver(sdata))
		return;
	local->ops->wake_tx_queue(&local->hw, &txq->txq);
}

static inline void schedule_and_wake_txq(struct ieee80211_local *local,
					 struct txq_info *txqi)
{
	__ieee80211_schedule_txq(&local->hw, &txqi->txq, true);
	drv_wake_tx_queue(local, txqi);
}

static inline void drv_sync_rx_queues(struct ieee80211_local *local,
				      struct sta_info *sta)
{
	(void)sta;
	if (local->ops->sync_rx_queues)
		local->ops->sync_rx_queues(&local->hw);
}

static inline bool drv_can_aggregate_in_amsdu(struct ieee80211_local *local,
					      sk_buff_t *head, sk_buff_t *skb)
{
	if (!local->ops->can_aggregate_in_amsdu)
		return true;
	return local->ops->can_aggregate_in_amsdu(&local->hw, head, skb);
}

static inline void drv_sta_set_decap_offload(struct ieee80211_local *local,
					     struct ieee80211_sub_if_data *sdata,
					     struct ieee80211_sta *sta,
					     bool enabled)
{
	might_sleep();
	lockdep_assert_wiphy(local->hw.wiphy);
	sdata = get_bss_sdata(sdata);
	if (!check_sdata_in_driver(sdata))
		return;
	if (local->ops->sta_set_decap_offload)
		local->ops->sta_set_decap_offload(&local->hw, &sdata->vif, sta,
						  enabled);
}

/* a station of a 4-address AP VLAN (WDS): the driver's own handling */
static inline void drv_sta_set_4addr(struct ieee80211_local *local,
				     struct ieee80211_sub_if_data *sdata,
				     struct ieee80211_sta *sta, bool enabled)
{
	sdata = get_bss_sdata(sdata);
	might_sleep();
	lockdep_assert_wiphy(local->hw.wiphy);
	if (!check_sdata_in_driver(sdata))
		return;
	if (local->ops->sta_set_4addr)
		local->ops->sta_set_4addr(&local->hw, &sdata->vif, sta, enabled);
}

static inline void drv_update_vif_offload(struct ieee80211_local *local,
					  struct ieee80211_sub_if_data *sdata)
{
	might_sleep();
	lockdep_assert_wiphy(local->hw.wiphy);
	if (!check_sdata_in_driver(sdata))
		return;
	if (local->ops->update_vif_offload)
		local->ops->update_vif_offload(&local->hw, &sdata->vif);
}

static inline void drv_prep_add_interface(struct ieee80211_local *local,
					  enum nl80211_iftype type)
{
	might_sleep();
	lockdep_assert_wiphy(local->hw.wiphy);
	if (local->ops->prep_add_interface)
		local->ops->prep_add_interface(&local->hw, type);
}

/* ---- AP mode and AP power save (ap.c, ps.c) ---- */

static inline int drv_start_ap(struct ieee80211_local *local,
			       struct ieee80211_sub_if_data *sdata,
			       struct ieee80211_bss_conf *link_conf)
{
	might_sleep();
	lockdep_assert_wiphy(local->hw.wiphy);
	if (!check_sdata_in_driver(sdata))
		return -EIO;
	if (!local->ops->start_ap)
		return 0;
	return local->ops->start_ap(&local->hw, &sdata->vif, link_conf);
}

static inline void drv_stop_ap(struct ieee80211_local *local,
			       struct ieee80211_sub_if_data *sdata,
			       struct ieee80211_bss_conf *link_conf)
{
	might_sleep();
	lockdep_assert_wiphy(local->hw.wiphy);
	if (!check_sdata_in_driver(sdata))
		return;
	if (local->ops->stop_ap)
		local->ops->stop_ap(&local->hw, &sdata->vif, link_conf);
}

/* any context but hard IRQ (the TIM of a beacon template) */
static inline void drv_set_tim(struct ieee80211_local *local,
			       struct ieee80211_sta *sta, bool set)
{
	if (local->ops->set_tim)
		local->ops->set_tim(&local->hw, sta, set);
}

static inline void
drv_release_buffered_frames(struct ieee80211_local *local,
			    struct sta_info *sta, u16 tids, int num_frames,
			    enum ieee80211_frame_release_type reason,
			    bool more_data)
{
	if (local->ops->release_buffered_frames)
		local->ops->release_buffered_frames(&local->hw, &sta->sta, tids,
						    num_frames, reason,
						    more_data);
}

static inline void
drv_allow_buffered_frames(struct ieee80211_local *local,
			  struct sta_info *sta, u16 tids, int num_frames,
			  enum ieee80211_frame_release_type reason,
			  bool more_data)
{
	if (local->ops->allow_buffered_frames)
		local->ops->allow_buffered_frames(&local->hw, &sta->sta, tids,
						  num_frames, reason,
						  more_data);
}

#endif /* LIKEOS_NET80211_DRIVER_OPS_H */

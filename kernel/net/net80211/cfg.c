/* LikeOS net80211 -- the wireless core's operations (cfg80211_ops) for
 * SoftMAC radios: interfaces, keys, stations, scanning, authentication
 * and association, management frames, power and radio parameters.  The
 * wireless core calls them from nl80211 with the wiphy lock held (and
 * rtnl where the operation needs it); they turn into MLME requests,
 * station/key changes and driver calls.
 *
 * AP mode is ap.c (START_AP .. STOP_AP, stations, BSS and queue
 * parameters, client probes).  Mesh, IBSS, OCB, NAN, TDLS, PMSR and the
 * PMKSA cache (a full-MAC matter) are not offered: their ops stay empty
 * and nl80211 answers -EOPNOTSUPP.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "ieee80211_i.h"

/* ---- interfaces ---- */

static struct wireless_dev *ieee80211_add_iface(struct wiphy *wiphy,
						const char *name,
						unsigned char name_assign_type,
						enum nl80211_iftype type,
						struct vif_params *params)
{
	struct ieee80211_local *local = wiphy_priv(wiphy);
	struct wireless_dev *wdev;
	int err;

	err = ieee80211_if_add(local, name, name_assign_type, &wdev, type,
			       params);
	if (err)
		return ERR_PTR(err);
	return wdev;
}

static int ieee80211_del_iface(struct wiphy *wiphy, struct wireless_dev *wdev)
{
	(void)wiphy;
	ieee80211_if_remove(IEEE80211_WDEV_TO_SUB_IF(wdev));
	return 0;
}

static int ieee80211_change_iface(struct wiphy *wiphy, struct net_device *dev,
				  enum nl80211_iftype type,
				  struct vif_params *params)
{
	struct ieee80211_sub_if_data *sdata = IEEE80211_DEV_TO_SUB_IF(dev);
	int ret;

	(void)wiphy;
	ret = ieee80211_if_change_type(sdata, type);
	if (ret)
		return ret;
	if (type == NL80211_IFTYPE_AP_VLAN && params &&
	    params->use_4addr == 0) {
		/* no longer WDS: the VLAN lets go of its station */
		RCU_INIT_POINTER(sdata->u.vlan.sta, NULL);
		ieee80211_check_fast_rx_iface(sdata);
	} else if (type == NL80211_IFTYPE_STATION && params &&
		   params->use_4addr >= 0) {
		struct ieee80211_if_managed *ifmgd = &sdata->u.mgd;
		struct sta_info *sta;

		if (params->use_4addr == ifmgd->use_4addr)
			return 0;
		ifmgd->use_4addr = params->use_4addr;
		if (!sdata->vif.cfg.assoc)
			return 0;
		sta = sta_info_get(sdata, sdata->deflink.mgd.bssid);
		if (sta)
			drv_sta_set_4addr(sdata->local, sdata, &sta->sta,
					  params->use_4addr);
		if (params->use_4addr)
			ieee80211_send_4addr_nullfunc(sdata->local, sdata);
	}
	if (sdata->vif.type == NL80211_IFTYPE_MONITOR && params &&
	    params->flags & MONITOR_FLAG_CHANGED) {
		if (ieee80211_sdata_running(sdata))
			return -EBUSY; /* flags change while up: not here */
		sdata->u.mntr.flags = params->flags & ~MONITOR_FLAG_CHANGED;
	}
	return 0;
}

/* ---- keys ---- */

static struct ieee80211_key *
ieee80211_lookup_key(struct ieee80211_sub_if_data *sdata, int link_id,
		     u8 key_idx, bool pairwise, const u8 *mac_addr)
{
	struct ieee80211_local *local = sdata->local;
	struct ieee80211_link_data *link = &sdata->deflink;
	struct ieee80211_key *key;

	(void)local;
	(void)link_id;
	if (mac_addr) {
		struct sta_info *sta;

		sta = sta_info_get_bss(sdata, mac_addr);
		if (!sta)
			return NULL;
		if (pairwise && key_idx < NUM_DEFAULT_KEYS)
			return rcu_dereference_check(sta->ptk[key_idx],
						     lockdep_is_held(&local->hw.wiphy->mtx));
		if (!pairwise && key_idx < N80211_NUM_GROUP_KEYS)
			return rcu_dereference_check(sta->gtk[key_idx],
						     lockdep_is_held(&local->hw.wiphy->mtx));
		return NULL;
	}
	if (pairwise && key_idx < NUM_DEFAULT_KEYS)
		return NULL;
	if (key_idx < N80211_NUM_GROUP_KEYS) {
		key = rcu_dereference_check(link->gtk[key_idx],
					    lockdep_is_held(&local->hw.wiphy->mtx));
		if (key)
			return key;
	}
	if (key_idx < NUM_DEFAULT_KEYS)
		return rcu_dereference_check(sdata->keys[key_idx],
					     lockdep_is_held(&local->hw.wiphy->mtx));
	return NULL;
}

static int ieee80211_add_key(struct wiphy *wiphy, struct wireless_dev *wdev,
			     int link_id, u8 key_idx, bool pairwise,
			     const u8 *mac_addr, struct key_params *params)
{
	struct ieee80211_sub_if_data *sdata = IEEE80211_WDEV_TO_SUB_IF(wdev);
	struct ieee80211_local *local = sdata->local;
	struct sta_info *sta = NULL;
	struct ieee80211_key *key;
	int err;

	lockdep_assert_wiphy(wiphy);
	if (!ieee80211_sdata_running(sdata))
		return -ENETDOWN;
	if (link_id > 0)
		return -EOPNOTSUPP; /* MLO is not supported */
	if (pairwise && params->mode == NL80211_KEY_SET_TX)
		return -EINVAL; /* SET_TX goes through set_default_key */

	/* reject WEP and TKIP keys if WEP failed to initialize */
	switch (params->cipher) {
	case WLAN_CIPHER_SUITE_WEP40:
	case WLAN_CIPHER_SUITE_TKIP:
	case WLAN_CIPHER_SUITE_WEP104:
		if (WARN_ON_ONCE(fips_enabled))
			return -EINVAL;
		break;
	default:
		break;
	}
	key = ieee80211_key_alloc(params->cipher, key_idx, (size_t)params->key_len,
				  params->key, (size_t)params->seq_len,
				  params->seq);
	if (IS_ERR(key))
		return PTR_ERR(key);
	/* a pairwise key belongs to no link, a group key to its own (the
	 * driver finds the AP's station of a client by it, also when the
	 * station is already gone) */
	if (pairwise) {
		key->conf.flags |= IEEE80211_KEY_FLAG_PAIRWISE;
		key->conf.link_id = -1;
		if (params->mode == NL80211_KEY_NO_TX) {
			key->conf.flags |= IEEE80211_KEY_FLAG_NO_AUTO_TX;
			key->flags |= KEY_FLAG_RX_ONLY;
		}
	} else {
		key->conf.link_id = (int)sdata->deflink.link_id;
	}
	if (mac_addr) {
		sta = sta_info_get_bss(sdata, mac_addr);
		/* The ASSOC test makes sure the driver is ready to receive
		 * the key. When wpa_supplicant has roamed using FT, it
		 * attempts to set the key before association has
		 * completed, this rejects that attempt so it will set the
		 * key again after association.
		 *
		 * TODO: accept the key if we have a station entry and add
		 *       it to the device after the station. */
		if (!sta || !test_sta_flag(sta, WLAN_STA_ASSOC)) {
			ieee80211_key_free_unused(key);
			return -ENOENT;
		}
	}
	switch (sdata->vif.type) {
	case NL80211_IFTYPE_STATION:
	case NL80211_IFTYPE_P2P_CLIENT:
		if (sdata->u.mgd.flags & IEEE80211_STA_MFP_ENABLED)
			key->conf.flags |= IEEE80211_KEY_FLAG_RX_MGMT;
		break;
	default:
		break;
	}
	err = ieee80211_key_link(key, &sdata->deflink, sta);
	/* KRACK protection: a reinstalled identical key is accepted
	 * without touching the counters */
	if (err == -EALREADY)
		err = 0;
	if (!err && sta)
		ieee80211_check_fast_rx(sta);
	(void)local;
	return err;
}

static int ieee80211_del_key(struct wiphy *wiphy, struct wireless_dev *wdev,
			     int link_id, u8 key_idx, bool pairwise,
			     const u8 *mac_addr)
{
	struct ieee80211_sub_if_data *sdata = IEEE80211_WDEV_TO_SUB_IF(wdev);
	struct ieee80211_key *key;

	lockdep_assert_wiphy(wiphy);
	key = ieee80211_lookup_key(sdata, link_id, key_idx, pairwise, mac_addr);
	if (!key)
		return -ENOENT;
	ieee80211_key_free(key, sdata->vif.type == NL80211_IFTYPE_STATION);
	return 0;
}

static int ieee80211_get_key(struct wiphy *wiphy, struct wireless_dev *wdev,
			     int link_id, u8 key_idx, bool pairwise,
			     const u8 *mac_addr, void *cookie,
			     void (*callback)(void *cookie,
					      struct key_params *params))
{
	struct ieee80211_sub_if_data *sdata = IEEE80211_WDEV_TO_SUB_IF(wdev);
	struct key_params params;
	struct ieee80211_key *key;
	u8 seq[IEEE80211_MAX_PN_LEN];

	lockdep_assert_wiphy(wiphy);
	key = ieee80211_lookup_key(sdata, link_id, key_idx, pairwise, mac_addr);
	if (!key)
		return -ENOENT;
	memset(&params, 0, sizeof(params));
	params.cipher = key->conf.cipher;
	ieee80211_key_get_seq(key, &params, seq);
	/* the key material itself never leaves the kernel */
	params.key = NULL;
	params.key_len = 0;
	callback(cookie, &params);
	return 0;
}

static int ieee80211_config_default_key(struct wiphy *wiphy,
					struct net_device *dev, int link_id,
					u8 key_idx, bool uni, bool multi)
{
	struct ieee80211_sub_if_data *sdata = IEEE80211_DEV_TO_SUB_IF(dev);

	lockdep_assert_wiphy(wiphy);
	(void)link_id;
	ieee80211_set_default_key(&sdata->deflink, key_idx, uni, multi);
	return 0;
}

static int ieee80211_config_default_mgmt_key(struct wiphy *wiphy,
					     struct wireless_dev *wdev,
					     int link_id, u8 key_idx)
{
	struct ieee80211_sub_if_data *sdata = IEEE80211_WDEV_TO_SUB_IF(wdev);

	lockdep_assert_wiphy(wiphy);
	(void)link_id;
	ieee80211_set_default_mgmt_key(&sdata->deflink, key_idx);
	return 0;
}

static int ieee80211_config_default_beacon_key(struct wiphy *wiphy,
					       struct wireless_dev *wdev,
					       int link_id, u8 key_idx)
{
	struct ieee80211_sub_if_data *sdata = IEEE80211_WDEV_TO_SUB_IF(wdev);

	lockdep_assert_wiphy(wiphy);
	(void)link_id;
	ieee80211_set_default_beacon_key(&sdata->deflink, key_idx);
	return 0;
}

/* ---- stations ---- */

static int ieee80211_get_station(struct wiphy *wiphy, struct wireless_dev *wdev,
				 const u8 *mac, struct station_info *sinfo)
{
	struct ieee80211_sub_if_data *sdata = IEEE80211_WDEV_TO_SUB_IF(wdev);
	struct sta_info *sta;

	lockdep_assert_wiphy(wiphy);
	sta = sta_info_get_bss(sdata, mac);
	if (!sta)
		return -ENOENT;
	sta_set_sinfo(sta, sinfo, true);
	return 0;
}

static int ieee80211_dump_station(struct wiphy *wiphy,
				  struct wireless_dev *wdev, int idx, u8 *mac,
				  struct station_info *sinfo)
{
	struct ieee80211_sub_if_data *sdata = IEEE80211_WDEV_TO_SUB_IF(wdev);
	struct sta_info *sta;

	lockdep_assert_wiphy(wiphy);
	sta = sta_info_get_by_idx(sdata, idx);
	if (!sta)
		return -ENOENT;
	memcpy(mac, sta->sta.addr, ETH_ALEN);
	sta_set_sinfo(sta, sinfo, true);
	return 0;
}

static int ieee80211_change_station(struct wiphy *wiphy,
				    struct wireless_dev *wdev, const u8 *mac,
				    struct station_parameters *params)
{
	struct ieee80211_sub_if_data *sdata = IEEE80211_WDEV_TO_SUB_IF(wdev);
	struct sta_info *sta;
	int err;

	lockdep_assert_wiphy(wiphy);
	sta = sta_info_get_bss(sdata, mac);
	if (!sta)
		return -ENOENT;
	switch (sdata->vif.type) {
	case NL80211_IFTYPE_STATION:
	case NL80211_IFTYPE_P2P_CLIENT:
		/* a client may only authorize (or unauthorize) its AP */
		if (params->sta_flags_mask & ~BIT(NL80211_STA_FLAG_AUTHORIZED))
			return -EINVAL;
		break;
	case NL80211_IFTYPE_AP:
	case NL80211_IFTYPE_AP_VLAN:
		err = cfg80211_check_station_change(wiphy, params,
						    test_sta_flag(sta, WLAN_STA_ASSOC) ?
							    CFG80211_STA_AP_CLIENT :
							    CFG80211_STA_AP_CLIENT_UNASSOC);
		if (err)
			return err;
		return ieee80211_ap_change_station(sdata, sta, params);
	default:
		return -EOPNOTSUPP;
	}
	if (params->sta_flags_mask & BIT(NL80211_STA_FLAG_AUTHORIZED)) {
		if (params->sta_flags_set & BIT(NL80211_STA_FLAG_AUTHORIZED)) {
			if (!test_sta_flag(sta, WLAN_STA_ASSOC))
				return -EINVAL;
			err = sta_info_move_state(sta, IEEE80211_STA_AUTHORIZED);
		} else {
			err = sta_info_move_state(sta, IEEE80211_STA_ASSOC);
		}
		if (err)
			return err;
		/* power save follows the port */
		ieee80211_recalc_ps_vif(sdata);
	}
	return 0;
}

/* ---- scanning ---- */

static int ieee80211_scan(struct wiphy *wiphy,
			  struct cfg80211_scan_request *req)
{
	struct ieee80211_sub_if_data *sdata;

	(void)wiphy;
	sdata = IEEE80211_WDEV_TO_SUB_IF(req->wdev);
	switch (ieee80211_vif_type_p2p(&sdata->vif)) {
	case NL80211_IFTYPE_STATION:
	case NL80211_IFTYPE_P2P_CLIENT:
		break;
	default:
		return -EOPNOTSUPP;
	}
	if (!ieee80211_sdata_running(sdata))
		return -ENETDOWN;
	return ieee80211_request_scan(sdata, req);
}

static void ieee80211_abort_scan(struct wiphy *wiphy, struct wireless_dev *wdev)
{
	(void)wdev;
	ieee80211_scan_cancel(wiphy_priv(wiphy));
}

static int ieee80211_sched_scan_start(struct wiphy *wiphy,
				      struct net_device *dev,
				      struct cfg80211_sched_scan_request *req)
{
	struct ieee80211_sub_if_data *sdata = IEEE80211_DEV_TO_SUB_IF(dev);

	(void)wiphy;
	if (!sdata->local->ops->sched_scan_start)
		return -EOPNOTSUPP;
	return ieee80211_request_sched_scan_start(sdata, req);
}

static int ieee80211_sched_scan_stop(struct wiphy *wiphy,
				     struct net_device *dev, u64 reqid)
{
	struct ieee80211_local *local = wiphy_priv(wiphy);

	(void)dev;
	(void)reqid;
	if (!local->ops->sched_scan_stop)
		return -EOPNOTSUPP;
	return ieee80211_request_sched_scan_stop(local);
}

/* ---- MLME ---- */

static int ieee80211_auth(struct wiphy *wiphy, struct net_device *dev,
			  struct cfg80211_auth_request *req)
{
	(void)wiphy;
	return ieee80211_mgd_auth(IEEE80211_DEV_TO_SUB_IF(dev), req);
}

static int ieee80211_assoc(struct wiphy *wiphy, struct net_device *dev,
			   struct cfg80211_assoc_request *req)
{
	(void)wiphy;
	return ieee80211_mgd_assoc(IEEE80211_DEV_TO_SUB_IF(dev), req);
}

static int ieee80211_deauth(struct wiphy *wiphy, struct net_device *dev,
			    struct cfg80211_deauth_request *req)
{
	(void)wiphy;
	return ieee80211_mgd_deauth(IEEE80211_DEV_TO_SUB_IF(dev), req);
}

static int ieee80211_disassoc(struct wiphy *wiphy, struct net_device *dev,
			      struct cfg80211_disassoc_request *req)
{
	(void)wiphy;
	return ieee80211_mgd_disassoc(IEEE80211_DEV_TO_SUB_IF(dev), req);
}

static int ieee80211_cfg_mgmt_tx(struct wiphy *wiphy, struct wireless_dev *wdev,
				 struct cfg80211_mgmt_tx_params *params,
				 u64 cookie)
{
	return ieee80211_mgmt_tx(wiphy, wdev, params, &cookie);
}

static int ieee80211_cfg_roc(struct wiphy *wiphy, struct wireless_dev *wdev,
			     struct ieee80211_channel *chan,
			     unsigned int duration, u64 cookie,
			     const u8 *rx_addr)
{
	(void)rx_addr;
	return ieee80211_remain_on_channel(wiphy, wdev, chan, duration, &cookie);
}

static void
ieee80211_update_mgmt_frame_registrations(struct wiphy *wiphy,
					  struct wireless_dev *wdev,
					  struct mgmt_frame_regs *upd)
{
	struct ieee80211_local *local = wiphy_priv(wiphy);
	struct ieee80211_sub_if_data *sdata = IEEE80211_WDEV_TO_SUB_IF(wdev);
	u32 preq_mask = BIT(IEEE80211_STYPE_PROBE_REQ >> 4);
	u32 action_mask = BIT(IEEE80211_STYPE_ACTION >> 4);
	bool global_change, intf_change;

	global_change = (local->probe_req_reg != !!(upd->global_stypes &
						     preq_mask)) ||
			(local->rx_mcast_action_reg !=
			 !!(upd->global_mcast_stypes & action_mask));
	local->probe_req_reg = upd->global_stypes & preq_mask;
	local->rx_mcast_action_reg = upd->global_mcast_stypes & action_mask;
	intf_change = (sdata->vif.probe_req_reg !=
		       !!(upd->interface_stypes & preq_mask)) ||
		      (sdata->vif.rx_mcast_action_reg !=
		       !!(upd->interface_mcast_stypes & action_mask));
	sdata->vif.probe_req_reg = upd->interface_stypes & preq_mask;
	sdata->vif.rx_mcast_action_reg = upd->interface_mcast_stypes &
					 action_mask;
	if (!local->open_count)
		return;
	if (intf_change && ieee80211_sdata_running(sdata))
		drv_config_iface_filter(local, sdata,
					sdata->vif.probe_req_reg ?
						FIF_PROBE_REQ : 0,
					FIF_PROBE_REQ);
	if (global_change)
		ieee80211_configure_filter(local);
}

static int ieee80211_tx_control_port_op(struct wiphy *wiphy,
					struct net_device *dev,
					const u8 *buf, size_t len,
					const u8 *dest, const __be16 proto,
					const bool noencrypt, int link_id,
					u64 cookie)
{
	return ieee80211_tx_control_port(wiphy, dev, buf, len, dest, proto,
					 noencrypt, link_id,
					 cookie ? &cookie : NULL);
}

static int ieee80211_set_rekey_data(struct wiphy *wiphy,
				    struct net_device *dev,
				    struct cfg80211_gtk_rekey_data *data)
{
	struct ieee80211_local *local = wiphy_priv(wiphy);
	struct ieee80211_sub_if_data *sdata = IEEE80211_DEV_TO_SUB_IF(dev);

	if (!local->ops->set_rekey_data)
		return -EOPNOTSUPP;
	drv_set_rekey_data(local, sdata, data);
	return 0;
}

static int ieee80211_set_cqm_rssi_config(struct wiphy *wiphy,
					 struct net_device *dev,
					 s32 rssi_thold, u32 rssi_hyst)
{
	struct ieee80211_sub_if_data *sdata = IEEE80211_DEV_TO_SUB_IF(dev);
	struct ieee80211_vif *vif = &sdata->vif;
	struct ieee80211_bss_conf *bss_conf = &vif->bss_conf;

	(void)wiphy;
	if (rssi_thold == bss_conf->cqm_rssi_thold &&
	    rssi_hyst == bss_conf->cqm_rssi_hyst)
		return 0;
	if (sdata->vif.driver_flags & IEEE80211_VIF_BEACON_FILTER &&
	    !(sdata->vif.driver_flags & IEEE80211_VIF_SUPPORTS_CQM_RSSI))
		return -EOPNOTSUPP;
	bss_conf->cqm_rssi_thold = rssi_thold;
	bss_conf->cqm_rssi_hyst = rssi_hyst;
	bss_conf->cqm_rssi_low = 0;
	bss_conf->cqm_rssi_high = 0;
	ieee80211_mgd_set_cqm(sdata);
	/* tell the driver upon association, unless already associated */
	if (sdata->vif.cfg.assoc &&
	    sdata->vif.driver_flags & IEEE80211_VIF_SUPPORTS_CQM_RSSI)
		ieee80211_link_info_change_notify(sdata, &sdata->deflink,
						  BSS_CHANGED_CQM);
	return 0;
}

static int ieee80211_set_cqm_rssi_range_config(struct wiphy *wiphy,
					       struct net_device *dev,
					       s32 rssi_low, s32 rssi_high)
{
	struct ieee80211_sub_if_data *sdata = IEEE80211_DEV_TO_SUB_IF(dev);
	struct ieee80211_vif *vif = &sdata->vif;
	struct ieee80211_bss_conf *bss_conf = &vif->bss_conf;

	(void)wiphy;
	if (sdata->vif.driver_flags & IEEE80211_VIF_BEACON_FILTER)
		return -EOPNOTSUPP;
	bss_conf->cqm_rssi_low = rssi_low;
	bss_conf->cqm_rssi_high = rssi_high;
	bss_conf->cqm_rssi_thold = 0;
	bss_conf->cqm_rssi_hyst = 0;
	ieee80211_mgd_set_cqm(sdata);
	/* tell the driver upon association, unless already associated */
	if (sdata->vif.cfg.assoc &&
	    sdata->vif.driver_flags & IEEE80211_VIF_SUPPORTS_CQM_RSSI)
		ieee80211_link_info_change_notify(sdata, &sdata->deflink,
						  BSS_CHANGED_CQM);
	return 0;
}

static int ieee80211_set_power_mgmt(struct wiphy *wiphy,
				    struct net_device *dev, bool enabled,
				    int timeout)
{
	struct ieee80211_sub_if_data *sdata = IEEE80211_DEV_TO_SUB_IF(dev);
	struct ieee80211_local *local = wiphy_priv(wiphy);

	if (sdata->vif.type != NL80211_IFTYPE_STATION)
		return -EOPNOTSUPP;
	if (!ieee80211_hw_check(&local->hw, SUPPORTS_PS) && enabled)
		return -EOPNOTSUPP;
	if (enabled == sdata->u.mgd.powersave &&
	    timeout == local->dynamic_ps_forced_timeout)
		return 0;
	sdata->u.mgd.powersave = enabled;
	local->dynamic_ps_forced_timeout = timeout;
	ieee80211_recalc_ps(local);
	/* drivers with power save offload (mlme.c) */
	ieee80211_recalc_ps_vif(sdata);
	return 0;
}

/* ---- radio parameters ---- */

static int ieee80211_set_wiphy_params(struct wiphy *wiphy, int radio_idx,
				      u32 changed)
{
	struct ieee80211_local *local = wiphy_priv(wiphy);
	int err;

	if (changed & WIPHY_PARAM_FRAG_THRESHOLD) {
		err = drv_set_frag_threshold(local, radio_idx,
					     wiphy->frag_threshold);
		if (err)
			return err;
		/* the fast path does not fragment (tx.c) */
		ieee80211_check_fast_xmit_all(local);
	}
	if (changed & WIPHY_PARAM_COVERAGE_CLASS) {
		err = drv_set_coverage_class(local, radio_idx,
					     wiphy->coverage_class);
		if (err)
			return err;
	}
	if (changed & WIPHY_PARAM_RTS_THRESHOLD) {
		err = drv_set_rts_threshold(local, radio_idx,
					    wiphy->rts_threshold);
		if (err)
			return err;
	}
	if (changed & WIPHY_PARAM_RETRY_SHORT) {
		if (wiphy->retry_short > IEEE80211_MAX_TX_RETRY)
			return -EINVAL;
		local->hw.conf.short_frame_max_tx_count = wiphy->retry_short;
	}
	if (changed & WIPHY_PARAM_RETRY_LONG) {
		if (wiphy->retry_long > IEEE80211_MAX_TX_RETRY)
			return -EINVAL;
		local->hw.conf.long_frame_max_tx_count = wiphy->retry_long;
	}
	if (changed & (WIPHY_PARAM_RETRY_SHORT | WIPHY_PARAM_RETRY_LONG))
		ieee80211_hw_config(local, IEEE80211_CONF_CHANGE_RETRY_LIMITS);
	return 0;
}

static int ieee80211_set_tx_power(struct wiphy *wiphy,
				  struct wireless_dev *wdev, int radio_idx,
				  enum nl80211_tx_power_setting type, int mbm)
{
	struct ieee80211_local *local = wiphy_priv(wiphy);
	struct ieee80211_sub_if_data *sdata;
	int old_power = local->user_power_level;
	int user_power_level;

	(void)radio_idx;
	switch (type) {
	case NL80211_TX_POWER_AUTOMATIC:
		user_power_level = IEEE80211_UNSET_POWER_LEVEL;
		break;
	case NL80211_TX_POWER_LIMITED:
	case NL80211_TX_POWER_FIXED:
		if (mbm < 0 || (mbm % 100))
			return -EOPNOTSUPP;
		user_power_level = MBM_TO_DBM(mbm);
		break;
	default:
		return -EINVAL;
	}
	if (wdev) {
		sdata = IEEE80211_WDEV_TO_SUB_IF(wdev);
		sdata->user_txpower_level = user_power_level;
		sdata->deflink.user_power_level = user_power_level;
		ieee80211_recalc_txpower(&sdata->deflink, true);
		return 0;
	}
	local->user_power_level = user_power_level;
	list_for_each_entry(sdata, &local->interfaces, list) {
		sdata->deflink.user_power_level = user_power_level;
		if (ieee80211_sdata_running(sdata))
			ieee80211_recalc_txpower(&sdata->deflink, true);
	}
	/* config()-style drivers: the radio's power level */
	if (local->emulate_chanctx && old_power != local->user_power_level)
		ieee80211_hw_config_channel(local);
	return 0;
}

static int ieee80211_get_tx_power(struct wiphy *wiphy,
				  struct wireless_dev *wdev, int radio_idx,
				  unsigned int link_id, int *dbm)
{
	struct ieee80211_local *local = wiphy_priv(wiphy);
	struct ieee80211_sub_if_data *sdata;

	(void)radio_idx;
	if (!wdev)
		return -EINVAL;
	sdata = IEEE80211_WDEV_TO_SUB_IF(wdev);
	if (local->ops->get_txpower &&
	    (sdata->flags & IEEE80211_SDATA_IN_DRIVER))
		return drv_get_txpower(local, sdata, link_id, dbm);
	if (local->emulate_chanctx) {
		/* config()-style drivers: the radio's level */
		*dbm = local->hw.conf.power_level;
	} else {
		if (!rcu_access_pointer(sdata->vif.bss_conf.chanctx_conf))
			return -ENODATA;
		*dbm = sdata->vif.bss_conf.txpower;
	}
	/* INT_MIN indicates no power level was set yet */
	if (*dbm == INT_MIN)
		return -EINVAL;
	return 0;
}

static int ieee80211_cfg_get_channel(struct wiphy *wiphy,
				     struct wireless_dev *wdev,
				     unsigned int link_id,
				     struct cfg80211_chan_def *chandef)
{
	struct ieee80211_local *local = wiphy_priv(wiphy);
	struct ieee80211_sub_if_data *sdata = IEEE80211_WDEV_TO_SUB_IF(wdev);
	struct ieee80211_chanctx_conf *chanctx_conf;
	int ret = -ENODATA;

	(void)link_id;
	rcu_read_lock();
	chanctx_conf = rcu_dereference(sdata->vif.bss_conf.chanctx_conf);
	if (chanctx_conf) {
		/* (an AP VLAN: the AP's channel) */
		*chandef = sdata->vif.bss_conf.chanreq.oper;
		ret = 0;
	} else if (local->open_count > 0 &&
		   local->open_count == local->virt_monitors &&
		   sdata->vif.type == NL80211_IFTYPE_MONITOR) {
		*chandef = local->monitor_chanreq.oper;
		ret = chandef->chan ? 0 : -ENODATA;
	}
	rcu_read_unlock();
	return ret;
}

static int ieee80211_set_monitor_channel(struct wiphy *wiphy,
					 struct net_device *dev,
					 struct cfg80211_chan_def *chandef)
{
	struct ieee80211_local *local = wiphy_priv(wiphy);
	struct ieee80211_sub_if_data *sdata;
	struct ieee80211_chan_req chanreq;
	int ret;

	lockdep_assert_wiphy(wiphy);
	ieee80211_chanreq_from_chandef(&chanreq, chandef);
	sdata = dev ? IEEE80211_DEV_TO_SUB_IF(dev) : NULL;
	if (!ieee80211_hw_check(&local->hw, NO_VIRTUAL_MONITOR)) {
		/* the channel of the radio's own monitor */
		if (cfg80211_chandef_identical(&local->monitor_chanreq.oper,
					       &chanreq.oper))
			return 0;
		sdata = rcu_dereference_protected(local->monitor_sdata, 1);
		if (!sdata)
			goto done;
	} else if (!sdata) {
		return -EINVAL;
	}
	if (rcu_access_pointer(sdata->deflink.conf->chanctx_conf) &&
	    cfg80211_chandef_identical(&sdata->vif.bss_conf.chanreq.oper,
				       &chanreq.oper))
		return 0;
	ieee80211_link_release_channel(&sdata->deflink);
	ret = ieee80211_link_use_channel(&sdata->deflink, &chanreq,
					 IEEE80211_CHANCTX_SHARED);
	if (ret)
		return ret;
done:
	local->monitor_chanreq = chanreq;
	return 0;
}

static int ieee80211_set_antenna(struct wiphy *wiphy, int radio_idx,
				 u32 tx_ant, u32 rx_ant)
{
	struct ieee80211_local *local = wiphy_priv(wiphy);
	int ret;

	if (local->started)
		return -EOPNOTSUPP;
	ret = drv_set_antenna(local, radio_idx, tx_ant, rx_ant);
	if (ret)
		return ret;
	local->rx_chains = (u8)hweight8((u8)rx_ant);
	return 0;
}

static int ieee80211_get_antenna(struct wiphy *wiphy, int radio_idx,
				 u32 *tx_ant, u32 *rx_ant)
{
	return drv_get_antenna(wiphy_priv(wiphy), radio_idx, tx_ant, rx_ant);
}

static void ieee80211_rfkill_poll(struct wiphy *wiphy)
{
	drv_rfkill_poll(wiphy_priv(wiphy));
}

static int ieee80211_set_bitrate_mask(struct wiphy *wiphy,
				      struct net_device *dev,
				      unsigned int link_id, const u8 *addr,
				      const struct cfg80211_bitrate_mask *mask)
{
	struct ieee80211_sub_if_data *sdata = IEEE80211_DEV_TO_SUB_IF(dev);
	struct ieee80211_local *local = wiphy_priv(wiphy);
	int i, ret;

	(void)link_id;
	(void)addr;
	if (!ieee80211_sdata_running(sdata))
		return -ENETDOWN;
	if (local->ops->set_bitrate_mask) {
		ret = drv_set_bitrate_mask(local, sdata, mask);
		if (ret)
			return ret;
	}
	for (i = 0; i < NUM_NL80211_BANDS; i++) {
		struct ieee80211_supported_band *sband = wiphy->bands[i];
		int j;

		sdata->rc_rateidx_mask[i] = mask->control[i].legacy;
		memcpy(sdata->rc_rateidx_mcs_mask[i], mask->control[i].ht_mcs,
		       sizeof(mask->control[i].ht_mcs));
		sdata->rc_has_mcs_mask[i] = false;
		if (!sband)
			continue;
		for (j = 0; j < IEEE80211_HT_MCS_MASK_LEN; j++) {
			if (sdata->rc_rateidx_mcs_mask[i][j] != 0xff) {
				sdata->rc_has_mcs_mask[i] = true;
				break;
			}
		}
	}
	return 0;
}

static int ieee80211_dump_survey(struct wiphy *wiphy, struct net_device *dev,
				 int idx, struct survey_info *survey)
{
	(void)dev;
	return drv_get_survey(wiphy_priv(wiphy), idx, survey);
}

static int ieee80211_set_qos_map(struct wiphy *wiphy, struct net_device *dev,
				 struct cfg80211_qos_map *qos_map)
{
	struct ieee80211_sub_if_data *sdata = IEEE80211_DEV_TO_SUB_IF(dev);
	struct mac80211_qos_map *new_qos_map, *old_qos_map;

	(void)wiphy;
	if (qos_map) {
		new_qos_map = kzalloc(sizeof(*new_qos_map), GFP_KERNEL);
		if (!new_qos_map)
			return -ENOMEM;
		memcpy(&new_qos_map->qos_map, qos_map, sizeof(*qos_map));
	} else {
		/* A NULL qos_map was passed to disable QoS mapping */
		new_qos_map = NULL;
	}
	old_qos_map = rcu_dereference_protected(sdata->qos_map, 1);
	rcu_assign_pointer(sdata->qos_map, new_qos_map);
	if (old_qos_map)
		kfree_rcu(old_qos_map, rcu_head);
	return 0;
}

static int ieee80211_set_noack_map(struct wiphy *wiphy, struct net_device *dev,
				   u16 noack_map)
{
	struct ieee80211_sub_if_data *sdata = IEEE80211_DEV_TO_SUB_IF(dev);

	(void)wiphy;
	sdata->noack_map = noack_map;
	ieee80211_check_fast_xmit_iface(sdata);
	return 0;
}

#ifdef CONFIG_NL80211_TESTMODE
static int ieee80211_testmode_cmd(struct wiphy *wiphy,
				  struct wireless_dev *wdev,
				  void *data, int len)
{
	struct ieee80211_local *local = wiphy_priv(wiphy);
	struct ieee80211_vif *vif = NULL;

	if (!local->ops->testmode_cmd)
		return -EOPNOTSUPP;
	if (wdev) {
		struct ieee80211_sub_if_data *sdata;

		sdata = IEEE80211_WDEV_TO_SUB_IF(wdev);
		if (sdata->flags & IEEE80211_SDATA_IN_DRIVER)
			vif = &sdata->vif;
	}
	return local->ops->testmode_cmd(&local->hw, vif, data, len);
}
#endif

/* ---- suspend/resume (minimal: the radio stops; a resume is a restart) ---- */

static int ieee80211_suspend(struct wiphy *wiphy, struct cfg80211_wowlan *wow)
{
	struct ieee80211_local *local = wiphy_priv(wiphy);
	struct ieee80211_sub_if_data *sdata;

	(void)wow;
	lockdep_assert_wiphy(wiphy);
	if (!local->open_count)
		goto suspend;
	local->quiescing = true;
	ieee80211_stop_queues_by_reason(&local->hw, IEEE80211_MAX_QUEUE_MAP,
					IEEE80211_QUEUE_STOP_REASON_SUSPEND,
					false);
	ieee80211_scan_cancel(local);
	ieee80211_roc_purge(local, NULL);
	list_for_each_entry(sdata, &local->interfaces, list) {
		if (!ieee80211_sdata_running(sdata))
			continue;
		if (sdata->vif.type == NL80211_IFTYPE_STATION)
			ieee80211_sta_connection_lost(sdata,
						      WLAN_REASON_DEAUTH_LEAVING,
						      true);
		ieee80211_link_release_channel(&sdata->deflink);
		if (sdata->flags & IEEE80211_SDATA_IN_DRIVER)
			drv_remove_interface(local, sdata);
	}
	ieee80211_del_virtual_monitor(local);
	local->quiescing = false;
	if (local->started)
		ieee80211_stop_device(local, true);
suspend:
	local->suspended = true;
	return 0;
}

static int ieee80211_resume(struct wiphy *wiphy)
{
	struct ieee80211_local *local = wiphy_priv(wiphy);
	int ret;

	lockdep_assert_wiphy(wiphy);
	local->resuming = true;
	local->suspended = false;
	local->in_reconfig = true;
	ret = ieee80211_reconfig(local);
	local->resuming = false;
	return ret;
}

void ieee80211_cfg_init_wiphy(struct ieee80211_local *local)
{
	/* the probe request elements we add to every scan */
	struct ieee80211_supported_band *sband;
	int i, len = 0;

	for (i = 0; i < NUM_NL80211_BANDS; i++) {
		sband = local->hw.wiphy->bands[i];
		if (!sband)
			continue;
		len += 2 + 8 + 2 + sband->n_bitrates; /* rates */
		len += 3; /* DS params */
		len += 2 + sizeof(struct ieee80211_ht_cap);
		len += 2 + sizeof(struct ieee80211_vht_cap);
		len += 2 + 1 + 255; /* HE, EHT, 6 GHz (upper bounds) */
		len += 2 + 1 + 255;
		len += 5;
	}
	local->scan_ies_len = len;
}

const struct cfg80211_ops n80211_config_ops = {
	.add_virtual_intf = ieee80211_add_iface,
	.del_virtual_intf = ieee80211_del_iface,
	.change_virtual_intf = ieee80211_change_iface,
	.add_key = ieee80211_add_key,
	.del_key = ieee80211_del_key,
	.get_key = ieee80211_get_key,
	.set_default_key = ieee80211_config_default_key,
	.set_default_mgmt_key = ieee80211_config_default_mgmt_key,
	.set_default_beacon_key = ieee80211_config_default_beacon_key,
	.get_station = ieee80211_get_station,
	.dump_station = ieee80211_dump_station,
	.change_station = ieee80211_change_station,
	.add_station = ieee80211_ap_add_station,
	.del_station = ieee80211_ap_del_station,
	.start_ap = ieee80211_ap_start,
	.change_beacon = ieee80211_ap_change_beacon,
	.stop_ap = ieee80211_ap_stop,
	.change_bss = ieee80211_ap_change_bss,
	.set_txq_params = ieee80211_ap_set_txq_params,
	.probe_peer = ieee80211_ap_probe_client,
	.set_mcast_rate = ieee80211_ap_set_mcast_rate,
	.scan = ieee80211_scan,
	.abort_scan = ieee80211_abort_scan,
	.sched_scan_start = ieee80211_sched_scan_start,
	.sched_scan_stop = ieee80211_sched_scan_stop,
	.auth = ieee80211_auth,
	.assoc = ieee80211_assoc,
	.deauth = ieee80211_deauth,
	.disassoc = ieee80211_disassoc,
	.set_wiphy_params = ieee80211_set_wiphy_params,
	.set_tx_power = ieee80211_set_tx_power,
	.get_tx_power = ieee80211_get_tx_power,
	.rfkill_poll = ieee80211_rfkill_poll,
#ifdef CONFIG_NL80211_TESTMODE
	.testmode_cmd = ieee80211_testmode_cmd,
#endif
	.set_power_mgmt = ieee80211_set_power_mgmt,
	.set_bitrate_mask = ieee80211_set_bitrate_mask,
	.remain_on_channel = ieee80211_cfg_roc,
	.cancel_remain_on_channel = ieee80211_cancel_remain_on_channel,
	.mgmt_tx = ieee80211_cfg_mgmt_tx,
	.mgmt_tx_cancel_wait = ieee80211_mgmt_tx_cancel_wait,
	.set_cqm_rssi_config = ieee80211_set_cqm_rssi_config,
	.set_cqm_rssi_range_config = ieee80211_set_cqm_rssi_range_config,
	.update_mgmt_frame_registrations =
		ieee80211_update_mgmt_frame_registrations,
	.set_antenna = ieee80211_set_antenna,
	.get_antenna = ieee80211_get_antenna,
	.set_rekey_data = ieee80211_set_rekey_data,
	.get_channel = ieee80211_cfg_get_channel,
	.set_monitor_channel = ieee80211_set_monitor_channel,
	.dump_survey = ieee80211_dump_survey,
	.set_qos_map = ieee80211_set_qos_map,
	.set_noack_map = ieee80211_set_noack_map,
	.tx_control_port = ieee80211_tx_control_port_op,
	.suspend = ieee80211_suspend,
	.resume = ieee80211_resume,
};

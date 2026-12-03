/* LikeOS net80211 -- AP mode: the access point side of a SoftMAC radio,
 * driven by hostapd over nl80211.
 *
 *   START_AP / SET_BEACON / STOP_AP: the beacon template (head up to the
 *     TIM element, tail after it; the TIM is built per beacon from the
 *     power save state, ps.c), the probe response / FILS discovery /
 *     unsolicited probe response templates, the channel (a shared channel
 *     context), the SSID and the beacon interval and DTIM period the
 *     driver beacons with.
 *   NEW/SET/DEL_STATION: the stations hostapd authenticates and
 *     associates (state NONE -> AUTH -> ASSOC -> AUTHORIZED as its flags
 *     say; the station's capabilities from the association request).
 *   SET_BSS, SET_WIPHY (TX queue parameters), PROBE_CLIENT.
 *   AP VLANs (iface.c): net devices of their own for some stations of the
 *     AP (hostapd's dynamic VLANs; WDS: one 4-address station each).  A
 *     station moves between the AP and its VLANs (SET_STATION with
 *     NL80211_ATTR_STA_VLAN); the VLANs share the AP's channel, beacon,
 *     power save buffers and the driver's vif, and follow its carrier.
 *   The receive side: which frames an AP interface accepts, data from
 *     stations that are not associated (reported to hostapd, which
 *     deauthenticates them), frames between stations of the BSS (sent
 *     back out unless isolated).
 *   Authentication, association and their responses are hostapd's: the
 *     management frames reach it through its frame registrations and its
 *     answers go out through NL80211_CMD_FRAME (offchannel.c).
 * Beacons are pulled by the driver (ieee80211_beacon_get_tim/_template)
 * from any context; the templates are RCU objects replaced as a whole
 * under the wiphy lock.  Multi-link (MLD) AP operation is not offered
 * (the wiphy does not announce MLO); everything is link 0.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "ieee80211_i.h"

/* ===========================================================================
 * Templates
 * ======================================================================== */

static int n80211_tmpl_set(struct n80211_tmpl __rcu **slot, const u8 *data,
			   size_t len, u32 interval)
{
	struct n80211_tmpl *new = NULL, *old;

	if (data && len) {
		if (len > IEEE80211_MAX_DATA_LEN)
			return -EINVAL;
		new = kzalloc(sizeof(*new) + len, GFP_KERNEL);
		if (!new)
			return -ENOMEM;
		new->len = (int)len;
		new->interval = interval;
		memcpy(new->data, data, len);
	}
	old = rcu_dereference_protected(*slot, 1);
	rcu_assign_pointer(*slot, new);
	if (old)
		kfree_rcu(old, rcu_head);
	return 0;
}

void ieee80211_ap_free_templates(struct ieee80211_link_data *link)
{
	struct beacon_data *old;

	old = rcu_dereference_protected(link->ap.beacon, 1);
	RCU_INIT_POINTER(link->ap.beacon, NULL);
	if (old)
		kfree_rcu(old, rcu_head);
	n80211_tmpl_set(&link->ap.probe_resp, NULL, 0, 0);
	n80211_tmpl_set(&link->ap.fils_discovery, NULL, 0, 0);
	n80211_tmpl_set(&link->ap.unsol_bcast_probe_resp, NULL, 0, 0);
}

/* The beacon user space gave: a new head and/or tail (a missing part keeps
 * the old one), and the probe response template. */
static int n80211_ap_set_beacon(struct ieee80211_sub_if_data *sdata,
				struct ieee80211_link_data *link,
				struct cfg80211_beacon_data *params,
				u64 *changed)
{
	struct beacon_data *new, *old;
	const u8 *head, *tail;
	size_t head_len, tail_len;
	int err;

	lockdep_assert_wiphy(sdata->local->hw.wiphy);
	old = rcu_dereference_protected(link->ap.beacon, 1);
	if (!params->head && !old)
		return -EINVAL;
	if (params->head) {
		head = params->head;
		head_len = params->head_len;
	} else {
		head = old->head;
		head_len = (size_t)old->head_len;
	}
	if (params->tail || !old) {
		tail = params->tail;
		tail_len = params->tail ? params->tail_len : 0;
	} else {
		tail = old->tail;
		tail_len = (size_t)old->tail_len;
	}
	/* header + timestamp + interval + capability at least, a beacon */
	if (head_len < 24 + 12 || head_len + tail_len > IEEE80211_MAX_DATA_LEN)
		return -EINVAL;
	if (!ieee80211_is_beacon(((const struct ieee80211_hdr *)head)->frame_control))
		return -EINVAL;

	new = kzalloc(sizeof(*new) + head_len + tail_len, GFP_KERNEL);
	if (!new)
		return -ENOMEM;
	new->head = (u8 *)(new + 1);
	new->tail = new->head + head_len;
	new->head_len = (int)head_len;
	new->tail_len = (int)tail_len;
	memcpy(new->head, head, head_len);
	if (tail_len)
		memcpy(new->tail, tail, tail_len);

	if (params->probe_resp && params->probe_resp_len) {
		err = n80211_tmpl_set(&link->ap.probe_resp, params->probe_resp,
				      params->probe_resp_len, 0);
		if (err) {
			kfree(new);
			return err;
		}
		*changed |= BSS_CHANGED_AP_PROBE_RESP;
	}
	link->conf->ftm_responder = params->ftm_responder == 1;

	rcu_assign_pointer(link->ap.beacon, new);
	if (old)
		kfree_rcu(old, rcu_head);
	*changed |= BSS_CHANGED_BEACON;
	return 0;
}

static int n80211_ap_set_extra_tmpls(struct ieee80211_link_data *link,
				     struct cfg80211_fils_discovery *fils,
				     struct cfg80211_unsol_bcast_probe_resp *unsol,
				     u64 *changed)
{
	int err;

	if (fils && (fils->update || fils->tmpl_len)) {
		err = n80211_tmpl_set(&link->ap.fils_discovery, fils->tmpl,
				      fils->tmpl_len, fils->max_interval);
		if (err)
			return err;
		link->conf->fils_discovery.min_interval = fils->min_interval;
		link->conf->fils_discovery.max_interval = fils->max_interval;
		*changed |= BSS_CHANGED_FILS_DISCOVERY;
	}
	if (unsol && (unsol->update || unsol->tmpl_len)) {
		err = n80211_tmpl_set(&link->ap.unsol_bcast_probe_resp,
				      unsol->tmpl, unsol->tmpl_len,
				      unsol->interval);
		if (err)
			return err;
		link->conf->unsol_bcast_probe_resp_interval = unsol->interval;
		*changed |= BSS_CHANGED_UNSOL_BCAST_PROBE_RESP;
	}
	return 0;
}

/* ===========================================================================
 * START_AP, SET_BEACON, STOP_AP
 * ======================================================================== */

int ieee80211_ap_start(struct wiphy *wiphy, struct net_device *dev,
		       struct cfg80211_ap_settings *params)
{
	struct ieee80211_sub_if_data *sdata = IEEE80211_DEV_TO_SUB_IF(dev);
	struct ieee80211_local *local = sdata->local;
	struct ieee80211_link_data *link = &sdata->deflink;
	struct ieee80211_bss_conf *conf = link->conf;
	struct ieee80211_chan_req chanreq;
	u64 changed = BSS_CHANGED_BEACON_INT | BSS_CHANGED_BEACON_ENABLED |
		      BSS_CHANGED_BEACON | BSS_CHANGED_P2P_PS |
		      BSS_CHANGED_TXPOWER | BSS_CHANGED_TWT |
		      BSS_CHANGED_HE_OBSS_PD | BSS_CHANGED_HE_BSS_COLOR;
	int err;

	lockdep_assert_wiphy(wiphy);
	if (!n80211_is_ap(sdata))
		return -EOPNOTSUPP;
	if (params->beacon.link_id)
		return -EOPNOTSUPP; /* no MLD AP */
	if (!ieee80211_sdata_running(sdata))
		return -ENETDOWN;
	if (rcu_access_pointer(link->ap.beacon))
		return -EALREADY;
	if (!params->ssid || !params->ssid_len ||
	    params->ssid_len > IEEE80211_MAX_SSID_LEN)
		return -EINVAL;
	if (params->beacon_interval <= 0 || params->beacon_interval > 0xffff ||
	    params->dtim_period <= 0 || params->dtim_period > 255)
		return -EINVAL;

	sdata->control_port_protocol = params->crypto.control_port_ethertype;
	sdata->control_port_no_encrypt = params->crypto.control_port_no_encrypt;
	sdata->control_port_over_nl80211 =
		params->crypto.control_port_over_nl80211;
	sdata->control_port_no_preauth = params->crypto.control_port_no_preauth;

	ieee80211_chanreq_from_chandef(&chanreq, &params->chandef);
	err = ieee80211_link_use_channel(link, &chanreq,
					 IEEE80211_CHANCTX_SHARED);
	if (err)
		return err;
	ieee80211_link_copy_chanctx_to_vlans(link, false);

	conf->beacon_int = (u16)params->beacon_interval;
	conf->dtim_period = (u8)params->dtim_period;
	conf->enable_beacon = true;
	conf->allow_p2p_go_ps = sdata->vif.p2p;
	conf->twt_responder = params->twt_responder;
	conf->he_obss_pd = params->he_obss_pd;
	conf->he_bss_color = params->beacon.he_bss_color;
	conf->he_support = params->he_cap != NULL;
	conf->eht_support = params->eht_cap != NULL;
	conf->ht_ldpc = params->ht_cap &&
			(le16_to_cpu(params->ht_cap->cap_info) &
			 IEEE80211_HT_CAP_LDPC_CODING);
	conf->vht_ldpc = params->vht_cap &&
			 (le32_to_cpu(params->vht_cap->vht_cap_info) &
			  IEEE80211_VHT_CAP_RXLDPC);
	conf->hidden_ssid = params->hidden_ssid != NL80211_HIDDEN_SSID_NOT_IN_USE;
	conf->bssid = sdata->vif.addr;
	memcpy(sdata->vif.cfg.ssid, params->ssid, params->ssid_len);
	sdata->vif.cfg.ssid_len = params->ssid_len;
	sdata->u.ap.ps.dtim_count = 0;
	sdata->u.ap.ps.dtim_bc_mc = false;

	err = n80211_ap_set_beacon(sdata, link, &params->beacon, &changed);
	if (err)
		goto fail;
	err = n80211_ap_set_extra_tmpls(link, &params->fils_discovery,
					&params->unsol_bcast_probe_resp,
					&changed);
	if (err)
		goto fail;
	/* WMM defaults until hostapd sets its parameters (SET_WIPHY) */
	ieee80211_set_wmm_default(link, false, true);

	err = drv_start_ap(local, sdata, conf);
	if (err)
		goto fail;
	sdata->u.ap.active = true;
	ieee80211_recalc_txpower(link, false);
	ieee80211_link_info_change_notify(sdata, link, changed);
	ieee80211_vif_cfg_change_notify(sdata, BSS_CHANGED_SSID);
	/* hostapd shares one channel with any client interface */
	ieee80211_recalc_ps(local);
	{
		struct ieee80211_sub_if_data *vlan;

		list_for_each_entry(vlan, &sdata->u.ap.vlans, u.vlan.list)
			if (vlan->dev)
				netif_carrier_on(vlan->dev);
	}
	netif_carrier_on(dev);
	netif_dormant_off(dev);
	sdata_info(sdata, "AP started (SSID length %zu, beacon interval %d TU, DTIM %d)\n",
		   params->ssid_len, params->beacon_interval,
		   params->dtim_period);
	return 0;

fail:
	conf->enable_beacon = false;
	sdata->vif.cfg.ssid_len = 0;
	ieee80211_ap_free_templates(link);
	ieee80211_link_copy_chanctx_to_vlans(link, true);
	ieee80211_link_release_channel(link);
	return err;
}

int ieee80211_ap_change_beacon(struct wiphy *wiphy, struct net_device *dev,
			       struct cfg80211_ap_update *params)
{
	struct ieee80211_sub_if_data *sdata = IEEE80211_DEV_TO_SUB_IF(dev);
	struct ieee80211_link_data *link = &sdata->deflink;
	u64 changed = 0;
	int err;

	lockdep_assert_wiphy(wiphy);
	if (!n80211_is_ap(sdata) || params->beacon.link_id)
		return -EOPNOTSUPP;
	if (!rcu_access_pointer(link->ap.beacon))
		return -ENOENT;
	err = n80211_ap_set_beacon(sdata, link, &params->beacon, &changed);
	if (err)
		return err;
	err = n80211_ap_set_extra_tmpls(link, &params->fils_discovery,
					&params->unsol_bcast_probe_resp,
					&changed);
	if (err)
		return err;
	if (params->beacon.he_bss_color_valid &&
	    params->beacon.he_bss_color.enabled !=
		    link->conf->he_bss_color.enabled) {
		link->conf->he_bss_color.enabled =
			params->beacon.he_bss_color.enabled;
		changed |= BSS_CHANGED_HE_BSS_COLOR;
	}
	ieee80211_link_info_change_notify(sdata, link, changed);
	return 0;
}

/* Beaconing ends: the stations go (hostapd removed them already when it
 * stops in order), the keys, the held frames and the channel. */
static void n80211_ap_teardown(struct ieee80211_sub_if_data *sdata)
{
	struct ieee80211_local *local = sdata->local;
	struct ieee80211_link_data *link = &sdata->deflink;

	lockdep_assert_wiphy(local->hw.wiphy);
	sdata->u.ap.active = false;
	ieee80211_ap_free_templates(link);
	link->conf->enable_beacon = false;
	sdata->vif.cfg.ssid_len = 0;
	/* carrier off for this interface and its VLANs */
	{
		struct ieee80211_sub_if_data *vlan;

		list_for_each_entry(vlan, &sdata->u.ap.vlans, u.vlan.list)
			if (vlan->dev)
				netif_carrier_off(vlan->dev);
	}
	if (sdata->dev)
		netif_carrier_off(sdata->dev);
	__sta_info_flush(sdata, true, -1, NULL);
	ieee80211_free_keys(sdata, true);
	if (sdata->flags & IEEE80211_SDATA_IN_DRIVER) {
		ieee80211_link_info_change_notify(sdata, link,
						  BSS_CHANGED_BEACON_ENABLED);
		drv_stop_ap(local, sdata, link->conf);
	}
	ieee80211_ps_purge_ps_data(local, &sdata->u.ap.ps);
	if (rcu_access_pointer(link->conf->chanctx_conf))
		ieee80211_link_copy_chanctx_to_vlans(link, true);
	ieee80211_link_release_channel(link);
	ieee80211_recalc_ps(local);
}

int ieee80211_ap_stop(struct wiphy *wiphy, struct net_device *dev,
		      unsigned int link_id)
{
	struct ieee80211_sub_if_data *sdata = IEEE80211_DEV_TO_SUB_IF(dev);

	lockdep_assert_wiphy(wiphy);
	if (!n80211_is_ap(sdata) || link_id)
		return -EOPNOTSUPP;
	if (!rcu_access_pointer(sdata->deflink.ap.beacon))
		return -ENOENT;
	n80211_ap_teardown(sdata);
	sdata_info(sdata, "AP stopped\n");
	return 0;
}

/* the interface goes down while it beacons */
void ieee80211_ap_stop_iface(struct ieee80211_sub_if_data *sdata)
{
	if (n80211_is_ap(sdata) && rcu_access_pointer(sdata->deflink.ap.beacon))
		n80211_ap_teardown(sdata);
}

void ieee80211_ap_setup_sdata(struct ieee80211_sub_if_data *sdata)
{
	INIT_LIST_HEAD(&sdata->u.ap.vlans);
	ieee80211_ps_init_ps_data(&sdata->u.ap.ps);
	atomic_set(&sdata->u.ap.num_mcast_sta, 0);
	sdata->u.ap.isolate = false;
	sdata->u.ap.active = false;
	sdata->vif.bss_conf.bssid = sdata->vif.addr;
}

/* ===========================================================================
 * Stations
 * ======================================================================== */

static struct ieee80211_supported_band *
n80211_ap_sband(struct ieee80211_sub_if_data *sdata)
{
	struct ieee80211_channel *chan;

	rcu_read_lock();
	chan = n80211_link_channel(&sdata->deflink);
	rcu_read_unlock();
	if (!chan)
		return NULL;
	return sdata->local->hw.wiphy->bands[chan->band];
}

/* rates as user space lists them (500 kbit/s units, basic bit) -> the
 * band's bitmap */
static u32 n80211_rates_to_mask(struct ieee80211_supported_band *sband,
				const u8 *rates, int n)
{
	u32 mask = 0;

	for (int i = 0; i < n; i++) {
		int rate = (rates[i] & 0x7f) * 5;

		for (int j = 0; j < sband->n_bitrates && j < 32; j++)
			if (sband->bitrates[j].bitrate == rate)
				mask |= BIT(j);
	}
	return mask;
}

/* What NEW/SET_STATION says about the station besides its state. */
static int n80211_ap_sta_apply_caps(struct ieee80211_sub_if_data *sdata,
				    struct sta_info *sta,
				    struct station_parameters *params)
{
	struct ieee80211_local *local = sdata->local;
	struct link_station_parameters *lp = &params->link_sta_params;
	u32 mask = params->sta_flags_mask, set = params->sta_flags_set;
	struct ieee80211_supported_band *sband;

	if (mask & BIT(NL80211_STA_FLAG_WME))
		sta->sta.wme = (set & BIT(NL80211_STA_FLAG_WME)) &&
			       local->hw.queues >= IEEE80211_NUM_ACS;
	if (mask & BIT(NL80211_STA_FLAG_MFP)) {
		sta->sta.mfp = !!(set & BIT(NL80211_STA_FLAG_MFP));
		if (sta->sta.mfp)
			set_sta_flag(sta, WLAN_STA_MFP);
		else
			clear_sta_flag(sta, WLAN_STA_MFP);
	}
	if (mask & BIT(NL80211_STA_FLAG_SHORT_PREAMBLE)) {
		if (set & BIT(NL80211_STA_FLAG_SHORT_PREAMBLE))
			set_sta_flag(sta, WLAN_STA_SHORT_PREAMBLE);
		else
			clear_sta_flag(sta, WLAN_STA_SHORT_PREAMBLE);
	}
	if (params->aid) {
		if (params->aid > IEEE80211_MAX_AID)
			return -EINVAL;
		sta->sta.aid = params->aid;
	}
	if (params->listen_interval >= 0)
		sta->listen_interval = (u16)params->listen_interval;
	if (params->sta_modify_mask & STATION_PARAM_APPLY_UAPSD) {
		sta->sta.uapsd_queues = params->uapsd_queues &
					IEEE80211_WMM_IE_STA_QOSINFO_AC_MASK;
		sta->sta.max_sp = params->max_sp &
				  IEEE80211_WMM_IE_STA_QOSINFO_SP_MASK;
		if (sta->sta.uapsd_queues)
			set_sta_flag(sta, WLAN_STA_UAPSD);
		else
			clear_sta_flag(sta, WLAN_STA_UAPSD);
	}
	if (params->airtime_weight)
		sta->airtime_weight = params->airtime_weight;

	sband = n80211_ap_sband(sdata);
	if (!sband)
		return 0;
	if (lp->supported_rates && lp->supported_rates_len) {
		u32 rates = n80211_rates_to_mask(sband, lp->supported_rates,
						 lp->supported_rates_len);

		if (rates)
			sta->sta.deflink.supp_rates[sband->band] = rates;
	}
	if (lp->ht_capa)
		ieee80211_ht_cap_ie_to_sta_ht_cap(sdata, sband, lp->ht_capa,
						  &sta->deflink);
	if (lp->vht_capa)
		ieee80211_vht_cap_ie_to_sta_vht_cap(sdata, sband, lp->vht_capa,
						    &sta->deflink);
	if (lp->he_capa && lp->he_capa_len)
		ieee80211_he_cap_ie_to_sta_he_cap(sdata, sband,
						  (const u8 *)lp->he_capa,
						  lp->he_capa_len,
						  lp->he_6ghz_capa,
						  &sta->deflink);
	if (lp->he_capa && lp->he_capa_len && lp->eht_capa &&
	    lp->eht_capa_len)
		ieee80211_eht_cap_ie_to_sta_eht_cap(sdata, sband,
						    (const u8 *)lp->he_capa,
						    lp->he_capa_len,
						    (const u8 *)lp->eht_capa,
						    lp->eht_capa_len,
						    &sta->deflink);
	ieee80211_sta_init_bandwidth(&sta->deflink,
				     &sdata->deflink.conf->chanreq.oper);
	ieee80211_sta_init_nss(&sta->deflink);
	return 0;
}

/* The station state hostapd's flags ask for: first down (flags cleared),
 * then up one step at a time (the driver sees every transition). */
static int n80211_ap_sta_apply_state(struct sta_info *sta, u32 mask, u32 set)
{
	enum ieee80211_sta_state want = sta->sta_state;
	int err = 0;

	if (mask & BIT(NL80211_STA_FLAG_AUTHORIZED) &&
	    !(set & BIT(NL80211_STA_FLAG_AUTHORIZED)) &&
	    want > IEEE80211_STA_ASSOC)
		want = IEEE80211_STA_ASSOC;
	if (mask & BIT(NL80211_STA_FLAG_ASSOCIATED) &&
	    !(set & BIT(NL80211_STA_FLAG_ASSOCIATED)) &&
	    want > IEEE80211_STA_AUTH)
		want = IEEE80211_STA_AUTH;
	if (mask & BIT(NL80211_STA_FLAG_AUTHENTICATED) &&
	    !(set & BIT(NL80211_STA_FLAG_AUTHENTICATED)) &&
	    want > IEEE80211_STA_NONE)
		want = IEEE80211_STA_NONE;
	if (set & mask & BIT(NL80211_STA_FLAG_AUTHENTICATED) &&
	    want < IEEE80211_STA_AUTH)
		want = IEEE80211_STA_AUTH;
	if (set & mask & BIT(NL80211_STA_FLAG_ASSOCIATED) &&
	    want < IEEE80211_STA_ASSOC)
		want = IEEE80211_STA_ASSOC;
	if (set & mask & BIT(NL80211_STA_FLAG_AUTHORIZED)) {
		/* only an associated station can be authorized */
		if (want < IEEE80211_STA_ASSOC)
			return -EINVAL;
		want = IEEE80211_STA_AUTHORIZED;
	}
	while (!err && sta->sta_state > want)
		err = sta_info_move_state(sta, sta->sta_state - 1);
	while (!err && sta->sta_state < want)
		err = sta_info_move_state(sta, sta->sta_state + 1);
	return err;
}

/* the station just became associated: rate control from its rates */
static void n80211_ap_sta_assoc_done(struct sta_info *sta)
{
	struct ieee80211_local *local = sta->local;

	if (!ieee80211_hw_check(&local->hw, HAS_RATE_CONTROL))
		rate_control_rate_init(&sta->deflink);
}

int ieee80211_ap_add_station(struct wiphy *wiphy, struct wireless_dev *wdev,
			     const u8 *mac, struct station_parameters *params)
{
	struct ieee80211_sub_if_data *sdata = IEEE80211_WDEV_TO_SUB_IF(wdev);
	struct sta_info *sta;
	int err;

	lockdep_assert_wiphy(wiphy);
	if (params->vlan) {
		/* the station starts out on that AP VLAN (or AP) */
		sdata = IEEE80211_DEV_TO_SUB_IF(params->vlan);
		if (sdata->vif.type != NL80211_IFTYPE_AP_VLAN &&
		    sdata->vif.type != NL80211_IFTYPE_AP)
			return -EINVAL;
	}
	if (!n80211_is_ap_or_vlan(sdata))
		return -EOPNOTSUPP;
	if (params->sta_flags_set & BIT(NL80211_STA_FLAG_TDLS_PEER))
		return -EOPNOTSUPP;
	if (!is_valid_ether_addr(mac) || ether_addr_equal(mac, sdata->vif.addr))
		return -EINVAL;
	if (!ieee80211_sdata_running(sdata))
		return -ENETDOWN;

	sta = sta_info_alloc(sdata, mac, GFP_KERNEL);
	if (!sta)
		return -ENOMEM;
	err = n80211_ap_sta_apply_caps(sdata, sta, params);
	if (err) {
		sta_info_free(sdata->local, sta);
		return err;
	}
	err = sta_info_insert(sta); /* frees it on failure */
	if (err)
		return err;
	err = n80211_ap_sta_apply_state(sta, params->sta_flags_mask,
					params->sta_flags_set);
	if (err) {
		sta_info_destroy_addr(sdata, mac);
		return err;
	}
	if (sta->sta_state >= IEEE80211_STA_ASSOC)
		n80211_ap_sta_assoc_done(sta);
	return 0;
}

int ieee80211_ap_change_station(struct ieee80211_sub_if_data *sdata,
				struct sta_info *sta,
				struct station_parameters *params)
{
	bool was_assoc = sta->sta_state >= IEEE80211_STA_ASSOC;
	struct ieee80211_local *local = sdata->local;
	int err;

	lockdep_assert_wiphy(local->hw.wiphy);
	if (params->vlan && params->vlan != sta->sdata->dev) {
		struct ieee80211_sub_if_data *vlansdata =
			IEEE80211_DEV_TO_SUB_IF(params->vlan);

		/* a WDS VLAN takes the station as its one 4-address peer */
		if (params->vlan->ieee80211_ptr->use_4addr) {
			err = ieee80211_set_sta_4addr(local, vlansdata, sta);
			if (err)
				return err;
		}
		if (sta->sdata->vif.type == NL80211_IFTYPE_AP_VLAN &&
		    rcu_access_pointer(sta->sdata->u.vlan.sta))
			RCU_INIT_POINTER(sta->sdata->u.vlan.sta, NULL);
		if (test_sta_flag(sta, WLAN_STA_AUTHORIZED))
			ieee80211_vif_dec_num_mcast(sta->sdata);
		sta->sdata = vlansdata;
		ieee80211_check_fast_rx(sta);
		ieee80211_check_fast_xmit(sta);
		if (test_sta_flag(sta, WLAN_STA_AUTHORIZED)) {
			ieee80211_vif_inc_num_mcast(sta->sdata);
			/* the bridge on the VLAN learns where it is */
			cfg80211_send_layer2_update(sta->sdata->dev,
						    sta->sta.addr);
		}
	}
	sdata = sta->sdata;
	err = n80211_ap_sta_apply_caps(sdata, sta, params);
	if (err)
		return err;
	err = n80211_ap_sta_apply_state(sta, params->sta_flags_mask,
					params->sta_flags_set);
	if (err)
		return err;
	if (!was_assoc && sta->sta_state >= IEEE80211_STA_ASSOC)
		n80211_ap_sta_assoc_done(sta);
	return 0;
}

int ieee80211_ap_del_station(struct wiphy *wiphy, struct wireless_dev *wdev,
			     struct station_del_parameters *params)
{
	struct ieee80211_sub_if_data *sdata = IEEE80211_WDEV_TO_SUB_IF(wdev);

	lockdep_assert_wiphy(wiphy);
	if (params->mac)
		return sta_info_destroy_addr_bss(sdata, params->mac);
	/* all of this interface's stations (not those of an AP's VLANs) */
	__sta_info_flush(sdata, false, -1, NULL);
	return 0;
}

/* A station becomes the 4-address peer of a WDS VLAN. */
int ieee80211_set_sta_4addr(struct ieee80211_local *local,
			    struct ieee80211_sub_if_data *sdata,
			    struct sta_info *sta)
{
	lockdep_assert_wiphy(local->hw.wiphy);
	if (sdata->vif.type != NL80211_IFTYPE_AP_VLAN || !sdata->bss)
		return -EINVAL;
	if (rcu_access_pointer(sdata->u.vlan.sta))
		return -EBUSY;
	rcu_assign_pointer(sdata->u.vlan.sta, sta);
	ieee80211_check_fast_rx_iface(sdata);
	drv_sta_set_4addr(local, sta->sdata, &sta->sta, true);
	return 0;
}

/* ===========================================================================
 * BSS and queue parameters, client probes
 * ======================================================================== */

int ieee80211_ap_set_txq_params(struct wiphy *wiphy, struct net_device *dev,
				struct ieee80211_txq_params *params)
{
	struct ieee80211_sub_if_data *sdata = IEEE80211_DEV_TO_SUB_IF(dev);
	struct ieee80211_local *local = sdata->local;
	struct ieee80211_link_data *link = &sdata->deflink;
	struct ieee80211_tx_queue_params p;
	int ac;

	lockdep_assert_wiphy(wiphy);
	if (params->link_id > 0)
		return -EOPNOTSUPP;
	if (local->hw.queues < IEEE80211_NUM_ACS)
		return -EOPNOTSUPP;
	/* nl80211's AC numbering is the stack's (VO, VI, BE, BK) */
	ac = (int)params->ac;
	if (ac < 0 || ac >= IEEE80211_NUM_ACS)
		return -EINVAL;
	memset(&p, 0, sizeof(p));
	p.aifs = params->aifs;
	p.cw_max = params->cwmax;
	p.cw_min = params->cwmin;
	p.txop = params->txop;
	p.uapsd = false; /* an AP does not do U-APSD towards itself */
	ieee80211_regulatory_limit_wmm_params(sdata, &p, ac);
	link->tx_conf[ac] = p;
	if (!ieee80211_sdata_running(sdata))
		return 0;
	if (drv_conf_tx(local, link, (u16)ac, &p)) {
		wiphy_debug(local->hw.wiphy,
			    "failed to set TX queue parameters for AC %d\n", ac);
		return -EINVAL;
	}
	link->conf->qos = true;
	ieee80211_link_info_change_notify(sdata, link, BSS_CHANGED_QOS);
	return 0;
}

int ieee80211_ap_change_bss(struct wiphy *wiphy, struct net_device *dev,
			    struct bss_parameters *params)
{
	struct ieee80211_sub_if_data *sdata = IEEE80211_DEV_TO_SUB_IF(dev);
	struct ieee80211_link_data *link = &sdata->deflink;
	struct ieee80211_bss_conf *conf = link->conf;
	struct ieee80211_supported_band *sband;
	u64 changed = 0;

	lockdep_assert_wiphy(wiphy);
	if (!n80211_is_ap(sdata))
		return -EOPNOTSUPP;
	if (params->link_id > 0)
		return -EOPNOTSUPP;
	sband = n80211_ap_sband(sdata);
	if (!sband)
		return -EINVAL;
	if (params->use_cts_prot >= 0) {
		conf->use_cts_prot = params->use_cts_prot;
		changed |= BSS_CHANGED_ERP_CTS_PROT;
	}
	if (params->use_short_preamble >= 0) {
		conf->use_short_preamble = params->use_short_preamble;
		changed |= BSS_CHANGED_ERP_PREAMBLE;
	}
	if (!conf->use_short_slot && (sband->band == NL80211_BAND_5GHZ ||
				      sband->band == NL80211_BAND_6GHZ)) {
		/* OFDM-only bands always use the short slot */
		conf->use_short_slot = true;
		changed |= BSS_CHANGED_ERP_SLOT;
	}
	if (params->use_short_slot_time >= 0) {
		conf->use_short_slot = params->use_short_slot_time;
		changed |= BSS_CHANGED_ERP_SLOT;
	}
	if (params->basic_rates && params->basic_rates_len) {
		conf->basic_rates = n80211_rates_to_mask(sband,
							 params->basic_rates,
							 params->basic_rates_len);
		changed |= BSS_CHANGED_BASIC_RATES;
		link->operating_11g_mode = sband->band == NL80211_BAND_2GHZ;
	}
	if (params->ap_isolate >= 0)
		sdata->u.ap.isolate = params->ap_isolate;
	if (params->ht_opmode >= 0) {
		conf->ht_operation_mode = (u16)params->ht_opmode;
		changed |= BSS_CHANGED_HT;
	}
	if (params->p2p_ctwindow >= 0) {
		conf->p2p_noa_attr.oppps_ctwindow &=
			~IEEE80211_P2P_OPPPS_CTWINDOW_MASK;
		conf->p2p_noa_attr.oppps_ctwindow |=
			params->p2p_ctwindow & IEEE80211_P2P_OPPPS_CTWINDOW_MASK;
		changed |= BSS_CHANGED_P2P_PS;
	}
	if (params->p2p_opp_ps > 0) {
		conf->p2p_noa_attr.oppps_ctwindow |=
			IEEE80211_P2P_OPPPS_ENABLE_BIT;
		changed |= BSS_CHANGED_P2P_PS;
	} else if (params->p2p_opp_ps == 0) {
		conf->p2p_noa_attr.oppps_ctwindow &=
			~IEEE80211_P2P_OPPPS_ENABLE_BIT;
		changed |= BSS_CHANGED_P2P_PS;
	}
	ieee80211_link_info_change_notify(sdata, link, changed);
	return 0;
}

int ieee80211_ap_set_mcast_rate(struct wiphy *wiphy, struct net_device *dev,
				int rate[NUM_NL80211_BANDS])
{
	struct ieee80211_sub_if_data *sdata = IEEE80211_DEV_TO_SUB_IF(dev);

	lockdep_assert_wiphy(wiphy);
	memcpy(sdata->vif.bss_conf.mcast_rate, rate,
	       sizeof(int) * NUM_NL80211_BANDS);
	ieee80211_link_info_change_notify(sdata, &sdata->deflink,
					  BSS_CHANGED_MCAST_RATE);
	return 0;
}

/* A null frame to a station; hostapd learns from the status whether the
 * station is still there (NL80211_CMD_PROBE_CLIENT -> PROBE_CLIENT event). */
int ieee80211_ap_probe_client(struct wiphy *wiphy, struct net_device *dev,
			      const u8 *peer, u64 cookie)
{
	struct ieee80211_sub_if_data *sdata = IEEE80211_DEV_TO_SUB_IF(dev);
	struct ieee80211_local *local = sdata->local;
	struct ieee80211_qos_hdr *nullfunc;
	struct sta_info *sta;
	sk_buff_t *skb;
	int size = sizeof(*nullfunc), ack_id;
	bool qos;
	__le16 fc;

	lockdep_assert_wiphy(wiphy);
	if (!n80211_is_ap_or_vlan(sdata))
		return -EOPNOTSUPP;
	rcu_read_lock();
	sta = sta_info_get_bss(sdata, peer);
	qos = sta && sta->sta.wme;
	rcu_read_unlock();
	if (!sta)
		return -ENOLINK;
	if (qos) {
		fc = cpu_to_le16(IEEE80211_FTYPE_DATA | IEEE80211_STYPE_QOS_NULLFUNC |
				 IEEE80211_FCTL_FROMDS);
	} else {
		size -= 2;
		fc = cpu_to_le16(IEEE80211_FTYPE_DATA | IEEE80211_STYPE_NULLFUNC |
				 IEEE80211_FCTL_FROMDS);
	}
	skb = dev_alloc_skb(local->hw.extra_tx_headroom + size +
			    IEEE80211_ENCRYPT_HEADROOM + 32);
	if (!skb)
		return -ENOMEM;
	skb_reserve(skb, local->hw.extra_tx_headroom + IEEE80211_ENCRYPT_HEADROOM);
	skb->dev = dev;
	nullfunc = skb_put_zero(skb, size);
	nullfunc->frame_control = fc;
	memcpy(nullfunc->addr1, peer, ETH_ALEN);
	memcpy(nullfunc->addr2, sdata->vif.addr, ETH_ALEN);
	memcpy(nullfunc->addr3, sdata->vif.addr, ETH_ALEN);
	if (qos)
		nullfunc->qos_ctrl = cpu_to_le16(7);

	ack_id = ieee80211_store_ack_probe(sdata, skb, cookie);
	if (!ack_id) {
		kfree_skb(skb);
		return -ENOMEM;
	}
	IEEE80211_SKB_CB(skb)->flags = IEEE80211_TX_INTFL_NL80211_FRAME_TX;
	ieee80211_ack_skb_to_info(skb, ack_id);
	skb->priority = 7;
	ieee80211_tx_skb_tid(sdata, skb, 7, -1);
	return 0;
}

/* ===========================================================================
 * Receive side
 * ======================================================================== */

/* Which frames an AP interface takes (rx.c ieee80211_accept_frame). */
bool ieee80211_ap_accept_frame(struct ieee80211_rx_data *rx)
{
	struct ieee80211_sub_if_data *sdata = rx->sdata;
	struct ieee80211_hdr *hdr = (void *)rx->skb->data;
	__le16 fc = hdr->frame_control;

	if (ieee80211_is_ctl(fc)) {
		/* PS-Poll (RA = BSSID) and BlockAck requests to us */
		if (ieee80211_is_pspoll(fc) || ieee80211_is_back_req(fc))
			return ether_addr_equal(hdr->addr1, sdata->vif.addr);
		return false;
	}
	if (rx->skb->len < 24)
		return false;
	if (ieee80211_is_data(fc))
		/* stations transmit to the BSS (RA = our address) */
		return ether_addr_equal(hdr->addr1, sdata->vif.addr);
	if (ieee80211_is_mgmt(fc)) {
		/* other BSSs' beacons were seen by the scan code already */
		if (ieee80211_is_beacon(fc))
			return false;
		if (is_multicast_ether_addr(hdr->addr1))
			return true; /* probe requests, broadcast actions */
		return ether_addr_equal(hdr->addr1, sdata->vif.addr);
	}
	return false;
}

/* Data from a station that is not associated: hostapd answers with a
 * deauthentication (class 3 frame from an unassociated station). */
ieee80211_rx_result ieee80211_ap_rx_check_spurious(struct ieee80211_rx_data *rx)
{
	struct ieee80211_hdr *hdr = (void *)rx->skb->data;

	if (rx->skb->len >= 24 && ieee80211_has_tods(hdr->frame_control) &&
	    !is_multicast_ether_addr(hdr->addr2) && rx->sdata->dev)
		cfg80211_rx_spurious_frame(rx->sdata->dev, hdr->addr2,
					   rx->link_id, GFP_ATOMIC);
	return RX_DROP;
}

/* A frame from a station after 802.3 conversion: frames for another
 * station of the BSS go back out, group frames go out and up (unless the
 * BSS is isolated).  true: consumed (sent on, nothing to deliver). */
bool ieee80211_ap_rx_forward(struct ieee80211_rx_data *rx)
{
	struct ieee80211_sub_if_data *sdata = rx->sdata;
	sk_buff_t *skb = rx->skb, *xmit_skb = NULL;
	struct ethhdr *ehdr = (struct ethhdr *)skb->data;
	struct sta_info *dsta;

	/* isolation is the AP's (a VLAN forwards within itself); a WDS
	 * VLAN's one peer has nobody to be forwarded to */
	if ((n80211_is_ap(sdata) && sdata->u.ap.isolate) || !sdata->dev ||
	    skb->len < ETH_HLEN)
		return false;
	if (sdata->vif.type == NL80211_IFTYPE_AP_VLAN &&
	    rcu_access_pointer(sdata->u.vlan.sta))
		return false;
	/* port control frames are for us (hostapd), never forwarded */
	if (ehdr->h_proto == sdata->control_port_protocol ||
	    ehdr->h_proto == cpu_to_be16(ETH_P_PREAUTH))
		return false;
	if (is_multicast_ether_addr(ehdr->h_dest)) {
		/* back to the air (and up) when anyone here listens */
		if (ieee80211_vif_get_num_mcast_if(sdata))
			xmit_skb = skb_copy(skb, GFP_ATOMIC);
	} else if (!ether_addr_equal(ehdr->h_dest, ehdr->h_source)) {
		/* a station of this AP or VLAN: straight to it */
		dsta = sta_info_get(sdata, ehdr->h_dest);
		if (dsta && test_sta_flag(dsta, WLAN_STA_AUTHORIZED)) {
			xmit_skb = skb;
			rx->skb = NULL;
		}
	}
	if (!xmit_skb)
		return false;
	/* to the TX path as an Ethernet frame of this interface */
	memset(xmit_skb->cb, 0, sizeof(xmit_skb->cb));
	xmit_skb->dev = sdata->dev;
	xmit_skb->protocol = ((struct ethhdr *)xmit_skb->data)->h_proto;
	xmit_skb->priority = rx->seqno_idx < IEEE80211_NUM_TIDS ?
			     (u32)rx->seqno_idx : 0;
	skb_reset_mac_header(xmit_skb);
	__ieee80211_subif_start_xmit(xmit_skb, sdata->dev, 0, 0, NULL);
	return rx->skb == NULL;
}

/* ===========================================================================
 * Templates for drivers (beacons, probe responses)
 * ======================================================================== */

static void n80211_ap_tmpl_info(struct ieee80211_sub_if_data *sdata,
				struct ieee80211_bss_conf *conf,
				struct ieee80211_chanctx_conf *chanctx,
				sk_buff_t *skb)
{
	struct ieee80211_local *local = sdata->local;
	struct ieee80211_tx_info *info = IEEE80211_SKB_CB(skb);
	enum nl80211_band band = chanctx->def.chan->band;

	memset(info, 0, sizeof(*info));
	info->control.vif = &sdata->vif;
	info->flags = IEEE80211_TX_CTL_CLEAR_PS_FILT |
		      IEEE80211_TX_CTL_ASSIGN_SEQ |
		      IEEE80211_TX_CTL_FIRST_FRAGMENT;
	info->band = band;
	/* the lowest basic rate, chosen by the host rate control */
	if (!ieee80211_hw_check(&local->hw, HAS_RATE_CONTROL) &&
	    local->hw.wiphy->bands[band]) {
		struct ieee80211_tx_rate_control txrc;

		memset(&txrc, 0, sizeof(txrc));
		txrc.hw = &local->hw;
		txrc.sband = local->hw.wiphy->bands[band];
		txrc.bss_conf = conf;
		txrc.skb = skb;
		txrc.reported_rate.idx = -1;
		txrc.rate_idx_mask = sdata->rc_rateidx_mask[band];
		txrc.bss = true;
		rate_control_get_rate(sdata, NULL, &txrc);
	}
}

static sk_buff_t *n80211_beacon_get(struct ieee80211_hw *hw,
				    struct ieee80211_vif *vif,
				    struct ieee80211_mutable_offsets *offs,
				    bool is_template, unsigned int link_id)
{
	struct ieee80211_local *local = hw_to_local(hw);
	struct ieee80211_sub_if_data *sdata = vif_to_sdata(vif);
	struct ieee80211_link_data *link;
	struct ieee80211_bss_conf *conf;
	struct ieee80211_chanctx_conf *chanctx;
	struct beacon_data *beacon;
	sk_buff_t *skb = NULL;

	if (offs)
		memset(offs, 0, sizeof(*offs));
	if (link_id >= IEEE80211_MLD_MAX_NUM_LINKS)
		return NULL;
	rcu_read_lock();
	if (vif->type != NL80211_IFTYPE_AP)
		goto out;
	link = rcu_dereference(sdata->link[link_id]);
	if (!link)
		goto out;
	conf = link->conf;
	beacon = rcu_dereference(link->ap.beacon);
	chanctx = rcu_dereference(conf->chanctx_conf);
	if (!beacon || !chanctx)
		goto out;
	/* head, the TIM (2 + 3 + up to 251 bitmap bytes), tail */
	skb = dev_alloc_skb(local->tx_headroom + beacon->head_len +
			    beacon->tail_len + 256 +
			    local->hw.extra_beacon_tailroom);
	if (!skb)
		goto out;
	skb_reserve(skb, local->tx_headroom);
	skb_put_data(skb, beacon->head, beacon->head_len);
	ieee80211_ps_beacon_tim(sdata, &sdata->u.ap.ps, skb, is_template);
	if (offs) {
		offs->tim_offset = (u16)beacon->head_len;
		offs->tim_length = (u16)(skb->len - beacon->head_len);
	}
	if (beacon->tail_len)
		skb_put_data(skb, beacon->tail, beacon->tail_len);
	n80211_ap_tmpl_info(sdata, conf, chanctx, skb);
out:
	rcu_read_unlock();
	return skb;
}

struct sk_buff *ieee80211_beacon_get_template(struct ieee80211_hw *hw,
					      struct ieee80211_vif *vif,
					      struct ieee80211_mutable_offsets *offs,
					      unsigned int link_id)
{
	return n80211_beacon_get(hw, vif, offs, true, link_id);
}
EXPORT_SYMBOL(ieee80211_beacon_get_template);

struct sk_buff *
ieee80211_beacon_get_template_ema_index(struct ieee80211_hw *hw,
					struct ieee80211_vif *vif,
					struct ieee80211_mutable_offsets *offs,
					unsigned int link_id, u8 ema_index)
{
	/* no multiple-BSSID sets: one beacon, profile 0 */
	if (ema_index)
		return NULL;
	return n80211_beacon_get(hw, vif, offs, true, link_id);
}
EXPORT_SYMBOL(ieee80211_beacon_get_template_ema_index);

struct ieee80211_ema_beacons *
ieee80211_beacon_get_template_ema_list(struct ieee80211_hw *hw,
				       struct ieee80211_vif *vif,
				       unsigned int link_id)
{
	struct ieee80211_ema_beacons *ema;
	sk_buff_t *skb;

	skb = n80211_beacon_get(hw, vif, NULL, true, link_id);
	if (!skb)
		return NULL;
	ema = kzalloc(struct_size(ema, bcn, 1), GFP_ATOMIC);
	if (!ema) {
		kfree_skb(skb);
		return NULL;
	}
	ema->cnt = 1;
	ema->bcn[0].skb = skb;
	return ema;
}
EXPORT_SYMBOL(ieee80211_beacon_get_template_ema_list);

void ieee80211_beacon_free_ema_list(struct ieee80211_ema_beacons *ema_beacons)
{
	if (!ema_beacons)
		return;
	for (u8 i = 0; i < ema_beacons->cnt; i++)
		kfree_skb(ema_beacons->bcn[i].skb);
	kfree(ema_beacons);
}
EXPORT_SYMBOL(ieee80211_beacon_free_ema_list);

struct sk_buff *ieee80211_beacon_get_tim(struct ieee80211_hw *hw,
					 struct ieee80211_vif *vif,
					 u16 *tim_offset, u16 *tim_length,
					 unsigned int link_id)
{
	struct ieee80211_mutable_offsets offs;
	sk_buff_t *skb;

	skb = n80211_beacon_get(hw, vif, &offs, false, link_id);
	if (tim_offset)
		*tim_offset = skb ? offs.tim_offset : 0;
	if (tim_length)
		*tim_length = skb ? offs.tim_length : 0;
	return skb;
}
EXPORT_SYMBOL(ieee80211_beacon_get_tim);

/* The channel switch / color change countdown: this AP never runs one. */
void ieee80211_beacon_set_cntdwn(struct ieee80211_vif *vif, u8 counter)
{
	(void)vif;
	(void)counter;
}
EXPORT_SYMBOL(ieee80211_beacon_set_cntdwn);

u8 ieee80211_beacon_update_cntdwn(struct ieee80211_vif *vif,
				  unsigned int link_id)
{
	(void)vif;
	(void)link_id;
	return 0;
}
EXPORT_SYMBOL(ieee80211_beacon_update_cntdwn);

bool ieee80211_beacon_cntdwn_is_complete(struct ieee80211_vif *vif,
					 unsigned int link_id)
{
	(void)vif;
	(void)link_id;
	return false;
}
EXPORT_SYMBOL(ieee80211_beacon_cntdwn_is_complete);

static sk_buff_t *n80211_tmpl_get(struct ieee80211_hw *hw,
				  struct ieee80211_vif *vif,
				  unsigned int link_id, int which)
{
	struct ieee80211_local *local = hw_to_local(hw);
	struct ieee80211_sub_if_data *sdata = vif_to_sdata(vif);
	struct ieee80211_link_data *link;
	struct ieee80211_chanctx_conf *chanctx;
	struct n80211_tmpl *t = NULL;
	sk_buff_t *skb = NULL;

	if (vif->type != NL80211_IFTYPE_AP ||
	    link_id >= IEEE80211_MLD_MAX_NUM_LINKS)
		return NULL;
	rcu_read_lock();
	link = rcu_dereference(sdata->link[link_id]);
	if (!link)
		goto out;
	switch (which) {
	case 0:
		t = rcu_dereference(link->ap.probe_resp);
		break;
	case 1:
		t = rcu_dereference(link->ap.fils_discovery);
		break;
	default:
		t = rcu_dereference(link->ap.unsol_bcast_probe_resp);
		break;
	}
	chanctx = rcu_dereference(link->conf->chanctx_conf);
	if (!t || !chanctx)
		goto out;
	skb = dev_alloc_skb(local->tx_headroom + t->len);
	if (!skb)
		goto out;
	skb_reserve(skb, local->tx_headroom);
	skb_put_data(skb, t->data, t->len);
	n80211_ap_tmpl_info(sdata, link->conf, chanctx, skb);
out:
	rcu_read_unlock();
	return skb;
}

struct sk_buff *ieee80211_proberesp_get(struct ieee80211_hw *hw,
					struct ieee80211_vif *vif)
{
	return n80211_tmpl_get(hw, vif, 0, 0);
}
EXPORT_SYMBOL(ieee80211_proberesp_get);

struct sk_buff *ieee80211_get_fils_discovery_tmpl(struct ieee80211_hw *hw,
						  struct ieee80211_vif *vif,
						  unsigned int link_id)
{
	return n80211_tmpl_get(hw, vif, link_id, 1);
}
EXPORT_SYMBOL(ieee80211_get_fils_discovery_tmpl);

struct sk_buff *
ieee80211_get_unsol_bcast_probe_resp_tmpl(struct ieee80211_hw *hw,
					  struct ieee80211_vif *vif,
					  unsigned int link_id)
{
	return n80211_tmpl_get(hw, vif, link_id, 2);
}
EXPORT_SYMBOL(ieee80211_get_unsol_bcast_probe_resp_tmpl);

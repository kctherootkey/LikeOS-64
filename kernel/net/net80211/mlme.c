/* LikeOS net80211 -- the station (client) MLME.
 *
 * User space (wpa_supplicant) runs the SME: it asks for authentication
 * (nl80211 AUTHENTICATE: open system, FT, or SAE with its commit/confirm
 * bodies) and association (ASSOCIATE with its RSN and other elements);
 * the wireless core calls cfg.c, which calls ieee80211_mgd_auth/_assoc
 * here.  This file
 *   - prepares the connection: the AP's station entry, the channel
 *     (channel context from the AP's HT/VHT/HE/EHT operation, limited by
 *     our capabilities and the regulatory rules), the BSSID;
 *   - sends authentication and association requests (with our HT/VHT/
 *     HE/EHT capabilities as far as the AP has them) and retries them on
 *     timeouts;
 *   - takes the responses: the AP's capabilities, rates, WMM parameters,
 *     AID become the station's and the link's configuration (the driver
 *     told through sta_state and bss/link_info_changed); results go to
 *     the wireless core (cfg80211_rx_mlme_mgmt / cfg80211_rx_assoc_resp /
 *     cfg80211_auth_timeout / cfg80211_assoc_failure) with the wiphy lock
 *     held;
 *   - tracks the connection: beacons (ERP, WMM and HT operation changes,
 *     DTIM, channel switch announcements, signal average and CQM RSSI
 *     events), beacon loss and the connection monitor (probe the AP with
 *     a null frame or probe request, disconnect when it does not answer),
 *     deauthentication/disassociation from the AP, SA Query requests;
 *   - the link state: carrier on at association, dormant until the port
 *     is authorized (the 802.1X/EAPOL handshake done: SET_STATION
 *     authorized), carrier off at disconnection.
 * Everything runs under the wiphy lock: the cfg80211 ops and the
 * interface work (sdata->work, which also processes the frames the
 * receive path queued and the timers' events).
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "ieee80211_i.h"

static void ieee80211_destroy_auth_data(struct ieee80211_sub_if_data *sdata,
					bool assoc);
static void ieee80211_destroy_assoc_data(struct ieee80211_sub_if_data *sdata,
					 bool success, bool abandon);

/* ===========================================================================
 * Timers -> the interface work
 * ======================================================================== */

static void run_again(struct ieee80211_sub_if_data *sdata,
		      unsigned long timeout)
{
	lockdep_assert_wiphy(sdata->local->hw.wiphy);
	if (!timer_pending(&sdata->u.mgd.timer) ||
	    time_before(timeout, sdata->u.mgd.timer.expires))
		mod_timer(&sdata->u.mgd.timer, timeout);
}

static void ieee80211_sta_timer(struct timer_list *t)
{
	struct ieee80211_sub_if_data *sdata =
		from_timer(sdata, t, u.mgd.timer);

	wiphy_work_queue(sdata->local->hw.wiphy, &sdata->work);
}

static void ieee80211_sta_bcn_mon_timer(struct timer_list *t)
{
	struct ieee80211_sub_if_data *sdata =
		from_timer(sdata, t, u.mgd.bcn_mon_timer);

	if (sdata->vif.bss_conf.csa_active && !sdata->u.mgd.csa_waiting_bcn)
		return;
	if (sdata->vif.driver_flags & IEEE80211_VIF_BEACON_FILTER)
		return;
	sdata->u.mgd.connection_loss = false;
	wiphy_work_queue(sdata->local->hw.wiphy,
			 &sdata->u.mgd.beacon_connection_loss_work);
}

static void ieee80211_sta_conn_mon_timer(struct timer_list *t)
{
	struct ieee80211_sub_if_data *sdata =
		from_timer(sdata, t, u.mgd.conn_mon_timer);
	struct ieee80211_if_managed *ifmgd = &sdata->u.mgd;
	struct ieee80211_local *local = sdata->local;
	struct sta_info *sta;
	unsigned long timeout;

	if (sdata->vif.bss_conf.csa_active && !ifmgd->csa_waiting_bcn)
		return;
	rcu_read_lock();
	sta = sta_info_get(sdata, sdata->deflink.mgd.bssid);
	if (!sta) {
		rcu_read_unlock();
		return;
	}
	timeout = sta->deflink.status_stats.last_ack;
	if (time_before(sta->deflink.status_stats.last_ack,
			sta->deflink.rx_stats.last_rx))
		timeout = sta->deflink.rx_stats.last_rx;
	rcu_read_unlock();
	timeout += IEEE80211_CONNECTION_IDLE_TIME;
	/* If timeout is after now, then update timer to fire at the later
	 * date, but do not actually probe at this time. */
	if (time_is_after_jiffies(timeout)) {
		mod_timer(&ifmgd->conn_mon_timer, round_jiffies_up(timeout));
		return;
	}
	wiphy_work_queue(local->hw.wiphy, &ifmgd->monitor_work);
}

void ieee80211_sta_reset_beacon_monitor(struct ieee80211_sub_if_data *sdata)
{
	if (sdata->vif.driver_flags & IEEE80211_VIF_BEACON_FILTER)
		return;
	if (ieee80211_hw_check(&sdata->local->hw, CONNECTION_MONITOR))
		return;
	if (!sdata->u.mgd.beacon_timeout)
		return;
	mod_timer(&sdata->u.mgd.bcn_mon_timer,
		  round_jiffies_up(jiffies + sdata->u.mgd.beacon_timeout));
}

void ieee80211_sta_reset_conn_monitor(struct ieee80211_sub_if_data *sdata)
{
	struct ieee80211_if_managed *ifmgd = &sdata->u.mgd;

	if (unlikely(!ifmgd->bssid[0] && !ifmgd->bssid[1] && !ifmgd->bssid[2] &&
		     !ifmgd->bssid[3] && !ifmgd->bssid[4] && !ifmgd->bssid[5]))
		return;
	if (ieee80211_hw_check(&sdata->local->hw, CONNECTION_MONITOR))
		return;
	/* the timer is armed for the full idle time once; it re-checks */
	if (!timer_pending(&ifmgd->conn_mon_timer))
		mod_timer(&ifmgd->conn_mon_timer,
			  round_jiffies_up(jiffies +
					   IEEE80211_CONNECTION_IDLE_TIME));
	if (ifmgd->probe_send_count)
		ifmgd->probe_send_count = 0;
}

/* ===========================================================================
 * Disconnection
 * ======================================================================== */

static bool ieee80211_sta_associated(struct ieee80211_sub_if_data *sdata)
{
	return sdata->u.mgd.associated;
}

/* ---- client power save ----
 * Drivers that run power save themselves (SUPPORTS_PS with
 * SUPPORTS_DYNAMIC_PS: the firmware sets the PM bit, wakes for traffic and
 * for the DTIM beacons -- iwlwifi) only learn whether it is allowed now,
 * through vif->cfg.ps and BSS_CHANGED_PS: while associated with the port
 * authorized, the AP's beacon seen (its DTIM period known), no connection
 * probe running, and power save wanted (the wiphy's default, iw or user
 * space).  Hardware with SUPPORTS_PS but without SUPPORTS_DYNAMIC_PS gets
 * the same vif->cfg.ps and the stack runs the null-frame PM handshake with
 * the dynamic timeout for it (ps.c, ieee80211_recalc_ps). */
static bool ieee80211_powersave_allowed(struct ieee80211_sub_if_data *sdata)
{
	struct ieee80211_local *local = sdata->local;
	struct ieee80211_if_managed *mgd = &sdata->u.mgd;
	struct sta_info *sta;
	bool authorized = false;

	if (!ieee80211_hw_check(&local->hw, SUPPORTS_PS))
		return false;
	if (!mgd->powersave || mgd->broken_ap)
		return false;
	if (!mgd->associated)
		return false;
	if (mgd->flags & IEEE80211_STA_CONNECTION_POLL)
		return false;
	if (!sdata->deflink.mgd.have_beacon)
		return false;
	rcu_read_lock();
	sta = sta_info_get(sdata, sdata->vif.cfg.ap_addr);
	if (sta)
		authorized = test_sta_flag(sta, WLAN_STA_AUTHORIZED);
	rcu_read_unlock();
	return authorized;
}

void ieee80211_recalc_ps_vif(struct ieee80211_sub_if_data *sdata)
{
	bool ps;

	lockdep_assert_wiphy(sdata->local->hw.wiphy);
	if (sdata->vif.type != NL80211_IFTYPE_STATION)
		return;
	ps = ieee80211_powersave_allowed(sdata);
	if (sdata->vif.cfg.ps == ps)
		return;
	sdata->vif.cfg.ps = ps;
	if (sdata->flags & IEEE80211_SDATA_IN_DRIVER)
		ieee80211_vif_cfg_change_notify(sdata, BSS_CHANGED_PS);
	/* the stack-driven doze of hardware without the offload (ps.c) */
	ieee80211_recalc_ps(sdata->local);
}

static void ieee80211_set_disassoc(struct ieee80211_sub_if_data *sdata,
				   u16 stype, u16 reason, bool tx,
				   u8 *frame_buf)
{
	struct ieee80211_if_managed *ifmgd = &sdata->u.mgd;
	struct ieee80211_local *local = sdata->local;
	struct sta_info *ap_sta = sta_info_get(sdata, sdata->vif.cfg.ap_addr);
	u64 changed = 0;
	struct ieee80211_prep_tx_info info = {
		.subtype = stype,
		.was_assoc = true,
		.link_id = -1,
	};

	lockdep_assert_wiphy(local->hw.wiphy);
	if (frame_buf)
		memset(frame_buf, 0, IEEE80211_DEAUTH_FRAME_LEN);
	if (WARN_ON(!ap_sta))
		return;
	if (WARN_ON_ONCE(tx && !frame_buf))
		return;
	if (WARN_ON(!ifmgd->associated))
		return;
	/* a connection probe ends */
	ifmgd->flags &= ~IEEE80211_STA_CONNECTION_POLL;
	ifmgd->associated = false;
	/* no frame while a channel switch blocks the transmission */
	if (tx && sdata->deflink.csa_block_tx)
		tx = false;

	sdata->deflink.conf->bss = NULL;
	sdata->deflink.smps_mode = IEEE80211_SMPS_OFF;
	/* the port closes first: no data from here on */
	if (sdata->dev) {
		netif_carrier_off(sdata->dev);
		netif_dormant_on(sdata->dev);
	}
	/* awake before the deauthentication (its PM bit would be wrong
	 * otherwise) */
	if (local->hw.conf.flags & IEEE80211_CONF_PS) {
		local->hw.conf.flags &= ~IEEE80211_CONF_PS;
		ieee80211_hw_config(local, IEEE80211_CONF_CHANGE_PS);
	}
	local->ps_sdata = NULL;
	/* no power save without the AP */
	ieee80211_recalc_ps_vif(sdata);
	/* make sure ongoing transmission finishes */
	synchronize_net();
	/* frames queued for the AP go: the disconnection is not delayed */
	ieee80211_flush_queues(local, sdata, true);
	if (tx) {
		drv_mgd_prepare_tx(local, sdata, &info);
		ieee80211_send_deauth_disassoc(sdata, sdata->vif.cfg.ap_addr,
					       sdata->vif.cfg.ap_addr, stype,
					       reason, true, frame_buf);
		/* flush out frame - make sure the deauth was actually sent */
		ieee80211_flush_queues(local, sdata, false);
		drv_mgd_complete_tx(local, sdata, &info);
	} else if (frame_buf) {
		ieee80211_send_deauth_disassoc(sdata, sdata->vif.cfg.ap_addr,
					       sdata->vif.cfg.ap_addr, stype,
					       reason, false, frame_buf);
	}
	sdata->vif.bss_conf.power_type = IEEE80211_REG_UNSET_AP;
	sdata->vif.bss_conf.pwr_reduction = 0;

	/* the AP's address goes once the frames are built */
	eth_zero_addr(sdata->deflink.mgd.bssid);
	eth_zero_addr(ifmgd->bssid);
	eth_zero_addr(sdata->vif.cfg.ap_addr);
	sdata->vif.cfg.ssid_len = 0;
	/* the TDLS peers go */
	__sta_info_flush(sdata, false, -1, ap_sta);
	if (sdata->vif.driver_flags & IEEE80211_VIF_REMOVE_AP_AFTER_DISASSOC) {
		/* the driver removes the AP's station after it learned of
		 * the disassociation: only its state goes back now */
		sta_info_move_state(ap_sta, IEEE80211_STA_NONE);
	} else {
		/* remove the AP's station (and its keys) */
		sta_info_flush(sdata);
	}

	/* finally reset all BSS / config parameters */
	changed |= ieee80211_reset_erp_info(sdata);
	changed |= BSS_CHANGED_ASSOC;
	sdata->vif.cfg.assoc = false;
	sdata->vif.cfg.aid = 0;
	ifmgd->aid = 0;
	sdata->deflink.mgd.p2p_noa_index = -1;
	memset(&sdata->vif.bss_conf.p2p_noa_attr, 0,
	       sizeof(sdata->vif.bss_conf.p2p_noa_attr));
	memset(sdata->vif.bss_conf.mu_group.membership, 0,
	       sizeof(sdata->vif.bss_conf.mu_group.membership));
	memset(sdata->vif.bss_conf.mu_group.position, 0,
	       sizeof(sdata->vif.bss_conf.mu_group.position));
	changed |= BSS_CHANGED_MU_GROUPS;
	sdata->vif.bss_conf.mu_mimo_owner = false;
	sdata->deflink.ap_power_level = IEEE80211_UNSET_POWER_LEVEL;
	timer_delete_sync(&local->dynamic_ps_timer);
	/* the driver stops filtering with the association */
	if (sdata->vif.cfg.arp_addr_cnt)
		changed |= BSS_CHANGED_ARP_FILTER;
	sdata->vif.bss_conf.qos = false;
	/* the BSSID (not really interesting) and HT changed */
	changed |= BSS_CHANGED_QOS | BSS_CHANGED_BSSID | BSS_CHANGED_HT;
	ieee80211_bss_info_change_notify(sdata, changed);
	if (sdata->vif.driver_flags & IEEE80211_VIF_REMOVE_AP_AFTER_DISASSOC)
		sta_info_flush(sdata);

	/* disassociated - set to defaults now */
	ieee80211_set_wmm_default(&sdata->deflink, false, false);
	timer_delete_sync(&ifmgd->conn_mon_timer);
	timer_delete_sync(&ifmgd->bcn_mon_timer);
	timer_delete_sync(&ifmgd->timer);
	sdata->vif.bss_conf.dtim_period = 0;
	sdata->vif.bss_conf.beacon_rate = NULL;
	sdata->vif.bss_conf.cqm_rssi_thold = 0;
	sdata->vif.bss_conf.ht_operation_mode = 0;
	sdata->deflink.mgd.have_beacon = false;
	sdata->deflink.mgd.tracking_signal_avg = false;
	sdata->deflink.mgd.disable_wmm_tracking = false;
	sdata->deflink.mgd.beacon_crc_valid = false;
	ifmgd->beacon_timeout = 0;
	ifmgd->probe_send_count = 0;
	ifmgd->flags = 0;
	sdata->deflink.mgd.conn.mode = IEEE80211_CONN_MODE_LEGACY;
	ieee80211_link_release_channel(&sdata->deflink);
	sdata->vif.bss_conf.csa_active = false;
	wiphy_delayed_work_cancel(local->hw.wiphy, &ifmgd->csa_work);
	if (sdata->deflink.csa_block_tx) {
		ieee80211_wake_vif_queues(local, sdata,
					  IEEE80211_QUEUE_STOP_REASON_CSA);
		sdata->deflink.csa_block_tx = false;
	}
	if (sdata->deflink.mgd.bss) {
		cfg80211_put_bss(local->hw.wiphy, sdata->deflink.mgd.bss);
		sdata->deflink.mgd.bss = NULL;
	}
	sdata->wmm_acm = 0;
	sdata->control_port_over_nl80211 = false;
	sdata->control_port_no_encrypt = false;
	ieee80211_recalc_idle(local);
}

void ieee80211_set_disassoc_internal(struct ieee80211_sub_if_data *sdata,
				     u16 stype, u16 reason, bool tx,
				     u8 *frame_buf)
{
	ieee80211_set_disassoc(sdata, stype, reason, tx, frame_buf);
}

static void ieee80211_report_disconnect(struct ieee80211_sub_if_data *sdata,
					const u8 *buf, size_t len, bool tx,
					u16 reason, bool reconnect)
{
	struct ieee80211_event event = {
		.type = MLME_EVENT,
		.u.mlme.data = tx ? DEAUTH_TX_EVENT : DEAUTH_RX_EVENT,
		.u.mlme.reason = reason,
	};

	if (tx)
		cfg80211_tx_mlme_mgmt(sdata->dev, buf, len, reconnect);
	else
		cfg80211_rx_mlme_mgmt(sdata->dev, buf, len);
	drv_event_callback(sdata->local, sdata, &event);
}

static void __ieee80211_disconnect(struct ieee80211_sub_if_data *sdata,
				   u16 reason, bool tx, bool reconnect)
{
	u8 frame_buf[IEEE80211_DEAUTH_FRAME_LEN];

	lockdep_assert_wiphy(sdata->local->hw.wiphy);
	if (!ieee80211_sta_associated(sdata))
		return;
	ieee80211_set_disassoc(sdata, IEEE80211_STYPE_DEAUTH, reason, tx,
			       frame_buf);
	ieee80211_report_disconnect(sdata, frame_buf, sizeof(frame_buf), true,
				    reason, reconnect);
}

void ieee80211_sta_connection_lost(struct ieee80211_sub_if_data *sdata,
				   u8 reason, bool tx)
{
	lockdep_assert_wiphy(sdata->local->hw.wiphy);
	/* an authentication/association in progress ends too */
	if (sdata->u.mgd.auth_data)
		ieee80211_destroy_auth_data(sdata, false);
	if (sdata->u.mgd.assoc_data)
		ieee80211_destroy_assoc_data(sdata, false, true);
	__ieee80211_disconnect(sdata, reason, tx, false);
}

/* ===========================================================================
 * Connection preparation
 * ======================================================================== */

/* The elements of the BSS's newest frame, parsed from a copy of them (a
 * newer frame replaces them and they are freed after a grace period):
 * free with n80211_bss_elems_free(). */
static struct ieee802_11_elems *n80211_bss_elems(struct cfg80211_bss *bss)
{
	const struct cfg80211_bss_ies *ies;
	struct ieee802_11_elems *elems;
	size_t len = 0;
	u8 *copy = NULL;

	rcu_read_lock();
	ies = rcu_dereference(bss->ies);
	if (ies) {
		len = ies->len;
		copy = kmalloc(len ? len : 1, GFP_ATOMIC);
		if (copy)
			memcpy(copy, ies->data, len);
	}
	rcu_read_unlock();
	if (!copy)
		return NULL;
	elems = ieee802_11_parse_elems(copy, len, false, bss);
	if (!elems)
		kfree(copy);
	return elems;
}

static void n80211_bss_elems_free(struct ieee802_11_elems *elems)
{
	if (!elems)
		return;
	kfree(elems->ie_start);
	kfree(elems);
}

static void ieee80211_determine_conn_mode(struct ieee80211_sub_if_data *sdata,
					  struct ieee80211_supported_band *sband,
					  const struct ieee802_11_elems *elems,
					  u32 req_flags,
					  struct ieee80211_conn_settings *conn)
{
	conn->mode = IEEE80211_CONN_MODE_EHT;
	conn->bw_limit = IEEE80211_CONN_BW_LIMIT_320;
	if (!sband->ht_cap.ht_supported || !elems->ht_cap_elem ||
	    !elems->ht_operation || (req_flags & ASSOC_REQ_DISABLE_HT)) {
		conn->mode = IEEE80211_CONN_MODE_LEGACY;
		conn->bw_limit = IEEE80211_CONN_BW_LIMIT_20;
		if (sband->band == NL80211_BAND_6GHZ && elems->he_cap &&
		    elems->he_operation)
			conn->mode = IEEE80211_CONN_MODE_HE;
		else
			return;
	}
	if (conn->mode > IEEE80211_CONN_MODE_HT &&
	    (!sband->vht_cap.vht_supported || !elems->vht_cap_elem ||
	     (req_flags & ASSOC_REQ_DISABLE_VHT)) &&
	    sband->band != NL80211_BAND_6GHZ) {
		if (sband->band == NL80211_BAND_5GHZ)
			conn->mode = IEEE80211_CONN_MODE_HT;
	}
	if (conn->mode > IEEE80211_CONN_MODE_VHT &&
	    (!ieee80211_get_he_iftype_cap_vif(sband, &sdata->vif) ||
	     !elems->he_cap || !elems->he_operation ||
	     (req_flags & ASSOC_REQ_DISABLE_HE)))
		conn->mode = sband->band == NL80211_BAND_2GHZ ?
				     IEEE80211_CONN_MODE_HT :
				     (conn->mode < IEEE80211_CONN_MODE_VHT ?
				      conn->mode : IEEE80211_CONN_MODE_VHT);
	if (conn->mode > IEEE80211_CONN_MODE_HE &&
	    (!ieee80211_get_eht_iftype_cap_vif(sband, &sdata->vif) ||
	     !elems->eht_cap || !elems->eht_operation ||
	     (req_flags & ASSOC_REQ_DISABLE_EHT)))
		conn->mode = IEEE80211_CONN_MODE_HE;
	if (sband->band == NL80211_BAND_2GHZ &&
	    conn->bw_limit > IEEE80211_CONN_BW_LIMIT_40)
		conn->bw_limit = IEEE80211_CONN_BW_LIMIT_40;
	if (conn->mode < IEEE80211_CONN_MODE_EHT &&
	    conn->bw_limit > IEEE80211_CONN_BW_LIMIT_160)
		conn->bw_limit = IEEE80211_CONN_BW_LIMIT_160;
}

/* The DTIM count and period of a beacon's elements (a non-transmitted
 * BSS's own index element overrides them); false without a TIM. */
static bool n80211_get_dtim(const struct cfg80211_bss_ies *ies,
			    u8 *dtim_count, u8 *dtim_period)
{
	const u8 *tim_ie = cfg80211_find_ie(WLAN_EID_TIM, ies->data, ies->len);
	const u8 *idx_ie = cfg80211_find_ie(WLAN_EID_MULTI_BSSID_IDX,
					    ies->data, ies->len);
	bool valid = tim_ie && tim_ie[1] >= 2;

	*dtim_count = valid ? tim_ie[2] : 0;
	*dtim_period = valid ? tim_ie[3] : 0;
	/* the index element: BSSID index, DTIM period, DTIM count */
	if (!idx_ie || idx_ie[1] < 3)
		return valid;
	*dtim_period = idx_ie[3];
	*dtim_count = idx_ie[4];
	return true;
}

static int ieee80211_prep_channel(struct ieee80211_sub_if_data *sdata,
				  struct cfg80211_bss *bss, u32 req_flags,
				  struct ieee80211_conn_settings *conn,
				  struct cfg80211_chan_def *chandef_out)
{
	struct ieee80211_local *local = sdata->local;
	struct ieee80211_supported_band *sband;
	struct ieee802_11_elems *elems;
	struct ieee80211_chan_req chanreq = {};
	int ret;

	sband = local->hw.wiphy->bands[bss->channel->band];
	if (!sband)
		return -EINVAL;
	elems = n80211_bss_elems(bss);
	if (!elems)
		return -ENOMEM;
	ieee80211_determine_conn_mode(sdata, sband, elems, req_flags, conn);
	ret = ieee80211_chandef_from_elems_sdata(sdata, local, bss->channel,
						 elems, conn, &chanreq.oper);
	n80211_bss_elems_free(elems);
	if (ret) {
		sdata_info(sdata, "no usable channel for %pM\n", bss->bssid);
		return ret;
	}
	/* the channel of an existing connection stays as it is */
	if (rcu_access_pointer(sdata->vif.bss_conf.chanctx_conf) &&
	    cfg80211_chandef_identical(&sdata->deflink.chanreq.oper,
				       &chanreq.oper)) {
		*chandef_out = chanreq.oper;
		return 0;
	}
	sdata->deflink.mgd.conn = *conn;
	ret = ieee80211_link_use_channel(&sdata->deflink, &chanreq,
					 IEEE80211_CHANCTX_SHARED);
	/* A context shared on an incompatible channel (80+80 and 160 on
	 * the same control channel, say): try narrower, down to 20 MHz
	 * without HT. */
	while (ret && chanreq.oper.width != NL80211_CHAN_WIDTH_20_NOHT) {
		ieee80211_chandef_downgrade_n80211(&chanreq.oper, conn);
		sdata->deflink.mgd.conn = *conn;
		ret = ieee80211_link_use_channel(&sdata->deflink, &chanreq,
						 IEEE80211_CHANCTX_SHARED);
	}
	if (ret) {
		sdata_info(sdata, "failed to use channel %d MHz (%d)\n",
			   chanreq.oper.chan->center_freq, ret);
		return ret;
	}
	*chandef_out = chanreq.oper;
	return 0;
}

/* The AP's rates for our link and its station, from the BSS as the scan
 * saw it: the rates both sides have, the basic rate set (the lowest
 * shared rate when the AP marks none basic) and whether the 2.4 GHz BSS
 * runs rates above 11 Mbit/s (11g timing for the EDCA defaults). */
static int n80211_mgd_setup_link_sta(struct ieee80211_link_data *link,
				     struct sta_info *sta,
				     struct cfg80211_bss *cbss)
{
	struct ieee80211_sub_if_data *sdata = link->sdata;
	struct ieee80211_supported_band *sband;
	struct ieee802_11_elems *elems;
	u32 rates = 0, basic_rates = 0;
	bool above_11mbit = false;
	int min_rate = INT_MAX, min_idx = -1;
	int i, j;

	if (cbss->channel->band == NL80211_BAND_S1GHZ)
		return 0; /* no basic rates on S1G */
	sband = sdata->local->hw.wiphy->bands[cbss->channel->band];
	if (!sband)
		return -EINVAL;
	elems = n80211_bss_elems(cbss);
	if (!elems)
		return -ENOMEM;
	for (i = 0; i < elems->supp_rates_len + elems->ext_supp_rates_len;
	     i++) {
		u8 r = i < elems->supp_rates_len ?
			       elems->supp_rates[i] :
			       elems->ext_supp_rates[i - elems->supp_rates_len];
		int rate = r & 0x7f; /* 500 kbit/s units */
		bool basic = r & 0x80;

		if (rate * 5 > 110)
			above_11mbit = true;
		/* membership selectors share the basic bit; no rates */
		if (basic && rate >= BSS_MEMBERSHIP_SELECTOR_MIN)
			continue;
		for (j = 0; j < sband->n_bitrates; j++) {
			if (DIV_ROUND_UP(sband->bitrates[j].bitrate, 5) != rate)
				continue;
			rates |= BIT(j);
			if (basic)
				basic_rates |= BIT(j);
			if (rate * 5 < min_rate) {
				min_rate = rate * 5;
				min_idx = j;
			}
			break;
		}
	}
	n80211_bss_elems_free(elems);
	if (min_idx < 0) {
		sdata_info(sdata, "No legacy rates in association response\n");
		return -EINVAL;
	}
	if (!basic_rates) {
		sdata_info(sdata, "No basic rates, using min rate instead\n");
		basic_rates = BIT(min_idx);
	}
	if (rates)
		sta->sta.deflink.supp_rates[cbss->channel->band] = rates;
	link->conf->basic_rates = basic_rates;
	link->operating_11g_mode = sband->band == NL80211_BAND_2GHZ &&
				   above_11mbit;
	return 0;
}

/* The AP's station entry and the channel, for authentication (and for an
 * association without one).  Everything the driver builds its link from
 * is in place before the channel: the BSSID, the basic rates and the
 * beacon timing (the driver is told about them only afterwards, since it
 * may need the channel to apply them), then the station. */
static int ieee80211_prep_connection(struct ieee80211_sub_if_data *sdata,
				     struct cfg80211_bss *bss, bool assoc,
				     u32 req_flags)
{
	struct ieee80211_local *local = sdata->local;
	struct ieee80211_if_managed *ifmgd = &sdata->u.mgd;
	struct ieee80211_link_data *link = &sdata->deflink;
	struct ieee80211_bss *ibss = (void *)bss->priv;
	struct ieee80211_conn_settings conn = {
		.mode = IEEE80211_CONN_MODE_EHT,
		.bw_limit = IEEE80211_CONN_BW_LIMIT_320,
	};
	struct cfg80211_chan_def chandef;
	struct sta_info *new_sta = NULL;
	bool have_sta;
	int err;

	lockdep_assert_wiphy(local->hw.wiphy);
	if (WARN_ON(!ifmgd->auth_data && !ifmgd->assoc_data))
		return -EINVAL;
	rcu_read_lock();
	have_sta = sta_info_get(sdata, bss->bssid);
	rcu_read_unlock();
	if (!have_sta) {
		const struct cfg80211_bss_ies *ies;

		new_sta = sta_info_alloc(sdata, bss->bssid, GFP_KERNEL);
		if (!new_sta)
			return -ENOMEM;
		err = n80211_mgd_setup_link_sta(link, new_sta, bss);
		if (err) {
			sta_info_free(local, new_sta);
			return err;
		}
		memcpy(link->mgd.bssid, bss->bssid, ETH_ALEN);
		memcpy(ifmgd->bssid, bss->bssid, ETH_ALEN);
		/* the timing: beacon interval, TSF and DTIM count of the
		 * newest beacon (or probe response) */
		link->conf->beacon_int = bss->beacon_interval;
		rcu_read_lock();
		ies = rcu_dereference(bss->beacon_ies);
		if (ies) {
			u8 dtim_period;

			link->conf->sync_tsf = ies->tsf;
			link->conf->sync_device_ts = ibss->device_ts_beacon;
			n80211_get_dtim(ies, &link->conf->sync_dtim_count,
					&dtim_period);
		} else if (!ieee80211_hw_check(&local->hw,
					       TIMING_BEACON_ONLY) &&
			   (ies = rcu_dereference(bss->proberesp_ies))) {
			link->conf->sync_tsf = ies->tsf;
			link->conf->sync_device_ts = ibss->device_ts_presp;
			link->conf->sync_dtim_count = 0;
		} else {
			link->conf->sync_tsf = 0;
			link->conf->sync_device_ts = 0;
			link->conf->sync_dtim_count = 0;
		}
		rcu_read_unlock();
	} else {
		WARN_ON_ONCE(!ether_addr_equal(link->mgd.bssid, bss->bssid));
	}
	err = ieee80211_prep_channel(sdata, bss, req_flags, &conn, &chandef);
	if (err) {
		if (new_sta)
			sta_info_free(local, new_sta);
		return err;
	}
	if (new_sta) {
		/* the BSSID, basic rates and timing set up above */
		ieee80211_link_info_change_notify(sdata, link,
						  BSS_CHANGED_BSSID |
						  BSS_CHANGED_BASIC_RATES |
						  BSS_CHANGED_BEACON_INT);
		if (assoc)
			sta_info_pre_move_state(new_sta, IEEE80211_STA_AUTH);
		err = sta_info_insert(new_sta);
		new_sta = NULL;
		if (err) {
			sdata_info(sdata, "failed to insert STA entry for the AP (error %d)\n",
				   err);
			ieee80211_link_release_channel(link);
			return err;
		}
	}
	/* nothing may disturb the connection: no scan */
	if (local->scanning)
		ieee80211_scan_cancel(local);
	return 0;
}

/* ===========================================================================
 * Authentication
 * ======================================================================== */

static int ieee80211_auth(struct ieee80211_sub_if_data *sdata)
{
	struct ieee80211_local *local = sdata->local;
	struct ieee80211_mgd_auth_data *auth_data = sdata->u.mgd.auth_data;
	u32 tx_flags = 0;
	u16 trans = 1;
	u16 status = 0;
	struct ieee80211_prep_tx_info info = {
		.subtype = IEEE80211_STYPE_AUTH,
		.link_id = -1,
	};

	lockdep_assert_wiphy(local->hw.wiphy);
	if (WARN_ON_ONCE(!auth_data))
		return -EINVAL;
	auth_data->tries++;
	if (auth_data->tries > IEEE80211_AUTH_MAX_TRIES) {
		sdata_info(sdata, "authentication with %pM timed out\n",
			   auth_data->ap_addr);
		/* Most likely AP is not in the range so remove the bss
		 * struct for that AP. */
		cfg80211_unlink_bss(local->hw.wiphy, auth_data->bss);
		return -ETIMEDOUT;
	}
	if (auth_data->algorithm == WLAN_AUTH_SAE)
		info.duration = jiffies_to_msecs(IEEE80211_AUTH_TIMEOUT_SAE);
	drv_mgd_prepare_tx(local, sdata, &info);
	sdata_info(sdata, "send auth to %pM (try %d/%d)\n",
		   auth_data->ap_addr, auth_data->tries,
		   IEEE80211_AUTH_MAX_TRIES);
	auth_data->expected_transaction = 2;
	if (auth_data->algorithm == WLAN_AUTH_SAE) {
		trans = auth_data->sae_trans;
		status = auth_data->sae_status;
		auth_data->expected_transaction = trans;
	}
	if (ieee80211_hw_check(&local->hw, REPORTS_TX_ACK_STATUS))
		tx_flags = IEEE80211_TX_CTL_REQ_TX_STATUS |
			   IEEE80211_TX_INTFL_MLME_CONN_TX;
	ieee80211_send_auth(sdata, trans, auth_data->algorithm, status,
			    auth_data->data, auth_data->data_len,
			    auth_data->ap_addr, auth_data->ap_addr, NULL, 0, 0,
			    tx_flags);
	if (tx_flags == 0) {
		if (auth_data->algorithm == WLAN_AUTH_SAE)
			auth_data->timeout = jiffies +
					     IEEE80211_AUTH_TIMEOUT_SAE;
		else
			auth_data->timeout = jiffies + IEEE80211_AUTH_TIMEOUT;
	} else {
		auth_data->timeout =
			round_jiffies_up(jiffies + IEEE80211_AUTH_TIMEOUT_LONG);
	}
	auth_data->timeout_started = true;
	run_again(sdata, auth_data->timeout);
	return 0;
}

static void ieee80211_destroy_auth_data(struct ieee80211_sub_if_data *sdata,
					bool assoc)
{
	struct ieee80211_mgd_auth_data *auth_data = sdata->u.mgd.auth_data;

	lockdep_assert_wiphy(sdata->local->hw.wiphy);
	if (!assoc) {
		/* we are not authenticated yet, the only timer that could be
		 * running is the timeout for the authentication response
		 * which is not relevant anymore. */
		timer_delete_sync(&sdata->u.mgd.timer);
		sta_info_destroy_addr(sdata, auth_data->ap_addr);
		/* other links are destroyed */
		eth_zero_addr(sdata->deflink.mgd.bssid);
		eth_zero_addr(sdata->u.mgd.bssid);
		ieee80211_link_info_change_notify(sdata, &sdata->deflink,
						  BSS_CHANGED_BSSID);
		sdata->u.mgd.flags = 0;
		ieee80211_link_release_channel(&sdata->deflink);
	}
	cfg80211_put_bss(sdata->local->hw.wiphy, auth_data->bss);
	kfree_sensitive(auth_data);
	sdata->u.mgd.auth_data = NULL;
}

int ieee80211_mgd_auth(struct ieee80211_sub_if_data *sdata,
		       struct cfg80211_auth_request *req)
{
	struct ieee80211_local *local = sdata->local;
	struct ieee80211_if_managed *ifmgd = &sdata->u.mgd;
	struct ieee80211_mgd_auth_data *auth_data;
	u16 auth_alg;
	int err;
	bool cont_auth;

	lockdep_assert_wiphy(local->hw.wiphy);
	if (req->link_id >= 0 || req->ap_mld_addr)
		return -EOPNOTSUPP; /* MLO is not supported */
	/* prepare auth data structure */
	switch (req->auth_type) {
	case NL80211_AUTHTYPE_OPEN_SYSTEM:
		auth_alg = WLAN_AUTH_OPEN;
		break;
	case NL80211_AUTHTYPE_SHARED_KEY:
		/* WEP shared key: not offered (no supplicant here uses it) */
		return -EOPNOTSUPP;
	case NL80211_AUTHTYPE_FT:
		auth_alg = WLAN_AUTH_FT;
		break;
	case NL80211_AUTHTYPE_NETWORK_EAP:
		auth_alg = WLAN_AUTH_LEAP;
		break;
	case NL80211_AUTHTYPE_SAE:
		auth_alg = WLAN_AUTH_SAE;
		break;
	default:
		/* FILS: not offered */
		return -EOPNOTSUPP;
	}
	if (ifmgd->assoc_data)
		return -EBUSY;
	if (req->ie_len > 2048 || req->auth_data_len > 2048)
		return -EINVAL;
	auth_data = kzalloc(sizeof(*auth_data) + req->auth_data_len +
				    req->ie_len,
			    GFP_KERNEL);
	if (!auth_data)
		return -ENOMEM;
	memcpy(auth_data->ap_addr, req->bss->bssid, ETH_ALEN);
	auth_data->bss = req->bss;
	auth_data->data = auth_data->ie + req->ie_len;
	if (req->auth_data_len >= 4) {
		if (req->auth_type == NL80211_AUTHTYPE_SAE) {
			__le16 *pos = (__le16 *)req->auth_data;

			auth_data->sae_trans = le16_to_cpu(pos[0]);
			auth_data->sae_status = le16_to_cpu(pos[1]);
		}
		memcpy(auth_data->data, req->auth_data + 4,
		       req->auth_data_len - 4);
		auth_data->data_len += req->auth_data_len - 4;
	} else if (req->auth_type == NL80211_AUTHTYPE_SAE) {
		kfree(auth_data);
		return -EINVAL;
	}
	/* Support both the user space provided IEs and the extra data for
	 * the authentication frame (FT IEs go after the data). */
	if (req->ie && req->ie_len) {
		memcpy(&auth_data->data[auth_data->data_len], req->ie,
		       req->ie_len);
		auth_data->data_len += req->ie_len;
	}
	auth_data->algorithm = auth_alg;

	/* if we're already authenticating with this AP for SAE, continue */
	cont_auth = ifmgd->auth_data && req->bss == ifmgd->auth_data->bss;
	if (cont_auth && req->auth_type == NL80211_AUTHTYPE_SAE) {
		/* the SAE confirm step of the same authentication */
		auth_data->peer_confirmed = ifmgd->auth_data->peer_confirmed;
		cfg80211_ref_bss(local->hw.wiphy, auth_data->bss);
		cfg80211_put_bss(local->hw.wiphy, ifmgd->auth_data->bss);
		kfree_sensitive(ifmgd->auth_data);
		ifmgd->auth_data = auth_data;
		auth_data->tries = 0;
		err = ieee80211_auth(sdata);
		if (err) {
			ieee80211_destroy_auth_data(sdata, false);
			return err;
		}
		return 0;
	}

	if (ifmgd->auth_data)
		ieee80211_destroy_auth_data(sdata, false);

	/* a connection to another AP ends (user space roams: deauth) */
	if (ieee80211_sta_associated(sdata)) {
		u8 frame_buf[IEEE80211_DEAUTH_FRAME_LEN];

		sdata_info(sdata, "disconnect from AP %pM for new auth to %pM\n",
			   sdata->deflink.mgd.bssid, auth_data->ap_addr);
		ieee80211_set_disassoc(sdata, IEEE80211_STYPE_DEAUTH,
				       WLAN_REASON_UNSPECIFIED, false,
				       frame_buf);
		ieee80211_report_disconnect(sdata, frame_buf,
					    sizeof(frame_buf), true,
					    WLAN_REASON_UNSPECIFIED, false);
	}

	cfg80211_ref_bss(local->hw.wiphy, auth_data->bss);
	ifmgd->auth_data = auth_data;
	err = ieee80211_prep_connection(sdata, req->bss, false, 0);
	if (err)
		goto err_clear;
	err = ieee80211_auth(sdata);
	if (err) {
		sta_info_destroy_addr(sdata, req->bss->bssid);
		goto err_clear;
	}
	/* auth_data keeps its own hold on the BSS */
	return 0;

 err_clear:
	eth_zero_addr(sdata->deflink.mgd.bssid);
	eth_zero_addr(ifmgd->bssid);
	ieee80211_link_info_change_notify(sdata, &sdata->deflink,
					  BSS_CHANGED_BSSID);
	ifmgd->auth_data = NULL;
	ieee80211_link_release_channel(&sdata->deflink);
	cfg80211_put_bss(local->hw.wiphy, auth_data->bss);
	kfree_sensitive(auth_data);
	return err;
}

static void ieee80211_rx_mgmt_auth(struct ieee80211_sub_if_data *sdata,
				   struct ieee80211_mgmt *mgmt, size_t len)
{
	struct ieee80211_if_managed *ifmgd = &sdata->u.mgd;
	u16 auth_alg, auth_transaction, status_code;
	struct ieee80211_event event = {
		.type = MLME_EVENT,
		.u.mlme.data = AUTH_EVENT,
	};
	struct ieee80211_prep_tx_info info = {
		.subtype = IEEE80211_STYPE_AUTH,
		.link_id = -1,
	};

	lockdep_assert_wiphy(sdata->local->hw.wiphy);
	if (len < 24 + 6)
		return;
	if (!ifmgd->auth_data || ifmgd->auth_data->done)
		return;
	if (!ether_addr_equal(ifmgd->auth_data->ap_addr, mgmt->bssid))
		return;
	auth_alg = le16_to_cpu(mgmt->u.auth.auth_alg);
	auth_transaction = le16_to_cpu(mgmt->u.auth.auth_transaction);
	status_code = le16_to_cpu(mgmt->u.auth.status_code);

	info.success = !status_code;
	if (auth_alg != ifmgd->auth_data->algorithm ||
	    (auth_alg != WLAN_AUTH_SAE &&
	     auth_transaction != ifmgd->auth_data->expected_transaction) ||
	    (auth_alg == WLAN_AUTH_SAE &&
	     (auth_transaction < ifmgd->auth_data->expected_transaction ||
	      auth_transaction > 2))) {
		sdata_info(sdata, "%pM unexpected authentication state: alg %d (expected %d) transact %d (expected %d)\n",
			   mgmt->sa, auth_alg, ifmgd->auth_data->algorithm,
			   auth_transaction,
			   ifmgd->auth_data->expected_transaction);
		goto notify_driver;
	}

	if (status_code != WLAN_STATUS_SUCCESS) {
		cfg80211_rx_mlme_mgmt(sdata->dev, (u8 *)mgmt, len);
		if (auth_alg == WLAN_AUTH_SAE &&
		    (status_code == WLAN_STATUS_ANTI_CLOG_REQUIRED ||
		     (auth_transaction == 1 &&
		      (status_code == WLAN_STATUS_SAE_HASH_TO_ELEMENT ||
		       status_code == WLAN_STATUS_SAE_PK)))) {
			/* waiting for userspace now */
			ifmgd->auth_data->waiting = true;
			ifmgd->auth_data->timeout =
				jiffies + IEEE80211_AUTH_WAIT_SAE_RETRY;
			ifmgd->auth_data->timeout_started = true;
			run_again(sdata, ifmgd->auth_data->timeout);
			goto notify_driver;
		}
		sdata_info(sdata, "%pM denied authentication (status %d)\n",
			   mgmt->sa, status_code);
		ieee80211_destroy_auth_data(sdata, false);
		event.u.mlme.status = MLME_DENIED;
		event.u.mlme.reason = status_code;
		drv_event_callback(sdata->local, sdata, &event);
		goto notify_driver;
	}

	switch (ifmgd->auth_data->algorithm) {
	case WLAN_AUTH_OPEN:
	case WLAN_AUTH_LEAP:
	case WLAN_AUTH_FT:
	case WLAN_AUTH_SAE:
		break;
	default:
		WARN_ONCE(1, "invalid auth alg %d", ifmgd->auth_data->algorithm);
		goto notify_driver;
	}

	event.u.mlme.status = MLME_SUCCESS;
	info.success = 1;
	drv_event_callback(sdata->local, sdata, &event);
	if (ifmgd->auth_data->algorithm != WLAN_AUTH_SAE ||
	    (auth_transaction == 2 &&
	     ifmgd->auth_data->expected_transaction == 2)) {
		struct sta_info *sta;

		sdata_info(sdata, "authenticated\n");
		ifmgd->auth_data->done = true;
		ifmgd->auth_data->timeout = jiffies + IEEE80211_AUTH_WAIT_ASSOC;
		ifmgd->auth_data->timeout_started = true;
		run_again(sdata, ifmgd->auth_data->timeout);
		/* move station state to auth */
		sta = sta_info_get(sdata, ifmgd->auth_data->ap_addr);
		if (!sta) {
			WARN_ONCE(1, "%s: STA %pM not found", sdata->name,
				  ifmgd->auth_data->ap_addr);
			goto out_err;
		}
		if (sta_info_move_state(sta, IEEE80211_STA_AUTH)) {
			sdata_info(sdata, "failed moving %pM to auth\n",
				   ifmgd->auth_data->ap_addr);
			goto out_err;
		}
	} else if (ifmgd->auth_data->algorithm == WLAN_AUTH_SAE &&
		   auth_transaction == 2) {
		sdata_info(sdata, "SAE peer confirmed\n");
		ifmgd->auth_data->peer_confirmed = true;
	} else {
		/* SAE commit from the AP: user space answers with confirm */
		ifmgd->auth_data->waiting = true;
		ifmgd->auth_data->timeout = jiffies + IEEE80211_AUTH_WAIT_SAE_RETRY;
		ifmgd->auth_data->timeout_started = true;
		run_again(sdata, ifmgd->auth_data->timeout);
	}
	cfg80211_rx_mlme_mgmt(sdata->dev, (u8 *)mgmt, len);
notify_driver:
	drv_mgd_complete_tx(sdata->local, sdata, &info);
	return;
 out_err:
	eth_zero_addr(sdata->deflink.mgd.bssid);
	ieee80211_link_info_change_notify(sdata, &sdata->deflink,
					  BSS_CHANGED_BSSID);
	ieee80211_destroy_auth_data(sdata, false);
	drv_mgd_complete_tx(sdata->local, sdata, &info);
}

/* ===========================================================================
 * Association
 * ======================================================================== */

static size_t n80211_add_user_ies(u8 **pos, const u8 *ie, size_t ie_len,
				  size_t offset, const u8 *ids, int n_ids)
{
	size_t noffset;

	if (!ie || !ie_len)
		return offset;
	noffset = ieee80211_ie_split(ie, ie_len, ids, n_ids, offset);
	if (noffset > offset) {
		memcpy(*pos, ie + offset, noffset - offset);
		*pos += noffset - offset;
	}
	return noffset;
}

static int ieee80211_send_assoc(struct ieee80211_sub_if_data *sdata)
{
	struct ieee80211_local *local = sdata->local;
	struct ieee80211_if_managed *ifmgd = &sdata->u.mgd;
	struct ieee80211_mgd_assoc_data *assoc_data = ifmgd->assoc_data;
	struct ieee80211_supported_band *sband;
	struct ieee80211_mgmt *mgmt;
	struct ieee80211_channel *chan = assoc_data->bss->channel;
	const struct ieee80211_sta_he_cap *he;
	const struct ieee80211_sta_eht_cap *eht;
	sk_buff_t *skb;
	u8 *pos, *ie_start, *end;
	size_t offset = 0, size;
	u16 capab = WLAN_CAPABILITY_ESS;
	u32 rates = 0;
	struct element *ext_capa = NULL;
	struct ieee80211_prep_tx_info info = {
		.subtype = IEEE80211_STYPE_ASSOC_REQ,
		.link_id = -1,
	};

	lockdep_assert_wiphy(local->hw.wiphy);
	sband = local->hw.wiphy->bands[chan->band];
	if (WARN_ON(!sband))
		return -EINVAL;
	size = local->hw.extra_tx_headroom + sizeof(*mgmt) + /* bit too much */
	       2 + assoc_data->ssid_len + /* SSID */
	       4 + sband->n_bitrates + /* (ext) supp rates */
	       4 + /* power capability */
	       2 + 2 * sband->n_channels + /* supported channels */
	       2 + sizeof(struct ieee80211_ht_cap) + /* HT */
	       2 + sizeof(struct ieee80211_vht_cap) + /* VHT */
	       2 + 1 + 255 + /* HE (upper bound) */
	       2 + 1 + 255 + /* EHT (upper bound) */
	       2 + 1 + sizeof(struct ieee80211_he_6ghz_capa) +
	       assoc_data->ie_len + /* extra IEs */
	       9 + 64; /* WMM, slack */
	skb = alloc_skb(size, GFP_KERNEL);
	if (!skb)
		return -ENOMEM;
	skb_reserve(skb, local->hw.extra_tx_headroom);

	if (sband->band == NL80211_BAND_2GHZ) {
		capab |= WLAN_CAPABILITY_SHORT_SLOT_TIME;
		capab |= WLAN_CAPABILITY_SHORT_PREAMBLE;
	}
	if ((assoc_data->capability & WLAN_CAPABILITY_PRIVACY) ||
	    assoc_data->ie_len)
		capab |= WLAN_CAPABILITY_PRIVACY & assoc_data->capability;
	if (assoc_data->capability & WLAN_CAPABILITY_SPECTRUM_MGMT &&
	    ieee80211_hw_check(&local->hw, SPECTRUM_MGMT))
		capab |= WLAN_CAPABILITY_SPECTRUM_MGMT;
	if (ifmgd->flags & IEEE80211_STA_ENABLE_RRM)
		capab |= WLAN_CAPABILITY_RADIO_MEASURE;

	/* user space's extended capabilities (our copy, writable) */
	if (assoc_data->ie_len)
		ext_capa = (struct element *)cfg80211_find_elem(WLAN_EID_EXT_CAPABILITY,
								 assoc_data->ie,
								 assoc_data->ie_len);
	/* multiple BSSID support towards an HE AP, for drivers that offer
	 * it only there */
	if (ieee80211_hw_check(&local->hw, SUPPORTS_ONLY_HE_MULTI_BSSID) &&
	    assoc_data->conn.mode >= IEEE80211_CONN_MODE_HE &&
	    ext_capa && ext_capa->datalen >= 3)
		ext_capa->data[2] |= WLAN_EXT_CAPA3_MULTI_BSSID_SUPPORT;

	mgmt = skb_put_zero(skb, 24);
	memcpy(mgmt->da, assoc_data->ap_addr, ETH_ALEN);
	memcpy(mgmt->sa, sdata->vif.addr, ETH_ALEN);
	memcpy(mgmt->bssid, assoc_data->ap_addr, ETH_ALEN);
	if (!is_zero_ether_addr(assoc_data->prev_ap_addr)) {
		skb_put(skb, 10);
		mgmt->frame_control = cpu_to_le16(IEEE80211_FTYPE_MGMT |
						  IEEE80211_STYPE_REASSOC_REQ);
		mgmt->u.reassoc_req.capab_info = cpu_to_le16(capab);
		mgmt->u.reassoc_req.listen_interval =
			cpu_to_le16(local->hw.conf.listen_interval);
		memcpy(mgmt->u.reassoc_req.current_ap,
		       assoc_data->prev_ap_addr, ETH_ALEN);
		info.subtype = IEEE80211_STYPE_REASSOC_REQ;
	} else {
		skb_put(skb, 4);
		mgmt->frame_control = cpu_to_le16(IEEE80211_FTYPE_MGMT |
						  IEEE80211_STYPE_ASSOC_REQ);
		mgmt->u.assoc_req.capab_info = cpu_to_le16(capab);
		mgmt->u.assoc_req.listen_interval =
			cpu_to_le16(local->hw.conf.listen_interval);
	}
	ie_start = pos = skb_tail_pointer(skb);
	end = skb->end;

	/* SSID */
	*pos++ = WLAN_EID_SSID;
	*pos++ = assoc_data->ssid_len;
	memcpy(pos, assoc_data->ssid, assoc_data->ssid_len);
	pos += assoc_data->ssid_len;

	/* supported rates: all of ours the AP has (or all) */
	{
		struct sta_info *sta;

		rcu_read_lock();
		sta = sta_info_get(sdata, assoc_data->ap_addr);
		if (sta)
			rates = sta->sta.deflink.supp_rates[chan->band];
		rcu_read_unlock();
	}
	{
		int count = 0, i;
		u8 *len_pos;

		if (!rates)
			rates = (u32)((1ULL << sband->n_bitrates) - 1);
		*pos++ = WLAN_EID_SUPP_RATES;
		len_pos = pos++;
		for (i = 0; i < sband->n_bitrates && count < 8; i++) {
			if (!(rates & BIT(i)))
				continue;
			*pos++ = (u8)DIV_ROUND_UP(sband->bitrates[i].bitrate, 5);
			count++;
		}
		*len_pos = (u8)count;
		if (i < sband->n_bitrates) {
			u8 *ext_len;
			int ext = 0;

			*pos++ = WLAN_EID_EXT_SUPP_RATES;
			ext_len = pos++;
			for (; i < sband->n_bitrates; i++) {
				if (!(rates & BIT(i)))
					continue;
				*pos++ = (u8)DIV_ROUND_UP(sband->bitrates[i].bitrate,
							  5);
				ext++;
			}
			if (ext)
				*ext_len = (u8)ext;
			else
				pos -= 2;
		}
	}

	/* our transmit power range (spectrum management, radio
	 * measurement) and, for spectrum management, our channels (on 6 GHz
	 * not when extended channel switching is offered) */
	if (capab & (WLAN_CAPABILITY_SPECTRUM_MGMT |
		     WLAN_CAPABILITY_RADIO_MEASURE)) {
		*pos++ = WLAN_EID_PWR_CAPABILITY;
		*pos++ = 2;
		*pos++ = 0; /* min tx power */
		*pos++ = (u8)chan->max_power; /* max tx power */
	}
	if (capab & WLAN_CAPABILITY_SPECTRUM_MGMT &&
	    (sband->band != NL80211_BAND_6GHZ || !ext_capa ||
	     ext_capa->datalen < 1 ||
	     !(ext_capa->data[0] & WLAN_EXT_CAPA1_EXT_CHANNEL_SWITCHING))) {
		*pos++ = WLAN_EID_SUPPORTED_CHANNELS;
		*pos++ = (u8)(2 * sband->n_channels);
		for (int i = 0; i < sband->n_channels; i++) {
			*pos++ = (u8)ieee80211_frequency_to_channel(
				(int)sband->channels[i].center_freq);
			*pos++ = 1; /* one channel in the subband */
		}
	}

	/* user IEs that go before HT capabilities */
	{
		static const u8 before_ht[] = {
			WLAN_EID_SSID, WLAN_EID_SUPP_RATES,
			WLAN_EID_EXT_SUPP_RATES, WLAN_EID_PWR_CAPABILITY,
			WLAN_EID_SUPPORTED_CHANNELS, WLAN_EID_RSN,
			WLAN_EID_QOS_CAPA, WLAN_EID_RRM_ENABLED_CAPABILITIES,
			WLAN_EID_MOBILITY_DOMAIN,
			WLAN_EID_FAST_BSS_TRANSITION, /* reassoc only */
			WLAN_EID_RIC_DATA, /* reassoc only */
			WLAN_EID_SUPPORTED_REGULATORY_CLASSES,
		};

		offset = n80211_add_user_ies(&pos, assoc_data->ie,
					     assoc_data->ie_len, 0, before_ht,
					     ARRAY_SIZE(before_ht));
	}

	if (assoc_data->conn.mode >= IEEE80211_CONN_MODE_HT &&
	    sband->ht_cap.ht_supported) {
		struct ieee80211_sta_ht_cap ht_cap = sband->ht_cap;
		u16 cap = ht_cap.cap;

		/* no 40 MHz capability on a 20 MHz connection */
		if (assoc_data->conn.bw_limit < IEEE80211_CONN_BW_LIMIT_40)
			cap &= ~(IEEE80211_HT_CAP_SUP_WIDTH_20_40 |
				 IEEE80211_HT_CAP_SGI_40);
		/* our SM power save mode as it is now (the AP sends us as
		 * many streams as it says) */
		cap &= ~IEEE80211_HT_CAP_SM_PS;
		switch (sdata->deflink.smps_mode) {
		case IEEE80211_SMPS_STATIC:
			cap |= WLAN_HT_CAP_SM_PS_STATIC <<
			       IEEE80211_HT_CAP_SM_PS_SHIFT;
			break;
		case IEEE80211_SMPS_DYNAMIC:
			cap |= WLAN_HT_CAP_SM_PS_DYNAMIC <<
			       IEEE80211_HT_CAP_SM_PS_SHIFT;
			break;
		default:
			cap |= WLAN_HT_CAP_SM_PS_DISABLED <<
			       IEEE80211_HT_CAP_SM_PS_SHIFT;
			break;
		}
		pos = ieee80211_ie_build_ht_cap(pos, &ht_cap, cap);
	}

	/* user IEs before VHT capabilities */
	{
		static const u8 before_vht[] = {
			WLAN_EID_BSS_COEX_2040, WLAN_EID_EXT_CAPABILITY,
			WLAN_EID_QOS_TRAFFIC_CAPA, WLAN_EID_TIM_BCAST_REQ,
			WLAN_EID_INTERWORKING,
		};

		offset = n80211_add_user_ies(&pos, assoc_data->ie,
					     assoc_data->ie_len, offset,
					     before_vht, ARRAY_SIZE(before_vht));
	}

	if (assoc_data->conn.mode >= IEEE80211_CONN_MODE_VHT &&
	    sband->vht_cap.vht_supported && sband->band != NL80211_BAND_2GHZ)
		pos = ieee80211_ie_build_vht_cap(pos, &sband->vht_cap,
						 sband->vht_cap.cap);

	he = ieee80211_get_he_iftype_cap_vif(sband, &sdata->vif);
	if (assoc_data->conn.mode >= IEEE80211_CONN_MODE_HE && he &&
	    he->has_he) {
		enum ieee80211_sta_rx_bandwidth bw = IEEE80211_STA_RX_BW_320;

		if (assoc_data->conn.bw_limit < IEEE80211_CONN_BW_LIMIT_160)
			bw = IEEE80211_STA_RX_BW_80;
		pos = ieee80211_ie_build_he_cap(pos, he, end, bw);
		if (sband->band == NL80211_BAND_6GHZ && sband->iftype_data &&
		    end - pos >= 5) {
			u16 capa6 = le16_to_cpu(sband->iftype_data[0].he_6ghz_capa.capa);

			pos = ieee80211_ie_build_he_6ghz_cap(pos, capa6);
		}
	}
	eht = ieee80211_get_eht_iftype_cap_vif(sband, &sdata->vif);
	if (assoc_data->conn.mode >= IEEE80211_CONN_MODE_EHT && eht &&
	    eht->has_eht && he && he->has_he)
		pos = ieee80211_ie_build_eht_cap(pos, he, eht, end);

	/* the rest of the user IEs */
	if (assoc_data->ie_len && offset < assoc_data->ie_len) {
		memcpy(pos, assoc_data->ie + offset,
		       assoc_data->ie_len - offset);
		pos += assoc_data->ie_len - offset;
	}
	if (assoc_data->wmm) {
		u8 qosinfo = 0;

		if (assoc_data->uapsd) {
			qosinfo = local->hw.uapsd_queues;
			qosinfo |= (local->hw.uapsd_max_sp_len <<
				    IEEE80211_WMM_IE_STA_QOSINFO_SP_SHIFT);
		}
		pos = ieee80211_add_wmm_info_ie(pos, qosinfo);
	}
	skb_put(skb, (unsigned int)(pos - ie_start));

	/* keep the request's body for the association result */
	kfree(assoc_data->req_ies);
	assoc_data->req_ies_len = (size_t)(pos - ie_start);
	assoc_data->req_ies = kmemdup(ie_start, assoc_data->req_ies_len,
				      GFP_ATOMIC);
	if (!assoc_data->req_ies)
		assoc_data->req_ies_len = 0;

	drv_mgd_prepare_tx(local, sdata, &info);
	IEEE80211_SKB_CB(skb)->flags |= IEEE80211_TX_INTFL_DONT_ENCRYPT;
	if (ieee80211_hw_check(&local->hw, REPORTS_TX_ACK_STATUS))
		IEEE80211_SKB_CB(skb)->flags |= IEEE80211_TX_CTL_REQ_TX_STATUS |
						IEEE80211_TX_INTFL_MLME_CONN_TX;
	ieee80211_tx_skb(sdata, skb);
	return 0;
}

static int ieee80211_do_assoc(struct ieee80211_sub_if_data *sdata)
{
	struct ieee80211_mgd_assoc_data *assoc_data = sdata->u.mgd.assoc_data;
	struct ieee80211_local *local = sdata->local;
	int ret;

	lockdep_assert_wiphy(local->hw.wiphy);
	assoc_data->tries++;
	if (assoc_data->tries > IEEE80211_ASSOC_MAX_TRIES) {
		sdata_info(sdata, "association with %pM timed out\n",
			   assoc_data->ap_addr);
		/* Most likely AP is not in the range so remove the bss
		 * struct for that AP. */
		cfg80211_unlink_bss(local->hw.wiphy, assoc_data->bss);
		return -ETIMEDOUT;
	}
	sdata_info(sdata, "associate with %pM (try %d/%d)\n",
		   assoc_data->ap_addr, assoc_data->tries,
		   IEEE80211_ASSOC_MAX_TRIES);
	ret = ieee80211_send_assoc(sdata);
	if (ret)
		return ret;
	if (!ieee80211_hw_check(&local->hw, REPORTS_TX_ACK_STATUS)) {
		assoc_data->timeout = jiffies + IEEE80211_ASSOC_TIMEOUT;
		assoc_data->timeout_started = true;
		run_again(sdata, assoc_data->timeout);
	} else {
		assoc_data->timeout =
			round_jiffies_up(jiffies + IEEE80211_ASSOC_TIMEOUT_LONG);
		assoc_data->timeout_started = true;
		run_again(sdata, assoc_data->timeout);
	}
	return 0;
}

static void ieee80211_destroy_assoc_data(struct ieee80211_sub_if_data *sdata,
					 bool success, bool abandon)
{
	struct ieee80211_mgd_assoc_data *assoc_data = sdata->u.mgd.assoc_data;

	lockdep_assert_wiphy(sdata->local->hw.wiphy);
	if (!success) {
		/* we are not associated yet, the only timer that could be
		 * running is the timeout for the association response which
		 * which is not relevant anymore. */
		timer_delete_sync(&sdata->u.mgd.timer);
		sta_info_destroy_addr(sdata, assoc_data->ap_addr);
		eth_zero_addr(sdata->deflink.mgd.bssid);
		eth_zero_addr(sdata->u.mgd.bssid);
		ieee80211_link_info_change_notify(sdata, &sdata->deflink,
						  BSS_CHANGED_BSSID);
		sdata->u.mgd.flags = 0;
		sdata->vif.bss_conf.mu_mimo_owner = false;
		ieee80211_link_release_channel(&sdata->deflink);
		if (abandon) {
			struct cfg80211_assoc_failure data = {
				.bss[0] = assoc_data->bss,
			};

			/* gives the BSS holds back */
			cfg80211_assoc_failure(sdata->dev, &data);
		}
	}
	kfree(assoc_data->req_ies);
	kfree(assoc_data);
	sdata->u.mgd.assoc_data = NULL;
}

/* The beacon timing known from the BSS table before association: the
 * DTIM period and, for drivers that synchronise to beacons, the TSF and
 * the device time of the last beacon. */
static void n80211_assoc_beacon_timing(struct ieee80211_sub_if_data *sdata,
				       struct cfg80211_bss *cbss)
{
	struct ieee80211_link_data *link = &sdata->deflink;
	struct ieee80211_bss *bss = (void *)cbss->priv;
	const struct cfg80211_bss_ies *ies;
	u8 dtim_count = 0;

	link->mgd.dtim_period = 0;
	link->mgd.have_beacon = false;
	rcu_read_lock();
	ies = rcu_dereference(cbss->beacon_ies);
	if (ies) {
		n80211_get_dtim(ies, &dtim_count, &link->mgd.dtim_period);
		link->mgd.have_beacon = true;
		if (ieee80211_hw_check(&sdata->local->hw, TIMING_BEACON_ONLY)) {
			link->conf->sync_tsf = ies->tsf;
			link->conf->sync_device_ts = bss->device_ts_beacon;
			link->conf->sync_dtim_count = dtim_count;
		}
	}
	rcu_read_unlock();
}

int ieee80211_mgd_assoc(struct ieee80211_sub_if_data *sdata,
			struct cfg80211_assoc_request *req)
{
	struct ieee80211_local *local = sdata->local;
	struct ieee80211_if_managed *ifmgd = &sdata->u.mgd;
	struct ieee80211_mgd_assoc_data *assoc_data;
	struct cfg80211_bss *cbss = req->bss;
	struct ieee80211_supported_band *sband;
	struct ieee802_11_elems *elems;
	const struct element *ssid_elem;
	struct cfg80211_chan_def chandef;
	int err;

	lockdep_assert_wiphy(local->hw.wiphy);
	if (req->link_id >= 0 || req->ap_mld_addr || !cbss)
		return -EOPNOTSUPP; /* MLO is not supported */
	if (req->ie_len > 2048)
		return -EINVAL;
	sband = local->hw.wiphy->bands[cbss->channel->band];
	if (!sband)
		return -EINVAL;
	assoc_data = kzalloc(sizeof(*assoc_data) + req->ie_len, GFP_KERNEL);
	if (!assoc_data)
		return -ENOMEM;

	rcu_read_lock();
	ssid_elem = ieee80211_bss_get_elem(cbss, WLAN_EID_SSID);
	if (!ssid_elem || ssid_elem->datalen > sizeof(assoc_data->ssid)) {
		rcu_read_unlock();
		kfree(assoc_data);
		return -EINVAL;
	}
	memcpy(assoc_data->ssid, ssid_elem->data, ssid_elem->datalen);
	assoc_data->ssid_len = ssid_elem->datalen;
	rcu_read_unlock();

	if (ieee80211_sta_associated(sdata)) {
		u8 frame_buf[IEEE80211_DEAUTH_FRAME_LEN];

		sdata_info(sdata, "disconnect from AP %pM for new assoc to %pM\n",
			   sdata->deflink.mgd.bssid, cbss->bssid);
		ieee80211_set_disassoc(sdata, IEEE80211_STYPE_DEAUTH,
				       WLAN_REASON_UNSPECIFIED, false,
				       frame_buf);
		ieee80211_report_disconnect(sdata, frame_buf,
					    sizeof(frame_buf), true,
					    WLAN_REASON_UNSPECIFIED, false);
	}
	if (ifmgd->auth_data && !ifmgd->auth_data->done) {
		err = -EBUSY;
		goto err_free;
	}
	if (ifmgd->assoc_data) {
		err = -EBUSY;
		goto err_free;
	}
	if (ifmgd->auth_data) {
		bool match;

		/* keep sta info, bssid if matching */
		match = ether_addr_equal(ifmgd->auth_data->ap_addr, cbss->bssid);
		ieee80211_destroy_auth_data(sdata, match);
	}

	/* prepare assoc data */
	memcpy(assoc_data->ap_addr, cbss->bssid, ETH_ALEN);
	assoc_data->bss = cbss;
	assoc_data->capability = cbss->capability;
	if (req->prev_bssid)
		memcpy(assoc_data->prev_ap_addr, req->prev_bssid, ETH_ALEN);
	if (req->ie && req->ie_len) {
		memcpy(assoc_data->ie, req->ie, req->ie_len);
		assoc_data->ie_len = req->ie_len;
	}
	elems = n80211_bss_elems(cbss);
	if (!elems) {
		err = -ENOMEM;
		goto err_free;
	}
	assoc_data->wmm = elems->wmm_param || elems->wmm_info ||
			  elems->ht_cap_elem;
	assoc_data->wmm = assoc_data->wmm && local->hw.queues >= IEEE80211_NUM_ACS;
	/* U-APSD as a client: the AP offers it and the hardware runs the
	 * service periods (not with the stack's null-frame power save) */
	{
		bool ap_uapsd =
			(elems->wmm_param && elems->wmm_param_len >= 7 &&
			 (elems->wmm_param[6] & IEEE80211_WMM_IE_AP_QOSINFO_UAPSD)) ||
			(elems->wmm_info && elems->wmm_info_len >= 7 &&
			 (elems->wmm_info[6] & IEEE80211_WMM_IE_AP_QOSINFO_UAPSD));

		assoc_data->uapsd = assoc_data->wmm && ap_uapsd &&
				    (sdata->vif.driver_flags &
				     IEEE80211_VIF_SUPPORTS_UAPSD) &&
				    !ieee80211_hw_check(&local->hw,
							PS_NULLFUNC_STACK);
		if (assoc_data->uapsd)
			sdata->u.mgd.flags |= IEEE80211_STA_UAPSD_ENABLED;
		else
			sdata->u.mgd.flags &= ~IEEE80211_STA_UAPSD_ENABLED;
	}
	assoc_data->use_mfp = req->use_mfp;
	ieee80211_determine_conn_mode(sdata, sband, elems, req->flags,
				      &assoc_data->conn);
	n80211_bss_elems_free(elems);
	if (!assoc_data->wmm &&
	    assoc_data->conn.mode > IEEE80211_CONN_MODE_LEGACY)
		assoc_data->conn.mode = IEEE80211_CONN_MODE_LEGACY;

	if (req->crypto.control_port)
		ifmgd->flags |= IEEE80211_STA_CONTROL_PORT;
	else
		ifmgd->flags &= ~IEEE80211_STA_CONTROL_PORT;
	if (req->use_mfp)
		ifmgd->flags |= IEEE80211_STA_MFP_ENABLED;
	else
		ifmgd->flags &= ~IEEE80211_STA_MFP_ENABLED;
	if (req->flags & ASSOC_REQ_USE_RRM)
		ifmgd->flags |= IEEE80211_STA_ENABLE_RRM;
	else
		ifmgd->flags &= ~IEEE80211_STA_ENABLE_RRM;
	sdata->control_port_protocol = req->crypto.control_port_ethertype ?
					       req->crypto.control_port_ethertype :
					       cpu_to_be16(ETH_P_PAE);
	sdata->control_port_no_encrypt = req->crypto.control_port_no_encrypt;
	sdata->control_port_over_nl80211 =
		req->crypto.control_port_over_nl80211;
	sdata->control_port_no_preauth = req->crypto.control_port_no_preauth;

	/* the connection: AP station entry and channel; the interface's
	 * SSID and AP address from now on (the association frames go to
	 * it) */
	ifmgd->assoc_data = assoc_data;
	memcpy(sdata->vif.cfg.ssid, assoc_data->ssid, assoc_data->ssid_len);
	sdata->vif.cfg.ssid_len = assoc_data->ssid_len;
	memcpy(sdata->vif.cfg.ap_addr, assoc_data->ap_addr, ETH_ALEN);
	rcu_read_lock();
	if (!sta_info_get(sdata, cbss->bssid)) {
		rcu_read_unlock();
		err = ieee80211_prep_connection(sdata, cbss, true, req->flags);
		if (err)
			goto err_clear;
	} else {
		struct ieee80211_conn_settings conn = assoc_data->conn;

		rcu_read_unlock();
		err = ieee80211_prep_channel(sdata, cbss, req->flags, &conn,
					     &chandef);
		if (err)
			goto err_clear;
	}
	assoc_data->conn = sdata->deflink.mgd.conn;
	assoc_data->chandef = sdata->deflink.chanreq.oper;
	n80211_assoc_beacon_timing(sdata, cbss);
	/* A driver that needs the DTIM period before association waits for
	 * a beacon (up to one beacon interval) when none is known. */
	if (ieee80211_hw_check(&local->hw, NEED_DTIM_BEFORE_ASSOC) &&
	    !sdata->deflink.mgd.have_beacon) {
		sdata_info(sdata, "waiting for beacon from %pM\n",
			   cbss->bssid);
		assoc_data->timeout = TU_TO_EXP_TIME(cbss->beacon_interval);
		assoc_data->timeout_started = true;
		assoc_data->need_beacon = true;
		run_again(sdata, assoc_data->timeout);
		return 0;
	}
	err = ieee80211_do_assoc(sdata);
	if (err)
		goto err_clear;
	return 0;

 err_clear:
	eth_zero_addr(sdata->deflink.mgd.bssid);
	eth_zero_addr(ifmgd->bssid);
	ieee80211_link_info_change_notify(sdata, &sdata->deflink,
					  BSS_CHANGED_BSSID);
	ifmgd->assoc_data = NULL;
	sta_info_destroy_addr(sdata, cbss->bssid);
	ieee80211_link_release_channel(&sdata->deflink);
 err_free:
	kfree(assoc_data->req_ies);
	kfree(assoc_data);
	return err;
}

/* contention window from its exponent */
static inline int ecw2cw(int ecw)
{
	return (1 << ecw) - 1;
}

/* WMM parameters of the AP (the parameter element of a beacon or the
 * association response) with its MU EDCA parameter set, kept in the link;
 * false when they are unchanged or invalid. */
static bool n80211_parse_wmm_params(struct ieee80211_local *local,
				    struct ieee80211_link_data *link,
				    const u8 *wmm_param, size_t wmm_param_len,
				    const struct ieee80211_mu_edca_param_set *mu_edca)
{
	struct ieee80211_sub_if_data *sdata = link->sdata;
	struct ieee80211_tx_queue_params params[IEEE80211_NUM_ACS];
	size_t left;
	int count, mu_edca_count, ac;
	const u8 *pos;
	u8 uapsd_queues = 0;

	if (!local->ops->conf_tx)
		return false;
	if (local->hw.queues < IEEE80211_NUM_ACS)
		return false;
	if (!wmm_param)
		return false;
	if (wmm_param_len < 8 || wmm_param[5] /* version */ != 1)
		return false;
	if (sdata->u.mgd.flags & IEEE80211_STA_UAPSD_ENABLED)
		uapsd_queues = local->hw.uapsd_queues;
	count = wmm_param[6] & 0x0f;
	/* -1 (the initial value) when the AP has no MU EDCA set: a set
	 * that went away is a change too */
	mu_edca_count = mu_edca ? mu_edca->mu_qos_info & 0x0f : -1;
	if (count == link->mgd.wmm_last_param_set &&
	    mu_edca_count == link->mgd.mu_edca_last_param_set)
		return false;
	link->mgd.wmm_last_param_set = count;
	link->mgd.mu_edca_last_param_set = mu_edca_count;

	pos = wmm_param + 8;
	left = wmm_param_len - 8;
	memset(&params, 0, sizeof(params));
	sdata->wmm_acm = 0;
	for (; left >= 4; left -= 4, pos += 4) {
		int aci = (pos[0] >> 5) & 0x03;
		int acm = (pos[0] >> 4) & 0x01;
		const struct ieee80211_he_mu_edca_param_ac_rec *rec = NULL;
		bool uapsd = false;

		switch (aci) {
		case 1: /* AC_BK */
			ac = IEEE80211_AC_BK;
			if (acm)
				sdata->wmm_acm |= BIT(1) | BIT(2); /* BK/- */
			if (uapsd_queues & IEEE80211_WMM_IE_STA_QOSINFO_AC_BK)
				uapsd = true;
			if (mu_edca)
				rec = &mu_edca->ac_bk;
			break;
		case 2: /* AC_VI */
			ac = IEEE80211_AC_VI;
			if (acm)
				sdata->wmm_acm |= BIT(4) | BIT(5); /* CL/VI */
			if (uapsd_queues & IEEE80211_WMM_IE_STA_QOSINFO_AC_VI)
				uapsd = true;
			if (mu_edca)
				rec = &mu_edca->ac_vi;
			break;
		case 3: /* AC_VO */
			ac = IEEE80211_AC_VO;
			if (acm)
				sdata->wmm_acm |= BIT(6) | BIT(7); /* VO/NC */
			if (uapsd_queues & IEEE80211_WMM_IE_STA_QOSINFO_AC_VO)
				uapsd = true;
			if (mu_edca)
				rec = &mu_edca->ac_vo;
			break;
		case 0: /* AC_BE */
		default:
			ac = IEEE80211_AC_BE;
			if (acm)
				sdata->wmm_acm |= BIT(0) | BIT(3); /* BE/EE */
			if (uapsd_queues & IEEE80211_WMM_IE_STA_QOSINFO_AC_BE)
				uapsd = true;
			if (mu_edca)
				rec = &mu_edca->ac_be;
			break;
		}
		params[ac].mu_edca = rec != NULL;
		if (rec)
			params[ac].mu_edca_param_rec = *rec;
		params[ac].aifs = pos[0] & 0x0f;
		if (params[ac].aifs < 2) {
			sdata_info(sdata, "AP has invalid WMM params (AIFSN=%d for ACI %d), will use 2\n",
				   params[ac].aifs, aci);
			params[ac].aifs = 2;
		}
		params[ac].cw_max = (u16)ecw2cw((pos[1] & 0xf0) >> 4);
		params[ac].cw_min = (u16)ecw2cw(pos[1] & 0x0f);
		params[ac].txop = get_unaligned_le16(pos + 2);
		params[ac].acm = acm;
		params[ac].uapsd = uapsd;
		if (params[ac].cw_min == 0 ||
		    params[ac].cw_min > params[ac].cw_max) {
			sdata_info(sdata, "AP has invalid WMM params (CWmin/max=%d/%d for ACI %d), using defaults\n",
				   params[ac].cw_min, params[ac].cw_max, aci);
			return false;
		}
		ieee80211_regulatory_limit_wmm_params(sdata, &params[ac], ac);
	}
	/* WMM specification requires all 4 ACIs. */
	for (ac = 0; ac < IEEE80211_NUM_ACS; ac++) {
		if (params[ac].cw_min == 0) {
			sdata_info(sdata, "AP has invalid WMM params (missing AC %d), using defaults\n",
				   ac);
			return false;
		}
	}
	for (ac = 0; ac < IEEE80211_NUM_ACS; ac++)
		link->tx_conf[ac] = params[ac];
	return true;
}

/* The link's EDCA parameters to the driver. */
void ieee80211_mgd_set_link_qos_params(struct ieee80211_link_data *link)
{
	struct ieee80211_sub_if_data *sdata = link->sdata;
	int ac;

	for (ac = 0; ac < IEEE80211_NUM_ACS; ac++)
		if (drv_conf_tx(sdata->local, link, (u16)ac, &link->tx_conf[ac]))
			sdata_err(sdata, "failed to set TX queue parameters for AC %d\n",
				  ac);
}

/* New WMM parameters of the AP: kept, given to the driver, QoS on.  true
 * when something changed. */
static bool ieee80211_sta_wmm_params(struct ieee80211_local *local,
				     struct ieee80211_link_data *link,
				     const u8 *wmm_param, size_t wmm_param_len,
				     const struct ieee80211_mu_edca_param_set *mu_edca)
{
	if (!n80211_parse_wmm_params(local, link, wmm_param, wmm_param_len,
				     mu_edca))
		return false;
	ieee80211_mgd_set_link_qos_params(link);
	/* enable WMM or activate new settings */
	link->conf->qos = true;
	return true;
}

static void ieee80211_handle_erp(struct ieee80211_sub_if_data *sdata,
				 u16 capab, bool erp_valid, u8 erp,
				 u64 *changed)
{
	struct ieee80211_bss_conf *bss_conf = &sdata->vif.bss_conf;
	struct ieee80211_supported_band *sband = ieee80211_get_sband(sdata);
	bool use_protection, use_short_preamble, use_short_slot;

	if (!sband)
		return;
	if (erp_valid) {
		use_protection = (erp & WLAN_ERP_USE_PROTECTION) != 0;
		use_short_preamble = (erp & WLAN_ERP_BARKER_PREAMBLE) == 0;
	} else {
		use_protection = false;
		use_short_preamble = !!(capab & WLAN_CAPABILITY_SHORT_PREAMBLE);
	}
	use_short_slot = !!(capab & WLAN_CAPABILITY_SHORT_SLOT_TIME);
	if (sband->band == NL80211_BAND_5GHZ ||
	    sband->band == NL80211_BAND_6GHZ)
		use_short_slot = true;
	if (use_protection != bss_conf->use_cts_prot) {
		bss_conf->use_cts_prot = use_protection;
		*changed |= BSS_CHANGED_ERP_CTS_PROT;
	}
	if (use_short_preamble != bss_conf->use_short_preamble) {
		bss_conf->use_short_preamble = use_short_preamble;
		*changed |= BSS_CHANGED_ERP_PREAMBLE;
	}
	if (use_short_slot != bss_conf->use_short_slot) {
		bss_conf->use_short_slot = use_short_slot;
		*changed |= BSS_CHANGED_ERP_SLOT;
	}
}

/* The AP's HE operation and spatial reuse parameters in the link
 * configuration. */
static void n80211_he_oper_to_bss_conf(struct ieee80211_bss_conf *conf,
				       const struct ieee80211_he_operation *op)
{
	memset(&conf->he_oper, 0, sizeof(conf->he_oper));
	if (!op)
		return;
	conf->he_oper.params = le32_to_cpu(op->he_oper_params);
	conf->he_oper.nss_set = le16_to_cpu(op->he_mcs_nss_set);
}

static void n80211_he_spr_to_bss_conf(struct ieee80211_bss_conf *conf,
				      const struct ieee80211_he_spr *spr)
{
	struct ieee80211_he_obss_pd *pd = &conf->he_obss_pd;
	const u8 *p;

	memset(pd, 0, sizeof(*pd));
	if (!spr)
		return;
	pd->sr_ctrl = spr->he_sr_control;
	p = spr->optional;
	if (spr->he_sr_control & IEEE80211_HE_SPR_NON_SRG_OFFSET_PRESENT)
		pd->non_srg_max_offset = *p++;
	if (spr->he_sr_control & IEEE80211_HE_SPR_SRG_INFORMATION_PRESENT) {
		pd->min_offset = *p++;
		pd->max_offset = *p++;
		memcpy(pd->bss_color_bitmap, p, 8);
		p += 8;
		memcpy(pd->partial_bssid_bitmap, p, 8);
		pd->enable = true;
	}
}

/* TWT as requester: the AP responds to TWT (extended capabilities and its
 * HE MAC capabilities) and we can request it. */
static u64 n80211_recalc_twt_req(struct ieee80211_sub_if_data *sdata,
				 struct ieee80211_supported_band *sband,
				 struct ieee80211_link_data *link,
				 struct link_sta_info *link_sta,
				 const struct ieee802_11_elems *elems)
{
	const struct ieee80211_sta_he_cap *own =
		ieee80211_get_he_iftype_cap_vif(sband, &sdata->vif);
	bool twt = elems->ext_capab_len >= 10 &&
		   (elems->ext_capab[9] & WLAN_EXT_CAPA10_TWT_RESPONDER_SUPPORT) &&
		   (link_sta->pub->he_cap.he_cap_elem.mac_cap_info[0] &
		    IEEE80211_HE_MAC_CAP0_TWT_RES) &&
		   own &&
		   (own->he_cap_elem.mac_cap_info[0] & IEEE80211_HE_MAC_CAP0_TWT_REQ);

	if (link->conf->twt_requester == twt)
		return 0;
	link->conf->twt_requester = twt;
	return BSS_CHANGED_TWT;
}

/* The A-MSDU subframe limit the AP announces (extended capabilities). */
static void n80211_sta_max_amsdu_subframes(struct sta_info *sta,
					   const u8 *ext_capab,
					   unsigned int ext_capab_len)
{
	u8 val;

	sta->sta.max_amsdu_subframes = 0;
	if (ext_capab_len < 8)
		return;
	/* a missing last octet counts as 0 */
	val = u8_get_bits(ext_capab[7], WLAN_EXT_CAPA8_MAX_MSDU_IN_AMSDU_LSB);
	if (ext_capab_len >= 9)
		val |= u8_get_bits(ext_capab[8],
				   WLAN_EXT_CAPA9_MAX_MSDU_IN_AMSDU_MSB) << 1;
	if (val)
		sta->sta.max_amsdu_subframes = 4 << (4 - val);
}

/* The link configuration from the association response: the AP's
 * capabilities for its station, the HE parameters of the BSS, the EDCA
 * parameters (to the driver), the idle period.  The response's own
 * elements, completed from the BSS for APs that leave some out. */
static bool n80211_assoc_config_link(struct ieee80211_link_data *link,
				     struct sta_info *sta,
				     struct cfg80211_bss *cbss,
				     u16 capab_info,
				     struct ieee802_11_elems *elems,
				     u64 *changed)
{
	struct ieee80211_sub_if_data *sdata = link->sdata;
	struct ieee80211_mgd_assoc_data *assoc_data = sdata->u.mgd.assoc_data;
	struct ieee80211_local *local = sdata->local;
	struct ieee80211_bss_conf *conf = link->conf;
	struct link_sta_info *link_sta = &sta->deflink;
	struct ieee802_11_elems *bss_elems = NULL;
	enum ieee80211_conn_mode mode = link->mgd.conn.mode;
	bool is_5ghz = cbss->channel->band == NL80211_BAND_5GHZ;
	bool is_6ghz = cbss->channel->band == NL80211_BAND_6GHZ;
	struct ieee80211_supported_band *sband;
	bool ret = false;

	if (cbss->channel->band != NL80211_BAND_S1GHZ && !elems->supp_rates) {
		sdata_info(sdata, "no SuppRates element in AssocResp\n");
		return false;
	}
	/* Some APs leave elements out of the response (mobile routers):
	 * take them from the beacon or probe response. */
	if (!ieee80211_hw_check(&local->hw, STRICT) && !is_6ghz &&
	    ((assoc_data->wmm && !elems->wmm_param) ||
	     (mode >= IEEE80211_CONN_MODE_HT &&
	      (!elems->ht_cap_elem || !elems->ht_operation)) ||
	     (is_5ghz && mode >= IEEE80211_CONN_MODE_VHT &&
	      (!elems->vht_cap_elem || !elems->vht_operation)))) {
		bss_elems = n80211_bss_elems(cbss);
		if (!bss_elems)
			return false;
		if (assoc_data->wmm && !elems->wmm_param &&
		    bss_elems->wmm_param) {
			elems->wmm_param = bss_elems->wmm_param;
			elems->wmm_param_len = bss_elems->wmm_param_len;
			sdata_info(sdata, "AP bug: WMM param missing from AssocResp\n");
		}
		if (!elems->ht_cap_elem && bss_elems->ht_cap_elem &&
		    mode >= IEEE80211_CONN_MODE_HT) {
			elems->ht_cap_elem = bss_elems->ht_cap_elem;
			sdata_info(sdata, "AP bug: HT capability missing from AssocResp\n");
		}
		if (!elems->ht_operation && bss_elems->ht_operation &&
		    mode >= IEEE80211_CONN_MODE_HT) {
			elems->ht_operation = bss_elems->ht_operation;
			sdata_info(sdata, "AP bug: HT operation missing from AssocResp\n");
		}
		if (is_5ghz && !elems->vht_cap_elem &&
		    bss_elems->vht_cap_elem && mode >= IEEE80211_CONN_MODE_VHT) {
			elems->vht_cap_elem = bss_elems->vht_cap_elem;
			sdata_info(sdata, "AP bug: VHT capa missing from AssocResp\n");
		}
		if (is_5ghz && !elems->vht_operation &&
		    bss_elems->vht_operation && mode >= IEEE80211_CONN_MODE_VHT) {
			elems->vht_operation = bss_elems->vht_operation;
			sdata_info(sdata, "AP bug: VHT operation missing from AssocResp\n");
		}
	}
	/* checked on the BSS before; a safety net */
	if (!is_6ghz && mode >= IEEE80211_CONN_MODE_HT &&
	    (!elems->wmm_param || !elems->ht_cap_elem || !elems->ht_operation)) {
		sdata_info(sdata, "HT AP is missing WMM params or HT capability/operation\n");
		goto out;
	}
	if (is_5ghz && mode >= IEEE80211_CONN_MODE_VHT &&
	    (!elems->vht_cap_elem || !elems->vht_operation)) {
		sdata_info(sdata, "VHT AP is missing VHT capability/operation\n");
		goto out;
	}
	if (WARN_ON(!conf->chanreq.oper.chan))
		goto out;
	sband = local->hw.wiphy->bands[conf->chanreq.oper.chan->band];

	/* the HT protection mode of the BSS */
	if (mode >= IEEE80211_CONN_MODE_HT && elems->ht_operation) {
		u16 ht_opmode = le16_to_cpu(elems->ht_operation->operation_mode);

		if (conf->ht_operation_mode != ht_opmode) {
			conf->ht_operation_mode = ht_opmode;
			*changed |= BSS_CHANGED_HT;
		}
	}

	/* the AP's capabilities for its station */
	if (elems->ht_cap_elem && mode >= IEEE80211_CONN_MODE_HT)
		ieee80211_ht_cap_ie_to_sta_ht_cap(sdata, sband,
						  elems->ht_cap_elem, link_sta);
	else
		ieee80211_ht_cap_ie_to_sta_ht_cap(sdata, sband, NULL, link_sta);
	if (elems->vht_cap_elem && mode >= IEEE80211_CONN_MODE_VHT)
		ieee80211_vht_cap_ie_to_sta_vht_cap(sdata, sband,
						    elems->vht_cap_elem,
						    link_sta);
	if (elems->he_operation && mode >= IEEE80211_CONN_MODE_HE &&
	    elems->he_cap) {
		ieee80211_he_cap_ie_to_sta_he_cap(sdata, sband, elems->he_cap,
						  elems->he_cap_len,
						  elems->he_6ghz_capa,
						  link_sta);
		conf->he_support = link_sta->pub->he_cap.has_he;
		conf->twt_protected =
			elems->rsnx && elems->rsnx_len &&
			(elems->rsnx[0] & WLAN_RSNX_CAPA_PROTECTED_TWT) &&
			wiphy_ext_feature_isset(local->hw.wiphy,
						NL80211_EXT_FEATURE_PROTECTED_TWT);
		*changed |= n80211_recalc_twt_req(sdata, sband, link, link_sta,
						  elems);
		if (elems->eht_operation && elems->eht_cap &&
		    mode >= IEEE80211_CONN_MODE_EHT) {
			ieee80211_eht_cap_ie_to_sta_eht_cap(sdata, sband,
							    elems->he_cap,
							    elems->he_cap_len,
							    elems->eht_cap,
							    elems->eht_cap_len,
							    link_sta);
			conf->eht_support = link_sta->pub->eht_cap.has_eht;
		} else {
			conf->eht_support = false;
		}
	} else {
		conf->he_support = false;
		conf->twt_requester = false;
		conf->twt_protected = false;
		conf->eht_support = false;
	}
	{
		const struct ieee80211_sta_he_cap *own =
			ieee80211_get_he_iftype_cap_vif(sband, &sdata->vif);

		conf->twt_broadcast =
			conf->he_support &&
			(link_sta->pub->he_cap.he_cap_elem.mac_cap_info[2] &
			 IEEE80211_HE_MAC_CAP2_BCAST_TWT) &&
			own &&
			(own->he_cap_elem.mac_cap_info[2] &
			 IEEE80211_HE_MAC_CAP2_BCAST_TWT);
	}
	if (conf->he_support) {
		u32 params = le32_to_cpu(elems->he_operation->he_oper_params);

		conf->he_bss_color.color =
			u32_get_bits(params, IEEE80211_HE_OPERATION_BSS_COLOR_MASK);
		conf->he_bss_color.partial =
			u32_get_bits(params, IEEE80211_HE_OPERATION_PARTIAL_BSS_COLOR);
		conf->he_bss_color.enabled =
			!u32_get_bits(params,
				      IEEE80211_HE_OPERATION_BSS_COLOR_DISABLED);
		if (conf->he_bss_color.enabled)
			*changed |= BSS_CHANGED_HE_BSS_COLOR;
		conf->htc_trig_based_pkt_ext =
			u32_get_bits(params,
				     IEEE80211_HE_OPERATION_DFLT_PE_DURATION_MASK);
		conf->frame_time_rts_th =
			u32_get_bits(params,
				     IEEE80211_HE_OPERATION_RTS_THRESHOLD_MASK);
		conf->uora_exists = !!elems->uora_element;
		if (elems->uora_element)
			conf->uora_ocw_range = elems->uora_element[0];
		n80211_he_oper_to_bss_conf(conf, elems->he_operation);
		n80211_he_spr_to_bss_conf(conf, elems->he_spr);
	}
	if (cbss->transmitted_bss) {
		conf->nontransmitted = true;
		ether_addr_copy(conf->transmitter_bssid,
				cbss->transmitted_bss->bssid);
		conf->bssid_indicator = cbss->max_bssid_indicator;
		conf->bssid_index = cbss->bssid_index;
	}
	/* the station's bandwidth and streams on our channel (the HT
	 * operation of the response is not trusted for it) */
	ieee80211_sta_init_bandwidth(link_sta, &conf->chanreq.oper);
	ieee80211_sta_init_nss(link_sta);

	/* WMM once after the association whatever the AP's count is (-1
	 * matches no 4-bit value) */
	link->mgd.wmm_last_param_set = -1;
	link->mgd.mu_edca_last_param_set = -1;
	if (link->mgd.disable_wmm_tracking) {
		ieee80211_set_wmm_default(link, false, false);
	} else if (!ieee80211_sta_wmm_params(local, link, elems->wmm_param,
					     elems->wmm_param_len,
					     elems->mu_edca_param_set)) {
		/* QoS still on: there may be HT/VHT.  The AP's parameters
		 * are not followed from now on (no flapping between valid
		 * and invalid ones). */
		ieee80211_set_wmm_default(link, false, true);
		link->mgd.disable_wmm_tracking = true;
	}
	if (elems->max_idle_period_ie) {
		conf->max_idle_period =
			le16_to_cpu(elems->max_idle_period_ie->max_idle_period);
		conf->protected_keep_alive =
			!!(elems->max_idle_period_ie->idle_options &
			   WLAN_IDLE_OPTIONS_PROTECTED_KEEP_ALIVE);
		*changed |= BSS_CHANGED_KEEP_ALIVE;
	} else {
		conf->max_idle_period = 0;
		conf->protected_keep_alive = false;
	}
	/* told with the association */
	conf->assoc_capability = capab_info;
	ret = true;
out:
	n80211_bss_elems_free(bss_elems);
	return ret;
}

/* The link's state once associated: ERP from the BSS, the BSS itself,
 * beacon rate and tracking; the change flags for the driver. */
static u64 n80211_link_set_associated(struct ieee80211_link_data *link,
				      struct cfg80211_bss *cbss)
{
	struct ieee80211_sub_if_data *sdata = link->sdata;
	struct ieee80211_local *local = sdata->local;
	struct ieee80211_bss_conf *conf = link->conf;
	struct ieee802_11_elems *bss_elems;
	u64 changed = BSS_CHANGED_QOS;
	bool erp_valid = false;
	u8 erp = 0;

	sdata->u.mgd.beacon_timeout =
		usecs_to_jiffies(ieee80211_tu_to_usec(IEEE80211_BEACON_LOSS_COUNT *
						      conf->beacon_int));
	/* the ERP element the scan saw */
	bss_elems = n80211_bss_elems(cbss);
	if (bss_elems && bss_elems->erp_info) {
		erp_valid = true;
		erp = bss_elems->erp_info[0];
	}
	n80211_bss_elems_free(bss_elems);
	ieee80211_handle_erp(sdata, conf->assoc_capability, erp_valid, erp,
			     &changed);
	if (link->mgd.bss)
		cfg80211_put_bss(local->hw.wiphy, link->mgd.bss);
	cfg80211_ref_bss(local->hw.wiphy, cbss);
	link->mgd.bss = cbss;
	conf->bss = cbss;
	memcpy(link->mgd.bssid, cbss->bssid, ETH_ALEN);
	if (link->mgd.have_beacon) {
		conf->beacon_rate = ((struct ieee80211_bss *)cbss->priv)->beacon_rate;
		changed |= BSS_CHANGED_BEACON_INFO;
	} else {
		conf->beacon_rate = NULL;
	}
	/* connection quality monitoring in the driver */
	if (sdata->vif.driver_flags & IEEE80211_VIF_SUPPORTS_CQM_RSSI &&
	    conf->cqm_rssi_thold)
		changed |= BSS_CHANGED_CQM;
	return changed;
}

/* The AP accepted us: its station and our link take what it said. */
static bool ieee80211_assoc_success(struct ieee80211_sub_if_data *sdata,
				    struct ieee80211_mgmt *mgmt, size_t len,
				    struct ieee802_11_elems *elems)
{
	struct ieee80211_if_managed *ifmgd = &sdata->u.mgd;
	struct ieee80211_mgd_assoc_data *assoc_data = ifmgd->assoc_data;
	struct ieee80211_local *local = sdata->local;
	struct cfg80211_bss *cbss = assoc_data->bss;
	struct ieee80211_link_data *link = &sdata->deflink;
	struct sta_info *sta;
	u16 capab_info;
	u64 changed = 0;
	int err;

	(void)len;
	capab_info = le16_to_cpu(mgmt->u.assoc_resp.capab_info);
	/* the station was inserted before the association */
	sta = sta_info_get(sdata, cbss->bssid);
	if (WARN_ON(!sta))
		goto out_err;
	sta->sta.spp_amsdu = assoc_data->spp_amsdu;

	/* the DTIM period and beacon interval of the AP's beacons */
	if (!link->mgd.have_beacon) {
		const struct cfg80211_bss_ies *ies;

		rcu_read_lock();
		ies = rcu_dereference(cbss->beacon_ies);
		if (ies)
			link->mgd.have_beacon = true;
		else
			ies = rcu_dereference(cbss->ies);
		if (ies)
			n80211_get_dtim(ies, &link->conf->sync_dtim_count,
					&link->mgd.dtim_period);
		link->conf->beacon_int = cbss->beacon_interval;
		rcu_read_unlock();
	}
	link->conf->dtim_period = link->mgd.dtim_period ?: 1;

	/* rates from the BSS (not from the response), then the rest */
	if (n80211_mgd_setup_link_sta(link, sta, cbss))
		goto out_err;
	if (!n80211_assoc_config_link(link, sta, cbss, capab_info, elems,
				      &changed))
		goto out_err;

	/* our rate control knows the station before the driver does */
	if (!ieee80211_hw_check(&local->hw, HAS_RATE_CONTROL))
		rate_control_rate_init(&sta->deflink);
	if (ifmgd->flags & IEEE80211_STA_MFP_ENABLED) {
		set_sta_flag(sta, WLAN_STA_MFP);
		sta->sta.mfp = true;
	} else {
		sta->sta.mfp = false;
	}
	n80211_sta_max_amsdu_subframes(sta, elems->ext_capab,
				       elems->ext_capab_len);
	sta->sta.wme = elems->wmm_param &&
		       local->hw.queues >= IEEE80211_NUM_ACS;
	sta->sta.aid = sdata->vif.cfg.aid;

	/* the station is associated now (the driver learns its caps) */
	err = sta_info_move_state(sta, IEEE80211_STA_ASSOC);
	if (!err && !(ifmgd->flags & IEEE80211_STA_CONTROL_PORT))
		err = sta_info_move_state(sta, IEEE80211_STA_AUTHORIZED);
	if (err) {
		sdata_info(sdata, "failed to move station %pM to desired state\n",
			   sta->sta.addr);
		WARN_ON(sta_info_destroy_addr(sdata, sta->sta.addr));
		goto out_err;
	}
	if (sdata->wdev.use_4addr)
		drv_sta_set_4addr(local, sdata, &sta->sta, true);

	/* associated: one notification with the association and the
	 * link's changes */
	changed |= n80211_link_set_associated(link, cbss);
	ifmgd->flags &= ~IEEE80211_STA_CONNECTION_POLL;
	ifmgd->associated = true;
	sdata->vif.cfg.assoc = true;
	ifmgd->aid = sdata->vif.cfg.aid;
	memcpy(sdata->vif.cfg.ap_addr, cbss->bssid, ETH_ALEN);
	if (sdata->vif.cfg.arp_addr_cnt)
		changed |= BSS_CHANGED_ARP_FILTER;
	ieee80211_bss_info_change_notify(sdata, changed | BSS_CHANGED_ASSOC);
	ieee80211_recalc_ps(local);
	ieee80211_recalc_ps_vif(sdata);

	/* the link: carrier on; dormant until the port is authorized */
	if (sdata->dev) {
		if (!test_sta_flag(sta, WLAN_STA_AUTHORIZED))
			netif_dormant_on(sdata->dev);
		netif_carrier_on(sdata->dev);
	}
	/* In 4-address mode the AP learns it from a 4-address null frame
	 * (it creates the station's WDS VLAN on its side). */
	if (ifmgd->use_4addr)
		ieee80211_send_4addr_nullfunc(local, sdata);

	/* beacon tracking and the connection monitor */
	if (!ifmgd->beacon_timeout)
		ifmgd->beacon_timeout = HZ;
	ifmgd->probe_send_count = 0;
	ifmgd->beacon_loss_count = 0;
	ewma_avg_signal_init(&ifmgd->ave_beacon_signal);
	ifmgd->count_beacon_signal = 0;
	ifmgd->last_cqm_event_signal = 0;
	ieee80211_sta_reset_beacon_monitor(sdata);
	ieee80211_sta_reset_conn_monitor(sdata);
	ieee80211_check_fast_xmit(sta);
	ieee80211_check_fast_rx(sta);
	ieee80211_recalc_idle(local);
	return true;

out_err:
	eth_zero_addr(sdata->vif.cfg.ap_addr);
	return false;
}

void ieee80211_send_4addr_nullfunc(struct ieee80211_local *local,
				   struct ieee80211_sub_if_data *sdata)
{
	struct ieee80211_hdr *nullfunc;
	sk_buff_t *skb;

	if (WARN_ON(sdata->vif.type != NL80211_IFTYPE_STATION))
		return;
	skb = dev_alloc_skb(local->hw.extra_tx_headroom + 30);
	if (!skb)
		return;
	skb_reserve(skb, local->hw.extra_tx_headroom);
	nullfunc = skb_put_zero(skb, 30);
	nullfunc->frame_control = cpu_to_le16(IEEE80211_FTYPE_DATA |
					      IEEE80211_STYPE_NULLFUNC |
					      IEEE80211_FCTL_FROMDS |
					      IEEE80211_FCTL_TODS);
	memcpy(nullfunc->addr1, sdata->vif.cfg.ap_addr, ETH_ALEN);
	memcpy(nullfunc->addr2, sdata->vif.addr, ETH_ALEN);
	memcpy(nullfunc->addr3, sdata->vif.cfg.ap_addr, ETH_ALEN);
	memcpy(nullfunc->addr4, sdata->vif.addr, ETH_ALEN);
	IEEE80211_SKB_CB(skb)->flags |= IEEE80211_TX_INTFL_DONT_ENCRYPT |
					IEEE80211_TX_CTL_USE_MINRATE;
	ieee80211_tx_skb(sdata, skb);
}

static void ieee80211_rx_mgmt_assoc_resp(struct ieee80211_sub_if_data *sdata,
					 struct ieee80211_mgmt *mgmt,
					 size_t len)
{
	struct ieee80211_if_managed *ifmgd = &sdata->u.mgd;
	struct ieee80211_mgd_assoc_data *assoc_data = ifmgd->assoc_data;
	u16 capab_info, status_code, aid;
	struct ieee802_11_elems *elems = NULL;
	u8 *pos;
	bool reassoc;
	int ac;
	struct ieee80211_event event = {
		.type = MLME_EVENT,
		.u.mlme.data = ASSOC_EVENT,
	};
	struct ieee80211_prep_tx_info info = {
		.link_id = -1,
	};
	struct cfg80211_rx_assoc_resp_data resp = {
		.uapsd_queues = -1,
	};

	lockdep_assert_wiphy(sdata->local->hw.wiphy);
	if (!assoc_data)
		return;
	info.subtype = !is_zero_ether_addr(assoc_data->prev_ap_addr) ?
			       IEEE80211_STYPE_REASSOC_REQ :
			       IEEE80211_STYPE_ASSOC_REQ;
	if (!ether_addr_equal(assoc_data->ap_addr, mgmt->bssid) ||
	    !ether_addr_equal(assoc_data->ap_addr, mgmt->sa))
		return;
	/* AssocResp and ReassocResp have identical structure, so process
	 * both of them in this function. */
	if (len < 24 + 6)
		return;
	reassoc = ieee80211_is_reassoc_resp(mgmt->frame_control);
	capab_info = le16_to_cpu(mgmt->u.assoc_resp.capab_info);
	status_code = le16_to_cpu(mgmt->u.assoc_resp.status_code);

	pos = mgmt->u.assoc_resp.variable;
	elems = ieee802_11_parse_elems(pos, len - (size_t)(pos - (u8 *)mgmt),
				       false, NULL);
	if (!elems)
		goto notify_driver;
	aid = elems->aid_resp ? get_unaligned_le16(elems->aid_resp) :
				le16_to_cpu(mgmt->u.assoc_resp.aid);
	/* The 5 MSB of the AID field are reserved (802.11-2016 9.4.1.8) */
	aid &= 0x7ff;
	sdata_info(sdata, "RX %sssocResp from %pM (capab=0x%x status=%d aid=%d)\n",
		   reassoc ? "Rea" : "A", assoc_data->ap_addr, capab_info,
		   status_code, aid);
	ifmgd->broken_ap = false;

	if (status_code == WLAN_STATUS_ASSOC_REJECTED_TEMPORARILY &&
	    elems->timeout_int &&
	    elems->timeout_int->type == WLAN_TIMEOUT_ASSOC_COMEBACK) {
		u32 tu, ms;

		cfg80211_assoc_comeback(sdata->dev, assoc_data->ap_addr,
					le32_to_cpu(elems->timeout_int->value));
		tu = le32_to_cpu(elems->timeout_int->value);
		ms = tu * 1024 / 1000;
		sdata_info(sdata, "%pM rejected association temporarily; comeback duration %u TU (%u ms)\n",
			   assoc_data->ap_addr, tu, ms);
		assoc_data->timeout = jiffies + msecs_to_jiffies(min_t(u32, ms,
								      10000));
		assoc_data->timeout_started = true;
		assoc_data->comeback = true;
		if (ms > IEEE80211_ASSOC_TIMEOUT)
			run_again(sdata, assoc_data->timeout);
		goto notify_driver;
	}

	if (status_code != WLAN_STATUS_SUCCESS) {
		sdata_info(sdata, "%pM denied association (code=%d)\n",
			   assoc_data->ap_addr, status_code);
		event.u.mlme.status = MLME_DENIED;
		event.u.mlme.reason = status_code;
		drv_event_callback(sdata->local, sdata, &event);
	} else {
		if (aid == 0 || aid > IEEE80211_MAX_AID) {
			sdata_info(sdata, "invalid AID value %d (out of range), turn off PS\n",
				   aid);
			aid = 0;
			ifmgd->broken_ap = true;
		}
		sdata->vif.cfg.aid = aid;
		if (!ieee80211_assoc_success(sdata, mgmt, len, elems)) {
			struct cfg80211_assoc_failure data = {
				.bss[0] = assoc_data->bss,
				.timeout = true,
			};

			/* oops -- internal error -- send timeout for now */
			drv_mgd_complete_tx(sdata->local, sdata, &info);
			ieee80211_destroy_assoc_data(sdata, false, false);
			cfg80211_assoc_failure(sdata->dev, &data);
			kfree(elems);
			return;
		}
		event.u.mlme.status = MLME_SUCCESS;
		drv_event_callback(sdata->local, sdata, &event);
		sdata_info(sdata, "associated\n");
		info.success = 1;
		/* the U-APSD queues, for the supplicant */
		resp.uapsd_queues = 0;
		for (ac = 0; ac < IEEE80211_NUM_ACS; ac++) {
			static const u8 qos_bit[IEEE80211_NUM_ACS] = {
				IEEE80211_WMM_IE_STA_QOSINFO_AC_VO,
				IEEE80211_WMM_IE_STA_QOSINFO_AC_VI,
				IEEE80211_WMM_IE_STA_QOSINFO_AC_BE,
				IEEE80211_WMM_IE_STA_QOSINFO_AC_BK,
			};

			if (sdata->deflink.tx_conf[ac].uapsd)
				resp.uapsd_queues |= qos_bit[ac];
		}
	}

	resp.buf = (u8 *)mgmt;
	resp.len = len;
	resp.req_ies = assoc_data->req_ies;
	resp.req_ies_len = assoc_data->req_ies_len;
	resp.links[0].bss = assoc_data->bss;
	resp.links[0].status = status_code;
	resp.assoc_encrypted = false;
	/* the result goes to the wireless core (it takes the BSS refs);
	 * the request's IEs are freed with the assoc data afterwards */
	cfg80211_rx_assoc_resp(sdata->dev, &resp);
	/* the driver's protection of the exchange ends before the state
	 * of a refused association goes */
	drv_mgd_complete_tx(sdata->local, sdata, &info);
	ieee80211_destroy_assoc_data(sdata, status_code == WLAN_STATUS_SUCCESS,
				     false);
	kfree(elems);
	return;
notify_driver:
	drv_mgd_complete_tx(sdata->local, sdata, &info);
	kfree(elems);
}

/* ===========================================================================
 * Deauthentication / disassociation (requests and received)
 * ======================================================================== */

int ieee80211_mgd_deauth(struct ieee80211_sub_if_data *sdata,
			 struct cfg80211_deauth_request *req)
{
	struct ieee80211_if_managed *ifmgd = &sdata->u.mgd;
	u8 frame_buf[IEEE80211_DEAUTH_FRAME_LEN];
	bool tx = !req->local_state_change;
	struct ieee80211_prep_tx_info info = {
		.subtype = IEEE80211_STYPE_DEAUTH,
		.link_id = -1,
	};

	lockdep_assert_wiphy(sdata->local->hw.wiphy);
	if (ifmgd->auth_data &&
	    ether_addr_equal(ifmgd->auth_data->ap_addr, req->bssid)) {
		sdata_info(sdata, "aborting authentication with %pM by local choice (Reason: %u)\n",
			   req->bssid, req->reason_code);
		drv_mgd_prepare_tx(sdata->local, sdata, &info);
		ieee80211_send_deauth_disassoc(sdata, req->bssid, req->bssid,
					       IEEE80211_STYPE_DEAUTH,
					       req->reason_code, tx,
					       frame_buf);
		ieee80211_destroy_auth_data(sdata, false);
		ieee80211_report_disconnect(sdata, frame_buf,
					    sizeof(frame_buf), true,
					    req->reason_code, false);
		drv_mgd_complete_tx(sdata->local, sdata, &info);
		return 0;
	}
	if (ifmgd->assoc_data &&
	    ether_addr_equal(ifmgd->assoc_data->ap_addr, req->bssid)) {
		sdata_info(sdata, "aborting association with %pM by local choice (Reason: %u)\n",
			   req->bssid, req->reason_code);
		drv_mgd_prepare_tx(sdata->local, sdata, &info);
		ieee80211_send_deauth_disassoc(sdata, req->bssid, req->bssid,
					       IEEE80211_STYPE_DEAUTH,
					       req->reason_code, tx,
					       frame_buf);
		drv_mgd_complete_tx(sdata->local, sdata, &info);
		ieee80211_destroy_assoc_data(sdata, false, true);
		ieee80211_report_disconnect(sdata, frame_buf,
					    sizeof(frame_buf), true,
					    req->reason_code, false);
		return 0;
	}
	if (ieee80211_sta_associated(sdata) &&
	    ether_addr_equal(sdata->vif.cfg.ap_addr, req->bssid)) {
		sdata_info(sdata, "deauthenticating from %pM by local choice (Reason: %u)\n",
			   req->bssid, req->reason_code);
		ieee80211_set_disassoc(sdata, IEEE80211_STYPE_DEAUTH,
				       req->reason_code, tx, frame_buf);
		ieee80211_report_disconnect(sdata, frame_buf,
					    sizeof(frame_buf), true,
					    req->reason_code, false);
		return 0;
	}
	return -ENOTCONN;
}

int ieee80211_mgd_disassoc(struct ieee80211_sub_if_data *sdata,
			   struct cfg80211_disassoc_request *req)
{
	u8 frame_buf[IEEE80211_DEAUTH_FRAME_LEN];

	lockdep_assert_wiphy(sdata->local->hw.wiphy);
	if (!ieee80211_sta_associated(sdata) ||
	    !ether_addr_equal(sdata->vif.cfg.ap_addr, req->ap_addr))
		return -ENOLINK;
	sdata_info(sdata, "disassociating from %pM by local choice (Reason: %u)\n",
		   req->ap_addr, req->reason_code);
	ieee80211_set_disassoc(sdata, IEEE80211_STYPE_DISASSOC,
			       req->reason_code, !req->local_state_change,
			       frame_buf);
	ieee80211_report_disconnect(sdata, frame_buf, sizeof(frame_buf), true,
				    req->reason_code, false);
	return 0;
}

static void ieee80211_rx_mgmt_deauth(struct ieee80211_sub_if_data *sdata,
				     struct ieee80211_mgmt *mgmt, size_t len)
{
	struct ieee80211_if_managed *ifmgd = &sdata->u.mgd;
	const u8 *bssid = NULL;
	u16 reason_code;

	lockdep_assert_wiphy(sdata->local->hw.wiphy);
	if (len < 24 + 2)
		return;
	/* not from the AP (a TDLS peer's teardown) */
	if (!ether_addr_equal(mgmt->bssid, mgmt->sa))
		return;
	reason_code = le16_to_cpu(mgmt->u.deauth.reason_code);
	if (ieee80211_sta_associated(sdata)) {
		bssid = sdata->vif.cfg.ap_addr;
		if (!ether_addr_equal(mgmt->bssid, bssid))
			return;
		sdata_info(sdata, "deauthenticated from %pM (Reason: %u)\n",
			   bssid, reason_code);
		ieee80211_set_disassoc(sdata, 0, 0, false, NULL);
		ieee80211_report_disconnect(sdata, (u8 *)mgmt, len, false,
					    reason_code, false);
		return;
	}
	if (ifmgd->assoc_data &&
	    ether_addr_equal(mgmt->bssid, ifmgd->assoc_data->ap_addr)) {
		sdata_info(sdata, "deauthenticated from %pM while associating (Reason: %u)\n",
			   ifmgd->assoc_data->ap_addr, reason_code);
		ieee80211_destroy_assoc_data(sdata, false, true);
		cfg80211_rx_mlme_mgmt(sdata->dev, (u8 *)mgmt, len);
		return;
	}
	if (ifmgd->auth_data &&
	    ether_addr_equal(mgmt->bssid, ifmgd->auth_data->ap_addr)) {
		sdata_info(sdata, "deauthenticated from %pM while authenticating (Reason: %u)\n",
			   ifmgd->auth_data->ap_addr, reason_code);
		ieee80211_destroy_auth_data(sdata, false);
		cfg80211_rx_mlme_mgmt(sdata->dev, (u8 *)mgmt, len);
	}
}

static void ieee80211_rx_mgmt_disassoc(struct ieee80211_sub_if_data *sdata,
				       struct ieee80211_mgmt *mgmt, size_t len)
{
	u16 reason_code;

	lockdep_assert_wiphy(sdata->local->hw.wiphy);
	if (len < 24 + 2)
		return;
	if (!ieee80211_sta_associated(sdata) ||
	    !ether_addr_equal(mgmt->bssid, sdata->vif.cfg.ap_addr))
		return;
	reason_code = le16_to_cpu(mgmt->u.disassoc.reason_code);
	sdata_info(sdata, "disassociated from %pM (Reason: %u)\n",
		   sdata->vif.cfg.ap_addr, reason_code);
	ieee80211_set_disassoc(sdata, 0, 0, false, NULL);
	ieee80211_report_disconnect(sdata, (u8 *)mgmt, len, false, reason_code,
				    false);
}

/* ===========================================================================
 * Beacons
 * ======================================================================== */

void ieee80211_cqm_rssi_check(struct ieee80211_sub_if_data *sdata, s8 signal)
{
	struct ieee80211_if_managed *ifmgd = &sdata->u.mgd;
	struct ieee80211_bss_conf *bss_conf = &sdata->vif.bss_conf;
	int sig = ieee80211_ave_rssi_internal(sdata);
	int last_event = ifmgd->last_cqm_event_signal;
	int thold = bss_conf->cqm_rssi_thold;
	int hyst = (int)bss_conf->cqm_rssi_hyst;

	(void)signal;
	if (sdata->vif.driver_flags & IEEE80211_VIF_SUPPORTS_CQM_RSSI)
		return;
	if (thold && ifmgd->count_beacon_signal >= 16) {
		/* Report on the threshold crossing with the hysteresis */
		if (sig < thold && (last_event == 0 || sig < last_event - hyst)) {
			ifmgd->last_cqm_event_signal = sig;
			ieee80211_cqm_rssi_notify(&sdata->vif,
						  NL80211_CQM_RSSI_THRESHOLD_EVENT_LOW,
						  sig, GFP_KERNEL);
		} else if (sig > thold &&
			   (last_event == 0 || sig > last_event + hyst)) {
			ifmgd->last_cqm_event_signal = sig;
			ieee80211_cqm_rssi_notify(&sdata->vif,
						  NL80211_CQM_RSSI_THRESHOLD_EVENT_HIGH,
						  sig, GFP_KERNEL);
		}
	}
	if (bss_conf->cqm_rssi_low && ifmgd->count_beacon_signal >= 16) {
		int low = bss_conf->cqm_rssi_low;
		int high = bss_conf->cqm_rssi_high;

		if (sig < low && (last_event == 0 || last_event >= low)) {
			ifmgd->last_cqm_event_signal = sig;
			ieee80211_cqm_rssi_notify(&sdata->vif,
						  NL80211_CQM_RSSI_THRESHOLD_EVENT_LOW,
						  sig, GFP_KERNEL);
		} else if (sig > high &&
			   (last_event == 0 || last_event <= high)) {
			ifmgd->last_cqm_event_signal = sig;
			ieee80211_cqm_rssi_notify(&sdata->vif,
						  NL80211_CQM_RSSI_THRESHOLD_EVENT_HIGH,
						  sig, GFP_KERNEL);
		}
	}
}

static void ieee80211_sta_process_chanswitch(struct ieee80211_link_data *link,
					     struct ieee802_11_elems *elems,
					     u64 timestamp)
{
	struct ieee80211_sub_if_data *sdata = link->sdata;
	struct ieee80211_local *local = sdata->local;
	struct ieee80211_channel *cur = n80211_link_channel(link);
	struct ieee80211_channel_switch ch_switch = {
		.link_id = 0,
		.timestamp = timestamp,
	};
	struct ieee80211_channel *new_chan;
	struct ieee80211_conn_settings conn = link->mgd.conn;
	int new_chan_no, freq, count, mode;

	lockdep_assert_wiphy(local->hw.wiphy);
	if (!cur || sdata->vif.bss_conf.csa_active)
		return;
	if (elems->ext_chansw_ie) {
		new_chan_no = elems->ext_chansw_ie->new_ch_num;
		count = elems->ext_chansw_ie->count;
		mode = elems->ext_chansw_ie->mode;
	} else if (elems->ch_switch_ie) {
		new_chan_no = elems->ch_switch_ie->new_ch_num;
		count = elems->ch_switch_ie->count;
		mode = elems->ch_switch_ie->mode;
	} else {
		return;
	}
	freq = ieee80211_channel_to_frequency(new_chan_no, cur->band);
	new_chan = ieee80211_get_channel(local->hw.wiphy, freq);
	if (!new_chan || new_chan->flags & IEEE80211_CHAN_DISABLED) {
		sdata_info(sdata, "AP %pM switches to unsupported channel (%d MHz), disconnecting\n",
			   sdata->deflink.mgd.bssid, freq);
		wiphy_work_queue(local->hw.wiphy,
				 &sdata->u.mgd.csa_connection_drop_work);
		return;
	}
	/* the width after the switch: the wide bandwidth element, else 20
	 * MHz (40 MHz with a secondary channel offset) */
	cfg80211_chandef_create(&ch_switch.chandef, new_chan,
				conn.mode >= IEEE80211_CONN_MODE_HT ?
					NL80211_CHAN_HT20 : NL80211_CHAN_NO_HT);
	if (elems->sec_chan_offs && conn.mode >= IEEE80211_CONN_MODE_HT &&
	    conn.bw_limit >= IEEE80211_CONN_BW_LIMIT_40) {
		if (elems->sec_chan_offs[0] == IEEE80211_HT_PARAM_CHA_SEC_ABOVE)
			cfg80211_chandef_create(&ch_switch.chandef, new_chan,
						NL80211_CHAN_HT40PLUS);
		else if (elems->sec_chan_offs[0] == IEEE80211_HT_PARAM_CHA_SEC_BELOW)
			cfg80211_chandef_create(&ch_switch.chandef, new_chan,
						NL80211_CHAN_HT40MINUS);
	}
	if (!cfg80211_chandef_usable(local->hw.wiphy, &ch_switch.chandef,
				     IEEE80211_CHAN_DISABLED))
		cfg80211_chandef_create(&ch_switch.chandef, new_chan,
					NL80211_CHAN_NO_HT);
	ch_switch.block_tx = mode;
	ch_switch.count = (u8)count;
	ch_switch.delay = (u32)count * sdata->vif.bss_conf.beacon_int;

	sdata_info(sdata, "AP %pM switches to channel %d MHz (count %d)\n",
		   sdata->deflink.mgd.bssid, freq, count);
	if (drv_pre_channel_switch(sdata, &ch_switch)) {
		sdata_info(sdata, "preparing for channel switch failed, disconnecting\n");
		wiphy_work_queue(local->hw.wiphy,
				 &sdata->u.mgd.csa_connection_drop_work);
		return;
	}
	sdata->vif.bss_conf.csa_active = true;
	link->csa_chanreq.oper = ch_switch.chandef;
	link->csa_chanreq.ap.chan = NULL;
	link->csa_block_tx = ch_switch.block_tx;
	if (link->csa_block_tx)
		ieee80211_stop_vif_queues(local, sdata,
					  IEEE80211_QUEUE_STOP_REASON_CSA);
	cfg80211_ch_switch_started_notify(sdata->dev, &ch_switch.chandef, 0,
					  ch_switch.count, ch_switch.block_tx);
	if (local->ops->channel_switch) {
		/* the driver does the switch and calls chswitch_done */
		drv_channel_switch(local, sdata, &ch_switch);
		return;
	}
	/* the switch happens after count beacon intervals */
	wiphy_delayed_work_queue(local->hw.wiphy, &sdata->u.mgd.csa_work,
				 TU_TO_JIFFIES(ch_switch.delay ?: 1));
}

static void ieee80211_csa_switch_work(struct wiphy *wiphy,
				      struct wiphy_work *work)
{
	struct ieee80211_sub_if_data *sdata =
		container_of(work, struct ieee80211_sub_if_data,
			     u.mgd.csa_work.work);
	struct ieee80211_link_data *link = &sdata->deflink;
	struct ieee80211_local *local = sdata->local;
	u64 changed = 0;
	int ret;

	lockdep_assert_wiphy(wiphy);
	if (!sdata->vif.bss_conf.csa_active)
		return;
	/* our channel follows (a driver with its own channel_switch did
	 * the switch itself and called ieee80211_chswitch_done) */
	ret = 0;
	if (!cfg80211_chandef_identical(&link->chanreq.oper,
					&link->csa_chanreq.oper)) {
		ret = ieee80211_link_change_chanreq(link, &link->csa_chanreq,
						    &changed);
		if (ret) {
			/* the new channel is not compatible: use it anew */
			ret = ieee80211_link_use_channel(link, &link->csa_chanreq,
							 IEEE80211_CHANCTX_SHARED);
		}
	}
	if (ret) {
		sdata_info(sdata, "failed to switch channel, disconnecting\n");
		wiphy_work_queue(local->hw.wiphy,
				 &sdata->u.mgd.csa_connection_drop_work);
		return;
	}
	sdata->vif.bss_conf.csa_active = false;
	if (link->csa_block_tx) {
		ieee80211_wake_vif_queues(local, sdata,
					  IEEE80211_QUEUE_STOP_REASON_CSA);
		link->csa_block_tx = false;
	}
	drv_post_channel_switch(link);
	cfg80211_ch_switch_notify(sdata->dev, &link->chanreq.oper, 0);
	/* beacons on the new channel */
	ieee80211_sta_reset_beacon_monitor(sdata);
	ieee80211_sta_reset_conn_monitor(sdata);
}

/* A beacon (or probe response) of our AP updates its BSS entry and the
 * link's beacon rate. */
static void n80211_rx_bss_info(struct ieee80211_link_data *link,
			       struct ieee80211_mgmt *mgmt, size_t len,
			       struct ieee80211_rx_status *rx_status)
{
	struct ieee80211_local *local = link->sdata->local;
	struct ieee80211_channel *channel;
	struct cfg80211_bss *cbss;

	lockdep_assert_wiphy(local->hw.wiphy);
	channel = ieee80211_get_channel_khz(local->hw.wiphy,
					    ieee80211_rx_status_to_khz(rx_status));
	if (!channel)
		return;
	cbss = ieee80211_bss_info_update(local, rx_status, mgmt, len, channel);
	if (cbss) {
		link->conf->beacon_rate =
			((struct ieee80211_bss *)cbss->priv)->beacon_rate;
		cfg80211_put_bss(local->hw.wiphy, cbss);
	}
}

static void ieee80211_rx_mgmt_beacon(struct ieee80211_link_data *link,
				     struct ieee80211_hdr *hdr, size_t len,
				     struct ieee80211_rx_status *rx_status)
{
	struct ieee80211_sub_if_data *sdata = link->sdata;
	struct ieee80211_if_managed *ifmgd = &sdata->u.mgd;
	struct ieee80211_mgmt *mgmt = (void *)hdr;
	struct ieee80211_local *local = sdata->local;
	struct ieee802_11_elems *elems;
	struct ieee80211_elems_parse_params parse_params = {
		.link_id = -1,
		.from_ap = true,
	};
	size_t baselen;
	u64 changed = 0;
	u32 ncrc;
	u8 *variable;

	lockdep_assert_wiphy(local->hw.wiphy);
	if (len < 24 + 12)
		return;
	variable = mgmt->u.beacon.variable;
	baselen = (size_t)(variable - (u8 *)mgmt);
	if (baselen > len)
		return;
	/* association waits for this AP's first beacon (DTIM period) */
	if (ifmgd->assoc_data && ifmgd->assoc_data->need_beacon &&
	    ether_addr_equal(mgmt->bssid, ifmgd->assoc_data->ap_addr)) {
		parse_params.start = variable;
		parse_params.len = len - baselen;
		elems = ieee802_11_parse_elems_full(&parse_params);
		if (!elems)
			return;
		if (elems->dtim_period)
			link->mgd.dtim_period = elems->dtim_period;
		link->mgd.have_beacon = true;
		ifmgd->assoc_data->need_beacon = false;
		/* the BSS entry takes this beacon (its elements, its rate) */
		n80211_rx_bss_info(link, mgmt, len, rx_status);
		if (ieee80211_hw_check(&local->hw, TIMING_BEACON_ONLY)) {
			link->conf->sync_tsf =
				le64_to_cpu(mgmt->u.beacon.timestamp);
			link->conf->sync_device_ts =
				rx_status->device_timestamp;
			link->conf->sync_dtim_count = elems->dtim_count;
		}
		kfree(elems);
		/* continue the association */
		ifmgd->assoc_data->timeout = jiffies;
		ifmgd->assoc_data->timeout_started = true;
		run_again(sdata, ifmgd->assoc_data->timeout);
		return;
	}
	if (!ieee80211_sta_associated(sdata))
		return;
	/* Process beacon from the current BSS */
	if (!ether_addr_equal(mgmt->bssid, link->mgd.bssid))
		return;

	/* the beacon tracking */
	if (!link->mgd.have_beacon) {
		link->mgd.have_beacon = true;
		changed |= BSS_CHANGED_BEACON_INFO;
		ieee80211_recalc_ps_vif(sdata);
	}
	ifmgd->beacon_loss_count = 0;
	ieee80211_sta_reset_beacon_monitor(sdata);
	if (!(rx_status->flag & RX_FLAG_NO_SIGNAL_VAL)) {
		ifmgd->last_beacon_signal_update = jiffies;
		ewma_avg_signal_add(&ifmgd->ave_beacon_signal,
				    (unsigned long)(-rx_status->signal * 16));
		ifmgd->count_beacon_signal++;
		ieee80211_cqm_rssi_check(sdata, rx_status->signal);
	}
	/* a probe for a lost connection got its answer */
	if (ifmgd->flags & IEEE80211_STA_CONNECTION_POLL) {
		ifmgd->flags &= ~IEEE80211_STA_CONNECTION_POLL;
		ifmgd->probe_send_count = 0;
		ieee80211_sta_reset_conn_monitor(sdata);
		ieee80211_recalc_ps_vif(sdata);
	}

	parse_params.start = variable;
	parse_params.len = len - baselen;
	parse_params.filter = BIT_ULL(WLAN_EID_ERP_INFO) |
			      BIT_ULL(WLAN_EID_HT_OPERATION) |
			      BIT_ULL(WLAN_EID_PWR_CONSTRAINT) |
			      BIT_ULL(WLAN_EID_CHANNEL_SWITCH) |
			      BIT_ULL(WLAN_EID_EXT_CHANSWITCH_ANN) |
			      BIT_ULL(WLAN_EID_SECONDARY_CHANNEL_OFFSET);
	parse_params.crc = 0;
	elems = ieee802_11_parse_elems_full(&parse_params);
	if (!elems)
		return;
	ncrc = elems->crc;
	if (elems->wmm_param)
		ncrc = crc32_le(ncrc, elems->wmm_param, elems->wmm_param_len);
	/* the beacon timing of every beacon, for drivers that synchronise
	 * to it (before the change check: always the newest) */
	if (ieee80211_hw_check(&local->hw, TIMING_BEACON_ONLY)) {
		link->conf->sync_tsf = le64_to_cpu(mgmt->u.beacon.timestamp);
		link->conf->sync_device_ts = rx_status->device_timestamp;
		link->conf->sync_dtim_count = elems->dtim_count;
	}

	/* channel switch: every beacon counts the switch down */
	if (elems->ch_switch_ie || elems->ext_chansw_ie)
		ieee80211_sta_process_chanswitch(link, elems,
						 le64_to_cpu(mgmt->u.beacon.timestamp));
	if (elems->dtim_period && link->conf->dtim_period != elems->dtim_period) {
		link->conf->dtim_period = elems->dtim_period;
		changed |= BSS_CHANGED_BEACON_INFO;
	}
	/* the TIM while the stack dozes for the radio (ps.c) */
	ieee80211_ps_client_beacon(sdata, elems);
	if (link->mgd.beacon_crc_valid && link->mgd.beacon_crc == ncrc)
		goto out;
	link->mgd.beacon_crc = ncrc;
	link->mgd.beacon_crc_valid = true;
	n80211_rx_bss_info(link, mgmt, len, rx_status);

	if (!link->mgd.disable_wmm_tracking &&
	    ieee80211_sta_wmm_params(local, link, elems->wmm_param,
				     elems->wmm_param_len,
				     elems->mu_edca_param_set))
		changed |= BSS_CHANGED_QOS;
	ieee80211_handle_erp(sdata, le16_to_cpu(mgmt->u.beacon.capab_info),
			     elems->erp_info != NULL,
			     elems->erp_info ? elems->erp_info[0] : 0,
			     &changed);
	if (elems->ht_operation &&
	    link->conf->ht_operation_mode !=
		    le16_to_cpu(elems->ht_operation->operation_mode)) {
		link->conf->ht_operation_mode =
			le16_to_cpu(elems->ht_operation->operation_mode);
		changed |= BSS_CHANGED_HT;
	}
	if (elems->pwr_constr_elem) {
		struct ieee80211_channel *chan = n80211_link_channel(link);
		int pwr = chan ? chan->max_power - elems->pwr_constr_elem[0] :
				 IEEE80211_UNSET_POWER_LEVEL;

		if (chan && pwr != link->ap_power_level) {
			link->ap_power_level = pwr;
			ieee80211_recalc_txpower(link, false);
			changed |= BSS_CHANGED_TXPOWER;
		}
	}
out:
	if (changed)
		ieee80211_link_info_change_notify(sdata, link, changed);
	kfree(elems);
}

void ieee80211_sta_beacon_rx(struct ieee80211_link_data *link,
			     struct ieee80211_hdr *hdr, size_t len,
			     struct ieee80211_rx_status *rx_status)
{
	ieee80211_rx_mgmt_beacon(link, hdr, len, rx_status);
}

/* ===========================================================================
 * SA Query
 * ======================================================================== */

void ieee80211_process_sa_query_req(struct ieee80211_sub_if_data *sdata,
				    struct ieee80211_mgmt *mgmt, size_t len)
{
	struct ieee80211_local *local = sdata->local;
	sk_buff_t *skb;
	struct ieee80211_mgmt *resp;

	if (len < IEEE80211_MIN_ACTION_SIZE(sa_query))
		return;
	if (!ether_addr_equal(mgmt->da, sdata->vif.addr)) {
		/* Not to own unicast address */
		return;
	}
	if (!ether_addr_equal(mgmt->sa, sdata->deflink.mgd.bssid) ||
	    !ether_addr_equal(mgmt->bssid, sdata->deflink.mgd.bssid)) {
		/* Not from the current AP or not associated yet. */
		return;
	}
	skb = dev_alloc_skb(sizeof(*resp) + local->hw.extra_tx_headroom);
	if (skb == NULL)
		return;
	skb_reserve(skb, local->hw.extra_tx_headroom);
	resp = skb_put_zero(skb, 24);
	memcpy(resp->da, mgmt->sa, ETH_ALEN);
	memcpy(resp->sa, sdata->vif.addr, ETH_ALEN);
	memcpy(resp->bssid, sdata->deflink.mgd.bssid, ETH_ALEN);
	resp->frame_control = cpu_to_le16(IEEE80211_FTYPE_MGMT |
					  IEEE80211_STYPE_ACTION);
	skb_put(skb, 1 + 1 + sizeof(resp->u.action.sa_query));
	resp->u.action.category = WLAN_CATEGORY_SA_QUERY;
	resp->u.action.action_code = WLAN_ACTION_SA_QUERY_RESPONSE;
	memcpy(resp->u.action.sa_query.trans_id,
	       mgmt->u.action.sa_query.trans_id, WLAN_SA_QUERY_TR_ID_LEN);
	ieee80211_tx_skb(sdata, skb);
}

/* ===========================================================================
 * The interface work for a station
 * ======================================================================== */

void ieee80211_sta_rx_queued_mgmt(struct ieee80211_sub_if_data *sdata,
				  sk_buff_t *skb)
{
	struct ieee80211_rx_status *rx_status;
	struct ieee80211_mgmt *mgmt;
	u16 fc;

	lockdep_assert_wiphy(sdata->local->hw.wiphy);
	if (skb->len < 24)
		return;
	rx_status = (struct ieee80211_rx_status *)skb->cb;
	mgmt = (struct ieee80211_mgmt *)skb->data;
	fc = le16_to_cpu(mgmt->frame_control);
	switch (fc & IEEE80211_FCTL_STYPE) {
	case IEEE80211_STYPE_BEACON:
		ieee80211_rx_mgmt_beacon(&sdata->deflink, (void *)mgmt,
					 skb->len, rx_status);
		break;
	case IEEE80211_STYPE_PROBE_RESP:
		/* a probe response to us updates the BSS entry */
		if (skb->len >= offsetof(struct ieee80211_mgmt,
					 u.probe_resp.variable) &&
		    (ether_addr_equal(mgmt->da, sdata->vif.addr) ||
		     (rx_status->band == NL80211_BAND_6GHZ &&
		      is_broadcast_ether_addr(mgmt->da))))
			n80211_rx_bss_info(&sdata->deflink, mgmt, skb->len,
					   rx_status);
		/* a probe of a lost connection answered */
		if (ieee80211_sta_associated(sdata) &&
		    ether_addr_equal(mgmt->bssid, sdata->deflink.mgd.bssid) &&
		    (sdata->u.mgd.flags & IEEE80211_STA_CONNECTION_POLL)) {
			sdata->u.mgd.flags &= ~IEEE80211_STA_CONNECTION_POLL;
			sdata->u.mgd.probe_send_count = 0;
			ieee80211_sta_reset_conn_monitor(sdata);
			ieee80211_recalc_ps_vif(sdata);
		}
		break;
	case IEEE80211_STYPE_AUTH:
		ieee80211_rx_mgmt_auth(sdata, mgmt, skb->len);
		break;
	case IEEE80211_STYPE_DEAUTH:
		ieee80211_rx_mgmt_deauth(sdata, mgmt, skb->len);
		break;
	case IEEE80211_STYPE_DISASSOC:
		ieee80211_rx_mgmt_disassoc(sdata, mgmt, skb->len);
		break;
	case IEEE80211_STYPE_ASSOC_RESP:
	case IEEE80211_STYPE_REASSOC_RESP:
		ieee80211_rx_mgmt_assoc_resp(sdata, mgmt, skb->len);
		break;
	case IEEE80211_STYPE_ACTION:
		if (skb->len < IEEE80211_MIN_ACTION_SIZE(action_code))
			break;
		if (mgmt->u.action.category == WLAN_CATEGORY_SA_QUERY &&
		    mgmt->u.action.action_code ==
			    WLAN_ACTION_SA_QUERY_REQUEST) {
			ieee80211_process_sa_query_req(sdata, mgmt, skb->len);
		} else if (mgmt->u.action.category ==
				   WLAN_CATEGORY_SPECTRUM_MGMT &&
			   mgmt->u.action.action_code ==
				   WLAN_ACTION_SPCT_CHL_SWITCH) {
			struct ieee802_11_elems *elems;
			size_t ies_len;

			if (skb->len < IEEE80211_MIN_ACTION_SIZE(chan_switch))
				break;
			ies_len = skb->len -
				  IEEE80211_MIN_ACTION_SIZE(chan_switch);
			elems = ieee802_11_parse_elems(mgmt->u.action.chan_switch.variable,
						       ies_len, true, NULL);
			if (elems && !elems->parse_error)
				ieee80211_sta_process_chanswitch(&sdata->deflink,
								 elems, 0);
			kfree(elems);
		}
		break;
	default:
		break;
	}
}

void ieee80211_sta_rx_queued_ext(struct ieee80211_sub_if_data *sdata,
				 sk_buff_t *skb)
{
	(void)sdata;
	(void)skb;
}

static void ieee80211_mgd_probe_ap_send(struct ieee80211_sub_if_data *sdata)
{
	struct ieee80211_if_managed *ifmgd = &sdata->u.mgd;
	struct ieee80211_local *local = sdata->local;
	const u8 *dst = sdata->deflink.mgd.bssid;
	unsigned long timeout;

	lockdep_assert_wiphy(local->hw.wiphy);
	ifmgd->probe_send_count++;
	if (ieee80211_hw_check(&local->hw, REPORTS_TX_ACK_STATUS)) {
		ifmgd->nullfunc_probe_acked = false;
		ieee80211_send_nullfunc(local, sdata, false);
	} else {
		sk_buff_t *skb;
		struct ieee80211_channel *chan = n80211_link_channel(&sdata->deflink);

		if (!chan)
			return;
		skb = ieee80211_build_probe_req(sdata, sdata->vif.addr, dst,
						(u32)-1, chan, sdata->vif.cfg.ssid,
						sdata->vif.cfg.ssid_len, NULL, 0,
						IEEE80211_PROBE_FLAG_DIRECTED);
		if (skb)
			ieee80211_tx_skb(sdata, skb);
	}
	ifmgd->probe_timeout = jiffies + IEEE80211_PROBE_WAIT;
	timeout = ifmgd->probe_timeout;
	run_again(sdata, timeout);
}

static void ieee80211_mgd_probe_ap(struct ieee80211_sub_if_data *sdata,
				   bool beacon)
{
	struct ieee80211_if_managed *ifmgd = &sdata->u.mgd;

	lockdep_assert_wiphy(sdata->local->hw.wiphy);
	if (!ieee80211_sdata_running(sdata) || !ieee80211_sta_associated(sdata))
		return;
	if (sdata->local->scanning)
		return;
	if (sdata->vif.bss_conf.csa_active)
		return;
	if (ifmgd->flags & IEEE80211_STA_CONNECTION_POLL)
		return; /* already probing */
	if (beacon) {
		ifmgd->beacon_loss_count++;
		cfg80211_cqm_beacon_loss_notify(sdata->dev, GFP_KERNEL);
	}
	ifmgd->probe_send_count = 0;
	ifmgd->flags |= IEEE80211_STA_CONNECTION_POLL;
	/* awake while the AP is probed */
	ieee80211_recalc_ps_vif(sdata);
	ieee80211_mgd_probe_ap_send(sdata);
}

void ieee80211_sta_tx_notify(struct ieee80211_sub_if_data *sdata,
			     struct ieee80211_hdr *hdr, bool ack, u16 tx_time)
{
	(void)tx_time;
	if (!ieee80211_is_any_nullfunc(hdr->frame_control))
		return;
	if (ack)
		WRITE_ONCE(sdata->u.mgd.nullfunc_probe_acked, true);
	if (ack && (READ_ONCE(sdata->u.mgd.flags) &
		    IEEE80211_STA_CONNECTION_POLL))
		wiphy_work_queue(sdata->local->hw.wiphy, &sdata->work);
}

static void ieee80211_beacon_connection_loss_work(struct wiphy *wiphy,
						  struct wiphy_work *work)
{
	struct ieee80211_sub_if_data *sdata =
		container_of(work, struct ieee80211_sub_if_data,
			     u.mgd.beacon_connection_loss_work);
	struct ieee80211_if_managed *ifmgd = &sdata->u.mgd;

	(void)wiphy;
	if (!ieee80211_sta_associated(sdata))
		return;
	if (ifmgd->connection_loss) {
		sdata_info(sdata, "Connection to AP %pM lost\n",
			   sdata->deflink.mgd.bssid);
		__ieee80211_disconnect(sdata, WLAN_REASON_DISASSOC_DUE_TO_INACTIVITY,
				       true, false);
	} else {
		ieee80211_mgd_probe_ap(sdata, true);
	}
}

static void ieee80211_csa_connection_drop_work(struct wiphy *wiphy,
					       struct wiphy_work *work)
{
	struct ieee80211_sub_if_data *sdata =
		container_of(work, struct ieee80211_sub_if_data,
			     u.mgd.csa_connection_drop_work);

	(void)wiphy;
	if (sdata->vif.bss_conf.csa_active) {
		sdata->vif.bss_conf.csa_active = false;
		if (sdata->deflink.csa_block_tx) {
			ieee80211_wake_vif_queues(sdata->local, sdata,
						  IEEE80211_QUEUE_STOP_REASON_CSA);
			sdata->deflink.csa_block_tx = false;
		}
	}
	__ieee80211_disconnect(sdata, WLAN_REASON_UNSPECIFIED, true, true);
}

static void ieee80211_sta_monitor_work(struct wiphy *wiphy,
				       struct wiphy_work *work)
{
	struct ieee80211_sub_if_data *sdata =
		container_of(work, struct ieee80211_sub_if_data,
			     u.mgd.monitor_work);

	(void)wiphy;
	ieee80211_mgd_probe_ap(sdata, false);
}

void ieee80211_sta_work(struct ieee80211_sub_if_data *sdata)
{
	struct ieee80211_local *local = sdata->local;
	struct ieee80211_if_managed *ifmgd = &sdata->u.mgd;

	lockdep_assert_wiphy(local->hw.wiphy);
	if (local->in_reconfig)
		return;

	/* the TX status of the connection frames */
	if (READ_ONCE(ifmgd->status_received)) {
		__le16 fc = READ_ONCE(ifmgd->status_fc);
		bool acked = READ_ONCE(ifmgd->status_acked);

		WRITE_ONCE(ifmgd->status_received, false);
		if (ifmgd->auth_data && ieee80211_is_auth(fc)) {
			if (acked) {
				if (ifmgd->auth_data->algorithm == WLAN_AUTH_SAE)
					ifmgd->auth_data->timeout =
						jiffies + IEEE80211_AUTH_TIMEOUT_SAE;
				else
					ifmgd->auth_data->timeout =
						jiffies + IEEE80211_AUTH_TIMEOUT_LONG;
				run_again(sdata, ifmgd->auth_data->timeout);
			} else {
				ifmgd->auth_data->timeout = jiffies - 1;
			}
			ifmgd->auth_data->timeout_started = true;
		} else if (ifmgd->assoc_data &&
			   !ifmgd->assoc_data->comeback &&
			   (ieee80211_is_assoc_req(fc) ||
			    ieee80211_is_reassoc_req(fc))) {
			if (acked) {
				ifmgd->assoc_data->timeout =
					jiffies + IEEE80211_ASSOC_TIMEOUT_LONG;
				run_again(sdata, ifmgd->assoc_data->timeout);
			} else {
				ifmgd->assoc_data->timeout = jiffies - 1;
			}
			ifmgd->assoc_data->timeout_started = true;
		}
	}

	if (ifmgd->auth_data && ifmgd->auth_data->timeout_started &&
	    time_after(jiffies, ifmgd->auth_data->timeout)) {
		if (ifmgd->auth_data->done || ifmgd->auth_data->waiting) {
			/* ok ... we waited for assoc or continuation but
			 * userspace didn't do it, so kill the auth data */
			ieee80211_destroy_auth_data(sdata, false);
		} else if (ieee80211_auth(sdata)) {
			u8 ap_addr[ETH_ALEN];
			struct ieee80211_event event = {
				.type = MLME_EVENT,
				.u.mlme.data = AUTH_EVENT,
				.u.mlme.status = MLME_TIMEOUT,
			};

			memcpy(ap_addr, ifmgd->auth_data->ap_addr, ETH_ALEN);
			ieee80211_destroy_auth_data(sdata, false);
			cfg80211_auth_timeout(sdata->dev, ap_addr);
			drv_event_callback(sdata->local, sdata, &event);
		}
	} else if (ifmgd->auth_data && ifmgd->auth_data->timeout_started) {
		run_again(sdata, ifmgd->auth_data->timeout);
	}

	if (ifmgd->assoc_data && ifmgd->assoc_data->timeout_started &&
	    time_after(jiffies, ifmgd->assoc_data->timeout)) {
		if ((ifmgd->assoc_data->need_beacon &&
		     !sdata->deflink.mgd.have_beacon) ||
		    ieee80211_do_assoc(sdata)) {
			struct ieee80211_event event = {
				.type = MLME_EVENT,
				.u.mlme.data = ASSOC_EVENT,
				.u.mlme.status = MLME_TIMEOUT,
			};
			struct cfg80211_assoc_failure data = {
				.bss[0] = ifmgd->assoc_data->bss,
				.timeout = true,
			};

			ieee80211_destroy_assoc_data(sdata, false, false);
			cfg80211_assoc_failure(sdata->dev, &data);
			drv_event_callback(sdata->local, sdata, &event);
		}
	} else if (ifmgd->assoc_data && ifmgd->assoc_data->timeout_started) {
		run_again(sdata, ifmgd->assoc_data->timeout);
	}

	/* the connection probe */
	if (ieee80211_sta_associated(sdata) &&
	    (ifmgd->flags & IEEE80211_STA_CONNECTION_POLL)) {
		if (ieee80211_hw_check(&local->hw, REPORTS_TX_ACK_STATUS) &&
		    READ_ONCE(ifmgd->nullfunc_probe_acked)) {
			/* the AP acked our null frame: alive */
			ifmgd->flags &= ~IEEE80211_STA_CONNECTION_POLL;
			ifmgd->probe_send_count = 0;
			ieee80211_sta_reset_conn_monitor(sdata);
			ieee80211_sta_reset_beacon_monitor(sdata);
			ieee80211_recalc_ps_vif(sdata);
		} else if (time_is_after_jiffies(ifmgd->probe_timeout)) {
			run_again(sdata, ifmgd->probe_timeout);
		} else if (ifmgd->probe_send_count < IEEE80211_MAX_PROBE_TRIES) {
			sdata_dbg(sdata, "No ack/response from AP for probe, try %i of %i\n",
				  ifmgd->probe_send_count,
				  IEEE80211_MAX_PROBE_TRIES);
			ieee80211_mgd_probe_ap_send(sdata);
		} else {
			/* We actually lost the connection ... or did we?
			 * Let's make sure! */
			ifmgd->flags &= ~IEEE80211_STA_CONNECTION_POLL;
			sdata_info(sdata, "No ack/response from AP %pM after %d tries, disconnecting\n",
				   sdata->deflink.mgd.bssid,
				   IEEE80211_MAX_PROBE_TRIES);
			__ieee80211_disconnect(sdata,
					       WLAN_REASON_DISASSOC_DUE_TO_INACTIVITY,
					       true, false);
		}
	}
}

/* ===========================================================================
 * Set-up, stop, restart
 * ======================================================================== */

void ieee80211_sta_setup_sdata(struct ieee80211_sub_if_data *sdata)
{
	struct ieee80211_if_managed *ifmgd = &sdata->u.mgd;

	wiphy_work_init(&ifmgd->monitor_work, ieee80211_sta_monitor_work);
	wiphy_work_init(&ifmgd->beacon_connection_loss_work,
			ieee80211_beacon_connection_loss_work);
	wiphy_work_init(&ifmgd->csa_connection_drop_work,
			ieee80211_csa_connection_drop_work);
	wiphy_delayed_work_init(&ifmgd->csa_work, ieee80211_csa_switch_work);
	wiphy_work_init(&ifmgd->request_smps_work,
			ieee80211_request_smps_mgd_work);
	timer_setup(&ifmgd->timer, ieee80211_sta_timer, 0);
	timer_setup(&ifmgd->bcn_mon_timer, ieee80211_sta_bcn_mon_timer, 0);
	timer_setup(&ifmgd->conn_mon_timer, ieee80211_sta_conn_mon_timer, 0);
	ifmgd->flags = 0;
	ifmgd->powersave = sdata->wdev.ps;
	ifmgd->rssi_min_thold = 0;
	ifmgd->rssi_max_thold = 0;
	sdata->deflink.mgd.wmm_last_param_set = -1;
	sdata->deflink.mgd.mu_edca_last_param_set = -1;
	sdata->deflink.mgd.conn.mode = IEEE80211_CONN_MODE_LEGACY;
	ewma_avg_signal_init(&ifmgd->ave_beacon_signal);
}

void ieee80211_mgd_stop(struct ieee80211_sub_if_data *sdata)
{
	struct ieee80211_if_managed *ifmgd = &sdata->u.mgd;
	struct wiphy *wiphy = sdata->local->hw.wiphy;

	lockdep_assert_wiphy(wiphy);
	/* the MLME's own frames and work stop; the connection ends in
	 * ieee80211_sta_connection_lost() (called by the caller) */
	wiphy_work_cancel(wiphy, &ifmgd->monitor_work);
	wiphy_work_cancel(wiphy, &ifmgd->beacon_connection_loss_work);
	wiphy_work_cancel(wiphy, &ifmgd->csa_connection_drop_work);
	wiphy_work_cancel(wiphy, &ifmgd->request_smps_work);
	wiphy_delayed_work_cancel(wiphy, &ifmgd->csa_work);
	if (ifmgd->assoc_data)
		ieee80211_destroy_assoc_data(sdata, false, true);
	if (ifmgd->auth_data)
		ieee80211_destroy_auth_data(sdata, false);
	timer_delete_sync(&ifmgd->timer);
}

void ieee80211_mgd_quiesce(struct ieee80211_sub_if_data *sdata)
{
	ieee80211_mgd_stop(sdata);
}

void ieee80211_sta_restart(struct ieee80211_sub_if_data *sdata)
{
	struct ieee80211_if_managed *ifmgd = &sdata->u.mgd;

	lockdep_assert_wiphy(sdata->local->hw.wiphy);
	if (!ieee80211_sta_associated(sdata))
		return;
	/* the connection survives a firmware restart: watch it again */
	ifmgd->flags &= ~IEEE80211_STA_CONNECTION_POLL;
	ifmgd->probe_send_count = 0;
	ieee80211_sta_reset_beacon_monitor(sdata);
	ieee80211_sta_reset_conn_monitor(sdata);
	ieee80211_recalc_ps_vif(sdata);
}

void ieee80211_mlme_notify_scan_completed(struct ieee80211_local *local)
{
	struct ieee80211_sub_if_data *sdata;

	/* Restart STA timers */
	list_for_each_entry(sdata, &local->interfaces, list) {
		if (ieee80211_sdata_running(sdata) &&
		    sdata->vif.type == NL80211_IFTYPE_STATION)
			wiphy_work_queue(local->hw.wiphy, &sdata->work);
	}
}

void ieee80211_mgd_conn_tx(struct ieee80211_sub_if_data *sdata)
{
	(void)sdata;
}

void ieee80211_sta_handle_tspec_ac_params(struct ieee80211_sub_if_data *s)
{
	(void)s;
}

int ieee80211_mgd_set_cqm(struct ieee80211_sub_if_data *sdata)
{
	sdata->u.mgd.last_cqm_event_signal = 0;
	return 0;
}

/* ===========================================================================
 * Driver API
 * ======================================================================== */

void ieee80211_beacon_loss(struct ieee80211_vif *vif)
{
	struct ieee80211_sub_if_data *sdata = vif_to_sdata(vif);
	struct ieee80211_hw *hw = &sdata->local->hw;

	WARN_ON(!ieee80211_hw_check(hw, CONNECTION_MONITOR) &&
		!(vif->driver_flags & IEEE80211_VIF_BEACON_FILTER));
	sdata->u.mgd.connection_loss = false;
	wiphy_work_queue(hw->wiphy, &sdata->u.mgd.beacon_connection_loss_work);
}
EXPORT_SYMBOL(ieee80211_beacon_loss);

void ieee80211_connection_loss(struct ieee80211_vif *vif)
{
	struct ieee80211_sub_if_data *sdata = vif_to_sdata(vif);
	struct ieee80211_hw *hw = &sdata->local->hw;

	sdata->u.mgd.connection_loss = true;
	wiphy_work_queue(hw->wiphy, &sdata->u.mgd.beacon_connection_loss_work);
}
EXPORT_SYMBOL(ieee80211_connection_loss);

void ieee80211_disconnect(struct ieee80211_vif *vif, bool reconnect)
{
	struct ieee80211_sub_if_data *sdata = vif_to_sdata(vif);

	(void)reconnect;
	sdata->u.mgd.connection_loss = true;
	wiphy_work_queue(sdata->local->hw.wiphy,
			 &sdata->u.mgd.beacon_connection_loss_work);
}
EXPORT_SYMBOL(ieee80211_disconnect);

void ieee80211_cqm_rssi_notify(struct ieee80211_vif *vif,
			       enum nl80211_cqm_rssi_threshold_event rssi_event,
			       s32 rssi_level, gfp_t gfp)
{
	struct ieee80211_sub_if_data *sdata = vif_to_sdata(vif);

	cfg80211_cqm_rssi_notify(sdata->dev, rssi_event, rssi_level, gfp);
}
EXPORT_SYMBOL(ieee80211_cqm_rssi_notify);

void ieee80211_cqm_beacon_loss_notify(struct ieee80211_vif *vif, gfp_t gfp)
{
	struct ieee80211_sub_if_data *sdata = vif_to_sdata(vif);

	cfg80211_cqm_beacon_loss_notify(sdata->dev, gfp);
}
EXPORT_SYMBOL(ieee80211_cqm_beacon_loss_notify);

void ieee80211_chswitch_done(struct ieee80211_vif *vif, bool success,
			     unsigned int link_id)
{
	struct ieee80211_sub_if_data *sdata = vif_to_sdata(vif);

	(void)link_id;
	/* Drivers call this from any context, also from their own
	 * channel switch operations with their locks held: the switch is
	 * finished (or the connection dropped) by a work, never here. */
	if (!success) {
		sdata_info(sdata, "driver channel switch failed, disconnecting\n");
		wiphy_work_queue(sdata->local->hw.wiphy,
				 &sdata->u.mgd.csa_connection_drop_work);
		return;
	}
	/* the switch work finishes the job under the wiphy lock */
	wiphy_delayed_work_queue(sdata->local->hw.wiphy,
				 &sdata->u.mgd.csa_work, 0);
}
EXPORT_SYMBOL(ieee80211_chswitch_done);

void ieee80211_channel_switch_disconnect(struct ieee80211_vif *vif)
{
	struct ieee80211_sub_if_data *sdata = vif_to_sdata(vif);

	wiphy_work_queue(sdata->local->hw.wiphy,
			 &sdata->u.mgd.csa_connection_drop_work);
}
EXPORT_SYMBOL(ieee80211_channel_switch_disconnect);

void ieee80211_request_smps(struct ieee80211_vif *vif, unsigned int link_id,
			    enum ieee80211_smps_mode smps_mode)
{
	struct ieee80211_sub_if_data *sdata = vif_to_sdata(vif);

	if (WARN_ON_ONCE(vif->type != NL80211_IFTYPE_STATION || link_id))
		return;
	sdata->deflink.mgd.driver_smps_mode = smps_mode;
	wiphy_work_queue(sdata->local->hw.wiphy,
			 &sdata->u.mgd.request_smps_work);
}
EXPORT_SYMBOL_GPL(ieee80211_request_smps);

struct sk_buff *ieee80211_ap_probereq_get(struct ieee80211_hw *hw,
					  struct ieee80211_vif *vif)
{
	struct ieee80211_sub_if_data *sdata = vif_to_sdata(vif);
	struct ieee80211_if_managed *ifmgd = &sdata->u.mgd;
	struct cfg80211_bss *cbss = sdata->deflink.mgd.bss;
	const struct element *ssid;
	sk_buff_t *skb;

	(void)ifmgd;
	if (WARN_ON(sdata->vif.type != NL80211_IFTYPE_STATION) || !cbss)
		return NULL;
	rcu_read_lock();
	ssid = ieee80211_bss_get_elem(cbss, WLAN_EID_SSID);
	if (WARN_ONCE(!ssid || ssid->datalen > IEEE80211_MAX_SSID_LEN,
		      "invalid SSID element (len=%d)", ssid ? ssid->datalen : -1))
		ssid = NULL;
	skb = ieee80211_probereq_get(hw, sdata->vif.addr,
				     ssid ? ssid->data : NULL,
				     ssid ? ssid->datalen : 0, 0);
	rcu_read_unlock();
	if (skb) {
		struct ieee80211_mgmt *mgmt = (void *)skb->data;

		memcpy(mgmt->da, cbss->bssid, ETH_ALEN);
		memcpy(mgmt->bssid, cbss->bssid, ETH_ALEN);
	}
	return skb;
}
EXPORT_SYMBOL(ieee80211_ap_probereq_get);

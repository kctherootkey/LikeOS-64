/* LikeOS net80211 -- the SoftMAC stack: radio allocation and registration,
 * the deferred (tasklet) receive and transmit-status paths, the receive
 * filter, the hardware configuration and the stack's start-up.
 *
 * net80211 is our implementation of the SoftMAC driver interface
 * (include/net/mac80211.h): drivers that leave the 802.11 MAC to the host
 * (iwlwifi, mt76, rtw88/89, ath9k-12k, rtlwifi, rt2x00, b43) register a
 * struct ieee80211_hw here; net80211 registers the wiphy with the wireless
 * core (cfg80211 API, kernel/net/wireless) and offers it the cfg80211_ops
 * of cfg.c, creates the net devices ("wlan%d"), runs the station MLME,
 * scanning, keys and the data path between the net devices and the driver.
 *
 * Locking
 * -------
 *   rtnl_lock
 *     -> wiphy->mtx (wiphy_lock(): the configuration lock.  Every driver
 *        call that may sleep (start/stop, add/remove_interface, config,
 *        bss/link_info_changed, sta_state, set_key, chanctx ops, hw_scan,
 *        ampdu_action, flush ...) is made with it held -- the contract of
 *        the driver interface.  Station add/remove and state changes,
 *        key add/remove, interface add/remove/up/down, scanning and the
 *        MLME all run under it (the MLME from wiphy_work).
 *        -> local->iflist_mtx (only for the non-atomic interface
 *           iterator, which drivers call with or without the wiphy lock)
 *        -> spinlocks, all leaves:
 *             local->queue_stop_reason_lock (irqsave: drivers stop/wake
 *               queues from interrupts)
 *             local->active_txq_lock[ac] (bh: the TXQ scheduler)
 *             txqi->lock (bh: one per intermediate TX queue; the only
 *               lock a transmitted frame takes, never a global one)
 *             sta->lock, sta->rate_ctrl_lock, key->u.tkip.txlock,
 *             tid_rx->reorder_lock, frags->lock, local->ack_status_lock
 *   Lookups on the data path are RCU: interfaces (local->interfaces),
 *   stations (local->sta_hash), keys (sta->ptk[], link->gtk[],
 *   sdata->keys[], default key pointers), the fast-xmit/fast-rx caches
 *   and the channel context of a link.  Writers hold the wiphy lock and
 *   publish with rcu_assign_pointer; freed objects wait for a grace period
 *   (synchronize_net or kfree_rcu).
 *   Receive runs in the driver's NAPI poll (the NET_RX softirq, a kernel
 *   thread here) or in local->tasklet for ieee80211_rx_irqsafe; it never
 *   sleeps and takes no global lock.  Frames the MLME must handle go to
 *   sdata->skb_queue and are processed by sdata->work (wiphy_work, wiphy
 *   lock held).  TX status may come from any context but hard IRQ; the
 *   _irqsafe variants queue to local->tasklet.
 *   No lock is held across a call to the network core's receive path or
 *   a netlink send that could block (kernel sends never block).
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "ieee80211_i.h"

struct n80211_stats n80211_stats;

const int ieee802_1d_to_ac[8] = {
	IEEE80211_AC_BE, IEEE80211_AC_BK, IEEE80211_AC_BK, IEEE80211_AC_BE,
	IEEE80211_AC_VI, IEEE80211_AC_VI, IEEE80211_AC_VO, IEEE80211_AC_VO
};

/* management frame subtypes user space may register for and send */
static const struct ieee80211_txrx_stypes
n80211_default_mgmt_stypes[NUM_NL80211_IFTYPES] = {
	[NL80211_IFTYPE_STATION] = {
		.tx = 0xffff,
		.rx = BIT(IEEE80211_STYPE_ACTION >> 4) |
		      BIT(IEEE80211_STYPE_AUTH >> 4) |
		      BIT(IEEE80211_STYPE_PROBE_REQ >> 4),
	},
	[NL80211_IFTYPE_P2P_CLIENT] = {
		.tx = 0xffff,
		.rx = BIT(IEEE80211_STYPE_ACTION >> 4) |
		      BIT(IEEE80211_STYPE_PROBE_REQ >> 4),
	},
	[NL80211_IFTYPE_AP] = {
		.tx = 0xffff,
		.rx = BIT(IEEE80211_STYPE_ASSOC_REQ >> 4) |
		      BIT(IEEE80211_STYPE_REASSOC_REQ >> 4) |
		      BIT(IEEE80211_STYPE_PROBE_REQ >> 4) |
		      BIT(IEEE80211_STYPE_DISASSOC >> 4) |
		      BIT(IEEE80211_STYPE_AUTH >> 4) |
		      BIT(IEEE80211_STYPE_DEAUTH >> 4) |
		      BIT(IEEE80211_STYPE_ACTION >> 4),
	},
	[NL80211_IFTYPE_AP_VLAN] = {
		/* as the AP */
		.tx = 0xffff,
		.rx = BIT(IEEE80211_STYPE_ASSOC_REQ >> 4) |
		      BIT(IEEE80211_STYPE_REASSOC_REQ >> 4) |
		      BIT(IEEE80211_STYPE_PROBE_REQ >> 4) |
		      BIT(IEEE80211_STYPE_DISASSOC >> 4) |
		      BIT(IEEE80211_STYPE_AUTH >> 4) |
		      BIT(IEEE80211_STYPE_DEAUTH >> 4) |
		      BIT(IEEE80211_STYPE_ACTION >> 4),
	},
	[NL80211_IFTYPE_P2P_DEVICE] = {
		.tx = 0xffff,
		.rx = BIT(IEEE80211_STYPE_ACTION >> 4) |
		      BIT(IEEE80211_STYPE_PROBE_REQ >> 4),
	},
};

static const u32 n80211_default_ciphers[] = {
	WLAN_CIPHER_SUITE_WEP40,
	WLAN_CIPHER_SUITE_WEP104,
	WLAN_CIPHER_SUITE_TKIP,
	WLAN_CIPHER_SUITE_CCMP,
	WLAN_CIPHER_SUITE_CCMP_256,
	WLAN_CIPHER_SUITE_GCMP,
	WLAN_CIPHER_SUITE_GCMP_256,
	/* management frame protection: offered only with MFP_CAPABLE */
	WLAN_CIPHER_SUITE_AES_CMAC,
	WLAN_CIPHER_SUITE_BIP_CMAC_256,
	WLAN_CIPHER_SUITE_BIP_GMAC_128,
	WLAN_CIPHER_SUITE_BIP_GMAC_256,
};

/* ===========================================================================
 * Filter and hardware configuration
 * ======================================================================== */

static u64 n80211_prepare_multicast(struct ieee80211_local *local)
{
	struct ieee80211_sub_if_data *sdata;
	struct netdev_hw_addr addrs[NETDEV_MC_MAX];
	struct netdev_hw_addr_list list = { .count = 0, .a = addrs };

	/* union of the multicast lists of all running interfaces */
	rcu_read_lock();
	list_for_each_entry_rcu(sdata, &local->interfaces, list) {
		struct net_device *dev = sdata->dev;
		u8 snap[NETDEV_MC_MAX][6];
		int all = 0, n;

		if (!dev || !ieee80211_sdata_running(sdata))
			continue;
		n = dev_mc_snapshot(dev, snap, NETDEV_MC_MAX, &all);
		for (int i = 0; i < n && list.count < NETDEV_MC_MAX; i++) {
			bool dup = false;

			for (int j = 0; j < list.count; j++)
				if (ether_addr_equal(addrs[j].addr, snap[i]))
					dup = true;
			if (dup)
				continue;
			memcpy(addrs[list.count].addr, snap[i], ETH_ALEN);
			addrs[list.count].users = 1;
			list.count++;
		}
	}
	rcu_read_unlock();
	return drv_prepare_multicast(local, &list);
}

void ieee80211_configure_filter(struct ieee80211_local *local)
{
	unsigned int changed_flags;
	unsigned int new_flags = 0;
	u64 mc;

	lockdep_assert_wiphy(local->hw.wiphy);
	if (!local->started)
		return;
	if (local->fif_fcsfail)
		new_flags |= FIF_FCSFAIL;
	if (local->fif_plcpfail)
		new_flags |= FIF_PLCPFAIL;
	if (local->fif_control)
		new_flags |= FIF_CONTROL;
	if (local->fif_other_bss)
		new_flags |= FIF_OTHER_BSS;
	if (local->fif_pspoll)
		new_flags |= FIF_PSPOLL;
	if (local->rx_mcast_action_reg)
		new_flags |= FIF_MCAST_ACTION;
	if (local->probe_req_reg)
		new_flags |= FIF_PROBE_REQ;
	{
		struct ieee80211_sub_if_data *sdata;

		list_for_each_entry(sdata, &local->interfaces, list)
			if (ieee80211_sdata_running(sdata) && sdata->dev &&
			    (sdata->dev->flags & (IFF_PROMISC | IFF_ALLMULTI)))
				new_flags |= FIF_ALLMULTI;
	}
	if (test_bit(SCAN_SW_SCANNING, &local->scanning) ||
	    test_bit(SCAN_ONCHANNEL_SCANNING, &local->scanning))
		new_flags |= FIF_BCN_PRBRESP_PROMISC;

	mc = n80211_prepare_multicast(local);
	changed_flags = local->filter_flags ^ new_flags;
	/* be a bit nasty: the driver must not set flags we did not ask for */
	new_flags |= (1U << 31);
	drv_configure_filter(local, changed_flags, &new_flags, mc);
	WARN_ON(new_flags & (1U << 31));
	local->filter_flags = new_flags & ~(1U << 31);
}

static void ieee80211_reconfig_filter(struct wiphy *wiphy,
				      struct wiphy_work *work)
{
	struct ieee80211_local *local =
		container_of(work, struct ieee80211_local, reconfig_filter);

	(void)wiphy;
	ieee80211_configure_filter(local);
}

void ieee80211_hw_conf_init(struct ieee80211_local *local)
{
	u32 changed = ~(IEEE80211_CONF_CHANGE_CHANNEL |
			IEEE80211_CONF_CHANGE_POWER |
			IEEE80211_CONF_CHANGE_SMPS);

	lockdep_assert_wiphy(local->hw.wiphy);
	if (local->emulate_chanctx) {
		struct ieee80211_chanctx *ctx;

		ctx = list_first_entry_or_null(&local->chanctx_list,
					       struct ieee80211_chanctx, list);
		changed |= ieee80211_calc_hw_conf_chan(local,
						       ctx ? &ctx->conf : NULL);
	}
	WARN_ON(drv_config(local, -1, changed));
}

int ieee80211_hw_config(struct ieee80211_local *local, u32 changed)
{
	int ret = 0;

	might_sleep();
	if (!local->emulate_chanctx)
		changed &= ~(IEEE80211_CONF_CHANGE_CHANNEL |
			     IEEE80211_CONF_CHANGE_SMPS);
	if (changed && local->open_count) {
		ret = drv_config(local, -1, changed);
		/* Return 0 if the device is running: the channel stays
		 * untouched on errors other than unsupported channels. */
		if (ret && ret != -EINVAL)
			ret = 0;
	}
	return ret;
}

/* ===========================================================================
 * BSS / link / vif configuration changes
 * ======================================================================== */

#define BSS_CHANGED_VIF_CFG_FLAGS                                             \
	(BSS_CHANGED_ASSOC | BSS_CHANGED_IDLE | BSS_CHANGED_PS |              \
	 BSS_CHANGED_IBSS | BSS_CHANGED_ARP_FILTER | BSS_CHANGED_SSID |       \
	 BSS_CHANGED_MLD_VALID_LINKS | BSS_CHANGED_MLD_TTLM)

static bool n80211_notify_ok(struct ieee80211_sub_if_data *sdata)
{
	if (!sdata->local->started)
		return false;
	if (!check_sdata_in_driver(sdata))
		return false;
	return true;
}

void ieee80211_vif_cfg_change_notify(struct ieee80211_sub_if_data *sdata,
				     u64 changed)
{
	struct ieee80211_local *local = sdata->local;

	WARN_ON_ONCE(changed & ~BSS_CHANGED_VIF_CFG_FLAGS);
	if (!changed || sdata->vif.type == NL80211_IFTYPE_AP_VLAN)
		return;
	if (!n80211_notify_ok(sdata))
		return;
	drv_vif_cfg_changed(local, sdata, changed);
}

void ieee80211_link_info_change_notify(struct ieee80211_sub_if_data *sdata,
				       struct ieee80211_link_data *link,
				       u64 changed)
{
	struct ieee80211_local *local = sdata->local;

	WARN_ON_ONCE(changed & BSS_CHANGED_VIF_CFG_FLAGS);
	if (!changed || sdata->vif.type == NL80211_IFTYPE_AP_VLAN)
		return;
	if (!n80211_notify_ok(sdata))
		return;
	drv_link_info_changed(local, sdata, link->conf, (int)link->link_id,
			      changed);
}

void ieee80211_bss_info_change_notify(struct ieee80211_sub_if_data *sdata,
				      u64 changed)
{
	struct ieee80211_local *local = sdata->local;

	if (!changed || sdata->vif.type == NL80211_IFTYPE_AP_VLAN)
		return;
	if (!n80211_notify_ok(sdata))
		return;
	if (local->ops->link_info_changed) {
		u64 vif = changed & BSS_CHANGED_VIF_CFG_FLAGS;
		u64 lnk = changed & ~BSS_CHANGED_VIF_CFG_FLAGS;

		if (vif)
			drv_vif_cfg_changed(local, sdata, vif);
		if (lnk)
			drv_link_info_changed(local, sdata,
					      &sdata->vif.bss_conf, 0, lnk);
	} else if (local->ops->bss_info_changed) {
		local->ops->bss_info_changed(&local->hw, &sdata->vif,
					     &sdata->vif.bss_conf, changed);
	}
}

u32 ieee80211_reset_erp_info(struct ieee80211_sub_if_data *sdata)
{
	sdata->vif.bss_conf.use_cts_prot = false;
	sdata->vif.bss_conf.use_short_preamble = false;
	sdata->vif.bss_conf.use_short_slot = false;
	return BSS_CHANGED_ERP_CTS_PROT | BSS_CHANGED_ERP_PREAMBLE |
	       BSS_CHANGED_ERP_SLOT;
}

/* ===========================================================================
 * Deferred receive and transmit status (tasklet)
 * ======================================================================== */

/* skb->pkt_type values of the tasklet queue entries */
#define IEEE80211_RX_MSG 1
#define IEEE80211_TX_STATUS_MSG 2

void ieee80211_tasklet_handler(struct tasklet_struct *t)
{
	struct ieee80211_local *local = from_tasklet(local, t, tasklet);
	sk_buff_t *skb;

	while ((skb = skb_dequeue(&local->skb_queue)) ||
	       (skb = skb_dequeue(&local->skb_queue_unreliable))) {
		switch (skb->pkt_type) {
		case IEEE80211_RX_MSG:
			/* Clear skb->pkt_type in order to not confuse kernel
			 * netstack. */
			skb->pkt_type = 0;
			ieee80211_rx(&local->hw, skb);
			break;
		case IEEE80211_TX_STATUS_MSG:
			skb->pkt_type = 0;
			ieee80211_tx_status_skb(&local->hw, skb);
			break;
		default:
			WARN(1, "unknown type %d\n", skb->pkt_type);
			dev_kfree_skb(skb);
			break;
		}
	}
}

void ieee80211_rx_irqsafe(struct ieee80211_hw *hw, struct sk_buff *skb)
{
	struct ieee80211_local *local = hw_to_local(hw);

	BUILD_BUG_ON(sizeof(struct ieee80211_rx_status) > sizeof(skb->cb));
	skb->pkt_type = IEEE80211_RX_MSG;
	skb_queue_tail(&local->skb_queue, skb);
	tasklet_schedule(&local->tasklet);
}
EXPORT_SYMBOL(ieee80211_rx_irqsafe);

void ieee80211_tx_status_irqsafe(struct ieee80211_hw *hw, struct sk_buff *skb)
{
	struct ieee80211_local *local = hw_to_local(hw);
	int tmp;

	skb->pkt_type = IEEE80211_TX_STATUS_MSG;
	skb_queue_tail(skb->pkt_type == IEEE80211_TX_STATUS_MSG &&
			       (IEEE80211_SKB_CB(skb)->flags &
				IEEE80211_TX_CTL_REQ_TX_STATUS) ?
		       &local->skb_queue : &local->skb_queue_unreliable,
		       skb);
	tmp = (int)skb_queue_len(&local->skb_queue) +
	      (int)skb_queue_len(&local->skb_queue_unreliable);
	/* bound the unreliable status queue (frames without status wish) */
	while (tmp > 128 &&
	       (skb = skb_dequeue(&local->skb_queue_unreliable))) {
		ieee80211_free_txskb(hw, skb);
		tmp--;
		local->tx_status_drop++;
	}
	tasklet_schedule(&local->tasklet);
}
EXPORT_SYMBOL(ieee80211_tx_status_irqsafe);

/* ===========================================================================
 * Restart after a firmware crash
 * ======================================================================== */

void ieee80211_restart_hw(struct ieee80211_hw *hw)
{
	struct ieee80211_local *local = hw_to_local(hw);

	/* use this reason, ieee80211_reconfig will unblock it */
	ieee80211_stop_queues_by_reason(hw, IEEE80211_MAX_QUEUE_MAP,
					IEEE80211_QUEUE_STOP_REASON_SUSPEND,
					false);
	/* Something went wrong while the hardware was in operation: the
	 * restart work re-adds interfaces, stations and keys. */
	local->in_reconfig = true;
	queue_work(system_freezable_wq, &local->restart_work);
}
EXPORT_SYMBOL(ieee80211_restart_hw);

void ieee80211_restart_work(struct work_struct *work)
{
	struct ieee80211_local *local =
		container_of(work, struct ieee80211_local, restart_work);
	struct ieee80211_sub_if_data *sdata;
	int ret;

	flush_workqueue(local->workqueue);

	rtnl_lock();
	wiphy_lock(local->hw.wiphy);
	/* a scan or ROC in progress is gone with the firmware */
	if (test_bit(SCAN_HW_SCANNING, &local->scanning) ||
	    test_bit(SCAN_SW_SCANNING, &local->scanning)) {
		struct cfg80211_scan_info info = { .aborted = true };

		if (local->hw_scan_req)
			ieee80211_scan_completed(&local->hw, &info);
	}
	list_for_each_entry(sdata, &local->interfaces, list) {
		/* the frames held for the MLME are stale */
		if (ieee80211_sdata_running(sdata))
			wiphy_work_cancel(local->hw.wiphy, &sdata->work);
		if (sdata->vif.bss_conf.csa_active)
			sdata->vif.bss_conf.csa_active = false;
	}
	ieee80211_scan_cancel(local);
	/* make sure any new ROC will consider local->in_reconfig */
	wiphy_delayed_work_flush(local->hw.wiphy, &local->roc_work);
	wiphy_work_flush(local->hw.wiphy, &local->hw_roc_done);
	/* wait for the RCU readers of the old state */
	synchronize_net();

	ret = ieee80211_reconfig(local);
	n80211_report_restart(local, ret);
	wiphy_unlock(local->hw.wiphy);
	if (ret)
		cfg80211_shutdown_all_interfaces(local->hw.wiphy);
	rtnl_unlock();
}

/* ===========================================================================
 * Allocation and registration
 * ======================================================================== */

struct ieee80211_hw *ieee80211_alloc_hw_nm(size_t priv_data_len,
					   const struct ieee80211_ops *ops,
					   const char *requested_name)
{
	struct ieee80211_local *local;
	struct wiphy *wiphy;
	size_t priv_size;
	bool emulate_chanctx;
	int i;

	if (WARN_ON(!ops->tx || !ops->start || !ops->stop || !ops->config ||
		    !ops->add_interface || !ops->remove_interface ||
		    !ops->configure_filter || !ops->wake_tx_queue))
		return NULL;
	if (WARN_ON(ops->sta_state && (ops->sta_add || ops->sta_remove)))
		return NULL;
	if (WARN_ON(!!ops->link_info_changed != !!ops->vif_cfg_changed ||
		    (ops->link_info_changed && ops->bss_info_changed)))
		return NULL;

	/* all or none of the channel context operations */
	if (ops->add_chanctx == ieee80211_emulate_add_chanctx &&
	    ops->remove_chanctx == ieee80211_emulate_remove_chanctx &&
	    ops->change_chanctx == ieee80211_emulate_change_chanctx) {
		if (WARN_ON(ops->assign_vif_chanctx ||
			    ops->unassign_vif_chanctx))
			return NULL;
		emulate_chanctx = true;
	} else {
		if (WARN_ON(ops->add_chanctx == ieee80211_emulate_add_chanctx ||
			    ops->remove_chanctx == ieee80211_emulate_remove_chanctx ||
			    ops->change_chanctx == ieee80211_emulate_change_chanctx))
			return NULL;
		if (WARN_ON(!ops->add_chanctx || !ops->remove_chanctx ||
			    !ops->change_chanctx || !ops->assign_vif_chanctx ||
			    !ops->unassign_vif_chanctx))
			return NULL;
		emulate_chanctx = false;
	}

	/* wiphy | local | driver private data (NETDEV_ALIGN each) */
	priv_size = ALIGN(sizeof(*local), NETDEV_ALIGN) + priv_data_len;
	wiphy = wiphy_new_nm(&n80211_config_ops, (int)priv_size,
			     requested_name);
	if (!wiphy)
		return NULL;

	wiphy->mgmt_stypes = n80211_default_mgmt_stypes;
	wiphy->privid = (void *)&n80211_config_ops;
	wiphy->flags |= WIPHY_FLAG_NETNS_OK | WIPHY_FLAG_4ADDR_AP |
			WIPHY_FLAG_4ADDR_STATION |
			WIPHY_FLAG_REPORTS_OBSS |
			WIPHY_FLAG_OFFCHAN_TX;
	/* client power save on by default; a driver clears this before it
	 * registers when it wants the radio constantly awake */
	wiphy->flags |= WIPHY_FLAG_PS_ON_BY_DEFAULT;
	if (emulate_chanctx || ops->remain_on_channel)
		wiphy->flags |= WIPHY_FLAG_HAS_REMAIN_ON_CHANNEL;
	wiphy->features |= NL80211_FEATURE_SK_TX_STATUS |
			   NL80211_FEATURE_SAE |
			   NL80211_FEATURE_HT_IBSS |
			   NL80211_FEATURE_VIF_TXPOWER |
			   NL80211_FEATURE_MAC_ON_CREATE |
			   NL80211_FEATURE_USERSPACE_MPM |
			   NL80211_FEATURE_FULL_AP_CLIENT_STATE;
	wiphy_ext_feature_set(wiphy, NL80211_EXT_FEATURE_FILS_STA);
	wiphy_ext_feature_set(wiphy,
			      NL80211_EXT_FEATURE_CONTROL_PORT_OVER_NL80211);
	wiphy_ext_feature_set(wiphy,
			      NL80211_EXT_FEATURE_CONTROL_PORT_NO_PREAUTH);
	wiphy_ext_feature_set(wiphy,
			      NL80211_EXT_FEATURE_CONTROL_PORT_OVER_NL80211_TX_STATUS);
	wiphy_ext_feature_set(wiphy, NL80211_EXT_FEATURE_SCAN_FREQ_KHZ);
	wiphy_ext_feature_set(wiphy, NL80211_EXT_FEATURE_POWERED_ADDR_CHANGE);
	wiphy->bss_param_support = WIPHY_BSS_PARAM_CTS_PROT |
				   WIPHY_BSS_PARAM_SHORT_PREAMBLE |
				   WIPHY_BSS_PARAM_SHORT_SLOT_TIME |
				   WIPHY_BSS_PARAM_BASIC_RATES |
				   WIPHY_BSS_PARAM_AP_ISOLATE |
				   WIPHY_BSS_PARAM_HT_OPMODE |
				   WIPHY_BSS_PARAM_P2P_CTWINDOW |
				   WIPHY_BSS_PARAM_P2P_OPPPS;
	if (!ops->hw_scan) {
		wiphy->features |= NL80211_FEATURE_LOW_PRIORITY_SCAN |
				   NL80211_FEATURE_AP_SCAN;
		wiphy_ext_feature_set(wiphy,
				      NL80211_EXT_FEATURE_SCAN_RANDOM_SN);
		wiphy_ext_feature_set(wiphy,
				      NL80211_EXT_FEATURE_SCAN_MIN_PREQ_CONTENT);
	}
	if (emulate_chanctx || ops->remain_on_channel)
		wiphy_ext_feature_set(wiphy, NL80211_EXT_FEATURE_DEL_IBSS_STA);
	if (!ops->set_key) {
		wiphy->flags |= WIPHY_FLAG_IBSS_RSN;
		wiphy_ext_feature_set(wiphy, NL80211_EXT_FEATURE_CAN_REPLACE_PTK0);
	}
	wiphy_ext_feature_set(wiphy, NL80211_EXT_FEATURE_TXQS);
	wiphy_ext_feature_set(wiphy, NL80211_EXT_FEATURE_RRM);
	wiphy->bss_priv_size = sizeof(struct ieee80211_bss);

	local = wiphy_priv(wiphy);
	local->hw.wiphy = wiphy;
	local->hw.priv = (char *)local + ALIGN(sizeof(*local), NETDEV_ALIGN);
	local->ops = ops;
	local->use_chanctx = true;
	local->emulate_chanctx = emulate_chanctx;
	/* a config() driver follows a channel switch of its AP through
	 * the emulated channel context */
	if (emulate_chanctx)
		ieee80211_hw_set(&local->hw, CHANCTX_STA_CSA);

	/* defaults the driver may override before registering */
	local->hw.queues = 1;
	local->hw.max_rates = 1;
	local->hw.max_report_rates = 0;
	local->hw.max_rx_aggregation_subframes = IEEE80211_MAX_AMPDU_BUF_HT;
	local->hw.max_tx_aggregation_subframes = IEEE80211_MAX_AMPDU_BUF_HT;
	local->hw.offchannel_tx_hw_queue = IEEE80211_INVAL_HW_QUEUE;
	local->hw.conf.long_frame_max_tx_count = wiphy->retry_long;
	local->hw.conf.short_frame_max_tx_count = wiphy->retry_short;
	local->hw.radiotap_mcs_details = IEEE80211_RADIOTAP_MCS_HAVE_MCS |
					 IEEE80211_RADIOTAP_MCS_HAVE_GI |
					 IEEE80211_RADIOTAP_MCS_HAVE_BW;
	local->hw.radiotap_vht_details = IEEE80211_RADIOTAP_VHT_KNOWN_GI |
					 IEEE80211_RADIOTAP_VHT_KNOWN_BANDWIDTH;
	local->hw.uapsd_queues = IEEE80211_DEFAULT_UAPSD_QUEUES;
	local->hw.uapsd_max_sp_len = IEEE80211_DEFAULT_MAX_SP_LEN;
	local->hw.max_mtu = IEEE80211_MAX_DATA_LEN;
	local->hw.weight_multiplier = 1;
	local->hw.tx_sk_pacing_shift = 7;
	local->user_power_level = IEEE80211_UNSET_POWER_LEVEL;
	wiphy->ht_capa_mod_mask = NULL;
	wiphy->vht_capa_mod_mask = NULL;

	/* the extended capabilities: operating mode notification always
	 * (more bits at registration); a driver may point the wiphy at its
	 * own before it registers */
	local->ext_capa[7] = WLAN_EXT_CAPA8_OPMODE_NOTIF;
	wiphy->extended_capabilities = local->ext_capa;
	wiphy->extended_capabilities_mask = local->ext_capa;
	wiphy->extended_capabilities_len = ARRAY_SIZE(local->ext_capa);

	INIT_LIST_HEAD(&local->interfaces);
	INIT_LIST_HEAD(&local->mon_list);
	mutex_init(&local->iflist_mtx);
	spin_lock_init(&local->queue_stop_reason_lock);
	for (i = 0; i < IEEE80211_NUM_ACS; i++) {
		INIT_LIST_HEAD(&local->active_txqs[i]);
		spin_lock_init(&local->active_txq_lock[i]);
	}
	local->airtime_flags = 0;
	ieee80211_ps_init(local); /* power save timers/works, AQL (ps.c) */
	INIT_LIST_HEAD(&local->chanctx_list);
	spin_lock_init(&local->ack_status_lock);
	sta_info_init(local);
	for (i = 0; i < IEEE80211_MAX_QUEUES; i++)
		skb_queue_head_init(&local->pending[i]);
	tasklet_setup(&local->tx_pending_tasklet, ieee80211_tx_pending);
	tasklet_setup(&local->wake_txqs_tasklet, ieee80211_wake_txqs);
	tasklet_setup(&local->tasklet, ieee80211_tasklet_handler);
	skb_queue_head_init(&local->skb_queue);
	skb_queue_head_init(&local->skb_queue_unreliable);
	skb_queue_head_init(&local->rx_skb_queue);
	wiphy_delayed_work_init(&local->scan_work, ieee80211_scan_work);
	INIT_WORK(&local->restart_work, ieee80211_restart_work);
	wiphy_work_init(&local->reconfig_filter, ieee80211_reconfig_filter);
	wiphy_work_init(&local->sched_scan_stopped_work,
			ieee80211_sched_scan_stopped_work);
	ieee80211_roc_setup(local);
	local->hw.radiotap_timestamp.units_pos = -1;
	local->hw.radiotap_timestamp.accuracy = -1;
	return &local->hw;
}
EXPORT_SYMBOL(ieee80211_alloc_hw_nm);

static int n80211_init_cipher_suites(struct ieee80211_local *local)
{
	struct wiphy *wiphy = local->hw.wiphy;
	bool have_mfp = ieee80211_hw_check(&local->hw, MFP_CAPABLE);
	u32 *suites;
	int n = 0;

	/* the driver controls the list itself (iwlwifi, ath10k ...) */
	if (ieee80211_hw_check(&local->hw, SW_CRYPTO_CONTROL) &&
	    wiphy->cipher_suites)
		return 0;
	if (wiphy->cipher_suites) {
		/* a driver-given list: keep it (software fallback covers the
		 * standard ciphers when the hardware refuses a key) */
		return 0;
	}
	suites = kmalloc_array(ARRAY_SIZE(n80211_default_ciphers),
			       sizeof(u32), GFP_KERNEL);
	if (!suites)
		return -ENOMEM;
	for (size_t i = 0; i < ARRAY_SIZE(n80211_default_ciphers); i++) {
		u32 c = n80211_default_ciphers[i];

		if (!have_mfp && (c == WLAN_CIPHER_SUITE_AES_CMAC ||
				  c == WLAN_CIPHER_SUITE_BIP_CMAC_256 ||
				  c == WLAN_CIPHER_SUITE_BIP_GMAC_128 ||
				  c == WLAN_CIPHER_SUITE_BIP_GMAC_256))
			continue;
		suites[n++] = c;
	}
	wiphy->cipher_suites = suites;
	wiphy->n_cipher_suites = n;
	local->wiphy_ciphers_allocated = true;
	return 0;
}

/* An IPv4 address of one of our station interfaces came or went: its
 * address list (the driver's ARP filter, ARP offload in WoWLAN) is
 * copied anew -- up to IEEE80211_BSS_ARP_ADDR_LIST_LEN addresses, the
 * count is all of them (a driver filters only while the list is
 * complete) -- and the driver is told while associated.  Process
 * context, rtnl held. */
static void ieee80211_ifa_changed(struct inetaddr_notifier *nb,
				  unsigned long event,
				  const struct inet_addr_event *ifa)
{
	struct ieee80211_local *local =
		container_of(nb, struct ieee80211_local, ifa_notifier);
	struct net_device *ndev = ifa->dev;
	struct wireless_dev *wdev = ndev->ieee80211_ptr;
	u32 addrs[IEEE80211_BSS_ARP_ADDR_LIST_LEN];
	struct ieee80211_sub_if_data *sdata;
	struct ieee80211_vif_cfg *vif_cfg;
	int c;

	(void)event;
	if (!wdev || wdev->wiphy != local->hw.wiphy || !wdev->registered)
		return;
	/* An unregistering interface loses its address on the way out;
	 * whoever removes it may hold the wiphy lock up the stack (its
	 * list was cleared already, as at ieee80211_remove_interfaces). */
	if (ndev->reg_state != NETREG_REGISTERED)
		return;
	sdata = IEEE80211_DEV_TO_SUB_IF(ndev);
	vif_cfg = &sdata->vif.cfg;
	/* the ARP filter exists in managed mode only */
	if (sdata->vif.type != NL80211_IFTYPE_STATION)
		return;

	wiphy_lock(local->hw.wiphy);
	c = inet_dev_addr_list(ndev, addrs, IEEE80211_BSS_ARP_ADDR_LIST_LEN);
	for (int i = 0; i < c && i < IEEE80211_BSS_ARP_ADDR_LIST_LEN; i++)
		vif_cfg->arp_addr_list[i] = cpu_to_be32(addrs[i]);
	vif_cfg->arp_addr_cnt = c;
	/* the driver only while associated (which implies up) */
	if (vif_cfg->assoc)
		ieee80211_vif_cfg_change_notify(sdata, BSS_CHANGED_ARP_FILTER);
	wiphy_unlock(local->hw.wiphy);
}

static int n80211_register_hw(struct ieee80211_hw *hw)
{
	struct ieee80211_local *local = hw_to_local(hw);
	struct wiphy *wiphy = hw->wiphy;
	enum nl80211_band band;
	int channels = 0, max_bitrates = 0, result;
	bool supp_ht = false, supp_vht = false, supp_he = false,
	     supp_eht = false;

	if (WARN_ON(local->registered))
		return -EALREADY;
	if (hw->max_report_rates == 0)
		hw->max_report_rates = hw->max_rates;
	if (WARN_ON(!wiphy->interface_modes))
		return -EINVAL;
	if (WARN_ON(hw->queues == 0))
		return -EINVAL;
	/* the queue count is used for feature tests: at most the maximum */
	if (hw->queues > IEEE80211_MAX_QUEUES)
		hw->queues = IEEE80211_MAX_QUEUES;
	if (WARN_ON(ieee80211_hw_check(hw, QUEUE_CONTROL) &&
		    hw->offchannel_tx_hw_queue >= hw->queues &&
		    hw->offchannel_tx_hw_queue != IEEE80211_INVAL_HW_QUEUE))
		return -EINVAL;
	if (WARN_ON(ieee80211_hw_check(hw, SUPPORTS_TX_FRAG) &&
		    !local->ops->set_frag_threshold))
		return -EINVAL;
	if (WARN_ON(local->hw.wiphy->interface_modes &
		    BIT(NL80211_IFTYPE_NAN) &&
		    (!local->ops->start_nan || !local->ops->stop_nan)))
		return -EINVAL;
	/* a driver with its own rate control must not get ours */
	if (!ieee80211_hw_check(hw, HAS_RATE_CONTROL) && hw->max_rates == 0)
		hw->max_rates = 1;

	for (band = 0; band < NUM_NL80211_BANDS; band++) {
		struct ieee80211_supported_band *sband = wiphy->bands[band];

		if (!sband)
			continue;
		if (!local->dflt_chandef.chan) {
			/* the first channel of the first band: the default
			 * (until a chanctx exists) */
			for (int i = 0; i < sband->n_channels; i++) {
				if (sband->channels[i].flags &
				    IEEE80211_CHAN_DISABLED)
					continue;
				cfg80211_chandef_create(&local->dflt_chandef,
							&sband->channels[i],
							NL80211_CHAN_NO_HT);
				break;
			}
			if (!local->dflt_chandef.chan &&
			    sband->n_channels)
				cfg80211_chandef_create(&local->dflt_chandef,
							&sband->channels[0],
							NL80211_CHAN_NO_HT);
			if (!local->hw.conf.chandef.chan)
				local->hw.conf.chandef = local->dflt_chandef;
			local->monitor_chanreq.oper = local->dflt_chandef;
		}
		channels += sband->n_channels;
		if (max_bitrates < sband->n_bitrates)
			max_bitrates = sband->n_bitrates;
		supp_ht = supp_ht || sband->ht_cap.ht_supported;
		supp_vht = supp_vht || sband->vht_cap.vht_supported;
		for (int i = 0; i < sband->n_iftype_data; i++) {
			const struct ieee80211_sband_iftype_data *iftd =
				&sband->iftype_data[i];

			supp_he = supp_he || iftd->he_cap.has_he;
			supp_eht = supp_eht || iftd->eht_cap.has_eht;
		}
		/* Our SM power save field starts as "disabled" (all chains
		 * usable): drivers leave it 0, which is "static" (one
		 * stream) in the elements we send.  All bits set: no mask. */
		if (sband->ht_cap.ht_supported)
			sband->ht_cap.cap |= WLAN_HT_CAP_SM_PS_DISABLED <<
					     IEEE80211_HT_CAP_SM_PS_SHIFT;
	}
	if (!channels)
		return -EINVAL;

	/* the signal unit of the BSS table and station dumps */
	if (ieee80211_hw_check(hw, SIGNAL_DBM))
		wiphy->signal_type = CFG80211_SIGNAL_TYPE_MBM;
	else if (ieee80211_hw_check(hw, SIGNAL_UNSPEC))
		wiphy->signal_type = CFG80211_SIGNAL_TYPE_UNSPEC;
	/* the control port may use another ethertype than EAPOL */
	wiphy->flags |= WIPHY_FLAG_CONTROL_PORT_PROTOCOL;
	wiphy->max_num_csa_counters = IEEE80211_MAX_CNTDWN_COUNTERS_NUM;

	/* The elements we add to every probe request (rates, DS parameter,
	 * HT/VHT/HE/EHT capabilities): the driver's scan element limit
	 * includes them, user space gets what is left. */
	{
		int ies = 4 + max_bitrates + 3;

		if (supp_ht)
			ies += 2 + (int)sizeof(struct ieee80211_ht_cap);
		if (supp_vht)
			ies += 2 + (int)sizeof(struct ieee80211_vht_cap);
		if (supp_he) {
			ies += 3 + (int)sizeof(struct ieee80211_he_cap_elem) +
			       (int)sizeof(struct ieee80211_he_mcs_nss_supp) +
			       IEEE80211_HE_PPE_THRES_MAX_LEN;
			if (wiphy->bands[NL80211_BAND_6GHZ])
				ies += 3 + (int)sizeof(struct ieee80211_he_6ghz_capa);
			if (supp_eht)
				ies += 3 +
				       (int)sizeof(struct ieee80211_eht_cap_elem) +
				       (int)sizeof(struct ieee80211_eht_mcs_nss_supp) +
				       IEEE80211_EHT_PPE_THRES_MAX_LEN;
		}
		if (!local->ops->hw_scan) {
			/* software scanning: our own limits */
			wiphy->max_scan_ssids = 4;
			wiphy->max_scan_ie_len = IEEE80211_MAX_DATA_LEN;
		}
		if (wiphy->max_scan_ie_len > ies)
			wiphy->max_scan_ie_len -= (u16)ies;
		else
			wiphy->max_scan_ie_len = 0;
	}

	/* A driver that does AP also does AP VLANs (in software: the
	 * driver never sees them); one that keeps the crypto to itself
	 * (SW_CRYPTO_CONTROL) offers them itself if it can send frames
	 * encrypted in software. */
	if (wiphy->interface_modes & BIT(NL80211_IFTYPE_AP) &&
	    !ieee80211_hw_check(hw, SW_CRYPTO_CONTROL)) {
		wiphy->interface_modes |= BIT(NL80211_IFTYPE_AP_VLAN);
		wiphy->software_iftypes |= BIT(NL80211_IFTYPE_AP_VLAN);
	}
	/* monitor is always possible (WANT_MONITOR_VIF or virtual) */
	wiphy->interface_modes |= BIT(NL80211_IFTYPE_MONITOR);
	wiphy->software_iftypes |= BIT(NL80211_IFTYPE_MONITOR);
	/* Multi-link operation is not offered: the wireless core does no MLO
	 * association and this stack runs every interface on link 0.  An
	 * EHT radio of a Wi-Fi 7 driver (iwlwifi mld) associates with an MLD
	 * AP as a single-link (non-MLD) EHT station; the driver sees
	 * vif->valid_links == 0 (ieee80211_vif_is_mld() false). */
	if (wiphy->flags & WIPHY_FLAG_SUPPORTS_MLO) {
		wiphy->flags &= ~WIPHY_FLAG_SUPPORTS_MLO;
		wiphy_info(wiphy, "multi-link operation not offered: single-link (EHT) connections\n");
	}
	/* airtime queue limits for drivers that ask for them (tx.c) */
	if (wiphy_ext_feature_isset(wiphy, NL80211_EXT_FEATURE_AQL))
		local->airtime_flags |= AIRTIME_USE_AQL;

	if (local->hw.wiphy->max_sched_scan_ie_len == 0 &&
	    local->ops->sched_scan_start)
		local->hw.wiphy->max_sched_scan_ie_len =
			wiphy->max_scan_ie_len;
	if (hw->max_signal <= 0 && ieee80211_hw_check(hw, SIGNAL_UNSPEC))
		hw->max_signal = 100;

	result = n80211_init_cipher_suites(local);
	if (result)
		return result;

	if (!local->ops->remain_on_channel)
		wiphy->max_remain_on_channel_duration = 5000;
	/* extended channel switching wherever a station follows a channel
	 * switch */
	if (ieee80211_hw_check(hw, CHANCTX_STA_CSA))
		local->ext_capa[0] |= WLAN_EXT_CAPA1_EXT_CHANNEL_SWITCHING;
	/* association to a non-transmitted BSS of a multiple BSSID set */
	if (ieee80211_hw_check(hw, SUPPORTS_MULTI_BSSID)) {
		wiphy->support_mbssid = true;
		if (ieee80211_hw_check(hw, SUPPORTS_ONLY_HE_MULTI_BSSID))
			wiphy->support_only_he_mbssid = true;
		else
			local->ext_capa[2] |=
				WLAN_EXT_CAPA3_MULTI_BSSID_SUPPORT;
	}
	if (local->ops->sched_scan_start && !wiphy->max_sched_scan_reqs)
		wiphy->max_sched_scan_reqs = 1;
	if (!ieee80211_hw_check(hw, SUPPORTS_PS))
		wiphy->flags &= ~WIPHY_FLAG_PS_ON_BY_DEFAULT;

	/* headroom: what the driver wants, the TX status radiotap and the
	 * IV of software encryption */
	local->tx_headroom = max_t(unsigned int,
				   hw->extra_tx_headroom +
					   IEEE80211_TX_STATUS_HEADROOM,
				   IEEE80211_ENCRYPT_HEADROOM);
	if (hw->max_listen_interval == 0)
		hw->max_listen_interval = 5;
	local->hw.conf.listen_interval = local->hw.max_listen_interval;
	local->dynamic_ps_forced_timeout = -1;
	if (!local->hw.max_nan_de_entries)
		local->hw.max_nan_de_entries = IEEE80211_MAX_NAN_INSTANCE_ID;
	if (!local->hw.weight_multiplier)
		local->hw.weight_multiplier = 1;
	/* nothing uses the radio yet: idle (see ieee80211_recalc_idle) */
	local->hw.conf.flags = IEEE80211_CONF_IDLE;

	local->workqueue = alloc_ordered_workqueue("%s", 0, wiphy_name(wiphy));
	if (!local->workqueue) {
		result = -ENOMEM;
		goto fail_workqueue;
	}

	if (!ieee80211_hw_check(hw, HAS_RATE_CONTROL)) {
		result = ieee80211_init_rate_ctrl_alg(local,
						      hw->rate_control_algorithm);
		if (result < 0) {
			wiphy_err(wiphy, "Failed to initialize rate control algorithm\n");
			goto fail_rate;
		}
	}

	ieee80211_cfg_init_wiphy(local);

	result = wiphy_register(wiphy);
	if (result < 0)
		goto fail_wiphy_register;

	/* every channel the regulatory core left enabled is now known */
	rtnl_lock();
	wiphy_lock(hw->wiphy);
	local->registered = true;
	if (!ieee80211_hw_check(hw, NO_AUTO_VIF)) {
		struct vif_params params = { 0 };

		result = ieee80211_if_add(local, "wlan%d", NET_NAME_ENUM, NULL,
					  NL80211_IFTYPE_STATION, &params);
		if (result)
			wiphy_warn(local->hw.wiphy,
				   "Failed to add default virtual iface\n");
	}
	wiphy_unlock(hw->wiphy);
	rtnl_unlock();

	local->ifa_notifier.fn = ieee80211_ifa_changed;
	inetaddr_notifier_register(&local->ifa_notifier);
	return 0;

fail_wiphy_register:
	rate_control_deinitialize(local);
fail_rate:
	destroy_workqueue(local->workqueue);
	local->workqueue = NULL;
fail_workqueue:
	if (local->wiphy_ciphers_allocated) {
		kfree(local->hw.wiphy->cipher_suites);
		local->hw.wiphy->cipher_suites = NULL;
		local->wiphy_ciphers_allocated = false;
	}
	return result;
}

int ieee80211_register_hw(struct ieee80211_hw *hw)
{
	int result = n80211_register_hw(hw);

	/* the same words as the wireless core's (wiphy_register) */
	if (result)
		wl_dev_driver_error(hw->wiphy->dev.parent, result,
				    "the wireless device could not be registered");
	return result;
}
EXPORT_SYMBOL(ieee80211_register_hw);

void ieee80211_unregister_hw(struct ieee80211_hw *hw)
{
	struct ieee80211_local *local = hw_to_local(hw);

	tasklet_kill(&local->tx_pending_tasklet);
	tasklet_kill(&local->tasklet);

	inetaddr_notifier_unregister(&local->ifa_notifier);

	rtnl_lock();
	wiphy_lock(hw->wiphy);
	wiphy_work_cancel(hw->wiphy, &local->reconfig_filter);
	wiphy_work_cancel(hw->wiphy, &local->sched_scan_stopped_work);
	ieee80211_remove_interfaces(local);
	ieee80211_ps_stop(local);
	local->registered = false;
	wiphy_unlock(hw->wiphy);
	rtnl_unlock();

	cancel_work_sync(&local->restart_work);
	ieee80211_clear_tx_pending(local);
	rate_control_deinitialize(local);

	if (skb_queue_len(&local->skb_queue) ||
	    skb_queue_len(&local->skb_queue_unreliable))
		wiphy_warn(local->hw.wiphy, "skb_queue not empty\n");
	skb_queue_purge(&local->skb_queue);
	skb_queue_purge(&local->skb_queue_unreliable);
	skb_queue_purge(&local->rx_skb_queue);
	ieee80211_ack_status_purge(local);

	wiphy_unregister(local->hw.wiphy);
	destroy_workqueue(local->workqueue);
	local->workqueue = NULL;
}
EXPORT_SYMBOL(ieee80211_unregister_hw);

void ieee80211_free_hw(struct ieee80211_hw *hw)
{
	struct ieee80211_local *local = hw_to_local(hw);
	mutex_destroy(&local->iflist_mtx);
	if (local->wiphy_ciphers_allocated) {
		kfree(local->hw.wiphy->cipher_suites);
		local->wiphy_ciphers_allocated = false;
	}
	kfree(local->int_scan_req);
	local->int_scan_req = NULL;
	sta_info_stop(local);
	wiphy_free(local->hw.wiphy);
}
EXPORT_SYMBOL(ieee80211_free_hw);

/* ===========================================================================
 * Start-up of the stack (wl_core_table, after cfg80211)
 * ======================================================================== */

int wl_init_net80211(void)
{
	int ret;

	memset(&n80211_stats, 0, sizeof(n80211_stats));
	ret = rc80211_minstrel_init();
	if (ret)
		pr_err("net80211: minstrel_ht registration failed (%d)\n", ret);
	return 0;
}

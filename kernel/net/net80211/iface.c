/* LikeOS net80211 -- virtual interfaces: creation and removal of the net
 * devices ("wlan%d"), bringing an interface up and down (the driver's
 * add/remove_interface, start/stop of the radio with the first/last
 * interface), interface type changes, the monitor interfaces, the
 * per-interface work that feeds received management frames to the MLME,
 * the intermediate TX queues of an interface and the link (link 0).
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "ieee80211_i.h"

/* ===========================================================================
 * Links
 * ======================================================================== */

static void ieee80211_csa_finalize_work(struct wiphy *wiphy,
					struct wiphy_work *work)
{
	(void)wiphy;
	(void)work;
	/* AP channel switch is not supported */
}

void ieee80211_link_init(struct ieee80211_sub_if_data *sdata, int link_id,
			 struct ieee80211_link_data *link,
			 struct ieee80211_bss_conf *link_conf)
{
	bool deflink = link_id < 0;

	if (link_id < 0)
		link_id = 0;
	link->sdata = sdata;
	link->link_id = (unsigned int)link_id;
	link->conf = link_conf;
	link_conf->link_id = (unsigned int)link_id;
	link_conf->vif = &sdata->vif;
	link->conf->bssid = link->mgd.bssid;
	link->ap_power_level = IEEE80211_UNSET_POWER_LEVEL;
	link->user_power_level = sdata->local->user_power_level;
	link_conf->txpower = INT_MIN;
	INIT_LIST_HEAD(&link->assigned_chanctx_list);
	INIT_LIST_HEAD(&link->reserved_chanctx_list);
	wiphy_work_init(&link->csa_finalize_work, ieee80211_csa_finalize_work);
	if (!deflink) {
		switch (sdata->vif.type) {
		case NL80211_IFTYPE_AP:
		case NL80211_IFTYPE_AP_VLAN:
			ether_addr_copy(link_conf->addr, sdata->wdev.links[link_id].addr);
			break;
		default:
			break;
		}
	}
	rcu_assign_pointer(sdata->vif.link_conf[link_id], link_conf);
	rcu_assign_pointer(sdata->link[link_id], link);
}

void ieee80211_link_stop(struct ieee80211_link_data *link)
{
	struct ieee80211_sub_if_data *sdata = link->sdata;

	wiphy_work_cancel(sdata->local->hw.wiphy, &link->csa_finalize_work);
	ieee80211_link_release_channel(link);
}

/* ===========================================================================
 * Intermediate TX queues
 * ======================================================================== */

void ieee80211_txq_init(struct ieee80211_sub_if_data *sdata,
			struct sta_info *sta, struct txq_info *txqi, int tid)
{
	spin_lock_init(&txqi->lock);
	skb_queue_head_init(&txqi->frags);
	skb_queue_head_init(&txqi->queue);
	INIT_LIST_HEAD(&txqi->schedule_order);
	txqi->sdata = sdata;
	txqi->txq.vif = &sdata->vif;
	if (!sta) {
		sdata->vif.txq = &txqi->txq;
		txqi->txq.tid = 0;
		txqi->txq.ac = IEEE80211_AC_BE;
		return;
	}
	if (tid == IEEE80211_NUM_TIDS) {
		if (sdata->vif.type == NL80211_IFTYPE_STATION) {
			/* drivers need opt-in for management MMPDU TXQ */
			if (!ieee80211_hw_check(&sdata->local->hw,
						STA_MMPDU_TXQ))
				return;
		} else if (!ieee80211_hw_check(&sdata->local->hw,
					       BUFF_MMPDU_TXQ)) {
			return;
		}
		txqi->txq.ac = IEEE80211_AC_VO;
	} else {
		txqi->txq.ac = (u8)ieee80211_ac_from_tid(tid);
	}
	txqi->txq.sta = &sta->sta;
	txqi->txq.tid = (u8)tid;
	sta->sta.txq[tid] = &txqi->txq;
}

void ieee80211_txq_purge(struct ieee80211_local *local, struct txq_info *txqi)
{
	struct sk_buff_head frames;
	unsigned int n;

	skb_queue_head_init(&frames);
	spin_lock_bh(&txqi->lock);
	n = skb_queue_len(&txqi->queue) + skb_queue_len(&txqi->frags);
	skb_queue_splice_tail_init(&txqi->frags, &frames);
	skb_queue_splice_tail_init(&txqi->queue, &frames);
	txqi->backlog_bytes = 0;
	txqi->backlog_packets = 0;
	spin_unlock_bh(&txqi->lock);
	ieee80211_purge_tx_queue_internal(&local->hw, &frames);
	if (n)
		ieee80211_txq_backlog_dec(txqi->sdata, n);

	spin_lock_bh(&local->active_txq_lock[txqi->txq.ac]);
	list_del_init(&txqi->schedule_order);
	spin_unlock_bh(&local->active_txq_lock[txqi->txq.ac]);
}

/* ===========================================================================
 * Interface work: management frames for the MLME, TX status of its frames
 * ======================================================================== */

static void ieee80211_iface_process_skb(struct ieee80211_local *local,
					struct ieee80211_sub_if_data *sdata,
					sk_buff_t *skb)
{
	struct ieee80211_mgmt *mgmt = (void *)skb->data;

	(void)local;
	if (skb->len >= 24 + 4 && ieee80211_is_action(mgmt->frame_control) &&
	    mgmt->u.action.category == WLAN_CATEGORY_BACK) {
		struct sta_info *sta;

		sta = sta_info_get_bss(sdata, mgmt->sa);
		if (!sta)
			return;
		switch (mgmt->u.action.action_code) {
		case WLAN_ACTION_ADDBA_REQ:
			ieee80211_process_addba_request(local, sta, mgmt,
							skb->len);
			break;
		case WLAN_ACTION_ADDBA_RESP:
			ieee80211_process_addba_resp(local, sta, mgmt,
						     skb->len);
			break;
		case WLAN_ACTION_DELBA:
			ieee80211_process_delba(sdata, sta, mgmt, skb->len);
			break;
		default:
			break;
		}
		return;
	}
	switch (sdata->vif.type) {
	case NL80211_IFTYPE_STATION:
	case NL80211_IFTYPE_P2P_CLIENT:
		ieee80211_sta_rx_queued_mgmt(sdata, skb);
		break;
	default:
		break;
	}
}

static void ieee80211_iface_work(struct wiphy *wiphy, struct wiphy_work *work)
{
	struct ieee80211_sub_if_data *sdata =
		container_of(work, struct ieee80211_sub_if_data, work);
	struct ieee80211_local *local = sdata->local;
	sk_buff_t *skb;
	int budget = 64;

	(void)wiphy;
	if (!ieee80211_sdata_running(sdata))
		return;
	if (local->in_reconfig)
		return;
	while (budget-- > 0 && (skb = skb_dequeue(&sdata->skb_queue))) {
		ieee80211_iface_process_skb(local, sdata, skb);
		kfree_skb(skb);
		cond_resched();
	}
	while (budget-- > 0 && (skb = skb_dequeue(&sdata->status_queue))) {
		if (sdata->vif.type == NL80211_IFTYPE_STATION)
			ieee80211_sta_rx_queued_ext(sdata, skb);
		kfree_skb(skb);
	}
	if (!skb_queue_empty(&sdata->skb_queue) ||
	    !skb_queue_empty(&sdata->status_queue))
		wiphy_work_queue(local->hw.wiphy, &sdata->work);
	if (sdata->vif.type == NL80211_IFTYPE_STATION)
		ieee80211_sta_work(sdata);
}

void ieee80211_queue_skb_to_iface(struct ieee80211_sub_if_data *sdata,
				  int link_id, struct sta_info *sta,
				  sk_buff_t *skb)
{
	(void)link_id;
	(void)sta;
	if (skb_queue_len(&sdata->skb_queue) >= 256) {
		/* the MLME is far behind: shed load */
		kfree_skb(skb);
		return;
	}
	skb_queue_tail(&sdata->skb_queue, skb);
	wiphy_work_queue(sdata->local->hw.wiphy, &sdata->work);
}

/* ===========================================================================
 * Up and down
 * ======================================================================== */

bool ieee80211_sdata_is_up(struct ieee80211_local *local)
{
	return local->open_count > 0;
}

static void ieee80211_adjust_monitor_flags(struct ieee80211_sub_if_data *sdata,
					   int offset)
{
	struct ieee80211_local *local = sdata->local;
	u32 flags = sdata->u.mntr.flags;

#define ADJUST(_f, _s) do {                                                    \
	if (flags & MONITOR_FLAG_##_f)                                         \
		local->fif_##_s += offset;                                     \
} while (0)
	ADJUST(FCSFAIL, fcsfail);
	ADJUST(PLCPFAIL, plcpfail);
	ADJUST(CONTROL, control);
	ADJUST(CONTROL, pspoll);
	ADJUST(OTHER_BSS, other_bss);
	if (!(flags & MONITOR_FLAG_SKIP_TX))
		local->tx_mntrs += offset;
#undef ADJUST
}

static void ieee80211_set_default_queues(struct ieee80211_sub_if_data *sdata)
{
	struct ieee80211_local *local = sdata->local;
	int i;

	for (i = 0; i < IEEE80211_NUM_ACS; i++) {
		if (ieee80211_hw_check(&local->hw, QUEUE_CONTROL))
			sdata->vif.hw_queue[i] = IEEE80211_INVAL_HW_QUEUE;
		else if (local->hw.queues >= IEEE80211_NUM_ACS)
			sdata->vif.hw_queue[i] = (u8)i;
		else
			sdata->vif.hw_queue[i] = 0;
	}
	sdata->vif.cab_queue = IEEE80211_INVAL_HW_QUEUE;
}

static int ieee80211_check_queues(struct ieee80211_sub_if_data *sdata,
				  enum nl80211_iftype iftype)
{
	int n_queues = sdata->local->hw.queues;
	int i;

	if (iftype == NL80211_IFTYPE_NAN)
		return 0;
	if (iftype != NL80211_IFTYPE_P2P_DEVICE) {
		for (i = 0; i < IEEE80211_NUM_ACS; i++) {
			if (WARN_ON_ONCE(sdata->vif.hw_queue[i] ==
					 IEEE80211_INVAL_HW_QUEUE))
				return -EINVAL;
			if (WARN_ON_ONCE(sdata->vif.hw_queue[i] >= n_queues))
				return -EINVAL;
		}
	}
	if ((iftype != NL80211_IFTYPE_AP && iftype != NL80211_IFTYPE_P2P_GO &&
	     iftype != NL80211_IFTYPE_MESH_POINT) ||
	    !ieee80211_hw_check(&sdata->local->hw, QUEUE_CONTROL)) {
		sdata->vif.cab_queue = IEEE80211_INVAL_HW_QUEUE;
		return 0;
	}
	if (WARN_ON_ONCE(sdata->vif.cab_queue == IEEE80211_INVAL_HW_QUEUE))
		return -EINVAL;
	if (WARN_ON_ONCE(sdata->vif.cab_queue >= n_queues))
		return -EINVAL;
	return 0;
}

/* The radio's own monitor interface while only monitor interfaces are up
 * (none for NO_VIRTUAL_MONITOR drivers): it holds the monitor channel's
 * context; the driver sees it as an interface only with WANT_MONITOR_VIF. */
int ieee80211_add_virtual_monitor(struct ieee80211_local *local)
{
	struct ieee80211_sub_if_data *sdata;
	int ret;

	lockdep_assert_wiphy(local->hw.wiphy);
	if (ieee80211_hw_check(&local->hw, NO_VIRTUAL_MONITOR))
		return 0;
	if (rcu_access_pointer(local->monitor_sdata))
		return 0;
	sdata = kzalloc(sizeof(*sdata) + local->hw.vif_data_size, GFP_KERNEL);
	if (!sdata)
		return -ENOMEM;
	sdata->vif.type = NL80211_IFTYPE_MONITOR;
	snprintf(sdata->name, IFNAMSIZ, "%s-monitor",
		 wiphy_name(local->hw.wiphy));
	sdata->wdev.iftype = NL80211_IFTYPE_MONITOR;
	sdata->wdev.wiphy = local->hw.wiphy;
	sdata->local = local;
	sdata->u.mntr.flags = MONITOR_FLAG_ACTIVE;
	INIT_LIST_HEAD(&sdata->key_list);
	ieee80211_link_init(sdata, -1, &sdata->deflink, &sdata->vif.bss_conf);
	ieee80211_set_default_queues(sdata);
	if (ieee80211_hw_check(&local->hw, WANT_MONITOR_VIF)) {
		ret = drv_add_interface(local, sdata);
		if (WARN_ON(ret)) {
			kfree(sdata);
			return ret;
		}
	}
	ret = ieee80211_check_queues(sdata, NL80211_IFTYPE_MONITOR);
	if (ret) {
		if (sdata->flags & IEEE80211_SDATA_IN_DRIVER)
			drv_remove_interface(local, sdata);
		kfree(sdata);
		return ret;
	}
	set_bit(SDATA_STATE_RUNNING, &sdata->state);
	mutex_lock(&local->iflist_mtx);
	rcu_assign_pointer(local->monitor_sdata, sdata);
	mutex_unlock(&local->iflist_mtx);
	ret = ieee80211_link_use_channel(&sdata->deflink,
					 &local->monitor_chanreq,
					 IEEE80211_CHANCTX_EXCLUSIVE);
	if (ret) {
		mutex_lock(&local->iflist_mtx);
		RCU_INIT_POINTER(local->monitor_sdata, NULL);
		mutex_unlock(&local->iflist_mtx);
		synchronize_net();
		if (sdata->flags & IEEE80211_SDATA_IN_DRIVER)
			drv_remove_interface(local, sdata);
		clear_bit(SDATA_STATE_RUNNING, &sdata->state);
		kfree(sdata);
		return ret;
	}
	return 0;
}

void ieee80211_del_virtual_monitor(struct ieee80211_local *local)
{
	struct ieee80211_sub_if_data *sdata;

	if (ieee80211_hw_check(&local->hw, NO_VIRTUAL_MONITOR))
		return;
	lockdep_assert_wiphy(local->hw.wiphy);
	sdata = rcu_dereference_protected(local->monitor_sdata, 1);
	if (!sdata)
		return;
	clear_bit(SDATA_STATE_RUNNING, &sdata->state);
	ieee80211_link_release_channel(&sdata->deflink);
	/* the driver's iterators stop seeing it before it goes (no lock of
	 * ours is held across the driver call) */
	mutex_lock(&local->iflist_mtx);
	RCU_INIT_POINTER(local->monitor_sdata, NULL);
	mutex_unlock(&local->iflist_mtx);
	synchronize_net();
	if (sdata->flags & IEEE80211_SDATA_IN_DRIVER)
		drv_remove_interface(local, sdata);
	kfree(sdata);
}

/* ---- AP VLANs ---- */

/* Whether two interfaces of the radio may share an address. */
static bool n80211_identical_mac_addr_allowed(enum nl80211_iftype type1,
					      enum nl80211_iftype type2)
{
	return type1 == NL80211_IFTYPE_MONITOR ||
	       type2 == NL80211_IFTYPE_MONITOR ||
	       type1 == NL80211_IFTYPE_P2P_DEVICE ||
	       type2 == NL80211_IFTYPE_P2P_DEVICE ||
	       (type1 == NL80211_IFTYPE_AP && type2 == NL80211_IFTYPE_AP_VLAN) ||
	       (type1 == NL80211_IFTYPE_AP_VLAN &&
		(type2 == NL80211_IFTYPE_AP || type2 == NL80211_IFTYPE_AP_VLAN));
}

/* The interface combinations of the radio allow this interface next to
 * the running ones (software interface types -- monitor, AP VLAN -- are
 * always allowed and never counted). */
static int n80211_check_combinations(struct ieee80211_sub_if_data *sdata)
{
	struct ieee80211_local *local = sdata->local;
	enum nl80211_iftype iftype = sdata->wdev.iftype;
	struct iface_combination_params params = { .radio_idx = -1 };
	struct ieee80211_sub_if_data *iter;
	struct ieee80211_chanctx *ctx;
	int total = 1;

	lockdep_assert_wiphy(local->hw.wiphy);
	if (WARN_ON(iftype >= NUM_NL80211_IFTYPES))
		return -EINVAL;
	if (sdata->vif.type == NL80211_IFTYPE_AP)
		params.new_beacon_int = sdata->vif.bss_conf.beacon_int;
	if (cfg80211_iftype_allowed(local->hw.wiphy, iftype, 0, 1))
		return 0;
	if (iftype != NL80211_IFTYPE_UNSPECIFIED)
		params.iftype_num[iftype] = 1;
	list_for_each_entry(ctx, &local->chanctx_list, list)
		params.num_different_channels++;
	list_for_each_entry(iter, &local->interfaces, list) {
		if (iter == sdata || !ieee80211_sdata_running(iter) ||
		    cfg80211_iftype_allowed(local->hw.wiphy, iter->wdev.iftype,
					    0, 1))
			continue;
		params.iftype_num[iter->wdev.iftype]++;
		total++;
	}
	if (total == 1)
		return 0;
	return cfg80211_check_combinations(local->hw.wiphy, &params);
}

/* Before an interface comes up: the address rules against the running
 * interfaces, an AP VLAN finds its AP (the running AP with its address),
 * the interface combinations. */
static int n80211_check_concurrent_iface(struct ieee80211_sub_if_data *sdata,
					 enum nl80211_iftype iftype)
{
	struct ieee80211_local *local = sdata->local;
	struct ieee80211_sub_if_data *nsdata;

	lockdep_assert_wiphy(local->hw.wiphy);
	list_for_each_entry(nsdata, &local->interfaces, list) {
		if (nsdata == sdata || !ieee80211_sdata_running(nsdata))
			continue;
		/* no other interface while a channel switch runs */
		if (nsdata->vif.bss_conf.csa_active)
			return -EBUSY;
		if (!ether_addr_equal(sdata->vif.addr, nsdata->vif.addr))
			continue;
		if (!n80211_identical_mac_addr_allowed(iftype,
						       nsdata->vif.type))
			return -ENOTUNIQ;
		/* a VLAN belongs to the enabled AP of its address */
		if (iftype == NL80211_IFTYPE_AP_VLAN &&
		    nsdata->vif.type == NL80211_IFTYPE_AP)
			sdata->bss = &nsdata->u.ap;
	}
	return n80211_check_combinations(sdata);
}

/* The VLAN's view of its AP's channel: the AP's channel context, shared
 * (the VLAN is no user of it of its own), set while the AP beacons. */
void ieee80211_link_copy_chanctx_to_vlans(struct ieee80211_link_data *link,
					  bool clear)
{
	struct ieee80211_sub_if_data *sdata = link->sdata;
	struct ieee80211_local *local = sdata->local;
	struct ieee80211_chanctx_conf *conf;
	struct ieee80211_sub_if_data *vlan;

	if (WARN_ON(sdata->vif.type != NL80211_IFTYPE_AP))
		return;
	lockdep_assert_wiphy(local->hw.wiphy);
	/* called with the AP's context still there, also to clear: the
	 * VLANs never point at a freed one */
	conf = rcu_dereference_protected(link->conf->chanctx_conf,
					 lockdep_is_held(&local->hw.wiphy->mtx));
	WARN_ON(!conf);
	if (clear)
		conf = NULL;
	list_for_each_entry(vlan, &sdata->u.ap.vlans, u.vlan.list) {
		if (!clear)
			vlan->vif.bss_conf.chanreq = sdata->vif.bss_conf.chanreq;
		rcu_assign_pointer(vlan->vif.bss_conf.chanctx_conf, conf);
	}
}

static void n80211_vlan_copy_chanctx(struct ieee80211_sub_if_data *vlan)
{
	struct ieee80211_sub_if_data *ap = n80211_vlan_ap(vlan);
	struct ieee80211_chanctx_conf *conf;

	conf = rcu_dereference_protected(ap->vif.bss_conf.chanctx_conf,
					 lockdep_is_held(&vlan->local->hw.wiphy->mtx));
	vlan->vif.bss_conf.chanreq = ap->vif.bss_conf.chanreq;
	rcu_assign_pointer(vlan->vif.bss_conf.chanctx_conf, conf);
}

/* An AP goes down, changes type or is removed: its VLANs go down first
 * (the net devices close, which takes them out of u.ap.vlans). */
void ieee80211_stop_vlans(struct ieee80211_sub_if_data *sdata)
{
	struct ieee80211_sub_if_data *vlan, *tmp;

	if (sdata->vif.type != NL80211_IFTYPE_AP)
		return;
	list_for_each_entry_safe(vlan, tmp, &sdata->u.ap.vlans, u.vlan.list) {
		if (vlan->dev)
			dev_change_flags(vlan->dev, 0);
		/* closed already by the core, or no net device */
		if (ieee80211_sdata_running(vlan))
			ieee80211_do_stop(vlan, true);
	}
}

void ieee80211_vif_inc_num_mcast(struct ieee80211_sub_if_data *sdata)
{
	if (sdata->vif.type == NL80211_IFTYPE_AP)
		atomic_inc(&sdata->u.ap.num_mcast_sta);
	else if (sdata->vif.type == NL80211_IFTYPE_AP_VLAN)
		atomic_inc(&sdata->u.vlan.num_mcast_sta);
}

void ieee80211_vif_dec_num_mcast(struct ieee80211_sub_if_data *sdata)
{
	if (sdata->vif.type == NL80211_IFTYPE_AP)
		atomic_dec(&sdata->u.ap.num_mcast_sta);
	else if (sdata->vif.type == NL80211_IFTYPE_AP_VLAN)
		atomic_dec(&sdata->u.vlan.num_mcast_sta);
}

int ieee80211_do_open(struct wireless_dev *wdev, bool coming_up)
{
	struct ieee80211_sub_if_data *sdata = IEEE80211_WDEV_TO_SUB_IF(wdev);
	struct net_device *dev = wdev->netdev;
	struct ieee80211_local *local = sdata->local;
	u64 changed = 0;
	int res;
	u32 hw_reconf_flags = 0;

	lockdep_assert_wiphy(local->hw.wiphy);
	switch (sdata->vif.type) {
	case NL80211_IFTYPE_AP_VLAN: {
		struct ieee80211_sub_if_data *master;

		/* only on an AP that runs (the one with our address) */
		if (!sdata->bss)
			return -ENOLINK;
		list_add_rcu(&sdata->u.vlan.list, &sdata->bss->vlans);
		master = container_of(sdata->bss, struct ieee80211_sub_if_data,
				      u.ap);
		sdata->control_port_protocol = master->control_port_protocol;
		sdata->control_port_no_encrypt =
			master->control_port_no_encrypt;
		sdata->control_port_over_nl80211 =
			master->control_port_over_nl80211;
		sdata->control_port_no_preauth = master->control_port_no_preauth;
		sdata->vif.cab_queue = master->vif.cab_queue;
		memcpy(sdata->vif.hw_queue, master->vif.hw_queue,
		       sizeof(sdata->vif.hw_queue));
		sdata->vif.bss_conf.chanreq = master->vif.bss_conf.chanreq;
		sdata->crypto_tx_tailroom_needed_cnt +=
			master->crypto_tx_tailroom_needed_cnt;
		break;
	}
	case NL80211_IFTYPE_WDS:
	case NL80211_IFTYPE_MESH_POINT:
	case NL80211_IFTYPE_ADHOC:
	case NL80211_IFTYPE_OCB:
	case NL80211_IFTYPE_NAN:
	case NL80211_IFTYPE_P2P_DEVICE:
		/* not offered: mesh, IBSS, OCB, NAN, P2P device */
		return -EOPNOTSUPP;
	case NL80211_IFTYPE_STATION:
	case NL80211_IFTYPE_P2P_CLIENT:
	case NL80211_IFTYPE_MONITOR:
	case NL80211_IFTYPE_AP: /* also a P2P GO (vif.p2p) */
		break;
	default:
		return -EINVAL;
	}

	if (local->open_count == 0) {
		res = drv_start(local);
		n80211_report_start(local, res);
		if (res)
			return res;
	}

	/* the interface address may have changed while down */
	if (dev)
		memcpy(sdata->vif.addr, dev->dev_addr, ETH_ALEN);
	memcpy(sdata->vif.bss_conf.addr, sdata->vif.addr, ETH_ALEN);
	sdata->vif.addr_valid = true;

	switch (sdata->vif.type) {
	case NL80211_IFTYPE_AP_VLAN:
		/* nothing for the driver: the AP's channel and carrier */
		if (sdata->bss->active) {
			n80211_vlan_copy_chanctx(sdata);
			if (dev)
				netif_carrier_on(dev);
		} else if (dev) {
			netif_carrier_off(dev);
		}
		break;
	case NL80211_IFTYPE_MONITOR:
		if (sdata->u.mntr.flags & MONITOR_FLAG_ACTIVE ||
		    ieee80211_hw_check(&local->hw, NO_VIRTUAL_MONITOR)) {
			res = drv_add_interface(local, sdata);
			if (res)
				goto err_stop;
		} else {
			/* the radio's own monitor while no other interface
			 * is up */
			if (local->virt_monitors == local->open_count) {
				res = ieee80211_add_virtual_monitor(local);
				if (res)
					goto err_stop;
			}
			local->virt_monitors++;
			/* must be before the call to ieee80211_configure_filter */
			if (local->virt_monitors == 1) {
				local->hw.conf.flags |= IEEE80211_CONF_MONITOR;
				hw_reconf_flags |= IEEE80211_CONF_CHANGE_MONITOR;
			}
		}
		local->monitors++;
		ieee80211_adjust_monitor_flags(sdata, 1);
		ieee80211_configure_filter(local);
		ieee80211_recalc_idle(local);
		if (dev)
			netif_carrier_on(dev);
		list_add_tail_rcu(&sdata->u.mntr.list, &local->mon_list);
		break;
	case NL80211_IFTYPE_AP:
		sdata->bss = &sdata->u.ap;
		fallthrough;
	default:
		if (coming_up) {
			ieee80211_del_virtual_monitor(local);
			res = drv_add_interface(local, sdata);
			if (res)
				goto err_stop;
			res = ieee80211_check_queues(sdata,
						     ieee80211_vif_type_p2p(&sdata->vif));
			if (res)
				goto err_del_interface;
		}
		if (sdata->vif.type == NL80211_IFTYPE_STATION ||
		    sdata->vif.type == NL80211_IFTYPE_P2P_CLIENT) {
			/* not associated: carrier off, dormant until the
			 * port is authorized */
			if (dev) {
				netif_carrier_off(dev);
				netif_dormant_on(dev);
			}
		}
		/* an AP has carrier while it beacons (ap.c) */
		if (n80211_is_ap(sdata) && dev &&
		    !rcu_access_pointer(sdata->deflink.ap.beacon))
			netif_carrier_off(dev);
		changed |= ieee80211_reset_erp_info(sdata);
		ieee80211_link_info_change_notify(sdata, &sdata->deflink,
						  changed);
		/* Sane EDCA parameters in the driver from the start: firmware
		 * that is handed a channel takes them as they are (zero CW and
		 * AIFSN make it assert).  QoS is on for all but a client,
		 * which learns it from its AP. */
		ieee80211_set_wmm_default(&sdata->deflink, true,
					  sdata->vif.type != NL80211_IFTYPE_STATION &&
					  sdata->vif.type != NL80211_IFTYPE_P2P_CLIENT);
		break;
	}

	set_bit(SDATA_STATE_RUNNING, &sdata->state);
	if (sdata->vif.type == NL80211_IFTYPE_AP_VLAN)
		; /* the AP's key state was taken over above */
	else if (local->open_count == 0)
		ieee80211_enable_keys(sdata);
	else
		ieee80211_reenable_keys(sdata);

	if (sdata->vif.type == NL80211_IFTYPE_STATION)
		ieee80211_check_fast_xmit_iface(sdata);

	if (coming_up)
		local->open_count++;
	/* the first interface: the whole configuration (the idle state
	 * included) once the driver knows the interface */
	if (local->open_count == 1)
		ieee80211_hw_conf_init(local);
	else if (hw_reconf_flags)
		ieee80211_hw_config(local, hw_reconf_flags);
	ieee80211_recalc_ps(local);
	if (dev)
		netif_wake_queue(dev);
	return 0;

err_del_interface:
	drv_remove_interface(local, sdata);
err_stop:
	if (!local->open_count)
		drv_stop(local, false);
	/* a failed interface took the radio's monitor away: back with it */
	if (sdata->vif.type != NL80211_IFTYPE_MONITOR && local->virt_monitors &&
	    local->virt_monitors == local->open_count)
		ieee80211_add_virtual_monitor(local);
	if (sdata->vif.type == NL80211_IFTYPE_AP_VLAN)
		list_del_rcu(&sdata->u.vlan.list);
	/* might not be set yet: harmless */
	sdata->bss = NULL;
	return res;
}

static int ieee80211_open(struct net_device *dev)
{
	struct ieee80211_sub_if_data *sdata = IEEE80211_DEV_TO_SUB_IF(dev);
	struct wiphy *wiphy = sdata->local->hw.wiphy;
	bool locked = !mutex_held(&wiphy->mtx);
	int err;

	/* fail early if user set an invalid address */
	if (!is_valid_ether_addr(dev->dev_addr))
		return -EADDRNOTAVAIL;
	if (locked)
		wiphy_lock(wiphy);
	err = n80211_check_concurrent_iface(sdata, sdata->vif.type);
	if (!err)
		err = ieee80211_do_open(&sdata->wdev, true);
	if (locked)
		wiphy_unlock(wiphy);
	return err;
}

void ieee80211_do_stop(struct ieee80211_sub_if_data *sdata, bool going_down)
{
	struct ieee80211_local *local = sdata->local;
	u32 hw_reconf_flags = 0;
	int i;

	lockdep_assert_wiphy(local->hw.wiphy);
	clear_bit(SDATA_STATE_RUNNING, &sdata->state);
	synchronize_net();

	/* the TX path sees the interface stopped from here */
	if (sdata->dev)
		netif_stop_queue(sdata->dev);

	if (sdata->vif.type == NL80211_IFTYPE_STATION) {
		ieee80211_mgd_stop(sdata);
		ieee80211_sta_connection_lost(sdata,
					      WLAN_REASON_DEAUTH_LEAVING,
					      false);
	}

	/* an AP stops beaconing (its stations, keys and held frames go);
	 * its VLANs went down before (ieee80211_stop_vlans) */
	ieee80211_ap_stop_iface(sdata);
	/* a WDS VLAN lets go of its station */
	if (sdata->vif.type == NL80211_IFTYPE_AP_VLAN)
		RCU_INIT_POINTER(sdata->u.vlan.sta, NULL);

	/* a scan of this interface ends now */
	if (rcu_access_pointer(local->scan_sdata) == sdata)
		ieee80211_scan_cancel(local);
	ieee80211_roc_purge(local, sdata);

	/* stations: removed (with their keys); those of an AP's VLANs went
	 * with the VLANs */
	__sta_info_flush(sdata, false, -1, NULL);
	if (sdata->vif.type == NL80211_IFTYPE_AP)
		WARN_ON(!list_empty(&sdata->u.ap.vlans));

	/* the interface's own keys */
	ieee80211_free_keys(sdata, true);
	ieee80211_disable_keys(sdata);

	wiphy_work_cancel(local->hw.wiphy, &sdata->work);
	skb_queue_purge(&sdata->skb_queue);
	skb_queue_purge(&sdata->status_queue);
	ieee80211_destroy_frag_cache(&sdata->frags);

	if (sdata->vif.txq)
		ieee80211_txq_purge(local, to_txq_info(sdata->vif.txq));
	atomic_set(&sdata->num_tx_queued, 0);
	sdata->netif_stopped_backlog = false;

	/* the group frames of a VLAN held for its AP's DTIM */
	if (sdata->vif.type == NL80211_IFTYPE_AP_VLAN && sdata->bss) {
		struct ps_data *ps = &sdata->bss->ps;
		struct sk_buff_head freeq;
		sk_buff_t *skb, *tmp;
		unsigned long flags;

		__skb_queue_head_init(&freeq);
		spin_lock_irqsave(&ps->bc_buf.lock, flags);
		skb_queue_walk_safe(&ps->bc_buf, skb, tmp) {
			if (skb->dev == sdata->dev) {
				__skb_unlink(skb, &ps->bc_buf);
				__skb_queue_tail(&freeq, skb);
			}
		}
		spin_unlock_irqrestore(&ps->bc_buf.lock, flags);
		while ((skb = __skb_dequeue(&freeq)))
			ieee80211_free_txskb(&local->hw, skb);
	}

	/* the pending queues of the radio may hold frames of this vif */
	for (i = 0; i < IEEE80211_MAX_QUEUES; i++) {
		sk_buff_t *skb, *tmp;
		unsigned long flags;

		spin_lock_irqsave(&local->queue_stop_reason_lock, flags);
		skb_queue_walk_safe(&local->pending[i], skb, tmp) {
			struct ieee80211_tx_info *info = IEEE80211_SKB_CB(skb);

			if (info->control.vif == &sdata->vif) {
				__skb_unlink(skb, &local->pending[i]);
				ieee80211_free_txskb(&local->hw, skb);
			}
		}
		spin_unlock_irqrestore(&local->queue_stop_reason_lock, flags);
	}

	/* a VLAN's group frames waiting in its AP's queue */
	if (sdata->vif.type == NL80211_IFTYPE_AP_VLAN && sdata->bss)
		ieee80211_txq_remove_vlan(local, sdata);

	if (going_down)
		local->open_count--;

	switch (sdata->vif.type) {
	case NL80211_IFTYPE_AP_VLAN:
		/* the driver never knew it */
		list_del_rcu(&sdata->u.vlan.list);
		RCU_INIT_POINTER(sdata->vif.bss_conf.chanctx_conf, NULL);
		/* raised by the AP's value when it came up */
		sdata->crypto_tx_tailroom_needed_cnt = 0;
		sdata->crypto_tx_tailroom_pending_dec = 0;
		atomic_set(&sdata->u.vlan.num_mcast_sta, 0);
		break;
	case NL80211_IFTYPE_MONITOR:
		list_del_rcu(&sdata->u.mntr.list);
		local->monitors--;
		if (!(sdata->u.mntr.flags & MONITOR_FLAG_ACTIVE) &&
		    !ieee80211_hw_check(&local->hw, NO_VIRTUAL_MONITOR)) {
			local->virt_monitors--;
			if (local->virt_monitors == 0) {
				local->hw.conf.flags &= ~IEEE80211_CONF_MONITOR;
				hw_reconf_flags |= IEEE80211_CONF_CHANGE_MONITOR;
			}
		}
		ieee80211_adjust_monitor_flags(sdata, -1);
		if (local->virt_monitors == 0)
			ieee80211_del_virtual_monitor(local);
		ieee80211_recalc_idle(local);
		if (!(sdata->u.mntr.flags & MONITOR_FLAG_ACTIVE) &&
		    !ieee80211_hw_check(&local->hw, NO_VIRTUAL_MONITOR))
			break;
		ieee80211_link_release_channel(&sdata->deflink);
		if (going_down && (sdata->flags & IEEE80211_SDATA_IN_DRIVER))
			drv_remove_interface(local, sdata);
		break;
	default:
		ieee80211_link_stop(&sdata->deflink);
		if (going_down && (sdata->flags & IEEE80211_SDATA_IN_DRIVER))
			drv_remove_interface(local, sdata);
		break;
	}
	sdata->bss = NULL;

	ieee80211_recalc_ps(local);
	if (local->open_count == 0) {
		ieee80211_clear_tx_pending(local);
		ieee80211_stop_device(local, false);
		/* no reconfiguring after stop! */
		return;
	}
	ieee80211_configure_filter(local);
	if (hw_reconf_flags)
		ieee80211_hw_config(local, hw_reconf_flags);
	/* only monitors left: the radio's own monitor holds the channel */
	if (local->virt_monitors == local->open_count)
		ieee80211_add_virtual_monitor(local);
}

void ieee80211_sdata_stop(struct ieee80211_sub_if_data *sdata)
{
	ieee80211_do_stop(sdata, true);
}

static int ieee80211_stop(struct net_device *dev)
{
	struct ieee80211_sub_if_data *sdata = IEEE80211_DEV_TO_SUB_IF(dev);
	struct wiphy *wiphy = sdata->local->hw.wiphy;
	bool locked = !mutex_held(&wiphy->mtx);

	if (!ieee80211_sdata_running(sdata))
		return 0;
	if (locked)
		wiphy_lock(wiphy);
	/* the AP's VLANs close before the AP */
	ieee80211_stop_vlans(sdata);
	ieee80211_do_stop(sdata, true);
	if (locked)
		wiphy_unlock(wiphy);
	return 0;
}

static void ieee80211_set_multicast_list(struct net_device *dev)
{
	struct ieee80211_sub_if_data *sdata = IEEE80211_DEV_TO_SUB_IF(dev);
	struct ieee80211_local *local = sdata->local;

	/* the filter changes run under the wiphy lock */
	wiphy_work_queue(local->hw.wiphy, &local->reconfig_filter);
}

static int ieee80211_change_mac(struct net_device *dev, const u8 *addr)
{
	struct ieee80211_sub_if_data *sdata = IEEE80211_DEV_TO_SUB_IF(dev);

	if (ieee80211_sdata_running(sdata))
		return -EBUSY;
	if (!is_valid_ether_addr(addr))
		return -EADDRNOTAVAIL;
	memcpy(dev->dev_addr, addr, ETH_ALEN);
	memcpy(sdata->vif.addr, addr, ETH_ALEN);
	memcpy(sdata->wdev.address, addr, ETH_ALEN);
	return 0;
}

static void ieee80211_get_stats64(struct net_device *dev,
				  struct net_device_stats64 *s)
{
	struct ieee80211_sub_if_data *sdata = IEEE80211_DEV_TO_SUB_IF(dev);

	s->rx_dropped += sdata->rx_dropped;
	s->tx_dropped += sdata->tx_dropped;
}

/* ===========================================================================
 * Creation, type change, removal
 * ======================================================================== */

static void ieee80211_if_free(struct net_device *dev)
{
	struct ieee80211_sub_if_data *sdata = IEEE80211_DEV_TO_SUB_IF(dev);

	if (sdata->vif.txq) {
		kfree(to_txq_info(sdata->vif.txq));
		sdata->vif.txq = NULL;
	}
}

static void ieee80211_setup_sdata(struct ieee80211_sub_if_data *sdata,
				  enum nl80211_iftype type)
{
	static const u8 bssid_wildcard[ETH_ALEN] = { 0xff, 0xff, 0xff,
						     0xff, 0xff, 0xff };

	/* clear type-dependent unions */
	memset(&sdata->u, 0, sizeof(sdata->u));
	memset(&sdata->deflink.mgd, 0, sizeof(sdata->deflink.mgd));
	sdata->vif.type = type;
	sdata->vif.p2p = false;
	sdata->wdev.iftype = type;
	sdata->control_port_protocol = cpu_to_be16(ETH_P_PAE);
	sdata->control_port_no_encrypt = false;
	sdata->control_port_over_nl80211 = false;
	sdata->control_port_no_preauth = false;
	sdata->vif.cfg.idle = true;
	sdata->noack_map = 0;
	sdata->vif.bss_conf.bssid = sdata->deflink.mgd.bssid;
	(void)bssid_wildcard;

	if (sdata->dev) {
		sdata->dev->xmit = ieee80211_subif_start_xmit;
		sdata->dev->type = ARPHRD_ETHER;
	}
	switch (type) {
	case NL80211_IFTYPE_P2P_CLIENT:
		sdata->vif.p2p = true;
		fallthrough;
	case NL80211_IFTYPE_STATION:
		sdata->vif.bss_conf.bssid = sdata->deflink.mgd.bssid;
		ieee80211_sta_setup_sdata(sdata);
		break;
	case NL80211_IFTYPE_P2P_GO:
		sdata->vif.type = NL80211_IFTYPE_AP;
		sdata->vif.p2p = true;
		fallthrough;
	case NL80211_IFTYPE_AP:
		ieee80211_ap_setup_sdata(sdata);
		break;
	case NL80211_IFTYPE_AP_VLAN:
		sdata->vif.bss_conf.bssid = sdata->vif.addr;
		break;
	case NL80211_IFTYPE_MONITOR:
		if (sdata->dev) {
			sdata->dev->type = ARPHRD_IEEE80211_RADIOTAP;
			sdata->dev->xmit = ieee80211_monitor_start_xmit;
		}
		sdata->u.mntr.flags = MONITOR_FLAG_CONTROL |
				      MONITOR_FLAG_OTHER_BSS;
		break;
	default:
		break;
	}
	ieee80211_set_default_queues(sdata);
}

static void ieee80211_assign_perm_addr(struct ieee80211_local *local,
				       u8 *perm_addr, enum nl80211_iftype type)
{
	struct ieee80211_sub_if_data *sdata;
	u64 mask, start, addr, val, inc;
	u8 tmp_addr[ETH_ALEN];
	int i;

	/* default: the radio's address */
	memcpy(perm_addr, local->hw.wiphy->perm_addr, ETH_ALEN);
	if (type == NL80211_IFTYPE_MONITOR)
		return;
	if (type == NL80211_IFTYPE_AP_VLAN) {
		/* match up with an AP interface (keep the default without
		 * one) */
		list_for_each_entry(sdata, &local->interfaces, list) {
			if (sdata->vif.type != NL80211_IFTYPE_AP)
				continue;
			memcpy(perm_addr, sdata->vif.addr, ETH_ALEN);
			break;
		}
		return;
	}
	if (local->hw.wiphy->n_addresses <= 1 &&
	    is_zero_ether_addr(local->hw.wiphy->addr_mask)) {
		/* one address: the second interface needs a local one */
		bool used = false;

		list_for_each_entry(sdata, &local->interfaces, list)
			if (sdata->dev &&
			    ether_addr_equal(sdata->dev->dev_addr, perm_addr))
				used = true;
		if (used)
			perm_addr[0] |= 0x02; /* locally administered */
		return;
	}
	if (local->hw.wiphy->n_addresses > 1) {
		for (i = 0; i < local->hw.wiphy->n_addresses; i++) {
			bool used = false;

			list_for_each_entry(sdata, &local->interfaces, list) {
				if (sdata->dev &&
				    ether_addr_equal(local->hw.wiphy->addresses[i].addr,
						     sdata->dev->dev_addr)) {
					used = true;
					break;
				}
			}
			if (!used) {
				memcpy(perm_addr,
				       local->hw.wiphy->addresses[i].addr,
				       ETH_ALEN);
				return;
			}
		}
		return;
	}
	/* an address range under the mask */
	mask = ether_addr_to_u64(local->hw.wiphy->addr_mask);
	start = ether_addr_to_u64(local->hw.wiphy->perm_addr);
	inc = 1ULL << __ffs64(mask);
	val = (start & mask);
	addr = (start & ~mask) | (val & mask);
	do {
		bool used = false;

		u64_to_ether_addr(addr, tmp_addr);
		list_for_each_entry(sdata, &local->interfaces, list) {
			if (sdata->dev &&
			    ether_addr_equal(tmp_addr, sdata->dev->dev_addr)) {
				used = true;
				break;
			}
		}
		if (!used) {
			memcpy(perm_addr, tmp_addr, ETH_ALEN);
			return;
		}
		addr = (start & ~mask) | ((addr + inc) & mask);
	} while (addr != start);
}

static void ieee80211_if_setup(struct net_device *dev)
{
	dev->mtu = 1500;
	dev->type = ARPHRD_ETHER;
	dev->open = ieee80211_open;
	dev->stop = ieee80211_stop;
	dev->xmit = ieee80211_subif_start_xmit;
	dev->set_rx_mode = ieee80211_set_multicast_list;
	dev->set_mac_address = ieee80211_change_mac;
	dev->get_stats64 = ieee80211_get_stats64;
	dev->priv_destructor = ieee80211_if_free;
	dev->needs_free_netdev = 1;
	memset(dev->broadcast, 0xff, ETH_ALEN);
}

int ieee80211_if_add(struct ieee80211_local *local, const char *name,
		     unsigned char name_assign_type,
		     struct wireless_dev **new_wdev, enum nl80211_iftype type,
		     struct vif_params *params)
{
	struct net_device *ndev = NULL;
	struct ieee80211_sub_if_data *sdata = NULL;
	struct txq_info *txqi = NULL;
	int ret;

	ASSERT_RTNL();
	lockdep_assert_wiphy(local->hw.wiphy);

	if (type == NL80211_IFTYPE_P2P_DEVICE || type == NL80211_IFTYPE_NAN) {
		/* no net device: not supported */
		return -EOPNOTSUPP;
	}
	ndev = alloc_netdev_mqs(sizeof(*sdata) + local->hw.vif_data_size,
				name, name_assign_type, ieee80211_if_setup,
				local->hw.queues, 1);
	if (!ndev)
		return -ENOMEM;
	sdata = netdev_priv(ndev);
	ndev->ieee80211_ptr = &sdata->wdev;
	ndev->mtu = local->hw.max_mtu < 1500 ? (u16)local->hw.max_mtu : 1500;
	ndev->min_mtu = 256;
	ndev->max_mtu = (u16)min_t(u32, local->hw.max_mtu, 2304);
	/* what an Ethernet frame of the network core grows by in front:
	 * the driver's room, four addresses, frame control, duration,
	 * sequence and QoS control, a mesh control field, the LLC/SNAP
	 * header, the IV (less the Ethernet header it replaces); behind:
	 * the largest MIC/ICV/MME */
	ndev->needed_headroom = (u16)(local->tx_headroom + 4 * ETH_ALEN +
				      2 + 2 + 2 + 2 + 6 + 8 - ETH_HLEN +
				      IEEE80211_ENCRYPT_HEADROOM);
	ndev->needed_tailroom = IEEE80211_ENCRYPT_TAILROOM;
	/* the transmit features the driver offers (page fragments,
	 * checksums) */
	ndev->features |= local->hw.netdev_features & N80211_NETDEV_FEATURES;
	sdata->vif.netdev_features = local->hw.netdev_features;
	ieee80211_assign_perm_addr(local, ndev->perm_addr, type);
	if (params && is_valid_ether_addr(params->macaddr))
		memcpy(ndev->dev_addr, params->macaddr, ETH_ALEN);
	else
		memcpy(ndev->dev_addr, ndev->perm_addr, ETH_ALEN);

	/* don't use IEEE80211_DEV_TO_SUB_IF: it checks too much */
	sdata->dev = ndev;
	memcpy(sdata->vif.addr, ndev->dev_addr, ETH_ALEN);
	memcpy(sdata->wdev.address, ndev->dev_addr, ETH_ALEN);
	memcpy(sdata->vif.bss_conf.addr, sdata->vif.addr, ETH_ALEN);
	strscpy(sdata->name, ndev->name, IFNAMSIZ);

	/* the interface's own TXQ (multicast and frames without a station;
	 * an AP VLAN's go to its AP's) */
	if (type != NL80211_IFTYPE_MONITOR && type != NL80211_IFTYPE_AP_VLAN) {
		txqi = kzalloc(sizeof(*txqi) + local->hw.txq_data_size,
			       GFP_KERNEL);
		if (!txqi) {
			free_netdev(ndev);
			return -ENOMEM;
		}
	}

	sdata->wdev.wiphy = local->hw.wiphy;
	sdata->local = local;
	INIT_LIST_HEAD(&sdata->key_list);
	ieee80211_fragment_cache_init(&sdata->frags);
	skb_queue_head_init(&sdata->skb_queue);
	skb_queue_head_init(&sdata->status_queue);
	wiphy_work_init(&sdata->work, ieee80211_iface_work);
	for (int i = 0; i < NUM_NL80211_BANDS; i++) {
		struct ieee80211_supported_band *sband =
			local->hw.wiphy->bands[i];

		sdata->rc_rateidx_mask[i] =
			sband ? (u32)((1ULL << sband->n_bitrates) - 1) : 0;
		if (sband) {
			memcpy(sdata->rc_rateidx_mcs_mask[i],
			       sband->ht_cap.mcs.rx_mask,
			       sizeof(sdata->rc_rateidx_mcs_mask[i]));
		} else {
			memset(sdata->rc_rateidx_mcs_mask[i], 0,
			       sizeof(sdata->rc_rateidx_mcs_mask[i]));
		}
	}
	ieee80211_link_init(sdata, -1, &sdata->deflink, &sdata->vif.bss_conf);
	ieee80211_set_default_queues(sdata);
	sdata->deflink.user_power_level = local->user_power_level;
	sdata->user_txpower_level = local->user_power_level;
	if (txqi)
		ieee80211_txq_init(sdata, NULL, txqi, 0);

	/* setup type-dependent data */
	ieee80211_setup_sdata(sdata, type);
	if (params) {
		sdata->vif.bss_conf.txpower = INT_MIN;
		if (type == NL80211_IFTYPE_MONITOR && params->flags)
			sdata->u.mntr.flags = params->flags;
		/* 4-address frames (a WDS VLAN, a 4-address client) */
		sdata->wdev.use_4addr = params->use_4addr > 0;
		if (type == NL80211_IFTYPE_STATION)
			sdata->u.mgd.use_4addr = params->use_4addr > 0;
	}

	ret = cfg80211_register_netdevice(ndev);
	if (ret) {
		/* the net device was never registered: free it here */
		ndev->needs_free_netdev = 0;
		free_netdev(ndev);
		return ret;
	}
	strscpy(sdata->name, ndev->name, IFNAMSIZ);

	mutex_lock(&local->iflist_mtx);
	list_add_tail_rcu(&sdata->list, &local->interfaces);
	mutex_unlock(&local->iflist_mtx);

	if (new_wdev)
		*new_wdev = &sdata->wdev;
	return 0;
}

void ieee80211_if_remove(struct ieee80211_sub_if_data *sdata)
{
	struct ieee80211_local *local = sdata->local;

	ASSERT_RTNL();
	lockdep_assert_wiphy(local->hw.wiphy);

	if (ieee80211_sdata_running(sdata)) {
		ieee80211_stop_vlans(sdata);
		ieee80211_do_stop(sdata, true);
	}

	mutex_lock(&local->iflist_mtx);
	list_del_rcu(&sdata->list);
	mutex_unlock(&local->iflist_mtx);
	synchronize_rcu();

	cfg80211_unregister_wdev(&sdata->wdev);
	/* the net device is freed by the core (needs_free_netdev) once the
	 * unregistration completes at rtnl_unlock() */
}

void ieee80211_remove_interfaces(struct ieee80211_local *local)
{
	struct ieee80211_sub_if_data *sdata, *tmp;

	ASSERT_RTNL();
	lockdep_assert_wiphy(local->hw.wiphy);
	/* close all interfaces first (the radio stops with the last; an
	 * AP's VLANs before the AP) */
	list_for_each_entry(sdata, &local->interfaces, list)
		if (sdata->vif.type == NL80211_IFTYPE_AP_VLAN &&
		    ieee80211_sdata_running(sdata))
			ieee80211_do_stop(sdata, true);
	list_for_each_entry(sdata, &local->interfaces, list)
		if (ieee80211_sdata_running(sdata))
			ieee80211_do_stop(sdata, true);
	list_for_each_entry_safe(sdata, tmp, &local->interfaces, list) {
		/* The addresses go explicitly: the address listener skips
		 * an interface on its way out (the wiphy lock is held). */
		sdata->vif.cfg.arp_addr_cnt = 0;
		if (sdata->vif.type == NL80211_IFTYPE_STATION &&
		    sdata->vif.cfg.assoc)
			ieee80211_vif_cfg_change_notify(sdata,
							BSS_CHANGED_ARP_FILTER);
		ieee80211_if_remove(sdata);
	}
	ieee80211_del_virtual_monitor(local);
}

int ieee80211_if_change_type(struct ieee80211_sub_if_data *sdata,
			     enum nl80211_iftype type)
{
	struct ieee80211_local *local = sdata->local;
	bool running = ieee80211_sdata_running(sdata);
	int ret = 0;

	ASSERT_RTNL();
	lockdep_assert_wiphy(local->hw.wiphy);
	if (type == ieee80211_vif_type_p2p(&sdata->vif))
		return 0;
	if (type != NL80211_IFTYPE_STATION &&
	    type != NL80211_IFTYPE_P2P_CLIENT &&
	    type != NL80211_IFTYPE_AP && type != NL80211_IFTYPE_P2P_GO &&
	    type != NL80211_IFTYPE_MONITOR && type != NL80211_IFTYPE_AP_VLAN)
		return -EOPNOTSUPP; /* mesh, IBSS, OCB, NAN */
	if (running) {
		/* an AP with VLANs, and a VLAN, do not change while up */
		if ((sdata->vif.type == NL80211_IFTYPE_AP &&
		     !list_empty(&sdata->u.ap.vlans)) ||
		    sdata->vif.type == NL80211_IFTYPE_AP_VLAN ||
		    type == NL80211_IFTYPE_AP_VLAN)
			return -EBUSY;
		/* the driver may support a live type change; otherwise
		 * the interface goes down, changes and comes back up */
		ieee80211_stop_vif_queues(local, sdata,
					  IEEE80211_QUEUE_STOP_REASON_IFTYPE_CHANGE);
		synchronize_net();
		ieee80211_do_stop(sdata, false);
		if (sdata->vif.type != NL80211_IFTYPE_MONITOR &&
		    type != NL80211_IFTYPE_MONITOR) {
			bool p2p = type == NL80211_IFTYPE_P2P_CLIENT ||
				   type == NL80211_IFTYPE_P2P_GO;
			enum nl80211_iftype itype =
				type == NL80211_IFTYPE_P2P_GO ?
					NL80211_IFTYPE_AP : type;

			ret = drv_change_interface(local, sdata, itype, p2p);
		} else {
			ret = -EOPNOTSUPP;
		}
		if (ret) {
			/* remove and add again with the new type */
			if (sdata->flags & IEEE80211_SDATA_IN_DRIVER)
				drv_remove_interface(local, sdata);
			ieee80211_setup_sdata(sdata, type);
			ret = 0;
			if (type != NL80211_IFTYPE_MONITOR) {
				ret = drv_add_interface(local, sdata);
				if (!ret)
					ret = ieee80211_check_queues(sdata, type);
			}
		} else {
			ieee80211_setup_sdata(sdata, type);
		}
		if (!ret)
			ret = ieee80211_do_open(&sdata->wdev, false);
		ieee80211_wake_vif_queues(local, sdata,
					  IEEE80211_QUEUE_STOP_REASON_IFTYPE_CHANGE);
		return ret;
	}
	ieee80211_setup_sdata(sdata, type);
	if ((type == NL80211_IFTYPE_MONITOR || type == NL80211_IFTYPE_AP_VLAN) &&
	    sdata->vif.txq) {
		kfree(to_txq_info(sdata->vif.txq));
		sdata->vif.txq = NULL;
	} else if (type != NL80211_IFTYPE_MONITOR &&
		   type != NL80211_IFTYPE_AP_VLAN && !sdata->vif.txq) {
		struct txq_info *txqi;

		txqi = kzalloc(sizeof(*txqi) + local->hw.txq_data_size,
			       GFP_KERNEL);
		if (!txqi)
			return -ENOMEM;
		ieee80211_txq_init(sdata, NULL, txqi, 0);
	}
	return 0;
}

/* ===========================================================================
 * Helpers drivers use
 * ======================================================================== */

struct wireless_dev *ieee80211_vif_to_wdev(struct ieee80211_vif *vif)
{
	struct ieee80211_sub_if_data *sdata;

	if (!vif)
		return NULL;
	sdata = vif_to_sdata(vif);
	if (!ieee80211_sdata_running(sdata) ||
	    !(sdata->flags & IEEE80211_SDATA_IN_DRIVER))
		return NULL;
	return &sdata->wdev;
}
EXPORT_SYMBOL_GPL(ieee80211_vif_to_wdev);

struct ieee80211_vif *wdev_to_ieee80211_vif(struct wireless_dev *wdev)
{
	struct ieee80211_sub_if_data *sdata = IEEE80211_WDEV_TO_SUB_IF(wdev);

	if (!ieee80211_sdata_running(sdata) ||
	    !(sdata->flags & IEEE80211_SDATA_IN_DRIVER))
		return NULL;
	return &sdata->vif;
}
EXPORT_SYMBOL_GPL(wdev_to_ieee80211_vif);

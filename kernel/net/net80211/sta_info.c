/* LikeOS net80211 -- stations (peers): allocation, the RCU hash of all
 * stations of a radio, insertion into the driver, the state machine
 * NOTEXIST -> NONE -> AUTH -> ASSOC -> AUTHORIZED (each step reported to
 * the driver with sta_state, or sta_add/sta_remove for drivers without
 * it), destruction in two parts around an RCU grace period, statistics
 * for nl80211 and the lookups drivers use.
 *
 * Station objects are created, changed and destroyed under the wiphy
 * lock; the data path finds them with RCU (sta_info_get, the hash).  A
 * destroyed station is unlinked first, then -- after synchronize_net, so
 * no receive or transmit path still uses it -- its keys are removed, the
 * driver told and the memory freed.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "ieee80211_i.h"

struct hlist_head *sta_hash_bucket(struct ieee80211_local *local,
				   const u8 *addr)
{
	u32 h = (u32)addr[5] | (u32)addr[4] << 8 | (u32)addr[3] << 16;

	h ^= h >> 9;
	h ^= (u32)addr[2] << 3;
	return &local->sta_hash[h & (N80211_STA_HASH_SIZE - 1)];
}

void sta_info_init(struct ieee80211_local *local)
{
	for (int i = 0; i < N80211_STA_HASH_SIZE; i++)
		INIT_HLIST_HEAD(&local->sta_hash[i]);
	INIT_LIST_HEAD(&local->sta_list);
}

void sta_info_stop(struct ieee80211_local *local)
{
	WARN_ON_ONCE(!list_empty(&local->sta_list));
}

/* ---- lookups (RCU or wiphy lock) ---- */

struct sta_info *sta_info_get(struct ieee80211_sub_if_data *sdata,
			      const u8 *addr)
{
	struct ieee80211_local *local = sdata->local;
	struct sta_info *sta;

	for_each_sta_info_rcu(local, addr, sta) {
		if (sta->sdata == sdata)
			return sta;
	}
	return NULL;
}

/* Also finds the stations of the other interfaces of the same BSS: an
 * AP and its VLANs. */
struct sta_info *sta_info_get_bss(struct ieee80211_sub_if_data *sdata,
				  const u8 *addr)
{
	struct ieee80211_local *local = sdata->local;
	struct sta_info *sta;

	for_each_sta_info_rcu(local, addr, sta) {
		if (sta->sdata == sdata ||
		    (sta->sdata->bss && sta->sdata->bss == sdata->bss))
			return sta;
	}
	return NULL;
}

struct sta_info *sta_info_get_by_idx(struct ieee80211_sub_if_data *sdata,
				     int idx)
{
	struct ieee80211_local *local = sdata->local;
	struct sta_info *sta;
	int i = 0;

	list_for_each_entry_rcu(sta, &local->sta_list, list) {
		if (sdata != sta->sdata)
			continue;
		if (i < idx) {
			++i;
			continue;
		}
		return sta;
	}
	return NULL;
}

struct ieee80211_sta *ieee80211_find_sta(struct ieee80211_vif *vif,
					 const u8 *addr)
{
	struct sta_info *sta;

	if (!vif)
		return NULL;
	sta = sta_info_get_bss(vif_to_sdata(vif), addr);
	if (!sta || !sta->uploaded)
		return NULL;
	return &sta->sta;
}
EXPORT_SYMBOL(ieee80211_find_sta);

struct ieee80211_sta *ieee80211_find_sta_by_ifaddr(struct ieee80211_hw *hw,
						   const u8 *addr,
						   const u8 *localaddr)
{
	struct ieee80211_local *local = hw_to_local(hw);
	struct sta_info *sta;

	/* Only uploaded stations: a driver must not see ones it does not
	 * know of.  More than one may match without localaddr (several
	 * interfaces connected to the same AP): the first wins. */
	for_each_sta_info_rcu(local, addr, sta) {
		if (localaddr &&
		    !ether_addr_equal(sta->sdata->vif.addr, localaddr))
			continue;
		if (!sta->uploaded)
			return NULL;
		return &sta->sta;
	}
	return NULL;
}
EXPORT_SYMBOL_GPL(ieee80211_find_sta_by_ifaddr);

struct ieee80211_sta *
ieee80211_find_sta_by_link_addrs(struct ieee80211_hw *hw, const u8 *addr,
				 const u8 *localaddr, unsigned int *link_id)
{
	struct ieee80211_sta *sta = ieee80211_find_sta_by_ifaddr(hw, addr,
								 localaddr);

	if (sta && link_id)
		*link_id = 0;
	return sta;
}
EXPORT_SYMBOL_GPL(ieee80211_find_sta_by_link_addrs);

struct ieee80211_sta *__ieee80211_iterate_stations(struct ieee80211_hw *hw,
						   struct ieee80211_sta *prev)
{
	struct ieee80211_local *local = hw_to_local(hw);
	struct sta_info *sta = prev ? container_of_sta(prev) : NULL;

	lockdep_assert_wiphy(hw->wiphy);
	sta = list_prepare_entry(sta, &local->sta_list, list);
	list_for_each_entry_continue(sta, &local->sta_list, list) {
		if (!sta->uploaded)
			continue;
		return &sta->sta;
	}
	return NULL;
}
EXPORT_SYMBOL_GPL(__ieee80211_iterate_stations);

void ieee80211_iterate_stations_atomic(struct ieee80211_hw *hw,
				       void (*iterator)(void *data,
							struct ieee80211_sta *sta),
				       void *data)
{
	struct ieee80211_local *local = hw_to_local(hw);
	struct sta_info *sta;

	rcu_read_lock();
	list_for_each_entry_rcu(sta, &local->sta_list, list) {
		if (!sta->uploaded)
			continue;
		iterator(data, &sta->sta);
	}
	rcu_read_unlock();
}
EXPORT_SYMBOL_GPL(ieee80211_iterate_stations_atomic);

/* ---- allocation ---- */

static void sta_info_free_txqs(struct sta_info *sta)
{
	for (int i = 0; i < (int)ARRAY_SIZE(sta->sta.txq); i++) {
		if (!sta->sta.txq[i])
			continue;
		ieee80211_txq_purge(sta->local, to_txq_info(sta->sta.txq[i]));
	}
}

void sta_info_free(struct ieee80211_local *local, struct sta_info *sta)
{
	(void)local;
	if (sta->rate_ctrl)
		rate_control_free_sta(sta);
	ieee80211_agg_tx_free_sta(sta);
	sta_info_free_txqs(sta);
	if (sta->sta.txq[0])
		kfree(to_txq_info(sta->sta.txq[0]));
	kfree(rcu_dereference_raw(sta->sta.rates));
	ieee80211_destroy_frag_cache(&sta->frags);
	kfree(sta);
}

struct sta_info *sta_info_alloc(struct ieee80211_sub_if_data *sdata,
				const u8 *addr, gfp_t gfp)
{
	struct ieee80211_local *local = sdata->local;
	struct ieee80211_hw *hw = &local->hw;
	struct sta_info *sta;
	size_t txq_size = ALIGN(sizeof(struct txq_info) + hw->txq_data_size,
				sizeof(void *));
	u8 *txq_mem;
	int i;

	sta = kzalloc(sizeof(*sta) + hw->sta_data_size, gfp);
	if (!sta)
		return NULL;
	sta->local = local;
	sta->sdata = sdata;
	spin_lock_init(&sta->lock);
	spin_lock_init(&sta->rate_ctrl_lock);
	memcpy(sta->addr, addr, ETH_ALEN);
	memcpy(sta->sta.addr, addr, ETH_ALEN);
	memcpy(sta->deflink.addr, addr, ETH_ALEN);
	memcpy(sta->sta.deflink.addr, addr, ETH_ALEN);
	sta->sta.max_rx_aggregation_subframes =
		local->hw.max_rx_aggregation_subframes;
	sta->sta.max_amsdu_subframes = 0;
	sta->deflink.sta = sta;
	sta->deflink.link_id = 0;
	sta->deflink.pub = &sta->sta.deflink;
	sta->sta.deflink.sta = &sta->sta;
	sta->sta.deflink.link_id = 0;
	sta->sta.deflink.smps_mode = IEEE80211_SMPS_OFF;
	sta->sta.cur = &sta->sta.deflink.agg;
	rcu_assign_pointer(sta->link[0], &sta->deflink);
	rcu_assign_pointer(sta->sta.link[0], &sta->sta.deflink);
	ieee80211_fragment_cache_init(&sta->frags);
	ieee80211_ps_sta_init(sta);
	wiphy_work_init(&sta->ampdu_mlme.work, ieee80211_ba_session_work);
	sta->sta_state = IEEE80211_STA_NONE;
	sta->airtime_weight = IEEE80211_DEFAULT_AIRTIME_WEIGHT;
	sta->assoc_at = jiffies;
	sta->assoc_at_ns = ktime_get_boottime_ns();
	ewma_signal_init(&sta->deflink.rx_stats_avg.signal);
	ewma_avg_signal_init(&sta->deflink.status_stats.avg_ack_signal);
	for (i = 0; i < IEEE80211_MAX_CHAINS; i++)
		ewma_signal_init(&sta->deflink.rx_stats_avg.chain_signal[i]);
	sta->deflink.rx_stats.last_rx = jiffies;
	/* mark TID 0 .. 15 sequence counters as never used */
	for (i = 0; i < IEEE80211_NUM_TIDS + 1; i++)
		sta->last_seq_ctrl[i] = cpu_to_le16(USHRT_MAX);

	/* the station's TXQs, one block (16 TIDs + management) */
	txq_mem = kcalloc(ARRAY_SIZE(sta->sta.txq), txq_size, gfp);
	if (!txq_mem) {
		kfree(sta);
		return NULL;
	}
	for (i = 0; i < (int)ARRAY_SIZE(sta->sta.txq); i++) {
		struct txq_info *txq = (struct txq_info *)(txq_mem +
							   (size_t)i * txq_size);

		/* the driver never sees an AP VLAN: its stations' queues
		 * are the AP's */
		ieee80211_txq_init(n80211_vlan_ap(sdata), sta, txq, i);
	}
	/* sta->sta.txq[0] is the block's start (freed with it); a
	 * management TXQ that is not used stays unset */

	/* default: everything the band offers until association tells */
	for (i = 0; i < NUM_NL80211_BANDS; i++) {
		struct ieee80211_supported_band *sband =
			local->hw.wiphy->bands[i];

		if (!sband)
			continue;
		sta->sta.deflink.supp_rates[i] =
			(u32)((1ULL << sband->n_bitrates) - 1);
	}
	sta->sta.deflink.rx_nss = 1;
	sta->sta.deflink.bandwidth = IEEE80211_STA_RX_BW_20;
	sta->deflink.cur_max_bandwidth = IEEE80211_STA_RX_BW_20;
	sta->sta.deflink.agg.max_amsdu_len = IEEE80211_MAX_MPDU_LEN_HT_BA;
	ieee80211_sta_recalc_aggregates(&sta->sta);
	return sta;
}

/* ---- insertion into the driver and the hash ---- */

int drv_sta_state(struct ieee80211_local *local,
		  struct ieee80211_sub_if_data *sdata, struct sta_info *sta,
		  enum ieee80211_sta_state old_state,
		  enum ieee80211_sta_state new_state)
{
	int ret = 0;

	might_sleep();
	lockdep_assert_wiphy(local->hw.wiphy);
	sdata = get_bss_sdata(sdata);
	if (!check_sdata_in_driver(sdata))
		return -EIO;
	if (local->ops->sta_state) {
		ret = local->ops->sta_state(&local->hw, &sdata->vif, &sta->sta,
					    old_state, new_state);
	} else if (old_state == IEEE80211_STA_AUTH &&
		   new_state == IEEE80211_STA_ASSOC) {
		ret = drv_sta_add(local, sdata, &sta->sta);
		if (ret == 0)
			sta->uploaded = true;
	} else if (old_state == IEEE80211_STA_ASSOC &&
		   new_state == IEEE80211_STA_AUTH) {
		drv_sta_remove(local, sdata, &sta->sta);
	}
	return ret;
}

static int sta_info_insert_drv_state(struct ieee80211_local *local,
				     struct ieee80211_sub_if_data *sdata,
				     struct sta_info *sta)
{
	enum ieee80211_sta_state state;
	int err = 0;

	for (state = IEEE80211_STA_NOTEXIST; state < sta->sta_state; state++) {
		err = drv_sta_state(local, sdata, sta, state, state + 1);
		if (err)
			break;
	}
	if (!err) {
		/* drivers using sta_add only know it after ASSOC */
		if (!local->ops->sta_add)
			sta->uploaded = true;
		return 0;
	}
	if (sdata->vif.type == NL80211_IFTYPE_ADHOC) {
		sdata_info(sdata, "failed to move IBSS STA %pM to state %d (%d) - keeping it anyway\n",
			   sta->sta.addr, state + 1, err);
		err = 0;
	}
	/* unwind on error */
	for (; state > IEEE80211_STA_NOTEXIST; state--)
		WARN_ON(drv_sta_state(local, sdata, sta, state, state - 1));
	return err;
}

static int sta_info_insert_check(struct sta_info *sta)
{
	struct ieee80211_sub_if_data *sdata = sta->sdata;

	lockdep_assert_wiphy(sdata->local->hw.wiphy);
	if (unlikely(!ieee80211_sdata_running(sdata)))
		return -ENETDOWN;
	if (WARN_ON(ether_addr_equal(sta->sta.addr, sdata->vif.addr) ||
		    !is_valid_ether_addr(sta->sta.addr)))
		return -EINVAL;
	return 0;
}

int sta_info_insert_rcu(struct sta_info *sta)
{
	struct ieee80211_local *local = sta->local;
	struct ieee80211_sub_if_data *sdata = sta->sdata;
	int err;

	might_sleep();
	lockdep_assert_wiphy(local->hw.wiphy);
	err = sta_info_insert_check(sta);
	if (err) {
		rcu_read_lock();
		goto out_free;
	}
	/* check if STA exists already */
	if (sta_info_get_bss(sdata, sta->sta.addr)) {
		err = -EEXIST;
		rcu_read_lock();
		goto out_free;
	}
	if (local->num_sta >= 2048) {
		err = -ENOSPC;
		rcu_read_lock();
		goto out_free;
	}
	/* make the station known to the driver first */
	err = sta_info_insert_drv_state(local, sdata, sta);
	if (err) {
		rcu_read_lock();
		goto out_free;
	}
	set_sta_flag(sta, WLAN_STA_INSERTED);
	local->num_sta++;
	local->sta_generation++;
	smp_mb();
	hlist_add_head_rcu(&sta->hash_node,
			   sta_hash_bucket(local, sta->sta.addr));
	list_add_tail_rcu(&sta->list, &local->sta_list);
	/* the context's needed width before the driver uses the station */
	if (sta->sta_state >= IEEE80211_STA_ASSOC)
		ieee80211_recalc_min_chandef(sdata);
	/* rate control (the driver's or ours) */
	if (!sta->rate_ctrl && !ieee80211_hw_check(&local->hw, HAS_RATE_CONTROL))
		rate_control_alloc_sta(sta);
	rcu_read_lock();
	ieee80211_check_fast_xmit(sta);
	ieee80211_check_fast_rx(sta);
	return 0;

out_free:
	sta_info_free(local, sta);
	return err;
}

int sta_info_insert(struct sta_info *sta)
{
	int err = sta_info_insert_rcu(sta);

	rcu_read_unlock();
	return err;
}

/* ---- state machine ---- */

static void sta_port_changed(struct sta_info *sta, bool authorized)
{
	struct ieee80211_sub_if_data *sdata = sta->sdata;

	if (n80211_is_ap(sdata) ||
	    sdata->vif.type == NL80211_IFTYPE_AP_VLAN) {
		/* group traffic goes out while an authorized station is there */
		if (authorized)
			ieee80211_vif_inc_num_mcast(sdata);
		else
			ieee80211_vif_dec_num_mcast(sdata);
		return;
	}
	if (sdata->vif.type != NL80211_IFTYPE_STATION &&
	    sdata->vif.type != NL80211_IFTYPE_P2P_CLIENT)
		return;
	if (!sdata->dev)
		return;
	/* the lead's link contract: dormant until the supplicant (or the
	 * open-network association) authorizes the port */
	if (authorized)
		netif_dormant_off(sdata->dev);
	else
		netif_dormant_on(sdata->dev);
}

int sta_info_move_state(struct sta_info *sta,
			enum ieee80211_sta_state new_state)
{
	might_sleep();
	if (sta->sta_state == new_state)
		return 0;

	/* check allowed transitions first */
	switch (new_state) {
	case IEEE80211_STA_NONE:
		if (sta->sta_state != IEEE80211_STA_AUTH)
			return -EINVAL;
		break;
	case IEEE80211_STA_AUTH:
		if (sta->sta_state != IEEE80211_STA_NONE &&
		    sta->sta_state != IEEE80211_STA_ASSOC)
			return -EINVAL;
		break;
	case IEEE80211_STA_ASSOC:
		if (sta->sta_state != IEEE80211_STA_AUTH &&
		    sta->sta_state != IEEE80211_STA_AUTHORIZED)
			return -EINVAL;
		break;
	case IEEE80211_STA_AUTHORIZED:
		if (sta->sta_state != IEEE80211_STA_ASSOC)
			return -EINVAL;
		break;
	default:
		WARN(1, "invalid state %d", new_state);
		return -EINVAL;
	}

	/* The driver is told first when the state goes up (it may refuse);
	 * when it goes down, the stack's own state changes first (no more
	 * authorized frames on the fast path) and the driver may not fail. */
	if (new_state > sta->sta_state &&
	    test_sta_flag(sta, WLAN_STA_INSERTED)) {
		int err = drv_sta_state(sta->local, sta->sdata, sta,
					sta->sta_state, new_state);
		if (err)
			return err;
	}

	/* reflect the change in all state variables */
	switch (new_state) {
	case IEEE80211_STA_NONE:
		if (sta->sta_state == IEEE80211_STA_AUTH)
			clear_bit(WLAN_STA_AUTH, sta->_flags);
		break;
	case IEEE80211_STA_AUTH:
		if (sta->sta_state == IEEE80211_STA_NONE) {
			set_bit(WLAN_STA_AUTH, sta->_flags);
		} else if (sta->sta_state == IEEE80211_STA_ASSOC) {
			clear_bit(WLAN_STA_ASSOC, sta->_flags);
			ieee80211_recalc_min_chandef(sta->sdata);
		}
		break;
	case IEEE80211_STA_ASSOC:
		if (sta->sta_state == IEEE80211_STA_AUTH) {
			set_bit(WLAN_STA_ASSOC, sta->_flags);
			sta->assoc_at = jiffies;
			sta->assoc_at_ns = ktime_get_boottime_ns();
			ieee80211_recalc_min_chandef(sta->sdata);
		} else if (sta->sta_state == IEEE80211_STA_AUTHORIZED) {
			ieee80211_clear_fast_xmit(sta);
			ieee80211_clear_fast_rx(sta);
			clear_bit(WLAN_STA_AUTHORIZED, sta->_flags);
			sta_port_changed(sta, false);
		}
		break;
	case IEEE80211_STA_AUTHORIZED:
		if (sta->sta_state == IEEE80211_STA_ASSOC) {
			set_bit(WLAN_STA_AUTHORIZED, sta->_flags);
			sta->sta_state = new_state;
			ieee80211_check_fast_xmit(sta);
			ieee80211_check_fast_rx(sta);
			sta_port_changed(sta, true);
			return 0;
		}
		break;
	default:
		break;
	}
	if (new_state < sta->sta_state &&
	    test_sta_flag(sta, WLAN_STA_INSERTED)) {
		int err = drv_sta_state(sta->local, sta->sdata, sta,
					sta->sta_state, new_state);

		WARN_ONCE(err, "driver failed a station state step down: %d\n",
			  err);
	}
	sta->sta_state = new_state;
	return 0;
}

/* ---- destruction ---- */

static int __sta_info_destroy_part1(struct sta_info *sta)
{
	struct ieee80211_local *local = sta->local;
	struct ieee80211_sub_if_data *sdata = sta->sdata;

	might_sleep();
	lockdep_assert_wiphy(local->hw.wiphy);
	if (!test_sta_flag(sta, WLAN_STA_INSERTED) || sta->removed)
		return -ENOENT;

	/* The aggregation sessions end while the driver and the receive
	 * path still know the station: frames that wait in a driver's
	 * reorder buffer are handed on now.  No new session may start
	 * behind the tear-down. */
	set_sta_flag(sta, WLAN_STA_BLOCK_BA);
	ieee80211_sta_tear_down_BA_sessions(sta, AGG_STOP_DESTROY_STA);

	/* Before removing the station, take it out of the port: no more
	 * frames are transmitted to it from here on (fast path cleared). */
	if (sta->sta_state == IEEE80211_STA_AUTHORIZED) {
		int ret = sta_info_move_state(sta, IEEE80211_STA_ASSOC);

		WARN_ON_ONCE(ret);
	}
	sta->removed = true;
	ieee80211_clear_fast_xmit(sta);
	ieee80211_clear_fast_rx(sta);
	if (sta->uploaded)
		drv_sta_pre_rcu_remove(local, sdata, sta);
	/* the 4-address station of a WDS VLAN */
	if (sdata->vif.type == NL80211_IFTYPE_AP_VLAN &&
	    rcu_access_pointer(sdata->u.vlan.sta) == sta)
		RCU_INIT_POINTER(sdata->u.vlan.sta, NULL);

	hlist_del_rcu(&sta->hash_node);
	list_del_rcu(&sta->list);
	local->num_sta--;
	local->sta_generation++;
	return 0;
}

static void __sta_info_destroy_part2(struct sta_info *sta, bool recalc)
{
	struct ieee80211_local *local = sta->local;
	struct ieee80211_sub_if_data *sdata = sta->sdata;
	bool was_assoc = sta->sta_state >= IEEE80211_STA_ASSOC;
	int ret;

	might_sleep();
	lockdep_assert_wiphy(local->hw.wiphy);

	/* now keys can no longer be reached */
	ieee80211_free_sta_keys(local, sta);

	/* disable TIM bit - last chance to tell driver */
	clear_bit(WLAN_STA_INSERTED, sta->_flags);
	ieee80211_ps_sta_purge(sta);

	while (sta->sta_state > IEEE80211_STA_NONE) {
		/* drv_sta_state is skipped: tell the driver below */
		enum ieee80211_sta_state down = sta->sta_state - 1;

		if (sta->uploaded) {
			ret = drv_sta_state(local, sdata, sta, sta->sta_state,
					    down);
			WARN_ON_ONCE(ret);
		}
		if (sta->sta_state == IEEE80211_STA_AUTHORIZED)
			clear_bit(WLAN_STA_AUTHORIZED, sta->_flags);
		else if (sta->sta_state == IEEE80211_STA_ASSOC)
			clear_bit(WLAN_STA_ASSOC, sta->_flags);
		else if (sta->sta_state == IEEE80211_STA_AUTH)
			clear_bit(WLAN_STA_AUTH, sta->_flags);
		sta->sta_state = down;
	}
	if (sta->uploaded && local->ops->sta_state) {
		ret = drv_sta_state(local, sdata, sta, IEEE80211_STA_NONE,
				    IEEE80211_STA_NOTEXIST);
		WARN_ON_ONCE(ret != 0);
	}
	sta->uploaded = false;
	/* the width the context still needs without it (a flush does this
	 * once for all) */
	if (recalc && was_assoc)
		ieee80211_recalc_min_chandef(sdata);
	wiphy_work_cancel(local->hw.wiphy, &sta->ampdu_mlme.work);
	/* hostapd (and monitoring tools) learn that an AP station is gone
	 * (on the VLAN it was in) */
	if ((n80211_is_ap(sdata) ||
	     sdata->vif.type == NL80211_IFTYPE_AP_VLAN) && sdata->dev) {
		struct station_info *sinfo = kzalloc(sizeof(*sinfo), GFP_KERNEL);

		if (sinfo) {
			sta_set_sinfo(sta, sinfo, false);
			cfg80211_del_sta_sinfo(&sdata->wdev, sta->sta.addr, sinfo,
					       GFP_KERNEL);
			kfree(sinfo);
		}
	}
	sta_info_free(local, sta);
}

static int __sta_info_destroy(struct sta_info *sta)
{
	int err = __sta_info_destroy_part1(sta);

	if (err)
		return err;
	synchronize_net();
	__sta_info_destroy_part2(sta, true);
	return 0;
}

int sta_info_destroy_addr(struct ieee80211_sub_if_data *sdata, const u8 *addr)
{
	struct sta_info *sta;

	lockdep_assert_wiphy(sdata->local->hw.wiphy);
	sta = sta_info_get(sdata, addr);
	if (!sta)
		return -ENOENT;
	return __sta_info_destroy(sta);
}

int sta_info_destroy_addr_bss(struct ieee80211_sub_if_data *sdata,
			      const u8 *addr)
{
	struct sta_info *sta;

	lockdep_assert_wiphy(sdata->local->hw.wiphy);
	sta = sta_info_get_bss(sdata, addr);
	if (!sta)
		return -ENOENT;
	return __sta_info_destroy(sta);
}

int __sta_info_flush(struct ieee80211_sub_if_data *sdata, bool vlans,
		     int link_id, struct sta_info *do_not_flush_sta)
{
	struct ieee80211_local *local = sdata->local;
	struct sta_info *sta, *tmp;
	LIST_HEAD(free_list);
	int ret = 0;

	(void)link_id;
	might_sleep();
	lockdep_assert_wiphy(local->hw.wiphy);
	WARN_ON(vlans && !sdata->bss);

	list_for_each_entry_safe(sta, tmp, &local->sta_list, list) {
		if (sdata != sta->sdata &&
		    (!vlans || sdata->bss != sta->sdata->bss))
			continue;
		if (sta == do_not_flush_sta)
			continue;
		if (!WARN_ON(__sta_info_destroy_part1(sta)))
			list_add(&sta->free_list, &free_list);
		ret++;
	}
	if (!list_empty(&free_list)) {
		synchronize_net();
		list_for_each_entry_safe(sta, tmp, &free_list, free_list)
			__sta_info_destroy_part2(sta, false);
		ieee80211_recalc_min_chandef(sdata);
	}
	return ret;
}

/* ---- statistics ---- */

void sta_set_sinfo(struct sta_info *sta, struct station_info *sinfo,
		   bool tidstats)
{
	struct ieee80211_sub_if_data *sdata = sta->sdata;
	struct ieee80211_local *local = sdata->local;
	u32 thr = 0;
	int i, ac;

	(void)tidstats;
	sinfo->generation = sdata->local->sta_generation;
	/* do before driver, so beacon filtering drivers have a chance to
	 * override the values */
	drv_sta_statistics(local, sdata, &sta->sta, sinfo);

	sinfo->filled |= BIT_ULL(NL80211_STA_INFO_INACTIVE_TIME) |
			 BIT_ULL(NL80211_STA_INFO_STA_FLAGS) |
			 BIT_ULL(NL80211_STA_INFO_BSS_PARAM) |
			 BIT_ULL(NL80211_STA_INFO_CONNECTED_TIME) |
			 BIT_ULL(NL80211_STA_INFO_ASSOC_AT_BOOTTIME) |
			 BIT_ULL(NL80211_STA_INFO_RX_DROP_MISC);
	if (sdata->vif.type == NL80211_IFTYPE_STATION) {
		sinfo->beacon_loss_count =
			sdata->u.mgd.beacon_loss_count;
		sinfo->filled |= BIT_ULL(NL80211_STA_INFO_BEACON_LOSS);
	}
	sinfo->connected_time = (u32)((jiffies - sta->assoc_at) / HZ);
	sinfo->assoc_at = sta->assoc_at_ns;
	sinfo->inactive_time =
		jiffies_to_msecs(jiffies - sta->deflink.rx_stats.last_rx);

	if (!(sinfo->filled & (BIT_ULL(NL80211_STA_INFO_TX_BYTES64) |
			       BIT_ULL(NL80211_STA_INFO_TX_BYTES)))) {
		sinfo->tx_bytes = 0;
		for (ac = 0; ac < IEEE80211_NUM_ACS; ac++)
			sinfo->tx_bytes += sta->deflink.tx_stats.bytes[ac];
		sinfo->filled |= BIT_ULL(NL80211_STA_INFO_TX_BYTES64);
	}
	if (!(sinfo->filled & BIT_ULL(NL80211_STA_INFO_TX_PACKETS))) {
		sinfo->tx_packets = 0;
		for (ac = 0; ac < IEEE80211_NUM_ACS; ac++)
			sinfo->tx_packets += (u32)sta->deflink.tx_stats.packets[ac];
		sinfo->filled |= BIT_ULL(NL80211_STA_INFO_TX_PACKETS);
	}
	if (!(sinfo->filled & (BIT_ULL(NL80211_STA_INFO_RX_BYTES64) |
			       BIT_ULL(NL80211_STA_INFO_RX_BYTES)))) {
		sinfo->rx_bytes = sta->deflink.rx_stats.bytes;
		sinfo->filled |= BIT_ULL(NL80211_STA_INFO_RX_BYTES64);
	}
	if (!(sinfo->filled & BIT_ULL(NL80211_STA_INFO_RX_PACKETS))) {
		sinfo->rx_packets = (u32)sta->deflink.rx_stats.packets;
		sinfo->filled |= BIT_ULL(NL80211_STA_INFO_RX_PACKETS);
	}
	if (!(sinfo->filled & BIT_ULL(NL80211_STA_INFO_TX_RETRIES))) {
		sinfo->tx_retries = (u32)sta->deflink.status_stats.retry_count;
		sinfo->filled |= BIT_ULL(NL80211_STA_INFO_TX_RETRIES);
	}
	if (!(sinfo->filled & BIT_ULL(NL80211_STA_INFO_TX_FAILED))) {
		sinfo->tx_failed = (u32)sta->deflink.status_stats.retry_failed;
		sinfo->filled |= BIT_ULL(NL80211_STA_INFO_TX_FAILED);
	}
	sinfo->rx_dropped_misc = (u32)sta->deflink.rx_stats.dropped;

	if (ieee80211_hw_check(&sta->local->hw, SIGNAL_DBM) ||
	    ieee80211_hw_check(&sta->local->hw, SIGNAL_UNSPEC)) {
		if (!(sinfo->filled & BIT_ULL(NL80211_STA_INFO_SIGNAL))) {
			sinfo->signal = (s8)sta->deflink.rx_stats.last_signal;
			sinfo->filled |= BIT_ULL(NL80211_STA_INFO_SIGNAL);
		}
		if (!(sinfo->filled & BIT_ULL(NL80211_STA_INFO_SIGNAL_AVG))) {
			sinfo->signal_avg =
				-ewma_signal_read(&sta->deflink.rx_stats_avg.signal);
			sinfo->filled |= BIT_ULL(NL80211_STA_INFO_SIGNAL_AVG);
		}
	}
	if (sta->deflink.rx_stats.chains &&
	    !(sinfo->filled & (BIT_ULL(NL80211_STA_INFO_CHAIN_SIGNAL) |
			       BIT_ULL(NL80211_STA_INFO_CHAIN_SIGNAL_AVG)))) {
		sinfo->filled |= BIT_ULL(NL80211_STA_INFO_CHAIN_SIGNAL) |
				 BIT_ULL(NL80211_STA_INFO_CHAIN_SIGNAL_AVG);
		sinfo->chains = sta->deflink.rx_stats.chains;
		for (i = 0; i < (int)ARRAY_SIZE(sinfo->chain_signal); i++) {
			sinfo->chain_signal[i] =
				sta->deflink.rx_stats.chain_signal_last[i];
			sinfo->chain_signal_avg[i] =
				-ewma_signal_read(&sta->deflink.rx_stats_avg.chain_signal[i]);
		}
	}
	if (!(sinfo->filled & BIT_ULL(NL80211_STA_INFO_TX_BITRATE)) &&
	    sta->deflink.tx_stats.last_rate_info.legacy +
		    sta->deflink.tx_stats.last_rate_info.mcs +
		    sta->deflink.tx_stats.last_rate_info.flags) {
		sinfo->txrate = sta->deflink.tx_stats.last_rate_info;
		sinfo->filled |= BIT_ULL(NL80211_STA_INFO_TX_BITRATE);
	}

	sinfo->bss_param.flags = 0;
	if (sdata->vif.bss_conf.use_cts_prot)
		sinfo->bss_param.flags |= BSS_PARAM_FLAGS_CTS_PROT;
	if (sdata->vif.bss_conf.use_short_preamble)
		sinfo->bss_param.flags |= BSS_PARAM_FLAGS_SHORT_PREAMBLE;
	if (sdata->vif.bss_conf.use_short_slot)
		sinfo->bss_param.flags |= BSS_PARAM_FLAGS_SHORT_SLOT_TIME;
	sinfo->bss_param.dtim_period = sdata->vif.bss_conf.dtim_period;
	sinfo->bss_param.beacon_interval = sdata->vif.bss_conf.beacon_int;

	sinfo->sta_flags.set = 0;
	sinfo->sta_flags.mask = BIT(NL80211_STA_FLAG_AUTHORIZED) |
				BIT(NL80211_STA_FLAG_SHORT_PREAMBLE) |
				BIT(NL80211_STA_FLAG_WME) |
				BIT(NL80211_STA_FLAG_MFP) |
				BIT(NL80211_STA_FLAG_AUTHENTICATED) |
				BIT(NL80211_STA_FLAG_ASSOCIATED) |
				BIT(NL80211_STA_FLAG_TDLS_PEER);
	if (test_sta_flag(sta, WLAN_STA_AUTHORIZED))
		sinfo->sta_flags.set |= BIT(NL80211_STA_FLAG_AUTHORIZED);
	if (test_sta_flag(sta, WLAN_STA_SHORT_PREAMBLE))
		sinfo->sta_flags.set |= BIT(NL80211_STA_FLAG_SHORT_PREAMBLE);
	if (sta->sta.wme)
		sinfo->sta_flags.set |= BIT(NL80211_STA_FLAG_WME);
	if (test_sta_flag(sta, WLAN_STA_MFP))
		sinfo->sta_flags.set |= BIT(NL80211_STA_FLAG_MFP);
	if (test_sta_flag(sta, WLAN_STA_AUTH))
		sinfo->sta_flags.set |= BIT(NL80211_STA_FLAG_AUTHENTICATED);
	if (test_sta_flag(sta, WLAN_STA_ASSOC))
		sinfo->sta_flags.set |= BIT(NL80211_STA_FLAG_ASSOCIATED);

	thr = drv_get_expected_throughput(local, sta);
	if (!thr && sta->rate_ctrl && sta->rate_ctrl->ops->get_expected_throughput)
		thr = sta->rate_ctrl->ops->get_expected_throughput(sta->rate_ctrl_priv);
	if (thr != 0) {
		sinfo->filled |= BIT_ULL(NL80211_STA_INFO_EXPECTED_THROUGHPUT);
		sinfo->expected_throughput = thr;
	}
}

/* ---- odds drivers call ---- */

void ieee80211_sta_register_airtime(struct ieee80211_sta *pubsta, u8 tid,
				    u32 tx_airtime, u32 rx_airtime)
{
	struct sta_info *sta = container_of_sta(pubsta);
	u8 ac = (u8)ieee80211_ac_from_tid(tid & 7);
	u32 airtime = tx_airtime + rx_airtime;

	spin_lock_bh(&sta->lock);
	sta->airtime[ac].tx_airtime += tx_airtime;
	sta->airtime[ac].rx_airtime += rx_airtime;
	sta->airtime[ac].deficit -= (s32)min_t(u32, airtime, 1u << 20);
	spin_unlock_bh(&sta->lock);
}
EXPORT_SYMBOL(ieee80211_sta_register_airtime);

void ieee80211_sta_update_pending_airtime(struct ieee80211_local *local,
					  struct sta_info *sta, u8 ac,
					  u16 tx_airtime, bool tx_completed)
{
	/* airtime queue limits (AQL): the estimated airtime of frames given
	 * to the driver, until their status (tx.c ieee80211_txq_airtime_check) */
	int a = tx_completed ? -(int)tx_airtime : (int)tx_airtime;

	if (ac >= IEEE80211_NUM_ACS || !tx_airtime)
		return;
	if (sta) {
		if (atomic_add_return(a, &sta->airtime_pending[ac]) < 0)
			atomic_set(&sta->airtime_pending[ac], 0);
	}
	if (atomic_add_return(a, &local->aql_ac_pending_airtime[ac]) < 0)
		atomic_set(&local->aql_ac_pending_airtime[ac], 0);
	if (atomic_add_return(a, &local->aql_total_pending_airtime) < 0)
		atomic_set(&local->aql_total_pending_airtime, 0);
}

void ieee80211_sta_recalc_aggregates(struct ieee80211_sta *pubsta)
{
	struct ieee80211_sta_aggregates *agg = &pubsta->deflink.agg;
	u16 max_rc = agg->max_amsdu_len;
	int i;

	/* the per-TID limit is the smaller of link and TID limit */
	if (!agg->max_rc_amsdu_len || agg->max_rc_amsdu_len > max_rc)
		agg->max_rc_amsdu_len = max_rc;
	for (i = 0; i < IEEE80211_NUM_TIDS; i++)
		if (!agg->max_tid_amsdu_len[i] ||
		    agg->max_tid_amsdu_len[i] > max_rc)
			agg->max_tid_amsdu_len[i] = max_rc;
	pubsta->cur = agg;
}
EXPORT_SYMBOL(ieee80211_sta_recalc_aggregates);

void ieee80211_sta_set_rx_nss(struct link_sta_info *link_sta)
{
	ieee80211_sta_init_nss(link_sta);
}

/* sta_info_recalc_tim, ieee80211_sta_expire: ps.c */

/* LikeOS net80211 -- utilities: the hardware queue stop/wake machinery
 * (stop reasons, refcounted), the interface iterators drivers use, the
 * radio's work queue, WMM defaults, frame durations, frames drivers ask
 * the stack to build (null data, PS-Poll, probe requests, RTS/CTS),
 * authentication/deauthentication frames of the MLME, the probe request
 * elements, and the hardware restart (reconfiguration after a firmware
 * crash: interfaces, channel contexts, stations and keys are given to
 * the driver again).
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "ieee80211_i.h"

struct ieee80211_hw *wiphy_to_ieee80211_hw(struct wiphy *wiphy)
{
	struct ieee80211_local *local;

	local = wiphy_priv(wiphy);
	return &local->hw;
}
EXPORT_SYMBOL(wiphy_to_ieee80211_hw);

struct ieee80211_supported_band *
ieee80211_get_link_sband(struct ieee80211_link_data *link)
{
	struct ieee80211_local *local = link->sdata->local;
	struct ieee80211_chanctx_conf *chanctx_conf;
	enum nl80211_band band;

	rcu_read_lock();
	chanctx_conf = rcu_dereference(link->conf->chanctx_conf);
	if (!chanctx_conf) {
		rcu_read_unlock();
		return NULL;
	}
	band = chanctx_conf->def.chan->band;
	rcu_read_unlock();
	return local->hw.wiphy->bands[band];
}

struct ieee80211_supported_band *
ieee80211_get_sband(struct ieee80211_sub_if_data *sdata)
{
	return ieee80211_get_link_sband(&sdata->deflink);
}

u32 ieee80211_sta_get_lowest_rate(struct ieee80211_supported_band *sband)
{
	return sband && sband->n_bitrates ? BIT(0) : 0;
}

u8 *ieee80211_get_bssid(struct ieee80211_hdr *hdr, size_t len,
			enum nl80211_iftype type)
{
	__le16 fc = hdr->frame_control;

	if (ieee80211_is_data(fc)) {
		if (len < 24) /* drop incorrect hdr len (data) */
			return NULL;
		if (ieee80211_has_a4(fc))
			return NULL;
		if (ieee80211_has_tods(fc))
			return hdr->addr1;
		if (ieee80211_has_fromds(fc))
			return hdr->addr2;
		return hdr->addr3;
	}
	if (ieee80211_is_s1g_beacon(fc))
		return NULL;
	if (ieee80211_is_mgmt(fc)) {
		if (len < 24) /* drop incorrect hdr len (mgmt) */
			return NULL;
		return hdr->addr3;
	}
	if (ieee80211_is_ctl(fc)) {
		if (ieee80211_is_pspoll(fc))
			return hdr->addr1;
		if (ieee80211_is_back_req(fc)) {
			switch (type) {
			case NL80211_IFTYPE_STATION:
				return hdr->addr2;
			case NL80211_IFTYPE_AP:
			case NL80211_IFTYPE_AP_VLAN:
				return hdr->addr1;
			default:
				break; /* fall through to the return */
			}
		}
	}
	return NULL;
}

/* ===========================================================================
 * Queue stop/wake
 * ======================================================================== */

static void __ieee80211_wake_queue(struct ieee80211_hw *hw, int queue,
				   enum queue_stop_reason reason,
				   bool refcounted, unsigned long *flags)
{
	struct ieee80211_local *local = hw_to_local(hw);

	(void)flags;
	if (WARN_ON(queue >= hw->queues))
		return;
	if (!test_bit(reason, &local->queue_stop_reasons[queue]))
		return;
	if (!refcounted) {
		local->q_stop_reasons[queue][reason] = 0;
	} else {
		local->q_stop_reasons[queue][reason]--;
		if (WARN_ON(local->q_stop_reasons[queue][reason] < 0))
			local->q_stop_reasons[queue][reason] = 0;
	}
	if (local->q_stop_reasons[queue][reason] == 0)
		__clear_bit(reason, &local->queue_stop_reasons[queue]);
	if (local->queue_stop_reasons[queue] != 0)
		/* someone still has this queue stopped */
		return;
	if (!skb_queue_empty(&local->pending[queue]))
		tasklet_schedule(&local->tx_pending_tasklet);
	/* the TXQs of the woken queues get scheduled again */
	tasklet_schedule(&local->wake_txqs_tasklet);
}

void ieee80211_wake_queue_by_reason(struct ieee80211_hw *hw, int queue,
				    enum queue_stop_reason reason,
				    bool refcounted)
{
	struct ieee80211_local *local = hw_to_local(hw);
	unsigned long flags;

	spin_lock_irqsave(&local->queue_stop_reason_lock, flags);
	__ieee80211_wake_queue(hw, queue, reason, refcounted, &flags);
	spin_unlock_irqrestore(&local->queue_stop_reason_lock, flags);
}

void ieee80211_wake_queue(struct ieee80211_hw *hw, int queue)
{
	ieee80211_wake_queue_by_reason(hw, queue,
				       IEEE80211_QUEUE_STOP_REASON_DRIVER,
				       false);
}
EXPORT_SYMBOL(ieee80211_wake_queue);

static void __ieee80211_stop_queue(struct ieee80211_hw *hw, int queue,
				   enum queue_stop_reason reason,
				   bool refcounted)
{
	struct ieee80211_local *local = hw_to_local(hw);

	if (WARN_ON(queue >= hw->queues))
		return;
	if (!refcounted)
		local->q_stop_reasons[queue][reason] = 1;
	else
		local->q_stop_reasons[queue][reason]++;
	set_bit(reason, &local->queue_stop_reasons[queue]);
}

void ieee80211_stop_queue_by_reason(struct ieee80211_hw *hw, int queue,
				    enum queue_stop_reason reason,
				    bool refcounted)
{
	struct ieee80211_local *local = hw_to_local(hw);
	unsigned long flags;

	spin_lock_irqsave(&local->queue_stop_reason_lock, flags);
	__ieee80211_stop_queue(hw, queue, reason, refcounted);
	spin_unlock_irqrestore(&local->queue_stop_reason_lock, flags);
}

void ieee80211_stop_queue(struct ieee80211_hw *hw, int queue)
{
	ieee80211_stop_queue_by_reason(hw, queue,
				       IEEE80211_QUEUE_STOP_REASON_DRIVER,
				       false);
}
EXPORT_SYMBOL(ieee80211_stop_queue);

void ieee80211_stop_queues_by_reason(struct ieee80211_hw *hw,
				     unsigned long queues,
				     enum queue_stop_reason reason,
				     bool refcounted)
{
	struct ieee80211_local *local = hw_to_local(hw);
	unsigned long flags;
	int i;

	spin_lock_irqsave(&local->queue_stop_reason_lock, flags);
	for_each_set_bit(i, &queues, hw->queues)
		__ieee80211_stop_queue(hw, i, reason, refcounted);
	spin_unlock_irqrestore(&local->queue_stop_reason_lock, flags);
}

void ieee80211_stop_queues(struct ieee80211_hw *hw)
{
	ieee80211_stop_queues_by_reason(hw, IEEE80211_MAX_QUEUE_MAP,
					IEEE80211_QUEUE_STOP_REASON_DRIVER,
					false);
}
EXPORT_SYMBOL(ieee80211_stop_queues);

int ieee80211_queue_stopped(struct ieee80211_hw *hw, int queue)
{
	struct ieee80211_local *local = hw_to_local(hw);
	unsigned long flags;
	int ret;

	if (WARN_ON(queue >= hw->queues))
		return true;
	spin_lock_irqsave(&local->queue_stop_reason_lock, flags);
	ret = test_bit(IEEE80211_QUEUE_STOP_REASON_DRIVER,
		       &local->queue_stop_reasons[queue]);
	spin_unlock_irqrestore(&local->queue_stop_reason_lock, flags);
	return ret;
}
EXPORT_SYMBOL(ieee80211_queue_stopped);

void ieee80211_wake_queues_by_reason(struct ieee80211_hw *hw,
				     unsigned long queues,
				     enum queue_stop_reason reason,
				     bool refcounted)
{
	struct ieee80211_local *local = hw_to_local(hw);
	unsigned long flags;
	int i;

	spin_lock_irqsave(&local->queue_stop_reason_lock, flags);
	for_each_set_bit(i, &queues, hw->queues)
		__ieee80211_wake_queue(hw, i, reason, refcounted, &flags);
	spin_unlock_irqrestore(&local->queue_stop_reason_lock, flags);
}

void ieee80211_wake_queues(struct ieee80211_hw *hw)
{
	ieee80211_wake_queues_by_reason(hw, IEEE80211_MAX_QUEUE_MAP,
					IEEE80211_QUEUE_STOP_REASON_DRIVER,
					false);
}
EXPORT_SYMBOL(ieee80211_wake_queues);

unsigned long ieee80211_get_vif_queues(struct ieee80211_local *local,
				       struct ieee80211_sub_if_data *sdata)
{
	unsigned long queues;

	if (sdata && ieee80211_hw_check(&local->hw, QUEUE_CONTROL)) {
		int ac;

		queues = 0;
		for (ac = 0; ac < IEEE80211_NUM_ACS; ac++)
			if (sdata->vif.hw_queue[ac] != IEEE80211_INVAL_HW_QUEUE)
				queues |= BIT(sdata->vif.hw_queue[ac]);
		if (sdata->vif.cab_queue != IEEE80211_INVAL_HW_QUEUE)
			queues |= BIT(sdata->vif.cab_queue);
	} else {
		/* all queues */
		queues = BIT(local->hw.queues) - 1;
	}
	return queues;
}

void ieee80211_stop_vif_queues(struct ieee80211_local *local,
			       struct ieee80211_sub_if_data *sdata,
			       enum queue_stop_reason reason)
{
	ieee80211_stop_queues_by_reason(&local->hw,
					ieee80211_get_vif_queues(local, sdata),
					reason, true);
}

void ieee80211_wake_vif_queues(struct ieee80211_local *local,
			       struct ieee80211_sub_if_data *sdata,
			       enum queue_stop_reason reason)
{
	ieee80211_wake_queues_by_reason(&local->hw,
					ieee80211_get_vif_queues(local, sdata),
					reason, true);
}

void ieee80211_flush_queues(struct ieee80211_local *local,
			    struct ieee80211_sub_if_data *sdata, bool drop)
{
	unsigned long queues = ieee80211_get_vif_queues(local, sdata);

	lockdep_assert_wiphy(local->hw.wiphy);
	if (!local->ops->flush)
		return;
	if (sdata && !(sdata->flags & IEEE80211_SDATA_IN_DRIVER))
		return;
	ieee80211_stop_queues_by_reason(&local->hw, queues,
					IEEE80211_QUEUE_STOP_REASON_FLUSH,
					false);
	if (drop) {
		struct sta_info *sta;

		/* Purge the queues, so the frames on them won't be sent
		 * during __ieee80211_wake_queue() */
		list_for_each_entry(sta, &local->sta_list, list) {
			if (sdata != sta->sdata)
				continue;
			ieee80211_txq_flush_sta(local, sta);
		}
	}
	drv_flush(local, sdata, (u32)queues, drop);
	ieee80211_wake_queues_by_reason(&local->hw, queues,
					IEEE80211_QUEUE_STOP_REASON_FLUSH,
					false);
}

/* ===========================================================================
 * Iterators and the work queue
 * ======================================================================== */

static bool n80211_iter_skip(struct ieee80211_sub_if_data *sdata,
			     u32 iter_flags, bool active_only)
{
	switch (sdata->vif.type) {
	case NL80211_IFTYPE_MONITOR:
		if (!(sdata->u.mntr.flags & MONITOR_FLAG_ACTIVE) &&
		    !ieee80211_hw_check(&sdata->local->hw, WANT_MONITOR_VIF))
			return true;
		break;
	case NL80211_IFTYPE_AP_VLAN:
		return true;
	default:
		break;
	}
	if (!(iter_flags & IEEE80211_IFACE_ITER_RESUME_ALL) && active_only &&
	    !(sdata->flags & IEEE80211_SDATA_IN_DRIVER))
		return true;
	if ((iter_flags & IEEE80211_IFACE_SKIP_SDATA_NOT_IN_DRIVER) &&
	    !(sdata->flags & IEEE80211_SDATA_IN_DRIVER))
		return true;
	return false;
}

static void __iterate_interfaces(struct ieee80211_local *local,
				 u32 iter_flags,
				 void (*iterator)(void *data, u8 *mac,
						  struct ieee80211_vif *vif),
				 void *data)
{
	struct ieee80211_sub_if_data *sdata;
	bool active_only = iter_flags & IEEE80211_IFACE_ITER_ACTIVE;

	list_for_each_entry_rcu(sdata, &local->interfaces, list,
				lockdep_is_held(&local->iflist_mtx) ||
				lockdep_is_held(&local->hw.wiphy->mtx)) {
		if (n80211_iter_skip(sdata, iter_flags, active_only))
			continue;
		if (ieee80211_sdata_running(sdata) || !active_only)
			iterator(data, sdata->vif.addr, &sdata->vif);
	}
	sdata = rcu_dereference_check(local->monitor_sdata,
				      lockdep_is_held(&local->iflist_mtx) ||
				      lockdep_is_held(&local->hw.wiphy->mtx));
	if (sdata && ieee80211_hw_check(&local->hw, WANT_MONITOR_VIF) &&
	    (iter_flags & IEEE80211_IFACE_ITER_RESUME_ALL ||
	     sdata->flags & IEEE80211_SDATA_IN_DRIVER))
		iterator(data, sdata->vif.addr, &sdata->vif);
}

void ieee80211_iterate_interfaces(struct ieee80211_hw *hw, u32 iter_flags,
				  void (*iterator)(void *data, u8 *mac,
						   struct ieee80211_vif *vif),
				  void *data)
{
	struct ieee80211_local *local = hw_to_local(hw);

	mutex_lock(&local->iflist_mtx);
	__iterate_interfaces(local, iter_flags, iterator, data);
	mutex_unlock(&local->iflist_mtx);
}
EXPORT_SYMBOL_GPL(ieee80211_iterate_interfaces);

void ieee80211_iterate_active_interfaces_atomic(struct ieee80211_hw *hw,
						u32 iter_flags,
						void (*iterator)(void *data,
								 u8 *mac,
								 struct ieee80211_vif *vif),
						void *data)
{
	struct ieee80211_local *local = hw_to_local(hw);

	rcu_read_lock();
	__iterate_interfaces(local, iter_flags | IEEE80211_IFACE_ITER_ACTIVE,
			     iterator, data);
	rcu_read_unlock();
}
EXPORT_SYMBOL_GPL(ieee80211_iterate_active_interfaces_atomic);

struct ieee80211_vif *__ieee80211_iterate_interfaces(struct ieee80211_hw *hw,
						     struct ieee80211_vif *prev,
						     u32 iter_flags)
{
	bool active_only = iter_flags & IEEE80211_IFACE_ITER_ACTIVE;
	struct ieee80211_sub_if_data *sdata = NULL, *monitor;
	struct ieee80211_local *local = hw_to_local(hw);

	lockdep_assert_wiphy(hw->wiphy);
	if (prev)
		sdata = vif_to_sdata(prev);
	monitor = rcu_dereference_check(local->monitor_sdata,
					 lockdep_is_held(&hw->wiphy->mtx));
	if (monitor && monitor == sdata)
		return NULL;
	sdata = list_prepare_entry(sdata, &local->interfaces, list);
	list_for_each_entry_continue(sdata, &local->interfaces, list) {
		if (n80211_iter_skip(sdata, iter_flags, active_only))
			continue;
		if (ieee80211_sdata_running(sdata) || !active_only)
			return &sdata->vif;
	}
	if (monitor && ieee80211_hw_check(&local->hw, WANT_MONITOR_VIF) &&
	    (iter_flags & IEEE80211_IFACE_ITER_RESUME_ALL ||
	     monitor->flags & IEEE80211_SDATA_IN_DRIVER))
		return &monitor->vif;
	return NULL;
}
EXPORT_SYMBOL_GPL(__ieee80211_iterate_interfaces);

void ieee80211_iterate_active_ifaces_internal(struct ieee80211_local *local,
					      void (*fn)(struct ieee80211_sub_if_data *))
{
	struct ieee80211_sub_if_data *sdata;

	lockdep_assert_wiphy(local->hw.wiphy);
	list_for_each_entry(sdata, &local->interfaces, list)
		if (ieee80211_sdata_running(sdata))
			fn(sdata);
}

static bool ieee80211_can_queue_work(struct ieee80211_local *local)
{
	if (local->quiescing || (local->suspended && !local->resuming)) {
		pr_warn("queueing ieee80211 work while going to suspend\n");
		return false;
	}
	return true;
}

void ieee80211_queue_work(struct ieee80211_hw *hw, struct work_struct *work)
{
	struct ieee80211_local *local = hw_to_local(hw);

	if (!ieee80211_can_queue_work(local))
		return;
	queue_work(local->workqueue, work);
}
EXPORT_SYMBOL(ieee80211_queue_work);

void ieee80211_queue_delayed_work(struct ieee80211_hw *hw,
				  struct delayed_work *dwork,
				  unsigned long delay)
{
	struct ieee80211_local *local = hw_to_local(hw);

	if (!ieee80211_can_queue_work(local))
		return;
	queue_delayed_work(local->workqueue, dwork, delay);
}
EXPORT_SYMBOL(ieee80211_queue_delayed_work);

/* ===========================================================================
 * WMM, idle, power
 * ======================================================================== */

void ieee80211_regulatory_limit_wmm_params(struct ieee80211_sub_if_data *s,
					   struct ieee80211_tx_queue_params *q,
					   int ac)
{
	struct ieee80211_chanctx_conf *chanctx_conf;
	const struct ieee80211_reg_rule *rrule;
	const struct ieee80211_wmm_ac *wmm_ac;
	u16 center_freq = 0;

	if (s->vif.type != NL80211_IFTYPE_AP &&
	    s->vif.type != NL80211_IFTYPE_STATION)
		return;
	rcu_read_lock();
	chanctx_conf = rcu_dereference(s->vif.bss_conf.chanctx_conf);
	if (chanctx_conf)
		center_freq = (u16)chanctx_conf->def.chan->center_freq;
	if (!center_freq) {
		rcu_read_unlock();
		return;
	}
	rrule = freq_reg_info(s->wdev.wiphy, MHZ_TO_KHZ(center_freq));
	if (IS_ERR_OR_NULL(rrule) || !rrule->has_wmm) {
		rcu_read_unlock();
		return;
	}
	if (s->vif.type == NL80211_IFTYPE_AP)
		wmm_ac = &rrule->wmm_rule.ap[ac];
	else
		wmm_ac = &rrule->wmm_rule.client[ac];
	q->cw_min = max_t(u16, q->cw_min, wmm_ac->cw_min);
	q->cw_max = max_t(u16, q->cw_max, wmm_ac->cw_max);
	q->aifs = max_t(u8, q->aifs, wmm_ac->aifsn);
	q->txop = min_t(u16, q->txop, wmm_ac->cot / 32);
	rcu_read_unlock();
}

void ieee80211_set_wmm_default(struct ieee80211_link_data *link,
			       bool bss_notify, bool enable_qos)
{
	struct ieee80211_sub_if_data *sdata = link->sdata;
	struct ieee80211_local *local = sdata->local;
	struct ieee80211_tx_queue_params qparam;
	struct ieee80211_chanctx_conf *chanctx_conf;
	int ac;
	bool use_11b;
	bool is_ocb; /* Use another EDCA parameters if dot11OCBActivated=true */
	int aCWmin, aCWmax;

	if (!local->ops->conf_tx)
		return;
	if (local->hw.queues < IEEE80211_NUM_ACS)
		return;
	memset(&qparam, 0, sizeof(qparam));
	rcu_read_lock();
	chanctx_conf = rcu_dereference(link->conf->chanctx_conf);
	use_11b = (chanctx_conf &&
		   chanctx_conf->def.chan->band == NL80211_BAND_2GHZ) &&
		  !link->operating_11g_mode;
	rcu_read_unlock();
	is_ocb = (sdata->vif.type == NL80211_IFTYPE_OCB);

	/* Set defaults according to 802.11-2007 Table 7-37 */
	aCWmax = 1023;
	if (use_11b)
		aCWmin = 31;
	else
		aCWmin = 15;

	/* Configure old 802.11b/g medium access rules. */
	qparam.cw_max = (u16)aCWmax;
	qparam.cw_min = (u16)aCWmin;
	qparam.txop = 0;
	qparam.aifs = 2;

	for (ac = 0; ac < IEEE80211_NUM_ACS; ac++) {
		/* Update if QoS is enabled. */
		if (enable_qos) {
			switch (ac) {
			case IEEE80211_AC_BK:
				qparam.cw_max = (u16)aCWmax;
				qparam.cw_min = (u16)aCWmin;
				qparam.txop = 0;
				qparam.aifs = is_ocb ? 9 : 7;
				break;
			/* never happens but let's not leave undefined */
			default:
			case IEEE80211_AC_BE:
				qparam.cw_max = (u16)aCWmax;
				qparam.cw_min = (u16)aCWmin;
				qparam.txop = 0;
				qparam.aifs = is_ocb ? 6 : 3;
				break;
			case IEEE80211_AC_VI:
				qparam.cw_max = (u16)aCWmin;
				qparam.cw_min = (u16)((aCWmin + 1) / 2 - 1);
				if (is_ocb)
					qparam.txop = 0;
				else if (use_11b)
					qparam.txop = 6016 / 32;
				else
					qparam.txop = 3008 / 32;
				qparam.aifs = is_ocb ? 3 : 2;
				break;
			case IEEE80211_AC_VO:
				qparam.cw_max = (u16)((aCWmin + 1) / 2 - 1);
				qparam.cw_min = (u16)((aCWmin + 1) / 4 - 1);
				if (is_ocb)
					qparam.txop = 0;
				else if (use_11b)
					qparam.txop = 3264 / 32;
				else
					qparam.txop = 1504 / 32;
				qparam.aifs = 2;
				break;
			}
		}
		ieee80211_regulatory_limit_wmm_params(sdata, &qparam, ac);
		qparam.uapsd = false;
		link->tx_conf[ac] = qparam;
		drv_conf_tx(local, link, (u16)ac, &qparam);
	}
	if (sdata->vif.type != NL80211_IFTYPE_MONITOR &&
	    sdata->vif.type != NL80211_IFTYPE_P2P_DEVICE &&
	    sdata->vif.type != NL80211_IFTYPE_NAN) {
		link->conf->qos = enable_qos;
		if (bss_notify)
			ieee80211_link_info_change_notify(sdata, link,
							  BSS_CHANGED_QOS);
	}
}

/* ---- Idle: IEEE80211_CONF_IDLE for every driver ----
 *
 * The radio is idle while nothing needs it: no channel context exists
 * (a connection, a beaconing AP, a virtual monitor), no monitor interface
 * is up, no software remain-on-channel and no software scan runs.  A
 * hardware scan or a remain-on-channel the driver does itself leaves the
 * flag alone; such a driver wakes the radio on its own for the time it
 * needs it.  The flag starts set at registration (main.c); the driver
 * sees it first with the configuration of its first interface
 * (ieee80211_hw_conf_init) and afterwards on every change, always before
 * a channel context is added and after the last one went away. */

static u32 n80211_idle_off_flag(struct ieee80211_local *local)
{
	if (!(local->hw.conf.flags & IEEE80211_CONF_IDLE))
		return 0;
	local->hw.conf.flags &= ~IEEE80211_CONF_IDLE;
	return IEEE80211_CONF_CHANGE_IDLE;
}

static u32 n80211_idle_on_flag(struct ieee80211_local *local)
{
	if (local->hw.conf.flags & IEEE80211_CONF_IDLE)
		return 0;
	/* what is still queued goes out before the radio sleeps */
	ieee80211_flush_queues(local, NULL, false);
	local->hw.conf.flags |= IEEE80211_CONF_IDLE;
	return IEEE80211_CONF_CHANGE_IDLE;
}

static u32 n80211_recalc_idle_flag(struct ieee80211_local *local,
				   bool force_active)
{
	bool working, scanning, active;

	lockdep_assert_wiphy(local->hw.wiphy);
	active = force_active || !list_empty(&local->chanctx_list) ||
		 local->monitors;
	/* only a remain-on-channel net80211 runs (software) needs us */
	working = !local->ops->remain_on_channel &&
		  !list_empty(&local->roc_list);
	scanning = test_bit(SCAN_SW_SCANNING, &local->scanning) ||
		   test_bit(SCAN_ONCHANNEL_SCANNING, &local->scanning);
	if (working || scanning || active)
		return n80211_idle_off_flag(local);
	return n80211_idle_on_flag(local);
}

u32 ieee80211_idle_off(struct ieee80211_local *local)
{
	return n80211_recalc_idle_flag(local, true);
}

void ieee80211_recalc_idle(struct ieee80211_local *local)
{
	u32 change = n80211_recalc_idle_flag(local, false);

	if (change)
		ieee80211_hw_config(local, change);
}

void ieee80211_recalc_txpower(struct ieee80211_link_data *link,
			      bool update_bss)
{
	struct ieee80211_sub_if_data *sdata = link->sdata;
	struct ieee80211_chanctx_conf *chanctx_conf;
	int power;

	rcu_read_lock();
	chanctx_conf = rcu_dereference(link->conf->chanctx_conf);
	if (!chanctx_conf) {
		rcu_read_unlock();
		return;
	}
	power = ieee80211_chandef_max_power(&chanctx_conf->def);
	rcu_read_unlock();
	if (link->user_power_level != IEEE80211_UNSET_POWER_LEVEL)
		power = min(power, link->user_power_level);
	if (link->ap_power_level != IEEE80211_UNSET_POWER_LEVEL)
		power = min(power, link->ap_power_level);
	if (power != link->conf->txpower) {
		link->conf->txpower = power;
		update_bss = true;
	}
	if (update_bss && sdata->vif.type != NL80211_IFTYPE_MONITOR &&
	    (sdata->flags & IEEE80211_SDATA_IN_DRIVER))
		ieee80211_link_info_change_notify(sdata, link,
						  BSS_CHANGED_TXPOWER);
}

/* ===========================================================================
 * Durations and frames drivers ask for
 * ======================================================================== */

int ieee80211_frame_duration(enum nl80211_band band, size_t len, int rate,
			     int erp, int short_preamble)
{
	int dur;

	/* calculate duration (in microseconds, rounded up to next higher
	 * integer if it includes a fractional microsecond) to send frame of
	 * len bytes (does not include FCS) at the given rate. Duration will
	 * also include SIFS.
	 *
	 * rate is in 100 kbps, so divident is multiplied by 10 in the
	 * DIV_ROUND_UP() operations. */
	if (band == NL80211_BAND_5GHZ || band == NL80211_BAND_6GHZ || erp) {
		/* OFDM:
		 * N_DBPS = DATARATE x 4
		 * N_SYM = Ceiling((16+8xLENGTH+6) / N_DBPS)
		 *	(16 = SIGNAL time, 6 = tail bits)
		 * TXTIME = T_PREAMBLE + T_SIGNAL + T_SYM x N_SYM + Signal Ext
		 *
		 * T_SYM = 4 usec
		 * 802.11a - 18.5.2: aSIFSTime = 16 usec
		 * 802.11g - 19.8.4: aSIFSTime = 10 usec +
		 *	signal ext = 6 usec */
		dur = 16; /* SIFS + signal ext */
		dur += 16; /* IEEE 802.11-2012 18.3.2.4: T_PREAMBLE = 16 usec */
		dur += 4; /* IEEE 802.11-2012 18.3.2.4: T_SIGNAL = 4 usec */
		/* rates should already consider the channel bandwidth, don't
		 * apply divisor again. */
		dur += 4 * DIV_ROUND_UP((16 + 8 * (len + 4) + 6) * 10,
					4 * rate); /* T_SYM x N_SYM */
	} else {
		/* 802.11b or 802.11g with 802.11b compatibility:
		 * 18.3.4: TXTIME = PreambleLength + PLCPHeaderTime +
		 * Ceiling(((LENGTH+PBCC)x8)/DATARATE). PBCC=0.
		 *
		 * 802.11 (DS): 15.3.3, 802.11b: 18.3.4
		 * aSIFSTime = 10 usec
		 * aPreambleLength = 144 usec or 72 usec with short preamble
		 * aPLCPHeaderLength = 48 usec or 24 usec with short preamble */
		dur = 10; /* aSIFSTime = 10 usec */
		dur += short_preamble ? (72 + 24) : (144 + 48);
		dur += DIV_ROUND_UP(8 * (len + 4) * 10, rate);
	}
	return dur;
}

__le16 ieee80211_generic_frame_duration(struct ieee80211_hw *hw,
					struct ieee80211_vif *vif,
					enum nl80211_band band,
					size_t frame_len,
					struct ieee80211_rate *rate)
{
	struct ieee80211_sub_if_data *sdata;
	u16 dur;
	int erp;
	bool short_preamble = false;

	(void)hw;
	erp = 0;
	if (vif) {
		sdata = vif_to_sdata(vif);
		short_preamble = sdata->vif.bss_conf.use_short_preamble;
		if (sdata->deflink.operating_11g_mode)
			erp = rate->flags & IEEE80211_RATE_ERP_G;
	}
	dur = (u16)ieee80211_frame_duration(band, frame_len, rate->bitrate,
					    erp, short_preamble);
	return cpu_to_le16(dur);
}
EXPORT_SYMBOL(ieee80211_generic_frame_duration);

static __le16 n80211_rts_cts_dur(struct ieee80211_hw *hw,
				 struct ieee80211_vif *vif, size_t frame_len,
				 const struct ieee80211_tx_info *frame_txctl,
				 bool rts)
{
	struct ieee80211_local *local = hw_to_local(hw);
	struct ieee80211_rate *rate;
	struct ieee80211_sub_if_data *sdata;
	bool short_preamble;
	int erp, bitrate;
	u16 dur;
	struct ieee80211_supported_band *sband;

	sband = local->hw.wiphy->bands[frame_txctl->band];
	if (!sband)
		return 0;
	short_preamble = false;
	rate = &sband->bitrates[frame_txctl->control.rts_cts_rate_idx < 0 ?
				0 : frame_txctl->control.rts_cts_rate_idx %
					    sband->n_bitrates];
	erp = 0;
	if (vif) {
		sdata = vif_to_sdata(vif);
		short_preamble = sdata->vif.bss_conf.use_short_preamble;
		if (sdata->deflink.operating_11g_mode)
			erp = rate->flags & IEEE80211_RATE_ERP_G;
	}
	bitrate = rate->bitrate;
	/* CTS duration */
	dur = rts ? (u16)ieee80211_frame_duration(sband->band, 10, bitrate,
						  erp, short_preamble) : 0;
	/* Data frame duration */
	dur += (u16)ieee80211_frame_duration(sband->band, frame_len, bitrate,
					     erp, short_preamble);
	/* ACK duration */
	if (!(frame_txctl->flags & IEEE80211_TX_CTL_NO_ACK))
		dur += (u16)ieee80211_frame_duration(sband->band, 10, bitrate,
						     erp, short_preamble);
	return cpu_to_le16(dur);
}

__le16 ieee80211_rts_duration(struct ieee80211_hw *hw,
			      struct ieee80211_vif *vif, size_t frame_len,
			      const struct ieee80211_tx_info *frame_txctl)
{
	return n80211_rts_cts_dur(hw, vif, frame_len, frame_txctl, true);
}
EXPORT_SYMBOL(ieee80211_rts_duration);

__le16 ieee80211_ctstoself_duration(struct ieee80211_hw *hw,
				    struct ieee80211_vif *vif,
				    size_t frame_len,
				    const struct ieee80211_tx_info *frame_txctl)
{
	return n80211_rts_cts_dur(hw, vif, frame_len, frame_txctl, false);
}
EXPORT_SYMBOL(ieee80211_ctstoself_duration);

void ieee80211_rts_get(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
		       const void *frame, size_t frame_len,
		       const struct ieee80211_tx_info *frame_txctl,
		       struct ieee80211_rts *rts)
{
	const struct ieee80211_hdr *hdr = frame;

	rts->frame_control = cpu_to_le16(IEEE80211_FTYPE_CTL |
					 IEEE80211_STYPE_RTS);
	rts->duration = ieee80211_rts_duration(hw, vif, frame_len, frame_txctl);
	memcpy(rts->ra, hdr->addr1, sizeof(rts->ra));
	memcpy(rts->ta, hdr->addr2, sizeof(rts->ta));
}
EXPORT_SYMBOL(ieee80211_rts_get);

void ieee80211_ctstoself_get(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
			     const void *frame, size_t frame_len,
			     const struct ieee80211_tx_info *frame_txctl,
			     struct ieee80211_cts *cts)
{
	const struct ieee80211_hdr *hdr = frame;

	cts->frame_control = cpu_to_le16(IEEE80211_FTYPE_CTL |
					 IEEE80211_STYPE_CTS);
	cts->duration = ieee80211_ctstoself_duration(hw, vif, frame_len,
						     frame_txctl);
	memcpy(cts->ra, hdr->addr1, sizeof(cts->ra));
}
EXPORT_SYMBOL(ieee80211_ctstoself_get);

struct sk_buff *ieee80211_nullfunc_get(struct ieee80211_hw *hw,
				       struct ieee80211_vif *vif,
				       int link_id, bool qos_ok)
{
	struct ieee80211_hdr_3addr *nullfunc;
	struct ieee80211_sub_if_data *sdata;
	struct ieee80211_local *local;
	sk_buff_t *skb;
	bool qos = false;

	(void)hw;
	(void)link_id;
	if (WARN_ON(vif->type != NL80211_IFTYPE_STATION))
		return NULL;
	sdata = vif_to_sdata(vif);
	local = sdata->local;
	if (qos_ok) {
		struct sta_info *sta;

		rcu_read_lock();
		sta = sta_info_get(sdata, sdata->deflink.mgd.bssid);
		qos = sta && sta->sta.wme;
		rcu_read_unlock();
	}
	skb = dev_alloc_skb(local->hw.extra_tx_headroom +
			    sizeof(*nullfunc) + 2);
	if (!skb)
		return NULL;
	skb_reserve(skb, local->hw.extra_tx_headroom);
	nullfunc = skb_put(skb, sizeof(*nullfunc));
	nullfunc->frame_control = cpu_to_le16(IEEE80211_FTYPE_DATA |
					      IEEE80211_STYPE_NULLFUNC |
					      IEEE80211_FCTL_TODS);
	if (qos) {
		__le16 qoshdr = cpu_to_le16(7);

		BUILD_BUG_ON((IEEE80211_STYPE_QOS_NULLFUNC |
			      IEEE80211_STYPE_NULLFUNC) !=
			     IEEE80211_STYPE_QOS_NULLFUNC);
		nullfunc->frame_control |=
			cpu_to_le16(IEEE80211_STYPE_QOS_NULLFUNC);
		skb->priority = 7;
		skb_set_queue_mapping(skb, IEEE80211_AC_VO);
		skb_put_data(skb, &qoshdr, sizeof(qoshdr));
	}
	nullfunc->duration_id = 0;
	nullfunc->seq_ctrl = 0;
	memcpy(nullfunc->addr1, sdata->deflink.mgd.bssid, ETH_ALEN);
	memcpy(nullfunc->addr2, vif->addr, ETH_ALEN);
	memcpy(nullfunc->addr3, sdata->deflink.mgd.bssid, ETH_ALEN);
	return skb;
}
EXPORT_SYMBOL(ieee80211_nullfunc_get);

struct sk_buff *ieee80211_pspoll_get(struct ieee80211_hw *hw,
				     struct ieee80211_vif *vif)
{
	struct ieee80211_sub_if_data *sdata;
	struct ieee80211_pspoll *pspoll;
	struct ieee80211_local *local;
	sk_buff_t *skb;

	(void)hw;
	if (WARN_ON(vif->type != NL80211_IFTYPE_STATION))
		return NULL;
	sdata = vif_to_sdata(vif);
	local = sdata->local;
	skb = dev_alloc_skb(local->hw.extra_tx_headroom + sizeof(*pspoll));
	if (!skb)
		return NULL;
	skb_reserve(skb, local->hw.extra_tx_headroom);
	pspoll = skb_put_zero(skb, sizeof(*pspoll));
	pspoll->frame_control = cpu_to_le16(IEEE80211_FTYPE_CTL |
					    IEEE80211_STYPE_PSPOLL);
	pspoll->aid = cpu_to_le16(sdata->vif.cfg.aid);
	/* aid in PS-Poll has its two MSBs each set to 1 */
	pspoll->aid |= cpu_to_le16(1 << 15 | 1 << 14);
	memcpy(pspoll->bssid, sdata->deflink.mgd.bssid, ETH_ALEN);
	memcpy(pspoll->ta, vif->addr, ETH_ALEN);
	return skb;
}
EXPORT_SYMBOL(ieee80211_pspoll_get);

struct sk_buff *ieee80211_probereq_get(struct ieee80211_hw *hw,
				       const u8 *src_addr,
				       const u8 *ssid, size_t ssid_len,
				       size_t tailroom)
{
	struct ieee80211_local *local = hw_to_local(hw);
	struct ieee80211_hdr_3addr *hdr;
	sk_buff_t *skb;
	size_t ie_ssid_len;
	u8 *pos;

	if (ssid_len > IEEE80211_MAX_SSID_LEN)
		return NULL;
	ie_ssid_len = 2 + ssid_len;
	skb = dev_alloc_skb(local->hw.extra_tx_headroom + sizeof(*hdr) +
			    ie_ssid_len + tailroom);
	if (!skb)
		return NULL;
	skb_reserve(skb, local->hw.extra_tx_headroom);
	hdr = skb_put_zero(skb, sizeof(*hdr));
	hdr->frame_control = cpu_to_le16(IEEE80211_FTYPE_MGMT |
					 IEEE80211_STYPE_PROBE_REQ);
	eth_broadcast_addr(hdr->addr1);
	memcpy(hdr->addr2, src_addr, ETH_ALEN);
	eth_broadcast_addr(hdr->addr3);
	pos = skb_put(skb, ie_ssid_len);
	*pos++ = WLAN_EID_SSID;
	*pos++ = (u8)ssid_len;
	if (ssid_len)
		memcpy(pos, ssid, ssid_len);
	return skb;
}
EXPORT_SYMBOL(ieee80211_probereq_get);

/* ===========================================================================
 * Frames of the MLME
 * ======================================================================== */

u8 *ieee80211_add_srates_ie(struct ieee80211_sub_if_data *sdata, u8 *pos,
			    u8 *end, bool need_basic,
			    enum nl80211_band band, u32 basic_rates)
{
	struct ieee80211_supported_band *sband;
	int i, rates;

	sband = sdata->local->hw.wiphy->bands[band];
	if (!sband)
		return pos;
	rates = min_t(int, sband->n_bitrates, 8);
	if (end - pos < 2 + rates)
		return pos;
	*pos++ = WLAN_EID_SUPP_RATES;
	*pos++ = (u8)rates;
	for (i = 0; i < rates; i++) {
		u8 basic = 0;

		if (need_basic && basic_rates & BIT(i))
			basic = 0x80;
		*pos++ = basic | (u8)DIV_ROUND_UP(sband->bitrates[i].bitrate, 5);
	}
	return pos;
}

u8 *ieee80211_add_ext_srates_ie(struct ieee80211_sub_if_data *sdata, u8 *pos,
				u8 *end, bool need_basic,
				enum nl80211_band band, u32 basic_rates)
{
	struct ieee80211_supported_band *sband;
	int i, exrates;

	sband = sdata->local->hw.wiphy->bands[band];
	if (!sband)
		return pos;
	exrates = sband->n_bitrates - 8;
	if (exrates <= 0)
		return pos;
	if (end - pos < 2 + exrates)
		return pos;
	*pos++ = WLAN_EID_EXT_SUPP_RATES;
	*pos++ = (u8)exrates;
	for (i = 8; i < sband->n_bitrates; i++) {
		u8 basic = 0;

		if (need_basic && basic_rates & BIT(i))
			basic = 0x80;
		*pos++ = basic | (u8)DIV_ROUND_UP(sband->bitrates[i].bitrate, 5);
	}
	return pos;
}

u8 *ieee80211_add_wmm_info_ie(u8 *buf, u8 qosinfo)
{
	*buf++ = WLAN_EID_VENDOR_SPECIFIC;
	*buf++ = 7; /* len */
	*buf++ = 0x00; /* Microsoft OUI 00:50:F2 */
	*buf++ = 0x50;
	*buf++ = 0xf2;
	*buf++ = 2; /* WME */
	*buf++ = 0; /* WME info */
	*buf++ = 1; /* WME ver */
	*buf++ = qosinfo; /* U-APSD no in use */
	return buf;
}

void ieee80211_send_auth(struct ieee80211_sub_if_data *sdata, u16 transaction,
			 u16 auth_alg, u16 status, const u8 *extra,
			 size_t extra_len, const u8 *da, const u8 *bssid,
			 const u8 *key, u8 key_len, u8 key_idx, u32 tx_flags)
{
	struct ieee80211_local *local = sdata->local;
	struct ieee80211_mgmt *mgmt;
	sk_buff_t *skb;

	(void)key;
	(void)key_len;
	(void)key_idx;
	if (extra_len > 2048)
		return;
	skb = dev_alloc_skb(local->hw.extra_tx_headroom +
			    IEEE80211_WEP_IV_LEN + 24 + 6 + extra_len +
			    IEEE80211_WEP_ICV_LEN);
	if (!skb)
		return;
	skb_reserve(skb, local->hw.extra_tx_headroom + IEEE80211_WEP_IV_LEN);
	mgmt = skb_put_zero(skb, 24 + 6);
	mgmt->frame_control = cpu_to_le16(IEEE80211_FTYPE_MGMT |
					  IEEE80211_STYPE_AUTH);
	memcpy(mgmt->da, da, ETH_ALEN);
	memcpy(mgmt->sa, sdata->vif.addr, ETH_ALEN);
	memcpy(mgmt->bssid, bssid, ETH_ALEN);
	mgmt->u.auth.auth_alg = cpu_to_le16(auth_alg);
	mgmt->u.auth.auth_transaction = cpu_to_le16(transaction);
	mgmt->u.auth.status_code = cpu_to_le16(status);
	if (extra)
		skb_put_data(skb, extra, extra_len);
	/* shared-key (WEP) authentication frame 3 stays unprotected
	 * (open/SAE/FILS are what the supplicant uses) */
	IEEE80211_SKB_CB(skb)->flags |= IEEE80211_TX_INTFL_DONT_ENCRYPT |
					tx_flags;
	ieee80211_tx_skb(sdata, skb);
}

void ieee80211_send_deauth_disassoc(struct ieee80211_sub_if_data *sdata,
				    const u8 *da, const u8 *bssid, u16 stype,
				    u16 reason, bool send_frame, u8 *frame_buf)
{
	struct ieee80211_local *local = sdata->local;
	sk_buff_t *skb;
	struct ieee80211_mgmt *mgmt = (void *)frame_buf;

	/* build frame */
	mgmt->frame_control = cpu_to_le16(IEEE80211_FTYPE_MGMT | stype);
	mgmt->duration = 0; /* initialize only */
	mgmt->seq_ctrl = 0; /* initialize only */
	memcpy(mgmt->da, da, ETH_ALEN);
	memcpy(mgmt->sa, sdata->vif.addr, ETH_ALEN);
	memcpy(mgmt->bssid, bssid, ETH_ALEN);
	/* u.deauth.reason_code == u.disassoc.reason_code */
	mgmt->u.deauth.reason_code = cpu_to_le16(reason);

	if (send_frame) {
		skb = dev_alloc_skb(local->hw.extra_tx_headroom +
				    IEEE80211_DEAUTH_FRAME_LEN + 32);
		if (!skb)
			return;
		skb_reserve(skb, local->hw.extra_tx_headroom);
		/* copy in frame */
		skb_put_data(skb, mgmt, IEEE80211_DEAUTH_FRAME_LEN);
		if (sdata->vif.type != NL80211_IFTYPE_STATION ||
		    !(sdata->u.mgd.flags & IEEE80211_STA_MFP_ENABLED))
			IEEE80211_SKB_CB(skb)->flags |=
				IEEE80211_TX_INTFL_DONT_ENCRYPT;
		ieee80211_tx_skb(sdata, skb);
	}
}

void ieee80211_send_nullfunc(struct ieee80211_local *local,
			     struct ieee80211_sub_if_data *sdata,
			     bool powersave)
{
	sk_buff_t *skb;
	struct ieee80211_hdr_3addr *nullfunc;

	skb = ieee80211_nullfunc_get(&local->hw, &sdata->vif, -1, true);
	if (!skb)
		return;
	nullfunc = (struct ieee80211_hdr_3addr *)skb->data;
	if (powersave)
		nullfunc->frame_control |= cpu_to_le16(IEEE80211_FCTL_PM);
	IEEE80211_SKB_CB(skb)->flags |= IEEE80211_TX_INTFL_DONT_ENCRYPT |
					IEEE80211_TX_CTL_REQ_TX_STATUS;
	ieee80211_tx_skb_tid(sdata, skb, 7, -1);
}

/* The elements of a probe request for one band (and the common part). */
/* A (Extended) Supported Rates element of the band's rates not in
 * `masked' (the first eight, or the rest); NULL when it does not fit. */
static u8 *n80211_preq_rates(u8 *pos, u8 *end,
			     const struct ieee80211_supported_band *sband,
			     u32 masked, u8 eid)
{
	int i, rates = 0, skip;

	for (i = 0; i < sband->n_bitrates; i++)
		if (!(masked & BIT(i)))
			rates++;
	if (eid == WLAN_EID_SUPP_RATES) {
		rates = min(rates, 8);
		skip = 0;
	} else {
		skip = 8;
		if (rates <= skip)
			return pos;
		rates -= skip;
	}
	if (end - pos < rates + 2)
		return NULL;
	*pos++ = eid;
	*pos++ = (u8)rates;
	for (i = 0; i < sband->n_bitrates && rates; i++) {
		if (masked & BIT(i))
			continue;
		if (skip > 0) {
			skip--;
			continue;
		}
		*pos++ = (u8)DIV_ROUND_UP(sband->bitrates[i].bitrate, 5);
		rates--;
	}
	return pos;
}

/* The user's elements that go before the ones the stack adds next (in
 * the element order of the standard); NULL when they do not fit. */
static u8 *n80211_preq_user_ies(u8 *pos, u8 *end, const u8 *ie,
				size_t ie_len, const u8 *ids, int n_ids,
				size_t *offset)
{
	size_t noffset;

	if (!ie || !ie_len)
		return pos;
	noffset = ieee80211_ie_split(ie, ie_len, ids, n_ids, *offset);
	if ((size_t)(end - pos) < noffset - *offset)
		return NULL;
	memcpy(pos, ie + *offset, noffset - *offset);
	pos += noffset - *offset;
	*offset = noffset;
	return pos;
}

/* The elements of one band: rates, DS parameters, HT/VHT/HE/EHT
 * capabilities with the user's elements at their places. */
static u8 *n80211_preq_ies_band(struct ieee80211_sub_if_data *sdata, u8 *pos,
				u8 *end, const u8 *ie, size_t ie_len,
				size_t *offset, enum nl80211_band band,
				u32 rate_mask,
				struct cfg80211_chan_def *chandef, u32 flags)
{
	static const u8 before_extrates[] = {
		WLAN_EID_SSID, WLAN_EID_SUPP_RATES, WLAN_EID_REQUEST,
	};
	static const u8 before_ht[] = {
		/* (the ones split off already or generated here need no
		 * listing) */
		WLAN_EID_DS_PARAMS, WLAN_EID_SUPPORTED_REGULATORY_CLASSES,
	};
	static const u8 before_vht[] = {
		WLAN_EID_BSS_COEX_2040, WLAN_EID_EXT_CAPABILITY,
		WLAN_EID_SSID_LIST, WLAN_EID_CHANNEL_USAGE,
		WLAN_EID_INTERWORKING, WLAN_EID_MESH_ID,
	};
	static const u8 before_he[] = {
		WLAN_EID_EXTENSION, WLAN_EID_EXT_FILS_REQ_PARAMS,
		WLAN_EID_AP_CSN,
	};
	struct ieee80211_local *local = sdata->local;
	struct ieee80211_supported_band *sband = local->hw.wiphy->bands[band];
	const struct ieee80211_sband_iftype_data *iftd;
	const struct ieee80211_sta_he_cap *he;
	const struct ieee80211_sta_eht_cap *eht;
	bool have_80mhz = false;
	int i;

	*offset = 0;
	if (WARN_ON_ONCE(!sband))
		return pos;
	pos = n80211_preq_rates(pos, end, sband, ~rate_mask, WLAN_EID_SUPP_RATES);
	if (pos)
		pos = n80211_preq_user_ies(pos, end, ie, ie_len, before_extrates,
					   ARRAY_SIZE(before_extrates), offset);
	if (pos)
		pos = n80211_preq_rates(pos, end, sband, ~rate_mask,
					WLAN_EID_EXT_SUPP_RATES);
	if (!pos)
		return NULL;
	if (chandef && chandef->chan && band == NL80211_BAND_2GHZ) {
		if (end - pos < 3)
			return NULL;
		*pos++ = WLAN_EID_DS_PARAMS;
		*pos++ = 1;
		*pos++ = (u8)ieee80211_frequency_to_channel(chandef->chan->center_freq);
	}
	if (flags & IEEE80211_PROBE_FLAG_MIN_CONTENT)
		return pos;
	pos = n80211_preq_user_ies(pos, end, ie, ie_len, before_ht,
				   ARRAY_SIZE(before_ht), offset);
	if (!pos)
		return NULL;
	if (sband->ht_cap.ht_supported) {
		if (end - pos < 2 + (int)sizeof(struct ieee80211_ht_cap))
			return NULL;
		pos = ieee80211_ie_build_ht_cap(pos, &sband->ht_cap,
						sband->ht_cap.cap);
	}
	pos = n80211_preq_user_ies(pos, end, ie, ie_len, before_vht,
				   ARRAY_SIZE(before_vht), offset);
	if (!pos)
		return NULL;
	/* VHT when a channel of the band allows 80 MHz */
	for (i = 0; i < sband->n_channels; i++) {
		if (sband->channels[i].flags & (IEEE80211_CHAN_DISABLED |
						IEEE80211_CHAN_NO_80MHZ))
			continue;
		have_80mhz = true;
		break;
	}
	if (sband->vht_cap.vht_supported && have_80mhz) {
		if (end - pos < 2 + (int)sizeof(struct ieee80211_vht_cap))
			return NULL;
		pos = ieee80211_ie_build_vht_cap(pos, &sband->vht_cap,
						 sband->vht_cap.cap);
	}
	pos = n80211_preq_user_ies(pos, end, ie, ie_len, before_he,
				   ARRAY_SIZE(before_he), offset);
	if (!pos)
		return NULL;
	he = ieee80211_get_he_iftype_cap_vif(sband, &sdata->vif);
	if (he && he->has_he &&
	    cfg80211_any_usable_channels(local->hw.wiphy, BIT(band),
					 IEEE80211_CHAN_NO_HE))
		pos = ieee80211_ie_build_he_cap(pos, he, end,
						IEEE80211_STA_RX_BW_320);
	eht = ieee80211_get_eht_iftype_cap_vif(sband, &sdata->vif);
	if (eht && eht->has_eht && he && he->has_he &&
	    cfg80211_any_usable_channels(local->hw.wiphy, BIT(band),
					 IEEE80211_CHAN_NO_HE |
					 IEEE80211_CHAN_NO_EHT))
		pos = ieee80211_ie_build_eht_cap(pos, he, eht, end);
	/* the HE 6 GHz band capabilities of a device with usable 6 GHz
	 * channels (spatial multiplexing power save off), in every band's
	 * part */
	if (cfg80211_any_usable_channels(local->hw.wiphy, BIT(NL80211_BAND_6GHZ),
					 IEEE80211_CHAN_NO_HE) &&
	    (iftd = ieee80211_get_sband_iftype_data(local->hw.wiphy->bands[NL80211_BAND_6GHZ],
						    ieee80211_vif_type_p2p(&sdata->vif))) &&
	    iftd->he_6ghz_capa.capa) {
		u16 capa = le16_to_cpu(iftd->he_6ghz_capa.capa);

		if (end - pos < 5)
			return NULL;
		capa &= ~IEEE80211_HE_6GHZ_CAP_SM_PS;
		capa |= u16_encode_bits(WLAN_HT_CAP_SM_PS_DISABLED,
					IEEE80211_HE_6GHZ_CAP_SM_PS);
		pos = ieee80211_ie_build_he_6ghz_cap(pos, capa);
	}
	return pos;
}

int ieee80211_build_preq_ies(struct ieee80211_sub_if_data *sdata, u8 *buffer,
			     size_t buffer_len,
			     struct ieee80211_scan_ies *ie_desc,
			     const u8 *ie, size_t ie_len, u8 bands_used,
			     u32 *rate_masks, struct cfg80211_chan_def *chandef,
			     u32 flags)
{
	u8 *pos = buffer, *end = buffer + buffer_len;
	size_t custom_ie_offset = 0;
	int i;

	memset(ie_desc, 0, sizeof(*ie_desc));
	for (i = 0; i < NUM_NL80211_BANDS; i++) {
		if (!(bands_used & BIT(i)))
			continue;
		ie_desc->ies[i] = pos;
		pos = n80211_preq_ies_band(sdata, pos, end, ie, ie_len,
					   &custom_ie_offset, i, rate_masks[i],
					   chandef, flags);
		if (!pos)
			return -ENOBUFS;
		ie_desc->len[i] = (size_t)(pos - ie_desc->ies[i]);
	}
	/* the rest of the user's elements: common to all bands */
	ie_desc->common_ies = pos;
	if (ie && ie_len) {
		if ((size_t)(end - pos) < ie_len - custom_ie_offset)
			return -ENOBUFS;
		memcpy(pos, ie + custom_ie_offset, ie_len - custom_ie_offset);
		pos += ie_len - custom_ie_offset;
		ie_desc->common_ie_len = ie_len - custom_ie_offset;
	}
	return (int)(pos - buffer);
}

sk_buff_t *ieee80211_build_probe_req(struct ieee80211_sub_if_data *sdata,
				     const u8 *src, const u8 *dst,
				     u32 ratemask, struct ieee80211_channel *chan,
				     const u8 *ssid, size_t ssid_len,
				     const u8 *ie, size_t ie_len, u32 flags)
{
	struct ieee80211_local *local = sdata->local;
	struct cfg80211_chan_def chandef;
	sk_buff_t *skb;
	struct ieee80211_mgmt *mgmt;
	int ies_len;
	u32 rate_masks[NUM_NL80211_BANDS] = {};
	struct ieee80211_scan_ies dummy_ie_desc;

	/* Do not send DS Channel parameter for directed probe requests
	 * in order to maximize the chance that we get a response.  Some
	 * badly-behaved APs don't respond when this parameter is included. */
	chandef.width = sdata->vif.bss_conf.chanreq.oper.width;
	if (flags & IEEE80211_PROBE_FLAG_DIRECTED)
		chandef.chan = NULL;
	else
		chandef.chan = chan;
	rate_masks[chan->band] = ratemask;

	skb = ieee80211_probereq_get(&local->hw, src, ssid, ssid_len,
				     local->scan_ies_len + ie_len + 512);
	if (!skb)
		return NULL;
	ies_len = ieee80211_build_preq_ies(sdata, skb_tail_pointer(skb),
					   skb_tailroom(skb), &dummy_ie_desc,
					   ie, ie_len, (u8)BIT(chan->band),
					   rate_masks, &chandef, flags);
	if (ies_len < 0) {
		kfree_skb(skb);
		return NULL;
	}
	skb_put(skb, (unsigned int)ies_len);
	if (dst) {
		mgmt = (struct ieee80211_mgmt *)skb->data;
		memcpy(mgmt->da, dst, ETH_ALEN);
		memcpy(mgmt->bssid, dst, ETH_ALEN);
	}
	IEEE80211_SKB_CB(skb)->flags |= IEEE80211_TX_INTFL_DONT_ENCRYPT;
	return skb;
}

/* ===========================================================================
 * Odds drivers call
 * ======================================================================== */

int ieee80211_ave_rssi_internal(struct ieee80211_sub_if_data *sdata)
{
	if (WARN_ON_ONCE(sdata->vif.type != NL80211_IFTYPE_STATION))
		return 0;
	return -ewma_avg_signal_read(&sdata->u.mgd.ave_beacon_signal);
}

int ieee80211_ave_rssi(struct ieee80211_vif *vif, int link_id)
{
	(void)link_id;
	return ieee80211_ave_rssi_internal(vif_to_sdata(vif));
}
EXPORT_SYMBOL_GPL(ieee80211_ave_rssi);

void ieee80211_enable_rssi_reports(struct ieee80211_vif *vif,
				   int rssi_min_thold, int rssi_max_thold)
{
	struct ieee80211_sub_if_data *sdata = vif_to_sdata(vif);

	if (WARN_ON(vif->type != NL80211_IFTYPE_STATION))
		return;
	/* Scale up threshold values before storing it, as the RSSI
	 * averaging algorithm uses a scaled up value as well. Change this
	 * scaling factor if the RSSI averaging algorithm changes. */
	sdata->u.mgd.rssi_min_thold = rssi_min_thold * 16;
	sdata->u.mgd.rssi_max_thold = rssi_max_thold * 16;
}
EXPORT_SYMBOL(ieee80211_enable_rssi_reports);

void ieee80211_disable_rssi_reports(struct ieee80211_vif *vif)
{
	struct ieee80211_sub_if_data *sdata = vif_to_sdata(vif);

	if (WARN_ON(vif->type != NL80211_IFTYPE_STATION))
		return;
	sdata->u.mgd.rssi_min_thold = 0;
	sdata->u.mgd.rssi_max_thold = 0;
}
EXPORT_SYMBOL(ieee80211_disable_rssi_reports);

void ieee80211_report_wowlan_wakeup(struct ieee80211_vif *vif,
				    struct cfg80211_wowlan_wakeup *wakeup,
				    gfp_t gfp)
{
	struct ieee80211_sub_if_data *sdata = vif_to_sdata(vif);

	cfg80211_report_wowlan_wakeup(&sdata->wdev, wakeup, gfp);
}
EXPORT_SYMBOL(ieee80211_report_wowlan_wakeup);

void ieee80211_update_mu_groups(struct ieee80211_vif *vif,
				unsigned int link_id,
				const u8 *membership, const u8 *position)
{
	struct ieee80211_bss_conf *link_conf = &vif->bss_conf;

	if (WARN_ON_ONCE(link_id != 0 || !vif->bss_conf.mu_mimo_owner))
		return;
	memcpy(link_conf->mu_group.membership, membership,
	       WLAN_MEMBERSHIP_LEN);
	memcpy(link_conf->mu_group.position, position,
	       WLAN_USER_POSITION_LEN);
}
EXPORT_SYMBOL_GPL(ieee80211_update_mu_groups);

void ieee80211_hw_restart_disconnect(struct ieee80211_vif *vif)
{
	struct ieee80211_sub_if_data *sdata = vif_to_sdata(vif);

	sdata->flags |= IEEE80211_SDATA_DISCONNECT_HW_RESTART;
}
EXPORT_SYMBOL_GPL(ieee80211_hw_restart_disconnect);

void ieee80211_resume_disconnect(struct ieee80211_vif *vif)
{
	struct ieee80211_sub_if_data *sdata = vif_to_sdata(vif);

	if (WARN_ON(!vif || vif->type != NL80211_IFTYPE_STATION))
		return;
	sdata->flags |= IEEE80211_SDATA_DISCONNECT_RESUME;
}
EXPORT_SYMBOL_GPL(ieee80211_resume_disconnect);

/* Airtime of a frame in microseconds (rough; the scheduler's weight). */
static u32 n80211_airtime(int bitrate_100k, int len)
{
	if (bitrate_100k <= 0)
		bitrate_100k = 60;
	return (u32)(36 + (8 * len * 10) / bitrate_100k);
}

u32 ieee80211_calc_rx_airtime(struct ieee80211_hw *hw,
			      struct ieee80211_rx_status *status, int len)
{
	struct ieee80211_supported_band *sband;
	struct rate_info ri = {};
	int rate = 60;

	if (status->band >= NUM_NL80211_BANDS)
		return 0;
	sband = hw->wiphy->bands[status->band];
	switch (status->encoding) {
	case RX_ENC_LEGACY:
		if (sband && status->rate_idx < sband->n_bitrates)
			rate = sband->bitrates[status->rate_idx].bitrate;
		break;
	case RX_ENC_HT:
		ri.flags = RATE_INFO_FLAGS_MCS;
		ri.mcs = status->rate_idx;
		ri.bw = status->bw;
		rate = (int)cfg80211_calculate_bitrate(&ri);
		break;
	case RX_ENC_VHT:
		ri.flags = RATE_INFO_FLAGS_VHT_MCS;
		ri.mcs = status->rate_idx;
		ri.nss = status->nss;
		ri.bw = status->bw;
		rate = (int)cfg80211_calculate_bitrate(&ri);
		break;
	case RX_ENC_HE:
		ri.flags = RATE_INFO_FLAGS_HE_MCS;
		ri.mcs = status->rate_idx;
		ri.nss = status->nss;
		ri.bw = status->bw;
		ri.he_gi = status->he_gi;
		rate = (int)cfg80211_calculate_bitrate(&ri);
		break;
	default:
		break;
	}
	return n80211_airtime(rate, len);
}
EXPORT_SYMBOL_GPL(ieee80211_calc_rx_airtime);

u32 ieee80211_calc_tx_airtime(struct ieee80211_hw *hw,
			      struct ieee80211_tx_info *info, int len)
{
	struct ieee80211_supported_band *sband;
	const struct ieee80211_tx_rate *r = &info->status.rates[0];
	int rate = 60;

	if (info->band >= NUM_NL80211_BANDS)
		return 0;
	sband = hw->wiphy->bands[info->band];
	if (r->idx < 0)
		return 0;
	if (!(r->flags & (IEEE80211_TX_RC_MCS | IEEE80211_TX_RC_VHT_MCS)) &&
	    sband && r->idx < sband->n_bitrates)
		rate = sband->bitrates[r->idx].bitrate;
	else if (r->flags & IEEE80211_TX_RC_MCS)
		/* HT20 long GI: 6.5 Mbit/s per MCS step and stream */
		rate = 65 * ((r->idx & 7) + 1) * (1 + ((r->idx >> 3) & 3));
	return n80211_airtime(rate, len);
}
EXPORT_SYMBOL_GPL(ieee80211_calc_tx_airtime);

u64 ieee80211_calculate_rx_timestamp(struct ieee80211_hw *hw,
				     struct ieee80211_rx_status *status,
				     unsigned int mpdu_len,
				     unsigned int mpdu_offset)
{
	u64 ts = status->mactime;
	struct ieee80211_supported_band *sband;
	int rate = 0;

	if (WARN_ON(!ieee80211_have_rx_timestamp(status)))
		return 0;
	if (status->band >= NUM_NL80211_BANDS)
		return 0;
	sband = hw->wiphy->bands[status->band];
	if (status->encoding == RX_ENC_LEGACY && sband &&
	    status->rate_idx < sband->n_bitrates)
		rate = sband->bitrates[status->rate_idx].bitrate;
	if (status->flag & RX_FLAG_MACTIME_PLCP_START) {
		/* plus the PLCP preamble+header (20 us OFDM) */
		ts += 20;
		if (rate)
			ts += (u64)(mpdu_offset * 8 * 10 / (unsigned int)rate);
		return ts;
	}
	if (status->flag & RX_FLAG_MACTIME_END) {
		if (rate)
			ts -= (u64)((mpdu_len + 4) * 8 * 10 / (unsigned int)rate);
		else
			ts -= (u64)mpdu_len / 8; /* a guess for HT+ */
	}
	if (rate)
		ts += (u64)(mpdu_offset * 8 * 10 / (unsigned int)rate);
	return ts;
}
EXPORT_SYMBOL_GPL(ieee80211_calculate_rx_timestamp);

/* ===========================================================================
 * Hardware restart
 * ======================================================================== */

void ieee80211_stop_device(struct ieee80211_local *local, bool suspend)
{
	lockdep_assert_wiphy(local->hw.wiphy);
	wiphy_work_cancel(local->hw.wiphy, &local->reconfig_filter);
	flush_workqueue(local->workqueue);
	drv_stop(local, suspend);
}

static void ieee80211_reconfig_stations(struct ieee80211_sub_if_data *sdata)
{
	struct ieee80211_local *local = sdata->local;
	struct sta_info *sta;

	/* add STAs back */
	list_for_each_entry(sta, &local->sta_list, list) {
		enum ieee80211_sta_state state;

		if (!sta->uploaded || sta->sdata != sdata)
			continue;
		for (state = IEEE80211_STA_NOTEXIST; state < sta->sta_state;
		     state++)
			WARN_ON(drv_sta_state(local, sta->sdata, sta, state,
					      state + 1));
	}
}

#define N80211_START_FAILED \
	"the firmware could not be started when the Wi-Fi interface was switched on"
#define N80211_RESTART_FAILED \
	"the device could not be restarted after its firmware stopped"

void n80211_report_start(struct ieee80211_local *local, int res)
{
	struct device *parent = local->hw.wiphy->dev.parent;

	if (res) {
		wl_dev_driver_error(parent, res, N80211_START_FAILED);
		return;
	}
	/* the radio runs: neither an earlier start nor an earlier restart
	 * that failed matters any more */
	wl_dev_driver_error_clear(parent, N80211_START_FAILED);
	wl_dev_driver_error_clear(parent, N80211_RESTART_FAILED);
}

void n80211_report_restart(struct ieee80211_local *local, int res)
{
	struct device *parent = local->hw.wiphy->dev.parent;

	if (res)
		wl_dev_driver_error(parent, res, N80211_RESTART_FAILED);
	else
		wl_dev_driver_error_clear(parent, N80211_RESTART_FAILED);
}

int ieee80211_reconfig(struct ieee80211_local *local)
{
	struct ieee80211_hw *hw = &local->hw;
	struct ieee80211_sub_if_data *sdata;
	struct ieee80211_chanctx *ctx;
	struct sta_info *sta;
	int res, i;

	lockdep_assert_wiphy(local->hw.wiphy);
	if (local->open_count == 0) {
		local->in_reconfig = false;
		ieee80211_wake_queues_by_reason(hw, IEEE80211_MAX_QUEUE_MAP,
						IEEE80211_QUEUE_STOP_REASON_SUSPEND,
						false);
		return 0;
	}
	/* Upon a hardware restart the firmware lost everything: the driver
	 * gets the radio, the interfaces, channel contexts, stations and
	 * keys again in the order it first saw them. */
	local->started = false;
	res = drv_start(local);
	if (res) {
		local->reconfig_failure = true;
		wiphy_err(local->hw.wiphy,
			  "Hardware became unavailable during restart.\n");
		ieee80211_wake_queues_by_reason(hw, IEEE80211_MAX_QUEUE_MAP,
						IEEE80211_QUEUE_STOP_REASON_SUSPEND,
						false);
		local->in_reconfig = false;
		return res;
	}
	/* setup fragmentation threshold */
	drv_set_frag_threshold(local, -1, hw->wiphy->frag_threshold);
	/* setup RTS threshold */
	drv_set_rts_threshold(local, -1, hw->wiphy->rts_threshold);
	/* reset coverage class */
	drv_set_coverage_class(local, -1, hw->wiphy->coverage_class);
	ieee80211_hw_conf_init(local);

	/* interfaces */
	{
		struct ieee80211_sub_if_data *mon =
			rcu_dereference_protected(local->monitor_sdata, 1);

		if (mon && ieee80211_hw_check(hw, WANT_MONITOR_VIF)) {
			mon->flags &= ~IEEE80211_SDATA_IN_DRIVER;
			WARN_ON(drv_add_interface(local, mon));
		}
	}
	list_for_each_entry(sdata, &local->interfaces, list) {
		if (sdata->vif.type == NL80211_IFTYPE_AP_VLAN ||
		    sdata->vif.type == NL80211_IFTYPE_MONITOR)
			continue;
		if (!ieee80211_sdata_running(sdata))
			continue;
		sdata->flags &= ~IEEE80211_SDATA_IN_DRIVER;
		res = drv_add_interface(local, sdata);
		if (WARN_ON(res)) {
			/* the interface goes away below */
			continue;
		}
	}
	/* channel contexts and their assignments */
	ieee80211_reconfig_chanctxs(local);
	list_for_each_entry(sdata, &local->interfaces, list) {
		struct ieee80211_chanctx_conf *cc;

		if (!ieee80211_sdata_running(sdata) ||
		    !(sdata->flags & IEEE80211_SDATA_IN_DRIVER))
			continue;
		cc = rcu_dereference_protected(sdata->vif.bss_conf.chanctx_conf,
					       1);
		if (cc) {
			ctx = container_of(cc, struct ieee80211_chanctx, conf);
			WARN_ON(drv_assign_vif_chanctx(local, sdata,
						       &sdata->vif.bss_conf,
						       ctx));
		}
	}

	/* stations (in their states); those of an AP's VLANs on the AP's
	 * vif */
	list_for_each_entry(sdata, &local->interfaces, list) {
		if (!ieee80211_sdata_running(sdata) ||
		    !(get_bss_sdata(sdata)->flags & IEEE80211_SDATA_IN_DRIVER))
			continue;
		ieee80211_reconfig_stations(sdata);
	}
	/* reconfigure tx conf */
	list_for_each_entry(sdata, &local->interfaces, list) {
		u64 changed;

		if (!ieee80211_sdata_running(sdata) ||
		    !(sdata->flags & IEEE80211_SDATA_IN_DRIVER) ||
		    sdata->vif.type == NL80211_IFTYPE_MONITOR)
			continue;
		for (i = 0; i < IEEE80211_NUM_ACS; i++)
			if (sdata->deflink.tx_conf[i].cw_min)
				drv_conf_tx(local, &sdata->deflink, (u16)i,
					    &sdata->deflink.tx_conf[i]);
		/* common change flags for all interface types */
		changed = BSS_CHANGED_ERP_CTS_PROT | BSS_CHANGED_ERP_PREAMBLE |
			  BSS_CHANGED_ERP_SLOT | BSS_CHANGED_HT |
			  BSS_CHANGED_BASIC_RATES | BSS_CHANGED_BEACON_INT |
			  BSS_CHANGED_BSSID | BSS_CHANGED_CQM | BSS_CHANGED_QOS |
			  BSS_CHANGED_TXPOWER | BSS_CHANGED_MCAST_RATE;
		if (sdata->vif.type == NL80211_IFTYPE_STATION) {
			changed |= BSS_CHANGED_ASSOC | BSS_CHANGED_ARP_FILTER |
				   BSS_CHANGED_PS;
			/* Re-send beacon info report to the driver */
			if (sdata->deflink.mgd.have_beacon)
				changed |= BSS_CHANGED_BEACON_INFO;
		}
		ieee80211_bss_info_change_notify(sdata, changed);
	}

	ieee80211_recalc_ps(local);
	/* the reception filter */
	ieee80211_configure_filter(local);
	ieee80211_hw_config(local, IEEE80211_CONF_CHANGE_MONITOR |
				   IEEE80211_CONF_CHANGE_PS);

	/* keys */
	list_for_each_entry(sdata, &local->interfaces, list)
		if (ieee80211_sdata_running(sdata) &&
		    (sdata->flags & IEEE80211_SDATA_IN_DRIVER))
			ieee80211_reenable_keys(sdata);

	/* Reconfigure sched scan if it was interrupted by FW restart: a
	 * scheduled scan is stopped (user space restarts it) */
	if (rcu_access_pointer(local->sched_scan_sdata))
		ieee80211_sched_scan_end(local);

	/* set the rate tables of stations with host rate control again */
	list_for_each_entry(sta, &local->sta_list, list) {
		if (!sta->uploaded)
			continue;
		if (rcu_access_pointer(sta->sta.rates))
			drv_sta_rate_tbl_update(local, sta->sdata, &sta->sta);
	}

	/* The firmware lost the aggregation sessions while we and the peer
	 * still count them as running: end them (the driver still knows
	 * it is restarting, so it answers at once), new ones may follow. */
	if (ieee80211_hw_check(hw, AMPDU_AGGREGATION)) {
		list_for_each_entry(sta, &local->sta_list, list) {
			ieee80211_sta_tear_down_BA_sessions(sta,
							    AGG_STOP_LOCAL_REQUEST);
			clear_sta_flag(sta, WLAN_STA_BLOCK_BA);
		}
	}

	local->in_reconfig = false;
	barrier();
	/* the interfaces the driver asked to disconnect after the restart
	 * (or whose state could not be restored) */
	list_for_each_entry(sdata, &local->interfaces, list) {
		if (!ieee80211_sdata_running(sdata))
			continue;
		if (sdata->vif.type != NL80211_IFTYPE_STATION)
			continue;
		if (sdata->flags & IEEE80211_SDATA_DISCONNECT_HW_RESTART ||
		    !(sdata->flags & IEEE80211_SDATA_IN_DRIVER)) {
			sdata->flags &= ~IEEE80211_SDATA_DISCONNECT_HW_RESTART;
			if (sdata->flags & IEEE80211_SDATA_IN_DRIVER)
				ieee80211_sta_connection_lost(sdata,
							      WLAN_REASON_UNSPECIFIED,
							      false);
		} else {
			ieee80211_sta_restart(sdata);
		}
	}
	drv_reconfig_complete(local, IEEE80211_RECONFIG_TYPE_RESTART);
	ieee80211_wake_queues_by_reason(hw, IEEE80211_MAX_QUEUE_MAP,
					IEEE80211_QUEUE_STOP_REASON_SUSPEND,
					false);
	/* frames that were queued while restarting */
	tasklet_schedule(&local->wake_txqs_tasklet);
	return 0;
}

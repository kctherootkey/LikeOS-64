/* LikeOS wireless core (cfg80211) -- wiphy registration, wireless_dev
 * life cycle, the netdev notifier, wiphy work, rfkill glue and the core's
 * start-up.
 *
 * The wireless core sits between the drivers (full-MAC drivers like
 * brcmfmac use it directly; SoftMAC drivers through net80211) and user
 * space (nl80211 over generic netlink).  A driver allocates a wiphy
 * (wiphy_new), describes its bands, interface types and capabilities,
 * registers it (wiphy_register) and then its interfaces (net devices
 * with dev->ieee80211_ptr pointing at a struct wireless_dev, or
 * wireless_devs without a net device such as a P2P device).
 *
 * Locking
 * -------
 *   rtnl_lock (kernel/net/dev.c)
 *     -> wiphy->mtx (wiphy_lock(): one per wiphy, a sleeping mutex)
 *        -> rdev->bss_lock, rdev->mgmt_registrations_lock,
 *           rdev->beacon_registrations_lock, wdev->event_lock,
 *           rdev->wiphy_work_lock, the regulatory spinlock (reg.c)
 *           (spinlocks: leaves, nothing sleeps under them)
 *   The rdev list (cfg80211_rdev_list) and every wdev list change under
 *   rtnl AND the wiphy lock; readers hold either (or RCU for wdev lists).
 *   nl80211 commands take rtnl to find their wiphy/interface, then the
 *   wiphy lock, and drop rtnl again unless the command needs it
 *   (NL80211_FLAG_NEED_RTNL) -- the order above is never inverted.
 *   The regulatory core has its own mutex (reg_mutex) taken with rtnl
 *   held and before any wiphy lock.
 *   BSS entries are refcounted under bss_lock; their IE buffers are RCU
 *   (replaced with rcu_assign_pointer, freed with kfree_rcu).
 *   Events from drivers: the MLME events (cfg80211_rx_mlme_mgmt,
 *   cfg80211_rx_assoc_resp, cfg80211_tx_mlme_mgmt, cfg80211_auth_timeout,
 *   cfg80211_assoc_failure, cfg80211_ch_switch_notify ...) need the wiphy
 *   lock held by the caller, as the design says; the full-MAC events
 *   (cfg80211_connect_done, cfg80211_roamed, cfg80211_disconnected,
 *   cfg80211_port_authorized) may come from any context: they are queued
 *   on wdev->event_list and processed by rdev->event_work under the wiphy
 *   lock.  Pure notifications (cfg80211_rx_mgmt, cfg80211_new_sta,
 *   cfg80211_cqm_*, cfg80211_michael_mic_failure ...) only build netlink
 *   messages: any context but hard IRQ, any lock held.
 *   Nothing holds a spinlock across a user copy, a sleep or a call into
 *   the driver; no lock is held across a netlink send that could block
 *   (kernel sends never block).
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "core.h"
#include "nl80211_events.h"
#include "reg.h"
#include "wl_sysfs.h"

LIST_HEAD(cfg80211_rdev_list);
int cfg80211_rdev_list_generation;
struct workqueue_struct *cfg80211_wq;

static atomic_t wiphy_counter = ATOMIC_INIT(0);
static bool cfg80211_up;

/* ---- lookups (rtnl held) ---- */

struct cfg80211_registered_device *cfg80211_rdev_by_wiphy_idx(int wiphy_idx)
{
	struct cfg80211_registered_device *result = NULL, *rdev;

	ASSERT_RTNL();
	list_for_each_entry(rdev, &cfg80211_rdev_list, list) {
		if (rdev->wiphy_idx == wiphy_idx) {
			result = rdev;
			break;
		}
	}
	return result;
}

int get_wiphy_idx(struct wiphy *wiphy)
{
	return wiphy_to_rdev(wiphy)->wiphy_idx;
}

struct wiphy *wiphy_idx_to_wiphy(int wiphy_idx)
{
	struct cfg80211_registered_device *rdev;

	ASSERT_RTNL();
	rdev = cfg80211_rdev_by_wiphy_idx(wiphy_idx);
	return rdev ? &rdev->wiphy : NULL;
}

/* rtnl held: rename the wiphy (SET_WIPHY NL80211_ATTR_WIPHY_NAME). */
int cfg80211_dev_rename(struct cfg80211_registered_device *rdev,
			const char *newname)
{
	struct cfg80211_registered_device *r;
	int idx, taken = -1;

	ASSERT_RTNL();
	if (!newname[0] || strlen(newname) >= sizeof(rdev->wiphy.dev.name))
		return -EINVAL;
	/* "phyN" names are the core's own: only the device's own N */
	if (sscanf(newname, PHY_NAME "%d%n", &idx, &taken) == 1 &&
	    taken == (int)strlen(newname) && idx != rdev->wiphy_idx)
		return -EINVAL;
	list_for_each_entry(r, &cfg80211_rdev_list, list)
		if (strcmp(newname, wiphy_name(&r->wiphy)) == 0)
			return r == rdev ? 0 : -EINVAL;
	strscpy(rdev->wiphy.dev.name, newname, sizeof(rdev->wiphy.dev.name));
	nl80211_notify_wiphy(rdev, NL80211_CMD_NEW_WIPHY);
	return 0;
}

int cfg80211_switch_netns(struct cfg80211_registered_device *rdev, void *net)
{
	(void)rdev;
	(void)net;
	return -EOPNOTSUPP; /* one network namespace */
}

/* ---- rfkill ---- */

static int cfg80211_rfkill_set_block(void *data, bool blocked)
{
	struct cfg80211_registered_device *rdev = data;

	if (!blocked)
		return 0;
	rtnl_lock();
	cfg80211_shutdown_all_interfaces(&rdev->wiphy);
	rtnl_unlock();
	return 0;
}

static void cfg80211_rfkill_poll(struct rfkill *rfkill, void *data)
{
	struct cfg80211_registered_device *rdev = data;

	(void)rfkill;
	wiphy_lock(&rdev->wiphy);
	rdev_rfkill_poll(rdev);
	wiphy_unlock(&rdev->wiphy);
}

void cfg80211_rfkill_block_work(struct work_struct *work)
{
	struct cfg80211_registered_device *rdev =
		container_of(work, struct cfg80211_registered_device,
			     rfkill_block);

	cfg80211_rfkill_set_block(rdev, true);
}

void wiphy_rfkill_set_hw_state_reason(struct wiphy *wiphy, bool blocked,
				      enum rfkill_hard_block_reasons reason)
{
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(wiphy);

	if (rfkill_set_hw_state_reason(wiphy->rfkill, blocked, reason))
		schedule_work(&rdev->rfkill_block);
}

void wiphy_rfkill_start_polling(struct wiphy *wiphy)
{
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(wiphy);

	if (!rdev->ops->rfkill_poll)
		return;
	rdev->rfkill_ops.poll = cfg80211_rfkill_poll;
	rfkill_resume_polling(wiphy->rfkill);
}

/* ---- wiphy work ---- */

static void cfg80211_wiphy_work(struct work_struct *work)
{
	struct cfg80211_registered_device *rdev =
		container_of(work, struct cfg80211_registered_device,
			     wiphy_work);
	struct wiphy_work *wk;
	unsigned long flags;

	wiphy_lock(&rdev->wiphy);
	if (rdev->suspended)
		goto out;
	spin_lock_irqsave(&rdev->wiphy_work_lock, flags);
	wk = list_first_entry_or_null(&rdev->wiphy_work_list,
				      struct wiphy_work, entry);
	if (wk) {
		list_del_init(&wk->entry);
		if (!list_empty(&rdev->wiphy_work_list))
			queue_work(system_unbound_wq, work);
		spin_unlock_irqrestore(&rdev->wiphy_work_lock, flags);
		wk->func(&rdev->wiphy, wk);
	} else {
		spin_unlock_irqrestore(&rdev->wiphy_work_lock, flags);
	}
out:
	wiphy_unlock(&rdev->wiphy);
}

void cfg80211_process_wiphy_works(struct cfg80211_registered_device *rdev,
				  struct wiphy_work *end)
{
	struct wiphy_work *wk;
	unsigned long flags;

	lockdep_assert_held(&rdev->wiphy.mtx);
	spin_lock_irqsave(&rdev->wiphy_work_lock, flags);
	while (!list_empty(&rdev->wiphy_work_list)) {
		wk = list_first_entry(&rdev->wiphy_work_list,
				      struct wiphy_work, entry);
		list_del_init(&wk->entry);
		spin_unlock_irqrestore(&rdev->wiphy_work_lock, flags);
		wk->func(&rdev->wiphy, wk);
		spin_lock_irqsave(&rdev->wiphy_work_lock, flags);
		if (wk == end)
			break;
	}
	spin_unlock_irqrestore(&rdev->wiphy_work_lock, flags);
}

void wiphy_work_queue(struct wiphy *wiphy, struct wiphy_work *work)
{
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(wiphy);
	unsigned long flags;

	spin_lock_irqsave(&rdev->wiphy_work_lock, flags);
	if (list_empty(&work->entry))
		list_add_tail(&work->entry, &rdev->wiphy_work_list);
	spin_unlock_irqrestore(&rdev->wiphy_work_lock, flags);
	queue_work(system_unbound_wq, &rdev->wiphy_work);
}

void wiphy_work_cancel(struct wiphy *wiphy, struct wiphy_work *work)
{
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(wiphy);
	unsigned long flags;

	lockdep_assert_held(&wiphy->mtx);
	spin_lock_irqsave(&rdev->wiphy_work_lock, flags);
	if (!list_empty(&work->entry))
		list_del_init(&work->entry);
	spin_unlock_irqrestore(&rdev->wiphy_work_lock, flags);
}

void wiphy_work_flush(struct wiphy *wiphy, struct wiphy_work *work)
{
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(wiphy);
	unsigned long flags;
	bool run;

	lockdep_assert_held(&wiphy->mtx);
	spin_lock_irqsave(&rdev->wiphy_work_lock, flags);
	run = !work || !list_empty(&work->entry);
	spin_unlock_irqrestore(&rdev->wiphy_work_lock, flags);
	if (run)
		cfg80211_process_wiphy_works(rdev, work);
}

void wiphy_delayed_work_timer(struct timer_list *t)
{
	struct wiphy_delayed_work *dwork =
		container_of(t, struct wiphy_delayed_work, timer);

	wiphy_work_queue(dwork->wiphy, &dwork->work);
}

void wiphy_delayed_work_queue(struct wiphy *wiphy,
			      struct wiphy_delayed_work *dwork,
			      unsigned long delay)
{
	if (!delay) {
		timer_delete(&dwork->timer);
		wiphy_work_queue(wiphy, &dwork->work);
		return;
	}
	dwork->wiphy = wiphy;
	mod_timer(&dwork->timer, jiffies + delay);
}

void wiphy_delayed_work_cancel(struct wiphy *wiphy,
			       struct wiphy_delayed_work *dwork)
{
	lockdep_assert_held(&wiphy->mtx);
	timer_delete_sync(&dwork->timer);
	wiphy_work_cancel(wiphy, &dwork->work);
}

void wiphy_delayed_work_flush(struct wiphy *wiphy,
			      struct wiphy_delayed_work *dwork)
{
	lockdep_assert_held(&wiphy->mtx);
	timer_delete_sync(&dwork->timer);
	wiphy_work_flush(wiphy, &dwork->work);
}

bool wiphy_delayed_work_pending(struct wiphy *wiphy,
				struct wiphy_delayed_work *dwork)
{
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(wiphy);
	unsigned long flags;
	bool queued;

	if (timer_pending(&dwork->timer))
		return true;
	spin_lock_irqsave(&rdev->wiphy_work_lock, flags);
	queued = !list_empty(&dwork->work.entry);
	spin_unlock_irqrestore(&rdev->wiphy_work_lock, flags);
	return queued;
}

void wiphy_hrtimer_work_timer(struct timer_list *t)
{
	struct wiphy_hrtimer_work *hrwork =
		container_of(t, struct wiphy_hrtimer_work, timer);

	wiphy_work_queue(hrwork->wiphy, &hrwork->work);
}

void wiphy_hrtimer_work_queue(struct wiphy *wiphy,
			      struct wiphy_hrtimer_work *hrwork, ktime_t delay)
{
	unsigned long ms;

	if (delay <= 0) {
		timer_delete(&hrwork->timer);
		wiphy_work_queue(wiphy, &hrwork->work);
		return;
	}
	hrwork->wiphy = wiphy;
	/* round up: never earlier than asked */
	ms = (unsigned long)((delay + 999999) / 1000000);
	mod_timer(&hrwork->timer, jiffies + ms);
}

void wiphy_hrtimer_work_cancel(struct wiphy *wiphy,
			       struct wiphy_hrtimer_work *hrwork)
{
	lockdep_assert_held(&wiphy->mtx);
	timer_delete_sync(&hrwork->timer);
	wiphy_work_cancel(wiphy, &hrwork->work);
}

void wiphy_hrtimer_work_flush(struct wiphy *wiphy,
			      struct wiphy_hrtimer_work *hrwork)
{
	lockdep_assert_held(&wiphy->mtx);
	timer_delete_sync(&hrwork->timer);
	wiphy_work_flush(wiphy, &hrwork->work);
}

bool wiphy_hrtimer_work_pending(struct wiphy *wiphy,
				struct wiphy_hrtimer_work *hrwork)
{
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(wiphy);
	unsigned long flags;
	bool queued;

	if (timer_pending(&hrwork->timer))
		return true;
	spin_lock_irqsave(&rdev->wiphy_work_lock, flags);
	queued = !list_empty(&hrwork->work.entry);
	spin_unlock_irqrestore(&rdev->wiphy_work_lock, flags);
	return queued;
}

/* ---- allocation ---- */

static void cfg80211_event_work(struct work_struct *work)
{
	struct cfg80211_registered_device *rdev =
		container_of(work, struct cfg80211_registered_device,
			     event_work);

	wiphy_lock(&rdev->wiphy);
	cfg80211_process_rdev_events(rdev);
	wiphy_unlock(&rdev->wiphy);
}

static void cfg80211_destroy_iface_wk(struct work_struct *work)
{
	struct cfg80211_registered_device *rdev =
		container_of(work, struct cfg80211_registered_device,
			     destroy_work);

	rtnl_lock();
	cfg80211_destroy_ifaces(rdev);
	rtnl_unlock();
}

struct wiphy *wiphy_new_nm(const struct cfg80211_ops *ops, int sizeof_priv,
			   const char *requested_name)
{
	struct cfg80211_registered_device *rdev;
	size_t alloc_size;

	might_sleep();
	if (WARN_ON(!ops) || WARN_ON(sizeof_priv < 0))
		return NULL;
	/* consistency of the operations, as the design checks it */
	if (WARN_ON(ops->add_key && (!ops->del_key || !ops->set_default_key)))
		return NULL;
	if (WARN_ON(ops->connect && !ops->disconnect))
		return NULL;
	if (WARN_ON(ops->join_ibss && !ops->leave_ibss))
		return NULL;
	if (WARN_ON(ops->auth && (!ops->assoc || !ops->deauth ||
				  !ops->disassoc)))
		return NULL;
	if (WARN_ON(ops->sched_scan_start && !ops->sched_scan_stop))
		return NULL;
	if (WARN_ON(ops->remain_on_channel && !ops->cancel_remain_on_channel))
		return NULL;
	if (WARN_ON(ops->start_p2p_device && !ops->stop_p2p_device))
		return NULL;

	alloc_size = sizeof(*rdev) + (size_t)sizeof_priv;
	rdev = kzalloc(alloc_size, GFP_KERNEL);
	if (!rdev)
		return NULL;
	rdev->ops = ops;
	rdev->wiphy_idx = atomic_inc_return(&wiphy_counter) - 1;
	if (unlikely(rdev->wiphy_idx < 0)) {
		atomic_dec(&wiphy_counter);
		kfree(rdev);
		return NULL;
	}

	mutex_init(&rdev->wiphy.mtx);
	INIT_LIST_HEAD(&rdev->wiphy.wdev_list);
	INIT_LIST_HEAD(&rdev->beacon_registrations);
	spin_lock_init(&rdev->beacon_registrations_lock);
	spin_lock_init(&rdev->bss_lock);
	INIT_LIST_HEAD(&rdev->bss_list);
	INIT_LIST_HEAD(&rdev->sched_scan_req_list);
	wiphy_work_init(&rdev->scan_done_wk, cfg80211_scan_done_wk);
	INIT_WORK(&rdev->conn_work, cfg80211_conn_work);
	INIT_WORK(&rdev->event_work, cfg80211_event_work);
	INIT_WORK(&rdev->destroy_work, cfg80211_destroy_iface_wk);
	wiphy_work_init(&rdev->sched_scan_stop_wk, cfg80211_sched_scan_stop_wk);
	INIT_WORK(&rdev->sched_scan_res_wk, cfg80211_sched_scan_results_wk);
	wiphy_work_init(&rdev->reg_check_chans_wk, reg_leave_invalid_chans_wk);
	INIT_WORK(&rdev->reg_leave_nan_wk, reg_leave_invalid_nan_wk);
	INIT_WORK(&rdev->mgmt_registrations_update_wk,
		  cfg80211_mgmt_registrations_update_wk);
	spin_lock_init(&rdev->mgmt_registrations_lock);
	INIT_WORK(&rdev->wiphy_work, cfg80211_wiphy_work);
	INIT_LIST_HEAD(&rdev->wiphy_work_list);
	spin_lock_init(&rdev->wiphy_work_lock);
	INIT_WORK(&rdev->rfkill_block, cfg80211_rfkill_block_work);

	device_initialize(&rdev->wiphy.dev);
	if (requested_name && requested_name[0] &&
	    strlen(requested_name) < sizeof(rdev->wiphy.dev.name)) {
		strscpy(rdev->wiphy.dev.name, requested_name,
			sizeof(rdev->wiphy.dev.name));
	} else {
		snprintf(rdev->wiphy.dev.name, sizeof(rdev->wiphy.dev.name),
			 PHY_NAME "%d", rdev->wiphy_idx);
	}

	/* rfkill: soft block from user space brings every interface down */
	rdev->rfkill_ops.set_block = cfg80211_rfkill_set_block;
	rdev->wiphy.rfkill = rfkill_alloc(dev_name(&rdev->wiphy.dev),
					  &rdev->wiphy.dev, RFKILL_TYPE_WLAN,
					  &rdev->rfkill_ops, rdev);
	if (!rdev->wiphy.rfkill) {
		mutex_destroy(&rdev->wiphy.mtx);
		kfree(rdev);
		return NULL;
	}

	/* the defaults of the design */
	rdev->wiphy.retry_short = 7;
	rdev->wiphy.retry_long = 4;
	rdev->wiphy.frag_threshold = (u32)-1;
	rdev->wiphy.rts_threshold = (u32)-1;
	rdev->wiphy.coverage_class = 0;
	rdev->wiphy.max_num_csa_counters = 1;
	rdev->wiphy.max_sched_scan_plans = 1;
	rdev->wiphy.max_sched_scan_plan_interval = U32_MAX;
	rdev->wiphy.max_num_akm_suites = NL80211_MAX_NR_AKM_SUITES;
	rdev->wiphy.txq_limit = 8192;
	rdev->wiphy.txq_memory_limit = 4 << 20;
	rdev->wiphy.txq_quantum = 300;
	return &rdev->wiphy;
}

/* ---- registration ---- */

static int wiphy_verify_iface_combinations(struct wiphy *wiphy)
{
	for (int i = 0; i < wiphy->n_iface_combinations; i++) {
		const struct ieee80211_iface_combination *c =
			&wiphy->iface_combinations[i];
		u32 cnt = 0;
		u16 all_iftypes = 0;

		if (WARN_ON(!c->num_different_channels))
			return -EINVAL;
		if (WARN_ON(c->radar_detect_widths && c->num_different_channels > 1))
			return -EINVAL;
		if (WARN_ON(!c->n_limits))
			return -EINVAL;
		for (int j = 0; j < c->n_limits; j++) {
			u16 types = c->limits[j].types;

			if (WARN_ON(types & all_iftypes))
				return -EINVAL;
			all_iftypes |= types;
			if (WARN_ON(!c->limits[j].max))
				return -EINVAL;
			cnt += c->limits[j].max;
			if (WARN_ON(wiphy->software_iftypes & types))
				return -EINVAL;
			if (WARN_ON((wiphy->interface_modes & types) != types))
				return -EINVAL;
		}
		if (WARN_ON(all_iftypes & BIT(NL80211_IFTYPE_WDS)))
			return -EINVAL;
		if (WARN_ON(cnt < c->max_interfaces))
			return -EINVAL;
	}
	return 0;
}

static int wiphy_verify_bands(struct wiphy *wiphy)
{
	bool have_band = false;

	for (int b = 0; b < NUM_NL80211_BANDS; b++) {
		struct ieee80211_supported_band *sband = wiphy->bands[b];

		if (!sband)
			continue;
		sband->band = b;
		if (WARN_ON(!sband->n_channels))
			return -EINVAL;
		if (b != NL80211_BAND_60GHZ && b != NL80211_BAND_S1GHZ &&
		    WARN_ON(!sband->n_bitrates))
			return -EINVAL;
		if (WARN_ON(b == NL80211_BAND_6GHZ &&
			    (sband->ht_cap.ht_supported ||
			     sband->vht_cap.vht_supported)))
			return -EINVAL;
		if (WARN_ON(sband->n_bitrates > 32))
			return -EINVAL;
		cfg80211_set_mandatory_flags_band(sband);
		/* the ht and vht capability helpers assume this */
		if (WARN_ON(sband->ht_cap.ht_supported &&
			    (sband->ht_cap.ampdu_factor >
				     IEEE80211_HT_MAX_AMPDU_64K ||
			     sband->ht_cap.ampdu_density >
				     IEEE80211_HT_MPDU_DENSITY_16)))
			return -EINVAL;
		for (int i = 0; i < sband->n_channels; i++) {
			struct ieee80211_channel *ch = &sband->channels[i];

			ch->orig_flags = ch->flags;
			/* no antenna gain limit of the driver's own: the
			 * domain's rule decides (min(orig_mag, rule)) */
			ch->orig_mag = INT_MAX;
			ch->orig_mpwr = ch->max_power;
			ch->band = b;
			if (WARN_ON(ch->freq_offset >= 1000))
				return -EINVAL;
		}
		for (int i = 0; i < sband->n_iftype_data; i++) {
			const struct ieee80211_sband_iftype_data *iftd =
				&sband->iftype_data[i];

			if (WARN_ON(!iftd->types_mask))
				return -EINVAL;
		}
		have_band = true;
	}
	if (!have_band) {
		WARN_ON(1);
		return -EINVAL;
	}
	return 0;
}

static int wiphy_register_checked(struct wiphy *wiphy)
{
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(wiphy);
	u16 ifmodes = wiphy->interface_modes;
	int res;

	might_sleep();
	if (!cfg80211_up) {
		pr_err("cfg80211: wiphy_register before the wireless core started\n");
		return -EAGAIN;
	}
	if (WARN_ON(wiphy->registered))
		return -EALREADY;
	if (WARN_ON(ifmodes != wiphy->interface_modes))
		return -EINVAL;
	if (WARN_ON((wiphy->interface_modes & BIT(NL80211_IFTYPE_NAN)) &&
		    (!rdev->ops->start_nan || !rdev->ops->stop_nan)))
		return -EINVAL;
	if (WARN_ON(wiphy->ap_sme_capa &&
		    !(wiphy->flags & WIPHY_FLAG_HAVE_AP_SME)))
		return -EINVAL;
	if (WARN_ON(wiphy->addresses && !wiphy->n_addresses))
		return -EINVAL;
	if (WARN_ON(wiphy->addresses &&
		    !is_zero_ether_addr(wiphy->perm_addr) &&
		    memcmp(wiphy->perm_addr, wiphy->addresses[0].addr,
			   ETH_ALEN)))
		return -EINVAL;
	if (WARN_ON(wiphy->max_acl_mac_addrs &&
		    (!(wiphy->flags & WIPHY_FLAG_HAVE_AP_SME) ||
		     !rdev->ops->set_mac_acl)))
		return -EINVAL;
	if (WARN_ON(wiphy->regulatory_flags & REGULATORY_WIPHY_SELF_MANAGED &&
		    (wiphy->regulatory_flags &
		     (REGULATORY_CUSTOM_REG | REGULATORY_STRICT_REG |
		      REGULATORY_COUNTRY_IE_FOLLOW_POWER |
		      REGULATORY_COUNTRY_IE_IGNORE))))
		return -EINVAL;
	if (wiphy->addresses)
		memcpy(wiphy->perm_addr, wiphy->addresses[0].addr, ETH_ALEN);
	/* the core flushes old results on request */
	wiphy->features |= NL80211_FEATURE_SCAN_FLUSH;
	if (wiphy->bss_param_support & WIPHY_BSS_PARAM_P2P_CTWINDOW)
		wiphy->features |= NL80211_FEATURE_P2P_GO_CTWIN;
	else if (wiphy->features & NL80211_FEATURE_P2P_GO_CTWIN)
		wiphy->bss_param_support |= WIPHY_BSS_PARAM_P2P_CTWINDOW;
	if (wiphy->bss_param_support & WIPHY_BSS_PARAM_P2P_OPPPS)
		wiphy->features |= NL80211_FEATURE_P2P_GO_OPPPS;
	else if (wiphy->features & NL80211_FEATURE_P2P_GO_OPPPS)
		wiphy->bss_param_support |= WIPHY_BSS_PARAM_P2P_OPPPS;
	/* sanity check ifmodes */
	WARN_ON(!ifmodes);
	ifmodes &= ((1 << NUM_NL80211_IFTYPES) - 1) & ~1;
	if (WARN_ON(ifmodes != wiphy->interface_modes))
		wiphy->interface_modes = ifmodes;

	res = wiphy_verify_iface_combinations(wiphy);
	if (res)
		return res;
	res = wiphy_verify_bands(wiphy);
	if (res)
		return res;
	if (WARN_ON(wiphy->max_sched_scan_reqs && !rdev->ops->sched_scan_start))
		return -EINVAL;
	if (WARN_ON(wiphy->n_cipher_suites && !wiphy->cipher_suites))
		return -EINVAL;
	for (int i = 0; i < wiphy->n_vendor_commands; i++) {
		const struct wiphy_vendor_command *vc = &wiphy->vendor_commands[i];

		if (WARN_ON(vc->policy == NULL && (vc->doit || vc->dumpit)))
			return -EINVAL;
	}
	/* nothing may be offered globally that some interface type does
	 * not offer */
	if (wiphy->extended_capabilities_len &&
	    wiphy->num_iftype_ext_capab && wiphy->iftype_ext_capab) {
		const struct wiphy_iftype_ext_capab *capab =
			wiphy->iftype_ext_capab;

		for (u8 j = 0; j < wiphy->extended_capabilities_len; j++) {
			u8 on_all = capab[0].extended_capabilities_len > j ?
					    capab[0].extended_capabilities[j] : 0;

			for (unsigned int i = 1; i < wiphy->num_iftype_ext_capab;
			     i++) {
				if (j >= capab[i].extended_capabilities_len) {
					on_all = 0;
					break;
				}
				on_all &= capab[i].extended_capabilities[j];
			}
			if (WARN_ON(wiphy->extended_capabilities[j] & ~on_all))
				break;
		}
	}

	rtnl_lock();
	/* regulatory: the bands get their flags from the current domain.
	 * Under the RTNL only: the driver's reg_notifier may take the wiphy
	 * lock itself (as on every other regulatory update) */
	wiphy_regulatory_register(wiphy);
	wiphy_lock(&rdev->wiphy);
	if (wiphy->regulatory_flags & REGULATORY_CUSTOM_REG) {
		struct regulatory_request request = {
			.wiphy_idx = get_wiphy_idx(wiphy),
			.initiator = NL80211_REGDOM_SET_BY_DRIVER,
			.alpha2 = { '9', '9' },
		};

		nl80211_send_reg_change_event(&request);
	}
	list_add_rcu(&rdev->list, &cfg80211_rdev_list);
	cfg80211_rdev_list_generation++;
	rdev->wiphy.registered = true;
	wiphy_unlock(&rdev->wiphy);
	rtnl_unlock();

	res = rfkill_register(rdev->wiphy.rfkill);
	if (res) {
		pr_warn("%s: rfkill registration failed (%d)\n",
			wiphy_name(wiphy), res);
		/* not fatal: the radio works without the switch */
	}

	rtnl_lock();
	wiphy_lock(&rdev->wiphy);
	nl80211_notify_wiphy(rdev, NL80211_CMD_NEW_WIPHY);
	/* the driver may have asked for a country before registration */
	wiphy_regulatory_post_register(wiphy);
	wiphy_unlock(&rdev->wiphy);
	rtnl_unlock();
	pr_info("%s: registered (bands:%s%s%s%s)\n", wiphy_name(wiphy),
		wiphy->bands[NL80211_BAND_2GHZ] ? " 2.4" : "",
		wiphy->bands[NL80211_BAND_5GHZ] ? " 5" : "",
		wiphy->bands[NL80211_BAND_6GHZ] ? " 6" : "",
		wiphy->bands[NL80211_BAND_60GHZ] ? " 60" : "");
	return 0;
}

int wiphy_register(struct wiphy *wiphy)
{
	int res = wiphy_register_checked(wiphy);

	/* the adapter has no wireless device: /sys says so on its PCI
	 * function (any driver, full-MAC or through net80211) */
	if (res)
		wl_dev_driver_error(wiphy->dev.parent, res,
				    "the wireless device could not be registered");
	return res;
}

void wiphy_unregister(struct wiphy *wiphy)
{
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(wiphy);
	struct cfg80211_sched_scan_request *pos, *tmp;
	int open;

	might_sleep();
	/* the interfaces are the driver's: it removes them first; wait
	 * until none of them is running any more (nl80211 may hold one
	 * up for a moment) */
	for (int waited = 0;; waited++) {
		wiphy_lock(&rdev->wiphy);
		open = rdev->opencount;
		wiphy_unlock(&rdev->wiphy);
		if (!open)
			break;
		if (waited == 500)
			pr_warn("%s: unregister waits for %d running interfaces\n",
				wiphy_name(wiphy), open);
		msleep(10);
	}

	if (rdev->wiphy.rfkill)
		rfkill_unregister(rdev->wiphy.rfkill);

	rtnl_lock();
	wiphy_lock(&rdev->wiphy);
	nl80211_notify_wiphy(rdev, NL80211_CMD_DEL_WIPHY);
	rdev->wiphy.registered = false;
	WARN_ON(!list_empty(&rdev->wiphy.wdev_list));

	/* off the list: nl80211 no longer finds it */
	list_del_rcu(&rdev->list);
	synchronize_rcu();
	cfg80211_rdev_list_generation++;

	/* a scan still running is aborted, its result never reported */
	if (rdev->scan_req) {
		rdev->scan_req->info.aborted = true;
		___cfg80211_scan_done(rdev, false);
	}
	list_for_each_entry_safe(pos, tmp, &rdev->sched_scan_req_list, list)
		cfg80211_stop_sched_scan_req(rdev, pos, false);
	wiphy_work_cancel(wiphy, &rdev->scan_done_wk);
	wiphy_work_cancel(wiphy, &rdev->sched_scan_stop_wk);
	wiphy_work_cancel(wiphy, &rdev->reg_check_chans_wk);
	cfg80211_process_wiphy_works(rdev, NULL);
	wiphy_unlock(&rdev->wiphy);

	wiphy_regulatory_deregister(wiphy);
	rtnl_unlock();

	cancel_work_sync(&rdev->conn_work);
	flush_work(&rdev->event_work);
	cancel_work_sync(&rdev->destroy_work);
	cancel_work_sync(&rdev->sched_scan_res_wk);
	cancel_work_sync(&rdev->mgmt_registrations_update_wk);
	cancel_work_sync(&rdev->rfkill_block);
	cancel_work_sync(&rdev->wiphy_work);
	/* the enforcement work queued it before it left the list */
	flush_work(&rdev->reg_leave_nan_wk);
	/* the scan result message prepared for a finished scan */
	kfree_skb(rdev->scan_msg);
	rdev->scan_msg = NULL;
}

void wiphy_free(struct wiphy *wiphy)
{
	struct cfg80211_registered_device *rdev;
	struct cfg80211_beacon_registration *reg, *treg;

	if (!wiphy)
		return;
	rdev = wiphy_to_rdev(wiphy);
	WARN_ON(wiphy->registered);
	rfkill_destroy(rdev->wiphy.rfkill);
	list_for_each_entry_safe(reg, treg, &rdev->beacon_registrations, list) {
		list_del(&reg->list);
		kfree(reg);
	}
	cfg80211_bss_flush_all(rdev);
	kfree(rdev->int_scan_req);
	if (rdev->requested_regd)
		kfree(rdev->requested_regd);
	if (rcu_access_pointer(wiphy->regd)) {
		const struct ieee80211_regdomain *r = rcu_access_pointer(wiphy->regd);

		RCU_INIT_POINTER(wiphy->regd, NULL);
		synchronize_rcu();
		kfree(r);
	}
	mutex_destroy(&rdev->wiphy.mtx);
	kfree(rdev);
}

/* ---- interfaces ---- */

void cfg80211_update_iface_num(struct cfg80211_registered_device *rdev,
			       enum nl80211_iftype iftype, int num)
{
	lockdep_assert_held(&rdev->wiphy.mtx);
	rdev->num_running_ifaces += num;
	if (iftype == NL80211_IFTYPE_MONITOR)
		rdev->num_running_monitor_ifaces += num;
}

void cfg80211_init_wdev(struct wireless_dev *wdev)
{
	INIT_LIST_HEAD(&wdev->event_list);
	spin_lock_init(&wdev->event_lock);
	INIT_LIST_HEAD(&wdev->mgmt_registrations);
	INIT_LIST_HEAD(&wdev->pmsr_list);
	spin_lock_init(&wdev->pmsr_lock);
	wiphy_work_init(&wdev->cqm_rssi_work, cfg80211_cqm_rssi_notify_work);
	wdev->ps = !!(wdev->wiphy->flags & WIPHY_FLAG_PS_ON_BY_DEFAULT);
	/* the driver decides the timeout */
	wdev->ps_timeout = -1;
	wdev->radio_mask = wdev->wiphy->n_radio ?
				   (u32)(BIT(wdev->wiphy->n_radio) - 1) : 0;
	wiphy_work_init(&wdev->disconnect_wk, cfg80211_autodisconnect_wk);
}

void cfg80211_register_wdev(struct cfg80211_registered_device *rdev,
			    struct wireless_dev *wdev)
{
	ASSERT_RTNL();
	lockdep_assert_held(&rdev->wiphy.mtx);
	/* the identifier survives re-registration */
	if (!wdev->identifier)
		wdev->identifier = ++rdev->wdev_id;
	list_add_rcu(&wdev->list, &rdev->wiphy.wdev_list);
	rdev->devlist_generation++;
	wdev->registered = true;
	nl80211_notify_iface(rdev, wdev, NL80211_CMD_NEW_INTERFACE);
}

int cfg80211_register_netdevice(struct net_device *dev)
{
	struct wireless_dev *wdev = dev->ieee80211_ptr;
	struct cfg80211_registered_device *rdev;
	int ret;

	ASSERT_RTNL();
	if (WARN_ON(!wdev))
		return -EINVAL;
	rdev = wiphy_to_rdev(wdev->wiphy);
	lockdep_assert_held(&rdev->wiphy.mtx);
	/* the wireless_dev is zeroed driver memory: set up once */
	if (!wdev->event_list.next)
		cfg80211_init_wdev(wdev);
	wdev->netdev = dev;
	/* registered here, not from the notifier */
	wdev->registered = true;
	wdev->registering = true;
	ret = register_netdevice(dev);
	if (ret)
		goto out;
	cfg80211_register_wdev(rdev, wdev);
	ret = 0;
out:
	wdev->registering = false;
	if (ret)
		wdev->registered = false;
	return ret;
}

static void _cfg80211_unregister_wdev(struct wireless_dev *wdev,
				      bool unregister_netdev)
{
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(wdev->wiphy);
	struct cfg80211_cqm_config *cqm_config;

	ASSERT_RTNL();
	lockdep_assert_held(&rdev->wiphy.mtx);

	nl80211_notify_iface(rdev, wdev, NL80211_CMD_DEL_INTERFACE);
	wdev->registered = false;
	if (wdev->netdev && unregister_netdev)
		unregister_netdevice(wdev->netdev);

	list_del_rcu(&wdev->list);
	synchronize_rcu();
	rdev->devlist_generation++;
	wiphy_work_cancel(wdev->wiphy, &wdev->disconnect_wk);
	cfg80211_mlme_purge_registrations(wdev);

	switch (wdev->iftype) {
	case NL80211_IFTYPE_P2P_DEVICE:
		cfg80211_stop_p2p_device(rdev, wdev);
		break;
	case NL80211_IFTYPE_NAN:
		if (wdev_running(wdev) && rdev->ops->stop_nan) {
			rdev->ops->stop_nan(&rdev->wiphy, wdev);
			wdev->is_running = false;
			rdev->opencount--;
		}
		break;
	default:
		break;
	}

	wiphy_work_cancel(wdev->wiphy, &wdev->cqm_rssi_work);
	cqm_config = rcu_access_pointer(wdev->cqm_config);
	RCU_INIT_POINTER(wdev->cqm_config, NULL);
	if (cqm_config)
		kfree_rcu(cqm_config, rcu_head);

	/* every queued event of the interface is processed and freed */
	cfg80211_process_wdev_events(wdev);

	if (wdev->iftype == NL80211_IFTYPE_STATION ||
	    wdev->iftype == NL80211_IFTYPE_P2P_CLIENT) {
		for (unsigned int l = 0; l < ARRAY_SIZE(wdev->links); l++) {
			struct cfg80211_internal_bss *curbss =
				wdev->links[l].client.current_bss;

			if (WARN_ON(curbss)) {
				cfg80211_unhold_bss(curbss);
				cfg80211_put_bss(wdev->wiphy, &curbss->pub);
				wdev->links[l].client.current_bss = NULL;
			}
		}
	}
	if (wdev->conn) {
		kfree(wdev->conn);
		wdev->conn = NULL;
	}
	cfg80211_connect_keys_free(wdev->connect_keys);
	wdev->connect_keys = NULL;
	wdev->connected = false;
}

void cfg80211_unregister_wdev(struct wireless_dev *wdev)
{
	_cfg80211_unregister_wdev(wdev, true);
}

void cfg80211_stop_p2p_device(struct cfg80211_registered_device *rdev,
			      struct wireless_dev *wdev)
{
	lockdep_assert_held(&rdev->wiphy.mtx);
	if (WARN_ON(wdev->iftype != NL80211_IFTYPE_P2P_DEVICE))
		return;
	if (!wdev_running(wdev))
		return;
	if (rdev->ops->stop_p2p_device)
		rdev->ops->stop_p2p_device(&rdev->wiphy, wdev);
	wdev->is_running = false;
	rdev->opencount--;
	if (rdev->scan_req && rdev->scan_req->req.wdev == wdev) {
		if (WARN_ON(!rdev->scan_req->notified))
			rdev->scan_req->info.aborted = true;
		___cfg80211_scan_done(rdev, false);
	}
}

void cfg80211_leave_locked(struct cfg80211_registered_device *rdev,
			   struct wireless_dev *wdev, int link_id)
{
	struct net_device *dev = wdev->netdev;
	struct cfg80211_sched_scan_request *pos, *tmp;

	lockdep_assert_held(&rdev->wiphy.mtx);
	switch (wdev->iftype) {
	case NL80211_IFTYPE_ADHOC:
		cfg80211_leave_ibss(rdev, dev, true);
		break;
	case NL80211_IFTYPE_P2P_CLIENT:
	case NL80211_IFTYPE_STATION:
		list_for_each_entry_safe(pos, tmp, &rdev->sched_scan_req_list,
					 list) {
			if (dev == pos->dev)
				cfg80211_stop_sched_scan_req(rdev, pos, false);
		}
		cfg80211_disconnect(rdev, dev, WLAN_REASON_DEAUTH_LEAVING, true);
		break;
	case NL80211_IFTYPE_MESH_POINT:
		if (rdev->ops->leave_mesh && dev &&
		    !rdev->ops->leave_mesh(&rdev->wiphy, dev)) {
			wdev->u.mesh.id_len = 0;
			wdev->u.mesh.beacon_interval = 0;
			memset(&wdev->u.mesh.chandef, 0,
			       sizeof(wdev->u.mesh.chandef));
		}
		break;
	case NL80211_IFTYPE_AP:
	case NL80211_IFTYPE_P2P_GO:
		cfg80211_stop_ap(rdev, dev, link_id, true);
		break;
	case NL80211_IFTYPE_OCB:
		if (rdev->ops->leave_ocb && dev &&
		    !rdev->ops->leave_ocb(&rdev->wiphy, dev))
			memset(&wdev->u.ocb.chandef, 0,
			       sizeof(wdev->u.ocb.chandef));
		break;
	case NL80211_IFTYPE_P2P_DEVICE:
		cfg80211_stop_p2p_device(rdev, wdev);
		break;
	case NL80211_IFTYPE_NAN:
		if (wdev_running(wdev) && rdev->ops->stop_nan) {
			rdev->ops->stop_nan(&rdev->wiphy, wdev);
			wdev->is_running = false;
			rdev->opencount--;
		}
		break;
	default:
		break;
	}
}

/* The current task may already hold the wiphy lock (a driver removing an
 * interface from a cfg80211 callback): then the notifier works under the
 * caller's hold instead of deadlocking. */
static bool cfg80211_wiphy_lock_if_needed(struct wiphy *wiphy)
{
	if (mutex_held(&wiphy->mtx))
		return false;
	wiphy_lock(wiphy);
	return true;
}

void cfg80211_leave(struct cfg80211_registered_device *rdev,
		    struct wireless_dev *wdev)
{
	bool locked;

	ASSERT_RTNL();
	locked = cfg80211_wiphy_lock_if_needed(&rdev->wiphy);
	cfg80211_leave_locked(rdev, wdev, -1);
	if (locked)
		wiphy_unlock(&rdev->wiphy);
}

void cfg80211_stop_link(struct wiphy *wiphy, struct wireless_dev *wdev,
			int link_id, gfp_t gfp)
{
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(wiphy);
	struct cfg80211_event *ev;
	unsigned long flags;

	(void)link_id;
	ev = kzalloc(sizeof(*ev), gfp);
	if (!ev)
		return;
	ev->type = EVENT_STOPPED;
	spin_lock_irqsave(&wdev->event_lock, flags);
	list_add_tail(&ev->list, &wdev->event_list);
	spin_unlock_irqrestore(&wdev->event_lock, flags);
	queue_work(cfg80211_wq, &rdev->event_work);
}

void cfg80211_shutdown_all_interfaces(struct wiphy *wiphy)
{
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(wiphy);
	struct wireless_dev *wdev;

	ASSERT_RTNL();
	list_for_each_entry(wdev, &rdev->wiphy.wdev_list, list) {
		if (wdev->netdev) {
			(void)dev_change_flags(wdev->netdev, 0);
			continue;
		}
		/* otherwise the interface types without a net device */
		wiphy_lock(wiphy);
		switch (wdev->iftype) {
		case NL80211_IFTYPE_P2P_DEVICE:
			cfg80211_stop_p2p_device(rdev, wdev);
			break;
		case NL80211_IFTYPE_NAN:
			if (wdev_running(wdev) && rdev->ops->stop_nan) {
				rdev->ops->stop_nan(wiphy, wdev);
				wdev->is_running = false;
				rdev->opencount--;
			}
			break;
		default:
			break;
		}
		wiphy_unlock(wiphy);
	}
}

/* Interfaces owned by a netlink socket that went away (rtnl held). */
void cfg80211_destroy_ifaces(struct cfg80211_registered_device *rdev)
{
	struct wireless_dev *wdev, *tmp;

	ASSERT_RTNL();
	list_for_each_entry_safe(wdev, tmp, &rdev->wiphy.wdev_list, list) {
		if (!wdev->nl_owner_dead)
			continue;
		if (wdev->netdev)
			(void)dev_change_flags(wdev->netdev, 0);
		wiphy_lock(&rdev->wiphy);
		cfg80211_leave_locked(rdev, wdev, -1);
		if (rdev->ops->del_virtual_intf)
			rdev->ops->del_virtual_intf(&rdev->wiphy, wdev);
		wiphy_unlock(&rdev->wiphy);
	}
}

/* ---- the netdev notifier ---- */

static int cfg80211_netdev_pre_up(net_device_t *dev)
{
	struct wireless_dev *wdev = dev->ieee80211_ptr;
	struct cfg80211_registered_device *rdev;

	if (!wdev || !wdev->wiphy)
		return 0;
	rdev = wiphy_to_rdev(wdev->wiphy);
	if (!cfg80211_iftype_allowed(wdev->wiphy, wdev->iftype,
				     wdev->use_4addr, 0))
		return -EOPNOTSUPP;
	if (rfkill_blocked(rdev->wiphy.rfkill))
		return -ERFKILL;
	return 0;
}

static void cfg80211_netdev_notifier_call(struct netdev_notifier *nb,
					  unsigned long state,
					  net_device_t *dev)
{
	struct wireless_dev *wdev = dev->ieee80211_ptr;
	struct cfg80211_registered_device *rdev;
	struct cfg80211_sched_scan_request *pos, *tmp;
	bool locked;

	(void)nb;
	if (!wdev || !wdev->wiphy)
		return;
	rdev = wiphy_to_rdev(wdev->wiphy);
	WARN_ON(wdev->iftype == NL80211_IFTYPE_UNSPECIFIED);

	switch (state) {
	case NETDEV_REGISTER:
		if (!wdev->event_list.next)
			cfg80211_init_wdev(wdev);
		wdev->netdev = dev;
		if (!wdev->registered) {
			locked = cfg80211_wiphy_lock_if_needed(&rdev->wiphy);
			cfg80211_register_wdev(rdev, wdev);
			if (locked)
				wiphy_unlock(&rdev->wiphy);
		}
		break;
	case NETDEV_UNREGISTER:
		if (wdev->registered && !wdev->registering) {
			locked = cfg80211_wiphy_lock_if_needed(&rdev->wiphy);
			_cfg80211_unregister_wdev(wdev, false);
			if (locked)
				wiphy_unlock(&rdev->wiphy);
		}
		break;
	case NETDEV_GOING_DOWN:
		cfg80211_leave(rdev, wdev);
		locked = cfg80211_wiphy_lock_if_needed(&rdev->wiphy);
		wiphy_work_cancel(wdev->wiphy, &wdev->disconnect_wk);
		if (locked)
			wiphy_unlock(&rdev->wiphy);
		break;
	case NETDEV_DOWN:
		locked = cfg80211_wiphy_lock_if_needed(&rdev->wiphy);
		cfg80211_update_iface_num(rdev, wdev->iftype, -1);
		if (rdev->scan_req && rdev->scan_req->req.wdev == wdev) {
			if (!rdev->scan_req->notified &&
			    (!rdev->int_scan_req || !rdev->int_scan_req->notified))
				rdev->scan_req->info.aborted = true;
			___cfg80211_scan_done(rdev, false);
		}
		list_for_each_entry_safe(pos, tmp, &rdev->sched_scan_req_list,
					 list) {
			if (WARN_ON(pos->dev == wdev->netdev))
				cfg80211_stop_sched_scan_req(rdev, pos, false);
		}
		rdev->opencount--;
		if (locked)
			wiphy_unlock(&rdev->wiphy);
		break;
	case NETDEV_UP:
		locked = cfg80211_wiphy_lock_if_needed(&rdev->wiphy);
		cfg80211_update_iface_num(rdev, wdev->iftype, 1);
		rdev->opencount++;
		/* power save as the interface asked for it, after any type
		 * change */
		if ((wdev->iftype == NL80211_IFTYPE_STATION ||
		     wdev->iftype == NL80211_IFTYPE_P2P_CLIENT) &&
		    rdev->ops->set_power_mgmt &&
		    rdev->ops->set_power_mgmt(&rdev->wiphy, dev, wdev->ps,
					      wdev->ps_timeout))
			wdev->ps = false;
		if (locked)
			wiphy_unlock(&rdev->wiphy);
		break;
	default:
		break;
	}
}

static struct netdev_notifier cfg80211_netdev_notifier = {
	.fn = cfg80211_netdev_notifier_call,
};

/* ---- a netlink socket went away ---- */

static void cfg80211_netlink_release(int protocol, uint32_t portid)
{
	struct cfg80211_registered_device *rdev;
	struct cfg80211_sched_scan_request *sched_scan_req;

	if (protocol != NETLINK_GENERIC || !portid)
		return;
	rtnl_lock();
	list_for_each_entry(rdev, &cfg80211_rdev_list, list) {
		struct cfg80211_beacon_registration *reg, *tmp;
		struct wireless_dev *wdev;
		bool schedule_destroy = false;
		unsigned long flags;

		wiphy_lock(&rdev->wiphy);
		list_for_each_entry(wdev, &rdev->wiphy.wdev_list, list) {
			cfg80211_mlme_unregister_socket(wdev, portid);
			if (wdev->owner_nlportid == portid) {
				wdev->nl_owner_dead = true;
				schedule_destroy = true;
			} else if (wdev->conn_owner_nlportid == portid) {
				wiphy_work_queue(&rdev->wiphy,
						 &wdev->disconnect_wk);
			}
		}
		list_for_each_entry(sched_scan_req,
				    &rdev->sched_scan_req_list, list) {
			if (sched_scan_req->owner_nlportid == portid) {
				sched_scan_req->nl_owner_dead = true;
				wiphy_work_queue(&rdev->wiphy,
						 &rdev->sched_scan_stop_wk);
			}
		}
		if (rdev->crit_proto_nlportid == portid) {
			rdev->crit_proto_nlportid = 0;
			list_for_each_entry(wdev, &rdev->wiphy.wdev_list, list)
				if (rdev->ops->crit_proto_stop)
					rdev->ops->crit_proto_stop(&rdev->wiphy,
								   wdev);
		}
		wiphy_unlock(&rdev->wiphy);

		spin_lock_irqsave(&rdev->beacon_registrations_lock, flags);
		list_for_each_entry_safe(reg, tmp, &rdev->beacon_registrations,
					 list) {
			if (reg->nlportid == portid) {
				list_del(&reg->list);
				kfree(reg);
				break;
			}
		}
		spin_unlock_irqrestore(&rdev->beacon_registrations_lock, flags);
		if (schedule_destroy)
			queue_work(cfg80211_wq, &rdev->destroy_work);
	}
	rtnl_unlock();
}

static struct netlink_release_notifier cfg80211_netlink_notifier = {
	.fn = cfg80211_netlink_release,
};

/* ---- start-up ---- */

int wl_init_cfg80211(void);
int wl_init_cfg80211(void)
{
	int err;

	if (cfg80211_up)
		return 0;
	cfg80211_wq = alloc_ordered_workqueue("cfg80211", WQ_MEM_RECLAIM);
	if (!cfg80211_wq)
		return -ENOMEM;
	rfkill_core_init();
	cfg80211_sme_init();
	err = regulatory_init();
	if (err)
		return err;
	err = nl80211_init();
	if (err) {
		pr_err("cfg80211: nl80211 family not registered (%d)\n", err);
		return err;
	}
	register_netdevice_notifier(&cfg80211_netdev_notifier);
	netlink_register_release_notifier(&cfg80211_netlink_notifier);
	wl_sysfs_init();
	__atomic_store_n(&netdev_wireless_pre_up, cfg80211_netdev_pre_up,
			 __ATOMIC_RELEASE);
	cfg80211_up = true;
	pr_info("cfg80211: wireless core up (regulatory database %s)\n",
		reg_db_version());
	return 0;
}

/* ---- what /sys shows of the wiphys (wl_sysfs.h) ---- */

static void wl_sysfs_fill(struct cfg80211_registered_device *rdev,
			  struct wl_sysfs_wiphy *out)
{
	struct wiphy *wiphy = &rdev->wiphy;
	struct device *parent = wiphy->dev.parent;

	memset(out, 0, sizeof(*out));
	out->idx = rdev->wiphy_idx;
	strscpy(out->name, wiphy_name(wiphy), sizeof(out->name));
	memcpy(out->perm_addr, wiphy->perm_addr, ETH_ALEN);
	memcpy(out->addr_mask, wiphy->addr_mask, ETH_ALEN);
	for (int i = 0; i < wiphy->n_addresses && i < WL_SYSFS_ADDRS; i++)
		memcpy(out->addresses[i], wiphy->addresses[i].addr, ETH_ALEN);
	out->n_addresses = wiphy->n_addresses < WL_SYSFS_ADDRS ?
				   wiphy->n_addresses :
				   WL_SYSFS_ADDRS;
	/* the PCI function the device sits on, however deep below it */
	while (parent && !dev_is_pci(parent))
		parent = parent->parent;
	out->pci = parent ? parent->wl_pci : NULL;
}

int wl_sysfs_wiphy_next(int after, struct wl_sysfs_wiphy *out)
{
	struct cfg80211_registered_device *rdev, *best = NULL;

	rtnl_lock();
	list_for_each_entry(rdev, &cfg80211_rdev_list, list)
		if (rdev->wiphy_idx > after &&
		    (!best || rdev->wiphy_idx < best->wiphy_idx))
			best = rdev;
	if (best)
		wl_sysfs_fill(best, out);
	rtnl_unlock();
	return best ? 0 : -ENOENT;
}

int wl_sysfs_wiphy_by_idx(int idx, struct wl_sysfs_wiphy *out)
{
	struct cfg80211_registered_device *rdev;

	rtnl_lock();
	rdev = cfg80211_rdev_by_wiphy_idx(idx);
	if (rdev)
		wl_sysfs_fill(rdev, out);
	rtnl_unlock();
	return rdev ? 0 : -ENOENT;
}

int wl_sysfs_wiphy_by_name(const char *name, struct wl_sysfs_wiphy *out)
{
	struct cfg80211_registered_device *rdev;
	int found = 0;

	rtnl_lock();
	list_for_each_entry(rdev, &cfg80211_rdev_list, list)
		if (!strcmp(wiphy_name(&rdev->wiphy), name)) {
			wl_sysfs_fill(rdev, out);
			found = 1;
			break;
		}
	rtnl_unlock();
	return found ? 0 : -ENOENT;
}

int wl_sysfs_wiphy_of_device(const void *dev, char *name, size_t cap)
{
	struct cfg80211_registered_device *rdev;
	int found = 0;

	rtnl_lock();
	list_for_each_entry(rdev, &cfg80211_rdev_list, list)
		if ((const void *)&rdev->wiphy.dev == dev) {
			strscpy(name, wiphy_name(&rdev->wiphy), cap);
			found = 1;
			break;
		}
	rtnl_unlock();
	return found ? 0 : -ENOENT;
}

int wl_sysfs_netdev_wiphy(int ifindex, struct wl_sysfs_wiphy *out)
{
	struct net_device *dev;
	int r = -ENOENT;

	rtnl_lock();
	dev = dev_get_by_index(ifindex);
	if (dev && dev->ieee80211_ptr && dev->ieee80211_ptr->wiphy) {
		wl_sysfs_fill(wiphy_to_rdev(dev->ieee80211_ptr->wiphy), out);
		r = 0;
	}
	if (dev)
		dev_put(dev);
	rtnl_unlock();
	return r;
}

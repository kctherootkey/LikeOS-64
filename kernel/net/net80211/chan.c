/* LikeOS net80211 -- channel contexts.
 *
 * Every link that uses a channel holds a channel context (struct
 * ieee80211_chanctx: the channel definition plus the driver's private
 * data).  Links on compatible channels share one context; the context's
 * width is the widest its users need.  Drivers with real channel context
 * support (iwlwifi mvm/mld, mt76 ...) get add/remove/change_chanctx and
 * assign/unassign_vif_chanctx; drivers that program one channel through
 * config() name the ieee80211_emulate_*_chanctx helpers below as their
 * chanctx ops and see the channel in hw->conf.chandef (with the scanning
 * and remain-on-channel channels taking precedence while those run).
 * Everything here runs under the wiphy lock; the link's chanctx_conf
 * pointer is RCU for the data path.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "ieee80211_i.h"

struct ieee80211_chanctx *
ieee80211_link_get_chanctx(struct ieee80211_link_data *link)
{
	struct ieee80211_chanctx_conf *conf;

	conf = rcu_dereference_protected(link->conf->chanctx_conf,
					 lockdep_is_held(&link->sdata->local->hw.wiphy->mtx));
	if (!conf)
		return NULL;
	return container_of(conf, struct ieee80211_chanctx, conf);
}

static int ieee80211_num_chanctx(struct ieee80211_local *local)
{
	struct ieee80211_chanctx *ctx;
	int n = 0;

	list_for_each_entry(ctx, &local->chanctx_list, list)
		n++;
	return n;
}

static int ieee80211_max_num_channels(struct ieee80211_local *local)
{
	const struct ieee80211_iface_combination *c;
	int i, max = 0;

	if (local->emulate_chanctx)
		return 1;
	for (i = 0; i < local->hw.wiphy->n_iface_combinations; i++) {
		c = &local->hw.wiphy->iface_combinations[i];
		max = max_t(int, max, c->num_different_channels);
	}
	return max ? max : 1;
}

/* ---- the hardware channel of config()-style drivers ---- */

u32 ieee80211_calc_hw_conf_chan(struct ieee80211_local *local,
				struct ieee80211_chanctx_conf *ctx)
{
	struct ieee80211_sub_if_data *sdata;
	struct cfg80211_chan_def chandef = {};
	struct cfg80211_chan_def *oper = NULL;
	enum ieee80211_smps_mode smps_mode = IEEE80211_SMPS_STATIC;
	u32 changed = 0;
	u32 offchannel_flag;
	int power;

	if (!local->emulate_chanctx)
		return 0;
	offchannel_flag = local->hw.conf.flags & IEEE80211_CONF_OFFCHANNEL;

	if (ctx && !WARN_ON(!ctx->def.chan)) {
		oper = &ctx->def;
		if (ctx->rx_chains_static > 1)
			smps_mode = IEEE80211_SMPS_OFF;
		else if (ctx->rx_chains_dynamic > 1)
			smps_mode = IEEE80211_SMPS_DYNAMIC;
	}

	if (local->scan_chandef.chan) {
		chandef = local->scan_chandef;
	} else if (local->tmp_channel) {
		cfg80211_chandef_create(&chandef, local->tmp_channel,
					NL80211_CHAN_NO_HT);
	} else if (oper) {
		chandef = *oper;
	} else {
		chandef = local->dflt_chandef;
	}
	if (WARN_ON(!cfg80211_chandef_valid(&chandef)))
		return 0;

	/* off the operating channel: also when there is none */
	if (!oper || !cfg80211_chandef_identical(&chandef, oper))
		local->hw.conf.flags |= IEEE80211_CONF_OFFCHANNEL;
	else
		local->hw.conf.flags &= ~IEEE80211_CONF_OFFCHANNEL;
	offchannel_flag ^= local->hw.conf.flags & IEEE80211_CONF_OFFCHANNEL;

	/* forced while scanning and on reconfiguration: drivers may
	 * program the channel differently then */
	if (offchannel_flag || local->scanning || local->in_reconfig ||
	    !cfg80211_chandef_identical(&local->hw.conf.chandef, &chandef)) {
		local->hw.conf.chandef = chandef;
		changed |= IEEE80211_CONF_CHANGE_CHANNEL;
	}
	if (!conf_is_ht(&local->hw.conf)) {
		/* mac80211.h documents SMPS mode as static without HT */
		local->hw.conf.smps_mode = IEEE80211_SMPS_STATIC;
	} else if (local->hw.conf.smps_mode != smps_mode) {
		local->hw.conf.smps_mode = smps_mode;
		changed |= IEEE80211_CONF_CHANGE_SMPS;
	}

	/* the TX power: the channel's limit, the user's and every
	 * interface's on a channel */
	power = ieee80211_chandef_max_power(&chandef);
	if (local->user_power_level != IEEE80211_UNSET_POWER_LEVEL)
		power = min(local->user_power_level, power);
	rcu_read_lock();
	list_for_each_entry_rcu(sdata, &local->interfaces, list) {
		if (!rcu_access_pointer(sdata->vif.bss_conf.chanctx_conf))
			continue;
		if (sdata->vif.type == NL80211_IFTYPE_AP_VLAN)
			continue;
		if (sdata->vif.bss_conf.txpower == INT_MIN)
			continue;
		power = min(power, sdata->vif.bss_conf.txpower);
	}
	rcu_read_unlock();
	if (local->hw.conf.power_level != power) {
		changed |= IEEE80211_CONF_CHANGE_POWER;
		local->hw.conf.power_level = power;
	}
	return changed;
}

/* The channel of a config()-style driver, programmed only while the radio
 * runs: the first interface's ieee80211_hw_conf_init takes whatever was
 * set up before (a channel context of the radio's own monitor). */
static int n80211_hw_conf_chan(struct ieee80211_local *local,
			       struct ieee80211_chanctx_conf *ctx)
{
	u32 changed;

	if (!local->open_count)
		return 0;
	changed = ieee80211_calc_hw_conf_chan(local, ctx);
	if (!changed)
		return 0;
	return ieee80211_hw_config(local, changed);
}

/* Program the channel a config()-style driver should be on now. */
int ieee80211_hw_config_channel(struct ieee80211_local *local)
{
	struct ieee80211_chanctx *ctx;

	ctx = list_first_entry_or_null(&local->chanctx_list,
				       struct ieee80211_chanctx, list);
	return n80211_hw_conf_chan(local, ctx ? &ctx->conf : NULL);
}

int ieee80211_emulate_add_chanctx(struct ieee80211_hw *hw,
				  struct ieee80211_chanctx_conf *ctx)
{
	struct ieee80211_local *local = hw_to_local(hw);

	local->hw.conf.radar_enabled = ctx->radar_enabled;
	return n80211_hw_conf_chan(local, ctx);
}
EXPORT_SYMBOL(ieee80211_emulate_add_chanctx);

void ieee80211_emulate_remove_chanctx(struct ieee80211_hw *hw,
				      struct ieee80211_chanctx_conf *ctx)
{
	struct ieee80211_local *local = hw_to_local(hw);

	(void)ctx;
	local->hw.conf.radar_enabled = false;
	n80211_hw_conf_chan(local, NULL);
}
EXPORT_SYMBOL(ieee80211_emulate_remove_chanctx);

void ieee80211_emulate_change_chanctx(struct ieee80211_hw *hw,
				      struct ieee80211_chanctx_conf *ctx,
				      u32 changed)
{
	struct ieee80211_local *local = hw_to_local(hw);

	(void)changed;
	local->hw.conf.radar_enabled = ctx->radar_enabled;
	n80211_hw_conf_chan(local, ctx);
}
EXPORT_SYMBOL(ieee80211_emulate_change_chanctx);

int ieee80211_emulate_switch_vif_chanctx(struct ieee80211_hw *hw,
					 struct ieee80211_vif_chanctx_switch *vifs,
					 int n_vifs,
					 enum ieee80211_chanctx_switch_mode mode)
{
	struct ieee80211_local *local = hw_to_local(hw);

	if (n_vifs <= 0)
		return -EINVAL;
	switch (mode) {
	case CHANCTX_SWMODE_REASSIGN_VIF:
	case CHANCTX_SWMODE_SWAP_CONTEXTS:
		if (WARN_ON(n_vifs > 1))
			return -EOPNOTSUPP;
		local->hw.conf.radar_enabled = vifs[0].new_ctx->radar_enabled;
		n80211_hw_conf_chan(local, vifs[0].new_ctx);
		return 0;
	default:
		return -EOPNOTSUPP;
	}
}
EXPORT_SYMBOL(ieee80211_emulate_switch_vif_chanctx);

/* ---- the width a context's users require (min_def) ----
 * A context's definition is the widest channel its links asked for;
 * min_def is the part of it they really need: a client before its
 * association the whole channel it connects on, an associated client and
 * an AP what their stations use, a monitor the configured width.  Drivers
 * that run the PHY at the needed width (iwlwifi) read min_def; a context
 * without users needs no more than 20 MHz without HT. */

static enum nl80211_chan_width n80211_sta_width(struct sta_info *sta)
{
	const struct ieee80211_link_sta *pub = &sta->sta.deflink;

	switch (pub->bandwidth) {
	case IEEE80211_STA_RX_BW_40:
		return NL80211_CHAN_WIDTH_40;
	case IEEE80211_STA_RX_BW_80:
		return NL80211_CHAN_WIDTH_80;
	case IEEE80211_STA_RX_BW_160:
		return NL80211_CHAN_WIDTH_160;
	case IEEE80211_STA_RX_BW_320:
		return NL80211_CHAN_WIDTH_320;
	case IEEE80211_STA_RX_BW_20:
	default:
		if (!pub->ht_cap.ht_supported && !pub->he_cap.has_he)
			return NL80211_CHAN_WIDTH_20_NOHT;
		return NL80211_CHAN_WIDTH_20;
	}
}

/* the widest station of an interface (of an AP: also of its VLANs) */
static enum nl80211_chan_width
n80211_link_stations_width(struct ieee80211_link_data *link)
{
	struct ieee80211_sub_if_data *sdata = link->sdata;
	enum nl80211_chan_width w = NL80211_CHAN_WIDTH_20_NOHT;
	struct sta_info *sta;

	list_for_each_entry(sta, &sdata->local->sta_list, list) {
		if (sta->sdata != sdata &&
		    !(sta->sdata->bss && sta->sdata->bss == sdata->bss))
			continue;
		w = max(w, n80211_sta_width(sta));
	}
	return w;
}

static enum nl80211_chan_width
n80211_link_required_width(struct ieee80211_link_data *link)
{
	struct ieee80211_sub_if_data *sdata = link->sdata;

	switch (sdata->vif.type) {
	case NL80211_IFTYPE_STATION:
	case NL80211_IFTYPE_P2P_CLIENT:
		/* before the association the AP's station has no
		 * bandwidth yet: the channel's own */
		if (!sdata->vif.cfg.assoc)
			return link->conf->chanreq.oper.width;
		return n80211_link_stations_width(link);
	case NL80211_IFTYPE_AP:
	case NL80211_IFTYPE_AP_VLAN:
		return n80211_link_stations_width(link);
	case NL80211_IFTYPE_MONITOR:
	case NL80211_IFTYPE_ADHOC:
	case NL80211_IFTYPE_MESH_POINT:
	case NL80211_IFTYPE_OCB:
		return link->conf->chanreq.oper.width;
	default:
		/* the narrowest: it never widens the context */
		return NL80211_CHAN_WIDTH_20_NOHT;
	}
}

/* min_def of a context from its assigned links (and the link it is
 * about to be assigned to); IEEE80211_CHANCTX_CHANGE_MIN_DEF when it
 * changed while the driver has the context. */
static u32 n80211_chanctx_min_def(struct ieee80211_local *local,
				  struct ieee80211_chanctx *ctx,
				  struct ieee80211_link_data *rsvd_for)
{
	enum nl80211_chan_width max_bw = NL80211_CHAN_WIDTH_20_NOHT;
	struct ieee80211_conn_settings conn = {
		.mode = IEEE80211_CONN_MODE_EHT,
		.bw_limit = IEEE80211_CONN_BW_LIMIT_320,
	};
	struct ieee80211_sub_if_data *sdata;
	struct cfg80211_chan_def min_def;

	lockdep_assert_wiphy(local->hw.wiphy);
	/* not below 20 MHz channels, and not with radar detection */
	switch (ctx->conf.def.width) {
	case NL80211_CHAN_WIDTH_1:
	case NL80211_CHAN_WIDTH_2:
	case NL80211_CHAN_WIDTH_4:
	case NL80211_CHAN_WIDTH_8:
	case NL80211_CHAN_WIDTH_16:
	case NL80211_CHAN_WIDTH_5:
	case NL80211_CHAN_WIDTH_10:
		ctx->conf.min_def = ctx->conf.def;
		return 0;
	default:
		break;
	}
	if (ctx->conf.radar_enabled) {
		ctx->conf.min_def = ctx->conf.def;
		return 0;
	}
	list_for_each_entry(sdata, &local->interfaces, list) {
		struct ieee80211_link_data *link = &sdata->deflink;

		/* an AP VLAN only shows its AP's context */
		if (sdata->vif.type == NL80211_IFTYPE_AP_VLAN)
			continue;
		if (rcu_access_pointer(link->conf->chanctx_conf) != &ctx->conf)
			continue;
		max_bw = max(max_bw, n80211_link_required_width(link));
	}
	if (rsvd_for) {
		if (rsvd_for->sdata ==
		    rcu_access_pointer(local->monitor_sdata))
			max_bw = max(max_bw, ctx->conf.def.width);
		else
			max_bw = max(max_bw,
				     n80211_link_required_width(rsvd_for));
	}
	/* the radio's own monitor: the configured width */
	sdata = rcu_dereference_protected(local->monitor_sdata,
					  lockdep_is_held(&local->hw.wiphy->mtx));
	if (sdata &&
	    rcu_access_pointer(sdata->deflink.conf->chanctx_conf) == &ctx->conf)
		max_bw = max(max_bw, ctx->conf.def.width);

	min_def = ctx->conf.def;
	while (min_def.width > max_bw)
		ieee80211_chandef_downgrade_n80211(&min_def, &conn);
	if (cfg80211_chandef_identical(&ctx->conf.min_def, &min_def))
		return 0;
	ctx->conf.min_def = min_def;
	if (!ctx->driver_present)
		return 0;
	return IEEE80211_CHANCTX_CHANGE_MIN_DEF;
}

static void n80211_recalc_chanctx_min_def(struct ieee80211_local *local,
					  struct ieee80211_chanctx *ctx,
					  struct ieee80211_link_data *rsvd_for)
{
	u32 changed;

	if (cfg80211_chandef_is_s1g(&ctx->conf.def))
		return;
	changed = n80211_chanctx_min_def(local, ctx, rsvd_for);
	if (changed)
		drv_change_chanctx(local, ctx, changed);
}

void ieee80211_recalc_chanctx_min_def(struct ieee80211_local *local,
				      struct ieee80211_chanctx *ctx)
{
	n80211_recalc_chanctx_min_def(local, ctx, NULL);
}

/* The context of an interface's link after its stations changed. */
void ieee80211_recalc_min_chandef(struct ieee80211_sub_if_data *sdata)
{
	struct ieee80211_chanctx *ctx;

	lockdep_assert_wiphy(sdata->local->hw.wiphy);
	/* an AP VLAN's stations count for its AP's context */
	sdata = n80211_vlan_ap(sdata);
	ctx = ieee80211_link_get_chanctx(&sdata->deflink);
	if (ctx)
		ieee80211_recalc_chanctx_min_def(sdata->local, ctx);
}

/* ---- contexts ---- */

/* The width the users of a context need: the widest compatible one. */
static void ieee80211_chanctx_recalc_def(struct ieee80211_local *local,
					 struct ieee80211_chanctx *ctx,
					 const struct ieee80211_chan_req *extra,
					 struct ieee80211_link_data *skip)
{
	struct ieee80211_sub_if_data *sdata;
	struct ieee80211_chan_req req = { };
	bool first = true;
	u32 changed;

	if (extra) {
		req = *extra;
		first = false;
	}
	list_for_each_entry(sdata, &local->interfaces, list) {
		struct ieee80211_link_data *link = &sdata->deflink;
		const struct cfg80211_chan_def *compat;

		if (link == skip)
			continue;
		/* an AP VLAN only shows its AP's context */
		if (sdata->vif.type == NL80211_IFTYPE_AP_VLAN)
			continue;
		if (rcu_access_pointer(link->conf->chanctx_conf) != &ctx->conf)
			continue;
		if (first) {
			req = link->chanreq;
			first = false;
			continue;
		}
		compat = cfg80211_chandef_compatible(&req.oper,
						     &link->chanreq.oper);
		if (compat)
			req.oper = *compat;
	}
	{
		struct ieee80211_sub_if_data *mon;

		mon = rcu_dereference_protected(local->monitor_sdata, 1);
		if (mon && rcu_access_pointer(mon->deflink.conf->chanctx_conf) ==
				   &ctx->conf && first) {
			req = local->monitor_chanreq;
			first = false;
		}
	}
	if (first)
		return; /* no users: keep the old definition */
	if (cfg80211_chandef_identical(&ctx->conf.def, &req.oper)) {
		n80211_recalc_chanctx_min_def(local, ctx, NULL);
		return;
	}
	ctx->conf.def = req.oper;
	ctx->conf.ap = req.ap;
	ctx->req = req;
	/* the needed width may have changed with it */
	changed = IEEE80211_CHANCTX_CHANGE_WIDTH |
		  n80211_chanctx_min_def(local, ctx, NULL);
	if (ctx->driver_present)
		drv_change_chanctx(local, ctx, changed);
}

void ieee80211_recalc_chanctx_chantype(struct ieee80211_local *local,
				       struct ieee80211_chanctx *ctx)
{
	lockdep_assert_wiphy(local->hw.wiphy);
	ieee80211_chanctx_recalc_def(local, ctx, NULL, NULL);
}

static struct ieee80211_chanctx *
ieee80211_find_chanctx(struct ieee80211_local *local,
		       const struct ieee80211_chan_req *chanreq,
		       enum ieee80211_chanctx_mode mode)
{
	struct ieee80211_chanctx *ctx;

	if (mode == IEEE80211_CHANCTX_EXCLUSIVE)
		return NULL;
	list_for_each_entry(ctx, &local->chanctx_list, list) {
		const struct cfg80211_chan_def *compat;

		if (ctx->mode == IEEE80211_CHANCTX_EXCLUSIVE)
			continue;
		compat = cfg80211_chandef_compatible(&ctx->conf.def,
						     &chanreq->oper);
		if (!compat)
			continue;
		return ctx;
	}
	return NULL;
}

static struct ieee80211_chanctx *
ieee80211_alloc_chanctx(struct ieee80211_local *local,
			const struct ieee80211_chan_req *chanreq,
			enum ieee80211_chanctx_mode mode)
{
	struct ieee80211_chanctx *ctx;

	ctx = kzalloc(sizeof(*ctx) + local->hw.chanctx_data_size, GFP_KERNEL);
	if (!ctx)
		return NULL;
	ctx->conf.def = chanreq->oper;
	ctx->conf.ap = chanreq->ap;
	ctx->conf.rx_chains_static = 1;
	ctx->conf.rx_chains_dynamic = 1;
	ctx->conf.radar_enabled = false;
	ctx->conf.radio_idx = -1;
	ctx->mode = mode;
	ctx->req = *chanreq;
	/* no users yet: the driver adds it at the narrowest width and
	 * widens it for the link it is assigned to */
	n80211_chanctx_min_def(local, ctx, NULL);
	return ctx;
}

static struct ieee80211_chanctx *
ieee80211_new_chanctx(struct ieee80211_local *local,
		      const struct ieee80211_chan_req *chanreq,
		      enum ieee80211_chanctx_mode mode)
{
	struct ieee80211_chanctx *ctx;
	u32 changed;
	int err;

	lockdep_assert_wiphy(local->hw.wiphy);
	if (ieee80211_num_chanctx(local) >= ieee80211_max_num_channels(local))
		return ERR_PTR(-EBUSY);
	ctx = ieee80211_alloc_chanctx(local, chanreq, mode);
	if (!ctx)
		return ERR_PTR(-ENOMEM);
	/* the radio leaves idle before it gets a channel: some drivers
	 * power up only then */
	changed = ieee80211_idle_off(local);
	if (changed)
		ieee80211_hw_config(local, changed);
	err = drv_add_chanctx(local, ctx);
	if (err) {
		ieee80211_recalc_idle(local);
		kfree(ctx);
		return ERR_PTR(err);
	}
	list_add_rcu(&ctx->list, &local->chanctx_list);
	return ctx;
}

static void ieee80211_free_chanctx(struct ieee80211_local *local,
				   struct ieee80211_chanctx *ctx)
{
	lockdep_assert_wiphy(local->hw.wiphy);
	WARN_ON_ONCE(ctx->refcount != 0);
	list_del_rcu(&ctx->list);
	if (ctx->driver_present)
		drv_remove_chanctx(local, ctx);
	kfree_rcu(ctx, rcu_head);
	ieee80211_recalc_idle(local);
}

static int ieee80211_assign_link_chanctx(struct ieee80211_link_data *link,
					 struct ieee80211_chanctx *new_ctx)
{
	struct ieee80211_sub_if_data *sdata = link->sdata;
	struct ieee80211_local *local = sdata->local;
	struct ieee80211_chanctx *curr_ctx;
	bool new_idle;
	int ret = 0;

	curr_ctx = ieee80211_link_get_chanctx(link);
	if (curr_ctx == new_ctx)
		return 0;
	if (curr_ctx) {
		drv_unassign_vif_chanctx(local, sdata, link->conf, curr_ctx);
		curr_ctx->refcount--;
	}
	if (new_ctx) {
		/* the width the link needs, before the driver binds it */
		n80211_recalc_chanctx_min_def(local, new_ctx, link);
		/* the driver must see the channel before the vif uses it */
		ret = drv_assign_vif_chanctx(local, sdata, link->conf, new_ctx);
		if (ret)
			goto out;
		new_ctx->refcount++;
	}
out:
	rcu_assign_pointer(link->conf->chanctx_conf,
			   ret || !new_ctx ? NULL : &new_ctx->conf);
	if (curr_ctx) {
		if (curr_ctx->refcount == 0) {
			ieee80211_free_chanctx(local, curr_ctx);
		} else {
			ieee80211_recalc_chanctx_chantype(local, curr_ctx);
			ieee80211_recalc_smps_chanctx(local, curr_ctx);
			ieee80211_recalc_chanctx_min_def(local, curr_ctx);
		}
	}
	if (new_ctx && !ret) {
		ieee80211_recalc_txpower(link, false);
		ieee80211_recalc_chanctx_min_def(local, new_ctx);
	}

	/* the interface is idle while no running interface of the radio
	 * uses a channel */
	if (rcu_access_pointer(link->conf->chanctx_conf)) {
		new_idle = false;
	} else {
		struct ieee80211_sub_if_data *iter;

		new_idle = true;
		list_for_each_entry(iter, &local->interfaces, list) {
			if (!ieee80211_sdata_running(iter))
				continue;
			if (rcu_access_pointer(iter->deflink.conf->chanctx_conf)) {
				new_idle = false;
				break;
			}
		}
	}
	if (new_idle != sdata->vif.cfg.idle) {
		sdata->vif.cfg.idle = new_idle;
		if (sdata->vif.type != NL80211_IFTYPE_P2P_DEVICE &&
		    sdata->vif.type != NL80211_IFTYPE_MONITOR)
			ieee80211_vif_cfg_change_notify(sdata, BSS_CHANGED_IDLE);
	}
	return ret;
}

/* The link's channel request, in the link and in its configuration (and
 * in the configuration of an AP's VLANs). */
static void n80211_link_update_chanreq(struct ieee80211_link_data *link,
				       const struct ieee80211_chan_req *chanreq)
{
	struct ieee80211_sub_if_data *sdata = link->sdata;
	struct ieee80211_sub_if_data *vlan;

	link->chanreq = *chanreq;
	link->conf->chanreq = *chanreq;
	if (sdata->vif.type != NL80211_IFTYPE_AP)
		return;
	list_for_each_entry(vlan, &sdata->u.ap.vlans, u.vlan.list)
		vlan->vif.bss_conf.chanreq = *chanreq;
}

int ieee80211_link_use_channel(struct ieee80211_link_data *link,
			       const struct ieee80211_chan_req *chanreq,
			       enum ieee80211_chanctx_mode mode)
{
	struct ieee80211_sub_if_data *sdata = link->sdata;
	struct ieee80211_local *local = sdata->local;
	struct ieee80211_chanctx *ctx;
	int ret;

	lockdep_assert_wiphy(local->hw.wiphy);
	if (!chanreq->oper.chan ||
	    !cfg80211_chandef_valid(&chanreq->oper))
		return -EINVAL;

	ieee80211_link_release_channel(link);
	ctx = ieee80211_find_chanctx(local, chanreq, mode);
	if (ctx) {
		/* widen the shared context first if needed */
		ieee80211_chanctx_recalc_def(local, ctx, chanreq, NULL);
	} else {
		ctx = ieee80211_new_chanctx(local, chanreq, mode);
	}
	if (IS_ERR(ctx))
		return PTR_ERR(ctx);
	/* the link's channel is in its configuration before the driver
	 * binds the link to the context (it builds its link from it) */
	n80211_link_update_chanreq(link, chanreq);
	ret = ieee80211_assign_link_chanctx(link, ctx);
	if (ret) {
		/* if assign fails refcount stays the same */
		if (ctx->refcount == 0)
			ieee80211_free_chanctx(local, ctx);
		return ret;
	}
	ieee80211_recalc_chanctx_chantype(local, ctx);
	/* the RX chains the links of the context need (ps.c) */
	ieee80211_recalc_smps_chanctx(local, ctx);
	return 0;
}

void ieee80211_link_release_channel(struct ieee80211_link_data *link)
{
	struct ieee80211_sub_if_data *sdata = link->sdata;

	lockdep_assert_wiphy(sdata->local->hw.wiphy);
	if (rcu_access_pointer(link->conf->chanctx_conf))
		ieee80211_assign_link_chanctx(link, NULL);
}

int ieee80211_link_change_chanreq(struct ieee80211_link_data *link,
				  const struct ieee80211_chan_req *chanreq,
				  u64 *changed)
{
	struct ieee80211_sub_if_data *sdata = link->sdata;
	struct ieee80211_local *local = sdata->local;
	struct ieee80211_chanctx *ctx;
	const struct cfg80211_chan_def *compat;

	lockdep_assert_wiphy(local->hw.wiphy);
	ctx = ieee80211_link_get_chanctx(link);
	if (!ctx)
		return -EINVAL;
	if (cfg80211_chandef_identical(&link->chanreq.oper, &chanreq->oper))
		return 0;
	if (ctx->refcount > 1) {
		compat = cfg80211_chandef_compatible(&ctx->conf.def,
						     &chanreq->oper);
		if (!compat)
			return -EINVAL;
	}
	n80211_link_update_chanreq(link, chanreq);
	ieee80211_recalc_chanctx_chantype(local, ctx);
	*changed |= BSS_CHANGED_BANDWIDTH;
	return 0;
}

void ieee80211_reconfig_chanctxs(struct ieee80211_local *local)
{
	struct ieee80211_chanctx *ctx;

	lockdep_assert_wiphy(local->hw.wiphy);
	list_for_each_entry(ctx, &local->chanctx_list, list) {
		ctx->driver_present = false;
		WARN_ON(drv_add_chanctx(local, ctx));
	}
}

/* ---- iterators for drivers ---- */

void ieee80211_iter_chan_contexts_atomic(struct ieee80211_hw *hw,
					 void (*iter)(struct ieee80211_hw *hw,
						      struct ieee80211_chanctx_conf *chanctx_conf,
						      void *data),
					 void *iter_data)
{
	struct ieee80211_local *local = hw_to_local(hw);
	struct ieee80211_chanctx *ctx;

	rcu_read_lock();
	list_for_each_entry_rcu(ctx, &local->chanctx_list, list)
		if (ctx->driver_present)
			iter(hw, &ctx->conf, iter_data);
	rcu_read_unlock();
}
EXPORT_SYMBOL_GPL(ieee80211_iter_chan_contexts_atomic);

void ieee80211_iter_chan_contexts_mtx(struct ieee80211_hw *hw,
				      void (*iter)(struct ieee80211_hw *hw,
						   struct ieee80211_chanctx_conf *chanctx_conf,
						   void *data),
				      void *iter_data)
{
	struct ieee80211_local *local = hw_to_local(hw);
	struct ieee80211_chanctx *ctx;

	lockdep_assert_wiphy(hw->wiphy);
	list_for_each_entry(ctx, &local->chanctx_list, list)
		if (ctx->driver_present)
			iter(hw, &ctx->conf, iter_data);
}
EXPORT_SYMBOL_GPL(ieee80211_iter_chan_contexts_mtx);

/* LikeOS net80211 -- driver interface functions of features this stack
 * does not offer: an AP channel switch / BSS color change and DFS
 * operation (no CAC, no radar channels for an AP), TDLS links (a driver's
 * teardown request goes to user space), NAN, multi-link operation (MLO is
 * not announced, main.c), P2P NoA and HE OMI.  They exist so that every
 * driver links; each fails cleanly (NULL/-EOPNOTSUPP) and warns once
 * where a driver would otherwise misbehave.  AP mode: ap.c, power save:
 * ps.c, A-MPDU transmit sessions: agg_tx.c.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "ieee80211_i.h"

#define N80211_UNSUPPORTED(what) \
	WARN_ONCE(1, "net80211: %s is not supported yet\n", what)

void ieee80211_csa_finish(struct ieee80211_vif *vif, unsigned int link_id)
{
	(void)vif;
	(void)link_id;
	N80211_UNSUPPORTED("AP channel switch");
}
EXPORT_SYMBOL(ieee80211_csa_finish);

void ieee80211_color_change_finish(struct ieee80211_vif *vif, u8 link_id)
{
	(void)vif;
	(void)link_id;
}
EXPORT_SYMBOL_GPL(ieee80211_color_change_finish);

void ieee80211_obss_color_collision_notify(struct ieee80211_vif *vif,
					   u64 color_bitmap, u8 link_id)
{
	(void)vif;
	(void)color_bitmap;
	(void)link_id;
}
EXPORT_SYMBOL_GPL(ieee80211_obss_color_collision_notify);

void ieee80211_radar_detected(struct ieee80211_hw *hw,
			      struct ieee80211_chanctx_conf *chanctx_conf)
{
	(void)chanctx_conf;
	/* no DFS operation here: nothing radiates on radar channels */
	wiphy_info(hw->wiphy, "radar detected (no DFS operation active)\n");
}
EXPORT_SYMBOL(ieee80211_radar_detected);

/* ---- TDLS ---- */

void ieee80211_tdls_oper_request(struct ieee80211_vif *vif, const u8 *peer,
				 enum nl80211_tdls_operation oper,
				 u16 reason_code, gfp_t gfp)
{
	struct ieee80211_sub_if_data *sdata = vif_to_sdata(vif);

	/* no TDLS links are set up here; a driver's request (a teardown)
	 * still reaches user space, which owns TDLS */
	if (vif->type != NL80211_IFTYPE_STATION || !sdata->dev)
		return;
	cfg80211_tdls_oper_request(sdata->dev, peer, oper, reason_code, gfp);
}
EXPORT_SYMBOL(ieee80211_tdls_oper_request);

/* ---- NAN ---- */

void ieee80211_nan_func_match(struct ieee80211_vif *vif,
			      struct cfg80211_nan_match_params *match,
			      gfp_t gfp)
{
	(void)vif;
	(void)match;
	(void)gfp;
}
EXPORT_SYMBOL(ieee80211_nan_func_match);

void ieee80211_nan_func_terminated(struct ieee80211_vif *vif, u8 inst_id,
				   enum nl80211_nan_func_term_reason reason,
				   gfp_t gfp)
{
	(void)vif;
	(void)inst_id;
	(void)reason;
	(void)gfp;
}
EXPORT_SYMBOL(ieee80211_nan_func_terminated);

void ieee80211_nan_cluster_joined(struct ieee80211_vif *vif,
				  const u8 *cluster_id, bool new_cluster,
				  gfp_t gfp)
{
	(void)vif;
	(void)cluster_id;
	(void)new_cluster;
	(void)gfp;
}
EXPORT_SYMBOL(ieee80211_nan_cluster_joined);

void ieee80211_nan_sched_update_done(struct ieee80211_vif *vif)
{
	(void)vif;
}
EXPORT_SYMBOL(ieee80211_nan_sched_update_done);

bool ieee80211_nan_try_evacuate(struct ieee80211_hw *hw,
				struct ieee80211_chanctx_conf *conf)
{
	(void)hw;
	(void)conf;
	return false;
}
EXPORT_SYMBOL(ieee80211_nan_try_evacuate);

bool ieee80211_vif_nan_started(struct ieee80211_vif *vif)
{
	(void)vif;
	return false;
}
EXPORT_SYMBOL(ieee80211_vif_nan_started);

/* ---- multi-link operation ---- */

int ieee80211_set_active_links(struct ieee80211_vif *vif, u16 active_links)
{
	(void)vif;
	(void)active_links;
	return -EOPNOTSUPP;
}
EXPORT_SYMBOL_GPL(ieee80211_set_active_links);

void ieee80211_set_active_links_async(struct ieee80211_vif *vif,
				      u16 active_links)
{
	(void)vif;
	(void)active_links;
}
EXPORT_SYMBOL_GPL(ieee80211_set_active_links_async);

void ieee80211_send_teardown_neg_ttlm(struct ieee80211_vif *vif)
{
	(void)vif;
}
EXPORT_SYMBOL(ieee80211_send_teardown_neg_ttlm);

/* ---- P2P ---- */

int ieee80211_parse_p2p_noa(const struct ieee80211_p2p_noa_attr *attr,
			    struct ieee80211_noa_data *data, u32 tsf)
{
	(void)attr;
	(void)tsf;
	memset(data, 0, sizeof(*data));
	return 0;
}
EXPORT_SYMBOL(ieee80211_parse_p2p_noa);

void ieee80211_update_p2p_noa(struct ieee80211_noa_data *data, u32 tsf)
{
	(void)data;
	(void)tsf;
}
EXPORT_SYMBOL(ieee80211_update_p2p_noa);

/* ---- operating mode indication (HE OMI) ---- */

bool ieee80211_prepare_rx_omi_bw(struct ieee80211_link_sta *link_sta,
				 enum ieee80211_sta_rx_bandwidth bw)
{
	(void)link_sta;
	(void)bw;
	return false;
}
EXPORT_SYMBOL_GPL(ieee80211_prepare_rx_omi_bw);

void ieee80211_finalize_rx_omi_bw(struct ieee80211_link_sta *link_sta)
{
	(void)link_sta;
}
EXPORT_SYMBOL_GPL(ieee80211_finalize_rx_omi_bw);

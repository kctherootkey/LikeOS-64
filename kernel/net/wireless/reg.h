/* LikeOS wireless core -- regulatory: internal interface.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef LIKEOS_NET_WIRELESS_REG_H
#define LIKEOS_NET_WIRELESS_REG_H

#include "core.h"

int regulatory_init(void);
const char *reg_db_version(void);

/* The current global domain (RCU; rtnl or rcu_read_lock). */
const struct ieee80211_regdomain *get_cfg80211_regdom(void);
/* The last request processed (rtnl or reg mutex held for a stable copy). */
void reg_get_last_request(struct regulatory_request *out);
bool reg_is_valid_request(const char *alpha2);
bool reg_last_request_cell_base(void);
enum nl80211_dfs_regions reg_get_dfs_region(struct wiphy *wiphy);
bool is_world_regdom(const char *alpha2);

/* rtnl held, wiphy lock held */
void wiphy_regulatory_register(struct wiphy *wiphy);
void wiphy_regulatory_post_register(struct wiphy *wiphy);
/* rtnl held */
void wiphy_regulatory_deregister(struct wiphy *wiphy);

/* user space (nl80211 REQ_SET_REG, RELOAD_REGDB, SET_REG); rtnl held */
int regulatory_hint_user(const char *alpha2,
			 enum nl80211_user_reg_hint_type user_reg_hint_type);
int regulatory_hint_indoor(bool is_indoor, u32 portid);
void regulatory_netlink_notify(u32 portid);
int reg_reload_regdb(void);
int reg_set_rd_user(const struct ieee80211_regdomain *rd);

/* the SME: country IE of the AP we joined, and its loss */
void regulatory_hint_country_ie(struct wiphy *wiphy, enum nl80211_band band,
				const u8 *country_ie, u8 country_ie_len);
void regulatory_hint_disconnect(void);
/* a beacon seen on `beacon_chan' (any context) */
int regulatory_hint_found_beacon(struct wiphy *wiphy,
				 struct ieee80211_channel *beacon_chan,
				 gfp_t gfp);

/* Enforcement after a change of what is allowed: REG_ENFORCE_GRACE_MS
 * after the last change (any context), every interface whose channel is
 * no longer usable leaves it (stops beaconing, leaves its IBSS, mesh or
 * OCB network, disconnects). */
void reg_check_channels(void);
/* the per-wiphy check (wiphy work, wiphy lock held) */
void reg_leave_invalid_chans_wk(struct wiphy *wiphy, struct wiphy_work *work);
/* NAN interfaces are stopped from a work of their own (rtnl) */
void reg_leave_invalid_nan_wk(struct work_struct *work);
/* operation on indoor-only channels allowed (user space says indoor) */
bool regulatory_indoor_allowed(void);
/* the UNII band of a 5/6 GHz frequency (MHz), -EINVAL outside them */
int cfg80211_get_unii(int freq);

/* helpers for nl80211 */
int reg_query_regdb_rules(const char *alpha2,
			  struct ieee80211_regdomain **out);
bool reg_dfs_domain_same(struct wiphy *wiphy1, struct wiphy *wiphy2);
unsigned int reg_get_max_bandwidth(const struct ieee80211_regdomain *rd,
				   const struct ieee80211_reg_rule *rule);
const struct ieee80211_reg_rule *
freq_reg_info_regd(u32 center_freq, const struct ieee80211_regdomain *regd,
		   u32 bw);
struct ieee80211_regdomain *reg_copy_regd(const struct ieee80211_regdomain *src);
bool reg_is_valid_rd(const struct ieee80211_regdomain *rd);

#endif /* LIKEOS_NET_WIRELESS_REG_H */

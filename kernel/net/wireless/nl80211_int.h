/* LikeOS wireless core -- nl80211 internals shared by nl80211.c (the
 * family, policies, wiphy/interface/regulatory commands), nl80211_cmd.c
 * (scan, connection, keys, stations, access point, frames, the rest) and
 * nl80211_ev.c (events).
 *
 * Command locking (pre_doit/post_doit): rtnl is taken to resolve the
 * wiphy/interface the request names, then the wiphy lock (held until
 * post_doit), and rtnl is released again unless the command has
 * NL80211_FLAG_NEED_RTNL.  Dumps resolve their target the same way at each
 * batch.  Every set command needs a privileged sender (GENL_ADMIN_PERM /
 * GENL_UNS_ADMIN_PERM).  Commands whose request carries secrets
 * (NL80211_FLAG_CLEAR_SKB) have the request wiped after processing.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef LIKEOS_NET_WIRELESS_NL80211_INT_H
#define LIKEOS_NET_WIRELESS_NL80211_INT_H

#include "core.h"
#include "reg.h"
#include "nl80211_events.h"

/* the family's multicast groups (indexes into nl80211_mcgrps) */
enum nl80211_multicast_groups {
	NL80211_MCGRP_CONFIG,
	NL80211_MCGRP_SCAN,
	NL80211_MCGRP_REGULATORY,
	NL80211_MCGRP_MLME,
	NL80211_MCGRP_VENDOR,
	NL80211_MCGRP_NAN,
	NL80211_MCGRP_TESTMODE, /* keep last */
};

/* internal_flags of the commands */
#define NL80211_FLAG_NEED_WIPHY 0x01
#define NL80211_FLAG_NEED_NETDEV 0x02
#define NL80211_FLAG_NEED_RTNL 0x04
#define NL80211_FLAG_CHECK_NETDEV_UP 0x08
#define NL80211_FLAG_NEED_NETDEV_UP \
	(NL80211_FLAG_NEED_NETDEV | NL80211_FLAG_CHECK_NETDEV_UP)
#define NL80211_FLAG_NEED_WDEV 0x10
#define NL80211_FLAG_NEED_WDEV_UP \
	(NL80211_FLAG_NEED_WDEV | NL80211_FLAG_CHECK_NETDEV_UP)
#define NL80211_FLAG_NO_WIPHY_MTX 0x20
#define NL80211_FLAG_MLO_VALID_LINK_ID 0x40
#define NL80211_FLAG_CLEAR_SKB 0x80

extern struct genl_family nl80211_fam;
extern const struct nla_policy nl80211_policy[NUM_NL80211_ATTR];
extern const struct nla_policy nl80211_key_default_policy[NUM_NL80211_KEY_DEFAULT_TYPES];
extern const struct nla_policy nl80211_key_policy[NL80211_KEY_MAX + 1];
extern const struct nla_policy nl80211_txq_params_policy[NL80211_TXQ_ATTR_MAX + 1];
extern const struct nla_policy nl80211_txattr_policy[NL80211_TXRATE_MAX + 1];
extern const struct nla_policy nl80211_attr_cqm_policy[NL80211_ATTR_CQM_MAX + 1];
extern const struct nla_policy nl80211_rekey_policy[NUM_NL80211_REKEY_DATA];
extern const struct nla_policy nl80211_match_policy[NL80211_SCHED_SCAN_MATCH_ATTR_MAX + 1];
extern const struct nla_policy nl80211_plan_policy[NL80211_SCHED_SCAN_PLAN_MAX + 1];
extern const struct nla_policy nl80211_bss_select_policy[NL80211_BSS_SELECT_ATTR_MAX + 1];
extern const struct nla_policy sta_flags_policy[NL80211_STA_FLAG_MAX + 1];
extern const struct nla_policy nl80211_sta_wme_policy[NL80211_STA_WME_MAX + 1];
struct ieee80211_channel *nl80211_get_valid_chan(struct wiphy *wiphy, u32 freq);

/* the wireless device id user space sees */
static inline u64 wdev_id(struct wireless_dev *wdev)
{
	return (u64)wdev->identifier |
	       ((u64)wiphy_to_rdev(wdev->wiphy)->wiphy_idx << 32);
}

/* rtnl held */
struct wireless_dev *__cfg80211_wdev_from_attrs(struct cfg80211_registered_device *rdev,
						struct nlattr **attrs);
struct cfg80211_registered_device *__cfg80211_rdev_from_attrs(struct nlattr **attrs);

/* For dumps of one interface: resolve (first batch) or find again (the
 * next ones) the device named by the request; returns with the wiphy
 * locked. */
int nl80211_prepare_wdev_dump(struct netlink_callback *cb,
			      struct cfg80211_registered_device **rdev,
			      struct wireless_dev **wdev);

/* helpers of the message builders */
void *nl80211hdr_put(sk_buff_t *skb, u32 portid, u32 seq, int flags, u8 cmd);
int nl80211_put_iftypes(sk_buff_t *msg, u32 attr, u16 ifmodes);
bool nl80211_put_sta_rate(sk_buff_t *msg, struct rate_info *info, int attr);
bool nl80211_put_txq_stats(sk_buff_t *msg, struct cfg80211_txq_stats *txqstats,
			   int attr);
bool nl80211_put_signal(sk_buff_t *msg, u8 mask, s8 *signal, int id);
int nl80211_send_station(sk_buff_t *msg, u32 cmd, u32 portid, u32 seq,
			 int flags, struct cfg80211_registered_device *rdev,
			 struct net_device *dev, const u8 *mac_addr,
			 struct station_info *sinfo, bool link_stats);
int nl80211_put_regdom(const struct ieee80211_regdomain *regdom,
		       sk_buff_t *msg);
int nl80211_link_id(struct nlattr **attrs);
int nl80211_link_id_or_invalid(struct nlattr **attrs);

/* parsing helpers */
int nl80211_parse_chandef(struct cfg80211_registered_device *rdev,
			  struct genl_info *info,
			  struct cfg80211_chan_def *chandef);
int nl80211_parse_key(struct genl_info *info, struct key_params *k_params,
		      int *idx, bool *def, bool *defmgmt, bool *defbeacon,
		      bool *def_uni, bool *def_multi, int *type);
int nl80211_crypto_settings(struct cfg80211_registered_device *rdev,
			    struct genl_info *info,
			    struct cfg80211_crypto_settings *settings,
			    int cipher_limit);
bool nl80211_valid_auth_type(struct cfg80211_registered_device *rdev,
			     enum nl80211_auth_type auth_type,
			     enum nl80211_commands cmd);
struct cfg80211_cached_keys *nl80211_parse_connkeys(struct cfg80211_registered_device *rdev,
						    struct genl_info *info,
						    bool *no_ht);

/* the command handlers of nl80211_cmd.c */
int nl80211_trigger_scan(sk_buff_t *skb, struct genl_info *info);
int nl80211_abort_scan(sk_buff_t *skb, struct genl_info *info);
int nl80211_dump_scan(sk_buff_t *skb, struct netlink_callback *cb);
int nl80211_start_sched_scan(sk_buff_t *skb, struct genl_info *info);
int nl80211_stop_sched_scan(sk_buff_t *skb, struct genl_info *info);
int nl80211_authenticate(sk_buff_t *skb, struct genl_info *info);
int nl80211_associate(sk_buff_t *skb, struct genl_info *info);
int nl80211_deauthenticate(sk_buff_t *skb, struct genl_info *info);
int nl80211_disassociate(sk_buff_t *skb, struct genl_info *info);
int nl80211_connect(sk_buff_t *skb, struct genl_info *info);
int nl80211_update_connect_params(sk_buff_t *skb, struct genl_info *info);
int nl80211_disconnect(sk_buff_t *skb, struct genl_info *info);
int nl80211_join_ibss(sk_buff_t *skb, struct genl_info *info);
int nl80211_leave_ibss(sk_buff_t *skb, struct genl_info *info);
int nl80211_get_key(sk_buff_t *skb, struct genl_info *info);
int nl80211_set_key(sk_buff_t *skb, struct genl_info *info);
int nl80211_new_key(sk_buff_t *skb, struct genl_info *info);
int nl80211_del_key(sk_buff_t *skb, struct genl_info *info);
int nl80211_get_station(sk_buff_t *skb, struct genl_info *info);
int nl80211_dump_station(sk_buff_t *skb, struct netlink_callback *cb);
int nl80211_set_station(sk_buff_t *skb, struct genl_info *info);
int nl80211_new_station(sk_buff_t *skb, struct genl_info *info);
int nl80211_del_station(sk_buff_t *skb, struct genl_info *info);
int nl80211_start_ap(sk_buff_t *skb, struct genl_info *info);
int nl80211_set_beacon(sk_buff_t *skb, struct genl_info *info);
int nl80211_stop_ap(sk_buff_t *skb, struct genl_info *info);
int nl80211_set_bss(sk_buff_t *skb, struct genl_info *info);
int nl80211_set_mac_acl(sk_buff_t *skb, struct genl_info *info);
int nl80211_probe_client(sk_buff_t *skb, struct genl_info *info);
int nl80211_register_unexpected_frame(sk_buff_t *skb, struct genl_info *info);
int nl80211_register_beacons(sk_buff_t *skb, struct genl_info *info);
int nl80211_register_mgmt(sk_buff_t *skb, struct genl_info *info);
int nl80211_tx_mgmt(sk_buff_t *skb, struct genl_info *info);
int nl80211_tx_mgmt_cancel_wait(sk_buff_t *skb, struct genl_info *info);
int nl80211_tx_control_port(sk_buff_t *skb, struct genl_info *info);
int nl80211_remain_on_channel(sk_buff_t *skb, struct genl_info *info);
int nl80211_cancel_remain_on_channel(sk_buff_t *skb, struct genl_info *info);
int nl80211_set_power_save(sk_buff_t *skb, struct genl_info *info);
int nl80211_get_power_save(sk_buff_t *skb, struct genl_info *info);
int nl80211_set_cqm(sk_buff_t *skb, struct genl_info *info);
int nl80211_set_rekey_data(sk_buff_t *skb, struct genl_info *info);
int nl80211_setdel_pmksa(sk_buff_t *skb, struct genl_info *info);
int nl80211_flush_pmksa(sk_buff_t *skb, struct genl_info *info);
int nl80211_set_pmk(sk_buff_t *skb, struct genl_info *info);
int nl80211_del_pmk(sk_buff_t *skb, struct genl_info *info);
int nl80211_external_auth(sk_buff_t *skb, struct genl_info *info);
int nl80211_set_qos_map(sk_buff_t *skb, struct genl_info *info);
int nl80211_set_tx_bitrate_mask(sk_buff_t *skb, struct genl_info *info);
int nl80211_set_mcast_rate(sk_buff_t *skb, struct genl_info *info);
int nl80211_set_multicast_to_unicast(sk_buff_t *skb, struct genl_info *info);
int nl80211_update_ft_ies(sk_buff_t *skb, struct genl_info *info);
int nl80211_crit_protocol_start(sk_buff_t *skb, struct genl_info *info);
int nl80211_crit_protocol_stop(sk_buff_t *skb, struct genl_info *info);
int nl80211_channel_switch(sk_buff_t *skb, struct genl_info *info);
int nl80211_start_radar_detection(sk_buff_t *skb, struct genl_info *info);
int nl80211_notify_radar_detection(sk_buff_t *skb, struct genl_info *info);
int nl80211_update_owe_info(sk_buff_t *skb, struct genl_info *info);
int nl80211_dump_survey(sk_buff_t *skb, struct netlink_callback *cb);
int nl80211_start_p2p_device(sk_buff_t *skb, struct genl_info *info);
int nl80211_stop_p2p_device(sk_buff_t *skb, struct genl_info *info);
int nl80211_testmode_do(sk_buff_t *skb, struct genl_info *info);
int nl80211_testmode_dump(sk_buff_t *skb, struct netlink_callback *cb);
int nl80211_vendor_cmd(sk_buff_t *skb, struct genl_info *info);
int nl80211_vendor_cmd_dump(sk_buff_t *skb, struct netlink_callback *cb);
int nl80211_set_noack_map(sk_buff_t *skb, struct genl_info *info);

#endif /* LIKEOS_NET_WIRELESS_NL80211_INT_H */

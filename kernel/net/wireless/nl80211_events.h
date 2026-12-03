/* LikeOS wireless core -- the nl80211 family's events and helpers used by
 * the rest of the core (core.c, scan.c, sme.c, mlme.c, reg.c).
 *
 * Every nl80211_send_* builds its message with GFP_ATOMIC-safe
 * allocations and sends it to the family's multicast group (and, where
 * the design says so, to one port); none sleeps or takes a lock beyond
 * the netlink spinlocks, so they may be called from any context but hard
 * interrupt, with the wiphy lock or a spinlock held.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef LIKEOS_NET_WIRELESS_NL80211_EVENTS_H
#define LIKEOS_NET_WIRELESS_NL80211_EVENTS_H

#include "core.h"

int nl80211_init(void);
void nl80211_exit(void);

void nl80211_notify_wiphy(struct cfg80211_registered_device *rdev,
			  enum nl80211_commands cmd);
void nl80211_notify_iface(struct cfg80211_registered_device *rdev,
			  struct wireless_dev *wdev, enum nl80211_commands cmd);
void nl80211_send_scan_start(struct cfg80211_registered_device *rdev,
			     struct wireless_dev *wdev);
sk_buff_t *nl80211_build_scan_msg(struct cfg80211_registered_device *rdev,
				  struct wireless_dev *wdev, bool aborted);
void nl80211_send_scan_msg(struct cfg80211_registered_device *rdev,
			   sk_buff_t *msg);
void nl80211_send_sched_scan(struct cfg80211_sched_scan_request *req, u32 cmd);
void nl80211_common_reg_change_event(enum nl80211_commands cmd_id,
				     struct regulatory_request *request);
void nl80211_send_reg_change_event(struct regulatory_request *request);
void nl80211_send_wiphy_reg_change_event(struct regulatory_request *request);
void nl80211_send_beacon_hint_event(struct wiphy *wiphy,
				    struct ieee80211_channel *channel_before,
				    struct ieee80211_channel *channel_after);

void nl80211_send_rx_auth(struct cfg80211_registered_device *rdev,
			  struct net_device *netdev, const u8 *buf, size_t len,
			  gfp_t gfp);
void nl80211_send_rx_assoc(struct cfg80211_registered_device *rdev,
			   struct net_device *netdev,
			   const struct cfg80211_rx_assoc_resp_data *data);
void nl80211_send_deauth(struct cfg80211_registered_device *rdev,
			 struct net_device *netdev, const u8 *buf, size_t len,
			 bool reconnect, gfp_t gfp);
void nl80211_send_disassoc(struct cfg80211_registered_device *rdev,
			   struct net_device *netdev, const u8 *buf, size_t len,
			   bool reconnect, gfp_t gfp);
void nl80211_send_auth_timeout(struct cfg80211_registered_device *rdev,
			       struct net_device *netdev, const u8 *addr,
			       gfp_t gfp);
void nl80211_send_assoc_timeout(struct cfg80211_registered_device *rdev,
				struct net_device *netdev, const u8 *addr,
				gfp_t gfp);
void nl80211_send_connect_result(struct cfg80211_registered_device *rdev,
				 struct net_device *netdev,
				 struct cfg80211_connect_resp_params *params,
				 gfp_t gfp);
void nl80211_send_roamed(struct cfg80211_registered_device *rdev,
			 struct net_device *netdev,
			 struct cfg80211_roam_info *info, gfp_t gfp);
void nl80211_send_port_authorized(struct cfg80211_registered_device *rdev,
				  struct net_device *netdev,
				  const u8 *peer_addr, const u8 *td_bitmap,
				  u8 td_bitmap_len);
void nl80211_send_disconnected(struct cfg80211_registered_device *rdev,
			       struct net_device *netdev, u16 reason,
			       const u8 *ie, size_t ie_len, bool from_ap);
void nl80211_send_ibss_bssid(struct cfg80211_registered_device *rdev,
			     struct net_device *netdev, const u8 *bssid,
			     gfp_t gfp);
void nl80211_michael_mic_failure(struct cfg80211_registered_device *rdev,
				 struct net_device *netdev, const u8 *addr,
				 enum nl80211_key_type key_type, int key_id,
				 const u8 *tsc, gfp_t gfp);
void nl80211_send_remain_on_chan_event(int cmd,
				       struct cfg80211_registered_device *rdev,
				       struct wireless_dev *wdev, u64 cookie,
				       struct ieee80211_channel *chan,
				       unsigned int duration, gfp_t gfp);
int nl80211_send_mgmt(struct cfg80211_registered_device *rdev,
		      struct wireless_dev *wdev, u32 nlpid,
		      struct cfg80211_rx_info *info, gfp_t gfp);
void nl80211_send_ap_stopped(struct wireless_dev *wdev, unsigned int link_id);
void nl80211_radar_notify(struct cfg80211_registered_device *rdev,
			  const struct cfg80211_chan_def *chandef,
			  enum nl80211_radar_event event,
			  struct net_device *netdev, gfp_t gfp);
void nl80211_send_ap_started(struct wireless_dev *wdev, unsigned int link_id);
int nl80211_send_chandef(sk_buff_t *msg, const struct cfg80211_chan_def *chandef);
void cfg80211_send_cqm_rssi(struct net_device *dev,
			    enum nl80211_cqm_rssi_threshold_event rssi_event,
			    s32 rssi_level);
void nl80211_send_owe_info(struct net_device *netdev,
			   struct cfg80211_update_owe_info *owe_info);

void nl80211_ch_switch_notify(struct cfg80211_registered_device *rdev,
			      struct net_device *netdev, unsigned int link_id,
			      struct cfg80211_chan_def *chandef, gfp_t gfp,
			      enum nl80211_commands notif, u8 count, bool quiet);

/* the core's frame paths into nl80211 */
bool cfg80211_rx_mgmt_to_nl(struct cfg80211_registered_device *rdev,
			    struct wireless_dev *wdev,
			    struct cfg80211_rx_info *info);

#endif /* LIKEOS_NET_WIRELESS_NL80211_EVENTS_H */

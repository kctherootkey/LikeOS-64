/* LikeOS wireless core -- nl80211 events: what the core and the drivers
 * tell user space -- scan results ready or aborted, MLME frames and
 * timeouts, connection results, roaming, disconnects, the port being
 * authorized, received management and control-port frames, transmit
 * status, new and removed stations, link quality, Michael MIC failures,
 * channel switches, radar, regulatory changes -- and the vendor/test-mode
 * message helpers drivers use.
 *
 * All event builders may run in any context but hard interrupt: they
 * allocate with the caller's gfp (GFP_ATOMIC in atomic context), take no
 * sleeping lock and hand the message to the netlink core, whose sends
 * never block.  An event nobody listens for is not built.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "nl80211_int.h"

static void nl80211_mc(sk_buff_t *msg, unsigned int group, gfp_t gfp)
{
	genlmsg_multicast_netns(&nl80211_fam, NULL, msg, 0, group, gfp);
}

/* ===========================================================================
 * Scanning
 * ======================================================================== */

static int nl80211_add_scan_req(sk_buff_t *msg,
				struct cfg80211_registered_device *rdev)
{
	struct cfg80211_scan_request_int *req = rdev->scan_req;
	const struct cfg80211_scan_info *info;
	struct nlattr *nest;
	int i;

	if (WARN_ON(!req))
		return 0;
	/* a split scan's times are with its last part */
	info = rdev->int_scan_req ? &rdev->int_scan_req->info : &req->info;
	nest = nla_nest_start_noflag(msg, NL80211_ATTR_SCAN_SSIDS);
	if (!nest)
		goto nla_put_failure;
	for (i = 0; i < req->req.n_ssids; i++) {
		if (nla_put(msg, i, req->req.ssids[i].ssid_len,
			    req->req.ssids[i].ssid))
			goto nla_put_failure;
	}
	nla_nest_end(msg, nest);
	if (req->req.flags & NL80211_SCAN_FLAG_FREQ_KHZ) {
		nest = nla_nest_start(msg, NL80211_ATTR_SCAN_FREQ_KHZ);
		if (!nest)
			goto nla_put_failure;
		for (i = 0; i < (int)req->req.n_channels; i++) {
			if (nla_put_u32(msg, i,
					ieee80211_channel_to_khz(req->req.channels[i])))
				goto nla_put_failure;
		}
		nla_nest_end(msg, nest);
	} else {
		nest = nla_nest_start_noflag(msg, NL80211_ATTR_SCAN_FREQUENCIES);
		if (!nest)
			goto nla_put_failure;
		for (i = 0; i < (int)req->req.n_channels; i++) {
			if (nla_put_u32(msg, i, req->req.channels[i]->center_freq))
				goto nla_put_failure;
		}
		nla_nest_end(msg, nest);
	}
	if (req->req.ie &&
	    nla_put(msg, NL80211_ATTR_IE, (int)req->req.ie_len, req->req.ie))
		goto nla_put_failure;
	if (req->req.flags &&
	    nla_put_u32(msg, NL80211_ATTR_SCAN_FLAGS, req->req.flags))
		goto nla_put_failure;
	if (info->scan_start_tsf &&
	    (nla_put_u64_64bit(msg, NL80211_ATTR_SCAN_START_TIME_TSF,
			       info->scan_start_tsf, NL80211_BSS_PAD) ||
	     nla_put(msg, NL80211_ATTR_SCAN_START_TIME_TSF_BSSID, ETH_ALEN,
		     info->tsf_bssid)))
		goto nla_put_failure;
	return 0;
nla_put_failure:
	return -ENOBUFS;
}

static int nl80211_prep_scan_msg(sk_buff_t *msg,
				 struct cfg80211_registered_device *rdev,
				 struct wireless_dev *wdev, u32 portid, u32 seq,
				 int flags, u32 cmd)
{
	void *hdr;

	hdr = nl80211hdr_put(msg, portid, seq, flags, (u8)cmd);
	if (!hdr)
		return -1;
	if (nla_put_u32(msg, NL80211_ATTR_WIPHY, (u32)rdev->wiphy_idx) ||
	    (wdev->netdev &&
	     nla_put_u32(msg, NL80211_ATTR_IFINDEX, (u32)wdev->netdev->ifindex)) ||
	    nla_put_u64_64bit(msg, NL80211_ATTR_WDEV, wdev_id(wdev),
			      NL80211_ATTR_PAD))
		goto nla_put_failure;
	/* ignore errors and send incomplete event anyway */
	nl80211_add_scan_req(msg, rdev);
	genlmsg_end(msg, hdr);
	return 0;
nla_put_failure:
	genlmsg_cancel(msg, hdr);
	return -EMSGSIZE;
}

void nl80211_send_scan_start(struct cfg80211_registered_device *rdev,
			     struct wireless_dev *wdev)
{
	sk_buff_t *msg;

	msg = nlmsg_new(NLMSG_DEFAULT_SIZE, GFP_KERNEL);
	if (!msg)
		return;
	if (nl80211_prep_scan_msg(msg, rdev, wdev, 0, 0, 0,
				  NL80211_CMD_TRIGGER_SCAN) < 0) {
		nlmsg_free(msg);
		return;
	}
	nl80211_mc(msg, NL80211_MCGRP_SCAN, GFP_KERNEL);
}

sk_buff_t *nl80211_build_scan_msg(struct cfg80211_registered_device *rdev,
				  struct wireless_dev *wdev, bool aborted)
{
	sk_buff_t *msg;

	msg = nlmsg_new(NLMSG_DEFAULT_SIZE, GFP_KERNEL);
	if (!msg)
		return NULL;
	if (nl80211_prep_scan_msg(msg, rdev, wdev, 0, 0, 0,
				  aborted ? NL80211_CMD_SCAN_ABORTED :
					    NL80211_CMD_NEW_SCAN_RESULTS) < 0) {
		nlmsg_free(msg);
		return NULL;
	}
	return msg;
}

void nl80211_send_scan_msg(struct cfg80211_registered_device *rdev,
			   sk_buff_t *msg)
{
	(void)rdev;
	if (!msg)
		return;
	nl80211_mc(msg, NL80211_MCGRP_SCAN, GFP_KERNEL);
}

static int nl80211_prep_sched_scan_msg(sk_buff_t *msg,
				       struct cfg80211_sched_scan_request *req,
				       u32 cmd)
{
	void *hdr;

	hdr = nl80211hdr_put(msg, 0, 0, 0, (u8)cmd);
	if (!hdr)
		return -1;
	if (nla_put_u32(msg, NL80211_ATTR_WIPHY,
			(u32)wiphy_to_rdev(req->wiphy)->wiphy_idx) ||
	    nla_put_u32(msg, NL80211_ATTR_IFINDEX, (u32)req->dev->ifindex) ||
	    nla_put_u64_64bit(msg, NL80211_ATTR_COOKIE, req->reqid,
			      NL80211_ATTR_PAD))
		goto nla_put_failure;
	genlmsg_end(msg, hdr);
	return 0;
nla_put_failure:
	genlmsg_cancel(msg, hdr);
	return -EMSGSIZE;
}

void nl80211_send_sched_scan(struct cfg80211_sched_scan_request *req, u32 cmd)
{
	sk_buff_t *msg;

	msg = nlmsg_new(NLMSG_DEFAULT_SIZE, GFP_KERNEL);
	if (!msg)
		return;
	if (nl80211_prep_sched_scan_msg(msg, req, cmd) < 0) {
		nlmsg_free(msg);
		return;
	}
	nl80211_mc(msg, NL80211_MCGRP_SCAN, GFP_KERNEL);
}

/* ===========================================================================
 * Regulatory
 * ======================================================================== */

static bool nl80211_reg_change_event_fill(sk_buff_t *msg,
					  struct regulatory_request *request)
{
	/* userspace can't use the "unknown" or "intersected" names */
	if (nla_put_u8(msg, NL80211_ATTR_REG_INITIATOR, (u8)request->initiator))
		goto nla_put_failure;
	if (request->alpha2[0] == '0' && request->alpha2[1] == '0') {
		if (nla_put_u8(msg, NL80211_ATTR_REG_TYPE, NL80211_REGDOM_TYPE_WORLD))
			goto nla_put_failure;
	} else if (request->alpha2[0] == '9' && request->alpha2[1] == '9') {
		if (nla_put_u8(msg, NL80211_ATTR_REG_TYPE,
			       NL80211_REGDOM_TYPE_CUSTOM_WORLD))
			goto nla_put_failure;
	} else if ((request->alpha2[0] == '9' && request->alpha2[1] == '8') ||
		   request->intersect) {
		if (nla_put_u8(msg, NL80211_ATTR_REG_TYPE,
			       NL80211_REGDOM_TYPE_INTERSECTION))
			goto nla_put_failure;
	} else {
		char alpha2[3] = { request->alpha2[0], request->alpha2[1], 0 };

		if (nla_put_u8(msg, NL80211_ATTR_REG_TYPE,
			       NL80211_REGDOM_TYPE_COUNTRY) ||
		    nla_put_string(msg, NL80211_ATTR_REG_ALPHA2, alpha2))
			goto nla_put_failure;
	}
	if (request->wiphy_idx != WIPHY_IDX_INVALID) {
		struct wiphy *wiphy = NULL;

		if (rtnl_is_locked())
			wiphy = wiphy_idx_to_wiphy(request->wiphy_idx);
		if (nla_put_u32(msg, NL80211_ATTR_WIPHY, (u32)request->wiphy_idx))
			goto nla_put_failure;
		if (wiphy &&
		    wiphy->regulatory_flags & REGULATORY_WIPHY_SELF_MANAGED &&
		    nla_put_flag(msg, NL80211_ATTR_WIPHY_SELF_MANAGED_REG))
			goto nla_put_failure;
	}
	return true;
nla_put_failure:
	return false;
}

void nl80211_common_reg_change_event(enum nl80211_commands cmd_id,
				     struct regulatory_request *request)
{
	sk_buff_t *msg;
	void *hdr;

	msg = nlmsg_new(NLMSG_DEFAULT_SIZE, GFP_KERNEL);
	if (!msg)
		return;
	hdr = nl80211hdr_put(msg, 0, 0, 0, (u8)cmd_id);
	if (!hdr)
		goto nla_put_failure;
	if (!nl80211_reg_change_event_fill(msg, request))
		goto nla_put_failure;
	genlmsg_end(msg, hdr);
	nl80211_mc(msg, NL80211_MCGRP_REGULATORY, GFP_ATOMIC);
	return;
nla_put_failure:
	nlmsg_free(msg);
}

void nl80211_send_reg_change_event(struct regulatory_request *request)
{
	nl80211_common_reg_change_event(NL80211_CMD_REG_CHANGE, request);
}

void nl80211_send_wiphy_reg_change_event(struct regulatory_request *request)
{
	nl80211_common_reg_change_event(NL80211_CMD_WIPHY_REG_CHANGE, request);
}

void nl80211_send_beacon_hint_event(struct wiphy *wiphy,
				    struct ieee80211_channel *channel_before,
				    struct ieee80211_channel *channel_after)
{
	sk_buff_t *msg;
	void *hdr;
	struct nlattr *nl_freq;

	msg = nlmsg_new(NLMSG_DEFAULT_SIZE, GFP_ATOMIC);
	if (!msg)
		return;
	hdr = nl80211hdr_put(msg, 0, 0, 0, NL80211_CMD_REG_BEACON_HINT);
	if (!hdr)
		goto nla_put_failure;
	/* Since we are applying the beacon hint to a wiphy we know its
	 * wiphy_idx is valid */
	if (nla_put_u32(msg, NL80211_ATTR_WIPHY, (u32)get_wiphy_idx(wiphy)))
		goto nla_put_failure;
	/* Before */
	nl_freq = nla_nest_start_noflag(msg, NL80211_ATTR_FREQ_BEFORE);
	if (!nl_freq ||
	    nla_put_u32(msg, NL80211_FREQUENCY_ATTR_FREQ,
			channel_before->center_freq) ||
	    ((channel_before->flags & IEEE80211_CHAN_NO_IR) &&
	     nla_put_flag(msg, NL80211_FREQUENCY_ATTR_NO_IR)))
		goto nla_put_failure;
	nla_nest_end(msg, nl_freq);
	/* After */
	nl_freq = nla_nest_start_noflag(msg, NL80211_ATTR_FREQ_AFTER);
	if (!nl_freq ||
	    nla_put_u32(msg, NL80211_FREQUENCY_ATTR_FREQ,
			channel_after->center_freq) ||
	    ((channel_after->flags & IEEE80211_CHAN_NO_IR) &&
	     nla_put_flag(msg, NL80211_FREQUENCY_ATTR_NO_IR)))
		goto nla_put_failure;
	nla_nest_end(msg, nl_freq);
	genlmsg_end(msg, hdr);
	nl80211_mc(msg, NL80211_MCGRP_REGULATORY, GFP_ATOMIC);
	return;
nla_put_failure:
	nlmsg_free(msg);
}

/* ===========================================================================
 * MLME
 * ======================================================================== */

static void nl80211_send_mlme_event(struct cfg80211_registered_device *rdev,
				    struct net_device *netdev, const u8 *buf,
				    size_t len, enum nl80211_commands cmd,
				    gfp_t gfp, int uapsd_queues,
				    const u8 *req_ies, size_t req_ies_len,
				    bool reconnect)
{
	sk_buff_t *msg;
	void *hdr;

	msg = nlmsg_new(100 + len + req_ies_len, gfp);
	if (!msg)
		return;
	hdr = nl80211hdr_put(msg, 0, 0, 0, (u8)cmd);
	if (!hdr) {
		nlmsg_free(msg);
		return;
	}
	if (nla_put_u32(msg, NL80211_ATTR_WIPHY, (u32)rdev->wiphy_idx) ||
	    nla_put_u32(msg, NL80211_ATTR_IFINDEX, (u32)netdev->ifindex) ||
	    nla_put(msg, NL80211_ATTR_FRAME, (int)len, buf) ||
	    (req_ies &&
	     nla_put(msg, NL80211_ATTR_REQ_IE, (int)req_ies_len, req_ies)))
		goto nla_put_failure;
	if (reconnect && nla_put_flag(msg, NL80211_ATTR_RECONNECT_REQUESTED))
		goto nla_put_failure;
	if (uapsd_queues >= 0) {
		struct nlattr *nla_wmm = nla_nest_start_noflag(msg,
							       NL80211_ATTR_STA_WME);

		if (!nla_wmm)
			goto nla_put_failure;
		if (nla_put_u8(msg, NL80211_STA_WME_UAPSD_QUEUES, (u8)uapsd_queues))
			goto nla_put_failure;
		nla_nest_end(msg, nla_wmm);
	}
	genlmsg_end(msg, hdr);
	nl80211_mc(msg, NL80211_MCGRP_MLME, gfp);
	return;
nla_put_failure:
	nlmsg_free(msg);
}

void nl80211_send_rx_auth(struct cfg80211_registered_device *rdev,
			  struct net_device *netdev, const u8 *buf, size_t len,
			  gfp_t gfp)
{
	nl80211_send_mlme_event(rdev, netdev, buf, len, NL80211_CMD_AUTHENTICATE,
				gfp, -1, NULL, 0, false);
}

void nl80211_send_rx_assoc(struct cfg80211_registered_device *rdev,
			   struct net_device *netdev,
			   const struct cfg80211_rx_assoc_resp_data *data)
{
	nl80211_send_mlme_event(rdev, netdev, data->buf, data->len,
				NL80211_CMD_ASSOCIATE, GFP_KERNEL,
				data->uapsd_queues, data->req_ies,
				data->req_ies_len, false);
}

void nl80211_send_deauth(struct cfg80211_registered_device *rdev,
			 struct net_device *netdev, const u8 *buf, size_t len,
			 bool reconnect, gfp_t gfp)
{
	nl80211_send_mlme_event(rdev, netdev, buf, len,
				NL80211_CMD_DEAUTHENTICATE, gfp, -1, NULL, 0,
				reconnect);
}

void nl80211_send_disassoc(struct cfg80211_registered_device *rdev,
			   struct net_device *netdev, const u8 *buf, size_t len,
			   bool reconnect, gfp_t gfp)
{
	nl80211_send_mlme_event(rdev, netdev, buf, len, NL80211_CMD_DISASSOCIATE,
				gfp, -1, NULL, 0, reconnect);
}

void cfg80211_rx_unprot_mlme_mgmt(struct net_device *dev, const u8 *buf,
				  size_t len)
{
	struct wireless_dev *wdev = dev->ieee80211_ptr;
	struct wiphy *wiphy = wdev->wiphy;
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(wiphy);
	const struct ieee80211_mgmt *mgmt = (void *)buf;
	u32 cmd;

	if (WARN_ON(len < 2))
		return;
	if (ieee80211_is_deauth(mgmt->frame_control)) {
		cmd = NL80211_CMD_UNPROT_DEAUTHENTICATE;
	} else if (ieee80211_is_disassoc(mgmt->frame_control)) {
		cmd = NL80211_CMD_UNPROT_DISASSOCIATE;
	} else if (ieee80211_is_beacon(mgmt->frame_control)) {
		/* report an unprotected beacon at most once in 10 s */
		if (wdev->unprot_beacon_reported &&
		    time_before(jiffies, wdev->unprot_beacon_reported + 10 * HZ))
			return;
		cmd = NL80211_CMD_UNPROT_BEACON;
		wdev->unprot_beacon_reported = jiffies;
	} else {
		return;
	}
	nl80211_send_mlme_event(rdev, dev, buf, len, (enum nl80211_commands)cmd,
				GFP_ATOMIC, -1, NULL, 0, false);
}

static void nl80211_send_mlme_timeout(struct cfg80211_registered_device *rdev,
				      struct net_device *netdev, int cmd,
				      const u8 *addr, gfp_t gfp)
{
	sk_buff_t *msg;
	void *hdr;

	msg = nlmsg_new(NLMSG_DEFAULT_SIZE, gfp);
	if (!msg)
		return;
	hdr = nl80211hdr_put(msg, 0, 0, 0, (u8)cmd);
	if (!hdr) {
		nlmsg_free(msg);
		return;
	}
	if (nla_put_u32(msg, NL80211_ATTR_WIPHY, (u32)rdev->wiphy_idx) ||
	    nla_put_u32(msg, NL80211_ATTR_IFINDEX, (u32)netdev->ifindex) ||
	    nla_put_flag(msg, NL80211_ATTR_TIMED_OUT) ||
	    nla_put(msg, NL80211_ATTR_MAC, ETH_ALEN, addr))
		goto nla_put_failure;
	genlmsg_end(msg, hdr);
	nl80211_mc(msg, NL80211_MCGRP_MLME, gfp);
	return;
nla_put_failure:
	nlmsg_free(msg);
}

void nl80211_send_auth_timeout(struct cfg80211_registered_device *rdev,
			       struct net_device *netdev, const u8 *addr,
			       gfp_t gfp)
{
	nl80211_send_mlme_timeout(rdev, netdev, NL80211_CMD_AUTHENTICATE, addr,
				  gfp);
}

void nl80211_send_assoc_timeout(struct cfg80211_registered_device *rdev,
				struct net_device *netdev, const u8 *addr,
				gfp_t gfp)
{
	nl80211_send_mlme_timeout(rdev, netdev, NL80211_CMD_ASSOCIATE, addr, gfp);
}

void nl80211_send_connect_result(struct cfg80211_registered_device *rdev,
				 struct net_device *netdev,
				 struct cfg80211_connect_resp_params *cr,
				 gfp_t gfp)
{
	sk_buff_t *msg;
	void *hdr;
	size_t link_info_size = 0;
	const u8 *connected_addr = cr->valid_links ? cr->ap_mld_addr :
						     cr->links[0].bssid;

	if (cr->valid_links) {
		unsigned int link;

		/* Nested attribute header */
		link_info_size += NLA_HDRLEN;
		for_each_valid_link(cr, link) {
			/* Nested attribute header */
			link_info_size += NLA_HDRLEN;
			if (cr->links[link].bssid)
				link_info_size += nla_total_size(ETH_ALEN);
			if (cr->links[link].addr)
				link_info_size += nla_total_size(ETH_ALEN);
		}
	}
	msg = nlmsg_new(100 + cr->req_ie_len + cr->resp_ie_len +
				cr->fils.kek_len + cr->fils.pmk_len +
				(cr->fils.pmkid ? WLAN_PMKID_LEN : 0) +
				link_info_size,
			gfp);
	if (!msg)
		return;
	hdr = nl80211hdr_put(msg, 0, 0, 0, NL80211_CMD_CONNECT);
	if (!hdr) {
		nlmsg_free(msg);
		return;
	}
	if (nla_put_u32(msg, NL80211_ATTR_WIPHY, (u32)rdev->wiphy_idx) ||
	    nla_put_u32(msg, NL80211_ATTR_IFINDEX, (u32)netdev->ifindex) ||
	    (connected_addr &&
	     nla_put(msg, NL80211_ATTR_MAC, ETH_ALEN, connected_addr)) ||
	    nla_put_u16(msg, NL80211_ATTR_STATUS_CODE,
			cr->status < 0 ? WLAN_STATUS_UNSPECIFIED_FAILURE :
					 (u16)cr->status) ||
	    (cr->status < 0 &&
	     (nla_put_flag(msg, NL80211_ATTR_TIMED_OUT) ||
	      nla_put_u32(msg, NL80211_ATTR_TIMEOUT_REASON,
			  cr->timeout_reason))) ||
	    (cr->req_ie &&
	     nla_put(msg, NL80211_ATTR_REQ_IE, (int)cr->req_ie_len, cr->req_ie)) ||
	    (cr->resp_ie &&
	     nla_put(msg, NL80211_ATTR_RESP_IE, (int)cr->resp_ie_len,
		     cr->resp_ie)) ||
	    (cr->fils.update_erp_next_seq_num &&
	     nla_put_u16(msg, NL80211_ATTR_FILS_ERP_NEXT_SEQ_NUM,
			 cr->fils.erp_next_seq_num)) ||
	    (cr->status == WLAN_STATUS_SUCCESS &&
	     ((cr->fils.kek &&
	       nla_put(msg, NL80211_ATTR_FILS_KEK, (int)cr->fils.kek_len,
		       cr->fils.kek)) ||
	      (cr->fils.pmk &&
	       nla_put(msg, NL80211_ATTR_PMK, (int)cr->fils.pmk_len,
		       cr->fils.pmk)) ||
	      (cr->fils.pmkid &&
	       nla_put(msg, NL80211_ATTR_PMKID, WLAN_PMKID_LEN, cr->fils.pmkid)))))
		goto nla_put_failure;
	if (cr->assoc_encrypted &&
	    nla_put_flag(msg, NL80211_ATTR_ASSOC_ENCRYPTED))
		goto nla_put_failure;
	if (cr->valid_links) {
		unsigned int link;
		struct nlattr *nested;

		nested = nla_nest_start(msg, NL80211_ATTR_MLO_LINKS);
		if (!nested)
			goto nla_put_failure;
		for_each_valid_link(cr, link) {
			struct nlattr *nested_mlo_links;
			const u8 *bssid = cr->links[link].bss ?
						  cr->links[link].bss->bssid :
						  cr->links[link].bssid;

			nested_mlo_links = nla_nest_start(msg, (int)link);
			if (!nested_mlo_links)
				goto nla_put_failure;
			if (nla_put_u8(msg, NL80211_ATTR_MLO_LINK_ID, (u8)link) ||
			    (bssid && nla_put(msg, NL80211_ATTR_BSSID, ETH_ALEN, bssid)) ||
			    (cr->links[link].addr &&
			     nla_put(msg, NL80211_ATTR_MAC, ETH_ALEN,
				     cr->links[link].addr)) ||
			    nla_put_u16(msg, NL80211_ATTR_STATUS_CODE,
					cr->links[link].status))
				goto nla_put_failure;
			nla_nest_end(msg, nested_mlo_links);
		}
		nla_nest_end(msg, nested);
	}
	genlmsg_end(msg, hdr);
	nl80211_mc(msg, NL80211_MCGRP_MLME, gfp);
	return;
nla_put_failure:
	nlmsg_free(msg);
}

void nl80211_send_roamed(struct cfg80211_registered_device *rdev,
			 struct net_device *netdev,
			 struct cfg80211_roam_info *info, gfp_t gfp)
{
	sk_buff_t *msg;
	void *hdr;
	size_t link_info_size = 0;
	unsigned int link;
	const u8 *connected_addr = info->ap_mld_addr ?
					   info->ap_mld_addr :
					   (info->links[0].bss ?
						    info->links[0].bss->bssid :
						    info->links[0].bssid);

	if (info->valid_links) {
		for_each_valid_link(info, link) {
			link_info_size += NLA_HDRLEN + nla_total_size(ETH_ALEN) * 2;
		}
		link_info_size += NLA_HDRLEN;
	}
	msg = nlmsg_new(100 + info->req_ie_len + info->resp_ie_len +
				info->fils.kek_len + info->fils.pmk_len +
				(info->fils.pmkid ? WLAN_PMKID_LEN : 0) +
				link_info_size,
			gfp);
	if (!msg)
		return;
	hdr = nl80211hdr_put(msg, 0, 0, 0, NL80211_CMD_ROAM);
	if (!hdr) {
		nlmsg_free(msg);
		return;
	}
	if (nla_put_u32(msg, NL80211_ATTR_WIPHY, (u32)rdev->wiphy_idx) ||
	    nla_put_u32(msg, NL80211_ATTR_IFINDEX, (u32)netdev->ifindex) ||
	    (connected_addr &&
	     nla_put(msg, NL80211_ATTR_MAC, ETH_ALEN, connected_addr)) ||
	    (info->req_ie &&
	     nla_put(msg, NL80211_ATTR_REQ_IE, (int)info->req_ie_len,
		     info->req_ie)) ||
	    (info->resp_ie &&
	     nla_put(msg, NL80211_ATTR_RESP_IE, (int)info->resp_ie_len,
		     info->resp_ie)) ||
	    (info->fils.update_erp_next_seq_num &&
	     nla_put_u16(msg, NL80211_ATTR_FILS_ERP_NEXT_SEQ_NUM,
			 info->fils.erp_next_seq_num)) ||
	    (info->fils.kek &&
	     nla_put(msg, NL80211_ATTR_FILS_KEK, (int)info->fils.kek_len,
		     info->fils.kek)) ||
	    (info->fils.pmk &&
	     nla_put(msg, NL80211_ATTR_PMK, (int)info->fils.pmk_len,
		     info->fils.pmk)) ||
	    (info->fils.pmkid &&
	     nla_put(msg, NL80211_ATTR_PMKID, WLAN_PMKID_LEN, info->fils.pmkid)))
		goto nla_put_failure;
	if (info->valid_links) {
		struct nlattr *nested = nla_nest_start(msg, NL80211_ATTR_MLO_LINKS);

		if (!nested)
			goto nla_put_failure;
		for_each_valid_link(info, link) {
			struct nlattr *nested_mlo_links;
			const u8 *bssid = info->links[link].bss ?
						  info->links[link].bss->bssid :
						  info->links[link].bssid;

			nested_mlo_links = nla_nest_start(msg, (int)link);
			if (!nested_mlo_links)
				goto nla_put_failure;
			if (nla_put_u8(msg, NL80211_ATTR_MLO_LINK_ID, (u8)link) ||
			    (bssid && nla_put(msg, NL80211_ATTR_BSSID, ETH_ALEN, bssid)) ||
			    (info->links[link].addr &&
			     nla_put(msg, NL80211_ATTR_MAC, ETH_ALEN,
				     info->links[link].addr)))
				goto nla_put_failure;
			nla_nest_end(msg, nested_mlo_links);
		}
		nla_nest_end(msg, nested);
	}
	genlmsg_end(msg, hdr);
	nl80211_mc(msg, NL80211_MCGRP_MLME, gfp);
	return;
nla_put_failure:
	nlmsg_free(msg);
}

void nl80211_send_port_authorized(struct cfg80211_registered_device *rdev,
				  struct net_device *netdev,
				  const u8 *peer_addr, const u8 *td_bitmap,
				  u8 td_bitmap_len)
{
	sk_buff_t *msg;
	void *hdr;

	msg = nlmsg_new(NLMSG_DEFAULT_SIZE, GFP_KERNEL);
	if (!msg)
		return;
	hdr = nl80211hdr_put(msg, 0, 0, 0, NL80211_CMD_PORT_AUTHORIZED);
	if (!hdr) {
		nlmsg_free(msg);
		return;
	}
	if (nla_put_u32(msg, NL80211_ATTR_IFINDEX, (u32)netdev->ifindex) ||
	    nla_put(msg, NL80211_ATTR_MAC, ETH_ALEN, peer_addr))
		goto nla_put_failure;
	if (td_bitmap_len > 0 && td_bitmap &&
	    nla_put(msg, NL80211_ATTR_TD_BITMAP, td_bitmap_len, td_bitmap))
		goto nla_put_failure;
	genlmsg_end(msg, hdr);
	(void)rdev;
	nl80211_mc(msg, NL80211_MCGRP_MLME, GFP_KERNEL);
	return;
nla_put_failure:
	nlmsg_free(msg);
}

void nl80211_send_disconnected(struct cfg80211_registered_device *rdev,
			       struct net_device *netdev, u16 reason,
			       const u8 *ie, size_t ie_len, bool from_ap)
{
	sk_buff_t *msg;
	void *hdr;

	msg = nlmsg_new(100 + ie_len, GFP_KERNEL);
	if (!msg)
		return;
	hdr = nl80211hdr_put(msg, 0, 0, 0, NL80211_CMD_DISCONNECT);
	if (!hdr) {
		nlmsg_free(msg);
		return;
	}
	if (nla_put_u32(msg, NL80211_ATTR_WIPHY, (u32)rdev->wiphy_idx) ||
	    nla_put_u32(msg, NL80211_ATTR_IFINDEX, (u32)netdev->ifindex) ||
	    (reason && nla_put_u16(msg, NL80211_ATTR_REASON_CODE, reason)) ||
	    (from_ap && nla_put_flag(msg, NL80211_ATTR_DISCONNECTED_BY_AP)) ||
	    (ie && nla_put(msg, NL80211_ATTR_IE, (int)ie_len, ie)))
		goto nla_put_failure;
	genlmsg_end(msg, hdr);
	nl80211_mc(msg, NL80211_MCGRP_MLME, GFP_KERNEL);
	return;
nla_put_failure:
	nlmsg_free(msg);
}

void nl80211_send_ibss_bssid(struct cfg80211_registered_device *rdev,
			     struct net_device *netdev, const u8 *bssid,
			     gfp_t gfp)
{
	sk_buff_t *msg;
	void *hdr;

	msg = nlmsg_new(NLMSG_DEFAULT_SIZE, gfp);
	if (!msg)
		return;
	hdr = nl80211hdr_put(msg, 0, 0, 0, NL80211_CMD_JOIN_IBSS);
	if (!hdr) {
		nlmsg_free(msg);
		return;
	}
	if (nla_put_u32(msg, NL80211_ATTR_WIPHY, (u32)rdev->wiphy_idx) ||
	    nla_put_u32(msg, NL80211_ATTR_IFINDEX, (u32)netdev->ifindex) ||
	    nla_put(msg, NL80211_ATTR_MAC, ETH_ALEN, bssid))
		goto nla_put_failure;
	genlmsg_end(msg, hdr);
	nl80211_mc(msg, NL80211_MCGRP_MLME, gfp);
	return;
nla_put_failure:
	nlmsg_free(msg);
}

void nl80211_michael_mic_failure(struct cfg80211_registered_device *rdev,
				 struct net_device *netdev, const u8 *addr,
				 enum nl80211_key_type key_type, int key_id,
				 const u8 *tsc, gfp_t gfp)
{
	sk_buff_t *msg;
	void *hdr;

	msg = nlmsg_new(NLMSG_DEFAULT_SIZE, gfp);
	if (!msg)
		return;
	hdr = nl80211hdr_put(msg, 0, 0, 0, NL80211_CMD_MICHAEL_MIC_FAILURE);
	if (!hdr) {
		nlmsg_free(msg);
		return;
	}
	if (nla_put_u32(msg, NL80211_ATTR_WIPHY, (u32)rdev->wiphy_idx) ||
	    nla_put_u32(msg, NL80211_ATTR_IFINDEX, (u32)netdev->ifindex) ||
	    (addr && nla_put(msg, NL80211_ATTR_MAC, ETH_ALEN, addr)) ||
	    nla_put_u32(msg, NL80211_ATTR_KEY_TYPE, key_type) ||
	    (key_id != -1 && nla_put_u8(msg, NL80211_ATTR_KEY_IDX, (u8)key_id)) ||
	    (tsc && nla_put(msg, NL80211_ATTR_KEY_SEQ, 6, tsc)))
		goto nla_put_failure;
	genlmsg_end(msg, hdr);
	nl80211_mc(msg, NL80211_MCGRP_MLME, gfp);
	return;
nla_put_failure:
	nlmsg_free(msg);
}

void cfg80211_michael_mic_failure(struct net_device *dev, const u8 *addr,
				  enum nl80211_key_type key_type, int key_id,
				  const u8 *tsc, gfp_t gfp)
{
	struct wiphy *wiphy = dev->ieee80211_ptr->wiphy;
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(wiphy);

	nl80211_michael_mic_failure(rdev, dev, addr, key_type, key_id, tsc, gfp);
}

/* ===========================================================================
 * Remain-on-channel, management frames, the control port
 * ======================================================================== */

void nl80211_send_remain_on_chan_event(int cmd,
				       struct cfg80211_registered_device *rdev,
				       struct wireless_dev *wdev, u64 cookie,
				       struct ieee80211_channel *chan,
				       unsigned int duration, gfp_t gfp)
{
	sk_buff_t *msg;
	void *hdr;

	msg = nlmsg_new(NLMSG_DEFAULT_SIZE, gfp);
	if (!msg)
		return;
	hdr = nl80211hdr_put(msg, 0, 0, 0, (u8)cmd);
	if (!hdr) {
		nlmsg_free(msg);
		return;
	}
	if (nla_put_u32(msg, NL80211_ATTR_WIPHY, (u32)rdev->wiphy_idx) ||
	    (wdev->netdev &&
	     nla_put_u32(msg, NL80211_ATTR_IFINDEX, (u32)wdev->netdev->ifindex)) ||
	    nla_put_u64_64bit(msg, NL80211_ATTR_WDEV, wdev_id(wdev),
			      NL80211_ATTR_PAD) ||
	    nla_put_u32(msg, NL80211_ATTR_WIPHY_FREQ, chan->center_freq) ||
	    nla_put_u32(msg, NL80211_ATTR_WIPHY_CHANNEL_TYPE, NL80211_CHAN_NO_HT) ||
	    nla_put_u64_64bit(msg, NL80211_ATTR_COOKIE, cookie, NL80211_ATTR_PAD))
		goto nla_put_failure;
	if (cmd == NL80211_CMD_REMAIN_ON_CHANNEL &&
	    nla_put_u32(msg, NL80211_ATTR_DURATION, duration))
		goto nla_put_failure;
	genlmsg_end(msg, hdr);
	nl80211_mc(msg, NL80211_MCGRP_MLME, gfp);
	return;
nla_put_failure:
	nlmsg_free(msg);
}

void cfg80211_ready_on_channel(struct wireless_dev *wdev, u64 cookie,
			       struct ieee80211_channel *chan,
			       unsigned int duration, gfp_t gfp)
{
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(wdev->wiphy);

	nl80211_send_remain_on_chan_event(NL80211_CMD_REMAIN_ON_CHANNEL, rdev,
					  wdev, cookie, chan, duration, gfp);
}

void cfg80211_remain_on_channel_expired(struct wireless_dev *wdev, u64 cookie,
					struct ieee80211_channel *chan,
					gfp_t gfp)
{
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(wdev->wiphy);

	nl80211_send_remain_on_chan_event(NL80211_CMD_CANCEL_REMAIN_ON_CHANNEL,
					  rdev, wdev, cookie, chan, 0, gfp);
}

void cfg80211_tx_mgmt_expired(struct wireless_dev *wdev, u64 cookie,
			      struct ieee80211_channel *chan, gfp_t gfp)
{
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(wdev->wiphy);

	nl80211_send_remain_on_chan_event(NL80211_CMD_FRAME_WAIT_CANCEL, rdev,
					  wdev, cookie, chan, 0, gfp);
}

int nl80211_send_mgmt(struct cfg80211_registered_device *rdev,
		      struct wireless_dev *wdev, u32 nlportid,
		      struct cfg80211_rx_info *info, gfp_t gfp)
{
	struct net_device *netdev = wdev->netdev;
	sk_buff_t *msg;
	void *hdr;

	msg = nlmsg_new(100 + info->len, gfp);
	if (!msg)
		return -ENOMEM;
	hdr = nl80211hdr_put(msg, 0, 0, 0, NL80211_CMD_FRAME);
	if (!hdr) {
		nlmsg_free(msg);
		return -ENOMEM;
	}
	if (nla_put_u32(msg, NL80211_ATTR_WIPHY, (u32)rdev->wiphy_idx) ||
	    (netdev &&
	     nla_put_u32(msg, NL80211_ATTR_IFINDEX, (u32)netdev->ifindex)) ||
	    nla_put_u64_64bit(msg, NL80211_ATTR_WDEV, wdev_id(wdev),
			      NL80211_ATTR_PAD) ||
	    (info->have_link_id &&
	     nla_put_u8(msg, NL80211_ATTR_MLO_LINK_ID, info->link_id)) ||
	    nla_put_u32(msg, NL80211_ATTR_WIPHY_FREQ, KHZ_TO_MHZ((u32)info->freq)) ||
	    nla_put_u32(msg, NL80211_ATTR_WIPHY_FREQ_OFFSET,
			(u32)info->freq % 1000) ||
	    (info->sig_dbm &&
	     nla_put_u32(msg, NL80211_ATTR_RX_SIGNAL_DBM, (u32)info->sig_dbm)) ||
	    nla_put(msg, NL80211_ATTR_FRAME, (int)info->len, info->buf) ||
	    (info->flags &&
	     nla_put_u32(msg, NL80211_ATTR_RXMGMT_FLAGS, info->flags)) ||
	    (info->rx_tstamp &&
	     nla_put_u64_64bit(msg, NL80211_ATTR_RX_HW_TIMESTAMP, info->rx_tstamp,
			       NL80211_ATTR_PAD)) ||
	    (info->ack_tstamp &&
	     nla_put_u64_64bit(msg, NL80211_ATTR_TX_HW_TIMESTAMP, info->ack_tstamp,
			       NL80211_ATTR_PAD)))
		goto nla_put_failure;
	genlmsg_end(msg, hdr);
	return genlmsg_unicast(NULL, msg, nlportid);
nla_put_failure:
	nlmsg_free(msg);
	return -ENOBUFS;
}

static void nl80211_frame_tx_status(struct wireless_dev *wdev,
				    struct cfg80211_tx_status *status,
				    gfp_t gfp, enum nl80211_commands command)
{
	struct wiphy *wiphy = wdev->wiphy;
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(wiphy);
	struct net_device *netdev = wdev->netdev;
	sk_buff_t *msg;
	void *hdr;

	msg = nlmsg_new(100 + status->len, gfp);
	if (!msg)
		return;
	hdr = nl80211hdr_put(msg, 0, 0, 0, (u8)command);
	if (!hdr) {
		nlmsg_free(msg);
		return;
	}
	if (nla_put_u32(msg, NL80211_ATTR_WIPHY, (u32)rdev->wiphy_idx) ||
	    (netdev &&
	     nla_put_u32(msg, NL80211_ATTR_IFINDEX, (u32)netdev->ifindex)) ||
	    nla_put_u64_64bit(msg, NL80211_ATTR_WDEV, wdev_id(wdev),
			      NL80211_ATTR_PAD) ||
	    nla_put(msg, NL80211_ATTR_FRAME, (int)status->len, status->buf) ||
	    nla_put_u64_64bit(msg, NL80211_ATTR_COOKIE, status->cookie,
			      NL80211_ATTR_PAD) ||
	    (status->ack && nla_put_flag(msg, NL80211_ATTR_ACK)) ||
	    (status->tx_tstamp &&
	     nla_put_u64_64bit(msg, NL80211_ATTR_TX_HW_TIMESTAMP,
			       status->tx_tstamp, NL80211_ATTR_PAD)) ||
	    (status->ack_tstamp &&
	     nla_put_u64_64bit(msg, NL80211_ATTR_RX_HW_TIMESTAMP,
			       status->ack_tstamp, NL80211_ATTR_PAD)))
		goto nla_put_failure;
	genlmsg_end(msg, hdr);
	nl80211_mc(msg, NL80211_MCGRP_MLME, gfp);
	return;
nla_put_failure:
	nlmsg_free(msg);
}

void cfg80211_mgmt_tx_status_ext(struct wireless_dev *wdev,
				 struct cfg80211_tx_status *status, gfp_t gfp)
{
	nl80211_frame_tx_status(wdev, status, gfp, NL80211_CMD_FRAME_TX_STATUS);
}

void cfg80211_control_port_tx_status(struct wireless_dev *wdev, u64 cookie,
				     const u8 *buf, size_t len, bool ack,
				     gfp_t gfp)
{
	struct cfg80211_tx_status status = {
		.cookie = cookie,
		.buf = buf,
		.len = len,
		.ack = ack,
	};

	nl80211_frame_tx_status(wdev, &status, gfp,
				NL80211_CMD_CONTROL_PORT_FRAME_TX_STATUS);
}

/* A received EAPOL (control port) frame for the owner of the connection.
 * The skb holds the frame as Ethernet: skb->data at the Ethernet header
 * (destination, source, EtherType), the payload after it. */
bool cfg80211_rx_control_port(struct net_device *dev, struct sk_buff *skb,
			      bool unencrypted, int link_id)
{
	struct wireless_dev *wdev = dev->ieee80211_ptr;
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(wdev->wiphy);
	const u8 *data = skb->data;
	u32 nlportid = READ_ONCE(wdev->conn_owner_nlportid);
	sk_buff_t *msg;
	void *hdr;
	struct nlattr *frame;
	u16 proto;
	size_t plen;

	if (!nlportid || skb_headlen(skb) < ETH_HLEN)
		return false;
	proto = get_unaligned_be16(data + 12);
	plen = skb->len - ETH_HLEN;
	msg = nlmsg_new(100 + plen, GFP_ATOMIC);
	if (!msg)
		return false;
	hdr = nl80211hdr_put(msg, 0, 0, 0, NL80211_CMD_CONTROL_PORT_FRAME);
	if (!hdr) {
		nlmsg_free(msg);
		return false;
	}
	if (nla_put_u32(msg, NL80211_ATTR_WIPHY, (u32)rdev->wiphy_idx) ||
	    nla_put_u32(msg, NL80211_ATTR_IFINDEX, (u32)dev->ifindex) ||
	    nla_put_u64_64bit(msg, NL80211_ATTR_WDEV, wdev_id(wdev),
			      NL80211_ATTR_PAD) ||
	    nla_put(msg, NL80211_ATTR_MAC, ETH_ALEN, data + ETH_ALEN) ||
	    (link_id >= 0 && nla_put_u8(msg, NL80211_ATTR_MLO_LINK_ID, (u8)link_id)) ||
	    nla_put_u16(msg, NL80211_ATTR_CONTROL_PORT_ETHERTYPE, proto) ||
	    (unencrypted &&
	     nla_put_flag(msg, NL80211_ATTR_CONTROL_PORT_NO_ENCRYPT)))
		goto nla_put_failure;
	frame = nla_reserve(msg, NL80211_ATTR_FRAME, (int)plen);
	if (!frame)
		goto nla_put_failure;
	/* the payload may be in pieces (only the Ethernet header is
	 * linear) */
	if (skb_copy_bits(skb, ETH_HLEN, nla_data(frame), (unsigned int)plen))
		goto nla_put_failure;
	genlmsg_end(msg, hdr);
	return genlmsg_unicast(NULL, msg, nlportid) == 0;
nla_put_failure:
	nlmsg_free(msg);
	return false;
}

/* ===========================================================================
 * Stations
 * ======================================================================== */

void cfg80211_new_sta(struct wireless_dev *wdev, const u8 *mac_addr,
		      struct station_info *sinfo, gfp_t gfp)
{
	struct wiphy *wiphy = wdev->wiphy;
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(wiphy);
	sk_buff_t *msg;

	if (!wdev->netdev) {
		cfg80211_sinfo_release_content(sinfo);
		return;
	}
	msg = nlmsg_new(NLMSG_DEFAULT_SIZE, gfp);
	if (!msg) {
		cfg80211_sinfo_release_content(sinfo);
		return;
	}
	if (nl80211_send_station(msg, NL80211_CMD_NEW_STATION, 0, 0, 0, rdev,
				 wdev->netdev, mac_addr, sinfo, false) < 0) {
		nlmsg_free(msg);
		return;
	}
	nl80211_mc(msg, NL80211_MCGRP_MLME, gfp);
}

void cfg80211_del_sta_sinfo(struct wireless_dev *wdev, const u8 *mac_addr,
			    struct station_info *sinfo, gfp_t gfp)
{
	struct wiphy *wiphy = wdev->wiphy;
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(wiphy);
	struct station_info empty_sinfo = {};
	sk_buff_t *msg;

	if (!wdev->netdev) {
		if (sinfo)
			cfg80211_sinfo_release_content(sinfo);
		return;
	}
	if (!sinfo)
		sinfo = &empty_sinfo;
	msg = nlmsg_new(NLMSG_DEFAULT_SIZE, gfp);
	if (!msg) {
		cfg80211_sinfo_release_content(sinfo);
		return;
	}
	if (nl80211_send_station(msg, NL80211_CMD_DEL_STATION, 0, 0, 0, rdev,
				 wdev->netdev, mac_addr, sinfo, false) < 0) {
		nlmsg_free(msg);
		return;
	}
	nl80211_mc(msg, NL80211_MCGRP_MLME, gfp);
}

void cfg80211_conn_failed(struct net_device *dev, const u8 *mac_addr,
			  enum nl80211_connect_failed_reason reason, gfp_t gfp)
{
	struct wiphy *wiphy = dev->ieee80211_ptr->wiphy;
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(wiphy);
	sk_buff_t *msg;
	void *hdr;

	msg = nlmsg_new(NLMSG_GOODSIZE, gfp);
	if (!msg)
		return;
	hdr = nl80211hdr_put(msg, 0, 0, 0, NL80211_CMD_CONN_FAILED);
	if (!hdr) {
		nlmsg_free(msg);
		return;
	}
	if (nla_put_u32(msg, NL80211_ATTR_IFINDEX, (u32)dev->ifindex) ||
	    nla_put(msg, NL80211_ATTR_MAC, ETH_ALEN, mac_addr) ||
	    nla_put_u32(msg, NL80211_ATTR_CONN_FAILED_REASON, reason))
		goto nla_put_failure;
	genlmsg_end(msg, hdr);
	(void)rdev;
	nl80211_mc(msg, NL80211_MCGRP_MLME, gfp);
	return;
nla_put_failure:
	nlmsg_free(msg);
}

static bool __nl80211_unexpected_frame(struct net_device *dev, u8 cmd,
				       const u8 *addr, int link_id, gfp_t gfp)
{
	struct wireless_dev *wdev = dev->ieee80211_ptr;
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(wdev->wiphy);
	sk_buff_t *msg;
	void *hdr;
	u32 nlportid = READ_ONCE(wdev->unexpected_nlportid);

	if (!nlportid)
		return false;
	msg = nlmsg_new(100, gfp);
	if (!msg)
		return true;
	hdr = nl80211hdr_put(msg, 0, 0, 0, cmd);
	if (!hdr) {
		nlmsg_free(msg);
		return true;
	}
	if (nla_put_u32(msg, NL80211_ATTR_WIPHY, (u32)rdev->wiphy_idx) ||
	    nla_put_u32(msg, NL80211_ATTR_IFINDEX, (u32)dev->ifindex) ||
	    nla_put(msg, NL80211_ATTR_MAC, ETH_ALEN, addr) ||
	    (link_id >= 0 && nla_put_u8(msg, NL80211_ATTR_MLO_LINK_ID, (u8)link_id)))
		goto nla_put_failure;
	genlmsg_end(msg, hdr);
	genlmsg_unicast(NULL, msg, nlportid);
	return true;
nla_put_failure:
	nlmsg_free(msg);
	return true;
}

bool cfg80211_rx_spurious_frame(struct net_device *dev, const u8 *addr,
				int link_id, gfp_t gfp)
{
	struct wireless_dev *wdev = dev->ieee80211_ptr;

	if (WARN_ON(wdev->iftype != NL80211_IFTYPE_AP &&
		    wdev->iftype != NL80211_IFTYPE_P2P_GO))
		return false;
	return __nl80211_unexpected_frame(dev, NL80211_CMD_UNEXPECTED_FRAME, addr,
					  link_id, gfp);
}

bool cfg80211_rx_unexpected_4addr_frame(struct net_device *dev, const u8 *addr,
					int link_id, gfp_t gfp)
{
	struct wireless_dev *wdev = dev->ieee80211_ptr;

	if (WARN_ON(wdev->iftype != NL80211_IFTYPE_AP &&
		    wdev->iftype != NL80211_IFTYPE_P2P_GO &&
		    wdev->iftype != NL80211_IFTYPE_AP_VLAN))
		return false;
	return __nl80211_unexpected_frame(dev,
					  NL80211_CMD_UNEXPECTED_4ADDR_FRAME,
					  addr, link_id, gfp);
}

void cfg80211_probe_status(struct net_device *dev, const u8 *addr, u64 cookie,
			   int link_id, bool acked, s32 ack_signal,
			   bool is_valid_ack_signal, gfp_t gfp)
{
	struct wireless_dev *wdev = dev->ieee80211_ptr;
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(wdev->wiphy);
	sk_buff_t *msg;
	void *hdr;

	msg = nlmsg_new(NLMSG_DEFAULT_SIZE, gfp);
	if (!msg)
		return;
	hdr = nl80211hdr_put(msg, 0, 0, 0, NL80211_CMD_PROBE_CLIENT);
	if (!hdr) {
		nlmsg_free(msg);
		return;
	}
	if (nla_put_u32(msg, NL80211_ATTR_WIPHY, (u32)rdev->wiphy_idx) ||
	    nla_put_u32(msg, NL80211_ATTR_IFINDEX, (u32)dev->ifindex) ||
	    nla_put(msg, NL80211_ATTR_MAC, ETH_ALEN, addr) ||
	    nla_put_u64_64bit(msg, NL80211_ATTR_COOKIE, cookie, NL80211_ATTR_PAD) ||
	    (link_id >= 0 && nla_put_u8(msg, NL80211_ATTR_MLO_LINK_ID, (u8)link_id)) ||
	    (acked && nla_put_flag(msg, NL80211_ATTR_ACK)) ||
	    (is_valid_ack_signal &&
	     nla_put_s32(msg, NL80211_ATTR_ACK_SIGNAL, ack_signal)))
		goto nla_put_failure;
	genlmsg_end(msg, hdr);
	nl80211_mc(msg, NL80211_MCGRP_MLME, gfp);
	return;
nla_put_failure:
	nlmsg_free(msg);
}

void cfg80211_report_obss_beacon_khz(struct wiphy *wiphy, const u8 *frame,
				     size_t len, int freq, int sig_dbm)
{
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(wiphy);
	struct cfg80211_beacon_registration *reg;
	unsigned long flags;

	spin_lock_irqsave(&rdev->beacon_registrations_lock, flags);
	list_for_each_entry(reg, &rdev->beacon_registrations, list) {
		sk_buff_t *msg = nlmsg_new(len + 100, GFP_ATOMIC);
		void *hdr;

		if (!msg)
			break;
		hdr = nl80211hdr_put(msg, 0, 0, 0, NL80211_CMD_FRAME);
		if (!hdr) {
			nlmsg_free(msg);
			break;
		}
		if (nla_put_u32(msg, NL80211_ATTR_WIPHY, (u32)rdev->wiphy_idx) ||
		    (freq &&
		     (nla_put_u32(msg, NL80211_ATTR_WIPHY_FREQ,
				  KHZ_TO_MHZ((u32)freq)) ||
		      nla_put_u32(msg, NL80211_ATTR_WIPHY_FREQ_OFFSET,
				  (u32)freq % 1000))) ||
		    (sig_dbm &&
		     nla_put_u32(msg, NL80211_ATTR_RX_SIGNAL_DBM, (u32)sig_dbm)) ||
		    nla_put(msg, NL80211_ATTR_FRAME, (int)len, frame)) {
			nlmsg_free(msg);
			break;
		}
		genlmsg_end(msg, hdr);
		genlmsg_unicast(NULL, msg, reg->nlportid);
	}
	spin_unlock_irqrestore(&rdev->beacon_registrations_lock, flags);
}

/* ===========================================================================
 * Link quality, rekey, PMKSA candidates
 * ======================================================================== */

static sk_buff_t *cfg80211_prepare_cqm(struct net_device *dev, const u8 *mac,
				       gfp_t gfp, void ***cb)
{
	struct wireless_dev *wdev = dev->ieee80211_ptr;
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(wdev->wiphy);
	sk_buff_t *msg = nlmsg_new(NLMSG_DEFAULT_SIZE, gfp);
	void **cbp;
	void *hdr;

	if (!msg)
		return NULL;
	hdr = nl80211hdr_put(msg, 0, 0, 0, NL80211_CMD_NOTIFY_CQM);
	if (!hdr) {
		nlmsg_free(msg);
		return NULL;
	}
	if (nla_put_u32(msg, NL80211_ATTR_WIPHY, (u32)rdev->wiphy_idx) ||
	    nla_put_u32(msg, NL80211_ATTR_IFINDEX, (u32)dev->ifindex))
		goto nla_put_failure;
	if (mac && nla_put(msg, NL80211_ATTR_MAC, ETH_ALEN, mac))
		goto nla_put_failure;
	cbp = kmalloc(2 * sizeof(void *), gfp);
	if (!cbp)
		goto nla_put_failure;
	cbp[0] = hdr;
	cbp[1] = nla_nest_start_noflag(msg, NL80211_ATTR_CQM);
	if (!cbp[1]) {
		kfree(cbp);
		goto nla_put_failure;
	}
	*cb = cbp;
	return msg;
nla_put_failure:
	nlmsg_free(msg);
	return NULL;
}

static void cfg80211_send_cqm(sk_buff_t *msg, void **cb, gfp_t gfp)
{
	nla_nest_end(msg, cb[1]);
	genlmsg_end(msg, cb[0]);
	kfree(cb);
	nl80211_mc(msg, NL80211_MCGRP_MLME, gfp);
}

void cfg80211_send_cqm_rssi(struct net_device *dev,
			    enum nl80211_cqm_rssi_threshold_event rssi_event,
			    s32 rssi_level)
{
	sk_buff_t *msg;
	void **cb;

	if (WARN_ON(rssi_event != NL80211_CQM_RSSI_THRESHOLD_EVENT_LOW &&
		    rssi_event != NL80211_CQM_RSSI_THRESHOLD_EVENT_HIGH))
		return;
	msg = cfg80211_prepare_cqm(dev, NULL, GFP_KERNEL, &cb);
	if (!msg)
		return;
	if (nla_put_u32(msg, NL80211_ATTR_CQM_RSSI_THRESHOLD_EVENT, rssi_event))
		goto nla_put_failure;
	if (rssi_level && nla_put_s32(msg, NL80211_ATTR_CQM_RSSI_LEVEL, rssi_level))
		goto nla_put_failure;
	cfg80211_send_cqm(msg, cb, GFP_KERNEL);
	return;
nla_put_failure:
	kfree(cb);
	nlmsg_free(msg);
}

void cfg80211_cqm_rssi_notify(struct net_device *dev,
			      enum nl80211_cqm_rssi_threshold_event rssi_event,
			      s32 rssi_level, gfp_t gfp)
{
	struct wireless_dev *wdev = dev->ieee80211_ptr;
	struct cfg80211_cqm_config *cqm_config;

	(void)gfp;
	if (WARN_ON(rssi_event != NL80211_CQM_RSSI_THRESHOLD_EVENT_LOW &&
		    rssi_event != NL80211_CQM_RSSI_THRESHOLD_EVENT_HIGH))
		return;
	rcu_read_lock();
	cqm_config = rcu_dereference(wdev->cqm_config);
	if (cqm_config) {
		cqm_config->last_rssi_event_value = rssi_level;
		cqm_config->last_rssi_event_type = rssi_event;
		wiphy_work_queue(wdev->wiphy, &wdev->cqm_rssi_work);
	}
	rcu_read_unlock();
}

void cfg80211_cqm_config_free(struct wireless_dev *wdev)
{
	struct cfg80211_cqm_config *c = rcu_access_pointer(wdev->cqm_config);

	RCU_INIT_POINTER(wdev->cqm_config, NULL);
	if (c)
		kfree_rcu(c, rcu_head);
}

void cfg80211_cqm_txe_notify(struct net_device *dev, const u8 *peer,
			     u32 num_packets, u32 rate, u32 intvl, gfp_t gfp)
{
	sk_buff_t *msg;
	void **cb;

	msg = cfg80211_prepare_cqm(dev, peer, gfp, &cb);
	if (!msg)
		return;
	if (nla_put_u32(msg, NL80211_ATTR_CQM_TXE_PKTS, num_packets) ||
	    nla_put_u32(msg, NL80211_ATTR_CQM_TXE_RATE, rate) ||
	    nla_put_u32(msg, NL80211_ATTR_CQM_TXE_INTVL, intvl)) {
		kfree(cb);
		nlmsg_free(msg);
		return;
	}
	cfg80211_send_cqm(msg, cb, gfp);
}

void cfg80211_cqm_pktloss_notify(struct net_device *dev, const u8 *peer,
				 u32 num_packets, gfp_t gfp)
{
	sk_buff_t *msg;
	void **cb;

	msg = cfg80211_prepare_cqm(dev, peer, gfp, &cb);
	if (!msg)
		return;
	if (nla_put_u32(msg, NL80211_ATTR_CQM_PKT_LOSS_EVENT, num_packets)) {
		kfree(cb);
		nlmsg_free(msg);
		return;
	}
	cfg80211_send_cqm(msg, cb, gfp);
}

void cfg80211_cqm_beacon_loss_notify(struct net_device *dev, gfp_t gfp)
{
	sk_buff_t *msg;
	void **cb;

	msg = cfg80211_prepare_cqm(dev, NULL, gfp, &cb);
	if (!msg)
		return;
	if (nla_put_flag(msg, NL80211_ATTR_CQM_BEACON_LOSS_EVENT)) {
		kfree(cb);
		nlmsg_free(msg);
		return;
	}
	cfg80211_send_cqm(msg, cb, gfp);
}

void cfg80211_gtk_rekey_notify(struct net_device *dev, const u8 *bssid,
			       const u8 *replay_ctr, gfp_t gfp)
{
	struct wireless_dev *wdev = dev->ieee80211_ptr;
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(wdev->wiphy);
	sk_buff_t *msg;
	struct nlattr *rekey_attr;
	void *hdr;

	msg = nlmsg_new(NLMSG_DEFAULT_SIZE, gfp);
	if (!msg)
		return;
	hdr = nl80211hdr_put(msg, 0, 0, 0, NL80211_CMD_SET_REKEY_OFFLOAD);
	if (!hdr) {
		nlmsg_free(msg);
		return;
	}
	if (nla_put_u32(msg, NL80211_ATTR_WIPHY, (u32)rdev->wiphy_idx) ||
	    nla_put_u32(msg, NL80211_ATTR_IFINDEX, (u32)dev->ifindex) ||
	    nla_put(msg, NL80211_ATTR_MAC, ETH_ALEN, bssid))
		goto nla_put_failure;
	rekey_attr = nla_nest_start_noflag(msg, NL80211_ATTR_REKEY_DATA);
	if (!rekey_attr)
		goto nla_put_failure;
	if (nla_put(msg, NL80211_REKEY_DATA_REPLAY_CTR, NL80211_REPLAY_CTR_LEN,
		    replay_ctr))
		goto nla_put_failure;
	nla_nest_end(msg, rekey_attr);
	genlmsg_end(msg, hdr);
	nl80211_mc(msg, NL80211_MCGRP_MLME, gfp);
	return;
nla_put_failure:
	nlmsg_free(msg);
}

void cfg80211_pmksa_candidate_notify(struct net_device *dev, int index,
				     const u8 *bssid, bool preauth, gfp_t gfp)
{
	struct wireless_dev *wdev = dev->ieee80211_ptr;
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(wdev->wiphy);
	sk_buff_t *msg;
	struct nlattr *attr;
	void *hdr;

	msg = nlmsg_new(NLMSG_DEFAULT_SIZE, gfp);
	if (!msg)
		return;
	hdr = nl80211hdr_put(msg, 0, 0, 0, NL80211_CMD_PMKSA_CANDIDATE);
	if (!hdr) {
		nlmsg_free(msg);
		return;
	}
	if (nla_put_u32(msg, NL80211_ATTR_WIPHY, (u32)rdev->wiphy_idx) ||
	    nla_put_u32(msg, NL80211_ATTR_IFINDEX, (u32)dev->ifindex))
		goto nla_put_failure;
	attr = nla_nest_start_noflag(msg, NL80211_ATTR_PMKSA_CANDIDATE);
	if (!attr)
		goto nla_put_failure;
	if (nla_put_u32(msg, NL80211_PMKSA_CANDIDATE_INDEX, (u32)index) ||
	    nla_put(msg, NL80211_PMKSA_CANDIDATE_BSSID, ETH_ALEN, bssid) ||
	    (preauth && nla_put_flag(msg, NL80211_PMKSA_CANDIDATE_PREAUTH)))
		goto nla_put_failure;
	nla_nest_end(msg, attr);
	genlmsg_end(msg, hdr);
	nl80211_mc(msg, NL80211_MCGRP_MLME, gfp);
	return;
nla_put_failure:
	nlmsg_free(msg);
}

/* ===========================================================================
 * Channel switches, radar, access point state
 * ======================================================================== */

void nl80211_ch_switch_notify(struct cfg80211_registered_device *rdev,
			      struct net_device *netdev, unsigned int link_id,
			      struct cfg80211_chan_def *chandef, gfp_t gfp,
			      enum nl80211_commands notif, u8 count, bool quiet)
{
	struct wireless_dev *wdev = netdev->ieee80211_ptr;
	sk_buff_t *msg;
	void *hdr;

	msg = nlmsg_new(NLMSG_DEFAULT_SIZE, gfp);
	if (!msg)
		return;
	hdr = nl80211hdr_put(msg, 0, 0, 0, (u8)notif);
	if (!hdr) {
		nlmsg_free(msg);
		return;
	}
	if (nla_put_u32(msg, NL80211_ATTR_IFINDEX, (u32)netdev->ifindex))
		goto nla_put_failure;
	if (nl80211_send_chandef(msg, chandef))
		goto nla_put_failure;
	if (wdev->valid_links &&
	    nla_put_u8(msg, NL80211_ATTR_MLO_LINK_ID, (u8)link_id))
		goto nla_put_failure;
	if (notif == NL80211_CMD_CH_SWITCH_STARTED_NOTIFY &&
	    (nla_put_u32(msg, NL80211_ATTR_CH_SWITCH_COUNT, count) ||
	     (quiet && nla_put_flag(msg, NL80211_ATTR_CH_SWITCH_BLOCK_TX))))
		goto nla_put_failure;
	genlmsg_end(msg, hdr);
	(void)rdev;
	nl80211_mc(msg, NL80211_MCGRP_MLME, gfp);
	return;
nla_put_failure:
	nlmsg_free(msg);
}

void nl80211_radar_notify(struct cfg80211_registered_device *rdev,
			  const struct cfg80211_chan_def *chandef,
			  enum nl80211_radar_event event,
			  struct net_device *netdev, gfp_t gfp)
{
	sk_buff_t *msg;
	void *hdr;

	msg = nlmsg_new(NLMSG_DEFAULT_SIZE, gfp);
	if (!msg)
		return;
	hdr = nl80211hdr_put(msg, 0, 0, 0, NL80211_CMD_RADAR_DETECT);
	if (!hdr) {
		nlmsg_free(msg);
		return;
	}
	if (nla_put_u32(msg, NL80211_ATTR_WIPHY, (u32)rdev->wiphy_idx))
		goto nla_put_failure;
	/* NOP and radar events don't need a netdev parameter */
	if (netdev) {
		struct wireless_dev *wdev = netdev->ieee80211_ptr;

		if (nla_put_u32(msg, NL80211_ATTR_IFINDEX, (u32)netdev->ifindex) ||
		    nla_put_u64_64bit(msg, NL80211_ATTR_WDEV, wdev_id(wdev),
				      NL80211_ATTR_PAD))
			goto nla_put_failure;
	}
	if (nla_put_u32(msg, NL80211_ATTR_RADAR_EVENT, event))
		goto nla_put_failure;
	if (nl80211_send_chandef(msg, chandef))
		goto nla_put_failure;
	genlmsg_end(msg, hdr);
	nl80211_mc(msg, NL80211_MCGRP_MLME, gfp);
	return;
nla_put_failure:
	nlmsg_free(msg);
}

static void nl80211_send_ap_event(struct wireless_dev *wdev,
				  unsigned int link_id, u8 cmd)
{
	struct wiphy *wiphy = wdev->wiphy;
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(wiphy);
	sk_buff_t *msg;
	void *hdr;

	msg = nlmsg_new(NLMSG_DEFAULT_SIZE, GFP_KERNEL);
	if (!msg)
		return;
	hdr = nl80211hdr_put(msg, 0, 0, 0, cmd);
	if (!hdr)
		goto out;
	if (nla_put_u32(msg, NL80211_ATTR_WIPHY, (u32)rdev->wiphy_idx) ||
	    (wdev->netdev &&
	     nla_put_u32(msg, NL80211_ATTR_IFINDEX, (u32)wdev->netdev->ifindex)) ||
	    nla_put_u64_64bit(msg, NL80211_ATTR_WDEV, wdev_id(wdev),
			      NL80211_ATTR_PAD) ||
	    (wdev->valid_links &&
	     nla_put_u8(msg, NL80211_ATTR_MLO_LINK_ID, (u8)link_id)))
		goto out;
	genlmsg_end(msg, hdr);
	nl80211_mc(msg, NL80211_MCGRP_MLME, GFP_KERNEL);
	return;
out:
	nlmsg_free(msg);
}

void nl80211_send_ap_stopped(struct wireless_dev *wdev, unsigned int link_id)
{
	nl80211_send_ap_event(wdev, link_id, NL80211_CMD_STOP_AP);
}

void nl80211_send_ap_started(struct wireless_dev *wdev, unsigned int link_id)
{
	(void)wdev;
	(void)link_id;
	/* starting an access point is answered to the requester; no
	 * multicast event exists for it */
}

void cfg80211_sta_opmode_change_notify(struct net_device *dev, const u8 *mac,
				       struct sta_opmode_info *sta_opmode,
				       gfp_t gfp)
{
	struct wireless_dev *wdev = dev->ieee80211_ptr;
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(wdev->wiphy);
	sk_buff_t *msg;
	void *hdr;

	if (WARN_ON(!mac))
		return;
	msg = nlmsg_new(NLMSG_DEFAULT_SIZE, gfp);
	if (!msg)
		return;
	hdr = nl80211hdr_put(msg, 0, 0, 0, NL80211_CMD_STA_OPMODE_CHANGED);
	if (!hdr) {
		nlmsg_free(msg);
		return;
	}
	if (nla_put_u32(msg, NL80211_ATTR_WIPHY, (u32)rdev->wiphy_idx))
		goto nla_put_failure;
	if (nla_put_u32(msg, NL80211_ATTR_IFINDEX, (u32)dev->ifindex))
		goto nla_put_failure;
	if (nla_put(msg, NL80211_ATTR_MAC, ETH_ALEN, mac))
		goto nla_put_failure;
	if ((sta_opmode->changed & STA_OPMODE_SMPS_MODE_CHANGED) &&
	    nla_put_u8(msg, NL80211_ATTR_SMPS_MODE, (u8)sta_opmode->smps_mode))
		goto nla_put_failure;
	if ((sta_opmode->changed & STA_OPMODE_MAX_BW_CHANGED) &&
	    nla_put_u32(msg, NL80211_ATTR_CHANNEL_WIDTH, sta_opmode->bw))
		goto nla_put_failure;
	if ((sta_opmode->changed & STA_OPMODE_N_SS_CHANGED) &&
	    nla_put_u8(msg, NL80211_ATTR_NSS, sta_opmode->rx_nss))
		goto nla_put_failure;
	genlmsg_end(msg, hdr);
	nl80211_mc(msg, NL80211_MCGRP_MLME, gfp);
	return;
nla_put_failure:
	nlmsg_free(msg);
}

/* ===========================================================================
 * Other notifications
 * ======================================================================== */

void cfg80211_tdls_oper_request(struct net_device *dev, const u8 *peer,
				enum nl80211_tdls_operation oper,
				u16 reason_code, gfp_t gfp)
{
	struct wireless_dev *wdev = dev->ieee80211_ptr;
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(wdev->wiphy);
	sk_buff_t *msg;
	void *hdr;

	msg = nlmsg_new(NLMSG_DEFAULT_SIZE, gfp);
	if (!msg)
		return;
	hdr = nl80211hdr_put(msg, 0, 0, 0, NL80211_CMD_TDLS_OPER);
	if (!hdr) {
		nlmsg_free(msg);
		return;
	}
	if (nla_put_u32(msg, NL80211_ATTR_WIPHY, (u32)rdev->wiphy_idx) ||
	    nla_put_u32(msg, NL80211_ATTR_IFINDEX, (u32)dev->ifindex) ||
	    nla_put_u8(msg, NL80211_ATTR_TDLS_OPERATION, (u8)oper) ||
	    nla_put(msg, NL80211_ATTR_MAC, ETH_ALEN, peer) ||
	    (reason_code > 0 &&
	     nla_put_u16(msg, NL80211_ATTR_REASON_CODE, reason_code)))
		goto nla_put_failure;
	genlmsg_end(msg, hdr);
	nl80211_mc(msg, NL80211_MCGRP_MLME, gfp);
	return;
nla_put_failure:
	nlmsg_free(msg);
}

void cfg80211_ft_event(struct net_device *netdev,
		       struct cfg80211_ft_event_params *ft_event)
{
	struct wiphy *wiphy = netdev->ieee80211_ptr->wiphy;
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(wiphy);
	sk_buff_t *msg;
	void *hdr;

	if (!ft_event->target_ap)
		return;
	msg = nlmsg_new(100 + ft_event->ies_len + ft_event->ric_ies_len,
			GFP_KERNEL);
	if (!msg)
		return;
	hdr = nl80211hdr_put(msg, 0, 0, 0, NL80211_CMD_FT_EVENT);
	if (!hdr)
		goto out;
	if (nla_put_u32(msg, NL80211_ATTR_WIPHY, (u32)rdev->wiphy_idx) ||
	    nla_put_u32(msg, NL80211_ATTR_IFINDEX, (u32)netdev->ifindex) ||
	    nla_put(msg, NL80211_ATTR_MAC, ETH_ALEN, ft_event->target_ap))
		goto out;
	if (ft_event->ies &&
	    nla_put(msg, NL80211_ATTR_IE, (int)ft_event->ies_len, ft_event->ies))
		goto out;
	if (ft_event->ric_ies &&
	    nla_put(msg, NL80211_ATTR_IE_RIC, (int)ft_event->ric_ies_len,
		    ft_event->ric_ies))
		goto out;
	genlmsg_end(msg, hdr);
	nl80211_mc(msg, NL80211_MCGRP_MLME, GFP_KERNEL);
	return;
out:
	nlmsg_free(msg);
}

void cfg80211_report_wowlan_wakeup(struct wireless_dev *wdev,
				   struct cfg80211_wowlan_wakeup *wakeup,
				   gfp_t gfp)
{
	(void)wdev;
	(void)wakeup;
	(void)gfp;
	/* no wake-on-WLAN support (no suspend) */
}

void cfg80211_crit_proto_stopped(struct wireless_dev *wdev, gfp_t gfp)
{
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(wdev->wiphy);
	sk_buff_t *msg;
	void *hdr;
	u32 nlportid;

	nlportid = READ_ONCE(rdev->crit_proto_nlportid);
	if (!nlportid)
		return;
	msg = nlmsg_new(NLMSG_DEFAULT_SIZE, gfp);
	if (!msg)
		return;
	hdr = nl80211hdr_put(msg, 0, 0, 0, NL80211_CMD_CRIT_PROTOCOL_STOP);
	if (!hdr)
		goto nla_put_failure;
	if (nla_put_u32(msg, NL80211_ATTR_WIPHY, (u32)rdev->wiphy_idx) ||
	    nla_put_u64_64bit(msg, NL80211_ATTR_WDEV, wdev_id(wdev),
			      NL80211_ATTR_PAD))
		goto nla_put_failure;
	genlmsg_end(msg, hdr);
	WRITE_ONCE(rdev->crit_proto_nlportid, 0);
	genlmsg_unicast(NULL, msg, nlportid);
	return;
nla_put_failure:
	nlmsg_free(msg);
}

int cfg80211_external_auth_request(struct net_device *dev,
				   struct cfg80211_external_auth_params *params,
				   gfp_t gfp)
{
	struct wireless_dev *wdev = dev->ieee80211_ptr;
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(wdev->wiphy);
	sk_buff_t *msg;
	void *hdr;

	if (!wdev->conn_owner_nlportid)
		return -EINVAL;
	msg = nlmsg_new(NLMSG_DEFAULT_SIZE, gfp);
	if (!msg)
		return -ENOMEM;
	hdr = nl80211hdr_put(msg, 0, 0, 0, NL80211_CMD_EXTERNAL_AUTH);
	if (!hdr)
		goto nla_put_failure;
	/* The SAE suite goes big-endian, as the established interface has
	 * it (supplicants of every age read it that way); every other suite
	 * in host order. */
	if (params->key_mgmt_suite == WLAN_AKM_SUITE_SAE ?
		    nla_put_be32(msg, NL80211_ATTR_AKM_SUITES,
				 cpu_to_be32(WLAN_AKM_SUITE_SAE)) :
		    nla_put_u32(msg, NL80211_ATTR_AKM_SUITES,
				params->key_mgmt_suite))
		goto nla_put_failure;
	if (nla_put_u32(msg, NL80211_ATTR_WIPHY, (u32)rdev->wiphy_idx) ||
	    nla_put_u32(msg, NL80211_ATTR_IFINDEX, (u32)dev->ifindex) ||
	    nla_put_u32(msg, NL80211_ATTR_EXTERNAL_AUTH_ACTION, params->action) ||
	    nla_put(msg, NL80211_ATTR_BSSID, ETH_ALEN, params->bssid) ||
	    nla_put(msg, NL80211_ATTR_SSID, params->ssid.ssid_len,
		    params->ssid.ssid) ||
	    (!is_zero_ether_addr(params->mld_addr) &&
	     nla_put(msg, NL80211_ATTR_MLD_ADDR, ETH_ALEN, params->mld_addr)))
		goto nla_put_failure;
	genlmsg_end(msg, hdr);
	genlmsg_unicast(NULL, msg, wdev->conn_owner_nlportid);
	return 0;
nla_put_failure:
	nlmsg_free(msg);
	return -ENOBUFS;
}

void cfg80211_assoc_comeback(struct net_device *netdev, const u8 *ap_addr,
			     u32 timeout)
{
	struct wireless_dev *wdev = netdev->ieee80211_ptr;
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(wdev->wiphy);
	sk_buff_t *msg;
	void *hdr;

	msg = nlmsg_new(NLMSG_DEFAULT_SIZE, GFP_KERNEL);
	if (!msg)
		return;
	hdr = nl80211hdr_put(msg, 0, 0, 0, NL80211_CMD_ASSOC_COMEBACK);
	if (!hdr)
		goto nla_put_failure;
	if (nla_put_u32(msg, NL80211_ATTR_IFINDEX, (u32)netdev->ifindex) ||
	    nla_put(msg, NL80211_ATTR_MAC, ETH_ALEN, ap_addr) ||
	    nla_put_u32(msg, NL80211_ATTR_TIMEOUT, timeout))
		goto nla_put_failure;
	genlmsg_end(msg, hdr);
	(void)rdev;
	nl80211_mc(msg, NL80211_MCGRP_MLME, GFP_KERNEL);
	return;
nla_put_failure:
	nlmsg_free(msg);
}

void nl80211_send_owe_info(struct net_device *netdev,
			   struct cfg80211_update_owe_info *owe_info)
{
	cfg80211_update_owe_info_event(netdev, owe_info, GFP_KERNEL);
}

void cfg80211_update_owe_info_event(struct net_device *netdev,
				    struct cfg80211_update_owe_info *owe_info,
				    gfp_t gfp)
{
	struct wiphy *wiphy = netdev->ieee80211_ptr->wiphy;
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(wiphy);
	sk_buff_t *msg;
	void *hdr;

	msg = nlmsg_new(NLMSG_DEFAULT_SIZE, gfp);
	if (!msg)
		return;
	hdr = nl80211hdr_put(msg, 0, 0, 0, NL80211_CMD_UPDATE_OWE_INFO);
	if (!hdr)
		goto nla_put_failure;
	if (nla_put_u32(msg, NL80211_ATTR_WIPHY, (u32)rdev->wiphy_idx) ||
	    nla_put_u32(msg, NL80211_ATTR_IFINDEX, (u32)netdev->ifindex) ||
	    nla_put(msg, NL80211_ATTR_MAC, ETH_ALEN, owe_info->peer))
		goto nla_put_failure;
	if (!owe_info->ie_len ||
	    nla_put(msg, NL80211_ATTR_IE, (int)owe_info->ie_len, owe_info->ie))
		goto nla_put_failure;
	if (owe_info->assoc_link_id != -1) {
		if (nla_put_u8(msg, NL80211_ATTR_MLO_LINK_ID,
			       (u8)owe_info->assoc_link_id))
			goto nla_put_failure;
		if (!is_zero_ether_addr(owe_info->peer_mld_addr) &&
		    nla_put(msg, NL80211_ATTR_MLD_ADDR, ETH_ALEN,
			    owe_info->peer_mld_addr))
			goto nla_put_failure;
	}
	genlmsg_end(msg, hdr);
	nl80211_mc(msg, NL80211_MCGRP_MLME, gfp);
	return;
nla_put_failure:
	genlmsg_cancel(msg, hdr);
	nlmsg_free(msg);
}

int cfg80211_bss_color_notify(struct net_device *dev, enum nl80211_commands cmd,
			      u8 count, u64 color_bitmap, u8 link_id)
{
	struct wireless_dev *wdev = dev->ieee80211_ptr;
	struct wiphy *wiphy = wdev->wiphy;
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(wiphy);
	sk_buff_t *msg;
	void *hdr;

	lockdep_assert_wiphy(wdev->wiphy);
	msg = nlmsg_new(NLMSG_DEFAULT_SIZE, GFP_KERNEL);
	if (!msg)
		return -ENOMEM;
	hdr = nl80211hdr_put(msg, 0, 0, 0, (u8)cmd);
	if (!hdr)
		goto nla_put_failure;
	if (nla_put_u32(msg, NL80211_ATTR_IFINDEX, (u32)dev->ifindex))
		goto nla_put_failure;
	if (wdev->valid_links &&
	    nla_put_u8(msg, NL80211_ATTR_MLO_LINK_ID, link_id))
		goto nla_put_failure;
	if (cmd == NL80211_CMD_COLOR_CHANGE_STARTED &&
	    nla_put_u32(msg, NL80211_ATTR_COLOR_CHANGE_COUNT, count))
		goto nla_put_failure;
	if (cmd == NL80211_CMD_OBSS_COLOR_COLLISION &&
	    nla_put_u64_64bit(msg, NL80211_ATTR_OBSS_COLOR_BITMAP, color_bitmap,
			      NL80211_ATTR_PAD))
		goto nla_put_failure;
	genlmsg_end(msg, hdr);
	(void)rdev;
	return genlmsg_multicast_netns(&nl80211_fam, NULL, msg, 0,
				       NL80211_MCGRP_MLME, GFP_KERNEL);
nla_put_failure:
	nlmsg_free(msg);
	return -EINVAL;
}

void cfg80211_links_removed(struct net_device *dev, u16 link_mask)
{
	struct wireless_dev *wdev = dev->ieee80211_ptr;

	lockdep_assert_wiphy(wdev->wiphy);
	/* multi-link connections are not offered by this core yet */
	(void)link_mask;
}

void cfg80211_mlo_reconf_add_done(struct net_device *dev,
				  struct cfg80211_mlo_reconf_done_data *data)
{
	(void)dev;
	/* the BSSes handed over are given back */
	for (unsigned int i = 0; i < ARRAY_SIZE(data->links); i++) {
		if (!data->links[i].bss)
			continue;
		cfg80211_unhold_bss(bss_from_pub(data->links[i].bss));
		cfg80211_put_bss(dev->ieee80211_ptr->wiphy, data->links[i].bss);
	}
}

void cfg80211_epcs_changed(struct net_device *netdev, bool enabled)
{
	(void)netdev;
	(void)enabled;
}

void cfg80211_notify_new_peer_candidate(struct net_device *dev, const u8 *addr,
					const u8 *ie, size_t ie_len, int sig_dbm,
					gfp_t gfp)
{
	struct wireless_dev *wdev = dev->ieee80211_ptr;
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(wdev->wiphy);
	sk_buff_t *msg;
	void *hdr;

	if (WARN_ON(wdev->iftype != NL80211_IFTYPE_MESH_POINT))
		return;
	msg = nlmsg_new(100 + ie_len, gfp);
	if (!msg)
		return;
	hdr = nl80211hdr_put(msg, 0, 0, 0, NL80211_CMD_NEW_PEER_CANDIDATE);
	if (!hdr) {
		nlmsg_free(msg);
		return;
	}
	if (nla_put_u32(msg, NL80211_ATTR_WIPHY, (u32)rdev->wiphy_idx) ||
	    nla_put_u32(msg, NL80211_ATTR_IFINDEX, (u32)dev->ifindex) ||
	    nla_put(msg, NL80211_ATTR_MAC, ETH_ALEN, addr) ||
	    (ie_len && ie && nla_put(msg, NL80211_ATTR_IE, (int)ie_len, ie)) ||
	    (sig_dbm && nla_put_u32(msg, NL80211_ATTR_RX_SIGNAL_DBM, (u32)sig_dbm)))
		goto nla_put_failure;
	genlmsg_end(msg, hdr);
	nl80211_mc(msg, NL80211_MCGRP_MLME, gfp);
	return;
nla_put_failure:
	nlmsg_free(msg);
}

void cfg80211_incumbent_signal_notify(struct wiphy *wiphy,
				      const struct cfg80211_chan_def *chandef,
				      u32 signal_interference_bitmap, gfp_t gfp)
{
	(void)wiphy;
	(void)chandef;
	(void)signal_interference_bitmap;
	(void)gfp;
}

/* ===========================================================================
 * NAN and peer measurement: not offered by any driver here.  The
 * functions exist for the API; they free what they are given.
 * ======================================================================== */

void cfg80211_free_nan_func(struct cfg80211_nan_func *f)
{
	if (!f)
		return;
	kfree(f->serv_spec_info);
	kfree(f->srf_bf);
	kfree(f->srf_macs);
	for (int i = 0; i < f->num_rx_filters; i++)
		kfree(f->rx_filters[i].filter);
	for (int i = 0; i < f->num_tx_filters; i++)
		kfree(f->tx_filters[i].filter);
	kfree(f->rx_filters);
	kfree(f->tx_filters);
	kfree(f);
}

void cfg80211_nan_match(struct wireless_dev *wdev,
			struct cfg80211_nan_match_params *match, gfp_t gfp)
{
	(void)wdev;
	(void)match;
	(void)gfp;
}

void cfg80211_nan_func_terminated(struct wireless_dev *wdev, u8 inst_id,
				  enum nl80211_nan_func_term_reason reason,
				  u64 cookie, gfp_t gfp)
{
	(void)wdev;
	(void)inst_id;
	(void)reason;
	(void)cookie;
	(void)gfp;
}

void cfg80211_nan_sched_update_done(struct wireless_dev *wdev, bool success,
				    gfp_t gfp)
{
	(void)wdev;
	(void)success;
	(void)gfp;
}

void cfg80211_next_nan_dw_notif(struct wireless_dev *wdev,
				struct ieee80211_channel *chan, gfp_t gfp)
{
	(void)wdev;
	(void)chan;
	(void)gfp;
}

void cfg80211_nan_cluster_joined(struct wireless_dev *wdev,
				 const u8 *cluster_id, bool new_cluster,
				 gfp_t gfp)
{
	(void)wdev;
	(void)cluster_id;
	(void)new_cluster;
	(void)gfp;
}

void cfg80211_nan_ulw_update(struct wireless_dev *wdev, const u8 *ulw,
			     size_t ulw_len, gfp_t gfp)
{
	(void)wdev;
	(void)ulw;
	(void)ulw_len;
	(void)gfp;
}

void cfg80211_nan_channel_evac(struct wireless_dev *wdev,
			       const struct cfg80211_chan_def *chandef,
			       gfp_t gfp)
{
	(void)wdev;
	(void)chandef;
	(void)gfp;
}

void cfg80211_pmsr_report(struct wireless_dev *wdev,
			  struct cfg80211_pmsr_request *req,
			  struct cfg80211_pmsr_result *result, gfp_t gfp)
{
	(void)wdev;
	(void)req;
	(void)result;
	(void)gfp;
}

void cfg80211_pmsr_complete(struct wireless_dev *wdev,
			    struct cfg80211_pmsr_request *req, gfp_t gfp)
{
	(void)wdev;
	(void)gfp;
	kfree(req);
}

/* ===========================================================================
 * Vendor and test-mode messages of drivers
 * ======================================================================== */

static sk_buff_t *__cfg80211_alloc_vendor_skb(struct cfg80211_registered_device *rdev,
					      struct wireless_dev *wdev,
					      int approxlen, u32 portid, u32 seq,
					      enum nl80211_commands cmd,
					      enum nl80211_attrs attr,
					      const struct nl80211_vendor_cmd_info *info,
					      gfp_t gfp)
{
	sk_buff_t *skb;
	void *hdr;
	struct nlattr *data;

	skb = nlmsg_new((size_t)approxlen + 100, gfp);
	if (!skb)
		return NULL;
	hdr = nl80211hdr_put(skb, portid, seq, 0, (u8)cmd);
	if (!hdr) {
		kfree_skb(skb);
		return NULL;
	}
	if (nla_put_u32(skb, NL80211_ATTR_WIPHY, (u32)rdev->wiphy_idx))
		goto nla_put_failure;
	if (info) {
		if (nla_put_u32(skb, NL80211_ATTR_VENDOR_ID, info->vendor_id))
			goto nla_put_failure;
		if (nla_put_u32(skb, NL80211_ATTR_VENDOR_SUBCMD, info->subcmd))
			goto nla_put_failure;
	}
	if (wdev) {
		if (nla_put_u64_64bit(skb, NL80211_ATTR_WDEV, wdev_id(wdev),
				      NL80211_ATTR_PAD))
			goto nla_put_failure;
		if (wdev->netdev &&
		    nla_put_u32(skb, NL80211_ATTR_IFINDEX, (u32)wdev->netdev->ifindex))
			goto nla_put_failure;
	}
	data = nla_nest_start_noflag(skb, (int)attr);
	if (!data)
		goto nla_put_failure;
	/* the bookkeeping lives in the skb's control block */
	((void **)skb->cb)[0] = rdev;
	((void **)skb->cb)[1] = hdr;
	((void **)skb->cb)[2] = data;
	return skb;
nla_put_failure:
	kfree_skb(skb);
	return NULL;
}

struct sk_buff *__cfg80211_alloc_event_skb(struct wiphy *wiphy,
					   struct wireless_dev *wdev,
					   enum nl80211_commands cmd,
					   enum nl80211_attrs attr,
					   unsigned int portid, int vendor_event_idx,
					   int approxlen, gfp_t gfp)
{
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(wiphy);
	const struct nl80211_vendor_cmd_info *info;

	switch (cmd) {
	case NL80211_CMD_TESTMODE:
		if (WARN_ON(vendor_event_idx != -1))
			return NULL;
		info = NULL;
		break;
	case NL80211_CMD_VENDOR:
		if (WARN_ON(vendor_event_idx < 0 ||
			    vendor_event_idx >= wiphy->n_vendor_events))
			return NULL;
		info = &wiphy->vendor_events[vendor_event_idx];
		break;
	default:
		WARN_ON(1);
		return NULL;
	}
	{
		sk_buff_t *skb = __cfg80211_alloc_vendor_skb(rdev, wdev, approxlen,
							     portid, 0, cmd, attr,
							     info, gfp);

		if (skb)
			((uintptr_t *)skb->cb)[3] = portid;
		return skb;
	}
}

void __cfg80211_send_event_skb(struct sk_buff *skb, gfp_t gfp)
{
	struct cfg80211_registered_device *rdev = ((void **)skb->cb)[0];
	void *hdr = ((void **)skb->cb)[1];
	struct nlmsghdr *nlhdr = nlmsg_hdr(skb);
	struct nlattr *data = ((void **)skb->cb)[2];
	unsigned int portid = (unsigned int)((uintptr_t *)skb->cb)[3];
	enum nl80211_multicast_groups mcgrp = NL80211_MCGRP_TESTMODE;

	(void)rdev;
	/* clear CB data for netlink core to own from now on */
	memset(skb->cb, 0, sizeof(skb->cb));
	if (WARN_ON(!data)) {
		kfree_skb(skb);
		return;
	}
	nla_nest_end(skb, data);
	genlmsg_end(skb, hdr);
	if (nlhdr->nlmsg_len >= NLMSG_HDRLEN + GENL_HDRLEN &&
	    ((struct genlmsghdr *)nlmsg_data(nlhdr))->cmd == NL80211_CMD_VENDOR)
		mcgrp = NL80211_MCGRP_VENDOR;
	if (portid)
		genlmsg_unicast(NULL, skb, portid);
	else
		genlmsg_multicast_netns(&nl80211_fam, NULL, skb, 0, mcgrp, gfp);
}

struct sk_buff *__cfg80211_alloc_reply_skb(struct wiphy *wiphy,
					   enum nl80211_commands cmd,
					   enum nl80211_attrs attr,
					   int approxlen)
{
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(wiphy);

	if (WARN_ON(!rdev->cur_cmd_info))
		return NULL;
	return __cfg80211_alloc_vendor_skb(rdev, NULL, approxlen,
					   rdev->cur_cmd_info->snd_portid,
					   rdev->cur_cmd_info->snd_seq, cmd, attr,
					   NULL, GFP_KERNEL);
}

int cfg80211_vendor_cmd_reply(struct sk_buff *skb)
{
	struct cfg80211_registered_device *rdev = ((void **)skb->cb)[0];
	void *hdr = ((void **)skb->cb)[1];
	struct nlattr *data = ((void **)skb->cb)[2];

	/* clear CB data for netlink core to own from now on */
	memset(skb->cb, 0, sizeof(skb->cb));
	if (WARN_ON(!rdev->cur_cmd_info)) {
		kfree_skb(skb);
		return -EINVAL;
	}
	nla_nest_end(skb, data);
	genlmsg_end(skb, hdr);
	return genlmsg_reply(skb, rdev->cur_cmd_info);
}

unsigned int cfg80211_vendor_cmd_get_sender(struct wiphy *wiphy)
{
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(wiphy);

	if (WARN_ON(!rdev->cur_cmd_info))
		return 0;
	return rdev->cur_cmd_info->snd_portid;
}

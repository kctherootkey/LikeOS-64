/* LikeOS wireless core -- MLME glue: authentication, association,
 * deauthentication and disassociation requests to SoftMAC drivers and
 * their results; management frame registrations of user space (which
 * frames it wants to see: action frames, authentication frames for SAE,
 * an access point's probe requests ...); management frame transmission;
 * channel switch and DFS events.
 *
 * Contract with the drivers (net80211): every cfg80211_rx_mlme_mgmt,
 * cfg80211_rx_assoc_resp, cfg80211_auth_timeout, cfg80211_assoc_failure,
 * cfg80211_tx_mlme_mgmt, cfg80211_ch_switch_notify call holds the wiphy
 * lock.  The BSS passed to auth()/assoc() is held for the request (assoc:
 * a count and a hold, given back by the response, the failure or the
 * connection's end).
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "core.h"
#include "reg.h"
#include "nl80211_events.h"

struct cfg80211_mgmt_registration {
	struct list_head list;
	struct wireless_dev *wdev;
	u32 nlportid;
	int match_len;
	__le16 frame_type;
	bool multicast_rx;
	u8 match[];
};

/* ---- the responses ---- */

void cfg80211_rx_assoc_resp(struct net_device *dev,
			    const struct cfg80211_rx_assoc_resp_data *data)
{
	struct wireless_dev *wdev = dev->ieee80211_ptr;
	struct wiphy *wiphy = wdev->wiphy;
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(wiphy);
	const struct ieee80211_mgmt *mgmt = (const struct ieee80211_mgmt *)data->buf;
	struct cfg80211_connect_resp_params cr = {
		.timeout_reason = NL80211_TIMEOUT_UNSPECIFIED,
		.req_ie = data->req_ies,
		.req_ie_len = data->req_ies_len,
		.ap_mld_addr = data->ap_mld_addr,
		.assoc_encrypted = data->assoc_encrypted,
	};
	unsigned int link_id;

	lockdep_assert_wiphy(wiphy);
	if (data->len < offsetof(struct ieee80211_mgmt, u.assoc_resp.variable)) {
		/* a driver bug: no response to tell; give the BSSes back */
		WARN_ON_ONCE(1);
		for (link_id = 0; link_id < ARRAY_SIZE(data->links); link_id++) {
			struct cfg80211_bss *bss = data->links[link_id].bss;

			if (!bss)
				continue;
			cfg80211_unhold_bss(bss_from_pub(bss));
			cfg80211_put_bss(wiphy, bss);
		}
		return;
	}
	cr.resp_ie = mgmt->u.assoc_resp.variable;
	cr.resp_ie_len = data->len -
			 offsetof(struct ieee80211_mgmt, u.assoc_resp.variable);
	cr.status = le16_to_cpu(mgmt->u.assoc_resp.status_code);
	for (link_id = 0; link_id < ARRAY_SIZE(data->links); link_id++) {
		cr.links[link_id].status = data->links[link_id].status;
		cr.links[link_id].bss = data->links[link_id].bss;
		WARN_ON_ONCE(cr.links[link_id].status != WLAN_STATUS_SUCCESS &&
			     (!cr.ap_mld_addr || !cr.links[link_id].bss));
		if (!cr.links[link_id].bss)
			continue;
		cr.links[link_id].bssid = data->links[link_id].bss->bssid;
		cr.links[link_id].addr = data->links[link_id].addr;
		/* local link addresses for multi-link connections */
		WARN_ON(cr.ap_mld_addr &&
			!is_valid_ether_addr(cr.links[link_id].addr));
		if (cr.ap_mld_addr)
			cr.valid_links |= BIT(link_id);
	}

	nl80211_send_rx_assoc(rdev, dev, data);

	/* a refused reassociation is retried as association by the SME:
	 * user space hears nothing of it */
	if (cfg80211_sme_rx_assoc_resp(wdev, (u16)cr.status)) {
		for (link_id = 0; link_id < ARRAY_SIZE(data->links); link_id++) {
			struct cfg80211_bss *bss = data->links[link_id].bss;

			if (!bss)
				continue;
			cfg80211_unhold_bss(bss_from_pub(bss));
			cfg80211_put_bss(wiphy, bss);
		}
		return;
	}
	__cfg80211_connect_result(dev, &cr, cr.status == WLAN_STATUS_SUCCESS);
}

static void cfg80211_process_auth(struct wireless_dev *wdev, const u8 *buf,
				  size_t len)
{
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(wdev->wiphy);

	nl80211_send_rx_auth(rdev, wdev->netdev, buf, len, GFP_KERNEL);
	cfg80211_sme_rx_auth(wdev, buf, len);
}

static void cfg80211_process_deauth(struct wireless_dev *wdev, const u8 *buf,
				    size_t len, bool reconnect)
{
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(wdev->wiphy);
	const struct ieee80211_mgmt *mgmt = (const struct ieee80211_mgmt *)buf;
	const u8 *bssid = mgmt->bssid;
	u16 reason_code = le16_to_cpu(mgmt->u.deauth.reason_code);
	bool from_ap = !ether_addr_equal(mgmt->sa, wdev->netdev->dev_addr);

	nl80211_send_deauth(rdev, wdev->netdev, buf, len, reconnect, GFP_KERNEL);
	if (!wdev->connected ||
	    !ether_addr_equal(wdev->u.client.connected_addr, bssid))
		return;
	__cfg80211_disconnected(wdev->netdev, NULL, 0, reason_code, from_ap);
	cfg80211_sme_deauth(wdev);
}

static void cfg80211_process_disassoc(struct wireless_dev *wdev, const u8 *buf,
				      size_t len, bool reconnect)
{
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(wdev->wiphy);
	const struct ieee80211_mgmt *mgmt = (const struct ieee80211_mgmt *)buf;
	const u8 *bssid = mgmt->bssid;
	u16 reason_code = le16_to_cpu(mgmt->u.disassoc.reason_code);
	bool from_ap = !ether_addr_equal(mgmt->sa, wdev->netdev->dev_addr);

	nl80211_send_disassoc(rdev, wdev->netdev, buf, len, reconnect,
			      GFP_KERNEL);
	if (WARN_ON(!wdev->connected ||
		    !ether_addr_equal(wdev->u.client.connected_addr, bssid)))
		return;
	__cfg80211_disconnected(wdev->netdev, NULL, 0, reason_code, from_ap);
	cfg80211_sme_disassoc(wdev);
}

void cfg80211_rx_mlme_mgmt(struct net_device *dev, const u8 *buf, size_t len)
{
	struct wireless_dev *wdev = dev->ieee80211_ptr;
	const struct ieee80211_mgmt *mgmt = (const struct ieee80211_mgmt *)buf;

	lockdep_assert_wiphy(wdev->wiphy);
	if (WARN_ON(len < 2))
		return;
	if (ieee80211_is_auth(mgmt->frame_control)) {
		if (WARN_ON(len < offsetofend(struct ieee80211_mgmt,
					      u.auth.status_code)))
			return;
		cfg80211_process_auth(wdev, buf, len);
	} else if (ieee80211_is_deauth(mgmt->frame_control)) {
		if (WARN_ON(len < offsetofend(struct ieee80211_mgmt,
					      u.deauth.reason_code)))
			return;
		cfg80211_process_deauth(wdev, buf, len, false);
	} else if (ieee80211_is_disassoc(mgmt->frame_control)) {
		if (WARN_ON(len < offsetofend(struct ieee80211_mgmt,
					      u.disassoc.reason_code)))
			return;
		cfg80211_process_disassoc(wdev, buf, len, false);
	}
}

void cfg80211_auth_timeout(struct net_device *dev, const u8 *addr)
{
	struct wireless_dev *wdev = dev->ieee80211_ptr;
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(wdev->wiphy);

	lockdep_assert_wiphy(wdev->wiphy);
	nl80211_send_auth_timeout(rdev, dev, addr, GFP_KERNEL);
	cfg80211_sme_auth_timeout(wdev);
}

void cfg80211_assoc_failure(struct net_device *dev,
			    struct cfg80211_assoc_failure *data)
{
	struct wireless_dev *wdev = dev->ieee80211_ptr;
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(wdev->wiphy);
	const u8 *addr = data->ap_mld_addr;
	unsigned int link_id;

	lockdep_assert_wiphy(wdev->wiphy);
	if (!addr) {
		for (link_id = 0; link_id < ARRAY_SIZE(data->bss); link_id++) {
			if (data->bss[link_id]) {
				addr = data->bss[link_id]->bssid;
				break;
			}
		}
	}
	if (addr) {
		if (data->timeout)
			nl80211_send_assoc_timeout(rdev, dev, addr, GFP_KERNEL);
	}
	for (link_id = 0; link_id < ARRAY_SIZE(data->bss); link_id++) {
		struct cfg80211_bss *bss = data->bss[link_id];

		if (!bss)
			continue;
		cfg80211_unhold_bss(bss_from_pub(bss));
		cfg80211_put_bss(wdev->wiphy, bss);
	}
	if (data->timeout)
		cfg80211_sme_assoc_timeout(wdev);
	else
		cfg80211_sme_abandon_assoc(wdev);
}

void cfg80211_tx_mlme_mgmt(struct net_device *dev, const u8 *buf, size_t len,
			   bool reconnect)
{
	struct wireless_dev *wdev = dev->ieee80211_ptr;
	const struct ieee80211_mgmt *mgmt = (const struct ieee80211_mgmt *)buf;

	lockdep_assert_wiphy(wdev->wiphy);
	if (WARN_ON(len < 2))
		return;
	if (ieee80211_is_deauth(mgmt->frame_control)) {
		if (WARN_ON(len < offsetofend(struct ieee80211_mgmt,
					      u.deauth.reason_code)))
			return;
		cfg80211_process_deauth(wdev, buf, len, reconnect);
	} else {
		if (WARN_ON(len < offsetofend(struct ieee80211_mgmt,
					      u.disassoc.reason_code)))
			return;
		cfg80211_process_disassoc(wdev, buf, len, reconnect);
	}
}

/* ---- requests to the driver ---- */

int cfg80211_mlme_auth(struct cfg80211_registered_device *rdev,
		       struct net_device *dev, struct cfg80211_auth_request *req)
{
	struct wireless_dev *wdev = dev->ieee80211_ptr;

	lockdep_assert_wiphy(wdev->wiphy);
	if (!req->bss)
		return -ENOENT;
	if (req->link_id >= 0 &&
	    !(wdev->wiphy->flags & WIPHY_FLAG_SUPPORTS_MLO))
		return -EINVAL;
	if (req->auth_type == NL80211_AUTHTYPE_SHARED_KEY) {
		if (!req->key || !req->key_len || req->key_idx < 0 ||
		    req->key_idx > 3)
			return -EINVAL;
	}
	if (wdev->connected &&
	    ether_addr_equal(req->bss->bssid, wdev->u.client.connected_addr))
		return -EALREADY;
	if (ether_addr_equal(req->bss->bssid, dev->dev_addr) ||
	    (req->link_id >= 0 && req->ap_mld_addr &&
	     ether_addr_equal(req->ap_mld_addr, dev->dev_addr)))
		return -EINVAL;
	if (!rdev->ops->auth)
		return -EOPNOTSUPP;
	return rdev->ops->auth(&rdev->wiphy, dev, req);
}

/* Both masks AND the device's: only what it may change. */
void cfg80211_oper_and_ht_capa(struct ieee80211_ht_cap *ht_capa,
			       const struct ieee80211_ht_cap *ht_capa_mask)
{
	u8 *p1, *p2;

	if (!ht_capa_mask) {
		memset(ht_capa, 0, sizeof(*ht_capa));
		return;
	}
	p1 = (u8 *)(ht_capa);
	p2 = (u8 *)(ht_capa_mask);
	for (size_t i = 0; i < sizeof(*ht_capa); i++)
		p1[i] &= p2[i];
}

void cfg80211_oper_and_vht_capa(struct ieee80211_vht_cap *vht_capa,
				const struct ieee80211_vht_cap *vht_capa_mask)
{
	u8 *p1, *p2;

	if (!vht_capa_mask) {
		memset(vht_capa, 0, sizeof(*vht_capa));
		return;
	}
	p1 = (u8 *)(vht_capa);
	p2 = (u8 *)(vht_capa_mask);
	for (size_t i = 0; i < sizeof(*vht_capa); i++)
		p1[i] &= p2[i];
}

int cfg80211_mlme_assoc(struct cfg80211_registered_device *rdev,
			struct net_device *dev,
			struct cfg80211_assoc_request *req,
			struct netlink_ext_ack *extack)
{
	struct wireless_dev *wdev = dev->ieee80211_ptr;
	int err;

	lockdep_assert_wiphy(wdev->wiphy);
	if (!req->bss && req->link_id < 0) {
		NL_SET_ERR_MSG(extack, "no BSS to associate with");
		return -ENOENT;
	}
	if (wdev->connected &&
	    (!req->prev_bssid ||
	     !ether_addr_equal(wdev->u.client.connected_addr, req->prev_bssid)))
		return -EALREADY;
	if ((req->bss && ether_addr_equal(req->bss->bssid, dev->dev_addr)) ||
	    (req->link_id >= 0 && req->ap_mld_addr &&
	     ether_addr_equal(req->ap_mld_addr, dev->dev_addr)))
		return -EINVAL;
	for (unsigned int i = 0; i < ARRAY_SIZE(req->links); i++) {
		if (req->links[i].bss &&
		    ether_addr_equal(req->links[i].bss->bssid, dev->dev_addr))
			return -EINVAL;
	}
	cfg80211_oper_and_ht_capa(&req->ht_capa_mask,
				  rdev->wiphy.ht_capa_mod_mask);
	cfg80211_oper_and_vht_capa(&req->vht_capa_mask,
				   rdev->wiphy.vht_capa_mod_mask);
	if (!rdev->ops->assoc)
		return -EOPNOTSUPP;
	err = rdev->ops->assoc(&rdev->wiphy, dev, req);
	if (!err) {
		/* the response (or the failure) gives these back */
		if (req->link_id >= 0) {
			for (unsigned int i = 0; i < ARRAY_SIZE(req->links); i++) {
				if (!req->links[i].bss)
					continue;
				cfg80211_ref_bss(&rdev->wiphy, req->links[i].bss);
				cfg80211_hold_bss(bss_from_pub(req->links[i].bss));
			}
		} else {
			cfg80211_ref_bss(&rdev->wiphy, req->bss);
			cfg80211_hold_bss(bss_from_pub(req->bss));
		}
	}
	return err;
}

int cfg80211_mlme_deauth(struct cfg80211_registered_device *rdev,
			 struct net_device *dev, const u8 *bssid,
			 const u8 *ie, int ie_len, u16 reason,
			 bool local_state_change)
{
	struct wireless_dev *wdev = dev->ieee80211_ptr;
	struct cfg80211_deauth_request req = {
		.bssid = bssid,
		.reason_code = reason,
		.ie = ie,
		.ie_len = (size_t)ie_len,
		.local_state_change = local_state_change,
	};

	lockdep_assert_wiphy(wdev->wiphy);
	if (local_state_change &&
	    (!wdev->connected ||
	     !ether_addr_equal(wdev->u.client.connected_addr, bssid)))
		return 0;
	if (ether_addr_equal(wdev->disconnect_bssid, bssid) ||
	    (wdev->connected &&
	     ether_addr_equal(wdev->u.client.connected_addr, bssid)))
		wdev->conn_owner_nlportid = 0;
	if (!rdev->ops->deauth)
		return -EOPNOTSUPP;
	return rdev->ops->deauth(&rdev->wiphy, dev, &req);
}

int cfg80211_mlme_disassoc(struct cfg80211_registered_device *rdev,
			   struct net_device *dev, const u8 *ap_addr,
			   const u8 *ie, int ie_len, u16 reason,
			   bool local_state_change)
{
	struct wireless_dev *wdev = dev->ieee80211_ptr;
	struct cfg80211_disassoc_request req = {
		.reason_code = reason,
		.local_state_change = local_state_change,
		.ie = ie,
		.ie_len = (size_t)ie_len,
		.ap_addr = ap_addr,
	};
	int err;

	lockdep_assert_wiphy(wdev->wiphy);
	if (!wdev->connected)
		return -ENOTCONN;
	if (memcmp(wdev->u.client.connected_addr, ap_addr, ETH_ALEN))
		return -ENOTCONN;
	if (!rdev->ops->disassoc)
		return -EOPNOTSUPP;
	err = rdev->ops->disassoc(&rdev->wiphy, dev, &req);
	if (err)
		return err;
	/* the driver reported the disassociation */
	WARN_ON(wdev->connected);
	return 0;
}

void cfg80211_mlme_down(struct cfg80211_registered_device *rdev,
			struct net_device *dev)
{
	struct wireless_dev *wdev = dev->ieee80211_ptr;
	u8 bssid[ETH_ALEN];

	lockdep_assert_wiphy(wdev->wiphy);
	if (!rdev->ops->deauth)
		return;
	if (!wdev->connected)
		return;
	memcpy(bssid, wdev->u.client.connected_addr, ETH_ALEN);
	cfg80211_mlme_deauth(rdev, dev, bssid, NULL, 0,
			     WLAN_REASON_DEAUTH_LEAVING, false);
}

/* ---- frame registrations ---- */

static void cfg80211_mgmt_registrations_update(struct wireless_dev *wdev)
{
	struct wiphy *wiphy = wdev->wiphy;
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(wiphy);
	struct wireless_dev *tmp;
	struct cfg80211_mgmt_registration *reg;
	struct mgmt_frame_regs upd = {};

	lockdep_assert_wiphy(wiphy);
	spin_lock_bh(&rdev->mgmt_registrations_lock);
	if (!wdev->mgmt_registrations_need_update) {
		spin_unlock_bh(&rdev->mgmt_registrations_lock);
		return;
	}
	rcu_read_lock();
	list_for_each_entry_rcu(tmp, &rdev->wiphy.wdev_list, list) {
		list_for_each_entry(reg, &tmp->mgmt_registrations, list) {
			u32 mask = BIT(le16_to_cpu(reg->frame_type) >> 4);
			u32 mcast_mask = 0;

			if (reg->multicast_rx)
				mcast_mask = mask;
			upd.global_stypes |= mask;
			upd.global_mcast_stypes |= mcast_mask;
			if (tmp == wdev) {
				upd.interface_stypes |= mask;
				upd.interface_mcast_stypes |= mcast_mask;
			}
		}
	}
	rcu_read_unlock();
	wdev->mgmt_registrations_need_update = 0;
	spin_unlock_bh(&rdev->mgmt_registrations_lock);
	if (rdev->ops->update_mgmt_frame_registrations)
		rdev->ops->update_mgmt_frame_registrations(wiphy, wdev, &upd);
}

void cfg80211_mgmt_registrations_update_wk(struct work_struct *wk)
{
	struct cfg80211_registered_device *rdev =
		container_of(wk, struct cfg80211_registered_device,
			     mgmt_registrations_update_wk);
	struct wireless_dev *wdev;

	wiphy_lock(&rdev->wiphy);
	list_for_each_entry(wdev, &rdev->wiphy.wdev_list, list)
		cfg80211_mgmt_registrations_update(wdev);
	wiphy_unlock(&rdev->wiphy);
}

int cfg80211_mlme_register_mgmt(struct wireless_dev *wdev, u32 snd_portid,
				u16 frame_type, const u8 *match_data,
				int match_len, bool multicast_rx,
				struct netlink_ext_ack *extack)
{
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(wdev->wiphy);
	struct cfg80211_mgmt_registration *reg, *nreg;
	bool update_multicast = false;
	u16 mgmt_type;
	int err = 0;

	if (!wdev->wiphy->mgmt_stypes)
		return -EOPNOTSUPP;
	if ((frame_type & IEEE80211_FCTL_FTYPE) != IEEE80211_FTYPE_MGMT) {
		NL_SET_ERR_MSG(extack, "frame type not management");
		return -EINVAL;
	}
	if (frame_type & ~(IEEE80211_FCTL_FTYPE | IEEE80211_FCTL_STYPE)) {
		NL_SET_ERR_MSG(extack, "Invalid frame type");
		return -EINVAL;
	}
	if (match_len < 0 || match_len > 1024) {
		NL_SET_ERR_MSG(extack, "match too long");
		return -EINVAL;
	}
	mgmt_type = (frame_type & IEEE80211_FCTL_STYPE) >> 4;
	if (!(wdev->wiphy->mgmt_stypes[wdev->iftype].rx & BIT(mgmt_type))) {
		NL_SET_ERR_MSG(extack,
			       "Registration to specific type not supported");
		return -EINVAL;
	}
	/* the kernel handles these itself on SoftMAC stations */
	if (wdev->iftype == NL80211_IFTYPE_STATION &&
	    !(wdev->wiphy->flags & WIPHY_FLAG_HAVE_AP_SME) &&
	    mgmt_type == (IEEE80211_STYPE_AUTH >> 4) && match_len == 0 &&
	    rdev->ops->connect) {
		NL_SET_ERR_MSG(extack, "authentication frames are the driver's");
		return -EINVAL;
	}
	if (multicast_rx &&
	    !wiphy_ext_feature_isset(wdev->wiphy,
				     NL80211_EXT_FEATURE_MULTICAST_REGISTRATIONS)) {
		NL_SET_ERR_MSG(extack, "multicast RX registrations are not supported");
		return -EOPNOTSUPP;
	}
	nreg = kzalloc(sizeof(*reg) + (size_t)match_len, GFP_KERNEL);
	if (!nreg)
		return -ENOMEM;

	spin_lock_bh(&rdev->mgmt_registrations_lock);
	list_for_each_entry(reg, &wdev->mgmt_registrations, list) {
		int mlen = min(match_len, reg->match_len);

		if (frame_type != le16_to_cpu(reg->frame_type))
			continue;
		if (memcmp(reg->match, match_data, (size_t)mlen) == 0) {
			if (reg->multicast_rx != multicast_rx) {
				update_multicast = true;
				reg->multicast_rx = multicast_rx;
				break;
			}
			NL_SET_ERR_MSG(extack, "Match already configured");
			err = -EALREADY;
			break;
		}
	}
	if (err) {
		spin_unlock_bh(&rdev->mgmt_registrations_lock);
		kfree(nreg);
		return err;
	}
	if (update_multicast) {
		kfree(nreg);
	} else {
		if (match_len)
			memcpy(nreg->match, match_data, (size_t)match_len);
		nreg->match_len = match_len;
		nreg->nlportid = snd_portid;
		nreg->frame_type = cpu_to_le16(frame_type);
		nreg->wdev = wdev;
		nreg->multicast_rx = multicast_rx;
		list_add(&nreg->list, &wdev->mgmt_registrations);
	}
	wdev->mgmt_registrations_need_update = 1;
	spin_unlock_bh(&rdev->mgmt_registrations_lock);
	cfg80211_mgmt_registrations_update(wdev);
	return 0;
}

void cfg80211_mlme_unregister_socket(struct wireless_dev *wdev, u32 nlportid)
{
	struct wiphy *wiphy = wdev->wiphy;
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(wiphy);
	struct cfg80211_mgmt_registration *reg, *tmp;
	bool removed = false;

	spin_lock_bh(&rdev->mgmt_registrations_lock);
	list_for_each_entry_safe(reg, tmp, &wdev->mgmt_registrations, list) {
		if (reg->nlportid != nlportid)
			continue;
		list_del(&reg->list);
		kfree(reg);
		wdev->mgmt_registrations_need_update = 1;
		removed = true;
	}
	spin_unlock_bh(&rdev->mgmt_registrations_lock);
	if (removed)
		schedule_work(&rdev->mgmt_registrations_update_wk);
	if (nlportid && rdev->crit_proto_nlportid == nlportid) {
		rdev->crit_proto_nlportid = 0;
		if (rdev->ops->crit_proto_stop)
			rdev->ops->crit_proto_stop(wiphy, wdev);
	}
	if (nlportid == wdev->unexpected_nlportid)
		wdev->unexpected_nlportid = 0;
}

void cfg80211_mlme_purge_registrations(struct wireless_dev *wdev)
{
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(wdev->wiphy);
	struct cfg80211_mgmt_registration *reg, *tmp;

	spin_lock_bh(&rdev->mgmt_registrations_lock);
	list_for_each_entry_safe(reg, tmp, &wdev->mgmt_registrations, list) {
		list_del(&reg->list);
		kfree(reg);
	}
	wdev->mgmt_registrations_need_update = 1;
	spin_unlock_bh(&rdev->mgmt_registrations_lock);
	cfg80211_mgmt_registrations_update(wdev);
}

/* ---- frames to user space and from it ---- */

bool cfg80211_rx_mgmt_ext(struct wireless_dev *wdev, struct cfg80211_rx_info *info)
{
	struct wiphy *wiphy = wdev->wiphy;
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(wiphy);
	struct cfg80211_mgmt_registration *reg;
	const struct ieee80211_txrx_stypes *stypes;
	const struct ieee80211_mgmt *mgmt = (const void *)info->buf;
	const u8 *data;
	int data_len;
	bool result = false;
	__le16 ftype;
	u16 stype;
	unsigned int hdrlen;

	if (!wiphy->mgmt_stypes || info->len < 24)
		return false;
	ftype = mgmt->frame_control &
		cpu_to_le16(IEEE80211_FCTL_FTYPE | IEEE80211_FCTL_STYPE);
	stype = (le16_to_cpu(mgmt->frame_control) & IEEE80211_FCTL_STYPE) >> 4;
	stypes = &wiphy->mgmt_stypes[wdev->iftype];
	if (!(stypes->rx & BIT(stype)))
		return false;
	hdrlen = ieee80211_hdrlen(mgmt->frame_control);
	if (info->len < hdrlen)
		return false;
	data = info->buf + hdrlen;
	data_len = (int)(info->len - hdrlen);

	spin_lock_bh(&rdev->mgmt_registrations_lock);
	list_for_each_entry(reg, &wdev->mgmt_registrations, list) {
		if (reg->frame_type != ftype)
			continue;
		if (reg->match_len > data_len)
			continue;
		if (memcmp(reg->match, data, (size_t)reg->match_len))
			continue;
		/* the first registration that matches gets it */
		if (nl80211_send_mgmt(rdev, wdev, reg->nlportid, info, GFP_ATOMIC))
			continue;
		result = true;
		break;
	}
	spin_unlock_bh(&rdev->mgmt_registrations_lock);
	return result;
}

static bool cfg80211_allowed_address(struct wireless_dev *wdev, const u8 *addr)
{
	if (ether_addr_equal(addr, wdev_address(wdev)))
		return true;
	for (unsigned int i = 0; i < ARRAY_SIZE(wdev->links); i++) {
		if (!(wdev->valid_links & BIT(i)))
			continue;
		if (ether_addr_equal(addr, wdev->links[i].addr))
			return true;
	}
	return false;
}

int cfg80211_mlme_mgmt_tx(struct cfg80211_registered_device *rdev,
			  struct wireless_dev *wdev,
			  struct cfg80211_mgmt_tx_params *params, u64 *cookie)
{
	const struct ieee80211_mgmt *mgmt;
	u16 stype;

	lockdep_assert_wiphy(&rdev->wiphy);
	if (!wdev->wiphy->mgmt_stypes)
		return -EOPNOTSUPP;
	if (!rdev->ops->mgmt_tx)
		return -EOPNOTSUPP;
	if (params->len < 24 + 1)
		return -EINVAL;
	mgmt = (const struct ieee80211_mgmt *)params->buf;
	if (!ieee80211_is_mgmt(mgmt->frame_control))
		return -EINVAL;
	stype = le16_to_cpu(mgmt->frame_control) & IEEE80211_FCTL_STYPE;
	if (!(wdev->wiphy->mgmt_stypes[wdev->iftype].tx & BIT(stype >> 4)))
		return -EINVAL;
	if (ieee80211_is_action(mgmt->frame_control) &&
	    mgmt->u.action.category != WLAN_CATEGORY_PUBLIC) {
		int err = 0;

		switch (wdev->iftype) {
		case NL80211_IFTYPE_ADHOC:
			/* in an IBSS the BSSID is the network's */
			if (!wdev->u.ibss.current_bss ||
			    !ether_addr_equal(wdev->u.ibss.current_bss->pub.bssid,
					      mgmt->bssid))
				err = -ENOTCONN;
			break;
		case NL80211_IFTYPE_STATION:
		case NL80211_IFTYPE_P2P_CLIENT:
			if (!wdev->connected) {
				err = -ENOTCONN;
				break;
			}
			if (!ether_addr_equal(wdev->u.client.connected_addr,
					      mgmt->bssid)) {
				err = -ENOTCONN;
				break;
			}
			break;
		case NL80211_IFTYPE_AP:
		case NL80211_IFTYPE_P2P_GO:
		case NL80211_IFTYPE_AP_VLAN:
			if (!ether_addr_equal(mgmt->bssid, wdev_address(wdev)) &&
			    (params->link_id < 0 ||
			     !ether_addr_equal(mgmt->bssid,
					       wdev->links[params->link_id].addr)))
				err = -EINVAL;
			break;
		case NL80211_IFTYPE_MESH_POINT:
			if (!ether_addr_equal(mgmt->sa, mgmt->bssid)) {
				err = -EINVAL;
				break;
			}
			break;
		case NL80211_IFTYPE_P2P_DEVICE:
		default:
			/* only public action frames */
			err = -EOPNOTSUPP;
			break;
		}
		if (err)
			return err;
	}
	if (!cfg80211_allowed_address(wdev, mgmt->sa)) {
		/* a random transmitter address: public action frames only,
		 * where the device supports it */
		if (!ieee80211_is_action(mgmt->frame_control) ||
		    mgmt->u.action.category != WLAN_CATEGORY_PUBLIC)
			return -EINVAL;
		if (!wdev->connected &&
		    !wiphy_ext_feature_isset(&rdev->wiphy,
					     NL80211_EXT_FEATURE_MGMT_TX_RANDOM_TA))
			return -EINVAL;
		if (wdev->connected &&
		    !wiphy_ext_feature_isset(&rdev->wiphy,
					     NL80211_EXT_FEATURE_MGMT_TX_RANDOM_TA_CONNECTED))
			return -EINVAL;
	}
	*cookie = cfg80211_assign_cookie(rdev);
	return rdev->ops->mgmt_tx(&rdev->wiphy, wdev, params, *cookie);
}

/* ---- IBSS ---- */

int cfg80211_leave_ibss(struct cfg80211_registered_device *rdev,
			struct net_device *dev, bool nowext)
{
	struct wireless_dev *wdev = dev->ieee80211_ptr;
	int err;

	(void)nowext;
	lockdep_assert_wiphy(wdev->wiphy);
	if (!wdev->u.ibss.ssid_len)
		return -ENOLINK;
	if (!rdev->ops->leave_ibss)
		return -EOPNOTSUPP;
	err = rdev->ops->leave_ibss(&rdev->wiphy, dev);
	if (err)
		return err;
	wdev->conn_owner_nlportid = 0;
	if (wdev->u.ibss.current_bss) {
		cfg80211_unhold_bss(wdev->u.ibss.current_bss);
		cfg80211_put_bss(wdev->wiphy, &wdev->u.ibss.current_bss->pub);
		wdev->u.ibss.current_bss = NULL;
	}
	wdev->u.ibss.ssid_len = 0;
	memset(&wdev->u.ibss.chandef, 0, sizeof(wdev->u.ibss.chandef));
	return 0;
}

void cfg80211_ibss_joined(struct net_device *dev, const u8 *bssid,
			  struct ieee80211_channel *channel, gfp_t gfp)
{
	struct wireless_dev *wdev = dev->ieee80211_ptr;
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(wdev->wiphy);
	struct cfg80211_event *ev;
	unsigned long flags;

	if (WARN_ON(!channel))
		return;
	ev = kzalloc(sizeof(*ev), gfp);
	if (!ev)
		return;
	ev->type = EVENT_IBSS_JOINED;
	memcpy(ev->ij.bssid, bssid, ETH_ALEN);
	ev->ij.channel = channel;
	spin_lock_irqsave(&wdev->event_lock, flags);
	list_add_tail(&ev->list, &wdev->event_list);
	spin_unlock_irqrestore(&wdev->event_lock, flags);
	queue_work(cfg80211_wq, &rdev->event_work);
}

/* ---- channel switches and DFS ---- */

void cfg80211_ch_switch_notify(struct net_device *dev,
			       struct cfg80211_chan_def *chandef,
			       unsigned int link_id)
{
	struct wireless_dev *wdev = dev->ieee80211_ptr;
	struct wiphy *wiphy = wdev->wiphy;
	struct cfg80211_internal_bss *cbss;

	lockdep_assert_wiphy(wiphy);
	if (WARN_ON(!cfg80211_chandef_valid(chandef)))
		return;
	if (WARN_ON(link_id >= IEEE80211_MLD_MAX_NUM_LINKS))
		return;
	switch (wdev->iftype) {
	case NL80211_IFTYPE_STATION:
	case NL80211_IFTYPE_P2P_CLIENT:
		cbss = wdev->links[link_id].client.current_bss;
		if (cbss && !WARN_ON(!wdev->connected)) {
			struct cfg80211_registered_device *rdev = wiphy_to_rdev(wiphy);

			/* the BSS moved: its table entry follows */
			spin_lock_bh(&rdev->bss_lock);
			cbss->pub.channel = chandef->chan;
			spin_unlock_bh(&rdev->bss_lock);
		}
		break;
	case NL80211_IFTYPE_MESH_POINT:
		wdev->u.mesh.chandef = *chandef;
		wdev->u.mesh.preset_chandef = *chandef;
		break;
	case NL80211_IFTYPE_AP:
	case NL80211_IFTYPE_P2P_GO:
		wdev->links[link_id].ap.chandef = *chandef;
		break;
	case NL80211_IFTYPE_ADHOC:
		wdev->u.ibss.chandef = *chandef;
		break;
	default:
		WARN_ON(1);
		break;
	}
	cfg80211_schedule_channels_check(wdev);
	nl80211_ch_switch_notify(wiphy_to_rdev(wiphy), dev, link_id, chandef,
				 GFP_KERNEL, NL80211_CMD_CH_SWITCH_NOTIFY, 0,
				 false);
}

void cfg80211_ch_switch_started_notify(struct net_device *dev,
				       struct cfg80211_chan_def *chandef,
				       unsigned int link_id, u8 count,
				       bool quiet)
{
	struct wireless_dev *wdev = dev->ieee80211_ptr;

	lockdep_assert_wiphy(wdev->wiphy);
	if (WARN_ON(link_id >= IEEE80211_MLD_MAX_NUM_LINKS))
		return;
	nl80211_ch_switch_notify(wiphy_to_rdev(wdev->wiphy), dev, link_id,
				 chandef, GFP_KERNEL,
				 NL80211_CMD_CH_SWITCH_STARTED_NOTIFY, count,
				 quiet);
}

void __cfg80211_radar_event(struct wiphy *wiphy,
			    struct cfg80211_chan_def *chandef, bool offchan,
			    gfp_t gfp)
{
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(wiphy);

	(void)offchan;
	/* the channels with radar are off limits for the non-occupancy
	 * period; beaconing interfaces on them must leave */
	cfg80211_set_dfs_state(wiphy, chandef, NL80211_DFS_UNAVAILABLE);
	nl80211_radar_notify(rdev, chandef, NL80211_RADAR_DETECTED, NULL, gfp);
}

void cfg80211_cac_event(struct net_device *netdev,
			const struct cfg80211_chan_def *chandef,
			enum nl80211_radar_event event, gfp_t gfp,
			unsigned int link_id)
{
	struct wireless_dev *wdev = netdev->ieee80211_ptr;
	struct wiphy *wiphy = wdev->wiphy;
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(wiphy);

	if (WARN_ON(!chandef) || link_id >= IEEE80211_MLD_MAX_NUM_LINKS)
		return;
	if (event != NL80211_RADAR_CAC_STARTED &&
	    !wdev->links[link_id].cac_started)
		return;
	switch (event) {
	case NL80211_RADAR_CAC_FINISHED:
		cfg80211_set_dfs_state(wiphy, chandef, NL80211_DFS_AVAILABLE);
		fallthrough;
	case NL80211_RADAR_CAC_ABORTED:
		wdev->links[link_id].cac_started = false;
		break;
	case NL80211_RADAR_CAC_STARTED:
		wdev->links[link_id].cac_started = true;
		wdev->links[link_id].cac_start_time = jiffies;
		break;
	default:
		WARN_ON(1);
		return;
	}
	nl80211_radar_notify(rdev, chandef, event, netdev, gfp);
}

void cfg80211_background_cac_abort(struct wiphy *wiphy)
{
	(void)wiphy; /* no background radar detection here */
}

/* A driver whose station may let other interfaces use channels they
 * could not use alone (concurrent DFS, relaxed NO_IR) reports that the
 * station's channel changed: the other interfaces' channels are checked
 * again, after the grace period. */
void cfg80211_schedule_channels_check(struct wireless_dev *wdev)
{
	struct wiphy *wiphy = wdev->wiphy;

	if (wdev->iftype == NL80211_IFTYPE_STATION &&
	    (wiphy_ext_feature_isset(wiphy,
				     NL80211_EXT_FEATURE_DFS_CONCURRENT) ||
	     wiphy->regulatory_flags & REGULATORY_ENABLE_RELAX_NO_IR))
		reg_check_channels();
}

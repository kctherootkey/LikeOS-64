/* LikeOS wireless core -- the station management entity (SME): the
 * connection state of station interfaces.
 *
 * NL80211_CMD_CONNECT on a driver with its own connection logic (a
 * full-MAC driver such as brcmfmac, rdev->ops->connect) goes straight to
 * the driver, which reports the outcome with cfg80211_connect_done(),
 * cfg80211_roamed(), cfg80211_port_authorized() and
 * cfg80211_disconnected() -- from any context: the reports are queued on
 * the interface's event list and processed under the wiphy lock.
 *
 * On a SoftMAC driver (net80211; rdev->ops->auth/assoc) the core walks
 * the steps itself: find the AP in the BSS table (scanning for it when
 * needed), authenticate (open system, falling back to shared key when the
 * AP refuses and WEP keys are set), associate, and report the result as
 * if a driver had.  wpa_supplicant normally uses AUTHENTICATE and
 * ASSOCIATE directly and lets the core only track the result.
 *
 * Connected: wdev->connected, the AP's address, the current BSS (held so
 * it never expires), the SSID.  A disconnect -- by user space, by the AP
 * (deauthentication/disassociation), by the driver, by the interface
 * going down -- clears it, deletes the keys and tells user space.
 *
 * Locking: everything here runs under the wiphy lock (lockdep-asserted);
 * the event queue has its own spinlock (wdev->event_lock).
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "core.h"
#include "reg.h"
#include "nl80211_events.h"

enum cfg80211_conn_state {
	CFG80211_CONN_SCANNING,
	CFG80211_CONN_SCAN_AGAIN,
	CFG80211_CONN_AUTHENTICATE_NEXT,
	CFG80211_CONN_AUTHENTICATING,
	CFG80211_CONN_AUTH_FAILED_TIMEOUT,
	CFG80211_CONN_ASSOCIATE_NEXT,
	CFG80211_CONN_ASSOCIATING,
	CFG80211_CONN_ASSOC_FAILED,
	CFG80211_CONN_ASSOC_FAILED_TIMEOUT,
	CFG80211_CONN_DEAUTH,
	CFG80211_CONN_ABANDON,
	CFG80211_CONN_CONNECTED,
};

struct cfg80211_conn {
	struct cfg80211_connect_params params;
	enum cfg80211_conn_state state;
	u8 bssid[ETH_ALEN], prev_bssid[ETH_ALEN];
	u8 *ie;
	bool auto_auth, prev_bssid_valid;
};

static void cfg80211_sme_free(struct wireless_dev *wdev)
{
	if (!wdev->conn)
		return;
	kfree(wdev->conn->ie);
	kfree(wdev->conn);
	wdev->conn = NULL;
}

void cfg80211_connect_keys_free(struct cfg80211_cached_keys *keys)
{
	kfree_sensitive(keys);
}

/* The interface's current BSSes are let go (no longer held). */
static void cfg80211_wdev_release_bsses(struct wireless_dev *wdev)
{
	for (unsigned int link = 0; link < ARRAY_SIZE(wdev->links); link++) {
		struct cfg80211_internal_bss *bss =
			wdev->links[link].client.current_bss;

		if (!bss)
			continue;
		cfg80211_unhold_bss(bss);
		cfg80211_put_bss(wdev->wiphy, &bss->pub);
		wdev->links[link].client.current_bss = NULL;
	}
}

static int cfg80211_conn_scan(struct wireless_dev *wdev)
{
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(wdev->wiphy);
	struct cfg80211_scan_request_int *request;
	int n_channels, err;

	lockdep_assert_wiphy(wdev->wiphy);
	if (rdev->scan_req || rdev->scan_msg)
		return -EBUSY;
	if (wdev->conn->params.channel)
		n_channels = 1;
	else
		n_channels = (int)ieee80211_get_num_supported_channels(wdev->wiphy);
	request = kzalloc(sizeof(*request) +
				  sizeof(request->req.channels[0]) * (size_t)n_channels +
				  sizeof(struct cfg80211_ssid),
			  GFP_KERNEL);
	if (!request)
		return -ENOMEM;
	request->req.n_channels = 0;
	if (wdev->conn->params.channel) {
		struct ieee80211_channel *ch = wdev->conn->params.channel;
		struct ieee80211_supported_band *sband = wdev->wiphy->bands[ch->band];

		if (sband && !(ch->flags & IEEE80211_CHAN_DISABLED)) {
			request->req.channels[request->req.n_channels++] = ch;
			request->req.rates[ch->band] = (1 << sband->n_bitrates) - 1;
		}
	} else {
		for (int b = 0; b < NUM_NL80211_BANDS; b++) {
			struct ieee80211_supported_band *sband = wdev->wiphy->bands[b];

			if (!sband)
				continue;
			for (int j = 0; j < sband->n_channels; j++) {
				struct ieee80211_channel *ch = &sband->channels[j];

				if (ch->flags & IEEE80211_CHAN_DISABLED)
					continue;
				request->req.channels[request->req.n_channels++] = ch;
			}
			request->req.rates[b] = (1 << sband->n_bitrates) - 1;
		}
	}
	if (!request->req.n_channels) {
		kfree(request);
		return -EINVAL;
	}
	request->req.ssids = (struct cfg80211_ssid *)&request->req.channels[n_channels];
	request->req.n_ssids = 1;
	memcpy(request->req.ssids[0].ssid, wdev->conn->params.ssid,
	       wdev->conn->params.ssid_len);
	request->req.ssids[0].ssid_len = (u8)wdev->conn->params.ssid_len;
	eth_broadcast_addr(request->req.bssid);
	request->req.wdev = wdev;
	request->req.wiphy = &rdev->wiphy;
	request->req.scan_start = jiffies;
	rdev->scan_req = request;
	err = cfg80211_scan(rdev);
	if (!err) {
		wdev->conn->state = CFG80211_CONN_SCANNING;
		nl80211_send_scan_start(rdev, wdev);
		dev_hold(wdev->netdev);
	} else {
		rdev->scan_req = NULL;
		kfree(request);
	}
	return err;
}

static int cfg80211_conn_do_work(struct wireless_dev *wdev,
				 enum nl80211_timeout_reason *treason)
{
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(wdev->wiphy);
	struct cfg80211_connect_params *params;
	struct cfg80211_auth_request auth_req = {};
	struct cfg80211_assoc_request req = {};
	int err;

	lockdep_assert_wiphy(wdev->wiphy);
	if (!wdev->conn)
		return 0;
	params = &wdev->conn->params;

	switch (wdev->conn->state) {
	case CFG80211_CONN_SCANNING:
		return -ENOENT; /* the scan did not find it */
	case CFG80211_CONN_SCAN_AGAIN:
		return cfg80211_conn_scan(wdev);
	case CFG80211_CONN_AUTHENTICATE_NEXT:
		if (WARN_ON(!rdev->ops->auth))
			return -EOPNOTSUPP;
		wdev->conn->state = CFG80211_CONN_AUTHENTICATING;
		auth_req.key = params->key;
		auth_req.key_len = params->key_len;
		auth_req.key_idx = (s8)params->key_idx;
		auth_req.auth_type = params->auth_type;
		auth_req.bss = cfg80211_get_bss(&rdev->wiphy, params->channel,
						params->bssid, params->ssid,
						params->ssid_len,
						IEEE80211_BSS_TYPE_ESS,
						IEEE80211_PRIVACY_ANY);
		auth_req.link_id = -1;
		err = cfg80211_mlme_auth(rdev, wdev->netdev, &auth_req);
		cfg80211_put_bss(&rdev->wiphy, auth_req.bss);
		return err;
	case CFG80211_CONN_AUTH_FAILED_TIMEOUT:
		*treason = NL80211_TIMEOUT_AUTH;
		return -ENOTCONN;
	case CFG80211_CONN_ASSOCIATE_NEXT:
		if (WARN_ON(!rdev->ops->assoc))
			return -EOPNOTSUPP;
		wdev->conn->state = CFG80211_CONN_ASSOCIATING;
		if (wdev->conn->prev_bssid_valid)
			req.prev_bssid = wdev->conn->prev_bssid;
		req.ie = params->ie;
		req.ie_len = params->ie_len;
		req.use_mfp = params->mfp != NL80211_MFP_NO;
		req.crypto = params->crypto;
		req.flags = params->flags;
		req.ht_capa = params->ht_capa;
		req.ht_capa_mask = params->ht_capa_mask;
		req.vht_capa = params->vht_capa;
		req.vht_capa_mask = params->vht_capa_mask;
		req.link_id = -1;
		req.bss = cfg80211_get_bss(&rdev->wiphy, params->channel,
					   params->bssid, params->ssid,
					   params->ssid_len,
					   IEEE80211_BSS_TYPE_ESS,
					   IEEE80211_PRIVACY_ANY);
		if (!req.bss) {
			err = -ENOENT;
		} else {
			err = cfg80211_mlme_assoc(rdev, wdev->netdev, &req, NULL);
			cfg80211_put_bss(&rdev->wiphy, req.bss);
		}
		if (err)
			cfg80211_mlme_deauth(rdev, wdev->netdev, params->bssid,
					     NULL, 0, WLAN_REASON_DEAUTH_LEAVING,
					     false);
		return err;
	case CFG80211_CONN_ASSOC_FAILED_TIMEOUT:
		*treason = NL80211_TIMEOUT_ASSOC;
		fallthrough;
	case CFG80211_CONN_ASSOC_FAILED:
		cfg80211_mlme_deauth(rdev, wdev->netdev, params->bssid, NULL, 0,
				     WLAN_REASON_DEAUTH_LEAVING, false);
		return -ENOTCONN;
	case CFG80211_CONN_DEAUTH:
		cfg80211_mlme_deauth(rdev, wdev->netdev, params->bssid, NULL, 0,
				     WLAN_REASON_DEAUTH_LEAVING, false);
		fallthrough;
	case CFG80211_CONN_ABANDON:
		/* the disconnect event was sent already */
		cfg80211_sme_free(wdev);
		return 0;
	default:
		return 0;
	}
}

void cfg80211_conn_work(struct work_struct *work)
{
	struct cfg80211_registered_device *rdev =
		container_of(work, struct cfg80211_registered_device, conn_work);
	struct wireless_dev *wdev;
	u8 bssid_buf[ETH_ALEN], *bssid = NULL;
	enum nl80211_timeout_reason treason;

	wiphy_lock(&rdev->wiphy);
	list_for_each_entry(wdev, &rdev->wiphy.wdev_list, list) {
		if (!wdev->netdev)
			continue;
		if (!netif_running(wdev->netdev))
			continue;
		if (!wdev->conn || wdev->conn->state == CFG80211_CONN_CONNECTED)
			continue;
		if (wdev->conn->params.bssid) {
			memcpy(bssid_buf, wdev->conn->params.bssid, ETH_ALEN);
			bssid = bssid_buf;
		}
		treason = NL80211_TIMEOUT_UNSPECIFIED;
		if (cfg80211_conn_do_work(wdev, &treason)) {
			struct cfg80211_connect_resp_params cr;

			memset(&cr, 0, sizeof(cr));
			cr.status = -1;
			cr.links[0].bssid = bssid;
			cr.timeout_reason = treason;
			__cfg80211_connect_result(wdev->netdev, &cr, false);
		}
	}
	wiphy_unlock(&rdev->wiphy);
}

static void cfg80211_step_auth_next(struct cfg80211_conn *conn,
				    struct cfg80211_bss *bss)
{
	memcpy(conn->bssid, bss->bssid, ETH_ALEN);
	conn->params.bssid = conn->bssid;
	conn->params.channel = bss->channel;
	conn->state = CFG80211_CONN_AUTHENTICATE_NEXT;
}

/* The AP of the connection in the BSS table: the next step is to
 * authenticate with it.  The entry is returned with a count taken. */
static struct cfg80211_bss *cfg80211_get_conn_bss(struct wireless_dev *wdev)
{
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(wdev->wiphy);
	struct cfg80211_bss *bss;

	lockdep_assert_wiphy(wdev->wiphy);
	bss = cfg80211_get_bss(wdev->wiphy, wdev->conn->params.channel,
			       wdev->conn->params.bssid,
			       wdev->conn->params.ssid,
			       wdev->conn->params.ssid_len, wdev->conn_bss_type,
			       IEEE80211_PRIVACY(wdev->conn->params.privacy));
	if (!bss)
		return NULL;
	cfg80211_step_auth_next(wdev->conn, bss);
	schedule_work(&rdev->conn_work);
	return bss;
}

void cfg80211_sme_scan_done(struct net_device *dev)
{
	struct wireless_dev *wdev = dev->ieee80211_ptr;
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(wdev->wiphy);
	struct cfg80211_bss *bss;

	lockdep_assert_wiphy(wdev->wiphy);
	if (!wdev->conn)
		return;
	if (wdev->conn->state != CFG80211_CONN_SCANNING &&
	    wdev->conn->state != CFG80211_CONN_SCAN_AGAIN)
		return;
	bss = cfg80211_get_conn_bss(wdev);
	if (bss)
		cfg80211_put_bss(&rdev->wiphy, bss);
	else
		schedule_work(&rdev->conn_work);
}

void cfg80211_sme_rx_auth(struct wireless_dev *wdev, const u8 *buf, size_t len)
{
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(wdev->wiphy);
	const struct ieee80211_mgmt *mgmt = (const struct ieee80211_mgmt *)buf;
	u16 status_code;

	lockdep_assert_wiphy(wdev->wiphy);
	if (!wdev->conn || wdev->conn->state == CFG80211_CONN_CONNECTED)
		return;
	if (len < offsetofend(struct ieee80211_mgmt, u.auth.status_code))
		return;
	status_code = le16_to_cpu(mgmt->u.auth.status_code);
	if (status_code == WLAN_STATUS_NOT_SUPPORTED_AUTH_ALG &&
	    wdev->conn->auto_auth &&
	    wdev->conn->params.auth_type != NL80211_AUTHTYPE_NETWORK_EAP) {
		/* the automatic choice: open, shared key, network EAP */
		switch (wdev->conn->params.auth_type) {
		case NL80211_AUTHTYPE_OPEN_SYSTEM:
			if (wdev->connect_keys)
				wdev->conn->params.auth_type =
					NL80211_AUTHTYPE_SHARED_KEY;
			else
				wdev->conn->params.auth_type =
					NL80211_AUTHTYPE_NETWORK_EAP;
			break;
		case NL80211_AUTHTYPE_SHARED_KEY:
			wdev->conn->params.auth_type = NL80211_AUTHTYPE_NETWORK_EAP;
			break;
		default:
			wdev->conn->params.auth_type = NL80211_AUTHTYPE_OPEN_SYSTEM;
			break;
		}
		wdev->conn->state = CFG80211_CONN_AUTHENTICATE_NEXT;
		schedule_work(&rdev->conn_work);
	} else if (status_code != WLAN_STATUS_SUCCESS) {
		struct cfg80211_connect_resp_params cr;

		memset(&cr, 0, sizeof(cr));
		cr.status = status_code;
		cr.links[0].bssid = mgmt->bssid;
		cr.timeout_reason = NL80211_TIMEOUT_UNSPECIFIED;
		__cfg80211_connect_result(wdev->netdev, &cr, false);
	} else if (wdev->conn->state == CFG80211_CONN_AUTHENTICATING) {
		wdev->conn->state = CFG80211_CONN_ASSOCIATE_NEXT;
		schedule_work(&rdev->conn_work);
	}
}

/* True: the response is consumed here (a refused reassociation is
 * retried as an association, user space is not told). */
bool cfg80211_sme_rx_assoc_resp(struct wireless_dev *wdev, u16 status)
{
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(wdev->wiphy);

	if (!wdev->conn)
		return false;
	if (status == WLAN_STATUS_SUCCESS) {
		wdev->conn->state = CFG80211_CONN_CONNECTED;
		return false;
	}
	if (wdev->conn->prev_bssid_valid) {
		/* some APs refuse reassociation: try a plain association */
		wdev->conn->prev_bssid_valid = false;
		wdev->conn->state = CFG80211_CONN_ASSOCIATE_NEXT;
		schedule_work(&rdev->conn_work);
		return true;
	}
	wdev->conn->state = CFG80211_CONN_ASSOC_FAILED;
	schedule_work(&rdev->conn_work);
	return false;
}

void cfg80211_sme_deauth(struct wireless_dev *wdev)
{
	cfg80211_sme_free(wdev);
}

void cfg80211_sme_auth_timeout(struct wireless_dev *wdev)
{
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(wdev->wiphy);

	if (!wdev->conn)
		return;
	wdev->conn->state = CFG80211_CONN_AUTH_FAILED_TIMEOUT;
	schedule_work(&rdev->conn_work);
}

void cfg80211_sme_disassoc(struct wireless_dev *wdev)
{
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(wdev->wiphy);

	if (!wdev->conn)
		return;
	wdev->conn->state = CFG80211_CONN_DEAUTH;
	schedule_work(&rdev->conn_work);
}

void cfg80211_sme_assoc_timeout(struct wireless_dev *wdev)
{
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(wdev->wiphy);

	if (!wdev->conn)
		return;
	wdev->conn->state = CFG80211_CONN_ASSOC_FAILED_TIMEOUT;
	schedule_work(&rdev->conn_work);
}

void cfg80211_sme_abandon_assoc(struct wireless_dev *wdev)
{
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(wdev->wiphy);

	if (!wdev->conn)
		return;
	wdev->conn->state = CFG80211_CONN_ABANDON;
	schedule_work(&rdev->conn_work);
}

/* The connection IEs plus the device's extended capabilities when user
 * space gave none. */
static int cfg80211_sme_get_conn_ies(struct wireless_dev *wdev, const u8 *ies,
				     size_t ies_len, u8 **out_ies,
				     size_t *out_ies_len)
{
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(wdev->wiphy);
	size_t extra = 0;
	u8 *buf;

	if (rdev->wiphy.extended_capabilities_len &&
	    (!ies || !cfg80211_find_ie(WLAN_EID_EXT_CAPABILITY, ies, (int)ies_len)))
		extra = 2 + rdev->wiphy.extended_capabilities_len;
	if (!ies_len && !extra) {
		*out_ies = NULL;
		*out_ies_len = 0;
		return 0;
	}
	buf = kmalloc(ies_len + extra, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;
	if (ies_len)
		memcpy(buf, ies, ies_len);
	if (extra) {
		/* in element order: after the elements that come before the
		 * extended capabilities (not those the driver builds) */
		static const u8 before_extcapa[] = {
			WLAN_EID_RSN,
			WLAN_EID_QOS_CAPA,
			WLAN_EID_RRM_ENABLED_CAPABILITIES,
			WLAN_EID_MOBILITY_DOMAIN,
			WLAN_EID_SUPPORTED_REGULATORY_CLASSES,
			WLAN_EID_BSS_COEX_2040,
		};
		size_t offs = 0;

		if (ies_len) {
			offs = ieee80211_ie_split(ies, ies_len, before_extcapa,
						  ARRAY_SIZE(before_extcapa), 0);
			memmove(buf + offs + extra, buf + offs, ies_len - offs);
		}
		buf[offs] = WLAN_EID_EXT_CAPABILITY;
		buf[offs + 1] = rdev->wiphy.extended_capabilities_len;
		memcpy(buf + offs + 2, rdev->wiphy.extended_capabilities,
		       rdev->wiphy.extended_capabilities_len);
	}
	*out_ies = buf;
	*out_ies_len = ies_len + extra;
	return 0;
}

static int cfg80211_sme_connect(struct wireless_dev *wdev,
				struct cfg80211_connect_params *connect,
				const u8 *prev_bssid)
{
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(wdev->wiphy);
	struct cfg80211_bss *bss;
	int err;

	if (!rdev->ops->auth || !rdev->ops->assoc)
		return -EOPNOTSUPP;
	cfg80211_wdev_release_bsses(wdev);
	if (wdev->connected) {
		cfg80211_sme_free(wdev);
		wdev->connected = false;
	}
	if (wdev->conn)
		return -EINPROGRESS;
	wdev->conn = kzalloc(sizeof(*wdev->conn), GFP_KERNEL);
	if (!wdev->conn)
		return -ENOMEM;
	memcpy(&wdev->conn->params, connect, sizeof(*connect));
	if (connect->bssid) {
		wdev->conn->params.bssid = wdev->conn->bssid;
		memcpy(wdev->conn->bssid, connect->bssid, ETH_ALEN);
	}
	if (cfg80211_sme_get_conn_ies(wdev, connect->ie, connect->ie_len,
				      &wdev->conn->ie,
				      &wdev->conn->params.ie_len)) {
		kfree(wdev->conn);
		wdev->conn = NULL;
		return -ENOMEM;
	}
	wdev->conn->params.ie = wdev->conn->ie;
	/* the key material is user space's buffer: only for this call */
	wdev->conn->params.key = NULL;
	wdev->conn->params.key_len = 0;
	if (connect->auth_type == NL80211_AUTHTYPE_AUTOMATIC) {
		wdev->conn->auto_auth = true;
		wdev->conn->params.auth_type = NL80211_AUTHTYPE_OPEN_SYSTEM;
	} else {
		wdev->conn->auto_auth = false;
	}
	wdev->conn->params.ssid = wdev->u.client.ssid;
	wdev->conn->params.ssid_len = wdev->u.client.ssid_len;
	bss = cfg80211_get_bss(wdev->wiphy, wdev->conn->params.channel,
			       wdev->conn->params.bssid, wdev->conn->params.ssid,
			       wdev->conn->params.ssid_len, wdev->conn_bss_type,
			       IEEE80211_PRIVACY(wdev->conn->params.privacy));
	if (prev_bssid) {
		memcpy(wdev->conn->prev_bssid, prev_bssid, ETH_ALEN);
		wdev->conn->prev_bssid_valid = true;
	}
	if (bss) {
		enum nl80211_timeout_reason treason;

		cfg80211_step_auth_next(wdev->conn, bss);
		err = cfg80211_conn_do_work(wdev, &treason);
		cfg80211_put_bss(wdev->wiphy, bss);
	} else {
		/* scan for the AP first; when a scan is running, again
		 * once it ends (the parameters are new) */
		err = cfg80211_conn_scan(wdev);
		if (err == -EBUSY) {
			err = 0;
			wdev->conn->state = CFG80211_CONN_SCAN_AGAIN;
		}
	}
	if (err)
		cfg80211_sme_free(wdev);
	return err;
}

static int cfg80211_sme_disconnect(struct wireless_dev *wdev, u16 reason)
{
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(wdev->wiphy);
	int err;

	if (!wdev->conn)
		return 0;
	if (!rdev->ops->deauth)
		return -EOPNOTSUPP;
	if (wdev->conn->state == CFG80211_CONN_SCANNING ||
	    wdev->conn->state == CFG80211_CONN_SCAN_AGAIN) {
		err = 0;
		goto out;
	}
	/* wdev->conn->params.bssid must be set if > SCANNING */
	err = cfg80211_mlme_deauth(rdev, wdev->netdev,
				   wdev->conn->params.bssid, NULL, 0, reason,
				   false);
out:
	cfg80211_sme_free(wdev);
	return err;
}

/* ---- the connection result ---- */

void cfg80211_upload_connect_keys(struct wireless_dev *wdev)
{
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(wdev->wiphy);
	struct cfg80211_cached_keys *ck = wdev->connect_keys;
	struct net_device *dev = wdev->netdev;

	if (!ck)
		return;
	if (WARN_ON(!rdev->ops->add_key || !rdev->ops->set_default_key))
		goto out;
	for (int i = 0; i < 4; i++) {
		if (!ck->params[i].cipher)
			continue;
		if (rdev->ops->add_key(&rdev->wiphy, wdev, -1, (u8)i, false,
				       NULL, &ck->params[i])) {
			netdev_err(dev, "failed to set key %d\n", i);
			continue;
		}
		if (ck->def == i &&
		    rdev->ops->set_default_key(&rdev->wiphy, dev, -1, (u8)i,
					       true, true)) {
			netdev_err(dev, "failed to set defkey %d\n", i);
			continue;
		}
	}
out:
	kfree_sensitive(ck);
	wdev->connect_keys = NULL;
}

static void cfg80211_country_hint_from_bss(struct wireless_dev *wdev,
					   struct cfg80211_bss *bss)
{
	const struct element *country_elem;
	enum nl80211_band band;
	u8 *data;
	u8 len;

	if (!bss)
		return;
	rcu_read_lock();
	country_elem = ieee80211_bss_get_elem(bss, WLAN_EID_COUNTRY);
	if (!country_elem) {
		rcu_read_unlock();
		return;
	}
	len = country_elem->datalen;
	band = bss->channel->band;
	data = kmemdup(country_elem->data, len, GFP_ATOMIC);
	rcu_read_unlock();
	if (!data)
		return;
	regulatory_hint_country_ie(wdev->wiphy, band, data, len);
	kfree(data);
}

void __cfg80211_connect_result(struct net_device *dev,
			       struct cfg80211_connect_resp_params *cr,
			       bool wextev)
{
	struct wireless_dev *wdev = dev->ieee80211_ptr;
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(wdev->wiphy);
	const u8 *connected_addr;
	unsigned int link;
	int first = -1;

	(void)wextev;
	lockdep_assert_wiphy(wdev->wiphy);
	if (WARN_ON(wdev->iftype != NL80211_IFTYPE_STATION &&
		    wdev->iftype != NL80211_IFTYPE_P2P_CLIENT))
		return;
	if (cr->valid_links) {
		if (WARN_ON(!cr->ap_mld_addr))
			return;
		for_each_valid_link(cr, link) {
			if (WARN_ON(!cr->links[link].addr))
				return;
		}
		if (WARN_ON(wdev->connect_keys))
			wdev->connect_keys = NULL;
	}

	nl80211_send_connect_result(rdev, dev, cr, GFP_KERNEL);

	if (cr->status != WLAN_STATUS_SUCCESS) {
		kfree_sensitive(wdev->connect_keys);
		wdev->connect_keys = NULL;
		wdev->u.client.ssid_len = 0;
		wdev->conn_owner_nlportid = 0;
		for_each_valid_link(cr, link) {
			if (cr->links[link].bss) {
				cfg80211_unhold_bss(bss_from_pub(cr->links[link].bss));
				cfg80211_put_bss(wdev->wiphy, cr->links[link].bss);
			}
		}
		cfg80211_sme_free(wdev);
		return;
	}

	for_each_valid_link(cr, link) {
		if (WARN_ON_ONCE(!cr->links[link].bss))
			return;
	}
	memset(wdev->links, 0, sizeof(wdev->links));
	for_each_valid_link(cr, link) {
		if (cr->links[link].status == WLAN_STATUS_SUCCESS)
			continue;
		cr->valid_links &= ~BIT(link);
		/* failed links lose their BSS */
		cfg80211_unhold_bss(bss_from_pub(cr->links[link].bss));
		cfg80211_put_bss(wdev->wiphy, cr->links[link].bss);
	}
	wdev->valid_links = cr->valid_links;
	for_each_valid_link(cr, link) {
		wdev->links[link].client.current_bss =
			bss_from_pub(cr->links[link].bss);
		if (first < 0)
			first = (int)link;
	}
	if (first < 0)
		return;
	wdev->connected = true;
	connected_addr = cr->valid_links ? cr->ap_mld_addr :
					   cr->links[0].bss->bssid;
	ether_addr_copy(wdev->u.client.connected_addr, connected_addr);
	if (cr->valid_links) {
		for_each_valid_link(cr, link)
			memcpy(wdev->links[link].addr, cr->links[link].addr,
			       ETH_ALEN);
	}
	cfg80211_upload_connect_keys(wdev);
	cfg80211_country_hint_from_bss(wdev, cr->links[first].bss);
}

/* The size of what an event copies besides itself. */
static size_t cfg80211_connect_resp_extra(const struct cfg80211_connect_resp_params *p)
{
	size_t n = p->req_ie_len + p->resp_ie_len + p->fils.kek_len +
		   p->fils.pmk_len + (p->fils.pmkid ? WLAN_PMKID_LEN : 0) +
		   (p->ap_mld_addr ? ETH_ALEN : 0);
	unsigned int link;

	for_each_valid_link(p, link) {
		if (p->links[link].bssid)
			n += ETH_ALEN;
		if (p->links[link].addr)
			n += ETH_ALEN;
	}
	return n;
}

static const u8 *ev_copy(u8 **next, const void *src, size_t len)
{
	u8 *dst = *next;

	if (!src || !len)
		return NULL;
	memcpy(dst, src, len);
	*next += len;
	return dst;
}

void cfg80211_connect_done(struct net_device *dev,
			   struct cfg80211_connect_resp_params *params, gfp_t gfp)
{
	struct wireless_dev *wdev = dev->ieee80211_ptr;
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(wdev->wiphy);
	struct cfg80211_event *ev;
	unsigned long flags;
	unsigned int link;
	u8 *next;

	if (params->valid_links) {
		for_each_valid_link(params, link) {
			if (!params->links[link].bss && params->links[link].bssid)
				params->links[link].bss = cfg80211_get_bss(
					wdev->wiphy, NULL, params->links[link].bssid,
					wdev->u.client.ssid,
					wdev->u.client.ssid_len,
					wdev->conn_bss_type,
					IEEE80211_PRIVACY_ANY);
		}
	} else if (!params->links[0].bss && params->links[0].bssid &&
		   params->status == WLAN_STATUS_SUCCESS) {
		params->links[0].bss = cfg80211_get_bss(wdev->wiphy, NULL,
							params->links[0].bssid,
							wdev->u.client.ssid,
							wdev->u.client.ssid_len,
							wdev->conn_bss_type,
							IEEE80211_PRIVACY_ANY);
	}

	ev = kzalloc(sizeof(*ev) + cfg80211_connect_resp_extra(params), gfp);
	if (!ev) {
		for_each_valid_link(params, link)
			cfg80211_put_bss(wdev->wiphy, params->links[link].bss);
		return;
	}
	ev->type = EVENT_CONNECT_RESULT;
	next = (u8 *)(ev + 1);
	ev->cr.ap_mld_addr = ev_copy(&next, params->ap_mld_addr,
				     params->ap_mld_addr ? ETH_ALEN : 0);
	ev->cr.req_ie = ev_copy(&next, params->req_ie, params->req_ie_len);
	ev->cr.req_ie_len = ev->cr.req_ie ? params->req_ie_len : 0;
	ev->cr.resp_ie = ev_copy(&next, params->resp_ie, params->resp_ie_len);
	ev->cr.resp_ie_len = ev->cr.resp_ie ? params->resp_ie_len : 0;
	ev->cr.fils.kek = ev_copy(&next, params->fils.kek, params->fils.kek_len);
	ev->cr.fils.kek_len = ev->cr.fils.kek ? params->fils.kek_len : 0;
	ev->cr.fils.pmk = ev_copy(&next, params->fils.pmk, params->fils.pmk_len);
	ev->cr.fils.pmk_len = ev->cr.fils.pmk ? params->fils.pmk_len : 0;
	ev->cr.fils.pmkid = ev_copy(&next, params->fils.pmkid,
				    params->fils.pmkid ? WLAN_PMKID_LEN : 0);
	ev->cr.fils.update_erp_next_seq_num = params->fils.update_erp_next_seq_num;
	ev->cr.fils.erp_next_seq_num = params->fils.erp_next_seq_num;
	ev->cr.valid_links = params->valid_links;
	for_each_valid_link(params, link) {
		ev->cr.links[link].bss = params->links[link].bss;
		ev->cr.links[link].status = params->links[link].status;
		ev->cr.links[link].bssid = ev_copy(&next, params->links[link].bssid,
						   params->links[link].bssid ?
							   ETH_ALEN : 0);
		ev->cr.links[link].addr = ev_copy(&next, params->links[link].addr,
						  params->links[link].addr ?
							  ETH_ALEN : 0);
		/* hold the BSS while the connection uses it */
		if (ev->cr.links[link].bss)
			cfg80211_hold_bss(bss_from_pub(ev->cr.links[link].bss));
	}
	ev->cr.status = params->status;
	ev->cr.timeout_reason = params->timeout_reason;
	ev->cr.assoc_encrypted = params->assoc_encrypted;

	spin_lock_irqsave(&wdev->event_lock, flags);
	list_add_tail(&ev->list, &wdev->event_list);
	spin_unlock_irqrestore(&wdev->event_lock, flags);
	queue_work(cfg80211_wq, &rdev->event_work);
}

/* ---- roaming, authorization, disconnects ---- */

void __cfg80211_roamed(struct wireless_dev *wdev, struct cfg80211_roam_info *info)
{
	unsigned int link;
	int first = -1;

	lockdep_assert_wiphy(wdev->wiphy);
	if (WARN_ON(wdev->iftype != NL80211_IFTYPE_STATION &&
		    wdev->iftype != NL80211_IFTYPE_P2P_CLIENT))
		goto out;
	if (WARN_ON(!wdev->connected))
		goto out;
	if (info->valid_links) {
		if (WARN_ON(!info->ap_mld_addr))
			goto out;
		for_each_valid_link(info, link)
			if (WARN_ON(!info->links[link].addr))
				goto out;
	}
	cfg80211_wdev_release_bsses(wdev);
	for_each_valid_link(info, link) {
		if (WARN_ON(!info->links[link].bss))
			goto out;
	}
	memset(wdev->links, 0, sizeof(wdev->links));
	wdev->valid_links = info->valid_links;
	for_each_valid_link(info, link) {
		cfg80211_hold_bss(bss_from_pub(info->links[link].bss));
		wdev->links[link].client.current_bss =
			bss_from_pub(info->links[link].bss);
		if (first < 0)
			first = (int)link;
	}
	if (first < 0)
		goto out;
	ether_addr_copy(wdev->u.client.connected_addr,
			info->valid_links ? info->ap_mld_addr :
					    info->links[0].bss->bssid);
	if (info->valid_links)
		for_each_valid_link(info, link)
			memcpy(wdev->links[link].addr, info->links[link].addr,
			       ETH_ALEN);
	nl80211_send_roamed(wiphy_to_rdev(wdev->wiphy), wdev->netdev, info,
			    GFP_KERNEL);
	cfg80211_country_hint_from_bss(wdev, info->links[first].bss);
	return;
out:
	for_each_valid_link(info, link)
		cfg80211_put_bss(wdev->wiphy, info->links[link].bss);
}

void cfg80211_roamed(struct net_device *dev, struct cfg80211_roam_info *info,
		     gfp_t gfp)
{
	struct wireless_dev *wdev = dev->ieee80211_ptr;
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(wdev->wiphy);
	struct cfg80211_event *ev;
	unsigned long flags;
	unsigned int link;
	size_t extra;
	u8 *next;

	if (info->valid_links) {
		for_each_valid_link(info, link) {
			if (!info->links[link].bss && info->links[link].bssid)
				info->links[link].bss = cfg80211_get_bss(
					wdev->wiphy, info->links[link].channel,
					info->links[link].bssid,
					wdev->u.client.ssid,
					wdev->u.client.ssid_len,
					wdev->conn_bss_type,
					IEEE80211_PRIVACY_ANY);
			if (WARN_ON(!info->links[link].bss))
				return;
		}
	} else if (!info->links[0].bss) {
		info->links[0].bss = cfg80211_get_bss(wdev->wiphy,
						      info->links[0].channel,
						      info->links[0].bssid,
						      wdev->u.client.ssid,
						      wdev->u.client.ssid_len,
						      wdev->conn_bss_type,
						      IEEE80211_PRIVACY_ANY);
		if (WARN_ON(!info->links[0].bss))
			return;
	}
	extra = info->req_ie_len + info->resp_ie_len + info->fils.kek_len +
		info->fils.pmk_len + (info->fils.pmkid ? WLAN_PMKID_LEN : 0) +
		(info->ap_mld_addr ? ETH_ALEN : 0);
	for_each_valid_link(info, link) {
		if (info->links[link].addr)
			extra += ETH_ALEN;
		if (info->links[link].bssid)
			extra += ETH_ALEN;
	}
	ev = kzalloc(sizeof(*ev) + extra, gfp);
	if (!ev) {
		for_each_valid_link(info, link)
			cfg80211_put_bss(wdev->wiphy, info->links[link].bss);
		return;
	}
	ev->type = EVENT_ROAMED;
	next = (u8 *)(ev + 1);
	ev->rm.req_ie = ev_copy(&next, info->req_ie, info->req_ie_len);
	ev->rm.req_ie_len = ev->rm.req_ie ? info->req_ie_len : 0;
	ev->rm.resp_ie = ev_copy(&next, info->resp_ie, info->resp_ie_len);
	ev->rm.resp_ie_len = ev->rm.resp_ie ? info->resp_ie_len : 0;
	ev->rm.fils.kek = ev_copy(&next, info->fils.kek, info->fils.kek_len);
	ev->rm.fils.kek_len = ev->rm.fils.kek ? info->fils.kek_len : 0;
	ev->rm.fils.pmk = ev_copy(&next, info->fils.pmk, info->fils.pmk_len);
	ev->rm.fils.pmk_len = ev->rm.fils.pmk ? info->fils.pmk_len : 0;
	ev->rm.fils.pmkid = ev_copy(&next, info->fils.pmkid,
				    info->fils.pmkid ? WLAN_PMKID_LEN : 0);
	ev->rm.fils.update_erp_next_seq_num = info->fils.update_erp_next_seq_num;
	ev->rm.fils.erp_next_seq_num = info->fils.erp_next_seq_num;
	ev->rm.ap_mld_addr = ev_copy(&next, info->ap_mld_addr,
				     info->ap_mld_addr ? ETH_ALEN : 0);
	ev->rm.valid_links = info->valid_links;
	for_each_valid_link(info, link) {
		ev->rm.links[link].bss = info->links[link].bss;
		ev->rm.links[link].channel = info->links[link].channel;
		ev->rm.links[link].addr = ev_copy(&next, info->links[link].addr,
						  info->links[link].addr ?
							  ETH_ALEN : 0);
		ev->rm.links[link].bssid = ev_copy(&next, info->links[link].bssid,
						   info->links[link].bssid ?
							   ETH_ALEN : 0);
	}
	spin_lock_irqsave(&wdev->event_lock, flags);
	list_add_tail(&ev->list, &wdev->event_list);
	spin_unlock_irqrestore(&wdev->event_lock, flags);
	queue_work(cfg80211_wq, &rdev->event_work);
}

void __cfg80211_port_authorized(struct wireless_dev *wdev, const u8 *peer_addr,
				const u8 *td_bitmap, u8 td_bitmap_len)
{
	lockdep_assert_wiphy(wdev->wiphy);
	if (WARN_ON(wdev->iftype != NL80211_IFTYPE_STATION &&
		    wdev->iftype != NL80211_IFTYPE_P2P_CLIENT &&
		    wdev->iftype != NL80211_IFTYPE_AP &&
		    wdev->iftype != NL80211_IFTYPE_P2P_GO))
		return;
	if (wdev->iftype == NL80211_IFTYPE_STATION ||
	    wdev->iftype == NL80211_IFTYPE_P2P_CLIENT) {
		if (WARN_ON(!wdev->connected) ||
		    WARN_ON(!ether_addr_equal(wdev->u.client.connected_addr,
					      peer_addr)))
			return;
	}
	nl80211_send_port_authorized(wiphy_to_rdev(wdev->wiphy), wdev->netdev,
				     peer_addr, td_bitmap, td_bitmap_len);
}

void cfg80211_port_authorized(struct net_device *dev, const u8 *peer_addr,
			      const u8 *td_bitmap, u8 td_bitmap_len, gfp_t gfp)
{
	struct wireless_dev *wdev = dev->ieee80211_ptr;
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(wdev->wiphy);
	struct cfg80211_event *ev;
	unsigned long flags;

	if (WARN_ON(!peer_addr))
		return;
	ev = kzalloc(sizeof(*ev) + td_bitmap_len, gfp);
	if (!ev)
		return;
	ev->type = EVENT_PORT_AUTHORIZED;
	memcpy(ev->pa.peer_addr, peer_addr, ETH_ALEN);
	ev->pa.td_bitmap = (u8 *)(ev + 1);
	ev->pa.td_bitmap_len = td_bitmap_len;
	if (td_bitmap && td_bitmap_len)
		memcpy((u8 *)(ev + 1), td_bitmap, td_bitmap_len);
	spin_lock_irqsave(&wdev->event_lock, flags);
	list_add_tail(&ev->list, &wdev->event_list);
	spin_unlock_irqrestore(&wdev->event_lock, flags);
	queue_work(cfg80211_wq, &rdev->event_work);
}

static void cfg80211_disconnect_reg_wk(struct work_struct *work)
{
	(void)work;
	rtnl_lock();
	regulatory_hint_disconnect();
	rtnl_unlock();
}

static struct work_struct cfg80211_disconnect_work;

void cfg80211_sme_init(void)
{
	INIT_WORK(&cfg80211_disconnect_work, cfg80211_disconnect_reg_wk);
}

static void cfg80211_schedule_disconnect_work(void)
{
	schedule_work(&cfg80211_disconnect_work);
}

void __cfg80211_disconnected(struct net_device *dev, const u8 *ie,
			     size_t ie_len, u16 reason, bool from_ap)
{
	struct wireless_dev *wdev = dev->ieee80211_ptr;
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(wdev->wiphy);
	int max_key_idx = 5;

	lockdep_assert_wiphy(wdev->wiphy);
	if (WARN_ON(wdev->iftype != NL80211_IFTYPE_STATION &&
		    wdev->iftype != NL80211_IFTYPE_P2P_CLIENT))
		return;
	cfg80211_wdev_release_bsses(wdev);
	wdev->valid_links = 0;
	wdev->connected = false;
	wdev->u.client.ssid_len = 0;
	wdev->conn_owner_nlportid = 0;
	kfree_sensitive(wdev->connect_keys);
	wdev->connect_keys = NULL;

	nl80211_send_disconnected(rdev, dev, reason, ie, ie_len, from_ap);

	/* a critical protocol window ends with the connection */
	if (rdev->ops->crit_proto_stop && rdev->crit_proto_nlportid) {
		rdev->crit_proto_nlportid = 0;
		rdev->ops->crit_proto_stop(&rdev->wiphy, wdev);
	}
	/* every key goes (pairwise, group, integrity, beacon) */
	if (rdev->ops->del_key) {
		if (wiphy_ext_feature_isset(wdev->wiphy,
					    NL80211_EXT_FEATURE_BEACON_PROTECTION) ||
		    wiphy_ext_feature_isset(wdev->wiphy,
					    NL80211_EXT_FEATURE_BEACON_PROTECTION_CLIENT))
			max_key_idx = 7;
		for (int i = 0; i <= max_key_idx; i++)
			rdev->ops->del_key(&rdev->wiphy, wdev, -1, (u8)i, false,
					   NULL);
	}
	if (rdev->ops->set_qos_map)
		rdev->ops->set_qos_map(&rdev->wiphy, dev, NULL);
	cfg80211_schedule_disconnect_work();
	cfg80211_schedule_channels_check(wdev);
}

void cfg80211_disconnected(struct net_device *dev, u16 reason, const u8 *ie,
			   size_t ie_len, bool locally_generated, gfp_t gfp)
{
	struct wireless_dev *wdev = dev->ieee80211_ptr;
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(wdev->wiphy);
	struct cfg80211_event *ev;
	unsigned long flags;

	ev = kzalloc(sizeof(*ev) + ie_len, gfp);
	if (!ev)
		return;
	ev->type = EVENT_DISCONNECTED;
	ev->dc.ie = (u8 *)(ev + 1);
	ev->dc.ie_len = ie_len;
	if (ie && ie_len)
		memcpy((u8 *)(ev + 1), ie, ie_len);
	ev->dc.reason = reason;
	ev->dc.locally_generated = locally_generated;
	spin_lock_irqsave(&wdev->event_lock, flags);
	list_add_tail(&ev->list, &wdev->event_list);
	spin_unlock_irqrestore(&wdev->event_lock, flags);
	queue_work(cfg80211_wq, &rdev->event_work);
}

int cfg80211_connect(struct cfg80211_registered_device *rdev,
		     struct net_device *dev,
		     struct cfg80211_connect_params *connect,
		     struct cfg80211_cached_keys *connkeys,
		     const u8 *prev_bssid)
{
	struct wireless_dev *wdev = dev->ieee80211_ptr;
	int err;

	lockdep_assert_wiphy(wdev->wiphy);
	/* connecting or connected to another SSID */
	if (wdev->u.client.ssid_len &&
	    (wdev->u.client.ssid_len != connect->ssid_len ||
	     memcmp(wdev->u.client.ssid, connect->ssid,
		    wdev->u.client.ssid_len)))
		return -EALREADY;
	/* reassociation only from the AP we are connected to */
	if (wdev->connected) {
		if (!prev_bssid)
			return -EALREADY;
		if (!ether_addr_equal(prev_bssid, wdev->u.client.connected_addr))
			return -ENOTCONN;
	}
	cfg80211_oper_and_ht_capa(&connect->ht_capa_mask,
				  rdev->wiphy.ht_capa_mod_mask);
	cfg80211_oper_and_vht_capa(&connect->vht_capa_mask,
				   rdev->wiphy.vht_capa_mod_mask);
	if (connkeys && connkeys->def >= 0) {
		int idx = connkeys->def;
		u32 cipher = connkeys->params[idx].cipher;

		/* only WEP keys: the connection uses WEP */
		if (cipher == WLAN_CIPHER_SUITE_WEP40 ||
		    cipher == WLAN_CIPHER_SUITE_WEP104) {
			connect->crypto.ciphers_pairwise[0] = cipher;
			connect->crypto.n_ciphers_pairwise = 1;
			connect->crypto.cipher_group = cipher;
		}
	}
	wdev->connect_keys = connkeys;
	if (connect->ssid_len > IEEE80211_MAX_SSID_LEN)
		return -EINVAL;
	memcpy(wdev->u.client.ssid, connect->ssid, connect->ssid_len);
	wdev->u.client.ssid_len = (u8)connect->ssid_len;
	wdev->conn_bss_type = connect->pbss ? IEEE80211_BSS_TYPE_PBSS :
					      IEEE80211_BSS_TYPE_ESS;
	if (!rdev->ops->connect)
		err = cfg80211_sme_connect(wdev, connect, prev_bssid);
	else
		err = rdev->ops->connect(&rdev->wiphy, dev, connect);
	if (err) {
		wdev->connect_keys = NULL;
		/* a refused reassociation keeps the connection */
		if (!wdev->connected)
			wdev->u.client.ssid_len = 0;
		return err;
	}
	return 0;
}

int cfg80211_disconnect(struct cfg80211_registered_device *rdev,
			struct net_device *dev, u16 reason, bool wextev)
{
	struct wireless_dev *wdev = dev->ieee80211_ptr;
	int err = 0;

	(void)wextev;
	lockdep_assert_wiphy(wdev->wiphy);
	kfree_sensitive(wdev->connect_keys);
	wdev->connect_keys = NULL;
	wdev->conn_owner_nlportid = 0;
	if (wdev->conn)
		err = cfg80211_sme_disconnect(wdev, reason);
	else if (!rdev->ops->disconnect)
		cfg80211_mlme_down(rdev, dev);
	else if (wdev->u.client.ssid_len)
		err = rdev->ops->disconnect(&rdev->wiphy, dev, reason);
	/* fully connected: cfg80211_disconnected() clears it later */
	if (!wdev->connected)
		wdev->u.client.ssid_len = 0;
	return err;
}

/* The owner of the connection (its netlink socket) went away. */
void cfg80211_autodisconnect_wk(struct wiphy *wiphy, struct wiphy_work *work)
{
	struct wireless_dev *wdev =
		container_of(work, struct wireless_dev, disconnect_wk);
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(wiphy);

	if (wdev->conn_owner_nlportid)
		return;
	switch (wdev->iftype) {
	case NL80211_IFTYPE_ADHOC:
		cfg80211_leave_ibss(rdev, wdev->netdev, false);
		break;
	case NL80211_IFTYPE_AP:
	case NL80211_IFTYPE_P2P_GO:
		cfg80211_stop_ap(rdev, wdev->netdev, -1, false);
		break;
	case NL80211_IFTYPE_MESH_POINT:
		if (rdev->ops->leave_mesh)
			rdev->ops->leave_mesh(wiphy, wdev->netdev);
		break;
	case NL80211_IFTYPE_STATION:
	case NL80211_IFTYPE_P2P_CLIENT:
		/* a connection the core made, or one being made: down */
		if (wdev->conn) {
			cfg80211_disconnect(rdev, wdev->netdev,
					    WLAN_REASON_DEAUTH_LEAVING, true);
			break;
		}
		/* user space did the steps itself: deauthenticate */
		if (wdev->connected && rdev->ops->deauth)
			cfg80211_mlme_deauth(rdev, wdev->netdev,
					     wdev->u.client.connected_addr,
					     NULL, 0,
					     WLAN_REASON_DEAUTH_LEAVING, false);
		else if (rdev->ops->disconnect)
			cfg80211_disconnect(rdev, wdev->netdev,
					    WLAN_REASON_DEAUTH_LEAVING, true);
		break;
	default:
		break;
	}
}

/* ---- the event queue ---- */

void cfg80211_process_wdev_events(struct wireless_dev *wdev)
{
	struct cfg80211_event *ev;
	unsigned long flags;

	spin_lock_irqsave(&wdev->event_lock, flags);
	while (!list_empty(&wdev->event_list)) {
		ev = list_first_entry(&wdev->event_list, struct cfg80211_event,
				      list);
		list_del(&ev->list);
		spin_unlock_irqrestore(&wdev->event_lock, flags);

		switch (ev->type) {
		case EVENT_CONNECT_RESULT:
			__cfg80211_connect_result(wdev->netdev, &ev->cr,
						  ev->cr.status == WLAN_STATUS_SUCCESS);
			break;
		case EVENT_ROAMED:
			__cfg80211_roamed(wdev, &ev->rm);
			break;
		case EVENT_DISCONNECTED:
			__cfg80211_disconnected(wdev->netdev, ev->dc.ie,
						ev->dc.ie_len, ev->dc.reason,
						!ev->dc.locally_generated);
			break;
		case EVENT_IBSS_JOINED:
			nl80211_send_ibss_bssid(wiphy_to_rdev(wdev->wiphy),
						wdev->netdev, ev->ij.bssid,
						GFP_KERNEL);
			break;
		case EVENT_STOPPED:
			cfg80211_leave_locked(wiphy_to_rdev(wdev->wiphy), wdev, -1);
			break;
		case EVENT_PORT_AUTHORIZED:
			__cfg80211_port_authorized(wdev, ev->pa.peer_addr,
						   ev->pa.td_bitmap,
						   ev->pa.td_bitmap_len);
			break;
		}
		kfree_sensitive(ev);
		spin_lock_irqsave(&wdev->event_lock, flags);
	}
	spin_unlock_irqrestore(&wdev->event_lock, flags);
}

void cfg80211_process_rdev_events(struct cfg80211_registered_device *rdev)
{
	struct wireless_dev *wdev;

	lockdep_assert_held(&rdev->wiphy.mtx);
	list_for_each_entry(wdev, &rdev->wiphy.wdev_list, list)
		cfg80211_process_wdev_events(wdev);
}

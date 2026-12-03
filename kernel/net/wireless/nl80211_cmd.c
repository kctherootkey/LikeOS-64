/* LikeOS wireless core -- nl80211 commands: scanning, authentication,
 * association and connections, keys, stations, access point operation,
 * management and control-port frames, power save, link quality
 * monitoring, PMKSA caching, and the rest of the configuration commands.
 *
 * Every handler runs between nl80211_pre_doit() and nl80211_post_doit()
 * (nl80211.c): user_ptr[0] is the registered device, user_ptr[1] the net
 * device or wireless_dev the request names; the wiphy lock is held.
 * Attribute values have passed the policies; lengths of binary attributes
 * that have structure (IEs, frames, cipher lists) are checked here.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "nl80211_int.h"

/* Elements: every element inside the buffer. */
static bool nl80211_valid_ies(const struct nlattr *attr)
{
	const u8 *data;
	int len;

	if (!attr)
		return true;
	data = nla_data(attr);
	len = nla_len(attr);
	{
		const struct element *elem;

		for_each_element(elem, data, (size_t)len)
			;
		return for_each_element_completed(elem, data, (size_t)len);
	}
}

/* ===========================================================================
 * Scanning
 * ======================================================================== */

static int validate_scan_freqs(struct nlattr *freqs)
{
	struct nlattr *attr1, *attr2;
	int n_channels = 0, tmp1, tmp2;

	nla_for_each_nested(attr1, freqs, tmp1)
		if (nla_len(attr1) != sizeof(u32))
			return 0;
	nla_for_each_nested(attr1, freqs, tmp1) {
		n_channels++;
		/* a frequency listed twice counts once */
		nla_for_each_nested(attr2, freqs, tmp2) {
			if (attr1 == attr2)
				break;
			if (nla_get_u32(attr1) == nla_get_u32(attr2))
				return 0;
		}
	}
	return n_channels;
}

static bool is_band_valid(struct wiphy *wiphy, enum nl80211_band b)
{
	return b < NUM_NL80211_BANDS && wiphy->bands[b];
}

static int parse_bss_select(struct nlattr *nla, struct wiphy *wiphy,
			    struct cfg80211_bss_selection *bss_select)
{
	struct nlattr *attr[NL80211_BSS_SELECT_ATTR_MAX + 1];
	struct nlattr *nest;
	int err, i, rem;
	bool found = false;

	/* only process one nested attribute */
	nest = nla_data(nla);
	if (!nla_ok(nest, nla_len(nla)))
		return -EINVAL;
	err = nla_parse_nested_deprecated(attr, NL80211_BSS_SELECT_ATTR_MAX,
					  nest, NULL, NULL);
	if (err)
		return err;
	/* only one attribute may be given */
	for (i = 0; i <= NL80211_BSS_SELECT_ATTR_MAX; i++) {
		if (attr[i]) {
			if (found)
				return -EINVAL;
			found = true;
		}
	}
	bss_select->behaviour = __NL80211_BSS_SELECT_ATTR_INVALID;
	if (attr[NL80211_BSS_SELECT_ATTR_RSSI])
		bss_select->behaviour = NL80211_BSS_SELECT_ATTR_RSSI;
	if (attr[NL80211_BSS_SELECT_ATTR_BAND_PREF]) {
		if (nla_len(attr[NL80211_BSS_SELECT_ATTR_BAND_PREF]) != 4)
			return -EINVAL;
		bss_select->behaviour = NL80211_BSS_SELECT_ATTR_BAND_PREF;
		bss_select->param.band_pref =
			nla_get_u32(attr[NL80211_BSS_SELECT_ATTR_BAND_PREF]);
		if (!is_band_valid(wiphy, bss_select->param.band_pref))
			return -EINVAL;
	}
	if (attr[NL80211_BSS_SELECT_ATTR_RSSI_ADJUST]) {
		struct nl80211_bss_select_rssi_adjust *adj_param;

		if (nla_len(attr[NL80211_BSS_SELECT_ATTR_RSSI_ADJUST]) !=
		    (int)sizeof(*adj_param))
			return -EINVAL;
		adj_param = nla_data(attr[NL80211_BSS_SELECT_ATTR_RSSI_ADJUST]);
		bss_select->behaviour = NL80211_BSS_SELECT_ATTR_RSSI_ADJUST;
		bss_select->param.adjust.band = adj_param->band;
		bss_select->param.adjust.delta = adj_param->delta;
		if (!is_band_valid(wiphy, bss_select->param.adjust.band))
			return -EINVAL;
	}
	/* user-space did not provide behaviour attribute */
	if (bss_select->behaviour == __NL80211_BSS_SELECT_ATTR_INVALID)
		return -EINVAL;
	if (!(wiphy->bss_select_support & BIT(bss_select->behaviour)))
		return -EINVAL;
	(void)rem;
	return 0;
}

static int nl80211_parse_random_mac(struct nlattr **attrs, u8 *mac_addr,
				    u8 *mac_addr_mask)
{
	if (!attrs[NL80211_ATTR_MAC] && !attrs[NL80211_ATTR_MAC_MASK]) {
		eth_zero_addr(mac_addr);
		eth_zero_addr(mac_addr_mask);
		mac_addr[0] = 0x2;
		mac_addr_mask[0] = 0x3;
		return 0;
	}
	/* need both or none */
	if (!attrs[NL80211_ATTR_MAC] || !attrs[NL80211_ATTR_MAC_MASK])
		return -EINVAL;
	memcpy(mac_addr, nla_data(attrs[NL80211_ATTR_MAC]), ETH_ALEN);
	memcpy(mac_addr_mask, nla_data(attrs[NL80211_ATTR_MAC_MASK]), ETH_ALEN);
	/* don't allow or configure an mcast address */
	if (!is_multicast_ether_addr(mac_addr_mask) ||
	    is_multicast_ether_addr(mac_addr))
		return -EINVAL;
	/* bits not randomised come from the address */
	for (int i = 0; i < ETH_ALEN; i++)
		mac_addr[i] &= mac_addr_mask[i];
	return 0;
}

static bool cfg80211_off_channel_oper_allowed(struct wireless_dev *wdev,
					      struct ieee80211_channel *chan)
{
	(void)wdev;
	(void)chan;
	/* no regulatory restriction on going off channel in this core */
	return true;
}

static int nl80211_check_scan_flags(struct wiphy *wiphy,
				    struct wireless_dev *wdev, void *request,
				    struct nlattr **attrs, bool is_sched_scan)
{
	u8 *mac_addr, *mac_addr_mask;
	u32 *flags;
	enum nl80211_feature_flags randomness_flag;

	if (!attrs[NL80211_ATTR_SCAN_FLAGS])
		return 0;
	if (is_sched_scan) {
		struct cfg80211_sched_scan_request *req = request;

		randomness_flag = wdev ? NL80211_FEATURE_SCHED_SCAN_RANDOM_MAC_ADDR :
					 NL80211_FEATURE_ND_RANDOM_MAC_ADDR;
		flags = &req->flags;
		mac_addr = req->mac_addr;
		mac_addr_mask = req->mac_addr_mask;
	} else {
		struct cfg80211_scan_request *req = request;

		randomness_flag = NL80211_FEATURE_SCAN_RANDOM_MAC_ADDR;
		flags = &req->flags;
		mac_addr = req->mac_addr;
		mac_addr_mask = req->mac_addr_mask;
	}
	*flags = nla_get_u32(attrs[NL80211_ATTR_SCAN_FLAGS]);
	if (((*flags & NL80211_SCAN_FLAG_LOW_PRIORITY) &&
	     !(wiphy->features & NL80211_FEATURE_LOW_PRIORITY_SCAN)) ||
	    ((*flags & NL80211_SCAN_FLAG_LOW_SPAN) &&
	     !wiphy_ext_feature_isset(wiphy, NL80211_EXT_FEATURE_LOW_SPAN_SCAN)) ||
	    ((*flags & NL80211_SCAN_FLAG_LOW_POWER) &&
	     !wiphy_ext_feature_isset(wiphy, NL80211_EXT_FEATURE_LOW_POWER_SCAN)) ||
	    ((*flags & NL80211_SCAN_FLAG_HIGH_ACCURACY) &&
	     !wiphy_ext_feature_isset(wiphy,
				      NL80211_EXT_FEATURE_HIGH_ACCURACY_SCAN)))
		return -EOPNOTSUPP;
	if (*flags & NL80211_SCAN_FLAG_RANDOM_ADDR) {
		int err;

		if (!(wiphy->features & randomness_flag) ||
		    (wdev && wdev->connected))
			return -EOPNOTSUPP;
		err = nl80211_parse_random_mac(attrs, mac_addr, mac_addr_mask);
		if (err)
			return err;
	}
	if ((*flags & NL80211_SCAN_FLAG_FILS_MAX_CHANNEL_TIME) &&
	    !wiphy_ext_feature_isset(wiphy,
				     NL80211_EXT_FEATURE_FILS_MAX_CHANNEL_TIME))
		return -EOPNOTSUPP;
	if ((*flags & NL80211_SCAN_FLAG_ACCEPT_BCAST_PROBE_RESP) &&
	    !wiphy_ext_feature_isset(wiphy,
				     NL80211_EXT_FEATURE_ACCEPT_BCAST_PROBE_RESP))
		return -EOPNOTSUPP;
	if ((*flags & NL80211_SCAN_FLAG_OCE_PROBE_REQ_DEFERRAL_SUPPRESSION) &&
	    !wiphy_ext_feature_isset(wiphy,
				     NL80211_EXT_FEATURE_OCE_PROBE_REQ_DEFERRAL_SUPPRESSION))
		return -EOPNOTSUPP;
	if ((*flags & NL80211_SCAN_FLAG_OCE_PROBE_REQ_HIGH_TX_RATE) &&
	    !wiphy_ext_feature_isset(wiphy,
				     NL80211_EXT_FEATURE_OCE_PROBE_REQ_HIGH_TX_RATE))
		return -EOPNOTSUPP;
	if ((*flags & NL80211_SCAN_FLAG_RANDOM_SN) &&
	    !wiphy_ext_feature_isset(wiphy, NL80211_EXT_FEATURE_SCAN_RANDOM_SN))
		return -EOPNOTSUPP;
	if ((*flags & NL80211_SCAN_FLAG_MIN_PREQ_CONTENT) &&
	    !wiphy_ext_feature_isset(wiphy,
				     NL80211_EXT_FEATURE_SCAN_MIN_PREQ_CONTENT))
		return -EOPNOTSUPP;
	return 0;
}

int nl80211_trigger_scan(sk_buff_t *skb, struct genl_info *info)
{
	struct cfg80211_registered_device *rdev = info->user_ptr[0];
	struct wireless_dev *wdev = info->user_ptr[1];
	struct cfg80211_scan_request_int *request;
	struct nlattr *scan_freqs = NULL;
	bool scan_freqs_khz = false;
	struct nlattr *attr;
	struct wiphy *wiphy;
	int err, tmp, n_ssids = 0, n_channels, i;
	size_t ie_len, size;

	(void)skb;
	wiphy = &rdev->wiphy;
	if (wdev->iftype == NL80211_IFTYPE_NAN)
		return -EOPNOTSUPP;
	if (!rdev->ops->scan)
		return -EOPNOTSUPP;
	if (rdev->scan_req || rdev->scan_msg)
		return -EBUSY;
	if (info->attrs[NL80211_ATTR_SCAN_FREQ_KHZ]) {
		if (!wiphy_ext_feature_isset(wiphy, NL80211_EXT_FEATURE_SCAN_FREQ_KHZ))
			return -EOPNOTSUPP;
		scan_freqs = info->attrs[NL80211_ATTR_SCAN_FREQ_KHZ];
		scan_freqs_khz = true;
	} else if (info->attrs[NL80211_ATTR_SCAN_FREQUENCIES]) {
		scan_freqs = info->attrs[NL80211_ATTR_SCAN_FREQUENCIES];
	}
	if (scan_freqs) {
		n_channels = validate_scan_freqs(scan_freqs);
		if (!n_channels)
			return -EINVAL;
	} else {
		n_channels = (int)ieee80211_get_num_supported_channels(wiphy);
	}
	if (info->attrs[NL80211_ATTR_SCAN_SSIDS])
		nla_for_each_nested(attr, info->attrs[NL80211_ATTR_SCAN_SSIDS], tmp)
			n_ssids++;
	if (n_ssids > wiphy->max_scan_ssids)
		return -EINVAL;
	if (info->attrs[NL80211_ATTR_IE]) {
		if (!nl80211_valid_ies(info->attrs[NL80211_ATTR_IE]))
			return -EINVAL;
		ie_len = nla_len(info->attrs[NL80211_ATTR_IE]);
	} else {
		ie_len = 0;
	}
	if (ie_len > wiphy->max_scan_ie_len)
		return -EINVAL;

	size = sizeof(*request) + sizeof(request->req.channels[0]) * (size_t)n_channels +
	       sizeof(struct cfg80211_ssid) * (size_t)n_ssids + ie_len;
	request = kzalloc(size, GFP_KERNEL);
	if (!request)
		return -ENOMEM;
	if (n_ssids)
		request->req.ssids = (void *)&request->req.channels[n_channels];
	request->req.n_ssids = n_ssids;
	if (ie_len) {
		if (n_ssids)
			request->req.ie = (void *)(request->req.ssids + n_ssids);
		else
			request->req.ie = (void *)(request->req.channels + n_channels);
	}

	i = 0;
	if (scan_freqs) {
		/* user specified, bail out if channel not found */
		nla_for_each_nested(attr, scan_freqs, tmp) {
			struct ieee80211_channel *chan;
			int freq = (int)nla_get_u32(attr);

			if (!scan_freqs_khz)
				freq = (int)MHZ_TO_KHZ((u32)freq);
			chan = ieee80211_get_channel_khz(wiphy, (u32)freq);
			if (!chan) {
				err = -EINVAL;
				goto out_free;
			}
			/* ignore disabled channels */
			if (chan->flags & IEEE80211_CHAN_DISABLED ||
			    !cfg80211_wdev_channel_allowed(wdev, chan))
				continue;
			request->req.channels[i] = chan;
			i++;
		}
	} else {
		/* all channels */
		for (int band = 0; band < NUM_NL80211_BANDS; band++) {
			if (!wiphy->bands[band])
				continue;
			for (int j = 0; j < wiphy->bands[band]->n_channels; j++) {
				struct ieee80211_channel *chan;

				chan = &wiphy->bands[band]->channels[j];
				if (chan->flags & IEEE80211_CHAN_DISABLED ||
				    !cfg80211_wdev_channel_allowed(wdev, chan))
					continue;
				request->req.channels[i] = chan;
				i++;
			}
		}
	}
	if (!i) {
		err = -EINVAL;
		goto out_free;
	}
	request->req.n_channels = (u32)i;
	for (i = 0; i < (int)request->req.n_channels; i++) {
		struct ieee80211_channel *chan = request->req.channels[i];

		/* if we can go off-channel to the target channel we're good */
		if (cfg80211_off_channel_oper_allowed(wdev, chan))
			continue;
		if (!cfg80211_wdev_on_sub_chan(wdev, chan, true)) {
			err = -EBUSY;
			goto out_free;
		}
	}
	i = 0;
	if (n_ssids) {
		nla_for_each_nested(attr, info->attrs[NL80211_ATTR_SCAN_SSIDS], tmp) {
			if (nla_len(attr) > IEEE80211_MAX_SSID_LEN) {
				err = -EINVAL;
				goto out_free;
			}
			request->req.ssids[i].ssid_len = (u8)nla_len(attr);
			memcpy(request->req.ssids[i].ssid, nla_data(attr),
			       (size_t)nla_len(attr));
			i++;
		}
	}
	if (info->attrs[NL80211_ATTR_IE]) {
		request->req.ie_len = nla_len(info->attrs[NL80211_ATTR_IE]);
		memcpy((void *)request->req.ie, nla_data(info->attrs[NL80211_ATTR_IE]),
		       request->req.ie_len);
	}
	for (i = 0; i < NUM_NL80211_BANDS; i++)
		if (wiphy->bands[i])
			request->req.rates[i] = (1 << wiphy->bands[i]->n_bitrates) - 1;
	if (info->attrs[NL80211_ATTR_SCAN_SUPP_RATES]) {
		nla_for_each_nested(attr, info->attrs[NL80211_ATTR_SCAN_SUPP_RATES],
				    tmp) {
			enum nl80211_band band = nla_type(attr);

			if (band < 0 || band >= NUM_NL80211_BANDS) {
				err = -EINVAL;
				goto out_free;
			}
			if (!wiphy->bands[band])
				continue;
			err = ieee80211_get_ratemask(wiphy->bands[band],
						     nla_data(attr), nla_len(attr),
						     &request->req.rates[band]);
			if (err)
				goto out_free;
		}
	}
	if (info->attrs[NL80211_ATTR_MEASUREMENT_DURATION]) {
		request->req.duration =
			nla_get_u16(info->attrs[NL80211_ATTR_MEASUREMENT_DURATION]);
		request->req.duration_mandatory =
			nla_get_flag(info->attrs[NL80211_ATTR_MEASUREMENT_DURATION_MANDATORY]);
	}
	err = nl80211_check_scan_flags(wiphy, wdev, &request->req, info->attrs,
				       false);
	if (err)
		goto out_free;
	request->req.no_cck = nla_get_flag(info->attrs[NL80211_ATTR_TX_NO_CCK_RATE]);
	/* the BSSID to scan for: broadcast unless user space says */
	if (info->attrs[NL80211_ATTR_BSSID])
		memcpy(request->req.bssid,
		       nla_data(info->attrs[NL80211_ATTR_BSSID]), ETH_ALEN);
	else if (!(request->req.flags & NL80211_SCAN_FLAG_RANDOM_ADDR) &&
		 info->attrs[NL80211_ATTR_MAC])
		memcpy(request->req.bssid, nla_data(info->attrs[NL80211_ATTR_MAC]),
		       ETH_ALEN);
	else
		eth_broadcast_addr(request->req.bssid);
	request->req.tsf_report_link_id = (s8)nl80211_link_id_or_invalid(info->attrs);
	request->req.wdev = wdev;
	request->req.wiphy = &rdev->wiphy;
	request->req.scan_start = jiffies;
	rdev->scan_req = request;
	err = rdev->ops->scan(&rdev->wiphy, &request->req);
	if (err)
		goto out_free;
	nl80211_send_scan_start(rdev, wdev);
	if (wdev->netdev)
		dev_hold(wdev->netdev);
	return 0;
out_free:
	rdev->scan_req = NULL;
	kfree(request);
	return err;
}

int nl80211_abort_scan(sk_buff_t *skb, struct genl_info *info)
{
	struct cfg80211_registered_device *rdev = info->user_ptr[0];
	struct wireless_dev *wdev = info->user_ptr[1];

	(void)skb;
	if (!rdev->ops->abort_scan)
		return -EOPNOTSUPP;
	if (rdev->scan_msg)
		return 0;
	if (!rdev->scan_req)
		return -ENOENT;
	rdev->ops->abort_scan(&rdev->wiphy, wdev);
	return 0;
}

static int nl80211_send_bss(sk_buff_t *msg, struct netlink_callback *cb,
			    u32 seq, int flags,
			    struct cfg80211_registered_device *rdev,
			    struct wireless_dev *wdev,
			    struct cfg80211_internal_bss *intbss)
{
	struct cfg80211_bss *res = &intbss->pub;
	const struct cfg80211_bss_ies *ies;
	unsigned int link_id;
	void *hdr;
	struct nlattr *bss;

	lockdep_assert_wiphy(wdev->wiphy);
	hdr = nl80211hdr_put(msg, NETLINK_CB(cb->skb).portid, seq, flags,
			     NL80211_CMD_NEW_SCAN_RESULTS);
	if (!hdr)
		return -1;
	genl_dump_check_consistent(cb, hdr);
	if (nla_put_u32(msg, NL80211_ATTR_GENERATION, rdev->bss_generation))
		goto nla_put_failure;
	if (wdev->netdev &&
	    nla_put_u32(msg, NL80211_ATTR_IFINDEX, (u32)wdev->netdev->ifindex))
		goto nla_put_failure;
	if (nla_put_u64_64bit(msg, NL80211_ATTR_WDEV, wdev_id(wdev),
			      NL80211_ATTR_PAD))
		goto nla_put_failure;
	bss = nla_nest_start_noflag(msg, NL80211_ATTR_BSS);
	if (!bss)
		goto nla_put_failure;
	if ((!is_zero_ether_addr(res->bssid) &&
	     nla_put(msg, NL80211_BSS_BSSID, ETH_ALEN, res->bssid)))
		goto nla_put_failure;

	rcu_read_lock();
	/* probe response data or not */
	if (rcu_access_pointer(res->proberesp_ies) &&
	    nla_put_flag(msg, NL80211_BSS_PRESP_DATA))
		goto fail_unlock_rcu;
	/* the current IEs, always */
	ies = rcu_dereference(res->ies);
	if (ies) {
		if (nla_put_u64_64bit(msg, NL80211_BSS_TSF, ies->tsf,
				      NL80211_BSS_PAD))
			goto fail_unlock_rcu;
		if (ies->len && nla_put(msg, NL80211_BSS_INFORMATION_ELEMENTS,
					ies->len, ies->data))
			goto fail_unlock_rcu;
	}
	/* the beacon's IEs when they differ from the current ones */
	ies = rcu_dereference(res->beacon_ies);
	if (ies && ies->from_beacon && rcu_access_pointer(res->proberesp_ies)) {
		if (nla_put_u64_64bit(msg, NL80211_BSS_BEACON_TSF, ies->tsf,
				      NL80211_BSS_PAD))
			goto fail_unlock_rcu;
		if (ies->len && nla_put(msg, NL80211_BSS_BEACON_IES, ies->len,
					ies->data))
			goto fail_unlock_rcu;
	}
	rcu_read_unlock();

	if (res->beacon_interval &&
	    nla_put_u16(msg, NL80211_BSS_BEACON_INTERVAL, res->beacon_interval))
		goto nla_put_failure;
	if (nla_put_u16(msg, NL80211_BSS_CAPABILITY, res->capability) ||
	    nla_put_u32(msg, NL80211_BSS_FREQUENCY, res->channel->center_freq) ||
	    nla_put_u32(msg, NL80211_BSS_FREQUENCY_OFFSET,
			res->channel->freq_offset) ||
	    nla_put_u32(msg, NL80211_BSS_SEEN_MS_AGO,
			jiffies_to_msecs(jiffies - intbss->ts)))
		goto nla_put_failure;
	if (intbss->parent_tsf &&
	    (nla_put_u64_64bit(msg, NL80211_BSS_PARENT_TSF, intbss->parent_tsf,
			       NL80211_BSS_PAD) ||
	     nla_put(msg, NL80211_BSS_PARENT_BSSID, ETH_ALEN,
		     intbss->parent_bssid)))
		goto nla_put_failure;
	if (res->ts_boottime &&
	    nla_put_u64_64bit(msg, NL80211_BSS_LAST_SEEN_BOOTTIME,
			      res->ts_boottime, NL80211_BSS_PAD))
		goto nla_put_failure;
	if (!nl80211_put_signal(msg, intbss->pub.chains,
				intbss->pub.chain_signal,
				NL80211_BSS_CHAIN_SIGNAL))
		goto nla_put_failure;
	if (nla_put_u32(msg, NL80211_BSS_USE_FOR, res->use_for))
		goto nla_put_failure;
	if (res->cannot_use_reasons &&
	    nla_put_u64_64bit(msg, NL80211_BSS_CANNOT_USE_REASONS,
			      res->cannot_use_reasons, NL80211_BSS_PAD))
		goto nla_put_failure;
	switch (rdev->wiphy.signal_type) {
	case CFG80211_SIGNAL_TYPE_MBM:
		if (nla_put_u32(msg, NL80211_BSS_SIGNAL_MBM, (u32)res->signal))
			goto nla_put_failure;
		break;
	case CFG80211_SIGNAL_TYPE_UNSPEC:
		if (nla_put_u8(msg, NL80211_BSS_SIGNAL_UNSPEC, (u8)res->signal))
			goto nla_put_failure;
		break;
	default:
		break;
	}
	switch (wdev->iftype) {
	case NL80211_IFTYPE_P2P_CLIENT:
	case NL80211_IFTYPE_STATION:
		for_each_valid_link(wdev, link_id) {
			if (intbss == wdev->links[link_id].client.current_bss &&
			    (nla_put_u32(msg, NL80211_BSS_STATUS,
					 NL80211_BSS_STATUS_ASSOCIATED) ||
			     (wdev->valid_links &&
			      (nla_put_u8(msg, NL80211_BSS_MLO_LINK_ID, (u8)link_id) ||
			       nla_put(msg, NL80211_BSS_MLD_ADDR, ETH_ALEN,
				       wdev->u.client.connected_addr)))))
				goto nla_put_failure;
		}
		break;
	case NL80211_IFTYPE_ADHOC:
		if (intbss == wdev->u.ibss.current_bss &&
		    nla_put_u32(msg, NL80211_BSS_STATUS,
				NL80211_BSS_STATUS_IBSS_JOINED))
			goto nla_put_failure;
		break;
	default:
		break;
	}
	nla_nest_end(msg, bss);
	genlmsg_end(msg, hdr);
	return 0;
fail_unlock_rcu:
	rcu_read_unlock();
nla_put_failure:
	genlmsg_cancel(msg, hdr);
	return -EMSGSIZE;
}

int nl80211_dump_scan(sk_buff_t *skb, struct netlink_callback *cb)
{
	struct cfg80211_registered_device *rdev;
	struct cfg80211_internal_bss *scan;
	struct wireless_dev *wdev;
	int start = (int)cb->args[2], idx = 0;
	int err;

	err = nl80211_prepare_wdev_dump(cb, &rdev, &wdev);
	if (err)
		return err;
	/* the wiphy lock is held: the table does not lose entries that
	 * the interface holds, and the walk is under bss_lock */
	spin_lock_bh(&rdev->bss_lock);
	/* expired entries leave the dump (as a scan's end would) */
	cb->seq = rdev->bss_generation;
	list_for_each_entry(scan, &rdev->bss_list, list) {
		if (++idx <= start)
			continue;
		if (nl80211_send_bss(skb, cb, cb->nlh->nlmsg_seq, NLM_F_MULTI,
				     rdev, wdev, scan) < 0) {
			idx--;
			break;
		}
	}
	spin_unlock_bh(&rdev->bss_lock);
	cb->args[2] = idx;
	wiphy_unlock(&rdev->wiphy);
	return (int)skb->len;
}

/* ---- scheduled scans ---- */

static struct cfg80211_sched_scan_request *
nl80211_parse_sched_scan(struct wiphy *wiphy, struct wireless_dev *wdev,
			 struct nlattr **attrs, int max_match_sets)
{
	struct cfg80211_sched_scan_request *request;
	struct nlattr *attr;
	int err, tmp, n_ssids = 0, n_match_sets = 0, n_channels, i, n_plans = 0;
	size_t ie_len, size;
	s32 default_match_rssi = NL80211_SCAN_RSSI_THOLD_OFF;

	if (attrs[NL80211_ATTR_SCAN_FREQUENCIES]) {
		n_channels = validate_scan_freqs(attrs[NL80211_ATTR_SCAN_FREQUENCIES]);
		if (!n_channels)
			return ERR_PTR(-EINVAL);
	} else {
		n_channels = (int)ieee80211_get_num_supported_channels(wiphy);
	}
	if (attrs[NL80211_ATTR_SCAN_SSIDS])
		nla_for_each_nested(attr, attrs[NL80211_ATTR_SCAN_SSIDS], tmp)
			n_ssids++;
	if (n_ssids > wiphy->max_sched_scan_ssids)
		return ERR_PTR(-EINVAL);
	if (attrs[NL80211_ATTR_SCHED_SCAN_MATCH]) {
		struct nlattr *tb[NL80211_SCHED_SCAN_MATCH_ATTR_MAX + 1];

		nla_for_each_nested(attr, attrs[NL80211_ATTR_SCHED_SCAN_MATCH], tmp) {
			struct nlattr *rssi;

			err = nla_parse_nested_deprecated(tb,
							  NL80211_SCHED_SCAN_MATCH_ATTR_MAX,
							  attr, nl80211_match_policy,
							  NULL);
			if (err)
				return ERR_PTR(err);
			/* SSID and BSSID are mutually exclusive */
			if (tb[NL80211_SCHED_SCAN_MATCH_ATTR_SSID] &&
			    tb[NL80211_SCHED_SCAN_MATCH_ATTR_BSSID])
				return ERR_PTR(-EINVAL);
			/* add other standalone attributes here */
			if (tb[NL80211_SCHED_SCAN_MATCH_ATTR_SSID] ||
			    tb[NL80211_SCHED_SCAN_MATCH_ATTR_BSSID]) {
				n_match_sets++;
				continue;
			}
			rssi = tb[NL80211_SCHED_SCAN_MATCH_ATTR_RSSI];
			if (rssi)
				default_match_rssi = (s32)nla_get_u32(rssi);
		}
	}
	/* a sole RSSI set is one match set */
	if (!n_match_sets && default_match_rssi != NL80211_SCAN_RSSI_THOLD_OFF)
		n_match_sets = 1;
	if (n_match_sets > max_match_sets)
		return ERR_PTR(-EINVAL);
	if (attrs[NL80211_ATTR_IE]) {
		if (!nl80211_valid_ies(attrs[NL80211_ATTR_IE]))
			return ERR_PTR(-EINVAL);
		ie_len = nla_len(attrs[NL80211_ATTR_IE]);
	} else {
		ie_len = 0;
	}
	if (ie_len > wiphy->max_sched_scan_ie_len)
		return ERR_PTR(-EINVAL);
	if (attrs[NL80211_ATTR_SCHED_SCAN_PLANS]) {
		/* interval and plans are mutually exclusive */
		if (attrs[NL80211_ATTR_SCHED_SCAN_INTERVAL])
			return ERR_PTR(-EINVAL);
		nla_for_each_nested(attr, attrs[NL80211_ATTR_SCHED_SCAN_PLANS], tmp)
			n_plans++;
	} else {
		if (!attrs[NL80211_ATTR_SCHED_SCAN_INTERVAL])
			return ERR_PTR(-EINVAL);
		n_plans = 1;
	}
	if (!n_plans || n_plans > (int)wiphy->max_sched_scan_plans)
		return ERR_PTR(-EINVAL);

	size = sizeof(*request) + sizeof(request->channels[0]) * (size_t)n_channels +
	       sizeof(*request->ssids) * (size_t)n_ssids +
	       sizeof(*request->match_sets) * (size_t)n_match_sets +
	       sizeof(*request->scan_plans) * (size_t)n_plans + ie_len;
	request = kzalloc(size, GFP_KERNEL);
	if (!request)
		return ERR_PTR(-ENOMEM);
	request->n_channels = (u32)n_channels;
	if (n_ssids)
		request->ssids = (void *)&request->channels[n_channels];
	request->n_ssids = n_ssids;
	if (ie_len) {
		if (n_ssids)
			request->ie = (void *)(request->ssids + n_ssids);
		else
			request->ie = (void *)(request->channels + n_channels);
	}
	if (n_match_sets) {
		if (request->ie)
			request->match_sets = (void *)(request->ie + ie_len);
		else if (n_ssids)
			request->match_sets = (void *)(request->ssids + n_ssids);
		else
			request->match_sets = (void *)(request->channels + n_channels);
	}
	request->n_match_sets = n_match_sets;
	if (n_match_sets)
		request->scan_plans = (void *)(request->match_sets + n_match_sets);
	else if (request->ie)
		request->scan_plans = (void *)(request->ie + ie_len);
	else if (n_ssids)
		request->scan_plans = (void *)(request->ssids + n_ssids);
	else
		request->scan_plans = (void *)(request->channels + n_channels);
	request->n_scan_plans = n_plans;

	i = 0;
	if (attrs[NL80211_ATTR_SCAN_FREQUENCIES]) {
		nla_for_each_nested(attr, attrs[NL80211_ATTR_SCAN_FREQUENCIES], tmp) {
			struct ieee80211_channel *chan;

			chan = ieee80211_get_channel(wiphy, (int)nla_get_u32(attr));
			if (!chan) {
				err = -EINVAL;
				goto out_free;
			}
			if (chan->flags & IEEE80211_CHAN_DISABLED)
				continue;
			request->channels[i] = chan;
			i++;
		}
	} else {
		for (int band = 0; band < NUM_NL80211_BANDS; band++) {
			if (!wiphy->bands[band])
				continue;
			for (int j = 0; j < wiphy->bands[band]->n_channels; j++) {
				struct ieee80211_channel *chan =
					&wiphy->bands[band]->channels[j];

				if (chan->flags & IEEE80211_CHAN_DISABLED)
					continue;
				request->channels[i] = chan;
				i++;
			}
		}
	}
	if (!i) {
		err = -EINVAL;
		goto out_free;
	}
	request->n_channels = (u32)i;
	i = 0;
	if (n_ssids) {
		nla_for_each_nested(attr, attrs[NL80211_ATTR_SCAN_SSIDS], tmp) {
			if (nla_len(attr) > IEEE80211_MAX_SSID_LEN) {
				err = -EINVAL;
				goto out_free;
			}
			request->ssids[i].ssid_len = (u8)nla_len(attr);
			memcpy(request->ssids[i].ssid, nla_data(attr),
			       (size_t)nla_len(attr));
			i++;
		}
	}
	i = 0;
	if (attrs[NL80211_ATTR_SCHED_SCAN_MATCH]) {
		struct nlattr *tb[NL80211_SCHED_SCAN_MATCH_ATTR_MAX + 1];

		nla_for_each_nested(attr, attrs[NL80211_ATTR_SCHED_SCAN_MATCH], tmp) {
			struct nlattr *ssid, *bssid, *rssi;

			err = nla_parse_nested_deprecated(tb,
							  NL80211_SCHED_SCAN_MATCH_ATTR_MAX,
							  attr, nl80211_match_policy,
							  NULL);
			if (err)
				goto out_free;
			ssid = tb[NL80211_SCHED_SCAN_MATCH_ATTR_SSID];
			bssid = tb[NL80211_SCHED_SCAN_MATCH_ATTR_BSSID];
			if (!ssid && !bssid)
				continue;
			if (WARN_ON(i >= n_match_sets)) {
				err = -EINVAL;
				goto out_free;
			}
			if (ssid) {
				memcpy(request->match_sets[i].ssid.ssid,
				       nla_data(ssid), (size_t)nla_len(ssid));
				request->match_sets[i].ssid.ssid_len =
					(u8)nla_len(ssid);
			}
			if (bssid)
				memcpy(request->match_sets[i].bssid,
				       nla_data(bssid), ETH_ALEN);
			/* special attribute - old implementation w/a */
			request->match_sets[i].rssi_thold = default_match_rssi;
			rssi = tb[NL80211_SCHED_SCAN_MATCH_ATTR_RSSI];
			if (rssi)
				request->match_sets[i].rssi_thold =
					(s32)nla_get_u32(rssi);
			i++;
		}
		/* there was no other matchset, so the RSSI one is alone */
		if (i == 0 && n_match_sets)
			request->match_sets[0].rssi_thold = default_match_rssi;
		request->min_rssi_thold = INT_MAX;
		for (i = 0; i < n_match_sets; i++)
			request->min_rssi_thold = min(request->match_sets[i].rssi_thold,
						      request->min_rssi_thold);
	} else {
		request->min_rssi_thold = NL80211_SCAN_RSSI_THOLD_OFF;
	}
	if (ie_len) {
		request->ie_len = ie_len;
		memcpy((void *)request->ie, nla_data(attrs[NL80211_ATTR_IE]),
		       request->ie_len);
	}
	err = nl80211_check_scan_flags(wiphy, wdev, request, attrs, true);
	if (err)
		goto out_free;
	if (attrs[NL80211_ATTR_SCHED_SCAN_DELAY])
		request->delay = nla_get_u32(attrs[NL80211_ATTR_SCHED_SCAN_DELAY]);
	if (attrs[NL80211_ATTR_SCHED_SCAN_INTERVAL]) {
		u32 interval = nla_get_u32(attrs[NL80211_ATTR_SCHED_SCAN_INTERVAL]);

		if (!interval) {
			err = -EINVAL;
			goto out_free;
		}
		request->scan_plans[0].interval = DIV_ROUND_UP(interval, MSEC_PER_SEC);
		if (request->scan_plans[0].interval >
		    wiphy->max_sched_scan_plan_interval)
			request->scan_plans[0].interval =
				wiphy->max_sched_scan_plan_interval;
	} else {
		struct nlattr *plan;
		int rem;

		i = 0;
		nla_for_each_nested(plan, attrs[NL80211_ATTR_SCHED_SCAN_PLANS], rem) {
			struct nlattr *plan_tb[NL80211_SCHED_SCAN_PLAN_MAX + 1];

			err = nla_parse_nested_deprecated(plan_tb,
							  NL80211_SCHED_SCAN_PLAN_MAX,
							  plan, nl80211_plan_policy,
							  NULL);
			if (err)
				goto out_free;
			if (!plan_tb[NL80211_SCHED_SCAN_PLAN_INTERVAL]) {
				err = -EINVAL;
				goto out_free;
			}
			request->scan_plans[i].interval =
				nla_get_u32(plan_tb[NL80211_SCHED_SCAN_PLAN_INTERVAL]);
			if (!request->scan_plans[i].interval ||
			    request->scan_plans[i].interval >
				    wiphy->max_sched_scan_plan_interval) {
				err = -EINVAL;
				goto out_free;
			}
			if (plan_tb[NL80211_SCHED_SCAN_PLAN_ITERATIONS]) {
				request->scan_plans[i].iterations =
					nla_get_u32(plan_tb[NL80211_SCHED_SCAN_PLAN_ITERATIONS]);
				if (!request->scan_plans[i].iterations ||
				    request->scan_plans[i].iterations >
					    wiphy->max_sched_scan_plan_iterations) {
					err = -EINVAL;
					goto out_free;
				}
			} else if (i < n_plans - 1) {
				/* all plans but the last need iterations */
				err = -EINVAL;
				goto out_free;
			}
			i++;
		}
		/* the last plan runs forever */
		if (request->scan_plans[n_plans - 1].iterations) {
			err = -EINVAL;
			goto out_free;
		}
	}
	request->scan_start = jiffies;
	return request;
out_free:
	kfree(request);
	return ERR_PTR(err);
}

int nl80211_start_sched_scan(sk_buff_t *skb, struct genl_info *info)
{
	struct cfg80211_registered_device *rdev = info->user_ptr[0];
	struct net_device *dev = info->user_ptr[1];
	struct wireless_dev *wdev = dev->ieee80211_ptr;
	struct cfg80211_sched_scan_request *sched_scan_req;
	bool want_multi;
	int err;

	(void)skb;
	if (!rdev->wiphy.max_sched_scan_reqs || !rdev->ops->sched_scan_start)
		return -EOPNOTSUPP;
	want_multi = info->attrs[NL80211_ATTR_SCHED_SCAN_MULTI];
	err = cfg80211_sched_scan_req_possible(rdev, want_multi);
	if (err)
		return err;
	sched_scan_req = nl80211_parse_sched_scan(&rdev->wiphy, wdev, info->attrs,
						  rdev->wiphy.max_match_sets);
	err = PTR_ERR_OR_ZERO(sched_scan_req);
	if (err)
		return err;
	/* leave request id zero for legacy request or if driver does not
	 * support multi-scheduled scan */
	if (want_multi && rdev->wiphy.max_sched_scan_reqs > 1)
		sched_scan_req->reqid = cfg80211_assign_cookie(rdev);
	err = rdev->ops->sched_scan_start(&rdev->wiphy, dev, sched_scan_req);
	if (err) {
		kfree(sched_scan_req);
		return err;
	}
	/* the request is now the driver's */
	sched_scan_req->dev = dev;
	sched_scan_req->wiphy = &rdev->wiphy;
	if (info->attrs[NL80211_ATTR_SOCKET_OWNER])
		sched_scan_req->owner_nlportid = info->snd_portid;
	cfg80211_add_sched_scan_req(rdev, sched_scan_req);
	nl80211_send_sched_scan(sched_scan_req, NL80211_CMD_START_SCHED_SCAN);
	return 0;
}

int nl80211_stop_sched_scan(sk_buff_t *skb, struct genl_info *info)
{
	struct cfg80211_sched_scan_request *req;
	struct cfg80211_registered_device *rdev = info->user_ptr[0];
	u64 cookie;

	(void)skb;
	if (!rdev->wiphy.max_sched_scan_reqs || !rdev->ops->sched_scan_stop)
		return -EOPNOTSUPP;
	if (info->attrs[NL80211_ATTR_COOKIE]) {
		cookie = nla_get_u64(info->attrs[NL80211_ATTR_COOKIE]);
		return __cfg80211_stop_sched_scan(rdev, cookie, false);
	}
	req = list_first_or_null_rcu(&rdev->sched_scan_req_list,
				     struct cfg80211_sched_scan_request, list);
	if (!req || req->reqid ||
	    (req->owner_nlportid && req->owner_nlportid != info->snd_portid))
		return -ENOENT;
	return cfg80211_stop_sched_scan_req(rdev, req, false);
}

/* ===========================================================================
 * Keys
 * ======================================================================== */

struct key_parse {
	struct key_params p;
	int idx;
	int type;
	bool def, defmgmt, defbeacon;
	bool def_uni, def_multi;
};

static int nl80211_parse_key_new(struct genl_info *info, struct nlattr *key,
				 struct key_parse *k)
{
	struct nlattr *tb[NL80211_KEY_MAX + 1];
	int err = nla_parse_nested_deprecated(tb, NL80211_KEY_MAX, key,
					      nl80211_key_policy,
					      info->extack);

	if (err)
		return err;
	k->def = !!tb[NL80211_KEY_DEFAULT];
	k->defmgmt = !!tb[NL80211_KEY_DEFAULT_MGMT];
	k->defbeacon = !!tb[NL80211_KEY_DEFAULT_BEACON];
	if (k->def) {
		k->def_uni = true;
		k->def_multi = true;
	}
	if (k->defmgmt || k->defbeacon)
		k->def_multi = true;
	if (tb[NL80211_KEY_IDX])
		k->idx = nla_get_u8(tb[NL80211_KEY_IDX]);
	if (tb[NL80211_KEY_DATA]) {
		k->p.key = nla_data(tb[NL80211_KEY_DATA]);
		k->p.key_len = nla_len(tb[NL80211_KEY_DATA]);
	}
	if (tb[NL80211_KEY_SEQ]) {
		k->p.seq = nla_data(tb[NL80211_KEY_SEQ]);
		k->p.seq_len = nla_len(tb[NL80211_KEY_SEQ]);
	}
	if (tb[NL80211_KEY_CIPHER])
		k->p.cipher = nla_get_u32(tb[NL80211_KEY_CIPHER]);
	if (tb[NL80211_KEY_TYPE])
		k->type = (int)nla_get_u32(tb[NL80211_KEY_TYPE]);
	if (tb[NL80211_KEY_DEFAULT_TYPES]) {
		struct nlattr *kdt[NUM_NL80211_KEY_DEFAULT_TYPES];

		err = nla_parse_nested_deprecated(kdt,
						  NUM_NL80211_KEY_DEFAULT_TYPES - 1,
						  tb[NL80211_KEY_DEFAULT_TYPES],
						  nl80211_key_default_policy,
						  info->extack);
		if (err)
			return err;
		k->def_uni = kdt[NL80211_KEY_DEFAULT_TYPE_UNICAST];
		k->def_multi = kdt[NL80211_KEY_DEFAULT_TYPE_MULTICAST];
	}
	if (tb[NL80211_KEY_MODE])
		k->p.mode = nla_get_u8(tb[NL80211_KEY_MODE]);
	if (tb[NL80211_KEY_LTF_SEED]) {
		k->p.ltf_keyseed = nla_data(tb[NL80211_KEY_LTF_SEED]);
		k->p.ltf_keyseed_len = nla_len(tb[NL80211_KEY_LTF_SEED]);
	}
	return 0;
}

static int nl80211_parse_key_old(struct genl_info *info, struct key_parse *k)
{
	if (info->attrs[NL80211_ATTR_KEY_DATA]) {
		k->p.key = nla_data(info->attrs[NL80211_ATTR_KEY_DATA]);
		k->p.key_len = nla_len(info->attrs[NL80211_ATTR_KEY_DATA]);
	}
	if (info->attrs[NL80211_ATTR_KEY_SEQ]) {
		k->p.seq = nla_data(info->attrs[NL80211_ATTR_KEY_SEQ]);
		k->p.seq_len = nla_len(info->attrs[NL80211_ATTR_KEY_SEQ]);
	}
	if (info->attrs[NL80211_ATTR_KEY_IDX])
		k->idx = nla_get_u8(info->attrs[NL80211_ATTR_KEY_IDX]);
	if (info->attrs[NL80211_ATTR_KEY_CIPHER])
		k->p.cipher = nla_get_u32(info->attrs[NL80211_ATTR_KEY_CIPHER]);
	k->def = !!info->attrs[NL80211_ATTR_KEY_DEFAULT];
	k->defmgmt = !!info->attrs[NL80211_ATTR_KEY_DEFAULT_MGMT];
	if (k->def) {
		k->def_uni = true;
		k->def_multi = true;
	}
	if (k->defmgmt)
		k->def_multi = true;
	if (info->attrs[NL80211_ATTR_KEY_TYPE])
		k->type = (int)nla_get_u32(info->attrs[NL80211_ATTR_KEY_TYPE]);
	if (info->attrs[NL80211_ATTR_KEY_DEFAULT_TYPES]) {
		struct nlattr *kdt[NUM_NL80211_KEY_DEFAULT_TYPES];
		int err = nla_parse_nested_deprecated(kdt,
						      NUM_NL80211_KEY_DEFAULT_TYPES - 1,
						      info->attrs[NL80211_ATTR_KEY_DEFAULT_TYPES],
						      nl80211_key_default_policy,
						      info->extack);

		if (err)
			return err;
		k->def_uni = kdt[NL80211_KEY_DEFAULT_TYPE_UNICAST];
		k->def_multi = kdt[NL80211_KEY_DEFAULT_TYPE_MULTICAST];
	}
	return 0;
}

static int nl80211_parse_key_attrs(struct genl_info *info, struct key_parse *k)
{
	int err;

	memset(k, 0, sizeof(*k));
	k->idx = -1;
	k->type = -1;
	if (info->attrs[NL80211_ATTR_KEY])
		err = nl80211_parse_key_new(info, info->attrs[NL80211_ATTR_KEY], k);
	else
		err = nl80211_parse_key_old(info, k);
	if (err)
		return err;
	if ((k->def ? 1 : 0) + (k->defmgmt ? 1 : 0) + (k->defbeacon ? 1 : 0) > 1) {
		GENL_SET_ERR_MSG(info, "key with multiple default flags is invalid");
		return -EINVAL;
	}
	if (k->defmgmt || k->defbeacon) {
		if (k->def_uni || !k->def_multi) {
			GENL_SET_ERR_MSG(info, "defmgmt/defbeacon key must be mcast");
			return -EINVAL;
		}
	}
	if (k->idx != -1) {
		if (k->defmgmt) {
			if (k->idx < 4 || k->idx > 5) {
				GENL_SET_ERR_MSG(info, "defmgmt key idx not 4 or 5");
				return -EINVAL;
			}
		} else if (k->defbeacon) {
			if (k->idx < 6 || k->idx > 7) {
				GENL_SET_ERR_MSG(info, "defbeacon key idx not 6 or 7");
				return -EINVAL;
			}
		} else if (k->def) {
			if (k->idx < 0 || k->idx > 3) {
				GENL_SET_ERR_MSG(info, "def key idx not 0-3");
				return -EINVAL;
			}
		} else {
			if (k->idx < 0 || k->idx > 7) {
				GENL_SET_ERR_MSG(info, "key idx not 0-7");
				return -EINVAL;
			}
		}
	}
	return 0;
}

struct cfg80211_cached_keys *nl80211_parse_connkeys(struct cfg80211_registered_device *rdev,
						    struct genl_info *info,
						    bool *no_ht)
{
	struct nlattr *keys = info->attrs[NL80211_ATTR_KEYS];
	struct key_parse parse;
	struct nlattr *key;
	struct cfg80211_cached_keys *result;
	int rem, err, def = 0;
	bool have_key = false;

	nla_for_each_nested(key, keys, rem) {
		have_key = true;
		break;
	}
	if (!have_key)
		return NULL;
	result = kzalloc(sizeof(*result), GFP_KERNEL);
	if (!result)
		return ERR_PTR(-ENOMEM);
	result->def = -1;
	nla_for_each_nested(key, keys, rem) {
		memset(&parse, 0, sizeof(parse));
		parse.idx = -1;
		err = nl80211_parse_key_new(info, key, &parse);
		if (err)
			goto error;
		err = -EINVAL;
		if (!parse.p.key)
			goto error;
		if (parse.idx < 0 || parse.idx > 3) {
			GENL_SET_ERR_MSG(info, "key index out of range [0-3]");
			goto error;
		}
		if (parse.def) {
			if (def) {
				GENL_SET_ERR_MSG(info, "only one key can be default");
				goto error;
			}
			def = 1;
			result->def = parse.idx;
			if (!parse.def_uni || !parse.def_multi)
				goto error;
		} else if (parse.defmgmt) {
			goto error;
		}
		err = cfg80211_validate_key_settings(rdev, &parse.p, parse.idx,
						     false, NULL);
		if (err)
			goto error;
		if (parse.p.cipher != WLAN_CIPHER_SUITE_WEP40 &&
		    parse.p.cipher != WLAN_CIPHER_SUITE_WEP104) {
			GENL_SET_ERR_MSG(info, "connect key must be WEP");
			err = -EINVAL;
			goto error;
		}
		result->params[parse.idx].cipher = parse.p.cipher;
		result->params[parse.idx].key_len = parse.p.key_len;
		result->params[parse.idx].key = result->data[parse.idx];
		memcpy(result->data[parse.idx], parse.p.key, (size_t)parse.p.key_len);
		/* must be WEP key if we got here */
		if (no_ht)
			*no_ht = true;
	}
	if (result->def < 0) {
		err = -EINVAL;
		GENL_SET_ERR_MSG(info, "need a default/TX key");
		goto error;
	}
	return result;
error:
	kfree_sensitive(result);
	return ERR_PTR(err);
}

static int nl80211_key_allowed(struct wireless_dev *wdev)
{
	lockdep_assert_wiphy(wdev->wiphy);
	switch (wdev->iftype) {
	case NL80211_IFTYPE_AP:
	case NL80211_IFTYPE_AP_VLAN:
	case NL80211_IFTYPE_P2P_GO:
	case NL80211_IFTYPE_MESH_POINT:
		break;
	case NL80211_IFTYPE_ADHOC:
		if (wdev->u.ibss.current_bss)
			return 0;
		return -ENOLINK;
	case NL80211_IFTYPE_STATION:
	case NL80211_IFTYPE_P2P_CLIENT:
		if (wdev->connected ||
		    (wiphy_ext_feature_isset(wdev->wiphy,
					     NL80211_EXT_FEATURE_SECURE_LTF)))
			return 0;
		return -ENOLINK;
	case NL80211_IFTYPE_NAN:
		if (wiphy_ext_feature_isset(wdev->wiphy,
					    NL80211_EXT_FEATURE_SECURE_NAN))
			return 0;
		return -EINVAL;
	default:
		return -EINVAL;
	}
	return 0;
}

struct get_key_cookie {
	sk_buff_t *msg;
	int error;
	int idx;
};

static void get_key_callback(void *c, struct key_params *params)
{
	struct nlattr *key;
	struct get_key_cookie *cookie = c;

	if ((params->seq &&
	     nla_put(cookie->msg, NL80211_ATTR_KEY_SEQ, params->seq_len,
		     params->seq)) ||
	    (params->cipher &&
	     nla_put_u32(cookie->msg, NL80211_ATTR_KEY_CIPHER, params->cipher)))
		goto nla_put_failure;
	key = nla_nest_start_noflag(cookie->msg, NL80211_ATTR_KEY);
	if (!key)
		goto nla_put_failure;
	if ((params->seq &&
	     nla_put(cookie->msg, NL80211_KEY_SEQ, params->seq_len, params->seq)) ||
	    (params->cipher &&
	     nla_put_u32(cookie->msg, NL80211_KEY_CIPHER, params->cipher)))
		goto nla_put_failure;
	if (nla_put_u8(cookie->msg, NL80211_KEY_IDX, (u8)cookie->idx))
		goto nla_put_failure;
	nla_nest_end(cookie->msg, key);
	return;
nla_put_failure:
	cookie->error = 1;
}

int nl80211_get_key(sk_buff_t *skb, struct genl_info *info)
{
	struct cfg80211_registered_device *rdev = info->user_ptr[0];
	struct wireless_dev *wdev = info->user_ptr[1];
	struct net_device *dev = wdev->netdev;
	u8 key_idx = 0;
	const u8 *mac_addr = NULL;
	bool pairwise;
	struct get_key_cookie cookie = { .error = 0 };
	void *hdr;
	sk_buff_t *msg;
	bool bigtk_support = false;
	int link_id = nl80211_link_id_or_invalid(info->attrs);
	int err;

	(void)skb;
	if (wiphy_ext_feature_isset(&rdev->wiphy,
				    NL80211_EXT_FEATURE_BEACON_PROTECTION))
		bigtk_support = true;
	if ((wdev->iftype == NL80211_IFTYPE_STATION ||
	     wdev->iftype == NL80211_IFTYPE_P2P_CLIENT) &&
	    wiphy_ext_feature_isset(&rdev->wiphy,
				    NL80211_EXT_FEATURE_BEACON_PROTECTION_CLIENT))
		bigtk_support = true;
	if (info->attrs[NL80211_ATTR_KEY_IDX]) {
		key_idx = nla_get_u8(info->attrs[NL80211_ATTR_KEY_IDX]);
		if (key_idx >= 6 && key_idx <= 7 && !bigtk_support) {
			GENL_SET_ERR_MSG(info, "BIGTK not supported");
			return -EINVAL;
		}
	}
	if (info->attrs[NL80211_ATTR_MAC])
		mac_addr = nla_data(info->attrs[NL80211_ATTR_MAC]);
	pairwise = !!mac_addr;
	if (info->attrs[NL80211_ATTR_KEY_TYPE]) {
		u32 kt = nla_get_u32(info->attrs[NL80211_ATTR_KEY_TYPE]);

		if (kt != NL80211_KEYTYPE_GROUP && kt != NL80211_KEYTYPE_PAIRWISE)
			return -EINVAL;
		pairwise = kt == NL80211_KEYTYPE_PAIRWISE;
	}
	if (!rdev->ops->get_key)
		return -EOPNOTSUPP;
	if (!pairwise && mac_addr && !(rdev->wiphy.flags & WIPHY_FLAG_IBSS_RSN))
		return -ENOENT;
	msg = nlmsg_new(NLMSG_DEFAULT_SIZE, GFP_KERNEL);
	if (!msg)
		return -ENOMEM;
	hdr = nl80211hdr_put(msg, info->snd_portid, info->snd_seq, 0,
			     NL80211_CMD_NEW_KEY);
	if (!hdr)
		goto nla_put_failure;
	cookie.msg = msg;
	cookie.idx = key_idx;
	if ((dev && nla_put_u32(msg, NL80211_ATTR_IFINDEX, (u32)dev->ifindex)) ||
	    nla_put_u8(msg, NL80211_ATTR_KEY_IDX, key_idx))
		goto nla_put_failure;
	if (mac_addr && nla_put(msg, NL80211_ATTR_MAC, ETH_ALEN, mac_addr))
		goto nla_put_failure;
	err = rdev->ops->get_key(&rdev->wiphy, wdev, link_id, key_idx, pairwise,
				 mac_addr, &cookie, get_key_callback);
	if (err)
		goto free_msg;
	if (cookie.error)
		goto nla_put_failure;
	genlmsg_end(msg, hdr);
	return genlmsg_reply(msg, info);
nla_put_failure:
	err = -ENOBUFS;
free_msg:
	nlmsg_free(msg);
	return err;
}

int nl80211_set_key(sk_buff_t *skb, struct genl_info *info)
{
	struct cfg80211_registered_device *rdev = info->user_ptr[0];
	struct key_parse key;
	int err;
	struct net_device *dev = info->user_ptr[1];
	struct wireless_dev *wdev = dev->ieee80211_ptr;
	int link_id = nl80211_link_id_or_invalid(info->attrs);

	(void)skb;
	err = nl80211_parse_key_attrs(info, &key);
	if (err)
		return err;
	if (key.idx < 0)
		return -EINVAL;
	/* only support setting default key and Extended Key ID action
	 * NL80211_KEY_SET_TX */
	if (!key.def && !key.defmgmt && !key.defbeacon &&
	    !(key.p.mode == NL80211_KEY_SET_TX))
		return -EINVAL;
	if (key.def) {
		if (!rdev->ops->set_default_key)
			return -EOPNOTSUPP;
		err = nl80211_key_allowed(wdev);
		if (err)
			return err;
		err = rdev->ops->set_default_key(&rdev->wiphy, dev, link_id,
						 (u8)key.idx, key.def_uni,
						 key.def_multi);
		return err;
	}
	if (key.defmgmt) {
		if (key.def_uni || !key.def_multi)
			return -EINVAL;
		if (!rdev->ops->set_default_mgmt_key)
			return -EOPNOTSUPP;
		err = nl80211_key_allowed(wdev);
		if (err)
			return err;
		return rdev->ops->set_default_mgmt_key(&rdev->wiphy, wdev, link_id,
						       (u8)key.idx);
	}
	if (key.defbeacon) {
		if (key.def_uni || !key.def_multi)
			return -EINVAL;
		if (!rdev->ops->set_default_beacon_key)
			return -EOPNOTSUPP;
		err = nl80211_key_allowed(wdev);
		if (err)
			return err;
		return rdev->ops->set_default_beacon_key(&rdev->wiphy, wdev,
							 link_id, (u8)key.idx);
	}
	if (key.p.mode == NL80211_KEY_SET_TX &&
	    wiphy_ext_feature_isset(&rdev->wiphy, NL80211_EXT_FEATURE_EXT_KEY_ID)) {
		u8 *mac_addr = NULL;

		if (info->attrs[NL80211_ATTR_MAC])
			mac_addr = nla_data(info->attrs[NL80211_ATTR_MAC]);
		if (!mac_addr || key.idx < 0 || key.idx > 1)
			return -EINVAL;
		return rdev->ops->add_key(&rdev->wiphy, wdev, link_id, (u8)key.idx,
					  NL80211_KEYTYPE_PAIRWISE, mac_addr,
					  &key.p);
	}
	return -EINVAL;
}

int nl80211_new_key(sk_buff_t *skb, struct genl_info *info)
{
	struct cfg80211_registered_device *rdev = info->user_ptr[0];
	int err;
	struct wireless_dev *wdev = info->user_ptr[1];
	struct key_parse key;
	const u8 *mac_addr = NULL;
	int link_id = nl80211_link_id_or_invalid(info->attrs);

	(void)skb;
	err = nl80211_parse_key_attrs(info, &key);
	if (err)
		return err;
	if (!key.p.key) {
		GENL_SET_ERR_MSG(info, "no key");
		return -EINVAL;
	}
	if (info->attrs[NL80211_ATTR_MAC])
		mac_addr = nla_data(info->attrs[NL80211_ATTR_MAC]);
	if (key.type == -1) {
		if (mac_addr)
			key.type = NL80211_KEYTYPE_PAIRWISE;
		else
			key.type = NL80211_KEYTYPE_GROUP;
	}
	/* for now */
	if (key.type != NL80211_KEYTYPE_PAIRWISE &&
	    key.type != NL80211_KEYTYPE_GROUP) {
		GENL_SET_ERR_MSG(info, "key type not pairwise or group");
		return -EINVAL;
	}
	if (key.type == NL80211_KEYTYPE_GROUP &&
	    info->attrs[NL80211_ATTR_VLAN_ID])
		key.p.vlan_id = nla_get_u16(info->attrs[NL80211_ATTR_VLAN_ID]);
	if (!rdev->ops->add_key)
		return -EOPNOTSUPP;
	if (cfg80211_validate_key_settings(rdev, &key.p, key.idx,
					   key.type == NL80211_KEYTYPE_PAIRWISE,
					   mac_addr)) {
		GENL_SET_ERR_MSG(info, "key setting validation failed");
		return -EINVAL;
	}
	err = nl80211_key_allowed(wdev);
	if (err) {
		GENL_SET_ERR_MSG(info, "key not allowed");
		return err;
	}
	err = rdev->ops->add_key(&rdev->wiphy, wdev, link_id, (u8)key.idx,
				 key.type == NL80211_KEYTYPE_PAIRWISE, mac_addr,
				 &key.p);
	if (err)
		GENL_SET_ERR_MSG(info, "key addition failed");
	return err;
}

int nl80211_del_key(sk_buff_t *skb, struct genl_info *info)
{
	struct cfg80211_registered_device *rdev = info->user_ptr[0];
	int err;
	struct wireless_dev *wdev = info->user_ptr[1];
	u8 *mac_addr = NULL;
	struct key_parse key;
	int link_id = nl80211_link_id_or_invalid(info->attrs);

	(void)skb;
	err = nl80211_parse_key_attrs(info, &key);
	if (err)
		return err;
	if (info->attrs[NL80211_ATTR_MAC])
		mac_addr = nla_data(info->attrs[NL80211_ATTR_MAC]);
	if (key.type == -1) {
		if (mac_addr)
			key.type = NL80211_KEYTYPE_PAIRWISE;
		else
			key.type = NL80211_KEYTYPE_GROUP;
	}
	/* for now */
	if (key.type != NL80211_KEYTYPE_PAIRWISE &&
	    key.type != NL80211_KEYTYPE_GROUP)
		return -EINVAL;
	if (key.idx < 0 || key.idx > 7)
		return -EINVAL;
	if (!rdev->ops->del_key)
		return -EOPNOTSUPP;
	err = nl80211_key_allowed(wdev);
	if (key.type == NL80211_KEYTYPE_GROUP && mac_addr &&
	    !(rdev->wiphy.flags & WIPHY_FLAG_IBSS_RSN))
		err = -ENOENT;
	if (!err)
		err = rdev->ops->del_key(&rdev->wiphy, wdev, link_id, (u8)key.idx,
					 key.type == NL80211_KEYTYPE_PAIRWISE,
					 mac_addr);
	return err;
}

/* ===========================================================================
 * Crypto settings, authentication, association, connection
 * ======================================================================== */

bool nl80211_valid_auth_type(struct cfg80211_registered_device *rdev,
			     enum nl80211_auth_type auth_type,
			     enum nl80211_commands cmd)
{
	if (auth_type > NL80211_AUTHTYPE_MAX)
		return false;
	switch (cmd) {
	case NL80211_CMD_AUTHENTICATE:
		if (!(rdev->wiphy.features & NL80211_FEATURE_SAE) &&
		    auth_type == NL80211_AUTHTYPE_SAE)
			return false;
		if (!wiphy_ext_feature_isset(&rdev->wiphy,
					     NL80211_EXT_FEATURE_FILS_STA) &&
		    (auth_type == NL80211_AUTHTYPE_FILS_SK ||
		     auth_type == NL80211_AUTHTYPE_FILS_SK_PFS ||
		     auth_type == NL80211_AUTHTYPE_FILS_PK))
			return false;
		return true;
	case NL80211_CMD_CONNECT:
		if (!(rdev->wiphy.features & NL80211_FEATURE_SAE) &&
		    !wiphy_ext_feature_isset(&rdev->wiphy,
					     NL80211_EXT_FEATURE_SAE_OFFLOAD) &&
		    auth_type == NL80211_AUTHTYPE_SAE)
			return false;
		/* FILS with SK PFS or PK not supported yet */
		if (auth_type == NL80211_AUTHTYPE_FILS_SK_PFS ||
		    auth_type == NL80211_AUTHTYPE_FILS_PK)
			return false;
		if (!wiphy_ext_feature_isset(&rdev->wiphy,
					     NL80211_EXT_FEATURE_FILS_SK_OFFLOAD) &&
		    auth_type == NL80211_AUTHTYPE_FILS_SK)
			return false;
		return true;
	case NL80211_CMD_START_AP:
		if (!wiphy_ext_feature_isset(&rdev->wiphy,
					     NL80211_EXT_FEATURE_SAE_OFFLOAD_AP) &&
		    auth_type == NL80211_AUTHTYPE_SAE)
			return false;
		/* FILS not supported yet */
		if (auth_type == NL80211_AUTHTYPE_FILS_SK ||
		    auth_type == NL80211_AUTHTYPE_FILS_SK_PFS ||
		    auth_type == NL80211_AUTHTYPE_FILS_PK)
			return false;
		return true;
	default:
		return false;
	}
}

static bool nl80211_cipher_supported(struct cfg80211_registered_device *rdev,
				     u32 cipher)
{
	for (int i = 0; i < rdev->wiphy.n_cipher_suites; i++)
		if (cipher == rdev->wiphy.cipher_suites[i])
			return true;
	return false;
}

int nl80211_crypto_settings(struct cfg80211_registered_device *rdev,
			    struct genl_info *info,
			    struct cfg80211_crypto_settings *settings,
			    int cipher_limit)
{
	memset(settings, 0, sizeof(*settings));
	settings->control_port = info->attrs[NL80211_ATTR_CONTROL_PORT];
	if (info->attrs[NL80211_ATTR_CONTROL_PORT_ETHERTYPE]) {
		u16 proto = nla_get_u16(info->attrs[NL80211_ATTR_CONTROL_PORT_ETHERTYPE]);

		settings->control_port_ethertype = cpu_to_be16(proto);
		if (!(rdev->wiphy.flags & WIPHY_FLAG_CONTROL_PORT_PROTOCOL) &&
		    proto != ETH_P_PAE)
			return -EINVAL;
		if (info->attrs[NL80211_ATTR_CONTROL_PORT_NO_ENCRYPT])
			settings->control_port_no_encrypt = true;
	} else {
		settings->control_port_ethertype = cpu_to_be16(ETH_P_PAE);
	}
	if (info->attrs[NL80211_ATTR_CONTROL_PORT_OVER_NL80211]) {
		int r = 0;

		if (!wiphy_ext_feature_isset(&rdev->wiphy,
					     NL80211_EXT_FEATURE_CONTROL_PORT_OVER_NL80211))
			r = -EINVAL;
		if (r)
			return r;
		settings->control_port_over_nl80211 = true;
		if (info->attrs[NL80211_ATTR_CONTROL_PORT_NO_PREAUTH])
			settings->control_port_no_preauth = true;
	}
	if (info->attrs[NL80211_ATTR_CIPHER_SUITES_PAIRWISE]) {
		void *data;
		int len, i;

		data = nla_data(info->attrs[NL80211_ATTR_CIPHER_SUITES_PAIRWISE]);
		len = nla_len(info->attrs[NL80211_ATTR_CIPHER_SUITES_PAIRWISE]);
		settings->n_ciphers_pairwise = len / (int)sizeof(u32);
		if (len % sizeof(u32))
			return -EINVAL;
		if (settings->n_ciphers_pairwise > cipher_limit)
			return -EINVAL;
		memcpy(settings->ciphers_pairwise, data, (size_t)len);
		for (i = 0; i < settings->n_ciphers_pairwise; i++)
			if (!nl80211_cipher_supported(rdev,
						      settings->ciphers_pairwise[i]))
				return -EINVAL;
	}
	if (info->attrs[NL80211_ATTR_CIPHER_SUITE_GROUP]) {
		settings->cipher_group =
			nla_get_u32(info->attrs[NL80211_ATTR_CIPHER_SUITE_GROUP]);
		if (!nl80211_cipher_supported(rdev, settings->cipher_group))
			return -EINVAL;
	}
	if (info->attrs[NL80211_ATTR_WPA_VERSIONS]) {
		settings->wpa_versions =
			nla_get_u32(info->attrs[NL80211_ATTR_WPA_VERSIONS]);
		if (settings->wpa_versions &
		    ~(NL80211_WPA_VERSION_1 | NL80211_WPA_VERSION_2 |
		      NL80211_WPA_VERSION_3))
			return -EINVAL;
	}
	if (info->attrs[NL80211_ATTR_AKM_SUITES]) {
		void *data;
		int len;

		data = nla_data(info->attrs[NL80211_ATTR_AKM_SUITES]);
		len = nla_len(info->attrs[NL80211_ATTR_AKM_SUITES]);
		if (len % sizeof(u32))
			return -EINVAL;
		settings->n_akm_suites = len / (int)sizeof(u32);
		if (settings->n_akm_suites >
		    (rdev->wiphy.max_num_akm_suites ?: NL80211_MAX_NR_AKM_SUITES) ||
		    settings->n_akm_suites > CFG80211_MAX_NUM_AKM_SUITES)
			return -EINVAL;
		memcpy(settings->akm_suites, data, (size_t)len);
	}
	if (info->attrs[NL80211_ATTR_PMK]) {
		if (nla_len(info->attrs[NL80211_ATTR_PMK]) != WLAN_PMK_LEN)
			return -EINVAL;
		if (!wiphy_ext_feature_isset(&rdev->wiphy,
					     NL80211_EXT_FEATURE_4WAY_HANDSHAKE_STA_PSK) &&
		    !wiphy_ext_feature_isset(&rdev->wiphy,
					     NL80211_EXT_FEATURE_4WAY_HANDSHAKE_AP_PSK))
			return -EINVAL;
		settings->psk = nla_data(info->attrs[NL80211_ATTR_PMK]);
	}
	if (info->attrs[NL80211_ATTR_SAE_PASSWORD]) {
		if (!wiphy_ext_feature_isset(&rdev->wiphy,
					     NL80211_EXT_FEATURE_SAE_OFFLOAD) &&
		    !wiphy_ext_feature_isset(&rdev->wiphy,
					     NL80211_EXT_FEATURE_SAE_OFFLOAD_AP))
			return -EINVAL;
		settings->sae_pwd = nla_data(info->attrs[NL80211_ATTR_SAE_PASSWORD]);
		settings->sae_pwd_len = (u8)nla_len(info->attrs[NL80211_ATTR_SAE_PASSWORD]);
	}
	if (info->attrs[NL80211_ATTR_SAE_PWE])
		settings->sae_pwe = nla_get_u8(info->attrs[NL80211_ATTR_SAE_PWE]);
	else
		settings->sae_pwe = NL80211_SAE_PWE_UNSPECIFIED;
	return 0;
}

static struct cfg80211_bss *nl80211_assoc_bss(struct cfg80211_registered_device *rdev,
					      const u8 *ssid, int ssid_len,
					      struct nlattr **attrs,
					      int assoc_link_id, int link_id)
{
	struct ieee80211_channel *chan;
	struct cfg80211_bss *bss;
	const u8 *bssid;
	u32 freq, use_for = 0;

	if (!attrs[NL80211_ATTR_MAC] || !attrs[NL80211_ATTR_WIPHY_FREQ])
		return ERR_PTR(-EINVAL);
	bssid = nla_data(attrs[NL80211_ATTR_MAC]);
	freq = MHZ_TO_KHZ(nla_get_u32(attrs[NL80211_ATTR_WIPHY_FREQ]));
	if (attrs[NL80211_ATTR_WIPHY_FREQ_OFFSET])
		freq += nla_get_u32(attrs[NL80211_ATTR_WIPHY_FREQ_OFFSET]);
	chan = nl80211_get_valid_chan(&rdev->wiphy, freq);
	if (!chan)
		return ERR_PTR(-EINVAL);
	if (assoc_link_id >= 0)
		use_for = NL80211_BSS_USE_FOR_MLD_LINK;
	if (assoc_link_id == link_id)
		use_for |= NL80211_BSS_USE_FOR_NORMAL;
	bss = __cfg80211_get_bss(&rdev->wiphy, chan, bssid, ssid, (size_t)ssid_len,
				 IEEE80211_BSS_TYPE_ESS, IEEE80211_PRIVACY_ANY,
				 use_for, NULL);
	if (!bss)
		return ERR_PTR(-ENOENT);
	return bss;
}

int nl80211_authenticate(sk_buff_t *skb, struct genl_info *info)
{
	struct cfg80211_registered_device *rdev = info->user_ptr[0];
	struct net_device *dev = info->user_ptr[1];
	struct ieee80211_channel *chan;
	const u8 *bssid, *ssid;
	int err, ssid_len;
	enum nl80211_auth_type auth_type;
	struct key_parse key;
	bool local_state_change;
	struct cfg80211_auth_request req = {};
	u32 freq;

	(void)skb;
	if (!info->attrs[NL80211_ATTR_MAC])
		return -EINVAL;
	if (!info->attrs[NL80211_ATTR_AUTH_TYPE])
		return -EINVAL;
	if (!info->attrs[NL80211_ATTR_SSID])
		return -EINVAL;
	if (!info->attrs[NL80211_ATTR_WIPHY_FREQ])
		return -EINVAL;
	err = nl80211_parse_key_attrs(info, &key);
	if (err)
		return err;
	if (key.idx >= 0) {
		if (key.type != -1 && key.type != NL80211_KEYTYPE_GROUP)
			return -EINVAL;
		if (!key.p.key || !key.p.key_len)
			return -EINVAL;
		if ((key.p.cipher != WLAN_CIPHER_SUITE_WEP40 ||
		     key.p.key_len != WLAN_KEY_LEN_WEP40) &&
		    (key.p.cipher != WLAN_CIPHER_SUITE_WEP104 ||
		     key.p.key_len != WLAN_KEY_LEN_WEP104))
			return -EINVAL;
		if (key.idx > 3)
			return -EINVAL;
	} else {
		key.p.key_len = 0;
		key.p.key = NULL;
	}
	if (key.idx >= 0) {
		int i;
		bool ok = false;

		for (i = 0; i < rdev->wiphy.n_cipher_suites; i++) {
			if (key.p.cipher == rdev->wiphy.cipher_suites[i]) {
				ok = true;
				break;
			}
		}
		if (!ok)
			return -EINVAL;
	}
	if (!rdev->ops->auth)
		return -EOPNOTSUPP;
	if (dev->ieee80211_ptr->iftype != NL80211_IFTYPE_STATION &&
	    dev->ieee80211_ptr->iftype != NL80211_IFTYPE_P2P_CLIENT)
		return -EOPNOTSUPP;
	bssid = nla_data(info->attrs[NL80211_ATTR_MAC]);
	freq = MHZ_TO_KHZ(nla_get_u32(info->attrs[NL80211_ATTR_WIPHY_FREQ]));
	if (info->attrs[NL80211_ATTR_WIPHY_FREQ_OFFSET])
		freq += nla_get_u32(info->attrs[NL80211_ATTR_WIPHY_FREQ_OFFSET]);
	chan = nl80211_get_valid_chan(&rdev->wiphy, freq);
	if (!chan)
		return -EINVAL;
	ssid = nla_data(info->attrs[NL80211_ATTR_SSID]);
	ssid_len = nla_len(info->attrs[NL80211_ATTR_SSID]);
	if (info->attrs[NL80211_ATTR_IE]) {
		if (!nl80211_valid_ies(info->attrs[NL80211_ATTR_IE]))
			return -EINVAL;
		req.ie = nla_data(info->attrs[NL80211_ATTR_IE]);
		req.ie_len = nla_len(info->attrs[NL80211_ATTR_IE]);
	}
	if (info->attrs[NL80211_ATTR_SUPPORTED_SELECTORS]) {
		req.supported_selectors =
			nla_data(info->attrs[NL80211_ATTR_SUPPORTED_SELECTORS]);
		req.supported_selectors_len =
			(u8)nla_len(info->attrs[NL80211_ATTR_SUPPORTED_SELECTORS]);
	}
	auth_type = nla_get_u32(info->attrs[NL80211_ATTR_AUTH_TYPE]);
	if (!nl80211_valid_auth_type(rdev, auth_type, NL80211_CMD_AUTHENTICATE))
		return -EINVAL;
	if ((auth_type == NL80211_AUTHTYPE_SAE ||
	     auth_type == NL80211_AUTHTYPE_FILS_SK ||
	     auth_type == NL80211_AUTHTYPE_FILS_SK_PFS ||
	     auth_type == NL80211_AUTHTYPE_FILS_PK) &&
	    !info->attrs[NL80211_ATTR_AUTH_DATA])
		return -EINVAL;
	if (info->attrs[NL80211_ATTR_AUTH_DATA]) {
		if (auth_type != NL80211_AUTHTYPE_SAE &&
		    auth_type != NL80211_AUTHTYPE_FILS_SK &&
		    auth_type != NL80211_AUTHTYPE_FILS_SK_PFS &&
		    auth_type != NL80211_AUTHTYPE_FILS_PK)
			return -EINVAL;
		req.auth_data = nla_data(info->attrs[NL80211_ATTR_AUTH_DATA]);
		req.auth_data_len = nla_len(info->attrs[NL80211_ATTR_AUTH_DATA]);
	}
	local_state_change = !!info->attrs[NL80211_ATTR_LOCAL_STATE_CHANGE];
	/* only the frame of an authenticated exchange may be local */
	if (local_state_change)
		return 0;
	req.auth_type = auth_type;
	req.key = key.p.key;
	req.key_len = (u8)key.p.key_len;
	req.key_idx = (s8)key.idx;
	req.link_id = (s8)nl80211_link_id_or_invalid(info->attrs);
	if (req.link_id >= 0) {
		if (!info->attrs[NL80211_ATTR_MLD_ADDR])
			return -EINVAL;
		req.ap_mld_addr = nla_data(info->attrs[NL80211_ATTR_MLD_ADDR]);
		if (!is_valid_ether_addr(req.ap_mld_addr))
			return -EINVAL;
	}
	req.bss = __cfg80211_get_bss(&rdev->wiphy, chan, bssid, ssid,
				     (size_t)ssid_len, IEEE80211_BSS_TYPE_ESS,
				     IEEE80211_PRIVACY_ANY,
				     req.link_id >= 0 ? NL80211_BSS_USE_FOR_MLD_LINK :
							NL80211_BSS_USE_FOR_NORMAL,
				     NULL);
	if (!req.bss)
		return -ENOENT;
	err = cfg80211_mlme_auth(rdev, dev, &req);
	cfg80211_put_bss(&rdev->wiphy, req.bss);
	return err;
}

static int validate_pae_over_nl80211(struct cfg80211_registered_device *rdev,
				     struct genl_info *info)
{
	if (!info->attrs[NL80211_ATTR_SOCKET_OWNER]) {
		GENL_SET_ERR_MSG(info, "SOCKET_OWNER not set");
		return -EINVAL;
	}
	if (!rdev->ops->tx_control_port ||
	    !wiphy_ext_feature_isset(&rdev->wiphy,
				     NL80211_EXT_FEATURE_CONTROL_PORT_OVER_NL80211))
		return -EOPNOTSUPP;
	return 0;
}

int nl80211_associate(sk_buff_t *skb, struct genl_info *info)
{
	struct cfg80211_registered_device *rdev = info->user_ptr[0];
	struct net_device *dev = info->user_ptr[1];
	struct wireless_dev *wdev = dev->ieee80211_ptr;
	struct cfg80211_assoc_request req = {};
	const u8 *ap_addr, *ssid;
	int err, ssid_len;

	(void)skb;
	if (dev->ieee80211_ptr->conn_owner_nlportid &&
	    dev->ieee80211_ptr->conn_owner_nlportid != info->snd_portid)
		return -EPERM;
	if (!info->attrs[NL80211_ATTR_SSID])
		return -EINVAL;
	if (!rdev->ops->assoc)
		return -EOPNOTSUPP;
	if (dev->ieee80211_ptr->iftype != NL80211_IFTYPE_STATION &&
	    dev->ieee80211_ptr->iftype != NL80211_IFTYPE_P2P_CLIENT)
		return -EOPNOTSUPP;
	ssid = nla_data(info->attrs[NL80211_ATTR_SSID]);
	ssid_len = nla_len(info->attrs[NL80211_ATTR_SSID]);
	if (info->attrs[NL80211_ATTR_IE]) {
		if (!nl80211_valid_ies(info->attrs[NL80211_ATTR_IE]))
			return -EINVAL;
		req.ie = nla_data(info->attrs[NL80211_ATTR_IE]);
		req.ie_len = nla_len(info->attrs[NL80211_ATTR_IE]);
	}
	if (info->attrs[NL80211_ATTR_USE_MFP]) {
		enum nl80211_mfp mfp = nla_get_u32(info->attrs[NL80211_ATTR_USE_MFP]);

		if (mfp == NL80211_MFP_REQUIRED)
			req.use_mfp = true;
		else if (mfp != NL80211_MFP_NO)
			return -EINVAL;
	}
	if (info->attrs[NL80211_ATTR_PREV_BSSID])
		req.prev_bssid = nla_data(info->attrs[NL80211_ATTR_PREV_BSSID]);
	if (info->attrs[NL80211_ATTR_SUPPORTED_SELECTORS]) {
		req.supported_selectors =
			nla_data(info->attrs[NL80211_ATTR_SUPPORTED_SELECTORS]);
		req.supported_selectors_len =
			(u8)nla_len(info->attrs[NL80211_ATTR_SUPPORTED_SELECTORS]);
	}
	if (nla_get_flag(info->attrs[NL80211_ATTR_DISABLE_HT]))
		req.flags |= ASSOC_REQ_DISABLE_HT;
	if (info->attrs[NL80211_ATTR_HT_CAPABILITY_MASK])
		memcpy(&req.ht_capa_mask,
		       nla_data(info->attrs[NL80211_ATTR_HT_CAPABILITY_MASK]),
		       sizeof(req.ht_capa_mask));
	if (info->attrs[NL80211_ATTR_HT_CAPABILITY]) {
		if (!info->attrs[NL80211_ATTR_HT_CAPABILITY_MASK])
			return -EINVAL;
		memcpy(&req.ht_capa,
		       nla_data(info->attrs[NL80211_ATTR_HT_CAPABILITY]),
		       sizeof(req.ht_capa));
	}
	if (nla_get_flag(info->attrs[NL80211_ATTR_DISABLE_VHT]))
		req.flags |= ASSOC_REQ_DISABLE_VHT;
	if (nla_get_flag(info->attrs[NL80211_ATTR_DISABLE_HE]))
		req.flags |= ASSOC_REQ_DISABLE_HE;
	if (nla_get_flag(info->attrs[NL80211_ATTR_DISABLE_EHT]))
		req.flags |= ASSOC_REQ_DISABLE_EHT;
	if (info->attrs[NL80211_ATTR_VHT_CAPABILITY_MASK])
		memcpy(&req.vht_capa_mask,
		       nla_data(info->attrs[NL80211_ATTR_VHT_CAPABILITY_MASK]),
		       sizeof(req.vht_capa_mask));
	if (info->attrs[NL80211_ATTR_VHT_CAPABILITY]) {
		if (!info->attrs[NL80211_ATTR_VHT_CAPABILITY_MASK])
			return -EINVAL;
		memcpy(&req.vht_capa,
		       nla_data(info->attrs[NL80211_ATTR_VHT_CAPABILITY]),
		       sizeof(req.vht_capa));
	}
	if (nla_get_flag(info->attrs[NL80211_ATTR_USE_RRM])) {
		if (!((rdev->wiphy.features &
		       NL80211_FEATURE_DS_PARAM_SET_IE_IN_PROBES) &&
		      (rdev->wiphy.features & NL80211_FEATURE_QUIET)) &&
		    !wiphy_ext_feature_isset(&rdev->wiphy,
					     NL80211_EXT_FEATURE_RRM))
			return -EINVAL;
		req.flags |= ASSOC_REQ_USE_RRM;
	}
	if (info->attrs[NL80211_ATTR_FILS_KEK]) {
		req.fils_kek = nla_data(info->attrs[NL80211_ATTR_FILS_KEK]);
		req.fils_kek_len = nla_len(info->attrs[NL80211_ATTR_FILS_KEK]);
		if (!info->attrs[NL80211_ATTR_FILS_NONCES])
			return -EINVAL;
		req.fils_nonces = nla_data(info->attrs[NL80211_ATTR_FILS_NONCES]);
	}
	if (nla_get_flag(info->attrs[NL80211_ATTR_ASSOC_SPP_AMSDU])) {
		if (!wiphy_ext_feature_isset(&rdev->wiphy,
					     NL80211_EXT_FEATURE_SPP_AMSDU_SUPPORT))
			return -EINVAL;
		req.flags |= ASSOC_REQ_SPP_AMSDU;
	}
	req.link_id = (s8)nl80211_link_id_or_invalid(info->attrs);
	if (info->attrs[NL80211_ATTR_MLO_LINKS]) {
		/* multi-link association: not offered by this core yet */
		GENL_SET_ERR_MSG(info, "multi-link association is not supported");
		return -EOPNOTSUPP;
	}
	if (req.link_id >= 0)
		return -EINVAL;
	req.bss = nl80211_assoc_bss(rdev, ssid, ssid_len, info->attrs, -1, -1);
	if (IS_ERR(req.bss))
		return (int)PTR_ERR(req.bss);
	ap_addr = req.bss->bssid;
	err = nl80211_crypto_settings(rdev, info, &req.crypto, 1);
	if (!err && req.crypto.control_port_over_nl80211)
		err = validate_pae_over_nl80211(rdev, info);
	if (!err) {
		err = cfg80211_mlme_assoc(rdev, dev, &req, info->extack);
		if (!err && info->attrs[NL80211_ATTR_SOCKET_OWNER]) {
			wdev->conn_owner_nlportid = info->snd_portid;
			memcpy(wdev->disconnect_bssid, ap_addr, ETH_ALEN);
		}
	}
	cfg80211_put_bss(&rdev->wiphy, req.bss);
	return err;
}

int nl80211_deauthenticate(sk_buff_t *skb, struct genl_info *info)
{
	struct cfg80211_registered_device *rdev = info->user_ptr[0];
	struct net_device *dev = info->user_ptr[1];
	const u8 *ie = NULL, *bssid;
	int ie_len = 0;
	u16 reason_code;
	bool local_state_change;

	(void)skb;
	if (dev->ieee80211_ptr->conn_owner_nlportid &&
	    dev->ieee80211_ptr->conn_owner_nlportid != info->snd_portid)
		return -EPERM;
	if (!info->attrs[NL80211_ATTR_MAC])
		return -EINVAL;
	if (!info->attrs[NL80211_ATTR_REASON_CODE])
		return -EINVAL;
	if (!rdev->ops->deauth)
		return -EOPNOTSUPP;
	if (dev->ieee80211_ptr->iftype != NL80211_IFTYPE_STATION &&
	    dev->ieee80211_ptr->iftype != NL80211_IFTYPE_P2P_CLIENT)
		return -EOPNOTSUPP;
	bssid = nla_data(info->attrs[NL80211_ATTR_MAC]);
	reason_code = nla_get_u16(info->attrs[NL80211_ATTR_REASON_CODE]);
	if (reason_code == 0) {
		/* Reason Code 0 is reserved */
		return -EINVAL;
	}
	if (info->attrs[NL80211_ATTR_IE]) {
		if (!nl80211_valid_ies(info->attrs[NL80211_ATTR_IE]))
			return -EINVAL;
		ie = nla_data(info->attrs[NL80211_ATTR_IE]);
		ie_len = nla_len(info->attrs[NL80211_ATTR_IE]);
	}
	local_state_change = !!info->attrs[NL80211_ATTR_LOCAL_STATE_CHANGE];
	return cfg80211_mlme_deauth(rdev, dev, bssid, ie, ie_len, reason_code,
				    local_state_change);
}

int nl80211_disassociate(sk_buff_t *skb, struct genl_info *info)
{
	struct cfg80211_registered_device *rdev = info->user_ptr[0];
	struct net_device *dev = info->user_ptr[1];
	const u8 *ie = NULL, *bssid;
	int ie_len = 0;
	u16 reason_code;
	bool local_state_change;

	(void)skb;
	if (dev->ieee80211_ptr->conn_owner_nlportid &&
	    dev->ieee80211_ptr->conn_owner_nlportid != info->snd_portid)
		return -EPERM;
	if (!info->attrs[NL80211_ATTR_MAC])
		return -EINVAL;
	if (!info->attrs[NL80211_ATTR_REASON_CODE])
		return -EINVAL;
	if (!rdev->ops->disassoc)
		return -EOPNOTSUPP;
	if (dev->ieee80211_ptr->iftype != NL80211_IFTYPE_STATION &&
	    dev->ieee80211_ptr->iftype != NL80211_IFTYPE_P2P_CLIENT)
		return -EOPNOTSUPP;
	bssid = nla_data(info->attrs[NL80211_ATTR_MAC]);
	reason_code = nla_get_u16(info->attrs[NL80211_ATTR_REASON_CODE]);
	if (reason_code == 0)
		return -EINVAL; /* reserved */
	if (info->attrs[NL80211_ATTR_IE]) {
		if (!nl80211_valid_ies(info->attrs[NL80211_ATTR_IE]))
			return -EINVAL;
		ie = nla_data(info->attrs[NL80211_ATTR_IE]);
		ie_len = nla_len(info->attrs[NL80211_ATTR_IE]);
	}
	local_state_change = !!info->attrs[NL80211_ATTR_LOCAL_STATE_CHANGE];
	return cfg80211_mlme_disassoc(rdev, dev, bssid, ie, ie_len, reason_code,
				      local_state_change);
}

int nl80211_connect(sk_buff_t *skb, struct genl_info *info)
{
	struct cfg80211_registered_device *rdev = info->user_ptr[0];
	struct net_device *dev = info->user_ptr[1];
	struct wireless_dev *wdev = dev->ieee80211_ptr;
	struct cfg80211_connect_params connect;
	struct wiphy *wiphy;
	struct cfg80211_cached_keys *connkeys = NULL;
	u32 freq = 0;
	int err;

	(void)skb;
	memset(&connect, 0, sizeof(connect));
	if (!info->attrs[NL80211_ATTR_SSID] ||
	    !nla_len(info->attrs[NL80211_ATTR_SSID]))
		return -EINVAL;
	if (info->attrs[NL80211_ATTR_AUTH_TYPE]) {
		connect.auth_type = nla_get_u32(info->attrs[NL80211_ATTR_AUTH_TYPE]);
		if (!nl80211_valid_auth_type(rdev, connect.auth_type,
					     NL80211_CMD_CONNECT))
			return -EINVAL;
	} else {
		connect.auth_type = NL80211_AUTHTYPE_AUTOMATIC;
	}
	connect.privacy = info->attrs[NL80211_ATTR_PRIVACY];
	if (info->attrs[NL80211_ATTR_WANT_1X_4WAY_HS] &&
	    !wiphy_ext_feature_isset(&rdev->wiphy,
				     NL80211_EXT_FEATURE_4WAY_HANDSHAKE_STA_1X))
		return -EINVAL;
	connect.want_1x = info->attrs[NL80211_ATTR_WANT_1X_4WAY_HS];
	err = nl80211_crypto_settings(rdev, info, &connect.crypto,
				      NL80211_MAX_NR_CIPHER_SUITES);
	if (err)
		return err;
	if (dev->ieee80211_ptr->iftype != NL80211_IFTYPE_STATION &&
	    dev->ieee80211_ptr->iftype != NL80211_IFTYPE_P2P_CLIENT)
		return -EOPNOTSUPP;
	wiphy = &rdev->wiphy;
	connect.bg_scan_period = -1;
	if (info->attrs[NL80211_ATTR_BG_SCAN_PERIOD] &&
	    (wiphy->flags & WIPHY_FLAG_SUPPORTS_FW_ROAM))
		connect.bg_scan_period =
			nla_get_u16(info->attrs[NL80211_ATTR_BG_SCAN_PERIOD]);
	if (info->attrs[NL80211_ATTR_MAC])
		connect.bssid = nla_data(info->attrs[NL80211_ATTR_MAC]);
	else if (info->attrs[NL80211_ATTR_MAC_HINT])
		connect.bssid_hint = nla_data(info->attrs[NL80211_ATTR_MAC_HINT]);
	connect.ssid = nla_data(info->attrs[NL80211_ATTR_SSID]);
	connect.ssid_len = nla_len(info->attrs[NL80211_ATTR_SSID]);
	if (info->attrs[NL80211_ATTR_IE]) {
		if (!nl80211_valid_ies(info->attrs[NL80211_ATTR_IE]))
			return -EINVAL;
		connect.ie = nla_data(info->attrs[NL80211_ATTR_IE]);
		connect.ie_len = nla_len(info->attrs[NL80211_ATTR_IE]);
	}
	if (info->attrs[NL80211_ATTR_USE_MFP]) {
		connect.mfp = nla_get_u32(info->attrs[NL80211_ATTR_USE_MFP]);
		if (connect.mfp == NL80211_MFP_OPTIONAL &&
		    !wiphy_ext_feature_isset(&rdev->wiphy,
					     NL80211_EXT_FEATURE_MFP_OPTIONAL))
			return -EOPNOTSUPP;
	} else {
		connect.mfp = NL80211_MFP_NO;
	}
	if (info->attrs[NL80211_ATTR_PREV_BSSID])
		connect.prev_bssid = nla_data(info->attrs[NL80211_ATTR_PREV_BSSID]);
	if (info->attrs[NL80211_ATTR_WIPHY_FREQ])
		freq = MHZ_TO_KHZ(nla_get_u32(info->attrs[NL80211_ATTR_WIPHY_FREQ]));
	if (info->attrs[NL80211_ATTR_WIPHY_FREQ_OFFSET])
		freq += nla_get_u32(info->attrs[NL80211_ATTR_WIPHY_FREQ_OFFSET]);
	if (freq) {
		connect.channel = nl80211_get_valid_chan(wiphy, freq);
		if (!connect.channel)
			return -EINVAL;
	} else if (info->attrs[NL80211_ATTR_WIPHY_FREQ_HINT]) {
		freq = nla_get_u32(info->attrs[NL80211_ATTR_WIPHY_FREQ_HINT]);
		freq = MHZ_TO_KHZ(freq);
		connect.channel_hint = nl80211_get_valid_chan(wiphy, freq);
		if (!connect.channel_hint)
			return -EINVAL;
	}
	if (connect.privacy && info->attrs[NL80211_ATTR_KEYS]) {
		connkeys = nl80211_parse_connkeys(rdev, info, NULL);
		if (IS_ERR(connkeys))
			return (int)PTR_ERR(connkeys);
	}
	if (nla_get_flag(info->attrs[NL80211_ATTR_DISABLE_HT]))
		connect.flags |= ASSOC_REQ_DISABLE_HT;
	if (info->attrs[NL80211_ATTR_HT_CAPABILITY_MASK])
		memcpy(&connect.ht_capa_mask,
		       nla_data(info->attrs[NL80211_ATTR_HT_CAPABILITY_MASK]),
		       sizeof(connect.ht_capa_mask));
	if (info->attrs[NL80211_ATTR_HT_CAPABILITY]) {
		if (!info->attrs[NL80211_ATTR_HT_CAPABILITY_MASK]) {
			kfree_sensitive(connkeys);
			return -EINVAL;
		}
		memcpy(&connect.ht_capa,
		       nla_data(info->attrs[NL80211_ATTR_HT_CAPABILITY]),
		       sizeof(connect.ht_capa));
	}
	if (nla_get_flag(info->attrs[NL80211_ATTR_DISABLE_VHT]))
		connect.flags |= ASSOC_REQ_DISABLE_VHT;
	if (nla_get_flag(info->attrs[NL80211_ATTR_DISABLE_HE]))
		connect.flags |= ASSOC_REQ_DISABLE_HE;
	if (nla_get_flag(info->attrs[NL80211_ATTR_DISABLE_EHT]))
		connect.flags |= ASSOC_REQ_DISABLE_EHT;
	if (info->attrs[NL80211_ATTR_VHT_CAPABILITY_MASK])
		memcpy(&connect.vht_capa_mask,
		       nla_data(info->attrs[NL80211_ATTR_VHT_CAPABILITY_MASK]),
		       sizeof(connect.vht_capa_mask));
	if (info->attrs[NL80211_ATTR_VHT_CAPABILITY]) {
		if (!info->attrs[NL80211_ATTR_VHT_CAPABILITY_MASK]) {
			kfree_sensitive(connkeys);
			return -EINVAL;
		}
		memcpy(&connect.vht_capa,
		       nla_data(info->attrs[NL80211_ATTR_VHT_CAPABILITY]),
		       sizeof(connect.vht_capa));
	}
	if (nla_get_flag(info->attrs[NL80211_ATTR_USE_RRM])) {
		if (!((rdev->wiphy.features & NL80211_FEATURE_DS_PARAM_SET_IE_IN_PROBES) &&
		      (rdev->wiphy.features & NL80211_FEATURE_QUIET)) &&
		    !wiphy_ext_feature_isset(&rdev->wiphy, NL80211_EXT_FEATURE_RRM)) {
			kfree_sensitive(connkeys);
			return -EINVAL;
		}
		connect.flags |= ASSOC_REQ_USE_RRM;
	}
	connect.pbss = nla_get_flag(info->attrs[NL80211_ATTR_PBSS]);
	if (connect.pbss && !rdev->wiphy.bands[NL80211_BAND_60GHZ]) {
		kfree_sensitive(connkeys);
		return -EOPNOTSUPP;
	}
	if (info->attrs[NL80211_ATTR_BSS_SELECT]) {
		/* bss selection makes no sense if bssid is set */
		if (connect.bssid) {
			kfree_sensitive(connkeys);
			return -EINVAL;
		}
		err = parse_bss_select(info->attrs[NL80211_ATTR_BSS_SELECT], wiphy,
				       &connect.bss_select);
		if (err) {
			kfree_sensitive(connkeys);
			return err;
		}
	}
	if (wiphy_ext_feature_isset(&rdev->wiphy, NL80211_EXT_FEATURE_FILS_SK_OFFLOAD) &&
	    info->attrs[NL80211_ATTR_FILS_ERP_USERNAME] &&
	    info->attrs[NL80211_ATTR_FILS_ERP_REALM] &&
	    info->attrs[NL80211_ATTR_FILS_ERP_NEXT_SEQ_NUM] &&
	    info->attrs[NL80211_ATTR_FILS_ERP_RRK]) {
		connect.fils_erp_username =
			nla_data(info->attrs[NL80211_ATTR_FILS_ERP_USERNAME]);
		connect.fils_erp_username_len =
			nla_len(info->attrs[NL80211_ATTR_FILS_ERP_USERNAME]);
		connect.fils_erp_realm = nla_data(info->attrs[NL80211_ATTR_FILS_ERP_REALM]);
		connect.fils_erp_realm_len =
			nla_len(info->attrs[NL80211_ATTR_FILS_ERP_REALM]);
		connect.fils_erp_next_seq_num =
			nla_get_u16(info->attrs[NL80211_ATTR_FILS_ERP_NEXT_SEQ_NUM]);
		connect.fils_erp_rrk = nla_data(info->attrs[NL80211_ATTR_FILS_ERP_RRK]);
		connect.fils_erp_rrk_len = nla_len(info->attrs[NL80211_ATTR_FILS_ERP_RRK]);
	} else if (info->attrs[NL80211_ATTR_FILS_ERP_USERNAME] ||
		   info->attrs[NL80211_ATTR_FILS_ERP_REALM] ||
		   info->attrs[NL80211_ATTR_FILS_ERP_NEXT_SEQ_NUM] ||
		   info->attrs[NL80211_ATTR_FILS_ERP_RRK]) {
		kfree_sensitive(connkeys);
		return -EINVAL;
	}
	if (nla_get_flag(info->attrs[NL80211_ATTR_EXTERNAL_AUTH_SUPPORT])) {
		if (!info->attrs[NL80211_ATTR_SOCKET_OWNER]) {
			kfree_sensitive(connkeys);
			GENL_SET_ERR_MSG(info,
					 "external auth requires connection ownership");
			return -EINVAL;
		}
		connect.flags |= CONNECT_REQ_EXTERNAL_AUTH_SUPPORT;
	}
	if (nla_get_flag(info->attrs[NL80211_ATTR_MLO_SUPPORT]))
		connect.flags |= CONNECT_REQ_MLO_SUPPORT;
	if (connect.crypto.control_port_over_nl80211) {
		err = validate_pae_over_nl80211(rdev, info);
		if (err) {
			kfree_sensitive(connkeys);
			return err;
		}
	}
	err = cfg80211_connect(rdev, dev, &connect, connkeys, connect.prev_bssid);
	if (err)
		kfree_sensitive(connkeys);
	if (!err && info->attrs[NL80211_ATTR_SOCKET_OWNER]) {
		dev->ieee80211_ptr->conn_owner_nlportid = info->snd_portid;
		if (connect.bssid)
			memcpy(dev->ieee80211_ptr->disconnect_bssid, connect.bssid,
			       ETH_ALEN);
		else
			eth_zero_addr(dev->ieee80211_ptr->disconnect_bssid);
	}
	(void)wdev;
	return err;
}

int nl80211_update_connect_params(sk_buff_t *skb, struct genl_info *info)
{
	struct cfg80211_registered_device *rdev = info->user_ptr[0];
	struct cfg80211_connect_params connect = {};
	struct net_device *dev = info->user_ptr[1];
	struct wireless_dev *wdev = dev->ieee80211_ptr;
	bool fils_sk_offload;
	u32 auth_type;
	u32 changed = 0;

	(void)skb;
	if (!rdev->ops->update_connect_params)
		return -EOPNOTSUPP;
	if (info->attrs[NL80211_ATTR_IE]) {
		if (!nl80211_valid_ies(info->attrs[NL80211_ATTR_IE]))
			return -EINVAL;
		connect.ie = nla_data(info->attrs[NL80211_ATTR_IE]);
		connect.ie_len = nla_len(info->attrs[NL80211_ATTR_IE]);
		changed |= UPDATE_ASSOC_IES;
	}
	fils_sk_offload = wiphy_ext_feature_isset(&rdev->wiphy,
						  NL80211_EXT_FEATURE_FILS_SK_OFFLOAD);
	/* when the driver does FILS, the ERP parameters may change */
	if (fils_sk_offload && info->attrs[NL80211_ATTR_FILS_ERP_USERNAME] &&
	    info->attrs[NL80211_ATTR_FILS_ERP_REALM] &&
	    info->attrs[NL80211_ATTR_FILS_ERP_NEXT_SEQ_NUM] &&
	    info->attrs[NL80211_ATTR_FILS_ERP_RRK]) {
		connect.fils_erp_username =
			nla_data(info->attrs[NL80211_ATTR_FILS_ERP_USERNAME]);
		connect.fils_erp_username_len =
			nla_len(info->attrs[NL80211_ATTR_FILS_ERP_USERNAME]);
		connect.fils_erp_realm = nla_data(info->attrs[NL80211_ATTR_FILS_ERP_REALM]);
		connect.fils_erp_realm_len =
			nla_len(info->attrs[NL80211_ATTR_FILS_ERP_REALM]);
		connect.fils_erp_next_seq_num =
			nla_get_u16(info->attrs[NL80211_ATTR_FILS_ERP_NEXT_SEQ_NUM]);
		connect.fils_erp_rrk = nla_data(info->attrs[NL80211_ATTR_FILS_ERP_RRK]);
		connect.fils_erp_rrk_len = nla_len(info->attrs[NL80211_ATTR_FILS_ERP_RRK]);
		changed |= UPDATE_FILS_ERP_INFO;
	} else if (info->attrs[NL80211_ATTR_FILS_ERP_USERNAME] ||
		   info->attrs[NL80211_ATTR_FILS_ERP_REALM] ||
		   info->attrs[NL80211_ATTR_FILS_ERP_NEXT_SEQ_NUM] ||
		   info->attrs[NL80211_ATTR_FILS_ERP_RRK]) {
		return -EINVAL;
	}
	if (info->attrs[NL80211_ATTR_AUTH_TYPE]) {
		auth_type = nla_get_u32(info->attrs[NL80211_ATTR_AUTH_TYPE]);
		if (!nl80211_valid_auth_type(rdev, auth_type, NL80211_CMD_CONNECT))
			return -EINVAL;
		if (auth_type == NL80211_AUTHTYPE_FILS_SK && fils_sk_offload &&
		    !(changed & UPDATE_FILS_ERP_INFO))
			return -EINVAL;
		connect.auth_type = auth_type;
		changed |= UPDATE_AUTH_TYPE;
	}
	if (!wdev->connected)
		return -ENOLINK;
	return rdev->ops->update_connect_params(&rdev->wiphy, dev, &connect,
						changed);
}

int nl80211_disconnect(sk_buff_t *skb, struct genl_info *info)
{
	struct cfg80211_registered_device *rdev = info->user_ptr[0];
	struct net_device *dev = info->user_ptr[1];
	u16 reason;

	(void)skb;
	if (dev->ieee80211_ptr->conn_owner_nlportid &&
	    dev->ieee80211_ptr->conn_owner_nlportid != info->snd_portid)
		return -EPERM;
	if (dev->ieee80211_ptr->iftype != NL80211_IFTYPE_STATION &&
	    dev->ieee80211_ptr->iftype != NL80211_IFTYPE_P2P_CLIENT)
		return -EOPNOTSUPP;
	reason = nla_get_u16_default(info->attrs[NL80211_ATTR_REASON_CODE],
				     WLAN_REASON_DEAUTH_LEAVING);
	if (reason == 0)
		return -EINVAL;
	return cfg80211_disconnect(rdev, dev, reason, true);
}

int nl80211_join_ibss(sk_buff_t *skb, struct genl_info *info)
{
	struct cfg80211_registered_device *rdev = info->user_ptr[0];
	struct net_device *dev = info->user_ptr[1];
	struct wireless_dev *wdev = dev->ieee80211_ptr;
	struct cfg80211_ibss_params ibss;
	int err;

	(void)skb;
	memset(&ibss, 0, sizeof(ibss));
	if (!info->attrs[NL80211_ATTR_SSID] ||
	    !nla_len(info->attrs[NL80211_ATTR_SSID]))
		return -EINVAL;
	ibss.beacon_interval = 100;
	if (info->attrs[NL80211_ATTR_BEACON_INTERVAL])
		ibss.beacon_interval =
			(u16)nla_get_u32(info->attrs[NL80211_ATTR_BEACON_INTERVAL]);
	err = cfg80211_validate_beacon_int(rdev, NL80211_IFTYPE_ADHOC,
					   ibss.beacon_interval);
	if (err)
		return err;
	if (!rdev->ops->join_ibss)
		return -EOPNOTSUPP;
	if (wdev->iftype != NL80211_IFTYPE_ADHOC)
		return -EOPNOTSUPP;
	if (info->attrs[NL80211_ATTR_MAC]) {
		ibss.bssid = nla_data(info->attrs[NL80211_ATTR_MAC]);
		if (!is_valid_ether_addr(ibss.bssid))
			return -EINVAL;
	}
	ibss.ssid = nla_data(info->attrs[NL80211_ATTR_SSID]);
	ibss.ssid_len = (u8)nla_len(info->attrs[NL80211_ATTR_SSID]);
	if (info->attrs[NL80211_ATTR_IE]) {
		if (!nl80211_valid_ies(info->attrs[NL80211_ATTR_IE]) ||
		    nla_len(info->attrs[NL80211_ATTR_IE]) > 255)
			return -EINVAL;
		ibss.ie = nla_data(info->attrs[NL80211_ATTR_IE]);
		ibss.ie_len = (u8)nla_len(info->attrs[NL80211_ATTR_IE]);
	}
	err = nl80211_parse_chandef(rdev, info, &ibss.chandef);
	if (err)
		return err;
	if (!cfg80211_reg_can_beacon_int(&rdev->wiphy, &ibss.chandef,
					 NL80211_IFTYPE_ADHOC, true))
		return -EINVAL;
	switch (ibss.chandef.width) {
	case NL80211_CHAN_WIDTH_5:
	case NL80211_CHAN_WIDTH_10:
	case NL80211_CHAN_WIDTH_20_NOHT:
		break;
	case NL80211_CHAN_WIDTH_20:
	case NL80211_CHAN_WIDTH_40:
		if (!(rdev->wiphy.features & NL80211_FEATURE_HT_IBSS))
			return -EINVAL;
		break;
	default:
		return -EINVAL;
	}
	ibss.channel_fixed = !!info->attrs[NL80211_ATTR_FREQ_FIXED];
	ibss.privacy = !!info->attrs[NL80211_ATTR_PRIVACY];
	ibss.control_port = nla_get_flag(info->attrs[NL80211_ATTR_CONTROL_PORT]);
	ibss.userspace_handles_dfs = nla_get_flag(info->attrs[NL80211_ATTR_HANDLE_DFS]);
	if (wdev->u.ibss.ssid_len)
		return -EALREADY;
	err = rdev->ops->join_ibss(&rdev->wiphy, dev, &ibss);
	if (!err) {
		memcpy(wdev->u.ibss.ssid, ibss.ssid, ibss.ssid_len);
		wdev->u.ibss.ssid_len = ibss.ssid_len;
		wdev->u.ibss.chandef = ibss.chandef;
		if (info->attrs[NL80211_ATTR_SOCKET_OWNER])
			wdev->conn_owner_nlportid = info->snd_portid;
	}
	return err;
}

int nl80211_leave_ibss(sk_buff_t *skb, struct genl_info *info)
{
	struct cfg80211_registered_device *rdev = info->user_ptr[0];
	struct net_device *dev = info->user_ptr[1];

	(void)skb;
	if (!rdev->ops->leave_ibss)
		return -EOPNOTSUPP;
	if (dev->ieee80211_ptr->iftype != NL80211_IFTYPE_ADHOC)
		return -EOPNOTSUPP;
	return cfg80211_leave_ibss(rdev, dev, false);
}

/* LikeOS wireless core -- nl80211 commands, part two: stations (the
 * station info reply too), access point operation, frame registration
 * and transmission, the control port, remain-on-channel, power save,
 * link quality monitoring, GTK rekey offload, PMKSA/PMK, external
 * authentication, QoS map, rate masks, P2P device, survey, radar,
 * critical protocols, test mode and vendor commands.
 *
 * Same contract as nl80211_cmd.c: called between pre_doit and post_doit
 * with the wiphy locked; structured binary attributes are checked here.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "nl80211_int.h"

static bool ies_ok(const struct nlattr *attr)
{
	const struct element *elem;
	const u8 *data;
	size_t len;

	if (!attr)
		return true;
	data = nla_data(attr);
	len = nla_len(attr);
	for_each_element(elem, data, len)
		;
	return for_each_element_completed(elem, data, len);
}

/* ===========================================================================
 * Station information
 * ======================================================================== */

bool nl80211_put_sta_rate(sk_buff_t *msg, struct rate_info *info, int attr)
{
	struct nlattr *rate;
	u32 bitrate;
	u16 bitrate_compat;
	enum nl80211_rate_info rate_flg = 0;

	rate = nla_nest_start_noflag(msg, attr);
	if (!rate)
		return false;
	/* cfg80211_calculate_bitrate will return 0 for mcs >= 32 */
	bitrate = cfg80211_calculate_bitrate(info);
	/* report 16-bit bitrate only if we can */
	bitrate_compat = bitrate < (1UL << 16) ? (u16)bitrate : 0;
	if (bitrate > 0 && nla_put_u32(msg, NL80211_RATE_INFO_BITRATE32, bitrate))
		return false;
	if (bitrate_compat > 0 &&
	    nla_put_u16(msg, NL80211_RATE_INFO_BITRATE, bitrate_compat))
		return false;
	switch (info->bw) {
	case RATE_INFO_BW_1:
		rate_flg = NL80211_RATE_INFO_1_MHZ_WIDTH;
		break;
	case RATE_INFO_BW_2:
		rate_flg = NL80211_RATE_INFO_2_MHZ_WIDTH;
		break;
	case RATE_INFO_BW_4:
		rate_flg = NL80211_RATE_INFO_4_MHZ_WIDTH;
		break;
	case RATE_INFO_BW_5:
		rate_flg = NL80211_RATE_INFO_5_MHZ_WIDTH;
		break;
	case RATE_INFO_BW_8:
		rate_flg = NL80211_RATE_INFO_8_MHZ_WIDTH;
		break;
	case RATE_INFO_BW_10:
		rate_flg = NL80211_RATE_INFO_10_MHZ_WIDTH;
		break;
	case RATE_INFO_BW_16:
		rate_flg = NL80211_RATE_INFO_16_MHZ_WIDTH;
		break;
	default:
		WARN_ON(1);
		fallthrough;
	case RATE_INFO_BW_20:
		rate_flg = 0;
		break;
	case RATE_INFO_BW_40:
		rate_flg = NL80211_RATE_INFO_40_MHZ_WIDTH;
		break;
	case RATE_INFO_BW_80:
		rate_flg = NL80211_RATE_INFO_80_MHZ_WIDTH;
		break;
	case RATE_INFO_BW_160:
		rate_flg = NL80211_RATE_INFO_160_MHZ_WIDTH;
		break;
	case RATE_INFO_BW_HE_RU:
		rate_flg = 0;
		WARN_ON(!(info->flags & RATE_INFO_FLAGS_HE_MCS));
		break;
	case RATE_INFO_BW_320:
		rate_flg = NL80211_RATE_INFO_320_MHZ_WIDTH;
		break;
	case RATE_INFO_BW_EHT_RU:
		rate_flg = 0;
		break;
	}
	if (rate_flg && nla_put_flag(msg, (int)rate_flg))
		return false;
	if (info->flags & RATE_INFO_FLAGS_MCS) {
		if (nla_put_u8(msg, NL80211_RATE_INFO_MCS, info->mcs))
			return false;
		if (info->flags & RATE_INFO_FLAGS_SHORT_GI &&
		    nla_put_flag(msg, NL80211_RATE_INFO_SHORT_GI))
			return false;
	} else if (info->flags & RATE_INFO_FLAGS_VHT_MCS) {
		if (nla_put_u8(msg, NL80211_RATE_INFO_VHT_MCS, info->mcs))
			return false;
		if (nla_put_u8(msg, NL80211_RATE_INFO_VHT_NSS, info->nss))
			return false;
		if (info->flags & RATE_INFO_FLAGS_SHORT_GI &&
		    nla_put_flag(msg, NL80211_RATE_INFO_SHORT_GI))
			return false;
	} else if (info->flags & RATE_INFO_FLAGS_HE_MCS) {
		if (nla_put_u8(msg, NL80211_RATE_INFO_HE_MCS, info->mcs))
			return false;
		if (nla_put_u8(msg, NL80211_RATE_INFO_HE_NSS, info->nss))
			return false;
		if (nla_put_u8(msg, NL80211_RATE_INFO_HE_GI, info->he_gi))
			return false;
		if (nla_put_u8(msg, NL80211_RATE_INFO_HE_DCM, info->he_dcm))
			return false;
		if (info->bw == RATE_INFO_BW_HE_RU &&
		    nla_put_u8(msg, NL80211_RATE_INFO_HE_RU_ALLOC,
			       info->he_ru_alloc))
			return false;
	} else if (info->flags & RATE_INFO_FLAGS_EHT_MCS) {
		if (nla_put_u8(msg, NL80211_RATE_INFO_EHT_MCS, info->mcs))
			return false;
		if (nla_put_u8(msg, NL80211_RATE_INFO_EHT_NSS, info->nss))
			return false;
		if (nla_put_u8(msg, NL80211_RATE_INFO_EHT_GI, info->eht_gi))
			return false;
		if (info->bw == RATE_INFO_BW_EHT_RU &&
		    nla_put_u8(msg, NL80211_RATE_INFO_EHT_RU_ALLOC,
			       info->eht_ru_alloc))
			return false;
	}
	nla_nest_end(msg, rate);
	return true;
}

bool nl80211_put_signal(sk_buff_t *msg, u8 mask, s8 *signal, int id)
{
	struct nlattr *attr;
	int i;

	if (!mask)
		return true;
	attr = nla_nest_start_noflag(msg, id);
	if (!attr)
		return false;
	for (i = 0; i < IEEE80211_MAX_CHAINS; i++) {
		if (!(mask & BIT(i)))
			continue;
		if (nla_put_u8(msg, i, (u8)signal[i]))
			return false;
	}
	nla_nest_end(msg, attr);
	return true;
}

/* A TXQ's statistics as a nest `attr' (the filled ones): false when they
 * do not fit. */
bool nl80211_put_txq_stats(sk_buff_t *msg, struct cfg80211_txq_stats *txqstats,
			   int attr)
{
	struct nlattr *txqattr = nla_nest_start_noflag(msg, attr);

	if (!txqattr)
		return false;
#define PUT_TXQ_U32(a, memb)                                               \
	do {                                                               \
		if ((txqstats->filled & BIT(NL80211_TXQ_STATS_##a)) &&     \
		    nla_put_u32(msg, NL80211_TXQ_STATS_##a, txqstats->memb)) \
			return false;                                      \
	} while (0)
	PUT_TXQ_U32(BACKLOG_BYTES, backlog_bytes);
	PUT_TXQ_U32(BACKLOG_PACKETS, backlog_packets);
	PUT_TXQ_U32(FLOWS, flows);
	PUT_TXQ_U32(DROPS, drops);
	PUT_TXQ_U32(ECN_MARKS, ecn_marks);
	PUT_TXQ_U32(OVERLIMIT, overlimit);
	PUT_TXQ_U32(OVERMEMORY, overmemory);
	PUT_TXQ_U32(COLLISIONS, collisions);
	PUT_TXQ_U32(TX_BYTES, tx_bytes);
	PUT_TXQ_U32(TX_PACKETS, tx_packets);
	PUT_TXQ_U32(MAX_FLOWS, max_flows);
#undef PUT_TXQ_U32
	nla_nest_end(msg, txqattr);
	return true;
}

int nl80211_send_station(sk_buff_t *msg, u32 cmd, u32 portid, u32 seq,
			 int flags, struct cfg80211_registered_device *rdev,
			 struct net_device *dev, const u8 *mac_addr,
			 struct station_info *sinfo, bool link_stats)
{
	void *hdr;
	struct nlattr *sinfoattr, *bss_param;

	(void)link_stats;
	hdr = nl80211hdr_put(msg, portid, seq, flags, (u8)cmd);
	if (!hdr) {
		cfg80211_sinfo_release_content(sinfo);
		return -1;
	}
	if (nla_put_u32(msg, NL80211_ATTR_IFINDEX, (u32)dev->ifindex) ||
	    (dev->ieee80211_ptr &&
	     nla_put_u64_64bit(msg, NL80211_ATTR_WDEV,
			       wdev_id(dev->ieee80211_ptr), NL80211_ATTR_PAD)) ||
	    nla_put(msg, NL80211_ATTR_MAC, ETH_ALEN, mac_addr) ||
	    nla_put_u32(msg, NL80211_ATTR_GENERATION, (u32)sinfo->generation))
		goto nla_put_failure;
	sinfoattr = nla_nest_start_noflag(msg, NL80211_ATTR_STA_INFO);
	if (!sinfoattr)
		goto nla_put_failure;

#define PUT_SINFO(attr, memb, type)                                       \
	do {                                                              \
		BUILD_BUG_ON(sizeof(type) == sizeof(u64));                \
		if (sinfo->filled & BIT_ULL(NL80211_STA_INFO_##attr) &&   \
		    nla_put_##type(msg, NL80211_STA_INFO_##attr,          \
				   sinfo->memb))                          \
			goto nla_put_failure;                             \
	} while (0)
#define PUT_SINFO_U64(attr, memb)                                         \
	do {                                                              \
		if (sinfo->filled & BIT_ULL(NL80211_STA_INFO_##attr) &&   \
		    nla_put_u64_64bit(msg, NL80211_STA_INFO_##attr,       \
				      sinfo->memb, NL80211_STA_INFO_PAD)) \
			goto nla_put_failure;                             \
	} while (0)

	PUT_SINFO(CONNECTED_TIME, connected_time, u32);
	PUT_SINFO(INACTIVE_TIME, inactive_time, u32);
	PUT_SINFO_U64(ASSOC_AT_BOOTTIME, assoc_at);
	if (sinfo->filled & (BIT_ULL(NL80211_STA_INFO_RX_BYTES) |
			     BIT_ULL(NL80211_STA_INFO_RX_BYTES64)) &&
	    nla_put_u32(msg, NL80211_STA_INFO_RX_BYTES, (u32)sinfo->rx_bytes))
		goto nla_put_failure;
	if (sinfo->filled & (BIT_ULL(NL80211_STA_INFO_TX_BYTES) |
			     BIT_ULL(NL80211_STA_INFO_TX_BYTES64)) &&
	    nla_put_u32(msg, NL80211_STA_INFO_TX_BYTES, (u32)sinfo->tx_bytes))
		goto nla_put_failure;
	PUT_SINFO_U64(RX_BYTES64, rx_bytes);
	PUT_SINFO_U64(TX_BYTES64, tx_bytes);
	PUT_SINFO_U64(RX_DURATION, rx_duration);
	PUT_SINFO_U64(TX_DURATION, tx_duration);
	if (wiphy_ext_feature_isset(&rdev->wiphy,
				    NL80211_EXT_FEATURE_AIRTIME_FAIRNESS))
		PUT_SINFO(AIRTIME_WEIGHT, airtime_weight, u16);
	switch (rdev->wiphy.signal_type) {
	case CFG80211_SIGNAL_TYPE_MBM:
		PUT_SINFO(SIGNAL, signal, u8);
		PUT_SINFO(SIGNAL_AVG, signal_avg, u8);
		break;
	default:
		break;
	}
	if (sinfo->filled & BIT_ULL(NL80211_STA_INFO_CHAIN_SIGNAL)) {
		if (!nl80211_put_signal(msg, sinfo->chains, sinfo->chain_signal,
					NL80211_STA_INFO_CHAIN_SIGNAL))
			goto nla_put_failure;
	}
	if (sinfo->filled & BIT_ULL(NL80211_STA_INFO_CHAIN_SIGNAL_AVG)) {
		if (!nl80211_put_signal(msg, sinfo->chains, sinfo->chain_signal_avg,
					NL80211_STA_INFO_CHAIN_SIGNAL_AVG))
			goto nla_put_failure;
	}
	if (sinfo->filled & BIT_ULL(NL80211_STA_INFO_TX_BITRATE)) {
		if (!nl80211_put_sta_rate(msg, &sinfo->txrate,
					  NL80211_STA_INFO_TX_BITRATE))
			goto nla_put_failure;
	}
	if (sinfo->filled & BIT_ULL(NL80211_STA_INFO_RX_BITRATE)) {
		if (!nl80211_put_sta_rate(msg, &sinfo->rxrate,
					  NL80211_STA_INFO_RX_BITRATE))
			goto nla_put_failure;
	}
	PUT_SINFO(RX_PACKETS, rx_packets, u32);
	PUT_SINFO(TX_PACKETS, tx_packets, u32);
	PUT_SINFO(TX_RETRIES, tx_retries, u32);
	PUT_SINFO(TX_FAILED, tx_failed, u32);
	PUT_SINFO(EXPECTED_THROUGHPUT, expected_throughput, u32);
	PUT_SINFO(BEACON_LOSS, beacon_loss_count, u32);
	PUT_SINFO(LLID, llid, u16);
	PUT_SINFO(PLID, plid, u16);
	PUT_SINFO(PLINK_STATE, plink_state, u8);
	PUT_SINFO(AIRTIME_LINK_METRIC, airtime_link_metric, u32);
	PUT_SINFO(LOCAL_PM, local_pm, u32);
	PUT_SINFO(PEER_PM, peer_pm, u32);
	PUT_SINFO(NONPEER_PM, nonpeer_pm, u32);
	PUT_SINFO(CONNECTED_TO_GATE, connected_to_gate, u8);
	PUT_SINFO(CONNECTED_TO_AS, connected_to_as, u8);
	/* 64 bits on the wire, as every reader's policy says (NLA_U64) */
	PUT_SINFO_U64(RX_DROP_MISC, rx_dropped_misc);
	PUT_SINFO_U64(BEACON_RX, rx_beacon);
	PUT_SINFO(BEACON_SIGNAL_AVG, rx_beacon_signal_avg, u8);
	PUT_SINFO(RX_MPDUS, rx_mpdu_count, u32);
	PUT_SINFO(FCS_ERROR_COUNT, fcs_err_count, u32);
	if (wiphy_ext_feature_isset(&rdev->wiphy,
				    NL80211_EXT_FEATURE_ACK_SIGNAL_SUPPORT)) {
		PUT_SINFO(ACK_SIGNAL, ack_signal, u8);
		PUT_SINFO(ACK_SIGNAL_AVG, avg_ack_signal, s8);
	}
	if (sinfo->filled & BIT_ULL(NL80211_STA_INFO_T_OFFSET) &&
	    nla_put_u64_64bit(msg, NL80211_STA_INFO_T_OFFSET, (u64)sinfo->t_offset,
			      NL80211_STA_INFO_PAD))
		goto nla_put_failure;
	if (sinfo->filled & BIT_ULL(NL80211_STA_INFO_BSS_PARAM)) {
		bss_param = nla_nest_start_noflag(msg, NL80211_STA_INFO_BSS_PARAM);
		if (!bss_param)
			goto nla_put_failure;
		if (((sinfo->bss_param.flags & BSS_PARAM_FLAGS_CTS_PROT) &&
		     nla_put_flag(msg, NL80211_STA_BSS_PARAM_CTS_PROT)) ||
		    ((sinfo->bss_param.flags & BSS_PARAM_FLAGS_SHORT_PREAMBLE) &&
		     nla_put_flag(msg, NL80211_STA_BSS_PARAM_SHORT_PREAMBLE)) ||
		    ((sinfo->bss_param.flags & BSS_PARAM_FLAGS_SHORT_SLOT_TIME) &&
		     nla_put_flag(msg, NL80211_STA_BSS_PARAM_SHORT_SLOT_TIME)) ||
		    nla_put_u8(msg, NL80211_STA_BSS_PARAM_DTIM_PERIOD,
			       sinfo->bss_param.dtim_period) ||
		    nla_put_u16(msg, NL80211_STA_BSS_PARAM_BEACON_INTERVAL,
				sinfo->bss_param.beacon_interval))
			goto nla_put_failure;
		nla_nest_end(msg, bss_param);
	}
	if ((sinfo->filled & BIT_ULL(NL80211_STA_INFO_STA_FLAGS)) &&
	    nla_put(msg, NL80211_STA_INFO_STA_FLAGS,
		    sizeof(struct nl80211_sta_flag_update), &sinfo->sta_flags))
		goto nla_put_failure;
#undef PUT_SINFO
#undef PUT_SINFO_U64
	/* per-TID statistics, from a driver that keeps them */
	if (sinfo->pertid) {
		struct nlattr *tidsattr =
			nla_nest_start_noflag(msg, NL80211_STA_INFO_TID_STATS);

		if (!tidsattr)
			goto nla_put_failure;
		for (int tid = 0; tid < IEEE80211_NUM_TIDS + 1; tid++) {
			struct cfg80211_tid_stats *ts = &sinfo->pertid[tid];
			struct nlattr *tidattr;

			if (!ts->filled)
				continue;
			tidattr = nla_nest_start_noflag(msg, tid + 1);
			if (!tidattr)
				goto nla_put_failure;
#define PUT_TID_U64(attr, memb)                                                \
	do {                                                                   \
		if ((ts->filled & BIT(NL80211_TID_STATS_##attr)) &&            \
		    nla_put_u64_64bit(msg, NL80211_TID_STATS_##attr, ts->memb, \
				      NL80211_TID_STATS_PAD))                  \
			goto nla_put_failure;                                  \
	} while (0)
			PUT_TID_U64(RX_MSDU, rx_msdu);
			PUT_TID_U64(TX_MSDU, tx_msdu);
			PUT_TID_U64(TX_MSDU_RETRIES, tx_msdu_retries);
			PUT_TID_U64(TX_MSDU_FAILED, tx_msdu_failed);
#undef PUT_TID_U64
			if ((ts->filled & BIT(NL80211_TID_STATS_TXQ_STATS)) &&
			    !nl80211_put_txq_stats(msg, &ts->txq_stats,
						   NL80211_TID_STATS_TXQ_STATS))
				goto nla_put_failure;
			nla_nest_end(msg, tidattr);
		}
		nla_nest_end(msg, tidsattr);
	}
	nla_nest_end(msg, sinfoattr);
	if (sinfo->assoc_req_ies_len &&
	    nla_put(msg, NL80211_ATTR_IE, (int)sinfo->assoc_req_ies_len,
		    sinfo->assoc_req_ies))
		goto nla_put_failure;
	if (sinfo->assoc_resp_ies_len &&
	    nla_put(msg, NL80211_ATTR_RESP_IE, (int)sinfo->assoc_resp_ies_len,
		    sinfo->assoc_resp_ies))
		goto nla_put_failure;
	if (sinfo->mlo_params_valid) {
		if (nla_put_u8(msg, NL80211_ATTR_MLO_LINK_ID, sinfo->assoc_link_id))
			goto nla_put_failure;
		if (!is_zero_ether_addr(sinfo->mld_addr) &&
		    nla_put(msg, NL80211_ATTR_MLD_ADDR, ETH_ALEN, sinfo->mld_addr))
			goto nla_put_failure;
	}
	cfg80211_sinfo_release_content(sinfo);
	genlmsg_end(msg, hdr);
	return 0;
nla_put_failure:
	cfg80211_sinfo_release_content(sinfo);
	genlmsg_cancel(msg, hdr);
	return -EMSGSIZE;
}

int nl80211_dump_station(sk_buff_t *skb, struct netlink_callback *cb)
{
	struct station_info sinfo;
	struct cfg80211_registered_device *rdev;
	struct wireless_dev *wdev;
	u8 mac_addr[ETH_ALEN];
	int sta_idx = (int)cb->args[2];
	int err;

	err = nl80211_prepare_wdev_dump(cb, &rdev, &wdev);
	if (err)
		return err;
	if (!wdev->netdev) {
		err = -EINVAL;
		goto out_err;
	}
	if (!rdev->ops->dump_station) {
		err = -EOPNOTSUPP;
		goto out_err;
	}
	while (1) {
		memset(&sinfo, 0, sizeof(sinfo));
		err = rdev->ops->dump_station(&rdev->wiphy, wdev, sta_idx,
					      mac_addr, &sinfo);
		if (err == -ENOENT)
			break;
		if (err)
			goto out_err;
		if (nl80211_send_station(skb, NL80211_CMD_NEW_STATION,
					 NETLINK_CB(cb->skb).portid,
					 cb->nlh->nlmsg_seq, NLM_F_MULTI, rdev,
					 wdev->netdev, mac_addr, &sinfo, false) < 0)
			goto out;
		sta_idx++;
	}
out:
	cb->args[2] = sta_idx;
	err = (int)skb->len;
out_err:
	wiphy_unlock(&rdev->wiphy);
	return err;
}

int nl80211_get_station(sk_buff_t *skb, struct genl_info *info)
{
	struct cfg80211_registered_device *rdev = info->user_ptr[0];
	struct net_device *dev = info->user_ptr[1];
	struct station_info sinfo;
	sk_buff_t *msg;
	u8 *mac_addr = NULL;
	int err;

	(void)skb;
	memset(&sinfo, 0, sizeof(sinfo));
	if (!info->attrs[NL80211_ATTR_MAC])
		return -EINVAL;
	mac_addr = nla_data(info->attrs[NL80211_ATTR_MAC]);
	if (!rdev->ops->get_station)
		return -EOPNOTSUPP;
	err = rdev->ops->get_station(&rdev->wiphy, dev->ieee80211_ptr, mac_addr,
				     &sinfo);
	if (err)
		return err;
	msg = nlmsg_new(NLMSG_DEFAULT_SIZE, GFP_KERNEL);
	if (!msg) {
		cfg80211_sinfo_release_content(&sinfo);
		return -ENOMEM;
	}
	if (nl80211_send_station(msg, NL80211_CMD_NEW_STATION, info->snd_portid,
				 info->snd_seq, 0, rdev, dev, mac_addr, &sinfo,
				 false) < 0) {
		nlmsg_free(msg);
		return -ENOBUFS;
	}
	return genlmsg_reply(msg, info);
}

int cfg80211_check_station_change(struct wiphy *wiphy,
				  struct station_parameters *params,
				  enum cfg80211_station_type statype)
{
	if (params->listen_interval != -1 &&
	    statype != CFG80211_STA_AP_CLIENT_UNASSOC)
		return -EINVAL;
	if (params->support_p2p_ps != -1 &&
	    statype != CFG80211_STA_AP_CLIENT_UNASSOC)
		return -EINVAL;
	if (params->aid &&
	    !(params->sta_flags_set & BIT(NL80211_STA_FLAG_TDLS_PEER)) &&
	    statype != CFG80211_STA_AP_CLIENT_UNASSOC)
		return -EINVAL;
	/* When you run into this, adjust the code below for the new flag */
	BUILD_BUG_ON(NL80211_STA_FLAG_MAX != 8);
	switch (statype) {
	case CFG80211_STA_MESH_PEER_KERNEL:
	case CFG80211_STA_MESH_PEER_USER:
		/* No ignoring the TDLS flag here -- the userspace mesh code
		 * doesn't have the bug of including TDLS in the mask
		 * everywhere. */
		if (params->sta_flags_mask &
		    ~(BIT(NL80211_STA_FLAG_AUTHENTICATED) |
		      BIT(NL80211_STA_FLAG_MFP) |
		      BIT(NL80211_STA_FLAG_AUTHORIZED)))
			return -EINVAL;
		break;
	case CFG80211_STA_TDLS_PEER_SETUP:
	case CFG80211_STA_TDLS_PEER_ACTIVE:
		if (!(params->sta_flags_set & BIT(NL80211_STA_FLAG_TDLS_PEER)))
			return -EINVAL;
		/* ignore since it can't change */
		params->sta_flags_mask &= ~BIT(NL80211_STA_FLAG_TDLS_PEER);
		break;
	default:
		/* disallow mesh-specific things */
		if (params->plink_action != NL80211_PLINK_ACTION_NO_ACTION)
			return -EINVAL;
		if (params->local_pm)
			return -EINVAL;
		if (params->sta_modify_mask & STATION_PARAM_APPLY_PLINK_STATE)
			return -EINVAL;
	}
	if (statype != CFG80211_STA_TDLS_PEER_SETUP &&
	    statype != CFG80211_STA_TDLS_PEER_ACTIVE) {
		/* TDLS can't be set, ... */
		if (params->sta_flags_set & BIT(NL80211_STA_FLAG_TDLS_PEER))
			return -EINVAL;
		/* ... but don't bother the driver with it. This works around
		 * a hostapd/wpa_supplicant issue -- it always includes the
		 * TLDS_PEER flag in the mask even for AP mode. */
		params->sta_flags_mask &= ~BIT(NL80211_STA_FLAG_TDLS_PEER);
	}
	if (statype != CFG80211_STA_TDLS_PEER_SETUP &&
	    statype != CFG80211_STA_AP_CLIENT_UNASSOC) {
		/* reject other things that can't change */
		if (params->sta_modify_mask & STATION_PARAM_APPLY_UAPSD)
			return -EINVAL;
		if (params->sta_modify_mask & STATION_PARAM_APPLY_CAPABILITY)
			return -EINVAL;
		if (params->link_sta_params.supported_rates)
			return -EINVAL;
		if (params->ext_capab || params->link_sta_params.he_capa ||
		    params->link_sta_params.eht_capa)
			return -EINVAL;
		if (params->sta_flags_mask & BIT(NL80211_STA_FLAG_SPP_AMSDU))
			return -EINVAL;
	}
	if (statype != CFG80211_STA_AP_CLIENT &&
	    statype != CFG80211_STA_AP_CLIENT_UNASSOC) {
		if (params->vlan)
			return -EINVAL;
	}
	switch (statype) {
	case CFG80211_STA_AP_MLME_CLIENT:
		/* Use this only for authorizing/unauthorizing a station */
		if (!(params->sta_flags_mask & BIT(NL80211_STA_FLAG_AUTHORIZED)))
			return -EOPNOTSUPP;
		break;
	case CFG80211_STA_AP_CLIENT:
	case CFG80211_STA_AP_CLIENT_UNASSOC:
		/* accept only the listed bits */
		if (params->sta_flags_mask &
		    ~(BIT(NL80211_STA_FLAG_AUTHORIZED) |
		      BIT(NL80211_STA_FLAG_AUTHENTICATED) |
		      BIT(NL80211_STA_FLAG_ASSOCIATED) |
		      BIT(NL80211_STA_FLAG_SHORT_PREAMBLE) |
		      BIT(NL80211_STA_FLAG_WME) |
		      BIT(NL80211_STA_FLAG_MFP) |
		      BIT(NL80211_STA_FLAG_SPP_AMSDU)))
			return -EINVAL;
		/* but authenticated/associated only if driver handles it */
		if (!(wiphy->features & NL80211_FEATURE_FULL_AP_CLIENT_STATE) &&
		    params->sta_flags_mask & (BIT(NL80211_STA_FLAG_AUTHENTICATED) |
					      BIT(NL80211_STA_FLAG_ASSOCIATED)))
			return -EINVAL;
		break;
	case CFG80211_STA_IBSS:
	case CFG80211_STA_AP_STA:
		/* reject any changes other than AUTHORIZED */
		if (params->sta_flags_mask & ~BIT(NL80211_STA_FLAG_AUTHORIZED))
			return -EINVAL;
		break;
	case CFG80211_STA_TDLS_PEER_SETUP:
		/* reject any changes other than AUTHORIZED or WME */
		if (params->sta_flags_mask & ~(BIT(NL80211_STA_FLAG_AUTHORIZED) |
					       BIT(NL80211_STA_FLAG_WME)))
			return -EINVAL;
		/* force (at least) rates when authorizing */
		if (params->sta_flags_set & BIT(NL80211_STA_FLAG_AUTHORIZED) &&
		    !params->link_sta_params.supported_rates)
			return -EINVAL;
		break;
	case CFG80211_STA_TDLS_PEER_ACTIVE:
		/* reject any changes */
		return -EINVAL;
	case CFG80211_STA_MESH_PEER_KERNEL:
		if (params->sta_modify_mask & STATION_PARAM_APPLY_PLINK_STATE)
			return -EINVAL;
		break;
	case CFG80211_STA_MESH_PEER_USER:
		if (params->plink_action != NL80211_PLINK_ACTION_NO_ACTION &&
		    params->plink_action != NL80211_PLINK_ACTION_BLOCK)
			return -EINVAL;
		break;
	default:
		return -EINVAL;
	}
	/* Older kernel versions ignored this attribute entirely, so don't
	 * reject attempts to update it but mark it as unused instead so the
	 * driver won't look at the data. */
	if (statype != CFG80211_STA_AP_CLIENT_UNASSOC &&
	    statype != CFG80211_STA_TDLS_PEER_SETUP)
		params->link_sta_params.opmode_notif_used = false;
	return 0;
}

static int parse_station_flags(struct genl_info *info,
			       enum nl80211_iftype iftype,
			       struct station_parameters *params)
{
	struct nlattr *flags[NL80211_STA_FLAG_MAX + 1];
	struct nlattr *nla;
	int flag;

	/* the new STA_FLAGS2 form first, then the old STA_FLAGS */
	nla = info->attrs[NL80211_ATTR_STA_FLAGS2];
	if (nla) {
		struct nl80211_sta_flag_update *sta_flags;

		sta_flags = nla_data(nla);
		params->sta_flags_mask = sta_flags->mask;
		params->sta_flags_set = sta_flags->set;
		params->sta_flags_set &= params->sta_flags_mask;
		if ((params->sta_flags_mask | params->sta_flags_set) &
		    BIT(__NL80211_STA_FLAG_INVALID))
			return -EINVAL;
		return 0;
	}
	/* if present, parse the old attribute */
	nla = info->attrs[NL80211_ATTR_STA_FLAGS];
	if (!nla)
		return 0;
	if (nla_parse_nested_deprecated(flags, NL80211_STA_FLAG_MAX, nla,
					sta_flags_policy, info->extack))
		return -EINVAL;
	/* Only allow certain flags for interface types so that other
	 * attributes are silently ignored.  Remember that this is only for
	 * the old flags attribute. */
	switch (iftype) {
	case NL80211_IFTYPE_AP:
	case NL80211_IFTYPE_AP_VLAN:
	case NL80211_IFTYPE_P2P_GO:
		params->sta_flags_mask = BIT(NL80211_STA_FLAG_AUTHORIZED) |
					 BIT(NL80211_STA_FLAG_SHORT_PREAMBLE) |
					 BIT(NL80211_STA_FLAG_WME) |
					 BIT(NL80211_STA_FLAG_MFP);
		break;
	case NL80211_IFTYPE_P2P_CLIENT:
	case NL80211_IFTYPE_STATION:
		params->sta_flags_mask = BIT(NL80211_STA_FLAG_AUTHORIZED) |
					 BIT(NL80211_STA_FLAG_TDLS_PEER);
		break;
	case NL80211_IFTYPE_MESH_POINT:
		params->sta_flags_mask = BIT(NL80211_STA_FLAG_AUTHENTICATED) |
					 BIT(NL80211_STA_FLAG_MFP) |
					 BIT(NL80211_STA_FLAG_AUTHORIZED);
		break;
	default:
		return -EINVAL;
	}
	for (flag = 1; flag <= NL80211_STA_FLAG_MAX; flag++) {
		if (flags[flag]) {
			params->sta_flags_set |= BIT(flag);
			/* no longer support new API additions in old API */
			if (flag > NL80211_STA_FLAG_MAX_OLD_API)
				return -EINVAL;
		}
	}
	return 0;
}

static int nl80211_parse_sta_wme(struct genl_info *info,
				 struct station_parameters *params)
{
	struct nlattr *tb[NL80211_STA_WME_MAX + 1];
	struct nlattr *nla;
	int err;

	/* parse WME attributes if present */
	if (!info->attrs[NL80211_ATTR_STA_WME])
		return 0;
	nla = info->attrs[NL80211_ATTR_STA_WME];
	err = nla_parse_nested_deprecated(tb, NL80211_STA_WME_MAX, nla,
					  nl80211_sta_wme_policy, info->extack);
	if (err)
		return err;
	if (tb[NL80211_STA_WME_UAPSD_QUEUES])
		params->uapsd_queues = nla_get_u8(tb[NL80211_STA_WME_UAPSD_QUEUES]);
	if (params->uapsd_queues & ~IEEE80211_WMM_IE_STA_QOSINFO_AC_MASK)
		return -EINVAL;
	if (tb[NL80211_STA_WME_MAX_SP])
		params->max_sp = nla_get_u8(tb[NL80211_STA_WME_MAX_SP]);
	if (params->max_sp & ~IEEE80211_WMM_IE_STA_QOSINFO_SP_MASK)
		return -EINVAL;
	params->sta_modify_mask |= STATION_PARAM_APPLY_UAPSD;
	return 0;
}

static void nl80211_sta_link_capas(struct genl_info *info,
				   struct station_parameters *params)
{
	struct link_station_parameters *l = &params->link_sta_params;

	if (info->attrs[NL80211_ATTR_STA_SUPPORTED_RATES]) {
		l->supported_rates = nla_data(info->attrs[NL80211_ATTR_STA_SUPPORTED_RATES]);
		l->supported_rates_len =
			(u8)nla_len(info->attrs[NL80211_ATTR_STA_SUPPORTED_RATES]);
	}
	if (info->attrs[NL80211_ATTR_HT_CAPABILITY])
		l->ht_capa = nla_data(info->attrs[NL80211_ATTR_HT_CAPABILITY]);
	if (info->attrs[NL80211_ATTR_VHT_CAPABILITY])
		l->vht_capa = nla_data(info->attrs[NL80211_ATTR_VHT_CAPABILITY]);
	if (info->attrs[NL80211_ATTR_HE_CAPABILITY]) {
		l->he_capa = nla_data(info->attrs[NL80211_ATTR_HE_CAPABILITY]);
		l->he_capa_len = (u8)nla_len(info->attrs[NL80211_ATTR_HE_CAPABILITY]);
		if (info->attrs[NL80211_ATTR_EHT_CAPABILITY]) {
			l->eht_capa = nla_data(info->attrs[NL80211_ATTR_EHT_CAPABILITY]);
			l->eht_capa_len =
				(u8)nla_len(info->attrs[NL80211_ATTR_EHT_CAPABILITY]);
		}
	}
	if (info->attrs[NL80211_ATTR_HE_6GHZ_CAPABILITY])
		l->he_6ghz_capa = nla_data(info->attrs[NL80211_ATTR_HE_6GHZ_CAPABILITY]);
	if (info->attrs[NL80211_ATTR_OPMODE_NOTIF]) {
		l->opmode_notif_used = true;
		l->opmode_notif = nla_get_u8(info->attrs[NL80211_ATTR_OPMODE_NOTIF]);
	}
	l->link_id = nl80211_link_id_or_invalid(info->attrs);
	if (info->attrs[NL80211_ATTR_MLD_ADDR])
		l->mld_mac = nla_data(info->attrs[NL80211_ATTR_MLD_ADDR]);
}

static struct net_device *get_vlan(struct genl_info *info,
				   struct cfg80211_registered_device *rdev)
{
	struct nlattr *vlanattr = info->attrs[NL80211_ATTR_STA_VLAN];
	net_device_t *v;
	int ret;

	if (!vlanattr)
		return NULL;
	v = dev_get_by_index((int)nla_get_u32(vlanattr));
	if (!v)
		return ERR_PTR(-ENODEV);
	if (!v->ieee80211_ptr || v->ieee80211_ptr->wiphy != &rdev->wiphy) {
		ret = -EINVAL;
		goto error;
	}
	if (v->ieee80211_ptr->iftype != NL80211_IFTYPE_AP_VLAN &&
	    v->ieee80211_ptr->iftype != NL80211_IFTYPE_AP &&
	    v->ieee80211_ptr->iftype != NL80211_IFTYPE_P2P_GO) {
		ret = -EINVAL;
		goto error;
	}
	if (!netif_running(v)) {
		ret = -ENETDOWN;
		goto error;
	}
	return v;
error:
	dev_put(v);
	return ERR_PTR(ret);
}

int nl80211_set_station(sk_buff_t *skb, struct genl_info *info)
{
	struct cfg80211_registered_device *rdev = info->user_ptr[0];
	struct net_device *dev = info->user_ptr[1];
	struct station_parameters params;
	u8 *mac_addr;
	int err;

	(void)skb;
	memset(&params, 0, sizeof(params));
	if (!rdev->ops->change_station)
		return -EOPNOTSUPP;
	/* AID and listen interval can be set only for unassociated
	 * stations; checked in cfg80211_check_station_change */
	params.listen_interval = -1;
	params.support_p2p_ps = -1;
	if (!info->attrs[NL80211_ATTR_MAC])
		return -EINVAL;
	mac_addr = nla_data(info->attrs[NL80211_ATTR_MAC]);
	if (info->attrs[NL80211_ATTR_STA_AID])
		params.aid = nla_get_u16(info->attrs[NL80211_ATTR_STA_AID]);
	if (info->attrs[NL80211_ATTR_VLAN_ID])
		params.vlan_id = nla_get_u16(info->attrs[NL80211_ATTR_VLAN_ID]);
	if (info->attrs[NL80211_ATTR_STA_LISTEN_INTERVAL])
		params.listen_interval =
			nla_get_u16(info->attrs[NL80211_ATTR_STA_LISTEN_INTERVAL]);
	if (info->attrs[NL80211_ATTR_STA_SUPPORT_P2P_PS])
		params.support_p2p_ps =
			nla_get_u8(info->attrs[NL80211_ATTR_STA_SUPPORT_P2P_PS]);
	if (info->attrs[NL80211_ATTR_STA_CAPABILITY]) {
		params.capability = nla_get_u16(info->attrs[NL80211_ATTR_STA_CAPABILITY]);
		params.sta_modify_mask |= STATION_PARAM_APPLY_CAPABILITY;
	}
	if (info->attrs[NL80211_ATTR_STA_EXT_CAPABILITY]) {
		params.ext_capab = nla_data(info->attrs[NL80211_ATTR_STA_EXT_CAPABILITY]);
		params.ext_capab_len =
			(u8)nla_len(info->attrs[NL80211_ATTR_STA_EXT_CAPABILITY]);
	}
	if (parse_station_flags(info, dev->ieee80211_ptr->iftype, &params))
		return -EINVAL;
	if (info->attrs[NL80211_ATTR_STA_PLINK_ACTION])
		params.plink_action =
			nla_get_u8(info->attrs[NL80211_ATTR_STA_PLINK_ACTION]);
	if (info->attrs[NL80211_ATTR_STA_PLINK_STATE]) {
		params.plink_state =
			nla_get_u8(info->attrs[NL80211_ATTR_STA_PLINK_STATE]);
		params.sta_modify_mask |= STATION_PARAM_APPLY_PLINK_STATE;
	}
	if (info->attrs[NL80211_ATTR_LOCAL_MESH_POWER_MODE])
		params.local_pm =
			nla_get_u32(info->attrs[NL80211_ATTR_LOCAL_MESH_POWER_MODE]);
	err = nl80211_parse_sta_wme(info, &params);
	if (err)
		return err;
	nl80211_sta_link_capas(info, &params);
	/* Include parameters for TDLS peer (will check later) */
	if (info->attrs[NL80211_ATTR_AIRTIME_WEIGHT])
		params.airtime_weight =
			nla_get_u16(info->attrs[NL80211_ATTR_AIRTIME_WEIGHT]);
	if (params.airtime_weight &&
	    !wiphy_ext_feature_isset(&rdev->wiphy,
				     NL80211_EXT_FEATURE_AIRTIME_FAIRNESS))
		return -EOPNOTSUPP;
	/* the interface type decides what may change (the driver checks
	 * with cfg80211_check_station_change) */
	switch (dev->ieee80211_ptr->iftype) {
	case NL80211_IFTYPE_AP:
	case NL80211_IFTYPE_AP_VLAN:
	case NL80211_IFTYPE_P2P_GO:
	case NL80211_IFTYPE_P2P_CLIENT:
	case NL80211_IFTYPE_STATION:
	case NL80211_IFTYPE_ADHOC:
	case NL80211_IFTYPE_MESH_POINT:
		break;
	default:
		return -EOPNOTSUPP;
	}
	/* be aware of params.vlan when changing code here */
	params.vlan = get_vlan(info, rdev);
	if (IS_ERR(params.vlan))
		return (int)PTR_ERR(params.vlan);
	err = rdev->ops->change_station(&rdev->wiphy, dev->ieee80211_ptr,
					mac_addr, &params);
	if (params.vlan)
		dev_put(params.vlan);
	return err;
}

int nl80211_new_station(sk_buff_t *skb, struct genl_info *info)
{
	struct cfg80211_registered_device *rdev = info->user_ptr[0];
	int err;
	struct net_device *dev = info->user_ptr[1];
	struct wireless_dev *wdev = dev->ieee80211_ptr;
	struct station_parameters params;
	u8 *mac_addr = NULL;
	u32 auth_assoc = BIT(NL80211_STA_FLAG_AUTHENTICATED) |
			 BIT(NL80211_STA_FLAG_ASSOCIATED);

	(void)skb;
	memset(&params, 0, sizeof(params));
	if (!rdev->ops->add_station)
		return -EOPNOTSUPP;
	if (!info->attrs[NL80211_ATTR_MAC])
		return -EINVAL;
	if (!info->attrs[NL80211_ATTR_STA_LISTEN_INTERVAL])
		return -EINVAL;
	if (!info->attrs[NL80211_ATTR_STA_SUPPORTED_RATES])
		return -EINVAL;
	if (!info->attrs[NL80211_ATTR_STA_AID] &&
	    !info->attrs[NL80211_ATTR_PEER_AID])
		return -EINVAL;
	mac_addr = nla_data(info->attrs[NL80211_ATTR_MAC]);
	params.listen_interval =
		nla_get_u16(info->attrs[NL80211_ATTR_STA_LISTEN_INTERVAL]);
	if (info->attrs[NL80211_ATTR_VLAN_ID])
		params.vlan_id = nla_get_u16(info->attrs[NL80211_ATTR_VLAN_ID]);
	if (info->attrs[NL80211_ATTR_STA_SUPPORT_P2P_PS]) {
		params.support_p2p_ps =
			nla_get_u8(info->attrs[NL80211_ATTR_STA_SUPPORT_P2P_PS]);
	} else {
		/* if not specified, assume it's supported for P2P GO
		 * interface, and is NOT supported for AP interface */
		params.support_p2p_ps =
			wdev->iftype == NL80211_IFTYPE_P2P_GO;
	}
	if (info->attrs[NL80211_ATTR_PEER_AID])
		params.aid = nla_get_u16(info->attrs[NL80211_ATTR_PEER_AID]);
	else
		params.aid = nla_get_u16(info->attrs[NL80211_ATTR_STA_AID]);
	if (info->attrs[NL80211_ATTR_STA_CAPABILITY]) {
		params.capability = nla_get_u16(info->attrs[NL80211_ATTR_STA_CAPABILITY]);
		params.sta_modify_mask |= STATION_PARAM_APPLY_CAPABILITY;
	}
	if (info->attrs[NL80211_ATTR_STA_EXT_CAPABILITY]) {
		params.ext_capab = nla_data(info->attrs[NL80211_ATTR_STA_EXT_CAPABILITY]);
		params.ext_capab_len =
			(u8)nla_len(info->attrs[NL80211_ATTR_STA_EXT_CAPABILITY]);
	}
	nl80211_sta_link_capas(info, &params);
	if (info->attrs[NL80211_ATTR_STA_PLINK_ACTION])
		params.plink_action =
			nla_get_u8(info->attrs[NL80211_ATTR_STA_PLINK_ACTION]);
	if (info->attrs[NL80211_ATTR_AIRTIME_WEIGHT])
		params.airtime_weight =
			nla_get_u16(info->attrs[NL80211_ATTR_AIRTIME_WEIGHT]);
	if (params.airtime_weight &&
	    !wiphy_ext_feature_isset(&rdev->wiphy,
				     NL80211_EXT_FEATURE_AIRTIME_FAIRNESS))
		return -EOPNOTSUPP;
	err = nl80211_parse_sta_wme(info, &params);
	if (err)
		return err;
	if (parse_station_flags(info, wdev->iftype, &params))
		return -EINVAL;
	/* HT/VHT requires QoS, but if we don't have that just ignore
	 * HT/VHT capabilities -- this is how the device handles them */
	if (!(params.sta_flags_set & BIT(NL80211_STA_FLAG_WME))) {
		params.link_sta_params.ht_capa = NULL;
		params.link_sta_params.vht_capa = NULL;
		/* HE and EHT require WME */
		if (params.link_sta_params.he_capa_len ||
		    params.link_sta_params.he_6ghz_capa ||
		    params.link_sta_params.eht_capa_len)
			return -EINVAL;
	}
	/* Ensure that HT/VHT capabilities are not set for 6 GHz HE STA */
	if (params.link_sta_params.he_6ghz_capa &&
	    (params.link_sta_params.ht_capa || params.link_sta_params.vht_capa))
		return -EINVAL;
	/* When you run into this, adjust the code below for the new flag */
	BUILD_BUG_ON(NL80211_STA_FLAG_MAX != 8);
	switch (wdev->iftype) {
	case NL80211_IFTYPE_AP:
	case NL80211_IFTYPE_AP_VLAN:
	case NL80211_IFTYPE_P2P_GO:
		/* ignore WME attributes if iface/sta is not capable */
		if (!(rdev->wiphy.flags & WIPHY_FLAG_AP_UAPSD) ||
		    !(params.sta_flags_set & BIT(NL80211_STA_FLAG_WME)))
			params.sta_modify_mask &= ~STATION_PARAM_APPLY_UAPSD;
		/* TDLS peers cannot be added */
		if ((params.sta_flags_set & BIT(NL80211_STA_FLAG_TDLS_PEER)) ||
		    info->attrs[NL80211_ATTR_PEER_AID])
			return -EINVAL;
		/* but don't bother the driver with it */
		params.sta_flags_mask &= ~BIT(NL80211_STA_FLAG_TDLS_PEER);
		/* allow authenticated/associated only if driver handles it */
		if (!(rdev->wiphy.features & NL80211_FEATURE_FULL_AP_CLIENT_STATE) &&
		    params.sta_flags_mask & auth_assoc)
			return -EINVAL;
		if (!wiphy_ext_feature_isset(&rdev->wiphy,
					     NL80211_EXT_FEATURE_SPP_AMSDU_SUPPORT) &&
		    params.sta_flags_mask & BIT(NL80211_STA_FLAG_SPP_AMSDU))
			return -EINVAL;
		/* Older userspace, or userspace wanting to be compatible with
		 * !NL80211_FEATURE_FULL_AP_CLIENT_STATE, will not set the auth
		 * and assoc flags in the mask, but assumes the station will be
		 * added as associated anyway since this was the required driver
		 * behaviour before NL80211_FEATURE_FULL_AP_CLIENT_STATE was
		 * introduced.  In order to not bother drivers with this quirk
		 * in the API, set the flags in both the mask and set for new
		 * stations in this case. */
		if (!(params.sta_flags_mask & auth_assoc)) {
			params.sta_flags_mask |= auth_assoc;
			params.sta_flags_set |= auth_assoc;
		}
		/* must be last in here for error handling */
		params.vlan = get_vlan(info, rdev);
		if (IS_ERR(params.vlan))
			return (int)PTR_ERR(params.vlan);
		break;
	case NL80211_IFTYPE_MESH_POINT:
		/* ignore uAPSD data */
		params.sta_modify_mask &= ~STATION_PARAM_APPLY_UAPSD;
		/* associated is disallowed */
		if (params.sta_flags_mask & BIT(NL80211_STA_FLAG_ASSOCIATED))
			return -EINVAL;
		/* TDLS peers cannot be added */
		if ((params.sta_flags_set & BIT(NL80211_STA_FLAG_TDLS_PEER)) ||
		    info->attrs[NL80211_ATTR_PEER_AID])
			return -EINVAL;
		break;
	case NL80211_IFTYPE_STATION:
	case NL80211_IFTYPE_P2P_CLIENT:
		/* ignore uAPSD data */
		params.sta_modify_mask &= ~STATION_PARAM_APPLY_UAPSD;
		/* these are disallowed */
		if (params.sta_flags_mask & (BIT(NL80211_STA_FLAG_ASSOCIATED) |
					     BIT(NL80211_STA_FLAG_AUTHENTICATED)))
			return -EINVAL;
		/* Only TDLS peers can be added */
		if (!(params.sta_flags_set & BIT(NL80211_STA_FLAG_TDLS_PEER)))
			return -EINVAL;
		/* Can only add if TDLS ... */
		if (!(rdev->wiphy.flags & WIPHY_FLAG_SUPPORTS_TDLS))
			return -EOPNOTSUPP;
		/* ... with external setup is supported */
		if (!(rdev->wiphy.flags & WIPHY_FLAG_TDLS_EXTERNAL_SETUP))
			return -EOPNOTSUPP;
		/* Older wpa_supplicant versions always mark the TDLS peer as
		 * authorized, but it shouldn't yet be. */
		params.sta_flags_mask &= ~BIT(NL80211_STA_FLAG_AUTHORIZED);
		break;
	default:
		return -EOPNOTSUPP;
	}
	/* be aware of params.vlan when changing code here */
	err = rdev->ops->add_station(&rdev->wiphy, wdev, mac_addr, &params);
	if (params.vlan)
		dev_put(params.vlan);
	return err;
}

int nl80211_del_station(sk_buff_t *skb, struct genl_info *info)
{
	struct cfg80211_registered_device *rdev = info->user_ptr[0];
	struct net_device *dev = info->user_ptr[1];
	struct station_del_parameters params;
	int link_id = nl80211_link_id_or_invalid(info->attrs);

	(void)skb;
	memset(&params, 0, sizeof(params));
	if (info->attrs[NL80211_ATTR_MAC])
		params.mac = nla_data(info->attrs[NL80211_ATTR_MAC]);
	switch (dev->ieee80211_ptr->iftype) {
	case NL80211_IFTYPE_AP:
	case NL80211_IFTYPE_AP_VLAN:
	case NL80211_IFTYPE_MESH_POINT:
	case NL80211_IFTYPE_P2P_GO:
		/* always accept these */
		break;
	case NL80211_IFTYPE_ADHOC:
		/* conditionally accept */
		if (wiphy_ext_feature_isset(&rdev->wiphy,
					    NL80211_EXT_FEATURE_DEL_IBSS_STA))
			break;
		return -EINVAL;
	default:
		return -EINVAL;
	}
	if (!rdev->ops->del_station)
		return -EOPNOTSUPP;
	if (info->attrs[NL80211_ATTR_MGMT_SUBTYPE]) {
		params.subtype = nla_get_u8(info->attrs[NL80211_ATTR_MGMT_SUBTYPE]);
		if (params.subtype != IEEE80211_STYPE_DISASSOC >> 4 &&
		    params.subtype != IEEE80211_STYPE_DEAUTH >> 4)
			return -EINVAL;
	} else {
		/* Default to Deauthentication frame */
		params.subtype = IEEE80211_STYPE_DEAUTH >> 4;
	}
	if (info->attrs[NL80211_ATTR_REASON_CODE]) {
		params.reason_code = nla_get_u16(info->attrs[NL80211_ATTR_REASON_CODE]);
		if (params.reason_code == 0)
			return -EINVAL; /* 0 is reserved */
	} else {
		/* Default to reason code 2 */
		params.reason_code = WLAN_REASON_PREV_AUTH_NOT_VALID;
	}
	params.link_id = link_id;
	return rdev->ops->del_station(&rdev->wiphy, dev->ieee80211_ptr, &params);
}

/* ===========================================================================
 * Access point
 * ======================================================================== */

static int nl80211_parse_beacon(struct cfg80211_registered_device *rdev,
				struct nlattr *attrs[],
				struct cfg80211_beacon_data *bcn,
				struct netlink_ext_ack *extack)
{
	bool haveinfo = false;

	(void)rdev;
	memset(bcn, 0, sizeof(*bcn));
	bcn->link_id = (unsigned int)nl80211_link_id(attrs);
	if (attrs[NL80211_ATTR_BEACON_HEAD]) {
		struct ieee80211_mgmt *mgmt;
		size_t fixed = offsetof(struct ieee80211_mgmt, u.beacon.variable);

		bcn->head = nla_data(attrs[NL80211_ATTR_BEACON_HEAD]);
		bcn->head_len = nla_len(attrs[NL80211_ATTR_BEACON_HEAD]);
		if (!bcn->head_len || bcn->head_len < fixed) {
			NL_SET_ERR_MSG_ATTR(extack, attrs[NL80211_ATTR_BEACON_HEAD],
					    "beacon head too short");
			return -EINVAL;
		}
		mgmt = (struct ieee80211_mgmt *)bcn->head;
		if (!ieee80211_is_beacon(mgmt->frame_control)) {
			NL_SET_ERR_MSG(extack, "head is not a beacon");
			return -EINVAL;
		}
		{
			const struct element *elem;
			const u8 *ies = bcn->head + fixed;
			size_t len = bcn->head_len - fixed;

			for_each_element(elem, ies, len)
				;
			if (!for_each_element_completed(elem, ies, len)) {
				NL_SET_ERR_MSG(extack, "malformed beacon head");
				return -EINVAL;
			}
		}
		haveinfo = true;
	}
	if (attrs[NL80211_ATTR_BEACON_TAIL]) {
		if (!ies_ok(attrs[NL80211_ATTR_BEACON_TAIL]))
			return -EINVAL;
		bcn->tail = nla_data(attrs[NL80211_ATTR_BEACON_TAIL]);
		bcn->tail_len = nla_len(attrs[NL80211_ATTR_BEACON_TAIL]);
		haveinfo = true;
	}
	if (!haveinfo)
		return -EINVAL;
	if (attrs[NL80211_ATTR_IE]) {
		if (!ies_ok(attrs[NL80211_ATTR_IE]))
			return -EINVAL;
		bcn->beacon_ies = nla_data(attrs[NL80211_ATTR_IE]);
		bcn->beacon_ies_len = nla_len(attrs[NL80211_ATTR_IE]);
	}
	if (attrs[NL80211_ATTR_IE_PROBE_RESP]) {
		if (!ies_ok(attrs[NL80211_ATTR_IE_PROBE_RESP]))
			return -EINVAL;
		bcn->proberesp_ies = nla_data(attrs[NL80211_ATTR_IE_PROBE_RESP]);
		bcn->proberesp_ies_len = nla_len(attrs[NL80211_ATTR_IE_PROBE_RESP]);
	}
	if (attrs[NL80211_ATTR_IE_ASSOC_RESP]) {
		if (!ies_ok(attrs[NL80211_ATTR_IE_ASSOC_RESP]))
			return -EINVAL;
		bcn->assocresp_ies = nla_data(attrs[NL80211_ATTR_IE_ASSOC_RESP]);
		bcn->assocresp_ies_len = nla_len(attrs[NL80211_ATTR_IE_ASSOC_RESP]);
	}
	if (attrs[NL80211_ATTR_PROBE_RESP]) {
		bcn->probe_resp = nla_data(attrs[NL80211_ATTR_PROBE_RESP]);
		bcn->probe_resp_len = nla_len(attrs[NL80211_ATTR_PROBE_RESP]);
	}
	bcn->ftm_responder = -1;
	return 0;
}

/* The operation elements of the beacon (HT/VHT/HE/EHT) for the driver. */
static void nl80211_calculate_ap_params(struct cfg80211_ap_settings *params)
{
	const struct cfg80211_beacon_data *bcn = &params->beacon;
	size_t ies_len = bcn->tail_len;
	const u8 *ies = bcn->tail;
	const struct element *cap;

	cap = cfg80211_find_elem(WLAN_EID_HT_CAPABILITY, ies, (int)ies_len);
	if (cap && cap->datalen >= sizeof(*params->ht_cap))
		params->ht_cap = (void *)cap->data;
	cap = cfg80211_find_elem(WLAN_EID_VHT_CAPABILITY, ies, (int)ies_len);
	if (cap && cap->datalen >= sizeof(*params->vht_cap))
		params->vht_cap = (void *)cap->data;
	cap = cfg80211_find_ext_elem(WLAN_EID_EXT_HE_CAPABILITY, ies, (int)ies_len);
	if (cap && cap->datalen >= sizeof(*params->he_cap) + 1)
		params->he_cap = (void *)(cap->data + 1);
	cap = cfg80211_find_ext_elem(WLAN_EID_EXT_EHT_CAPABILITY, ies, (int)ies_len);
	if (cap && cap->datalen >= sizeof(*params->eht_cap) + 1)
		params->eht_cap = (void *)(cap->data + 1);
	cap = cfg80211_find_elem(WLAN_EID_HT_OPERATION, ies, (int)ies_len);
	if (cap && cap->datalen >= sizeof(*params->beacon.ht_oper))
		params->beacon.ht_oper = (void *)cap->data;
	cap = cfg80211_find_elem(WLAN_EID_VHT_OPERATION, ies, (int)ies_len);
	if (cap && cap->datalen >= sizeof(*params->beacon.vht_oper))
		params->beacon.vht_oper = (void *)cap->data;
	cap = cfg80211_find_ext_elem(WLAN_EID_EXT_HE_OPERATION, ies, (int)ies_len);
	if (cap && cap->datalen >= sizeof(*params->beacon.he_oper) + 1)
		params->beacon.he_oper = (void *)(cap->data + 1);
}

static bool nl80211_get_ap_channel(struct cfg80211_registered_device *rdev,
				   struct cfg80211_ap_settings *params)
{
	struct wireless_dev *wdev;

	list_for_each_entry(wdev, &rdev->wiphy.wdev_list, list) {
		if (wdev->iftype != NL80211_IFTYPE_AP &&
		    wdev->iftype != NL80211_IFTYPE_P2P_GO)
			continue;
		if (!wdev->u.ap.preset_chandef.chan)
			continue;
		params->chandef = wdev->u.ap.preset_chandef;
		return true;
	}
	return false;
}

int nl80211_start_ap(sk_buff_t *skb, struct genl_info *info)
{
	struct cfg80211_registered_device *rdev = info->user_ptr[0];
	unsigned int link_id = (unsigned int)nl80211_link_id(info->attrs);
	struct net_device *dev = info->user_ptr[1];
	struct wireless_dev *wdev = dev->ieee80211_ptr;
	struct cfg80211_ap_settings *params;
	int err;

	(void)skb;
	if (dev->ieee80211_ptr->iftype != NL80211_IFTYPE_AP &&
	    dev->ieee80211_ptr->iftype != NL80211_IFTYPE_P2P_GO)
		return -EOPNOTSUPP;
	if (!rdev->ops->start_ap)
		return -EOPNOTSUPP;
	if (wdev->links[link_id].ap.beacon_interval)
		return -EALREADY;
	/* these are required for START_AP */
	if (!info->attrs[NL80211_ATTR_BEACON_INTERVAL] ||
	    !info->attrs[NL80211_ATTR_DTIM_PERIOD] ||
	    !info->attrs[NL80211_ATTR_BEACON_HEAD])
		return -EINVAL;
	params = kzalloc(sizeof(*params), GFP_KERNEL);
	if (!params)
		return -ENOMEM;
	err = nl80211_parse_beacon(rdev, info->attrs, &params->beacon,
				   info->extack);
	if (err)
		goto out;
	params->beacon_interval =
		(int)nla_get_u32(info->attrs[NL80211_ATTR_BEACON_INTERVAL]);
	params->dtim_period = (int)nla_get_u32(info->attrs[NL80211_ATTR_DTIM_PERIOD]);
	err = cfg80211_validate_beacon_int(rdev, dev->ieee80211_ptr->iftype,
					   (u32)params->beacon_interval);
	if (err)
		goto out;
	/* the SSID is in the beacon (possibly hidden): user space gives it
	 * apart */
	if (info->attrs[NL80211_ATTR_SSID]) {
		params->ssid = nla_data(info->attrs[NL80211_ATTR_SSID]);
		params->ssid_len = nla_len(info->attrs[NL80211_ATTR_SSID]);
		if (params->ssid_len == 0) {
			err = -EINVAL;
			goto out;
		}
		if (wdev->u.ap.ssid_len &&
		    (wdev->u.ap.ssid_len != params->ssid_len ||
		     memcmp(wdev->u.ap.ssid, params->ssid, params->ssid_len))) {
			/* require identical SSID for MLO */
			err = -EINVAL;
			goto out;
		}
	} else if (wdev->valid_links) {
		/* require SSID for MLO */
		err = -EINVAL;
		goto out;
	}
	if (info->attrs[NL80211_ATTR_HIDDEN_SSID])
		params->hidden_ssid = nla_get_u32(info->attrs[NL80211_ATTR_HIDDEN_SSID]);
	params->privacy = !!info->attrs[NL80211_ATTR_PRIVACY];
	if (info->attrs[NL80211_ATTR_AUTH_TYPE]) {
		params->auth_type = nla_get_u32(info->attrs[NL80211_ATTR_AUTH_TYPE]);
		if (!nl80211_valid_auth_type(rdev, params->auth_type,
					     NL80211_CMD_START_AP)) {
			err = -EINVAL;
			goto out;
		}
	} else {
		params->auth_type = NL80211_AUTHTYPE_AUTOMATIC;
	}
	err = nl80211_crypto_settings(rdev, info, &params->crypto,
				      NL80211_MAX_NR_CIPHER_SUITES);
	if (err)
		goto out;
	if (info->attrs[NL80211_ATTR_INACTIVITY_TIMEOUT]) {
		if (!(rdev->wiphy.features & NL80211_FEATURE_INACTIVITY_TIMER)) {
			err = -EOPNOTSUPP;
			goto out;
		}
		params->inactivity_timeout =
			nla_get_u16(info->attrs[NL80211_ATTR_INACTIVITY_TIMEOUT]);
	}
	if (info->attrs[NL80211_ATTR_P2P_CTWINDOW]) {
		if (dev->ieee80211_ptr->iftype != NL80211_IFTYPE_P2P_GO) {
			err = -EINVAL;
			goto out;
		}
		params->p2p_ctwindow = nla_get_u8(info->attrs[NL80211_ATTR_P2P_CTWINDOW]);
		if (params->p2p_ctwindow != 0 &&
		    !(rdev->wiphy.features & NL80211_FEATURE_P2P_GO_CTWIN)) {
			err = -EINVAL;
			goto out;
		}
	}
	if (info->attrs[NL80211_ATTR_P2P_OPPPS]) {
		u8 tmp;

		if (dev->ieee80211_ptr->iftype != NL80211_IFTYPE_P2P_GO) {
			err = -EINVAL;
			goto out;
		}
		tmp = nla_get_u8(info->attrs[NL80211_ATTR_P2P_OPPPS]);
		params->p2p_opp_ps = tmp;
		if (params->p2p_opp_ps != 0 &&
		    !(rdev->wiphy.features & NL80211_FEATURE_P2P_GO_OPPPS)) {
			err = -EINVAL;
			goto out;
		}
	}
	if (info->attrs[NL80211_ATTR_WIPHY_FREQ]) {
		err = nl80211_parse_chandef(rdev, info, &params->chandef);
		if (err)
			goto out;
	} else if (wdev->valid_links) {
		/* with MLD need to specify the channel configuration */
		err = -EINVAL;
		goto out;
	} else if (wdev->u.ap.preset_chandef.chan) {
		params->chandef = wdev->u.ap.preset_chandef;
	} else if (!nl80211_get_ap_channel(rdev, params)) {
		err = -EINVAL;
		goto out;
	}
	if (!cfg80211_reg_can_beacon_int(&rdev->wiphy, &params->chandef,
					 wdev->iftype, true)) {
		err = -EINVAL;
		goto out;
	}
	if (info->attrs[NL80211_ATTR_SMPS_MODE]) {
		/* the SMPS mode is the driver's own choice here */
		u8 smps = nla_get_u8(info->attrs[NL80211_ATTR_SMPS_MODE]);

		if (smps > NL80211_SMPS_DYNAMIC) {
			err = -EINVAL;
			goto out;
		}
	}
	params->pbss = nla_get_flag(info->attrs[NL80211_ATTR_PBSS]);
	if (params->pbss && !rdev->wiphy.bands[NL80211_BAND_60GHZ]) {
		err = -EOPNOTSUPP;
		goto out;
	}
	params->twt_responder = nla_get_flag(info->attrs[NL80211_ATTR_TWT_RESPONDER]);
	if (info->attrs[NL80211_ATTR_AP_SETTINGS_FLAGS])
		params->flags = nla_get_u32(info->attrs[NL80211_ATTR_AP_SETTINGS_FLAGS]);
	else if (info->attrs[NL80211_ATTR_EXTERNAL_AUTH_SUPPORT])
		params->flags |= NL80211_AP_SETTINGS_EXTERNAL_AUTH_SUPPORT;
	if (params->crypto.control_port_over_nl80211 &&
	    (!info->attrs[NL80211_ATTR_SOCKET_OWNER] ||
	     !rdev->ops->tx_control_port)) {
		err = -EOPNOTSUPP;
		goto out;
	}
	nl80211_calculate_ap_params(params);
	if (info->attrs[NL80211_ATTR_EXTERNAL_AUTH_SUPPORT])
		params->flags |= NL80211_AP_SETTINGS_EXTERNAL_AUTH_SUPPORT;
	err = rdev->ops->start_ap(&rdev->wiphy, dev, params);
	if (!err) {
		wdev->links[link_id].ap.beacon_interval =
			(unsigned int)params->beacon_interval;
		wdev->links[link_id].ap.chandef = params->chandef;
		wdev->u.ap.ssid_len = (u8)params->ssid_len;
		memcpy(wdev->u.ap.ssid, params->ssid, params->ssid_len);
		if (info->attrs[NL80211_ATTR_SOCKET_OWNER])
			wdev->conn_owner_nlportid = info->snd_portid;
		nl80211_send_ap_started(wdev, link_id);
	}
out:
	kfree(params);
	return err;
}

int nl80211_set_beacon(sk_buff_t *skb, struct genl_info *info)
{
	struct cfg80211_registered_device *rdev = info->user_ptr[0];
	unsigned int link_id = (unsigned int)nl80211_link_id(info->attrs);
	struct net_device *dev = info->user_ptr[1];
	struct wireless_dev *wdev = dev->ieee80211_ptr;
	struct cfg80211_ap_update *params;
	int err;

	(void)skb;
	if (dev->ieee80211_ptr->iftype != NL80211_IFTYPE_AP &&
	    dev->ieee80211_ptr->iftype != NL80211_IFTYPE_P2P_GO)
		return -EOPNOTSUPP;
	if (!rdev->ops->change_beacon)
		return -EOPNOTSUPP;
	if (!wdev->links[link_id].ap.beacon_interval)
		return -EINVAL;
	params = kzalloc(sizeof(*params), GFP_KERNEL);
	if (!params)
		return -ENOMEM;
	err = nl80211_parse_beacon(rdev, info->attrs, &params->beacon,
				   info->extack);
	if (!err)
		err = rdev->ops->change_beacon(&rdev->wiphy, dev, params);
	kfree(params);
	return err;
}

int cfg80211_stop_ap(struct cfg80211_registered_device *rdev,
		     struct net_device *dev, int link_id, bool notify)
{
	struct wireless_dev *wdev = dev->ieee80211_ptr;
	int err;

	lockdep_assert_wiphy(wdev->wiphy);
	if (!rdev->ops->stop_ap)
		return -EOPNOTSUPP;
	if (dev->ieee80211_ptr->iftype != NL80211_IFTYPE_AP &&
	    dev->ieee80211_ptr->iftype != NL80211_IFTYPE_P2P_GO)
		return -EOPNOTSUPP;
	if (link_id < 0)
		link_id = 0;
	if (link_id >= IEEE80211_MLD_MAX_NUM_LINKS)
		return -EINVAL;
	if (!wdev->links[link_id].ap.beacon_interval)
		return -ENOENT;
	err = rdev->ops->stop_ap(&rdev->wiphy, dev, (unsigned int)link_id);
	if (!err) {
		wdev->conn_owner_nlportid = 0;
		wdev->links[link_id].ap.beacon_interval = 0;
		memset(&wdev->links[link_id].ap.chandef, 0,
		       sizeof(wdev->links[link_id].ap.chandef));
		wdev->u.ap.ssid_len = 0;
		if (rdev->ops->set_qos_map)
			(void)rdev->ops->set_qos_map(&rdev->wiphy, dev, NULL);
		if (notify)
			nl80211_send_ap_stopped(wdev, (unsigned int)link_id);
		/* should be no stations any more */
		cfg80211_schedule_channels_check(wdev);
	}
	return err;
}

int nl80211_stop_ap(sk_buff_t *skb, struct genl_info *info)
{
	struct cfg80211_registered_device *rdev = info->user_ptr[0];
	unsigned int link_id = (unsigned int)nl80211_link_id(info->attrs);
	struct net_device *dev = info->user_ptr[1];

	(void)skb;
	return cfg80211_stop_ap(rdev, dev, (int)link_id, false);
}

int nl80211_set_bss(sk_buff_t *skb, struct genl_info *info)
{
	struct cfg80211_registered_device *rdev = info->user_ptr[0];
	struct net_device *dev = info->user_ptr[1];
	struct wireless_dev *wdev = dev->ieee80211_ptr;
	struct bss_parameters params;

	(void)skb;
	memset(&params, 0, sizeof(params));
	params.link_id = nl80211_link_id_or_invalid(info->attrs);
	/* default to not changing parameters */
	params.use_cts_prot = -1;
	params.use_short_preamble = -1;
	params.use_short_slot_time = -1;
	params.ap_isolate = -1;
	params.ht_opmode = -1;
	params.p2p_ctwindow = -1;
	params.p2p_opp_ps = -1;
	if (info->attrs[NL80211_ATTR_BSS_CTS_PROT])
		params.use_cts_prot = nla_get_u8(info->attrs[NL80211_ATTR_BSS_CTS_PROT]);
	if (info->attrs[NL80211_ATTR_BSS_SHORT_PREAMBLE])
		params.use_short_preamble =
			nla_get_u8(info->attrs[NL80211_ATTR_BSS_SHORT_PREAMBLE]);
	if (info->attrs[NL80211_ATTR_BSS_SHORT_SLOT_TIME])
		params.use_short_slot_time =
			nla_get_u8(info->attrs[NL80211_ATTR_BSS_SHORT_SLOT_TIME]);
	if (info->attrs[NL80211_ATTR_BSS_BASIC_RATES]) {
		params.basic_rates = nla_data(info->attrs[NL80211_ATTR_BSS_BASIC_RATES]);
		params.basic_rates_len =
			(u8)nla_len(info->attrs[NL80211_ATTR_BSS_BASIC_RATES]);
	}
	if (info->attrs[NL80211_ATTR_AP_ISOLATE])
		params.ap_isolate = !!nla_get_u8(info->attrs[NL80211_ATTR_AP_ISOLATE]);
	if (info->attrs[NL80211_ATTR_BSS_HT_OPMODE])
		params.ht_opmode = nla_get_u16(info->attrs[NL80211_ATTR_BSS_HT_OPMODE]);
	if (info->attrs[NL80211_ATTR_P2P_CTWINDOW]) {
		if (dev->ieee80211_ptr->iftype != NL80211_IFTYPE_P2P_GO)
			return -EINVAL;
		params.p2p_ctwindow = (s8)nla_get_u8(info->attrs[NL80211_ATTR_P2P_CTWINDOW]);
		if (params.p2p_ctwindow != 0 &&
		    !(rdev->wiphy.features & NL80211_FEATURE_P2P_GO_CTWIN))
			return -EINVAL;
	}
	if (info->attrs[NL80211_ATTR_P2P_OPPPS]) {
		u8 tmp;

		if (dev->ieee80211_ptr->iftype != NL80211_IFTYPE_P2P_GO)
			return -EINVAL;
		tmp = nla_get_u8(info->attrs[NL80211_ATTR_P2P_OPPPS]);
		params.p2p_opp_ps = (s8)tmp;
		if (params.p2p_opp_ps &&
		    !(rdev->wiphy.features & NL80211_FEATURE_P2P_GO_OPPPS))
			return -EINVAL;
	}
	if (!rdev->ops->change_bss)
		return -EOPNOTSUPP;
	if (dev->ieee80211_ptr->iftype != NL80211_IFTYPE_AP &&
	    dev->ieee80211_ptr->iftype != NL80211_IFTYPE_P2P_GO)
		return -EOPNOTSUPP;
	(void)wdev;
	return rdev->ops->change_bss(&rdev->wiphy, dev, &params);
}

int nl80211_set_mac_acl(sk_buff_t *skb, struct genl_info *info)
{
	struct cfg80211_registered_device *rdev = info->user_ptr[0];
	struct net_device *dev = info->user_ptr[1];
	struct cfg80211_acl_data *acl;
	struct nlattr *attr;
	int n_entries = 0, i = 0, tmp, err;
	u32 acl_policy;

	(void)skb;
	if (dev->ieee80211_ptr->iftype != NL80211_IFTYPE_AP &&
	    dev->ieee80211_ptr->iftype != NL80211_IFTYPE_P2P_GO)
		return -EOPNOTSUPP;
	if (!dev->ieee80211_ptr->links[0].ap.beacon_interval)
		return -EINVAL;
	if (!rdev->ops->set_mac_acl)
		return -EOPNOTSUPP;
	if (!info->attrs[NL80211_ATTR_ACL_POLICY] || !info->attrs[NL80211_ATTR_MAC_ADDRS])
		return -EINVAL;
	acl_policy = nla_get_u32(info->attrs[NL80211_ATTR_ACL_POLICY]);
	if (acl_policy != NL80211_ACL_POLICY_ACCEPT_UNLESS_LISTED &&
	    acl_policy != NL80211_ACL_POLICY_DENY_UNLESS_LISTED)
		return -EINVAL;
	nla_for_each_nested(attr, info->attrs[NL80211_ATTR_MAC_ADDRS], tmp) {
		if (nla_len(attr) != ETH_ALEN)
			return -EINVAL;
		n_entries++;
	}
	if (n_entries > rdev->wiphy.max_acl_mac_addrs)
		return -EOPNOTSUPP;
	acl = kzalloc(struct_size(acl, mac_addrs, n_entries), GFP_KERNEL);
	if (!acl)
		return -ENOMEM;
	acl->n_acl_entries = n_entries;
	nla_for_each_nested(attr, info->attrs[NL80211_ATTR_MAC_ADDRS], tmp) {
		memcpy(acl->mac_addrs[i].addr, nla_data(attr), ETH_ALEN);
		i++;
	}
	acl->acl_policy = acl_policy;
	err = rdev->ops->set_mac_acl(&rdev->wiphy, dev, acl);
	kfree(acl);
	return err;
}

int nl80211_probe_client(sk_buff_t *skb, struct genl_info *info)
{
	struct cfg80211_registered_device *rdev = info->user_ptr[0];
	struct net_device *dev = info->user_ptr[1];
	struct wireless_dev *wdev = dev->ieee80211_ptr;
	sk_buff_t *msg;
	void *hdr;
	const u8 *addr;
	u64 cookie;
	int err;

	(void)skb;
	if (wdev->iftype != NL80211_IFTYPE_AP &&
	    wdev->iftype != NL80211_IFTYPE_P2P_GO)
		return -EOPNOTSUPP;
	if (!info->attrs[NL80211_ATTR_MAC])
		return -EINVAL;
	if (!rdev->ops->probe_peer)
		return -EOPNOTSUPP;
	msg = nlmsg_new(NLMSG_DEFAULT_SIZE, GFP_KERNEL);
	if (!msg)
		return -ENOMEM;
	hdr = nl80211hdr_put(msg, info->snd_portid, info->snd_seq, 0,
			     NL80211_CMD_PROBE_CLIENT);
	if (!hdr) {
		err = -ENOBUFS;
		goto free_msg;
	}
	addr = nla_data(info->attrs[NL80211_ATTR_MAC]);
	cookie = cfg80211_assign_cookie(rdev);
	err = rdev->ops->probe_peer(&rdev->wiphy, dev, addr, cookie);
	if (err)
		goto free_msg;
	if (nla_put_u64_64bit(msg, NL80211_ATTR_COOKIE, cookie, NL80211_ATTR_PAD))
		goto nla_put_failure;
	genlmsg_end(msg, hdr);
	return genlmsg_reply(msg, info);
nla_put_failure:
	err = -ENOBUFS;
free_msg:
	nlmsg_free(msg);
	return err;
}

int nl80211_register_unexpected_frame(sk_buff_t *skb, struct genl_info *info)
{
	struct net_device *dev = info->user_ptr[1];
	struct wireless_dev *wdev = dev->ieee80211_ptr;

	(void)skb;
	if (wdev->iftype != NL80211_IFTYPE_AP &&
	    wdev->iftype != NL80211_IFTYPE_P2P_GO)
		return -EINVAL;
	if (wdev->unexpected_nlportid)
		return -EBUSY;
	wdev->unexpected_nlportid = info->snd_portid;
	return 0;
}

int nl80211_register_beacons(sk_buff_t *skb, struct genl_info *info)
{
	struct cfg80211_registered_device *rdev = info->user_ptr[0];
	struct cfg80211_beacon_registration *reg, *nreg;
	unsigned long flags;
	int rv;

	(void)skb;
	if (!(rdev->wiphy.flags & WIPHY_FLAG_REPORTS_OBSS))
		return -EOPNOTSUPP;
	nreg = kzalloc(sizeof(*nreg), GFP_KERNEL);
	if (!nreg)
		return -ENOMEM;
	/* First, check if already registered. */
	spin_lock_irqsave(&rdev->beacon_registrations_lock, flags);
	list_for_each_entry(reg, &rdev->beacon_registrations, list) {
		if (reg->nlportid == info->snd_portid) {
			rv = -EALREADY;
			goto out_err;
		}
	}
	/* Add it to the list */
	nreg->nlportid = info->snd_portid;
	list_add(&nreg->list, &rdev->beacon_registrations);
	spin_unlock_irqrestore(&rdev->beacon_registrations_lock, flags);
	return 0;
out_err:
	spin_unlock_irqrestore(&rdev->beacon_registrations_lock, flags);
	kfree(nreg);
	return rv;
}

/* ===========================================================================
 * Frames, the control port, remain-on-channel
 * ======================================================================== */

int nl80211_register_mgmt(sk_buff_t *skb, struct genl_info *info)
{
	struct wireless_dev *wdev = info->user_ptr[1];
	u16 frame_type = IEEE80211_FTYPE_MGMT | IEEE80211_STYPE_ACTION;

	(void)skb;
	if (!info->attrs[NL80211_ATTR_FRAME_MATCH])
		return -EINVAL;
	if (info->attrs[NL80211_ATTR_FRAME_TYPE])
		frame_type = nla_get_u16(info->attrs[NL80211_ATTR_FRAME_TYPE]);
	switch (wdev->iftype) {
	case NL80211_IFTYPE_STATION:
	case NL80211_IFTYPE_ADHOC:
	case NL80211_IFTYPE_P2P_CLIENT:
	case NL80211_IFTYPE_AP:
	case NL80211_IFTYPE_AP_VLAN:
	case NL80211_IFTYPE_MESH_POINT:
	case NL80211_IFTYPE_P2P_GO:
	case NL80211_IFTYPE_P2P_DEVICE:
		break;
	case NL80211_IFTYPE_NAN:
		if (!wiphy_ext_feature_isset(wdev->wiphy,
					     NL80211_EXT_FEATURE_SECURE_NAN))
			return -EOPNOTSUPP;
		break;
	default:
		return -EOPNOTSUPP;
	}
	/* not much point in registering if we can't reply */
	if (!wiphy_to_rdev(wdev->wiphy)->ops->mgmt_tx)
		return -EOPNOTSUPP;
	return cfg80211_mlme_register_mgmt(wdev, info->snd_portid, frame_type,
					   nla_data(info->attrs[NL80211_ATTR_FRAME_MATCH]),
					   nla_len(info->attrs[NL80211_ATTR_FRAME_MATCH]),
					   info->attrs[NL80211_ATTR_RECEIVE_MULTICAST],
					   info->extack);
}

int nl80211_tx_mgmt(sk_buff_t *skb, struct genl_info *info)
{
	struct cfg80211_registered_device *rdev = info->user_ptr[0];
	struct wireless_dev *wdev = info->user_ptr[1];
	struct cfg80211_chan_def chandef;
	int err;
	void *hdr = NULL;
	u64 cookie;
	sk_buff_t *msg = NULL;
	struct cfg80211_mgmt_tx_params params = {
		.dont_wait_for_ack = info->attrs[NL80211_ATTR_DONT_WAIT_FOR_ACK],
	};

	(void)skb;
	if (!info->attrs[NL80211_ATTR_FRAME])
		return -EINVAL;
	if (!rdev->ops->mgmt_tx)
		return -EOPNOTSUPP;
	switch (wdev->iftype) {
	case NL80211_IFTYPE_P2P_DEVICE:
		if (!info->attrs[NL80211_ATTR_WIPHY_FREQ])
			return -EINVAL;
		break;
	case NL80211_IFTYPE_STATION:
	case NL80211_IFTYPE_ADHOC:
	case NL80211_IFTYPE_P2P_CLIENT:
	case NL80211_IFTYPE_AP:
	case NL80211_IFTYPE_AP_VLAN:
	case NL80211_IFTYPE_MESH_POINT:
	case NL80211_IFTYPE_P2P_GO:
		break;
	case NL80211_IFTYPE_NAN:
		if (!wiphy_ext_feature_isset(wdev->wiphy,
					     NL80211_EXT_FEATURE_SECURE_NAN))
			return -EOPNOTSUPP;
		break;
	default:
		return -EOPNOTSUPP;
	}
	if (info->attrs[NL80211_ATTR_DURATION]) {
		if (!(rdev->wiphy.flags & WIPHY_FLAG_OFFCHAN_TX))
			return -EINVAL;
		params.wait = nla_get_u32(info->attrs[NL80211_ATTR_DURATION]);
		/* We should wait on the channel for at least a minimum amount
		 * of time (10ms) but no longer than the driver supports. */
		if (params.wait < NL80211_MIN_REMAIN_ON_CHANNEL_TIME ||
		    params.wait > rdev->wiphy.max_remain_on_channel_duration)
			return -EINVAL;
	}
	params.offchan = info->attrs[NL80211_ATTR_OFFCHANNEL_TX_OK];
	if (params.offchan && !(rdev->wiphy.flags & WIPHY_FLAG_OFFCHAN_TX))
		return -EINVAL;
	params.no_cck = nla_get_flag(info->attrs[NL80211_ATTR_TX_NO_CCK_RATE]);
	/* get the channel if any has been specified, otherwise pass NULL to
	 * the driver.  The latter will use the current one */
	chandef.chan = NULL;
	if (info->attrs[NL80211_ATTR_WIPHY_FREQ]) {
		err = nl80211_parse_chandef(rdev, info, &chandef);
		if (err)
			return err;
	}
	if (!chandef.chan && params.offchan)
		return -EINVAL;
	params.link_id = nl80211_link_id_or_invalid(info->attrs);
	if (params.link_id >= 0 &&
	    !(wdev->valid_links & BIT(params.link_id)))
		return -EINVAL;
	params.buf = nla_data(info->attrs[NL80211_ATTR_FRAME]);
	params.len = nla_len(info->attrs[NL80211_ATTR_FRAME]);
	if (info->attrs[NL80211_ATTR_CSA_C_OFFSETS_TX]) {
		int len = nla_len(info->attrs[NL80211_ATTR_CSA_C_OFFSETS_TX]);

		if (len % sizeof(u16))
			return -EINVAL;
		params.n_csa_offsets = len / (int)sizeof(u16);
		params.csa_offsets = nla_data(info->attrs[NL80211_ATTR_CSA_C_OFFSETS_TX]);
		/* check that all the offsets fit the frame */
		for (int i = 0; i < params.n_csa_offsets; i++) {
			if (params.csa_offsets[i] >= params.len)
				return -EINVAL;
		}
	}
	if (!params.dont_wait_for_ack) {
		msg = nlmsg_new(NLMSG_DEFAULT_SIZE, GFP_KERNEL);
		if (!msg)
			return -ENOMEM;
		hdr = nl80211hdr_put(msg, info->snd_portid, info->snd_seq, 0,
				     NL80211_CMD_FRAME);
		if (!hdr) {
			err = -ENOBUFS;
			goto free_msg;
		}
	}
	params.chan = chandef.chan;
	err = cfg80211_mlme_mgmt_tx(rdev, wdev, &params, &cookie);
	if (err)
		goto free_msg;
	if (msg) {
		if (nla_put_u64_64bit(msg, NL80211_ATTR_COOKIE, cookie,
				      NL80211_ATTR_PAD))
			goto nla_put_failure;
		genlmsg_end(msg, hdr);
		return genlmsg_reply(msg, info);
	}
	return 0;
nla_put_failure:
	err = -ENOBUFS;
free_msg:
	nlmsg_free(msg);
	return err;
}

int nl80211_tx_mgmt_cancel_wait(sk_buff_t *skb, struct genl_info *info)
{
	struct cfg80211_registered_device *rdev = info->user_ptr[0];
	struct wireless_dev *wdev = info->user_ptr[1];
	u64 cookie;

	(void)skb;
	if (!info->attrs[NL80211_ATTR_COOKIE])
		return -EINVAL;
	if (!rdev->ops->mgmt_tx_cancel_wait)
		return -EOPNOTSUPP;
	switch (wdev->iftype) {
	case NL80211_IFTYPE_STATION:
	case NL80211_IFTYPE_ADHOC:
	case NL80211_IFTYPE_P2P_CLIENT:
	case NL80211_IFTYPE_AP:
	case NL80211_IFTYPE_AP_VLAN:
	case NL80211_IFTYPE_P2P_GO:
	case NL80211_IFTYPE_P2P_DEVICE:
		break;
	case NL80211_IFTYPE_NAN:
		if (!wiphy_ext_feature_isset(wdev->wiphy,
					     NL80211_EXT_FEATURE_SECURE_NAN))
			return -EOPNOTSUPP;
		break;
	default:
		return -EOPNOTSUPP;
	}
	cookie = nla_get_u64(info->attrs[NL80211_ATTR_COOKIE]);
	return rdev->ops->mgmt_tx_cancel_wait(&rdev->wiphy, wdev, cookie);
}

int nl80211_tx_control_port(sk_buff_t *skb, struct genl_info *info)
{
	struct cfg80211_registered_device *rdev = info->user_ptr[0];
	struct net_device *dev = info->user_ptr[1];
	struct wireless_dev *wdev = dev->ieee80211_ptr;
	const u8 *buf;
	size_t len;
	u8 *dest;
	u16 proto;
	bool noencrypt;
	u64 cookie = 0;
	int link_id;
	int err;

	(void)skb;
	if (!wiphy_ext_feature_isset(&rdev->wiphy,
				     NL80211_EXT_FEATURE_CONTROL_PORT_OVER_NL80211))
		return -EOPNOTSUPP;
	if (!rdev->ops->tx_control_port)
		return -EOPNOTSUPP;
	if (!info->attrs[NL80211_ATTR_FRAME] || !info->attrs[NL80211_ATTR_MAC] ||
	    !info->attrs[NL80211_ATTR_CONTROL_PORT_ETHERTYPE]) {
		GENL_SET_ERR_MSG(info, "Frame, MAC or ethertype missing");
		return -EINVAL;
	}
	switch (wdev->iftype) {
	case NL80211_IFTYPE_AP:
	case NL80211_IFTYPE_P2P_GO:
	case NL80211_IFTYPE_MESH_POINT:
		break;
	case NL80211_IFTYPE_ADHOC:
		if (wdev->u.ibss.current_bss)
			break;
		return -ENOTCONN;
	case NL80211_IFTYPE_STATION:
	case NL80211_IFTYPE_P2P_CLIENT:
		if (wdev->connected)
			break;
		return -ENOTCONN;
	default:
		return -EOPNOTSUPP;
	}
	buf = nla_data(info->attrs[NL80211_ATTR_FRAME]);
	len = nla_len(info->attrs[NL80211_ATTR_FRAME]);
	dest = nla_data(info->attrs[NL80211_ATTR_MAC]);
	proto = nla_get_u16(info->attrs[NL80211_ATTR_CONTROL_PORT_ETHERTYPE]);
	noencrypt = nla_get_flag(info->attrs[NL80211_ATTR_CONTROL_PORT_NO_ENCRYPT]);
	link_id = nl80211_link_id_or_invalid(info->attrs);
	err = rdev->ops->tx_control_port(&rdev->wiphy, dev, buf, len, dest,
					 cpu_to_be16(proto), noencrypt, link_id,
					 cookie = cfg80211_assign_cookie(rdev));
	if (!err && !info->attrs[NL80211_ATTR_DONT_WAIT_FOR_ACK]) {
		sk_buff_t *msg = nlmsg_new(NLMSG_DEFAULT_SIZE, GFP_KERNEL);
		void *hdr;

		if (!msg)
			return 0;
		hdr = nl80211hdr_put(msg, info->snd_portid, info->snd_seq, 0,
				     NL80211_CMD_CONTROL_PORT_FRAME);
		if (!hdr ||
		    nla_put_u64_64bit(msg, NL80211_ATTR_COOKIE, cookie,
				      NL80211_ATTR_PAD)) {
			nlmsg_free(msg);
			return 0;
		}
		genlmsg_end(msg, hdr);
		return genlmsg_reply(msg, info);
	}
	return err;
}

int nl80211_remain_on_channel(sk_buff_t *skb, struct genl_info *info)
{
	struct cfg80211_registered_device *rdev = info->user_ptr[0];
	struct wireless_dev *wdev = info->user_ptr[1];
	struct cfg80211_chan_def chandef;
	unsigned int duration;
	sk_buff_t *msg;
	void *hdr;
	u64 cookie;
	int err;

	(void)skb;
	if (!info->attrs[NL80211_ATTR_WIPHY_FREQ] ||
	    !info->attrs[NL80211_ATTR_DURATION])
		return -EINVAL;
	duration = nla_get_u32(info->attrs[NL80211_ATTR_DURATION]);
	if (!rdev->ops->remain_on_channel ||
	    !(rdev->wiphy.flags & WIPHY_FLAG_HAS_REMAIN_ON_CHANNEL))
		return -EOPNOTSUPP;
	/* We should be on that channel for at least a minimum amount of
	 * time (10ms) but no longer than the driver supports. */
	if (duration < NL80211_MIN_REMAIN_ON_CHANNEL_TIME ||
	    duration > rdev->wiphy.max_remain_on_channel_duration)
		return -EINVAL;
	err = nl80211_parse_chandef(rdev, info, &chandef);
	if (err)
		return err;
	msg = nlmsg_new(NLMSG_DEFAULT_SIZE, GFP_KERNEL);
	if (!msg)
		return -ENOMEM;
	hdr = nl80211hdr_put(msg, info->snd_portid, info->snd_seq, 0,
			     NL80211_CMD_REMAIN_ON_CHANNEL);
	if (!hdr) {
		err = -ENOBUFS;
		goto free_msg;
	}
	cookie = cfg80211_assign_cookie(rdev);
	err = rdev->ops->remain_on_channel(&rdev->wiphy, wdev, chandef.chan,
					   duration, cookie, NULL);
	if (err)
		goto free_msg;
	if (nla_put_u64_64bit(msg, NL80211_ATTR_COOKIE, cookie, NL80211_ATTR_PAD))
		goto nla_put_failure;
	genlmsg_end(msg, hdr);
	return genlmsg_reply(msg, info);
nla_put_failure:
	err = -ENOBUFS;
free_msg:
	nlmsg_free(msg);
	return err;
}

int nl80211_cancel_remain_on_channel(sk_buff_t *skb, struct genl_info *info)
{
	struct cfg80211_registered_device *rdev = info->user_ptr[0];
	struct wireless_dev *wdev = info->user_ptr[1];
	u64 cookie;

	(void)skb;
	if (!info->attrs[NL80211_ATTR_COOKIE])
		return -EINVAL;
	if (!rdev->ops->cancel_remain_on_channel)
		return -EOPNOTSUPP;
	cookie = nla_get_u64(info->attrs[NL80211_ATTR_COOKIE]);
	return rdev->ops->cancel_remain_on_channel(&rdev->wiphy, wdev, cookie);
}

/* ===========================================================================
 * Power save, link quality monitoring, rekey offload
 * ======================================================================== */

int nl80211_set_power_save(sk_buff_t *skb, struct genl_info *info)
{
	struct cfg80211_registered_device *rdev = info->user_ptr[0];
	struct wireless_dev *wdev;
	struct net_device *dev = info->user_ptr[1];
	u8 ps_state;
	bool state;
	int err;

	(void)skb;
	if (!info->attrs[NL80211_ATTR_PS_STATE])
		return -EINVAL;
	ps_state = (u8)nla_get_u32(info->attrs[NL80211_ATTR_PS_STATE]);
	wdev = dev->ieee80211_ptr;
	if (!rdev->ops->set_power_mgmt)
		return -EOPNOTSUPP;
	state = (ps_state == NL80211_PS_ENABLED) ? true : false;
	if (state == wdev->ps)
		return 0;
	err = rdev->ops->set_power_mgmt(wdev->wiphy, dev, state, wdev->ps_timeout);
	if (!err)
		wdev->ps = state;
	return err;
}

int nl80211_get_power_save(sk_buff_t *skb, struct genl_info *info)
{
	struct cfg80211_registered_device *rdev = info->user_ptr[0];
	enum nl80211_ps_state ps_state;
	struct wireless_dev *wdev;
	struct net_device *dev = info->user_ptr[1];
	sk_buff_t *msg;
	void *hdr;

	(void)skb;
	wdev = dev->ieee80211_ptr;
	if (!rdev->ops->set_power_mgmt)
		return -EOPNOTSUPP;
	msg = nlmsg_new(NLMSG_DEFAULT_SIZE, GFP_KERNEL);
	if (!msg)
		return -ENOMEM;
	hdr = nl80211hdr_put(msg, info->snd_portid, info->snd_seq, 0,
			     NL80211_CMD_GET_POWER_SAVE);
	if (!hdr) {
		nlmsg_free(msg);
		return -ENOBUFS;
	}
	ps_state = wdev->ps ? NL80211_PS_ENABLED : NL80211_PS_DISABLED;
	if (nla_put_u32(msg, NL80211_ATTR_PS_STATE, ps_state)) {
		nlmsg_free(msg);
		return -ENOBUFS;
	}
	genlmsg_end(msg, hdr);
	return genlmsg_reply(msg, info);
}

static int nl80211_set_cqm_txe(struct genl_info *info, u32 rate, u32 pkts,
			       u32 intvl)
{
	struct cfg80211_registered_device *rdev = info->user_ptr[0];
	struct net_device *dev = info->user_ptr[1];
	struct wireless_dev *wdev = dev->ieee80211_ptr;

	if (rate > 100 || intvl > NL80211_CQM_TXE_MAX_INTVL)
		return -EINVAL;
	if (!rdev->ops->set_cqm_txe_config)
		return -EOPNOTSUPP;
	if (wdev->iftype != NL80211_IFTYPE_STATION &&
	    wdev->iftype != NL80211_IFTYPE_P2P_CLIENT)
		return -EOPNOTSUPP;
	return rdev->ops->set_cqm_txe_config(wdev->wiphy, dev, rate, pkts, intvl);
}

static int cfg80211_cqm_rssi_update(struct cfg80211_registered_device *rdev,
				    struct net_device *dev,
				    struct cfg80211_cqm_config *cqm_config)
{
	struct wireless_dev *wdev = dev->ieee80211_ptr;
	s32 last, low, high;
	u32 hyst;
	int i, n, low_index;
	int err;

	/* the driver's simple threshold, or the range around the last
	 * level the core computes from several thresholds */
	if (!cqm_config->use_range_api)
		return rdev->ops->set_cqm_rssi_config(&rdev->wiphy, dev,
						      cqm_config->rssi_thresholds[0],
						      cqm_config->rssi_hyst);
	/* if the driver doesn't report the level, ask for it */
	if (!cqm_config->last_rssi_event_value && wdev->links[0].client.current_bss &&
	    rdev->ops->get_station) {
		struct station_info sinfo = {};
		u8 *mac_addr = wdev->links[0].client.current_bss->pub.bssid;

		err = rdev->ops->get_station(&rdev->wiphy, wdev, mac_addr, &sinfo);
		if (err)
			return err;
		cfg80211_sinfo_release_content(&sinfo);
		if (sinfo.filled & BIT_ULL(NL80211_STA_INFO_BEACON_SIGNAL_AVG))
			cqm_config->last_rssi_event_value =
				(s8)sinfo.rx_beacon_signal_avg;
	}
	last = cqm_config->last_rssi_event_value;
	hyst = cqm_config->rssi_hyst;
	n = cqm_config->n_rssi_thresholds;
	for (i = 0; i < n; i++) {
		i = array_index_nospec(i, n);
		if (last < cqm_config->rssi_thresholds[i])
			break;
	}
	low_index = i - 1;
	if (low_index >= 0) {
		low_index = array_index_nospec(low_index, n);
		low = cqm_config->rssi_thresholds[low_index] - (s32)hyst;
	} else {
		low = S32_MIN;
	}
	if (i < n) {
		i = array_index_nospec(i, n);
		high = cqm_config->rssi_thresholds[i] + (s32)hyst - 1;
	} else {
		high = S32_MAX;
	}
	return rdev->ops->set_cqm_rssi_range_config(&rdev->wiphy, dev, low, high);
}

static int nl80211_set_cqm_rssi(struct genl_info *info, const s32 *thresholds,
				u32 n_thresholds, u32 hysteresis)
{
	struct cfg80211_registered_device *rdev = info->user_ptr[0];
	struct cfg80211_cqm_config *cqm_config = NULL, *old;
	struct net_device *dev = info->user_ptr[1];
	struct wireless_dev *wdev = dev->ieee80211_ptr;
	s32 prev = S32_MIN;
	int err;

	/* Check all values negative and sorted */
	for (u32 i = 0; i < n_thresholds; i++) {
		if (thresholds[i] > 0 || thresholds[i] <= prev)
			return -EINVAL;
		prev = thresholds[i];
	}
	if (wdev->iftype != NL80211_IFTYPE_STATION &&
	    wdev->iftype != NL80211_IFTYPE_P2P_CLIENT)
		return -EOPNOTSUPP;
	if (n_thresholds == 1 && thresholds[0] == 0) /* Disabling */
		n_thresholds = 0;
	old = rcu_dereference_protected(wdev->cqm_config, 1);
	/* if already disabled just succeed */
	if (!n_thresholds && !old)
		return 0;
	if (n_thresholds > 1) {
		if (!wiphy_ext_feature_isset(&rdev->wiphy,
					     NL80211_EXT_FEATURE_CQM_RSSI_LIST) ||
		    !rdev->ops->set_cqm_rssi_range_config)
			return -EOPNOTSUPP;
	} else {
		if (!rdev->ops->set_cqm_rssi_config)
			return -EOPNOTSUPP;
	}
	if (n_thresholds) {
		cqm_config = kzalloc(struct_size(cqm_config, rssi_thresholds,
						 n_thresholds),
				     GFP_KERNEL);
		if (!cqm_config)
			return -ENOMEM;
		cqm_config->rssi_hyst = hysteresis;
		cqm_config->n_rssi_thresholds = (int)n_thresholds;
		memcpy(cqm_config->rssi_thresholds, thresholds,
		       flex_array_size(cqm_config, rssi_thresholds, n_thresholds));
		cqm_config->use_range_api = n_thresholds > 1 ||
					    !rdev->ops->set_cqm_rssi_config;
		rcu_assign_pointer(wdev->cqm_config, cqm_config);
		if (cqm_config->use_range_api)
			err = cfg80211_cqm_rssi_update(rdev, dev, cqm_config);
		else
			err = rdev->ops->set_cqm_rssi_config(&rdev->wiphy, dev,
							     thresholds[0],
							     hysteresis);
	} else {
		RCU_INIT_POINTER(wdev->cqm_config, NULL);
		/* if enabled as range also disable via range */
		if (old->use_range_api)
			err = rdev->ops->set_cqm_rssi_range_config(&rdev->wiphy,
								   dev, 0, 0);
		else
			err = rdev->ops->set_cqm_rssi_config(&rdev->wiphy, dev,
							     0, 0);
	}
	if (err) {
		rcu_assign_pointer(wdev->cqm_config, old);
		if (cqm_config)
			kfree_rcu(cqm_config, rcu_head);
	} else if (old) {
		kfree_rcu(old, rcu_head);
	}
	return err;
}

int nl80211_set_cqm(sk_buff_t *skb, struct genl_info *info)
{
	struct nlattr *attrs[NL80211_ATTR_CQM_MAX + 1];
	struct nlattr *cqm;
	int err;

	(void)skb;
	cqm = info->attrs[NL80211_ATTR_CQM];
	if (!cqm)
		return -EINVAL;
	err = nla_parse_nested_deprecated(attrs, NL80211_ATTR_CQM_MAX, cqm,
					  nl80211_attr_cqm_policy, info->extack);
	if (err)
		return err;
	if (attrs[NL80211_ATTR_CQM_RSSI_THOLD] &&
	    attrs[NL80211_ATTR_CQM_RSSI_HYST]) {
		const s32 *thresholds = nla_data(attrs[NL80211_ATTR_CQM_RSSI_THOLD]);
		int len = nla_len(attrs[NL80211_ATTR_CQM_RSSI_THOLD]);
		u32 hysteresis = nla_get_u32(attrs[NL80211_ATTR_CQM_RSSI_HYST]);

		if (len % 4 || len == 0)
			return -EINVAL;
		return nl80211_set_cqm_rssi(info, thresholds, (u32)len / 4,
					    hysteresis);
	}
	if (attrs[NL80211_ATTR_CQM_TXE_RATE] &&
	    attrs[NL80211_ATTR_CQM_TXE_PKTS] &&
	    attrs[NL80211_ATTR_CQM_TXE_INTVL]) {
		u32 rate = nla_get_u32(attrs[NL80211_ATTR_CQM_TXE_RATE]);
		u32 pkts = nla_get_u32(attrs[NL80211_ATTR_CQM_TXE_PKTS]);
		u32 intvl = nla_get_u32(attrs[NL80211_ATTR_CQM_TXE_INTVL]);

		return nl80211_set_cqm_txe(info, rate, pkts, intvl);
	}
	return -EINVAL;
}

/* A new signal level arrived: when the driver offers only a range, the
 * next range follows (wiphy work). */
void cfg80211_cqm_rssi_notify_work(struct wiphy *wiphy, struct wiphy_work *work)
{
	struct wireless_dev *wdev = container_of(work, struct wireless_dev,
						 cqm_rssi_work);
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(wiphy);
	enum nl80211_cqm_rssi_threshold_event rssi_event;
	struct cfg80211_cqm_config *cqm_config;
	s32 rssi_level;

	cqm_config = rcu_dereference_protected(wdev->cqm_config,
					       lockdep_is_held(&wiphy->mtx));
	if (!cqm_config || !wdev->netdev)
		return;
	if (cqm_config->use_range_api)
		cfg80211_cqm_rssi_update(rdev, wdev->netdev, cqm_config);
	rssi_level = cqm_config->last_rssi_event_value;
	rssi_event = cqm_config->last_rssi_event_type;
	cfg80211_send_cqm_rssi(wdev->netdev, rssi_event, rssi_level);
}

int nl80211_set_rekey_data(sk_buff_t *skb, struct genl_info *info)
{
	struct cfg80211_registered_device *rdev = info->user_ptr[0];
	struct net_device *dev = info->user_ptr[1];
	struct wireless_dev *wdev = dev->ieee80211_ptr;
	struct nlattr *tb[NUM_NL80211_REKEY_DATA];
	struct cfg80211_gtk_rekey_data rekey_data = {};
	int err;

	(void)skb;
	if (!info->attrs[NL80211_ATTR_REKEY_DATA])
		return -EINVAL;
	err = nla_parse_nested_deprecated(tb, MAX_NL80211_REKEY_DATA,
					  info->attrs[NL80211_ATTR_REKEY_DATA],
					  nl80211_rekey_policy, info->extack);
	if (err)
		return err;
	if (!tb[NL80211_REKEY_DATA_KEK] || !tb[NL80211_REKEY_DATA_REPLAY_CTR] ||
	    (!wiphy_ext_feature_isset(&rdev->wiphy,
				      NL80211_EXT_FEATURE_FILS_SK_OFFLOAD) &&
	     !wiphy_ext_feature_isset(&rdev->wiphy,
				      NL80211_EXT_FEATURE_EXT_KEY_ID) &&
	     !tb[NL80211_REKEY_DATA_KCK]))
		return -EINVAL;
	if (nla_len(tb[NL80211_REKEY_DATA_KEK]) != NL80211_KEK_LEN &&
	    !(rdev->wiphy.flags & WIPHY_FLAG_SUPPORTS_EXT_KEK_KCK &&
	      nla_len(tb[NL80211_REKEY_DATA_KEK]) == NL80211_KEK_EXT_LEN))
		return -ERANGE;
	if (tb[NL80211_REKEY_DATA_KCK] &&
	    nla_len(tb[NL80211_REKEY_DATA_KCK]) != NL80211_KCK_LEN &&
	    !(rdev->wiphy.flags & WIPHY_FLAG_SUPPORTS_EXT_KEK_KCK &&
	      nla_len(tb[NL80211_REKEY_DATA_KCK]) == NL80211_KCK_EXT_LEN) &&
	    !(rdev->wiphy.flags & WIPHY_FLAG_SUPPORTS_EXT_KCK_32 &&
	      nla_len(tb[NL80211_REKEY_DATA_KCK]) == NL80211_KCK_EXT_LEN_32))
		return -ERANGE;
	rekey_data.kek = nla_data(tb[NL80211_REKEY_DATA_KEK]);
	rekey_data.kck = tb[NL80211_REKEY_DATA_KCK] ?
				 nla_data(tb[NL80211_REKEY_DATA_KCK]) : NULL;
	rekey_data.replay_ctr = nla_data(tb[NL80211_REKEY_DATA_REPLAY_CTR]);
	rekey_data.kek_len = (u8)nla_len(tb[NL80211_REKEY_DATA_KEK]);
	rekey_data.kck_len = tb[NL80211_REKEY_DATA_KCK] ?
				     (u8)nla_len(tb[NL80211_REKEY_DATA_KCK]) : 0;
	if (tb[NL80211_REKEY_DATA_AKM])
		rekey_data.akm = nla_get_u32(tb[NL80211_REKEY_DATA_AKM]);
	if (!wdev->connected)
		return -ENOTCONN;
	if (!rdev->ops->set_rekey_data)
		return -EOPNOTSUPP;
	return rdev->ops->set_rekey_data(&rdev->wiphy, dev, &rekey_data);
}

/* ===========================================================================
 * PMKSA, PMK, external authentication
 * ======================================================================== */

int nl80211_setdel_pmksa(sk_buff_t *skb, struct genl_info *info)
{
	struct cfg80211_registered_device *rdev = info->user_ptr[0];
	int (*rdev_ops)(struct wiphy *wiphy, struct net_device *dev,
			struct cfg80211_pmksa *pmksa) = NULL;
	struct net_device *dev = info->user_ptr[1];
	struct cfg80211_pmksa pmksa;
	bool ap_pmksa_caching_support = false;

	(void)skb;
	memset(&pmksa, 0, sizeof(struct cfg80211_pmksa));
	ap_pmksa_caching_support = wiphy_ext_feature_isset(&rdev->wiphy,
							   NL80211_EXT_FEATURE_AP_PMKSA_CACHING);
	if (!info->attrs[NL80211_ATTR_PMKID])
		return -EINVAL;
	pmksa.pmkid = nla_data(info->attrs[NL80211_ATTR_PMKID]);
	if (info->attrs[NL80211_ATTR_MAC]) {
		pmksa.bssid = nla_data(info->attrs[NL80211_ATTR_MAC]);
	} else if (info->attrs[NL80211_ATTR_SSID] &&
		   info->attrs[NL80211_ATTR_FILS_CACHE_ID] &&
		   info->attrs[NL80211_ATTR_PMK]) {
		pmksa.ssid = nla_data(info->attrs[NL80211_ATTR_SSID]);
		pmksa.ssid_len = nla_len(info->attrs[NL80211_ATTR_SSID]);
		pmksa.cache_id = nla_data(info->attrs[NL80211_ATTR_FILS_CACHE_ID]);
	} else {
		return -EINVAL;
	}
	if (info->attrs[NL80211_ATTR_PMK]) {
		pmksa.pmk = nla_data(info->attrs[NL80211_ATTR_PMK]);
		pmksa.pmk_len = nla_len(info->attrs[NL80211_ATTR_PMK]);
	}
	if (info->attrs[NL80211_ATTR_PMK_LIFETIME])
		pmksa.pmk_lifetime = nla_get_u32(info->attrs[NL80211_ATTR_PMK_LIFETIME]);
	if (info->attrs[NL80211_ATTR_PMK_REAUTH_THRESHOLD])
		pmksa.pmk_reauth_threshold =
			nla_get_u8(info->attrs[NL80211_ATTR_PMK_REAUTH_THRESHOLD]);
	if (dev->ieee80211_ptr->iftype != NL80211_IFTYPE_STATION &&
	    dev->ieee80211_ptr->iftype != NL80211_IFTYPE_P2P_CLIENT &&
	    !((dev->ieee80211_ptr->iftype == NL80211_IFTYPE_AP ||
	       dev->ieee80211_ptr->iftype == NL80211_IFTYPE_P2P_GO) &&
	      ap_pmksa_caching_support))
		return -EOPNOTSUPP;
	switch (info->genlhdr->cmd) {
	case NL80211_CMD_SET_PMKSA:
		rdev_ops = rdev->ops->set_pmksa;
		break;
	case NL80211_CMD_DEL_PMKSA:
		rdev_ops = rdev->ops->del_pmksa;
		break;
	default:
		WARN_ON(1);
		break;
	}
	if (!rdev_ops)
		return -EOPNOTSUPP;
	return rdev_ops(&rdev->wiphy, dev, &pmksa);
}

int nl80211_flush_pmksa(sk_buff_t *skb, struct genl_info *info)
{
	struct cfg80211_registered_device *rdev = info->user_ptr[0];
	struct net_device *dev = info->user_ptr[1];

	(void)skb;
	if (dev->ieee80211_ptr->iftype != NL80211_IFTYPE_STATION &&
	    dev->ieee80211_ptr->iftype != NL80211_IFTYPE_P2P_CLIENT)
		return -EOPNOTSUPP;
	if (!rdev->ops->flush_pmksa)
		return -EOPNOTSUPP;
	return rdev->ops->flush_pmksa(&rdev->wiphy, dev);
}

int nl80211_set_pmk(sk_buff_t *skb, struct genl_info *info)
{
	struct cfg80211_registered_device *rdev = info->user_ptr[0];
	struct net_device *dev = info->user_ptr[1];
	struct wireless_dev *wdev = dev->ieee80211_ptr;
	struct cfg80211_pmk_conf pmk_conf = {};

	(void)skb;
	if (wdev->iftype != NL80211_IFTYPE_STATION &&
	    wdev->iftype != NL80211_IFTYPE_P2P_CLIENT)
		return -EOPNOTSUPP;
	if (!wiphy_ext_feature_isset(&rdev->wiphy,
				     NL80211_EXT_FEATURE_4WAY_HANDSHAKE_STA_1X))
		return -EOPNOTSUPP;
	if (!info->attrs[NL80211_ATTR_MAC] || !info->attrs[NL80211_ATTR_PMK])
		return -EINVAL;
	if (!wdev->connected)
		return -ENOTCONN;
	pmk_conf.aa = nla_data(info->attrs[NL80211_ATTR_MAC]);
	if (memcmp(pmk_conf.aa, wdev->u.client.connected_addr, ETH_ALEN))
		return -EINVAL;
	pmk_conf.pmk = nla_data(info->attrs[NL80211_ATTR_PMK]);
	pmk_conf.pmk_len = (u8)nla_len(info->attrs[NL80211_ATTR_PMK]);
	if (pmk_conf.pmk_len != WLAN_PMK_LEN &&
	    pmk_conf.pmk_len != WLAN_PMK_LEN_SUITE_B_192)
		return -EINVAL;
	if (info->attrs[NL80211_ATTR_PMKR0_NAME])
		pmk_conf.pmk_r0_name = nla_data(info->attrs[NL80211_ATTR_PMKR0_NAME]);
	if (!rdev->ops->set_pmk)
		return -EOPNOTSUPP;
	return rdev->ops->set_pmk(&rdev->wiphy, dev, &pmk_conf);
}

int nl80211_del_pmk(sk_buff_t *skb, struct genl_info *info)
{
	struct cfg80211_registered_device *rdev = info->user_ptr[0];
	struct net_device *dev = info->user_ptr[1];
	struct wireless_dev *wdev = dev->ieee80211_ptr;
	const u8 *aa;

	(void)skb;
	if (wdev->iftype != NL80211_IFTYPE_STATION &&
	    wdev->iftype != NL80211_IFTYPE_P2P_CLIENT)
		return -EOPNOTSUPP;
	if (!wiphy_ext_feature_isset(&rdev->wiphy,
				     NL80211_EXT_FEATURE_4WAY_HANDSHAKE_STA_1X))
		return -EOPNOTSUPP;
	if (!info->attrs[NL80211_ATTR_MAC])
		return -EINVAL;
	aa = nla_data(info->attrs[NL80211_ATTR_MAC]);
	if (!rdev->ops->del_pmk)
		return -EOPNOTSUPP;
	return rdev->ops->del_pmk(&rdev->wiphy, dev, aa);
}

int nl80211_external_auth(sk_buff_t *skb, struct genl_info *info)
{
	struct cfg80211_registered_device *rdev = info->user_ptr[0];
	struct net_device *dev = info->user_ptr[1];
	struct cfg80211_external_auth_params params;

	(void)skb;
	if (!rdev->ops->external_auth)
		return -EOPNOTSUPP;
	if (!info->attrs[NL80211_ATTR_SSID] &&
	    dev->ieee80211_ptr->iftype != NL80211_IFTYPE_AP &&
	    dev->ieee80211_ptr->iftype != NL80211_IFTYPE_P2P_GO)
		return -EINVAL;
	if (!info->attrs[NL80211_ATTR_BSSID])
		return -EINVAL;
	if (!info->attrs[NL80211_ATTR_STATUS_CODE])
		return -EINVAL;
	memset(&params, 0, sizeof(params));
	if (info->attrs[NL80211_ATTR_SSID]) {
		params.ssid.ssid_len = (u8)nla_len(info->attrs[NL80211_ATTR_SSID]);
		if (params.ssid.ssid_len == 0)
			return -EINVAL;
		memcpy(params.ssid.ssid, nla_data(info->attrs[NL80211_ATTR_SSID]),
		       params.ssid.ssid_len);
	}
	memcpy(params.bssid, nla_data(info->attrs[NL80211_ATTR_BSSID]), ETH_ALEN);
	params.status = nla_get_u16(info->attrs[NL80211_ATTR_STATUS_CODE]);
	if (info->attrs[NL80211_ATTR_PMKID])
		params.pmkid = nla_data(info->attrs[NL80211_ATTR_PMKID]);
	if (info->attrs[NL80211_ATTR_MLD_ADDR])
		memcpy(params.mld_addr, nla_data(info->attrs[NL80211_ATTR_MLD_ADDR]),
		       ETH_ALEN);
	return rdev->ops->external_auth(&rdev->wiphy, dev, &params);
}

/* ===========================================================================
 * QoS map, rates, multicast
 * ======================================================================== */

int nl80211_set_qos_map(sk_buff_t *skb, struct genl_info *info)
{
	struct cfg80211_registered_device *rdev = info->user_ptr[0];
	struct cfg80211_qos_map *qos_map = NULL;
	struct net_device *dev = info->user_ptr[1];
	u8 *pos, len, num_des, des_len, des;
	int ret;

	(void)skb;
	if (!rdev->ops->set_qos_map)
		return -EOPNOTSUPP;
	if (info->attrs[NL80211_ATTR_QOS_MAP]) {
		pos = nla_data(info->attrs[NL80211_ATTR_QOS_MAP]);
		len = (u8)nla_len(info->attrs[NL80211_ATTR_QOS_MAP]);
		des_len = len - IEEE80211_QOS_MAP_LEN_MIN;
		if (des_len > IEEE80211_QOS_MAP_MAX_EX * 2)
			return -EINVAL;
		if (des_len % 2)
			return -EINVAL;
		qos_map = kzalloc(sizeof(struct cfg80211_qos_map), GFP_KERNEL);
		if (!qos_map)
			return -ENOMEM;
		num_des = des_len / 2;
		if (num_des) {
			for (des = 0; des < num_des; des++) {
				qos_map->dscp_exception[des].dscp = pos[des * 2];
				qos_map->dscp_exception[des].up = pos[des * 2 + 1];
			}
			pos += des_len;
		}
		qos_map->num_des = num_des;
		memcpy(qos_map->up, pos, IEEE80211_QOS_MAP_LEN_MIN);
	}
	ret = rdev->ops->set_qos_map(&rdev->wiphy, dev, qos_map);
	kfree(qos_map);
	return ret;
}

static int nl80211_parse_tx_bitrate_mask(struct genl_info *info,
					 struct nlattr *attrs[],
					 enum nl80211_attrs attr,
					 struct cfg80211_bitrate_mask *mask,
					 struct net_device *dev)
{
	struct nlattr *tb[NL80211_TXRATE_MAX + 1];
	struct cfg80211_registered_device *rdev = info->user_ptr[0];
	struct wireless_dev *wdev = dev->ieee80211_ptr;
	int rem, i;
	struct nlattr *tx_rates;
	struct ieee80211_supported_band *sband;

	memset(mask, 0, sizeof(*mask));
	/* Default to all rates enabled */
	for (i = 0; i < NUM_NL80211_BANDS; i++) {
		sband = rdev->wiphy.bands[i];
		if (!sband)
			continue;
		mask->control[i].legacy = (1 << sband->n_bitrates) - 1;
		memcpy(mask->control[i].ht_mcs, sband->ht_cap.mcs.rx_mask,
		       sizeof(mask->control[i].ht_mcs));
		if (sband->vht_cap.vht_supported)
			for (int n = 0; n < NL80211_VHT_NSS_MAX; n++)
				mask->control[i].vht_mcs[n] = 0x3ff;
		for (int n = 0; n < NL80211_HE_NSS_MAX; n++)
			mask->control[i].he_mcs[n] = 0xfff;
		for (int n = 0; n < NL80211_EHT_NSS_MAX; n++)
			mask->control[i].eht_mcs[n] = 0x3fff;
	}
	/* if no rates are given set it back to the defaults */
	if (!attrs[attr])
		goto out;
	/* The nested attribute uses enum nl80211_band as the index.  This
	 * maps directly to the enum nl80211_band values used in cfg80211. */
	BUILD_BUG_ON(NL80211_MAX_SUPP_HT_RATES > IEEE80211_HT_MCS_MASK_LEN * 8);
	nla_for_each_nested(tx_rates, attrs[attr], rem) {
		enum nl80211_band band = nla_type(tx_rates);
		int err;

		if (band < 0 || band >= NUM_NL80211_BANDS)
			return -EINVAL;
		sband = rdev->wiphy.bands[band];
		if (sband == NULL)
			return -EINVAL;
		err = nla_parse_nested_deprecated(tb, NL80211_TXRATE_MAX, tx_rates,
						  nl80211_txattr_policy,
						  info->extack);
		if (err)
			return err;
		if (tb[NL80211_TXRATE_LEGACY]) {
			err = ieee80211_get_ratemask(sband,
						     nla_data(tb[NL80211_TXRATE_LEGACY]),
						     nla_len(tb[NL80211_TXRATE_LEGACY]),
						     &mask->control[band].legacy);
			if (err && nla_len(tb[NL80211_TXRATE_LEGACY]))
				return err;
			if (!nla_len(tb[NL80211_TXRATE_LEGACY]))
				mask->control[band].legacy = 0;
		}
		if (tb[NL80211_TXRATE_HT]) {
			const u8 *rates = nla_data(tb[NL80211_TXRATE_HT]);
			int n = nla_len(tb[NL80211_TXRATE_HT]);

			memset(mask->control[band].ht_mcs, 0,
			       sizeof(mask->control[band].ht_mcs));
			for (int j = 0; j < n; j++) {
				u8 ridx = rates[j] / 8, rbit = BIT(rates[j] % 8);

				if (ridx >= IEEE80211_HT_MCS_MASK_LEN ||
				    !(sband->ht_cap.mcs.rx_mask[ridx] & rbit))
					return -EINVAL;
				mask->control[band].ht_mcs[ridx] |= rbit;
			}
		}
		if (tb[NL80211_TXRATE_VHT]) {
			const struct nl80211_txrate_vht *txrate =
				nla_data(tb[NL80211_TXRATE_VHT]);

			for (int n = 0; n < NL80211_VHT_NSS_MAX; n++)
				mask->control[band].vht_mcs[n] = txrate->mcs[n];
		}
		if (tb[NL80211_TXRATE_GI]) {
			mask->control[band].gi = nla_get_u8(tb[NL80211_TXRATE_GI]);
			if (mask->control[band].gi > NL80211_TXRATE_FORCE_LGI)
				return -EINVAL;
		}
		if (tb[NL80211_TXRATE_HE]) {
			const struct nl80211_txrate_he *txrate =
				nla_data(tb[NL80211_TXRATE_HE]);

			for (int n = 0; n < NL80211_HE_NSS_MAX; n++)
				mask->control[band].he_mcs[n] = txrate->mcs[n];
		}
		if (tb[NL80211_TXRATE_HE_GI])
			mask->control[band].he_gi = nla_get_u8(tb[NL80211_TXRATE_HE_GI]);
		if (tb[NL80211_TXRATE_HE_LTF])
			mask->control[band].he_ltf = nla_get_u8(tb[NL80211_TXRATE_HE_LTF]);
		if (mask->control[band].legacy == 0) {
			/* don't allow empty legacy rates if HT, VHT, HE are
			 * not even supported */
			bool any = false;

			for (int n = 0; n < IEEE80211_HT_MCS_MASK_LEN; n++)
				if (mask->control[band].ht_mcs[n])
					any = true;
			for (int n = 0; n < NL80211_VHT_NSS_MAX; n++)
				if (mask->control[band].vht_mcs[n])
					any = true;
			if (!any)
				return -EINVAL;
		}
	}
out:
	(void)wdev;
	return 0;
}

int nl80211_set_tx_bitrate_mask(sk_buff_t *skb, struct genl_info *info)
{
	struct cfg80211_registered_device *rdev = info->user_ptr[0];
	struct cfg80211_bitrate_mask mask;
	unsigned int link_id = (unsigned int)nl80211_link_id(info->attrs);
	struct net_device *dev = info->user_ptr[1];
	int err;

	(void)skb;
	if (!rdev->ops->set_bitrate_mask)
		return -EOPNOTSUPP;
	err = nl80211_parse_tx_bitrate_mask(info, info->attrs,
					    NL80211_ATTR_TX_RATES, &mask, dev);
	if (err)
		return err;
	return rdev->ops->set_bitrate_mask(&rdev->wiphy, dev, link_id, NULL,
					   &mask);
}

int nl80211_set_mcast_rate(sk_buff_t *skb, struct genl_info *info)
{
	struct cfg80211_registered_device *rdev = info->user_ptr[0];
	struct net_device *dev = info->user_ptr[1];
	int mcast_rate[NUM_NL80211_BANDS];
	u32 rate;
	bool found = false;

	(void)skb;
	if (dev->ieee80211_ptr->iftype != NL80211_IFTYPE_ADHOC &&
	    dev->ieee80211_ptr->iftype != NL80211_IFTYPE_MESH_POINT)
		return -EOPNOTSUPP;
	if (!rdev->ops->set_mcast_rate)
		return -EOPNOTSUPP;
	memset(mcast_rate, 0, sizeof(mcast_rate));
	if (!info->attrs[NL80211_ATTR_MCAST_RATE])
		return -EINVAL;
	rate = nla_get_u32(info->attrs[NL80211_ATTR_MCAST_RATE]);
	for (int band = 0; band < NUM_NL80211_BANDS; band++) {
		struct ieee80211_supported_band *sband = rdev->wiphy.bands[band];

		if (!sband)
			continue;
		for (int i = 0; i < sband->n_bitrates; i++) {
			if (sband->bitrates[i].bitrate == (int)rate) {
				mcast_rate[band] = i + 1;
				found = true;
				break;
			}
		}
	}
	if (!found)
		return -EINVAL;
	return rdev->ops->set_mcast_rate(&rdev->wiphy, dev, mcast_rate);
}

int nl80211_set_multicast_to_unicast(sk_buff_t *skb, struct genl_info *info)
{
	struct cfg80211_registered_device *rdev = info->user_ptr[0];
	struct net_device *dev = info->user_ptr[1];
	struct wireless_dev *wdev = dev->ieee80211_ptr;
	const struct nlattr *nla;
	bool enabled;

	(void)skb;
	if (!rdev->ops->set_multicast_to_unicast)
		return -EOPNOTSUPP;
	if (wdev->iftype != NL80211_IFTYPE_AP &&
	    wdev->iftype != NL80211_IFTYPE_P2P_GO)
		return -EOPNOTSUPP;
	nla = info->attrs[NL80211_ATTR_MULTICAST_TO_UNICAST_ENABLED];
	enabled = nla_get_flag(nla);
	return rdev->ops->set_multicast_to_unicast(&rdev->wiphy, dev, enabled);
}

int nl80211_set_noack_map(sk_buff_t *skb, struct genl_info *info)
{
	struct cfg80211_registered_device *rdev = info->user_ptr[0];
	struct net_device *dev = info->user_ptr[1];
	u16 noack_map;

	(void)skb;
	if (!info->attrs[NL80211_ATTR_NOACK_MAP])
		return -EINVAL;
	if (!rdev->ops->set_noack_map)
		return -EOPNOTSUPP;
	noack_map = nla_get_u16(info->attrs[NL80211_ATTR_NOACK_MAP]);
	return rdev->ops->set_noack_map(&rdev->wiphy, dev, noack_map);
}

int nl80211_update_ft_ies(sk_buff_t *skb, struct genl_info *info)
{
	struct cfg80211_registered_device *rdev = info->user_ptr[0];
	struct cfg80211_update_ft_ies_params ft_params;
	struct net_device *dev = info->user_ptr[1];

	(void)skb;
	if (!rdev->ops->update_ft_ies)
		return -EOPNOTSUPP;
	if (!info->attrs[NL80211_ATTR_MDID] || !info->attrs[NL80211_ATTR_IE])
		return -EINVAL;
	if (!ies_ok(info->attrs[NL80211_ATTR_IE]))
		return -EINVAL;
	memset(&ft_params, 0, sizeof(ft_params));
	ft_params.md = nla_get_u16(info->attrs[NL80211_ATTR_MDID]);
	ft_params.ie = nla_data(info->attrs[NL80211_ATTR_IE]);
	ft_params.ie_len = nla_len(info->attrs[NL80211_ATTR_IE]);
	return rdev->ops->update_ft_ies(&rdev->wiphy, dev, &ft_params);
}

int nl80211_crit_protocol_start(sk_buff_t *skb, struct genl_info *info)
{
	struct cfg80211_registered_device *rdev = info->user_ptr[0];
	struct wireless_dev *wdev = info->user_ptr[1];
	enum nl80211_crit_proto_id proto = NL80211_CRIT_PROTO_UNSPEC;
	u16 duration;
	int ret;

	(void)skb;
	if (!rdev->ops->crit_proto_start)
		return -EOPNOTSUPP;
	if (WARN_ON(!rdev->ops->crit_proto_stop))
		return -EINVAL;
	if (rdev->crit_proto_nlportid)
		return -EBUSY;
	/* determine protocol if provided */
	if (info->attrs[NL80211_ATTR_CRIT_PROT_ID])
		proto = nla_get_u16(info->attrs[NL80211_ATTR_CRIT_PROT_ID]);
	if (proto >= NUM_NL80211_CRIT_PROTO)
		return -EINVAL;
	/* timeout must be provided */
	if (!info->attrs[NL80211_ATTR_MAX_CRIT_PROT_DURATION])
		return -EINVAL;
	duration = nla_get_u16(info->attrs[NL80211_ATTR_MAX_CRIT_PROT_DURATION]);
	if (duration > NL80211_CRIT_PROTO_MAX_DURATION)
		return -ERANGE;
	ret = rdev->ops->crit_proto_start(&rdev->wiphy, wdev, proto, duration);
	if (!ret)
		rdev->crit_proto_nlportid = info->snd_portid;
	return ret;
}

int nl80211_crit_protocol_stop(sk_buff_t *skb, struct genl_info *info)
{
	struct cfg80211_registered_device *rdev = info->user_ptr[0];
	struct wireless_dev *wdev = info->user_ptr[1];

	(void)skb;
	if (!rdev->ops->crit_proto_stop)
		return -EOPNOTSUPP;
	if (rdev->crit_proto_nlportid) {
		rdev->crit_proto_nlportid = 0;
		rdev->ops->crit_proto_stop(&rdev->wiphy, wdev);
	}
	return 0;
}

int nl80211_channel_switch(sk_buff_t *skb, struct genl_info *info)
{
	struct cfg80211_registered_device *rdev = info->user_ptr[0];
	struct net_device *dev = info->user_ptr[1];
	struct wireless_dev *wdev = dev->ieee80211_ptr;
	struct cfg80211_csa_settings params;
	struct nlattr **csa_attrs = NULL;
	int err;

	(void)skb;
	if (!rdev->ops->channel_switch ||
	    !(rdev->wiphy.flags & WIPHY_FLAG_HAS_CHANNEL_SWITCH))
		return -EOPNOTSUPP;
	switch (dev->ieee80211_ptr->iftype) {
	case NL80211_IFTYPE_AP:
	case NL80211_IFTYPE_P2P_GO:
		break;
	default:
		/* stations follow their AP; mesh and IBSS are not offered */
		return -EOPNOTSUPP;
	}
	memset(&params, 0, sizeof(params));
	params.beacon_csa.ftm_responder = -1;
	if (!info->attrs[NL80211_ATTR_WIPHY_FREQ] ||
	    !info->attrs[NL80211_ATTR_CH_SWITCH_COUNT])
		return -EINVAL;
	params.count = (u8)nla_get_u32(info->attrs[NL80211_ATTR_CH_SWITCH_COUNT]);
	if (!wdev->links[0].ap.beacon_interval)
		return -ENOTCONN;
	/* the beacon after the switch */
	err = nl80211_parse_beacon(rdev, info->attrs, &params.beacon_after,
				   info->extack);
	if (err)
		return err;
	csa_attrs = kcalloc(NL80211_ATTR_MAX + 1, sizeof(*csa_attrs), GFP_KERNEL);
	if (!csa_attrs)
		return -ENOMEM;
	if (!info->attrs[NL80211_ATTR_CSA_IES]) {
		err = -EINVAL;
		goto free;
	}
	err = nla_parse_nested_deprecated(csa_attrs, NL80211_ATTR_MAX,
					  info->attrs[NL80211_ATTR_CSA_IES],
					  nl80211_policy, info->extack);
	if (err)
		goto free;
	err = nl80211_parse_beacon(rdev, csa_attrs, &params.beacon_csa,
				   info->extack);
	if (err)
		goto free;
	if (!csa_attrs[NL80211_ATTR_CNTDWN_OFFS_BEACON]) {
		err = -EINVAL;
		goto free;
	}
	{
		int len = nla_len(csa_attrs[NL80211_ATTR_CNTDWN_OFFS_BEACON]);

		if (!len || (len % sizeof(u16))) {
			err = -EINVAL;
			goto free;
		}
		params.n_counter_offsets_beacon = (unsigned int)len / sizeof(u16);
		if (rdev->wiphy.max_num_csa_counters &&
		    params.n_counter_offsets_beacon >
			    rdev->wiphy.max_num_csa_counters) {
			err = -EINVAL;
			goto free;
		}
		params.counter_offsets_beacon =
			nla_data(csa_attrs[NL80211_ATTR_CNTDWN_OFFS_BEACON]);
		/* sanity checks - counters should fit and be the same */
		for (unsigned int i = 0; i < params.n_counter_offsets_beacon; i++) {
			u16 offset = params.counter_offsets_beacon[i];

			if (offset >= params.beacon_csa.tail_len) {
				err = -EINVAL;
				goto free;
			}
			if (params.beacon_csa.tail[offset] != params.count) {
				err = -EINVAL;
				goto free;
			}
		}
	}
	if (csa_attrs[NL80211_ATTR_CNTDWN_OFFS_PRESP]) {
		int len = nla_len(csa_attrs[NL80211_ATTR_CNTDWN_OFFS_PRESP]);

		if (!len || (len % sizeof(u16))) {
			err = -EINVAL;
			goto free;
		}
		params.n_counter_offsets_presp = (unsigned int)len / sizeof(u16);
		params.counter_offsets_presp =
			nla_data(csa_attrs[NL80211_ATTR_CNTDWN_OFFS_PRESP]);
		for (unsigned int i = 0; i < params.n_counter_offsets_presp; i++) {
			u16 offset = params.counter_offsets_presp[i];

			if (offset >= params.beacon_csa.probe_resp_len ||
			    params.beacon_csa.probe_resp[offset] != params.count) {
				err = -EINVAL;
				goto free;
			}
		}
	}
	err = nl80211_parse_chandef(rdev, info, &params.chandef);
	if (err)
		goto free;
	if (!cfg80211_reg_can_beacon_int(&rdev->wiphy, &params.chandef,
					 wdev->iftype, true)) {
		err = -EINVAL;
		goto free;
	}
	err = cfg80211_chandef_dfs_required(wdev->wiphy, &params.chandef,
					    wdev->iftype);
	if (err < 0)
		goto free;
	if (err > 0)
		params.radar_required = true;
	if (info->attrs[NL80211_ATTR_CH_SWITCH_BLOCK_TX])
		params.block_tx = true;
	params.link_id = (u8)nl80211_link_id(info->attrs);
	err = rdev->ops->channel_switch(&rdev->wiphy, dev, &params);
free:
	kfree(csa_attrs);
	return err;
}

int nl80211_start_radar_detection(sk_buff_t *skb, struct genl_info *info)
{
	struct cfg80211_registered_device *rdev = info->user_ptr[0];
	struct net_device *dev = info->user_ptr[1];
	struct wireless_dev *wdev = dev->ieee80211_ptr;
	struct cfg80211_chan_def chandef;
	unsigned int link_id = (unsigned int)nl80211_link_id(info->attrs);
	unsigned int cac_time_ms;
	int err;

	(void)skb;
	/* NO_WIPHY_MTX: take it here */
	wiphy_lock(&rdev->wiphy);
	err = nl80211_parse_chandef(rdev, info, &chandef);
	if (err)
		goto unlock;
	if (wdev->links[link_id].cac_started) {
		err = -EBUSY;
		goto unlock;
	}
	err = cfg80211_chandef_dfs_required(wdev->wiphy, &chandef, wdev->iftype);
	if (err < 0)
		goto unlock;
	if (err == 0) {
		err = -EINVAL;
		goto unlock;
	}
	if (!cfg80211_chandef_dfs_usable(wdev->wiphy, &chandef)) {
		err = -EINVAL;
		goto unlock;
	}
	if (!rdev->ops->start_radar_detection) {
		err = -EOPNOTSUPP;
		goto unlock;
	}
	cac_time_ms = cfg80211_chandef_dfs_cac_time(&rdev->wiphy, &chandef);
	if (WARN_ON(!cac_time_ms))
		cac_time_ms = IEEE80211_DFS_MIN_CAC_TIME_MS;
	err = rdev->ops->start_radar_detection(&rdev->wiphy, dev, &chandef,
					       cac_time_ms, (int)link_id);
	if (!err) {
		wdev->links[link_id].ap.chandef = chandef;
		wdev->links[link_id].cac_started = true;
		wdev->links[link_id].cac_start_time = jiffies;
		wdev->links[link_id].cac_time_ms = cac_time_ms;
	}
unlock:
	wiphy_unlock(&rdev->wiphy);
	return err;
}

int nl80211_notify_radar_detection(sk_buff_t *skb, struct genl_info *info)
{
	struct cfg80211_registered_device *rdev = info->user_ptr[0];
	struct net_device *dev = info->user_ptr[1];
	struct wireless_dev *wdev = dev->ieee80211_ptr;
	struct cfg80211_chan_def chandef;
	enum nl80211_dfs_regions dfs_region;
	int err;

	(void)skb;
	dfs_region = reg_get_dfs_region(wdev->wiphy);
	if (dfs_region == NL80211_DFS_UNSET) {
		GENL_SET_ERR_MSG(info, "DFS Region is not set. Unexpected Radar indication");
		return -EINVAL;
	}
	err = nl80211_parse_chandef(rdev, info, &chandef);
	if (err) {
		GENL_SET_ERR_MSG(info, "Unable to extract chandef info");
		return err;
	}
	err = cfg80211_chandef_dfs_required(wdev->wiphy, &chandef, wdev->iftype);
	if (err < 0) {
		GENL_SET_ERR_MSG(info, "chandef is invalid");
		return err;
	}
	if (err == 0) {
		GENL_SET_ERR_MSG(info, "Unexpected Radar indication for chandef/iftype");
		return -EINVAL;
	}
	/* Do not process this notification if radar is already detected
	 * by kernel on this channel, and return success. */
	if (chandef.chan->dfs_state == NL80211_DFS_UNAVAILABLE)
		return 0;
	cfg80211_set_dfs_state(wdev->wiphy, &chandef, NL80211_DFS_UNAVAILABLE);
	nl80211_radar_notify(rdev, &chandef, NL80211_RADAR_DETECTED, NULL,
			     GFP_KERNEL);
	return 0;
}

int nl80211_update_owe_info(sk_buff_t *skb, struct genl_info *info)
{
	struct cfg80211_registered_device *rdev = info->user_ptr[0];
	struct cfg80211_update_owe_info owe_info;
	struct net_device *dev = info->user_ptr[1];

	(void)skb;
	if (!rdev->ops->update_owe_info)
		return -EOPNOTSUPP;
	if (!info->attrs[NL80211_ATTR_STATUS_CODE] ||
	    !info->attrs[NL80211_ATTR_MAC])
		return -EINVAL;
	memset(&owe_info, 0, sizeof(owe_info));
	owe_info.status = nla_get_u16(info->attrs[NL80211_ATTR_STATUS_CODE]);
	nla_memcpy(owe_info.peer, info->attrs[NL80211_ATTR_MAC], ETH_ALEN);
	if (info->attrs[NL80211_ATTR_IE]) {
		if (!ies_ok(info->attrs[NL80211_ATTR_IE]))
			return -EINVAL;
		owe_info.ie = nla_data(info->attrs[NL80211_ATTR_IE]);
		owe_info.ie_len = nla_len(info->attrs[NL80211_ATTR_IE]);
	}
	owe_info.assoc_link_id = -1;
	return rdev->ops->update_owe_info(&rdev->wiphy, dev, &owe_info);
}

/* ===========================================================================
 * Survey, P2P device, test mode, vendor commands
 * ======================================================================== */

static int nl80211_send_survey(sk_buff_t *msg, u32 portid, u32 seq, int flags,
			       struct net_device *dev, bool allchans,
			       struct survey_info *survey)
{
	void *hdr;
	struct nlattr *infoattr;

	/* skip radio stats if userspace didn't request them */
	if (!survey->channel && !allchans)
		return 0;
	hdr = nl80211hdr_put(msg, portid, seq, flags, NL80211_CMD_NEW_SURVEY_RESULTS);
	if (!hdr)
		return -ENOMEM;
	if (nla_put_u32(msg, NL80211_ATTR_IFINDEX, (u32)dev->ifindex))
		goto nla_put_failure;
	infoattr = nla_nest_start_noflag(msg, NL80211_ATTR_SURVEY_INFO);
	if (!infoattr)
		goto nla_put_failure;
	if (survey->channel &&
	    (nla_put_u32(msg, NL80211_SURVEY_INFO_FREQUENCY,
			 survey->channel->center_freq) ||
	     nla_put_u32(msg, NL80211_SURVEY_INFO_FREQUENCY_OFFSET,
			 survey->channel->freq_offset)))
		goto nla_put_failure;
	if ((survey->filled & SURVEY_INFO_NOISE_DBM) &&
	    nla_put_u8(msg, NL80211_SURVEY_INFO_NOISE, (u8)survey->noise))
		goto nla_put_failure;
	if ((survey->filled & SURVEY_INFO_IN_USE) &&
	    nla_put_flag(msg, NL80211_SURVEY_INFO_IN_USE))
		goto nla_put_failure;
	if ((survey->filled & SURVEY_INFO_TIME) &&
	    nla_put_u64_64bit(msg, NL80211_SURVEY_INFO_TIME, survey->time,
			      NL80211_SURVEY_INFO_PAD))
		goto nla_put_failure;
	if ((survey->filled & SURVEY_INFO_TIME_BUSY) &&
	    nla_put_u64_64bit(msg, NL80211_SURVEY_INFO_TIME_BUSY, survey->time_busy,
			      NL80211_SURVEY_INFO_PAD))
		goto nla_put_failure;
	if ((survey->filled & SURVEY_INFO_TIME_EXT_BUSY) &&
	    nla_put_u64_64bit(msg, NL80211_SURVEY_INFO_TIME_EXT_BUSY,
			      survey->time_ext_busy, NL80211_SURVEY_INFO_PAD))
		goto nla_put_failure;
	if ((survey->filled & SURVEY_INFO_TIME_RX) &&
	    nla_put_u64_64bit(msg, NL80211_SURVEY_INFO_TIME_RX, survey->time_rx,
			      NL80211_SURVEY_INFO_PAD))
		goto nla_put_failure;
	if ((survey->filled & SURVEY_INFO_TIME_TX) &&
	    nla_put_u64_64bit(msg, NL80211_SURVEY_INFO_TIME_TX, survey->time_tx,
			      NL80211_SURVEY_INFO_PAD))
		goto nla_put_failure;
	if ((survey->filled & SURVEY_INFO_TIME_SCAN) &&
	    nla_put_u64_64bit(msg, NL80211_SURVEY_INFO_TIME_SCAN, survey->time_scan,
			      NL80211_SURVEY_INFO_PAD))
		goto nla_put_failure;
	if ((survey->filled & SURVEY_INFO_TIME_BSS_RX) &&
	    nla_put_u64_64bit(msg, NL80211_SURVEY_INFO_TIME_BSS_RX,
			      survey->time_bss_rx, NL80211_SURVEY_INFO_PAD))
		goto nla_put_failure;
	nla_nest_end(msg, infoattr);
	genlmsg_end(msg, hdr);
	return 0;
nla_put_failure:
	genlmsg_cancel(msg, hdr);
	return -EMSGSIZE;
}

int nl80211_dump_survey(sk_buff_t *skb, struct netlink_callback *cb)
{
	struct survey_info survey;
	struct cfg80211_registered_device *rdev;
	struct wireless_dev *wdev;
	int survey_idx = (int)cb->args[2];
	const struct genl_info *ginfo = genl_info_dump(cb);
	bool radio_stats;
	int res;

	res = nl80211_prepare_wdev_dump(cb, &rdev, &wdev);
	if (res)
		return res;
	/* prepare_wdev_dump parsed the attributes */
	radio_stats = ginfo->attrs && ginfo->attrs[NL80211_ATTR_SURVEY_RADIO_STATS];
	if (!wdev->netdev) {
		res = -EINVAL;
		goto out_err;
	}
	if (!rdev->ops->dump_survey) {
		res = -EOPNOTSUPP;
		goto out_err;
	}
	while (1) {
		memset(&survey, 0, sizeof(survey));
		res = rdev->ops->dump_survey(&rdev->wiphy, wdev->netdev, survey_idx,
					     &survey);
		if (res == -ENOENT)
			break;
		if (res)
			goto out_err;
		/* don't send disabled channels, but do send non-channel data */
		if (survey.channel &&
		    survey.channel->flags & IEEE80211_CHAN_DISABLED) {
			survey_idx++;
			continue;
		}
		if (nl80211_send_survey(skb, NETLINK_CB(cb->skb).portid,
					cb->nlh->nlmsg_seq, NLM_F_MULTI,
					wdev->netdev, radio_stats, &survey) < 0)
			goto out;
		survey_idx++;
	}
out:
	cb->args[2] = survey_idx;
	res = (int)skb->len;
out_err:
	wiphy_unlock(&rdev->wiphy);
	return res;
}

int nl80211_start_p2p_device(sk_buff_t *skb, struct genl_info *info)
{
	struct cfg80211_registered_device *rdev = info->user_ptr[0];
	struct wireless_dev *wdev = info->user_ptr[1];
	int err;

	(void)skb;
	if (!rdev->ops->start_p2p_device)
		return -EOPNOTSUPP;
	if (wdev->iftype != NL80211_IFTYPE_P2P_DEVICE)
		return -EOPNOTSUPP;
	if (wdev_running(wdev))
		return 0;
	if (rfkill_blocked(rdev->wiphy.rfkill))
		return -ERFKILL;
	err = rdev->ops->start_p2p_device(&rdev->wiphy, wdev);
	if (err)
		return err;
	wdev->is_running = true;
	rdev->opencount++;
	return 0;
}

int nl80211_stop_p2p_device(sk_buff_t *skb, struct genl_info *info)
{
	struct cfg80211_registered_device *rdev = info->user_ptr[0];
	struct wireless_dev *wdev = info->user_ptr[1];

	(void)skb;
	if (wdev->iftype != NL80211_IFTYPE_P2P_DEVICE)
		return -EOPNOTSUPP;
	if (!rdev->ops->stop_p2p_device)
		return -EOPNOTSUPP;
	cfg80211_stop_p2p_device(rdev, wdev);
	return 0;
}

int nl80211_testmode_do(sk_buff_t *skb, struct genl_info *info)
{
	struct cfg80211_registered_device *rdev = info->user_ptr[0];
	struct wireless_dev *wdev;
	int err;

	(void)skb;
	lockdep_assert_held(&rdev->wiphy.mtx);
	rtnl_lock();
	wdev = __cfg80211_wdev_from_attrs(rdev, info->attrs);
	rtnl_unlock();
	if (IS_ERR(wdev)) {
		err = (int)PTR_ERR(wdev);
		if (err != -EINVAL)
			return err;
		wdev = NULL;
	} else if (wdev->wiphy != &rdev->wiphy) {
		return -EINVAL;
	}
	if (!info->attrs[NL80211_ATTR_TESTDATA])
		return -EINVAL;
	if (!rdev->ops->testmode_cmd)
		return -EOPNOTSUPP;
	rdev->cur_cmd_info = info;
	err = rdev->ops->testmode_cmd(&rdev->wiphy, wdev,
				      nla_data(info->attrs[NL80211_ATTR_TESTDATA]),
				      nla_len(info->attrs[NL80211_ATTR_TESTDATA]));
	rdev->cur_cmd_info = NULL;
	return err;
}

int nl80211_testmode_dump(sk_buff_t *skb, struct netlink_callback *cb)
{
	struct cfg80211_registered_device *rdev;
	struct nlattr **attrbuf = genl_info_dump(cb)->attrs;
	int err;
	long phy_idx;
	void *data = NULL;
	int data_len = 0;

	rtnl_lock();
	if (cb->args[0]) {
		/* 0 is a valid index, but not valid for args[0], so we need
		 * to offset by 1. */
		phy_idx = cb->args[0] - 1;
		rdev = cfg80211_rdev_by_wiphy_idx((int)phy_idx);
		if (!rdev) {
			err = -ENOENT;
			goto out_err;
		}
	} else {
		if (!attrbuf) {
			err = -EINVAL;
			goto out_err;
		}
		rdev = __cfg80211_rdev_from_attrs(attrbuf);
		if (IS_ERR(rdev)) {
			err = (int)PTR_ERR(rdev);
			goto out_err;
		}
		phy_idx = rdev->wiphy_idx;
		if (attrbuf[NL80211_ATTR_TESTDATA])
			cb->args[1] = (long)attrbuf[NL80211_ATTR_TESTDATA];
	}
	if (cb->args[1]) {
		/* the request's attribute stays in the request skb */
		data = nla_data((void *)cb->args[1]);
		data_len = nla_len((void *)cb->args[1]);
	}
	if (!rdev->ops->testmode_dump) {
		err = -EOPNOTSUPP;
		goto out_err;
	}
	while (1) {
		void *hdr = nl80211hdr_put(skb, NETLINK_CB(cb->skb).portid,
					   cb->nlh->nlmsg_seq, NLM_F_MULTI,
					   NL80211_CMD_TESTMODE);
		struct nlattr *tmdata;

		if (!hdr)
			break;
		if (nla_put_u32(skb, NL80211_ATTR_WIPHY, (u32)phy_idx)) {
			genlmsg_cancel(skb, hdr);
			break;
		}
		tmdata = nla_nest_start_noflag(skb, NL80211_ATTR_TESTDATA);
		if (!tmdata) {
			genlmsg_cancel(skb, hdr);
			break;
		}
		err = rdev->ops->testmode_dump(&rdev->wiphy, skb, cb, data, data_len);
		nla_nest_end(skb, tmdata);
		if (err == -ENOBUFS || err == -ENOENT) {
			genlmsg_cancel(skb, hdr);
			break;
		} else if (err) {
			genlmsg_cancel(skb, hdr);
			goto out_err;
		}
		genlmsg_end(skb, hdr);
	}
	err = (int)skb->len;
	/* see above */
	cb->args[0] = phy_idx + 1;
out_err:
	rtnl_unlock();
	return err;
}

static int nl80211_vendor_check_policy(const struct wiphy_vendor_command *vcmd,
				       struct nlattr *attr,
				       struct netlink_ext_ack *extack)
{
	if (vcmd->policy == VENDOR_CMD_RAW_DATA) {
		if (attr->nla_type & NLA_F_NESTED) {
			NL_SET_ERR_MSG_ATTR(extack, attr,
					    "unexpected nested data");
			return -EINVAL;
		}
		return 0;
	}
	if (!(attr->nla_type & NLA_F_NESTED)) {
		NL_SET_ERR_MSG_ATTR(extack, attr, "expected nested data");
		return -EINVAL;
	}
	return nla_validate_nested(attr, vcmd->maxattr, vcmd->policy, extack);
}

int nl80211_vendor_cmd(sk_buff_t *skb, struct genl_info *info)
{
	struct cfg80211_registered_device *rdev = info->user_ptr[0];
	struct wireless_dev *wdev;
	int i, err;
	u32 vid, subcmd;

	(void)skb;
	rtnl_lock();
	wdev = __cfg80211_wdev_from_attrs(rdev, info->attrs);
	rtnl_unlock();
	if (!rdev->wiphy.vendor_commands)
		return -EOPNOTSUPP;
	if (IS_ERR(wdev)) {
		err = (int)PTR_ERR(wdev);
		if (err != -EINVAL)
			return err;
		wdev = NULL;
	} else if (wdev->wiphy != &rdev->wiphy) {
		return -EINVAL;
	}
	if (!info->attrs[NL80211_ATTR_VENDOR_ID] ||
	    !info->attrs[NL80211_ATTR_VENDOR_SUBCMD])
		return -EINVAL;
	vid = nla_get_u32(info->attrs[NL80211_ATTR_VENDOR_ID]);
	subcmd = nla_get_u32(info->attrs[NL80211_ATTR_VENDOR_SUBCMD]);
	for (i = 0; i < rdev->wiphy.n_vendor_commands; i++) {
		const struct wiphy_vendor_command *vcmd;
		void *data = NULL;
		int len = 0;

		vcmd = &rdev->wiphy.vendor_commands[i];
		if (vcmd->info.vendor_id != vid || vcmd->info.subcmd != subcmd)
			continue;
		if (vcmd->flags & (WIPHY_VENDOR_CMD_NEED_WDEV |
				   WIPHY_VENDOR_CMD_NEED_NETDEV)) {
			if (!wdev)
				return -EINVAL;
			if (vcmd->flags & WIPHY_VENDOR_CMD_NEED_NETDEV &&
			    !wdev->netdev)
				return -EINVAL;
			if (vcmd->flags & WIPHY_VENDOR_CMD_NEED_RUNNING) {
				if (!wdev_running(wdev))
					return -ENETDOWN;
			}
		} else {
			wdev = NULL;
		}
		if (!vcmd->doit)
			return -EOPNOTSUPP;
		if (info->attrs[NL80211_ATTR_VENDOR_DATA]) {
			data = nla_data(info->attrs[NL80211_ATTR_VENDOR_DATA]);
			len = nla_len(info->attrs[NL80211_ATTR_VENDOR_DATA]);
			err = nl80211_vendor_check_policy(vcmd,
							  info->attrs[NL80211_ATTR_VENDOR_DATA],
							  info->extack);
			if (err)
				return err;
		}
		rdev->cur_cmd_info = info;
		err = vcmd->doit(&rdev->wiphy, wdev, data, len);
		rdev->cur_cmd_info = NULL;
		return err;
	}
	return -EOPNOTSUPP;
}

int nl80211_vendor_cmd_dump(sk_buff_t *skb, struct netlink_callback *cb)
{
	(void)skb;
	(void)cb;
	/* vendor dumps are not used by the drivers here */
	return -EOPNOTSUPP;
}

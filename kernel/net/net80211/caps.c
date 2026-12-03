/* LikeOS net80211 -- HT/VHT/HE/EHT capabilities: the capabilities of a
 * peer as we may use them (the peer's elements intersected with our
 * own), the capability elements we send, the bandwidth and spatial
 * streams of a peer, the operating channel definition of a BSS from its
 * operation elements (limited by what we support and the regulatory
 * rules), and the supported rates of a peer.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "ieee80211_i.h"

/* ===========================================================================
 * Peer capabilities
 * ======================================================================== */

bool ieee80211_ht_cap_ie_to_sta_ht_cap(struct ieee80211_sub_if_data *sdata,
				       struct ieee80211_supported_band *sband,
				       const struct ieee80211_ht_cap *ht_cap_ie,
				       struct link_sta_info *link_sta)
{
	struct ieee80211_sta_ht_cap ht_cap = {};
	struct ieee80211_sta_ht_cap own_cap;
	u8 ampdu_info, tx_mcs_set_cap;
	int i, max_tx_streams;
	bool changed;
	enum ieee80211_sta_rx_bandwidth bw;

	(void)sdata;
	memset(&ht_cap, 0, sizeof(ht_cap));
	if (!ht_cap_ie || !sband->ht_cap.ht_supported)
		goto apply;
	ht_cap.ht_supported = true;
	own_cap = sband->ht_cap;

	/* the peer's own properties as they are, the symmetric features
	 * only when both ends have them */
	{
		u16 peer = le16_to_cpu(ht_cap_ie->cap_info);

		ht_cap.cap = peer & (IEEE80211_HT_CAP_SUP_WIDTH_20_40 |
				     IEEE80211_HT_CAP_DSSSCCK40 |
				     IEEE80211_HT_CAP_SM_PS |
				     IEEE80211_HT_CAP_40MHZ_INTOLERANT);
		ht_cap.cap |= peer & own_cap.cap &
			      (IEEE80211_HT_CAP_LDPC_CODING |
			       IEEE80211_HT_CAP_SGI_20 |
			       IEEE80211_HT_CAP_SGI_40 |
			       IEEE80211_HT_CAP_GRN_FLD);
		/* STBC: our TX with their RX and vice versa */
		if ((own_cap.cap & IEEE80211_HT_CAP_TX_STBC) &&
		    (peer & IEEE80211_HT_CAP_RX_STBC))
			ht_cap.cap |= peer & IEEE80211_HT_CAP_RX_STBC;
		if ((own_cap.cap & IEEE80211_HT_CAP_RX_STBC) &&
		    (peer & IEEE80211_HT_CAP_TX_STBC))
			ht_cap.cap |= IEEE80211_HT_CAP_TX_STBC;
	}
	/* the peer's 40 MHz ability only matters if we have it too */
	if (!(own_cap.cap & IEEE80211_HT_CAP_SUP_WIDTH_20_40))
		ht_cap.cap &= ~(IEEE80211_HT_CAP_SUP_WIDTH_20_40 |
				IEEE80211_HT_CAP_SGI_40);
	/* Set it to the peer's max A-MSDU and A-MPDU limits */
	ht_cap.cap |= le16_to_cpu(ht_cap_ie->cap_info) &
		      IEEE80211_HT_CAP_MAX_AMSDU;
	ampdu_info = ht_cap_ie->ampdu_params_info;
	ht_cap.ampdu_factor = ampdu_info & IEEE80211_HT_AMPDU_PARM_FACTOR;
	ht_cap.ampdu_density = (ampdu_info & IEEE80211_HT_AMPDU_PARM_DENSITY) >>
			       IEEE80211_HT_AMPDU_PARM_DENSITY_SHIFT;

	/* own MCS TX capabilities */
	tx_mcs_set_cap = own_cap.mcs.tx_params;
	/* Copy peer MCS TX capabilities, the driver might need them. */
	ht_cap.mcs.tx_params = ht_cap_ie->mcs.tx_params;

	/* can we TX with MCS rates? */
	if (!(tx_mcs_set_cap & IEEE80211_HT_MCS_TX_DEFINED))
		goto apply;
	/* Counting from 0, therefore +1 */
	if (tx_mcs_set_cap & IEEE80211_HT_MCS_TX_RX_DIFF)
		max_tx_streams = ((tx_mcs_set_cap &
				   IEEE80211_HT_MCS_TX_MAX_STREAMS_MASK) >>
				  IEEE80211_HT_MCS_TX_MAX_STREAMS_SHIFT) + 1;
	else
		max_tx_streams = IEEE80211_HT_MCS_TX_MAX_STREAMS;

	/* 802.11n-2009 20.3.5 / 20.6 says: - indices 0 to 7 and 32 are
	 * single spatial stream - 8 to 31 are multiple spatial streams
	 * using equal modulation [8..15 for two streams, 16..23 for 3 and
	 * 24..31 for 4] - remainder are multiple spatial streams using
	 * unequal modulation */
	for (i = 0; i < max_tx_streams; i++)
		ht_cap.mcs.rx_mask[i] = own_cap.mcs.rx_mask[i] &
					ht_cap_ie->mcs.rx_mask[i];
	if (tx_mcs_set_cap & IEEE80211_HT_MCS_TX_UNEQUAL_MODULATION)
		for (i = IEEE80211_HT_MCS_UNEQUAL_MODULATION_START_BYTE;
		     i < IEEE80211_HT_MCS_MASK_LEN; i++)
			ht_cap.mcs.rx_mask[i] = own_cap.mcs.rx_mask[i] &
						ht_cap_ie->mcs.rx_mask[i];
	/* handle MCS rate 32 too */
	if (own_cap.mcs.rx_mask[32 / 8] & ht_cap_ie->mcs.rx_mask[32 / 8] & 1)
		ht_cap.mcs.rx_mask[32 / 8] |= 1;
	/* set Rx highest rate */
	ht_cap.mcs.rx_highest = ht_cap_ie->mcs.rx_highest;
	if (ht_cap.cap & IEEE80211_HT_CAP_MAX_AMSDU)
		link_sta->pub->agg.max_amsdu_len = IEEE80211_MAX_MPDU_LEN_HT_7935;
	else
		link_sta->pub->agg.max_amsdu_len = IEEE80211_MAX_MPDU_LEN_HT_3839;

apply:
	changed = memcmp(&link_sta->pub->ht_cap, &ht_cap, sizeof(ht_cap));
	memcpy(&link_sta->pub->ht_cap, &ht_cap, sizeof(ht_cap));
	switch (sdata ? sdata->vif.bss_conf.chanreq.oper.width :
			NL80211_CHAN_WIDTH_20) {
	default:
		bw = ht_cap.cap & IEEE80211_HT_CAP_SUP_WIDTH_20_40 ?
			     IEEE80211_STA_RX_BW_40 : IEEE80211_STA_RX_BW_20;
		break;
	case NL80211_CHAN_WIDTH_20_NOHT:
	case NL80211_CHAN_WIDTH_20:
		bw = IEEE80211_STA_RX_BW_20;
		break;
	}
	link_sta->pub->bandwidth = bw;
	link_sta->cur_max_bandwidth = bw;
	if (link_sta->pub->agg.max_amsdu_len == 0)
		link_sta->pub->agg.max_amsdu_len = IEEE80211_MAX_MPDU_LEN_HT_3839;
	ieee80211_sta_recalc_aggregates(&link_sta->sta->sta);
	return changed;
}

void ieee80211_vht_cap_ie_to_sta_vht_cap(struct ieee80211_sub_if_data *sdata,
					 struct ieee80211_supported_band *sband,
					 const struct ieee80211_vht_cap *vht_cap_ie,
					 struct link_sta_info *link_sta)
{
	struct ieee80211_sta_vht_cap *vht_cap = &link_sta->pub->vht_cap;
	struct ieee80211_sta_vht_cap own_cap;
	u32 cap_info, i;
	bool have_80mhz;

	(void)sdata;
	memset(vht_cap, 0, sizeof(*vht_cap));
	if (!link_sta->pub->ht_cap.ht_supported)
		return;
	if (!vht_cap_ie || !sband->vht_cap.vht_supported)
		return;
	/* Allow VHT if at least one channel on the sband supports 80 MHz */
	have_80mhz = false;
	for (i = 0; i < (u32)sband->n_channels; i++) {
		if (sband->channels[i].flags & (IEEE80211_CHAN_DISABLED |
						IEEE80211_CHAN_NO_80MHZ))
			continue;
		have_80mhz = true;
		break;
	}
	if (!have_80mhz)
		return;

	vht_cap->vht_supported = true;
	own_cap = sband->vht_cap;
	cap_info = le32_to_cpu(vht_cap_ie->vht_cap_info);

	/* take some capabilities as-is */
	vht_cap->cap = cap_info;
	vht_cap->cap &= IEEE80211_VHT_CAP_RXLDPC |
			IEEE80211_VHT_CAP_VHT_TXOP_PS |
			IEEE80211_VHT_CAP_HTC_VHT |
			IEEE80211_VHT_CAP_MAX_A_MPDU_LENGTH_EXPONENT_MASK |
			IEEE80211_VHT_CAP_VHT_LINK_ADAPTATION_VHT_UNSOL_MFB |
			IEEE80211_VHT_CAP_VHT_LINK_ADAPTATION_VHT_MRQ_MFB |
			IEEE80211_VHT_CAP_RX_ANTENNA_PATTERN |
			IEEE80211_VHT_CAP_TX_ANTENNA_PATTERN |
			IEEE80211_VHT_CAP_MAX_MPDU_MASK;
	vht_cap->cap |= cap_info & own_cap.cap &
			(IEEE80211_VHT_CAP_SHORT_GI_80 |
			 IEEE80211_VHT_CAP_SHORT_GI_160);
	/* and some based on our own capabilities */
	switch (own_cap.cap & IEEE80211_VHT_CAP_SUPP_CHAN_WIDTH_MASK) {
	case IEEE80211_VHT_CAP_SUPP_CHAN_WIDTH_160MHZ:
		vht_cap->cap |= cap_info &
				IEEE80211_VHT_CAP_SUPP_CHAN_WIDTH_160MHZ;
		break;
	case IEEE80211_VHT_CAP_SUPP_CHAN_WIDTH_160_80PLUS80MHZ:
		vht_cap->cap |= cap_info &
				IEEE80211_VHT_CAP_SUPP_CHAN_WIDTH_MASK;
		break;
	default:
		/* nothing */
		break;
	}
	/* symmetric capabilities */
	vht_cap->cap |= cap_info & own_cap.cap &
			(IEEE80211_VHT_CAP_SU_BEAMFORMER_CAPABLE |
			 IEEE80211_VHT_CAP_SU_BEAMFORMEE_CAPABLE);
	/* STBC: our TX with their RX and vice versa */
	if (own_cap.cap & IEEE80211_VHT_CAP_RXSTBC_MASK)
		vht_cap->cap |= cap_info & IEEE80211_VHT_CAP_TXSTBC;
	if (own_cap.cap & IEEE80211_VHT_CAP_TXSTBC)
		vht_cap->cap |= cap_info & IEEE80211_VHT_CAP_RXSTBC_MASK;

	/* Copy peer MCS info, the driver might need them. */
	memcpy(&vht_cap->vht_mcs, &vht_cap_ie->supp_mcs,
	       sizeof(struct ieee80211_vht_mcs_info));

	/* copy EXT_NSS_BW Support value or remove the capability */
	if (ieee80211_hw_check(&link_sta->sta->local->hw,
			       SUPPORTS_VHT_EXT_NSS_BW))
		vht_cap->cap |= (cap_info & IEEE80211_VHT_CAP_EXT_NSS_BW_MASK);
	else
		vht_cap->vht_mcs.tx_highest &=
			~cpu_to_le16(IEEE80211_VHT_EXT_NSS_BW_CAPABLE);

	/* but also restrict MCSes */
	for (i = 0; i < 8; i++) {
		u16 own_rx, own_tx, peer_rx, peer_tx;

		own_rx = le16_to_cpu(own_cap.vht_mcs.rx_mcs_map);
		own_rx = (own_rx >> i * 2) & IEEE80211_VHT_MCS_NOT_SUPPORTED;
		own_tx = le16_to_cpu(own_cap.vht_mcs.tx_mcs_map);
		own_tx = (own_tx >> i * 2) & IEEE80211_VHT_MCS_NOT_SUPPORTED;
		peer_rx = le16_to_cpu(vht_cap->vht_mcs.rx_mcs_map);
		peer_rx = (peer_rx >> i * 2) & IEEE80211_VHT_MCS_NOT_SUPPORTED;
		peer_tx = le16_to_cpu(vht_cap->vht_mcs.tx_mcs_map);
		peer_tx = (peer_tx >> i * 2) & IEEE80211_VHT_MCS_NOT_SUPPORTED;

		if (peer_tx != IEEE80211_VHT_MCS_NOT_SUPPORTED) {
			if (own_rx == IEEE80211_VHT_MCS_NOT_SUPPORTED)
				peer_tx = IEEE80211_VHT_MCS_NOT_SUPPORTED;
			else if (own_rx < peer_tx)
				peer_tx = own_rx;
		}
		if (peer_rx != IEEE80211_VHT_MCS_NOT_SUPPORTED) {
			if (own_tx == IEEE80211_VHT_MCS_NOT_SUPPORTED)
				peer_rx = IEEE80211_VHT_MCS_NOT_SUPPORTED;
			else if (own_tx < peer_rx)
				peer_rx = own_tx;
		}
		vht_cap->vht_mcs.rx_mcs_map &=
			~cpu_to_le16(IEEE80211_VHT_MCS_NOT_SUPPORTED << i * 2);
		vht_cap->vht_mcs.rx_mcs_map |= cpu_to_le16(peer_rx << i * 2);
		vht_cap->vht_mcs.tx_mcs_map &=
			~cpu_to_le16(IEEE80211_VHT_MCS_NOT_SUPPORTED << i * 2);
		vht_cap->vht_mcs.tx_mcs_map |= cpu_to_le16(peer_tx << i * 2);
	}

	/* the peer's A-MPDU and A-MSDU size limits */
	switch (vht_cap->cap & IEEE80211_VHT_CAP_MAX_MPDU_MASK) {
	case IEEE80211_VHT_CAP_MAX_MPDU_LENGTH_11454:
		link_sta->pub->agg.max_amsdu_len =
			IEEE80211_MAX_MPDU_LEN_VHT_11454;
		break;
	case IEEE80211_VHT_CAP_MAX_MPDU_LENGTH_7991:
		link_sta->pub->agg.max_amsdu_len =
			IEEE80211_MAX_MPDU_LEN_VHT_7991;
		break;
	case IEEE80211_VHT_CAP_MAX_MPDU_LENGTH_3895:
	default:
		link_sta->pub->agg.max_amsdu_len =
			IEEE80211_MAX_MPDU_LEN_VHT_3895;
		break;
	}
	ieee80211_sta_recalc_aggregates(&link_sta->sta->sta);
	link_sta->cur_max_bandwidth = ieee80211_sta_cap_rx_bw(link_sta);
	link_sta->pub->bandwidth = link_sta->cur_max_bandwidth;
}

void ieee80211_he_cap_ie_to_sta_he_cap(struct ieee80211_sub_if_data *sdata,
				       struct ieee80211_supported_band *sband,
				       const u8 *he_cap_ie, u8 he_cap_len,
				       const struct ieee80211_he_6ghz_capa *he_6ghz,
				       struct link_sta_info *link_sta)
{
	struct ieee80211_sta_he_cap *he_cap = &link_sta->pub->he_cap;
	const struct ieee80211_sta_he_cap *own_he_cap_ptr;
	const struct ieee80211_he_cap_elem *he_cap_ie_elem = (const void *)he_cap_ie;
	u8 he_ppe_size, mcs_nss_size, he_total_size;

	memset(he_cap, 0, sizeof(*he_cap));
	if (!he_cap_ie || !sdata)
		return;
	own_he_cap_ptr = ieee80211_get_he_iftype_cap_vif(sband, &sdata->vif);
	if (!own_he_cap_ptr)
		return;
	/* Make sure size is OK */
	if (he_cap_len < sizeof(*he_cap_ie_elem))
		return;
	mcs_nss_size = ieee80211_he_mcs_nss_size(he_cap_ie_elem);
	he_ppe_size = ieee80211_he_ppe_size(he_cap_ie[sizeof(he_cap->he_cap_elem) +
						      mcs_nss_size],
					    he_cap_ie_elem->phy_cap_info);
	he_total_size = sizeof(he_cap->he_cap_elem) + mcs_nss_size +
			he_ppe_size;
	if (he_cap_len < he_total_size)
		return;

	memcpy(&he_cap->he_cap_elem, he_cap_ie, sizeof(he_cap->he_cap_elem));
	/* HE Tx/Rx HE MCS NSS Support Field */
	memcpy(&he_cap->he_mcs_nss_supp,
	       &he_cap_ie[sizeof(he_cap->he_cap_elem)], mcs_nss_size);
	/* Check if there are (optional) PPE Thresholds */
	if (he_cap->he_cap_elem.phy_cap_info[6] &
	    IEEE80211_HE_PHY_CAP6_PPE_THRESHOLD_PRESENT)
		memcpy(he_cap->ppe_thres,
		       &he_cap_ie[sizeof(he_cap->he_cap_elem) + mcs_nss_size],
		       min_t(u8, he_ppe_size, sizeof(he_cap->ppe_thres)));
	he_cap->has_he = true;

	link_sta->cur_max_bandwidth = ieee80211_sta_cap_rx_bw(link_sta);
	link_sta->pub->bandwidth = link_sta->cur_max_bandwidth;
	if (sband->band == NL80211_BAND_6GHZ && he_6ghz)
		link_sta->pub->he_6ghz_capa = *he_6ghz;
}

void ieee80211_eht_cap_ie_to_sta_eht_cap(struct ieee80211_sub_if_data *sdata,
					 struct ieee80211_supported_band *sband,
					 const u8 *he_cap_ie, u8 he_cap_len,
					 const u8 *eht_cap_ie, u8 eht_cap_len,
					 struct link_sta_info *link_sta)
{
	struct ieee80211_sta_eht_cap *eht_cap = &link_sta->pub->eht_cap;
	const struct ieee80211_eht_cap_elem *eht_cap_ie_elem =
		(const void *)eht_cap_ie;
	u8 eht_ppe_size = 0, mcs_nss_size, eht_total_size;

	memset(eht_cap, 0, sizeof(*eht_cap));
	if (!he_cap_ie || !eht_cap_ie || !sdata ||
	    !ieee80211_get_eht_iftype_cap_vif(sband, &sdata->vif))
		return;
	if (eht_cap_len < sizeof(*eht_cap_ie_elem) ||
	    !link_sta->pub->he_cap.has_he)
		return;
	mcs_nss_size = ieee80211_eht_mcs_nss_size((const void *)he_cap_ie,
						  &eht_cap_ie_elem->fixed,
						  sdata->vif.type ==
							  NL80211_IFTYPE_STATION);
	eht_total_size = sizeof(eht_cap_ie_elem->fixed) + mcs_nss_size;
	if (eht_cap_ie_elem->fixed.phy_cap_info[5] &
	    IEEE80211_EHT_PHY_CAP5_PPE_THRESHOLD_PRESENT) {
		if (eht_cap_len < eht_total_size + 1)
			return;
		eht_ppe_size = ieee80211_eht_ppe_size(eht_cap_ie_elem->optional[mcs_nss_size],
						      eht_cap_ie_elem->fixed.phy_cap_info);
		eht_total_size += eht_ppe_size;
	}
	if (eht_cap_len < eht_total_size)
		return;
	(void)he_cap_len;
	memcpy(&eht_cap->eht_cap_elem, &eht_cap_ie_elem->fixed,
	       sizeof(eht_cap->eht_cap_elem));
	memcpy(&eht_cap->eht_mcs_nss_supp, eht_cap_ie_elem->optional,
	       min_t(u8, mcs_nss_size, sizeof(eht_cap->eht_mcs_nss_supp)));
	if (eht_ppe_size)
		memcpy(eht_cap->eht_ppe_thres,
		       &eht_cap_ie_elem->optional[mcs_nss_size],
		       min_t(u8, eht_ppe_size, sizeof(eht_cap->eht_ppe_thres)));
	eht_cap->has_eht = true;
	link_sta->cur_max_bandwidth = ieee80211_sta_cap_rx_bw(link_sta);
	link_sta->pub->bandwidth = link_sta->cur_max_bandwidth;
}

enum ieee80211_sta_rx_bandwidth
ieee80211_sta_cap_rx_bw(struct link_sta_info *link_sta)
{
	struct ieee80211_link_sta *pub = link_sta->pub;
	struct ieee80211_sta_vht_cap *vht_cap = &pub->vht_cap;
	struct ieee80211_sta_he_cap *he_cap = &pub->he_cap;
	struct ieee80211_sta_eht_cap *eht_cap = &pub->eht_cap;
	u32 cap_width;

	if (he_cap->has_he) {
		const u8 *info = he_cap->he_cap_elem.phy_cap_info;

		if (eht_cap->has_eht &&
		    (eht_cap->eht_cap_elem.phy_cap_info[0] &
		     IEEE80211_EHT_PHY_CAP0_320MHZ_IN_6GHZ))
			return IEEE80211_STA_RX_BW_320;
		if (info[0] & (IEEE80211_HE_PHY_CAP0_CHANNEL_WIDTH_SET_160MHZ_IN_5G |
			       IEEE80211_HE_PHY_CAP0_CHANNEL_WIDTH_SET_80PLUS80_MHZ_IN_5G))
			return IEEE80211_STA_RX_BW_160;
		if (info[0] & IEEE80211_HE_PHY_CAP0_CHANNEL_WIDTH_SET_40MHZ_80MHZ_IN_5G)
			return IEEE80211_STA_RX_BW_80;
		if (info[0] & IEEE80211_HE_PHY_CAP0_CHANNEL_WIDTH_SET_40MHZ_IN_2G)
			return IEEE80211_STA_RX_BW_40;
		return IEEE80211_STA_RX_BW_20;
	}
	if (!vht_cap->vht_supported)
		return pub->ht_cap.cap & IEEE80211_HT_CAP_SUP_WIDTH_20_40 ?
			       IEEE80211_STA_RX_BW_40 : IEEE80211_STA_RX_BW_20;
	cap_width = vht_cap->cap & IEEE80211_VHT_CAP_SUPP_CHAN_WIDTH_MASK;
	if (cap_width == IEEE80211_VHT_CAP_SUPP_CHAN_WIDTH_160MHZ ||
	    cap_width == IEEE80211_VHT_CAP_SUPP_CHAN_WIDTH_160_80PLUS80MHZ)
		return IEEE80211_STA_RX_BW_160;
	/* If this is non-zero, then it does support 160 MHz after all, in
	 * one form or the other. */
	if (vht_cap->cap & IEEE80211_VHT_CAP_EXT_NSS_BW_MASK)
		return IEEE80211_STA_RX_BW_160;
	return IEEE80211_STA_RX_BW_80;
}

void ieee80211_sta_init_bandwidth(struct link_sta_info *link_sta,
				  const struct cfg80211_chan_def *chandef)
{
	enum ieee80211_sta_rx_bandwidth cap = ieee80211_sta_cap_rx_bw(link_sta);
	enum ieee80211_sta_rx_bandwidth chan =
		ieee80211_chan_width_to_rx_bw(chandef->width);

	link_sta->cur_max_bandwidth = cap;
	link_sta->pub->bandwidth = min(cap, chan);
	if (!link_sta->pub->ht_cap.ht_supported)
		link_sta->pub->bandwidth = IEEE80211_STA_RX_BW_20;
}

void ieee80211_sta_init_nss(struct link_sta_info *link_sta)
{
	u8 ht_rx_nss = 0, vht_rx_nss = 0, he_rx_nss = 0, rx_nss;
	struct ieee80211_link_sta *pub = link_sta->pub;
	int i;

	if (pub->ht_cap.ht_supported) {
		if (pub->ht_cap.mcs.rx_mask[0])
			ht_rx_nss++;
		if (pub->ht_cap.mcs.rx_mask[1])
			ht_rx_nss++;
		if (pub->ht_cap.mcs.rx_mask[2])
			ht_rx_nss++;
		if (pub->ht_cap.mcs.rx_mask[3])
			ht_rx_nss++;
		/* FIXME: consider rx_highest? */
	}
	if (pub->vht_cap.vht_supported) {
		u16 rx_mcs_map = le16_to_cpu(pub->vht_cap.vht_mcs.rx_mcs_map);

		for (i = 7; i >= 0; i--) {
			u8 mcs = (rx_mcs_map >> (2 * i)) & 3;

			if (mcs != IEEE80211_VHT_MCS_NOT_SUPPORTED) {
				vht_rx_nss = (u8)(i + 1);
				break;
			}
		}
	}
	if (pub->he_cap.has_he) {
		u16 mcs = le16_to_cpu(pub->he_cap.he_mcs_nss_supp.rx_mcs_80);

		for (i = 7; i >= 0; i--) {
			u8 m = (mcs >> (2 * i)) & 3;

			if (m != IEEE80211_HE_MCS_NOT_SUPPORTED) {
				he_rx_nss = (u8)(i + 1);
				break;
			}
		}
	}
	rx_nss = max(vht_rx_nss, ht_rx_nss);
	rx_nss = max(he_rx_nss, rx_nss);
	pub->rx_nss = max_t(u8, 1, rx_nss);
}

/* ===========================================================================
 * Capability elements we send
 * ======================================================================== */

u8 *ieee80211_ie_build_ht_cap(u8 *pos, struct ieee80211_sta_ht_cap *ht_cap,
			      u16 cap)
{
	__le16 tmp;

	*pos++ = WLAN_EID_HT_CAPABILITY;
	*pos++ = sizeof(struct ieee80211_ht_cap);
	memset(pos, 0, sizeof(struct ieee80211_ht_cap));
	/* capability flags */
	tmp = cpu_to_le16(cap);
	memcpy(pos, &tmp, sizeof(u16));
	pos += sizeof(u16);
	/* AMPDU parameters */
	*pos++ = (u8)(ht_cap->ampdu_factor |
		      (ht_cap->ampdu_density <<
		       IEEE80211_HT_AMPDU_PARM_DENSITY_SHIFT));
	/* MCS set */
	memcpy(pos, &ht_cap->mcs, sizeof(ht_cap->mcs));
	pos += sizeof(ht_cap->mcs);
	/* extended capabilities */
	pos += sizeof(__le16);
	/* BF capabilities */
	pos += sizeof(__le32);
	/* antenna selection */
	pos += sizeof(u8);
	return pos;
}

u8 *ieee80211_ie_build_vht_cap(u8 *pos, struct ieee80211_sta_vht_cap *vht_cap,
			       u32 cap)
{
	__le32 tmp;

	*pos++ = WLAN_EID_VHT_CAPABILITY;
	*pos++ = sizeof(struct ieee80211_vht_cap);
	memset(pos, 0, sizeof(struct ieee80211_vht_cap));
	/* capability flags */
	tmp = cpu_to_le32(cap);
	memcpy(pos, &tmp, sizeof(u32));
	pos += sizeof(u32);
	/* VHT MCS set */
	memcpy(pos, &vht_cap->vht_mcs, sizeof(vht_cap->vht_mcs));
	pos += sizeof(vht_cap->vht_mcs);
	return pos;
}

u8 ieee80211_ie_len_he_cap(const struct ieee80211_sta_he_cap *he)
{
	u8 n;

	if (!he || !he->has_he)
		return 0;
	n = ieee80211_he_mcs_nss_size(&he->he_cap_elem);
	n += ieee80211_he_ppe_size(he->ppe_thres[0],
				   he->he_cap_elem.phy_cap_info);
	return 2 + 1 + sizeof(he->he_cap_elem) + n;
}

u8 *ieee80211_ie_build_he_cap(u8 *pos, const struct ieee80211_sta_he_cap *he,
			      u8 *end, enum ieee80211_sta_rx_bandwidth bw)
{
	struct ieee80211_he_cap_elem elem;
	u8 n, ie_len;
	u8 *orig_pos = pos;

	if (!he || !he->has_he)
		return orig_pos;
	elem = he->he_cap_elem;
	/* advertise no more width than the connection uses (e.g. a 20 MHz
	 * only connection: no 40/80/160 bits) */
	if (bw < IEEE80211_STA_RX_BW_160)
		elem.phy_cap_info[0] &=
			~(IEEE80211_HE_PHY_CAP0_CHANNEL_WIDTH_SET_160MHZ_IN_5G |
			  IEEE80211_HE_PHY_CAP0_CHANNEL_WIDTH_SET_80PLUS80_MHZ_IN_5G);
	n = ieee80211_he_mcs_nss_size(&elem);
	ie_len = 2 + 1 + sizeof(he->he_cap_elem) + n +
		 ieee80211_he_ppe_size(he->ppe_thres[0],
				       he->he_cap_elem.phy_cap_info);
	if ((end - pos) < ie_len)
		return orig_pos;
	*pos++ = WLAN_EID_EXTENSION;
	pos++; /* We'll set the size later below */
	*pos++ = WLAN_EID_EXT_HE_CAPABILITY;
	/* Fixed data */
	memcpy(pos, &elem, sizeof(elem));
	pos += sizeof(elem);
	memcpy(pos, &he->he_mcs_nss_supp, n);
	pos += n;
	/* Check if PPE Threshold should be present */
	if ((he->he_cap_elem.phy_cap_info[6] &
	     IEEE80211_HE_PHY_CAP6_PPE_THRESHOLD_PRESENT) == 0)
		goto end;
	n = hweight8(he->ppe_thres[0] & IEEE80211_PPE_THRES_RU_INDEX_BITMASK_MASK);
	n *= (1 + ((he->ppe_thres[0] & IEEE80211_PPE_THRES_NSS_MASK) >>
		   IEEE80211_PPE_THRES_NSS_POS));
	/* Each pair is 6 bits, and we need to add the 7 "header" bits to
	 * the total size. */
	n = (n * IEEE80211_PPE_THRES_INFO_PPET_SIZE * 2) + 7;
	n = DIV_ROUND_UP(n, 8);
	/* Copy PPE Thresholds */
	memcpy(pos, &he->ppe_thres, n);
	pos += n;
end:
	orig_pos[1] = (u8)((pos - orig_pos) - 2);
	return pos;
}

u8 *ieee80211_ie_build_he_6ghz_cap(u8 *pos, u16 capa)
{
	*pos++ = WLAN_EID_EXTENSION;
	*pos++ = 1 + sizeof(struct ieee80211_he_6ghz_capa);
	*pos++ = WLAN_EID_EXT_HE_6GHZ_CAPA;
	put_unaligned_le16(capa, pos);
	return pos + 2;
}

u8 ieee80211_ie_len_eht_cap(const struct ieee80211_sta_he_cap *he,
			    const struct ieee80211_sta_eht_cap *eht)
{
	u8 n;

	if (!he || !eht || !eht->has_eht)
		return 0;
	n = ieee80211_eht_mcs_nss_size(&he->he_cap_elem, &eht->eht_cap_elem,
				       true);
	n += ieee80211_eht_ppe_size(eht->eht_ppe_thres[0],
				    eht->eht_cap_elem.phy_cap_info);
	return 2 + 1 + sizeof(eht->eht_cap_elem) + n;
}

u8 *ieee80211_ie_build_eht_cap(u8 *pos, const struct ieee80211_sta_he_cap *he,
			       const struct ieee80211_sta_eht_cap *eht,
			       u8 *end)
{
	u8 mcs_nss_len, ppet_len;
	u8 ie_len;
	u8 *orig_pos = pos;

	if (!eht || !eht->has_eht || !he || !he->has_he)
		return pos;
	mcs_nss_len = ieee80211_eht_mcs_nss_size(&he->he_cap_elem,
						 &eht->eht_cap_elem, true);
	ppet_len = ieee80211_eht_ppe_size(eht->eht_ppe_thres[0],
					  eht->eht_cap_elem.phy_cap_info);
	ie_len = 2 + 1 + sizeof(eht->eht_cap_elem) + mcs_nss_len + ppet_len;
	if ((end - pos) < ie_len)
		return orig_pos;
	*pos++ = WLAN_EID_EXTENSION;
	*pos++ = (u8)(ie_len - 2);
	*pos++ = WLAN_EID_EXT_EHT_CAPABILITY;
	memcpy(pos, &eht->eht_cap_elem, sizeof(eht->eht_cap_elem));
	pos += sizeof(eht->eht_cap_elem);
	memcpy(pos, &eht->eht_mcs_nss_supp, mcs_nss_len);
	pos += mcs_nss_len;
	if (ppet_len) {
		memcpy(pos, &eht->eht_ppe_thres, ppet_len);
		pos += ppet_len;
	}
	return pos;
}

/* ===========================================================================
 * The operating channel of a BSS
 * ======================================================================== */

static int n80211_ch_to_freq(int chan, enum nl80211_band band)
{
	return ieee80211_channel_to_frequency(chan, band);
}

/* half of a channel definition that contains the control channel */
static void n80211_chandef_halve(struct cfg80211_chan_def *c,
				 enum nl80211_chan_width new_width)
{
	int width = nl80211_chan_width_to_mhz(c->width);
	u32 ctrl = c->chan->center_freq;

	if (c->width == NL80211_CHAN_WIDTH_80P80) {
		/* the 80 MHz segment with the control channel */
		if (ctrl + 40 < c->center_freq1 || ctrl > c->center_freq1 + 40)
			c->center_freq1 = c->center_freq2;
		c->width = NL80211_CHAN_WIDTH_80;
		c->center_freq2 = 0;
		return;
	}
	if (ctrl < c->center_freq1)
		c->center_freq1 -= width / 4;
	else
		c->center_freq1 += width / 4;
	c->width = new_width;
	c->center_freq2 = 0;
}

void ieee80211_chandef_downgrade_n80211(struct cfg80211_chan_def *c,
					struct ieee80211_conn_settings *conn)
{
	switch (c->width) {
	case NL80211_CHAN_WIDTH_320:
		n80211_chandef_halve(c, NL80211_CHAN_WIDTH_160);
		if (conn->bw_limit > IEEE80211_CONN_BW_LIMIT_160)
			conn->bw_limit = IEEE80211_CONN_BW_LIMIT_160;
		break;
	case NL80211_CHAN_WIDTH_80P80:
	case NL80211_CHAN_WIDTH_160:
		n80211_chandef_halve(c, NL80211_CHAN_WIDTH_80);
		if (conn->bw_limit > IEEE80211_CONN_BW_LIMIT_80)
			conn->bw_limit = IEEE80211_CONN_BW_LIMIT_80;
		break;
	case NL80211_CHAN_WIDTH_80:
		n80211_chandef_halve(c, NL80211_CHAN_WIDTH_40);
		if (conn->bw_limit > IEEE80211_CONN_BW_LIMIT_40)
			conn->bw_limit = IEEE80211_CONN_BW_LIMIT_40;
		break;
	case NL80211_CHAN_WIDTH_40:
		c->width = NL80211_CHAN_WIDTH_20;
		c->center_freq1 = c->chan->center_freq;
		conn->bw_limit = IEEE80211_CONN_BW_LIMIT_20;
		break;
	case NL80211_CHAN_WIDTH_20:
		c->width = NL80211_CHAN_WIDTH_20_NOHT;
		if (conn->mode > IEEE80211_CONN_MODE_LEGACY)
			conn->mode = IEEE80211_CONN_MODE_LEGACY;
		break;
	default:
		WARN_ON_ONCE(1);
		c->width = NL80211_CHAN_WIDTH_20_NOHT;
		c->center_freq1 = c->chan->center_freq;
		break;
	}
	c->punctured = 0;
}

static bool n80211_vht_oper(struct ieee80211_channel *chan,
			    const struct ieee80211_vht_operation *oper,
			    const struct ieee80211_ht_operation *htop,
			    struct cfg80211_chan_def *c)
{
	int seg0 = oper->center_freq_seg0_idx;
	int seg1 = oper->center_freq_seg1_idx;
	int f0, f1;

	/* VHT 802.11-2016: CCFS2 in the HT operation element */
	if (!seg1 && htop)
		seg1 = (le16_to_cpu(htop->operation_mode) &
			IEEE80211_HT_OP_MODE_CCFS2_MASK) >>
		       IEEE80211_HT_OP_MODE_CCFS2_SHIFT;
	f0 = n80211_ch_to_freq(seg0, chan->band);
	f1 = seg1 ? n80211_ch_to_freq(seg1, chan->band) : 0;
	switch (oper->chan_width) {
	case IEEE80211_VHT_CHANWIDTH_USE_HT:
		return false; /* 20/40 from the HT element */
	case IEEE80211_VHT_CHANWIDTH_80MHZ:
		c->width = NL80211_CHAN_WIDTH_80;
		c->center_freq1 = (u32)f0;
		if (seg1 && abs(seg1 - seg0) == 8) {
			c->width = NL80211_CHAN_WIDTH_160;
			c->center_freq1 = (u32)f1;
		} else if (seg1 && abs(seg1 - seg0) > 16) {
			c->width = NL80211_CHAN_WIDTH_80P80;
			c->center_freq2 = (u32)f1;
		}
		return true;
	case IEEE80211_VHT_CHANWIDTH_160MHZ:
		/* deprecated encoding */
		c->width = NL80211_CHAN_WIDTH_160;
		c->center_freq1 = (u32)f0;
		return true;
	case IEEE80211_VHT_CHANWIDTH_80P80MHZ:
		/* deprecated encoding */
		c->width = NL80211_CHAN_WIDTH_80P80;
		c->center_freq1 = (u32)f0;
		c->center_freq2 = (u32)f1;
		return true;
	default:
		return false;
	}
}

static bool n80211_he_6ghz_oper(struct ieee80211_channel *chan,
				const struct ieee80211_he_operation *he_oper,
				struct cfg80211_chan_def *c)
{
	const struct ieee80211_he_6ghz_oper *op = ieee80211_he_6ghz_oper(he_oper);
	int ccfs0, ccfs1;

	if (!op)
		return false;
	ccfs0 = op->ccfs0;
	ccfs1 = op->ccfs1;
	switch (u8_get_bits(op->control, IEEE80211_HE_6GHZ_OPER_CTRL_CHANWIDTH)) {
	case IEEE80211_HE_6GHZ_OPER_CTRL_CHANWIDTH_20MHZ:
		c->width = NL80211_CHAN_WIDTH_20;
		break;
	case IEEE80211_HE_6GHZ_OPER_CTRL_CHANWIDTH_40MHZ:
		c->width = NL80211_CHAN_WIDTH_40;
		break;
	case IEEE80211_HE_6GHZ_OPER_CTRL_CHANWIDTH_80MHZ:
		c->width = NL80211_CHAN_WIDTH_80;
		break;
	case IEEE80211_HE_6GHZ_OPER_CTRL_CHANWIDTH_160MHZ:
		c->width = NL80211_CHAN_WIDTH_80;
		if (!ccfs1)
			break;
		if (abs(ccfs1 - ccfs0) == 8) {
			c->width = NL80211_CHAN_WIDTH_160;
			ccfs0 = ccfs1;
		} else if (abs(ccfs1 - ccfs0) > 8) {
			c->width = NL80211_CHAN_WIDTH_80P80;
		}
		break;
	default:
		return false;
	}
	c->center_freq1 = (u32)n80211_ch_to_freq(ccfs0, NL80211_BAND_6GHZ);
	if (c->width == NL80211_CHAN_WIDTH_80P80)
		c->center_freq2 = (u32)n80211_ch_to_freq(ccfs1,
							 NL80211_BAND_6GHZ);
	(void)chan;
	return true;
}

static bool n80211_eht_oper(struct ieee80211_channel *chan,
			    const struct ieee80211_eht_operation *eht_oper,
			    struct cfg80211_chan_def *c)
{
	const struct ieee80211_eht_operation_info *info;

	if (!(eht_oper->params & IEEE80211_EHT_OPER_INFO_PRESENT))
		return false;
	info = (const void *)eht_oper->optional;
	switch (u8_get_bits(info->control, IEEE80211_EHT_OPER_CHAN_WIDTH)) {
	case IEEE80211_EHT_OPER_CHAN_WIDTH_20MHZ:
		c->width = NL80211_CHAN_WIDTH_20;
		break;
	case IEEE80211_EHT_OPER_CHAN_WIDTH_40MHZ:
		c->width = NL80211_CHAN_WIDTH_40;
		break;
	case IEEE80211_EHT_OPER_CHAN_WIDTH_80MHZ:
		c->width = NL80211_CHAN_WIDTH_80;
		break;
	case IEEE80211_EHT_OPER_CHAN_WIDTH_160MHZ:
		c->width = NL80211_CHAN_WIDTH_160;
		c->center_freq1 = (u32)n80211_ch_to_freq(info->ccfs1, chan->band);
		return true;
	case IEEE80211_EHT_OPER_CHAN_WIDTH_320MHZ:
		c->width = NL80211_CHAN_WIDTH_320;
		c->center_freq1 = (u32)n80211_ch_to_freq(info->ccfs1, chan->band);
		return true;
	default:
		return false;
	}
	c->center_freq1 = (u32)n80211_ch_to_freq(info->ccfs0, chan->band);
	return true;
}

static enum ieee80211_conn_bw_limit
n80211_own_bw_limit(struct ieee80211_supported_band *sband,
		    struct ieee80211_sub_if_data *sdata)
{
	const struct ieee80211_sta_he_cap *he = sdata ?
		ieee80211_get_he_iftype_cap_vif(sband, &sdata->vif) : NULL;
	const struct ieee80211_sta_eht_cap *eht = sdata ?
		ieee80211_get_eht_iftype_cap_vif(sband, &sdata->vif) : NULL;
	u32 vht_w = sband->vht_cap.cap & IEEE80211_VHT_CAP_SUPP_CHAN_WIDTH_MASK;

	if (eht && eht->has_eht && sband->band == NL80211_BAND_6GHZ &&
	    (eht->eht_cap_elem.phy_cap_info[0] &
	     IEEE80211_EHT_PHY_CAP0_320MHZ_IN_6GHZ))
		return IEEE80211_CONN_BW_LIMIT_320;
	if (he && he->has_he &&
	    (he->he_cap_elem.phy_cap_info[0] &
	     IEEE80211_HE_PHY_CAP0_CHANNEL_WIDTH_SET_160MHZ_IN_5G))
		return IEEE80211_CONN_BW_LIMIT_160;
	if (sband->vht_cap.vht_supported &&
	    (vht_w == IEEE80211_VHT_CAP_SUPP_CHAN_WIDTH_160MHZ ||
	     vht_w == IEEE80211_VHT_CAP_SUPP_CHAN_WIDTH_160_80PLUS80MHZ))
		return IEEE80211_CONN_BW_LIMIT_160;
	if (sband->vht_cap.vht_supported ||
	    (he && he->has_he && sband->band != NL80211_BAND_2GHZ))
		return IEEE80211_CONN_BW_LIMIT_80;
	if (sband->ht_cap.ht_supported &&
	    (sband->ht_cap.cap & IEEE80211_HT_CAP_SUP_WIDTH_20_40))
		return IEEE80211_CONN_BW_LIMIT_40;
	return IEEE80211_CONN_BW_LIMIT_20;
}

static enum ieee80211_conn_bw_limit
n80211_chandef_bw(const struct cfg80211_chan_def *c)
{
	switch (c->width) {
	case NL80211_CHAN_WIDTH_320:
		return IEEE80211_CONN_BW_LIMIT_320;
	case NL80211_CHAN_WIDTH_160:
	case NL80211_CHAN_WIDTH_80P80:
		return IEEE80211_CONN_BW_LIMIT_160;
	case NL80211_CHAN_WIDTH_80:
		return IEEE80211_CONN_BW_LIMIT_80;
	case NL80211_CHAN_WIDTH_40:
		return IEEE80211_CONN_BW_LIMIT_40;
	default:
		return IEEE80211_CONN_BW_LIMIT_20;
	}
}

/* sdata may be NULL (no HE/EHT own capabilities considered then) */
int ieee80211_chandef_from_elems_sdata(struct ieee80211_sub_if_data *sdata,
				       struct ieee80211_local *local,
				       struct ieee80211_channel *chan,
				       const struct ieee802_11_elems *elems,
				       struct ieee80211_conn_settings *conn,
				       struct cfg80211_chan_def *out)
{
	struct ieee80211_supported_band *sband =
		local->hw.wiphy->bands[chan->band];
	struct cfg80211_chan_def c;
	enum ieee80211_conn_bw_limit own;
	int tries = 0;

	if (!sband)
		return -EINVAL;
	cfg80211_chandef_create(&c, chan, NL80211_CHAN_NO_HT);

	/* what the BSS operates with (each step needs the previous mode) */
	if (conn->mode < IEEE80211_CONN_MODE_HT || !elems->ht_operation ||
	    !sband->ht_cap.ht_supported || chan->band == NL80211_BAND_6GHZ) {
		if (chan->band == NL80211_BAND_6GHZ &&
		    conn->mode >= IEEE80211_CONN_MODE_HE &&
		    elems->he_operation &&
		    n80211_he_6ghz_oper(chan, elems->he_operation, &c)) {
			if (conn->mode >= IEEE80211_CONN_MODE_EHT &&
			    elems->eht_operation)
				n80211_eht_oper(chan, elems->eht_operation, &c);
			goto clamp;
		}
		if (conn->mode > IEEE80211_CONN_MODE_LEGACY &&
		    chan->band != NL80211_BAND_6GHZ)
			conn->mode = IEEE80211_CONN_MODE_LEGACY;
		goto clamp;
	}
	c.width = NL80211_CHAN_WIDTH_20;
	c.center_freq1 = chan->center_freq;
	if (elems->ht_operation->ht_param & IEEE80211_HT_PARAM_CHAN_WIDTH_ANY) {
		switch (elems->ht_operation->ht_param &
			IEEE80211_HT_PARAM_CHA_SEC_OFFSET) {
		case IEEE80211_HT_PARAM_CHA_SEC_ABOVE:
			c.width = NL80211_CHAN_WIDTH_40;
			c.center_freq1 = chan->center_freq + 10;
			break;
		case IEEE80211_HT_PARAM_CHA_SEC_BELOW:
			c.width = NL80211_CHAN_WIDTH_40;
			c.center_freq1 = chan->center_freq - 10;
			break;
		default:
			break;
		}
	}
	if (conn->mode < IEEE80211_CONN_MODE_VHT ||
	    chan->band == NL80211_BAND_2GHZ || !elems->vht_operation ||
	    !sband->vht_cap.vht_supported) {
		if (conn->mode > IEEE80211_CONN_MODE_HT &&
		    chan->band != NL80211_BAND_2GHZ &&
		    (!elems->vht_operation || !sband->vht_cap.vht_supported) &&
		    !(elems->he_operation && conn->mode >= IEEE80211_CONN_MODE_HE))
			conn->mode = IEEE80211_CONN_MODE_HT;
		goto eht;
	}
	{
		struct cfg80211_chan_def v = c;

		if (n80211_vht_oper(chan, elems->vht_operation,
				    elems->ht_operation, &v))
			c = v;
	}
eht:
	if (conn->mode >= IEEE80211_CONN_MODE_EHT && elems->eht_operation) {
		struct cfg80211_chan_def e = c;

		if (n80211_eht_oper(chan, elems->eht_operation, &e) &&
		    nl80211_chan_width_to_mhz(e.width) >
			    nl80211_chan_width_to_mhz(c.width))
			c = e;
	}

clamp:
	/* not wider than we can do or were asked to */
	own = sdata ? n80211_own_bw_limit(sband, sdata) :
		      IEEE80211_CONN_BW_LIMIT_320;
	if (conn->bw_limit > own)
		conn->bw_limit = own;
	if (!cfg80211_chandef_valid(&c)) {
		/* a broken AP: fall back to 20 MHz on the control channel */
		cfg80211_chandef_create(&c, chan,
					conn->mode >= IEEE80211_CONN_MODE_HT ?
						NL80211_CHAN_HT20 :
						NL80211_CHAN_NO_HT);
	}
	while (n80211_chandef_bw(&c) > conn->bw_limit && tries++ < 8)
		ieee80211_chandef_downgrade_n80211(&c, conn);
	/* and usable under the regulatory rules (an inconsistent operation
	 * element ends at 20 MHz on the control channel) */
	tries = 0;
	while (tries++ < 8) {
		if (!cfg80211_chandef_valid(&c)) {
			cfg80211_chandef_create(&c, chan,
						conn->mode >= IEEE80211_CONN_MODE_HT ?
							NL80211_CHAN_HT20 :
							NL80211_CHAN_NO_HT);
			if (conn->bw_limit > IEEE80211_CONN_BW_LIMIT_20)
				conn->bw_limit = IEEE80211_CONN_BW_LIMIT_20;
		}
		if (cfg80211_chandef_usable(local->hw.wiphy, &c,
					    IEEE80211_CHAN_DISABLED))
			break;
		if (c.width == NL80211_CHAN_WIDTH_20_NOHT)
			return -EINVAL;
		ieee80211_chandef_downgrade_n80211(&c, conn);
	}
	if (!cfg80211_chandef_valid(&c) ||
	    !cfg80211_chandef_usable(local->hw.wiphy, &c,
				     IEEE80211_CHAN_DISABLED))
		return -EINVAL;
	if (c.width == NL80211_CHAN_WIDTH_20_NOHT &&
	    conn->mode > IEEE80211_CONN_MODE_LEGACY &&
	    chan->band != NL80211_BAND_6GHZ)
		conn->mode = IEEE80211_CONN_MODE_LEGACY;
	conn->bw_limit = min(conn->bw_limit, n80211_chandef_bw(&c));
	*out = c;
	return 0;
}

int ieee80211_chandef_from_elems(struct ieee80211_local *local,
				 struct ieee80211_channel *chan,
				 const struct ieee802_11_elems *elems,
				 struct ieee80211_conn_settings *conn,
				 struct cfg80211_chan_def *out)
{
	return ieee80211_chandef_from_elems_sdata(NULL, local, chan, elems,
						  conn, out);
}

/* ===========================================================================
 * Rates
 * ======================================================================== */

u32 ieee80211_sta_get_rates(struct ieee80211_sub_if_data *sdata,
			    const struct ieee802_11_elems *elems,
			    enum nl80211_band band, u32 *basic_rates)
{
	struct ieee80211_supported_band *sband;
	size_t num_rates;
	u32 supp_rates;
	int i, j;

	sband = sdata->local->hw.wiphy->bands[band];
	if (WARN_ON(!sband))
		return 1;
	num_rates = sband->n_bitrates;
	supp_rates = 0;
	for (i = 0; i < elems->supp_rates_len + elems->ext_supp_rates_len;
	     i++) {
		u8 rate = 0;
		int own_rate;
		bool is_basic;

		if (i < elems->supp_rates_len)
			rate = elems->supp_rates[i];
		else if (elems->ext_supp_rates)
			rate = elems->ext_supp_rates[i - elems->supp_rates_len];
		own_rate = 5 * (rate & 0x7f);
		is_basic = !!(rate & 0x80);
		if (is_basic && (rate & 0x7f) == BSS_MEMBERSHIP_SELECTOR_HT_PHY)
			continue;
		for (j = 0; j < (int)num_rates; j++) {
			int brate = sband->bitrates[j].bitrate;

			if (brate == own_rate) {
				supp_rates |= BIT(j);
				if (basic_rates && is_basic)
					*basic_rates |= BIT(j);
			}
		}
	}
	return supp_rates;
}

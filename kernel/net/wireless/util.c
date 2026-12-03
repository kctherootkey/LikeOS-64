/* LikeOS wireless core -- utilities the drivers, net80211 and the core
 * share: channel numbers and frequencies, rates, 802.11 header lengths,
 * 802.11 <-> 802.3 conversion and A-MSDU splitting, element search and
 * (de)fragmentation, operating classes, interface combinations, bit rate
 * calculation, key setting validation.
 *
 * Everything here works on what the caller passes in; frames and
 * elements are length-checked before every access.  No locks unless
 * stated.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "core.h"
#include <kernel/crypto/crypto80211.h>

/* 802.2 LLC/SNAP headers of encapsulated Ethernet frames */
const unsigned char rfc1042_header[6] __aligned(2) = {
	0xaa, 0xaa, 0x03, 0x00, 0x00, 0x00
};
const unsigned char bridge_tunnel_header[6] __aligned(2) = {
	0xaa, 0xaa, 0x03, 0x00, 0x00, 0xf8
};

/* ---- channels and frequencies ---- */

u32 ieee80211_channel_to_freq_khz(int chan, enum nl80211_band band)
{
	if (chan <= 0)
		return 0;
	switch (band) {
	case NL80211_BAND_2GHZ:
	case NL80211_BAND_LC:
		if (chan == 14)
			return MHZ_TO_KHZ(2484);
		if (chan < 14)
			return MHZ_TO_KHZ(2407 + chan * 5);
		break;
	case NL80211_BAND_5GHZ:
		/* 4.9 GHz channels 182..196 (Japan) */
		if (chan >= 182 && chan <= 196)
			return MHZ_TO_KHZ(4000 + chan * 5);
		return MHZ_TO_KHZ(5000 + chan * 5);
	case NL80211_BAND_6GHZ:
		/* channel 2 is 5935 MHz, the rest from 5950 MHz */
		if (chan == 2)
			return MHZ_TO_KHZ(5935);
		if (chan <= 253)
			return MHZ_TO_KHZ(5950 + chan * 5);
		break;
	case NL80211_BAND_60GHZ:
		if (chan < 7)
			return MHZ_TO_KHZ(56160 + chan * 2160);
		break;
	case NL80211_BAND_S1GHZ:
		return 902000 + (u32)chan * 500;
	default:
		break;
	}
	return 0;
}

int ieee80211_freq_khz_to_channel(u32 freq_khz)
{
	u32 freq = KHZ_TO_MHZ(freq_khz);

	if (freq_khz < MHZ_TO_KHZ(1000)) {
		if (freq_khz < 902000 || freq_khz > 928000)
			return 0;
		return (int)((freq_khz - 902000) / 500);
	}
	if (freq == 2484)
		return 14;
	if (freq < 2484)
		return freq >= 2407 ? (int)(freq - 2407) / 5 : 0;
	if (freq >= 4910 && freq <= 4980)
		return (int)(freq - 4000) / 5;
	if (freq < 5925)
		return freq >= 5000 ? (int)(freq - 5000) / 5 : 0;
	if (freq == 5935)
		return 2;
	if (freq <= 45000) /* below the DMG band */
		return (int)(freq - 5950) / 5;
	if (freq >= 58320 && freq <= 70200)
		return (int)(freq - 56160) / 2160;
	return 0;
}

struct ieee80211_channel *ieee80211_get_channel_khz(struct wiphy *wiphy,
						    u32 freq)
{
	for (int b = 0; b < NUM_NL80211_BANDS; b++) {
		struct ieee80211_supported_band *sband = wiphy->bands[b];

		if (!sband)
			continue;
		for (int i = 0; i < sband->n_channels; i++) {
			struct ieee80211_channel *chan = &sband->channels[i];

			if (ieee80211_channel_to_khz(chan) == freq)
				return chan;
		}
	}
	return NULL;
}

unsigned int ieee80211_get_num_supported_channels(struct wiphy *wiphy)
{
	unsigned int n = 0;

	for (int b = 0; b < NUM_NL80211_BANDS; b++)
		if (wiphy->bands[b])
			n += (unsigned int)wiphy->bands[b]->n_channels;
	return n;
}

/* ---- rates ---- */

/* The mandatory rates of a band (set when the wiphy registers). */
void cfg80211_set_mandatory_flags_band(struct ieee80211_supported_band *sband)
{
	bool want;

	switch (sband->band) {
	case NL80211_BAND_5GHZ:
	case NL80211_BAND_6GHZ:
		want = false;
		for (int i = 0; i < sband->n_bitrates; i++) {
			if (sband->bitrates[i].bitrate == 60 ||
			    sband->bitrates[i].bitrate == 120 ||
			    sband->bitrates[i].bitrate == 240) {
				sband->bitrates[i].flags |= IEEE80211_RATE_MANDATORY_A;
				want = true;
			}
		}
		WARN_ON(!want);
		break;
	case NL80211_BAND_2GHZ:
	case NL80211_BAND_LC:
		want = false;
		for (int i = 0; i < sband->n_bitrates; i++) {
			switch (sband->bitrates[i].bitrate) {
			case 10:
			case 20:
			case 55:
			case 110:
				sband->bitrates[i].flags |=
					IEEE80211_RATE_MANDATORY_B |
					IEEE80211_RATE_MANDATORY_G;
				want = true;
				break;
			case 60:
			case 120:
			case 240:
				sband->bitrates[i].flags |= IEEE80211_RATE_MANDATORY_G;
				fallthrough;
			default:
				sband->bitrates[i].flags |= IEEE80211_RATE_ERP_G;
			}
		}
		WARN_ON(!want);
		break;
	default:
		break;
	}
}

u32 ieee80211_mandatory_rates(struct ieee80211_supported_band *sband)
{
	enum ieee80211_rate_flags mandatory_flag;
	u32 mandatory_rates = 0;

	if (WARN_ON(!sband))
		return 1;
	if (sband->band == NL80211_BAND_2GHZ || sband->band == NL80211_BAND_LC)
		mandatory_flag = IEEE80211_RATE_MANDATORY_B;
	else
		mandatory_flag = IEEE80211_RATE_MANDATORY_A;
	for (int i = 0; i < sband->n_bitrates; i++)
		if (sband->bitrates[i].flags & mandatory_flag)
			mandatory_rates |= BIT(i);
	return mandatory_rates;
}

const struct ieee80211_rate *
ieee80211_get_response_rate(struct ieee80211_supported_band *sband,
			    u32 basic_rates, int bitrate)
{
	struct ieee80211_rate *result = &sband->bitrates[0];

	for (int i = 0; i < sband->n_bitrates; i++) {
		if (!(basic_rates & BIT(i)))
			continue;
		if (sband->bitrates[i].bitrate > bitrate)
			continue;
		result = &sband->bitrates[i];
	}
	return result;
}

int ieee80211_get_ratemask(struct ieee80211_supported_band *sband,
			   const u8 *rates, unsigned int n_rates, u32 *mask)
{
	if (!sband)
		return -EINVAL;
	if (n_rates == 0 || n_rates > NL80211_MAX_SUPP_RATES)
		return -EINVAL;
	*mask = 0;
	for (unsigned int i = 0; i < n_rates; i++) {
		int rate = (rates[i] & 0x7f) * 5;
		bool found = false;

		for (int j = 0; j < sband->n_bitrates; j++) {
			if (sband->bitrates[j].bitrate == rate) {
				found = true;
				*mask |= BIT(j);
				break;
			}
		}
		if (!found)
			return -EINVAL;
	}
	/* mask must have at least one bit set here since we didn't accept a
	 * 0-length rates array nor allowed entries in it that aren't valid */
	return 0;
}

/* Data rates from first principles: data subcarriers x bits per
 * subcarrier x coding rate x streams / symbol time.  Units: 100 kbit/s,
 * rounded. */
struct mcs_mod {
	u8 bits; /* coded bits per subcarrier */
	u8 rnum, rden; /* coding rate */
};

static const struct mcs_mod mcs_table[16] = {
	{ 1, 1, 2 },  { 2, 1, 2 },  { 2, 3, 4 },  { 4, 1, 2 },
	{ 4, 3, 4 },  { 6, 2, 3 },  { 6, 3, 4 },  { 6, 5, 6 },
	{ 8, 3, 4 },  { 8, 5, 6 },  { 10, 3, 4 }, { 10, 5, 6 },
	{ 12, 3, 4 }, { 12, 5, 6 }, { 1, 1, 2 },  { 1, 1, 2 },
};

/* sym_tenths_us: symbol time incl. guard interval in tenths of us */
static u32 ofdm_rate(u32 nsd, u8 mcs, u32 nss, u32 sym_tenths_us)
{
	const struct mcs_mod *m = &mcs_table[mcs & 15];
	u64 num = (u64)nsd * m->bits * m->rnum * nss * 100;
	u64 den = (u64)m->rden * sym_tenths_us;

	return (u32)((num + den / 2) / den);
}

static u32 cfg80211_calculate_bitrate_ht(struct rate_info *rate)
{
	u32 nsd = rate->bw == RATE_INFO_BW_40 ? 108 : 52;
	u32 streams;

	/* HT MCS 32: 6 Mbit/s duplicate */
	if (rate->mcs == 32)
		return 60;
	if (WARN_ON_ONCE(rate->mcs >= 32))
		return 0;
	streams = (rate->mcs >> 3) + 1;
	return ofdm_rate(nsd, rate->mcs & 7, streams,
			 rate->flags & RATE_INFO_FLAGS_SHORT_GI ? 36 : 40);
}

static u32 cfg80211_calculate_bitrate_vht(struct rate_info *rate)
{
	u32 nsd;

	switch (rate->bw) {
	case RATE_INFO_BW_20:
		nsd = 52;
		/* MCS 9 at 20 MHz exists only with 3 or 6 streams; the
		 * others are still reported by some devices */
		break;
	case RATE_INFO_BW_40:
		nsd = 108;
		break;
	case RATE_INFO_BW_80:
		nsd = 234;
		break;
	case RATE_INFO_BW_160:
		nsd = 468;
		break;
	default:
		WARN_ON_ONCE(1);
		return 0;
	}
	if (WARN_ON_ONCE(rate->mcs > 11 || rate->nss < 1 || rate->nss > 8))
		return 0;
	return ofdm_rate(nsd, rate->mcs, rate->nss,
			 rate->flags & RATE_INFO_FLAGS_SHORT_GI ? 36 : 40);
}

/* data subcarriers of an HE/EHT resource unit */
static u32 he_ru_nsd(u8 ru)
{
	switch (ru) {
	case NL80211_RATE_INFO_HE_RU_ALLOC_26:
		return 24;
	case NL80211_RATE_INFO_HE_RU_ALLOC_52:
		return 48;
	case NL80211_RATE_INFO_HE_RU_ALLOC_106:
		return 102;
	case NL80211_RATE_INFO_HE_RU_ALLOC_242:
		return 234;
	case NL80211_RATE_INFO_HE_RU_ALLOC_484:
		return 468;
	case NL80211_RATE_INFO_HE_RU_ALLOC_996:
		return 980;
	case NL80211_RATE_INFO_HE_RU_ALLOC_2x996:
		return 1960;
	default:
		return 0;
	}
}

static u32 he_gi_tenths(u8 gi)
{
	/* 12.8 us DFT plus 0.8 / 1.6 / 3.2 us */
	switch (gi) {
	case NL80211_RATE_INFO_HE_GI_0_8:
		return 136;
	case NL80211_RATE_INFO_HE_GI_1_6:
		return 144;
	default:
		return 160;
	}
}

static u32 cfg80211_calculate_bitrate_he(struct rate_info *rate)
{
	u32 nsd, r;

	if (WARN_ON_ONCE(rate->mcs > 13))
		return 0;
	if (WARN_ON_ONCE(rate->he_gi > NL80211_RATE_INFO_HE_GI_3_2))
		return 0;
	if (WARN_ON_ONCE(rate->he_ru_alloc > NL80211_RATE_INFO_HE_RU_ALLOC_2x996))
		return 0;
	if (WARN_ON_ONCE(rate->nss < 1 || rate->nss > 8))
		return 0;
	switch (rate->bw) {
	case RATE_INFO_BW_20:
		nsd = 234;
		break;
	case RATE_INFO_BW_40:
		nsd = 468;
		break;
	case RATE_INFO_BW_80:
		nsd = 980;
		break;
	case RATE_INFO_BW_160:
		nsd = 1960;
		break;
	case RATE_INFO_BW_HE_RU:
		nsd = he_ru_nsd(rate->he_ru_alloc);
		break;
	default:
		WARN_ON_ONCE(1);
		return 0;
	}
	if (!nsd)
		return 0;
	r = ofdm_rate(nsd, rate->mcs, rate->nss, he_gi_tenths(rate->he_gi));
	if (rate->he_dcm)
		r /= 2;
	return r;
}

static u32 eht_ru_nsd(u8 ru)
{
	switch (ru) {
	case NL80211_RATE_INFO_EHT_RU_ALLOC_26:
		return 24;
	case NL80211_RATE_INFO_EHT_RU_ALLOC_52:
		return 48;
	case NL80211_RATE_INFO_EHT_RU_ALLOC_52P26:
		return 72;
	case NL80211_RATE_INFO_EHT_RU_ALLOC_106:
		return 102;
	case NL80211_RATE_INFO_EHT_RU_ALLOC_106P26:
		return 126;
	case NL80211_RATE_INFO_EHT_RU_ALLOC_242:
		return 234;
	case NL80211_RATE_INFO_EHT_RU_ALLOC_484:
		return 468;
	case NL80211_RATE_INFO_EHT_RU_ALLOC_484P242:
		return 702;
	case NL80211_RATE_INFO_EHT_RU_ALLOC_996:
		return 980;
	case NL80211_RATE_INFO_EHT_RU_ALLOC_996P484:
		return 1448;
	case NL80211_RATE_INFO_EHT_RU_ALLOC_996P484P242:
		return 1682;
	case NL80211_RATE_INFO_EHT_RU_ALLOC_2x996:
		return 1960;
	case NL80211_RATE_INFO_EHT_RU_ALLOC_2x996P484:
		return 2428;
	case NL80211_RATE_INFO_EHT_RU_ALLOC_3x996:
		return 2940;
	case NL80211_RATE_INFO_EHT_RU_ALLOC_3x996P484:
		return 3408;
	case NL80211_RATE_INFO_EHT_RU_ALLOC_4x996:
		return 3920;
	default:
		return 0;
	}
}

static u32 cfg80211_calculate_bitrate_eht(struct rate_info *rate)
{
	u32 nsd, r;

	if (WARN_ON_ONCE(rate->mcs > 15))
		return 0;
	if (WARN_ON_ONCE(rate->eht_gi > NL80211_RATE_INFO_EHT_GI_3_2))
		return 0;
	if (WARN_ON_ONCE(rate->nss < 1 || rate->nss > 8))
		return 0;
	switch (rate->bw) {
	case RATE_INFO_BW_20:
		nsd = 234;
		break;
	case RATE_INFO_BW_40:
		nsd = 468;
		break;
	case RATE_INFO_BW_80:
		nsd = 980;
		break;
	case RATE_INFO_BW_160:
		nsd = 1960;
		break;
	case RATE_INFO_BW_320:
		nsd = 3920;
		break;
	case RATE_INFO_BW_EHT_RU:
		nsd = eht_ru_nsd(rate->eht_ru_alloc);
		break;
	default:
		WARN_ON_ONCE(1);
		return 0;
	}
	if (!nsd)
		return 0;
	r = ofdm_rate(nsd, rate->mcs, rate->nss, he_gi_tenths(rate->eht_gi));
	/* MCS 14 and 15: BPSK with dual carrier modulation (14 also
	 * duplicated) */
	if (rate->mcs == 15)
		r /= 2;
	else if (rate->mcs == 14)
		r /= 4;
	return r;
}

u32 cfg80211_calculate_bitrate(struct rate_info *rate)
{
	if (rate->flags & RATE_INFO_FLAGS_MCS)
		return cfg80211_calculate_bitrate_ht(rate);
	if (rate->flags & RATE_INFO_FLAGS_VHT_MCS)
		return cfg80211_calculate_bitrate_vht(rate);
	if (rate->flags & RATE_INFO_FLAGS_HE_MCS)
		return cfg80211_calculate_bitrate_he(rate);
	if (rate->flags & (RATE_INFO_FLAGS_EHT_MCS | RATE_INFO_FLAGS_UHR_MCS))
		return cfg80211_calculate_bitrate_eht(rate);
	if (rate->flags & (RATE_INFO_FLAGS_DMG | RATE_INFO_FLAGS_EDMG |
			   RATE_INFO_FLAGS_EXTENDED_SC_DMG |
			   RATE_INFO_FLAGS_S1G_MCS))
		return 0; /* not supported by any driver here */
	return rate->legacy;
}

int ieee80211_get_vht_max_nss(struct ieee80211_vht_cap *cap,
			      enum ieee80211_vht_chanwidth bw, int mcs,
			      bool ext_nss_bw_capable, unsigned int max_vht_nss)
{
	u16 map = le16_to_cpu(cap->supp_mcs.rx_mcs_map);
	int ext_nss_bw, supp_width, mcs_encoding;

	if (map == 0xffff)
		return 0;
	if (WARN_ON(mcs > 9 || max_vht_nss > 8))
		return 0;
	mcs_encoding = mcs <= 7 ? 0 : (mcs == 8 ? 1 : 2);
	if (!max_vht_nss) {
		/* the most streams that carry this MCS */
		for (int i = 7; i >= 0; i--) {
			int supp = (map >> (2 * i)) & 3;

			if (supp == 3)
				continue;
			if (supp >= mcs_encoding) {
				max_vht_nss = (unsigned int)i + 1;
				break;
			}
		}
	}
	if (!(cap->supp_mcs.tx_mcs_map &
	      cpu_to_le16(IEEE80211_VHT_EXT_NSS_BW_CAPABLE)))
		return (int)max_vht_nss;
	ext_nss_bw = le32_get_bits(cap->vht_cap_info,
				   IEEE80211_VHT_CAP_EXT_NSS_BW_MASK);
	supp_width = le32_get_bits(cap->vht_cap_info,
				   IEEE80211_VHT_CAP_SUPP_CHAN_WIDTH_MASK);
	if (!ext_nss_bw_capable)
		ext_nss_bw = 0;
	if (supp_width == 3)
		return 0;
	if (supp_width == 2 && (ext_nss_bw == 1 || ext_nss_bw == 2))
		return 0;
	/* the special cases of the extended-NSS table; the others carry
	 * the stream count unchanged */
	switch (bw) {
	case IEEE80211_VHT_CHANWIDTH_USE_HT:
	case IEEE80211_VHT_CHANWIDTH_80MHZ:
		if ((supp_width == 1 || supp_width == 2) && ext_nss_bw == 3)
			return 2 * (int)max_vht_nss;
		break;
	case IEEE80211_VHT_CHANWIDTH_160MHZ:
		if (supp_width == 0 && (ext_nss_bw == 1 || ext_nss_bw == 2))
			return (int)max_vht_nss / 2;
		if (supp_width == 0 && ext_nss_bw == 3)
			return (3 * (int)max_vht_nss) / 4;
		if (supp_width == 1 && ext_nss_bw == 3)
			return 2 * (int)max_vht_nss;
		break;
	case IEEE80211_VHT_CHANWIDTH_80P80MHZ:
		if (supp_width == 0 && ext_nss_bw == 1)
			return 0;
		if (supp_width == 0 && ext_nss_bw == 2)
			return (int)max_vht_nss / 2;
		if (supp_width == 0 && ext_nss_bw == 3)
			return (3 * (int)max_vht_nss) / 4;
		if (supp_width == 1 && ext_nss_bw == 0)
			return 0;
		if (supp_width == 1 && ext_nss_bw == 1)
			return (int)max_vht_nss / 2;
		if (supp_width == 1 && ext_nss_bw == 2)
			return (3 * (int)max_vht_nss) / 4;
		break;
	}
	return (int)max_vht_nss;
}

/* ---- 802.11 headers ---- */

unsigned int __attribute_const__ ieee80211_hdrlen(__le16 fc)
{
	unsigned int hdrlen = 24;

	if (ieee80211_is_ext(fc))
		return 4;
	if (ieee80211_is_data(fc)) {
		if (ieee80211_has_a4(fc))
			hdrlen = 30;
		if (ieee80211_is_data_qos(fc)) {
			hdrlen += IEEE80211_QOS_CTL_LEN;
			if (ieee80211_has_order(fc))
				hdrlen += IEEE80211_HT_CTL_LEN;
		}
		return hdrlen;
	}
	if (ieee80211_is_mgmt(fc)) {
		if (ieee80211_has_order(fc))
			hdrlen += IEEE80211_HT_CTL_LEN;
		return hdrlen;
	}
	if (ieee80211_is_ctl(fc)) {
		/* ACK and CTS (subtypes 0xD0 and 0xC0) are 10 bytes, the
		 * other control frames 16 */
		if ((fc & cpu_to_le16(0x00E0)) == cpu_to_le16(0x00C0))
			return 10;
		return 16;
	}
	return hdrlen;
}

unsigned int ieee80211_get_hdrlen_from_skb(const struct sk_buff *skb)
{
	const struct ieee80211_hdr *hdr =
		(const struct ieee80211_hdr *)skb->data;
	unsigned int hdrlen;

	if (unlikely(skb->len < 10))
		return 0;
	hdrlen = ieee80211_hdrlen(hdr->frame_control);
	if (unlikely(hdrlen > skb->len))
		return 0;
	return hdrlen;
}

static unsigned int __ieee80211_get_mesh_hdrlen(u8 flags)
{
	int ae = flags & MESH_FLAGS_AE;

	/* 802.11-2012, 8.2.4.7.3 */
	switch (ae) {
	default:
	case 0:
		return 6;
	case MESH_FLAGS_AE_A4:
		return 12;
	case MESH_FLAGS_AE_A5_A6:
		return 18;
	}
}

unsigned int ieee80211_get_mesh_hdrlen(struct ieee80211s_hdr *meshhdr)
{
	return __ieee80211_get_mesh_hdrlen(meshhdr->flags);
}

bool ieee80211_get_8023_tunnel_proto(const void *hdr, __be16 *proto)
{
	const __be16 *hdr_proto = (const __be16 *)((const u8 *)hdr + ETH_ALEN);

	if (!(ether_addr_equal(hdr, rfc1042_header) &&
	      *hdr_proto != htons(ETH_P_AARP) &&
	      *hdr_proto != htons(ETH_P_IPX)) &&
	    !ether_addr_equal(hdr, bridge_tunnel_header))
		return false;
	*proto = *hdr_proto;
	return true;
}

int ieee80211_strip_8023_mesh_hdr(struct sk_buff *skb)
{
	struct {
		struct ethhdr eth;
		u8 flags;
	} __packed payload;
	const u8 *mesh_addr;
	unsigned int hdrlen;
	__be16 proto;

	/* the frame may be in pieces: the fixed part copied out, the rest
	 * pulled into the linear part before it is read */
	if (skb_copy_bits(skb, 0, &payload, sizeof(payload)))
		return -EINVAL;
	hdrlen = sizeof(payload.eth) + __ieee80211_get_mesh_hdrlen(payload.flags);
	if (pskb_may_pull(skb, hdrlen + 8) &&
	    ieee80211_get_8023_tunnel_proto(skb->data + hdrlen, &proto)) {
		payload.eth.h_proto = proto;
		hdrlen += ETH_ALEN + 2;
	} else if (!pskb_may_pull(skb, hdrlen)) {
		return -EINVAL;
	} else {
		payload.eth.h_proto = htons(skb->len - hdrlen);
	}
	mesh_addr = skb->data + sizeof(payload.eth) + ETH_ALEN;
	switch (payload.flags & MESH_FLAGS_AE) {
	case MESH_FLAGS_AE_A4:
		memcpy(&payload.eth.h_source, mesh_addr, ETH_ALEN);
		break;
	case MESH_FLAGS_AE_A5_A6:
		memcpy(&payload.eth, mesh_addr, 2 * ETH_ALEN);
		break;
	default:
		break;
	}
	skb_pull(skb, hdrlen - sizeof(payload.eth));
	memcpy(skb->data, &payload.eth, sizeof(payload.eth));
	return 0;
}

/* The 802.11 header of a received data frame (in the linear part, the
 * receive path pulled it) becomes an Ethernet header: in place
 * (ehdr NULL, pushed in front of the payload) or into *ehdr (the frame
 * then starts at the payload: an A-MSDU's subframes).  The payload may
 * be in pieces: the LLC/SNAP header is copied out to look at it. */
int ieee80211_data_to_8023_exthdr(struct sk_buff *skb, struct ethhdr *ehdr,
				  const u8 *addr, enum nl80211_iftype iftype,
				  u8 data_offset, bool is_amsdu)
{
	struct ieee80211_hdr *hdr = (struct ieee80211_hdr *)skb->data;
	struct {
		u8 hdr[ETH_ALEN] __aligned(2);
		__be16 proto;
	} payload;
	struct ethhdr tmp;
	unsigned int hdrlen;
	__be16 proto;

	if (skb->len < 24 || skb_headlen(skb) < 24)
		return -1;
	if (unlikely(!ieee80211_is_data_present(hdr->frame_control)))
		return -1;
	hdrlen = ieee80211_hdrlen(hdr->frame_control) + data_offset;
	if (skb->len < hdrlen || skb_headlen(skb) < hdrlen - data_offset)
		return -1;

	/* the addresses by ToDS/FromDS:
	 *   0 0: DA SA BSSID      0 1: DA BSSID SA
	 *   1 0: BSSID SA DA      1 1: RA TA DA SA */
	memcpy(tmp.h_dest, ieee80211_get_DA(hdr), ETH_ALEN);
	memcpy(tmp.h_source, ieee80211_get_SA(hdr), ETH_ALEN);

	switch (hdr->frame_control &
		cpu_to_le16(IEEE80211_FCTL_TODS | IEEE80211_FCTL_FROMDS)) {
	case cpu_to_le16(IEEE80211_FCTL_TODS):
		if (unlikely(iftype != NL80211_IFTYPE_AP &&
			     iftype != NL80211_IFTYPE_AP_VLAN &&
			     iftype != NL80211_IFTYPE_P2P_GO))
			return -1;
		break;
	case cpu_to_le16(IEEE80211_FCTL_TODS | IEEE80211_FCTL_FROMDS):
		if (unlikely(iftype != NL80211_IFTYPE_MESH_POINT &&
			     iftype != NL80211_IFTYPE_AP_VLAN &&
			     iftype != NL80211_IFTYPE_STATION))
			return -1;
		break;
	case cpu_to_le16(IEEE80211_FCTL_FROMDS):
		if ((iftype != NL80211_IFTYPE_STATION &&
		     iftype != NL80211_IFTYPE_P2P_CLIENT &&
		     iftype != NL80211_IFTYPE_MESH_POINT) ||
		    (is_multicast_ether_addr(tmp.h_dest) &&
		     ether_addr_equal(tmp.h_source, addr)))
			return -1;
		break;
	case cpu_to_le16(0):
		if (iftype != NL80211_IFTYPE_ADHOC &&
		    iftype != NL80211_IFTYPE_STATION &&
		    iftype != NL80211_IFTYPE_OCB)
			return -1;
		break;
	}

	if (likely(!is_amsdu && iftype != NL80211_IFTYPE_MESH_POINT &&
		   !skb_copy_bits(skb, hdrlen, &payload, sizeof(payload)) &&
		   ieee80211_get_8023_tunnel_proto(&payload, &proto))) {
		/* RFC 1042 or bridge tunnel encapsulation: dropped */
		tmp.h_proto = proto;
		hdrlen += ETH_ALEN + 2;
		skb_postpull_rcsum(skb, &payload, ETH_ALEN + 2);
	} else {
		tmp.h_proto = htons(skb->len - hdrlen);
	}
	if (!pskb_pull(skb, hdrlen))
		return -1;
	if (!ehdr) {
		if (skb_headroom(skb) < sizeof(struct ethhdr))
			return -1;
		ehdr = (struct ethhdr *)skb_push(skb, sizeof(struct ethhdr));
	}
	memcpy(ehdr, &tmp, sizeof(tmp));
	return 0;
}

/* The length of an A-MSDU subframe's mesh control field (0 without):
 * the subframe's first payload byte (the mesh flags) is at `off'. */
static int ieee80211_amsdu_mesh_len(const struct sk_buff *skb, unsigned int off,
				    unsigned int len, u8 mesh_hdr)
{
	unsigned int hlen;
	u8 flags;

	if (!mesh_hdr)
		return 0;
	if (len < 1 || skb_copy_bits(skb, off, &flags, 1))
		return -1;
	hlen = __ieee80211_get_mesh_hdrlen(flags);
	if (hlen > len)
		return -1;
	return (int)hlen;
}

/* Every subframe of an A-MSDU (skb at the first subframe header) lies
 * within the frame; the padding after the last one may be missing. */
bool ieee80211_is_valid_amsdu(struct sk_buff *skb, u8 mesh_hdr)
{
	unsigned int offset = 0;

	while (offset < skb->len) {
		unsigned int remaining = skb->len - offset;
		unsigned int sublen;
		__be16 len_be;
		int mlen;

		if (remaining < sizeof(struct ethhdr) ||
		    skb_copy_bits(skb, offset + 2 * ETH_ALEN, &len_be,
				  sizeof(len_be)))
			return false;
		sublen = be16_to_cpu(len_be);
		if (sublen > remaining - sizeof(struct ethhdr))
			return false;
		mlen = ieee80211_amsdu_mesh_len(skb, offset + sizeof(struct ethhdr),
						sublen, mesh_hdr);
		if (mlen < 0)
			return false;
		offset += sizeof(struct ethhdr) + sublen;
		offset = ALIGN(offset, 4);
	}
	return true;
}

/* A subframe's `len' payload bytes at `off' of the A-MSDU `skb' as a new
 * frame with `hlen' bytes of headroom (plus room for the Ethernet header
 * it gets).  With `share', the bytes in skb's page fragments are not
 * copied: the new frame refers to the same pages (one more use of each);
 * only the bytes in skb's linear part, and at least the first `min_len'
 * (the headers the network core reads), are copied into the new frame's
 * linear part.  Without `share' every byte is copied.  NULL without
 * memory. */
static struct sk_buff *ieee80211_amsdu_subframe(struct sk_buff *skb,
						unsigned int hlen,
						unsigned int off,
						unsigned int len, bool share,
						unsigned int min_len)
{
	unsigned int copy = len, pos, end;
	struct skb_shared_info *sh = skb_shinfo(skb);
	struct sk_buff *frame;

	if (share) {
		unsigned int in_head = off < skb_headlen(skb) ?
					       skb_headlen(skb) - off : 0;

		copy = max(min(len, min_len), min(len, in_head));
	}
	/* two more bytes of room: the IP header after the 14-byte Ethernet
	 * header the frame gets ends up 4-byte aligned */
	frame = dev_alloc_skb(hlen + sizeof(struct ethhdr) + 2 + copy);
	if (!frame)
		return NULL;
	frame->priority = skb->priority;
	skb_reserve(frame, hlen + sizeof(struct ethhdr) + 2);
	if (skb_copy_bits(skb, off, skb_put(frame, copy), copy))
		goto fail;
	off += copy;
	end = off + len - copy;
	/* the rest from the fragments that hold it (pos: where the current
	 * fragment starts in the frame) */
	pos = skb_headlen(skb);
	for (unsigned int i = 0; off < end && i < sh->nr_frags; i++) {
		skb_frag_t *frag = &sh->frags[i];
		unsigned int fend = pos + skb_frag_size(frag);

		if (off < fend) {
			unsigned int n = min(end, fend) - off;
			int nr = skb_shinfo(frame)->nr_frags;

			if (nr >= MAX_SKB_FRAGS)
				goto fail;
			/* the frame's own use of the page, charged as the
			 * whole fragment (the buffer it keeps alive) */
			__skb_frag_ref(frag);
			skb_add_rx_frag(frame, nr, skb_frag_page(frag),
					(int)(skb_frag_off(frag) + (off - pos)),
					(int)n, skb_frag_size(frag));
			off += n;
		}
		pos = fend;
	}
	if (off != end)
		goto fail;
	return frame;
fail:
	dev_kfree_skb(frame);
	return NULL;
}

/* Split an A-MSDU (skb at the first subframe header) into its MSDUs as
 * Ethernet frames on `list'; skb is consumed.  A frame whose payload is
 * in page fragments (and has no frag_list) keeps it there: each subframe
 * gets a copy of its first bytes and shares the pages for the rest.  A
 * linear frame's subframes are copied, except the last one, which is the
 * frame itself.  A malformed A-MSDU is dropped whole (the subframes
 * split so far too). */
void ieee80211_amsdu_to_8023s(struct sk_buff *skb, struct sk_buff_head *list,
			      const u8 *addr, enum nl80211_iftype iftype,
			      const unsigned int extra_headroom,
			      const u8 *check_da, const u8 *check_sa,
			      u8 mesh_control)
{
	unsigned int hlen = ALIGN(extra_headroom, 4);
	bool share = skb_shinfo(skb)->nr_frags && !skb_has_frag_list(skb);
	bool reuse_skb = false, last = false;
	unsigned int offset = 0;

	while (!last) {
		unsigned int remaining = skb->len - offset;
		struct ethhdr eth;
		unsigned int sublen, payload_off, payload_len, padding;
		struct sk_buff *frame;
		__be16 proto;
		u8 snap[8];
		int mlen;

		if (remaining < sizeof(struct ethhdr) ||
		    skb_copy_bits(skb, offset, &eth, sizeof(eth)))
			goto purge;
		sublen = be16_to_cpu(eth.h_proto);
		if (sublen > remaining - sizeof(struct ethhdr))
			goto purge;
		mlen = ieee80211_amsdu_mesh_len(skb, offset + sizeof(eth), sublen,
						mesh_control);
		if (mlen < 0)
			goto purge;
		payload_off = offset + sizeof(eth) + (unsigned int)mlen;
		payload_len = sublen - (unsigned int)mlen;
		/* padding to 4 bytes, which the last subframe may lack */
		padding = (4 - (sizeof(eth) + sublen)) & 3;
		last = remaining <= sizeof(eth) + sublen + padding;

		/* A plain MSDU whose A-MSDU bit an attacker set (the bit is
		 * not covered by the integrity check of a non-SPP link)
		 * reads as subframes whose first destination address is
		 * the start of the LLC/SNAP header: such a frame is refused
		 * whole (A-MSDU injection). */
		if (offset == 0 && iftype != NL80211_IFTYPE_MESH_POINT &&
		    ether_addr_equal(eth.h_dest, rfc1042_header))
			goto purge;

		offset += sizeof(eth) + sublen + padding;

		/* Every subframe names the addresses of the frame that
		 * carried it: the destination (a group address passes)
		 * and the source where the caller gives them. */
		if ((check_da && !is_multicast_ether_addr(eth.h_dest) &&
		     !ether_addr_equal(check_da, eth.h_dest)) ||
		    (check_sa && !ether_addr_equal(check_sa, eth.h_source)))
			continue;
		/* a station's subframe must not be its own multicast */
		if ((iftype == NL80211_IFTYPE_STATION ||
		     iftype == NL80211_IFTYPE_P2P_CLIENT) &&
		    is_multicast_ether_addr(eth.h_dest) && addr &&
		    ether_addr_equal(eth.h_source, addr))
			continue;

		if (last && !skb_is_nonlinear(skb)) {
			/* the last subframe of a linear frame: the frame
			 * itself, from its payload on */
			skb_pull(skb, payload_off);
			skb_trim(skb, payload_len);
			frame = skb;
			reuse_skb = true;
		} else {
			frame = ieee80211_amsdu_subframe(skb, hlen, payload_off,
							 payload_len, share,
							 32);
			if (!frame)
				goto purge;
		}
		skb_reset_network_header(frame);
		frame->dev = skb->dev;
		frame->priority = skb->priority;
		/* the RFC 1042 / bridge tunnel header gives the EtherType
		 * (the frame's first bytes are linear: at least 32 copied,
		 * or all of a shorter payload) */
		if (iftype != NL80211_IFTYPE_MESH_POINT && payload_len >= 8 &&
		    !skb_copy_bits(frame, 0, snap, sizeof(snap)) &&
		    ieee80211_get_8023_tunnel_proto(snap, &proto) &&
		    pskb_pull(frame, ETH_ALEN + 2)) {
			eth.h_proto = proto;
		} else {
			eth.h_proto = htons(frame->len);
		}
		memcpy(skb_push(frame, sizeof(eth)), &eth, sizeof(eth));
		__skb_queue_tail(list, frame);
		if (reuse_skb)
			return;
	}
	dev_kfree_skb(skb);
	return;
purge:
	while (!skb_queue_empty(list))
		dev_kfree_skb(__skb_dequeue(list));
	dev_kfree_skb(skb);
}

unsigned int cfg80211_classify8021d(struct sk_buff *skb,
				    struct cfg80211_qos_map *qos_map)
{
	unsigned int off = 12, dscp, ret;
	u8 buf[2];
	const u8 *d;
	u16 type;

	/* the frame is Ethernet here: its EtherType, a VLAN tag's
	 * priority, the IP header's DSCP (read where they are: the frame
	 * may be in pieces) */
	d = skb_header_pointer(skb, (int)off, 2, buf);
	if (!d)
		return 0;
	type = get_unaligned_be16(d);
	if (type == ETH_P_8021Q || type == ETH_P_8021AD) {
		d = skb_header_pointer(skb, 14, 2, buf);
		if (!d)
			return 0;
		ret = (get_unaligned_be16(d) & 0xe000) >> 13;
		if (ret)
			return array_index_nospec(ret, IEEE80211_NUM_TIDS);
		off += 4;
		d = skb_header_pointer(skb, (int)off, 2, buf);
		if (!d)
			return 0;
		type = get_unaligned_be16(d);
	}
	off += 2;
	switch (type) {
	case ETH_P_IP:
		d = skb_header_pointer(skb, (int)off, 2, buf);
		if (!d)
			return 0;
		dscp = d[1] & 0xfc;
		break;
	case ETH_P_IPV6:
		d = skb_header_pointer(skb, (int)off, 2, buf);
		if (!d)
			return 0;
		dscp = ((get_unaligned_be16(d) >> 4) & 0xff) & 0xfc;
		break;
	case ETH_P_80221:
		return 7; /* always network control traffic */
	default:
		return 0;
	}

	if (qos_map) {
		unsigned int i, tmp_dscp = dscp >> 2;

		for (i = 0; i < qos_map->num_des; i++) {
			if (tmp_dscp == qos_map->dscp_exception[i].dscp) {
				ret = qos_map->dscp_exception[i].up;
				return array_index_nospec(ret, IEEE80211_NUM_TIDS);
			}
		}
		for (i = 0; i < 8; i++) {
			if (tmp_dscp >= qos_map->up[i].low &&
			    tmp_dscp <= qos_map->up[i].high)
				return i;
		}
	}

	/* the three high bits of the DSCP, then the service classes whose
	 * intended use differs from that (RFC 8325, section 4) */
	ret = dscp >> 5;
	switch (dscp >> 2) {
	case 10: /* AF11 */
	case 12: /* AF12 */
	case 14: /* AF13: high-throughput data */
	case 16: /* CS2: operations and management */
		ret = 0;
		break;
	case 18: /* AF21 */
	case 20: /* AF22 */
	case 22: /* AF23: low-latency data */
		ret = 3;
		break;
	case 24: /* CS3: broadcast video */
	case 26: /* AF31 */
	case 28: /* AF32 */
	case 30: /* AF33: multimedia streaming */
		ret = 4;
		break;
	case 44: /* VA: voice admit */
	case 46: /* EF: telephony */
		ret = 6;
		break;
	case 48: /* CS6: network control */
		ret = 7;
		break;
	}
	return array_index_nospec(ret, IEEE80211_NUM_TIDS);
}

/* ---- elements ---- */

const struct element *cfg80211_find_elem_match(u8 eid, const u8 *ies,
					       unsigned int len,
					       const u8 *match,
					       unsigned int match_len,
					       unsigned int match_offset)
{
	const struct element *elem;

	if (!ies)
		return NULL;
	for_each_element_id(elem, eid, ies, len) {
		if (elem->datalen >= match_offset + match_len &&
		    !memcmp(elem->data + match_offset, match, match_len))
			return elem;
	}
	return NULL;
}

const struct element *cfg80211_find_vendor_elem(unsigned int oui, int oui_type,
						const u8 *ies,
						unsigned int len)
{
	const struct element *elem;
	u8 match[] = { (u8)(oui >> 16), (u8)(oui >> 8), (u8)oui, (u8)oui_type };
	int match_len = (oui_type < 0) ? 3 : (int)sizeof(match);

	if (WARN_ON(oui_type > 0xff))
		return NULL;
	elem = cfg80211_find_elem_match(WLAN_EID_VENDOR_SPECIFIC, ies, len,
					match, (unsigned int)match_len, 0);
	if (!elem || elem->datalen < 4)
		return NULL;
	return elem;
}

bool cfg80211_iter_rnr(const u8 *elems, size_t elems_len,
		       enum cfg80211_rnr_iter_ret
		       (*iter)(void *data, u8 type,
			       const struct ieee80211_neighbor_ap_info *info,
			       const u8 *tbtt_info, u8 tbtt_info_len),
		       void *iter_data)
{
	const struct element *rnr;

	for_each_element_id(rnr, WLAN_EID_REDUCED_NEIGHBOR_REPORT, elems,
			    elems_len) {
		const u8 *pos = rnr->data;
		const u8 *end = pos + rnr->datalen;

		while ((size_t)(end - pos) >=
		       sizeof(struct ieee80211_neighbor_ap_info)) {
			const struct ieee80211_neighbor_ap_info *info =
				(const void *)pos;
			u8 count, len, type;

			pos += sizeof(*info);
			count = u8_get_bits(info->tbtt_info_hdr,
					    IEEE80211_AP_INFO_TBTT_HDR_COUNT) + 1;
			len = info->tbtt_info_len;
			type = u8_get_bits(info->tbtt_info_hdr,
					   IEEE80211_AP_INFO_TBTT_HDR_TYPE);
			if ((size_t)count * len > (size_t)(end - pos))
				return false;
			for (int i = 0; i < count; i++) {
				switch (iter(iter_data, type, info, pos, len)) {
				case RNR_ITER_CONTINUE:
					break;
				case RNR_ITER_BREAK:
					return true;
				case RNR_ITER_ERROR:
					return false;
				}
				pos += len;
			}
		}
		if (pos != end)
			return false;
	}
	return true;
}

ssize_t cfg80211_defragment_element(const struct element *elem, const u8 *ies,
				    size_t ieslen, u8 *data, size_t data_len,
				    u8 frag_id)
{
	const struct element *next;
	const u8 *end = ies + ieslen;
	ssize_t copied;
	u8 elem_datalen;

	if (!elem)
		return -EINVAL;
	/* the element itself inside the buffer */
	if ((const u8 *)elem < ies || elem->data > end ||
	    elem->data + elem->datalen > end)
		return -EINVAL;
	next = (const struct element *)(elem->data + elem->datalen);
	elem_datalen = elem->datalen;
	if (elem->id == WLAN_EID_EXTENSION) {
		if (!elem->datalen)
			return -EINVAL;
		copied = elem->datalen - 1;
		if (data) {
			if ((size_t)copied > data_len)
				return -ENOSPC;
			memmove(data, elem->data + 1, (size_t)copied);
		}
	} else {
		copied = elem->datalen;
		if (data) {
			if ((size_t)copied > data_len)
				return -ENOSPC;
			memmove(data, elem->data, (size_t)copied);
		}
	}
	/* only a full element is followed by fragments */
	if (elem_datalen < 255)
		return copied;
	for (elem = next; elem->data < end && elem->data + elem->datalen <= end;
	     elem = next) {
		next = (const struct element *)(elem->data + elem->datalen);
		if (elem->id != frag_id)
			break;
		elem_datalen = elem->datalen;
		if (data) {
			if ((size_t)copied + elem_datalen > data_len)
				return -ENOSPC;
			memmove(data + copied, elem->data, elem_datalen);
		}
		copied += elem_datalen;
		/* only the last fragment may be short */
		if (elem_datalen != 255)
			break;
	}
	return copied;
}

static size_t skip_ie(const u8 *ies, size_t ielen, size_t pos)
{
	u8 len;

	if (pos + 2 > ielen)
		return ielen;
	len = ies[pos + 1];
	pos += 2 + (size_t)len;
	/* only a 255-byte element is followed by fragments */
	if (len < 255)
		return min(pos, ielen);
	while (pos + 2 <= ielen && ies[pos] == WLAN_EID_FRAGMENT)
		pos += 2 + (size_t)ies[pos + 1];
	return min(pos, ielen);
}

static bool ieee80211_id_in_list(const u8 *ids, int n_ids, u8 id, bool id_ext)
{
	int i = 0;

	if (!n_ids)
		return false;
	/* an extension id needs its second byte */
	if (WARN_ON(ids[n_ids - 1] == WLAN_EID_EXTENSION))
		return false;
	while (i < n_ids) {
		if (ids[i] == WLAN_EID_EXTENSION) {
			if (id_ext && ids[i + 1] == id)
				return true;
			i += 2;
			continue;
		}
		if (ids[i] == id && !id_ext)
			return true;
		i++;
	}
	return false;
}

static bool ie_in_list(const u8 *ids, int n_ids, const u8 *ies, size_t ielen,
		       size_t pos)
{
	bool ext = ies[pos] == WLAN_EID_EXTENSION;

	if (ext) {
		if (pos + 2 >= ielen)
			return false;
		return ieee80211_id_in_list(ids, n_ids, ies[pos + 2], true);
	}
	return ieee80211_id_in_list(ids, n_ids, ies[pos], false);
}

size_t ieee80211_ie_split_ric(const u8 *ies, size_t ielen, const u8 *ids,
			      int n_ids, const u8 *after_ric, int n_after_ric,
			      size_t offset)
{
	size_t pos = offset;

	while (pos < ielen && ie_in_list(ids, n_ids, ies, ielen, pos)) {
		if (ies[pos] == WLAN_EID_RIC_DATA && n_after_ric) {
			pos = skip_ie(ies, ielen, pos);
			while (pos < ielen &&
			       !ie_in_list(after_ric, n_after_ric, ies, ielen,
					   pos))
				pos = skip_ie(ies, ielen, pos);
		} else {
			pos = skip_ie(ies, ielen, pos);
		}
	}
	return pos;
}

void ieee80211_fragment_element(struct sk_buff *skb, u8 *len_pos, u8 frag_id)
{
	unsigned int elem_len;

	if (!len_pos)
		return;
	elem_len = (unsigned int)(skb->data + skb->len - len_pos - 1);
	while (elem_len > 255) {
		*len_pos = 255;
		elem_len -= 255;
		/* room for a fragment's id and length */
		if (WARN_ON(skb_tailroom(skb) < 2))
			return;
		skb_put(skb, 2);
		memmove(len_pos + 255 + 3, len_pos + 255 + 1, elem_len);
		len_pos += 255 + 1;
		*len_pos = frag_id;
		len_pos++;
	}
	*len_pos = (u8)elem_len;
}

/* The P2P attributes of all P2P (WFA OUI, type 9) vendor elements, which
 * may span several elements, searched for `attr'. */
int cfg80211_get_p2p_attr(const u8 *ies, unsigned int len,
			  enum ieee80211_p2p_attr_id attr, u8 *buf,
			  unsigned int bufsize)
{
	const struct element *elem;
	u8 *joined;
	unsigned int jlen = 0, pos = 0;
	int ret = -EILSEQ;

	joined = kmalloc(len ? len : 1, GFP_ATOMIC);
	if (!joined)
		return -ENOMEM;
	for_each_element_id(elem, WLAN_EID_VENDOR_SPECIFIC, ies, len) {
		if (elem->datalen < 4 || elem->data[0] != 0x50 ||
		    elem->data[1] != 0x6f || elem->data[2] != 0x9a ||
		    elem->data[3] != 0x09)
			continue;
		memcpy(joined + jlen, elem->data + 4, elem->datalen - 4u);
		jlen += elem->datalen - 4u;
	}
	while (pos + 3 <= jlen) {
		unsigned int alen = get_unaligned_le16(joined + pos + 1);

		if (pos + 3 + alen > jlen)
			break;
		if (joined[pos] == attr) {
			unsigned int n = min(alen, bufsize);

			if (buf && n)
				memcpy(buf, joined + pos + 3, n);
			ret = (int)alen;
			goto out;
		}
		pos += 3 + alen;
	}
	if (pos == jlen)
		ret = -ENOENT;
out:
	kfree(joined);
	return ret;
}

/* ---- operating classes (global table, IEEE 802.11 Annex E) ---- */

bool ieee80211_operating_class_to_band(u8 operating_class,
				       enum nl80211_band *band)
{
	switch (operating_class) {
	case 112:
	case 115 ... 127:
	case 128 ... 130:
		*band = NL80211_BAND_5GHZ;
		return true;
	case 131 ... 137:
		*band = NL80211_BAND_6GHZ;
		return true;
	case 81:
	case 82:
	case 83:
	case 84:
		*band = NL80211_BAND_2GHZ;
		return true;
	case 180:
		*band = NL80211_BAND_60GHZ;
		return true;
	}
	return false;
}

bool ieee80211_operating_class_to_chandef(u8 operating_class,
					  struct ieee80211_channel *chan,
					  struct cfg80211_chan_def *chandef)
{
	u32 control_freq, offset = 0;
	enum nl80211_band band;

	if (!ieee80211_operating_class_to_band(operating_class, &band) ||
	    !chan || band != chan->band)
		return false;
	control_freq = chan->center_freq;
	chandef->chan = chan;
	if (control_freq >= 5955)
		offset = control_freq - 5955;
	else if (control_freq >= 5745)
		offset = control_freq - 5745;
	else if (control_freq >= 5180)
		offset = control_freq - 5180;
	offset /= 20;

	switch (operating_class) {
	case 81:
	case 82:
	case 112:
	case 115:
	case 118:
	case 121:
	case 124:
	case 125:
	case 131:
	case 136:
		chandef->width = NL80211_CHAN_WIDTH_20;
		chandef->center_freq1 = control_freq;
		chandef->center_freq2 = 0;
		return true;
	case 83:
	case 116:
	case 119:
	case 122:
	case 126:
		/* HT40+ */
		chandef->width = NL80211_CHAN_WIDTH_40;
		chandef->center_freq1 = control_freq + 10;
		chandef->center_freq2 = 0;
		return true;
	case 84:
	case 117:
	case 120:
	case 123:
	case 127:
		/* HT40- */
		chandef->width = NL80211_CHAN_WIDTH_40;
		chandef->center_freq1 = control_freq - 10;
		chandef->center_freq2 = 0;
		return true;
	case 132:
		chandef->width = NL80211_CHAN_WIDTH_40;
		chandef->center_freq1 = control_freq + 10 - (offset & 1) * 20;
		chandef->center_freq2 = 0;
		return true;
	case 128:
	case 133:
		chandef->width = NL80211_CHAN_WIDTH_80;
		chandef->center_freq1 = control_freq + 30 - (offset & 3) * 20;
		chandef->center_freq2 = 0;
		return true;
	case 129:
	case 134:
		chandef->width = NL80211_CHAN_WIDTH_160;
		chandef->center_freq1 = control_freq + 70 - (offset & 7) * 20;
		chandef->center_freq2 = 0;
		return true;
	case 137:
		chandef->width = NL80211_CHAN_WIDTH_320;
		chandef->center_freq1 = control_freq + 150 - (offset & 15) * 20;
		chandef->center_freq2 = 0;
		return true;
	default:
		/* 80+80 (the second segment is not in the class), 60 GHz */
		break;
	}
	return false;
}

bool ieee80211_chandef_to_operating_class(struct cfg80211_chan_def *chandef,
					  u8 *op_class)
{
	u8 vht_opclass;
	u32 freq = chandef->center_freq1;

	if (freq >= 2412 && freq <= 2472) {
		if (chandef->width > NL80211_CHAN_WIDTH_40)
			return false;
		/* 2.407 GHz, channels 1..13 */
		if (chandef->width == NL80211_CHAN_WIDTH_40) {
			if (freq > chandef->chan->center_freq)
				*op_class = 83; /* HT40+ */
			else
				*op_class = 84; /* HT40- */
		} else {
			*op_class = 81;
		}
		return true;
	}
	if (freq == 2484) {
		/* channel 14 is only for IEEE 802.11b */
		if (chandef->width != NL80211_CHAN_WIDTH_20_NOHT)
			return false;
		*op_class = 82;
		return true;
	}
	switch (chandef->width) {
	case NL80211_CHAN_WIDTH_80:
		vht_opclass = 128;
		break;
	case NL80211_CHAN_WIDTH_160:
		vht_opclass = 129;
		break;
	case NL80211_CHAN_WIDTH_80P80:
		vht_opclass = 130;
		break;
	case NL80211_CHAN_WIDTH_10:
	case NL80211_CHAN_WIDTH_5:
		return false; /* not supported */
	default:
		vht_opclass = 0;
		break;
	}
	/* 5 GHz, channels 36..48 */
	if (freq >= 5180 && freq <= 5240) {
		if (vht_opclass) {
			*op_class = vht_opclass;
		} else if (chandef->width == NL80211_CHAN_WIDTH_40) {
			if (freq > chandef->chan->center_freq)
				*op_class = 116;
			else
				*op_class = 117;
		} else {
			*op_class = 115;
		}
		return true;
	}
	/* 5 GHz, channels 52..64 */
	if (freq >= 5260 && freq <= 5320) {
		if (vht_opclass) {
			*op_class = vht_opclass;
		} else if (chandef->width == NL80211_CHAN_WIDTH_40) {
			if (freq > chandef->chan->center_freq)
				*op_class = 119;
			else
				*op_class = 120;
		} else {
			*op_class = 118;
		}
		return true;
	}
	/* 5 GHz, channels 100..144 */
	if (freq >= 5500 && freq <= 5720) {
		if (vht_opclass) {
			*op_class = vht_opclass;
		} else if (chandef->width == NL80211_CHAN_WIDTH_40) {
			if (freq > chandef->chan->center_freq)
				*op_class = 122;
			else
				*op_class = 123;
		} else {
			*op_class = 121;
		}
		return true;
	}
	/* 5 GHz, channels 149..169 */
	if (freq >= 5745 && freq <= 5845) {
		if (vht_opclass) {
			*op_class = vht_opclass;
		} else if (chandef->width == NL80211_CHAN_WIDTH_40) {
			if (freq > chandef->chan->center_freq)
				*op_class = 126;
			else
				*op_class = 127;
		} else if (freq <= 5805) {
			*op_class = 124;
		} else {
			*op_class = 125;
		}
		return true;
	}
	/* 6 GHz */
	if (freq >= 5935 && freq <= 7125) {
		switch (chandef->width) {
		case NL80211_CHAN_WIDTH_20:
			*op_class = freq == 5935 ? 136 : 131;
			return true;
		case NL80211_CHAN_WIDTH_40:
			*op_class = 132;
			return true;
		case NL80211_CHAN_WIDTH_80:
			*op_class = 133;
			return true;
		case NL80211_CHAN_WIDTH_160:
			*op_class = 134;
			return true;
		case NL80211_CHAN_WIDTH_80P80:
			*op_class = 135;
			return true;
		case NL80211_CHAN_WIDTH_320:
			*op_class = 137;
			return true;
		default:
			return false;
		}
	}
	/* 56.16 GHz, channels 1..4 */
	if (freq >= 56160 + 2160 * 1 && freq <= 56160 + 2160 * 6) {
		if (chandef->width >= NL80211_CHAN_WIDTH_40)
			return false;
		*op_class = 180;
		return true;
	}
	return false;
}

/* ---- interface types and combinations ---- */

bool cfg80211_iftype_allowed(struct wiphy *wiphy, enum nl80211_iftype iftype,
			     bool is_4addr, u8 check_swif)
{
	bool is_vlan = iftype == NL80211_IFTYPE_AP_VLAN;

	if ((unsigned int)iftype >= NUM_NL80211_IFTYPES)
		return false;
	switch (check_swif) {
	case 0:
		if (is_vlan && is_4addr)
			return wiphy->flags & WIPHY_FLAG_4ADDR_AP;
		return wiphy->interface_modes & BIT(iftype);
	case 1:
		if (!(wiphy->software_iftypes & BIT(iftype)) && is_vlan)
			return wiphy->flags & WIPHY_FLAG_4ADDR_AP;
		return wiphy->software_iftypes & BIT(iftype);
	default:
		break;
	}
	return false;
}

const struct wiphy_iftype_ext_capab *
cfg80211_get_iftype_ext_capa(struct wiphy *wiphy, enum nl80211_iftype type)
{
	for (unsigned int i = 0; i < wiphy->num_iftype_ext_capab; i++)
		if (wiphy->iftype_ext_capab[i].iftype == type)
			return &wiphy->iftype_ext_capab[i];
	return NULL;
}

static u32 cfg80211_gcd(u32 a, u32 b)
{
	while (b) {
		u32 t = a % b;

		a = b;
		b = t;
	}
	return a;
}

static int cfg80211_iter_combinations_one(
	const struct ieee80211_iface_combination *combs, int n_combs,
	struct wiphy *wiphy, struct iface_combination_params *params,
	void (*iter)(const struct ieee80211_iface_combination *c, void *data),
	void *data)
{
	const struct ieee80211_regdomain *regdom;
	enum nl80211_dfs_regions region = 0;
	int num_interfaces = 0;
	u32 used_iftypes = 0;
	u32 beacon_int_gcd = 0;
	bool beacon_int_different = false;

	/* the beacon interval check of the combination: the GCD of the new
	 * interval and those of the access points already beaconing, and
	 * whether they differ (wiphy lock held) */
	if (params->new_beacon_int) {
		struct wireless_dev *wdev;

		beacon_int_gcd = params->new_beacon_int;
		list_for_each_entry(wdev, &wiphy->wdev_list, list) {
			u32 bi = wdev->links[0].ap.beacon_interval;

			if (wdev->valid_links || !bi)
				continue;
			if (bi != params->new_beacon_int)
				beacon_int_different = true;
			beacon_int_gcd = cfg80211_gcd(beacon_int_gcd, bi);
		}
	}
	if (params->radar_detect) {
		rcu_read_lock();
		regdom = rcu_dereference(wiphy->regd);
		if (!regdom)
			regdom = rcu_dereference(wiphy->regd);
		if (regdom)
			region = regdom->dfs_region;
		rcu_read_unlock();
	}
	for (int iftype = 0; iftype < NUM_NL80211_IFTYPES; iftype++) {
		num_interfaces += params->iftype_num[iftype];
		if (params->iftype_num[iftype] > 0 &&
		    !cfg80211_iftype_allowed(wiphy, iftype, 0, 1))
			used_iftypes |= BIT(iftype);
	}

	for (int i = 0; i < n_combs; i++) {
		const struct ieee80211_iface_combination *c = &combs[i];
		struct ieee80211_iface_limit *limits;
		u32 all_iftypes = 0;

		if (num_interfaces > c->max_interfaces)
			continue;
		if (params->num_different_channels > (int)c->num_different_channels)
			continue;
		limits = kmemdup(c->limits, sizeof(limits[0]) * c->n_limits,
				 GFP_KERNEL);
		if (!limits)
			return -ENOMEM;
		for (int iftype = 0; iftype < NUM_NL80211_IFTYPES; iftype++) {
			if (cfg80211_iftype_allowed(wiphy, iftype, 0, 1))
				continue;
			for (int j = 0; j < c->n_limits; j++) {
				all_iftypes |= limits[j].types;
				if (!(limits[j].types & BIT(iftype)))
					continue;
				if (limits[j].max < params->iftype_num[iftype])
					goto cont;
				limits[j].max -= params->iftype_num[iftype];
			}
		}
		if (params->radar_detect !=
		    (c->radar_detect_widths & params->radar_detect))
			goto cont;
		if (params->radar_detect && c->radar_detect_regions &&
		    !(c->radar_detect_regions & BIT(region)))
			goto cont;
		/* every used interface type must be in the combination */
		if ((all_iftypes & used_iftypes) != used_iftypes)
			goto cont;
		if (beacon_int_gcd) {
			if (c->beacon_int_min_gcd &&
			    beacon_int_gcd < c->beacon_int_min_gcd)
				goto cont;
			if (!c->beacon_int_min_gcd && beacon_int_different)
				goto cont;
		}
		/* found one */
		iter(c, data);
cont:
		kfree(limits);
	}
	return 0;
}

int cfg80211_iter_combinations(struct wiphy *wiphy,
			       struct iface_combination_params *params,
			       void (*iter)(const struct ieee80211_iface_combination *c,
					    void *data),
			       void *data)
{
	const struct ieee80211_iface_combination *combs =
		wiphy->iface_combinations;
	int n = wiphy->n_iface_combinations;

	if (params->radio_idx >= 0 && wiphy->n_radio &&
	    params->radio_idx < wiphy->n_radio) {
		combs = wiphy->radio[params->radio_idx].iface_combinations;
		n = wiphy->radio[params->radio_idx].n_iface_combinations;
	}
	return cfg80211_iter_combinations_one(combs, n, wiphy, params, iter,
					      data);
}

static void cfg80211_iter_sum_ifcombs(const struct ieee80211_iface_combination *c,
				      void *data)
{
	int *num = data;

	(void)c;
	(*num)++;
}

int cfg80211_check_combinations(struct wiphy *wiphy,
				struct iface_combination_params *params)
{
	int err, num = 0;

	err = cfg80211_iter_combinations(wiphy, params,
					 cfg80211_iter_sum_ifcombs, &num);
	if (err)
		return err;
	if (num == 0)
		return -EBUSY;
	return 0;
}

int cfg80211_get_iftype_combinations_num(struct wiphy *wiphy)
{
	return wiphy->n_iface_combinations;
}

int cfg80211_get_radio_idx_by_chan(struct wiphy *wiphy,
				   const struct ieee80211_channel *chan)
{
	u32 freq;

	if (!chan)
		return -EINVAL;
	freq = ieee80211_channel_to_khz(chan);
	for (int i = 0; i < wiphy->n_radio; i++) {
		const struct wiphy_radio *radio = &wiphy->radio[i];

		for (int j = 0; j < radio->n_freq_range; j++)
			if (freq >= radio->freq_range[j].start_freq &&
			    freq < radio->freq_range[j].end_freq)
				return i;
	}
	return -EINVAL;
}

bool ieee80211_radio_freq_range_valid(const struct wiphy_radio *radio,
				      u32 freq, u32 width)
{
	for (int i = 0; i < radio->n_freq_range; i++) {
		const struct wiphy_radio_freq_range *r = &radio->freq_range[i];

		if (freq >= r->start_freq && freq + width <= r->end_freq)
			return true;
	}
	return false;
}

/* ---- stations ---- */

int cfg80211_get_station(struct net_device *dev, const u8 *mac_addr,
			 struct station_info *sinfo)
{
	struct wireless_dev *wdev = dev->ieee80211_ptr;
	struct cfg80211_registered_device *rdev;
	int ret;

	if (!wdev)
		return -EOPNOTSUPP;
	rdev = wiphy_to_rdev(wdev->wiphy);
	if (!rdev->ops->get_station)
		return -EOPNOTSUPP;
	memset(sinfo, 0, sizeof(*sinfo));
	wiphy_lock(&rdev->wiphy);
	ret = rdev->ops->get_station(&rdev->wiphy, wdev, mac_addr, sinfo);
	wiphy_unlock(&rdev->wiphy);
	return ret;
}

int cfg80211_sinfo_alloc_tid_stats(struct station_info *sinfo, gfp_t gfp)
{
	sinfo->pertid = kcalloc(IEEE80211_NUM_TIDS + 1, sizeof(*sinfo->pertid),
				gfp);
	return sinfo->pertid ? 0 : -ENOMEM;
}

int cfg80211_link_sinfo_alloc_tid_stats(struct link_station_info *link_sinfo,
					gfp_t gfp)
{
	link_sinfo->pertid = kcalloc(IEEE80211_NUM_TIDS + 1,
				     sizeof(*link_sinfo->pertid), gfp);
	return link_sinfo->pertid ? 0 : -ENOMEM;
}

void cfg80211_get_drvinfo(struct net_device *dev, struct ethtool_drvinfo *info)
{
	struct wireless_dev *wdev = dev->ieee80211_ptr;
	struct device *pdev;

	if (!wdev)
		return;
	pdev = wiphy_dev(wdev->wiphy);
	if (pdev && pdev->driver && pdev->driver->name)
		strscpy(info->driver, pdev->driver->name, sizeof(info->driver));
	else
		strscpy(info->driver, "N/A", sizeof(info->driver));
	strscpy(info->version, "LikeOS", sizeof(info->version));
	if (wdev->wiphy->fw_version[0])
		strscpy(info->fw_version, wdev->wiphy->fw_version,
			sizeof(info->fw_version));
	else
		strscpy(info->fw_version, "N/A", sizeof(info->fw_version));
	strscpy(info->bus_info, pdev ? dev_name(pdev) : "",
		sizeof(info->bus_info));
}

/* Bridges learn where a station went through this update frame; there is
 * no bridging here, so there is nobody to tell. */
void cfg80211_send_layer2_update(struct net_device *dev, const u8 *addr)
{
	(void)dev;
	(void)addr;
}

/* ---- keys ---- */

static bool cfg80211_supported_cipher_suite(struct wiphy *wiphy, u32 cipher)
{
	for (int i = 0; i < wiphy->n_cipher_suites; i++)
		if (cipher == wiphy->cipher_suites[i])
			return true;
	return false;
}

static bool cfg80211_igtk_cipher_supported(struct cfg80211_registered_device *rdev)
{
	struct wiphy *wiphy = &rdev->wiphy;

	for (int i = 0; i < wiphy->n_cipher_suites; i++) {
		switch (wiphy->cipher_suites[i]) {
		case WLAN_CIPHER_SUITE_AES_CMAC:
		case WLAN_CIPHER_SUITE_BIP_CMAC_256:
		case WLAN_CIPHER_SUITE_BIP_GMAC_128:
		case WLAN_CIPHER_SUITE_BIP_GMAC_256:
			return true;
		}
	}
	return false;
}

static bool cfg80211_valid_key_idx(struct cfg80211_registered_device *rdev,
				   int key_idx, bool pairwise)
{
	int max_key_idx;

	if (pairwise)
		max_key_idx = 3;
	else if (wiphy_ext_feature_isset(&rdev->wiphy,
					 NL80211_EXT_FEATURE_BEACON_PROTECTION) ||
		 wiphy_ext_feature_isset(&rdev->wiphy,
					 NL80211_EXT_FEATURE_BEACON_PROTECTION_CLIENT))
		max_key_idx = 7;
	else if (cfg80211_igtk_cipher_supported(rdev))
		max_key_idx = 5;
	else
		max_key_idx = 3;
	if (key_idx < 0 || key_idx > max_key_idx)
		return false;
	return true;
}

int cfg80211_validate_key_settings(struct cfg80211_registered_device *rdev,
				   struct key_params *params, int key_idx,
				   bool pairwise, const u8 *mac_addr)
{
	if (!cfg80211_valid_key_idx(rdev, key_idx, pairwise))
		return -EINVAL;
	if (!pairwise && mac_addr && !(rdev->wiphy.flags & WIPHY_FLAG_IBSS_RSN))
		return -EINVAL;
	if (pairwise && !mac_addr)
		return -EINVAL;

	switch (params->cipher) {
	case WLAN_CIPHER_SUITE_TKIP:
		/* the extended key id is for CCMP/GCMP only */
		if ((pairwise && key_idx) ||
		    params->mode != NL80211_KEY_RX_TX)
			return -EINVAL;
		break;
	case WLAN_CIPHER_SUITE_CCMP:
	case WLAN_CIPHER_SUITE_CCMP_256:
	case WLAN_CIPHER_SUITE_GCMP:
	case WLAN_CIPHER_SUITE_GCMP_256:
		/* pairwise keys 0 and 1 only, 1 with extended key ids */
		if (pairwise && key_idx > 1)
			return -EINVAL;
		if (pairwise && key_idx == 1 &&
		    !wiphy_ext_feature_isset(&rdev->wiphy,
					     NL80211_EXT_FEATURE_EXT_KEY_ID))
			return -EINVAL;
		break;
	case WLAN_CIPHER_SUITE_AES_CMAC:
	case WLAN_CIPHER_SUITE_BIP_CMAC_256:
	case WLAN_CIPHER_SUITE_BIP_GMAC_128:
	case WLAN_CIPHER_SUITE_BIP_GMAC_256:
		/* integrity group keys 4 and 5, beacon keys 6 and 7 */
		if (pairwise || key_idx < 4)
			return -EINVAL;
		break;
	case WLAN_CIPHER_SUITE_WEP40:
	case WLAN_CIPHER_SUITE_WEP104:
		if (key_idx > 3)
			return -EINVAL;
		break;
	default:
		break;
	}

	switch (params->cipher) {
	case WLAN_CIPHER_SUITE_WEP40:
		if (params->key_len != WLAN_KEY_LEN_WEP40)
			return -EINVAL;
		break;
	case WLAN_CIPHER_SUITE_TKIP:
		if (params->key_len != WLAN_KEY_LEN_TKIP)
			return -EINVAL;
		break;
	case WLAN_CIPHER_SUITE_CCMP:
		if (params->key_len != WLAN_KEY_LEN_CCMP)
			return -EINVAL;
		break;
	case WLAN_CIPHER_SUITE_CCMP_256:
		if (params->key_len != WLAN_KEY_LEN_CCMP_256)
			return -EINVAL;
		break;
	case WLAN_CIPHER_SUITE_GCMP:
		if (params->key_len != WLAN_KEY_LEN_GCMP)
			return -EINVAL;
		break;
	case WLAN_CIPHER_SUITE_GCMP_256:
		if (params->key_len != WLAN_KEY_LEN_GCMP_256)
			return -EINVAL;
		break;
	case WLAN_CIPHER_SUITE_WEP104:
		if (params->key_len != WLAN_KEY_LEN_WEP104)
			return -EINVAL;
		break;
	case WLAN_CIPHER_SUITE_AES_CMAC:
		if (params->key_len != WLAN_KEY_LEN_AES_CMAC)
			return -EINVAL;
		break;
	case WLAN_CIPHER_SUITE_BIP_CMAC_256:
		if (params->key_len != WLAN_KEY_LEN_BIP_CMAC_256)
			return -EINVAL;
		break;
	case WLAN_CIPHER_SUITE_BIP_GMAC_128:
		if (params->key_len != WLAN_KEY_LEN_BIP_GMAC_128)
			return -EINVAL;
		break;
	case WLAN_CIPHER_SUITE_BIP_GMAC_256:
		if (params->key_len != WLAN_KEY_LEN_BIP_GMAC_256)
			return -EINVAL;
		break;
	default:
		/* a cipher only the driver knows: its business */
		break;
	}

	if (params->seq) {
		switch (params->cipher) {
		case WLAN_CIPHER_SUITE_WEP40:
		case WLAN_CIPHER_SUITE_WEP104:
			/* these ciphers do not use key sequence */
			return -EINVAL;
		case WLAN_CIPHER_SUITE_TKIP:
		case WLAN_CIPHER_SUITE_CCMP:
		case WLAN_CIPHER_SUITE_CCMP_256:
		case WLAN_CIPHER_SUITE_GCMP:
		case WLAN_CIPHER_SUITE_GCMP_256:
		case WLAN_CIPHER_SUITE_AES_CMAC:
		case WLAN_CIPHER_SUITE_BIP_CMAC_256:
		case WLAN_CIPHER_SUITE_BIP_GMAC_128:
		case WLAN_CIPHER_SUITE_BIP_GMAC_256:
			if (params->seq_len != 6)
				return -EINVAL;
			break;
		}
	}
	if (!cfg80211_supported_cipher_suite(&rdev->wiphy, params->cipher))
		return -EINVAL;
	return 0;
}

int cfg80211_validate_beacon_int(struct cfg80211_registered_device *rdev,
				 enum nl80211_iftype iftype, u32 beacon_int)
{
	struct iface_combination_params params = {
		.radio_idx = -1,
		.new_beacon_int = beacon_int,
	};

	if (beacon_int < 10 || beacon_int > 10000)
		return -EINVAL;
	/* only the interval is checked here (the interface counts were
	 * checked when the interfaces came up) */
	if (!rdev->wiphy.n_iface_combinations)
		return 0;
	params.iftype_num[iftype] = 1;
	return cfg80211_check_combinations(&rdev->wiphy, &params);
}

/* ---- TKIP Michael MIC (net80211 software path) ---- */

void michael_mic(const u8 *key, struct ieee80211_hdr *hdr, const u8 *data,
		 size_t data_len, u8 *mic)
{
	crypto_michael_frame(key, (const u8 *)hdr, data, data_len, mic);
}

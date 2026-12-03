/* LikeOS wireless core -- channel definitions (struct cfg80211_chan_def):
 * creation, validity, compatibility of two definitions, primary
 * sub-channels, usability against a wiphy's channels and capabilities,
 * DFS state and requirements, beaconing permission.
 *
 * A definition is a control channel plus a width and the center
 * frequency of its first (and, for 80+80 MHz, second) segment, with an
 * optional puncturing bitmap of its 20 MHz sub-channels.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "core.h"
#include "reg.h"

void cfg80211_chandef_create(struct cfg80211_chan_def *chandef,
			     struct ieee80211_channel *chan,
			     enum nl80211_channel_type chan_type)
{
	if (WARN_ON(!chan))
		return;
	*chandef = (struct cfg80211_chan_def){
		.chan = chan,
		.freq1_offset = chan->freq_offset,
	};
	switch (chan_type) {
	case NL80211_CHAN_NO_HT:
		chandef->width = NL80211_CHAN_WIDTH_20_NOHT;
		chandef->center_freq1 = chan->center_freq;
		break;
	case NL80211_CHAN_HT20:
		chandef->width = NL80211_CHAN_WIDTH_20;
		chandef->center_freq1 = chan->center_freq;
		break;
	case NL80211_CHAN_HT40PLUS:
		chandef->width = NL80211_CHAN_WIDTH_40;
		chandef->center_freq1 = chan->center_freq + 10;
		break;
	case NL80211_CHAN_HT40MINUS:
		chandef->width = NL80211_CHAN_WIDTH_40;
		chandef->center_freq1 = chan->center_freq - 10;
		break;
	default:
		WARN_ON(1);
	}
}

int nl80211_chan_width_to_mhz(enum nl80211_chan_width chan_width)
{
	switch (chan_width) {
	case NL80211_CHAN_WIDTH_1:
		return 1;
	case NL80211_CHAN_WIDTH_2:
		return 2;
	case NL80211_CHAN_WIDTH_4:
		return 4;
	case NL80211_CHAN_WIDTH_8:
		return 8;
	case NL80211_CHAN_WIDTH_16:
		return 16;
	case NL80211_CHAN_WIDTH_5:
		return 5;
	case NL80211_CHAN_WIDTH_10:
		return 10;
	case NL80211_CHAN_WIDTH_20:
	case NL80211_CHAN_WIDTH_20_NOHT:
		return 20;
	case NL80211_CHAN_WIDTH_40:
		return 40;
	case NL80211_CHAN_WIDTH_80P80:
	case NL80211_CHAN_WIDTH_80:
		return 80;
	case NL80211_CHAN_WIDTH_160:
		return 160;
	case NL80211_CHAN_WIDTH_320:
		return 320;
	default:
		WARN_ON_ONCE(1);
		return -1;
	}
}

static bool chandef_is_s1g_width(enum nl80211_chan_width w)
{
	return w == NL80211_CHAN_WIDTH_1 || w == NL80211_CHAN_WIDTH_2 ||
	       w == NL80211_CHAN_WIDTH_4 || w == NL80211_CHAN_WIDTH_8 ||
	       w == NL80211_CHAN_WIDTH_16;
}

/* Index of the control channel among the 20 MHz sub-channels of the
 * first segment, -1 when it is not on one. */
static int chandef_control_idx(const struct cfg80211_chan_def *c, int bw)
{
	int start = (int)c->center_freq1 - bw / 2 + 10;
	int ctl = (int)c->chan->center_freq;

	if (ctl < start || ctl > (int)c->center_freq1 + bw / 2 - 10)
		return -1;
	if ((ctl - start) % 20)
		return -1;
	return (ctl - start) / 20;
}

bool cfg80211_chandef_valid(const struct cfg80211_chan_def *chandef)
{
	int bw;

	if (!chandef || !chandef->chan)
		return false;
	if (chandef->freq1_offset >= 1000)
		return false;
	switch (chandef->width) {
	case NL80211_CHAN_WIDTH_5:
	case NL80211_CHAN_WIDTH_10:
	case NL80211_CHAN_WIDTH_20:
	case NL80211_CHAN_WIDTH_20_NOHT:
		if (chandef->center_freq1 != chandef->chan->center_freq ||
		    chandef->freq1_offset != chandef->chan->freq_offset)
			return false;
		if (chandef->center_freq2 || chandef->punctured)
			return false;
		return true;
	case NL80211_CHAN_WIDTH_1:
	case NL80211_CHAN_WIDTH_2:
	case NL80211_CHAN_WIDTH_4:
	case NL80211_CHAN_WIDTH_8:
	case NL80211_CHAN_WIDTH_16:
		if (chandef->chan->band != NL80211_BAND_S1GHZ)
			return false;
		return !chandef->center_freq2;
	case NL80211_CHAN_WIDTH_80P80:
		if (!chandef->center_freq2)
			return false;
		/* adjacent segments are a 160 MHz channel */
		if (chandef->center_freq1 - chandef->center_freq2 == 80 ||
		    chandef->center_freq2 - chandef->center_freq1 == 80)
			return false;
		break;
	case NL80211_CHAN_WIDTH_40:
	case NL80211_CHAN_WIDTH_80:
	case NL80211_CHAN_WIDTH_160:
	case NL80211_CHAN_WIDTH_320:
		if (chandef->center_freq2)
			return false;
		break;
	default:
		return false;
	}
	if (chandef->chan->band == NL80211_BAND_2GHZ &&
	    chandef->width > NL80211_CHAN_WIDTH_40)
		return false;
	if (chandef->width == NL80211_CHAN_WIDTH_320 &&
	    chandef->chan->band != NL80211_BAND_6GHZ)
		return false;
	bw = nl80211_chan_width_to_mhz(chandef->width);
	if (chandef->width == NL80211_CHAN_WIDTH_80P80) {
		int idx = chandef_control_idx(chandef, 80);

		if (idx < 0) {
			/* the control channel may be in the second
			 * segment: swap the roles to check it */
			struct cfg80211_chan_def tmp = *chandef;

			tmp.center_freq1 = chandef->center_freq2;
			if (chandef_control_idx(&tmp, 80) < 0)
				return false;
		}
	} else {
		int idx = chandef_control_idx(chandef, bw);

		if (idx < 0)
			return false;
		/* the control channel is never punctured */
		if (chandef->punctured & BIT(idx))
			return false;
	}
	if (chandef->punctured && chandef->width < NL80211_CHAN_WIDTH_80)
		return false;
	if (chandef->width == NL80211_CHAN_WIDTH_80 &&
	    (chandef->punctured & ~0xfu))
		return false;
	if (chandef->width == NL80211_CHAN_WIDTH_160 &&
	    (chandef->punctured & ~0xffu))
		return false;
	return true;
}

int cfg80211_chandef_primary(const struct cfg80211_chan_def *c,
			     enum nl80211_chan_width primary_chan_width,
			     u16 *punctured)
{
	int pri_width = nl80211_chan_width_to_mhz(primary_chan_width);
	int width = cfg80211_chandef_get_width(c);
	u32 control = c->chan->center_freq;
	u32 center = c->center_freq1;
	u16 punct = c->punctured;
	int start, idx;

	if (WARN_ON_ONCE(pri_width < 0 || width < 0))
		return -1;
	/* the primary of 80+80 is the segment with the control channel */
	if (c->width == NL80211_CHAN_WIDTH_80P80 &&
	    (control < c->center_freq1 - 40 || control > c->center_freq1 + 40)) {
		center = c->center_freq2;
		punct >>= 4;
	}
	if (pri_width >= width) {
		if (punctured)
			*punctured = punct;
		return (int)center;
	}
	start = (int)center - width / 2;
	idx = ((int)control - start) / pri_width;
	if (punctured) {
		int n20 = pri_width / 20;

		*punctured = n20 ? (u16)((punct >> (idx * n20)) &
					 ((1u << n20) - 1)) : 0;
	}
	return start + idx * pri_width + pri_width / 2;
}

const struct cfg80211_chan_def *
cfg80211_chandef_compatible(const struct cfg80211_chan_def *c1,
			    const struct cfg80211_chan_def *c2)
{
	int p1, p2;

	if (cfg80211_chandef_identical(c1, c2))
		return c1;
	if (c1->chan != c2->chan)
		return NULL;
	if (c1->width == c2->width)
		return NULL;
	/* 5/10 MHz and S1G channels only with the same width */
	if (c1->width == NL80211_CHAN_WIDTH_5 ||
	    c1->width == NL80211_CHAN_WIDTH_10 ||
	    c2->width == NL80211_CHAN_WIDTH_5 ||
	    c2->width == NL80211_CHAN_WIDTH_10 ||
	    chandef_is_s1g_width(c1->width) || chandef_is_s1g_width(c2->width))
		return NULL;
	if (c1->width == NL80211_CHAN_WIDTH_20_NOHT ||
	    c1->width == NL80211_CHAN_WIDTH_20)
		return c2;
	if (c2->width == NL80211_CHAN_WIDTH_20_NOHT ||
	    c2->width == NL80211_CHAN_WIDTH_20)
		return c1;
	/* the wider one must contain the narrower one as its primary */
	p1 = cfg80211_chandef_primary(c1, NL80211_CHAN_WIDTH_40, NULL);
	p2 = cfg80211_chandef_primary(c2, NL80211_CHAN_WIDTH_40, NULL);
	if (p1 != p2)
		return NULL;
	if (c1->width == NL80211_CHAN_WIDTH_40)
		return c2;
	if (c2->width == NL80211_CHAN_WIDTH_40)
		return c1;
	p1 = cfg80211_chandef_primary(c1, NL80211_CHAN_WIDTH_80, NULL);
	p2 = cfg80211_chandef_primary(c2, NL80211_CHAN_WIDTH_80, NULL);
	if (p1 != p2)
		return NULL;
	if (c1->width == NL80211_CHAN_WIDTH_80 ||
	    c1->width == NL80211_CHAN_WIDTH_80P80)
		return c2->width == NL80211_CHAN_WIDTH_80P80 ? NULL : c2;
	if (c2->width == NL80211_CHAN_WIDTH_80 ||
	    c2->width == NL80211_CHAN_WIDTH_80P80)
		return c1->width == NL80211_CHAN_WIDTH_80P80 ? NULL : c1;
	p1 = cfg80211_chandef_primary(c1, NL80211_CHAN_WIDTH_160, NULL);
	p2 = cfg80211_chandef_primary(c2, NL80211_CHAN_WIDTH_160, NULL);
	if (p1 != p2)
		return NULL;
	return c1->width > c2->width ? c1 : c2;
}

bool cfg80211_chandef_identical_or_compatible(const struct cfg80211_chan_def *a,
					      const struct cfg80211_chan_def *b)
{
	return cfg80211_chandef_compatible(a, b) != NULL;
}

/* Walk the 20 MHz sub-channels of one segment. */
#define for_each_subchan(start, end, f) \
	for ((f) = (start); (f) <= (end); (f) += 20)

static u32 seg_start(u32 center, int bw)
{
	return center - (u32)bw / 2 + 10;
}

static u32 seg_end(u32 center, int bw)
{
	return center + (u32)bw / 2 - 10;
}

/* Every sub-channel present and none of `prohibited_flags' set, unless
 * one of `permitting_flags' is (that one allows the channel anyway). */
static bool cfg80211_secondary_chans_ok(struct wiphy *wiphy, u32 center,
					int bw, u32 prohibited_flags,
					u32 permitting_flags, u16 punctured)
{
	u32 f;
	int idx = 0;

	if (bw < 20)
		bw = 20;
	for_each_subchan(seg_start(center, bw), seg_end(center, bw), f) {
		struct ieee80211_channel *c;

		if (punctured & BIT(idx++))
			continue;
		c = ieee80211_get_channel(wiphy, (int)f);
		if (!c)
			return false;
		if (c->flags & permitting_flags)
			continue;
		if (c->flags & prohibited_flags)
			return false;
	}
	return true;
}

static bool cfg80211_band_has_ht40(struct ieee80211_supported_band *sband)
{
	return sband->ht_cap.ht_supported &&
	       (sband->ht_cap.cap & IEEE80211_HT_CAP_SUP_WIDTH_20_40);
}

static bool cfg80211_band_has_he_cap(struct ieee80211_supported_band *sband,
				     u8 he_phy_bit)
{
	for (int i = 0; i < sband->n_iftype_data; i++) {
		const struct ieee80211_sta_he_cap *he =
			&sband->iftype_data[i].he_cap;

		if (he->has_he &&
		    (he->he_cap_elem.phy_cap_info[0] & he_phy_bit))
			return true;
	}
	return false;
}

static bool cfg80211_band_has_eht_320(struct ieee80211_supported_band *sband)
{
	for (int i = 0; i < sband->n_iftype_data; i++) {
		const struct ieee80211_sta_eht_cap *eht =
			&sband->iftype_data[i].eht_cap;

		if (eht->has_eht &&
		    (eht->eht_cap_elem.phy_cap_info[0] &
		     IEEE80211_EHT_PHY_CAP0_320MHZ_IN_6GHZ))
			return true;
	}
	return false;
}

static bool cfg80211_chandef_usable_permit(struct wiphy *wiphy,
					   const struct cfg80211_chan_def *chandef,
					   u32 prohibited_flags,
					   u32 permitting_flags)
{
	struct ieee80211_supported_band *sband;
	int width;

	if (WARN_ON(!cfg80211_chandef_valid(chandef)))
		return false;
	sband = wiphy->bands[chandef->chan->band];
	if (!sband)
		return false;
	width = cfg80211_chandef_get_width(chandef);

	switch (chandef->width) {
	case NL80211_CHAN_WIDTH_5:
	case NL80211_CHAN_WIDTH_10:
	case NL80211_CHAN_WIDTH_20_NOHT:
	case NL80211_CHAN_WIDTH_1:
	case NL80211_CHAN_WIDTH_2:
	case NL80211_CHAN_WIDTH_4:
	case NL80211_CHAN_WIDTH_8:
	case NL80211_CHAN_WIDTH_16:
		break;
	case NL80211_CHAN_WIDTH_20:
		if (!sband->ht_cap.ht_supported &&
		    chandef->chan->band != NL80211_BAND_6GHZ)
			return false;
		break;
	case NL80211_CHAN_WIDTH_40:
		if (chandef->chan->band == NL80211_BAND_6GHZ)
			break;
		if (!cfg80211_band_has_ht40(sband))
			return false;
		/* the side the extension channel is on must be allowed */
		if (chandef->center_freq1 < chandef->chan->center_freq &&
		    chandef->chan->flags & IEEE80211_CHAN_NO_HT40MINUS)
			return false;
		if (chandef->center_freq1 > chandef->chan->center_freq &&
		    chandef->chan->flags & IEEE80211_CHAN_NO_HT40PLUS)
			return false;
		break;
	case NL80211_CHAN_WIDTH_80:
		prohibited_flags |= IEEE80211_CHAN_NO_80MHZ;
		if (chandef->chan->band != NL80211_BAND_6GHZ &&
		    !sband->vht_cap.vht_supported &&
		    !cfg80211_band_has_he_cap(sband,
					      IEEE80211_HE_PHY_CAP0_CHANNEL_WIDTH_SET_40MHZ_80MHZ_IN_5G))
			return false;
		break;
	case NL80211_CHAN_WIDTH_80P80:
		prohibited_flags |= IEEE80211_CHAN_NO_80MHZ;
		if (!(sband->vht_cap.cap & IEEE80211_VHT_CAP_SUPP_CHAN_WIDTH_160_80PLUS80MHZ) &&
		    !cfg80211_band_has_he_cap(sband,
					      IEEE80211_HE_PHY_CAP0_CHANNEL_WIDTH_SET_80PLUS80_MHZ_IN_5G))
			return false;
		break;
	case NL80211_CHAN_WIDTH_160:
		prohibited_flags |= IEEE80211_CHAN_NO_160MHZ;
		if (!(sband->vht_cap.cap & (IEEE80211_VHT_CAP_SUPP_CHAN_WIDTH_160MHZ |
					    IEEE80211_VHT_CAP_SUPP_CHAN_WIDTH_160_80PLUS80MHZ)) &&
		    !(sband->vht_cap.cap & IEEE80211_VHT_CAP_EXT_NSS_BW_MASK) &&
		    !cfg80211_band_has_he_cap(sband,
					      IEEE80211_HE_PHY_CAP0_CHANNEL_WIDTH_SET_160MHZ_IN_5G))
			return false;
		break;
	case NL80211_CHAN_WIDTH_320:
		prohibited_flags |= IEEE80211_CHAN_NO_320MHZ;
		if (!cfg80211_band_has_eht_320(sband))
			return false;
		break;
	default:
		WARN_ON_ONCE(1);
		return false;
	}

	/* every sub-channel: present, not disabled, not prohibited */
	if (width < 20) {
		if (!chandef->chan)
			return false;
		if (chandef->chan->flags & permitting_flags)
			return true;
		if (chandef->chan->flags &
		    (prohibited_flags | IEEE80211_CHAN_DISABLED))
			return false;
		return true;
	}
	if (chandef->width == NL80211_CHAN_WIDTH_80P80) {
		if (!cfg80211_secondary_chans_ok(wiphy, chandef->center_freq1, 80,
						 prohibited_flags |
							 IEEE80211_CHAN_DISABLED,
						 permitting_flags,
						 chandef->punctured & 0xf))
			return false;
		return cfg80211_secondary_chans_ok(wiphy, chandef->center_freq2, 80,
						   prohibited_flags |
							   IEEE80211_CHAN_DISABLED,
						   permitting_flags,
						   chandef->punctured >> 4);
	}
	return cfg80211_secondary_chans_ok(wiphy, chandef->center_freq1, width,
					   prohibited_flags |
						   IEEE80211_CHAN_DISABLED,
					   permitting_flags, chandef->punctured);
}

bool cfg80211_chandef_usable_internal(struct wiphy *wiphy,
				      const struct cfg80211_chan_def *chandef,
				      u32 prohibited_flags)
{
	return cfg80211_chandef_usable_permit(wiphy, chandef,
					      prohibited_flags, 0);
}

bool cfg80211_chandef_usable(struct wiphy *wiphy,
			     const struct cfg80211_chan_def *chandef,
			     u32 prohibited_flags)
{
	return cfg80211_chandef_usable_internal(wiphy, chandef,
						prohibited_flags);
}

/* ---- DFS ---- */

static bool cfg80211_seg_has_radar(struct wiphy *wiphy, u32 center, int bw)
{
	u32 f;

	if (bw < 20)
		bw = 20;
	for_each_subchan(seg_start(center, bw), seg_end(center, bw), f) {
		struct ieee80211_channel *c = ieee80211_get_channel(wiphy, (int)f);

		if (c && c->flags & IEEE80211_CHAN_RADAR)
			return true;
	}
	return false;
}

int cfg80211_chandef_dfs_required_full(struct wiphy *wiphy,
				       const struct cfg80211_chan_def *chandef,
				       enum nl80211_iftype iftype)
{
	int width;

	if (WARN_ON(!cfg80211_chandef_valid(chandef)))
		return -EINVAL;
	switch (iftype) {
	case NL80211_IFTYPE_ADHOC:
	case NL80211_IFTYPE_AP:
	case NL80211_IFTYPE_P2P_GO:
	case NL80211_IFTYPE_MESH_POINT:
		break;
	case NL80211_IFTYPE_AP_VLAN:
	case NL80211_IFTYPE_WDS:
	case NL80211_IFTYPE_MONITOR:
	case NL80211_IFTYPE_OCB:
	case NL80211_IFTYPE_P2P_DEVICE:
	case NL80211_IFTYPE_NAN:
	case NL80211_IFTYPE_STATION:
	case NL80211_IFTYPE_P2P_CLIENT:
		return 0;
	default:
		return 0;
	}
	width = cfg80211_chandef_get_width(chandef);
	if (width < 0)
		return -EINVAL;
	if (chandef->width == NL80211_CHAN_WIDTH_80P80)
		return (cfg80211_seg_has_radar(wiphy, chandef->center_freq1, 80) ||
			cfg80211_seg_has_radar(wiphy, chandef->center_freq2, 80)) ?
			       BIT(chandef->width) : 0;
	return cfg80211_seg_has_radar(wiphy, chandef->center_freq1, width) ?
		       BIT(chandef->width) : 0;
}

int cfg80211_chandef_dfs_required(struct wiphy *wiphy,
				  const struct cfg80211_chan_def *chandef,
				  enum nl80211_iftype iftype)
{
	return cfg80211_chandef_dfs_required_full(wiphy, chandef, iftype);
}

static bool cfg80211_seg_dfs_available(struct wiphy *wiphy, u32 center, int bw)
{
	bool radar = false;
	u32 f;

	if (bw < 20)
		bw = 20;
	for_each_subchan(seg_start(center, bw), seg_end(center, bw), f) {
		struct ieee80211_channel *c = ieee80211_get_channel(wiphy, (int)f);

		if (!c || c->flags & IEEE80211_CHAN_DISABLED)
			return false;
		if (c->flags & IEEE80211_CHAN_RADAR) {
			radar = true;
			if (c->dfs_state != NL80211_DFS_AVAILABLE)
				return false;
		}
	}
	(void)radar;
	return true;
}

static bool cfg80211_seg_dfs_usable(struct wiphy *wiphy, u32 center, int bw,
				    bool *any_radar)
{
	u32 f;

	if (bw < 20)
		bw = 20;
	for_each_subchan(seg_start(center, bw), seg_end(center, bw), f) {
		struct ieee80211_channel *c = ieee80211_get_channel(wiphy, (int)f);

		if (!c || c->flags & IEEE80211_CHAN_DISABLED)
			return false;
		if (c->flags & IEEE80211_CHAN_RADAR) {
			*any_radar = true;
			if (c->dfs_state == NL80211_DFS_UNAVAILABLE)
				return false;
		}
	}
	return true;
}

bool cfg80211_chandef_dfs_usable(struct wiphy *wiphy,
				 const struct cfg80211_chan_def *chandef)
{
	bool radar = false;
	int width;

	if (WARN_ON(!cfg80211_chandef_valid(chandef)))
		return false;
	width = cfg80211_chandef_get_width(chandef);
	if (chandef->width == NL80211_CHAN_WIDTH_80P80)
		return cfg80211_seg_dfs_usable(wiphy, chandef->center_freq1, 80,
					       &radar) &&
		       cfg80211_seg_dfs_usable(wiphy, chandef->center_freq2, 80,
					       &radar) &&
		       radar;
	return cfg80211_seg_dfs_usable(wiphy, chandef->center_freq1, width,
				       &radar) &&
	       radar;
}

static bool cfg80211_chandef_dfs_available(struct wiphy *wiphy,
					   const struct cfg80211_chan_def *chandef)
{
	int width = cfg80211_chandef_get_width(chandef);

	if (chandef->width == NL80211_CHAN_WIDTH_80P80)
		return cfg80211_seg_dfs_available(wiphy, chandef->center_freq1, 80) &&
		       cfg80211_seg_dfs_available(wiphy, chandef->center_freq2, 80);
	return cfg80211_seg_dfs_available(wiphy, chandef->center_freq1, width);
}

unsigned int cfg80211_chandef_dfs_cac_time(struct wiphy *wiphy,
					   const struct cfg80211_chan_def *chandef)
{
	unsigned int t = 0;
	int width = cfg80211_chandef_get_width(chandef);
	u32 f;

	if (width < 20)
		width = 20;
	for_each_subchan(seg_start(chandef->center_freq1, width),
			 seg_end(chandef->center_freq1, width), f) {
		struct ieee80211_channel *c = ieee80211_get_channel(wiphy, (int)f);

		if (c && c->flags & IEEE80211_CHAN_RADAR)
			t = max(t, c->dfs_cac_ms);
	}
	if (chandef->width == NL80211_CHAN_WIDTH_80P80) {
		for_each_subchan(seg_start(chandef->center_freq2, 80),
				 seg_end(chandef->center_freq2, 80), f) {
			struct ieee80211_channel *c =
				ieee80211_get_channel(wiphy, (int)f);

			if (c && c->flags & IEEE80211_CHAN_RADAR)
				t = max(t, c->dfs_cac_ms);
		}
	}
	return t;
}

void cfg80211_set_dfs_state(struct wiphy *wiphy,
			    const struct cfg80211_chan_def *chandef,
			    enum nl80211_dfs_state dfs_state)
{
	int width;
	u32 f;

	if (WARN_ON(!cfg80211_chandef_valid(chandef)))
		return;
	width = cfg80211_chandef_get_width(chandef);
	if (width < 20)
		width = 20;
	for_each_subchan(seg_start(chandef->center_freq1, width),
			 seg_end(chandef->center_freq1, width), f) {
		struct ieee80211_channel *c = ieee80211_get_channel(wiphy, (int)f);

		if (!c || !(c->flags & IEEE80211_CHAN_RADAR))
			continue;
		c->dfs_state = dfs_state;
		c->dfs_state_entered = jiffies;
	}
	if (chandef->width == NL80211_CHAN_WIDTH_80P80) {
		for_each_subchan(seg_start(chandef->center_freq2, 80),
				 seg_end(chandef->center_freq2, 80), f) {
			struct ieee80211_channel *c =
				ieee80211_get_channel(wiphy, (int)f);

			if (!c || !(c->flags & IEEE80211_CHAN_RADAR))
				continue;
			c->dfs_state = dfs_state;
			c->dfs_state_entered = jiffies;
		}
	}
}

/* ---- beaconing ---- */

bool cfg80211_reg_can_beacon_int(struct wiphy *wiphy,
				 struct cfg80211_chan_def *chandef,
				 enum nl80211_iftype iftype, bool check_no_ir)
{
	u32 prohibited = IEEE80211_CHAN_DISABLED;
	int dfs;

	if (check_no_ir)
		prohibited |= IEEE80211_CHAN_NO_IR;
	dfs = cfg80211_chandef_dfs_required(wiphy, chandef, iftype);
	if (dfs < 0)
		return false;
	if (dfs > 0) {
		/* radar channels: after the channel availability check */
		if (!cfg80211_chandef_dfs_available(wiphy, chandef))
			return false;
		prohibited &= ~IEEE80211_CHAN_NO_IR;
	}
	return cfg80211_chandef_usable(wiphy, chandef, prohibited);
}

/* A station of `wdev' connected on `chan' (or on a channel of the same
 * UNII band), or a GO of it already beaconing there: a GO or TDLS link may
 * initiate radiation on an IR_CONCURRENT channel then. */
static bool cfg80211_ir_permissive_check_wdev(enum nl80211_iftype iftype,
					      struct wireless_dev *wdev,
					      struct ieee80211_channel *chan)
{
	struct ieee80211_channel *other_chan = NULL;
	unsigned int link_id;
	int r1, r2;

	for_each_valid_link(wdev, link_id) {
		if (wdev->iftype == NL80211_IFTYPE_STATION &&
		    wdev->links[link_id].client.current_bss)
			other_chan = wdev->links[link_id].client.current_bss->pub.channel;
		/* A GO already beaconing on the channel lets another one
		 * beacon there too, even when the station it relied on has
		 * left -- but not outdoors on an indoor-only channel. */
		if (iftype == NL80211_IFTYPE_P2P_GO &&
		    wdev->iftype == NL80211_IFTYPE_P2P_GO &&
		    wdev->links[link_id].ap.beacon_interval &&
		    !(chan->flags & IEEE80211_CHAN_INDOOR_ONLY))
			other_chan = wdev->links[link_id].ap.chandef.chan;
		if (!other_chan)
			continue;
		if (chan == other_chan)
			return true;
		if (chan->band != NL80211_BAND_5GHZ &&
		    chan->band != NL80211_BAND_6GHZ)
			continue;
		r1 = cfg80211_get_unii(chan->center_freq);
		r2 = cfg80211_get_unii(other_chan->center_freq);
		if (r1 != -EINVAL && r1 == r2) {
			/* Channels 149-161 form one bundle with 165 in some
			 * countries, not in others (Indonesia): a station on
			 * 165 allows 149-161, one on 149-161 not 165. */
			if (chan->center_freq == 5825 &&
			    other_chan->center_freq != 5825)
				continue;
			return true;
		}
	}
	return false;
}

/* The relaxed rules some regulators allow for a device that asks for
 * them (REGULATORY_ENABLE_RELAX_NO_IR): a GO, or a station's TDLS link,
 * may initiate radiation on an IR_CONCURRENT channel while a station of
 * the same device is connected on that channel or in its UNII band (the
 * AP is the authorised master there), and on an indoor-only channel while
 * the system is known to be indoors. */
static bool cfg80211_ir_permissive_chan(struct wiphy *wiphy,
					enum nl80211_iftype iftype,
					struct ieee80211_channel *chan)
{
	struct wireless_dev *wdev;

	lockdep_assert_wiphy(wiphy);
	if (!(wiphy->regulatory_flags & REGULATORY_ENABLE_RELAX_NO_IR))
		return false;
	if (iftype != NL80211_IFTYPE_P2P_GO &&
	    iftype != NL80211_IFTYPE_STATION &&
	    iftype != NL80211_IFTYPE_P2P_CLIENT)
		return false;
	if (regulatory_indoor_allowed() &&
	    (chan->flags & IEEE80211_CHAN_INDOOR_ONLY))
		return true;
	if (!(chan->flags & IEEE80211_CHAN_IR_CONCURRENT))
		return false;
	/* only this device's interfaces: it may enforce the relaxation
	 * itself and refuse the GO otherwise */
	list_for_each_entry(wdev, &wiphy->wdev_list, list)
		if (cfg80211_ir_permissive_check_wdev(iftype, wdev, chan))
			return true;
	return false;
}

/* Beaconing on `chandef': every sub-channel enabled; radar channels only
 * once available (their NO_IR does not count then); the others without
 * `prohibited_flags' unless one of `permitting_flags' is set. */
static bool cfg80211_reg_can_beacon_permit(struct wiphy *wiphy,
					   struct cfg80211_chan_def *chandef,
					   enum nl80211_iftype iftype,
					   u32 prohibited_flags,
					   u32 permitting_flags)
{
	bool check_radar;
	int dfs_required;

	if (!cfg80211_chandef_usable_permit(wiphy, chandef,
					    IEEE80211_CHAN_DISABLED, 0))
		return false;
	dfs_required = cfg80211_chandef_dfs_required(wiphy, chandef, iftype);
	check_radar = dfs_required != 0;
	if (dfs_required > 0 &&
	    cfg80211_chandef_dfs_available(wiphy, chandef)) {
		prohibited_flags &= ~IEEE80211_CHAN_NO_IR;
		check_radar = false;
	}
	if (check_radar &&
	    !cfg80211_chandef_usable_permit(wiphy, chandef,
					    IEEE80211_CHAN_RADAR, 0))
		return false;
	return cfg80211_chandef_usable_permit(wiphy, chandef, prohibited_flags,
					      permitting_flags);
}

bool cfg80211_reg_check_beaconing(struct wiphy *wiphy,
				  struct cfg80211_chan_def *chandef,
				  struct cfg80211_beaconing_check_config *cfg)
{
	u32 permitting_flags = 0;
	bool check_no_ir = true;

	/* NO_IR does not apply where the relaxed rules allow initiating
	 * radiation (the caller holds the wiphy lock then) */
	if (cfg->relax)
		check_no_ir = !cfg80211_ir_permissive_chan(wiphy, cfg->iftype,
							   chandef->chan);
	if (cfg->reg_power == IEEE80211_REG_VLP_AP)
		permitting_flags |= IEEE80211_CHAN_ALLOW_6GHZ_VLP_AP;
	if ((cfg->iftype == NL80211_IFTYPE_P2P_GO ||
	     cfg->iftype == NL80211_IFTYPE_AP) &&
	    (chandef->width == NL80211_CHAN_WIDTH_20_NOHT ||
	     chandef->width == NL80211_CHAN_WIDTH_20))
		permitting_flags |= IEEE80211_CHAN_ALLOW_20MHZ_ACTIVITY;
	return cfg80211_reg_can_beacon_permit(wiphy, chandef, cfg->iftype,
					      check_no_ir ?
						      IEEE80211_CHAN_NO_IR : 0,
					      permitting_flags);
}

bool cfg80211_any_usable_channels(struct wiphy *wiphy,
				  unsigned long sband_mask,
				  u32 prohibited_flags)
{
	prohibited_flags |= IEEE80211_CHAN_DISABLED;
	for (int b = 0; b < NUM_NL80211_BANDS; b++) {
		struct ieee80211_supported_band *sband = wiphy->bands[b];

		if (!(sband_mask & BIT(b)) || !sband)
			continue;
		for (int i = 0; i < sband->n_channels; i++)
			if (!(sband->channels[i].flags & prohibited_flags))
				return true;
	}
	return false;
}

/* ---- per interface ---- */

struct cfg80211_chan_def *wdev_chandef(struct wireless_dev *wdev,
				       unsigned int link_id)
{
	lockdep_assert_wiphy(wdev->wiphy);
	WARN_ON(wdev->valid_links && !(wdev->valid_links & BIT(link_id)));
	WARN_ON(!wdev->valid_links && link_id > 0);
	if (link_id >= IEEE80211_MLD_MAX_NUM_LINKS)
		return NULL;
	switch (wdev->iftype) {
	case NL80211_IFTYPE_MESH_POINT:
		return &wdev->u.mesh.chandef;
	case NL80211_IFTYPE_ADHOC:
		return &wdev->u.ibss.chandef;
	case NL80211_IFTYPE_OCB:
		return &wdev->u.ocb.chandef;
	case NL80211_IFTYPE_AP:
	case NL80211_IFTYPE_P2P_GO:
		return &wdev->links[link_id].ap.chandef;
	default:
		return NULL;
	}
}

bool cfg80211_wdev_channel_allowed(struct wireless_dev *wdev,
				   struct ieee80211_channel *chan)
{
	struct wiphy *wiphy = wdev->wiphy;
	int idx;

	if (!chan || chan->flags & IEEE80211_CHAN_DISABLED)
		return false;
	if (!wiphy->n_radio || !wdev->radio_mask)
		return true;
	idx = cfg80211_get_radio_idx_by_chan(wiphy, chan);
	if (idx < 0)
		return false;
	return wdev->radio_mask & BIT(idx);
}

bool cfg80211_radio_chandef_valid(const struct wiphy_radio *radio,
				  const struct cfg80211_chan_def *chandef)
{
	int width = cfg80211_chandef_get_width(chandef);
	u32 freq;

	if (width < 0 || !chandef->chan)
		return false;
	freq = MHZ_TO_KHZ(chandef->center_freq1) - MHZ_TO_KHZ((u32)width) / 2;
	if (!ieee80211_radio_freq_range_valid(radio, freq, MHZ_TO_KHZ((u32)width)))
		return false;
	if (chandef->center_freq2) {
		freq = MHZ_TO_KHZ(chandef->center_freq2) - MHZ_TO_KHZ(40);
		if (!ieee80211_radio_freq_range_valid(radio, freq, MHZ_TO_KHZ(80)))
			return false;
	}
	return true;
}

bool cfg80211_is_sub_chan(struct cfg80211_chan_def *chandef,
			  struct ieee80211_channel *chan, bool primary_only)
{
	int width;
	u32 f;

	if (!chandef->chan)
		return false;
	if (chandef->chan == chan)
		return true;
	if (primary_only)
		return false;
	width = cfg80211_chandef_get_width(chandef);
	if (width < 20)
		return false;
	for_each_subchan(seg_start(chandef->center_freq1, width),
			 seg_end(chandef->center_freq1, width), f)
		if (f == chan->center_freq)
			return true;
	if (chandef->center_freq2)
		for_each_subchan(seg_start(chandef->center_freq2, 80),
				 seg_end(chandef->center_freq2, 80), f)
			if (f == chan->center_freq)
				return true;
	return false;
}

bool cfg80211_beaconing_iface_active(struct wireless_dev *wdev)
{
	lockdep_assert_wiphy(wdev->wiphy);
	switch (wdev->iftype) {
	case NL80211_IFTYPE_AP:
	case NL80211_IFTYPE_P2P_GO:
		for (unsigned int l = 0; l < ARRAY_SIZE(wdev->links); l++)
			if (wdev->links[l].ap.beacon_interval)
				return true;
		return false;
	case NL80211_IFTYPE_ADHOC:
		return wdev->u.ibss.ssid_len;
	case NL80211_IFTYPE_MESH_POINT:
		return wdev->u.mesh.id_len;
	default:
		return false;
	}
}

bool cfg80211_wdev_on_sub_chan(struct wireless_dev *wdev,
			       struct ieee80211_channel *chan, bool primary_only)
{
	for (unsigned int l = 0; l < ARRAY_SIZE(wdev->links); l++) {
		struct cfg80211_chan_def *c;

		if (wdev->valid_links && !(wdev->valid_links & BIT(l)))
			continue;
		if (!wdev->valid_links && l)
			break;
		c = wdev_chandef(wdev, l);
		if (c && cfg80211_is_sub_chan(c, chan, primary_only))
			return true;
	}
	return false;
}

bool cfg80211_any_wiphy_oper_chan(struct wiphy *wiphy,
				  struct ieee80211_channel *chan)
{
	struct wireless_dev *wdev;

	lockdep_assert_wiphy(wiphy);
	list_for_each_entry(wdev, &wiphy->wdev_list, list) {
		if (!cfg80211_beaconing_iface_active(wdev))
			continue;
		if (cfg80211_wdev_on_sub_chan(wdev, chan, false))
			return true;
	}
	return false;
}

/* Wi-Fi 8 (UHR) NPCA and DBE: not supported by any driver here. */
bool cfg80211_chandef_npca_valid(struct wiphy *wiphy,
				 const struct cfg80211_chan_def *chandef,
				 const struct ieee80211_uhr_npca_info *npca)
{
	(void)wiphy;
	(void)chandef;
	(void)npca;
	return false;
}

int cfg80211_chandef_add_npca(struct wiphy *wiphy,
			      struct cfg80211_chan_def *chandef,
			      const struct ieee80211_uhr_npca_info *npca)
{
	(void)wiphy;
	(void)chandef;
	(void)npca;
	return -EOPNOTSUPP;
}

int cfg80211_chandef_add_dbe(struct cfg80211_chan_def *chandef,
			     const struct ieee80211_uhr_dbe_info *dbe)
{
	(void)chandef;
	(void)dbe;
	return -EOPNOTSUPP;
}

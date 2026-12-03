/* Host test of the Intel wireless driver (host/test-wifi.sh iwl): the NVM
 * parser of kernel/dev/nic/wireless/iwlwifi/iwl-nvm-parse.c (the NVM
 * sections of the 8000 family read by the mvm op mode, and the regulatory
 * domain built from the firmware's MCC answer), compiled in this unit so
 * the test reaches the section layout and the channel tables.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "kernel/dev/nic/wireless/iwlwifi/iwl-nvm-parse.c"
#include "iwl_test.h"

static u32 nvm_rng = 0x2545f491;
static u32 nvm_rand(void)
{
	nvm_rng ^= nvm_rng << 13;
	nvm_rng ^= nvm_rng >> 17;
	nvm_rng ^= nvm_rng << 5;
	return nvm_rng;
}

#define NVM_ALL_FLAGS (NVM_CHANNEL_VALID | NVM_CHANNEL_IBSS |              \
		       NVM_CHANNEL_ACTIVE | NVM_CHANNEL_40MHZ |               \
		       NVM_CHANNEL_80MHZ | NVM_CHANNEL_160MHZ)

struct nvm_secs {
	__le16 sw[16];
	__le16 phy_sku[8];
	__le16 regulatory[0x600];
	__le16 mac_override[8];
	__be16 hw[0x200];
};

static void nvm_fill(struct nvm_secs *s, u16 ch_flags, int lar)
{
	static const u8 mac[ETH_ALEN] = { 0x00, 0x11, 0x22, 0x33, 0x44, 0x55 };

	memset(s, 0, sizeof(*s));
	*(__le32 *)&s->sw[NVM_VERSION_EXT_NVM] = cpu_to_le32(0xE40);
	*(__le32 *)&s->sw[N_HW_ADDRS_FAMILY_8000] = cpu_to_le32(5);
	*(__le32 *)&s->phy_sku[RADIO_CFG_FAMILY_EXT_NVM] =
		cpu_to_le32(0x3 << 24 | 0x3 << 28); /* tx/rx antennas A+B */
	*(__le32 *)&s->phy_sku[SKU_FAMILY_8000] =
		cpu_to_le32(NVM_SKU_CAP_BAND_24GHZ | NVM_SKU_CAP_BAND_52GHZ |
			    NVM_SKU_CAP_11N_ENABLE | NVM_SKU_CAP_11AC_ENABLE);
	for (int i = 0; i < IWL_NVM_NUM_CHANNELS_EXT; i++)
		s->regulatory[NVM_CHANNELS_EXTENDED + i] = cpu_to_le16(ch_flags);
	s->regulatory[NVM_LAR_OFFSET] = cpu_to_le16(lar ? NVM_LAR_ENABLED : 0);
	memcpy(&s->mac_override[MAC_ADDRESS_OVERRIDE_EXT_NVM], mac, ETH_ALEN);
}

static struct iwl_nvm_data *nvm_parse(struct iwl_trans *trans,
				      struct nvm_secs *s, bool with_hw)
{
	static struct iwl_fw fw;

	return iwl_parse_nvm_data(trans, trans->cfg, &fw,
				  with_hw ? s->hw : NULL, s->sw, NULL,
				  s->regulatory, s->mac_override, s->phy_sku,
				  0x3, 0x3);
}

/* The 8000 family (AC 8260 of the ThinkPad P50): a well-formed NVM. */
void iwlt_nvm_8000(struct iwl_trans *trans);
void iwlt_nvm_8000(struct iwl_trans *trans)
{
	static const u8 mac[ETH_ALEN] = { 0x00, 0x11, 0x22, 0x33, 0x44, 0x55 };
	struct nvm_secs *s = kzalloc(sizeof(*s), GFP_KERNEL);
	struct iwl_nvm_data *d;

	T_ASSERT(s);
	T_EQ(trans->cfg->nvm_type, IWL_NVM_EXT);
	nvm_fill(s, NVM_ALL_FLAGS, 1);
	d = nvm_parse(trans, s, true);
	T_ASSERT(d);
	T_ASSERT(!memcmp(d->hw_addr, mac, ETH_ALEN));
	T_EQ(d->n_hw_addrs, 5);
	T_EQ(d->nvm_version, 0xE40);
	T_ASSERT(d->lar_enabled);
	T_ASSERT(d->sku_cap_band_24ghz_enable && d->sku_cap_band_52ghz_enable);
	T_ASSERT(d->sku_cap_11n_enable && d->sku_cap_11ac_enable);
	T_EQ(d->bands[NL80211_BAND_2GHZ].n_channels, NUM_2GHZ_CHANNELS);
	T_EQ(d->bands[NL80211_BAND_5GHZ].n_channels,
	     IWL_NVM_NUM_CHANNELS_EXT - NUM_2GHZ_CHANNELS);
	T_EQ(d->bands[NL80211_BAND_2GHZ].channels[0].center_freq, 2412);
	T_EQ(d->bands[NL80211_BAND_5GHZ].channels[0].center_freq, 5180);
	T_ASSERT(d->vht160_supported);
	T_ASSERT(d->bands[NL80211_BAND_5GHZ].vht_cap.vht_supported);
	kfree(d);

	/* 5 GHz switched off in the SKU: no 5 GHz channels */
	nvm_fill(s, NVM_ALL_FLAGS, 1);
	*(__le32 *)&s->phy_sku[SKU_FAMILY_8000] =
		cpu_to_le32(NVM_SKU_CAP_BAND_24GHZ | NVM_SKU_CAP_11N_ENABLE);
	d = nvm_parse(trans, s, true);
	T_ASSERT(d);
	T_EQ(d->bands[NL80211_BAND_5GHZ].n_channels, 0);
	T_ASSERT(!d->sku_cap_11ac_enable);
	kfree(d);

	/* the reserved MAC in the override section and no OTP to fall back
	 * on: logged, kept (it is a valid unicast address) */
	nvm_fill(s, NVM_ALL_FLAGS, 1);
	memcpy(&s->mac_override[MAC_ADDRESS_OVERRIDE_EXT_NVM],
	       "\x02\xcc\xaa\xff\xee\x00", ETH_ALEN);
	d = nvm_parse(trans, s, false);
	T_ASSERT(d && d->hw_addr[0] == 0x02);
	kfree(d);
	/* a multicast MAC: refused */
	memcpy(&s->mac_override[MAC_ADDRESS_OVERRIDE_EXT_NVM],
	       "\x01\x00\x5e\x00\x00\x01", ETH_ALEN);
	T_ASSERT(!nvm_parse(trans, s, false));

	/* random flags, SKUs, antennas and LAR settings */
	for (int it = 0; it < 20000; it++) {
		nvm_fill(s, 0, nvm_rand() & 1);
		for (int i = 0; i < IWL_NVM_NUM_CHANNELS_EXT; i++)
			s->regulatory[i] = cpu_to_le16((u16)nvm_rand());
		*(__le32 *)&s->phy_sku[SKU_FAMILY_8000] = cpu_to_le32(nvm_rand());
		*(__le32 *)&s->phy_sku[RADIO_CFG_FAMILY_EXT_NVM] =
			cpu_to_le32(nvm_rand());
		*(__le32 *)&s->sw[NVM_VERSION_EXT_NVM] =
			cpu_to_le32(nvm_rand() & 0xffff);
		*(__le32 *)&s->sw[N_HW_ADDRS_FAMILY_8000] =
			cpu_to_le32(nvm_rand());
		d = nvm_parse(trans, s, true);
		if (!d)
			continue;
		T_ASSERT(d->bands[NL80211_BAND_2GHZ].n_channels <=
			 NUM_2GHZ_CHANNELS);
		T_ASSERT(d->bands[NL80211_BAND_2GHZ].n_channels +
				 d->bands[NL80211_BAND_5GHZ].n_channels <=
			 IWL_NVM_NUM_CHANNELS_EXT);
		kfree(d);
	}
	kfree(s);
}

/* The regulatory domain built from the firmware's channel list (LAR). */
void iwlt_nvm_mcc(struct iwl_trans *trans);
void iwlt_nvm_mcc(struct iwl_trans *trans)
{
	int max = trans->cfg->unii9_supported ? (int)IWL_NVM_NUM_CHANNELS_UNII9 :
		  trans->cfg->uhb_supported   ? IWL_NVM_NUM_CHANNELS_UHB :
		  trans->cfg->nvm_type == IWL_NVM_EXT ? IWL_NVM_NUM_CHANNELS_EXT :
							(int)IWL_NVM_NUM_CHANNELS;
	__le32 *ch = kcalloc(max + 16, sizeof(*ch), GFP_KERNEL);
	struct ieee80211_regdomain *rd;
	enum iwl_puncturing_status punct;

	T_ASSERT(ch);
	for (int i = 0; i < max; i++)
		ch[i] = cpu_to_le32(NVM_ALL_FLAGS);
	rd = iwl_parse_nvm_mcc_info(trans, max, ch, ('D' << 8) | 'E', 0, 0, 0,
				    &punct);
	T_ASSERT(!IS_ERR_OR_NULL(rd));
	T_ASSERT(rd->alpha2[0] == 'D' && rd->alpha2[1] == 'E');
	T_ASSERT(rd->n_reg_rules >= 2 && rd->n_reg_rules <= (u32)max);
	for (u32 r = 0; r < rd->n_reg_rules; r++)
		T_ASSERT(rd->reg_rules[r].freq_range.start_freq_khz <
			 rd->reg_rules[r].freq_range.end_freq_khz);
	kfree(rd);

	/* no valid channel at all (firmware booted in rfkill): one rule */
	memset(ch, 0, sizeof(*ch) * max);
	rd = iwl_parse_nvm_mcc_info(trans, max, ch, ('U' << 8) | 'S', 0, 0, 0,
				    NULL);
	T_ASSERT(!IS_ERR_OR_NULL(rd));
	T_EQ(rd->n_reg_rules, 1);
	kfree(rd);

	/* random flags and counts (more than the table: truncated) */
	for (int it = 0; it < 20000; it++) {
		int n = (int)(nvm_rand() % (u32)(max + 16));

		for (int i = 0; i < n; i++)
			ch[i] = cpu_to_le32(nvm_rand());
		rd = iwl_parse_nvm_mcc_info(trans, n, ch, (u16)nvm_rand(),
					    (u16)nvm_rand(), nvm_rand(),
					    (u8)(nvm_rand() % 8), &punct);
		if (IS_ERR_OR_NULL(rd))
			continue;
		T_ASSERT(rd->n_reg_rules >= 1 &&
			 rd->n_reg_rules <= (u32)(n > 0 ? (n < max ? n : max) : 1));
		kfree(rd);
	}
	kfree(ch);
}

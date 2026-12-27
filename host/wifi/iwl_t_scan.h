// SPDX-License-Identifier: GPL-2.0
/*
 * The fake firmware's look at a scan command, for the op modes that use
 * SCAN_REQ_UMAC (included by iwl_t_mvm.c and iwl_t_mld.c).
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef IWL_T_SCAN_H
#define IWL_T_SCAN_H

/* The scan command as the firmware reads it (versions 14 to 18; older ones
 * have no 6 GHz): the channel list and the SSID list lie in arrays of a
 * fixed size, and 6 GHz channels come in a scan of their own. */
static void fw_scan_cmd(const void *data, u16 len)
{
	const struct iwl_scan_req_umac_v17 *c = data;
	const struct iwl_scan_channel_params_v7 *cp = &c->scan_params.channel_params;
	const struct iwl_scan_probe_params_v4 *pp = &c->scan_params.probe_params;
	size_t size = sizeof(*c), room = ARRAY_SIZE(cp->channel_config);
	int ver = iwl_fw_lookup_cmd_ver(g_fwimg, SCAN_REQ_UMAC, IWL_FW_CMD_VER_UNKNOWN);
	int n6 = 0;

	g_fw.scan_ver = ver;
	g_fw.scan_channels = 0;
	if (ver < 14)
		return;
	if (ver > 18) {
		fw_assert("SCAN_REQ_UMAC v%d: not known here", ver);
		return;
	}
	if (ver == 18) {
		/* as v17 up to the channels, of which it holds more */
		const struct iwl_scan_req_umac_v18 *c8 = data;

		BUILD_BUG_ON(offsetof(typeof(*c), scan_params.channel_params.channel_config) !=
			     offsetof(typeof(*c8), scan_params.channel_params.channel_config));
		size = sizeof(*c8);
		room = ARRAY_SIZE(c8->scan_params.channel_params.channel_config);
		pp = &c8->scan_params.probe_params;
	}
	if (len != size) {
		fw_assert("SCAN_REQ_UMAC v%d: %u bytes, not %zu", ver, len, size);
		return;
	}
	if (!cp->count || cp->count > room) {
		fw_assert("SCAN_REQ_UMAC: %u channels", cp->count);
		return;
	}
	for (unsigned int i = 0; i < ARRAY_SIZE(pp->direct_scan); i++) {
		const struct iwl_ssid_ie *ie = &pp->direct_scan[i];

		if (ie->len > IEEE80211_MAX_SSID_LEN || (ie->len && ie->id != WLAN_EID_SSID))
			fw_assert("SCAN_REQ_UMAC: SSID %u: id %u length %u", i, ie->id, ie->len);
	}
	if (pp->short_ssid_num > SCAN_SHORT_SSID_MAX_SIZE ||
	    pp->bssid_num > SCAN_BSSID_MAX_SIZE)
		fw_assert("SCAN_REQ_UMAC: %u short SSIDs, %u BSSIDs",
			  pp->short_ssid_num, pp->bssid_num);
	for (int i = 0; i < cp->count; i++) {
		const struct iwl_scan_channel_cfg_umac *ch = &cp->channel_config[i];
		u32 flags = le32_to_cpu(ch->flags);
		u8 band = ver < 17 ? ch->v2.band : flags >> IWL_CHAN_CFG_FLAGS_BAND_POS;

		if (!ch->channel_num || band > PHY_BAND_6 || ch->v5.iter_count != 1)
			fw_assert("SCAN_REQ_UMAC: entry %d: channel %u band %u count %u",
				  i, ch->channel_num, band, ch->v5.iter_count);
		n6 += band == PHY_BAND_6;
		for (int k = 0; k < i; k++) {
			const struct iwl_scan_channel_cfg_umac *o = &cp->channel_config[k];

			if (o->channel_num == ch->channel_num &&
			    (ver < 17 ? o->v2.band :
					le32_to_cpu(o->flags) >> IWL_CHAN_CFG_FLAGS_BAND_POS) == band)
				fw_assert("SCAN_REQ_UMAC: channel %u twice", ch->channel_num);
		}
	}
	if (n6 && n6 != cp->count)
		fw_assert("SCAN_REQ_UMAC: %d 6 GHz channels among %u", n6, cp->count);
	g_fw.scan_channels = cp->count;
	g_fw.scan_6ghz = n6 != 0;
}

#endif

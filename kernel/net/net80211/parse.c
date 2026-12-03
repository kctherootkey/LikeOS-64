/* LikeOS net80211 -- parsing of the elements of received management
 * frames (beacons, probe and association responses, action frames).
 *
 * Every element is bounds-checked against the frame and, for the ones
 * with a fixed or self-describing layout, against its own minimum size
 * before a pointer to it is stored; a malformed element sets parse_error
 * and is ignored.  A CRC over the elements whose change matters to a
 * connected station (WMM parameters, ERP, HT/VHT/HE/EHT operation,
 * channel switch, power constraint, TIM for us) lets the beacon path skip
 * unchanged beacons cheaply.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "ieee80211_i.h"

static u32 n80211_crc(u32 crc, const u8 *p, size_t len)
{
	return crc32_le(crc, p, len);
}

static void n80211_parse_vendor(const u8 *pos, u8 elen, bool calc_crc,
				struct ieee802_11_elems *elems, u32 *crc)
{
	/* Microsoft/Wi-Fi Alliance OUI: WMM is all that matters here */
	if (elen < 4 || pos[0] != 0x00 || pos[1] != 0x50 || pos[2] != 0xf2)
		return;
	if (pos[3] != 2 /* WMM */ || elen < 5)
		return;
	switch (pos[4]) {
	case 0: /* WMM information element */
		if (elen != 7)
			break;
		elems->wmm_info = pos;
		elems->wmm_info_len = elen;
		break;
	case 1: /* WMM parameter element */
		if (elen != 24)
			break;
		if (calc_crc)
			*crc = n80211_crc(*crc, pos - 2, elen + 2u);
		elems->wmm_param = pos;
		elems->wmm_param_len = elen;
		break;
	default:
		break;
	}
}

static void n80211_parse_extension(const u8 *data, u8 len, bool calc_crc,
				   struct ieee802_11_elems *elems, u32 *crc)
{
	const u8 *pos = data + 1;
	u8 elen = (u8)(len - 1);

	if (len < 1)
		return;
	switch (data[0]) {
	case WLAN_EID_EXT_HE_CAPABILITY:
		if (ieee80211_he_capa_size_ok(pos, elen)) {
			elems->he_cap = pos;
			elems->he_cap_len = elen;
		} else {
			elems->parse_error = true;
		}
		break;
	case WLAN_EID_EXT_HE_OPERATION:
		if (elen >= sizeof(struct ieee80211_he_operation) &&
		    elen >= ieee80211_he_oper_size(pos) - 1) {
			if (calc_crc)
				*crc = n80211_crc(*crc, data - 2, len + 2u);
			elems->he_operation = (const void *)pos;
		} else {
			elems->parse_error = true;
		}
		break;
	case WLAN_EID_EXT_HE_MU_EDCA:
		if (calc_crc)
			*crc = n80211_crc(*crc, data - 2, len + 2u);
		if (elen >= sizeof(*elems->mu_edca_param_set))
			elems->mu_edca_param_set = (const void *)pos;
		break;
	case WLAN_EID_EXT_UORA:
		if (elen >= 1)
			elems->uora_element = pos;
		break;
	case WLAN_EID_EXT_HE_SPR:
		if (elen >= sizeof(*elems->he_spr) &&
		    elen >= ieee80211_he_spr_size(pos) - 1)
			elems->he_spr = (const void *)pos;
		break;
	case WLAN_EID_EXT_HE_6GHZ_CAPA:
		if (elen == sizeof(*elems->he_6ghz_capa))
			elems->he_6ghz_capa = (const void *)pos;
		else
			elems->parse_error = true;
		break;
	case WLAN_EID_EXT_EHT_CAPABILITY:
		if (ieee80211_eht_capa_size_ok(elems->he_cap, pos, elen,
					       false)) {
			elems->eht_cap = pos;
			elems->eht_cap_len = elen;
		} else {
			elems->parse_error = true;
		}
		break;
	case WLAN_EID_EXT_EHT_OPERATION:
		if (ieee80211_eht_oper_size_ok(pos, elen)) {
			if (calc_crc)
				*crc = n80211_crc(*crc, data - 2, len + 2u);
			elems->eht_operation = (const void *)pos;
		} else {
			elems->parse_error = true;
		}
		break;
	default:
		break;
	}
}

struct ieee802_11_elems *
ieee802_11_parse_elems_full(struct ieee80211_elems_parse_params *params)
{
	struct ieee802_11_elems *elems;
	const u8 *pos = params->start;
	size_t left = params->len;
	bool calc_crc = params->filter != 0;
	u32 crc = params->crc;
	DECLARE_BITMAP(seen_elems, 256);

	elems = kzalloc(sizeof(*elems), GFP_ATOMIC);
	if (!elems)
		return NULL;
	elems->ie_start = params->start;
	elems->total_len = params->len;
	bitmap_zero(seen_elems, 256);

	while (left >= 2) {
		u8 id = pos[0], elen = pos[1];
		bool elem_parse_failed = false;

		left -= 2;
		pos += 2;
		if (elen > left) {
			elems->parse_error = true;
			break;
		}
		switch (id) {
		case WLAN_EID_SSID:
		case WLAN_EID_SUPP_RATES:
		case WLAN_EID_FH_PARAMS:
		case WLAN_EID_DS_PARAMS:
		case WLAN_EID_CF_PARAMS:
		case WLAN_EID_TIM:
		case WLAN_EID_IBSS_PARAMS:
		case WLAN_EID_CHALLENGE:
		case WLAN_EID_RSN:
		case WLAN_EID_ERP_INFO:
		case WLAN_EID_EXT_SUPP_RATES:
		case WLAN_EID_HT_CAPABILITY:
		case WLAN_EID_HT_OPERATION:
		case WLAN_EID_VHT_CAPABILITY:
		case WLAN_EID_VHT_OPERATION:
		case WLAN_EID_MESH_ID:
		case WLAN_EID_MESH_CONFIG:
		case WLAN_EID_PEER_MGMT:
		case WLAN_EID_PREQ:
		case WLAN_EID_PREP:
		case WLAN_EID_PERR:
		case WLAN_EID_RANN:
		case WLAN_EID_CHANNEL_SWITCH:
		case WLAN_EID_EXT_CHANSWITCH_ANN:
		case WLAN_EID_COUNTRY:
		case WLAN_EID_PWR_CONSTRAINT:
		case WLAN_EID_TIMEOUT_INTERVAL:
		case WLAN_EID_SECONDARY_CHANNEL_OFFSET:
		case WLAN_EID_WIDE_BW_CHANNEL_SWITCH:
		case WLAN_EID_CHAN_SWITCH_PARAM:
		case WLAN_EID_EXT_CAPABILITY:
		case WLAN_EID_CHAN_SWITCH_TIMING:
		case WLAN_EID_LINK_ID:
		case WLAN_EID_BSS_MAX_IDLE_PERIOD:
		case WLAN_EID_RSNX:
		case WLAN_EID_S1G_BCN_COMPAT:
		case WLAN_EID_S1G_CAPABILITIES:
		case WLAN_EID_S1G_OPERATION:
		case WLAN_EID_AID_RESPONSE:
		case WLAN_EID_S1G_SHORT_BCN_INTERVAL:
			/* elements that may appear once only (the CSA
			 * wrapper may be split and is not checked) */
			if (test_bit(id, seen_elems)) {
				elems->parse_error = true;
				left -= elen;
				pos += elen;
				continue;
			}
			break;
		default:
			break;
		}
		if (calc_crc && id < 64 && (params->filter & (1ULL << id)))
			crc = n80211_crc(crc, pos - 2, elen + 2u);

		switch (id) {
		case WLAN_EID_SSID:
			if (elen > IEEE80211_MAX_SSID_LEN) {
				elem_parse_failed = true;
				break;
			}
			elems->ssid = pos;
			elems->ssid_len = elen;
			break;
		case WLAN_EID_SUPP_RATES:
			elems->supp_rates = pos;
			elems->supp_rates_len = elen;
			break;
		case WLAN_EID_DS_PARAMS:
			if (elen >= 1)
				elems->ds_params = pos;
			else
				elem_parse_failed = true;
			break;
		case WLAN_EID_TIM:
			if (elen >= sizeof(struct ieee80211_tim_ie)) {
				elems->tim = (const void *)pos;
				elems->tim_len = elen;
				elems->dtim_count = elems->tim->dtim_count;
				elems->dtim_period = elems->tim->dtim_period;
			} else {
				elem_parse_failed = true;
			}
			break;
		case WLAN_EID_VENDOR_SPECIFIC:
			n80211_parse_vendor(pos, elen, calc_crc, elems, &crc);
			break;
		case WLAN_EID_RSN:
			elems->rsn = pos;
			elems->rsn_len = elen;
			break;
		case WLAN_EID_RSNX:
			elems->rsnx = pos;
			elems->rsnx_len = elen;
			break;
		case WLAN_EID_ERP_INFO:
			if (elen >= 1)
				elems->erp_info = pos;
			else
				elem_parse_failed = true;
			break;
		case WLAN_EID_EXT_SUPP_RATES:
			elems->ext_supp_rates = pos;
			elems->ext_supp_rates_len = elen;
			break;
		case WLAN_EID_HT_CAPABILITY:
			if (elen >= sizeof(struct ieee80211_ht_cap))
				elems->ht_cap_elem = (const void *)pos;
			else
				elem_parse_failed = true;
			break;
		case WLAN_EID_HT_OPERATION:
			if (elen >= sizeof(struct ieee80211_ht_operation))
				elems->ht_operation = (const void *)pos;
			else
				elem_parse_failed = true;
			break;
		case WLAN_EID_VHT_CAPABILITY:
			if (elen >= sizeof(struct ieee80211_vht_cap))
				elems->vht_cap_elem = (const void *)pos;
			else
				elem_parse_failed = true;
			break;
		case WLAN_EID_VHT_OPERATION:
			if (elen >= sizeof(struct ieee80211_vht_operation))
				elems->vht_operation = (const void *)pos;
			else
				elem_parse_failed = true;
			break;
		case WLAN_EID_OPMODE_NOTIF:
			if (elen > 0)
				elems->opmode_notif = pos;
			else
				elem_parse_failed = true;
			break;
		case WLAN_EID_MIC:
			elems->mic = pos;
			elems->mic_len = elen;
			break;
		case WLAN_EID_TIMEOUT_INTERVAL:
			if (elen >= sizeof(struct ieee80211_timeout_interval_ie))
				elems->timeout_int = (const void *)pos;
			else
				elem_parse_failed = true;
			break;
		case WLAN_EID_COUNTRY:
			elems->country_elem = pos;
			elems->country_elem_len = elen;
			break;
		case WLAN_EID_PWR_CONSTRAINT:
			if (elen != 1) {
				elem_parse_failed = true;
				break;
			}
			elems->pwr_constr_elem = pos;
			break;
		case WLAN_EID_CHANNEL_SWITCH:
			if (elen != sizeof(struct ieee80211_channel_sw_ie)) {
				elem_parse_failed = true;
				break;
			}
			elems->ch_switch_ie = (const void *)pos;
			break;
		case WLAN_EID_EXT_CHANSWITCH_ANN:
			if (elen != sizeof(struct ieee80211_ext_chansw_ie)) {
				elem_parse_failed = true;
				break;
			}
			elems->ext_chansw_ie = (const void *)pos;
			break;
		case WLAN_EID_SECONDARY_CHANNEL_OFFSET:
			if (elen != 1) {
				elem_parse_failed = true;
				break;
			}
			elems->sec_chan_offs = pos;
			break;
		case WLAN_EID_WIDE_BW_CHANNEL_SWITCH:
			if (elen < sizeof(struct ieee80211_wide_bw_chansw_ie)) {
				elem_parse_failed = true;
				break;
			}
			elems->wide_bw_chansw_ie = (const void *)pos;
			break;
		case WLAN_EID_CHANNEL_SWITCH_WRAPPER: {
			/* the wide bandwidth sub-element of a CSA wrapper */
			const u8 *sub = pos;
			size_t sleft = elen;

			while (sleft >= 2) {
				u8 sid = sub[0], slen = sub[1];

				if ((size_t)slen + 2 > sleft)
					break;
				if (sid == WLAN_EID_WIDE_BW_CHANNEL_SWITCH &&
				    slen >= sizeof(struct ieee80211_wide_bw_chansw_ie))
					elems->wide_bw_chansw_ie =
						(const void *)(sub + 2);
				sleft -= (size_t)slen + 2;
				sub += (size_t)slen + 2;
			}
			break;
		}
		case WLAN_EID_CHAN_SWITCH_TIMING:
			break;
		case WLAN_EID_EXT_CAPABILITY:
			elems->ext_capab = pos;
			elems->ext_capab_len = elen;
			break;
		case WLAN_EID_ADDBA_EXT:
			if (elen < sizeof(struct ieee80211_addba_ext_ie)) {
				elem_parse_failed = true;
				break;
			}
			elems->addba_ext_ie = (const void *)pos;
			break;
		case WLAN_EID_AID_RESPONSE:
			if (elen >= 2)
				elems->aid_resp = pos;
			else
				elem_parse_failed = true;
			break;
		case WLAN_EID_BSS_MAX_IDLE_PERIOD:
			if (elen >= sizeof(*elems->max_idle_period_ie))
				elems->max_idle_period_ie = (const void *)pos;
			break;
		case WLAN_EID_EXTENSION:
			n80211_parse_extension(pos, elen, calc_crc, elems,
					       &crc);
			break;
		default:
			break;
		}
		if (elem_parse_failed)
			elems->parse_error = true;
		else
			__set_bit(id, seen_elems);
		left -= elen;
		pos += elen;
	}
	if (left != 0)
		elems->parse_error = true;
	elems->crc = crc;
	return elems;
}

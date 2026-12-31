/* LikeOS wireless core -- nl80211: the generic netlink family "nl80211",
 * its attribute policies, its locking (pre_doit/post_doit), the wiphy,
 * interface, protocol-feature and regulatory commands, and the command
 * table.  The remaining commands are in nl80211_cmd.c, the events in
 * nl80211_ev.c.
 *
 * User space (wpa_supplicant, hostapd, iw, the network manager) learns the
 * devices (GET_WIPHY: a split dump of their capabilities), configures
 * interfaces, scans, connects, installs keys, runs access points and
 * exchanges management and EAPOL frames through it; the core answers and
 * sends events to the groups "config", "scan", "regulatory", "mlme",
 * "vendor", "nan" and "testmode".
 *
 * Every attribute is validated against nl80211_policy (and the nested
 * policies) before a handler sees it; set commands need a privileged
 * sender.  Commands older than NL80211_CMD_REMOVE_LINK_STA are parsed
 * liberally (unknown attributes ignored) except for attributes from
 * NL80211_ATTR_HE_OBSS_PD on; newer commands strictly -- the
 * compatibility rules of the interface.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "nl80211_int.h"

/* ===========================================================================
 * Policies
 * ======================================================================== */

const struct nla_policy nl80211_key_default_policy[NUM_NL80211_KEY_DEFAULT_TYPES] = {
	[NL80211_KEY_DEFAULT_TYPE_UNICAST] = { .type = NLA_FLAG },
	[NL80211_KEY_DEFAULT_TYPE_MULTICAST] = { .type = NLA_FLAG },
};

const struct nla_policy nl80211_key_policy[NL80211_KEY_MAX + 1] = {
	[NL80211_KEY_DATA] = { .type = NLA_BINARY, .len = WLAN_MAX_KEY_LEN },
	[NL80211_KEY_IDX] = { .type = NLA_U8 },
	[NL80211_KEY_CIPHER] = { .type = NLA_U32 },
	[NL80211_KEY_SEQ] = { .type = NLA_BINARY, .len = 16 },
	[NL80211_KEY_DEFAULT] = { .type = NLA_FLAG },
	[NL80211_KEY_DEFAULT_MGMT] = { .type = NLA_FLAG },
	[NL80211_KEY_TYPE] = NLA_POLICY_MAX(NLA_U32, NUM_NL80211_KEYTYPES - 1),
	[NL80211_KEY_DEFAULT_TYPES] = NLA_POLICY_NESTED(nl80211_key_default_policy),
	[NL80211_KEY_MODE] = NLA_POLICY_RANGE(NLA_U8, 0, NL80211_KEY_SET_TX),
	[NL80211_KEY_DEFAULT_BEACON] = { .type = NLA_FLAG },
	[NL80211_KEY_LTF_SEED] = { .type = NLA_BINARY, .len = 48 },
};

const struct nla_policy nl80211_txq_params_policy[NL80211_TXQ_ATTR_MAX + 1] = {
	[NL80211_TXQ_ATTR_AC] = { .type = NLA_U8 },
	[NL80211_TXQ_ATTR_TXOP] = { .type = NLA_U16 },
	[NL80211_TXQ_ATTR_CWMIN] = { .type = NLA_U16 },
	[NL80211_TXQ_ATTR_CWMAX] = { .type = NLA_U16 },
	[NL80211_TXQ_ATTR_AIFS] = { .type = NLA_U8 },
};

const struct nla_policy nl80211_txattr_policy[NL80211_TXRATE_MAX + 1] = {
	[NL80211_TXRATE_LEGACY] = { .type = NLA_BINARY,
				    .len = NL80211_MAX_SUPP_RATES },
	[NL80211_TXRATE_HT] = { .type = NLA_BINARY,
				.len = NL80211_MAX_SUPP_HT_RATES },
	[NL80211_TXRATE_VHT] = NLA_POLICY_EXACT_LEN_WARN(sizeof(struct nl80211_txrate_vht)),
	[NL80211_TXRATE_GI] = { .type = NLA_U8 },
	[NL80211_TXRATE_HE] = NLA_POLICY_EXACT_LEN(sizeof(struct nl80211_txrate_he)),
	[NL80211_TXRATE_HE_GI] = NLA_POLICY_RANGE(NLA_U8, NL80211_RATE_INFO_HE_GI_0_8,
						  NL80211_RATE_INFO_HE_GI_3_2),
	[NL80211_TXRATE_HE_LTF] = NLA_POLICY_RANGE(NLA_U8, NL80211_RATE_INFO_HE_1XLTF,
						   NL80211_RATE_INFO_HE_4XLTF),
	[NL80211_TXRATE_EHT] = NLA_POLICY_EXACT_LEN(sizeof(struct nl80211_txrate_eht)),
	[NL80211_TXRATE_EHT_GI] = { .type = NLA_U8 },
	[NL80211_TXRATE_EHT_LTF] = { .type = NLA_U8 },
};

const struct nla_policy nl80211_attr_cqm_policy[NL80211_ATTR_CQM_MAX + 1] = {
	[NL80211_ATTR_CQM_RSSI_THOLD] = { .type = NLA_BINARY },
	[NL80211_ATTR_CQM_RSSI_HYST] = { .type = NLA_U32 },
	[NL80211_ATTR_CQM_RSSI_THRESHOLD_EVENT] = { .type = NLA_U32 },
	[NL80211_ATTR_CQM_TXE_RATE] = { .type = NLA_U32 },
	[NL80211_ATTR_CQM_TXE_PKTS] = { .type = NLA_U32 },
	[NL80211_ATTR_CQM_TXE_INTVL] = { .type = NLA_U32 },
	[NL80211_ATTR_CQM_RSSI_LEVEL] = { .type = NLA_S32 },
};

const struct nla_policy nl80211_rekey_policy[NUM_NL80211_REKEY_DATA] = {
	[NL80211_REKEY_DATA_KEK] = { .type = NLA_BINARY, .len = NL80211_KEK_EXT_LEN },
	[NL80211_REKEY_DATA_KCK] = { .type = NLA_BINARY, .len = NL80211_KCK_EXT_LEN_32 },
	[NL80211_REKEY_DATA_REPLAY_CTR] = NLA_POLICY_EXACT_LEN(NL80211_REPLAY_CTR_LEN),
	[NL80211_REKEY_DATA_AKM] = { .type = NLA_U32 },
};

static const struct nla_policy nl80211_match_band_rssi_policy[NUM_NL80211_BANDS] = {
	[NL80211_BAND_2GHZ] = { .type = NLA_S32 },
	[NL80211_BAND_5GHZ] = { .type = NLA_S32 },
	[NL80211_BAND_6GHZ] = { .type = NLA_S32 },
	[NL80211_BAND_60GHZ] = { .type = NLA_S32 },
	[NL80211_BAND_LC] = { .type = NLA_S32 },
};

const struct nla_policy nl80211_match_policy[NL80211_SCHED_SCAN_MATCH_ATTR_MAX + 1] = {
	[NL80211_SCHED_SCAN_MATCH_ATTR_SSID] = { .type = NLA_BINARY,
						 .len = IEEE80211_MAX_SSID_LEN },
	[NL80211_SCHED_SCAN_MATCH_ATTR_BSSID] = NLA_POLICY_EXACT_LEN_WARN(ETH_ALEN),
	[NL80211_SCHED_SCAN_MATCH_ATTR_RSSI] = { .type = NLA_U32 },
	[NL80211_SCHED_SCAN_MATCH_PER_BAND_RSSI] =
		NLA_POLICY_NESTED(nl80211_match_band_rssi_policy),
};

const struct nla_policy nl80211_plan_policy[NL80211_SCHED_SCAN_PLAN_MAX + 1] = {
	[NL80211_SCHED_SCAN_PLAN_INTERVAL] = { .type = NLA_U32 },
	[NL80211_SCHED_SCAN_PLAN_ITERATIONS] = { .type = NLA_U32 },
};

const struct nla_policy nl80211_bss_select_policy[NL80211_BSS_SELECT_ATTR_MAX + 1] = {
	[NL80211_BSS_SELECT_ATTR_RSSI] = { .type = NLA_FLAG },
	[NL80211_BSS_SELECT_ATTR_BAND_PREF] = { .type = NLA_U32 },
	[NL80211_BSS_SELECT_ATTR_RSSI_ADJUST] =
		NLA_POLICY_EXACT_LEN(sizeof(struct nl80211_bss_select_rssi_adjust)),
};

static const struct nla_policy reg_rule_policy[NL80211_REG_RULE_ATTR_MAX + 1] = {
	[NL80211_ATTR_REG_RULE_FLAGS] = { .type = NLA_U32 },
	[NL80211_ATTR_FREQ_RANGE_START] = { .type = NLA_U32 },
	[NL80211_ATTR_FREQ_RANGE_END] = { .type = NLA_U32 },
	[NL80211_ATTR_FREQ_RANGE_MAX_BW] = { .type = NLA_U32 },
	[NL80211_ATTR_POWER_RULE_MAX_ANT_GAIN] = { .type = NLA_U32 },
	[NL80211_ATTR_POWER_RULE_MAX_EIRP] = { .type = NLA_U32 },
	[NL80211_ATTR_DFS_CAC_TIME] = { .type = NLA_U32 },
	[NL80211_ATTR_POWER_RULE_PSD] = { .type = NLA_S8 },
};

const struct nla_policy sta_flags_policy[NL80211_STA_FLAG_MAX + 1] = {
	[NL80211_STA_FLAG_AUTHORIZED] = { .type = NLA_FLAG },
	[NL80211_STA_FLAG_SHORT_PREAMBLE] = { .type = NLA_FLAG },
	[NL80211_STA_FLAG_WME] = { .type = NLA_FLAG },
	[NL80211_STA_FLAG_MFP] = { .type = NLA_FLAG },
	[NL80211_STA_FLAG_AUTHENTICATED] = { .type = NLA_FLAG },
	[NL80211_STA_FLAG_TDLS_PEER] = { .type = NLA_FLAG },
	[NL80211_STA_FLAG_ASSOCIATED] = { .type = NLA_FLAG },
	[NL80211_STA_FLAG_SPP_AMSDU] = { .type = NLA_FLAG },
};

const struct nla_policy nl80211_sta_wme_policy[NL80211_STA_WME_MAX + 1] = {
	[NL80211_STA_WME_UAPSD_QUEUES] = { .type = NLA_U8 },
	[NL80211_STA_WME_MAX_SP] = { .type = NLA_U8 },
};

/* puncturing: one bit per 20 MHz subchannel of up to 320 MHz */
static const struct netlink_range_validation nl80211_punct_bitmap_range = {
	.min = 0,
	.max = 0xffff,
};

const struct nla_policy nl80211_policy[NUM_NL80211_ATTR] = {
	[0] = { .strict_start_type = NL80211_ATTR_HE_OBSS_PD },
	[NL80211_ATTR_WIPHY] = { .type = NLA_U32 },
	[NL80211_ATTR_WIPHY_NAME] = { .type = NLA_NUL_STRING, .len = 20 - 1 },
	[NL80211_ATTR_WIPHY_TXQ_PARAMS] = { .type = NLA_NESTED },
	[NL80211_ATTR_WIPHY_FREQ] = { .type = NLA_U32 },
	[NL80211_ATTR_WIPHY_CHANNEL_TYPE] = { .type = NLA_U32 },
	[NL80211_ATTR_WIPHY_EDMG_CHANNELS] = NLA_POLICY_RANGE(NLA_U8, 1, 0x3c),
	[NL80211_ATTR_WIPHY_EDMG_BW_CONFIG] = NLA_POLICY_RANGE(NLA_U8, 4, 15),
	[NL80211_ATTR_CHANNEL_WIDTH] = { .type = NLA_U32 },
	[NL80211_ATTR_CENTER_FREQ1] = { .type = NLA_U32 },
	[NL80211_ATTR_CENTER_FREQ1_OFFSET] = NLA_POLICY_RANGE(NLA_U32, 0, 999),
	[NL80211_ATTR_CENTER_FREQ2] = { .type = NLA_U32 },
	[NL80211_ATTR_WIPHY_RETRY_SHORT] = NLA_POLICY_MIN(NLA_U8, 1),
	[NL80211_ATTR_WIPHY_RETRY_LONG] = NLA_POLICY_MIN(NLA_U8, 1),
	[NL80211_ATTR_WIPHY_FRAG_THRESHOLD] = { .type = NLA_U32 },
	[NL80211_ATTR_WIPHY_RTS_THRESHOLD] = { .type = NLA_U32 },
	[NL80211_ATTR_WIPHY_COVERAGE_CLASS] = { .type = NLA_U8 },
	[NL80211_ATTR_WIPHY_DYN_ACK] = { .type = NLA_FLAG },
	[NL80211_ATTR_IFTYPE] = NLA_POLICY_MAX(NLA_U32, NL80211_IFTYPE_MAX),
	[NL80211_ATTR_IFINDEX] = { .type = NLA_U32 },
	[NL80211_ATTR_IFNAME] = { .type = NLA_NUL_STRING, .len = IFNAMSIZ - 1 },
	[NL80211_ATTR_MAC] = NLA_POLICY_EXACT_LEN_WARN(ETH_ALEN),
	[NL80211_ATTR_PREV_BSSID] = NLA_POLICY_EXACT_LEN_WARN(ETH_ALEN),
	[NL80211_ATTR_KEY] = { .type = NLA_NESTED },
	[NL80211_ATTR_KEY_DATA] = { .type = NLA_BINARY, .len = WLAN_MAX_KEY_LEN },
	[NL80211_ATTR_KEY_IDX] = NLA_POLICY_MAX(NLA_U8, 7),
	[NL80211_ATTR_KEY_CIPHER] = { .type = NLA_U32 },
	[NL80211_ATTR_KEY_DEFAULT] = { .type = NLA_FLAG },
	[NL80211_ATTR_KEY_SEQ] = { .type = NLA_BINARY, .len = 16 },
	[NL80211_ATTR_KEY_TYPE] = NLA_POLICY_MAX(NLA_U32, NUM_NL80211_KEYTYPES - 1),
	[NL80211_ATTR_BEACON_INTERVAL] = { .type = NLA_U32 },
	[NL80211_ATTR_DTIM_PERIOD] = { .type = NLA_U32 },
	[NL80211_ATTR_BEACON_HEAD] = { .type = NLA_BINARY,
				       .len = IEEE80211_MAX_DATA_LEN },
	[NL80211_ATTR_BEACON_TAIL] = { .type = NLA_BINARY,
				       .len = IEEE80211_MAX_DATA_LEN },
	[NL80211_ATTR_STA_AID] = NLA_POLICY_RANGE(NLA_U16, 1, IEEE80211_MAX_AID),
	[NL80211_ATTR_STA_FLAGS] = { .type = NLA_NESTED },
	[NL80211_ATTR_STA_LISTEN_INTERVAL] = { .type = NLA_U16 },
	[NL80211_ATTR_STA_SUPPORTED_RATES] = { .type = NLA_BINARY,
					       .len = NL80211_MAX_SUPP_RATES },
	[NL80211_ATTR_STA_PLINK_ACTION] =
		NLA_POLICY_MAX(NLA_U8, NUM_NL80211_PLINK_ACTIONS - 1),
	[NL80211_ATTR_STA_TX_POWER_SETTING] =
		NLA_POLICY_RANGE(NLA_U8, NL80211_TX_POWER_AUTOMATIC,
				 NL80211_TX_POWER_FIXED),
	[NL80211_ATTR_STA_TX_POWER] = { .type = NLA_S16 },
	[NL80211_ATTR_STA_VLAN] = { .type = NLA_U32 },
	[NL80211_ATTR_MNTR_FLAGS] = { .type = NLA_NESTED },
	[NL80211_ATTR_MESH_ID] = { .type = NLA_BINARY,
				   .len = IEEE80211_MAX_MESH_ID_LEN },
	[NL80211_ATTR_MPATH_NEXT_HOP] = NLA_POLICY_ETH_ADDR_COMPAT,
	[NL80211_ATTR_REG_ALPHA2] = { .type = NLA_STRING, .len = 2 },
	[NL80211_ATTR_REG_RULES] = { .type = NLA_NESTED },
	[NL80211_ATTR_BSS_CTS_PROT] = { .type = NLA_U8 },
	[NL80211_ATTR_BSS_SHORT_PREAMBLE] = { .type = NLA_U8 },
	[NL80211_ATTR_BSS_SHORT_SLOT_TIME] = { .type = NLA_U8 },
	[NL80211_ATTR_BSS_BASIC_RATES] = { .type = NLA_BINARY,
					   .len = NL80211_MAX_SUPP_RATES },
	[NL80211_ATTR_BSS_HT_OPMODE] = { .type = NLA_U16 },
	[NL80211_ATTR_MESH_CONFIG] = { .type = NLA_NESTED },
	[NL80211_ATTR_SUPPORT_MESH_AUTH] = { .type = NLA_FLAG },
	[NL80211_ATTR_HT_CAPABILITY] = NLA_POLICY_EXACT_LEN_WARN(NL80211_HT_CAPABILITY_LEN),
	[NL80211_ATTR_MGMT_SUBTYPE] = { .type = NLA_U8 },
	[NL80211_ATTR_IE] = { .type = NLA_BINARY, .len = IEEE80211_MAX_DATA_LEN },
	[NL80211_ATTR_SCAN_FREQUENCIES] = { .type = NLA_NESTED },
	[NL80211_ATTR_SCAN_SSIDS] = { .type = NLA_NESTED },
	[NL80211_ATTR_SSID] = NLA_POLICY_RANGE(NLA_BINARY, 1, IEEE80211_MAX_SSID_LEN),
	[NL80211_ATTR_AUTH_TYPE] = NLA_POLICY_MAX(NLA_U32, NL80211_AUTHTYPE_MAX),
	[NL80211_ATTR_REASON_CODE] = { .type = NLA_U16 },
	[NL80211_ATTR_FREQ_FIXED] = { .type = NLA_FLAG },
	[NL80211_ATTR_TIMED_OUT] = { .type = NLA_FLAG },
	[NL80211_ATTR_USE_MFP] = NLA_POLICY_RANGE(NLA_U32, NL80211_MFP_NO,
						  NL80211_MFP_OPTIONAL),
	[NL80211_ATTR_STA_FLAGS2] =
		NLA_POLICY_EXACT_LEN_WARN(sizeof(struct nl80211_sta_flag_update)),
	[NL80211_ATTR_CONTROL_PORT] = { .type = NLA_FLAG },
	[NL80211_ATTR_CONTROL_PORT_ETHERTYPE] = { .type = NLA_U16 },
	[NL80211_ATTR_CONTROL_PORT_NO_ENCRYPT] = { .type = NLA_FLAG },
	[NL80211_ATTR_CONTROL_PORT_OVER_NL80211] = { .type = NLA_FLAG },
	[NL80211_ATTR_PRIVACY] = { .type = NLA_FLAG },
	[NL80211_ATTR_STATUS_CODE] = { .type = NLA_U16 },
	[NL80211_ATTR_CIPHER_SUITE_GROUP] = { .type = NLA_U32 },
	[NL80211_ATTR_CIPHER_SUITES_PAIRWISE] = { .type = NLA_BINARY },
	[NL80211_ATTR_AKM_SUITES] = { .type = NLA_BINARY },
	[NL80211_ATTR_WPA_VERSIONS] = { .type = NLA_U32 },
	[NL80211_ATTR_PID] = { .type = NLA_U32 },
	[NL80211_ATTR_4ADDR] = { .type = NLA_U8 },
	[NL80211_ATTR_PMKID] = NLA_POLICY_EXACT_LEN_WARN(WLAN_PMKID_LEN),
	[NL80211_ATTR_DURATION] = { .type = NLA_U32 },
	[NL80211_ATTR_COOKIE] = { .type = NLA_U64 },
	[NL80211_ATTR_TX_RATES] = { .type = NLA_NESTED },
	[NL80211_ATTR_FRAME] = { .type = NLA_BINARY, .len = IEEE80211_MAX_DATA_LEN },
	[NL80211_ATTR_FRAME_MATCH] = { .type = NLA_BINARY },
	[NL80211_ATTR_PS_STATE] = NLA_POLICY_RANGE(NLA_U32, NL80211_PS_DISABLED,
						   NL80211_PS_ENABLED),
	[NL80211_ATTR_CQM] = { .type = NLA_NESTED },
	[NL80211_ATTR_LOCAL_STATE_CHANGE] = { .type = NLA_FLAG },
	[NL80211_ATTR_AP_ISOLATE] = { .type = NLA_U8 },
	[NL80211_ATTR_WIPHY_TX_POWER_SETTING] = { .type = NLA_U32 },
	[NL80211_ATTR_WIPHY_TX_POWER_LEVEL] = { .type = NLA_U32 },
	[NL80211_ATTR_FRAME_TYPE] = { .type = NLA_U16 },
	[NL80211_ATTR_WIPHY_ANTENNA_TX] = { .type = NLA_U32 },
	[NL80211_ATTR_WIPHY_ANTENNA_RX] = { .type = NLA_U32 },
	[NL80211_ATTR_MCAST_RATE] = { .type = NLA_U32 },
	[NL80211_ATTR_OFFCHANNEL_TX_OK] = { .type = NLA_FLAG },
	[NL80211_ATTR_KEY_DEFAULT_TYPES] = { .type = NLA_NESTED },
	[NL80211_ATTR_WOWLAN_TRIGGERS] = { .type = NLA_NESTED },
	[NL80211_ATTR_STA_PLINK_STATE] =
		NLA_POLICY_MAX(NLA_U8, NUM_NL80211_PLINK_STATES - 1),
	[NL80211_ATTR_MEASUREMENT_DURATION] = { .type = NLA_U16 },
	[NL80211_ATTR_MEASUREMENT_DURATION_MANDATORY] = { .type = NLA_FLAG },
	[NL80211_ATTR_MESH_PEER_AID] = NLA_POLICY_RANGE(NLA_U16, 1, IEEE80211_MAX_AID),
	[NL80211_ATTR_SCHED_SCAN_INTERVAL] = { .type = NLA_U32 },
	[NL80211_ATTR_REKEY_DATA] = { .type = NLA_NESTED },
	[NL80211_ATTR_SCAN_SUPP_RATES] = { .type = NLA_NESTED },
	[NL80211_ATTR_HIDDEN_SSID] = NLA_POLICY_RANGE(NLA_U32, NL80211_HIDDEN_SSID_NOT_IN_USE,
						      NL80211_HIDDEN_SSID_ZERO_CONTENTS),
	[NL80211_ATTR_IE_PROBE_RESP] = { .type = NLA_BINARY,
					 .len = IEEE80211_MAX_DATA_LEN },
	[NL80211_ATTR_IE_ASSOC_RESP] = { .type = NLA_BINARY,
					 .len = IEEE80211_MAX_DATA_LEN },
	[NL80211_ATTR_ROAM_SUPPORT] = { .type = NLA_FLAG },
	[NL80211_ATTR_STA_WME] = NLA_POLICY_NESTED(nl80211_sta_wme_policy),
	[NL80211_ATTR_SCHED_SCAN_MATCH] = { .type = NLA_NESTED },
	[NL80211_ATTR_TX_NO_CCK_RATE] = { .type = NLA_FLAG },
	[NL80211_ATTR_TDLS_ACTION] = { .type = NLA_U8 },
	[NL80211_ATTR_TDLS_DIALOG_TOKEN] = { .type = NLA_U8 },
	[NL80211_ATTR_TDLS_OPERATION] = { .type = NLA_U8 },
	[NL80211_ATTR_TDLS_SUPPORT] = { .type = NLA_FLAG },
	[NL80211_ATTR_TDLS_EXTERNAL_SETUP] = { .type = NLA_FLAG },
	[NL80211_ATTR_TDLS_INITIATOR] = { .type = NLA_FLAG },
	[NL80211_ATTR_DONT_WAIT_FOR_ACK] = { .type = NLA_FLAG },
	[NL80211_ATTR_PROBE_RESP] = { .type = NLA_BINARY,
				      .len = IEEE80211_MAX_DATA_LEN },
	[NL80211_ATTR_DFS_REGION] = { .type = NLA_U8 },
	[NL80211_ATTR_DISABLE_HT] = { .type = NLA_FLAG },
	[NL80211_ATTR_HT_CAPABILITY_MASK] = { .len = NL80211_HT_CAPABILITY_LEN },
	[NL80211_ATTR_NOACK_MAP] = { .type = NLA_U16 },
	[NL80211_ATTR_INACTIVITY_TIMEOUT] = { .type = NLA_U16 },
	[NL80211_ATTR_BG_SCAN_PERIOD] = { .type = NLA_U16 },
	[NL80211_ATTR_WDEV] = { .type = NLA_U64 },
	[NL80211_ATTR_USER_REG_HINT_TYPE] = { .type = NLA_U32 },
	[NL80211_ATTR_AUTH_DATA] = NLA_POLICY_MIN_LEN(1),
	[NL80211_ATTR_VHT_CAPABILITY] = NLA_POLICY_EXACT_LEN_WARN(NL80211_VHT_CAPABILITY_LEN),
	[NL80211_ATTR_SCAN_FLAGS] = { .type = NLA_U32 },
	[NL80211_ATTR_P2P_CTWINDOW] = NLA_POLICY_MAX(NLA_U8, 127),
	[NL80211_ATTR_P2P_OPPPS] = NLA_POLICY_MAX(NLA_U8, 1),
	[NL80211_ATTR_LOCAL_MESH_POWER_MODE] =
		NLA_POLICY_RANGE(NLA_U32, NL80211_MESH_POWER_ACTIVE,
				 NL80211_MESH_POWER_MAX),
	[NL80211_ATTR_ACL_POLICY] = { .type = NLA_U32 },
	[NL80211_ATTR_MAC_ADDRS] = { .type = NLA_NESTED },
	[NL80211_ATTR_STA_CAPABILITY] = { .type = NLA_U16 },
	[NL80211_ATTR_STA_EXT_CAPABILITY] = { .type = NLA_BINARY },
	[NL80211_ATTR_SPLIT_WIPHY_DUMP] = { .type = NLA_FLAG },
	[NL80211_ATTR_DISABLE_VHT] = { .type = NLA_FLAG },
	[NL80211_ATTR_VHT_CAPABILITY_MASK] = { .len = NL80211_VHT_CAPABILITY_LEN },
	[NL80211_ATTR_MDID] = { .type = NLA_U16 },
	[NL80211_ATTR_IE_RIC] = { .type = NLA_BINARY, .len = IEEE80211_MAX_DATA_LEN },
	[NL80211_ATTR_CRIT_PROT_ID] = { .type = NLA_U16 },
	[NL80211_ATTR_MAX_CRIT_PROT_DURATION] = { .type = NLA_U16 },
	[NL80211_ATTR_PEER_AID] = NLA_POLICY_RANGE(NLA_U16, 1, IEEE80211_MAX_AID),
	[NL80211_ATTR_CH_SWITCH_COUNT] = { .type = NLA_U32 },
	[NL80211_ATTR_CH_SWITCH_BLOCK_TX] = { .type = NLA_FLAG },
	[NL80211_ATTR_CSA_IES] = { .type = NLA_NESTED },
	[NL80211_ATTR_CNTDWN_OFFS_BEACON] = { .type = NLA_BINARY },
	[NL80211_ATTR_CNTDWN_OFFS_PRESP] = { .type = NLA_BINARY },
	[NL80211_ATTR_STA_SUPPORTED_CHANNELS] = NLA_POLICY_MIN_LEN(2),
	[NL80211_ATTR_STA_SUPPORTED_OPER_CLASSES] = NLA_POLICY_MIN_LEN(2),
	[NL80211_ATTR_HANDLE_DFS] = { .type = NLA_FLAG },
	[NL80211_ATTR_OPMODE_NOTIF] = { .type = NLA_U8 },
	[NL80211_ATTR_VENDOR_ID] = { .type = NLA_U32 },
	[NL80211_ATTR_VENDOR_SUBCMD] = { .type = NLA_U32 },
	[NL80211_ATTR_VENDOR_DATA] = { .type = NLA_BINARY },
	[NL80211_ATTR_QOS_MAP] = NLA_POLICY_RANGE(NLA_BINARY, IEEE80211_QOS_MAP_LEN_MIN,
						  IEEE80211_QOS_MAP_LEN_MAX),
	[NL80211_ATTR_MAC_HINT] = NLA_POLICY_EXACT_LEN_WARN(ETH_ALEN),
	[NL80211_ATTR_WIPHY_FREQ_HINT] = { .type = NLA_U32 },
	[NL80211_ATTR_TDLS_PEER_CAPABILITY] = { .type = NLA_U32 },
	[NL80211_ATTR_SOCKET_OWNER] = { .type = NLA_FLAG },
	[NL80211_ATTR_CSA_C_OFFSETS_TX] = { .type = NLA_BINARY },
	[NL80211_ATTR_USE_RRM] = { .type = NLA_FLAG },
	[NL80211_ATTR_TSID] = NLA_POLICY_MAX(NLA_U8, IEEE80211_NUM_TIDS - 1),
	[NL80211_ATTR_USER_PRIO] = NLA_POLICY_MAX(NLA_U8, IEEE80211_NUM_UPS - 1),
	[NL80211_ATTR_ADMITTED_TIME] = { .type = NLA_U16 },
	[NL80211_ATTR_SMPS_MODE] = { .type = NLA_U8 },
	[NL80211_ATTR_OPER_CLASS] = { .type = NLA_U8 },
	[NL80211_ATTR_MAC_MASK] = NLA_POLICY_EXACT_LEN_WARN(ETH_ALEN),
	[NL80211_ATTR_WIPHY_SELF_MANAGED_REG] = { .type = NLA_FLAG },
	[NL80211_ATTR_NETNS_FD] = { .type = NLA_U32 },
	[NL80211_ATTR_SCHED_SCAN_DELAY] = { .type = NLA_U32 },
	[NL80211_ATTR_REG_INDOOR] = { .type = NLA_FLAG },
	[NL80211_ATTR_PBSS] = { .type = NLA_FLAG },
	[NL80211_ATTR_BSS_SELECT] = { .type = NLA_NESTED },
	[NL80211_ATTR_STA_SUPPORT_P2P_PS] =
		NLA_POLICY_MAX(NLA_U8, NUM_NL80211_P2P_PS_STATUS - 1),
	[NL80211_ATTR_MU_MIMO_GROUP_DATA] = { .len = VHT_MUMIMO_GROUPS_DATA_LEN },
	[NL80211_ATTR_MU_MIMO_FOLLOW_MAC_ADDR] = NLA_POLICY_EXACT_LEN_WARN(ETH_ALEN),
	[NL80211_ATTR_NAN_MASTER_PREF] = NLA_POLICY_MIN(NLA_U8, 1),
	[NL80211_ATTR_BANDS] = { .type = NLA_U32 },
	[NL80211_ATTR_NAN_FUNC] = { .type = NLA_NESTED },
	[NL80211_ATTR_FILS_KEK] = { .type = NLA_BINARY, .len = FILS_MAX_KEK_LEN },
	[NL80211_ATTR_FILS_NONCES] = NLA_POLICY_EXACT_LEN_WARN(2 * FILS_NONCE_LEN),
	[NL80211_ATTR_MULTICAST_TO_UNICAST_ENABLED] = { .type = NLA_FLAG },
	[NL80211_ATTR_BSSID] = NLA_POLICY_EXACT_LEN_WARN(ETH_ALEN),
	[NL80211_ATTR_SCHED_SCAN_RELATIVE_RSSI] = { .type = NLA_S8 },
	[NL80211_ATTR_SCHED_SCAN_RSSI_ADJUST] =
		{ .len = sizeof(struct nl80211_bss_select_rssi_adjust) },
	[NL80211_ATTR_TIMEOUT_REASON] = { .type = NLA_U32 },
	[NL80211_ATTR_FILS_ERP_USERNAME] = { .type = NLA_BINARY,
					     .len = FILS_ERP_MAX_USERNAME_LEN },
	[NL80211_ATTR_FILS_ERP_REALM] = { .type = NLA_BINARY,
					  .len = FILS_ERP_MAX_REALM_LEN },
	[NL80211_ATTR_FILS_ERP_NEXT_SEQ_NUM] = { .type = NLA_U16 },
	[NL80211_ATTR_FILS_ERP_RRK] = { .type = NLA_BINARY,
					.len = FILS_ERP_MAX_RRK_LEN },
	[NL80211_ATTR_FILS_CACHE_ID] = NLA_POLICY_EXACT_LEN_WARN(2),
	[NL80211_ATTR_PMK] = { .type = NLA_BINARY, .len = PMK_MAX_LEN },
	[NL80211_ATTR_PMKR0_NAME] = NLA_POLICY_EXACT_LEN(WLAN_PMK_NAME_LEN),
	[NL80211_ATTR_SCHED_SCAN_MULTI] = { .type = NLA_FLAG },
	[NL80211_ATTR_EXTERNAL_AUTH_SUPPORT] = { .type = NLA_FLAG },
	[NL80211_ATTR_TXQ_LIMIT] = { .type = NLA_U32 },
	[NL80211_ATTR_TXQ_MEMORY_LIMIT] = { .type = NLA_U32 },
	[NL80211_ATTR_TXQ_QUANTUM] = { .type = NLA_U32 },
	[NL80211_ATTR_HE_CAPABILITY] =
		NLA_POLICY_RANGE(NLA_BINARY, NL80211_HE_MIN_CAPABILITY_LEN,
				 NL80211_HE_MAX_CAPABILITY_LEN),
	[NL80211_ATTR_FTM_RESPONDER] = { .type = NLA_NESTED },
	[NL80211_ATTR_TIMEOUT] = NLA_POLICY_MIN(NLA_U32, 1),
	[NL80211_ATTR_PEER_MEASUREMENTS] = { .type = NLA_NESTED },
	[NL80211_ATTR_AIRTIME_WEIGHT] = NLA_POLICY_MIN(NLA_U16, 1),
	[NL80211_ATTR_SAE_PASSWORD] = { .type = NLA_BINARY,
					.len = SAE_PASSWORD_MAX_LEN },
	[NL80211_ATTR_TWT_RESPONDER] = { .type = NLA_FLAG },
	[NL80211_ATTR_HE_OBSS_PD] = { .type = NLA_NESTED },
	/* from here on: checked strictly by every command */
	[NL80211_ATTR_VLAN_ID] = NLA_POLICY_RANGE(NLA_U16, 1, 4094),
	[NL80211_ATTR_HE_BSS_COLOR] = { .type = NLA_NESTED },
	[NL80211_ATTR_TID_CONFIG] = { .type = NLA_NESTED },
	[NL80211_ATTR_CONTROL_PORT_NO_PREAUTH] = { .type = NLA_FLAG },
	[NL80211_ATTR_PMK_LIFETIME] = NLA_POLICY_MIN(NLA_U32, 1),
	[NL80211_ATTR_PMK_REAUTH_THRESHOLD] = NLA_POLICY_RANGE(NLA_U8, 1, 100),
	[NL80211_ATTR_RECEIVE_MULTICAST] = { .type = NLA_FLAG },
	[NL80211_ATTR_WIPHY_FREQ_OFFSET] = NLA_POLICY_RANGE(NLA_U32, 0, 999),
	[NL80211_ATTR_SCAN_FREQ_KHZ] = { .type = NLA_NESTED },
	[NL80211_ATTR_HE_6GHZ_CAPABILITY] =
		NLA_POLICY_EXACT_LEN(sizeof(struct ieee80211_he_6ghz_capa)),
	[NL80211_ATTR_FILS_DISCOVERY] = { .type = NLA_NESTED },
	[NL80211_ATTR_UNSOL_BCAST_PROBE_RESP] = { .type = NLA_NESTED },
	[NL80211_ATTR_S1G_CAPABILITY] =
		NLA_POLICY_EXACT_LEN(IEEE80211_S1G_CAPABILITY_LEN),
	[NL80211_ATTR_S1G_CAPABILITY_MASK] =
		NLA_POLICY_EXACT_LEN(IEEE80211_S1G_CAPABILITY_LEN),
	[NL80211_ATTR_SAE_PWE] = NLA_POLICY_RANGE(NLA_U8, NL80211_SAE_PWE_HUNT_AND_PECK,
						  NL80211_SAE_PWE_BOTH),
	[NL80211_ATTR_RECONNECT_REQUESTED] = { .type = NLA_REJECT },
	[NL80211_ATTR_SAR_SPEC] = { .type = NLA_NESTED },
	[NL80211_ATTR_DISABLE_HE] = { .type = NLA_FLAG },
	[NL80211_ATTR_OBSS_COLOR_BITMAP] = { .type = NLA_U64 },
	[NL80211_ATTR_COLOR_CHANGE_COUNT] = { .type = NLA_U8 },
	[NL80211_ATTR_COLOR_CHANGE_COLOR] = { .type = NLA_U8 },
	[NL80211_ATTR_COLOR_CHANGE_ELEMS] = { .type = NLA_NESTED },
	[NL80211_ATTR_MBSSID_CONFIG] = { .type = NLA_NESTED },
	[NL80211_ATTR_MBSSID_ELEMS] = { .type = NLA_NESTED },
	[NL80211_ATTR_RADAR_BACKGROUND] = { .type = NLA_FLAG },
	[NL80211_ATTR_AP_SETTINGS_FLAGS] = { .type = NLA_U32 },
	[NL80211_ATTR_EHT_CAPABILITY] =
		NLA_POLICY_RANGE(NLA_BINARY, NL80211_EHT_MIN_CAPABILITY_LEN,
				 NL80211_EHT_MAX_CAPABILITY_LEN),
	[NL80211_ATTR_DISABLE_EHT] = { .type = NLA_FLAG },
	[NL80211_ATTR_MLO_LINKS] = { .type = NLA_NESTED },
	[NL80211_ATTR_MLO_LINK_ID] =
		NLA_POLICY_RANGE(NLA_U8, 0, IEEE80211_MLD_MAX_NUM_LINKS - 1),
	[NL80211_ATTR_MLD_ADDR] = NLA_POLICY_EXACT_LEN(ETH_ALEN),
	[NL80211_ATTR_MLO_SUPPORT] = { .type = NLA_FLAG },
	[NL80211_ATTR_MAX_NUM_AKM_SUITES] = { .type = NLA_REJECT },
	[NL80211_ATTR_EML_CAPABILITY] = { .type = NLA_U16 },
	[NL80211_ATTR_MLD_CAPA_AND_OPS] = { .type = NLA_U16 },
	[NL80211_ATTR_TX_HW_TIMESTAMP] = { .type = NLA_U64 },
	[NL80211_ATTR_RX_HW_TIMESTAMP] = { .type = NLA_U64 },
	[NL80211_ATTR_TD_BITMAP] = NLA_POLICY_RANGE(NLA_BINARY, 1, 127),
	[NL80211_ATTR_PUNCT_BITMAP] = NLA_POLICY_FULL_RANGE(NLA_U32, &nl80211_punct_bitmap_range),
	[NL80211_ATTR_MAX_HW_TIMESTAMP_PEERS] = { .type = NLA_U16 },
	[NL80211_ATTR_HW_TIMESTAMP_ENABLED] = { .type = NLA_FLAG },
	[NL80211_ATTR_EMA_RNR_ELEMS] = { .type = NLA_NESTED },
	[NL80211_ATTR_MLO_LINK_DISABLED] = { .type = NLA_FLAG },
	[NL80211_ATTR_BSS_DUMP_INCLUDE_USE_DATA] = { .type = NLA_FLAG },
	[NL80211_ATTR_MLO_TTLM_DLINK] = NLA_POLICY_EXACT_LEN(sizeof(u16) * 8),
	[NL80211_ATTR_MLO_TTLM_ULINK] = NLA_POLICY_EXACT_LEN(sizeof(u16) * 8),
	[NL80211_ATTR_ASSOC_SPP_AMSDU] = { .type = NLA_FLAG },
	[NL80211_ATTR_VIF_RADIO_MASK] = { .type = NLA_U32 },
	[NL80211_ATTR_SUPPORTED_SELECTORS] = NLA_POLICY_RANGE(NLA_BINARY, 1, 255),
	[NL80211_ATTR_MLO_RECONF_REM_LINKS] = { .type = NLA_U16 },
	[NL80211_ATTR_EPCS] = { .type = NLA_FLAG },
	[NL80211_ATTR_EXT_MLD_CAPA_AND_OPS] = { .type = NLA_U16 },
	[NL80211_ATTR_WIPHY_RADIO_INDEX] = { .type = NLA_U8 },
	[NL80211_ATTR_ASSOC_ENCRYPTED] = { .type = NLA_FLAG },
};

/* ===========================================================================
 * The family
 * ======================================================================== */

static const struct genl_multicast_group nl80211_mcgrps[] = {
	[NL80211_MCGRP_CONFIG] = { .name = NL80211_MULTICAST_GROUP_CONFIG },
	[NL80211_MCGRP_SCAN] = { .name = NL80211_MULTICAST_GROUP_SCAN },
	[NL80211_MCGRP_REGULATORY] = { .name = NL80211_MULTICAST_GROUP_REG },
	[NL80211_MCGRP_MLME] = { .name = NL80211_MULTICAST_GROUP_MLME },
	[NL80211_MCGRP_VENDOR] = { .name = NL80211_MULTICAST_GROUP_VENDOR },
	[NL80211_MCGRP_NAN] = { .name = NL80211_MULTICAST_GROUP_NAN },
	[NL80211_MCGRP_TESTMODE] = { .name = NL80211_MULTICAST_GROUP_TESTMODE },
};

/* ===========================================================================
 * Finding the wiphy / interface a request names (rtnl held)
 * ======================================================================== */

struct wireless_dev *__cfg80211_wdev_from_attrs(struct cfg80211_registered_device *rdev,
						struct nlattr **attrs)
{
	struct cfg80211_registered_device *tmp;
	struct wireless_dev *result = NULL;
	bool have_ifidx = attrs[NL80211_ATTR_IFINDEX];
	bool have_wdev_id = attrs[NL80211_ATTR_WDEV];
	u64 wdev_id = 0;
	int wiphy_idx = -1;
	int ifidx = -1;

	ASSERT_RTNL();
	if (!have_ifidx && !have_wdev_id)
		return ERR_PTR(-EINVAL);
	if (have_ifidx)
		ifidx = (int)nla_get_u32(attrs[NL80211_ATTR_IFINDEX]);
	if (have_wdev_id) {
		wdev_id = nla_get_u64(attrs[NL80211_ATTR_WDEV]);
		wiphy_idx = (int)(wdev_id >> 32);
	}
	if (rdev) {
		struct wireless_dev *wdev;

		list_for_each_entry(wdev, &rdev->wiphy.wdev_list, list) {
			if (have_ifidx && wdev->netdev &&
			    wdev->netdev->ifindex == ifidx) {
				result = wdev;
				break;
			}
			if (have_wdev_id && wdev->identifier == (u32)wdev_id) {
				result = wdev;
				break;
			}
		}
		return result ?: ERR_PTR(-ENODEV);
	}
	list_for_each_entry(tmp, &cfg80211_rdev_list, list) {
		struct wireless_dev *wdev;

		if (have_wdev_id && tmp->wiphy_idx != wiphy_idx)
			continue;
		list_for_each_entry(wdev, &tmp->wiphy.wdev_list, list) {
			if (have_ifidx && wdev->netdev &&
			    wdev->netdev->ifindex == ifidx) {
				result = wdev;
				break;
			}
			if (have_wdev_id && wdev->identifier == (u32)wdev_id) {
				result = wdev;
				break;
			}
		}
		if (result)
			break;
	}
	if (result)
		return result;
	return ERR_PTR(-ENODEV);
}

struct cfg80211_registered_device *__cfg80211_rdev_from_attrs(struct nlattr **attrs)
{
	struct cfg80211_registered_device *rdev = NULL, *tmp;
	net_device_t *netdev;

	ASSERT_RTNL();
	if (!attrs[NL80211_ATTR_WIPHY] && !attrs[NL80211_ATTR_IFINDEX] &&
	    !attrs[NL80211_ATTR_WDEV])
		return ERR_PTR(-EINVAL);
	if (attrs[NL80211_ATTR_WIPHY])
		rdev = cfg80211_rdev_by_wiphy_idx(
			(int)nla_get_u32(attrs[NL80211_ATTR_WIPHY]));
	if (attrs[NL80211_ATTR_WDEV]) {
		u64 wdev_id = nla_get_u64(attrs[NL80211_ATTR_WDEV]);
		struct wireless_dev *wdev;
		bool found = false;

		tmp = cfg80211_rdev_by_wiphy_idx((int)(wdev_id >> 32));
		if (tmp) {
			list_for_each_entry(wdev, &tmp->wiphy.wdev_list, list) {
				if (wdev->identifier != (u32)wdev_id)
					continue;
				found = true;
				break;
			}
			if (!found)
				tmp = NULL;
			if (rdev && tmp != rdev)
				return ERR_PTR(-EINVAL);
			rdev = tmp;
		}
	}
	if (attrs[NL80211_ATTR_IFINDEX]) {
		int ifindex = (int)nla_get_u32(attrs[NL80211_ATTR_IFINDEX]);

		netdev = dev_get_by_index(ifindex);
		if (netdev) {
			if (netdev->ieee80211_ptr)
				tmp = wiphy_to_rdev(netdev->ieee80211_ptr->wiphy);
			else
				tmp = NULL;
			dev_put(netdev);
			/* not wireless device -- return error */
			if (!tmp)
				return ERR_PTR(-EINVAL);
			/* mismatch -- return error */
			if (rdev && tmp != rdev)
				return ERR_PTR(-EINVAL);
			rdev = tmp;
		}
	}
	if (!rdev)
		return ERR_PTR(-ENODEV);
	return rdev;
}

/* ===========================================================================
 * Locking of the commands
 * ======================================================================== */

static int nl80211_pre_doit(const struct genl_split_ops *ops, sk_buff_t *skb,
			    struct genl_info *info)
{
	struct cfg80211_registered_device *rdev = NULL;
	struct wireless_dev *wdev = NULL;
	struct net_device *dev = NULL;
	u8 flags = ops->internal_flags;
	int err;

	(void)skb;
	info->user_ptr[0] = NULL;
	info->user_ptr[1] = NULL;
	rtnl_lock();
	if (flags & NL80211_FLAG_NEED_WIPHY) {
		rdev = __cfg80211_rdev_from_attrs(info->attrs);
		if (IS_ERR(rdev)) {
			err = (int)PTR_ERR(rdev);
			goto out_unlock;
		}
		info->user_ptr[0] = rdev;
	} else if (flags & (NL80211_FLAG_NEED_NETDEV | NL80211_FLAG_NEED_WDEV)) {
		wdev = __cfg80211_wdev_from_attrs(NULL, info->attrs);
		if (IS_ERR(wdev)) {
			err = (int)PTR_ERR(wdev);
			goto out_unlock;
		}
		dev = wdev->netdev;
		if (dev)
			dev_hold(dev);
		rdev = wiphy_to_rdev(wdev->wiphy);
		if (flags & NL80211_FLAG_NEED_NETDEV) {
			if (!dev) {
				err = -EINVAL;
				goto out_unlock;
			}
			info->user_ptr[1] = dev;
		} else {
			info->user_ptr[1] = wdev;
		}
		if (flags & NL80211_FLAG_CHECK_NETDEV_UP && !wdev_running(wdev)) {
			err = -ENETDOWN;
			goto out_unlock;
		}
		info->user_ptr[0] = rdev;
	}
	if (flags & NL80211_FLAG_MLO_VALID_LINK_ID && wdev) {
		/* a link id is needed exactly for multi-link interfaces */
		if (!wdev->valid_links && info->attrs[NL80211_ATTR_MLO_LINK_ID]) {
			err = -EINVAL;
			goto out_unlock;
		}
		if (wdev->valid_links) {
			unsigned int link_id;

			if (!info->attrs[NL80211_ATTR_MLO_LINK_ID]) {
				err = -EINVAL;
				goto out_unlock;
			}
			link_id = nla_get_u8(info->attrs[NL80211_ATTR_MLO_LINK_ID]);
			if (!(wdev->valid_links & BIT(link_id))) {
				err = -ENOLINK;
				goto out_unlock;
			}
		}
	}
	if (rdev && !(flags & NL80211_FLAG_NO_WIPHY_MTX))
		wiphy_lock(&rdev->wiphy);
	if (!(flags & NL80211_FLAG_NEED_RTNL))
		rtnl_unlock();
	return 0;
out_unlock:
	info->user_ptr[0] = NULL;
	info->user_ptr[1] = NULL;
	rtnl_unlock();
	if (dev)
		dev_put(dev);
	return err;
}

static void nl80211_post_doit(const struct genl_split_ops *ops, sk_buff_t *skb,
			      struct genl_info *info)
{
	u8 flags = ops->internal_flags;

	if (info->user_ptr[1]) {
		if (flags & NL80211_FLAG_NEED_WDEV) {
			struct wireless_dev *wdev = info->user_ptr[1];

			if (wdev->netdev)
				dev_put(wdev->netdev);
		} else {
			dev_put(info->user_ptr[1]);
		}
	}
	if (info->user_ptr[0] && !(flags & NL80211_FLAG_NO_WIPHY_MTX)) {
		struct cfg80211_registered_device *rdev = info->user_ptr[0];

		wiphy_unlock(&rdev->wiphy);
	}
	if (flags & NL80211_FLAG_NEED_RTNL)
		rtnl_unlock();
	/* a request carrying key material is wiped before it is freed */
	if (flags & NL80211_FLAG_CLEAR_SKB) {
		struct nlmsghdr *nlh = nlmsg_hdr(skb);

		memzero_explicit(nlmsg_data(nlh), (size_t)nlmsg_len(nlh));
	}
}

int nl80211_prepare_wdev_dump(struct netlink_callback *cb,
			      struct cfg80211_registered_device **rdev,
			      struct wireless_dev **wdev)
{
	int err;

	rtnl_lock();
	if (!cb->args[0]) {
		struct nlattr **attrbuf = genl_info_dump(cb)->attrs;

		if (!attrbuf) {
			rtnl_unlock();
			return -EINVAL;
		}
		*wdev = __cfg80211_wdev_from_attrs(NULL, attrbuf);
		if (IS_ERR(*wdev)) {
			rtnl_unlock();
			return (int)PTR_ERR(*wdev);
		}
		*rdev = wiphy_to_rdev((*wdev)->wiphy);
		/* 0 is "not set yet": the index plus one */
		cb->args[0] = (*rdev)->wiphy_idx + 1;
		cb->args[1] = (long)(*wdev)->identifier;
	} else {
		struct wiphy *wiphy;
		struct wireless_dev *tmp;

		wiphy = wiphy_idx_to_wiphy((int)cb->args[0] - 1);
		if (!wiphy) {
			rtnl_unlock();
			return -ENODEV;
		}
		*rdev = wiphy_to_rdev(wiphy);
		*wdev = NULL;
		list_for_each_entry(tmp, &(*rdev)->wiphy.wdev_list, list) {
			if (tmp->identifier == (u32)cb->args[1]) {
				*wdev = tmp;
				break;
			}
		}
		if (!*wdev) {
			rtnl_unlock();
			return -ENODEV;
		}
	}
	wiphy_lock(&(*rdev)->wiphy);
	rtnl_unlock();
	err = 0;
	return err;
}

/* ===========================================================================
 * Message helpers
 * ======================================================================== */

void *nl80211hdr_put(sk_buff_t *skb, u32 portid, u32 seq, int flags, u8 cmd)
{
	return genlmsg_put(skb, portid, seq, &nl80211_fam, flags, cmd);
}

int nl80211_put_iftypes(sk_buff_t *msg, u32 attr, u16 ifmodes)
{
	struct nlattr *nl_modes = nla_nest_start_noflag(msg, (int)attr);
	int i;

	if (!nl_modes)
		return -ENOBUFS;
	i = 0;
	while (ifmodes) {
		if ((ifmodes & 1) && nla_put_flag(msg, i))
			return -ENOBUFS;
		ifmodes >>= 1;
		i++;
	}
	nla_nest_end(msg, nl_modes);
	return 0;
}

int nl80211_send_chandef(sk_buff_t *msg, const struct cfg80211_chan_def *chandef)
{
	if (WARN_ON(!cfg80211_chandef_valid(chandef)))
		return -EINVAL;
	if (nla_put_u32(msg, NL80211_ATTR_WIPHY_FREQ, chandef->chan->center_freq))
		return -ENOBUFS;
	if (nla_put_u32(msg, NL80211_ATTR_WIPHY_FREQ_OFFSET,
			chandef->chan->freq_offset))
		return -ENOBUFS;
	switch (chandef->width) {
	case NL80211_CHAN_WIDTH_20_NOHT:
	case NL80211_CHAN_WIDTH_20:
	case NL80211_CHAN_WIDTH_40:
		if (nla_put_u32(msg, NL80211_ATTR_WIPHY_CHANNEL_TYPE,
				cfg80211_get_chandef_type(chandef)))
			return -ENOBUFS;
		break;
	default:
		break;
	}
	if (nla_put_u32(msg, NL80211_ATTR_CHANNEL_WIDTH, chandef->width))
		return -ENOBUFS;
	if (nla_put_u32(msg, NL80211_ATTR_CENTER_FREQ1, chandef->center_freq1))
		return -ENOBUFS;
	if (chandef->center_freq2 &&
	    nla_put_u32(msg, NL80211_ATTR_CENTER_FREQ2, chandef->center_freq2))
		return -ENOBUFS;
	if (chandef->punctured &&
	    nla_put_u32(msg, NL80211_ATTR_PUNCT_BITMAP, chandef->punctured))
		return -ENOBUFS;
	return 0;
}

static int nl80211_msg_put_channel(sk_buff_t *msg, struct wiphy *wiphy,
				   struct ieee80211_channel *chan, bool large)
{
	/* channel flags the device can never set: only reported in the
	 * large (split) form, as the interface has always done */
	if (nla_put_u32(msg, NL80211_FREQUENCY_ATTR_FREQ, chan->center_freq))
		goto nla_put_failure;
	if (nla_put_u32(msg, NL80211_FREQUENCY_ATTR_OFFSET, chan->freq_offset))
		goto nla_put_failure;
	if ((chan->flags & IEEE80211_CHAN_DISABLED) &&
	    nla_put_flag(msg, NL80211_FREQUENCY_ATTR_DISABLED))
		goto nla_put_failure;
	if (chan->flags & IEEE80211_CHAN_NO_IR) {
		if (nla_put_flag(msg, NL80211_FREQUENCY_ATTR_NO_IR))
			goto nla_put_failure;
		if (nla_put_flag(msg, __NL80211_FREQUENCY_ATTR_NO_IBSS))
			goto nla_put_failure;
	}
	if (chan->flags & IEEE80211_CHAN_RADAR) {
		if (nla_put_flag(msg, NL80211_FREQUENCY_ATTR_RADAR))
			goto nla_put_failure;
		if (large) {
			u32 time = jiffies_to_msecs(jiffies - chan->dfs_state_entered);

			if (nla_put_u32(msg, NL80211_FREQUENCY_ATTR_DFS_STATE,
					chan->dfs_state))
				goto nla_put_failure;
			if (nla_put_u32(msg, NL80211_FREQUENCY_ATTR_DFS_TIME, time))
				goto nla_put_failure;
			if (nla_put_u32(msg, NL80211_FREQUENCY_ATTR_DFS_CAC_TIME,
					chan->dfs_cac_ms))
				goto nla_put_failure;
		}
	}
	if (large) {
		static const struct {
			u32 chan_flag;
			int attr;
		} map[] = {
			{ IEEE80211_CHAN_NO_HT40MINUS, NL80211_FREQUENCY_ATTR_NO_HT40_MINUS },
			{ IEEE80211_CHAN_NO_HT40PLUS, NL80211_FREQUENCY_ATTR_NO_HT40_PLUS },
			{ IEEE80211_CHAN_NO_80MHZ, NL80211_FREQUENCY_ATTR_NO_80MHZ },
			{ IEEE80211_CHAN_NO_160MHZ, NL80211_FREQUENCY_ATTR_NO_160MHZ },
			{ IEEE80211_CHAN_INDOOR_ONLY, NL80211_FREQUENCY_ATTR_INDOOR_ONLY },
			{ IEEE80211_CHAN_IR_CONCURRENT, NL80211_FREQUENCY_ATTR_IR_CONCURRENT },
			{ IEEE80211_CHAN_NO_20MHZ, NL80211_FREQUENCY_ATTR_NO_20MHZ },
			{ IEEE80211_CHAN_NO_10MHZ, NL80211_FREQUENCY_ATTR_NO_10MHZ },
			{ IEEE80211_CHAN_NO_HE, NL80211_FREQUENCY_ATTR_NO_HE },
			{ IEEE80211_CHAN_NO_320MHZ, NL80211_FREQUENCY_ATTR_NO_320MHZ },
			{ IEEE80211_CHAN_NO_EHT, NL80211_FREQUENCY_ATTR_NO_EHT },
			{ IEEE80211_CHAN_DFS_CONCURRENT, NL80211_FREQUENCY_ATTR_DFS_CONCURRENT },
			{ IEEE80211_CHAN_NO_6GHZ_VLP_CLIENT, NL80211_FREQUENCY_ATTR_NO_6GHZ_VLP_CLIENT },
			{ IEEE80211_CHAN_NO_6GHZ_AFC_CLIENT, NL80211_FREQUENCY_ATTR_NO_6GHZ_AFC_CLIENT },
			{ IEEE80211_CHAN_CAN_MONITOR, NL80211_FREQUENCY_ATTR_CAN_MONITOR },
			{ IEEE80211_CHAN_ALLOW_6GHZ_VLP_AP, NL80211_FREQUENCY_ATTR_ALLOW_6GHZ_VLP_AP },
			{ IEEE80211_CHAN_ALLOW_20MHZ_ACTIVITY, NL80211_FREQUENCY_ATTR_ALLOW_20MHZ_ACTIVITY },
			{ IEEE80211_CHAN_NO_UHR, NL80211_FREQUENCY_ATTR_NO_UHR },
		};

		for (size_t i = 0; i < ARRAY_SIZE(map); i++)
			if ((chan->flags & map[i].chan_flag) &&
			    nla_put_flag(msg, map[i].attr))
				goto nla_put_failure;
		if ((chan->flags & IEEE80211_CHAN_PSD) &&
		    nla_put_s8(msg, NL80211_FREQUENCY_ATTR_PSD, chan->psd))
			goto nla_put_failure;
	}
	if (nla_put_u32(msg, NL80211_FREQUENCY_ATTR_MAX_TX_POWER,
			(u32)DBM_TO_MBM(chan->max_power)))
		goto nla_put_failure;
	(void)wiphy;
	return 0;
nla_put_failure:
	return -ENOBUFS;
}

static int nl80211_send_iftype_data(sk_buff_t *msg,
				    const struct ieee80211_supported_band *sband,
				    const struct ieee80211_sband_iftype_data *iftdata)
{
	const struct ieee80211_sta_he_cap *he_cap = &iftdata->he_cap;
	const struct ieee80211_sta_eht_cap *eht_cap = &iftdata->eht_cap;

	if (nl80211_put_iftypes(msg, NL80211_BAND_IFTYPE_ATTR_IFTYPES,
				iftdata->types_mask))
		return -ENOBUFS;
	if (he_cap->has_he) {
		if (nla_put(msg, NL80211_BAND_IFTYPE_ATTR_HE_CAP_MAC,
			    sizeof(he_cap->he_cap_elem.mac_cap_info),
			    he_cap->he_cap_elem.mac_cap_info) ||
		    nla_put(msg, NL80211_BAND_IFTYPE_ATTR_HE_CAP_PHY,
			    sizeof(he_cap->he_cap_elem.phy_cap_info),
			    he_cap->he_cap_elem.phy_cap_info) ||
		    nla_put(msg, NL80211_BAND_IFTYPE_ATTR_HE_CAP_MCS_SET,
			    sizeof(he_cap->he_mcs_nss_supp),
			    &he_cap->he_mcs_nss_supp) ||
		    nla_put(msg, NL80211_BAND_IFTYPE_ATTR_HE_CAP_PPE,
			    sizeof(he_cap->ppe_thres), he_cap->ppe_thres))
			return -ENOBUFS;
	}
	if (eht_cap->has_eht && he_cap->has_he) {
		u8 mcs_nss_size, ppe_thresh_size;
		u16 ppe_thres_hdr;
		bool is_ap = iftdata->types_mask & BIT(NL80211_IFTYPE_AP) ||
			     iftdata->types_mask & BIT(NL80211_IFTYPE_P2P_GO);

		mcs_nss_size = ieee80211_eht_mcs_nss_size(&he_cap->he_cap_elem,
							  &eht_cap->eht_cap_elem,
							  is_ap);
		ppe_thres_hdr = get_unaligned_le16(&eht_cap->eht_ppe_thres[0]);
		ppe_thresh_size = ieee80211_eht_ppe_size(ppe_thres_hdr,
							 eht_cap->eht_cap_elem.phy_cap_info);
		if (nla_put(msg, NL80211_BAND_IFTYPE_ATTR_EHT_CAP_MAC,
			    sizeof(eht_cap->eht_cap_elem.mac_cap_info),
			    eht_cap->eht_cap_elem.mac_cap_info) ||
		    nla_put(msg, NL80211_BAND_IFTYPE_ATTR_EHT_CAP_PHY,
			    sizeof(eht_cap->eht_cap_elem.phy_cap_info),
			    eht_cap->eht_cap_elem.phy_cap_info) ||
		    nla_put(msg, NL80211_BAND_IFTYPE_ATTR_EHT_CAP_MCS_SET,
			    mcs_nss_size, &eht_cap->eht_mcs_nss_supp) ||
		    nla_put(msg, NL80211_BAND_IFTYPE_ATTR_EHT_CAP_PPE,
			    ppe_thresh_size, eht_cap->eht_ppe_thres))
			return -ENOBUFS;
	}
	if (sband->band == NL80211_BAND_6GHZ &&
	    nla_put(msg, NL80211_BAND_IFTYPE_ATTR_HE_6GHZ_CAPA,
		    sizeof(iftdata->he_6ghz_capa), &iftdata->he_6ghz_capa))
		return -ENOBUFS;
	if (iftdata->vendor_elems.data && iftdata->vendor_elems.len &&
	    nla_put(msg, NL80211_BAND_IFTYPE_ATTR_VENDOR_ELEMS,
		    iftdata->vendor_elems.len, iftdata->vendor_elems.data))
		return -ENOBUFS;
	return 0;
}

static int nl80211_send_band_rateinfo(sk_buff_t *msg,
				      struct ieee80211_supported_band *sband,
				      bool large)
{
	struct nlattr *nl_rates, *nl_rate;
	struct ieee80211_rate *rate;
	int i;

	/* add HT info */
	if (sband->ht_cap.ht_supported &&
	    (nla_put(msg, NL80211_BAND_ATTR_HT_MCS_SET,
		     sizeof(sband->ht_cap.mcs), &sband->ht_cap.mcs) ||
	     nla_put_u16(msg, NL80211_BAND_ATTR_HT_CAPA, sband->ht_cap.cap) ||
	     nla_put_u8(msg, NL80211_BAND_ATTR_HT_AMPDU_FACTOR,
			sband->ht_cap.ampdu_factor) ||
	     nla_put_u8(msg, NL80211_BAND_ATTR_HT_AMPDU_DENSITY,
			sband->ht_cap.ampdu_density)))
		return -ENOBUFS;
	/* add VHT info */
	if (sband->vht_cap.vht_supported &&
	    (nla_put(msg, NL80211_BAND_ATTR_VHT_MCS_SET,
		     sizeof(sband->vht_cap.vht_mcs), &sband->vht_cap.vht_mcs) ||
	     nla_put_u32(msg, NL80211_BAND_ATTR_VHT_CAPA, sband->vht_cap.cap)))
		return -ENOBUFS;
	if (large && sband->n_iftype_data) {
		struct nlattr *nl_iftype_data =
			nla_nest_start_noflag(msg, NL80211_BAND_ATTR_IFTYPE_DATA);
		const struct ieee80211_sband_iftype_data *iftd;
		int err;

		if (!nl_iftype_data)
			return -ENOBUFS;
		for (i = 0; i < sband->n_iftype_data; i++) {
			struct nlattr *iftdata;

			iftd = &sband->iftype_data[i];
			iftdata = nla_nest_start_noflag(msg, i + 1);
			if (!iftdata)
				return -ENOBUFS;
			err = nl80211_send_iftype_data(msg, sband, iftd);
			if (err)
				return err;
			nla_nest_end(msg, iftdata);
		}
		nla_nest_end(msg, nl_iftype_data);
	}
	/* add bitrates */
	nl_rates = nla_nest_start_noflag(msg, NL80211_BAND_ATTR_RATES);
	if (!nl_rates)
		return -ENOBUFS;
	for (i = 0; i < sband->n_bitrates; i++) {
		nl_rate = nla_nest_start_noflag(msg, i);
		if (!nl_rate)
			return -ENOBUFS;
		rate = &sband->bitrates[i];
		if (nla_put_u32(msg, NL80211_BITRATE_ATTR_RATE, rate->bitrate))
			return -ENOBUFS;
		if ((rate->flags & IEEE80211_RATE_SHORT_PREAMBLE) &&
		    nla_put_flag(msg, NL80211_BITRATE_ATTR_2GHZ_SHORTPREAMBLE))
			return -ENOBUFS;
		nla_nest_end(msg, nl_rate);
	}
	nla_nest_end(msg, nl_rates);
	return 0;
}

static int nl80211_send_mgmt_stypes(sk_buff_t *msg,
				    const struct ieee80211_txrx_stypes *mgmt_stypes)
{
	struct nlattr *nl_ftypes, *nl_ifs;
	u16 stypes;
	int ift;

	if (!mgmt_stypes)
		return 0;
	nl_ifs = nla_nest_start_noflag(msg, NL80211_ATTR_TX_FRAME_TYPES);
	if (!nl_ifs)
		return -ENOBUFS;
	for (ift = 0; ift < NUM_NL80211_IFTYPES; ift++) {
		nl_ftypes = nla_nest_start_noflag(msg, ift);
		if (!nl_ftypes)
			return -ENOBUFS;
		stypes = mgmt_stypes[ift].tx;
		for (u16 i = 0; stypes; i++, stypes >>= 1)
			if ((stypes & 1) &&
			    nla_put_u16(msg, NL80211_ATTR_FRAME_TYPE,
					(i << 4) | IEEE80211_FTYPE_MGMT))
				return -ENOBUFS;
		nla_nest_end(msg, nl_ftypes);
	}
	nla_nest_end(msg, nl_ifs);
	nl_ifs = nla_nest_start_noflag(msg, NL80211_ATTR_RX_FRAME_TYPES);
	if (!nl_ifs)
		return -ENOBUFS;
	for (ift = 0; ift < NUM_NL80211_IFTYPES; ift++) {
		nl_ftypes = nla_nest_start_noflag(msg, ift);
		if (!nl_ftypes)
			return -ENOBUFS;
		stypes = mgmt_stypes[ift].rx;
		for (u16 i = 0; stypes; i++, stypes >>= 1)
			if ((stypes & 1) &&
			    nla_put_u16(msg, NL80211_ATTR_FRAME_TYPE,
					(i << 4) | IEEE80211_FTYPE_MGMT))
				return -ENOBUFS;
		nla_nest_end(msg, nl_ftypes);
	}
	nla_nest_end(msg, nl_ifs);
	return 0;
}

static int nl80211_put_ifcombs(sk_buff_t *msg,
			       const struct ieee80211_iface_combination *combs,
			       int n, u32 attr)
{
	struct nlattr *nl_combis;

	nl_combis = nla_nest_start_noflag(msg, (int)attr);
	if (!nl_combis)
		return -ENOBUFS;
	for (int i = 0; i < n; i++) {
		const struct ieee80211_iface_combination *c = &combs[i];
		struct nlattr *nl_combi, *nl_limits;

		nl_combi = nla_nest_start_noflag(msg, i + 1);
		if (!nl_combi)
			return -ENOBUFS;
		nl_limits = nla_nest_start_noflag(msg, NL80211_IFACE_COMB_LIMITS);
		if (!nl_limits)
			return -ENOBUFS;
		for (int j = 0; j < c->n_limits; j++) {
			struct nlattr *nl_limit = nla_nest_start_noflag(msg, j + 1);

			if (!nl_limit)
				return -ENOBUFS;
			if (nla_put_u32(msg, NL80211_IFACE_LIMIT_MAX,
					c->limits[j].max))
				return -ENOBUFS;
			if (nl80211_put_iftypes(msg, NL80211_IFACE_LIMIT_TYPES,
						c->limits[j].types))
				return -ENOBUFS;
			nla_nest_end(msg, nl_limit);
		}
		nla_nest_end(msg, nl_limits);
		if (c->beacon_int_infra_match &&
		    nla_put_flag(msg, NL80211_IFACE_COMB_STA_AP_BI_MATCH))
			return -ENOBUFS;
		if (nla_put_u32(msg, NL80211_IFACE_COMB_NUM_CHANNELS,
				c->num_different_channels) ||
		    nla_put_u32(msg, NL80211_IFACE_COMB_MAXNUM, c->max_interfaces))
			return -ENOBUFS;
		if (nla_put_u32(msg, NL80211_IFACE_COMB_RADAR_DETECT_WIDTHS,
				c->radar_detect_widths) ||
		    nla_put_u32(msg, NL80211_IFACE_COMB_RADAR_DETECT_REGIONS,
				c->radar_detect_regions))
			return -ENOBUFS;
		if (c->beacon_int_min_gcd &&
		    nla_put_u32(msg, NL80211_IFACE_COMB_BI_MIN_GCD,
				c->beacon_int_min_gcd))
			return -ENOBUFS;
		nla_nest_end(msg, nl_combi);
	}
	nla_nest_end(msg, nl_combis);
	return 0;
}

static int nl80211_add_commands_unsplit(struct cfg80211_registered_device *rdev,
					sk_buff_t *msg, bool split)
{
	int i = 0;

#define CMD(op, n)                                                     \
	do {                                                           \
		if (rdev->ops->op) {                                   \
			i++;                                           \
			if (nla_put_u32(msg, i, NL80211_CMD_##n))      \
				goto nla_put_failure;                  \
		}                                                      \
	} while (0)

	CMD(add_virtual_intf, NEW_INTERFACE);
	CMD(change_virtual_intf, SET_INTERFACE);
	CMD(add_key, NEW_KEY);
	CMD(start_ap, START_AP);
	CMD(add_station, NEW_STATION);
	CMD(add_mpath, NEW_MPATH);
	CMD(update_mesh_config, SET_MESH_CONFIG);
	CMD(change_bss, SET_BSS);
	CMD(auth, AUTHENTICATE);
	CMD(assoc, ASSOCIATE);
	CMD(deauth, DEAUTHENTICATE);
	CMD(disassoc, DISASSOCIATE);
	CMD(join_ibss, JOIN_IBSS);
	CMD(join_mesh, JOIN_MESH);
	CMD(set_pmksa, SET_PMKSA);
	CMD(del_pmksa, DEL_PMKSA);
	CMD(flush_pmksa, FLUSH_PMKSA);
	if (rdev->wiphy.flags & WIPHY_FLAG_HAS_REMAIN_ON_CHANNEL)
		CMD(remain_on_channel, REMAIN_ON_CHANNEL);
	CMD(set_bitrate_mask, SET_TX_BITRATE_MASK);
	CMD(mgmt_tx, FRAME);
	CMD(mgmt_tx_cancel_wait, FRAME_WAIT_CANCEL);
	CMD(set_fils_aad, SET_FILS_AAD);
	if (rdev->ops->set_monitor_channel || rdev->ops->start_ap ||
	    rdev->ops->join_mesh) {
		i++;
		if (nla_put_u32(msg, i, NL80211_CMD_SET_CHANNEL))
			goto nla_put_failure;
	}
	CMD(tdls_mgmt, TDLS_MGMT);
	CMD(tdls_oper, TDLS_OPER);
	if (rdev->wiphy.max_sched_scan_reqs)
		CMD(sched_scan_start, START_SCHED_SCAN);
	CMD(probe_peer, PROBE_CLIENT);
	CMD(set_noack_map, SET_NOACK_MAP);
	if (rdev->wiphy.flags & WIPHY_FLAG_REPORTS_OBSS) {
		i++;
		if (nla_put_u32(msg, i, NL80211_CMD_REGISTER_BEACONS))
			goto nla_put_failure;
	}
	CMD(start_p2p_device, START_P2P_DEVICE);
	CMD(set_mcast_rate, SET_MCAST_RATE);
	CMD(testmode_cmd, TESTMODE);
	if (split) {
		CMD(crit_proto_start, CRIT_PROTOCOL_START);
		CMD(crit_proto_stop, CRIT_PROTOCOL_STOP);
		if (rdev->wiphy.flags & WIPHY_FLAG_HAS_CHANNEL_SWITCH)
			CMD(channel_switch, CHANNEL_SWITCH);
		CMD(set_qos_map, SET_QOS_MAP);
		if (rdev->wiphy.features & NL80211_FEATURE_SUPPORTS_WMM_ADMISSION)
			CMD(add_tx_ts, ADD_TX_TS);
		CMD(set_multicast_to_unicast, SET_MULTICAST_TO_UNICAST);
		CMD(update_connect_params, UPDATE_CONNECT_PARAMS);
		CMD(update_ft_ies, UPDATE_FT_IES);
		if (rdev->wiphy.sar_capa)
			CMD(set_sar_specs, SET_SAR_SPECS);
		CMD(assoc_ml_reconf, ASSOC_MLO_RECONF);
	}
#undef CMD
	if (rdev->ops->connect || rdev->ops->auth) {
		i++;
		if (nla_put_u32(msg, i, NL80211_CMD_CONNECT))
			goto nla_put_failure;
	}
	if (rdev->ops->disconnect || rdev->ops->deauth) {
		i++;
		if (nla_put_u32(msg, i, NL80211_CMD_DISCONNECT))
			goto nla_put_failure;
	}
	return i;
nla_put_failure:
	return -ENOBUFS;
}

/* ===========================================================================
 * GET_WIPHY: the device description, split over several messages
 * ======================================================================== */

struct nl80211_dump_wiphy_state {
	s32 filter_wiphy;
	s32 start; /* the wiphy index to go on with */
	u16 split_start, band_start, chan_start, capa_start;
	u8 split;
	u8 parsed;
};
BUILD_BUG_ON(sizeof(struct nl80211_dump_wiphy_state) > 48);

#define WIPHY_SPLIT_GENERAL 0
#define WIPHY_SPLIT_IFTYPES 1
#define WIPHY_SPLIT_BANDS 2
#define WIPHY_SPLIT_CMDS 3
#define WIPHY_SPLIT_FEATURES 4
#define WIPHY_SPLIT_DONE 5

static int nl80211_put_general(struct cfg80211_registered_device *rdev,
			       sk_buff_t *msg, bool split)
{
	struct wiphy *wiphy = &rdev->wiphy;

	if (nla_put_u8(msg, NL80211_ATTR_WIPHY_RETRY_SHORT, wiphy->retry_short) ||
	    nla_put_u8(msg, NL80211_ATTR_WIPHY_RETRY_LONG, wiphy->retry_long) ||
	    nla_put_u32(msg, NL80211_ATTR_WIPHY_FRAG_THRESHOLD,
			wiphy->frag_threshold) ||
	    nla_put_u32(msg, NL80211_ATTR_WIPHY_RTS_THRESHOLD,
			wiphy->rts_threshold) ||
	    nla_put_u8(msg, NL80211_ATTR_WIPHY_COVERAGE_CLASS,
		       wiphy->coverage_class) ||
	    nla_put_u8(msg, NL80211_ATTR_MAX_NUM_SCAN_SSIDS,
		       wiphy->max_scan_ssids) ||
	    nla_put_u8(msg, NL80211_ATTR_MAX_NUM_SCHED_SCAN_SSIDS,
		       wiphy->max_sched_scan_ssids) ||
	    nla_put_u16(msg, NL80211_ATTR_MAX_SCAN_IE_LEN,
			wiphy->max_scan_ie_len) ||
	    nla_put_u16(msg, NL80211_ATTR_MAX_SCHED_SCAN_IE_LEN,
			wiphy->max_sched_scan_ie_len) ||
	    nla_put_u8(msg, NL80211_ATTR_MAX_MATCH_SETS, wiphy->max_match_sets))
		return -ENOBUFS;
	if ((wiphy->flags & WIPHY_FLAG_IBSS_RSN) &&
	    nla_put_flag(msg, NL80211_ATTR_SUPPORT_IBSS_RSN))
		return -ENOBUFS;
	if ((wiphy->flags & WIPHY_FLAG_MESH_AUTH) &&
	    nla_put_flag(msg, NL80211_ATTR_SUPPORT_MESH_AUTH))
		return -ENOBUFS;
	if ((wiphy->flags & WIPHY_FLAG_AP_UAPSD) &&
	    nla_put_flag(msg, NL80211_ATTR_SUPPORT_AP_UAPSD))
		return -ENOBUFS;
	if ((wiphy->flags & WIPHY_FLAG_SUPPORTS_FW_ROAM) &&
	    nla_put_flag(msg, NL80211_ATTR_ROAM_SUPPORT))
		return -ENOBUFS;
	if ((wiphy->flags & WIPHY_FLAG_SUPPORTS_TDLS) &&
	    nla_put_flag(msg, NL80211_ATTR_TDLS_SUPPORT))
		return -ENOBUFS;
	if ((wiphy->flags & WIPHY_FLAG_TDLS_EXTERNAL_SETUP) &&
	    nla_put_flag(msg, NL80211_ATTR_TDLS_EXTERNAL_SETUP))
		return -ENOBUFS;
	if (wiphy->n_cipher_suites &&
	    nla_put(msg, NL80211_ATTR_CIPHER_SUITES,
		    sizeof(u32) * wiphy->n_cipher_suites, wiphy->cipher_suites))
		return -ENOBUFS;
	if (nla_put_u8(msg, NL80211_ATTR_MAX_NUM_PMKIDS, wiphy->max_num_pmkids))
		return -ENOBUFS;
	if ((wiphy->flags & WIPHY_FLAG_CONTROL_PORT_PROTOCOL) &&
	    nla_put_flag(msg, NL80211_ATTR_CONTROL_PORT_ETHERTYPE))
		return -ENOBUFS;
	if (nla_put_u32(msg, NL80211_ATTR_WIPHY_ANTENNA_AVAIL_TX,
			wiphy->available_antennas_tx) ||
	    nla_put_u32(msg, NL80211_ATTR_WIPHY_ANTENNA_AVAIL_RX,
			wiphy->available_antennas_rx))
		return -ENOBUFS;
	if ((wiphy->flags & WIPHY_FLAG_AP_PROBE_RESP_OFFLOAD) &&
	    nla_put_u32(msg, NL80211_ATTR_PROBE_RESP_OFFLOAD,
			wiphy->probe_resp_offload))
		return -ENOBUFS;
	if ((wiphy->available_antennas_tx || wiphy->available_antennas_rx) &&
	    rdev->ops->get_antenna) {
		u32 tx_ant = 0, rx_ant = 0;

		if (!rdev->ops->get_antenna(wiphy, -1, &tx_ant, &rx_ant)) {
			if (nla_put_u32(msg, NL80211_ATTR_WIPHY_ANTENNA_TX, tx_ant) ||
			    nla_put_u32(msg, NL80211_ATTR_WIPHY_ANTENNA_RX, rx_ant))
				return -ENOBUFS;
		}
	}
	if (wiphy->max_sched_scan_reqs) {
		if (nla_put_u32(msg, NL80211_ATTR_MAX_NUM_SCHED_SCAN_PLANS,
				wiphy->max_sched_scan_plans) ||
		    nla_put_u32(msg, NL80211_ATTR_MAX_SCAN_PLAN_INTERVAL,
				wiphy->max_sched_scan_plan_interval) ||
		    nla_put_u32(msg, NL80211_ATTR_MAX_SCAN_PLAN_ITERATIONS,
				wiphy->max_sched_scan_plan_iterations))
			return -ENOBUFS;
	}
	if (nl80211_put_iftypes(msg, NL80211_ATTR_SUPPORTED_IFTYPES,
				wiphy->interface_modes))
		return -ENOBUFS;
	(void)split;
	return 0;
}

static int nl80211_put_features(struct cfg80211_registered_device *rdev,
				sk_buff_t *msg)
{
	struct wiphy *wiphy = &rdev->wiphy;

	if (nla_put_u32(msg, NL80211_ATTR_FEATURE_FLAGS, wiphy->features))
		return -ENOBUFS;
	if (nla_put(msg, NL80211_ATTR_EXT_FEATURES, sizeof(wiphy->ext_features),
		    wiphy->ext_features))
		return -ENOBUFS;
	if ((wiphy->flags & WIPHY_FLAG_OFFCHAN_TX) &&
	    nla_put_flag(msg, NL80211_ATTR_OFFCHANNEL_TX_OK))
		return -ENOBUFS;
	if ((wiphy->flags & WIPHY_FLAG_HAS_REMAIN_ON_CHANNEL) &&
	    nla_put_u32(msg, NL80211_ATTR_MAX_REMAIN_ON_CHANNEL_DURATION,
			wiphy->max_remain_on_channel_duration))
		return -ENOBUFS;
	if ((wiphy->flags & WIPHY_FLAG_HAVE_AP_SME) &&
	    nla_put_u32(msg, NL80211_ATTR_DEVICE_AP_SME, wiphy->ap_sme_capa))
		return -ENOBUFS;
	if (wiphy->ht_capa_mod_mask &&
	    nla_put(msg, NL80211_ATTR_HT_CAPABILITY_MASK,
		    sizeof(*wiphy->ht_capa_mod_mask), wiphy->ht_capa_mod_mask))
		return -ENOBUFS;
	if (wiphy->vht_capa_mod_mask &&
	    nla_put(msg, NL80211_ATTR_VHT_CAPABILITY_MASK,
		    sizeof(*wiphy->vht_capa_mod_mask), wiphy->vht_capa_mod_mask))
		return -ENOBUFS;
	if (wiphy->extended_capabilities &&
	    (nla_put(msg, NL80211_ATTR_EXT_CAPA,
		     wiphy->extended_capabilities_len,
		     wiphy->extended_capabilities) ||
	     nla_put(msg, NL80211_ATTR_EXT_CAPA_MASK,
		     wiphy->extended_capabilities_len,
		     wiphy->extended_capabilities_mask)))
		return -ENOBUFS;
	if (wiphy->num_iftype_ext_capab) {
		struct nlattr *nested = nla_nest_start_noflag(msg,
							      NL80211_ATTR_IFTYPE_EXT_CAPA);

		if (!nested)
			return -ENOBUFS;
		for (unsigned int i = 0; i < wiphy->num_iftype_ext_capab; i++) {
			const struct wiphy_iftype_ext_capab *c =
				&wiphy->iftype_ext_capab[i];
			struct nlattr *n = nla_nest_start_noflag(msg, (int)i);

			if (!n ||
			    nla_put_u32(msg, NL80211_ATTR_IFTYPE, c->iftype) ||
			    nla_put(msg, NL80211_ATTR_EXT_CAPA,
				    c->extended_capabilities_len,
				    c->extended_capabilities) ||
			    nla_put(msg, NL80211_ATTR_EXT_CAPA_MASK,
				    c->extended_capabilities_len,
				    c->extended_capabilities_mask))
				return -ENOBUFS;
			if (c->eml_capabilities &&
			    nla_put_u16(msg, NL80211_ATTR_EML_CAPABILITY,
					c->eml_capabilities))
				return -ENOBUFS;
			if (c->mld_capa_and_ops &&
			    nla_put_u16(msg, NL80211_ATTR_MLD_CAPA_AND_OPS,
					c->mld_capa_and_ops))
				return -ENOBUFS;
			nla_nest_end(msg, n);
		}
		nla_nest_end(msg, nested);
	}
	if (nla_put_u8(msg, NL80211_ATTR_MAX_CSA_COUNTERS,
		       wiphy->max_num_csa_counters))
		return -ENOBUFS;
	if ((wiphy->regulatory_flags & REGULATORY_WIPHY_SELF_MANAGED) &&
	    nla_put_flag(msg, NL80211_ATTR_WIPHY_SELF_MANAGED_REG))
		return -ENOBUFS;
	if (wiphy->max_ap_assoc_sta &&
	    nla_put_u32(msg, NL80211_ATTR_MAX_AP_ASSOC_STA,
			wiphy->max_ap_assoc_sta))
		return -ENOBUFS;
	if (wiphy->max_acl_mac_addrs &&
	    nla_put_u32(msg, NL80211_ATTR_MAC_ACL_MAX, wiphy->max_acl_mac_addrs))
		return -ENOBUFS;
	if (wiphy->bss_select_support) {
		struct nlattr *nested = nla_nest_start_noflag(msg,
							      NL80211_ATTR_BSS_SELECT);
		u32 bss_select_support = wiphy->bss_select_support;
		int i = 0;

		if (!nested)
			return -ENOBUFS;
		while (bss_select_support) {
			if ((bss_select_support & 1) && nla_put_flag(msg, i))
				return -ENOBUFS;
			i++;
			bss_select_support >>= 1;
		}
		nla_nest_end(msg, nested);
	}
	if (wiphy->akm_suites &&
	    nla_put(msg, NL80211_ATTR_AKM_SUITES,
		    sizeof(u32) * wiphy->n_akm_suites, wiphy->akm_suites))
		return -ENOBUFS;
	if (wiphy->num_iftype_akm_suites) {
		struct nlattr *nested = nla_nest_start(msg, NL80211_ATTR_IFTYPE_AKM_SUITES);

		if (!nested)
			return -ENOBUFS;
		for (unsigned int i = 0; i < wiphy->num_iftype_akm_suites; i++) {
			const struct wiphy_iftype_akm_suites *a =
				&wiphy->iftype_akm_suites[i];
			struct nlattr *n = nla_nest_start(msg, (int)i + 1);

			if (!n || nl80211_put_iftypes(msg, NL80211_IFTYPE_AKM_ATTR_IFTYPES,
						      a->iftypes_mask) ||
			    nla_put(msg, NL80211_IFTYPE_AKM_ATTR_SUITES,
				    sizeof(u32) * a->n_akm_suites, a->akm_suites))
				return -ENOBUFS;
			nla_nest_end(msg, n);
		}
		nla_nest_end(msg, nested);
	}
	if (nla_put_u16(msg, NL80211_ATTR_MAX_NUM_AKM_SUITES,
			wiphy->max_num_akm_suites ?: NL80211_MAX_NR_AKM_SUITES))
		return -ENOBUFS;
	if ((wiphy->flags & WIPHY_FLAG_SUPPORTS_MLO) &&
	    nla_put_flag(msg, NL80211_ATTR_MLO_SUPPORT))
		return -ENOBUFS;
	if (wiphy->n_vendor_commands) {
		struct nlattr *nested = nla_nest_start_noflag(msg,
							      NL80211_ATTR_VENDOR_DATA);

		if (!nested)
			return -ENOBUFS;
		for (int i = 0; i < wiphy->n_vendor_commands; i++) {
			const struct nl80211_vendor_cmd_info *info =
				&wiphy->vendor_commands[i].info;

			if (nla_put(msg, i + 1, sizeof(*info), info))
				return -ENOBUFS;
		}
		nla_nest_end(msg, nested);
	}
	if (wiphy->n_vendor_events) {
		struct nlattr *nested = nla_nest_start_noflag(msg,
							      NL80211_ATTR_VENDOR_EVENTS);

		if (!nested)
			return -ENOBUFS;
		for (int i = 0; i < wiphy->n_vendor_events; i++) {
			const struct nl80211_vendor_cmd_info *info =
				&wiphy->vendor_events[i];

			if (nla_put(msg, i + 1, sizeof(*info), info))
				return -ENOBUFS;
		}
		nla_nest_end(msg, nested);
	}
	if (rdev->ops->get_txq_stats || wiphy->txq_limit) {
		if (nla_put_u32(msg, NL80211_ATTR_TXQ_LIMIT, wiphy->txq_limit) ||
		    nla_put_u32(msg, NL80211_ATTR_TXQ_MEMORY_LIMIT,
				wiphy->txq_memory_limit) ||
		    nla_put_u32(msg, NL80211_ATTR_TXQ_QUANTUM, wiphy->txq_quantum))
			return -ENOBUFS;
	}
	return 0;
}

/* One band (part of it when the message fills up): its capabilities and
 * rates, then its channels from state->chan_start.  Returns 1 when the
 * band is complete, 0 when it continues in the next message, -ENOBUFS. */
static int nl80211_put_band(struct cfg80211_registered_device *rdev,
			    sk_buff_t *msg, struct nl80211_dump_wiphy_state *state,
			    int band)
{
	struct ieee80211_supported_band *sband = rdev->wiphy.bands[band];
	struct nlattr *nl_band, *nl_freqs, *nl_freq;
	int i;

	nl_band = nla_nest_start_noflag(msg, band);
	if (!nl_band)
		return -ENOBUFS;
	if (!state->chan_start &&
	    nl80211_send_band_rateinfo(msg, sband, state->split))
		return -ENOBUFS;
	nl_freqs = nla_nest_start_noflag(msg, NL80211_BAND_ATTR_FREQS);
	if (!nl_freqs)
		return -ENOBUFS;
	for (i = state->chan_start; i < sband->n_channels; i++) {
		nl_freq = nla_nest_start_noflag(msg, i);
		if (!nl_freq ||
		    nl80211_msg_put_channel(msg, &rdev->wiphy,
					    &sband->channels[i], state->split)) {
			if (nl_freq)
				nla_nest_cancel(msg, nl_freq);
			/* the rest goes into the next message (a split
			 * dump), unless nothing fit at all */
			if (!state->split || i == state->chan_start)
				return -ENOBUFS;
			nla_nest_end(msg, nl_freqs);
			nla_nest_end(msg, nl_band);
			state->chan_start = (u16)i;
			return 0;
		}
		nla_nest_end(msg, nl_freq);
	}
	nla_nest_end(msg, nl_freqs);
	nla_nest_end(msg, nl_band);
	state->chan_start = 0;
	return 1;
}

static int nl80211_send_wiphy(struct cfg80211_registered_device *rdev,
			      enum nl80211_commands cmd, sk_buff_t *msg,
			      u32 portid, u32 seq, int flags,
			      struct nl80211_dump_wiphy_state *state)
{
	void *hdr;
	int n;

	hdr = nl80211hdr_put(msg, portid, seq, flags, (u8)cmd);
	if (!hdr)
		return -ENOBUFS;
	if (WARN_ON(!state))
		return -EINVAL;
	if (nla_put_u32(msg, NL80211_ATTR_WIPHY, (u32)rdev->wiphy_idx) ||
	    nla_put_string(msg, NL80211_ATTR_WIPHY_NAME, wiphy_name(&rdev->wiphy)) ||
	    nla_put_u32(msg, NL80211_ATTR_GENERATION,
			(u32)cfg80211_rdev_list_generation))
		goto nla_put_failure;
	if (cmd != NL80211_CMD_NEW_WIPHY)
		goto finish;

	for (;;) {
		switch (state->split_start) {
		case WIPHY_SPLIT_GENERAL:
			if (nl80211_put_general(rdev, msg, state->split))
				goto nla_put_failure;
			state->split_start++;
			if (state->split)
				goto finish;
			break;
		case WIPHY_SPLIT_IFTYPES:
			if (rdev->wiphy.software_iftypes &&
			    nl80211_put_iftypes(msg, NL80211_ATTR_SOFTWARE_IFTYPES,
						rdev->wiphy.software_iftypes))
				goto nla_put_failure;
			if (nl80211_put_ifcombs(msg, rdev->wiphy.iface_combinations,
						rdev->wiphy.n_iface_combinations,
						NL80211_ATTR_INTERFACE_COMBINATIONS))
				goto nla_put_failure;
			state->split_start++;
			if (state->split)
				goto finish;
			break;
		case WIPHY_SPLIT_BANDS: {
			struct nlattr *nl_bands;

			nl_bands = nla_nest_start_noflag(msg, NL80211_ATTR_WIPHY_BANDS);
			if (!nl_bands)
				goto nla_put_failure;
			for (; state->band_start < NUM_NL80211_BANDS;
			     state->band_start++) {
				if (!rdev->wiphy.bands[state->band_start])
					continue;
				n = nl80211_put_band(rdev, msg, state,
						     state->band_start);
				if (n < 0)
					goto nla_put_failure;
				if (n == 0)
					break; /* this band continues */
				/* one band per message in a split dump */
				if (state->split) {
					state->band_start++;
					break;
				}
			}
			nla_nest_end(msg, nl_bands);
			if (state->band_start < NUM_NL80211_BANDS) {
				/* more bands (or channels) to come */
				bool more = false;

				for (int b = state->band_start;
				     b < NUM_NL80211_BANDS; b++)
					if (rdev->wiphy.bands[b])
						more = true;
				if (more && state->split)
					goto finish;
			}
			state->band_start = 0;
			state->chan_start = 0;
			state->split_start++;
			if (state->split)
				goto finish;
			break;
		}
		case WIPHY_SPLIT_CMDS: {
			struct nlattr *nl_cmds;

			nl_cmds = nla_nest_start_noflag(msg,
							NL80211_ATTR_SUPPORTED_COMMANDS);
			if (!nl_cmds)
				goto nla_put_failure;
			n = nl80211_add_commands_unsplit(rdev, msg, state->split);
			if (n < 0)
				goto nla_put_failure;
			nla_nest_end(msg, nl_cmds);
			if (rdev->ops->mgmt_tx_cancel_wait &&
			    (rdev->wiphy.flags & WIPHY_FLAG_HAS_REMAIN_ON_CHANNEL) &&
			    nla_put_flag(msg, NL80211_ATTR_OFFCHANNEL_TX_OK))
				goto nla_put_failure;
			if (nl80211_send_mgmt_stypes(msg, rdev->wiphy.mgmt_stypes))
				goto nla_put_failure;
			state->split_start++;
			if (state->split)
				goto finish;
			break;
		}
		case WIPHY_SPLIT_FEATURES:
			if (nl80211_put_features(rdev, msg))
				goto nla_put_failure;
			state->split_start++;
			goto finish;
		default:
			/* done */
			state->split_start = 0;
			goto finish;
		}
	}
finish:
	genlmsg_end(msg, hdr);
	return 0;
nla_put_failure:
	genlmsg_cancel(msg, hdr);
	return -EMSGSIZE;
}

static int nl80211_dump_wiphy_parse(sk_buff_t *skb, struct netlink_callback *cb,
				    struct nl80211_dump_wiphy_state *state)
{
	const struct genl_info *info = genl_info_dump(cb);
	struct nlattr **tb = info->attrs;

	(void)skb;
	if (!tb)
		return 0;
	state->split = tb[NL80211_ATTR_SPLIT_WIPHY_DUMP] ? 1 : 0;
	if (tb[NL80211_ATTR_WIPHY])
		state->filter_wiphy = (s32)nla_get_u32(tb[NL80211_ATTR_WIPHY]);
	if (tb[NL80211_ATTR_WDEV])
		state->filter_wiphy = (s32)(nla_get_u64(tb[NL80211_ATTR_WDEV]) >> 32);
	if (tb[NL80211_ATTR_IFINDEX]) {
		int ifidx = (int)nla_get_u32(tb[NL80211_ATTR_IFINDEX]);
		net_device_t *netdev;

		rtnl_lock();
		netdev = dev_get_by_index(ifidx);
		if (!netdev) {
			rtnl_unlock();
			return -ENODEV;
		}
		if (netdev->ieee80211_ptr) {
			struct cfg80211_registered_device *rdev =
				wiphy_to_rdev(netdev->ieee80211_ptr->wiphy);

			state->filter_wiphy = rdev->wiphy_idx;
		}
		dev_put(netdev);
		rtnl_unlock();
	}
	return 0;
}

static int nl80211_dump_wiphy(sk_buff_t *skb, struct netlink_callback *cb)
{
	struct nl80211_dump_wiphy_state *state = (void *)cb->ctx;
	struct cfg80211_registered_device *rdev;
	int idx = 0, ret;

	if (!state->parsed) {
		/* first batch: parse the filters */
		state->filter_wiphy = -1;
		ret = nl80211_dump_wiphy_parse(skb, cb, state);
		if (ret)
			return ret;
		state->parsed = 1;
	}
	rtnl_lock();
	list_for_each_entry(rdev, &cfg80211_rdev_list, list) {
		if (++idx <= state->start)
			continue;
		if (state->filter_wiphy != -1 &&
		    state->filter_wiphy != rdev->wiphy_idx)
			continue;
		wiphy_lock(&rdev->wiphy);
		/* the messages of one wiphy until its description is done
		 * or the skb is full */
		while (1) {
			ret = nl80211_send_wiphy(rdev, NL80211_CMD_NEW_WIPHY, skb,
						 NETLINK_CB(cb->skb).portid,
						 cb->nlh->nlmsg_seq,
						 NLM_F_MULTI, state);
			if (ret < 0) {
				/* an empty skb that still does not hold a
				 * non-split description: once more with
				 * more room */
				if (ret == -EMSGSIZE && !skb->len &&
				    !state->split && cb->min_dump_alloc < 32768) {
					cb->min_dump_alloc = 32768;
					state->split_start = 0;
					wiphy_unlock(&rdev->wiphy);
					rtnl_unlock();
					return 1;
				}
				idx--;
				break;
			}
			if (state->split_start == 0)
				break;
			if (!state->split)
				break;
		}
		wiphy_unlock(&rdev->wiphy);
		if (ret < 0)
			break;
		if (state->split_start || state->band_start || state->chan_start) {
			idx--;
			break;
		}
	}
	rtnl_unlock();
	state->start = idx;
	return (int)skb->len;
}

static int nl80211_get_wiphy(sk_buff_t *skb, struct genl_info *info)
{
	struct cfg80211_registered_device *rdev = info->user_ptr[0];
	struct nl80211_dump_wiphy_state state = {};
	sk_buff_t *msg;

	(void)skb;
	msg = nlmsg_new(32768, GFP_KERNEL);
	if (!msg)
		return -ENOMEM;
	if (nl80211_send_wiphy(rdev, NL80211_CMD_NEW_WIPHY, msg, info->snd_portid,
			       info->snd_seq, 0, &state) < 0) {
		nlmsg_free(msg);
		return -ENOBUFS;
	}
	return genlmsg_reply(msg, info);
}

static int parse_txq_params(struct nlattr *tb[],
			    struct ieee80211_txq_params *txq_params)
{
	u8 ac;

	if (!tb[NL80211_TXQ_ATTR_AC] || !tb[NL80211_TXQ_ATTR_TXOP] ||
	    !tb[NL80211_TXQ_ATTR_CWMIN] || !tb[NL80211_TXQ_ATTR_CWMAX] ||
	    !tb[NL80211_TXQ_ATTR_AIFS])
		return -EINVAL;
	ac = nla_get_u8(tb[NL80211_TXQ_ATTR_AC]);
	txq_params->txop = nla_get_u16(tb[NL80211_TXQ_ATTR_TXOP]);
	txq_params->cwmin = nla_get_u16(tb[NL80211_TXQ_ATTR_CWMIN]);
	txq_params->cwmax = nla_get_u16(tb[NL80211_TXQ_ATTR_CWMAX]);
	txq_params->aifs = nla_get_u8(tb[NL80211_TXQ_ATTR_AIFS]);
	if (ac >= NL80211_NUM_ACS)
		return -EINVAL;
	txq_params->ac = (enum nl80211_ac)array_index_nospec(ac, NL80211_NUM_ACS);
	return 0;
}

static bool nl80211_can_set_dev_channel(struct wireless_dev *wdev)
{
	/* only for interfaces that set their own channel */
	return !wdev || wdev->iftype == NL80211_IFTYPE_AP ||
	       wdev->iftype == NL80211_IFTYPE_MESH_POINT ||
	       wdev->iftype == NL80211_IFTYPE_MONITOR ||
	       wdev->iftype == NL80211_IFTYPE_P2P_GO;
}

int nl80211_parse_chandef(struct cfg80211_registered_device *rdev,
			  struct genl_info *info,
			  struct cfg80211_chan_def *chandef)
{
	struct netlink_ext_ack *extack = info->extack;
	struct nlattr **attrs = info->attrs;
	u32 control_freq;

	if (!attrs[NL80211_ATTR_WIPHY_FREQ]) {
		NL_SET_ERR_MSG_ATTR(extack, attrs[NL80211_ATTR_WIPHY_FREQ],
				    "Frequency is missing");
		return -EINVAL;
	}
	control_freq = MHZ_TO_KHZ(nla_get_u32(attrs[NL80211_ATTR_WIPHY_FREQ]));
	if (attrs[NL80211_ATTR_WIPHY_FREQ_OFFSET])
		control_freq += nla_get_u32(attrs[NL80211_ATTR_WIPHY_FREQ_OFFSET]);
	memset(chandef, 0, sizeof(*chandef));
	chandef->chan = ieee80211_get_channel_khz(&rdev->wiphy, control_freq);
	chandef->width = NL80211_CHAN_WIDTH_20_NOHT;
	chandef->center_freq1 = KHZ_TO_MHZ(control_freq);
	chandef->freq1_offset = control_freq % 1000;
	chandef->center_freq2 = 0;
	if (!chandef->chan) {
		NL_SET_ERR_MSG_ATTR(extack, attrs[NL80211_ATTR_WIPHY_FREQ],
				    "Unknown channel");
		return -EINVAL;
	}
	if (attrs[NL80211_ATTR_WIPHY_CHANNEL_TYPE]) {
		enum nl80211_channel_type chantype;

		chantype = nla_get_u32(attrs[NL80211_ATTR_WIPHY_CHANNEL_TYPE]);
		switch (chantype) {
		case NL80211_CHAN_NO_HT:
		case NL80211_CHAN_HT20:
		case NL80211_CHAN_HT40PLUS:
		case NL80211_CHAN_HT40MINUS:
			cfg80211_chandef_create(chandef, chandef->chan, chantype);
			/* user input for center_freq is incorrect */
			if (attrs[NL80211_ATTR_CENTER_FREQ1] &&
			    chandef->center_freq1 !=
				    nla_get_u32(attrs[NL80211_ATTR_CENTER_FREQ1])) {
				NL_SET_ERR_MSG_ATTR(extack,
						    attrs[NL80211_ATTR_CENTER_FREQ1],
						    "bad center frequency 1");
				return -EINVAL;
			}
			/* center_freq2 must be zero */
			if (attrs[NL80211_ATTR_CENTER_FREQ2] &&
			    nla_get_u32(attrs[NL80211_ATTR_CENTER_FREQ2])) {
				NL_SET_ERR_MSG_ATTR(extack,
						    attrs[NL80211_ATTR_CENTER_FREQ2],
						    "center frequency 2 can't be used");
				return -EINVAL;
			}
			break;
		default:
			NL_SET_ERR_MSG_ATTR(extack,
					    attrs[NL80211_ATTR_WIPHY_CHANNEL_TYPE],
					    "invalid channel type");
			return -EINVAL;
		}
	} else if (attrs[NL80211_ATTR_CHANNEL_WIDTH]) {
		chandef->width = nla_get_u32(attrs[NL80211_ATTR_CHANNEL_WIDTH]);
		if (attrs[NL80211_ATTR_CENTER_FREQ1]) {
			chandef->center_freq1 =
				nla_get_u32(attrs[NL80211_ATTR_CENTER_FREQ1]);
			chandef->freq1_offset = (u16)nla_get_u32_default(
				attrs[NL80211_ATTR_CENTER_FREQ1_OFFSET], 0);
		}
		if (attrs[NL80211_ATTR_CENTER_FREQ2])
			chandef->center_freq2 =
				nla_get_u32(attrs[NL80211_ATTR_CENTER_FREQ2]);
	}
	if (attrs[NL80211_ATTR_PUNCT_BITMAP]) {
		chandef->punctured = (u16)nla_get_u32(attrs[NL80211_ATTR_PUNCT_BITMAP]);
		if (chandef->punctured &&
		    !wiphy_ext_feature_isset(&rdev->wiphy,
					     NL80211_EXT_FEATURE_PUNCT)) {
			NL_SET_ERR_MSG(extack, "driver doesn't support puncturing");
			return -EINVAL;
		}
	}
	if (!cfg80211_chandef_valid(chandef)) {
		NL_SET_ERR_MSG(extack, "invalid channel definition");
		return -EINVAL;
	}
	if (!cfg80211_chandef_usable(&rdev->wiphy, chandef,
				     IEEE80211_CHAN_DISABLED)) {
		NL_SET_ERR_MSG(extack, "(extension) channel is disabled");
		return -EINVAL;
	}
	if (chandef->width == NL80211_CHAN_WIDTH_5 ||
	    chandef->width == NL80211_CHAN_WIDTH_10) {
		NL_SET_ERR_MSG(extack, "5/10 MHz not supported");
		return -EINVAL;
	}
	return 0;
}

static int __nl80211_set_channel(struct cfg80211_registered_device *rdev,
				 struct net_device *dev, struct genl_info *info,
				 int link_id)
{
	struct cfg80211_chan_def chandef;
	struct wireless_dev *wdev;
	int result;

	if (!nl80211_can_set_dev_channel(dev ? dev->ieee80211_ptr : NULL))
		return -EOPNOTSUPP;
	wdev = dev ? dev->ieee80211_ptr : NULL;
	result = nl80211_parse_chandef(rdev, info, &chandef);
	if (result)
		return result;
	switch (wdev ? wdev->iftype : NL80211_IFTYPE_MONITOR) {
	case NL80211_IFTYPE_AP:
	case NL80211_IFTYPE_P2P_GO:
		if (!cfg80211_reg_can_beacon_int(&rdev->wiphy, &chandef,
						 wdev->iftype, true))
			return -EINVAL;
		if (wdev->links[link_id].ap.beacon_interval) {
			/* a running access point: the bandwidth only */
			if (!dev || !rdev->ops->set_ap_chanwidth ||
			    !(rdev->wiphy.features &
			      NL80211_FEATURE_AP_MODE_CHAN_WIDTH_CHANGE))
				return -EBUSY;
			/* only allow this for regular channel widths */
			switch (wdev->links[link_id].ap.chandef.width) {
			case NL80211_CHAN_WIDTH_20_NOHT:
			case NL80211_CHAN_WIDTH_20:
			case NL80211_CHAN_WIDTH_40:
			case NL80211_CHAN_WIDTH_80:
			case NL80211_CHAN_WIDTH_80P80:
			case NL80211_CHAN_WIDTH_160:
			case NL80211_CHAN_WIDTH_320:
				break;
			default:
				return -EINVAL;
			}
			switch (chandef.width) {
			case NL80211_CHAN_WIDTH_20_NOHT:
			case NL80211_CHAN_WIDTH_20:
			case NL80211_CHAN_WIDTH_40:
			case NL80211_CHAN_WIDTH_80:
			case NL80211_CHAN_WIDTH_80P80:
			case NL80211_CHAN_WIDTH_160:
			case NL80211_CHAN_WIDTH_320:
				break;
			default:
				return -EINVAL;
			}
			result = rdev->ops->set_ap_chanwidth(&rdev->wiphy, dev,
							     (unsigned int)link_id,
							     &chandef);
			if (result)
				return result;
			wdev->links[link_id].ap.chandef = chandef;
		} else {
			wdev->u.ap.preset_chandef = chandef;
		}
		return 0;
	case NL80211_IFTYPE_MESH_POINT:
		wdev->u.mesh.preset_chandef = chandef;
		return 0;
	case NL80211_IFTYPE_MONITOR:
		if (!rdev->ops->set_monitor_channel)
			return -EOPNOTSUPP;
		if (!cfg80211_has_monitors_only(rdev))
			return -EBUSY;
		return rdev->ops->set_monitor_channel(&rdev->wiphy, dev, &chandef);
	default:
		break;
	}
	return -EINVAL;
}

static int nl80211_set_channel(sk_buff_t *skb, struct genl_info *info)
{
	struct cfg80211_registered_device *rdev = info->user_ptr[0];
	int link_id = nl80211_link_id_or_invalid(info->attrs);
	struct net_device *netdev = info->user_ptr[1];

	(void)skb;
	return __nl80211_set_channel(rdev, netdev, info, link_id < 0 ? 0 : link_id);
}

struct ieee80211_channel *nl80211_get_valid_chan(struct wiphy *wiphy, u32 freq)
{
	struct ieee80211_channel *chan = ieee80211_get_channel_khz(wiphy, freq);

	if (!chan || chan->flags & IEEE80211_CHAN_DISABLED)
		return NULL;
	return chan;
}

int nl80211_link_id(struct nlattr **attrs)
{
	struct nlattr *linkid = attrs[NL80211_ATTR_MLO_LINK_ID];

	return nla_get_u8_default(linkid, 0);
}

int nl80211_link_id_or_invalid(struct nlattr **attrs)
{
	struct nlattr *linkid = attrs[NL80211_ATTR_MLO_LINK_ID];

	if (!linkid)
		return -1;
	return nla_get_u8(linkid);
}

static int nl80211_set_wiphy(sk_buff_t *skb, struct genl_info *info)
{
	struct cfg80211_registered_device *rdev = NULL;
	struct net_device *netdev = NULL;
	struct wireless_dev *wdev;
	int result = 0, rem_txq_params = 0;
	struct nlattr *nl_txq_params;
	u32 changed;
	u8 retry_short = 0, retry_long = 0;
	u32 frag_threshold = 0, rts_threshold = 0;
	u8 coverage_class = 0;
	u32 txq_limit = 0, txq_memory_limit = 0, txq_quantum = 0;
	int radio_idx = -1;

	(void)skb;
	rtnl_lock();
	/* SET_WIPHY names the wiphy, or one of its interfaces (whose
	 * channel then may be set too) */
	if (info->attrs[NL80211_ATTR_IFINDEX]) {
		int ifindex = (int)nla_get_u32(info->attrs[NL80211_ATTR_IFINDEX]);

		netdev = dev_get_by_index(ifindex);
		if (netdev && netdev->ieee80211_ptr)
			rdev = wiphy_to_rdev(netdev->ieee80211_ptr->wiphy);
		else if (netdev) {
			dev_put(netdev);
			netdev = NULL;
		}
	}
	if (!netdev) {
		rdev = __cfg80211_rdev_from_attrs(info->attrs);
		if (IS_ERR(rdev)) {
			rtnl_unlock();
			return (int)PTR_ERR(rdev);
		}
		wdev = NULL;
		netdev = NULL;
		result = 0;
	} else {
		wdev = netdev->ieee80211_ptr;
	}
	wiphy_lock(&rdev->wiphy);

	if (info->attrs[NL80211_ATTR_WIPHY_NAME])
		result = cfg80211_dev_rename(rdev,
					     nla_data(info->attrs[NL80211_ATTR_WIPHY_NAME]));
	rtnl_unlock();
	if (result)
		goto out;

	if (info->attrs[NL80211_ATTR_WIPHY_RADIO_INDEX]) {
		radio_idx = nla_get_u8(info->attrs[NL80211_ATTR_WIPHY_RADIO_INDEX]);
		if (radio_idx >= rdev->wiphy.n_radio) {
			result = -EINVAL;
			goto out;
		}
	}

	if (info->attrs[NL80211_ATTR_WIPHY_TXQ_PARAMS]) {
		struct ieee80211_txq_params txq_params;
		struct nlattr *tb[NL80211_TXQ_ATTR_MAX + 1];

		if (!rdev->ops->set_txq_params) {
			result = -EOPNOTSUPP;
			goto out;
		}
		if (!netdev) {
			result = -EINVAL;
			goto out;
		}
		if (netdev->ieee80211_ptr->iftype != NL80211_IFTYPE_AP &&
		    netdev->ieee80211_ptr->iftype != NL80211_IFTYPE_P2P_GO) {
			result = -EINVAL;
			goto out;
		}
		if (!netif_running(netdev)) {
			result = -ENETDOWN;
			goto out;
		}
		nla_for_each_nested(nl_txq_params,
				    info->attrs[NL80211_ATTR_WIPHY_TXQ_PARAMS],
				    rem_txq_params) {
			result = nla_parse_nested_deprecated(tb, NL80211_TXQ_ATTR_MAX,
							     nl_txq_params,
							     nl80211_txq_params_policy,
							     info->extack);
			if (result)
				goto out;
			result = parse_txq_params(tb, &txq_params);
			if (result)
				goto out;
			txq_params.link_id = nl80211_link_id_or_invalid(info->attrs);
			result = rdev->ops->set_txq_params(&rdev->wiphy, netdev,
							   &txq_params);
			if (result)
				goto out;
		}
	}

	if (info->attrs[NL80211_ATTR_WIPHY_FREQ]) {
		int link_id = nl80211_link_id_or_invalid(info->attrs);

		if (wdev) {
			result = __nl80211_set_channel(rdev,
						       nl80211_can_set_dev_channel(wdev) ?
							       netdev : NULL,
						       info, link_id < 0 ? 0 : link_id);
		} else {
			result = __nl80211_set_channel(rdev, netdev, info, 0);
		}
		if (result)
			goto out;
	}

	if (info->attrs[NL80211_ATTR_WIPHY_TX_POWER_SETTING]) {
		struct wireless_dev *txp_wdev = wdev;
		enum nl80211_tx_power_setting type;
		int idx, mbm = 0;

		if (!(rdev->wiphy.features & NL80211_FEATURE_VIF_TXPOWER))
			txp_wdev = NULL;
		if (!rdev->ops->set_tx_power) {
			result = -EOPNOTSUPP;
			goto out;
		}
		idx = NL80211_ATTR_WIPHY_TX_POWER_SETTING;
		type = nla_get_u32(info->attrs[idx]);
		if (!info->attrs[NL80211_ATTR_WIPHY_TX_POWER_LEVEL] &&
		    (type != NL80211_TX_POWER_AUTOMATIC)) {
			result = -EINVAL;
			goto out;
		}
		if (type != NL80211_TX_POWER_AUTOMATIC) {
			idx = NL80211_ATTR_WIPHY_TX_POWER_LEVEL;
			mbm = (int)nla_get_u32(info->attrs[idx]);
		}
		result = rdev->ops->set_tx_power(&rdev->wiphy, txp_wdev, radio_idx,
						 type, mbm);
		if (result)
			goto out;
	}

	if (info->attrs[NL80211_ATTR_WIPHY_ANTENNA_TX] &&
	    info->attrs[NL80211_ATTR_WIPHY_ANTENNA_RX]) {
		u32 tx_ant, rx_ant;

		if ((!rdev->wiphy.available_antennas_tx &&
		     !rdev->wiphy.available_antennas_rx) ||
		    !rdev->ops->set_antenna) {
			result = -EOPNOTSUPP;
			goto out;
		}
		tx_ant = nla_get_u32(info->attrs[NL80211_ATTR_WIPHY_ANTENNA_TX]);
		rx_ant = nla_get_u32(info->attrs[NL80211_ATTR_WIPHY_ANTENNA_RX]);
		/* reject antenna configurations which don't match the
		 * available antenna masks, except for the "all" mask */
		if ((~tx_ant && (tx_ant & ~rdev->wiphy.available_antennas_tx)) ||
		    (~rx_ant && (rx_ant & ~rdev->wiphy.available_antennas_rx))) {
			result = -EINVAL;
			goto out;
		}
		tx_ant = tx_ant & rdev->wiphy.available_antennas_tx;
		rx_ant = rx_ant & rdev->wiphy.available_antennas_rx;
		result = rdev->ops->set_antenna(&rdev->wiphy, radio_idx, tx_ant,
						rx_ant);
		if (result)
			goto out;
	}

	changed = 0;
	if (info->attrs[NL80211_ATTR_WIPHY_RETRY_SHORT]) {
		retry_short = nla_get_u8(info->attrs[NL80211_ATTR_WIPHY_RETRY_SHORT]);
		changed |= WIPHY_PARAM_RETRY_SHORT;
	}
	if (info->attrs[NL80211_ATTR_WIPHY_RETRY_LONG]) {
		retry_long = nla_get_u8(info->attrs[NL80211_ATTR_WIPHY_RETRY_LONG]);
		changed |= WIPHY_PARAM_RETRY_LONG;
	}
	if (info->attrs[NL80211_ATTR_WIPHY_FRAG_THRESHOLD]) {
		frag_threshold = nla_get_u32(info->attrs[NL80211_ATTR_WIPHY_FRAG_THRESHOLD]);
		if (frag_threshold < 256) {
			result = -EINVAL;
			goto out;
		}
		if (frag_threshold != (u32)-1) {
			/* fragments are an even number of bytes */
			frag_threshold &= ~0x1;
		}
		changed |= WIPHY_PARAM_FRAG_THRESHOLD;
	}
	if (info->attrs[NL80211_ATTR_WIPHY_RTS_THRESHOLD]) {
		rts_threshold = nla_get_u32(info->attrs[NL80211_ATTR_WIPHY_RTS_THRESHOLD]);
		changed |= WIPHY_PARAM_RTS_THRESHOLD;
	}
	if (info->attrs[NL80211_ATTR_WIPHY_COVERAGE_CLASS]) {
		if (info->attrs[NL80211_ATTR_WIPHY_DYN_ACK]) {
			result = -EINVAL;
			goto out;
		}
		coverage_class = nla_get_u8(info->attrs[NL80211_ATTR_WIPHY_COVERAGE_CLASS]);
		changed |= WIPHY_PARAM_COVERAGE_CLASS;
	}
	if (info->attrs[NL80211_ATTR_WIPHY_DYN_ACK]) {
		if (!(rdev->wiphy.features & NL80211_FEATURE_ACKTO_ESTIMATION)) {
			result = -EOPNOTSUPP;
			goto out;
		}
		changed |= WIPHY_PARAM_DYN_ACK;
	}
	if (info->attrs[NL80211_ATTR_TXQ_LIMIT]) {
		if (!wiphy_ext_feature_isset(&rdev->wiphy,
					     NL80211_EXT_FEATURE_TXQS)) {
			result = -EOPNOTSUPP;
			goto out;
		}
		txq_limit = nla_get_u32(info->attrs[NL80211_ATTR_TXQ_LIMIT]);
		changed |= WIPHY_PARAM_TXQ_LIMIT;
	}
	if (info->attrs[NL80211_ATTR_TXQ_MEMORY_LIMIT]) {
		if (!wiphy_ext_feature_isset(&rdev->wiphy,
					     NL80211_EXT_FEATURE_TXQS)) {
			result = -EOPNOTSUPP;
			goto out;
		}
		txq_memory_limit = nla_get_u32(info->attrs[NL80211_ATTR_TXQ_MEMORY_LIMIT]);
		changed |= WIPHY_PARAM_TXQ_MEMORY_LIMIT;
	}
	if (info->attrs[NL80211_ATTR_TXQ_QUANTUM]) {
		if (!wiphy_ext_feature_isset(&rdev->wiphy,
					     NL80211_EXT_FEATURE_TXQS)) {
			result = -EOPNOTSUPP;
			goto out;
		}
		txq_quantum = nla_get_u32(info->attrs[NL80211_ATTR_TXQ_QUANTUM]);
		changed |= WIPHY_PARAM_TXQ_QUANTUM;
	}
	if (changed) {
		u8 old_retry_short = rdev->wiphy.retry_short;
		u8 old_retry_long = rdev->wiphy.retry_long;
		u32 old_frag_threshold = rdev->wiphy.frag_threshold;
		u32 old_rts_threshold = rdev->wiphy.rts_threshold;
		u8 old_coverage_class = rdev->wiphy.coverage_class;
		u32 old_txq_limit = rdev->wiphy.txq_limit;
		u32 old_txq_memory_limit = rdev->wiphy.txq_memory_limit;
		u32 old_txq_quantum = rdev->wiphy.txq_quantum;

		if (!rdev->ops->set_wiphy_params) {
			result = -EOPNOTSUPP;
			goto out;
		}
		if (changed & WIPHY_PARAM_RETRY_SHORT)
			rdev->wiphy.retry_short = retry_short;
		if (changed & WIPHY_PARAM_RETRY_LONG)
			rdev->wiphy.retry_long = retry_long;
		if (changed & WIPHY_PARAM_FRAG_THRESHOLD)
			rdev->wiphy.frag_threshold = frag_threshold;
		if (changed & WIPHY_PARAM_RTS_THRESHOLD)
			rdev->wiphy.rts_threshold = rts_threshold;
		if (changed & WIPHY_PARAM_COVERAGE_CLASS)
			rdev->wiphy.coverage_class = coverage_class;
		if (changed & WIPHY_PARAM_TXQ_LIMIT)
			rdev->wiphy.txq_limit = txq_limit;
		if (changed & WIPHY_PARAM_TXQ_MEMORY_LIMIT)
			rdev->wiphy.txq_memory_limit = txq_memory_limit;
		if (changed & WIPHY_PARAM_TXQ_QUANTUM)
			rdev->wiphy.txq_quantum = txq_quantum;
		result = rdev->ops->set_wiphy_params(&rdev->wiphy, radio_idx,
						     changed);
		if (result) {
			rdev->wiphy.retry_short = old_retry_short;
			rdev->wiphy.retry_long = old_retry_long;
			rdev->wiphy.frag_threshold = old_frag_threshold;
			rdev->wiphy.rts_threshold = old_rts_threshold;
			rdev->wiphy.coverage_class = old_coverage_class;
			rdev->wiphy.txq_limit = old_txq_limit;
			rdev->wiphy.txq_memory_limit = old_txq_memory_limit;
			rdev->wiphy.txq_quantum = old_txq_quantum;
			goto out;
		}
	}
	result = 0;
out:
	wiphy_unlock(&rdev->wiphy);
	if (netdev)
		dev_put(netdev);
	return result;
}

/* ===========================================================================
 * Interfaces
 * ======================================================================== */

static int nl80211_send_iface(sk_buff_t *msg, u32 portid, u32 seq, int flags,
			      struct cfg80211_registered_device *rdev,
			      struct wireless_dev *wdev,
			      enum nl80211_commands cmd)
{
	struct net_device *dev = wdev->netdev;
	void *hdr;

	lockdep_assert_wiphy(&rdev->wiphy);
	WARN_ON(cmd != NL80211_CMD_NEW_INTERFACE &&
		cmd != NL80211_CMD_DEL_INTERFACE &&
		cmd != NL80211_CMD_SET_INTERFACE);
	hdr = nl80211hdr_put(msg, portid, seq, flags, (u8)cmd);
	if (!hdr)
		return -1;
	if (dev &&
	    (nla_put_u32(msg, NL80211_ATTR_IFINDEX, (u32)dev->ifindex) ||
	     nla_put_string(msg, NL80211_ATTR_IFNAME, dev->name)))
		goto nla_put_failure;
	if (nla_put_u32(msg, NL80211_ATTR_WIPHY, (u32)rdev->wiphy_idx) ||
	    nla_put_u32(msg, NL80211_ATTR_IFTYPE, wdev->iftype) ||
	    nla_put_u64_64bit(msg, NL80211_ATTR_WDEV, wdev_id(wdev),
			      NL80211_ATTR_PAD) ||
	    nla_put(msg, NL80211_ATTR_MAC, ETH_ALEN, wdev_address(wdev)) ||
	    nla_put_u32(msg, NL80211_ATTR_GENERATION,
			(u32)(rdev->devlist_generation ^
			      (cfg80211_rdev_list_generation << 2))) ||
	    nla_put_u8(msg, NL80211_ATTR_4ADDR, wdev->use_4addr) ||
	    nla_put_u32(msg, NL80211_ATTR_VIF_RADIO_MASK, wdev->radio_mask))
		goto nla_put_failure;
	if (rdev->ops->get_channel && !wdev->valid_links) {
		struct cfg80211_chan_def chandef = {};
		int ret;

		ret = rdev->ops->get_channel(&rdev->wiphy, wdev, 0, &chandef);
		if (ret == 0 && nl80211_send_chandef(msg, &chandef))
			goto nla_put_failure;
	}
	if (rdev->ops->get_tx_power && !wdev->valid_links) {
		int dbm, ret;

		ret = rdev->ops->get_tx_power(&rdev->wiphy, wdev, -1, 0, &dbm);
		if (ret == 0 &&
		    nla_put_u32(msg, NL80211_ATTR_WIPHY_TX_POWER_LEVEL,
				(u32)DBM_TO_MBM(dbm)))
			goto nla_put_failure;
	}
	switch (wdev->iftype) {
	case NL80211_IFTYPE_AP:
	case NL80211_IFTYPE_P2P_GO:
		if (wdev->u.ap.ssid_len &&
		    nla_put(msg, NL80211_ATTR_SSID, wdev->u.ap.ssid_len,
			    wdev->u.ap.ssid))
			goto nla_put_failure;
		break;
	case NL80211_IFTYPE_STATION:
	case NL80211_IFTYPE_P2P_CLIENT:
		if (wdev->u.client.ssid_len &&
		    nla_put(msg, NL80211_ATTR_SSID, wdev->u.client.ssid_len,
			    wdev->u.client.ssid))
			goto nla_put_failure;
		break;
	case NL80211_IFTYPE_ADHOC:
		if (wdev->u.ibss.ssid_len &&
		    nla_put(msg, NL80211_ATTR_SSID, wdev->u.ibss.ssid_len,
			    wdev->u.ibss.ssid))
			goto nla_put_failure;
		break;
	default:
		break;
	}
	genlmsg_end(msg, hdr);
	return 0;
nla_put_failure:
	genlmsg_cancel(msg, hdr);
	return -EMSGSIZE;
}

static int nl80211_dump_interface(sk_buff_t *skb, struct netlink_callback *cb)
{
	int wp_idx = 0, if_idx = 0;
	int wp_start = (int)cb->args[0];
	int if_start = (int)cb->args[1];
	int filter_wiphy = -1;
	struct cfg80211_registered_device *rdev;
	struct wireless_dev *wdev;
	const struct genl_info *ginfo = genl_info_dump(cb);

	if (ginfo->attrs && ginfo->attrs[NL80211_ATTR_WIPHY])
		filter_wiphy = (int)nla_get_u32(ginfo->attrs[NL80211_ATTR_WIPHY]);
	else if (ginfo->attrs && ginfo->attrs[NL80211_ATTR_WDEV])
		filter_wiphy = (int)(nla_get_u64(ginfo->attrs[NL80211_ATTR_WDEV]) >> 32);

	rtnl_lock();
	if (!cb->args[2]) {
		/* the first batch: a consistency marker for the dump */
		cb->seq = (unsigned int)cfg80211_rdev_list_generation;
		cb->args[2] = 1;
	}
	list_for_each_entry(rdev, &cfg80211_rdev_list, list) {
		if (wp_idx < wp_start) {
			wp_idx++;
			continue;
		}
		if (filter_wiphy >= 0 && filter_wiphy != rdev->wiphy_idx) {
			wp_idx++;
			continue;
		}
		if_idx = 0;
		wiphy_lock(&rdev->wiphy);
		list_for_each_entry(wdev, &rdev->wiphy.wdev_list, list) {
			if (if_idx < if_start) {
				if_idx++;
				continue;
			}
			if (nl80211_send_iface(skb, NETLINK_CB(cb->skb).portid,
					       cb->nlh->nlmsg_seq, NLM_F_MULTI,
					       rdev, wdev,
					       NL80211_CMD_NEW_INTERFACE) < 0) {
				wiphy_unlock(&rdev->wiphy);
				goto out;
			}
			if_idx++;
		}
		wiphy_unlock(&rdev->wiphy);
		if_start = 0;
		wp_idx++;
	}
out:
	rtnl_unlock();
	cb->args[0] = wp_idx;
	cb->args[1] = if_idx;
	return (int)skb->len;
}

static int nl80211_get_interface(sk_buff_t *skb, struct genl_info *info)
{
	struct cfg80211_registered_device *rdev = info->user_ptr[0];
	struct wireless_dev *wdev = info->user_ptr[1];
	sk_buff_t *msg;

	(void)skb;
	msg = nlmsg_new(NLMSG_DEFAULT_SIZE, GFP_KERNEL);
	if (!msg)
		return -ENOMEM;
	if (nl80211_send_iface(msg, info->snd_portid, info->snd_seq, 0, rdev,
			       wdev, NL80211_CMD_NEW_INTERFACE) < 0) {
		nlmsg_free(msg);
		return -ENOBUFS;
	}
	return genlmsg_reply(msg, info);
}

static int nl80211_valid_4addr(struct cfg80211_registered_device *rdev,
			       struct net_device *netdev, u8 use_4addr,
			       enum nl80211_iftype iftype)
{
	/* turning 4-address mode off is always allowed (the network core
	 * has no bridge a port of which could depend on it) */
	if (!use_4addr) {
		(void)netdev;
		return 0;
	}
	switch (iftype) {
	case NL80211_IFTYPE_AP_VLAN:
		if (rdev->wiphy.flags & WIPHY_FLAG_4ADDR_AP)
			return 0;
		break;
	case NL80211_IFTYPE_STATION:
		if (rdev->wiphy.flags & WIPHY_FLAG_4ADDR_STATION)
			return 0;
		break;
	default:
		break;
	}
	return -EOPNOTSUPP;
}

int cfg80211_change_iface(struct cfg80211_registered_device *rdev,
			  struct net_device *dev, enum nl80211_iftype ntype,
			  struct vif_params *params)
{
	struct wireless_dev *wdev = dev->ieee80211_ptr;
	enum nl80211_iftype otype = wdev->iftype;
	int err;

	lockdep_assert_wiphy(&rdev->wiphy);
	/* don't support changing VLANs, you just re-create them */
	if (otype == NL80211_IFTYPE_AP_VLAN)
		return -EOPNOTSUPP;
	/* cannot change into P2P device or NAN */
	if (ntype == NL80211_IFTYPE_P2P_DEVICE || ntype == NL80211_IFTYPE_NAN)
		return -EOPNOTSUPP;
	if (!rdev->ops->change_virtual_intf ||
	    !(rdev->wiphy.interface_modes & BIT(ntype)))
		return -EOPNOTSUPP;
	if (ntype != otype) {
		/* the old role ends first */
		wdev->conn_owner_nlportid = 0;
		switch (otype) {
		case NL80211_IFTYPE_AP:
		case NL80211_IFTYPE_P2P_GO:
			cfg80211_stop_ap(rdev, dev, -1, true);
			break;
		case NL80211_IFTYPE_ADHOC:
			cfg80211_leave_ibss(rdev, dev, false);
			break;
		case NL80211_IFTYPE_STATION:
		case NL80211_IFTYPE_P2P_CLIENT:
			cfg80211_disconnect(rdev, dev, WLAN_REASON_DEAUTH_LEAVING,
					    true);
			break;
		case NL80211_IFTYPE_MESH_POINT:
			/* mesh should be handled? */
			break;
		case NL80211_IFTYPE_OCB:
			if (rdev->ops->leave_ocb)
				rdev->ops->leave_ocb(&rdev->wiphy, dev);
			break;
		default:
			break;
		}
		cfg80211_process_rdev_events(rdev);
		cfg80211_mlme_purge_registrations(wdev);
		memset(&wdev->u, 0, sizeof(wdev->u));
		memset(&wdev->links, 0, sizeof(wdev->links));
	}
	err = rdev->ops->change_virtual_intf(&rdev->wiphy, dev, ntype, params);
	WARN_ON(!err && dev->ieee80211_ptr->iftype != ntype);
	if (!err && params && params->use_4addr != -1)
		dev->ieee80211_ptr->use_4addr = params->use_4addr;
	if (!err) {
		if (netif_running(dev) && otype != ntype) {
			cfg80211_update_iface_num(rdev, ntype, 1);
			cfg80211_update_iface_num(rdev, otype, -1);
		}
	}
	return err;
}

static int nl80211_parse_mon_options(struct cfg80211_registered_device *rdev,
				     enum nl80211_iftype type,
				     struct genl_info *info,
				     struct vif_params *params)
{
	(void)rdev;
	(void)info;
	(void)params;
	if (type != NL80211_IFTYPE_MONITOR)
		return 0;
	/* monitor flags are the driver's defaults here */
	return 0;
}

static int nl80211_set_interface(sk_buff_t *skb, struct genl_info *info)
{
	struct cfg80211_registered_device *rdev = info->user_ptr[0];
	struct vif_params params;
	int err;
	enum nl80211_iftype otype, ntype;
	struct net_device *dev = info->user_ptr[1];
	bool change = false;

	(void)skb;
	memset(&params, 0, sizeof(params));
	otype = ntype = dev->ieee80211_ptr->iftype;
	if (info->attrs[NL80211_ATTR_IFTYPE]) {
		ntype = nla_get_u32(info->attrs[NL80211_ATTR_IFTYPE]);
		if (otype != ntype)
			change = true;
	}
	if (info->attrs[NL80211_ATTR_MESH_ID]) {
		if (ntype != NL80211_IFTYPE_MESH_POINT)
			return -EINVAL;
		if (otype != NL80211_IFTYPE_MESH_POINT)
			return -EINVAL;
		if (netif_running(dev))
			return -EBUSY;
		{
			struct wireless_dev *wdev = dev->ieee80211_ptr;
			int len = nla_len(info->attrs[NL80211_ATTR_MESH_ID]);

			if (len > IEEE80211_MAX_MESH_ID_LEN)
				return -EINVAL;
			wdev->u.mesh.id_up_len = (u8)len;
			memcpy(wdev->u.mesh.id, nla_data(info->attrs[NL80211_ATTR_MESH_ID]),
			       (size_t)len);
		}
	}
	if (info->attrs[NL80211_ATTR_4ADDR]) {
		params.use_4addr = !!nla_get_u8(info->attrs[NL80211_ATTR_4ADDR]);
		change = true;
		err = nl80211_valid_4addr(rdev, dev, (u8)params.use_4addr, ntype);
		if (err)
			return err;
	} else {
		params.use_4addr = -1;
	}
	err = nl80211_parse_mon_options(rdev, ntype, info, &params);
	if (err < 0)
		return err;
	if (change)
		err = cfg80211_change_iface(rdev, dev, ntype, &params);
	else
		err = 0;
	if (!err && params.use_4addr != -1)
		dev->ieee80211_ptr->use_4addr = params.use_4addr;
	if (change && !err) {
		struct wireless_dev *wdev = dev->ieee80211_ptr;

		nl80211_notify_iface(rdev, wdev, NL80211_CMD_SET_INTERFACE);
	}
	return err;
}

static int _nl80211_new_interface(sk_buff_t *skb, struct genl_info *info)
{
	struct cfg80211_registered_device *rdev = info->user_ptr[0];
	struct vif_params params;
	struct wireless_dev *wdev;
	sk_buff_t *msg;
	int err;
	enum nl80211_iftype type = NL80211_IFTYPE_UNSPECIFIED;

	(void)skb;
	memset(&params, 0, sizeof(params));
	if (!info->attrs[NL80211_ATTR_IFNAME])
		return -EINVAL;
	if (info->attrs[NL80211_ATTR_IFTYPE])
		type = nla_get_u32(info->attrs[NL80211_ATTR_IFTYPE]);
	if (!rdev->ops->add_virtual_intf)
		return -EOPNOTSUPP;
	if ((type == NL80211_IFTYPE_P2P_DEVICE || type == NL80211_IFTYPE_NAN ||
	     rdev->wiphy.features & NL80211_FEATURE_MAC_ON_CREATE) &&
	    info->attrs[NL80211_ATTR_MAC]) {
		nla_memcpy(params.macaddr, info->attrs[NL80211_ATTR_MAC], ETH_ALEN);
		if (!is_valid_ether_addr(params.macaddr))
			return -EADDRNOTAVAIL;
	}
	if (info->attrs[NL80211_ATTR_4ADDR]) {
		params.use_4addr = !!nla_get_u8(info->attrs[NL80211_ATTR_4ADDR]);
		err = nl80211_valid_4addr(rdev, NULL, (u8)params.use_4addr, type);
		if (err)
			return err;
	}
	if (!cfg80211_iftype_allowed(&rdev->wiphy, type, params.use_4addr, 0))
		return -EOPNOTSUPP;
	err = nl80211_parse_mon_options(rdev, type, info, &params);
	if (err < 0)
		return err;
	msg = nlmsg_new(NLMSG_DEFAULT_SIZE, GFP_KERNEL);
	if (!msg)
		return -ENOMEM;
	wdev = rdev->ops->add_virtual_intf(&rdev->wiphy,
					   nla_data(info->attrs[NL80211_ATTR_IFNAME]),
					   NET_NAME_USER, type, &params);
	if (WARN_ON(!wdev)) {
		nlmsg_free(msg);
		return -EPROTO;
	} else if (IS_ERR(wdev)) {
		nlmsg_free(msg);
		return (int)PTR_ERR(wdev);
	}
	if (info->attrs[NL80211_ATTR_SOCKET_OWNER])
		wdev->owner_nlportid = info->snd_portid;
	switch (type) {
	case NL80211_IFTYPE_MESH_POINT:
		if (!info->attrs[NL80211_ATTR_MESH_ID])
			break;
		wdev->u.mesh.id_up_len = (u8)nla_len(info->attrs[NL80211_ATTR_MESH_ID]);
		if (wdev->u.mesh.id_up_len > IEEE80211_MAX_MESH_ID_LEN)
			wdev->u.mesh.id_up_len = IEEE80211_MAX_MESH_ID_LEN;
		memcpy(wdev->u.mesh.id, nla_data(info->attrs[NL80211_ATTR_MESH_ID]),
		       wdev->u.mesh.id_up_len);
		break;
	case NL80211_IFTYPE_NAN:
	case NL80211_IFTYPE_P2P_DEVICE:
		/* without a net device: registered here (and announced) */
		cfg80211_init_wdev(wdev);
		cfg80211_register_wdev(rdev, wdev);
		break;
	default:
		break;
	}
	if (nl80211_send_iface(msg, info->snd_portid, info->snd_seq, 0, rdev,
			       wdev, NL80211_CMD_NEW_INTERFACE) < 0) {
		nlmsg_free(msg);
		return -ENOBUFS;
	}
	return genlmsg_reply(msg, info);
}

static int nl80211_new_interface(sk_buff_t *skb, struct genl_info *info)
{
	return _nl80211_new_interface(skb, info);
}

static int nl80211_del_interface(sk_buff_t *skb, struct genl_info *info)
{
	struct cfg80211_registered_device *rdev = info->user_ptr[0];
	struct wireless_dev *wdev = info->user_ptr[1];
	int err;

	(void)skb;
	if (!rdev->ops->del_virtual_intf)
		return -EOPNOTSUPP;
	/* the netdev notifiers take the wiphy lock when the interface goes
	 * down: it is released around that (rtnl is held, the device stays) */
	if (wdev->netdev) {
		wiphy_unlock(&rdev->wiphy);
		(void)dev_change_flags(wdev->netdev, 0);
		wiphy_lock(&rdev->wiphy);
	} else {
		/* post_doit must not touch a wdev that is gone */
		info->user_ptr[1] = NULL;
	}
	err = rdev->ops->del_virtual_intf(&rdev->wiphy, wdev);
	return err;
}

/* ===========================================================================
 * Protocol features, regulatory
 * ======================================================================== */

static int nl80211_get_protocol_features(sk_buff_t *skb, struct genl_info *info)
{
	sk_buff_t *msg;
	void *hdr;

	(void)skb;
	msg = nlmsg_new(NLMSG_DEFAULT_SIZE, GFP_KERNEL);
	if (!msg)
		return -ENOMEM;
	hdr = nl80211hdr_put(msg, info->snd_portid, info->snd_seq, 0,
			     NL80211_CMD_GET_PROTOCOL_FEATURES);
	if (!hdr)
		goto nla_put_failure;
	if (nla_put_u32(msg, NL80211_ATTR_PROTOCOL_FEATURES,
			NL80211_PROTOCOL_FEATURE_SPLIT_WIPHY_DUMP))
		goto nla_put_failure;
	genlmsg_end(msg, hdr);
	return genlmsg_reply(msg, info);
nla_put_failure:
	nlmsg_free(msg);
	return -ENOBUFS;
}

int nl80211_put_regdom(const struct ieee80211_regdomain *regdom, sk_buff_t *msg)
{
	struct nlattr *nl_reg_rules;

	if (nla_put_string(msg, NL80211_ATTR_REG_ALPHA2, regdom->alpha2) ||
	    (regdom->dfs_region &&
	     nla_put_u8(msg, NL80211_ATTR_DFS_REGION, (u8)regdom->dfs_region)))
		goto nla_put_failure;
	nl_reg_rules = nla_nest_start_noflag(msg, NL80211_ATTR_REG_RULES);
	if (!nl_reg_rules)
		goto nla_put_failure;
	for (unsigned int i = 0; i < regdom->n_reg_rules; i++) {
		struct nlattr *nl_reg_rule;
		const struct ieee80211_reg_rule *reg_rule;
		const struct ieee80211_freq_range *freq_range;
		const struct ieee80211_power_rule *power_rule;
		unsigned int max_bandwidth_khz;

		reg_rule = &regdom->reg_rules[i];
		freq_range = &reg_rule->freq_range;
		power_rule = &reg_rule->power_rule;
		nl_reg_rule = nla_nest_start_noflag(msg, (int)i);
		if (!nl_reg_rule)
			goto nla_put_failure;
		max_bandwidth_khz = freq_range->max_bandwidth_khz;
		if (!max_bandwidth_khz)
			max_bandwidth_khz = reg_get_max_bandwidth(regdom, reg_rule);
		if (nla_put_u32(msg, NL80211_ATTR_REG_RULE_FLAGS, reg_rule->flags) ||
		    nla_put_u32(msg, NL80211_ATTR_FREQ_RANGE_START,
				freq_range->start_freq_khz) ||
		    nla_put_u32(msg, NL80211_ATTR_FREQ_RANGE_END,
				freq_range->end_freq_khz) ||
		    nla_put_u32(msg, NL80211_ATTR_FREQ_RANGE_MAX_BW,
				max_bandwidth_khz) ||
		    nla_put_u32(msg, NL80211_ATTR_POWER_RULE_MAX_ANT_GAIN,
				power_rule->max_antenna_gain) ||
		    nla_put_u32(msg, NL80211_ATTR_POWER_RULE_MAX_EIRP,
				power_rule->max_eirp) ||
		    nla_put_u32(msg, NL80211_ATTR_DFS_CAC_TIME,
				reg_rule->dfs_cac_ms))
			goto nla_put_failure;
		if ((reg_rule->flags & NL80211_RRF_PSD) &&
		    nla_put_s8(msg, NL80211_ATTR_POWER_RULE_PSD, reg_rule->psd))
			goto nla_put_failure;
		nla_nest_end(msg, nl_reg_rule);
	}
	nla_nest_end(msg, nl_reg_rules);
	return 0;
nla_put_failure:
	return -EMSGSIZE;
}

static int nl80211_get_reg_do(sk_buff_t *skb, struct genl_info *info)
{
	const struct ieee80211_regdomain *regdom = NULL;
	struct cfg80211_registered_device *rdev;
	struct wiphy *wiphy = NULL;
	sk_buff_t *msg;
	int err = -EMSGSIZE;
	void *hdr;

	(void)skb;
	msg = nlmsg_new(NLMSG_DEFAULT_SIZE, GFP_KERNEL);
	if (!msg)
		return -ENOBUFS;
	hdr = nl80211hdr_put(msg, info->snd_portid, info->snd_seq, 0,
			     NL80211_CMD_GET_REG);
	if (!hdr)
		goto put_failure;
	rtnl_lock();
	if (info->attrs[NL80211_ATTR_WIPHY]) {
		bool self_managed;

		rdev = __cfg80211_rdev_from_attrs(info->attrs);
		if (IS_ERR(rdev)) {
			err = (int)PTR_ERR(rdev);
			goto nla_put_failure;
		}
		wiphy = &rdev->wiphy;
		self_managed = wiphy->regulatory_flags & REGULATORY_WIPHY_SELF_MANAGED;
		rcu_read_lock();
		regdom = get_wiphy_regdom(wiphy);
		/* a self-managed wiphy must have a domain to report */
		if (!regdom && self_managed) {
			rcu_read_unlock();
			err = -EINVAL;
			goto nla_put_failure;
		}
		if (regdom &&
		    nla_put_u32(msg, NL80211_ATTR_WIPHY, (u32)get_wiphy_idx(wiphy))) {
			rcu_read_unlock();
			goto nla_put_failure;
		}
		rcu_read_unlock();
	}
	if (!wiphy && reg_last_request_cell_base() &&
	    nla_put_u32(msg, NL80211_ATTR_USER_REG_HINT_TYPE,
			NL80211_USER_REG_HINT_CELL_BASE))
		goto nla_put_failure;
	rcu_read_lock();
	if (!regdom)
		regdom = get_cfg80211_regdom();
	if (!regdom || nl80211_put_regdom(regdom, msg)) {
		rcu_read_unlock();
		goto nla_put_failure;
	}
	rcu_read_unlock();
	rtnl_unlock();
	genlmsg_end(msg, hdr);
	return genlmsg_reply(msg, info);
nla_put_failure:
	rtnl_unlock();
put_failure:
	nlmsg_free(msg);
	return err;
}

static int nl80211_send_regdom(sk_buff_t *msg, struct netlink_callback *cb,
			       u32 seq, int flags, struct wiphy *wiphy,
			       const struct ieee80211_regdomain *regdom)
{
	void *hdr = nl80211hdr_put(msg, NETLINK_CB(cb->skb).portid, seq, flags,
				   NL80211_CMD_GET_REG);

	if (!hdr)
		return -1;
	genl_dump_check_consistent(cb, hdr);
	if (nl80211_put_regdom(regdom, msg))
		goto nla_put_failure;
	if (!wiphy && reg_last_request_cell_base() &&
	    nla_put_u32(msg, NL80211_ATTR_USER_REG_HINT_TYPE,
			NL80211_USER_REG_HINT_CELL_BASE))
		goto nla_put_failure;
	if (wiphy &&
	    nla_put_u32(msg, NL80211_ATTR_WIPHY, (u32)get_wiphy_idx(wiphy)))
		goto nla_put_failure;
	if (wiphy && wiphy->regulatory_flags & REGULATORY_WIPHY_SELF_MANAGED &&
	    nla_put_flag(msg, NL80211_ATTR_WIPHY_SELF_MANAGED_REG))
		goto nla_put_failure;
	genlmsg_end(msg, hdr);
	return 0;
nla_put_failure:
	genlmsg_cancel(msg, hdr);
	return -EMSGSIZE;
}

static int nl80211_get_reg_dump(sk_buff_t *skb, struct netlink_callback *cb)
{
	const struct ieee80211_regdomain *regdom = NULL;
	struct cfg80211_registered_device *rdev;
	int err, reg_idx, start = (int)cb->args[2];

	/* The mutex first: it can sleep, a read section cannot. */
	rtnl_lock();
	rcu_read_lock();
	if (start == 0) {
		regdom = get_cfg80211_regdom();
		if (regdom) {
			err = nl80211_send_regdom(skb, cb, cb->nlh->nlmsg_seq,
						  NLM_F_MULTI, NULL, regdom);
			if (err < 0) {
				reg_idx = 0;
				goto out_err;
			}
		}
	}
	reg_idx = 1;
	list_for_each_entry(rdev, &cfg80211_rdev_list, list) {
		regdom = get_wiphy_regdom(&rdev->wiphy);
		if (reg_idx++ < start)
			continue;
		if (!regdom)
			continue;
		err = nl80211_send_regdom(skb, cb, cb->nlh->nlmsg_seq, NLM_F_MULTI,
					  &rdev->wiphy, regdom);
		if (err < 0) {
			reg_idx--;
			break;
		}
	}
out_err:
	cb->args[2] = reg_idx;
	rcu_read_unlock();
	rtnl_unlock();
	return (int)skb->len;
}

static int nl80211_req_set_reg(sk_buff_t *skb, struct genl_info *info)
{
	enum nl80211_user_reg_hint_type user_reg_hint_type;
	char *data;
	int err;

	(void)skb;
	/* a request without an explicit hint type is a user's */
	if (info->attrs[NL80211_ATTR_USER_REG_HINT_TYPE])
		user_reg_hint_type =
			nla_get_u32(info->attrs[NL80211_ATTR_USER_REG_HINT_TYPE]);
	else
		user_reg_hint_type = NL80211_USER_REG_HINT_USER;
	switch (user_reg_hint_type) {
	case NL80211_USER_REG_HINT_USER:
	case NL80211_USER_REG_HINT_CELL_BASE:
		if (!info->attrs[NL80211_ATTR_REG_ALPHA2])
			return -EINVAL;
		if (nla_len(info->attrs[NL80211_ATTR_REG_ALPHA2]) < 2)
			return -EINVAL;
		data = nla_data(info->attrs[NL80211_ATTR_REG_ALPHA2]);
		rtnl_lock();
		err = regulatory_hint_user(data, user_reg_hint_type);
		rtnl_unlock();
		return err;
	case NL80211_USER_REG_HINT_INDOOR: {
		bool is_indoor;
		u32 owner_nlportid = 0;

		is_indoor = !!info->attrs[NL80211_ATTR_REG_INDOOR];
		if (info->attrs[NL80211_ATTR_SOCKET_OWNER])
			owner_nlportid = info->snd_portid;
		rtnl_lock();
		err = regulatory_hint_indoor(is_indoor, owner_nlportid);
		rtnl_unlock();
		return err;
	}
	default:
		return -EINVAL;
	}
}

static int nl80211_reload_regdb(sk_buff_t *skb, struct genl_info *info)
{
	int err;

	(void)skb;
	(void)info;
	rtnl_lock();
	err = reg_reload_regdb();
	rtnl_unlock();
	return err;
}

static int nl80211_set_reg(sk_buff_t *skb, struct genl_info *info)
{
	struct nlattr *tb[NL80211_REG_RULE_ATTR_MAX + 1];
	struct nlattr *nl_reg_rule;
	char *alpha2;
	int rem_reg_rules, r;
	u32 num_rules = 0, rule_idx = 0;
	enum nl80211_dfs_regions dfs_region = NL80211_DFS_UNSET;
	struct ieee80211_regdomain *rd;

	(void)skb;
	if (!info->attrs[NL80211_ATTR_REG_ALPHA2])
		return -EINVAL;
	if (!info->attrs[NL80211_ATTR_REG_RULES])
		return -EINVAL;
	if (nla_len(info->attrs[NL80211_ATTR_REG_ALPHA2]) < 2)
		return -EINVAL;
	alpha2 = nla_data(info->attrs[NL80211_ATTR_REG_ALPHA2]);
	if (info->attrs[NL80211_ATTR_DFS_REGION])
		dfs_region = nla_get_u8(info->attrs[NL80211_ATTR_DFS_REGION]);
	nla_for_each_nested(nl_reg_rule, info->attrs[NL80211_ATTR_REG_RULES],
			    rem_reg_rules) {
		num_rules++;
		if (num_rules > NL80211_MAX_SUPP_REG_RULES)
			return -EINVAL;
	}
	if (!num_rules || dfs_region > NL80211_DFS_JP)
		return -EINVAL;
	rd = kzalloc(struct_size(rd, reg_rules, num_rules), GFP_KERNEL);
	if (!rd)
		return -ENOMEM;
	rd->n_reg_rules = num_rules;
	rd->alpha2[0] = alpha2[0];
	rd->alpha2[1] = alpha2[1];
	rd->dfs_region = dfs_region;
	nla_for_each_nested(nl_reg_rule, info->attrs[NL80211_ATTR_REG_RULES],
			    rem_reg_rules) {
		struct ieee80211_reg_rule *reg_rule;

		r = nla_parse_nested_deprecated(tb, NL80211_REG_RULE_ATTR_MAX,
						nl_reg_rule, reg_rule_policy,
						info->extack);
		if (r)
			goto bad_reg;
		if (!tb[NL80211_ATTR_REG_RULE_FLAGS] ||
		    !tb[NL80211_ATTR_FREQ_RANGE_START] ||
		    !tb[NL80211_ATTR_FREQ_RANGE_END] ||
		    !tb[NL80211_ATTR_POWER_RULE_MAX_EIRP]) {
			r = -EINVAL;
			goto bad_reg;
		}
		reg_rule = &rd->reg_rules[rule_idx];
		reg_rule->flags = nla_get_u32(tb[NL80211_ATTR_REG_RULE_FLAGS]);
		reg_rule->freq_range.start_freq_khz =
			nla_get_u32(tb[NL80211_ATTR_FREQ_RANGE_START]);
		reg_rule->freq_range.end_freq_khz =
			nla_get_u32(tb[NL80211_ATTR_FREQ_RANGE_END]);
		reg_rule->freq_range.max_bandwidth_khz =
			nla_get_u32_default(tb[NL80211_ATTR_FREQ_RANGE_MAX_BW], 0);
		reg_rule->power_rule.max_eirp =
			nla_get_u32(tb[NL80211_ATTR_POWER_RULE_MAX_EIRP]);
		reg_rule->power_rule.max_antenna_gain = nla_get_u32_default(
			tb[NL80211_ATTR_POWER_RULE_MAX_ANT_GAIN], 0);
		reg_rule->dfs_cac_ms =
			nla_get_u32_default(tb[NL80211_ATTR_DFS_CAC_TIME], 0);
		rule_idx++;
	}
	rtnl_lock();
	r = reg_set_rd_user(rd);
	rtnl_unlock();
bad_reg:
	kfree(rd);
	return r;
}

/* ===========================================================================
 * Notifications of the core (wiphy and interface changes)
 * ======================================================================== */

void nl80211_notify_wiphy(struct cfg80211_registered_device *rdev,
			  enum nl80211_commands cmd)
{
	struct nl80211_dump_wiphy_state state = {};
	sk_buff_t *msg;

	WARN_ON(cmd != NL80211_CMD_NEW_WIPHY && cmd != NL80211_CMD_DEL_WIPHY);
	msg = nlmsg_new(32768, GFP_KERNEL);
	if (!msg)
		return;
	if (nl80211_send_wiphy(rdev, cmd, msg, 0, 0, 0, &state) < 0) {
		nlmsg_free(msg);
		return;
	}
	genlmsg_multicast_netns(&nl80211_fam, NULL, msg, 0,
				NL80211_MCGRP_CONFIG, GFP_KERNEL);
}

void nl80211_notify_iface(struct cfg80211_registered_device *rdev,
			  struct wireless_dev *wdev, enum nl80211_commands cmd)
{
	sk_buff_t *msg;

	msg = nlmsg_new(NLMSG_DEFAULT_SIZE, GFP_KERNEL);
	if (!msg)
		return;
	if (nl80211_send_iface(msg, 0, 0, 0, rdev, wdev, cmd) < 0) {
		nlmsg_free(msg);
		return;
	}
	genlmsg_multicast_netns(&nl80211_fam, NULL, msg, 0,
				NL80211_MCGRP_CONFIG, GFP_KERNEL);
}

/* ===========================================================================
 * The command table
 * ======================================================================== */

#define NL80211_OLD_VALIDATE \
	(GENL_DONT_VALIDATE_STRICT | GENL_DONT_VALIDATE_DUMP_STRICT)

static const struct genl_ops nl80211_ops[] = {
	{
		.cmd = NL80211_CMD_GET_WIPHY,
		.validate = NL80211_OLD_VALIDATE,
		.doit = nl80211_get_wiphy,
		.dumpit = nl80211_dump_wiphy,
		.internal_flags = NL80211_FLAG_NEED_WIPHY,
	},
	{
		.cmd = NL80211_CMD_SET_WIPHY,
		.validate = NL80211_OLD_VALIDATE,
		.doit = nl80211_set_wiphy,
		.flags = GENL_UNS_ADMIN_PERM,
	},
	{
		.cmd = NL80211_CMD_GET_INTERFACE,
		.validate = NL80211_OLD_VALIDATE,
		.doit = nl80211_get_interface,
		.dumpit = nl80211_dump_interface,
		.internal_flags = NL80211_FLAG_NEED_WDEV,
	},
	{
		.cmd = NL80211_CMD_SET_INTERFACE,
		.validate = NL80211_OLD_VALIDATE,
		.doit = nl80211_set_interface,
		.flags = GENL_UNS_ADMIN_PERM,
		.internal_flags = NL80211_FLAG_NEED_NETDEV | NL80211_FLAG_NEED_RTNL,
	},
	{
		.cmd = NL80211_CMD_NEW_INTERFACE,
		.validate = NL80211_OLD_VALIDATE,
		.doit = nl80211_new_interface,
		.flags = GENL_UNS_ADMIN_PERM,
		.internal_flags = NL80211_FLAG_NEED_WIPHY | NL80211_FLAG_NEED_RTNL,
	},
	{
		.cmd = NL80211_CMD_DEL_INTERFACE,
		.validate = NL80211_OLD_VALIDATE,
		.doit = nl80211_del_interface,
		.flags = GENL_UNS_ADMIN_PERM,
		.internal_flags = NL80211_FLAG_NEED_WDEV | NL80211_FLAG_NEED_RTNL,
	},
	{
		.cmd = NL80211_CMD_GET_KEY,
		.validate = NL80211_OLD_VALIDATE,
		.doit = nl80211_get_key,
		.flags = GENL_UNS_ADMIN_PERM,
		.internal_flags = NL80211_FLAG_NEED_WDEV_UP,
	},
	{
		.cmd = NL80211_CMD_SET_KEY,
		.validate = NL80211_OLD_VALIDATE,
		.doit = nl80211_set_key,
		.flags = GENL_UNS_ADMIN_PERM,
		.internal_flags = NL80211_FLAG_NEED_NETDEV_UP |
				  NL80211_FLAG_CLEAR_SKB,
	},
	{
		.cmd = NL80211_CMD_NEW_KEY,
		.validate = NL80211_OLD_VALIDATE,
		.doit = nl80211_new_key,
		.flags = GENL_UNS_ADMIN_PERM,
		.internal_flags = NL80211_FLAG_NEED_WDEV_UP |
				  NL80211_FLAG_CLEAR_SKB,
	},
	{
		.cmd = NL80211_CMD_DEL_KEY,
		.validate = NL80211_OLD_VALIDATE,
		.doit = nl80211_del_key,
		.flags = GENL_UNS_ADMIN_PERM,
		.internal_flags = NL80211_FLAG_NEED_WDEV_UP,
	},
	{
		.cmd = NL80211_CMD_SET_BEACON,
		.validate = NL80211_OLD_VALIDATE,
		.flags = GENL_UNS_ADMIN_PERM,
		.doit = nl80211_set_beacon,
		.internal_flags = NL80211_FLAG_NEED_NETDEV_UP |
				  NL80211_FLAG_MLO_VALID_LINK_ID,
	},
	{
		.cmd = NL80211_CMD_START_AP,
		.validate = NL80211_OLD_VALIDATE,
		.flags = GENL_UNS_ADMIN_PERM,
		.doit = nl80211_start_ap,
		.internal_flags = NL80211_FLAG_NEED_NETDEV_UP |
				  NL80211_FLAG_MLO_VALID_LINK_ID,
	},
	{
		.cmd = NL80211_CMD_STOP_AP,
		.validate = NL80211_OLD_VALIDATE,
		.flags = GENL_UNS_ADMIN_PERM,
		.doit = nl80211_stop_ap,
		.internal_flags = NL80211_FLAG_NEED_NETDEV_UP |
				  NL80211_FLAG_MLO_VALID_LINK_ID,
	},
	{
		.cmd = NL80211_CMD_GET_STATION,
		.validate = NL80211_OLD_VALIDATE,
		.doit = nl80211_get_station,
		.dumpit = nl80211_dump_station,
		.internal_flags = NL80211_FLAG_NEED_NETDEV,
	},
	{
		.cmd = NL80211_CMD_SET_STATION,
		.validate = NL80211_OLD_VALIDATE,
		.doit = nl80211_set_station,
		.flags = GENL_UNS_ADMIN_PERM,
		.internal_flags = NL80211_FLAG_NEED_NETDEV_UP,
	},
	{
		.cmd = NL80211_CMD_NEW_STATION,
		.validate = NL80211_OLD_VALIDATE,
		.doit = nl80211_new_station,
		.flags = GENL_UNS_ADMIN_PERM,
		.internal_flags = NL80211_FLAG_NEED_NETDEV_UP,
	},
	{
		.cmd = NL80211_CMD_DEL_STATION,
		.validate = NL80211_OLD_VALIDATE,
		.doit = nl80211_del_station,
		.flags = GENL_UNS_ADMIN_PERM,
		.internal_flags = NL80211_FLAG_NEED_NETDEV_UP,
	},
	{
		.cmd = NL80211_CMD_SET_BSS,
		.validate = NL80211_OLD_VALIDATE,
		.doit = nl80211_set_bss,
		.flags = GENL_UNS_ADMIN_PERM,
		.internal_flags = NL80211_FLAG_NEED_NETDEV_UP |
				  NL80211_FLAG_MLO_VALID_LINK_ID,
	},
	{
		.cmd = NL80211_CMD_GET_REG,
		.validate = NL80211_OLD_VALIDATE,
		.doit = nl80211_get_reg_do,
		.dumpit = nl80211_get_reg_dump,
		/* the regulatory core has its own locking */
	},
	{
		.cmd = NL80211_CMD_SET_REG,
		.validate = NL80211_OLD_VALIDATE,
		.doit = nl80211_set_reg,
		.flags = GENL_ADMIN_PERM,
	},
	{
		.cmd = NL80211_CMD_REQ_SET_REG,
		.validate = NL80211_OLD_VALIDATE,
		.doit = nl80211_req_set_reg,
		.flags = GENL_ADMIN_PERM,
	},
	{
		.cmd = NL80211_CMD_RELOAD_REGDB,
		.validate = NL80211_OLD_VALIDATE,
		.doit = nl80211_reload_regdb,
		.flags = GENL_ADMIN_PERM,
	},
	{
		.cmd = NL80211_CMD_TRIGGER_SCAN,
		.validate = NL80211_OLD_VALIDATE,
		.doit = nl80211_trigger_scan,
		.flags = GENL_UNS_ADMIN_PERM,
		.internal_flags = NL80211_FLAG_NEED_WDEV_UP,
	},
	{
		.cmd = NL80211_CMD_ABORT_SCAN,
		.validate = NL80211_OLD_VALIDATE,
		.doit = nl80211_abort_scan,
		.flags = GENL_UNS_ADMIN_PERM,
		.internal_flags = NL80211_FLAG_NEED_WDEV_UP,
	},
	{
		.cmd = NL80211_CMD_GET_SCAN,
		.validate = NL80211_OLD_VALIDATE,
		.dumpit = nl80211_dump_scan,
	},
	{
		.cmd = NL80211_CMD_START_SCHED_SCAN,
		.validate = NL80211_OLD_VALIDATE,
		.doit = nl80211_start_sched_scan,
		.flags = GENL_UNS_ADMIN_PERM,
		.internal_flags = NL80211_FLAG_NEED_NETDEV_UP,
	},
	{
		.cmd = NL80211_CMD_STOP_SCHED_SCAN,
		.validate = NL80211_OLD_VALIDATE,
		.doit = nl80211_stop_sched_scan,
		.flags = GENL_UNS_ADMIN_PERM,
		.internal_flags = NL80211_FLAG_NEED_NETDEV_UP,
	},
	{
		.cmd = NL80211_CMD_AUTHENTICATE,
		.validate = NL80211_OLD_VALIDATE,
		.doit = nl80211_authenticate,
		.flags = GENL_UNS_ADMIN_PERM,
		.internal_flags = NL80211_FLAG_NEED_NETDEV_UP |
				  NL80211_FLAG_CLEAR_SKB,
	},
	{
		.cmd = NL80211_CMD_ASSOCIATE,
		.validate = NL80211_OLD_VALIDATE,
		.doit = nl80211_associate,
		.flags = GENL_UNS_ADMIN_PERM,
		.internal_flags = NL80211_FLAG_NEED_NETDEV_UP |
				  NL80211_FLAG_CLEAR_SKB,
	},
	{
		.cmd = NL80211_CMD_DEAUTHENTICATE,
		.validate = NL80211_OLD_VALIDATE,
		.doit = nl80211_deauthenticate,
		.flags = GENL_UNS_ADMIN_PERM,
		.internal_flags = NL80211_FLAG_NEED_NETDEV_UP,
	},
	{
		.cmd = NL80211_CMD_DISASSOCIATE,
		.validate = NL80211_OLD_VALIDATE,
		.doit = nl80211_disassociate,
		.flags = GENL_UNS_ADMIN_PERM,
		.internal_flags = NL80211_FLAG_NEED_NETDEV_UP,
	},
	{
		.cmd = NL80211_CMD_JOIN_IBSS,
		.validate = NL80211_OLD_VALIDATE,
		.doit = nl80211_join_ibss,
		.flags = GENL_UNS_ADMIN_PERM,
		.internal_flags = NL80211_FLAG_NEED_NETDEV_UP,
	},
	{
		.cmd = NL80211_CMD_LEAVE_IBSS,
		.validate = NL80211_OLD_VALIDATE,
		.doit = nl80211_leave_ibss,
		.flags = GENL_UNS_ADMIN_PERM,
		.internal_flags = NL80211_FLAG_NEED_NETDEV_UP,
	},
	{
		.cmd = NL80211_CMD_TESTMODE,
		.validate = NL80211_OLD_VALIDATE,
		.doit = nl80211_testmode_do,
		.dumpit = nl80211_testmode_dump,
		.flags = GENL_UNS_ADMIN_PERM,
		.internal_flags = NL80211_FLAG_NEED_WIPHY,
	},
	{
		.cmd = NL80211_CMD_CONNECT,
		.validate = NL80211_OLD_VALIDATE,
		.doit = nl80211_connect,
		.flags = GENL_UNS_ADMIN_PERM,
		.internal_flags = NL80211_FLAG_NEED_NETDEV_UP |
				  NL80211_FLAG_CLEAR_SKB,
	},
	{
		.cmd = NL80211_CMD_UPDATE_CONNECT_PARAMS,
		.validate = NL80211_OLD_VALIDATE,
		.doit = nl80211_update_connect_params,
		.flags = GENL_ADMIN_PERM,
		.internal_flags = NL80211_FLAG_NEED_NETDEV_UP |
				  NL80211_FLAG_CLEAR_SKB,
	},
	{
		.cmd = NL80211_CMD_DISCONNECT,
		.validate = NL80211_OLD_VALIDATE,
		.doit = nl80211_disconnect,
		.flags = GENL_UNS_ADMIN_PERM,
		.internal_flags = NL80211_FLAG_NEED_NETDEV_UP,
	},
	{
		.cmd = NL80211_CMD_SET_PMKSA,
		.validate = NL80211_OLD_VALIDATE,
		.doit = nl80211_setdel_pmksa,
		.flags = GENL_UNS_ADMIN_PERM,
		.internal_flags = NL80211_FLAG_NEED_NETDEV_UP |
				  NL80211_FLAG_CLEAR_SKB,
	},
	{
		.cmd = NL80211_CMD_DEL_PMKSA,
		.validate = NL80211_OLD_VALIDATE,
		.doit = nl80211_setdel_pmksa,
		.flags = GENL_UNS_ADMIN_PERM,
		.internal_flags = NL80211_FLAG_NEED_NETDEV_UP,
	},
	{
		.cmd = NL80211_CMD_FLUSH_PMKSA,
		.validate = NL80211_OLD_VALIDATE,
		.doit = nl80211_flush_pmksa,
		.flags = GENL_UNS_ADMIN_PERM,
		.internal_flags = NL80211_FLAG_NEED_NETDEV_UP,
	},
	{
		.cmd = NL80211_CMD_REMAIN_ON_CHANNEL,
		.validate = NL80211_OLD_VALIDATE,
		.doit = nl80211_remain_on_channel,
		.flags = GENL_UNS_ADMIN_PERM,
		.internal_flags = NL80211_FLAG_NEED_WDEV_UP,
	},
	{
		.cmd = NL80211_CMD_CANCEL_REMAIN_ON_CHANNEL,
		.validate = NL80211_OLD_VALIDATE,
		.doit = nl80211_cancel_remain_on_channel,
		.flags = GENL_UNS_ADMIN_PERM,
		.internal_flags = NL80211_FLAG_NEED_WDEV_UP,
	},
	{
		.cmd = NL80211_CMD_SET_TX_BITRATE_MASK,
		.validate = NL80211_OLD_VALIDATE,
		.doit = nl80211_set_tx_bitrate_mask,
		.flags = GENL_UNS_ADMIN_PERM,
		.internal_flags = NL80211_FLAG_NEED_NETDEV |
				  NL80211_FLAG_MLO_VALID_LINK_ID,
	},
	{
		.cmd = NL80211_CMD_REGISTER_FRAME,
		.validate = NL80211_OLD_VALIDATE,
		.doit = nl80211_register_mgmt,
		.flags = GENL_UNS_ADMIN_PERM,
		.internal_flags = NL80211_FLAG_NEED_WDEV,
	},
	{
		.cmd = NL80211_CMD_FRAME,
		.validate = NL80211_OLD_VALIDATE,
		.doit = nl80211_tx_mgmt,
		.flags = GENL_UNS_ADMIN_PERM,
		.internal_flags = NL80211_FLAG_NEED_WDEV_UP,
	},
	{
		.cmd = NL80211_CMD_FRAME_WAIT_CANCEL,
		.validate = NL80211_OLD_VALIDATE,
		.doit = nl80211_tx_mgmt_cancel_wait,
		.flags = GENL_UNS_ADMIN_PERM,
		.internal_flags = NL80211_FLAG_NEED_WDEV_UP,
	},
	{
		.cmd = NL80211_CMD_SET_POWER_SAVE,
		.validate = NL80211_OLD_VALIDATE,
		.doit = nl80211_set_power_save,
		.flags = GENL_UNS_ADMIN_PERM,
		.internal_flags = NL80211_FLAG_NEED_NETDEV,
	},
	{
		.cmd = NL80211_CMD_GET_POWER_SAVE,
		.validate = NL80211_OLD_VALIDATE,
		.doit = nl80211_get_power_save,
		.internal_flags = NL80211_FLAG_NEED_NETDEV,
	},
	{
		.cmd = NL80211_CMD_SET_CQM,
		.validate = NL80211_OLD_VALIDATE,
		.doit = nl80211_set_cqm,
		.flags = GENL_UNS_ADMIN_PERM,
		.internal_flags = NL80211_FLAG_NEED_NETDEV,
	},
	{
		.cmd = NL80211_CMD_SET_CHANNEL,
		.validate = NL80211_OLD_VALIDATE,
		.doit = nl80211_set_channel,
		.flags = GENL_UNS_ADMIN_PERM,
		.internal_flags = NL80211_FLAG_NEED_NETDEV |
				  NL80211_FLAG_MLO_VALID_LINK_ID,
	},
	{
		.cmd = NL80211_CMD_SET_REKEY_OFFLOAD,
		.validate = NL80211_OLD_VALIDATE,
		.doit = nl80211_set_rekey_data,
		.flags = GENL_UNS_ADMIN_PERM,
		.internal_flags = NL80211_FLAG_NEED_NETDEV_UP |
				  NL80211_FLAG_CLEAR_SKB,
	},
	{
		.cmd = NL80211_CMD_UNEXPECTED_FRAME,
		.validate = NL80211_OLD_VALIDATE,
		.doit = nl80211_register_unexpected_frame,
		.flags = GENL_UNS_ADMIN_PERM,
		.internal_flags = NL80211_FLAG_NEED_NETDEV,
	},
	{
		.cmd = NL80211_CMD_PROBE_CLIENT,
		.validate = NL80211_OLD_VALIDATE,
		.doit = nl80211_probe_client,
		.flags = GENL_UNS_ADMIN_PERM,
		.internal_flags = NL80211_FLAG_NEED_NETDEV_UP,
	},
	{
		.cmd = NL80211_CMD_REGISTER_BEACONS,
		.validate = NL80211_OLD_VALIDATE,
		.doit = nl80211_register_beacons,
		.flags = GENL_UNS_ADMIN_PERM,
		.internal_flags = NL80211_FLAG_NEED_WIPHY,
	},
	{
		.cmd = NL80211_CMD_SET_NOACK_MAP,
		.validate = NL80211_OLD_VALIDATE,
		.doit = nl80211_set_noack_map,
		.flags = GENL_UNS_ADMIN_PERM,
		.internal_flags = NL80211_FLAG_NEED_NETDEV,
	},
	{
		.cmd = NL80211_CMD_START_P2P_DEVICE,
		.validate = NL80211_OLD_VALIDATE,
		.doit = nl80211_start_p2p_device,
		.flags = GENL_UNS_ADMIN_PERM,
		.internal_flags = NL80211_FLAG_NEED_WDEV | NL80211_FLAG_NEED_RTNL,
	},
	{
		.cmd = NL80211_CMD_STOP_P2P_DEVICE,
		.validate = NL80211_OLD_VALIDATE,
		.doit = nl80211_stop_p2p_device,
		.flags = GENL_UNS_ADMIN_PERM,
		.internal_flags = NL80211_FLAG_NEED_WDEV_UP | NL80211_FLAG_NEED_RTNL,
	},
	{
		.cmd = NL80211_CMD_SET_MCAST_RATE,
		.validate = NL80211_OLD_VALIDATE,
		.doit = nl80211_set_mcast_rate,
		.flags = GENL_UNS_ADMIN_PERM,
		.internal_flags = NL80211_FLAG_NEED_NETDEV,
	},
	{
		.cmd = NL80211_CMD_SET_MAC_ACL,
		.validate = NL80211_OLD_VALIDATE,
		.doit = nl80211_set_mac_acl,
		.flags = GENL_UNS_ADMIN_PERM,
		.internal_flags = NL80211_FLAG_NEED_NETDEV |
				  NL80211_FLAG_MLO_VALID_LINK_ID,
	},
	{
		.cmd = NL80211_CMD_RADAR_DETECT,
		.validate = NL80211_OLD_VALIDATE,
		.doit = nl80211_start_radar_detection,
		.flags = GENL_UNS_ADMIN_PERM,
		.internal_flags = NL80211_FLAG_NEED_NETDEV_UP |
				  NL80211_FLAG_NO_WIPHY_MTX |
				  NL80211_FLAG_MLO_VALID_LINK_ID,
	},
	{
		.cmd = NL80211_CMD_GET_PROTOCOL_FEATURES,
		.validate = NL80211_OLD_VALIDATE,
		.doit = nl80211_get_protocol_features,
	},
	{
		.cmd = NL80211_CMD_UPDATE_FT_IES,
		.validate = NL80211_OLD_VALIDATE,
		.doit = nl80211_update_ft_ies,
		.flags = GENL_UNS_ADMIN_PERM,
		.internal_flags = NL80211_FLAG_NEED_NETDEV_UP,
	},
	{
		.cmd = NL80211_CMD_CRIT_PROTOCOL_START,
		.validate = NL80211_OLD_VALIDATE,
		.doit = nl80211_crit_protocol_start,
		.flags = GENL_UNS_ADMIN_PERM,
		.internal_flags = NL80211_FLAG_NEED_WDEV_UP,
	},
	{
		.cmd = NL80211_CMD_CRIT_PROTOCOL_STOP,
		.validate = NL80211_OLD_VALIDATE,
		.doit = nl80211_crit_protocol_stop,
		.flags = GENL_UNS_ADMIN_PERM,
		.internal_flags = NL80211_FLAG_NEED_WDEV_UP,
	},
	{
		.cmd = NL80211_CMD_CHANNEL_SWITCH,
		.validate = NL80211_OLD_VALIDATE,
		.doit = nl80211_channel_switch,
		.flags = GENL_UNS_ADMIN_PERM,
		.internal_flags = NL80211_FLAG_NEED_NETDEV_UP |
				  NL80211_FLAG_MLO_VALID_LINK_ID,
	},
	{
		.cmd = NL80211_CMD_VENDOR,
		.validate = NL80211_OLD_VALIDATE,
		.doit = nl80211_vendor_cmd,
		.dumpit = nl80211_vendor_cmd_dump,
		.flags = GENL_UNS_ADMIN_PERM,
		.internal_flags = NL80211_FLAG_NEED_WIPHY,
	},
	{
		.cmd = NL80211_CMD_SET_QOS_MAP,
		.validate = NL80211_OLD_VALIDATE,
		.doit = nl80211_set_qos_map,
		.flags = GENL_UNS_ADMIN_PERM,
		.internal_flags = NL80211_FLAG_NEED_NETDEV_UP,
	},
	{
		.cmd = NL80211_CMD_SET_MULTICAST_TO_UNICAST,
		.validate = NL80211_OLD_VALIDATE,
		.doit = nl80211_set_multicast_to_unicast,
		.flags = GENL_UNS_ADMIN_PERM,
		.internal_flags = NL80211_FLAG_NEED_NETDEV,
	},
	{
		.cmd = NL80211_CMD_SET_PMK,
		.validate = NL80211_OLD_VALIDATE,
		.doit = nl80211_set_pmk,
		.internal_flags = NL80211_FLAG_NEED_NETDEV_UP |
				  NL80211_FLAG_CLEAR_SKB,
		.flags = GENL_UNS_ADMIN_PERM,
	},
	{
		.cmd = NL80211_CMD_DEL_PMK,
		.validate = NL80211_OLD_VALIDATE,
		.doit = nl80211_del_pmk,
		.flags = GENL_UNS_ADMIN_PERM,
		.internal_flags = NL80211_FLAG_NEED_NETDEV_UP,
	},
	{
		.cmd = NL80211_CMD_EXTERNAL_AUTH,
		.validate = NL80211_OLD_VALIDATE,
		.doit = nl80211_external_auth,
		.flags = GENL_ADMIN_PERM,
		.internal_flags = NL80211_FLAG_NEED_NETDEV_UP,
	},
	{
		.cmd = NL80211_CMD_CONTROL_PORT_FRAME,
		.validate = NL80211_OLD_VALIDATE,
		.doit = nl80211_tx_control_port,
		.flags = GENL_UNS_ADMIN_PERM,
		.internal_flags = NL80211_FLAG_NEED_NETDEV_UP,
	},
	{
		.cmd = NL80211_CMD_GET_SURVEY,
		.validate = NL80211_OLD_VALIDATE,
		.dumpit = nl80211_dump_survey,
	},
	{
		.cmd = NL80211_CMD_NOTIFY_RADAR,
		.validate = NL80211_OLD_VALIDATE,
		.doit = nl80211_notify_radar_detection,
		.flags = GENL_UNS_ADMIN_PERM,
		.internal_flags = NL80211_FLAG_NEED_NETDEV_UP,
	},
	{
		.cmd = NL80211_CMD_UPDATE_OWE_INFO,
		.validate = NL80211_OLD_VALIDATE,
		.doit = nl80211_update_owe_info,
		.flags = GENL_ADMIN_PERM,
		.internal_flags = NL80211_FLAG_NEED_NETDEV_UP,
	},
};

struct genl_family nl80211_fam = {
	.name = NL80211_GENL_NAME, /* have users key off the name instead */
	.hdrsize = 0, /* no private header */
	.version = 1, /* no particular meaning now */
	.maxattr = NL80211_ATTR_MAX,
	.policy = nl80211_policy,
	.netnsok = true,
	.pre_doit = nl80211_pre_doit,
	.post_doit = nl80211_post_doit,
	.parallel_ops = true,
	.ops = nl80211_ops,
	.n_ops = ARRAY_SIZE(nl80211_ops),
	.resv_start_op = NL80211_CMD_REMOVE_LINK_STA + 1,
	.mcgrps = nl80211_mcgrps,
	.n_mcgrps = ARRAY_SIZE(nl80211_mcgrps),
};

int nl80211_init(void)
{
	return genl_register_family(&nl80211_fam);
}

void nl80211_exit(void)
{
	genl_unregister_family(&nl80211_fam);
}
